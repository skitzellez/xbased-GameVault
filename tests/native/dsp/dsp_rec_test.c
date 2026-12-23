/*
 * xbased — the GP's recompiler (native/dev/apu/dsp/dsp_rec.cpp, dsp_rec_a64.cpp)
 * against the interpreter: the manual's examples and random programs, word
 * for word, then the time each takes over a filter's loop.
 *
 *   dsptest [programs [seed]]      0: no difference
 */
#include "native/dev/apu/dsp/dsp.h"
#include "native/dev/apu/dsp/dsp_cpu.h"
#include "native/dev/apu/dsp/dsp_rec.h"
#include "native/dev/apu/dsp/dsp_state.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void scratch(void *o, uint8_t *p, uint32_t a, size_t n, bool dir)
{
    (void)o, (void)a;
    if (!dir) {
        memset(p, 0, n);
    }
}

static void fifo(void *o, uint8_t *p, unsigned i, size_t n, bool dir)
{
    (void)o, (void)i;
    if (!dir) {
        memset(p, 0, n);
    }
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

/* 1000 frames of 17000 cycles of a 255-tap filter, over and over */
static double bench(void (*run)(DSPState *, int), uint64_t *sum)
{
    static const uint32_t k_fir[] = {
        0x60f400, 0x000000,     /* move #0,r0 */
        0x64f400, 0x000000,     /* move #0,r4 */
        0x06ff80, 0x000006,     /* do #255,6 */
        0xf098d2,               /* mac x0,y0,a x:(r0)+,x0 y:(r4)+,y0 */
        0x0c0000,               /* jmp 0 */
    };
    DSPState *d = dsp_init(NULL, scratch, fifo);
    d->is_gp = d->core.is_gp = true;
    memcpy(d->core.pram, k_fir, sizeof(k_fir));
    for (int i = 0; i < 0x100; i++) {
        d->core.xram[i] = (uint32_t)i * 0x3571u & 0xffffff;
        d->core.yram[i] = (uint32_t)i * 0x1d2bu & 0xffffff;
    }
    d->core.pram_gen++;
    const double t = now();
    for (int f = 0; f < 1000; f++) {
        run(d, 17000);
    }
    const double s = now() - t;
    *sum = (uint64_t)d->core.registers[DSP_REG_A1] << 24 | d->core.registers[DSP_REG_A0];
    dsp_destroy(d);
    return s;
}

int main(int argc, char **argv)
{
    const int n = argc > 1 ? atoi(argv[1]) : 5000;
    const int bad = dsp_rec_selftest(n, argc > 2 ? (uint32_t)strtoul(argv[2], NULL, 0) : 1);
    if (bad < 0) {
        printf("no recompiler here\n");
        return 2;
    }
    uint64_t a = 0, b = 0;
    const double ti = bench(dsp_run_interp, &a), tr = bench(dsp_run, &b);
    printf("%d programs and the manual's examples: %d differ\n", n, bad);
    printf("a filter's loop: interpreter %.1f ms, compiled %.1f ms (%.1f times)\n", ti * 1000, tr * 1000, ti / tr);
    return bad != 0;
}
