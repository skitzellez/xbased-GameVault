/*
 * xbased native core — the AArch64 translator's block compiler (cpu/a64):
 * a block's decoded instructions, its flag liveness, and the helpers the
 * integer (translate.cpp) and floating-point (translate_fp.cpp) halves share.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef NATIVE_CPU_A64_TRANSLATE_H
#define NATIVE_CPU_A64_TRANSLATE_H

#include "native/cpu/a64/jit.h"

#include <functional>

namespace a64jit {

using namespace a64;

constexpr uint32_t FL_CF = NC_FL_CF, FL_PF = NC_FL_PF, FL_AF = NC_FL_AF, FL_ZF = NC_FL_ZF, FL_SF = NC_FL_SF,
                   FL_OF = NC_FL_OF;
constexpr uint32_t FL_NZCV = FL_CF | FL_ZF | FL_SF | FL_OF;
constexpr uint32_t FL_ALL = NC_FL_ARITH;

/* scratch registers (x16 and x17 are the stubs') */
enum : unsigned { T0 = 0, T1, T2, T3, T4, T5, T6, T7, T8, T9, T10, T11 };
/* scratch vector registers */
enum : unsigned { V0 = 0, V1, V2, V3, V4, V5, V6, V7 };

struct Insn {
    ZydisDecodedInstruction in;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    uint32_t eip;
    uint32_t live;          /* arithmetic flags live after it */
};

/* A guest GPR operand: its number, size in bytes, AH-BH */
struct GReg {
    int idx;
    unsigned size;
    bool hi;
};
GReg gr(ZydisRegister r);

/* A memory operand's address: a W register (the guest address), or for a
 * stack-like base an X register and an immediate offset (direct). */
struct MemRef {
    unsigned reg;
    int32_t off;
    bool direct;
};

class Translator {
public:
    Translator(NcCpu *cpu, Block *b, uint32_t *code, uint32_t *limit);

    /* the block: decode, liveness, code; false when the buffer ran out */
    bool run();

    /* ------------------------------------------------ shared helpers */
    Runtime rt;
    NcCpu *cpu;
    Asm a;
    Block *b;
    std::vector<Insn> insns;
    size_t cur = 0;
    bool inv = false;           /* C is CF inverted */
    bool checked = false;       /* its accesses through the window table (jit.cpp grp_checked) */
    bool own_check = false;     /* it looks at its guest code first (self_check) */
    X87State x87;
    X87State insn_x87;          /* the x87 state at the instruction's start */
    bool x87_block = false;     /* the block has x87 arithmetic (its precision checked at the start) */
    uint16_t fcw_pc = 0;        /* the x87's precision control (0x300) the block is made for */
    unsigned fcw_rc = 0;        /* and its rounding (x86's RC) */
    bool rc_on = false;         /* FPCR has that rounding now (rc_mode, translate_fp.cpp) */
    uint32_t live_out = FL_ALL; /* the flags read after the block */
    uint32_t self_in = FL_ALL;  /* the flags the block reads before it writes them */

    struct PendingExit {
        uint32_t *site;
        uint32_t target;
        bool cond;              /* a B.cond (its reach 1 MiB: a trampoline beside it) */
    };
    std::vector<PendingExit> exits;
    struct Cold {
        uint32_t *site;
        std::function<void()> emit;
    };
    std::vector<Cold> cold;

    const Insn &I() const { return insns[cur]; }
    uint32_t eip() const { return insns[cur].eip; }
    uint32_t next_eip() const { return insns[cur].eip + insns[cur].in.length; }
    uint32_t live() const { return insns[cur].live; }

    /* guest memory */
    void fault_point();
    bool ea(const ZydisDecodedOperand &o, unsigned tmp, MemRef &m, int32_t extra = 0);
    bool ea_reg(const ZydisDecodedOperand &o, unsigned tmp, int32_t extra = 0); /* into tmp as a W register */
    void mem(unsigned size, unsigned opc, unsigned rt, const MemRef &m);
    void fmem(unsigned size, bool load, unsigned vt, const MemRef &m);

    /* GPR operands */
    unsigned rreg(const GReg &g, unsigned tmp, bool zext = true);
    void wreg(const GReg &g, unsigned src);

    /* flags: the ARMv8.4/8.5 forms where the core has them, ARMv8.0 sequences
     * through x16/x17 where it doesn't */
    void cfinv();
    void rmif(unsigned xn, unsigned rot, unsigned mask);
    void stk(unsigned opc, unsigned rtr, unsigned reg, int32_t off);   /* a stack word (opc 0 store, 1 load) */
    unsigned chk(unsigned reg, int32_t off, unsigned bytes);
    void axflag();
    /* rd = src (S or D) to a 32- or 64-bit integer x86's way, truncated or in
     * the current rounding: a NaN or a value out of range the indefinite */
    void fcvt_int(unsigned type, unsigned src, unsigned rd, bool x64, bool trunc);
    void rc_mode(bool on);
    void flags_normal();            /* C = CF */
    void store_pfaf(unsigned res, unsigned aux);
    Cond cond(unsigned cc);         /* the x86 condition (0-15) on the flags; P/NP not */
    void save_flags(unsigned xt) { a.mrs_nzcv(xt); }
    void restore_flags(unsigned xt) { a.msr_nzcv(xt); }

    /* exits */
    void exit_prep(bool block_end = false); /* the state a block boundary wants (its end: live_out's) */
    void exit_to(uint32_t target);  /* a chained jump */
    void exit_dispatch_w0();        /* to the guest address in w0 */
    void exit_sysop(uint32_t at, unsigned op, unsigned size);
    void exit_interp(uint32_t at);
    void interp_here();
    void cold_branch(uint32_t *site, std::function<void()> emit) { cold.push_back({site, std::move(emit)}); }

    /* the x87 cache (translate_fp.cpp) */
    unsigned st(int i);             /* ST(i) loaded, its D register */
    unsigned st_w(int i);           /* ST(i) to be written: its D register, marked */
    void x87_push();
    void x87_pop();
    void x87_writeback();
    void x87_top_reg();             /* RTOP loaded (once a block) */
    uint16_t x87_state_index(const X87State &s);

    bool self_check();              /* after run(): the way into a block that looks at its guest code */

    /* instruction groups */
    enum Result { CONTINUE, END, FALLBACK, FAIL };
    Result insn_int();
    Result insn_fp();               /* x87, SSE, MMX (translate_fp.cpp) */
    bool fp_class(const ZydisDecodedInstruction &in) const;
    bool mmx_class(const Insn &i) const;

private:
    bool decode();
    void liveness();
    uint32_t flags_read_from(uint32_t at, int depth, unsigned &budget);
    uint32_t block_live_out(int tail, uint32_t tail_eip);
    uint32_t block_live_in();
    Result alu(ZydisMnemonic m);
    Result incdec(bool dec);
    Result shift(ZydisMnemonic m);
    Result shiftd(bool left);
    Result muldiv(ZydisMnemonic m);
    Result string_op(ZydisMnemonic m);
    Result jcc(unsigned cc);
    Result loopcc(ZydisMnemonic m);
    Result call();
    Result ret();
    Result push();
    Result pop();
    Result bt(ZydisMnemonic m);
    Result bitscan(bool rev);
    Result setcc_cmov(ZydisMnemonic m, unsigned cc);
    Result xchg_like(ZydisMnemonic m);
    Result rdtsc();
    Result lahf_sahf(bool load);
    void parity_branch(bool want_even, uint32_t **site);
};

} // namespace a64jit

#endif
