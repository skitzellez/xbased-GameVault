/* One xbased a data folder (#590): its lock file and the asks to come to
 * the front (win_session.h). */
#ifndef _WIN32
#ifndef _GNU_SOURCE
#define _GNU_SOURCE     /* F_OFD_SETLK */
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

#if defined(XBASED_UWP) || defined(__ANDROID__)
/* the system's one app (uwp.h's XBASED_SOLE_APP): nothing to claim */
bool xs_claim(const char *disc, const char *const *opts, int nopts)
{
    (void)disc;
    (void)opts;
    (void)nopts;
    return true;
}

bool xs_raise_taken(char *disc, size_t dn, char *opts, size_t on)
{
    (void)disc;
    (void)dn;
    (void)opts;
    (void)on;
    return false;
}

bool xs_raise_asked(void)
{
    return false;
}
#ifndef _WIN32
void xs_wl_settle(void) {}
#endif
#else

#define PID_AT 8    /* the holder's process id in dash.lock: past byte 0, the one locked (Windows' locks keep
                       others from reading it) */

static void path_of(char *out, size_t n, const char *name)
{
    snprintf(out, n, "%s%s", cfg_data_dir(), name);
}

/* The ask: dash.raise, its first line the game's disc ("" none), one
 * option a line after; written whole under another name first, so the one
 * there never reads half of it */
static void raise_ask(long pid, const char *disc, const char *const *opts, int nopts)
{
#ifdef _WIN32
    if (pid > 0) {
        AllowSetForegroundWindow((DWORD)pid);    /* this process may have the foreground to give */
    }
#else
    (void)pid;
#endif
    char p[1200], t[1210];
    path_of(p, sizeof(p), "dash.raise");
    snprintf(t, sizeof(t), "%s.new", p);
    FILE *f = fopen(t, "wb");
    if (!f) {
        return;
    }
    fprintf(f, "%s\n", disc && strcmp(disc, "none") ? disc : "");
    for (int i = 0; i < nopts; i++) {
        if (opts[i] && opts[i][0] && !strchr(opts[i], '\n')) {
            fprintf(f, "%s\n", opts[i]);
        }
    }
    fclose(f);
#ifdef _WIN32
    MoveFileExA(t, p, MOVEFILE_REPLACE_EXISTING);
#else
    rename(t, p);
#endif
}

bool xs_raise_taken(char *disc, size_t dn, char *opts, size_t on)
{
    char p[1200];
    path_of(p, sizeof(p), "dash.raise");
    FILE *f = fopen(p, "rb");
    if (!f) {
        return false;
    }
    char line[1400];
    size_t used = 0;
    disc[0] = opts[0] = 0;
    for (int i = 0; fgets(line, sizeof(line), f); i++) {
        line[strcspn(line, "\r\n")] = 0;
        if (i == 0) {
            snprintf(disc, dn, "%s", line);
        } else if (line[0] && used + strlen(line) + 2 < on) {
            used += (size_t)snprintf(opts + used, on - used, "%s%s", used ? "\n" : "", line);
        }
    }
    fclose(f);
    return remove(p) == 0;
}

bool xs_raise_asked(void)
{
    char p[1200];
    path_of(p, sizeof(p), "dash.raise");
    FILE *f = fopen(p, "rb");
    if (f) {
        fclose(f);
    }
    return f != NULL;
}

/* After an ask: the one there takes it within a quarter of a second. One on
 * its way out leaves it, and lets go of its lock as it quits or as its
 * process ends (a crash's too, which can take a while after its window has
 * gone): the lock tried again while the ask waits, for 1.5 s at most. */
static bool keep_asking(uint64_t since)
{
    if (!xs_raise_asked() || SDL_GetTicks() - since >= 1500) {
        return false;
    }
    SDL_Delay(50);
    return true;
}

#ifdef _WIN32
/* ------------------------------------------------------------ Windows:
 * a file open for writing with others kept from writing it (its sharing
 * mode) is held until its last handle closes: the lock. Another opening for
 * writing fails with a sharing violation while it's held. */

typedef HANDLE Lock;
#define LOCK_NONE INVALID_HANDLE_VALUE  /* no answer: no lock here, as before */
#define LOCK_HELD NULL                  /* held by another */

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

static Lock claim(void)
{
    for (int i = 0; i < 40; i++) {
        HANDLE h = open_w("dash.lock", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, OPEN_ALWAYS);
        if (h != INVALID_HANDLE_VALUE) {
            return h;
        }
        if (GetLastError() != ERROR_SHARING_VIOLATION) {
            return LOCK_NONE;
        }
        Sleep(5);
    }
    return LOCK_HELD;
}

static void claimed(Lock h)
{
    char v[32];
    const int n = snprintf(v, sizeof(v), "%-*s%lu\n", PID_AT, "x", (unsigned long)GetCurrentProcessId());
    DWORD w = 0;
    SetEndOfFile(h);
    WriteFile(h, v, (DWORD)n, &w, NULL);
    SetEndOfFile(h);
    /* (held for the process's life) */
}

static long holder_pid(void)
{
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

/* A process that has ended and isn't gone: a thread of it held in the
 * system, by a graphics driver as a rule, and its files open with it for as
 * long, the lock too. Nothing of it runs any more. */
static bool holder_ended(long pid)
{
    HANDLE h = pid > 0 ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid) : NULL;
    DWORD code = STILL_ACTIVE;
    const bool ended = h && GetExitCodeProcess(h, &code) && code != STILL_ACTIVE;
    if (h) {
        CloseHandle(h);
    }
    return ended;
}

#else
/* ------------------------------------------------------------ Linux: an
 * open file description lock (fcntl F_OFD_SETLK) on the whole file, which
 * goes as the descriptor closes (the process's end). */
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

typedef int Lock;
#define LOCK_NONE (-1)
#define LOCK_HELD (-2)

static Lock claim(void)
{
    char p[1200];
    path_of(p, sizeof(p), "dash.lock");
    const int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        return LOCK_NONE;
    }
    struct flock l;
    memset(&l, 0, sizeof(l));
    l.l_type = F_WRLCK;
    l.l_whence = SEEK_SET;
    if (fcntl(fd, F_OFD_SETLK, &l) == 0) {
        return fd;
    }
    const int e = errno;
    close(fd);
    return e == EAGAIN || e == EACCES ? LOCK_HELD : LOCK_NONE;
}

static void claimed(Lock fd)
{
    char v[32];
    const int n = snprintf(v, sizeof(v), "%-*s%ld\n", PID_AT, "x", (long)getpid());
    if (ftruncate(fd, 0) < 0 || pwrite(fd, v, (size_t)n, 0) != n) {
    }
}

static long holder_pid(void)
{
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

/* (a process's files are closed before it can stay behind) */
static bool holder_ended(long pid)
{
    (void)pid;
    return false;
}
#endif

bool xs_claim(const char *disc, const char *const *opts, int nopts)
{
    Lock h = claim();
    const bool asked = h == LOCK_HELD;
    char d[8], o[8];
    if (asked) {
        const long pid = holder_pid();
        raise_ask(pid, disc, opts, nopts);
        const uint64_t t0 = SDL_GetTicks();
        while (h == LOCK_HELD && keep_asking(t0)) {
            h = claim();
        }
        if (h == LOCK_HELD && holder_ended(pid)) {
            nc_log("xbased-app", "the xbased there has ended, the system still holds its process: on without its lock");
            xs_raise_taken(d, sizeof(d), o, sizeof(o));
            return true;
        }
        if (h == LOCK_HELD) {
            nc_log("xbased-app", "another xbased of this data folder runs: asked to come to the front%s, this one goes",
                   disc && disc[0] && strcmp(disc, "none") ? " with its game" : "");
            return false;
        }
    }
    if (h != LOCK_NONE) {
        if (asked) {
            nc_log("xbased-app", "the xbased there was going: this one has the data folder");
        }
        claimed(h);
        xs_raise_taken(d, sizeof(d), o, sizeof(o));     /* (an ask left by a session before) */
    }
    return true;
}

#ifndef _WIN32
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
#endif /* XBASED_UWP, __ANDROID__ */
