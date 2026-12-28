/*
 * xbased native core — files in memory (memfs.h).
 *
 * A tree of nodes under g_tree, each file's contents under its own lock, in
 * pieces of 64 KB: none where nothing was written (zeros). They come out of
 * slabs of 4 MB taken from the system and given back whole, since a drive may
 * hold 700 MB one moment and nothing the next. A file's first piece is only
 * as long as it needs to be while the file is small: games copy thousands of
 * sounds of a few KB.
 */
#include "native/core/memfs.h"
#include "native/core/hostmem.h"
#include "native/core/nc.h"
#include "native/kernel/host_name.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
#ifndef _WIN32
#include <sys/file.h>           /* flock */
#endif

#define XXH_INLINE_ALL
#include "xxhash.h"

#define FD_FIRST 0x10000000     /* no system gives descriptors this high */
#define FDS      32768          /* (the kernel has 16384 handles, a job on one its own) */
#define NAME     256
#define PIECE    (64u << 10)
#define SMALL    4096u          /* the least a first piece takes; it doubles up to half a piece */
#define SLAB     (4u << 20)
#define SLAB_PIECES (SLAB / PIECE)
#define BIG      256u           /* pieces: more of them than this are given back by a thread of its own */

typedef struct Node Node;

typedef struct Entry {
    uint32_t hash;              /* of its name (name_hash) */
    Node *n;
} Entry;

struct Node {
    Node *up;                   /* its folder; NULL: in none, gone once nothing has it open */
    char *name;                 /* as given (host_name.h) */
    bool dir;
    unsigned refs;              /* descriptors, and the keeping at it */
    uint64_t id;
    uint64_t birth, atime, mtime, ctime;    /* (atomic) */
    /* a folder's entries, in the order they were made */
    Entry *in;
    unsigned n, cap;
    /* a file's contents */
    pthread_mutex_t lock;
    uint64_t size;              /* (changed under lock, read without) */
    uintptr_t *piece;           /* 0: zeros; its memory; or its place in the file on the disk (ON_DISK) */
    size_t npiece;
    uint32_t small;             /* the first piece's length, less than a whole one (0: whole) */
    unsigned gen;               /* the file on the disk its pieces there are in */
};

#define ON_DISK(p) ((p) & 1)
#define DISK_AT(p) ((uint64_t)((p) >> 1) * PIECE)

static pthread_mutex_t g_tree = PTHREAD_MUTEX_INITIALIZER;
static Node g_root = {.dir = true};
static Node *g_fd[FDS];         /* (changed under g_tree) */
static unsigned g_fd_next;
static uint64_t g_ids, g_stamp;
static uint64_t g_changes;      /* to names and contents, how many (atomic) */

static bool is_sep(char c)
{
    return c == '/' || c == '\\';
}

/* Now, and never the same twice: a file's contents are known by its last
 * change (state/cache.c) */
static uint64_t stamp(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    const uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    uint64_t last = __atomic_load_n(&g_stamp, __ATOMIC_RELAXED), t;
    do {
        t = now > last ? now : last + 1;
    } while (!__atomic_compare_exchange_n(&g_stamp, &last, t, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return t;
}

/* ------------------------------------------------------------ the memory */

typedef struct Slab {
    uint8_t *p;
    uint64_t taken;             /* bit i: its piece i */
} Slab;

static struct {
    pthread_mutex_t mu;
    Slab *v;
    unsigned n, cap;
    unsigned at;                /* the last one a piece came from */
    unsigned empty;             /* those with no piece taken: one is kept */
    bool low;                   /* no memory to spare, last it was looked at */
    uint64_t pieces;            /* taken */
} g_slabs = {PTHREAD_MUTEX_INITIALIZER};

/* A slab more leaves the computer an eighth of its memory free */
static bool memory_spare(void)
{
    uint64_t total;
    const uint64_t avail = nc_host_memory(&total);
    return !avail || avail > total / 8 + SLAB;
}

static uint8_t *piece_new(void)
{
    uint8_t *p = NULL;
    pthread_mutex_lock(&g_slabs.mu);
    unsigned i = g_slabs.at;
    if (i >= g_slabs.n || g_slabs.v[i].taken == UINT64_MAX) {
        for (i = 0; i < g_slabs.n && g_slabs.v[i].taken == UINT64_MAX; i++) {
        }
    }
    if (i == g_slabs.n) {
        const bool low = !memory_spare();
        if (low && !g_slabs.low) {
            uint64_t total;
            const uint64_t avail = nc_host_memory(&total);
            nc_log("xbased-native-io", "cache drives: %u MiB in memory and %llu of %llu MiB free: the rest on the disk",
                   g_slabs.n * (SLAB >> 20), (unsigned long long)(avail >> 20), (unsigned long long)(total >> 20));
        }
        g_slabs.low = low;
        if (!low && g_slabs.n == g_slabs.cap) {
            const unsigned cap = g_slabs.cap ? g_slabs.cap * 2 : 64;
            Slab *v = realloc(g_slabs.v, cap * sizeof(*v));
            g_slabs.v = v ? v : g_slabs.v;
            g_slabs.cap = v ? cap : g_slabs.cap;
        }
        void *m = !low && g_slabs.n < g_slabs.cap
                      ? mmap(NULL, SLAB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) : MAP_FAILED;
        if (m != MAP_FAILED) {
            g_slabs.v[g_slabs.n++] = (Slab){m, 0};
            g_slabs.empty++;
        }
    }
    if (i < g_slabs.n) {
        Slab *s = &g_slabs.v[i];
        const unsigned b = (unsigned)__builtin_ctzll(~s->taken);
        g_slabs.empty -= !s->taken;
        s->taken |= 1ull << b;
        g_slabs.at = i;
        g_slabs.pieces++;
        p = s->p + (size_t)b * PIECE;
    }
    pthread_mutex_unlock(&g_slabs.mu);
    return p;
}

static void piece_free(uint8_t *p)
{
    pthread_mutex_lock(&g_slabs.mu);
    unsigned i = g_slabs.at < g_slabs.n ? g_slabs.at : 0;
    for (unsigned k = 0; k < g_slabs.n && (p < g_slabs.v[i].p || p >= g_slabs.v[i].p + SLAB); k++) {
        i = i + 1 < g_slabs.n ? i + 1 : 0;
    }
    Slab *s = &g_slabs.v[i];
    s->taken &= ~(1ull << ((size_t)(p - s->p) / PIECE));
    g_slabs.at = i;
    g_slabs.pieces--;
    if (!s->taken) {
        if (g_slabs.empty) {
            munmap(s->p, SLAB);
            *s = g_slabs.v[--g_slabs.n];
        } else {
            g_slabs.empty = 1;
        }
    }
    pthread_mutex_unlock(&g_slabs.mu);
}

/* ------------------------------------------------- the file on the disk */

/* Places of a piece each: for what there's no memory for, and for what's
 * kept for the next time (the end of this file). Each one's byte: how many
 * files here have their piece in it, and */
#define KEPT 0x80u              /* the table on the disk names it: not written over while it does */

static struct {
    pthread_mutex_t mu;
    char path[600];
    int fd;
    unsigned gen;               /* which file: another number, another one (atomic) */
    bool ours;                  /* it's path's; else one of this process's alone, gone with it */
    bool others;                /* path's is another process's */
    bool failed;
    uint8_t *place;
    uint32_t n, cap;
    uint32_t from;              /* no place before this one is free */
    uint32_t taken;
} g_disk = {.mu = PTHREAD_MUTEX_INITIALIZER, .fd = -1};

/* The file at path, this process's alone (-1: another has it) */
static int open_alone(const char *path)
{
#ifdef _WIN32
    return open(path, O_RDWR | O_CREAT | O_CLOEXEC | NC_O_ALONE, 0600);
#else
    const int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK) {
        close(fd);
        return -1;
    }
    return fd;
#endif
}

/* (g_disk.mu held, all of these) */
static bool disk_open(void)
{
    if (g_disk.fd >= 0 || g_disk.failed || !g_disk.path[0]) {
        return g_disk.fd >= 0;
    }
    g_disk.fd = g_disk.others ? -1 : open_alone(g_disk.path);
    g_disk.ours = g_disk.fd >= 0;
    if (!g_disk.ours) {
        char own[640];
        g_disk.others = true;
        snprintf(own, sizeof(own), "%s.%lu", g_disk.path, (unsigned long)getpid());
        g_disk.fd = open(own, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        g_disk.failed = g_disk.fd < 0;
        nc_log("xbased-native-io", "cache drives: %s is another xbased's or can't be made%s%s", g_disk.path,
               g_disk.failed ? ": " : "", g_disk.failed ? strerror(errno) : "");
        if (!g_disk.failed) {
            unlink(own);        /* (its name now, it with its last handle) */
        }
    }
    return g_disk.fd >= 0;
}

static void place_set(uint32_t i, uint8_t v)
{
    const uint8_t was = g_disk.place[i];
    g_disk.place[i] = v;
    g_disk.taken += (uint32_t)(v != 0) - (uint32_t)(was != 0);
    g_disk.from = !v && i < g_disk.from ? i : g_disk.from;
}

/* its last places off the file, if free */
static void disk_trim(void)
{
    const uint32_t was = g_disk.n;
    while (g_disk.n && !g_disk.place[g_disk.n - 1]) {
        g_disk.n--;
    }
    g_disk.from = g_disk.from > g_disk.n ? g_disk.n : g_disk.from;
    if (g_disk.n < was && ftruncate(g_disk.fd, (off_t)g_disk.n * PIECE) != 0) {
        nc_log("xbased-native-io", "cache drives: %s can't be cut: %s", g_disk.path, strerror(errno));
    }
}

/* room in the list for n places, those new ones free */
static bool disk_places(uint32_t n)
{
    if (n > g_disk.cap) {
        const uint32_t cap = n > g_disk.cap * 2 ? n + 1024 : g_disk.cap * 2;
        uint8_t *v = realloc(g_disk.place, cap);
        if (!v) {
            return false;
        }
        g_disk.place = v;
        g_disk.cap = cap;
    }
    if (n > g_disk.n) {
        memset(g_disk.place + g_disk.n, 0, n - g_disk.n);
        g_disk.n = n;
    }
    return true;
}

typedef struct Place {
    uintptr_t p;                /* as a file's piece holds it; 0: none */
    unsigned gen;               /* the file it's in */
    int fd;
} Place;

/* a free one, taken */
static Place disk_new(void)
{
    Place r = {0};
    pthread_mutex_lock(&g_disk.mu);
    if (disk_open()) {
        uint32_t i = g_disk.from;
        while (i < g_disk.n && g_disk.place[i]) {
            i++;
        }
        if (i < g_disk.n || disk_places(i + 1)) {
            place_set(i, 1);
            g_disk.from = i + 1;
            r = (Place){(uintptr_t)i << 1 | 1, g_disk.gen, g_disk.fd};
        }
    }
    pthread_mutex_unlock(&g_disk.mu);
    return r;
}

static void disk_free(uintptr_t p, unsigned gen)
{
    pthread_mutex_lock(&g_disk.mu);
    if (gen == g_disk.gen) {
        const uint32_t i = (uint32_t)(p >> 1);
        place_set(i, g_disk.place[i] - 1);
        if (i + 1 == g_disk.n) {
            disk_trim();        /* its room on the disk given back */
        }
    }
    pthread_mutex_unlock(&g_disk.mu);
}

static bool disk_kept(uintptr_t p)
{
    pthread_mutex_lock(&g_disk.mu);
    const bool r = g_disk.place[p >> 1] & KEPT;
    pthread_mutex_unlock(&g_disk.mu);
    return r;
}

static bool disk_io(int fd, uintptr_t p, size_t in, void *buf, size_t n, bool write)
{
    uint8_t *b = buf;
    while (n) {
        const off_t at = (off_t)(DISK_AT(p) + in);
        const ssize_t r = write ? pwrite(fd, b, n, at) : pread(fd, b, n, at);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            errno = r < 0 ? errno : EIO;
            return false;
        }
        b += r;
        in += (size_t)r;
        n -= (size_t)r;
    }
    return true;
}

/* ------------------------------------------------------ a file's contents */

/* (n->lock held, all of these) */
static size_t piece_len(const Node *n, size_t i)
{
    return i == 0 && n->small ? n->small : PIECE;
}

static void piece_let_go(Node *n, size_t i)
{
    const uintptr_t p = n->piece[i];
    if (!p) {
        return;
    }
    if (ON_DISK(p)) {
        disk_free(p, n->gen);
    } else if (i == 0 && n->small) {
        free((void *)p);
        n->small = 0;
    } else {
        piece_free((uint8_t *)p);
    }
    n->piece[i] = 0;
}

static bool piece_read(const Node *n, size_t i, size_t in, uint8_t *to, size_t c)
{
    const uintptr_t p = i < n->npiece ? n->piece[i] : 0;
    if (ON_DISK(p)) {
        return disk_io(g_disk.fd, p, in, to, c, false);
    }
    const size_t len = p ? piece_len(n, i) : 0, have = in < len ? (len - in < c ? len - in : c) : 0;
    if (have) {
        memcpy(to, (const uint8_t *)p + in, have);
    }
    if (have < c) {
        memset(to + have, 0, c - have);
    }
    return true;
}

/* Piece i made whole with c bytes of from at in, what it held around them
 * (nothing: zeros): in memory, or on the disk when there's none to spare */
static bool piece_make(Node *n, size_t i, size_t in, const uint8_t *from, size_t c)
{
    const uintptr_t was = n->piece[i];
    const size_t len = was ? piece_len(n, i) : 0;
    uint8_t *m = piece_new();
    uint8_t *b = m ? m : malloc(PIECE);
    if (!b) {
        errno = ENOSPC;
        return false;
    }
    if (ON_DISK(was)) {
        if (c < PIECE && !disk_io(g_disk.fd, was, 0, b, PIECE, false)) {
            const int e = errno;
            if (m) {
                piece_free(m);
            } else {
                free(b);
            }
            errno = e;
            return false;
        }
    } else if (len) {
        memcpy(b, (const uint8_t *)was, len);
    }
    if (in > len) {
        memset(b + len, 0, in - len);
    }
    if (in + c < PIECE) {
        const size_t rest = in + c > len ? in + c : len;
        memset(b + rest, 0, PIECE - rest);
    }
    memcpy(b + in, from, c);
    uintptr_t now = (uintptr_t)m;
    if (!m) {
        const Place at = disk_new();
        now = at.p;
        if (now && !disk_io(at.fd, now, 0, b, PIECE, true)) {
            const int e = errno;
            disk_free(now, at.gen);
            now = 0;
            errno = e;
        } else if (!now) {
            errno = ENOSPC;
        }
        free(b);
    }
    if (!now) {
        return false;
    }
    piece_let_go(n, i);
    n->piece[i] = now;
    return true;
}

static bool piece_write(Node *n, size_t i, size_t in, const uint8_t *from, size_t c)
{
    if (i >= n->npiece) {
        const size_t want = i + 1 > n->npiece * 2 ? i + 1 : n->npiece * 2;
        uintptr_t *v = realloc(n->piece, want * sizeof(*v));
        if (!v) {
            errno = ENOSPC;
            return false;
        }
        memset(v + n->npiece, 0, (want - n->npiece) * sizeof(*v));
        n->piece = v;
        n->npiece = want;
    }
    const uintptr_t p = n->piece[i];
    if (ON_DISK(p)) {
        return disk_kept(p) ? piece_make(n, i, in, from, c) : disk_io(g_disk.fd, p, in, (void *)from, c, true);
    }
    const size_t len = p ? piece_len(n, i) : 0;
    if (in + c > len) {
        const size_t need = in + c;
        if (i != 0 || need > PIECE / 2 || n->size > PIECE / 2) {
            return piece_make(n, i, in, from, c);
        }
        size_t more = len ? len : SMALL;
        while (more < need) {
            more *= 2;
        }
        uint8_t *m = realloc((void *)p, more);
        if (!m) {
            return piece_make(n, i, in, from, c);
        }
        memset(m + len, 0, more - len);
        n->small = (uint32_t)more;
        n->piece[i] = (uintptr_t)m;
    }
    memcpy((uint8_t *)n->piece[i] + in, from, c);
    return true;
}

static void changed(Node *n)
{
    const uint64_t t = stamp();
    __atomic_add_fetch(&g_changes, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&n->mtime, t, __ATOMIC_RELAXED);
    __atomic_store_n(&n->ctime, t, __ATOMIC_RELAXED);
}

static uint64_t node_size(const Node *n)
{
    return n->dir ? 0 : __atomic_load_n(&n->size, __ATOMIC_ACQUIRE);
}

static ssize_t node_read(Node *n, void *buf, size_t len, uint64_t off)
{
    pthread_mutex_lock(&n->lock);
    len = off >= n->size ? 0 : n->size - off < len ? (size_t)(n->size - off) : len;
    uint8_t *to = buf;
    bool ok = true;
    for (size_t left = len; ok && left;) {
        const size_t in = (size_t)(off % PIECE), c = left < PIECE - in ? left : PIECE - in;
        ok = piece_read(n, (size_t)(off / PIECE), in, to, c);
        to += c;
        off += c;
        left -= c;
    }
    pthread_mutex_unlock(&n->lock);
    return ok ? (ssize_t)len : -1;
}

static ssize_t node_write(Node *n, const void *buf, size_t len, uint64_t off)
{
    pthread_mutex_lock(&n->lock);
    const uint8_t *from = buf;
    size_t left = len;
    while (left) {
        const size_t in = (size_t)(off % PIECE), c = left < PIECE - in ? left : PIECE - in;
        if (!piece_write(n, (size_t)(off / PIECE), in, from, c)) {
            break;
        }
        from += c;
        off += c;
        left -= c;
        if (off > n->size) {
            __atomic_store_n(&n->size, off, __ATOMIC_RELEASE);
        }
    }
    if (left < len) {
        changed(n);
    }
    pthread_mutex_unlock(&n->lock);
    return left < len || !len ? (ssize_t)(len - left) : -1;
}

static int node_truncate(Node *n, uint64_t len)
{
    pthread_mutex_lock(&n->lock);
    if (len < n->size) {
        /* what's past it reads as zeros if the file grows again */
        const size_t keep = (size_t)((len + PIECE - 1) / PIECE), in = (size_t)(len % PIECE);
        for (size_t i = keep; i < n->npiece; i++) {
            piece_let_go(n, i);
        }
        if (in && keep <= n->npiece) {
            const uintptr_t p = n->piece[keep - 1];
            if (ON_DISK(p)) {
                uint8_t *z = calloc(1, PIECE - in);
                if (z) {
                    piece_write(n, keep - 1, in, z, PIECE - in);
                }
                free(z);
            } else if (p && in < piece_len(n, keep - 1)) {
                memset((uint8_t *)p + in, 0, piece_len(n, keep - 1) - in);
            }
        }
        if (!keep) {
            free(n->piece);
            n->piece = NULL;
            n->npiece = 0;
        }
    }
    __atomic_store_n(&n->size, len, __ATOMIC_RELEASE);
    changed(n);
    pthread_mutex_unlock(&n->lock);
    return 0;
}

/* --------------------------------------------------------------- the tree */

/* (g_tree held, all of these) */
static uint32_t name_hash(const char *name)
{
    char g[NAME];
    nc_name_from_host(name, g, sizeof(g));
    uint32_t h = 2166136261u;
    for (const char *c = g; *c; c++) {
        h = (h ^ nc_rtl_upper((uint8_t)*c)) * 16777619u;
    }
    return h;
}

static Node *child(const Node *d, const char *name)
{
    const uint32_t h = name_hash(name);
    char a[NAME], b[NAME];
    for (unsigned i = 0; i < d->n; i++) {
        if (d->in[i].hash == h) {
            nc_name_from_host(name, a, sizeof(a));
            nc_name_from_host(d->in[i].n->name, b, sizeof(b));
            if (nc_name_same(a, b)) {
                return d->in[i].n;
            }
        }
    }
    return NULL;
}

/* The node path names, or NULL (errno). *up: the folder its last name is or
 * would be in (NULL: none, or the root's), last that name. */
static Node *find(const char *path, Node **up, char last[NAME])
{
    const char *p = path + sizeof(NC_MEM_ROOT) - 1;
    Node *n = &g_root;
    *up = NULL;
    for (;;) {
        while (is_sep(*p)) {
            p++;
        }
        if (!*p) {
            return n;
        }
        const size_t len = strcspn(p, "/\\");
        if (!n->dir || len >= NAME) {
            errno = n->dir ? ENAMETOOLONG : ENOTDIR;
            *up = NULL;
            return NULL;
        }
        memcpy(last, p, len);
        last[len] = 0;
        p += len;
        *up = n;
        n = child(n, last);
        if (!n) {
            while (is_sep(*p)) {
                p++;
            }
            if (*p) {
                *up = NULL;
            }
            errno = ENOENT;
            return NULL;
        }
    }
}

static bool put_in(Node *d, Node *n)
{
    if (d->n == d->cap) {
        const unsigned cap = d->cap ? d->cap * 2 : 16;
        Entry *in = realloc(d->in, cap * sizeof(*in));
        if (!in) {
            errno = ENOSPC;
            return false;
        }
        d->in = in;
        d->cap = cap;
    }
    d->in[d->n++] = (Entry){name_hash(n->name), n};
    changed(d);
    n->up = d;
    return true;
}

static void take_out(Node *n)
{
    Node *d = n->up;
    unsigned i = 0;
    while (i < d->n && d->in[i].n != n) {
        i++;
    }
    if (i < d->n) {
        memmove(&d->in[i], &d->in[i + 1], (d->n - i - 1) * sizeof(d->in[0]));
        d->n--;
        changed(d);
    }
    n->up = NULL;
}

static Node *node_new(Node *d, const char *name, bool dir)
{
    Node *n = calloc(1, sizeof(*n));
    char *s = n ? strdup(name) : NULL;
    if (!s) {
        free(n);
        errno = ENOSPC;
        return NULL;
    }
    n->name = s;
    n->dir = dir;
    n->id = ++g_ids;
    n->birth = n->atime = n->mtime = n->ctime = stamp();
    n->gen = __atomic_load_n(&g_disk.gen, __ATOMIC_RELAXED);
    if (!put_in(d, n)) {
        free(s);
        free(n);
        return NULL;
    }
    pthread_mutex_init(&n->lock, NULL);
    return n;
}

/* A node in no folder and open nowhere, and what's in it, let go of (g_tree
 * not held) */
static void node_free(Node *n)
{
    for (unsigned i = 0; i < n->n; i++) {
        Node *c = n->in[i].n;
        pthread_mutex_lock(&g_tree);
        c->up = NULL;
        const bool open = c->refs != 0;     /* (its last close does it) */
        pthread_mutex_unlock(&g_tree);
        if (!open) {
            node_free(c);
        }
    }
    free(n->in);
    for (size_t i = 0; i < n->npiece; i++) {
        piece_let_go(n, i);
    }
    free(n->piece);
    pthread_mutex_destroy(&n->lock);
    free(n->name);
    free(n);
}

/* The threads at that, how many: another file on the disk waits for them
 * (their pieces' places are the one before's) */
static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    unsigned n;
} g_freeing = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER};

static void freeing(int more)
{
    pthread_mutex_lock(&g_freeing.mu);
    g_freeing.n += (unsigned)more;
    while (!more && g_freeing.n) {
        pthread_cond_wait(&g_freeing.cv, &g_freeing.mu);
    }
    if (!g_freeing.n) {
        pthread_cond_broadcast(&g_freeing.cv);
    }
    pthread_mutex_unlock(&g_freeing.mu);
}

static void *free_thread(void *arg)
{
    node_free(arg);
    freeing(-1);
    return NULL;
}

/* (on a thread of its own when there's much of it: giving back 700 MB takes
 * tens of milliseconds) */
static void node_gone(Node *n)
{
    if (n->dir ? n->n > 0 : n->npiece > BIG) {
        pthread_t t;
        freeing(1);
        if (pthread_create(&t, NULL, free_thread, n) == 0) {
            pthread_detach(t);
            return;
        }
        freeing(-1);
    }
    node_free(n);
}

/* ------------------------------------------------------------ descriptors */

static bool is_mem_fd(int fd)
{
    return fd >= FD_FIRST && fd < FD_FIRST + FDS;
}

static Node *fd_node(int fd)
{
    Node *n = __atomic_load_n(&g_fd[fd - FD_FIRST], __ATOMIC_ACQUIRE);
    if (!n) {
        errno = EBADF;
    }
    return n;
}

/* (g_tree held) */
static int fd_new(Node *n)
{
    for (unsigned k = 0; k < FDS; k++) {
        const unsigned i = (g_fd_next + k) % FDS;
        if (!g_fd[i]) {
            __atomic_store_n(&g_fd[i], n, __ATOMIC_RELEASE);
            n->refs++;
            g_fd_next = i + 1;
            return FD_FIRST + (int)i;
        }
    }
    errno = EMFILE;
    return -1;
}

int nc_fs_open(const char *path, int flags)
{
    if (!nc_mem_path(path)) {
        return open(path, flags, 0664);
    }
    Node *up;
    char last[NAME];
    pthread_mutex_lock(&g_tree);
    Node *n = find(path, &up, last);
    if (!n && up && (flags & O_CREAT)) {
        n = node_new(up, last, false);
    } else if (n && (flags & O_CREAT) && (flags & O_EXCL)) {
        errno = EEXIST;
        n = NULL;
    } else if (n && n->dir) {
        errno = EISDIR;
        n = NULL;
    }
    const int fd = n ? fd_new(n) : -1;
    pthread_mutex_unlock(&g_tree);
    if (fd >= 0 && (flags & O_TRUNC)) {
        node_truncate(n, 0);
    }
    return fd;
}

/* n held no longer (g_tree not held) */
static void node_put(Node *n)
{
    pthread_mutex_lock(&g_tree);
    const bool gone = !--n->refs && !n->up;
    pthread_mutex_unlock(&g_tree);
    if (gone) {
        node_gone(n);
    }
}

int nc_fs_close(int fd)
{
    if (!is_mem_fd(fd)) {
        return close(fd);
    }
    pthread_mutex_lock(&g_tree);
    Node *n = fd_node(fd);
    if (n) {
        __atomic_store_n(&g_fd[fd - FD_FIRST], NULL, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_tree);
    if (n) {
        node_put(n);
    }
    return n ? 0 : -1;
}

int nc_fs_dup(int fd)
{
    if (!is_mem_fd(fd)) {
        return dup(fd);
    }
    pthread_mutex_lock(&g_tree);
    Node *n = fd_node(fd);
    const int r = n ? fd_new(n) : -1;
    pthread_mutex_unlock(&g_tree);
    return r;
}

ssize_t nc_fs_pread(int fd, void *buf, size_t n, int64_t off)
{
    if (!is_mem_fd(fd)) {
        return pread(fd, buf, n, (off_t)off);
    }
    Node *f = fd_node(fd);
    return f ? node_read(f, buf, n, (uint64_t)off) : -1;
}

ssize_t nc_fs_pwrite(int fd, const void *buf, size_t n, int64_t off)
{
    if (!is_mem_fd(fd)) {
        return pwrite(fd, buf, n, (off_t)off);
    }
    Node *f = fd_node(fd);
    return f ? node_write(f, buf, n, (uint64_t)off) : -1;
}

int nc_fs_ftruncate(int fd, int64_t len)
{
    if (!is_mem_fd(fd)) {
        return ftruncate(fd, (off_t)len);
    }
    if (len < 0) {
        errno = EINVAL;
        return -1;
    }
    Node *f = fd_node(fd);
    return f ? node_truncate(f, (uint64_t)len) : -1;
}

int nc_fs_fsync(int fd)
{
    return is_mem_fd(fd) ? 0 : fsync(fd);
}

/* ------------------------------------------------------------ their facts */

static void info_of(const Node *n, NcMemInfo *info)
{
    *info = (NcMemInfo){n->dir, node_size(n), n->birth, __atomic_load_n(&n->atime, __ATOMIC_RELAXED),
                        __atomic_load_n(&n->mtime, __ATOMIC_RELAXED), __atomic_load_n(&n->ctime, __ATOMIC_RELAXED)};
}

#ifndef _WIN32
static struct timespec ns_ts(uint64_t ns)
{
    return (struct timespec){(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
}
#endif

static void stat_of(const Node *n, struct stat *st)
{
    NcMemInfo i;
    info_of(n, &i);
    memset(st, 0, sizeof(*st));
    st->st_mode = i.dir ? S_IFDIR | 0775 : S_IFREG | 0664;
    st->st_nlink = 1;
    st->st_size = (off_t)i.size;
    st->st_ino = (ino_t)n->id;
#ifdef _WIN32
    st->st_atime = (time_t)(i.atime_ns / 1000000000ull);
    st->st_mtime = (time_t)(i.mtime_ns / 1000000000ull);
    st->st_ctime = (time_t)(i.birth_ns / 1000000000ull);    /* (as its own stat has it) */
#else
    st->st_atim = ns_ts(i.atime_ns);
    st->st_mtim = ns_ts(i.mtime_ns);
    st->st_ctim = ns_ts(i.ctime_ns);
#endif
}

int nc_fs_fstat(int fd, struct stat *st)
{
    if (!is_mem_fd(fd)) {
        return fstat(fd, st);
    }
    const Node *n = fd_node(fd);
    if (n) {
        stat_of(n, st);
    }
    return n ? 0 : -1;
}

int nc_fs_stat(const char *path, struct stat *st)
{
    if (!nc_mem_path(path)) {
        return stat(path, st);
    }
    Node *up;
    char last[NAME];
    pthread_mutex_lock(&g_tree);
    const Node *n = find(path, &up, last);
    if (n) {
        stat_of(n, st);
    }
    pthread_mutex_unlock(&g_tree);
    return n ? 0 : -1;
}

static void set_times(Node *n, const struct timespec ts[2])
{
    uint64_t *const at[2] = {&n->atime, &n->mtime};
    const uint64_t now = stamp();
    for (int i = 0; i < 2; i++) {
        if (ts[i].tv_nsec != UTIME_OMIT) {
            const uint64_t t = ts[i].tv_nsec == UTIME_NOW ? now
                               : ts[i].tv_sec < 0 ? 0 : (uint64_t)ts[i].tv_sec * 1000000000ull + (uint64_t)ts[i].tv_nsec;
            __atomic_store_n(at[i], t, __ATOMIC_RELAXED);
        }
    }
    __atomic_store_n(&n->ctime, now, __ATOMIC_RELAXED);
}

int nc_fs_futimens(int fd, const struct timespec ts[2])
{
    if (!is_mem_fd(fd)) {
        return futimens(fd, ts);
    }
    Node *n = fd_node(fd);
    if (n) {
        set_times(n, ts);
    }
    return n ? 0 : -1;
}

int nc_fs_utimens(const char *path, const struct timespec ts[2])
{
    if (!nc_mem_path(path)) {
        return utimensat(AT_FDCWD, path, ts, 0);
    }
    Node *up;
    char last[NAME];
    pthread_mutex_lock(&g_tree);
    Node *n = find(path, &up, last);
    if (n) {
        set_times(n, ts);
    }
    pthread_mutex_unlock(&g_tree);
    return n ? 0 : -1;
}

/* ------------------------------------------------------------ their names */

int nc_fs_rename(const char *from, const char *to)
{
    if (!nc_mem_path(from) || !nc_mem_path(to)) {
        if (nc_mem_path(from) || nc_mem_path(to)) {
            errno = EXDEV;
            return -1;
        }
        return rename(from, to);
    }
    Node *up, *over_up;
    char last[NAME], name[NAME];
    Node *gone = NULL;
    int r = -1;
    pthread_mutex_lock(&g_tree);
    Node *n = find(from, &up, last);
    Node *over = n ? find(to, &over_up, name) : NULL;
    bool inside = false;
    for (const Node *d = n ? over_up : NULL; d; d = d->up) {
        inside |= d == n;
    }
    char *s = NULL;
    if (!n) {
        /* (errno as it was found) */
    } else if (n == &g_root || !over_up || inside) {
        errno = over_up || n == &g_root ? EINVAL : ENOENT;
    } else if (over == n && !strcmp(n->name, name)) {
        r = 0;
    } else if (over && over != n && (over->dir != n->dir || over->n)) {
        errno = over->n ? ENOTEMPTY : over->dir ? EISDIR : ENOTDIR;
    } else if (!(s = strdup(name))) {
        errno = ENOSPC;
    } else {
        if (over && over != n) {
            take_out(over);
            gone = over->refs ? NULL : over;
        }
        take_out(n);
        char *was = n->name;
        n->name = s;
        if (put_in(over_up, n)) {
            free(was);
            __atomic_store_n(&n->ctime, stamp(), __ATOMIC_RELAXED);
            r = 0;
        } else {
            n->name = was;      /* (its old place has the room it left) */
            free(s);
            put_in(up, n);
        }
    }
    pthread_mutex_unlock(&g_tree);
    if (gone) {
        node_gone(gone);
    }
    return r;
}

static int take_away(const char *path, bool dir)
{
    Node *up;
    char last[NAME];
    pthread_mutex_lock(&g_tree);
    Node *n = find(path, &up, last);
    if (n && (n == &g_root || n->dir != dir || n->n)) {
        errno = n->dir && !dir ? EISDIR : n->dir ? ENOTEMPTY : ENOTDIR;
        n = NULL;
    }
    bool gone = false;
    if (n) {
        take_out(n);
        gone = !n->refs;
    }
    pthread_mutex_unlock(&g_tree);
    if (gone) {
        node_gone(n);
    }
    return n ? 0 : -1;
}

int nc_fs_unlink(const char *path)
{
    return nc_mem_path(path) ? take_away(path, false) : unlink(path);
}

int nc_fs_rmdir(const char *path)
{
    return nc_mem_path(path) ? take_away(path, true) : rmdir(path);
}

int nc_fs_mkdir(const char *path)
{
    if (!nc_mem_path(path)) {
        return mkdir(path, 0775);
    }
    Node *up;
    char last[NAME];
    pthread_mutex_lock(&g_tree);
    const Node *n = find(path, &up, last);
    int r = -1;
    if (n) {
        errno = EEXIST;
    } else if (up) {
        r = node_new(up, last, true) ? 0 : -1;
    }
    pthread_mutex_unlock(&g_tree);
    return r;
}

/* ------------------------------------------------------ the memory's alone */

bool nc_mem_info(const char *path, NcMemInfo *info)
{
    Node *up;
    char last[NAME];
    pthread_mutex_lock(&g_tree);
    const Node *n = find(path, &up, last);
    if (n) {
        info_of(n, info);
    } else if (!up) {
        errno = ENOTDIR;
    }
    pthread_mutex_unlock(&g_tree);
    return n != NULL;
}

bool nc_mem_find(const char *dir, const char *name, char *real, size_t cap, NcMemInfo *info)
{
    Node *up;
    char last[NAME];
    pthread_mutex_lock(&g_tree);
    const Node *d = find(dir, &up, last);
    const Node *n = d && d->dir && strlen(name) < NAME ? child(d, name) : NULL;
    if (n) {
        snprintf(real, cap, "%s", n->name);
        info_of(n, info);
    }
    pthread_mutex_unlock(&g_tree);
    return n != NULL;
}

bool nc_mem_each(const char *dir, void (*fn)(void *ud, const char *name, const NcMemInfo *info), void *ud)
{
    /* (copied first: fn may call any of these) */
    struct Item {
        char *name;
        NcMemInfo info;
    } *v = NULL;
    unsigned count = 0;
    Node *up;
    char last[NAME];
    pthread_mutex_lock(&g_tree);
    const Node *d = find(dir, &up, last);
    const bool there = d && d->dir;
    if (there && d->n) {
        v = malloc(d->n * sizeof(*v));
        for (; v && count < d->n; count++) {
            v[count].name = strdup(d->in[count].n->name);
            info_of(d->in[count].n, &v[count].info);
        }
    }
    pthread_mutex_unlock(&g_tree);
    for (unsigned i = 0; i < count; i++) {
        if (v[i].name) {
            fn(ud, v[i].name, &v[i].info);
        }
        free(v[i].name);
    }
    free(v);
    return there;
}

static uint64_t usage_of(const Node *n, uint64_t cluster)
{
    uint64_t t = n->dir ? 0 : (node_size(n) + cluster - 1) / cluster * cluster;
    for (unsigned i = 0; i < n->n; i++) {
        t += usage_of(n->in[i].n, cluster);
    }
    return t;
}

uint64_t nc_mem_usage(const char *dir, uint32_t cluster)
{
    Node *up;
    char last[NAME];
    pthread_mutex_lock(&g_tree);
    const Node *d = find(dir, &up, last);
    const uint64_t t = d ? usage_of(d, cluster) : 0;
    pthread_mutex_unlock(&g_tree);
    return t;
}

void nc_mem_empty(const char *dir)
{
    /* (its entries to a folder of no name, gone at once) */
    Node *old = calloc(1, sizeof(*old));
    Node *up;
    char last[NAME];
    if (!old) {
        return;
    }
    old->dir = true;
    pthread_mutex_init(&old->lock, NULL);
    pthread_mutex_lock(&g_tree);
    Node *d = find(dir, &up, last);
    if (d && d->dir && d->n) {
        old->in = d->in;
        old->n = d->n;
        d->in = NULL;
        d->n = d->cap = 0;
        changed(d);
        for (unsigned i = 0; i < old->n; i++) {
            old->in[i].n->up = old;
        }
    }
    pthread_mutex_unlock(&g_tree);
    node_gone(old);
}

/* ------------------------------------------------ kept for the next time */

/* The table: this, then the root's entries, each {kind, its name's length,
 * its name, its three times} and a folder's entries to an END, a file's
 * bytes {size, them}, or its pieces' places {size, how many, their numbers
 * + 1 (0: zeros)}. */
#define TABLE_MAGIC 0x31434258u /* "XBC1" */
typedef struct TableHead {
    uint32_t magic, places;     /* in the file: it's this long at least */
    uint64_t len, hash;         /* of what follows */
} TableHead;
enum { T_END, T_FOLDER, T_BYTES, T_PIECES };
#define DEEP 32                 /* folders in folders */

static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    unsigned run;               /* the keeping that counts: another number, and the one at it stops (atomic) */
    bool on;                    /* it's at it */
    unsigned threads;           /* those there are: a stopped one may be waiting for the disk */
    bool here;                  /* the files are g_disk.path's session's */
    uint64_t kept;              /* g_changes as the table on the disk has them */
} g_keep = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER};

static void table_path(char *p, size_t cap, const char *end)
{
    pthread_mutex_lock(&g_disk.mu);
    snprintf(p, cap, "%s.idx%s", g_disk.path, end);
    pthread_mutex_unlock(&g_disk.mu);
}

typedef struct Table {
    uint8_t *p;
    size_t n, cap;
    uint8_t *named;             /* by place: it names it */
    uint32_t places;            /* past the last one it names */
    bool fail;
} Table;

static void *put_room(Table *t, size_t n)
{
    if (!t->fail && t->n + n > t->cap) {
        const size_t cap = t->n + n > t->cap * 2 ? t->n + n + 4096 : t->cap * 2;
        uint8_t *p = realloc(t->p, cap);
        t->fail = !p;
        t->p = p ? p : t->p;
        t->cap = p ? cap : t->cap;
    }
    if (t->fail) {
        return NULL;
    }
    t->n += n;
    return t->p + t->n - n;
}

static void put(Table *t, const void *v, size_t n)
{
    void *to = put_room(t, n);
    if (to) {
        memcpy(to, v, n);
    }
}

/* (n->lock held) */
static void table_pieces(Table *t, const Node *n)
{
    uint32_t count = (uint32_t)n->npiece;
    while (count && !n->piece[count - 1]) {
        count--;
    }
    put(t, &count, 4);
    for (uint32_t i = 0; i < count && !t->fail; i++) {
        const uintptr_t p = n->piece[i];
        const uint32_t v = p ? (uint32_t)(p >> 1) + 1 : 0;      /* (its place, from 1) */
        put(t, &v, 4);
        if (p && (!ON_DISK(p) || v > t->places)) {
            t->fail |= !ON_DISK(p);
            uint8_t *named = t->fail ? NULL : realloc(t->named, v);
            if (!named) {
                t->fail = true;
                return;
            }
            memset(named + t->places, 0, v - t->places);
            t->named = named;
            t->places = v;
        }
        if (v) {
            t->named[v - 1] = 1;
        }
    }
}

/* A file this short is in the table, bytes and all: no place of 64 KB for
 * each of the thousands of a few KB a title may have */
static bool in_table(uint64_t size)
{
    return size <= PIECE / 2;
}

/* (g_tree held) */
static void table_folder(Table *t, const Node *d)
{
    for (unsigned i = 0; i < d->n && !t->fail; i++) {
        Node *n = d->in[i].n;
        pthread_mutex_lock(&n->lock);
        const uint64_t size = n->size;
        const uint8_t head[2] = {n->dir ? T_FOLDER : in_table(size) ? T_BYTES : T_PIECES, (uint8_t)strlen(n->name)};
        const uint64_t times[3] = {n->birth, __atomic_load_n(&n->atime, __ATOMIC_RELAXED),
                                   __atomic_load_n(&n->mtime, __ATOMIC_RELAXED)};
        put(t, head, 2);
        put(t, n->name, head[1]);
        put(t, times, sizeof(times));
        if (head[0] != T_FOLDER) {
            put(t, &size, 8);
        }
        if (head[0] == T_PIECES) {
            table_pieces(t, n);
        } else if (head[0] == T_BYTES && size) {
            uint8_t *to = put_room(t, (size_t)size);
            t->fail |= !to || !piece_read(n, 0, 0, to, (size_t)size);
        }
        pthread_mutex_unlock(&n->lock);
        if (head[0] == T_FOLDER) {
            table_folder(t, n);
            const uint8_t end = T_END;
            put(t, &end, 1);
        }
    }
}

typedef struct Files {
    Node **v;
    size_t n, cap;
    bool fail;
} Files;

/* The files under d whose pieces go to the disk, held (g_tree held) */
static void gather(Files *f, const Node *d)
{
    for (unsigned i = 0; i < d->n && !f->fail; i++) {
        Node *n = d->in[i].n;
        if (n->dir) {
            gather(f, n);
            continue;
        }
        if (in_table(node_size(n))) {
            continue;
        }
        if (f->n == f->cap) {
            const size_t cap = f->cap ? f->cap * 2 : 64;
            Node **v = realloc(f->v, cap * sizeof(*v));
            if (!v) {
                f->fail = true;
                return;
            }
            f->v = v;
            f->cap = cap;
        }
        n->refs++;
        f->v[f->n++] = n;
    }
}

static bool counts(unsigned run)
{
    return __atomic_load_n(&g_keep.run, __ATOMIC_ACQUIRE) == run;
}

/* n's pieces in memory to the disk (b: a piece's room). No lock held as one
 * is written: a drive may take its time, and a session that begins stops
 * this without waiting for it. A piece that changed since, or let go of, is
 * after that stop: n's lock has it seen here. */
static bool pieces_out(Node *n, unsigned run, uint8_t *b, uint64_t *wrote)
{
    bool ok = true, more = true;
    for (size_t i = 0; ok && more; i++) {
        pthread_mutex_lock(&n->lock);
        more = i < n->npiece;
        const uintptr_t p = more ? n->piece[i] : 0;
        const bool here = p && !ON_DISK(p);
        if (here) {
            piece_read(n, i, 0, b, PIECE);
        }
        pthread_mutex_unlock(&n->lock);
        if (!here) {
            ok = counts(run);
            continue;
        }
        const Place at = disk_new();
        ok = at.p && disk_io(at.fd, at.p, 0, b, PIECE, true);
        pthread_mutex_lock(&n->lock);
        ok = ok && counts(run);
        if (ok) {
            piece_let_go(n, i);
            n->piece[i] = at.p;
            *wrote += PIECE;
        }
        pthread_mutex_unlock(&n->lock);
        if (!ok && at.p) {
            disk_free(at.p, at.gen);
        }
    }
    return ok;
}

static bool write_whole(const char *path, const void *p, size_t n)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    bool ok = fd >= 0;
    for (size_t at = 0; ok && at < n;) {
        const ssize_t w = pwrite(fd, (const uint8_t *)p + at, n - at < SLAB ? n - at : SLAB, (off_t)at);
        ok = w > 0 || (w < 0 && errno == EINTR);
        at += w > 0 ? (size_t)w : 0;
    }
    ok = ok && fsync(fd) == 0;
    if (fd >= 0) {
        ok = close(fd) == 0 && ok;
    }
    return ok;
}

/* The table on the disk names these places (NULL: there's none) */
static void places_kept(const Table *t)
{
    pthread_mutex_lock(&g_disk.mu);
    for (uint32_t i = 0; i < g_disk.n; i++) {
        const uint8_t kept = t && i < t->places && t->named[i] ? KEPT : 0;
        place_set(i, (uint8_t)((g_disk.place[i] & (uint8_t)~KEPT) | kept));
    }
    if (g_disk.fd >= 0) {
        disk_trim();
    }
    pthread_mutex_unlock(&g_disk.mu);
}

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void *keep_thread(void *arg)
{
    const unsigned run = (unsigned)(uintptr_t)arg;
    const uint64_t t0 = mono_ns();
    pthread_mutex_lock(&g_disk.mu);
    const bool ours = disk_open() && g_disk.ours;
    const int fd = g_disk.fd;
    pthread_mutex_unlock(&g_disk.mu);
    Files f = {0};
    uint64_t wrote = 0;
    bool ok = ours;
    errno = 0;
    if (ok) {
        pthread_mutex_lock(&g_tree);
        gather(&f, &g_root);
        pthread_mutex_unlock(&g_tree);
    }
    uint8_t *b = malloc(PIECE);
    ok = ok && b && !f.fail;
    for (size_t i = 0; i < f.n; i++) {
        ok = ok && pieces_out(f.v[i], run, b, &wrote);
        node_put(f.v[i]);
    }
    int e = errno;
    free(f.v);
    free(b);
    if (ok && wrote && fsync(fd) != 0) {
        e = errno;
        ok = false;
    }

    char path[620], next[620];
    table_path(path, sizeof(path), "");
    table_path(next, sizeof(next), ".new");
    Table t = {0};
    if (ok) {
        /* (one stopped as it wrote its table: that file is this one's too) */
        pthread_mutex_lock(&g_keep.mu);
        while (g_keep.threads > 1 && counts(run)) {
            pthread_cond_wait(&g_keep.cv, &g_keep.mu);
        }
        pthread_mutex_unlock(&g_keep.mu);
    }
    if (ok && counts(run)) {
        TableHead h = {TABLE_MAGIC, 0, 0, 0};
        put(&t, &h, sizeof(h));
        pthread_mutex_lock(&g_tree);
        table_folder(&t, &g_root);
        pthread_mutex_unlock(&g_tree);
        ok = !t.fail;
        if (ok) {
            h.places = t.places;
            h.len = t.n - sizeof(h);
            h.hash = XXH3_64bits(t.p + sizeof(h), (size_t)h.len);
            memcpy(t.p, &h, sizeof(h));
            ok = write_whole(next, t.p, t.n);
            e = errno;
        }
    }
    pthread_mutex_lock(&g_keep.mu);
    if (counts(run)) {
        if (ok && rename(next, path) != 0) {
            e = errno;
            ok = false;
        }
        if (ok) {
            places_kept(&t);
            g_keep.kept = __atomic_load_n(&g_changes, __ATOMIC_RELAXED);
            nc_log("xbased-native-io", "cache drives: kept for the next time, %.1f MiB written in %.0f ms",
                   (wrote + t.n) / 1048576.0, (mono_ns() - t0) / 1e6);
        } else {
            /* (the next session with what the one before left, or nothing) */
            if (ours) {
                nc_log("xbased-native-io", "cache drives: can't be kept for the next time: %s", strerror(e));
            }
            g_keep.here = false;
            nc_mem_empty(NC_MEM_ROOT);
        }
        g_keep.on = false;
    }
    g_keep.threads--;
    pthread_cond_broadcast(&g_keep.cv);
    pthread_mutex_unlock(&g_keep.mu);
    free(t.p);
    free(t.named);
    return NULL;
}

void nc_mem_keep(void)
{
    pthread_mutex_lock(&g_keep.mu);
    if (!g_keep.on && g_keep.here && g_keep.kept != __atomic_load_n(&g_changes, __ATOMIC_RELAXED)) {
        const unsigned run = __atomic_add_fetch(&g_keep.run, 1, __ATOMIC_RELEASE);
        pthread_t t;
        g_keep.on = pthread_create(&t, NULL, keep_thread, (void *)(uintptr_t)run) == 0;
        g_keep.threads += g_keep.on;
        if (g_keep.on) {
            pthread_detach(t);
        }
    }
    pthread_mutex_unlock(&g_keep.mu);
}

bool nc_mem_keep_wait(int ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000;
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&g_keep.mu);
    while (g_keep.on && pthread_cond_timedwait(&g_keep.cv, &g_keep.mu, &ts) == 0) {
    }
    const bool done = !g_keep.on;
    pthread_mutex_unlock(&g_keep.mu);
    return done;
}

/* A keeping at it stopped: what it wrote stays the files', its table isn't
 * put in place */
static void keep_stop(void)
{
    pthread_mutex_lock(&g_keep.mu);
    __atomic_add_fetch(&g_keep.run, 1, __ATOMIC_RELEASE);
    g_keep.on = false;
    pthread_cond_broadcast(&g_keep.cv);
    pthread_mutex_unlock(&g_keep.mu);
}

/* ---- and back */

typedef struct Back {
    const uint8_t *p;
    size_t n;
    bool fail;
    unsigned files;
} Back;

static const void *get(Back *r, size_t n)
{
    r->fail |= n > r->n;
    if (r->fail) {
        return NULL;
    }
    r->p += n;
    r->n -= n;
    return r->p - n;
}

/* a file's pieces, on the disk where the table says (n new, nobody else's) */
static void back_pieces(Back *r, Node *n)
{
    const void *c = get(r, 4);
    uint32_t count = 0;
    if (c) {
        memcpy(&count, c, 4);
    }
    const uint8_t *v = count <= n->size / PIECE + 1 ? get(r, (size_t)count * 4) : NULL;
    r->fail |= !v;
    n->piece = v && count ? calloc(count, sizeof(*n->piece)) : NULL;
    r->fail |= count && !n->piece;
    if (r->fail) {
        return;
    }
    n->npiece = count;
    pthread_mutex_lock(&g_disk.mu);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t at;
        memcpy(&at, v + (size_t)i * 4, 4);
        if (at > g_disk.n || (at && (g_disk.place[at - 1] & ~KEPT) >= KEPT - 1)) {
            r->fail = true;
        } else if (at) {
            place_set(at - 1, (g_disk.place[at - 1] + 1) | KEPT);
            n->piece[i] = (uintptr_t)(at - 1) << 1 | 1;
        }
    }
    pthread_mutex_unlock(&g_disk.mu);
}

/* (g_tree held) */
static void back_folder(Back *r, Node *d, unsigned deep)
{
    for (;;) {
        const uint8_t *head = !deep && !r->n ? NULL : get(r, 1);
        if (!head || head[0] == T_END) {
            return;
        }
        const uint8_t kind = head[0], *len = get(r, 1);
        const char *text = len ? get(r, *len) : NULL;
        uint64_t times[3];
        const void *t = text ? get(r, sizeof(times)) : NULL;
        r->fail |= !t || !*len || kind > T_PIECES || deep >= DEEP;
        if (r->fail) {
            return;
        }
        char name[NAME];
        memcpy(name, text, *len);
        name[*len] = 0;
        Node *n = node_new(d, name, kind == T_FOLDER);
        if (!n) {
            r->fail = true;
            return;
        }
        memcpy(times, t, sizeof(times));
        if (kind == T_FOLDER) {
            back_folder(r, n, deep + 1);
        } else {
            const void *s = get(r, 8);
            uint64_t size = 0;
            if (s) {
                memcpy(&size, s, 8);
            }
            r->files++;
            if (kind == T_PIECES) {
                n->size = size;
                back_pieces(r, n);
            } else if (size) {
                const void *b = size <= PIECE / 2 ? get(r, (size_t)size) : NULL;
                r->fail |= !b || node_write(n, b, (size_t)size, 0) != (ssize_t)size;
            }
        }
        n->birth = times[0];
        n->atime = times[1];
        n->mtime = times[2];
        if (r->fail) {
            return;
        }
    }
}

static uint8_t *read_whole(const char *path, size_t *len)
{
    struct stat st;
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    uint8_t *b = fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 0 ? malloc((size_t)st.st_size) : NULL;
    size_t at = 0;
    while (b && at < (size_t)st.st_size) {
        const ssize_t r = pread(fd, b + at, (size_t)st.st_size - at < SLAB ? (size_t)st.st_size - at : SLAB, (off_t)at);
        if (r <= 0 && !(r < 0 && errno == EINTR)) {
            free(b);
            b = NULL;
        }
        at += r > 0 ? (size_t)r : 0;
    }
    if (fd >= 0) {
        close(fd);
    }
    *len = at;
    return b;
}

/* What the last keeping left at path, files again */
static void take_back(void)
{
    char path[620];
    table_path(path, sizeof(path), "");
    size_t len = 0;
    uint8_t *t = read_whole(path, &len);
    TableHead h = {0};
    if (t && len >= sizeof(h)) {
        memcpy(&h, t, sizeof(h));
    }
    struct stat st;
    pthread_mutex_lock(&g_disk.mu);
    /* (no table: what a process that died left in the file goes too) */
    const bool ours = (t || (stat(g_disk.path, &st) == 0 && st.st_size > 0)) && disk_open() && g_disk.ours;
    bool ok = ours && h.magic == TABLE_MAGIC && h.len == len - sizeof(h) &&
              XXH3_64bits(t + sizeof(h), (size_t)h.len) == h.hash && fstat(g_disk.fd, &st) == 0 &&
              (uint64_t)st.st_size >= (uint64_t)h.places * PIECE && disk_places(h.places);
    pthread_mutex_unlock(&g_disk.mu);
    if (ok) {
        Back r = {t + sizeof(h), (size_t)h.len};
        pthread_mutex_lock(&g_tree);
        back_folder(&r, &g_root, 0);
        pthread_mutex_unlock(&g_tree);
        ok = !r.fail;
        nc_log("xbased-native-io", "cache drives: %u files from the last time, %u MiB of them on the disk", r.files,
               (unsigned)((uint64_t)h.places * PIECE >> 20));
    }
    if (ours && !ok) {
        if (t) {
            nc_log("xbased-native-io", "cache drives: %s isn't whole: nothing from the last time", path);
            nc_mem_empty(NC_MEM_ROOT);
            unlink(path);
        }
        places_kept(NULL);
    }
    pthread_mutex_lock(&g_disk.mu);
    if (ours && fstat(g_disk.fd, &st) == 0 && (uint64_t)st.st_size > (uint64_t)g_disk.n * PIECE &&
        ftruncate(g_disk.fd, (off_t)g_disk.n * PIECE) != 0) {
        nc_log("xbased-native-io", "cache drives: %s can't be cut: %s", g_disk.path, strerror(errno));
    }
    pthread_mutex_unlock(&g_disk.mu);
    free(t);
}

void nc_mem_begin(const char *path)
{
    keep_stop();
    pthread_mutex_lock(&g_disk.mu);
    const bool other = strcmp(g_disk.path, path) != 0;
    pthread_mutex_unlock(&g_disk.mu);
    if (g_keep.here && !other) {
        return;                 /* they go on from the last session */
    }
    nc_mem_drop();
    freeing(0);
    if (other) {
        /* (a keeping stopped while the drive held its write has the
         * descriptor: that one stays open) */
        pthread_mutex_lock(&g_keep.mu);
        const bool busy = g_keep.threads != 0;
        pthread_mutex_unlock(&g_keep.mu);
        pthread_mutex_lock(&g_disk.mu);
        if (g_disk.fd >= 0 && !busy) {
            close(g_disk.fd);
        }
        g_disk.fd = -1;
        __atomic_add_fetch(&g_disk.gen, 1, __ATOMIC_RELAXED);
        g_disk.ours = g_disk.others = g_disk.failed = false;
        g_disk.n = g_disk.from = g_disk.taken = 0;
        snprintf(g_disk.path, sizeof(g_disk.path), "%s", path);
        pthread_mutex_unlock(&g_disk.mu);
    }
    take_back();
    g_keep.here = true;
    g_keep.kept = __atomic_load_n(&g_changes, __ATOMIC_RELAXED);
}

void nc_mem_forget(void)
{
    char path[620];
    keep_stop();
    nc_mem_drop();
    table_path(path, sizeof(path), "");
    unlink(path);
    places_kept(NULL);
    g_keep.here = true;         /* (nothing: that's what there is now) */
    g_keep.kept = __atomic_load_n(&g_changes, __ATOMIC_RELAXED);
}

void nc_mem_drop(void)
{
    keep_stop();
    pthread_mutex_lock(&g_slabs.mu);
    const uint64_t mem = g_slabs.pieces;
    g_slabs.low = false;
    pthread_mutex_unlock(&g_slabs.mu);
    if (mem) {
        nc_log("xbased-native-io", "cache drives: %llu MiB of memory let go of", (unsigned long long)(mem * PIECE >> 20));
    }
    g_keep.here = false;
    nc_mem_empty(NC_MEM_ROOT);
}
