/*
 * xbased native core — the core's faults on aarch64 (Linux, Android, macOS): one SIGSEGV and
 * SIGBUS handler hands them to nc_core_fault (MMIO, the dirty tracking, a
 * title's pager, a guest's own page fault) with the signal's own ucontext,
 * as fault_win.c does with an exception's CONTEXT. Faults that aren't the
 * core's go to the previous disposition (a crash report, the default
 * action). The ucontext helpers of cpu.h live here for every backend.
 *
 * SA_NODEFER: the core leaves a handler by nc_longjmp (fault scopes), and the
 * signal must not stay blocked behind it.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "native/core/core.h"
#include "native/core/fault_a64.h"

#include <signal.h>
#include <string.h>

/* The run's core (nc_core_fault_install), NULL between runs: the handlers,
 * installed once for the process, pass every fault on then. */
static NcCore *g_fault_core;
static bool g_installed;
static struct sigaction g_old_segv, g_old_bus;

static void chain(const struct sigaction *old, int sig, siginfo_t *si, void *uc)
{
    if (old->sa_flags & SA_SIGINFO) {
        if (old->sa_sigaction) {
            old->sa_sigaction(sig, si, uc);
            return;
        }
    } else if (old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN) {
        old->sa_handler(sig);
        return;
    }
    /* the default: a crash, with the core it leaves */
    signal(sig, SIG_DFL);
    raise(sig);
}

/* The host's FPCR: a fault in translated code comes with the guest's
 * (rounding, flush to zero), which the handler's own C code mustn't run
 * with. Sigreturn puts the interrupted one back from the frame. */
static uint64_t g_host_fpcr;

static void on_signal(int sig, siginfo_t *si, void *uc)
{
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    if (fpcr != g_host_fpcr) {
        __asm__ volatile("msr fpcr, %0" ::"r"(g_host_fpcr));
    }
#if defined(__APPLE__)
    /* Darwin raises SIGBUS for an access a page's protection stops (Linux's
     * SIGSEGV): the core's faults are told apart as SIGSEGV */
    const int raised = sig;
    if (sig == SIGBUS) {
        sig = SIGSEGV;
        si->si_signo = SIGSEGV;
    }
    NcCore *const core = __atomic_load_n(&g_fault_core, __ATOMIC_ACQUIRE);
    if (core && nc_core_fault(core, sig, si, uc)) {
        return;
    }
    si->si_signo = raised;
    chain(raised == SIGBUS ? &g_old_bus : &g_old_segv, raised, si, uc);
#else
    NcCore *const core = __atomic_load_n(&g_fault_core, __ATOMIC_ACQUIRE);
    if (core && nc_core_fault(core, sig, si, uc)) {
        return;
    }
    chain(sig == SIGBUS ? &g_old_bus : &g_old_segv, sig, si, uc);
#endif
}

/* c's run from now; NULL at a run's end (before its CPU and memory go):
 * faults are nobody's until the next run's install. The handlers are
 * installed by the first call and kept for the process. */
void nc_core_fault_install(NcCore *c)
{
    __atomic_store_n(&g_fault_core, c, __ATOMIC_RELEASE);
    if (c && !g_installed) {
        __asm__ volatile("mrs %0, fpcr" : "=r"(g_host_fpcr));
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = on_signal;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, &g_old_segv);
        sigaction(SIGBUS, &sa, &g_old_bus);
        g_installed = true;
    }
}

uintptr_t nc_cpu_context_pc(const void *ucontext)
{
    return (uintptr_t)nc_a64_mc(ucontext)->pc;
}

bool nc_cpu_fault_is_write(const void *ucontext)
{
    /* ISS.WnR of a data abort */
    return (nc_a64_esr(ucontext) >> 6) & 1;
}
