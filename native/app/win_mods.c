/*
 * xbased (xbased for PC) — the run's mods and cheats (mods/README.md): the
 * manifest the core reads (native/core/mods.h), written from the mods
 * folder beside the executable.
 *
 * A disc's folders: mods/<TITLE ID>.<version> (its default.xbe's
 * certificate) and mods/<TITLE ID> (any release), beside the executable
 * (the ones that ship) and in the data folder (the user's own). A mod is a
 * folder with a mod.txt, an .ips file: the usual patch of default.xbe
 * (file offsets, as Lunar IPS applies it), its name the file's, or a .jmp
 * file (Jay's Magic Patcher's, mod_jmp.c), also in mods/ itself for the
 * title its header names (#391). A mod is on
 * when an option names it, "mod=<id>" ("mod=*": all of the game's), a
 * cheat with "cheat=<name>". Every mod's patches are listed, an off one's
 * as patchoff (a savestate made with it on gets the disc's bytes back).
 */
#include "native/app/win_mods.h"
#include "native/app/mod_fit.h"
#include "native/app/mod_jmp.h"
#include "native/core/mods.h"
#include "native/core/xdvdfs.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "native/app/desk.h"
#include "native/app/ui/config.h"

#include <SDL3/SDL.h>

#include "native/net/share.h"

#define MAX_MODS 64

typedef struct {
    char id[160];
    char name[256];
    char dir[MAX_PATH * 2];     /* the folder it's in */
    char ext[8];                /* a patch file's extension (.ips, .jmp, as the file has it) */
    int refresh;
    bool on, ips, jmp;          /* ips: dir/<id>.ips; jmp: dir/<id><ext> */
} Mod;

static bool opt_has(char **opts, int n, const char *kind, const char *value)
{
    const size_t k = strlen(kind);
    for (int i = 0; i < n; i++) {
        if (!strncmp(opts[i], kind, k) && opts[i][k] == '=' &&
            (!strcasecmp(opts[i] + k + 1, value) || !strcmp(opts[i] + k + 1, "*"))) {
            return true;
        }
    }
    return false;
}

/* Game Vault's Patches choice for this game (its link's patches=, kept in XBASED_GVPATCHES: "60fps,widescreen" or
 * "none"): the same patches as Game Vault's xemu, which come from these files (gv-patches/import_ips.py names them by
 * the file's name: "60 FPS.ips" is 60fps, the widescreen database's widescreen). Returns whether the kind is chosen. */
static const char *gv_kind(const char *id)
{
    static const struct { const char *start, *kind; } k[] = {
        {"60 fps", "60fps"}, {"120 fps", "120fps"}, {"widescreen", "widescreen"}, {"480p", "480p"},
        {"draw distance", "draw-distance"}, {"invert camera", "invert-camera"}, {"force high lod", "high-lod"},
    };
    if (!strcmp(id, "widescreen-db")) {
        return "widescreen";
    }
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (!strncasecmp(id, k[i].start, strlen(k[i].start))) {
            return k[i].kind;
        }
    }
    return NULL;
}

static bool gv_chosen(const char *id)
{
    const char *list = getenv("XBASED_GVPATCHES"), *kind = gv_kind(id);
    if (!list || !kind) {
        return false;
    }
    const size_t n = strlen(kind);
    for (const char *p = list; *p;) {
        const char *e = strchr(p, ',');
        const size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == n && !strncmp(p, kind, n)) {
            return true;
        }
        p += l + (e ? 1 : 0);
    }
    return false;
}

/* The disc's game key: title ID and certificate version (54430006.6). */
static bool game_key(int disc_fd, char *key, size_t n)
{
    const int fd = dup(disc_fd);
    if (fd < 0) {
        return false;
    }
    NcDisc d;
    memset(&d, 0, sizeof(d));
    if (!nc_disc_open(&d, fd)) {
        close(fd);
        return false;
    }
    NcDiscFile f;
    uint8_t h[0x1000];
    bool ok = false;
    if (nc_disc_find(&d, "default.xbe", &f) && f.size >= sizeof(h) && nc_disc_read(&d, &f, 0, h, sizeof(h)) &&
        !memcmp(h, "XBEH", 4)) {
        uint32_t base, cert;
        memcpy(&base, h + 0x104, 4);
        memcpy(&cert, h + 0x118, 4);
        const uint32_t c = cert - base;
        if (c + 0xB0 <= sizeof(h)) {
            uint32_t tid, ver;
            memcpy(&tid, h + c + 8, 4);
            memcpy(&ver, h + c + 0xAC, 4);
            snprintf(key, n, "%08X.%u", tid, ver);
            ok = true;
        }
    }
    nc_disc_close(&d);
    return ok;
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = 0;
    }
    return s;
}

/* A "key: value" header line's key (letters only), lower-cased into k. */
static const char *header(char *line, char *k, size_t kn)
{
    char *colon = strchr(line, ':');
    if (!colon || colon == line || (size_t)(colon - line) >= kn) {
        return NULL;
    }
    for (char *p = line; p < colon; p++) {
        if (!isalpha((unsigned char)*p)) {
            return NULL;
        }
        k[p - line] = (char)tolower((unsigned char)*p);
    }
    k[colon - line] = 0;
    return trim(colon + 1);
}

/* A mod's files/ folder: each file as a disc path over the disc. */
static void list_files(FILE *out, const char *root, const char *rel)
{
    char pattern[MAX_PATH * 2];
    snprintf(pattern, sizeof(pattern), "%s/%s%s*", root, rel, rel[0] ? "/" : "");
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) {
            continue;
        }
        char sub[MAX_PATH * 2];
        snprintf(sub, sizeof(sub), "%s%s%s", rel, rel[0] ? "\\" : "", fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            list_files(out, root, sub);
        } else {
            /* the disc's path with its backslashes; the host's with '/' (Windows takes both) */
            char host[MAX_PATH * 2];
            snprintf(host, sizeof(host), "%s/%s", root, sub);
            for (char *c = host; *c; c++) {
                if (*c == '\\') {
                    *c = '/';
                }
            }
            fprintf(out, "file\t%s\t%s\n", sub, host);
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

static int mod_cmp(const void *a, const void *b)
{
    return strcasecmp(((const Mod *)a)->id, ((const Mod *)b)->id);
}

/* A folder's mods: subfolders with a mod.txt, .ips and .jmp files (an id
 * met before, in an earlier folder, is that one); in mods/ itself (title:
 * the disc's), only the .jmp files that name its title */
static void scan_mods(const char *dir, Mod *mods, int *n, uint32_t title)
{
    char pattern[MAX_PATH * 2 + 4];
    snprintf(pattern, sizeof(pattern), "%s/*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    while (h != INVALID_HANDLE_VALUE && *n < MAX_MODS) {
        const size_t len = strlen(fd.cFileName);
        const bool file = !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
        bool sub = !file && fd.cFileName[0] != '.';
        bool ips = file && len > 4 && !strcasecmp(fd.cFileName + len - 4, ".ips");
        bool jmp = file && nc_jmp_name(fd.cFileName);
        if (title) {
            char path[MAX_PATH * 2 + 4];
            snprintf(path, sizeof(path), "%s/%s", dir, fd.cFileName);
            sub = ips = false;
            jmp = jmp && nc_jmp_title(path) == title;
        }
        if (sub || ips || jmp) {
            Mod *m = &mods[*n];
            memset(m, 0, sizeof(*m));
            snprintf(m->id, sizeof(m->id), "%.*s", (int)(ips || jmp ? len - 4 : len), fd.cFileName);
            snprintf(m->dir, sizeof(m->dir), "%s", dir);
            snprintf(m->ext, sizeof(m->ext), "%s", ips || jmp ? fd.cFileName + len - 4 : "");
            m->ips = ips;
            m->jmp = jmp;
            bool dup = false;
            for (int i = 0; i < *n; i++) {
                dup |= !strcasecmp(mods[i].id, m->id);
            }
            if (!dup) {
                (*n)++;
            }
        }
        if (!FindNextFileA(h, &fd)) {
            break;
        }
    }
    if (h != INVALID_HANDLE_VALUE) {
        FindClose(h);
    }
}

/* An IPS patch of default.xbe as the manifest's patch lines: each record's
 * file offset at the address it loads at (the headers at the base, a
 * section's raw bytes at its address). Returns the records, -1 if it isn't
 * one. */
static int ips_patches(FILE *out, int disc_fd, const char *path, const char *id, bool on)
{
    size_t len = 0;
    uint8_t *p = SDL_LoadFile(path, &len);
    if (!p || len < 8 || memcmp(p, "PATCH", 5)) {
        SDL_free(p);
        nc_log("xbased-mods", "%s: not an IPS patch", path);
        return -1;
    }
    /* default.xbe's headers: the base, the sections' raw ranges */
    const int fd = dup(disc_fd);
    NcDisc d;
    memset(&d, 0, sizeof(d));
    uint8_t *hdr = NULL;
    uint32_t hsize = 0, base = 0;
    if (fd >= 0 && nc_disc_open(&d, fd)) {
        NcDiscFile f;
        uint8_t h0[0x180];
        if (nc_disc_find(&d, "default.xbe", &f) && nc_disc_read(&d, &f, 0, h0, sizeof(h0)) && !memcmp(h0, "XBEH", 4)) {
            memcpy(&base, h0 + 0x104, 4);
            memcpy(&hsize, h0 + 0x108, 4);
            if (hsize >= sizeof(h0) && hsize < (8u << 20)) {
                hdr = malloc(hsize);
                if (hdr && !nc_disc_read(&d, &f, 0, hdr, hsize)) {
                    free(hdr);
                    hdr = NULL;
                }
            }
        }
        nc_disc_close(&d);
    } else if (fd >= 0) {
        close(fd);
    }
    if (!hdr) {
        SDL_free(p);
        return -1;
    }
    uint32_t nsec = 0, secs = 0;
    memcpy(&nsec, hdr + 0x11C, 4);
    memcpy(&secs, hdr + 0x120, 4);
    secs -= base;
    static uint8_t rle[0x10000];
    int recs = 0;
    size_t at = 5;
    while (at + 5 <= len && memcmp(p + at, "EOF", 3)) {
        const uint32_t off = (uint32_t)p[at] << 16 | (uint32_t)p[at + 1] << 8 | p[at + 2];
        uint32_t size = (uint32_t)p[at + 3] << 8 | p[at + 4];
        at += 5;
        const uint8_t *bytes = p + at;
        if (size == 0) {    /* a run: count, the byte */
            if (at + 3 > len) {
                break;
            }
            size = (uint32_t)p[at] << 8 | p[at + 1];
            memset(rle, p[at + 2], size);
            bytes = rle;
            at += 3;
        } else {
            if (at + size > len) {
                break;
            }
            at += size;
        }
        recs++;
        /* byte by byte to its address, in lines of up to 32 bytes in a row */
        uint32_t line_va = 0, line_n = 0;
        char line[32 * 3 + 8] = "";
        for (uint32_t i = 0; i <= size; i++) {
            uint32_t va = 0;
            bool mapped = false;
            if (i < size) {
                const uint32_t o = off + i;
                if (o < hsize) {
                    va = base + o;
                    mapped = true;
                }
                for (uint32_t k = 0; !mapped && k < nsec && secs + (k + 1) * 0x38 <= hsize; k++) {
                    const uint8_t *sh = hdr + secs + k * 0x38;
                    uint32_t sva, raw, rsize;
                    memcpy(&sva, sh + 4, 4);
                    memcpy(&raw, sh + 0xC, 4);
                    memcpy(&rsize, sh + 0x10, 4);
                    if (o >= raw && o < raw + rsize) {
                        va = sva + (o - raw);
                        mapped = true;
                    }
                }
            }
            if (line_n && (i == size || !mapped || va != line_va + line_n || line_n == 32)) {
                fprintf(out, "%s\tdefault.xbe\t%s\t0x%08X:%s\n", on ? "patch" : "patchoff", id, line_va, line);
                line_n = 0;
            }
            if (i < size && mapped) {
                if (!line_n) {
                    line_va = va;
                    line[0] = 0;
                }
                snprintf(line + strlen(line), sizeof(line) - strlen(line), " %02X", bytes[i]);
                line_n++;
            }
        }
    }
    free(hdr);
    SDL_free(p);
    return recs;
}

/* default.xbe whole from the disc (*len bytes), NULL if it can't be read */
static uint8_t *read_xbe(int disc_fd, uint32_t *len)
{
    const int fd = dup(disc_fd);
    NcDisc d;
    memset(&d, 0, sizeof(d));
    uint8_t *x = NULL;
    if (fd >= 0 && nc_disc_open(&d, fd)) {
        NcDiscFile f;
        if (nc_disc_find(&d, "default.xbe", &f) && f.size >= 0x1000 && f.size < (64u << 20)) {
            x = malloc(f.size);
            if (x && !nc_disc_read(&d, &f, 0, x, f.size)) {
                free(x);
                x = NULL;
            }
            *len = f.size;
        }
        nc_disc_close(&d);
    } else if (fd >= 0) {
        close(fd);
    }
    return x && !memcmp(x, "XBEH", 4) ? x : (free(x), NULL);
}

/* OgXHD's widescreen database (mods/widescreen.dat, icup321's
 * XboxGraphicalPatches): ":<title id>" then pairs of lines, the bytes to
 * find in the game's XBE and what replaces them; "'" a comment. Each pair's
 * hex strings for title_id into find/repl, NULL when the title has none. */
/* A pattern up to WS_MAX bytes (the database's longest is 337), a line up to
 * WS_LINE characters. At 96 bytes and 512 characters 15 of its titles' longer
 * patterns were cut, the bytes found and written only up to there: Phantom
 * Dust's second (142 bytes, code moved to make room for a multiply) was half
 * written, the rest of its function left as it was, and the game died at once. */
#define WS_MAX 512
#define WS_LINE (WS_MAX * 2 + 64)

typedef struct {
    int n;
    uint8_t find[64][WS_MAX], repl[64][WS_MAX];
    int len[64];
} WsPatch;

static int hexbytes(const char *s, uint8_t *out, int max)
{
    int n = 0;
    for (; isxdigit((unsigned char)s[0]) && isxdigit((unsigned char)s[1]) && n < max; s += 2) {
        char b[3] = {s[0], s[1], 0};
        out[n++] = (uint8_t)strtoul(b, NULL, 16);
    }
    return n;
}

static bool widescreen_db(const char *exe_dir, uint32_t title_id, WsPatch *w)
{
    char path[MAX_PATH * 2];
    snprintf(path, sizeof(path), "%smods/widescreen.dat", exe_dir);
    FILE *f = fopen(path, "r");
    if (!f) {
        return false;
    }
    char want[16];
    snprintf(want, sizeof(want), ":%08x", title_id);
    static char line[WS_LINE], prev[WS_LINE];
    prev[0] = 0;
    bool in = false;
    memset(w, 0, sizeof(*w));
    while (fgets(line, sizeof(line), f)) {
        char *s = trim(line);
        if (!s[0] || s[0] == '\'') {
            continue;
        }
        if (s[0] == ':') {
            if (in) {
                break;
            }
            in = !strcasecmp(s, want);
            prev[0] = 0;
            continue;
        }
        if (!in) {
            continue;
        }
        if (!prev[0]) {
            snprintf(prev, sizeof(prev), "%s", s);
            continue;
        }
        if (w->n < 64) {
            const int a = hexbytes(prev, w->find[w->n], WS_MAX), b = hexbytes(s, w->repl[w->n], WS_MAX);
            if (a && a == b) {
                w->len[w->n++] = a;
            }
        }
        prev[0] = 0;
    }
    fclose(f);
    return w->n > 0;
}

/* Whether pattern p goes on with the code pattern p - 1 writes: a function
 * made longer, all of it moved on, comes in pieces, each of which starts with
 * the bytes the one before pushed out. */
static bool goes_on(const WsPatch *w, int p)
{
    for (int k = 1; p > 0 && k + 8 <= w->len[p] && k < w->len[p - 1]; k++) {
        if (!memcmp(w->repl[p], w->find[p - 1] + w->len[p - 1] - k, (size_t)k) &&
            !memcmp(w->repl[p] + k, w->find[p], (size_t)(w->len[p] - k))) {
            return true;
        }
    }
    return false;
}

static const uint8_t *find_bytes(const uint8_t *s, const uint8_t *end, const uint8_t *what, size_t len)
{
    while (end - s >= (ptrdiff_t)len && (s = memchr(s, what[0], (size_t)(end - s) - len + 1))) {
        if (!memcmp(s, what, len)) {
            return s;
        }
        s++;
    }
    return NULL;
}

/* The database's patches for this disc as the manifest's lines (out NULL:
 * none), each match of a pair's bytes in a section of default.xbe written
 * with its old bytes checked (old -> new): the patterns are found, not
 * placed, so a release the database wasn't made from gets them only where
 * they are. How many matches; 0 too when a function's pieces are only partly
 * there (The Lord of the Rings: The Third Age's European disc, where the ones
 * with an address in them differ: half of it moved, the game died at once). */
static int widescreen_patches(FILE *out, int disc_fd, const WsPatch *w, const char *id, bool on)
{
    uint32_t len = 0;
    uint8_t *x = read_xbe(disc_fd, &len);
    if (!x) {
        return 0;
    }
    uint32_t base, nsec, secs;
    memcpy(&base, x + 0x104, 4);
    memcpy(&nsec, x + 0x11C, 4);
    memcpy(&secs, x + 0x120, 4);
    secs -= base;
    struct {
        uint32_t va;
        int p;
    } hit[256];
    int hits = 0;
    bool found[64] = {false};
    for (uint32_t k = 0; k < nsec && k < 256 && secs + (k + 1) * 0x38 <= len; k++) {
        const uint8_t *sh = x + secs + k * 0x38;
        uint32_t sva, raw, rsize;
        memcpy(&sva, sh + 4, 4);
        memcpy(&raw, sh + 0xC, 4);
        memcpy(&rsize, sh + 0x10, 4);
        if (raw >= len || rsize > len - raw) {
            continue;
        }
        const uint8_t *const from = x + raw;
        for (int p = 0; p < w->n; p++) {
            for (const uint8_t *s = from; hits < 256 && (s = find_bytes(s, from + rsize, w->find[p], (size_t)w->len[p]));
                 s += w->len[p]) {
                hit[hits].va = sva + (uint32_t)(s - from);
                hit[hits++].p = p;
                found[p] = true;
            }
        }
    }
    free(x);
    for (int p = 1; p < w->n; p++) {
        if (found[p] != found[p - 1] && goes_on(w, p)) {
            return 0;
        }
    }
    for (int h = 0; out && h < hits; h++) {
        const int p = hit[h].p;
        static char line[WS_MAX * 6 + 32];
        int n = snprintf(line, sizeof(line), "0x%08X:", hit[h].va);
        for (int i = 0; i < w->len[p]; i++) {
            n += snprintf(line + n, sizeof(line) - (size_t)n, " %02X", w->find[p][i]);
        }
        n += snprintf(line + n, sizeof(line) - (size_t)n, " ->");
        for (int i = 0; i < w->len[p]; i++) {
            n += snprintf(line + n, sizeof(line) - (size_t)n, " %02X", w->repl[p][i]);
        }
        fprintf(out, "%s\tdefault.xbe\t%s\t%s\n", on ? "patch" : "patchoff", id, line);
    }
    return hits;
}

bool nc_win_mods_ws_fits(const char *exe_dir, int disc_fd, uint32_t title_id)
{
    static WsPatch w;
    return widescreen_db(exe_dir, title_id, &w) && widescreen_patches(NULL, disc_fd, &w, "", false) > 0;
}

/* Windows' update unpacks the new package over the folder and deletes
 * nothing, so a patch the database took away from a release would stay
 * offered: one made for another release's executable (Grand Theft Auto: San
 * Andreas's 60 FPS patch crashed its European Classics release while
 * loading), or one the game breaks with (Vice City's 60 FPS patch, #903). So
 * would a cheat file it took away (one that patches without checking the
 * build it was made for). The package lists those (mods/removed.txt,
 * cheats/removed.txt: "<title id>/<file> <size> <FNV-1a 64>"); each is
 * deleted while it is still that copy, never a file of the same name the
 * user changed or put there, and its folder when that leaves it empty. */
static void cleanup_list(const char *exe_dir, const char *kind, const char *what)
{
    char list[MAX_PATH * 2];
    snprintf(list, sizeof(list), "%s%s/removed.txt", exe_dir, kind);
    FILE *f = fopen(list, "r");
    if (!f) {
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0] || line[0] == '#') {
            continue;
        }
        /* the path may hold spaces: the size and hash are the last two words */
        char *hs = strrchr(line, ' ');
        if (!hs) {
            continue;
        }
        *hs++ = 0;
        char *ss = strrchr(line, ' ');
        if (!ss) {
            continue;
        }
        *ss++ = 0;
        if (strstr(line, "..") || line[0] == '/' || line[0] == '\\' || strchr(line, ':')) {
            continue;
        }
        const uint64_t want_hash = strtoull(hs, NULL, 16), want_size = strtoull(ss, NULL, 10);
        char path[MAX_PATH * 2];
        snprintf(path, sizeof(path), "%s%s/%s", exe_dir, kind, line);
        uint64_t h, n;
        if (!fit_file_hash(path, &h, &n) || h != want_hash || n != want_size) {
            continue;
        }
        if (SDL_RemovePath(path)) {
            nc_log("xbased-mods", "%s/%s: %s, removed", kind, line, what);
            char *slash = strrchr(path, '/');
            if (slash) {
                *slash = 0;
                SDL_RemovePath(path);   /* the folder, if that left it empty */
            }
        }
    }
    fclose(f);
}

void nc_win_mods_cleanup(const char *exe_dir)
{
    static bool done;
    if (done) {
        return;
    }
    done = true;
    cleanup_list(exe_dir, "mods", "a patch the database took away");
    cleanup_list(exe_dir, "cheats", "a cheat that patches without checking the game's build");
}

/* A .jmp's offset records, written blind where it names no executable's
 * CRC-32 (a patch for another release's build lands on other code): where
 * they land in code, as the database's IPS patches are checked */
static bool jmp_code_fits(int disc_fd, const char *path, char *why, size_t wn)
{
    size_t len = 0;
    bool crc = false;
    uint8_t *ips = nc_jmp_offsets_ips(path, &len, &crc);
    const bool ok = !ips || crc || fit_ips_code(disc_fd, ips, len, why, wn);
    free(ips);
    return ok;
}

bool nc_win_mods_jmp_fits(int disc_fd, const char *path, JmpInfo *info, char *why, size_t wn)
{
    uint32_t len = 0;
    uint8_t *x = read_xbe(disc_fd, &len);
    FitXbe fx;
    const uint32_t title = x && fit_read_xbe(disc_fd, &fx) ? fx.title_id : 0;
    const bool ok = nc_jmp_lines(path, x, len, title, NULL, "", false, info, why, wn) >= 0 &&
                    jmp_code_fits(disc_fd, path, why, wn);
    free(x);
    return ok;
}

bool nc_win_mods_ips_fits(const char *exe_dir, int disc_fd, const char *dir, const char *id, char *why, size_t wn)
{
    FitXbe x;
    char rel[160], path[MAX_PATH * 2 + 16], db[MAX_PATH * 2];
    if (!fit_read_xbe(disc_fd, &x)) {
        snprintf(why, wn, "no default.xbe");
        return false;
    }
    snprintf(rel, sizeof(rel), "%08X/%s.ips", x.title_id, id);
    snprintf(path, sizeof(path), "%s/%s.ips", dir, id);
    snprintf(db, sizeof(db), "%smods/%08X", exe_dir, x.title_id);
    /* the database's patches were made and tested on the North American
     * releases: on another region's executable, never; and on one that's
     * sold there, only where they fit its code. The user's own are theirs. */
    if (strcmp(dir, db) || !fit_db_patch(exe_dir, rel)) {
        return true;
    }
    if (!(x.regions & FIT_REGION_NA)) {
        snprintf(why, wn, "made for the North American release, and this executable isn't sold there");
        return false;
    }
    size_t len = 0;
    uint8_t *p = SDL_LoadFile(path, &len);
    const bool ok = p && fit_ips_code(disc_fd, p, len, why, wn);
    SDL_free(p);
    return ok;
}

/* A widescreen patch on for the run: the database's, or a .jmp or .ips
 * named so */
static bool g_ws_patch;

bool nc_win_mods_widescreen(void)
{
    return g_ws_patch;
}

/* A patch for the widescreen picture, by its name: a .jmp's kind
 * ("... {Widescreen} (NTSC)"), an .ips's "Widescreen 16-9". */
static bool names_widescreen(const char *id, const char *how)
{
    char low[MAX_PATH];
    size_t i = 0;
    for (; id[i] && i + 1 < sizeof(low); i++) {
        low[i] = (char)tolower((unsigned char)id[i]);
    }
    low[i] = 0;
    return strstr(low, how) != NULL;
}

bool nc_win_mods_prepare(const char *exe_dir, int disc_fd, char **opts, int nopts)
{
    g_ws_patch = false;
    nc_win_mods_cleanup(exe_dir);
    char key[32];
    if (disc_fd < 0 || !game_key(disc_fd, key, sizeof(key))) {
        return false;
    }
    /* the shipped mods, then the user's; a release's folder, then the title's */
    char dirs[4][MAX_PATH * 2];
    snprintf(dirs[0], sizeof(dirs[0]), "%smods/%s", exe_dir, key);
    snprintf(dirs[1], sizeof(dirs[1]), "%smods/%.8s", exe_dir, key);
    snprintf(dirs[2], sizeof(dirs[2]), "%smods/%s", cfg_data_dir(), key);
    snprintf(dirs[3], sizeof(dirs[3]), "%smods/%.8s", cfg_data_dir(), key);
    static Mod mods[MAX_MODS];
    int n = 0;
    const bool portable = !strcmp(cfg_data_dir(), exe_dir);   /* the one folder */
    for (int d = 0; d < 4; d++) {
        if (d == 2 && portable) {
            break;
        }
        scan_mods(dirs[d], mods, &n, 0);
    }
    /* .jmp patches put in mods/ itself: the ones for this title */
    const uint32_t title = (uint32_t)strtoul(key, NULL, 16);
    char roots[2][MAX_PATH * 2];
    snprintf(roots[0], sizeof(roots[0]), "%smods", cfg_data_dir());
    snprintf(roots[1], sizeof(roots[1]), "%smods", exe_dir);
    for (int d = 0; d < (portable ? 1 : 2); d++) {
        scan_mods(roots[d], mods, &n, title);
    }
    /* the widescreen database's patches for the title (a mod of its own) */
    static WsPatch ws;
    const bool have_ws = widescreen_db(exe_dir, (uint32_t)strtoul(key, NULL, 16), &ws);
    if (!n && !have_ws && GetFileAttributesA(dirs[0]) == INVALID_FILE_ATTRIBUTES) {
        nc_log("xbased-mods", "%s: no mods or cheats", key);
        return false;
    }
    const char *dir = dirs[0];   /* cheats.txt's */
    qsort(mods, (size_t)n, sizeof(Mod), mod_cmp);

    char manifest[MAX_PATH + 32];
    snprintf(manifest, sizeof(manifest), "%smods_run.txt", cfg_data_dir()); /* writable (an AppImage's folder isn't) */
    FILE *out = fopen(manifest, "w");
    if (!out) {
        return false;
    }
    int on = 0, refresh = 0;
    /* the files of the mods on first (patches read the files they patch) */
    for (int i = 0; i < n; i++) {
        mods[i].on = opt_has(opts, nopts, "mod", mods[i].id);
        if (!mods[i].on && (mods[i].ips || mods[i].jmp) && gv_chosen(mods[i].id)) {
            /* one patch of a kind (a 60 FPS .ips, not also each release's .jmp of the same) */
            bool have = false;
            for (int j = 0; j < i; j++) {
                have |= mods[j].on && gv_kind(mods[j].id) && !strcmp(gv_kind(mods[j].id), gv_kind(mods[i].id));
            }
            mods[i].on = !have;
            if (mods[i].on) {
                nc_log("xbased-mods", "%s mod %s: on (Game Vault's Patches: %s)", key, mods[i].id, gv_kind(mods[i].id));
            }
        }
        snprintf(mods[i].name, sizeof(mods[i].name), "%s", mods[i].id);
        mods[i].refresh = 0;
        on += mods[i].on;
        if (mods[i].on && !mods[i].ips && !mods[i].jmp) {
            char files[MAX_PATH * 2 + 16];
            snprintf(files, sizeof(files), "%s/%s/files", mods[i].dir, mods[i].id);
            list_files(out, files, "");
        }
    }
    uint8_t *xbe = NULL;    /* default.xbe, for the .jmp patches */
    uint32_t xbe_len = 0;
    for (int i = 0; i < n; i++) {
        char path[MAX_PATH * 2 + 16];
        if (mods[i].jmp) {
            snprintf(path, sizeof(path), "%s/%s%s", mods[i].dir, mods[i].id, mods[i].ext);
            if (!xbe) {
                xbe = read_xbe(disc_fd, &xbe_len);
            }
            char why[200] = "";
            const int recs = !jmp_code_fits(disc_fd, path, why, sizeof(why)) ? -1
                             : nc_jmp_lines(path, xbe, xbe_len, title, out, mods[i].id, mods[i].on, NULL, why,
                                            sizeof(why));
            if (recs < 0) {
                nc_log("xbased-mods", "%s patch %s%s: not for this executable (%s), left off", key, mods[i].id,
                       mods[i].ext, why);
                on -= mods[i].on;
                continue;
            }
            nc_log("xbased-mods", "%s patch %s%s (%d records): %s", key, mods[i].id, mods[i].ext, recs,
                   mods[i].on ? "on" : "off (mod=<its name> turns it on)");
            g_ws_patch |= mods[i].on && recs > 0 && names_widescreen(mods[i].id, "{widescreen}");
            continue;
        }
        if (mods[i].ips) {
            snprintf(path, sizeof(path), "%s/%s.ips", mods[i].dir, mods[i].id);
            char why[160] = "";
            if (!nc_win_mods_ips_fits(exe_dir, disc_fd, mods[i].dir, mods[i].id, why, sizeof(why))) {
                /* never applied: listed off (a savestate made with it on gets the disc's bytes back) */
                ips_patches(out, disc_fd, path, mods[i].id, false);
                nc_log("xbased-mods", "%s patch %s.ips: not for this executable (%s), left off", key, mods[i].id, why);
                continue;
            }
            const int recs = ips_patches(out, disc_fd, path, mods[i].id, mods[i].on);
            nc_log("xbased-mods", "%s patch %s.ips (%d records): %s", key, mods[i].id, recs,
                   mods[i].on ? "on" : "off (mod=<its name> turns it on)");
            g_ws_patch |= mods[i].on && recs > 0 && names_widescreen(mods[i].id, "widescreen");
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s/mod.txt", mods[i].dir, mods[i].id);
        FILE *fp = fopen(path, "r");
        if (!fp) {
            continue;
        }
        char raw[1024], xbe[256] = "";
        while (fgets(raw, sizeof(raw), fp)) {
            char *line = trim(raw);
            if (!line[0] || line[0] == '#') {
                continue;
            }
            const size_t len = strlen(line);
            if (line[0] == '[' && line[len - 1] == ']') {
                line[len - 1] = 0;
                snprintf(xbe, sizeof(xbe), "%s", trim(line + 1));
                continue;
            }
            if (xbe[0]) {
                fprintf(out, "%s\t%s\t%s\t%s\n", mods[i].on ? "patch" : "patchoff", xbe, mods[i].id, line);
                continue;
            }
            char k[32];
            const char *v = header(line, k, sizeof(k));
            if (v && !strcmp(k, "name") && v[0]) {
                snprintf(mods[i].name, sizeof(mods[i].name), "%s", v);
            } else if (v && !strcmp(k, "refresh")) {
                mods[i].refresh = atoi(v);
            }
        }
        fclose(fp);
        if (mods[i].on && mods[i].refresh > refresh) {
            refresh = mods[i].refresh;
        }
        nc_log("xbased-mods", "%s mod %s (\"%s\"): %s", key, mods[i].id, mods[i].name,
               mods[i].on ? "on" : "off (mod=<its folder> turns it on)");
    }
    free(xbe);
    if (have_ws) {
        const bool won = opt_has(opts, nopts, "mod", "widescreen-db") || gv_chosen("widescreen-db");
        const int hits = widescreen_patches(out, disc_fd, &ws, "widescreen-db", won);
        on += won && hits > 0;
        g_ws_patch |= won && hits > 0;
        nc_log("xbased-mods", "%s widescreen database: %d matches of its %d patterns in default.xbe: %s", key, hits, ws.n,
               !hits ? "not for this executable" : won ? "on" : "off (mod=widescreen-db turns it on)");
    }
    if (refresh > 0) {
        fprintf(out, "refresh\t%d\n", refresh);
    }

    /* cheats.txt: [name], note:, once, code lines */
    char cpath[MAX_PATH * 2 + 16];
    snprintf(cpath, sizeof(cpath), "%s/cheats.txt", dir);
    FILE *cf = fopen(cpath, "r");
    int cheats = 0;
    if (cf) {
        char raw[1024], name[256] = "", code[64][256];
        int ncode = 0;
        bool once = false;
        for (bool more = true; more;) {
            char *line = NULL;
            more = fgets(raw, sizeof(raw), cf) != NULL;
            if (more) {
                line = trim(raw);
                if (!line[0] || line[0] == '#') {
                    continue;
                }
            }
            const size_t len = line ? strlen(line) : 0;
            const bool head = line && line[0] == '[' && line[len - 1] == ']';
            if ((head || !more) && name[0]) {
                fprintf(out, "cheat\t%d\t%d\t%s\n", opt_has(opts, nopts, "cheat", name) ? 1 : 0, once ? 1 : 0, name);
                for (int i = 0; i < ncode; i++) {
                    fprintf(out, "code\t%s\n", code[i]);
                }
                cheats++;
            }
            if (!more) {
                break;
            }
            if (head) {
                line[len - 1] = 0;
                snprintf(name, sizeof(name), "%s", trim(line + 1));
                ncode = 0;
                once = false;
                continue;
            }
            if (!name[0]) {
                continue;
            }
            char k[32];
            if (header(line, k, sizeof(k)) && !strcmp(k, "note")) {
                continue;
            }
            if (!strcasecmp(line, "once")) {
                once = true;
            } else if (ncode < 64) {
                snprintf(code[ncode++], sizeof(code[0]), "%s", line);
            }
        }
        fclose(cf);
    }
    fclose(out);
    nc_mods_set_manifest(manifest);
    nc_log("xbased-mods", "%s: %d of %d mods on, %d cheats (manifest %s)", key, on, n, cheats, manifest);
    return true;
}
