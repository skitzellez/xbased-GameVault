/* One xbased a data folder (#590): the dashboard's and the game's lock
 * files (win_session.h). */
#ifndef _WIN32
#ifndef _GNU_SOURCE
#define _GNU_SOURCE     /* F_OFD_SETLK, F_OFD_GETLK */
#endif
#endif
#include "native/app/win_session.h"
#include "native/app/desk.h"
#include "native/app/ui/config.h"
#include "native/core/nc.h"
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef XBASED_UWP
bool xs_dash_claim(void) { return true; }
void xs_dash_drop(void) {}
bool xs_game_claim(void) { return true; }
void xs_game_drop(void) {}
bool xs_game_running(void) { return false; }
long xs_dash_pid(void) { return XS_UNKNOWN; }
void xs_raise_ask(long dash_pid) { (void)dash_pid; }
bool xs_raise_taken(void) { return false; }
void *xs_pass_on(void) { return NULL; }
void xs_pass_done(void) {}
#else

#define PID_AT 8    /* the dashboard's id in dash.lock: past byte 0, the one locked (Windows' locks keep others
                       from reading it) */

static void path_of(char *out, size_t n, const char *name)
{
    snprintf(out, n, "%s%s", cfg_data_dir(), name);
}

/* the dashboard's ask to come to the front: a file it looks for (dash_run, a few times a second) */
void xs_raise_ask(long dash_pid)
{
#ifdef _WIN32
    if (dash_pid > 0) {
        AllowSetForegroundWindow((DWORD)dash_pid);    /* this process may have the foreground to give */
    }
#else
    (void)dash_pid;
#endif
    char p[1200];
    path_of(p, sizeof(p), "dash.raise");
    FILE *f = fopen(p, "wb");
    if (f) {
        fputc('1', f);
        fclose(f);
    }
}

bool xs_raise_taken(void)
{
    char p[1200];
    path_of(p, sizeof(p), "dash.raise");
    return remove(p) == 0;
}

static bool raise_asked(void)
{
    char p[1200];
    path_of(p, sizeof(p), "dash.raise");
    FILE *f = fopen(p, "rb");
    if (f) {
        fclose(f);
    }
    return f != NULL;
}

/* After an ask: the dashboard there takes it within a quarter of a second
 * and stays. One on its way out leaves it (dash_run), and lets go of its lock
 * as it quits or as its process ends (a crash's too, which can take a while
 * after its window has gone): the lock tried again while the ask waits, for
 * 1.5 s at most. */
static bool keep_asking(uint64_t since)
{
    if (!raise_asked() || SDL_GetTicks() - since >= 1500) {
        return false;
    }
    SDL_Delay(50);
    return true;
}

#ifdef _WIN32
/* ------------------------------------------------------------ Windows:
 * a file open for writing with others kept from writing it (its sharing
 * mode) is held until its last handle closes: the lock. Another opening for
 * writing fails with a sharing violation while it's held. Asking whether it's
 * held opens it that way for a moment, and a claim then fails for that
 * moment: a claim tries again for a while before taking that as an answer. */

static HANDLE g_dash = INVALID_HANDLE_VALUE, g_game = INVALID_HANDLE_VALUE;

static HANDLE open_w(const char *name, DWORD access, DWORD share, DWORD disp)
{
    char p[1200];
    path_of(p, sizeof(p), name);
    wchar_t w[1200];
    if (!MultiByteToWideChar(CP_UTF8, 0, p, -1, w, 1200)) {
        return INVALID_HANDLE_VALUE;
    }
    return CreateFileW(w, access, share, NULL, disp, FILE_ATTRIBUTE_NORMAL, NULL);
}

/* the lock taken: the handle; NULL, held by another; INVALID_HANDLE_VALUE, no answer (no lock: as before) */
static HANDLE claim(const char *name)
{
    for (int i = 0; i < 40; i++) {
        HANDLE h = open_w(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, OPEN_ALWAYS);
        if (h != INVALID_HANDLE_VALUE) {
            return h;
        }
        if (GetLastError() != ERROR_SHARING_VIOLATION) {
            return INVALID_HANDLE_VALUE;
        }
        Sleep(5);
    }
    return NULL;
}

/* held by a process (this one's own handle aside): 1; not: 0; no answer: -1 */
static int held(const char *name, HANDLE own)
{
    if (own != INVALID_HANDLE_VALUE) {
        return 1;
    }
    HANDLE h = open_w(name, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return 0;
    }
    const DWORD e = GetLastError();
    return e == ERROR_SHARING_VIOLATION ? 1 : e == ERROR_FILE_NOT_FOUND ? 0 : -1;
}

bool xs_dash_claim(void)
{
    HANDLE h = claim("dash.lock");
    const bool asked = h == NULL;
    if (asked) {
        xs_raise_ask(xs_dash_pid());
        const uint64_t t0 = SDL_GetTicks();
        while (h == NULL && keep_asking(t0)) {
            h = claim("dash.lock");
        }
        if (h == NULL) {
            nc_log("xbased-app", "another dashboard runs: asked to come to the front, this one goes");
            return false;
        }
    }
    if (h != INVALID_HANDLE_VALUE) {
        if (asked) {
            nc_log("xbased-app", "the dashboard there was going: this one's the dashboard");
        }
        char v[32];
        const int n = snprintf(v, sizeof(v), "%-*s%lu\n", PID_AT, "x", (unsigned long)GetCurrentProcessId());
        DWORD w = 0;
        SetEndOfFile(h);
        WriteFile(h, v, (DWORD)n, &w, NULL);
        SetEndOfFile(h);
        g_dash = h;
        xs_raise_taken();   /* (an ask left by a session before) */
    }
    return true;
}

void xs_dash_drop(void)
{
    if (g_dash != INVALID_HANDLE_VALUE) {
        CloseHandle(g_dash);
        g_dash = INVALID_HANDLE_VALUE;
    }
}

long xs_dash_pid(void)
{
    const int k = held("dash.lock", g_dash);
    if (k <= 0) {
        return k < 0 ? XS_UNKNOWN : 0;
    }
    if (g_dash != INVALID_HANDLE_VALUE) {
        return (long)GetCurrentProcessId();
    }
    HANDLE h = open_w("dash.lock", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING);
    if (h == INVALID_HANDLE_VALUE) {
        return -1;
    }
    char v[32] = "";
    DWORD r = 0;
    OVERLAPPED o;
    memset(&o, 0, sizeof(o));
    o.Offset = PID_AT;
    ReadFile(h, v, sizeof(v) - 1, &r, &o);
    CloseHandle(h);
    v[r < sizeof(v) ? r : sizeof(v) - 1] = 0;
    const long pid = strtol(v, NULL, 10);
    return pid > 0 ? pid : -1;
}

static bool same_file(HANDLE a, HANDLE b)
{
    BY_HANDLE_FILE_INFORMATION x, y;
    return GetFileInformationByHandle(a, &x) && GetFileInformationByHandle(b, &y) &&
           x.dwVolumeSerialNumber == y.dwVolumeSerialNumber && x.nFileIndexHigh == y.nFileIndexHigh &&
           x.nFileIndexLow == y.nFileIndexLow;
}

bool xs_game_claim(void)
{
    /* a run started again: the one before's handle, inherited (xs_pass_on) */
    const char *v = getenv("XBASED_GAME_LOCK");
    if (v && v[0]) {
        HANDLE h = (HANDLE)(uintptr_t)strtoull(v, NULL, 16);
        SetEnvironmentVariableA("XBASED_GAME_LOCK", NULL);
        _putenv("XBASED_GAME_LOCK=");
        HANDLE f = open_w("game.lock", FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          OPEN_EXISTING);
        const bool ours = f != INVALID_HANDLE_VALUE && GetFileType(h) == FILE_TYPE_DISK && same_file(h, f);
        if (f != INVALID_HANDLE_VALUE) {
            CloseHandle(f);
        }
        if (ours) {
            SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);
            g_game = h;
            return true;
        }
    }
    HANDLE h = claim("game.lock");
    if (h == NULL) {
        return false;
    }
    if (h != INVALID_HANDLE_VALUE) {
        g_game = h;
    }
    return true;
}

void xs_game_drop(void) {}

bool xs_game_running(void)
{
    return held("game.lock", g_game) == 1;
}

void *xs_pass_on(void)
{
    if (g_game == INVALID_HANDLE_VALUE || !SetHandleInformation(g_game, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
        return NULL;
    }
    char v[32];
    snprintf(v, sizeof(v), "%llx", (unsigned long long)(uintptr_t)g_game);
    SetEnvironmentVariableA("XBASED_GAME_LOCK", v);
    return g_game;
}

void xs_pass_done(void)
{
    SetEnvironmentVariableA("XBASED_GAME_LOCK", NULL);
    if (g_game != INVALID_HANDLE_VALUE) {
        SetHandleInformation(g_game, HANDLE_FLAG_INHERIT, 0);
    }
}

#else
/* ------------------------------------------------------------ Linux: open
 * file description locks (fcntl F_OFD_*), the whole file's: a process's
 * forks and the program it execs with the descriptor still open share its
 * lock, which goes as the last descriptor of it closes. Asked about with
 * F_OFD_GETLK, which takes nothing. */
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_dash = -1, g_game = -1;

static int lk(int fd, int cmd, short type)
{
    struct flock l;
    memset(&l, 0, sizeof(l));
    l.l_type = type;
    l.l_whence = SEEK_SET;
    if (fcntl(fd, cmd, &l) < 0) {
        return -1;
    }
    return cmd == F_OFD_GETLK ? l.l_type != F_UNLCK : 0;
}

/* the lock taken: its descriptor; -2, held by another; -1, no answer (no locks here: as before) */
static int claim(const char *name)
{
    char p[1200];
    path_of(p, sizeof(p), name);
    const int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        return -1;
    }
    if (lk(fd, F_OFD_SETLK, F_WRLCK) == 0) {
        return fd;
    }
    const int e = errno;
    close(fd);
    return e == EAGAIN || e == EACCES ? -2 : -1;
}

/* held by a process (this one's own aside): 1; not: 0; no answer: -1 */
static int held(const char *name, int own)
{
    if (own >= 0) {
        return 1;
    }
    char p[1200];
    path_of(p, sizeof(p), name);
    const int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT ? 0 : -1;
    }
    const int r = lk(fd, F_OFD_GETLK, F_WRLCK);
    close(fd);
    return r;
}

bool xs_dash_claim(void)
{
    int fd = claim("dash.lock");
    const bool asked = fd == -2;
    if (asked) {
        xs_raise_ask(xs_dash_pid());
        const uint64_t t0 = SDL_GetTicks();
        while (fd == -2 && keep_asking(t0)) {
            fd = claim("dash.lock");
        }
        if (fd == -2) {
            nc_log("xbased-app", "another dashboard runs: asked to come to the front, this one goes");
            return false;
        }
    }
    if (fd >= 0) {
        if (asked) {
            nc_log("xbased-app", "the dashboard there was going: this one's the dashboard");
        }
        char v[32];
        const int n = snprintf(v, sizeof(v), "%-*s%ld\n", PID_AT, "x", (long)getpid());
        if (ftruncate(fd, 0) < 0 || pwrite(fd, v, (size_t)n, 0) != n) {
        }
        g_dash = fd;
        xs_raise_taken();   /* (an ask left by a session before) */
    }
    return true;
}

void xs_dash_drop(void)
{
    if (g_dash >= 0) {
        close(g_dash);
        g_dash = -1;
    }
}

long xs_dash_pid(void)
{
    const int k = held("dash.lock", g_dash);
    if (k <= 0) {
        return k < 0 ? XS_UNKNOWN : 0;
    }
    if (g_dash >= 0) {
        return (long)getpid();
    }
    char p[1200];
    path_of(p, sizeof(p), "dash.lock");
    const int fd = open(p, O_RDONLY | O_CLOEXEC);
    char v[32] = "";
    const ssize_t r = fd >= 0 ? pread(fd, v, sizeof(v) - 1, PID_AT) : -1;
    if (fd >= 0) {
        close(fd);
    }
    v[r > 0 ? r : 0] = 0;
    const long pid = strtol(v, NULL, 10);
    return pid > 0 ? pid : -1;
}

static bool same_file(int fd, const char *name)
{
    char p[1200];
    path_of(p, sizeof(p), name);
    struct stat a, b;
    return fstat(fd, &a) == 0 && stat(p, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

bool xs_game_claim(void)
{
    /* a run started again: the one before's descriptor, open through its
     * exec (xs_pass_on), the lock with it */
    const char *v = getenv("XBASED_GAME_LOCK");
    if (v && v[0]) {
        const int fd = atoi(v);
        unsetenv("XBASED_GAME_LOCK");
        if (fd > 2 && same_file(fd, "game.lock") && lk(fd, F_OFD_SETLK, F_WRLCK) == 0) {
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            g_game = fd;
            return true;
        }
    }
    const int fd = claim("game.lock");
    if (fd == -2) {
        return false;
    }
    if (fd >= 0) {
        g_game = fd;
    }
    return true;
}

void xs_game_drop(void)
{
    if (g_game >= 0) {
        close(g_game);      /* the run, forked, has it still */
        g_game = -1;
    }
}

bool xs_game_running(void)
{
    return held("game.lock", g_game) == 1;
}

void xs_pass_on(void)
{
    if (g_game >= 0) {
        char v[16];
        snprintf(v, sizeof(v), "%d", g_game);
        fcntl(g_game, F_SETFD, 0);
        setenv("XBASED_GAME_LOCK", v, 1);
    }
}

/* Wayland: this process's windows taken down, and the compositor having read
 * that, before its connection drops (an exit or an exec). GNOME's mutter 46
 * (Ubuntu 24.04) crashed, and the whole session with it, when a client went
 * with a window still exported (xdg-foreign, which SDL does for every window)
 * and the requests taking it down unread. The wait has a limit: a compositor
 * that doesn't answer doesn't hold the exit. */
typedef int (*wl_roundtrip_fn)(void *display);
static struct {
    wl_roundtrip_fn roundtrip;
    void *display;
    SDL_AtomicInt done;
} g_wl;

static int wl_settle_thread(void *arg)
{
    (void)arg;
    g_wl.roundtrip(g_wl.display);
    SDL_SetAtomicInt(&g_wl.done, 1);
    return 0;
}

void xs_wl_settle(void)
{
    const char *drv = SDL_WasInit(SDL_INIT_VIDEO) ? SDL_GetCurrentVideoDriver() : NULL;
    if (!drv || strcmp(drv, "wayland") != 0) {
        return;
    }
    if (SDL_IsMainThread()) {
        int n = 0;
        SDL_Window **ws = SDL_GetWindows(&n);
        for (int i = 0; ws && i < n; i++) {
            SDL_HideWindow(ws[i]);  /* (its export taken down first, then the window) */
        }
        SDL_free(ws);
    }
    g_wl.display = SDL_GetPointerProperty(SDL_GetGlobalProperties(), SDL_PROP_GLOBAL_VIDEO_WAYLAND_WL_DISPLAY_POINTER,
                                          NULL);
    SDL_SharedObject *lib = g_wl.display ? SDL_LoadObject("libwayland-client.so.0") : NULL;
    g_wl.roundtrip = lib ? (wl_roundtrip_fn)SDL_LoadFunction(lib, "wl_display_roundtrip") : NULL;
    if (!g_wl.roundtrip) {
        return;
    }
    SDL_SetAtomicInt(&g_wl.done, 0);
    SDL_Thread *t = SDL_CreateThread(wl_settle_thread, "wl-settle", NULL);
    if (!t) {
        return;
    }
    for (int i = 0; i < 100 && !SDL_GetAtomicInt(&g_wl.done); i++) {
        SDL_Delay(10);
    }
    if (!SDL_GetAtomicInt(&g_wl.done)) {
        nc_log("xbased-app", "the compositor didn't answer in 1 s: going anyway");
    }
    SDL_DetachThread(t);
}
#endif
#endif /* XBASED_UWP */
