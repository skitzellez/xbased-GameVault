/*
 * xbased native core — the interpreter's insides (cpu/interp): decoded
 * instructions, operand access and the guest memory accessors.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A block is a run of decoded instructions (Op), each a handler and its
 * operands, that ends at a control transfer, a system op, a page boundary
 * or a hooked address. Guest memory is read and written only through the
 * nc_imem_* accessors (interp_mem.c). A handler changes the frame only
 * after its last access that may fault, so a fault leaves the frame at the
 * instruction, ready to run it again.
 */
#ifndef NATIVE_CPU_INTERP_INTERP_IMPL_H
#define NATIVE_CPU_INTERP_INTERP_IMPL_H

#include "native/cpu/cpu_common.h"

#include <Zydis/Zydis.h>

#include <cstring>

extern "C" {
uint8_t nc_imem_rd8(uint32_t ea);
uint16_t nc_imem_rd16(uint32_t ea);
uint32_t nc_imem_rd32(uint32_t ea);
uint64_t nc_imem_rd64(uint32_t ea);
void nc_imem_wr8(uint32_t ea, uint8_t v);
void nc_imem_wr16(uint32_t ea, uint16_t v);
void nc_imem_wr32(uint32_t ea, uint32_t v);
void nc_imem_wr64(uint32_t ea, uint64_t v);
bool nc_imem_owns(uintptr_t pc);
extern uint8_t *g_nc_imem_base;
}

namespace interp {

enum : uint8_t { K_NONE, K_REG, K_MEM, K_IMM };
constexpr uint8_t NOREG = 0xFF;

struct Opnd {
    uint8_t kind;
    uint8_t reg;        /* K_REG: the register's number (AH-BH: 0-3 with hi) */
    uint8_t hi;         /* AH, CH, DH, BH */
    uint8_t size;       /* bytes */
    uint8_t base, index, scale; /* K_MEM: GPR numbers (NOREG none), scale as a shift */
    uint8_t flags;      /* K_MEM: OPND_FS, OPND_A16 */
    uint32_t disp;      /* K_MEM: displacement; K_IMM: the value */
};
enum : uint8_t { OPND_FS = 1, OPND_A16 = 2 };

struct Op;
/* false: the instruction left the block (EIP set: a jump, a system op) */
typedef bool (*OpFn)(NcFrame *f, const Op *o);

struct Op {
    OpFn fn;
    uint32_t eip;
    uint8_t len;
    uint8_t osize;      /* the operand size in bytes */
    uint8_t asize;      /* the address size in bytes (2: a 67 prefix) */
    uint8_t rep;        /* 1: REP / REPE, 2: REPNE */
    uint8_t end;        /* the block ends with it */
    uint8_t pad;
    uint16_t aux;       /* the handler's (a condition, a system op, a sub-operation) */
    Opnd a, b, c;
    uint32_t imm;       /* a second immediate */
};

/* ---------------------------------------------------------------- memory */

template <int S> static inline uint32_t mrd(uint32_t ea)
{
    if constexpr (S == 1) {
        return nc_imem_rd8(ea);
    } else if constexpr (S == 2) {
        return nc_imem_rd16(ea);
    } else {
        return nc_imem_rd32(ea);
    }
}

template <int S> static inline void mwr(uint32_t ea, uint32_t v)
{
    if constexpr (S == 1) {
        nc_imem_wr8(ea, (uint8_t)v);
    } else if constexpr (S == 2) {
        nc_imem_wr16(ea, (uint16_t)v);
    } else {
        nc_imem_wr32(ea, v);
    }
}

static inline void mrd128(uint32_t ea, uint32_t *v)
{
    const uint64_t lo = nc_imem_rd64(ea), hi = nc_imem_rd64(ea + 8);
    memcpy(v, &lo, 8);
    memcpy(v + 2, &hi, 8);
}

static inline void mwr128(uint32_t ea, const uint32_t *v)
{
    uint64_t lo, hi;
    memcpy(&lo, v, 8);
    memcpy(&hi, v + 2, 8);
    nc_imem_wr64(ea, lo);
    nc_imem_wr64(ea + 8, hi);
}

static inline uint32_t ea(const NcFrame *f, const Opnd &o)
{
    uint32_t a = o.disp;
    if (o.base != NOREG) {
        a += (uint32_t)f->gregs[o.base];
    }
    if (o.index != NOREG) {
        a += (uint32_t)f->gregs[o.index] << o.scale;
    }
    if (o.flags) {
        if (o.flags & OPND_A16) {
            a &= 0xFFFF;
        }
        if (o.flags & OPND_FS) {
            a += f->fs_base;
        }
    }
    return a;
}

/* ------------------------------------------------------------- registers */

template <int S> constexpr uint32_t MASK = S == 1 ? 0xFFu : S == 2 ? 0xFFFFu : 0xFFFFFFFFu;
template <int S> constexpr uint32_t SIGN = S == 1 ? 0x80u : S == 2 ? 0x8000u : 0x80000000u;
template <int S> constexpr unsigned SZ = S == 1 ? 0 : S == 2 ? 1 : 2;
template <int S> constexpr unsigned BITS = 8 * S;

template <int S> static inline uint32_t greg(const NcFrame *f, unsigned r, bool hi = false)
{
    const uint32_t v = (uint32_t)f->gregs[r];
    if constexpr (S == 1) {
        return hi ? (v >> 8) & 0xFF : v & 0xFF;
    } else {
        return v & MASK<S>;
    }
}

template <int S> static inline void sreg(NcFrame *f, unsigned r, uint32_t v, bool hi = false)
{
    const uint32_t old = (uint32_t)f->gregs[r];
    if constexpr (S == 1) {
        f->gregs[r] = hi ? (old & 0xFFFF00FFu) | (v & 0xFF) << 8 : (old & 0xFFFFFF00u) | (v & 0xFF);
    } else if constexpr (S == 2) {
        f->gregs[r] = (old & 0xFFFF0000u) | (v & 0xFFFF);
    } else {
        f->gregs[r] = v;
    }
}

template <int S> static inline uint32_t greg(const NcFrame *f, const Opnd &o)
{
    return greg<S>(f, o.reg, o.hi);
}

template <int S> static inline void sreg(NcFrame *f, const Opnd &o, uint32_t v)
{
    sreg<S>(f, o.reg, v, o.hi);
}

/* An operand's value (its address already taken for memory: a). */
template <int S> static inline uint32_t get(const NcFrame *f, const Opnd &o, uint32_t a)
{
    switch (o.kind) {
    case K_REG: return greg<S>(f, o);
    case K_MEM: return mrd<S>(a);
    default: return o.disp & MASK<S>;
    }
}

template <int S> static inline uint32_t get(const NcFrame *f, const Opnd &o)
{
    return get<S>(f, o, o.kind == K_MEM ? ea(f, o) : 0);
}

/* the store of a memory operand (the register's write goes after the last access) */
static inline uint32_t addr_of(const NcFrame *f, const Opnd &o)
{
    return o.kind == K_MEM ? ea(f, o) : 0;
}

/* ----------------------------------------------------------------- flags */

static inline void cc(NcFrame *f, uint32_t op, uint32_t d, uint32_t a, uint32_t b, uint32_t aux = 0)
{
    f->cc_op = op;
    f->cc_dst = d;
    f->cc_src1 = a;
    f->cc_src2 = b;
    f->cc_aux = aux;
}

/* ---------------------------------------------------------- the decoders */

/* An operand of the decoded instruction (false: not one the interpreter
 * takes, a segment register as a value among them). */
bool opnd(const ZydisDecodedOperand &z, Opnd &o);

/* Each group's decoder: fills op's handler and operands, false when the
 * instruction isn't the group's. */
bool decode_int(const ZydisDecodedInstruction &in, const ZydisDecodedOperand *ops, Op &op);
bool decode_x87(const ZydisDecodedInstruction &in, const ZydisDecodedOperand *ops, Op &op);
bool decode_simd(const ZydisDecodedInstruction &in, const ZydisDecodedOperand *ops, Op &op);

/* The system op at the instruction to the core (interp.cpp): false, the
 * block ends there. */
bool sysop(NcFrame *f, enum NcSysOp op, unsigned size);
/* HLT: nc_cpu_run returns. */
bool halt(NcFrame *f);
/* SIDT / SGDT's values (the core's configuration). */
void table_regs(const NcFrame *f, bool idt, uint16_t *limit, uint32_t *base);

} // namespace interp

#endif
