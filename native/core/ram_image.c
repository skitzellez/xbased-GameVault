/*
 * xbased native core — the game's image in memory (ram_image.h).
 */
#include "native/core/ram_image.h"
#include "native/core/nc.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#endif

#define CHUNK (8u << 20)
#define SPARE (2ull << 30)      /* free memory left after it: the emulator's own, the system's */

typedef struct Part {
    uint64_t off, len;
    uint8_t *p;
} Part;

static struct {
    bool want;
    int fd;
    uint8_t *data;              /* the parts, one after another */
    Part *parts;                /* sorted by off; published with data (any thread's reads after) */
    size_t n;
    int progress, result;
} g = {false, -1, NULL, NULL, 0, -1, NC_RAM_NONE};

void nc_ram_image_want(bool on)
{
    g.want = on;
}

bool nc_ram_image_wanted(void)
{
    return g.want;
}

int nc_ram_image_progress(void)
{
    return __atomic_load_n(&g.progress, __ATOMIC_RELAXED);
}

int nc_ram_image_result(void)
{
    return __atomic_load_n(&g.result, __ATOMIC_ACQUIRE);
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* the physical memory free now (0: unknown) */
static uint64_t free_memory(void)
{
#ifdef _WIN32
    MEMORYSTATUSEX ms = {.dwLength = sizeof(ms)};
    return GlobalMemoryStatusEx(&ms) ? (uint64_t)ms.ullAvailPhys : 0;
#elif defined(__APPLE__)
    /* macOS: the pages free, inactive or purgeable (what Activity Monitor
     * counts as available, near enough) */
    vm_statistics64_data_t s;
    mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&s, &n) != KERN_SUCCESS) {
        return 0;
    }
    return ((uint64_t)s.free_count + s.inactive_count + s.purgeable_count) * (uint64_t)vm_page_size;
#else
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) {
        return 0;
    }
    char line[128];
    unsigned long long kb = 0;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1) {
            break;
        }
    }
    fclose(f);
    return (uint64_t)kb << 10;
#endif
}

/* The load's pieces, taken in turn by its threads. */
typedef struct Piece {
    uint8_t *to;
    uint64_t off;
    size_t len;
} Piece;

typedef struct Load {
    int fd;
    const NcRamSource *src;
    const Piece *pieces;
    size_t n, next;
    uint64_t done, total;
    bool failed;
} Load;

static void *load_thread(void *arg)
{
    Load *l = arg;
    void *own = l->src->begin ? l->src->begin(l->fd) : NULL;
    for (;;) {
        const size_t i = __atomic_fetch_add(&l->next, 1, __ATOMIC_RELAXED);
        if (i >= l->n || __atomic_load_n(&l->failed, __ATOMIC_RELAXED)) {
            break;
        }
        const Piece *p = &l->pieces[i];
        if (!l->src->read(own, l->fd, p->to, p->len, p->off)) {
            nc_log("xbased-native", "disc: reading it into memory failed at +0x%llx: read from the disc",
                   (unsigned long long)p->off);
            __atomic_store_n(&l->failed, true, __ATOMIC_RELAXED);
            break;
        }
        const uint64_t done = __atomic_add_fetch(&l->done, p->len, __ATOMIC_RELAXED);
        __atomic_store_n(&g.progress, (int)(done * 1000 / l->total), __ATOMIC_RELAXED);
    }
    if (l->src->end) {
        l->src->end(own);
    }
    return NULL;
}

void nc_ram_image_load(int fd, const NcRamPart *parts, size_t n, const NcRamSource *src)
{
    if (fd < 0 || !n || g.data || !g.want) {
        return;
    }
    uint64_t total = 0;
    for (size_t i = 0; i < n; i++) {
        total += parts[i].len;
    }
    const uint64_t avail = free_memory();
    const bool room = total && avail > SPARE && total <= avail - SPARE && total <= (uint64_t)SIZE_MAX;
    uint8_t *data = room ? malloc((size_t)total) : NULL;
    Part *v = data ? malloc(n * sizeof(*v)) : NULL;
    if (!v) {
        nc_log("xbased-native", "disc: not loaded into memory: %llu MiB, %llu MiB free", (unsigned long long)(total >> 20),
               (unsigned long long)(avail >> 20));
        free(data);
        __atomic_store_n(&g.result, NC_RAM_NO_ROOM, __ATOMIC_RELEASE);
        return;
    }
    /* the parts in pieces of CHUNK at most */
    size_t np = 0;
    for (size_t i = 0; i < n; i++) {
        np += (size_t)((parts[i].len + CHUNK - 1) / CHUNK);
    }
    Piece *pieces = malloc(np * sizeof(*pieces));
    if (!pieces) {
        free(v);
        free(data);
        return;
    }
    np = 0;
    uint64_t at = 0;
    for (size_t i = 0; i < n; i++) {
        v[i] = (Part){parts[i].off, parts[i].len, data + at};
        for (uint64_t o = 0; o < parts[i].len; o += CHUNK) {
            const size_t k = (size_t)(parts[i].len - o < CHUNK ? parts[i].len - o : CHUNK);
            pieces[np++] = (Piece){v[i].p + o, parts[i].off + o, k};
        }
        at += parts[i].len;
    }
    const double t0 = now_s();
    __atomic_store_n(&g.progress, 0, __ATOMIC_RELAXED);
    Load l = {fd, src, pieces, np, 0, 0, total, false};
    unsigned k = src->threads > 1 ? src->threads - 1 : 0, started = 0;
    pthread_t th[16];
    k = k > 16 ? 16 : k;
    for (unsigned i = 0; i < k; i++) {
        started += pthread_create(&th[started], NULL, load_thread, &l) == 0;
    }
    load_thread(&l);    /* (this one too) */
    for (unsigned i = 0; i < started; i++) {
        pthread_join(th[i], NULL);
    }
    free(pieces);
    if (l.failed) {
        free(v);
        free(data);
        __atomic_store_n(&g.progress, -1, __ATOMIC_RELAXED);
        return;
    }
    g.fd = fd;
    g.parts = v;
    g.n = n;
    __atomic_store_n(&g.data, data, __ATOMIC_RELEASE);
    __atomic_store_n(&g.progress, -1, __ATOMIC_RELAXED);
    __atomic_store_n(&g.result, NC_RAM_LOADED, __ATOMIC_RELEASE);
    nc_log("xbased-native", "disc: loaded into memory, %llu MiB in %zu parts, %.1f s (%u threads)",
           (unsigned long long)(total >> 20), n, now_s() - t0, started + 1);
}

bool nc_ram_image_read(int fd, void *buf, size_t len, uint64_t off)
{
    if (fd != g.fd || !__atomic_load_n(&g.data, __ATOMIC_ACQUIRE)) {
        return false;
    }
    /* the last part starting at or before off */
    size_t lo = 0, hi = g.n;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (g.parts[mid].off <= off) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (!lo) {
        return false;
    }
    const Part *p = &g.parts[lo - 1];
    if (off - p->off > p->len || len > p->len - (off - p->off)) {
        return false;   /* (not all in it: from the image) */
    }
    memcpy(buf, p->p + (off - p->off), len);
    return true;
}

void nc_ram_image_detach(int fd)
{
    if (fd >= 0 && fd == g.fd) {
        uint8_t *data = __atomic_exchange_n(&g.data, NULL, __ATOMIC_ACQ_REL);
        g.fd = -1;
        free(g.parts);
        g.parts = NULL;
        g.n = 0;
        free(data);
    }
}

void nc_ram_image_end(void)
{
    nc_ram_image_detach(g.fd);
    g.want = false;
    __atomic_store_n(&g.progress, -1, __ATOMIC_RELAXED);
    __atomic_store_n(&g.result, NC_RAM_NONE, __ATOMIC_RELEASE);
}
