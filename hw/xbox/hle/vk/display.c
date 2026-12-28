/*
 * xbased HLE GPU — the display images (display.h): device-local RGBA8 images
 * the render thread writes at its swaps (top row first) and the window's
 * presenter (vk/swapchain.c) samples.
 */
#include "hw/xbox/hle/base.h"
#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/hitch.h"
#include "hw/xbox/hle/vk/display.h"
#include "hw/xbox/hle/vk/back_int.h"

#define T (g_hvk.t)

enum { SLOT_FREE = 0, SLOT_PENDING, SLOT_READY, SLOT_FRONT };

typedef struct HleDispSlot {
    VkImage img;
    VkImageView view;
    VkDeviceMemory mem;
    int state;
    bool held;
    bool written;               /* its copy submitted (hle_disp_end_write) */
    uint32_t swap_id;
    uint32_t pa;                /* the guest memory it is a frame of (HleCmdSwap) */
    uint64_t value;
    uint64_t due_ns;            /* when it is due on screen (hle_disp_present_at; 0: as it comes) */
    int64_t front_ns;           /* when it was made front (0: not yet), */
    bool timed;                 /* ... and its GPU's end counted against that (gpu_ended) */
    bool early;                 /* the presenter's before its flip (hle_disp_end_write) */
    bool movie;                 /* a movie's frame (HleCmdSwap) */
} HleDispSlot;

static struct {
    HleMutex lock;
    HleCond cond;
    HleMutex use;               /* hle_disp_use_begin/end */
    bool inited;
    uint32_t w, h, gen;
    HleDispSlot s[HLE_DISP_SLOTS];
    HleDispStats st;
    bool present_late;          /* hle_disp_present_late */
    uint32_t want;              /* ... the latest swap presented before it was written */
    uint64_t want_due;          /* ... and when it is due */
    uint32_t fronts;            /* frames made front so far (hle_disp_wait_front), */
    int64_t fronts_ns;          /* the last when */
    unsigned behind;            /* frames in a row the GPU ended after their flip (gpu_ended), */
    int64_t behind_ns;          /* ... at least this long after it (0: not looked at) */
} g_disp;

/* ---- the GPU behind the flips ----
 * A frame goes to the display as the guest flips it, and the presenter's
 * pass over it is queued there and then. With the GPU done with each frame
 * by then, or some way before the next one's draws, that is right. A GPU
 * near its limit ends a frame 5 to 15 ms after its flip, the guest has
 * pushed part of the next one meanwhile, and the pass, and the present after
 * it, queued behind whatever part that was: Dead or Alive 2 Ultimate at 8x on
 * a Radeon 890M flipped every 16.7 ms, its GPU ended every frame 12.5 ms
 * later to half a millisecond, and the pictures went on screen 3 to 5 ms off
 * their beat on average, some 20. Once EARLY_AFTER frames in a row ended
 * after their flip, the presenter takes each as soon as its copy is
 * submitted, right behind it on the queue, and it shows when the GPU is done
 * with it: after its flip still, and as even as the GPU is. How long after
 * its flip counts is the presenter's to say (hle_disp_early_after), and the
 * first frame under half of that takes it back to the flips. */
#define EARLY_AFTER 8

static bool early_now(void)
{
    return g_disp.behind >= EARLY_AFTER && g_disp.behind_ns;
}

/* The slot the presenter takes: the front one, or a later one that is its
 * already. Under the lock; NULL: none. */
static HleDispSlot *shown_slot(void)
{
    HleDispSlot *f = NULL;
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        HleDispSlot *s = &g_disp.s[i];
        if (s->img && s->written && (s->state == SLOT_FRONT || (s->early && s->state != SLOT_FREE)) &&
            (!f || s->swap_id > f->swap_id)) {
            f = s;
        }
    }
    return f;
}

/* Slot s's frame off the GPU at now (0: still on it as the slot is written
 * again): how long after its flip. Under the lock. */
static void gpu_ended(HleDispSlot *s, int64_t now)
{
    if (s->timed) {
        return;
    }
    s->timed = true;
    const int64_t least = g_disp.behind >= EARLY_AFTER ? g_disp.behind_ns / 2 : g_disp.behind_ns;
    g_disp.behind = !now || (s->front_ns && now - s->front_ns >= least) ? g_disp.behind + 1 : 0;
}

static void slot_free_vk(HleDispSlot *s)
{
    if (s->view) {
        T.vkDestroyImageView(g_hvk.dev, s->view, NULL);
    }
    if (s->img) {
        T.vkDestroyImage(g_hvk.dev, s->img, NULL);
    }
    if (s->mem) {
        T.vkFreeMemory(g_hvk.dev, s->mem, NULL);
    }
    memset(s, 0, sizeof(*s));
}

static bool slot_create(HleDispSlot *s, uint32_t w, uint32_t h)
{
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (T.vkCreateImage(g_hvk.dev, &ici, NULL, &s->img) != VK_SUCCESS) {
        return false;
    }
    if (!hle_vk_image_memory(s->img, &s->mem, "memory (display)")) {
        return false;
    }
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = s->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    return T.vkCreateImageView(g_hvk.dev, &vci, NULL, &s->view) == VK_SUCCESS;
}

void hle_disp_setup(void)
{
    if (!g_disp.inited) {
        hle_mutex_init(&g_disp.lock);
        hle_cond_init(&g_disp.cond);
        hle_mutex_init(&g_disp.use);
        hle_smp_wmb();
        hle_atomic_set(&g_disp.inited, true);
    }
}

int hle_disp_init(uint32_t w, uint32_t h)
{
    hle_disp_setup();
    if (g_disp.w == w && g_disp.h == h && g_disp.s[0].img) {
        return 0;
    }
    /* the presenter's reads of the old images submitted (use), then done.
     * use is given back now and then: the window's thread waits for it, and
     * one of those reads may wait for that thread (hle_vk_idle) */
    hle_mutex_lock(&g_disp.use);
    while (hle_vk_idle(50000000ull, "the queue's end (display)") == VK_TIMEOUT) {
        hle_mutex_unlock(&g_disp.use);
        g_usleep(2000);
        hle_mutex_lock(&g_disp.use);
    }
    hle_mutex_lock(&g_disp.lock);
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        slot_free_vk(&g_disp.s[i]);
    }
    g_disp.w = w;
    g_disp.h = h;
    g_disp.gen++;
    int ok = 0;
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        if (!slot_create(&g_disp.s[i], w, h)) {
            hle_log("xbased-hle-back", "display slot %d %ux%u failed", i, w, h);
            ok = -1;
        }
    }
    if (ok) {
        /* No partial display: with no slot image, begin_write returns -1 at
         * once and SWAP skips the blit (logged), instead of looping. */
        for (int i = 0; i < HLE_DISP_SLOTS; i++) {
            slot_free_vk(&g_disp.s[i]);
        }
        hle_log("xbased-hle-back", "display disabled: slot creation failed");
    }
    hle_mutex_unlock(&g_disp.lock);
    hle_mutex_unlock(&g_disp.use);
    hle_log("xbased-hle-back", "display %ux%u gen %u (%d slots)", w, h, g_disp.gen, HLE_DISP_SLOTS);
    return ok;
}

/* The run's end (render thread, its last frames submitted and done): the
 * front picture stays on screen for the presenter, renamed swap 0 (the next
 * run's swaps count from 1 again: no present of theirs finds it, and its
 * first one lets it go), the other slots free. The images stay (made again
 * only for another size: hle_disp_init). */
void hle_disp_run_end(void)
{
    if (!hle_atomic_load_acquire(&g_disp.inited)) {
        return;
    }
    hle_mutex_lock(&g_disp.lock);
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        HleDispSlot *s = &g_disp.s[i];
        if (s->state == SLOT_FRONT && s->written) {
            s->swap_id = 0;
            s->due_ns = 0;
        } else {
            s->state = SLOT_FREE;
        }
        s->early = false;
        s->timed = true;
    }
    g_disp.behind = 0;
    g_disp.present_late = false;
    g_disp.want = 0;
    g_disp.want_due = 0;
    memset(&g_disp.st, 0, sizeof(g_disp.st));
    hle_cond_broadcast(&g_disp.cond);
    hle_mutex_unlock(&g_disp.lock);
}

/* Black from now on (the app's, between runs: back to its own screens):
 * every slot free and the generation new, which has the presenter let go
 * of the picture it holds (hle_present_frame); the ramp back to identity. */
void hle_disp_blank(void)
{
    if (!hle_atomic_load_acquire(&g_disp.inited)) {
        return;
    }
    hle_mutex_lock(&g_disp.use);        /* (no present between its look and its submit) */
    hle_mutex_lock(&g_disp.lock);
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        HleDispSlot *s = &g_disp.s[i];
        s->state = SLOT_FREE;
        s->held = false;
        s->written = false;
        s->swap_id = 0;
        s->due_ns = 0;
        s->early = false;
        s->timed = true;
    }
    g_disp.behind = 0;
    g_disp.gen++;
    g_disp.present_late = false;
    g_disp.want = 0;
    g_disp.want_due = 0;
    hle_cond_broadcast(&g_disp.cond);
    hle_mutex_unlock(&g_disp.lock);
    hle_mutex_unlock(&g_disp.use);
    hle_disp_gamma_reset();
}

void hle_disp_use_begin(void)
{
    hle_mutex_lock(&g_disp.use);
}

uint32_t hle_disp_gen(void)
{
    return g_disp.gen;
}

void hle_disp_use_end(void)
{
    hle_mutex_unlock(&g_disp.use);
}

void hle_disp_size(uint32_t *w, uint32_t *h)
{
    *w = g_disp.w;
    *h = g_disp.h;
}

VkImage hle_disp_image(int slot)
{
    return g_disp.s[slot].img;
}

/* A frame for the presenter, which may be waiting for it (hle_disp_wait_front) */
static void one_more_front(void)
{
    g_disp.fronts++;
    g_disp.fronts_ns = hle_now_ns();
    hle_cond_broadcast(&g_disp.cond);
}

/* Slot i (holding swap_id) becomes the front image; the front one before
 * and older frames not shown are let go. Under the lock. The presenter
 * takes it once its copy is submitted (hle_disp_end_write), so a front
 * slot still being written is no new frame yet. */
static void to_front(int i, uint32_t swap_id)
{
    for (int j = 0; j < HLE_DISP_SLOTS; j++) {
        HleDispSlot *o = &g_disp.s[j];
        if (j != i && (o->state == SLOT_FRONT ||
                       (o->state != SLOT_FREE && o->swap_id < swap_id))) {
            if (o->state != SLOT_FRONT) {
                g_disp.st.dropped++;
            }
            o->state = SLOT_FREE;
        }
    }
    g_disp.s[i].state = SLOT_FRONT;
    g_disp.s[i].front_ns = hle_now_ns();
    g_disp.st.presented++;
    if (g_disp.s[i].written && !g_disp.s[i].early) {
        one_more_front();
    }
    hle_hitch_frame(swap_id, HLE_FR_FRONT);
}

/* The oldest frame waiting for its flip, not in the presenter's hands nor on
 * screen before it (early); of those drawn over by a frame at pa, when given.
 * -1: none. Under the lock. */
static int slot_waiting(uint32_t pa)
{
    const HleDispSlot *shown = pa ? shown_slot() : NULL;
    int pick = -1;
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        const HleDispSlot *s = &g_disp.s[i];
        if ((s->state == SLOT_PENDING || s->state == SLOT_READY) && !s->held && (!pa || (s->pa == pa && s != shown)) &&
            (pick < 0 || s->swap_id < g_disp.s[pick].swap_id)) {
            pick = i;
        }
    }
    return pick;
}

int hle_disp_begin_write(uint32_t swap_id, uint64_t value, uint32_t pa, bool movie)
{
    HLE_RUN_STATIC(unsigned, s_none, 0)
    HLE_RUN_STATIC(unsigned, s_let_go, 0)
    hle_mutex_lock(&g_disp.lock);
    int pick = -1;
    bool any = false;
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        any |= g_disp.s[i].img != VK_NULL_HANDLE;
    }
    if (!any) {                       /* display disabled (init failed) */
        hle_mutex_unlock(&g_disp.lock);
        return -1;
    }
    /* bounded: ~300 ms, then give up on this frame rather than hang the
     * render thread (all slots held or in flight). The bounds are time: the
     * condition is signalled at every UI release (60 Hz) and present, and
     * counting wakeups dropped the next frame due on screen after two UI
     * frames, which the vblank then could not present (frames skipped,
     * runs of them under load). */
    int64_t t0 = g_get_monotonic_time();
    for (;;) {
        /* a free slot: one the presenter let go of is written after its
         * reads (the one queue orders them: the blit's barrier) */
        for (int i = 0; i < HLE_DISP_SLOTS && pick < 0; i++) {
            const HleDispSlot *s = &g_disp.s[i];
            if (s->img && s->state == SLOT_FREE && !s->held) {
                pick = i;
            }
        }
        /* none: a frame waiting that the console never shows now, this one
         * drawn over it in its memory, or flipped to already. Its flip waited
         * for instead may not come: the title's D3D lost it, or its CPU is
         * waiting for the GPU's work behind this very swap (#782) */
        const bool flipped = g_disp.present_late && swap_id <= g_disp.want;
        if (pick < 0 && (pa || flipped) && (pick = slot_waiting(flipped ? 0 : pa)) >= 0) {
            g_disp.st.dropped++;
        }
        int64_t waited = g_get_monotonic_time() - t0;
        if (pick >= 0 || waited >= 300000) {
            break;
        }
        if (waited >= 100000) {
            /* nothing presented for 100 ms (guest paused?): drop the oldest
             * unpresented frame instead of stalling the render thread */
            pick = slot_waiting(0);
            if (pick >= 0) {
                g_disp.st.dropped++;
                if (s_let_go++ < 4) {
                    hle_log("xbased-hle-back", "display: no flip in the %d ms swap %u waited for a slot: swap %u let go",
                            (int)(waited / 1000), swap_id, g_disp.s[pick].swap_id);
                }
                break;
            }
        }
        g_disp.st.write_waits++;
        const uint32_t was = hle_hitch_enter(HLE_ACT_DISPLAY);
        hle_cond_timedwait(&g_disp.cond, &g_disp.lock, 50);
        hle_hitch_leave(was);
    }
    if (pick >= 0) {
        HleDispSlot *s = &g_disp.s[pick];
        s->state = SLOT_PENDING;          /* reserved: nobody else picks it */
        s->written = false;
        gpu_ended(s, 0);
        s->swap_id = swap_id;
        s->pa = pa;
        hle_hitch_frame(swap_id, HLE_FR_WRITE);
        s->value = value;
        s->due_ns = 0;
        s->front_ns = 0;
        s->timed = s->early = false;
        s->movie = movie;
        g_disp.st.written++;
        if (g_disp.present_late && swap_id <= g_disp.want) {
            s->due_ns = swap_id == g_disp.want ? g_disp.want_due : 0;
            to_front(pick, swap_id);      /* presented already */
        }
    } else if (s_none++ < 8) {
        hle_log("xbased-hle-back", "display: no free slot for swap %u (frame skipped)",
                swap_id);
    }
    hle_mutex_unlock(&g_disp.lock);
    return pick;
}

void hle_disp_end_write(int slot)
{
    hle_mutex_lock(&g_disp.lock);
    HleDispSlot *s = &g_disp.s[slot];
    s->written = true;
    s->early = s->state == SLOT_PENDING && early_now();
    if (s->state == SLOT_FRONT || s->early) {
        one_more_front();                 /* presented while it was written: shown now */
    }
    hle_mutex_unlock(&g_disp.lock);
}

void hle_disp_on_complete(uint64_t completed)
{
    if (!g_disp.inited) {
        return;
    }
    hle_mutex_lock(&g_disp.lock);
    const int64_t now = hle_now_ns();
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        if (g_disp.s[i].img && g_disp.s[i].value <= completed) {
            gpu_ended(&g_disp.s[i], now);
        }
        if (g_disp.s[i].state == SLOT_PENDING && g_disp.s[i].value <= completed) {
            g_disp.s[i].state = SLOT_READY;
            hle_hitch_frame(g_disp.s[i].swap_id, HLE_FR_READY);
        }
    }
    hle_mutex_unlock(&g_disp.lock);
}

void hle_disp_present_late(bool on)
{
    hle_mutex_lock(&g_disp.lock);
    g_disp.present_late = on;
    g_disp.want = 0;
    hle_mutex_unlock(&g_disp.lock);
}

bool hle_disp_present(uint32_t swap_id)
{
    return hle_disp_present_at(swap_id, 0);
}

bool hle_disp_present_at(uint32_t swap_id, uint64_t due_ns)
{
    bool found = false;
    if (!g_disp.inited) {
        return false;
    }
    hle_mutex_lock(&g_disp.lock);
    for (int i = 0; i < HLE_DISP_SLOTS; i++) {
        HleDispSlot *s = &g_disp.s[i];
        if (s->state != SLOT_FREE && s->swap_id == swap_id) {
            s->due_ns = due_ns;
            to_front(i, swap_id);
            found = true;
            break;
        }
    }
    if (!found && g_disp.present_late && swap_id > g_disp.want) {
        g_disp.want = swap_id;            /* applies when the frame is written */
        g_disp.want_due = due_ns;
    }
    hle_cond_broadcast(&g_disp.cond);
    hle_mutex_unlock(&g_disp.lock);
    return found;
}

bool hle_disp_acquire(HleDispFrame *f)
{
    bool found = false;
    uint32_t shown = 0;
    if (!hle_atomic_load_acquire(&g_disp.inited)) {
        return false;
    }
    hle_mutex_lock(&g_disp.lock);
    HleDispSlot *s = shown_slot();
    if (s) {
        HLE_RUN_STATIC(uint32_t, s_last_shown, 0)
        if (s->swap_id != s_last_shown) {
            s_last_shown = s->swap_id;
            shown = s_last_shown;
        }
        s->held = true;
        *f = (HleDispFrame){ (int)(s - g_disp.s), g_disp.gen, s->swap_id, g_disp.w, g_disp.h, s->value, s->img,
                             s->view, s->due_ns, s->movie };
        found = true;
    }
    hle_mutex_unlock(&g_disp.lock);
    if (shown) {
        hle_hitch_frame(shown, HLE_FR_SHOWN);   /* a new frame on screen */
    }
    return found;
}

void hle_disp_release(int slot)
{
    hle_mutex_lock(&g_disp.lock);
    g_disp.s[slot].held = false;
    hle_cond_broadcast(&g_disp.cond);
    hle_mutex_unlock(&g_disp.lock);
}

void hle_disp_early_after(int64_t ns)
{
    HLE_RUN_STATIC(bool, s_on, false)
    HLE_RUN_STATIC(unsigned, s_told, 0)
    if (!hle_atomic_load_acquire(&g_disp.inited)) {
        return;
    }
    hle_mutex_lock(&g_disp.lock);
    g_disp.behind_ns = ns;
    const bool on = early_now(), turned = on != s_on;
    s_on = on;
    hle_mutex_unlock(&g_disp.lock);
    if (turned && s_told++ < 8) {
        hle_log("xbased-hle-back", "present: %s", on ? "the GPU ends each frame well after its flip: shown as it's "
                "done, queued behind it at once" : "frames go out as they are flipped");
    }
}

HleDispStats hle_disp_stats(void)
{
    return g_disp.st;
}

/* The ramp, written by the render thread alone and read by the consumer: a
 * sequence count, odd while a ramp is being written. */
static struct {
    uint8_t rgb[3][256];
    bool identity;
    uint32_t seq;
    bool by_consumer;
} g_gamma = { .identity = true };

void hle_disp_gamma_by_consumer(bool on)
{
    hle_atomic_set(&g_gamma.by_consumer, on);
}

bool hle_disp_gamma_consumer(void)
{
    return hle_atomic_read(&g_gamma.by_consumer);
}

void hle_disp_set_gamma(const uint8_t rgb[3][256], bool identity)
{
    if (identity && g_gamma.identity) {
        return;
    }
    hle_atomic_set(&g_gamma.seq, g_gamma.seq + 1);
    hle_smp_wmb();
    memcpy(g_gamma.rgb, rgb, sizeof(g_gamma.rgb));
    g_gamma.identity = identity;
    hle_smp_wmb();
    hle_atomic_set(&g_gamma.seq, g_gamma.seq + 1);
}

/* No ramp (a run's start, the app's screens): the last run's gone. Not
 * while a render thread's swap may set one (between runs). */
void hle_disp_gamma_reset(void)
{
    static const uint8_t k_none[3][256];
    hle_disp_set_gamma(k_none, true);
}

uint32_t hle_disp_gamma_seq(void)
{
    return hle_atomic_load_acquire(&g_gamma.seq);
}

bool hle_disp_wait_front(uint32_t seen, int ms)
{
    if (!hle_atomic_load_acquire(&g_disp.inited)) {
        return false;
    }
    hle_mutex_lock(&g_disp.lock);
    if (g_disp.fronts == seen && ms > 0) {
        hle_cond_timedwait(&g_disp.cond, &g_disp.lock, ms);
    }
    const bool fresh = g_disp.fronts != seen;
    hle_mutex_unlock(&g_disp.lock);
    return fresh;
}

bool hle_disp_front(HleDispLook *l)
{
    *l = (HleDispLook){ 0 };
    if (!hle_atomic_load_acquire(&g_disp.inited)) {
        return false;
    }
    hle_mutex_lock(&g_disp.lock);
    const HleDispSlot *s = shown_slot();
    if (s) {
        l->gen = g_disp.gen;
        l->swap_id = s->swap_id;
    }
    l->fronts = g_disp.fronts;
    l->came_ns = (uint64_t)g_disp.fronts_ns;
    hle_mutex_unlock(&g_disp.lock);
    return s != NULL;
}

bool hle_disp_gamma(uint8_t rgb[3][256], bool *identity, uint32_t *gen)
{
    const uint32_t s0 = hle_atomic_load_acquire(&g_gamma.seq);
    if ((s0 & 1) || s0 == *gen) {
        return false;                   /* being written, or unchanged */
    }
    memcpy(rgb, g_gamma.rgb, sizeof(g_gamma.rgb));
    *identity = g_gamma.identity;
    hle_smp_rmb();
    if (hle_atomic_read(&g_gamma.seq) != s0) {
        return false;                   /* rewritten meanwhile: next time */
    }
    *gen = s0;
    return true;
}
