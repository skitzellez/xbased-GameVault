/*
 * xbased native core — CCI disc images (cci_image.h).
 *
 * A CCI: a 32-byte header ("CCIM", the image's bytes, where its index is,
 * 2048-byte sectors, version 1, the index's shift), each sector's block from
 * byte 32 on, then the index: a 32-bit entry a sector and one past the last,
 * its position >> shift, its top bit set for an LZ4 block. A raw block is the
 * sector; an LZ4 one is a byte of padding count, the LZ4 block, that many
 * zeros (the next block 4-byte aligned). A split image's parts are whole
 * CCIs, each the next sectors. The index is kept in memory (4 bytes a
 * sector: 14 MiB for a whole dual-layer disc); a read takes the blocks of
 * its sectors in one pread and decodes them, so reads go on beside each
 * other with no lock.
 */
#include "native/core/cci_image.h"
#include "native/core/fold_image.h"
#include "native/core/nc.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "native/net/share.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define SECTOR 2048u
#define MAX_CCIS 4
#define MAX_PARTS 16
#define RUN_SECTORS 256u    /* a read's blocks taken at once: 512 KiB at most */

typedef struct Part {
    int fd;                 /* its own (a split image's), or the attached one */
    bool own;
    uint64_t first;         /* the image's sector its first is */
    uint32_t sectors;
    uint32_t *index;        /* sectors + 1 */
    unsigned shift;
} Part;

typedef struct Cci {
    int fd;                 /* -1: free */
    uint64_t sectors;
    unsigned nparts;
    Part part[MAX_PARTS];
} Cci;

static Cci g_cci[MAX_CCIS] = {{-1}, {-1}, {-1}, {-1}};
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

static bool pread_all(int fd, void *buf, size_t len, uint64_t off)
{
    uint8_t *p = buf;
    while (len) {
        const ssize_t n = pread(fd, p, len, (off_t)off);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= (size_t)n;
        off += (uint64_t)n;
    }
    return true;
}

int nc_lz4_block_decode(const uint8_t *src, size_t n, uint8_t *dst, size_t cap)
{
    const uint8_t *ip = src, *const iend = src + n;
    uint8_t *op = dst, *const oend = dst + cap;
    for (;;) {
        if (ip >= iend) {
            return -1;
        }
        const unsigned token = *ip++;
        size_t lit = token >> 4;
        if (lit == 15) {
            unsigned b;
            do {
                if (ip >= iend) {
                    return -1;
                }
                b = *ip++;
                lit += b;
            } while (b == 255);
        }
        if (lit > (size_t)(iend - ip) || lit > (size_t)(oend - op)) {
            return -1;
        }
        memcpy(op, ip, lit);
        op += lit;
        ip += lit;
        if (ip == iend) {
            break;                  /* the last sequence: literals alone */
        }
        if (iend - ip < 2) {
            return -1;
        }
        const size_t back = (size_t)ip[0] | (size_t)ip[1] << 8;
        ip += 2;
        if (!back || back > (size_t)(op - dst)) {
            return -1;
        }
        size_t match = token & 15;
        if (match == 15) {
            unsigned b;
            do {
                if (ip >= iend) {
                    return -1;
                }
                b = *ip++;
                match += b;
            } while (b == 255);
        }
        match += 4;
        if (match > (size_t)(oend - op)) {
            return -1;
        }
        const uint8_t *m = op - back;
        if (back >= match) {
            memcpy(op, m, match);
        } else {
            for (size_t i = 0; i < match; i++) {
                op[i] = m[i];       /* overlapping: the bytes just written repeat */
            }
        }
        op += match;
    }
    return (int)(op - dst);
}

/* A part's header and index. False: not a CCI this reader knows. */
static bool part_open(Part *p, int fd, uint64_t first)
{
    uint8_t h[32];
    struct stat st;
    if (!pread_all(fd, h, sizeof(h), 0) || memcmp(h, "CCIM", 4) || fstat(fd, &st)) {
        return false;
    }
    const uint64_t bytes = rd64(h + 8), index_off = rd64(h + 16);
    const unsigned shift = h[29];
    if (rd32(h) != 0x4D494343u || rd32(h + 4) != 32 || rd32(h + 24) != SECTOR || h[28] != 1 || shift > 8 ||
        bytes % SECTOR || bytes / SECTOR >= UINT32_MAX / 4) {
        nc_log("xbased-native", "disc: a CCI image this reader doesn't know (version %u, %u-byte sectors)", h[28],
               rd32(h + 24));
        return false;
    }
    const uint32_t sectors = (uint32_t)(bytes / SECTOR);
    const uint64_t index_bytes = ((uint64_t)sectors + 1) * 4;
    if (index_off < 32 || index_off + index_bytes > (uint64_t)st.st_size) {
        nc_log("xbased-native", "disc: a CCI image cut short (its index past its end)");
        return false;
    }
    uint8_t *raw = malloc((size_t)index_bytes);
    uint32_t *index = malloc((size_t)index_bytes);
    bool ok = raw && index && pread_all(fd, raw, (size_t)index_bytes, index_off);
    for (uint32_t i = 0; ok && i <= sectors; i++) {
        index[i] = rd32(raw + (size_t)i * 4);
        const uint64_t at = (uint64_t)(index[i] & 0x7fffffffu) << shift;
        /* in order, the last at the index (blocks of at most a sector and
         * their padding) */
        ok = at >= 32 && at <= index_off &&
             (!i || (at >= ((uint64_t)(index[i - 1] & 0x7fffffffu) << shift) &&
                     at - ((uint64_t)(index[i - 1] & 0x7fffffffu) << shift) <= SECTOR + 4));
    }
    ok = ok && ((uint64_t)(index[sectors] & 0x7fffffffu) << shift) == index_off;
    free(raw);
    if (!ok) {
        free(index);
        nc_log("xbased-native", "disc: a CCI image's index is damaged");
        return false;
    }
    *p = (Part){fd, false, first, sectors, index, shift};
    return true;
}

static void part_close(Part *p)
{
    free(p->index);
    if (p->own && p->fd >= 0) {
        close(p->fd);
    }
    p->index = NULL;
    p->fd = -1;
}

/* A split image's name: name.<n>.cci, its stem (name) and n. False: no. */
static bool split_name(const char *path, char *stem, size_t cap, unsigned *n)
{
    const size_t len = strlen(path);
    if (len < 6 || strcasecmp(path + len - 4, ".cci")) {
        return false;
    }
    size_t d = len - 4;
    while (d && path[d - 1] >= '0' && path[d - 1] <= '9') {
        d--;
    }
    if (d == len - 4 || d < 2 || path[d - 1] != '.' || len - 4 - d > 3 || d >= cap) {
        return false;
    }
    *n = (unsigned)atoi(path + d);
    memcpy(stem, path, d - 1);
    stem[d - 1] = 0;
    return true;
}

bool nc_cci_part_name(const char *path, unsigned n, char *out, size_t cap)
{
    char stem[1024];
    unsigned k;
    if (!split_name(path, stem, sizeof(stem), &k) || k != 1 || n < 1 || n > MAX_PARTS) {
        return false;
    }
    /* (.cci written as the first's is) */
    const int l = snprintf(out, cap, "%s.%u%s", stem, n, path + strlen(path) - 4);
    return l > 0 && (size_t)l < cap;
}

bool nc_cci_later_part(const char *name)
{
    char stem[1024];
    unsigned n;
    return split_name(name, stem, sizeof(stem), &n) && n > 1;
}

static Cci *find(int fd)
{
    for (int i = 0; i < MAX_CCIS; i++) {
        if (g_cci[i].fd == fd && fd >= 0) {
            return &g_cci[i];
        }
    }
    return NULL;
}

static void cci_free(Cci *c)
{
    for (unsigned i = 0; i < c->nparts; i++) {
        part_close(&c->part[i]);
    }
    c->nparts = 0;
    c->fd = -1;
}

/* A split image: its parts from the first on, each its own descriptor (fd
 * is the one opened, whichever it is). False: they can't all be read, and
 * the image is fd's part alone. */
static bool split_parts(Cci *c, int fd, const char *stem, const char *ext)
{
    struct stat mine;
    bool met = false;
    if (fstat(fd, &mine)) {
        return false;
    }
    for (unsigned n = 1; n <= MAX_PARTS; n++) {
        char p[1100];
        snprintf(p, sizeof(p), "%s.%u%s", stem, n, ext);
        const int pfd = open(p, O_RDONLY | O_BINARY);
        if (pfd < 0) {
            break;
        }
        struct stat st;
        met |= !fstat(pfd, &st) && st.st_size == mine.st_size && st.st_mtime == mine.st_mtime;
        Part *pt = &c->part[c->nparts];
        if (!part_open(pt, pfd, c->sectors)) {
            close(pfd);
            break;
        }
        pt->own = true;
        c->sectors += pt->sectors;
        c->nparts++;
    }
    if (!met || c->nparts < 2) {
        for (unsigned i = 0; i < c->nparts; i++) {
            part_close(&c->part[i]);
        }
        c->nparts = 0;
        c->sectors = 0;
        return false;
    }
    return true;
}

bool nc_cci_attach(int fd)
{
    char magic[4];
    if (fd < 0 || pread(fd, magic, 4, 0) != 4 || memcmp(magic, "CCIM", 4)) {
        return false;
    }
    pthread_mutex_lock(&g_mu);
    Cci *c = find(fd);
    if (c) {
        pthread_mutex_unlock(&g_mu);
        return true;
    }
    for (int i = 0; i < MAX_CCIS && !c; i++) {
        c = g_cci[i].fd < 0 ? &g_cci[i] : NULL;
    }
    if (!c) {
        pthread_mutex_unlock(&g_mu);
        nc_log("xbased-native", "disc: too many CCI images open");
        return false;
    }
    memset(c, 0, sizeof(*c));
    char path[1024], stem[1024];
    unsigned n = 0;
    const bool split = nc_fold_fd_path(fd, path, sizeof(path)) && split_name(path, stem, sizeof(stem), &n) &&
                       split_parts(c, fd, stem, path + strlen(path) - 4);
    if (!split) {
        if (!part_open(&c->part[0], fd, 0)) {
            c->fd = -1;
            pthread_mutex_unlock(&g_mu);
            return false;
        }
        c->nparts = 1;
        c->sectors = c->part[0].sectors;
    }
    c->fd = fd;
    pthread_mutex_unlock(&g_mu);
    nc_log("xbased-native", "disc: CCI image, %llu MiB%s", (unsigned long long)(c->sectors * SECTOR >> 20),
           split ? " in parts" : "");
    if (split) {
        nc_log("xbased-native", "disc: %u parts (%s.1.cci on)", c->nparts, stem);
    }
    return true;
}

void nc_cci_detach(int fd)
{
    pthread_mutex_lock(&g_mu);
    Cci *c = find(fd);
    if (c) {
        cci_free(c);
    }
    pthread_mutex_unlock(&g_mu);
}

bool nc_cci_is(int fd)
{
    pthread_mutex_lock(&g_mu);
    const bool r = find(fd) != NULL;
    pthread_mutex_unlock(&g_mu);
    return r;
}

uint64_t nc_cci_size(int fd)
{
    pthread_mutex_lock(&g_mu);
    const Cci *c = find(fd);
    const uint64_t size = c ? c->sectors * SECTOR : 0;
    pthread_mutex_unlock(&g_mu);
    return size;
}

/* Sector s's block in p's run read at base into out (a sector) */
static bool block_decode(const Part *p, uint32_t s, const uint8_t *run, uint64_t base, uint8_t *out)
{
    const uint64_t at = (uint64_t)(p->index[s] & 0x7fffffffu) << p->shift;
    const uint64_t end = (uint64_t)(p->index[s + 1] & 0x7fffffffu) << p->shift;
    const uint8_t *b = run + (at - base);
    const size_t span = (size_t)(end - at);
    if (!(p->index[s] & 0x80000000u)) {
        if (span != SECTOR) {
            return false;
        }
        memcpy(out, b, SECTOR);
        return true;
    }
    return span > 1 && (size_t)b[0] < span - 1 && nc_lz4_block_decode(b + 1, span - 1 - b[0], out, SECTOR) == SECTOR;
}

bool nc_cci_read(int fd, void *buf, size_t len, uint64_t off)
{
    pthread_mutex_lock(&g_mu);
    const Cci *c = find(fd);
    pthread_mutex_unlock(&g_mu);
    if (!c) {
        return false;
    }
    uint8_t *out = buf, *run = NULL;
    size_t run_cap = 0;
    bool ok = true;
    while (len && ok) {
        const uint64_t sector = off / SECTOR;
        const size_t in = (size_t)(off % SECTOR);
        if (sector >= c->sectors) {
            memset(out, 0, len);    /* past its end: zeros, as an image's */
            break;
        }
        const Part *p = &c->part[0];
        for (unsigned i = 1; i < c->nparts && sector >= c->part[i].first; i++) {
            p = &c->part[i];
        }
        const uint32_t s = (uint32_t)(sector - p->first);
        uint64_t k = (in + len + SECTOR - 1) / SECTOR;
        k = k < p->sectors - s ? k : p->sectors - s;
        k = k < RUN_SECTORS ? k : RUN_SECTORS;
        const uint64_t lo = (uint64_t)(p->index[s] & 0x7fffffffu) << p->shift;
        const uint64_t hi = (uint64_t)(p->index[s + k] & 0x7fffffffu) << p->shift;
        if (hi - lo > run_cap) {
            uint8_t *r = realloc(run, (size_t)(hi - lo));
            if (!r) {
                ok = false;
                break;
            }
            run = r;
            run_cap = (size_t)(hi - lo);
        }
        if (!pread_all(p->fd, run, (size_t)(hi - lo), lo)) {
            nc_log("xbased-native", "disc: reading a CCI image's sector %llu failed", (unsigned long long)sector);
            ok = false;
            break;
        }
        for (uint32_t i = 0; i < k && len && ok; i++) {
            const size_t at = i ? 0 : in;
            const size_t n = len < SECTOR - at ? len : SECTOR - at;
            uint8_t one[SECTOR];
            uint8_t *dst = n == SECTOR ? out : one;     /* a whole sector straight into the caller's */
            ok = block_decode(p, s + i, run, lo, dst);
            if (!ok) {
                nc_log("xbased-native", "disc: a CCI image's sector %llu is damaged",
                       (unsigned long long)(sector + i));
                break;
            }
            if (dst == one) {
                memcpy(out, one + at, n);
            }
            out += n;
            off += n;
            len -= n;
        }
    }
    free(run);
    return ok;
}
