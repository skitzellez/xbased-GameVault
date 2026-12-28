/*
 * Another console's saves accepted as a game checks them
 * (native/kernel/save_sig.c). The game here is XAPI's XCalculateSignature
 * as titles have it (the key's block, the data in the pieces the game gives,
 * the outer block and the digest in one call; or XcHMAC, as the later ones
 * do the HD key's), over saves laid out in ways the import doesn't know, on
 * a hard disk folder of the test's own.
 */
#include "native/kernel/save_mac.h"
#include "native/kernel/save_sig.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define TID 0x4d530053u
#define ALT 0x4d530060u

static const uint8_t k_cert[16] = {0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xcb, 0xcc, 0xcd, 0xce, 0xcf, 0xc0};
static const uint8_t k_sig[16] = {0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f, 0x50};
static const uint8_t k_alt[16] = {0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x6f, 0x60};
static const uint8_t k_ours[16], k_our_hd[16] = {'0', '0', '0', '0', '0', '0', '0', '0', '0', '1', 0, 0x50, 0xF2, 0, 0, 1};
static const uint8_t k_hd1[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
static const uint8_t k_hd2[16] = {21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36};
static uint8_t g_title1[16], g_title2[16];      /* the two titles' keys on a retail console */
static char g_hdd[300];

void nc_cert_hmac(const uint8_t *data, size_t len, uint8_t out[20]) { nc_hmac_sha1(k_cert, 16, data, len, NULL, 0, out); }
void nc_log(const char *tag, const char *fmt, ...) { (void)tag, (void)fmt; }

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the game */

typedef struct Calc {
    NcSha1 ctx;             /* in the game's memory, at va */
    uint32_t va;
    const uint8_t *key;
    bool locked, hmac;      /* hmac: the HD key's by XcHMAC */
} Calc;

static void hmac_begin(Calc *c, const uint8_t key[16])
{
    uint8_t b[64];
    memset(b, 0x36, sizeof(b));
    for (int i = 0; i < 16; i++) {
        b[i] ^= key[i];
    }
    nc_sha1_init(&c->ctx);
    nc_save_sig_update(c->va, &c->ctx, b, sizeof(b));
}

static void hmac_end(Calc *c, const uint8_t key[16], uint8_t out[20])
{
    uint8_t b[84];
    memset(b, 0x5C, 64);
    for (int i = 0; i < 16; i++) {
        b[i] ^= key[i];
    }
    nc_save_sig_final(c->va, &c->ctx, b + 64);
    nc_sha1_init(&c->ctx);
    nc_save_sig_update(c->va, &c->ctx, b, sizeof(b));
    nc_save_sig_final(c->va, &c->ctx, out);
}

static void calc_begin(Calc *c, uint32_t va, bool locked, bool hmac)
{
    *c = (Calc){.va = va, .key = k_ours, .locked = locked, .hmac = hmac};
    hmac_begin(c, c->key);
}

static void calc_data(Calc *c, const uint8_t *d, size_t n) { nc_save_sig_update(c->va, &c->ctx, d, n); }

static void calc_end(Calc *c, uint8_t out[20])
{
    uint8_t roam[20];
    hmac_end(c, c->key, c->locked ? roam : out);
    if (c->locked && c->hmac) {
        nc_save_sig_hmac(k_our_hd, 16, roam, 20, NULL, 0, out);
    } else if (c->locked) {
        hmac_begin(c, k_our_hd);
        nc_save_sig_update(c->va, &c->ctx, roam, 20);
        hmac_end(c, k_our_hd, out);
    }
}

/* the game's own check of one signature of a file */
static bool game_ok(const uint8_t *sig, const uint8_t *d, size_t n, size_t piece, bool locked, bool hmac)
{
    Calc c;
    uint8_t s[20];
    calc_begin(&c, 0xD0010000u, locked, hmac);
    for (size_t i = 0; i < n; i += piece) {
        calc_data(&c, d + i, n - i < piece ? n - i : piece);
    }
    calc_end(&c, s);
    return !memcmp(s, sig, 20);
}

/* ---- the saves */

static void sign(uint8_t *at, const uint8_t title[16], const uint8_t *hd, const uint8_t *d, size_t n)
{
    uint8_t roam[20];
    nc_hmac_sha1(title, 16, d, n, NULL, 0, roam);
    if (hd) {
        nc_hmac_sha1(hd, 16, roam, 20, NULL, 0, at);
    } else {
        memcpy(at, roam, 20);
    }
}

static void put(const char *rel, const uint8_t *d, size_t n)
{
    char p[700];
    snprintf(p, sizeof(p), "%s/%s", g_hdd, rel);
    for (char *s = p + strlen(g_hdd) + 1; (s = strchr(s, '/')); s++) {
        *s = 0;
        mkdir(p, 0777);
        *s = '/';
    }
    FILE *f = fopen(p, "wb");
    CHECK(f, "%s can't be written", p);
    if (f) {
        fwrite(d, 1, n, f);
        fclose(f);
    }
}

static void noise(uint8_t *d, size_t n, uint32_t seed)
{
    for (size_t i = 0; i < n; i++) {
        seed = seed * 1664525u + 1013904223u;
        d[i] = (uint8_t)(seed >> 24);
    }
}

static void start(void)
{
    const uint32_t alt_ids[16] = {ALT};
    uint8_t alt_keys[16][16] = {{0}};
    memcpy(alt_keys[0], k_alt, 16);
    nc_save_sig_title(g_hdd, TID, k_sig, alt_ids, alt_keys, k_our_hd);
}

static int count(const char *rel, const char *what)
{
    char p[700], line[200];
    int n = 0;
    snprintf(p, sizeof(p), "%s/%s", g_hdd, rel);
    FILE *f = fopen(p, "r");
    while (f && fgets(line, sizeof(line), f)) {
        n += !strncmp(line, what, strlen(what));
    }
    if (f) {
        fclose(f);
    }
    return n;
}

int main(void)
{
    const char *tmp = getenv("TMP");
    snprintf(g_hdd, sizeof(g_hdd), "%s/save_sig_test", tmp ? tmp : ".");
    mkdir(g_hdd, 0777);
    snprintf(g_hdd + strlen(g_hdd), 20, "/hdd");
    mkdir(g_hdd, 0777);
    char note[400];
    for (int i = 0; i < 2; i++) {
        snprintf(note, sizeof(note), "%s/imported/%08x.txt", g_hdd, i ? ALT : TID);
        remove(note);
    }
    uint8_t mac[20];
    nc_cert_hmac(k_sig, 16, mac);
    memcpy(g_title1, mac, 16);
    nc_cert_hmac(k_alt, 16, mac);
    memcpy(g_title2, mac, 16);

    /* NCAA Football 2004: a name's signature after its field, a database's
     * after it, the padding's at the end */
    static uint8_t ncaa[9000];
    memcpy(ncaa, "Set2", 5);
    noise(ncaa + 37, 6000, 1);
    sign(ncaa + 17, g_title1, NULL, ncaa, 4);
    sign(ncaa + 6037, g_title1, NULL, ncaa + 37, 6000);
    sign(ncaa + 8980, g_title1, NULL, ncaa + 6057, 8980 - 6057);
    put("Partition1/UDATA/4d530053/0123456789AB/Sett-Set2", ncaa, sizeof(ncaa));
    /* MVP Baseball 2004: two signatures at the start, over the header and what follows it */
    static uint8_t mvp[70001];
    noise(mvp, sizeof(mvp), 2);
    sign(mvp, g_title1, NULL, mvp + 80, 184);
    sign(mvp + 20, g_title1, NULL, mvp + 264, sizeof(mvp) - 264);
    put("Partition1/UDATA/4d530053/0123456789AC/data.dat", mvp, sizeof(mvp));
    /* a signature inside what another covers, both locked to the console */
    static uint8_t nest[5000];
    noise(nest, sizeof(nest), 3);
    sign(nest + 700, g_title1, k_hd1, nest + 720, 1000);
    sign(nest + 4980, g_title1, k_hd1, nest + 100, 4880);
    put("Partition1/TDATA/4d530053/nest.bin", nest, sizeof(nest));
    /* a signature in a file of its own, at no multiple of 4, in a deeper folder */
    static uint8_t apart[300000], sigs[333];
    noise(apart, sizeof(apart), 4);
    noise(sigs, sizeof(sigs), 5);
    sign(sigs + 101, g_title1, NULL, apart, sizeof(apart));
    put("Partition1/UDATA/4d530053/0123456789AD/000001 - Slot1/save.res", apart, sizeof(apart));
    put("Partition1/UDATA/4d530053/0123456789AD/000001 - Slot1/save.sig", sigs, sizeof(sigs));
    /* one from a second console, on the memory unit; one of another title this one reads */
    static uint8_t unit[400], alt[400];
    noise(unit, sizeof(unit), 6);
    sign(unit, g_title1, k_hd2, unit + 20, 380);
    put("../mu/4d530053/0123456789AE/unit.dat", unit, sizeof(unit));
    noise(alt, sizeof(alt), 7);
    sign(alt + 380, g_title2, NULL, alt, 380);
    put("Partition1/UDATA/4d530060/0123456789AF/alt.dat", alt, sizeof(alt));
    /* xbased's own */
    static uint8_t mine[2000], lock[2000];
    noise(mine, sizeof(mine), 8);
    sign(mine, k_ours, NULL, mine + 20, 1980);
    put("Partition1/UDATA/4d530053/0123456789B0/mine.dat", mine, sizeof(mine));
    noise(lock, sizeof(lock), 9);
    sign(lock, k_ours, k_our_hd, lock + 20, 1980);
    put("Partition1/UDATA/4d530053/0123456789B0/lock.dat", lock, sizeof(lock));
    /* a download's: its own signatures, not looked at */
    static uint8_t dlc[400];
    noise(dlc, sizeof(dlc), 10);
    sign(dlc, g_title1, NULL, dlc + 20, 380);
    put("Partition1/TDATA/4d530053/$c/1/dlc.dat", dlc, sizeof(dlc));

    /* no note: as the console, only its own */
    start();
    CHECK(!game_ok(ncaa + 17, ncaa, 4, 4, false, false), "another console's accepted with no note");
    CHECK(game_ok(mine, mine + 20, 1980, 1980, false, false), "xbased's own, no note");

    CHECK(nc_save_sig_note(g_hdd, TID, NULL, k_hd1), "the note");
    CHECK(nc_save_sig_note(g_hdd, TID, NULL, k_hd1), "the note again");
    CHECK(count("imported/4d530053.txt", "console") == 1, "a console noted twice");
    for (int pass = 0; pass < 3; pass++) {
        static const size_t k_piece[3] = {1u << 20, 4096, 77};
        const size_t w = k_piece[pass];
        start();
        CHECK(game_ok(ncaa + 17, ncaa, 4, w, false, false), "NCAA's name");
        CHECK(game_ok(ncaa + 6037, ncaa + 37, 6000, w, false, false), "NCAA's database");
        CHECK(game_ok(ncaa + 8980, ncaa + 6057, 8980 - 6057, w, false, false), "NCAA's end");
        CHECK(game_ok(mvp, mvp + 80, 184, w, false, false), "MVP's header");
        CHECK(game_ok(mvp + 20, mvp + 264, sizeof(mvp) - 264, w, false, false), "MVP's data");
        for (int hm = 0; hm < 2; hm++) {
            CHECK(game_ok(nest + 700, nest + 720, 1000, w, true, hm), "the inner one, locked (%d)", hm);
            CHECK(game_ok(nest + 4980, nest + 100, 4880, w, true, hm), "the outer one, locked (%d)", hm);
            CHECK(game_ok(lock, lock + 20, 1980, w, true, hm), "xbased's own, locked (%d)", hm);
            CHECK(!game_ok(unit, unit + 20, 380, w, true, hm), "a console not noted accepted (%d)", hm);
        }
        CHECK(game_ok(sigs + 101, apart, sizeof(apart), w, false, false), "one in a file of its own");
        CHECK(game_ok(mine, mine + 20, 1980, w, false, false), "xbased's own");
        CHECK(!game_ok(alt + 380, alt, 380, w, false, false), "another title's, not noted");
        CHECK(!game_ok(dlc, dlc + 20, 380, w, false, false), "a download's");
        /* damaged data stays damaged */
        mvp[5000] ^= 1;
        CHECK(!game_ok(mvp + 20, mvp + 264, sizeof(mvp) - 264, w, false, false), "damaged data accepted");
        mvp[5000] ^= 1;
        /* a new save: xbased's signature */
        uint8_t now[500], s[20];
        noise(now, sizeof(now), 11 + (uint32_t)pass);
        sign(s, k_ours, NULL, now, sizeof(now));
        CHECK(game_ok(s, now, sizeof(now), w, false, false), "a new save's");
        sign(s, k_ours, k_our_hd, now, sizeof(now));
        CHECK(game_ok(s, now, sizeof(now), w, true, pass & 1), "a new save's, locked");
        /* the title key through XcHMAC, in two pieces */
        nc_save_sig_hmac(k_ours, 16, mvp + 264, 1000, mvp + 1264, sizeof(mvp) - 1264, s);
        CHECK(!memcmp(s, mvp + 20, 20), "XcHMAC's");
        nc_save_sig_hmac(k_sig, 16, mvp + 264, 1000, NULL, 0, s);
        uint8_t plain[20];
        nc_hmac_sha1(k_sig, 16, mvp + 264, 1000, NULL, 0, plain);
        CHECK(!memcmp(s, plain, 20), "XcHMAC under another key");
    }

    /* the second console, the other title (its console not known) */
    CHECK(nc_save_sig_note(g_hdd, TID, g_title1, k_hd2) && nc_save_sig_note(g_hdd, ALT, NULL, NULL), "more notes");
    CHECK(count("imported/4d530053.txt", "console") == 2 && count("imported/4d530053.txt", "title") == 1, "the notes' lines");
    start();
    CHECK(game_ok(unit, unit + 20, 380, 380, true, false), "the second console's");
    CHECK(game_ok(nest + 4980, nest + 100, 4880, 512, true, true), "the first console's still");
    CHECK(game_ok(alt + 380, alt, 380, 64, false, false), "the other title's");

    /* two at once, their contexts apart; then a plain hash where one was */
    Calc a, b;
    uint8_t sa[20], sb[20];
    calc_begin(&a, 0xD0010000u, false, false);
    calc_begin(&b, 0xD0020000u, true, false);
    calc_data(&a, mvp + 264, 5000);
    calc_data(&b, nest + 100, 33);
    calc_data(&a, mvp + 5264, sizeof(mvp) - 5264);
    calc_data(&b, nest + 133, 4847);
    calc_end(&b, sb);
    calc_end(&a, sa);
    CHECK(!memcmp(sa, mvp + 20, 20) && !memcmp(sb, nest + 4980, 20), "two at once");
    NcSha1 h, p;
    calc_begin(&a, 0xD0010000u, false, false);
    calc_data(&a, mvp, 36);
    nc_sha1_init(&h);
    nc_save_sig_update(0xD0010000u, &h, mvp, 100);
    nc_save_sig_final(0xD0010000u, &h, sa);
    nc_sha1_init(&p);
    nc_sha1_update(&p, mvp, 100);
    nc_sha1_final(&p, sb);
    CHECK(!memcmp(sa, sb, 20), "a plain hash");

    printf(g_fail ? "%d failed\n" : "PASS\n", g_fail);
    return g_fail != 0;
}
