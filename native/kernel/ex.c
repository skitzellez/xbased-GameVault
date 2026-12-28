/*
 * xbased native core — executive, HAL, AV and title services.
 *
 * Ex pool and non-volatile (EEPROM) settings, XBE section loading, object
 * references, DbgPrint, the HAL and AV calls the titles make, and the DPC and
 * interrupt objects (recorded; their guest routines run once the core can
 * call into guest code).
 */
#include "native/kernel/kernel.h"
#include "native/kernel/present_params.h"
#include "native/arcade/chihiro.h"
#include "native/arcade/jvs.h"
#include "native/core/devenv.h"
#include "native/core/xbe_load.h"
#include "native/core/xdvdfs.h"
#include "native/dev/dev.h"
#include "native/kernel/save_mac.h"
#include "native/kernel/save_sig.h"
#include "native/kernel/xc_crypto.h"
#include "native/net/net.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define POOL_HDR 16u  /* our header before each Ex pool block: its size, then POOL_PAGES */
#define POOL_PAGES 0x53454741u /* "AGES": a block of whole pages, not in the pool */

/* ------------------------------------------------------------------ pool */

/* A block of a page or more takes whole pages of its own and gives them back
 * when freed, as the kernel's pool does (MiAllocatePoolPages): in the pool,
 * a large temporary buffer grew it for good, and that memory never went
 * back to the title (JSRF's stage loads ran out of RAM). Its pages fill a
 * hole (nc_vm_alloc_phys_block), not the top of the highest free run. */
static uint32_t pool_alloc(NcKernel *k, uint32_t size)
{
    if (size > k->vm->ram_size) {
        return 0;                       /* more than there is (and near 4 GiB the sums below wrapped to a few bytes) */
    }
    if (size + POOL_HDR > NC_PAGE) {
        const uint32_t len = nc_align_up(size + POOL_HDR, NC_PAGE);
        uint32_t pa = nc_vm_alloc_phys_block(k->vm, len);
        if (pa == UINT32_MAX && nc_mm_make_room(k, len)) {
            pa = nc_vm_alloc_phys_block(k->vm, len);
        }
        if (pa != UINT32_MAX) {
            const uint32_t p = NC_CONTIG_WINDOW | pa;
            nc_vm_kpool(k->vm, pa, len);
            memset(nc_vm_host(k->vm, p), 0, len);
            nc_vm_wr32(k->vm, p, size);
            nc_vm_wr32(k->vm, p + 4, POOL_PAGES);
            k->pool_ex += len;
            return p + POOL_HDR;
        }
    }
    uint32_t p = nc_pool_alloc(k, size + POOL_HDR);
    if (!p) {
        return 0;
    }
    nc_vm_wr32(k->vm, p, size);
    k->pool_ex += size + POOL_HDR;
    return p + POOL_HDR;
}

/* ExAllocatePool(NumberOfBytes) */
static uint64_t ExAllocatePool(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return pool_alloc(k, a[0]);
}

/* ExAllocatePoolWithTag(NumberOfBytes, Tag) */
static uint64_t ExAllocatePoolWithTag(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return pool_alloc(k, a[0]);
}

/* ExFreePool(P) */
static uint64_t ExFreePool(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (a[0]) {
        const uint32_t hdr = a[0] - POOL_HDR;
        const uint32_t size = nc_vm_rd32(k->vm, hdr) + POOL_HDR;
        if (nc_vm_rd32(k->vm, hdr + 4) == POOL_PAGES) {
            const uint32_t len = nc_align_up(size, NC_PAGE);
            nc_vm_wr32(k->vm, hdr + 4, 0);
            k->pool_ex -= len;
            nc_vm_free_phys(k->vm, hdr & ~NC_CONTIG_WINDOW, len);
        } else {
            k->pool_ex -= size;
            nc_pool_free(k, hdr, size);
        }
    }
    return 0;
}

/* ExQueryPoolBlockSize(PoolBlock) */
static uint64_t ExQueryPoolBlockSize(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return nc_vm_rd32(k->vm, a[0] - POOL_HDR);
}

/* ------------------------------------------------- non-volatile settings */

/* The console's EEPROM (256 bytes), kept as <hdd>/eeprom.bin so it stays the
 * same from boot to boot, like the chip: titles sign saves with keys derived
 * from it (XAPI reads the whole image, XC_MAX_ALL, for console-bound
 * signatures), and a different one each boot makes every save "damaged".
 * Every setting is served from this one image. Layout: encrypted section
 * (hash 0x00, confounder 0x14, HD key 0x1C, game region 0x2C), factory
 * section (checksum 0x30, serial 0x34, MAC 0x40, online key 0x48, AV region
 * 0x58), user section (checksum 0x60, time zone 0x64-0x8F, language 0x90,
 * video 0x94, audio 0x98, parental games 0x9C / password 0xA0 / movies 0xA4,
 * online addresses 0xA8-0xB7, misc 0xB8, DVD region 0xBC). */
#define EEPROM_SIZE 0x100u
#define REG_BINARY 3
#define REG_DWORD 4
#define XC_MAX_OS 0xFFu                 /* the user section, whole */
#define XC_MAX_FACTORY 0x1FFu           /* the factory section, whole */
#define XC_ENCRYPTED_SECTION 0xFFFEu
#define XC_MAX_ALL 0xFFFFu

typedef struct NvSetting {
    uint16_t index, offset, size;
} NvSetting;

/* The time zone's settings where the chip has them (bias 0x64, standard and
 * daylight names 0x68 / 0x6C, their dates 0x78 / 0x7C, their biases 0x88 /
 * 0x8C), as the dashboard saves them (the user section whole, XC_MAX_OS) and
 * XAPI reads them: XC_TZ_STD_DATE, STD_BIAS, DLT_NAME and DLT_DATE were at
 * 0x6C, 0x78, 0x7C and 0x88, another setting's bytes. */
static const NvSetting k_nv[] = {
    {0x00, 0x64, 4}, {0x01, 0x68, 4},  {0x02, 0x78, 4},  {0x03, 0x88, 4},  {0x04, 0x6C, 4},
    {0x05, 0x7C, 4}, {0x06, 0x8C, 4},  {0x07, 0x90, 4},  {0x08, 0x94, 4},  {0x09, 0x98, 4},
    {0x0A, 0x9C, 4}, {0x0B, 0xA0, 4},  {0x0C, 0xA4, 4},  {0x0D, 0xA8, 4},  {0x0E, 0xAC, 4},
    {0x0F, 0xB0, 4}, {0x10, 0xB4, 4},  {0x11, 0xB8, 4},  {0x12, 0xBC, 4},
    {0x100, 0x34, 12}, {0x101, 0x40, 6}, {0x102, 0x48, 16}, {0x103, 0x58, 4}, {0x104, 0x2C, 4},
    /* the sections whole: Splinter Cell Chaos Theory reads the user section
     * (XC_MAX_OS) and, refused, asked again and again */
    {XC_MAX_OS, 0x60, 0x60}, {XC_MAX_FACTORY, 0x30, 0x30},
    {XC_ENCRYPTED_SECTION, 0x00, 0x30}, {XC_MAX_ALL, 0x00, EEPROM_SIZE},
};

/* The image the titles see (g_eeprom: the stored one with this run's
 * settings, the app's, over it) and the stored one (g_eeprom_disk, what
 * <hdd>/eeprom.bin holds). A title's ExSaveNonVolatileSetting goes to both;
 * this run's settings (a game's own language, the regions of the running
 * title, the English a disc without the language gets) never reach the
 * file, which keeps the console's settings as the app and the titles set
 * them (the app reads them back: app/ui/console_cfg.c). */
static uint8_t g_eeprom[EEPROM_SIZE];
static uint8_t g_eeprom_disk[EEPROM_SIZE];
static bool g_eeprom_ready;

/* The app's video settings (nc_kernel_set_video). */
static int64_t g_video_flags = -1;
static int g_av_pack = NC_AV_PACK_HDTV;

void nc_kernel_set_video(int64_t flags, int av_pack)
{
    g_video_flags = flags;
    g_av_pack = av_pack;
}

/* The app's language (nc_kernel_set_language); 0 keeps the stored one.
 * Fixed: the game's own setting, which a new EEPROM doesn't take. */
static int g_language;
static bool g_language_fixed;

void nc_kernel_set_language(int language)
{
    g_language = language >= 1 && language <= 9 ? language : 0;
}

void nc_kernel_set_language_fixed(bool fixed)
{
    g_language_fixed = fixed;
}

/* The app's audio (nc_kernel_set_audio): stereo unless 5.1 was chosen. */
static bool g_audio_surround;
static bool g_pal60 = true;

void nc_kernel_set_pal60(bool on)
{
    g_pal60 = on;
}

void nc_kernel_set_audio(bool surround)
{
    g_audio_surround = surround;
}

/* A time zone given (tz=, nc_kernel_set_time_zone): minutes east of UTC. */
static int g_tz_minutes;
static bool g_tz_given;

void nc_kernel_set_time_zone(int minutes_east)
{
    g_tz_minutes = minutes_east;
    g_tz_given = true;
}

/* The computer's offset from UTC now (daylight saving in it), minutes east. */
static int host_tz_minutes(void)
{
    const time_t now = time(NULL);
    struct tm lt, gt;
    if (!localtime_r(&now, &lt) || !gmtime_r(&now, &gt)) {
        return 0;
    }
    const int days = lt.tm_year != gt.tm_year ? (lt.tm_year > gt.tm_year ? 1 : -1) : lt.tm_yday - gt.tm_yday;
    return days * 1440 + (lt.tm_hour - gt.tm_hour) * 60 + (lt.tm_min - gt.tm_min);
}

/* The Xbox EEPROM section checksum: ones' complement of the carry-folded sum. */
static uint32_t eeprom_checksum(const uint8_t *p, unsigned len)
{
    uint32_t high = 0, low = 0;
    for (unsigned i = 0; i + 4 <= len; i += 4) {
        const uint32_t v = nc_rd32(p + i);
        high += (uint32_t)(((uint64_t)low + v) >> 32);
        low += v;
    }
    return ~(high + low);
}

/* The encrypted (security) section, 0x00-0x2F, as the kernel decrypts it:
 * hash 0x00, confounder 0x14, HD key 0x1C, game region 0x2C. It is RC4 with
 * HMAC-SHA1(EEPROM key, hash) as the key and checks by its hash, HMAC-SHA1
 * (EEPROM key, confounder..region). The EEPROM keys are known by their HMAC
 * midstates (xemu's hw/xbox/eeprom_generation.c, the app's ConsoleKeys):
 * a new image uses MCPX 1.0's. An image from before (sec_plain) kept the
 * section in the clear, its HD key zero (nc_kernel_set_hd_key). */
static const uint32_t k_eeprom_keys[][2][5] = {
    {{0x72127625, 0x336472B9, 0xBE609BEA, 0xF55E226B, 0x99958DAC},     /* 1.0 */
     {0x76441D41, 0x4DE82659, 0x2E8EF85E, 0xB256FACA, 0xC4FE2DE8}},
    {{0x39B06E79, 0xC9BD25E8, 0xDBC6B498, 0x40B4389D, 0x86BBD7ED},     /* 1.1-1.4 */
     {0x9B49BED3, 0x84B430FC, 0x6B8749CD, 0xEBFE5FE5, 0xD96E7393}},
    {{0x8058763A, 0xF97D4E0E, 0x865A9762, 0x8A3D920D, 0x08995B2C},     /* 1.6 */
     {0x01075307, 0xA2F1E037, 0x1186EEEA, 0x88DA9992, 0x168A5609}},
    {{0x85F9E51A, 0xE04613D2, 0x6D86A50C, 0x77C32E3C, 0x4BD717A4},     /* debug */
     {0x5D7A9C6B, 0xE1922BEB, 0xB82CCDBC, 0x3137AB34, 0x486B52B3}},
};
/* The certificate key of the retail BIOS, by its HMAC midstates as well: the
 * same on every retail console (saves on a memory unit and system link go
 * between all revisions, and both are keyed from it). */
static const uint32_t k_cert_key[2][5] = {
    {0x432B4992, 0x3BAB3F8D, 0x45A301C7, 0x256B055B, 0xAB7BAF97},
    {0xF380693E, 0x98ED4F6E, 0x739B79F9, 0x4A5FFC10, 0xC443D3B3},
};
static void eeprom_store(void);
static uint8_t g_sec[0x30];             /* the section decrypted */
static bool g_sec_plain;                /* kept in the clear (an image from before) */
static unsigned g_sec_key;              /* the k_eeprom_keys entry it's under */

/* HMAC-SHA1 under a key known by its midstates (inner, outer). */
static void mid_hmac(const uint32_t mid[2][5], const uint8_t *data, size_t len, uint8_t out[20])
{
    NcSha1 s;
    nc_sha1_init(&s);
    memcpy(s.h, mid[0], sizeof(s.h));
    s.len = 64;                         /* the key's inner block, done */
    nc_sha1_update(&s, data, len);
    uint8_t inner[20];
    nc_sha1_final(&s, inner);
    nc_sha1_init(&s);
    memcpy(s.h, mid[1], sizeof(s.h));
    s.len = 64;
    nc_sha1_update(&s, inner, sizeof(inner));
    nc_sha1_final(&s, out);
}

void nc_cert_hmac(const uint8_t *data, size_t len, uint8_t out[20])
{
    mid_hmac(k_cert_key, data, len, out);
}

static void sec_hmac(unsigned key, const uint8_t *data, size_t len, uint8_t out[20])
{
    mid_hmac(k_eeprom_keys[key], data, len, out);
}

/* g_sec into the image, encrypted (its hash made anew). */
static void sec_encrypt(void)
{
    uint8_t seed[20];
    sec_hmac(g_sec_key, g_sec + 0x14, 0x1C, g_sec);
    sec_hmac(g_sec_key, g_sec, 20, seed);
    memcpy(g_eeprom, g_sec, 0x30);
    NcRc4 r;
    nc_rc4_key(&r, seed, sizeof(seed));
    nc_rc4_crypt(&r, g_eeprom + 0x14, 0x1C);
}

/* The image's section decrypted into g_sec, under the first key it checks
 * with; false: none (kept in the clear). */
static bool sec_decrypt(void)
{
    for (unsigned key = 0; key < sizeof(k_eeprom_keys) / sizeof(k_eeprom_keys[0]); key++) {
        uint8_t seed[20], plain[0x1C], hash[20];
        sec_hmac(key, g_eeprom, 20, seed);
        memcpy(plain, g_eeprom + 0x14, sizeof(plain));
        NcRc4 r;
        nc_rc4_key(&r, seed, sizeof(seed));
        nc_rc4_crypt(&r, plain, sizeof(plain));
        sec_hmac(key, plain, sizeof(plain), hash);
        if (!memcmp(hash, g_eeprom, 20)) {
            memcpy(g_sec, g_eeprom, 20);
            memcpy(g_sec + 0x14, plain, sizeof(plain));
            g_sec_key = key;
            return true;
        }
    }
    return false;
}

/* The stored image's two checksums (its encrypted section as it was). */
static void disk_checksums(void)
{
    nc_wr32(g_eeprom_disk + 0x30, eeprom_checksum(g_eeprom_disk + 0x34, 0x2C));
    nc_wr32(g_eeprom_disk + 0x60, eeprom_checksum(g_eeprom_disk + 0x64, 0x5C));
}

static void eeprom_seal(void)
{
    if (!g_sec_plain) {
        sec_encrypt();
    }
    nc_wr32(g_eeprom + 0x30, eeprom_checksum(g_eeprom + 0x34, 0x2C));
    nc_wr32(g_eeprom + 0x60, eeprom_checksum(g_eeprom + 0x64, 0x5C));
}

static void eeprom_path(char *p, size_t len)
{
    snprintf(p, len, "%s/eeprom.bin", nc_io_hdd_root());
}

/* The HD key every console had before they got identities of their own
 * (the bytes at 0x36 of the image then): the saves locked to the console,
 * and the ones the app re-signs for it before its first boot, use it. */
static const uint8_t k_legacy_hd_key[16] = {'0', '0', '0', '0', '0', '0', '0', '0', '0', '1',
                                            0x00, 0x50, 0xF2, 0x00, 0x00, 0x01};

/* A console of its own: a serial number, a MAC address (Microsoft's
 * 00:50:F2 block), an online key and a confounder at random, hd_key as the
 * HD key. Two consoles on a network need different MACs (system link), Xbox
 * Live services different serials. The section is encrypted under the key
 * it was (a new or clear one's: MCPX 1.0's). */
static void eeprom_identity(const uint8_t hd_key[16])
{
    uint8_t rnd[12];
    arc4random_buf(rnd, sizeof(rnd));
    for (unsigned i = 0; i < 12; i++) {
        g_eeprom[0x34 + i] = (uint8_t)('0' + rnd[i] % 10);
    }
    g_eeprom[0x40] = 0x00;
    g_eeprom[0x41] = 0x50;
    g_eeprom[0x42] = 0xF2;
    arc4random_buf(g_eeprom + 0x43, 3);
    arc4random_buf(g_eeprom + 0x48, 16);                    /* online key */
    arc4random_buf(g_sec + 0x14, 8);                        /* confounder */
    memcpy(g_sec + 0x1C, hd_key, 16);
    g_sec_plain = false;
    eeprom_seal();
}

/* The saves some titles encrypt under the console's MAC address (save_mac.c)
 * made the console's with its new one: Dead or Alive 2 Ultimate's profiles
 * read as damaged after a new MAC (#23). */
static void saves_follow_mac(const uint8_t old_mac[6], const uint8_t hd_key[16])
{
    char p[330];
    snprintf(p, sizeof(p), "%s/Partition1/UDATA", nc_io_hdd_root());
    const int n = nc_save_mac_move(p, old_mac, g_eeprom + 0x40, hd_key);
    if (n) {
        nc_log("xbased-native", "ex: %d save%s encrypted for the console's new MAC address", n, n == 1 ? "" : "s");
    }
}

/* The image loaded given an identity of its own, its HD key kept (the saves
 * locked to the console stay valid, the ones under its MAC address follow
 * the new one), and stored. */
static void eeprom_reidentify(void)
{
    uint8_t hd_key[16], mac[6];
    memcpy(mac, g_eeprom + 0x40, sizeof(mac));
    if (g_sec_plain) {
        memcpy(hd_key, g_eeprom + 0x36, sizeof(hd_key));   /* nc_kernel_set_hd_key's */
        memcpy(g_sec + 0x2C, g_eeprom + 0x2C, 4);           /* the region, from the clear section */
    } else {
        memcpy(hd_key, g_sec + 0x1C, sizeof(hd_key));
    }
    eeprom_identity(hd_key);
    eeprom_store();
    saves_follow_mac(mac, hd_key);
}

/* The video standard of a console the running title is for (the EEPROM's word:
 * XGetVideoStandard reads its second byte): PAL-I for a PAL disc, NTSC-J for a
 * disc for Japan alone (a Japanese console's: NTSC-M there had a Japanese
 * title on a console it never runs on, the XDK's XGetVideoStandard), NTSC-M
 * else; 60 Hz but PAL. */
static uint32_t video_standard(const NcKernel *k)
{
    return k->game_region == 4 ? 0x00800300u : k->game_region == 2 ? 0x00400200u : 0x00400100u;
}

static void planned_mac_path(char *p, size_t len)
{
    snprintf(p, len, "%s/eeprom.mac", nc_io_hdd_root());
}

/* The MAC address the app gave the console before its first run
 * (<hdd>/eeprom.mac, 12 hex digits, app/ui/xemu_import.c): the saves it
 * imported then were encrypted for it (save_mac.c). */
static void eeprom_planned_mac(void)
{
    char p[330], s[32] = "";
    planned_mac_path(p, sizeof(p));
    FILE *f = fopen(p, "r");
    if (!f) {
        return;
    }
    const bool got = fgets(s, sizeof(s), f) != NULL;
    fclose(f);
    uint8_t mac[6];
    bool ok = got;
    for (int i = 0; ok && i < 6; i++) {
        unsigned v = 0;
        ok = isxdigit((unsigned char)s[2 * i]) && isxdigit((unsigned char)s[2 * i + 1]) &&
             sscanf(s + 2 * i, "%2x", &v) == 1;
        mac[i] = (uint8_t)v;
    }
    if (ok && !(mac[0] & 1)) {          /* (a station's, not a group's) */
        memcpy(g_eeprom + 0x40, mac, sizeof(mac));
        eeprom_seal();
    }
}

/* A new console's EEPROM: English, stereo, no parental limits, the region
 * of the first title it runs, an identity of its own (the MAC address the
 * app gave it, if it did) but the HD key all have. */
static void eeprom_create(NcKernel *k)
{
    const bool pal = k->game_region == 4;
    memset(g_eeprom, 0, sizeof(g_eeprom));
    memset(g_sec, 0, sizeof(g_sec));
    nc_wr32(g_sec + 0x2C, k->game_region ? k->game_region : 1);
    nc_wr32(g_eeprom + 0x58, video_standard(k)); /* PAL-I / NTSC-J / NTSC-M */
    nc_wr32(g_eeprom + 0x90, 1);                                 /* English */
    nc_wr32(g_eeprom + 0xBC, pal ? 2 : 1);                       /* DVD region */
    eeprom_identity(k_legacy_hd_key);
    eeprom_planned_mac();
}

/* An image from before kept everyone's identity: serial 000000000001, MAC
 * 00:50:F2:00:00:01 and its section in the clear. On a network it needs its
 * own (two such consoles can't system-link): a new serial, MAC and online
 * key, the HD key the bytes it had (nc_kernel_set_hd_key's, so the saves
 * locked to the console stay valid). */
static void eeprom_upgrade(void)
{
    static const uint8_t mac[6] = {0x00, 0x50, 0xF2, 0x00, 0x00, 0x01};
    if (!g_sec_plain || memcmp(g_eeprom + 0x34, "000000000001", 12) || memcmp(g_eeprom + 0x40, mac, 6) ||
        nc_net_mode() == NC_NET_OFF) {
        return;
    }
    eeprom_reidentify();
    nc_log("xbased-native", "ex: the console has an identity of its own for the network (its HD key kept)");
}

/* A new identity asked for (<hdd>/eeprom.renew, net.c nc_net_found_twin):
 * another console on the network had this one's, the folder or the hard disk
 * copied from one to the other. */
static void eeprom_renew(void)
{
    char p[330];
    snprintf(p, sizeof(p), "%s/eeprom.renew", nc_io_hdd_root());
    if (access(p, F_OK) != 0) {
        return;
    }
    eeprom_reidentify();
    unlink(p);
    nc_log("xbased-native", "ex: a new identity for the console, as the network asked (its HD key kept)");
}

/* The image, whole or not at all: a new file put in the old one's place. */
static void eeprom_store(void)
{
    if (!g_eeprom_ready) {
        memcpy(g_eeprom_disk, g_eeprom, sizeof(g_eeprom_disk)); /* loading: no run's settings on it yet */
    }
    char p[320], tmp[330];
    eeprom_path(p, sizeof(p));
    snprintf(tmp, sizeof(tmp), "%s.new", p);
    FILE *out = fopen(tmp, "wb");
    bool ok = out && fwrite(g_eeprom_disk, 1, sizeof(g_eeprom_disk), out) == sizeof(g_eeprom_disk);
    if (out) {
        ok = fflush(out) == 0 && fsync(fileno(out)) == 0 && ok;
        ok = fclose(out) == 0 && ok;
    }
    if (!ok || rename(tmp, p) != 0) {
        nc_log("xbased-native", "ex: can't keep the EEPROM in %s", p);
        unlink(tmp);
    }
}

/* A new image's settings as the app's record of what it wrote last
 * (<hdd>/eeprom.sync, app/ui/console_cfg.c): the app's next start sees the
 * file unchanged since and writes its settings over it, where an image
 * without the record could be one changed by hand. */
static void eeprom_sync_record(void)
{
    char p[330];
    snprintf(p, sizeof(p), "%s/eeprom.sync", nc_io_hdd_root());
    FILE *f = fopen(p, "w");
    if (f) {
        fprintf(f, "lang=%u video=%x\n", nc_rd32(g_eeprom_disk + 0x90), nc_rd32(g_eeprom_disk + 0x94) & 0x001F0000u);
        fclose(f);
    }
}

/* PAL titles that stay at 50 Hz on a console with PAL-60 on (they ask D3D
 * for its default refresh, 50 Hz for PAL) yet pace their frames by the flag
 * as if at 60: the console's PAL-60 is off for them, which changes nothing on
 * screen but their pacing. Halo's PAL release with the flag times its frames
 * by KeTickCount, sleeping 40 ms less 0.83 of the frame's ms, ~41 ms a frame
 * against 40 ms of two vblanks: one frame in 12 to 15 was a vblank late (60
 * ms, 24.2 fps; turning the camera, a judder). Without it, it waits for the
 * vblanks: every frame 40.0 ms apart.
 *
 * With PAL-60 on, their 50 Hz mode's vblank comes at 60 Hz
 * (nc_dev_nv2a_pal60_vblank), as PAL-60 runs the PAL titles that take it.
 * 25 fps can't be shown evenly on a 60 Hz display, a frame two refreshes
 * and the next three: on the Xbox Series X Halo juddered at Original, its
 * input late, while Up to 30 was smooth. Halo's PAL release steps its game
 * once a frame by NTSC's 1/30 s: at 25 fps it runs at five sixths of its
 * speed (the assault rifle 12.5 rounds a second, 15 at 30 fps; every
 * counter of the game's 25.7 a second against 30.7), at 30 fps at the
 * speed of its NTSC release. PAL-60 off keeps the PAL console's 25 fps. */
static bool title_pal50(uint32_t title_id)
{
    return title_id == 0x4D530004u;     /* Halo: Combat Evolved */
}

/* Titles whose own 16:9 mode shows less than their 4:3 one: the console's
 * widescreen setting is off for them, and they draw their whole picture.
 * Crash Tag Team Racing, told widescreen, draws everything 4/3 taller in
 * the same 640 x 480 (the width kept): a sixth of the picture went off the
 * top and the bottom, the menus' A and B prompts cut in half, the race
 * zoomed in, nothing gained at the sides (#448). */
static bool title_no_widescreen(uint32_t title_id)
{
    return title_id == 0x56550041u;     /* Crash Tag Team Racing */
}

/* Titles whose disc, for North America and Europe both, has German and
 * Italian on a PAL console only: they choose the languages by the video's
 * standard and not by the region, and played in English (#892). Both take
 * the PAL-60 flag, so they run at 60 Hz there too. */
static bool title_pal_language(uint32_t title_id, uint32_t lang)
{
    return (lang == 3 || lang == 6) && (title_id == 0x55530019u ||  /* Splinter Cell: Pandora Tomorrow */
                                        title_id == 0x5553003Bu);   /* Prince of Persia: Warrior Within */
}

static uint8_t *eeprom(NcKernel *k)
{
    if (!g_eeprom_ready) {
        char p[320];
        eeprom_path(p, sizeof(p));
        FILE *in = fopen(p, "rb");
        const bool have = in && fread(g_eeprom, 1, sizeof(g_eeprom), in) == sizeof(g_eeprom);
        if (in) {
            fclose(in);
        }
        if (!have && in) {
            eeprom_create(k);                   /* the file kept as it is: someone's, maybe a real console's */
            nc_log("xbased-native", "ex: %s isn't a whole EEPROM: a new one for this run", p);
        } else if (!have) {
            eeprom_create(k);
            /* set as the app's settings have the console (a game's own
             * language not: it's the game's, the console's stays English) */
            if (g_language && !g_language_fixed) {
                nc_wr32(g_eeprom + 0x90, (uint32_t)g_language);
            }
            if (g_video_flags >= 0) {
                nc_wr32(g_eeprom + 0x94, (uint32_t)g_video_flags & 0x001F0000u);
            }
            eeprom_seal();
            eeprom_store();
            eeprom_sync_record();
            char mp[330];
            planned_mac_path(mp, sizeof(mp));
            unlink(mp);
            nc_log("xbased-native", "ex: new console EEPROM in %s", p);
        } else {
            g_sec_plain = !sec_decrypt();
            if (g_sec_plain) {
                memcpy(g_sec, g_eeprom, sizeof(g_sec));
            }
            eeprom_upgrade();
            eeprom_renew();
        }
        memcpy(g_eeprom_disk, g_eeprom, sizeof(g_eeprom_disk));
        /* The regions follow the running title (a library mixes NTSC and
         * PAL discs); the rest stays as stored. A title always sees the
         * same image. A disc for several regions plays with the region of
         * the market its language is from, the video staying NTSC-M:
         * - North America and Japan both: Japan's when the language is
         *   Japanese, Korean or Chinese. Capcom Fighting Evolution's World
         *   disc reads the region, not the language, and is Capcom
         *   Fighting Jam on a Japanese console.
         * - North America and Europe both: Europe's when the language is
         *   German, French, Spanish, Italian or Portuguese. Carve offers
         *   English and Spanish in North America and its other languages
         *   elsewhere only, so French played in English (#788). PAL video
         *   as well, as a European console's, had the games without a
         *   60 Hz mode of their own at 50 (TOCA Race Driver 3), where they
         *   ran at 60 before, and hides 480p and 720p from all of them:
         *   only for the two that need it (title_pal_language). */
        const uint32_t lang = g_language ? (uint32_t)g_language : nc_rd32(g_eeprom + 0x90);
        bool video_stays = false;
        if (k->game_region == 1 && (k->game_regions & 2) && (lang == 2 || lang == 7 || lang == 8)) {
            k->game_region = 2;
            video_stays = true;
            nc_log("xbased-native", "ex: a disc for several regions, the language %u's: Japan", lang);
        } else if (k->game_region == 1 && (k->game_regions & 4) && ((lang >= 3 && lang <= 6) || lang == 9)) {
            k->game_region = 4;
            video_stays = !title_pal_language(k->title_id, lang);
            nc_log("xbased-native", "ex: a disc for several regions, the language %u's: Europe", lang);
        }
        const bool pal = k->game_region == 4 && !video_stays;
        nc_wr32(g_sec + 0x2C, k->game_region ? k->game_region : 1);
        if (g_sec_plain) {
            memcpy(g_eeprom + 0x2C, g_sec + 0x2C, 4);
        }
        nc_wr32(g_eeprom + 0x58, video_stays ? 0x00400100u : video_standard(k));
        nc_wr32(g_eeprom + 0xBC, pal ? 2 : 1);
        /* So do the video settings: the app's (widescreen, 480p...). */
        if (g_video_flags >= 0) {
            nc_wr32(g_eeprom + 0x94, (uint32_t)g_video_flags);
        }
        /* PAL titles at 60 Hz, as a PAL console with PAL-60 on runs them
         * (the app's default; 50 Hz the other choice): the flag the console's
         * dashboard sets, which the titles read to offer or take 60 Hz. */
        if (pal) {
            const bool pal60 = g_pal60 && !title_pal50(k->title_id);
            const uint32_t v = nc_rd32(g_eeprom + 0x94);
            nc_wr32(g_eeprom + 0x94, pal60 ? v | NC_VIDEO_PAL60 : v & ~NC_VIDEO_PAL60);
            if (g_pal60 && !pal60) {
                nc_log("xbased-native", "ex: PAL-60's flag off for %08x (it paces itself by it), its 50 Hz "
                       "mode's vblank at 60 Hz", k->title_id);
                nc_dev_nv2a_pal60_vblank(true);
            }
        }
        if (title_no_widescreen(k->title_id) && (nc_rd32(g_eeprom + 0x94) & NC_VIDEO_WIDESCREEN)) {
            nc_wr32(g_eeprom + 0x94, nc_rd32(g_eeprom + 0x94) & ~NC_VIDEO_WIDESCREEN);
            nc_log("xbased-native", "ex: widescreen off for %08x: its own 16:9 shows less of its picture",
                   k->title_id);
        }
        if (g_language) {
            nc_wr32(g_eeprom + 0x90, (uint32_t)g_language);
        }
        /* The audio, the app's: stereo (0), or Dolby Digital on
         * (XC_AUDIO_FLAGS_ENABLE_AC3), the games mixing six channels, with
         * the analog side at Dolby Surround (XC_AUDIO_FLAGS_SURROUND): the
         * XDK's XGetAudioFlags has AC3 only with SURROUND, and a title that
         * offers its 5.1 options on a SURROUND basic mode saw stereo.
         * Not what an EEPROM kept: one left at surround or mono by another
         * console played that way without a word in the settings. */
        nc_wr32(g_eeprom + 0x98, g_audio_surround ? 0x00010002u : 0);
        /* And the time zone: the one the dashboard set, kept with its
         * daylight saving rules, as the console keeps it. None set (a new
         * EEPROM's zeros), or one given (tz=): the computer's offset from UTC
         * now as the bias (UTC = local time + bias, minutes), without rules
         * of its own (no names, dates or standard / daylight biases). Every
         * run had the given one, and on a computer none was given: the
         * clocks ran at UTC, and the dashboard's zone and daylight saving
         * were gone at the next start (#499). */
        bool tz_set = false;
        for (unsigned i = 0x64; i < 0x90; i++) {
            tz_set |= g_eeprom[i] != 0;
        }
        if (!tz_set || g_tz_given) {
            nc_wr32(g_eeprom + 0x64, (uint32_t)-(g_tz_given ? g_tz_minutes : host_tz_minutes()));
            memset(g_eeprom + 0x68, 0, 8);
            memset(g_eeprom + 0x78, 0, 8);
            memset(g_eeprom + 0x88, 0, 8);
        }
        eeprom_seal();
        g_eeprom_ready = true;
        nc_log("xbased-native", "ex: video flags %08x, AV pack %d, language %u, time zone bias %d min (%s)",
               nc_rd32(g_eeprom + 0x94), g_av_pack, nc_rd32(g_eeprom + 0x90), (int32_t)nc_rd32(g_eeprom + 0x64),
               g_tz_given ? "given" : tz_set ? "the dashboard's" : "the computer's");
        nc_log("xbased-native", "ex: console serial %.12s, MAC %02x:%02x:%02x:%02x:%02x:%02x%s", g_eeprom + 0x34,
               g_eeprom[0x40], g_eeprom[0x41], g_eeprom[0x42], g_eeprom[0x43], g_eeprom[0x44], g_eeprom[0x45],
               g_sec_plain ? " (an image from before: its section in the clear)" : "");
    }
    return g_eeprom;
}

uint32_t nc_kernel_audio_flags(NcKernel *k)
{
    return nc_rd32(eeprom(k) + 0x98);
}

void nc_kernel_audio_flags_set(NcKernel *k, uint32_t flags)
{
    if (flags == nc_kernel_audio_flags(k)) {
        return;
    }
    nc_wr32(g_eeprom + 0x98, flags);
    eeprom_seal();
    nc_log("xbased-native", "ex: the console's audio setting is the savestate's, %08x (%s)", flags,
           flags & 0x00010000u ? "5.1" : "stereo");
}

static int g_nv_no_sections = -1;       /* debug: NC_NV_NO_SECTIONS=1, XC_MAX_OS / FACTORY unknown (A/B) */

static const NvSetting *nv_find(uint32_t index)
{
    if (g_nv_no_sections < 0) {
        g_nv_no_sections = nc_devenv("NC_NV_NO_SECTIONS") != NULL;
    }
    if (g_nv_no_sections && (index == XC_MAX_OS || index == XC_MAX_FACTORY)) {
        return NULL;
    }
    for (unsigned i = 0; i < sizeof(k_nv) / sizeof(k_nv[0]); i++) {
        if (k_nv[i].index == index) {
            return &k_nv[i];
        }
    }
    return NULL;
}

/* ExQueryNonVolatileSetting(ValueIndex, Type, Value, ValueLength, ResultLength) */
static uint64_t ExQueryNonVolatileSetting(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const NvSetting *s = nv_find(a[0]);
    if (!s) {
        nc_log("xbased-native", "ex: non-volatile setting 0x%x not known", a[0]);
        return 0xC0000034u; /* STATUS_OBJECT_NAME_NOT_FOUND */
    }
    if (a[1]) {
        nc_vm_wr32(k->vm, a[1], s->size == 4 ? REG_DWORD : REG_BINARY);
    }
    if (a[4]) {
        nc_vm_wr32(k->vm, a[4], s->size);
    }
    if (a[3] < s->size) {
        return 0xC0000023u; /* STATUS_BUFFER_TOO_SMALL */
    }
    const uint8_t *e = eeprom(k);
    /* the game region is the encrypted section's, decrypted (the kernel's
     * copy); the sections whole are the image's, as the chip has them */
    memcpy(nc_vm_host(k->vm, a[2]), s->index == 0x104 ? g_sec + 0x2C : e + s->offset, s->size);
    /* The video flags on a PAL console (its factory AV region PAL-I,
     * 0x300) without 480p, 720p and 1080i: a PAL console has no HDTV modes
     * (XGetVideoFlags never gives them there, and D3D's display mode table
     * has them for NTSC alone), while the app's 480p is for every disc. A
     * title reading the setting itself took it for the console's: Splinter
     * Cell's Bonus Disc (PAL) asked D3D for 640x480 progressive, none was
     * found, and it rebooted into itself over and over (#739). D3D's own
     * view (the TV encoder's capabilities) keeps them, for the 720p patches
     * of PAL games, which add such modes to its table. */
    if (s->index == 0x08 && (nc_rd32(e + 0x58) & 0x0F00u) == 0x0300u) {
        nc_vm_wr32(k->vm, a[2], nc_rd32(e + 0x94) & ~(NC_VIDEO_480P | NC_VIDEO_720P | NC_VIDEO_1080I));
    }
    return NC_STATUS_SUCCESS;
}

/* ExSaveNonVolatileSetting(ValueIndex, Type, Value, ValueLength): the user
 * section (and the factory AV region, which the dashboard may set) only. */
static uint64_t ExSaveNonVolatileSetting(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const NvSetting *s = nv_find(a[0]);
    if (!s || s->index > 0x103 || (s->index >= 0x100 && s->index != 0x103)) {
        return 0xC0000022u; /* STATUS_ACCESS_DENIED */
    }
    uint8_t *e = eeprom(k);
    const uint32_t n = a[3] < s->size ? a[3] : s->size;
    const uint8_t *src = nc_vm_host(k->vm, a[2]);
    memset(e + s->offset, 0, s->size);
    memcpy(e + s->offset, src, n);
    memset(g_eeprom_disk + s->offset, 0, s->size);
    memcpy(g_eeprom_disk + s->offset, src, n);
    eeprom_seal();
    disk_checksums();
    eeprom_store();
    nc_log("xbased-native", "ex: the title saved setting %x (%u bytes) in the EEPROM", s->index, n);
    return NC_STATUS_SUCCESS;
}

/* ---------------------------------------------------------- XBE sections */

/* XBE section header: Flags 0x00, VirtualAddress 0x04, VirtualSize 0x08, FileAddress 0x0C,
 * FileSize 0x10, SectionName 0x14, SectionReferenceCount 0x18. */
/* A section header's name (SectionName 0x14), for the logs. */
static const char *section_name(NcKernel *k, uint32_t s)
{
    const uint32_t name = nc_vm_rd32(k->vm, s + 0x14);
    return name && nc_vm_phys(k->vm, name) != UINT32_MAX ? (const char *)nc_vm_host(k->vm, name) : "?";
}

static uint64_t XeLoadSection(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t s = a[0];
    uint32_t refs = nc_vm_rd32(k->vm, s + 0x18);
    nc_vm_wr32(k->vm, s + 0x18, refs + 1);
    const uint32_t va = nc_vm_rd32(k->vm, s + 0x04), vsize = nc_vm_rd32(k->vm, s + 0x08);
    nc_log("xbased-native", "ex: load section %.8s %08x+%x (refs %u)", section_name(k, s), va, vsize, refs + 1);
    if (refs) {
        return NC_STATUS_SUCCESS;
    }
    const uint32_t raw = nc_vm_rd32(k->vm, s + 0x0C), rsize = nc_vm_rd32(k->vm, s + 0x10);
    if (!nc_xbe_back(k->vm, va, vsize)) {
        nc_vm_wr32(k->vm, s + 0x18, 0);
        return NC_STATUS_NO_MEMORY;
    }
    uint8_t *dst = nc_vm_host(k->vm, va);
    memset(dst, 0, vsize);
    const uint32_t n = rsize < vsize ? rsize : vsize;
    uint8_t *to = dst;
#ifdef NC_VM_GROUPS
    if (g_nc_grp > 1 && n && !(to = malloc(n))) {
        return NC_STATUS_NO_MEMORY;     /* (large host pages: read here, copied in, xbe_load.c xbe_read) */
    }
#endif
    const bool ok = k->xbe_fd >= 0 ? nc_xbe_host_read(k->xbe_fd, raw, to, n) : nc_disc_read(k->disc, k->xbe_file, raw, to, n);
#ifdef NC_VM_GROUPS
    if (to != dst) {
        if (ok) {
            memcpy(dst, to, n);
        }
        free(to);
    }
#endif
    if (!ok) {
        return 0xC000009Cu; /* STATUS_DEVICE_DATA_ERROR */
    }
    nc_kernel_section_fixups(k, va, vsize, section_name(k, s));
    nc_cpu_invalidate(k->cpu, va, vsize);
    return NC_STATUS_SUCCESS;
}

/* An unloaded section's pages go back, except those it shares with the
 * headers or with a section still loaded. */
static void section_release(NcKernel *k, uint32_t s, uint32_t va, uint32_t vsize)
{
    const uint32_t base = k->xbe_base, hdr_end = base + nc_vm_rd32(k->vm, base + 0x108);
    const uint32_t nsec = nc_vm_rd32(k->vm, base + 0x11C), secs = nc_vm_rd32(k->vm, base + 0x120);
    for (uint64_t p = va & ~(NC_PAGE - 1); p < (uint64_t)va + vsize; p += NC_PAGE) {
        bool shared = p < hdr_end;
        for (uint32_t i = 0; i < nsec && !shared; i++) {
            const uint32_t o = secs + i * 0x38;
            if (o == s || !nc_vm_rd32(k->vm, o + 0x18)) {
                continue;
            }
            const uint32_t ova = nc_vm_rd32(k->vm, o + 0x04), osize = nc_vm_rd32(k->vm, o + 0x08);
            shared = ova < p + NC_PAGE && (uint64_t)ova + osize > p;
        }
        const uint32_t pa = nc_vm_phys(k->vm, (uint32_t)p);
        if (!shared && pa != UINT32_MAX) {
            nc_vm_unmap(k->vm, (uint32_t)p, NC_PAGE);
            nc_vm_free_phys(k->vm, pa, NC_PAGE);
        }
    }
}

static uint64_t XeUnloadSection(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t s = a[0];
    uint32_t refs = nc_vm_rd32(k->vm, s + 0x18);
    if (!refs) {
        return NC_STATUS_INVALID_PARAMETER;
    }
    nc_vm_wr32(k->vm, s + 0x18, refs - 1);
    nc_log("xbased-native", "ex: unload section %.8s (refs %u)", section_name(k, s), refs - 1);
    if (refs == 1) {
        const uint32_t va = nc_vm_rd32(k->vm, s + 0x04), vsize = nc_vm_rd32(k->vm, s + 0x08);
        section_release(k, s, va, vsize);
        nc_cpu_invalidate(k->cpu, va, vsize);
    }
    return NC_STATUS_SUCCESS;
}

/* ---------------------------------------------------------------- objects */

#define NT_CURRENT_THREAD 0xFFFFFFFEu

/* ObReferenceObjectByHandle(Handle, ObjectType, ReturnedObject) */
static uint64_t ObReferenceObjectByHandle(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t obj;
    if (a[0] == NT_CURRENT_THREAD) {
        obj = k->current->ethread;
    } else {
        obj = nc_ob_lookup(k, a[0], NULL);
        if (!obj) {
            return NC_STATUS_INVALID_HANDLE;
        }
    }
    const uint32_t hdr = obj - 0x10;
    if (a[1] && nc_vm_rd32(k->vm, hdr + 8) != a[1]) {
        return NC_STATUS_OBJECT_TYPE_MISMATCH;
    }
    nc_vm_wr32(k->vm, hdr, nc_vm_rd32(k->vm, hdr) + 1);
    nc_vm_wr32(k->vm, a[2], obj);
    return NC_STATUS_SUCCESS;
}

/* ObfDereferenceObject(Object) */
static uint64_t ObfDereferenceObject(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_ob_dereference(k, a[0]);
    return 0;
}

/* ObfReferenceObject(Object): a reference the title drops with
 * ObfDereferenceObject (the object stays until then) */
static uint64_t ObfReferenceObject(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_ob_reference(k, a[0]);
    return 0;
}

/* ObReferenceObjectByPointer(Object, ObjectType) */
static uint64_t ObReferenceObjectByPointer(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (a[1] && nc_vm_rd32(k->vm, a[0] - 0x10 + 8) != a[1]) {
        return NC_STATUS_OBJECT_TYPE_MISMATCH;
    }
    nc_ob_reference(k, a[0]);
    return NC_STATUS_SUCCESS;
}

/* ------------------------------------------------------------------- Dbg */

/* The guest's string at va in buf (at most len - 1 bytes), as far as its
 * pages are mapped: a title's bad pointer ends it rather than faulting the
 * host. */
static const char *guest_str(NcKernel *k, uint32_t va, char *buf, size_t len)
{
    size_t n = 0;
    for (; n + 1 < len; n++) {
        if ((!n || !((va + n) & (NC_PAGE - 1))) && nc_vm_phys(k->vm, va + (uint32_t)n) == UINT32_MAX) {
            break;
        }
        const char c = *(const char *)nc_vm_host(k->vm, va + (uint32_t)n);
        if (!c) {
            break;
        }
        buf[n] = c;
    }
    buf[n] = 0;
    return buf;
}

/* DbgPrint(Format, ...): the common printf conversions, arguments from the guest stack. */
static uint64_t DbgPrint(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t esp = nc_frame_gpr(f, NC_ESP);
    uint32_t argp = esp + 8; /* after the return address and Format */
    char fmtbuf[512], arg[256];
    const char *fmt = guest_str(k, a[0], fmtbuf, sizeof(fmtbuf));
    char out[512];
    size_t n = 0;
    for (const char *p = fmt; *p && n < sizeof(out) - 32; p++) {
        if (*p != '%') {
            out[n++] = *p;
            continue;
        }
        char spec[16] = "%";
        size_t s = 1;
        p++;
        while (*p && strchr("-+ #0123456789.lh", *p) && s < sizeof(spec) - 2) {
            if (*p != 'l' && *p != 'h') {
                spec[s++] = *p;
            }
            p++;
        }
        if (!*p) {
            break;
        }
        spec[s++] = *p;
        spec[s] = 0;
        uint32_t v = nc_vm_rd32(k->vm, argp);
        switch (*p) {
        case 's': n += (size_t)snprintf(out + n, sizeof(out) - n, spec, v ? guest_str(k, v, arg, sizeof(arg)) : "(null)"); argp += 4; break;
        case 'c': case 'd': case 'i': case 'u': case 'x': case 'X':
            n += (size_t)snprintf(out + n, sizeof(out) - n, spec, v); argp += 4; break;
        case 'p': n += (size_t)snprintf(out + n, sizeof(out) - n, "%08x", v); argp += 4; break;
        case '%': out[n++] = '%'; break;
        default: n += (size_t)snprintf(out + n, sizeof(out) - n, "<%s>", spec); argp += 4; break;
        }
    }
    n = n < sizeof(out) ? n : sizeof(out) - 1;     /* snprintf counts what did not fit */
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r')) {
        n--;
    }
    out[n] = 0;
    nc_log_hide_keys(out);
    nc_log("xbased-native-dbg", "%s", out);
    return 0;
}

static uint64_t DbgBreakPoint(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_log("xbased-native-dbg", "DbgBreakPoint from %08x", nc_vm_rd32(k->vm, nc_frame_gpr(f, NC_ESP)));
    return 0;
}

/* ------------------------------------------------------------- HAL, AV */

static uint32_t g_av_saved;
static unsigned g_av_saved_logged;      /* AvGetSavedDataAddress's, the first 4 */
static uint32_t g_tv_option_logged;     /* AvSendTVEncoderOption's, each option once (a bit each) */

uint32_t nc_kernel_av_saved(void)
{
    return g_av_saved;
}

void nc_kernel_av_saved_set(uint32_t va)
{
    g_av_saved = va;
}

static uint64_t AvGetSavedDataAddress(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (g_av_saved_logged++ < 4) {
        nc_log("xbased-native", "AvGetSavedDataAddress: %08x", g_av_saved);
    }
    return g_av_saved;
}

static uint64_t AvSetSavedDataAddress(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_log("xbased-native", "AvSetSavedDataAddress %08x", a[0]);
    g_av_saved = a[0];
    return 0;
}

#define AV_QUERY_AV_CAPABILITIES 6u
#define AV_OPTION_BLANK_SCREEN   9u
#define AV_STANDARD_MASK         0x00000F00u
#define AV_REFRESH_MASK          0x00C00000u

/* The AV pack: the app's, a Chihiro's VGA (its board has no other output:
 * Virtua Cop 3's D3D found no mode of its own on component and created no
 * device). */
static int av_pack(void)
{
    return nc_chihiro_on() ? NC_AV_PACK_VGA : g_av_pack;
}

/* The AV pack as the TV encoder's capabilities (AV_PACK_*) and as the system
 * controller's AV pack register (SMC 0x04) report it. */
static uint32_t av_pack_caps(void)
{
    switch (av_pack()) {
    case NC_AV_PACK_STANDARD: return 1;
    case NC_AV_PACK_SCART: return 3;
    case NC_AV_PACK_VGA: return 5;
    case NC_AV_PACK_SVIDEO: return 6;
    default: return 4; /* HDTV (component) */
    }
}

static uint32_t av_pack_smc(void)
{
    switch (av_pack()) {
    case NC_AV_PACK_STANDARD: return 0x06;
    case NC_AV_PACK_SCART: return 0x00;
    case NC_AV_PACK_VGA: return 0x02;
    case NC_AV_PACK_SVIDEO: return 0x04;
    default: return 0x01; /* HDTV (component) */
    }
}

/* AvSendTVEncoderOption(RegisterBase, Option, Param, Result) */
static uint64_t AvSendTVEncoderOption(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t r = 0;
    if (a[1] == AV_QUERY_AV_CAPABILITIES) {
        /* The AV pack (the app's: component by default), the factory video
         * standard and refresh, and the user's video flags (480p, 720p,
         * widescreen...): D3D lists its display modes from these. */
        const uint8_t *e = eeprom(k);
        r = av_pack_caps() | (nc_rd32(e + 0x58) & (AV_STANDARD_MASK | AV_REFRESH_MASK)) |
            (nc_rd32(e + 0x94) & ~(AV_STANDARD_MASK | 0xFFu));
    }
    if (!(g_tv_option_logged & (1u << (a[1] & 31)))) {
        g_tv_option_logged |= 1u << (a[1] & 31);
        nc_log("xbased-native", "av: TV encoder option %u param %08x -> %08x", a[1], a[2], r);
    }
    if (a[1] == AV_OPTION_BLANK_SCREEN) {
        nc_dev_nv2a_display_blank(a[2] != 0);
    }
    if (a[3]) {
        nc_vm_wr32(k->vm, a[3], r);
    }
    return 0;
}

/* The title's own shape, 16:9 or 4:3: D3DPRESENT_PARAMETERS.Flags'
 * D3DPRESENTFLAG_WIDESCREEN (0x10), which a title that draws anamorphic 16:9
 * sets (the XDK: "set this flag if the title is supporting widescreen mode").
 * A standard-definition AV mode carries it (bit 28, the WSS signal the TV
 * takes its shape from), which D3D sets from the flag; a 480p or HD mode is
 * the same for both shapes (the XDK's mode table: AV_MODE_640x480_TO_480P
 * with and without AV_FLAGS_WIDESCREEN), and D3D sets the mode from no frame
 * that still holds the parameters. A title keeps them for its Reset (a global
 * in its data, or on its heap): the structure is found by its look
 * (present_params.h), on the frames above the call or in RAM. Of several in
 * RAM, a sure one before one that only starts the same, then the one whose
 * PROGRESSIVE and 10X11PIXELASPECTRATIO flags fit the AV mode (0: none).
 * Hitman Blood Money at 480p (0x150: widescreen, progressive, 10x11), Hitman
 * 2 on a standard-definition output (0x130, the mode's WSS set), Vice City
 * (0x20, no WSS). */

/* On the frames above the call (their first 4 KiB: the structure, or a
 * pointer to it), as D3D sets the mode from a title's CreateDevice or Reset
 * with the parameters a local (XIII: 0x101). */
static enum NcPresentLook stack_present_flags(NcKernel *k, NcFrame *f, uint32_t *flags)
{
    enum NcPresentLook best = NC_PP_NO;
    const uint32_t esp = nc_frame_gpr(f, NC_ESP);
    for (uint32_t i = 0; i < 1024; i++) {
        const uint32_t s = esp + 4 * i;
        if (nc_vm_phys(k->vm, s) == UINT32_MAX) {
            break;
        }
        const uint32_t v = nc_vm_rd32(k->vm, s);
        for (int j = 0; j < 2; j++) {
            const uint32_t at = j ? s : v;
            const uint32_t pa = (at & 3) ? UINT32_MAX : nc_vm_phys(k->vm, at);
            if (pa == UINT32_MAX || nc_vm_phys(k->vm, at + 0x30) != pa + 0x30) {
                continue;
            }
            const enum NcPresentLook look = nc_present_look(k->vm->ram + pa);
            if (look > best) {
                best = look;
                *flags = nc_rd32(k->vm->ram + pa + 40);
            }
            if (best == NC_PP_SURE) {
                return best;
            }
        }
    }
    return best;
}

static enum NcPresentLook ram_present_flags(NcKernel *k, uint32_t mode, uint32_t *flags)
{
    const uint8_t *ram = k->vm->ram;
    const uint32_t reg = (mode >> 16) & 0xFFu;
    const bool hd = (mode & 0x80000000u) != 0, fpar = reg >= 0x0F && reg <= 0x12;
    enum NcPresentLook best = NC_PP_NO;
    int best_score = -1;
    for (uint32_t pa = 0; pa + 0x34 <= k->vm->ram_size; pa += 4) {
        const uint32_t w = nc_rd32(ram + pa);
        if (w != 640 && w != 720 && w != 1280 && w != 1920) {
            continue;
        }
        const enum NcPresentLook look = nc_present_look(ram + pa);
        if (look == NC_PP_NO || look < best) {
            continue;
        }
        const uint32_t fl = nc_rd32(ram + pa + 40);
        const int score = !mode ? 0 : (hd == ((fl & 0x40u) != 0)) * 2 + (fpar == ((fl & 0x100u) != 0));
        if (look > best || score > best_score) {
            best = look;
            best_score = score;
            *flags = fl;
        }
    }
    return best;
}

/* At a mode set (f: the call's frame), or as a state is loaded (NULL). */
void nc_kernel_av_title_scan(NcKernel *k, NcFrame *f)
{
    const uint32_t m = nc_dev_nv2a_av_mode();
    if (m && !(m & 0x80000000u)) {
        const bool wide = (m & 0x10000000u) != 0;
        nc_dev_nv2a_av_title_set(wide ? 2 : 1);
        nc_log("xbased-native", "av: the title's shape, by its mode's signal: %s", wide ? "16:9" : "4:3");
        return;
    }
    uint32_t sf = 0, rf = 0;
    const enum NcPresentLook s = f ? stack_present_flags(k, f, &sf) : NC_PP_NO;
    const enum NcPresentLook r = s == NC_PP_SURE ? NC_PP_NO : ram_present_flags(k, m, &rf);
    if (s != NC_PP_SURE && r != NC_PP_SURE) {
        /* No sure one: the shape the title gave at an earlier mode stays
         * (XIII and Conker set the mode again later with no parameters left
         * in reach), or, for a state that has none, the one it had when last
         * seen. One that only looks like the parameters comes last. */
        if (nc_dev_nv2a_av_title()) {
            nc_log("xbased-native", "av: the title's presentation parameters not found: its shape stays");
            return;
        }
        const uint32_t seen = f ? 0 : nc_dev_nv2a_av_title_remembered();
        if (seen) {
            nc_dev_nv2a_av_title_set(seen);
            nc_log("xbased-native", "av: the title's shape as last seen: %s", seen == 2 ? "16:9" : "4:3");
            return;
        }
        if (s == NC_PP_NO && r == NC_PP_NO) {
            nc_log("xbased-native", "av: the title's presentation parameters not found");
            return;
        }
    }
    const bool call = s == NC_PP_SURE || (r != NC_PP_SURE && s != NC_PP_NO);
    const uint32_t fl = call ? sf : rf;
    nc_dev_nv2a_av_title_set(fl & 0x10u ? 2 : 1);
    nc_log("xbased-native", "av: the title's presentation flags %08x%s%s: %s", fl, call ? " (its call)" : "",
           s == NC_PP_SURE || r == NC_PP_SURE ? "" : " (not sure)", fl & 0x10u ? "16:9" : "4:3");
}

/* AvSetDisplayMode(RegisterBase, Step, Mode, Format, Pitch, FrameBuffer) */
static uint64_t AvSetDisplayMode(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_log("xbased-native", "av: display mode %08x format %08x pitch %u fb %08x", a[2], a[3], a[4], a[5]);
    /* a mode set turns the output on, blanked or not (D3D turns it on right
     * after the call anyway) */
    nc_dev_nv2a_display_blank(false);
    if (a[2]) {
        /* AV mode bit 30: the 50 Hz modes (PAL 576-line timings, as
         * 0x58030314 is); the 480-line, 480p and HD modes are 60 Hz. A VGA
         * pack's modes are 60 Hz with the bit set (one of the DACs its RGB
         * takes: a Chihiro's 0xC0060601), the games ran at 50 fps. */
        const unsigned hz = av_pack() != NC_AV_PACK_VGA && (a[2] & 0x40000000u) ? 50 : 60;
        nc_dev_nv2a_refresh(hz);
        nc_dev_nv2a_av_mode_set(a[2]);
        nc_dev_nv2a_display_mode(a[4], a[3], hz, a[5]);
        nc_kernel_av_title_scan(k, f);
    } else if (a[5] && !nc_dev_nv2a_av_title()) {
        /* No mode (the one the dashboard set stays): Dead or Alive 3's D3D
         * passes 0 at every call, its parameters on the frames above it all
         * the same (flags 0x50: 16:9). Unscanned, its shape was the console's
         * setting from its disc, and a state made so (no shape in it) came
         * back 4:3: the load's RAM scan (kstate.c) took another structure
         * of that shape first. */
        nc_kernel_av_title_scan(k, f);
    }
    return 0;
}

/* HalReadWritePCISpace(BusNumber, SlotNumber, RegisterNumber, Buffer, Length, WritePCISpace) */
static uint64_t HalReadWritePCISpace(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_log("xbased-native", "hal: PCI %s bus %u slot %u reg %02x len %u", a[5] & 0xff ? "write" : "read", a[0], a[1],
           a[2], a[4]);
    if (!(a[5] & 0xff)) {
        memset(nc_vm_host(k->vm, a[3]), 0, a[4]);
    }
    return 0;
}

static uint64_t HalNothing(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return 0;
}

/* PhyGetLinkState(Update): the Ethernet link as XNET_ETHERNET_LINK_* flags
 * (active, 100 Mb/s, full duplex), 0 without a network (native/net). */
static uint64_t PhyGetLinkState(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return nc_dev_nvnet_link_state();
}

/* PhyInitialize(ForceReset, Parameter): the PHY negotiates the link again;
 * the NIC driver (the title's XNet) starts once the link-change interrupt
 * comes. Success either way. */
static uint64_t PhyInitialize(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_dev_nvnet_phy_init();
    return NC_STATUS_SUCCESS;
}

static uint32_t data_va(NcKernel *k, const char *name);

/* The relaunch's launch data page for the boot after it, and whether a
 * Chihiro's test mode goes on in the program it names: kept in the process
 * over nc_kernel_end (as the console's RAM keeps the page over its quick
 * reboot), taken by that boot (nc_kernel_relaunch_take), dropped by an end
 * that wasn't a relaunch. */
static struct {
    bool have, test_run;
    uint8_t page[NC_LAUNCH_PAGE];
} g_handoff;

bool nc_kernel_relaunch_take(uint8_t page[NC_LAUNCH_PAGE], bool *test_run)
{
    if (!g_handoff.have) {
        return false;
    }
    memcpy(page, g_handoff.page, NC_LAUNCH_PAGE);
    *test_run = g_handoff.test_run;
    nc_ex_handoff_drop();
    return true;
}

void nc_ex_handoff_drop(void)
{
    memset(&g_handoff, 0, sizeof(g_handoff));
}

/* LAUNCH_DATA_PAGE: Header { LaunchDataType, TitleId, szLaunchPath[520], Flags },
 * then LaunchData at +0x400. XAPI's XLaunchNewImage stores the path as the
 * device directory, ';', the file name ("\Device\CdRom0;morrowind.xbe"). */
#define LAUNCH_PATH_OFF 8
#define LAUNCH_PATH_LEN 520

bool nc_kernel_launch_xbe(const uint8_t page[NC_LAUNCH_PAGE], char *out, size_t n)
{
    char p[LAUNCH_PATH_LEN + 1];
    memcpy(p, page + LAUNCH_PATH_OFF, LAUNCH_PATH_LEN);
    p[LAUNCH_PATH_LEN] = 0;
    static const char cd[] = "\\Device\\CdRom0";
    static const char hd[] = "\\Device\\Harddisk0\\Partition";
    size_t dev;
    if (!strncasecmp(p, cd, sizeof(cd) - 1)) {
        dev = sizeof(cd) - 1;
    } else if (!strncasecmp(p, hd, sizeof(hd) - 1) && p[sizeof(hd) - 1] >= '1' && p[sizeof(hd) - 1] <= '5') {
        dev = sizeof(hd);               /* the partition's digit too */
    } else {
        return false;
    }
    size_t m = 0;
    for (; m < dev && m + 1 < n; m++) {
        out[m] = p[m];
    }
    const char *rest = p + dev;
    if (*rest != '\\' && *rest != ';' && m + 1 < n) {
        out[m++] = '\\';
    }
    for (; *rest && m + 1 < n; rest++) {
        out[m++] = *rest == ';' ? '\\' : *rest;
    }
    out[m] = 0;
    return m > dev + 1;
}

/* The console's kernel makes D: of the launch path up to its ';' before the
 * title starts, whose own D: (the disc's root, XAPI's start code) then finds the
 * name taken. A disc with several games starts each of them so in its own folder
 * ("\Device\CdRom0\TW;default.xbe"): with D: the disc's root they found none of
 * their files, and stopped at a black screen or an error (#472, #885). */
bool nc_kernel_launch_dir(const uint8_t page[NC_LAUNCH_PAGE], char *out, size_t n)
{
    char xbe[LAUNCH_PATH_LEN];
    const char *p = (const char *)page + LAUNCH_PATH_OFF, *end = memchr(p, ';', LAUNCH_PATH_LEN);
    if (!end || (size_t)(end - p) >= n || !nc_kernel_launch_xbe(page, xbe, sizeof(xbe))) {
        return false;
    }
    memcpy(out, p, (size_t)(end - p));
    out[end - p] = 0;
    return true;
}

/* LaunchDataType LDT_LAUNCH_DASHBOARD: LaunchData (+0x400) is LD_LAUNCH_DASHBOARD
 * { dwReason, dwContext, dwParameter1, dwParameter2 }; reason 0 is the main menu. */
#define LDT_LAUNCH_DASHBOARD 1
#define LAUNCH_DATA_OFF 0x400

/* A quick reboot to the dashboard (no launch path, or the dashboard's) that
 * asks for one of its pages, a title's "create an Xbox Live account": true
 * when the dashboard is there to boot, the page then naming it. To the main
 * menu, the game closes, as without a dashboard. */
static bool dashboard_page(uint8_t *page, char *xbe, size_t n)
{
    char host[512];
    const bool to_dash = !page[LAUNCH_PATH_OFF] || !strcasecmp(xbe, NC_DASHBOARD_PATH);
    if (!to_dash || nc_rd32(page) != LDT_LAUNCH_DASHBOARD || !nc_rd32(page + LAUNCH_DATA_OFF) ||
        !nc_io_host_file(NC_DASHBOARD_PATH, host, sizeof(host))) {
        return false;
    }
    memset(page + LAUNCH_PATH_OFF, 0, LAUNCH_PATH_LEN);
    snprintf((char *)page + LAUNCH_PATH_OFF, LAUNCH_PATH_LEN, "%s", "\\Device\\Harddisk0\\Partition2;xboxdash.xbe");
    snprintf(xbe, n, "%s", NC_DASHBOARD_PATH);
    return true;
}

/* The dashboard's Xbox Live part (C:\XODash) goes back to the dashboard with a
 * plain quick reboot: no launch path, no launch data. It does so at once when
 * the console's owner has not accepted the dashboard's legal information yet
 * (EEPROM misc flag 8), whatever page a game asked it for: Halo 2's "Register
 * New Account" then closed the game with no word. The dashboard boots, as on
 * the console, and asks. */
static bool back_to_dashboard(NcKernel *k, uint8_t *page, char *xbe, size_t n)
{
    static const char own[] = "\\Device\\Harddisk0\\Partition2\\XODash\\";
    char host[512];
    if (strncasecmp(k->image_path, own, sizeof(own) - 1) || page[LAUNCH_PATH_OFF] || nc_rd32(page) != 0xFFFFFFFFu ||
        !nc_io_host_file(NC_DASHBOARD_PATH, host, sizeof(host))) {
        return false;
    }
    memset(page + LAUNCH_PATH_OFF, 0, LAUNCH_PATH_LEN);
    snprintf((char *)page + LAUNCH_PATH_OFF, LAUNCH_PATH_LEN, "%s", "\\Device\\Harddisk0\\Partition2;xboxdash.xbe");
    snprintf(xbe, n, "%s", NC_DASHBOARD_PATH);
    return true;
}

/* Titles that read XGetLaunchInfo's launch type though the call didn't set
 * it: with no launch data (a boot from the disc) it fails with
 * ERROR_NOT_FOUND and leaves the variable as it was, so they go by whatever
 * the stack held there. On the console that's what the kernel's own calls
 * left; here the kernel doesn't run on the title's stack and it's a 0,
 * LDT_TITLE. Midway Arcade Treasures 3 then takes the boot for its return
 * from one of its games, reads Z:\mat3savesoft.dat (not there on a first
 * boot) and copies from a null pointer: an unhandled access violation on its
 * Loading screen (#476; xemu, on the console's kernel, hangs there now and
 * then). Ed, Edd n Eddy: The Mis-Edventures takes it for a demo disc's
 * launcher starting it, a 0 too: it looks for its files in the folder that
 * launcher would have named ("engine.ini", no drive), finds none and leaves
 * for the dashboard (#539). For them a boot from the disc gets the
 * dashboard's page (LDT_FROM_DASHBOARD, context 0), which they take as the
 * plain boot it is. */
#define LDT_FROM_DASHBOARD 2

static bool title_disc_boot_page(uint32_t title_id)
{
    return title_id == 0x4D57002Du      /* Midway Arcade Treasures 3 */
        || title_id == 0x4D570032u;     /* Ed, Edd n Eddy: The Mis-Edventures */
}

void nc_kernel_disc_boot_page(NcKernel *k)
{
    if (!title_disc_boot_page(k->title_id)) {
        return;
    }
    static uint8_t page[NC_LAUNCH_PAGE];
    memset(page, 0, sizeof(page));
    nc_wr32(page, LDT_FROM_DASHBOARD);
    nc_wr32(page + 4, k->title_id);
    nc_kernel_launch_page_restore(k, page);
    nc_log("xbased-native", "launch: the dashboard's launch data for title %08x (it reads the type unset)",
           k->title_id);
}

void nc_kernel_launch_page_restore(NcKernel *k, const uint8_t page[NC_LAUNCH_PAGE])
{
    const uint32_t slot = data_va(k, "LaunchDataPage");
    const uint32_t va = slot ? nc_mm_contig_alloc(k, NC_LAUNCH_PAGE) : 0;
    if (!va) {
        nc_log("xbased-native", "relaunch: no launch data page for the title");
        return;
    }
    memcpy(nc_vm_host(k->vm, va), page, NC_LAUNCH_PAGE);
    nc_vm_wr32(k->vm, slot, va);
}

static const char *name_of(const char *path)
{
    const char *s = strrchr(path, '\\');
    return s ? s + 1 : path;
}

/* A Chihiro game done (its operator's Test, a reboot after an error): what
 * the Sega boot program would run next, without its menus. After Test the
 * game's test program (its boot.id names it), the game again after
 * anything else, and after the test mode (the test program, or one it
 * chained to: Test pressed there moves its menus). A program chaining to
 * another of the game's goes on as on the Xbox. True: the core stops for
 * it. */
/* the run is a Chihiro game's test mode: its test program, or one that
 * chained to (nc_chihiro_test_run) */
static bool chihiro_in_test(const NcKernel *k)
{
    const NcChihiroBootId *id = nc_chihiro_game();
    return nc_chihiro_test_run() ||
           (id && id->test[0] && !strcasecmp(name_of(k->image_path), name_of(id->test)));
}

static bool chihiro_next(NcKernel *k, NcFrame *f, uint32_t routine, uint32_t page)
{
    char xbe[LAUNCH_PATH_LEN] = "";
    if (routine == 2 && page && nc_kernel_launch_xbe(nc_vm_host(k->vm, page), xbe, sizeof(xbe)) &&
        strcasecmp(xbe, NC_DASHBOARD_PATH)) {
        return false;
    }
    const NcChihiroBootId *id = nc_chihiro_game();
    if (!id || !id->exe[0]) {
        return false;
    }
    const bool in_test = chihiro_in_test(k);
    const char *to = !in_test && id->test[0] && nc_jvs_test_pressed() ? id->test : id->exe;
    memset(g_handoff.page, 0, sizeof(g_handoff.page));
    snprintf((char *)g_handoff.page + LAUNCH_PATH_OFF, LAUNCH_PATH_LEN, "\\Device\\CdRom0%s%s",
             to[0] == '\\' ? "" : "\\", to);
    g_handoff.test_run = to == id->test;
    g_handoff.have = true;
    k->relaunch = true;
    if (page) {
        nc_mm_keep_drop(page);
    }
    nc_mm_keep_save(k, g_av_saved);
    nc_kernel_request_stop(k, f, "Chihiro: %s done, relaunch into %s", name_of(k->image_path), to);
    return true;
}

/* HalReturnToFirmware(Routine): 2 (ReturnFirmwareQuickReboot) with a launch
 * data page is XLaunchNewImage. The core can't reboot in place (its state
 * lives for one run), so the page is handed over (g_handoff) and the front
 * end starts the core again, which boots the XBE the page names: on the
 * disc, on the hard disk (when it's there), or the dashboard a title asked
 * a page of (dashboard_page). */
/* The launch data page names an XBE to boot (another of the disc's, one on the hard disk, or the dashboard for one
 * of its pages): it is handed over (g_handoff) and the core stops to boot it; true when it did */
static bool relaunch_page(NcKernel *k, NcFrame *f, uint32_t page)
{
    char xbe[LAUNCH_PATH_LEN] = "", host[512];
    bool go = false;
    if (page) {
        uint8_t *pg = nc_vm_host(k->vm, page);
        const bool named = nc_kernel_launch_xbe(pg, xbe, sizeof(xbe));
        /* The disc's dashboard update (Halo 2 runs it for Xbox Live when the
         * dashboard on C: is older than it needs) with no dashboard on C: at
         * all: it has nothing to update and stops with an unhandled
         * exception ("DashUnhandledExceptionFilter called -- Rebooting"),
         * which closed the game with no word (Game Vault reports 12-12, 3 in
         * a row). It isn't run: the game closes and the app says why. The
         * same with an xboxdash.xbe that has none of the dashboard's files. */
        if (named && !strcasecmp(name_of(xbe), "dashupdate.xbe") && !nc_io_dashboard_whole()) {
            k->quit = true;
            k->quit_dash_update = true;
            nc_kernel_request_stop(k, f, "the disc's dashboard update (%s) not run: no whole dashboard on C: to update", xbe);
            return true;
        }
        go = dashboard_page(pg, xbe, sizeof(xbe)) || back_to_dashboard(k, pg, xbe, sizeof(xbe)) ||
             (named && strcasecmp(xbe, NC_DASHBOARD_PATH) &&
              (!strncasecmp(xbe, "\\Device\\CdRom0", 14) || nc_io_host_file(xbe, host, sizeof(host))));
    }
    if (go) {
        memcpy(g_handoff.page, nc_vm_host(k->vm, page), NC_LAUNCH_PAGE);
        /* a Chihiro's test mode goes on in the program it chains to (core.c) */
        g_handoff.test_run = nc_chihiro_on() && chihiro_in_test(k);
        g_handoff.have = true;
        k->relaunch = true;
        nc_mm_keep_drop(page);              /* it goes with the handed over page */
        nc_mm_keep_save(k, g_av_saved);
        nc_kernel_request_stop(k, f, "relaunch into %s (launch type %u)", xbe, nc_vm_rd32(k->vm, page));
        return true;
    }
    return false;
}

/* The dashboard starts the disc in the drive with a quick reboot that names
 * nothing (its legal information accepted, a game's disc in): the kernel boots
 * the disc. Without a disc, the dashboard closes as before. */
static bool dashboard_starts_disc(NcKernel *k, NcFrame *f)
{
    if (strcasecmp(k->image_path, NC_DASHBOARD_PATH) || !k->disc || k->disc->fd < 0) {
        return false;
    }
    nc_ex_handoff_drop();
    nc_wr32(g_handoff.page, 0xFFFFFFFFu);
    snprintf((char *)g_handoff.page + LAUNCH_PATH_OFF, LAUNCH_PATH_LEN, "%s", "\\Device\\CdRom0;default.xbe");
    g_handoff.have = true;
    k->relaunch = true;
    nc_mm_keep_save(k, g_av_saved);
    nc_kernel_request_stop(k, f, "the dashboard starts the disc");
    return true;
}

static uint64_t HalReturnToFirmware(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t slot = data_va(k, "LaunchDataPage");
    const uint32_t page = slot ? nc_vm_rd32(k->vm, slot) : 0;
    char host[512];
    if (a[0] == 2 && page) {        /* what the title left for the one it reboots into (its account page...) */
        const uint8_t *pg = nc_vm_host(k->vm, page);
        nc_log("xbased-native", "launch data: type %u, title %08x, path \"%.80s\", data %08x %08x %08x %08x", nc_rd32(pg),
               nc_rd32(pg + 4), (const char *)pg + LAUNCH_PATH_OFF, nc_rd32(pg + LAUNCH_DATA_OFF),
               nc_rd32(pg + LAUNCH_DATA_OFF + 4), nc_rd32(pg + LAUNCH_DATA_OFF + 8), nc_rd32(pg + LAUNCH_DATA_OFF + 12));
    }
    if (nc_chihiro_on() && chihiro_next(k, f, a[0], page)) {
        return 0;
    }
    if (a[0] == 2 && (relaunch_page(k, f, page) || (!page && dashboard_starts_disc(k, f)))) {
        return 0;
    }
    char launch[LAUNCH_PATH_LEN + 1] = "";
    if (page) {
        memcpy(launch, nc_vm_host(k->vm, page + LAUNCH_PATH_OFF), LAUNCH_PATH_LEN);
    }
    /* the title is done (the dashboard, a reboot): the game closes; asking
     * the dashboard for a page of its (an Xbox Live account's creation or
     * recovery) with none installed, the app says why */
    k->quit = true;
    if (a[0] == 2 && page) {
        const uint8_t *pg = nc_vm_host(k->vm, page);
        k->quit_no_dash = nc_rd32(pg) == LDT_LAUNCH_DASHBOARD && nc_rd32(pg + LAUNCH_DATA_OFF) &&
                          !nc_io_host_file(NC_DASHBOARD_PATH, host, sizeof(host));
    }
    nc_kernel_request_stop(k, f, "title returned to the firmware (routine %u%s%s)", a[0],
                           page ? ", launch path " : "", launch);
    return 0;
}

static uint64_t HalInitiateShutdown(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    k->quit = true;
    nc_kernel_request_stop(k, f, "title shut the console down");
    return 0;
}

/* HalReadSMBusValue(Address, Command, ReadWord, DataValue): SMC version, tray, AV pack. */
static unsigned g_smc_version_idx;      /* the SMC's version string, read a byte at a time */

static uint64_t HalReadSMBusValue(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    static const char version[3] = {'P', '0', '1'};
    uint32_t v = 0;
    if ((a[0] & 0xFE) == 0x20) {
        switch (a[1]) {
        case 0x01: v = (uint8_t)version[g_smc_version_idx++ % 3]; break;
        case 0x03: v = k->disc && k->disc->fd >= 0 ? 0x60 : 0x40; break; /* tray closed, media present or not */
        case 0x04: v = av_pack_smc(); break; /* the AV pack, as the TV encoder reports it */
        default: break;
        }
    }
    if (a[3]) {
        nc_vm_wr32(k->vm, a[3], v);
    }
    return NC_STATUS_SUCCESS;
}

/* HalWriteSMBusValue(Address, Command, WriteWord, DataValue): the SMC's
 * reset register (command 2) powers the console off (0x80), resets it
 * (0x01) or cycles its power (0x40); nxdk programs end that way. The game
 * closes, as on HalInitiateShutdown. The LED, the fan and the TV encoder's
 * writes go nowhere. */
static uint64_t HalWriteSMBusValue(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if ((a[0] & 0xFE) == 0x20 && a[1] == 0x02 && (a[3] & 0xC1u)) {
        /* xbased for Game Vault: a reset (not a power off) with a launch data page set is a title going to the
         * dashboard the hard way: Halo 2's Register New Account persists the dashboard's "new account" page, then
         * resets the console through the SMC (Retro-Riot 12-10: back to the dash, xbased gone). The page's XBE
         * boots, as after HalReturnToFirmware */
        const uint32_t slot = data_va(k, "LaunchDataPage");
        const uint32_t page = slot ? nc_vm_rd32(k->vm, slot) : 0;
        /* (only a page asking the dashboard for one of its pages: a game's own page left from its start must not
         * boot it again in place of quitting) */
        if (!(a[3] & 0x80u) && page && !nc_chihiro_on() && nc_rd32(nc_vm_host(k->vm, page)) == LDT_LAUNCH_DASHBOARD) {
            nc_log("xbased-native", "ex: the title resets the console with launch data (type %u): its XBE boots",
                   nc_vm_rd32(k->vm, page));
            if (relaunch_page(k, f, page)) {
                return NC_STATUS_SUCCESS;
            }
        }
        k->quit = true;
        nc_kernel_request_stop(k, f, "title %s the console through the SMC",
                               a[3] & 0x80u ? "shut down" : "reset");
    }
    return NC_STATUS_SUCCESS;
}

/* HalReadSMCTrayState(TrayState, TrayStateChangeCount): the tray closed, a
 * disc in it or none (the dashboard booted alone); it never moves. */
static uint64_t HalReadSMCTrayState(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_vm_wr32(k->vm, a[0], k->disc && k->disc->fd >= 0 ? 0x60 : 0x40);
    if (a[1]) {
        nc_vm_wr32(k->vm, a[1], 0);
    }
    return NC_STATUS_SUCCESS;
}

/* ------------------------------------------------- caches, network PHY */

/* The file cache's size in pages, as XSetFileCacheSize last set it (the
 * XDK's default 64 KiB): read back by XGetFileCacheSize. The cache itself is
 * the host's. */
static uint32_t g_fsc_pages = 16;

static uint64_t FscGetCacheSize(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return g_fsc_pages;
}

/* FscSetCacheSize(NumberOfCachePages) */
static uint64_t FscSetCacheSize(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    g_fsc_pages = a[0];
    return NC_STATUS_SUCCESS;
}

static uint64_t KeBugCheck(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_kernel_request_stop(k, f, "KeBugCheck(%08x) from %08x", a[0], nc_vm_rd32(k->vm, nc_frame_gpr(f, NC_ESP)));
    return 0;
}

/* KeStallExecutionProcessor(MicroSeconds): the processor spins that long, as
 * the console's does, and nothing else of the title runs meanwhile. It
 * returned at once: a driver's wait for its device (look, stall 10 us, a few
 * hundred times) was over before a device that takes real time here could
 * answer, and the time a title measures around a stall didn't pass. A tenth
 * of a second at most (its callers ask for microseconds). */
static uint64_t KeStallExecutionProcessor(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint64_t ns = (uint64_t)(a[0] < 100000u ? a[0] : 100000u) * 1000u;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t until = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec + ns;
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
        if (now >= until) {
            break;
        }
        if (until - now > 500000u) {
            const struct timespec nap = {0, (long)(until - now - 200000u)};
            nanosleep(&nap, NULL);      /* the long ones mostly asleep: the host's other threads run */
        } else {
#if defined(__aarch64__)
            __asm__ volatile("yield");
#else
            __builtin_ia32_pause();
#endif
        }
    }
    nc_ke_time_stale();                 /* the call's cached time is past */
    return 0;
}

/* ----------------------------------------------------------- DPC objects */

/* KDPC: Type 0x00, Inserted 0x02, DpcListEntry 0x04, DeferredRoutine 0x0C, DeferredContext 0x10,
 * SystemArgument1 0x14, SystemArgument2 0x18. */
static uint64_t KeInitializeDpc(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint8_t *d = nc_vm_host(k->vm, a[0]);
    memset(d, 0, 0x1C);
    d[0] = 19; /* DpcObject */
    nc_vm_wr32(k->vm, a[0] + 0x0C, a[1]);
    nc_vm_wr32(k->vm, a[0] + 0x10, a[2]);
    return 0;
}

/* KeSaveFloatingPointState / KeRestoreFloatingPointState: guest FPU state stays put. */
static uint64_t KeFloatingPointState(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return NC_STATUS_SUCCESS;
}

/* ----------------------------------------------------- title information */

static uint32_t data_va(NcKernel *k, const char *name)
{
    for (unsigned o = 1; o < NC_KORDINAL_MAX; o++) {
        const NcKExport *e = nc_kernel_export(o);
        if (e && e->abi == NC_KABI_DATA && strcmp(e->name, name) == 0) {
            return k->data_va[o];
        }
    }
    return 0;
}

/* n bytes (whole words) of the certificate, zeros where it isn't in the
 * headers that were loaded (an early one is shorter). */
static void cert_read(NcKernel *k, uint32_t va, void *out, uint32_t n)
{
    for (uint32_t i = 0; i < n; i += 4) {
        const uint32_t w = nc_vm_phys(k->vm, va + i + 3) != UINT32_MAX ? nc_vm_rd32(k->vm, va + i) : 0;
        memcpy((uint8_t *)out + i, &w, 4);
    }
}

void nc_kernel_title_loaded(NcKernel *k, const NcDisc *disc, const NcDiscFile *xbe, int xbe_fd, uint32_t xbe_base,
                            uint32_t image_size)
{
    k->disc = disc;
    k->xbe_file = xbe;
    k->xbe_fd = xbe_fd;
    k->xbe_base = xbe_base;
    k->xbe_size = image_size;
    nc_mm_note_image(xbe_base, image_size);

    /* Certificate (header 0x118): GameRegion at 0xA0. */
    const uint32_t cert = nc_vm_rd32(k->vm, xbe_base + 0x118);
    /* in the headers that were loaded, or no region told (a damaged header's address faulted here) */
    const bool cert_ok = nc_vm_phys(k->vm, cert + 0xA0) != UINT32_MAX && nc_vm_phys(k->vm, cert + 0xA3) != UINT32_MAX;
    const uint32_t region = cert_ok ? nc_vm_rd32(k->vm, cert + 0xA0) : 0;
    k->game_regions = region;
    k->game_region = region & 1 ? 1 : region & 2 ? 2 : region & 4 ? 4 : 1;
    k->title_id = cert_ok && nc_vm_phys(k->vm, cert + 0x0B) != UINT32_MAX ? nc_vm_rd32(k->vm, cert + 0x08) : 0;

    /* XboxLANKey: HMAC-SHA1(the certificate key, the certificate's LAN key at
     * 0xB0), its first 16 bytes, as the console's kernel sets it for each
     * title it starts. System link's key exchange starts from it: left zero,
     * only other xbased consoles answered a game's search, never xemu or a
     * console over XLink Kai (#642). XboxSignatureKey stays as it was (the
     * saves made so far are signed under it). */
    const uint32_t lan_va = data_va(k, "XboxLANKey");
    if (lan_va && cert_ok && nc_vm_phys(k->vm, cert + 0xBF) != UINT32_MAX) {
        uint8_t lan[16], d[20];
        cert_read(k, cert + 0xB0, lan, sizeof(lan));
        mid_hmac(k_cert_key, lan, sizeof(lan), d);
        memcpy(nc_vm_host(k->vm, lan_va), d, 16);
    }

    /* XeImageFileName: ANSI_STRING { Length, MaximumLength, Buffer }. */
    const char *path = k->image_path[0] ? k->image_path : "\\Device\\CdRom0\\default.xbe";
    const uint32_t len = (uint32_t)strlen(path) + 1;
    uint32_t buf = nc_pool_alloc(k, len);
    memcpy(nc_vm_host(k->vm, buf), path, len);
    uint32_t s = data_va(k, "XeImageFileName");
    if (s) {
        *(uint16_t *)nc_vm_host(k->vm, s) = (uint16_t)(len - 1);
        *(uint16_t *)nc_vm_host(k->vm, s + 2) = (uint16_t)len;
        nc_vm_wr32(k->vm, s + 4, buf);
    }
    /* An XBE on the hard disk: D: is the folder it was launched from, as the
     * launch path's directory part becomes D: on the Xbox (the dashboard's:
     * C:'s root; a relaunch's launch page tells it, core.c). A disc's stays
     * the disc's root, and so does a title update's (E:\TDATA\<title>\$u,
     * booted for the disc's XBE). */
    if (xbe_fd >= 0 && !strstr(path, "\\$u\\")) {
        char dir[sizeof(k->image_path)];
        snprintf(dir, sizeof(dir), "%s", path);
        char *slash = strrchr(dir, '\\');
        if (slash && slash != dir) {
            *slash = 0;
            nc_io_set_launch_dir(dir);
        }
    }
    nc_kernel_set_hd_key(k);

    /* its saves of another console: the certificate's signature key at 0xC0
     * and the alternate titles' IDs at 0x5C and keys at 0xD0 */
    const uint32_t hd_va = data_va(k, "XboxHDKey");
    if (hd_va && cert_ok) {
        uint32_t alt_ids[16];
        uint8_t sig_key[16], alt_keys[16][16];
        cert_read(k, cert + 0xC0, sig_key, sizeof(sig_key));
        cert_read(k, cert + 0x5C, alt_ids, sizeof(alt_ids));
        cert_read(k, cert + 0xD0, alt_keys, sizeof(alt_keys));
        nc_save_sig_title(nc_io_hdd_root(), k->title_id, sig_key, alt_ids, alt_keys, nc_vm_host(k->vm, hd_va));
    }
}

static uint8_t g_cert_key[16];
static bool g_have_cert_key;

void nc_kernel_set_cert_key(const uint8_t key[16])
{
    g_have_cert_key = key != NULL;
    memset(g_cert_key, 0, sizeof(g_cert_key));
    if (key) {
        memcpy(g_cert_key, key, sizeof(g_cert_key));
    }
}

/* xbased for Game Vault: the running title's signature keys as a retail kernel sets them when it loads the XBE:
 * XboxSignatureKey = HMAC-SHA1(certificate key, certificate +0xC0)[0:16], the 16 XboxAlternateSignatureKeys from
 * +0xD0 the same way (XboxLANKey stays: system link with other xbased consoles) */
static void set_signature_keys(NcKernel *k)
{
    if (!g_have_cert_key || !k->xbe_base) {
        return;
    }
    const uint32_t cert = nc_vm_rd32(k->vm, k->xbe_base + 0x118);
    if (nc_vm_phys(k->vm, cert + 0xC0) == UINT32_MAX || nc_vm_phys(k->vm, cert + 0x1CF) == UINT32_MAX) {
        return;
    }
    uint8_t key[16], mac[20];
    const uint32_t sig = data_va(k, "XboxSignatureKey"), alt = data_va(k, "XboxAlternateSignatureKeys");
    for (int i = -1; i < 16; i++) {
        const uint32_t va = i < 0 ? sig : alt ? alt + 16u * (uint32_t)i : 0;
        if (!va) {
            continue;
        }
        for (int b = 0; b < 16; b += 4) {   /* (word reads: the range may cross a page) */
            const uint32_t w = nc_vm_rd32(k->vm, cert + (i < 0 ? 0xC0u : 0xD0u + 16u * (uint32_t)i) + (uint32_t)b);
            memcpy(key + b, &w, 4);
        }
        nc_hmac_sha1(g_cert_key, 16, key, 16, NULL, 0, mac);
        memcpy(nc_vm_host(k->vm, va), mac, 16);
        if (i < 0) {
            static uint32_t logged;
            if (logged != k->title_id) {
                logged = k->title_id;
                nc_log("xbased-native", "ex: %08X signs as a retail console (its key %02x%02x...)", k->title_id, mac[0],
                       mac[1]);
            }
        }
    }
}

void nc_kernel_set_hd_key(NcKernel *k)
{
    const uint32_t va = data_va(k, "XboxHDKey");
    if (va) {
        const uint8_t *e = eeprom(k);
        memcpy(nc_vm_host(k->vm, va), g_sec_plain ? e + 0x36 : g_sec + 0x1C, 16);
    }
    set_signature_keys(k);
    /* The AV pack the system controller reported at boot, which XAPI's
     * XGetAVPack returns (and XGetVideoFlags keeps the HD modes by): left 0,
     * SCART, X-Men Legends never took 720p and drew 4:3 with widescreen on. */
    const uint32_t vm = data_va(k, "HalBootSMCVideoMode");
    if (vm) {
        nc_vm_wr32(k->vm, vm, av_pack_smc());
    }
    /* The hard disk's model and serial number (STRINGs, as its IDENTIFY
     * data has them: 40 and 20 characters, blank-padded), the serial made
     * from the console's so it stays the same on every run. Left empty,
     * their buffer was 0: Xbox Music Mixer copies the serial's 20 bytes as
     * it starts and faulted at address 0. */
    static const struct { const char *name; unsigned len; } k_disk[2] = {
        {"HalDiskModelNumber", 40}, {"HalDiskSerialNumber", 20}};
    for (unsigned i = 0; i < 2; i++) {
        const uint32_t s = data_va(k, k_disk[i].name);
        if (!s) {
            continue;
        }
        char text[48];
        if (i == 0) {
            snprintf(text, sizeof(text), "%-40s", "XBASED HDD");
        } else {
            snprintf(text, sizeof(text), "XB%.12s      ", (const char *)eeprom(k) + 0x34);
        }
        uint8_t *p = nc_vm_host(k->vm, s);
        nc_wr16(p, (uint16_t)k_disk[i].len);
        nc_wr16(p + 2, (uint16_t)k_disk[i].len);
        nc_wr32(p + 4, s + 8);
        memcpy(p + 8, text, k_disk[i].len);
    }
}

void nc_ex_end(bool relaunch)
{
    /* the EEPROM read again from its file by the next run, with that run's
     * settings over it (the app gives them again before it boots) */
    memset(g_eeprom, 0, sizeof(g_eeprom));
    memset(g_eeprom_disk, 0, sizeof(g_eeprom_disk));
    g_eeprom_ready = false;
    memset(g_sec, 0, sizeof(g_sec));
    g_sec_plain = false;
    g_sec_key = 0;
    g_video_flags = -1;
    g_av_pack = NC_AV_PACK_HDTV;
    g_language = 0;
    g_language_fixed = false;
    g_audio_surround = false;
    g_pal60 = true;
    g_tz_minutes = 0;
    g_tz_given = false;
    g_nv_no_sections = -1;
    g_av_saved = 0;                 /* the next boot's from the handoff (nc_mm_keep_restore) */
    g_av_saved_logged = 0;
    g_tv_option_logged = 0;
    g_smc_version_idx = 0;
    g_fsc_pages = 16;
    if (!relaunch) {
        nc_ex_handoff_drop();
    }
}

void nc_ex_register(NcKernel *k)
{
    nc_kernel_impl(k, "ExAllocatePool", ExAllocatePool);
    nc_kernel_impl(k, "ExAllocatePoolWithTag", ExAllocatePoolWithTag);
    nc_kernel_impl(k, "ExFreePool", ExFreePool);
    nc_kernel_impl(k, "ExQueryPoolBlockSize", ExQueryPoolBlockSize);
    nc_kernel_impl(k, "ExQueryNonVolatileSetting", ExQueryNonVolatileSetting);
    nc_kernel_impl(k, "ExSaveNonVolatileSetting", ExSaveNonVolatileSetting);
    nc_kernel_impl(k, "XeLoadSection", XeLoadSection);
    nc_kernel_impl(k, "XeUnloadSection", XeUnloadSection);
    nc_kernel_impl(k, "ObReferenceObjectByHandle", ObReferenceObjectByHandle);
    nc_kernel_impl(k, "ObfDereferenceObject", ObfDereferenceObject);
    nc_kernel_impl(k, "ObfReferenceObject", ObfReferenceObject);
    nc_kernel_impl(k, "ObReferenceObjectByPointer", ObReferenceObjectByPointer);
    nc_kernel_impl(k, "DbgPrint", DbgPrint);
    nc_kernel_impl(k, "DbgBreakPoint", DbgBreakPoint);
    nc_kernel_impl(k, "AvGetSavedDataAddress", AvGetSavedDataAddress);
    nc_kernel_impl(k, "AvSetSavedDataAddress", AvSetSavedDataAddress);
    nc_kernel_impl(k, "AvSendTVEncoderOption", AvSendTVEncoderOption);
    nc_kernel_impl(k, "AvSetDisplayMode", AvSetDisplayMode);
    nc_kernel_impl(k, "HalReadWritePCISpace", HalReadWritePCISpace);
    nc_kernel_impl(k, "HalRegisterShutdownNotification", HalNothing);
    nc_kernel_impl(k, "HalIsResetOrShutdownPending", HalNothing);
    nc_kernel_impl(k, "HalReturnToFirmware", HalReturnToFirmware);
    nc_kernel_impl(k, "HalInitiateShutdown", HalInitiateShutdown);
    nc_kernel_impl(k, "HalReadSMBusValue", HalReadSMBusValue);
    nc_kernel_impl(k, "HalWriteSMBusValue", HalWriteSMBusValue);
    nc_kernel_impl(k, "HalReadSMCTrayState", HalReadSMCTrayState);
    nc_kernel_impl(k, "HalEnableSecureTrayEject", HalNothing);     /* the tray never opens */
    nc_kernel_impl(k, "FscGetCacheSize", FscGetCacheSize);
    nc_kernel_impl(k, "FscSetCacheSize", FscSetCacheSize);
    nc_kernel_impl(k, "PhyGetLinkState", PhyGetLinkState);
    nc_kernel_impl(k, "PhyInitialize", PhyInitialize);
    nc_kernel_impl(k, "KeBugCheck", KeBugCheck);
    nc_kernel_impl(k, "KeStallExecutionProcessor", KeStallExecutionProcessor);
    nc_kernel_impl(k, "KeSaveFloatingPointState", KeFloatingPointState);
    nc_kernel_impl(k, "KeRestoreFloatingPointState", KeFloatingPointState);
    nc_kernel_impl(k, "KeInitializeDpc", KeInitializeDpc);
}
