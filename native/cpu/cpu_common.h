/*
 * xbased native core — the guest CPU's state as the portable back ends
 * share it (the interpreter, cpu/interp; an AArch64 translator).
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * NcFrame is the whole guest register file, one per CPU; the core sees it
 * through cpu.h's accessors while in a system op, the back ends read and
 * write it directly. Its layout is fixed (the offsets are asserted below)
 * so that generated code can address it:
 *
 *   gregs   EAX..EDI as uint64 slots in x86 order, the low 32 bits used
 *   rip     EIP (the instruction running or next to run)
 *   eflags  DF, ID and bit 1; the arithmetic flags too when cc_op is
 *           NC_CC_EFLAGS, else they follow from the lazy fields
 *   cc_*    the lazy flags: the last flag-setting operation and its values
 *   vif/vac the guest's IF and AC (virtual: never the host's)
 *   st      the x87's eight physical registers R0-R7 (not stack order): a
 *           double each, or an MMX value where the mmx bit is set
 *   xmm     XMM0-7 and MXCSR
 *
 * The pad fields are reserved (zero). A translator may keep the flags its
 * own way inside its code; before it hands the frame to the core or to the
 * interpreter (interp/interp.h) it stores them here, final in eflags with
 * cc_op NC_CC_EFLAGS or as a lazy form.
 *
 * The x87 computes in double precision, rounded to single where the
 * control word's precision field asks for it; 80-bit values come and go
 * only at memory (FLD/FSTP m80, FSAVE) and in the savestate's NcCpuState.
 * An MMX register is the mantissa of its physical x87 register: an MMX
 * write keeps the 64 bits as they are (exponent and sign 0xFFFF on a
 * Pentium III), and the x87 or MMX side reads the other's value through
 * the 80-bit form.
 */
#ifndef NATIVE_CPU_CPU_COMMON_H
#define NATIVE_CPU_CPU_COMMON_H

#include "native/cpu/cpu.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The lazy flags' operations (cc_op), size in the low two bits (0 byte,
 * 1 word, 2 doubleword); the values are zero-extended to 32 bits. */
enum {
    NC_CC_EFLAGS = 0,   /* the arithmetic flags are eflags' own */
    NC_CC_ADD = 4,      /* dst = src1 + src2 */
    NC_CC_ADC = 8,      /* dst = src1 + src2 + aux (the carry in) */
    NC_CC_SUB = 12,     /* dst = src1 - src2 (CMP; NEG with src1 0) */
    NC_CC_SBB = 16,     /* dst = src1 - src2 - aux (the borrow in) */
    NC_CC_LOGIC = 20,   /* dst; CF, OF and AF clear */
    NC_CC_INC = 24,     /* dst = src1 + 1; aux the CF it keeps */
    NC_CC_DEC = 28,     /* dst = src1 - 1; aux the CF it keeps */
};

#define NC_FL_CF 0x0001u
#define NC_FL_PF 0x0004u
#define NC_FL_AF 0x0010u
#define NC_FL_ZF 0x0040u
#define NC_FL_SF 0x0080u
#define NC_FL_IF 0x0200u
#define NC_FL_DF 0x0400u
#define NC_FL_OF 0x0800u
#define NC_FL_AC 0x00040000u
#define NC_FL_ID 0x00200000u
#define NC_FL_ARITH 0x08D5u

/* FSW's fields besides TOP */
#define NC_FSW_IE 0x0001u
#define NC_FSW_ZE 0x0004u
#define NC_FSW_SF 0x0040u
#define NC_FSW_C0 0x0100u
#define NC_FSW_C1 0x0200u
#define NC_FSW_C2 0x0400u
#define NC_FSW_C3 0x4000u
#define NC_FSW_CC (NC_FSW_C0 | NC_FSW_C1 | NC_FSW_C2 | NC_FSW_C3)

#ifdef __cplusplus
#define NC_ALIGN16 alignas(16)
#else
#define NC_ALIGN16 _Alignas(16)
#endif

typedef union NcSt {
    double f;
    uint64_t m;
} NcSt;

struct NcFrame {
    uint64_t gregs[8];
    uint64_t rip;
    uint32_t eflags;
    uint32_t cc_op;
    uint32_t cc_dst, cc_src1, cc_src2, cc_aux;
    uint32_t vif, vac;
    uint32_t interrupt_pending;     /* requested, until the core takes it */
    uint32_t poll;                  /* requested, until a block start leaves for it */
    uint32_t hook_bypass;           /* the hooked EIP that runs once unhooked */
    uint32_t sysop_info;            /* op | size << 8 */
    uint64_t cycle_offset;          /* host ticks the guest's RDTSC leaves out */
    uint64_t tsc_ratio;             /* guest cycles per host tick, Q32 */
    NcCpu *cpu;
    uint32_t fs_base;               /* the KPCR: FS's base */
    uint32_t pad0[11];
    /* 0xC0: the x87 and MMX */
    NcSt st[8];
    uint16_t fcw;
    uint16_t fsw;                   /* without TOP */
    uint8_t top;
    uint8_t ftw;                    /* a bit per physical register: valid */
    uint8_t mmx;                    /* a bit per physical register: st[i].m is an MMX value */
    uint8_t pad1;
    uint32_t mxcsr;
    uint32_t pad2[5];
    /* 0x120 */
    NC_ALIGN16 uint32_t xmm[8][4];
};

#ifdef __cplusplus
#define NC_CC_ASSERT static_assert
#else
#define NC_CC_ASSERT _Static_assert
#endif
NC_CC_ASSERT(offsetof(struct NcFrame, rip) == 0x40, "NcFrame layout");
NC_CC_ASSERT(offsetof(struct NcFrame, cc_op) == 0x4C, "NcFrame layout");
NC_CC_ASSERT(offsetof(struct NcFrame, cycle_offset) == 0x78, "NcFrame layout");
NC_CC_ASSERT(offsetof(struct NcFrame, st) == 0xC0, "NcFrame layout");
NC_CC_ASSERT(offsetof(struct NcFrame, xmm) == 0x120, "NcFrame layout");
NC_CC_ASSERT(sizeof(struct NcFrame) == 0x1A0, "NcFrame layout");

/* The back end's one frame (each back end has it). */
NcFrame *nc_cpu_frame(NcCpu *cpu);

/* ------------------------------------------------------------ the flags */

static inline uint32_t nc_parity(uint32_t v)
{
    v &= 0xFF;
    v ^= v >> 4;
    v ^= v >> 2;
    v ^= v >> 1;
    return (v & 1) ? 0 : NC_FL_PF;
}

/* The arithmetic flags (NC_FL_ARITH bits) of the lazy state. */
uint32_t nc_cc_flags(const NcFrame *f);

static inline uint32_t nc_cc_cf(const NcFrame *f)
{
    switch (f->cc_op & ~3u) {
    case NC_CC_ADD: return f->cc_dst < f->cc_src1;
    case NC_CC_ADC: return f->cc_aux ? f->cc_dst <= f->cc_src1 : f->cc_dst < f->cc_src1;
    case NC_CC_SUB: return f->cc_src1 < f->cc_src2;
    case NC_CC_SBB: return f->cc_aux ? f->cc_src1 <= f->cc_src2 : f->cc_src1 < f->cc_src2;
    case NC_CC_LOGIC: return 0;
    case NC_CC_INC:
    case NC_CC_DEC: return f->cc_aux;
    default: return f->eflags & NC_FL_CF;
    }
}

/* The arithmetic flags into eflags, cc_op NC_CC_EFLAGS. */
static inline void nc_cc_materialize(NcFrame *f)
{
    if (f->cc_op != NC_CC_EFLAGS) {
        f->eflags = (f->eflags & ~NC_FL_ARITH) | nc_cc_flags(f);
        f->cc_op = NC_CC_EFLAGS;
    }
}

/* Some arithmetic flags (mask) given, the others kept. */
static inline void nc_cc_set(NcFrame *f, uint32_t mask, uint32_t v)
{
    nc_cc_materialize(f);
    f->eflags = (f->eflags & ~mask) | (v & mask);
}

/* Condition cc (the low nibble of Jcc/SETcc/CMOVcc) of the flags. */
bool nc_cc_cond(const NcFrame *f, unsigned cc);

/* EFLAGS whole (IF and AC the virtual ones) and set from a value (the bits
 * a guest may change: the arithmetic ones, DF, ID, IF and AC). */
uint32_t nc_eflags_get(const NcFrame *f);
void nc_eflags_set(NcFrame *f, uint32_t v);

/* --------------------------------------------------------------- the x87 */

/* An 80-bit value (10 bytes, little-endian) to and from double: rounded to
 * nearest, overflow an infinity, NaNs keeping their sign and top payload. */
double nc_f80_to_double(const uint8_t *p);
void nc_double_to_f80(double d, uint8_t *p);

/* Physical register i as 80 bits / its MMX view (the mantissa). */
void nc_st_to_f80(const NcFrame *f, unsigned i, uint8_t *p);
uint64_t nc_st_mmx(const NcFrame *f, unsigned i);
/* Physical register i from 80 bits (an MMX value when its exponent and sign
 * are all ones: kept bit for bit). */
void nc_st_from_f80(NcFrame *f, unsigned i, const uint8_t *p);

/* FNINIT's state, MXCSR's reset value. */
void nc_fpu_reset(NcFrame *f);

/* --------------------------------------------------------------- the TSC */

/* The guest's RDTSC: host ticks since the offset, scaled to 733.33 MHz. */
uint64_t nc_frame_rdtsc(const NcFrame *f);
/* guest cycles per host tick, Q32 */
uint64_t nc_tsc_ratio_q32(void);

#ifdef __cplusplus
}
#endif

#endif
