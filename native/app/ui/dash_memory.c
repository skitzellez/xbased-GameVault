/*
 * xbased front end — the dashboard's Memory: the games' own saves on the
 * console's hard disk (E:\UDATA\<title ID>\<save>, Partition1 of the hdd
 * folder), with the names and icons the games gave them (TitleMeta.xbx,
 * SaveMeta.xbx: UTF-16 Key=Value; TitleImage.xbx, SaveImage.xbx: XPR0),
 * copied out (exports/), back in, or deleted; and their save states.
 */
#include "native/app/ui/dash_int.h"
#include "native/app/ui/xbox_data.h"
#include "native/app/ui/xemu_import.h"
#include "native/kernel/kernel.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TITLES 256
#define MAX_SAVES 128

typedef struct {
    char dir[1100];         /* its folder */
    char id[16];            /* the title ID / the save's folder name */
    char name[128];
    UiTex *icon;
    int64_t bytes;
    int64_t mtime;
    bool exported_only;     /* in exports/, not on the disk (an import) */
} Entry;

static Entry g_titles[MAX_TITLES], g_saves[MAX_SAVES];
static int g_ntitles, g_nsaves;
static bool g_loaded;
static int g_disk_gen;      /* bumped when saves come in from outside (an import, a memory unit) */
static Entry *g_title;      /* the open one */
static int g_target;        /* the save asked about */

static void hdd_dir(char *out, size_t n)
{
    const char *h = cfg_get(&D.global, "hdd");
    if (h && *h) {
        snprintf(out, n, "%s", h);
    } else {
        snprintf(out, n, "%shdd", cfg_room_dir());
    }
}

static void udata_dir(char *out, size_t n)
{
    char h[1024];
    hdd_dir(h, sizeof(h));
    snprintf(out, n, "%s/Partition1/UDATA", h);
}

/* ---- xemu's saves (xemu_import.c): its xemu.toml where xemu keeps it, or
 * chosen; asked about, then imported on a thread; the outcome a toast */

static char g_xemu_toml[1100];
static SDL_AtomicInt g_toml_picked;     /* 1: the dialog answered (g_xemu_toml, "" none) */

static void SDLCALL toml_cb(void *ud, const char *const *files, int filter)
{
    (void)ud;
    (void)filter;
    snprintf(g_xemu_toml, sizeof(g_xemu_toml), "%s", files && files[0] ? files[0] : "");
    SDL_SetAtomicInt(&g_toml_picked, 1);
}

static void import_yes(Dash *d)
{
    (void)d;
    char h[1024];
    hdd_dir(h, sizeof(h));
    xi_start(g_xemu_toml, h);
}

/* saves from a folder (#283): the folder chosen after xemu.toml (its files
 * hold the keys) */
static bool g_from_folder;
static char g_save_folder[1100];
static SDL_AtomicInt g_folder_picked;   /* 1: the folder dialog answered (g_save_folder, "" none) */

static void SDLCALL folder_cb(void *ud, const char *const *files, int filter)
{
    (void)ud;
    (void)filter;
    snprintf(g_save_folder, sizeof(g_save_folder), "%s", files && files[0] ? files[0] : "");
    SDL_SetAtomicInt(&g_folder_picked, 1);
}

/* the dashboard's own browser, as adding games (the gamepad's): X takes the
 * folder open (#516) */
static void pick_folder(void)
{
    dash_toast(T(S_IMPORT_FOLDER_PICK));
    dash_browse_folder(T(S_SAVES_FOLDER), folder_cb, NULL);
}

/* downloads and title updates from a folder (#516): copied in as they are,
 * no keys needed */
static char g_content_folder[1100];
static SDL_AtomicInt g_content_picked;  /* 1: a folder was chosen (g_content_folder, "" none) */

static void SDLCALL content_cb(void *ud, const char *const *files, int filter)
{
    (void)ud;
    (void)filter;
    snprintf(g_content_folder, sizeof(g_content_folder), "%s", files && files[0] ? files[0] : "");
    SDL_SetAtomicInt(&g_content_picked, 1);
}

/* the choices asked (import_ask): xemu's disk, a folder, downloads and
 * updates; the Xbox and phones have no xemu to take saves from */
#if defined(XBASED_UWP) || defined(__ANDROID__)
static const int k_import_what[] = {1, 2};
#else
static const int k_import_what[] = {0, 1, 2};
#endif

static void import_from(Dash *d, int choice)
{
    (void)d;
    if (choice < 0 || choice >= (int)SDL_arraysize(k_import_what)) {
        return;                         /* backed out of the question */
    }
    choice = k_import_what[choice];
    if (choice == 2) {
        dash_toast(T(S_CONTENT_PICK));
        dash_browse_folder(T(S_CONTENT_FOLDER), content_cb, NULL);
        return;
    }
    g_from_folder = choice == 1;
    if (!xi_find_toml(g_xemu_toml, sizeof(g_xemu_toml))) {
        g_xemu_toml[0] = 0;
#if defined(XBASED_UWP) || defined(__ANDROID__)
        /* no xemu here: a folder of saves, as another xbased's Export
         * saves wrote them, or a console's or xemu's (#806) */
        pick_folder();
        return;
#endif
        dash_toast(T(S_IMPORT_XEMU_PICK));
        dash_browse_file("xemu.toml", "toml", toml_cb, NULL);
        return;
    }
    if (g_from_folder) {
        pick_folder();
    } else {
        dash_ask(T(S_IMPORT_XEMU_ASK), import_yes);
    }
}

static void import_ask(void)
{
    if (xi_running()) {
        return;
    }
    static const enum UiStr k_what[] = {S_IMPORT_FROM_XEMU, S_IMPORT_FROM_FOLDER, S_IMPORT_CONTENT};
    static const char *choices[SDL_arraysize(k_import_what)];
    for (size_t i = 0; i < SDL_arraysize(k_import_what); i++) {
        choices[i] = T(k_what[k_import_what[i]]);
    }
    dash_choose(T(S_IMPORT_SAVES_Q), choices, (int)SDL_arraysize(k_import_what), import_from);
}

/* ---- the memory unit's image (#533): one such as xemu's xmu.img put on
 * the unit (its files in the mu folder), the unit saved as one; asked about,
 * then on xemu_import.c's thread */

static char g_mu_img[1100];
static SDL_AtomicInt g_mu_picked;       /* 1: an image chosen to import; 2: where to save one */

static void SDLCALL mu_image_cb(void *ud, const char *const *files, int filter)
{
    (void)ud;
    (void)filter;
    if (files && files[0] && files[0][0]) {
        snprintf(g_mu_img, sizeof(g_mu_img), "%s", files[0]);
        SDL_SetAtomicInt(&g_mu_picked, 1);
    }
}

static void SDLCALL mu_folder_cb(void *ud, const char *const *files, int filter)
{
    (void)ud;
    (void)filter;
    if (files && files[0] && files[0][0]) {
        snprintf(g_mu_img, sizeof(g_mu_img), "%s/xmu.img", files[0]);
        SDL_SetAtomicInt(&g_mu_picked, 2);
    }
}

static void mu_run(bool out)
{
    if (xi_running()) {
        return;
    }
    char h[1024], toml[1100] = "";
    hdd_dir(h, sizeof(h));
    if (g_xemu_toml[0]) {
        snprintf(toml, sizeof(toml), "%s", g_xemu_toml);
    } else if (!xi_find_toml(toml, sizeof(toml))) {
        toml[0] = 0;    /* (the saves keep their signatures) */
    }
    if (out) {
        xi_start_mu_export(g_mu_img, toml, h);
    } else {
        xi_start_mu_import(g_mu_img, toml, h);
    }
}

static void mu_import_yes(Dash *d)
{
    (void)d;
    mu_run(false);
}

static void mu_export_yes(Dash *d)
{
    (void)d;
    mu_run(true);
}

/* the image linked to the unit (#583): its file's name, "" none; read again
 * after an import, an export or a sync */
static char g_mu_link[1100];
static bool g_mu_link_known;

static void mu_link_load(void)
{
    char h[1024], img[1100];
    hdd_dir(h, sizeof(h));
    g_mu_link[0] = 0;
    if (xi_mu_linked(h, img, sizeof(img))) {
        const char *b = img;
        for (const char *c = img; *c; c++) {
            if (*c == '/' || *c == '\\') {
                b = c + 1;
            }
        }
        snprintf(g_mu_link, sizeof(g_mu_link), "%s", b);
    }
    g_mu_link_known = true;
}

static void mu_unlink_yes(Dash *d)
{
    (void)d;
    char h[1024];
    hdd_dir(h, sizeof(h));
    xi_mu_unlink(h);
    mu_link_load();
}

/* The linked image and the unit made the same (xi_mu_sync): as the
 * dashboard starts, before a game and after it, when no game has the
 * unit's files open */
void dash_mu_sync(void)
{
    char h[1024], toml[1100] = "";
    hdd_dir(h, sizeof(h));
    if (g_xemu_toml[0]) {
        snprintf(toml, sizeof(toml), "%s", g_xemu_toml);
    } else if (!xi_find_toml(toml, sizeof(toml))) {
        toml[0] = 0;
    }
    char img[1100];
    if (xi_mu_linked(h, img, sizeof(img))) {
        nc_io_closes_wait(-1);      /* (what the game just wrote on the unit) */
    }
    XiReport r;
    memset(&r, 0, sizeof(r));
    if (xi_mu_sync(toml, h, &r)) {
        if (!r.ok) {
            dash_toast(r.error);
        } else if (r.erased) {
            dash_toast(T(S_MU_ERASED));
        }
        g_loaded = false;
        g_disk_gen++;
    }
    g_mu_link_known = false;
}

/* Settings > Controls, not in a game's menu (the unit's files in use) */
void dash_mu_rows(List *l)
{
    const bool busy = xi_running();
    if (list_row(l, T(S_MU_IMPORT), busy ? T(S_IMPORTING) : NULL, NULL) && !busy) {
        dash_browse_file(T(S_MU_IMAGE), "img;bin", mu_image_cb, NULL);
    }
    if (list_selected(l)) {
        dash_help(T(S_H_MU_IMPORT), HELP_NOW);
    }
    if (list_row(l, T(S_MU_EXPORT), NULL, NULL) && !busy) {
        dash_browse_folder(T(S_MU_FOLDER), mu_folder_cb, NULL);
    }
    if (list_selected(l)) {
        dash_help(T(S_H_MU_EXPORT), HELP_NOW);
    }
    if (!g_mu_link_known) {
        mu_link_load();
    }
    if (g_mu_link[0]) {
        if (list_row(l, T(S_MU_LINKED), g_mu_link, NULL) && !busy) {
            dash_ask(T(S_MU_UNLINK_ASK), mu_unlink_yes);
        }
        if (list_selected(l)) {
            dash_help(T(S_H_MU_LINKED), HELP_NOW);
        }
    }
}

/* each frame on the Memory screens and Settings: a file chosen, an import
 * done */
void dash_import_poll(void)
{
    const int mu = SDL_GetAtomicInt(&g_mu_picked);
    if (mu && SDL_CompareAndSwapAtomicInt(&g_mu_picked, mu, 0)) {
        if (mu == 1) {
            dash_ask(T(S_MU_IMPORT_ASK), mu_import_yes);
        } else if (SDL_GetPathInfo(g_mu_img, NULL)) {
            dash_ask(T(S_MU_REPLACE_ASK), mu_export_yes);
        } else {
            mu_run(true);
        }
    }
    if (SDL_CompareAndSwapAtomicInt(&g_toml_picked, 1, 0)) {
        if (g_from_folder) {
            pick_folder();      /* (none chosen: another xbased's saves) */
        } else if (g_xemu_toml[0]) {
            dash_ask(T(S_IMPORT_XEMU_ASK), import_yes);
        }
    }
    if (SDL_CompareAndSwapAtomicInt(&g_folder_picked, 1, 0) && g_save_folder[0] && !xi_running()) {
        char h[1024];
        hdd_dir(h, sizeof(h));
        xi_start_folder(g_save_folder, g_xemu_toml, h);
    }
    if (SDL_CompareAndSwapAtomicInt(&g_content_picked, 1, 0) && g_content_folder[0] && !xi_running()) {
        char h[1024];
        hdd_dir(h, sizeof(h));
        xi_start_content(g_content_folder, h);
    }
    XiReport r;
    if (!xi_take_report(&r)) {
        return;
    }
    char msg[1024];
    g_mu_link_known = false;
    if (!r.ok) {
        snprintf(msg, sizeof(msg), "%s", r.error);
    } else if (r.erased) {
        snprintf(msg, sizeof(msg), "%s", T(S_MU_ERASED));
    } else if (r.content) {
        snprintf(msg, sizeof(msg), T(S_IMPORT_CONTENT_DONE), r.titles, r.files);
    } else if (r.mu) {
        int k = r.mu_out ? snprintf(msg, sizeof(msg), T(S_MU_EXPORT_DONE), r.path, r.files)
                         : snprintf(msg, sizeof(msg), T(S_MU_IMPORT_DONE), r.files, r.titles, r.resigned);
        if (k > 0 && k < (int)sizeof(msg)) {
            if (r.no_keys) {
                snprintf(msg + k, sizeof(msg) - (size_t)k, " %s", T(S_MU_NO_KEYS));
            } else if (r.mu_out && r.no_key) {
                msg[k++] = ' ';
                snprintf(msg + k, sizeof(msg) - (size_t)k, T(S_MU_EXPORT_NOKEY), r.no_key);
            }
        }
    } else {
        snprintf(msg, sizeof(msg), T(r.folder ? S_IMPORT_FOLDER_DONE : S_IMPORT_XEMU_DONE), r.titles, r.files,
                 r.resigned);
    }
    dash_toast(msg);
    g_loaded = false;   /* the list again */
    g_disk_gen++;
}

/* the hard disk is another (dash_room.c): the list again */
void dash_saves_changed(void)
{
    g_loaded = false;
    g_disk_gen++;
}

static void exports_dir(char *out, size_t n)
{
    snprintf(out, n, "%sexports", cfg_data_dir());
}

/* Key=Value lines in UTF-16LE: the value of key */
static bool meta_value(const char *path, const char *key, char *out, size_t n)
{
    size_t len = 0;
    uint8_t *b = SDL_LoadFile(path, &len);
    if (!b) {
        return false;
    }
    char text[2048];
    size_t off = len >= 2 && b[0] == 0xFF && b[1] == 0xFE ? 2 : 0;
    xd_utf16_to_utf8((const uint16_t *)(b + off), (len - off) / 2, text, sizeof(text));
    SDL_free(b);
    const size_t kl = strlen(key);
    for (char *s = text; s && *s;) {
        char *e = strpbrk(s, "\r\n");
        if (!strncmp(s, key, kl) && s[kl] == '=') {
            snprintf(out, n, "%.*s", e ? (int)(e - s - kl - 1) : (int)strlen(s + kl + 1), s + kl + 1);
            return true;
        }
        s = e ? e + strspn(e, "\r\n") : NULL;
    }
    return false;
}

static UiTex *xpr_texture(const char *path)
{
    size_t len = 0;
    uint8_t *b = SDL_LoadFile(path, &len);
    if (!b) {
        return NULL;
    }
    int w, h;
    uint8_t *px = xd_xpr_decode(b, len, &w, &h);
    SDL_free(b);
    if (!px) {
        return NULL;
    }
    UiTex *t = ui_texture_rgba(px, w, h);
    free(px);
    return t;
}

static int64_t dir_bytes(const char *dir, int64_t *mtime)
{
    int64_t total = 0;
    int n = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    for (int i = 0; names && i < n; i++) {
        char p[1300];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        SDL_PathInfo pi;
        if (SDL_GetPathInfo(p, &pi)) {
            if (pi.type == SDL_PATHTYPE_DIRECTORY) {
                total += dir_bytes(p, mtime);
            } else {
                total += (int64_t)pi.size;
                if (mtime && pi.modify_time > *mtime) {
                    *mtime = pi.modify_time;
                }
            }
        }
    }
    SDL_free(names);
    return total;
}

static bool remove_tree(const char *dir)
{
    int n = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    for (int i = 0; names && i < n; i++) {
        char p[1300];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        SDL_PathInfo pi;
        if (SDL_GetPathInfo(p, &pi) && pi.type == SDL_PATHTYPE_DIRECTORY) {
            remove_tree(p);
        } else {
            SDL_RemovePath(p);
        }
    }
    SDL_free(names);
    return SDL_RemovePath(dir);
}

/* a path as the system writes it (shown, or handed to the file manager):
 * Windows' backslashes */
static void native_seps(char *p)
{
#ifdef _WIN32
    for (; *p; p++) {
        if (*p == '/') {
            *p = '\\';
        }
    }
#else
    (void)p;
#endif
}

static bool copy_tree(const char *from, const char *to)
{
    SDL_CreateDirectory(to);
    int n = 0;
    bool ok = true;
    char **names = SDL_GlobDirectory(from, NULL, 0, &n);
    for (int i = 0; names && i < n; i++) {
        char a[1300], b[1300];
        if (strpbrk(names[i], "/\\")) {
            continue;   /* (the glob lists the whole tree: this level's own, the call below the rest) */
        }
        snprintf(a, sizeof(a), "%s/%s", from, names[i]);
        snprintf(b, sizeof(b), "%s/%s", to, names[i]);
        SDL_PathInfo pi;
        if (SDL_GetPathInfo(a, &pi) && pi.type == SDL_PATHTYPE_DIRECTORY) {
            ok &= copy_tree(a, b);
        } else {
            ok &= SDL_CopyFile(a, b);
        }
    }
    SDL_free(names);
    return ok;
}

static void free_entries(Entry *e, int n)
{
    for (int i = 0; i < n; i++) {
        if (e[i].icon) {
            ui_texture_free(e[i].icon);
            e[i].icon = NULL;
        }
    }
}

static int cmp_name(const void *a, const void *b)
{
    return SDL_strcasecmp(((const Entry *)a)->name, ((const Entry *)b)->name);
}

static void load_titles(void)
{
    free_entries(g_titles, g_ntitles);
    g_ntitles = 0;
    char ud[1100];
    udata_dir(ud, sizeof(ud));
    int n = 0;
    char **names = SDL_GlobDirectory(ud, NULL, 0, &n);
    for (int i = 0; names && i < n && g_ntitles < MAX_TITLES; i++) {
        if (strlen(names[i]) != 8) {
            continue;
        }
        Entry *e = &g_titles[g_ntitles];
        memset(e, 0, sizeof(*e));
        snprintf(e->dir, sizeof(e->dir), "%s/%s", ud, names[i]);
        SDL_PathInfo pi;
        if (!SDL_GetPathInfo(e->dir, &pi) || pi.type != SDL_PATHTYPE_DIRECTORY) {
            continue;
        }
        snprintf(e->id, sizeof(e->id), "%s", names[i]);
        char p[1300];
        snprintf(p, sizeof(p), "%s/TitleMeta.xbx", e->dir);
        meta_value(p, "TitleName", e->name, sizeof(e->name));
        lib_name_of_title((uint32_t)strtoul(names[i], NULL, 16), e->name, sizeof(e->name));
        if (!e->name[0]) {
            snprintf(e->name, sizeof(e->name), "%s", names[i]);
        }
        snprintf(p, sizeof(p), "%s/TitleImage.xbx", e->dir);
        e->icon = xpr_texture(p);
        e->bytes = dir_bytes(e->dir, &e->mtime);
        g_ntitles++;
    }
    SDL_free(names);
    qsort(g_titles, g_ntitles, sizeof(Entry), cmp_name);
    g_loaded = true;
}

static void load_saves(void)
{
    free_entries(g_saves, g_nsaves);
    g_nsaves = 0;
    int n = 0;
    char **names = SDL_GlobDirectory(g_title->dir, NULL, 0, &n);
    for (int i = 0; names && i < n && g_nsaves < MAX_SAVES; i++) {
        Entry *e = &g_saves[g_nsaves];
        memset(e, 0, sizeof(*e));
        snprintf(e->dir, sizeof(e->dir), "%s/%s", g_title->dir, names[i]);
        SDL_PathInfo pi;
        if (!SDL_GetPathInfo(e->dir, &pi) || pi.type != SDL_PATHTYPE_DIRECTORY) {
            continue;
        }
        snprintf(e->id, sizeof(e->id), "%.15s", names[i]);
        char p[1300];
        snprintf(p, sizeof(p), "%s/SaveMeta.xbx", e->dir);
        if (!meta_value(p, "Name", e->name, sizeof(e->name))) {
            snprintf(e->name, sizeof(e->name), "%s", names[i]);
        }
        snprintf(p, sizeof(p), "%s/SaveImage.xbx", e->dir);
        e->icon = xpr_texture(p);
        if (!e->icon) {
            snprintf(p, sizeof(p), "%s/SaveImage.xbx", g_title->dir);
            e->icon = xpr_texture(p);
        }
        e->bytes = dir_bytes(e->dir, &e->mtime);
        g_nsaves++;
    }
    SDL_free(names);
    /* saves exported earlier and gone from the disk: offered back */
    char ex[1100], exd[1200];
    exports_dir(ex, sizeof(ex));
    snprintf(exd, sizeof(exd), "%s/%s", ex, g_title->id);
    names = SDL_GlobDirectory(exd, NULL, 0, &n);
    for (int i = 0; names && i < n && g_nsaves < MAX_SAVES; i++) {
        bool have = false;
        for (int k = 0; k < g_nsaves; k++) {
            have |= !strcmp(g_saves[k].id, names[i]);
        }
        char d[1300];
        snprintf(d, sizeof(d), "%s/%s", exd, names[i]);
        SDL_PathInfo pi;
        if (have || !SDL_GetPathInfo(d, &pi) || pi.type != SDL_PATHTYPE_DIRECTORY) {
            continue;
        }
        Entry *e = &g_saves[g_nsaves++];
        memset(e, 0, sizeof(*e));
        snprintf(e->dir, sizeof(e->dir), "%s", d);
        snprintf(e->id, sizeof(e->id), "%.15s", names[i]);
        char p[1400];
        snprintf(p, sizeof(p), "%s/SaveMeta.xbx", d);
        if (!meta_value(p, "Name", e->name, sizeof(e->name))) {
            snprintf(e->name, sizeof(e->name), "%s", names[i]);
        }
        snprintf(p, sizeof(p), "%s/SaveImage.xbx", d);
        e->icon = xpr_texture(p);
        e->bytes = dir_bytes(d, &e->mtime);
        e->exported_only = true;
    }
    SDL_free(names);
}

/* "block" or "blocks" for n of them, as the interface's language says it */
static const char *blocks_word(long long n)
{
    const long long d = n % 10, h = n % 100;
    const bool few = d >= 2 && d <= 4 && (h < 12 || h > 14);
    switch (i18n_lang()) {
    case L_RU:
        return d == 1 && h != 11 ? T(S_BLOCK) : few ? T(S_BLOCKS_FEW) : T(S_BLOCKS);
    case L_PL:
        return n == 1 ? T(S_BLOCK) : few ? T(S_BLOCKS_FEW) : T(S_BLOCKS);
    case L_FR:
        return n <= 1 ? T(S_BLOCK) : T(S_BLOCKS);
    default:
        return n == 1 ? T(S_BLOCK) : T(S_BLOCKS);
    }
}

static void size_text(int64_t bytes, char *out, size_t n)
{
    /* the console counts 16 KiB blocks */
    const long long b = (long long)((bytes + 16383) / 16384);
    snprintf(out, n, "%lld %s", b, blocks_word(b));
}

/* X on a title (#468): its saves, or everything the emulator keeps of the
 * game besides: its settings (settings/<ID>.<version>.ini), its save states
 * (states/<ID>.<version>/) and the cover and icon (covers/<ID>.<version>.png,
 * .icon.png, .ico) of the versions no longer in the library (those still
 * there keep theirs: the library shows them, and the icon comes only from
 * its disc). Its exported saves (exports/) stay: copies the player made. */
static bool g_del_all;

/* in dir, the files or folders named <id>.<anything> (any case) */
static void remove_named(const char *dir, const char *id, bool art)
{
    char pat[32];
    snprintf(pat, sizeof(pat), "%s.*", id);
    int n = 0;
    char **names = SDL_GlobDirectory(dir, pat, SDL_GLOB_CASEINSENSITIVE, &n);
    for (int i = 0; names && i < n; i++) {
        if (strchr(names[i], '/') || strchr(names[i], '\\')) {
            continue;   /* (one level: the pattern's) */
        }
        if (art) {
            /* "<ID>.<version>" first: the library's key (an entry's own
             * cover, #671, "<ID>.<version>#<name>#<disc>.png") */
            char key[32];
            const char *dot = strchr(names[i], '.');
            const char *end = dot ? dot + 1 + strcspn(dot + 1, ".#") : NULL;
            if (!end || !*end || end - names[i] >= (ptrdiff_t)sizeof(key)) {
                continue;
            }
            snprintf(key, sizeof(key), "%.*s", (int)(end - names[i]), names[i]);
            if (lib_has_key(key)) {
                continue;
            }
        }
        char p[1300];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        SDL_PathInfo pi;
        if (SDL_GetPathInfo(p, &pi) && pi.type == SDL_PATHTYPE_DIRECTORY) {
            remove_tree(p);
        } else {
            SDL_RemovePath(p);
        }
    }
    SDL_free(names);
}

static void del_title(Dash *d)
{
    (void)d;
    const Entry *e = &g_titles[g_target];
    remove_tree(e->dir);
    if (g_del_all) {
        char dir[1100];
        static const char *const k_dirs[3] = {"settings", "states", "covers"};
        for (int i = 0; i < 3; i++) {
            snprintf(dir, sizeof(dir), "%s%s", i == 1 ? cfg_room_dir() : cfg_data_dir(), k_dirs[i]);
            remove_named(dir, e->id, i == 2);
        }
        /* the game's settings still read since it was last opened go too:
         * kept, the next save of any setting wrote them back (#787) */
        if (D.cur && D.game.path[0] && D.cur->g.title_id == (uint32_t)strtoul(e->id, NULL, 16)) {
            cfg_load(&D.game, D.game.path);
        }
    }
    load_titles();
}

static void del_title_choice(Dash *d, int choice)
{
    (void)d;
    g_del_all = choice == 1;
    dash_ask(T(S_CONFIRM_DELETE), del_title);
}

void scr_memory(void)
{
    const float W = ui_w(), H = ui_h();
    dash_import_poll();
    if (!g_loaded || D.anim == 0) {
        load_titles();
    }
    int64_t total = 0;
    for (int i = 0; i < g_ntitles; i++) {
        total += g_titles[i].bytes;
    }
    char sub[96];
    size_text(total, sub, sizeof(sub));
    if (xi_running()) {
        snprintf(sub, sizeof(sub), "%s", T(S_IMPORTING));
    }
    draw_header(T(S_MEMORY), sub);
    if (!g_ntitles) {
        ui_text(W / 2, H * 0.45f, T(S_NO_SAVES), 26, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_CENTER);
    }
    List l;
    list_begin(&l, 74, 150, W - 148, H - 244, 76);
    for (int i = 0; i < g_ntitles; i++) {
        Entry *e = &g_titles[i];
        char sz[48];
        size_text(e->bytes, sz, sizeof(sz));
        if (list_row_icon(&l, e->icon, e->name, e->id, sz, NULL)) {
            g_title = e;
            D.sel[SCR_MEMORY_TITLE] = 0;
            load_saves();
            dash_push(SCR_MEMORY_TITLE);
        }
        if (list_selected(&l) && D.in.x) {
            g_target = i;
            static const char *choices[2];
            choices[0] = T(S_DELETE_SAVES_ONLY);
            choices[1] = T(S_DELETE_ALL_OF_GAME);
            /* a game in the library keeps its cover (remove_named): the
             * question says so (#787) */
            const bool in_lib = lib_has_title((uint32_t)strtoul(e->id, NULL, 16));
            dash_choose(T(in_lib ? S_DELETE_WHAT_LIB_Q : S_DELETE_WHAT_Q), choices, 2, del_title_choice);
        }
    }
    list_end(&l);
    if (D.in.y) {
        import_ask();
    }
    if (D.in.back) {
        dash_pop();
    }
    draw_hints(T(S_SELECT), T(S_BACK), T(S_DELETE), T(S_IMPORT_SAVES));
}

static void del_save(Dash *d)
{
    (void)d;
    remove_tree(g_saves[g_target].dir);
    load_saves();
}

/* a save copied out: to base/<title ID>/<save>, the title's own files with
 * it (icons and names on another console) */
static void copy_save(const char *base, const char *dir, const char *id)
{
    char to[1400], tf[1300], tt[1500], msg[1600];
    snprintf(to, sizeof(to), "%s/%s", base, g_title->id);
    SDL_CreateDirectory(to);
    static const char *const k_tf[] = {"TitleMeta.xbx", "TitleImage.xbx", "SaveImage.xbx"};
    for (int f = 0; f < 3; f++) {
        snprintf(tf, sizeof(tf), "%s/%s", g_title->dir, k_tf[f]);
        snprintf(tt, sizeof(tt), "%s/%s", to, k_tf[f]);
        SDL_CopyFile(tf, tt);
    }
    snprintf(tt, sizeof(tt), "%s/%s", to, id);
    native_seps(tt);
    if (copy_tree(dir, tt)) {
        snprintf(msg, sizeof(msg), "%s %s", T(S_EXPORTED_TO), tt);
    } else {
        snprintf(msg, sizeof(msg), "%s", SDL_GetError());
    }
    dash_toast(msg);
}

#ifdef XBASED_UWP
/* the Xbox: the exports' folder is the app's own, which nothing else there
 * opens, so the save goes to a folder chosen in the dashboard's browser (a
 * USB drive's, say) */
static char g_copy_dir[1100], g_copy_id[16], g_copy_to[1100];
static SDL_AtomicInt g_copy_picked;     /* 1: a folder chosen (g_copy_to) */

static void SDLCALL copy_cb(void *ud, const char *const *files, int filter)
{
    (void)ud;
    (void)filter;
    if (files && files[0] && files[0][0]) {
        snprintf(g_copy_to, sizeof(g_copy_to), "%s", files[0]);
        SDL_SetAtomicInt(&g_copy_picked, 1);
    }
}
#endif

void scr_memory_title(void)
{
    const float W = ui_w(), H = ui_h();
#ifdef XBASED_UWP
    if (SDL_CompareAndSwapAtomicInt(&g_copy_picked, 1, 0)) {
        copy_save(g_copy_to, g_copy_dir, g_copy_id);
    }
#endif
    draw_header(g_title->name, T(S_SAVED_GAMES));
    List l;
    list_begin(&l, 74, 150, W - 148, H - 244, 76);
    for (int i = 0; i < g_nsaves; i++) {
        Entry *e = &g_saves[i];
        char sub[160] = "", sz[48];
        if (e->mtime) {
            SDL_DateTime dt;
            SDL_TimeToDateTime(e->mtime, &dt, true);
            snprintf(sub, sizeof(sub), "%04d-%02d-%02d %s%s", dt.year, dt.month, dt.day, dash_hm(dt.hour, dt.minute),
                     e->exported_only ? "  [exports]" : "");
        }
        size_text(e->bytes, sz, sizeof(sz));
        list_row_icon(&l, e->icon, e->name, sub, sz, NULL);
        if (list_selected(&l)) {
            if (D.in.x && !e->exported_only) {
                g_target = i;
                dash_ask(T(S_CONFIRM_DELETE), del_save);
            }
            if (D.in.y || D.in.ok) {
                if (e->exported_only) {
                    /* back to the disk */
                    char to[1400];
                    snprintf(to, sizeof(to), "%s/%s", g_title->dir, e->id);
                    if (copy_tree(e->dir, to)) {
                        dash_toast(T(S_IMPORT));
                        load_saves();
                        break;
                    }
                } else {
#ifdef XBASED_UWP
                    snprintf(g_copy_dir, sizeof(g_copy_dir), "%s", e->dir);
                    snprintf(g_copy_id, sizeof(g_copy_id), "%s", e->id);
                    dash_browse_folder(T(S_EXPORT_FOLDER), copy_cb, NULL);
#else
                    char ex[1100];
                    exports_dir(ex, sizeof(ex));
                    SDL_CreateDirectory(ex);
                    copy_save(ex, e->dir, e->id);
#endif
                }
            }
        }
    }
    list_end(&l);
    if (D.in.back) {
        load_titles();
        dash_pop();
    }
    draw_hints(T(S_EXPORT), T(S_BACK), T(S_DELETE), T(S_COPY));
}

/* ---- a game's saves, from its page (#563): its list (the Memory screen's),
 * where they and its save states are kept (opened in the file manager: not
 * on the Xbox, whose files only the app reaches), and saves imported or
 * copied out to a folder */

static Entry g_game;                    /* the game's UDATA folder, as a Memory title */
static const LibGame *g_game_of;        /* the game g_game is of */
static int g_game_saves;                /* its saves on the disk */
static int g_game_gen = -1;             /* g_disk_gen when they were read (the Memory list's g_loaded is its own) */
static char g_export_to[1100];
static SDL_AtomicInt g_export_picked;   /* 1: a folder chosen to copy them to */

static void SDLCALL export_cb(void *ud, const char *const *files, int filter)
{
    (void)ud;
    (void)filter;
    if (files && files[0] && files[0][0]) {
        snprintf(g_export_to, sizeof(g_export_to), "%s", files[0]);
        SDL_SetAtomicInt(&g_export_picked, 1);
    }
}

/* the game's folder under UDATA (its title ID in hex, any case: the games
 * name it in small letters) and its saves */
static void game_load(const LibGame *g)
{
    char ud[1100], id[16];
    udata_dir(ud, sizeof(ud));
    snprintf(id, sizeof(id), "%08x", g->g.title_id);
    int n = 0;
    char **names = SDL_GlobDirectory(ud, id, SDL_GLOB_CASEINSENSITIVE, &n);
    snprintf(g_game.id, sizeof(g_game.id), "%s", names && n ? names[0] : id);
    SDL_free(names);
    snprintf(g_game.dir, sizeof(g_game.dir), "%s/%s", ud, g_game.id);
    snprintf(g_game.name, sizeof(g_game.name), "%s", g->g.title);
    g_game_of = g;
    g_title = &g_game;
    load_saves();
    g_game_saves = 0;
    for (int i = 0; i < g_nsaves; i++) {
        g_game_saves += !g_saves[i].exported_only;
    }
}

/* dir in the file manager (the nearest folder of it there is) */
static void open_dir(const char *dir)
{
    char p[1100];
    snprintf(p, sizeof(p), "%s", dir);
#ifdef __ANDROID__
    dash_toast(p);      /* (no file manager opens a path: where it is, or will be) */
    return;
#endif
    SDL_PathInfo pi;
    while (!SDL_GetPathInfo(p, &pi) || pi.type != SDL_PATHTYPE_DIRECTORY) {
        char *s = strrchr(p, '/'), *b = strrchr(p, '\\');
        if (b > s) {
            s = b;
        }
        if (!s || s == p) {
            return;
        }
        *s = 0;
    }
    native_seps(p);
    if (!SDL_OpenURL(p)) {
        dash_toast(SDL_GetError());
    }
}

#ifdef __ANDROID__
#define S_H_FOLDER_ROW S_H_SHOW_FOLDER      /* (open_dir: its path shown) */
#else
#define S_H_FOLDER_ROW S_H_OPEN_FOLDER
#endif

/* a folder's last parts, the ones that tell it apart */
static void dir_tail(const char *dir, char *out, size_t n)
{
    const char *t = dir + strlen(dir);
    for (int parts = 0; t > dir && parts < 3;) {
        t--;
        if (*t == '/' || *t == '\\') {
            parts++;
        }
    }
    snprintf(out, n, "%s%s", t > dir ? "..." : "", t);
#ifdef _WIN32
    for (char *c = out; *c; c++) {
        if (*c == '/') {
            *c = '\\';
        }
    }
#endif
}

void scr_game_saves(void)
{
    const LibGame *g = D.cur;
    const float W = ui_w(), H = ui_h();
    dash_import_poll();
    if (g != g_game_of || D.anim == 0 || g_game_gen != g_disk_gen) {
        game_load(g);
        g_game_gen = g_disk_gen;
    }
    if (SDL_CompareAndSwapAtomicInt(&g_export_picked, 1, 0)) {
        char to[1300];
        snprintf(to, sizeof(to), "%s/%s", g_export_to, g_game.id);
        native_seps(to);
        char msg[1500];
        if (copy_tree(g_game.dir, to)) {
            snprintf(msg, sizeof(msg), "%s %s", T(S_EXPORTED_TO), to);
        } else {
            snprintf(msg, sizeof(msg), "%s", SDL_GetError());
        }
        dash_toast(msg);
    }
    draw_header(g->g.title, xi_running() ? T(S_IMPORTING) : T(S_SAVED_GAMES));
    List l;
    list_begin(&l, 74, 150, W - 148, H - 244, 66);
    char v[1200];
    snprintf(v, sizeof(v), "%d", g_game_saves);
    if (list_row(&l, T(S_SAVES_LIST), v, NULL)) {
        if (g_nsaves) {
            g_title = &g_game;
            D.sel[SCR_MEMORY_TITLE] = 0;
            dash_push(SCR_MEMORY_TITLE);
        } else {
            dash_toast(T(S_NO_SAVES_GAME));
        }
    }
#ifndef XBASED_UWP
    dir_tail(g_game.dir, v, sizeof(v));
    if (list_row(&l, T(S_SAVES_WHERE), v, NULL)) {
        open_dir(g_game.dir);
    }
    if (list_selected(&l)) {
        dash_help(T(S_H_FOLDER_ROW), HELP_NOW);
    }
    char sd[1100];
    states_dir(g, sd, sizeof(sd));
    dir_tail(sd, v, sizeof(v));
    if (list_row(&l, T(S_STATES_WHERE), v, NULL)) {
        open_dir(sd);
    }
    if (list_selected(&l)) {
        dash_help(T(S_H_FOLDER_ROW), HELP_NOW);
    }
#endif
    if (list_row(&l, T(S_IMPORT_SAVES_ROW), NULL, NULL)) {
        import_ask();
    }
    if (list_row(&l, T(S_EXPORT_SAVES_ROW), NULL, NULL)) {
        if (g_game_saves) {
            dash_browse_folder(T(S_EXPORT_FOLDER), export_cb, NULL);
        } else {
            dash_toast(T(S_NO_SAVES_GAME));
        }
    }
    list_end(&l);
    if (D.in.back) {
        g_game_of = NULL;   /* (g_title: the Memory screen's again) */
        dash_pop();
    }
    draw_hints(T(S_SELECT), T(S_BACK), NULL, NULL);
}
