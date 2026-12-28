/*
 * xbased native core — the AArch64 translator's floating point: the x87
 * (on doubles, as the shared frame keeps it), SSE on NEON, MMX (cpu/a64).
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The x87 stack: a block knows TOP relative to its start (x87.delta), keeps
 * each slot it touches in d8 + (slot relative to the entry TOP) and writes
 * them back with TOP and the tag word at its exits; RTOP holds the entry
 * TOP from the block's first x87 instruction on.
 */
#include "native/cpu/a64/translate.h"

namespace a64jit {

void Translator::x87_top_reg()
{
    if (!x87.used) {
        a.ldrb(RTOP, RS, F_TOP);
        x87.used = true;
    }
}

/* x16 = the frame's address of relative slot rel's physical register */
static void slot_addr(Asm &a, unsigned rel)
{
    a.addsub_imm(false, false, false, 16, RTOP, rel);
    a.logici(false, 0, 16, 16, 7);
    a.add(16, RS, 16, true, LSL, 3);
}

unsigned Translator::st(int i)
{
    x87_top_reg();
    const unsigned rel = (unsigned)(x87.delta + i) & 7;
    if (!(x87.loaded & (1u << rel))) {
        slot_addr(a, rel);
        a.fldst(3, true, VST + rel, 16, F_ST);
        x87.loaded |= (uint8_t)(1u << rel);
    }
    return VST + rel;
}

unsigned Translator::st_w(int i)
{
    x87_top_reg();
    const unsigned rel = (unsigned)(x87.delta + i) & 7;
    x87.loaded |= (uint8_t)(1u << rel);
    x87.dirty |= (uint8_t)(1u << rel);
    return VST + rel;
}

/* (a push is taken to be onto an empty register: a slot pushed and popped
 * again in the block is as it was at its exit, its value and tag left) */
void Translator::x87_push()
{
    x87_top_reg();
    x87.delta = (int8_t)((x87.delta - 1) & 7);
    const uint8_t bit = (uint8_t)(1u << (x87.delta & 7));
    if (!(x87.tag_clr & bit)) {
        x87.pushed |= bit; /* (popped before in the block: valid at its start, as it must be again at a pop) */
    }
    x87.tag_set |= bit;
    x87.tag_clr &= (uint8_t)~bit;
}

void Translator::x87_pop()
{
    x87_top_reg();
    const uint8_t bit = (uint8_t)(1u << (x87.delta & 7));
    if (x87.pushed & bit) {
        x87.pushed &= (uint8_t)~bit;
    } else {
        x87.tag_clr |= bit;
    }
    x87.tag_set &= (uint8_t)~bit;
    x87.dirty &= (uint8_t)~bit; /* empty now: its value nobody reads */
    x87.delta = (int8_t)((x87.delta + 1) & 7);
}

/* the 8-bit mask m rotated left by RTOP into w16 */
static void rot_mask(Asm &a, uint8_t m)
{
    a.movz(16, (uint32_t)m | (uint32_t)m << 8);
    a.lslv(16, 16, RTOP);
    a.ubfx(16, 16, 8, 8);
}

void Translator::x87_writeback()
{
    if (x87.mmx) {
        for (unsigned i = 0; i < 8; i++) {
            if (x87.dirty & (1u << i)) {
                a.fldst(3, false, VMM + i, RS, F_ST + 8 * (int32_t)i);
            }
        }
        /* TOP 0 and every register valid (EMMS: none) */
        if (x87.emms) {
            a.strh(ZR, RS, F_TOP);
        } else {
            a.movz(16, 0xFF00);
            a.strh(16, RS, F_TOP);
        }
        if (x87.dirty) {
            a.ldrb(17, RS, F_MMX);
            a.logici(false, 1, 17, 17, x87.dirty, 16);
            a.strb(17, RS, F_MMX);
        }
        return;
    }
    if (!x87.used) {
        return;
    }
    for (unsigned rel = 0; rel < 8; rel++) {
        if (x87.dirty & (1u << rel)) {
            slot_addr(a, rel);
            a.fldst(3, false, VST + rel, 16, F_ST);
        }
    }
    if (x87.tag_set || x87.tag_clr) {
        a.ldrb(17, RS, F_FTW);
        if (x87.tag_clr) {
            rot_mask(a, x87.tag_clr);
            a.bic(17, 17, 16);
        }
        if (x87.tag_set) {
            rot_mask(a, x87.tag_set);
            a.orr(17, 17, 16);
        }
        a.strb(17, RS, F_FTW);
    }
    if (x87.dirty) {
        /* written as x87 values: not MMX ones any more */
        a.ldrb(17, RS, F_MMX);
        rot_mask(a, x87.dirty);
        a.bic(17, 17, 16);
        a.strb(17, RS, F_MMX);
    }
    if (x87.delta & 7) {
        a.addsub_imm(false, false, false, 16, RTOP, (unsigned)(x87.delta & 7));
        a.logici(false, 0, 16, 16, 7);
        a.strb(16, RS, F_TOP);
    }
}

/* ----------------------------------------------------------- the x87 */

namespace {

/* an x87 instruction's operands: its memory one, its stack registers in order */
struct XOps {
    const ZydisDecodedOperand *m = nullptr;
    unsigned msize = 0;
    int st[3] = {0, 0, 0};
    unsigned nst = 0;
    /* the stack register besides ST0 of a two-register form (ST1 if none) */
    int other() const { return nst >= 2 ? (st[0] ? st[0] : st[1]) : 1; }
};

static XOps x87_operands(const Insn &ins)
{
    XOps x;
    for (unsigned i = 0; i < ins.in.operand_count; i++) {
        const ZydisDecodedOperand &o = ins.ops[i];
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && o.reg.value >= ZYDIS_REGISTER_ST0 &&
            o.reg.value <= ZYDIS_REGISTER_ST7) {
            if (x.nst < 3) {
                x.st[x.nst++] = o.reg.value - ZYDIS_REGISTER_ST0;
            }
        } else if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && !x.m) {
            x.m = &o;
            x.msize = o.size / 8;
        }
    }
    return x;
}

} // namespace

/* the result in register r rounded to single when the precision asks */
static void x87_round(Translator &t, unsigned r)
{
    if (t.fcw_pc == 0) {
        t.a.fcvt_sd(V7, r);
        t.a.fcvt_ds(r, V7);
    }
}

/* Without FEAT_AFP the default NaN of an invalid operation is positive; x86's
 * (the indefinite) is negative: the lanes whose result is a NaN from no NaN
 * get the sign. nan_in before the operation (its inputs' lanes that aren't
 * NaNs into V5), nan_out after it. */
static void nan_in(Translator &t, bool dbl, bool q, unsigned x, int y)
{
    if (t.rt.afp) {
        return;
    }
    /* (a scalar's: its lane alone, a NaN in the others raises nothing) */
    const uint32_t eq = q ? V_FCMEQ : V_FCMEQ | V_SCALAR;
    t.a.v3(eq, q, dbl, V5, x, x);
    if (y >= 0) {
        t.a.v3(eq, q, dbl, V6, (unsigned)y, (unsigned)y);
        t.a.v3(V_AND, q, 0, V5, V5, V6);
    }
}

static void nan_out(Translator &t, bool dbl, bool q, unsigned r)
{
    if (t.rt.afp) {
        return;
    }
    t.a.v3(q ? V_FCMEQ : V_FCMEQ | V_SCALAR, q, dbl, V6, r, r);
    t.a.v3(V_BIC, q, 0, V5, V5, V6);
    t.a.vshift_l(V_SHL, q, dbl ? 64 : 32, V5, V5, dbl ? 63 : 31);
    t.a.v3(V_ORR, q, 0, r, r, V5);
}

/* a memory operand's value as a double in V0 (float, double or integer) */
static bool x87_load_mem(Translator &t, const ZydisDecodedOperand &o, bool integer, unsigned size)
{
    MemRef m;
    if (!t.ea(o, T0, m)) {
        return false;
    }
    if (integer) {
        if (size == 2) {
            t.mem(1, 3, T1, m);
            t.a.scvtf(1, V0, T1);
        } else if (size == 4) {
            t.mem(2, 1, T1, m);
            t.a.scvtf(1, V0, T1);
        } else if (size == 8) {
            /* exact in the x87's 64 bits: not inexact past a double's 53 */
            t.mem(3, 1, T1, m);
            t.a.mrs_fpsr(16);
            t.a.scvtf(1, V0, T1, true);
            t.a.msr_fpsr(16);
        } else {
            return false;
        }
    } else if (size == 4) {
        t.fmem(2, true, V0, m);
        t.a.fcvt_ds(V0, V0);
    } else if (size == 8) {
        /* a signalling NaN quieted as the x87 loads it (x * 1 is x otherwise,
         * both zeros in every rounding mode: x - +0 is -0 for +0 rounding down) */
        t.fmem(3, true, V0, m);
        t.a.fmov_imm(1, V7, 0x70);
        t.a.fp2(1, 0, V0, V0, V7);
    } else {
        return false;
    }
    return true;
}

/* V0 = src rounded to an integer by the control word's rounding mode (the
 * block's, cpu/a64/translate.cpp); inexact (PE) when it isn't one, as the
 * x87 has it: FRINTN, M, P and Z don't say. Not for a NaN (invalid only),
 * nor for FIST's integers of bits bits past their range (the same). */
static void x87_round_rc(Translator &t, unsigned src, unsigned bits = 0)
{
    static const unsigned mode[4] = {0, 2, 1, 3};   /* nearest, down, up, toward zero */
    t.a.frint(1, mode[t.fcw_rc & 3], V0, src);
    t.a.v3(V_FCMEQ | V_SCALAR, false, 1, V6, V0, src);
    t.a.umov(3, 16, V6, 0);
    uint32_t *inexact = t.a.p;
    t.a.cbz(16, t.a.p, true);
    uint32_t *back = t.a.p;
    t.cold_branch(inexact, [&t, src, back, bits]() {
        t.a.v3(V_FCMEQ | V_SCALAR, false, 1, V6, src, src);
        t.a.umov(3, 16, V6, 0);
        uint32_t *nan = t.a.p;
        t.a.cbz(16, t.a.p, true);
        uint32_t *out = nullptr;
        if (bits) {
            /* 2^(bits-1) <= V0 or V0 < -2^(bits-1) */
            t.a.movz(16, (uint32_t)(0x3FF + bits - 1) << 4, 3, true);   /* its top 16 bits */
            t.a.fmov_from_gp(1, V7, 16);
            t.a.v3(V_FCMGE | V_SCALAR, false, 1, V6, V0, V7);
            t.a.fneg(1, V7, V7);
            t.a.v3(V_FCMGT | V_SCALAR, false, 1, V5, V7, V0);
            t.a.v3(V_ORR, false, 0, V6, V6, V5);
            t.a.umov(3, 16, V6, 0);
            out = t.a.p;
            t.a.cbnz(16, t.a.p, true);
        }
        t.a.mrs_fpsr(16);
        t.a.logici(true, 1, 16, 16, 0x10);
        t.a.msr_fpsr(16);
        Asm::patch(nan, t.a.p);
        if (out) {
            Asm::patch(out, t.a.p);
        }
        t.a.b(back);
    });
}

/* FCOM's condition codes (C0 C2 C3 from fcmp's NZCV; C1 cleared) */
static void x87_fsw_from_cmp(Translator &t)
{
    t.a.cset(T1, LT);
    t.a.cset(T2, EQ);
    t.a.cset(T3, VS);
    t.a.orr(T2, T2, T3);
    t.a.ldrh(T4, RS, F_FSW);
    t.a.logici(false, 0, T4, T4, ~(uint32_t)NC_FSW_CC & 0xFFFF);
    t.a.orr(T4, T4, T1, false, LSL, 8);
    t.a.orr(T4, T4, T3, false, LSL, 10);
    t.a.orr(T4, T4, T2, false, LSL, 14);
    t.a.strh(T4, RS, F_FSW);
}

static Translator::Result x87_insn(Translator &t)
{
    const Insn &ins = t.I();
    const ZydisMnemonic mn = ins.in.mnemonic;
    const XOps x = x87_operands(ins);
    Asm &a = t.a;
    enum { NONE, ADD, SUB, SUBR, MUL, DIV, DIVR } arith = NONE;
    bool pop = false, integer = false;
    switch (mn) {
    case ZYDIS_MNEMONIC_FADD: arith = ADD; break;
    case ZYDIS_MNEMONIC_FADDP: arith = ADD; pop = true; break;
    case ZYDIS_MNEMONIC_FIADD: arith = ADD; integer = true; break;
    case ZYDIS_MNEMONIC_FSUB: arith = SUB; break;
    case ZYDIS_MNEMONIC_FSUBP: arith = SUB; pop = true; break;
    case ZYDIS_MNEMONIC_FISUB: arith = SUB; integer = true; break;
    case ZYDIS_MNEMONIC_FSUBR: arith = SUBR; break;
    case ZYDIS_MNEMONIC_FSUBRP: arith = SUBR; pop = true; break;
    case ZYDIS_MNEMONIC_FISUBR: arith = SUBR; integer = true; break;
    case ZYDIS_MNEMONIC_FMUL: arith = MUL; break;
    case ZYDIS_MNEMONIC_FMULP: arith = MUL; pop = true; break;
    case ZYDIS_MNEMONIC_FIMUL: arith = MUL; integer = true; break;
    case ZYDIS_MNEMONIC_FDIV: arith = DIV; break;
    case ZYDIS_MNEMONIC_FDIVP: arith = DIV; pop = true; break;
    case ZYDIS_MNEMONIC_FIDIV: arith = DIV; integer = true; break;
    case ZYDIS_MNEMONIC_FDIVR: arith = DIVR; break;
    case ZYDIS_MNEMONIC_FDIVRP: arith = DIVR; pop = true; break;
    case ZYDIS_MNEMONIC_FIDIVR: arith = DIVR; integer = true; break;
    default: break;
    }
    if (arith != NONE) {
        /* dst op= src: a memory source with ST0, or two stack registers */
        unsigned dst, src;
        int dst_i;
        if (x.m) {
            if (!x87_load_mem(t, *x.m, integer, x.msize)) {
                return Translator::FALLBACK;
            }
            src = V0;
            dst_i = 0;
        } else if (x.nst >= 2) {
            src = t.st(x.st[1]);
            dst_i = x.st[0];
        } else {
            return Translator::FALLBACK;
        }
        const unsigned dv = t.st(dst_i);
        dst = t.st_w(dst_i);
        nan_in(t, true, true, dv, (int)src);
        switch (arith) {
        case ADD: a.fp2(1, 2, dst, dst, src); break;
        case SUB: a.fp2(1, 3, dst, dst, src); break;
        case SUBR: a.fp2(1, 3, dst, src, dst); break;
        case MUL: a.fp2(1, 0, dst, dst, src); break;
        case DIV: a.fp2(1, 1, dst, dst, src); break;
        default: a.fp2(1, 1, dst, src, dst); break;
        }
        nan_out(t, true, true, dst);
        x87_round(t, dst);
        if (pop) {
            t.x87_pop();
        }
        return Translator::CONTINUE;
    }
    switch (mn) {
    case ZYDIS_MNEMONIC_FLD:
    case ZYDIS_MNEMONIC_FILD: {
        if (x.m) {
            if (!x87_load_mem(t, *x.m, mn == ZYDIS_MNEMONIC_FILD, x.msize)) {
                return Translator::FALLBACK;
            }
            t.x87_push();
            a.fmov(1, t.st_w(0), V0);
        } else {
            if (x.nst < 2) {
                return Translator::FALLBACK;
            }
            const unsigned v = t.st(x.other());
            a.fmov(1, V0, v);
            t.x87_push();
            a.fmov(1, t.st_w(0), V0);
        }
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_FLDZ: case ZYDIS_MNEMONIC_FLD1: case ZYDIS_MNEMONIC_FLDPI: case ZYDIS_MNEMONIC_FLDL2E:
    case ZYDIS_MNEMONIC_FLDL2T: case ZYDIS_MNEMONIC_FLDLG2: case ZYDIS_MNEMONIC_FLDLN2: {
        double c;
        switch (mn) {
        case ZYDIS_MNEMONIC_FLDZ: c = 0.0; break;
        case ZYDIS_MNEMONIC_FLD1: c = 1.0; break;
        case ZYDIS_MNEMONIC_FLDPI: c = 3.14159265358979323846; break;
        case ZYDIS_MNEMONIC_FLDL2E: c = 1.44269504088896340736; break;
        case ZYDIS_MNEMONIC_FLDL2T: c = 3.32192809488736234787; break;
        case ZYDIS_MNEMONIC_FLDLG2: c = 0.301029995663981195214; break;
        default: c = 0.693147180559945309417; break;
        }
        uint64_t bits;
        memcpy(&bits, &c, 8);
        t.x87_push();
        a.movi(T1, bits, true);
        a.fmov_from_gp(1, t.st_w(0), T1);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_FST:
    case ZYDIS_MNEMONIC_FSTP:
    case ZYDIS_MNEMONIC_FIST:
    case ZYDIS_MNEMONIC_FISTP: {
        const bool p = mn == ZYDIS_MNEMONIC_FSTP || mn == ZYDIS_MNEMONIC_FISTP;
        const bool in = mn == ZYDIS_MNEMONIC_FIST || mn == ZYDIS_MNEMONIC_FISTP;
        const unsigned v = t.st(0);
        if (!x.m && x.nst < 2) {
            return Translator::FALLBACK;
        }
        if (!x.m) {
            a.fmov(1, t.st_w(x.other()), v);
        } else {
            const unsigned dsize = x.msize;
            MemRef m;
            if (in) {
                if (dsize != 2 && dsize != 4 && dsize != 8) {
                    return Translator::FALLBACK;
                }
                x87_round_rc(t, v, dsize * 8);
                /* out of range or a NaN: the integer indefinite */
                if (dsize == 8) {
                    t.fcvt_int(1, V0, T1, true, true);
                } else {
                    t.fcvt_int(1, V0, T1, false, true);
                    if (dsize == 2) {
                        /* past 16 bits: the indefinite, invalid */
                        a.sxth(T2, T1);
                        a.eor(T2, T2, T1);
                        uint32_t *ok = a.p;
                        a.cbz(T2, a.p);
                        a.movz(T1, 0x8000);
                        a.mrs_fpsr(16);
                        a.logici(true, 1, 16, 16, 0x1);
                        a.msr_fpsr(16);
                        Asm::patch(ok, a.p);
                    }
                }
                if (!t.ea(*x.m, T0, m)) {
                    return Translator::FALLBACK;
                }
                t.mem(dsize == 2 ? 1 : dsize == 4 ? 2 : 3, 0, T1, m);
            } else {
                if (dsize != 4 && dsize != 8) {
                    return Translator::FALLBACK;
                }
                if (!t.ea(*x.m, T0, m)) {
                    return Translator::FALLBACK;
                }
                if (dsize == 4) {
                    a.fcvt_sd(V0, v);
                    t.fmem(2, false, V0, m);
                } else {
                    /* a signalling NaN stored quiet, as the x87 stores it */
                    a.fmov_imm(1, V7, 0x70);
                    a.fp2(1, 0, V0, v, V7);
                    t.fmem(3, false, V0, m);
                }
            }
        }
        if (p) {
            t.x87_pop();
        }
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_FXCH: {
        const int i = x.other();
        const unsigned r0 = t.st(0), ri = t.st(i);
        a.fmov(1, V0, r0);
        a.fmov(1, t.st_w(0), ri);
        a.fmov(1, t.st_w(i), V0);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_FCHS:
    case ZYDIS_MNEMONIC_FABS: {
        /* the sign bit itself, a NaN's too */
        const unsigned r0 = t.st(0);
        a.fmov_to_gp(1, T1, r0);
        if (mn == ZYDIS_MNEMONIC_FCHS) {
            a.logici(true, 2, T1, T1, 1ull << 63);
        } else {
            a.logici(true, 0, T1, T1, ~(1ull << 63));
        }
        a.fmov_from_gp(1, t.st_w(0), T1);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_FSQRT: {
        const unsigned r0 = t.st(0);
        const unsigned d = t.st_w(0);
        nan_in(t, true, true, r0, -1);
        a.fsqrt(1, d, r0);
        nan_out(t, true, true, d);
        x87_round(t, d);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_FRNDINT: {
        const unsigned r0 = t.st(0);
        x87_round_rc(t, r0);
        a.fmov(1, t.st_w(0), V0);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_FCOM: case ZYDIS_MNEMONIC_FCOMP: case ZYDIS_MNEMONIC_FCOMPP:
    case ZYDIS_MNEMONIC_FUCOM: case ZYDIS_MNEMONIC_FUCOMP: case ZYDIS_MNEMONIC_FUCOMPP:
    case ZYDIS_MNEMONIC_FICOM: case ZYDIS_MNEMONIC_FICOMP: case ZYDIS_MNEMONIC_FTST: {
        unsigned src;
        const bool icmp = mn == ZYDIS_MNEMONIC_FICOM || mn == ZYDIS_MNEMONIC_FICOMP;
        bool zero = mn == ZYDIS_MNEMONIC_FTST;
        if (zero) {
            src = 0;
        } else if (x.m) {
            if (!x87_load_mem(t, *x.m, icmp, x.msize)) {
                return Translator::FALLBACK;
            }
            src = V0;
        } else {
            src = t.st(x.other());
        }
        const unsigned r0 = t.st(0);
        const bool keep = (t.live() & FL_NZCV) != 0;
        if (keep) {
            t.save_flags(T6);
        }
        /* FCOM, FICOM and FTST: invalid for a quiet NaN too (FUCOM: a signalling one) */
        const bool sig = mn != ZYDIS_MNEMONIC_FUCOM && mn != ZYDIS_MNEMONIC_FUCOMP && mn != ZYDIS_MNEMONIC_FUCOMPP;
        if (zero) {
            a.fcmpe0(1, r0);
        } else if (sig) {
            a.fcmpe(1, r0, src);
        } else {
            a.fcmp(1, r0, src);
        }
        x87_fsw_from_cmp(t);
        if (keep) {
            t.restore_flags(T6);
        }
        if (mn == ZYDIS_MNEMONIC_FCOMP || mn == ZYDIS_MNEMONIC_FUCOMP || mn == ZYDIS_MNEMONIC_FICOMP) {
            t.x87_pop();
        } else if (mn == ZYDIS_MNEMONIC_FCOMPP || mn == ZYDIS_MNEMONIC_FUCOMPP) {
            t.x87_pop();
            t.x87_pop();
        }
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_FCOMI: case ZYDIS_MNEMONIC_FCOMIP: case ZYDIS_MNEMONIC_FUCOMI: case ZYDIS_MNEMONIC_FUCOMIP: {
        const int i = x.other();
        const unsigned r0 = t.st(0), ri = t.st(i);
        if (mn == ZYDIS_MNEMONIC_FCOMI || mn == ZYDIS_MNEMONIC_FCOMIP) {
            a.fcmpe(1, r0, ri);
        } else {
            a.fcmp(1, r0, ri);
        }
        if (t.live() & (FL_PF | FL_AF)) {
            a.cset(T1, VC);
            t.store_pfaf(T1, T1);
        }
        t.axflag(); /* ZF: equal or unordered; C: !CF */
        t.inv = true;
        if (mn == ZYDIS_MNEMONIC_FCOMIP || mn == ZYDIS_MNEMONIC_FUCOMIP) {
            t.x87_pop();
        }
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_FCMOVB: case ZYDIS_MNEMONIC_FCMOVBE: case ZYDIS_MNEMONIC_FCMOVE: case ZYDIS_MNEMONIC_FCMOVNB:
    case ZYDIS_MNEMONIC_FCMOVNBE: case ZYDIS_MNEMONIC_FCMOVNE: {
        unsigned cc;
        switch (mn) {
        case ZYDIS_MNEMONIC_FCMOVB: cc = 2; break;
        case ZYDIS_MNEMONIC_FCMOVNB: cc = 3; break;
        case ZYDIS_MNEMONIC_FCMOVE: cc = 4; break;
        case ZYDIS_MNEMONIC_FCMOVNE: cc = 5; break;
        case ZYDIS_MNEMONIC_FCMOVBE: cc = 6; break;
        default: cc = 7; break;
        }
        const int i = x.other();
        const unsigned r0 = t.st(0), ri = t.st(i);
        const Cond c = t.cond(cc);
        a.fcsel(1, t.st_w(0), ri, r0, c);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_FNSTSW: {
        t.x87_top_reg();
        a.ldrh(T1, RS, F_FSW);
        fpsr_flags(a, T3, T4);  /* the exception flags raised since the last transition (jit.h) */
        a.orr(T1, T1, T3);
        a.addsub_imm(false, false, false, T2, RTOP, (unsigned)(t.x87.delta & 7));
        a.logici(false, 0, T2, T2, 7);
        a.orr(T1, T1, T2, false, LSL, 11);
        if (!x.m) {
            /* FNSTSW AX */
            const ZydisDecodedOperand &o = ins.ops[0];
            if (o.type != ZYDIS_OPERAND_TYPE_REGISTER) {
                return Translator::FALLBACK;
            }
            a.bfi(greg(NC_EAX), T1, 0, 16);
        } else {
            MemRef m;
            if (!t.ea(*x.m, T0, m)) {
                return Translator::FALLBACK;
            }
            t.mem(1, 0, T1, m);
        }
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_FNSTCW: {
        MemRef m;
        if (!x.m || !t.ea(*x.m, T0, m)) {
            return Translator::FALLBACK;
        }
        a.ldrh(T1, RS, F_FCW);
        t.mem(1, 0, T1, m);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_FLDCW: {
        MemRef m;
        if (!x.m || !t.ea(*x.m, T0, m)) {
            return Translator::FALLBACK;
        }
        t.mem(1, 1, T1, m);
        a.strh(T1, RS, F_FCW);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_FNOP:
    case ZYDIS_MNEMONIC_FWAIT:
        return Translator::CONTINUE;
    case ZYDIS_MNEMONIC_FFREE:
    case ZYDIS_MNEMONIC_FFREEP: {
        /* ST(i) empty; FFREEP pops after it (of ST(0), the pop alone:
         * RalliSport Challenge 2's library, #935) */
        const bool p = mn == ZYDIS_MNEMONIC_FFREEP;
        const unsigned i = x.nst ? x.st[0] : 0;
        t.x87_top_reg();
        if (!p || i) {
            const unsigned rel = (unsigned)(t.x87.delta + i) & 7;
            t.x87.tag_clr |= (uint8_t)(1u << rel);
            t.x87.tag_set &= (uint8_t)~(1u << rel);
        }
        if (p) {
            t.x87_pop();
        }
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_FINCSTP:
        t.x87_top_reg();
        t.x87.delta = (int8_t)((t.x87.delta + 1) & 7);
        return Translator::CONTINUE;
    case ZYDIS_MNEMONIC_FDECSTP:
        t.x87_top_reg();
        t.x87.delta = (int8_t)((t.x87.delta - 1) & 7);
        return Translator::CONTINUE;
    default:
        return Translator::FALLBACK;
    }
}

/* ------------------------------------------------------------ SSE */

static unsigned xr(ZydisRegister r)
{
    return VX + (unsigned)(r - ZYDIS_REGISTER_XMM0);
}

static bool is_xmm(const ZydisDecodedOperand &o)
{
    return o.type == ZYDIS_OPERAND_TYPE_REGISTER && o.reg.value >= ZYDIS_REGISTER_XMM0 && o.reg.value <= ZYDIS_REGISTER_XMM7;
}

/* the source operand: an XMM register, or memory loaded into V1 (bytes) */
static int xsrc(Translator &t, const ZydisDecodedOperand &o, unsigned bytes)
{
    if (is_xmm(o)) {
        return (int)xr(o.reg.value);
    }
    if (o.type != ZYDIS_OPERAND_TYPE_MEMORY) {
        return -1;
    }
    MemRef m;
    if (!t.ea(o, T0, m)) {
        return -1;
    }
    t.fmem(bytes == 16 ? 4 : bytes == 8 ? 3 : 2, true, V1, m);
    return V1;
}

/* CMPPS (q) or CMPSS's lane: EQ, UNORD, NEQ and ORD quiet (FCMEQ), LT, LE,
 * NLT and NLE signalling (FCMGT, FCMGE: invalid for any NaN), as x86's */
static void cmp_pred(Translator &t, unsigned pred, bool q, unsigned d, unsigned x, unsigned y)
{
    Asm &a = t.a;
    const uint32_t sc = q ? 0 : V_SCALAR;
    switch (pred & 7) {
    case 0: a.v3(V_FCMEQ | sc, q, 0, d, x, y); break;          /* EQ */
    case 1: a.v3(V_FCMGT | sc, q, 0, d, y, x); break;          /* LT */
    case 2: a.v3(V_FCMGE | sc, q, 0, d, y, x); break;          /* LE */
    case 3:                                                    /* UNORD */
        a.v3(V_FCMEQ | sc, q, 0, V2, x, x);
        a.v3(V_FCMEQ | sc, q, 0, V3, y, y);
        a.v3(V_AND, q, 0, d, V2, V3);
        a.v2(V_NOT, q, 0, d, d);
        break;
    case 4: a.v3(V_FCMEQ | sc, q, 0, d, x, y); a.v2(V_NOT, q, 0, d, d); break;   /* NEQ */
    case 5: a.v3(V_FCMGT | sc, q, 0, d, y, x); a.v2(V_NOT, q, 0, d, d); break;   /* NLT */
    case 6: a.v3(V_FCMGE | sc, q, 0, d, y, x); a.v2(V_NOT, q, 0, d, d); break;   /* NLE */
    default:                                                   /* ORD */
        a.v3(V_FCMEQ | sc, q, 0, V2, x, x);
        a.v3(V_FCMEQ | sc, q, 0, V3, y, y);
        a.v3(V_AND, q, 0, d, V2, V3);
        break;
    }
}

/* RCP / RSQRT by the Pentium III's tables, in C */
extern "C" void nc_a64_rcp_lanes(uint32_t *v, unsigned n, unsigned rsqrt);

static Translator::Result sse_insn(Translator &t)
{
    const Insn &ins = t.I();
    const ZydisMnemonic mn = ins.in.mnemonic;
    const ZydisDecodedOperand &o0 = ins.ops[0], &o1 = ins.ops[1];
    Asm &a = t.a;
    if (ins.in.operand_count_visible >= 1 && o0.type == ZYDIS_OPERAND_TYPE_REGISTER &&
        ZydisRegisterGetClass(o0.reg.value) == ZYDIS_REGCLASS_MMX) {
        return Translator::FALLBACK;
    }
    unsigned v3op = 0;
    bool scalar = false;
    switch (mn) {
    case ZYDIS_MNEMONIC_ADDPS: v3op = V_FADD; break;
    case ZYDIS_MNEMONIC_SUBPS: v3op = V_FSUB; break;
    case ZYDIS_MNEMONIC_MULPS: v3op = V_FMUL; break;
    case ZYDIS_MNEMONIC_DIVPS: v3op = V_FDIV; break;
    case ZYDIS_MNEMONIC_MINPS: v3op = V_FMIN; break;
    case ZYDIS_MNEMONIC_MAXPS: v3op = V_FMAX; break;
    case ZYDIS_MNEMONIC_ANDPS: v3op = V_AND; break;
    case ZYDIS_MNEMONIC_ORPS: v3op = V_ORR; break;
    case ZYDIS_MNEMONIC_XORPS: v3op = V_EOR; break;
    case ZYDIS_MNEMONIC_UNPCKLPS: v3op = V_ZIP1; break;
    case ZYDIS_MNEMONIC_UNPCKHPS: v3op = V_ZIP2; break;
    case ZYDIS_MNEMONIC_ADDSS: v3op = 2; scalar = true; break;
    case ZYDIS_MNEMONIC_SUBSS: v3op = 3; scalar = true; break;
    case ZYDIS_MNEMONIC_MULSS: v3op = 0; scalar = true; break;
    case ZYDIS_MNEMONIC_DIVSS: v3op = 1; scalar = true; break;
    case ZYDIS_MNEMONIC_MINSS: v3op = 5; scalar = true; break;
    case ZYDIS_MNEMONIC_MAXSS: v3op = 4; scalar = true; break;
    default: break;
    }
    if (mn == ZYDIS_MNEMONIC_ADDSS || mn == ZYDIS_MNEMONIC_SUBSS || mn == ZYDIS_MNEMONIC_MULSS ||
        mn == ZYDIS_MNEMONIC_DIVSS || mn == ZYDIS_MNEMONIC_MINSS || mn == ZYDIS_MNEMONIC_MAXSS) {
        const int s = xsrc(t, o1, 4);
        if (s < 0 || !is_xmm(o0)) {
            return Translator::FALLBACK;
        }
        const unsigned d = xr(o0.reg.value);
        if (t.rt.afp) {
            a.fp2(0, v3op, d, d, (unsigned)s);   /* FPCR.NEP: the other lanes kept */
        } else if (v3op == 4 || v3op == 5) {
            /* x86's MIN/MAX: the second operand unless the first is less (more);
             * invalid for any NaN, as x86's */
            a.v3(V_FCMGT | V_SCALAR, false, 0, V0, v3op == 5 ? (unsigned)s : d, v3op == 5 ? d : (unsigned)s);
            a.v3(V_BSL, false, 0, V0, d, (unsigned)s);
            a.ins_elem(2, d, 0, V0, 0);
        } else {
            nan_in(t, false, false, d, s);
            a.fp2(0, v3op, V0, d, (unsigned)s);
            nan_out(t, false, false, V0);
            a.ins_elem(2, d, 0, V0, 0);
        }
        return Translator::CONTINUE;
    }
    (void)scalar;
    if (v3op) {
        const int s = xsrc(t, o1, 16);
        if (s < 0 || !is_xmm(o0)) {
            return Translator::FALLBACK;
        }
        const unsigned d = xr(o0.reg.value);
        const unsigned size = (v3op == V_ZIP1 || v3op == V_ZIP2) ? 2 : 0;
        if (!t.rt.afp && (v3op == V_FMIN || v3op == V_FMAX)) {
            a.v3(V_FCMGT, true, 0, V0, v3op == V_FMIN ? (unsigned)s : d, v3op == V_FMIN ? d : (unsigned)s);
            a.v3(V_BSL, true, 0, V0, d, (unsigned)s);
            a.vmov(d, V0);
            return Translator::CONTINUE;
        }
        const bool arith = v3op == V_FADD || v3op == V_FSUB || v3op == V_FMUL || v3op == V_FDIV;
        if (arith) {
            nan_in(t, false, true, d, s);
        }
        a.v3(v3op, true, size, d, d, (unsigned)s);
        if (arith) {
            nan_out(t, false, true, d);
        }
        return Translator::CONTINUE;
    }
    switch (mn) {
    case ZYDIS_MNEMONIC_ANDNPS: {
        const int s = xsrc(t, o1, 16);
        if (s < 0 || !is_xmm(o0)) {
            return Translator::FALLBACK;
        }
        const unsigned d = xr(o0.reg.value);
        a.v3(V_BIC, true, 0, d, (unsigned)s, d);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_SQRTPS:
    case ZYDIS_MNEMONIC_SQRTSS: {
        const bool ss = mn == ZYDIS_MNEMONIC_SQRTSS;
        const int s = xsrc(t, o1, ss ? 4 : 16);
        if (s < 0 || !is_xmm(o0)) {
            return Translator::FALLBACK;
        }
        const unsigned d = xr(o0.reg.value);
        if (!ss) {
            nan_in(t, false, true, (unsigned)s, -1);
            a.v2(V_FSQRT, true, 0, d, (unsigned)s);
            nan_out(t, false, true, d);
        } else if (t.rt.afp) {
            a.fsqrt(0, d, (unsigned)s);
        } else {
            nan_in(t, false, false, (unsigned)s, -1);
            a.fsqrt(0, V0, (unsigned)s);
            nan_out(t, false, false, V0);
            a.ins_elem(2, d, 0, V0, 0);
        }
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_MOVAPS: case ZYDIS_MNEMONIC_MOVUPS: case ZYDIS_MNEMONIC_MOVNTPS: {
        if (is_xmm(o0) && is_xmm(o1)) {
            a.vmov(xr(o0.reg.value), xr(o1.reg.value));
            return Translator::CONTINUE;
        }
        MemRef m;
        if (is_xmm(o0) && o1.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!t.ea(o1, T0, m)) {
                return Translator::FALLBACK;
            }
            t.fmem(4, true, xr(o0.reg.value), m);
            return Translator::CONTINUE;
        }
        if (is_xmm(o1) && o0.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (!t.ea(o0, T0, m)) {
                return Translator::FALLBACK;
            }
            t.fmem(4, false, xr(o1.reg.value), m);
            return Translator::CONTINUE;
        }
        return Translator::FALLBACK;
    }
    case ZYDIS_MNEMONIC_MOVSS: {
        MemRef m;
        if (is_xmm(o0) && is_xmm(o1)) {
            a.ins_elem(2, xr(o0.reg.value), 0, xr(o1.reg.value), 0);
        } else if (is_xmm(o0)) {
            if (!t.ea(o1, T0, m)) {
                return Translator::FALLBACK;
            }
            t.fmem(2, true, xr(o0.reg.value), m);   /* the upper lanes zeroed */
        } else {
            if (!t.ea(o0, T0, m)) {
                return Translator::FALLBACK;
            }
            t.fmem(2, false, xr(o1.reg.value), m);
        }
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_MOVLPS: case ZYDIS_MNEMONIC_MOVHPS: {
        const bool hi = mn == ZYDIS_MNEMONIC_MOVHPS;
        MemRef m;
        if (is_xmm(o0)) {
            if (!t.ea(o1, T0, m)) {
                return Translator::FALLBACK;
            }
            t.fmem(3, true, V0, m);
            a.ins_elem(3, xr(o0.reg.value), hi ? 1 : 0, V0, 0);
        } else {
            if (!t.ea(o0, T0, m)) {
                return Translator::FALLBACK;
            }
            unsigned s = xr(o1.reg.value);
            if (hi) {
                a.ins_elem(3, V0, 0, s, 1);
                s = V0;
            }
            t.fmem(3, false, s, m);
        }
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_MOVHLPS:
        a.ins_elem(3, xr(o0.reg.value), 0, xr(o1.reg.value), 1);
        return Translator::CONTINUE;
    case ZYDIS_MNEMONIC_MOVLHPS:
        a.ins_elem(3, xr(o0.reg.value), 1, xr(o1.reg.value), 0);
        return Translator::CONTINUE;
    case ZYDIS_MNEMONIC_SHUFPS: {
        const int s = xsrc(t, o1, 16);
        if (s < 0 || !is_xmm(o0) || ins.ops[2].type != ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            return Translator::FALLBACK;
        }
        const unsigned d = xr(o0.reg.value);
        const unsigned imm = (unsigned)ins.ops[2].imm.value.u & 0xFF;
        if ((unsigned)s == d && (imm == 0x00 || imm == 0x55 || imm == 0xAA || imm == 0xFF)) {
            a.dup_elem(2, true, d, d, imm & 3);
            return Translator::CONTINUE;
        }
        a.ins_elem(2, V0, 0, d, imm & 3);
        a.ins_elem(2, V0, 1, d, (imm >> 2) & 3);
        a.ins_elem(2, V0, 2, (unsigned)s, (imm >> 4) & 3);
        a.ins_elem(2, V0, 3, (unsigned)s, (imm >> 6) & 3);
        a.vmov(d, V0);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_CMPPS:
    case ZYDIS_MNEMONIC_CMPSS: {
        const bool ss = mn == ZYDIS_MNEMONIC_CMPSS;
        const int s = xsrc(t, o1, ss ? 4 : 16);
        if (s < 0 || !is_xmm(o0) || ins.ops[2].type != ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            return Translator::FALLBACK;
        }
        const unsigned d = xr(o0.reg.value);
        const unsigned pred = (unsigned)ins.ops[2].imm.value.u & 7;
        if (ss) {
            cmp_pred(t, pred, false, V0, d, (unsigned)s);
            a.ins_elem(2, d, 0, V0, 0);
        } else {
            cmp_pred(t, pred, true, d, d, (unsigned)s);
        }
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_COMISS:
    case ZYDIS_MNEMONIC_UCOMISS: {
        const int s = xsrc(t, o1, 4);
        if (s < 0 || !is_xmm(o0)) {
            return Translator::FALLBACK;
        }
        /* COMISS: invalid for a quiet NaN too (UCOMISS: a signalling one) */
        if (mn == ZYDIS_MNEMONIC_COMISS) {
            a.fcmpe(0, xr(o0.reg.value), (unsigned)s);
        } else {
            a.fcmp(0, xr(o0.reg.value), (unsigned)s);
        }
        if (t.live() & (FL_PF | FL_AF)) {
            a.cset(T1, VC);
            t.store_pfaf(T1, T1);
        }
        t.axflag();
        t.inv = true;
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_CVTSI2SS: {
        if (!is_xmm(o0)) {
            return Translator::FALLBACK;
        }
        unsigned r;
        if (o1.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            r = greg(gr(o1.reg.value).idx);
        } else {
            MemRef m;
            if (!t.ea(o1, T0, m)) {
                return Translator::FALLBACK;
            }
            t.mem(2, 1, T1, m);
            r = T1;
        }
        a.scvtf(0, V0, r);
        a.ins_elem(2, xr(o0.reg.value), 0, V0, 0);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_CVTSS2SI:
    case ZYDIS_MNEMONIC_CVTTSS2SI: {
        const GReg g = gr(o0.reg.value);
        if (g.idx < 0 || g.size != 4) {
            return Translator::FALLBACK;
        }
        const int s = xsrc(t, o1, 4);
        if (s < 0) {
            return Translator::FALLBACK;
        }
        t.fcvt_int(0, (unsigned)s, greg(g.idx), false, mn == ZYDIS_MNEMONIC_CVTTSS2SI);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_MOVMSKPS: {
        const GReg g = gr(o0.reg.value);
        if (g.idx < 0 || !is_xmm(o1)) {
            return Translator::FALLBACK;
        }
        const unsigned s = xr(o1.reg.value), d = greg(g.idx);
        a.umov(2, T1, s, 0);
        a.lsr_i(T2, T1, 31);
        for (unsigned i = 1; i < 4; i++) {
            a.umov(2, T1, s, i);
            a.lsr_i(T1, T1, 31);
            a.orr(T2, T2, T1, false, LSL, i);
        }
        a.mov(d, T2);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_STMXCSR: {
        MemRef m;
        if (!t.ea(o0, T0, m)) {
            return Translator::FALLBACK;
        }
        a.ldr(T1, RS, F_MXCSR);
        fpsr_flags(a, T2, T3);
        a.orr(T1, T1, T2);
        t.mem(2, 0, T1, m);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_RCPPS: case ZYDIS_MNEMONIC_RCPSS: case ZYDIS_MNEMONIC_RSQRTPS: case ZYDIS_MNEMONIC_RSQRTSS: {
        const bool ss = mn == ZYDIS_MNEMONIC_RCPSS || mn == ZYDIS_MNEMONIC_RSQRTSS;
        const bool rs = mn == ZYDIS_MNEMONIC_RSQRTPS || mn == ZYDIS_MNEMONIC_RSQRTSS;
        const int s = xsrc(t, o1, ss ? 4 : 16);
        if (s < 0 || !is_xmm(o0)) {
            return Translator::FALLBACK;
        }
        const unsigned d = xr(o0.reg.value);
        /* the lanes through the frame's spill area to C (the guest's XMM
         * and flags kept around the call) */
        const int32_t spill = JS_SPILL;
        uint8_t mm_dirty = 0;
        if (t.x87.mmx) {
            /* the MMX registers are caller-saved: to the frame, the written
             * ones loaded again after (the block's end stores them) */
            mm_dirty = t.x87.dirty;
            for (unsigned i = 0; i < 8; i++) {
                if (mm_dirty & (1u << i)) {
                    a.fldst(3, false, VMM + i, RS, F_ST + 8 * (int32_t)i);
                }
            }
            t.x87.loaded = 0;
        }
        a.fldst(4, false, (unsigned)s, RS, (int32_t)spill);
        a.mrs_nzcv(T6);
        for (unsigned i = 0; i < 8; i += 2) {
            a.fldstp(2, false, VX + i, VX + i + 1, RS, F_XMM + 16 * i);
        }
        a.str(T6, RS, JS_NZCV, true);
        /* the guest's flags kept from C's (RCPPS and RSQRTPS raise none) */
        fpsr_flags(a, 16, 17);
        a.ldr(17, RS, F_MXCSR);
        a.orr(17, 17, 16);
        a.str(17, RS, F_MXCSR);
        a.ldr(16, RS, JS_HOST_FPCR, true);
        a.msr_fpcr(16);
        a.addsub_imm(true, true, false, 0, RS, (uint32_t)-spill);
        a.movz(1, ss ? 1 : 4);
        a.movz(2, rs ? 1 : 0);
        a.addr(16, (const void *)nc_a64_rcp_lanes);
        a.blr(16);
        a.ldr(16, RS, JS_GUEST_FPCR, true);
        a.msr_fpcr(16);
        a.msr_fpsr(ZR);
        for (unsigned i = 0; i < 8; i += 2) {
            a.fldstp(2, true, VX + i, VX + i + 1, RS, F_XMM + 16 * i);
        }
        a.ldr(T6, RS, JS_NZCV, true);
        a.msr_nzcv(T6);
        for (unsigned i = 0; i < 8; i++) {
            if (mm_dirty & (1u << i)) {
                a.fldst(3, true, VMM + i, RS, F_ST + 8 * (int32_t)i);
            }
        }
        t.x87.loaded |= mm_dirty;
        a.fldst(4, true, V0, RS, (int32_t)spill);
        if (ss) {
            a.ins_elem(2, d, 0, V0, 0);
        } else {
            a.vmov(d, V0);
        }
        return Translator::CONTINUE;
    }
    default:
        return Translator::FALLBACK;
    }
}

/* ------------------------------------------------------------- MMX */

static bool is_mm(const ZydisDecodedOperand &o)
{
    return o.type == ZYDIS_OPERAND_TYPE_REGISTER && o.reg.value >= ZYDIS_REGISTER_MM0 && o.reg.value <= ZYDIS_REGISTER_MM7;
}

static unsigned mm_index(const ZydisDecodedOperand &o)
{
    return (unsigned)(o.reg.value - ZYDIS_REGISTER_MM0);
}

/* MMi read: its register, loaded from the frame the first time */
static unsigned mm_r(Translator &t, unsigned i)
{
    t.x87.mmx = true;
    if (!(t.x87.loaded & (1u << i))) {
        t.a.fldst(3, true, VMM + i, RS, F_ST + 8 * (int32_t)i);
        t.x87.loaded |= (uint8_t)(1u << i);
    }
    return VMM + i;
}

/* MMi to be written whole */
static unsigned mm_w(Translator &t, unsigned i)
{
    t.x87.mmx = true;
    t.x87.loaded |= (uint8_t)(1u << i);
    t.x87.dirty |= (uint8_t)(1u << i);
    return VMM + i;
}

/* an MMX source: a register, or 8 (or 4) bytes of memory in V1 */
static int mm_src(Translator &t, const ZydisDecodedOperand &o, unsigned bytes = 8)
{
    if (is_mm(o)) {
        return (int)mm_r(t, mm_index(o));
    }
    if (o.type != ZYDIS_OPERAND_TYPE_MEMORY) {
        return -1;
    }
    MemRef m;
    if (!t.ea(o, T0, m)) {
        return -1;
    }
    t.fmem(bytes == 8 ? 3 : bytes == 4 ? 2 : 1, true, V1, m);
    return V1;
}

/* a shift by a register or memory count (64 bits): x86 shifts every bit
 * out for a count past the element; USHL/SSHL take the count's low byte as
 * signed, so a count of 64 or more is made 64 */
static void mm_shift_count(Translator &t, int src, bool right)
{
    Asm &a = t.a;
    a.fmov_to_gp(1, 16, (unsigned)src);
    a.lsr_i(17, 16, 6, true);
    uint32_t *small = a.p;
    a.cbz(17, a.p, true);
    a.movz(16, 64);
    Asm::patch(small, a.p);
    if (right) {
        a.sub(16, ZR, 16);
    }
    a.dup_gp(0, true, V2, 16);
}

static Translator::Result mmx_insn(Translator &t)
{
    const Insn &ins = t.I();
    const ZydisMnemonic mn = ins.in.mnemonic;
    const ZydisDecodedOperand &o0 = ins.ops[0], &o1 = ins.ops[1];
    Asm &a = t.a;
    t.x87.mmx = true;
    /* the three-operand integer forms: dst = op(dst, src) */
    uint32_t v3op = 0;
    unsigned size = 0;
    bool swap = false;
    switch (mn) {
    case ZYDIS_MNEMONIC_PADDB: v3op = V_ADD; size = 0; break;
    case ZYDIS_MNEMONIC_PADDW: v3op = V_ADD; size = 1; break;
    case ZYDIS_MNEMONIC_PADDD: v3op = V_ADD; size = 2; break;
    case ZYDIS_MNEMONIC_PADDSB: v3op = V_SQADD; size = 0; break;
    case ZYDIS_MNEMONIC_PADDSW: v3op = V_SQADD; size = 1; break;
    case ZYDIS_MNEMONIC_PADDUSB: v3op = V_UQADD; size = 0; break;
    case ZYDIS_MNEMONIC_PADDUSW: v3op = V_UQADD; size = 1; break;
    case ZYDIS_MNEMONIC_PSUBB: v3op = V_SUB; size = 0; break;
    case ZYDIS_MNEMONIC_PSUBW: v3op = V_SUB; size = 1; break;
    case ZYDIS_MNEMONIC_PSUBD: v3op = V_SUB; size = 2; break;
    case ZYDIS_MNEMONIC_PSUBSB: v3op = V_SQSUB; size = 0; break;
    case ZYDIS_MNEMONIC_PSUBSW: v3op = V_SQSUB; size = 1; break;
    case ZYDIS_MNEMONIC_PSUBUSB: v3op = V_UQSUB; size = 0; break;
    case ZYDIS_MNEMONIC_PSUBUSW: v3op = V_UQSUB; size = 1; break;
    case ZYDIS_MNEMONIC_PMULLW: v3op = V_MUL; size = 1; break;
    case ZYDIS_MNEMONIC_PAND: v3op = V_AND; break;
    case ZYDIS_MNEMONIC_POR: v3op = V_ORR; break;
    case ZYDIS_MNEMONIC_PXOR: v3op = V_EOR; break;
    case ZYDIS_MNEMONIC_PANDN: v3op = V_BIC; swap = true; break;
    case ZYDIS_MNEMONIC_PCMPEQB: v3op = V_CMEQ; size = 0; break;
    case ZYDIS_MNEMONIC_PCMPEQW: v3op = V_CMEQ; size = 1; break;
    case ZYDIS_MNEMONIC_PCMPEQD: v3op = V_CMEQ; size = 2; break;
    case ZYDIS_MNEMONIC_PCMPGTB: v3op = V_CMGT; size = 0; break;
    case ZYDIS_MNEMONIC_PCMPGTW: v3op = V_CMGT; size = 1; break;
    case ZYDIS_MNEMONIC_PCMPGTD: v3op = V_CMGT; size = 2; break;
    case ZYDIS_MNEMONIC_PUNPCKLBW: v3op = V_ZIP1; size = 0; break;
    case ZYDIS_MNEMONIC_PUNPCKLWD: v3op = V_ZIP1; size = 1; break;
    case ZYDIS_MNEMONIC_PUNPCKLDQ: v3op = V_ZIP1; size = 2; break;
    case ZYDIS_MNEMONIC_PUNPCKHBW: v3op = V_ZIP2; size = 0; break;
    case ZYDIS_MNEMONIC_PUNPCKHWD: v3op = V_ZIP2; size = 1; break;
    case ZYDIS_MNEMONIC_PUNPCKHDQ: v3op = V_ZIP2; size = 2; break;
    case ZYDIS_MNEMONIC_PAVGB: v3op = V_URHADD; size = 0; break;
    case ZYDIS_MNEMONIC_PAVGW: v3op = V_URHADD; size = 1; break;
    case ZYDIS_MNEMONIC_PMINUB: v3op = V_UMIN; size = 0; break;
    case ZYDIS_MNEMONIC_PMAXUB: v3op = V_UMAX; size = 0; break;
    case ZYDIS_MNEMONIC_PMINSW: v3op = V_SMIN; size = 1; break;
    case ZYDIS_MNEMONIC_PMAXSW: v3op = V_SMAX; size = 1; break;
    default: break;
    }
    if (v3op) {
        if (!is_mm(o0)) {
            return Translator::FALLBACK;
        }
        const int s = mm_src(t, o1);
        if (s < 0) {
            return Translator::FALLBACK;
        }
        const unsigned dv = mm_r(t, mm_index(o0));
        const unsigned d = mm_w(t, mm_index(o0));
        (void)dv;
        if (swap) {
            a.v3(v3op, false, 0, d, (unsigned)s, d);
        } else {
            a.v3(v3op, false, size, d, d, (unsigned)s);
        }
        return Translator::CONTINUE;
    }
    switch (mn) {
    case ZYDIS_MNEMONIC_EMMS:
        t.x87.emms = true;
        return Translator::CONTINUE;
    case ZYDIS_MNEMONIC_MOVD: {
        if (is_mm(o0)) {
            const unsigned d = mm_w(t, mm_index(o0));
            if (o1.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                a.fmov_from_gp(0, d, greg(gr(o1.reg.value).idx));   /* the upper half zeroed */
            } else {
                MemRef m;
                if (!t.ea(o1, T0, m)) {
                    return Translator::FALLBACK;
                }
                t.fmem(2, true, d, m);
            }
            return Translator::CONTINUE;
        }
        if (!is_mm(o1)) {
            return Translator::FALLBACK;
        }
        const unsigned s = mm_r(t, mm_index(o1));
        if (o0.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            a.fmov_to_gp(0, greg(gr(o0.reg.value).idx), s);
        } else {
            MemRef m;
            if (!t.ea(o0, T0, m)) {
                return Translator::FALLBACK;
            }
            t.fmem(2, false, s, m);
        }
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_MOVQ:
    case ZYDIS_MNEMONIC_MOVNTQ: {
        if (is_mm(o0)) {
            if (is_mm(o1)) {
                const unsigned s = mm_r(t, mm_index(o1));
                a.fmov(1, mm_w(t, mm_index(o0)), s);
            } else {
                MemRef m;
                if (o1.type != ZYDIS_OPERAND_TYPE_MEMORY || !t.ea(o1, T0, m)) {
                    return Translator::FALLBACK;
                }
                t.fmem(3, true, mm_w(t, mm_index(o0)), m);
            }
            return Translator::CONTINUE;
        }
        MemRef m;
        if (!is_mm(o1) || o0.type != ZYDIS_OPERAND_TYPE_MEMORY || !t.ea(o0, T0, m)) {
            return Translator::FALLBACK;
        }
        t.fmem(3, false, mm_r(t, mm_index(o1)), m);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_PMULHW:
    case ZYDIS_MNEMONIC_PMULHUW:
    case ZYDIS_MNEMONIC_PMADDWD: {
        const int s = mm_src(t, o1);
        if (s < 0 || !is_mm(o0)) {
            return Translator::FALLBACK;
        }
        const unsigned dv = mm_r(t, mm_index(o0));
        a.v3(mn == ZYDIS_MNEMONIC_PMULHUW ? V_UMULL : V_SMULL, false, 1, V0, dv, (unsigned)s);
        const unsigned d = mm_w(t, mm_index(o0));
        if (mn == ZYDIS_MNEMONIC_PMADDWD) {
            a.v3(V_ADDP, true, 2, V0, V0, V0);
            a.fmov(1, d, V0);
        } else {
            a.vshift_r(V_SHRN, false, 16, d, V0, 16);
        }
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_PACKSSWB:
    case ZYDIS_MNEMONIC_PACKSSDW:
    case ZYDIS_MNEMONIC_PACKUSWB: {
        const int s = mm_src(t, o1);
        if (s < 0 || !is_mm(o0)) {
            return Translator::FALLBACK;
        }
        const unsigned dv = mm_r(t, mm_index(o0));
        a.fmov(1, V0, dv);
        a.ins_elem(3, V0, 1, (unsigned)s, 0);
        const unsigned d = mm_w(t, mm_index(o0));
        if (mn == ZYDIS_MNEMONIC_PACKSSDW) {
            a.v2(V_SQXTN, false, 1, d, V0);
        } else {
            a.v2(mn == ZYDIS_MNEMONIC_PACKSSWB ? V_SQXTN : V_SQXTUN, false, 0, d, V0);
        }
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_PSLLW: case ZYDIS_MNEMONIC_PSLLD: case ZYDIS_MNEMONIC_PSLLQ:
    case ZYDIS_MNEMONIC_PSRLW: case ZYDIS_MNEMONIC_PSRLD: case ZYDIS_MNEMONIC_PSRLQ:
    case ZYDIS_MNEMONIC_PSRAW: case ZYDIS_MNEMONIC_PSRAD: {
        if (!is_mm(o0)) {
            return Translator::FALLBACK;
        }
        const bool left = mn == ZYDIS_MNEMONIC_PSLLW || mn == ZYDIS_MNEMONIC_PSLLD || mn == ZYDIS_MNEMONIC_PSLLQ;
        const bool arith = mn == ZYDIS_MNEMONIC_PSRAW || mn == ZYDIS_MNEMONIC_PSRAD;
        const unsigned esize = (mn == ZYDIS_MNEMONIC_PSLLW || mn == ZYDIS_MNEMONIC_PSRLW || mn == ZYDIS_MNEMONIC_PSRAW) ? 16
                               : (mn == ZYDIS_MNEMONIC_PSLLQ || mn == ZYDIS_MNEMONIC_PSRLQ)                            ? 64
                                                                                                                       : 32;
        const unsigned sz = esize == 16 ? 1 : esize == 32 ? 2 : 3;
        const unsigned dv = mm_r(t, mm_index(o0));
        if (o1.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            unsigned n = (unsigned)(o1.imm.value.u & 0xFF);
            const unsigned d = mm_w(t, mm_index(o0));
            if (n == 0) {
                return Translator::CONTINUE;
            }
            if (n >= esize) {
                if (!arith) {
                    a.vzero(d);
                    return Translator::CONTINUE;
                }
                n = esize;
            }
            /* (.1D has no vector form: .2D, the upper lane unused) */
            if (left) {
                a.vshift_l(V_SHL, esize == 64, esize, d, dv, n);
            } else {
                a.vshift_r(arith ? V_SSHR : V_USHR, esize == 64, esize, d, dv, n);
            }
            return Translator::CONTINUE;
        }
        const int s = mm_src(t, o1);
        if (s < 0) {
            return Translator::FALLBACK;
        }
        mm_shift_count(t, s, !left);
        const unsigned d = mm_w(t, mm_index(o0));
        /* a register count: the count's low byte in every lane (D: the low lane) */
        a.v3(arith ? V_SSHL : V_USHL, esize == 64, sz, d, dv, V2);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_PSADBW: {
        const int s = mm_src(t, o1);
        if (s < 0 || !is_mm(o0)) {
            return Translator::FALLBACK;
        }
        const unsigned dv = mm_r(t, mm_index(o0));
        a.v3(V_UABD, false, 0, V0, dv, (unsigned)s);
        a.v2(V_UADDLV, false, 0, V0, V0);
        a.fmov(1, mm_w(t, mm_index(o0)), V0);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_PSHUFW: {
        const int s = mm_src(t, o1);
        if (s < 0 || !is_mm(o0) || ins.ops[2].type != ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            return Translator::FALLBACK;
        }
        const unsigned imm = (unsigned)ins.ops[2].imm.value.u & 0xFF;
        uint64_t idx = 0;
        for (unsigned k = 0; k < 4; k++) {
            const unsigned w = (imm >> (2 * k)) & 3;
            idx |= (uint64_t)(2 * w) << (16 * k) | (uint64_t)(2 * w + 1) << (16 * k + 8);
        }
        a.movi(16, idx, true);
        a.fmov_from_gp(1, V2, 16);
        a.v3(V_TBL1, false, 0, mm_w(t, mm_index(o0)), (unsigned)s, V2);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_PEXTRW: {
        const GReg g = gr(o0.reg.value);
        if (g.idx < 0 || !is_mm(o1)) {
            return Translator::FALLBACK;
        }
        a.umov(1, greg(g.idx), mm_r(t, mm_index(o1)), (unsigned)ins.ops[2].imm.value.u & 3);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_PINSRW: {
        if (!is_mm(o0)) {
            return Translator::FALLBACK;
        }
        unsigned r;
        if (o1.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            r = greg(gr(o1.reg.value).idx);
        } else {
            MemRef m;
            if (!t.ea(o1, T0, m)) {
                return Translator::FALLBACK;
            }
            t.mem(1, 1, T1, m);
            r = T1;
        }
        const unsigned dv = mm_r(t, mm_index(o0));
        (void)dv;
        a.ins_gp(1, mm_w(t, mm_index(o0)), (unsigned)ins.ops[2].imm.value.u & 3, r);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_PMOVMSKB: {
        const GReg g = gr(o0.reg.value);
        if (g.idx < 0 || !is_mm(o1)) {
            return Translator::FALLBACK;
        }
        /* each byte's top bit to bit 0 of its byte, gathered by a multiply */
        a.vshift_r(V_USHR, false, 8, V0, mm_r(t, mm_index(o1)), 7);
        a.fmov_to_gp(1, 16, V0);
        a.movi(17, 0x0102040810204080ull, true);
        a.mul(16, 16, 17, true);
        a.lsr_i(greg(g.idx), 16, 56, true);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_CVTPI2PS: {
        if (!is_xmm(o0)) {
            return Translator::FALLBACK;
        }
        const int s = mm_src(t, o1);
        if (s < 0) {
            return Translator::FALLBACK;
        }
        a.v2(V_SCVTF, false, 0, V0, (unsigned)s);
        a.ins_elem(3, xr(o0.reg.value), 0, V0, 0);
        return Translator::CONTINUE;
    }
    case ZYDIS_MNEMONIC_CVTPS2PI:
    case ZYDIS_MNEMONIC_CVTTPS2PI: {
        if (!is_mm(o0)) {
            return Translator::FALLBACK;
        }
        const int s = xsrc(t, o1, 8);
        if (s < 0) {
            return Translator::FALLBACK;
        }
        const bool trunc = mn == ZYDIS_MNEMONIC_CVTTPS2PI;
        if (t.rt.frint) {
            /* FRINT32: out of range or a NaN gives -2^31, the integer indefinite */
            a.v2(trunc ? V_FRINT32Z : V_FRINT32X, false, 0, V0, (unsigned)s);
            a.v2(V_FCVTZS, false, 0, mm_w(t, mm_index(o0)), V0);
            return Translator::CONTINUE;
        }
        /* the lanes in [-2^31, 2^31) converted, the others (NaNs too) the indefinite */
        unsigned x = (unsigned)s;
        if (!trunc) {
            a.v2(V_FRINTX, false, 0, V0, x);
            x = V0;
        }
        a.v2(V_FCVTZS, false, 0, V2, x);
        a.movi_s24(false, V3, 0x4F);
        a.movi_s24(false, V4, 0xCF);
        a.v3(V_FCMGT, false, 0, V3, V3, x);
        a.v3(V_FCMGE, false, 0, V4, x, V4);
        a.v3(V_AND, false, 0, V3, V3, V4);
        a.movi_s24(false, V4, 0x80);
        a.v3(V_BSL, false, 0, V3, V2, V4);
        a.fmov(1, mm_w(t, mm_index(o0)), V3);
        return Translator::CONTINUE;
    }
    default:
        return Translator::FALLBACK;
    }
}

void Translator::fcvt_int(unsigned type, unsigned src, unsigned rd, bool x64, bool trunc)
{
    if (rt.frint) {
        /* FRINT32/64: out of range or a NaN gives the indefinite already */
        a.frintts(type, (x64 ? 2 : 0) | (trunc ? 0 : 1), V0, src);
        a.fcvtzs(type, rd, V0, x64);
        return;
    }
    if (!trunc) {
        a.frint(type, 6, V0, src);
        src = V0;
    }
    /* to 64 bits (saturated): the 32-bit result must fit, a 64-bit one not
     * be INT64_MAX (no double is); a NaN (0 then) caught by its compare */
    a.fcvtzs(type, 16, src, true);
    uint32_t *bad, *nan;
    if (x64) {
        a.logici(true, 2, 17, 16, 0x7FFFFFFFFFFFFFFFull);
        bad = a.p;
        a.cbz(17, a.p, true);
    } else {
        a.sxtw(17, 16);
        a.sub(17, 17, 16, true);
        bad = a.p;
        a.cbnz(17, a.p, true);
    }
    a.v3(V_FCMEQ | V_SCALAR, false, type, V6, src, src);   /* (the other lanes: no flags from them) */
    a.umov(type == 1 ? 3 : 2, 17, V6, 0);
    nan = a.p;
    a.cbz(17, a.p, type == 1);
    a.mov(rd, 16, x64);
    uint32_t *done = a.p;
    a.b(a.p);
    Asm::patch(bad, a.p);
    Asm::patch(nan, a.p);
    a.movi(rd, x64 ? 0x8000000000000000ull : 0x80000000u, x64);
    /* invalid (past 32 bits the 64-bit conversion didn't say) */
    a.mrs_fpsr(16);
    a.logici(true, 1, 16, 16, 0x1);
    a.msr_fpsr(16);
    Asm::patch(done, a.p);
}

/* FPCR with the x87 control word's rounding (on) or MXCSR's, the guest's
 * (off). On from an x87 operation that rounds in a block made for another
 * rounding than nearest, through the x87 instructions after it, off before
 * any other instruction and the block's end (translate.cpp): SSE code, C
 * and the blocks it goes to have MXCSR's. A call to C (interp_here) leaves
 * the guest's; a guest fault resumes with it (jit.cpp's resume stub). */
void Translator::rc_mode(bool on)
{
    if (on == rc_on) {
        return;
    }
    a.ldr(16, RS, JS_GUEST_FPCR, true);
    if (on) {
        static const uint64_t rmode[4] = {0, 2, 1, 3};
        a.logici(true, 0, 16, 16, ~(3ull << 22));
        a.logici(true, 1, 16, 16, rmode[fcw_rc & 3] << 22);
    }
    a.msr_fpcr(16);
    rc_on = on;
}

/* x87 operations whose result the control word's rounding decides (loads
 * and stores: those that narrow, a double to a float, 64-bit integers to a
 * double; FIST and FRNDINT round by the block's mode themselves) */
static bool x87_rounds(const Insn &ins)
{
    const XOps x = x87_operands(ins);
    switch (ins.in.mnemonic) {
    case ZYDIS_MNEMONIC_FST: case ZYDIS_MNEMONIC_FSTP: return x.m && x.msize == 4;
    case ZYDIS_MNEMONIC_FILD: return x.m && x.msize == 8;
    case ZYDIS_MNEMONIC_FADD: case ZYDIS_MNEMONIC_FADDP: case ZYDIS_MNEMONIC_FIADD:
    case ZYDIS_MNEMONIC_FSUB: case ZYDIS_MNEMONIC_FSUBP: case ZYDIS_MNEMONIC_FISUB:
    case ZYDIS_MNEMONIC_FSUBR: case ZYDIS_MNEMONIC_FSUBRP: case ZYDIS_MNEMONIC_FISUBR:
    case ZYDIS_MNEMONIC_FMUL: case ZYDIS_MNEMONIC_FMULP: case ZYDIS_MNEMONIC_FIMUL:
    case ZYDIS_MNEMONIC_FDIV: case ZYDIS_MNEMONIC_FDIVP: case ZYDIS_MNEMONIC_FIDIV:
    case ZYDIS_MNEMONIC_FDIVR: case ZYDIS_MNEMONIC_FDIVRP: case ZYDIS_MNEMONIC_FIDIVR:
    case ZYDIS_MNEMONIC_FSQRT: case ZYDIS_MNEMONIC_FSCALE:
        return true;
    default:
        return false;
    }
}

Translator::Result Translator::insn_fp()
{
    const ZydisISAExt ext = I().in.meta.isa_ext;
    if (rt.diag & DIAG_NO_FP) {
        return FALLBACK;
    }
    if (ext == ZYDIS_ISA_EXT_X87) {
        if (rt.diag & DIAG_NO_X87) {
            return FALLBACK;
        }
        if (fcw_rc && x87_rounds(I())) {
            rc_mode(true);
        }
        return x87_insn(*this);
    }
    if (mmx_class(I())) {
        return mmx_insn(*this);
    }
    switch (I().in.mnemonic) {
    case ZYDIS_MNEMONIC_SFENCE:
        a.dmb_ish();
        return CONTINUE;
    case ZYDIS_MNEMONIC_PREFETCHNTA: case ZYDIS_MNEMONIC_PREFETCHT0:
    case ZYDIS_MNEMONIC_PREFETCHT1: case ZYDIS_MNEMONIC_PREFETCHT2:
        return CONTINUE;
    default:
        break;
    }
    if (ext == ZYDIS_ISA_EXT_SSE) {
        if (rt.diag & DIAG_NO_SSE) {
            return FALLBACK;
        }
        return sse_insn(*this);
    }
    return FALLBACK;
}

} // namespace a64jit
