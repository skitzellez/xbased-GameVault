/*
 * xbased — the Xbox build's files (XBASED_UWP).
 *
 * An app's container lets the plain file functions reach its own folders
 * alone: the USB drive (E:\), where the games are, needs
 * the FromApp ones (CreateFileFromAppW and the rest, the broadFileSystemAccess
 * capability), which behave as the plain ones do where those can reach and go
 * through the broker otherwise. Every function of the program's that takes a
 * path is defined here over them, with its import's pointer (__imp_X), so the
 * import library's entry is never linked: Windows' (CreateFileW, FindFirstFileW,
 * ...), the C library's (fopen, _open, _stat64, _findfirst, _mkdir, ...) and
 * SDL's (SDL_IOFromFile, SDL_GetPathInfo, SDL_GlobDirectory, ...: SDL3-uwp's
 * DLL uses the plain ones). A narrow path (char) is UTF-8, whatever the
 * process's code page.
 */
#ifdef XBASED_UWP
#include <windows.h>

#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <SDL3/SDL.h>

#include "native/compat/uwp/uwp.h"

/* api-ms-win-core-file-fromapp-l1-1-0 (windowsapp) */
WINBASEAPI HANDLE WINAPI CreateFileFromAppW(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
WINBASEAPI HANDLE WINAPI FindFirstFileExFromAppW(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
WINBASEAPI BOOL WINAPI GetFileAttributesExFromAppW(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
WINBASEAPI BOOL WINAPI CreateDirectoryFromAppW(LPCWSTR, LPSECURITY_ATTRIBUTES);
WINBASEAPI BOOL WINAPI RemoveDirectoryFromAppW(LPCWSTR);
WINBASEAPI BOOL WINAPI DeleteFileFromAppW(LPCWSTR);
WINBASEAPI BOOL WINAPI CopyFileFromAppW(LPCWSTR, LPCWSTR, BOOL);
WINBASEAPI BOOL WINAPI MoveFileFromAppW(LPCWSTR, LPCWSTR);
WINBASEAPI BOOL WINAPI SetFileAttributesFromAppW(LPCWSTR, DWORD);
WINBASEAPI BOOL WINAPI ReplaceFileFromAppW(LPCWSTR, LPCWSTR, LPCWSTR, DWORD, LPVOID, LPVOID);

/* name defined over uwp_<name>: the import's pointer, and the symbol a call
 * without dllimport reaches (a jump through that pointer) */
#define UWP_OVERRIDE(name)                                                                                            \
    void *__imp_##name = (void *)uwp_##name;                                                                          \
    __asm__(".text\n.globl " #name "\n.p2align 4\n" #name ":\n\tjmp *__imp_" #name "(%rip)\n");

#define WPATH 32768     /* (a long path's limit) */

/* A listing through the broker: now and then it fails one it gives the
 * next time (the USB drive's root once, "can't open this folder" in the
 * games browser), so one on a drive of the broker's that fails for no plain
 * reason is asked again, twice, a moment apart (the drives the app may not
 * read at all fail every time: not those). Its error stays the last one's. */
static bool brokered(const wchar_t *w);
static HANDLE find_first(LPCWSTR name, FINDEX_INFO_LEVELS level, LPVOID data, FINDEX_SEARCH_OPS op, LPVOID filter,
                         DWORD flags)
{
    HANDLE h = FindFirstFileExFromAppW(name, level, data, op, filter, flags);
    for (int i = 0; i < 2 && h == INVALID_HANDLE_VALUE; i++) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_NO_MORE_FILES ||
            e == ERROR_DIRECTORY || e == ERROR_INVALID_NAME || e == ERROR_NOT_READY || e == ERROR_BAD_NETPATH ||
            !brokered(name)) {
            SetLastError(e);
            break;
        }
        Sleep(50);
        h = FindFirstFileExFromAppW(name, level, data, op, filter, flags);
    }
    return h;
}

/* ------------------------------------------------------------ helpers */

/* UTF-8 to UTF-16, in a buffer of the caller's or one allocated (*heap,
 * freed by the caller) when too long; NULL when s is */
static wchar_t *wide(const char *s, wchar_t *buf, int n, wchar_t **heap)
{
    *heap = NULL;
    if (!s) {
        return NULL;
    }
    int need = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (need <= 0) {
        buf[0] = 0;
        return buf;
    }
    wchar_t *out = buf;
    if (need > n) {
        out = *heap = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
        if (!out) {
            buf[0] = 0;
            return buf;
        }
    }
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out, need);
    return out;
}

static void narrow(const wchar_t *s, char *out, int n)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, s, -1, out, n, NULL, NULL) && n) {
        out[0] = 0;
    }
}

/* the last error as errno */
static int err_errno(DWORD e)
{
    switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME:
    case ERROR_INVALID_DRIVE:
    case ERROR_BAD_NETPATH:
    case ERROR_NO_MORE_FILES:
        return ENOENT;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
    case ERROR_WRITE_PROTECT:
        return EACCES;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:
        return EEXIST;
    case ERROR_DIR_NOT_EMPTY:
        return ENOTEMPTY;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
        return ENOSPC;
    case ERROR_TOO_MANY_OPEN_FILES:
        return EMFILE;
    case ERROR_DIRECTORY:
        return ENOTDIR;
    default:
        return EIO;
    }
}

static void set_errno(void)
{
    errno = err_errno(GetLastError());
}

static int64_t ft_unix(FILETIME t)      /* seconds */
{
    const uint64_t v = ((uint64_t)t.dwHighDateTime << 32) | t.dwLowDateTime;
    return v ? (int64_t)(v / 10000000ull) - 11644473600ll : 0;
}

static SDL_Time ft_sdl(FILETIME t)      /* nanoseconds */
{
    const uint64_t v = ((uint64_t)t.dwHighDateTime << 32) | t.dwLowDateTime;
    return v ? (SDL_Time)(v - 116444736000000000ull) * 100 : 0;
}

/* ------------------------------------------------ the broker's drives */

/* A drive the app reaches only through the broker (the USB drive) answers
 * each look, open or listing in a fifth of a second; the menus look at
 * files each frame (a state's picture, the Xbox dashboard's file), a few
 * frames a second at that pace. A look there is answered from its folder
 * as listed (one listing tells what a look at each entry would), kept a
 * few seconds and listed again in the background after; whatever this
 * process changes on such a drive drops every listing. An open of a file a
 * listing doesn't have fails without asking the broker. */

#define SNAP_MAX 64
#define SNAP_FRESH_NS 5000000000ull     /* a listing's life, then listed again behind */
#define SNAP_CHANGED_NS 3000000000ull   /* a change this recent: a file may still be being written */

typedef struct {
    wchar_t *name;
    WIN32_FILE_ATTRIBUTE_DATA d;
} SnapEnt;

typedef struct {
    wchar_t dir[MAX_PATH];  /* "E:\games" ("E:\" the root's); "" an empty slot */
    bool missing;           /* no such folder */
    bool refreshing;
    SnapEnt *e;
    int n;
    Uint64 at, used;
} Snap;

static SRWLOCK g_snap_lock = SRWLOCK_INIT;
static Snap g_snap[SNAP_MAX];
static unsigned g_snap_gen;         /* the changes so far */
/* the last changes' folders: a listing begun before one in its folder isn't kept */
#define CHG_RING 32
static struct {
    unsigned gen;
    wchar_t dir[MAX_PATH], self[MAX_PATH];
    bool known;
    Uint64 at;                      /* its time */
} g_chg[CHG_RING];
static signed char g_brokered[26];  /* a drive: 1 the broker's, -1 the app's own, 0 not looked at */
static bool brokered(const wchar_t *w)
{
    if (!w || !w[0] || w[1] != L':' || (w[2] != L'\\' && w[2] != L'/')) {
        return false;
    }
    const wchar_t c = w[0] >= L'a' && w[0] <= L'z' ? (wchar_t)(w[0] - 32) : w[0];
    if (c < L'A' || c > L'Z') {
        return false;
    }
    signed char *b = &g_brokered[c - L'A'];
    if (!*b) {
        /* the plain look refused, the broker's answered */
        typedef BOOL(WINAPI * Gfa)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
        HMODULE k = GetModuleHandleW(L"kernelbase.dll");
        Gfa plain = k ? (Gfa)(void *)GetProcAddress(k, "GetFileAttributesExW") : NULL;
        const wchar_t root[4] = {c, L':', L'\\', 0};
        WIN32_FILE_ATTRIBUTE_DATA d;
        const BOOL own = plain && plain(root, GetFileExInfoStandard, &d);
        const BOOL via = !own && GetFileAttributesExFromAppW(root, GetFileExInfoStandard, &d);
        *b = !own && via ? 1 : -1;
    }
    return *b > 0;
}

/* w's folder and last name: separators made '\', none doubled or at the
 * end (the root's kept), "." and ".." resolved (the HLE's folders are named
 * "<hdd>/../hle": a path the listings didn't know, each change there dropped
 * every listing); false for a path not kept so (a root, a pattern, too long) */
static bool split_path(const wchar_t *w, wchar_t *dir, wchar_t *name)
{
    if (!w || !w[0] || w[1] != L':' || (w[2] != L'\\' && w[2] != L'/')) {
        return false;
    }
    wchar_t p[MAX_PATH] = {w[0], L':', L'\\'};
    size_t n = 3;
    for (const wchar_t *s = w + 3; *s;) {
        size_t len = 0;
        while (s[len] && s[len] != L'\\' && s[len] != L'/') {
            if (s[len] == L'*' || s[len] == L'?') {
                return false;
            }
            len++;
        }
        if (len == 2 && s[0] == L'.' && s[1] == L'.') {
            while (n > 3 && p[n - 1] != L'\\') {   /* the last name off, and its separator */
                n--;
            }
            if (n > 3) {
                n--;
            }
        } else if (len && !(len == 1 && s[0] == L'.')) {
            if (n + len + 2 >= MAX_PATH) {
                return false;
            }
            if (n > 3) {
                p[n++] = L'\\';
            }
            memcpy(p + n, s, len * sizeof(wchar_t));
            n += len;
        }
        s += len;
        while (*s == L'\\' || *s == L'/') {
            s++;
        }
    }
    p[n] = 0;
    if (n <= 3) {
        return false;
    }
    const wchar_t *last = wcsrchr(p, L'\\');
    const size_t dn = last == p + 2 ? 3 : (size_t)(last - p);
    memcpy(dir, p, dn * sizeof(wchar_t));
    dir[dn] = 0;
    wcscpy(name, last + 1);
    return name[0] != 0;
}

static void snap_free(Snap *s)
{
    for (int i = 0; i < s->n; i++) {
        free(s->e[i].name);
    }
    free(s->e);
    memset(s, 0, sizeof(*s));
}

/* the folder listed; false when the broker said something else than its
 * entries or that it isn't there */
static bool list_dir(const wchar_t *dir, SnapEnt **out, int *n, bool *missing)
{
    *out = NULL;
    *n = 0;
    *missing = false;
    wchar_t pat[MAX_PATH + 4];
    const size_t dn = wcslen(dir);
    if (dn + 3 >= MAX_PATH + 4) {
        return false;
    }
    wcscpy(pat, dir);
    wcscat(pat, dir[dn - 1] == L'\\' ? L"*" : L"\\*");
    WIN32_FIND_DATAW fd;
    HANDLE h = find_first(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_NO_MORE_FILES) {
            return true;    /* empty */
        }
        if (e == ERROR_PATH_NOT_FOUND || e == ERROR_DIRECTORY) {
            *missing = true;
            return true;
        }
        return false;
    }
    int cap = 0;
    bool ok = true;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) {
            continue;
        }
        if (*n == cap) {
            cap = cap ? cap * 2 : 64;
            SnapEnt *ne = (SnapEnt *)realloc(*out, (size_t)cap * sizeof(SnapEnt));
            if (!ne) {
                ok = false;
                break;
            }
            *out = ne;
        }
        SnapEnt *se = &(*out)[*n];
        se->name = _wcsdup(fd.cFileName);
        if (!se->name) {
            ok = false;
            break;
        }
        se->d.dwFileAttributes = fd.dwFileAttributes;
        se->d.ftCreationTime = fd.ftCreationTime;
        se->d.ftLastAccessTime = fd.ftLastAccessTime;
        se->d.ftLastWriteTime = fd.ftLastWriteTime;
        se->d.nFileSizeHigh = fd.nFileSizeHigh;
        se->d.nFileSizeLow = fd.nFileSizeLow;
        (*n)++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (!ok) {
        Snap tmp = {0};
        tmp.e = *out;
        tmp.n = *n;
        snap_free(&tmp);
        *out = NULL;
        *n = 0;
    }
    return ok;
}

/* (the lock held) the folder's listing kept, its slot's or the least used one's */
static Snap *snap_slot(const wchar_t *dir, bool take)
{
    Snap *lru = &g_snap[0];
    for (int i = 0; i < SNAP_MAX; i++) {
        Snap *s = &g_snap[i];
        if (s->dir[0] && !_wcsicmp(s->dir, dir)) {
            return s;
        }
        if (!s->dir[0] || (lru->dir[0] && s->used < lru->used)) {
            lru = s;
        }
    }
    if (!take) {
        return NULL;
    }
    snap_free(lru);
    wcscpy(lru->dir, dir);
    return lru;
}

/* (the lock held) something changed in dir lately (or somewhere not told) */
static bool changed_lately(const wchar_t *dir, Uint64 now)
{
    for (int k = 0; k < CHG_RING; k++) {
        if (g_chg[k].gen && now - g_chg[k].at < SNAP_CHANGED_NS && (!g_chg[k].known || !_wcsicmp(g_chg[k].dir, dir))) {
            return true;
        }
    }
    return false;
}

/* (the lock held) a listing kept for the folder */
static void snap_store(const wchar_t *dir, SnapEnt *e, int n, bool missing, Uint64 now)
{
    Snap *s = snap_slot(dir, true);
    for (int i = 0; i < s->n; i++) {
        free(s->e[i].name);
    }
    free(s->e);
    s->e = e;
    s->n = n;
    s->missing = missing;
    s->refreshing = false;
    /* a file changed in it a moment ago may still be growing: this one
     * listed again soon (only this one: any change anywhere did so for
     * every listing, a game's start re-listing through the broker all along) */
    s->at = changed_lately(dir, now) ? now - SNAP_FRESH_NS + 500000000ull : now;
    s->used = now;
}

/* (the lock held) a listing of dir begun at gen still true: no change since
 * in that folder (nor one too many to tell) */
static bool still_good(const wchar_t *dir, unsigned gen)
{
    const unsigned since = g_snap_gen - gen;
    if (since >= CHG_RING) {
        return false;
    }
    for (unsigned i = 1; i <= since; i++) {
        const unsigned g = gen + i, k = g % CHG_RING;
        const size_t sn = wcslen(g_chg[k].self);
        if (g_chg[k].gen != g || !g_chg[k].known || !_wcsicmp(g_chg[k].dir, dir) ||
            (!_wcsnicmp(dir, g_chg[k].self, sn) && (dir[sn] == 0 || dir[sn] == L'\\'))) {
            return false;
        }
    }
    return true;
}

static int SDLCALL snap_refresh(void *arg)
{
    wchar_t *dir = (wchar_t *)arg;
    AcquireSRWLockExclusive(&g_snap_lock);
    const unsigned gen = g_snap_gen;
    ReleaseSRWLockExclusive(&g_snap_lock);
    SnapEnt *e;
    int n;
    bool missing;
    const bool ok = list_dir(dir, &e, &n, &missing);
    AcquireSRWLockExclusive(&g_snap_lock);
    Snap *s = snap_slot(dir, false);
    if (ok && still_good(dir, gen) && s) {
        snap_store(dir, e, n, missing, SDL_GetTicksNS());
    } else {
        if (s) {
            s->refreshing = false;
        }
        Snap tmp = {0};
        tmp.e = e;
        tmp.n = ok ? n : 0;
        snap_free(&tmp);
    }
    ReleaseSRWLockExclusive(&g_snap_lock);
    free(dir);
    return 0;
}

/* (the lock held) the entry's look from the listing: 1 found, 0 not there
 * (the error set) */
static int snap_answer(Snap *s, const wchar_t *name, WIN32_FILE_ATTRIBUTE_DATA *out)
{
    if (!s->missing) {
        for (int i = 0; i < s->n; i++) {
            if (!_wcsicmp(s->e[i].name, name)) {
                if (out) {
                    *out = s->e[i].d;
                }
                return 1;
            }
        }
    }
    SetLastError(s->missing ? ERROR_PATH_NOT_FOUND : ERROR_FILE_NOT_FOUND);
    return 0;
}

/* (the lock held) a kept listing used now: listed again behind if old */
static void snap_touch(Snap *s, const wchar_t *dir, Uint64 now)
{
    s->used = now;
    if (!s->refreshing && now - s->at > SNAP_FRESH_NS) {
        wchar_t *copy = _wcsdup(dir);
        SDL_Thread *t = copy ? SDL_CreateThread(snap_refresh, "fs.list", copy) : NULL;
        if (t) {
            s->refreshing = true;
            SDL_DetachThread(t);
        } else {
            free(copy);
        }
    }
}

/* w looked at from its folder's listing (listed now if it isn't, unless
 * kept_only): 1 there, 0 not there (the error set), -1 not answered so */
static int snap_look(const wchar_t *w, WIN32_FILE_ATTRIBUTE_DATA *out, bool kept_only)
{
    wchar_t dir[MAX_PATH], name[MAX_PATH];
    if (!brokered(w) || !split_path(w, dir, name)) {
        return -1;
    }
    const Uint64 now = SDL_GetTicksNS();
    AcquireSRWLockExclusive(&g_snap_lock);
    Snap *s = snap_slot(dir, false);
    if (s) {
        snap_touch(s, dir, now);
        const int r = snap_answer(s, name, out);
        const DWORD e = GetLastError();
        ReleaseSRWLockExclusive(&g_snap_lock);
        SetLastError(e);
        return r;
    }
    const unsigned gen = g_snap_gen;
    ReleaseSRWLockExclusive(&g_snap_lock);
    if (kept_only) {
        return -1;
    }
    SnapEnt *e;
    int n;
    bool missing;
    if (!list_dir(dir, &e, &n, &missing)) {
        return -1;
    }
    AcquireSRWLockExclusive(&g_snap_lock);
    int r = -1;
    if (still_good(dir, gen)) {
        snap_store(dir, e, n, missing, SDL_GetTicksNS());
        r = snap_answer(snap_slot(dir, false), name, out);
    } else {
        Snap tmp = {0};
        tmp.e = e;
        tmp.n = n;
        snap_free(&tmp);
    }
    const DWORD le = GetLastError();
    ReleaseSRWLockExclusive(&g_snap_lock);
    SetLastError(le);
    return r;
}

/* (the lock held) a kept listing's entries copied (the names allocated) */
static SnapEnt *snap_dup(const Snap *s, int *n)
{
    SnapEnt *e = s->n ? (SnapEnt *)malloc((size_t)s->n * sizeof(SnapEnt)) : NULL;
    *n = 0;
    for (int i = 0; e && i < s->n; i++) {
        e[*n].d = s->e[i].d;
        if ((e[*n].name = _wcsdup(s->e[i].name)) != NULL) {
            (*n)++;
        }
    }
    return e;
}

/* The folder dir's entries (a brokered drive's), as its kept listing has
 * them, listed now if none is kept: false when the broker can't tell.
 * *missing: no such folder. */
static bool snap_list(const wchar_t *dir, SnapEnt **out, int *n, bool *missing)
{
    const Uint64 now = SDL_GetTicksNS();
    AcquireSRWLockExclusive(&g_snap_lock);
    Snap *s = snap_slot(dir, false);
    if (s) {
        snap_touch(s, dir, now);
        *missing = s->missing;
        *out = snap_dup(s, n);
        ReleaseSRWLockExclusive(&g_snap_lock);
        return true;
    }
    const unsigned gen = g_snap_gen;
    ReleaseSRWLockExclusive(&g_snap_lock);
    SnapEnt *e;
    if (!list_dir(dir, &e, n, missing)) {
        return false;
    }
    /* kept when nothing changed there meanwhile; the caller's copy either way */
    AcquireSRWLockExclusive(&g_snap_lock);
    if (still_good(dir, gen)) {
        snap_store(dir, e, *n, *missing, SDL_GetTicksNS());
        *out = snap_dup(snap_slot(dir, false), n);
    } else {
        *out = e;
    }
    ReleaseSRWLockExclusive(&g_snap_lock);
    return true;
}

/* something changed at w: its folder's listing dropped, and those under it */
static void snap_changed(const wchar_t *w)
{
    if (!brokered(w)) {
        return;
    }
    /* its folder's listing, and those of the folders under it (a folder
     * removed or renamed); every one if the path can't be told so */
    wchar_t dir[MAX_PATH], name[MAX_PATH], self[MAX_PATH * 2];
    const bool known = split_path(w, dir, name);
    if (known) {
        swprintf(self, MAX_PATH * 2, dir[wcslen(dir) - 1] == L'\\' ? L"%ls%ls" : L"%ls\\%ls", dir, name);
    }
    const size_t sn = known ? wcslen(self) : 0;
    AcquireSRWLockExclusive(&g_snap_lock);
    g_snap_gen++;
    {
        const unsigned k = g_snap_gen % CHG_RING;
        g_chg[k].gen = g_snap_gen;
        g_chg[k].known = known;
        wcscpy(g_chg[k].dir, known ? dir : L"");
        wcsncpy(g_chg[k].self, known ? self : L"", MAX_PATH - 1);
        g_chg[k].self[MAX_PATH - 1] = 0;
        g_chg[k].at = SDL_GetTicksNS();
    }
    for (int i = 0; i < SNAP_MAX; i++) {
        Snap *s = &g_snap[i];
        if (s->dir[0] && (!known || !_wcsicmp(s->dir, dir) ||
                          (!_wcsnicmp(s->dir, self, sn) && (s->dir[sn] == 0 || s->dir[sn] == L'\\')))) {
            snap_free(s);
        }
    }
    ReleaseSRWLockExclusive(&g_snap_lock);
}

static BOOL WINAPI fa_attrs(LPCWSTR w, GET_FILEEX_INFO_LEVELS level, LPVOID out)
{
    if (level == GetFileExInfoStandard) {
        const int r = snap_look(w, (WIN32_FILE_ATTRIBUTE_DATA *)out, false);
        if (r >= 0) {
            return r;
        }
    }
    return GetFileAttributesExFromAppW(w, level, out);
}

/* The broker refuses a handle for DELETE alone (a POSIX rename's or
 * delete's, compat/win's nc_rename and nc_unlink), every time: after its
 * first refusal those fail at once, each was a broker's call before the
 * MoveFile or DeleteFile that works */
static bool g_no_delete_opens;

static HANDLE WINAPI fa_create(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp,
                               DWORD flags, HANDLE tmpl)
{
    const bool delete_only = (access & DELETE) && !(access & ~(DELETE | SYNCHRONIZE | FILE_READ_ATTRIBUTES));
    if (delete_only && g_no_delete_opens && brokered(name)) {
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    /* No handle of an app's is inherited (it starts no process), and the
     * broker refuses a file asked for with any SECURITY_ATTRIBUTES, even
     * ones without inheriting (ERROR_NOT_SUPPORTED_IN_APPCONTAINER, which
     * every fopen met): none passed */
    sa = NULL;
    const bool changes = disp != OPEN_EXISTING || (flags & FILE_FLAG_DELETE_ON_CLOSE) ||
                         (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE |
                                    FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA));
    if (changes) {
        snap_changed(name);
    } else if (snap_look(name, NULL, true) == 0) {
        return INVALID_HANDLE_VALUE;    /* not in its folder's listing */
    }
    HANDLE h = CreateFileFromAppW(name, access, share, sa, disp, flags, tmpl);
    if (h == INVALID_HANDLE_VALUE && brokered(name)) {
        const DWORD fe = GetLastError();
        if (delete_only && fe == ERROR_ACCESS_DENIED) {
            g_no_delete_opens = true;
        }
        SetLastError(fe);
    }
    if (changes) {
        const DWORD e = GetLastError();
        snap_changed(name);
        SetLastError(e);
    }
    return h;
}

#define FA_CHANGE(fn, decl, args, first, second)                                                                      \
    static BOOL WINAPI fa_##fn decl                                                                                   \
    {                                                                                                                 \
        const BOOL r = fn##FromAppW args;                                                                             \
        const DWORD e = GetLastError();                                                                               \
        snap_changed(first);                                                                                          \
        snap_changed(second);                                                                                         \
        SetLastError(e);                                                                                              \
        return r;                                                                                                     \
    }
/* a folder made: one its folder's listing shows already is answered so
 * (ERROR_ALREADY_EXISTS) without the broker (each file a game made made its
 * folders again first, a quarter second each; the hard disk's six
 * partitions at each start), the listing made if there was none, and a
 * make that changed nothing the listing didn't know drops none */
static BOOL WINAPI fa_CreateDirectory(LPCWSTR a, LPSECURITY_ATTRIBUTES sa)
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    const int kept = snap_look(a, &d, false);
    if (kept == 1 && (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        SetLastError(ERROR_ALREADY_EXISTS);
        return FALSE;
    }
    const BOOL r = CreateDirectoryFromAppW(a, sa);
    const DWORD e = GetLastError();
    if (r || kept == 0) {
        snap_changed(a);    /* made, or there unlike the kept listing */
    }
    SetLastError(e);
    return r;
}
FA_CHANGE(RemoveDirectory, (LPCWSTR a), (a), a, NULL)
FA_CHANGE(DeleteFile, (LPCWSTR a), (a), a, NULL)
FA_CHANGE(CopyFile, (LPCWSTR a, LPCWSTR b, BOOL x), (a, b, x), b, NULL)
FA_CHANGE(MoveFile, (LPCWSTR a, LPCWSTR b), (a, b), a, b)
FA_CHANGE(SetFileAttributes, (LPCWSTR a, DWORD x), (a, x), a, NULL)
FA_CHANGE(ReplaceFile, (LPCWSTR a, LPCWSTR b, LPCWSTR c, DWORD x, LPVOID y, LPVOID z), (a, b, c, x, y, z), a, b)

/* from here on, the broker's functions through those */
#define GetFileAttributesExFromAppW fa_attrs
#define CreateFileFromAppW fa_create
#define CreateDirectoryFromAppW fa_CreateDirectory
#define RemoveDirectoryFromAppW fa_RemoveDirectory
#define DeleteFileFromAppW fa_DeleteFile
#define CopyFileFromAppW fa_CopyFile
#define MoveFileFromAppW fa_MoveFile
#define SetFileAttributesFromAppW fa_SetFileAttributes
#define ReplaceFileFromAppW fa_ReplaceFile

/* -------------------------------------------------------- Windows' (W) */

static HANDLE WINAPI uwp_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                     DWORD flags, HANDLE tmpl)
{
    return CreateFileFromAppW(name, access, share, sa, disp, flags, tmpl);
}
UWP_OVERRIDE(CreateFileW)

static BOOL WINAPI uwp_CreateDirectoryW(LPCWSTR name, LPSECURITY_ATTRIBUTES sa)
{
    return CreateDirectoryFromAppW(name, sa);
}
UWP_OVERRIDE(CreateDirectoryW)

static BOOL WINAPI uwp_RemoveDirectoryW(LPCWSTR name)
{
    return RemoveDirectoryFromAppW(name);
}
UWP_OVERRIDE(RemoveDirectoryW)

static BOOL WINAPI uwp_DeleteFileW(LPCWSTR name)
{
    return DeleteFileFromAppW(name);
}
UWP_OVERRIDE(DeleteFileW)

static HANDLE WINAPI uwp_FindFirstFileExW(LPCWSTR name, FINDEX_INFO_LEVELS level, LPVOID data, FINDEX_SEARCH_OPS op,
                                          LPVOID filter, DWORD flags)
{
    return find_first(name, level, data, op, filter, flags);
}
UWP_OVERRIDE(FindFirstFileExW)

static HANDLE WINAPI uwp_FindFirstFileW(LPCWSTR name, LPWIN32_FIND_DATAW data)
{
    return find_first(name, FindExInfoStandard, data, FindExSearchNameMatch, NULL, 0);
}
UWP_OVERRIDE(FindFirstFileW)

static BOOL WINAPI uwp_GetFileAttributesExW(LPCWSTR name, GET_FILEEX_INFO_LEVELS level, LPVOID info)
{
    return GetFileAttributesExFromAppW(name, level, info);
}
UWP_OVERRIDE(GetFileAttributesExW)

static DWORD WINAPI uwp_GetFileAttributesW(LPCWSTR name)
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    return GetFileAttributesExFromAppW(name, GetFileExInfoStandard, &d) ? d.dwFileAttributes : INVALID_FILE_ATTRIBUTES;
}
UWP_OVERRIDE(GetFileAttributesW)

static BOOL WINAPI uwp_SetFileAttributesW(LPCWSTR name, DWORD attrs)
{
    return SetFileAttributesFromAppW(name, attrs);
}
UWP_OVERRIDE(SetFileAttributesW)

/* MoveFileFromAppW moves to a name that isn't there: one that is, with
 * MOVEFILE_REPLACE_EXISTING, is replaced (ReplaceFile for a file, which keeps
 * it whole if the move fails) */
static BOOL WINAPI uwp_MoveFileExW(LPCWSTR from, LPCWSTR to, DWORD flags)
{
    if (!to) {
        return DeleteFileFromAppW(from);    /* (MOVEFILE_DELAY_UNTIL_REBOOT's delete: now) */
    }
    WIN32_FILE_ATTRIBUTE_DATA td;
    if ((flags & MOVEFILE_REPLACE_EXISTING) && snap_look(to, &td, true) == 1 &&
        !(td.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
        ReplaceFileFromAppW(to, from, NULL, REPLACEFILE_IGNORE_MERGE_ERRORS, NULL, NULL)) {
        return TRUE;    /* a file there, as its folder's listing knows: replaced at once, not after a move refused */
    }
    if (MoveFileFromAppW(from, to)) {
        return TRUE;
    }
    const DWORD e = GetLastError();
    if (!(flags & MOVEFILE_REPLACE_EXISTING) || (e != ERROR_ALREADY_EXISTS && e != ERROR_FILE_EXISTS)) {
        return FALSE;
    }
    if (ReplaceFileFromAppW(to, from, NULL, REPLACEFILE_IGNORE_MERGE_ERRORS, NULL, NULL)) {
        return TRUE;
    }
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (GetFileAttributesExFromAppW(to, GetFileExInfoStandard, &d) && (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        SetLastError(ERROR_ACCESS_DENIED);  /* (MoveFileEx doesn't replace a folder either) */
        return FALSE;
    }
    return DeleteFileFromAppW(to) && MoveFileFromAppW(from, to);
}
UWP_OVERRIDE(MoveFileExW)

static BOOL WINAPI uwp_MoveFileW(LPCWSTR from, LPCWSTR to)
{
    return uwp_MoveFileExW(from, to, 0);
}
UWP_OVERRIDE(MoveFileW)

static BOOL WINAPI uwp_CopyFileW(LPCWSTR from, LPCWSTR to, BOOL fail_if_exists)
{
    return CopyFileFromAppW(from, to, fail_if_exists);
}
UWP_OVERRIDE(CopyFileW)

/* -------------------------------------------------------- Windows' (A) */

#define W1(arg, var)                                                                                                  \
    wchar_t var##_buf[MAX_PATH * 2], *var##_heap;                                                                     \
    wchar_t *var = wide(arg, var##_buf, MAX_PATH * 2, &var##_heap)
#define W1_END(var) free(var##_heap)

static HANDLE WINAPI uwp_CreateFileA(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp,
                                     DWORD flags, HANDLE tmpl)
{
    W1(name, w);
    HANDLE h = CreateFileFromAppW(w, access, share, sa, disp, flags, tmpl);
    const DWORD e = GetLastError();
    W1_END(w);
    SetLastError(e);
    return h;
}
UWP_OVERRIDE(CreateFileA)

#define A_BOOL1(fn, call)                                                                                             \
    static BOOL WINAPI uwp_##fn(LPCSTR name)                                                                          \
    {                                                                                                                 \
        W1(name, w);                                                                                                  \
        const BOOL r = call(w);                                                                                       \
        const DWORD e = GetLastError();                                                                               \
        W1_END(w);                                                                                                    \
        SetLastError(e);                                                                                              \
        return r;                                                                                                     \
    }                                                                                                                 \
    UWP_OVERRIDE(fn)

A_BOOL1(DeleteFileA, DeleteFileFromAppW)
A_BOOL1(RemoveDirectoryA, RemoveDirectoryFromAppW)

static BOOL WINAPI uwp_CreateDirectoryA(LPCSTR name, LPSECURITY_ATTRIBUTES sa)
{
    W1(name, w);
    const BOOL r = CreateDirectoryFromAppW(w, sa);
    const DWORD e = GetLastError();
    W1_END(w);
    SetLastError(e);
    return r;
}
UWP_OVERRIDE(CreateDirectoryA)

static BOOL WINAPI uwp_GetFileAttributesExA(LPCSTR name, GET_FILEEX_INFO_LEVELS level, LPVOID info)
{
    W1(name, w);
    const BOOL r = GetFileAttributesExFromAppW(w, level, info);
    const DWORD e = GetLastError();
    W1_END(w);
    SetLastError(e);
    return r;
}
UWP_OVERRIDE(GetFileAttributesExA)

static DWORD WINAPI uwp_GetFileAttributesA(LPCSTR name)
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    return uwp_GetFileAttributesExA(name, GetFileExInfoStandard, &d) ? d.dwFileAttributes : INVALID_FILE_ATTRIBUTES;
}
UWP_OVERRIDE(GetFileAttributesA)

static BOOL WINAPI uwp_SetFileAttributesA(LPCSTR name, DWORD attrs)
{
    W1(name, w);
    const BOOL r = SetFileAttributesFromAppW(w, attrs);
    const DWORD e = GetLastError();
    W1_END(w);
    SetLastError(e);
    return r;
}
UWP_OVERRIDE(SetFileAttributesA)

static BOOL WINAPI uwp_MoveFileExA(LPCSTR from, LPCSTR to, DWORD flags)
{
    W1(from, a);
    W1(to, b);
    const BOOL r = uwp_MoveFileExW(a, b, flags);
    const DWORD e = GetLastError();
    W1_END(a);
    W1_END(b);
    SetLastError(e);
    return r;
}
UWP_OVERRIDE(MoveFileExA)

static BOOL WINAPI uwp_MoveFileA(LPCSTR from, LPCSTR to)
{
    return uwp_MoveFileExA(from, to, 0);
}
UWP_OVERRIDE(MoveFileA)

static BOOL WINAPI uwp_CopyFileA(LPCSTR from, LPCSTR to, BOOL fail_if_exists)
{
    W1(from, a);
    W1(to, b);
    const BOOL r = CopyFileFromAppW(a, b, fail_if_exists);
    const DWORD e = GetLastError();
    W1_END(a);
    W1_END(b);
    SetLastError(e);
    return r;
}
UWP_OVERRIDE(CopyFileA)

static void find_a(const WIN32_FIND_DATAW *w, LPWIN32_FIND_DATAA a)
{
    a->dwFileAttributes = w->dwFileAttributes;
    a->ftCreationTime = w->ftCreationTime;
    a->ftLastAccessTime = w->ftLastAccessTime;
    a->ftLastWriteTime = w->ftLastWriteTime;
    a->nFileSizeHigh = w->nFileSizeHigh;
    a->nFileSizeLow = w->nFileSizeLow;
    a->dwReserved0 = w->dwReserved0;
    a->dwReserved1 = w->dwReserved1;
    narrow(w->cFileName, a->cFileName, sizeof(a->cFileName));
    narrow(w->cAlternateFileName, a->cAlternateFileName, sizeof(a->cAlternateFileName));
}

static HANDLE WINAPI uwp_FindFirstFileA(LPCSTR name, LPWIN32_FIND_DATAA data)
{
    W1(name, w);
    WIN32_FIND_DATAW fw;
    HANDLE h = find_first(w, FindExInfoStandard, &fw, FindExSearchNameMatch, NULL, 0);
    const DWORD e = GetLastError();
    W1_END(w);
    if (h != INVALID_HANDLE_VALUE) {
        find_a(&fw, data);
    }
    SetLastError(e);
    return h;
}
UWP_OVERRIDE(FindFirstFileA)

static BOOL WINAPI uwp_FindNextFileA(HANDLE h, LPWIN32_FIND_DATAA data)
{
    WIN32_FIND_DATAW fw;
    if (!FindNextFileW(h, &fw)) {
        return FALSE;
    }
    find_a(&fw, data);
    return TRUE;
}
UWP_OVERRIDE(FindNextFileA)

/* ------------------------------------------------------ the C library's */

/* _open's flags to CreateFile's; -1 and errno on failure */
static int open_w(const wchar_t *path, int oflag, int pmode)
{
    DWORD access = 0;
    switch (oflag & (_O_RDONLY | _O_WRONLY | _O_RDWR)) {
    case _O_WRONLY:
        access = GENERIC_WRITE;
        break;
    case _O_RDWR:
        access = GENERIC_READ | GENERIC_WRITE;
        break;
    default:
        access = GENERIC_READ;
        break;
    }
    DWORD disp;
    if ((oflag & (_O_CREAT | _O_EXCL)) == (_O_CREAT | _O_EXCL)) {
        disp = CREATE_NEW;
    } else if ((oflag & (_O_CREAT | _O_TRUNC)) == (_O_CREAT | _O_TRUNC)) {
        disp = CREATE_ALWAYS;
    } else if (oflag & _O_CREAT) {
        disp = OPEN_ALWAYS;
    } else if (oflag & _O_TRUNC) {
        disp = TRUNCATE_EXISTING;
    } else {
        disp = OPEN_EXISTING;
    }
    DWORD attrs = FILE_ATTRIBUTE_NORMAL;
    if ((oflag & _O_CREAT) && !(pmode & _S_IWRITE)) {
        attrs = FILE_ATTRIBUTE_READONLY;
    }
    if (oflag & _O_TEMPORARY) {
        attrs |= FILE_FLAG_DELETE_ON_CLOSE;
        access |= DELETE;
    }
    if (oflag & _O_SHORT_LIVED) {
        attrs |= FILE_ATTRIBUTE_TEMPORARY;
    }
    if (oflag & _O_SEQUENTIAL) {
        attrs |= FILE_FLAG_SEQUENTIAL_SCAN;
    } else if (oflag & _O_RANDOM) {
        attrs |= FILE_FLAG_RANDOM_ACCESS;
    }
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, !(oflag & _O_NOINHERIT)};
    HANDLE h = CreateFileFromAppW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa, disp,
                                  attrs, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        /* a folder: open's EACCES (as the C library says it) */
        set_errno();
        return -1;
    }
    const int fd = _open_osfhandle((intptr_t)h, oflag & (_O_APPEND | _O_RDONLY | _O_NOINHERIT));
    if (fd < 0) {
        CloseHandle(h);
        errno = EMFILE;
        return -1;
    }
    int fmode = _O_TEXT;
    _get_fmode(&fmode);
    const bool text = (oflag & (_O_TEXT | _O_WTEXT | _O_U16TEXT | _O_U8TEXT)) || (!(oflag & _O_BINARY) && (fmode & _O_TEXT));
    _setmode(fd, text ? _O_TEXT : _O_BINARY);
    return fd;
}

static int uwp__wopen(const wchar_t *path, int oflag, ...)
{
    int pmode = 0;
    if (oflag & _O_CREAT) {
        va_list ap;
        va_start(ap, oflag);
        pmode = va_arg(ap, int);
        va_end(ap);
    }
    return open_w(path, oflag, pmode);
}
UWP_OVERRIDE(_wopen)

static int uwp__open(const char *path, int oflag, ...)
{
    int pmode = 0;
    if (oflag & _O_CREAT) {
        va_list ap;
        va_start(ap, oflag);
        pmode = va_arg(ap, int);
        va_end(ap);
    }
    W1(path, w);
    const int fd = open_w(w, oflag, pmode);
    W1_END(w);
    return fd;
}
UWP_OVERRIDE(_open)
void *__imp_open = (void *)uwp__open;
__asm__(".text\n.globl open\n.p2align 4\nopen:\n\tjmp *__imp_open(%rip)\n");

/* fopen's mode: _open's flags, and the mode for _fdopen (its letters alone) */
static bool fmode_flags(const wchar_t *mode, int *oflag, wchar_t *fd_mode)
{
    int f = 0, n = 0;
    switch (*mode) {
    case L'r':
        f = _O_RDONLY;
        break;
    case L'w':
        f = _O_WRONLY | _O_CREAT | _O_TRUNC;
        break;
    case L'a':
        f = _O_WRONLY | _O_CREAT | _O_APPEND;
        break;
    default:
        errno = EINVAL;
        return false;
    }
    fd_mode[n++] = *mode;
    for (const wchar_t *m = mode + 1; *m && *m != L','; m++) {
        switch (*m) {
        case L'+':
            f = (f & ~(_O_RDONLY | _O_WRONLY)) | _O_RDWR;
            fd_mode[n++] = L'+';
            break;
        case L'b':
            f |= _O_BINARY;
            fd_mode[n++] = L'b';
            break;
        case L't':
            f |= _O_TEXT;
            fd_mode[n++] = L't';
            break;
        case L'x':
            f |= _O_EXCL;
            break;
        case L'N':
            f |= _O_NOINHERIT;
            break;
        case L'S':
            f |= _O_SEQUENTIAL;
            break;
        case L'R':
            f |= _O_RANDOM;
            break;
        case L'T':
            f |= _O_SHORT_LIVED;
            break;
        case L'D':
            f |= _O_TEMPORARY;
            break;
        default:
            break;
        }
        if (n > 6) {
            break;
        }
    }
    fd_mode[n] = 0;
    *oflag = f;
    return true;
}

static FILE *open_stream(const wchar_t *path, const wchar_t *mode)
{
    int oflag;
    wchar_t fd_mode[8];
    if (!path || !mode || !fmode_flags(mode, &oflag, fd_mode)) {
        errno = EINVAL;
        return NULL;
    }
    const int fd = open_w(path, oflag, _S_IREAD | _S_IWRITE);
    if (fd < 0) {
        return NULL;
    }
    FILE *f = _wfdopen(fd, fd_mode);
    if (!f) {
        _close(fd);
    }
    return f;
}

static FILE *uwp__wfopen(const wchar_t *path, const wchar_t *mode)
{
    return open_stream(path, mode);
}
UWP_OVERRIDE(_wfopen)

static FILE *uwp_fopen(const char *path, const char *mode)
{
    if (!path || !mode) {
        errno = EINVAL;
        return NULL;
    }
    wchar_t m[16];
    if (!MultiByteToWideChar(CP_UTF8, 0, mode, -1, m, 16)) {
        errno = EINVAL;
        return NULL;
    }
    W1(path, w);
    FILE *f = open_stream(w, m);
    W1_END(w);
    return f;
}
UWP_OVERRIDE(fopen)

/* The file opened onto the stream's descriptor (the log onto stderr's: a
 * windowed program's has none, which this gives it) */
static FILE *uwp_freopen(const char *path, const char *mode, FILE *stream)
{
    if (!path || !mode || !stream) {
        errno = EINVAL;
        return NULL;
    }
    wchar_t m[16], fd_mode[8];
    int oflag;
    if (!MultiByteToWideChar(CP_UTF8, 0, mode, -1, m, 16) || !fmode_flags(m, &oflag, fd_mode)) {
        errno = EINVAL;
        return NULL;
    }
    W1(path, w);
    const int fd = open_w(w, oflag, _S_IREAD | _S_IWRITE);
    W1_END(w);
    if (fd < 0) {
        return NULL;
    }
    fflush(stream);
    int target = _fileno(stream);
    if (target < 0) {
        target = stream == stdin ? 0 : stream == stdout ? 1 : stream == stderr ? 2 : -1;
    }
    if (target < 0 || _dup2(fd, target) != 0) {
        _close(fd);
        errno = EBADF;
        return NULL;
    }
    _close(fd);
    clearerr(stream);
    return stream;
}
UWP_OVERRIDE(freopen)

static int path_stat(const wchar_t *w, struct _stat64 *st)
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!w || !GetFileAttributesExFromAppW(w, GetFileExInfoStandard, &d)) {
        set_errno();
        return -1;
    }
    memset(st, 0, sizeof(*st));
    const bool dir = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    unsigned short mode = dir ? (_S_IFDIR | _S_IEXEC) : _S_IFREG;
    mode |= _S_IREAD;
    if (!(d.dwFileAttributes & FILE_ATTRIBUTE_READONLY)) {
        mode |= _S_IWRITE;
    }
    const size_t len = wcslen(w);
    if (!dir && len > 4) {
        const wchar_t *x = w + len - 4;
        if (!_wcsicmp(x, L".exe") || !_wcsicmp(x, L".bat") || !_wcsicmp(x, L".cmd") || !_wcsicmp(x, L".com")) {
            mode |= _S_IEXEC;
        }
    }
    st->st_mode = (unsigned short)(mode | ((mode & 0700) >> 3) | ((mode & 0700) >> 6));
    st->st_nlink = 1;
    if (w[0] && w[1] == L':') {
        const wchar_t c = w[0] >= L'a' ? (wchar_t)(w[0] - 32) : w[0];
        st->st_dev = st->st_rdev = (unsigned)(c - L'A');
    }
    st->st_size = dir ? 0 : (int64_t)(((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow);
    st->st_mtime = ft_unix(d.ftLastWriteTime);
    st->st_atime = d.ftLastAccessTime.dwLowDateTime || d.ftLastAccessTime.dwHighDateTime ? ft_unix(d.ftLastAccessTime)
                                                                                           : st->st_mtime;
    st->st_ctime = d.ftCreationTime.dwLowDateTime || d.ftCreationTime.dwHighDateTime ? ft_unix(d.ftCreationTime)
                                                                                     : st->st_mtime;
    return 0;
}

/* a path's trailing separators off (stat of "C:\games\" is the folder's),
 * a drive's root kept whole */
static void trim_slashes(wchar_t *w)
{
    size_t n = wcslen(w);
    while (n > 1 && (w[n - 1] == L'\\' || w[n - 1] == L'/') && !(n == 3 && w[1] == L':')) {
        w[--n] = 0;
    }
}

static int uwp__stat64(const char *path, struct _stat64 *st)
{
    W1(path, w);
    if (w) {
        trim_slashes(w);
    }
    const int r = path_stat(w, st);
    W1_END(w);
    return r;
}
UWP_OVERRIDE(_stat64)

static int uwp__wstat64(const wchar_t *path, struct _stat64 *st)
{
    if (!path) {
        errno = EINVAL;
        return -1;
    }
    wchar_t buf[MAX_PATH * 2];
    wchar_t *w = wcslen(path) < MAX_PATH * 2 ? wcscpy(buf, path) : NULL;
    if (w) {
        trim_slashes(w);
    }
    return path_stat(w ? w : path, st);
}
UWP_OVERRIDE(_wstat64)

/* the 32-bit size's form (struct _stat64i32) */
static int uwp__stat64i32(const char *path, struct _stat64i32 *st)
{
    struct _stat64 s;
    if (uwp__stat64(path, &s) != 0) {
        return -1;
    }
    memset(st, 0, sizeof(*st));
    st->st_dev = s.st_dev;
    st->st_ino = s.st_ino;
    st->st_mode = s.st_mode;
    st->st_nlink = s.st_nlink;
    st->st_rdev = s.st_rdev;
    st->st_size = (_off_t)s.st_size;
    st->st_atime = s.st_atime;
    st->st_mtime = s.st_mtime;
    st->st_ctime = s.st_ctime;
    return 0;
}
UWP_OVERRIDE(_stat64i32)

#define CRT_PATH1(name, call)                                                                                    \
    static int uwp_##name(const char *path)                                                                           \
    {                                                                                                                 \
        W1(path, w);                                                                                                  \
        const BOOL ok = w && call(w);                                                                                 \
        if (!ok) {                                                                                                    \
            set_errno();                                                                                              \
        }                                                                                                             \
        W1_END(w);                                                                                                    \
        return ok ? 0 : -1;                                                                                           \
    }                                                                                                                 \
    UWP_OVERRIDE(name)

static BOOL mkdir_w(const wchar_t *w)
{
    return CreateDirectoryFromAppW(w, NULL);
}
CRT_PATH1(_mkdir, mkdir_w)
CRT_PATH1(_rmdir, RemoveDirectoryFromAppW)
CRT_PATH1(remove, DeleteFileFromAppW)
CRT_PATH1(_unlink, DeleteFileFromAppW)

/* the POSIX names the C library's import library has for these */
void *__imp_mkdir = (void *)uwp__mkdir;
__asm__(".text\n.globl mkdir\n.p2align 4\nmkdir:\n\tjmp *__imp_mkdir(%rip)\n");
void *__imp_rmdir = (void *)uwp__rmdir;
__asm__(".text\n.globl rmdir\n.p2align 4\nrmdir:\n\tjmp *__imp_rmdir(%rip)\n");
void *__imp_unlink = (void *)uwp__unlink;
__asm__(".text\n.globl unlink\n.p2align 4\nunlink:\n\tjmp *__imp_unlink(%rip)\n");

static int uwp__wmkdir(const wchar_t *w)
{
    if (!CreateDirectoryFromAppW(w, NULL)) {
        set_errno();
        return -1;
    }
    return 0;
}
UWP_OVERRIDE(_wmkdir)

static int uwp__wremove(const wchar_t *w)
{
    if (!DeleteFileFromAppW(w)) {
        set_errno();
        return -1;
    }
    return 0;
}
UWP_OVERRIDE(_wremove)

static int uwp_rename(const char *from, const char *to)
{
    W1(from, a);
    W1(to, b);
    /* (the C library's rename doesn't replace) */
    const BOOL ok = a && b && uwp_MoveFileExW(a, b, MOVEFILE_COPY_ALLOWED);
    if (!ok) {
        set_errno();
    }
    W1_END(a);
    W1_END(b);
    return ok ? 0 : -1;
}
UWP_OVERRIDE(rename)

static int uwp__access(const char *path, int mode)
{
    W1(path, w);
    WIN32_FILE_ATTRIBUTE_DATA d;
    int r = 0;
    if (!w || !GetFileAttributesExFromAppW(w, GetFileExInfoStandard, &d)) {
        set_errno();
        r = -1;
    } else if ((mode & 2) && (d.dwFileAttributes & FILE_ATTRIBUTE_READONLY) &&
               !(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        errno = EACCES;
        r = -1;
    }
    W1_END(w);
    return r;
}
UWP_OVERRIDE(_access)
void *__imp_access = (void *)uwp__access;
__asm__(".text\n.globl access\n.p2align 4\naccess:\n\tjmp *__imp_access(%rip)\n");

/* _findfirst and its next and close: over FindFirstFileExFromAppW (all
 * three here, so a handle never meets the C library's own) */
static void find_fill(const WIN32_FIND_DATAW *w, struct _finddata64i32_t *f)
{
    f->attrib = w->dwFileAttributes & (_A_RDONLY | _A_HIDDEN | _A_SYSTEM | _A_SUBDIR | _A_ARCH);
    f->time_create = ft_unix(w->ftCreationTime);
    f->time_access = ft_unix(w->ftLastAccessTime);
    f->time_write = ft_unix(w->ftLastWriteTime);
    f->size = w->nFileSizeHigh ? 0xFFFFFFFFu : w->nFileSizeLow;
    narrow(w->cFileName, f->name, sizeof(f->name));
}

/* A brokered folder's "dir\*" (opendir's: the hard disk's every open
 * matched each name of its path in its folder's listing, a listing through
 * the broker each, a second an open, and a game making its files took
 * minutes to start) answered from the kept listing (snap_list): its own
 * handle, odd (Windows' are multiples of four), "." and ".." first as
 * Windows lists them outside a root */
typedef struct {
    SnapEnt *e;
    int n, i;
} FindKept;

static void kept_fill(const FindKept *k, struct _finddata64i32_t *f)
{
    if (k->i < 0) {
        memset(f, 0, sizeof(*f));
        f->attrib = _A_SUBDIR;
        snprintf(f->name, sizeof(f->name), "%s", k->i == -2 ? "." : "..");
        return;
    }
    WIN32_FIND_DATAW w;
    memset(&w, 0, sizeof(w));
    const WIN32_FILE_ATTRIBUTE_DATA *d = &k->e[k->i].d;
    w.dwFileAttributes = d->dwFileAttributes;
    w.ftCreationTime = d->ftCreationTime;
    w.ftLastAccessTime = d->ftLastAccessTime;
    w.ftLastWriteTime = d->ftLastWriteTime;
    w.nFileSizeHigh = d->nFileSizeHigh;
    w.nFileSizeLow = d->nFileSizeLow;
    wcsncpy(w.cFileName, k->e[k->i].name, MAX_PATH - 1);
    find_fill(&w, f);
}

static void kept_free(FindKept *k)
{
    for (int i = 0; i < k->n; i++) {
        free(k->e[i].name);
    }
    free(k->e);
    free(k);
}

/* spec a brokered folder's "<dir>\*": its own find (-1 when not, -2 when
 * the folder isn't there, errno set) */
static intptr_t kept_first(const wchar_t *w, struct _finddata64i32_t *f)
{
    const size_t n = wcslen(w);
    if (n < 5 || n >= MAX_PATH || w[n - 1] != L'*' || (w[n - 2] != L'\\' && w[n - 2] != L'/') || !brokered(w)) {
        return -1;
    }
    wchar_t dir[MAX_PATH], name[MAX_PATH], tmp[MAX_PATH];
    wcsncpy(tmp, w, n - 2);
    tmp[n - 2] = 0;
    bool root = false;
    if (wcslen(tmp) == 2 && tmp[1] == L':') {
        tmp[2] = L'\\';
        tmp[3] = 0;
        root = true;
        wcscpy(dir, tmp);
    } else {
        /* the folder's name as split_path makes it (separators, dots) */
        wcscat(tmp, L"\\x");
        if (!split_path(tmp, dir, name)) {
            return -1;
        }
        root = wcslen(dir) == 3;
    }
    FindKept *k = (FindKept *)calloc(1, sizeof(*k));
    bool missing = false;
    if (!k || !snap_list(dir, &k->e, &k->n, &missing)) {
        free(k);
        return -1;
    }
    if (missing || (root && !k->n)) {
        kept_free(k);
        errno = ENOENT;
        return -2;
    }
    k->i = root ? 0 : -2;
    kept_fill(k, f);
    return (intptr_t)k | 1;
}

static intptr_t uwp__findfirst64i32(const char *spec, struct _finddata64i32_t *f)
{
    W1(spec, w);
    if (w) {
        const intptr_t kh = kept_first(w, f);
        if (kh != -1) {
            W1_END(w);
            return kh == -2 ? -1 : kh;
        }
    }
    WIN32_FIND_DATAW fw;
    HANDLE h = w ? find_first(w, FindExInfoStandard, &fw, FindExSearchNameMatch, NULL, 0)
                 : INVALID_HANDLE_VALUE;
    if (h == INVALID_HANDLE_VALUE) {
        set_errno();
    } else {
        find_fill(&fw, f);
    }
    W1_END(w);
    return h == INVALID_HANDLE_VALUE ? -1 : (intptr_t)h;
}
UWP_OVERRIDE(_findfirst64i32)

static int uwp__findnext64i32(intptr_t h, struct _finddata64i32_t *f)
{
    if (h != -1 && (h & 1)) {
        FindKept *k = (FindKept *)(h & ~(intptr_t)1);
        if (k->i + 1 >= k->n) {
            errno = ENOENT;
            return -1;
        }
        k->i++;
        kept_fill(k, f);
        return 0;
    }
    WIN32_FIND_DATAW fw;
    if (h == -1 || !FindNextFileW((HANDLE)h, &fw)) {
        errno = ENOENT;
        return -1;
    }
    find_fill(&fw, f);
    return 0;
}
UWP_OVERRIDE(_findnext64i32)

static int uwp__findclose(intptr_t h)
{
    if (h != -1 && (h & 1)) {
        kept_free((FindKept *)(h & ~(intptr_t)1));
        return 0;
    }
    if (h == -1 || !FindClose((HANDLE)h)) {
        errno = ENOENT;
        return -1;
    }
    return 0;
}
UWP_OVERRIDE(_findclose)

/* ------------------------------------------------------------- SDL's */

typedef struct {
    HANDLE h;
    bool append;
} UwpIo;

static Sint64 SDLCALL io_size(void *u)
{
    LARGE_INTEGER s;
    if (!GetFileSizeEx(((UwpIo *)u)->h, &s)) {
        SDL_SetError("couldn't get the file's size (%lu)", GetLastError());
        return -1;
    }
    return s.QuadPart;
}

static Sint64 SDLCALL io_seek(void *u, Sint64 off, SDL_IOWhence whence)
{
    const DWORD how = whence == SDL_IO_SEEK_CUR ? FILE_CURRENT : whence == SDL_IO_SEEK_END ? FILE_END : FILE_BEGIN;
    LARGE_INTEGER d, at;
    d.QuadPart = off;
    if (!SetFilePointerEx(((UwpIo *)u)->h, d, &at, how)) {
        SDL_SetError("couldn't seek (%lu)", GetLastError());
        return -1;
    }
    return at.QuadPart;
}

static size_t SDLCALL io_read(void *u, void *p, size_t n, SDL_IOStatus *status)
{
    size_t total = 0;
    while (total < n) {
        const DWORD want = n - total > 0x40000000u ? 0x40000000u : (DWORD)(n - total);
        DWORD got = 0;
        if (!ReadFile(((UwpIo *)u)->h, (char *)p + total, want, &got, NULL)) {
            const DWORD e = GetLastError();
            if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) {
                *status = SDL_IO_STATUS_EOF;
            } else {
                *status = SDL_IO_STATUS_ERROR;
                SDL_SetError("couldn't read (%lu)", e);
            }
            break;
        }
        if (!got) {
            *status = SDL_IO_STATUS_EOF;
            break;
        }
        total += got;
    }
    return total;
}

static size_t SDLCALL io_write(void *u, const void *p, size_t n, SDL_IOStatus *status)
{
    UwpIo *io = (UwpIo *)u;
    if (io->append) {
        LARGE_INTEGER z = {0};
        SetFilePointerEx(io->h, z, NULL, FILE_END);
    }
    size_t total = 0;
    while (total < n) {
        const DWORD want = n - total > 0x40000000u ? 0x40000000u : (DWORD)(n - total);
        DWORD put = 0;
        if (!WriteFile(io->h, (const char *)p + total, want, &put, NULL) || !put) {
            *status = SDL_IO_STATUS_ERROR;
            SDL_SetError("couldn't write (%lu)", GetLastError());
            break;
        }
        total += put;
    }
    return total;
}

static bool SDLCALL io_flush(void *u, SDL_IOStatus *status)
{
    if (!FlushFileBuffers(((UwpIo *)u)->h)) {
        *status = SDL_IO_STATUS_ERROR;
        return SDL_SetError("couldn't flush (%lu)", GetLastError());
    }
    return true;
}

static bool SDLCALL io_close(void *u)
{
    UwpIo *io = (UwpIo *)u;
    const bool ok = CloseHandle(io->h) != 0;
    SDL_free(io);
    return ok;
}

static SDL_IOStream *SDLCALL uwp_SDL_IOFromFile(const char *file, const char *mode)
{
    if (!file || !*file) {
        SDL_InvalidParamError("file");
        return NULL;
    }
    if (!mode || !*mode) {
        SDL_InvalidParamError("mode");
        return NULL;
    }
    /* as SDL's own on Windows: r, w, a, with + both ways */
    const bool plus = strchr(mode, '+') != NULL;
    DWORD access = 0, disp = 0;
    bool append = false;
    switch (mode[0]) {
    case 'r':
        access = GENERIC_READ | (plus ? GENERIC_WRITE : 0);
        disp = OPEN_EXISTING;
        break;
    case 'w':
        access = GENERIC_WRITE | (plus ? GENERIC_READ : 0);
        disp = CREATE_ALWAYS;
        break;
    case 'a':
        access = GENERIC_WRITE | (plus ? GENERIC_READ : 0);
        disp = OPEN_ALWAYS;
        append = true;
        break;
    default:
        SDL_SetError("Bad mode string");
        return NULL;
    }
    W1(file, w);
    HANDLE h = CreateFileFromAppW(w, access, FILE_SHARE_READ, NULL, disp, FILE_ATTRIBUTE_NORMAL, NULL);
    const DWORD e = GetLastError();
    W1_END(w);
    if (h == INVALID_HANDLE_VALUE) {
        SDL_SetError("Couldn't open %s (%lu)", file, e);
        return NULL;
    }
    UwpIo *io = (UwpIo *)SDL_malloc(sizeof(*io));
    if (!io) {
        CloseHandle(h);
        return NULL;
    }
    io->h = h;
    io->append = append;
    SDL_IOStreamInterface iface;
    SDL_INIT_INTERFACE(&iface);
    iface.size = io_size;
    iface.seek = io_seek;
    iface.read = io_read;
    iface.write = io_write;
    iface.flush = io_flush;
    iface.close = io_close;
    SDL_IOStream *s = SDL_OpenIO(&iface, io);
    if (!s) {
        CloseHandle(h);
        SDL_free(io);
        return NULL;
    }
    SDL_SetPointerProperty(SDL_GetIOProperties(s), SDL_PROP_IOSTREAM_WINDOWS_HANDLE_POINTER, h);
    return s;
}
UWP_OVERRIDE(SDL_IOFromFile)

static void *SDLCALL uwp_SDL_LoadFile(const char *file, size_t *datasize)
{
    SDL_IOStream *s = uwp_SDL_IOFromFile(file, "rb");
    if (!s) {
        if (datasize) {
            *datasize = 0;
        }
        return NULL;
    }
    return SDL_LoadFile_IO(s, datasize, true);
}
UWP_OVERRIDE(SDL_LoadFile)

static bool SDLCALL uwp_SDL_SaveFile(const char *file, const void *data, size_t datasize)
{
    SDL_IOStream *s = uwp_SDL_IOFromFile(file, "wb");
    return s && SDL_SaveFile_IO(s, data, datasize, true);
}
UWP_OVERRIDE(SDL_SaveFile)

static SDL_Surface *SDLCALL uwp_SDL_LoadBMP(const char *file)
{
    SDL_IOStream *s = uwp_SDL_IOFromFile(file, "rb");
    return s ? SDL_LoadBMP_IO(s, true) : NULL;
}
UWP_OVERRIDE(SDL_LoadBMP)

static bool SDLCALL uwp_SDL_SaveBMP(SDL_Surface *surface, const char *file)
{
    SDL_IOStream *s = uwp_SDL_IOFromFile(file, "wb");
    return s && SDL_SaveBMP_IO(surface, s, true);
}
UWP_OVERRIDE(SDL_SaveBMP)

static bool SDLCALL uwp_SDL_GetPathInfo(const char *path, SDL_PathInfo *info)
{
    SDL_PathInfo dummy;
    if (!info) {
        info = &dummy;
    }
    SDL_zerop(info);
    if (!path) {
        return SDL_InvalidParamError("path");
    }
    W1(path, w);
    if (w) {
        trim_slashes(w);
    }
    WIN32_FILE_ATTRIBUTE_DATA d;
    const BOOL ok = w && GetFileAttributesExFromAppW(w, GetFileExInfoStandard, &d);
    const DWORD e = GetLastError();
    W1_END(w);
    if (!ok) {
        return SDL_SetError("Can't stat (%lu)", e);
    }
    if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        info->type = SDL_PATHTYPE_DIRECTORY;
    } else if (d.dwFileAttributes & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_DEVICE)) {
        info->type = SDL_PATHTYPE_OTHER;
        info->size = ((Uint64)d.nFileSizeHigh << 32) | d.nFileSizeLow;
    } else {
        info->type = SDL_PATHTYPE_FILE;
        info->size = ((Uint64)d.nFileSizeHigh << 32) | d.nFileSizeLow;
    }
    info->create_time = ft_sdl(d.ftCreationTime);
    info->modify_time = ft_sdl(d.ftLastWriteTime);
    info->access_time = ft_sdl(d.ftLastAccessTime);
    return true;
}
UWP_OVERRIDE(SDL_GetPathInfo)

static bool SDLCALL uwp_SDL_EnumerateDirectory(const char *path, SDL_EnumerateDirectoryCallback cb, void *userdata)
{
    if (!path) {
        return SDL_InvalidParamError("path");
    }
    if (!cb) {
        return SDL_InvalidParamError("callback");
    }
    SDL_EnumerationResult result = SDL_ENUM_CONTINUE;
    if (!*path) {   /* the root: the drives */
        const DWORD drives = GetLogicalDrives();
        char name[] = {0, ':', '\\', 0};
        for (int i = 'A'; result == SDL_ENUM_CONTINUE && i <= 'Z'; i++) {
            if (drives & (1u << (i - 'A'))) {
                name[0] = (char)i;
                result = cb(userdata, "", name);
            }
        }
        return result != SDL_ENUM_FAILURE;
    }
    /* "<path>\" for the callback, "<path>\*" to list */
    size_t n = strlen(path);
    char *dir = (char *)SDL_malloc(n + 3);
    if (!dir) {
        return false;
    }
    memcpy(dir, path, n + 1);
    while (n > 0 && (dir[n - 1] == '\\' || dir[n - 1] == '/')) {
        dir[--n] = 0;
    }
    dir[n++] = '\\';
    dir[n++] = '*';
    dir[n] = 0;
    W1(dir, w);
    dir[n - 1] = 0;
    WIN32_FIND_DATAW fw;
    HANDLE h = find_first(w, FindExInfoStandard, &fw, FindExSearchNameMatch, NULL, 0);
    const DWORD e = GetLastError();
    W1_END(w);
    if (h == INVALID_HANDLE_VALUE) {
        SDL_free(dir);
        return SDL_SetError("Failed to enumerate directory (%lu)", e);
    }
    char name[MAX_PATH * 4];
    do {
        const wchar_t *fn = fw.cFileName;
        if (fn[0] == L'.' && (!fn[1] || (fn[1] == L'.' && !fn[2]))) {
            continue;
        }
        narrow(fn, name, sizeof(name));
        result = cb(userdata, dir, name);
    } while (result == SDL_ENUM_CONTINUE && FindNextFileW(h, &fw));
    FindClose(h);
    SDL_free(dir);
    return result != SDL_ENUM_FAILURE;
}
UWP_OVERRIDE(SDL_EnumerateDirectory)

/* SDL_GlobDirectory as SDL's (SDL_filesystem.c, zlib): '*' and '?' within a
 * path's part, a folder that matched as far as a '/' walked into, no pattern
 * all of them; case folded to ASCII (SDL folds Unicode) */
typedef struct {
    const char *pattern;
    bool fold;
    int count;
    size_t base, used, cap;
    char *buf;      /* the names, each with its 0 */
} Glob;

static bool wildcard(const char *pattern, const char *str, bool *to_dir)
{
    const char *str_back = NULL, *pat_back = NULL;
    char sch_back = 0;
    char sch = *str, pch = *pattern;
    if (sch == '\\') {
        sch = '/';
    }
    while (sch) {
        if (pch == '*') {
            str_back = str;
            pat_back = ++pattern;
            sch_back = sch;
            pch = *pattern;
        } else if (pch == sch) {
            if (pch == '/') {
                str_back = pat_back = NULL;
            }
            sch = *(++str);
            pch = *(++pattern);
        } else if (pch == '?' && sch != '/') {
            sch = *(++str);
            pch = *(++pattern);
        } else if (!pat_back || sch_back == '/') {
            *to_dir = false;
            return false;
        } else {
            str = ++str_back;
            pattern = pat_back;
            sch_back = sch;
            sch = *str;
            pch = *pattern;
        }
        if (sch == '\\') {
            sch = '/';
        }
    }
    while (pch == '*') {
        pch = *(++pattern);
    }
    *to_dir = pch == '/';
    return pch == 0;
}

static char *ascii_fold(const char *s)
{
    char *r = SDL_strdup(s);
    for (char *p = r; p && *p; p++) {
        *p = (char)SDL_tolower((unsigned char)*p);
    }
    return r;
}

static SDL_EnumerationResult SDLCALL glob_cb(void *ud, const char *dirname, const char *fname)
{
    Glob *g = (Glob *)ud;
    char *full = NULL;
    if (SDL_asprintf(&full, "%s%s", dirname, fname) < 0) {
        return SDL_ENUM_FAILURE;
    }
    bool to_dir = true, matched = true;
    if (g->pattern) {
        char *folded = g->fold ? ascii_fold(full) : NULL;
        matched = wildcard(g->pattern, (folded ? folded : full) + g->base, &to_dir);
        SDL_free(folded);
    }
    if (matched) {
        const char *sub = full + g->base;
        const size_t len = strlen(sub) + 1;
        if (g->used + len > g->cap) {
            size_t cap = g->cap ? g->cap * 2 : 4096;
            while (cap < g->used + len) {
                cap *= 2;
            }
            char *nb = (char *)SDL_realloc(g->buf, cap);
            if (!nb) {
                SDL_free(full);
                return SDL_ENUM_FAILURE;
            }
            g->buf = nb;
            g->cap = cap;
        }
        memcpy(g->buf + g->used, sub, len);
        g->used += len;
        g->count++;
    }
    SDL_EnumerationResult r = SDL_ENUM_CONTINUE;
    if (to_dir) {
        SDL_PathInfo info;
        if (uwp_SDL_GetPathInfo(full, &info) && info.type == SDL_PATHTYPE_DIRECTORY &&
            !uwp_SDL_EnumerateDirectory(full, glob_cb, g)) {
            r = SDL_ENUM_FAILURE;
        }
    }
    SDL_free(full);
    return r;
}

static char **SDLCALL uwp_SDL_GlobDirectory(const char *path, const char *pattern, SDL_GlobFlags flags, int *count)
{
    int dummy;
    if (!count) {
        count = &dummy;
    }
    *count = 0;
    if (!path) {
        SDL_InvalidParamError("path");
        return NULL;
    }
    char *copy = SDL_strdup(path);
    if (!copy) {
        return NULL;
    }
    size_t len = strlen(copy);
    while (len > 1 && (copy[len - 1] == '/' || copy[len - 1] == '\\')) {
        copy[--len] = 0;
    }
    Glob g;
    SDL_zero(g);
    char *folded = pattern && (flags & SDL_GLOB_CASEINSENSITIVE) ? ascii_fold(pattern) : NULL;
    g.pattern = folded ? folded : pattern;
    g.fold = folded != NULL;
    g.base = !*copy ? 0 : (!strcmp(copy, "/") || !strcmp(copy, "\\")) ? 1 : len + 1;
    char **result = NULL;
    if (uwp_SDL_EnumerateDirectory(copy, glob_cb, &g)) {
        result = (char **)SDL_malloc(g.used + ((size_t)g.count + 1) * sizeof(char *));
        if (result) {
            char *p = (char *)(result + g.count + 1);
            if (g.used) {
                memcpy(p, g.buf, g.used);
            }
            for (int i = 0; i < g.count; i++) {
                result[i] = p;
                p += strlen(p) + 1;
            }
            result[g.count] = NULL;
            *count = g.count;
        }
    }
    SDL_free(g.buf);
    SDL_free(folded);
    SDL_free(copy);
    return result;
}
UWP_OVERRIDE(SDL_GlobDirectory)

static bool create_dir(const char *path)
{
    W1(path, w);
    BOOL ok = w && CreateDirectoryFromAppW(w, NULL);
    if (!ok && w && GetLastError() == ERROR_ALREADY_EXISTS) {
        WIN32_FILE_ATTRIBUTE_DATA d;
        ok = GetFileAttributesExFromAppW(w, GetFileExInfoStandard, &d) && (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    }
    W1_END(w);
    return ok != 0;
}

/* as SDL's: the folder, its missing parents first */
static bool SDLCALL uwp_SDL_CreateDirectory(const char *path)
{
    if (!path) {
        return SDL_InvalidParamError("path");
    }
    if (create_dir(path)) {
        return true;
    }
    char *p = SDL_strdup(path);
    if (!p) {
        return false;
    }
    size_t n = strlen(p);
    while (n > 1 && (p[n - 1] == '/' || p[n - 1] == '\\')) {
        p[--n] = 0;
    }
    bool ok = create_dir(p);
    for (char *s = p + 1; !ok && *s; s++) {
        if (*s == '/' || *s == '\\') {
            const char c = *s;
            *s = 0;
            if (!(s - p == 2 && p[1] == ':')) {
                create_dir(p);
            }
            *s = c;
        }
    }
    if (!ok) {
        ok = create_dir(p);
    }
    SDL_free(p);
    return ok ? true : SDL_SetError("Couldn't create directory (%lu)", GetLastError());
}
UWP_OVERRIDE(SDL_CreateDirectory)

static bool SDLCALL uwp_SDL_RemovePath(const char *path)
{
    if (!path) {
        return SDL_InvalidParamError("path");
    }
    W1(path, w);
    WIN32_FILE_ATTRIBUTE_DATA d;
    bool ok;
    if (!w || !GetFileAttributesExFromAppW(w, GetFileExInfoStandard, &d)) {
        ok = GetLastError() == ERROR_FILE_NOT_FOUND;    /* gone already: as SDL says */
    } else {
        ok = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? RemoveDirectoryFromAppW(w) : DeleteFileFromAppW(w);
    }
    const DWORD e = GetLastError();
    W1_END(w);
    return ok ? true : SDL_SetError("Couldn't remove path (%lu)", e);
}
UWP_OVERRIDE(SDL_RemovePath)

static bool SDLCALL uwp_SDL_RenamePath(const char *from, const char *to)
{
    if (!from) {
        return SDL_InvalidParamError("oldpath");
    }
    if (!to) {
        return SDL_InvalidParamError("newpath");
    }
    W1(from, a);
    W1(to, b);
    const BOOL ok = uwp_MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
    const DWORD e = GetLastError();
    W1_END(a);
    W1_END(b);
    return ok ? true : SDL_SetError("Couldn't rename path (%lu)", e);
}
UWP_OVERRIDE(SDL_RenamePath)

static bool SDLCALL uwp_SDL_CopyFile(const char *from, const char *to)
{
    if (!from) {
        return SDL_InvalidParamError("oldpath");
    }
    if (!to) {
        return SDL_InvalidParamError("newpath");
    }
    W1(from, a);
    W1(to, b);
    const BOOL ok = CopyFileFromAppW(a, b, FALSE);
    const DWORD e = GetLastError();
    W1_END(a);
    W1_END(b);
    return ok ? true : SDL_SetError("Couldn't copy file (%lu)", e);
}
UWP_OVERRIDE(SDL_CopyFile)

#endif /* XBASED_UWP */
