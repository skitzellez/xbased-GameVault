/*
 * xbased on Linux: the thread helpers the Windows build's compat layer has
 * (nc_win_thread_name, _priority, _fastest), and what an older glibc lacks
 * (arc4random: 2.36, strlcpy: 2.38) for the release built on one.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "native/core/devenv.h"
#include "native/core/nc.h"
#include <stdint.h>
#include <sys/random.h>

#if !__GLIBC_PREREQ(2, 36)
void arc4random_buf(void *buf, size_t n)
{
    uint8_t *p = buf;
    while (n) {
        const ssize_t got = getrandom(p, n, 0);
        if (got > 0) {
            p += got;
            n -= (size_t)got;
        }
    }
}

uint32_t arc4random(void)
{
    uint32_t v;
    arc4random_buf(&v, sizeof(v));
    return v;
}

uint32_t arc4random_uniform(uint32_t bound)
{
    if (bound < 2) {
        return 0;
    }
    /* the values below 2^32 mod bound would come up once more often */
    const uint32_t min = -bound % bound;
    for (;;) {
        const uint32_t r = arc4random();
        if (r >= min) {
            return r % bound;
        }
    }
}
#endif

#if !__GLIBC_PREREQ(2, 38)
size_t strlcpy(char *dst, const char *src, size_t n)
{
    const size_t len = strlen(src);
    if (n) {
        const size_t k = len < n - 1 ? len : n - 1;
        memcpy(dst, src, k);
        dst[k] = 0;
    }
    return len;
}
#endif

void nc_win_thread_name(const char *name)
{
    char n[16];
    snprintf(n, sizeof(n), "%s", name);
    pthread_setname_np(pthread_self(), n);
}

void nc_win_thread_priority(int level)
{
#ifdef __APPLE__
    /* macOS: the thread's quality of service (which cores, how fast) */
    if (level > 0) {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    } else if (level < 0) {
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    }
#else
    (void)level;    /* raising it needs privileges on Linux; the scheduler's default */
#endif
}

/* A processor with cores of different speeds (big.LITTLE, an X core among
 * them): the calling thread kept off the slowest ones (sysfs cpu_capacity),
 * where the scheduler sometimes puts a thread that never sleeps; with all
 * cores alike, or XBASED_CPU_PIN=0, left to the scheduler. Every thread it
 * starts gets the same cores (Linux: a new thread takes its creator's), the
 * render thread and the decoder too: kept on the fastest alone, a phone's
 * one X core, they and the vCPU took turns on it, the render thread's brief
 * wait for commands (ring_wait_brief) held the core the decoder needed, and
 * Splinter Cell Pandora Tomorrow fell from 30 frames a second to 8 on a
 * Snapdragon 888 (79% of that core in the render thread, the decoder ready
 * and not running); off the slowest, 30, the render thread at 14%. One core
 * left is no better: then the scheduler's. On aarch64 only: an x86-64
 * build's threads stay as the scheduler places them. */
#if defined(__APPLE__)
/* macOS: the performance cores asked for as the thread's quality of
 * service (no affinity there); XBASED_CPU_PIN=0 leaves it as it is */
void nc_win_thread_fastest(void)
{
    const char *e = nc_devenv("XBASED_CPU_PIN");
    if (e && !strcmp(e, "0")) {
        return;
    }
    if (pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0) {
        nc_log("xbased-app", "cpu: the thread's service class user-interactive (the performance cores)");
    }
}
#elif defined(__aarch64__)
void nc_win_thread_fastest(void)
{
    const char *e = nc_devenv("XBASED_CPU_PIN");
    if (e && !strcmp(e, "0")) {
        return;
    }
    cpu_set_t allowed, fast;
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
        return;
    }
    long cap[CPU_SETSIZE];
    long best = -1, worst = -1;
    int nfast = 0;
    for (int c = 0; c < CPU_SETSIZE; c++) {
        cap[c] = -1;
        if (!CPU_ISSET(c, &allowed)) {
            continue;
        }
        char path[64];
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpu_capacity", c);
        FILE *f = fopen(path, "r");
        if (!f) {
            continue;
        }
        if (fscanf(f, "%ld", &cap[c]) != 1) {
            cap[c] = -1;
        }
        fclose(f);
        if (cap[c] > best) {
            best = cap[c];
        }
        if (cap[c] >= 0 && (worst < 0 || cap[c] < worst)) {
            worst = cap[c];
        }
    }
    if (best <= 0 || best == worst) {
        return;
    }
    CPU_ZERO(&fast);
    char list[160] = "";
    for (int c = 0; c < CPU_SETSIZE; c++) {
        if (cap[c] > worst) {
            CPU_SET(c, &fast);
            nfast++;
            const size_t at = strlen(list);
            snprintf(list + at, sizeof(list) - at, "%s%d", at ? "," : "", c);
        }
    }
    /* (two fast cores, as many mid-range phones have beside six slow ones:
     * the game's CPU, the renderer and the sound all put on them waited for
     * each other) */
    if (nfast < 3) {
        nc_log("xbased-app", "cpu: %d core%s faster than the rest (%s): the scheduler's choice", nfast,
               nfast == 1 ? "" : "s", list);
        return;
    }
    if (sched_setaffinity(0, sizeof(fast), &fast) == 0) {
        nc_log("xbased-app", "cpu: off the slowest cores, on %s (capacity up to %ld, the slowest %ld)", list, best,
               worst);
    }
}
#endif
