/*
 * xbased HLE GPU — on-disk shader and pipeline caches.
 * - SPIR-V: <base>/hle_spirv/<title id>.pack, the title's shaders in one file,
 *   each keyed by the GLSL's fnv64 with its length and a second hash so a
 *   collision reads as a miss; legacy.pack, the loose files of before
 *   (hle_spirv-vk11/: SPIR-V 1.3, for a device below Vulkan 1.3).
 * - Pipelines: <base>/hle_pipeline_cache/<title id>.bin, the title's
 *   VkPipelineCache blob (the driver rejects a blob from another device or
 *   driver version), written by a worker thread: the blob is megabytes and
 *   the write syncs to flash (~110 ms), which on the render thread stalled a
 *   frame every 5 s, and may take minutes (the writes, below). The cache is
 *   internally synchronized: the worker reads it while the render thread
 *   creates pipelines. Written when pipelines
 *   were compiled since (hle_pcache_compiled), at most once a minute, from a
 *   copy: the driver holds its cache's lock while it serializes, and a write
 *   of the live cache kept the render thread's pipeline lookups out for
 *   0.2-0.8 s at a time (NGB froze, then dropped the frames it caught up
 *   with). A pipeline compiled since the last write and lost with the
 *   process is built again by the next start's prebuild (its record,
 *   pipeasync.c, is written apart). One cache for every title (until
 *   1.0.0's) grew to 515 MB over 45 titles: each game held all of
 *   it in memory and wrote all of it back.
 */
#include "hw/xbox/hle/base.h"
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/stat.h>
#include "hw/xbox/hle/hle.h"

#include "hw/xbox/hle/vk/pcache.h"
#include "hw/xbox/hle/vk/pipeasync.h"
#include "hw/xbox/hle/vk/vkdev.h"
#include "native/core/devenv.h"

#define T (g_hvk.t)
#define SPV_MAGIC   0x56505348u     /* "HSPV" */
#define SAVE_EVERY_US (60 * G_USEC_PER_SEC)

static struct {
    VkPipelineCache cache;
    char *dir, *blob;
    uint64_t added, saved;          /* pipelines compiled / at the last write */
    int64_t last_save;
    uint64_t spv_hits, spv_misses;
    HleMutex live_mu;               /* cache and blob, against the run's end while they're read */
    bool inited;                    /* (hle_pcache_init) */
    bool on;                        /* the run's title reads and writes the disk caches */
} g_pc;

/* The builds a run's end left going (hle_pcache_orphans), and the caches of
 * those runs, which they may be writing to */
static struct {
    HleMutex mu;
    unsigned n;
    VkPipelineCache cache[16];
    unsigned ncache;
} g_orphan;

/* the interpreters' own (hle_pcache_own_open) */
static struct {
    bool opened, on;                /* on: read from the disk and written to it */
    VkPipelineCache cache;
    char *blob;
    uint64_t added, saved;
    HleMutex mu;                    /* one write at a time */
} g_own;
static _Thread_local bool t_own;    /* this thread builds for them */

/* ---- the writes ----
 * A cache's bytes go to their file on the worker alone, and nobody waits
 * for the disk: the Xbox has held one write of 14 MB for over four minutes
 * with the game at 60 fps and its own small writes going through, and the
 * run's end waited for it till its watch closed xbased (leaving Ninja
 * Gaiden Black after half an hour). A title started again with its cache
 * still on its way takes it from here. Only the process's end waits, a few
 * seconds (hle_pcache_writes_wait): what a write cut there loses, the next
 * start's prebuild compiles again. */
typedef struct CacheWrite {
    struct CacheWrite *next;
    char *path;
    gchar *data;
    size_t n;
    int64_t merge_us, read_us;      /* (what taking it from the live cache took) */
} CacheWrite;

static struct {
    HleMutex mu;                    /* (taken with live_mu or g_own.mu held, never the other way) */
    HleCond cv;                     /* work for the worker, or a write over */
    CacheWrite *q;                  /* the first is the one being written (writing) */
    bool writing;
    bool ask;                       /* the title's cache to be read by the worker (hle_pcache_save) */
    bool started;
    HleThread th;
} g_wr;

static void own_pack_open(const char *path);
static void spv_packs_init(void);
static void spv_packs_open(void);
static void spv_title_pack_close(void);

static uint64_t fnv64(const void *p, size_t n, uint64_t h)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ b[i]) * 0x100000001b3ull;
    }
    return h;
}

/* Once a process (the back end's start): the locks. The save worker, the
 * SPIR-V of every title (legacy.pack) and its directory are the process's,
 * kept on purpose from title to title. */
void hle_pcache_init(void)
{
    if (g_pc.inited) {
        return;
    }
    hle_mutex_init(&g_pc.live_mu);
    hle_mutex_init(&g_orphan.mu);
    hle_mutex_init(&g_wr.mu);
    hle_cond_init(&g_wr.cv);
    __atomic_store_n(&g_pc.inited, true, __ATOMIC_RELEASE);     /* (hle_pcache_writes_wait: any thread, any time) */
    spv_packs_init();
}

static bool write_pending(const char *path, gchar **data, gsize *len);
static void own_prune(const char *dir, const char *prefix, const char *keep);

/* A run's title (hle_back_start, before its prebuild): its pipeline cache
 * from disk (empty if none or rejected) and its SPIR-V pack. */
void hle_pcache_title(void)
{
    hle_pcache_init();
    const char *base = hle_host_base_path();
    gchar *data = NULL;
    gsize len = 0;
    g_pc.on = !hle_pipe_nocache();
    if (g_pc.on) {                  /* else neither read nor written (pipeasync.h) */
        /* SPIR-V 1.3 for a device below Vulkan 1.3 apart */
        if (!g_pc.dir) {
            g_pc.dir = g_strdup_printf("%shle_spirv%s", base, g_hle_glsl_vk11 ? "-vk11" : "");
        }
        g_autofree char *pdir = g_strdup_printf("%shle_pipeline_cache", base);
        g_pc.blob = g_strdup_printf("%s/%08x.bin", pdir, g_hle.title.xbe.title_id);
        g_mkdir_with_parents(g_pc.dir, 0700);
        g_mkdir_with_parents(pdir, 0700);
        if (!write_pending(g_pc.blob, &data, &len)) {
            g_file_get_contents(g_pc.blob, &data, &len, NULL);
        }
        /* what a write cut by its process's end left (g_file_set_contents') */
        g_autofree char *cut = g_strdup_printf("%08x.bin.tmp", g_hle.title.xbe.title_id);
        g_autofree char *mine = g_strdup_printf("%s%d", cut, (int)getpid());
        own_prune(pdir, cut, mine);
        /* every title's, before: its pipelines come back by each title's
         * prebuild, compiled once into the title's own */
        g_autofree char *shared = g_strdup_printf("%shle_pipeline_cache.bin", base);
        struct stat sb;
        if (stat(shared, &sb) == 0 && remove(shared) == 0) {
            hle_log("xbased-hle-pipe", "the shared pipeline cache removed (%lld bytes): one per "
                    "title now", (long long)sb.st_size);
        }
    }
    VkPipelineCacheCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = data ? len : 0, .pInitialData = data };
    if (T.vkCreatePipelineCache(g_hvk.dev, &ci, NULL, &g_pc.cache) != VK_SUCCESS && data) {
        ci.initialDataSize = 0;     /* a blob the driver refuses: start empty */
        ci.pInitialData = NULL;
        T.vkCreatePipelineCache(g_hvk.dev, &ci, NULL, &g_pc.cache);
    }
    hle_log("xbased-hle-pipe", "pipeline cache %s: %zu bytes", g_pc.blob ? g_pc.blob : "(none)",
            data ? (size_t)len : 0);
    g_free(data);
    g_pc.last_save = g_get_monotonic_time();
    spv_packs_open();
}

void hle_pcache_orphans(unsigned n)
{
    hle_mutex_lock(&g_orphan.mu);
    g_orphan.n += n;
    hle_mutex_unlock(&g_orphan.mu);
}

void hle_pcache_orphan_done(void)
{
    hle_mutex_lock(&g_orphan.mu);
    if (!--g_orphan.n) {                /* (the last) */
        while (g_orphan.ncache) {
            T.vkDestroyPipelineCache(g_hvk.dev, g_orphan.cache[--g_orphan.ncache], NULL);
        }
    }
    hle_mutex_unlock(&g_orphan.mu);
}

/* The run's end (nc_hle_end: none of its builds going but the orphans): what
 * the title's cache holds on its way to the disk, then the cache and the
 * title's pack let go of. */
void hle_pcache_title_end(void)
{
    hle_pcache_save(true);
    hle_mutex_lock(&g_pc.live_mu);      /* (the worker may be reading it) */
    const VkPipelineCache cache = g_pc.cache;
    g_pc.cache = VK_NULL_HANDLE;        /* (what a build that asks for it now gets: none) */
    g_free(g_pc.blob);
    g_pc.blob = NULL;
    hle_mutex_unlock(&g_pc.live_mu);
    hle_mutex_lock(&g_orphan.mu);
    if (!g_orphan.n) {
        T.vkDestroyPipelineCache(g_hvk.dev, cache, NULL);
    } else if (cache && g_orphan.ncache < ARRAY_SIZE(g_orphan.cache)) {
        g_orphan.cache[g_orphan.ncache++] = cache;
    }
    hle_mutex_unlock(&g_orphan.mu);
    g_pc.added = g_pc.saved = 0;
    g_pc.spv_hits = g_pc.spv_misses = 0;
    spv_title_pack_close();
}

VkPipelineCache hle_pcache_get(void)
{
    return t_own ? g_own.cache : g_pc.cache;
}

void hle_pcache_compiled(void)
{
    hle_atomic_inc(t_own ? &g_own.added : &g_pc.added);     /* the render thread and the pipeline workers */
}

/* The files <prefix>* of dir but keep: other versions' */
static void own_prune(const char *dir, const char *prefix, const char *keep)
{
    DIR *d = opendir(dir);
    if (!d) {
        return;
    }
    for (struct dirent *e; (e = readdir(d));) {
        if (strncmp(e->d_name, prefix, strlen(prefix)) == 0 && strcmp(e->d_name, keep) != 0) {
            g_autofree char *p = g_strdup_printf("%s/%s", dir, e->d_name);
            remove(p);
        }
    }
    closedir(d);
}

void hle_pcache_own_open(uint64_t key)
{
    if (g_own.opened) {
        return;
    }
    g_own.opened = true;
    hle_pcache_init();
    hle_mutex_init(&g_own.mu);
    gchar *data = NULL;
    gsize len = 0;
    g_own.on = !hle_pipe_nocache();
#if XBASED_DIAG
    g_own.on |= nc_devenv("XBASED_COLD_TITLE") != NULL;    /* (with NOCACHE: the title's alone not cached) */
#endif
    if (g_own.on) {
        const char *base = hle_host_base_path();
        g_autofree char *pdir = g_strdup_printf("%shle_pipeline_cache", base);
        g_autofree char *sdir = g_strdup_printf("%shle_spirv%s", base, g_hle_glsl_vk11 ? "-vk11" : "");
        g_autofree char *bin = g_strdup_printf("interpreters-%08x.bin", (unsigned)(key ^ key >> 32));
        g_autofree char *pack = g_strdup_printf("interpreters-%08x.pack", (unsigned)(key ^ key >> 32));
        g_mkdir_with_parents(pdir, 0700);
        g_mkdir_with_parents(sdir, 0700);
        own_prune(pdir, "interpreters-", bin);
        own_prune(sdir, "interpreters-", pack);
        g_own.blob = g_strdup_printf("%s/%s", pdir, bin);
        g_file_get_contents(g_own.blob, &data, &len, NULL);
        g_autofree char *path = g_strdup_printf("%s/%s", sdir, pack);
        own_pack_open(path);
    }
    VkPipelineCacheCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = data ? len : 0, .pInitialData = data };
    if (T.vkCreatePipelineCache(g_hvk.dev, &ci, NULL, &g_own.cache) != VK_SUCCESS && data) {
        ci.initialDataSize = 0;     /* (another driver's) */
        ci.pInitialData = NULL;
        T.vkCreatePipelineCache(g_hvk.dev, &ci, NULL, &g_own.cache);
    }
    hle_log("xbased-hle-pipe", "interpreters' pipeline cache: %zu bytes", data ? (size_t)len : 0);
    g_free(data);
}

void hle_pcache_own(bool on)
{
    t_own = on && g_own.opened;
}

static void write_queue(VkPipelineCache live, const char *path);

void hle_pcache_own_save(void)
{
    if (!g_own.opened || !g_own.blob || !g_own.cache) {
        return;
    }
    hle_mutex_lock(&g_own.mu);
    const uint64_t n = hle_atomic_read(&g_own.added);
    if (n != g_own.saved) {
        g_own.saved = n;
        write_queue(g_own.cache, g_own.blob);
    }
    hle_mutex_unlock(&g_own.mu);
}

static void write_free(CacheWrite *w)
{
    g_free(w->path);
    g_free(w->data);
    g_free(w);
}

/* The bytes on their way to path (the newest), a copy of them; false: none */
static bool write_pending(const char *path, gchar **data, gsize *len)
{
    const CacheWrite *last = NULL;
    hle_mutex_lock(&g_wr.mu);
    for (const CacheWrite *w = g_wr.q; w; w = w->next) {
        if (strcmp(w->path, path) == 0) {
            last = w;
        }
    }
    if (last) {
        *data = g_malloc(last->n);
        memcpy(*data, last->data, last->n);
        *len = last->n;
    }
    hle_mutex_unlock(&g_wr.mu);
    return last != NULL;
}

static void *write_thread(void *opaque)
{
    hle_mutex_lock(&g_wr.mu);
    for (;;) {
        if (g_wr.ask) {                 /* the title's cache, off the render thread */
            hle_mutex_unlock(&g_wr.mu);
            hle_mutex_lock(&g_pc.live_mu);
            if (g_pc.cache && g_pc.blob) {      /* (its run not over since) */
                write_queue(g_pc.cache, g_pc.blob);
            }
            hle_mutex_unlock(&g_pc.live_mu);
            hle_mutex_lock(&g_wr.mu);
            g_wr.ask = false;
            hle_cond_broadcast(&g_wr.cv);       /* (nothing to write, perhaps) */
        } else if (g_wr.q) {
            CacheWrite *w = g_wr.q;
            g_wr.writing = true;
            hle_mutex_unlock(&g_wr.mu);
            const int64_t t0 = g_get_monotonic_time();
            const bool ok = g_file_set_contents(w->path, w->data, (gssize)w->n, NULL);  /* temp file + rename */
            hle_log("xbased-hle-pipe", "pipeline cache %s: %zu bytes (merged in %.1f ms, serialized in "
                    "%.1f ms, written in %.1f ms), spirv hits=%llu misses=%llu", ok ? "saved" : "NOT saved", w->n,
                    w->merge_us / 1000.0, w->read_us / 1000.0, (g_get_monotonic_time() - t0) / 1000.0,
                    (unsigned long long)g_pc.spv_hits, (unsigned long long)g_pc.spv_misses);
            hle_mutex_lock(&g_wr.mu);
            g_wr.q = w->next;
            g_wr.writing = false;
            write_free(w);
            hle_cond_broadcast(&g_wr.cv);
        } else {
            hle_cond_wait(&g_wr.cv, &g_wr.mu);
        }
    }
    return NULL;
}

/* (g_wr.mu held) something for the worker */
static void write_wake(void)
{
    if (!g_wr.started) {
        g_wr.started = true;
        hle_thread_create(&g_wr.th, "hle.pcache", write_thread, NULL, HLE_THREAD_DETACHED);
    }
    hle_cond_broadcast(&g_wr.cv);
}

/* What live holds, on its way to path (live's owner's lock held) */
static void write_queue(VkPipelineCache live, const char *path)
{
    /* a copy to serialize (Mesa's merge takes references to the entries):
     * the live cache is locked for the merge alone */
    const int64_t t0 = g_get_monotonic_time();
    VkPipelineCacheCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    VkPipelineCache copy = VK_NULL_HANDLE;
    if (T.vkCreatePipelineCache(g_hvk.dev, &ci, NULL, &copy) != VK_SUCCESS) {
        return;
    }
    const bool merged = T.vkMergePipelineCaches(g_hvk.dev, copy, 1, &live) == VK_SUCCESS;
    const int64_t t1 = g_get_monotonic_time();
    size_t n = 0;
    void *buf = NULL;
    if (merged && T.vkGetPipelineCacheData(g_hvk.dev, copy, &n, NULL) == VK_SUCCESS && n) {
        buf = g_malloc(n);
        if (T.vkGetPipelineCacheData(g_hvk.dev, copy, &n, buf) != VK_SUCCESS) {
            g_free(buf);
            buf = NULL;
        }
    }
    T.vkDestroyPipelineCache(g_hvk.dev, copy, NULL);
    if (!buf) {
        return;
    }
    CacheWrite *w = g_new0(CacheWrite, 1);
    w->path = g_strdup(path);
    w->data = buf;
    w->n = n;
    w->merge_us = t1 - t0;
    w->read_us = g_get_monotonic_time() - t1;
    hle_mutex_lock(&g_wr.mu);
    CacheWrite **at = g_wr.writing ? &g_wr.q->next : &g_wr.q;   /* (the one being written stays) */
    while (*at && strcmp((*at)->path, path) != 0) {
        at = &(*at)->next;
    }
    if (*at) {                          /* an older one of this file, not begun: this in its place */
        w->next = (*at)->next;
        write_free(*at);
    }
    *at = w;
    write_wake();
    hle_mutex_unlock(&g_wr.mu);
}

/* The process about to end: the writes queued done, or ms gone by */
bool hle_pcache_writes_wait(int ms)
{
    if (!__atomic_load_n(&g_pc.inited, __ATOMIC_ACQUIRE)) {
        return true;
    }
    const int64_t by = hle_now_ms() + ms;
    hle_mutex_lock(&g_wr.mu);
    for (int64_t left; (g_wr.ask || g_wr.q) && (left = by - hle_now_ms()) > 0;) {
        hle_cond_timedwait(&g_wr.cv, &g_wr.mu, (int)left);
    }
    const bool done = !g_wr.ask && !g_wr.q;
    hle_mutex_unlock(&g_wr.mu);
    return done;
}

/* Render thread (swaps): a write when pipelines were added since the last
 * one, at most every SAVE_EVERY_US, all of it on the worker; force: what the
 * cache holds read here and queued (the run's end, the process's). */
void hle_pcache_save(bool force)
{
    if (force) {
        hle_mutex_lock(&g_pc.live_mu);
        const uint64_t n = hle_atomic_read(&g_pc.added);
        if (g_pc.cache && g_pc.blob && n != g_pc.saved) {
            g_pc.saved = n;
            write_queue(g_pc.cache, g_pc.blob);
        }
        hle_mutex_unlock(&g_pc.live_mu);
        return;
    }
    const uint64_t n = hle_atomic_read(&g_pc.added);
    const int64_t now = g_get_monotonic_time();
    if (!g_pc.cache || !g_pc.blob || n == g_pc.saved || now - g_pc.last_save < SAVE_EVERY_US) {
        return;
    }
    hle_mutex_lock(&g_wr.mu);
    const bool going = g_wr.ask || g_wr.q;      /* the previous write: this one waits for it */
    if (!going) {
        g_wr.ask = true;
        write_wake();
    }
    hle_mutex_unlock(&g_wr.mu);
    if (!going) {
        g_pc.saved = n;
        g_pc.last_save = now;
    }
}

/* ---- SPIR-V packs ----
 * The title's shaders in one file, <dir>/<title id>.pack: a header, then a
 * record per shader as it compiles (PackRec, then the words), appended, and
 * an index in memory. One file a shader (before 1.0.15) made thousands of
 * small files: a filesystem's clusters made 400 MB of them take gigabytes,
 * and each look-up was a file to open (slow on a hard disk). Those loose
 * files go into legacy.pack the first time (every title's, read after the
 * title's own), and are removed. A record cut short (the process ended in
 * its write) ends the walk and is cut off. */
#define PACK_MAGIC  0x4b505348u     /* "HSPK" */
#define PACK_VER    1u

typedef struct SpvHeader {          /* a loose file's, before */
    uint32_t magic, src_len;
    uint64_t check;                 /* second hash of the source */
    uint32_t nwords, pad;
} SpvHeader;

typedef struct PackRec {
    uint32_t magic, src_len;        /* SPV_MAGIC */
    uint64_t key, check;            /* the source's hash (^ stage), a second one */
    uint32_t nwords, pad;
} PackRec;

typedef struct Pack {
    uint8_t *data;                  /* the records (the file's, then the appended) */
    size_t len, cap;
    uint64_t *keys;                 /* open addressing: key, record offset + 1 (0 free) */
    size_t *offs;
    size_t slots, n;
    FILE *f;                        /* appends */
    char *path;
} Pack;

static HleMutex g_pack_mx;
static Pack g_title_pack, g_legacy_pack;

static void pack_index(Pack *p, uint64_t key, size_t off)
{
    if ((p->n + 1) * 2 > p->slots) {
        const size_t ns = p->slots ? p->slots * 2 : 1024;
        uint64_t *nk = g_new0(uint64_t, ns);
        size_t *no = g_new0(size_t, ns);
        for (size_t i = 0; i < p->slots; i++) {
            if (p->offs[i]) {
                size_t j = (size_t)(p->keys[i] * 0x9e3779b97f4a7c15ull) & (ns - 1);
                while (no[j]) {
                    j = (j + 1) & (ns - 1);
                }
                nk[j] = p->keys[i];
                no[j] = p->offs[i];
            }
        }
        g_free(p->keys);
        g_free(p->offs);
        p->keys = nk;
        p->offs = no;
        p->slots = ns;
    }
    size_t j = (size_t)(key * 0x9e3779b97f4a7c15ull) & (p->slots - 1);
    while (p->offs[j] && p->keys[j] != key) {
        j = (j + 1) & (p->slots - 1);
    }
    if (!p->offs[j]) {
        p->n++;
    }
    p->keys[j] = key;
    p->offs[j] = off + 1;           /* a later record of the key wins */
}

static const PackRec *pack_find(const Pack *p, uint64_t key)
{
    if (!p->slots) {
        return NULL;
    }
    size_t j = (size_t)(key * 0x9e3779b97f4a7c15ull) & (p->slots - 1);
    while (p->offs[j]) {
        if (p->keys[j] == key) {
            return (const PackRec *)(p->data + p->offs[j] - 1);
        }
        j = (j + 1) & (p->slots - 1);
    }
    return NULL;
}

static void pack_grow(Pack *p, size_t more)
{
    if (p->len + more > p->cap) {
        p->cap = MAX(p->cap * 2, p->len + more + (1u << 20));
        p->data = g_realloc(p->data, p->cap);
    }
}

/* The pack at path read and indexed, opened for appends */
static void pack_open(Pack *p, const char *path)
{
    memset(p, 0, sizeof(*p));
    p->path = g_strdup(path);
    gchar *file = NULL;
    gsize n = 0;
    uint32_t head[2];
    size_t good = 0;                /* the valid records' end in the file */
    if (g_file_get_contents(path, &file, &n, NULL) && n >= sizeof(head)) {
        memcpy(head, file, sizeof(head));
        if (head[0] == PACK_MAGIC && head[1] == PACK_VER) {
            good = sizeof(head);
            while (good + sizeof(PackRec) <= n) {
                PackRec r;
                memcpy(&r, file + good, sizeof(r));
                const size_t sz = sizeof(r) + 4ull * r.nwords;
                if (r.magic != SPV_MAGIC || !r.nwords || r.nwords > (64u << 20) || good + sz > n) {
                    break;
                }
                good += sz;
            }
        }
    }
    if (good) {
        pack_grow(p, good - sizeof(head));
        memcpy(p->data, file + sizeof(head), good - sizeof(head));
        p->len = good - sizeof(head);
        for (size_t o = 0; o < p->len;) {
            const PackRec *r = (const PackRec *)(p->data + o);
            pack_index(p, r->key, o);
            o += sizeof(*r) + 4ull * r->nwords;
        }
    }
    if (!good || good != n) {
        /* new, unreadable or cut short: written again from what was good */
        head[0] = PACK_MAGIC;
        head[1] = PACK_VER;
        FILE *w = fopen(path, "wb");
        if (w) {
            fwrite(head, sizeof(head), 1, w);
            if (p->len) {
                fwrite(p->data, p->len, 1, w);
            }
            fclose(w);
        }
        if (n && good != n) {
            hle_log("xbased-hle-pipe", "spirv pack %s: %zu bytes past its last whole record cut off",
                    path, (size_t)(n - good));
        }
    }
    g_free(file);
    p->f = fopen(path, "ab");
}

static void pack_add(Pack *p, uint64_t key, uint64_t check, uint32_t src_len, const uint32_t *words,
                     uint32_t nwords)
{
    const PackRec r = { SPV_MAGIC, src_len, key, check, nwords, 0 };
    const size_t sz = sizeof(r) + 4ull * nwords;
    pack_grow(p, sz);
    memcpy(p->data + p->len, &r, sizeof(r));
    memcpy(p->data + p->len + sizeof(r), words, 4ull * nwords);
    pack_index(p, key, p->len);
    p->len += sz;
    if (p->f) {
        fwrite(p->data + p->len - sz, sz, 1, p->f);
        fflush(p->f);
    }
}

/* The loose files of before into legacy.pack, once (removed as they go in) */
static void spv_migrate(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) {
        return;
    }
    unsigned moved = 0;
    size_t bytes = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        unsigned long long key;
        int stage;
        char tail[8];
        if (sscanf(e->d_name, "%16llx-%d.%4s", &key, &stage, tail) != 3 || strcmp(tail, "spv")) {
            continue;
        }
        g_autofree char *path = g_strdup_printf("%s/%s", dir, e->d_name);
        gchar *data = NULL;
        gsize n = 0;
        if (g_file_get_contents(path, &data, &n, NULL) && n >= sizeof(SpvHeader)) {
            SpvHeader h;
            memcpy(&h, data, sizeof(h));
            if (h.magic == SPV_MAGIC && h.nwords && n == sizeof(h) + 4ull * h.nwords) {
                if (!pack_find(&g_legacy_pack, key)) {
                    pack_add(&g_legacy_pack, key, h.check, h.src_len,
                             (const uint32_t *)(data + sizeof(h)), h.nwords);
                }
                moved++;
                bytes += n;
            }
        }
        g_free(data);
        remove(path);
    }
    closedir(d);
    if (moved) {
        hle_log("xbased-hle-pipe", "spirv: %u loose files (%zu bytes) packed into %s", moved, bytes,
                g_legacy_pack.path);
    }
}

static void pack_close(Pack *p)
{
    if (p->f) {
        fclose(p->f);
    }
    g_free(p->data);
    g_free(p->keys);
    g_free(p->offs);
    g_free(p->path);
    memset(p, 0, sizeof(*p));
}

static Pack g_own_pack;                 /* the interpreters' (hle_pcache_own_open) */

static void own_pack_open(const char *path)
{
    hle_mutex_lock(&g_pack_mx);
    pack_open(&g_own_pack, path);
    hle_mutex_unlock(&g_pack_mx);
}

static void spv_packs_init(void)
{
    hle_mutex_init(&g_pack_mx);
}

static void spv_title_pack_close(void)
{
    hle_mutex_lock(&g_pack_mx);
    pack_close(&g_title_pack);
    g_pc.on = false;
    hle_mutex_unlock(&g_pack_mx);
}

static void spv_packs_open(void)
{
    if (!g_pc.on || !g_pc.dir) {
        return;
    }
    g_autofree char *title = g_strdup_printf("%s/%08x.pack", g_pc.dir, g_hle.title.xbe.title_id);
    hle_mutex_lock(&g_pack_mx);
    if (!g_legacy_pack.path) {      /* (every title's: once a process) */
        g_autofree char *legacy = g_strdup_printf("%s/legacy.pack", g_pc.dir);
        pack_open(&g_legacy_pack, legacy);
        spv_migrate(g_pc.dir);
    }
    pack_open(&g_title_pack, title);
    hle_mutex_unlock(&g_pack_mx);
    hle_log("xbased-hle-pipe", "spirv packs: %s %zu shaders, legacy %zu", title, g_title_pack.n,
            g_legacy_pack.n);
}

/* src's SPIR-V from the packs, or NULL */
static uint32_t *spv_read(HleShaderStage stage, const char *src, size_t *nwords, uint64_t *key_out,
                          uint64_t *check_out)
{
    const size_t len = strlen(src);
    const uint64_t key = fnv64(src, len, 0xcbf29ce484222325ull) ^ (uint64_t)stage;
    const uint64_t check = fnv64(src, len, 0x84222325cbf29ce4ull);
    *key_out = key;
    *check_out = check;
    uint32_t *spv = NULL;
    hle_mutex_lock(&g_pack_mx);
    const Pack *packs[2] = { t_own ? &g_own_pack : &g_title_pack, &g_legacy_pack };
    for (unsigned i = 0; i < (t_own ? 1u : 2u) && !spv && (t_own ? g_own.on : g_pc.on); i++) {
        const PackRec *r = pack_find(packs[i], key);
        if (r && r->src_len == len && r->check == check) {   /* else a collision: a miss */
            spv = g_malloc(4ull * r->nwords);
            memcpy(spv, r + 1, 4ull * r->nwords);
            *nwords = r->nwords;
        }
    }
    hle_mutex_unlock(&g_pack_mx);
    if (spv) {
        hle_atomic_inc(&g_pc.spv_hits);
    }
    return spv;
}

uint32_t *hle_spirv_peek(HleShaderStage stage, const char *src, size_t *nwords)
{
    uint64_t key, check;
    return spv_read(stage, src, nwords, &key, &check);
}

uint32_t *hle_spirv_get(HleShaderStage stage, const char *src, size_t *nwords)
{
    uint64_t key, check;
    uint32_t *spv = spv_read(stage, src, nwords, &key, &check);
    if (spv) {
        return spv;
    }
    /* any thread: the render thread, the pipeline workers, the prebuild.
     * glslang compiles in parallel (16.x: a pool allocator per thread, its
     * built-in tables made under its own lock), as the other callers of
     * hle_glsl_compile always did */
    spv = hle_glsl_compile(stage, src, nwords);
    hle_atomic_inc(&g_pc.spv_misses);
    if (spv && *nwords) {
        hle_mutex_lock(&g_pack_mx);
        Pack *to = t_own ? &g_own_pack : &g_title_pack;
        if (to->path) {
            pack_add(to, key, check, (uint32_t)strlen(src), spv, (uint32_t)*nwords);
        }
        hle_mutex_unlock(&g_pack_mx);
    }
    return spv;
}