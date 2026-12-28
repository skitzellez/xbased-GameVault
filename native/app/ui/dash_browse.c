/*
 * xbased front end — the file browser (dash_browse.c): a screen of the
 * dashboard's own for adding games and picking files, run with a gamepad,
 * the keyboard or the mouse alike. The system's file dialogs it replaces
 * took the mouse or the keyboard only, the gamepad stood still.
 *
 * Two panels: the places (the library's folders, the user's own folders,
 * every drive or mounted file system with its free space) and the folder
 * open (its folders, then the files asked for; the others on Y). A folder
 * is read on a thread of its own, so a slow drive (a USB disk spinning up,
 * a network share) doesn't hold the dashboard.
 */
#include "native/app/ui/dash_int.h"
#include "native/core/fold_image.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define SEP '\\'
#else
#include <sys/statvfs.h>
#include <unistd.h>
#ifdef __ANDROID__
#include "native/compat/android/android_app.h"
#include "native/core/nc.h"
#include <dirent.h>
#endif
#ifdef __APPLE__
#include <sys/mount.h>
#endif
#define SEP '/'
#endif

#include "native/app/share_sdl.h"

#define MAX_PLACES 64
#define PATH_MAX_B 1024

enum PlaceKind { PK_LIBRARY, PK_HOME, PK_FOLDER, PK_ROOT, PK_DISK, PK_REMOVABLE, PK_NETWORK, PK_OPTICAL, PK_SYSTEM };

typedef struct Place {
    char path[PATH_MAX_B];
    char name[160];
    char sub[160];
    enum PlaceKind kind;
    int section;            /* 0 the library's, 1 folders, 2 drives */
} Place;

typedef struct Entry {
    char *name;
    bool dir;
    bool match;             /* a file of the kind asked for */
    uint64_t size;
} Entry;

/* a folder read on a thread: the answer for gen */
typedef struct Listing {
    Entry *e;
    int n;
    bool failed;
} Listing;

static struct {
    bool games;                     /* adding to the library (else one file picked) */
    bool pick_dir;                  /* a folder picked (X: the one open), not a file */
    char title[160];
    char exts[96];                  /* ";iso;chd;" (lower case), "" any */
    SDL_DialogFileCallback cb;
    void *ud;
    char cwd[PATH_MAX_B];           /* "": no folder open (the places) */
    Place places[MAX_PLACES];
    int nplaces;
    Listing cur;                    /* the folder open, as read */
    bool loading;
    double loading_since;
    bool all;                       /* every file shown, not just the kind asked for */
    int focus;                      /* 0 the places, 1 the folder */
    int psel, pscroll, fsel, fscroll;
    char reselect[PATH_MAX_B];      /* after going up: the folder come from, selected */
    /* the reader */
    SDL_Mutex *mu;
    SDL_AtomicInt gen;
    Listing ready;
    int ready_gen;                  /* -1: nothing ready */
    bool snap;                      /* the selection brought into view once (a folder read) */
    char user[128];                 /* a network folder's user, its password asked for next */
    char asked[128];            /* the computer the last user and password were given to */
} B = {.ready_gen = -1};

/* ------------------------------------------------------------ paths */

static bool is_sep(char c)
{
    return c == '/' || c == '\\';
}

/* no separator at the end, but for a root ("/", "C:\") */
static void tidy(char *p)
{
    size_t n = strlen(p);
#ifdef _WIN32
    for (char *c = p; *c; c++) {
        *c = *c == '/' ? '\\' : *c;
    }
    if (n == 2 && p[1] == ':') {
        p[2] = '\\';
        p[3] = 0;
        return;
    }
    while (n > 3 && is_sep(p[n - 1])) {
        p[--n] = 0;
    }
#else
    while (n > 1 && is_sep(p[n - 1])) {
        p[--n] = 0;
    }
#endif
}

static void join(char *out, size_t cap, const char *dir, const char *name)
{
    const size_t n = strlen(dir);
    snprintf(out, cap, "%s%s%s", dir, n && is_sep(dir[n - 1]) ? "" : (char[]){SEP, 0}, name);
}

/* The folder above p; "" at a root (the places). */
static void parent(const char *p, char *out, size_t cap)
{
    snprintf(out, cap, "%s", p);
    size_t n = strlen(out);
#ifdef _WIN32
    if (n <= 3) {
        out[0] = 0;
        return;
    }
#else
    if (n <= 1) {
        out[0] = 0;
        return;
    }
#endif
    while (n && !is_sep(out[n - 1])) {
        n--;
    }
    if (!n) {
        out[0] = 0;
        return;
    }
    out[n] = 0;
    tidy(out);
#ifdef _WIN32
    if (out[0] == '\\' && out[1] == '\\' && !strchr(out + 2, '\\')) {
        out[0] = 0;     /* \\server: no folder to show */
    }
#elif defined(NC_HAVE_SMB)
    if (nc_share_path(p) && !nc_share_tidy(out, out, cap)) {
        out[0] = 0;     /* smb://server */
    }
#endif
}

static const char *base_name(const char *p)
{
    const char *b = p;
    for (const char *c = p; *c; c++) {
        if (is_sep(*c) && c[1]) {
            b = c + 1;
        }
    }
    return b;
}

static bool same_path(const char *a, const char *b)
{
#ifdef _WIN32
    char x[PATH_MAX_B], y[PATH_MAX_B];
    snprintf(x, sizeof(x), "%s", a);
    snprintf(y, sizeof(y), "%s", b);
    tidy(x);
    tidy(y);
    return !SDL_strcasecmp(x, y);
#else
    char x[PATH_MAX_B], y[PATH_MAX_B];
    snprintf(x, sizeof(x), "%s", a);
    snprintf(y, sizeof(y), "%s", b);
    tidy(x);
    tidy(y);
    return !strcmp(x, y);
#endif
}

/* p is folder or inside it */
static bool inside(const char *p, const char *folder)
{
    char f[PATH_MAX_B];
    snprintf(f, sizeof(f), "%s", folder);
    tidy(f);
    const size_t n = strlen(f);
#ifdef _WIN32
    const bool pre = !SDL_strncasecmp(p, f, n);
#else
    const bool pre = !strncmp(p, f, n);
#endif
    return pre && (!p[n] || is_sep(p[n]) || (n && is_sep(f[n - 1])));
}

static bool ext_match(const char *name)
{
    if (!B.exts[0]) {
        return true;
    }
    const char *dot = strrchr(name, '.');
    if (!dot || !dot[1] || strlen(dot) > 12) {
        return false;
    }
    char e[16];
    snprintf(e, sizeof(e), ";%s;", dot + 1);
    for (char *c = e; *c; c++) {
        *c = (char)SDL_tolower((unsigned char)*c);
    }
    return strstr(B.exts, e) != NULL;
}

static void fmt_size(uint64_t b, char *out, size_t cap)
{
    if (b >= 1000ull << 30) {
        snprintf(out, cap, "%.1f TB", b / 1099511627776.0);
    } else if (b >= 10ull << 30) {
        snprintf(out, cap, "%.0f GB", b / 1073741824.0);
    } else if (b >= 1ull << 30) {
        snprintf(out, cap, "%.1f GB", b / 1073741824.0);
    } else if (b >= 1ull << 20) {
        snprintf(out, cap, "%.0f MB", b / 1048576.0);
    } else {
        snprintf(out, cap, "%.0f KB", b / 1024.0 + 0.5);
    }
}

static void space_line(char *out, size_t cap, const char *fs, uint64_t free_b, uint64_t total)
{
    char f[32], t[32], line[96];
    fmt_size(free_b, f, sizeof(f));
    fmt_size(total, t, sizeof(t));
    snprintf(line, sizeof(line), T(S_BR_FREE_OF), f, t);
    snprintf(out, cap, "%s%s%s", fs && fs[0] ? fs : "", fs && fs[0] ? "  ·  " : "", total ? line : "");
}

/* ------------------------------------------------------------ the library */

static bool in_library(const char *p, bool dir)
{
    const char *v[48];
    const int nd = cfg_all(&D.global, "gamedir", v, 16);
    for (int i = 0; i < nd; i++) {
        if (inside(p, v[i])) {
            return true;
        }
    }
    if (!dir) {
        const int nf = cfg_all(&D.global, "gamefile", v, 32);
        for (int i = 0; i < nf; i++) {
            if (same_path(p, v[i])) {
                return true;
            }
        }
    }
    return false;
}

static void places_load(void);

/* what the new folder holds goes: its scan finds them (folders it holds,
 * game files added one by one from it) */
static void drop_inside(const char *key, int max, const char *folder)
{
    const char *v[48];
    char keep[48][PATH_MAX_B];
    const int n = cfg_all(&D.global, key, v, max);
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (inside(v[i], folder)) {
            snprintf(keep[k++], PATH_MAX_B, "%s", v[i]);
        }
    }
    for (int i = 0; i < k; i++) {
        cfg_remove_value(&D.global, key, keep[i]);
    }
}

static void add_folder(const char *p)
{
    const char *v[16];
    if (in_library(p, true)) {
        dash_toast(T(S_BR_ALREADY));
        return;
    }
    drop_inside("gamedir", 16, p);
    drop_inside("gamefile", 32, p);
    if (cfg_all(&D.global, "gamedir", v, 16) >= 16) {
        dash_toast(T(S_BR_FULL));
        return;
    }
    cfg_add(&D.global, "gamedir", p);
    cfg_save(&D.global);
    dash_toast(T(S_BR_FOLDER_ADDED));
    char was[PATH_MAX_B] = "";
    if (B.psel >= 0 && B.psel < B.nplaces) {
        snprintf(was, sizeof(was), "%s", B.places[B.psel].path);
    }
    places_load();
    for (int i = 0; i < B.nplaces; i++) {
        if (was[0] && same_path(B.places[i].path, was)) {
            B.psel = i;     /* the same place selected, the list grown above it */
            break;
        }
    }
}

static void add_file(const char *p)
{
    const char *v[32];
    if (in_library(p, false)) {
        dash_toast(T(S_BR_ALREADY));
        return;
    }
    XdGame g;
    memset(&g, 0, sizeof(g));
    const bool ok = xd_read_game(p, &g);
    xd_free_game(&g);
    if (!ok) {
        dash_toast(T(S_NOT_A_GAME));
        return;
    }
    if (cfg_all(&D.global, "gamefile", v, 32) >= 32) {
        dash_toast(T(S_BR_FULL));
        return;
    }
    cfg_add(&D.global, "gamefile", p);
    cfg_save(&D.global);
    dash_toast(T(S_BR_GAME_ADDED));
}

/* ------------------------------------------------------------ the places */

static Place *place_add(const char *path, const char *name, const char *sub, enum PlaceKind kind, int section)
{
    if (B.nplaces >= MAX_PLACES || !path || !path[0]) {
        return NULL;
    }
    char p[PATH_MAX_B];
    snprintf(p, sizeof(p), "%s", path);
    tidy(p);
    for (int i = 0; i < B.nplaces; i++) {
        if (B.places[i].section == section && same_path(B.places[i].path, p)) {
            return NULL;
        }
    }
    Place *pl = &B.places[B.nplaces++];
    snprintf(pl->path, sizeof(pl->path), "%s", p);
    snprintf(pl->name, sizeof(pl->name), "%s", name && name[0] ? name : base_name(p));
    snprintf(pl->sub, sizeof(pl->sub), "%s", sub ? sub : "");
    pl->kind = kind;
    pl->section = section;
    return pl;
}

static bool is_dir(const char *p)
{
    SDL_PathInfo pi;
    return SDL_GetPathInfo(p, &pi) && pi.type == SDL_PATHTYPE_DIRECTORY;
}

#ifndef XBASED_UWP
static void user_folder(SDL_Folder f, enum UiStr name, enum PlaceKind kind)
{
    const char *p = SDL_GetUserFolder(f);
    if (p && is_dir(p)) {
        place_add(p, T(name), NULL, kind, 1);
    }
}
#endif

#ifdef _WIN32
static void utf8_of(const wchar_t *w, char *out, int cap)
{
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, cap, NULL, NULL)) {
        out[0] = 0;
    }
}

#ifdef XBASED_UWP
/* a drive looked at: whether a look inside reaches it (the broker's,
 * uwp_fs.c) and its volume, if the app is told */
typedef struct Probe {
    int d;
    DWORD err;
    bool vol;
    wchar_t label[MAX_PATH + 1], fs[MAX_PATH + 1];
} Probe;

static int SDLCALL probe_drive(void *arg)
{
    Probe *p = arg;
    const wchar_t pat[5] = {(wchar_t)('A' + p->d), ':', '\\', '*', 0};
    const wchar_t root[4] = {(wchar_t)('A' + p->d), ':', '\\', 0};
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    p->err = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    if (h != INVALID_HANDLE_VALUE) {
        FindClose(h);
    }
    if (p->err == ERROR_FILE_NOT_FOUND || p->err == ERROR_NO_MORE_FILES) {
        p->err = 0;     /* an empty drive */
    }
    p->vol = !p->err && GetVolumeInformationW(root, p->label, MAX_PATH, NULL, NULL, NULL, p->fs, MAX_PATH);
    return 0;
}

static Probe g_probes[26];
static DWORD g_probed;          /* the drives looked at */
static SDL_Thread *g_warm;

/* the drives of mask not looked at yet, looked at (together) */
static void probe_new(DWORD mask)
{
    SDL_Thread *th[26] = {0};
    for (int d = 0; d < 26; d++) {
        if ((mask & (1u << d)) && !(g_probed & (1u << d))) {
            g_probes[d].d = d;
            g_probes[d].err = ERROR_PATH_NOT_FOUND;
            g_probes[d].vol = false;
            th[d] = SDL_CreateThread(probe_drive, "drive", &g_probes[d]);
            if (!th[d]) {
                probe_drive(&g_probes[d]);
            }
        }
    }
    for (int d = 0; d < 26; d++) {
        if (th[d]) {
            SDL_WaitThread(th[d], NULL);
        }
    }
    g_probed |= mask;
}

static int SDLCALL warm_thread(void *arg)
{
    (void)arg;
    probe_new(GetLogicalDrives());
    return 0;
}

void dash_browse_warm(void)
{
    if (!g_warm && !g_probed) {
        g_warm = SDL_CreateThread(warm_thread, "drives", NULL);
    }
}
#endif

static void drives(void)
{
    /* no "insert a disc" box for an empty drive */
    const UINT was = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    const DWORD mask = GetLogicalDrives();
#ifdef XBASED_UWP
    /* each drive looked at once a run (the Xbox's own partitions don't open
     * later, a drive plugged in comes with a letter of its own), on threads of
     * their own: the broker takes a fifth of a second for one, and the Xbox
     * names some twenty. The dashboard starts it (dash_browse_warm). */
    if (g_warm) {
        SDL_WaitThread(g_warm, NULL);
        g_warm = NULL;
    }
    probe_new(mask);
    const Probe *probes = g_probes;
#endif
    for (int d = 0; d < 26; d++) {
        if (!(mask & (1u << d))) {
            continue;
        }
        wchar_t root[4] = {(wchar_t)('A' + d), ':', '\\', 0};
        char path[8] = {(char)('A' + d), ':', '\\', 0};
        const UINT type = GetDriveTypeW(root);
        if (type == DRIVE_NO_ROOT_DIR || type == DRIVE_UNKNOWN) {
            continue;
        }
        enum PlaceKind kind = type == DRIVE_REMOVABLE ? PK_REMOVABLE
                            : type == DRIVE_REMOTE    ? PK_NETWORK
                            : type == DRIVE_CDROM     ? PK_OPTICAL
                                                      : PK_DISK;
        enum UiStr kname = kind == PK_REMOVABLE ? S_BR_REMOVABLE
                         : kind == PK_NETWORK   ? S_BR_NETWORK
                         : kind == PK_OPTICAL   ? S_BR_OPTICAL
                                                : S_BR_LOCAL_DISK;
        char label[128] = "", fs[32] = "", name[180], sub[160] = "";
        wchar_t wl[MAX_PATH + 1] = {0}, wf[MAX_PATH + 1] = {0};
        bool ready = true;
#ifdef XBASED_UWP
        /* the Xbox names its own partitions too, which no app opens: the
         * drives a look inside reaches alone (probe_drive); the USB drive's
         * volume isn't told to an app, so it's named by its kind */
        const Probe *pr = &probes[d];
        if (pr->err) {
            continue;
        }
        if (!pr->vol) {
            snprintf(name, sizeof(name), "%s (%c:)", T(S_BR_REMOVABLE), 'A' + d);
            place_add(path, name, NULL, PK_REMOVABLE, 2);
            continue;
        }
        utf8_of(pr->label, label, sizeof(label));
        utf8_of(pr->fs, fs, sizeof(fs));
        ULARGE_INTEGER fr, tot;
        if (GetDiskFreeSpaceExW(root, &fr, &tot, NULL)) {
            space_line(sub, sizeof(sub), fs, fr.QuadPart, tot.QuadPart);
        } else {
            snprintf(sub, sizeof(sub), "%s", fs);
        }
        snprintf(name, sizeof(name), "%s (%c:)", label[0] ? label : T(kname), 'A' + d);
        place_add(path, name, sub, kind, 2);
        continue;
#endif
        if (kind == PK_NETWORK) {
#ifndef XBASED_UWP
            /* the share's name; its volume isn't asked (a share gone away hangs) */
            wchar_t rn[MAX_PATH] = {0};
            DWORD len = MAX_PATH;
            wchar_t local[3] = {(wchar_t)('A' + d), ':', 0};
            if (WNetGetConnectionW(local, rn, &len) == NO_ERROR) {
                utf8_of(rn, sub, sizeof(sub));
            }
#endif
        } else if (GetVolumeInformationW(root, wl, MAX_PATH, NULL, NULL, NULL, wf, MAX_PATH)) {
            utf8_of(wl, label, sizeof(label));
            utf8_of(wf, fs, sizeof(fs));
            ULARGE_INTEGER fr, tot;
            if (GetDiskFreeSpaceExW(root, &fr, &tot, NULL)) {
                space_line(sub, sizeof(sub), fs, fr.QuadPart, tot.QuadPart);
            } else {
                snprintf(sub, sizeof(sub), "%s", fs);
            }
        } else {
            ready = false;
            snprintf(sub, sizeof(sub), "%s", T(S_BR_NOT_READY));
        }
        snprintf(name, sizeof(name), "%s (%c:)", label[0] ? label : T(kname), 'A' + d);
        place_add(path, name, sub, kind, 2);    /* not ready: still listed, it may be by the time it's opened */
        (void)ready;
    }
    SetErrorMode(was);
}
#else
/* /proc/self/mounts escapes a space as \040 */
static void unescape(char *s)
{
    char *o = s;
    for (char *c = s; *c; c++) {
        if (c[0] == '\\' && c[1] >= '0' && c[1] <= '7' && c[2] >= '0' && c[2] <= '7' && c[3] >= '0' && c[3] <= '7') {
            *o++ = (char)((c[1] - '0') * 64 + (c[2] - '0') * 8 + (c[3] - '0'));
            c += 3;
        } else {
            *o++ = *c;
        }
    }
    *o = 0;
}

static void mount_space(const char *path, const char *fs, char *sub, size_t cap)
{
    struct statvfs v;
    if (statvfs(path, &v) == 0) {
        space_line(sub, cap, fs, (uint64_t)v.f_bavail * v.f_frsize, (uint64_t)v.f_blocks * v.f_frsize);
    } else {
        snprintf(sub, cap, "%s", fs);
    }
}

#ifdef __ANDROID__
/* Android: the phone's storage and its SD cards and USB drives
 * (/storage/<id>), with the access to all files (android/: XbasedSetup).
 * The cards are Android's to tell: most phones don't let /storage be
 * listed. Without the access to all files, a card's own folder for
 * xbased (Android/data/...), what's copied there. Then any other mount of
 * a disk's file system this process can read (a maker's own place for USB
 * drives). What Android told goes to the log when it changes (#851). */
static void drives(void)
{
    char sub[160];
    mount_space("/storage/emulated/0", NULL, sub, sizeof(sub));
    place_add("/storage/emulated/0", T(S_BR_PHONE), sub, PK_DISK, 2);
    /* "<its folder>\t<its name>\t<xbased's folder on it>\t<what Android told>\n" each */
    static char vols[4096], was[4096] = "?";
    nc_android_string("xbasedVolumes", vols, sizeof(vols));
    const bool log = strcmp(vols, was) != 0;
    snprintf(was, sizeof(was), "%s", vols);
    if (log && !vols[0]) {
        nc_log("xbased-app", "storage: no SD card or USB drive told by Android");
    }
    for (char *l = vols, *next; *l; l = next) {
        next = strchr(l, '\n');
        next = next ? (*next = 0, next + 1) : l + strlen(l);
        char *name = strchr(l, '\t'), *own = name ? strchr(name + 1, '\t') : NULL;
        if (!name) {
            continue;
        }
        *name++ = 0;
        if (own) {
            *own++ = 0;
        }
        char *told = own ? strchr(own, '\t') : NULL;
        if (told) {
            *told++ = 0;
        }
        const char *at = access(l, R_OK | X_OK) == 0 ? l : own && own[0] && access(own, R_OK | X_OK) == 0 ? own : NULL;
        if (at) {
            mount_space(at, NULL, sub, sizeof(sub));
            place_add(at, name, sub, PK_REMOVABLE, 2);
        }
        if (log) {
            nc_log("xbased-app", "storage: %s at %s%s%s", name, l[0] ? l : "no folder", told ? told : "",
                   at ? "" : ": can't be read");
        }
    }
    DIR *d = opendir("/storage");
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "emulated") || !strcmp(e->d_name, "self")) {
            continue;
        }
        char mnt[300];
        snprintf(mnt, sizeof(mnt), "/storage/%s", e->d_name);
        if (access(mnt, R_OK | X_OK) != 0) {
            continue;
        }
        mount_space(mnt, NULL, sub, sizeof(sub));
        place_add(mnt, e->d_name, sub, PK_REMOVABLE, 2);
    }
    if (d) {
        closedir(d);
    }
    static const char *const k_disk[] = {"vfat", "exfat", "sdfat", "texfat", "ntfs", "ntfs3", "tntfs", "ufsd", "fuseblk"};
    FILE *f = fopen("/proc/self/mounts", "r");
    char line[2048];
    while (f && fgets(line, sizeof(line), f)) {
        char dev[512], mnt[1024], fs[64];
        if (sscanf(line, "%511s %1023s %63s", dev, mnt, fs) != 3 ||
            (strncmp(mnt, "/mnt/", 5) && strncmp(mnt, "/storage/", 9))) {
            continue;
        }
        bool disk = false;
        for (size_t i = 0; i < sizeof(k_disk) / sizeof(k_disk[0]); i++) {
            disk |= !strcmp(fs, k_disk[i]);
        }
        if (!disk) {
            continue;
        }
        unescape(mnt);
        const bool open = access(mnt, R_OK | X_OK) == 0;
        if (log) {
            nc_log("xbased-app", "storage: a %s mount at %s%s", fs, mnt, open ? "" : ": can't be read");
        }
        bool have = !open;
        for (int i = 0; i < B.nplaces && !have; i++) {
            /* (the same drive at /storage/<id> and at /mnt/media_rw/<id>) */
            have = !strcmp(base_name(B.places[i].path), base_name(mnt));
        }
        if (!have) {
            mount_space(mnt, NULL, sub, sizeof(sub));
            place_add(mnt, base_name(mnt), sub, PK_REMOVABLE, 2);
        }
    }
    if (f) {
        fclose(f);
    }
}
#elif defined(__APPLE__)
/* macOS: the system disk and what /Volumes holds (disks, discs, network
 * shares), the system's own volumes left out */
static void drives(void)
{
    char sub[160];
    mount_space("/", NULL, sub, sizeof(sub));
    place_add("/", T(S_BR_ROOT), sub, PK_ROOT, 2);
    struct statfs *m = NULL;
    const int n = getmntinfo(&m, MNT_NOWAIT);
    for (int i = 0; i < n; i++) {
        const char *mnt = m[i].f_mntonname, *fs = m[i].f_fstypename;
        if ((m[i].f_flags & MNT_DONTBROWSE) || strncmp(mnt, "/Volumes/", 9) || access(mnt, R_OK | X_OK) != 0) {
            continue;
        }
        const bool net = !(m[i].f_flags & MNT_LOCAL) || !strcmp(fs, "smbfs") || !strcmp(fs, "nfs") ||
                         !strcmp(fs, "afpfs") || !strcmp(fs, "webdav");
        const bool optical = !strcmp(fs, "cd9660") || !strcmp(fs, "udf") || !strcmp(fs, "cddafs");
        const bool usb = !strcmp(fs, "msdos") || !strcmp(fs, "exfat") || !strcmp(fs, "ntfs");
        if (net) {
            snprintf(sub, sizeof(sub), "%s", m[i].f_mntfromname);
        } else {
            mount_space(mnt, fs, sub, sizeof(sub));
        }
        place_add(mnt, base_name(mnt), sub, net ? PK_NETWORK : optical ? PK_OPTICAL : usb ? PK_REMOVABLE : PK_DISK, 2);
    }
}
#else
static void drives(void)
{
    char sub[160];
    mount_space("/", NULL, sub, sizeof(sub));
    place_add("/", T(S_BR_ROOT), sub, PK_ROOT, 2);
    /* the disks a desktop mounts (/media, /run/media), the ones mounted by
     * hand (/mnt), and any other real file system that isn't the system's
     * own (/boot, /usr, /var...) */
    static const char *const k_real[] = {"ext2", "ext3", "ext4", "btrfs", "xfs", "f2fs", "jfs", "reiserfs",
                                         "ntfs", "ntfs3", "fuseblk", "exfat", "vfat", "msdos", "hfsplus",
                                         "udf", "iso9660", "zfs", "nfs", "nfs4", "cifs", "smb3", "9p",
                                         "drvfs", "virtiofs", "fuse.sshfs", "fuse.rclone", "bcachefs", "nilfs2"};
    static const char *const k_system[] = {"/boot", "/efi", "/usr", "/var", "/etc", "/opt", "/srv", "/snap",
                                           "/proc", "/sys", "/dev", "/run", "/tmp", "/root", "/nix", "/gnu"};
    FILE *f = fopen("/proc/self/mounts", "r");
    char line[2048];
    while (f && fgets(line, sizeof(line), f)) {
        char dev[512], mnt[1024], fs[64];
        if (sscanf(line, "%511s %1023s %63s", dev, mnt, fs) != 3) {
            continue;
        }
        unescape(mnt);
        if (!strcmp(mnt, "/")) {
            continue;
        }
        const bool desktop = !strncmp(mnt, "/media/", 7) || !strncmp(mnt, "/run/media/", 11) || !strncmp(mnt, "/mnt/", 5);
        bool real = false, system = false;
        for (size_t i = 0; i < sizeof(k_real) / sizeof(k_real[0]); i++) {
            real |= !strcmp(fs, k_real[i]);
        }
        for (size_t i = 0; i < sizeof(k_system) / sizeof(k_system[0]); i++) {
            const size_t n = strlen(k_system[i]);
            system |= !strncmp(mnt, k_system[i], n) && (!mnt[n] || mnt[n] == '/');
        }
        /* under /media, /run/media and /mnt anything but the kernel's own
         * (a FUSE mount of any kind: an NTFS disk, a cloud drive) */
        static const char *const k_virtual[] = {"tmpfs", "devtmpfs", "ramfs", "proc", "sysfs", "overlay", "squashfs",
                                                "autofs", "cgroup", "cgroup2", "devpts", "mqueue", "debugfs",
                                                "tracefs", "securityfs", "pstore", "bpf", "binfmt_misc", "fusectl",
                                                "configfs", "hugetlbfs", "efivarfs", "nsfs", "rpc_pipefs"};
        bool virt = false;
        for (size_t i = 0; i < sizeof(k_virtual) / sizeof(k_virtual[0]); i++) {
            virt |= !strcmp(fs, k_virtual[i]);
        }
        const bool shown = desktop ? !virt : real && !system;
        if (!shown || access(mnt, R_OK | X_OK) != 0) {
            continue;
        }
        const bool net = !strcmp(fs, "nfs") || !strcmp(fs, "nfs4") || !strcmp(fs, "cifs") || !strcmp(fs, "smb3") ||
                         !strcmp(fs, "fuse.sshfs") || !strcmp(fs, "fuse.rclone");
        const bool optical = !strcmp(fs, "iso9660") || !strcmp(fs, "udf");
        const bool usb = !strncmp(mnt, "/media/", 7) || !strncmp(mnt, "/run/media/", 11);
        if (net) {
            snprintf(sub, sizeof(sub), "%s  ·  %s", fs, dev);     /* a share gone away hangs statvfs */
        } else {
            mount_space(mnt, fs, sub, sizeof(sub));
        }
        place_add(mnt, base_name(mnt), sub, net ? PK_NETWORK : optical ? PK_OPTICAL : usb ? PK_REMOVABLE : PK_DISK, 2);
    }
    if (f) {
        fclose(f);
    }
}
#endif
#endif

/* The place of a network folder: its path typed here (scr_browse), so a
 * gamepad does, and where the system has no picker of its own for one (the
 * Xbox, a phone). Windows opens it as any other; elsewhere it is for games
 * alone (net/share.h). */
#if defined(_WIN32) || defined(NC_HAVE_SMB)
#define NET_FOLDER "::network"
#define NET_USER "::user"
#define NET_PASS "::password"
#ifdef _WIN32
#define NET_START "\\\\"
#define NET_SAMPLE "\\\\PC\\Xbox"
#else
#define NET_START NC_SHARE_SCHEME
#define NET_SAMPLE NC_SHARE_SCHEME "PC/Xbox"
#endif
#endif

static void places_load(void)
{
    B.nplaces = 0;
    const char *v[16];
    const int nd = cfg_all(&D.global, "gamedir", v, 16);
    for (int i = 0; i < nd; i++) {
        if (B.games || !nc_share_path(v[i])) {
            place_add(v[i], NULL, v[i], PK_LIBRARY, 0);
        }
    }
#if defined(XBASED_UWP) || defined(__ANDROID__)
    /* the Xbox: its drives alone (the USB drive's games), no user's folders
     * nor a system picker there; Android: its storage (the picker's answers
     * are content: addresses, not paths) */
    drives();
#else
    user_folder(SDL_FOLDER_HOME, S_BR_HOME, PK_HOME);
    user_folder(SDL_FOLDER_DESKTOP, S_BR_DESKTOP, PK_FOLDER);
    user_folder(SDL_FOLDER_DOCUMENTS, S_BR_DOCUMENTS, PK_FOLDER);
    user_folder(SDL_FOLDER_DOWNLOADS, S_BR_DOWNLOADS, PK_FOLDER);
    drives();
    /* the system's own picker: what the places don't list, typed or browsed
     * there (#211) */
    place_add("::system", T(S_BR_SYSTEM), T(S_BR_SYSTEM_SUB), PK_SYSTEM, 3);
#endif
#ifdef NET_FOLDER
#ifndef _WIN32
    if (B.games)
#endif
    {
        place_add(NET_FOLDER, T(S_BR_NET_FOLDER), NET_SAMPLE, PK_NETWORK, 3);
    }
#endif
}

/* ------------------------------------------------------------ the system's picker */

static struct {
    SDL_Mutex *mu;
    char path[PATH_MAX_B];
    bool ready, open;
} g_sys;

/* the dialog's answer: any thread; taken by the screen (sys_poll) */
static void SDLCALL sys_done(void *ud, const char *const *list, int filter)
{
    (void)ud;
    (void)filter;
    SDL_LockMutex(g_sys.mu);
    g_sys.open = false;
    if (list && list[0]) {
        snprintf(g_sys.path, sizeof(g_sys.path), "%s", list[0]);
        g_sys.ready = true;
    }
    SDL_UnlockMutex(g_sys.mu);
}

static void sys_pick(void)
{
    if (!g_sys.mu) {
        g_sys.mu = SDL_CreateMutex();
    }
    SDL_LockMutex(g_sys.mu);
    const bool busy = g_sys.open;
    g_sys.open = true;
    SDL_UnlockMutex(g_sys.mu);
    if (busy) {
        return;
    }
    SDL_Window *w = SDL_GetKeyboardFocus();
    const char *start_at = B.cwd[0] ? B.cwd : NULL;
    if (B.games || B.pick_dir) {
        /* a folder: the library's (or a game's own, extracted), or the one asked for */
        SDL_ShowOpenFolderDialog(sys_done, NULL, w, start_at, false);
    } else {
        static char pattern[96];
        static SDL_DialogFileFilter f[1];
        const size_t n = strlen(B.exts);
        snprintf(pattern, sizeof(pattern), "%.*s", n > 2 ? (int)(n - 2) : 0, B.exts[0] ? B.exts + 1 : "");
        f[0].name = B.title;
        f[0].pattern = pattern;
        SDL_ShowOpenFileDialog(sys_done, NULL, w, pattern[0] ? f : NULL, pattern[0] ? 1 : 0, start_at, false);
    }
}

static bool has_default_xbe(const char *dir)
{
    char p[PATH_MAX_B];
    SDL_PathInfo pi;
    return SDL_GetPathInfo(dir, &pi) && pi.type == SDL_PATHTYPE_DIRECTORY && nc_fold_xbe_path(dir, p, sizeof(p));
}

static void choose_file(const char *path);
static void choose_dir(const char *path);
static void open_dir(const char *path, const char *reselect);

/* what the system's picker chose, on the screen's frame */
static void sys_poll(void)
{
    char p[PATH_MAX_B];
    if (!g_sys.mu) {
        return;
    }
    SDL_LockMutex(g_sys.mu);
    const bool ready = g_sys.ready;
    g_sys.ready = false;
    snprintf(p, sizeof(p), "%s", g_sys.path);
    SDL_UnlockMutex(g_sys.mu);
    if (!ready) {
        return;
    }
    tidy(p);
    if (B.pick_dir) {
        choose_dir(p);
    } else if (!B.games) {
        choose_file(p);
    } else if (has_default_xbe(p)) {
        add_file(p);        /* an extracted game: the folder is the disc */
        open_dir(p, NULL);
    } else {
        add_folder(p);
        open_dir(p, NULL);
    }
}

/* ------------------------------------------------------------ a folder, read on a thread */

typedef struct Job {
    char path[PATH_MAX_B];
    char exts[96];
    int gen;
    char **names;
    int n, cap;
} Job;

#ifdef XBASED_UWP
#ifndef _WIN32
static SDL_EnumerationResult SDLCALL collect(void *ud, const char *dir, const char *name)
{
    Job *j = ud;
    (void)dir;
    if (j->n == j->cap) {
        j->cap = j->cap ? j->cap * 2 : 256;
        char **nn = realloc(j->names, sizeof(*nn) * (size_t)j->cap);
        if (!nn) {
            return SDL_ENUM_FAILURE;
        }
        j->names = nn;
    }
    j->names[j->n++] = SDL_strdup(name);
    return SDL_ENUM_CONTINUE;
}
#endif
#else
static SDL_EnumerationResult SDLCALL collect(void *ud, const char *dir, const char *name)
{
    Job *j = ud;
    (void)dir;
    if (j->n == j->cap) {
        j->cap = j->cap ? j->cap * 2 : 256;
        char **nn = realloc(j->names, sizeof(*nn) * (size_t)j->cap);
        if (!nn) {
            return SDL_ENUM_FAILURE;
        }
        j->names = nn;
    }
    j->names[j->n++] = SDL_strdup(name);
    return SDL_ENUM_CONTINUE;
}
#endif

static int cmp_entry(const void *a, const void *b)
{
    const Entry *x = a, *y = b;
    if (x->dir != y->dir) {
        return x->dir ? -1 : 1;
    }
    return SDL_strcasecmp(x->name, y->name);
}

#ifdef XBASED_UWP
/* Windows' own on any disk (a USB stick, a Windows drive from Linux) */
static bool hidden_name(const char *name)
{
    return name[0] == '$' || !SDL_strcasecmp(name, "System Volume Information");
}

#ifndef _WIN32
static bool hidden(const char *name)
{
    return hidden_name(name) || name[0] == '.' || !strcmp(name, "lost+found");
}
#endif
#else
static bool hidden(const char *path, const char *name)
{
    /* Windows' own on any disk (a USB stick, a Windows drive from Linux) */
    if (name[0] == '$' || !SDL_strcasecmp(name, "System Volume Information")) {
        return true;
    }
#ifdef _WIN32
    wchar_t w[PATH_MAX_B];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, w, PATH_MAX_B)) {
        return false;
    }
    const DWORD a = GetFileAttributesW(w);
    return a != INVALID_FILE_ATTRIBUTES && (a & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM));
#else
    (void)path;
    return name[0] == '.' || !strcmp(name, "lost+found");
#endif
}
#endif

static void listing_free(Listing *l)
{
    for (int i = 0; i < l->n; i++) {
        SDL_free(l->e[i].name);
    }
    free(l->e);
    memset(l, 0, sizeof(*l));
}

#ifdef XBASED_UWP
#ifdef _WIN32
/* a folder's entries, their kind and size as the find tells them: no look at
 * each one after (on the Xbox each is the broker's, a fifth of a second) */
static bool read_find(const char *path, Listing *l)
{
    wchar_t w[PATH_MAX_B + 4];
    int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, w, PATH_MAX_B);
    if (n <= 0) {
        return false;
    }
    n--;
    if (n && w[n - 1] != '\\' && w[n - 1] != '/') {
        w[n++] = '\\';
    }
    w[n++] = '*';
    w[n] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(w, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        return GetLastError() == ERROR_FILE_NOT_FOUND;
    }
    int cap = 0;
    do {
        const DWORD a = fd.dwFileAttributes;
        char name[MAX_PATH * 4];
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..") ||
            !WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, sizeof(name), NULL, NULL) ||
            hidden_name(name) || (a & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) ||
            (!(a & FILE_ATTRIBUTE_DIRECTORY) && (a & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_DEVICE)))) {
            continue;
        }
        if (l->n == cap) {
            cap = cap ? cap * 2 : 256;
            Entry *e = realloc(l->e, sizeof(*e) * (size_t)cap);
            if (!e) {
                break;
            }
            l->e = e;
        }
        Entry *e = &l->e[l->n];
        memset(e, 0, sizeof(*e));
        e->name = SDL_strdup(name);
        if (!e->name) {
            break;
        }
        e->dir = (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
        e->size = e->dir ? 0 : ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        l->n++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return true;
}
#endif

static int SDLCALL read_thread(void *arg)
{
    Job *j = arg;
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    Listing l = {0};
    l.failed = !read_find(j->path, &l);
#else
    Listing l = {0};
    l.failed = !SDL_EnumerateDirectory(j->path, collect, j);
    l.e = calloc((size_t)(j->n ? j->n : 1), sizeof(Entry));
    for (int i = 0; l.e && i < j->n; i++) {
        char p[PATH_MAX_B * 2];
        join(p, sizeof(p), j->path, j->names[i]);
        SDL_PathInfo pi;
        if (hidden(j->names[i]) || !SDL_GetPathInfo(p, &pi) ||
            (pi.type != SDL_PATHTYPE_DIRECTORY && pi.type != SDL_PATHTYPE_FILE)) {
            SDL_free(j->names[i]);
            continue;
        }
        Entry *e = &l.e[l.n++];
        e->name = j->names[i];
        e->dir = pi.type == SDL_PATHTYPE_DIRECTORY;
        e->size = pi.size;
    }
    free(j->names);
#endif
#else
static int SDLCALL read_thread(void *arg)
{
    Job *j = arg;
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
#endif
    Listing l = {0};
    l.failed = !SDL_EnumerateDirectory(j->path, collect, j);
    l.e = calloc((size_t)(j->n ? j->n : 1), sizeof(Entry));
    for (int i = 0; l.e && i < j->n; i++) {
        char p[PATH_MAX_B * 2];
        join(p, sizeof(p), j->path, j->names[i]);
        SDL_PathInfo pi;
        if (hidden(p, j->names[i]) || !SDL_GetPathInfo(p, &pi) ||
            (pi.type != SDL_PATHTYPE_DIRECTORY && pi.type != SDL_PATHTYPE_FILE)) {
            SDL_free(j->names[i]);
            continue;
        }
        Entry *e = &l.e[l.n++];
        e->name = j->names[i];
        e->dir = pi.type == SDL_PATHTYPE_DIRECTORY;
        e->size = pi.size;
    }
    free(j->names);
#endif
    if (l.e) {
        qsort(l.e, (size_t)l.n, sizeof(Entry), cmp_entry);
    }
    SDL_LockMutex(B.mu);
    if (j->gen == SDL_GetAtomicInt(&B.gen)) {
        listing_free(&B.ready);
        B.ready = l;
        B.ready_gen = j->gen;
    } else {
        listing_free(&l);
    }
    SDL_UnlockMutex(B.mu);
    free(j);
    return 0;
}

static void open_dir(const char *path, const char *reselect)
{
    if (!B.mu) {
        B.mu = SDL_CreateMutex();
    }
    snprintf(B.cwd, sizeof(B.cwd), "%s", path);
    tidy(B.cwd);
    snprintf(B.reselect, sizeof(B.reselect), "%s", reselect ? reselect : "");
    listing_free(&B.cur);
    B.fsel = 0;
    B.fscroll = 0;
    if (!B.cwd[0]) {
        B.loading = false;
        B.focus = 0;
        return;
    }
    B.focus = 1;
    B.loading = true;
    B.loading_since = ui_time();
    Job *j = calloc(1, sizeof(*j));
    if (!j) {
        B.loading = false;
        B.cur.failed = true;
        return;
    }
    snprintf(j->path, sizeof(j->path), "%s", B.cwd);
    j->gen = SDL_AddAtomicInt(&B.gen, 1) + 1;
    SDL_Thread *t = SDL_CreateThread(read_thread, "browse", j);
    if (t) {
        SDL_DetachThread(t);
    } else {
        free(j);
        B.loading = false;
        B.cur.failed = true;
    }
    cfg_set(&D.global, "ui.browse", B.cwd);
}

#ifdef NET_FOLDER
static void net_ask(void);
#endif

static void poll_ready(void)
{
    if (!B.mu || !B.loading) {
        return;
    }
    SDL_LockMutex(B.mu);
    if (B.ready_gen == SDL_GetAtomicInt(&B.gen)) {
        B.cur = B.ready;
        memset(&B.ready, 0, sizeof(B.ready));
        B.ready_gen = -1;
        B.loading = false;
    }
    SDL_UnlockMutex(B.mu);
    if (!B.loading) {
        for (int i = 0; i < B.cur.n; i++) {
            B.cur.e[i].match = !B.cur.e[i].dir && ext_match(B.cur.e[i].name);
        }
        if (B.reselect[0]) {
            /* rows: 0 the folder above, then the shown entries */
            int row = 1;
            for (int i = 0; i < B.cur.n; i++) {
                const Entry *e = &B.cur.e[i];
                if (!e->dir && !e->match && !B.all) {
                    continue;
                }
                if (e->dir && !strcmp(e->name, B.reselect)) {
                    B.fsel = row;
                    break;
                }
                row++;
            }
            B.reselect[0] = 0;
        }
        B.snap = true;
#ifdef NET_FOLDER
        if (B.cur.failed && !strncmp(B.cwd, NET_START, sizeof(NET_START) - 1)) {
            cfg_set(&D.global, "ui.browse", "");    /* (the next visit starts at the places) */
        }
        net_ask();
#endif
    }
}

/* ------------------------------------------------------------ opening */

static void start(const char *title, const char *exts, bool games, SDL_DialogFileCallback cb, void *ud)
{
    snprintf(B.title, sizeof(B.title), "%s", title);
    B.exts[0] = 0;
    if (exts && exts[0]) {
        snprintf(B.exts, sizeof(B.exts), ";%s;", exts);
        for (char *c = B.exts; *c; c++) {
            *c = (char)SDL_tolower((unsigned char)*c);
        }
    }
    B.games = games;
    B.pick_dir = false;
    B.cb = cb;
    B.ud = ud;
    B.all = false;
    B.psel = B.pscroll = 0;
    places_load();
    /* where it was last, when that's still there */
    const char *last = cfg_get(&D.global, "ui.browse");
    if (last && last[0] && (nc_share_path(last) ? games : is_dir(last))) {      /* (a network folder: read, not waited for) */
        size_t most = 0;
        for (int i = 0; i < B.nplaces; i++) {
            const size_t n = strlen(B.places[i].path);
            if (n > most && inside(last, B.places[i].path)) {
                B.psel = i;     /* the place that holds it, the closest */
                most = n;
            }
        }
        open_dir(last, NULL);
    } else {
        open_dir("", NULL);
    }
    dash_push(SCR_BROWSE);
}

void dash_browse_games(void)
{
    /* default.xbe: an extracted game, its folder the disc (#214) */
    /* (.cue .gdi: Chihiro's GD-ROMs; .bin: one's image already decrypted, #639) */
    start(T(S_ADD_GAMES), "iso;xiso;cci;chd;xbe;cue;gdi;bin", true, NULL, NULL);
}

void dash_browse_file(const char *title, const char *exts, SDL_DialogFileCallback cb, void *ud)
{
    start(title, exts, false, cb, ud);
}

/* A folder picked: X takes the one open (the custom soundtracks' songs) */
void dash_browse_folder(const char *title, SDL_DialogFileCallback cb, void *ud)
{
    start(title, "", false, cb, ud);
    B.pick_dir = true;
}

/* ------------------------------------------------------------ drawing */

static void icon(float x, float y, float s, int what, UiColor c)
{
    /* what: 0 folder, 1 game file, 2 other file, 3 up, then a place's kind + 10 */
    const UiColor dark = UI_GREEN_DARK;
    switch (what) {
    case 0:
        ui_round(x, y + s * 0.12f, s * 0.46f, s * 0.2f, 3, c);
        ui_round(x, y + s * 0.22f, s, s * 0.64f, 4, c);
        break;
    case 1:
        ui_circle(x + s / 2, y + s / 2, s * 0.46f, c);
        ui_circle(x + s / 2, y + s / 2, s * 0.30f, ui_mix(c, UI_WHITE, 0.35f));
        ui_circle(x + s / 2, y + s / 2, s * 0.12f, dark);
        break;
    case 2:
        ui_round(x + s * 0.18f, y + s * 0.04f, s * 0.64f, s * 0.9f, 4, ui_alpha(c, 0.55f));
        break;
    case 3:
        ui_line(x + s * 0.62f, y + s * 0.18f, x + s * 0.3f, y + s * 0.5f, s * 0.12f, c);
        ui_line(x + s * 0.3f, y + s * 0.5f, x + s * 0.62f, y + s * 0.82f, s * 0.12f, c);
        break;
    case 10 + PK_LIBRARY:
        ui_circle(x + s / 2, y + s / 2, s * 0.46f, c);
        ui_circle(x + s / 2, y + s / 2, s * 0.14f, dark);
        ui_ring(x + s / 2, y + s / 2, s * 0.32f, s * 0.32f, 0, 1.5f, ui_alpha(dark, 0.6f));
        break;
    case 10 + PK_HOME:
        ui_line(x + s * 0.08f, y + s * 0.52f, x + s * 0.5f, y + s * 0.12f, s * 0.11f, c);
        ui_line(x + s * 0.5f, y + s * 0.12f, x + s * 0.92f, y + s * 0.52f, s * 0.11f, c);
        ui_round(x + s * 0.2f, y + s * 0.48f, s * 0.6f, s * 0.42f, 3, c);
        ui_round(x + s * 0.42f, y + s * 0.62f, s * 0.16f, s * 0.28f, 2, dark);
        break;
    case 10 + PK_FOLDER:
        icon(x, y, s, 0, c);
        break;
    case 10 + PK_ROOT:
    case 10 + PK_DISK:
        ui_round(x, y + s * 0.28f, s, s * 0.46f, 5, c);
        ui_circle(x + s * 0.8f, y + s * 0.51f, s * 0.07f, UI_GREEN_HI);
        ui_rect(x + s * 0.12f, y + s * 0.48f, s * 0.42f, s * 0.06f, dark);
        break;
    case 10 + PK_REMOVABLE:
        ui_round(x + s * 0.12f, y + s * 0.3f, s * 0.62f, s * 0.42f, 4, c);
        ui_round(x + s * 0.74f, y + s * 0.38f, s * 0.2f, s * 0.26f, 2, ui_mix(c, UI_WHITE, 0.3f));
        break;
    case 10 + PK_NETWORK:
        ui_round(x + s * 0.1f, y + s * 0.1f, s * 0.8f, s * 0.5f, 5, c);
        ui_rect(x + s * 0.46f, y + s * 0.6f, s * 0.08f, s * 0.2f, c);
        ui_rect(x + s * 0.12f, y + s * 0.8f, s * 0.76f, s * 0.07f, c);
        break;
    case 10 + PK_SYSTEM:
        ui_round(x + s * 0.06f, y + s * 0.16f, s * 0.88f, s * 0.64f, 4, c);
        ui_rect(x + s * 0.06f, y + s * 0.28f, s * 0.88f, s * 0.07f, dark);
        ui_rect(x + s * 0.2f, y + s * 0.46f, s * 0.6f, s * 0.07f, dark);
        ui_rect(x + s * 0.2f, y + s * 0.6f, s * 0.4f, s * 0.07f, dark);
        break;
    case 10 + PK_OPTICAL:
        ui_ring(x + s / 2, y + s / 2, s * 0.42f, s * 0.42f, 0, s * 0.1f, c);
        ui_circle(x + s / 2, y + s / 2, s * 0.1f, c);
        break;
    default:
        break;
    }
}

/* a panel the size of the lists' (list_begin), brighter while focused */
static void panel(float x, float y, float w, float h, bool focused)
{
    ui_round(x - 14, y - 14, w + 28, h + 28, 14, UI_PANEL);
    ui_round_outline(x - 14, y - 14, w + 28, h + 28, 14, focused ? 2 : 1.5f,
                     ui_alpha(focused ? UI_GREEN : UI_GREEN_DIM, focused ? 0.75f : 0.35f));
}

static void sel_bar(float x, float y, float w, float h, bool focused)
{
    const float pulse = focused ? 0.75f + 0.25f * sinf((float)ui_time() * 4) : 0.45f;
    ui_round(x - 6, y + 3, w + 12, h - 6, 8, ui_alpha(UI_GREEN, 0.22f * pulse));
    ui_round_outline(x - 6, y + 3, w + 12, h - 6, 8, 2, ui_alpha(UI_GREEN_HI, 0.8f * pulse));
    ui_rect(x - 6, y + 9, 4, h - 18, focused ? UI_GREEN_HI : UI_GREEN_DIM);
}

static void scroll_bar(float x, float y, float h, int count, int visible, int scroll)
{
    if (count <= visible) {
        return;
    }
    const float bh = h * visible / count, by = y + (h - bh) * scroll / (count - visible);
    ui_round(x, y, 4, h, 2, ui_alpha(UI_GREEN, 0.15f));
    ui_round(x, by, 4, bh, 2, ui_alpha(UI_GREEN, 0.8f));
}

/* keeps sel in [0, n) and on screen, scroll in range */
static void keep_visible(int *sel, int *scroll, int n, int visible, bool moved)
{
    if (*sel >= n) {
        *sel = n - 1;
    }
    if (*sel < 0) {
        *sel = 0;
    }
    if (moved) {
        if (*sel < *scroll) {
            *scroll = *sel;
        }
        if (*sel >= *scroll + visible) {
            *scroll = *sel - visible + 1;
        }
    }
    if (*scroll > n - visible) {
        *scroll = n - visible;
    }
    if (*scroll < 0) {
        *scroll = 0;
    }
}

/* the shown rows of the folder: -1 the folder above, else an entry */
static int rows_of(int *map, int cap)
{
    int n = 0;
    map[n++] = -1;
    for (int i = 0; i < B.cur.n && n < cap; i++) {
        if (B.cur.e[i].dir || B.cur.e[i].match || B.all) {
            map[n++] = i;
        }
    }
    return n;
}

static void go_up(void)
{
    char up[PATH_MAX_B];
    parent(B.cwd, up, sizeof(up));
#ifdef __ANDROID__
    /* the storage's own folders (/storage, /storage/emulated) can't be
     * read: a place's top is a root */
    if (!strcmp(up, "/storage") || !strcmp(up, "/storage/emulated") || !strcmp(up, "/mnt/media_rw")) {
        up[0] = 0;
    }
#endif
    char from[PATH_MAX_B];
    snprintf(from, sizeof(from), "%s", base_name(B.cwd));
    if (!up[0]) {
        /* a root: the places, with it selected */
        const char *was = B.cwd;
        for (int i = 0; i < B.nplaces; i++) {
            if (same_path(B.places[i].path, was)) {
                B.psel = i;
            }
        }
    }
    open_dir(up, up[0] ? from : NULL);
}

static void choose_dir(const char *path)
{
    SDL_DialogFileCallback cb = B.cb;
    void *ud = B.ud;
    dash_pop();
    if (cb) {
        const char *list[2] = {path, NULL};
        cb(ud, list, 0);
    }
}

#ifdef NET_FOLDER
/* a field typed into over the screen: a network folder's path, then, where
 * its computer asks who, a user and a password */
static bool net_typing(void)
{
    return D.edit_key && (!strcmp(D.edit_key, NET_FOLDER) || !strcmp(D.edit_key, NET_USER) ||
                          !strcmp(D.edit_key, NET_PASS));
}

#define NET_PW 640.0f       /* the field's panel without the on-screen keyboard */
#define NET_PH 150.0f
#define NET_PY 96.0f

static void net_edit(const char *key, const char *text)
{
    /* (the panel is over where a phone's keyboard comes up: the system moves
     * the picture up by what it covers of it, nothing) */
    const float s = ui_scale();
    const SDL_Rect r = {ui_ox() + (int)((ui_w() - NET_PW) / 2 * s), (int)(NET_PY * s), (int)(NET_PW * s),
                        (int)(NET_PH * s)};
    dash_edit_begin_login(key, text, !strcmp(key, NET_PASS), &r);
}

/* the path typed starts at a computer already in the library, if any */
static void net_folder_edit(void)
{
    const char *v[16];
    char at[PATH_MAX_B] = NET_START;
    const size_t k = sizeof(NET_START) - 1;
    const int n = cfg_all(&D.global, "gamedir", v, 16);
    for (int i = 0; i < n; i++) {
        const char *e = !strncmp(v[i], NET_START, k) ? strchr(v[i] + k, SEP) : NULL;
        if (e) {
            snprintf(at, sizeof(at), "%.*s", (int)(e + 1 - v[i]), v[i]);
        }
    }
    net_edit(NET_FOLDER, at);
}

/* the folder open can't be: its computer asks who */
static void net_ask(void)
{
#ifdef NC_HAVE_SMB
    char server[128];
    if (B.cur.failed && nc_share_state(B.cwd) == NC_SHARE_LOGIN && !net_typing() &&
        nc_share_server(B.cwd, server, sizeof(server))) {
        if (!strcmp(server, B.asked)) {
            char no[300];
            snprintf(no, sizeof(no), T(S_BR_NET_WRONG), server);
            dash_toast(no);         /* (what was typed for it isn't right) */
        }
        net_edit(NET_USER, B.user);
    }
#endif
}

/* what was typed: taken, or left */
static void net_typed(bool taken)
{
    char p[PATH_MAX_B];
    snprintf(p, sizeof(p), "%s", D.edit_tmp);
    const char *key = D.edit_key;
    dash_edit_end();
    if (!strcmp(key, NET_FOLDER)) {
#ifdef NC_HAVE_SMB
        char at[PATH_MAX_B];
        if (taken && nc_share_tidy(p, at, sizeof(at))) {
            open_dir(at, NULL);
        }
#else
        tidy(p);
        const char *share = !strncmp(p, "\\\\", 2) ? strchr(p + 2, '\\') : NULL;
        if (taken && share && share[1]) {
            open_dir(p, NULL);
        }
#endif
        return;
    }
#ifdef NC_HAVE_SMB
    char server[128];
    if (!nc_share_server(B.cwd, server, sizeof(server))) {
        return;
    }
    if (!taken || (!strcmp(key, NET_USER) && !p[0])) {
        nc_share_login(server, "", "");     /* (a guest again) */
        cfg_set(&D.global, "ui.browse", "");
        open_dir("", NULL);
    } else if (!strcmp(key, NET_USER)) {
        snprintf(B.user, sizeof(B.user), "%s", p);
        net_edit(NET_PASS, "");
    } else {
        nc_share_login(server, B.user, p);
        snprintf(B.asked, sizeof(B.asked), "%s", server);
        snprintf(p, sizeof(p), "%s", B.cwd);
        open_dir(p, NULL);
    }
#endif
}

/* the field over the screen, with the on-screen keyboard when a gamepad
 * opened it; the hints are its own */
static void net_panel(In *osk, bool started)
{
    if (started) {
        /* (the press that chose the place isn't a key's) */
        memset(osk, 0, sizeof(*osk));
        osk->mx = osk->my = -1;
        osk->pad = D.in.pad;
    }
    char label[200], server[128] = "";
#ifdef NC_HAVE_SMB
    nc_share_server(B.cwd, server, sizeof(server));
#endif
    if (!strcmp(D.edit_key, NET_FOLDER)) {
        snprintf(label, sizeof(label), "%s", T(S_BR_NET_FOLDER));
    } else {
        snprintf(label, sizeof(label), T(strcmp(D.edit_key, NET_PASS) ? S_BR_NET_USER : S_BR_NET_PASS), server);
    }
    bool done, left = false;
    if (D.edit_osk) {
        done = dash_text_panel(osk, label);
    } else {
        const float px = (ui_w() - NET_PW) / 2;
        ui_rect(0, 0, ui_w(), ui_h(), ui_alpha(UI_BLACK, 0.55f));
        ui_round(px, NET_PY, NET_PW, NET_PH, 14, (UiColor){0x08, 0x16, 0x05, 0xFF});
        ui_round_outline(px, NET_PY, NET_PW, NET_PH, 14, 1.5f, ui_alpha(UI_GREEN, 0.6f));
        ui_text_fit(px + 30, NET_PY + 24, label, 22, UI_FONT_BOLD, UI_GREEN_HI, UI_ALIGN_LEFT, NET_PW - 60);
        ui_round(px + 30, NET_PY + 68, NET_PW - 60, 52, 8, (UiColor){0x04, 0x0C, 0x02, 0xFF});
        dash_edit_draw(px + 44, NET_PW - 88, NET_PY + 80, 24, false);
        const bool out = osk->mx < px || osk->mx >= px + NET_PW || osk->my < NET_PY || osk->my >= NET_PY + NET_PH;
        done = osk->key == SDLK_RETURN || osk->key == SDLK_KP_ENTER;
        left = !done && (osk->back || (osk->click && out));
    }
#ifdef _WIN32
    for (char *c = D.edit_tmp; *c && !strcmp(D.edit_key, NET_FOLDER); c++) {
        *c = *c == '/' ? '\\' : *c;     /* (the keyboard's one slash) */
    }
#endif
    if (done || left) {
        net_typed(done);
        return;
    }
    D.in = *osk;    /* the hints' glyphs: the input's own */
    dash_text_hints(osk);
}
#endif

static void choose_file(const char *path)
{
    if (B.games) {
        add_file(path);
        return;
    }
    SDL_DialogFileCallback cb = B.cb;
    void *ud = B.ud;
    dash_pop();
    if (cb) {
        const char *list[2] = {path, NULL};
        cb(ud, list, 0);
    }
}

void scr_browse(void)
{
    const float W = ui_w(), H = ui_h();
    poll_ready();
    sys_poll();
    draw_header(B.title, B.cwd[0] ? B.cwd : T(S_BR_PLACES));
    const bool asked = D.ask != NULL;
#ifdef NET_FOLDER
    const bool typing = net_typing();
    In osk = D.in;
    if (typing) {
        dash_text_take(&osk);
        dash_edit_keys();       /* (a keyboard's typing) */
    }
#endif
    In in = D.in;
    if (asked) {
        memset(&in, 0, sizeof(in));
        in.mx = in.my = -1;
    }

    const float top = 196, bottom = H - 104;
    const float px = 74, pw = 330, fx = px + pw + 48, fw = W - fx - 74;
    const float prow = 58, frow = 54;

    /* the bar over the folder: its name, and adding it */
    const bool can_add_dir = (B.games || B.pick_dir) && B.cwd[0] && !B.cur.failed;
    const bool dir_in = B.games && can_add_dir && in_library(B.cwd, true);
    const char *add_this = B.pick_dir ? T(S_BR_USE_THIS) : T(S_BR_ADD_THIS);
    float bx = 0, bw = 0;
    {
        const char *name = B.cwd[0] ? base_name(B.cwd) : T(S_BR_PLACES);
        ui_text_fit(fx, 134, name, 28, UI_FONT_BOLD, UI_WHITE, UI_ALIGN_LEFT, fw * 0.55f);
        if (dir_in) {
            ui_text(fx + fw, 140, T(S_BR_IN_LIBRARY), 22, UI_FONT_REGULAR, UI_GREEN, UI_ALIGN_RIGHT);
        } else if (can_add_dir) {
            const char *t = add_this;
            const float gw = button_glyph_width(2, 30);
            bw = ui_text_width(t, 22, UI_FONT_BOLD) + gw + 44;
            bx = fx + fw - bw;
            const bool over = in.mx >= bx && in.mx < bx + bw && in.my >= 128 && in.my < 172;
            ui_capsule(bx, 128, bw, 44, over, 1);
            draw_button_glyph(bx + 12, 135, 2, 30);
            ui_capsule_text(bx + bw - 18, 138, t, 22, UI_FONT_BOLD, UI_WHITE, UI_ALIGN_RIGHT, bw - gw - 30);
            if (over && in.click) {
                in.click = false;
                in.x = true;
            }
        }
    }

    /* ---- the places */
    panel(px, top, pw, bottom - top, B.focus == 0);
    const int pvis = (int)((bottom - top) / prow);
    {
        bool moved = false;
        if (B.focus == 0 && B.nplaces) {
            if (in.up) {
                B.psel = (B.psel + B.nplaces - 1) % B.nplaces;
                moved = true;
            }
            if (in.down) {
                B.psel = (B.psel + 1) % B.nplaces;
                moved = true;
            }
            if (in.lb || in.rb) {
                B.psel += in.lb ? -pvis : pvis;
                B.psel = B.psel < 0 ? 0 : B.psel >= B.nplaces ? B.nplaces - 1 : B.psel;
                moved = true;
            }
        }
        if (in.wheel && in.mx >= px && in.mx < px + pw && in.my >= top && in.my < bottom) {
            B.pscroll -= (int)in.wheel;
        }
        keep_visible(&B.psel, &B.pscroll, B.nplaces, pvis, moved);
        ui_clip(px - 12, top - 4, pw + 24, bottom - top + 8);
        for (int r = 0; r < pvis && B.pscroll + r < B.nplaces; r++) {
            const int i = B.pscroll + r;
            const Place *pl = &B.places[i];
            const float y = top + r * prow;
            const bool over = in.mx >= px && in.mx < px + pw && in.my >= y && in.my < y + prow;
            if (over && in.moved) {
                B.psel = i;
                B.focus = 0;
            }
            const bool s = B.psel == i;
            if (s) {
                sel_bar(px, y, pw, prow, B.focus == 0);
            }
            if (i > 0 && B.places[i - 1].section != pl->section) {
                ui_rect(px + 8, y + 1, pw - 16, 1, ui_alpha(UI_GREEN, 0.25f));
            }
            icon(px + 8, y + 15, 28, 10 + pl->kind, s ? UI_GREEN_HI : UI_GREEN);
            ui_text_fit(px + 48, pl->sub[0] ? y + 6 : y + 15, pl->name, 22, s ? UI_FONT_BOLD : UI_FONT_REGULAR,
                        s ? UI_WHITE : UI_GREY, UI_ALIGN_LEFT, pw - 56);
            ui_text_fit(px + 48, y + 32, pl->sub, 15, UI_FONT_REGULAR, ui_alpha(UI_GREY, 0.85f), UI_ALIGN_LEFT, pw - 56);
            if ((over && in.click) || (s && B.focus == 0 && in.ok)) {
                in.click = in.ok = false;
                B.psel = i;
                if (pl->kind == PK_SYSTEM) {
                    sys_pick();
#ifdef NET_FOLDER
                } else if (!strcmp(pl->path, NET_FOLDER)) {
                    net_folder_edit();
#endif
                } else {
                    open_dir(pl->path, NULL);
                }
            }
        }
        ui_unclip();
        scroll_bar(px + pw + 6, top, bottom - top, B.nplaces, pvis, B.pscroll);
    }

    /* ---- the folder */
    panel(fx, top, fw, bottom - top, B.focus == 1);
    const int fvis = (int)((bottom - top) / frow);
    static int map[65536];
    int nrows = 0;
    if (!B.cwd[0]) {
        ui_text(fx + fw / 2, top + (bottom - top) / 2 - 30, T(S_BR_PICK_PLACE), 24, UI_FONT_REGULAR, UI_GREY,
                UI_ALIGN_CENTER);
    } else if (B.loading) {
        nrows = 1;
        map[0] = -1;
        if (ui_time() - B.loading_since > 0.15) {
            const float cx = fx + fw / 2, cy = top + (bottom - top) / 2;
            ui_ring(cx, cy - 20, 22, 22, (float)ui_time() * 5, 4, UI_GREEN);
            ui_text(cx, cy + 14, T(S_BR_READING), 22, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_CENTER);
        }
    } else {
        nrows = rows_of(map, (int)(sizeof(map) / sizeof(map[0])));
    }
    if (nrows) {
        bool moved = false;
        if (B.focus == 1) {
            if (in.up) {
                B.fsel = (B.fsel + nrows - 1) % nrows;
                moved = true;
            }
            if (in.down) {
                B.fsel = (B.fsel + 1) % nrows;
                moved = true;
            }
            if (in.lb || in.rb) {
                B.fsel += in.lb ? -fvis : fvis;
                B.fsel = B.fsel < 0 ? 0 : B.fsel >= nrows ? nrows - 1 : B.fsel;
                moved = true;
            }
        }
        if (in.wheel && in.mx >= fx && in.mx < fx + fw && in.my >= top && in.my < bottom) {
            B.fscroll -= (int)in.wheel;
        }
        keep_visible(&B.fsel, &B.fscroll, nrows, fvis, moved || B.snap);
        B.snap = false;
        ui_clip(fx - 12, top - 4, fw + 24, bottom - top + 8);
        for (int r = 0; r < fvis && B.fscroll + r < nrows; r++) {
            const int row = B.fscroll + r, ei = map[row];
            const float y = top + r * frow;
            const bool over = in.mx >= fx && in.mx < fx + fw && in.my >= y && in.my < y + frow;
            if (over && in.moved) {
                B.fsel = row;
                B.focus = 1;
            }
            const bool s = B.fsel == row;
            if (s) {
                sel_bar(fx, y, fw, frow, B.focus == 1);
            }
            const UiColor ic = s ? UI_GREEN_HI : UI_GREEN;
            char path[PATH_MAX_B * 2] = "";
            if (ei < 0) {
                icon(fx + 8, y + 13, 28, 3, ic);
                ui_text(fx + 50, y + 13, T(S_BR_UP), 24, s ? UI_FONT_BOLD : UI_FONT_REGULAR, s ? UI_WHITE : UI_GREY,
                        UI_ALIGN_LEFT);
            } else {
                const Entry *e = &B.cur.e[ei];
                join(path, sizeof(path), B.cwd, e->name);
                const bool lib = B.games && !dir_in && (e->dir || e->match) && in_library(path, e->dir);
                icon(fx + 8, y + 13, 28, e->dir ? 0 : e->match ? 1 : 2, e->dir || e->match ? ic : UI_GREY);
                float right = fw - 12;
                if (!e->dir) {
                    char sz[32];
                    fmt_size(e->size, sz, sizeof(sz));
                    right -= ui_text(fx + right, y + 15, sz, 20, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_RIGHT) + 18;
                }
                if (lib) {
                    right -= ui_text(fx + right, y + 15, T(S_BR_IN_LIBRARY), 18, UI_FONT_REGULAR, UI_GREEN,
                                     UI_ALIGN_RIGHT) + 18;
                }
                ui_text_fit(fx + 50, y + 13, e->name, 24, s ? UI_FONT_BOLD : UI_FONT_REGULAR,
                            s ? UI_WHITE : e->dir || e->match ? UI_GREY : ui_alpha(UI_GREY, 0.6f), UI_ALIGN_LEFT,
                            right - 54);
            }
            if ((over && in.click) || (s && B.focus == 1 && in.ok)) {
                in.click = in.ok = false;
                B.fsel = row;
                if (ei < 0) {
                    go_up();
                    break;
                } else if (B.cur.e[ei].dir) {
                    open_dir(path, NULL);
                    break;
                } else {
                    choose_file(path);
                    if (dash_top() != SCR_BROWSE) {
                        return;
                    }
                }
            }
        }
        ui_unclip();
        scroll_bar(fx + fw + 6, top, bottom - top, nrows, fvis, B.fscroll);
        if (!B.loading && nrows == 1) {
            char why[400];
            snprintf(why, sizeof(why), "%s", B.cur.failed ? T(S_BR_NO_ACCESS) : T(S_BR_EMPTY));
#ifdef NC_HAVE_SMB
            char server[128];
            if (B.cur.failed && nc_share_server(B.cwd, server, sizeof(server))) {
                const NcShareState s = nc_share_state(B.cwd);
                if (s == NC_SHARE_AWAY || s == NC_SHARE_NONE) {
                    snprintf(why, sizeof(why), T(s == NC_SHARE_AWAY ? S_BR_NET_AWAY : S_BR_NET_NONE), server);
                }
            }
#endif
            ui_text_fit(fx + fw / 2, top + (bottom - top) / 2 - 10, why, 22, UI_FONT_REGULAR, UI_GREY,
                        UI_ALIGN_CENTER, fw - 40);
        }
    }

    /* ---- the rest of the buttons */
    if (in.left && B.focus == 1) {
        B.focus = 0;
    } else if (in.right && B.focus == 0 && B.cwd[0]) {
        B.focus = 1;
    }
    if (in.x && can_add_dir && !B.loading) {
        if (B.pick_dir) {
            choose_dir(B.cwd);
            return;
        }
        add_folder(B.cwd);
    }
    if (in.y && B.exts[0]) {
        B.all = !B.all;
        B.fsel = B.fsel > 0 ? 0 : B.fsel;
    }
    if (in.back) {
        if (B.focus == 1 && B.cwd[0]) {
            go_up();
        } else {
            dash_pop();
            return;
        }
    }

#ifdef NET_FOLDER
    if (net_typing()) {
        net_panel(&osk, !typing);
        return;
    }
#endif

    /* the hints: what A does where it is */
    const char *a = T(S_SELECT);
    if (B.focus == 1 && B.cwd[0] && nrows && B.fsel < nrows && map[B.fsel] >= 0 && !B.loading) {
        const Entry *e = &B.cur.e[map[B.fsel]];
        a = e->dir ? T(S_BR_OPEN) : B.games ? T(S_BR_ADD) : T(S_SELECT);
    } else {
        a = T(S_BR_OPEN);
    }
    draw_hints(a, T(S_BACK), can_add_dir && !dir_in ? add_this : NULL,
               B.exts[0] ? (B.all ? T(S_BR_FEWER_FILES) : T(S_BR_ALL_FILES)) : NULL);
}
