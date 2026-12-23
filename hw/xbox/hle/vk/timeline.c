/*
 * xbased HLE GPU — timeline semaphore = GPU time; watcher thread publishes
 * completions and drives the GPU-progress interrupt.
 */
#include "hw/xbox/hle/base.h"

#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/hitch.h"
#include "hw/xbox/hle/mem/barrier.h"
#include "hw/xbox/hle/mem/guestmem.h"
#include "hw/xbox/hle/tex/xg_swizzle.h"
#include "hw/xbox/hle/vk/back_int.h"
#include "hw/xbox/hle/mem/pageuse.h"
#include "hw/xbox/hle/vk/guest_ram.h"
#include "hw/xbox/hle/vk/quirks.h"

#include "hw/xbox/hle/prop.h"
#include <time.h>

#define T (g_hvk.t)

static struct {
    VkSemaphore sem;
    uint64_t submitted, completed, timeouts;
    HleThread thread;
    HleEvent ev;
    void (*on_complete)(uint64_t);
} g_tl;

/* Landings in guest memory, each made once the GPU reaches its value and
 * before any thread sees that value, in the order they were queued (a copy
 * queued behind the landing it reads): a readback's rows (hle_tl_land:
 * without zero-copy guest RAM; dropped unless the back end recorded its
 * copy: the image held nothing newer, guest memory stays), a target's
 * texels swizzled into its memory (hle_tl_land_swz), a copy between guest
 * memory (hle_tl_land_copy, a 2D blit's), or a note (hle_tl_land_note) */
enum { LAND_ROWS, LAND_SWZ, LAND_COPY, LAND_NOTE };
#define LAND_MAX 256
typedef struct LandEnt {
    uint64_t value;
    uint8_t kind;
    bool copied;                        /* ROWS, SWZ: the back end recorded the GPU's copy */
    bool freed;                         /* its memory was freed since (hle_tl_land_freed) */
    uint32_t off, pa, len;              /* from off (the landing buffer; COPY: guest RAM) to pa */
    uint32_t pitch, row, rows;          /* ROWS: as the GPU wrote them; COPY: the source's pitch */
    uint32_t w, h, bpp;                 /* SWZ */
    uint32_t dpitch;                    /* COPY */
    HleLandDone done;
    uint32_t token;
    bool keep_hot;                      /* ROWS, SWZ: its bytes on hot edge pages stay
                                           (land_edges), */
    uint32_t need_pa, need_len;         /* ... but for these (a new target's over it) */
} LandEnt;
static struct {
    HleMutex lock;
    LandEnt q[LAND_MAX];
    unsigned n;
    uint64_t landed;                    /* the value land() last went through (completed
                                           follows it: publish) */
} g_land;

static void land_one(const LandEnt *e);

/* A target's bytes on the edge pages it shares with other data, [pa, pa +
 * len) of each (0: none), where those pages are hot (mem/barrier.c): the
 * guest's accesses to the other data there came so often that no guard
 * closes them any more, and the target's bytes there are neither guarded
 * nor tracked. A landing the guest's store into the target's memory asked
 * for (keep_hot: the guest writes that memory) leaves them as they are, its
 * stores there unseen; one a read asked for lands them (the guest wants the
 * image: Forza Motorsport's menus read a 768 x 768 target drawn each frame
 * whose last page is hot). Forza keeps its textures and render targets in
 * one heap of its own: back in the menus it decompresses a 4 MiB texture
 * over the faces of the cube its cars reflected in a race, each face's
 * first 640 bytes on a page with the face before it. Its stores there one
 * by one made those pages hot, and it wrote each face's first bytes (zeros
 * over zeros, no count or hash of them moved) before it reached the face's
 * own pages: the face's landing put the cube's texels over them, the
 * texture's checksum failed, and the game stopped on its dirty disc screen
 * after a few races (#595). */
static void land_edges(const LandEnt *e, uint32_t epa[2], uint32_t elen[2])
{
    const uint32_t end = e->pa + e->len, p0 = e->pa & ~4095u, pl = (end - 1) & ~4095u;
    elen[0] = elen[1] = 0;
    if ((e->pa & 4095 || (p0 == pl && (end & 4095))) && hle_barrier_page_hot(p0)) {
        epa[0] = e->pa;
        elen[0] = MIN(end, p0 + 4096) - e->pa;
    }
    if (pl != p0 && (end & 4095) && hle_barrier_page_hot(pl)) {
        epa[1] = pl;
        elen[1] = end - pl;
    }
}

/* The guest's bytes [pa, pa + len) on a hot edge page back where a landing
 * wrote, but for those of the new target it landed for (need): that one's
 * first upload takes them (pb/pbdraw.c coh_land_over) */
static void land_keep(const LandEnt *e, uint8_t *dst, uint32_t pa, uint32_t len, const uint8_t *keep)
{
    const uint32_t end = pa + len, nlo = e->need_pa, nhi = e->need_pa + e->need_len;
    if (!e->need_len || nhi <= pa || nlo >= end) {
        memcpy(dst + (pa - e->pa), keep, len);
        return;
    }
    if (nlo > pa) {
        memcpy(dst + (pa - e->pa), keep, nlo - pa);
    }
    if (nhi < end) {
        memcpy(dst + (nhi - e->pa), keep + (nhi - pa), end - nhi);
    }
}

/* One whose value land() went through already lands at once (its own
 * landings, older, are in) */
static bool land_add(const LandEnt *e)
{
    bool ok = true;
    hle_mutex_lock(&g_land.lock);
    if (e->value <= g_land.landed) {
        land_one(e);
    } else if (g_land.n < LAND_MAX) {
        g_land.q[g_land.n] = *e;
        hle_atomic_set(&g_land.n, g_land.n + 1);
    } else {
        ok = false;
    }
    hle_mutex_unlock(&g_land.lock);
    return ok;
}

bool hle_tl_land_room(unsigned n)
{
    return hle_atomic_read(&g_land.n) + n <= LAND_MAX;
}

uint64_t hle_tl_land_oldest(void)
{
    uint64_t v = 0;
    hle_mutex_lock(&g_land.lock);
    for (unsigned i = 0; i < g_land.n; i++) {
        v = !v || g_land.q[i].value < v ? g_land.q[i].value : v;
    }
    hle_mutex_unlock(&g_land.lock);
    return v;
}

bool hle_tl_land(uint64_t value, uint32_t arena_off, uint32_t pa, uint32_t len, bool keep_hot,
                 uint32_t need_pa, uint32_t need_len)
{
    const LandEnt e = { .value = value, .kind = LAND_ROWS, .off = arena_off, .pa = pa, .len = len,
                        .keep_hot = keep_hot, .need_pa = need_pa, .need_len = need_len };
    return land_add(&e);
}

bool hle_tl_land_swz(uint64_t value, uint32_t off, uint32_t pa, uint32_t w, uint32_t h, uint32_t bpp,
                     HleLandDone done, uint32_t token, bool keep_hot, uint32_t need_pa, uint32_t need_len)
{
    const LandEnt e = { .value = value, .kind = LAND_SWZ, .off = off, .pa = pa, .len = w * h * bpp,
                        .w = w, .h = h, .bpp = bpp, .done = done, .token = token, .keep_hot = keep_hot,
                        .need_pa = need_pa, .need_len = need_len };
    return land_add(&e);
}

bool hle_tl_land_copy(uint64_t value, uint32_t spa, uint32_t spitch, uint32_t dpa, uint32_t dpitch,
                      uint32_t row, uint32_t rows, HleLandDone done, uint32_t token)
{
    const LandEnt e = { .value = value, .kind = LAND_COPY, .off = spa, .pa = dpa, .pitch = spitch,
                        .dpitch = dpitch, .row = row, .rows = rows, .done = done, .token = token };
    return land_add(&e);
}

bool hle_tl_land_note(uint64_t value, HleLandDone done, uint32_t token)
{
    const LandEnt e = { .value = value, .kind = LAND_NOTE, .done = done, .token = token };
    return land_add(&e);
}

void hle_tl_land_copied(uint32_t arena_off, uint32_t pitch, uint32_t row, uint32_t rows)
{
    hle_mutex_lock(&g_land.lock);
    for (unsigned i = 0; i < g_land.n; i++) {
        LandEnt *e = &g_land.q[i];
        if (e->off != arena_off || e->copied || (e->kind != LAND_ROWS && e->kind != LAND_SWZ)) {
            continue;
        }
        if (e->kind == LAND_SWZ || (rows && (uint64_t)pitch * (rows - 1) + row <= e->len)) {
            e->pitch = pitch;
            e->row = row;
            e->rows = rows;
            e->copied = true;
        }
    }
    hle_mutex_unlock(&g_land.lock);
}

/* Guest memory [pa, pa + len) was freed: what is queued to land in it lands
 * nowhere (its done hears "not landed"). A landing waits for the host GPU,
 * well behind the title's view of the NV2A: a small target's writeback at
 * its unbind goes with the next submission, and a title that frees the
 * target meanwhile has other things in those pages by the time it lands
 * (its heap's: the old image over them was a heap that fell apart some
 * allocations later). */
void hle_tl_land_freed(uint32_t pa, uint32_t len)
{
    if (!len || !hle_atomic_read(&g_land.n)) {
        return;
    }
    unsigned n = 0;
    hle_mutex_lock(&g_land.lock);
    for (unsigned i = 0; i < g_land.n; i++) {
        LandEnt *e = &g_land.q[i];
        const uint64_t span = e->kind == LAND_NOTE ? 0 :
                              e->kind != LAND_COPY ? e->len :
                              e->rows ? (uint64_t)e->dpitch * (e->rows - 1) + e->row : 0;
        if (!e->freed && hle_ranges_overlap(e->pa, span, pa, len)) {
            e->freed = true;
            n++;
        }
    }
    hle_mutex_unlock(&g_land.lock);
    HLE_RUN_STATIC(unsigned, s_logged, 0);
    if (n && s_logged < 8) {
        s_logged++;
        hle_log("xbased-hle-back", "memory %08x+%x freed: %u landing(s) into it dropped (first 8 logged)",
                pa, len, n);
    }
}

/* The landing buffer's bytes [off, off + len) as the GPU wrote them */
static const uint8_t *land_src(uint32_t off, uint32_t len)
{
    if (g_hland.buf && !g_hland_coherent) {
        VkDeviceSize atom = MAX(g_hvk.props.limits.nonCoherentAtomSize, 1);
        VkDeviceSize lo = off / atom * atom;
        VkDeviceSize hi = (off + (VkDeviceSize)len + atom - 1) / atom * atom;
        VkMappedMemoryRange mr = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                                   .memory = g_hland.mem, .offset = lo,
                                   .size = MIN(hi, (VkDeviceSize)g_hland.alloc.size) - lo };
        T.vkInvalidateMappedMemoryRanges(g_hvk.dev, 1, &mr);
    }
    return (g_hland.buf ? g_hland.map : g_harena.map) + off;
}

static void land_one(const LandEnt *e)
{
    bool landed = e->kind == LAND_NOTE;
    if (e->freed) {
        /* nothing into memory the title gave back */
    } else if (e->kind == LAND_ROWS || e->kind == LAND_SWZ) {
        uint8_t *dst = e->copied ? hle_pa_ptr(e->pa, e->len) : NULL;
        const uint8_t *src = dst ? land_src(e->off, e->len) : NULL;
        /* its bytes on hot edge pages stay the guest's (land_edges) */
        uint8_t keep[2][4096];
        uint32_t epa[2] = { 0, 0 }, elen[2] = { 0, 0 };
        if (dst && e->keep_hot) {
            land_edges(e, epa, elen);
        }
        for (unsigned k = 0; k < 2; k++) {
            if (elen[k]) {
                memcpy(keep[k], dst + (epa[k] - e->pa), elen[k]);
                HLE_RUN_STATIC(unsigned, s_logged, 0);
                if (s_logged < 8) {
                    s_logged++;
                    hle_log("xbased-hle-back", "landing %08x+%x: its %u bytes at %08x on a hot page stay "
                            "the guest's (first 8 logged)", e->pa, e->len, elen[k], epa[k]);
                }
            }
        }
        if (dst && e->kind == LAND_ROWS) {
            for (uint32_t y = 0; y < e->rows; y++) {
                memcpy(dst + (size_t)y * e->pitch, src + (size_t)y * e->pitch, e->row);
            }
        } else if (dst) {
            const HleXgRect r = { 0, 0, e->w, e->h };
            hle_xg_swizzle_rect(src, e->w * e->bpp, &r, dst, e->w, e->h, 0, 0, e->bpp);
            hle_mem_mark_landed(e->pa, e->len);
        }
        for (unsigned k = 0; k < 2; k++) {
            if (elen[k]) {
                land_keep(e, dst, epa[k], elen[k], keep[k]);
            }
        }
        landed = dst != NULL;
    } else if (e->kind == LAND_COPY) {
        for (uint32_t y = 0; y < e->rows; y++) {
            const uint8_t *s = hle_pa_ptr(e->off + y * e->pitch, e->row);
            uint8_t *d = hle_pa_ptr(e->pa + y * e->dpitch, e->row);
            if (s && d) {
                memmove(d, s, e->row);
                hle_mem_mark_written(e->pa + y * e->dpitch, e->row);
            }
        }
        landed = true;
    }
    if (e->done) {
        e->done(e->token, landed);
    }
}

/* The landings the GPU has finished (v), in their order: whoever publishes v
 * first lands them, so a thread that sees v sees them (a CPU write the
 * readback's barrier held waits for v, so lands after them) */
static void land(uint64_t v)
{
    if (v <= __atomic_load_n(&g_land.landed, __ATOMIC_ACQUIRE)) {
        return;                         /* (a waiter publishing what was published) */
    }
    hle_mutex_lock(&g_land.lock);
    if (v > g_land.landed) {
        unsigned keep = 0;
        for (unsigned i = 0; i < g_land.n; i++) {
            if (g_land.q[i].value > v) {
                g_land.q[keep++] = g_land.q[i];
                continue;
            }
            land_one(&g_land.q[i]);
        }
        g_land.n = keep;
        hle_atomic_set(&g_land.n, keep);
        __atomic_store_n(&g_land.landed, v, __ATOMIC_RELEASE);
    }
    hle_mutex_unlock(&g_land.lock);
}

/* `completed` only moves forward. Waiters publish what they observed too, so
 * after hle_tl_wait(v) returns, hle_tl_completed() >= v on every thread; the
 * watcher alone would publish it a little later (the barrier self-test saw
 * stores ordered by the wait but `completed` still behind). */
static void publish(uint64_t v)
{
    land(v);
    uint64_t cur = hle_atomic_read(&g_tl.completed);
    while (v > cur) {
        uint64_t prev = hle_atomic_cmpxchg(&g_tl.completed, cur, v);
        if (prev == cur) {
            break;
        }
        cur = prev;
    }
}

/* A wait that failed loses the device; the log has what it waited for and
 * where the timeline stood (the loss's message names the call alone) */
static void wait_failed(VkResult r, const char *what, uint64_t value)
{
    hle_log("xbased-hle-back", "%s failed for %llu: submitted %llu, completed %llu", what,
            (unsigned long long)value, (unsigned long long)hle_atomic_read(&g_tl.submitted),
            (unsigned long long)hle_atomic_read(&g_tl.completed));
    hle_vk_lose(r, what);
}

static void *watch_thread(void *opaque)
{
    uint64_t done = 0;
    for (;;) {
        hle_event_reset(&g_tl.ev);
        if (done >= hle_atomic_read(&g_tl.submitted)) {
            hle_event_wait(&g_tl.ev);
            continue;
        }
        uint64_t want = done + 1;
        VkResult r = hle_tl_sem_wait(g_tl.sem, want, 100 * 1000 * 1000ull);
        if (r == VK_TIMEOUT) {
            if (++g_tl.timeouts % 10 == 0) {
                hle_log("xbased-hle-back", "GPU has not reached %llu for %llu s",
                        (unsigned long long)want,
                        (unsigned long long)(g_tl.timeouts / 10));
            }
            continue;
        }
        if (r != VK_SUCCESS) {
            wait_failed(r, "vkWaitSemaphores (timeline)", want);
            return NULL;
        }
        uint64_t v = 0;
        T.vkGetSemaphoreCounterValue(g_hvk.dev, g_tl.sem, &v);
        done = v;
        publish(v);
        if (g_tl.on_complete) {
            g_tl.on_complete(v);
        }
    }
    return NULL;
}

/* Waiting for a timeline value: the driver's host wait, or with no_sem_wait
 * a poll of the counter (the wait's path returned VK_ERROR_DEVICE_LOST on
 * Arm's r34p0 Bifrost driver while the counter query kept working; quirks.c).
 * The poll's half-millisecond steps cost the waiter at most that in latency;
 * the GPU work it waits for is milliseconds. */
VkResult hle_tl_sem_wait(VkSemaphore sem, uint64_t value, uint64_t timeout_ns)
{
    if (likely(!hle_quirk(HLE_QUIRK_NO_SEM_WAIT))) {
        VkSemaphoreWaitInfo wi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                                   .semaphoreCount = 1, .pSemaphores = &sem, .pValues = &value };
        return T.vkWaitSemaphores(g_hvk.dev, &wi, timeout_ns);
    }
    const int64_t end = hle_now_ns() + (int64_t)timeout_ns;
    struct timespec nap = { 0, 500 * 1000 };
    for (;;) {
        uint64_t v = 0;
        VkResult r = T.vkGetSemaphoreCounterValue(g_hvk.dev, sem, &v);
        if (r != VK_SUCCESS) {
            return r;
        }
        if (v >= value) {
            return VK_SUCCESS;
        }
        if (hle_now_ns() >= end) {
            return VK_TIMEOUT;
        }
        nanosleep(&nap, NULL);
    }
}

int hle_tl_init(void (*on_complete)(uint64_t))
{
    VkSemaphoreTypeCreateInfo ti = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0 };
    VkSemaphoreCreateInfo si = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &ti };
    if (T.vkCreateSemaphore(g_hvk.dev, &si, NULL, &g_tl.sem) != VK_SUCCESS) {
        return -1;
    }
    g_tl.on_complete = on_complete;
    hle_mutex_init(&g_land.lock);
    hle_event_init(&g_tl.ev, false);
    hle_thread_create(&g_tl.thread, "hle.timeline", watch_thread, NULL,
                       HLE_THREAD_DETACHED);
    return 0;
}

VkSemaphore hle_tl_sem(void)
{
    return g_tl.sem;
}

void hle_tl_signaled(uint64_t value)
{
    hle_atomic_set(&g_tl.submitted, value);
    hle_event_set(&g_tl.ev);
}

uint64_t hle_tl_completed(void)
{
    return hle_atomic_read(&g_tl.completed);
}

uint64_t hle_tl_submitted(void)
{
    return hle_atomic_read(&g_tl.submitted);
}

/* Every value reached: completed goes to the end of time (it only moves
 * forward), so the waits above and hle_tl_completed's readers stop waiting;
 * the readbacks queued land (with what they have). */
void hle_tl_lose(void)
{
    publish(UINT64_MAX);
    hle_event_set(&g_tl.ev);
}

void hle_tl_wait(uint64_t value)
{
    if (hle_tl_completed() >= value) {
        return;
    }
    uint32_t pa = hle_hitch_enter(HLE_ACT_GPU);
    while (hle_tl_completed() < value) {
        const VkResult r = hle_tl_sem_wait(g_tl.sem, value, 100 * 1000 * 1000ull);
        if (r != VK_SUCCESS && r != VK_TIMEOUT) {
            wait_failed(r, "vkWaitSemaphores", value);  /* completed: all (hle_tl_lose) */
        }
        uint64_t v = 0;
        T.vkGetSemaphoreCounterValue(g_hvk.dev, g_tl.sem, &v);
        publish(v);
    }
    hle_hitch_leave(pa);
}

