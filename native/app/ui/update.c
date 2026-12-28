/*
 * xbased front end — xbased's updates (update.h).
 *
 * The latest release comes from GitHub's API through curl, as the box art
 * does (library.c): Windows 10 and 11 ship it, and Linux distributions do.
 * Windows' package is a zip of the portable folder: unpacked with the
 * system's tar into the folder, each file replacing its old copy. The
 * running executable can't be overwritten there, but it can be renamed:
 * it moves aside (UPD_OLD) and goes at the next start. The settings,
 * saves, states and hard disk aren't in the package: they stay as they
 * are. On Linux the AppImage file is replaced (the running one keeps its
 * mount). Then the new version starts and this one quits.
 */
#include "native/app/ui/update.h"
#include "native/app/ui/config.h"
#include "native/core/nc.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/stat.h>
#endif

#define REPO "crazyriddler/xbased"
#define API "https://api.github.com/repos/" REPO "/releases/latest"
#define UPD_OLD ".xbased-old"
#if defined(XBASED_UWP)
#define ASSET_SUFFIX "-xbox-x64.appx"     /* (installed from a PC, the Device Portal's) */
#elif defined(_WIN32) && defined(__aarch64__)
#define ASSET_SUFFIX "-windows-arm64.zip"
#elif defined(_WIN32)
#define ASSET_SUFFIX "-windows-x64.zip"
#elif defined(__ANDROID__)
#define ASSET_SUFFIX "-android-arm64.apk"   /* (the system's installer puts it over this one) */
#elif defined(__APPLE__)
#define ASSET_SUFFIX "-macos-arm64.zip"     /* (the release's page: an app bundle isn't replaced) */
#elif defined(__aarch64__)
#define ASSET_SUFFIX "-aarch64.AppImage"
#else
#define ASSET_SUFFIX "-x86_64.AppImage"
#endif
#ifdef __ANDROID__
#include "native/compat/android/android_app.h"
#endif

static struct {
    SDL_AtomicInt state;
    SDL_AtomicInt loading, seen;    /* the package on its way (U.part is set); the percent last seen */
    SDL_Thread *thread;
    char current[32];
    char version[32];  /* the release's, without its "v" */
    char page[256];
    char asset[512];   /* its package's download URL */
    long long size;    /* and its bytes (0: not said) */
    char part[1300];   /* the file it downloads to (install) */
} U;
#ifdef __ANDROID__
/* The APK where the installer can be handed it (the activity's shared
 * folder); upd_relaunch hands it over. */
static char g_apk[1200];
#endif

static bool run(const char *const *args)
{
    return cfg_run(args);
}

#if defined(XBASED_UWP) || defined(__ANDROID__)
/* (the Xbox, Android: no curl, the system's HTTP; the same arguments, so
 * the callers stay as they are) */
static bool curl(const char *url, const char *to, const char *max_time)
{
    return cfg_fetch(url, to, atoi(max_time), "application/vnd.github+json");
}
#else
static bool curl(const char *url, const char *to, const char *max_time)
{
    const char *args[] = {"curl", "-sfL", "--max-time", max_time, "-A", "xbased",
                          "-H", "Accept: application/vnd.github+json", "-o", to, url, NULL};
    return run(args);
}
#endif

/* "1.0.12" over "1.0.9": the numbers compared one by one */
static bool newer(const char *a, const char *b)
{
    while (*a || *b) {
        const long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
        if (x != y) {
            return x > y;
        }
        a += *a == '.';
        b += *b == '.';
        if ((*a && (*a < '0' || *a > '9')) || (*b && (*b < '0' || *b > '9'))) {
            break;
        }
    }
    return false;
}

/* The string value of the key at or after s ("key": "value"), into out. */
static const char *json_str(const char *s, const char *key, char *out, size_t n)
{
    char k[64];
    snprintf(k, sizeof(k), "\"%s\"", key);
    const char *p = strstr(s, k);
    if (!p) {
        return NULL;
    }
    p = strchr(p + strlen(k), '"');
    if (!p) {
        return NULL;
    }
    p++;
    size_t o = 0;
    for (; *p && *p != '"' && o + 1 < n; p++) {
        out[o++] = *p;
    }
    out[o] = 0;
    return p;
}

static void tmp_path(char *out, size_t n, const char *name)
{
    snprintf(out, n, "%s%s", cfg_data_dir(), name);
}

static int check_thread(void *arg)
{
    char js[1200];
    tmp_path(js, sizeof(js), "update.json");
    size_t len = 0;
    char *body = curl(API, js, "15") ? SDL_LoadFile(js, &len) : NULL;
    SDL_RemovePath(js);
    char tag[64] = "";
    if (body && json_str(body, "tag_name", tag, sizeof(tag))) {
        const char *v = tag[0] == 'v' || tag[0] == 'V' ? tag + 1 : tag;
        snprintf(U.version, sizeof(U.version), "%s", v);
        snprintf(U.page, sizeof(U.page), "https://github.com/" REPO "/releases/tag/%s", tag);
        U.size = 0;
        for (const char *p = body, *from = body; (p = json_str(p, "browser_download_url", U.asset, sizeof(U.asset))); from = p) {
            const size_t al = strlen(U.asset), sl = strlen(ASSET_SUFFIX);
            if (al > sl && !strcmp(U.asset + al - sl, ASSET_SUFFIX)) {
                /* (an asset's size comes before its URL) */
                for (const char *q = from; (q = strstr(q, "\"size\":")) && q < p;) {
                    q += 7;
                    U.size = strtoll(q, NULL, 10);
                }
                break;
            }
            U.asset[0] = 0;
        }
        nc_log("xbased-app", "update: latest release %s (this is %s)%s", U.version, U.current,
                U.asset[0] ? "" : ", without a package for this platform");
    } else {
        nc_log("xbased-app", "update: no answer from GitHub");
    }
    SDL_free(body);
#ifdef XBASED_UWP
    /* the Xbox: only a release with a package for it (one for the PC alone
     * has nothing to install on the console: this one is the latest there) */
    if (U.version[0] && !U.asset[0]) {
        snprintf(U.version, sizeof(U.version), "%s", U.current);
        SDL_SetAtomicInt(&U.state, UPD_IDLE);
        return 0;
    }
#endif
    SDL_SetAtomicInt(&U.state, U.version[0] && newer(U.version, U.current) ? UPD_AVAILABLE : UPD_IDLE);
    return 0;
}

void upd_check_start(const char *current)
{
#ifdef XBASED_UWP
    /* xbased for Game Vault: Game Vault installs this app's updates */
    (void)current;
    return;
#endif
    /* again (About's button, #336) once the last check is done; never
     * over an install */
    const int st = SDL_GetAtomicInt(&U.state);
    if (st == UPD_CHECKING || st == UPD_INSTALLING || st == UPD_INSTALLED) {
        return;
    }
    if (U.thread) {
        SDL_WaitThread(U.thread, NULL);
        U.thread = NULL;
    }
    U.version[0] = 0;
    snprintf(U.current, sizeof(U.current), "%s", current);
    SDL_SetAtomicInt(&U.state, UPD_CHECKING);
    U.thread = SDL_CreateThread(check_thread, "update-check", NULL);
    if (!U.thread) {
        SDL_SetAtomicInt(&U.state, UPD_IDLE);
    }
}

UpdState upd_state(void)
{
    return (UpdState)SDL_GetAtomicInt(&U.state);
}

const char *upd_version(void)
{
    return U.version;
}

const char *upd_page(void)
{
    return U.page[0] ? U.page : "https://github.com/" REPO "/releases/latest";
}

/* ------------------------------------------------------------ the install */

/* The package into file to, which upd_progress looks at meanwhile */
static bool download(const char *to)
{
    snprintf(U.part, sizeof(U.part), "%s", to);
    SDL_SetAtomicInt(&U.loading, 1);
    const bool ok = curl(U.asset, to, "600");
    if (!ok) {
        nc_log("xbased-app", "update: the download failed");
    }
    return ok;
}

#ifdef _WIN32
/* The package's files while they're unpacked and moved, in their order */
typedef struct ZipFile {
    const char *name;
    uint32_t len, size;
} ZipFile;
#define FILE_COST 16384u                /* what a file takes besides its bytes, in bytes */
static struct {
    uint8_t *zip;                       /* (the names' too) */
    ZipFile *f;
    uint32_t n, at;                     /* how many, and those unpacked (upd_progress's) */
    uint64_t all, got;                  /* their bytes and FILE_COST each */
    char dir[1200];                     /* where they're unpacked */
    SDL_AtomicInt ready, moved;         /* the list is there; those over the installed ones */
} Z;

static bool file_there(const ZipFile *f)
{
    char path[1200];
    SDL_PathInfo pi;
    snprintf(path, sizeof(path), "%s/%.*s", Z.dir, (int)f->len, f->name);
    return SDL_GetPathInfo(path, &pi) && pi.type == SDL_PATHTYPE_FILE && pi.size == f->size;
}

/* Nine tenths the unpacking, the rest the files' move: percent */
static int install_progress(void)
{
    const int moved = SDL_GetAtomicInt(&Z.moved);
    for (unsigned k = 0; !moved && k < 32 && Z.at < Z.n && file_there(&Z.f[Z.at]); k++) {
        Z.got += Z.f[Z.at++].size + FILE_COST;
    }
    return moved ? 90 + (int)(10ll * moved / (int)Z.n) : (int)(90 * Z.got / Z.all);
}
#endif

int upd_progress(bool *installing)
{
    *installing = false;
#ifdef _WIN32
    if (SDL_GetAtomicInt(&Z.ready)) {
        *installing = true;
        return install_progress();
    }
#endif
    if (!SDL_GetAtomicInt(&U.loading) || U.size <= 0) {
        return -1;
    }
    SDL_PathInfo pi;
    if (!SDL_GetPathInfo(U.part, &pi)) {
        return SDL_GetAtomicInt(&U.seen);       /* (not begun: 0; renamed: as it was) */
    }
    const int pc = (int)((long long)pi.size >= U.size ? 100 : (long long)pi.size * 100 / U.size);
    SDL_SetAtomicInt(&U.seen, pc);
    return pc;
}

#ifdef _WIN32
/* The portable folder, written where it is (cfg_data_dir chose it). */
static const char *install_dir(void)
{
    return !strcmp(cfg_data_dir(), cfg_exe_dir()) ? cfg_exe_dir() : NULL;
}
#else
static const char *appimage(void)
{
    const char *a = SDL_getenv("APPIMAGE");
    return a && *a ? a : NULL;
}
#endif

bool upd_can_install(void)
{
    if (!U.asset[0]) {
        return false;
    }
#ifdef XBASED_UWP
    /* the Xbox: a package installed from a PC, through the Device Portal
     * (the release's page shown instead) */
    return false;
#elif defined(__ANDROID__)
    return true;    /* (the system's installer asks the user) */
#elif defined(__APPLE__)
    return false;
#elif defined(_WIN32)
    return install_dir() != NULL;
#else
    return appimage() != NULL;
#endif
}

/* A folder and what it holds, gone. */
static void remove_tree(const char *dir)
{
    int n = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    for (int i = 0; names && i < n; i++) {
        char p[1200];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        SDL_PathInfo pi;
        if (SDL_GetPathInfo(p, &pi) && pi.type == SDL_PATHTYPE_DIRECTORY) {
            remove_tree(p);
        } else {
            SDL_RemovePath(p);
        }
    }
    SDL_free(names);
    SDL_RemovePath(dir);
}

/* The files aside from an update (UPD_OLD), gone, in the folder and below. */
static void remove_old(const char *dir, int depth)
{
    int n = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    for (int i = 0; names && i < n; i++) {
        char p[1200];
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        SDL_PathInfo pi;
        if (!SDL_GetPathInfo(p, &pi)) {
            continue;
        }
        const size_t l = strlen(names[i]), ol = strlen(UPD_OLD);
        if (pi.type == SDL_PATHTYPE_DIRECTORY) {
            if (depth < 3) {
                remove_old(p, depth + 1);
            }
        } else if (l > ol && !strcmp(names[i] + l - ol, UPD_OLD)) {
            SDL_RemovePath(p);
        }
    }
    SDL_free(names);
}

/* Something an update set aside in the folder itself. An update always
 * sets the running executable aside there, so without one no update ran
 * since the last cleanup. */
static bool old_in(const char *dir)
{
    int n = 0;
    char **names = SDL_GlobDirectory(dir, "*" UPD_OLD, 0, &n);
    SDL_free(names);
    return n > 0;
}

void upd_cleanup(void)
{
#ifdef _WIN32
    const char *dir = install_dir();
    if (dir) {
        char d[1100];
        snprintf(d, sizeof(d), "%s", dir);
        if (d[0] && (d[strlen(d) - 1] == '\\' || d[strlen(d) - 1] == '/')) {
            d[strlen(d) - 1] = 0;
        }
        /* The walk goes three folders deep, through the hard disk, the
         * states and the shader cache, and took 17 s at every start on a
         * well used folder before the dashboard drew anything. Only after
         * an update now. */
        if (old_in(d)) {
            remove_old(d, 0);
        }
        char t[1200];
        snprintf(t, sizeof(t), "%supdate.tmp", dir);
        remove_tree(t);
    }
#else
    const char *a = appimage();
    if (a) {
        char p[1200];
        snprintf(p, sizeof(p), "%s.new", a);
        SDL_RemovePath(p);
    }
#endif
}

#ifdef _WIN32
/* The unpacked folder's files moved over the installed ones (rel: the path
 * below both). A file that can't be removed (the running executable) moves
 * aside first. */
static bool move_over(const char *from, const char *to, const char *rel)
{
    char src[1200], dst[1200];
    snprintf(src, sizeof(src), "%s%s", from, rel);
    snprintf(dst, sizeof(dst), "%s%s", to, rel);
    int n = 0;
    char **names = SDL_GlobDirectory(src, NULL, 0, &n);
    bool ok = names != NULL;
    SDL_CreateDirectory(dst);
    for (int i = 0; ok && i < n; i++) {
        char r[1200], s[1200], d[1200];
        snprintf(r, sizeof(r), "%s/%s", rel, names[i]);
        snprintf(s, sizeof(s), "%s%s", from, r);
        snprintf(d, sizeof(d), "%s%s", to, r);
        SDL_PathInfo pi;
        if (!SDL_GetPathInfo(s, &pi)) {
            continue;
        }
        if (pi.type == SDL_PATHTYPE_DIRECTORY) {
            ok = move_over(from, to, r);
            continue;
        }
        if (SDL_GetPathInfo(d, NULL) && !SDL_RemovePath(d)) {
            char aside[1300];
            snprintf(aside, sizeof(aside), "%s" UPD_OLD, d);
            SDL_RemovePath(aside);
            if (!SDL_RenamePath(d, aside)) {
                nc_log("xbased-app", "update: %s is in use: %s", d, SDL_GetError());
                ok = false;
                break;
            }
        }
        if (!SDL_RenamePath(s, d)) {
            nc_log("xbased-app", "update: %s couldn't be written: %s", d, SDL_GetError());
            ok = false;
        }
        SDL_AddAtomicInt(&Z.moved, 1);
    }
    SDL_free(names);
    return ok;
}

static uint32_t le16(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static uint32_t le32(const uint8_t *p)
{
    return le16(p) | le16(p + 2) << 16;
}

/* The zip's files, to be unpacked under dir, into Z: its central directory
 * read (the end record within the last 64 KiB, an entry a file header,
 * 0x02014B50: its size at +24, its name's length at +28 and the name at
 * +46). False: no zip. */
static bool zip_list(const char *zip, const char *dir)
{
    size_t n = 0;
    uint8_t *z = Z.zip = SDL_LoadFile(zip, &n);
    snprintf(Z.dir, sizeof(Z.dir), "%s", dir);
    if (!z || n < 22) {
        return false;
    }
    size_t end = n - 22, stop = n > 22 + 0x10000 ? n - 22 - 0x10000 : 0;
    while (end > stop && le32(z + end) != 0x06054B50u) {
        end--;
    }
    bool ok = le32(z + end) == 0x06054B50u;
    const uint32_t entries = ok ? le16(z + end + 10) : 0;
    size_t at = ok ? le32(z + end + 16) : 0;
    Z.f = SDL_calloc(entries ? entries : 1, sizeof(*Z.f));
    ok &= Z.f != NULL;
    for (uint32_t i = 0; ok && i < entries; i++) {
        if (at + 46 > n || le32(z + at) != 0x02014B50u) {
            ok = false;
            break;
        }
        const uint32_t size = le32(z + at + 24), name_len = le16(z + at + 28);
        const uint32_t skip = 46 + name_len + le16(z + at + 30) + le16(z + at + 32);
        if (at + skip > n || name_len == 0 || name_len > 900) {
            ok = false;
            break;
        }
        const char *name = (const char *)z + at + 46;
        if (name[name_len - 1] != '/' && name[name_len - 1] != '\\') {
            Z.f[Z.n++] = (ZipFile){ name, name_len, size };
            Z.all += size + FILE_COST;
        }
        at += skip;
    }
    return ok && Z.n > 0;
}

/* Every file of it unpacked, at its size. A Windows 10's tar was seen
 * reporting an error with every file unpacked: the package is taken by what
 * it left, not by what it said. */
static bool zip_unpacked(void)
{
    for (uint32_t i = 0; i < Z.n; i++) {
        if (!file_there(&Z.f[i])) {
            nc_log("xbased-app", "update: %.*s isn't unpacked whole", (int)Z.f[i].len, Z.f[i].name);
            return false;
        }
    }
    nc_log("xbased-app", "update: tar reported an error, but all %u files of the package are unpacked", Z.n);
    return true;
}

static bool install(void)
{
    const char *dir = install_dir();
    char tmp[1100], zip[1200], unpacked[1200];
    snprintf(tmp, sizeof(tmp), "%supdate.tmp", dir);
    remove_tree(tmp);
    SDL_CreateDirectory(tmp);
    snprintf(zip, sizeof(zip), "%s/xbased.zip", tmp);
    snprintf(unpacked, sizeof(unpacked), "%s/files", tmp);
    SDL_CreateDirectory(unpacked);
    if (!download(zip)) {
        return false;
    }
    if (!zip_list(zip, unpacked)) {
        nc_log("xbased-app", "update: the package isn't a whole zip");
        return false;
    }
    SDL_SetAtomicInt(&Z.ready, 1);
    /* Windows' own tar (bsdtar) unpacks zips; not another one on the PATH */
    const char *root = SDL_getenv("SystemRoot");
    char tar[300];
    snprintf(tar, sizeof(tar), "%s\\System32\\tar.exe", root ? root : "C:\\Windows");
    const char *args[] = {tar, "-xf", zip, "-C", unpacked, NULL};
    if (!run(args) && !zip_unpacked()) {
        nc_log("xbased-app", "update: the package couldn't be unpacked");
        return false;
    }
    char exe[1200];
    snprintf(exe, sizeof(exe), "%s/xbased.exe", unpacked);
    if (!SDL_GetPathInfo(exe, NULL)) {
        nc_log("xbased-app", "update: the package has no xbased.exe");
        return false;
    }
    char to[1100];
    snprintf(to, sizeof(to), "%s", dir);
    if (to[0] && (to[strlen(to) - 1] == '\\' || to[strlen(to) - 1] == '/')) {
        to[strlen(to) - 1] = 0;
    }
    const bool ok = move_over(unpacked, to, "");
    remove_tree(tmp);
    return ok;
}
#elif defined(__ANDROID__)
static bool install(void)
{
    char dir[1100];
    if (!nc_android_string("xbasedSharedDir", dir, sizeof(dir))) {
        return false;
    }
    snprintf(g_apk, sizeof(g_apk), "%sxbased-update.apk", dir);
    char part[1300];
    snprintf(part, sizeof(part), "%s.part", g_apk);
    if (!download(part)) {
        SDL_RemovePath(part);
        return false;
    }
    SDL_PathInfo pi;
    if (!SDL_GetPathInfo(part, &pi) || pi.size < 1024 * 1024) {
        nc_log("xbased-app", "update: the download is too small for an APK");
        SDL_RemovePath(part);
        return false;
    }
    SDL_RemovePath(g_apk);
    return SDL_RenamePath(part, g_apk);
}
#else
static bool install(void)
{
    const char *a = appimage();
    char part[1200];
    snprintf(part, sizeof(part), "%s.new", a);
    if (!download(part)) {
        SDL_RemovePath(part);
        return false;
    }
    SDL_PathInfo pi;
    if (!SDL_GetPathInfo(part, &pi) || pi.size < 1024 * 1024) {
        nc_log("xbased-app", "update: the download is too small for an AppImage");
        SDL_RemovePath(part);
        return false;
    }
    chmod(part, 0755);
    if (!SDL_RenamePath(part, a)) {
        nc_log("xbased-app", "update: %s couldn't be replaced: %s", a, SDL_GetError());
        SDL_RemovePath(part);
        return false;
    }
    return true;
}
#endif

static int install_thread(void *arg)
{
    const bool ok = install();
    nc_log("xbased-app", "update: %s %s", ok ? "installed" : "not installed:", ok ? U.version : "the release page instead");
    SDL_SetAtomicInt(&U.state, ok ? UPD_INSTALLED : UPD_FAILED);
    return 0;
}

void upd_install_start(void)
{
    if (U.thread) {
        SDL_WaitThread(U.thread, NULL);
        U.thread = NULL;
    }
    SDL_SetAtomicInt(&U.loading, 0);
    SDL_SetAtomicInt(&U.seen, 0);
#ifdef _WIN32
    SDL_free(Z.zip);
    SDL_free(Z.f);
    memset(&Z, 0, sizeof(Z));
#endif
    SDL_SetAtomicInt(&U.state, UPD_INSTALLING);
    U.thread = SDL_CreateThread(install_thread, "update-install", NULL);
    if (!U.thread) {
        SDL_SetAtomicInt(&U.state, UPD_FAILED);
    }
}

bool upd_relaunch(void)
{
#ifdef __ANDROID__
    /* the system's installer over the app; xbased closes meanwhile */
    return nc_android_install_apk(g_apk);
#endif
    char exe[1200];
#ifdef _WIN32
    snprintf(exe, sizeof(exe), "%sxbased.exe", cfg_exe_dir());
#else
    snprintf(exe, sizeof(exe), "%s", appimage());
#endif
    const char *args[] = {exe, NULL};
    SDL_Process *p = SDL_CreateProcess(args, false);
    if (!p) {
        return false;
    }
    SDL_DestroyProcess(p);  /* it runs on */
    return true;
}
