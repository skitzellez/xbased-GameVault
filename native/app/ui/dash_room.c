/*
 * xbased front end — where the games keep what they write, on the Xbox:
 * the console's hard disk (saves, the game cache) and the save states, in
 * the app's own storage (30 GB for every app of the console together) or in
 * a folder of a USB drive (config.c, cfg_room_dir). The settings, the covers
 * and the shader caches (small, read while a game draws) stay on the console.
 *
 * Moving: all of it copied to "<folder>/moving" first and looked at (every
 * file there, at its size), then given its name, then chosen; only after that
 * the old copy goes. The game cache isn't copied: the games make it again.
 * A place that has a hard disk already is taken as it is, nothing copied and
 * nothing deleted.
 */
#include "native/app/ui/dash.h"
#include "native/app/ui/dash_int.h"

#ifdef XBASED_UWP
#include "native/core/nc.h"

#include <windows.h>

#include <stdio.h>
#include <string.h>

enum { RM_IDLE, RM_BUSY, RM_DONE, RM_FAILED };
static struct {
    SDL_Thread *th;
    SDL_AtomicInt state;
    char from[1100], to[1100];      /* with a separator at the end */
    int files;
    int64_t bytes;
} M;
static char g_picked[1100];         /* the folder chosen in the browser */
static SDL_AtomicInt g_pick;        /* 1: it answered */
static char g_dest[1100], g_question[700];

static bool is_dir(const char *p)
{
    SDL_PathInfo pi;
    return SDL_GetPathInfo(p, &pi) && pi.type == SDL_PATHTYPE_DIRECTORY;
}

/* X:, Y: and Z: (as cfg_clear_game_cache empties them) */
static bool is_cache(const char *name)
{
    static const char *const k[] = {"Partition3",         "Partition4",         "Partition5",
                                    "raw-partition3.bin", "raw-partition4.bin", "raw-partition5.bin"};
    for (size_t i = 0; i < SDL_arraysize(k); i++) {
        if (!SDL_strcasecmp(name, k[i])) {
            return true;
        }
    }
    return false;
}

typedef struct {
    char **names;
    int n, cap;
    bool ok;
} Names;

static SDL_EnumerationResult SDLCALL name_cb(void *ud, const char *dir, const char *name)
{
    (void)dir;
    Names *l = ud;
    if (l->n == l->cap) {
        const int cap = l->cap ? l->cap * 2 : 64;
        char **p = SDL_realloc(l->names, (size_t)cap * sizeof(*p));
        if (!p) {
            l->ok = false;
            return SDL_ENUM_FAILURE;
        }
        l->names = p;
        l->cap = cap;
    }
    if (!(l->names[l->n] = SDL_strdup(name))) {
        l->ok = false;
        return SDL_ENUM_FAILURE;
    }
    l->n++;
    return SDL_ENUM_CONTINUE;
}

static void names_free(Names *l)
{
    for (int i = 0; i < l->n; i++) {
        SDL_free(l->names[i]);
    }
    SDL_free(l->names);
}

/* a folder's names; false when it can't be listed (never taken for an empty one) */
static bool names_of(const char *dir, Names *l)
{
    memset(l, 0, sizeof(*l));
    l->ok = true;
    if (!SDL_EnumerateDirectory(dir, name_cb, l) || !l->ok) {
        names_free(l);
        memset(l, 0, sizeof(*l));
        return false;
    }
    return true;
}

/* A file copied by its bytes, its time kept (the console refuses its own
 * CopyFile between the app's storage and a USB drive: error 5) */
static bool copy_file(const char *from, const char *to)
{
    static char buf[1 << 20];       /* (the move's one thread) */
    HANDLE a = CreateFileA(from, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (a == INVALID_HANDLE_VALUE) {
        return SDL_SetError("not opened (%lu)", GetLastError());
    }
    HANDLE b = CreateFileA(to, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (b == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        CloseHandle(a);
        return SDL_SetError("not made there (%lu)", e);
    }
    DWORD e = 0, n = 0, w = 0;
    for (;;) {
        if (!ReadFile(a, buf, sizeof(buf), &n, NULL)) {
            e = GetLastError();
            break;
        }
        if (!n) {
            break;
        }
        if (!WriteFile(b, buf, n, &w, NULL) || w != n) {
            e = GetLastError();
            e = e ? e : ERROR_DISK_FULL;
            break;
        }
    }
    FILETIME t;
    if (!e && GetFileTime(a, NULL, NULL, &t)) {
        SetFileTime(b, NULL, NULL, &t);
    }
    if (!e && !FlushFileBuffers(b)) {
        e = GetLastError();
    }
    CloseHandle(a);
    CloseHandle(b);
    return e ? SDL_SetError("stopped (%lu)", e) : true;
}

/* check: the copy only looked at */
static bool copy_tree(const char *from, const char *to, bool hdd, bool check)
{
    Names l;
    if (!names_of(from, &l)) {
        nc_log("xbased-app", "save folder: %s can't be listed: %s", from, SDL_GetError());
        return false;
    }
    bool ok = check ? is_dir(to) : SDL_CreateDirectory(to);
    for (int i = 0; ok && i < l.n; i++) {
        if (hdd && is_cache(l.names[i])) {
            continue;
        }
        char a[1400], b[1400];
        SDL_PathInfo pa, pb;
        const int na = snprintf(a, sizeof(a), "%s/%s", from, l.names[i]);
        const int nb = snprintf(b, sizeof(b), "%s/%s", to, l.names[i]);
        ok = na < (int)sizeof(a) && nb < (int)sizeof(b) && SDL_GetPathInfo(a, &pa);
        if (ok && pa.type == SDL_PATHTYPE_DIRECTORY) {
            ok = copy_tree(a, b, false, check);
            continue;
        }
        if (ok && check) {
            ok = SDL_GetPathInfo(b, &pb) && pb.type == SDL_PATHTYPE_FILE && pb.size == pa.size;
        } else if (ok) {
            ok = copy_file(a, b);
            M.files++;
            M.bytes += (int64_t)pa.size;
        }
        if (!ok) {
            nc_log("xbased-app", "save folder: %s not %s: %s", a, check ? "the same there" : "copied", SDL_GetError());
        }
    }
    names_free(&l);
    return ok;
}

static bool remove_tree(const char *dir)
{
    Names l;
    if (!names_of(dir, &l)) {
        return false;
    }
    for (int i = 0; i < l.n; i++) {
        char p[1400];
        snprintf(p, sizeof(p), "%s/%s", dir, l.names[i]);
        if (is_dir(p)) {
            remove_tree(p);
        } else {
            SDL_RemovePath(p);
        }
    }
    names_free(&l);
    return SDL_RemovePath(dir);
}

static bool move_all(void)
{
    static const char *const k_what[2] = {"hdd", "states"};
    char tmp[1200], a[1300], b[1300];
    snprintf(tmp, sizeof(tmp), "%smoving", M.to);
    if (!SDL_CreateDirectory(M.to)) {
        nc_log("xbased-app", "save folder: %s can't be made: %s", M.to, SDL_GetError());
        return false;
    }
    if (is_dir(tmp)) {
        remove_tree(tmp);       /* (a move cut off before) */
    }
    if (!SDL_CreateDirectory(tmp)) {
        nc_log("xbased-app", "save folder: %s can't be written: %s", M.to, SDL_GetError());
        return false;
    }
    bool ok = true;
    for (int i = 0; ok && i < 2; i++) {
        snprintf(a, sizeof(a), "%s%s", M.from, k_what[i]);
        snprintf(b, sizeof(b), "%s/%s", tmp, k_what[i]);
        ok = is_dir(a) ? copy_tree(a, b, i == 0, false) && copy_tree(a, b, i == 0, true) : SDL_CreateDirectory(b);
    }
    /* the states first: a hard disk there says the place is whole */
    for (int i = 1; ok && i >= 0; i--) {
        snprintf(a, sizeof(a), "%s/%s", tmp, k_what[i]);
        snprintf(b, sizeof(b), "%s%s", M.to, k_what[i]);
        if (i == 1 && is_dir(b)) {
            snprintf(b, sizeof(b), "%sstates.%lld", M.to, (long long)SDL_GetTicks());
            char old[1300];
            snprintf(old, sizeof(old), "%sstates", M.to);
            ok = SDL_RenamePath(old, b);    /* (states without a hard disk: kept aside) */
            snprintf(b, sizeof(b), "%s", old);
        }
        ok = ok && SDL_RenamePath(a, b);
        if (!ok) {
            nc_log("xbased-app", "save folder: %s can't get its name: %s", a, SDL_GetError());
        }
    }
    remove_tree(tmp);
    if (!ok || !cfg_room_set(M.to)) {
        return false;
    }
    for (int i = 0; i < 2; i++) {
        snprintf(a, sizeof(a), "%s%s", M.from, k_what[i]);
        if (is_dir(a) && !remove_tree(a)) {
            nc_log("xbased-app", "save folder: the old %s not all gone", a);
        }
    }
    return true;
}

static int SDLCALL move_thread(void *arg)
{
    (void)arg;
    const Uint64 t = SDL_GetTicks();
    const bool ok = move_all();
    nc_log("xbased-app", "save folder: %s to %s %s: %d files, %lld MB, %llu ms", M.from, M.to, ok ? "moved" : "NOT moved",
           M.files, (long long)(M.bytes >> 20), (unsigned long long)(SDL_GetTicks() - t));
    SDL_SetAtomicInt(&M.state, ok ? RM_DONE : RM_FAILED);
    return 0;
}

static void move_go(Dash *d)
{
    (void)d;
    if (SDL_GetAtomicInt(&M.state) != RM_IDLE) {
        return;
    }
    snprintf(M.from, sizeof(M.from), "%s", cfg_room_dir());
    snprintf(M.to, sizeof(M.to), "%s", g_dest);
    M.files = 0;
    M.bytes = 0;
    SDL_SetAtomicInt(&M.state, RM_BUSY);
    M.th = SDL_CreateThread(move_thread, "dash.room", NULL);
    if (!M.th) {
        SDL_SetAtomicInt(&M.state, RM_FAILED);
    }
}

static void use_go(Dash *d)
{
    (void)d;
    const bool ok = cfg_room_set(g_dest);
    nc_log("xbased-app", "save folder: %s, as it is there%s", g_dest, ok ? "" : ": NOT kept");
    dash_toast(T(ok ? S_ROOM_DONE : S_ROOM_FAILED));
    dash_saves_changed();
}

static void ask_for(const char *dest)
{
    snprintf(g_dest, sizeof(g_dest), "%s", dest);
    if (!strcmp(g_dest, cfg_room_dir())) {
        return;
    }
    char hdd[1200];
    snprintf(hdd, sizeof(hdd), "%shdd", g_dest);
    if (is_dir(hdd)) {
        snprintf(g_question, sizeof(g_question), "%s", T(S_ROOM_USE_ASK));
        dash_ask(g_question, use_go);
    } else if (!cfg_room_there()) {
        dash_toast(T(S_ROOM_MISSING));      /* nothing to move without the drive */
    } else {
        snprintf(g_question, sizeof(g_question), "%s", T(S_ROOM_MOVE_ASK));
        dash_ask(g_question, move_go);
    }
}

static void SDLCALL picked(void *ud, const char *const *files, int filter)
{
    (void)ud;
    (void)filter;
    snprintf(g_picked, sizeof(g_picked), "%s", files && files[0] ? files[0] : "");
    SDL_SetAtomicInt(&g_pick, 1);
}

void dash_room_poll(void)
{
    if (SDL_GetAtomicInt(&g_pick)) {
        SDL_SetAtomicInt(&g_pick, 0);
        size_t n = strlen(g_picked);
        while (n && (g_picked[n - 1] == '/' || g_picked[n - 1] == '\\')) {
            g_picked[--n] = 0;
        }
        if (n) {
            /* a folder of its own there, unless it is that one */
            const char *last = g_picked + n;
            while (last > g_picked && last[-1] != '/' && last[-1] != '\\') {
                last--;
            }
            char dest[1100];
            snprintf(dest, sizeof(dest), SDL_strcasecmp(last, "xbased") ? "%.1000s\\xbased\\" : "%.1000s\\", g_picked);
            ask_for(dest);
        }
    }
    const int s = SDL_GetAtomicInt(&M.state);
    if (s == RM_BUSY) {
        dash_toast(T(S_ROOM_MOVING));
    } else if (s != RM_IDLE) {
        dash_room_wait();
        dash_toast(T(s == RM_DONE ? S_ROOM_DONE : S_ROOM_FAILED));
        dash_saves_changed();
    }
}

static bool g_missing;

void dash_room_missing(void)
{
    g_missing = true;
}

static void missing_ok(Dash *d, int choice)
{
    (void)d;
    (void)choice;
}

void dash_room_note(void)
{
    if (g_missing) {
        g_missing = false;
        const char *ok[1] = {T(S_ACCEPT)};
        dash_choose(T(S_ROOM_MISSING), ok, 1, missing_ok);
    }
}

void dash_room_wait(void)
{
    if (M.th) {
        SDL_WaitThread(M.th, NULL);
        M.th = NULL;
    }
    SDL_SetAtomicInt(&M.state, RM_IDLE);
}

bool dash_room_row(List *l)
{
    const bool away = strcmp(cfg_room_dir(), cfg_data_dir()) != 0;
    if (list_row(l, T(S_ROOM), away ? cfg_room_dir() : T(S_ROOM_CONSOLE), NULL) &&
        SDL_GetAtomicInt(&M.state) == RM_IDLE) {
        dash_browse_folder(T(S_ROOM_PICK), picked, NULL);
    }
    if (!list_selected(l)) {
        return false;
    }
    dash_help(T(S_ROOM_HELP), HELP_NOW);
    if (away && D.in.x && SDL_GetAtomicInt(&M.state) == RM_IDLE) {
        ask_for(cfg_data_dir());
    }
    return away;
}
#endif
