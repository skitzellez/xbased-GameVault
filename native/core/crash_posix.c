/*
 * xbased native core — a crash nobody handled on Linux, Android and macOS:
 * where, and the frames under it, in the log, as fault_win.c's on_crash
 * writes on Windows. The log of an Android crash just ended (#876), and the
 * note of a driver crash in a pipeline build (nc_crash_hook) was never made
 * there.
 *
 * Installed as the app starts, before the core's own SIGSEGV and SIGBUS
 * handlers (fault_a64.c, compat/linux/seh.c), which pass on the faults that
 * aren't theirs. The signal then goes to who had it before: the system's own
 * report (Android's tombstone) or the core dump.
 *
 * The lines are put together on the stack and written straight to the log's
 * file: the heap or a stream's lock may be what broke. An alarm ends the
 * process should this get stuck all the same.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "native/core/core.h"

#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <unwind.h>
#if defined(__aarch64__)
#include "native/core/fault_a64.h"
#else
#include <ucontext.h>
#endif

static const int k_sig[] = {SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGFPE, SIGTRAP};
#define N_SIG ((int)(sizeof(k_sig) / sizeof(k_sig[0])))
static struct sigaction g_old[N_SIG];
static int g_crashing;

static void line_out(const char *s, int n, int cap)
{
    n = n < 0 ? 0 : n < cap ? n : cap - 1;
    if (write(STDERR_FILENO, s, (size_t)n) < 0) {
        return;
    }
}

static void frame_out(const char *what, int k, uintptr_t pc)
{
    char s[400];
    Dl_info d;
    memset(&d, 0, sizeof(d));
    const bool have = dladdr((void *)pc, &d) && d.dli_fname;
    const char *base = have ? strrchr(d.dli_fname, '/') : NULL;
    int n;
    if (!have) {
        n = snprintf(s, sizeof(s), "xbased-native: crash:   %s%d %p\n", what, k, (void *)pc);
    } else if (d.dli_sname) {
        n = snprintf(s, sizeof(s), "xbased-native: crash:   %s%d %.80s+%llx (%.160s+%llx)\n", what, k,
                     base ? base + 1 : d.dli_fname, (unsigned long long)(pc - (uintptr_t)d.dli_fbase), d.dli_sname,
                     (unsigned long long)(pc - (uintptr_t)d.dli_saddr));
    } else {
        n = snprintf(s, sizeof(s), "xbased-native: crash:   %s%d %.80s+%llx\n", what, k, base ? base + 1 : d.dli_fname,
                     (unsigned long long)(pc - (uintptr_t)d.dli_fbase));
    }
    line_out(s, n, (int)sizeof(s));
}

static _Unwind_Reason_Code on_frame(struct _Unwind_Context *c, void *ud)
{
    int *const k = ud;
    const uintptr_t pc = (uintptr_t)_Unwind_GetIP(c);
    if (!pc || *k >= 40) {
        return _URC_END_OF_STACK;
    }
    frame_out("#", (*k)++, pc);
    return _URC_NO_REASON;
}

static void on_crash(int sig, siginfo_t *si, void *uc)
{
    int at = 0;
    while (at < N_SIG && k_sig[at] != sig) {
        at++;
    }
    if (!__atomic_exchange_n(&g_crashing, 1, __ATOMIC_ACQ_REL)) {
        signal(SIGALRM, SIG_DFL);
        alarm(10);
#if defined(__aarch64__)
        const uintptr_t pc = (uintptr_t)nc_a64_mc(uc)->pc, lr = (uintptr_t)nc_a64_mc(uc)->regs[30];
#else
        const uintptr_t pc = (uintptr_t)((const ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP], lr = 0;
#endif
        char s[240], name[32] = "?";
#if !defined(__ANDROID__) || __ANDROID_API__ >= 26
        pthread_getname_np(pthread_self(), name, sizeof(name));
#endif
        const int n = snprintf(s, sizeof(s), "xbased-native: crash: signal %d (code %d) at %p, address %p, thread %s\n",
                               sig, si ? si->si_code : 0, (void *)pc, si ? si->si_addr : NULL, name);
        line_out(s, n, (int)sizeof(s));
        frame_out("at ", 0, pc);
        if (lr) {
            frame_out("from ", 0, lr);
        }
        int k = 0;
        _Unwind_Backtrace(on_frame, &k);
        if (nc_crash_hook) {
            nc_crash_hook();            /* a driver crash in a shader build: noted (drvcrash.h) */
        }
        alarm(0);
    } else {
        sleep(2);                       /* (another thread's, while the first is told) */
    }
    /* to who had it before: the instruction faults again, a signal sent is
     * sent again */
    if (at < N_SIG) {
        sigaction(sig, &g_old[at], NULL);
    } else {
        signal(sig, SIG_DFL);
    }
    if (!si || si->si_code <= 0) {
        raise(sig);
    }
}

void nc_crash_install(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int i = 0; i < N_SIG; i++) {
        sigaction(k_sig[i], &sa, &g_old[i]);
    }
}
