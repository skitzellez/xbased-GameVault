/*
 * xbased native core — a game folder as a disc (fold_image.h).
 *
 * The image is laid out as an XDVDFS writer would: the volume descriptor at
 * sector 32, then each folder's directory table (a binary tree of its
 * names, case-insensitive, the root entry first; an entry never across a
 * sector's end), then the files, each from a sector of its own. The tables
 * and descriptor live in memory; a file's sectors are read from the file
 * (its descriptor opened when first read, a few kept open). A Chihiro
 * game's GD-ROM is read the same way: the folders of its image's FATX
 * volume (arcade/fatx.h), each file's sectors from its clusters.
 */
#include "native/core/fold_image.h"
#include "native/core/cci_image.h"
#include "native/arcade/chihiro.h"
#include "native/arcade/fatx.h"
#include "native/arcade/gdrom.h"
#include "native/core/nc.h"
#include "native/core/xdvdfs.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#endif

#include "native/net/share.h"

#define MAX_FOLDS 4
#define FD_CACHE 8
#define SECTOR NC_XDVDFS_SECTOR

typedef struct Node {
    char name[256];
    char *host;                 /* the file's path (the file list takes it) */
    uint32_t cluster;           /* a GD-ROM's file: its first */
    bool dir;
    uint64_t size;              /* a file's bytes, a folder's table's */
    uint32_t sector;
    struct Node *kids;
    unsigned nkids;
} Node;

typedef struct {
    char *host;
    uint32_t sector, size, cluster;
} FFile;

typedef struct {
    int fd;                     /* the default.xbe's: the key (-1: free) */
    uint8_t *meta;              /* sectors [0, meta_sectors): descriptor and tables */
    uint32_t meta_sectors;
    FFile *files;               /* by sector */
    unsigned nfiles;
    NcFatx *vol;                /* a GD-ROM's: its files read from it */
    uint64_t size;
    pthread_mutex_t mu;
    int cache_fd[FD_CACHE];
    unsigned cache_file[FD_CACHE], next;
} Fold;

static Fold g_fold[MAX_FOLDS] = {{-1}, {-1}, {-1}, {-1}};
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

static Fold *find(int fd)
{
    for (int i = 0; i < MAX_FOLDS; i++) {
        if (fd >= 0 && g_fold[i].fd == fd) {
            return &g_fold[i];
        }
    }
    return NULL;
}

static int name_cmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        const int x = toupper((unsigned char)*a), y = toupper((unsigned char)*b);
        if (x != y || !x) {
            return x - y;
        }
    }
}

static int node_cmp(const void *a, const void *b)
{
    return name_cmp(((const Node *)a)->name, ((const Node *)b)->name);
}

static void node_free(Node *n)
{
    for (unsigned i = 0; i < n->nkids; i++) {
        node_free(&n->kids[i]);
    }
    free(n->kids);
    free(n->host);
}

/* A folder's entries (files under 4 GiB, names up to 255 bytes), sorted;
 * its subfolders' too. */
static bool scan(Node *dir, const char *path, unsigned depth, unsigned *count)
{
    DIR *d = opendir(path);
    if (!d) {
        return false;
    }
    struct dirent *de;
    unsigned cap = 0;
    while ((de = readdir(d))) {
        const size_t nl = strlen(de->d_name);
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") || nl > 255) {
            continue;
        }
        char p[1024];
        if ((size_t)snprintf(p, sizeof(p), "%s/%s", path, de->d_name) >= sizeof(p)) {
            continue;
        }
        struct stat st;
        if (stat(p, &st) || (!S_ISDIR(st.st_mode) && (uint64_t)st.st_size >= 0xFFFFFFFFull)) {
            continue;
        }
        if (dir->nkids == cap) {
            cap = cap ? cap * 2 : 16;
            Node *k = realloc(dir->kids, cap * sizeof(Node));
            if (!k) {
                break;
            }
            dir->kids = k;
        }
        Node *n = &dir->kids[dir->nkids++];
        memset(n, 0, sizeof(*n));
        memcpy(n->name, de->d_name, nl + 1);
        n->dir = S_ISDIR(st.st_mode);
        if (n->dir) {
            if (depth < 32) {
                scan(n, p, depth + 1, count);
            }
        } else {
            n->host = strdup(p);
            n->size = (uint64_t)st.st_size;
        }
        ++*count;
    }
    closedir(d);
    if (dir->nkids) {
        qsort(dir->kids, dir->nkids, sizeof(Node), node_cmp);
    }
    return true;
}

/* A GD-ROM's folder (its first cluster), as scan does a host folder's */
static bool scan_fatx(Node *dir, NcFatx *v, uint32_t cluster, unsigned depth, unsigned *count)
{
    NcFatxEntry *l;
    const int n = nc_fatx_list(v, cluster, &l);
    if (n < 0) {
        return false;
    }
    dir->kids = n ? calloc((size_t)n, sizeof(Node)) : NULL;
    for (int i = 0; i < n && dir->kids; i++) {
        Node *k = &dir->kids[dir->nkids++];
        snprintf(k->name, sizeof(k->name), "%s", l[i].name);
        k->dir = l[i].dir;
        k->cluster = l[i].cluster;
        k->size = l[i].size;
        if (k->dir && depth < 32) {
            scan_fatx(k, v, l[i].cluster, depth + 1, count);
        }
        ++*count;
    }
    free(l);
    if (dir->nkids) {
        qsort(dir->kids, dir->nkids, sizeof(Node), node_cmp);
    }
    return n == 0 || dir->kids != NULL;
}

static uint32_t entry_len(const Node *n)
{
    return (14u + (uint32_t)strlen(n->name) + 3u) & ~3u;
}

/* The table's entries in the order they're written: the binary tree over
 * the sorted names, each subtree's root before it (the root at offset 0). */
static void tree_order(const Node *dir, unsigned lo, unsigned hi, unsigned *order, unsigned *n)
{
    if (lo >= hi) {
        return;
    }
    const unsigned mid = lo + (hi - lo) / 2;
    order[(*n)++] = mid;
    tree_order(dir, lo, mid, order, n);
    tree_order(dir, mid + 1, hi, order, n);
}

/* A folder's table: its bytes in *out (size in dir->size, whole sectors) */
static bool table_build(Node *dir, uint8_t **out)
{
    if (!dir->nkids) {
        dir->size = SECTOR;
        *out = malloc(SECTOR);
        if (*out) {
            memset(*out, 0xFF, SECTOR);
        }
        return *out != NULL;
    }
    unsigned *order = malloc(dir->nkids * sizeof(unsigned)), n = 0;
    uint32_t *off = malloc(dir->nkids * sizeof(uint32_t));
    if (!order || !off) {
        free(order);
        free(off);
        return false;
    }
    tree_order(dir, 0, dir->nkids, order, &n);
    /* offsets: an entry that would cross a sector's end starts the next */
    uint32_t at = 0;
    for (unsigned i = 0; i < n; i++) {
        const uint32_t len = entry_len(&dir->kids[order[i]]);
        if (at / SECTOR != (at + len - 1) / SECTOR) {
            at = (at / SECTOR + 1) * SECTOR;
        }
        off[order[i]] = at;
        at += len;
    }
    const uint32_t size = (at + SECTOR - 1) / SECTOR * SECTOR;
    /* an entry's links are 16 bits, in units of 4 bytes: a table past
     * 256 KiB (thousands of files in one folder) can't name its entries,
     * and was written with links cut short (files not found, or others) */
    uint8_t *t = at <= 0x40000u ? malloc(size) : NULL;
    if (!t) {
        if (at > 0x40000u) {
            nc_log("xbased-native", "disc: the folder %s has more files (%u) than a disc's folder can list",
                   dir->name[0] ? dir->name : "of the game", dir->nkids);
        }
        free(order);
        free(off);
        return false;
    }
    memset(t, 0xFF, size);
    /* each node's children in the tree: the middles of its halves */
    struct Range {
        unsigned lo, hi;
    } *st = malloc(dir->nkids * sizeof(struct Range));
    unsigned sp = 0;
    if (st) {
        st[sp++] = (struct Range){0, dir->nkids};
    }
    while (sp) {
        const struct Range r = st[--sp];
        const unsigned mid = r.lo + (r.hi - r.lo) / 2;
        const Node *k = &dir->kids[mid];
        uint8_t *e = t + off[mid];
        const unsigned lmid = r.lo + (mid - r.lo) / 2, rmid = mid + 1 + (r.hi - mid - 1) / 2;
        const uint16_t left = mid > r.lo ? (uint16_t)(off[lmid] / 4) : 0;
        const uint16_t right = mid + 1 < r.hi ? (uint16_t)(off[rmid] / 4) : 0;
        const uint32_t sec = k->sector, sz = (uint32_t)k->size;
        const size_t nl = strlen(k->name);
        memset(e, 0, entry_len(k));
        memcpy(e, &left, 2);
        memcpy(e + 2, &right, 2);
        memcpy(e + 4, &sec, 4);
        memcpy(e + 8, &sz, 4);
        e[12] = k->dir ? 0x10 : 0x20;       /* directory, or archive */
        e[13] = (uint8_t)nl;
        memcpy(e + 14, k->name, nl);
        /* the padding after the name: 0xFF, as writers leave it */
        memset(e + 14 + nl, 0xFF, entry_len(k) - 14 - nl);
        if (mid > r.lo) {
            st[sp++] = (struct Range){r.lo, mid};
        }
        if (mid + 1 < r.hi) {
            st[sp++] = (struct Range){mid + 1, r.hi};
        }
    }
    free(st);
    free(order);
    free(off);
    dir->size = size;
    *out = t;
    return true;
}

/* the tables' sizes, then sectors: each folder's table (sectors from *next) */
static bool tables_size(Node *dir, uint32_t *next)
{
    uint8_t *t;
    if (!table_build(dir, &t)) {      /* the size only: built again once sectors are known */
        return false;
    }
    free(t);
    dir->sector = *next;
    *next += (uint32_t)(dir->size / SECTOR);
    for (unsigned i = 0; i < dir->nkids; i++) {
        if (dir->kids[i].dir && !tables_size(&dir->kids[i], next)) {
            return false;
        }
    }
    return true;
}

static void files_place(Node *dir, uint32_t *next, FFile *files, unsigned *n)
{
    for (unsigned i = 0; i < dir->nkids; i++) {
        Node *k = &dir->kids[i];
        if (!k->dir) {
            k->sector = k->size ? *next : 0;
            *next += (uint32_t)((k->size + SECTOR - 1) / SECTOR);
            if (k->size) {
                files[(*n)++] = (FFile){k->host, k->sector, (uint32_t)k->size, k->cluster};
                k->host = NULL;                 /* the file list owns it now */
            }
        } else {
            files_place(k, next, files, n);
        }
    }
}

/* the tables, written where their sectors are (their entries' sectors known) */
static bool tables_write_all(Node *dir, uint8_t *meta)
{
    uint8_t *t;
    if (!table_build(dir, &t)) {
        return false;
    }
    memcpy(meta + (uint64_t)dir->sector * SECTOR, t, dir->size);
    free(t);
    for (unsigned i = 0; i < dir->nkids; i++) {
        if (dir->kids[i].dir && !tables_write_all(&dir->kids[i], meta)) {
            return false;
        }
    }
    return true;
}

/* The last game folder's default.xbe nc_fold_xbe_path named: the folder
 * itself when the descriptor's own path can't be read back (on the Xbox,
 * D:\DevelopmentFiles\... came back as a path its folder couldn't be
 * opened from, and the game "isn't an Xbox disc") */
static char g_last_xbe[1024];

static bool dir_of(const char *path, char *out, size_t cap)
{
    snprintf(out, cap, "%s", path);
    char *slash = strrchr(out, '/'), *bs = strrchr(out, '\\');
    if (bs > slash) {
        slash = bs;
    }
    if (!slash) {
        return false;
    }
    *slash = 0;
    return true;
}

static bool dir_readable(const char *dir)
{
    DIR *d = opendir(dir);
    if (d) {
        closedir(d);
    }
    return d != NULL;
}

#ifdef _WIN32
/* The path of h's file on a drive letter, where the system won't say the
 * drive: the Xbox app's sandbox refuses it (ERROR_ACCESS_DENIED for
 * VOLUME_NAME_DOS) but gives the path on the volume, and a game folder in
 * its LocalState never booted. The drive whose same path opens this very
 * file (its volume and file ID). 0: none. */
static DWORD drive_path(HANDLE h, char *out, size_t cap)
{
    char rest[MAX_PATH * 4];
    FILE_ID_INFO a, b;
    const DWORD n = GetFinalPathNameByHandleA(h, rest, sizeof(rest), VOLUME_NAME_NONE);
    if (!n || n >= sizeof(rest) || rest[0] != '\\' ||
        !GetFileInformationByHandleEx(h, FileIdInfo, &a, sizeof(a))) {
        return 0;
    }
    for (char d = 'A'; d <= 'Z'; d++) {
        const int m = snprintf(out, cap, "%c:%s", d, rest);
        if (m <= 0 || (size_t)m >= cap) {
            return 0;
        }
        HANDLE t = CreateFileA(out, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        if (t == INVALID_HANDLE_VALUE) {
            continue;
        }
        const bool same = GetFileInformationByHandleEx(t, FileIdInfo, &b, sizeof(b)) &&
                          a.VolumeSerialNumber == b.VolumeSerialNumber &&
                          !memcmp(&a.FileId, &b.FileId, sizeof(a.FileId));
        CloseHandle(t);
        if (same) {
            return (DWORD)m;
        }
    }
    return 0;
}
#endif

/* An open file's path, from the descriptor */
static bool fd_path_os(int fd, char *out, size_t cap)
{
    if (nc_share_fd_path(fd, out, cap)) {
        return true;
    }
#ifdef _WIN32
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    char p[MAX_PATH * 4];
    DWORD n = h != INVALID_HANDLE_VALUE ? GetFinalPathNameByHandleA(h, p, sizeof(p), 0) : 0;
    if ((!n || n >= sizeof(p)) && h != INVALID_HANDLE_VALUE) {
        n = drive_path(h, p, sizeof(p));
    }
    if (!n || n >= sizeof(p)) {
        return false;
    }
    const char *s = p;
    char unc[MAX_PATH * 4];
    if (!strncmp(s, "\\\\?\\UNC\\", 8)) {
        snprintf(unc, sizeof(unc), "\\\\%s", s + 8);    /* \\server\share\... */
        s = unc;
    } else if (!strncmp(s, "\\\\?\\", 4)) {
        s += 4;
    }
    snprintf(out, cap, "%s", s);
#elif defined(__APPLE__)
    char p[PATH_MAX];
    if (fcntl(fd, F_GETPATH, p) != 0) {
        return false;
    }
    snprintf(out, cap, "%s", p);
#else
    char link[64];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    const ssize_t n = readlink(link, out, cap - 1);
    if (n <= 0) {
        return false;
    }
    out[n] = 0;
#endif
    return true;
}

/* Game Vault: the disc's path as the app was given it (nc_fold_note_disc).
 * On the Xbox a file's path from its handle can't be had or opened again
 * (as for the game folders, fd_dir), so a Chihiro GD-ROM (.chd, .gdi, .cue)
 * went for an Xbox disc: "no XDVDFS volume found", boot failed (Ghost Squad,
 * Series X, 12-10). */
static char g_disc_named[1024];

void nc_fold_note_disc(const char *path)
{
    snprintf(g_disc_named, sizeof(g_disc_named), "%s", path ? path : "");
}

static bool same_file_size(int fd, const char *path)
{
    struct stat a, b;
    return fstat(fd, &a) == 0 && stat(path, &b) == 0 && a.st_size == b.st_size;
}

/* An open file's path: from the descriptor, else the disc's path the app
 * named (the same size: that file) */
static bool fd_path(int fd, char *out, size_t cap)
{
    if (fd_path_os(fd, out, cap) && same_file_size(fd, out)) {
        return true;
    }
    if (g_disc_named[0] && same_file_size(fd, g_disc_named)) {
        snprintf(out, cap, "%s", g_disc_named);
        return true;
    }
    return false;
}

bool nc_fold_fd_path(int fd, char *out, size_t cap)
{
    return fd_path(fd, out, cap);
}

/* The folder of an open file, from its descriptor */
static bool fd_dir_os(int fd, char *out, size_t cap)
{
    if (!fd_path(fd, out, cap)) {
        return false;
    }
    char *slash = strrchr(out, '/'), *bs = strrchr(out, '\\');
    if (bs > slash) {
        slash = bs;
    }
    if (!slash) {
        return false;
    }
    *slash = 0;
    return true;
}

/* The folder of an open file: its path, from the descriptor (else the
 * folder nc_fold_xbe_path named last) */
static bool fd_dir(int fd, char *out, size_t cap)
{
    const bool os = fd_dir_os(fd, out, cap);
    if (os && dir_readable(out)) {
        return true;
    }
    char last[1024];
    if (g_last_xbe[0] && dir_of(g_last_xbe, last, sizeof(last)) && dir_readable(last)) {
        nc_log("xbased-native", "disc: the game folder from its path %s (the file's own: %s)", last,
               os ? out : "none");
        snprintf(out, cap, "%s", last);
        return true;
    }
    nc_log("xbased-native", "disc: the game folder's path %s can't be opened", os ? out : "(none)");
    return false;
}


/* A Chihiro game's folder is the one with its boot.id: its program may be
 * in a folder of its own (Maximum Tune's A\V307.xbe), so a folder over the
 * program's that has the boot.id when that one hasn't. dir: MAX_DIR long. */
#define MAX_DIR 1024
static bool chihiro_root(char *dir)
{
    NcChihiroBootId id;
    char up[MAX_DIR];
    snprintf(up, sizeof(up), "%s", dir);
    for (int level = 0; level < 3; level++) {
        if (nc_chihiro_bootid_file(up, &id)) {
            snprintf(dir, MAX_DIR, "%s", up);
            return true;
        }
        char *b = strrchr(up, '/'), *b2 = strrchr(up, '\\');
        b = b2 > b ? b2 : b;
        if (!b) {
            return false;
        }
        *b = 0;
    }
    return false;
}

bool nc_fold_attach(int fd)
{
    char magic[4], dir[1024];
    if (fd < 0) {
        return false;
    }
    const bool xbe = pread(fd, magic, 4, 0) == 4 && !memcmp(magic, "XBEH", 4);
    /* or a Chihiro game's GD-ROM (its .cue, .gdi or .chd), or its image
     * already decrypted (a .bin, #639) */
    if (!xbe && (!fd_path(fd, dir, sizeof(dir)) || (!nc_gdrom_name(dir) && !nc_fatx_image_name(dir)))) {
        return false;
    }
    if (nc_fold_is(fd)) {
        return true;
    }
    NcFatx *vol = xbe ? NULL : nc_fatx_open_gdrom(dir);
    if (!xbe && !vol) {
        return false;
    }
    pthread_mutex_lock(&g_mu);
    if (find(fd)) {
        pthread_mutex_unlock(&g_mu);
        nc_fatx_close(vol);
        return true;
    }
    Fold *f = NULL;
    for (int i = 0; i < MAX_FOLDS && !f; i++) {
        f = g_fold[i].fd < 0 ? &g_fold[i] : NULL;
    }
    if (!f || (xbe && !fd_dir(fd, dir, sizeof(dir)))) {
        pthread_mutex_unlock(&g_mu);
        nc_fatx_close(vol);
        nc_log("xbased-native", "disc: a game folder can't be read (%s)", f ? "its path" : "too many open");
        return false;
    }
    if (xbe) {
        chihiro_root(dir);
    }
    Node root;
    memset(&root, 0, sizeof(root));
    unsigned count = 0;
    uint32_t next = 33;
    bool ok = (vol ? scan_fatx(&root, vol, nc_fatx_root(vol), 0, &count) : scan(&root, dir, 0, &count)) &&
              tables_size(&root, &next);
    const uint32_t meta_sectors = next;
    FFile *files = ok ? calloc(count ? count : 1, sizeof(FFile)) : NULL;
    unsigned nfiles = 0;
    uint8_t *meta = NULL;
    if (files) {
        files_place(&root, &next, files, &nfiles);
        meta = calloc(meta_sectors, SECTOR);
    }
    ok = ok && meta && tables_write_all(&root, meta);
    if (ok) {
        uint8_t *vd = meta + 32ull * SECTOR;
        static const char k_magic[] = "MICROSOFT*XBOX*MEDIA";
        memcpy(vd, k_magic, 20);
        memcpy(vd + 20, &root.sector, 4);
        const uint32_t rs = (uint32_t)root.size;
        memcpy(vd + 24, &rs, 4);
        memcpy(vd + 0x7EC, k_magic, 20);
    }
    node_free(&root);
    if (!ok) {
        for (unsigned i = 0; i < nfiles; i++) {
            free(files[i].host);
        }
        free(files);
        free(meta);
        pthread_mutex_unlock(&g_mu);
        nc_fatx_close(vol);
        nc_log("xbased-native", "disc: the game %s %s can't be read", vol ? "disc" : "folder", dir);
        return false;
    }
    memset(f, 0, sizeof(*f));
    f->fd = fd;
    f->meta = meta;
    f->meta_sectors = meta_sectors;
    f->files = files;
    f->nfiles = nfiles;
    f->vol = vol;
    f->size = (uint64_t)next * SECTOR;
    pthread_mutex_init(&f->mu, NULL);
    for (int i = 0; i < FD_CACHE; i++) {
        f->cache_fd[i] = -1;
    }
    pthread_mutex_unlock(&g_mu);
    nc_log("xbased-native", "disc: the game %s %s (%u files, %llu MiB) as a disc", vol ? "files of" : "folder",
           dir, nfiles, (unsigned long long)(f->size >> 20));
    return true;
}

void nc_fold_detach(int fd)
{
    pthread_mutex_lock(&g_mu);
    Fold *f = find(fd);
    if (f) {
        for (int i = 0; i < FD_CACHE; i++) {
            if (f->cache_fd[i] >= 0) {
                close(f->cache_fd[i]);
            }
        }
        for (unsigned i = 0; i < f->nfiles; i++) {
            free(f->files[i].host);
        }
        free(f->files);
        free(f->meta);
        nc_fatx_close(f->vol);
        pthread_mutex_destroy(&f->mu);
        f->fd = -1;
    }
    pthread_mutex_unlock(&g_mu);
}

bool nc_fold_is(int fd)
{
    pthread_mutex_lock(&g_mu);
    const bool r = find(fd) != NULL;
    pthread_mutex_unlock(&g_mu);
    return r;
}

/* f->mu held: file i's descriptor, opened if it isn't */
static int file_fd(Fold *f, unsigned i)
{
    for (int c = 0; c < FD_CACHE; c++) {
        if (f->cache_fd[c] >= 0 && f->cache_file[c] == i) {
            return f->cache_fd[c];
        }
    }
    const unsigned slot = f->next++ % FD_CACHE;
    if (f->cache_fd[slot] >= 0) {
        close(f->cache_fd[slot]);
    }
#ifdef O_BINARY
    f->cache_fd[slot] = open(f->files[i].host, O_RDONLY | O_BINARY);
#else
    f->cache_fd[slot] = open(f->files[i].host, O_RDONLY);
#endif
    f->cache_file[slot] = i;
    return f->cache_fd[slot];
}

/* how many files start at or before off's sector: the last of them is the
 * one it may be in */
static unsigned files_to(const Fold *f, uint64_t off)
{
    const uint32_t sec = (uint32_t)(off / SECTOR);
    unsigned lo = 0, hi = f->nfiles;
    while (lo < hi) {
        const unsigned mid = (lo + hi) / 2;
        if (f->files[mid].sector <= sec) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

bool nc_fold_file_at(int fd, uint64_t off, uint64_t *start, uint64_t *end)
{
    pthread_mutex_lock(&g_mu);
    const Fold *f = find(fd);
    pthread_mutex_unlock(&g_mu);
    const unsigned n = f ? files_to(f, off) : 0;
    if (!n) {
        return false;
    }
    const FFile *ff = &f->files[n - 1];
    *start = (uint64_t)ff->sector * SECTOR;
    *end = *start + (uint64_t)(ff->size + SECTOR - 1) / SECTOR * SECTOR;
    return off < *end;
}

bool nc_fold_read(int fd, void *buf, size_t len, uint64_t off)
{
    pthread_mutex_lock(&g_mu);
    Fold *f = find(fd);
    pthread_mutex_unlock(&g_mu);
    if (!f) {
        return false;
    }
    uint8_t *p = buf;
    bool ok = true;
    pthread_mutex_lock(&f->mu);
    while (len && ok) {
        const uint64_t meta_end = (uint64_t)f->meta_sectors * SECTOR;
        if (off < meta_end) {
            const size_t n = (size_t)(len < meta_end - off ? len : meta_end - off);
            memcpy(p, f->meta + off, n);
            p += n, off += n, len -= n;
            continue;
        }
        const unsigned lo = files_to(f, off);
        const FFile *ff = lo ? &f->files[lo - 1] : NULL;
        const uint64_t start = ff ? (uint64_t)ff->sector * SECTOR : 0;
        const uint64_t end = ff ? start + (uint64_t)(ff->size + SECTOR - 1) / SECTOR * SECTOR : 0;
        if (ff && off < end) {
            /* the file's bytes, then the zeros to its last sector's end */
            const uint64_t fend = start + ff->size;
            size_t n = (size_t)(len < end - off ? len : end - off);
            if (off < fend) {
                const size_t m = (size_t)(n < fend - off ? n : fend - off);
                const int hfd = f->vol ? -1 : file_fd(f, lo - 1);
                size_t got = f->vol && nc_fatx_read(f->vol, ff->cluster, off - start, p, m) ? m : 0;
                while (hfd >= 0 && got < m) {
                    const ssize_t r = pread(hfd, p + got, m - got, (off_t)(off - start + got));
                    if (r <= 0) {
                        break;
                    }
                    got += (size_t)r;
                }
                if (got < m) {
                    nc_log("xbased-native", "disc: reading %s failed", ff->host ? ff->host : "the GD-ROM");
                    ok = false;
                    break;
                }
                n = m;
            } else {
                memset(p, 0, n);
            }
            p += n, off += n, len -= n;
            continue;
        }
        /* between files or past the last: zeros up to the next file */
        const uint64_t next = lo < f->nfiles ? (uint64_t)f->files[lo].sector * SECTOR : UINT64_MAX;
        const size_t n = (size_t)(len < next - off ? len : next - off);
        memset(p, 0, n);
        p += n, off += n, len -= n;
    }
    pthread_mutex_unlock(&f->mu);
    return ok;
}

static bool image_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!strcasecmp(dot, ".iso") || !strcasecmp(dot, ".xiso") || !strcasecmp(dot, ".chd") ||
                   (!strcasecmp(dot, ".cci") && !nc_cci_later_part(name)));
}

bool nc_fold_attached_image(const char *path, char *out, size_t cap)
{
    char xbe[1024], dir[1024];
    if (!nc_fold_xbe_path(path, xbe, sizeof(xbe))) {
        return false;
    }
    snprintf(dir, sizeof(dir), "%s", xbe);
    char *b = strrchr(dir, '/'), *b2 = strrchr(dir, '\\');
    b = b2 > b ? b2 : b;
    if (!b) {
        return false;
    }
    *b = 0;                                     /* the folder */
    DIR *d = opendir(dir);
    if (!d) {
        return false;
    }
    char found[1024] = "";
    unsigned n = 0;
    for (struct dirent *de; (de = readdir(d));) {
        if (!image_name(de->d_name)) {
            continue;
        }
        char p[1024];
        snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(p, &st) || !S_ISREG(st.st_mode) || st.st_size <= (1 << 20)) {
            continue;
        }
        if (!n++) {
            snprintf(found, sizeof(found), "%s", p);
        }
    }
    closedir(d);
    if (n != 1) {
        return false;
    }
    snprintf(out, cap, "%s", found);
    return true;
}

bool nc_fold_xbe_path(const char *path, char *out, size_t cap)
{
    struct stat st;
    if (!path || stat(path, &st)) {
        return false;
    }
    char p[1024];
    NcChihiroBootId id;
    if (S_ISDIR(st.st_mode) && nc_chihiro_bootid_file(path, &id)) {
        /* a Chihiro game's folder: the program its boot.id names */
        if (!nc_arc_path(path, id.exe, p, sizeof(p)) || stat(p, &st) || S_ISDIR(st.st_mode)) {
            return false;
        }
    } else if (S_ISDIR(st.st_mode)) {
        const size_t n = strlen(path);
        const bool sep = n && (path[n - 1] == '/' || path[n - 1] == '\\');
        snprintf(p, sizeof(p), "%s%sdefault.xbe", path, sep ? "" : "/");
        if (stat(p, &st) || S_ISDIR(st.st_mode)) {
            /* another spelling (DEFAULT.XBE, as some dumps have it), on a
             * file system that tells them apart (#594) */
            bool found = false;
#ifdef _WIN32
            DIR *d = NULL;
#else
            DIR *d = opendir(path);
#endif
            for (struct dirent *de; d && !found && (de = readdir(d));) {
                if (!strcasecmp(de->d_name, "default.xbe")) {
                    snprintf(p, sizeof(p), "%s%s%s", path, sep ? "" : "/", de->d_name);
                    found = !stat(p, &st) && !S_ISDIR(st.st_mode);
                }
            }
            if (d) {
                closedir(d);
            }
            if (!found) {
                return false;
            }
        }
    } else {
        const char *b = strrchr(path, '/'), *b2 = strrchr(path, '\\');
        b = b2 > b ? b2 : b;
        if (strcasecmp(b ? b + 1 : path, "default.xbe")) {
            /* a Chihiro game's program: the boot.id in its folder or over it */
            const char *dot = strrchr(path, '.');
            char dir[MAX_DIR];
            snprintf(dir, sizeof(dir), "%.*s", b ? (int)(b - path) : 0, path);
            if (!b || !dot || strcasecmp(dot, ".xbe") || !chihiro_root(dir)) {
                return false;
            }
        }
        snprintf(p, sizeof(p), "%s", path);
    }
    snprintf(out, cap, "%s", p);
    snprintf(g_last_xbe, sizeof(g_last_xbe), "%s", p);
    return true;
}
