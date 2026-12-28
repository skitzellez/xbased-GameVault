/*
 * xbased HLE GPU — asynchronous pipeline builds, the per-title pipeline
 * record and its prebuild (pipeasync.h).
 *
 * Workers: hle_pipe_build_threads(true) threads below normal priority, so
 * the guest's CPU and the render thread keep the big cores; jobs carry
 * copies of their key and vertex program, results go back to the render
 * thread (hle_pipe_take).
 *
 * The record: a header (magic, version, key size), then records appended as
 * the session makes pipelines: a vertex program (once per file), a pipeline
 * (its key, its program's hash, when it was last used) and a touch (a
 * prebuilt pipeline used again). Read at the title's start, it is written
 * back compact: each pipeline once with its latest use, the newest REC_KEEP.
 */
#include "hw/xbox/hle/base.h"
#include "hw/xbox/hle/hle.h"

#include "hw/xbox/hle/vk/pcache.h"
#include "hw/xbox/hle/vk/pipeasync.h"
#include "hw/xbox/hle/vk/vkdev.h"

#include "native/core/devenv.h"
#include "native/core/props.h"
#include "native/core/debugopts.h"
#include "hw/xbox/hle/prop.h"
#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#endif

#define QUEUE_MAX 1024
#define REC_MAGIC 0x43525048u       /* "HPRC" */
/* Up with every change of the pipeline key (PipeKey, vk/draw.c: its layout
 * or what its bytes mean), as a record of the old one would build other
 * pipelines: 2, the pixel keys' signed blend (sblend); 3, their colour keys
 * (ckey). The records outlive the app's versions (win_main.c's
 * shader_cache_by_version keeps them from 1.2.36 on, the key's last change,
 * the shadow buffers'), so this is what tells an older key now. */
#define REC_VERSION 3
#define REC_KEEP 8192               /* pipelines kept in the record, the newest */
enum { REC_PROG = 1, REC_PIPE = 2, REC_TOUCH = 3 };

typedef struct Job {
    uint64_t hash, vsh;
    void *key;
    uint32_t *tok;
    uint32_t nslots;
    VkPipeline pipe;
    HlePbResult r;
    uint32_t run;                   /* g_pa.run as it was queued: another's now, an orphan's */
} Job;

typedef struct Buf {
    uint8_t *p;
    size_t n, cap;
} Buf;

/* A vertex program in the record */
typedef struct Prog {
    uint64_t vsh;
    uint32_t nslots;
    uint32_t *tok;
} Prog;

/* A recorded pipeline (the prebuild's list) */
typedef struct RecPipe {
    uint64_t hash, vsh;
    uint32_t stamp;
    void *key;
    VkPipeline pipe;                /* the prebuild's result */
    HlePbResult r;
} RecPipe;

typedef struct Touch {
    uint64_t hash;
    uint32_t stamp;
} Touch;

static struct {
    bool opt_async, opt_prebuild;   /* the app's settings */
    bool opt_hybrid;
    bool async, prebuild, nocache;  /* in effect */
    size_t key_size;
    const char *variant;            /* the record's name suffix (hle_pipe_init) */
    HlePipeBuildFn build;

    HleMutex mu;
    HleCond cv;
    HleThread th[HLE_BUILD_THREADS_MAX];
    bool started;
    Job *queue[QUEUE_MAX];
    unsigned qhead, qn;
    Job **done;
    unsigned ndone, done_cap;
    uint32_t inflight, ready;       /* atomics */
    uint32_t run;                   /* the runs ended with builds going (hle_pipe_abandon) */

    char *path;                     /* the record, NULL: none */
#ifdef XBASED_UWP
    FILE *out;                      /* it, open for the session's appends */
#endif
    HleMutex rec_mu;                /* pending: the render thread's, the app's last write */
    Buf pending;                    /* records not written yet */
    Prog *progs;                    /* read, and recorded since */
    unsigned nprogs, progs_cap;
    RecPipe *list;                  /* read: one per pipeline, newest first */
    unsigned nlist;

    uint32_t pb_done, pb_total, pb_next;    /* atomics */
} g_pa;

/* -1 unset, else the value of XBASED_HLE_<env> or debug.xbased.<prop> (0 / 1) */
static int debug_switch(const char *env, const char *ini, const char *prop)
{
    const char *e = nc_devenv(env);
    if (e && *e) {
        return atoi(e) != 0;
    }
    /* the ini files' debug option (#794) */
    if (ini && (e = nc_debug_get(ini))) {
        return atoi(e) != 0;
    }
    char v[NC_PROP_VALUE_MAX] = "";
    if (hle_prop_get(prop, v) > 0 && (v[0] == '0' || v[0] == '1')) {
        return v[0] == '1';
    }
    return -1;
}

void hle_pipe_set_options(bool async, bool prebuild, bool hybrid)
{
    g_pa.opt_async = async;
    g_pa.opt_prebuild = prebuild;
    g_pa.opt_hybrid = hybrid;
}

/* A device that can't have the interpreters (no pipeline libraries: AMD's
 * Windows driver, #307; the Xbox's Dozen): hybrid was sync there, every new
 * shader a wait of 30 to 45 ms on the render thread (a Ryzen 5600H's), so a
 * scene's first frames came in at a few a second; its new shaders are built
 * asynchronously, a draw waiting a little for its own before it is skipped
 * (draw.c pipe_wait; sync stays sync). */
static bool g_no_interp;

void hle_pipe_no_interpreters(void)
{
    g_no_interp = true;
}

/* A device whose builds are slow, one after another (HLE_QUIRK_NO_INTERP, a
 * phone that would build the interpreters whole): the draws of a new shader
 * don't wait either */
static bool g_no_wait;

void hle_pipe_no_waits(void)
{
    g_no_wait = true;
}

/* Interpreters built whole (no pipeline libraries): the workers build the
 * draws' own pipelines, the interpreters draw a key meanwhile where theirs
 * for its state is built, else it waits as without them (draw.c) */
static bool g_whole_interp;

void hle_pipe_whole_interpreters(void)
{
    g_whole_interp = true;
}

bool hle_pipe_hybrid(void)
{
    return g_pa.opt_hybrid && !g_no_interp;
}

void hle_pipe_init(size_t key_size, HlePipeBuildFn build, const char *variant)
{
    g_pa.key_size = key_size;
    g_pa.variant = variant;
    g_pa.build = build;
    hle_mutex_init(&g_pa.mu);
    hle_mutex_init(&g_pa.rec_mu);
    hle_cond_init(&g_pa.cv);
    hle_pipe_options();
}

/* A run's start: what the last run's device checks and options left goes
 * (the interpreters decide again, then hle_pipe_options) */
void hle_pipe_title_reset(void)
{
    g_no_interp = false;
    g_no_wait = false;
    g_whole_interp = false;
    g_pa.async = false;
}

void hle_pipe_options(void)
{
    int a = debug_switch("XBASED_HLE_ASYNCPIPE", "asyncbuild", "debug.xbased.asyncpipe");
    int p = debug_switch("XBASED_HLE_PREBUILD", NULL, "debug.xbased.prebuild");
    g_pa.async = a >= 0 ? a : g_pa.opt_async || (g_pa.opt_hybrid && (!hle_pipe_hybrid() || g_whole_interp));
    g_pa.prebuild = p >= 0 ? p : g_pa.opt_prebuild;
    g_pa.nocache = debug_switch("XBASED_HLE_NOCACHE", "nocache", "debug.xbased.nocache") == 1;
    hle_log("xbased-hle-pipe", "pipelines: asynchronous %s%s, prebuild %s%s%s",
            g_pa.async ? "on" : "off", a >= 0 ? " (debug)" : "",
            g_pa.prebuild ? "on" : "off", p >= 0 ? " (debug)" : "",
            g_pa.nocache ? ", no disk caches (debug)" : "");
}

bool hle_pipe_async(void)
{
    return g_pa.async;
}

bool hle_pipe_nocache(void)
{
    return g_pa.nocache;
}

static _Thread_local bool t_worker;

bool hle_pipe_on_worker(void)
{
    return t_worker;
}

void hle_pipe_mark_worker(void)
{
    t_worker = true;
}

static bool (*g_yield)(void);

void hle_pipe_set_yield(bool (*fn)(void))
{
    g_yield = fn;
}

/* ---- workers ----------------------------------------------------------------- */

void hle_pipe_lower_priority(void)
{
#ifdef __linux__
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#elif defined(_WIN32)
    nc_win_thread_priority(-1);
#endif
}

/* As many builders as the host has threads, a pool for every shader mode
 * (the workers, the look-ahead's, the prebuild's) where each had its own
 * fixed count: 6 for the prebuild, 2 workers, the threads beyond six up to
 * 6 for the look-ahead (2 on the Xbox's 8, 6 on any host past 12). Before
 * the game every processor builds; while it runs all but two, the guest's
 * CPU's and the render thread's, the builders below them in priority so
 * they take only what the emulation leaves (#309: a 2-thread Celeron's game
 * kept its CPU so). On the Series X six workers instead of two hid a new
 * shader's draws for 77 ms on average instead of 353, at the same frame
 * rate. XBASED_HLE_BUILD_THREADS=N: N for both (tests). */
unsigned hle_pipe_build_threads(bool in_game, unsigned least)
{
    /* (the host's, and the environment's: kept for the process on purpose) */
    static long ncpu, forced = -1;
    if (!ncpu) {
        ncpu = MAX(sysconf(_SC_NPROCESSORS_ONLN), 1L);
        const char *e = nc_devenv("XBASED_HLE_BUILD_THREADS");
        forced = e && *e ? atol(e) : 0;
    }
    long n = forced > 0 ? forced : in_game ? ncpu - 2 : ncpu;
#ifdef __ANDROID__
    /* (a phone's 8 cores are 2 to 4 fast ones, which the emulation has, and its
     * heat takes the clocks down) */
    n = forced > 0 ? n : in_game ? MIN(n, g_no_wait ? 2 : 4) : MIN(n, 6);
#endif
    return (unsigned)MIN(MAX(n, (long)least), (long)HLE_BUILD_THREADS_MAX);
}

/* For the process's life (the back end's, kept from run to run on purpose:
 * between runs the queue is empty and they wait) */
static void *worker(void *opaque)
{
    t_worker = true;
    hle_pipe_lower_priority();
    hle_mutex_lock(&g_pa.mu);
    for (;;) {
        while (!g_pa.qn || (g_yield && g_yield())) {
            if (g_pa.qn) {
                hle_cond_timedwait(&g_pa.cv, &g_pa.mu, 2);  /* (yielding: looked at again soon) */
            } else {
                hle_cond_wait(&g_pa.cv, &g_pa.mu);
            }
        }
        Job *j = g_pa.queue[g_pa.qhead];
        g_pa.qhead = (g_pa.qhead + 1) % QUEUE_MAX;
        g_pa.qn--;
        hle_mutex_unlock(&g_pa.mu);
        j->r = g_pa.build(j->key, j->tok, j->nslots, false, &j->pipe);
        hle_mutex_lock(&g_pa.mu);
        if (j->run != g_pa.run) {       /* (its run is over) */
            hle_mutex_unlock(&g_pa.mu);
            g_hvk.t.vkDestroyPipeline(g_hvk.dev, j->pipe, NULL);
            hle_pcache_orphan_done();
            g_free(j->key);
            g_free(j->tok);
            g_free(j);
            hle_mutex_lock(&g_pa.mu);
            continue;
        }
        if (g_pa.ndone == g_pa.done_cap) {
            g_pa.done_cap = g_pa.done_cap ? 2 * g_pa.done_cap : 64;
            g_pa.done = g_renew(Job *, g_pa.done, g_pa.done_cap);
        }
        g_pa.done[g_pa.ndone++] = j;
        hle_atomic_inc(&g_pa.ready);
    }
    return NULL;
}

bool hle_pipe_queue(uint64_t hash, const void *key, uint64_t vsh, const uint32_t *tok,
                    uint32_t nslots)
{
    if (!g_pa.started) {
        const unsigned nw = hle_pipe_build_threads(true, 2);
        hle_log("xbased-hle-pipe", "pipelines: %u workers", nw);
        for (unsigned i = 0; i < nw; i++) {
            hle_thread_create(&g_pa.th[i], "hle.pipe", worker, NULL, HLE_THREAD_DETACHED);
        }
        g_pa.started = true;
    }
    Job *j = g_new0(Job, 1);
    j->hash = hash;
    j->vsh = vsh;
    j->key = g_memdup2(key, g_pa.key_size);
    j->tok = tok ? g_memdup2(tok, 16 * nslots) : NULL;
    j->nslots = nslots;
    hle_mutex_lock(&g_pa.mu);
    bool ok = g_pa.qn < QUEUE_MAX;
    j->run = g_pa.run;
    if (ok) {
        g_pa.queue[(g_pa.qhead + g_pa.qn++) % QUEUE_MAX] = j;
        hle_atomic_inc(&g_pa.inflight);
        hle_cond_signal(&g_pa.cv);
    }
    hle_mutex_unlock(&g_pa.mu);
    if (!ok) {
        g_free(j->key);
        g_free(j->tok);
        g_free(j);
    }
    return ok;
}

bool hle_pipe_take(uint64_t *hash, VkPipeline *p, HlePbResult *r)
{
    if (!hle_atomic_read(&g_pa.ready)) {
        return false;
    }
    hle_mutex_lock(&g_pa.mu);
    Job *j = g_pa.ndone ? g_pa.done[--g_pa.ndone] : NULL;
    if (j) {
        hle_atomic_dec(&g_pa.ready);
        hle_atomic_dec(&g_pa.inflight);
    }
    hle_mutex_unlock(&g_pa.mu);
    if (!j) {
        return false;
    }
    *hash = j->hash;
    *p = j->pipe;
    *r = j->r;
    if (j->r == HLE_PB_OK) {
        hle_pipe_record(j->hash, j->key, j->vsh, j->tok, j->nslots);
    }
    g_free(j->key);
    g_free(j->tok);
    g_free(j);
    return true;
}

uint32_t hle_pipe_inflight(void)
{
    return hle_atomic_read(&g_pa.inflight);
}

bool hle_pipe_wait_on(void)
{
    return g_pa.async && g_pa.opt_hybrid && !g_no_wait && (g_no_interp || g_whole_interp);
}

/* Spun, not slept: a wait's timeout ends on the scheduler's tick, 15.6 ms on
 * the Xbox (no timeBeginPeriod there), longer than the whole wait. The done
 * list looked at only when the count of builds done moves (the render thread
 * alone takes them, so it only grows meanwhile). */
bool hle_pipe_wait(uint64_t hash, int64_t until)
{
    uint32_t seen = UINT32_MAX;
    for (;;) {
        const uint32_t n = hle_atomic_read(&g_pa.ready);
        if (n != seen) {
            seen = n;
            bool done = false;
            hle_mutex_lock(&g_pa.mu);
            for (unsigned i = 0; i < g_pa.ndone && !done; i++) {
                done = g_pa.done[i]->hash == hash;
            }
            hle_mutex_unlock(&g_pa.mu);
            if (done) {
                return true;
            }
        }
        if (g_get_monotonic_time() >= until) {
            return false;
        }
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
}

/* ---- the record ------------------------------------------------------------------- */

static uint32_t now_stamp(void)
{
    return (uint32_t)(g_get_real_time() / G_USEC_PER_SEC);
}

static void put(Buf *b, const void *p, size_t n)
{
    if (b->n + n > b->cap) {
        b->cap = MAX(b->cap * 2, b->n + n + 4096);
        b->p = g_realloc(b->p, b->cap);
    }
    memcpy(b->p + b->n, p, n);
    b->n += n;
}

static void put_prog(Buf *b, uint64_t vsh, const uint32_t *tok, uint32_t nslots)
{
    uint8_t t = REC_PROG;
    put(b, &t, 1);
    put(b, &vsh, 8);
    put(b, &nslots, 4);
    put(b, tok, 16 * (size_t)nslots);
}

static void put_pipe(Buf *b, uint64_t hash, uint32_t stamp, uint64_t vsh, const void *key)
{
    uint8_t t = REC_PIPE;
    put(b, &t, 1);
    put(b, &hash, 8);
    put(b, &stamp, 4);
    put(b, &vsh, 8);
    put(b, key, g_pa.key_size);
}

static Prog *prog_find(uint64_t vsh)
{
    for (unsigned i = 0; i < g_pa.nprogs; i++) {
        if (g_pa.progs[i].vsh == vsh) {
            return &g_pa.progs[i];
        }
    }
    return NULL;
}

static void prog_add(uint64_t vsh, const uint32_t *tok, uint32_t nslots)
{
    if (g_pa.nprogs == g_pa.progs_cap) {
        g_pa.progs_cap = g_pa.progs_cap ? 2 * g_pa.progs_cap : 64;
        g_pa.progs = g_renew(Prog, g_pa.progs, g_pa.progs_cap);
    }
    g_pa.progs[g_pa.nprogs++] = (Prog){ vsh, nslots, g_memdup2(tok, 16 * (size_t)nslots) };
}

static int by_hash_then_stamp(const void *a, const void *b)
{
    const RecPipe *x = a, *y = b;
    if (x->hash != y->hash) {
        return x->hash < y->hash ? -1 : 1;
    }
    return x->stamp < y->stamp ? -1 : x->stamp > y->stamp;
}

static int newest_first(const void *a, const void *b)
{
    const RecPipe *x = a, *y = b;
    return x->stamp < y->stamp ? 1 : x->stamp > y->stamp ? -1 : 0;
}

static int touch_by_hash(const void *k, const void *e)
{
    const uint64_t *h = k;
    const RecPipe *r = e;
    return *h < r->hash ? -1 : *h > r->hash;
}

/* The file's records: programs into g_pa.progs, pipelines into g_pa.list
 * (one each, their latest use); false if it is not a record of this
 * version and key size (it is started again). */
static bool rec_read(const uint8_t *b, size_t n)
{
    uint32_t h[3];
    if (n < sizeof(h)) {
        return false;
    }
    memcpy(h, b, sizeof(h));
    if (h[0] != REC_MAGIC || h[1] != REC_VERSION || h[2] != g_pa.key_size) {
        return false;
    }
    RecPipe *pipes = NULL;
    Touch *touches = NULL;
    unsigned np = 0, npcap = 0, nt = 0, ntcap = 0;
    size_t o = sizeof(h);
    while (o < n) {
        uint8_t t = b[o++];
        if (t == REC_PROG && o + 12 <= n) {
            uint64_t vsh;
            uint32_t nslots;
            memcpy(&vsh, b + o, 8);
            memcpy(&nslots, b + o + 8, 4);
            o += 12;
            if (nslots > 4096 || o + 16 * (size_t)nslots > n) {
                break;
            }
            if (!prog_find(vsh)) {
                prog_add(vsh, (const uint32_t *)(b + o), nslots);
            }
            o += 16 * (size_t)nslots;
        } else if (t == REC_PIPE && o + 20 + g_pa.key_size <= n) {
            if (np == npcap) {
                npcap = npcap ? 2 * npcap : 256;
                pipes = g_renew(RecPipe, pipes, npcap);
            }
            RecPipe *r = &pipes[np++];
            memset(r, 0, sizeof(*r));
            memcpy(&r->hash, b + o, 8);
            memcpy(&r->stamp, b + o + 8, 4);
            memcpy(&r->vsh, b + o + 12, 8);
            r->key = g_memdup2(b + o + 20, g_pa.key_size);
            o += 20 + g_pa.key_size;
        } else if (t == REC_TOUCH && o + 12 <= n) {
            if (nt == ntcap) {
                ntcap = ntcap ? 2 * ntcap : 256;
                touches = g_renew(Touch, touches, ntcap);
            }
            memcpy(&touches[nt].hash, b + o, 8);
            memcpy(&touches[nt].stamp, b + o + 8, 4);
            nt++;
            o += 12;
        } else {
            break;              /* a torn tail (the process died mid-append) */
        }
    }
    /* one per pipeline, its latest record's stamp, then its touches' */
    qsort(pipes, np, sizeof(*pipes), by_hash_then_stamp);
    unsigned u = 0;
    for (unsigned i = 0; i < np; i++) {
        if (u && pipes[u - 1].hash == pipes[i].hash) {
            g_free(pipes[u - 1].key);
            pipes[u - 1] = pipes[i];
        } else {
            pipes[u++] = pipes[i];
        }
    }
    for (unsigned i = 0; i < nt; i++) {
        RecPipe *r = bsearch(&touches[i].hash, pipes, u, sizeof(*pipes), touch_by_hash);
        if (r && touches[i].stamp > r->stamp) {
            r->stamp = touches[i].stamp;
        }
    }
    g_free(touches);
    g_pa.list = pipes;
    g_pa.nlist = u;
    return true;
}

void hle_pipe_title(uint32_t title_id, uint32_t timedate)
{
    if (g_pa.nocache || g_pa.path) {
        return;
    }
    g_autofree char *dir = g_strdup_printf("%shle_pipelines", hle_host_base_path());
    g_mkdir_with_parents(dir, 0755);
    g_pa.path = g_strdup_printf("%s/%08x-%08x%s.bin", dir, title_id, timedate, g_pa.variant);

    g_autofree gchar *data = NULL;
    gsize n = 0;
    bool read = g_file_get_contents(g_pa.path, &data, &n, NULL) &&
                rec_read((const uint8_t *)data, n);

    /* newest first, at most REC_KEEP: the prebuild's list and the compact file */
    qsort(g_pa.list, g_pa.nlist, sizeof(*g_pa.list), newest_first);
    for (unsigned i = REC_KEEP; i < g_pa.nlist; i++) {
        g_free(g_pa.list[i].key);
    }
    g_pa.nlist = MIN(g_pa.nlist, REC_KEEP);

    Buf b = { 0 };
    uint32_t hdr[3] = { REC_MAGIC, REC_VERSION, (uint32_t)g_pa.key_size };
    put(&b, hdr, sizeof(hdr));
    for (unsigned i = 0; i < g_pa.nprogs; i++) {        /* the kept pipelines' programs */
        Prog *p = &g_pa.progs[i];
        bool used = false;
        for (unsigned k = 0; k < g_pa.nlist && !used; k++) {
            used = g_pa.list[k].vsh == p->vsh;
        }
        if (used) {
            put_prog(&b, p->vsh, p->tok, p->nslots);
        }
    }
    for (unsigned i = 0; i < g_pa.nlist; i++) {
        RecPipe *r = &g_pa.list[i];
        put_pipe(&b, r->hash, r->stamp, r->vsh, r->key);
    }
    g_autofree char *tmp = g_strdup_printf("%s.tmp", g_pa.path);
    if (g_file_set_contents(tmp, (const gchar *)b.p, (gssize)b.n, NULL)) {
        rename(tmp, g_pa.path);
    }
#ifdef XBASED_UWP
    /* opened once for the appends (hle_pipe_flush): an open a second on the
     * render thread cost it 0.3 s each on the Xbox's USB drive (its broker),
     * GTA San Andreas' new areas down to 15 fps */
    g_pa.out = fopen(g_pa.path, "ab");
#endif
    hle_log("xbased-hle-pipe", "pipeline record %s: %s, %u pipelines, %u programs (%zu bytes)",
            g_pa.path, read ? "read" : "new", g_pa.nlist, g_pa.nprogs, b.n);
    g_free(b.p);
}

void hle_pipe_record(uint64_t hash, const void *key, uint64_t vsh, const uint32_t *tok,
                     uint32_t nslots)
{
    if (!g_pa.path) {
        return;
    }
    hle_mutex_lock(&g_pa.rec_mu);
    if (vsh && tok && !prog_find(vsh)) {
        put_prog(&g_pa.pending, vsh, tok, nslots);
        prog_add(vsh, tok, nslots);
    }
    put_pipe(&g_pa.pending, hash, now_stamp(), vsh, key);
    hle_mutex_unlock(&g_pa.rec_mu);
}

void hle_pipe_touch(uint64_t hash)
{
    if (!g_pa.path) {
        return;
    }
    uint8_t t = REC_TOUCH;
    uint32_t stamp = now_stamp();
    hle_mutex_lock(&g_pa.rec_mu);
    put(&g_pa.pending, &t, 1);
    put(&g_pa.pending, &hash, 8);
    put(&g_pa.pending, &stamp, 4);
    hle_mutex_unlock(&g_pa.rec_mu);
}

void hle_pipe_flush(bool now)
{
    if (!g_pa.path || !g_pa.pending.n) {
        return;
    }
    HLE_RUN_STATIC(int64_t, last, 0)
    const int64_t t = g_get_monotonic_time();
    if (!now && t - last < G_USEC_PER_SEC) {
        return;                         /* a burst's records in one write */
    }
    hle_mutex_lock(&g_pa.rec_mu);
    last = t;
#ifdef XBASED_UWP
    FILE *f = g_pa.out ? g_pa.out : fopen(g_pa.path, "ab");
    if (f) {
        fwrite(g_pa.pending.p, 1, g_pa.pending.n, f);
        if (f == g_pa.out) {
            fflush(f);
        } else {
            fclose(f);
        }
#else
    FILE *f = fopen(g_pa.path, "ab");
    if (f) {
        fwrite(g_pa.pending.p, 1, g_pa.pending.n, f);
        fclose(f);
#endif
    }
    g_pa.pending.n = 0;
    hle_mutex_unlock(&g_pa.rec_mu);
}

void hle_pipe_each(void (*fn)(const void *key, const uint32_t *tok, uint32_t ns, void *u), void *u)
{
    for (unsigned i = 0; i < g_pa.nlist; i++) {
        const RecPipe *r = &g_pa.list[i];
        const Prog *p = r->vsh ? prog_find(r->vsh) : NULL;
        fn(r->key, p ? p->tok : NULL, p ? p->nslots : 0, u);
    }
}

/* The run's end: the jobs not started dropped (their builds are the
 * run's); those being built still come out through hle_pipe_take. */
void hle_pipe_drop_queued(void)
{
    hle_mutex_lock(&g_pa.mu);
    while (g_pa.qn) {
        Job *j = g_pa.queue[g_pa.qhead];
        g_pa.qhead = (g_pa.qhead + 1) % QUEUE_MAX;
        g_pa.qn--;
        hle_atomic_dec(&g_pa.inflight);
        g_free(j->key);
        g_free(j->tok);
        g_free(j);
    }
    hle_mutex_unlock(&g_pa.mu);
}

/* The run's end, its queue dropped: a shader's compile takes AMD's driver up
 * to 2 seconds with every core at one, and leaving a game or loading a state
 * waited for the last. The driver keeps what they compile. */
void hle_pipe_abandon(void)
{
    hle_mutex_lock(&g_pa.mu);
    const uint32_t going = hle_atomic_read(&g_pa.inflight) - g_pa.ndone;
    if (going) {
        g_pa.run++;
        hle_atomic_set(&g_pa.inflight, g_pa.ndone);
        for (unsigned i = 0; i < g_pa.ndone; i++) {
            g_pa.done[i]->run = g_pa.run;
        }
        hle_pcache_orphans(going);
        hle_log("xbased-hle-pipe", "pipelines: %u still being built at the run's end, let go of", going);
    }
    hle_mutex_unlock(&g_pa.mu);
}

/* The run's end, nothing in flight (hle_pipe_inflight 0): what the record
 * holds written, it closed and its lists freed; the next title opens its
 * own (hle_pipe_title). */
void hle_pipe_title_end(void)
{
    hle_pipe_flush(true);
#ifdef XBASED_UWP
    if (g_pa.out) {
        fclose(g_pa.out);
        g_pa.out = NULL;
    }
#endif
    hle_mutex_lock(&g_pa.rec_mu);
    g_free(g_pa.path);
    g_pa.path = NULL;
    g_free(g_pa.pending.p);
    memset(&g_pa.pending, 0, sizeof(g_pa.pending));
    for (unsigned i = 0; i < g_pa.nprogs; i++) {
        g_free(g_pa.progs[i].tok);
    }
    g_free(g_pa.progs);
    g_pa.progs = NULL;
    g_pa.nprogs = g_pa.progs_cap = 0;
    for (unsigned i = 0; i < g_pa.nlist; i++) {
        g_free(g_pa.list[i].key);
    }
    g_free(g_pa.list);
    g_pa.list = NULL;
    g_pa.nlist = 0;
    hle_mutex_unlock(&g_pa.rec_mu);
    hle_atomic_set(&g_pa.pb_done, 0);
    hle_atomic_set(&g_pa.pb_total, 0);
    hle_atomic_set(&g_pa.pb_next, 0);
}

/* ---- the prebuild --------------------------------------------------------------- */

static void *prebuild_worker(void *opaque)
{
    t_worker = true;
    uint32_t n = hle_atomic_read(&g_pa.pb_total);
    for (;;) {
        uint32_t i = __atomic_fetch_add(&g_pa.pb_next, 1, __ATOMIC_SEQ_CST);
        if (i >= n) {
            break;
        }
        RecPipe *r = &g_pa.list[i];
        const Prog *p = r->vsh ? prog_find(r->vsh) : NULL;
        /* from the caches when they hold it, else compiled (only those make
         * the pipeline cache worth writing again, vk/pcache.c) */
        r->r = g_pa.build(r->key, p ? p->tok : NULL, p ? p->nslots : 0, true, &r->pipe);
        if (r->r == HLE_PB_COMPILE) {
            r->r = g_pa.build(r->key, p ? p->tok : NULL, p ? p->nslots : 0, false, &r->pipe);
        }
        hle_atomic_inc(&g_pa.pb_done);
    }
    return NULL;
}

void hle_pipe_prebuild(uint32_t max, void (*add)(uint64_t hash, VkPipeline p))
{
    if (!g_pa.prebuild || !g_pa.path || !g_pa.nlist) {
        return;
    }
    uint32_t n = MIN(g_pa.nlist, max);
    int64_t t0 = g_get_monotonic_time();
    hle_atomic_set(&g_pa.pb_next, 0);
    hle_atomic_set(&g_pa.pb_done, 0);
    hle_atomic_set(&g_pa.pb_total, n);
    HleThread th[HLE_BUILD_THREADS_MAX];
    unsigned nth = MIN(hle_pipe_build_threads(false, 2), n);
    for (unsigned i = 0; i < nth; i++) {
        hle_thread_create(&th[i], "hle.prebuild", prebuild_worker, NULL, HLE_THREAD_JOINABLE);
    }
    for (unsigned i = 0; i < nth; i++) {
        hle_thread_join(&th[i]);
    }
    unsigned ok = 0, failed = 0;
    for (uint32_t i = 0; i < n; i++) {
        RecPipe *r = &g_pa.list[i];
        if (r->r == HLE_PB_OK && r->pipe) {
            add(r->hash, r->pipe);
            ok++;
        } else {
            failed++;
        }
    }
    hle_log("xbased-hle-pipe", "prebuild: %u of %u recorded pipelines in %.0f ms on %u threads "
            "(%u failed)", ok, g_pa.nlist, (g_get_monotonic_time() - t0) / 1000.0, nth, failed);
    hle_atomic_set(&g_pa.pb_total, 0);
    hle_atomic_set(&g_pa.pb_done, 0);
}

