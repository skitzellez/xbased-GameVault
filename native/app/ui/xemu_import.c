/*
 * xbased front end — xemu's saves brought in (xemu_import.h).
 *
 * xemu.toml's [sys.files] names the files: bootrom_path (the MCPX 1.0 boot
 * ROM), flashrom_path (the BIOS), eeprom_path (the EEPROM, default beside
 * xemu.toml) and hdd_path (the hard disk: qcow2, or raw). The disk's E:
 * partition is FATX; its UDATA and TDATA trees are copied into the hard
 * disk folder's Partition1, then re-signed:
 *
 * Games sign with XAPI's XCalculateSignature: roamable = HMAC-SHA1(title
 * key, data), the title key being HMAC-SHA1(certificate key, the XBE
 * certificate's signature key)[0:16]; locked to the console = HMAC-SHA1(HD
 * key, roamable). Downloaded content's ContentMeta.xbx: HMAC-SHA1(HMAC-SHA1
 * (HD key, its folder's title id), its header). xbased's kernel signs as a console whose
 * title keys are zero and whose HD key is its EEPROM's (native/kernel/ex.c,
 * nc_kernel_set_hd_key). A signature is looked for where games put it (the
 * start, 4, the end, the end before padding, a .sig file beside) and
 * replaced only when it checks with xemu's keys. Every game has its own
 * places, so a file whose signatures aren't found (or its header's alone,
 * with others over it perhaps) stays as it was, and the kernel accepts it as
 * the game checks it (native/kernel/save_sig.c), by the note each title
 * brought in gets (note_saves).
 *
 * The certificate key comes from the BIOS's 2BL (RC4 under the boot ROM's
 * key at 0x1A5; the 24 KiB below the flash's last 512 bytes), found by the
 * EEPROM key before it (its HMAC midstates), and isn't kept; the HD key, in
 * the note, from the EEPROM's encrypted section.
 */
#include "native/app/ui/xemu_import.h"
#include "native/app/ui/config.h"
#include "native/app/ui/library.h"
#include "native/core/nc.h"
#include "native/kernel/host_name.h"
#include "native/kernel/save_mac.h"
#include "native/kernel/save_sig.h"
#include "native/kernel/xc_crypto.h"

#include <SDL3/SDL.h>
#include <ctype.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

/* raw deflate, for a qcow2 image's compressed clusters */
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "stb_image.h"

#define E_OFFSET 0xABE80000ull      /* the E: partition (Partition1) on the disk */
#define E_SIZE 0x1312D6000ull
#define MAX_FILE (128u << 20)
/* A console's E:\UDATA holds a folder per game it ever saved: a well-used
 * one had more than 512 (#721), and the titles past the list were copied
 * but never re-signed. */
#define MAX_TITLES 4096
#define MAX_FILES 32768

/* xbased for Game Vault (xi_start_titles): those titles only (the disc's games: a 2-in-1 disc's each have their own),
 * and the disc that gives their keys (every XBE's on it, xd_disc_titles) */
#define MAX_ONLY 64
static uint32_t g_only[MAX_ONLY];
static int g_only_n;
static char g_extra_game[1100];
static uint32_t g_disc_ids[MAX_ONLY];
static uint8_t g_disc_keys[MAX_ONLY][16];
static int g_disc_n;

static bool only_has(uint32_t id)
{
    for (int i = 0; i < g_only_n; i++) {
        if (g_only[i] == id) {
            return true;
        }
    }
    return false;
}

static uint32_t rd32le(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t rd64be(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) {
        v = v << 8 | p[i];
    }
    return v;
}

static uint32_t rd32be(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

/* ------------------------------------------------------------ the keys */

/* The retail and debug kernels' EEPROM keys by their HMAC-SHA1 midstates
 * (inner, outer), as xemu's hw/xbox/eeprom_generation.c gives them. */
static const uint32_t k_eeprom_keys[][2][5] = {
    {{0x72127625, 0x336472B9, 0xBE609BEA, 0xF55E226B, 0x99958DAC},
     {0x76441D41, 0x4DE82659, 0x2E8EF85E, 0xB256FACA, 0xC4FE2DE8}},
    {{0x39B06E79, 0xC9BD25E8, 0xDBC6B498, 0x40B4389D, 0x86BBD7ED},
     {0x9B49BED3, 0x84B430FC, 0x6B8749CD, 0xEBFE5FE5, 0xD96E7393}},
    {{0x8058763A, 0xF97D4E0E, 0x865A9762, 0x8A3D920D, 0x08995B2C},
     {0x01075307, 0xA2F1E037, 0x1186EEEA, 0x88DA9992, 0x168A5609}},
    {{0x85F9E51A, 0xE04613D2, 0x6D86A50C, 0x77C32E3C, 0x4BD717A4},
     {0x5D7A9C6B, 0xE1922BEB, 0xB82CCDBC, 0x3137AB34, 0x486B52B3}},
};
#define N_EEPROM_KEYS (sizeof(k_eeprom_keys) / sizeof(k_eeprom_keys[0]))

static void hmac_mid(unsigned key, const uint8_t *data, size_t len, uint8_t out[20])
{
    NcSha1 s;
    uint8_t inner[20];
    nc_sha1_init(&s);
    memcpy(s.h, k_eeprom_keys[key][0], sizeof(s.h));
    s.len = 64;
    nc_sha1_update(&s, data, len);
    nc_sha1_final(&s, inner);
    nc_sha1_init(&s);
    memcpy(s.h, k_eeprom_keys[key][1], sizeof(s.h));
    s.len = 64;
    nc_sha1_update(&s, inner, sizeof(inner));
    nc_sha1_final(&s, out);
}

/* The HD key in an EEPROM image's encrypted section; false: it checks with
 * none of the keys (kept in the clear). */
static bool eeprom_hd_key(const uint8_t *e, uint8_t key[16])
{
    for (unsigned k = 0; k < N_EEPROM_KEYS; k++) {
        uint8_t seed[20], plain[0x1C], hash[20];
        hmac_mid(k, e, 20, seed);
        memcpy(plain, e + 20, sizeof(plain));
        NcRc4 r;
        nc_rc4_key(&r, seed, sizeof(seed));
        nc_rc4_crypt(&r, plain, sizeof(plain));
        hmac_mid(k, plain, sizeof(plain), hash);
        if (!memcmp(hash, e, 20)) {
            memcpy(key, plain + 8, 16);
            return true;
        }
    }
    return false;
}

/* The certificate key in a BIOS for the MCPX 1.0 boot ROM. */
static bool bios_cert_key(const uint8_t *mcpx, size_t mn, const uint8_t *flash, size_t fn, uint8_t key[16])
{
    enum { BL_SIZE = 0x6000, BL_END = 0x200, RC4_AT = 0x1A5 };
    if (mn != 512 || fn < BL_SIZE + BL_END) {
        return false;
    }
    uint8_t *bl = malloc(BL_SIZE);
    if (!bl) {
        return false;
    }
    memcpy(bl, flash + fn - BL_END - BL_SIZE, BL_SIZE);
    NcRc4 r;
    nc_rc4_key(&r, mcpx + RC4_AT, 16);
    nc_rc4_crypt(&r, bl, BL_SIZE);
    bool found = false;
    for (size_t off = 0; off + 48 <= BL_SIZE && !found; off++) {
        uint8_t pad[64];
        memset(pad, 0x36, sizeof(pad));
        for (int i = 0; i < 16; i++) {
            pad[i] ^= bl[off + i];
        }
        NcSha1 s;
        nc_sha1_init(&s);
        nc_sha1_update(&s, pad, sizeof(pad));      /* one block: s.h is the midstate */
        for (unsigned k = 0; k < N_EEPROM_KEYS; k++) {
            if (!memcmp(s.h, k_eeprom_keys[k][0], sizeof(s.h))) {
                memcpy(key, bl + off + 16, 16);
                found = true;
                break;
            }
        }
    }
    free(bl);
    return found;
}

/* SHA-1 of the MCPX 1.0 boot ROM's RC4 key (its bytes 0x1A5-0x1B4), the
 * boot ROM xemu runs: a boot ROM without it opens no BIOS here. */
static const uint8_t k_mcpx10_key_sha1[20] = {0xd9, 0xff, 0xec, 0xb1, 0xda, 0x78, 0xa4, 0x02, 0xe1, 0x1d,
                                              0xde, 0x3e, 0x98, 0x52, 0x65, 0x20, 0x87, 0x4d, 0x83, 0xef};

/* A 512-byte boot ROM's RC4 key the MCPX 1.0's */
static bool is_mcpx10(const uint8_t *mcpx)
{
    uint8_t h[20];
    NcSha1 sh;
    nc_sha1_init(&sh);
    nc_sha1_update(&sh, mcpx + 0x1A5, 16);
    nc_sha1_final(&sh, h);
    return !memcmp(h, k_mcpx10_key_sha1, sizeof(h));
}

/* The certificate key from xemu's boot ROM and BIOS (paths from its
 * xemu.toml, "" not named); none: why, for the log and the message. The
 * key is the same on every retail Xbox, in the 2BL of an Xbox v1.0's own
 * BIOS and of most modified ones (Complex 4627); an Xbox v1.1 or later's
 * own BIOS (kernels 4817 to 5838) has its 2BL opened by a flash loader
 * under the MCPX 1.1's key instead, and can't be read with the MCPX 1.0's,
 * and some modified ones that boot in xemu keep no key there (EvoX M8,
 * #776). */
static bool cert_from_files(const char *mcpxp, const char *flashp, uint8_t key[16], char *why, size_t wn)
{
    why[0] = 0;
    /* the files by their names (the message shows it; the log has xemu.toml's paths) */
    const char *ms = strrchr(mcpxp, '/'), *mb = strrchr(mcpxp, '\\');
    const char *fs = strrchr(flashp, '/'), *fb = strrchr(flashp, '\\');
    const char *mname = (mb > ms ? mb : ms) ? (mb > ms ? mb : ms) + 1 : mcpxp;
    const char *fname = (fb > fs ? fb : fs) ? (fb > fs ? fb : fs) + 1 : flashp;
    if (!mcpxp[0]) {
        snprintf(why, wn, "xemu.toml names no boot ROM (bootrom_path)");
        return false;
    }
    if (!flashp[0]) {
        snprintf(why, wn, "xemu.toml names no BIOS (flashrom_path)");
        return false;
    }
    size_t mn = 0, fn = 0;
    uint8_t *mcpx = SDL_LoadFile(mcpxp, &mn);
    uint8_t *flash = mcpx ? SDL_LoadFile(flashp, &fn) : NULL;
    bool ok = false;
    if (!mcpx) {
        snprintf(why, wn, "the boot ROM %s can't be read", mname);
    } else if (!flash) {
        snprintf(why, wn, "the BIOS %s can't be read", fname);
    } else if (mn != 512) {
        snprintf(why, wn, "the boot ROM %s is %zu bytes, not the 512 of the MCPX 1.0 boot ROM", mname, mn);
    } else {
        if (!is_mcpx10(mcpx)) {
            snprintf(why, wn, "the boot ROM %s isn't the MCPX 1.0 one xemu uses (an MCPX 1.1 or a damaged dump)", mname);
        } else if (fn < 0x40000) {
            snprintf(why, wn, "the BIOS %s is %zu bytes, less than a BIOS's 256 KiB", fname, fn);
        } else if (!(ok = bios_cert_key(mcpx, mn, flash, fn, key))) {
            snprintf(why, wn,
                     "the BIOS %s has no key where the MCPX 1.0 boot ROM opens it (an Xbox v1.1 or later's own BIOS, "
                     "kernels 4817 to 5838, and some modified ones such as EvoX M8 have none there; an Xbox v1.0's own "
                     "BIOS or Complex 4627 has, the key is the same on every Xbox)",
                     fname);
        }
    }
    SDL_free(mcpx);
    SDL_free(flash);
    return ok;
}

/* The certificate key from a BIOS and the MCPX 1.0 boot ROM put in the
 * folder of a folder import (#487): an Xbox's saves, or an Xbox 360's of
 * its original Xbox games (they sign as an Xbox does), are signed with it,
 * not with xbased's zero key. Found by their contents, not their names: the
 * boot ROM a 512-byte file holding the MCPX 1.0's RC4 key, the BIOS a file
 * of 256 KiB to 1 MiB whose 2BL opens with it. Their paths into mcpxp and
 * flashp; none: why, if the folder has a boot ROM that isn't one (a .bin or
 * .rom of 512 bytes) or a BIOS that doesn't open, "" if it has neither. */
static bool cert_from_folder(const char *dir, char *mcpxp, size_t mpn, char *flashp, size_t fpn, uint8_t key[16],
                             char *why, size_t wn)
{
    int n = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    uint8_t *mcpx = NULL;
    bool ok = false;
    why[0] = 0;
    char other[300] = "", bios[300] = "", boot[300] = "";  /* a 512-byte .bin / .rom not the MCPX 1.0's;
                                                              a BIOS tried; the boot ROM's name */
    for (int pass = 0; pass < 2 && !ok; pass++) {
        for (int i = 0; names && i < n && !ok && (pass == 0 ? !mcpx : mcpx != NULL); i++) {
            char p[1300];
            snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
            SDL_PathInfo pi;
            if (!SDL_GetPathInfo(p, &pi) || pi.type != SDL_PATHTYPE_FILE ||
                (pass == 0 ? pi.size != 512 : pi.size < 0x40000 || pi.size > 0x100000)) {
                continue;
            }
            size_t len = 0;
            uint8_t *d = SDL_LoadFile(p, &len);
            if (d && pass == 0 && len == 512 && is_mcpx10(d)) {
                mcpx = d;
                snprintf(mcpxp, mpn, "%s", p);
                snprintf(boot, sizeof(boot), "%s", names[i]);
                continue;
            }
            const char *ext = strrchr(names[i], '.');
            if (d && pass == 0 && ext && (!SDL_strcasecmp(ext, ".bin") || !SDL_strcasecmp(ext, ".rom"))) {
                snprintf(other, sizeof(other), "%s", names[i]);
            }
            if (d && pass == 1 && bios_cert_key(mcpx, 512, d, len, key)) {
                snprintf(flashp, fpn, "%s", p);
                ok = true;
            } else if (d && pass == 1) {
                snprintf(bios, sizeof(bios), "%s", names[i]);
            }
            SDL_free(d);
        }
    }
    if (!ok && mcpx && bios[0]) {
        snprintf(why, wn,
                 "the BIOS %s in the folder has no key where the MCPX 1.0 boot ROM opens it (an Xbox v1.1 or later's "
                 "own BIOS, kernels 4817 to 5838, and some modified ones such as EvoX M8 have none there; an Xbox "
                 "v1.0's own BIOS or Complex 4627 has, the key is the same on every Xbox)", bios);
    } else if (!ok && mcpx) {
        snprintf(why, wn, "no BIOS of 256 KiB to 1 MiB in the folder beside the boot ROM %s", boot);
    } else if (!ok && other[0]) {
        snprintf(why, wn, "the boot ROM %s in the folder isn't the MCPX 1.0 one (an MCPX 1.1 or a damaged dump)",
                 other);
    }
    SDL_free(mcpx);
    SDL_free(names);
    return ok;
}

/* xbased's kernel's HD key for the EEPROM it keeps as <hdd>/eeprom.bin (ex.c):
 * its encrypted section's; for an image that kept the section in the clear,
 * its bytes 0x36-0x45; before its first run, the one it will be made with. */
/* xbased for Game Vault: OXOS (github.com/kooscode/oxos, the free BIOS Game Vault's xemu uses) has no 2BL of the
 * stock kind and needs no boot ROM: its kernel takes the retail certificate key from the key block its boot
 * payload names (kernel/boot/bl.h XK_BOOT_PAYLOAD 'OXKP' at bank offset 0x6000 of the top 256 KiB; the key at
 * bytes 16-31 of the block, kernel/src/core/startup.cpp), so saves made under it are signed as on a retail console. */
static bool oxos_cert_key(const uint8_t *flash, size_t fn, uint8_t key[16])
{
    if (!flash || fn < 0x40000) {
        return false;
    }
    const uint8_t *bank = flash + fn - 0x40000, *p = bank + 0x6000;
    if (rd32le(p) != 0x504B584Fu) {     /* 'OXKP' */
        return false;
    }
    const uint32_t off = rd32le(p + 16), size = rd32le(p + 20);
    if (size < 32 || off > 0x40000 - 32 || off + size > 0x40000) {
        return false;
    }
    bool any = false;
    for (int i = 0; i < 16; i++) {
        key[i] = bank[off + 16 + i];
        any |= key[i] != 0;
    }
    return any;
}

/* Game Vault: OXOS's key first (its flash has no 2BL for the MCPX key to open), then the MCPX + BIOS way, which
 * says why it failed */
static bool cert_from_files_gv(const char *mcpxp, const char *flashp, uint8_t key[16], char *why, size_t wn)
{
    size_t fn = 0;
    uint8_t *flash = flashp[0] ? SDL_LoadFile(flashp, &fn) : NULL;
    const bool ox = flash && oxos_cert_key(flash, fn, key);
    SDL_free(flash);
    if (ox) {
        why[0] = 0;
        return true;
    }
    return cert_from_files(mcpxp, flashp, key, why, wn);
}

static void native_hd_key(const char *hdd, uint8_t key[16])
{
    static const uint8_t legacy[16] = {'0', '0', '0', '0', '0', '0', '0', '0', '0', '1', 0x00, 0x50, 0xF2, 0x00,
                                       0x00, 0x01};
    char p[1100];
    snprintf(p, sizeof(p), "%s/eeprom.bin", hdd);
    size_t n = 0;
    uint8_t *e = SDL_LoadFile(p, &n);
    if (!e || n < 0x46) {
        memcpy(key, legacy, 16);
    } else if (!eeprom_hd_key(e, key)) {
        memcpy(key, e + 0x36, 16);
    }
    SDL_free(e);
}

/* A console's MAC address: its EEPROM image's bytes 0x40-0x45 (in the clear). */
static bool eeprom_mac(const uint8_t *e, size_t n, uint8_t mac[6])
{
    if (!e || n < 0x46) {
        return false;
    }
    memcpy(mac, e + 0x40, 6);
    return true;
}

/* xbased's kernel's MAC address (ex.c): its eeprom.bin's; before its first
 * run, the one it will be made with, planned here as <hdd>/eeprom.mac (12
 * hex digits) if it isn't yet: one at random in Microsoft's 00:50:F2 block,
 * as the kernel picks them. */
static void native_mac(const char *hdd, uint8_t mac[6])
{
    char p[1100];
    snprintf(p, sizeof(p), "%s/eeprom.bin", hdd);
    size_t n = 0;
    uint8_t *e = SDL_LoadFile(p, &n);
    const bool have = eeprom_mac(e, n, mac);
    SDL_free(e);
    if (have) {
        return;
    }
    snprintf(p, sizeof(p), "%s/eeprom.mac", hdd);
    char *s = SDL_LoadFile(p, &n);
    unsigned v[6];
    bool planned = s && n >= 12 && sscanf(s, "%2x%2x%2x%2x%2x%2x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6;
    for (int i = 0; i < 12 && planned; i++) {
        planned = isxdigit((unsigned char)s[i]);
    }
    SDL_free(s);
    if (planned && !(v[0] & 1)) {
        for (int i = 0; i < 6; i++) {
            mac[i] = (uint8_t)v[i];
        }
        return;
    }
    const Uint32 r = SDL_rand_bits();
    const uint8_t m[6] = {0x00, 0x50, 0xF2, (uint8_t)(r >> 16), (uint8_t)(r >> 8), (uint8_t)r};
    memcpy(mac, m, 6);
    char t[16];
    snprintf(t, sizeof(t), "%02X%02X%02X%02X%02X%02X\n", m[0], m[1], m[2], m[3], m[4], m[5]);
    SDL_CreateDirectory(hdd);
    SDL_SaveFile(p, t, strlen(t));
}

/* ------------------------------------------------------------ the disk */

typedef struct Disk {
    SDL_IOStream *io;
    bool qcow;
    int cbits;                  /* qcow2: cluster bits */
    uint64_t *l1;
    uint32_t l1n;
    struct {
        uint64_t off;
        uint64_t *t;
    } l2c[16];
    unsigned l2next;
    uint8_t *cl, *zbuf;         /* a cluster's bytes; a compressed one's */
    uint64_t size;              /* the disk's bytes (qcow2: as the guest sees it) */
    char err[200];
} Disk;

static bool io_at(SDL_IOStream *io, uint64_t off, void *buf, size_t n)
{
    return SDL_SeekIO(io, (Sint64)off, SDL_IO_SEEK_SET) == (Sint64)off && SDL_ReadIO(io, buf, n) == n;
}

static bool disk_open(Disk *d, const char *path)
{
    memset(d, 0, sizeof(*d));
    d->io = SDL_IOFromFile(path, "rb");
    if (!d->io) {
        snprintf(d->err, sizeof(d->err), "xemu's hard disk image can't be opened (is xemu still running?): %s", path);
        return false;
    }
    uint8_t h[104];
    if (!io_at(d->io, 0, h, sizeof(h))) {
        snprintf(d->err, sizeof(d->err), "xemu's hard disk image is too short");
        return false;
    }
    if (memcmp(h, "QFI\xfb", 4)) {
        const Sint64 sz = SDL_GetIOSize(d->io);
        d->size = sz > 0 ? (uint64_t)sz : 0;
        return true;    /* raw */
    }
    d->qcow = true;
    d->size = rd64be(h + 24);
    const uint32_t ver = rd32be(h + 4);
    d->cbits = (int)rd32be(h + 20);
    if (ver < 2 || ver > 3 || rd64be(h + 8) || d->cbits < 9 || d->cbits > 21 || rd32be(h + 32) ||
        (ver == 3 && (rd64be(h + 72) & 0x6))) {
        snprintf(d->err, sizeof(d->err), "xemu's hard disk image is a qcow2 image of a kind xbased can't read "
                 "(a backing file, encryption or an external data file)");
        return false;
    }
    d->l1n = rd32be(h + 36);
    const uint64_t l1off = rd64be(h + 40);
    uint8_t *t = malloc((size_t)d->l1n * 8 + 1);
    d->l1 = malloc((size_t)d->l1n * 8 + 1);
    d->cl = malloc((size_t)1 << d->cbits);
    d->zbuf = malloc((size_t)2 << d->cbits);
    if (!t || !d->l1 || !d->cl || !d->zbuf || !io_at(d->io, l1off, t, (size_t)d->l1n * 8)) {
        free(t);
        snprintf(d->err, sizeof(d->err), "xemu's hard disk image is damaged (its L1 table)");
        return false;
    }
    for (uint32_t i = 0; i < d->l1n; i++) {
        d->l1[i] = rd64be(t + i * 8);
    }
    free(t);
    return true;
}

static void disk_close(Disk *d)
{
    if (d->io) {
        SDL_CloseIO(d->io);
    }
    free(d->l1);
    for (int i = 0; i < 16; i++) {
        free(d->l2c[i].t);
    }
    free(d->cl);
    free(d->zbuf);
}

static const uint64_t *l2_table(Disk *d, uint64_t off)
{
    for (int i = 0; i < 16; i++) {
        if (d->l2c[i].t && d->l2c[i].off == off) {
            return d->l2c[i].t;
        }
    }
    const size_t cs = (size_t)1 << d->cbits;
    unsigned slot = d->l2next++ % 16;
    if (!d->l2c[slot].t) {
        d->l2c[slot].t = malloc(cs);
    }
    uint64_t *t = d->l2c[slot].t;
    if (!t || !io_at(d->io, off, t, cs)) {
        d->l2c[slot].off = 0;
        return NULL;
    }
    for (size_t i = 0; i < cs / 8; i++) {
        t[i] = rd64be((const uint8_t *)&t[i]);
    }
    d->l2c[slot].off = off;
    return t;
}

/* A guest cluster into d->cl. */
static bool qcow_cluster(Disk *d, uint64_t gc)
{
    const size_t cs = (size_t)1 << d->cbits;
    const int l2bits = d->cbits - 3;
    const uint64_t l1i = gc >> l2bits;
    uint64_t e = 0;
    if (l1i < d->l1n && (d->l1[l1i] & 0x00FFFFFFFFFFFE00ull)) {
        const uint64_t *t = l2_table(d, d->l1[l1i] & 0x00FFFFFFFFFFFE00ull);
        if (!t) {
            return false;
        }
        e = t[gc & (((uint64_t)1 << l2bits) - 1)];
    }
    if (e & (1ull << 62)) {
        /* compressed: raw deflate, sectors from the host offset */
        const int x = 62 - (d->cbits - 8);
        const uint64_t host = e & (((uint64_t)1 << x) - 1);
        const uint64_t sectors = ((e >> x) & (((uint64_t)1 << (d->cbits - 8)) - 1)) + 1;
        size_t len = (size_t)(sectors * 512 - (host & 511));
        if (len > (2u << d->cbits)) {
            len = 2u << d->cbits;
        }
        SDL_SeekIO(d->io, (Sint64)host, SDL_IO_SEEK_SET);
        len = SDL_ReadIO(d->io, d->zbuf, len);
        const int n = stbi_zlib_decode_noheader_buffer((char *)d->cl, (int)cs, (const char *)d->zbuf, (int)len);
        if (n < 0) {
            return false;
        }
        memset(d->cl + n, 0, cs - (size_t)n);
        return true;
    }
    const uint64_t off = e & 0x00FFFFFFFFFFFE00ull;
    if (!off || (e & 1)) {
        memset(d->cl, 0, cs);
        return true;
    }
    return io_at(d->io, off, d->cl, cs);
}

static bool disk_read(Disk *d, uint64_t off, void *buf, size_t n)
{
    if (!d->qcow) {
        return io_at(d->io, off, buf, n);
    }
    const size_t cs = (size_t)1 << d->cbits;
    uint8_t *o = buf;
    while (n) {
        const uint64_t gc = off >> d->cbits;
        const size_t in = (size_t)(off & (cs - 1));
        const size_t k = n < cs - in ? n : cs - in;
        if (!qcow_cluster(d, gc)) {
            return false;
        }
        memcpy(o, d->cl + in, k);
        o += k;
        off += k;
        n -= k;
    }
    return true;
}

/* ------------------------------------------------------------ FATX */

typedef struct Fatx {
    Disk *d;
    uint64_t base;
    uint32_t root, csize;
    uint64_t data, nclusters;
    bool wide;
    uint8_t *fat;
} Fatx;

typedef struct FxEntry {
    char name[43];
    uint8_t attr;
    uint32_t first, size, written;
} FxEntry;

/* A FATX volume at base: its sectors 512 bytes (the hard disk's) or 4096 (a
 * memory unit's: 4 a cluster as the console and xemu format one) */
static bool fatx_open(Fatx *f, Disk *d, uint64_t base, uint64_t size, uint32_t sector)
{
    memset(f, 0, sizeof(*f));
    f->d = d;
    f->base = base;
    uint8_t sb[16];
    if (!disk_read(d, base, sb, sizeof(sb)) || memcmp(sb, "FATX", 4)) {
        return false;
    }
    const uint32_t spc = rd32le(sb + 8);
    if (!spc || spc > 1024 || (spc & (spc - 1))) {
        return false;
    }
    f->root = rd32le(sb + 12);
    /* (xbased's own images before #583 said 32: 16 KB in 512-byte sectors) */
    f->csize = sector == 4096 && spc == 32 ? 16384 : spc * sector;
    if (f->csize > (1u << 20)) {
        return false;
    }
    const uint64_t clusters = size / f->csize;
    f->wide = clusters >= 0xFFF0;
    const uint64_t es = f->wide ? 4 : 2;
    const uint64_t fat_size = ((clusters + 1) * es + 0xFFF) & ~0xFFFull;
    f->data = 0x1000 + fat_size;
    f->nclusters = (size - f->data) / f->csize;
    f->fat = malloc((size_t)fat_size);
    return f->fat && disk_read(d, base + 0x1000, f->fat, (size_t)fat_size);
}

static uint32_t fatx_next(const Fatx *f, uint32_t c)
{
    return f->wide ? rd32le(f->fat + (size_t)c * 4) : (uint32_t)(f->fat[c * 2] | f->fat[c * 2 + 1] << 8);
}

static bool fatx_valid(const Fatx *f, uint32_t c)
{
    return c >= 1 && c <= f->nclusters;
}

static uint32_t fatx_follow(const Fatx *f, uint32_t c)
{
    const uint32_t n = fatx_next(f, c);
    return !n || n >= (f->wide ? 0xFFFFFFF0u : 0xFFF0u) ? 0 : n;
}

static bool fatx_cluster(Fatx *f, uint32_t c, uint8_t *buf)
{
    return disk_read(f->d, f->base + f->data + (uint64_t)(c - 1) * f->csize, buf, f->csize);
}

/* A directory's entries (malloc'ed, *n of them). */
static FxEntry *fatx_list(Fatx *f, uint32_t first, int *n)
{
    *n = 0;
    int cap = 64;
    FxEntry *out = malloc(sizeof(FxEntry) * (size_t)cap);
    uint8_t *buf = malloc(f->csize);
    unsigned guard = 0;
    for (uint32_t c = first; out && buf && fatx_valid(f, c) && guard++ < 65536; c = fatx_follow(f, c)) {
        if (!fatx_cluster(f, c, buf)) {
            break;
        }
        for (uint32_t o = 0; o + 64 <= f->csize; o += 64) {
            const uint8_t len = buf[o];
            if (len == 0 || len == 0xFF) {
                goto done;
            }
            if (len == 0xE5 || len > 42) {
                continue;
            }
            if (*n == cap) {
                cap *= 2;
                FxEntry *g = realloc(out, sizeof(FxEntry) * (size_t)cap);
                if (!g) {
                    goto done;
                }
                out = g;
            }
            FxEntry *e = &out[(*n)++];
            memcpy(e->name, buf + o + 2, len);
            e->name[len] = 0;
            e->attr = buf[o + 1];
            e->first = rd32le(buf + o + 0x2C);
            e->size = rd32le(buf + o + 0x30);
            e->written = rd32le(buf + o + 0x38);    /* 0x34 is when it was made */
            if (!e->written) {
                e->written = rd32le(buf + o + 0x34);
            }
        }
    }
done:
    free(buf);
    return out;
}

/* FAT time (low word) and date (high word), years from 2000, as a time_t (UTC). */
static time_t fat_time(uint32_t v)
{
    if (!v || v == 0xFFFFFFFFu) {
        return 0;
    }
    struct tm t = {0};
    const uint32_t tm = v & 0xFFFF, dt = v >> 16;
    t.tm_year = 100 + (int)(dt >> 9);
    t.tm_mon = (int)((dt >> 5) & 0xF) - 1;
    t.tm_mday = (int)(dt & 0x1F);
    t.tm_hour = (int)(tm >> 11);
    t.tm_min = (int)((tm >> 5) & 0x3F);
    t.tm_sec = (int)(tm & 0x1F) * 2;
#ifdef _WIN32
    return _mkgmtime(&t);
#else
    return timegm(&t);
#endif
}

static bool name_ok(const char *s)
{
    if (!*s || !strcmp(s, ".") || !strcmp(s, "..")) {
        return false;
    }
    for (; *s; s++) {
        if ((unsigned char)*s < 0x20 || strchr("<>:\"/\\|?*", *s)) {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------ the run */

typedef struct Run {
    Fatx fx;
    char files[MAX_FILES][300];     /* copied files, relative to Partition1 ("UDATA/4d530004/...") */
    int nfiles;
    uint32_t titles[MAX_TITLES];
    int ntitles;
    bool titles_full, files_full;   /* more than the lists hold: the rest copied, not re-signed */
    bool failed;
    char err[512];
    FILE *log;                      /* <data>/xemu_import.log: each file's outcome */
    bool nosig[MAX_FILES];          /* resign: no signature found in it */
    bool again;                     /* resign: only those (a second key tried) */
} Run;

static void add_title(Run *r, uint32_t id)
{
    for (int i = 0; i < r->ntitles; i++) {
        if (r->titles[i] == id) {
            return;
        }
    }
    if (r->ntitles < MAX_TITLES) {
        r->titles[r->ntitles++] = id;
    } else {
        r->titles_full = true;
    }
}

/* A file's date, or a folder's once its contents are in: a title lists its
 * saves by their folders' (#646) */
static void set_date(const char *path, time_t t)
{
    if (t > 0) {
        const struct timespec ts[2] = {{.tv_sec = t}, {.tv_sec = t}};
        utimensat(AT_FDCWD, path, ts, 0);
    }
}

static time_t date_of(const SDL_PathInfo *pi)
{
    return (time_t)(pi->modify_time / 1000000000);
}

/* A FATX tree (dir's first cluster) into host folder to; rel the path from
 * Partition1 for the list of files. */
static void copy_tree(Run *r, uint32_t first, const char *to, const char *rel, int depth)
{
    if (depth > 8 || r->failed) {
        return;
    }
    SDL_CreateDirectory(to);
    int n = 0;
    FxEntry *e = fatx_list(&r->fx, first, &n);
    uint8_t *buf = malloc(r->fx.csize);
    for (int i = 0; e && buf && i < n && !r->failed; i++) {
        if (!name_ok(e[i].name)) {
            continue;
        }
        char name[3 * sizeof(e->name)], p[1300], rp[300];
        nc_name_to_host(e[i].name, name, sizeof(name));
        snprintf(p, sizeof(p), "%s/%s", to, name);
        snprintf(rp, sizeof(rp), "%s/%s", rel, name);
        if (e[i].attr & 0x10) {
            copy_tree(r, e[i].first, p, rp, depth + 1);
            set_date(p, fat_time(e[i].written));
            continue;
        }
        SDL_IOStream *out = SDL_IOFromFile(p, "wb");
        if (!out) {
            r->failed = true;
            snprintf(r->err, sizeof(r->err), "%s can't be written", p);
            break;
        }
        uint32_t left = e[i].size;
        unsigned guard = 0;
        for (uint32_t c = e[i].first; left && fatx_valid(&r->fx, c) && guard++ < 1u << 20; c = fatx_follow(&r->fx, c)) {
            if (!fatx_cluster(&r->fx, c, buf)) {
                r->failed = true;
                snprintf(r->err, sizeof(r->err), "xemu's hard disk image can't be read (%s)", rp);
                break;
            }
            const uint32_t k = left < r->fx.csize ? left : r->fx.csize;
            SDL_WriteIO(out, buf, k);
            left -= k;
        }
        SDL_CloseIO(out);
        set_date(p, fat_time(e[i].written));
        if (r->nfiles < MAX_FILES) {
            snprintf(r->files[r->nfiles++], sizeof(r->files[0]), "%s", rp);
        } else {
            r->files_full = true;
        }
    }
    free(buf);
    free(e);
}

/* ------------------------------------------------------------ re-signing */

typedef struct Keys {
    uint8_t cert[16], src_hd[16], dst_hd[16];
    uint8_t src_mac[6], dst_mac[6];  /* the consoles' MAC addresses (save_mac.c) */
    bool have_mac;
    bool have_cert;
    bool retail;                    /* have_cert: the retail one (nc_cert_hmac), the BIOS's not read */
    char why[400];                  /* the BIOS's key not read: why (cert_from_files) */
    /* per title: its auth key (HMAC(cert, title's signature key)[0:16]) */
    uint32_t ids[MAX_TITLES];
    uint8_t auth[MAX_TITLES][16];
    bool have[MAX_TITLES];
    /* ... from another game's alternate title, for those none has as its own */
    uint8_t alt[MAX_TITLES][16];
    bool alt_have[MAX_TITLES];
    int n;
} Keys;

static const uint8_t k_zero[16];

/* xbased for Game Vault (xi_gv_prepare): this console signs as a retail one, its title keys the certificate key's
 * (the kernel's nc_kernel_set_cert_key) and its EEPROM xemu's, so its keys are xemu's console's. g_xb_mode: -1 as
 * the hard disk folder says (its gv-keys.txt), 0 / 1 the zero keys / the retail ones (a migration's source). */
static int g_xb_mode = -1;
static bool gv_keys_on(const char *hdd);
static char g_toml[1100], g_hdd[1100];

/* the title key xbased's saves of title ti are signed with */
static const uint8_t *xb_auth(const struct Keys *k, int ti);

static void hmac(const uint8_t *key, size_t kl, const uint8_t *d, size_t n, uint8_t out[20])
{
    nc_hmac_sha1(key, kl, d, n, NULL, 0, out);
}

/* The BIOS's key not read (none given, or one such as Cerbios or EvoX M8
 * where it isn't found, #800): the retail one xbased's kernel has, the same
 * on every Xbox. */
static void cert_or_retail(Keys *k)
{
    k->retail = !k->have_cert;
    k->have_cert = true;
}

/* HMAC under the console's certificate key: the BIOS's, or the retail one */
static void cert_mac(const Keys *k, const uint8_t key[16], uint8_t mac[20])
{
    if (k->retail) {
        nc_cert_hmac(key, 16, mac);
    } else {
        hmac(k->cert, 16, key, 16, mac);
    }
}

/* The library's games' keys for the titles imported: the games whose own
 * title is one first, then the others' alternate titles. */
static void title_keys(Run *r, Keys *k)
{
    k->n = r->ntitles;
    memcpy(k->ids, r->titles, sizeof(uint32_t) * (size_t)r->ntitles);
    if (g_extra_game[0]) {
        /* xbased for Game Vault: the disc being started, which needn't be in xbased's library */
        XdGame g;
        if (xd_read_game(g_extra_game, &g) && g.has_keys) {
            for (int i = 0; i < k->n; i++) {
                uint8_t mac[20];
                if (!k->have[i] && g.title_id == k->ids[i]) {
                    hmac(k->cert, 16, g.sig_key, 16, mac);
                    memcpy(k->auth[i], mac, 16);
                    k->have[i] = true;
                }
            }
        }
        xd_free_game(&g);
        /* every XBE's on the disc (a 2-in-1 disc's games, beside its menu) */
        for (int i = 0; i < k->n; i++) {
            for (int j = 0; j < g_disc_n && !k->have[i]; j++) {
                if (g_disc_ids[j] == k->ids[i]) {
                    uint8_t mac[20];
                    hmac(k->cert, 16, g_disc_keys[j], 16, mac);
                    memcpy(k->auth[i], mac, 16);
                    k->have[i] = true;
                }
            }
        }
    }
    bool *alt_have = k->alt_have;
    uint8_t(*alt)[16] = k->alt;
    memset(k->alt_have, 0, sizeof(k->alt_have));
    for (int pass = 0; pass < 2; pass++) {
        const int games = lib_count();
        for (int gi = 0; gi < games; gi++) {
            LibGame *lg = lib_get(gi);
            if (!lg) {
                continue;
            }
            int own = -1;
            for (int i = 0; i < k->n; i++) {
                own = k->ids[i] == lg->g.title_id ? i : own;
            }
            if ((pass == 0) != (own >= 0) || (own >= 0 && k->have[own])) {
                continue;
            }
            bool missing = false;
            for (int i = 0; i < k->n; i++) {
                missing |= !k->have[i];
            }
            if (!missing) {
                goto merge;
            }
            XdGame g;
            if (!xd_read_game(lg->g.path, &g) || !g.has_keys) {
                xd_free_game(&g);
                continue;
            }
            xd_free_game(&g);
            for (int i = 0; i < k->n; i++) {
                uint8_t mac[20];
                if (!k->have[i] && g.title_id == k->ids[i]) {
                    cert_mac(k, g.sig_key, mac);
                    memcpy(k->auth[i], mac, 16);
                    k->have[i] = true;
                }
                for (int a = 0; a < 16; a++) {
                    if (g.alt_ids[a] && g.alt_ids[a] == k->ids[i] && !alt_have[i]) {
                        cert_mac(k, g.alt_keys[a], mac);
                        memcpy(alt[i], mac, 16);
                        alt_have[i] = true;
                    }
                }
            }
        }
    }
merge:
    for (int i = 0; i < k->n; i++) {
        if (!k->have[i] && alt_have[i]) {
            memcpy(k->auth[i], alt[i], 16);
            k->have[i] = true;
        }
    }
}

enum { ROAM, NOROAM };

typedef struct Hit {
    int file;               /* this file's index in the run's list */
    uint32_t a, b;          /* the data it covers */
    int kind;
    int holder;             /* -1: the signature is in this file; else in that file of the list */
    uint32_t off;
    int title;              /* its title's index in the keys */
    bool zeroed;            /* [a, b) holds the signature's place, zeros while it's signed */
    bool with_len;          /* the file's length (4 bytes) signed after [a, b) (find_erf_sigs) */
} Hit;

static uint8_t *load(const char *p, size_t *n)
{
    return SDL_LoadFile(p, n);
}

static uint32_t unpadded(const uint8_t *d, uint32_t n, uint8_t pad)
{
    while (n > 0 && d[n - 1] == pad) {
        n--;
    }
    return n;
}

static int find_bytes(const uint8_t *hay, size_t n, const uint8_t s[20])
{
    for (size_t i = 0; i + 20 <= n; i++) {
        if (!memcmp(hay + i, s, 20)) {
            return (int)i;
        }
    }
    return -1;
}

static bool is_meta(const char *name)
{
    static const char *const k[] = {"titlemeta.xbx", "titleimage.xbx", "savemeta.xbx", "saveimage.xbx"};
    for (int i = 0; i < 4; i++) {
        if (!SDL_strcasecmp(name, k[i])) {
            return true;
        }
    }
    return false;
}

static const char *base_name(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static bool same_dir(const char *a, const char *b)
{
    const size_t la = (size_t)(base_name(a) - a), lb = (size_t)(base_name(b) - b);
    return la == lb && !memcmp(a, b, la);
}

/* Where file fi's signature is, under auth and the source HD key. */
static bool find_sig(Run *r, const char *root, int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16],
                     const uint8_t hd[16], Hit *hit)
{
    uint32_t ms[3] = {n, unpadded(d, n, 0), unpadded(d, n, 0x20)};
    for (int mi = 0; mi < 3; mi++) {
        const uint32_t m = ms[mi];
        if (m <= 20 || (mi >= 1 && m == ms[0]) || (mi == 2 && m == ms[1])) {
            continue;
        }
        const int64_t ends[4] = {(int64_t)m - 24, (int64_t)m - 20, (int64_t)m - 4, m};
        static const uint32_t starts[4] = {0, 4, 20, 24};
        for (int ai = 0; ai < 4; ai++) {
            const uint32_t a = starts[ai];
            for (int bi = 0; bi < 4; bi++) {
                const int64_t b = ends[bi];
                if (b <= (int64_t)a) {
                    continue;
                }
                uint8_t sig[2][20];
                hmac(auth, 16, d + a, (size_t)(b - a), sig[ROAM]);
                hmac(hd, 16, sig[ROAM], 20, sig[NOROAM]);
                const int64_t ps[4] = {0, 4, (int64_t)m - 24, (int64_t)m - 20};
                for (int pi = 0; pi < 4; pi++) {
                    const int64_t p = ps[pi];
                    if (p < 0 || p + 20 > m || (p + 20 > a && p < b)) {
                        continue;
                    }
                    for (int kind = 0; kind < 2; kind++) {
                        if (!memcmp(d + p, sig[kind], 20)) {
                            *hit = (Hit){fi, a, (uint32_t)b, kind, -1, (uint32_t)p};
                            return true;
                        }
                    }
                }
                if (a == 0 && b == n) {
                    /* in a small file beside it (a .sig file) */
                    for (int s = 0; s < r->nfiles; s++) {
                        if (s == fi || !same_dir(r->files[s], r->files[fi])) {
                            continue;
                        }
                        char sp[1400];
                        snprintf(sp, sizeof(sp), "%s/%s", root, r->files[s]);
                        size_t sn = 0;
                        uint8_t *sd = load(sp, &sn);
                        if (sd && sn >= 20 && sn <= 4096) {
                            for (int kind = 0; kind < 2; kind++) {
                                const int q = find_bytes(sd, sn, sig[kind]);
                                if (q >= 0) {
                                    *hit = (Hit){fi, a, (uint32_t)b, kind, s, (uint32_t)q};
                                    SDL_free(sd);
                                    return true;
                                }
                            }
                        }
                        SDL_free(sd);
                    }
                }
            }
        }
    }
    return false;
}

/* The wider look, when find_sig's places miss (#46: some games' saves came
 * back damaged): a signature at any 4-byte step of the first or the last
 * 512 bytes, over what follows it to the end, or what comes before it from
 * the start (each end as the file has it, or before its padding). A file up
 * to 1 MiB: some 500 signatures over it at most. In the first 64 bytes of a
 * file up to 64 KiB, at any byte (007 Nightfire's at 9 over [29, end),
 * #806). */
static bool find_sig_wide(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16],
                          Hit *hit)
{
    if (n > (1u << 20)) {
        return false;
    }
    const uint32_t ends[3] = {n, unpadded(d, n, 0), unpadded(d, n, 0x20)};
    for (int ei = 0; ei < 3; ei++) {
        const uint32_t m = ends[ei];
        if (m <= 40 || (ei >= 1 && m == ends[0]) || (ei == 2 && m == ends[1])) {
            continue;
        }
        for (int side = 0; side < 2; side++) {
            for (uint32_t k = 0; k <= 512; k += 4) {
                /* side 0: the signature at p = k (+ 1 to 3), over [p + 20, m);
                 * side 1: at p = m - 20 - k (4-aligned from the end), over [0, p) */
                const uint32_t steps = side == 0 && k < 64 && n <= (1u << 16) ? 4 : 1;
                for (uint32_t step = 0; step < steps; step++) {
                    const int64_t p = side == 0 ? (int64_t)(k + step) : (int64_t)m - 20 - (int64_t)k;
                    if (p < 0 || p + 20 > m) {
                        break;
                    }
                    const uint32_t a = side == 0 ? (uint32_t)p + 20 : 0, b = side == 0 ? m : (uint32_t)p;
                    if (b <= a + 4) {
                        continue;
                    }
                    uint8_t sig[2][20];
                    hmac(auth, 16, d + a, b - a, sig[ROAM]);
                    hmac(hd, 16, sig[ROAM], 20, sig[NOROAM]);
                    for (int kind = 0; kind < 2; kind++) {
                        if (!memcmp(d + p, sig[kind], 20)) {
                            *hit = (Hit){fi, a, b, kind, -1, (uint32_t)p};
                            return true;
                        }
                    }
                }
            }
        }
    }
    return false;
}

/* len bytes written over the file's at off, its date kept. */
static void write_bytes(const char *p, uint32_t off, const uint8_t *b, size_t len)
{
    SDL_PathInfo pi;
    const bool dated = SDL_GetPathInfo(p, &pi);
    SDL_IOStream *io = SDL_IOFromFile(p, "r+b");
    if (io) {
        SDL_SeekIO(io, off, SDL_IO_SEEK_SET);
        SDL_WriteIO(io, b, len);
        SDL_CloseIO(io);
    }
    if (dated) {
        set_date(p, date_of(&pi));
    }
}

static void write_at(const char *p, uint32_t off, const uint8_t sig[20])
{
    write_bytes(p, off, sig, 20);
}

/* A download's signature (its ContentMeta.xbx's first 20 bytes): its header
 * [0x14, header size) under HMAC(HD key, title id). The title is its TDATA
 * folder's, which a game and the console's dashboard check it with; the one
 * its header names (0x24) can be another. False: no header there. */
static bool content_sig(const uint8_t hd[16], uint32_t title, const uint8_t *d, size_t n, uint8_t sig[20])
{
    const uint32_t size = n >= 0x28 ? rd32le(d + 0x18) : 0;
    if (size <= 0x14 || size > n) {
        return false;
    }
    const uint8_t id[4] = {(uint8_t)title, (uint8_t)(title >> 8), (uint8_t)(title >> 16), (uint8_t)(title >> 24)};
    uint8_t ck[20];
    hmac(hd, 16, id, 4, ck);
    hmac(ck, 20, d + 0x14, size - 0x14, sig);
    return true;
}

static bool resign_content(const char *p, const uint8_t *d, size_t n, uint32_t title, const Keys *k, bool to_xemu)
{
    uint8_t sig[20];
    if (!content_sig(to_xemu ? k->dst_hd : k->src_hd, title, d, n, sig) || memcmp(d, sig, 20)) {
        return false;
    }
    content_sig(to_xemu ? k->src_hd : k->dst_hd, title, d, n, sig);
    write_at(p, 0, sig);
    return true;
}

/* Signatures over a file's header, at its end: [0, p) at p for p up to 64,
 * either kind (Conker: Live & Reloaded signs its first 12 bytes at 12, then
 * the whole file, the first signature in it, at the end). Into hits. */
static int find_header_sigs(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16],
                            const Hit *primary, Hit *hits)
{
    int k = 0;
    for (uint32_t p = 4; p <= 64 && p + 20 <= n; p += 4) {
        if (primary && p + 20 > primary->off && p < primary->off + 20 && primary->holder < 0) {
            continue;   /* the primary's own place */
        }
        uint8_t sig[2][20];
        hmac(auth, 16, d, p, sig[ROAM]);
        hmac(hd, 16, sig[ROAM], 20, sig[NOROAM]);
        for (int kind = 0; kind < 2; kind++) {
            if (!memcmp(d + p, sig[kind], 20)) {
                hits[k++] = (Hit){fi, 0, p, kind, -1, p};
                break;
            }
        }
        if (k == 2) {
            break;
        }
    }
    return k;
}

/* Signatures in a signed header over the blocks after it (EA's games:
 * "20CM", the header [0, 56) signed at 56, and in it at 0x10 the signature
 * of the 192-byte block after it, at 0x24 that of the data after that, the
 * two sizes at 8 and 12; the header's own the only one found before, the
 * other two left xemu's: Def Jam: Fight for NY, SSX On Tour, the Need for
 * Speed games damaged, #646). A slot in the header before its signature at
 * hdr, over [s, s + v) or [s, end), s the header's end or that past one
 * block, v a size the header holds. Into hits (up to max); how many. */
#define BLOCK_SIZES 14
static int find_block_sigs(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16],
                           uint32_t hdr, Hit *hits, int max)
{
    const uint32_t s0 = hdr + 20;
    if (hdr < 24 || s0 >= n) {
        return 0;
    }
    uint32_t v[BLOCK_SIZES];
    int nv = 0;
    for (uint32_t o = 0; o + 4 <= hdr && nv < BLOCK_SIZES; o += 4) {
        const uint32_t x = rd32le(d + o);
        if (x >= 4 && x <= n - s0) {
            v[nv++] = x;
        }
    }
    uint32_t span[1 + BLOCK_SIZES * (BLOCK_SIZES + 2)][2];
    int ns = 0;
    span[ns][0] = s0;
    span[ns++][1] = n;
    for (int i = 0; i < nv; i++) {
        const uint32_t s1 = s0 + v[i];
        span[ns][0] = s0;
        span[ns++][1] = s1;
        if (s1 < n) {
            span[ns][0] = s1;
            span[ns++][1] = n;
            for (int j = 0; j < nv; j++) {
                if (v[j] <= n - s1) {
                    span[ns][0] = s1;
                    span[ns++][1] = s1 + v[j];
                }
            }
        }
    }
    int k = 0;
    uint32_t taken = 0;                         /* the header's slots found (a bit each 4 bytes) */
    uint64_t hashed = 0;                        /* (a big file isn't hashed hundreds of times) */
    for (int i = 0; i < ns && k < max && hashed < (256u << 20); i++) {
        bool dup = false;
        for (int j = 0; j < i; j++) {
            dup |= span[j][0] == span[i][0] && span[j][1] == span[i][1];
        }
        if (dup) {
            continue;
        }
        hashed += span[i][1] - span[i][0];
        uint8_t sig[2][20];
        hmac(auth, 16, d + span[i][0], span[i][1] - span[i][0], sig[ROAM]);
        hmac(hd, 16, sig[ROAM], 20, sig[NOROAM]);
        for (uint32_t q = 0; q + 20 <= hdr && q / 4 < 32 && k < max; q += 4) {
            if (taken & (1u << (q / 4))) {
                continue;
            }
            for (int kind = 0; kind < 2; kind++) {
                if (!memcmp(d + q, sig[kind], 20)) {
                    hits[k++] = (Hit){fi, span[i][0], span[i][1], kind, -1, q};
                    taken |= 1u << (q / 4);
                    break;
                }
            }
        }
    }
    return k;
}

/* A signature over the whole file (or before its padding) with its own
 * place in it zeros while signed: Neversoft's Tony Hawk games, the place
 * the file's first 20 bytes (THUG, THUG 2, American Wasteland: "no
 * signature found", the saves left xemu's, #646); Buffy the Vampire Slayer
 * after a 16-byte header (its .ses saves, the same, #320). The place at
 * each 4 bytes of the first 52, or at the end. */
static bool find_sig_zeroed(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16], Hit *hit)
{
    uint8_t *z = malloc(n);
    if (!z) {
        return false;
    }
    memcpy(z, d, n);
    const uint32_t ms[3] = {n, unpadded(d, n, 0), unpadded(d, n, 0x20)};
    bool found = false;
    for (int mi = 0; mi < 3 && !found; mi++) {
        const uint32_t m = ms[mi];
        if (m <= 40 || (mi >= 1 && m == ms[0]) || (mi == 2 && m == ms[1])) {
            continue;
        }
        const uint32_t ps[11] = {0, 4, 8, 12, 16, 20, 24, 28, 32, m - 24, m - 20};
        for (int pi = 0; pi < 11 && !found; pi++) {
            const uint32_t p = ps[pi];
            if (p + 20 > m) {
                continue;       /* (a short file's end) */
            }
            uint8_t sig[2][20];
            memset(z + p, 0, 20);
            hmac(auth, 16, z, m, sig[ROAM]);
            hmac(hd, 16, sig[ROAM], 20, sig[NOROAM]);
            memcpy(z + p, d + p, 20);
            for (int kind = 0; kind < 2 && !found; kind++) {
                if (!memcmp(d + p, sig[kind], 20)) {
                    *hit = (Hit){fi, 0, m, kind, -1, p};
                    hit->zeroed = true;
                    found = true;
                }
            }
        }
    }
    free(z);
    return found;
}

/* A save in blocks, from at on: each len bytes of data and then the
 * signature over them, the last block shorter. Each whose signature is there
 * is one hit, none when the first one's isn't. Into *hits (grown); how many. */
static int find_blocks_at(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16],
                          uint32_t at, uint32_t len, Hit **hits, int nh, int *cap)
{
    uint8_t sig[2][20];
    if (at >= n || len < 4 || len > n - at || n - at - len < 20) {
        return 0;
    }
    hmac(auth, 16, d + at, len, sig[ROAM]);
    hmac(hd, 16, sig[ROAM], 20, sig[NOROAM]);
    if (memcmp(d + at + len, sig[ROAM], 20) && memcmp(d + at + len, sig[NOROAM], 20)) {
        return 0;
    }
    const uint32_t bs = len + 20;
    const int blocks = (int)((n - at + bs - 1) / bs);
    Hit *t = realloc(*hits, (size_t)(*cap + blocks) * sizeof(Hit));     /* (the room there was is the other files') */
    if (!t) {
        return 0;
    }
    *hits = t;
    *cap += blocks;
    int k = 0;
    for (uint32_t a = at; a < n; a += bs) {
        const uint32_t e = n - a > bs ? a + bs : n;
        if (e - a <= 20) {
            break;
        }
        hmac(auth, 16, d + a, e - 20 - a, sig[ROAM]);
        hmac(hd, 16, sig[ROAM], 20, sig[NOROAM]);
        for (int kind = 0; kind < 2; kind++) {
            if (!memcmp(d + e - 20, sig[kind], 20)) {
                (*hits)[nh + k++] = (Hit){fi, a, e - 20, kind, -1, e - 20};
                break;
            }
        }
    }
    return k;
}

/* Blocks of a power of two with their signatures from the file's start
 * (Scarface: 8 KiB, its profile "damaged" after the import, #646) */
static int find_block_chain(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16],
                            Hit **hits, int nh, int *cap)
{
    for (uint32_t bs = 256; bs <= (1u << 16) && bs < n; bs <<= 1) {
        const int k = find_blocks_at(fi, d, n, auth, hd, 0, bs - 20, hits, nh, cap);
        if (k) {
            return k;
        }
    }
    return 0;
}

/* Blocks after a header signed at hdr, of a size it holds (Serious Sam II:
 * 12 bytes, 8192 one of its words, their signature, then blocks of 8192 with
 * theirs after each: the header's alone was replaced, the save "damaged",
 * #646) */
static int find_header_chain(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16],
                             uint32_t hdr, Hit **hits, int nh, int *cap)
{
    for (uint32_t o = 0; o + 4 <= hdr; o += 4) {
        const uint32_t v = rd32le(d + o);
        const int k = v >= 64 ? find_blocks_at(fi, d, n, auth, hd, hdr + 20, v, hits, nh, cap) : 0;
        if (k) {
            return k;
        }
    }
    return 0;
}

/* The last look, when no place above holds one (NASCAR Thunder 2004's saves,
 * Spy vs Spy's and Gotcha!'s among those left the other console's, #646): a
 * signature anywhere in the file over data that starts in its first 64 bytes
 * and ends at any 4-byte step, or in a file over 64 KiB at a 512-byte one, a
 * length its first bytes hold, or near its end. The data is hashed once from
 * each start, the signature worked out at every end from there and looked
 * for among the file's bytes. *left: bytes an import may still hash so. Into
 * hits (up to max); how many. */
#define DEEP_FILE  (1u << 20)
#define DEEP_BYTES (2ull << 30)
static int find_sig_deep(int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16], const uint8_t hd[16], Hit *hits,
                         int max, uint64_t *left)
{
    if (n < 44 || n > DEEP_FILE) {
        return 0;
    }
    /* where each 4 bytes are: chains by their hash */
    enum { HB = 16 };
    int32_t *head = malloc(sizeof(int32_t) << HB), *next = malloc(sizeof(int32_t) * n);
    if (!head || !next) {
        free(head);
        free(next);
        return 0;
    }
    memset(head, 0xFF, sizeof(int32_t) << HB);
    for (uint32_t i = 0; i + 20 <= n; i++) {
        const uint32_t h = rd32le(d + i) * 2654435761u >> (32 - HB);
        next[i] = head[h];
        head[h] = (int32_t)i;
    }
    NcSha1 in, out, hin, hout;          /* the two keys' first blocks */
    uint8_t pad[4][64];
    for (int i = 0; i < 64; i++) {
        const uint8_t a = i < 16 ? auth[i] : 0, h = i < 16 ? hd[i] : 0;
        pad[0][i] = a ^ 0x36, pad[1][i] = a ^ 0x5C, pad[2][i] = h ^ 0x36, pad[3][i] = h ^ 0x5C;
    }
    NcSha1 *const ks[4] = {&in, &out, &hin, &hout};
    for (int i = 0; i < 4; i++) {
        nc_sha1_init(ks[i]);
        nc_sha1_update(ks[i], pad[i], 64);
    }
    const bool small = n <= (1u << 16);
    int k = 0;
    for (uint32_t a = 0; a < 64 && k < max; a += n <= (1u << 14) ? 1 : 4) {
        NcSha1 run = in;
        uint32_t at = a;
        for (uint32_t e = a + 4; e <= n && k < max; e++) {
            bool cut = n - e <= 64 || (small ? !(e & 3) || !((n - e) & 3) : !(e & 511) || !((e - a) & 511));
            for (uint32_t o = 0; !cut && !small && o < 64; o += 4) {
                const uint32_t v = rd32le(d + o);
                cut = e == v || e - a == v || (e > o + 4 && e - o - 4 == v);
            }
            if (!cut) {
                continue;
            }
            const uint64_t cost = (e - at) + 320;
            if (*left < cost) {
                a = 64;
                break;
            }
            *left -= cost;
            nc_sha1_update(&run, d + at, e - at);
            at = e;
            uint8_t sig[2][20];
            NcSha1 t = run, u = out;
            nc_sha1_final(&t, sig[ROAM]);
            nc_sha1_update(&u, sig[ROAM], 20);
            nc_sha1_final(&u, sig[ROAM]);
            t = hin, u = hout;
            nc_sha1_update(&t, sig[ROAM], 20);
            nc_sha1_final(&t, sig[NOROAM]);
            nc_sha1_update(&u, sig[NOROAM], 20);
            nc_sha1_final(&u, sig[NOROAM]);
            for (int kind = 0; kind < 2 && k < max; kind++) {
                for (int32_t i = head[rd32le(sig[kind]) * 2654435761u >> (32 - HB)]; i >= 0; i = next[i]) {
                    bool taken = (uint32_t)i + 20 > a && (uint32_t)i < e;
                    if (memcmp(d + i, sig[kind], 20) || taken) {
                        continue;
                    }
                    for (int j = 0; j < k; j++) {
                        taken |= hits[j].off == (uint32_t)i;
                    }
                    if (!taken) {
                        hits[k++] = (Hit){fi, a, e, kind, -1, (uint32_t)i};
                    }
                    break;
                }
            }
        }
    }
    free(head);
    free(next);
    return k;
}

/* Hit h's data signed under key (its roaming signature): [a, b) of d, and
 * for a BioWare header the file's length n after it. */
static void sign_hit(const uint8_t key[16], const uint8_t *d, uint32_t n, const Hit *h, uint8_t out[20])
{
    const uint8_t len[4] = {(uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16), (uint8_t)(n >> 24)};
    nc_hmac_sha1(key, 16, d + h->a, h->b - h->a, h->with_len ? len : NULL, h->with_len ? 4 : 0, out);
}

/* BioWare's saves (Star Wars: Knights of the Old Republic and its sequel,
 * #132): an ERF archive ("MOD V1.0") signed in three parts, each signature
 * in a file of its own beside it: its 160-byte header with the file's
 * length after it (SAVE_HEADER.sig), the key and resource lists after the
 * header (SAVE_HEADERVAR.sig), the data after those (SAVE_DATA.sig);
 * REBOOT.sav the same with REBOOT_*.sig. None covers the whole file, so
 * none was found: SAVEGAME.sav kept the other console's three and the game
 * took every save for damaged. (The header without the length is looked
 * for too, one of them taken.) Into hits (up to 3); how many. */
static int find_erf_sigs(Run *r, const char *root, int fi, const uint8_t *d, uint32_t n, const uint8_t auth[16],
                         const uint8_t hd[16], Hit *hits)
{
    static const char *const types[4] = {"MOD ", "ERF ", "SAV ", "HAK "};
    bool erf = false;
    for (int i = 0; i < 4 && n >= 0xA0; i++) {
        erf |= !memcmp(d, types[i], 4) && !memcmp(d + 4, "V1.0", 4);
    }
    if (!erf) {
        return 0;
    }
    const uint32_t count = rd32le(d + 0x10), res = rd32le(d + 0x1C);
    if (res < 0xA0 || res > n || count > (n - res) / 8) {
        return 0;
    }
    const uint32_t data = res + count * 8;
    const Hit want[4] = {{fi, 0, 0xA0, .with_len = true}, {fi, 0, 0xA0}, {fi, 0xA0, data}, {fi, data, n}};
    uint8_t sig[4][2][20];
    for (int w = 0; w < 4; w++) {
        sign_hit(auth, d, n, &want[w], sig[w][ROAM]);
        hmac(hd, 16, sig[w][ROAM], 20, sig[w][NOROAM]);
    }
    int k = 0;
    bool got[4] = {false, false, false, false};
    for (int s = 0; s < r->nfiles && k < 3; s++) {
        if (s == fi || !same_dir(r->files[s], r->files[fi])) {
            continue;
        }
        char sp[1400];
        snprintf(sp, sizeof(sp), "%s/%s", root, r->files[s]);
        size_t sn = 0;
        uint8_t *sd = load(sp, &sn);
        for (int w = 0; sd && sn >= 20 && sn <= 4096 && w < 4; w++) {
            for (int kind = 0; kind < 2 && !got[w] && !(w < 2 && got[1 - w]); kind++) {
                const int q = find_bytes(sd, sn, sig[w][kind]);
                if (q >= 0) {
                    hits[k] = want[w];
                    hits[k].kind = kind;
                    hits[k].holder = s;
                    hits[k++].off = (uint32_t)q;
                    got[w] = true;
                }
            }
        }
        SDL_free(sd);
    }
    return k;
}

static int cmp_span(const void *x, const void *y)
{
    const Hit *a = x, *b = y;
    const uint32_t sa = a->b - a->a, sb = b->b - b->a;
    return sa < sb ? -1 : sa > sb;
}

#define LOG(...) (r->log ? (void)fprintf(r->log, __VA_ARGS__) : (void)0)

/* A save its title encrypts under the console's MAC address (save_mac.c)
 * encrypted for the console it goes to (#23), d as the file is now; its
 * signature is made after, over what it holds then. */
static void recrypt(Run *r, const char *p, const char *rel, uint32_t tid, uint8_t *d, size_t n, const Keys *k,
                    bool to_xemu)
{
    const uint8_t *from = to_xemu ? k->dst_mac : k->src_mac, *to = to_xemu ? k->src_mac : k->dst_mac;
    if (!memcmp(from, to, 6)) {
        return;
    }
    if (nc_save_mac_recrypt(tid, base_name(rel), d, n, from, to)) {
        write_bytes(p, 0, d, n);
        LOG("%s: encrypted anew for the MAC address of the console it goes to\n", rel);
    } else {
        LOG("%s: not encrypted under the MAC address of the console it comes from: left as it was\n", rel);
    }
}

/* The files' signatures made xbased's (to_xemu: xbased's made xemu's
 * console's, for a memory unit's image taken out). */
static void resign(Run *r, const char *root, Keys *k, XiReport *rep, bool to_xemu)
{
    int cap = r->nfiles * 6 + 1;
    Hit *hits = calloc((size_t)cap, sizeof(Hit));
    int nh = 0;
    uint64_t deep = DEEP_BYTES;
    bool nokey[MAX_TITLES] = {0};
    for (int fi = 0; hits && fi < r->nfiles; fi++) {
        if (r->again && !r->nosig[fi]) {
            continue;
        }
        r->nosig[fi] = false;
        const char *rel = r->files[fi];
        /* AREA/<title id>/... */
        const char *s1 = strchr(rel, '/');
        const char *s2 = s1 ? strchr(s1 + 1, '/') : NULL;
        if (!s2 || s2 - s1 != 9 || is_meta(base_name(rel))) {
            continue;
        }
        char idt[9];
        memcpy(idt, s1 + 1, 8);
        idt[8] = 0;
        char *endp;
        const uint32_t tid = (uint32_t)strtoul(idt, &endp, 16);
        if (*endp) {
            continue;
        }
        char p[1400];
        snprintf(p, sizeof(p), "%s/%s", root, rel);
        size_t n = 0;
        uint8_t *d = load(p, &n);
        if (!d || n <= 20 || n > MAX_FILE) {
            SDL_free(d);
            continue;
        }
        if (!SDL_strcasecmp(base_name(rel), "ContentMeta.xbx")) {
            if (resign_content(p, d, n, tid, k, to_xemu)) {
                rep->resigned++;
                LOG("%s: content signature replaced\n", rel);
            } else {
                rep->unsigned_files++;
                LOG("%s: content signature not found\n", rel);
            }
            SDL_free(d);
            continue;
        }
        int ti = -1;
        for (int i = 0; i < k->n; i++) {
            ti = k->ids[i] == tid ? i : ti;
        }
        if (ti < 0 || !k->have[ti]) {
            if (ti >= 0) {
                nokey[ti] = true;
            }
            LOG("%s: its game isn't in the library\n", rel);
            SDL_free(d);
            continue;
        }
        Hit h;
        const uint8_t *auth = to_xemu ? xb_auth(k, ti) : k->auth[ti], *hd = to_xemu ? k->dst_hd : k->src_hd;
        bool found = find_sig(r, root, fi, d, (uint32_t)n, auth, hd, &h);
        const int heads = nh;
        const int nhead = find_header_sigs(fi, d, (uint32_t)n, auth, hd, found ? &h : NULL, hits + nh);
        for (int i = 0; i < nhead; i++) {
            hits[nh + i].title = ti;
        }
        h.title = ti;
        for (int i = 0; i < nhead; i++) {
            LOG("%s: %s signature of its header [0, %u) at %u\n", rel, hits[nh + i].kind == NOROAM ? "console" : "roaming",
                hits[nh + i].b, hits[nh + i].off);
        }
        nh += nhead;
        for (int i = nh - nhead, end = nh, left = 3; i < end; i++) {   /* (6 a file at most, with the two and one) */
            const int nb = find_block_sigs(fi, d, (uint32_t)n, auth, hd, hits[i].off, hits + nh, left);
            left -= nb;
            for (int j = 0; j < nb; j++) {
                hits[nh + j].title = ti;
                LOG("%s: %s signature of [%u, %u) at %u, in its header\n", rel,
                    hits[nh + j].kind == NOROAM ? "console" : "roaming", hits[nh + j].a, hits[nh + j].b, hits[nh + j].off);
            }
            nh += nb;
        }
        int nerf = found || nhead ? 0 : find_erf_sigs(r, root, fi, d, (uint32_t)n, auth, hd, hits + nh);
        for (int i = 0; i < nerf; i++) {
            hits[nh + i].title = ti;
            LOG("%s: %s signature of [%u, %u)%s at %s+%u\n", rel, hits[nh + i].kind == NOROAM ? "console" : "roaming",
                hits[nh + i].a, hits[nh + i].b, hits[nh + i].with_len ? " and its length" : "",
                r->files[hits[nh + i].holder], hits[nh + i].off);
        }
        nh += nerf;
        const int nblk = found || nhead || nerf ? 0 : find_block_chain(fi, d, (uint32_t)n, auth, hd, &hits, nh, &cap);
        for (int i = 0; i < nblk; i++) {
            hits[nh + i].title = ti;
        }
        if (nblk) {
            LOG("%s: %s signatures of %d blocks of %u bytes\n", rel, hits[nh].kind == NOROAM ? "console" : "roaming", nblk,
                hits[nh].b + 20);
        }
        nerf += nblk;
        nh += nblk;
        int nchain = 0;
        for (int i = 0; i < nhead && !nchain; i++) {
            nchain = find_header_chain(fi, d, (uint32_t)n, auth, hd, hits[heads + i].off, &hits, nh, &cap);
        }
        for (int i = 0; i < nchain; i++) {
            hits[nh + i].title = ti;
        }
        if (nchain) {
            LOG("%s: %s signatures of %d blocks of %u bytes after its header\n", rel,
                hits[nh].kind == NOROAM ? "console" : "roaming", nchain, hits[nh].b - hits[nh].a + 20);
        }
        nh += nchain;
        if (!found && !nhead && !nerf) {
            found = find_sig_zeroed(fi, d, (uint32_t)n, auth, hd, &h) || find_sig_wide(fi, d, (uint32_t)n, auth, hd, &h);
            h.title = ti;
        }
        if (!found && !nerf && nh == heads + nhead) {   /* (or its header's alone) */
            const int nd = find_sig_deep(fi, d, (uint32_t)n, auth, hd, hits + nh, 4, &deep);
            for (int i = 0, at = nh; i < nd; i++) {
                bool have = false;
                for (int j = heads; j < heads + nhead; j++) {
                    have |= hits[j].off == hits[at + i].off;
                }
                if (have) {
                    continue;
                }
                hits[nh] = hits[at + i];
                hits[nh].title = ti;
                LOG("%s: %s signature of [%u, %u) at %u\n", rel, hits[nh].kind == NOROAM ? "console" : "roaming",
                    hits[nh].a, hits[nh].b, hits[nh].off);
                nh++;
                nerf++;
            }
        }
        if (found) {
            hits[nh++] = h;
            LOG("%s: %s signature of [%u, %u) at %s+%u%s\n", rel, h.kind == NOROAM ? "console" : "roaming", h.a, h.b,
                h.holder >= 0 ? r->files[h.holder] : "itself", h.off, h.zeroed ? " (its place zeros)" : "");
        } else if (nhead && nh == heads + nhead && !to_xemu) {
            /* one over what follows may cover the header's, and be wrong
             * with that one changed: the kernel takes them as they are */
            nh = heads;
            LOG("%s: only its header's found, left as it was\n", rel);
        } else if (!nhead && !nerf) {
            rep->unsigned_files++;
            r->nosig[fi] = true;
            LOG("%s: no signature found (%u bytes)\n", rel, (unsigned)n);
        }
        if (found && k->have_mac && nc_save_mac_file(tid, base_name(rel))) {
            recrypt(r, p, rel, tid, d, n, k, to_xemu);
        }
        SDL_free(d);
    }
    /* a signature over another one's place after it (narrower ranges first,
     * and none before the ones in its range: EA's header over the two in
     * it), and a file holding others' signatures signs itself last, over
     * theirs */
    qsort(hits, (size_t)nh, sizeof(Hit), cmp_span);
    int *ord = calloc((size_t)nh + 1, sizeof(int));
    bool *placed = calloc((size_t)nh + 1, 1);
    for (int no = 0; ord && placed && no < nh;) {
        bool any = false;
        for (int i = 0; i < nh; i++) {
            bool wait = false;
            for (int j = 0; j < nh && !placed[i] && !wait; j++) {
                wait = j != i && !placed[j] && hits[j].holder < 0 && hits[j].file == hits[i].file &&
                       hits[j].off < hits[i].b && hits[j].off + 20 > hits[i].a;
            }
            if (!placed[i] && !wait) {
                placed[i] = true;
                ord[no++] = i;
                any = true;
            }
        }
        for (int i = 0; i < nh && !any; i++) {
            if (!placed[i]) {           /* (a ring of them: the rest as they are) */
                placed[i] = true;
                ord[no++] = i;
            }
        }
    }
    for (int pass = 0; ord && placed && pass < 2; pass++) {
        for (int oi = 0; oi < nh; oi++) {
            const int i = ord[oi];
            bool holder = false;
            for (int j = 0; j < nh; j++) {
                holder |= hits[j].holder == hits[i].file;
            }
            if ((hits[i].holder < 0 && holder) != (pass == 1)) {
                continue;
            }
            char p[1400], sp[1400];
            snprintf(p, sizeof(p), "%s/%s", root, r->files[hits[i].file]);
            size_t n = 0;
            uint8_t *d = load(p, &n);
            if (!d || hits[i].b > n) {
                SDL_free(d);
                continue;
            }
            uint8_t sig[20], nr[20];
            if (hits[i].zeroed) {
                memset(d + hits[i].off, 0, 20);
            }
            sign_hit(to_xemu ? k->auth[hits[i].title] : xb_auth(k, hits[i].title), d, (uint32_t)n, &hits[i], sig);
            if (hits[i].kind == NOROAM) {
                hmac(to_xemu ? k->src_hd : k->dst_hd, 16, sig, 20, nr);
                memcpy(sig, nr, 20);
            }
            SDL_free(d);
            if (hits[i].holder >= 0) {
                snprintf(sp, sizeof(sp), "%s/%s", root, r->files[hits[i].holder]);
            }
            write_at(hits[i].holder >= 0 ? sp : p, hits[i].off, sig);
            rep->resigned++;
        }
    }
    for (int i = 0; i < k->n; i++) {
        rep->no_key += nokey[i];
    }
    free(ord);
    free(placed);
    free(hits);
}

/* The titles brought in noted, with the console they come from (its HD key
 * known or not): the signatures left as they were are accepted as the games
 * check them (native/kernel/save_sig.c). */
static void note_saves(const Run *r, const Keys *k, const char *hdd, bool console)
{
    for (int i = 0; i < r->ntitles; i++) {
        const uint8_t *title_key = NULL;
        for (int j = 0; j < k->n && k->have_cert && !k->retail; j++) {
            title_key = k->ids[j] == r->titles[i] && k->have[j] ? k->auth[j] : title_key;
        }
        nc_save_sig_note(hdd, r->titles[i], title_key, console ? k->src_hd : NULL);
    }
}

/* ------------------------------------------------------------ xemu.toml */

/* key = 'value' or "value" in [sys.files] */
static bool toml_value(const char *text, const char *key, char *out, size_t n)
{
    const char *sec = strstr(text, "[sys.files]");
    if (!sec) {
        return false;
    }
    for (const char *s = strchr(sec, '\n'); s && *s;) {
        s++;
        while (*s == ' ' || *s == '\t') {
            s++;
        }
        if (*s == '[') {
            return false;
        }
        const size_t kl = strlen(key);
        if (!strncmp(s, key, kl) && (s[kl] == ' ' || s[kl] == '=' || s[kl] == '\t')) {
            const char *v = strchr(s, '=');
            if (!v) {
                return false;
            }
            v++;
            while (*v == ' ' || *v == '\t') {
                v++;
            }
            const char q = *v;
            if (q != '\'' && q != '"') {
                return false;
            }
            v++;
            size_t m = 0;
            for (; *v && *v != q && *v != '\n' && m + 1 < n; v++) {
                if (q == '"' && *v == '\\' && v[1]) {
                    v++;    /* basic strings: \\ and \" */
                }
                out[m++] = *v;
            }
            out[m] = 0;
            if (!strcmp(key, "flashrom_path") && (!SDL_strcasecmp(out, "oxos") || !SDL_strcasecmp(out, "spiritboot"))) {
                /* xbased for Game Vault: xemu's free BIOS, OXOS (as xemu.toml names it): the copy in this package */
                const char *base = SDL_GetBasePath();
                char dir[1024];
                snprintf(dir, sizeof(dir), "%soxos", base ? base : "");
                int k = 0;
                char **f = SDL_GlobDirectory(dir, "bios*.bin", 0, &k);
                if (f && k > 0) {
                    snprintf(out, n, "%s/%s", dir, f[0]);
                }
                SDL_free(f);
            }
            return m > 0;
        }
        s = strchr(s, '\n');
    }
    return false;
}

bool xi_find_toml(char *out, size_t n)
{
    char c[4][1100];
    int k = 0;
#ifdef _WIN32
    const char *app = getenv("APPDATA");
    if (app) {
        snprintf(c[k++], sizeof(c[0]), "%s\\xemu\\xemu\\xemu.toml", app);
    }
#else
    const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    if (xdg && *xdg) {
        snprintf(c[k++], sizeof(c[0]), "%s/xemu/xemu/xemu.toml", xdg);
    }
    if (home) {
        snprintf(c[k++], sizeof(c[0]), "%s/.local/share/xemu/xemu/xemu.toml", home);
        snprintf(c[k++], sizeof(c[0]), "%s/.var/app/app.xemu.xemu/data/xemu/xemu/xemu.toml", home);
    }
#endif
    for (int i = 0; i < k; i++) {
        if (SDL_GetPathInfo(c[i], NULL)) {
            snprintf(out, n, "%s", c[i]);
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------ the thread */

static SDL_AtomicInt g_running, g_have_report;
static XiReport g_report;

/* Partition1's folder for a FATX top-level name, as the disk folder has it
 * already (any case), else the name. */
static void area_dir(const char *p1, const char *name, char *out, size_t n)
{
    int cnt = 0;
    char **names = SDL_GlobDirectory(p1, NULL, 0, &cnt);
    for (int i = 0; names && i < cnt; i++) {
        if (!SDL_strcasecmp(names[i], name)) {
            snprintf(out, n, "%s/%s", p1, names[i]);
            SDL_free(names);
            return;
        }
    }
    SDL_free(names);
    snprintf(out, n, "%s/%s", p1, name);
}

static int import_thread(void *arg)
{
    XiReport rep = {0};
    Run *r = calloc(1, sizeof(Run));
    Keys *k = calloc(1, sizeof(Keys));
    Disk disk;
    memset(&disk, 0, sizeof(disk));
    size_t tn = 0;
    char *toml = SDL_LoadFile(g_toml, &tn);
    char hddp[1100] = "", eep[1100] = "", mcpxp[1100] = "", flashp[1100] = "";
    if (!r || !k || !toml) {
        snprintf(rep.error, sizeof(rep.error), "xemu's settings (%s) can't be read", g_toml);
        goto out;
    }
    if (!toml_value(toml, "hdd_path", hddp, sizeof(hddp))) {
        snprintf(rep.error, sizeof(rep.error), "xemu's settings name no hard disk image (hdd_path)");
        goto out;
    }
    if (!toml_value(toml, "eeprom_path", eep, sizeof(eep))) {
        /* xemu's default: eeprom.bin beside xemu.toml */
        snprintf(eep, sizeof(eep), "%s", g_toml);
        char *s = strrchr(eep, '/'), *b = strrchr(eep, '\\');
        s = b > s ? b : s;
        snprintf(s ? s + 1 : eep, sizeof(eep) - (size_t)(s ? s + 1 - eep : 0), "eeprom.bin");
    }
    toml_value(toml, "bootrom_path", mcpxp, sizeof(mcpxp));
    toml_value(toml, "flashrom_path", flashp, sizeof(flashp));
    /* the keys: xemu's console's, and this one's */
    size_t en = 0;
    uint8_t *ee = SDL_LoadFile(eep, &en);
    if (!ee || en < 0x30 || !eeprom_hd_key(ee, k->src_hd)) {
        SDL_free(ee);
        snprintf(rep.error, sizeof(rep.error), "xemu's EEPROM (%s) can't be read", eep);
        goto out;
    }
    k->have_mac = eeprom_mac(ee, en, k->src_mac);
    SDL_free(ee);
    k->have_cert = cert_from_files_gv(mcpxp, flashp, k->cert, k->why, sizeof(k->why));
    cert_or_retail(k);
    native_hd_key(g_hdd, k->dst_hd);
    native_mac(g_hdd, k->dst_mac);
    /* the disk */
    if (!disk_open(&disk, hddp)) {
        snprintf(rep.error, sizeof(rep.error), "%s", disk.err);
        goto out;
    }
    if (!fatx_open(&r->fx, &disk, E_OFFSET, E_SIZE, 512)) {
        snprintf(rep.error, sizeof(rep.error), "xemu's hard disk image has no E: drive xbased can read");
        goto out;
    }
    char p1[1200];
    snprintf(p1, sizeof(p1), "%s/Partition1", g_hdd);
    SDL_CreateDirectory(p1);
    int n = 0;
    FxEntry *top = fatx_list(&r->fx, r->fx.root, &n);
    for (int i = 0; top && i < n && !r->failed; i++) {
        if (!(top[i].attr & 0x10) || (SDL_strcasecmp(top[i].name, "UDATA") && SDL_strcasecmp(top[i].name, "TDATA"))) {
            continue;
        }
        char area[1300];
        area_dir(p1, top[i].name, area, sizeof(area));
        const char *an = base_name(area);
        int tn2 = 0;
        FxEntry *ts = fatx_list(&r->fx, top[i].first, &tn2);
        for (int t = 0; ts && t < tn2 && !r->failed; t++) {
            char *endp;
            const uint32_t id = (uint32_t)strtoul(ts[t].name, &endp, 16);
            if (!(ts[t].attr & 0x10) || strlen(ts[t].name) != 8 || *endp || !name_ok(ts[t].name)) {
                continue;
            }
            if (g_only_n && !only_has(id)) {
                continue;   /* xbased for Game Vault: only the game being started (xi_start_title) */
            }
            char to[1400], rel[64];
            snprintf(to, sizeof(to), "%s/%s", area, ts[t].name);
            snprintf(rel, sizeof(rel), "%s/%s", an, ts[t].name);
            copy_tree(r, ts[t].first, to, rel, 0);
            add_title(r, id);
        }
        free(ts);
    }
    free(top);
    if (r->failed) {
        snprintf(rep.error, sizeof(rep.error), "%s", r->err);
        goto out;
    }
    rep.files = r->nfiles;
    rep.titles = r->ntitles;
    char lp[1200];
    snprintf(lp, sizeof(lp), "%sxemu_import.log", cfg_data_dir());
    r->log = fopen(lp, "w");
    LOG("xemu's settings: %s\nhard disk image: %s (%s)\nBIOS key: %s%s\n", g_toml, hddp, disk.qcow ? "qcow2" : "raw",
        k->retail ? "the retail one, not read from the BIOS: " : "found", k->retail ? k->why : "");
    title_keys(r, k);
    resign(r, p1, k, &rep, false);
    note_saves(r, k, g_hdd, true);
    LOG("%d files of %d titles, %d signatures replaced, %d files without one found, %d titles without their game\n",
        rep.files, rep.titles, rep.resigned, rep.unsigned_files, rep.no_key);
    if (r->titles_full || r->files_full) {
        LOG("more than %d titles or %d files: the rest were copied but not re-signed\n", MAX_TITLES, MAX_FILES);
    }
    rep.ok = true;
    SDL_Log("xemu import: %d files of %d titles, %d signatures replaced, %d without one found, %d titles "
                "without their game, key %s", rep.files, rep.titles, rep.resigned, rep.unsigned_files, rep.no_key,
                k->retail ? "the retail one" : "the BIOS's");
out:
    if (r && r->log) {
        fclose(r->log);
    }
    disk_close(&disk);
    free(r ? r->fx.fat : NULL);
    free(r);
    if (k) {
        memset(k, 0, sizeof(*k));      /* the keys aren't kept */
    }
    free(k);
    SDL_free(toml);
    g_report = rep;
    SDL_SetAtomicInt(&g_have_report, 1);
    SDL_SetAtomicInt(&g_running, 0);
    return 0;
}

/* ---- saves from a folder (#283): a copy of an Xbox's or xemu's E:\UDATA /
 * E:\TDATA (that folder, one holding them, the title folders or one title's
 * folder), re-signed with the keys of a BIOS and the MCPX 1.0 boot ROM put in
 * the folder (cert_from_folder), else of xemu's (#487: the folder's first,
 * xemu's moved or gone files stopped an import that had its own), for the
 * roaming signatures, and of the eeprom.bin put in the folder, else xemu's
 * EEPROM, for saves locked to a console. xbased itself needs none of them;
 * only this import does. With no BIOS in the folder and no xemu (the Xbox
 * never has it) the saves are another xbased's, as its Export saves wrote
 * them: signed as xbased signs (the zero roaming key, the HD key every xbased
 * console has, or the one of the eeprom.bin put in the folder). */

/* The HD key every xbased console has (ex.c's k_legacy_hd_key) */
static const uint8_t k_xbased_hd_key[16] = {'0', '0', '0', '0', '0', '0', '0', '0', '0', '1', 0x00, 0x50, 0xF2, 0x00,
                                            0x00, 0x01};

static char g_folder[1100];

static bool hex8(const char *s)
{
    if (strlen(s) != 8) {
        return false;
    }
    for (int i = 0; i < 8; i++) {
        if (!isxdigit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

static bool is_dir(const char *p)
{
    SDL_PathInfo pi;
    return SDL_GetPathInfo(p, &pi) && pi.type == SDL_PATHTYPE_DIRECTORY;
}

/* A host tree into to (rel: the path from Partition1, for the list). */
static void copy_host_tree(Run *r, const char *from, const char *to, const char *rel, int depth)
{
    if (depth > 8 || r->failed) {
        return;
    }
    SDL_CreateDirectory(to);
    int n = 0;
    char **names = SDL_GlobDirectory(from, NULL, 0, &n);
    for (int i = 0; names && i < n && !r->failed; i++) {
        if (!name_ok(names[i])) {
            continue;
        }
        char src[1300], dst[1300], rp[300];
        snprintf(src, sizeof(src), "%s/%s", from, names[i]);
        snprintf(dst, sizeof(dst), "%s/%s", to, names[i]);
        snprintf(rp, sizeof(rp), "%s/%s", rel, names[i]);
        SDL_PathInfo pi;
        if (!SDL_GetPathInfo(src, &pi)) {
            continue;
        }
        if (pi.type == SDL_PATHTYPE_DIRECTORY) {
            copy_host_tree(r, src, dst, rp, depth + 1);
            set_date(dst, date_of(&pi));
            continue;
        }
        if (pi.type != SDL_PATHTYPE_FILE || pi.size > MAX_FILE) {
            continue;   /* too big for a save: left out */
        }
        size_t len = 0;
        void *d = SDL_LoadFile(src, &len);
        if (!d && pi.size) {
            continue;   /* unreadable: left out */
        }
        if (!SDL_SaveFile(dst, d ? d : "", len)) {
            r->failed = true;
            snprintf(r->err, sizeof(r->err), "%s can't be written", dst);
        }
        SDL_free(d);
        set_date(dst, date_of(&pi));
        if (r->nfiles < MAX_FILES) {
            snprintf(r->files[r->nfiles++], sizeof(r->files[0]), "%s", rp);
        } else {
            r->files_full = true;
        }
    }
    SDL_free(names);
}

/* One title's folder src into Partition1's area, its name in lower case as
 * the console writes it. */
static void copy_title(Run *r, const char *src, const char *name, const char *p1, const char *area_name)
{
    char area[1300], to[1400], rel[64], low[9];
    for (int c = 0; c < 9; c++) {
        low[c] = (char)tolower((unsigned char)name[c]);
    }
    area_dir(p1, area_name, area, sizeof(area));
    snprintf(to, sizeof(to), "%s/%s", area, low);
    snprintf(rel, sizeof(rel), "%s/%s", base_name(area), low);
    copy_host_tree(r, src, to, rel, 0);
    add_title(r, (uint32_t)strtoul(low, NULL, 16));
}

/* The title folders under dir into Partition1's area ("UDATA", "TDATA"). */
static void copy_titles(Run *r, const char *dir, const char *p1, const char *area_name)
{
    int n = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    for (int i = 0; names && i < n && !r->failed; i++) {
        char src[1300];
        snprintf(src, sizeof(src), "%s/%s", dir, names[i]);
        if (hex8(names[i]) && is_dir(src)) {
            copy_title(r, src, names[i], p1, area_name);
        }
    }
    SDL_free(names);
}

static int folder_thread(void *arg)
{
    (void)arg;
    XiReport rep = {0};
    rep.folder = true;
    Run *r = calloc(1, sizeof(Run));
    Keys *k = calloc(1, sizeof(Keys));
    size_t tn = 0;
    char *toml = g_toml[0] ? SDL_LoadFile(g_toml, &tn) : NULL;
    char eep[1100] = "", mcpxp[1100] = "", flashp[1100] = "", own[1300], fwhy[400] = "";
    bool own_eeprom = false, xemu_eeprom = false;
    if (!r || !k) {
        snprintf(rep.error, sizeof(rep.error), "out of memory");
        goto out;
    }
    if (!toml) {
        /* another xbased's saves */
    } else if (!toml_value(toml, "eeprom_path", eep, sizeof(eep))) {
        snprintf(eep, sizeof(eep), "%s", g_toml);
        char *sl = strrchr(eep, '/'), *bs = strrchr(eep, '\\');
        sl = bs > sl ? bs : sl;
        snprintf(sl ? sl + 1 : eep, sizeof(eep) - (size_t)(sl ? sl + 1 - eep : 0), "eeprom.bin");
    }
    /* the console the saves come from: its eeprom.bin in the folder, else xemu's */
    snprintf(own, sizeof(own), "%s/eeprom.bin", g_folder);
    size_t en = 0;
    uint8_t *ee = SDL_LoadFile(own, &en);
    own_eeprom = ee != NULL;
    if (!ee && toml) {
        ee = SDL_LoadFile(eep, &en);
        xemu_eeprom = ee != NULL;
    }
    if (!ee) {
        /* none, or xemu's settings name one that's gone: xbased's (#487) */
        memcpy(k->src_hd, k_xbased_hd_key, 16);
    } else if (en < 0x30 || (!eeprom_hd_key(ee, k->src_hd) && (xemu_eeprom || en < 0x46))) {
        SDL_free(ee);
        snprintf(rep.error, sizeof(rep.error), "the EEPROM (%s) can't be read", own_eeprom ? own : eep);
        goto out;
    } else if (!xemu_eeprom && !eeprom_hd_key(ee, k->src_hd)) {
        memcpy(k->src_hd, ee + 0x36, 16);      /* an xbased image kept in the clear (ex.c) */
    }
    if (ee) {
        k->have_mac = eeprom_mac(ee, en, k->src_mac);
    }
    SDL_free(ee);
    /* the BIOS key: the folder's BIOS and boot ROM, else xemu's (the key is
     * the same on every Xbox); none: why, the folder's if it has them */
    const bool folder_cert =
        cert_from_folder(g_folder, mcpxp, sizeof(mcpxp), flashp, sizeof(flashp), k->cert, fwhy, sizeof(fwhy));
    k->have_cert = folder_cert;
    if (!k->have_cert && toml) {
        char xm[1100] = "", xf[1100] = "";
        toml_value(toml, "bootrom_path", xm, sizeof(xm));
        toml_value(toml, "flashrom_path", xf, sizeof(xf));
        k->have_cert = cert_from_files_gv(xm, xf, k->cert, k->why, sizeof(k->why));
        if (k->have_cert) {
            snprintf(mcpxp, sizeof(mcpxp), "%s", xm);
            snprintf(flashp, sizeof(flashp), "%s", xf);
        } else if (!fwhy[0]) {
            snprintf(fwhy, sizeof(fwhy), "no BIOS and boot ROM in the folder, and from xemu's settings %s", k->why);
        }
    }
    native_hd_key(g_hdd, k->dst_hd);
    native_mac(g_hdd, k->dst_mac);
    char p1[1200];
    snprintf(p1, sizeof(p1), "%s/Partition1", g_hdd);
    SDL_CreateDirectory(p1);
    /* the layouts: a folder holding UDATA / TDATA, one of them, title folders, one title's */
    const char *base = base_name(g_folder);
    const char *bsl = strrchr(base, '\\');
    base = bsl ? bsl + 1 : base;
    bool any = false;
    static const char *const areas[2] = {"UDATA", "TDATA"};
    for (int a = 0; a < 2; a++) {
        char sub[1300];
        area_dir(g_folder, areas[a], sub, sizeof(sub));
        if (is_dir(sub)) {
            copy_titles(r, sub, p1, areas[a]);
            any = true;
        } else if (!SDL_strcasecmp(base, areas[a])) {
            copy_titles(r, g_folder, p1, areas[a]);
            any = true;
        }
    }
    if (!any && hex8(base)) {
        copy_title(r, g_folder, base, p1, "UDATA");
    } else if (!any) {
        copy_titles(r, g_folder, p1, "UDATA");
    }
    if (r->failed) {
        snprintf(rep.error, sizeof(rep.error), "%s", r->err);
        goto out;
    }
    if (!r->ntitles) {
        snprintf(rep.error, sizeof(rep.error), "no game saves in %s (folders named by a title ID, as E:\\UDATA has them)",
                 g_folder);
        goto out;
    }
    rep.files = r->nfiles;
    rep.titles = r->ntitles;
    char lp[1200];
    snprintf(lp, sizeof(lp), "%ssave_import.log", cfg_data_dir());
    r->log = fopen(lp, "w");
    const char *eep_used = own_eeprom ? own : xemu_eeprom ? eep : "xbased's own";
    if (folder_cert) {
        LOG("folder: %s\nkeys: an Xbox's, from the BIOS %s with the boot ROM %s in the folder, the console's EEPROM "
            "%s\n", g_folder, base_name(flashp), base_name(mcpxp), eep_used);
    } else if (k->have_cert) {
        LOG("folder: %s\nkeys: an Xbox's, from the BIOS %s with the boot ROM %s of xemu's settings %s, the console's "
            "EEPROM %s\n%s%s%s", g_folder, base_name(flashp), base_name(mcpxp), g_toml, eep_used,
            fwhy[0] ? "not the folder's: " : "", fwhy, fwhy[0] ? "\n" : "");
    } else if (!toml) {
        LOG("folder: %s\nkeys: another xbased's, the console's EEPROM %s (no BIOS with the MCPX 1.0 boot ROM in "
            "the folder%s%s)\n", g_folder, eep_used, fwhy[0] ? ": " : "", fwhy);
    } else {
        LOG("folder: %s\nkeys: xemu's settings %s, the console's EEPROM %s, the retail key (the BIOS's not read: "
            "%s)\n", g_folder, g_toml, eep_used, fwhy);
        cert_or_retail(k);
    }
    if (!k->have_cert) {
        /* xbased's roaming key: zero for every title (k->auth calloc'd) */
        k->n = r->ntitles;
        memcpy(k->ids, r->titles, sizeof(uint32_t) * (size_t)r->ntitles);
        for (int i = 0; i < k->n; i++) {
            k->have[i] = true;
        }
    } else {
        title_keys(r, k);
    }
    resign(r, p1, k, &rep, false);
    if (!k->have_cert && rep.unsigned_files) {
        /* not signed as xbased signs: an Xbox's, an Xbox 360's or xemu's
         * saves (a Series X has no xemu, #806), with the retail key */
        LOG("%d files not signed as xbased signs: as an Xbox signs\n", rep.unsigned_files);
        memset(k->have, 0, sizeof(k->have));
        cert_or_retail(k);
        title_keys(r, k);
        XiReport again = {0};
        r->again = true;
        resign(r, p1, k, &again, false);
        rep.resigned += again.resigned;
        rep.unsigned_files = again.unsigned_files;
        rep.no_key = again.no_key;
    }
    note_saves(r, k, g_hdd, own_eeprom || xemu_eeprom);
    LOG("%d files of %d titles, %d signatures replaced, %d files without one found, %d titles without their game\n",
        rep.files, rep.titles, rep.resigned, rep.unsigned_files, rep.no_key);
    if (r->titles_full || r->files_full) {
        LOG("more than %d titles or %d files: the rest were copied but not re-signed\n", MAX_TITLES, MAX_FILES);
    }
    rep.ok = true;
out:
    if (r && r->log) {
        fclose(r->log);
    }
    free(r);
    if (k) {
        memset(k, 0, sizeof(*k));      /* the keys aren't kept */
    }
    free(k);
    SDL_free(toml);
    g_report = rep;
    SDL_SetAtomicInt(&g_have_report, 1);
    SDL_SetAtomicInt(&g_running, 0);
    return 0;
}

void xi_start_folder(const char *folder, const char *toml, const char *hdd)
{
    if (!SDL_CompareAndSwapAtomicInt(&g_running, 0, 1)) {
        return;
    }
    snprintf(g_folder, sizeof(g_folder), "%s", folder);
    snprintf(g_toml, sizeof(g_toml), "%s", toml ? toml : "");
    snprintf(g_hdd, sizeof(g_hdd), "%s", hdd);
    SDL_Thread *t = SDL_CreateThread(folder_thread, "save-import", NULL);
    if (t) {
        SDL_DetachThread(t);
    } else {
        SDL_SetAtomicInt(&g_running, 0);
    }
}

/* ---- downloads and title updates from a folder (#516): E:\TDATA, a folder
 * holding it, a title's folder in it (its $c downloads, its $u updates), its
 * $c or $u folder, or one download's folder (its ContentMeta.xbx names the
 * title), copied into Partition1's TDATA as they are; their ContentMeta.xbx
 * signed for this console after (xi_resign_downloads). No keys are needed. */

/* p's last part, with either separator, a trailing one left out */
static void last_part(const char *p, char *out, size_t n)
{
    char t[1100];
    snprintf(t, sizeof(t), "%s", p);
    size_t l = strlen(t);
    while (l > 1 && (t[l - 1] == '/' || t[l - 1] == '\\')) {
        t[--l] = 0;
    }
    const char *a = strrchr(t, '/'), *b = strrchr(t, '\\');
    const char *s = a > b ? a : b;
    snprintf(out, n, "%s", s ? s + 1 : t);
}

/* p's folder above it ("" at the top) */
static void parent_of(const char *p, char *out, size_t n)
{
    snprintf(out, n, "%s", p);
    size_t l = strlen(out);
    while (l > 1 && (out[l - 1] == '/' || out[l - 1] == '\\')) {
        out[--l] = 0;
    }
    char *a = strrchr(out, '/'), *b = strrchr(out, '\\');
    char *s = a > b ? a : b;
    if (s) {
        *s = 0;
    } else {
        out[0] = 0;
    }
}

/* A file copied in slices (downloads are larger than saves); false: it
 * couldn't be written */
static bool copy_file_stream(const char *src, const char *dst)
{
    SDL_IOStream *in = SDL_IOFromFile(src, "rb");
    if (!in) {
        return true;    /* unreadable: left out */
    }
    SDL_IOStream *out = SDL_IOFromFile(dst, "wb");
    if (!out) {
        SDL_CloseIO(in);
        return false;
    }
    static uint8_t buf[1 << 20];
    bool ok = true;
    for (;;) {
        const size_t n = SDL_ReadIO(in, buf, sizeof(buf));
        if (!n) {
            break;
        }
        if (SDL_WriteIO(out, buf, n) != n) {
            ok = false;
            break;
        }
    }
    SDL_CloseIO(in);
    ok = SDL_CloseIO(out) && ok;
    return ok;
}

static void copy_content_tree(Run *r, const char *from, const char *to, int depth)
{
    if (depth > 8 || r->failed) {
        return;
    }
    SDL_CreateDirectory(to);
    int n = 0;
    char **names = SDL_GlobDirectory(from, NULL, 0, &n);
    for (int i = 0; names && i < n && !r->failed; i++) {
        char src[1300], dst[1300];
        if (strpbrk(names[i], "/\\")) {
            continue;   /* (the glob lists the whole tree: this level's own, the call below the rest) */
        }
        snprintf(src, sizeof(src), "%s/%s", from, names[i]);
        snprintf(dst, sizeof(dst), "%s/%s", to, names[i]);
        SDL_PathInfo pi;
        if (!SDL_GetPathInfo(src, &pi)) {
            continue;
        }
        if (pi.type == SDL_PATHTYPE_DIRECTORY) {
            copy_content_tree(r, src, dst, depth + 1);
            set_date(dst, date_of(&pi));
            continue;
        }
        if (pi.type != SDL_PATHTYPE_FILE) {
            continue;
        }
        if (!copy_file_stream(src, dst)) {
            r->failed = true;
            snprintf(r->err, sizeof(r->err), "%s can't be written", dst);
            break;
        }
        set_date(dst, date_of(&pi));
        r->nfiles++;
    }
    SDL_free(names);
}

/* src into TDATA/<id>[/sub] */
static void copy_content(Run *r, const char *src, uint32_t id, const char *tdata, const char *sub)
{
    char to[1400];
    snprintf(to, sizeof(to), "%s/%08x", tdata, id);
    if (sub && sub[0]) {
        SDL_CreateDirectory(to);
        const size_t l = strlen(to);
        snprintf(to + l, sizeof(to) - l, "/%s", sub);
    }
    copy_content_tree(r, src, to, 0);
    add_title(r, id);
}

static void copy_content_titles(Run *r, const char *dir, const char *tdata)
{
    int n = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    for (int i = 0; names && i < n && !r->failed; i++) {
        char src[1300];
        snprintf(src, sizeof(src), "%s/%s", dir, names[i]);
        if (hex8(names[i]) && is_dir(src)) {
            copy_content(r, src, (uint32_t)strtoul(names[i], NULL, 16), tdata, NULL);
        }
    }
    SDL_free(names);
}

/* the title ID a download's ContentMeta.xbx names (at 0x24), 0 if none */
static uint32_t meta_title(const char *dir)
{
    char p[1300];
    snprintf(p, sizeof(p), "%s/ContentMeta.xbx", dir);
    size_t len = 0;
    uint8_t *d = load(p, &len);
    const uint32_t id = d && len >= 0x28 ? rd32le(d + 0x24) : 0;
    SDL_free(d);
    return id;
}

static int content_thread(void *arg)
{
    (void)arg;
    XiReport rep = {0};
    rep.content = true;
    Run *r = calloc(1, sizeof(Run));
    char p1[1200], tdata[1300], base[300], up[1100], upbase[300], sub[1300];
    uint32_t id;
    if (!r) {
        snprintf(rep.error, sizeof(rep.error), "out of memory");
        goto out;
    }
    snprintf(p1, sizeof(p1), "%s/Partition1", g_hdd);
    SDL_CreateDirectory(p1);
    area_dir(p1, "TDATA", tdata, sizeof(tdata));
    SDL_CreateDirectory(tdata);
    last_part(g_folder, base, sizeof(base));
    parent_of(g_folder, up, sizeof(up));
    last_part(up, upbase, sizeof(upbase));
    area_dir(g_folder, "TDATA", sub, sizeof(sub));
    if (is_dir(sub)) {
        copy_content_titles(r, sub, tdata);                 /* a folder holding TDATA */
    } else if (!SDL_strcasecmp(base, "TDATA")) {
        copy_content_titles(r, g_folder, tdata);
    } else if (hex8(base)) {
        copy_content(r, g_folder, (uint32_t)strtoul(base, NULL, 16), tdata, NULL);
    } else if ((!SDL_strcasecmp(base, "$c") || !SDL_strcasecmp(base, "$u")) && hex8(upbase)) {
        copy_content(r, g_folder, (uint32_t)strtoul(upbase, NULL, 16), tdata,
                     base[1] == 'u' || base[1] == 'U' ? "$u" : "$c");
    } else if ((id = meta_title(g_folder)) != 0) {
        char where[400];
        snprintf(where, sizeof(where), "$c/%s", base);      /* one download */
        copy_content(r, g_folder, id, tdata, where);
    } else {
        copy_content_titles(r, g_folder, tdata);            /* title folders */
    }
    if (r->failed) {
        snprintf(rep.error, sizeof(rep.error), "%s", r->err);
        goto out;
    }
    if (!r->ntitles || !r->nfiles) {
        snprintf(rep.error, sizeof(rep.error), "no downloads or updates in %s (E:\\TDATA, a title ID's folder in it, "
                 "or a download's folder with its ContentMeta.xbx)", g_folder);
        goto out;
    }
    for (int i = 0; i < r->ntitles; i++) {
        rep.resigned += xi_resign_downloads(g_hdd, r->titles[i]);
    }
    rep.files = r->nfiles;
    rep.titles = r->ntitles;
    rep.ok = true;
out:
    free(r);
    g_report = rep;
    SDL_SetAtomicInt(&g_have_report, 1);
    SDL_SetAtomicInt(&g_running, 0);
    return 0;
}

void xi_start_content(const char *folder, const char *hdd)
{
    if (!SDL_CompareAndSwapAtomicInt(&g_running, 0, 1)) {
        return;
    }
    snprintf(g_folder, sizeof(g_folder), "%s", folder);
    snprintf(g_hdd, sizeof(g_hdd), "%s", hdd);
    SDL_Thread *t = SDL_CreateThread(content_thread, "content-import", NULL);
    if (t) {
        SDL_DetachThread(t);
    } else {
        SDL_SetAtomicInt(&g_running, 0);
    }
}

void xi_start(const char *toml, const char *hdd)
{
    if (!SDL_CompareAndSwapAtomicInt(&g_running, 0, 1)) {
        return;
    }
    g_only_n = 0;
    g_disc_n = 0;
    g_extra_game[0] = 0;
    snprintf(g_toml, sizeof(g_toml), "%s", toml);
    snprintf(g_hdd, sizeof(g_hdd), "%s", hdd);
    SDL_Thread *t = SDL_CreateThread(import_thread, "xemu-import", NULL);
    if (t) {
        SDL_DetachThread(t);
    } else {
        SDL_SetAtomicInt(&g_running, 0);
    }
}

int xi_disc_titles(const char *disc, uint32_t *ids, int max)
{
    uint8_t (*keys)[16] = malloc((size_t)(max > 0 ? max : 1) * 16);
    const int n = keys ? xd_disc_titles(disc, ids, keys, max) : 0;
    free(keys);
    return n;
}

void xi_start_title(const char *toml, const char *hdd, uint32_t title_id, const char *disc)
{
    xi_start_titles(toml, hdd, &title_id, 1, disc);
}

void xi_start_titles(const char *toml, const char *hdd, const uint32_t *ids, int n, const char *disc)
{
    if (n <= 0 || !SDL_CompareAndSwapAtomicInt(&g_running, 0, 1)) {
        return;
    }
    g_only_n = n < MAX_ONLY ? n : MAX_ONLY;
    memcpy(g_only, ids, sizeof(uint32_t) * (size_t)g_only_n);
    g_disc_n = disc && disc[0] ? xd_disc_titles(disc, g_disc_ids, g_disc_keys, MAX_ONLY) : 0;
    snprintf(g_extra_game, sizeof(g_extra_game), "%s", disc ? disc : "");
    snprintf(g_toml, sizeof(g_toml), "%s", toml);
    snprintf(g_hdd, sizeof(g_hdd), "%s", hdd);
    SDL_Thread *t = SDL_CreateThread(import_thread, "xemu-import", NULL);
    if (t) {
        SDL_DetachThread(t);
    } else {
        SDL_SetAtomicInt(&g_running, 0);
    }
}

bool xi_running(void)
{
    return SDL_GetAtomicInt(&g_running) != 0;
}

bool xi_take_report(XiReport *out)
{
    if (!SDL_CompareAndSwapAtomicInt(&g_have_report, 1, 0)) {
        return false;
    }
    *out = g_report;
    return true;
}

/* ------------------------------------------------------------ downloads */

typedef struct {
    uint8_t hd[16];
    uint32_t only, title;   /* the title asked for (0: every one's); the one being signed */
    int depth, done;        /* folders still to go down; how many were re-signed */
} Signing;

/* a title's folder in TDATA: each ContentMeta.xbx in it, three folders down
 * at most, signed for this console where it isn't, and marked as installed
 * (0x20), as the console leaves one it installs. A download taken from the
 * disc it came on isn't: signed so, the dashboard showed ToeJam & Earl III's
 * with an arrow instead of a tick, and the game refused them (#633). */
static SDL_EnumerationResult SDLCALL sign_in(void *ud, const char *dir, const char *name)
{
    Signing *s = ud;
    char p[1400];
    snprintf(p, sizeof(p), "%s%s", dir, name);
    if (!SDL_strcasecmp(name, "ContentMeta.xbx")) {
        size_t len = 0;
        uint8_t *d = load(p, &len), sig[20];
        if (d && len >= 0x24 && !memcmp(d + 0x14, "XCSF", 4)) {
            d[0x20] |= 1;
        }
        if (d && content_sig(s->hd, s->title, d, len, sig) && memcmp(d, sig, 20)) {
            memcpy(d, sig, 20);
            write_bytes(p, 0, d, 0x24);
            s->done++;
        }
        SDL_free(d);
    } else if (s->depth > 0 && is_dir(p)) {
        s->depth--;
        SDL_EnumerateDirectory(p, sign_in, s);
        s->depth++;
    }
    return SDL_ENUM_CONTINUE;
}

static SDL_EnumerationResult SDLCALL sign_title(void *ud, const char *dir, const char *name)
{
    Signing *s = ud;
    s->title = hex8(name) ? (uint32_t)strtoul(name, NULL, 16) : 0;     /* (its letters in either case) */
    if (s->title && (!s->only || s->title == s->only)) {
        char p[1300];
        snprintf(p, sizeof(p), "%s%s", dir, name);
        s->depth = 3;
        SDL_EnumerateDirectory(p, sign_in, s);
    }
    return SDL_ENUM_CONTINUE;
}

int xi_resign_downloads(const char *hdd, uint32_t title_id)
{
    char tdata[1200];
    snprintf(tdata, sizeof(tdata), "%s/Partition1/TDATA", hdd);
    Signing s = {.only = title_id};
    native_hd_key(hdd, s.hd);
    SDL_EnumerateDirectory(tdata, sign_title, &s);
    return s.done;
}

/* ------------------------------------------------------------ memory unit */

/* A memory unit's image (#533): xemu's xmu.img, 8 MB of FATX from its first
 * byte (raw, or qcow2), into the memory unit's folder (<hdd>/../mu, the
 * kernel's: native/kernel/io.c) with its superblock (the unit's name) as
 * <hdd>/../mu.raw; or that folder made into one. The saves re-signed each
 * way with the keys of xemu's files when its xemu.toml is found: into
 * xbased's on the way in, back into xemu's console's on the way out. */

#define MU_IMG_BYTES 0x800000u
#define MU_CLUSTER 16384u
#define MU_DATA 0x2000u
#define MU_NCLUSTERS ((MU_IMG_BYTES - MU_DATA) / MU_CLUSTER)

static char g_img[1100];

static void wr16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr32le(uint8_t *p, uint32_t v)
{
    wr16le(p, (uint16_t)v);
    wr16le(p + 2, (uint16_t)(v >> 16));
}


/* xemu's console's keys (its EEPROM's HD key, its BIOS's certificate key)
 * from the xemu.toml at tomlp, and this one's HD key; false without the
 * EEPROM's. */
static bool xemu_keys(const char *tomlp, const char *hdd, Keys *k)
{
    size_t tn = 0;
    char *toml = tomlp && tomlp[0] ? SDL_LoadFile(tomlp, &tn) : NULL;
    if (!toml) {
        return false;
    }
    char eep[1100] = "", mcpxp[1100] = "", flashp[1100] = "";
    if (!toml_value(toml, "eeprom_path", eep, sizeof(eep))) {
        snprintf(eep, sizeof(eep), "%s", tomlp);
        char *sl = strrchr(eep, '/'), *bs = strrchr(eep, '\\');
        sl = bs > sl ? bs : sl;
        snprintf(sl ? sl + 1 : eep, sizeof(eep) - (size_t)(sl ? sl + 1 - eep : 0), "eeprom.bin");
    }
    toml_value(toml, "bootrom_path", mcpxp, sizeof(mcpxp));
    toml_value(toml, "flashrom_path", flashp, sizeof(flashp));
    SDL_free(toml);
    size_t en = 0;
    uint8_t *ee = SDL_LoadFile(eep, &en);
    const bool hd = ee && en >= 0x30 && eeprom_hd_key(ee, k->src_hd);
    k->have_mac = hd && eeprom_mac(ee, en, k->src_mac);
    SDL_free(ee);
    if (!hd) {
        return false;
    }
    k->have_cert = cert_from_files_gv(mcpxp, flashp, k->cert, k->why, sizeof(k->why));
    cert_or_retail(k);
    native_hd_key(hdd, k->dst_hd);
    native_mac(hdd, k->dst_mac);
    return true;
}

/* Everything under dir deleted (dir stays). */
static void empty_dir(const char *dir, int depth)
{
    int n = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    for (int i = 0; names && i < n; i++) {
        if (strchr(names[i], '/') || strchr(names[i], '\\')) {
            continue;   /* (a deeper one: its folder's turn) */
        }
        char p[1300];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        if (is_dir(p) && depth < 16) {
            empty_dir(p, depth + 1);
        }
        SDL_RemovePath(p);
    }
    SDL_free(names);
}

/* the title folders at the top of a list of copied files ("mu/<id>/...") */
static void titles_of(Run *r)
{
    for (int i = 0; i < r->nfiles; i++) {
        const char *s1 = strchr(r->files[i], '/');
        const char *s2 = s1 ? strchr(s1 + 1, '/') : NULL;
        char id[9];
        if (s2 && s2 - s1 == 9) {
            memcpy(id, s1 + 1, 8);
            id[8] = 0;
            if (hex8(id)) {
                add_title(r, (uint32_t)strtoul(id, NULL, 16));
            }
        }
    }
}

/* the image at g_img into the unit's folder (what it held replaced) */
static XiReport mu_import_do(void)
{
    XiReport rep = {0};
    rep.mu = true;
    Run *r = calloc(1, sizeof(Run));
    Keys *k = calloc(1, sizeof(Keys));
    Disk disk;
    memset(&disk, 0, sizeof(disk));
    char root[1200], mu[1300], raw[1300];
    snprintf(root, sizeof(root), "%s/..", g_hdd);
    snprintf(mu, sizeof(mu), "%s/mu", root);
    snprintf(raw, sizeof(raw), "%s/mu.raw", root);
    uint8_t sb[8192];           /* the superblock, then the FAT's first page */
    if (!r || !k) {
        snprintf(rep.error, sizeof(rep.error), "out of memory");
        goto out;
    }
    if (!disk_open(&disk, g_img)) {
        snprintf(rep.error, sizeof(rep.error), "%s can't be opened", g_img);
        goto out;
    }
    if (disk.size < 0x100000 || disk.size > (64u << 20) || !disk_read(&disk, 0, sb, 4096)) {
        snprintf(rep.error, sizeof(rep.error), "%s isn't a memory unit's image (FATX, as xemu's xmu.img)", g_img);
        goto out;
    }
    if (memcmp(sb, "FATX", 4)) {
        /* never formatted (an empty file of its size, #583): a console
         * finds the unit "isn't working correctly" and erases it, so the
         * unit here is left empty, its image to be made of it (erased) */
        SDL_CreateDirectory(mu);
        empty_dir(mu, 0);
        SDL_RemovePath(raw);
        rep.erased = rep.ok = true;
        goto out;
    }
    if (!fatx_open(&r->fx, &disk, 0, disk.size, 4096)) {
        snprintf(rep.error, sizeof(rep.error), "%s: its FATX can't be read", g_img);
        goto out;
    }
    /* into a folder of its own, then put in the unit's place: a copy that
     * fails partway leaves the unit as it was (its leftovers, newer than the
     * image, would have gone out over it at the next sync) */
    char in[1300], old[1300];
    snprintf(in, sizeof(in), "%s/mu.in", root);
    snprintf(old, sizeof(old), "%s/mu.old", root);
    empty_dir(in, 0);
    SDL_RemovePath(in);
    copy_tree(r, r->fx.root, in, "mu", 0);
    if (r->failed) {
        snprintf(rep.error, sizeof(rep.error), "%s", r->err);
        empty_dir(in, 0);
        SDL_RemovePath(in);
        goto out;
    }
    SDL_CreateDirectory(mu);
    empty_dir(old, 0);
    SDL_RemovePath(old);
    if (!SDL_RenamePath(mu, old)) {
        snprintf(rep.error, sizeof(rep.error), "the memory unit's folder is in use (%s)", SDL_GetError());
        empty_dir(in, 0);
        SDL_RemovePath(in);
        goto out;
    }
    if (!SDL_RenamePath(in, mu)) {
        snprintf(rep.error, sizeof(rep.error), "the memory unit's folder can't be replaced (%s)", SDL_GetError());
        SDL_RenamePath(old, mu);
        empty_dir(in, 0);
        SDL_RemovePath(in);
        goto out;
    }
    empty_dir(old, 0);
    SDL_RemovePath(old);
    /* its superblock (the name; the cluster size as the kernel answers it)
     * and a FAT of the root alone, as the kernel's head of an unwritten unit:
     * the files are the folder's */
    wr32le(sb + 8, 32);
    wr32le(sb + 12, 1);
    memset(sb + 4096, 0, 4096);
    wr16le(sb + 4096, 0xFFF8);
    wr16le(sb + 4098, 0xFFFF);
    SDL_SaveFile(raw, sb, sizeof(sb));
    titles_of(r);
    rep.files = r->nfiles;
    rep.titles = r->ntitles;
    char lp[1200];
    snprintf(lp, sizeof(lp), "%smemory_unit.log", cfg_data_dir());
    r->log = fopen(lp, "w");
    LOG("image: %s (%s, %llu bytes)\n", g_img, disk.qcow ? "qcow2" : "raw", (unsigned long long)disk.size);
    if (xemu_keys(g_toml, g_hdd, k)) {
        LOG("keys: xemu's settings %s, BIOS key %s%s\n", g_toml,
            k->retail ? "the retail one, not read from the BIOS: " : "found", k->retail ? k->why : "");
        title_keys(r, k);
        resign(r, root, k, &rep, false);
    } else {
        LOG("keys: none (no xemu settings or EEPROM): the signatures left as they were\n");
        rep.no_keys = true;
    }
    note_saves(r, k, g_hdd, !rep.no_keys);
    LOG("%d files of %d titles, %d signatures replaced, %d files without one found, %d titles without their game\n",
        rep.files, rep.titles, rep.resigned, rep.unsigned_files, rep.no_key);
    if (r->titles_full || r->files_full) {
        LOG("more than %d titles or %d files: the rest were copied but not re-signed\n", MAX_TITLES, MAX_FILES);
    }
    rep.ok = true;
out:
    if (r && r->log) {
        fclose(r->log);
    }
    disk_close(&disk);
    free(r ? r->fx.fat : NULL);
    free(r);
    if (k) {
        memset(k, 0, sizeof(*k));
    }
    free(k);
    return rep;
}

/* ---- the image made: FATX as a console formats a memory unit (the
 * superblock, its 16-bit FAT at 4 KB, 511 clusters of 16 KB from 8 KB, the
 * root folder at cluster 1), the folders and files laid in cluster order */

typedef struct MuImg {
    uint8_t *img;
    uint32_t next;          /* the next free cluster */
    bool full;
} MuImg;

static uint8_t *mi_cluster(MuImg *m, uint32_t c)
{
    return m->img + MU_DATA + (size_t)(c - 1) * MU_CLUSTER;
}

/* n clusters chained, the first one's number (0: no room) */
static uint32_t mi_alloc(MuImg *m, uint32_t n)
{
    if (!n || m->next + n - 1 > MU_NCLUSTERS) {
        m->full = m->full || n;
        return 0;
    }
    const uint32_t first = m->next;
    uint8_t *fat = m->img + 0x1000;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t c = first + i;
        wr16le(fat + c * 2, i + 1 < n ? (uint16_t)(c + 1) : 0xFFFF);
    }
    m->next += n;
    return first;
}

/* FAT date and time (years from 2000), from a host time */
static uint32_t fat_stamp(int64_t ns)
{
    const time_t t = (time_t)(ns / 1000000000);
    struct tm tm;
#ifdef _WIN32
    if (gmtime_s(&tm, &t)) {
        return 0;
    }
#else
    if (!gmtime_r(&t, &tm)) {
        return 0;
    }
#endif
    if (tm.tm_year < 100) {
        return 0;
    }
    const uint32_t date = (uint32_t)((tm.tm_year - 100) << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday);
    const uint32_t time = (uint32_t)(tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2);
    return date << 16 | time;
}

/* the folder dir laid at its clusters; its first one */
static uint32_t mi_dir(MuImg *m, const char *dir, int depth)
{
    int n = 0, count = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    char name[256];                     /* as the console has it */
    for (int i = 0; names && i < n; i++) {
        nc_name_from_host(names[i], name, sizeof(name));
        count += name_ok(names[i]) && strlen(name) <= 42;
    }
    const uint32_t nc = count ? (uint32_t)(count + 255) / 256 : 1;
    const uint32_t first = mi_alloc(m, nc);
    if (!first) {
        SDL_free(names);
        return 0;
    }
    for (uint32_t i = 0; i < nc; i++) {
        memset(mi_cluster(m, first + i), 0xFF, MU_CLUSTER);     /* the list's end */
    }
    int e = 0;
    for (int i = 0; names && i < n && !m->full; i++) {
        nc_name_from_host(names[i], name, sizeof(name));
        const size_t len = strlen(name);
        if (!name_ok(names[i]) || len > 42) {
            continue;
        }
        char p[1300];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        SDL_PathInfo pi;
        if (!SDL_GetPathInfo(p, &pi)) {
            continue;
        }
        uint32_t at = 0, size = 0;
        uint8_t attr = 0;
        if (pi.type == SDL_PATHTYPE_DIRECTORY) {
            attr = 0x10;
            at = depth < 16 ? mi_dir(m, p, depth + 1) : 0;
        } else if (pi.type == SDL_PATHTYPE_FILE && pi.size <= MU_IMG_BYTES) {
            size = (uint32_t)pi.size;
            if (size) {
                size_t got = 0;
                uint8_t *d = SDL_LoadFile(p, &got);
                at = d && got == size ? mi_alloc(m, (size + MU_CLUSTER - 1) / MU_CLUSTER) : 0;
                for (uint32_t c = 0; at && c * MU_CLUSTER < size; c++) {
                    const uint32_t k = size - c * MU_CLUSTER < MU_CLUSTER ? size - c * MU_CLUSTER : MU_CLUSTER;
                    memcpy(mi_cluster(m, at + c), d + (size_t)c * MU_CLUSTER, k);
                }
                SDL_free(d);
            }
        } else {
            continue;
        }
        if (m->full) {
            break;
        }
        uint8_t *de = mi_cluster(m, first + (uint32_t)e / 256) + (size_t)(e % 256) * 64;
        memset(de, 0xFF, 64);
        de[0] = (uint8_t)len;
        de[1] = attr;
        memcpy(de + 2, name, len);
        wr32le(de + 0x2C, at);
        wr32le(de + 0x30, size);
        const uint32_t made = fat_stamp(pi.create_time), wrote = fat_stamp(pi.modify_time);
        wr32le(de + 0x34, made ? made : wrote);
        wr32le(de + 0x38, wrote);
        wr32le(de + 0x3C, fat_stamp(pi.access_time) ? fat_stamp(pi.access_time) : wrote);
        e++;
    }
    SDL_free(names);
    return first;
}

/* the unit's folder made into an image at g_img */
static XiReport mu_export_do(void)
{
    XiReport rep = {0};
    rep.mu = rep.mu_out = true;
    snprintf(rep.path, sizeof(rep.path), "%s", g_img);
    Run *r = calloc(1, sizeof(Run));
    Keys *k = calloc(1, sizeof(Keys));
    MuImg m = {calloc(1, MU_IMG_BYTES), 1, false};
    char root[1200], mu[1300], raw[1300], tmp[1300], from[1400];
    snprintf(root, sizeof(root), "%s/..", g_hdd);
    snprintf(mu, sizeof(mu), "%s/mu", root);
    snprintf(raw, sizeof(raw), "%s/mu.raw", root);
    snprintf(tmp, sizeof(tmp), "%s/mu-export", root);
    snprintf(from, sizeof(from), "%s", mu);
    if (!r || !k || !m.img) {
        snprintf(rep.error, sizeof(rep.error), "out of memory");
        goto out;
    }
    if (xemu_keys(g_toml, g_hdd, k)) {
        /* a copy re-signed for xemu's console, the unit's own files as they are */
        SDL_CreateDirectory(tmp);
        empty_dir(tmp, 0);
        snprintf(from, sizeof(from), "%s/mu", tmp);
        copy_host_tree(r, mu, from, "mu", 0);
        if (r->failed) {
            snprintf(rep.error, sizeof(rep.error), "%s", r->err);
            goto out;
        }
        titles_of(r);
        title_keys(r, k);
        resign(r, tmp, k, &rep, true);
        rep.titles = r->ntitles;
    } else {
        rep.no_keys = true;
    }
    /* the superblock: the unit's own (its name), else a fresh one */
    size_t sn = 0;
    uint8_t *sb = SDL_LoadFile(raw, &sn);
    if (sb && sn >= 4096 && !memcmp(sb, "FATX", 4)) {
        memcpy(m.img, sb, 4096);
    } else {
        memcpy(m.img, "FATX", 4);
        wr32le(m.img + 4, (uint32_t)SDL_GetTicksNS() ^ 0x5842534Du);
        memset(m.img + 18, 0xFF, 4096 - 18);
    }
    SDL_free(sb);
    /* 4 sectors of 4096 bytes a cluster, as a console formats a unit (the
     * unit's own head says 32 of the 512 its device answers here: fatxfs
     * and xemu found the folders past the root empty) */
    wr32le(m.img + 8, 4);
    wr32le(m.img + 12, 1);
    wr16le(m.img + 0x1000, 0xFFF8);
    if (mi_dir(&m, from, 0) != 1 || m.full) {
        snprintf(rep.error, sizeof(rep.error), "the memory unit's files don't fit in 8 MB");
        goto out;
    }
    if (!SDL_SaveFile(g_img, m.img, MU_IMG_BYTES)) {
        snprintf(rep.error, sizeof(rep.error), "%s can't be written", g_img);
        goto out;
    }
    rep.files = (int)(m.next - 2);      /* the blocks the dashboard counts used (not the root's) */
    rep.ok = true;
out:
    if (from[0] && strcmp(from, mu)) {
        empty_dir(tmp, 0);
        SDL_RemovePath(tmp);
    }
    free(m.img);
    free(r);
    if (k) {
        memset(k, 0, sizeof(*k));
    }
    free(k);
    return rep;
}

/* ---- the image linked (#583): the one last brought in or made stays the
 * unit's. The unit's folder and the image are compared with what they
 * were at the last copy (mu.link beside mu.raw): the folder changed (a game
 * saved) goes out to the image, the image changed (xemu wrote it) comes in,
 * the newer of them when both did. xi_mu_sync, before a game starts and
 * after it ends (no game has the unit's files open then). */

typedef struct MuLink {
    char img[1100];
    uint64_t size, fp;
    int64_t mtime;
} MuLink;

static void link_path(const char *hdd, char *out, size_t n)
{
    snprintf(out, n, "%s/../mu.link", hdd);
}

typedef struct FpWalk {
    uint64_t h;
    int64_t newest;
    size_t base;
    int depth;
} FpWalk;

static SDL_EnumerationResult SDLCALL fp_entry(void *ud, const char *dir, const char *name)
{
    FpWalk *w = ud;
    char p[1400];
    const size_t dl = strlen(dir);
    snprintf(p, sizeof(p), "%s%s%s", dir, dl && (dir[dl - 1] == '/' || dir[dl - 1] == '\\') ? "" : "/", name);
    SDL_PathInfo pi;
    if (!SDL_GetPathInfo(p, &pi)) {
        return SDL_ENUM_CONTINUE;
    }
    /* each entry's own hash, summed: the listing's order doesn't count */
    uint64_t h = 0xCBF29CE484222325ull;
    for (const char *c = strlen(p) > w->base ? p + w->base : p; *c; c++) {
        h = (h ^ (uint8_t)(*c == '\\' ? '/' : *c)) * 0x100000001B3ull;
    }
    h = (h ^ (uint64_t)pi.type) * 0x100000001B3ull;
    if (pi.type == SDL_PATHTYPE_FILE) {
        h = (h ^ pi.size) * 0x100000001B3ull;
        h = (h ^ (uint64_t)pi.modify_time) * 0x100000001B3ull;
    }
    /* a folder's time too: a save deleted changes no file's */
    if (pi.modify_time > w->newest) {
        w->newest = pi.modify_time;
    }
    w->h += h;
    if (pi.type == SDL_PATHTYPE_DIRECTORY && w->depth < 8) {
        w->depth++;
        SDL_EnumerateDirectory(p, fp_entry, w);
        w->depth--;
    }
    return SDL_ENUM_CONTINUE;
}

/* the unit as a number (its files' names, sizes and times, its
 * superblock's bytes: the name the dashboard gave it), and when it last
 * changed */
static uint64_t unit_fp(int64_t *newest)
{
    char mu[1300], raw[1300];
    snprintf(mu, sizeof(mu), "%s/../mu", g_hdd);
    snprintf(raw, sizeof(raw), "%s/../mu.raw", g_hdd);
    FpWalk w = {0x84222325CBF29CE4ull, 0, strlen(mu), 0};
    SDL_EnumerateDirectory(mu, fp_entry, &w);
    size_t n = 0;
    uint8_t *b = SDL_LoadFile(raw, &n);
    for (size_t i = 0; b && i < n; i++) {
        w.h = (w.h ^ b[i]) * 0x100000001B3ull;
    }
    SDL_free(b);
    SDL_PathInfo pi;
    if (SDL_GetPathInfo(raw, &pi) && pi.modify_time > w.newest) {
        w.newest = pi.modify_time;
    }
    if (SDL_GetPathInfo(mu, &pi) && pi.modify_time > w.newest) {
        w.newest = pi.modify_time;      /* (a title's folder deleted) */
    }
    if (newest) {
        *newest = w.newest;
    }
    return w.h;
}

static bool link_read(const char *hdd, MuLink *l)
{
    char p[1200];
    link_path(hdd, p, sizeof(p));
    size_t n = 0;
    char *t = SDL_LoadFile(p, &n);
    if (!t) {
        return false;
    }
    memset(l, 0, sizeof(*l));
    unsigned long long size = 0, fp = 0;
    long long mtime = 0;
    for (char *line = t; line && *line;) {
        char *e = strchr(line, '\n');
        if (e) {
            *e = 0;
        }
        if (!strncmp(line, "img=", 4)) {
            snprintf(l->img, sizeof(l->img), "%s", line + 4);
        } else {
            sscanf(line, "size=%llu", &size);
            sscanf(line, "mtime=%lld", &mtime);
            sscanf(line, "fp=%llu", &fp);
        }
        line = e ? e + 1 : NULL;
    }
    SDL_free(t);
    l->size = size;
    l->mtime = mtime;
    l->fp = fp;
    return l->img[0] != 0;
}

/* g_img the unit's image from now on, as it and the unit are now */
static void link_write(void)
{
    SDL_PathInfo pi;
    if (!SDL_GetPathInfo(g_img, &pi)) {
        return;
    }
    char p[1200], t[1400];
    link_path(g_hdd, p, sizeof(p));
    const int n = snprintf(t, sizeof(t), "img=%s\nsize=%llu\nmtime=%lld\nfp=%llu\n", g_img,
                           (unsigned long long)pi.size, (long long)pi.modify_time,
                           (unsigned long long)unit_fp(NULL));
    if (n > 0 && n < (int)sizeof(t)) {
        SDL_SaveFile(p, t, (size_t)n);
    }
}

/* an image brought in: a blank one made from the unit it erased */
static XiReport mu_import_link(void)
{
    XiReport rep = mu_import_do();
    if (rep.ok && rep.erased) {
        XiReport e = mu_export_do();
        if (!e.ok) {
            rep.ok = false;
            snprintf(rep.error, sizeof(rep.error), "%s", e.error);
        }
    }
    if (rep.ok) {
        link_write();
    }
    return rep;
}

static void publish(const XiReport *rep)
{
    g_report = *rep;
    SDL_SetAtomicInt(&g_have_report, 1);
    SDL_SetAtomicInt(&g_running, 0);
}

static int mu_import_thread(void *arg)
{
    (void)arg;
    const XiReport rep = mu_import_link();
    publish(&rep);
    return 0;
}

static int mu_export_thread(void *arg)
{
    (void)arg;
    const XiReport rep = mu_export_do();
    if (rep.ok) {
        link_write();
    }
    publish(&rep);
    return 0;
}

bool xi_mu_linked(const char *hdd, char *img, size_t n)
{
    MuLink l;
    const bool ok = link_read(hdd, &l);
    if (ok && img) {
        snprintf(img, n, "%s", l.img);
    }
    return ok;
}

void xi_mu_unlink(const char *hdd)
{
    char p[1200];
    link_path(hdd, p, sizeof(p));
    SDL_RemovePath(p);
}

bool xi_mu_sync(const char *toml, const char *hdd, XiReport *out)
{
    if (!SDL_CompareAndSwapAtomicInt(&g_running, 0, 1)) {
        return false;
    }
    snprintf(g_hdd, sizeof(g_hdd), "%s", hdd);
    snprintf(g_toml, sizeof(g_toml), "%s", toml ? toml : "");
    MuLink l;
    SDL_PathInfo pi;
    bool did = false;
    if (link_read(hdd, &l) && SDL_GetPathInfo(l.img, &pi) && pi.type == SDL_PATHTYPE_FILE) {
        snprintf(g_img, sizeof(g_img), "%s", l.img);
        int64_t newest = 0;
        const uint64_t fp = unit_fp(&newest);
        const bool img_new = pi.size != l.size || pi.modify_time != l.mtime, unit_new = fp != l.fp;
        if (img_new || unit_new) {
            /* both changed (the last run ended without its copy out): the
             * one written last */
            const bool in = img_new && (!unit_new || pi.modify_time > newest);
            *out = in ? mu_import_link() : mu_export_do();
            if (!in && out->ok) {
                link_write();
            }
            did = true;
        }
    }
    SDL_SetAtomicInt(&g_running, 0);
    return did;
}

static void mu_start(const char *img, const char *toml, const char *hdd, SDL_ThreadFunction fn)
{
    if (!SDL_CompareAndSwapAtomicInt(&g_running, 0, 1)) {
        return;
    }
    snprintf(g_img, sizeof(g_img), "%s", img);
    snprintf(g_toml, sizeof(g_toml), "%s", toml ? toml : "");
    snprintf(g_hdd, sizeof(g_hdd), "%s", hdd);
    SDL_Thread *t = SDL_CreateThread(fn, "memory-unit", NULL);
    if (t) {
        SDL_DetachThread(t);
    } else {
        SDL_SetAtomicInt(&g_running, 0);
    }
}

void xi_start_mu_import(const char *img, const char *toml, const char *hdd)
{
    mu_start(img, toml, hdd, mu_import_thread);
}

void xi_start_mu_export(const char *img, const char *toml, const char *hdd)
{
    mu_start(img, toml, hdd, mu_export_thread);
}

/* ------------------------------------------------------------ Game Vault: xemu's keys */

/* xbased for Game Vault: the console becomes xemu's (Pitfall3D, SamuraiLegion 12-05: every imported profile
 * "damaged", the Insignia account not there). A save is checked with the keys of the console that runs the game,
 * and xbased's were its own (zero title keys, its own HD key), so a copied save was good only where the importer
 * found its signature to re-sign (not PGR2's or Forza's profiles). Now, once Game Vault starts a game here:
 *   - the kernel's title keys are a retail kernel's (OXOS's certificate key, the one Game Vault's xemu uses);
 *   - <hdd>/eeprom.bin is xemu's (its HD key, serial, MAC and online key), xbased's own kept as
 *     eeprom.bin.before-xemu: the saves and the Xbox Live (Insignia) accounts are the same console's;
 *   - the hard disk's config area (its first 512 KiB, the Xbox Live accounts' sectors) is xemu's whenever xemu's
 *     changed (raw-partition0.bin, the kernel's copy of them);
 *   - a game's saves made here before are re-signed from the old keys to these as the game starts (a copy of
 *     them in <data>/saves-before-xemu-keys first), once (gv-keys.txt lists the games done).
 * Saves then go between xemu and xbased as they are. */

#define GV_KEYS_FILE "gv-keys.txt"
#define GV_CONFIG_AREA 0x80000u     /* the kernel's RAW_KEEP: sectors 0-1023 */

static const uint8_t *xb_auth(const Keys *k, int ti)
{
    const bool retail = g_xb_mode >= 0 ? g_xb_mode != 0 : gv_keys_on(g_hdd);
    return retail && ti >= 0 ? k->auth[ti] : k_zero;
}

static bool gv_keys_on(const char *hdd)
{
    char p[1200];
    snprintf(p, sizeof(p), "%s/" GV_KEYS_FILE, hdd);
    SDL_PathInfo pi;
    return hdd[0] && SDL_GetPathInfo(p, &pi) && pi.type == SDL_PATHTYPE_FILE;
}

bool xi_gv_keys_on(const char *hdd)
{
    return hdd && gv_keys_on(hdd);
}

bool xi_gv_cert_key(uint8_t key[16])
{
    const char *base = SDL_GetBasePath();
    char dir[1024];
    snprintf(dir, sizeof(dir), "%soxos", base ? base : "");
    int n = 0;
    char **f = SDL_GlobDirectory(dir, "bios*.bin", 0, &n);
    bool ok = false;
    if (f && n > 0) {
        char p[1300];
        snprintf(p, sizeof(p), "%s/%s", dir, f[0]);
        size_t fn = 0;
        uint8_t *flash = SDL_LoadFile(p, &fn);
        ok = oxos_cert_key(flash, fn, key);
        SDL_free(flash);
    }
    SDL_free(f);
    return ok;
}

static void hex16(const uint8_t k[16], char out[33])
{
    for (int i = 0; i < 16; i++) {
        snprintf(out + 2 * i, 3, "%02x", k[i]);
    }
}

static bool unhex16(const char *s, uint8_t k[16])
{
    for (int i = 0; i < 16; i++) {
        unsigned v;
        if (!isxdigit((unsigned char)s[2 * i]) || !isxdigit((unsigned char)s[2 * i + 1]) || sscanf(s + 2 * i, "%2x", &v) != 1) {
            return false;
        }
        k[i] = (uint8_t)v;
    }
    return true;
}

/* gv-keys.txt: "old <the HD key before xemu's>", "from zero|retail" (the title keys before), "done <title id>"... */
typedef struct GvState {
    uint8_t old_hd[16];
    bool from_retail;
    uint32_t done[1024];
    int ndone;
} GvState;

static bool gv_state_load(const char *hdd, GvState *s)
{
    memset(s, 0, sizeof(*s));
    char p[1200];
    snprintf(p, sizeof(p), "%s/" GV_KEYS_FILE, hdd);
    size_t n = 0;
    char *t = SDL_LoadFile(p, &n);
    if (!t) {
        return false;
    }
    for (char *l = t; l && *l;) {
        char *nl = strchr(l, '\n');
        if (nl) {
            *nl = 0;
        }
        if (!strncmp(l, "old ", 4)) {
            unhex16(l + 4, s->old_hd);
        } else if (!strncmp(l, "from ", 5)) {
            s->from_retail = !strncmp(l + 5, "retail", 6);
        } else if (!strncmp(l, "done ", 5) && s->ndone < 1024) {
            s->done[s->ndone++] = (uint32_t)strtoul(l + 5, NULL, 16);
        }
        l = nl ? nl + 1 : NULL;
    }
    SDL_free(t);
    return true;
}

static bool gv_state_save(const char *hdd, const GvState *s)
{
    char p[1200], hx[33];
    snprintf(p, sizeof(p), "%s/" GV_KEYS_FILE, hdd);
    hex16(s->old_hd, hx);
    size_t cap = 128 + (size_t)s->ndone * 16, o = 0;
    char *t = malloc(cap);
    if (!t) {
        return false;
    }
    o += (size_t)snprintf(t + o, cap - o, "old %s\nfrom %s\n", hx, s->from_retail ? "retail" : "zero");
    for (int i = 0; i < s->ndone; i++) {
        o += (size_t)snprintf(t + o, cap - o, "done %08x\n", s->done[i]);
    }
    const bool ok = SDL_SaveFile(p, t, o);
    free(t);
    return ok;
}

static bool gv_done(const GvState *s, uint32_t id)
{
    for (int i = 0; i < s->ndone; i++) {
        if (s->done[i] == id) {
            return true;
        }
    }
    return false;
}

/* the console's identity in an EEPROM image: its encrypted section and its factory one (HD key, serial, MAC, online
 * key); the user section (language, video...) a run's settings change */
static bool same_console(const uint8_t *a, size_t an, const uint8_t *b, size_t bn)
{
    return a && b && an >= 0x60 && bn >= 0x60 && !memcmp(a, b, 0x60);
}

/* the HD key an image (a file) gives, as the kernel takes it (native_hd_key's) */
static void file_hd_key(const char *path, uint8_t key[16])
{
    static const uint8_t legacy[16] = {'0', '0', '0', '0', '0', '0', '0', '0', '0', '1', 0x00, 0x50, 0xF2, 0x00,
                                       0x00, 0x01};
    size_t n = 0;
    uint8_t *e = SDL_LoadFile(path, &n);
    if (!e || n < 0x46) {
        memcpy(key, legacy, 16);
    } else if (!eeprom_hd_key(e, key)) {
        memcpy(key, e + 0x36, 16);
    }
    SDL_free(e);
}

/* a title's folder in Partition1/<area> (either case), "" when there is none */
static void title_dir(const char *p1, const char *area, uint32_t id, char *out, size_t n)
{
    char ad[1300];
    area_dir(p1, area, ad, sizeof(ad));
    out[0] = 0;
    for (int c = 0; c < 2 && !out[0]; c++) {
        char p[1400];
        snprintf(p, sizeof(p), c ? "%s/%08X" : "%s/%08x", ad, id);
        if (is_dir(p)) {
            snprintf(out, n, "%s", p);
        }
    }
}

/* One title's saves made here before (UDATA and TDATA) re-signed from the old keys to xemu's console's; a copy of
 * them in <data>/saves-before-xemu-keys first. */
static void gv_migrate_title(const char *hdd, const GvState *st, uint32_t id, const char *disc, const uint8_t cert[16],
                             const uint8_t new_hd[16], FILE *log)
{
    char p1[1200];
    snprintf(p1, sizeof(p1), "%s/Partition1", hdd);
    Run *r = calloc(1, sizeof(Run));
    Keys *k = calloc(1, sizeof(Keys));
    if (!r || !k) {
        free(r);
        free(k);
        return;
    }
    static const char *areas[2] = {"UDATA", "TDATA"};
    for (int a = 0; a < 2; a++) {
        char src[1400];
        title_dir(p1, areas[a], id, src, sizeof(src));
        if (!src[0]) {
            continue;
        }
        char bk[1400], rel[64];
        snprintf(bk, sizeof(bk), "%ssaves-before-xemu-keys/%s/%s", cfg_data_dir(), areas[a], base_name(src));
        /* the list's paths are Partition1's ("UDATA/4d53004b/..."): the area's folder as it is named there */
        char ad[1300];
        area_dir(p1, areas[a], ad, sizeof(ad));
        snprintf(rel, sizeof(rel), "%s/%s", base_name(ad), base_name(src));
        SDL_CreateDirectory(bk);
        copy_host_tree(r, src, bk, rel, 0);     /* the copy, and the list of the title's files */
    }
    if (r->failed || !r->nfiles) {
        if (r->failed && log) {
            fprintf(log, "%08x: its saves can't be copied aside (%s): left as they are\n", id, r->err);
        }
        free(r);
        free(k);
        return;
    }
    add_title(r, id);
    memcpy(k->cert, cert, 16);
    k->have_cert = true;
    memcpy(k->src_hd, new_hd, 16);          /* written with: xemu's console's */
    memcpy(k->dst_hd, st->old_hd, 16);      /* found with: the old one's */
    g_disc_n = disc && disc[0] ? xd_disc_titles(disc, g_disc_ids, g_disc_keys, MAX_ONLY) : 0;
    snprintf(g_extra_game, sizeof(g_extra_game), "%s", disc ? disc : "");
    title_keys(r, k);
    r->log = log;
    XiReport rep = {0};
    g_xb_mode = st->from_retail ? 1 : 0;    /* the keys they were signed with */
    resign(r, p1, k, &rep, true);
    g_xb_mode = -1;
    if (log) {
        fprintf(log, "%08x: %d files made here before, %d signatures moved to xemu's console's keys, %d without one "
                     "found%s\n", id, r->nfiles, rep.resigned, rep.unsigned_files, rep.no_key ? " (no key: not its disc)" : "");
    }
    SDL_Log("Game Vault keys: %08x: %d files, %d signatures moved, %d without one found", id, r->nfiles, rep.resigned,
            rep.unsigned_files);
    memset(k, 0, sizeof(*k));
    free(r);
    free(k);
}

/* xemu's Xbox dashboard (SamuraiLegion 12-06: Online › Open the Xbox dashboard said "Not installed" though his
 * xemu disk has it): xbased runs the dashboard from <hdd>/Partition2 (the C: drive as files), never from xemu's
 * image. When xbased has no xboxdash.xbe there, xemu's C: partition is copied in, once (a copy that failed half
 * way leaves no xboxdash.xbe, so the next start tries again). */
#define C_OFFSET 0x8CA80000ull      /* the C: partition (Partition2) on the disk */
#define C_SIZE 0x1F400000ull

/* The blank hard disk image xemu comes with has a stand-in there: an xboxdash.xbe with no signature, alone on C:. It
 * starts nowhere else and has none of the dashboard's files, so a game's Xbox Live update found no font and closed
 * (reports 12-20: Halo 2, and the dashboard itself, on 3 consoles). It was copied in and then kept for good, also
 * after the player had put in a hard disk with the real dashboard. Now it counts as none. */
#define GV_DASH_HEAD 0x200

static bool gv_dash_unsigned(const uint8_t *head)
{
    for (int i = 4; i < 0x104; i++) {
        if (head[i]) {
            return false;
        }
    }
    return true;
}

static void gv_copy_dashboard(const char *hddp, const char *hdd, FILE *log)
{
    char dash[1200], part[1200], from[1200];
    snprintf(part, sizeof(part), "%s/Partition2", hdd);
    snprintf(dash, sizeof(dash), "%s/xboxdash.xbe", part);
    snprintf(from, sizeof(from), "%s/gv-dash-from.bin", hdd);   /* the start of xemu's, as it was last looked at */
    SDL_PathInfo pi;
    bool have = SDL_GetPathInfo(dash, &pi);
    if (have) {
        uint8_t head[GV_DASH_HEAD] = {0};
        SDL_IOStream *io = SDL_IOFromFile(dash, "rb");
        const bool read = io && SDL_ReadIO(io, head, sizeof(head)) == sizeof(head);
        if (io) {
            SDL_CloseIO(io);
        }
        int files = 0;
        char **list = read && gv_dash_unsigned(head) ? SDL_GlobDirectory(part, NULL, 0, &files) : NULL;
        const bool alone = list && files == 1;
        SDL_free(list);
        if (alone && SDL_RemovePath(dash)) {
            have = false;
            SDL_Log("Game Vault: the blank hard disk's stand-in dashboard taken out");
            if (log) {
                fprintf(log, "the blank hard disk's stand-in for the dashboard (no signature, alone on C:) taken out\n");
            }
        }
    }
    Run *r = calloc(1, sizeof(Run));
    if (!r) {
        return;
    }
    Disk d;
    memset(&d, 0, sizeof(d));
    bool has = false;
    if (disk_open(&d, hddp) && d.size >= C_OFFSET + C_SIZE && fatx_open(&r->fx, &d, C_OFFSET, C_SIZE, 512)) {
        int n = 0;
        FxEntry *e = fatx_list(&r->fx, r->fx.root, &n);
        uint8_t *head = calloc(1, r->fx.csize > GV_DASH_HEAD ? r->fx.csize : GV_DASH_HEAD);
        for (int i = 0; e && head && i < n; i++) {
            if (!(e[i].attr & 0x10) && !SDL_strcasecmp(e[i].name, "xboxdash.xbe")) {
                has = e[i].size > GV_DASH_HEAD && fatx_cluster(&r->fx, e[i].first, head) &&
                      !(n == 1 && gv_dash_unsigned(head));
            }
        }
        free(e);
        /* one here already: xemu's only when its own has changed since (another hard disk put in, or updated there).
         * One updated here by a game stays: xemu's is then as it was. */
        size_t fn = 0;
        uint8_t *was = has ? SDL_LoadFile(from, &fn) : NULL;
        const bool changed = was && fn == GV_DASH_HEAD && memcmp(was, head, GV_DASH_HEAD);
        if (has && (!was || changed)) {
            SDL_SaveFile(from, head, GV_DASH_HEAD);
        }
        SDL_free(was);
        free(head);
        if (have && !changed) {
            /* kept */
        } else if (has) {
            copy_tree(r, r->fx.root, part, "C:", 0);
            if (r->failed) {
                SDL_RemovePath(dash);
            }
            if (log) {
                fprintf(log, "xemu's Xbox dashboard (its C: drive, %d files) %s%s\n", r->nfiles,
                        r->failed ? "NOT copied: " : "copied in", r->failed ? r->err : "");
            }
            SDL_Log("Game Vault: xemu's Xbox dashboard %s (%d files)", r->failed ? "not copied" : "copied in", r->nfiles);
        } else if (log) {
            fprintf(log, "xemu's hard disk has no Xbox dashboard (no xboxdash.xbe on C:)\n");
        }
    } else if (log) {
        fprintf(log, "xemu's hard disk (%s): no C: drive read, the dashboard not brought in\n", hddp);
    }
    free(r->fx.fat);
    disk_close(&d);
    free(r);
}

static void xn_log_state(const char *hdd, const char *hddp, const uint8_t *xemu, const char *err, bool eeprom_ok);

void xi_gv_prepare(const char *tomlp, const char *hdd, const uint32_t *ids, int n, const char *disc)
{
    uint8_t cert[16];
    if (!xi_gv_cert_key(cert)) {
        SDL_Log("Game Vault keys: no OXOS certificate key in the package: xbased keeps its own keys");
        return;
    }
    size_t tn = 0;
    char *toml = tomlp && tomlp[0] ? SDL_LoadFile(tomlp, &tn) : NULL;
    char eep[1100] = "", hddp[1100] = "";
    if (toml) {
        toml_value(toml, "eeprom_path", eep, sizeof(eep));
        toml_value(toml, "hdd_path", hddp, sizeof(hddp));
    }
    SDL_free(toml);
    char lp[1200];
    snprintf(lp, sizeof(lp), "%sgv_keys.log", cfg_data_dir());
    FILE *log = fopen(lp, "a");
    if (log) {
        const time_t now = time(NULL);
        fprintf(log, "---- %s", ctime(&now));
    }
    snprintf(g_hdd, sizeof(g_hdd), "%s", hdd);
    GvState *st = calloc(1, sizeof(GvState));
    if (!st) {
        if (log) {
            fclose(log);
        }
        return;
    }
    const bool had = gv_state_load(hdd, st);
    bool changed = false;
    /* 1. xemu's console: its EEPROM */
    char ours[1200];
    snprintf(ours, sizeof(ours), "%s/eeprom.bin", hdd);
    size_t xn = 0, on = 0;
    uint8_t *xe = eep[0] ? SDL_LoadFile(eep, &xn) : NULL;
    uint8_t *oe = SDL_LoadFile(ours, &on);
    uint8_t xhd[16];
    const bool xemu_ok = xe && xn == 256 && eeprom_hd_key(xe, xhd);
    if (xemu_ok && !same_console(xe, xn, oe, on)) {
        file_hd_key(ours, st->old_hd);      /* the keys this console's saves have now */
        st->from_retail = had;
        st->ndone = 0;
        char keep[1300];
        snprintf(keep, sizeof(keep), "%s/eeprom.bin.before-xemu", hdd);
        SDL_PathInfo pi;
        if (oe && !SDL_GetPathInfo(keep, &pi)) {
            SDL_SaveFile(keep, oe, on);
        }
        if (SDL_SaveFile(ours, xe, xn)) {
            changed = true;
            /* the app's language and video settings stay this console's (console_cfg.c: an EEPROM without its record
             * takes the settings, written into its user section; the identity, 0x00-0x5F, is not touched) */
            char sync[1300];
            snprintf(sync, sizeof(sync), "%s/eeprom.sync", hdd);
            SDL_RemovePath(sync);
            if (log) {
                fprintf(log, "this console is now xemu's (%s); its own EEPROM kept as eeprom.bin.before-xemu\n", eep);
            }
            SDL_Log("Game Vault keys: the console is xemu's now (its EEPROM)");
        }
    } else if (!had) {
        /* no xemu EEPROM to take: the retail title keys alone, the HD key this one's */
        file_hd_key(ours, st->old_hd);
        st->from_retail = false;
        changed = true;
        if (log) {
            fprintf(log, "retail title keys, this console's own EEPROM (%s)\n", xemu_ok ? "already xemu's" : "no xemu EEPROM");
        }
    }
    SDL_free(oe);
    if (changed) {
        gv_state_save(hdd, st);
    }
    /* 2. the Xbox Live accounts: xemu's config area, when it changed */
    if (xemu_ok && hddp[0]) {
        Disk d;
        memset(&d, 0, sizeof(d));
        uint8_t *area = malloc(GV_CONFIG_AREA);
        const bool area_ok = area && disk_open(&d, hddp) && disk_read(&d, 0, area, GV_CONFIG_AREA);
        if (area_ok) {
            char last[1200], raw[1200];
            snprintf(last, sizeof(last), "%s/gv-xemu-config.bin", hdd);
            snprintf(raw, sizeof(raw), "%s/raw-partition0.bin", hdd);
            size_t ln = 0;
            uint8_t *prev = SDL_LoadFile(last, &ln);
            if (!prev || ln != GV_CONFIG_AREA || memcmp(prev, area, GV_CONFIG_AREA)) {
                size_t rn = 0;
                uint8_t *cur = SDL_LoadFile(raw, &rn);
                if (cur) {
                    char keep[1300];
                    snprintf(keep, sizeof(keep), "%s/raw-partition0.bin.old", hdd);
                    SDL_SaveFile(keep, cur, rn);
                }
                SDL_free(cur);
                if (SDL_SaveFile(raw, area, GV_CONFIG_AREA)) {
                    SDL_SaveFile(last, area, GV_CONFIG_AREA);
                    /* its accounts are of the network xemu last set up (xemu's xnet_now.txt): this disk's note too
                     * (xi_gv_xnet) */
                    char xn[1200], ours[1200];
                    snprintf(xn, sizeof(xn), "%s", eep);
                    char *cut = strrchr(xn, '\\'), *cut2 = strrchr(xn, '/');
                    if (cut2 > cut) {
                        cut = cut2;
                    }
                    if (cut) {
                        snprintf(cut + 1, sizeof(xn) - (size_t)(cut + 1 - xn), "%s",
                                 strstr(hddp, "_free") ? "xnet_now_free.txt" : "xnet_now.txt");
                        size_t nn = 0;
                        char *now = SDL_LoadFile(xn, &nn);
                        snprintf(ours, sizeof(ours), "%s/xnet_now.txt", hdd);
                        const bool xbl = now && strstr(now, "xbl");
                        SDL_SaveFile(ours, xbl ? "xbl" : "insignia", xbl ? 3 : 8);
                        SDL_free(now);
                    }
                    if (log) {
                        fprintf(log, "xemu's Xbox Live accounts (its hard disk's config area) brought in\n");
                    }
                    SDL_Log("Game Vault keys: xemu's config area (Xbox Live accounts) brought in");
                }
            }
            SDL_free(prev);
        } else if (log) {
            fprintf(log, "xemu's hard disk (%s) can't be read: the accounts not brought in\n", hddp);
        }
        xn_log_state(hdd, hddp, area_ok ? area : NULL, d.err, true);
        disk_close(&d);
        free(area);
    } else {
        xn_log_state(hdd, hddp, NULL, hddp[0] ? "" : "Game Vault named no xemu hard disk", xemu_ok);
    }
    /* 2b. xemu's Xbox dashboard, when xbased has none */
    if (hddp[0]) {
        gv_copy_dashboard(hddp, hdd, log);
    }
    SDL_free(xe);
    if (log && disc && disc[0]) {
        /* the key the kernel will give the game (its "signs as a retail console" line shows the same two bytes) */
        XdGame g;
        if (xd_read_game(disc, &g) && g.has_keys) {
            uint8_t mac[20];
            hmac(cert, 16, g.sig_key, 16, mac);
            fprintf(log, "%08X: its key %02x%02x...\n", g.title_id, mac[0], mac[1]);
        }
        xd_free_game(&g);
    }
    /* 3. this disc's games' saves made here before */
    uint8_t new_hd[16];
    file_hd_key(ours, new_hd);
    bool save = false;
    for (int i = 0; i < n; i++) {
        if (gv_done(st, ids[i])) {
            continue;
        }
        if (memcmp(new_hd, st->old_hd, 16) || !st->from_retail) {
            gv_migrate_title(hdd, st, ids[i], disc, cert, new_hd, log);
        }
        if (st->ndone < 1024) {
            st->done[st->ndone++] = ids[i];
            save = true;
        }
    }
    if (save) {
        gv_state_save(hdd, st);
    }
    memset(cert, 0, sizeof(cert));
    free(st);
    if (log) {
        fclose(log);
    }
}

/* ---- Game Vault: the Xbox Live network a game plays on (Insignia or XB Online) ----
 * Game Vault's link says xnet=insignia or xnet=xbl (XB Online, xb.live). Each network has its own accounts in the
 * hard disk's config area (sectors 8..15: 8 the network settings, kept; 9 the console's machine account, 10..15 the
 * gamertags), here raw-partition0.bin. Before the Xbox starts, the sectors of the network last used are kept in
 * that network's file in the hard disk folder (xnet_insignia.bin / xnet_xbl.bin) and the wanted network's put in:
 * Insignia's back byte for byte (its records are signed by Insignia and cannot be made again), XB Online's made from
 * the account Game Vault signed in with (xbo_account.txt next to xemu's EEPROM: gamertag, xuid, user_key,
 * machine_key, serial). native/net/nat.c then sends the Xbox's Live lookups to XB Online's resolver. As Game Vault's
 * xemu does (its ui/xemu.c, the same records); they follow xbl-online (https://github.com/x11x00x00x/xbl-online,
 * MIT License, Copyright (c) 2026 x11x00x00x), the library xb.live publishes for this. */
#define XN_LBA 8
#define XN_COUNT 8
#define XN_SEC 512
#define XN_DATA 492

static void xn_st32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24);
}

static uint32_t xn_ld32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void xn_hmac(const uint8_t *key, size_t klen, const void *data, size_t dlen, uint8_t out[20])
{
    nc_hmac_sha1(key, klen, data, dlen, NULL, 0, out);
}

/* the account key is kept 3DES-CBC wrapped under a key made from the hard disk key */
static void xn_wrap(const uint8_t hd[16], uint8_t key[16], const uint8_t iv[8])
{
    static const uint8_t m1[16] = {0x2B, 0xB8, 0xD9, 0xEF, 0xD2, 0x04, 0x6D, 0x9D,
                                   0x1F, 0x39, 0xB1, 0x5B, 0x46, 0x58, 0x01, 0xD7};
    static const uint8_t m2[16] = {0x1E, 0x05, 0xD7, 0x3A, 0xA4, 0x20, 0x6A, 0x7B,
                                   0xA0, 0x5B, 0xCD, 0xDF, 0xAD, 0x26, 0xD3, 0xDE};
    uint8_t d1[20], d2[20], des[24];
    xn_hmac(m1, 16, hd, 16, d1);
    xn_hmac(m2, 16, hd, 16, d2);
    memcpy(des, d1, 4);
    memcpy(des + 4, d2, 20);
    nc_des_parity(des, sizeof(des));
    NcDes k[3];
    for (int i = 0; i < 3; i++) {
        nc_des_key(&k[i], des + 8 * i);
    }
    uint8_t prev[8];
    memcpy(prev, iv, 8);
    for (int b = 0; b < 2; b++) {   /* CBC */
        uint8_t blk[8];
        for (int i = 0; i < 8; i++) {
            blk[i] = key[8 * b + i] ^ prev[i];
        }
        nc_des3_block(k, key + 8 * b, blk, true);
        memcpy(prev, key + 8 * b, 8);
    }
}

static uint32_t xn_checksum(const uint8_t *b, uint32_t count)
{
    uint32_t eax = 0, ebx = 0;
    for (uint32_t i = 0; i < count / 4; i++) {
        uint64_t t = (uint64_t)eax + xn_ld32(b + i * 4);
        eax = (uint32_t)t;
        if (t >> 32) {
            ebx++;
        }
    }
    uint64_t t = (uint64_t)eax + ebx;
    eax = (uint32_t)t;
    if (t >> 32) {
        eax++;
    }
    return eax;
}

static void xn_sector(uint8_t *sec, const uint8_t *data, size_t len)
{
    memset(sec, 0, XN_SEC);
    xn_st32(sec, 0x79132568);
    xn_st32(sec + 4, 1);
    xn_st32(sec + 8, 1);
    if (data) {
        memcpy(sec + 12, data, len < XN_DATA ? len : XN_DATA);
    }
    xn_st32(sec + 0x1FC, 0xAA550000);
    xn_st32(sec + 0x1F8, ~xn_checksum(sec, XN_SEC));
}

static uint32_t xn_time(void)
{
    const uint64_t base = 0x01BF5C72FEFB6A60ULL;
    uint64_t ft = ((uint64_t)time(NULL) + 11644473600ULL) * 10000000ULL;
    if (ft < base) {
        return 1;
    }
    uint64_t ticks = (ft - base) / 20000000ULL;
    return ticks > 0xFFFFFFFFu ? 0xFFFFFFFFu : (ticks ? (uint32_t)ticks : 1);
}

/* the 108-byte stored account: HMAC (hard disk key) over the key in the clear, then the key wrapped */
static void xn_rec108(uint8_t rec[120], uint64_t xuid, const char *name, const uint8_t hd[16], const uint8_t key[16],
                      const uint8_t iv[8], bool stamp)
{
    uint8_t digest[20];
    memset(rec, 0, 120);
    for (int i = 0; i < 8; i++) {
        rec[i] = (uint8_t)(xuid >> (8 * i));
    }
    size_t nl = strlen(name);
    memcpy(rec + 0x0C, name, nl < 16 ? nl : 16);
    memcpy(rec + 0x24, "xb.live", 7);
    memcpy(rec + 0x38, "passport.net", 12);
    memcpy(rec + 0x50, key, 16);
    xn_st32(rec + 0x60, stamp ? xn_time() : 0);   /* the machine account's stays zero */
    xn_hmac(hd, 16, rec, 0x64, digest);
    memcpy(rec + 0x64, digest, 8);
    xn_wrap(hd, rec + 0x50, iv);
}

static bool xn_hex(const char *s, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int v[2];
        for (int j = 0; j < 2; j++) {
            char c = s[2 * i + j];
            v[j] = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (v[j] < 0) {
                return false;
            }
        }
        out[i] = (uint8_t)(v[0] << 4 | v[1]);
    }
    s += 2 * n;
    return !*s || *s == '\r' || *s == '\n' || *s == ' ';
}

/* a "key=value" line's value (to the line's end, no spaces kept), "" when missing */
static void xn_field(const char *text, const char *key, char *out, size_t cap)
{
    out[0] = 0;
    size_t kl = strlen(key);
    for (const char *p = text; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            p += kl + 1;
            size_t n = 0;
            while (p[n] && p[n] != '\r' && p[n] != '\n' && n + 1 < cap) {
                out[n] = p[n];
                n++;
            }
            while (n && out[n - 1] == ' ') {
                n--;
            }
            out[n] = 0;
            return;
        }
    }
}

/* XB Online's sectors 9..15 for the account Game Vault signed in with; false (and why) when it can't be done */
static bool xn_build_xbl(uint8_t *secs, const char *acct, const char *eep_ours, const char **why)
{
    size_t an = 0, en = 0;
    char *text = SDL_LoadFile(acct, &an);
    if (!text) {
        *why = "no XB Online account yet (sign in in Game Vault)";
        return false;
    }
    char gamertag[40], xs[40], mxs[40], uk[80], mk[80], serial[40];
    xn_field(text, "gamertag", gamertag, sizeof(gamertag));
    xn_field(text, "xuid", xs, sizeof(xs));
    xn_field(text, "machine_xuid", mxs, sizeof(mxs));
    xn_field(text, "user_key", uk, sizeof(uk));
    xn_field(text, "machine_key", mk, sizeof(mk));
    xn_field(text, "serial", serial, sizeof(serial));
    SDL_free(text);
    gamertag[16] = 0;
    uint8_t user_key[16], machine_key[16], hd[16];
    const uint64_t xuid = strtoull(xs, NULL, 16), machine_xuid = strtoull(mxs, NULL, 16);
    const bool has_user = strlen(uk) == 32 && xn_hex(uk, user_key, 16);
    const bool has_machine = strlen(mk) == 32 && xn_hex(mk, machine_key, 16);
    if (!gamertag[0] || !xuid || !has_user) {
        *why = "the XB Online account file is incomplete";
        return false;
    }
    /* the account belongs to the console it was registered for: this EEPROM's serial and hard disk key (xemu's,
     * which xi_gv_prepare made this console's) */
    uint8_t *ee = SDL_LoadFile(eep_ours, &en);
    if (!ee || en != 256 || !eeprom_hd_key(ee, hd)) {
        SDL_free(ee);
        *why = "the EEPROM could not be read";
        return false;
    }
    if (serial[0] && (strlen(serial) != 12 || memcmp(serial, ee + 0x34, 12))) {
        SDL_free(ee);
        *why = "the XB Online account was made for another console (sign in again in Game Vault)";
        return false;
    }
    memcpy(serial, ee + 0x34, 12);
    serial[12] = 0;
    SDL_free(ee);

    uint8_t data[XN_DATA], rec[120], handle[8], digest[20], seed[32];
    size_t n = 0;
    for (int i = 0; i < 8; i++) {
        seed[n++] = (uint8_t)(xuid >> (8 * i));
    }
    for (int i = 0; gamertag[i] && n < sizeof(seed); i++) {
        seed[n++] = (uint8_t)gamertag[i];
    }
    xn_hmac(hd, 16, seed, n, digest);
    memcpy(handle, digest, 8);
    if (!handle[0] && !handle[1] && !handle[2] && !handle[3]) {
        handle[0] = 1;
    }
    /* 9: the console's machine account SN.<serial> */
    if (has_machine && machine_xuid) {
        static const uint8_t iv[8] = {0x7B, 0x35, 0xA8, 0xB7, 0x27, 0xED, 0x43, 0x7A};
        char sn[16];
        snprintf(sn, sizeof(sn), "SN.%s", serial);
        xn_rec108(rec, machine_xuid, sn, hd, machine_key, iv, false);
        xn_sector(secs + 1 * XN_SEC, rec, 108);
    } else {
        memset(secs + 1 * XN_SEC, 0, XN_SEC);
    }
    /* 10: empty (no header), as on a console whose dashboard set up the account: games find the account through
     * the index (11) and its slot (12) */
    memset(secs + 2 * XN_SEC, 0, XN_SEC);
    /* 11: the index (one slot and its handle) */
    memset(data, 0, sizeof(data));
    xn_st32(data, 1);
    memcpy(data + 4, handle, 8);
    xn_sector(secs + 3 * XN_SEC, data, sizeof(data));
    /* 12: the stored account games list; 13..15 empty */
    xn_rec108(rec, xuid, gamertag, hd, user_key, handle, true);
    xn_sector(secs + 4 * XN_SEC, rec, 108);
    memset(secs + 5 * XN_SEC, 0, (XN_COUNT - 5) * XN_SEC);
    return true;
}

/* sectors 9..15 hold any account (a begin signature and some data) */
static bool xn_has_accounts(const uint8_t *secs)
{
    for (int i = 1; i < XN_COUNT; i++) {
        const uint8_t *s = secs + i * XN_SEC;
        if (xn_ld32(s) != 0x79132568) {
            continue;
        }
        for (int j = 12; j < 12 + XN_DATA; j++) {
            if (s[j]) {
                return true;
            }
        }
    }
    return false;
}

static int xn_count(const uint8_t *secs)
{
    int n = 0;
    for (int i = 1; i < XN_COUNT; i++) {
        const uint8_t *s = secs + i * XN_SEC;
        bool any = false;
        for (int j = 12; xn_ld32(s) == 0x79132568 && j < 12 + XN_DATA; j++) {
            any |= s[j] != 0;
        }
        n += any;
    }
    return n;
}

/* how the copy of xemu's accounts went, in the run's own log (the one players send): counts only, no names or keys */
static void xn_log_state(const char *hdd, const char *hddp, const uint8_t *xemu, const char *err, bool eeprom_ok)
{
    char p[1200];
    size_t n = 0;
    snprintf(p, sizeof(p), "%s/raw-partition0.bin", hdd);
    uint8_t *raw = SDL_LoadFile(p, &n);
    const size_t need = (size_t)(XN_LBA + XN_COUNT) * XN_SEC;
    const uint8_t *ours = raw && n >= need ? raw + XN_LBA * XN_SEC : NULL;
    const uint8_t *theirs = xemu ? xemu + XN_LBA * XN_SEC : NULL;
    nc_log("xbased-app", "Game Vault accounts: xemu's console %s; xemu's hard disk %s%s%s (%s)",
           eeprom_ok ? "taken" : "NOT taken (its EEPROM can't be read)", theirs ? "read" : "NOT read",
           !theirs && err && err[0] ? ": " : "", !theirs && err ? err : "", hddp);
    nc_log("xbased-app", "Game Vault accounts: %d account records in xemu, %d here, %s", theirs ? xn_count(theirs) : -1,
           ours ? xn_count(ours) : -1, !ours || !theirs ? "not compared"
           : memcmp(ours + XN_SEC, theirs + XN_SEC, (XN_COUNT - 1) * XN_SEC) ? "DIFFERENT" : "the same");
    SDL_free(raw);
}

/* 1 Insignia / 2 XB Online, from a network note ("insignia" / "xbl"); a disk from before: Insignia's */
static int xn_now(const char *path)
{
    size_t n = 0;
    char *t = SDL_LoadFile(path, &n);
    const int now = t && strstr(t, "xbl") ? 2 : 1;
    SDL_free(t);
    return now;
}

static void xn_path(char *out, size_t cap, const char *dir, const char *name)
{
    snprintf(out, cap, "%s/%s", dir, name);
}

/* xemu's folder (its EEPROM's) and whether its disk is the free BIOS's (its network notes are then _free) */
static bool xn_xemu_dir(const char *tomlp, char *dir, size_t cap, bool *free_bios)
{
    size_t tn = 0;
    char *toml = tomlp && tomlp[0] ? SDL_LoadFile(tomlp, &tn) : NULL;
    char eep[1100] = "", hddp[1100] = "";
    if (toml) {
        toml_value(toml, "eeprom_path", eep, sizeof(eep));
        toml_value(toml, "hdd_path", hddp, sizeof(hddp));
    }
    SDL_free(toml);
    char *cut = strrchr(eep, '\\');
    char *cut2 = strrchr(eep, '/');
    if (cut2 > cut) {
        cut = cut2;
    }
    if (!cut) {
        return false;
    }
    *cut = 0;
    snprintf(dir, cap, "%s", eep);
    *free_bios = strstr(hddp, "_free") != NULL;
    return true;
}

/* want: 1 Insignia, 2 XB Online. The Xbox not started yet. False: the network left as it is (nat.c then sends
 * nothing to XB Online) */
bool xi_gv_xnet(const char *tomlp, const char *hdd, int want, const char **why)
{
    *why = "";
    char xdir[1100], raw[1200], ours_now[1200], snap_now[1200], acct[1200], eep_ours[1200], first[1200];
    bool free_bios = false;
    if (!xn_xemu_dir(tomlp, xdir, sizeof(xdir), &free_bios)) {
        *why = "no xemu folder from Game Vault";
        return false;
    }
    xn_path(raw, sizeof(raw), hdd, "raw-partition0.bin");
    xn_path(ours_now, sizeof(ours_now), hdd, "xnet_now.txt");
    xn_path(acct, sizeof(acct), xdir, "xbo_account.txt");
    xn_path(eep_ours, sizeof(eep_ours), hdd, "eeprom.bin");
    size_t rn = 0;
    uint8_t *area = SDL_LoadFile(raw, &rn);
    if (!area || rn < (XN_LBA + XN_COUNT) * XN_SEC) {
        /* no config area yet (a new disk): its sectors start empty */
        uint8_t *grown = realloc(area, (XN_LBA + XN_COUNT) * XN_SEC);
        if (!grown) {
            SDL_free(area);
            *why = "no memory";
            return false;
        }
        memset(grown + (area ? rn : 0), 0, (XN_LBA + XN_COUNT) * XN_SEC - (area ? rn : 0));
        area = grown;
        rn = (XN_LBA + XN_COUNT) * XN_SEC;
    }
    uint8_t *cur = area + XN_LBA * XN_SEC;
    const int now = xn_now(ours_now);
    xn_path(snap_now, sizeof(snap_now), hdd, now == 2 ? "xnet_xbl.bin" : "xnet_insignia.bin");
    xn_path(first, sizeof(first), hdd, "xnet_before.bin");
    if (!SDL_GetPathInfo(first, NULL)) {   /* the way back if anything goes wrong: never written again */
        SDL_SaveFile(first, cur, XN_COUNT * XN_SEC);
    }
    SDL_PathInfo pa, pm;
    const bool account_newer = SDL_GetPathInfo(acct, &pa) && (!SDL_GetPathInfo(ours_now, &pm) || pa.modify_time >= pm.modify_time);
    if (want != now) {
        /* keep the network being left; an empty disk never replaces a copy that has accounts */
        size_t on = 0;
        uint8_t *old = SDL_LoadFile(snap_now, &on);
        const bool keep_old = old && on == XN_COUNT * XN_SEC && xn_has_accounts(old) && !xn_has_accounts(cur);
        SDL_free(old);
        if (!keep_old) {
            SDL_SaveFile(snap_now, cur, XN_COUNT * XN_SEC);
        }
    }
    uint8_t next[XN_COUNT * XN_SEC];
    memcpy(next, cur, sizeof(next));
    bool write = false, ok = true;
    if (want == 1 && want != now) {
        /* Insignia's own copy here, else xemu's (made by Game Vault's xemu when it switched) */
        char snap[1200];
        size_t sn = 0;
        xn_path(snap, sizeof(snap), hdd, "xnet_insignia.bin");
        uint8_t *saved = SDL_LoadFile(snap, &sn);
        if (!saved || sn != XN_COUNT * XN_SEC) {
            SDL_free(saved);
            xn_path(snap, sizeof(snap), xdir, free_bios ? "xnet_insignia_free.bin" : "xnet_insignia.bin");
            saved = SDL_LoadFile(snap, &sn);
        }
        if (saved && sn == XN_COUNT * XN_SEC) {
            memcpy(next + XN_SEC, saved + XN_SEC, (XN_COUNT - 1) * XN_SEC);   /* byte for byte */
            write = true;
        }
        SDL_free(saved);
    } else if (want == 2 && (want != now || account_newer)) {
        if (xn_build_xbl(next, acct, eep_ours, why)) {
            write = true;
        } else {
            ok = false;
        }
    }
    if (ok && write) {
        memcpy(cur, next, sizeof(next));
        if (!SDL_SaveFile(raw, area, rn)) {
            *why = "the account sectors could not be written";
            ok = false;
        }
    }
    if (ok) {
        SDL_SaveFile(ours_now, want == 2 ? "xbl" : "insignia", want == 2 ? 3 : 8);
        if (!write) {
            *why = "accounts already in place";
        } else {
            *why = "accounts switched";
        }
    }
    SDL_free(area);
    return ok;
}
