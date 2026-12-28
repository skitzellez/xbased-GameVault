/*
 * Host test of the disc's reads kept in memory (native/core/disc_cache.c):
 * every byte is the disc's, whatever threads read, in a row or anywhere,
 * with memory for all of it or for next to nothing, from a slow disc or one
 * that fails; the disc is asked for whole sectors of one file, never for
 * what is here or on its way; what comes next is there before it's asked
 * for, and reads here and there bring little more than themselves.
 */
#include "native/core/disc_cache.h"
#include "native/core/hostmem.h"
#include "native/core/xdvdfs.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* what disc_cache.c links to */
void nc_log(const char *tag, const char *fmt, ...)
{
    (void)tag;
    (void)fmt;
}
void nc_disc_run_thread(void)
{
}
uint64_t nc_host_memory(uint64_t *total)
{
    (void)total;
    return 1ull << 30;
}

static int g_fail;
#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            __atomic_add_fetch(&g_fail, 1, __ATOMIC_RELAXED);       \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); \
        }                                                           \
    } while (0)

#define KB(n) ((uint64_t)(n) << 10)
#define MB(n) ((uint64_t)(n) << 20)

/* ---- the disc ---- */

typedef struct Span {
    uint64_t start, end;
} Span;

static struct {
    pthread_mutex_t mu;
    Span file[8];
    unsigned nfiles;
    Span bad;               /* it can't be read there */
    Span busy[32];          /* being read (end 0: free) */
    unsigned delay_us;
    uint64_t reads, bytes, wrong;
} g_disc = {PTHREAD_MUTEX_INITIALIZER};

static void nap_us(unsigned us)
{
    const struct timespec ts = {us / 1000000, (long)(us % 1000000) * 1000};
    nanosleep(&ts, NULL);
}

static void disc_bytes(uint8_t *to, size_t len, uint64_t off)
{
    while (len) {
        const uint64_t i = off / 8, w = (i + 1) * 0x9E3779B97F4A7C15ull ^ i >> 9;
        const size_t in = (size_t)(off % 8), n = len < 8 - in ? len : 8 - in;
        memcpy(to, (const uint8_t *)&w + in, n);
        to += n;
        off += n;
        len -= n;
    }
}

static bool disc_extent(void *ctx, uint64_t off, uint64_t *start, uint64_t *end)
{
    (void)ctx;
    for (unsigned i = 0; i < g_disc.nfiles; i++) {
        if (off >= g_disc.file[i].start && off < g_disc.file[i].end) {
            *start = g_disc.file[i].start;
            *end = g_disc.file[i].end;
            return true;
        }
    }
    return false;
}

static bool disc_read(void *ctx, void *buf, size_t len, uint64_t off)
{
    Span *mine = NULL;
    uint64_t start, end;
    pthread_mutex_lock(&g_disc.mu);
    g_disc.wrong += !len || len % NC_XDVDFS_SECTOR || off % NC_XDVDFS_SECTOR || !disc_extent(ctx, off, &start, &end) ||
                    off + len > end;
    for (unsigned i = 0; i < sizeof(g_disc.busy) / sizeof(g_disc.busy[0]); i++) {
        Span *const b = &g_disc.busy[i];
        g_disc.wrong += b->end && off < b->end && b->start < off + len;     /* (on its way already) */
        mine = !b->end ? b : mine;
    }
    *mine = (Span){off, off + len};
    g_disc.reads++;
    g_disc.bytes += len;
    const bool ok = off >= g_disc.bad.end || off + len <= g_disc.bad.start;
    const unsigned delay = g_disc.delay_us;
    pthread_mutex_unlock(&g_disc.mu);
    if (delay) {
        nap_us(delay);
    }
    if (ok) {
        disc_bytes(buf, len, off);
    } else {
        memset(buf, 0xEE, len);     /* (never to be seen) */
    }
    pthread_mutex_lock(&g_disc.mu);
    mine->end = 0;
    pthread_mutex_unlock(&g_disc.mu);
    return ok;
}

static void disc_is(uint64_t size, unsigned delay_us)
{
    pthread_mutex_lock(&g_disc.mu);
    g_disc.file[0] = (Span){0, size};
    g_disc.nfiles = 1;
    g_disc.bad = (Span){0, 0};
    g_disc.delay_us = delay_us;
    g_disc.reads = g_disc.bytes = 0;
    pthread_mutex_unlock(&g_disc.mu);
}

static void open_with(uint64_t most)
{
    nc_disc_cache_open(&(NcDiscSource){disc_read, disc_extent, NULL}, most);
}

/* A read of it, checked; false: not there */
static bool good_read(uint64_t off, size_t len)
{
    uint8_t *const got = malloc(len + 2), *const want = malloc(len);
    got[0] = got[len + 1] = 0x5A;
    const bool ok = nc_disc_cache_read(got + 1, len, off);
    if (ok) {
        disc_bytes(want, len, off);
        CHECK(!memcmp(got + 1, want, len));
    }
    CHECK(got[0] == 0x5A && got[len + 1] == 0x5A);
    free(got);
    free(want);
    return ok;
}

static bool here_soon(uint64_t off, size_t len)
{
    for (int i = 0; i < 2000 && !nc_disc_cache_holds(off, len); i++) {
        nap_us(1000);
    }
    return nc_disc_cache_holds(off, len);
}

/* ---- */

static void test_row(void)
{
    disc_is(MB(64), 0);
    open_with(MB(32));
    CHECK(!nc_disc_cache_holds(0, 1));
    uint64_t at = 0;
    unsigned seed = 7;
    while (at < MB(12)) {
        seed = seed * 1103515245u + 12345;
        const size_t len = seed >> 16 & 1 ? 2048u * (1 + (seed >> 20) % 64) : 1 + (seed >> 8) % 70000;
        CHECK(good_read(at, len));
        CHECK(nc_disc_cache_holds(at, len));
        at += len;
    }
    /* what comes next is on its way, up to a quarter of the memory ahead */
    CHECK(here_soon(at, MB(8)));
    nap_us(20000);
    CHECK(g_disc.bytes < at + MB(8) + MB(2));
    /* again, from memory (the last of it: older reads may have made room) */
    const uint64_t reads = g_disc.reads;
    CHECK(good_read(at - MB(4), MB(4)));
    CHECK(g_disc.reads == reads);
    nc_disc_cache_close();
    CHECK(!nc_disc_cache_holds(at - MB(4), 1) && !nc_disc_cache_read(&at, 8, 0));

    /* to the disc's end and no further */
    disc_is(MB(3) + KB(6), 0);
    open_with(0);
    CHECK(good_read(MB(2), MB(1)) && here_soon(MB(3), KB(6)));
    CHECK(good_read(MB(3) + KB(6) - 1, 1) && !good_read(MB(3) + KB(6) - 1, 2) && !good_read(MB(3) + KB(6), 1));
    CHECK(!good_read(MB(1), 0) && !good_read(UINT64_MAX - 5, 4));
    nc_disc_cache_close();
}

/* Reads here and there: about a block each, and nothing after them */
static void test_lone(void)
{
    disc_is(MB(512), 0);
    open_with(MB(64));
    const unsigned n = 200;
    for (unsigned i = 0; i < n; i++) {
        CHECK(good_read((uint64_t)(i * 7919u % 251) * MB(2) + i * 37, 100 + i));
    }
    nap_us(20000);
    CHECK(g_disc.bytes <= n * KB(98));
    nc_disc_cache_close();
}

/* Files read a piece each in turn: each gets ahead of its reader */
static void test_streams(void)
{
    disc_is(MB(256), 200);
    open_with(MB(128));
    for (unsigned i = 0; i < 40; i++) {
        for (unsigned s = 0; s < 6; s++) {
            CHECK(good_read(s * MB(40) + i * KB(16), KB(16)));
        }
    }
    for (unsigned s = 0; s < 6; s++) {
        CHECK(here_soon(s * MB(40) + 40 * KB(16), KB(1024)));
    }
    nc_disc_cache_close();
}

/* A folder's files: what's between them isn't kept, nor read past one's end */
static void test_files(void)
{
    disc_is(0, 0);
    g_disc.file[0] = (Span){KB(64), KB(64) + KB(10)};
    g_disc.file[1] = (Span){KB(64) + KB(10), MB(1)};    /* (they meet inside a block) */
    g_disc.file[2] = (Span){MB(2) + KB(2), MB(5)};
    g_disc.nfiles = 3;
    open_with(MB(16));
    CHECK(!good_read(0, 100) && !good_read(MB(1), 1));
    CHECK(good_read(KB(64), KB(10)) && !good_read(KB(64), KB(10) + 1));
    CHECK(good_read(KB(74), KB(90)) && good_read(KB(64) + 5, KB(9)));
    CHECK(good_read(MB(2) + KB(2), MB(2)) && good_read(MB(4) + KB(2) + 1, 300));
    CHECK(here_soon(MB(4), MB(1)));
    CHECK(!nc_disc_cache_holds(MB(5) - 1, 2));
    nc_disc_cache_close();
}

/* What can't be read isn't here, and is once it can */
static void test_fails(void)
{
    disc_is(MB(16), 0);
    g_disc.bad = (Span){MB(4), MB(4) + KB(2)};
    open_with(MB(16));
    CHECK(good_read(MB(3), MB(1) - KB(64)));
    CHECK(!good_read(MB(4) + 1, 5) && !good_read(MB(4) - KB(4), KB(16)));
    CHECK(!nc_disc_cache_holds(MB(4), 1));
    CHECK(good_read(MB(4) + KB(2), MB(2)));
    pthread_mutex_lock(&g_disc.mu);
    g_disc.bad = (Span){0, 0};
    pthread_mutex_unlock(&g_disc.mu);
    CHECK(good_read(MB(4) - KB(4), KB(16)) && good_read(MB(3), MB(4)));
    nc_disc_cache_close();
}

/* ---- threads at once ---- */

typedef struct Job {
    unsigned seed;
    uint64_t size;
    unsigned reads, not_here;
} Job;

static unsigned rnd(Job *j)
{
    j->seed ^= j->seed << 13;
    j->seed ^= j->seed >> 17;
    j->seed ^= j->seed << 5;
    return j->seed;
}

static void *job_thread(void *arg)
{
    Job *const j = arg;
    for (unsigned i = 0; i < j->reads;) {
        uint64_t at = rnd(j) % (uint32_t)j->size;
        const unsigned row = rnd(j) % 12;
        const size_t most = rnd(j) % 8 ? KB(40) : KB(1500);
        for (unsigned k = 0; k <= row && at < j->size && i < j->reads; k++, i++) {
            size_t len = 1 + rnd(j) % most;
            len = len < j->size - at ? len : (size_t)(j->size - at);
            j->not_here += !good_read(at, len);
            at += len;
        }
    }
    return NULL;
}

static unsigned jobs(uint64_t size, uint64_t most, unsigned delay_us, unsigned reads)
{
    Job j[5];
    pthread_t t[5];
    unsigned not_here = 0;
    disc_is(size, delay_us);
    open_with(most);
    for (unsigned i = 0; i < 5; i++) {
        j[i] = (Job){0x1234567u * (i + 1), size, reads, 0};
        pthread_create(&t[i], NULL, job_thread, &j[i]);
    }
    for (unsigned i = 0; i < 5; i++) {
        pthread_join(t[i], NULL);
        not_here += j[i].not_here;
    }
    nc_disc_cache_close();
    return not_here;
}

int main(void)
{
    test_row();
    test_lone();
    test_streams();
    test_files();
    test_fails();
    CHECK(jobs(MB(24), MB(64), 0, 400) == 0);       /* room for all of it */
    CHECK(jobs(MB(24), MB(8), 100, 300) == 0);      /* for a third */
    jobs(MB(24), KB(256), 0, 200);                  /* four blocks: some reads find no room */
    jobs(MB(3), KB(64), 0, 100);
    /* the end of a run with the thread ahead at its work */
    for (unsigned i = 0; i < 40; i++) {
        disc_is(MB(64), i % 4 * 300);
        open_with(MB(32));
        CHECK(good_read(MB(i), KB(64)));
        nap_us(i * 97 % 1500);
        nc_disc_cache_close();
    }
    CHECK(g_disc.wrong == 0);
    if (g_fail) {
        fprintf(stderr, "%d failures\n", g_fail);
        return 1;
    }
    printf("disc cache: ok\n");
    return 0;
}
