/*
 * xbased HLE GPU — the rows of a linear surface the CPU wrote in memory,
 * gathered from its pages (pb/pbdraw.c coh_take_rows): runs of rows, those
 * that touch as one. Out of room, the last run reaches on over the rows
 * between it and the next (the same in memory and in the image).
 *
 * Plain functions: tests/hle/test_rowruns.c.
 */
#ifndef HW_XBOX_HLE_PB_ROWRUNS_H
#define HW_XBOX_HLE_PB_ROWRUNS_H

#include <stdint.h>

#define HLE_ROW_RUNS 8u

typedef struct HleRowRuns {
    uint32_t pitch, h;                  /* the surface's */
    unsigned n;
    struct { uint32_t y0, y1; } run[HLE_ROW_RUNS];
} HleRowRuns;

/* The rows with bytes in [lo, hi) from the surface's start */
static inline void hle_row_runs_add(HleRowRuns *r, uint32_t lo, uint32_t hi)
{
    const uint32_t y0 = lo / r->pitch, end = hi / r->pitch + (hi % r->pitch != 0), y1 = end < r->h ? end : r->h;
    if (y0 >= y1) {
        return;
    }
    if (r->n && (y0 <= r->run[r->n - 1].y1 || r->n == HLE_ROW_RUNS)) {
        if (y0 < r->run[r->n - 1].y0) {
            r->run[r->n - 1].y0 = y0;
        }
        if (y1 > r->run[r->n - 1].y1) {
            r->run[r->n - 1].y1 = y1;
        }
        return;
    }
    r->run[r->n].y0 = y0;
    r->run[r->n++].y1 = y1;
}

static inline uint32_t hle_row_runs_total(const HleRowRuns *r)
{
    uint32_t n = 0;
    for (unsigned i = 0; i < r->n; i++) {
        n += r->run[i].y1 - r->run[i].y0;
    }
    return n;
}

#endif
