/*
 * xbased HLE GPU — the rows the CPU wrote, from its pages (hw/xbox/hle/pb/rowruns.h).
 */
#include "hle_test.h"

#include "hw/xbox/hle/pb/rowruns.h"

static HleRowRuns runs(uint32_t pitch, uint32_t h)
{
    return (HleRowRuns){ .pitch = pitch, .h = h };
}

/* page i of a surface that starts on one */
static void page(HleRowRuns *r, uint32_t i)
{
    hle_row_runs_add(r, i * 4096, (i + 1) * 4096);
}

static void nothing(void)
{
    HleRowRuns r = runs(2560, 960);
    HT_EQ_U32(r.n, 0);
    HT_EQ_U32(hle_row_runs_total(&r), 0);
}

/* Sega Soccer Slam's: the last five rows of 640 x 960, over four pages (the
 * first of them has the end of row 953 too) */
static void bottom(void)
{
    HleRowRuns r = runs(2560, 960);
    for (uint32_t p = 0x254e00 >> 12; p < 0x258000 >> 12; p++) {
        page(&r, p);
    }
    HT_EQ_U32(r.n, 1);
    HT_EQ_U32(r.run[0].y0, 953);
    HT_EQ_U32(r.run[0].y1, 960);
    HT_EQ_U32(hle_row_runs_total(&r), 7);
}

/* a page is a row and more: the next page's first row is this one's last */
static void neighbours(void)
{
    HleRowRuns r = runs(2560, 480);
    page(&r, 10);
    page(&r, 11);
    HT_EQ_U32(r.n, 1);
    HT_EQ_U32(r.run[0].y0, 16);
    HT_EQ_U32(r.run[0].y1, 20);
    /* rows that only touch are one run too */
    r = runs(4096, 480);
    page(&r, 3);
    page(&r, 4);
    HT_EQ_U32(r.n, 1);
    HT_EQ_U32(hle_row_runs_total(&r), 2);
}

static void apart(void)
{
    HleRowRuns r = runs(2560, 480);
    page(&r, 0);
    page(&r, 299);
    HT_EQ_U32(r.n, 2);
    HT_EQ_U32(r.run[0].y0, 0);
    HT_EQ_U32(r.run[0].y1, 2);
    HT_EQ_U32(r.run[1].y0, 478);
    HT_EQ_U32(r.run[1].y1, 480);
    HT_EQ_U32(hle_row_runs_total(&r), 4);
}

/* several rows a page */
static void narrow(void)
{
    HleRowRuns r = runs(640, 480);
    page(&r, 2);
    HT_EQ_U32(r.n, 1);
    HT_EQ_U32(r.run[0].y0, 12);
    HT_EQ_U32(r.run[0].y1, 20);
}

/* no room left: the last run takes what comes, and what lies between */
static void full(void)
{
    HleRowRuns r = runs(4096, 480);
    for (uint32_t p = 0; p < 20; p += 2) {
        page(&r, p);
    }
    HT_EQ_U32(r.n, HLE_ROW_RUNS);
    HT_EQ_U32(r.run[HLE_ROW_RUNS - 1].y0, 14);
    HT_EQ_U32(r.run[HLE_ROW_RUNS - 1].y1, 19);
    HT_EQ_U32(hle_row_runs_total(&r), 7 + 5);
}

/* bytes from before the last run's (the rows past the GPU's come last) */
static void before(void)
{
    HleRowRuns r = runs(2560, 480);
    hle_row_runs_add(&r, 470 * 2560, 472 * 2560);
    hle_row_runs_add(&r, 448 * 2560, 480 * 2560);
    HT_EQ_U32(r.n, 1);
    HT_EQ_U32(r.run[0].y0, 448);
    HT_EQ_U32(r.run[0].y1, 480);
}

/* past the surface's end: none */
static void past(void)
{
    HleRowRuns r = runs(2560, 10);
    hle_row_runs_add(&r, 9 * 2560, 30 * 2560);
    HT_EQ_U32(r.n, 1);
    HT_EQ_U32(r.run[0].y1, 10);
    r = runs(2560, 10);
    hle_row_runs_add(&r, 10 * 2560, 30 * 2560);
    HT_EQ_U32(r.n, 0);
}

int main(void)
{
    HT_RUN(nothing);
    HT_RUN(bottom);
    HT_RUN(neighbours);
    HT_RUN(apart);
    HT_RUN(narrow);
    HT_RUN(full);
    HT_RUN(before);
    HT_RUN(past);
    HT_DONE();
}
