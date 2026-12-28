/*
 * xbased native core: a short wait for another thread's store, before a
 * sleep. A thread's wake takes 10 to 100 us; what one side has left is often
 * a few.
 */
#ifndef NATIVE_CORE_WAITLINE_H
#define NATIVE_CORE_WAITLINE_H

#include <stdint.h>

#if defined(__aarch64__) && defined(_WIN32)

/* A moment (a microsecond or two), or until a store to *p. No WFE: nothing
 * says Windows bounds one with the timer's event stream, and without it the
 * next interrupt may be a millisecond away. */
static inline void nc_wait_line(const volatile uint32_t *p, uint32_t seen)
{
    for (int i = 0; i < 64 && *p == seen; i++) {
        __asm__ volatile("isb" ::: "memory");
    }
}

#elif defined(__aarch64__)

/* Low power until a store to *p's line, or a moment: WFE (the store clears
 * the exclusive monitor; the timer's event stream bounds it). */
static inline void nc_wait_line(const volatile uint32_t *p, uint32_t seen)
{
    uint32_t v;
    __asm__ volatile("ldaxr %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
    if (v == seen) {
        __asm__ volatile("wfe" ::: "memory");
    }
}

#else
#include <cpuid.h>
#include <x86intrin.h>

/* 0 PAUSE, 1 MWAITX, 2 UMWAIT: what the host's user mode has */
static inline int nc_wait_line_kind(void)
{
    static int kind = -1;
    int k = __atomic_load_n(&kind, __ATOMIC_RELAXED);
    if (k < 0) {
        unsigned a, b, c, d;
        k = 0;
        if (__get_cpuid(0x80000001, &a, &b, &c, &d) && (c & (1u << 29))) {
            k = 1;
        } else if (__get_cpuid_count(7, 0, &a, &b, &c, &d) && (c & (1u << 5))) {
            k = 2;
        }
        __atomic_store_n(&kind, k, __ATOMIC_RELAXED);
    }
    return k;
}

__attribute__((target("mwaitx"))) static inline void nc_wait_mwaitx(const volatile uint32_t *p, uint32_t seen)
{
    _mm_monitorx((void *)p, 0, 0);
    if (*p == seen) {
        _mm_mwaitx(0x2, 0xF0, 20000 * 3);      /* timer enabled: ~20 us of TSC at ~3 GHz */
    }
}

__attribute__((target("waitpkg"))) static inline void nc_wait_umwait(const volatile uint32_t *p, uint32_t seen)
{
    _umonitor((void *)p);
    if (*p == seen) {
        _umwait(0, __rdtsc() + 20000 * 3);      /* C0.2 */
    }
}

/* Low power until a store to *p's line, or ~20 us: the CPU's monitor where
 * user mode has one, PAUSEs elsewhere. */
static inline void nc_wait_line(const volatile uint32_t *p, uint32_t seen)
{
    const int kind = nc_wait_line_kind();
    if (kind == 1) {
        nc_wait_mwaitx(p, seen);
    } else if (kind == 2) {
        nc_wait_umwait(p, seen);
    } else {
        for (int i = 0; i < 64 && *p == seen; i++) {
            _mm_pause();
        }
    }
}

#endif
#endif
