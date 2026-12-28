/*
 * xbased HLE GPU — which frame a flip shows (hw/xbox/hle/pb/flipq.h).
 */
#include "hle_test.h"

#include "hw/xbox/hle/pb/flipq.h"

#include <pthread.h>
#include <string.h>

#define A 0x03a84000u
#define B 0x03bb0000u
#define C 0x03cdc000u

static HleFlipq q;

static void reset(void)
{
    memset(&q, 0, sizeof(q));
}

static void swap(uint32_t id, uint32_t pa)
{
    hle_flipq_put(&q, id, pa, (int64_t)id * 1000, false);
}

/* the frame a flip shows, 0 none; those left out before it added to *out */
static unsigned g_out;

static uint32_t flip(uint32_t start, bool own, bool lead)
{
    HleFlipqFrame f;
    if (!hle_flipq_take(&q, start, own, lead, &f)) {
        return 0;
    }
    HT_EQ_INT(f.ns, (int64_t)f.id * 1000);
    g_out += f.left_out;
    return f.id;
}

static unsigned waiting(void)
{
    return hle_flipq_head(&q) - hle_flipq_tail(&q);
}

/* two buffers, a flip at each vertical blank */
static void in_step(void)
{
    reset();
    g_out = 0;
    HT_EQ_INT(flip(A, false, false), 0);
    for (uint32_t n = 1; n < 40; n++) {
        swap(n, n & 1 ? A : B);
        HT_EQ_INT(flip(n & 1 ? A : B, false, false), n);
        HT_CHECK(hle_flipq_empty(&q));
    }
    HT_EQ_INT(g_out, 0);
}

/* a flip lost: the next one shows its own frame, not the one before */
static void one_lost(void)
{
    reset();
    g_out = 0;
    swap(1, A);
    swap(2, B);
    HT_EQ_INT(flip(B, false, false), 2);
    HT_EQ_INT(g_out, 1);
    swap(3, A);
    HT_EQ_INT(flip(A, false, false), 3);
    HT_EQ_INT(g_out, 1);
}

/* D3D 5849's handlers (pbkit's flipring test program): two flips kept, a
 * third swap over the first; swaps with no stall in between lose flips, and
 * the frames shown are in step again after them */
static void lost_in_the_ring(void)
{
    struct { bool pending; uint32_t target, pa; } ring[2] = { { 0 } };
    uint32_t queued = 0, done = 0, last = 0, id = 0, shown = 0, most = 0;
    reset();
    for (uint32_t blank = 1; blank < 400; blank++) {
        const unsigned swaps = blank == 100 ? 6 : blank % 2 == 0 && waiting() < 2 ? 1 : 0;
        for (unsigned k = 0; k < swaps; k++) {
            const uint32_t pa = id & 1 ? B : A;
            last = last + 2 > blank ? last + 2 : blank + 1;
            ring[queued & 1].pending = true;
            ring[queued & 1].target = last;
            ring[queued++ & 1].pa = pa;
            swap(++id, pa);
        }
        most = waiting() > most ? waiting() : most;
        while (ring[done & 1].pending && ring[done & 1].target == blank) {
            const uint32_t n = flip(ring[done & 1].pa, false, false);
            HT_CHECK(!n || n > shown);             /* never an older one */
            shown = n ? n : shown;
            ring[done++ & 1].pending = false;
        }
        if (blank > 130) {
            HT_CHECK(id - shown <= 2);
        }
    }
    HT_CHECK(most >= 6);
    HT_CHECK(id > 100);
}

/* three buffers, one frame more ready: each its own flip */
static void three_buffers(void)
{
    static const uint32_t k[3] = { A, B, C };
    reset();
    g_out = 0;
    swap(1, k[0]);
    for (uint32_t n = 1; n < 40; n++) {
        swap(n + 1, k[n % 3]);
        HT_EQ_INT(flip(k[(n - 1) % 3], false, false), n);
        HT_EQ_INT(waiting(), 1);
    }
    HT_EQ_INT(g_out, 0);
}

/* one front buffer, every frame copied into it */
static void one_buffer(void)
{
    reset();
    g_out = 0;
    swap(1, A);
    swap(2, A);
    HT_EQ_INT(flip(A, false, false), 2);
    swap(3, A);
    HT_EQ_INT(flip(A, false, false), 3);
    HT_EQ_INT(g_out, 1);
}

/* flips done by their traps' handlers, before the frame's own swap: the
 * frame before, and the ones at a vertical blank keep that lead */
static void early(void)
{
    reset();
    g_out = 0;
    HT_EQ_INT(flip(A, true, true), 0);
    swap(1, A);
    HT_EQ_INT(flip(B, true, true), 1);
    swap(2, B);
    HT_EQ_INT(flip(A, true, true), 2);
    swap(3, A);
    swap(4, B);
    HT_EQ_INT(flip(B, false, true), 3);          /* at a blank, its frame in: the one before too */
    HT_EQ_INT(flip(A, true, true), 4);
    swap(5, A);
    HT_EQ_INT(g_out, 0);
    HT_EQ_INT(flip(A, false, true), 5);          /* none before it */
    /* one front buffer */
    swap(6, C);
    HT_EQ_INT(flip(C, false, true), 6);
    swap(7, C);
    swap(8, C);
    HT_EQ_INT(flip(C, false, true), 7);
    HT_EQ_INT(g_out, 0);
    /* more than the lead left behind goes */
    swap(9, A);
    swap(10, B);
    swap(11, A);
    HT_EQ_INT(flip(B, true, true), 11);
    HT_CHECK(g_out > 0);
}

/* a frame shown from other memory than the display is pointed at */
static void other_memory(void)
{
    reset();
    g_out = 0;
    swap(1, C);
    HT_EQ_INT(flip(A, false, false), 1);
    swap(2, 0);
    swap(3, C);
    HT_EQ_INT(flip(B, false, false), 2);         /* one more may wait */
    swap(4, C);
    swap(5, C);
    HT_EQ_INT(flip(0, false, false), 4);         /* no more than one left */
    HT_EQ_INT(flip(0, false, false), 5);
    HT_EQ_INT(g_out, 1);
}

/* swaps with no flip: the newest are kept */
static void full(void)
{
    reset();
    for (uint32_t n = 1; n <= 20; n++) {
        swap(n, n & 1 ? A : B);
    }
    HT_EQ_INT(waiting(), HLE_FLIPQ_N);
    HT_EQ_INT(hle_flipq_head(&q), 20);
    HT_EQ_INT(flip(B, false, false), 20);
    HT_CHECK(hle_flipq_empty(&q));
}

static void flipped_and_drop(void)
{
    uint32_t id = 0;
    reset();
    swap(1, A);
    HT_CHECK(!hle_flipq_take_flipped(&q, &id));
    hle_flipq_put(&q, 2, B, 0, true);
    swap(3, A);
    HT_CHECK(hle_flipq_take_flipped(&q, &id));
    HT_EQ_INT(id, 2);
    HT_EQ_INT(waiting(), 1);
    hle_flipq_drop(&q);
    HT_CHECK(hle_flipq_empty(&q));
}

/* the decode thread puts them in as the guest's flips */
#define MANY 400000u

static void *putter(void *arg)
{
    for (uint32_t n = 1; n <= MANY; n++) {
        swap(n, n & 1 ? A : B);
    }
    return NULL;
}

static void two_threads(void)
{
    pthread_t t;
    uint32_t last = 0;
    reset();
    HT_EQ_INT(pthread_create(&t, NULL, putter, NULL), 0);
    while (last < MANY - 1) {
        const uint32_t start = last & 1 ? B : A, id = flip(start, false, false);
        if (id) {
            HT_CHECK(id > last);
            HT_CHECK(id <= MANY);
            last = id;
        } else if (hle_flipq_head(&q) == MANY) {
            break;
        }
    }
    pthread_join(t, NULL);
    HT_CHECK(waiting() <= HLE_FLIPQ_N);
}

int main(void)
{
    HT_RUN(in_step);
    HT_RUN(one_lost);
    HT_RUN(lost_in_the_ring);
    HT_RUN(three_buffers);
    HT_RUN(one_buffer);
    HT_RUN(early);
    HT_RUN(other_memory);
    HT_RUN(full);
    HT_RUN(flipped_and_drop);
    HT_RUN(two_threads);
    HT_DONE();
}
