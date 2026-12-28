/*
 * xbased native core — XDVDFS reader.
 *
 * Volume descriptor at sector 32 of the game partition: "MICROSOFT*XBOX*MEDIA",
 * root directory sector and size. A directory is a binary tree of entries:
 *   u16 left, u16 right   (child offsets in dwords; 0 = none: the root is
 *                          nobody's child; 0xFFFF pads a sector's end)
 *   u32 sector, u32 size
 *   u8 attributes, u8 name length, name
 */
#include "native/core/xdvdfs.h"
#include "native/core/disc_cache.h"
#include "native/core/fold_image.h"
#include "native/core/chd_image.h"
#include "native/core/cci_image.h"
#include "native/core/nbd_image.h"
#include "native/core/gdox_image.h"
#include "native/core/ram_image.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "native/net/share.h"

static const char k_magic[] = "MICROSOFT*XBOX*MEDIA";

/* Game partition offsets: extracted XISO, then full XGD1/XGD2/XGD3 dumps. */
static const uint64_t k_part_offsets[] = {0, 0x18300000ull, 0xFD90000ull, 0x2080000ull};

/* each run logs these once, or its first few (nc_disc_end) */
static bool g_trimmed_told;
static unsigned g_cut_logged;

static bool pread_all(int fd, void *buf, size_t len, uint64_t off)
{
    uint8_t *p = buf;
    while (len) {
        ssize_t n = pread(fd, p, len, (off_t)off);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= (size_t)n;
        off += (uint64_t)n;
    }
    return true;
}

/* The image's bytes. A read that fails is tried again (a drive spinning up,
 * a scanner holding the file): a failed read is the title's disc error. Past
 * the image's end come zeros, as the disc has there: an image tool trimming
 * an XISO may cut it inside its last file's last sector, or before data a
 * title reads anyway. */
static bool file_read(int fd, void *buf, size_t len, uint64_t off)
{
    if (nc_chd_is(fd)) {
        return nc_chd_read(fd, buf, len, off);     /* a CHD: the image it holds */
    }
    if (nc_cci_is(fd)) {
        return nc_cci_read(fd, buf, len, off);     /* a CCI: the image it holds */
    }
    if (nc_fold_is(fd)) {
        return nc_fold_read(fd, buf, len, off);    /* a game folder: the image it makes */
    }
    uint8_t *p = buf;
    for (unsigned tries = 0; len;) {
        const ssize_t n = pread(fd, p, len, (off_t)off);
        if (n > 0) {
            p += n;
            len -= (size_t)n;
            off += (uint64_t)n;
            tries = 0;
            continue;
        }
        if (n == 0) {
            if (!g_trimmed_told) {
                g_trimmed_told = true;
                nc_log("xbased-native", "disc: a read past the image's end at +0x%llx (a trimmed image): zeros",
                       (unsigned long long)off);
            }
            memset(p, 0, len);
            return true;
        }
        if (errno == EFAULT) {
            /* no failure of the image's: the system won't write into the
             * guest's page (one it shares with a protected one, on hosts
             * whose pages hold several of the guest's), at any try. The
             * caller reads it another way (io.c read_run_again), 80 ms
             * sooner (#840). */
            return false;
        }
        if (nc_disc_over()) {
            return false;
        }
        if (++tries > 4) {
            nc_log("xbased-native", "disc: reading %zu bytes at +0x%llx failed: %s", len, (unsigned long long)off,
                   strerror(errno));
            return false;
        }
        const struct timespec ts = {0, 20000000};
        nanosleep(&ts, NULL);
    }
    return true;
}

/* The run over: its threads' reads (nc_disc_run_thread) */
static _Thread_local bool t_run;
static bool g_over;             /* (atomic) */

void nc_disc_run_thread(void)
{
    t_run = true;
}

bool nc_disc_over(void)
{
    return t_run && __atomic_load_n(&g_over, __ATOMIC_ACQUIRE);
}

#ifdef _WIN32
/* The run's threads that are reading a file (their ids, atomic; 0: free):
 * the system gives up what they wait for when told (reads_cancel) */
static DWORD g_reading[24];

static DWORD *reading(void)
{
    const DWORD id = GetCurrentThreadId();
    for (unsigned i = 0; t_run && i < sizeof(g_reading) / sizeof(g_reading[0]); i++) {
        DWORD none = 0;
        if (__atomic_compare_exchange_n(&g_reading[i], &none, id, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return &g_reading[i];
        }
    }
    return NULL;
}

static void reads_cancel(void)
{
    for (int tries = 0; tries < 50; tries++) {      /* (one may be between two pieces) */
        bool any = false;
        for (unsigned i = 0; i < sizeof(g_reading) / sizeof(g_reading[0]); i++) {
            const DWORD id = __atomic_load_n(&g_reading[i], __ATOMIC_ACQUIRE);
            HANDLE h = id ? OpenThread(THREAD_TERMINATE, FALSE, id) : NULL;
            if (h) {
                CancelSynchronousIo(h);
                CloseHandle(h);
            }
            any = any || id;
        }
        if (!any) {
            return;
        }
        Sleep(1);
    }
}
#endif

/* The run's disc whose reads stay in memory (nc_disc_keep) */
static struct {
    int fd;                     /* -1: none */
    uint64_t end;               /* the image's whole sectors */
} g_kept = {-1};

/* The image's bytes from where it is: a server, a drive, a file */
static bool medium_read(int fd, void *buf, size_t len, uint64_t off)
{
    if (nc_disc_over()) {
        errno = EIO;
        return false;
    }
    if (nc_nbd_is(fd)) {
        return nc_nbd_read(fd, buf, len, off);     /* an NBD server's (GDOX's drive) */
    }
    if (nc_gdox_is(fd)) {
        return nc_gdox_read(fd, buf, len, off);    /* a disc in a drive, read here */
    }
#ifdef _WIN32
    DWORD *const slot = reading();
#endif
    const bool ok = file_read(fd, buf, len, off);
#ifdef _WIN32
    if (slot) {
        __atomic_store_n(slot, 0, __ATOMIC_RELEASE);
    }
#endif
    return ok;
}

static bool image_read(int fd, void *buf, size_t len, uint64_t off)
{
    if (nc_disc_over()) {
        errno = EIO;
        return false;
    }
    return nc_ram_image_read(fd, buf, len, off) ||      /* the image in memory (#696) */
           (fd == g_kept.fd && nc_disc_cache_read(buf, len, off)) || medium_read(fd, buf, len, off);
}

static bool kept_read(void *ctx, void *buf, size_t len, uint64_t off)
{
    return medium_read(g_kept.fd, buf, len, off);
}

/* A folder's files lie one after another in its image and nowhere else: what
 * follows one isn't what the title reads next. */
static bool kept_extent(void *ctx, uint64_t off, uint64_t *start, uint64_t *end)
{
    if (nc_fold_is(g_kept.fd)) {
        return nc_fold_file_at(g_kept.fd, off, start, end);
    }
    *start = 0;
    *end = g_kept.end;
    return true;
}

/* The folders' tables, each kept from its first read until the disc is let
 * go. A file opened by its path goes through every folder on the way, on the
 * guest's CPU with everything else stopped, and the tables were read again
 * for each: from an image on a network folder, 40 to 200 ms an open. Titles
 * open many files as they go (Fable its sounds; Splinter Cell looks for each
 * name in every folder it may be in). */
struct NcDiscFolders {
    pthread_mutex_t lock;
    struct FolderTable {
        uint32_t sector, size;
        uint8_t *bytes;
    } *v;
    unsigned n, cap;
    size_t kept;                /* bytes in all, FOLDERS_MAX at most */
    unsigned walked;            /* the tables whose own folders are kept too (nc_disc_folder_ahead) */
};
#define FOLDERS_MAX (32u << 20)
#define FOLDERS_AHEAD 4096      /* tables kept, past which none is read ahead */

static uint8_t *folder_kept(const NcDiscFolders *k, const NcDiscFile *f)
{
    for (unsigned i = 0; i < k->n; i++) {
        if (k->v[i].sector == f->sector && k->v[i].size == f->size) {
            return k->v[i].bytes;
        }
    }
    return NULL;
}

/* A folder's table, f->size bytes; NULL when it can't be read. *own: not
 * kept, the caller's to free. */
static uint8_t *folder_table(const NcDisc *d, const NcDiscFile *f, bool *own)
{
    NcDiscFolders *const k = d->folders;
    *own = !k;
    if (k) {
        pthread_mutex_lock(&k->lock);
        uint8_t *const have = folder_kept(k, f);
        pthread_mutex_unlock(&k->lock);
        if (have) {
            return have;
        }
    }
    uint8_t *t = malloc(f->size);
    if (!t || !image_read(d->fd, t, f->size, d->part_off + (uint64_t)f->sector * NC_XDVDFS_SECTOR)) {
        free(t);
        return NULL;
    }
    if (!k) {
        return t;
    }
    pthread_mutex_lock(&k->lock);
    uint8_t *const theirs = folder_kept(k, f);      /* (another thread's, meanwhile) */
    if (!theirs && k->n == k->cap) {
        const unsigned cap = k->cap ? k->cap * 2 : 32;
        struct FolderTable *v = realloc(k->v, cap * sizeof(*v));
        k->v = v ? v : k->v;
        k->cap = v ? cap : k->cap;
    }
    if (!theirs && k->n < k->cap && k->kept + f->size <= FOLDERS_MAX) {
        k->v[k->n++] = (struct FolderTable){f->sector, f->size, t};
        k->kept += f->size;
    } else {
        *own = !theirs;
    }
    pthread_mutex_unlock(&k->lock);
    if (theirs) {
        free(t);
        return theirs;
    }
    return t;
}

struct FolderNext {
    const NcDiscFolders *k;
    NcDiscFile *f;
};

static bool folder_next(void *ctx, const uint8_t *e)
{
    const struct FolderNext *const x = ctx;
    const NcDiscFile f = {nc_rd32(e + 4), nc_rd32(e + 8), e[12]};
    if (!(f.attr & 0x10) || !f.size || f.size > NC_DISC_DIR_MAX || f.sector >= NC_DISC_OVERLAY || folder_kept(x->k, &f)) {
        return false;
    }
    *x->f = f;
    return true;
}

bool nc_disc_folder_ahead(const NcDisc *d)
{
    NcDiscFolders *const k = d->folders;
    if (!k || !d->root_size || d->root_size > NC_DISC_DIR_MAX || nc_nbd_is(d->fd) || nc_gdox_is(d->fd)) {
        return false;       /* (a drive's: each a seek away from what the title reads) */
    }
    NcDiscFile f = {d->root_sector, d->root_size, 0x10};
    pthread_mutex_lock(&k->lock);
    bool found = !folder_kept(k, &f);
    while (!found && k->walked < k->n && k->n < FOLDERS_AHEAD) {
        const struct FolderTable *const t = &k->v[k->walked];
        found = nc_disc_dir_each(t->bytes, t->size, folder_next, &(struct FolderNext){k, &f});
        k->walked += !found;
    }
    pthread_mutex_unlock(&k->lock);
    if (!found) {
        return false;
    }
    bool own;
    uint8_t *const t = folder_table(d, &f, &own);
    if (own) {
        free(t);
    }
    return t && !own;
}

static void folders_free(NcDisc *d)
{
    NcDiscFolders *const k = d->folders;
    for (unsigned i = 0; k && i < k->n; i++) {
        free(k->v[i].bytes);
    }
    if (k) {
        free(k->v);
        pthread_mutex_destroy(&k->lock);
        free(k);
    }
    d->folders = NULL;
}

bool nc_disc_open(NcDisc *d, int fd)
{
    memset(d, 0, sizeof(*d));
    d->fd = fd;
    /* a CHD image, or a game folder's default.xbe: read through it from here on */
    if (nc_chd_attach(fd)) {
        if (nc_chd_gdrom(fd)) {
            nc_chd_detach(fd);      /* a Chihiro game's GD-ROM: its files read as a folder's */
            nc_fold_attach(fd);
        }
    } else if (!nc_cci_attach(fd) && !nc_nbd_attach(fd) && !nc_gdox_attach(fd)) {
        nc_fold_attach(fd);         /* or a Chihiro game's .cue or .gdi */
    }
    for (size_t i = 0; i < sizeof(k_part_offsets) / sizeof(k_part_offsets[0]); i++) {
        uint8_t vd[NC_XDVDFS_SECTOR];
        uint64_t off = k_part_offsets[i];
        if (!(nc_chd_is(fd)    ? nc_chd_read(fd, vd, sizeof(vd), off + 32ull * NC_XDVDFS_SECTOR)
              : nc_cci_is(fd)  ? nc_cci_read(fd, vd, sizeof(vd), off + 32ull * NC_XDVDFS_SECTOR)
              : nc_nbd_is(fd)  ? nc_nbd_read(fd, vd, sizeof(vd), off + 32ull * NC_XDVDFS_SECTOR)
              : nc_gdox_is(fd) ? nc_gdox_read(fd, vd, sizeof(vd), off + 32ull * NC_XDVDFS_SECTOR)
              : nc_fold_is(fd) ? nc_fold_read(fd, vd, sizeof(vd), off + 32ull * NC_XDVDFS_SECTOR)
                               : pread_all(fd, vd, sizeof(vd), off + 32ull * NC_XDVDFS_SECTOR))) {
            continue;
        }
        if (memcmp(vd, k_magic, 20) == 0 && memcmp(vd + 0x7EC, k_magic, 20) == 0) {
            d->part_off = off;
            d->root_sector = nc_rd32(vd + 20);
            d->root_size = nc_rd32(vd + 24);
            nc_log("xbased-native", "disc: XDVDFS at +0x%llx, root sector %u (%u bytes)",
                   (unsigned long long)off, d->root_sector, d->root_size);
            d->folders = calloc(1, sizeof(*d->folders));
            if (d->folders) {
                pthread_mutex_init(&d->folders->lock, NULL);
            }
            return true;
        }
    }
    nc_log("xbased-native", "disc: no XDVDFS volume found");
    nc_chd_detach(fd);      /* its caller closes the descriptor */
    nc_cci_detach(fd);
    nc_nbd_detach(fd);
    nc_gdox_detach(fd);
    nc_fold_detach(fd);
    return false;
}

bool nc_disc_image_read(const NcDisc *d, uint64_t off, void *buf, size_t len)
{
    return d->fd >= 0 && image_read(d->fd, buf, len, off);
}

uint64_t nc_disc_image_size(const NcDisc *d)
{
    if (d->fd < 0) {
        return 0;
    }
    if (nc_chd_is(d->fd)) {
        return nc_chd_size(d->fd);
    }
    if (nc_cci_is(d->fd)) {
        return nc_cci_size(d->fd);
    }
    if (nc_nbd_is(d->fd)) {
        return nc_nbd_size(d->fd);
    }
    if (nc_gdox_is(d->fd)) {
        return nc_gdox_size(d->fd);
    }
    struct stat st;
    return fstat(d->fd, &st) == 0 ? (uint64_t)st.st_size : 0;
}

/* The image into memory (#696): the parts its files and folders take. */
typedef struct RamWalk {
    NcRamPart *v;
    size_t n, cap;
    uint32_t (*dirs)[2];        /* folders still to read: sector, size */
    size_t nd, capd;
    uint64_t base;
} RamWalk;

static bool ram_part(RamWalk *w, uint64_t off, uint64_t len)
{
    if (w->n == w->cap) {
        const size_t cap = w->cap ? w->cap * 2 : 1024;
        NcRamPart *v = realloc(w->v, cap * sizeof(*v));
        if (!v) {
            return false;
        }
        w->v = v;
        w->cap = cap;
    }
    w->v[w->n++] = (NcRamPart){off, len};
    return true;
}

static bool ram_entry(void *ctx, const uint8_t *e)
{
    RamWalk *w = ctx;
    const uint32_t sector = nc_rd32(e + 4), size = nc_rd32(e + 8);
    if (!size || sector >= NC_DISC_OVERLAY) {
        return false;
    }
    const uint64_t len = ((uint64_t)size + NC_XDVDFS_SECTOR - 1) / NC_XDVDFS_SECTOR * NC_XDVDFS_SECTOR;
    if (!ram_part(w, w->base + (uint64_t)sector * NC_XDVDFS_SECTOR, len)) {
        return true;
    }
    if ((e[12] & 0x10) && size <= NC_DISC_DIR_MAX) {
        if (w->nd == w->capd) {
            const size_t cap = w->capd ? w->capd * 2 : 256;
            uint32_t(*v)[2] = realloc(w->dirs, cap * sizeof(*v));
            if (!v) {
                return true;
            }
            w->dirs = v;
            w->capd = cap;
        }
        w->dirs[w->nd][0] = sector;
        w->dirs[w->nd][1] = size;
        w->nd++;
    }
    return false;
}

/* the image's reads into memory: a CHD's by threads, each its own reader
 * (decompressing beside the others), a plain image's by one (a hard
 * drive's best read in a row) */
static bool ram_read(void *own, int fd, void *buf, size_t len, uint64_t off)
{
    return own ? nc_chd_reader_read(own, buf, len, off) : image_read(fd, buf, len, off);
}

static int part_cmp(const void *a, const void *b)
{
    const NcRamPart *x = a, *y = b;
    return x->off < y->off ? -1 : x->off > y->off;
}

void nc_disc_load_ram(NcDisc *d)
{
    if (d->fd < 0 || nc_nbd_is(d->fd) || nc_gdox_is(d->fd) || nc_fold_is(d->fd) || !nc_ram_image_wanted()) {
        return;     /* (a plain image or a CHD's) */
    }
    const uint64_t size = nc_disc_image_size(d);
    RamWalk w = {.base = d->part_off};
    /* the volume's first sectors (its descriptor at 32), the root folder, and
     * each folder's entries; a damaged table's loop ends at a bound */
    bool ok = ram_part(&w, d->part_off, 34ull * NC_XDVDFS_SECTOR);
    uint8_t root[14] = {0};
    nc_wr32(root + 4, d->root_sector);
    nc_wr32(root + 8, d->root_size);
    root[12] = 0x10;
    ok = ok && !ram_entry(&w, root);
    for (size_t read = 0; ok && w.nd && read < 100000; read++) {
        const uint32_t sector = w.dirs[w.nd - 1][0], len = w.dirs[w.nd - 1][1];
        w.nd--;
        uint8_t *dir = malloc(len);
        ok = dir && image_read(d->fd, dir, len, d->part_off + (uint64_t)sector * NC_XDVDFS_SECTOR);
        ok = ok && !nc_disc_dir_each(dir, len, ram_entry, &w);
        free(dir);
    }
    if (ok && w.nd) {
        nc_log("xbased-native", "disc: its folders go on past 100000: read from the disc");
        ok = false;
    }
    if (ok) {
        /* in order, those that meet or lie close (1 MiB) as one, within the image */
        qsort(w.v, w.n, sizeof(*w.v), part_cmp);
        size_t m = 0;
        for (size_t i = 0; i < w.n; i++) {
            uint64_t off = w.v[i].off, end = off + w.v[i].len;
            end = end > size ? size : end;
            if (off >= end) {
                continue;
            }
            if (m && off <= w.v[m - 1].off + w.v[m - 1].len + (1u << 20)) {
                const uint64_t e = w.v[m - 1].off + w.v[m - 1].len;
                w.v[m - 1].len = (end > e ? end : e) - w.v[m - 1].off;
            } else {
                w.v[m++] = (NcRamPart){off, end - off};
            }
        }
        NcRamSource src = {1, NULL, ram_read, NULL};
        if (nc_chd_is(d->fd)) {
            const long cpus = sysconf(_SC_NPROCESSORS_ONLN);
            src.threads = cpus > 9 ? 8 : cpus > 2 ? (unsigned)cpus - 1 : 1;
            src.begin = nc_chd_reader_open;
            src.end = nc_chd_reader_close;
        }
        nc_ram_image_load(d->fd, w.v, m, &src);
    }
    free(w.v);
    free(w.dirs);
}

void nc_disc_keep(const NcDisc *d)
{
    if (d->fd < 0 || nc_ram_image_result() == NC_RAM_LOADED) {
        return;
    }
    g_kept.fd = d->fd;
    g_kept.end = nc_disc_image_size(d) / NC_XDVDFS_SECTOR * NC_XDVDFS_SECTOR;
    nc_disc_cache_open(&(NcDiscSource){kept_read, kept_extent, NULL}, 0);
}

bool nc_disc_in_memory(const NcDisc *d, const NcDiscFile *f, uint64_t off, size_t len)
{
    return d->fd == g_kept.fd && f->sector < NC_DISC_OVERLAY &&
           nc_disc_cache_holds(d->part_off + (uint64_t)f->sector * NC_XDVDFS_SECTOR + off, len);
}

static void overlay_free(NcDiscOverlay *o);

void nc_disc_close(NcDisc *d)
{
    if (d->fd >= 0) {
        if (d->fd == g_kept.fd) {
            nc_disc_cache_close();
            g_kept.fd = -1;
        }
        nc_ram_image_detach(d->fd);
        nc_chd_detach(d->fd);
        nc_cci_detach(d->fd);
        nc_nbd_detach(d->fd);
        nc_gdox_detach(d->fd);
        nc_fold_detach(d->fd);
        close(d->fd);
    }
    d->fd = -1;
    folders_free(d);
    if (d->ov) {
        overlay_free(d->ov);        /* (the mods' files closed with it) */
        d->ov = NULL;
    }
}

void nc_disc_abort(void)
{
    __atomic_store_n(&g_over, true, __ATOMIC_RELEASE);
    nc_nbd_abort();
    nc_gdox_abort_wait();
#ifdef _WIN32
    reads_cancel();
#endif
}

void nc_disc_end(void)
{
    __atomic_store_n(&g_over, false, __ATOMIC_RELEASE);
    nc_ram_image_end();
    g_trimmed_told = false;
    g_cut_logged = 0;
}

static bool name_eq(const uint8_t *a, size_t alen, const char *b, size_t blen)
{
    if (alen != blen) {
        return false;
    }
    for (size_t i = 0; i < alen; i++) {
        if (toupper(a[i]) != toupper((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static bool entry_ok(const uint8_t *dir, uint32_t size, uint32_t off)
{
    if (off + 14 > size) {
        return false;
    }
    const uint8_t *e = dir + off;
    if (nc_rd16(e) == 0xFFFF && nc_rd16(e + 2) == 0xFFFF) {
        return false; /* padding */
    }
    return e[13] && off + 14u + e[13] <= size;
}

/* Every entry of a directory table: its tree in order (what a listing shows
 * first), then the entries a pass over the table finds that the tree doesn't
 * reach. The tree's depth is bounded by the entries the table can hold, not a
 * fixed count (an image tool may leave the tree a list: Conker: Live &
 * Reloaded's Audio, 78 entries 77 deep), with no recursion; a loop in a
 * damaged table ends where it meets an entry already seen. The walk's stack
 * holds an entry per 4 bytes of the table, the most there can be: links may
 * name entries that overlap (a crafted image's: nothing checks that they
 * don't), one every 4 bytes, and sized for whole entries (14 bytes and a
 * name) the stack was written past its end by such a chain. The pass reads the
 * entries as they are laid out, each sector's from its start until its
 * padding, so a table whose links an image tool got wrong still shows every
 * file: a file the search missed was the title's disc error. Stops when fn
 * returns true, and returns that. */
bool nc_disc_dir_each(const uint8_t *dir, uint32_t size, bool (*fn)(void *ctx, const uint8_t *entry), void *ctx)
{
    if (size < 14) {
        return false;
    }
    const uint32_t slots = size / 4 + 1;
    uint8_t *seen = calloc((slots + 7) / 8, 1);
    uint32_t *stack = malloc(sizeof(*stack) * ((size_t)size / 4 + 2));
    bool hit = false;
    if (!seen || !stack) {
        free(seen);
        free(stack);
        return false;
    }
#define SEEN(o) (seen[(o) / 4 / 8] & (1u << ((o) / 4 % 8)))
#define MARK(o) (seen[(o) / 4 / 8] |= (uint8_t)(1u << ((o) / 4 % 8)))
    /* in order: down the left links, then the entry, then its right subtree */
    unsigned sp = 0;
    uint32_t cur = 0;
    bool more = entry_ok(dir, size, 0);
    while (!hit && (more || sp)) {
        while (more && !SEEN(cur)) {
            MARK(cur);
            stack[sp++] = cur;
            const uint16_t left = nc_rd16(dir + cur);
            more = left && left != 0xFFFF && entry_ok(dir, size, left * 4u);
            cur = left * 4u;
        }
        if (!sp) {
            break;
        }
        const uint32_t off = stack[--sp];
        hit = fn(ctx, dir + off);
        const uint16_t right = nc_rd16(dir + off + 2);
        more = right && right != 0xFFFF && entry_ok(dir, size, right * 4u);
        cur = right * 4u;
    }
    /* the table as laid out */
    for (uint32_t off = 0; !hit && off + 14 <= size;) {
        if (NC_XDVDFS_SECTOR - off % NC_XDVDFS_SECTOR < 14 || !entry_ok(dir, size, off)) {
            off = (off / NC_XDVDFS_SECTOR + 1) * NC_XDVDFS_SECTOR;
            continue;
        }
        if (!SEEN(off)) {
            MARK(off);
            hit = fn(ctx, dir + off);
        }
        off += (14u + dir[off + 13] + 3u) & ~3u;
    }
#undef SEEN
#undef MARK
    free(seen);
    free(stack);
    return hit;
}

typedef struct {
    const char *name;
    size_t len;
    NcDiscFile *out;
} DirFind;

static bool find_entry(void *ctx, const uint8_t *e)
{
    DirFind *f = ctx;
    if (!name_eq(e + 14, e[13], f->name, f->len)) {
        return false;
    }
    f->out->sector = nc_rd32(e + 4);
    f->out->size = nc_rd32(e + 8);
    f->out->attr = e[12];
    return true;
}

/* A name past FATX's 42 characters, as a tool that keeps to them left it:
 * its first 42, or its stem cut so that its extension still fits. Midnight
 * Club 3 DUB Edition Remix asks for its tournaments' loading screens by
 * names of 43 (flash\loadscreen_career_tournament_DetMuscle.xbck); a copy
 * made through such a tool has them cut, the open failed, and the game
 * crashed to the dashboard's disc error as a tournament started (#538), as
 * it does on a console run from its hard disk. */
#define FATX_NAME_MAX 42

static bool find_cut(void *ctx, const uint8_t *e)
{
    DirFind *f = ctx;
    if (e[13] != FATX_NAME_MAX || f->len <= FATX_NAME_MAX) {
        return false;
    }
    const char *ext = NULL;
    for (size_t i = 0; i < f->len; i++) {
        ext = f->name[i] == '.' ? f->name + i : ext;     /* the last dot */
    }
    const size_t elen = ext ? (size_t)(f->name + f->len - ext) : 0;
    const bool head = name_eq(e + 14, FATX_NAME_MAX, f->name, FATX_NAME_MAX);
    const bool stem = ext && elen < FATX_NAME_MAX &&
                      name_eq(e + 14, FATX_NAME_MAX - elen, f->name, FATX_NAME_MAX - elen) &&
                      name_eq(e + 14 + FATX_NAME_MAX - elen, elen, ext, elen);
    if (!head && !stem) {
        return false;
    }
    f->out->sector = nc_rd32(e + 4);
    f->out->size = nc_rd32(e + 8);
    f->out->attr = e[12];
    return true;
}

/* the disc's own files */
static bool disc_find(const NcDisc *d, const char *path, NcDiscFile *out)
{
    NcDiscFile cur = {d->root_sector, d->root_size, 0x10};
    const char *p = path;
    while (*p) {
        while (*p == '\\' || *p == '/') {
            p++;
        }
        if (!*p) {
            break;
        }
        const char *end = p;
        while (*end && *end != '\\' && *end != '/') {
            end++;
        }
        if (!(cur.attr & 0x10) || !cur.size || cur.size > NC_DISC_DIR_MAX) {
            return false;
        }
        bool own;
        const uint32_t size = cur.size;
        uint8_t *dir = folder_table(d, &cur, &own);
        if (!dir) {
            return false;
        }
        DirFind f = {p, (size_t)(end - p), &cur};
        bool ok = nc_disc_dir_each(dir, size, find_entry, &f);
        if (!ok && f.len > FATX_NAME_MAX && nc_disc_dir_each(dir, size, find_cut, &f)) {
            ok = true;
            if (g_cut_logged++ < 4) {
                nc_log("xbased-native", "disc: %.*s found by its first %d characters (the copy's name was cut)",
                       (int)f.len, f.name, FATX_NAME_MAX);
            }
        }
        if (own) {
            free(dir);
        }
        if (!ok) {
            return false;
        }
        p = end;
    }
    *out = cur;
    return true;
}

/* ---- the overlay (mods) ----
 * Entries keyed by their path, normalized: no leading slash, backslashes,
 * lower case. Added in the mods' order, then sorted (the later of two at a
 * path stays); a file's descriptor opens at its first read. */
enum { OV_DIR, OV_HOST, OV_DISC, OV_GONE };

typedef struct OvEntry {
    char path[256];             /* normalized: the key */
    char shown[256];            /* as the mod has it (listings) */
    char *host;                 /* OV_HOST's file */
    uint32_t size;
    unsigned seq;               /* the order added: the later wins */
    int fd;                     /* atomic: -1 until the first read */
    uint8_t kind;               /* a folder, a host file, a disc file under another name, a disc file gone */
    NcDiscFile disc;            /* OV_DISC: the disc's file */
} OvEntry;

typedef struct OvPatch {
    uint32_t sector;            /* the file it patches (its NcDiscFile) */
    uint64_t off;
    uint32_t len;
    uint8_t *bytes;
} OvPatch;

struct NcDiscOverlay {
    OvEntry *e;
    unsigned n, cap;
    bool sealed;
    OvPatch *p;
    unsigned np, pcap;
};

static void norm_case(const char *in, char *out, size_t cap, bool lower)
{
    size_t n = 0;
    while (*in == '\\' || *in == '/') {
        in++;
    }
    for (; *in && n + 1 < cap; in++) {
        char c = *in == '/' ? '\\' : lower ? (char)tolower((unsigned char)*in) : *in;
        if (c == '\\' && n && out[n - 1] == '\\') {
            continue;
        }
        out[n++] = c;
    }
    while (n && out[n - 1] == '\\') {
        n--;
    }
    out[n] = 0;
}

static void norm_path(const char *in, char *out, size_t cap)
{
    norm_case(in, out, cap, true);
}

static void overlay_free(NcDiscOverlay *o)
{
    for (unsigned i = 0; i < o->n; i++) {
        if (o->e[i].fd >= 0) {
            close(o->e[i].fd);
        }
        free(o->e[i].host);
    }
    for (unsigned i = 0; i < o->np; i++) {
        free(o->p[i].bytes);
    }
    free(o->e);
    free(o->p);
    free(o);
}

static NcDiscOverlay *ov_of(NcDisc *d)
{
    if (!d->ov) {
        d->ov = calloc(1, sizeof(*d->ov));
    }
    return d->ov;
}

/* shown: the path as the mod has it (normalized but its case) */
static OvEntry *ov_push(NcDiscOverlay *o, const char *path, const char *shown)
{
    if (o->n == o->cap) {
        unsigned cap = o->cap ? o->cap * 2 : 64;
        OvEntry *e = realloc(o->e, cap * sizeof(*e));
        if (!e) {
            return NULL;
        }
        o->e = e;
        o->cap = cap;
    }
    OvEntry *e = &o->e[o->n];
    memset(e, 0, sizeof(*e));
    snprintf(e->path, sizeof(e->path), "%s", path);
    snprintf(e->shown, sizeof(e->shown), "%s", shown);
    e->seq = o->n++;
    e->fd = -1;
    return e;
}

bool nc_disc_overlay_file(NcDisc *d, const char *path, const char *host)
{
    NcDiscOverlay *o = ov_of(d);
    char p[256], shown[256];
    norm_path(path, p, sizeof(p));
    norm_case(path, shown, sizeof(shown), false);   /* the same length: only the case differs */
    struct stat st;
    if (!o || o->sealed || !*p || stat(host, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > 0xFFFFFFFFll) {
        return false;
    }
    OvEntry *e = ov_push(o, p, shown);
    if (!e || !(e->host = strdup(host))) {
        return false;
    }
    e->kind = OV_HOST;
    e->size = (uint32_t)st.st_size;
    /* the folders on its way the disc doesn't have */
    for (char *s = strchr(p, '\\'); s; s = strchr(s + 1, '\\')) {
        const size_t at = (size_t)(s - p);
        *s = 0;
        shown[at] = 0;
        NcDiscFile f;
        if (!disc_find(d, p, &f)) {
            ov_push(o, p, shown);
        } else if (!(f.attr & 0x10)) {
            nc_log("xbased-native-mods", "%s: %s is a file on the disc", path, p);
        }
        *s = '\\';
        shown[at] = '\\';
    }
    return true;
}

bool nc_disc_overlay_rename(NcDisc *d, const char *from, const char *to)
{
    char f[256], t[256], shown[256];
    norm_path(from, f, sizeof(f));
    norm_path(to, t, sizeof(t));
    NcDiscFile file, there;
    if ((d->ov && d->ov->sealed) || !*f || !*t || !strcmp(f, t) || !disc_find(d, f, &file) || (file.attr & 0x10) ||
        disc_find(d, t, &there)) {
        return false;
    }
    /* both in one folder: the name changes, not where it is */
    const char *fs = strrchr(f, '\\'), *ts = strrchr(t, '\\');
    const size_t fdir = fs ? (size_t)(fs - f) : 0, tdir = ts ? (size_t)(ts - t) : 0;
    NcDiscOverlay *o = fdir == tdir && !strncmp(f, t, fdir) ? ov_of(d) : NULL;
    if (!o) {
        return false;
    }
    norm_case(from, shown, sizeof(shown), false);
    OvEntry *gone = ov_push(o, f, shown);
    if (!gone) {
        return false;
    }
    gone->kind = OV_GONE;
    norm_case(to, shown, sizeof(shown), false);
    OvEntry *e = ov_push(o, t, shown);
    if (!e) {
        o->n--;
        return false;
    }
    e->kind = OV_DISC;
    e->disc = file;
    e->size = file.size;
    return true;
}

static int ov_cmp(const void *a, const void *b)
{
    const OvEntry *x = a, *y = b;
    const int c = strcmp(x->path, y->path);
    return c ? c : (x->seq > y->seq) - (x->seq < y->seq);
}

void nc_disc_overlay_seal(NcDisc *d)
{
    NcDiscOverlay *o = d->ov;
    if (!o || o->sealed) {
        return;
    }
    qsort(o->e, o->n, sizeof(*o->e), ov_cmp);
    unsigned n = 0;
    for (unsigned i = 0; i < o->n; i++) {
        /* of the entries at a path the last added stays; a file over a folder */
        if (n && !strcmp(o->e[n - 1].path, o->e[i].path)) {
            if (o->e[i].kind == OV_DIR && o->e[n - 1].kind != OV_DIR) {
                continue;
            }
            free(o->e[n - 1].host);
            o->e[n - 1] = o->e[i];
            continue;
        }
        o->e[n++] = o->e[i];
    }
    o->n = n;
    o->sealed = true;
}

static const OvEntry *ov_find(const NcDiscOverlay *o, const char *norm)
{
    if (!o || !o->sealed) {
        return NULL;
    }
    unsigned lo = 0, hi = o->n;
    while (lo < hi) {
        const unsigned mid = (lo + hi) / 2;
        const int c = strcmp(o->e[mid].path, norm);
        if (!c) {
            return &o->e[mid];
        }
        if (c < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}

bool nc_disc_find(const NcDisc *d, const char *path, NcDiscFile *out)
{
    if (d->ov) {
        char p[256];
        norm_path(path, p, sizeof(p));
        const OvEntry *e = ov_find(d->ov, p);
        if (e && e->kind == OV_GONE) {
            return false;
        }
        if (e && e->kind == OV_DISC) {
            *out = e->disc;                         /* read from the disc as itself */
            return true;
        }
        if (e) {
            out->sector = NC_DISC_OVERLAY + (uint32_t)(e - d->ov->e);
            out->size = e->size;
            out->attr = e->kind == OV_HOST ? 0x01 : 0x10;      /* read-only, or a folder */
            return true;
        }
    }
    return disc_find(d, path, out);
}

bool nc_disc_overlay_patch(NcDisc *d, const char *path, uint64_t off, const uint8_t *bytes, uint32_t len)
{
    NcDiscOverlay *o = ov_of(d);
    NcDiscFile f;
    if (!o || !len || !nc_disc_find(d, path, &f) || (f.attr & 0x10) || off + len > f.size) {
        return false;
    }
    if (o->np == o->pcap) {
        unsigned cap = o->pcap ? o->pcap * 2 : 16;
        OvPatch *p = realloc(o->p, cap * sizeof(*p));
        if (!p) {
            return false;
        }
        o->p = p;
        o->pcap = cap;
    }
    OvPatch *p = &o->p[o->np];
    if (!(p->bytes = malloc(len))) {
        return false;
    }
    memcpy(p->bytes, bytes, len);
    p->sector = f.sector;
    p->off = off;
    p->len = len;
    o->np++;
    return true;
}

void nc_disc_overlay_list(const NcDisc *d, const char *dir,
                          void (*fn)(void *ctx, const char *name, uint32_t size, bool is_dir, bool gone), void *ctx)
{
    const NcDiscOverlay *o = d->ov;
    if (!o || !o->sealed) {
        return;
    }
    char p[256];
    norm_path(dir, p, sizeof(p));
    const size_t n = strlen(p);
    for (unsigned i = 0; i < o->n; i++) {
        const char *e = o->e[i].path;
        if (n && (strncmp(e, p, n) || e[n] != '\\')) {
            continue;
        }
        const size_t at = n ? n + 1 : 0;
        if (e[at] && !strchr(e + at, '\\')) {
            fn(ctx, o->e[i].shown + at, o->e[i].size, o->e[i].kind == OV_DIR, o->e[i].kind == OV_GONE);
        }
    }
}

static bool ov_read(const NcDisc *d, const NcDiscFile *f, uint64_t off, void *buf, size_t len)
{
    const NcDiscOverlay *o = d->ov;
    const uint32_t i = f->sector - NC_DISC_OVERLAY;
    if (!o || i >= o->n || o->e[i].kind != OV_HOST || !o->e[i].host) {
        return false;
    }
    OvEntry *e = &o->e[i];
    int fd = __atomic_load_n(&e->fd, __ATOMIC_ACQUIRE);
    if (fd < 0) {
        int mine = open(e->host, O_RDONLY | O_CLOEXEC), none = -1;
        if (mine < 0) {
            nc_log("xbased-native-mods", "%s: can't open %s", e->path, e->host);
            return false;
        }
        if (!__atomic_compare_exchange_n(&e->fd, &none, mine, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            close(mine);                /* another thread's came first */
        }
        fd = __atomic_load_n(&e->fd, __ATOMIC_ACQUIRE);
    }
    return pread_all(fd, buf, len, off);
}

bool nc_disc_find_orig(const NcDisc *d, const char *path, NcDiscFile *out)
{
    return disc_find(d, path, out);
}

bool nc_disc_read_orig(const NcDisc *d, const NcDiscFile *f, uint64_t off, void *buf, size_t len)
{
    return f->sector < NC_DISC_OVERLAY && off <= f->size && len <= f->size - off &&
           image_read(d->fd, buf, len, d->part_off + (uint64_t)f->sector * NC_XDVDFS_SECTOR + off);
}

bool nc_disc_read_file(const NcDisc *d, const NcDiscFile *f, uint64_t off, void *buf, size_t len)
{
    if (off > f->size || len > f->size - off) {     /* not off + len: it wraps */
        return false;
    }
    if ((f->attr & 0x10) && f->sector < NC_DISC_OVERLAY && len && !off && len == f->size && len <= NC_DISC_DIR_MAX) {
        bool own;
        uint8_t *const dir = folder_table(d, f, &own);      /* (a folder listed) */
        if (dir) {
            memcpy(buf, dir, len);
        }
        if (own) {
            free(dir);
        }
        return dir != NULL;
    }
    return f->sector >= NC_DISC_OVERLAY
               ? ov_read(d, f, off, buf, len)
               : image_read(d->fd, buf, len, d->part_off + (uint64_t)f->sector * NC_XDVDFS_SECTOR + off);
}

bool nc_disc_read(const NcDisc *d, const NcDiscFile *f, uint64_t off, void *buf, size_t len)
{
    const bool ok = nc_disc_read_file(d, f, off, buf, len);
    if (ok && d->ov) {
        for (unsigned i = 0; i < d->ov->np; i++) {
            const OvPatch *p = &d->ov->p[i];
            if (p->sector != f->sector || p->off >= off + len || p->off + p->len <= off) {
                continue;
            }
            const uint64_t a = p->off > off ? p->off : off;
            const uint64_t b = p->off + p->len < off + len ? p->off + p->len : off + len;
            memcpy((uint8_t *)buf + (a - off), p->bytes + (a - p->off), (size_t)(b - a));
        }
    }
    return ok;
}
