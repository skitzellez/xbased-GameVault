/*
 * xbased HLE GPU — the C library and the few macros the HLE code uses
 * everywhere. Every HLE source includes this first (pure modules include
 * hle_pure.h, which includes it outside the host tests). GLib's subset comes
 * from the host build's glib.h; the host core's services from host.h.
 */
#ifndef HW_XBOX_HLE_BASE_H
#define HW_XBOX_HLE_BASE_H

/* XBASED_DIAG: 1 in a build made to investigate (the run's statistics, traces
 * and monitor compiled in), 0 in every other (the build system's
 * definition; 0 where there is none). */
#ifndef XBASED_DIAG
#define XBASED_DIAG 0
#endif

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "glib.h"

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#endif
#define HLE_BUILD_BUG_ON(x) _Static_assert(!(x), "not expecting: " #x)
#ifndef likely
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#endif
#ifndef container_of
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#endif
#define ROUND_UP(n, d) (((n) + (d) - 1) & -(0 ? (n) : (d)))

/* The run the HLE serves, counted from 1 (hle.c): one more as each run ends
 * (hle_run_next), the process going on to the next. What a function keeps
 * in a static of its own belongs to the run: HLE_RUN_STATIC declares it so
 * that its first use in a later run finds its first value again, as a fresh
 * process had it. A statement in place of the declaration; two threads
 * meeting it at a run's start both write the first value. */
extern uint32_t g_hle_run;

#define HLE_RUN_STATIC(type, name, init)                                                           \
    static type name = init;                                                                       \
    static uint32_t name##_run = 1;                                                                \
    if (unlikely(name##_run != __atomic_load_n(&g_hle_run, __ATOMIC_RELAXED))) {                   \
        name##_run = __atomic_load_n(&g_hle_run, __ATOMIC_RELAXED);                                \
        name = (type)init;                                                                         \
    }

/* ... an array (dims: "[n]" or "[n][m]"), zeroed again */
#define HLE_RUN_ARRAY(type, name, dims)                                                            \
    static type name dims;                                                                         \
    static uint32_t name##_run = 1;                                                                \
    if (unlikely(name##_run != __atomic_load_n(&g_hle_run, __ATOMIC_RELAXED))) {                   \
        name##_run = __atomic_load_n(&g_hle_run, __ATOMIC_RELAXED);                                \
        memset(name, 0, sizeof(name));                                                             \
    }

/* Atomics and barriers between the HLE's threads (the guest CPU, the
 * render thread, the pipeline builders). */
#define hle_atomic_read(p) __atomic_load_n(p, __ATOMIC_RELAXED)
#define hle_atomic_set(p, v) __atomic_store_n(p, v, __ATOMIC_RELAXED)
#define hle_atomic_load_acquire(p) __atomic_load_n(p, __ATOMIC_ACQUIRE)
#define hle_atomic_inc(p) ((void)__atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST))
#define hle_atomic_dec(p) ((void)__atomic_fetch_sub(p, 1, __ATOMIC_SEQ_CST))
#define hle_atomic_cmpxchg(p, o, n)                                                                \
    ({                                                                                             \
        __typeof__(*(p)) _old = (o);                                                               \
        __atomic_compare_exchange_n(p, &_old, (n), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);     \
        _old;                                                                                      \
    })
#define hle_smp_wmb() __atomic_thread_fence(__ATOMIC_RELEASE)
#define hle_smp_rmb() __atomic_thread_fence(__ATOMIC_ACQUIRE)

/* Little-endian loads and stores from a host pointer (guest data). */
static inline uint32_t hle_ldl_le(const void *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static inline uint32_t hle_lduw_le(const void *p)
{
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}
static inline void hle_stl_le(void *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

static inline int hle_ctz32(uint32_t v)
{
    return v ? __builtin_ctz(v) : 32;
}

/* strncpy that always terminates. */
static inline void hle_strlcpy(char *dst, size_t size, const char *src)
{
    if (size) {
        size_t n = strnlen(src, size - 1);
        memcpy(dst, src, n);
        dst[n] = 0;
    }
}

static inline void *hle_memalign(size_t alignment, size_t size)
{
    void *p = NULL;
    if (posix_memalign(&p, alignment < sizeof(void *) ? sizeof(void *) : alignment, size)) {
        abort();
    }
    return p;
}

#include "hw/xbox/hle/host.h"
#include "hw/xbox/hle/util/thread.h"

#endif
