/*
 * xbased native core — the interpreter's entry points for other back ends
 * (an AArch64 translator's fallback for what it doesn't translate).
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * They run on the CPU's one NcFrame (cpu_common.h) from its own thread.
 * Before a call the caller writes back all of the guest state it keeps
 * elsewhere: the GPRs, rip (the instruction to run), the x87 / MMX / SSE
 * registers, and the arithmetic flags, either final in eflags with cc_op
 * NC_CC_EFLAGS or as one of the lazy forms. After it, the caller reloads
 * what it keeps (cc_op may be any form; nc_cc_flags() / nc_cc_cond()
 * evaluate them).
 *
 * Guest memory goes through the interpreter's accessors (interp_mem.c): a
 * host fault in one leaves the frame at the instruction, unchanged
 * (nc_imem_owns() tells its pc), and running it again restarts it.
 */
#ifndef NATIVE_CPU_INTERP_INTERP_H
#define NATIVE_CPU_INTERP_INTERP_H

#include "native/cpu/cpu_common.h"

#ifdef __cplusplus
extern "C" {
#endif

enum NcInterpStatus {
    NC_INTERP_NEXT = 0,     /* done: rip is the next instruction (a branch's target) */
    NC_INTERP_LEFT,         /* through a system op (an interrupt, a hook, a kernel call): the
                             * frame may be another thread's now, rip anywhere */
    NC_INTERP_HALT,         /* HLT: the run is over */
};

/* An interpreter: its decoded blocks, and the core's configuration it
 * calls (sysop, hook_query, code_page, the IDT's and GDT's for SIDT and
 * SGDT; membase for its accessors). One per CPU, used on its thread. */
typedef struct NcInterp NcInterp;
NcInterp *nc_interp_create(const NcCpuConfig *cfg);
/* Its blocks and itself freed (the CPU's end, nc_cpu_destroy; nothing runs
 * on it any more), the accessors' base forgotten. NULL: nothing. */
void nc_interp_destroy(NcInterp *ip);

/* Exactly one guest instruction at f->rip (a REP string instruction whole). */
enum NcInterpStatus nc_interp_step(NcInterp *ip, NcFrame *f);
/* Block after block from f->rip until a system op, HLT, or *poll set at a
 * block's start (then NC_INTERP_NEXT, rip that block's). */
enum NcInterpStatus nc_interp_run(NcInterp *ip, NcFrame *f, const uint32_t *poll);
/* A system op to the core through the interpreter's configuration (one it
 * can't handle stops the process), as the instructions' own go. */
void nc_interp_sysop(NcInterp *ip, NcFrame *f, enum NcSysOp op, unsigned size);
/* Drops the decoded code in [va, va+len) (the caller's nc_cpu_invalidate). */
void nc_interp_invalidate(NcInterp *ip, uint32_t va, uint32_t len);
/* Whether it is running guest instructions (a fault in its accessors then
 * is the guest's; sampling profilers). */
bool nc_interp_in_guest(const NcInterp *ip);

/* Whether a host pc is in one of the interpreter's guest accessors. */
bool nc_imem_owns(uintptr_t pc);

#ifdef __cplusplus
}
#endif

#endif
