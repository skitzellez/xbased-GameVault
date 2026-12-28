/*
 * xbased front end — settings files (config.h).
 */
#include "native/app/ui/config.h"
#include "native/app/ui/input_map.h"
#include "native/core/debugopts.h"
#ifdef XBASED_UWP
#include "native/compat/uwp/uwp.h"
#endif
#ifdef __ANDROID__
#include "native/compat/android/android_app.h"
#endif

#include <SDL3/SDL.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#endif

/* the files as this process last read or wrote them (their modification
 * times): one written by something else since is cfg_changed_outside's */
static struct {
    char path[1024];
    SDL_Time mtime;
} g_seen[8];

static SDL_Time file_time(const char *path)
{
    SDL_PathInfo pi;
    return SDL_GetPathInfo(path, &pi) ? pi.modify_time : 0;
}

static void seen_now(const char *path)
{
    int k = 0;
    while (k < 7 && g_seen[k].path[0] && strcmp(g_seen[k].path, path)) {
        k++;
    }
    snprintf(g_seen[k].path, sizeof(g_seen[k].path), "%s", path);
    g_seen[k].mtime = file_time(path);
}

bool cfg_changed_outside(const Config *c)
{
    for (int k = 0; k < 8 && g_seen[k].path[0]; k++) {
        if (!strcmp(g_seen[k].path, c->path)) {
            return file_time(c->path) != g_seen[k].mtime;
        }
    }
    return false;
}

static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = 0;
    }
    size_t i = 0;
    while (s[i] == ' ' || s[i] == '\t') {
        i++;
    }
    memmove(s, s + i, strlen(s + i) + 1);
}

FILE *cfg_open(const char *path)
{
    FILE *f = fopen(path, "rb");
#ifdef _WIN32
    for (int i = 0; !f && errno == EACCES && i < 40; i++) {
        SDL_Delay(5);
        f = fopen(path, "rb");
    }
#endif
    return f;
}

void cfg_load(Config *c, const char *path)
{
    /* path may be c's own (a reload: cfg_load(c, c->path)): kept before
     * c is cleared. Cleared first, it read as "", the dashboard showed the
     * defaults after each game, and saved its settings nowhere. */
    char p[sizeof(c->path)];
    snprintf(p, sizeof(p), "%s", path);
    memset(c, 0, sizeof(*c));
    snprintf(c->path, sizeof(c->path), "%s", p);
    path = c->path;
    seen_now(path);
    FILE *f = cfg_open(path);
    if (!f) {
        return;
    }
    char line[600];
    bool head = true;
    while (fgets(line, sizeof(line), f)) {
        trim(line);
        if (!line[0] || line[0] == '#') {
            /* the file's own comments: those before its first empty line
             * or option (the notes cfg_save puts above each option come
             * after an empty line, and are written again each time) */
            head = head && line[0];
            if (head && strlen(c->comments) + strlen(line) + 2 < sizeof(c->comments)) {
                strcat(c->comments, line);
                strcat(c->comments, "\n");
            }
            continue;
        }
        head = false;
        char *eq = strchr(line, '=');
        if (eq) {
            *eq = 0;
            trim(line);
            char *v = eq + 1;
            trim(v);
            cfg_add(c, line, v);
        } else {
            cfg_add(c, line, "");
            c->flag[c->n - 1] = true;
        }
    }
    fclose(f);
}

/* The settings written to a file of this process's own, then put in the
 * file's place in one step (#601). Two processes saving at once (the two
 * dashboards a game's quit left) shared one ".tmp": the second emptied the
 * first's as it was written, and its remove took away the file the first had
 * just put in place, so there was no settings file left; the next start had
 * the defaults and saved them over everything. Removed before the rename, the
 * file was also missing for a moment, and read then, it was the defaults too. */
bool cfg_save(const Config *c)
{
    char tmp[1100];
#ifdef _WIN32
    snprintf(tmp, sizeof(tmp), "%s.%lu.tmp", c->path, (unsigned long)GetCurrentProcessId());
#else
    snprintf(tmp, sizeof(tmp), "%s.%ld.tmp", c->path, (long)getpid());
#endif
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        return false;
    }
    /* the header: the file's own comments, or xbased's (a game's file
     * saying what it is over the global one's), an empty line after it */
    static const char k_head[] = "# xbased options, one a line (the command line's come after and win)\n";
    static const char k_game_head[] = "# This game's own options, over xbased.ini's (the command line's come after "
                                      "and win).\n# Take a line out and the game uses the global setting again.\n";
    const bool game = strcmp(c->path, cfg_global_path()) != 0;
    const bool own = c->comments[0] && strcmp(c->comments, k_head) && strcmp(c->comments, k_game_head);
    fputs(own ? c->comments : game ? k_game_head : k_head, f);
    fputs("\n", f);
    /* each option with a note on what it does above it, once for a run of
     * them that share one (a player's buttons, the game folders) (#794) */
    const char *last = NULL;
    for (int i = 0; i < c->n; i++) {
        const char *doc = cfg_doc(c->key[i]);
        if (doc && doc != last) {
            fprintf(f, "# %s\n", doc);
        }
        last = doc;
        if (c->flag[i]) {
            fprintf(f, "%s\n", c->key[i]);
        } else {
            fprintf(f, "%s=%s\n", c->key[i], c->val[i]);
        }
    }
    bool ok = !ferror(f);
    ok = fclose(f) == 0 && ok;     /* (a disk that's full: the old file kept) */
    /* in its place at once (Windows: a reader that has it open for that
     * moment refuses the replace, tried again) */
    for (int i = 0; ok && i < 40 && !SDL_RenamePath(tmp, c->path); i++) {
        if (i == 39) {
            ok = false;
        } else {
            SDL_Delay(5);
        }
    }
    if (!ok) {
        remove(tmp);
    }
    seen_now(c->path);
    return ok;
}

static int find(const Config *c, const char *key)
{
    for (int i = c->n - 1; i >= 0; i--) {
        if (!strcmp(c->key[i], key)) {
            return i;
        }
    }
    return -1;
}

const char *cfg_get(const Config *c, const char *key)
{
    const int i = find(c, key);
    return i < 0 ? NULL : c->flag[i] ? "1" : c->val[i];
}

int cfg_int(const Config *c, const char *key, int def)
{
    const char *v = cfg_get(c, key);
    return v && *v ? atoi(v) : def;
}

bool cfg_bool(const Config *c, const char *key, bool def)
{
    const char *v = cfg_get(c, key);
    return v ? strcmp(v, "0") && strcmp(v, "off") && strcmp(v, "false") : def;
}

void cfg_set(Config *c, const char *key, const char *val)
{
    const int i = find(c, key);
    if (i >= 0) {
        snprintf(c->val[i], sizeof(c->val[i]), "%s", val);
        c->flag[i] = false;
        return;
    }
    cfg_add(c, key, val);
}

void cfg_set_int(Config *c, const char *key, int v)
{
    char b[16];
    snprintf(b, sizeof(b), "%d", v);
    cfg_set(c, key, b);
}

void cfg_set_bool(Config *c, const char *key, bool v)
{
    cfg_set(c, key, v ? "1" : "0");
}

bool cfg_shaders_migrate(Config *c)
{
    bool had = false;
    /* 2 (1.1): every install starts in the hybrid mode once, whatever it had
     * chosen (shaders, the old asyncpipe and prebuild); the choice made after
     * that stays */
    const char *reset = cfg_get(c, "shaders.reset");
    if (!reset || atoi(reset) < 2) {
        had = cfg_get(c, "asyncpipe") || cfg_get(c, "prebuild") || cfg_get(c, "shaders");
        cfg_unset(c, "asyncpipe");
        cfg_unset(c, "prebuild");
        cfg_unset(c, "shaders");
        cfg_set(c, "shaders.reset", "4");
    } else if (atoi(reset) < 3) {
        /* 3 (1.1.2): the cached shaders built before the game, on by default
         * now: an earlier choice of it goes once */
        had = cfg_get(c, "prebuild") != NULL;
        cfg_unset(c, "prebuild");
        cfg_set(c, "shaders.reset", "3");
    }
    reset = cfg_get(c, "shaders.reset");
    if (atoi(reset) < 4) {
        /* 4 (1.2): another GPU layer (1.0.94's, with its own interpreters):
         * the shader mode chosen for 1.1's goes once, every install in the
         * hybrid mode, the default */
        had |= cfg_get(c, "shaders") != NULL;
        cfg_unset(c, "shaders");
        cfg_set(c, "shaders.reset", "4");
    }
    reset = cfg_get(c, "shaders.reset");
    if (atoi(reset) < 5) {
        /* 5 (after 1.2.34): the interpreters on every GPU now (AMD's, Dozen's,
         * without pipeline libraries): the shader mode chosen before goes
         * once, every install in the hybrid mode */
        had |= cfg_get(c, "shaders") != NULL;
        cfg_unset(c, "shaders");
        cfg_set(c, "shaders.reset", "5");
    }
    reset = cfg_get(c, "shaders.reset");
    if (atoi(reset) < 6) {
        /* 6 (1.4.0): the sticks round with a 5% dead zone by default; the
         * old defaults (square, 10%), saved by stepping through them, go
         * once */
        static const char *const shape[] = {"stick.shape", "stick.lshape", "stick.rshape"};
        static const char *const dz[] = {"deadzone", "stick.ldeadzone", "stick.rdeadzone"};
        for (int i = 0; i < 3; i++) {
            const char *v = cfg_get(c, shape[i]);
            if (v && !strcmp(v, "square")) {
                cfg_unset(c, shape[i]);
                had = true;
            }
            v = cfg_get(c, dz[i]);
            if (v && atoi(v) == 10) {
                cfg_unset(c, dz[i]);
                had = true;
            }
        }
        cfg_set(c, "shaders.reset", "6");
    }
    reset = cfg_get(c, "shaders.reset");
    if (atoi(reset) < 7) {
        /* 7 (1.4.8): other default keys */
        Config *base = strcmp(c->path, cfg_global_path()) ? malloc(sizeof(*base)) : NULL;
        if (base) {
            cfg_load(base, cfg_global_path());
        }
        had |= im_keys_migrate(c, base);
        free(base);
        cfg_set(c, "shaders.reset", "7");
    }
    /* the crops (1.3.8, #756): each side on its own, cropl, cropr, cropt and
     * cropb; the old pair's value (croph, cropv: both sides at once) goes
     * to each of its two, unless set already */
    static const char *const crops[2][3] = {{"croph", "cropl", "cropr"}, {"cropv", "cropt", "cropb"}};
    for (int i = 0; i < 2; i++) {
        const char *v = cfg_get(c, crops[i][0]);
        if (v) {
            char b[16];
            snprintf(b, sizeof(b), "%s", v);
            for (int k = 1; k <= 2; k++) {
                if (!cfg_get(c, crops[i][k])) {
                    cfg_set(c, crops[i][k], b);
                }
            }
            cfg_unset(c, crops[i][0]);
            had = true;
        }
    }
    /* the GPU precision (1.1.2's exact or fast): this layer hasn't it */
    if (cfg_get(c, "precision")) {
        cfg_unset(c, "precision");
        had = true;
    }
    /* the asynchronous shaders' switch (asyncpipe) as the mode it was: on, "async";
     * off, the default one */
    const char *a = cfg_get(c, "asyncpipe");
    if (a) {
        if (strcmp(a, "0")) {
            cfg_set(c, "shaders", "async");
        }
        cfg_unset(c, "asyncpipe");
        had = true;
    }
    return had;
}

void cfg_unset(Config *c, const char *key)
{
    for (int i = c->n - 1; i >= 0; i--) {
        if (!strcmp(c->key[i], key)) {
            memmove(&c->key[i], &c->key[i + 1], sizeof(c->key[0]) * (size_t)(c->n - i - 1));
            memmove(&c->val[i], &c->val[i + 1], sizeof(c->val[0]) * (size_t)(c->n - i - 1));
            memmove(&c->flag[i], &c->flag[i + 1], sizeof(c->flag[0]) * (size_t)(c->n - i - 1));
            c->n--;
        }
    }
}

int cfg_all(const Config *c, const char *key, const char **out, int max)
{
    int k = 0;
    for (int i = 0; i < c->n && k < max; i++) {
        if (!strcmp(c->key[i], key)) {
            out[k++] = c->val[i];
        }
    }
    return k;
}

void cfg_add(Config *c, const char *key, const char *val)
{
    if (c->n >= CFG_MAX) {
        return;
    }
    snprintf(c->key[c->n], sizeof(c->key[0]), "%s", key);
    snprintf(c->val[c->n], sizeof(c->val[0]), "%s", val);
    c->flag[c->n] = false;
    c->n++;
}

void cfg_remove_value(Config *c, const char *key, const char *val)
{
    for (int i = c->n - 1; i >= 0; i--) {
        if (!strcmp(c->key[i], key) && !strcmp(c->val[i], val)) {
            memmove(&c->key[i], &c->key[i + 1], sizeof(c->key[0]) * (size_t)(c->n - i - 1));
            memmove(&c->val[i], &c->val[i + 1], sizeof(c->val[0]) * (size_t)(c->n - i - 1));
            memmove(&c->flag[i], &c->flag[i + 1], sizeof(c->flag[0]) * (size_t)(c->n - i - 1));
            c->n--;
        }
    }
}

const char *cfg_exe_dir(void)
{
#ifdef __ANDROID__
    /* the APK's fonts, mods, cheats: copied out by the app (android/: its
     * xbasedAppDir), a separator at the end; XBASED_APP_DIR (tests) first */
    static char app[1024];
    const char *a = getenv("XBASED_APP_DIR");
    if (a && a[0]) {
        return a;
    }
    if (app[0] || nc_android_string("xbasedAppDir", app, sizeof(app))) {
        return app;
    }
#endif
    const char *b = SDL_GetBasePath();
    return b ? b : "./";
}

const char *cfg_global_path(void)
{
    const char *e = getenv("XBASED_CONFIG");
    if (e && e[0]) {
        return e;
    }
    static char p[1100];
    snprintf(p, sizeof(p), "%sxbased.ini", cfg_data_dir());
    return p;
}

/* a folder's contents removed, the folder kept; the files removed */
static int rm_inside(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) {
        return 0;
    }
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        char p[1400];
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            n += rm_inside(p);
            rmdir(p);
        } else if (remove(p) == 0) {
            n++;
        }
    }
    closedir(d);
    return n;
}

int cfg_old_game_cache(const char *hdd)
{
    int n = 0;
    for (int p = 3; p <= 5; p++) {
        char path[1200];
        snprintf(path, sizeof(path), "%s/Partition%d", hdd, p);
        n += rm_inside(path);
        rmdir(path);
        snprintf(path, sizeof(path), "%s/raw-partition%d.bin", hdd, p);
        if (remove(path) == 0) {
            n++;
        }
    }
    return n;
}

#ifdef XBASED_UWP
static char g_room[1100];
static bool g_room_read;

static void room_note(char *out, size_t n)
{
    snprintf(out, n, "%ssave_folder.txt", cfg_data_dir());
}

const char *cfg_room_dir(void)
{
    /* (first asked as the program starts, before any thread: exe_dir) */
    if (!g_room_read) {
        g_room_read = true;
        char p[1200], line[1100] = "";
        room_note(p, sizeof(p));
        FILE *f = fopen(p, "rb");
        if (f) {
            if (fgets(line, sizeof(line), f)) {
                line[strcspn(line, "\r\n")] = 0;
            }
            fclose(f);
        }
        snprintf(g_room, sizeof(g_room), "%s", line);
    }
    return g_room[0] ? g_room : cfg_data_dir();
}

bool cfg_room_there(void)
{
    char p[1200];
    SDL_PathInfo pi;
    if (!strcmp(cfg_room_dir(), cfg_data_dir())) {
        return true;
    }
    snprintf(p, sizeof(p), "%shdd", cfg_room_dir());
    return SDL_GetPathInfo(p, &pi) && pi.type == SDL_PATHTYPE_DIRECTORY;
}

bool cfg_room_set(const char *dir)
{
    char p[1200], t[1250];
    const bool home = !strcmp(dir, cfg_data_dir());
    cfg_room_dir();
    room_note(p, sizeof(p));
    if (home) {
        SDL_PathInfo pi;
        if (SDL_GetPathInfo(p, &pi) && !SDL_RemovePath(p)) {
            return false;
        }
        g_room[0] = 0;
        return true;
    }
    snprintf(t, sizeof(t), "%s.new", p);
    FILE *f = fopen(t, "wb");
    if (!f) {
        return false;
    }
    bool ok = fprintf(f, "%s\n", dir) > 0;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(t, p) != 0) {
        remove(p);
        if (!ok || rename(t, p) != 0) {
            return false;
        }
    }
    snprintf(g_room, sizeof(g_room), "%s", dir);
    return true;
}
#else
const char *cfg_room_dir(void)
{
    return cfg_data_dir();
}
#endif

const char *cfg_data_dir(void)
{
    static char dir[1024];
    if (dir[0]) {
        return dir;
    }
    const char *exe = cfg_exe_dir();
    char probe[1100];
    snprintf(probe, sizeof(probe), "%sportable.txt", exe);
#if defined(XBASED_UWP)
    /* the Xbox: the app's own folder on the console (LocalState), the
     * USB drive left to the games */
    (void)probe;
    snprintf(dir, sizeof(dir), "%s", uwp_local_dir());
#elif defined(_WIN32)
    /* Portable: the exe's folder, if it can be written. Program Files, a
     * read-only copy or Windows' controlled folder access (Desktop,
     * Documents) let nothing be created there: the hdd, a game's cache and
     * saves failed, and games showed their disc error. Then the user's own
     * application data folder. */
    snprintf(probe, sizeof(probe), "%s.xbased-write-test", exe);
    SDL_IOStream *t = SDL_IOFromFile(probe, "wb");
    const bool writable = t && SDL_WriteIO(t, "x", 1) == 1;
    if (t) {
        SDL_CloseIO(t);
        SDL_RemovePath(probe);
    }
    if (writable) {
        snprintf(dir, sizeof(dir), "%s", exe);
    } else {
        char *p = SDL_GetPrefPath("", "xbased");
        snprintf(dir, sizeof(dir), "%s", p ? p : exe);
        SDL_free(p);
    }
#elif defined(__ANDROID__)
    /* the folder the app picked (android/: its xbasedDataDir):
     * /storage/emulated/0/xbased with the access to all files, the app's
     * own external folder without it; XBASED_DATA_DIR (tests) first */
    (void)probe;
    const char *d = getenv("XBASED_DATA_DIR");
    if (d && d[0]) {
        snprintf(dir, sizeof(dir), "%s", d);
    } else if (!nc_android_string("xbasedDataDir", dir, sizeof(dir))) {
        char *p = SDL_GetPrefPath("", "xbased");
        snprintf(dir, sizeof(dir), "%s", p ? p : exe);
        SDL_free(p);
    }
#else
    if (SDL_GetPathInfo(probe, NULL)) {
        snprintf(dir, sizeof(dir), "%s", exe);
    } else {
        char *p = SDL_GetPrefPath("", "xbased");
        snprintf(dir, sizeof(dir), "%s", p ? p : exe);
        SDL_free(p);
    }
#endif
    return dir;
}

static void settings_dir(char *out, size_t n)
{
    snprintf(out, n, "%ssettings", cfg_data_dir());
#ifdef XBASED_UWP
    cfg_make_dir(out);
#else
    SDL_CreateDirectory(out);
#endif
}

void cfg_game_path(const char *key, char *out, size_t n)
{
    char d[1100];
    settings_dir(d, sizeof(d));
    snprintf(out, n, "%s/%s.ini", d, key);
    if (!SDL_GetPathInfo(out, NULL)) {
        char old[1200];
        snprintf(old, sizeof(old), "%sgames/%s.ini", cfg_data_dir(), key);
        if (SDL_GetPathInfo(old, NULL)) {
            SDL_RenamePath(old, out);
        }
    }
}

int cfg_game_settings_move(void)
{
    char games[1100], d[1100];
    snprintf(games, sizeof(games), "%sgames", cfg_data_dir());
    int n = 0, moved = 0;
    char **names = SDL_GlobDirectory(games, "*.ini", SDL_GLOB_CASEINSENSITIVE, &n);
    if (!names || !n) {
        SDL_free(names);
        return 0;
    }
    settings_dir(d, sizeof(d));
    for (int i = 0; i < n; i++) {
        char from[1300], to[1300];
        if (strchr(names[i], '/') || strchr(names[i], '\\')) {
            continue;   /* (the games folder's own files only, not a game folder's) */
        }
        snprintf(from, sizeof(from), "%s/%s", games, names[i]);
        snprintf(to, sizeof(to), "%s/%s", d, names[i]);
        if (!SDL_GetPathInfo(to, NULL) && SDL_RenamePath(from, to)) {
            moved++;
        }
    }
    SDL_free(names);
    return moved;
}

/* one file's debug options on, appended to out as "<where>: debug.a=1, debug.b=2"
 * ("where": the file's name; files apart by a dot) */
static int debug_scan_file(Config *c, const char *path, const char *where, char *out, size_t n, size_t *len)
{
    int count = 0;
    cfg_load(c, path);
    for (int i = 0; i < c->n; i++) {
        if (!strncmp(c->key[i], "debug.", 6) && nc_debug_on(c->key[i] + 6, c->flag[i] ? "1" : c->val[i])) {
            if (*len < n) {
                const char *v = c->flag[i] ? "1" : c->val[i];
                *len += count ? (size_t)snprintf(out + *len, n - *len, ", %s=%s", c->key[i], v)
                              : (size_t)snprintf(out + *len, n - *len, "%s%s: %s=%s", *len ? " \u00b7 " : "", where,
                                                 c->key[i], v);
            }
            count++;
        }
    }
    return count;
}

int cfg_debug_scan(char *out, size_t n)
{
    size_t len = 0;
    int count = 0;
    out[0] = 0;
    Config *c = malloc(sizeof(*c));
    if (!c) {
        return 0;
    }
    count += debug_scan_file(c, cfg_global_path(), "xbased.ini", out, n, &len);
    char d[1100];
    settings_dir(d, sizeof(d));
    int nf = 0;
    char **names = SDL_GlobDirectory(d, "*.ini", SDL_GLOB_CASEINSENSITIVE, &nf);
    for (int i = 0; names && i < nf; i++) {
        if (strchr(names[i], '/') || strchr(names[i], '\\')) {
            continue;
        }
        /* (where the file is: its name is the game's key, "4d530064.1.ini") */
        char path[1300], where[200];
        snprintf(path, sizeof(path), "%s/%s", d, names[i]);
        snprintf(where, sizeof(where), "settings/%s", names[i]);
        count += debug_scan_file(c, path, where, out, n, &len);
    }
    SDL_free(names);
    free(c);
    return count;
}

bool cfg_run(const char *const *args)
{
#ifdef _WIN32
    /* SDL's processes open a console window for a console program (curl
     * and tar flashed one at each start), and its windowless "background"
     * ones give no exit code: CreateProcess with CREATE_NO_WINDOW. The
     * command line quoted as the C runtime reads it back. */
    char cmd[8192];
    size_t n = 0;
    for (int i = 0; args[i] && n < sizeof(cmd) - 4; i++) {
        if (i) {
            cmd[n++] = ' ';
        }
        cmd[n++] = '"';
        for (const char *a = args[i]; *a && n < sizeof(cmd) - 4; a++) {
            size_t bs = 0;
            while (a[bs] == '\\') {
                bs++;
            }
            if (a[bs] == '"' || a[bs] == 0) {
                /* backslashes before a quote, or the closing one, doubled */
                for (size_t k = 0; k < bs * 2 && n < sizeof(cmd) - 4; k++) {
                    cmd[n++] = '\\';
                }
                a += bs;
                if (!*a) {
                    break;
                }
                cmd[n++] = '\\';
                cmd[n++] = '"';
            } else {
                for (size_t k = 0; k < bs && n < sizeof(cmd) - 4; k++) {
                    cmd[n++] = '\\';
                }
                a += bs;
                cmd[n++] = *a;
            }
        }
        cmd[n++] = '"';
    }
    cmd[n] = 0;
    wchar_t wcmd[8192];
    if (!MultiByteToWideChar(CP_UTF8, 0, cmd, -1, wcmd, 8192)) {
        return false;
    }
    STARTUPINFOW si = {.cb = sizeof(si)};
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(NULL, wcmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        return false;
    }
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return code == 0;
#else
    SDL_Process *p = SDL_CreateProcess(args, false);
    if (!p) {
        return false;
    }
    int code = -1;
    SDL_WaitProcess(p, true, &code);
    SDL_DestroyProcess(p);
    return code == 0;
#endif
}

#ifdef XBASED_UWP
bool cfg_make_dir(const char *dir)
{
    /* the folders made this run: asked again, nothing is done (each make is
     * a slow call through the broker, and a screen of covers asked for one
     * at every picture) */
    static SDL_SpinLock lock;
    static char made[8][1100];
    static int next;
    SDL_LockSpinlock(&lock);
    for (int i = 0; i < 8; i++) {
        if (!strcmp(made[i], dir)) {
            SDL_UnlockSpinlock(&lock);
            return true;
        }
    }
    SDL_UnlockSpinlock(&lock);
    if (!SDL_CreateDirectory(dir)) {
        return false;
    }
    SDL_LockSpinlock(&lock);
    snprintf(made[next], sizeof(made[next]), "%s", dir);
    next = (next + 1) % 8;
    SDL_UnlockSpinlock(&lock);
    return true;
}

bool cfg_fetch(const char *url, const char *to, int max_s, const char *accept)
{
    return uwp_http_get(url, to, max_s, accept);
}
#endif
#ifdef __ANDROID__
bool cfg_fetch(const char *url, const char *to, int max_s, const char *accept)
{
    return nc_android_fetch(url, to, max_s, accept);
}
#endif
