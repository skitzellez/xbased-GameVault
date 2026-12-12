/*
 * xbased — the dev host (dev builds only, XBASED_DEVCTL; never in a release).
 *
 * A small program that stays running on a test PC on the same network (a
 * handheld with another GPU) and does there what the Xbox's Device Portal
 * does for the console: starts and stops the dev build, moves files both
 * ways, hashes them for a deploy, takes the screen's picture or a window's,
 * a process's dump, the machine's GPUs, drivers and load, keeps the machine
 * awake while it is used, and carries a connection through to a running
 * game's dev control (win_devctl.c, on 127.0.0.1 there). One TCP port with
 * a token (a challenge answered with its HMAC: the token never crosses the
 * network), the same port on UDP answering who it is so the tools find it.
 * The dev tools drive it (their remote target).
 *
 * Its folder (the root): devhost.ini (port=, token=), devhost.log, the dev
 * build beside it, games, dumps (Windows Error Reporting's, when its kit's
 * installer set that up) and devtmp (pictures, captures, outputs).
 *
 * The protocol: the host greets with a line of JSON holding a nonce, the
 * client answers "auth <hex HMAC-SHA256(token, nonce)>", then each command is
 * one line answered by one line of JSON; get and screen follow theirs with
 * the bytes it announces, put and run are followed by the bytes they name.
 */
#define COBJMACROS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <shellapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <dxgi.h>

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xbased_version.h"

#define HOST_PORT 47870
#define CHUNK (1u << 20)
#define MAX_KIDS 64
#define WM_TRAY (WM_APP + 1)

static struct {
    WCHAR root[MAX_PATH];               /* the folder of this program */
    char root8[MAX_PATH * 3];
    char token[160];
    char name[256];                     /* the machine's */
    int port;
    bool local;                         /* bind=local: 127.0.0.1 only (a test on the dev PC itself) */
    CRITICAL_SECTION mu;
    HANDLE log;
    volatile LONG clients;              /* signed in, now */
    ULONGLONG awake_until;              /* GetTickCount64: kept awake until */
    HWND wnd;
    NOTIFYICONDATAW tray;
    struct {
        DWORD pid;
        HANDLE h;
        ULONGLONG t0;
        char what[200];
    } kid[MAX_KIDS];
    unsigned nkid;
} g;

/* ---- text ------------------------------------------------------------------------- */

static void w2u(const WCHAR *w, char *o, int cap)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, o, cap, NULL, NULL)) {
        o[0] = 0;
    }
}

static void u2w(const char *s, WCHAR *o, int cap)
{
    if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, o, cap)) {
        o[0] = 0;
    }
}

/* a path from the tools: absolute as given, else under the root; / as \ */
static void wpath(const char *s, WCHAR *o)
{
    WCHAR t[MAX_PATH * 2];
    u2w(s, t, MAX_PATH * 2);
    for (WCHAR *p = t; *p; p++) {
        if (*p == L'/') {
            *p = L'\\';
        }
    }
    const bool abs = (t[0] && t[1] == L':') || (t[0] == L'\\' && t[1] == L'\\');
    if (abs) {
        _snwprintf(o, MAX_PATH * 2, L"%ls", t);
    } else {
        const WCHAR *r = t;
        while (*r == L'\\') {
            r++;
        }
        _snwprintf(o, MAX_PATH * 2, *r ? L"%ls\\%ls" : L"%ls%ls", g.root, r);
    }
    o[MAX_PATH * 2 - 1] = 0;
}

static void hlog(const char *fmt, ...)
{
    char b[1024];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = snprintf(b, sizeof(b), "%04u-%02u-%02u %02u:%02u:%02u ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
                     t.wSecond);
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(b + n, sizeof(b) - (size_t)n - 2, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(b) - 2) {
        n = (int)sizeof(b) - 2;
    }
    b[n++] = '\n';
    DWORD w;
    EnterCriticalSection(&g.mu);
    if (g.log != INVALID_HANDLE_VALUE) {
        WriteFile(g.log, b, (DWORD)n, &w, NULL);
    }
    LeaveCriticalSection(&g.mu);
}

/* ---- the reply ---------------------------------------------------------------------- */

typedef struct Out {
    char *p;
    size_t n, cap;
} Out;

static void out(Out *o, const char *fmt, ...)
{
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        const int k = vsnprintf(o->p + o->n, o->cap - o->n, fmt, ap);
        va_end(ap);
        if (k < 0) {
            return;
        }
        if (o->n + (size_t)k < o->cap) {
            o->n += (size_t)k;
            return;
        }
        char *np = realloc(o->p, o->cap * 2 + (size_t)k);
        if (!np) {
            return;
        }
        o->p = np;
        o->cap = o->cap * 2 + (size_t)k;
    }
}

static void out_str(Out *o, const char *s)
{
    out(o, "\"");
    for (; *s; s++) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            out(o, "\\%c", c);
        } else if (c < 0x20) {
            out(o, "\\u%04x", c);
        } else {
            out(o, "%c", c);
        }
    }
    out(o, "\"");
}

static void out_wstr(Out *o, const WCHAR *w)
{
    char b[MAX_PATH * 6];
    w2u(w, b, sizeof(b));
    out_str(o, b);
}

static void out_err(Out *o, const char *what)
{
    o->n = 0;
    out(o, "{\"ok\":false,\"error\":");
    out_str(o, what);
    out(o, "}");
}

static void out_winerr(Out *o, const char *what)
{
    char b[512];
    snprintf(b, sizeof(b), "%s (Windows error %lu)", what, GetLastError());
    out_err(o, b);
}

/* ---- the connection ------------------------------------------------------------------ */

typedef struct Cl {
    SOCKET s;
    char ip[64];
    char buf[1 << 16];
    size_t have;
} Cl;

static bool send_all(SOCKET s, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        const int w = send(s, c, n > (1u << 30) ? (1 << 30) : (int)n, 0);
        if (w <= 0) {
            return false;
        }
        c += w;
        n -= (size_t)w;
    }
    return true;
}

static bool cl_line(Cl *c, char *line, size_t cap)
{
    for (;;) {
        char *nl = memchr(c->buf, '\n', c->have);
        if (nl) {
            const size_t n = (size_t)(nl - c->buf);
            const size_t k = n < cap - 1 ? n : cap - 1;
            memcpy(line, c->buf, k);
            line[k] = 0;
            if (k && line[k - 1] == '\r') {
                line[k - 1] = 0;
            }
            memmove(c->buf, nl + 1, c->have - n - 1);
            c->have -= n + 1;
            return true;
        }
        if (c->have >= sizeof(c->buf)) {
            c->have = 0;                /* (a line too long: dropped) */
        }
        const int r = recv(c->s, c->buf + c->have, (int)(sizeof(c->buf) - c->have), 0);
        if (r <= 0) {
            return false;
        }
        c->have += (size_t)r;
    }
}

/* n bytes from the client: the buffered first, then the socket's */
static bool cl_bytes(Cl *c, void *dst, size_t n)
{
    char *d = dst;
    const size_t take = c->have < n ? c->have : n;
    memcpy(d, c->buf, take);
    memmove(c->buf, c->buf + take, c->have - take);
    c->have -= take;
    d += take;
    n -= take;
    while (n) {
        const int r = recv(c->s, d, n > (1u << 30) ? (1 << 30) : (int)n, 0);
        if (r <= 0) {
            return false;
        }
        d += r;
        n -= (size_t)r;
    }
    return true;
}

static bool reply(Cl *c, Out *o)
{
    out(o, "\n");
    return send_all(c->s, o->p, o->n);
}

/* ---- hashes: the sign-in's HMAC, a file's SHA-256 ---------------------------------------- */

static bool sha256(const void *key, ULONG klen, const void *data, ULONG n, uint8_t md[32])
{
    BCRYPT_ALG_HANDLE alg;
    BCRYPT_HASH_HANDLE h;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, key ? BCRYPT_ALG_HANDLE_HMAC_FLAG : 0)) {
        return false;
    }
    bool ok = !BCryptCreateHash(alg, &h, NULL, 0, (PUCHAR)key, klen, 0);
    if (ok) {
        ok = !BCryptHashData(h, (PUCHAR)data, n, 0) && !BCryptFinishHash(h, md, 32, 0);
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

static void hex(const uint8_t *b, unsigned n, char *o)
{
    for (unsigned i = 0; i < n; i++) {
        sprintf(o + 2 * i, "%02x", b[i]);
    }
}

static bool file_sha256(const WCHAR *p, char o[65], uint64_t *size)
{
    HANDLE f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        return false;
    }
    BCRYPT_ALG_HANDLE alg;
    BCRYPT_HASH_HANDLE h;
    bool ok = !BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0);
    if (ok) {
        ok = !BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0);
        uint8_t *b = ok ? malloc(CHUNK) : NULL;
        uint64_t total = 0;
        DWORD r;
        while (b && ReadFile(f, b, CHUNK, &r, NULL) && r) {
            BCryptHashData(h, b, r, 0);
            total += r;
        }
        uint8_t md[32];
        ok = b && !BCryptFinishHash(h, md, 32, 0);
        if (ok) {
            hex(md, 32, o);
            *size = total;
        }
        free(b);
        BCryptDestroyHash(h);
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    CloseHandle(f);
    return ok;
}

/* ---- files ------------------------------------------------------------------------------- */

static uint64_t unix_time(FILETIME t)
{
    const uint64_t v = ((uint64_t)t.dwHighDateTime << 32) | t.dwLowDateTime;
    return v / 10000000ULL - 11644473600ULL;
}

static void cmd_ls(Out *o, const char *a)
{
    WCHAR p[MAX_PATH * 2], q[MAX_PATH * 2 + 4];
    wpath(a, p);
    _snwprintf(q, MAX_PATH * 2 + 4, L"%ls\\*", p);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(q, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        out_winerr(o, "not listed");
        return;
    }
    out(o, "{\"ok\":true,\"path\":");
    out_wstr(o, p);
    out(o, ",\"items\":[");
    bool first = true;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) {
            continue;
        }
        out(o, "%s{\"name\":", first ? "" : ",");
        out_wstr(o, fd.cFileName);
        out(o, ",\"dir\":%s,\"size\":%llu,\"mtime\":%llu}", fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ? "true" : "false",
            ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow, (unsigned long long)unix_time(fd.ftLastWriteTime));
        first = false;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    out(o, "]}");
}

static void cmd_stat(Out *o, const char *a)
{
    WCHAR p[MAX_PATH * 2];
    wpath(a, p);
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(p, GetFileExInfoStandard, &d)) {
        out(o, "{\"ok\":true,\"exists\":false}");
        return;
    }
    out(o, "{\"ok\":true,\"exists\":true,\"dir\":%s,\"size\":%llu,\"mtime\":%llu}",
        d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ? "true" : "false",
        ((unsigned long long)d.nFileSizeHigh << 32) | d.nFileSizeLow, (unsigned long long)unix_time(d.ftLastWriteTime));
}

static bool mkdirs(const WCHAR *p)
{
    WCHAR t[MAX_PATH * 2];
    _snwprintf(t, MAX_PATH * 2, L"%ls", p);
    t[MAX_PATH * 2 - 1] = 0;
    for (WCHAR *c = t + 3; *c; c++) {   /* (past "C:\") */
        if (*c == L'\\') {
            *c = 0;
            CreateDirectoryW(t, NULL);
            *c = L'\\';
        }
    }
    return CreateDirectoryW(t, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
}

static void parent_dirs(const WCHAR *p)
{
    WCHAR d[MAX_PATH * 2];
    _snwprintf(d, MAX_PATH * 2, L"%ls", p);
    d[MAX_PATH * 2 - 1] = 0;
    WCHAR *s = wcsrchr(d, L'\\');
    if (s && s > d + 2) {
        *s = 0;
        mkdirs(d);
    }
}

static bool rm_tree(const WCHAR *p)
{
    const DWORD at = GetFileAttributesW(p);
    if (at == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    if (!(at & FILE_ATTRIBUTE_DIRECTORY) || (at & FILE_ATTRIBUTE_REPARSE_POINT)) {
        SetFileAttributesW(p, FILE_ATTRIBUTE_NORMAL);
        return (at & FILE_ATTRIBUTE_DIRECTORY) ? RemoveDirectoryW(p) : DeleteFileW(p);
    }
    WCHAR q[MAX_PATH * 2 + 4];
    _snwprintf(q, MAX_PATH * 2 + 4, L"%ls\\*", p);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(q, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) {
                WCHAR c[MAX_PATH * 2 + 4];
                _snwprintf(c, MAX_PATH * 2 + 4, L"%ls\\%ls", p, fd.cFileName);
                rm_tree(c);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return RemoveDirectoryW(p);
}

/* get <offset> <length, -1 to the end> <path>: a header, then the bytes */
static bool cmd_get(Cl *c, Out *o, const char *a)
{
    unsigned long long off = 0;
    long long len = -1;
    int pos = 0;
    if (sscanf(a, "%llu %lld %n", &off, &len, &pos) < 2) {
        out_err(o, "get <offset> <length> <path>");
        return reply(c, o);
    }
    WCHAR p[MAX_PATH * 2];
    wpath(a + pos, p);
    HANDLE f = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        out_winerr(o, "not opened");
        return reply(c, o);
    }
    LARGE_INTEGER sz;
    GetFileSizeEx(f, &sz);
    const uint64_t size = (uint64_t)sz.QuadPart;
    if (off > size) {
        off = size;
    }
    uint64_t n = size - off;
    if (len >= 0 && (uint64_t)len < n) {
        n = (uint64_t)len;
    }
    LARGE_INTEGER at = { .QuadPart = (LONGLONG)off };
    SetFilePointerEx(f, at, NULL, FILE_BEGIN);
    out(o, "{\"ok\":true,\"size\":%llu,\"offset\":%llu,\"length\":%llu}", (unsigned long long)size,
        (unsigned long long)off, (unsigned long long)n);
    bool ok = reply(c, o);
    char *b = malloc(CHUNK);
    while (ok && n) {
        DWORD r = 0;
        const DWORD want = n < CHUNK ? (DWORD)n : CHUNK;
        if (!b || !ReadFile(f, b, want, &r, NULL) || !r) {
            /* (the file shrank under us: the promised bytes still sent) */
            if (b) {
                memset(b, 0, want);
            }
            r = want;
        }
        ok = b && send_all(c->s, b, r);
        n -= r;
    }
    free(b);
    CloseHandle(f);
    return ok;
}

/* put <length> <offset> <path>: the bytes into <path>.part at offset (0 starts it
 * over); commit <path> puts the part in its place (fails while it runs) */
static bool cmd_put(Cl *c, Out *o, const char *a)
{
    unsigned long long n = 0, off = 0;
    int pos = 0;
    if (sscanf(a, "%llu %llu %n", &n, &off, &pos) < 2) {
        out_err(o, "put <length> <offset> <path>");
        return reply(c, o);
    }
    WCHAR p[MAX_PATH * 2], part[MAX_PATH * 2 + 8];
    wpath(a + pos, p);
    _snwprintf(part, MAX_PATH * 2 + 8, L"%ls.part", p);
    parent_dirs(part);
    HANDLE f = CreateFileW(part, GENERIC_WRITE, FILE_SHARE_READ, NULL, off ? OPEN_ALWAYS : CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    char *b = malloc(CHUNK);
    bool wrote = f != INVALID_HANDLE_VALUE && b;
    if (wrote && off) {
        LARGE_INTEGER at = { .QuadPart = (LONGLONG)off };
        wrote = SetFilePointerEx(f, at, NULL, FILE_BEGIN);
    }
    const DWORD err = wrote ? 0 : GetLastError();
    /* the bytes are read whatever happens: the connection stays in step */
    bool alive = true;
    uint64_t left = n;
    while (left) {
        const size_t k = left < CHUNK ? (size_t)left : CHUNK;
        if (!b || !cl_bytes(c, b, k)) {
            alive = false;
            break;
        }
        DWORD w;
        if (wrote && (!WriteFile(f, b, (DWORD)k, &w, NULL) || w != k)) {
            wrote = false;
        }
        left -= k;
    }
    free(b);
    if (f != INVALID_HANDLE_VALUE) {
        CloseHandle(f);
    }
    if (!alive) {
        return false;
    }
    if (!wrote) {
        SetLastError(err ? err : GetLastError());
        out_winerr(o, "not written");
    } else {
        out(o, "{\"ok\":true,\"written\":%llu}", n);
    }
    return reply(c, o);
}

static void cmd_commit(Out *o, const char *a)
{
    WCHAR p[MAX_PATH * 2], part[MAX_PATH * 2 + 8];
    wpath(a, p);
    _snwprintf(part, MAX_PATH * 2 + 8, L"%ls.part", p);
    if (!MoveFileExW(part, p, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
        out_winerr(o, "not put in place (the program running?)");
        return;
    }
    out(o, "{\"ok\":true}");
}

static void cmd_hash(Out *o, const char *a)
{
    WCHAR p[MAX_PATH * 2];
    wpath(a, p);
    char h[65];
    uint64_t size = 0;
    if (!file_sha256(p, h, &size)) {
        out(o, "{\"ok\":true,\"exists\":false}");
        return;
    }
    out(o, "{\"ok\":true,\"exists\":true,\"sha256\":\"%s\",\"size\":%llu}", h, (unsigned long long)size);
}

/* mv <from>|<to> */
static void cmd_mv(Out *o, char *a)
{
    char *bar = strchr(a, '|');
    if (!bar) {
        out_err(o, "mv <from>|<to>");
        return;
    }
    *bar = 0;
    WCHAR f[MAX_PATH * 2], t[MAX_PATH * 2];
    wpath(a, f);
    wpath(bar + 1, t);
    parent_dirs(t);
    if (!MoveFileExW(f, t, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
        out_winerr(o, "not moved");
        return;
    }
    out(o, "{\"ok\":true}");
}

/* ---- processes ------------------------------------------------------------------------------- */

static bool under_root(const WCHAR *path)
{
    const size_t n = wcslen(g.root);
    return !_wcsnicmp(path, g.root, n) && (path[n] == L'\\' || !path[n]);
}

static bool image_path(DWORD pid, WCHAR *o, DWORD cap)
{
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) {
        o[0] = 0;
        return false;
    }
    const BOOL ok = QueryFullProcessImageNameW(h, 0, o, &cap);
    CloseHandle(h);
    if (!ok) {
        o[0] = 0;
    }
    return ok;
}

/* the kids still noted, their ends seen */
static void kids_reap(void)
{
    EnterCriticalSection(&g.mu);
    for (unsigned i = 0; i < g.nkid;) {
        DWORD code;
        if (GetExitCodeProcess(g.kid[i].h, &code) && code != STILL_ACTIVE &&
            GetTickCount64() - g.kid[i].t0 > 600000) {
            CloseHandle(g.kid[i].h);    /* (an ended one kept ten minutes for its exit code) */
            g.kid[i] = g.kid[--g.nkid];
            continue;
        }
        i++;
    }
    LeaveCriticalSection(&g.mu);
}

static bool kids_running(void)
{
    bool any = false;
    EnterCriticalSection(&g.mu);
    for (unsigned i = 0; i < g.nkid && !any; i++) {
        any = WaitForSingleObject(g.kid[i].h, 0) == WAIT_TIMEOUT;
    }
    LeaveCriticalSection(&g.mu);
    return any;
}

static void env_add(WCHAR **blk, size_t *n, size_t *cap, const WCHAR *s)
{
    const size_t k = wcslen(s) + 1;
    if (*n + k + 1 > *cap) {
        *cap = (*n + k + 1) * 2;
        *blk = realloc(*blk, *cap * sizeof(WCHAR));
    }
    memcpy(*blk + *n, s, k * sizeof(WCHAR));
    *n += k;
}

/* run <length>, then that many bytes: NUL-separated cwd, command line, flags
 * (capture: its output to a file; hide: no window), then NAME=value variables
 * over this program's own environment */
static bool cmd_run(Cl *c, Out *o, const char *a)
{
    const unsigned long n = strtoul(a, NULL, 10);
    if (!n || n > (1u << 20)) {
        out_err(o, "run <length>");
        return reply(c, o);
    }
    char *pl = calloc(1, n + 2);
    if (!pl || !cl_bytes(c, pl, n)) {
        free(pl);
        return false;
    }
    const char *f[512];
    unsigned nf = 0;
    for (char *p = pl; p < pl + n && nf < 512; p += strlen(p) + 1) {
        f[nf++] = p;
    }
    if (nf < 3 || !f[1][0]) {
        free(pl);
        out_err(o, "run: cwd, command line, flags, variables");
        return reply(c, o);
    }
    const bool capture = strstr(f[2], "capture") != NULL, hide = strstr(f[2], "hide") != NULL;
    /* the environment: ours, less the names given, then theirs */
    WCHAR *blk = NULL;
    size_t bn = 0, bcap = 0;
    WCHAR *env = GetEnvironmentStringsW();
    for (WCHAR *e = env; *e; e += wcslen(e) + 1) {
        bool over = false;
        for (unsigned i = 3; i < nf && !over; i++) {
            const char *eq = strchr(f[i], '=');
            WCHAR nm[256];
            if (!eq || eq == f[i] || eq - f[i] >= 255) {
                continue;
            }
            char t[256];
            memcpy(t, f[i], (size_t)(eq - f[i]));
            t[eq - f[i]] = 0;
            u2w(t, nm, 256);
            const size_t k = wcslen(nm);
            over = !_wcsnicmp(e, nm, k) && e[k] == L'=';
        }
        if (!over) {
            env_add(&blk, &bn, &bcap, e);
        }
    }
    FreeEnvironmentStringsW(env);
    for (unsigned i = 3; i < nf; i++) {
        if (strchr(f[i], '=')) {
            WCHAR w[32768];
            u2w(f[i], w, 32768);
            env_add(&blk, &bn, &bcap, w);
        }
    }
    env_add(&blk, &bn, &bcap, L"");
    WCHAR cwd[MAX_PATH * 2], *cmd = malloc(65536 * sizeof(WCHAR));
    if (f[0][0]) {
        wpath(f[0], cwd);
    } else {
        _snwprintf(cwd, MAX_PATH * 2, L"%ls", g.root);
    }
    u2w(f[1], cmd, 65536);
    STARTUPINFOEXW si;
    memset(&si, 0, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    HANDLE hout = INVALID_HANDLE_VALUE, hin = INVALID_HANDLE_VALUE;
    WCHAR outp[MAX_PATH * 2] = L"";
    LPPROC_THREAD_ATTRIBUTE_LIST al = NULL;
    DWORD flags = CREATE_UNICODE_ENVIRONMENT | CREATE_NEW_PROCESS_GROUP;
    if (capture) {
        /* its output to devtmp\run_<ticks>.txt: those two handles alone inherited */
        SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
        _snwprintf(outp, MAX_PATH * 2, L"%ls\\devtmp\\run_%llu.txt", g.root, (unsigned long long)GetTickCount64());
        parent_dirs(outp);
        hout = CreateFileW(outp, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, &sa, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
        hin = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
        SIZE_T asz = 0;
        InitializeProcThreadAttributeList(NULL, 1, 0, &asz);
        al = malloc(asz);
        HANDLE inh[2] = { hout, hin };
        if (hout != INVALID_HANDLE_VALUE && hin != INVALID_HANDLE_VALUE && al &&
            InitializeProcThreadAttributeList(al, 1, 0, &asz) &&
            UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inh, sizeof(inh), NULL, NULL)) {
            si.lpAttributeList = al;
            si.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
            si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = hout;
            si.StartupInfo.hStdInput = hin;
            flags |= EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW;
        }
    }
    if (hide) {
        si.StartupInfo.dwFlags |= STARTF_USESHOWWINDOW;
        si.StartupInfo.wShowWindow = SW_HIDE;
        flags |= CREATE_NO_WINDOW;
    }
    PROCESS_INFORMATION pi;
    const BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, si.lpAttributeList != NULL, flags, blk, cwd,
                                   &si.StartupInfo, &pi);
    const DWORD err = GetLastError();
    if (al) {
        if (si.lpAttributeList) {
            DeleteProcThreadAttributeList(al);
        }
        free(al);
    }
    if (hout != INVALID_HANDLE_VALUE) {
        CloseHandle(hout);
    }
    if (hin != INVALID_HANDLE_VALUE) {
        CloseHandle(hin);
    }
    free(blk);
    if (!ok) {
        free(cmd);
        free(pl);
        SetLastError(err);
        out_winerr(o, "not started");
        return reply(c, o);
    }
    CloseHandle(pi.hThread);
    EnterCriticalSection(&g.mu);
    if (g.nkid < MAX_KIDS) {
        g.kid[g.nkid].pid = pi.dwProcessId;
        g.kid[g.nkid].h = pi.hProcess;
        g.kid[g.nkid].t0 = GetTickCount64();
        snprintf(g.kid[g.nkid].what, sizeof(g.kid[0].what), "%s", f[1]);
        g.nkid++;
    } else {
        CloseHandle(pi.hProcess);
    }
    LeaveCriticalSection(&g.mu);
    hlog("run %lu: %s", pi.dwProcessId, f[1]);
    out(o, "{\"ok\":true,\"pid\":%lu", pi.dwProcessId);
    if (outp[0]) {
        out(o, ",\"output\":");
        out_wstr(o, outp);
    }
    out(o, "}");
    free(cmd);
    free(pl);
    return reply(c, o);
}

/* wait <pid> <ms>: its end, and its exit code */
static void cmd_wait(Out *o, const char *a)
{
    unsigned long pid = 0, ms = 0;
    sscanf(a, "%lu %lu", &pid, &ms);
    HANDLE h = NULL;
    EnterCriticalSection(&g.mu);
    for (unsigned i = 0; i < g.nkid; i++) {
        if (g.kid[i].pid == pid) {
            DuplicateHandle(GetCurrentProcess(), g.kid[i].h, GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
        }
    }
    LeaveCriticalSection(&g.mu);
    if (!h) {
        h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    }
    if (!h) {
        out(o, "{\"ok\":true,\"exited\":true,\"code\":null}");
        return;
    }
    const bool done = WaitForSingleObject(h, ms) == WAIT_OBJECT_0;
    DWORD code = 0;
    GetExitCodeProcess(h, &code);
    CloseHandle(h);
    if (done) {
        out(o, "{\"ok\":true,\"exited\":true,\"code\":%lu,\"code_hex\":\"%08lx\"}", code, code);
    } else {
        out(o, "{\"ok\":true,\"exited\":false}");
    }
}

typedef struct Proc {
    DWORD pid, ppid;
    WCHAR exe[MAX_PATH];
} Proc;

static unsigned snapshot(Proc **ps)
{
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    unsigned n = 0, cap = 512;
    *ps = malloc(cap * sizeof(Proc));
    PROCESSENTRY32W e = { .dwSize = sizeof(e) };
    if (s != INVALID_HANDLE_VALUE && *ps && Process32FirstW(s, &e)) {
        do {
            if (n == cap) {
                Proc *np = realloc(*ps, (cap *= 2) * sizeof(Proc));
                if (!np) {
                    break;
                }
                *ps = np;
            }
            (*ps)[n].pid = e.th32ProcessID;
            (*ps)[n].ppid = e.th32ParentProcessID;
            _snwprintf((*ps)[n].exe, MAX_PATH, L"%ls", e.szExeFile);
            n++;
        } while (Process32NextW(s, &e));
    }
    if (s != INVALID_HANDLE_VALUE) {
        CloseHandle(s);
    }
    return n;
}

static bool terminate(DWORD pid)
{
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    const bool ok = h && TerminateProcess(h, 1);
    if (h) {
        CloseHandle(h);
    }
    return ok;
}

/* pid's children first, theirs before them */
static unsigned kill_tree(Proc *ps, unsigned n, DWORD pid, int depth)
{
    unsigned k = 0;
    for (unsigned i = 0; i < n && depth < 16; i++) {
        if (ps[i].ppid == pid && ps[i].pid != pid && ps[i].pid != GetCurrentProcessId()) {
            k += kill_tree(ps, n, ps[i].pid, depth + 1);
        }
    }
    return k + terminate(pid);
}

static void cmd_kill(Out *o, const char *a)
{
    unsigned long pid = 0;
    char tree[16] = "";
    sscanf(a, "%lu %15s", &pid, tree);
    if (!pid || pid == GetCurrentProcessId()) {
        out_err(o, "kill <pid> [tree]");
        return;
    }
    unsigned k;
    if (!strcmp(tree, "tree")) {
        Proc *ps;
        const unsigned n = snapshot(&ps);
        k = kill_tree(ps, n, pid, 0);
        free(ps);
    } else {
        k = terminate(pid);
    }
    hlog("kill %lu%s: %u", pid, tree[0] ? " (tree)" : "", k);
    out(o, "{\"ok\":true,\"killed\":%u}", k);
}

/* killall <image>: every process of that name run from under the root (none of
 * the machine's others: an installed xbased stays) */
static void cmd_killall(Out *o, const char *a)
{
    WCHAR img[MAX_PATH];
    u2w(a, img, MAX_PATH);
    Proc *ps;
    const unsigned n = snapshot(&ps);
    unsigned k = 0;
    for (unsigned i = 0; i < n; i++) {
        WCHAR path[MAX_PATH * 2];
        if (!_wcsicmp(ps[i].exe, img) && ps[i].pid != GetCurrentProcessId() && image_path(ps[i].pid, path, MAX_PATH * 2) &&
            under_root(path)) {
            k += terminate(ps[i].pid);
        }
    }
    free(ps);
    if (k) {
        hlog("killall %s: %u", a, k);
    }
    out(o, "{\"ok\":true,\"killed\":%u}", k);
}

/* procs [image]: the machine's processes (one image's, else all), and the ones run here */
static void cmd_procs(Out *o, const char *a)
{
    WCHAR img[MAX_PATH] = L"";
    u2w(a, img, MAX_PATH);
    Proc *ps;
    const unsigned n = snapshot(&ps);
    out(o, "{\"ok\":true,\"procs\":[");
    bool first = true;
    for (unsigned i = 0; i < n; i++) {
        if (img[0] && _wcsicmp(ps[i].exe, img)) {
            continue;
        }
        WCHAR path[MAX_PATH * 2];
        image_path(ps[i].pid, path, MAX_PATH * 2);
        PROCESS_MEMORY_COUNTERS_EX mc = { .cb = sizeof(mc) };
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, ps[i].pid);
        if (h) {
            GetProcessMemoryInfo(h, (PROCESS_MEMORY_COUNTERS *)&mc, sizeof(mc));
            CloseHandle(h);
        }
        out(o, "%s{\"pid\":%lu,\"ppid\":%lu,\"image\":", first ? "" : ",", ps[i].pid, ps[i].ppid);
        out_wstr(o, ps[i].exe);
        out(o, ",\"path\":");
        out_wstr(o, path);
        out(o, ",\"working_mb\":%.1f,\"private_mb\":%.1f,\"under_root\":%s}", mc.WorkingSetSize / 1048576.0,
            mc.PrivateUsage / 1048576.0, path[0] && under_root(path) ? "true" : "false");
        first = false;
    }
    free(ps);
    out(o, "],\"started_here\":[");
    kids_reap();
    EnterCriticalSection(&g.mu);
    for (unsigned i = 0; i < g.nkid; i++) {
        DWORD code = 0;
        GetExitCodeProcess(g.kid[i].h, &code);
        out(o, "%s{\"pid\":%lu,\"running\":%s,\"exit_code\":\"%08lx\",\"seconds\":%llu,\"what\":", i ? "," : "",
            g.kid[i].pid, code == STILL_ACTIVE ? "true" : "false", code == STILL_ACTIVE ? 0 : code,
            (unsigned long long)(GetTickCount64() - g.kid[i].t0) / 1000);
        out_str(o, g.kid[i].what);
        out(o, "}");
    }
    LeaveCriticalSection(&g.mu);
    out(o, "]}");
}

/* dump <pid> [full]: its minidump into dumps\ (a hang's, a live look) */
static void cmd_dump(Out *o, const char *a)
{
    typedef BOOL(WINAPI * MiniDumpWriteDump_t)(HANDLE, DWORD, HANDLE, DWORD, void *, void *, void *);
    unsigned long pid = 0;
    char full[16] = "";
    sscanf(a, "%lu %15s", &pid, full);
    HMODULE dh = LoadLibraryW(L"dbghelp.dll");
    MiniDumpWriteDump_t mdw = dh ? (MiniDumpWriteDump_t)(void *)GetProcAddress(dh, "MiniDumpWriteDump") : NULL;
    HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE, FALSE, pid);
    if (!mdw || !h) {
        out_winerr(o, "no dump (the process gone?)");
        if (h) {
            CloseHandle(h);
        }
        return;
    }
    WCHAR p[MAX_PATH * 2];
    _snwprintf(p, MAX_PATH * 2, L"%ls\\dumps\\live_%lu_%llu.dmp", g.root, pid, (unsigned long long)GetTickCount64());
    parent_dirs(p);
    HANDLE f = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    /* MiniDumpWithThreadInfo | WithUnloadedModules | WithIndirectlyReferencedMemory | ScanMemory, or FullMemory */
    const DWORD kind = 0x1000 | 0x20 | (strcmp(full, "full") ? 0x40 | 0x10 : 0x2);
    const bool ok = f != INVALID_HANDLE_VALUE && mdw(h, pid, f, kind, NULL, NULL, NULL);
    const DWORD err = GetLastError();
    if (f != INVALID_HANDLE_VALUE) {
        CloseHandle(f);
    }
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(p);
        SetLastError(err);
        out_winerr(o, "the dump failed");
        return;
    }
    hlog("dump %lu", pid);
    out(o, "{\"ok\":true,\"path\":");
    out_wstr(o, p);
    out(o, "}");
}

/* ---- the screen ------------------------------------------------------------------------------- */

typedef struct Find {
    DWORD pid[16];
    unsigned npid;
    HWND best;
    LONG area;
} Find;

static BOOL CALLBACK find_wnd(HWND w, LPARAM lp)
{
    Find *f = (Find *)lp;
    DWORD pid;
    GetWindowThreadProcessId(w, &pid);
    bool ours = false;
    for (unsigned i = 0; i < f->npid && !ours; i++) {
        ours = f->pid[i] == pid;
    }
    RECT r;
    if (ours && IsWindowVisible(w) && GetClientRect(w, &r)) {
        const LONG area = (r.right - r.left) * (r.bottom - r.top);
        if (area > f->area) {
            f->area = area;
            f->best = w;
        }
    }
    return TRUE;
}

/* screen <max width> [pid]: the main screen, or that process's window's inside
 * only (no desktop around it), as a BMP */
static bool cmd_screen(Cl *c, Out *o, const char *a)
{
    unsigned long mw = 0, pid = 0;
    sscanf(a, "%lu %lu", &mw, &pid);
    int x = 0, y = 0, w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    HWND wnd = NULL;
    if (pid) {
        /* its window, or its frame's: xbased's window belongs to a frame process of
         * its own (its child, or its parent after a restart into a state) */
        Find f = { { (DWORD)pid }, 1, NULL, 0 };
        Proc *ps;
        const unsigned n = snapshot(&ps);
        for (unsigned i = 0; i < n && f.npid < 16; i++) {
            if (ps[i].ppid == pid) {
                f.pid[f.npid++] = ps[i].pid;
            } else if (ps[i].pid == pid && ps[i].ppid != GetCurrentProcessId()) {
                f.pid[f.npid++] = ps[i].ppid;
            }
        }
        free(ps);
        EnumWindows(find_wnd, (LPARAM)&f);
        RECT r;
        POINT p0 = { 0, 0 };
        if (!f.best || !GetClientRect(f.best, &r) || !ClientToScreen(f.best, &p0) || r.right <= 0 || r.bottom <= 0) {
            out_err(o, "that process has no window shown");
            return reply(c, o);
        }
        x = p0.x;
        y = p0.y;
        w = r.right;
        h = r.bottom;
        wnd = f.best;
    }
    const int dw = mw && (int)mw < w ? (int)mw : w, dh = (int)((int64_t)h * dw / w);
    const int stride = (dw * 3 + 3) & ~3;
    const size_t bytes = (size_t)stride * (size_t)dh;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = dw;
    bi.bmiHeader.biHeight = dh;         /* (bottom-up, as a BMP file keeps it) */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 24;
    HDC sdc = GetDC(NULL), mdc = CreateCompatibleDC(sdc);
    void *bits = NULL;
    HBITMAP bm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    bool ok = bm && bits;
    if (ok) {
        HGDIOBJ old = SelectObject(mdc, bm);
        SetStretchBltMode(mdc, HALFTONE);
        SetBrushOrgEx(mdc, 0, 0, NULL);
        if (wnd) {
            /* the window drawn by itself, not the screen where it is: whatever covers it
             * (another program, the taskbar) stays out */
            HDC wdc = CreateCompatibleDC(sdc);
            HBITMAP wb = CreateCompatibleBitmap(sdc, w, h);
            HGDIOBJ o2 = wb ? SelectObject(wdc, wb) : NULL;
            ok = wb && PrintWindow(wnd, wdc, 1 | 2) &&     /* PW_CLIENTONLY | PW_RENDERFULLCONTENT */
                 StretchBlt(mdc, 0, 0, dw, dh, wdc, 0, 0, w, h, SRCCOPY);
            if (o2) {
                SelectObject(wdc, o2);
            }
            if (wb) {
                DeleteObject(wb);
            }
            DeleteDC(wdc);
        } else {
            ok = StretchBlt(mdc, 0, 0, dw, dh, sdc, x, y, w, h, SRCCOPY | CAPTUREBLT);
        }
        GdiFlush();
        SelectObject(mdc, old);
    }
    if (!ok) {
        out_winerr(o, "the screen not read (locked or asleep?)");
    } else {
        BITMAPFILEHEADER fh;
        memset(&fh, 0, sizeof(fh));
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof(fh) + sizeof(bi.bmiHeader);
        fh.bfSize = (DWORD)(fh.bfOffBits + bytes);
        out(o, "{\"ok\":true,\"length\":%lu,\"size\":[%d,%d],\"at\":[%d,%d]}", fh.bfSize, w, h, x, y);
    }
    bool sent = reply(c, o);
    if (ok && sent) {
        BITMAPFILEHEADER fh;
        memset(&fh, 0, sizeof(fh));
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof(fh) + sizeof(bi.bmiHeader);
        fh.bfSize = (DWORD)(fh.bfOffBits + bytes);
        sent = send_all(c->s, &fh, sizeof(fh)) && send_all(c->s, &bi.bmiHeader, sizeof(bi.bmiHeader)) &&
               send_all(c->s, bits, bytes);
    }
    if (bm) {
        DeleteObject(bm);
    }
    DeleteDC(mdc);
    ReleaseDC(NULL, sdc);
    return sent;
}

/* ---- the machine ------------------------------------------------------------------------------- */

static void reg_str(HKEY root, const char *key, const char *val, char *o, DWORD cap)
{
    o[0] = 0;
    if (RegGetValueA(root, key, val, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_RT_REG_MULTI_SZ, NULL, o, &cap)) {
        o[0] = 0;
    }
}

static const GUID k_iid_factory1 = { 0x770aae78, 0xf26f, 0x4dba, { 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87 } };
static const GUID k_iid_dxgidevice = { 0x54ec77fa, 0x1377, 0x44e6, { 0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c } };

static void out_gpus(Out *o)
{
    typedef HRESULT(WINAPI * CreateFactory1_t)(REFIID, void **);
    HMODULE dx = LoadLibraryW(L"dxgi.dll");
    CreateFactory1_t cf = dx ? (CreateFactory1_t)(void *)GetProcAddress(dx, "CreateDXGIFactory1") : NULL;
    IDXGIFactory1 *f = NULL;
    out(o, "\"gpus\":[");
    if (cf && SUCCEEDED(cf(&k_iid_factory1, (void **)&f))) {
        IDXGIAdapter1 *ad;
        for (UINT i = 0; IDXGIFactory1_EnumAdapters1(f, i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d;
            if (SUCCEEDED(IDXGIAdapter1_GetDesc1(ad, &d))) {
                LARGE_INTEGER v = { 0 };
                IDXGIAdapter1_CheckInterfaceSupport(ad, &k_iid_dxgidevice, &v);
                out(o, "%s{\"name\":", i ? "," : "");
                out_wstr(o, d.Description);
                out(o, ",\"vendor\":\"%04x\",\"device\":\"%04x\",\"vram_mb\":%llu,\"shared_mb\":%llu,"
                       "\"software\":%s,\"umd_version\":\"%u.%u.%u.%u\"}",
                    d.VendorId, d.DeviceId, (unsigned long long)d.DedicatedVideoMemory >> 20,
                    (unsigned long long)d.SharedSystemMemory >> 20, d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE ? "true" : "false",
                    HIWORD(v.HighPart), LOWORD(v.HighPart), HIWORD(v.LowPart), LOWORD(v.LowPart));
            }
            IDXGIAdapter1_Release(ad);
        }
        IDXGIFactory1_Release(f);
    }
    out(o, "],\"display_drivers\":[");
    /* the display class's drivers: AMD's software version beside the driver's */
    bool first = true;
    for (int i = 0; i < 16; i++) {
        char key[160], desc[256], ver[64], date[64], radeon[64], prov[128];
        snprintf(key, sizeof(key), "SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}\\%04d", i);
        reg_str(HKEY_LOCAL_MACHINE, key, "DriverDesc", desc, sizeof(desc));
        if (!desc[0]) {
            continue;
        }
        reg_str(HKEY_LOCAL_MACHINE, key, "DriverVersion", ver, sizeof(ver));
        reg_str(HKEY_LOCAL_MACHINE, key, "DriverDate", date, sizeof(date));
        reg_str(HKEY_LOCAL_MACHINE, key, "RadeonSoftwareVersion", radeon, sizeof(radeon));
        reg_str(HKEY_LOCAL_MACHINE, key, "ProviderName", prov, sizeof(prov));
        out(o, "%s{\"name\":", first ? "" : ",");
        out_str(o, desc);
        out(o, ",\"version\":");
        out_str(o, ver);
        out(o, ",\"date\":");
        out_str(o, date);
        out(o, ",\"provider\":");
        out_str(o, prov);
        if (radeon[0]) {
            out(o, ",\"radeon_software\":");
            out_str(o, radeon);
        }
        out(o, "}");
        first = false;
    }
    out(o, "]");
}

static void cmd_info(Out *o)
{
    typedef LONG(WINAPI * RtlGetVersion_t)(OSVERSIONINFOW *);
    OSVERSIONINFOW ov = { .dwOSVersionInfoSize = sizeof(ov) };
    RtlGetVersion_t rgv = (RtlGetVersion_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    if (rgv) {
        rgv(&ov);
    }
    char cpu[256], disp[64], prod[128];
    reg_str(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString", cpu,
            sizeof(cpu));
    for (size_t k = strlen(cpu); k && cpu[k - 1] == ' '; k--) {
        cpu[k - 1] = 0;
    }
    reg_str(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "DisplayVersion", disp, sizeof(disp));
    reg_str(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "ProductName", prod, sizeof(prod));
    MEMORYSTATUSEX ms = { .dwLength = sizeof(ms) };
    GlobalMemoryStatusEx(&ms);
    SYSTEM_POWER_STATUS ps;
    GetSystemPowerStatus(&ps);
    ULARGE_INTEGER fr = { 0 };
    GetDiskFreeSpaceExW(g.root, &fr, NULL, NULL);
    DEVMODEW dm = { .dmSize = sizeof(dm) };
    EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm);
    out(o, "{\"ok\":true,\"host\":");
    out_str(o, g.name);
    out(o, ",\"devhost\":\"%s\",\"root\":", XBASED_VERSION);
    out_str(o, g.root8);
    out(o, ",\"os\":");
    out_str(o, prod);
    out(o, ",\"os_version\":\"%lu.%lu.%lu\",\"os_release\":", ov.dwMajorVersion, ov.dwMinorVersion, ov.dwBuildNumber);
    out_str(o, disp);
    out(o, ",\"cpu\":");
    out_str(o, cpu);
    out(o, ",\"cores\":%lu,\"ram_mb\":%llu,\"ram_free_mb\":%llu,\"disk_free_gb\":%.1f,", GetActiveProcessorCount(ALL_PROCESSOR_GROUPS),
        (unsigned long long)ms.ullTotalPhys >> 20, (unsigned long long)ms.ullAvailPhys >> 20, fr.QuadPart / 1073741824.0);
    out(o, "\"power\":{\"ac\":%s,\"battery_pct\":%d},\"display\":{\"width\":%lu,\"height\":%lu,\"hz\":%lu},",
        ps.ACLineStatus == 1 ? "true" : ps.ACLineStatus == 0 ? "false" : "null",
        ps.BatteryLifePercent == 255 ? -1 : ps.BatteryLifePercent, dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency);
    out_gpus(o);
    out(o, ",\"addresses\":[");
    ULONG sz = 16384;
    IP_ADAPTER_ADDRESSES *aa = malloc(sz);
    if (aa && GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                   NULL, aa, &sz) == NO_ERROR) {
        bool first = true;
        for (IP_ADAPTER_ADDRESSES *p = aa; p; p = p->Next) {
            if (p->OperStatus != IfOperStatusUp || p->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
                continue;
            }
            for (IP_ADAPTER_UNICAST_ADDRESS *u = p->FirstUnicastAddress; u; u = u->Next) {
                char ip[64];
                const struct sockaddr_in *sa = (const struct sockaddr_in *)u->Address.lpSockaddr;
                inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof(ip));
                out(o, "%s{\"ip\":\"%s\",\"adapter\":", first ? "" : ",", ip);
                out_wstr(o, p->FriendlyName);
                out(o, "}");
                first = false;
            }
        }
    }
    free(aa);
    out(o, "],\"clients\":%ld,\"uptime_s\":%llu}", g.clients, (unsigned long long)GetTickCount64() / 1000);
}

static uint64_t ft64(FILETIME t)
{
    return ((uint64_t)t.dwHighDateTime << 32) | t.dwLowDateTime;
}

/* perf <ms>: the machine's CPU and memory, the GPU's 3D engine (all and by
 * process), and the processes run from the root, over that time */
static void cmd_perf(Out *o, const char *a)
{
    unsigned long ms = strtoul(a, NULL, 10);
    ms = ms < 200 ? 1000 : ms > 10000 ? 10000 : ms;
    FILETIME i0, k0, u0, i1, k1, u1;
    GetSystemTimes(&i0, &k0, &u0);
    /* ours: the processes from under the root, their CPU times */
    Proc *ps;
    const unsigned n = snapshot(&ps);
    struct {
        DWORD pid;
        HANDLE h;
        uint64_t t0;
        WCHAR exe[MAX_PATH];
    } mine[16];
    unsigned nm = 0;
    for (unsigned i = 0; i < n && nm < 16; i++) {
        WCHAR path[MAX_PATH * 2];
        if (ps[i].pid != GetCurrentProcessId() && image_path(ps[i].pid, path, MAX_PATH * 2) && under_root(path)) {
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, ps[i].pid);
            FILETIME c, e, kk, uu;
            if (h && GetProcessTimes(h, &c, &e, &kk, &uu)) {
                mine[nm].pid = ps[i].pid;
                mine[nm].h = h;
                mine[nm].t0 = ft64(kk) + ft64(uu);
                _snwprintf(mine[nm].exe, MAX_PATH, L"%ls", ps[i].exe);
                nm++;
            } else if (h) {
                CloseHandle(h);
            }
        }
    }
    free(ps);
    PDH_HQUERY q = NULL;
    PDH_HCOUNTER c3d = NULL, cmem = NULL;
    const bool pdh = PdhOpenQueryW(NULL, 0, &q) == ERROR_SUCCESS;
    if (pdh) {
        PdhAddEnglishCounterW(q, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &c3d);
        PdhAddEnglishCounterW(q, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &cmem);
        PdhCollectQueryData(q);
    }
    Sleep(ms);
    if (pdh) {
        PdhCollectQueryData(q);
    }
    GetSystemTimes(&i1, &k1, &u1);
    const uint64_t idle = ft64(i1) - ft64(i0), all = ft64(k1) - ft64(k0) + ft64(u1) - ft64(u0);
    MEMORYSTATUSEX mst = { .dwLength = sizeof(mst) };
    GlobalMemoryStatusEx(&mst);
    out(o, "{\"ok\":true,\"ms\":%lu,\"cpu_pct\":%.1f,\"ram_used_pct\":%lu,\"ram_free_mb\":%llu", ms,
        all ? 100.0 * (double)(all - idle) / (double)all : 0.0, mst.dwMemoryLoad, (unsigned long long)mst.ullAvailPhys >> 20);
    /* the 3D engine: summed by process (pid_<n>_luid_..._engtype_3D) */
    struct {
        DWORD pid;
        double v;
    } by[64];
    unsigned nb = 0;
    double total = 0;
    DWORD sz = 0, cnt = 0;
    if (c3d && PdhGetFormattedCounterArrayW(c3d, PDH_FMT_DOUBLE, &sz, &cnt, NULL) == (PDH_STATUS)PDH_MORE_DATA) {
        PDH_FMT_COUNTERVALUE_ITEM_W *it = malloc(sz);
        if (it && PdhGetFormattedCounterArrayW(c3d, PDH_FMT_DOUBLE, &sz, &cnt, it) == ERROR_SUCCESS) {
            for (DWORD i = 0; i < cnt; i++) {
                const double v = it[i].FmtValue.doubleValue;
                const DWORD pid = wcsncmp(it[i].szName, L"pid_", 4) ? 0 : (DWORD)wcstoul(it[i].szName + 4, NULL, 10);
                total += v;
                unsigned j = 0;
                while (j < nb && by[j].pid != pid) {
                    j++;
                }
                if (j == nb && nb < 64) {
                    by[nb].pid = pid;
                    by[nb].v = 0;
                    nb++;
                }
                if (j < nb) {
                    by[j].v += v;
                }
            }
        }
        free(it);
    }
    out(o, ",\"gpu_3d_pct\":%.1f,\"gpu_3d_by_pid\":{", total > 100 ? 100.0 : total);
    bool first = true;
    for (unsigned j = 0; j < nb; j++) {
        if (by[j].v >= 0.5) {
            out(o, "%s\"%lu\":%.1f", first ? "" : ",", by[j].pid, by[j].v);
            first = false;
        }
    }
    out(o, "},\"gpu_dedicated_mb\":[");
    sz = cnt = 0;
    if (cmem && PdhGetFormattedCounterArrayW(cmem, PDH_FMT_LARGE, &sz, &cnt, NULL) == (PDH_STATUS)PDH_MORE_DATA) {
        PDH_FMT_COUNTERVALUE_ITEM_W *it = malloc(sz);
        if (it && PdhGetFormattedCounterArrayW(cmem, PDH_FMT_LARGE, &sz, &cnt, it) == ERROR_SUCCESS) {
            for (DWORD i = 0; i < cnt; i++) {
                out(o, "%s%lld", i ? "," : "", (long long)(it[i].FmtValue.largeValue >> 20));
            }
        }
        free(it);
    }
    out(o, "]");
    if (pdh) {
        PdhCloseQuery(q);
    }
    out(o, ",\"ours\":[");
    for (unsigned i = 0; i < nm; i++) {
        FILETIME c, e, kk, uu;
        PROCESS_MEMORY_COUNTERS_EX mc = { .cb = sizeof(mc) };
        GetProcessTimes(mine[i].h, &c, &e, &kk, &uu);
        GetProcessMemoryInfo(mine[i].h, (PROCESS_MEMORY_COUNTERS *)&mc, sizeof(mc));
        const double cpu = 100.0 * (double)(ft64(kk) + ft64(uu) - mine[i].t0) / ((double)ms * 10000.0);
        out(o, "%s{\"pid\":%lu,\"image\":", i ? "," : "", mine[i].pid);
        out_wstr(o, mine[i].exe);
        out(o, ",\"cpu_pct_of_one_core\":%.1f,\"working_mb\":%.1f,\"private_mb\":%.1f}", cpu,
            mc.WorkingSetSize / 1048576.0, mc.PrivateUsage / 1048576.0);
        CloseHandle(mine[i].h);
    }
    out(o, "]}");
}

/* ---- the tunnel: this connection carried to a local port (a game's dev control) -------------- */

static void tunnel(Cl *c, int port)
{
    SOCKET t = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    SetHandleInformation((HANDLE)t, HANDLE_FLAG_INHERIT, 0);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((u_short)port);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Out o = { malloc(256), 0, 256 };
    if (t == INVALID_SOCKET || connect(t, (struct sockaddr *)&sa, sizeof(sa))) {
        out_err(&o, "nothing listening on that port (the game not started yet?)");
        reply(c, &o);
        free(o.p);
        if (t != INVALID_SOCKET) {
            closesocket(t);
        }
        return;
    }
    out(&o, "{\"ok\":true,\"tunnel\":%d}", port);
    reply(c, &o);
    free(o.p);
    const int one = 1;
    setsockopt(t, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    if (c->have && !send_all(t, c->buf, c->have)) {
        closesocket(t);
        return;
    }
    c->have = 0;
    char *b = malloc(CHUNK);
    for (bool open = b != NULL; open;) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(c->s, &rd);
        FD_SET(t, &rd);
        if (select(0, &rd, NULL, NULL, NULL) <= 0) {
            break;
        }
        for (int k = 0; k < 2 && open; k++) {
            const SOCKET from = k ? t : c->s, to = k ? c->s : t;
            if (FD_ISSET(from, &rd)) {
                const int r = recv(from, b, CHUNK, 0);
                open = r > 0 && send_all(to, b, (size_t)r);
            }
        }
    }
    free(b);
    closesocket(t);
}

/* ---- itself: put in place again, started again ------------------------------------------------- */

static bool restart_self(const WCHAR *newexe, char *why, size_t cap)
{
    WCHAR me[MAX_PATH], old[MAX_PATH + 8], cmd[MAX_PATH * 2];
    GetModuleFileNameW(NULL, me, MAX_PATH);
    if (newexe) {
        _snwprintf(old, MAX_PATH + 8, L"%ls.old", me);
        DeleteFileW(old);
        if (!MoveFileExW(me, old, MOVEFILE_REPLACE_EXISTING)) {
            snprintf(why, cap, "itself not moved aside (%lu)", GetLastError());
            return false;
        }
        if (!MoveFileExW(newexe, me, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
            snprintf(why, cap, "the new one not put in place (%lu)", GetLastError());
            MoveFileExW(old, me, MOVEFILE_REPLACE_EXISTING);
            return false;
        }
    }
    _snwprintf(cmd, MAX_PATH * 2, L"\"%ls\" --after %lu", me, GetCurrentProcessId());
    STARTUPINFOW si = { .cb = sizeof(si) };
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, g.root, &si, &pi)) {
        snprintf(why, cap, "not started again (%lu)", GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

/* ---- a client ------------------------------------------------------------------------------------ */

static void command(Cl *c, char *line, Out *o, bool *close)
{
    if (!strcmp(line, "ping")) {
        out(o, "{\"ok\":true,\"pong\":true}");
    } else if (!strcmp(line, "info")) {
        cmd_info(o);
    } else if (!strncmp(line, "ls ", 3) || !strcmp(line, "ls")) {
        cmd_ls(o, line[2] ? line + 3 : "");
    } else if (!strncmp(line, "stat ", 5)) {
        cmd_stat(o, line + 5);
    } else if (!strncmp(line, "commit ", 7)) {
        cmd_commit(o, line + 7);
    } else if (!strncmp(line, "mkdir ", 6)) {
        WCHAR p[MAX_PATH * 2];
        wpath(line + 6, p);
        if (mkdirs(p)) {
            out(o, "{\"ok\":true}");
        } else {
            out_winerr(o, "not made");
        }
    } else if (!strncmp(line, "rm ", 3)) {
        WCHAR p[MAX_PATH * 2];
        wpath(line + 3, p);
        if (wcslen(p) <= 3 || !_wcsicmp(p, g.root)) {
            out_err(o, "not that");
        } else if (rm_tree(p) || GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES) {
            out(o, "{\"ok\":true}");
        } else {
            out_winerr(o, "not removed");
        }
    } else if (!strncmp(line, "mv ", 3)) {
        cmd_mv(o, line + 3);
    } else if (!strncmp(line, "hash ", 5)) {
        cmd_hash(o, line + 5);
    } else if (!strncmp(line, "wait ", 5)) {
        cmd_wait(o, line + 5);
    } else if (!strncmp(line, "kill ", 5)) {
        cmd_kill(o, line + 5);
    } else if (!strncmp(line, "killall ", 8)) {
        cmd_killall(o, line + 8);
    } else if (!strncmp(line, "procs", 5)) {
        cmd_procs(o, line[5] ? line + 6 : "");
    } else if (!strncmp(line, "dump ", 5)) {
        cmd_dump(o, line + 5);
    } else if (!strncmp(line, "perf", 4)) {
        cmd_perf(o, line[4] ? line + 5 : "1000");
    } else if (!strncmp(line, "awake ", 6)) {
        const unsigned long min = strtoul(line + 6, NULL, 10);
        g.awake_until = min ? GetTickCount64() + min * 60000ULL : 0;
        SetThreadExecutionState(ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
        out(o, "{\"ok\":true,\"minutes\":%lu}", min);
    } else if (!strncmp(line, "update ", 7) || !strcmp(line, "restart")) {
        WCHAR p[MAX_PATH * 2];
        char why[256] = "";
        if (line[0] == 'u') {
            wpath(line + 7, p);
        }
        if (restart_self(line[0] == 'u' ? p : NULL, why, sizeof(why))) {
            hlog("%s: started again", line[0] == 'u' ? "update" : "restart");
            out(o, "{\"ok\":true,\"restarting\":true}");
            PostMessageW(g.wnd, WM_CLOSE, 0, 0);
            *close = true;
        } else {
            out_err(o, why);
        }
    } else if (!strcmp(line, "quit")) {
        hlog("quit (asked by %s)", c->ip);
        out(o, "{\"ok\":true}");
        PostMessageW(g.wnd, WM_CLOSE, 0, 0);
        *close = true;
    } else {
        out_err(o, "unknown command");
    }
}

static DWORD WINAPI client_main(LPVOID arg)
{
    Cl *c = arg;
    Out o = { malloc(1 << 16), 0, 1 << 16 };
    char *line = malloc(8192);
    uint8_t nonce[16];
    char nhex[33], want[65];
    BCryptGenRandom(NULL, nonce, sizeof(nonce), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    hex(nonce, 16, nhex);
    uint8_t md[32];
    sha256(g.token, (ULONG)strlen(g.token), nhex, 32, md);
    hex(md, 32, want);
    out(&o, "{\"ok\":true,\"hello\":\"xbased-devhost\",\"v\":1,\"host\":");
    out_str(&o, g.name);
    out(&o, ",\"nonce\":\"%s\"}", nhex);
    bool authed = false, open = o.p && line && reply(c, &o);
    while (open && cl_line(c, line, 8192)) {
        o.n = 0;
        if (!authed) {
            /* (compared whole, whatever differs: no timing to read) */
            unsigned diff = strncmp(line, "auth ", 5) || strlen(line) != 69;
            for (int i = 0; i < 64 && !diff; i++) {
                diff |= (unsigned)(line[5 + i] ^ want[i]);
            }
            authed = !diff;
            if (!authed) {
                hlog("refused %s (wrong token)", c->ip);
                Sleep(1000);
                out_err(&o, "auth");
                reply(c, &o);
                break;
            }
            InterlockedIncrement(&g.clients);
            hlog("client %s", c->ip);
            out(&o, "{\"ok\":true}");
            open = reply(c, &o);
            continue;
        }
        if (!strncmp(line, "get ", 4)) {
            open = cmd_get(c, &o, line + 4);
        } else if (!strncmp(line, "put ", 4)) {
            open = cmd_put(c, &o, line + 4);
        } else if (!strncmp(line, "run ", 4)) {
            open = cmd_run(c, &o, line + 4);
        } else if (!strncmp(line, "screen", 6)) {
            open = cmd_screen(c, &o, line[6] ? line + 7 : "0");
        } else if (!strncmp(line, "tunnel ", 7)) {
            tunnel(c, atoi(line + 7));
            open = false;
        } else {
            bool close = false;
            command(c, line, &o, &close);
            open = reply(c, &o) && !close;
        }
    }
    if (authed) {
        InterlockedDecrement(&g.clients);
    }
    closesocket(c->s);
    free(line);
    free(o.p);
    free(c);
    return 0;
}

/* ---- the network --------------------------------------------------------------------------------- */

static SOCKET g_ls = INVALID_SOCKET, g_us = INVALID_SOCKET;

static DWORD WINAPI server_main(void *arg)
{
    (void)arg;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((u_short)g.port);
    sa.sin_addr.s_addr = htonl(g.local ? INADDR_LOOPBACK : INADDR_ANY);
    /* (started again: the one before lets go of the port as it leaves) */
    for (int tries = 0; tries < 120; tries++) {
        g_ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (g_ls != INVALID_SOCKET && !bind(g_ls, (struct sockaddr *)&sa, sizeof(sa)) && !listen(g_ls, 8)) {
            break;
        }
        if (g_ls != INVALID_SOCKET) {
            closesocket(g_ls);
            g_ls = INVALID_SOCKET;
        }
        Sleep(250);
    }
    if (g_ls == INVALID_SOCKET) {
        hlog("port %d not taken (%d)", g.port, WSAGetLastError());
        return 0;
    }
    SetHandleInformation((HANDLE)g_ls, HANDLE_FLAG_INHERIT, 0);
    hlog("listening on port %d%s", g.port, g.local ? " (127.0.0.1 only)" : "");
    for (;;) {
        struct sockaddr_in from;
        int fl = sizeof(from);
        SOCKET s = accept(g_ls, (struct sockaddr *)&from, &fl);
        if (s == INVALID_SOCKET) {
            if (WSAGetLastError() == WSAENOTSOCK || WSAGetLastError() == WSAEINTR) {
                break;                  /* (closed: leaving) */
            }
            Sleep(50);
            continue;
        }
        SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
        const int one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
        Cl *c = calloc(1, sizeof(Cl));
        if (!c) {
            closesocket(s);
            continue;
        }
        c->s = s;
        inet_ntop(AF_INET, &from.sin_addr, c->ip, sizeof(c->ip));
        CloseHandle(CreateThread(NULL, 0, client_main, c, 0, NULL));
    }
    return 0;
}

/* who is here: "xbased-devhost?" answered with the name, the port, the version */
static DWORD WINAPI finder_main(void *arg)
{
    (void)arg;
    g_us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((u_short)g.port);
    sa.sin_addr.s_addr = htonl(g.local ? INADDR_LOOPBACK : INADDR_ANY);
    if (g_us == INVALID_SOCKET || bind(g_us, (struct sockaddr *)&sa, sizeof(sa))) {
        hlog("finder: UDP port %d not taken (%d)", g.port, WSAGetLastError());
        return 0;
    }
    SetHandleInformation((HANDLE)g_us, HANDLE_FLAG_INHERIT, 0);
    for (;;) {
        char b[64];
        struct sockaddr_in from;
        int fl = sizeof(from);
        const int r = recvfrom(g_us, b, sizeof(b) - 1, 0, (struct sockaddr *)&from, &fl);
        if (r < 0) {
            if (WSAGetLastError() == WSAENOTSOCK || WSAGetLastError() == WSAEINTR) {
                break;
            }
            continue;
        }
        b[r] = 0;
        if (!strcmp(b, "xbased-devhost?")) {
            char a[400];
            const int n = snprintf(a, sizeof(a), "xbased-devhost %s %d %s", g.name, g.port, XBASED_VERSION);
            sendto(g_us, a, n, 0, (struct sockaddr *)&from, fl);
        }
    }
    return 0;
}

/* ---- the tray: it runs, where, and a way out ------------------------------------------------------- */

static void show_info(void)
{
    WCHAR msg[2048];
    int n = _snwprintf(msg, 2048, L"xbased dev host %hs\n\nPort %d (TCP and UDP)\nFolder %ls\nConnected now: %ld\n\nAddresses:",
                       XBASED_VERSION, g.port, g.root, g.clients);
    ULONG sz = 16384;
    IP_ADAPTER_ADDRESSES *aa = malloc(sz);
    if (aa && GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST, NULL, aa, &sz) == NO_ERROR) {
        for (IP_ADAPTER_ADDRESSES *p = aa; p && n < 1900; p = p->Next) {
            if (p->OperStatus != IfOperStatusUp || p->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
                continue;
            }
            for (IP_ADAPTER_UNICAST_ADDRESS *u = p->FirstUnicastAddress; u && n < 1900; u = u->Next) {
                char ip[64];
                inet_ntop(AF_INET, &((struct sockaddr_in *)u->Address.lpSockaddr)->sin_addr, ip, sizeof(ip));
                n += _snwprintf(msg + n, 2048 - n, L"\n  %hs  (%ls)", ip, p->FriendlyName);
            }
        }
    }
    free(aa);
    MessageBoxW(NULL, msg, L"xbased dev host", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
}

static LRESULT CALLBACK wnd_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    static UINT taskbar_created;
    if (!taskbar_created) {
        taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    }
    if (m == taskbar_created) {
        Shell_NotifyIconW(NIM_ADD, &g.tray);
        return 0;
    }
    switch (m) {
    case WM_TIMER:
        /* awake while used: a client signed in, a program of ours running, or asked */
        kids_reap();
        if (g.clients > 0 || kids_running() || GetTickCount64() < g.awake_until) {
            SetThreadExecutionState(ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
        }
        return 0;
    case WM_TRAY:
        if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_LBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU) {
            HMENU mn = CreatePopupMenu();
            AppendMenuW(mn, MF_STRING, 1, L"Where to reach it");
            AppendMenuW(mn, MF_STRING, 2, L"Open its folder");
            AppendMenuW(mn, MF_SEPARATOR, 0, NULL);
            AppendMenuW(mn, MF_STRING, 3, L"Quit the dev host");
            POINT p;
            GetCursorPos(&p);
            SetForegroundWindow(w);
            const int k = TrackPopupMenu(mn, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, w, NULL);
            DestroyMenu(mn);
            if (k == 1) {
                show_info();
            } else if (k == 2) {
                ShellExecuteW(NULL, L"explore", g.root, NULL, NULL, SW_SHOWNORMAL);
            } else if (k == 3) {
                hlog("quit from the tray");
                PostMessageW(w, WM_CLOSE, 0, 0);
            }
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(w);
        return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g.tray);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

/* ---- the start ----------------------------------------------------------------------------------- */

static void load_ini(void)
{
    WCHAR p[MAX_PATH * 2];
    _snwprintf(p, MAX_PATH * 2, L"%ls\\devhost.ini", g.root);
    FILE *f = _wfopen(p, L"rb");
    char line[512];
    while (f && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "port=", 5)) {
            g.port = atoi(line + 5);
        } else if (!strncmp(line, "token=", 6)) {
            snprintf(g.token, sizeof(g.token), "%s", line + 6);
        } else if (!strncmp(line, "bind=", 5)) {
            g.local = !strcmp(line + 5, "local");
        }
    }
    if (f) {
        fclose(f);
    }
    if (!g.port) {
        g.port = HOST_PORT;
    }
    if (strlen(g.token) < 16) {
        /* none yet: one made, kept, and shown once (the tools need it) */
        uint8_t r[16];
        BCryptGenRandom(NULL, r, sizeof(r), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        hex(r, 16, g.token);
        f = _wfopen(p, L"wb");
        if (f) {
            fprintf(f, "port=%d\r\ntoken=%s\r\n", g.port, g.token);
            fclose(f);
        }
        WCHAR msg[512];
        _snwprintf(msg, 512, L"A new token was made for this machine (devhost.ini in %ls):\n\n%hs\n\n"
                             L"The dev tools need it to connect.", g.root, g.token);
        MessageBoxW(NULL, msg, L"xbased dev host", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
    }
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show)
{
    (void)prev;
    (void)show;
    /* the screen's real pixels, whatever the scaling */
    typedef BOOL(WINAPI * SetDpiCtx_t)(HANDLE);
    SetDpiCtx_t sdc = (SetDpiCtx_t)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext");
    if (sdc) {
        sdc((HANDLE)-4);                /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */
    }
    InitializeCriticalSection(&g.mu);
    g.log = INVALID_HANDLE_VALUE;
    WCHAR me[MAX_PATH];
    GetModuleFileNameW(NULL, me, MAX_PATH);
    _snwprintf(g.root, MAX_PATH, L"%ls", me);
    WCHAR *sl = wcsrchr(g.root, L'\\');
    if (sl) {
        *sl = 0;
    }
    /* --after <pid>: an update's or a restart's: the one before has left first */
    const WCHAR *af = wcsstr(cmdline, L"--after ");
    if (af) {
        HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, wcstoul(af + 8, NULL, 10));
        if (h) {
            WaitForSingleObject(h, 20000);
            CloseHandle(h);
        }
        WCHAR old[MAX_PATH + 8];
        _snwprintf(old, MAX_PATH + 8, L"%ls.old", me);
        DeleteFileW(old);
    }
    HANDLE one = CreateMutexW(NULL, TRUE, L"Local\\xbased-devhost");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(one);
        return 0;                       /* (one runs already) */
    }
    w2u(g.root, g.root8, sizeof(g.root8));
    WCHAR lp[MAX_PATH * 2], lold[MAX_PATH * 2];
    _snwprintf(lp, MAX_PATH * 2, L"%ls\\devhost.log", g.root);
    _snwprintf(lold, MAX_PATH * 2, L"%ls\\devhost.old.log", g.root);
    WIN32_FILE_ATTRIBUTE_DATA ad;
    if (GetFileAttributesExW(lp, GetFileExInfoStandard, &ad) && ad.nFileSizeLow > (2u << 20)) {
        MoveFileExW(lp, lold, MOVEFILE_REPLACE_EXISTING);
    }
    g.log = CreateFileW(lp, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD nl = sizeof(g.name);
    if (!GetComputerNameExA(ComputerNameDnsHostname, g.name, &nl)) {
        snprintf(g.name, sizeof(g.name), "?");
    }
    load_ini();
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    hlog("xbased dev host %s on %s, folder %s, port %d", XBASED_VERSION, g.name, g.root8, g.port);
    WNDCLASSW wc = { .lpfnWndProc = wnd_proc, .hInstance = inst, .lpszClassName = L"xbased-devhost" };
    RegisterClassW(&wc);
    g.wnd = CreateWindowW(L"xbased-devhost", L"xbased dev host", 0, 0, 0, 0, 0, NULL, NULL, inst, NULL);
    g.tray.cbSize = sizeof(g.tray);
    g.tray.hWnd = g.wnd;
    g.tray.uID = 1;
    g.tray.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    g.tray.uCallbackMessage = WM_TRAY;
    g.tray.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    _snwprintf(g.tray.szTip, 128, L"xbased dev host (port %d)", g.port);
    Shell_NotifyIconW(NIM_ADD, &g.tray);
    SetTimer(g.wnd, 1, 20000, NULL);
    CloseHandle(CreateThread(NULL, 0, server_main, NULL, 0, NULL));
    CloseHandle(CreateThread(NULL, 0, finder_main, NULL, 0, NULL));
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    /* leaving: the ports let go at once (a restart takes them next) */
    if (g_ls != INVALID_SOCKET) {
        closesocket(g_ls);
    }
    if (g_us != INVALID_SOCKET) {
        closesocket(g_us);
    }
    hlog("left");
    ReleaseMutex(one);
    CloseHandle(one);
    Sleep(200);
    return 0;
}
