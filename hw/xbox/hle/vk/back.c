/*
 * xbased HLE GPU — render thread: consumes the command ring, records clears
 * into lazily opened dynamic-rendering passes, submits at FENCE/SWAP/KICK/
 * READBACK with the front end's timeline value.
 */
#include "hw/xbox/hle/base.h"
#include "native/core/core.h"
#include "native/core/devenv.h"
#include "native/core/props.h"
#include "native/core/waitline.h"

#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/prop.h"
#include "hw/xbox/hle/tex/xdk.h"
#include "hw/xbox/hle/tex/xdk_res.h"
#include "hw/xbox/hle/front/fe.h"
#include "hw/xbox/hle/mem/barrier.h"
#include "hw/xbox/hle/mem/guestmem.h"
#include "hw/xbox/hle/shader/glsl_compile.h"
#include "hw/xbox/hle/vk/back_int.h"
#include "hw/xbox/hle/vk/batch.h"
#include "hw/xbox/hle/vk/pcache.h"
#include "hw/xbox/hle/vk/pipeasync.h"
#include "hw/xbox/hle/hitch.h"
#include "hw/xbox/hle/prof.h"
#include "hw/xbox/hle/vk/display.h"
#include "hw/xbox/hle/vk/guest_ram.h"
#include "hw/xbox/hle/vk/quirks.h"
#include "hw/xbox/hle/vk/swapchain.h"
#include "hw/xbox/hle/vk/zcheck.h"
#include "native/core/debugopts.h"

#define T (g_hvk.t)

typedef struct HleFrame {
    VkCommandPool pool;
    VkCommandBuffer cb;
    uint64_t value;
} HleFrame;

static struct {
    bool running;
    HleThread thread;
    HleEvent kick;
    int sleeping;                       /* the render thread is about to wait on kick (atomic) */
    HleFrame fr[HLE_FRAMES];
    unsigned cur;
    bool recording;
    uint32_t rt, ds;
    bool pass_open;
    uint64_t zeq_wgen;          /* the depth buffer's wgen at the open pass's last
                                   depth read barrier (hle_draw_zeq); 0 none yet */
    /* the open pass renders the target in its feedback loop layout (pass_loop);
     * something was drawn or cleared in it (pass_used); the next pass opened
     * for a draw sampling its target (want_loop: hle_draw_loop_begin) */
    bool pass_loop, pass_used, want_loop;
    bool pend_clear;
    uint32_t pend_flags, pend_s;
    VkClearColorValue pend_color;
    float pend_z;
    HleCmdViewport vp;
    uint32_t present_id;
    bool warned_partial;
    HleBackStats st;
    /* runs (hle_back_start, hle_back_run_stop / _end) */
    int init_err;                       /* a failed hle_back_init's answer, kept (the host's) */
    bool title_on;                      /* the run's title set up (hle_back_start) */
    HleSem ended;                       /* a run's end handled (HLE_OP_RUN_END) */
} g_back;

/* ---- visibility tests (occlusion queries) --------------------------------------
 * A test's draws are counted by one occlusion query per render pass they fall
 * in (a query may not span passes); at VIS_END the test's queries are parked
 * until the submission closing the recording completes, then summed and
 * published by index for GetVisibilityTestResult (front end), and written
 * to the guest's report when it has one (push-buffer mode's tests have only
 * that: HLE_VIS_NO_INDEX). */
/* The pool's entries, a ring. A slot is reset from the host as it is taken, which the query it
 * held last must be done with first (VUID-vkResetQueryPool-firstQuery-02741): it is taken again
 * only once that query's submission has completed and been read (vis_draw). Fable makes ~300
 * queries a frame; with 4096 slots the ring came round every 13 frames and nothing checked
 * what it came round to. */
#define VIS_SLOTS      32768
#define VIS_BLOCK      1024                     /* slots a recording resets at its start */
#define VIS_INDICES    HLE_VIS_INDICES
#define VIS_MAX_PARTS  16
#define VIS_PENDING    1024

static struct {
    VkQueryPool pool;
    uint32_t next;                              /* ring position */
    uint32_t rec_first;                         /* ... of the open recording's first query */
    uint64_t *slot_after;                       /* per slot: the submission its last query went
                                                   with (HLE_SURF_PARKED: the open recording's;
                                                   0: none yet) */
    uint64_t reaped;                            /* the completed value vis_reap last read up to */
    uint32_t blk_first, blk_n;                  /* the slots the open recording reset at its start */
    uint64_t ring_lost;                         /* parts not counted */
    uint32_t late;                              /* queries waited for (vis_count) */
    bool active;                                /* a test is open */
    int32_t in_pass;                            /* its query in the open pass, -1 none */
    uint32_t parts[VIS_MAX_PARTS], nparts;
    struct {
        uint32_t index, div, nparts, parts[VIS_MAX_PARTS];
        uint32_t report;                        /* guest PA of the device's report, 0 none */
        uint64_t after;                         /* HLE_SURF_PARKED until submitted */
        uint64_t expect;                        /* the value its poller waits for */
    } pend[VIS_PENDING];
    uint32_t npend;
    uint64_t lost;
} g_vis = { .in_pass = -1 };
static struct {
    int all;                                    /* -1: environment not read yet */
    int nlog;                                   /* results still to log */
    bool off;                                   /* no GPU queries (debug.xbased.visoff) */
} g_vis_dbg = { -1, 0 };

static bool vis_init(void)
{
    if (g_vis.pool) {
        return true;
    }
    if (!g_hvk.caps.host_query_reset) {
        return false;
    }
    VkQueryPoolCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                 .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = VIS_SLOTS };
    if (T.vkCreateQueryPool(g_hvk.dev, &qi, NULL, &g_vis.pool) != VK_SUCCESS) {
        g_vis.pool = VK_NULL_HANDLE;
        return false;
    }
    T.vkResetQueryPool(g_hvk.dev, g_vis.pool, 0, VIS_SLOTS);
    if (!g_vis.slot_after) {
        g_vis.slot_after = g_new0(uint64_t, VIS_SLOTS);
    }
    return true;
}

static void vis_reap(uint64_t completed);

/* A recording begins (outside any pass): the slots its tests will take from here are reset in
 * it, the GPU running the reset before their queries. Only free ones (vis_draw's rule); a test
 * past them resets its slot from the host. */
static void vis_rec_begin(VkCommandBuffer cb)
{
    g_vis.blk_first = g_vis.next;
    g_vis.blk_n = 0;
    if (!g_vis.pool) {
        return;
    }
    vis_reap(hle_tl_completed());
    uint32_t n = 0;
    while (n < VIS_BLOCK) {
        const uint64_t last = g_vis.slot_after[(g_vis.next + n) % VIS_SLOTS];
        if (last == HLE_SURF_PARKED || last > g_vis.reaped) {
            break;
        }
        n++;
    }
    if (!n) {
        return;
    }
    const uint32_t first = g_vis.next % VIS_SLOTS, a = MIN(n, VIS_SLOTS - first);
    T.vkCmdResetQueryPool(cb, g_vis.pool, first, a);
    if (n > a) {
        T.vkCmdResetQueryPool(cb, g_vis.pool, 0, n - a);
    }
    g_vis.blk_n = n;
}

/* A draw inside the open pass while a test is open: its query starts. */
bool hle_back_vis_open(void)
{
    return g_vis.active;
}

static void vis_draw(VkCommandBuffer cb)
{
    if (!g_vis.active || g_vis.in_pass >= 0 || g_vis.nparts >= VIS_MAX_PARTS ||
        g_vis_dbg.off || !vis_init()) {
        return;
    }
    const uint32_t slot = g_vis.next % VIS_SLOTS;
    const uint64_t last = g_vis.slot_after[slot];
    if (g_vis.next - g_vis.blk_first < g_vis.blk_n) {
        /* one the recording reset at its start (free then, and reset before this query) */
        g_vis.next++;
        g_vis.slot_after[slot] = HLE_SURF_PARKED;
        T.vkCmdBeginQuery(cb, g_vis.pool, slot,
                          g_hvk.caps.occl_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
        g_vis.in_pass = (int32_t)slot;
        return;
    }
    if (last == HLE_SURF_PARKED) {
        /* the ring came round inside one recording: no slot for this pass's part */
        if (g_vis.ring_lost++ == 0) {
            hle_log("xbased-hle-back", "vis: over %u queries in one submission, a test's draws "
                    "not counted", VIS_SLOTS);
        }
        return;
    }
    if (last) {
        /* a slot used before: its query run by the GPU, and read, before it is reset */
        if (last > hle_tl_completed()) {
            hle_tl_wait(last);
        }
        if (last > g_vis.reaped) {
            vis_reap(hle_tl_completed());
        }
    }
    g_vis.next++;
    g_vis.slot_after[slot] = HLE_SURF_PARKED;
    T.vkResetQueryPool(g_hvk.dev, g_vis.pool, slot, 1);
    T.vkCmdBeginQuery(cb, g_vis.pool, slot,
                      g_hvk.caps.occl_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    g_vis.in_pass = (int32_t)slot;
}

/* Before the pass ends (close_pass, VIS_END): the pass's query ends. */
static void vis_pass_end(VkCommandBuffer cb)
{
    if (g_vis.in_pass >= 0) {
        T.vkCmdEndQuery(cb, g_vis.pool, (uint32_t)g_vis.in_pass);
        g_vis.parts[g_vis.nparts++] = (uint32_t)g_vis.in_pass;
        g_vis.in_pass = -1;
    }
}

/* The guest's report for a finished test, as GET_REPORT writes it: time
 * stamp, count, then status 0 (LTCG titles poll the status word). */
static void vis_report(uint32_t pa, uint32_t count)
{
    uint8_t *p = pa ? hle_pa_ptr(pa, 16) : NULL;
    if (p) {
        hle_stl_le(p, (uint32_t)HLE_VIS_TIMESTAMP);
        hle_stl_le(p + 4, (uint32_t)(HLE_VIS_TIMESTAMP >> 32));
        hle_stl_le(p + 8, count);
        hle_smp_wmb();
        hle_atomic_set((uint32_t *)(p + 12), 0);
        hle_barrier_report_written(pa);     /* a guest read waiting for it goes on */
    }
}

static void vis_reap(uint64_t completed);

static void cmd_vis_end(const HleCmdVis *c)
{
    if (g_back.pass_open) {
        vis_pass_end(g_back.fr[g_back.cur].cb);
    }
    g_vis.active = false;
    if (c->index >= VIS_INDICES && !c->report) {
        return;                                 /* HLE_VIS_NO_INDEX has a report */
    }
    if (g_vis.npend >= VIS_PENDING) {
        vis_reap(hle_tl_completed());           /* the ring loop reaps only once it drains */
    }
    if (g_vis.npend >= VIS_PENDING) {
        if (g_vis.lost++ == 0) {
            hle_log("xbased-hle-back", "vis: %u tests pending, index %u reported occluded",
                    g_vis.npend, c->index);
        }
        g_vis.nparts = 0;
        vis_report(c->report, 0);
        return;
    }
    typeof(g_vis.pend[0]) *p = &g_vis.pend[g_vis.npend++];
    p->index = c->index;
    HleVkSurf *vrt = hle_surf_get(g_back.rt);
    uint32_t vsc = vrt ? vrt->scale : g_hle_rscale;
    /* the console's samples: an antialiased target's 2 or 4 a pixel, as
     * many as it has of its own (Juiced lets the sun glare only near the
     * 1024 its 16 pixel point covers in 2 x 2, #547) */
    p->div = vsc * vsc;
    p->report = c->report;
    p->expect = c->expect;
    p->nparts = g_vis.nparts;
    memcpy(p->parts, g_vis.parts, sizeof(p->parts));
    /* parked until the next submission, also without an open recording:
     * the front end waits for the value after its last one (and kicks once
     * for it); the last submitted value is older (Halo ends tests with
     * nothing recorded and polled forever) */
    p->after = HLE_SURF_PARKED;
    g_vis.nparts = 0;
}

static void vis_stamp(uint64_t value)
{
    for (; g_vis.slot_after && g_vis.rec_first != g_vis.next; g_vis.rec_first++) {
        g_vis.slot_after[g_vis.rec_first % VIS_SLOTS] = value;
    }
    for (uint32_t i = 0; i < g_vis.npend; i++) {
        if (g_vis.pend[i].after == HLE_SURF_PARKED) {
            g_vis.pend[i].after = value;
        }
    }
}

/* A query's count, its submission done. That it is done may be known a
 * moment before its queries are there (MoltenVK: the timeline is signalled
 * as the command buffer ends, its queries come in what Metal calls after
 * it): asked again then, waiting. Counted 0 for that, Far Cry Instincts left
 * its sea's reflection undrawn for a frame, now and then (#840). */
static uint64_t vis_count(uint32_t slot)
{
    uint64_t n = 0;
    VkResult r = T.vkGetQueryPoolResults(g_hvk.dev, g_vis.pool, slot, 1, sizeof(n), &n, sizeof(n),
                                         VK_QUERY_RESULT_64_BIT);
    if (r == VK_NOT_READY) {
        if (!(g_vis.late & (g_vis.late - 1))) {
            hle_log("xbased-hle-back", "vis: a query not there yet, its submission done: waited for (%u before)",
                    g_vis.late);
        }
        g_vis.late++;
        n = 0;
        r = T.vkGetQueryPoolResults(g_hvk.dev, g_vis.pool, slot, 1, sizeof(n), &n, sizeof(n),
                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    }
    return r == VK_SUCCESS ? n : 0;
}

static void vis_reap(uint64_t completed)
{
    uint32_t j = 0;
    for (uint32_t i = 0; i < g_vis.npend; i++) {
        typeof(g_vis.pend[0]) *p = &g_vis.pend[i];
        if (p->after == HLE_SURF_PARKED || p->after > completed) {
            g_vis.pend[j++] = *p;
            continue;
        }
        uint64_t sum = 0;
        for (uint32_t k = 0; k < p->nparts; k++) {
            sum += vis_count(p->parts[k]);
        }
        uint32_t count = (uint32_t)(sum / p->div);
        {   /* debug: XBASED_HLE_VISALL=1 (or debug.xbased.visall=1, live)
             * reports every test fully visible; XBASED_HLE_VISLOG=<n> (or a new
             * debug.xbased.vislog=<n>) logs the next n results */
            if (g_vis_dbg.all < 0) {
                g_vis_dbg.all = nc_devenv("XBASED_HLE_VISALL") != NULL ||
                                nc_debug_on("visible", nc_debug_get("visible"));   /* (#794) */
                if (g_vis_dbg.all) {
                    hle_log("xbased-hle-back", "visibility tests: every one passes (debug)");
                }
                const char *e = nc_devenv("XBASED_HLE_VISLOG");
                g_vis_dbg.nlog = e ? atoi(e) : 0;
            }
            if (g_vis_dbg.nlog > 0) {
                g_vis_dbg.nlog--;
                hle_log("xbased-hle-back", "vis index %u: %u (parts %u, div %u, report %08x, "
                        "after %llu, expect %llu, completed %llu, swap %llu)",
                        p->index, count, p->nparts, p->div, p->report,
                        (unsigned long long)p->after, (unsigned long long)p->expect,
                        (unsigned long long)completed, (unsigned long long)g_back.st.swaps);
            }
            if (g_vis_dbg.all) {
                count = 640 * 480;
            }
        }
        vis_report(p->report, count);
    }
    g_vis.npend = j;
    g_vis.reaped = MAX(g_vis.reaped, completed);
}

static void on_complete(uint64_t completed)
{
    hle_hitch_gpu_done();
    hle_disp_on_complete(completed);
    /* Visibility results are published by the render thread's reap, which
     * runs when it wakes: a title polling a test with nothing else to submit
     * (PGR2 loops on GetVisibilityTestResult right after kicking; Halo sends
     * nothing more after its one kick) would otherwise poll forever once the
     * render thread went idle. */
    if (hle_atomic_read(&g_vis.npend)) {
        hle_event_set(&g_back.kick);
    }
}

/* GPU time per command buffer while the host-time profile is on (debug): a
 * begin and an end timestamp per frame slot, read when the slot comes round
 * (its submission has completed); logged once a second. */
static struct {
    VkQueryPool pool;
    bool failed, armed[HLE_FRAMES];
    uint64_t ns, n, max_ns;
    int64_t last_log;
} g_gput;
/* the frame-rate counter's full level (hle_back_gpu_time_watch): the same
 * timestamps on, the GPU's time on them summed for it (ns, any thread's to
 * read), a part overlapping the one before once (end: its last timestamp) */
static bool g_gput_watch;
static uint64_t g_gput_total, g_gput_end;

static void gput_collect(unsigned slot)
{
    if (!g_gput.armed[slot]) {
        return;
    }
    g_gput.armed[slot] = false;
    uint64_t t[2];
    if (T.vkGetQueryPoolResults(g_hvk.dev, g_gput.pool, 2 * slot, 2, sizeof(t), t,
                                sizeof(t[0]), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
        t[1] >= t[0]) {
        uint64_t ns = (uint64_t)((double)(t[1] - t[0]) * g_hvk.props.limits.timestampPeriod);
        g_gput.ns += ns;
        g_gput.n++;
        g_gput.max_ns = MAX(g_gput.max_ns, ns);
        const uint64_t from = MAX(t[0], g_gput_end);
        if (t[1] > from) {
            __atomic_add_fetch(&g_gput_total,
                               (uint64_t)((double)(t[1] - from) * g_hvk.props.limits.timestampPeriod),
                               __ATOMIC_RELAXED);
        }
        g_gput_end = MAX(g_gput_end, t[1]);
    }
    if (!g_hle_prof_on) {
        return;
    }
    int64_t now = hle_now_ns();
    if (now - g_gput.last_log >= 1000000000) {
        if (g_gput.last_log && g_gput.n) {
            hle_log("xbased-hle-prof", "gpu=%.1fms/s cbs=%llu avg=%.2fms max=%.2fms",
                    g_gput.ns / 1e6, (unsigned long long)g_gput.n,
                    g_gput.ns / 1e6 / g_gput.n, g_gput.max_ns / 1e6);
        }
        g_gput.ns = g_gput.n = g_gput.max_ns = 0;
        g_gput.last_log = now;
    }
}

static void gput_begin(VkCommandBuffer cb, unsigned slot)
{
    if (!(g_hle_prof_on || __atomic_load_n(&g_gput_watch, __ATOMIC_RELAXED)) || g_gput.failed ||
        hle_quirk(HLE_QUIRK_NO_TIMESTAMPS)) {
        return;
    }
    if (!g_gput.pool) {
        /* (a queue without timestamps: no GPU time) */
        VkQueueFamilyProperties qf[16];
        uint32_t nq = 16;
        vkGetPhysicalDeviceQueueFamilyProperties(g_hvk.phys, &nq, qf);
        if (g_hvk.qfam >= nq || !qf[g_hvk.qfam].timestampValidBits) {
            g_gput.failed = true;
            return;
        }
        VkQueryPoolCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                     .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                     .queryCount = 2 * HLE_FRAMES };
        if (T.vkCreateQueryPool(g_hvk.dev, &qi, NULL, &g_gput.pool) != VK_SUCCESS) {
            g_gput.pool = VK_NULL_HANDLE;
            g_gput.failed = true;
            return;
        }
    }
    T.vkCmdResetQueryPool(cb, g_gput.pool, 2 * slot, 2);
    T.vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_gput.pool, 2 * slot);
    g_gput.armed[slot] = true;
}

void hle_back_gpu_time_watch(bool on)
{
    __atomic_store_n(&g_gput_watch, on, __ATOMIC_RELAXED);
}

bool hle_back_gpu_time(uint64_t *ns)
{
    *ns = __atomic_load_n(&g_gput_total, __ATOMIC_RELAXED);
    /* (timestamps that never resolve, quirks.h: none to give) */
    return hle_vk_ready() && !g_gput.failed && !hle_quirk(HLE_QUIRK_NO_TIMESTAMPS);
}

const char *hle_back_gpu_name(void)
{
    return hle_vk_ready() ? g_hvk.props.deviceName : "";
}

static void gput_end(VkCommandBuffer cb, unsigned slot)
{
    if (g_gput.armed[slot]) {
        T.vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_gput.pool,
                              2 * slot + 1);
    }
}

/* Why a pass ended (close_pass_why; the pass profile logs them). */
enum { PE_OTHER, PE_SUBMIT, PE_SETRT, PE_TEX, PE_PREP, PE_LREAD, PE_SWAP, PE_COPY, PE_LOOP, PE_N };
static const char *const k_pe_names[PE_N] = { "other", "submit", "target", "upload",
                                              "sampled target", "local read", "swap", "copy",
                                              "feedback loop" };
static uint64_t g_pe[PE_N];

/* GPU time per render pass while the profile is on (debug): bottom-of-pipe
 * timestamps before and after each pass (the earlier work done, then this
 * pass), read when the slot comes round, summed by the pass's place in its
 * frame and logged once a second with what the passes held. */
#define PT_MAX 48
typedef struct PtPass {
    uint16_t ord;                       /* the pass's place in its frame */
    uint16_t w, h;
    int16_t fmt;                        /* the target's (-1: depth only) */
    uint8_t ds, clear;
    uint32_t draws, verts, fb, pipes;
} PtPass;
static struct {
    VkQueryPool pool;
    bool failed, open;
    unsigned n[HLE_FRAMES];             /* passes timed in the slot's buffer */
    PtPass pass[HLE_FRAMES][PT_MAX];
    uint16_t ord;                       /* passes so far this frame */
    uint32_t draws0, fb;                /* the open pass: at its start, fb-fetch draws */
    uint64_t verts0, pipes0;
    struct {
        double ns;
        uint64_t n, draws, verts, fb, pipes;
        PtPass last;
    } sum[PT_MAX];
    int64_t last_log;
} g_pt;

static void pt_slot_begin(VkCommandBuffer cb, unsigned slot)
{
    g_pt.n[slot] = 0;
    if (!g_hle_prof_on || g_pt.failed || hle_quirk(HLE_QUIRK_NO_TIMESTAMPS)) {
        return;
    }
    if (!g_pt.pool) {
        VkQueryPoolCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                     .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                     .queryCount = 2 * PT_MAX * HLE_FRAMES };
        if (T.vkCreateQueryPool(g_hvk.dev, &qi, NULL, &g_pt.pool) != VK_SUCCESS) {
            g_pt.pool = VK_NULL_HANDLE;
            g_pt.failed = true;
            return;
        }
    }
    T.vkCmdResetQueryPool(cb, g_pt.pool, 2 * PT_MAX * slot, 2 * PT_MAX);
}

static void pt_pass_begin(VkCommandBuffer cb, uint32_t w, uint32_t h, int fmt, bool ds,
                          uint32_t clear)
{
    unsigned slot = g_back.cur, k = g_pt.n[slot];
    g_pt.open = false;
    if (!g_hle_prof_on || !g_pt.pool || k >= PT_MAX) {
        return;
    }
    T.vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_pt.pool,
                          2 * (PT_MAX * slot + k));
    PtPass *p = &g_pt.pass[slot][k];
    *p = (PtPass){ .ord = g_pt.ord, .w = (uint16_t)w, .h = (uint16_t)h, .fmt = (int16_t)fmt,
                   .ds = ds, .clear = (uint8_t)clear };
    g_pt.draws0 = (uint32_t)g_back.st.draws;
    hle_draw_counts(&g_pt.verts0, &g_pt.pipes0);
    g_pt.fb = 0;
    g_pt.open = true;
}

static void pt_pass_end(VkCommandBuffer cb)
{
    if (!g_pt.open) {
        g_pt.ord++;
        return;
    }
    g_pt.open = false;
    unsigned slot = g_back.cur, k = g_pt.n[slot]++;
    T.vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_pt.pool,
                          2 * (PT_MAX * slot + k) + 1);
    PtPass *p = &g_pt.pass[slot][k];
    uint64_t verts, pipes;
    hle_draw_counts(&verts, &pipes);
    p->draws = (uint32_t)g_back.st.draws - g_pt.draws0;
    p->verts = (uint32_t)(verts - g_pt.verts0);
    p->pipes = (uint32_t)(pipes - g_pt.pipes0);
    p->fb = g_pt.fb;
    g_pt.ord++;
}

static void pt_collect(unsigned slot)
{
    unsigned n = g_pt.n[slot];
    uint64_t t[2 * PT_MAX];
    if (n && T.vkGetQueryPoolResults(g_hvk.dev, g_pt.pool, 2 * PT_MAX * slot, 2 * n,
                                     sizeof(t[0]) * 2 * n, t, sizeof(t[0]),
                                     VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        for (unsigned k = 0; k < n; k++) {
            const PtPass *p = &g_pt.pass[slot][k];
            if (t[2 * k + 1] < t[2 * k] || p->ord >= PT_MAX) {
                continue;
            }
            typeof(g_pt.sum[0]) *s = &g_pt.sum[p->ord];
            s->ns += (double)(t[2 * k + 1] - t[2 * k]) * g_hvk.props.limits.timestampPeriod;
            s->n++;
            s->draws += p->draws;
            s->verts += p->verts;
            s->fb += p->fb;
            s->pipes += p->pipes;
            s->last = *p;
        }
    }
    g_pt.n[slot] = 0;
    if (!g_pt.pool) {
        return;
    }
    int64_t now = hle_now_ns();
    if (now - g_pt.last_log < 1000000000) {
        return;
    }
    double secs = g_pt.last_log ? (now - g_pt.last_log) / 1e9 : 0;
    g_pt.last_log = now;
    if (secs > 0) {
        uint8_t order[PT_MAX];
        unsigned m = 0;
        for (unsigned i = 0; i < PT_MAX; i++) {
            if (g_pt.sum[i].n) {
                order[m++] = (uint8_t)i;
            }
        }
        for (unsigned i = 1; i < m; i++) {      /* by GPU time, the most first */
            for (unsigned j = i; j > 0 && g_pt.sum[order[j]].ns > g_pt.sum[order[j - 1]].ns; j--) {
                uint8_t x = order[j];
                order[j] = order[j - 1];
                order[j - 1] = x;
            }
        }
        for (unsigned i = 0; i < m && i < 16; i++) {
            const typeof(g_pt.sum[0]) *s = &g_pt.sum[order[i]];
            const PtPass *l = &s->last;
            hle_log("xbased-hle-prof", "pass #%u: %.1f ms/s (%.2f ms each, %.0f/s) %ux%u fmt %d%s%s"
                    " | draws %.0f verts %.0f fb-fetch %.0f pipelines %.0f each",
                    order[i], s->ns / 1e6 / secs, s->ns / 1e6 / s->n, s->n / secs, l->w, l->h,
                    l->fmt, l->ds ? " +depth" : "", l->clear ? " cleared" : "",
                    (double)s->draws / s->n, (double)s->verts / s->n, (double)s->fb / s->n,
                    (double)s->pipes / s->n);
        }
        HLE_RUN_ARRAY(uint64_t, prev, [PE_N])
        char line[256];
        int len = snprintf(line, sizeof(line), "passes ended per s, by why:");
        for (unsigned i = 0; i < PE_N && len > 0 && (size_t)len < sizeof(line); i++) {
            if (g_pe[i] != prev[i]) {
                len += snprintf(line + len, sizeof(line) - (size_t)len, " %s %.0f", k_pe_names[i],
                                (g_pe[i] - prev[i]) / secs);
            }
        }
        memcpy(prev, g_pe, sizeof(prev));
        hle_log("xbased-hle-prof", "%s", line);
    }
    memset(g_pt.sum, 0, sizeof(g_pt.sum));
}

static VkCommandBuffer cb_get(void)
{
    HleFrame *f = &g_back.fr[g_back.cur];
    if (!g_back.recording) {
        if (f->value > hle_tl_completed()) {
            hle_tl_wait(f->value);
        }
        gput_collect(g_back.cur);
        pt_collect(g_back.cur);
        T.vkResetCommandPool(g_hvk.dev, f->pool, 0);
        VkCommandBufferBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        T.vkBeginCommandBuffer(f->cb, &bi);
        hle_batch_slot(g_back.cur);     /* this slot's indices: its last use has completed */
        hle_draw_slot(g_back.cur);      /* and its push blocks and fbfetch sets */
        {   /* Earlier submissions' writes before this one's commands: a frame
             * split by a kick resumes its pass here and loads the attachments
             * the last submission stored. Submission order orders execution,
             * not memory. */
            VkMemoryBarrier2 mb = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                .srcAccessMask = hle_any_write(),
                .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                .dstAccessMask = hle_any_read() | hle_any_write() };
            VkDependencyInfo di = {
                .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .memoryBarrierCount = 1, .pMemoryBarriers = &mb };
            T.vkCmdPipelineBarrier2(f->cb, &di);
        }
        hle_draw_rec_begin(f->cb);
        hle_draw_state_lost();
        gput_begin(f->cb, g_back.cur);
        pt_slot_begin(f->cb, g_back.cur);
        vis_rec_begin(f->cb);
        g_back.recording = true;
        hle_surf_rec_begin();
    }
    return f->cb;
}

/* The current target's clear value: an 8-bit (B8) target keeps blue, the
 * NV2A channel it stores (the shaders write .bgra to it as well). */
static VkClearColorValue color_of(uint32_t argb)
{
    float r = ((argb >> 16) & 0xFF) / 255.0f, b = (argb & 0xFF) / 255.0f;
    HleVkSurf *rt = hle_surf_get(g_back.rt);
    bool bgra = rt && hle_surf_out_bgra(rt->fmt);
    VkClearColorValue c = { .float32 = { bgra ? b : r, ((argb >> 8) & 0xFF) / 255.0f,
                                         bgra ? r : b, (argb >> 24) / 255.0f } };
    return c;
}

/* Work recorded between draws other than their state (pass boundaries,
 * clears, uploads, queries, swaps): two draws with one in between can't be
 * one (the draw merge count, hle_draw_ff_diag). */
uint64_t hle_back_breaks;

/* lrz_off: the pass's first draw runs without the driver's LRZ
 * (hle_draw_lrz_off; true when not known) */
static bool open_pass(bool lrz_off)
{
    hle_back_breaks++;
    HleVkSurf *rt = hle_surf_get(g_back.rt), *ds = hle_surf_get(g_back.ds);
    if (rt && !hle_surf_ensure(rt)) {
        rt = NULL;
    }
    if (ds && rt && rt->d.parent && !ds->d.parent && !ds->d.native && ds->scale < rt->scale) {
        ds = hle_surf_rescaled(ds, rt->scale);  /* a cube face's, a texture level's: at its scale */
    }
    if (ds && !hle_surf_ensure(ds)) {
        ds = NULL;
    }
    if (!rt && !ds) {
        g_back.pend_clear = false;
        return false;
    }
    VkCommandBuffer cb = cb_get();
    uint32_t pf = g_back.pend_clear ? g_back.pend_flags : 0;
    VkRenderingAttachmentInfo ca = { .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingAttachmentInfo da = ca, sa = ca;
    uint32_t w = rt ? rt->w : ds->w, h = rt ? rt->h : ds->h;
    if (rt) {
        /* nothing written yet and no clear: zeros, not the image's undefined
         * contents (what an attachment compressor left; quirks.h) */
        const bool cfresh = rt->layout == VK_IMAGE_LAYOUT_UNDEFINED && !(pf & HLE_CLEAR_TARGET) &&
                            hle_quirk(HLE_QUIRK_FRESH_CLEAR);
        hle_surf_transition(cb, rt, g_back.want_loop ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT :
                                    rt->local_read ? VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR
                                                   : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        hle_surf_written(rt);           /* HLE_OP_ZWRITE compares it with a depth buffer's */
        ca.imageView = rt->view;
        ca.imageLayout = rt->layout;    /* GENERAL for texture levels / faces */
        ca.loadOp = (pf & HLE_CLEAR_TARGET) || cfresh ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                                      : VK_ATTACHMENT_LOAD_OP_LOAD;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca.clearValue.color = cfresh ? (VkClearColorValue){ .float32 = { 0 } } : g_back.pend_color;
    }
    VkImageAspectFlags in_pass_clear = 0;   /* HLE_QUIRK_DS_SAME_LOAD */
    bool stencil = ds && (ds->aspect & VK_IMAGE_ASPECT_STENCIL_BIT);
    if (ds) {
        w = MIN(w, ds->w);
        h = MIN(h, ds->h);
        /* A depth buffer's first pass with nothing written to it yet starts
         * at the far end (stencil 0), not the image's undefined contents:
         * what the title clears or draws lands over that, the rest reads as
         * nothing in front. PGR2 clears its 1024-wide car shadow map 996
         * texels wide; the columns past it read 0 here, closer than the road,
         * and a bar of shadow crossed the road beside the car (D3D mode's
         * Clear covers the whole surface). */
        const bool fresh = ds->layout == VK_IMAGE_LAYOUT_UNDEFINED;
        const uint32_t title_pf = pf;       /* the title's clears: they write it */
        if (fresh) {
            if (!(pf & HLE_CLEAR_ZBUFFER)) {
                g_back.pend_z = 1.0f;
            }
            if (!(pf & HLE_CLEAR_STENCIL)) {
                g_back.pend_s = 0;
            }
            pf |= HLE_CLEAR_ZBUFFER | (stencil ? HLE_CLEAR_STENCIL : 0);
        }
        hle_surf_transition(cb, ds, ds->local_read ? VK_IMAGE_LAYOUT_RENDERING_LOCAL_READ_KHR
                                                   : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        /* A pass clearing depth that opens on a draw without LRZ: an empty
         * pass of one pixel clears it first, and its end stores the driver's
         * cleared LRZ state, which the pass falls back to (quirks.h). */
        if ((pf & HLE_CLEAR_ZBUFFER) && lrz_off && hle_quirk(HLE_QUIRK_LRZ_CLEAR)) {
            VkRenderingAttachmentInfo za = {
                .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = ds->view,
                .imageLayout = ds->layout, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
                .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                .clearValue.depthStencil.depth = g_back.pend_z };
            VkRenderingInfo zi = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                                   .renderArea = { { 0, 0 }, { 1, 1 } }, .layerCount = 1,
                                   .pDepthAttachment = &za };
            T.vkCmdBeginRendering(cb, &zi);
            T.vkCmdEndRendering(cb);
            hle_img_barrier(cb, ds->img, ds->aspect, ds->layout, ds->layout);
        }
        if (title_pf & (HLE_CLEAR_ZBUFFER | HLE_CLEAR_STENCIL)) {
            hle_surf_written(ds);       /* else its draws say (draw.c), when they write it */
        }
        da.imageView = ds->view;
        da.imageLayout = ds->layout;
        da.loadOp = (pf & HLE_CLEAR_ZBUFFER) ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                             : VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        da.clearValue.depthStencil.depth = g_back.pend_z;
        da.clearValue.depthStencil.stencil = g_back.pend_s;
        sa = da;
        sa.loadOp = (pf & HLE_CLEAR_STENCIL) ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                             : VK_ATTACHMENT_LOAD_OP_LOAD;
        if (stencil && da.loadOp != sa.loadOp && hle_quirk(HLE_QUIRK_DS_SAME_LOAD)) {
            /* both loaded, the cleared aspect cleared once the pass begins */
            in_pass_clear = da.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                                     : VK_IMAGE_ASPECT_STENCIL_BIT;
            da.loadOp = sa.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        }
    }
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = { { 0, 0 }, { w, h } }, .layerCount = 1,
        .colorAttachmentCount = rt ? 1 : 0, .pColorAttachments = rt ? &ca : NULL,
        .pDepthAttachment = ds ? &da : NULL, .pStencilAttachment = stencil ? &sa : NULL };
    pt_pass_begin(cb, w, h, rt ? (int)rt->fmt : -1, ds != NULL, pf);
    T.vkCmdBeginRendering(cb, &ri);
    if (hle_quirk(HLE_QUIRK_DEPTH_AFTER_PASS)) {
        hle_draw_depth_lost();
    }
    if (in_pass_clear) {
        VkClearAttachment za = { .aspectMask = in_pass_clear,
                                 .clearValue.depthStencil = { g_back.pend_z, g_back.pend_s } };
        VkClearRect zr = { .rect = ri.renderArea, .baseArrayLayer = 0, .layerCount = 1 };
        T.vkCmdClearAttachments(cb, 1, &za, 1, &zr);
        hle_draw_set0_lost();
    }
    g_back.pass_open = true;
    g_back.zeq_wgen = 0;
    g_back.pass_loop = rt && g_back.want_loop && rt->layout == VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
    g_back.pass_used = false;
    g_back.pend_clear = false;
    return true;
}

static const char *surf_desc(uint32_t id, char *buf, size_t cap)
{
    HleVkSurf *s = hle_surf_get(id);
    if (!s) {
        snprintf(buf, cap, "%u: none", id);
    } else {
        snprintf(buf, cap, "%u: %ux%u fmt %d aspect %x parent %u img %d", id, s->d.w, s->d.h,
                 (int)s->fmt, (unsigned)s->aspect, s->d.parent, s->img != VK_NULL_HANDLE);
    }
    return buf;
}

/* A draw no pass could take (neither the target nor the depth buffer has an
 * image): dropped, counted, the first ones and then powers of two logged. */
static void draw_nopass(void)
{
    uint64_t n = ++g_back.st.nopass;
    if (n <= 8 || !(n & (n - 1))) {
        char a[96], b[96];
        hle_log("xbased-hle-back", "draw #%llu without a pass: rt %s, ds %s",
                (unsigned long long)n, surf_desc(g_back.rt, a, sizeof(a)),
                surf_desc(g_back.ds, b, sizeof(b)));
    }
}

static void close_pass_why(unsigned why)
{
    hle_back_breaks++;
    if (!g_back.pass_open && g_back.pend_clear) {
        open_pass(false);                     /* clear-only pass: loadOp=CLEAR */
    }
    if (g_back.pass_open) {
        vis_pass_end(g_back.fr[g_back.cur].cb);
        T.vkCmdEndRendering(g_back.fr[g_back.cur].cb);
        pt_pass_end(g_back.fr[g_back.cur].cb);
        g_back.pass_open = false;
        g_pe[why]++;
    }
}
#define close_pass() close_pass_why(PE_OTHER)

/* Fence and kick boundaries close the recording lazily: back-to-back ones
 * (Riddick kicks for every visibility result it polls) share one submit,
 * made when the ring runs dry, after 16 of them or once the first has waited
 * HLE_PEND_NS (checked as commands are dispatched, render_thread). Its
 * timeline value is the latest, which completes the earlier ones too. A lone
 * fence must not wait for the next one: Blinx inserts one a frame and blocks
 * on it a frame later, so a fence held back until the ring ran dry put the
 * guest, the recording and the GPU in series. */
#define HLE_PEND_NS 1000000
static struct {
    uint64_t value;
    unsigned n;
    int64_t since;
    /* a guest blocked on the timeline (hle_back_urgent): a pending boundary
     * goes out at once, not after the ring has stayed dry (ring_wait_brief).
     * Conker's level loads fence and block ~2100 times in a row: the brief
     * wait cost each round trip 200 us. */
    int urgent;
} g_pend;
/* debug, live: debug.xbased.pendus (the age in us; empty: HLE_PEND_NS) and
 * debug.xbased.dryhold=1 (a dry ring keeps boundaries until they age or a
 * waiter hurries them: fewer submits, each of which ends the open pass) */
static int64_t g_pend_ns = HLE_PEND_NS;
static bool g_dry_hold;

static void submit(uint64_t value);

static void pend_flush(void)
{
    hle_atomic_set(&g_pend.urgent, 0);
    if (g_pend.n) {
        g_pend.n = 0;
        submit(g_pend.value);
    }
}

static void pend_boundary(uint64_t value)
{
    int64_t now = hle_now_ns();
    if (!g_pend.n) {
        g_pend.since = now;
    }
    g_pend.value = value;
    if (++g_pend.n >= 16 || now - g_pend.since >= g_pend_ns ||
        hle_atomic_read(&g_pend.urgent)) {
        pend_flush();
    }
}

/* between commands: a boundary waiting longer than HLE_PEND_NS, or one a
 * progress waiter hurries (or made urgent), is submitted */
static inline void pend_age_check(void)
{
    if (unlikely(g_pend.n) && (hle_now_ns() - g_pend.since >= g_pend_ns ||
                               hle_atomic_read(&g_pend.urgent))) {
        pend_flush();
    }
}

static void submit(uint64_t value)
{
    if (g_pend.n && value >= g_pend.value) {
        g_pend.n = 0;                   /* this submit signals past them */
    }
    close_pass_why(PE_SUBMIT);
    HleFrame *f = &g_back.fr[g_back.cur];
    VkCommandBufferSubmitInfo cbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = f->cb };
    VkSemaphoreSubmitInfo sig = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = hle_tl_sem(),
        .value = value, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT };
    bool has_cb = g_back.recording;
    if (has_cb) {
        gput_end(f->cb, g_back.cur);
        T.vkEndCommandBuffer(f->cb);
    }
    VkSubmitInfo2 si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .commandBufferInfoCount = has_cb ? 1 : 0, .pCommandBufferInfos = &cbi,
        .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &sig };
    int64_t ts = hle_prof_begin();
    uint32_t pa = hle_hitch_enter(HLE_ACT_SUBMIT);
    hle_vk_queue_lock();
    VkResult r = T.vkQueueSubmit2(g_hvk.queue, 1, &si, VK_NULL_HANDLE);
    hle_vk_queue_unlock();
    hle_hitch_leave(pa);
    hle_prof_end(HLE_PROF_SUBMIT, ts);
    if (r != VK_SUCCESS) {
        /* value would never signal: every wait for it would hang */
        hle_vk_lose(r, "vkQueueSubmit2");
    }
    if (has_cb) {
        f->value = value;
        g_back.cur = (g_back.cur + 1) % HLE_FRAMES;
        g_back.recording = false;
        hle_surf_rec_end();
    }
    hle_surf_stamp_parked(value);       /* parked destroys wait for this submit */
    vis_stamp(value);
    hle_draw_tex_stamp(value);
    hle_tl_signaled(value);
    g_back.st.submits++;
}

/* Ends and submits the open recording without a timeline value (values stay
 * owned by the front end), then waits for the queue. Used before destroying
 * images the recording may reference (DEVICE_RESET/DESTROY). */
static void flush_idle(void)
{
    close_pass();
    if (g_back.recording) {
        HleFrame *f = &g_back.fr[g_back.cur];
        gput_end(f->cb, g_back.cur);
        T.vkEndCommandBuffer(f->cb);
        VkCommandBufferSubmitInfo cbi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = f->cb };
        VkSubmitInfo2 si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
            .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbi };
        int64_t ts = hle_prof_begin();
        uint32_t pa = hle_hitch_enter(HLE_ACT_SUBMIT);
        hle_vk_queue_lock();
        VkResult r = T.vkQueueSubmit2(g_hvk.queue, 1, &si, VK_NULL_HANDLE);
        hle_vk_queue_unlock();
        hle_hitch_leave(pa);
        hle_prof_end(HLE_PROF_SUBMIT, ts);
        if (r != VK_SUCCESS) {
            hle_vk_lose(r, "vkQueueSubmit2 (flush)");
        }
        f->value = 0;                   /* queue idle below: nothing to wait for */
        g_back.cur = (g_back.cur + 1) % HLE_FRAMES;
        g_back.recording = false;
        hle_surf_rec_end();
    }
    uint32_t pa = hle_hitch_enter(HLE_ACT_GPU);
    hle_vk_idle(0, "the queue's end (flush)");
    hle_hitch_leave(pa);
}

uint32_t g_hle_rscale = 1;

static void cmd_device(const HleCmdDevice *c, bool reset)
{
    uint32_t scale = MIN(MAX(hle_host_render_scale(), 1), 8);
    /* A Reset replaces only the device's surfaces (the front end destroys the
     * old ones by OBJ_DESTROY): the title's own render targets and textures
     * keep their images. A new scale resizes every image. */
    if (reset || scale != g_hle_rscale) {
        flush_idle();
    }
    if (scale != g_hle_rscale) {
        hle_surf_destroy_all();
    }
    g_hle_rscale = scale;
    g_back.present_id = c->present_id;
    hle_disp_init(c->disp_w * scale, c->disp_h * scale);
    hle_log("xbased-hle-back", "DEVICE_%s %ux%u present=%u scale=%u",
            reset ? "RESET" : "CREATE", c->disp_w, c->disp_h, c->present_id,
            scale);
}

/* ---- debug: render-target dump (debug.xbased.rtdump) ---------------------- */

/* A new value of the property debug.xbased.rtdump dumps the next frame: every
 * colour target bound in it and the presented surface, as raw texels in
 * <base>/hle_shadow/rt_<swap>_<id>_<w>x<h>_f<VkFormat>_b<bytes>.raw, copied at
 * the swap (so each holds what the frame left in it). Each target is also
 * copied when the frame moves off it (rt_<swap>_s<k>_<id>_...: the k-th such
 * snapshot): offscreen passes over memory the frame reuses later (Forza's
 * minimap and glow chain in the back buffer) keep their own result. A value
 * with "+id,id..." in it also dumps those surfaces (textures the frame samples,
 * by the ids of the draw log's tex=). */
static struct {
    bool next, active;
    uint32_t ids[32];
    unsigned n;
    uint32_t extra[8];
    unsigned nextra;
    uint64_t poll;
    VkBuffer buf;
    VkDeviceMemory mem;
    struct { uint32_t id, w, h, fmt, bytes; VkDeviceSize off; } e[33];
    unsigned ne;
    struct { uint32_t id, w, h, fmt, bytes; VkBuffer buf; VkDeviceMemory mem; } sn[48];
    unsigned nsn;
} g_rtd;

static bool rtd_surf_ok(HleVkSurf *s)
{
    return s && !s->d.parent && hle_surf_ensure(s) && s->layout != VK_IMAGE_LAYOUT_UNDEFINED &&
           s->texel_bytes;
}

/* A depth surface's file holds its depth aspect, as the image's words (D16
 * two bytes, the others four: D24 in the low 24 bits, floats as floats) */
static uint32_t rtd_bytes(const HleVkSurf *s)
{
    if (s->aspect & VK_IMAGE_ASPECT_COLOR_BIT) {
        return s->texel_bytes;
    }
    return s->fmt == VK_FORMAT_D16_UNORM ? 2u : 4u;
}

/* a host-visible buffer of size bytes */
static bool rtd_buf(VkDeviceSize size, VkBuffer *buf, VkDeviceMemory *mem)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = MAX(size, 16u),
                               .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VkMemoryRequirements mr;
    if (T.vkCreateBuffer(g_hvk.dev, &bci, NULL, buf) != VK_SUCCESS) {
        return false;
    }
    T.vkGetBufferMemoryRequirements(g_hvk.dev, *buf, &mr);
    int mt = hle_vk_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    if (mt < 0 || T.vkAllocateMemory(g_hvk.dev, &mai, NULL, mem) != VK_SUCCESS) {
        T.vkDestroyBuffer(g_hvk.dev, *buf, NULL);
        return false;
    }
    T.vkBindBufferMemory(g_hvk.dev, *buf, *mem, 0);
    return true;
}

static void rtd_copy(VkCommandBuffer cb, HleVkSurf *s, VkBuffer buf, VkDeviceSize off)
{
    hle_surf_transition(cb, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy r = { .bufferOffset = off,
                            .imageSubresource = { (s->aspect & VK_IMAGE_ASPECT_COLOR_BIT) ?
                                                  VK_IMAGE_ASPECT_COLOR_BIT :
                                                  VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                            .imageExtent = { s->w, s->h, 1 } };
    T.vkCmdCopyImageToBuffer(cb, s->img, s->general ? VK_IMAGE_LAYOUT_GENERAL : s->layout,
                             buf, 1, &r);
}

/* the target the frame moves off, as it is now (outside a render pass) */
static void rtd_snap(uint32_t id)
{
    HleVkSurf *s = hle_surf_get(id);
    if (!g_rtd.active || g_rtd.nsn >= ARRAY_SIZE(g_rtd.sn) || !rtd_surf_ok(s)) {
        return;
    }
    typeof(g_rtd.sn[0]) *e = &g_rtd.sn[g_rtd.nsn];
    if (!rtd_buf((VkDeviceSize)s->w * s->h * rtd_bytes(s), &e->buf, &e->mem)) {
        return;
    }
    e->id = id;
    e->w = s->w;
    e->h = s->h;
    e->fmt = s->fmt;
    e->bytes = rtd_bytes(s);
    rtd_copy(cb_get(), s, e->buf, 0);
    g_rtd.nsn++;
}

static void rtd_note(uint32_t id)
{
    if (!g_rtd.active || !id) {
        return;
    }
    for (unsigned i = 0; i < g_rtd.n; i++) {
        if (g_rtd.ids[i] == id) {
            return;
        }
    }
    if (g_rtd.n < ARRAY_SIZE(g_rtd.ids)) {
        g_rtd.ids[g_rtd.n++] = id;
    }
}

/* the "+id,id..." in a dump request: surfaces dumped with the frame */
static void rtd_extras(const char *v)
{
    g_rtd.nextra = 0;
    for (const char *x = strchr(v, '+'); x && g_rtd.nextra < ARRAY_SIZE(g_rtd.extra);
         x = strchr(x, ',')) {
        uint32_t id = (uint32_t)strtoul(++x, NULL, 0);
        if (id) {
            g_rtd.extra[g_rtd.nextra++] = id;
        }
    }
}

static void rtd_poll(void)
{
    if (g_back.st.swaps < g_rtd.poll) {
        return;
    }
    g_rtd.poll = g_back.st.swaps + 11;  /* odd: either frame parity */
    HLE_RUN_STATIC(HleProp, prop, {0})
    char v[NC_PROP_VALUE_MAX];
    if (hle_prop_new(&prop, "debug.xbased.rtdump", v)) {
        g_rtd.next = true;
        rtd_extras(v);
    }
}

/* debug: XBASED_HLE_RTDUMP_SWAPS=<first>[-<last>][+id,id...] dumps the frames
 * of those swaps (this count, the files' names) in each process, with those
 * surfaces: a title's start, a relaunch or a moment a property value can't
 * be timed to (it is polled every 11 swaps) */
static bool rtd_range(void)
{
    HLE_RUN_STATIC(int, on, -1)
    HLE_RUN_STATIC(uint64_t, first, 0)
    HLE_RUN_STATIC(uint64_t, last, 0)
    if (on < 0) {
        const char *e = nc_devenv("XBASED_HLE_RTDUMP_SWAPS");
        char *end = NULL;
        first = e ? strtoull(e, &end, 10) : 0;
        last = end && *end == '-' ? strtoull(end + 1, &end, 10) : first;
        on = first > 0;
        if (on) {
            rtd_extras(e);
        }
    }
    const uint64_t n = g_back.st.swaps + 1;     /* the swap that ends the frame */
    return on && n >= first && n <= last;
}

/* At the dumped frame's swap: copies its targets into a host buffer. */
static bool rtd_record(const HleCmdSwap *c)
{
    if (!g_rtd.active) {
        return false;
    }
    rtd_note(c->surf);
    close_pass();
    VkDeviceSize total = 0;
    g_rtd.ne = 0;
    g_rtd.buf = VK_NULL_HANDLE;
    for (unsigned i = 0; i < g_rtd.n; i++) {
        HleVkSurf *s = hle_surf_get(g_rtd.ids[i]);
        if (!rtd_surf_ok(s)) {
            hle_log("xbased-hle-back", "rtdump: %u skipped: %s", g_rtd.ids[i],
                    !s ? "no surface" : s->d.parent ? "a view" :
                    s->layout == VK_IMAGE_LAYOUT_UNDEFINED ? "never written" :
                    "no texel size");
            continue;
        }
        g_rtd.e[g_rtd.ne++] = (typeof(g_rtd.e[0])){ g_rtd.ids[i], s->w, s->h, s->fmt,
                                                     rtd_bytes(s), total };
        total += (VkDeviceSize)s->w * s->h * rtd_bytes(s);
    }
    if (!g_rtd.ne || !rtd_buf(total, &g_rtd.buf, &g_rtd.mem)) {
        g_rtd.ne = 0;
        g_rtd.buf = VK_NULL_HANDLE;
        return g_rtd.nsn > 0;
    }
    VkCommandBuffer cb = cb_get();
    for (unsigned i = 0; i < g_rtd.ne; i++) {
        rtd_copy(cb, hle_surf_get(g_rtd.e[i].id), g_rtd.buf, g_rtd.e[i].off);
    }
    return true;
}

static void rtd_write(uint64_t value)
{
    hle_tl_wait(value);
    g_autofree char *dir = g_strdup_printf("%shle_shadow", hle_host_base_path());
    g_mkdir_with_parents(dir, 0700);
    for (unsigned i = 0; i < g_rtd.nsn; i++) {
        typeof(g_rtd.sn[0]) *e = &g_rtd.sn[i];
        uint8_t *m = NULL;
        if (T.vkMapMemory(g_hvk.dev, e->mem, 0, VK_WHOLE_SIZE, 0, (void **)&m) == VK_SUCCESS) {
            g_autofree char *p = g_strdup_printf("%s/rt_%llu_s%02u_%u_%ux%u_f%u_b%u.raw", dir,
                                                 (unsigned long long)g_back.st.swaps, i, e->id,
                                                 e->w, e->h, e->fmt, e->bytes);
            g_file_set_contents(p, (const char *)m, (gssize)e->w * e->h * e->bytes, NULL);
            T.vkUnmapMemory(g_hvk.dev, e->mem);
        }
        T.vkDestroyBuffer(g_hvk.dev, e->buf, NULL);
        T.vkFreeMemory(g_hvk.dev, e->mem, NULL);
    }
    if (g_rtd.nsn) {
        hle_log("xbased-hle-back", "rtdump: %u snapshots of swap %llu", g_rtd.nsn,
                (unsigned long long)g_back.st.swaps);
    }
    g_rtd.nsn = 0;
    uint8_t *map = NULL;
    if (g_rtd.buf &&
        T.vkMapMemory(g_hvk.dev, g_rtd.mem, 0, VK_WHOLE_SIZE, 0, (void **)&map) == VK_SUCCESS) {
        for (unsigned i = 0; i < g_rtd.ne; i++) {
            typeof(g_rtd.e[0]) *e = &g_rtd.e[i];
            g_autofree char *p = g_strdup_printf("%s/rt_%llu_%u_%ux%u_f%u_b%u.raw", dir,
                                                 (unsigned long long)g_back.st.swaps, e->id,
                                                 e->w, e->h, e->fmt, e->bytes);
            g_file_set_contents(p, (const char *)map + e->off,
                                (gssize)e->w * e->h * e->bytes, NULL);
        }
        T.vkUnmapMemory(g_hvk.dev, g_rtd.mem);
        hle_log("xbased-hle-back", "rtdump: %u targets of swap %llu in %s", g_rtd.ne,
                (unsigned long long)g_back.st.swaps, dir);
    }
    if (g_rtd.buf) {
        T.vkDestroyBuffer(g_hvk.dev, g_rtd.buf, NULL);
        T.vkFreeMemory(g_hvk.dev, g_rtd.mem, NULL);
        g_rtd.buf = VK_NULL_HANDLE;
    }
}

/* ---- debug: pixel history (debug.xbased.pixhist) ---------------------------- */

/* A new value of the property debug.xbased.pixhist, "x,y" (texels of the
 * target) or "x,y,id" (that target only), or "hx,y[,id]" (a pixel of the
 * scaled target, one of a texel's scale^2), records over the next frame the
 * texel after every draw or clear into a target that covers it: the pass is
 * ended there and the colour texel and the depth texel copied out. At the
 * swap <base>/hle_shadow/pix_<swap>.txt lists those draws (the back end's
 * draw, its program and textures, a push-buffer run's or not) with the
 * texel before and after, and the constants of the draws that changed it.
 * "...@n" anywhere in the value starts recording at the n-th such draw or
 * clear (a frame of more than PIX_MAX: Blinx draws ~17k strips a frame);
 * "k" anywhere: every program draw's constants (draws that miss the texel);
 * "*n": n frames in a row, a file each (an effect fed by the frame before). */
#define PIX_MAX 2048
/* A record's bytes in the readback buffer: the texels (colour +0, stage 0's
 * target +4, depth +8, stencil +12), then what a small arena draw read as
 * the GPU ran it: its vertices (+16, PIX_VBYTES) and constants c0..c3 */
#define PIX_STRIDE 256u
#define PIX_VBYTES 128u
typedef struct PixRec {
    uint32_t draw, rt, ds, kind;        /* kind: 0 draw, 1 clear */
    uint32_t cbytes, dbytes, cfmt, dfmt, sbytes;
    uint32_t tbytes;                    /* stage 0's target texture: its texel after the draw */
    uint32_t vbytes;                    /* a small arena draw: its vertex bytes, as recorded */
    uint8_t v[PIX_VBYTES];
    uint32_t rs[9];                     /* hle_draw_rs_brief */
    HleCmdDraw c;
    float k[192][4];                    /* the draw's constants (program draws) */
} PixRec;
static struct {
    bool next, active;
    uint32_t x, y, id;
    bool host;                          /* x, y: pixels of the (scaled) image */
    uint64_t poll;
    VkBuffer buf;
    VkDeviceMemory mem;
    PixRec *rec;
    uint32_t n;
    uint32_t skip, seen;                /* "@n": the records before the n-th left out */
    bool all_k;                         /* "k": every program draw's constants */
    uint32_t frames;                    /* "*n": frames left to record, a file each */
} g_pix;

static void pix_poll(void)
{
    if (g_back.st.swaps < g_pix.poll) {
        return;
    }
    g_pix.poll = g_back.st.swaps + 3;    /* odd: either frame parity */
    HLE_RUN_STATIC(HleProp, prop, {0})
    char v[NC_PROP_VALUE_MAX];
    if (hle_prop_new(&prop, "debug.xbased.pixhist", v)) {
        unsigned x = 0, y = 0, id = 0;
        bool host = v[0] == 'h';
        if (sscanf(v + host, "%u,%u,%u", &x, &y, &id) >= 2) {
            g_pix.x = x;
            g_pix.y = y;
            g_pix.host = host;
            g_pix.id = id;
            const char *at = strchr(v, '@');
            g_pix.skip = at ? (uint32_t)strtoul(at + 1, NULL, 10) : 0;
            g_pix.all_k = strchr(v, 'k') != NULL;
            const char *nf = strchr(v, '*');
            g_pix.frames = nf ? MAX((uint32_t)strtoul(nf + 1, NULL, 10), 1u) : 1;
            g_pix.next = true;
        }
    }
}

/* After a draw (c) or a clear (c NULL) of the pixel history's frame. */
static void pix_after(const HleCmdDraw *c)
{
    HleVkSurf *rt = hle_surf_get(g_back.rt), *ds = hle_surf_get(g_back.ds);
    if (!g_pix.active || !g_pix.buf || !rtd_surf_ok(rt)) {
        return;
    }
    /* the texel, and the pixel of the target's image */
    uint32_t sc = rt->scale, gx = g_pix.host ? g_pix.x / sc : g_pix.x;
    uint32_t gy = g_pix.host ? g_pix.y / sc : g_pix.y;
    uint32_t px = g_pix.host ? g_pix.x : g_pix.x * sc, py = g_pix.host ? g_pix.y : g_pix.y * sc;
    if ((g_pix.id && g_back.rt != g_pix.id) || gx >= rt->d.w || gy >= rt->d.h) {
        return;
    }
    if (g_pix.seen++ < g_pix.skip || g_pix.n >= PIX_MAX) {
        return;
    }
    close_pass();
    VkCommandBuffer cb = cb_get();
    PixRec *r = &g_pix.rec[g_pix.n];
    memset(r, 0, sizeof(*r));
    r->draw = (uint32_t)g_back.st.draws;
    r->rt = g_back.rt;
    r->ds = g_back.ds;
    r->kind = c ? 0 : 1;
    r->cbytes = rt->texel_bytes;
    r->cfmt = rt->fmt;
    hle_surf_transition(cb, rt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy cr = { .bufferOffset = PIX_STRIDE * g_pix.n,
                             .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                             .imageOffset = { (int32_t)px, (int32_t)py, 0 },
                             .imageExtent = { 1, 1, 1 } };
    T.vkCmdCopyImageToBuffer(cb, rt->img, rt->general ? VK_IMAGE_LAYOUT_GENERAL : rt->layout,
                             g_pix.buf, 1, &cr);
    if (ds && hle_surf_ensure(ds) && (ds->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) &&
        px < ds->w && py < ds->h) {
        r->dbytes = ds->texel_bytes > 4 ? 4 : ds->texel_bytes;
        r->dfmt = ds->fmt;
        hle_surf_transition(cb, ds, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy dr = cr;
        dr.bufferOffset += 8;
        dr.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        T.vkCmdCopyImageToBuffer(cb, ds->img, ds->general ? VK_IMAGE_LAYOUT_GENERAL : ds->layout,
                                 g_pix.buf, 1, &dr);
        if (ds->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) {     /* one byte at +12 */
            r->sbytes = 1;
            VkBufferImageCopy sr = cr;
            sr.bufferOffset += 12;
            sr.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            T.vkCmdCopyImageToBuffer(cb, ds->img,
                                     ds->general ? VK_IMAGE_LAYOUT_GENERAL : ds->layout,
                                     g_pix.buf, 1, &sr);
        }
    }
    /* a target sampled at stage 0 (a copy of a frame): its texel, at +4 */
    HleVkSurf *t0 = c && c->tex[0] && c->tex[0] != g_back.rt ? hle_surf_get(c->tex[0]) : NULL;
    if (rtd_surf_ok(t0) && t0->texel_bytes == 4 && px < t0->w && py < t0->h) {
        r->tbytes = 4;
        hle_surf_transition(cb, t0, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy tr = cr;
        tr.bufferOffset += 4;
        T.vkCmdCopyImageToBuffer(cb, t0->img, t0->general ? VK_IMAGE_LAYOUT_GENERAL : t0->layout,
                                 g_pix.buf, 1, &tr);
    }
    /* a few vertices from the arena (a full-screen quad): the bytes now and,
     * copied by the GPU after the draw, the bytes it read; c0..c3 the same */
    if (c && c->nbind && c->bind_stride[0] &&
        c->count * c->bind_stride[0] <= PIX_VBYTES) {
        r->vbytes = c->count * c->bind_stride[0];
        memcpy(r->v, g_harena.map + c->bind_off[0], r->vbytes);
        VkBufferCopy bc[2] = {
            { c->bind_off[0], PIX_STRIDE * g_pix.n + 16, r->vbytes },
            { c->consts_off, PIX_STRIDE * g_pix.n + 16 + PIX_VBYTES, 64 } };
        T.vkCmdCopyBuffer(cb, g_harena.buf, g_pix.buf, c->vsh ? 2 : 1, bc);
    }
    if (c) {
        r->c = *c;
        hle_draw_rs_brief(r->rs);
        if (c->vsh) {
            memcpy(r->k, g_harena.map + c->consts_off, sizeof(r->k));
        }
    }
    g_pix.n++;
}

static uint32_t pix_texel(const uint8_t *m, uint32_t bytes)
{
    return bytes == 2 ? hle_lduw_le(m) : bytes == 4 ? hle_ldl_le(m) : m[0];
}

/* At the history frame's swap (submitted): the file. */
static void pix_write(uint64_t value)
{
    hle_tl_wait(value);
    uint8_t *m = NULL;
    if (!g_pix.n || T.vkMapMemory(g_hvk.dev, g_pix.mem, 0, VK_WHOLE_SIZE, 0,
                                  (void **)&m) != VK_SUCCESS) {
        return;
    }
    g_autofree char *dir = g_strdup_printf("%shle_shadow", hle_host_base_path());
    g_mkdir_with_parents(dir, 0700);
    g_autofree char *p = g_strdup_printf("%s/pix_%llu.txt", dir,
                                         (unsigned long long)g_back.st.swaps);
    FILE *f = fopen(p, "w");
    unsigned changes = 0;
    if (f) {
        fprintf(f, "pixel %s%u,%u target %u, swap %llu, %u records from the %u-th (of %u)\n",
                g_pix.host ? "h" : "", g_pix.x, g_pix.y, g_pix.id, (unsigned long long)g_back.st.swaps,
                g_pix.n, g_pix.skip, g_pix.seen);
        uint32_t last_rt[16] = { 0 }, last_c[16] = { 0 }, last_d[16] = { 0 };
        uint32_t last_st[16] = { 0 };
        for (uint32_t i = 0; i < g_pix.n; i++) {
            const PixRec *r = &g_pix.rec[i];
            uint32_t col = pix_texel(m + PIX_STRIDE * i, r->cbytes);
            uint32_t dep = r->dbytes ? pix_texel(m + PIX_STRIDE * i + 8, r->dbytes) : 0;
            uint32_t stn = r->sbytes ? m[PIX_STRIDE * i + 12] : 0;
            unsigned s = r->rt % 16;
            bool known = last_rt[s] == r->rt;
            bool changed = !known || col != last_c[s] || dep != last_d[s] || stn != last_st[s];
            fprintf(f, "%s draw %u rt %u ds %u %s: colour %08x -> %08x depth %08x -> %08x "
                    "stencil %02x -> %02x",
                    changed ? "*" : " ", r->draw, r->rt, r->ds, r->kind ? "CLEAR" : "",
                    known ? last_c[s] : 0, col, known ? last_d[s] : 0, dep,
                    known ? last_st[s] : 0, stn);
            if (!r->kind) {
                fprintf(f, " | vsh %016llx count %u prim %u tex %u,%u,%u,%u nbind %u",
                        (unsigned long long)r->c.vsh, r->c.count, r->c.prim, r->c.tex[0], r->c.tex[1],
                        r->c.tex[2], r->c.tex[3], r->c.nbind);
                for (uint32_t b = 0; b < r->c.nbind && b < HLE_DRAW_MAX_BIND; b++) {
                    fprintf(f, " a%08x/%u", r->c.bind_off[b], r->c.bind_stride[b]);
                }
                fprintf(f, " attr0 %08x ib %08x atest %u/%x/%02x blend %u %x/%08x z %x/%x cw %x",
                        r->c.attr[0], r->c.ib_off, r->rs[0], r->rs[1], r->rs[2] & 0xFF, r->rs[3],
                        r->rs[4], r->rs[8], r->rs[5], r->rs[6], r->rs[7]);
                fprintf(f, " attrs");       /* vN=format byte | binding << 8 | offset << 16 */
                for (unsigned a = 0; a < HLE_DRAW_ATTRS; a++) {
                    if (r->c.attr[a] & 0xF0) {
                        fprintf(f, " v%u=%x", a, r->c.attr[a]);
                    }
                }
                if (r->tbytes) {
                    fprintf(f, " t0 texel %08x", pix_texel(m + PIX_STRIDE * i + 4, r->tbytes));
                }
                if (r->vbytes) {        /* positions (the first 4 floats of each vertex) */
                    const uint8_t *gv = m + PIX_STRIDE * i + 16;
                    uint32_t stride = r->c.bind_stride[0];
                    fprintf(f, " verts%s", memcmp(gv, r->v, r->vbytes) ? " CHANGED" : "");
                    for (uint32_t o = 0; o + 16 <= r->vbytes; o += stride) {
                        float p[4];
                        memcpy(p, gv + o, 16);
                        fprintf(f, " (%.1f %.1f %.3g %.3g)", p[0], p[1], p[2], p[3]);
                    }
                    if (r->c.vsh && memcmp(gv + PIX_VBYTES, r->k, 64)) {
                        fprintf(f, " c0-3 CHANGED");
                    }
                }
                if (r->c.vsh) {         /* c0..c3: the usual transform rows */
                    fprintf(f, " c0-3");
                    for (unsigned k = 0; k < 4; k++) {
                        fprintf(f, " [%.4g %.4g %.4g %.4g]", r->k[k][0], r->k[k][1],
                                r->k[k][2], r->k[k][3]);
                    }
                }
            }
            fprintf(f, "\n");
            if (((changed && known) || g_pix.all_k) && !r->kind && r->c.vsh) {
                changes++;
                for (unsigned k = 0; k < 192; k++) {
                    const float *v = r->k[k];
                    if (v[0] || v[1] || v[2] || v[3]) {
                        fprintf(f, "    c%u (%d) = %g %g %g %g\n", k, (int)k - 96, v[0], v[1],
                                v[2], v[3]);
                    }
                }
            }
            last_rt[s] = r->rt;
            last_c[s] = col;
            last_d[s] = dep;
            last_st[s] = stn;
        }
        fclose(f);
    }
    T.vkUnmapMemory(g_hvk.dev, g_pix.mem);
    hle_log("xbased-hle-back", "pixhist: %u records, %u program draws changed %u,%u, in %s",
            g_pix.n, changes, g_pix.x, g_pix.y, p);
}

static void cmd_set_rt(const HleCmdSetRt *c)
{
    rtd_note(c->rt);
    if (c->rt != g_back.rt || c->ds != g_back.ds) {
        close_pass_why(PE_SETRT);
        if (c->rt != g_back.rt) {
            rtd_snap(g_back.rt);
        }
        for (unsigned i = 0; c->ds != g_back.ds && g_rtd.active && i < g_rtd.nextra; i++) {
            if (g_rtd.extra[i] == g_back.ds) {  /* a depth buffer asked for: as each pass leaves it */
                rtd_snap(g_back.ds);
            }
        }
        g_back.rt = c->rt;
        g_back.ds = c->ds;
    }
}

/* ---- channel-masked colour clears ------------------------------------------- */

/* Vulkan clears every channel of an attachment; a subset of D3DCLEAR_TARGET_R/
 * G/B/A (Forza: alpha with Z and stencil, 0x83, keeping the colour under its
 * car-select backdrop) is a full-target triangle writing the clear colour
 * through the channel mask, depth and stencil untouched. One pipeline per
 * (attachment formats, mask), made on first use. */
static const char k_mc_vs[] =
    "#version 450\n"
    "void main() {\n"
    "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
static const char k_mc_fs[] =
    "#version 450\n"
    "layout(push_constant) uniform P { vec4 c; } pc;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() { o = pc.c; }\n";

static struct {
    bool failed;
    VkPipelineLayout pl;
    VkShaderModule vs, fs;
    struct { VkFormat cf, df; bool st; uint8_t mask; VkPipeline p; } p[16];
    unsigned np;
} g_mc;

static VkShaderModule mc_module(HleShaderStage st, const char *src)
{
    size_t n = 0;
    uint32_t *spv = hle_glsl_compile(st, src, &n);
    VkShaderModule m = hle_vk_module(spv, n);
    g_free(spv);
    return m;
}

static VkPipeline mc_pipe(VkFormat cf, VkFormat df, bool st, uint8_t mask)
{
    for (unsigned i = 0; i < g_mc.np; i++) {
        if (g_mc.p[i].cf == cf && g_mc.p[i].df == df && g_mc.p[i].st == st &&
            g_mc.p[i].mask == mask) {
            return g_mc.p[i].p;
        }
    }
    if (g_mc.failed || g_mc.np == ARRAY_SIZE(g_mc.p)) {
        return VK_NULL_HANDLE;
    }
    if (!g_mc.pl) {
        VkPushConstantRange pr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 };
        VkPipelineLayoutCreateInfo pli = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pushConstantRangeCount = 1, .pPushConstantRanges = &pr };
        g_mc.vs = mc_module(HLE_SHADER_VERTEX, k_mc_vs);
        g_mc.fs = mc_module(HLE_SHADER_FRAGMENT, k_mc_fs);
        if (!g_mc.vs || !g_mc.fs ||
            T.vkCreatePipelineLayout(g_hvk.dev, &pli, NULL, &g_mc.pl) != VK_SUCCESS) {
            g_mc.failed = true;
            hle_log("xbased-hle-back", "masked clear: setup failed (cleared in full)");
            return VK_NULL_HANDLE;
        }
    }
    VkPipelineShaderStageCreateInfo sti[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = g_mc.vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = g_mc.fs, .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo dsi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = mask };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkPipelineRenderingCreateInfo ri = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1, .pColorAttachmentFormats = &cf,
        .depthAttachmentFormat = df, .stencilAttachmentFormat = st ? df : VK_FORMAT_UNDEFINED };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
        .stageCount = 2, .pStages = sti, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pDepthStencilState = &dsi, .pColorBlendState = &cb, .pDynamicState = &dy,
        .layout = g_mc.pl };
    VkPipeline p = VK_NULL_HANDLE;
    if (T.vkCreateGraphicsPipelines(g_hvk.dev, VK_NULL_HANDLE, 1, &gci, NULL, &p) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    g_mc.p[g_mc.np++] = (typeof(g_mc.p[0])){ cf, df, st, mask, p };
    return p;
}

/* Xbox D3DCLEAR_TARGET_R/G/B/A (0x10/0x20/0x40/0x80) as a Vulkan write mask
 * on the current target (R and B swap on an 8-bit B8 target, color_of). */
static uint8_t clear_mask(uint32_t flags, const HleVkSurf *rt)
{
    bool bgra = hle_surf_out_bgra(rt->fmt);
    uint8_t m = 0;
    m |= (flags & 0x10) ? (bgra ? VK_COLOR_COMPONENT_B_BIT : VK_COLOR_COMPONENT_R_BIT) : 0;
    m |= (flags & 0x20) ? VK_COLOR_COMPONENT_G_BIT : 0;
    m |= (flags & 0x40) ? (bgra ? VK_COLOR_COMPONENT_R_BIT : VK_COLOR_COMPONENT_B_BIT) : 0;
    m |= (flags & 0x80) ? VK_COLOR_COMPONENT_A_BIT : 0;
    return m;
}

/* The masked part of a clear, in the open pass: false = not drawn. */
static bool clear_masked(const HleCmdClear *c, HleVkSurf *rt, HleVkSurf *ds, uint32_t flags)
{
    bool st = ds && (ds->aspect & VK_IMAGE_ASPECT_STENCIL_BIT);
    VkPipeline p = mc_pipe(rt->fmt, ds ? ds->fmt : VK_FORMAT_UNDEFINED, st,
                           clear_mask(flags, rt));
    if (!p) {
        return false;
    }
    VkCommandBuffer cb = cb_get();
    uint32_t w = rt->w, h = rt->h, sc = rt->scale;
    if (ds) {
        w = MIN(w, ds->w);
        h = MIN(h, ds->h);
    }
    VkClearColorValue cv = color_of(c->color);
    T.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    hle_draw_state_lost();
    T.vkCmdPushConstants(cb, g_mc.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, cv.float32);
    VkViewport v = { 0, 0, (float)w, (float)h, 0.0f, 1.0f };
    T.vkCmdSetViewport(cb, 0, 1, &v);
    for (uint32_t i = 0; i < MAX(c->nrects, 1u) && i < HLE_CMD_MAX_RECTS; i++) {
        VkRect2D r = { { 0, 0 }, { w, h } };
        if (c->nrects) {
            int32_t x1 = MAX(c->rect[i].x1 * (int32_t)sc, 0);
            int32_t y1 = MAX(c->rect[i].y1 * (int32_t)sc, 0);
            int32_t x2 = MIN(c->rect[i].x2 * (int32_t)sc, (int32_t)w);
            int32_t y2 = MIN(c->rect[i].y2 * (int32_t)sc, (int32_t)h);
            if (x2 <= x1 || y2 <= y1) {
                continue;
            }
            r = (VkRect2D){ { x1, y1 }, { (uint32_t)(x2 - x1), (uint32_t)(y2 - y1) } };
        }
        T.vkCmdSetScissor(cb, 0, 1, &r);
        T.vkCmdDraw(cb, 3, 1, 0, 0);
    }
    return true;
}

static void cmd_clear(const HleCmdClear *c)
{
    HleVkSurf *rt = hle_surf_get(g_back.rt), *ds = hle_surf_get(g_back.ds);
    uint32_t flags = c->flags;
    if (!rt) {
        flags &= ~HLE_CLEAR_TARGET;
    }
    if (!ds) {
        flags &= ~(HLE_CLEAR_ZBUFFER | HLE_CLEAR_STENCIL);
    } else if (!(ds->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) {
        flags &= ~HLE_CLEAR_STENCIL;
    }
    if (!flags) {
        return;
    }
    if ((flags & HLE_CLEAR_TARGET) && (flags & HLE_CLEAR_TARGET) != HLE_CLEAR_TARGET) {
        /* a channel subset: drawn through the write mask, the rest as usual */
        uint32_t rest = flags & ~HLE_CLEAR_TARGET;
        if (!g_back.pass_open && !open_pass(true)) {
            return;
        }
        g_back.pass_used = true;
        if (clear_masked(c, rt, ds, flags)) {
            if (!g_back.warned_partial) {
                g_back.warned_partial = true;
                hle_log("xbased-hle-back", "partial channel clear 0x%x: masked", flags);
            }
            if (!rest) {
                g_back.st.clears++;
                return;
            }
            flags = rest;
        } else if (!g_back.warned_partial) {
            g_back.warned_partial = true;
            hle_log("xbased-hle-back", "partial channel clear 0x%x treated as full", flags);
        }
    }
    g_back.st.clears++;
    HLE_RUN_STATIC(uint32_t, s_logged_color, 0)
    HLE_RUN_STATIC(unsigned, s_changes, 0)
    bool changed = (flags & HLE_CLEAR_TARGET) && c->color != s_logged_color;
    if (g_back.st.clears <= 16 || (changed && s_changes < 256)) {
        hle_log("xbased-hle-back", "clear #%llu flags=0x%x color=%08x z=%.3f rects=%u rt=%u%s",
                (unsigned long long)g_back.st.clears, flags, c->color, c->z, c->nrects,
                g_back.rt, g_back.st.clears > 16 ? " (changed)" : "");
        s_changes += g_back.st.clears > 16;
        s_logged_color = c->color;
    }
    g_back.pass_used = true;             /* (a clear in the pass writes the target) */
    if (c->nrects == 0 && !g_back.pass_open) {
        /* a Clear before the first draw becomes loadOp=CLEAR */
        g_back.pend_flags = (g_back.pend_clear ? g_back.pend_flags : 0) | flags;
        if (flags & HLE_CLEAR_TARGET) {
            g_back.pend_color = color_of(c->color);
        }
        if (flags & HLE_CLEAR_ZBUFFER) {
            g_back.pend_z = c->z;
        }
        if (flags & HLE_CLEAR_STENCIL) {
            g_back.pend_s = c->stencil;
        }
        g_back.pend_clear = true;
        return;
    }
    if (!g_back.pass_open && !open_pass(true)) {
        return;
    }
    VkClearAttachment at[2];
    uint32_t na = 0;
    if (flags & HLE_CLEAR_TARGET) {
        at[na++] = (VkClearAttachment){ .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                        .colorAttachment = 0,
                                        .clearValue.color = color_of(c->color) };
    }
    if (flags & (HLE_CLEAR_ZBUFFER | HLE_CLEAR_STENCIL)) {
        at[na] = (VkClearAttachment){ 0 };
        at[na].aspectMask = ((flags & HLE_CLEAR_ZBUFFER) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                            ((flags & HLE_CLEAR_STENCIL) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        at[na].clearValue.depthStencil.depth = c->z;
        at[na].clearValue.depthStencil.stencil = c->stencil;
        na++;
    }
    uint32_t w = rt ? rt->w : ds->w, h = rt ? rt->h : ds->h;
    int32_t sc = (int32_t)(rt ? rt->scale : ds->scale);
    VkClearRect rects[HLE_CMD_MAX_RECTS];
    uint32_t nr = 0;
    if (c->nrects == 0) {
        rects[nr++] = (VkClearRect){ { { 0, 0 }, { w, h } }, 0, 1 };
    }
    for (uint32_t i = 0; i < c->nrects && i < HLE_CMD_MAX_RECTS; i++) {
        int32_t x1 = MAX(c->rect[i].x1 * sc, 0), y1 = MAX(c->rect[i].y1 * sc, 0);
        int32_t x2 = MIN(c->rect[i].x2 * sc, (int32_t)w);
        int32_t y2 = MIN(c->rect[i].y2 * sc, (int32_t)h);
        if (x2 > x1 && y2 > y1) {
            rects[nr++] = (VkClearRect){ { { x1, y1 },
                                           { (uint32_t)(x2 - x1), (uint32_t)(y2 - y1) } },
                                         0, 1 };
        }
    }
    if (nr) {
        T.vkCmdClearAttachments(g_back.fr[g_back.cur].cb, na, at, nr, rects);
        hle_draw_set0_lost();
        if (ds && (flags & (HLE_CLEAR_ZBUFFER | HLE_CLEAR_STENCIL))) {
            hle_surf_written(ds);
        }
    }
}

/* The display's gamma ramp (SetGammaRamp). Identity needs nothing. */
static struct {
    uint8_t rgb[3][256];
    bool identity;
    int off;                            /* debug: XBASED_HLE_NOGAMMA, ramps ignored */
} g_gamma = { .identity = true, .off = -1 };

static void cmd_gamma(const HleCmdGamma *c)
{
    if (g_gamma.off < 0) {
        /* (or the ini's debug.gamma=0, #794) */
        g_gamma.off = nc_devenv("XBASED_HLE_NOGAMMA") != NULL || nc_debug_on("gamma", nc_debug_get("gamma"));
        if (g_gamma.off) {
            hle_log("xbased-hle-back", "gamma: the game's ramps left out (debug)");
        }
    }
    memcpy(g_gamma.rgb, c->rgb, sizeof(g_gamma.rgb));
    bool ident = true;
    for (unsigned ch = 0; ch < 3 && ident; ch++) {
        for (unsigned i = 0; i < 256 && ident; i++) {
            ident = c->rgb[ch][i] == i;
        }
    }
    g_gamma.identity = ident;
    hle_disp_set_gamma(c->rgb, ident || g_gamma.off);
}

/* The video overlay over the presented frame (dst: SHADER_READ_ONLY). */
static HleCmdOverlay g_ovl;
static struct {
    VkImage img;
    VkImageView view;           /* sampled: the colour key's pass (gamma.c) */
    VkDeviceMemory mem;
    uint32_t w, h;
} g_ovl_img;

/* The overlay's texels (arena) into its image, left TRANSFER_SRC. */
static void cmd_overlay(const HleCmdOverlay *c)
{
    g_ovl = *c;
    if (!c->on) {
        return;
    }
    if (g_ovl_img.img && (g_ovl_img.w != c->w || g_ovl_img.h != c->h)) {
        flush_idle();
        if (g_ovl_img.view) {
            T.vkDestroyImageView(g_hvk.dev, g_ovl_img.view, NULL);
            g_ovl_img.view = VK_NULL_HANDLE;
        }
        T.vkDestroyImage(g_hvk.dev, g_ovl_img.img, NULL);
        T.vkFreeMemory(g_hvk.dev, g_ovl_img.mem, NULL);
        g_ovl_img.img = VK_NULL_HANDLE;
    }
    VkImageLayout old = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (!g_ovl_img.img) {
        VkImageCreateInfo ici = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = { c->w, c->h, 1 }, .mipLevels = 1,
            .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                     VK_IMAGE_USAGE_SAMPLED_BIT,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
        if (!hle_vk_check(T.vkCreateImage(g_hvk.dev, &ici, NULL, &g_ovl_img.img), "vkCreateImage (overlay)")) {
            g_ovl_img.img = VK_NULL_HANDLE;
            return;
        }
        if (!hle_vk_image_memory(g_ovl_img.img, &g_ovl_img.mem, "memory (overlay)")) {
            T.vkDestroyImage(g_hvk.dev, g_ovl_img.img, NULL);
            g_ovl_img.img = VK_NULL_HANDLE;
            return;
        }
        VkImageViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_ovl_img.img,
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
        if (T.vkCreateImageView(g_hvk.dev, &vci, NULL, &g_ovl_img.view) != VK_SUCCESS) {
            g_ovl_img.view = VK_NULL_HANDLE;    /* the colour key then can't be applied */
        }
        g_ovl_img.w = c->w;
        g_ovl_img.h = c->h;
        old = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    close_pass();
    VkCommandBuffer cb = cb_get();
    hle_img_barrier(cb, g_ovl_img.img, VK_IMAGE_ASPECT_COLOR_BIT, old,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy r = { .bufferOffset = c->arena_off,
                            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                            .imageExtent = { c->w, c->h, 1 } };
    T.vkCmdCopyBufferToImage(cb, g_harena.buf, g_ovl_img.img,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    hle_img_barrier(cb, g_ovl_img.img, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
}

/* The overlay over display image dst (dw x dh), which holds frame's top
 * left sw x sh: blitted, or with its colour key only over the frame's pixels
 * of the key */
static void overlay_blit(VkCommandBuffer cb, HleVkSurf *frame, uint32_t sw, uint32_t sh, VkImage dst,
                         uint32_t dw, uint32_t dh)
{
    VkImage img = g_ovl_img.img;
    uint32_t tw = g_ovl_img.w, th = g_ovl_img.h;
    if (!g_ovl.on || !img || !g_ovl.fb_w || !g_ovl.fb_h) {
        return;
    }
    int32_t s0x = MAX(g_ovl.src[0], 0), s0y = MAX(g_ovl.src[1], 0);
    int32_t s1x = MIN(g_ovl.src[2], (int32_t)tw), s1y = MIN(g_ovl.src[3], (int32_t)th);
    float sx = (float)dw / g_ovl.fb_w, sy = (float)dh / g_ovl.fb_h;
    int32_t d0x = (int32_t)(g_ovl.dst[0] * sx), d1x = (int32_t)(g_ovl.dst[2] * sx);
    int32_t d0y = (int32_t)(g_ovl.dst[1] * sy), d1y = (int32_t)(g_ovl.dst[3] * sy);
    d0x = MAX(d0x, 0); d1x = MIN(d1x, (int32_t)dw);
    d0y = MIN(MAX(d0y, 0), (int32_t)dh); d1y = MIN(MAX(d1y, 0), (int32_t)dh);
    if (s1x <= s0x || s1y <= s0y || d1x <= d0x || d0y == d1y) {
        return;
    }
    if (g_ovl.ckey && g_ovl_img.view) {
        const int32_t s[4] = { s0x, s0y, s1x, s1y }, d[4] = { d0x, d0y, d1x, d1y };
        hle_img_barrier(cb, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        const bool keyed = hle_overlay_key_pass(cb, g_back.cur, frame, sw, sh, g_ovl_img.view, s, d, g_ovl.key,
                                                g_ovl.tol, dst, dw, dh);
        hle_img_barrier(cb, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        if (keyed) {
            HLE_RUN_STATIC(bool, s_keyed, 0)
            if (!s_keyed) {
                s_keyed = true;
                hle_log("xbased-hle-back", "overlay: %ux%u drawn at %d,%d-%d,%d over the colour key", tw, th,
                        d0x, d0y, d1x, d1y);
            }
            return;
        }
    }
    hle_img_barrier(cb, dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit2 r = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2,
        .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .srcOffsets = { { s0x, s0y, 0 }, { s1x, s1y, 1 } },
        .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .dstOffsets = { { d0x, d0y, 0 }, { d1x, d1y, 1 } } };
    VkBlitImageInfo2 bi = {
        .sType = VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2,
        .srcImage = img, .srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .dstImage = dst, .dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .regionCount = 1, .pRegions = &r, .filter = VK_FILTER_LINEAR };
    T.vkCmdBlitImage2(cb, &bi);
    HLE_RUN_STATIC(bool, s_first, 0)
    if (!s_first) {
        s_first = true;
        hle_log("xbased-hle-back", "overlay: %ux%u drawn at %d,%d-%d,%d", tw, th, d0x, d0y,
                d1x, d1y);
    }
    hle_img_barrier(cb, dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

static void cmd_swap_present(const HleCmdSwap *c);

static void cmd_swap(const HleCmdSwap *c)
{
    rtd_poll();
    pix_poll();
    g_rtd.active |= rtd_range();
    bool dump = rtd_record(c);
    cmd_swap_present(c);
    if (dump) {
        rtd_write(c->value);
    }
    if (g_pix.active) {
        pix_write(c->value);
    }
    g_rtd.active = g_rtd.next || rtd_range();   /* the frame after the request */
    g_rtd.next = false;
    g_rtd.n = 0;
    if (g_rtd.active) {
        rtd_note(g_back.rt);
        for (unsigned i = 0; i < g_rtd.nextra; i++) {
            rtd_note(g_rtd.extra[i]);
        }
    }
    bool more = g_pix.active && g_pix.frames > 1;      /* "*n": the next of the n frames */
    g_pix.frames -= more;
    g_pix.active = g_pix.next || more;
    g_pix.next = false;
    g_pix.n = 0;
    g_pix.seen = 0;
    if (g_pix.active && !g_pix.buf) {
        g_pix.rec = g_new0(PixRec, PIX_MAX);
        if (!rtd_buf(PIX_STRIDE * PIX_MAX, &g_pix.buf, &g_pix.mem)) {
            g_pix.buf = VK_NULL_HANDLE;
        }
    }
}

/* Live debug properties, every 3 swaps: debug.xbased.visall (1: every test
 * fully visible, 0: as counted), a new debug.xbased.vislog=<n> (log the next n
 * results), debug.xbased.visoff (1: no GPU queries; with visall=1 the draws
 * stay the same, the queries' GPU cost goes), debug.xbased.fbbar (0: no
 * barrier before a draw reading its target; its cost, the pixels may go
 * wrong) and debug.xbased.gpucut (frag: next to no fragments, draw: the
 * state without the draws, pass: the passes alone; what is left is the GPU's
 * cost without them); a new debug.xbased.gpulose takes the lost-device path
 * (hle_vk_lose) as a driver fault would: the game stops, the app says so */
static void back_props_poll(uint64_t swap)
{
    HLE_RUN_STATIC(int64_t, next_poll, 0)
    HLE_RUN_STATIC(HleProp, log_prop, {0})
    HLE_RUN_STATIC(HleProp, lose_prop, {0})
    if ((int64_t)swap < next_poll) {
        return;
    }
    next_poll = swap + 3;
    char v[NC_PROP_VALUE_MAX] = "";
    if (hle_prop_get("debug.xbased.visall", v) > 0 && g_vis_dbg.all >= 0 &&
        atoi(v) != g_vis_dbg.all) {
        g_vis_dbg.all = atoi(v) != 0;
        hle_log("xbased-hle-back", "vis: visall=%d", g_vis_dbg.all);
    }
    if (hle_prop_new(&log_prop, "debug.xbased.vislog", v)) {
        g_vis_dbg.nlog = atoi(v);
    }
    if (hle_prop_new(&lose_prop, "debug.xbased.gpulose", v)) {
        hle_vk_lose(VK_ERROR_DEVICE_LOST, "debug.xbased.gpulose");
    }
    v[0] = 0;
    hle_prop_get("debug.xbased.dryhold", v);
    if ((atoi(v) != 0) != g_dry_hold) {
        g_dry_hold = !g_dry_hold;
        hle_log("xbased-hle-back", "a dry ring %s its boundaries", g_dry_hold ? "holds" : "submits");
    }
    v[0] = 0;
    hle_prop_get("debug.xbased.pendus", v);
    int64_t pend = atoi(v) > 0 ? atoi(v) * 1000ll : HLE_PEND_NS;
    if (pend != g_pend_ns) {
        g_pend_ns = pend;
        hle_log("xbased-hle-back", "boundaries wait at most %lld us", (long long)(pend / 1000));
    }
    v[0] = 0;
    hle_prop_get("debug.xbased.visoff", v);
    if ((atoi(v) != 0) != g_vis_dbg.off) {
        g_vis_dbg.off = !g_vis_dbg.off;
        hle_log("xbased-hle-back", "vis: GPU queries %s", g_vis_dbg.off ? "off" : "on");
    }
    v[0] = 0;
    hle_prop_get("debug.xbased.fbbar", v);
    if (!strcmp(v, "0") != g_hle_fbbar_off) {
        g_hle_fbbar_off = !g_hle_fbbar_off;
        hle_log("xbased-hle-back", "fb fetch barriers %s", g_hle_fbbar_off ? "off" : "on");
    }
    v[0] = 0;
    hle_prop_get("debug.xbased.gpucut", v);
    int cut = !strcmp(v, "frag") ? 1 : !strcmp(v, "draw") ? 2 : !strcmp(v, "pass") ? 3 :
              !strcmp(v, "tri") ? 4 : 0;
    if (cut != g_hle_gpucut) {
        g_hle_gpucut = cut;
        hle_draw_state_lost();          /* the next draw records its state again */
        hle_log("xbased-hle-back", "gpu cut: %s", cut == 1 ? "draws scissored to a pixel" :
                cut == 2 ? "no draws, the state alone" :
                cut == 3 ? "the passes alone" :
                cut == 4 ? "3-vertex draws scissored to a pixel" : "none");
    }
}

#define SWAP_MIN_NS 2000000

static void cmd_swap_present(const HleCmdSwap *c)
{
    close_pass_why(PE_SWAP);
    g_pt.ord = 0;                       /* the next frame's first pass */
    hle_draw_psframe_poll(g_back.st.swaps);
#ifdef XBASED_DEVCTL
    hle_draw_devcap_swap(g_back.st.swaps);
#endif
    back_props_poll(g_back.st.swaps);
    hle_pcache_save(false);
    hle_pipe_flush(false);              /* the pipelines made, recorded (at most once a second) */
    /* Another swap already waits in the ring and the last frame went to the
     * display under SWAP_MIN_NS ago (over 500 a second, more than any
     * monitor shows): this one is covered at once, never on screen. Its
     * display write is skipped and its submit shares the next one's (a
     * boundary, as fences are: the later value completes it). The guest sees
     * nothing of it, and a game at a monitor's pace, the back end a frame
     * behind, keeps every frame. Republic Commando swaps cleared frames 3000
     * to 7000 times a second while it loads, IMMEDIATE ones: a write and a
     * submit each held the back end to ~850 a second, tens of seconds
     * behind, and its movies played at 5 fps meanwhile. */
    HLE_RUN_STATIC(int64_t, s_written_ns, 0)
    const int64_t now = hle_now_ns();
    if (now - s_written_ns < SWAP_MIN_NS && hle_ring_ahead(hle_fe_ring(), HLE_OP_SWAP, 256)) {
        HLE_RUN_STATIC(uint64_t, s_superseded, 0)
        const uint64_t n = ++s_superseded;
        if (!(n & (n - 1))) {           /* the first ones, then powers of two */
            hle_log("xbased-hle-back", "swap %u: another swap queued behind it, not written to the display "
                    "(%llu so far)", c->swap_id, (unsigned long long)n);
        }
        pend_boundary(c->value);
        g_back.st.swaps++;
        return;
    }
    s_written_ns = now;
    HleVkSurf *src = hle_surf_get(c->surf);
    int slot = hle_disp_begin_write(c->swap_id, c->value, c->pa, c->movie);
    if (c->black) {
        /* the TV encoder's output blanked (AV_OPTION_BLANK_SCREEN): black,
         * whatever the frame holds */
        if (slot >= 0) {
            VkCommandBuffer cb = cb_get();
            VkImage dst = hle_disp_image(slot);
            const VkClearColorValue k = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } };
            const VkImageSubresourceRange rr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            hle_img_barrier(cb, dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            T.vkCmdClearColorImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &k, 1, &rr);
            hle_img_barrier(cb, dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        submit(c->value);
        if (slot >= 0) {
            hle_disp_end_write(slot);
        }
        g_back.st.swaps++;
        return;
    }
    if (src && slot >= 0 && hle_surf_ensure(src) &&
        (src->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {
        VkCommandBuffer cb = cb_get();
        VkImage dst = hle_disp_image(slot);
        uint32_t dw, dh;
        hle_disp_size(&dw, &dh);
        /* the part of src shown (HleCmdSwap.src_w / src_h), in its pixels */
        const uint32_t sw = c->src_w ? MIN(src->w, c->src_w * src->scale) : src->w;
        const uint32_t sh = c->src_h ? MIN(src->h, c->src_h * src->scale) : src->h;
        if (!g_gamma.identity && !g_gamma.off && !hle_disp_gamma_consumer() &&
            hle_gamma_pass(cb, g_back.cur, g_gamma.rgb, src, sw, sh, dst, dw, dh)) {
            overlay_blit(cb, src, sw, sh, dst, dw, dh);
            submit(c->value);           /* through the ramp instead of the blit */
            hle_disp_end_write(slot);
            g_back.st.swaps++;
            return;
        }
        hle_surf_transition(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        hle_img_barrier(cb, dst, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit2 r = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2,
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { { 0, 0, 0 }, { (int32_t)sw, (int32_t)sh, 1 } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { { 0, 0, 0 }, { (int32_t)dw, (int32_t)dh, 1 } } };
        VkBlitImageInfo2 bi = {
            .sType = VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2,
            .srcImage = src->img, .srcImageLayout = src->layout,
            .dstImage = dst, .dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .regionCount = 1, .pRegions = &r, .filter = VK_FILTER_LINEAR };
        T.vkCmdBlitImage2(cb, &bi);
        hle_img_barrier(cb, dst, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        overlay_blit(cb, src, sw, sh, dst, dw, dh);
    }
    submit(c->value);
    if (slot >= 0) {
        hle_disp_end_write(slot);
    }
    g_back.st.swaps++;
}

/* A GPU-rendered texture subresource the CPU locks (swizzled textures,
 * levels, faces: PGR2 reads its light probe back this way) into the arena. */
static bool readback_packed(const HleCmdReadback *c, VkBuffer buf, VkDeviceSize at)
{
    HleVkSurf *s = hle_surf_get(c->surf);
    if (!s || !hle_surf_ensure(s) || !(s->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {
        return false;
    }
    HleVkSurf *o = s->d.parent ? hle_surf_get(s->d.parent) : s;
    uint32_t level = s->d.parent ? s->d.level : c->level;
    uint32_t layer = s->d.parent ? s->d.face : c->face;
    if (!o || !o->img || level >= o->nlevels || layer >= o->nfaces ||
        MAX(o->d.w >> level, 1u) != c->w || MAX(o->d.h >> level, 1u) != c->h) {
        return false;                           /* mismatched */
    }
    if (o->layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        return false;                           /* never rendered: guest memory is current */
    }
    VkCommandBuffer cb = cb_get();
    hle_surf_transition(cb, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImage img = o->img;
    VkImageLayout il = o->general ? VK_IMAGE_LAYOUT_GENERAL : o->layout;
    if (o->scale > 1) {                         /* the guest gets guest-size texels */
        img = hle_surf_down(cb, o, il, level, layer, c->w, c->h, c->exact != 0);
        if (!img) {
            return false;
        }
        il = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        level = layer = 0;
    }
    VkBufferImageCopy r = {
        .bufferOffset = at,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1 },
        .imageExtent = { c->w, c->h, 1 } };
    T.vkCmdCopyImageToBuffer(cb, img, il, buf, 1, &r);
    VkMemoryBarrier2 mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
        .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT };
    VkDependencyInfo di = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &mb };
    T.vkCmdPipelineBarrier2(cb, &di);
    return true;
}

static void cmd_readback(const HleCmdReadback *c)
{
    close_pass();
    if (c->arena_off == HLE_RB_PACKED) {
        /* into the landing buffer at fb - 1, swizzled into guest memory when
         * the GPU reaches the value (hle_tl_land_swz): recorded or dropped */
        if (c->fb && readback_packed(c, g_hland.buf ? g_hland.buf : g_harena.buf, c->fb - 1)) {
            hle_tl_land_copied(c->fb - 1, 0, 0, 0);
        } else {
            g_back.st.readback_skips++;
        }
        submit(c->value);
        return;
    }
    if (c->arena_off != HLE_RB_DIRECT) {
        if (!readback_packed(c, g_harena.buf, c->arena_off)) {
            g_back.st.readback_skips++;
        }
        submit(c->value);
        return;
    }
    HleVkSurf *s = hle_surf_get(c->surf);
    const HleFmtInfo *fi = s ? hle_fmt_info(s->d.xfmt) : NULL;
    /* Linear-row copies only: a swizzled target (OBJ_CREATE pitch 0, or a
     * non-HLE_FI_LIN format) would get linear rows written over its swizzled
     * guest data (swizzled readbacks: pb/pbdraw.c). An image the GPU never wrote
     * (layout UNDEFINED) holds nothing newer than guest memory: skip it so
     * CPU-written data survives. */
    bool linear = s && fi && ((s->d.pitch && (fi->flags & HLE_FI_LIN)) ||
                              (c->view && !(fi->flags & (HLE_FI_DEPTH | HLE_FI_DXT))));
    bool written = s && s->img && s->layout != VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t w = s ? (c->w ? c->w : s->d.w) : 0, h = s ? (c->h ? c->h : s->d.h) : 0;
    /* the rows the decoder asked for, the ones the GPU drew (its landing is
     * that big): Tomb Raider: Legend draws 448 rows of its 640 x 480 back
     * buffers and keeps data of its own below them; copied whole, a
     * writeback didn't fit its landing and was skipped, the memory kept an
     * old frame, and the title's next write there brought that frame back
     * into the image (a flash of it) */
    const uint32_t rows = c->rows && c->rows < h ? c->rows : h;
    /* the arena copy that lands in guest memory */
    bool fits = c->fb && s && s->texel_bytes && rows &&
                (uint64_t)c->pitch * (rows - 1) + (uint64_t)w * s->texel_bytes <= c->fb_len;
    if (s && linear && written && fits && hle_surf_ensure(s) &&
        (s->aspect & VK_IMAGE_ASPECT_COLOR_BIT) && s->texel_bytes &&
        c->pitch % s->texel_bytes == 0) {
        VkCommandBuffer cb = cb_get();
        hle_surf_transition(cb, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkImage img = s->img;
        VkImageLayout il = s->layout;
        if (s->scale > 1 || w != s->d.w || h != s->d.h) {
            /* the guest gets guest-size pixels (or the size asked for:
             * a multisampled display persisted at display size) */
            img = hle_surf_down(cb, s, il, 0, 0, w, h, c->exact && w == s->d.w && h == s->d.h);
            il = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        }
        VkBufferImageCopy r = {
            .bufferOffset = c->fb - 1, .bufferRowLength = c->pitch / s->texel_bytes,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { w, rows, 1 } };
        if (img) {
            T.vkCmdCopyImageToBuffer(cb, img, il, g_hland.buf ? g_hland.buf : g_harena.buf, 1, &r);
            hle_tl_land_copied(c->fb - 1, c->pitch, w * s->texel_bytes, rows);
        }
        VkMemoryBarrier2 mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
            .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
            .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT };
        VkDependencyInfo di = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1, .pMemoryBarriers = &mb };
        T.vkCmdPipelineBarrier2(cb, &di);
    } else if (s && !written) {
        /* nothing rendered yet: guest memory is already current */
    } else {
        if (g_back.st.readback_skips++ < 8) {
            hle_log("xbased-hle-back", "readback of surface %u skipped (linear=%d "
                    "arena copy=%s fmt=0x%x %ux%u aspect %x pitch %u fb_len %u) - "
                    "guest keeps its memory (swizzled)",
                    c->surf, linear,
                    !c->fb ? "none" : fits ? "yes" : "too small", s ? s->d.xfmt : 0,
                    s ? s->d.w : 0, s ? s->d.h : 0, s ? (unsigned)s->aspect : 0, c->pitch, c->fb_len);
        }
    }
    if (c->value) {         /* 0: a write-back that rides the next submission */
        submit(c->value);
    }
}

/* HleCmdCopy.bytes: s's bytes into d's whole, through a buffer, whatever their
 * formats (an R5G6B5 target and its L8 view: pb/pbdraw.c byte_twin), the
 * two of one byte size (rows of as many bytes, as many rows). */
static struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    VkDeviceSize size;
} g_bytes;

static void copy_bytes(HleVkSurf *s, HleVkSurf *d)
{
    const VkDeviceSize n = (VkDeviceSize)s->w * s->h * s->texel_bytes;
    const char *why = s->d.parent || d->d.parent || s->general || d->general ? "a level or face" :
                      !(s->aspect & d->aspect & VK_IMAGE_ASPECT_COLOR_BIT) ? "not colour" :
                      !s->texel_bytes || !d->texel_bytes || s->h != d->h ||
                      s->w * s->texel_bytes != d->w * d->texel_bytes ? "sizes differ" :
                      n > (64u << 20) ? "too large" : NULL;
    if (!why && n > g_bytes.size) {
        if (g_bytes.buf) {
            /* (rare: a larger pair) the open recording may hold a copy
             * through the old buffer: submitted and done before it goes */
            flush_idle();
            T.vkDestroyBuffer(g_hvk.dev, g_bytes.buf, NULL);
            T.vkFreeMemory(g_hvk.dev, g_bytes.mem, NULL);
            g_bytes.buf = VK_NULL_HANDLE;
            g_bytes.size = 0;
        }
        VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = n,
                                   .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT };
        VkMemoryRequirements mr;
        int mt = -1;
        if (T.vkCreateBuffer(g_hvk.dev, &bci, NULL, &g_bytes.buf) == VK_SUCCESS) {
            T.vkGetBufferMemoryRequirements(g_hvk.dev, g_bytes.buf, &mr);
            mt = hle_vk_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
        } else {
            g_bytes.buf = VK_NULL_HANDLE;
        }
        VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                     .allocationSize = mt >= 0 ? mr.size : 0, .memoryTypeIndex = (uint32_t)mt };
        if (mt < 0 || T.vkAllocateMemory(g_hvk.dev, &mai, NULL, &g_bytes.mem) != VK_SUCCESS ||
            T.vkBindBufferMemory(g_hvk.dev, g_bytes.buf, g_bytes.mem, 0) != VK_SUCCESS) {
            if (g_bytes.buf) {
                T.vkDestroyBuffer(g_hvk.dev, g_bytes.buf, NULL);
                g_bytes.buf = VK_NULL_HANDLE;
            }
            why = "no buffer";
        } else {
            g_bytes.size = n;
        }
    }
    if (why) {
        if (g_back.st.copy_skips++ < 8) {
            hle_log("xbased-hle-back", "byte copy %u -> %u skipped: %s", s->id, d->id, why);
        }
        return;
    }
    VkCommandBuffer cb = cb_get();
    hle_surf_transition(cb, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy rs = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                             .imageExtent = { s->w, s->h, 1 } };
    T.vkCmdCopyImageToBuffer(cb, s->img, s->layout, g_bytes.buf, 1, &rs);
    VkMemoryBarrier2 mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                            .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                            .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                            .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                            .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT };
    VkDependencyInfo di = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                            .pMemoryBarriers = &mb };
    T.vkCmdPipelineBarrier2(cb, &di);
    hle_surf_transition(cb, d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy rd = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                             .imageExtent = { d->w, d->h, 1 } };
    T.vkCmdCopyBufferToImage(cb, g_bytes.buf, d->img, d->layout, 1, &rd);
    /* the next copy writes the buffer after this one read it */
    VkMemoryBarrier2 mb2 = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                             .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                             .srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
                             .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                             .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT };
    VkDependencyInfo di2 = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                             .pMemoryBarriers = &mb2 };
    T.vkCmdPipelineBarrier2(cb, &di2);
    hle_surf_written(d);
    HLE_RUN_STATIC(unsigned, s_told, 0)
    if (s_told++ < 4) {
        hle_log("xbased-hle-back", "byte copy: surface %u's bytes (%ux%u fmt %d) into %u (%ux%u fmt %d)", s->id,
                s->w, s->h, (int)s->fmt, d->id, d->w, d->h, (int)d->fmt);
    }
}

/* CopyRects between two images: an exact copy when the formats match, else
 * a blit that converts (colour only). Rectangles scale with the images. */
static void cmd_copy(const HleCmdCopy *c)
{
    close_pass_why(PE_COPY);
    HleVkSurf *s = hle_surf_get(c->src), *d = hle_surf_get(c->dst);
    HleVkSurf *so = s && s->d.parent ? hle_surf_get(s->d.parent) : s;
    const char *why = !s || !d || !so ? "no surface" :
                      !hle_surf_ensure(s) || !hle_surf_ensure(d) ? "no image" :
                      so->layout == VK_IMAGE_LAYOUT_UNDEFINED ? "source never rendered" :
                      s->img == d->img ? "same image" :
                      s->aspect != d->aspect ? "depth and colour" :
                      s->fmt != d->fmt && !(s->aspect & VK_IMAGE_ASPECT_COLOR_BIT) ?
                      "depth formats differ" : NULL;
    if (why) {
        if (g_back.st.copy_skips++ < 8) {
            hle_log("xbased-hle-back", "copy %u -> %u skipped: %s", c->src, c->dst, why);
        }
        return;
    }
    if (c->bytes) {
        copy_bytes(s, d);
        return;
    }
    VkImageCopy2 cr[HLE_CMD_MAX_RECTS];
    VkImageBlit2 br[HLE_CMD_MAX_RECTS];
    VkImageSubresourceLayers ss = { s->aspect, s->d.parent ? s->d.level : 0,
                                    s->d.parent ? s->d.face : 0, 1 };
    VkImageSubresourceLayers ds = { d->aspect, d->d.parent ? d->d.level : c->dst_level,
                                    d->d.parent ? d->d.face : 0, 1 };
    int32_t k = (int32_t)s->scale, kd = (int32_t)d->scale;
    if (k != kd && !(s->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {
        /* depth at two scales: a blit, which a depth format needn't take */
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g_hvk.phys, s->fmt, &fp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        if ((fp.optimalTilingFeatures & need) != need) {
            if (g_back.st.copy_skips++ < 8) {
                hle_log("xbased-hle-back", "copy %u -> %u skipped: no depth blits", c->src, c->dst);
            }
            return;
        }
    }
    uint32_t n = 0;
    for (uint32_t i = 0; i < c->nrects && i < HLE_CMD_MAX_RECTS; i++) {
        const HleRect *r = &c->rect[i];
        int32_t w = MIN(MIN(r->x2, (int32_t)s->w / k) - r->x1, (int32_t)d->w / kd - c->x[i]);
        int32_t h = MIN(MIN(r->y2, (int32_t)s->h / k) - r->y1, (int32_t)d->h / kd - c->y[i]);
        if (r->x1 < 0 || r->y1 < 0 || c->x[i] < 0 || c->y[i] < 0 || w <= 0 || h <= 0) {
            continue;
        }
        cr[n] = (VkImageCopy2){
            .sType = VK_STRUCTURE_TYPE_IMAGE_COPY_2,
            .srcSubresource = ss, .srcOffset = { r->x1 * k, r->y1 * k, 0 },
            .dstSubresource = ds, .dstOffset = { c->x[i] * k, c->y[i] * k, 0 },
            .extent = { (uint32_t)(w * k), (uint32_t)(h * k), 1 } };
        br[n] = (VkImageBlit2){
            .sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2,
            .srcSubresource = ss,
            .srcOffsets = { { r->x1 * k, r->y1 * k, 0 }, { (r->x1 + w) * k, (r->y1 + h) * k, 1 } },
            .dstSubresource = ds,
            .dstOffsets = { { c->x[i] * kd, c->y[i] * kd, 0 },
                            { (c->x[i] + w) * kd, (c->y[i] + h) * kd, 1 } } };
        n++;
    }
    if (!n) {
        return;
    }
    VkCommandBuffer cb = cb_get();
    if (c->mix) {
        const char *no = s->aspect & VK_IMAGE_ASPECT_COLOR_BIT ? hle_mix_pass(cb, g_back.cur, s, d, n, br, c->mix) :
                                                                "depth";
        if (no) {
            if (g_back.st.copy_skips++ < 8) {
                hle_log("xbased-hle-back", "copy %u -> %u skipped: not mixed (%s)", c->src, c->dst, no);
            }
            return;
        }
        hle_surf_written(d);
        return;
    }
    hle_surf_transition(cb, s, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    hle_surf_level_dst(cb, d, d->d.parent ? 0 : c->dst_level);    /* (a level of its own: mips_of_targets) */
    hle_surf_written(d);
    if (s->fmt == d->fmt && k == kd) {
        VkCopyImageInfo2 ci = {
            .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2,
            .srcImage = s->img, .srcImageLayout = s->layout,
            .dstImage = d->img, .dstImageLayout = d->layout,
            .regionCount = n, .pRegions = cr };
        T.vkCmdCopyImage2(cb, &ci);
    } else {
        VkBlitImageInfo2 bi = {
            .sType = VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2,
            .srcImage = s->img, .srcImageLayout = s->layout,
            .dstImage = d->img, .dstImageLayout = d->layout,
            .regionCount = n, .pRegions = br, .filter = VK_FILTER_NEAREST };
        T.vkCmdBlitImage2(cb, &bi);
    }
}

/* Texels the CPU wrote into guest memory, into a surface's image at its
 * scale: CopyRects from a surface that has no image, a target the title
 * locked and wrote (DOA2 Ultimate copies its persisted display into the
 * back buffer of the device it just Reset). Each rectangle goes through a
 * guest-size scratch image, blitted up. */
static void cmd_upload(const HleCmdUpload *c)
{
    close_pass();
    HleVkSurf *d = hle_surf_get(c->dst);
    const char *why = !d ? "no surface" : !c->arena ? "no arena copy" : d->d.parent ? "a level or face" : !hle_surf_ensure(d) ? "no image" :
                      !(d->aspect & VK_IMAGE_ASPECT_COLOR_BIT) ? "not colour" :
                      !d->texel_bytes || c->pitch % d->texel_bytes ? "pitch" : NULL;
    int32_t k = d ? (int32_t)MAX(d->scale, 1u) : 1, n = 0;
    VkCommandBuffer cb = why ? VK_NULL_HANDLE : cb_get();
    for (uint32_t i = 0; !why && i < c->nrects && i < HLE_CMD_MAX_RECTS; i++) {
        const HleRect *r = &c->rect[i];
        int32_t w = MIN(r->x2 - r->x1, (int32_t)d->w / k - c->x[i]);
        int32_t h = MIN(r->y2 - r->y1, (int32_t)d->h / k - c->y[i]);
        if (r->x1 < 0 || r->y1 < 0 || c->x[i] < 0 || c->y[i] < 0 || w <= 0 || h <= 0) {
            continue;
        }
        /* (rounded up: the rows the CPU wrote are a few more or less each
         * time, and each size is an image of its own) */
        VkImage tmp = hle_surf_scratch(d->fmt, (uint32_t)w, ((uint32_t)h + 31) & ~31u);
        if (!tmp) {
            why = "no scratch image";
            break;
        }
        hle_img_barrier(cb, tmp, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        /* the rows' copy in the arena (from lo) */
        const uint32_t at = c->pa + (uint32_t)r->y1 * c->pitch + (uint32_t)r->x1 * d->texel_bytes;
        VkBufferImageCopy bc = {
            .bufferOffset = (VkDeviceSize)(c->arena - 1) + (at - c->lo),
            .bufferRowLength = c->pitch / d->texel_bytes,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageExtent = { (uint32_t)w, (uint32_t)h, 1 } };
        T.vkCmdCopyBufferToImage(cb, g_harena.buf, tmp,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
        hle_img_barrier(cb, tmp, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        hle_surf_transition(cb, d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit2 br = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2,
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .srcOffsets = { { 0, 0, 0 }, { w, h, 1 } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .dstOffsets = { { c->x[i] * k, c->y[i] * k, 0 },
                            { (c->x[i] + w) * k, (c->y[i] + h) * k, 1 } } };
        VkBlitImageInfo2 bi = {
            .sType = VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2,
            .srcImage = tmp, .srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .dstImage = d->img, .dstImageLayout = d->layout,
            .regionCount = 1, .pRegions = &br, .filter = VK_FILTER_NEAREST };
        T.vkCmdBlitImage2(cb, &bi);
        n++;
    }
    if (why) {
        if (g_back.st.upload_skips++ < 8) {
            hle_log("xbased-hle-back", "upload into %u skipped: %s", c->dst, why);
        }
        return;
    }
    if (n) {
        hle_surf_written(d);
    }
}

static void cmd_zread(const HleCmdZRead *c)
{
    HleVkSurf *s = hle_surf_get(c->src), *d = hle_surf_get(c->dst);
    if (s && d && d->img && d->zr_src == c->src && d->zr_gen == s->wgen &&
        !memcmp(d->zr_map, c->map, 4) && d->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        return;                         /* the depth buffer is unchanged since */
    }
    if (s && d && d->img && d->wgen > s->wgen) {
        /* The memory's last writer was the texture's own image (a copy or
         * an upload into it), not the depth buffer: it holds the texels.
         * Splinter Cell copies the screen into a texture over its depth
         * buffer's memory (CopyRects of the front buffer) and cross-fades
         * from it to the mission briefing after a level loads; converting
         * the depth would overwrite the copy. */
        return;
    }
    close_pass();
    const char *why = !s || !d ? "no surface" :
                      !hle_surf_ensure(s) || !hle_surf_ensure(d) ? "no image" :
                      s->layout == VK_IMAGE_LAYOUT_UNDEFINED ? "depth never rendered" :
                      !(s->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? "no stencil" :
                      !(d->aspect & VK_IMAGE_ASPECT_COLOR_BIT) ? "not colour" :
                      hle_zread_pass(cb_get(), g_back.cur, s, d, c->map);
    if (why) {
        if (g_back.st.zread_skips++ < 8) {
            hle_log("xbased-hle-back", "zread %u -> %u skipped: %s", c->src, c->dst, why);
        }
        return;
    }
    if (d->zr_src != c->src) {
        hle_log("xbased-hle-back", "zread: texture %u reads depth surface %u (%ux%u fmt %d)",
                c->dst, c->src, s->w, s->h, (int)s->fmt);
    }
    d->zr_src = c->src;
    d->zr_gen = s->wgen;
    memcpy(d->zr_map, c->map, 4);
    rtd_snap(c->dst);                   /* debug.xbased.rtdump: what the texture samples */
}

static void cmd_zwrite(const HleCmdZWrite *c)
{
    HleVkSurf *s = hle_surf_get(c->src), *d = hle_surf_get(c->dst);
    if (!s || !d || s->wgen <= d->wgen) {
        return;                         /* the depth buffer is newer (or the same) */
    }
    close_pass();
    const char *why = !hle_surf_ensure(s) || !hle_surf_ensure(d) ? "no image" :
                      s->layout == VK_IMAGE_LAYOUT_UNDEFINED ? "colour never rendered" :
                      !(s->aspect & VK_IMAGE_ASPECT_COLOR_BIT) || s->texel_bytes != 4 ?
                      "not 32-bit colour" :
                      !(d->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? "not depth" :
                      hle_zwrite_pass(cb_get(), g_back.cur, s, d, c->stencil != 0);
    if (why) {
        if (g_back.st.zread_skips++ < 8) {
            hle_log("xbased-hle-back", "zwrite %u -> %u skipped: %s", c->src, c->dst, why);
        }
        return;
    }
    hle_surf_written(d);
    HLE_RUN_STATIC(unsigned, s_logged, 0)
    if (!s_logged++) {
        hle_log("xbased-hle-back", "zwrite: colour surface %u's words (%ux%u at %ux) as depth surface %u's "
                "%s (%ux%u at %ux; first logged)", c->src, s->w / MAX(s->scale, 1u), s->h / MAX(s->scale, 1u),
                s->scale, c->dst, c->stencil ? "stencil" : "depth", d->w / MAX(d->scale, 1u),
                d->h / MAX(d->scale, 1u), d->scale);
    }
}

uint64_t hle_back_swap_count(void)
{
    return g_back.st.swaps;
}

bool hle_back_capture_armed(void)
{
    return g_pix.active || g_pix.next;
}

bool hle_back_vis_query_open(void)
{
    return g_vis.in_pass >= 0;
}

uint64_t hle_back_submits(void)
{
    return g_back.st.submits;
}

static void cmd_run_end(const HleCmdRunEnd *c);

static void dispatch(const HleCmdHdr *h)
{
    const void *p = hle_cmd_payload(h);
    switch (h->op) {
    case HLE_OP_STATE: case HLE_OP_STATE_PART: case HLE_OP_VIEWPORT: case HLE_OP_VSH:
    case HLE_OP_OBJ_CREATE: case HLE_OP_KICK: case HLE_OP_DRAW:
        break;
    default:
        hle_back_breaks++;
        break;
    }
    switch (h->op) {
    case HLE_OP_DEVICE_CREATE:  cmd_device(p, false); break;
    case HLE_OP_DEVICE_RESET:   cmd_device(p, true); break;
    case HLE_OP_OBJ_CREATE:
        hle_draw_forget_tex(((const HleCmdObj *)p)->s.id);
        hle_surf_define(&((const HleCmdObj *)p)->s);
        break;
    case HLE_OP_OBJ_DESTROY: {
        const HleCmdObjDestroy *d = p;
        if (d->id == g_back.rt || d->id == g_back.ds) {
            close_pass();
        }
        /* d->after (front end: last value + 1) predicts the next submission;
         * parking ties the destroy to the submit that actually closes the
         * open recording, whatever value it carries. */
        hle_surf_destroy_after(d->id, g_back.recording ? HLE_SURF_PARKED : d->after);
        hle_draw_forget_tex(d->id);     /* its uploaded texture, if any */
        hle_draw_forget_surf(d->id);
        break;
    }
    case HLE_OP_SET_RT:   cmd_set_rt(p); break;
    case HLE_OP_VIEWPORT: g_back.vp = *(const HleCmdViewport *)p; break;
    case HLE_OP_CLEAR:
        cmd_clear(p);
        if (g_pix.active) {
            pix_after(NULL);
        }
        break;
    case HLE_OP_SWAP:     cmd_swap(p); break;
    case HLE_OP_KICK:
        if (((const HleCmdFence *)p)->value) {
            pend_boundary(((const HleCmdFence *)p)->value);
        } else {
            close_pass();       /* debug (debug.xbased.kick=3): the pass split alone */
        }
        break;
    case HLE_OP_READBACK: cmd_readback(p); break;
    case HLE_OP_UPLOAD:   cmd_upload(p); break;
    case HLE_OP_STATE:    hle_draw_cmd_state(p); break;
    case HLE_OP_STATE_PART: hle_draw_cmd_state_part(p); break;
    case HLE_OP_GAMMA:    cmd_gamma(p); break;
    case HLE_OP_OVERLAY:  cmd_overlay(p); break;
    case HLE_OP_COPY:     cmd_copy(p); break;
    case HLE_OP_ZREAD:    cmd_zread(p); break;
    case HLE_OP_ZWRITE:   cmd_zwrite(p); break;
    case HLE_OP_VSH:      hle_draw_cmd_vsh(p); break;
    case HLE_OP_VIS_BEGIN:
        g_vis.active = true;
        g_vis.nparts = 0;
        g_vis.in_pass = -1;
        break;
    case HLE_OP_VIS_END:  cmd_vis_end(p); break;
    case HLE_OP_RUN_END:  cmd_run_end(p); break;
    case HLE_OP_TEX:
        close_pass_why(PE_TEX);                 /* uploads never split a pass */
        hle_draw_cmd_tex(p, cb_get());
        break;
    case HLE_OP_DRAW: {
        /* a draw reading the target it renders: the pass renders in
         * RENDERING_LOCAL_READ (reopened once when it was not) */
        unsigned fb = hle_draw_fb_stages(p, g_back.rt);
        HleVkSurf *fbrt = fb ? hle_surf_get(g_back.rt) : NULL;
        if (fbrt && !fbrt->general && !fbrt->local_read) {
            fbrt->local_read = true;
            close_pass_why(PE_LREAD);
        } else if (fbrt && g_back.pass_open && g_back.pass_loop) {
            close_pass_why(PE_LREAD);            /* (a feedback loop's pass: not in local read) */
        }
        /* an EQUAL pass reading the depth buffer (hle_draw_zeq): the same */
        unsigned zq = hle_draw_zeq(p, g_back.ds);
        HleVkSurf *zds = zq ? hle_surf_get(g_back.ds) : NULL;
        if (zds && !zds->general && !zds->local_read) {
            zds->local_read = true;
            close_pass_why(PE_LREAD);
        }
        /* stages reading the depth buffer the draw is tested against: a copy
         * of it, made outside the pass */
        const unsigned zsnap = hle_draw_zsnap_needed(p, g_back.ds);
        if (zsnap > 1 || (zsnap && g_back.pend_clear)) {
            close_pass_why(PE_COPY);
            hle_draw_zsnap(cb_get(), hle_surf_get(g_back.ds));
        } else if (zsnap) {
            hle_draw_zsnap(NULL, hle_surf_get(g_back.ds));
        }
        if (hle_draw_tex_needs_prep(p, g_back.rt)) {
            close_pass_why(PE_PREP);             /* sampled render targets change layout */
            VkCommandBuffer pcb = cb_get();
            hle_draw_tex_prep(p, g_back.rt, pcb, g_back.cur);
        }
        /* combiner stages reading the target at their own coordinates: a
         * copy of it, made outside the pass */
        bool snap = hle_draw_snap_needed(p, g_back.rt);
        /* or the target itself: a pass in its feedback loop layout, opened after
         * whatever the pass before drew or cleared (a clear still pending in a
         * pass of its own first), the earlier writes then seen wherever the
         * stages read (vk/surf.c hle_surf_transition) */
        const bool loop = snap && !fbrt && hle_draw_loop_ok(p, g_back.rt);
        if (loop) {
            if (g_back.pass_open ? !g_back.pass_loop || g_back.pass_used : g_back.pend_clear) {
                close_pass_why(PE_LOOP);
            }
            g_back.want_loop = true;
            hle_draw_loop_begin(g_back.rt);
            snap = false;
        }
        if (snap) {
            close_pass_why(PE_COPY);
            hle_draw_snap(cb_get(), hle_surf_get(g_back.rt), p);
        }
        if (g_hle_gpucut == 3) {
            if (!g_back.pass_open) {
                open_pass(true);        /* debug: the passes alone, no draw state */
            }
        } else if (g_back.pass_open || open_pass(hle_draw_lrz_off())) {
            vis_draw(g_back.fr[g_back.cur].cb);
            /* (the pass's depth buffer: open_pass may have made it again at
             * the target's scale, not yet read in its pass) */
            HleVkSurf *zpd = zds ? hle_surf_get(g_back.ds) : NULL;
            VkImageView zv = zpd && (zpd->general || zpd->local_read) ? hle_zread_depth_view(zpd)
                                                                      : VK_NULL_HANDLE;
            if (fbrt || zv) {
                /* the depth read waits for the pass's depth writes since the last */
                bool zbar = zv && zpd->wgen != g_back.zeq_wgen;
                hle_draw_fb_bind(g_back.fr[g_back.cur].cb, fbrt, zpd, zv, zbar);
                if (zbar) {
                    g_back.zeq_wgen = zpd->wgen;
                }
                g_pt.fb++;
            }
            g_hle_zeq = zv ? zq : 0;
            hle_draw_cmd_draw(p, g_back.fr[g_back.cur].cb, g_back.rt, g_back.ds, &g_back.vp);
            g_back.st.draws++;
            g_back.pass_used = true;
            if (g_pix.active) {
                pix_after(p);
            }
        } else {
            draw_nopass();
        }
        if (snap) {
            hle_draw_snap_end();
        }
        if (zsnap) {
            hle_draw_zsnap_end();
        }
        if (loop) {
            hle_draw_loop_end();
            g_back.want_loop = false;
        }
        break;
    }
    default:
        hle_log("xbased-hle-back", "unknown op %u (len %u)", h->op, h->len);
        break;
    }
}

void hle_wait_line(const volatile uint32_t *p, uint32_t seen)
{
    nc_wait_line(p, seen);
}

/* After draining: up to ~200 us waiting for the producer's next publish, in
 * WFE on the ring head (its store clears the exclusive monitor; interrupts
 * and the timer event stream bound each WFE), before sleeping on the kick
 * event. While the vCPU emits draws every few microseconds the render thread
 * never sleeps, so its commits never pay a futex wake. */
static bool ring_wait_brief(HleRing *r, uint32_t seen)
{
    /* x86: the same wait on the head's line, in AMD's MONITORX/MWAITX
     * (Zen) or Intel's UMONITOR/UMWAIT (WAITPKG), else PAUSE. Returning at
     * once, the render thread slept after every draw and each commit paid
     * a wake (Conker uncapped: 40 thousand a second, 12% of the decoder). */
    const int64_t t0 = hle_now_ns();
    for (;;) {
        if (__atomic_load_n(&r->head, __ATOMIC_ACQUIRE) != seen) {
            return true;
        }
        if (hle_atomic_read(&g_pend.urgent)) {
            return false;
        }
        nc_wait_line(&r->head, seen);
        if (hle_now_ns() - t0 > 200000) {
            return false;
        }
    }
}

/* What finished GPU work frees: destroyed surfaces, retired textures and
 * visibility slots (only when the timeline moved). */
static void reap(void)
{
    static uint64_t reaped = UINT64_MAX;    /* (the timeline's: it only moves on, from run to run) */
    uint64_t done = hle_tl_completed();
    if (done != reaped) {
        reaped = done;
        hle_surf_reap(done);
        hle_draw_tex_reap(done);
        vis_reap(done);
    } else if (hle_draw_tex_due()) {
        hle_draw_tex_reap(done);        /* the ones left by the last look (#588) */
    }
}

/* (render thread, inside a draw) the records after the current one: the
 * state, the targets and the viewport each draw will have, its key taken in a
 * dry run (draw.c hle_draw_dry), the programs they load known. From where the
 * last look stopped while that is still ahead (the front end publishes more
 * as the render thread builds), else from the current record; at most 4096
 * draws and 4 ms a look. */
static struct {
    bool valid;
    uint32_t at;                        /* the ring position the last look stopped at */
    uint32_t rt, ds;
    HleCmdViewport vp;
} g_ahd;

void hle_back_ahead(void)
{
    HleRing *r = hle_fe_ring();
    uint32_t head, start = hle_ring_ahead_start(r, &head);
    /* (positions grow without bound and wrap: the distances decide) */
    const bool resume = g_ahd.valid && (int32_t)(g_ahd.at - start) >= 0 && (int32_t)(head - g_ahd.at) >= 0;
    uint32_t at = resume ? g_ahd.at : start;
    uint32_t rt = resume ? g_ahd.rt : g_back.rt, ds = resume ? g_ahd.ds : g_back.ds;
    HleCmdViewport vp = resume ? g_ahd.vp : g_back.vp;
    if (at == head) {
        return;
    }
    const int64_t t0 = hle_now_ns();
    unsigned draws = 0;
    hle_draw_ahead_begin(resume);
    const HleCmdHdr *h;
    uint32_t here = at;
    bool device = false;                /* (a device record: the next look starts over) */
    while (draws < 4096 && (h = hle_ring_ahead_next(r, &at, head)) != NULL) {
        const void *p = hle_cmd_payload(h);
        bool end = false;
        if (h->op == HLE_OP_DEVICE_CREATE || h->op == HLE_OP_DEVICE_RESET || h->op == HLE_OP_RUN_END) {
            device = true;              /* (a run's end: nothing of it looked at past there) */
            break;
        }
        switch (h->op) {
        case HLE_OP_STATE:      hle_draw_cmd_state(p); break;
        case HLE_OP_STATE_PART: hle_draw_cmd_state_part(p); break;
        case HLE_OP_SET_RT:     rt = ((const HleCmdSetRt *)p)->rt; ds = ((const HleCmdSetRt *)p)->ds; break;
        case HLE_OP_VIEWPORT:   vp = *(const HleCmdViewport *)p; break;
        case HLE_OP_VSH:        hle_draw_cmd_vsh(p); break;
        case HLE_OP_TEX:        hle_draw_ahead_tex(p); break;
        case HLE_OP_DRAW:
            hle_draw_dry(p, rt, ds, &vp);
            end = !(++draws & 63) && hle_now_ns() - t0 > 4000000;
            break;
        default:
            break;
        }
        here = at;
        if (end) {
            break;
        }
    }
    hle_draw_ahead_end();
    g_ahd.valid = !device;
    g_ahd.at = here;
    g_ahd.rt = rt;
    g_ahd.ds = ds;
    g_ahd.vp = vp;
}

static void *render_thread(void *opaque)
{
    HleRing *r = hle_fe_ring();
    hle_hitch_thread(HLE_HT_RENDER);
    for (;;) {
        hle_event_reset(&g_back.kick);
        const HleCmdHdr *h;
        int64_t t0 = hle_prof_begin();
        while ((h = hle_ring_peek(r)) != NULL) {
            if (unlikely(hle_vk_lost())) {
                /* nothing goes to a lost device: the ring drains (the
                 * front end's waits on the timeline all return; a run's
                 * end is answered, nothing of the device touched) */
                if (h->op == HLE_OP_RUN_END) {
                    hle_sem_post(&g_back.ended);
                }
                hle_ring_consume(r);
                continue;
            }
            dispatch(h);
            hle_ring_consume(r);
            g_back.st.cmds++;
            pend_age_check();
            if (!(g_back.st.cmds & 1023)) {
                /* a ring that never drains (DOA2 uncapped at 400 frames a
                 * second, a target chain made and dropped every frame) must
                 * still free: the surface table filled in a second */
                reap();
            }
        }
        hle_prof_end(HLE_PROF_BACK, t0);
        reap();
        uint32_t seen = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
        if (hle_ring_peek(r) || ring_wait_brief(r, seen)) {
            continue;
        }
        if (g_dry_hold && g_pend.n && !hle_atomic_read(&g_pend.urgent) &&
            hle_now_ns() - g_pend.since < g_pend_ns) {
            continue;                   /* debug: held until it ages (WFE waits above) */
        }
        if (!hle_vk_lost()) {
            pend_flush();               /* the ring ran dry: submit what waits */
        }
        if (hle_ring_peek(r)) {
            continue;
        }
        /* asleep from here: a commit sets the event only now (hle_back_kick),
         * and the ring is checked again after the flag (a publish before it
         * is seen here, one after it sets the event) */
        __atomic_store_n(&g_back.sleeping, 1, __ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (hle_ring_peek(r)) {
            __atomic_store_n(&g_back.sleeping, 0, __ATOMIC_RELAXED);
            continue;
        }
        uint32_t pa = hle_hitch_enter(HLE_ACT_IDLE);
        hle_event_wait(&g_back.kick);
        __atomic_store_n(&g_back.sleeping, 0, __ATOMIC_RELAXED);
        hle_hitch_leave(pa);
    }
    return NULL;
}

/* Whether a draw may join strips with primitive restart (HleCmdDraw.restart) */
bool hle_back_restart_ok(void)
{
    return g_hvk.caps.eds2;
}

/* What of the first picture needs no device, made beside it: the shader
 * compiler's tables (60 ms here) and the presenter's shaders. The dashboard
 * waited for them after the device, longer than for anything else of ours
 * (#831). */
static void *warm_thread(void *arg)
{
    (void)arg;
    hle_glsl_warm();
    hle_present_warm();
    return NULL;
}

/* Once a process (nc_hle_gpu_init at the app's start, else the first run's
 * hle_back_start): the device, the presenter's readiness, the upload arena,
 * the landing buffer, the ring, the timeline and its watcher, the draw
 * state's device objects, the command pools and the render thread. All of
 * it is kept for the process on purpose: the presenter and the app's
 * overlay draw with the device between runs too, and the threads wait with
 * nothing of a run to touch (a run's end empties their tables: cmd_run_end). */
int hle_back_init(void)
{
    if (g_back.running) {
        return 0;
    }
    if (g_back.init_err) {
        return g_back.init_err;         /* (tried: the host can't, the same each time) */
    }
    HleThread warm;
    hle_thread_create(&warm, "hle.warm", warm_thread, NULL, HLE_THREAD_DETACHED);
    int r = hle_vk_init();
    if (r) {
        if (r == -1 && !g_hle_unavailable[0]) {
            snprintf(g_hle_unavailable, sizeof(g_hle_unavailable),
                     "%s can't create a Vulkan device", g_hvk.props.deviceName[0] ?
                     g_hvk.props.deviceName : "this GPU");
        }
        g_back.init_err = r;
        return r;
    }
    /* DXT decoded on the way in (no BC: pbres.c) takes four to eight times the
     * bytes. 64 MiB: 007 Everything or Nothing's courtyard took 80 MiB a frame,
     * and 32 had the decoder waiting on the GPU for room every frame; larger
     * ran slower (the copies' cache, 39 fps at 128 and 256 against 43, #429) */
    const char *what = hle_vk_arena_init(g_hvk.caps.bc ? 64u << 20 : 128u << 20) ? "the upload arena" :
                       hle_vk_land_init(16u << 20) ? "the readback buffer" :
                       hle_fe_init() ? "the front end" :
                       hle_tl_init(on_complete) ? "the timeline" :
                       hle_draw_init() ? "the draw state" : NULL;
    if (what) {
        hle_log("xbased-hle-back", "back end init failed: %s", what);
        snprintf(g_hle_unavailable, sizeof(g_hle_unavailable), "%s can't set up %s",
                 g_hvk.props.deviceName, what);
        g_back.init_err = -3;
        return -3;
    }
    for (unsigned i = 0; i < HLE_FRAMES; i++) {
        VkCommandPoolCreateInfo pci = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = g_hvk.qfam };
        T.vkCreateCommandPool(g_hvk.dev, &pci, NULL, &g_back.fr[i].pool);
        VkCommandBufferAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = g_back.fr[i].pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
        T.vkAllocateCommandBuffers(g_hvk.dev, &ai, &g_back.fr[i].cb);
    }
    hle_event_init(&g_back.kick, false);
    hle_sem_init(&g_back.ended, 0);
    hle_barrier_set_waiter(hle_tl_completed, hle_tl_wait);
    hle_thread_create(&g_back.thread, "hle.render", render_thread, NULL,
                       HLE_THREAD_DETACHED);
    g_back.running = true;
    hle_batch_init();
    hle_disp_setup();
    hle_vk_set_ready();                 /* the window's presenter may start */
    hle_zcheck_start();
    hle_log("xbased-hle-back", "back end started");
    return 0;
}

/* A run's title (hle_pbd_start, before its decoder: the render thread has
 * nothing of the run yet): the device if there is none, the options the
 * game may set read again, the title's caches opened and its recorded
 * pipelines built. Once a run. */
int hle_back_start(void)
{
    int r = hle_back_init();
    if (r || g_back.title_on) {
        return r;
    }
    g_back.title_on = true;
    hle_quirks_title();
    hle_zcheck_take();
    hle_disp_gamma_reset();             /* (the last run's ramp) */
    hle_draw_left_wait();
    hle_draw_title();
    /* before the decoder and the game: the pipeline table is this thread's
     * until then */
    hle_draw_prebuild();
    return 0;
}

void hle_back_warm(void)
{
    if (g_back.running && !g_back.title_on) {
        hle_draw_warm();
    }
}

/* (app thread, the decoder gone: the ring is this thread's) a run's end
 * record, waited for */
static void run_end_post(uint32_t stage)
{
    HleCmdRunEnd *c = hle_fe_begin(HLE_OP_RUN_END, sizeof(*c));
    c->value = stage == 0 ? hle_fe_next_value() : 0;
    c->stage = stage;
    hle_fe_commit();
    hle_back_kick();
    while (!hle_sem_timedwait(&g_back.ended, 250)) {
        void (*stuck)(void) = nc_core_end_stuck;
        if (stuck) {
            stuck();
        }
        hle_back_kick();
    }
}

void hle_back_run_stop(void)
{
    if (g_back.running) {
        run_end_post(0);
    }
}

void hle_back_run_end(void)
{
    if (!g_back.running) {
        return;
    }
    run_end_post(1);
    g_back.title_on = false;
}

/* (render thread) a run's end: stage 0 its work submitted and done, its
 * landings and reports in guest memory; stage 1 its objects let go of and
 * the back end's state as a new process has it (cmd_run_end's list). */
static void cmd_run_end(const HleCmdRunEnd *c)
{
    if (c->stage == 0) {
        pend_flush();
        submit(c->value);
        hle_tl_wait(c->value);          /* (the watcher's landings made) */
        reap();                         /* the visibility tests' reports written */
        hle_sem_post(&g_back.ended);
        return;
    }
    flush_idle();
    reap();
    g_vis.active = false;
    g_vis.in_pass = -1;
    g_vis.nparts = 0;
    g_vis.npend = 0;
    g_vis.blk_first = g_vis.blk_n = 0;
    g_vis.ring_lost = 0;
    g_vis.lost = 0;
    g_vis_dbg.all = -1;
    g_vis_dbg.nlog = 0;
    g_vis_dbg.off = false;
    hle_draw_run_end();
    hle_surf_run_end();
    hle_disp_run_end();
    g_back.rt = g_back.ds = 0;
    g_back.pass_open = false;
    g_back.zeq_wgen = 0;
    g_back.pass_loop = g_back.pass_used = g_back.want_loop = false;
    g_back.pend_clear = false;
    g_back.pend_flags = g_back.pend_s = 0;
    memset(&g_back.vp, 0, sizeof(g_back.vp));
    g_back.present_id = 0;
    g_back.warned_partial = false;
    memset(&g_back.st, 0, sizeof(g_back.st));
    memset(&g_pend, 0, sizeof(g_pend));
    g_pend_ns = HLE_PEND_NS;
    g_dry_hold = false;
    memset(g_pe, 0, sizeof(g_pe));
    g_pt.open = false;
    memset(g_pt.n, 0, sizeof(g_pt.n));
    g_pt.ord = 0;
    memset(g_pt.sum, 0, sizeof(g_pt.sum));
    memset(g_gput.armed, 0, sizeof(g_gput.armed));
    g_gput.ns = g_gput.n = g_gput.max_ns = 0;
    g_rtd.next = false;
    g_rtd.poll = 0;
    g_pix.next = false;
    g_pix.poll = 0;
    memset(&g_ovl, 0, sizeof(g_ovl));   /* (its image kept: made again for another size) */
    g_gamma.identity = true;
    g_gamma.off = -1;
    memset(&g_ahd, 0, sizeof(g_ahd));
    hle_back_breaks = 0;
    hle_sem_post(&g_back.ended);
}

/* The process about to end (a quit, a relaunch, a state loaded): what the
 * pipeline record and cache hold since their last write (once a second, once
 * a minute) written now, and what a game over already left on its way to
 * the disk. On the Xbox the cache's write also keeps Dozen's compiled
 * pipeline states (vk/pcache.c); a run under a minute kept none. */
#define SAVE_WAIT_MS 5000
void hle_back_save_caches(void)
{
    const int64_t t0 = g_get_monotonic_time();
    if (g_back.running) {
        hle_pipe_flush(true);
        hle_pcache_save(true);
        hle_pcache_own_save();
    }
    const bool all = hle_pcache_writes_wait(SAVE_WAIT_MS);
    if (g_back.running || !all) {
        hle_log("xbased-hle-pipe", "caches %s at the end in %.0f ms", all ? "written" : "NOT all written",
                (g_get_monotonic_time() - t0) / 1000.0);
    }
}

/* A commit (hle_fe_commit, its ring publish before): the event only for a
 * render thread going to sleep. Set at every commit, its mutex was ~6 % of
 * the push-buffer decoder's time (Blinx), the render thread mostly awake
 * (draining the ring, or waiting briefly on it). */
void hle_back_kick(void)
{
    if (g_back.running) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&g_back.sleeping, __ATOMIC_SEQ_CST)) {
            hle_event_set(&g_back.kick);
        }
    }
}

void hle_back_urgent(void)
{
    if (g_back.running) {
        hle_atomic_set(&g_pend.urgent, 1);
#if defined(__aarch64__)
        __asm__ volatile("sev" ::: "memory");  /* out of ring_wait_brief's WFE */
#endif
        hle_event_set(&g_back.kick);
    }
}

void hle_back_draw_diag(void)
{
    hle_draw_ff_diag();
}

