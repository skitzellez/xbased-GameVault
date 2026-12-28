/*
 * xbased native core — the saves of another console, accepted as the game
 * checks them (save_sig.h).
 *
 * An HMAC is two hashes that each start with a 64-byte block made of the key,
 * so the state of a context after its first block tells the key it runs under
 * whatever the calls it came in. XAPI's go: the inner hash over the save's
 * data, the outer one over its digest, the outcome the roaming signature; for
 * a save locked to the console the two again under the HD key, over that
 * signature.
 */
#include "native/kernel/save_sig.h"
#include "native/core/nc.h"
#include "native/kernel/save_mac.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

enum {
    KEYS = 8,                           /* the other title keys, the other consoles' HD keys */
    UNDER = 8,                          /* hashes under way */
    KEEP = 16,                          /* outcomes remembered */
    BUF = 1 << 16,
};
#define MAX_FILE (32ull << 20)          /* a save's; the ones past it are fillers and films */
#define MAX_ALL (128ull << 20)

typedef struct Mid {                    /* an HMAC's two hashes, the key's block done */
    NcSha1 in, out;
} Mid;

enum { TITLE, CONSOLE };                /* xbased's keys: the title's (zeros) and its HD key */

typedef struct Under {                  /* a hash under one of them the game has under way */
    uint32_t ctx;                       /* its context's address, 0 none */
    uint64_t len;                       /* the bytes that context has taken */
    int key;
    bool outer;
    unsigned got;                       /* the message, when it is one signature or digest */
    uint8_t msg[20];
    NcSha1 as[KEYS];                    /* TITLE's inner: the data under the other title keys */
} Under;

typedef struct Outcome {
    int key;
    uint8_t ours[20];                   /* what the game got */
    uint8_t by[1 + KEYS][20];           /* under xbased's title key [0] and the others */
} Outcome;

static struct {
    bool on;
    char hdd[512];
    uint32_t ids[17];                   /* the titles whose saves are looked in */
    int nids;
    uint8_t title[KEYS][16], hd[KEYS][16], our_hd[16];
    int ntitle, nhd;
    Mid ours[2], as_title[KEYS], as_hd[KEYS];
    Under under[UNDER];
    Outcome inner[KEEP], given[KEEP];
    unsigned nunder, ninner, ngiven;
    bool indexed, told;
    uint32_t *bits;                     /* the words the saves hold, by their hash */
    unsigned shift;
} g;

static const uint8_t k_zero[16];

/* ---- the keys */

static void mid_of(Mid *m, const uint8_t key[16])
{
    uint8_t in[64], out[64];
    memset(in, 0x36, sizeof(in));
    memset(out, 0x5C, sizeof(out));
    for (int i = 0; i < 16; i++) {
        in[i] ^= key[i];
        out[i] ^= key[i];
    }
    nc_sha1_init(&m->in);
    nc_sha1_update(&m->in, in, sizeof(in));
    nc_sha1_init(&m->out);
    nc_sha1_update(&m->out, out, sizeof(out));
}

static void mid_end(const NcSha1 *mid, const uint8_t msg[20], uint8_t out[20])
{
    NcSha1 s = *mid;
    nc_sha1_update(&s, msg, 20);
    nc_sha1_final(&s, out);
}

static void add_key(uint8_t (*list)[16], int *n, const uint8_t key[16], const uint8_t not_this[16])
{
    if (!memcmp(key, not_this, 16)) {
        return;
    }
    for (int i = 0; i < *n; i++) {
        if (!memcmp(list[i], key, 16)) {
            return;
        }
    }
    if (*n < KEYS) {
        memcpy(list[(*n)++], key, 16);
    }
}

static void note_path(char *p, size_t n, const char *hdd, uint32_t title_id)
{
    snprintf(p, n, "%s/imported/%08x.txt", hdd, title_id);
}

/* A line of the note: "title" or "console" and the key in hex. */
static bool note_line(const char *line, char what[16], uint8_t key[16])
{
    char hex[40] = "";
    if (sscanf(line, "%15s %39s", what, hex) != 2 || strlen(hex) != 32) {
        return false;
    }
    for (int i = 0; i < 16; i++) {
        unsigned v;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1) {
            return false;
        }
        key[i] = (uint8_t)v;
    }
    return true;
}

static bool read_note(uint32_t title_id)
{
    char p[600], line[128], what[16];
    uint8_t key[16];
    note_path(p, sizeof(p), g.hdd, title_id);
    FILE *f = fopen(p, "r");
    if (!f) {
        return false;
    }
    while (fgets(line, sizeof(line), f)) {
        if (!note_line(line, what, key)) {
            continue;
        }
        if (!strcmp(what, "title")) {
            add_key(g.title, &g.ntitle, key, k_zero);
        } else if (!strcmp(what, "console")) {
            add_key(g.hd, &g.nhd, key, g.our_hd);
        }
    }
    fclose(f);
    return true;
}

bool nc_save_sig_note(const char *hdd, uint32_t title_id, const uint8_t *title_key, const uint8_t *hd)
{
    char p[600], line[128], what[16];
    uint8_t key[16];
    snprintf(p, sizeof(p), "%s/imported", hdd);
    mkdir(p, 0777);
    note_path(p, sizeof(p), hdd, title_id);
    bool title = title_key != NULL, console = hd != NULL, any = false;      /* still to write */
    FILE *f = fopen(p, "r");
    while (f && fgets(line, sizeof(line), f)) {
        any = true;
        if (note_line(line, what, key)) {
            title = title && (strcmp(what, "title") || memcmp(key, title_key, 16));
            console = console && (strcmp(what, "console") || memcmp(key, hd, 16));
        }
    }
    if (f) {
        fclose(f);
    }
    if (any && !title && !console) {
        return true;
    }
    f = fopen(p, "a");
    if (!f) {
        return false;
    }
    if (!any) {
        fprintf(f, "# This game has saves of another console. The keys they were signed with there:\n");
    }
    for (int w = 0; w < 2; w++) {
        if (w ? console : title) {
            fprintf(f, "%s ", w ? "console" : "title");
            for (int i = 0; i < 16; i++) {
                fprintf(f, "%02x", (w ? hd : title_key)[i]);
            }
            fprintf(f, "\n");
        }
    }
    return fclose(f) == 0;
}

void nc_save_sig_title(const char *hdd, uint32_t title_id, const uint8_t sig_key[16], const uint32_t alt_ids[16],
                       const uint8_t alt_keys[16][16], const uint8_t hd[16])
{
    free(g.bits);
    memset(&g, 0, sizeof(g));
    snprintf(g.hdd, sizeof(g.hdd), "%s", hdd);
    memcpy(g.our_hd, hd, 16);
    for (int i = -1; i < 16; i++) {
        const uint32_t id = i < 0 ? title_id : alt_ids[i];
        if (!id || (i >= 0 && id == title_id) || !read_note(id)) {
            continue;
        }
        uint8_t mac[20];                /* its key on a retail console */
        nc_cert_hmac(i < 0 ? sig_key : alt_keys[i], 16, mac);
        add_key(g.title, &g.ntitle, mac, k_zero);
        g.ids[g.nids++] = id;
    }
    if (!g.nids) {
        return;
    }
    mid_of(&g.ours[TITLE], k_zero);
    mid_of(&g.ours[CONSOLE], g.our_hd);
    for (int i = 0; i < g.ntitle; i++) {
        mid_of(&g.as_title[i], g.title[i]);
    }
    for (int i = 0; i < g.nhd; i++) {
        mid_of(&g.as_hd[i], g.hd[i]);
    }
    g.on = true;
    nc_log("xbased-native", "saves: this game has some of another console, their signatures checked with its keys");
}

/* ---- the signatures the saves hold: each 4-byte word of theirs in a map of
 * bits by its hash. A signature at any place has four whole words at least,
 * all four in the map by chance once in thousands of times at worst. */

static uint32_t word_bit(const uint8_t *p)
{
    uint32_t w;
    memcpy(&w, p, 4);
    return w * 2654435761u >> g.shift;
}

static void index_file(const char *path)
{
    static uint8_t buf[BUF];
    FILE *f = fopen(path, "rb");
    size_t n;
    while (f && (n = fread(buf, 1, BUF, f)) >= 4) {
        for (size_t i = 0; i + 4 <= n; i += 4) {
            const uint32_t b = word_bit(buf + i);
            g.bits[b >> 5] |= 1u << (b & 31);
        }
    }
    if (f) {
        fclose(f);
    }
}

/* The files under dir up to most bytes each: their sizes together, and with
 * add into the map. Downloads and updates ($c, $u) have signatures of their own. */
static uint64_t each_file(const char *dir, int depth, uint64_t most, bool add)
{
    uint64_t all = 0;
    DIR *d = depth < 8 ? opendir(dir) : NULL;
    struct dirent *de;
    while (d && (de = readdir(d))) {
        char p[1200];
        struct stat st;
        if (de->d_name[0] == '.' || de->d_name[0] == '$') {
            continue;
        }
        snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
        if (stat(p, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            all += each_file(p, depth + 1, most, add);
        } else if ((uint64_t)st.st_size <= most) {
            all += (uint64_t)st.st_size;
            if (add) {
                index_file(p);
            }
        }
    }
    if (d) {
        closedir(d);
    }
    return all;
}

/* The titles' folders in dir (the disk's UDATA and TDATA, the memory unit). */
static uint64_t each_title(const char *dir, uint64_t most, bool add)
{
    uint64_t all = 0;
    DIR *d = opendir(dir);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        char *end;
        const uint32_t id = (uint32_t)strtoul(de->d_name, &end, 16);
        for (int i = 0; strlen(de->d_name) == 8 && !*end && i < g.nids; i++) {
            if (g.ids[i] == id) {
                char p[1100];
                snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
                all += each_file(p, 0, most, add);
            }
        }
    }
    if (d) {
        closedir(d);
    }
    return all;
}

static uint64_t each_save(uint64_t most, bool add)
{
    char p[900];
    snprintf(p, sizeof(p), "%s/../mu", g.hdd);
    uint64_t all = each_title(p, most, add);
    snprintf(p, sizeof(p), "%s/Partition1", g.hdd);
    DIR *d = opendir(p);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        if (!strcasecmp(de->d_name, "UDATA") || !strcasecmp(de->d_name, "TDATA")) {
            snprintf(p, sizeof(p), "%s/Partition1/%s", g.hdd, de->d_name);
            all += each_title(p, most, add);
        }
    }
    if (d) {
        closedir(d);
    }
    return all;
}

static void index_saves(void)
{
    g.indexed = true;
    uint64_t most = MAX_FILE, all = each_save(most, false);
    while (all > MAX_ALL && most > (1u << 20)) {
        most /= 2;
        all = each_save(most, false);
    }
    unsigned bits = 20;                 /* sixteen bits a word, 128 KiB to 16 MiB */
    while (bits < 27 && (1ull << bits) < all * 4) {
        bits++;
    }
    g.shift = 32 - bits;
    g.bits = calloc((size_t)1 << (bits - 5), sizeof(uint32_t));
    if (g.bits) {
        each_save(most, true);
    }
}

static bool in_saves(const uint8_t sig[20])
{
    for (int k = 0; g.bits && k < 4; k++) {
        bool all = true;
        for (int i = k; all && i + 4 <= 20; i += 4) {
            const uint32_t b = word_bit(sig + i);
            all = g.bits[b >> 5] >> (b & 31) & 1;
        }
        if (all) {
            return true;
        }
    }
    return false;
}

/* out, xbased's signature, or the one of by that is in the saves when it
 * isn't. */
static void answer(uint8_t out[20], uint8_t (*by)[20], int n)
{
    if (!g.indexed) {
        index_saves();
    }
    if (in_saves(out)) {
        return;
    }
    for (int i = 0; i < n; i++) {
        if (in_saves(by[i])) {
            memcpy(out, by[i], 20);
            if (!g.told) {
                g.told = true;
                nc_log("xbased-native", "saves: one of another console accepted");
            }
            return;
        }
    }
}

/* ---- the game's hashes */

static const Outcome *outcome_of(const Outcome *list, int key, const uint8_t msg[20])
{
    for (int i = 0; i < KEEP; i++) {
        if (list[i].key == key && !memcmp(list[i].ours, msg, 20)) {
            return &list[i];
        }
    }
    return NULL;
}

/* The roaming signature the game gets, inner the inner digest under each of
 * the other title keys. */
static void give_roaming(const uint8_t (*inner)[20], uint8_t out[20])
{
    Outcome *o = &g.given[g.ngiven++ % KEEP];
    o->key = TITLE;
    memcpy(o->by[0], out, 20);
    for (int i = 0; i < g.ntitle; i++) {
        mid_end(&g.as_title[i].out, inner[i], o->by[1 + i]);
    }
    answer(out, o->by + 1, g.ntitle);
    memcpy(o->ours, out, 20);
}

/* The one locked to the console, by the roaming signature under each title key. */
static void give_locked(const uint8_t (*by)[20], uint8_t out[20])
{
    uint8_t sig[KEYS * (1 + KEYS)][20];
    int n = 0;
    for (int h = 0; h < g.nhd; h++) {
        for (int i = 0; i <= g.ntitle; i++) {
            uint8_t in[20];
            mid_end(&g.as_hd[h].in, by[i], in);
            mid_end(&g.as_hd[h].out, in, sig[n++]);
        }
    }
    answer(out, sig, n);
}

static Under *under_way(uint32_t ctx)
{
    for (int i = 0; i < UNDER; i++) {
        if (ctx && g.under[i].ctx == ctx) {
            return &g.under[i];
        }
    }
    return NULL;
}

/* A context's first block done: under one of xbased's keys, or not. */
static Under *under_begin(uint32_t ctx, const NcSha1 *s)
{
    Under *u = under_way(ctx);
    if (u) {
        u->ctx = 0;                     /* (what the same place held before) */
    }
    for (int i = 0; i < 4; i++) {
        const Mid *m = &g.ours[i >> 1];
        if (memcmp(s->h, (i & 1 ? &m->out : &m->in)->h, sizeof(s->h))) {
            continue;
        }
        u = &g.under[g.nunder++ % UNDER];
        *u = (Under){.ctx = ctx, .len = s->len, .key = i >> 1, .outer = i & 1};
        for (int j = 0; i == 0 && j < g.ntitle; j++) {
            u->as[j] = g.as_title[j].in;
        }
        return u;
    }
    return NULL;
}

void nc_save_sig_update(uint32_t ctx, NcSha1 *s, const uint8_t *d, size_t n)
{
    if (!g.on) {
        nc_sha1_update(s, d, n);
        return;
    }
    Under *u = s->len < 64 ? NULL : under_way(ctx);
    if (u && u->len != s->len) {
        u = NULL;
    }
    if (s->len < 64 && s->len + n >= 64) {
        const size_t first = 64 - (size_t)s->len;
        nc_sha1_update(s, d, first);
        d += first;
        n -= first;
        u = under_begin(ctx, s);
    }
    nc_sha1_update(s, d, n);
    if (!u) {
        return;
    }
    u->len = s->len;
    if (u->key == TITLE && !u->outer) {
        for (int i = 0; i < g.ntitle; i++) {
            nc_sha1_update(&u->as[i], d, n);
        }
    } else {
        if (u->got + (uint64_t)n <= sizeof(u->msg)) {
            memcpy(u->msg + u->got, d, n);
            u->got += (unsigned)n;
        } else {
            u->got = sizeof(u->msg) + 1;                /* longer than a signature */
        }
    }
}

void nc_save_sig_final(uint32_t ctx, NcSha1 *s, uint8_t out[20])
{
    Under *u = g.on && s->len >= 64 ? under_way(ctx) : NULL;
    const bool same = u && u->len == s->len;
    nc_sha1_final(s, out);
    if (!same) {
        return;
    }
    u->ctx = 0;
    if (u->outer) {
        const Outcome *in = u->got == 20 ? outcome_of(g.inner, u->key, u->msg) : NULL;
        if (in && u->key == TITLE) {
            give_roaming(in->by, out);
        } else if (in) {
            give_locked(in->by, out);
        }
        return;
    }
    const Outcome *of = u->key == CONSOLE && u->got == 20 ? outcome_of(g.given, TITLE, u->msg) : NULL;
    if (u->key == CONSOLE && !of) {
        return;                         /* the HD key over something else */
    }
    Outcome *o = &g.inner[g.ninner++ % KEEP];
    o->key = u->key;
    memcpy(o->ours, out, 20);
    if (of) {
        memcpy(o->by, of->by, sizeof(o->by));
    } else {
        for (int i = 0; i < g.ntitle; i++) {
            nc_sha1_final(&u->as[i], o->by[i]);
        }
    }
}

void nc_save_sig_hmac(const uint8_t *key, size_t key_len, const uint8_t *in1, size_t len1, const uint8_t *in2,
                      size_t len2, uint8_t out[20])
{
    uint8_t inner[KEYS][20], msg[20];
    const bool title = g.on && key_len == 16 && !memcmp(key, k_zero, 16);
    const bool console = g.on && key_len == 16 && !memcmp(key, g.our_hd, 16) && len1 + len2 == 20;
    if (title) {                        /* (before the digest goes out: it may go over the data) */
        for (int i = 0; i < g.ntitle; i++) {
            NcSha1 s = g.as_title[i].in;
            nc_sha1_update(&s, in1, len1);
            nc_sha1_update(&s, in2, len2);
            nc_sha1_final(&s, inner[i]);
        }
    } else if (console) {
        for (size_t i = 0; i < sizeof(msg); i++) {
            msg[i] = i < len1 ? in1[i] : in2[i - len1];
        }
    }
    nc_hmac_sha1(key, key_len, in1, len1, in2, len2, out);
    if (title) {
        give_roaming(inner, out);
    } else if (console) {
        const Outcome *of = outcome_of(g.given, TITLE, msg);
        if (of) {
            give_locked(of->by, out);
        }
    }
}
