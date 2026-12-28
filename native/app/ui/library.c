/*
 * xbased front end — the game library (library.h).
 *
 * The cache (<data>/covers/library.txt, cache_load): a line a file, so the
 * library shows at once and a scan reads only new or changed images; their
 * title icons (<key>.icon.png) beside. Box
 * art (<key>.png) comes from libretro-thumbnails' list of names, matched
 * to the game's title by its words, preferring the disc's region.
 */
#include "native/app/ui/library.h"
#include "native/app/ui/config.h"
#include "native/app/ui/title_names.h"
#include "native/app/ui/ui.h"
#include "native/core/cci_image.h"
#include "native/core/fold_image.h"
#include "native/arcade/fatx.h"
#include "native/arcade/gdrom.h"
#include "native/arcade/pic.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#include "stb_image_write.h"

#include "native/app/share_sdl.h"

#define MAX_GAMES 16384     /* files: the games and their second copies */
#define HASH_SIZE 32768     /* by_path's slots (a power of two, over MAX_GAMES) */
#define THUMBS "https://raw.githubusercontent.com/libretro-thumbnails/Microsoft_-_Xbox/master/Named_Boxarts/"
#define TREE "https://api.github.com/repos/libretro-thumbnails/Microsoft_-_Xbox/git/trees/master?recursive=1"

struct ScanArgs;

static struct {
    SDL_Mutex *mu;
    SDL_Mutex *names_mu;            /* names_load's: the fetch thread's and the picker's */
    LibGame *games[MAX_GAMES];      /* every entry, by title */
    int n;
    LibGame *by_path[HASH_SIZE];    /* the same, by file */
    SDL_Thread *scan, *fetch;
    SDL_AtomicInt scanning, fetching, stop, restart, busy;
    struct ScanArgs *pending;       /* a scan asked for while one ran */
    unsigned pass;                  /* the scan's, counted */
    bool loaded;                    /* the cache's games in */
    char status[160];
    LibGame *queue[MAX_GAMES];      /* box art to fetch */
    int nq;
} L;

/* strsep's: the text up to the next delimiter, *s past it (NULL at the end) */
static char *tok(char **s, const char *delim)
{
    char *t = *s;
    if (!t) {
        return NULL;
    }
    char *e = t + strcspn(t, delim);
    *s = *e ? e + 1 : NULL;
    *e = 0;
    return t;
}

static void covers_dir(char *out, size_t n)
{
    snprintf(out, n, "%scovers", cfg_data_dir());
#ifdef XBASED_UWP
    cfg_make_dir(out);
#else
    SDL_CreateDirectory(out);
#endif
}

static bool is_image_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!SDL_strcasecmp(dot, ".iso") || !SDL_strcasecmp(dot, ".xiso") || !SDL_strcasecmp(dot, ".chd") ||
                   (!SDL_strcasecmp(dot, ".cci") && !nc_cci_later_part(name)));   /* a split one: its first part */
}

/* a GD-ROM's list of its tracks (a Chihiro game's, native/arcade): a small
 * file, its tracks beside it */
static bool is_list_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!SDL_strcasecmp(dot, ".cue") || !SDL_strcasecmp(dot, ".gdi"));
}

/* An extracted game's folder: a default.xbe in it (#214), any spelling (#594) */
static bool is_game_folder(const char *dir)
{
    char p[1200];
    SDL_PathInfo pi;
    return SDL_GetPathInfo(dir, &pi) && pi.type == SDL_PATHTYPE_DIRECTORY && nc_fold_xbe_path(dir, p, sizeof(p));
}

static void icon_path(const XdGame *g, char *out, size_t n)
{
    char d[1100];
    covers_dir(d, sizeof(d));
    snprintf(out, n, "%s/%s.icon.png", d, g->key);
}

/* covers/<key>.png: the cover of a title ID and version (an entry's own,
 * own_path's, before it where it has one) */
static void key_cover_path(const XdGame *g, char *out, size_t n)
{
    char d[1100];
    covers_dir(d, sizeof(d));
    snprintf(out, n, "%s/%s.png", d, g->key);
}

/* covers/<key>.none: the cover taken off by hand, none fetched for it again */
static void key_none_path(const XdGame *g, char *out, size_t n)
{
    char d[1100];
    covers_dir(d, sizeof(d));
    snprintf(out, n, "%s/%s.none", d, g->key);
}

static bool key_cover_none(const XdGame *g)
{
    char p[1200];
    key_none_path(g, p, sizeof(p));
    return SDL_GetPathInfo(p, NULL);
}

/* ------------------------------------------------------------ the user's */

/* playtime.txt: a line a game the user changed, its key, 1 if hidden (else
 * 0), its name ("" for the disc's), then 1 if a favorite, when it was last
 * played (a time_t), how long it has been played in all (seconds) and its
 * place in the user's own order (0 none; these left out by older versions,
 * which read the line's first fields only) */
typedef struct {
    char key[48];       /* user_key's */
    bool hidden, fav;
    char name[128];
    int64_t played, playtime;
    int order;
} Custom;

static Custom *g_custom;
static int g_ncustom;
static bool g_custom_loaded, g_custom_broken, g_show_hidden = true;   /* the Games screen sets it while it draws */

/* <data>/playtime.txt, beside xbased.ini where it's found and backed up with
 * the settings (#587); before it, covers/custom.txt, a folder of art that
 * looks fine to empty: moved over the first time */
static void custom_path(char *out, size_t n)
{
    snprintf(out, n, "%splaytime.txt", cfg_data_dir());
    static bool moved;
    if (!moved) {
        moved = true;
        char d[1100], old[1200];
        covers_dir(d, sizeof(d));
        snprintf(old, sizeof(old), "%s/custom.txt", d);
        if (!SDL_GetPathInfo(out, NULL) && SDL_GetPathInfo(old, NULL) && rename(old, out) != 0) {
            snprintf(out, n, "%s", old);    /* not moved (another drive's folder?): the old one still */
            moved = false;
        }
    }
}

#ifdef XBASED_UWP
/* The next line of a text read whole (its end made 0), NULL past the last */
static char *next_line(char **s)
{
    char *l = *s;
    if (!l || !*l) {
        return NULL;
    }
    char *nl = strchr(l, '\n');
    *s = nl ? nl + 1 : NULL;
    if (nl) {
        *nl = 0;
    }
    l[strcspn(l, "\r")] = 0;
    return l;
}

/* playtime.txt read, no lock held (a file on the Xbox's USB drive takes a
 * quarter second to open: not with the screen waiting for L.mu) */
typedef struct {
    Custom *v;
    int n;
    bool broken;
} CustomRead;

static CustomRead custom_read(void)
{
    CustomRead r = {calloc(MAX_GAMES, sizeof(Custom)), 0, false};
    char p[1200];
    custom_path(p, sizeof(p));
    char *text = SDL_LoadFile(p, NULL);
    if (!text || !r.v) {
        /* there but not readable (in use, say): left alone, not written over */
        r.broken = !r.v || (!text && SDL_GetPathInfo(p, NULL));
        SDL_free(text);
        return r;
    }
    char *s = text;
    for (char *line; r.n < MAX_GAMES && (line = next_line(&s));) {
        char *f = line, *key = tok(&f, "\t"), *hid = tok(&f, "\t"), *name = tok(&f, "\t");
        char *fav = tok(&f, "\t"), *played = tok(&f, "\t"), *playtime = tok(&f, "\t"), *order = tok(&f, "\t");
        if (!key || !*key || !hid) {
            continue;
        }
        Custom *c = &r.v[r.n++];
#else
/* L.mu held */
static void custom_load(void)
{
    if (g_custom_loaded) {
        return;
    }
    g_custom_loaded = true;
    g_custom = calloc(MAX_GAMES, sizeof(Custom));
    char p[1200];
    custom_path(p, sizeof(p));
    FILE *f = fopen(p, "rb");
    if (!f || !g_custom) {
        if (f) {
            fclose(f);
        }
        /* there but not readable (in use, say): left alone, not written over */
        g_custom_broken = !g_custom || SDL_GetPathInfo(p, NULL);
        return;
    }
    char line[400];
    while (g_ncustom < MAX_GAMES && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *s = line, *key = tok(&s, "\t"), *hid = tok(&s, "\t"), *name = tok(&s, "\t");
        char *fav = tok(&s, "\t"), *played = tok(&s, "\t"), *playtime = tok(&s, "\t"), *order = tok(&s, "\t");
        if (!key || !*key || !hid) {
            continue;
        }
        Custom *c = &g_custom[g_ncustom++];
#endif
        snprintf(c->key, sizeof(c->key), "%s", key);
        c->hidden = *hid == '1';
        snprintf(c->name, sizeof(c->name), "%s", name ? name : "");
        c->fav = fav && *fav == '1';
        c->played = played ? strtoll(played, NULL, 10) : 0;
        c->playtime = playtime ? strtoll(playtime, NULL, 10) : 0;
        c->order = order ? atoi(order) : 0;
    }
#ifdef XBASED_UWP
    SDL_free(text);
    return r;
}

/* L.mu held: r (custom_read's) the user's, if they weren't yet */
static void custom_take(CustomRead *r)
{
    if (!g_custom_loaded) {
        g_custom_loaded = true;
        g_custom = r->v;
        g_ncustom = r->n;
        g_custom_broken = r->broken;
        r->v = NULL;
    }
    free(r->v);
    r->v = NULL;
}

/* L.mu held */
static void custom_load(void)
{
    if (!g_custom_loaded) {
        CustomRead r = custom_read();
        custom_take(&r);
    }
}

static Custom *custom_of(const char *key, bool want);

/* playtime.txt as text whole, then in the old one's place: a crash halfway
 * keeps the old */
static void custom_write(const char *t, size_t n)
{
    char p[1200], tmp[1210];
    custom_path(p, sizeof(p));
    snprintf(tmp, sizeof(tmp), "%s.new", p);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        return;
    }
    const bool put = fwrite(t, 1, n, f) == n;
    if (fclose(f) == 0 && put) {
        remove(p);
        rename(tmp, p);
    } else {
        remove(tmp);
    }
}

#ifdef XBASED_UWP
/* The Xbox: playtime.txt written on a thread of its own (a file on the USB
 * drive is the broker's quarter second a step and a save is four: the
 * dashboard stood still 1.4 s as it counted a game's time played, the
 * library's lock held). The newest text alone is written; lib_save_wait
 * waits for it before the app ends or restarts. */
static struct {
    SDL_Mutex *mu;
    SDL_Condition *cv;
    SDL_Thread *th;
    char *text;         /* the newest, not written yet (NULL none) */
    size_t len;
    bool busy;          /* one being written */
} CW;

static int SDLCALL custom_writer(void *arg)
{
    (void)arg;
    SDL_LockMutex(CW.mu);
    for (;;) {
        while (!CW.text) {
            SDL_WaitCondition(CW.cv, CW.mu);
        }
        char *t = CW.text;
        const size_t n = CW.len;
        CW.text = NULL;
        CW.busy = true;
        SDL_UnlockMutex(CW.mu);
        custom_write(t, n);
        free(t);
        SDL_LockMutex(CW.mu);
        CW.busy = false;
        SDL_BroadcastCondition(CW.cv);
    }
    return 0;
}

/* L.mu held: t (allocated, taken) to the writer; false if it has none */
static bool custom_behind(char *t, size_t n)
{
    if (!CW.th) {
        CW.mu = CW.mu ? CW.mu : SDL_CreateMutex();
        CW.cv = CW.cv ? CW.cv : SDL_CreateCondition();
        CW.th = CW.mu && CW.cv ? SDL_CreateThread(custom_writer, "lib.custom", NULL) : NULL;
    }
    if (!CW.th) {
        return false;
    }
    SDL_LockMutex(CW.mu);
    free(CW.text);          /* (an older one not written yet: this one has it all) */
    CW.text = t;
    CW.len = n;
    SDL_SignalCondition(CW.cv);
    SDL_UnlockMutex(CW.mu);
    return true;
}

void lib_save_wait(void)
{
    if (!CW.th) {
        return;
    }
    SDL_LockMutex(CW.mu);
    while (CW.text || CW.busy) {
        SDL_WaitCondition(CW.cv, CW.mu);
    }
    SDL_UnlockMutex(CW.mu);
}
#endif
#else
    fclose(f);
}

static Custom *custom_of(const char *key, bool want);
#endif

/* L.mu held */
static void custom_save(void)
{
    if (g_custom_broken) {
        return;
    }
#ifdef XBASED_UWP
    size_t cap = 4096, n = 0;
    char *t = malloc(cap);
    if (!t) {
#else
    char p[1200], tmp[1210];
    custom_path(p, sizeof(p));
    snprintf(tmp, sizeof(tmp), "%s.new", p);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
#endif
        return;
    }
    for (int i = 0; i < g_ncustom; i++) {
        const Custom *c = &g_custom[i];
        char base[40];
        snprintf(base, sizeof(base), "%s", c->key);
        char *hash = strchr(base, '#');
        if (hash) {
            *hash = 0;
        }
        /* a game's own line kept while an id line it overrides is there */
        if (c->hidden || c->name[0] || c->fav || c->played || c->playtime || c->order ||
            (hash && custom_of(base, false))) {
#ifdef XBASED_UWP
            char line[400];
            const int l = snprintf(line, sizeof(line), "%s\t%d\t%s\t%d\t%lld\t%lld\t%d\n", c->key,
                                   c->hidden ? 1 : 0, c->name, c->fav ? 1 : 0, (long long)c->played,
                                   (long long)c->playtime, c->order);
            if (l <= 0 || (size_t)l >= sizeof(line)) {
                continue;
            }
            if (n + (size_t)l > cap) {
                char *m = realloc(t, cap * 2 + (size_t)l);
                if (!m) {
                    free(t);
                    return;
                }
                t = m;
                cap = cap * 2 + (size_t)l;
            }
            memcpy(t + n, line, (size_t)l);
            n += (size_t)l;
        }
    }
#ifdef XBASED_UWP
    if (custom_behind(t, n)) {
        return;
    }
#endif
    custom_write(t, n);
    free(t);
#else
            fprintf(f, "%s\t%d\t%s\t%d\t%lld\t%lld\t%d\n", c->key, c->hidden ? 1 : 0, c->name, c->fav ? 1 : 0,
                    (long long)c->played, (long long)c->playtime, c->order);
        }
    }
    /* whole, then in the old one's place: a crash halfway keeps the old */
    if (fclose(f) == 0) {
        remove(p);
        rename(tmp, p);
    } else {
        remove(tmp);
    }
#endif
}

/* L.mu held: the user's for key (made if want) */
static Custom *custom_of(const char *key, bool want)
{
    custom_load();
    for (int i = 0; i < g_ncustom; i++) {
        if (!strcmp(g_custom[i].key, key)) {
            return &g_custom[i];
        }
    }
    if (!want || !g_custom || g_ncustom >= MAX_GAMES) {
        return NULL;
    }
    Custom *c = &g_custom[g_ncustom++];
    memset(c, 0, sizeof(*c));
    snprintf(c->key, sizeof(c->key), "%s", key);
    return c;
}

/* The disc's own name (a rename aside) */
static const char *cert_title(const LibGame *g)
{
    return g->orig[0] ? g->orig : g->g.title;
}

const char *lib_disc_name(const LibGame *g)
{
    return cert_title(g);
}

/* g's full name (title_names.h), NULL where the list hasn't one. A disc with
 * no name of its own goes by its file's (xbox_data.c): the list has some of
 * those too. */
static const char *full_name(const LibGame *g)
{
    const char *own = cert_title(g);
    const char *full = title_full_name(g->g.title_id, own, g->g.regions, g->g.version);
    if (!full) {
        char file[128], dir[1024];
        snprintf(dir, sizeof(dir), "%s", g->g.path);
        const size_t n = strlen(dir);
        if (n > 12 && !SDL_strcasecmp(dir + n - 11, "default.xbe")) {
            dir[n - 12] = 0;    /* an extracted game: its folder's name */
        }
        xd_clean_name(dir, file, sizeof(file));
        if (!strcmp(file, own)) {
            full = title_full_name(g->g.title_id, "", g->g.regions, g->g.version);
        }
    }
    return full;
}

/* g shown by the user's name for it, else its full name, else its disc's */
static void name_apply(LibGame *g, const char *user)
{
    char own[sizeof(g->orig)];
    snprintf(own, sizeof(own), "%s", cert_title(g));
    const char *name = user[0] ? user : full_name(g);
    snprintf(g->g.title, sizeof(g->g.title), "%s", name ? name : own);
    snprintf(g->orig, sizeof(g->orig), "%s", strcmp(g->g.title, own) ? own : "");
}

/* The user's key for g: its title id and version, and its disc's name
 * hashed. Prototypes, homebrew and modded discs often share a title id and
 * version with another game (He-Man with an Aliens vs Predator homebrew):
 * keyed by the id alone, hiding one hid both. An older file's line
 * (the id and version alone) still applies to a game with none of its own,
 * and is where a new line starts from. */
static void user_key(const LibGame *g, char *out, size_t n, bool disc)
{
    uint32_t h = 2166136261u;
    for (const unsigned char *t = (const unsigned char *)cert_title(g); *t; t++) {
        h = (h ^ (uint32_t)SDL_tolower(*t)) * 16777619u;
    }
    if (disc && g->g.disc_sig) {
        snprintf(out, n, "%s#%08x#%08x", g->g.key, h, g->g.disc_sig);   /* a modified disc its own */
    } else {
        snprintf(out, n, "%s#%08x", g->g.key, h);
    }
}

/* ------------------------------------------------------------ an entry's own cover
 * Entries that share a title ID and version (a modified disc beside the
 * game's, homebrews with no ID) shared covers/<key>.png: a cover chosen for
 * one was every one's (#671). A cover chosen or taken off for an entry that
 * shares its key is its own, covers/<user key>.png or .none (its disc's
 * name and signature, as its name and hiding are), and stays its own; an
 * entry with none of its own shows the key's, as before. Box art fetched
 * goes to the key's still (its name finds it, not the entry). */

static void own_path(const LibGame *g, const char *ext, char *out, size_t n)
{
    char d[1100], k[48];
    covers_dir(d, sizeof(d));
    user_key(g, k, sizeof(k), true);
    snprintf(out, n, "%s/%s%s", d, k, ext);
}

/* g has a cover of its own, or had it taken off (any thread: looked at) */
static bool own_on_disk(const LibGame *g)
{
    char p[1200];
    own_path(g, ".png", p, sizeof(p));
    if (SDL_GetPathInfo(p, NULL)) {
        return true;
    }
    own_path(g, ".none", p, sizeof(p));
    return SDL_GetPathInfo(p, NULL);
}

/* The UI's thread: the same, looked at once (g->own_cover) */
static bool own_cover(const LibGame *g)
{
    LibGame *m = (LibGame *)g;      /* (the answer kept) */
    if (!m->own_cover) {
        m->own_cover = own_on_disk(g) ? 2 : 1;
    }
    return m->own_cover == 2;
}

/* g's cover, its own or the key's */
static void cover_path(const LibGame *g, char *out, size_t n)
{
    if (own_cover(g)) {
        own_path(g, ".png", out, n);
    } else {
        key_cover_path(&g->g, out, n);
    }
}

static void none_path(const LibGame *g, char *out, size_t n)
{
    if (own_cover(g)) {
        own_path(g, ".none", out, n);
    } else {
        key_none_path(&g->g, out, n);
    }
}

static bool cover_none(const LibGame *g)
{
    if (!own_cover(g)) {
        return key_cover_none(&g->g);
    }
    char p[1200];
    own_path(g, ".none", p, sizeof(p));
    return SDL_GetPathInfo(p, NULL);
}

/* The UI's thread: a cover chosen or taken off for g is its own from now
 * on (true), or the key's: its own already, or another entry of the
 * library has g's key and not its disc */
static bool own_next(const LibGame *g)
{
    if (own_cover(g)) {
        return true;
    }
    if (!L.mu) {
        return false;
    }
    char k[48], k2[48];
    user_key(g, k, sizeof(k), true);
    bool shared = false;
    SDL_LockMutex(L.mu);
    for (int i = 0; i < L.n && !shared; i++) {
        const LibGame *e = L.games[i];
        if (e != g && !e->gone && !e->dup && !strcmp(e->g.key, g->g.key)) {
            user_key(e, k2, sizeof(k2), true);
            shared = strcmp(k, k2) != 0;
        }
    }
    SDL_UnlockMutex(L.mu);
    return shared;
}

/* L.mu held: the user's for g (made if want, from the id's own line) */
static Custom *custom_get(const LibGame *g, bool want)
{
    char k[48], k2[48];
    user_key(g, k, sizeof(k), true);
    user_key(g, k2, sizeof(k2), false);
    Custom *c = custom_of(k, false);
    if (c || !want) {
        if (!c) {
            c = custom_of(k2, false);   /* a line from before the disc's signature */
        }
        return c ? c : custom_of(g->g.key, false);
    }
    const Custom *old = custom_of(k2, false);
    if (!old) {
        old = custom_of(g->g.key, false);
    }
    Custom from = old ? *old : (Custom){0};
    c = custom_of(k, true);
    if (c) {
        c->hidden = from.hidden;
        c->fav = from.fav;
        c->played = from.played;
        c->playtime = from.playtime;
        c->order = from.order;
        snprintf(c->name, sizeof(c->name), "%s", from.name);
    }
    return c;
}

void lib_name_for(const XdGame *x, char *out, size_t n)
{
    LibGame g = {.g = *x};
    SDL_LockMutex(L.mu);
    const Custom *c = custom_get(&g, false);
    name_apply(&g, c ? c->name : "");
    SDL_UnlockMutex(L.mu);
    snprintf(out, n, "%s", g.g.title);
}

void lib_name_of_title(uint32_t title_id, char *name, size_t n)
{
    char own[128];
    snprintf(own, sizeof(own), "%s", name);
    SDL_LockMutex(L.mu);
    const LibGame *same = NULL, *only = NULL;
    bool many = false;      /* the title ID borrowed by another (a homebrew), or two editions */
    for (int i = 0; i < L.n && !same; i++) {
        const LibGame *e = L.games[i];
        if (e->g.title_id != title_id || e->replaced) {
            continue;
        }
        if (title_name_same(cert_title(e), own)) {
            same = e;
        }
        many = many || (only && strcmp(only->g.title, e->g.title));
        only = e;
    }
    const char *full = title_full_name(title_id, own, 0, 0);
    snprintf(name, n, "%s", same ? same->g.title : full ? full : only && !many ? only->g.title : own);
    SDL_UnlockMutex(L.mu);
}

/* L.mu held: a game as the user left it */
static void custom_apply(LibGame *g)
{
    const Custom *c = custom_get(g, false);
    g->hidden = c && c->hidden;
    g->fav = c && c->fav;
    g->played = c ? c->played : 0;
    g->playtime = c ? c->playtime : 0;
    g->order = c ? c->order : 0;
    name_apply(g, c ? c->name : "");
}

/* ------------------------------------------------------------ the entries */

int lib_title_group(const char *t)
{
    for (; *t; t++) {
        const unsigned char c = (unsigned char)*t;
        if (c < 0x80 && isalpha(c)) {
            return toupper(c) - 'A' + 1;
        }
        if (c >= 0x80 || isdigit(c)) {
            return 0;
        }
        /* spaces, quotes and the like before the name: past them */
    }
    return 0;
}

/* numbers and the rest first, then A to Z; the same name: by file */
static int cmp_title(const void *a, const void *b)
{
    const LibGame *x = *(LibGame *const *)a, *y = *(LibGame *const *)b;
    const int gx = lib_title_group(x->g.title), gy = lib_title_group(y->g.title);
    if (gx != gy) {
        return gx - gy;
    }
    const int c = SDL_strcasecmp(x->g.title, y->g.title);
    return c ? c : strcmp(x->g.path, y->g.path);
}

static unsigned path_hash(const char *s)
{
    unsigned h = 2166136261u;
    for (; *s; s++) {
        h = (h ^ (unsigned char)*s) * 16777619u;
    }
    return h;
}

/* L.mu held: the entry of a file */
static LibGame *by_path(const char *path)
{
    for (unsigned h = path_hash(path) & (HASH_SIZE - 1);; h = (h + 1) & (HASH_SIZE - 1)) {
        LibGame *g = L.by_path[h];
        if (!g || !strcmp(g->g.path, path)) {
            return g;
        }
    }
}

/* L.mu held: g in its place by title */
static void insert_sorted(LibGame *g)
{
    int lo = 0, hi = L.n;
    while (lo < hi) {
        const int m = (lo + hi) / 2;
        if (cmp_title(&L.games[m], &g) < 0) {
            lo = m + 1;
        } else {
            hi = m;
        }
    }
    memmove(&L.games[lo + 1], &L.games[lo], (size_t)(L.n - lo) * sizeof(L.games[0]));
    L.games[lo] = g;
    L.n++;
}

/* L.mu held: a new entry (L.n < MAX_GAMES) */
static void insert(LibGame *g)
{
    insert_sorted(g);
    unsigned h = path_hash(g->g.path) & (HASH_SIZE - 1);
    while (L.by_path[h]) {
        h = (h + 1) & (HASH_SIZE - 1);
    }
    L.by_path[h] = g;
}

/* two dumps of one disc, as far as their signatures tell (either unknown: alike) */
static bool same_disc(const LibGame *a, const LibGame *b)
{
    return !a->g.disc_sig || !b->g.disc_sig || a->g.disc_sig == b->g.disc_sig;
}

static bool better(const LibGame *a, const LibGame *b)
{
    if (lib_locked(a) != lib_locked(b)) {
        return !lib_locked(a);  /* a Chihiro game's copy with its MAME file beside it */
    }
    return a->g.size != b->g.size ? a->g.size < b->g.size : strcmp(a->g.path, b->g.path) < 0;
}

/* L.mu held: one entry a game, version and regions shown, the smallest
 * file of those there (an XISO before a full dump of the same disc); a
 * modified disc of the same game (its own signature) an entry of its own */
static void dedupe(LibGame *g)
{
    g->dup = false;
    if (!g->g.title_id) {
        return;
    }
    LibGame *best = NULL;
    for (int i = 0; i < L.n; i++) {
        LibGame *e = L.games[i];
        if (e->g.title_id == g->g.title_id && e->g.version == g->g.version && e->g.regions == g->g.regions &&
            !SDL_strcasecmp(cert_title(e), cert_title(g)) && same_disc(e, g)) {
            e->dup = true;
            if (!e->gone && (!best || better(e, best))) {
                best = e;
            }
        }
    }
    if (best) {
        best->dup = false;
    }
}

static int cmp_key(const void *a, const void *b)
{
    const LibGame *x = *(LibGame *const *)a, *y = *(LibGame *const *)b;
    if (x->g.title_id != y->g.title_id) {
        return x->g.title_id < y->g.title_id ? -1 : 1;
    }
    if (x->g.version != y->g.version) {
        return x->g.version < y->g.version ? -1 : 1;
    }
    if (x->g.regions != y->g.regions) {
        return x->g.regions < y->g.regions ? -1 : 1;
    }
    const int t = SDL_strcasecmp(cert_title(x), cert_title(y));
    if (t) {
        return t;
    }
    if (x->g.disc_sig != y->g.disc_sig) {
        return x->g.disc_sig < y->g.disc_sig ? -1 : 1;
    }
    if (x->gone != y->gone) {
        return x->gone ? 1 : -1;
    }
    return better(x, y) ? -1 : better(y, x) ? 1 : 0;
}

/* L.mu held: dedupe for every game at once */
static void dedupe_all(void)
{
    LibGame **v = malloc((size_t)(L.n ? L.n : 1) * sizeof(*v));
    if (!v) {
        return;
    }
    memcpy(v, L.games, (size_t)L.n * sizeof(*v));
    qsort(v, L.n, sizeof(*v), cmp_key);
    for (int i = 0; i < L.n; i++) {
        const bool first = !i || v[i]->g.title_id != v[i - 1]->g.title_id || v[i]->g.version != v[i - 1]->g.version ||
                           v[i]->g.regions != v[i - 1]->g.regions ||
                           SDL_strcasecmp(cert_title(v[i]), cert_title(v[i - 1])) ||
                           v[i]->g.disc_sig != v[i - 1]->g.disc_sig;
        v[i]->dup = v[i]->g.title_id && (!first || v[i]->gone);
    }
    free(v);
}

static bool shown(const LibGame *g)
{
    return !g->gone && !g->dup && (!g->hidden || g_show_hidden);
}

/* ------------------------------------------------------------ the cache */

/* <data>/covers/library.txt: a line a file (games and second copies) as
 * the last scan left them, its path, size, modification time, title ID,
 * version, regions, year and title, so the library shows at once and a
 * scan reads only new or changed files. A file on a disk that's away
 * (its folder not there) stays in it for when the disk is back. */
typedef struct ScanArgs {
    char dirs[48][1024];    /* folders, and game files added one by one */
    int n;
} ScanArgs;

static void cache_file(char *out, size_t n)
{
    char d[1100];
    covers_dir(d, sizeof(d));
    snprintf(out, n, "%s/library.txt", d);
}

/* path in one of the folders, or one of the files */
static int under(const ScanArgs *a, const char *path)
{
    for (int i = 0; i < a->n; i++) {
        const char *d = a->dirs[i];
        const size_t n = strlen(d);
#ifdef _WIN32
        const bool pre = n && !SDL_strncasecmp(path, d, n);
#else
        const bool pre = n && !strncmp(path, d, n);
#endif
        if (pre && (!path[n] || path[n] == '/' || path[n] == '\\' || d[n - 1] == '/' || d[n - 1] == '\\')) {
            return i;
        }
    }
    return -1;
}

#ifdef XBASED_UWP
/* L.mu held: the last run's games, those in a's folders (there: which of
 * them are, looked at before; text: the cache read whole, NULL none) */
static void cache_load(const ScanArgs *a, const bool *there, char *text)
{
    if (!text) {
        return;
    }
    for (char *line, *rest = text; L.n < MAX_GAMES && (line = next_line(&rest));) {
#else
/* L.mu held: the last run's games, those in a's folders (there: which of
 * them are, looked at before) */
static void cache_load(const ScanArgs *a, const bool *there)
{
    char p[1200];
    cache_file(p, sizeof(p));
    FILE *f = fopen(p, "rb");
    if (!f) {
        return;
    }
    char line[1600];
    while (L.n < MAX_GAMES && fgets(line, sizeof(line), f)) {
#endif
        char *fld[9];
        int k = 0;
        for (char *s = line, *t; k < 9 && (t = tok(&s, "\t")); k++) {
            fld[k] = t;
        }
        if (k < 7) {
            continue;
        }
        const int in = under(a, fld[0]);
        if (in < 0 || by_path(fld[0])) {
            continue;
        }
        LibGame *e = calloc(1, sizeof(*e));
        if (!e) {
            break;
        }
        XdGame *g = &e->g;
        snprintf(g->path, sizeof(g->path), "%s", fld[0]);
        g->size = strtoll(fld[1], NULL, 10);
        e->mtime = strtoll(fld[2], NULL, 10);
        g->title_id = (uint32_t)strtoul(fld[3], NULL, 16);
        g->version = (uint32_t)strtoul(fld[4], NULL, 10);
        g->regions = (uint32_t)strtoul(fld[5], NULL, 10);
        const char *title = fld[k - 1];
        if (k >= 8) {
            g->year = atoi(fld[6]);
        }
        if (k == 9) {
            g->disc_sig = (uint32_t)strtoul(fld[7], NULL, 16);
        } else {
            e->mtime = -1;      /* written before the year or the disc's signature were: read again */
        }
        snprintf(g->title, sizeof(g->title), "%.*s", (int)strcspn(title, "\r\n"), title);
        snprintf(g->key, sizeof(g->key), "%08X.%u", g->title_id, g->version);
        e->gone = !there[in];   /* its disk is away */
        custom_apply(e);
        insert(e);
    }
#ifndef XBASED_UWP
    fclose(f);
#endif
    dedupe_all();
}

static void cache_save(const ScanArgs *a)
{
    bool there[48];
    for (int i = 0; i < a->n; i++) {
        there[i] = SDL_GetPathInfo(a->dirs[i], NULL);
    }
    char p[1200], tmp[1210];
    cache_file(p, sizeof(p));
    snprintf(tmp, sizeof(tmp), "%s.new", p);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        return;
    }
    SDL_LockMutex(L.mu);
    for (int i = 0; i < L.n; i++) {
        const LibGame *g = L.games[i];
        if (g->gone || g->replaced) {
            /* gone from a library folder that's there: gone for good (a game's own
             * folder deleted too); else the disk it's on is away, for when it's back */
            const int in = under(a, g->g.path);
            if (g->replaced || in < 0 || there[in]) {
                continue;
            }
        }
        fprintf(f, "%s\t%lld\t%lld\t%08X\t%u\t%u\t%d\t%08X\t%s\n", g->g.path, (long long)g->g.size,
                (long long)g->mtime, g->g.title_id, g->g.version, g->g.regions, g->g.year, g->g.disc_sig,
                g->orig[0] ? g->orig : g->g.title);
    }
    SDL_UnlockMutex(L.mu);
    const bool ok = fclose(f) == 0;
    if (ok) {
        remove(p);
        rename(tmp, p);
    } else {
        remove(tmp);
    }
}

/* ------------------------------------------------------------ scanning */

static bool scan_stopped(void)
{
    return SDL_GetAtomicInt(&L.stop) || SDL_GetAtomicInt(&L.restart);
}

/* a Chihiro game's disc at path: 1 + nc_arc_key's (a MAME file put beside
 * it or taken away since, whatever the disc); an extracted game's folder
 * holds its files as they are, with no key to look for */
static uint8_t arc_key_state(const char *path)
{
    SDL_PathInfo pi;
    if ((SDL_GetPathInfo(path, &pi) && pi.type == SDL_PATHTYPE_DIRECTORY) || nc_fatx_image_name(path)) {
        return 1 + NC_ARC_KEY_OK;       /* (an extracted game, an image already decrypted: no key needed) */
    }
    NcGdrom *d = nc_gdrom_open(path);
    if (!d) {
        return 1 + NC_ARC_KEY_NONE;
    }
    NcArcKey k;
    const int r = nc_arc_key(path, d, &k);
    nc_gdrom_close(d);
    return (uint8_t)(1 + r);
}

/* g's key state now k: the copy shown of a game is the one that has it */
static void arc_key_set(LibGame *g, uint8_t k)
{
    if (g->arc_key != k) {
        SDL_LockMutex(L.mu);
        g->arc_key = k;
        dedupe(g);
        SDL_UnlockMutex(L.mu);
    }
}

int lib_arc_key(LibGame *g)
{
    if (!xd_is_arcade(&g->g)) {
        return NC_ARC_KEY_OK;
    }
    arc_key_set(g, arc_key_state(g->g.path));
    return g->arc_key - 1;
}

bool lib_locked(const LibGame *g)
{
    return xd_is_arcade(&g->g) && g->arc_key && g->arc_key != 1 + NC_ARC_KEY_OK;
}

static void add_game(const char *path, const SDL_PathInfo *file)
{
    /* a split CCI (name.1.cci on): its size all its parts', the newest
     * one's time (#785: the list showed the first part's alone) */
    SDL_PathInfo whole = *file;
    const SDL_PathInfo *pi = &whole;
    char part[1200];
    SDL_PathInfo pp;
    for (unsigned n = 2; nc_cci_part_name(path, n, part, sizeof(part)); n++) {
        if (!SDL_GetPathInfo(part, &pp) || pp.type != SDL_PATHTYPE_FILE) {
            break;
        }
        whole.size += pp.size;
        whole.modify_time = SDL_max(whole.modify_time, pp.modify_time);
    }
    SDL_LockMutex(L.mu);
    LibGame *e = by_path(path);
    if (e && e->g.size == (int64_t)pi->size && e->mtime == (int64_t)pi->modify_time) {
        e->seen = L.pass;       /* as it was */
        if (e->gone) {
            e->gone = false;
            dedupe(e);
        }
        const bool arc = xd_is_arcade(&e->g);
        SDL_UnlockMutex(L.mu);
        if (arc) {
            arc_key_set(e, arc_key_state(path));    /* (its entry stays: library.h) */
        }
        return;
    }
    const bool full = !e && L.n >= MAX_GAMES;
    SDL_UnlockMutex(L.mu);
    if (full) {
        return;
    }
    /* new, or changed since: read */
    XdGame g;
    xd_read_game(path, &g);
    if (g.foreign) {
        /* another machine's disc (a CD's .cue): not listed (one that was
         * a game's before, replaced by it, leaves) */
        SDL_LockMutex(L.mu);
        if (e) {
            e->gone = e->replaced = true;
            e->dup = false;
            dedupe(e);
        }
        SDL_UnlockMutex(L.mu);
        return;
    }
    const uint8_t arc_key = xd_is_arcade(&g) ? arc_key_state(path) : 0;
    if (g.icon) {
        char ip[1200];
        icon_path(&g, ip, sizeof(ip));
        stbi_write_png(ip, g.icon_w, g.icon_h, 4, g.icon, g.icon_w * 4);
        xd_free_game(&g);
    }
    g.size = (int64_t)pi->size;
    SDL_LockMutex(L.mu);
    if (!e) {
        e = calloc(1, sizeof(*e));
        if (!e) {
            SDL_UnlockMutex(L.mu);
            return;
        }
        e->g = g;
        e->arc_key = arc_key;
        e->mtime = pi->modify_time;
        e->seen = L.pass;
        custom_apply(e);
        insert(e);
    } else {
        /* changed (replaced, or written before the year was kept): a new entry
         * in its place, the old one out of the list but left as it was (the
         * screen may be drawing it) */
        LibGame *n = L.n < MAX_GAMES ? calloc(1, sizeof(*n)) : NULL;
        if (!n) {
            SDL_UnlockMutex(L.mu);
            return;
        }
        n->g = g;
        n->arc_key = arc_key;
        n->mtime = pi->modify_time;
        n->seen = L.pass;
        custom_apply(n);
        e->gone = e->replaced = true;
        e->dup = false;
        unsigned h = path_hash(path) & (HASH_SIZE - 1);
        while (L.by_path[h] != e) {
            h = (h + 1) & (HASH_SIZE - 1);
        }
        L.by_path[h] = n;   /* the file's entry now */
        insert_sorted(n);
        dedupe(e);
        e = n;
    }
    dedupe(e);
    SDL_UnlockMutex(L.mu);
    if (SDL_GetAtomicInt(&L.busy)) {
        SDL_Delay(10);  /* a game is reading its disc meanwhile */
    }
}

/* a folder's names, one level (SDL_GlobDirectory goes down the whole tree:
 * with scan_dir's own going down too, a game a few folders deep was read
 * once a level, under as many spellings of its path) */
typedef struct {
    char **v;
    int n, cap;
} Names;

static SDL_EnumerationResult SDLCALL collect_name(void *ud, const char *dir, const char *name)
{
    (void)dir;
    Names *l = ud;
    if (l->n == l->cap) {
        const int cap = l->cap ? l->cap * 2 : 64;
        char **v = realloc(l->v, (size_t)cap * sizeof(*v));
        if (!v) {
            return SDL_ENUM_FAILURE;
        }
        l->v = v;
        l->cap = cap;
    }
    l->v[l->n] = SDL_strdup(name);
    l->n += l->v[l->n] != NULL;
    return scan_stopped() ? SDL_ENUM_SUCCESS : SDL_ENUM_CONTINUE;
}

static void scan_dir(const char *dir, int depth)
{
    if (depth > 6 || scan_stopped()) {
        return;
    }
    Names l = {0};
    SDL_EnumerateDirectory(dir, collect_name, &l);
    char **names = l.v;
    const int n = l.n;
    for (int i = 0; names && i < n && !scan_stopped(); i++) {
        char p[1200];
        snprintf(p, sizeof(p), "%s%s%s", dir, dir[strlen(dir) - 1] == '/' || dir[strlen(dir) - 1] == '\\' ? "" : "/",
                 names[i]);
        SDL_PathInfo pi;
        if (!SDL_GetPathInfo(p, &pi)) {
            continue;
        }
        char img[1200];
        SDL_PathInfo ii;
        if (pi.type == SDL_PATHTYPE_DIRECTORY && is_game_folder(p) && nc_fold_attached_image(p, img, sizeof(img)) &&
            SDL_GetPathInfo(img, &ii) && strlen(img) < sizeof(((XdGame *)0)->path) - 1) {
            add_game(img, &ii);     /* an attacher's folder (#367): the image is the disc */
        } else if (pi.type == SDL_PATHTYPE_DIRECTORY && is_game_folder(p) &&
                   strlen(p) < sizeof(((XdGame *)0)->path) - 1) {
            add_game(p, &pi);       /* an extracted game: the folder is the disc */
        } else if (pi.type == SDL_PATHTYPE_DIRECTORY) {
            scan_dir(p, depth + 1);
        } else if (pi.type == SDL_PATHTYPE_FILE &&
                   ((is_image_name(names[i]) && pi.size > 1 << 20) || is_list_name(names[i]) ||
                    (pi.size > 1 << 20 && nc_fatx_image_name(p))) &&
                   strlen(p) < sizeof(((XdGame *)0)->path) - 1) {
            add_game(p, &pi);
        }
    }
    for (int i = 0; i < n; i++) {
        SDL_free(names[i]);
    }
    free(names);
}

static int scan_thread(void *arg)
{
    ScanArgs *a = arg;
#ifdef XBASED_UWP
    for (;;) {
        bool there[48];
        char *cache = NULL;
        CustomRead custom = {0};
        if (!L.loaded) {
            for (int i = 0; i < a->n; i++) {
                there[i] = SDL_GetPathInfo(a->dirs[i], NULL);
            }
            /* the files read before L.mu is taken: the screen doesn't wait on them */
            char p[1200];
            cache_file(p, sizeof(p));
            cache = SDL_LoadFile(p, NULL);
            custom = custom_read();
#else
    for (;;) {
        bool there[48];
        for (int i = 0; i < a->n && !L.loaded; i++) {
            /* (a network folder: taken for there, its computer not waited for
             * before the library shows; the scan finds it away) */
            there[i] = nc_share_path(a->dirs[i]) || SDL_GetPathInfo(a->dirs[i], NULL);
#endif
        }
        SDL_LockMutex(L.mu);
        L.pass++;
        if (!L.loaded) {
            L.loaded = true;
#ifdef XBASED_UWP
            custom_take(&custom);
            cache_load(a, there, cache);    /* the library at once, as the last run left it */
        }
        SDL_UnlockMutex(L.mu);
        SDL_free(cache);
        free(custom.v);
#else
            cache_load(a, there);   /* the library at once, as the last run left it */
        }
        SDL_UnlockMutex(L.mu);
#endif
        for (int i = 0; i < a->n && !scan_stopped(); i++) {
            SDL_PathInfo pi;
            if (SDL_GetPathInfo(a->dirs[i], &pi) &&
                (pi.type == SDL_PATHTYPE_FILE || is_game_folder(a->dirs[i]))) {
                add_game(a->dirs[i], &pi);  /* any name: it was chosen (a game's folder, too) */
            } else {
                scan_dir(a->dirs[i], 0);
            }
        }
        const bool whole = !scan_stopped();
        SDL_LockMutex(L.mu);
        if (whole) {
            /* the files not found this time: gone (away, or their folder left the library) */
            for (int i = 0; i < L.n; i++) {
                if (L.games[i]->seen != L.pass || L.games[i]->replaced) {
                    L.games[i]->gone = true;
                }
            }
            dedupe_all();
        }
        ScanArgs *next = SDL_GetAtomicInt(&L.stop) ? NULL : L.pending;
        if (next) {
            L.pending = NULL;
        }
        SDL_SetAtomicInt(&L.restart, 0);
        if (!next) {
            SDL_SetAtomicInt(&L.scanning, 0);
        }
        SDL_UnlockMutex(L.mu);
        if (whole || SDL_GetAtomicInt(&L.stop)) {
            cache_save(a);  /* closed halfway: what was read so far, for the next start */
        }
        free(a);
        if (!next) {
            break;
        }
        a = next;   /* the folders changed meanwhile: again, with them */
    }
    return 0;
}

void lib_scan(const char *const *folders, int n)
{
    if (!L.mu) {
        L.mu = SDL_CreateMutex();
        L.names_mu = SDL_CreateMutex();
    }
    ScanArgs *a = calloc(1, sizeof(*a));
    if (!a) {
        return;
    }
    for (int i = 0; i < n && i < 48; i++) {
        snprintf(a->dirs[a->n++], sizeof(a->dirs[0]), "%s", folders[i]);
    }
    SDL_LockMutex(L.mu);
    if (SDL_GetAtomicInt(&L.scanning)) {
        /* one runs: it stops where it is and starts over with these */
        free(L.pending);
        L.pending = a;
        SDL_SetAtomicInt(&L.restart, 1);
        SDL_UnlockMutex(L.mu);
        return;
    }
    SDL_SetAtomicInt(&L.scanning, 1);
    SDL_UnlockMutex(L.mu);
    if (L.scan) {
        SDL_WaitThread(L.scan, NULL);
    }
    L.scan = SDL_CreateThread(scan_thread, "lib-scan", a);
}

bool lib_scanning(void)
{
    return SDL_GetAtomicInt(&L.scanning) != 0;
}

void lib_set_busy(bool busy)
{
    SDL_SetAtomicInt(&L.busy, busy);
}

int lib_count(void)
{
    if (!L.mu) {
        return 0;
    }
    SDL_LockMutex(L.mu);
    int k = 0;
    for (int i = 0; i < L.n; i++) {
        k += shown(L.games[i]);
    }
    SDL_UnlockMutex(L.mu);
    return k;
}

LibGame *lib_get(int idx)
{
    if (!L.mu) {
        return NULL;
    }
    LibGame *r = NULL;
    SDL_LockMutex(L.mu);
    for (int i = 0, k = 0; i < L.n; i++) {
        if (shown(L.games[i]) && k++ == idx) {
            r = L.games[i];
            break;
        }
    }
    SDL_UnlockMutex(L.mu);
    return r;
}

int lib_list(LibGame **out, int max)
{
    if (!L.mu) {
        return 0;
    }
    int k = 0;
    SDL_LockMutex(L.mu);
    for (int i = 0; i < L.n && k < max; i++) {
        if (shown(L.games[i])) {
            out[k++] = L.games[i];
        }
    }
    SDL_UnlockMutex(L.mu);
    return k;
}

/* The publishers by the two letters that start their title IDs. */
static const struct {
    char code[3];
    const char *name;
} k_publishers[] = {
    {"AC", "Acclaim"}, {"AH", "ARUSH Entertainment"}, {"AQ", "Aqua System"}, {"AS", "ASK"}, {"AT", "Atlus"},
    {"AV", "Activision"}, {"AY", "Aspyr"}, {"BA", "Bandai"}, {"BL", "Black Box"}, {"BM", "BAM! Entertainment"},
    {"BR", "Broccoli"}, {"BS", "Bethesda Softworks"}, {"BU", "Bunkasha Games"}, {"BV", "Buena Vista Games"},
    {"BW", "BBC Multimedia"}, {"BZ", "Blizzard"}, {"CC", "Capcom"}, {"CK", "Kemco"}, {"CM", "Codemasters"},
    {"CV", "Crave Entertainment"}, {"DC", "DreamCatcher"}, {"DX", "Davilex"}, {"EA", "Electronic Arts"},
    {"EC", "Encore"}, {"EL", "Enlight Software"}, {"EM", "Empire Interactive"}, {"ES", "Eidos Interactive"},
    {"FI", "Fox Interactive"}, {"FS", "From Software"}, {"GE", "Genki"}, {"GV", "Groove Games"},
    {"HE", "Tru Blu"}, {"HP", "Hip Interactive"}, {"HU", "Hudson Soft"}, {"HW", "Highwaymen"},
    {"IA", "Mad Catz"}, {"IF", "Idea Factory"}, {"IG", "Infogrames"}, {"IL", "Interlex"},
    {"IM", "Imagine Media"}, {"IO", "Ignition"}, {"IP", "Interplay"}, {"IX", "InXile Entertainment"},
    {"JA", "Jaleco"}, {"JW", "JoWooD"}, {"KB", "Kemco"}, {"KI", "Kids Station"}, {"KN", "Konami"},
    {"KO", "KOEI"}, {"KU", "Kobi"}, {"LA", "LucasArts"}, {"LS", "Black Bean Games"}, {"MD", "Metro3D"},
    {"ME", "Medix"}, {"MI", "Microids"}, {"MJ", "Majesco"}, {"MM", "Myelin Media"}, {"MP", "MediaQuest"},
    {"MS", "Microsoft"}, {"MW", "Midway"}, {"MX", "Empire Interactive"}, {"NK", "NewKidCo"},
    {"NL", "NovaLogic"}, {"NM", "Namco"}, {"OX", "Oxygen Interactive"}, {"PC", "Playlogic"},
    {"PL", "Phantagram"}, {"RA", "Rage"}, {"SA", "Sammy"}, {"SC", "SCi Games"}, {"SE", "SEGA"},
    {"SN", "SNK"}, {"SS", "Simon & Schuster"}, {"SU", "Success"}, {"SW", "Swing! Deutschland"},
    {"TA", "Takara"}, {"TC", "Tecmo"}, {"TD", "The 3DO Company"}, {"TK", "Takuyo"},
    {"TM", "TDK Mediactive"}, {"TQ", "THQ"}, {"TS", "Titus Interactive"}, {"TT", "Take-Two Interactive"},
    {"US", "Ubisoft"}, {"VC", "Victor Interactive"}, {"VN", "Vivendi Universal"}, {"VU", "Vivendi Universal"},
    {"WB", "Warner Bros."}, {"WC", "Wizard Corporation"}, {"WR", "Warner Bros."}, {"XI", "XPEC Entertainment"},
    {"XK", "Xbox Korea"}, {"XM", "Evolved Games"}, {"XP", "XPEC"}, {"XR", "Panorama"}, {"YB", "YBM Sisa"},
    {"ZD", "Zushi Games"},
};

const char *lib_publisher(const LibGame *g)
{
    if (xd_is_arcade(&g->g)) {
        return "Sega Chihiro";  /* the machine, as the footer says it: "Sega Chihiro · 2003" */
    }
    const char c[3] = {(char)(g->g.title_id >> 24), (char)(g->g.title_id >> 16), 0};
    for (size_t i = 0; i < sizeof(k_publishers) / sizeof(k_publishers[0]); i++) {
        if (!strcmp(k_publishers[i].code, c)) {
            return k_publishers[i].name;
        }
    }
    return "";
}

UiTex *lib_load_png(const char *path)
{
    int w, h, c;
    uint8_t *px = stbi_load(path, &w, &h, &c, 4);
    if (!px) {
        return NULL;
    }
    UiTex *t = ui_texture_rgba(px, w, h);
    stbi_image_free(px);
    return t;
}

/* ------------------------------------------------------------ pictures
 * The games' icons and covers read and decoded on a thread of their own,
 * the textures made on the UI's (lib_poll): on the Xbox a file on the USB
 * drive is the broker's quarter second to open, and a screen of covers read
 * on the UI's thread stood the menu still (on a PC the Games screen's first
 * frame, 155 ms for 14 covers, its turn in held up). The newest asked are
 * read first (those on the screen now, scrolled to). */
typedef struct PicJob {
    LibGame *g;
    bool cover;
    unsigned asked;         /* g->pic_asked[cover] then */
    int max_h;              /* made this high at most (0: the file's) */
    char path[1200];
    uint8_t *px;
    int w, h;               /* made */
    int src_h;              /* the file's */
    bool want_mini;         /* and small (g->mini) */
    uint8_t *mini;
    int mini_w, mini_h;
} PicJob;

#define PIC_MAX 256
static struct {
    SDL_Mutex *mu;
    SDL_Condition *cv;
    SDL_Thread *th;
    PicJob *want[PIC_MAX];  /* asked, the newest last */
    PicJob *done[PIC_MAX];  /* read, for lib_poll */
    int nwant, ndone, out;  /* out: asked and not yet taken by lib_poll */
    bool stop;
} PIC;

/* The pictures made textures. Since the dashboard shares the emulator's
 * process (1.4.0) the menu's textures are the overlay's table, and every
 * cover and icon the library had shown, all kept, took the lot: the covers
 * after them a green X (#810). 1.4.1 kept 96, and a library longer than
 * that read its covers again each time they were scrolled back to (#838).
 * Now a cover is made at the height its card is drawn at (the screen's
 * pixels, lib_cover_fit), not the file's: a 486x680 box art was 1.3 MB
 * however small its card, about 100 KB made to a card 150 pixels high. Past
 * PIC_TEX or pic_bytes() those off the screen go, the least lately drawn
 * first. While a game runs only PIC_GAME_TEX and PIC_GAME_BYTES stay
 * (lib_pictures_trim).
 *
 * The large covers don't fit so: 350 KB each at 1080p, 1.3 MB at 4K, and a
 * library of 453 still read some again (#891). A computer's graphics card has
 * room for them (pic_bytes), and any cover read once leaves a small copy of
 * itself (MINI_H high, 26 KB, the computer's memory), drawn as soon as its
 * card is back while the large one is read again: no card empty twice. */
#define PIC_TEX 1024
#define PIC_BYTES ((size_t)192 << 20)
#define PIC_BYTES_MOST ((size_t)1 << 30)
#define MINI_H 96
#define PIC_GAME_TEX 96
#define PIC_GAME_BYTES ((size_t)48 << 20)
static int g_pic_live;
static size_t g_pic_bytes;

/* what the pictures may hold with no game running: a computer's, an eighth of
 * its graphics card's memory */
static size_t pic_bytes(void)
{
#if defined(XBASED_UWP) || defined(__ANDROID__)
    return PIC_BYTES;
#else
    const uint64_t b = ui_texture_memory() / 8;
    return b < PIC_BYTES ? PIC_BYTES : b > PIC_BYTES_MOST ? PIC_BYTES_MOST : (size_t)b;
#endif
}

/* g's texture let go (no new size asked meanwhile either) */
static void pic_unmake(LibGame *g, bool cover)
{
    UiTex **t = cover ? &g->cover_tex : &g->icon_tex;
    if (*t) {
        ui_texture_free(*t);
        *t = NULL;
        g_pic_live--;
        g_pic_bytes -= (size_t)g->pic_w[cover] * g->pic_h[cover] * 4;
    }
    g->pic_w[cover] = g->pic_h[cover] = 0;
}

/* ... to be read again when it is wanted */
static void pic_let_go(LibGame *g, bool cover)
{
    pic_unmake(g, cover);
    g->pic_ask_h[cover] = 0;
}

/* ... and its small copy: another cover, or no game any more */
static void pic_drop(LibGame *g, bool cover)
{
    pic_let_go(g, cover);
    if (cover) {
        free(g->mini);
        g->mini = NULL;
    }
}

/* the UI's thread: g's small copy as its texture, till a larger one is read */
static UiTex *mini_show(LibGame *g)
{
    UiTex *t = ui_texture_rgba(g->mini, g->mini_w, g->mini_h);
    if (t) {
        g->cover_tex = t;
        g->pic_w[1] = g->mini_w;
        g->pic_h[1] = g->mini_h;
        g_pic_live++;
        g_pic_bytes += (size_t)g->mini_w * g->mini_h * 4;
    }
    return t;
}

/* the UI's thread: textures let go until keep are left and keep_bytes
 * held, of those not drawn in the last half second (on the screen now:
 * kept, past keep if need be) */
static void pic_room(int keep, size_t keep_bytes)
{
    if (!L.mu) {
        return;
    }
    const double now = ui_time();
    SDL_LockMutex(L.mu);
    while (g_pic_live > keep || g_pic_bytes > keep_bytes) {
        LibGame *old = NULL;
        int old_c = 0;
        double at = now - 0.5;
        for (int i = 0; i < L.n; i++) {
            LibGame *g = L.games[i];
            for (int c = 0; c < 2; c++) {
                if ((c ? g->cover_tex : g->icon_tex) && g->pic_used[c] < at) {
                    old = g;
                    old_c = c;
                    at = g->pic_used[c];
                }
            }
        }
        if (!old) {
            break;
        }
        pic_let_go(old, old_c);
        if (old_c) {
            old->cover_tried = false;
        } else {
            old->icon_tried = false;
        }
    }
    SDL_UnlockMutex(L.mu);
}

/* px (w by h, RGBA) made nw by nh, smaller: each new pixel the average of
 * the ones it covers, parts of them by how much, the colours by their alpha
 * (a box art's transparent corners don't darken its edge); NULL if memory
 * ran out. Rows first, then across. */
static uint8_t *pic_shrink(const uint8_t *px, int w, int h, int nw, int nh)
{
    float *rows = malloc((size_t)w * nh * 4 * sizeof(float));
    uint8_t *out = malloc((size_t)nw * nh * 4);
    if (!rows || !out) {
        free(rows);
        free(out);
        return NULL;
    }
    const double sy = (double)h / nh, sx = (double)w / nw;
    for (int y = 0; y < nh; y++) {
        const double y0 = y * sy, y1 = y0 + sy;
        float *o = rows + (size_t)y * w * 4;
        memset(o, 0, (size_t)w * 4 * sizeof(float));
        for (int j = (int)y0; j < h && j < y1; j++) {
            const float k = (float)((j + 1 < y1 ? j + 1 : y1) - (j > y0 ? j : y0));
            const uint8_t *p = px + (size_t)j * w * 4;
            for (int x = 0; x < w; x++, p += 4) {
                const float a = p[3] * k;
                o[x * 4 + 0] += p[0] * a;
                o[x * 4 + 1] += p[1] * a;
                o[x * 4 + 2] += p[2] * a;
                o[x * 4 + 3] += a;
            }
        }
    }
    const float area = (float)(sx * sy);
    for (int y = 0; y < nh; y++) {
        const float *r = rows + (size_t)y * w * 4;
        uint8_t *d = out + (size_t)y * nw * 4;
        for (int x = 0; x < nw; x++, d += 4) {
            const double x0 = x * sx, x1 = x0 + sx;
            float c[4] = {0, 0, 0, 0};
            for (int i = (int)x0; i < w && i < x1; i++) {
                const float k = (float)((i + 1 < x1 ? i + 1 : x1) - (i > x0 ? i : x0));
                c[0] += r[i * 4 + 0] * k;
                c[1] += r[i * 4 + 1] * k;
                c[2] += r[i * 4 + 2] * k;
                c[3] += r[i * 4 + 3] * k;
            }
            for (int ch = 0; ch < 3; ch++) {
                const float v = c[3] > 0 ? c[ch] / c[3] + 0.5f : 0;
                d[ch] = (uint8_t)(v > 255 ? 255 : v);
            }
            const float a = c[3] / area + 0.5f;
            d[3] = (uint8_t)(a > 255 ? 255 : a);
        }
    }
    free(rows);
    return out;
}

/* px (w by h) made at most max_h high, its shape kept (NULL: no memory) */
static uint8_t *pic_make(const uint8_t *px, int w, int h, int max_h, int *mw, int *mh)
{
    *mh = h < max_h ? h : max_h;
    *mw = (int)((double)w * *mh / h + 0.5);
    *mw = *mw > 0 ? *mw : 1;
    return pic_shrink(px, w, h, *mw, *mh);
}

static int pic_thread(void *arg)
{
    (void)arg;
    SDL_LockMutex(PIC.mu);
    for (;;) {
        while (!PIC.stop && !PIC.nwant) {
            SDL_WaitCondition(PIC.cv, PIC.mu);
        }
        if (PIC.stop) {
            break;
        }
        PicJob *j = PIC.want[--PIC.nwant];
        SDL_UnlockMutex(PIC.mu);
        int c;
        j->px = stbi_load(j->path, &j->w, &j->h, &c, 4);
        j->src_h = j->px ? j->h : 0;
        if (j->px && j->max_h > 0 && j->h > j->max_h) {
            int nw, nh;
            uint8_t *small = pic_make(j->px, j->w, j->h, j->max_h, &nw, &nh);
            if (small) {
                stbi_image_free(j->px);
                j->px = small;      /* (malloc's: stbi_image_free lets it go too) */
                j->w = nw;
                j->h = nh;
            }
        }
        if (j->px && j->want_mini) {
            j->mini = pic_make(j->px, j->w, j->h, MINI_H, &j->mini_w, &j->mini_h);
        }
        SDL_LockMutex(PIC.mu);
        PIC.done[PIC.ndone++] = j;  /* (out <= PIC_MAX: room) */
    }
    SDL_UnlockMutex(PIC.mu);
    return 0;
}

/* The UI's thread: g's picture asked for, max_h high at most (0: the
 * file's); false if not (too many waiting: asked again on a later frame) */
static bool pic_ask(LibGame *g, bool cover, int max_h)
{
    if (!PIC.mu) {
        PIC.mu = SDL_CreateMutex();
        PIC.cv = SDL_CreateCondition();
        if (!PIC.mu || !PIC.cv) {
            return false;
        }
    }
    PicJob *j = calloc(1, sizeof(*j));
    if (!j) {
        return false;
    }
    j->g = g;
    j->cover = cover;
    j->max_h = max_h;
    if (cover) {
        cover_path(g, j->path, sizeof(j->path));
        j->want_mini = !g->mini;
    } else {
        icon_path(&g->g, j->path, sizeof(j->path));
    }
    SDL_LockMutex(PIC.mu);
    if (PIC.out >= PIC_MAX && PIC.nwant) {
        /* the oldest asked, scrolled away by now: asked again when it's back */
        PicJob *old = PIC.want[0];
        memmove(PIC.want, PIC.want + 1, (size_t)--PIC.nwant * sizeof(PIC.want[0]));
        PIC.out--;
        LibGame *og = old->g;
        if (old->cover ? og->cover_tex : og->icon_tex) {
            og->pic_ask_h[old->cover] = og->pic_h[old->cover];  /* a larger one's read: asked again when wanted */
        } else if (old->cover) {
            og->cover_tried = false;
        } else {
            og->icon_tried = false;
        }
        free(old);
    }
    if (PIC.out >= PIC_MAX) {
        SDL_UnlockMutex(PIC.mu);
        free(j);
        return false;
    }
    j->asked = ++g->pic_asked[cover];
    g->pic_ask_h[cover] = max_h;
    if (!(cover ? g->cover_tex : g->icon_tex)) {
        g->pic_none[cover] = false;
    }
    PIC.want[PIC.nwant++] = j;
    PIC.out++;
    if (!PIC.th) {
        PIC.stop = false;
        PIC.th = SDL_CreateThread(pic_thread, "lib-pictures", NULL);
    }
    SDL_SignalCondition(PIC.cv);
    SDL_UnlockMutex(PIC.mu);
    return true;
}

/* The UI's thread: the pictures read made textures, a few a frame */
static void pic_poll(void)
{
    if (!PIC.mu) {
        return;
    }
    PicJob *got[8];
    int n = 0;
    size_t in = 0;
    SDL_LockMutex(PIC.mu);
    while (PIC.ndone && n < 8) {
        PicJob *j = PIC.done[--PIC.ndone];
        in += j->px ? (size_t)j->w * j->h * 4 : 0;
        got[n++] = j;
        PIC.out--;
    }
    SDL_UnlockMutex(PIC.mu);
    if (n) {
        const size_t most = pic_bytes();
        pic_room(PIC_TEX - n, most > in ? most - in : 0);
    }
    for (int i = 0; i < n; i++) {
        PicJob *j = got[i];
        LibGame *g = j->g;
        const bool c = j->cover;
        UiTex *t = j->px ? ui_texture_rgba(j->px, j->w, j->h) : NULL;
        if (j->px && !t) {
            pic_room(0, 0);     /* the table full all the same: all off the screen go */
            t = ui_texture_rgba(j->px, j->w, j->h);
        }
        if (j->asked == g->pic_asked[c]) {
            /* (asked again since, a new cover: that read's) */
            if (j->px) {
                g->pic_src[c] = j->src_h;
            }
            if (t && (c ? g->cover_tried : g->icon_tried) && j->h > g->pic_h[c]) {
                /* the first, or a larger one for the one there */
                pic_unmake(g, c);
                if (c) {
                    g->cover_tex = t;
                } else {
                    g->icon_tex = t;
                }
                t = NULL;
                g->pic_w[c] = j->w;
                g->pic_h[c] = j->h;
                g_pic_live++;
                g_pic_bytes += (size_t)j->w * j->h * 4;
            }
            g->pic_none[c] = !(c ? g->cover_tex : g->icon_tex);
            if (j->mini && g->cover_tried && !g->mini) {
                g->mini = j->mini;
                g->mini_w = j->mini_w;
                g->mini_h = j->mini_h;
                j->mini = NULL;
            }
        }
        if (t) {
            ui_texture_free(t);
        }
        stbi_image_free(j->px);
        free(j->mini);
        free(j);
    }
}

static void pic_shutdown(void)
{
    if (!PIC.mu) {
        return;
    }
    SDL_LockMutex(PIC.mu);
    PIC.stop = true;
    SDL_SignalCondition(PIC.cv);
    SDL_UnlockMutex(PIC.mu);
    if (PIC.th) {
        SDL_WaitThread(PIC.th, NULL);
        PIC.th = NULL;
    }
    for (int i = 0; i < PIC.nwant; i++) {
        free(PIC.want[i]);
    }
    for (int i = 0; i < PIC.ndone; i++) {
        stbi_image_free(PIC.done[i]->px);
        free(PIC.done[i]->mini);
        free(PIC.done[i]);
    }
    PIC.nwant = PIC.ndone = PIC.out = 0;
}

/* g's picture, want high (0: the file's): read if it isn't, read again
 * larger if a larger one is wanted than the one there (shown till then).
 * shown: it is on the screen, not about to be. */
static UiTex *pic_get(LibGame *g, bool cover, int want, bool shown)
{
    g->pic_used[cover] = ui_time();
    bool *tried = cover ? &g->cover_tried : &g->icon_tried;
    UiTex *t = cover ? g->cover_tex : g->icon_tex;
    if (!t) {
        if (!*tried) {
            *tried = pic_ask(g, cover, want);
        }
        if (cover && shown && *tried && g->mini) {
            t = mini_show(g);
        }
    } else if (*tried && g->pic_h[cover] < g->pic_src[cover] && g->pic_ask_h[cover] != 0 &&
               (want == 0 || (want > g->pic_h[cover] && want > g->pic_ask_h[cover]))) {
        pic_ask(g, cover, want);
    }
    return t;
}

/* the height a picture drawn at most h high (a card grows a little when it's
 * picked) is made at: the screen's pixels, up to the next 32 */
static int pic_fit(float h)
{
    if (h <= 0) {
        return 0;
    }
    const int px = ((int)ceilf(h * ui_scale()) + 31) / 32 * 32;
    return px < 128 ? 128 : px;
}

UiTex *lib_icon(LibGame *g)
{
    return pic_get(g, false, 0, true);
}

UiTex *lib_cover(LibGame *g)
{
    return pic_get(g, true, 0, true);
}

UiTex *lib_cover_fit(LibGame *g, float h)
{
    return pic_get(g, true, pic_fit(h), true);
}

void lib_cover_ahead(LibGame *g, float h)
{
    pic_get(g, true, pic_fit(h), false);
}

bool lib_cover_wait(const LibGame *g)
{
    return g->cover_tried && !g->cover_tex && !g->pic_none[1];
}

void lib_pictures_trim(void)
{
    pic_room(PIC_GAME_TEX, PIC_GAME_BYTES);
}

void lib_pictures_drop(LibGame *g)
{
    pic_drop(g, false);
    pic_drop(g, true);
}

/* the same game as g (its key), not merely two discs that couldn't be read */
static bool same_game(const LibGame *e, const LibGame *g)
{
    return g->g.title_id && !strcmp(e->g.key, g->g.key) && !SDL_strcasecmp(cert_title(e), cert_title(g)) &&
           same_disc(e, g);
}

void lib_set_name(LibGame *g, const char *name)
{
    SDL_LockMutex(L.mu);
    Custom *c = custom_get(g, true);
    if (c) {
        const char *full = full_name(g);
        if (full && name && !strcmp(name, full)) {
            name = NULL;    /* left as it was shown: none of the user's */
        }
        /* as many whole characters as the name holds (a long one pasted, #603) */
        size_t k = name ? strlen(name) : 0;
        if (k >= sizeof(c->name)) {
            k = sizeof(c->name) - 1;
            while (k > 0 && ((unsigned char)name[k] & 0xC0) == 0x80) {
                k--;
            }
        }
        memcpy(c->name, name ? name : "", k);
        c->name[k] = 0;
        for (int i = 0; i < L.n; i++) {
            LibGame *e = L.games[i];
            if (e == g || same_game(e, g)) {
                name_apply(e, c->name);
            }
        }
        custom_save();
        qsort(L.games, L.n, sizeof(L.games[0]), cmp_title);
    }
    SDL_UnlockMutex(L.mu);
}

void lib_set_hidden(LibGame *g, bool hidden)
{
    SDL_LockMutex(L.mu);
    Custom *c = custom_get(g, true);
    if (c) {
        c->hidden = hidden;
        for (int i = 0; i < L.n; i++) {
            if (L.games[i] == g || same_game(L.games[i], g)) {
                L.games[i]->hidden = hidden;
            }
        }
        custom_save();
    }
    SDL_UnlockMutex(L.mu);
}

/* L.mu held: the favorite and the time played, the same for every entry
 * of the game (its other copies) */
static void custom_sync(const LibGame *g)
{
    const Custom *c = custom_get(g, false);
    for (int i = 0; i < L.n; i++) {
        LibGame *e = L.games[i];
        if (e == g || same_game(e, g)) {
            e->fav = c && c->fav;
            e->played = c ? c->played : 0;
            e->playtime = c ? c->playtime : 0;
        }
    }
}

void lib_set_favorite(LibGame *g, bool fav)
{
    SDL_LockMutex(L.mu);
    Custom *c = custom_get(g, true);
    if (c) {
        c->fav = fav;
        custom_save();
        custom_sync(g);
    }
    SDL_UnlockMutex(L.mu);
}

typedef struct {
    LibGame *g;
    int at;     /* its place in L.games (by title) */
} OrderItem;

static int cmp_order(const void *a, const void *b)
{
    const OrderItem *x = a, *y = b;
    const unsigned ox = (unsigned)x->g->order - 1, oy = (unsigned)y->g->order - 1;   /* (0: after all) */
    if (ox != oy) {
        return ox < oy ? -1 : 1;
    }
    return x->at - y->at;
}

void lib_order_move(LibGame *g, LibGame *before)
{
    if (!L.mu || !g) {
        return;
    }
    SDL_LockMutex(L.mu);
    OrderItem *v = malloc(((size_t)L.n + 1) * sizeof(*v));
    if (!v) {
        SDL_UnlockMutex(L.mu);
        return;
    }
    /* every game once (hidden ones too, in their places), g taken out */
    int n = 0;
    for (int i = 0; i < L.n; i++) {
        LibGame *e = L.games[i];
        if (!e->gone && !e->dup && e != g) {
            v[n++] = (OrderItem){e, i};
        }
    }
    qsort(v, (size_t)n, sizeof(*v), cmp_order);
    int at = n;
    for (int i = 0; before && i < n; i++) {
        if (v[i].g == before) {
            at = i;
            break;
        }
    }
    memmove(v + at + 1, v + at, (size_t)(n - at) * sizeof(*v));
    v[at] = (OrderItem){g, 0};
    n++;
    for (int i = 0; i < n; i++) {
        Custom *c = custom_get(v[i].g, true);
        if (c) {
            c->order = i + 1;
        }
    }
    free(v);
    /* each entry its game's place (a second copy of it the same) */
    for (int i = 0; i < L.n; i++) {
        const Custom *c = custom_get(L.games[i], false);
        L.games[i]->order = c ? c->order : 0;
    }
    custom_save();
    SDL_UnlockMutex(L.mu);
}

void lib_set_played(LibGame *g)
{
    SDL_LockMutex(L.mu);
    Custom *c = custom_get(g, true);
    if (c) {
        c->played = (int64_t)time(NULL);
        custom_save();
        custom_sync(g);
    }
    SDL_UnlockMutex(L.mu);
}

void lib_add_playtime(LibGame *g, int64_t seconds)
{
    if (!g || seconds <= 0) {
        return;
    }
    SDL_LockMutex(L.mu);
    Custom *c = custom_get(g, true);
    if (c) {
        c->playtime += seconds;
        custom_save();
        custom_sync(g);
    }
    SDL_UnlockMutex(L.mu);
}

int64_t lib_last_played_time(void)
{
    int64_t last = 0;
    SDL_LockMutex(L.mu);
    for (int i = 0; i < g_ncustom; i++) {
        last = g_custom[i].played > last ? g_custom[i].played : last;
    }
    SDL_UnlockMutex(L.mu);
    return last;
}

void lib_show_hidden(bool show)
{
    g_show_hidden = show;
}

int lib_hidden_count(void)
{
    if (!L.mu) {
        return 0;
    }
    SDL_LockMutex(L.mu);
    int k = 0;
    for (int i = 0; i < L.n; i++) {
        k += !L.games[i]->gone && !L.games[i]->dup && L.games[i]->hidden;
    }
    SDL_UnlockMutex(L.mu);
    return k;
}

/* ------------------------------------------------------------ a game's own covers
 * covers/<key>/: the pictures a game's cover can be, those downloaded, set
 * from a file or copied there by hand; its .current names the one in use
 * (the cover itself is covers/<key>.png, as the rest of the library reads
 * it). An entry with a cover of its own (#671) has its own .current there,
 * .current#<name>#<disc>, as its cover is covers/<user key>.png. */

void lib_cover_dir(const LibGame *g, char *out, size_t n)
{
    char d[1100];
    covers_dir(d, sizeof(d));
    snprintf(out, n, "%s/%s", d, g->g.key);
}

static void make_dir(const char *p)
{
#ifdef XBASED_UWP
    cfg_make_dir(p);
#else
    SDL_CreateDirectory(p);
#endif
}

static bool is_pic_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    return name[0] != '.' && dot &&
           (!SDL_strcasecmp(dot, ".png") || !SDL_strcasecmp(dot, ".jpg") || !SDL_strcasecmp(dot, ".jpeg"));
}

/* a name as a file's: what Windows refuses in one left out, its length kept short */
static void file_safe(const char *in, char *out, size_t n)
{
    size_t k = 0;
    for (const char *c = in; *c && k + 1 < n && k < 120; c++) {
        if (!strchr("<>:\"/\\|?*", *c) && (uint8_t)*c >= 32) {
            out[k++] = *c;
        }
    }
    while (k && (out[k - 1] == ' ' || out[k - 1] == '.')) {
        k--;
    }
    out[k] = 0;
    if (!k) {
        snprintf(out, n, "cover");
    }
}

static void current_path(const LibGame *g, char *out, size_t n)
{
    char d[1100];
    lib_cover_dir(g, d, sizeof(d));
    if (own_cover(g)) {
        char k[48];
        user_key(g, k, sizeof(k), true);    /* (the key, then its disc's part) */
        snprintf(out, n, "%s/.current%s", d, k + strlen(g->g.key));
    } else {
        snprintf(out, n, "%s/.current", d);
    }
}

static void current_get(const LibGame *g, char *out, size_t n)
{
    char p[1200];
    current_path(g, p, sizeof(p));
    size_t len = 0;
    char *d = SDL_LoadFile(p, &len);
    snprintf(out, n, "%.*s", d ? (int)len : 0, d ? d : "");
    SDL_free(d);
    out[strcspn(out, "\r\n")] = 0;
}

static void current_set(const LibGame *g, const char *name)
{
    char p[1200];
    current_path(g, p, sizeof(p));
    if (!name || !name[0]) {
        SDL_RemovePath(p);
        return;
    }
    SDL_SaveFile(p, name, strlen(name));
}

static void cover_reload(LibGame *g)
{
    pic_drop(g, true);
    g->cover_tried = false;
}

/* The picture at path as g's cover, kept in its folder as keep's (a file
 * name there, made safe; NULL: it is the folder's file `as` already). */
static bool cover_from(LibGame *g, const char *path, const char *keep, const char *as)
{
    int w, h, c;
    uint8_t *px = stbi_load(path, &w, &h, &c, 4);
    if (!px) {
        return false;
    }
    char to[1200], dir[1200], name[256], safe[200];
    const bool own = own_next(g);
    if (own) {
        own_path(g, ".png", to, sizeof(to));
    } else {
        key_cover_path(&g->g, to, sizeof(to));
    }
    bool ok = stbi_write_png(to, w, h, 4, px, w * 4) != 0;
    snprintf(name, sizeof(name), "%s", as ? as : "");
    if (ok && keep) {
        lib_cover_dir(g, dir, sizeof(dir));
        make_dir(dir);
        file_safe(keep, safe, sizeof(safe));
        snprintf(name, sizeof(name), "%s.png", safe);
        char kp[1500];
        snprintf(kp, sizeof(kp), "%s/%s", dir, name);
        stbi_write_png(kp, w, h, 4, px, w * 4);
    }
    stbi_image_free(px);
    if (ok) {
        if (own) {
            g->own_cover = 2;   /* (its .current and .none its own too) */
        }
        current_set(g, name);
        char np[1200];
        none_path(g, np, sizeof(np));
        SDL_RemovePath(np);
    }
    cover_reload(g);
    return ok;
}

bool lib_set_cover_file(LibGame *g, const char *path)
{
    /* its name as the folder keeps it: the file's, without its extension */
    const char *base = path + strlen(path);
    while (base > path && base[-1] != '/' && base[-1] != '\\') {
        base--;
    }
    char keep[256];
    snprintf(keep, sizeof(keep), "%s", base);
    char *dot = strrchr(keep, '.');
    if (dot && dot != keep) {
        *dot = 0;
    }
    return cover_from(g, path, keep, NULL);
}

static int name_cmp(const void *a, const void *b)
{
    return SDL_strcasecmp((const char *)a, (const char *)b);
}

static bool pic_file_bad(const char *path);

int lib_cover_files(LibGame *g, char (*names)[256], int max)
{
    char dir[1200], cur[1200], in_use[256];
    lib_cover_dir(g, dir, sizeof(dir));
    cover_path(g, cur, sizeof(cur));
    current_get(g, in_use, sizeof(in_use));
    char used[1500];
    snprintf(used, sizeof(used), "%s/%s", dir, in_use);
    if (in_use[0] && pic_file_bad(used)) {
        remove(used);   /* no picture (a link's text, #812) */
    }
    if (pic_file_bad(cur)) {
        remove(cur);
        lib_fetch_cover(g);     /* fetched again, followed to the picture */
    }
    if (SDL_GetPathInfo(cur, NULL) && (!in_use[0] || !SDL_GetPathInfo(used, NULL))) {
        /* a cover from before the folder (fetched, or set): kept in it */
        char safe[200], kp[1500];
        file_safe(g->g.title, safe, sizeof(safe));
        make_dir(dir);
        snprintf(kp, sizeof(kp), "%s/%s.png", dir, safe);
        for (int i = 2; SDL_GetPathInfo(kp, NULL) && i < 100; i++) {
            snprintf(kp, sizeof(kp), "%s/%s %d.png", dir, safe, i);
        }
        size_t len = 0;
        void *d = SDL_LoadFile(cur, &len);
        if (d && SDL_SaveFile(kp, d, len)) {
            current_set(g, strrchr(kp, '/') + 1);
        }
        SDL_free(d);
    }
    int n = 0, count = 0;
    char **l = SDL_GlobDirectory(dir, NULL, 0, &count);
    for (int i = 0; l && i < count && n < max; i++) {
        if (is_pic_name(l[i]) && !strchr(l[i], '/') && !strchr(l[i], '\\')) {
            char fp[1500];
            snprintf(fp, sizeof(fp), "%s/%s", dir, l[i]);
            if (pic_file_bad(fp)) {
                remove(fp);     /* no picture (a link's text kept, #812) */
                continue;
            }
            snprintf(names[n++], 256, "%s", l[i]);
        }
    }
    SDL_free(l);
    qsort(names, (size_t)n, sizeof(names[0]), name_cmp);
    return n;
}

bool lib_cover_is(const LibGame *g, const char *name)
{
    char in_use[256];
    current_get(g, in_use, sizeof(in_use));
    return in_use[0] && !SDL_strcasecmp(in_use, name);
}

bool lib_use_cover(LibGame *g, const char *name)
{
    char dir[1200], p[1500];
    lib_cover_dir(g, dir, sizeof(dir));
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    return cover_from(g, p, NULL, name);
}

bool lib_delete_cover_file(LibGame *g, const char *name)
{
    char dir[1200], p[1500];
    lib_cover_dir(g, dir, sizeof(dir));
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    if (!SDL_RemovePath(p)) {
        return false;
    }
    if (lib_cover_is(g, name)) {
        /* the one in use: the game's cover goes with it (kept, it would be
         * copied into the folder again), none fetched for it again */
        char cp[1200];
        cover_path(g, cp, sizeof(cp));
        SDL_RemovePath(cp);
        current_set(g, NULL);
        none_path(g, cp, sizeof(cp));
        SDL_SaveFile(cp, "", 0);
        cover_reload(g);
    }
    return true;
}

bool lib_has_cover(const LibGame *g)
{
    char p[1200];
    cover_path(g, p, sizeof(p));
    return SDL_GetPathInfo(p, NULL);
}

bool lib_remove_cover(LibGame *g)
{
    char names[1][256];
    lib_cover_files(g, names, 0);   /* (kept in the folder first, if it isn't) */
    if (own_next(g)) {
        g->own_cover = 2;           /* taken off this entry alone, the others keep theirs */
    }
    char p[1200];
    cover_path(g, p, sizeof(p));
    SDL_RemovePath(p);
    current_set(g, NULL);
    none_path(g, p, sizeof(p));
    const bool ok = SDL_SaveFile(p, "", 0);
    cover_reload(g);
    return ok;
}

UiTex *lib_cover_file_tex(const LibGame *g, const char *name)
{
    static UiTex *s_tex;
    static char s_key[600];
    char key[600];
    snprintf(key, sizeof(key), "%s/%s", g->g.key, name ? name : "");
    if (!name || !name[0]) {
        return NULL;
    }
    if (s_tex && !strcmp(s_key, key)) {
        return s_tex;
    }
    if (s_tex) {
        ui_texture_free(s_tex);
        s_tex = NULL;
    }
    char dir[1200], p[1500];
    lib_cover_dir(g, dir, sizeof(dir));
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    s_tex = lib_load_png(p);
    snprintf(s_key, sizeof(s_key), "%s", key);
    return s_tex;
}

bool lib_icon_files(const LibGame *g, char *png, size_t pn, char *ico, size_t in)
{
    icon_path(&g->g, png, pn);
    size_t n = 0;
    uint8_t *d = SDL_LoadFile(png, &n);
    if (!d || n < 24) {
        SDL_free(d);
        return false;
    }
    /* an ICO holding the PNG as it is (Windows Vista and later read those) */
    const uint32_t w = (uint32_t)d[16] << 24 | (uint32_t)d[17] << 16 | (uint32_t)d[18] << 8 | d[19];
    const uint32_t h = (uint32_t)d[20] << 24 | (uint32_t)d[21] << 16 | (uint32_t)d[22] << 8 | d[23];
    char dir[1100];
    covers_dir(dir, sizeof(dir));
    snprintf(ico, in, "%s/%s.ico", dir, g->g.key);
    bool ok = SDL_GetPathInfo(ico, NULL);
    if (!ok) {
        uint8_t hdr[22] = {0, 0, 1, 0, 1, 0};
        hdr[6] = w >= 256 ? 0 : (uint8_t)w;
        hdr[7] = h >= 256 ? 0 : (uint8_t)h;
        hdr[10] = 1;                        /* planes */
        hdr[12] = 32;                       /* bits per pixel */
        for (int i = 0; i < 4; i++) {
            hdr[14 + i] = (uint8_t)(n >> (8 * i));
            hdr[18 + i] = (uint8_t)(22u >> (8 * i));
        }
        SDL_IOStream *io = SDL_IOFromFile(ico, "wb");
        ok = io && SDL_WriteIO(io, hdr, sizeof(hdr)) == sizeof(hdr) && SDL_WriteIO(io, d, n) == n;
        if (io) {
            SDL_CloseIO(io);
        }
    }
    SDL_free(d);
    return ok;
}

/* ------------------------------------------------------------ box art */

#if defined(XBASED_UWP) || defined(__ANDROID__)
static bool download(const char *url, const char *to)
{
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%s.part", to);
    if (!cfg_fetch(url, tmp, 60, NULL)) {
#else
static bool run(const char *const *args)
{
    return cfg_run(args);
}

static bool download(const char *url, const char *to)
{
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%s.part", to);
    const char *args[] = {"curl", "-sfL", "--max-time", "60", "-A", "xbased", "-o", tmp, url, NULL};
    if (!run(args)) {
#endif
        remove(tmp);
        return false;
    }
    remove(to);
    return rename(tmp, to) == 0;
}

/* a whole picture: a PNG to its IEND, a JPEG to its end mark */
static bool pic_whole(const uint8_t *d, size_t n)
{
    static const uint8_t png[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    static const uint8_t iend[8] = {'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
    if (n > 40 && !memcmp(d, png, sizeof(png))) {
        return !memcmp(d + n - sizeof(iend), iend, sizeof(iend));
    }
    if (n > 40 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) {
        for (size_t k = 2; k < 34; k++) {
            if (d[n - k] == 0xFF && d[n - k + 1] == 0xD9) {
                return true;
            }
        }
    }
    return false;
}

/* a cover file that's no picture: a few bytes of text, what a box art name
 * that's a link in the list gave before (#812); read only when that small */
static bool pic_file_bad(const char *path)
{
    SDL_PathInfo pi;
    if (!SDL_GetPathInfo(path, &pi) || pi.type != SDL_PATHTYPE_FILE || pi.size >= 1024) {
        return false;
    }
    size_t n = 0;
    uint8_t *d = SDL_LoadFile(path, &n);
    const bool bad = !d || !pic_whole(d, n);
    SDL_free(d);
    return bad;
}

static void url_escape(const char *s, char *out, size_t n);

/* the list's box art by its name into to. 56 of the list's names are links
 * to another's picture (the same box as another region's): what they give
 * is that one's name, fetched instead; nothing but a whole picture replaces
 * what's there (#812) */
static bool download_box(const char *name, const char *to)
{
    char nm[512], tmp[1200];
    snprintf(nm, sizeof(nm), "%s", name);
    snprintf(tmp, sizeof(tmp), "%s.box", to);
    for (int hop = 0; hop < 3; hop++) {
        char esc[1600], url[1800];
        url_escape(nm, esc, sizeof(esc));
        snprintf(url, sizeof(url), THUMBS "%s", esc);
        if (!download(url, tmp)) {
            return false;
        }
        size_t n = 0;
        uint8_t *d = SDL_LoadFile(tmp, &n);
        if (d && pic_whole(d, n)) {
            SDL_free(d);
            remove(to);
            return rename(tmp, to) == 0;
        }
        /* a link: the name of a file beside it, one line */
        bool link = d && n > 4 && n < sizeof(nm) && !SDL_strncasecmp((char *)d + n - 4, ".png", 4);
        for (size_t i = 0; link && i < n; i++) {
            link = d[i] >= 0x20 && d[i] != '/' && d[i] != '\\';
        }
        if (link) {
            snprintf(nm, sizeof(nm), "%.*s", (int)n, (const char *)d);
        }
        SDL_free(d);
        remove(tmp);
        if (!link) {
            return false;
        }
    }
    return false;
}

/* lowercase words, "&" as "and", groups dropped; a dotted acronym one word
 * (the list's Codename Kids Next Door - Operation V.I.D.E.O.G.A.M.E.), a
 * symbol or a dash between words (U+0080-00BF, U+2000-2BFF, U+3000-303F: a
 * title's trade marks kept "007™: NightFire™" from "007 - Nightfire", #385) */
static void norm(const char *s, char *out, size_t n)
{
    const unsigned char *u = (const unsigned char *)s;
    size_t o = 0;
    int depth = 0;
    for (size_t i = 0; u[i] && o + 5 < n; i++) {
        const unsigned char c = u[i];
        int sym = 0;    /* a symbol: its bytes after the first */
        if (c == 0xC2 && u[i + 1] >= 0x80 && u[i + 1] <= 0xBF) {
            sym = 1;
        } else if ((c == 0xE2 && u[i + 1] >= 0x80 && u[i + 1] <= 0xAF && u[i + 2] >= 0x80) ||
                   (c == 0xE3 && u[i + 1] == 0x80 && u[i + 2] >= 0x80)) {
            sym = 2;
        }
        if (c == '(' || c == '[') {
            depth++;
        } else if ((c == ')' || c == ']') && depth) {
            depth--;
        } else if (depth) {
            continue;
        } else if (c == '&') {
            memcpy(out + o, " and ", 5);
            o += 5;
        } else if (c == '.' && i && isalnum(u[i - 1]) && (i < 2 || !isalnum(u[i - 2])) && isalnum(u[i + 1]) &&
                   !isalnum(u[i + 2])) {
            continue;   /* a dot between two letters alone */
        } else if (sym) {
            if (o && out[o - 1] != ' ') {
                out[o++] = ' ';
            }
            i += sym;
        } else if (isalnum(c) || c >= 0x80) {
            out[o++] = (char)tolower(c);
        } else if (o && out[o - 1] != ' ') {
            out[o++] = ' ';
        }
    }
    while (o && out[o - 1] == ' ') {
        o--;
    }
    out[o] = 0;
}

enum { NWORDS = 32 };
typedef char Word[32];

/* norm's words, "the", "and" and "of" left out */
static int words_of(const char *s, Word *w)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", s);
    int n = 0;
    for (char *p = tmp, *t; n < NWORDS && (t = tok(&p, " "));) {
        if (*t && strcmp(t, "the") && strcmp(t, "and") && strcmp(t, "of")) {
            snprintf(w[n++], sizeof(Word), "%s", t);
        }
    }
    return n;
}

/* words shared, over the words of both (articles and "the" ignored) */
static float score(const char *a, const char *b)
{
    Word wa[NWORDS], wb[NWORDS];
    const int na = words_of(a, wa), nb = words_of(b, wb);
    int common = 0;
    for (int i = 0; i < na; i++) {
        for (int j = 0; j < nb; j++) {
            if (!strcmp(wa[i], wb[j])) {
                common++;
                break;
            }
        }
    }
    return na + nb ? 2.0f * common / (na + nb) : 0;
}

static char **g_names;
static int g_nnames;

static bool names_load(void)
{
    if (g_names) {
        return true;
    }
    char d[1100], p[1200];
    covers_dir(d, sizeof(d));
    snprintf(p, sizeof(p), "%s/boxart_names.txt", d);
    SDL_PathInfo pi;
    const bool have = SDL_GetPathInfo(p, &pi) && pi.size >= 1000;
    SDL_Time now = 0;
    SDL_GetCurrentTime(&now);
    /* read again after a week: the list renames its files ("(USA)" became
     * "(USA, Europe)"), and an old name has no picture (#812) */
    const bool old = have && now - pi.modify_time > SDL_SECONDS_TO_NS(7 * 24 * 3600);
    char js[1200], fresh[1200];
    snprintf(js, sizeof(js), "%s/tree.json", d);
    snprintf(fresh, sizeof(fresh), "%s.new", p);
    if (!have || old) {
        snprintf(L.status, sizeof(L.status), "libretro-thumbnails...");
    }
    if ((!have || old) && !download(TREE, js) && !have) {
        return false;
    }
    if ((!have || old) && SDL_GetPathInfo(js, NULL)) {
        /* the "path" values under Named_Boxarts/ */
        size_t n = 0;
        char *t = SDL_LoadFile(js, &n);
        FILE *f = t ? fopen(fresh, "wb") : NULL;
        for (char *s = t; f && (s = strstr(s, "\"path\":\"Named_Boxarts/"));) {
            s += 22;    /* past "path":"Named_Boxarts/ */
            char *e = strchr(s, '"');
            if (!e) {
                break;
            }
            if (e - s > 4 && !strncmp(e - 4, ".png", 4)) {
                /* JSON escapes: & for '&' and the like */
                for (char *c = s; c < e; c++) {
                    if (c[0] == '\\' && c[1] == 'u' && e - c >= 6) {
                        fputc((int)strtol((char[5]){c[2], c[3], c[4], c[5], 0}, NULL, 16), f);
                        c += 5;
                    } else if (c[0] == '\\' && c + 1 < e) {
                        fputc(*++c, f);
                    } else {
                        fputc(*c, f);
                    }
                }
                fputc('\n', f);
            }
            s = e;
        }
        bool ok = f != NULL;
        if (f) {
            ok = !ferror(f);
            ok = fclose(f) == 0 && ok;
        }
        SDL_free(t);
        remove(js);
        SDL_PathInfo fi;
        if (ok && SDL_GetPathInfo(fresh, &fi) && fi.size >= 1000) {
            remove(p);
            rename(fresh, p);
        } else {
            remove(fresh);  /* (the one before kept) */
        }
    }
    size_t n = 0;
    char *t = SDL_LoadFile(p, &n);
    if (!t) {
        return false;
    }
    g_names = calloc(4096, sizeof(char *));
    for (char *s = t, *l; g_nnames < 4096 && (l = tok(&s, "\n"));) {
        if (*l) {
            g_names[g_nnames++] = l;
        }
    }
    return g_nnames > 0;
}

/* What a game's box art is looked for by: the name its disc gives it, its
 * full one (title_names.h; NULL none) and its file's, as they are and
 * normalised (norm), and the file's with its groups. The name the user gave
 * it isn't one of them. */
typedef struct {
    const XdGame *g;
    char own[128], file[256], raw[512];
    const char *full;
    char own_n[256], full_n[256], file_n[256];
} ArtWords;

static void art_words(const LibGame *g, ArtWords *w)
{
    w->g = &g->g;
    snprintf(w->own, sizeof(w->own), "%s", cert_title(g));
    w->full = full_name(g);
    xd_clean_name(g->g.path, w->file, sizeof(w->file));
    norm(w->own, w->own_n, sizeof(w->own_n));
    norm(w->full ? w->full : "", w->full_n, sizeof(w->full_n));
    norm(w->file, w->file_n, sizeof(w->file_n));
    const char *base = g->g.path;
    for (const char *q = base; *q; q++) {
        if (*q == '/' || *q == '\\') {
            base = q + 1;
        }
    }
    snprintf(w->raw, sizeof(w->raw), "%s", base);
}

/* How well a box art name fits a game (w): the words of its title (the
 * disc's or the full one, this a hair first: Otogi, "Otogi: Myth of Demons"
 * out of Japan) or its file's name, the file name's a hair over a tie (a
 * title two editions share: Dead or Alive Ultimate's two discs, the second's
 * name in its file's, #318), the disc's regions first (1 North America, 2
 * Japan, 4 the rest), no demos; under 0: not it. */
/* a pre-release's picture: an alpha, a beta, a prototype, a demo, a kiosk
 * disc (in its name's groups: "(Beta)", "( Beta 2004 06 28)") */
static bool prerelease(const char *nm)
{
    const char *g = strchr(nm, '(');
    return g && (strstr(g, "Alpha") || strstr(g, "Beta") || strstr(g, "Proto") || strstr(g, "Demo") ||
                 strstr(g, "Kiosk") || strstr(g, "Sample"));
}

/* A picture of the disc's regions first, the more of them it is for the
 * better: a disc that runs on every console is most often the American one or
 * the one sold in America and Europe, and any picture for one of its regions
 * did, the first by its name, so Fable, Call of Duty 3 and X-Men Legends came
 * in the European box (#921). Between two as good, the American. */
static float region_bonus(uint32_t regions, const char *grp)
{
    const uint32_t pic = strstr(grp, "World") ? 7u
                                              : (strstr(grp, "USA") ? 1u : 0) | (strstr(grp, "Japan") ? 2u : 0) |
                                                    (strstr(grp, "Europe") ? 4u : 0);
    const int both = __builtin_popcount(pic & regions);
    if (!both) {
        return 0;
    }
    return 0.04f + 0.01f * (float)both - 0.005f * (float)__builtin_popcount(pic & ~regions) +
           (pic & regions & 1u ? 0.001f : 0);
}

static float bonus(const XdGame *g, const char *raw, const char *nm, float s)
{
    if (prerelease(nm)) {
        s -= 0.3f;
    }
    const char *o = strchr(nm, '('), *c = o ? strchr(o, ')') : NULL;
    if (c && c - o < 64) {
        char grp[72];
        snprintf(grp, sizeof(grp), "%.*s", (int)(c - o + 1), o);
        s += region_bonus(g->regions, grp);
        /* the file's own region group, as a set's names have it */
        if (strstr(raw, grp)) {
            s += 0.04f;
        }
    }
    return s;
}

/* the score of a title's fit so, a full title's sl and a file name's sf */
static float fit_score(const ArtWords *w, const char *nm, float so, float sl, float sf)
{
    const float st = fmaxf(so, sl > 0 ? sl + 0.01f : 0);
    const float s = fmaxf(st, sf) + 0.02f * sf;
    return s < 0.6f ? -1 : bonus(w->g, w->raw, nm, s);
}

/* (the names' ".png" a word of theirs, as the 0.6 was found with) */
static float game_score(const ArtWords *w, const char *nm)
{
    char b[256];
    norm(nm, b, sizeof(b));
    return fit_score(w, nm, score(w->own_n, b), w->full ? score(w->full_n, b) : 0, score(w->file_n, b));
}

/* The second try, for a game no name fits by game_score: a name with the
 * title's words or the file name's but a licence's around them ("Motor Trend
 * presents" Lotus Challenge, Wakeboarding Unleashed "featuring Shaun Murray",
 * "Tom Clancy's" Splinter Cell Double Agent for Splinter Cell-DA, initials
 * for words), or the title without its subtitle (NightCaster for NightCaster -
 * Defeat the Darkness, a sequel's number not left out), #385. A game some
 * name fits is never given another's. */

/* w the first letters of b's words from k, none of them matched */
static bool initials_at(const char *w, Word *b, int nb, const bool *mb, int k)
{
    const int n = (int)strlen(w);
    if (k + n > nb) {
        return false;
    }
    for (int j = 0; j < n; j++) {
        if (mb[k + j] || b[k + j][0] != w[j]) {
            return false;
        }
    }
    return true;
}

/* a's words not matched yet, initials of a run of b's (DA: Double Agent) */
static void initials(Word *a, int na, bool *ma, Word *b, int nb, bool *mb)
{
    for (int i = 0; i < na; i++) {
        const int n = (int)strlen(a[i]);
        bool letters = !ma[i] && n >= 2;
        for (int j = 0; letters && j < n; j++) {
            letters = isalpha((unsigned char)a[i][j]) != 0;
        }
        for (int k = 0; letters && k + n <= nb; k++) {
            if (initials_at(a[i], b, nb, mb, k)) {
                ma[i] = true;
                for (int j = 0; j < n; j++) {
                    mb[k + j] = true;
                }
                break;
            }
        }
    }
}

/* every word of a matched in b and every word of b in a, one the same word
 * at least */
static bool same_words(Word *a, int na, Word *b, int nb)
{
    if (!na || !nb) {
        return false;
    }
    bool ma[NWORDS] = {false}, mb[NWORDS] = {false};
    int same = 0;
    for (int i = 0; i < na; i++) {
        for (int j = 0; j < nb; j++) {
            if (!strcmp(a[i], b[j])) {
                same += !ma[i];
                ma[i] = mb[j] = true;
            }
        }
    }
    initials(a, na, ma, b, nb, mb);
    initials(b, nb, mb, a, na, ma);
    for (int i = 0; i < na; i++) {
        if (!ma[i]) {
            return false;
        }
    }
    for (int j = 0; j < nb; j++) {
        if (!mb[j]) {
            return false;
        }
    }
    return same > 0;
}

/* a series' number: digits, or II to X */
static bool sequel_word(const char *w)
{
    static const char *const roman[] = {"ii", "iii", "iv", "v", "vi", "vii", "viii", "ix", "x"};
    for (int i = 0; i < (int)(sizeof(roman) / sizeof(roman[0])); i++) {
        if (!strcmp(w, roman[i])) {
            return true;
        }
    }
    size_t k = 0;
    while (isdigit((unsigned char)w[k])) {
        k++;
    }
    return k && !w[k];
}

/* a title's words before its subtitle (" - ", " – ", ": "); "" none */
static void main_title(const char *t, char *out, size_t n)
{
    static const char *const seps[] = {" - ", " \xE2\x80\x93 ", ": "};
    const char *at = NULL;
    for (int i = 0; i < 3; i++) {
        const char *p = strstr(t, seps[i]);
        if (p && p > t && (!at || p < at)) {
            at = p;
        }
    }
    out[0] = 0;
    if (at) {
        snprintf(out, n, "%.*s", (int)(at - t), t);
    }
}

/* t (a title or file name, as it is and norm's) against a name's words: 0.6
 * it fits, else 0 */
static float fits2(const char *t, const char *tn, Word *b, int nb)
{
    Word a[NWORDS];
    const int na = words_of(tn, a);
    if (!na || !nb) {
        return 0;
    }
    /* the name's words without a licence's before or after them */
    int pre[6] = {0}, npre = 1, suf[NWORDS], nsuf = 0;
    for (int k = 1; k < nb - 1 && k < 5; k++) {
        if (!strcmp(b[k], "presents") || (!strcmp(b[k], "s") && k <= 3)) {
            pre[npre++] = k + 1;
        }
    }
    suf[nsuf++] = nb;
    for (int k = 2; k < nb; k++) {
        if (!strcmp(b[k], "featuring") || !strcmp(b[k], "starring")) {
            suf[nsuf++] = k;
        }
    }
    for (int i = 0; i < npre; i++) {
        for (int j = 0; j < nsuf; j++) {
            if ((pre[i] || suf[j] != nb) && suf[j] > pre[i] && same_words(a, na, b + pre[i], suf[j] - pre[i])) {
                return 0.6f;
            }
        }
    }
    /* the name the title's words before its subtitle */
    char m[256], mn[256];
    main_title(t, m, sizeof(m));
    if (m[0]) {
        Word w[NWORDS];
        norm(m, mn, sizeof(mn));
        const int nw = words_of(mn, w);
        bool eq = nw == nb && nb <= na;
        for (int i = 0; eq && i < nb; i++) {
            eq = !strcmp(w[i], b[i]) && !strcmp(a[i], b[i]);
        }
        for (int i = nb; eq && i < na; i++) {
            eq = !sequel_word(a[i]);
        }
        if (eq) {
            return 0.6f;
        }
    }
    return 0;
}

/* game_score's for the second try */
static float game_score2(const ArtWords *w, const char *nm)
{
    char bn[256];
    Word b[NWORDS];
    norm(nm, bn, sizeof(bn));
    int nb = words_of(bn, b);
    if (nb && !strcmp(b[nb - 1], "png")) {
        nb--;
    }
    return fit_score(w, nm, fits2(w->own, w->own_n, b, nb), w->full ? fits2(w->full, w->full_n, b, nb) : 0,
                     fits2(w->file, w->file_n, b, nb));
}

static const char *best_name(const ArtWords *w)
{
    const char *best = NULL;
    float bs = 0;
    for (int pass = 0; pass < 2 && !best; pass++) {     /* none fits: the second try */
        for (int i = 0; i < g_nnames; i++) {
            const float s = pass ? game_score2(w, g_names[i]) : game_score(w, g_names[i]);
            if (s > bs) {
                bs = s;
                best = g_names[i];
            }
        }
    }
    return best;
}

static void url_escape(const char *s, char *out, size_t n)
{
    size_t o = 0;
    for (; *s && o + 4 < n; s++) {
        const unsigned char c = (unsigned char)*s;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out[o++] = (char)c;
        } else {
            snprintf(out + o, 4, "%%%02X", c);
            o += 3;
        }
    }
    out[o] = 0;
}

/* the cover asked for on a game's screen (lib_fetch_cover): how its search
 * ended, for the screen to say (a game no name fits showed nothing, #385) */
static struct {
    LibGame *g;         /* L.mu */
    int end;            /* LIB_COVER_*, 0 not yet */
    uint64_t at;        /* when (SDL_GetTicks) */
} g_asked;

static void fetch_ended(LibGame *g, int end)
{
    SDL_LockMutex(L.mu);
    if (g == g_asked.g && !g_asked.end) {
        g_asked.end = end;
        g_asked.at = SDL_GetTicks();
    }
    SDL_UnlockMutex(L.mu);
}

int lib_fetch_ended(const LibGame *g)
{
    int end = 0;
    SDL_LockMutex(L.mu);
    if (g == g_asked.g && g_asked.end) {
        end = SDL_GetTicks() - g_asked.at < 5000 ? g_asked.end : 0;     /* (long ago: the screen left) */
        g_asked.g = NULL;
        g_asked.end = 0;
    }
    SDL_UnlockMutex(L.mu);
    return end;
}

static int fetch_thread(void *arg)
{
    for (;;) {
        SDL_LockMutex(L.mu);
        if (!L.nq || SDL_GetAtomicInt(&L.stop)) {
            SDL_UnlockMutex(L.mu);
            break;
        }
        LibGame *g = L.queue[--L.nq];
        const int left = L.nq;
        const bool if_none = g->fetch_if_none;
        g->fetch_if_none = false;
        SDL_UnlockMutex(L.mu);
        if (if_none) {
            char have[1200];
            key_cover_path(&g->g, have, sizeof(have));
            if (pic_file_bad(have)) {
                remove(have);   /* no picture (a link's text, #812): fetched again */
            }
            if (SDL_GetPathInfo(have, NULL) || key_cover_none(&g->g) || own_on_disk(g)) {
                continue;   /* it has one, or it was taken off */
            }
        }
        if (xd_is_arcade(&g->g)) {
            /* an arcade game: the Xbox list's boxes aren't its (OutRun 2's
             * is its Xbox port's) */
            fetch_ended(g, LIB_COVER_NONE);
            continue;
        }
        snprintf(L.status, sizeof(L.status), "%s (%d)", g->g.title, left + 1);
        SDL_LockMutex(L.names_mu);
        const bool have = names_load();
        SDL_UnlockMutex(L.names_mu);
        if (!have) {
            fetch_ended(g, LIB_COVER_FAILED);
            break;
        }
        ArtWords w;
        SDL_LockMutex(L.mu);
        art_words(g, &w);
        SDL_UnlockMutex(L.mu);
        const char *nm = best_name(&w);
        if (!nm) {
            fetch_ended(g, LIB_COVER_NONE);
            continue;
        }
        char to[1200];
        key_cover_path(&g->g, to, sizeof(to));
        if (download_box(nm, to)) {
            g->cover_tried = false;     /* the UI's thread loads it */
            fetch_ended(g, LIB_COVER_GOT);
        } else {
            fetch_ended(g, LIB_COVER_FAILED);
        }
    }
    L.status[0] = 0;
    SDL_SetAtomicInt(&L.fetching, 0);
    return 0;
}

static void fetch_start(void)
{
    if (SDL_GetAtomicInt(&L.fetching)) {
        return;
    }
    if (L.fetch) {
        SDL_WaitThread(L.fetch, NULL);
    }
    SDL_SetAtomicInt(&L.fetching, 1);
    L.fetch = SDL_CreateThread(fetch_thread, "lib-covers", NULL);
}

void lib_fetch_cover(LibGame *g)
{
    SDL_LockMutex(L.mu);
    g_asked.g = g;
    g_asked.end = 0;
    g->fetch_if_none = false;   /* asked for: fetched */
    for (int i = 0; i < L.n; i++) {
        if (L.games[i] == g && L.nq < MAX_GAMES) {
            L.queue[L.nq++] = g;
        }
    }
    if (g->loose && L.nq < MAX_GAMES) {
        L.queue[L.nq++] = g;    /* (the disc in a drive's: not in the list) */
    }
    SDL_UnlockMutex(L.mu);
    fetch_start();
}

void lib_adopt(LibGame *g, bool fetch)
{
    g->loose = true;
    if (!g->g.title_id) {
        return;
    }
    name_apply(g, "");
    char p[1200];
    if (g->g.icon) {
        icon_path(&g->g, p, sizeof(p));
        if (!SDL_GetPathInfo(p, NULL)) {
            stbi_write_png(p, g->g.icon_w, g->g.icon_h, 4, g->g.icon, g->g.icon_w * 4);
        }
    }
    cover_path(g, p, sizeof(p));
    if (fetch && !SDL_GetPathInfo(p, NULL) && !cover_none(g)) {
        SDL_LockMutex(L.mu);
        if (L.nq < MAX_GAMES) {
            L.queue[L.nq++] = g;
        }
        SDL_UnlockMutex(L.mu);
        fetch_start();
    }
}

/* ------------------------------------------------------------ the cover picker
 * Box art names for a game to choose from (the Games screen's game, its
 * cover chosen by hand: the one found first was another edition's, or none
 * was found, #318): libretro-thumbnails' list, read on a thread of its own;
 * the names that fit the game best, or the words typed; a name's picture
 * fetched into covers/preview while it is the one looked at. */

static SDL_AtomicInt g_names_state;    /* 0 not asked, 1 being read, 2 read, 3 failed */

static int names_thread(void *arg)
{
    (void)arg;
    SDL_LockMutex(L.names_mu);
    const bool ok = names_load();
    SDL_UnlockMutex(L.names_mu);
    L.status[0] = 0;
    SDL_SetAtomicInt(&g_names_state, ok ? 2 : 3);
    return 0;
}

void lib_cover_picker_open(void)
{
    SDL_CompareAndSwapAtomicInt(&g_names_state, 3, 0);     /* failed: tried again */
}

/* the words typed, each one a word of the name starts with (all of them),
 * the names with fewer others first; under 0: not it */
static float query_score(const char *q, const char *nm)
{
    char b[256], qq[128], tmp[256];
    norm(nm, b, sizeof(b));
    norm(q, qq, sizeof(qq));
    int nq = 0, hit = 0;
    char qcopy[128];
    snprintf(qcopy, sizeof(qcopy), "%s", qq);
    for (char *s = qcopy, *w; (w = tok(&s, " "));) {
        if (!*w) {
            continue;
        }
        nq++;
        const size_t wl = strlen(w);
        snprintf(tmp, sizeof(tmp), "%s", b);
        for (char *t = tmp, *x; (x = tok(&t, " "));) {
            if (!strncmp(x, w, wl)) {
                hit++;
                break;
            }
        }
    }
    if (!nq || hit < nq) {
        return -1;
    }
    return 1.0f + score(qq, b);
}

int lib_cover_candidates(const LibGame *lg, const char *query, const char **out, int max)
{
    const int st = SDL_GetAtomicInt(&g_names_state);
    if (st == 3) {
        return -2;
    }
    if (st != 2) {
        if (L.names_mu && SDL_CompareAndSwapAtomicInt(&g_names_state, 0, 1)) {
            SDL_Thread *t = SDL_CreateThread(names_thread, "lib-names", NULL);
            if (t) {
                SDL_DetachThread(t);
            } else {
                SDL_SetAtomicInt(&g_names_state, 3);
            }
        }
        return -1;
    }
    /* the last answer kept: the same game and words give the same names */
    enum { KEEP = 64 };
    static const LibGame *s_game;
    static char s_query[128];
    static const char *s_names[KEEP];
    static int s_n = -1;
    if (s_game != lg || strcmp(s_query, query ? query : "") || s_n < 0) {
        s_game = lg;
        snprintf(s_query, sizeof(s_query), "%s", query ? query : "");
        ArtWords w;
        art_words(lg, &w);
        float sc[KEEP];
        s_n = 0;
        for (int i = 0; i < g_nnames; i++) {
            float s = s_query[0] ? query_score(s_query, g_names[i]) : game_score(&w, g_names[i]);
            if (s < 0 && !s_query[0]) {
                /* the second try's, after the others */
                const float s2 = game_score2(&w, g_names[i]);
                s = s2 < 0 ? -1 : s2 - 0.5f;
            }
            if (s < 0) {
                continue;
            }
            int at = s_n < KEEP ? s_n : KEEP - 1;
            if (s_n == KEEP && s <= sc[KEEP - 1]) {
                continue;
            }
            while (at > 0 && sc[at - 1] < s) {
                sc[at] = sc[at - 1];
                s_names[at] = s_names[at - 1];
                at--;
            }
            sc[at] = s;
            s_names[at] = g_names[i];
            if (s_n < KEEP) {
                s_n++;
            }
        }
    }
    const int n = s_n < max ? s_n : max;
    for (int i = 0; i < n; i++) {
        out[i] = s_names[i];
    }
    return n;
}

static void preview_path(const char *name, char *out, size_t n)
{
    char d[1100];
    covers_dir(d, sizeof(d));
    uint64_t h = 1469598103934665603ull;
    for (const char *c = name; *c; c++) {
        h = (h ^ (uint8_t)*c) * 1099511628211ull;
    }
    snprintf(out, n, "%s/preview", d);
#ifdef XBASED_UWP
    cfg_make_dir(out);
#else
    SDL_CreateDirectory(out);
#endif
    snprintf(out, n, "%s/preview/%016llx.png", d, (unsigned long long)h);
}

static struct {
    SDL_Mutex *mu;
    char want[512];             /* the name whose picture is looked at */
    char failed[512];           /* the last one that couldn't be had */
    SDL_AtomicInt busy;
} P;

static int preview_thread(void *arg)
{
    (void)arg;
    for (;;) {
        char nm[512], p[1200];
        SDL_LockMutex(P.mu);
        snprintf(nm, sizeof(nm), "%s", P.want);
        SDL_UnlockMutex(P.mu);
        preview_path(nm, p, sizeof(p));
        SDL_PathInfo pi;
        if (nm[0] && !SDL_GetPathInfo(p, &pi)) {
            if (!download_box(nm, p)) {
                SDL_LockMutex(P.mu);
                snprintf(P.failed, sizeof(P.failed), "%s", nm);
                SDL_UnlockMutex(P.mu);
            }
        }
        SDL_LockMutex(P.mu);
        const bool same = !strcmp(nm, P.want);
        if (same) {
            SDL_SetAtomicInt(&P.busy, 0);
        }
        SDL_UnlockMutex(P.mu);
        if (same) {
            return 0;
        }
    }
}

UiTex *lib_cover_preview(const char *name, bool *failed)
{
    static UiTex *s_tex;
    static char s_name[512];
    *failed = false;
    if (!name || !name[0]) {
        return NULL;
    }
    if (s_tex && !strcmp(s_name, name)) {
        return s_tex;
    }
    char p[1200];
    preview_path(name, p, sizeof(p));
    SDL_PathInfo pi;
    if (pic_file_bad(p)) {
        remove(p);      /* a link's text kept before (#812): fetched again */
    }
    if (SDL_GetPathInfo(p, &pi) && pi.size > 0) {
        UiTex *t = lib_load_png(p);
        if (t) {
            if (s_tex) {
                ui_texture_free(s_tex);
            }
            s_tex = t;
            snprintf(s_name, sizeof(s_name), "%s", name);
            return s_tex;
        }
        /* there and not shown (a picture it can't read): said so, not
         * "Downloading..." for good, read again each frame (#810) */
        *failed = true;
        return NULL;
    }
    if (!P.mu) {
        P.mu = SDL_CreateMutex();
    }
    SDL_LockMutex(P.mu);
    *failed = !strcmp(P.failed, name);
    if (!*failed) {
        snprintf(P.want, sizeof(P.want), "%s", name);
    }
    SDL_UnlockMutex(P.mu);
    if (!*failed && SDL_CompareAndSwapAtomicInt(&P.busy, 0, 1)) {
        SDL_Thread *t = SDL_CreateThread(preview_thread, "lib-preview", NULL);
        if (t) {
            SDL_DetachThread(t);
        } else {
            SDL_SetAtomicInt(&P.busy, 0);
        }
    }
    return NULL;
}

bool lib_set_cover_name(LibGame *g, const char *name)
{
    char p[1200], keep[512];
    preview_path(name, p, sizeof(p));
    SDL_PathInfo pi;
    if (!SDL_GetPathInfo(p, &pi) || pi.size <= 0) {
        return false;
    }
    snprintf(keep, sizeof(keep), "%s", name);   /* kept by its name in the list, without ".png" */
    const size_t l = strlen(keep);
    if (l > 4 && !SDL_strcasecmp(keep + l - 4, ".png")) {
        keep[l - 4] = 0;
    }
    return cover_from(g, p, keep, NULL);
}

bool lib_has_key(const char *key)
{
    if (!L.mu) {
        return false;
    }
    bool have = false;
    SDL_LockMutex(L.mu);
    for (int i = 0; i < L.n && !have; i++) {
        have = !L.games[i]->gone && !SDL_strcasecmp(L.games[i]->g.key, key);
    }
    SDL_UnlockMutex(L.mu);
    return have;
}

bool lib_has_title(uint32_t title_id)
{
    if (!L.mu) {
        return false;
    }
    bool have = false;
    SDL_LockMutex(L.mu);
    for (int i = 0; i < L.n && !have; i++) {
        have = !L.games[i]->gone && L.games[i]->g.title_id == title_id;
    }
    SDL_UnlockMutex(L.mu);
    return have;
}

void lib_fetch_all_covers(void)
{
    /* those with a cover already left out by the fetching thread: four or
     * five looks at files a game, 1300 for this library of 215, held the
     * dashboard's second frame 110 ms here (#831), and seconds on a disk
     * asleep or a network folder; on the Xbox a look is the broker's
     * quarter second */
    SDL_LockMutex(L.mu);
    for (int i = L.n - 1; i >= 0; i--) {
        LibGame *g = L.games[i];
        if (!g->gone && !g->dup && !g->fetch_tried && L.nq < MAX_GAMES) {
            g->fetch_tried = true;      /* once a run (none online: not asked again each scan) */
            g->fetch_if_none = true;
            L.queue[L.nq++] = g;
        }
    }
    SDL_UnlockMutex(L.mu);
    fetch_start();
}

const char *lib_fetch_status(void)
{
    return SDL_GetAtomicInt(&L.fetching) && L.status[0] ? L.status : NULL;
}

void lib_poll(void)
{
    /* covers fetched: their textures reload (cover_tried cleared) */
    pic_poll();
    if (!L.mu) {
        return;
    }
    SDL_LockMutex(L.mu);
    for (int i = 0; i < L.n; i++) {
        LibGame *g = L.games[i];
        if (!g->cover_tried && g->cover_tex) {
            pic_drop(g, true);
        }
    }
    SDL_UnlockMutex(L.mu);
}

void lib_shutdown(void)
{
    SDL_SetAtomicInt(&L.stop, 1);
    if (L.scan) {
        SDL_WaitThread(L.scan, NULL);
    }
    if (L.fetch) {
        SDL_WaitThread(L.fetch, NULL);
    }
    pic_shutdown();
    for (int i = 0; i < L.n; i++) {
        LibGame *g = L.games[i];
        pic_drop(g, false);
        pic_drop(g, true);
        free(g);
    }
    L.n = 0;
    memset(L.by_path, 0, sizeof(L.by_path));
    free(L.pending);
    L.pending = NULL;
}
