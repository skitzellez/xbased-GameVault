/*
 * xbased native core — an AArch64 instruction encoder for the translator
 * (cpu/a64): the integer, load/store, branch, FP and Advanced SIMD forms it
 * emits, with branch patching and immediate materialisation.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Registers are numbers 0-31; 31 is the zero register or SP by the form,
 * as in the architecture. A W/X choice is the `x` argument (false: 32-bit).
 * Vector arrangements are given by Q (64/128 bits) and size (0 B, 1 H, 2 S,
 * 3 D) the way the encodings take them.
 */
#ifndef NATIVE_CPU_A64_EMIT_H
#define NATIVE_CPU_A64_EMIT_H

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace a64 {

enum : unsigned { ZR = 31, SP = 31, LR = 30 };

enum Cond : unsigned { EQ, NE, CS, CC, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE, AL };
static inline Cond invert(Cond c) { return (Cond)(c ^ 1); }

/* shift types of the shifted-register forms */
enum Shift : unsigned { LSL, LSR, ASR, ROR };
/* extend types of the extended-register and register-offset forms */
enum Extend : unsigned { UXTB, UXTH, UXTW, UXTX, SXTB, SXTH, SXTW, SXTX };

/* A logical immediate's N:immr:imms for a value, or -1 (no encoding). */
static inline int logical_imm(uint64_t v, bool x)
{
    if (!x) {
        v = (v & 0xFFFFFFFFu) | (v << 32);
    }
    if (v == 0 || v == ~0ull) {
        return -1;
    }
    unsigned size = 64;
    while (size > 2) {
        const unsigned h = size / 2;
        const uint64_t mask = (1ull << h) - 1;
        if ((v & mask) != ((v >> h) & mask)) {
            break;
        }
        size = h;
    }
    const uint64_t emask = size == 64 ? ~0ull : (1ull << size) - 1;
    const uint64_t e = v & emask;
    /* the element is a rotated run of ones */
    unsigned rot = 0;
    uint64_t r = e;
    /* rotate right until the run starts at bit 0 and there is a 0 at the top */
    for (; rot < size; rot++) {
        if ((r & 1) && !(r >> (size - 1) & 1)) {
            break;
        }
        r = ((r >> 1) | (r << (size - 1))) & emask;
    }
    if (rot == size) {
        return -1;
    }
    unsigned ones = 0;
    while (r & 1) {
        ones++;
        r >>= 1;
    }
    if (r) {
        return -1;
    }
    const unsigned immr = (size - rot) % size;
    const unsigned n = size == 64;
    const unsigned imms = ((~(size - 1) << 1) & 0x3F) | (ones - 1);
    return (int)(n << 12 | immr << 6 | (imms & 0x3F));
}

class Asm {
public:
    uint32_t *p = nullptr, *end = nullptr;
    bool failed = false;

    Asm() = default;
    Asm(void *begin, void *limit) : p((uint32_t *)begin), end((uint32_t *)limit) {}

    void w(uint32_t insn)
    {
        if (p >= end) {
            failed = true;
            return;
        }
        *p++ = insn;
    }
    uint32_t *here() const { return p; }

    /* ------------------------------------------------------- arithmetic */

    /* ADD/SUB (immediate, 0-4095 or that << 12); s sets flags; Rd/Rn may be SP */
    bool addsub_imm(bool x, bool sub, bool s, unsigned rd, unsigned rn, uint32_t imm)
    {
        unsigned sh = 0;
        if (imm > 0xFFF) {
            if (imm & 0xFFF || imm > 0xFFF000) {
                return false;
            }
            imm >>= 12;
            sh = 1;
        }
        w((uint32_t)x << 31 | (uint32_t)sub << 30 | (uint32_t)s << 29 | 0x11000000u | sh << 22 | imm << 10 | rn << 5 | rd);
        return true;
    }
    static bool addsub_imm_ok(uint32_t imm) { return imm <= 0xFFF || (!(imm & 0xFFF) && imm <= 0xFFF000); }

    /* ADD/SUB (shifted register) */
    void addsub_r(bool x, bool sub, bool s, unsigned rd, unsigned rn, unsigned rm, Shift sh = LSL, unsigned amt = 0)
    {
        w((uint32_t)x << 31 | (uint32_t)sub << 30 | (uint32_t)s << 29 | 0x0B000000u | sh << 22 | rm << 16 | amt << 10 |
          rn << 5 | rd);
    }
    /* ADD/SUB (extended register): Rn may be SP */
    void addsub_x(bool x, bool sub, bool s, unsigned rd, unsigned rn, unsigned rm, Extend e, unsigned amt = 0)
    {
        w((uint32_t)x << 31 | (uint32_t)sub << 30 | (uint32_t)s << 29 | 0x0B200000u | rm << 16 | e << 13 | amt << 10 |
          rn << 5 | rd);
    }
    void add(unsigned rd, unsigned rn, unsigned rm, bool x = false, Shift sh = LSL, unsigned amt = 0) { addsub_r(x, false, false, rd, rn, rm, sh, amt); }
    void adds(unsigned rd, unsigned rn, unsigned rm, bool x = false, Shift sh = LSL, unsigned amt = 0) { addsub_r(x, false, true, rd, rn, rm, sh, amt); }
    void sub(unsigned rd, unsigned rn, unsigned rm, bool x = false, Shift sh = LSL, unsigned amt = 0) { addsub_r(x, true, false, rd, rn, rm, sh, amt); }
    void subs(unsigned rd, unsigned rn, unsigned rm, bool x = false, Shift sh = LSL, unsigned amt = 0) { addsub_r(x, true, true, rd, rn, rm, sh, amt); }
    void cmp(unsigned rn, unsigned rm, bool x = false, Shift sh = LSL, unsigned amt = 0) { subs(ZR, rn, rm, x, sh, amt); }
    void cmn(unsigned rn, unsigned rm, bool x = false, Shift sh = LSL, unsigned amt = 0) { adds(ZR, rn, rm, x, sh, amt); }

    /* ADC/SBC (with flags: s) */
    void adc(bool x, bool sub, bool s, unsigned rd, unsigned rn, unsigned rm)
    {
        w((uint32_t)x << 31 | (uint32_t)sub << 30 | (uint32_t)s << 29 | 0x1A000000u | rm << 16 | rn << 5 | rd);
    }

    /* logical (shifted register): opc 0 AND, 1 ORR, 2 EOR, 3 ANDS; n inverts Rm */
    void logic_r(bool x, unsigned opc, bool n, unsigned rd, unsigned rn, unsigned rm, Shift sh = LSL, unsigned amt = 0)
    {
        w((uint32_t)x << 31 | opc << 29 | 0x0A000000u | sh << 22 | (uint32_t)n << 21 | rm << 16 | amt << 10 | rn << 5 | rd);
    }
    void and_(unsigned rd, unsigned rn, unsigned rm, bool x = false, Shift sh = LSL, unsigned amt = 0) { logic_r(x, 0, false, rd, rn, rm, sh, amt); }
    void orr(unsigned rd, unsigned rn, unsigned rm, bool x = false, Shift sh = LSL, unsigned amt = 0) { logic_r(x, 1, false, rd, rn, rm, sh, amt); }
    void eor(unsigned rd, unsigned rn, unsigned rm, bool x = false, Shift sh = LSL, unsigned amt = 0) { logic_r(x, 2, false, rd, rn, rm, sh, amt); }
    void ands(unsigned rd, unsigned rn, unsigned rm, bool x = false, Shift sh = LSL, unsigned amt = 0) { logic_r(x, 3, false, rd, rn, rm, sh, amt); }
    void bic(unsigned rd, unsigned rn, unsigned rm, bool x = false, Shift sh = LSL, unsigned amt = 0) { logic_r(x, 0, true, rd, rn, rm, sh, amt); }
    void orn(unsigned rd, unsigned rn, unsigned rm, bool x = false, Shift sh = LSL, unsigned amt = 0) { logic_r(x, 1, true, rd, rn, rm, sh, amt); }
    void eon(unsigned rd, unsigned rn, unsigned rm, bool x = false, Shift sh = LSL, unsigned amt = 0) { logic_r(x, 2, true, rd, rn, rm, sh, amt); }
    void tst(unsigned rn, unsigned rm, bool x = false) { ands(ZR, rn, rm, x); }
    void mov(unsigned rd, unsigned rm, bool x = false) { orr(rd, ZR, rm, x); }
    void mvn(unsigned rd, unsigned rm, bool x = false) { orn(rd, ZR, rm, x); }
    /* MOV to or from SP */
    void mov_sp(unsigned rd, unsigned rn) { addsub_imm(true, false, false, rd, rn, 0); }

    /* logical (immediate) of any value: through tmp when it has no encoding */
    void logici(bool x, unsigned opc, unsigned rd, unsigned rn, uint64_t v, unsigned tmp = 17)
    {
        if (!logic_imm(x, opc, rd, rn, v)) {
            movi(tmp, v, x);
            logic_r(x, opc, false, rd, rn, tmp);
        }
    }

    /* logical (immediate); false when the value has no encoding */
    [[nodiscard]] bool logic_imm(bool x, unsigned opc, unsigned rd, unsigned rn, uint64_t v)
    {
        const int e = logical_imm(v, x);
        if (e < 0) {
            return false;
        }
        w((uint32_t)x << 31 | opc << 29 | 0x12000000u | (uint32_t)e << 10 | rn << 5 | rd);
        return true;
    }

    /* MOVZ/MOVN/MOVK */
    void movw(bool x, unsigned opc, unsigned rd, uint32_t imm16, unsigned hw)
    {
        w((uint32_t)x << 31 | opc << 29 | 0x12800000u | hw << 21 | (imm16 & 0xFFFF) << 5 | rd);
    }
    void movz(unsigned rd, uint32_t imm16, unsigned hw = 0, bool x = false) { movw(x, 2, rd, imm16, hw); }
    void movn(unsigned rd, uint32_t imm16, unsigned hw = 0, bool x = false) { movw(x, 0, rd, imm16, hw); }
    void movk(unsigned rd, uint32_t imm16, unsigned hw = 0, bool x = false) { movw(x, 3, rd, imm16, hw); }

    /* any constant into a register */
    void movi(unsigned rd, uint64_t v, bool x = false)
    {
        if (!x) {
            v &= 0xFFFFFFFFu;
        }
        const unsigned parts = x ? 4 : 2;
        unsigned zero = 0, ones = 0;
        for (unsigned i = 0; i < parts; i++) {
            const uint32_t h = (uint32_t)(v >> (16 * i)) & 0xFFFF;
            zero += h == 0;
            ones += h == 0xFFFF;
        }
        if (zero < parts - 1 && ones < parts - 1 && logic_imm(x, 1, rd, ZR, v)) {
            return; /* ORR rd, zr, #imm */
        }
        const bool inv = ones > zero;
        bool first = true;
        for (unsigned i = 0; i < parts; i++) {
            const uint32_t h = (uint32_t)(v >> (16 * i)) & 0xFFFF;
            if (h == (inv ? 0xFFFFu : 0u)) {
                continue;
            }
            if (first) {
                if (inv) {
                    movn(rd, ~h & 0xFFFF, i, x);
                } else {
                    movz(rd, h, i, x);
                }
                first = false;
            } else {
                movk(rd, h, i, x);
            }
        }
        if (first) {
            if (inv) {
                movn(rd, 0, 0, x);
            } else {
                movz(rd, 0, 0, x);
            }
        }
    }

    /* bitfield: opc 0 SBFM, 1 BFM, 2 UBFM */
    void bfm(bool x, unsigned opc, unsigned rd, unsigned rn, unsigned immr, unsigned imms)
    {
        w((uint32_t)x << 31 | opc << 29 | 0x13000000u | (uint32_t)x << 22 | immr << 16 | imms << 10 | rn << 5 | rd);
    }
    void lsl_i(unsigned rd, unsigned rn, unsigned sh, bool x = false)
    {
        const unsigned bits = x ? 64 : 32;
        bfm(x, 2, rd, rn, (bits - sh) % bits, bits - 1 - sh);
    }
    void lsr_i(unsigned rd, unsigned rn, unsigned sh, bool x = false) { bfm(x, 2, rd, rn, sh, x ? 63 : 31); }
    void asr_i(unsigned rd, unsigned rn, unsigned sh, bool x = false) { bfm(x, 0, rd, rn, sh, x ? 63 : 31); }
    void ubfx(unsigned rd, unsigned rn, unsigned lsb, unsigned width, bool x = false) { bfm(x, 2, rd, rn, lsb, lsb + width - 1); }
    void sbfx(unsigned rd, unsigned rn, unsigned lsb, unsigned width, bool x = false) { bfm(x, 0, rd, rn, lsb, lsb + width - 1); }
    void ubfiz(unsigned rd, unsigned rn, unsigned lsb, unsigned width, bool x = false)
    {
        const unsigned bits = x ? 64 : 32;
        bfm(x, 2, rd, rn, (bits - lsb) % bits, width - 1);
    }
    void bfi(unsigned rd, unsigned rn, unsigned lsb, unsigned width, bool x = false)
    {
        const unsigned bits = x ? 64 : 32;
        bfm(x, 1, rd, rn, (bits - lsb) % bits, width - 1);
    }
    void bfxil(unsigned rd, unsigned rn, unsigned lsb, unsigned width, bool x = false) { bfm(x, 1, rd, rn, lsb, lsb + width - 1); }
    void uxtb(unsigned rd, unsigned rn) { bfm(false, 2, rd, rn, 0, 7); }
    void uxth(unsigned rd, unsigned rn) { bfm(false, 2, rd, rn, 0, 15); }
    void sxtb(unsigned rd, unsigned rn, bool x = false) { bfm(x, 0, rd, rn, 0, 7); }
    void sxth(unsigned rd, unsigned rn, bool x = false) { bfm(x, 0, rd, rn, 0, 15); }
    void sxtw(unsigned rd, unsigned rn) { bfm(true, 0, rd, rn, 0, 31); }
    /* EXTR (ROR immediate with rn == rm) */
    void extr(unsigned rd, unsigned rn, unsigned rm, unsigned lsb, bool x = false)
    {
        w((uint32_t)x << 31 | 0x13800000u | (uint32_t)x << 22 | rm << 16 | lsb << 10 | rn << 5 | rd);
    }
    void ror_i(unsigned rd, unsigned rn, unsigned sh, bool x = false) { extr(rd, rn, rn, sh, x); }

    /* data processing (2 source): op 2 UDIV, 3 SDIV, 8 LSLV, 9 LSRV, 10 ASRV, 11 RORV */
    void dp2(bool x, unsigned op, unsigned rd, unsigned rn, unsigned rm)
    {
        w((uint32_t)x << 31 | 0x1AC00000u | rm << 16 | op << 10 | rn << 5 | rd);
    }
    void udiv(unsigned rd, unsigned rn, unsigned rm, bool x = false) { dp2(x, 2, rd, rn, rm); }
    void sdiv(unsigned rd, unsigned rn, unsigned rm, bool x = false) { dp2(x, 3, rd, rn, rm); }
    void lslv(unsigned rd, unsigned rn, unsigned rm, bool x = false) { dp2(x, 8, rd, rn, rm); }
    void lsrv(unsigned rd, unsigned rn, unsigned rm, bool x = false) { dp2(x, 9, rd, rn, rm); }
    void asrv(unsigned rd, unsigned rn, unsigned rm, bool x = false) { dp2(x, 10, rd, rn, rm); }
    void rorv(unsigned rd, unsigned rn, unsigned rm, bool x = false) { dp2(x, 11, rd, rn, rm); }

    /* data processing (1 source): op 0 RBIT, 1 REV16, 2 REV (32) / REV32 (64), 3 REV (64), 4 CLZ */
    void dp1(bool x, unsigned op, unsigned rd, unsigned rn) { w((uint32_t)x << 31 | 0x5AC00000u | op << 10 | rn << 5 | rd); }
    void rbit(unsigned rd, unsigned rn, bool x = false) { dp1(x, 0, rd, rn); }
    void rev16(unsigned rd, unsigned rn, bool x = false) { dp1(x, 1, rd, rn); }
    void rev(unsigned rd, unsigned rn, bool x = false) { dp1(x, x ? 3 : 2, rd, rn); }
    void clz(unsigned rd, unsigned rn, bool x = false) { dp1(x, 4, rd, rn); }

    /* data processing (3 source) */
    void madd(unsigned rd, unsigned rn, unsigned rm, unsigned ra, bool x = false)
    {
        w((uint32_t)x << 31 | 0x1B000000u | rm << 16 | ra << 10 | rn << 5 | rd);
    }
    void msub(unsigned rd, unsigned rn, unsigned rm, unsigned ra, bool x = false)
    {
        w((uint32_t)x << 31 | 0x1B008000u | rm << 16 | ra << 10 | rn << 5 | rd);
    }
    void mul(unsigned rd, unsigned rn, unsigned rm, bool x = false) { madd(rd, rn, rm, ZR, x); }
    void smull(unsigned xd, unsigned wn, unsigned wm) { w(0x9B200000u | wm << 16 | ZR << 10 | wn << 5 | xd); }
    void umull(unsigned xd, unsigned wn, unsigned wm) { w(0x9BA00000u | wm << 16 | ZR << 10 | wn << 5 | xd); }
    void smulh(unsigned xd, unsigned xn, unsigned xm) { w(0x9B400000u | xm << 16 | ZR << 10 | xn << 5 | xd); }
    void umulh(unsigned xd, unsigned xn, unsigned xm) { w(0x9BC00000u | xm << 16 | ZR << 10 | xn << 5 | xd); }

    /* conditional select: op2 0 CSEL, 1 CSINC; neg: CSINV / CSNEG */
    void csel_(bool x, bool neg, unsigned op2, unsigned rd, unsigned rn, unsigned rm, Cond c)
    {
        w((uint32_t)x << 31 | (uint32_t)neg << 30 | 0x1A800000u | rm << 16 | c << 12 | op2 << 10 | rn << 5 | rd);
    }
    void csel(unsigned rd, unsigned rn, unsigned rm, Cond c, bool x = false) { csel_(x, false, 0, rd, rn, rm, c); }
    void csinc(unsigned rd, unsigned rn, unsigned rm, Cond c, bool x = false) { csel_(x, false, 1, rd, rn, rm, c); }
    void csinv(unsigned rd, unsigned rn, unsigned rm, Cond c, bool x = false) { csel_(x, true, 0, rd, rn, rm, c); }
    void csneg(unsigned rd, unsigned rn, unsigned rm, Cond c, bool x = false) { csel_(x, true, 1, rd, rn, rm, c); }
    void cset(unsigned rd, Cond c, bool x = false) { csinc(rd, ZR, ZR, invert(c), x); }
    void csetm(unsigned rd, Cond c, bool x = false) { csinv(rd, ZR, ZR, invert(c), x); }

    /* CCMP/CCMN (register): nzcv when the condition fails */
    void ccmp(unsigned rn, unsigned rm, unsigned nzcv, Cond c, bool x = false)
    {
        w((uint32_t)x << 31 | 0x7A400000u | rm << 16 | c << 12 | rn << 5 | nzcv);
    }
    void ccmp_i(unsigned rn, unsigned imm5, unsigned nzcv, Cond c, bool x = false)
    {
        w((uint32_t)x << 31 | 0x7A400800u | imm5 << 16 | c << 12 | rn << 5 | nzcv);
    }

    /* ------------------------------------------------------------ flags */

    void cfinv() { w(0xD500401Fu); }
    /* AXFLAG: an FCMP's flags to Z = equal or unordered, C = greater or equal, N = V = 0 */
    void axflag() { w(0xD500405Fu); }
    /* RMIF Xn, #rot, #mask: NZCV bits in mask from (Xn ROR rot) */
    void rmif(unsigned xn, unsigned rot, unsigned mask) { w(0xBA000400u | rot << 15 | xn << 5 | mask); }
    void setf8(unsigned wn) { w(0x3A00080Du | wn << 5); }
    void setf16(unsigned wn) { w(0x3A00480Du | wn << 5); }
    void mrs_nzcv(unsigned xt) { w(0xD53B4200u | xt); }
    void msr_nzcv(unsigned xt) { w(0xD51B4200u | xt); }
    void mrs_fpcr(unsigned xt) { w(0xD53B4400u | xt); }
    void msr_fpcr(unsigned xt) { w(0xD51B4400u | xt); }
    void mrs_fpsr(unsigned xt) { w(0xD53B4420u | xt); }
    void msr_fpsr(unsigned xt) { w(0xD51B4420u | xt); }
    void mrs_cntvct(unsigned xt) { w(0xD53BE040u | xt); }
    void nop() { w(0xD503201Fu); }
    void brk(unsigned imm) { w(0xD4200000u | (imm & 0xFFFF) << 5); }
    void dmb_ish() { w(0xD5033BBFu); }

    /* ------------------------------------------------------ loads/stores */

    /* size 0 B, 1 H, 2 W, 3 X; opc 0 store, 1 load, 2 load signed to X, 3 load signed to W */
    void ldst_uimm(unsigned size, unsigned opc, unsigned rt, unsigned rn, uint32_t byte_off)
    {
        w(size << 30 | 0x39000000u | opc << 22 | (byte_off >> size) << 10 | rn << 5 | rt);
    }
    void ldst_simm(unsigned size, unsigned opc, unsigned rt, unsigned rn, int32_t off, unsigned mode = 0)
    {
        /* mode 0 unscaled (LDUR), 1 post-index, 3 pre-index */
        w(size << 30 | 0x38000000u | opc << 22 | ((uint32_t)off & 0x1FF) << 12 | mode << 10 | rn << 5 | rt);
    }
    void ldst_reg(unsigned size, unsigned opc, unsigned rt, unsigned rn, unsigned rm, Extend e = UXTW, bool scaled = false)
    {
        w(size << 30 | 0x38200800u | opc << 22 | rm << 16 | e << 13 | (uint32_t)scaled << 12 | rn << 5 | rt);
    }
    /* a load/store at base + off, the forms with an immediate (false: none fits) */
    bool ldst(unsigned size, unsigned opc, unsigned rt, unsigned rn, int32_t off)
    {
        if (!ldst_fits(size, off)) {
            failed = true;
            return false;
        }
        if (off >= 0 && !(off & ((1 << size) - 1)) && (off >> size) < 4096) {
            ldst_uimm(size, opc, rt, rn, (uint32_t)off);
            return true;
        }
        if (off >= -256 && off < 256) {
            ldst_simm(size, opc, rt, rn, off);
            return true;
        }
        return false;
    }
    void ldr(unsigned rt, unsigned rn, int32_t off, bool x = false) { ldst(x ? 3 : 2, 1, rt, rn, off); }
    void str(unsigned rt, unsigned rn, int32_t off, bool x = false) { ldst(x ? 3 : 2, 0, rt, rn, off); }
    void ldrb(unsigned rt, unsigned rn, int32_t off) { ldst(0, 1, rt, rn, off); }
    void strb(unsigned rt, unsigned rn, int32_t off) { ldst(0, 0, rt, rn, off); }
    void ldrh(unsigned rt, unsigned rn, int32_t off) { ldst(1, 1, rt, rn, off); }
    void strh(unsigned rt, unsigned rn, int32_t off) { ldst(1, 0, rt, rn, off); }

    /* LDP/STP: mode 1 post-index, 2 signed offset, 3 pre-index; opc 0 W, 2 X */
    void ldstp(bool x, bool load, unsigned rt, unsigned rt2, unsigned rn, int32_t off, unsigned mode = 2)
    {
        const unsigned sc = x ? 3 : 2;
        check_scaled(off, sc, 7);
        w((x ? 2u : 0u) << 30 | 0x28000000u | mode << 23 | (uint32_t)load << 22 | (((uint32_t)(off >> sc)) & 0x7F) << 15 |
          rt2 << 10 | rn << 5 | rt);
    }
    void ldp(unsigned rt, unsigned rt2, unsigned rn, int32_t off, bool x = true, unsigned mode = 2) { ldstp(x, true, rt, rt2, rn, off, mode); }
    void stp(unsigned rt, unsigned rt2, unsigned rn, int32_t off, bool x = true, unsigned mode = 2) { ldstp(x, false, rt, rt2, rn, off, mode); }

    /* FP/SIMD loads and stores: size 0 B, 1 H, 2 S, 3 D, 4 Q */
    void fldst_uimm(unsigned size, bool load, unsigned vt, unsigned rn, uint32_t byte_off)
    {
        const unsigned sz = size == 4 ? 0 : size, opc = (size == 4 ? 2 : 0) | (load ? 1 : 0);
        w(sz << 30 | 0x3D000000u | opc << 22 | (byte_off >> size) << 10 | rn << 5 | vt);
    }
    void fldst_simm(unsigned size, bool load, unsigned vt, unsigned rn, int32_t off)
    {
        const unsigned sz = size == 4 ? 0 : size, opc = (size == 4 ? 2 : 0) | (load ? 1 : 0);
        w(sz << 30 | 0x3C000000u | opc << 22 | ((uint32_t)off & 0x1FF) << 12 | rn << 5 | vt);
    }
    void fldst_reg(unsigned size, bool load, unsigned vt, unsigned rn, unsigned rm, Extend e = UXTW, bool scaled = false)
    {
        const unsigned sz = size == 4 ? 0 : size, opc = (size == 4 ? 2 : 0) | (load ? 1 : 0);
        w(sz << 30 | 0x3C200800u | opc << 22 | rm << 16 | e << 13 | (uint32_t)scaled << 12 | rn << 5 | vt);
    }
    bool fldst(unsigned size, bool load, unsigned vt, unsigned rn, int32_t off)
    {
        if (!ldst_fits(size, off)) {
            failed = true;
            return false;
        }
        if (off >= 0 && !(off & ((1 << size) - 1)) && (off >> size) < 4096) {
            fldst_uimm(size, load, vt, rn, (uint32_t)off);
            return true;
        }
        if (off >= -256 && off < 256) {
            fldst_simm(size, load, vt, rn, off);
            return true;
        }
        return false;
    }
    /* LDP/STP of S/D/Q: opc 0 S, 1 D, 2 Q */
    void fldstp(unsigned opc, bool load, unsigned vt, unsigned vt2, unsigned rn, int32_t off, unsigned mode = 2)
    {
        const unsigned sc = 2 + opc;
        check_scaled(off, sc, 7);
        w(opc << 30 | 0x2C000000u | mode << 23 | (uint32_t)load << 22 | (((uint32_t)(off >> sc)) & 0x7F) << 15 | vt2 << 10 |
          rn << 5 | vt);
    }

    /* ---------------------------------------------------------- branches */

    void b(const void *target) { w(0x14000000u | (rel(target, 26) & 0x03FFFFFF)); }
    void bl(const void *target) { w(0x94000000u | (rel(target, 26) & 0x03FFFFFF)); }
    void bcond(Cond c, const void *target) { w(0x54000000u | (rel(target, 19) & 0x7FFFF) << 5 | c); }
    void cbz(unsigned rt, const void *target, bool x = false) { w((uint32_t)x << 31 | 0x34000000u | (rel(target, 19) & 0x7FFFF) << 5 | rt); }
    void cbnz(unsigned rt, const void *target, bool x = false) { w((uint32_t)x << 31 | 0x35000000u | (rel(target, 19) & 0x7FFFF) << 5 | rt); }
    void tbz(unsigned rt, unsigned bit, const void *target)
    {
        w((bit >> 5) << 31 | 0x36000000u | (bit & 31) << 19 | (rel(target, 14) & 0x3FFF) << 5 | rt);
    }
    void tbnz(unsigned rt, unsigned bit, const void *target)
    {
        w((bit >> 5) << 31 | 0x37000000u | (bit & 31) << 19 | (rel(target, 14) & 0x3FFF) << 5 | rt);
    }
    void br(unsigned xn) { w(0xD61F0000u | xn << 5); }
    void blr(unsigned xn) { w(0xD63F0000u | xn << 5); }
    void ret(unsigned xn = LR) { w(0xD65F0000u | xn << 5); }
    void adr(unsigned xd, const void *target)
    {
        const int64_t d = (const uint8_t *)target - (const uint8_t *)p;
        w(0x10000000u | ((uint32_t)d & 3) << 29 | (((uint32_t)(d >> 2)) & 0x7FFFF) << 5 | xd);
    }
    void adrp(unsigned xd, const void *target)
    {
        const int64_t d = (int64_t)(((uintptr_t)target & ~0xFFFull) - ((uintptr_t)p & ~0xFFFull)) >> 12;
        w(0x90000000u | ((uint32_t)d & 3) << 29 | (((uint32_t)(d >> 2)) & 0x7FFFF) << 5 | xd);
    }
    /* any address into a register: ADRP + ADD when near, else MOVZ/MOVK */
    void addr(unsigned xd, const void *target)
    {
        const int64_t pages = (int64_t)(((uintptr_t)target >> 12) - ((uintptr_t)p >> 12));
        if (pages >= -(1ll << 20) && pages < (1ll << 20)) {
            adrp(xd, target);
            if ((uintptr_t)target & 0xFFF) {
                addsub_imm(true, false, false, xd, xd, (uint32_t)((uintptr_t)target & 0xFFF));
            }
            return;
        }
        movi(xd, (uint64_t)(uintptr_t)target, true);
    }

    /* A branch at site retargeted (B, BL, B.cond, CBZ/CBNZ, TBZ/TBNZ). */
    static void patch(uint32_t *site, const void *target)
    {
        const int64_t d = ((const uint8_t *)target - (const uint8_t *)site) >> 2;
        uint32_t i = *site;
        if ((i & 0x7C000000u) == 0x14000000u) {
            i = (i & 0xFC000000u) | ((uint32_t)d & 0x03FFFFFF);
        } else if ((i & 0x7E000000u) == 0x36000000u) {
            i = (i & 0xFFF8001Fu) | ((uint32_t)d & 0x3FFF) << 5;
        } else {
            i = (i & 0xFF00001Fu) | ((uint32_t)d & 0x7FFFF) << 5;
        }
        __atomic_store_n(site, i, __ATOMIC_RELAXED);
    }
    static bool bcond_reaches(const void *from, const void *to)
    {
        const int64_t d = (const uint8_t *)to - (const uint8_t *)from;
        return d >= -(1ll << 20) && d < (1ll << 20);
    }
    static bool b_reaches(const void *from, const void *to)
    {
        const int64_t d = (const uint8_t *)to - (const uint8_t *)from;
        return d >= -(128ll << 20) && d < (128ll << 20);
    }

    /* ------------------------------------------------------ FP (scalar) */

    /* type 0 S, 1 D */
    void fp1(unsigned type, unsigned opc, unsigned rd, unsigned rn) { w(0x1E204000u | type << 22 | opc << 15 | rn << 5 | rd); }
    void fmov(unsigned type, unsigned rd, unsigned rn) { fp1(type, 0, rd, rn); }
    /* FMOV (immediate): imm8 0x70 is 1.0 */
    void fmov_imm(unsigned type, unsigned rd, uint8_t imm8) { w(0x1E201000u | type << 22 | (uint32_t)imm8 << 13 | rd); }
    void fabs_(unsigned type, unsigned rd, unsigned rn) { fp1(type, 1, rd, rn); }
    void fneg(unsigned type, unsigned rd, unsigned rn) { fp1(type, 2, rd, rn); }
    void fsqrt(unsigned type, unsigned rd, unsigned rn) { fp1(type, 3, rd, rn); }
    /* FCVT: to D from S (type 0, opc 5) / to S from D (type 1, opc 4) */
    void fcvt_ds(unsigned dd, unsigned sn) { fp1(0, 5, dd, sn); }
    void fcvt_sd(unsigned sd, unsigned dn) { fp1(1, 4, sd, dn); }
    /* FRINT: rm 0 N, 1 P, 2 M, 3 Z, 4 A, 6 X, 7 I */
    void frint(unsigned type, unsigned rm, unsigned rd, unsigned rn) { fp1(type, 8 | rm, rd, rn); }
    /* FRINT32Z/32X/64Z/64X: op 0 32Z, 1 32X, 2 64Z, 3 64X */
    void frintts(unsigned type, unsigned op, unsigned rd, unsigned rn) { w(0x1E284000u | type << 22 | op << 15 | rn << 5 | rd); }
    /* 2 source: op 0 FMUL, 1 FDIV, 2 FADD, 3 FSUB, 4 FMAX, 5 FMIN, 6 FMAXNM, 7 FMINNM, 8 FNMUL */
    void fp2(unsigned type, unsigned op, unsigned rd, unsigned rn, unsigned rm)
    {
        w(0x1E200800u | type << 22 | rm << 16 | op << 12 | rn << 5 | rd);
    }
    void fcmp(unsigned type, unsigned rn, unsigned rm) { w(0x1E202000u | type << 22 | rm << 16 | rn << 5); }
    /* FCMPE: a quiet NaN is invalid too */
    void fcmpe(unsigned type, unsigned rn, unsigned rm) { w(0x1E202010u | type << 22 | rm << 16 | rn << 5); }
    void fcmpe0(unsigned type, unsigned rn) { w(0x1E202018u | type << 22 | rn << 5); }
    void fcmp0(unsigned type, unsigned rn) { w(0x1E202008u | type << 22 | rn << 5); }
    void fcsel(unsigned type, unsigned rd, unsigned rn, unsigned rm, Cond c)
    {
        w(0x1E200C00u | type << 22 | rm << 16 | c << 12 | rn << 5 | rd);
    }
    /* conversions between FP and general registers: sf (X), type, rmode:opcode */
    void fcvt_gp(bool x, unsigned type, unsigned rmode, unsigned opcode, unsigned rd, unsigned rn)
    {
        w((uint32_t)x << 31 | 0x1E200000u | type << 22 | rmode << 19 | opcode << 16 | rn << 5 | rd);
    }
    void scvtf(unsigned type, unsigned vd, unsigned rn, bool x = false) { fcvt_gp(x, type, 0, 2, vd, rn); }
    void ucvtf(unsigned type, unsigned vd, unsigned rn, bool x = false) { fcvt_gp(x, type, 0, 3, vd, rn); }
    void fcvtzs(unsigned type, unsigned rd, unsigned vn, bool x = false) { fcvt_gp(x, type, 3, 0, rd, vn); }
    void fcvtns(unsigned type, unsigned rd, unsigned vn, bool x = false) { fcvt_gp(x, type, 0, 0, rd, vn); }
    /* FMOV between general and FP registers: W<->S (type 0), X<->D (type 1), X<->V.D[1] */
    void fmov_to_gp(unsigned type, unsigned rd, unsigned vn) { fcvt_gp(type == 1, type, 0, 6, rd, vn); }
    void fmov_from_gp(unsigned type, unsigned vd, unsigned rn) { fcvt_gp(type == 1, type, 0, 7, vd, rn); }
    void fmov_to_gp_hi(unsigned xd, unsigned vn) { w(0x9EAE0000u | vn << 5 | xd); }
    void fmov_from_gp_hi(unsigned vd, unsigned xn) { w(0x9EAF0000u | xn << 5 | vd); }

    /* --------------------------------------------------- Advanced SIMD */

    /* three same: base has U and opcode; q, size placed here */
    void v3(uint32_t base, bool q, unsigned size, unsigned vd, unsigned vn, unsigned vm)
    {
        w(base | (uint32_t)q << 30 | size << 22 | vm << 16 | vn << 5 | vd);
    }
    /* two-register misc */
    void v2(uint32_t base, bool q, unsigned size, unsigned vd, unsigned vn) { w(base | (uint32_t)q << 30 | size << 22 | vn << 5 | vd); }
    /* raw with the register fields */
    void vraw(uint32_t base, unsigned vd, unsigned vn, unsigned vm = 0) { w(base | vm << 16 | vn << 5 | vd); }

    /* ORR Vd, Vn, Vn (MOV) */
    void vmov(unsigned vd, unsigned vn, bool q = true) { v3(0x0EA01C00u, q, 0, vd, vn, vn); }
    /* INS Vd.<T>[di], Vn.<T>[si]: size 0 B, 1 H, 2 S, 3 D */
    void ins_elem(unsigned size, unsigned vd, unsigned di, unsigned vn, unsigned si)
    {
        const unsigned imm5 = (di << (size + 1)) | (1u << size), imm4 = si << size;
        w(0x6E000400u | imm5 << 16 | imm4 << 11 | vn << 5 | vd);
    }
    /* INS Vd.<T>[i], Rn */
    void ins_gp(unsigned size, unsigned vd, unsigned i, unsigned rn)
    {
        const unsigned imm5 = (i << (size + 1)) | (1u << size);
        w(0x4E001C00u | imm5 << 16 | rn << 5 | vd);
    }
    /* UMOV Rd, Vn.<T>[i] (X for D) / SMOV */
    void umov(unsigned size, unsigned rd, unsigned vn, unsigned i)
    {
        const unsigned imm5 = (i << (size + 1)) | (1u << size);
        w((size == 3 ? 0x40000000u : 0u) | 0x0E003C00u | imm5 << 16 | vn << 5 | rd);
    }
    void smov(unsigned size, unsigned rd, unsigned vn, unsigned i, bool x = false)
    {
        const unsigned imm5 = (i << (size + 1)) | (1u << size);
        w((uint32_t)x << 30 | 0x0E002C00u | imm5 << 16 | vn << 5 | rd);
    }
    /* DUP Vd.<T>, Vn.<T>[i] / DUP Vd.<T>, Rn */
    void dup_elem(unsigned size, bool q, unsigned vd, unsigned vn, unsigned i)
    {
        const unsigned imm5 = (i << (size + 1)) | (1u << size);
        w((uint32_t)q << 30 | 0x0E000400u | imm5 << 16 | vn << 5 | vd);
    }
    void dup_gp(unsigned size, bool q, unsigned vd, unsigned rn)
    {
        const unsigned imm5 = 1u << size;
        w((uint32_t)q << 30 | 0x0E000C00u | imm5 << 16 | rn << 5 | vd);
    }
    /* shift by immediate: base (USHR, SSHR, SHL, ...), esize bits 8/16/32/64, left or right amount */
    void vshift_r(uint32_t base, bool q, unsigned esize, unsigned vd, unsigned vn, unsigned amount)
    {
        const unsigned immhb = 2 * esize - amount;
        w(base | (uint32_t)q << 30 | immhb << 16 | vn << 5 | vd);
    }
    void vshift_l(uint32_t base, bool q, unsigned esize, unsigned vd, unsigned vn, unsigned amount)
    {
        const unsigned immhb = esize + amount;
        w(base | (uint32_t)q << 30 | immhb << 16 | vn << 5 | vd);
    }
    /* EXT Vd.16B, Vn.16B, Vm.16B, #index */
    void ext(bool q, unsigned vd, unsigned vn, unsigned vm, unsigned index)
    {
        w((uint32_t)q << 30 | 0x2E000000u | vm << 16 | index << 11 | vn << 5 | vd);
    }
    /* MOVI Vd.2D, #0 */
    void vzero(unsigned vd) { w(0x6F00E400u | vd); }
    /* MOVI Vd.2S/4S, #imm8, LSL #24 */
    void movi_s24(bool q, unsigned vd, uint8_t imm8)
    {
        w((uint32_t)q << 30 | 0x0F006400u | (uint32_t)(imm8 >> 5) << 16 | (uint32_t)(imm8 & 0x1F) << 5 | vd);
    }

    /* whether an immediate-offset form reaches base + off */
    static bool ldst_fits(unsigned size, int32_t off)
    {
        return (off >= 0 && !(off & ((1 << size) - 1)) && (off >> size) < 4096) || (off >= -256 && off < 256);
    }

private:
    /* a pair's offset: a multiple of the element within the scaled field */
    void check_scaled(int32_t off, unsigned sc, unsigned bits)
    {
        if ((off & ((1 << sc) - 1)) || (off >> sc) < -(1 << (bits - 1)) || (off >> sc) >= (1 << (bits - 1))) {
            failed = true;
        }
    }

    /* a branch's word offset; one that doesn't fit its bits fails the code */
    int64_t rel(const void *target, unsigned bits)
    {
        const int64_t d = ((const uint8_t *)target - (const uint8_t *)p) >> 2;
        if (d < -(1ll << (bits - 1)) || d >= (1ll << (bits - 1))) {
            failed = true;
        }
        return d;
    }
};

/* Advanced SIMD bases for v3() (three same; U bit and opcode in place) */
enum : uint32_t {
    V_ADD = 0x0E208400u, V_SUB = 0x2E208400u,
    V_SQADD = 0x0E200C00u, V_UQADD = 0x2E200C00u, V_SQSUB = 0x0E202C00u, V_UQSUB = 0x2E202C00u,
    V_CMEQ = 0x2E208C00u, V_CMGT = 0x0E203400u, V_CMHI = 0x2E203400u, V_CMGE = 0x0E203C00u, V_CMHS = 0x2E203C00u,
    V_SSHL = 0x0E204400u, V_USHL = 0x2E204400u,
    V_SMAX = 0x0E206400u, V_UMAX = 0x2E206400u, V_SMIN = 0x0E206C00u, V_UMIN = 0x2E206C00u,
    V_URHADD = 0x2E201400u, V_UABD = 0x2E207400u,
    V_MUL = 0x0E209C00u, V_SQDMULH = 0x0E20B400u, V_ADDP = 0x0E20BC00u,
    V_AND = 0x0E201C00u, V_BIC = 0x0E601C00u, V_ORR = 0x0EA01C00u, V_ORN = 0x0EE01C00u, V_EOR = 0x2E201C00u,
    V_BSL = 0x2E601C00u, V_BIT = 0x2EA01C00u, V_BIF = 0x2EE01C00u,
    /* FP three same: size field holds sz (bit 22) and the high bit (23) of the opcode */
    V_FADD = 0x0E20D400u, V_FSUB = 0x0EA0D400u, V_FMUL = 0x2E20DC00u, V_FDIV = 0x2E20FC00u,
    V_FMAX = 0x0E20F400u, V_FMIN = 0x0EA0F400u,
    V_FCMEQ = 0x0E20E400u, V_FCMGE = 0x2E20E400u, V_FCMGT = 0x2EA0E400u,
    /* (| V_SCALAR: the three-same compares on the low element alone, the
     * register's rest zeroed; no flags from the other lanes) */
    V_SCALAR = 0x50000000u,
    /* permutes (size placed by v3) */
    V_ZIP1 = 0x0E003800u, V_ZIP2 = 0x0E007800u, V_UZP1 = 0x0E001800u, V_UZP2 = 0x0E005800u,
    V_TRN1 = 0x0E002800u, V_TRN2 = 0x0E006800u, V_TBL1 = 0x0E000000u,
    /* three different */
    V_SMULL = 0x0E20C000u, V_UMULL = 0x2E20C000u,
};
/* two-register misc bases for v2() */
enum : uint32_t {
    V_SQXTN = 0x0E214800u, V_SQXTUN = 0x2E212800u, V_UQXTN = 0x2E214800u, V_XTN = 0x0E212800u,
    V_FSQRT = 0x2EA1F800u, V_FRECPE = 0x0EA1D800u, V_FRSQRTE = 0x2EA1D800u,
    V_SCVTF = 0x0E21D800u, V_FCVTZS = 0x0EA1B800u, V_FCVTNS = 0x0E21A800u,
    V_FRINT32Z = 0x0E21E800u, V_FRINT32X = 0x2E21E800u, V_FRINTN = 0x0E218800u, V_FRINTX = 0x2E219800u,
    V_FNEG = 0x2EA0F800u, V_FABS = 0x0EA0F800u, V_NOT = 0x2E205800u, V_CNT = 0x0E205800u,
    V_FCVTL = 0x0E217800u, V_FCVTN = 0x0E216800u, V_ADDV = 0x0E31B800u, V_UADDLV = 0x2E303800u,
    V_SXTL = 0x0F00A400u, V_UXTL = 0x2F00A400u, V_REV64 = 0x0E200800u, V_ABS = 0x0E20B800u,
    V_FCMEQ0 = 0x0EA0D800u,
};
/* shift by immediate bases */
enum : uint32_t {
    V_SSHR = 0x0F000400u, V_USHR = 0x2F000400u, V_SHL = 0x0F005400u, V_SHRN = 0x0F008400u, V_USRA = 0x2F001400u,
};

} // namespace a64

#endif
