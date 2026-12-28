/*
 * xbased native core — boot and run a title.
 */
#include "native/core/core.h"
#include "native/arcade/chihiro.h"

void (*nc_crash_hook)(void);
#include "native/dev/dev.h"
#include "native/dev/usb.h"
#include "native/hle/hle_native.h"
#include "native/core/memfs.h"
#include "native/core/mmio.h"
#include "native/core/mods.h"
#include "native/core/xcheat.h"
#include "hw/xbox/hle/prop.h"
#include "native/net/net.h"
#include "native/state/save.h"
#include "native/core/cheats.h"
#include "native/core/debugopts.h"
#include "native/core/props.h"
#include "native/core/nbd_image.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <zlib.h>

#include "native/net/share.h"

#define MAIN_STACK_SIZE (256u * 1024u)

static NcThread *g_boot;
static bool g_relaunch;
static bool g_dashboard;        /* boot the dashboard (nc_core_set_dashboard) */
static char g_hdd_xbe[512];     /* or this hard disk program, the tray empty too (nc_core_set_hdd_xbe) */
static char g_loadstate[512];   /* boot into this savestate (nc_core_set_loadstate) */
static char g_boot_xbe[NC_LAUNCH_PAGE]; /* the disc's program to boot (nc_core_set_xbe; "": default.xbe) */
static bool g_loaded;

void nc_core_set_relaunch(bool on)
{
    g_relaunch = on;
}

void nc_core_set_dashboard(bool on)
{
    g_dashboard = on;
}

void nc_core_set_hdd_xbe(const char *path)
{
    snprintf(g_hdd_xbe, sizeof(g_hdd_xbe), "%s", path ? path : "");
    g_dashboard = g_hdd_xbe[0] != 0;
}

void nc_core_set_xbe(const char *name)
{
    /* a path on the disc, either slash, with or without the leading one */
    g_boot_xbe[0] = 0;
    while (name && (*name == '\\' || *name == '/')) {
        name++;
    }
    if (!name || !name[0] || !strcasecmp(name, "default.xbe") || strstr(name, "..") ||
        strlen(name) + 2 > sizeof(g_boot_xbe)) {
        return;
    }
    snprintf(g_boot_xbe, sizeof(g_boot_xbe), "\\%s", name);
    for (char *p = g_boot_xbe; *p; p++) {
        *p = *p == '/' ? '\\' : *p;
    }
}

void nc_core_set_loadstate(const char *path)
{
    snprintf(g_loadstate, sizeof(g_loadstate), "%s", path ? path : "");
}
static bool core_hook_query(void *opaque, uint32_t eip);

/* Spin-waits wait for interrupts on the host (kernel/ke.c nc_ke_spin);
 * debug.xbased.spinwait=0 leaves them spinning (A/B). */
static bool spin_waits_on(void)
{
    char v[NC_PROP_VALUE_MAX] = "";
    hle_prop_get("debug.xbased.spinwait", v);
    return strcmp(v, "0") != 0;
}
static bool core_code_page(void *opaque, uint32_t va);

/* An XBE header's certificate: the title ID and version. */
static bool xbe_title(const uint8_t *h, size_t len, uint32_t *tid, uint32_t *ver)
{
    if (len < 0x180 || memcmp(h, "XBEH", 4)) {
        return false;
    }
    const uint32_t cert = nc_rd32(h + 0x118) - nc_rd32(h + 0x104);
    if (cert > len - 0xB0) {
        return false;
    }
    *tid = nc_rd32(h + cert + 0x08);
    *ver = nc_rd32(h + cert + 0xAC);
    return true;
}

/* the regions an XBE is for (its certificate: 1 America, 2 Japan, 4 the rest); 0 when it does not say */
static uint32_t xbe_region(const uint8_t *h, size_t len)
{
    const uint32_t cert = nc_rd32(h + 0x118) - nc_rd32(h + 0x104);
    return cert > len - 0xB0 ? 0 : nc_rd32(h + cert + 0xA0) & 7;
}

/* Xbox Live refused the running version of a title that has an update (a sign-in answered with "refused by policy",
 * nc_core_live_refused): the next start takes the other version, the disc's, as a console whose kernel knows no title
 * updates runs it. Refused there too: the update again, for good. Noted beside the update (gv-live.txt), so a new
 * update folder starts clean. */
static char g_live_note[560];       /* the note's file; "" when this title has no update */
static bool g_live_told;            /* this run noted it */
static bool g_live_disc;            /* the disc's version runs though there is an update */

static char live_note_read(void)
{
    char c = 0;
    FILE *fp = g_live_note[0] ? fopen(g_live_note, "rb") : NULL;
    if (fp) {
        if (fread(&c, 1, 1, fp) != 1) {
            c = 0;
        }
        fclose(fp);
    }
    return c;
}

void nc_core_live_refused(void)
{
    if (g_live_told || !g_live_note[0]) {
        return;
    }
    g_live_told = true;
    if (live_note_read() == 'u') {
        return;     /* both versions were refused before */
    }
    FILE *fp = fopen(g_live_note, "wb");
    if (!fp) {
        return;
    }
    fputs(g_live_disc ? "update" : "disc", fp);
    fclose(fp);
    nc_log("xbased-native", "title update: Xbox Live refused %s version: the next start takes the %s",
           g_live_disc ? "the disc's" : "the updated", g_live_disc ? "update again" : "disc's");
}

/* An Xbox Live title update of a disc XBE (path "\default.xbe" or
 * "\Device\CdRom0\default.xbe"): as the Xbox kernel does, the file of that
 * name in E:\TDATA\<title ID>\$u boots instead when it is the same title's
 * and no older (the title's updater installs it there, then relaunches the
 * disc). Its path in out; false when there is none. */
static bool title_update(const NcDisc *disc, const char *path, char *out, size_t n)
{
    static const char cd[] = "\\Device\\CdRom0\\";
    const char *rel = !strncasecmp(path, cd, sizeof(cd) - 1)                ? path + sizeof(cd) - 1
                      : path[0] == '\\' && strncasecmp(path, "\\Device\\", 8) ? path + 1
                                                                            : NULL;
    NcDiscFile f;
    uint8_t h[0x1000], u[0x1000];
    uint32_t tid, ver, utid, uver;
    if (!rel || strchr(rel, '\\') || !nc_disc_find(disc, rel, &f) || f.size < sizeof(h) ||
        !nc_disc_read(disc, &f, 0, h, sizeof(h)) || !xbe_title(h, sizeof(h), &tid, &ver)) {
        return false;
    }
    char host[512];
    snprintf(out, n, "\\Device\\Harddisk0\\Partition1\\TDATA\\%08x\\$u\\%s", tid, rel);
    if (!nc_io_host_file(out, host, sizeof(host))) {
        return false;
    }
    FILE *fp = fopen(host, "rb");
    const bool read = fp && fread(u, 1, sizeof(u), fp) == sizeof(u);
    /* the whole file's CRC-32, for the log: is it the update as published, or a changed one (an HD patch...)? */
    uLong crc = crc32(0, NULL, 0);
    unsigned bytes = 0;
    if (read) {
        uint8_t buf[0x4000];
        rewind(fp);
        for (size_t got; (got = fread(buf, 1, sizeof(buf), fp)) > 0; bytes += (unsigned)got) {
            crc = crc32(crc, buf, (uInt)got);
        }
    }
    if (fp) {
        fclose(fp);
    }
    if (!read || !xbe_title(u, sizeof(u), &utid, &uver) || utid != tid || uver < ver) {
        nc_log("xbased-native", "title update %s: not this title's newer version (title %08x version %x, "
               "the disc's %08x %x): the disc's boots", out, read ? utid : 0, read ? uver : 0, tid, ver);
        return false;
    }
    /* An update of another region's disc (the lists have one a game: Burnout 3's is the European one): it asks for files
     * the disc does not have, and the game says the disc is dirty or damaged. The console never ran it either: an
     * XBE has to be for the console's region, and so has the disc. */
    const uint32_t dreg = xbe_region(h, sizeof(h)), ureg = xbe_region(u, sizeof(u));
    if (dreg && ureg && !(dreg & ureg)) {
        nc_log("xbased-native", "title update: version %x left out, the disc's %x boots: the update is for region %u, the "
               "disc for %u", uver, ver, ureg, dreg);
        return false;
    }
    if (!strcasecmp(rel, "default.xbe")) {
        char *cut = strrchr(host, '/'), *cut2 = strrchr(host, '\\');
        cut = cut2 > cut ? cut2 : cut;
        if (cut) {
            snprintf(g_live_note, sizeof(g_live_note), "%.*s/gv-live.txt", (int)(cut - host), host);
        }
    }
    g_live_disc = live_note_read() == 'd';
    if (g_live_disc) {
        nc_log("xbased-native", "title update: version %x left out, the disc's %x boots: Xbox Live refused the update", uver,
               ver);
        return false;
    }
    nc_log("xbased-native", "title update: %s (version %x, the disc's %x) boots for %s", out, uver, ver, path);
    nc_log("xbased-native", "title update: %u bytes, CRC-32 %08lX", bytes, (unsigned long)crc);
    return true;
}

/* Dead or Alive Ultimate's discs say which game each one is with a file
 * named after it, doa1.txt on DOA1's disc and doa2.txt on DOA2's, and the
 * games go by it: DOA1 hands over to DOA2 when it finds doa2.txt (after the
 * arcade), DOA2 sends you back to DOA1 only when it finds doa1.txt. A game
 * started from the other's disc (the game screen's rows for the disc's
 * programs, #632) sees the disc as its own: the other's file under its name,
 * for the run and the runs it relaunches (xbe= goes on with them), or a
 * savestate's by the program it ran (#661). */
static void disc_as_own(NcDisc *disc)
{
    static const struct {
        const char *xbe, *mine, *other;
    } k_marks[] = {
        {"Doa1.xbe", "doa1.txt", "doa2.txt"},
        {"DOA2.xbe", "doa2.txt", "doa1.txt"},
    };
    static const char cd[] = "\\Device\\CdRom0\\";
    static NcStateInfo info;
    const char *xbe = g_boot_xbe[0] ? g_boot_xbe + 1 : NULL;
    if (!xbe && g_loadstate[0] && nc_state_read_info(g_loadstate, &info) &&
        !strncasecmp(info.xbe_path, cd, sizeof(cd) - 1)) {
        xbe = info.xbe_path + sizeof(cd) - 1;
    }
    for (size_t i = 0; xbe && i < sizeof(k_marks) / sizeof(k_marks[0]); i++) {
        NcDiscFile f;
        if (!strcasecmp(xbe, k_marks[i].xbe) && !nc_disc_find(disc, k_marks[i].mine, &f) &&
            nc_disc_overlay_rename(disc, k_marks[i].other, k_marks[i].mine)) {
            nc_log("xbased-native", "%s on the other game's disc: its %s is %s, as on the game's own disc", xbe,
                   k_marks[i].other, k_marks[i].mine);
        }
    }
}

/* The title can't start: why, for the front end's message (NC_FATAL_BOOT). */
static bool boot_failed(const char *why)
{
    nc_hle_set_fatal(NC_FATAL_BOOT, why);
    return false;
}

bool nc_core_boot(NcCore *c, int disc_fd)
{
    g_live_note[0] = 0;     /* (every run is in this process: another title's) */
    g_live_told = g_live_disc = false;
    memset(c, 0, sizeof(*c));
    c->disc.fd = -1;
    /* 128 MiB, a debug kit's (the option ram=128, NC_RAM_MB=128): for a title
     * built without XINIT_LIMIT_DEVKIT_MEMORY (the XBE's init flag 4), as a
     * debug kit gives it; betas and debug builds use the extra memory. A
     * retail title marked for 64 MiB gets 64 there too: given 128, Halo's
     * D3D wrote push buffer jumps the GPU can't take and drew nothing.
     * An XBE signed with the debug keys runs on a debug kit only, so it gets
     * a debug kit's memory whatever the option says (unless marked for 64):
     * StarCraft Ghost's v1.256 build (flags 1) ran out of 64 MiB loading its
     * first mission ("out of physical memory", then a write to 0). */
    const char *mb = getenv("NC_RAM_MB");
    const char *gv = getenv("XBASED_GVRAM");    /* (Game Vault's choice for this game) */
    uint32_t ram = (mb && atoi(mb) == 128) || (gv && atoi(gv) == 128) ? 128u << 20 : NC_RAM_RETAIL;
    /* A Sega Chihiro game (its boot.id at the disc's root): the machine's
     * 128 MiB and its media board, the program the boot.id names */
    NcChihiroBootId arcade;
    bool chihiro = false;
    if (disc_fd >= 0 && !g_dashboard) {
        NcDisc d;
        memset(&d, 0, sizeof(d));
        const int fd = dup(disc_fd);
        NcDiscFile f;
        uint8_t b[NC_CHIHIRO_BOOTID_SIZE];
        if (fd >= 0 && nc_disc_open(&d, fd)) {
            chihiro = nc_disc_find(&d, "boot.id", &f) && f.size <= sizeof(b) &&
                      nc_disc_read(&d, &f, 0, b, f.size) && nc_chihiro_bootid(b, f.size, &arcade);
            nc_disc_close(&d);
        } else if (fd >= 0) {
            close(fd);
        }
    }
    nc_wheel_force_off();       /* (a Chihiro's wheel motor from the game before) */
    if (chihiro) {
        nc_chihiro_start(&arcade);
        ram = 128u << 20;
    }
    if (disc_fd >= 0 && !g_dashboard && !chihiro) {
        NcDisc d;
        memset(&d, 0, sizeof(d));
        const int fd = dup(disc_fd);
        NcDiscFile f;
        uint8_t h[0x12C];
        if (fd >= 0 && nc_disc_open(&d, fd)) {
            if (nc_disc_find(&d, "default.xbe", &f) && nc_disc_read(&d, &f, 0, h, sizeof(h)) &&
                !memcmp(h, "XBEH", 4)) {
                const uint32_t base = nc_rd32(h + 0x104), size = nc_rd32(h + 0x10C);
                const uint32_t entry = nc_rd32(h + 0x128) ^ 0x94859D4Bu;     /* the debug keys' */
                const bool debug = entry >= base && entry - base < size &&
                                   !((nc_rd32(h + 0x128) ^ 0xA8FC57ABu) - base < size);
                if (nc_rd32(h + 0x124) & 4) {
                    if (ram > NC_RAM_RETAIL) {
                        nc_log("xbased-native", "memory: the title is marked for 64 MiB (as a debug kit runs it): 64 MiB");
                    }
                    ram = NC_RAM_RETAIL;
                } else if (debug && ram == NC_RAM_RETAIL) {
                    ram = 128u << 20;
                    nc_log("xbased-native", "memory: a debug kit's XBE (the debug keys), not marked for 64 MiB: 128 MiB");
                }
            }
            nc_disc_close(&d);
        } else if (fd >= 0) {
            close(fd);
        }
    }
    /* a savestate's kernel objects are where its boot made them (KERN v3
     * moved the pool's first range) */
    nc_kernel_pool_for(g_loadstate[0] ? nc_kern_state_kprocess(g_loadstate) : 0);
    if (!nc_vm_init(&c->vm, ram) || !nc_kernel_init(&c->kernel, &c->vm)) {
        if (disc_fd >= 0) {
            close(disc_fd);     /* (the disc's, taken: nothing else closes it) */
        }
        return boot_failed(nc_vm_why ? nc_vm_why : "The emulated console couldn't be set up.");
    }
    if (g_relaunch) {
        /* the last title's kept memory (D3D's saved display), where it was */
        nc_kernel_av_saved_set(nc_mm_keep_restore(&c->kernel));
    }
    nc_dev_nv2a_init();
    nc_dev_nv2a_set_ram(c->vm.ram_size);   /* PFB_CSTATUS: the memory the GPU reports */
    nc_dev_apu_init(&c->vm); /* before the catch-all, which would claim its window */
    nc_dev_ohci_init(&c->vm);
    nc_dev_aci_init(&c->vm);
    nc_net_start();          /* the network the NIC finds, before it */
    nc_dev_nvnet_init(&c->vm);
    nc_dev_misc_init();
    /* The dashboard boots with no disc (the tray empty); a title from the
     * disc, or the dashboard relaunched from one, has it. */
    if (disc_fd >= 0) {
        if (!nc_disc_open(&c->disc, disc_fd)) {
            close(disc_fd);
            return boot_failed("The game's file isn't an Xbox disc image.");
        }
        if (!chihiro && !g_dashboard) {
            disc_as_own(&c->disc);      /* (before the mods: one of theirs at the same path wins) */
        }
        nc_mods_install(&c->disc);      /* the mods' files and XBE patches, the cheats */
        nc_disc_overlay_seal(&c->disc); /* (the mods' seal it; without any, what disc_as_own added) */
    } else if (!g_dashboard && !g_loadstate[0]) {
        return boot_failed("The game's file can't be opened.");
    }
    /* A relaunch (XLaunchNewImage, the front end starts the core again):
     * the XBE the saved launch data page names, and the page for the title. */
    static uint8_t page[NC_LAUNCH_PAGE];
    bool have_page = false;
    char xbe_path[NC_LAUNCH_PAGE] = "\\default.xbe", launch_dir[256] = "";
    if (g_boot_xbe[0] && !chihiro && !g_dashboard) {
        /* another of the disc's programs, as a launcher on it starts them
         * (Dead or Alive Ultimate's two games on either disc, #632) */
        snprintf(xbe_path, sizeof(xbe_path), "%s", g_boot_xbe);
        snprintf(c->kernel.image_path, sizeof(c->kernel.image_path), "\\Device\\CdRom0%s", xbe_path);
        nc_log("xbased-native", "booting the disc's %s", xbe_path);
    }
    if (chihiro) {
        snprintf(xbe_path, sizeof(xbe_path), "%s%s", arcade.exe[0] == '\\' ? "" : "\\", arcade.exe);
        snprintf(c->kernel.image_path, sizeof(c->kernel.image_path), "\\Device\\CdRom0%s", xbe_path);
    }
    if (g_dashboard) {
        const char *dash = g_hdd_xbe[0] ? g_hdd_xbe : NC_DASHBOARD_PATH;
        snprintf(xbe_path, sizeof(xbe_path), "%s", dash);
        snprintf(c->kernel.image_path, sizeof(c->kernel.image_path), "%s", dash);
        if (g_hdd_xbe[0]) {
            nc_log("xbased-native", "booting the hard disk's %s", dash);
        }
    }
    if (g_loadstate[0]) {
        /* a savestate: the XBE it was running (a relaunched title's own, the
         * dashboard's) */
        NcStateInfo info;
        static const char cd[] = "\\Device\\CdRom0";
        static const char hd[] = "\\Device\\Harddisk0\\";
        if (!nc_state_read_info(g_loadstate, &info)) {
            nc_hle_set_fatal(NC_FATAL_STATE, "the savestate can't be read");
            return false;
        }
        if ((!strncasecmp(info.xbe_path, cd, sizeof(cd) - 1) && info.xbe_path[sizeof(cd) - 1] == '\\') ||
            !strncasecmp(info.xbe_path, hd, sizeof(hd) - 1)) {
            snprintf(xbe_path, sizeof(xbe_path), "%s", info.xbe_path);
            snprintf(c->kernel.image_path, sizeof(c->kernel.image_path), "%s", info.xbe_path);
        }
        nc_log("xbased-native", "savestate: booting %s for %s", xbe_path, g_loadstate);
    } else if (g_relaunch) {
        /* the page the run before handed over (ex.c), taken: a boot after
         * this one doesn't see it again */
        bool test_run = false;
        have_page = nc_kernel_relaunch_take(page, &test_run);
        if (have_page) {
            nc_chihiro_set_test_run(test_run);  /* a Chihiro's test mode (ex.c) */
        }
        if (have_page && nc_kernel_launch_xbe(page, xbe_path, sizeof(xbe_path))) {
            snprintf(c->kernel.image_path, sizeof(c->kernel.image_path), "%s", xbe_path);
            nc_kernel_launch_dir(page, launch_dir, sizeof(launch_dir));
            nc_log("xbased-native", "relaunch: %s (launch type %u)", c->kernel.image_path,
                   *(const uint32_t *)page);
        } else {
            have_page = false;
            if (!g_boot_xbe[0] || g_dashboard) {
                snprintf(xbe_path, sizeof(xbe_path), "%s", g_dashboard ? NC_DASHBOARD_PATH : "\\default.xbe");
                snprintf(c->kernel.image_path, sizeof(c->kernel.image_path), "%s", g_dashboard ? NC_DASHBOARD_PATH : "");
            }
            nc_log("xbased-native", "relaunch: no launch data page, booting %s", xbe_path);
        }
    }
    /* a disc XBE with a title update installed: the update (a savestate's
     * memory is the XBE it ran, booted as it was) */
    static char update[NC_LAUNCH_PAGE];
    if (!g_loadstate[0] && disc_fd >= 0 && title_update(&c->disc, xbe_path, update, sizeof(update))) {
        snprintf(xbe_path, sizeof(xbe_path), "%s", update);
        snprintf(c->kernel.image_path, sizeof(c->kernel.image_path), "%s", update);
    }
    if (!nc_xbe_load(&c->vm, &c->disc, xbe_path, &c->kernel, &c->xbe)) {
        char why[256], host[512];
        if (nc_vm_why) {
            return boot_failed(nc_vm_why);  /* the host's memory where the XBE goes */
        }
        if (!strcasecmp(xbe_path, NC_DASHBOARD_PATH) && !nc_io_host_file(xbe_path, host, sizeof(host))) {
            return boot_failed("The dashboard isn't installed: its files (xboxdash.xbe and its folders) go on "
                               "the hard disk's C: drive.");
        }
        const char *name = strrchr(xbe_path, '\\');
        snprintf(why, sizeof(why), "The game's program (%s) can't be loaded: it's damaged, or xbased doesn't support "
                 "it yet.", name ? name + 1 : xbe_path);
        return boot_failed(why);
    }
    if (chihiro) {
        /* no hard disk to set up (the init flags' 8), as the Chihiro's own
         * kernel marks its games before they start */
        const uint32_t flags = c->xbe.info.base + 0x124;
        nc_vm_wr32(&c->vm, flags, nc_vm_rd32(&c->vm, flags) | 8u);
    }
    nc_kernel_title_loaded(&c->kernel, &c->disc, &c->xbe.file, c->xbe.fd, c->xbe.info.base,
                           c->xbe.info.sizeof_image);
    if (launch_dir[0]) {
        nc_io_set_launch_dir(launch_dir);
    }
    if (have_page) {
        nc_kernel_launch_page_restore(&c->kernel, page);
    } else if (!g_relaunch && !g_loadstate[0]) {
        nc_kernel_disc_boot_page(&c->kernel);
    }
    nc_kernel_title_fixups(&c->kernel, &c->xbe.info);
    {
        /* the titles that need the drives' own speed, by id or by the
         * certificate's title name (another edition, another id) */
        char name[41] = "";
        const uint32_t cert = nc_vm_rd32(&c->vm, c->xbe.info.base + 0x118);
        /* the certificate's title name (40 characters at +0xC) whole inside the headers that were loaded */
        if (cert >= c->xbe.info.base && c->xbe.info.sizeof_headers >= 0xC + 82 &&
            cert - c->xbe.info.base <= c->xbe.info.sizeof_headers - (0xC + 82)) {
            for (unsigned i = 0; i < 40; i++) {
                const uint16_t ch = (uint16_t)(nc_vm_rd32(&c->vm, cert + 0xC + 2 * i) & 0xFFFF);
                if (!ch) {
                    break;
                }
                name[i] = ch < 0x80 ? (char)ch : '?';
            }
        }
        nc_io_title_device_time(c->xbe.info.title_id, name);
        nc_dev_nv2a_title_pace(c->xbe.info.title_id, name);
    }

    NcCpuConfig cfg = {
        .membase = c->vm.base,
        .sysop = nc_kernel_sysop,
        .opaque = &c->kernel,
        .hook_query = core_hook_query,
        .code_page = core_code_page,
        .idt_base = c->kernel.idt_va,
        .idt_limit = 0x7FF,
        .gdt_base = c->kernel.gdt_va,
        .gdt_limit = NC_GDT_LIMIT,
        .spin_waits = spin_waits_on(),
#ifdef NC_VM_GROUPS
        .grp_win = nc_vm_grp_win(),
#endif
    };
    c->cpu = nc_cpu_create(&cfg, c->kernel.kpcr_va);
    if (!c->cpu) {
        return boot_failed("The emulated CPU couldn't start.");
    }
    nc_mods_bind(&c->vm, c->cpu, &c->xbe.info);

    uint32_t stack = MAIN_STACK_SIZE;
    if (c->xbe.stack_commit > stack) {
        stack = nc_align_up(c->xbe.stack_commit, NC_PAGE);
    }
    /* a cheat file chosen for this title (core/xcheat.c): run before the entry point */
    const uint32_t start = g_loadstate[0] ? c->xbe.info.entry
                                          : nc_xcheat_install(&c->kernel, &c->vm, c->xbe.info.entry, c->xbe.info.title_id);
    g_boot = nc_kernel_boot_thread(&c->kernel, c->cpu, start, stack);
    if (!g_boot) {
        return boot_failed("The emulated CPU couldn't start.");
    }
    nc_log("xbased-native", "stage S1 entry %08x, stack %08x-%08x, fs %08x",
           c->xbe.info.entry, g_boot->stack_limit, g_boot->stack_base, c->kernel.kpcr_va);

    /* The HLE GPU layer: its hooks come from the title's signature scan. */
    c->kernel.hle_hook = nc_hle_hook;
    c->kernel.hle_after_sysop = nc_hle_after_sysop;
    nc_hle_boot(&c->kernel, &c->vm, c->cpu, &g_boot->ctx);
    nc_state_attach(c);
    if (g_loadstate[0]) {
        const char *err = nc_state_load(g_loadstate);
        if (err) {
            char why[384];
            snprintf(why, sizeof(why), "The savestate couldn't be loaded: %s.", err);
            nc_hle_set_fatal(NC_FATAL_STATE, why);
            return false;
        }
        nc_kernel_loaded_fixups(&c->kernel);
        nc_mods_after_load(&c->kernel, c->kernel.image_path);
        g_loaded = true;
    }
    /* the disc into memory (#696): here, once the title's GPU is up, the
     * app's progress on the screen meanwhile */
    nc_disc_load_ram(&c->disc);
    nc_disc_keep(&c->disc);
    return true;
}

void nc_core_run(NcCore *c)
{
    /* The guest thread's short host waits (a Sleep(0) poll that went on, the
     * idle CPU) end when they should: Linux lets a normal thread's timed
     * wait run 50 us late by default. */
    prctl(PR_SET_TIMERSLACK, 1000UL, 0, 0, 0);
    /* a savestate: the thread it was running, or the scheduler first */
    const NcCpuContext *start = g_loaded ? nc_kstate_start_context(&c->kernel) : &g_boot->ctx;
    nc_cpu_run(c->cpu, start ? start : &g_boot->ctx);
    const NcKernel *k = &c->kernel;
    if (k->stop) {
        nc_log("xbased-native", "stop: %s", k->stop_reason);
    } else {
        nc_log("xbased-native", "stop: guest executed HLT");
    }
    unsigned threads = 0;
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        threads += k->threads[i].state != NC_T_FREE;
    }
    const NcKExport *first = nc_kernel_export(k->first_ordinal);
    nc_log("xbased-native", "summary stage=%s kernel_calls=%llu first_call=%s threads=%u",
           k->first_ordinal ? "S2" : "S1", (unsigned long long)k->calls,
           first ? first->name : "-", threads);
}

/* Hooked guest addresses: the HLE GPU's functions and device-access sites. */
static bool core_hook_query(void *opaque, uint32_t eip)
{
    return nc_x86mmio_is_site(eip) || nc_hle_hook_query(opaque, eip);
}

/* Code a title writes over: translated code has to go when its guest bytes
 * change, which nothing else here notices (the CPU translates once). Tomb
 * Raider Legend ships parts of its .text as NOPs and loads its levels' and
 * objects' code there as it goes, through the 0x80000000 view, over code it
 * ran before: the old translations ran on, and it died a little further in
 * each time (a call with a size for a pointer, a jump to nowhere). A page of
 * the XBE's executable, read-only sections is watched from its first translated block:
 * write-protected as the dirty tracking protects pages (every view), its
 * first store (hle/dirty.c) drops its translations. A page written over again
 * and again (data beside code: CODE_HITS_MAX times within CODE_HITS_WINDOW)
 * stops being watched; one written now and then stays watched however long
 * a title runs, and on one given up the blocks look at their own code each
 * time they run (NcCpuConfig code_page): Scaler's heap has its scripts' code
 * beside their data. Tomb Raider: Legend loads its objects' code into the same
 * pages at each checkpoint of the Peru bike chase (a retry too, a couple of
 * times each): 64 times in all, 6 to 18 minutes in, and a page was given
 * up; its next load ran the code from before, and the title jumped to 0 or
 * 1 seconds later (#510). */
#define CODE_GIVEN_UP 2u
#define CODE_HITS_MAX 64u
#define CODE_HITS_WINDOW 30000000000ull    /* ns */
static NcKernel *g_code_k;
static uint32_t *g_code_va;     /* per physical page: its VA | 1 while watched, CODE_GIVEN_UP */
static uint8_t *g_code_hits;
static uint64_t *g_code_t0;     /* ... the first of its hits within the window (ns) */

/* Phantasy Star Online runs the programs its server sends where it received
 * them, in its heap, one after the other at the same address: the first
 * one's translation ran for the next, returned the version the server had
 * asked for in eax, and the title died at a write to that value + 0x330 on
 * the way to the lobby (#658). Code a title put in its own memory outside
 * the XBE is watched as the XBE's is, and in the XBE's zero-filled memory:
 * Scaler makes its scripts' code as it loads each level, in a heap that is
 * one 23 MiB array of its .data (#894). */
enum { CODE_NOT, CODE_XBE, CODE_OWN };

static int code_watch_kind(NcKernel *k, uint32_t va)
{
    const uint32_t base = k->xbe_base;
    if (!base || nc_vm_phys(k->vm, base + 0x120) == UINT32_MAX) {
        return CODE_NOT;
    }
    const uint32_t nsec = nc_vm_rd32(k->vm, base + 0x11C), secs = nc_vm_rd32(k->vm, base + 0x120);
    bool in_xbe = false, zeroed = false;
    for (uint32_t i = 0; i < nsec && i < 256; i++) {
        const uint32_t o = secs + i * 0x38;
        if (nc_vm_phys(k->vm, o + 0x0C) == UINT32_MAX) {
            return CODE_NOT;
        }
        const uint32_t flags = nc_vm_rd32(k->vm, o), sva = nc_vm_rd32(k->vm, o + 4), size = nc_vm_rd32(k->vm, o + 8);
        const uint32_t raw = nc_vm_rd32(k->vm, o + 0x10);
        if ((uint64_t)va + NC_PAGE > sva && va < (uint64_t)sva + size) {
            /* (not a writable one: the XDK's libraries keep their data
             * beside their code there, D3D's and DSOUND's pages written all
             * the time) */
            if ((flags & HLE_XBE_SEC_EXECUTABLE) && !(flags & HLE_XBE_SEC_WRITABLE)) {
                return CODE_XBE;
            }
            if ((flags & HLE_XBE_SEC_WRITABLE) && va >= (uint64_t)sva + raw) {
                zeroed = true;
            } else {
                in_xbe = true;
            }
        }
    }
    const uint64_t image_end = nc_align_up(base + nc_vm_rd32(k->vm, base + 0x10C), NC_PAGE);
    /* (the title's half of the address space: no stacks, no kernel) */
    return !in_xbe && (zeroed || (va < 0x80000000u && va >= image_end)) ? CODE_OWN : CODE_NOT;
}

static bool core_code_page(void *opaque, uint32_t va)
{
    NcKernel *k = opaque;
    const uint32_t pa = nc_vm_phys(k->vm, va);
    if (pa == UINT32_MAX || pa >= k->vm->ram_size) {
        return false;
    }
    if (!g_code_va) {
        g_code_va = calloc(k->vm->ram_size / NC_PAGE, sizeof(*g_code_va));
        g_code_hits = calloc(k->vm->ram_size / NC_PAGE, 1);
        g_code_t0 = calloc(k->vm->ram_size / NC_PAGE, sizeof(*g_code_t0));
        if (!g_code_va || !g_code_hits || !g_code_t0) {
            return false;
        }
        g_code_k = k;
    }
    const uint32_t pg = pa / NC_PAGE;
    if (g_code_va[pg] == CODE_GIVEN_UP) {
        return true;
    }
    const int kind = code_watch_kind(k, va);
    if (kind == CODE_NOT) {
        return false;
    }
    g_code_va[pg] = (va & ~(NC_PAGE - 1)) | 1u;
    if (kind == CODE_XBE) {
        hle_host_mem_test_and_clear(pa & ~(NC_PAGE - 1), NC_PAGE);
    } else {
        /* (that it was written kept: the GPU's trackers may hold its data) */
        hle_host_mem_rearm(pa & ~(NC_PAGE - 1), NC_PAGE);
    }
    return false;
}

void nc_core_code_written(uint32_t pa)
{
    if (!g_code_va || !g_code_k || pa >= g_code_k->vm->ram_size) {
        return;
    }
    const uint32_t pg = pa / NC_PAGE, w = g_code_va[pg];
    if (!(w & 1u)) {
        return;
    }
    if (!nc_cpu_on_own_thread(g_code_k->cpu)) {
        static unsigned s_other;        /* (guest stores run on the CPU's thread) */
        if (s_other++ < 4) {
            nc_log("xbased-native", "cpu: code at %08x written from another thread: left as it is", w & ~(NC_PAGE - 1));
        }
        return;
    }
    g_code_va[pg] = 0;
    nc_cpu_invalidate(g_code_k->cpu, w & ~(NC_PAGE - 1), NC_PAGE);
    static unsigned s_logged;
    if (s_logged++ < 8) {
        nc_log("xbased-native", "cpu: code at %08x written over (pa %08x): its translations dropped (first 8 logged)",
               w & ~(NC_PAGE - 1), pa & ~(NC_PAGE - 1));
    }
    const uint64_t now = nc_ke_now_ns();
    if (!g_code_hits[pg] || now - g_code_t0[pg] > CODE_HITS_WINDOW) {
        g_code_t0[pg] = now;            /* (a new window) */
        g_code_hits[pg] = 0;
    }
    if (++g_code_hits[pg] >= CODE_HITS_MAX) {
        g_code_va[pg] = CODE_GIVEN_UP;
        nc_log("xbased-native", "cpu: code page %08x written over %u times in %.1f s: its code looked at as it runs",
               w & ~(NC_PAGE - 1), CODE_HITS_MAX, (double)(now - g_code_t0[pg]) / 1e9);
    }
}

/* A fault in translated code the core can't take as the guest's: where the
 * guest was, and what it was doing, before the process goes down with it.
 * Faults elsewhere are left to the process's own handling, unreported. */
static bool fault_report(NcCore *c, uintptr_t pc, uint64_t va, const char *what)
{
    /* only translated code's: a fault elsewhere in the process is not the guest's */
    uint32_t eip;
    if (!nc_cpu_sample_pc(c->cpu, pc, &eip) || !eip) {
        return false;
    }
    nc_log("xbased-native", "host fault: %s at guest %08llx, eip %08x (host pc %p)", what,
           (unsigned long long)va, eip, (void *)pc);
    nc_kernel_dump_recent(-1);
    nc_kernel_dump_threads(&c->kernel, -1);
    return false;
}

/* bumped from the fault handlers of any thread (atomically), read by the stats */
uint64_t g_nc_faults_dirty, g_nc_faults_mmio;

static struct {
    uint32_t eip, n;
} g_mfs[16];

static void mmio_fault_sample(uint32_t eip)
{
    if (__atomic_load_n(&g_nc_faults_mmio, __ATOMIC_RELAXED) & 63) {
        return;
    }
    unsigned k = 0;
    while (k < 16 && g_mfs[k].n && g_mfs[k].eip != eip) {
        k++;
    }
    if (k < 16) {
        g_mfs[k].eip = eip;
        g_mfs[k].n++;
    }
}

unsigned nc_mmio_fault_top(uint32_t *eips, uint32_t *counts, unsigned max)
{
    unsigned n = 0;
    for (; n < max; n++) {
        int best = -1;
        for (unsigned k = 0; k < 16; k++) {
            if (g_mfs[k].n && (best < 0 || g_mfs[k].n > g_mfs[best].n)) {
                best = (int)k;
            }
        }
        if (best < 0) {
            break;
        }
        eips[n] = g_mfs[best].eip;
        counts[n] = g_mfs[best].n * 64;
        g_mfs[best].n = 0;
    }
    memset(g_mfs, 0, sizeof(g_mfs));
    return n;
}

bool nc_core_fault(NcCore *c, int sig, siginfo_t *info, void *ucontext)
{
    if (sig == SIGILL) {
        return false;
    }
    const uintptr_t pc = nc_cpu_context_pc(ucontext);
    if (sig == SIGFPE) {
        /* A guest DIV/IDIV's divide error (fault_win.c): to the title's
         * handlers, as the Xbox kernel hands it (a divisor of zero, or a
         * quotient that doesn't fit: si_code says which); with none, said
         * where it happened rather than leaving the process gone unlogged. */
        NcFrame *df = nc_cpu_fault_frame(c->cpu, ucontext);
        if (df && (nc_kernel_trap(&c->kernel, df, 0, nc_frame_eip(df)) ||
                   nc_seh_fault(&c->kernel, df, info->si_code == NC_FPE_OVERFLOW ? NC_STATUS_INTEGER_OVERFLOW
                                                                                 : NC_STATUS_INTEGER_DIVIDE_BY_ZERO,
                                nc_frame_eip(df), 0, 0, 0))) {
            nc_cpu_fault_resume(c->cpu, ucontext);
            return true;
        }
        return fault_report(c, pc, 0, "divide error");
    }
#ifdef NC_VM_GROUPS
    /* host pages larger than the guest's: a neighbour's protection's fault
     * made by the host, or taken as that guest page's own (vm.c) */
    siginfo_t grp_si;
    uint32_t grp_at;
    switch (nc_vm_grp_fault(&c->vm, info, ucontext, nc_hle_guest_stored, nc_hle_beside_stored, &grp_at)) {
    case 1:
        if (nc_vm_grp_win_at(nc_vm_guest_of(&c->vm, info->si_addr))) {
            nc_cpu_grp_slow(c->cpu, pc);    /* (a page with a view: its block may take it) */
        }
        return true;
    case 2:
        grp_si = *info;
        grp_si.si_addr = c->vm.base + grp_at;
        info = &grp_si;
        break;
    default:
        break;
    }
#endif
    {   /* NC_WATCHPA: a guest store to the watched RAM, with its EIP */
        const uint64_t gva = nc_vm_guest_of(&c->vm, info->si_addr);
        const uint32_t gpa = gva != UINT64_MAX ? nc_vm_phys(&c->vm, (uint32_t)gva) : UINT32_MAX;
        if (gpa != UINT32_MAX && nc_hle_watch_pa(gpa)) {
            nc_hle_watch_store((uint32_t)gva, gpa, nc_cpu_guest_eip_at(c->cpu, pc), 0);
            static unsigned framed;
            NcFrame *wf = framed < 20 ? nc_cpu_fault_frame(c->cpu, ucontext) : NULL;
            if (wf) {
                /* the stack's words that look like the title's code: return addresses */
                framed++;
                char fr[400];
                int n = 0;
                const uint32_t esp = nc_frame_gpr(wf, NC_ESP);
                for (uint32_t i = 0; i < 160 && n < (int)sizeof(fr) - 12; i++) {
                    const uint32_t a = esp + 4 * i;
                    if (nc_vm_phys(&c->vm, a) == UINT32_MAX) {
                        break;
                    }
                    const uint32_t w = nc_vm_rd32(&c->vm, a);
                    if (w >= 0x11000 && w < 0x160000) {
                        n += snprintf(fr + n, sizeof(fr) - (size_t)n, " %x:%08x", i * 4, w);
                    }
                }
                nc_log("xbased-native-watch", "  esp %08x stack%s", esp, fr);
            }
        }
    }
    if (nc_hle_dirty_fault(info, ucontext)) {
        __atomic_fetch_add(&g_nc_faults_dirty, 1, __ATOMIC_RELAXED);
        return true;
    }
    if (nc_mmio_fault(&c->vm, info, ucontext)) {
        __atomic_fetch_add(&g_nc_faults_mmio, 1, __ATOMIC_RELAXED);
        mmio_fault_sample(nc_cpu_guest_eip_at(c->cpu, pc));
        /* From translated code: that instruction is hooked from now on. */
        nc_x86mmio_note(nc_cpu_guest_eip_at(c->cpu, pc));
        return true;
    }
    /* A guest page the guest doesn't have: the title's page tables may map
     * it since the last flush (the access runs again), or else from
     * translated code the title's page-fault handler, if it has one, maps it.
     * An access past the window's ends is the guest's at the wrapped address
     * (Forza after a race: [0xFFFFFFC4 + 0x60], a NULL list entry's field):
     * the title's fault when that page is missing, as on the Xbox. */
    uint64_t va = nc_vm_guest_of(&c->vm, info->si_addr);
    const uint64_t wrapped = va == UINT64_MAX ? nc_vm_guest_of_wrapped(&c->vm, info->si_addr) : UINT64_MAX;
    if (wrapped != UINT64_MAX) {
        va = wrapped;
    }
    if (sig != SIGSEGV || va == UINT64_MAX) {
        return fault_report(c, pc, (uint64_t)(uintptr_t)info->si_addr, "outside the guest");
    }
    /* A store to a page the title made read-only (PAGE_READONLY): its fault,
     * as a missing page's below. Rainbow Six: Lockdown commits the pages of
     * its own swapped memory read-only and takes a store's fault as the page
     * written, which it then writes to its swap file before it lets the page
     * go (#275). */
    const bool ro_store = nc_vm_phys(&c->vm, (uint32_t)va) != UINT32_MAX && wrapped == UINT64_MAX &&
                          nc_vm_guest_ro_has(&c->vm, (uint32_t)va);
    if (nc_vm_phys(&c->vm, (uint32_t)va) != UINT32_MAX && !ro_store) {
        return fault_report(c, pc, va, wrapped != UINT64_MAX ? "wrapped, to a mapped page" : "mapped page");
    }
    if (!ro_store && nc_paging_fault(&c->kernel, (uint32_t)va)) {
        /* mapped now; the wrapped access would only fault again */
        return wrapped == UINT64_MAX || fault_report(c, pc, va, "wrapped, to a page the tables map");
    }
    NcFrame *f = nc_cpu_fault_frame(c->cpu, ucontext);
    if (!f) {
        nc_kernel_call_fault(&c->kernel, (uint32_t)va, ro_store || nc_cpu_fault_is_write(ucontext));
        return false;
    }
    if (wrapped != UINT64_MAX) {
        nc_log("xbased-native", "guest fault at %08x (wrapped address), eip %08x", (uint32_t)va,
               nc_frame_eip(f));
    }
    if (!nc_kernel_page_fault(&c->kernel, f, (uint32_t)va, ro_store || nc_cpu_fault_is_write(ucontext))) {
        /* no page-fault handler of the title's: an access violation, to the
         * thread's exception handlers (a __try around a probe, a title's own
         * crash handler), as the Xbox kernel raises it */
        const bool write = ro_store || nc_cpu_fault_is_write(ucontext);
        const uint32_t at = nc_frame_eip(f);
        if (!nc_seh_fault(&c->kernel, f, NC_STATUS_ACCESS_VIOLATION, at, 2, write, (uint32_t)va)) {
            return fault_report(c, pc, va, "the title doesn't handle it");
        }
        static unsigned told;
        if (told++ < 4) {
            /* the first few with what led to them: a title that goes on may still be lost */
            nc_log("xbased-native", "guest access violation: %s of %08x at eip %08x, taken by the title's handlers",
                   write ? "write" : "read", (uint32_t)va, at);
            nc_kernel_dump_recent(-1);
        }
    }
    nc_cpu_fault_resume(c->cpu, ucontext);
    return true;
}

void nc_core_stop(NcCore *c, const char *why)
{
    nc_kernel_stop_guest(&c->kernel, why);     /* (asked before the boot: at its first kernel entry) */
    nc_disc_abort();    /* (a boot reading the whole disc into memory, a read on the network) */
}

const char *volatile nc_core_end_step;
volatile uint32_t nc_core_end_beat;
void (*volatile nc_core_end_stuck)(void);

/* The last of a run, undone behind its end by a thread of its own: the
 * code translated for the title and the guest's memory maps. They grow with
 * what the title ran (two minutes into Fable the two took a handheld 36 ms,
 * most of what was left of the way back to the dashboard) and nothing there
 * needs them gone, so leaving a game doesn't wait for them; the next run
 * does (nc_core_left_wait). */
typedef struct Left {
    NcCpu *cpu;
    NcVm vm;
} Left;
static pthread_t g_left;
static bool g_left_on;

static void *left_thread(void *arg)
{
    Left *l = arg;
    nc_cpu_destroy(l->cpu);
    nc_vm_end(&l->vm);  /* (last: nothing maps the guest's memory after it) */
    free(l);
    return NULL;
}

static void left_start(NcCore *c)
{
    Left *l = malloc(sizeof(*l));
    if (l) {
        l->cpu = c->cpu;
        l->vm = c->vm;
        g_left_on = pthread_create(&g_left, NULL, left_thread, l) == 0;
        if (!g_left_on) {
            free(l);
        }
    }
    if (!g_left_on) {
        nc_cpu_destroy(c->cpu);
        nc_vm_end(&c->vm);
    }
}

void nc_core_left_wait(void)
{
    if (g_left_on) {
        pthread_join(g_left, NULL);
        g_left_on = false;
    }
}

void nc_core_end(NcCore *c, bool relaunch)
{
    /* every thread that calls into the guest, the kernel or the devices
     * stopped first, then each part reset as a new process has it */
    nc_core_end_step = "the GPU's stop";
    nc_hle_stop();
    nc_core_end_step = "the devices' stop";
    nc_dev_stop();
    nc_core_end_step = "the kernel's stop";
    nc_kernel_stop(&c->kernel);
    nc_core_end_step = "the GPU's reset";
    nc_hle_end();
    nc_core_end_step = "the devices' reset";
    nc_dev_end();
    nc_core_end_step = "the kernel's reset";
    nc_kernel_end(&c->kernel);
    if (c->xbe.fd > 0) {
        nc_fs_close(c->xbe.fd);     /* (a hard disk program's file) */
    }
    nc_core_end_step = "the core's reset";
    if (!relaunch) {
        nc_kernel_handoff_drop();
    }
    nc_core_fault_install(NULL);
    nc_state_end();
    nc_mods_end();
    nc_xcheat_end();
    nc_debug_reset();
    nc_props_reset();
    nc_disc_close(&c->disc);
    nc_disc_end();
    free(g_code_va);
    free(g_code_hits);
    free(g_code_t0);
    g_code_va = NULL;
    g_code_hits = NULL;
    g_code_t0 = NULL;
    g_code_k = NULL;
    memset(g_mfs, 0, sizeof(g_mfs));
    __atomic_store_n(&g_nc_faults_dirty, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_nc_faults_mmio, 0, __ATOMIC_RELAXED);
    left_start(c);
    g_boot = NULL;
    g_loaded = false;
    g_relaunch = false;
    g_dashboard = false;
    g_hdd_xbe[0] = 0;
    g_loadstate[0] = 0;
    g_boot_xbe[0] = 0;
    memset(c, 0, sizeof(*c));
    c->disc.fd = -1;
    nc_core_end_step = NULL;
}
