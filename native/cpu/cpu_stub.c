/*
 * xbased native core — no guest CPU (XBASED_CPU_BACKEND=stub): cpu.h with
 * a register file and nothing that runs it, for a host without a backend
 * yet. The dashboard works; a title doesn't start. The host side of a fault
 * (nc_cpu_context_pc, nc_cpu_fault_is_write) is the platform's
 * (core/fault_a64.c).
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "native/cpu/cpu.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#define IF_FLAG 0x200u

struct NcFrame {
    uint64_t gregs[16];
    uint64_t rip;
    uint32_t eflags;
};

/* a context's blob: GPRs at 0..7, EIP at 8, EFLAGS at 9 */
enum { CTX_EIP = 8, CTX_EFLAGS = 9 };

struct NcCpu {
    NcFrame frame;
    uint64_t cycle_offset;
};

void nc_context_export(const NcCpuContext *c, NcCpuState *s)
{
    memset(s, 0, sizeof(*s));
    for (int i = 0; i < 8; i++) {
        s->gregs[i] = (uint32_t)c->blob[i];
    }
    s->rip = (uint32_t)c->blob[CTX_EIP];
}

void nc_context_import(NcCpuContext *c, const NcCpuState *s)
{
    memset(c, 0, sizeof(*c));
    for (int i = 0; i < 8; i++) {
        c->blob[i] = (uint32_t)s->gregs[i];
    }
    c->blob[CTX_EIP] = (uint32_t)s->rip;
    c->blob[CTX_EFLAGS] = 0x202;
}

void nc_frame_save(const NcFrame *f, NcCpuContext *c)
{
    for (int i = 0; i < 8; i++) {
        c->blob[i] = (uint32_t)f->gregs[i];
    }
    c->blob[CTX_EIP] = (uint32_t)f->rip;
    c->blob[CTX_EFLAGS] = f->eflags;
}

void nc_frame_load(NcFrame *f, const NcCpuContext *c)
{
    for (int i = 0; i < 8; i++) {
        f->gregs[i] = (uint32_t)c->blob[i];
    }
    f->rip = (uint32_t)c->blob[CTX_EIP];
    f->eflags = (uint32_t)c->blob[CTX_EFLAGS];
}

uint32_t nc_frame_gpr(const NcFrame *f, int reg)
{
    return (uint32_t)f->gregs[reg & 7];
}

void nc_frame_set_gpr(NcFrame *f, int reg, uint32_t v)
{
    f->gregs[reg & 7] = v;
}

uint32_t nc_frame_eip(const NcFrame *f)
{
    return (uint32_t)f->rip;
}

void nc_frame_set_eip(NcFrame *f, uint32_t eip)
{
    f->rip = eip;
}

bool nc_frame_if(const NcFrame *f)
{
    return f->eflags & IF_FLAG;
}

void nc_frame_set_if(NcFrame *f, bool on)
{
    f->eflags = on ? f->eflags | IF_FLAG : f->eflags & ~IF_FLAG;
}

NcCpu *nc_cpu_create(const NcCpuConfig *cfg, uint32_t fs_base)
{
    NcCpu *cpu = calloc(1, sizeof(*cpu));
    if (cpu) {
        cpu->frame.eflags = 0x202;
    }
    return cpu;
}

void nc_cpu_destroy(NcCpu *cpu)
{
    free(cpu);
}

void nc_context_init(NcCpu *cpu, NcCpuContext *c, uint32_t eip, uint32_t esp)
{
    memset(c, 0, sizeof(*c));
    c->blob[NC_ESP] = esp;
    c->blob[CTX_EIP] = eip;
    c->blob[CTX_EFLAGS] = 0x202;
}

void nc_context_set_gpr(NcCpuContext *c, int reg, uint32_t v)
{
    c->blob[reg & 7] = v;
}

uint32_t nc_context_gpr(const NcCpuContext *c, int reg)
{
    return (uint32_t)c->blob[reg & 7];
}

uint32_t nc_context_eip(const NcCpuContext *c)
{
    return (uint32_t)c->blob[CTX_EIP];
}

void nc_context_set_eip(NcCpuContext *c, uint32_t eip)
{
    c->blob[CTX_EIP] = eip;
}

void nc_cpu_run(NcCpu *cpu, const NcCpuContext *c)
{
    nc_log("xbased-native-cpu", "no CPU backend yet: the guest at %08x doesn't run", nc_context_eip(c));
}

void nc_cpu_invalidate(NcCpu *cpu, uint32_t va, uint32_t len)
{
}

bool nc_cpu_on_own_thread(NcCpu *cpu)
{
    return false;
}

#if defined(__aarch64__)
void nc_cpu_grp_slow(NcCpu *cpu, uintptr_t host_pc)
{
}
#endif

void nc_cpu_request_interrupt(NcCpu *cpu)
{
}

void nc_cpu_cycle_offset_add(NcCpu *cpu, uint64_t ticks)
{
    cpu->cycle_offset += ticks;
}

uint64_t nc_cpu_host_cycles(void)
{
#if defined(__aarch64__)
    uint64_t t;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));
    return t;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
#endif
}

uint64_t nc_cpu_host_hz(void)
{
    return 1000000000u;
}

uint64_t nc_cpu_guest_tsc(NcCpu *cpu, uint64_t at)
{
    return at - cpu->cycle_offset;
}

void nc_cpu_tsc_rate(NcCpu *cpu, uint64_t rate)
{
}

void nc_cpu_guest_tsc_set(NcCpu *cpu, uint64_t count)
{
    cpu->cycle_offset = nc_cpu_host_cycles() - count;
}

void nc_frame_clear_interrupt(NcFrame *f)
{
}

void nc_frame_bypass_hook(NcFrame *f)
{
}

uint16_t nc_frame_cs(const NcFrame *f)
{
    return 0x08;
}

uint32_t nc_frame_eflags(NcFrame *f)
{
    return f->eflags;
}

void nc_frame_set_eflags(NcFrame *f, uint32_t eflags)
{
    f->eflags = eflags;
}

uint64_t *nc_frame_regs(NcFrame *f)
{
    return f->gregs;
}

uint64_t *nc_frame_rip(NcFrame *f)
{
    return &f->rip;
}

uint32_t nc_cpu_guest_eip_at(NcCpu *cpu, uintptr_t host_pc)
{
    return 0;
}

bool nc_cpu_sample_pc(NcCpu *cpu, uintptr_t host_pc, uint32_t *eip)
{
    *eip = cpu ? (uint32_t)cpu->frame.rip : 0;
    return false;
}

NcFrame *nc_cpu_fault_frame(NcCpu *cpu, void *ucontext)
{
    return NULL;
}

void nc_cpu_fault_resume(NcCpu *cpu, void *ucontext)
{
}

void nc_cpu_prof_start(unsigned secs)
{
}

void nc_cpu_set_code_limit(NcCpu *cpu, size_t bytes)
{
}
