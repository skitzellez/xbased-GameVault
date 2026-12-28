/*
 * xbased native core — the Sega Chihiro machine: a game's boot.id and its
 * media board. The board's answers are a loaded, ready board's, as
 * Cxbx-Reloaded's media board gives them (src/devices/chihiro/MediaBoard.cpp)
 * and MAME's driver reads its registers (src/mame/sega/chihiro.cpp).
 */
#include "native/arcade/chihiro.h"
#include "native/arcade/arcstate.h"
#include "native/arcade/baseboard.h"
#include "native/arcade/card.h"
#include "native/arcade/iccard.h"
#include "native/arcade/jvs.h"
#include "native/core/irq.h"
#include "native/core/nc.h"

#include "native/kernel/kernel.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "native/net/share.h"

#define MB_IRQ 10           /* the media board's interrupt line */

/* the communication area's commands (offset 0x900200, answered at 0x900000) */
#define MB_CMD_DIMM_SIZE        0x0001
#define MB_CMD_STATUS           0x0100
#define MB_STATUS_READY         5
#define MB_CMD_FIRMWARE_VERSION 0x0101
#define MB_CMD_SYSTEM_TYPE      0x0102
#define MB_SYSTEM_DEVELOPER     0x8000
#define MB_SYSTEM_GDROM         0x0001
#define MB_CMD_SERIAL_NUMBER    0x0103
#define MB_CMD_HARDWARE_TEST    0x0301
#define MB_FIRMWARE             0x0317
#define MB_ADDRESS              0x0A000001u     /* 10.0.0.1, its network's */

/* The newer media board (port 0x40F0's high byte 1), the one the games that
 * check its network part's firmware need (11.01 or later: OutRun 2 SP, Sega
 * Golf 2006; 12.09 G-B.O.S.). Its CPU's memory and its network part are
 * behind a window on the ports, 0x4004 an address and 0x4000 the data
 * (0x4008 bit 7: the address steps a word each access); the CPU's memory
 * behind a second window in it (0xA0000020 an address, 0xA0000000 the
 * data, 0xA0000040 bit 31 the steps). Commands as the communication area's,
 * 32 bytes: the board's at 0x84000020, answered at 0x84000000, rung by a 1
 * at 0x84000040; the network part's at 0x91000200, answered at 0x91000000,
 * rung by a read of 0x90000000. Port 0x40E0 says which answered (bit 0 the
 * board, bit 2 the network part); a bit written there clears it. */
#define NB_WIN_STEP      0x80
#define NB_IND_DATA      0xA0000000u
#define NB_IND_ADDR      0xA0000020u
#define NB_IND_MODE      0xA0000040u
#define NB_IND_STEP      0x80000000u
#define NB_LINK          0xA0001E60u    /* a link speed the game sets */
#define NB_RUN           0x80000140u    /* bit 0: the board's program runs */
#define NB_ANSWER        0x84000000u
#define NB_COMMAND       0x84000020u
#define NB_RING          0x84000040u
#define NB_PROGRAM       0x84800000u    /* the program the game loads (its firmware.bin) */
#define NB_NET_RING      0x90000000u
#define NB_NET_ANSWER    0x91000000u
#define NB_NET_COMMAND   0x91000200u
#define NB_NET_FIRMWARE  0x1101
#define NB_CAUSE_BOARD   1
#define NB_CAUSE_NET     4
#define NB_AREA          NC_MB_AREA

/* the games that need the newer board, by boot.id, and the network part's
 * firmware they want */
static const struct {
    const char *id;
    uint16_t net_firmware;
} k_newer_board[] = {
    {"SBJE", NB_NET_FIRMWARE},  /* OutRun2 Special Tours */
    {"SBLF", NB_NET_FIRMWARE},  /* SEGA GOLFCLUB Next Tours (Sega Golf 2006) */
    {"SBHQ", NB_NET_FIRMWARE},  /* Maximum Tune ver.B */
    {"SBKD", NB_NET_FIRMWARE},  /* Maximum Tune 2, both */
    /* G-B.O.S.: its test program waits for the network part's version, the
     * game wants 12.09 or later (its error 14) (#783) */
    {"SBJK", 0x1209},
};

static NcMbState g_mb;
static uint16_t g_net_firmware = NB_NET_FIRMWARE;

static void field(char *out, size_t cap, const uint8_t *b, size_t n)
{
    size_t i = 0;
    for (; i < n && i + 1 < cap && b[i]; i++) {
        out[i] = b[i] >= 0x20 && b[i] < 0x7F ? (char)b[i] : '?';
    }
    out[i] = 0;
    while (i && out[i - 1] == ' ') {
        out[--i] = 0;
    }
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24);
}

static int bcd(unsigned v)
{
    return (int)((v >> 12 & 15) * 1000 + (v >> 8 & 15) * 100 + (v >> 4 & 15) * 10 + (v & 15));
}

bool nc_chihiro_bootid(const uint8_t *b, size_t n, NcChihiroBootId *out)
{
    if (n < 0x100 || memcmp(b, "BTID", 4) || memcmp(b + 0x20, "XBAM", 4)) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    field(out->game_id, sizeof(out->game_id), b + 0x30, 8);
    field(out->maker, sizeof(out->maker), b + 0x60, 0x20);
    field(out->name, sizeof(out->name), b + 0x80, 0x20);
    field(out->exe, sizeof(out->exe), b + 0xA0, 0x20);
    field(out->test, sizeof(out->test), b + 0xC0, 0x20);
    out->regions = rd32(b + 0x38);
    out->video = b[0x2C];
    out->type3 = b[0x2E] != 0;
    /* the year in binary (0x07D3) or in BCD (0x2004), the month and day so too */
    const unsigned y = (unsigned)b[0x28] | (unsigned)b[0x29] << 8;
    const bool in_bcd = y >= 0x1990 && y < 0x2100;
    out->year = in_bcd ? bcd(y) : (int)y;
    out->month = in_bcd ? bcd(b[0x2A]) : b[0x2A];
    out->day = in_bcd ? bcd(b[0x2B]) : b[0x2B];
    return out->exe[0] != 0;
}

bool nc_arc_path(const char *dir, const char *rel, char *out, size_t cap)
{
    const size_t n = strlen(dir);
    const bool sep = n && (dir[n - 1] == '/' || dir[n - 1] == '\\');
    while (*rel == '\\' || *rel == '/') {
        rel++;
    }
    const int len = snprintf(out, cap, "%s%s%s", dir, sep ? "" : "/", rel);
    if (len < 0 || (size_t)len >= cap) {
        return false;
    }
    for (char *c = out + n; *c; c++) {
        *c = *c == '\\' ? '/' : *c;
    }
    struct stat st;
    if (!stat(out, &st)) {
        return true;
    }
#ifdef _WIN32
    return false;
#else
    /* each name of rel in the folder before it, its spelling there */
    size_t at = n + (sep ? 0 : 1);      /* (after a '/': at >= 1) */
    while (out[at]) {
        char *end = strchr(out + at, '/');
        const size_t k = end ? (size_t)(end - (out + at)) : strlen(out + at);
        const char keep = out[at + k];
        out[at + k] = 0;
        const bool there = !stat(out, &st);
        out[at + k] = keep;
        if (!there) {
            out[at - 1] = 0;
            DIR *d = opendir(out[0] ? out : "/");
            out[at - 1] = '/';
            bool found = false;
            for (struct dirent *de; d && !found && (de = readdir(d));) {
                if (strlen(de->d_name) == k && !strncasecmp(de->d_name, out + at, k)) {
                    memcpy(out + at, de->d_name, k);
                    found = true;
                }
            }
            if (d) {
                closedir(d);
            }
            if (!found) {
                return false;
            }
        }
        at += k + (end ? 1 : 0);
    }
    return !stat(out, &st);
#endif
}

bool nc_chihiro_bootid_file(const char *dir, NcChihiroBootId *out)
{
    char p[1024];
    if (!nc_arc_path(dir, "boot.id", p, sizeof(p))) {
        return false;
    }
    FILE *f = fopen(p, "rb");
    if (!f) {
        return false;
    }
    uint8_t b[NC_CHIHIRO_BOOTID_SIZE];
    const size_t got = fread(b, 1, sizeof(b), f);
    fclose(f);
    return nc_chihiro_bootid(b, got, out);
}

bool nc_chihiro_bootid_of(const char *path, NcChihiroBootId *out)
{
    char up[1024];
    snprintf(up, sizeof(up), "%s", path);
    for (int level = 0; level < 4; level++) {
        if (nc_chihiro_bootid_file(up, out)) {
            return true;
        }
        char *b = strrchr(up, '/'), *b2 = strrchr(up, '\\');
        b = b2 > b ? b2 : b;
        if (!b) {
            return false;
        }
        *b = 0;
    }
    return false;
}

void nc_chihiro_start(const NcChihiroBootId *id)
{
    memset(&g_mb, 0, sizeof(g_mb));
    g_mb.on = true;
    g_mb.id = *id;
    g_net_firmware = NB_NET_FIRMWARE;
    for (size_t i = 0; i < sizeof(k_newer_board) / sizeof(k_newer_board[0]); i++) {
        if (!strcmp(id->game_id, k_newer_board[i].id)) {
            g_mb.newer = true;
            g_net_firmware = k_newer_board[i].net_firmware;
        }
    }
    /* its network part running, its firmware loaded at power on: the games
     * that bring their own (OutRun 2 SP, Golf) load it again only if not */
    g_mb.run = g_mb.newer ? 1 : 0;
    nc_log("xbased-arcade", "Chihiro: %s (%s, %s), %s, %04d-%02d-%02d, regions %08x, %s board%s", id->name,
           id->game_id, id->maker, id->exe, id->year, id->month, id->day, id->regions,
           id->type3 ? "Type-3" : "Type-1", g_mb.newer ? ", the newer media board" : "");
}

bool nc_chihiro_on(void)
{
    return g_mb.on;
}

void nc_chihiro_set_test_run(bool on)
{
    g_mb.test_run = g_mb.on && on;
}

bool nc_chihiro_test_run(void)
{
    return g_mb.test_run;
}

static void sys_end(void);
static void com_end(void);

/* The run ended (native/dev nc_dev_end: no device thread, the USB devices
 * let go of): the machine as before the first run. Only a Chihiro game's
 * boot starts it again (nc_chihiro_start), so a console game after one
 * finds no media board, no boards and no card reader. */
void nc_arc_end(void)
{
    nc_baseboard_end();
    nc_jvs_end();
    nc_card_end();
    nc_iccard_start(false);
    memset(&g_mb, 0, sizeof(g_mb));
    g_net_firmware = NB_NET_FIRMWARE;
    sys_end();
    com_end();
}

const char *nc_chihiro_save_name(void)
{
    static char name[64];       /* (made again at each call) */
    if (!g_mb.on || !g_mb.id.game_id[0]) {
        return NULL;
    }
    /* its id and its name: the versions that share an id (Maximum Tune 2's
     * Japanese and export ones) keep theirs apart */
    int n = snprintf(name, sizeof(name), "%s ", g_mb.id.game_id);
    for (const char *c = g_mb.id.name; *c && n < (int)sizeof(name) - 1; c++) {
        const bool ok = (*c >= '0' && *c <= '9') || (*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') ||
                        *c == ' ' || *c == '.' || *c == '-';
        name[n++] = ok ? *c : '_';
    }
    while (n > 0 && (name[n - 1] == ' ' || name[n - 1] == '.')) {
        n--;
    }
    name[n] = 0;
    return name;
}

const NcChihiroBootId *nc_chihiro_game(void)
{
    return g_mb.on ? &g_mb.id : NULL;
}

/* The media board's storage: the parts the game wrote (its offsets reach
 * far, the board's memory is up to a GiB), kept in memory and in the game's
 * file, "XBMS" then each part's offset, length and bytes */
typedef struct {
    uint64_t off;
    uint32_t len;
    uint8_t *data;
} SysPart;
#define SYS_MAX (64u << 20)                     /* what a game may keep there */
static SysPart *g_sys;
static int g_nsys;
static bool g_sys_loaded;
static char g_sys_path[1024];

static void sys_load(void)
{
    if (g_sys_loaded) {
        return;
    }
    g_sys_loaded = true;
    const char *name = nc_chihiro_save_name();
    const char *hdd = nc_io_hdd_root();
    if (!name || !hdd || !hdd[0]) {
        return;
    }
    snprintf(g_sys_path, sizeof(g_sys_path), "%s/chihiro", hdd);
    mkdir(g_sys_path, 0755);
    snprintf(g_sys_path, sizeof(g_sys_path), "%s/chihiro/%s.mbsys", hdd, name);
    FILE *f = fopen(g_sys_path, "rb");
    if (!f) {
        return;
    }
    char magic[4];
    uint64_t total = 0;
    if (fread(magic, 1, 4, f) == 4 && !memcmp(magic, "XBMS", 4)) {
        uint8_t h[12];
        while (fread(h, 1, sizeof(h), f) == sizeof(h)) {
            SysPart p = {0};
            memcpy(&p.off, h, 8);
            memcpy(&p.len, h + 8, 4);
            total += p.len;
            SysPart *grown = total <= SYS_MAX ? realloc(g_sys, (size_t)(g_nsys + 1) * sizeof(*g_sys)) : NULL;
            p.data = grown && p.len ? malloc(p.len) : NULL;
            if (!p.data || fread(p.data, 1, p.len, f) != p.len) {
                free(p.data);
                if (grown) {
                    g_sys = grown;
                }
                break;
            }
            g_sys = grown;
            g_sys[g_nsys++] = p;
        }
    }
    fclose(f);
    nc_log("xbased-arcade", "media board: storage from %s (%d parts)", g_sys_path, g_nsys);
}

/* the storage's parts freed (each written to its file as it came) */
static void sys_end(void)
{
    for (int i = 0; i < g_nsys; i++) {
        free(g_sys[i].data);
    }
    free(g_sys);
    g_sys = NULL;
    g_nsys = 0;
    g_sys_loaded = false;
    g_sys_path[0] = 0;
}

static void sys_save(void)
{
    if (!g_sys_path[0]) {
        return;
    }
    char tmp[1040];
    snprintf(tmp, sizeof(tmp), "%s.new", g_sys_path);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        return;
    }
    bool ok = fwrite("XBMS", 1, 4, f) == 4;
    for (int i = 0; ok && i < g_nsys; i++) {
        uint8_t h[12];
        memcpy(h, &g_sys[i].off, 8);
        memcpy(h + 8, &g_sys[i].len, 4);
        ok = fwrite(h, 1, sizeof(h), f) == sizeof(h) && fwrite(g_sys[i].data, 1, g_sys[i].len, f) == g_sys[i].len;
    }
    ok = fclose(f) == 0 && ok;
    if (ok) {
        remove(g_sys_path);
        ok = rename(tmp, g_sys_path) == 0;
    }
    if (!ok) {
        remove(tmp);
    }
}

void nc_chihiro_sys_read(uint64_t off, uint8_t *buf, uint32_t len)
{
    memset(buf, 0, len);                        /* never written: zeros */
    sys_load();
    for (int i = 0; i < g_nsys; i++) {
        const SysPart *p = &g_sys[i];
        const uint64_t a = off > p->off ? off : p->off;
        const uint64_t b = off + len < p->off + p->len ? off + len : p->off + p->len;
        if (a < b) {
            memcpy(buf + (a - off), p->data + (a - p->off), (size_t)(b - a));
        }
    }
}

void nc_chihiro_sys_write(uint64_t off, const uint8_t *buf, uint32_t len)
{
    sys_load();
    if (!len || !g_sys_path[0]) {
        return;
    }
    /* the parts it touches or meets, one with the new bytes */
    uint64_t lo = off, hi = off + len, total = 0;
    for (int i = 0; i < g_nsys; i++) {
        const SysPart *p = &g_sys[i];
        if (p->off <= hi && off <= p->off + p->len) {
            lo = p->off < lo ? p->off : lo;
            hi = p->off + p->len > hi ? p->off + p->len : hi;
        } else {
            total += p->len;
        }
    }
    if (total + (hi - lo) > SYS_MAX) {
        return;
    }
    SysPart n = {lo, (uint32_t)(hi - lo), malloc((size_t)(hi - lo))};
    if (!n.data) {
        return;
    }
    memset(n.data, 0, n.len);
    int kept = 0;
    for (int i = 0; i < g_nsys; i++) {
        SysPart *p = &g_sys[i];
        if (p->off <= hi && off <= p->off + p->len) {
            memcpy(n.data + (p->off - lo), p->data, p->len);
            free(p->data);
        } else {
            g_sys[kept++] = *p;
        }
    }
    memcpy(n.data + (off - lo), buf, len);
    SysPart *grown = realloc(g_sys, (size_t)(kept + 1) * sizeof(*g_sys));
    if (!grown) {
        free(n.data);
        g_nsys = kept;
        return;
    }
    g_sys = grown;
    g_sys[kept] = n;
    g_nsys = kept + 1;
    sys_save();
}

/* the ports the board was used through, the first accesses of each logged;
 * the unknown accesses, commands, reads and writes logged (the first few) */
static struct {
    uint16_t port;
    bool out;
    unsigned n;
} g_port_seen[48];
static unsigned g_unknown_logged, g_read_logged, g_cmd_logged, g_write_logged;

static void com_end(void)
{
    memset(g_port_seen, 0, sizeof(g_port_seen));
    g_unknown_logged = g_read_logged = g_cmd_logged = g_write_logged = 0;
}

static void note_port(uint16_t port, bool out, uint32_t v)
{
    for (unsigned i = 0; i < sizeof(g_port_seen) / sizeof(g_port_seen[0]); i++) {
        if (g_port_seen[i].n && (g_port_seen[i].port != port || g_port_seen[i].out != out)) {
            continue;
        }
        if (!g_port_seen[i].n) {
            g_port_seen[i].port = port, g_port_seen[i].out = out;
        }
        if (g_port_seen[i].n++ < 3) {
            nc_log("xbased-arcade", "media board port %04x %s %08x", port, out ? "<-" : "->", v);
        }
        return;
    }
}

static bool command(const uint8_t *in, uint32_t len, uint8_t *o, bool part, uint8_t *(*host)(void *ctx, uint32_t va),
                    void *ctx);

static void unknown_at(const char *what, uint32_t addr, bool out, uint32_t v)
{
    if (g_unknown_logged++ < 24) {
        nc_log("xbased-arcade", "media board: %s %08x %s %08x, unknown", what, addr, out ? "<-" : "->", v);
    }
}

/* the newer board's answer: its bit in port 0x40E0, the interrupt a fresh rise */
static void newer_answered(uint8_t cause)
{
    g_mb.cause |= cause;
    nc_irq_set(MB_IRQ, false);
    nc_irq_set(MB_IRQ, true);
}

static uint32_t area_rd(const uint8_t *a, uint32_t off)
{
    return off + 4 <= NB_AREA ? rd32(a + off) : 0;
}

static void area_wr(uint8_t *a, uint32_t off, uint32_t v)
{
    if (off + 4 <= NB_AREA) {
        wr32(a + off, v);
    }
}

/* the newer board's CPU memory, as its second window reaches it */
static uint32_t board_rd(uint32_t a)
{
    if (a == NB_RUN) {
        return g_mb.run;
    }
    if (a - NB_ANSWER < NB_AREA * 3) {
        return area_rd(g_mb.nb[(a - NB_ANSWER) / NB_AREA], (a - NB_ANSWER) % NB_AREA);
    }
    unknown_at("board read", a, false, 0);
    return 0;
}

static void board_wr(uint32_t a, uint32_t v)
{
    if (a == NB_RUN) {
        g_mb.run = v;
    } else if (a == NB_RING) {
        /* the command taken: its area cleared, for the next */
        if (v & 1 && command(g_mb.nb[1], NB_AREA, g_mb.nb[0], false, NULL, NULL)) {
            memset(g_mb.nb[1], 0, NB_AREA);
            newer_answered(NB_CAUSE_BOARD);
        }
    } else if (a - NB_ANSWER < NB_AREA * 3) {
        area_wr(g_mb.nb[(a - NB_ANSWER) / NB_AREA], (a - NB_ANSWER) % NB_AREA, v);
    } else if (a - NB_PROGRAM >= 0x100000) {
        unknown_at("board write", a, true, v);
    }
}

/* the newer board through the ports' window */
static uint32_t window_rd(uint32_t a)
{
    switch (a) {
    case NB_IND_DATA: {
        const uint32_t v = board_rd(g_mb.ind_addr);
        g_mb.ind_addr += g_mb.ind_mode & NB_IND_STEP ? 4 : 0;
        return v;
    }
    case NB_IND_ADDR: return g_mb.ind_addr;
    case NB_IND_MODE: return g_mb.ind_mode;
    case NB_LINK: return g_mb.link;
    case NB_NET_RING:
        if (command(g_mb.part[1], NB_AREA, g_mb.part[0], true, NULL, NULL)) {
            memset(g_mb.part[1], 0, NB_AREA);
            newer_answered(NB_CAUSE_NET);
        }
        return 0;
    default: break;
    }
    if (a - NB_NET_ANSWER < NB_AREA) {
        return area_rd(g_mb.part[0], a - NB_NET_ANSWER);
    }
    if (a - NB_NET_COMMAND < NB_AREA) {
        return area_rd(g_mb.part[1], a - NB_NET_COMMAND);
    }
    unknown_at("read", a, false, 0);
    return 0;
}

static void window_wr(uint32_t a, uint32_t v)
{
    switch (a) {
    case NB_IND_DATA:
        board_wr(g_mb.ind_addr, v);
        g_mb.ind_addr += g_mb.ind_mode & NB_IND_STEP ? 4 : 0;
        return;
    case NB_IND_ADDR: g_mb.ind_addr = v; return;
    case NB_IND_MODE: g_mb.ind_mode = v; return;
    case NB_LINK: g_mb.link = v; return;
    default: break;
    }
    if (a - NB_NET_ANSWER < NB_AREA) {
        area_wr(g_mb.part[0], a - NB_NET_ANSWER, v);
    } else if (a - NB_NET_COMMAND < NB_AREA) {
        area_wr(g_mb.part[1], a - NB_NET_COMMAND, v);
    } else {
        unknown_at("write", a, true, v);
    }
}

bool nc_chihiro_port_in(uint16_t port, unsigned bytes, uint32_t *value)
{
    if (!g_mb.on || port < 0x4000 || port > 0x40FF) {
        return false;
    }
    uint32_t v = 0;
    switch (port) {
    case 0x4000:
        if (g_mb.newer) {
            v = window_rd(g_mb.win_addr);
            g_mb.win_addr += g_mb.win_mode & NB_WIN_STEP ? 4 : 0;
        }
        break;
    case 0x4004: v = g_mb.win_addr; break;
    case 0x4008: v = g_mb.win_mode; break;
    case 0x40E0: v = g_mb.newer ? g_mb.cause : 1; break; /* the old board: alive */
    case 0x401E: v = MB_FIRMWARE; break;
    case 0x4020: v = 0x00A0; break;             /* "XBAM", its signature */
    case 0x4022: v = 0x4258; break;
    case 0x4024: v = 0x4D41; break;
    case 0x4026: v = g_mb.handshake; break;
    case 0x40F0: v = g_mb.newer ? 0x0100 : 0; break;   /* which board */
    /* its memory: the size in bits 0-1 (3, a GiB), and in bits 4-6 a kind
     * the 2004 library wants 4 to 6 in before it reads or writes there
     * with the newer board (OutRun 2 SP's test program: its rankings, and
     * the settings it clears when it can't read them, #759) */
    case 0x40F4: v = 0x43; break;
    default: break;
    }
    if (bytes < 4) {
        v &= (1u << (8 * bytes)) - 1;
    }
    if (port > 0x4008) {
        note_port(port, false, v);
    }
    *value = v;
    return true;
}

bool nc_chihiro_port_out(uint16_t port, unsigned bytes, uint32_t value)
{
    (void)bytes;
    if (!g_mb.on || port < 0x4000 || port > 0x40FF) {
        return false;
    }
    if (port > 0x4008) {
        note_port(port, true, value);
    }
    if (port == 0x4000) {
        if (g_mb.newer) {
            window_wr(g_mb.win_addr, value);
            g_mb.win_addr += g_mb.win_mode & NB_WIN_STEP ? 4 : 0;
        }
    } else if (port == 0x4004) {
        g_mb.win_addr = value;
    } else if (port == 0x4008) {
        g_mb.win_mode = value & 0xFF;
    } else if (port == 0x40E0) {
        g_mb.cause &= (uint8_t)~value;          /* the answers taken */
    } else if (port == 0x40E1) {
        nc_irq_set(MB_IRQ, false);              /* the interrupt taken */
    } else if (port == 0x4026) {
        g_mb.handshake = value;
        if (!(value & 0x100)) {
            /* the host's doorbell (bit 8 clear) after a command: the board's
             * interrupt, a fresh rise, read with the doorbell's value (the
             * 2004 library takes it only then: OutRun 2 SP, Ghost Squad) */
            nc_irq_set(MB_IRQ, false);
            nc_irq_set(MB_IRQ, true);
        }
    }
    return true;
}

void nc_chihiro_com_read(uint32_t off, uint8_t *buf, uint32_t len)
{
    memset(buf, 0, len);
    if (off == 0x5FFCE9 && len >= 4) {
        wr32(buf, 0x10000);
    } else if (off == 0x800000 || off == 0x800200) {
        memcpy(buf, g_mb.net, len < sizeof(g_mb.net) ? len : sizeof(g_mb.net));
    } else if (off == 0x900000 || off == 0x900200) {
        memcpy(buf, g_mb.sys, len < sizeof(g_mb.sys) ? len : sizeof(g_mb.sys));
    } else if (off != 0xD00000) {
        if (g_read_logged++ < 10) {
            nc_log("xbased-arcade", "mbcom: read of %u at %06x, unknown", len, off);
        }
    }
}

/* A command (len bytes at in) for the board (part: its network part), its
 * answer at o, true if there is one */
static bool command(const uint8_t *in, uint32_t len, uint8_t *o, bool part, uint8_t *(*host)(void *ctx, uint32_t va),
                    void *ctx)
{
    if (len < 4) {
        return false;
    }
    const uint16_t cmd = (uint16_t)(in[2] | in[3] << 8);
    if (!cmd) {
        return false;
    }
    memset(o + 4, 0, 12);
    switch (cmd) {
    case MB_CMD_DIMM_SIZE: wr32(o + 4, 1024u << 20); break;
    case MB_CMD_STATUS: wr32(o + 4, MB_STATUS_READY), wr32(o + 8, 100); break;
    case MB_CMD_FIRMWARE_VERSION: wr32(o + 4, part ? g_net_firmware : MB_FIRMWARE); break;
    case MB_CMD_SYSTEM_TYPE: wr32(o + 4, MB_SYSTEM_DEVELOPER | MB_SYSTEM_GDROM); break;
    case MB_CMD_SERIAL_NUMBER: memcpy(o + 4, "A89E-25A47354512", 16); break;
    case MB_CMD_HARDWARE_TEST: {
        /* the test's kind back, "TEST OK" where it asked */
        const uint32_t kind = len >= 8 ? rd32(in + 4) : 0, at = len >= 12 ? rd32(in + 8) : 0;
        wr32(o + 4, kind);
        uint8_t *p = at && host ? host(ctx, at) : NULL;
        if (p) {
            memcpy(p, "TEST OK", 8);
        }
        break;
    }
    case 0x0415:
    case 0x0608: wr32(o + 4, MB_ADDRESS); break;   /* the board's network address */
    case 0x0602: wr32(o + 4, 0xFFFF); break;
    /* the network part's sockets: nobody ever connects to the game's (Sega
     * Golf took the 0 of an accept as a client and quit to its test
     * program); the others do nothing and are fine (socket 0, none ready) */
    case 0x0401: wr32(o + 4, 0xFFFFFFFFu); break;
    case 0x0402:
    case 0x0403:
    case 0x0408:
    case 0x040B:
    case 0x040C:
    case 0x040E:
    case 0x0104:
    case 0x0204:
    case 0x0601:
    case 0x0605:
    case 0x0606:
    case 0x0607: break;
    default: {
        if (g_cmd_logged++ < 20) {
            nc_log("xbased-arcade", "mbcom: command %04x, unknown", cmd);
        }
        break;
    }
    }
    /* the sequence number back, the command with its answer bit */
    o[0] = in[0], o[1] = in[1];
    o[2] = (uint8_t)cmd, o[3] = (uint8_t)((cmd >> 8) | 0x80);
    return true;
}

void nc_chihiro_com_write(uint32_t off, const uint8_t *buf, uint32_t len, uint8_t *(*host)(void *ctx, uint32_t va),
                          void *ctx)
{
    if (g_write_logged++ < 40) {
        nc_log("xbased-arcade", "mbcom: write of %u at %06x (%02x %02x %02x %02x)", len, off, len > 0 ? buf[0] : 0,
               len > 1 ? buf[1] : 0, len > 2 ? buf[2] : 0, len > 3 ? buf[3] : 0);
    }
    switch (off) {
    case 0x5FFCE9:
        nc_irq_set(MB_IRQ, true);
        break;
    case 0x800000:
        memcpy(g_mb.net, buf, len < sizeof(g_mb.net) ? len : sizeof(g_mb.net));
        nc_irq_set(MB_IRQ, true);
        break;
    case 0x800200:
        wr32(g_mb.net, MB_ADDRESS);             /* an address to look up: the board's */
        nc_irq_set(MB_IRQ, true);
        break;
    case 0x900000:
        memcpy(g_mb.sys, buf, len < sizeof(g_mb.sys) ? len : sizeof(g_mb.sys));
        nc_irq_set(MB_IRQ, true);
        break;
    case 0x900200: {
        uint8_t in[512];
        const uint32_t n = len < sizeof(in) ? len : sizeof(in);
        memcpy(in, buf, n);
        if (command(in, n, g_mb.sys, false, host, ctx)) {
            nc_irq_set(MB_IRQ, true);
        }
        break;
    }
    default:
        break;
    }
}

NcMbState *nc_chihiro_state(void)
{
    return &g_mb;
}
