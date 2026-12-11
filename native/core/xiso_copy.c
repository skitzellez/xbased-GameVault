/*
 * xbased native core — a disc copied to an XISO (xiso_copy.h).
 *
 * Every directory table is read first, each entry (a folder's table or a
 * file's bytes) an extent; sorted by where it is on the disc, the extents
 * get new sectors one after another from sector 33 (0-31 empty, 32 the
 * volume descriptor, as an XISO has them), the tables' entries and the
 * descriptor's root patched to them. Then the image is written in that
 * order, the disc read from its start to its end once.
 */
#include "native/core/xiso_copy.h"
#include "native/core/nc.h"
#include "native/core/xdvdfs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define XXH_INLINE_ALL
#include "xxhash.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define SECTOR NC_XDVDFS_SECTOR
#define CHUNK  (1u << 20)
#define MAX_EXTENTS (1u << 20)

typedef struct Extent {
    uint32_t old, size, sec;    /* where it is, its bytes, where it goes */
    int tab;                    /* a folder's: its table (else -1) */
    int parent;                 /* the table its entry is in (-1: the root's, in the descriptor) */
    uint32_t entry;             /* its entry's place in that table */
    uint64_t hash;              /* a file's bytes as read */
} Extent;

typedef struct Table {
    uint8_t *buf;
    uint32_t size;              /* its sectors' bytes */
} Table;

typedef struct Walk {
    Extent *ex;
    uint32_t n, cap;
    Table *tabs;
    uint32_t ntab, captab;
    uint32_t cur;               /* the table being read */
    bool bad;
} Walk;

static uint32_t sectors_of(uint32_t size)
{
    return (uint32_t)(((uint64_t)size + SECTOR - 1) / SECTOR);
}

static bool add_extent(Walk *w, uint32_t old, uint32_t size, bool dir, int parent, uint32_t entry)
{
    if (w->n == w->cap) {
        const uint32_t cap = w->cap ? w->cap * 2 : 1024;
        Extent *e = cap <= MAX_EXTENTS ? realloc(w->ex, sizeof(*e) * cap) : NULL;
        if (!e) {
            return false;
        }
        w->ex = e;
        w->cap = cap;
    }
    w->ex[w->n++] = (Extent){old, size, 0, dir ? -2 : -1, parent, entry, 0};
    return true;
}

static bool on_entry(void *ctx, const uint8_t *e)
{
    Walk *w = ctx;
    const Table *t = &w->tabs[w->cur];
    const uint32_t sector = nc_rd32(e + 4), size = nc_rd32(e + 8);
    const bool dir = (e[12] & 0x10) != 0;
    if (dir && size > NC_DISC_DIR_MAX) {
        w->bad = true;
        return true;
    }
    if (!add_extent(w, sector, size, dir, (int)w->cur, (uint32_t)(e - t->buf))) {
        w->bad = true;
        return true;
    }
    return false;
}

/* Every folder's table read, every entry an extent */
static bool walk(const NcDisc *d, Walk *w, char *err, size_t en)
{
    if (!add_extent(w, d->root_sector, d->root_size, true, -1, 0)) {
        return false;
    }
    for (uint32_t i = 0; i < w->n; i++) {
        if (w->ex[i].tab != -2) {
            continue;
        }
        Extent *x = &w->ex[i];
        x->tab = -1;
        if (!x->size) {
            continue;   /* an empty folder: no table */
        }
        /* a folder met before (a loop in a damaged disc): read once */
        for (uint32_t k = 0; k < i; k++) {
            if (w->ex[k].tab >= 0 && w->ex[k].old == x->old) {
                snprintf(err, en, "a folder's table is listed twice on the disc");
                return false;
            }
        }
        if (w->ntab == w->captab) {
            const uint32_t cap = w->captab ? w->captab * 2 : 64;
            Table *t = realloc(w->tabs, sizeof(*t) * cap);
            if (!t) {
                return false;
            }
            w->tabs = t;
            w->captab = cap;
        }
        Table *t = &w->tabs[w->ntab];
        t->size = sectors_of(x->size) * SECTOR;
        t->buf = malloc(t->size);
        if (!t->buf || !nc_disc_image_read(d, d->part_off + (uint64_t)x->old * SECTOR, t->buf, t->size)) {
            free(t->buf);
            snprintf(err, en, "a folder of the disc can't be read");
            return false;
        }
        x->tab = (int)w->ntab++;
        w->cur = (uint32_t)x->tab;
        nc_disc_dir_each(t->buf, x->size, on_entry, w);
        x = NULL;   /* (w->ex may have moved) */
        if (w->bad) {
            snprintf(err, en, "the disc's folders can't be read");
            return false;
        }
    }
    return true;
}

static int by_old(const void *a, const void *b)
{
    const Extent *x = a, *y = b;
    if (x->old != y->old) {
        return x->old < y->old ? -1 : 1;
    }
    return x->parent < y->parent ? -1 : x->parent > y->parent;
}

static bool write_all(FILE *f, const void *buf, size_t n)
{
    return fwrite(buf, 1, n, f) == n;
}

bool nc_xiso_copy(const char *src, const char *out, NcXisoCopy *c)
{
    c->err[0] = 0;
    c->why = NC_XISO_OK;
    c->phase = 1;
    c->done = c->total = 0;
    char part[1100];
    snprintf(part, sizeof(part), "%s.part", out);
    int fd = open(src, O_RDONLY | O_BINARY);
    NcDisc d;
    memset(&d, 0, sizeof(d));
    d.fd = -1;
    if (fd < 0 || !nc_disc_open(&d, fd)) {
        if (fd >= 0) {
            close(fd);
        }
        c->why = NC_XISO_READ;
        snprintf(c->err, sizeof(c->err), "the disc can't be read");
        return false;
    }
    Walk w;
    memset(&w, 0, sizeof(w));
    FILE *f = NULL;
    uint8_t *buf = malloc(CHUNK), *back = malloc(CHUNK);
    bool ok = buf && back && walk(&d, &w, c->err, sizeof(c->err));
    if (!ok) {
        c->why = NC_XISO_READ;
    }
    uint8_t vd[SECTOR];
    if (ok && !nc_disc_image_read(&d, d.part_off + 32ull * SECTOR, vd, SECTOR)) {
        c->why = NC_XISO_READ;
        snprintf(c->err, sizeof(c->err), "the disc's volume can't be read");
        ok = false;
    }
    uint64_t total = 0;
    if (ok) {
        /* the new layout: the disc's order, one after another */
        qsort(w.ex, w.n, sizeof(*w.ex), by_old);
        uint32_t cur = 33;
        for (uint32_t i = 0; i < w.n && ok; i++) {
            Extent *x = &w.ex[i];
            const uint32_t s = sectors_of(x->size);
            x->sec = s ? cur : 0;
            if ((uint64_t)cur + s > 0xFFFFFFFFull) {
                c->why = NC_XISO_WRITE;
                snprintf(c->err, sizeof(c->err), "the disc's files don't fit an image");
                ok = false;
            }
            cur += s;
            total += x->size;
            if (x->parent < 0) {
                nc_wr32(vd + 20, x->sec);
            } else {
                nc_wr32(w.tabs[x->parent].buf + x->entry + 4, x->sec);
            }
        }
        c->total = total;
    }
    if (ok && !(f = fopen(part, "wb"))) {
        c->why = NC_XISO_WRITE;
        snprintf(c->err, sizeof(c->err), "%s can't be written: %s", part, strerror(errno));
        ok = false;
    }
    if (ok) {
        memset(buf, 0, 32 * SECTOR);
        ok = write_all(f, buf, 32 * SECTOR) && write_all(f, vd, SECTOR);
    }
    /* the copy: the disc read in its order */
    for (uint32_t i = 0; i < w.n && ok && !c->cancel; i++) {
        Extent *x = &w.ex[i];
        const uint32_t s = sectors_of(x->size);
        if (!s) {
            continue;
        }
        if (x->tab >= 0) {
            ok = write_all(f, w.tabs[x->tab].buf, w.tabs[x->tab].size);
            c->done += x->size;
            continue;
        }
        XXH64_state_t h;
        XXH64_reset(&h, 0);
        for (uint64_t at = 0; at < x->size && ok && !c->cancel;) {
            const uint32_t n = x->size - at < CHUNK ? (uint32_t)(x->size - at) : CHUNK;
            if (!nc_disc_image_read(&d, d.part_off + (uint64_t)x->old * SECTOR + at, buf, n)) {
                c->why = NC_XISO_READ;
                snprintf(c->err, sizeof(c->err), "the disc can't be read at sector %llu",
                         (unsigned long long)(x->old + at / SECTOR));
                ok = false;
                break;
            }
            XXH64_update(&h, buf, n);
            const uint32_t padded = (uint32_t)(sectors_of(n) * SECTOR);
            memset(buf + n, 0, padded - n);
            ok = write_all(f, buf, padded);
            at += n;
            c->done += n;
        }
        x->hash = XXH64_digest(&h);
    }
    if (f) {
        if (ok && !c->cancel && (fflush(f) != 0 || ferror(f))) {
            c->why = NC_XISO_WRITE;
            snprintf(c->err, sizeof(c->err), "the copy can't be written: %s", strerror(errno));
            ok = false;
        }
        if (fclose(f) != 0 && ok && !c->cancel) {
            c->why = NC_XISO_WRITE;
            snprintf(c->err, sizeof(c->err), "the copy can't be written: %s", strerror(errno));
            ok = false;
        }
    }
    if (ok && !c->cancel && !c->err[0]) {
        /* the check: the copy read back as a disc, each file's bytes as the disc's */
        c->phase = 2;
        c->done = 0;
        int cfd = open(part, O_RDONLY | O_BINARY);
        NcDisc cd;
        memset(&cd, 0, sizeof(cd));
        cd.fd = -1;
        if (cfd < 0 || !nc_disc_open(&cd, cfd) || cd.part_off != 0) {
            if (cfd >= 0) {
                close(cfd);
            }
            c->why = NC_XISO_CHECK;
            snprintf(c->err, sizeof(c->err), "the copy isn't a disc image");
            ok = false;
        }
        for (uint32_t i = 0; i < w.n && ok && !c->cancel; i++) {
            const Extent *x = &w.ex[i];
            if (!x->size) {
                continue;
            }
            if (x->tab >= 0) {
                const Table *t = &w.tabs[x->tab];
                for (uint32_t at = 0; at < t->size && ok; at += CHUNK) {
                    const uint32_t n = t->size - at < CHUNK ? t->size - at : CHUNK;
                    ok = nc_disc_image_read(&cd, (uint64_t)x->sec * SECTOR + at, back, n) && !memcmp(back, t->buf + at, n);
                }
                c->done += x->size;
            } else {
                XXH64_state_t h;
                XXH64_reset(&h, 0);
                for (uint64_t at = 0; at < x->size && ok && !c->cancel;) {
                    const uint32_t n = x->size - at < CHUNK ? (uint32_t)(x->size - at) : CHUNK;
                    ok = nc_disc_image_read(&cd, (uint64_t)x->sec * SECTOR + at, back, n);
                    XXH64_update(&h, back, n);
                    at += n;
                    c->done += n;
                }
                ok = ok && XXH64_digest(&h) == x->hash;
            }
            if (!ok) {
                c->why = NC_XISO_CHECK;
                snprintf(c->err, sizeof(c->err), "the copy doesn't match the disc");
            }
        }
        if (cd.fd >= 0) {
            nc_disc_close(&cd);
        }
    }
    nc_disc_close(&d);
    for (uint32_t i = 0; i < w.ntab; i++) {
        free(w.tabs[i].buf);
    }
    free(w.tabs);
    free(w.ex);
    free(buf);
    free(back);
    if (ok && !c->cancel && rename(part, out) != 0) {
        c->why = NC_XISO_WRITE;
        snprintf(c->err, sizeof(c->err), "the copy can't be named %s: %s", out, strerror(errno));
        ok = false;
    }
    if (!ok && !c->cancel && !c->err[0]) {
        c->why = c->phase == 2 ? NC_XISO_CHECK : NC_XISO_WRITE;
        snprintf(c->err, sizeof(c->err), c->phase == 2 ? "the copy can't be read back" : "the copy can't be written");
    }
    if (!ok || c->cancel) {
        remove(part);
        if (c->cancel) {
            c->err[0] = 0;
        }
        nc_log("xbased-native", "disc copy to %s: %s", out, c->cancel ? "cancelled" : c->err);
        return false;
    }
    nc_log("xbased-native", "disc copied to %s and checked (%llu MiB of files)", out,
           (unsigned long long)(total >> 20));
    return true;
}
