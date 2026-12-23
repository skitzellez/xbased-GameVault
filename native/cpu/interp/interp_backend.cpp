/*
 * xbased native core — the guest CPU (cpu.h) as the portable interpreter
 * alone (XBASED_CPU_BACKEND=interp), on any host.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The dispatch loop over interp.h: each block start not entered to bypass
 * a hook checks the frame's poll flag, and an interrupt request from
 * another thread leaves there with NC_SYSOP_INTERRUPT. A guest access that
 * faults (a device register, a dirty-tracked or a missing page) faults in
 * one of the interpreter's accessors with the frame still at the
 * instruction: the core replays the access, or takes it as the guest's
 * exception and resumes the guest at the frame's EIP, which comes back to
 * the loop with a siglongjmp.
 */
#include "native/cpu/interp/interp.h"

#ifdef __x86_64__
#include "nc_winapi.h"  /* compat/linux: a fault's CONTEXT (seh.c) */
#else
#include <ucontext.h>
#include "native/core/fault_a64.h"
#endif

#include <pthread.h>
#include <setjmp.h>

#include <cfenv>
#include <cstdlib>
#include <cstring>

struct NcCpu {
    NcInterp *ip = nullptr;
    NcFrame *frame = nullptr;
    pthread_t thread {};
    bool have_thread = false;
    sigjmp_buf resume;
};

extern "C" NcFrame *nc_cpu_frame(NcCpu *cpu)
{
    return cpu->frame;
}

extern "C" NcCpu *nc_cpu_create(const NcCpuConfig *cfg, uint32_t fs_base)
{
    auto *cpu = new NcCpu();
    cpu->ip = nc_interp_create(cfg);
    auto *f = static_cast<NcFrame *>(aligned_alloc(64, (sizeof(NcFrame) + 63) & ~(size_t)63));
    memset(f, 0, sizeof(*f));
    f->cpu = cpu;
    f->vif = 1;
    f->eflags = 0x2;
    f->fs_base = fs_base;
    f->tsc_ratio = nc_tsc_ratio_q32();
    f->cycle_offset = nc_cpu_host_cycles();
    nc_fpu_reset(f);
    f->mxcsr = 0x1F80;
    cpu->frame = f;
    nc_log("xbased-native", "cpu: interpreter, KPCR at %08x", fs_base);
    return cpu;
}

extern "C" void nc_cpu_destroy(NcCpu *cpu)
{
    if (!cpu) {
        return;
    }
    nc_interp_destroy(cpu->ip);
    free(cpu->frame);       /* (aligned_alloc's) */
    delete cpu;
}

extern "C" void nc_cpu_run(NcCpu *cpu, const NcCpuContext *c)
{
    NcFrame *f = cpu->frame;
    cpu->thread = pthread_self();
    cpu->have_thread = true;
    nc_frame_load(f, c);
    /* a guest fault the core took as the guest's (nc_cpu_fault_resume) comes back here */
    if (sigsetjmp(cpu->resume, 1)) {
        fesetround(FE_TONEAREST); /* (a fault in an instruction that had the guest's rounding) */
    }
    for (;;) {
        if (!(f->hook_bypass && f->hook_bypass == (uint32_t)f->rip) &&
            __atomic_load_n(&f->poll, __ATOMIC_RELAXED) && __atomic_exchange_n(&f->poll, 0u, __ATOMIC_ACQUIRE)) {
            nc_interp_sysop(cpu->ip, f, NC_SYSOP_INTERRUPT, 0);
            continue;
        }
        if (nc_interp_run(cpu->ip, f, &f->poll) == NC_INTERP_HALT) {
            return;
        }
    }
}

extern "C" void nc_cpu_invalidate(NcCpu *cpu, uint32_t va, uint32_t len)
{
    nc_interp_invalidate(cpu->ip, va, len);
}

extern "C" bool nc_cpu_on_own_thread(NcCpu *cpu)
{
    return cpu && cpu->have_thread && pthread_equal(pthread_self(), cpu->thread);
}

#if defined(__aarch64__)
extern "C" void nc_cpu_grp_slow(NcCpu *cpu, uintptr_t host_pc)
{
    (void)cpu;
    (void)host_pc;  /* (no translated code: its accesses are the interpreter's) */
}
#endif

extern "C" uint32_t nc_cpu_guest_eip_at(NcCpu *cpu, uintptr_t host_pc)
{
    return cpu ? (uint32_t)cpu->frame->rip : 0;
}

extern "C" bool nc_cpu_sample_pc(NcCpu *cpu, uintptr_t host_pc, uint32_t *eip)
{
    if (!cpu) {
        *eip = 0;
        return false;
    }
    *eip = (uint32_t)cpu->frame->rip;
    return nc_interp_in_guest(cpu->ip);
}

extern "C" uintptr_t nc_cpu_context_pc(const void *ucontext)
{
#ifdef __x86_64__
    return (uintptr_t)static_cast<const CONTEXT *>(ucontext)->Rip;
#else
    return (uintptr_t)nc_a64_mc(ucontext)->pc;
#endif
}

extern "C" NcFrame *nc_cpu_fault_frame(NcCpu *cpu, void *ucontext)
{
    if (!nc_cpu_on_own_thread(cpu) || !nc_interp_in_guest(cpu->ip) || !nc_imem_owns(nc_cpu_context_pc(ucontext))) {
        return nullptr;
    }
    return cpu->frame;
}

extern "C" void nc_cpu_fault_resume(NcCpu *cpu, void *ucontext)
{
    siglongjmp(cpu->resume, 1);
}

extern "C" void nc_cpu_prof_start(unsigned secs)
{
    nc_log("xbased-native", "cpu: no profile for the interpreter");
}

extern "C" void nc_cpu_set_code_limit(NcCpu *cpu, size_t bytes)
{
}
