/*
 * xbased native core — a host fault's signal frame on aarch64, the same view
 * on Linux (Android too), macOS and Windows: the general registers, sp and pc
 * (NcA64Mc), pstate, the FP/SIMD registers and a data abort's syndrome.
 *
 * Linux puts the general registers in sigcontext from regs on, and the
 * FP/SIMD ones in records behind them (fpsimd_context, esr_context). macOS
 * has them in the mcontext the ucontext points to: arm_thread_state64 (x29
 * and x30 as fp and lr, a 32-bit cpsr and its padding where Linux has
 * pstate), arm_neon_state64 and arm_exception_state64. Windows' is the
 * exception's CONTEXT: the CPSR before the general registers, the FP/SIMD
 * ones after pc, no syndrome (the exception's record says a store:
 * fault_win.c).
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef NATIVE_CORE_FAULT_A64_H
#define NATIVE_CORE_FAULT_A64_H

#include <stddef.h>
#include <stdint.h>
#if defined(__APPLE__)
#include <sys/ucontext.h>
#elif defined(_WIN32)
#include <ucontext.h>
#else
#include <ucontext.h>
#include <asm/sigcontext.h>
#endif

#ifdef __cplusplus
#define NC_A64_ASSERT static_assert
#else
#define NC_A64_ASSERT _Static_assert
#endif

/* x0..x30, sp, pc as every system lays them out, pstate behind them on Linux
 * and macOS (nc_a64_pstate) */
typedef struct {
    unsigned long long regs[31], sp, pc;
#ifndef _WIN32
    unsigned long long pstate;
#endif
} NcA64Mc;

#if defined(_WIN32)
/* Windows' CONTEXT for ARM64, without <windows.h> (fault_win.c checks it) */
typedef struct {
    uint32_t flags, cpsr;
    NcA64Mc mc;
    __uint128_t v[32];
    uint32_t fpcr, fpsr;
} NcA64WinContext;

static inline NcA64Mc *nc_a64_mc(const void *uc)
{
    return (NcA64Mc *)&((const NcA64WinContext *)uc)->mc;
}

static inline uint64_t nc_a64_pstate(const void *uc)
{
    return ((const NcA64WinContext *)uc)->cpsr;
}

/* v0..v31 */
static inline __uint128_t *nc_a64_vregs(const void *uc)
{
    return (__uint128_t *)((const NcA64WinContext *)uc)->v;
}
#else
static inline NcA64Mc *nc_a64_mc(const void *uc);

static inline uint64_t nc_a64_pstate(const void *uc)
{
    return nc_a64_mc(uc)->pstate;
}
#endif

#if defined(__APPLE__)
NC_A64_ASSERT(offsetof(_STRUCT_ARM_THREAD_STATE64, __fp) == 29 * 8 && offsetof(_STRUCT_ARM_THREAD_STATE64, __lr) == 30 * 8 &&
                   offsetof(_STRUCT_ARM_THREAD_STATE64, __sp) == offsetof(NcA64Mc, sp) &&
                   offsetof(_STRUCT_ARM_THREAD_STATE64, __pc) == offsetof(NcA64Mc, pc) &&
                   offsetof(_STRUCT_ARM_THREAD_STATE64, __cpsr) == offsetof(NcA64Mc, pstate),
               "arm_thread_state64 as NcA64Mc");

static inline NcA64Mc *nc_a64_mc(const void *uc)
{
    return (NcA64Mc *)&((const ucontext_t *)uc)->uc_mcontext->__ss;
}

/* v0..v31 */
static inline __uint128_t *nc_a64_vregs(const void *uc)
{
    return (__uint128_t *)((const ucontext_t *)uc)->uc_mcontext->__ns.__v;
}

/* A data abort's ESR */
static inline uint64_t nc_a64_esr(const void *uc)
{
    return ((const ucontext_t *)uc)->uc_mcontext->__es.__esr;
}
#elif !defined(_WIN32)
NC_A64_ASSERT(offsetof(struct sigcontext, sp) - offsetof(struct sigcontext, regs) == offsetof(NcA64Mc, sp) &&
                   offsetof(struct sigcontext, pc) - offsetof(struct sigcontext, regs) == offsetof(NcA64Mc, pc) &&
                   offsetof(struct sigcontext, pstate) - offsetof(struct sigcontext, regs) == offsetof(NcA64Mc, pstate),
               "sigcontext as NcA64Mc");

static inline NcA64Mc *nc_a64_mc(const void *uc)
{
    return (NcA64Mc *)((const ucontext_t *)uc)->uc_mcontext.regs;
}

/* The frame's record with this magic (FPSIMD_MAGIC, ESR_MAGIC), or NULL */
static inline struct _aarch64_ctx *nc_a64_record(const void *ucontext, uint32_t magic)
{
    const ucontext_t *uc = (const ucontext_t *)ucontext;
    const uint8_t *area = (const uint8_t *)uc->uc_mcontext.__reserved;
    for (size_t off = 0; off + sizeof(struct _aarch64_ctx) <= sizeof(uc->uc_mcontext.__reserved);) {
        struct _aarch64_ctx *h = (struct _aarch64_ctx *)(area + off);
        if (h->magic == magic) {
            return h;
        }
        if (!h->magic || !h->size) {
            break;
        }
        off += h->size;
    }
    return NULL;
}

/* v0..v31, NULL when the frame has none (Android's ARM translator on x86
 * gives no fpsimd_context) */
static inline __uint128_t *nc_a64_vregs(const void *uc)
{
    struct fpsimd_context *f = (struct fpsimd_context *)nc_a64_record(uc, FPSIMD_MAGIC);
    return f ? (__uint128_t *)f->vregs : NULL;
}

/* A data abort's ESR_EL1, 0 when the frame has none */
static inline uint64_t nc_a64_esr(const void *uc)
{
    const struct esr_context *e = (const struct esr_context *)nc_a64_record(uc, ESR_MAGIC);
    return e ? e->esr : 0;
}
#endif

#endif
