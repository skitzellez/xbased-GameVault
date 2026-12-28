/*
 * xbased native core — what's read of the game's disc, kept in memory
 * (disc_cache.h).
 *
 * The image in blocks of 64 KB, with a bit for each sector that's here and
 * one for each being read (a folder's files are read to their own ends: a
 * block may have some of its sectors alone). A title's read takes what's
 * here; from the first sector that isn't, the disc is read to the end of the
 * read, or of its block. Reads in a row make a stream, read ahead by twice
 * what the title has read of it so far: one that reads here and there has
 * nothing read for it that it won't use.
 */
#include "native/core/disc_cache.h"
#include "native/core/hostmem.h"
#include "native/core/nc.h"
#include "native/core/xdvdfs.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#define SECTOR NC_XDVDFS_SECTOR
#define BLOCK (64u << 10)
#define SECTORS (BLOCK / SECTOR)        /* a block's: the bits of a word */
#define SLAB (4u << 20)                 /* the blocks' memory comes in these */
#define SLAB_BLOCKS (SLAB / BLOCK)
#define LEAST (16u << 20)               /* kept, with little memory free */
#define MOST (512u << 20)               /* and with plenty */
#define IMAGE_END (9ull << 30)          /* no disc's image is longer */
#define RUN (1u << 20)                  /* read at once, at most */
#define STREAMS 8
#define STREAM_FROM (16u << 10)         /* read in a row before anything is read ahead */
#define AHEAD (16u << 20)               /* ahead of a stream, at most */
#define NEXT_TO (128u << 10)            /* a read this near to where a stream is goes on with it */
#define LONG_NS 8000000u                /* a read ahead taking longer is cut shorter: the title may be waiting */
#define SHORT_NS 3000000u
#define NONE UINT32_MAX

typedef struct Slot {
    uint32_t block;                     /* the image's */
    uint32_t have, coming;              /* its sectors here, and those being read */
    uint32_t pins;                      /* copies being made from it */
    uint32_t older, newer;              /* by their last use */
} Slot;

typedef struct Stream {
    uint64_t last;                      /* where the title's last read of it ended */
    uint64_t at, until;                 /* read ahead up to at; to go on to until */
    uint64_t end;                       /* its file's, or the image's */
    uint64_t read;                      /* by the title */
    uint64_t used;                      /* the count of reads at its last: the longest idle makes room */
} Stream;

static struct {
    pthread_mutex_t mu;
    pthread_cond_t landed;              /* what was coming is here, or won't be */
    pthread_cond_t more;                /* for the thread ahead */
    bool open, stop, started;
    pthread_t thread;
    NcDiscSource src;
    uint32_t *map;                      /* an image's block: its slot + 1, 0 none */
    Slot *slot;
    uint32_t nslots, most;              /* taken, and at most */
    uint32_t oldest, newest;
    uint8_t *slab[MOST / SLAB];
    Stream st[STREAMS], *cur;           /* cur: the one being read ahead */
    uint64_t reads, far;                /* far: ahead of a stream, at most */
    unsigned asking;                    /* the title's reads that are at the disc */
    uint32_t unit;                      /* read ahead at once */
    uint8_t *spare;                     /* a read's buffer (RUN), when nobody has it */
    uint64_t asked, brought, ahead, wait_ns, wait_most;     /* for the log */
} g = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER};

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* ---- the blocks (g.mu held) ---- */

static Slot *slot_of(uint64_t block)
{
    const uint32_t i = g.map[block];
    return i ? &g.slot[i - 1] : NULL;
}

static uint8_t *slot_data(const Slot *s)
{
    const uint32_t i = (uint32_t)(s - g.slot);
    return g.slab[i / SLAB_BLOCKS] + (size_t)(i % SLAB_BLOCKS) * BLOCK;
}

static uint32_t bits(uint32_t first, uint32_t n)
{
    return (n < SECTORS ? (1u << n) - 1 : UINT32_MAX) << first;
}

static void slot_out(Slot *s)
{
    *(s->older != NONE ? &g.slot[s->older].newer : &g.oldest) = s->newer;
    *(s->newer != NONE ? &g.slot[s->newer].older : &g.newest) = s->older;
}

static void slot_newest(Slot *s)
{
    const uint32_t i = (uint32_t)(s - g.slot);
    s->older = g.newest;
    s->newer = NONE;
    *(g.newest != NONE ? &g.slot[g.newest].newer : &g.oldest) = i;
    g.newest = i;
}

/* A slot for a block with none: one never used, or the one longest unused;
 * NULL: every one is being read or copied from */
static Slot *slot_new(uint64_t block)
{
    Slot *s = NULL;
    if (g.nslots < g.most) {
        uint8_t **const slab = &g.slab[g.nslots / SLAB_BLOCKS];
        if (!*slab) {
            void *const m = mmap(NULL, SLAB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            *slab = m != MAP_FAILED ? m : NULL;
        }
        if (*slab) {
            s = &g.slot[g.nslots++];
        } else {
            g.most = g.nslots;          /* (with what there is, then) */
        }
    }
    if (!s) {
        uint32_t i = g.oldest;
        while (i != NONE && (g.slot[i].pins || g.slot[i].coming)) {
            i = g.slot[i].newer;
        }
        if (i == NONE) {
            return NULL;
        }
        s = &g.slot[i];
        slot_out(s);
        g.map[s->block] = 0;
    }
    *s = (Slot){.block = (uint32_t)block};
    slot_newest(s);
    g.map[block] = (uint32_t)(s - g.slot) + 1;
    return s;
}

/* The image's sectors from up to to (not included), or those before the
 * first that is here or coming, read into their blocks (tmp: RUN bytes; the
 * lock let go meanwhile). How many; 0: they can't be. */
static uint32_t bring(uint64_t from, uint64_t to, uint8_t *tmp, bool ahead)
{
    struct {
        Slot *s;
        uint32_t first, n;
    } part[RUN / BLOCK + 1];
    unsigned np = 0;
    uint64_t at = from;
    to = to - from > RUN / SECTOR ? from + RUN / SECTOR : to;
    for (uint32_t busy = 0; at < to && !busy;) {
        const uint32_t first = (uint32_t)(at % SECTORS);
        uint32_t n = to - at < SECTORS - first ? (uint32_t)(to - at) : SECTORS - first;
        Slot *s = slot_of(at / SECTORS);
        s = s ? s : slot_new(at / SECTORS);
        if (!s) {
            break;
        }
        busy = (s->have | s->coming) & bits(first, n);
        n = busy ? (uint32_t)__builtin_ctz(busy) - first : n;
        if (n) {
            s->coming |= bits(first, n);
            part[np].s = s;
            part[np].first = first;
            part[np++].n = n;
            at += n;
        }
    }
    if (at == from) {
        return 0;
    }
    pthread_mutex_unlock(&g.mu);
    const bool ok = g.src.read(g.src.ctx, tmp, (size_t)(at - from) * SECTOR, from * SECTOR);
    const uint8_t *p = tmp;
    for (unsigned i = 0; ok && i < np; i++) {   /* (nobody else's: they are coming) */
        memcpy(slot_data(part[i].s) + (size_t)part[i].first * SECTOR, p, (size_t)part[i].n * SECTOR);
        p += (size_t)part[i].n * SECTOR;
    }
    pthread_mutex_lock(&g.mu);
    for (unsigned i = 0; i < np; i++) {
        const uint32_t b = bits(part[i].first, part[i].n);
        part[i].s->coming &= ~b;
        part[i].s->have |= ok ? b : 0;
    }
    pthread_cond_broadcast(&g.landed);
    if (ok) {
        *(ahead ? &g.ahead : &g.brought) += (at - from) * SECTOR;
    }
    return ok ? (uint32_t)(at - from) : 0;
}

/* ---- reading ahead (g.mu held) ---- */

/* The title reads off up to to, of what ends at end */
static void follow(uint64_t off, uint64_t to, uint64_t end)
{
    Stream *s = NULL, *idle = &g.st[0];
    for (unsigned i = 0; i < STREAMS && !s; i++) {
        Stream *const t = &g.st[i];
        if (t->read && t->end == end && off + NEXT_TO >= t->last && off <= t->at + NEXT_TO) {
            s = t;
        }
        idle = t->used < idle->used ? t : idle;
    }
    if (!s) {
        s = idle;
        *s = (Stream){.last = off, .end = end};
    }
    s->used = ++g.reads;
    s->read += to - off;
    s->last = to > s->last ? to : s->last;
    const uint64_t next = (s->last + SECTOR - 1) / SECTOR * SECTOR, far = 2 * s->read < g.far ? 2 * s->read : g.far;
    s->at = s->at > next ? s->at : next;
    s->until = s->read < STREAM_FROM ? 0 : end - s->last < far ? end : s->last + far;
}

/* The stream to read ahead now, its at on a sector that's neither here nor
 * coming; NULL: none has any. The one being read goes on (a drive moves its
 * head to go to another), but for one that has nothing left ahead of it. */
static Stream *next_stream(void)
{
    Stream *least = NULL;
    for (unsigned i = 0; i < STREAMS; i++) {
        Stream *const s = &g.st[i];
        while (s->at < s->until) {
            const uint64_t sector = s->at / SECTOR;
            const Slot *const k = slot_of(sector / SECTORS);
            const uint32_t is = k ? (k->have | k->coming) >> sector % SECTORS : 0;
            if (!(is & 1)) {
                break;
            }
            s->at += (uint64_t)(is == UINT32_MAX ? SECTORS : (uint32_t)__builtin_ctz(~is)) * SECTOR;
        }
        if (s->at < s->until && (!least || s->at - s->last < least->at - least->last)) {
            least = s;
        }
    }
    if (least && g.cur && g.cur->at < g.cur->until && least->at - least->last >= BLOCK) {
        least = g.cur;
    }
    return g.cur = least;
}

static void *ahead_thread(void *arg)
{
    (void)arg;
    uint8_t *const tmp = malloc(RUN);
    nc_disc_run_thread();
    pthread_mutex_lock(&g.mu);
    while (!g.stop && tmp) {
        Stream *const s = g.asking ? NULL : next_stream();
        if (!s) {
            pthread_cond_wait(&g.more, &g.mu);
            continue;
        }
        const uint64_t at = s->at, to = s->until - at < g.unit ? s->until : at + g.unit, t0 = now_ns();
        const uint32_t n = bring(at / SECTOR, (to + SECTOR - 1) / SECTOR, tmp, true);
        const uint64_t took = now_ns() - t0;
        if (s->at == at) {              /* (the title may have gone on) */
            s->at = at + (uint64_t)n * SECTOR;
            s->until = n ? s->until : 0;    /* it can't be read: the title's own read tells, if it comes */
        }
        if (took > LONG_NS) {
            g.unit = g.unit > BLOCK ? g.unit / 2 : BLOCK;
        } else if (took < SHORT_NS && (uint64_t)n * SECTOR >= g.unit && g.unit < RUN) {
            g.unit *= 2;
        }
    }
    pthread_mutex_unlock(&g.mu);
    free(tmp);
    return NULL;
}

/* ---- the title's reads ---- */

bool nc_disc_cache_read(void *buf, size_t len, uint64_t off)
{
    uint64_t start, end;
    if (!__atomic_load_n(&g.open, __ATOMIC_ACQUIRE) || !len || !g.src.extent(g.src.ctx, off, &start, &end) ||
        off < start || off >= end || len > end - off || end > IMAGE_END) {
        return false;
    }
    const uint64_t stop = off + len;
    uint8_t *to = buf, *tmp = NULL;
    uint64_t at = off, waited = 0;
    bool asking = false, ok = true;
    pthread_mutex_lock(&g.mu);
    g.asked += len;
    follow(off, stop, end);
    while (at < stop) {
        const uint64_t sector = at / SECTOR;
        const uint32_t first = (uint32_t)(sector % SECTORS);
        Slot *const s = slot_of(sector / SECTORS);
        const uint32_t have = s ? s->have >> first : 0;
        if (have & 1) {
            const uint32_t n = have == UINT32_MAX ? SECTORS : (uint32_t)__builtin_ctz(~have);
            const uint64_t edge = (sector + n) * SECTOR;
            const size_t k = (size_t)((edge < stop ? edge : stop) - at);
            slot_out(s);
            slot_newest(s);
            s->pins++;
            pthread_mutex_unlock(&g.mu);
            memcpy(to, slot_data(s) + at % BLOCK, k);
            pthread_mutex_lock(&g.mu);
            s->pins--;
            to += k;
            at += k;
            continue;
        }
        const uint64_t t0 = now_ns();
        if (s && s->coming >> first & 1) {
            pthread_cond_wait(&g.landed, &g.mu);
        } else {
            if (!asking) {
                asking = true;
                g.asking++;             /* (the thread ahead rests meanwhile) */
                tmp = g.spare;
                g.spare = NULL;
                tmp = tmp ? tmp : malloc(RUN);
            }
            /* on to the end of its block (of the next one, close to it) */
            uint64_t far = ((at + BLOCK / 2) / BLOCK + 1) * BLOCK;
            far = far < stop ? stop : far > end ? end : far;
            ok = tmp && bring(sector, (far + SECTOR - 1) / SECTOR, tmp, false);
        }
        waited += now_ns() - t0;
        if (!ok) {
            break;
        }
    }
    if (asking) {
        g.asking--;
        uint8_t *const rest = g.spare;
        g.spare = tmp;
        tmp = rest;
    }
    g.wait_ns += waited;
    g.wait_most = waited > g.wait_most ? waited : g.wait_most;
    if (!g.asking) {
        pthread_cond_signal(&g.more);
    }
    pthread_mutex_unlock(&g.mu);
    free(tmp);
    return ok;
}

bool nc_disc_cache_holds(uint64_t off, size_t len)
{
    if (!__atomic_load_n(&g.open, __ATOMIC_ACQUIRE) || off >= IMAGE_END || len > IMAGE_END - off) {
        return false;
    }
    bool here = true;
    pthread_mutex_lock(&g.mu);
    for (uint64_t s = off / SECTOR; here && s * SECTOR < off + len;) {
        const Slot *const k = slot_of(s / SECTORS);
        const uint32_t have = k ? k->have >> s % SECTORS : 0;
        here = have & 1;
        s += have == UINT32_MAX ? SECTORS : (uint32_t)__builtin_ctz(~have);
    }
    pthread_mutex_unlock(&g.mu);
    return here;
}

/* ---- a run's ---- */

void nc_disc_cache_open(const NcDiscSource *src, uint64_t most)
{
    nc_disc_cache_close();
    if (!most) {
        most = nc_host_memory(NULL) / 8;
        most = most < LEAST ? LEAST : most;
    }
    most = most > MOST ? MOST : most;
    g.most = (uint32_t)(most / BLOCK);
    g.slot = malloc(g.most * sizeof(*g.slot));
    g.map = calloc((size_t)(IMAGE_END / BLOCK), sizeof(*g.map));
    if (!g.slot || !g.map) {
        free(g.slot);
        free(g.map);
        g.slot = NULL;
        g.map = NULL;
        return;
    }
    g.src = *src;
    g.nslots = 0;
    g.oldest = g.newest = NONE;
    memset(g.st, 0, sizeof(g.st));
    g.cur = NULL;
    g.reads = g.asked = g.brought = g.ahead = g.wait_ns = g.wait_most = 0;
    g.far = most / 4 < AHEAD ? most / 4 : AHEAD;
    g.unit = BLOCK;
    g.stop = false;
    g.started = pthread_create(&g.thread, NULL, ahead_thread, NULL) == 0;
    __atomic_store_n(&g.open, true, __ATOMIC_RELEASE);
    nc_log("xbased-native", "disc: what's read stays in memory (%u MiB at most), what comes next is read ahead",
           (unsigned)(most >> 20));
}

static void *slabs_free(void *arg)
{
    uint8_t **const slab = arg;
    for (unsigned i = 0; i < MOST / SLAB; i++) {
        if (slab[i]) {
            munmap(slab[i], SLAB);
        }
    }
    free(slab);
    return NULL;
}

void nc_disc_cache_close(void)
{
    if (!g.open) {
        return;
    }
    pthread_mutex_lock(&g.mu);
    g.stop = true;
    pthread_cond_signal(&g.more);
    pthread_mutex_unlock(&g.mu);
    if (g.started) {
        pthread_join(g.thread, NULL);
    }
    __atomic_store_n(&g.open, false, __ATOMIC_RELEASE);
    nc_log("xbased-native", "disc: %llu MiB read by the game, %llu from the disc as it waited (%.1f s in all, %.0f ms at "
           "most), %llu read ahead",
           (unsigned long long)(g.asked >> 20), (unsigned long long)(g.brought >> 20), g.wait_ns / 1e9,
           g.wait_most / 1e6, (unsigned long long)(g.ahead >> 20));
    free(g.slot);
    free(g.map);
    free(g.spare);
    g.slot = NULL;
    g.map = NULL;
    g.spare = NULL;
    /* hundreds of megabytes given back: behind the way out of the game */
    uint8_t **const slab = malloc(sizeof(g.slab));
    pthread_t t;
    if (slab) {
        memcpy(slab, g.slab, sizeof(g.slab));
        memset(g.slab, 0, sizeof(g.slab));
        if (pthread_create(&t, NULL, slabs_free, slab) == 0) {
            pthread_detach(t);
        } else {
            slabs_free(slab);
        }
    }
}
