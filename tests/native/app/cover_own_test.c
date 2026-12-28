/*
 * An entry's own cover (native/app/ui/library.c, #671): two entries of
 * one title ID and version (a game and a modified disc of it) each keep
 * the cover chosen for it, or taken off it, while a game alone in the
 * library keeps covers/<key>.png as before, and the covers already there
 * still show. And a cover whose texture went to make room is back at once,
 * small, till it's read again (#891). And the names: a disc's abbreviation
 * shown as the game's full name, the user's own over it (#825).
 */
#include "native/app/ui/library.c"
#include "native/app/ui/title_names.c"

#include <stdio.h>
#include <unistd.h>

/* what the library links to and these cases don't reach */
const char *cfg_data_dir(void) { return "cover_test/"; }
bool cfg_run(const char *const *args) { (void)args; return false; }
int nc_arc_key(const char *path, NcGdrom *g, NcArcKey *out) { (void)path; (void)g; (void)out; return 0; }
bool nc_cci_later_part(const char *name) { (void)name; return false; }
bool nc_cci_part_name(const char *path, unsigned n, char *out, size_t cap)
{
    (void)path, (void)n, (void)out, (void)cap;
    return false;
}
bool nc_fatx_image_name(const char *path) { (void)path; return false; }
bool nc_fold_attached_image(const char *path, char *out, size_t cap) { (void)path; (void)out; (void)cap; return false; }
bool nc_fold_xbe_path(const char *path, char *out, size_t cap) { (void)path; (void)out; (void)cap; return false; }
NcGdrom *nc_gdrom_open(const char *path) { (void)path; return NULL; }
void nc_gdrom_close(NcGdrom *g) { (void)g; }
struct UiTex { int w, h; };
static int g_tex;
static double g_now;
UiTex *ui_texture_rgba(const uint8_t *rgba, int w, int h)
{
    UiTex *t = rgba ? malloc(sizeof(*t)) : NULL;
    if (t) {
        t->w = w;
        t->h = h;
        g_tex++;
    }
    return t;
}
void ui_texture_free(UiTex *t)
{
    g_tex -= t != NULL;
    free(t);
}
float ui_scale(void) { return 1; }
uint64_t ui_texture_memory(void) { return 0; }
double ui_time(void) { return g_now; }
void xd_clean_name(const char *path, char *out, size_t n) { snprintf(out, n, "%s", path); }
void xd_free_game(XdGame *g) { (void)g; }
bool xd_is_arcade(const XdGame *g) { (void)g; return false; }
bool xd_read_game(const char *path, XdGame *g) { (void)path; memset(g, 0, sizeof(*g)); return false; }

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* g's cover drawn 150 high on frames till its texture is h high, at most five seconds */
static UiTex *drawn(LibGame *g, int h)
{
    UiTex *t = NULL;
    for (int i = 0; i < 500 && !(t && t->h == h); i++) {
        lib_poll();
        t = lib_cover_fit(g, 150);
        SDL_Delay(10);
    }
    return t;
}

/* a 2x2 picture of one colour */
static void picture(const char *path, uint8_t r, uint8_t g, uint8_t b)
{
    uint8_t px[16];
    for (int i = 0; i < 4; i++) {
        px[i * 4] = r;
        px[i * 4 + 1] = g;
        px[i * 4 + 2] = b;
        px[i * 4 + 3] = 255;
    }
    stbi_write_png(path, 2, 2, 4, px, 8);
}

/* the red of the picture at path, -1 none */
static int red_of(const char *path)
{
    int w, h, c;
    uint8_t *px = stbi_load(path, &w, &h, &c, 4);
    if (!px) {
        return -1;
    }
    const int r = px[0];
    stbi_image_free(px);
    return r;
}

static bool exists(const char *path)
{
    return SDL_GetPathInfo(path, NULL);
}

static LibGame *entry(const char *title, uint32_t id, uint32_t sig)
{
    LibGame *g = calloc(1, sizeof(*g));
    snprintf(g->g.title, sizeof(g->g.title), "%s", title);
    g->g.title_id = id;
    g->g.version = 1;
    g->g.disc_sig = sig;
    snprintf(g->g.key, sizeof(g->g.key), "%08X.%u", id, 1u);
    L.games[L.n++] = g;
    return g;
}

/* the cover g shows */
static int shows(LibGame *g)
{
    char p[1200];
    cover_path(g, p, sizeof(p));
    return red_of(p);
}

/* a folder and what's in it, gone (the last run's) */
static SDL_EnumerationResult SDLCALL tree_gone(void *ud, const char *dir, const char *name)
{
    (void)ud;
    char p[1200];
    snprintf(p, sizeof(p), "%s%s", dir, name);
    SDL_PathInfo pi;
    if (SDL_GetPathInfo(p, &pi) && pi.type == SDL_PATHTYPE_DIRECTORY) {
        SDL_EnumerateDirectory(p, tree_gone, NULL);
    }
    SDL_RemovePath(p);
    return SDL_ENUM_CONTINUE;
}

/* own, of these regions and version, in the library: shown as want, its disc's name kept */
static LibGame *named(const char *own, uint32_t id, uint32_t regions, uint32_t version, const char *want)
{
    LibGame *g = entry(own, id, 0x44444444u + version);
    g->g.regions = regions;
    g->g.version = version;
    snprintf(g->g.key, sizeof(g->g.key), "%08X.%u", id, version);
    custom_apply(g);
    CHECK(!strcmp(g->g.title, want), "%s: %s", own, g->g.title);
    CHECK(!strcmp(lib_disc_name(g), own), "%s: the disc's name %s", own, lib_disc_name(g));
    return g;
}

static void full_names(void)
{
    /* every row of the list found, by its edition or as any other */
    const int n = (int)(sizeof(k_names) / sizeof(k_names[0]));
    for (int i = 0; i < n; i++) {
        const TitleName *t = &k_names[i];
        CHECK(!i || t->id >= t[-1].id, "the list goes by title ID (%08X)", t->id);
        const char *full = title_full_name(t->id, t->own, t->regions, t->version);
        CHECK(strcmp(t->own, t->full) ? full && !strcmp(full, t->full) : !full, "%08X %s", t->id, t->own);
        CHECK(strlen(t->full) < sizeof(((XdGame *)0)->title), "%s fits", t->full);
    }
    static const char k_third[] = "The Lord of the Rings: The Third Age";
    LibGame *a = named("LOTR3", 0x4541005F, 1, 1, k_third);
    named("LOTR3", 0x4541005F, 0x80000004u, 3, "Le Seigneur des Anneaux: Le Tiers Age");
    named("FIFA 06", 0x45410078, 4, 3, "FIFA 06");
    named("FIFA 06", 0x45410078, 1, 1, "FIFA Soccer 06");
    named("A homebrew of mine", 0x4541005F, 7, 1, "A homebrew of mine");
    /* a disc with no name goes by its file's: the list's for no name */
    LibGame *f = entry("most_wanted", 0x4541007B, 1);
    snprintf(f->g.path, sizeof(f->g.path), "most_wanted");
    custom_apply(f);
    CHECK(!strcmp(f->g.title, "Need for Speed: Most Wanted"), "no name: %s", f->g.title);
    /* the user's over it, the disc's too if that's what they type; emptied, the full one again */
    lib_set_name(a, "Mine");
    CHECK(!strcmp(a->g.title, "Mine") && !strcmp(lib_disc_name(a), "LOTR3"), "renamed: %s", a->g.title);
    char s[128] = "LOTR3";
    lib_name_of_title(0x4541005F, s, sizeof(s));
    CHECK(!strcmp(s, "Mine") || !strncmp(s, "Le Seigneur", 11), "a save's, by the library's: %s", s);
    XdGame x = a->g;
    snprintf(x.title, sizeof(x.title), "LOTR3");
    lib_name_for(&x, s, sizeof(s));
    CHECK(!strcmp(s, "Mine"), "the disc read again: %s", s);
    lib_set_name(a, "LOTR3");
    CHECK(!strcmp(a->g.title, "LOTR3") && !a->orig[0], "the disc's, typed: %s", a->g.title);
    lib_set_name(a, "");
    CHECK(!strcmp(a->g.title, k_third) && !strcmp(lib_disc_name(a), "LOTR3"), "emptied: %s", a->g.title);
    lib_set_name(a, k_third);
    CHECK(!strcmp(a->g.title, k_third) && !custom_get(a, false)->name[0], "the full one kept: none of theirs");
    /* not in the library: by the list alone, or as it is */
    snprintf(s, sizeof(s), "DJFFNY");
    lib_name_of_title(0x45410049, s, sizeof(s));
    CHECK(!strcmp(s, "Def Jam: Fight for NY"), "a save's: %s", s);
    snprintf(s, sizeof(s), "Another");
    lib_name_of_title(0x12345678, s, sizeof(s));
    CHECK(!strcmp(s, "Another"), "not known: %s", s);
    /* saves that say it their own way: by its letters; the library's one game with the ID; two of them, as it is */
    snprintf(s, sizeof(s), "007\xE2\x84\xA2: Everything or Nothing\xE2\x84\xA2");
    lib_name_of_title(0x45410042, s, sizeof(s));
    CHECK(!strcmp(s, "007: Everything or Nothing"), "with signs: %s", s);
    named("FROM RUSSIA WITH LOVE (TM)", 0x45410079, 1, 1, "007: From Russia with Love");
    snprintf(s, sizeof(s), "Bond: FRWL");
    lib_name_of_title(0x45410079, s, sizeof(s));
    CHECK(!strcmp(s, "007: From Russia with Love"), "the only one: %s", s);
    entry("A homebrew of mine", 0x45410079, 1);
    snprintf(s, sizeof(s), "Bond: FRWL");
    lib_name_of_title(0x45410079, s, sizeof(s));
    CHECK(!strcmp(s, "Bond: FRWL"), "one of two: %s", s);
}

int main(void)
{
    if (getenv("TMP") && chdir(getenv("TMP")) != 0) {     /* (the files where the tests keep theirs) */
        return 1;
    }
    SDL_EnumerateDirectory("cover_test", tree_gone, NULL);
    SDL_CreateDirectory("cover_test/covers");
    picture("cover_test/red.png", 200, 0, 0);
    picture("cover_test/green.png", 100, 255, 0);
    picture("cover_test/blue.png", 50, 0, 255);
    L.mu = SDL_CreateMutex();

    /* a game and a modified disc of it (one key, two discs), and another game */
    LibGame *a = entry("Halo", 0x4D530004, 0x11111111);
    LibGame *b = entry("Halo", 0x4D530004, 0x22222222);
    LibGame *c = entry("Other", 0x4D530005, 0x33333333);
    picture("cover_test/covers/4D530004.1.png", 200, 0, 0);    /* covers from before: the key's */
    picture("cover_test/covers/4D530005.1.png", 200, 0, 0);
    CHECK(shows(a) == 200 && shows(b) == 200 && shows(c) == 200, "the covers already there show");
    CHECK(lib_has_cover(a) && lib_has_cover(b), "both have the key's cover");

    /* a game alone with its key: its cover is the key's, as before */
    CHECK(lib_set_cover_file(c, "cover_test/green.png"), "set c");
    CHECK(red_of("cover_test/covers/4D530005.1.png") == 100 && shows(c) == 100, "c's cover is the key's");
    CHECK(!own_cover(c), "c has none of its own");

    /* one of two entries sharing the key: its own, the other's untouched */
    CHECK(lib_set_cover_file(a, "cover_test/green.png"), "set a");
    CHECK(shows(a) == 100, "a shows its new cover (%d)", shows(a));
    CHECK(shows(b) == 200, "b keeps the key's (%d)", shows(b));
    CHECK(red_of("cover_test/covers/4D530004.1.png") == 200, "the key's cover untouched");
    char k[48], p[1200];
    user_key(a, k, sizeof(k), true);
    snprintf(p, sizeof(p), "cover_test/covers/%s.png", k);
    CHECK(exists(p) && red_of(p) == 100, "a's own file %s", p);
    CHECK(lib_set_cover_file(b, "cover_test/blue.png"), "set b");
    CHECK(shows(a) == 100 && shows(b) == 50, "each its own (%d, %d)", shows(a), shows(b));
    CHECK(lib_cover_is(a, "green.png") && !lib_cover_is(a, "blue.png"), "a's in use is green");
    CHECK(lib_cover_is(b, "blue.png") && !lib_cover_is(b, "green.png"), "b's in use is blue");
    char names[8][256];
    const int n = lib_cover_files(a, names, 8);
    CHECK(n == 2, "both pictures in the title's folder (%d)", n);

    /* taken off one: the other keeps its own */
    CHECK(lib_remove_cover(a), "a taken off");
    CHECK(!lib_has_cover(a) && shows(a) == -1, "a has none");
    CHECK(lib_has_cover(b) && shows(b) == 50, "b keeps its own");
    CHECK(red_of("cover_test/covers/4D530004.1.png") == 200, "the key's still there");

    /* the next run: the same, read from the files */
    a->own_cover = b->own_cover = c->own_cover = 0;
    CHECK(own_cover(a) && cover_none(a) && !lib_has_cover(a), "a's taken off, read again");
    CHECK(shows(b) == 50 && lib_cover_is(b, "blue.png"), "b's, read again");
    CHECK(!own_cover(c) && shows(c) == 100, "c's the key's, read again");

    /* the other entry gone: a's cover chosen again is still its own */
    b->gone = true;
    CHECK(lib_set_cover_file(a, "cover_test/red.png"), "set a again");
    CHECK(shows(a) == 200 && !cover_none(a) && lib_has_cover(a), "a's own again");
    CHECK(red_of("cover_test/covers/4D530004.1.png") == 200, "the key's untouched");

    /* the picture a uses deleted from the folder: a's cover goes, b's stays */
    b->gone = false;
    CHECK(lib_delete_cover_file(a, "red.png"), "red deleted");
    CHECK(!lib_has_cover(a) && cover_none(a), "a has none");
    CHECK(shows(b) == 50, "b keeps blue");

    /* a cover's texture gone to make room: its small copy at once, then it whole again; none of
     * that for a card not on the screen yet; another cover chosen: the old one's copy gone too */
    static uint8_t big[140 * 200 * 4];
    memset(big, 0xC0, sizeof(big));
    stbi_write_png("cover_test/big.png", 140, 200, 4, big, 140 * 4);
    CHECK(lib_set_cover_file(c, "cover_test/big.png"), "set c, big");
    UiTex *t = drawn(c, 160);
    CHECK(t && t->w == 112 && t->h == 160 && c->mini && c->mini_h == MINI_H, "read at its card's size");
    g_now += 1;
    pic_room(0, 0);
    CHECK(!c->cover_tex && c->mini && !g_tex, "let go, its copy kept (%d)", g_tex);
    lib_cover_ahead(c, 150);
    CHECK(!c->cover_tex, "about to come: read alone");
    t = lib_cover_fit(c, 150);
    CHECK(t && t->h == MINI_H, "small at once");
    t = drawn(c, 160);
    CHECK(t && t->h == 160 && g_tex == 1, "whole again, one texture (%d)", g_tex);
    CHECK(lib_set_cover_file(c, "cover_test/green.png") && !c->mini && !lib_cover_fit(c, 150), "another: nothing of the old");
    t = drawn(c, 2);
    CHECK(t && t->h == 2 && g_tex == 1, "the new one (%d)", g_tex);

    full_names();
    printf("%s\n", g_fail ? "cover_own_test: FAILED" : "cover_own_test: ok");
    return g_fail != 0;
}
