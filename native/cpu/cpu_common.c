/*
 * xbased native core — the parts of cpu.h the portable back ends share: the
 * frame's and the contexts' accessors, the lazy flags, the x87's 80-bit
 * forms, the savestate's NcCpuState, the TSC.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "native/cpu/cpu_common.h"

#include <math.h>
#include <string.h>
#include <time.h>

/* the EFLAGS bits a guest value sets (IF and AC are vif and vac) */
#define GUEST_FLAGS (NC_FL_ARITH | NC_FL_DF | NC_FL_ID)

/* ------------------------------------------------------------ the flags */

static uint32_t szp(uint32_t res, unsigned size)
{
    const uint32_t sign = 1u << ((8u << size) - 1);
    return (res ? 0 : NC_FL_ZF) | ((res & sign) ? NC_FL_SF : 0) | nc_parity(res);
}

uint32_t nc_cc_flags(const NcFrame *f)
{
    const unsigned size = f->cc_op & 3;
    const uint32_t sign = 1u << ((8u << size) - 1);
    const uint32_t d = f->cc_dst, a = f->cc_src1, b = f->cc_src2;
    uint32_t fl;
    switch (f->cc_op & ~3u) {
    case NC_CC_ADD:
    case NC_CC_ADC:
        fl = szp(d, size) | nc_cc_cf(f) | ((a ^ b ^ d) & NC_FL_AF);
        return fl | ((((a ^ d) & (b ^ d)) & sign) ? NC_FL_OF : 0);
    case NC_CC_SUB:
    case NC_CC_SBB:
        fl = szp(d, size) | nc_cc_cf(f) | ((a ^ b ^ d) & NC_FL_AF);
        return fl | ((((a ^ b) & (a ^ d)) & sign) ? NC_FL_OF : 0);
    case NC_CC_LOGIC:
        return szp(d, size);
    case NC_CC_INC:
        return szp(d, size) | (f->cc_aux ? NC_FL_CF : 0) | ((d & 0xF) == 0 ? NC_FL_AF : 0) |
               (d == sign ? NC_FL_OF : 0);
    case NC_CC_DEC:
        return szp(d, size) | (f->cc_aux ? NC_FL_CF : 0) | ((d & 0xF) == 0xF ? NC_FL_AF : 0) |
               (d == sign - 1 ? NC_FL_OF : 0);
    default:
        return f->eflags & NC_FL_ARITH;
    }
}

static int32_t sext(uint32_t v, unsigned size)
{
    return size == 0 ? (int8_t)v : size == 1 ? (int16_t)v : (int32_t)v;
}

bool nc_cc_cond(const NcFrame *f, unsigned cc)
{
    const unsigned op = f->cc_op & ~3u, size = f->cc_op & 3;
    bool r;
    /* ZF and SF of any lazy form: the result's */
    if (op != NC_CC_EFLAGS && ((cc & 0xE) == 0x4 || (cc & 0xE) == 0x8)) {
        r = (cc & 0xE) == 0x4 ? f->cc_dst == 0 : sext(f->cc_dst, size) < 0;
        return r != (cc & 1);
    }
    /* a comparison's or a logic operation's conditions without the flags */
    if (op == NC_CC_SUB && (cc & 0xE) != 0x0 && (cc & 0xE) != 0xA) {
        const uint32_t a = f->cc_src1, b = f->cc_src2;
        switch (cc & 0xE) {
        case 0x2: r = a < b; break;
        case 0x4: r = a == b; break;
        case 0x6: r = a <= b; break;
        case 0x8: r = sext(f->cc_dst, size) < 0; break;
        case 0xC: r = sext(a, size) < sext(b, size); break;
        default: r = sext(a, size) <= sext(b, size); break;
        }
        return r != (cc & 1);
    }
    if (op == NC_CC_LOGIC && (cc & 0xE) != 0xA) {
        const int32_t d = sext(f->cc_dst, size);
        switch (cc & 0xE) {
        case 0x0: case 0x2: r = false; break;
        case 0x4: case 0x6: r = d == 0; break;
        case 0x8: case 0xC: r = d < 0; break;
        default: r = d <= 0; break;
        }
        return r != (cc & 1);
    }
    const uint32_t fl = nc_cc_flags(f);
    const bool sf = fl & NC_FL_SF, of = fl & NC_FL_OF;
    switch (cc & 0xE) {
    case 0x0: r = of; break;
    case 0x2: r = fl & NC_FL_CF; break;
    case 0x4: r = fl & NC_FL_ZF; break;
    case 0x6: r = fl & (NC_FL_CF | NC_FL_ZF); break;
    case 0x8: r = sf; break;
    case 0xA: r = fl & NC_FL_PF; break;
    case 0xC: r = sf != of; break;
    default: r = (fl & NC_FL_ZF) || sf != of; break;
    }
    return r != (cc & 1);
}

uint32_t nc_eflags_get(const NcFrame *f)
{
    return nc_cc_flags(f) | (f->eflags & (NC_FL_DF | NC_FL_ID)) | 0x2 | (f->vif ? NC_FL_IF : 0) |
           (f->vac ? NC_FL_AC : 0);
}

void nc_eflags_set(NcFrame *f, uint32_t v)
{
    f->eflags = (v & GUEST_FLAGS) | 0x2;
    f->cc_op = NC_CC_EFLAGS;
    f->vif = (v >> 9) & 1;
    f->vac = (v >> 18) & 1;
}

/* --------------------------------------------------------------- the x87 */

double nc_f80_to_double(const uint8_t *p)
{
    uint64_t mant;
    memcpy(&mant, p, 8);
    const unsigned se = p[8] | (unsigned)p[9] << 8;
    const uint64_t sign = (uint64_t)(se >> 15) << 63;
    const int exp = (int)(se & 0x7FFF);
    double d;
    if (exp == 0x7FFF) {
        uint64_t frac = (mant << 1) >> 12;
        if ((mant << 1) && !frac) {
            frac = 1ull << 51; /* a payload only in the low bits: still a NaN */
        }
        const uint64_t bits = sign | 0x7FF0000000000000ull | frac;
        memcpy(&d, &bits, 8);
        return d;
    }
    if (!mant) {
        memcpy(&d, &sign, 8);
        return d;
    }
    d = ldexp((double)mant, exp - 16383 - 63);
    return sign ? -d : d;
}

void nc_double_to_f80(double d, uint8_t *p)
{
    uint64_t bits;
    memcpy(&bits, &d, 8);
    const unsigned sign = (unsigned)(bits >> 63) << 15;
    const int e = (int)((bits >> 52) & 0x7FF);
    const uint64_t frac = bits & ((1ull << 52) - 1);
    uint64_t mant;
    unsigned exp;
    if (e == 0x7FF) {
        exp = 0x7FFF;
        mant = 1ull << 63 | frac << 11;
    } else if (e == 0) {
        if (!frac) {
            exp = 0;
            mant = 0;
        } else {
            const int s = __builtin_clzll(frac);
            mant = frac << s;
            exp = (unsigned)(15372 - s);
        }
    } else {
        exp = (unsigned)(e - 1023 + 16383);
        mant = 1ull << 63 | frac << 11;
    }
    memcpy(p, &mant, 8);
    exp |= sign;
    p[8] = (uint8_t)exp;
    p[9] = (uint8_t)(exp >> 8);
}

void nc_st_to_f80(const NcFrame *f, unsigned i, uint8_t *p)
{
    if (f->mmx & (1u << i)) {
        memcpy(p, &f->st[i].m, 8);
        p[8] = p[9] = 0xFF;
    } else {
        nc_double_to_f80(f->st[i].f, p);
    }
}

uint64_t nc_st_mmx(const NcFrame *f, unsigned i)
{
    if (f->mmx & (1u << i)) {
        return f->st[i].m;
    }
    uint8_t p[10];
    nc_double_to_f80(f->st[i].f, p);
    uint64_t m;
    memcpy(&m, p, 8);
    return m;
}

void nc_st_from_f80(NcFrame *f, unsigned i, const uint8_t *p)
{
    if (p[8] == 0xFF && p[9] == 0xFF) {
        memcpy(&f->st[i].m, p, 8);
        f->mmx |= (uint8_t)(1u << i);
    } else {
        f->st[i].f = nc_f80_to_double(p);
        f->mmx &= (uint8_t)~(1u << i);
    }
}

void nc_fpu_reset(NcFrame *f)
{
    memset(f->st, 0, sizeof(f->st));
    f->fcw = 0x037F;
    f->fsw = 0;
    f->top = 0;
    f->ftw = 0;
    f->mmx = 0;
}

/* --------------------------------------------------------------- the TSC */

uint64_t nc_cpu_host_cycles(void)
{
#if defined(__aarch64__)
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

uint64_t nc_cpu_host_hz(void)
{
#if defined(__aarch64__)
    uint64_t v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
#else
    return 1000000000ull;
#endif
}

uint64_t nc_tsc_ratio_q32(void)
{
    return (uint64_t)(((unsigned __int128)733333333u << 32) / nc_cpu_host_hz());
}

static uint64_t tsc_at(const NcFrame *f, uint64_t at)
{
    return (uint64_t)(((unsigned __int128)(at - f->cycle_offset) * f->tsc_ratio) >> 32);
}

uint64_t nc_frame_rdtsc(const NcFrame *f)
{
    return tsc_at(f, nc_cpu_host_cycles());
}

void nc_cpu_cycle_offset_add(NcCpu *cpu, uint64_t ticks)
{
    nc_cpu_frame(cpu)->cycle_offset += ticks;
}

uint64_t nc_cpu_guest_tsc(NcCpu *cpu, uint64_t at)
{
    return tsc_at(nc_cpu_frame(cpu), at);
}

/* The host's ticks rounded up: the count never goes on from below it */
void nc_cpu_guest_tsc_set(NcCpu *cpu, uint64_t count)
{
    NcFrame *f = nc_cpu_frame(cpu);
    f->cycle_offset = nc_cpu_host_cycles() -
                      (uint64_t)((((unsigned __int128)count << 32) + f->tsc_ratio - 1) / f->tsc_ratio);
}

void nc_cpu_tsc_rate(NcCpu *cpu, uint64_t rate)
{
    const uint64_t c = nc_cpu_guest_tsc(cpu, nc_cpu_host_cycles());
    nc_cpu_frame(cpu)->tsc_ratio = (uint64_t)(((unsigned __int128)nc_tsc_ratio_q32() * rate) >> 32);
    nc_cpu_guest_tsc_set(cpu, c);
}

/* ----------------------------------------------------- interrupts, hooks */

void nc_cpu_request_interrupt(NcCpu *cpu)
{
    NcFrame *f = nc_cpu_frame(cpu);
    __atomic_store_n(&f->interrupt_pending, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&f->poll, 1u, __ATOMIC_RELEASE);
}

void nc_frame_clear_interrupt(NcFrame *f)
{
    __atomic_store_n(&f->interrupt_pending, 0u, __ATOMIC_RELAXED);
}

void nc_frame_bypass_hook(NcFrame *f)
{
    f->hook_bypass = (uint32_t)f->rip;
}

/* ------------------------------------------------------------ the frame */

uint32_t nc_frame_gpr(const NcFrame *f, int reg)
{
    return (uint32_t)f->gregs[reg];
}

void nc_frame_set_gpr(NcFrame *f, int reg, uint32_t v)
{
    f->gregs[reg] = v;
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
    return f->vif != 0;
}

void nc_frame_set_if(NcFrame *f, bool on)
{
    f->vif = on;
}

uint16_t nc_frame_cs(const NcFrame *f)
{
    (void)f;
    return 0x08;
}

uint32_t nc_frame_eflags(NcFrame *f)
{
    return nc_eflags_get(f);
}

void nc_frame_set_eflags(NcFrame *f, uint32_t eflags)
{
    nc_eflags_set(f, eflags);
}

uint64_t *nc_frame_regs(NcFrame *f)
{
    return f->gregs;
}

uint64_t *nc_frame_rip(NcFrame *f)
{
    return &f->rip;
}

#if !defined(__aarch64__) || defined(_WIN32)
/* The faulting access's direction: the platform's fault handler notes it
 * before the core looks (AArch64's signals: core/fault_a64.c). */
static __thread int t_fault_write;

void nc_cpu_fault_note_write(int write)
{
    t_fault_write = write;
}

bool nc_cpu_fault_is_write(const void *ucontext)
{
    (void)ucontext;
    return t_fault_write != 0;
}
#endif

/* --------------------------------------------------------- the contexts */

/* A guest thread's state (NcCpuContext's blob). */
typedef struct SavedState {
    uint64_t gregs[8];
    uint64_t rip;
    uint32_t eflags;            /* whole, IF and AC included */
    uint32_t mxcsr;
    uint16_t fcw, fsw;          /* FSW with TOP */
    uint8_t ftw, mmx;
    uint8_t pad[2];
    NcSt st[8];                 /* physical registers */
    NC_ALIGN16 uint32_t xmm[8][4];
} SavedState;
_Static_assert(sizeof(SavedState) <= sizeof(NcCpuContext), "context blob too small");

static SavedState *saved(NcCpuContext *c)
{
    return (SavedState *)c->blob;
}

static const SavedState *saved_c(const NcCpuContext *c)
{
    return (const SavedState *)c->blob;
}

void nc_frame_save(const NcFrame *f, NcCpuContext *c)
{
    SavedState *s = saved(c);
    memcpy(s->gregs, f->gregs, sizeof(s->gregs));
    for (int i = 0; i < 8; i++) {
        s->gregs[i] = (uint32_t)s->gregs[i];
    }
    s->rip = (uint32_t)f->rip;
    s->eflags = nc_eflags_get(f);
    s->mxcsr = f->mxcsr;
    s->fcw = f->fcw;
    s->fsw = (uint16_t)((f->fsw & ~0x3800u) | (f->top & 7u) << 11);
    s->ftw = f->ftw;
    s->mmx = f->mmx;
    memcpy(s->st, f->st, sizeof(s->st));
    memcpy(s->xmm, f->xmm, sizeof(s->xmm));
}

void nc_frame_load(NcFrame *f, const NcCpuContext *c)
{
    const SavedState *s = saved_c(c);
    memcpy(f->gregs, s->gregs, sizeof(f->gregs));
    f->rip = (uint32_t)s->rip;
    nc_eflags_set(f, s->eflags);
    f->mxcsr = s->mxcsr;
    f->fcw = s->fcw;
    f->fsw = s->fsw & ~0x3800u;
    f->top = (s->fsw >> 11) & 7;
    f->ftw = s->ftw;
    f->mmx = s->mmx;
    memcpy(f->st, s->st, sizeof(f->st));
    memcpy(f->xmm, s->xmm, sizeof(f->xmm));
}

void nc_context_init(NcCpu *cpu, NcCpuContext *c, uint32_t eip, uint32_t esp)
{
    (void)cpu;
    memset(c, 0, sizeof(*c));
    SavedState *s = saved(c);
    s->rip = eip;
    s->gregs[NC_ESP] = esp;
    s->eflags = 0x202;
    s->fcw = 0x037F;
    s->mxcsr = 0x1F80;
}

void nc_context_set_gpr(NcCpuContext *c, int reg, uint32_t v)
{
    saved(c)->gregs[reg] = v;
}

uint32_t nc_context_gpr(const NcCpuContext *c, int reg)
{
    return (uint32_t)saved_c(c)->gregs[reg];
}

uint32_t nc_context_eip(const NcCpuContext *c)
{
    return (uint32_t)saved_c(c)->rip;
}

void nc_context_set_eip(NcCpuContext *c, uint32_t eip)
{
    saved(c)->rip = eip;
}

/* NcCpuState as the x86-64 translator writes it (cpu_x86.cpp; the
 * savestates go between the two): flags[] one byte per EFLAGS bit, FSW in
 * flags[40..41], the x87 stack's ST0-7 as 80 bits in mm[] (16 bytes each),
 * FTW abridged (a bit per physical register). */
void nc_context_export(const NcCpuContext *c, NcCpuState *st)
{
    const SavedState *s = saved_c(c);
    NcFrame f;
    memset(&f, 0, sizeof(f));
    memcpy(f.st, s->st, sizeof(f.st));
    f.mmx = s->mmx;
    memset(st, 0, sizeof(*st));
    st->rip = s->rip;
    for (int i = 0; i < 8; i++) {
        st->gregs[i] = s->gregs[i];
    }
    for (int bit = 0; bit < 32; bit++) {
        st->flags[bit] = (s->eflags >> bit) & 1;
    }
    st->pf_raw = (s->eflags & NC_FL_PF) ? 0 : 1;
    st->af_raw = s->eflags & NC_FL_AF;
    memcpy(&st->flags[40], &s->fsw, 2);
    memcpy(st->xmm, s->xmm, sizeof(s->xmm));
    const unsigned top = (s->fsw >> 11) & 7;
    for (unsigned i = 0; i < 8; i++) {
        nc_st_to_f80(&f, (top + i) & 7, (uint8_t *)st->mm[i]);
    }
    st->mxcsr = s->mxcsr;
    st->fcw = s->fcw;
    st->ftw = s->ftw;
    st->cs_idx = 0x08;
    st->ds_idx = st->es_idx = st->ss_idx = 0x10;
    st->fs_idx = 0x28;
}

void nc_context_import(NcCpuContext *c, const NcCpuState *st)
{
    memset(c, 0, sizeof(*c));
    SavedState *s = saved(c);
    s->rip = (uint32_t)st->rip;
    for (int i = 0; i < 8; i++) {
        s->gregs[i] = (uint32_t)st->gregs[i];
    }
    uint32_t fl = 0;
    for (int bit = 0; bit < 32; bit++) {
        fl |= (uint32_t)(st->flags[bit] & 1) << bit;
    }
    s->eflags = (fl & (GUEST_FLAGS | NC_FL_AC | NC_FL_IF)) | 0x2;
    memcpy(&s->fsw, &st->flags[40], 2);
    memcpy(s->xmm, st->xmm, sizeof(s->xmm));
    NcFrame f;
    memset(&f, 0, sizeof(f));
    const unsigned top = (s->fsw >> 11) & 7;
    for (unsigned i = 0; i < 8; i++) {
        nc_st_from_f80(&f, (top + i) & 7, (const uint8_t *)st->mm[i]);
    }
    memcpy(s->st, f.st, sizeof(s->st));
    s->mmx = f.mmx;
    s->mxcsr = st->mxcsr & 0xFFFFu;
    s->fcw = st->fcw;
    s->ftw = st->ftw;
}
