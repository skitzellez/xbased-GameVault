/*
 * xbased HLE GPU — the frames swapped (FLIP_INCREMENT_WRITE decoded) and
 * waiting for their flip, the display pointed at them. The decode thread puts
 * them in; the guest's flip, on its own thread, takes one out (now and then
 * the decode thread does too).
 *
 * The console's display shows the memory it is pointed at. So a flip shows
 * the newest frame drawn there, and what was swapped before that one is never
 * seen: the title drew over it, or its flip was lost. D3D itself loses them
 * (its handler keeps two, a third swap before the first one's blank goes over
 * it), and the console never notices, its counters being modulo 2. One frame
 * out for each flip, the oldest, as it was: every flip lost left one more
 * waiting for good, each shown that much later, and with as many as the
 * display has images (vk/display.c) the picture stopped while the game went
 * on (Double-S.T.E.A.L.: The Second Clash, after its first mission, #782).
 *
 * A flip done by its trap's handler, before the frame's own
 * FLIP_INCREMENT_WRITE (D3D's IMMEDIATE presents), is another matter: the
 * frame comes at once on the console and here only when the GPU is done with
 * it, and shown so the frames went on screen unevenly. Such a flip shows the
 * frame before instead, and while a title makes them every other flip of its
 * keeps that lead too (`lead`), or a frame would go missing each time it
 * changes over.
 *
 * Plain functions and atomics: tests/hle/test_flipq.c.
 */
#ifndef HW_XBOX_HLE_PB_FLIPQ_H
#define HW_XBOX_HLE_PB_FLIPQ_H

#include <stdbool.h>
#include <stdint.h>

#define HLE_FLIPQ_N 8u

typedef struct HleFlipq {
    uint32_t id[HLE_FLIPQ_N];           /* the swap (vk/display.h) */
    uint32_t pa[HLE_FLIPQ_N];           /* the frame's memory (0: none known) */
    int64_t ns[HLE_FLIPQ_N];            /* when it was swapped */
    bool flipped[HLE_FLIPQ_N];          /* its flip came before it */
    uint32_t head, tail;                /* swaps put in and taken out so far */
} HleFlipq;

static inline uint32_t hle_flipq_head(const HleFlipq *q)
{
    return __atomic_load_n(&q->head, __ATOMIC_ACQUIRE);
}

static inline uint32_t hle_flipq_tail(const HleFlipq *q)
{
    return __atomic_load_n(&q->tail, __ATOMIC_ACQUIRE);
}

static inline bool hle_flipq_empty(const HleFlipq *q)
{
    return hle_flipq_tail(q) == hle_flipq_head(q);
}

/* The decode thread alone. Full, the oldest goes: a title that swaps and
 * doesn't flip is shown its newest frame when it does. */
static inline void hle_flipq_put(HleFlipq *q, uint32_t id, uint32_t pa, int64_t ns, bool flipped)
{
    const uint32_t head = q->head, i = head % HLE_FLIPQ_N;
    uint32_t tail = hle_flipq_tail(q);
    while (head - tail >= HLE_FLIPQ_N &&
           !__atomic_compare_exchange_n(&q->tail, &tail, tail + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    }
    q->id[i] = id;
    q->pa[i] = pa;
    q->ns[i] = ns;
    q->flipped[i] = flipped;
    __atomic_store_n(&q->head, head + 1, __ATOMIC_SEQ_CST);
}

/* Which of the n frames waiting (pa[0] the oldest's memory) a flip to the
 * memory at start shows (n > 0). own: the frame it is for isn't among them
 * yet (it is the one being drawn): the newest there is. No frame drawn at
 * start (a title that shows another target than it flips, or a D3D that
 * points the display after it counts the flip): the oldest, and no more
 * than one left behind it. */
static inline unsigned hle_flipq_pick(const uint32_t *pa, unsigned n, uint32_t start, bool own, bool lead)
{
    if (own) {
        return n - 1;
    }
    for (unsigned i = n; start && i-- > 0;) {
        if (pa[i] == start) {
            return lead && i ? i - 1 : i;
        }
    }
    return n > 2 ? n - 2 : 0;
}

/* A flip to start takes its frame and those before it out: the frame's place
 * in the queue's count in *at (its id and time: hle_flipq_put's), false if
 * none waits. */
typedef struct HleFlipqFrame {
    uint32_t id, at;
    int64_t ns;
    unsigned left_out;                  /* frames before it, never shown */
} HleFlipqFrame;

static inline bool hle_flipq_take(HleFlipq *q, uint32_t start, bool own, bool lead, HleFlipqFrame *f)
{
    uint32_t tail = hle_flipq_tail(q);
    for (;;) {
        const uint32_t n = hle_flipq_head(q) - tail;
        if (!n) {
            return false;
        }
        if (n > HLE_FLIPQ_N) {
            tail = hle_flipq_tail(q);   /* the decode thread let the oldest go meanwhile */
            continue;
        }
        uint32_t pa[HLE_FLIPQ_N];
        for (uint32_t i = 0; i < n; i++) {
            pa[i] = q->pa[(tail + i) % HLE_FLIPQ_N];
        }
        f->left_out = hle_flipq_pick(pa, n, start, own, lead);
        f->at = tail + f->left_out;
        f->id = q->id[f->at % HLE_FLIPQ_N];
        f->ns = q->ns[f->at % HLE_FLIPQ_N];
        if (__atomic_compare_exchange_n(&q->tail, &tail, f->at + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return true;
        }
    }
}

/* The newest frame whose flip came before it, and those before it, out. */
static inline bool hle_flipq_take_flipped(HleFlipq *q, uint32_t *id)
{
    uint32_t tail = hle_flipq_tail(q), take;
    do {
        const uint32_t head = hle_flipq_head(q);
        take = head;
        for (uint32_t i = tail; i != head; i++) {
            if (q->flipped[i % HLE_FLIPQ_N]) {
                take = i;
            }
        }
        if (take == head) {
            return false;
        }
        *id = q->id[take % HLE_FLIPQ_N];
    } while (!__atomic_compare_exchange_n(&q->tail, &tail, take + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return true;
}

/* None waits any more (the decode thread). */
static inline void hle_flipq_drop(HleFlipq *q)
{
    uint32_t tail = hle_flipq_tail(q);
    const uint32_t head = hle_flipq_head(q);
    while (tail != head &&
           !__atomic_compare_exchange_n(&q->tail, &tail, head, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    }
}

#endif
