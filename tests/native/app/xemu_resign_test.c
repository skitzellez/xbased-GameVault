/*
 * The xemu importer's re-signing (native/app/ui/xemu_import.c resign) on
 * saves laid out as games make them, signed with a stand-in for xemu's title
 * key: every signature must come out xbased's (the zero title key), the ones
 * covering others after them.
 *
 *   EA ("20CM", #646): the header [0, 56) signed at 56; in it at 0x10 the
 *   signature of the 192-byte block after it, at 0x24 that of the data
 *   after that (their sizes at 8 and 12).
 *   Conker: [0, 12) at 12, then [0, end - 20) at the end.
 *   Neversoft (#646): the whole file signed at 0, that place zeros while
 *   it's signed. Buffy the Vampire Slayer (#320) the same at 16.
 *   Dead or Alive 2 Ultimate (#23): its profile encrypted under the MAC
 *   address of the console it was made on, signed at 0 over the rest and
 *   locked to that console; it comes out encrypted for this one's.
 *   Scarface (#646): 8 KiB blocks, each its data and its signature.
 *   007 Nightfire (#806): at 9, over [29, end).
 *   Serious Sam II (#646): [0, 12) at 12, then blocks of the size at 4, each
 *   with its signature after it.
 *   Places none of the finders knows (#646): NASCAR Thunder 2004's, one at 13
 *   over what follows it but the last 20 bytes, those the signature of the
 *   first and what it covers; and one like Spy vs Spy's, at 4 over part of the rest.
 *   A header's alone, under one that isn't found: the file as it was, for the
 *   kernel to accept (save_sig_test.c).
 * And the folder import with no BIOS: the retail key (a stand-in here), and
 * the note of each title brought in; and a memory unit's image made and
 * brought in, with names hosts don't take as they are (host_name.h). */
#include "native/app/ui/xemu_import.c"

#include <stdio.h>
#include <unistd.h>

/* the library and settings the importer links to: one game (4d530053) when
 * g_lib, its signature key k_title; the retail key a stand-in (k_cert) */
static bool g_lib;
static LibGame g_game;
static const uint8_t k_title[16] = {0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f, 0x50};
static const uint8_t k_cert[16] = {0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xcb, 0xcc, 0xcd, 0xce, 0xcf, 0xc0};
int lib_count(void) { return g_lib ? 1 : 0; }
LibGame *lib_get(int i) { g_game.g.title_id = 0x4d530053; return g_lib && i == 0 ? &g_game : NULL; }
bool xd_read_game(const char *path, XdGame *g)
{
    (void)path;
    memset(g, 0, sizeof(*g));
    g->title_id = 0x4d530053;
    g->has_keys = true;
    memcpy(g->sig_key, k_title, 16);
    return g_lib;
}
void xd_free_game(XdGame *g) { (void)g; }
const char *cfg_data_dir(void) { return "./"; }
void nc_cert_hmac(const uint8_t *data, size_t len, uint8_t out[20]) { nc_hmac_sha1(k_cert, 16, data, len, NULL, 0, out); }
/* the last title noted, with the console's key or not */
static struct { int n; uint32_t title; bool title_key, console; uint8_t hd[16]; char hdd[300]; } g_noted;
bool nc_save_sig_note(const char *hdd, uint32_t title_id, const uint8_t *title_key, const uint8_t *hd)
{
    g_noted.n++;
    g_noted.title = title_id;
    g_noted.title_key = title_key != NULL;
    g_noted.console = hd != NULL;
    if (hd) {
        memcpy(g_noted.hd, hd, 16);
    }
    snprintf(g_noted.hdd, sizeof(g_noted.hdd), "%s", hdd);
    return true;
}

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const uint8_t k_xemu[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xf0, 0x0f};

static void put_sig(uint8_t *d, uint32_t at, const uint8_t key[16], uint32_t a, uint32_t b)
{
    hmac(key, 16, d + a, b - a, d + at);
}

static bool sig_ok(const uint8_t *d, uint32_t at, const uint8_t key[16], uint32_t a, uint32_t b)
{
    uint8_t s[20];
    hmac(key, 16, d + a, b - a, s);
    return !memcmp(d + at, s, 20);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24);
}

static void save(const char *path, const uint8_t *d, size_t n)
{
    FILE *f = fopen(path, "wb");
    fwrite(d, 1, n, f);
    fclose(f);
}

/* a date long gone (13 November 2004), and a path's */
#define DATE ((time_t)1100304000)
static time_t date_at(const char *path)
{
    SDL_PathInfo pi;
    return SDL_GetPathInfo(path, &pi) ? date_of(&pi) : 0;
}

static uint8_t *read_all(const char *path, size_t *n)
{
    return SDL_LoadFile(path, n);
}

static Run g_run;
static Keys g_keys;

/* DOA2U's profile encryption as the game does it (native/kernel/save_mac.c):
 * Blowfish under the twister's first 14 words, then XOR with the next ones. */
static void doa2u_crypt(uint8_t *body, size_t len, uint32_t seed, const uint8_t mac[6], bool enc)
{
    static NcMt mt;
    static NcBlowfish bf;
    const uint32_t key[3] = {seed, mac[0] | (uint32_t)mac[1] << 8 | (uint32_t)mac[2] << 16 | (uint32_t)mac[3] << 24,
                             mac[4] | (uint32_t)mac[5] << 8};
    nc_mt_seed(&mt, key, 3);
    uint8_t bk[56];
    for (int i = 0; i < 14; i++) {
        wr32(bk + 4 * i, nc_mt_next(&mt));
    }
    nc_bf_key(&bf, bk, sizeof(bk));
    for (int pass = 0; pass < 2; pass++) {
        if ((pass == 0) != enc) {
            for (size_t i = 0; i < len; i += 4) {
                const uint32_t v = (body[i] | (uint32_t)body[i + 1] << 8 | (uint32_t)body[i + 2] << 16 |
                                    (uint32_t)body[i + 3] << 24) ^ nc_mt_next(&mt);
                wr32(body + i, v);
            }
            continue;
        }
        for (size_t i = 0; i < len; i += 8) {
            uint32_t l = body[i] | (uint32_t)body[i + 1] << 8 | (uint32_t)body[i + 2] << 16 | (uint32_t)body[i + 3] << 24;
            uint32_t r = body[i + 4] | (uint32_t)body[i + 5] << 8 | (uint32_t)body[i + 6] << 16 |
                         (uint32_t)body[i + 7] << 24;
            if (enc) {
                nc_bf_encrypt(&bf, &l, &r);
            } else {
                nc_bf_decrypt(&bf, &l, &r);
            }
            wr32(body + i, l);
            wr32(body + i + 4, r);
        }
    }
}

static void run_resign_keys(const char *root, const char *rel, uint32_t title, bool keep_keys)
{
    memset(&g_run, 0, sizeof(g_run));
    if (!keep_keys) {
        memset(&g_keys, 0, sizeof(g_keys));
    }
    snprintf(g_run.files[0], sizeof(g_run.files[0]), "%s", rel);
    g_run.nfiles = 1;
    g_run.titles[0] = title;
    g_run.ntitles = 1;
    g_keys.n = 1;
    g_keys.ids[0] = title;
    memcpy(g_keys.auth[0], k_xemu, 16);
    g_keys.have[0] = true;
    XiReport rep = {0};
    resign(&g_run, root, &g_keys, &rep, false);
}

static void run_resign(const char *root, const char *rel, uint32_t title)
{
    run_resign_keys(root, rel, title, false);
}

int main(void)
{
    char dir[256];
    if (getenv("TMP") && chdir(getenv("TMP")) != 0) {     /* (the files where the tests keep theirs) */
        return 1;
    }
    SDL_CreateDirectory("resign_test/UDATA/45410049/11C90F515484");
    SDL_CreateDirectory("resign_test/UDATA/4d530004/000000000001");
    SDL_CreateDirectory("resign_test/UDATA/41560049/300FAEFDBE90");
    SDL_CreateDirectory("resign_test/UDATA/54430006/00005149200B");
    snprintf(dir, sizeof(dir), "resign_test");

    /* EA: 20764 bytes, a 192-byte block at 76 and 20496 bytes of data at 268 */
    {
        const uint32_t n = 20764;
        uint8_t *d = calloc(1, n);
        memcpy(d, "20CM", 4);
        wr32(d + 4, n);
        wr32(d + 8, 192);
        wr32(d + 12, 20496);
        for (uint32_t i = 76; i < n; i++) {
            d[i] = (uint8_t)(i * 7 + 3);
        }
        put_sig(d, 0x10, k_xemu, 76, 268);
        put_sig(d, 0x24, k_xemu, 268, n);
        put_sig(d, 56, k_xemu, 0, 56);
        save("resign_test/UDATA/45410049/11C90F515484/PLAYER1", d, n);
        run_resign(dir, "UDATA/45410049/11C90F515484/PLAYER1", 0x45410049);
        size_t m = 0;
        uint8_t *o = read_all("resign_test/UDATA/45410049/11C90F515484/PLAYER1", &m);
        CHECK(o && m == n, "EA: read back");
        if (o) {
            CHECK(sig_ok(o, 0x10, k_zero, 76, 268), "EA: the block's signature at 0x10");
            CHECK(sig_ok(o, 0x24, k_zero, 268, n), "EA: the data's signature at 0x24");
            CHECK(sig_ok(o, 56, k_zero, 0, 56), "EA: the header's at 56, over the two new ones");
        }
        SDL_free(o);
        free(d);
    }
    /* a header's signature [0, 12) at 12, the rest signed over it in a way
     * the import doesn't know (its digest turned round here): as it was */
    {
        const uint32_t n = 4096;
        uint8_t *d = calloc(1, n), s[20];
        for (uint32_t i = 0; i < n; i++) {
            d[i] = (uint8_t)(i * 11 + 9);
        }
        put_sig(d, 12, k_xemu, 0, 12);
        hmac(k_xemu, 16, d, n - 20, s);
        for (int i = 0; i < 20; i++) {
            d[n - 20 + (uint32_t)i] = s[19 - i];
        }
        save("resign_test/UDATA/4d530004/000000000001/save", d, n);
        run_resign(dir, "UDATA/4d530004/000000000001/save", 0x4d530004);
        size_t m = 0;
        uint8_t *o = read_all("resign_test/UDATA/4d530004/000000000001/save", &m);
        CHECK(o && m == n && !memcmp(o, d, n), "a header's alone: the file as it was");
        /* (an image for xemu has no such kernel: what is found, replaced) */
        put_sig(d, 12, k_zero, 0, 12);
        save("resign_test/UDATA/4d530004/000000000001/save", d, n);
        XiReport rep = {0};
        resign(&g_run, dir, &g_keys, &rep, true);
        SDL_free(o);
        o = read_all("resign_test/UDATA/4d530004/000000000001/save", &m);
        CHECK(o && m == n && sig_ok(o, 12, k_xemu, 0, 12) && rep.resigned == 1, "a header's alone, for xemu");
        SDL_free(o);
        free(d);
    }
    /* Conker: [0, 12) at 12, the whole before the end at the end */
    {
        const uint32_t n = 4096;
        uint8_t *d = calloc(1, n);
        for (uint32_t i = 0; i < n; i++) {
            d[i] = (uint8_t)(i * 13 + 1);
        }
        put_sig(d, 12, k_xemu, 0, 12);
        put_sig(d, n - 20, k_xemu, 0, n - 20);
        save("resign_test/UDATA/4d530004/000000000001/save", d, n);
        run_resign(dir, "UDATA/4d530004/000000000001/save", 0x4d530004);
        size_t m = 0;
        uint8_t *o = read_all("resign_test/UDATA/4d530004/000000000001/save", &m);
        CHECK(o && m == n, "Conker: read back");
        if (o) {
            CHECK(sig_ok(o, 12, k_zero, 0, 12), "Conker: the first 12 bytes' signature");
            CHECK(sig_ok(o, n - 20, k_zero, 0, n - 20), "Conker: the whole file's, over the first");
        }
        SDL_free(o);
        free(d);
    }
    /* Scarface: 17941 bytes in 8 KiB blocks, each [a, a + 8172) signed after it, the last shorter */
    {
        const uint32_t n = 17941;
        uint8_t *d = calloc(1, n);
        for (uint32_t i = 0; i < n; i++) {
            d[i] = (uint8_t)(i * 7 + 3);
        }
        for (uint32_t a = 0; a < n; a += 8192) {
            const uint32_t e = n - a > 8192 ? a + 8192 : n;
            put_sig(d, e - 20, k_xemu, a, e - 20);
        }
        save("resign_test/UDATA/4d530004/000000000001/save", d, n);
        run_resign(dir, "UDATA/4d530004/000000000001/save", 0x4d530004);
        size_t m = 0;
        uint8_t *o = read_all("resign_test/UDATA/4d530004/000000000001/save", &m);
        CHECK(o && m == n, "Scarface: read back");
        for (uint32_t a = 0; o && a < n; a += 8192) {
            const uint32_t e = n - a > 8192 ? a + 8192 : n;
            CHECK(sig_ok(o, e - 20, k_zero, a, e - 20), "Scarface: the block at %u", a);
        }
        SDL_free(o);
        free(d);
    }
    /* 007 Nightfire: 195 bytes, "KXS" and the length, a byte, the signature at 9 over [29, end) */
    {
        const uint32_t n = 195;
        uint8_t d[195];
        for (uint32_t i = 0; i < n; i++) {
            d[i] = (uint8_t)(i * 29 + 7);
        }
        memcpy(d, "KXS\x17", 4);
        wr32(d + 4, n);
        put_sig(d, 9, k_xemu, 29, n);
        save("resign_test/UDATA/4d530004/000000000001/save", d, n);
        run_resign(dir, "UDATA/4d530004/000000000001/save", 0x4d530004);
        size_t m = 0;
        uint8_t *o = read_all("resign_test/UDATA/4d530004/000000000001/save", &m);
        CHECK(o && m == n && sig_ok(o, 9, k_zero, 29, n), "Nightfire: its signature at 9");
        SDL_free(o);
    }
    /* Serious Sam II: 98304 bytes, a 12-byte header and its signature, then 8 KiB blocks with theirs */
    {
        const uint32_t n = 98304, bs = 8192;
        uint8_t *d = calloc(1, n);
        for (uint32_t i = 0; i < n; i++) {
            d[i] = (uint8_t)(i * 11 + 1);
        }
        wr32(d, 20), wr32(d + 4, bs), wr32(d + 8, 1);
        put_sig(d, 12, k_xemu, 0, 12);
        for (uint32_t a = 32; a < n; a += bs + 20) {
            const uint32_t e = n - a > bs + 20 ? a + bs : n - 20;
            put_sig(d, e, k_xemu, a, e);
        }
        save("resign_test/UDATA/4d530004/000000000001/save", d, n);
        run_resign(dir, "UDATA/4d530004/000000000001/save", 0x4d530004);
        size_t m = 0;
        uint8_t *o = read_all("resign_test/UDATA/4d530004/000000000001/save", &m);
        CHECK(o && m == n && sig_ok(o, 12, k_zero, 0, 12), "Serious Sam II: its header");
        for (uint32_t a = 32; o && a < n; a += bs + 20) {
            const uint32_t e = n - a > bs + 20 ? a + bs : n - 20;
            CHECK(sig_ok(o, e, k_zero, a, e), "Serious Sam II: the block at %u", a);
        }
        SDL_free(o);
        free(d);
    }
    /* NASCAR Thunder 2004: 9709 bytes, a 13-byte name, the signature of [33, end - 20), the last 20 that of [13, end - 20) */
    {
        const uint32_t n = 9709;
        uint8_t *d = calloc(1, n);
        for (uint32_t i = 0; i < 6000; i++) {
            d[i] = (uint8_t)(i * 23 + 5);
        }
        put_sig(d, 13, k_xemu, 33, n - 20);
        put_sig(d, n - 20, k_xemu, 13, n - 20);
        save("resign_test/UDATA/4d530004/000000000001/save", d, n);
        run_resign(dir, "UDATA/4d530004/000000000001/save", 0x4d530004);
        size_t m = 0;
        uint8_t *o = read_all("resign_test/UDATA/4d530004/000000000001/save", &m);
        CHECK(o && m == n && sig_ok(o, 13, k_zero, 33, n - 20), "NASCAR: the signature at 13");
        CHECK(o && m == n && sig_ok(o, n - 20, k_zero, 13, n - 20), "NASCAR: the last one, over the first");
        SDL_free(o);
        /* the two over the same bytes */
        put_sig(d, 13, k_xemu, 33, n - 20);
        put_sig(d, n - 20, k_xemu, 34, n - 20);
        save("resign_test/UDATA/4d530004/000000000001/save", d, n);
        run_resign(dir, "UDATA/4d530004/000000000001/save", 0x4d530004);
        o = read_all("resign_test/UDATA/4d530004/000000000001/save", &m);
        CHECK(o && m == n && sig_ok(o, 13, k_zero, 33, n - 20) && sig_ok(o, n - 20, k_zero, 34, n - 20),
              "two signatures over nearly the same bytes");
        SDL_free(o);
        free(d);
    }
    /* Spy vs Spy: 4128 bytes, the length of its data, the signature at 4 of the 4096 from 24 on */
    {
        const uint32_t n = 4128;
        uint8_t d[4128] = {0};
        for (uint32_t i = 0; i < 1000; i++) {
            d[i] = (uint8_t)(i * 31 + 17);
        }
        wr32(d, 4096);
        put_sig(d, 4, k_xemu, 24, 24 + 4096);
        save("resign_test/UDATA/4d530004/000000000001/save", d, n);
        run_resign(dir, "UDATA/4d530004/000000000001/save", 0x4d530004);
        size_t m = 0;
        uint8_t *o = read_all("resign_test/UDATA/4d530004/000000000001/save", &m);
        CHECK(o && m == n && sig_ok(o, 4, k_zero, 24, 24 + 4096), "Spy vs Spy: its signature at 4");
        SDL_free(o);
    }
    /* Neversoft (Tony Hawk): the whole 98304 bytes signed at 0, that place zeros while signed */
    {
        const uint32_t n = 98304;
        uint8_t *d = calloc(1, n);
        for (uint32_t i = 20; i < n; i++) {
            d[i] = i < 45928 ? (uint8_t)(i * 5 + 9) : 0x69;
        }
        put_sig(d, 0, k_xemu, 0, n);
        save("resign_test/UDATA/41560049/300FAEFDBE90/300FAEFDBE90", d, n);
        run_resign(dir, "UDATA/41560049/300FAEFDBE90/300FAEFDBE90", 0x41560049);
        size_t m = 0;
        uint8_t *o = read_all("resign_test/UDATA/41560049/300FAEFDBE90/300FAEFDBE90", &m);
        CHECK(o && m == n, "Tony Hawk: read back");
        if (o) {
            uint8_t s[20];
            memcpy(s, o, 20);
            memset(o, 0, 20);
            uint8_t want[20];
            hmac(k_zero, 16, o, n, want);
            CHECK(!memcmp(s, want, 20), "Tony Hawk: the signature over the file, its place zeros");
            CHECK(!memcmp(o + 20, d + 20, n - 20), "Tony Hawk: the data as it was");
        }
        SDL_free(o);
        free(d);
    }
    /* Buffy the Vampire Slayer (#320): "buffy 1.ses", 131748 bytes, a 16-byte
     * header, then the signature of the whole file with its place zeros,
     * the data and zeros to the end */
    {
        SDL_CreateDirectory("resign_test/UDATA/45410012/1B7017A59925");
        const uint32_t n = 131748;
        uint8_t *d = calloc(1, n);
        static const uint8_t head[16] = {0x13, 0, 1, 0, 0x40, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0};
        memcpy(d, head, sizeof(head));
        for (uint32_t i = 36; i < 9000; i++) {
            d[i] = (uint8_t)(i * 11 + 7);
        }
        put_sig(d, 16, k_xemu, 0, n);
        save("resign_test/UDATA/45410012/1B7017A59925/buffy 1.ses", d, n);
        run_resign(dir, "UDATA/45410012/1B7017A59925/buffy 1.ses", 0x45410012);
        size_t m = 0;
        uint8_t *o = read_all("resign_test/UDATA/45410012/1B7017A59925/buffy 1.ses", &m);
        CHECK(o && m == n, "Buffy: read back");
        if (o) {
            uint8_t s[20];
            memcpy(s, o + 16, 20);
            memset(o + 16, 0, 20);
            uint8_t want[20];
            hmac(k_zero, 16, o, n, want);
            CHECK(!memcmp(s, want, 20), "Buffy: the signature at 16 over the file, its place zeros");
            CHECK(!memcmp(o, d, 16) && !memcmp(o + 36, d + 36, n - 36), "Buffy: the data as it was");
        }
        SDL_free(o);
        free(d);
    }
    /* Knights of the Old Republic (#132): SAVEGAME.sav an ERF ("MOD V1.0",
     * 3 resources), signed in three parts in files beside it: the 160-byte
     * header with the file's length after it, the lists after the header,
     * the data after those; savenfo.res signed whole in SAVE_INFO.sig */
    {
        SDL_CreateDirectory("resign_test/UDATA/4c410003/000003 - Slot3");
        const char *const kd = "resign_test/UDATA/4c410003/000003 - Slot3";
        const uint32_t n = 0xA0 + 3 * 16 + 3 * 8 + 5000, res = 0xA0 + 3 * 16, data = res + 3 * 8;
        uint8_t *d = calloc(1, n);
        memcpy(d, "MOD V1.0", 8);
        wr32(d + 0x10, 3);
        wr32(d + 0x14, 0xA0);
        wr32(d + 0x18, 0xA0);
        wr32(d + 0x1C, res);
        for (uint32_t i = 0xA0; i < n; i++) {
            d[i] = (uint8_t)(i * 3 + 17);
        }
        const uint8_t len[4] = {(uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16), (uint8_t)(n >> 24)};
        uint8_t sh[20], sv[20], sd[20], si[20];
        nc_hmac_sha1(k_xemu, 16, d, 0xA0, len, 4, sh);
        hmac(k_xemu, 16, d + 0xA0, data - 0xA0, sv);
        hmac(k_xemu, 16, d + data, n - data, sd);
        const uint8_t info[] = "savenfo of slot 3, a GFF of the area, the time played and the party";
        hmac(k_xemu, 16, info, sizeof(info), si);
        char p[300];
        static const char *const names[5] = {"SAVEGAME.sav", "SAVE_HEADER.sig", "SAVE_HEADERVAR.sig", "SAVE_DATA.sig",
                                             "savenfo.res"};
        snprintf(p, sizeof(p), "%s/%s", kd, names[0]);
        save(p, d, n);
        snprintf(p, sizeof(p), "%s/%s", kd, names[1]);
        save(p, sh, 20);
        snprintf(p, sizeof(p), "%s/%s", kd, names[2]);
        save(p, sv, 20);
        snprintf(p, sizeof(p), "%s/%s", kd, names[3]);
        save(p, sd, 20);
        snprintf(p, sizeof(p), "%s/%s", kd, names[4]);
        save(p, info, sizeof(info));
        snprintf(p, sizeof(p), "%s/SAVE_INFO.sig", kd);
        save(p, si, 20);
        memset(&g_run, 0, sizeof(g_run));
        memset(&g_keys, 0, sizeof(g_keys));
        for (int i = 0; i < 5; i++) {
            snprintf(g_run.files[i], sizeof(g_run.files[i]), "UDATA/4c410003/000003 - Slot3/%s", names[i]);
        }
        snprintf(g_run.files[5], sizeof(g_run.files[5]), "UDATA/4c410003/000003 - Slot3/SAVE_INFO.sig");
        g_run.nfiles = 6;
        g_run.titles[0] = 0x4c410003;
        g_run.ntitles = 1;
        g_keys.n = 1;
        g_keys.ids[0] = 0x4c410003;
        memcpy(g_keys.auth[0], k_xemu, 16);
        g_keys.have[0] = true;
        XiReport rep = {0};
        resign(&g_run, dir, &g_keys, &rep, false);
        CHECK(rep.unsigned_files == 0, "KOTOR: %d files without a signature found", rep.unsigned_files);
        uint8_t want[20];
        size_t m = 0;
        snprintf(p, sizeof(p), "%s/SAVE_HEADER.sig", kd);
        uint8_t *o = read_all(p, &m);
        nc_hmac_sha1(k_zero, 16, d, 0xA0, len, 4, want);
        CHECK(o && m == 20 && !memcmp(o, want, 20), "KOTOR: the header's, its length after it");
        SDL_free(o);
        snprintf(p, sizeof(p), "%s/SAVE_HEADERVAR.sig", kd);
        o = read_all(p, &m);
        hmac(k_zero, 16, d + 0xA0, data - 0xA0, want);
        CHECK(o && m == 20 && !memcmp(o, want, 20), "KOTOR: the lists'");
        SDL_free(o);
        snprintf(p, sizeof(p), "%s/SAVE_DATA.sig", kd);
        o = read_all(p, &m);
        hmac(k_zero, 16, d + data, n - data, want);
        CHECK(o && m == 20 && !memcmp(o, want, 20), "KOTOR: the data's");
        SDL_free(o);
        snprintf(p, sizeof(p), "%s/SAVE_INFO.sig", kd);
        o = read_all(p, &m);
        hmac(k_zero, 16, info, sizeof(info), want);
        CHECK(o && m == 20 && !memcmp(o, want, 20), "KOTOR: savenfo.res's, whole");
        SDL_free(o);
        snprintf(p, sizeof(p), "%s/SAVEGAME.sav", kd);
        o = read_all(p, &m);
        CHECK(o && m == n && !memcmp(o, d, n), "KOTOR: SAVEGAME.sav itself as it was");
        SDL_free(o);
        free(d);
    }
    /* Dead or Alive 2 Ultimate: made on xemu's console (MAC xemu), its
     * profile comes out encrypted for this one's (MAC ours); one encrypted
     * for neither stays as it was, signed anew */
    {
        static const uint8_t xemu_mac[6] = {0x00, 0x50, 0xF2, 0xC5, 0x81, 0x30},
                             our_mac[6] = {0x00, 0x50, 0xF2, 0x12, 0xC2, 0xEB},
                             other_mac[6] = {0x00, 0x50, 0xF2, 0x01, 0x02, 0x03};
        static const uint8_t xemu_hd[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16},
                             our_hd[16] = {'0', '0', '0', '0', '0', '0', '0', '0', '0', '1', 0x00, 0x50, 0xF2, 0, 0, 1};
        const uint32_t n = 24 + 4096, seed = 0x1D2C3B4A;
        uint8_t *plain = calloc(1, n - 24), *d = calloc(1, n);
        for (uint32_t i = 1; i < n - 24 - 23; i++) {
            plain[i] = i % 97 < 40 ? 0 : (uint8_t)(i * 11 + 5);
        }
        memcpy(plain + n - 24 - 23, "Lightning Offering Guy", 23);
        const char *f = "resign_test/UDATA/54430006/00005149200B/ups.dat";
        for (int c = 0; c < 2; c++) {
            const uint8_t *made_on = c == 0 ? xemu_mac : other_mac;
            wr32(d + 20, seed);
            memcpy(d + 24, plain, n - 24);
            doa2u_crypt(d + 24, n - 24, seed, made_on, true);
            uint8_t roam[20];
            hmac(k_xemu, 16, d + 20, n - 20, roam);
            hmac(xemu_hd, 16, roam, 20, d);
            save(f, d, n);
            memset(&g_keys, 0, sizeof(g_keys));
            memcpy(g_keys.src_hd, xemu_hd, 16);
            memcpy(g_keys.dst_hd, our_hd, 16);
            memcpy(g_keys.src_mac, xemu_mac, 6);
            memcpy(g_keys.dst_mac, our_mac, 6);
            g_keys.have_mac = true;
            run_resign_keys(dir, "UDATA/54430006/00005149200B/ups.dat", 0x54430006, true);
            size_t m = 0;
            uint8_t *o = read_all(f, &m);
            CHECK(o && m == n, "DOA2U %d: read back", c);
            if (o && m == n) {
                uint8_t want[20];
                hmac(k_zero, 16, o + 20, n - 20, roam);
                hmac(our_hd, 16, roam, 20, want);
                CHECK(!memcmp(o, want, 20), "DOA2U %d: signed for this console, locked to it", c);
                if (c == 0) {
                    doa2u_crypt(o + 24, n - 24, seed, our_mac, false);
                    CHECK(!memcmp(o + 24, plain, n - 24), "DOA2U: the profile encrypted under this console's MAC");
                } else {
                    CHECK(!memcmp(o + 20, d + 20, n - 20), "DOA2U: not xemu's console's: left as it was");
                }
            }
            SDL_free(o);
        }
        free(plain);
        free(d);
    }
    /* The BIOS key's files: each way it can't be taken says why (a real boot
     * ROM and BIOS aren't here: they aren't ours to ship). */
    {
        uint8_t key[16];
        char why[400];
        uint8_t *junk = calloc(1, 0x40000);
        for (uint32_t i = 0; i < 0x40000; i++) {
            junk[i] = (uint8_t)(i * 31 + 7);
        }
        save("resign_test/rom_512.bin", junk, 512);
        save("resign_test/rom_256.bin", junk, 256);
        save("resign_test/bios_small.bin", junk, 0x10000);
        save("resign_test/bios.bin", junk, 0x40000);
        CHECK(!cert_from_files("", "resign_test/bios.bin", key, why, sizeof(why)) && strstr(why, "bootrom_path"),
              "no boot ROM named: %s", why);
        CHECK(!cert_from_files("resign_test/rom_512.bin", "", key, why, sizeof(why)) && strstr(why, "flashrom_path"),
              "no BIOS named: %s", why);
        CHECK(!cert_from_files("resign_test/none.bin", "resign_test/bios.bin", key, why, sizeof(why)) &&
                  strstr(why, "boot ROM none.bin can't be read"), "boot ROM missing: %s", why);
        CHECK(!cert_from_files("resign_test/rom_512.bin", "resign_test/none.bin", key, why, sizeof(why)) &&
                  strstr(why, "BIOS none.bin can't be read"), "BIOS missing: %s", why);
        CHECK(!cert_from_files("resign_test/rom_256.bin", "resign_test/bios.bin", key, why, sizeof(why)) &&
                  strstr(why, "256 bytes"), "boot ROM size: %s", why);
        CHECK(!cert_from_files("resign_test/rom_512.bin", "resign_test/bios.bin", key, why, sizeof(why)) &&
                  strstr(why, "isn't the MCPX 1.0"), "another boot ROM: %s", why);
        free(junk);
    }
    /* More title folders than the 512 the list once held (#721): every one
     * counted, so every one is re-signed */
    {
        SDL_CreateDirectory("resign_test/many/UDATA");
        for (unsigned t = 0; t < 600; t++) {
            char d[160], f[200];
            snprintf(d, sizeof(d), "resign_test/many/UDATA/%08x/000000000001", 0x4d530100u + t);
            SDL_CreateDirectory(d);
            snprintf(f, sizeof(f), "%s/save", d);
            save(f, (const uint8_t *)"data", 4);
        }
        memset(&g_run, 0, sizeof(g_run));
        SDL_CreateDirectory("resign_test/p1");
        copy_titles(&g_run, "resign_test/many/UDATA", "resign_test/p1", "UDATA");
        CHECK(g_run.ntitles == 600 && !g_run.titles_full, "600 titles: %d listed", g_run.ntitles);
        CHECK(g_run.nfiles == 600 && !g_run.files_full, "600 files: %d listed", g_run.nfiles);
    }
    /* A whole import from a folder whose boot ROM isn't the MCPX 1.0 (#721):
     * the saves copied, and the report and the log say why none was re-signed */
    {
        SDL_CreateDirectory("resign_test/saves/UDATA/4d530004/000000000001");
        save("resign_test/saves/UDATA/4d530004/000000000001/save", (const uint8_t *)"data", 4);
        /* an EEPROM whose encrypted section opens (as a console's: its hash
         * over the section, the section under RC4 of the hash's HMAC) */
        uint8_t ee[256] = {0}, plain[0x1C], seed[20];
        for (int i = 0; i < (int)sizeof(plain); i++) {
            plain[i] = (uint8_t)(i * 9 + 1);
        }
        hmac_mid(0, plain, sizeof(plain), ee);
        hmac_mid(0, ee, 20, seed);
        memcpy(ee + 20, plain, sizeof(plain));
        NcRc4 rc;
        nc_rc4_key(&rc, seed, sizeof(seed));
        nc_rc4_crypt(&rc, ee + 20, sizeof(plain));
        uint8_t hd[16];
        CHECK(eeprom_hd_key(ee, hd) && !memcmp(hd, plain + 8, 16), "the test's EEPROM opens");
        save("resign_test/saves/UDATA/eeprom.bin", ee, sizeof(ee));
        const char *toml = "[sys.files]\nbootrom_path = 'resign_test/rom_512.bin'\n"
                           "flashrom_path = 'resign_test/bios.bin'\n";
        save("resign_test/xemu.toml", (const uint8_t *)toml, strlen(toml));
        SDL_CreateDirectory("resign_test/hdd");
        set_date("resign_test/saves/UDATA/4d530004/000000000001/save", DATE);
        set_date("resign_test/saves/UDATA/4d530004/000000000001", DATE + 60);
        xi_start_folder("resign_test/saves/UDATA", "resign_test/xemu.toml", "resign_test/hdd");
        XiReport rep = {0};
        for (int i = 0; i < 1000 && !xi_take_report(&rep); i++) {
            SDL_Delay(10);
        }
        CHECK(rep.ok && rep.titles == 1 && rep.files >= 1, "folder import: %s (%d titles, %d files)", rep.error,
              rep.titles, rep.files);
        size_t m = 0;
        char *log = SDL_LoadFile("save_import.log", &m);
        CHECK(log && strstr(log, "the retail key (the BIOS's not read: no BIOS and boot ROM in the folder, and from "
                                 "xemu's settings the boot ROM rom_512.bin isn't the MCPX 1.0"),
              "the reason in save_import.log");
        SDL_free(log);
        size_t n2 = 0;
        void *copied = SDL_LoadFile("resign_test/hdd/Partition1/UDATA/4d530004/000000000001/save", &n2);
        CHECK(copied && n2 == 4, "the save copied");
        CHECK(date_at("resign_test/hdd/Partition1/UDATA/4d530004/000000000001/save") == DATE &&
                  date_at("resign_test/hdd/Partition1/UDATA/4d530004/000000000001") == DATE + 60,
              "the save's date and its folder's");
        SDL_free(copied);
        CHECK(g_noted.n == 1 && g_noted.title == 0x4d530004 && !g_noted.title_key && g_noted.console &&
                  !memcmp(g_noted.hd, hd, 16) && !strcmp(g_noted.hdd, "resign_test/hdd"),
              "its note: the EEPROM's console");
    }
    /* A folder import without xemu (#487, #806): a save signed with another
     * key (an Xbox's, an Xbox 360's) is tried with the retail one: signed
     * again when its game is in the library, else copied as it is; a boot
     * ROM that isn't the MCPX 1.0 and a BIOS in the folder give no key */
    {
        SDL_CreateDirectory("resign_test/x360/UDATA/4d530053/000000000001");
        uint8_t sv[0x400];
        for (int i = 0; i < (int)sizeof(sv); i++) {
            sv[i] = (uint8_t)(i * 13 + 5);
        }
        put_sig(sv, 0x3EC, k_xemu, 0, 0x3EC);
        save("resign_test/x360/UDATA/4d530053/000000000001/progress.xsv", sv, sizeof(sv));
        size_t jn = 0;
        uint8_t *junk = read_all("resign_test/bios.bin", &jn);
        save("resign_test/x360/UDATA/boot.bin", junk, 512);
        save("resign_test/x360/UDATA/flash.bin", junk, jn);
        SDL_free(junk);
        SDL_CreateDirectory("resign_test/hdd2");
        xi_start_folder("resign_test/x360/UDATA", NULL, "resign_test/hdd2");
        XiReport rep = {0};
        for (int i = 0; i < 1000 && !xi_take_report(&rep); i++) {
            SDL_Delay(10);
        }
        CHECK(rep.ok && rep.titles == 1 && rep.files == 1, "folder import without xemu: %s (%d titles, %d files)",
              rep.error, rep.titles, rep.files);
        CHECK(rep.no_key == 1 && !rep.resigned, "a signature not xbased's, its game not here: %d without, %d re-signed",
              rep.no_key, rep.resigned);
        size_t m = 0;
        char *log = SDL_LoadFile("save_import.log", &m);
        CHECK(log && strstr(log, "no BIOS with the MCPX 1.0 boot ROM in the folder") &&
                  strstr(log, "1 files not signed as xbased signs: as an Xbox signs"),
              "the keys' lines in the log");
        SDL_free(log);
        size_t n2 = 0;
        uint8_t *copied = (uint8_t *)SDL_LoadFile("resign_test/hdd2/Partition1/UDATA/4d530053/000000000001/progress.xsv",
                                                  &n2);
        CHECK(copied && n2 == sizeof(sv) && !memcmp(copied, sv, sizeof(sv)), "the save copied as it was");
        SDL_free(copied);
        CHECK(g_noted.n == 2 && g_noted.title == 0x4d530053 && !g_noted.title_key && !g_noted.console,
              "its note: a console not known");
        /* its game in the library: signed with the retail key, signed again as xbased signs */
        uint8_t auth[20];
        nc_cert_hmac(k_title, 16, auth);
        put_sig(sv, 0x3EC, auth, 0, 0x3EC);
        save("resign_test/x360/UDATA/4d530053/000000000001/progress.xsv", sv, sizeof(sv));
        g_lib = true;
        xi_start_folder("resign_test/x360/UDATA", NULL, "resign_test/hdd2");
        memset(&rep, 0, sizeof(rep));
        for (int i = 0; i < 1000 && !xi_take_report(&rep); i++) {
            SDL_Delay(10);
        }
        g_lib = false;
        copied = (uint8_t *)SDL_LoadFile("resign_test/hdd2/Partition1/UDATA/4d530053/000000000001/progress.xsv", &n2);
        CHECK(rep.ok && rep.resigned == 1 && !rep.unsigned_files && copied && n2 == sizeof(sv) &&
                  sig_ok(copied, 0x3EC, k_zero, 0, 0x3EC),
              "an Xbox's save, no BIOS: %d re-signed, %d without", rep.resigned, rep.unsigned_files);
        SDL_free(copied);
        /* xbased's own save in the same import: its signature found, none foreign */
        put_sig(sv, 0x3EC, k_zero, 0, 0x3EC);
        save("resign_test/x360/UDATA/4d530053/000000000001/progress.xsv", sv, sizeof(sv));
        xi_start_folder("resign_test/x360/UDATA", NULL, "resign_test/hdd2");
        memset(&rep, 0, sizeof(rep));
        for (int i = 0; i < 1000 && !xi_take_report(&rep); i++) {
            SDL_Delay(10);
        }
        CHECK(rep.ok && !rep.no_key && !rep.unsigned_files && rep.resigned == 1, "xbased's save: %d re-signed",
              rep.resigned);
        /* the folder's boot ROM that isn't one: said so, not taken for no files at all */
        put_sig(sv, 0x3EC, k_xemu, 0, 0x3EC);
        save("resign_test/x360/UDATA/4d530053/000000000001/progress.xsv", sv, sizeof(sv));
        xi_start_folder("resign_test/x360/UDATA", NULL, "resign_test/hdd2");
        memset(&rep, 0, sizeof(rep));
        for (int i = 0; i < 1000 && !xi_take_report(&rep); i++) {
            SDL_Delay(10);
        }
        log = SDL_LoadFile("save_import.log", &m);
        CHECK(rep.ok && log && strstr(log, "boot.bin in the folder isn't the MCPX 1.0"), "the folder's boot ROM named");
        SDL_free(log);
        /* xemu's settings naming files that are gone (#487): the import goes on
         * with xbased's EEPROM, and the message names xemu's boot ROM */
        remove("resign_test/x360/UDATA/boot.bin");
        remove("resign_test/x360/UDATA/flash.bin");
        FILE *t = fopen("resign_test/gone.toml", "w");
        fputs("[sys.files]\nbootrom_path = 'resign_test/gone/mcpx_1.0.bin'\nflashrom_path = "
              "'resign_test/gone/bios.bin'\neeprom_path = 'resign_test/gone/eeprom.bin'\n", t);
        fclose(t);
        xi_start_folder("resign_test/x360/UDATA", "resign_test/gone.toml", "resign_test/hdd2");
        memset(&rep, 0, sizeof(rep));
        for (int i = 0; i < 1000 && !xi_take_report(&rep); i++) {
            SDL_Delay(10);
        }
        CHECK(rep.ok && rep.files == 1, "xemu's EEPROM gone: %s", rep.error);
        log = SDL_LoadFile("save_import.log", &m);
        CHECK(log && strstr(log, "the retail key (the BIOS's not read: no BIOS and boot ROM in the folder, and from "
                                 "xemu's settings the boot ROM mcpx_1.0.bin can't be read)"),
              "xemu's boot ROM gone");
        SDL_free(log);
    }
    {
        static const char f[] = "UDATA/4d530053/=20/donn=E9es du jeu";
        char p[200];
        XiReport rep = {0};
        SDL_CreateDirectory("resign_test/unit/mu/UDATA/4d530053/=20");
        SDL_CreateDirectory("resign_test/unit/hdd");
        SDL_CreateDirectory("resign_test/unit2/hdd");
        snprintf(p, sizeof(p), "resign_test/unit/mu/%s", f);
        save(p, (const uint8_t *)"a save", 6);
        set_date(p, DATE);
        set_date("resign_test/unit/mu/UDATA/4d530053/=20", DATE + 60);
        xi_start_mu_export("resign_test/unit/u.img", NULL, "resign_test/unit/hdd");
        for (int i = 0; i < 1000 && !xi_take_report(&rep); i++) {
            SDL_Delay(10);
        }
        CHECK(rep.ok, "a memory unit's image made: %s", rep.error);
        size_t n = 0;
        uint8_t *img = SDL_LoadFile("resign_test/unit/u.img", &n);
        static const char entry[] = "\x0E\0donn\xE9" "es du jeu";    /* its length, a file, its name */
        bool found = false;
        for (size_t i = 0; img && i + 16 <= n && !found; i++) {
            found = !memcmp(img + i, entry, 16);
        }
        CHECK(found, "the console's own name in it");
        SDL_free(img);
        memset(&rep, 0, sizeof(rep));
        xi_start_mu_import("resign_test/unit/u.img", NULL, "resign_test/unit2/hdd");
        for (int i = 0; i < 1000 && !xi_take_report(&rep); i++) {
            SDL_Delay(10);
        }
        snprintf(p, sizeof(p), "resign_test/unit2/mu/%s", f);
        char *back = SDL_LoadFile(p, &n);
        CHECK(rep.ok && back && n == 6 && !memcmp(back, "a save", 6), "and brought in: %s", rep.error);
        CHECK(date_at(p) == DATE && date_at("resign_test/unit2/mu/UDATA/4d530053/=20") == DATE + 60,
              "with its date and its folder's");
        SDL_free(back);
    }
    /* downloads copied in by hand (#633): signed with their folder's title,
     * whatever the one their header names, and marked as installed; one
     * title's, then every title's */
    {
        static const char *const k_dirs[3] = {"5345000f/$c/5345000F00000001", "5345000F/$C/5345000F00000002",
                                              "4d530064/$u/4D53006400000001"};
        static const uint32_t k_named[3] = {0x5345000f, 0x12345678, 0x4d530064}, k_of[3] = {0x5345000f, 0x5345000f, 0x4d530064};
        const uint8_t hd[16] = {'0', '0', '0', '0', '0', '0', '0', '0', '0', '1', 0x00, 0x50, 0xF2, 0x00, 0x00, 0x01};
        uint8_t d[200];
        char p[300];
        for (int pass = 0; pass < 2; pass++) {
            for (int i = 0; i < 3; i++) {
                memset(d, 0x5a, sizeof(d));
                memcpy(d + 0x14, "XCSF", 4);
                wr32(d + 0x18, 0x90);
                wr32(d + 0x20, i);                      /* (the first as it is on a disc) */
                wr32(d + 0x24, k_named[i]);
                snprintf(p, sizeof(p), "resign_test/dl/Partition1/TDATA/%s", k_dirs[i]);
                SDL_CreateDirectory(p);
                snprintf(p, sizeof(p), "resign_test/dl/Partition1/TDATA/%s/ContentMeta.xbx", k_dirs[i]);
                save(p, d, sizeof(d));
            }
            CHECK(xi_resign_downloads("resign_test/dl", pass ? 0 : 0x5345000f) == (pass ? 3 : 2), "how many were signed (%d)",
                  pass);
            for (int i = 0; i < 3; i++) {
                snprintf(p, sizeof(p), "resign_test/dl/Partition1/TDATA/%s/ContentMeta.xbx", k_dirs[i]);
                size_t n = 0;
                uint8_t *o = read_all(p, &n), id[4], ck[20], sig[20];
                wr32(id, k_of[i]);
                nc_hmac_sha1(hd, 16, id, 4, NULL, 0, ck);
                nc_hmac_sha1(ck, 20, o + 0x14, 0x90 - 0x14, NULL, 0, sig);
                CHECK(n == sizeof(d) && (memcmp(o, sig, 20) == 0) == (pass || i < 2), "download %d, pass %d", i, pass);
                CHECK(o[0x20] == (pass || i < 2 ? i | 1 : i), "installed (%d, pass %d): %02x", i, pass, o[0x20]);
                CHECK(o[0x21] == 0 && o[0x28] == 0x5a && o[0x90] == 0x5a && o[n - 1] == 0x5a, "the rest as it was");
                SDL_free(o);
            }
            CHECK(xi_resign_downloads("resign_test/dl", pass ? 0 : 0x5345000f) == 0, "signed already (%d)", pass);
        }
    }
    printf("%s\n", g_fail ? "xemu_resign_test: FAILED" : "xemu_resign_test: ok");
    return g_fail != 0;
}
