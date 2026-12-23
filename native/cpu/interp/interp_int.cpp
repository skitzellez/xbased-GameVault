/*
 * xbased native core — the interpreter's integer and system instructions.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "native/cpu/interp/interp_impl.h"

namespace interp {
namespace {

#define BY_SIZE(s, H, ...) ((s) == 1 ? &H<__VA_ARGS__, 1> : (s) == 2 ? &H<__VA_ARGS__, 2> : &H<__VA_ARGS__, 4>)
#define BY_SIZE0(s, H) ((s) == 1 ? &H<1> : (s) == 2 ? &H<2> : &H<4>)
#define BY_SIZE_WD(s, H) ((s) == 2 ? &H<2> : &H<4>)
#define BY_SIZE_WD1(s, H, K) ((s) == 2 ? &H<K, 2> : &H<K, 4>)

template <int S> static inline int32_t sx(uint32_t v)
{
    if constexpr (S == 1) {
        return (int8_t)v;
    } else if constexpr (S == 2) {
        return (int16_t)v;
    } else {
        return (int32_t)v;
    }
}

template <int S> static inline uint32_t szp(uint32_t r)
{
    return ((r & MASK<S>) ? 0 : NC_FL_ZF) | ((r & SIGN<S>) ? NC_FL_SF : 0) | nc_parity(r);
}

/* the store to a destination operand: memory first, a register after */
template <int S> static inline void put(NcFrame *f, const Opnd &o, uint32_t a, uint32_t v)
{
    if (o.kind == K_MEM) {
        mwr<S>(a, v);
    } else {
        sreg<S>(f, o, v);
    }
}

static inline uint32_t esp(const NcFrame *f)
{
    return (uint32_t)f->gregs[NC_ESP];
}

/* ------------------------------------------------------------------ ALU */

enum { A_ADD, A_OR, A_ADC, A_SBB, A_AND, A_SUB, A_XOR, A_CMP, A_TEST };

template <int OP, int S> static bool alu(NcFrame *f, const Op *o)
{
    const uint32_t a = addr_of(f, o->a);
    const uint32_t x = get<S>(f, o->a, a), y = get<S>(f, o->b);
    uint32_t r, c = 0, op;
    switch (OP) {
    case A_ADD: r = x + y; op = NC_CC_ADD; break;
    case A_ADC: c = nc_cc_cf(f); r = x + y + c; op = NC_CC_ADC; break;
    case A_SBB: c = nc_cc_cf(f); r = x - y - c; op = NC_CC_SBB; break;
    case A_SUB: case A_CMP: r = x - y; op = NC_CC_SUB; break;
    case A_AND: case A_TEST: r = x & y; op = NC_CC_LOGIC; break;
    case A_OR: r = x | y; op = NC_CC_LOGIC; break;
    default: r = x ^ y; op = NC_CC_LOGIC; break;
    }
    r &= MASK<S>;
    if (OP != A_CMP && OP != A_TEST) {
        put<S>(f, o->a, a, r);
    }
    cc(f, op | SZ<S>, r, x, y, c);
    return true;
}

template <int DEC, int S> static bool incdec(NcFrame *f, const Op *o)
{
    const uint32_t a = addr_of(f, o->a);
    const uint32_t x = get<S>(f, o->a, a);
    const uint32_t r = (DEC ? x - 1 : x + 1) & MASK<S>;
    const uint32_t cf = nc_cc_cf(f);
    put<S>(f, o->a, a, r);
    cc(f, (DEC ? NC_CC_DEC : NC_CC_INC) | SZ<S>, r, x, 1, cf);
    return true;
}

template <int S> static bool neg(NcFrame *f, const Op *o)
{
    const uint32_t a = addr_of(f, o->a);
    const uint32_t x = get<S>(f, o->a, a);
    const uint32_t r = (0u - x) & MASK<S>;
    put<S>(f, o->a, a, r);
    cc(f, NC_CC_SUB | SZ<S>, r, 0, x);
    return true;
}

template <int S> static bool not_(NcFrame *f, const Op *o)
{
    const uint32_t a = addr_of(f, o->a);
    put<S>(f, o->a, a, ~get<S>(f, o->a, a) & MASK<S>);
    return true;
}

/* MUL / IMUL with one operand: the accumulator's double width */
template <int SIGNED, int S> static bool mul1(NcFrame *f, const Op *o)
{
    const uint32_t y = get<S>(f, o->a);
    const uint32_t x = greg<S>(f, NC_EAX);
    uint64_t p;
    bool ov;
    if (SIGNED) {
        const int64_t sp = (int64_t)sx<S>(x) * sx<S>(y);
        p = (uint64_t)sp;
        ov = sp != (int64_t)sx<S>((uint32_t)sp & MASK<S>);
    } else {
        p = (uint64_t)x * y;
        ov = (p >> BITS<S>) != 0;
    }
    const uint32_t lo = (uint32_t)p & MASK<S>, hi = (uint32_t)(p >> BITS<S>) & MASK<S>;
    if (S == 1) {
        sreg<2>(f, NC_EAX, lo | hi << 8);
    } else {
        sreg<S>(f, NC_EAX, lo);
        sreg<S>(f, NC_EDX, hi);
    }
    nc_cc_set(f, NC_FL_ARITH, (ov ? NC_FL_CF | NC_FL_OF : 0) | szp<S>(lo));
    return true;
}

/* IMUL r, r/m (, imm) */
template <int S> static bool imul2(NcFrame *f, const Op *o)
{
    const uint32_t x = get<S>(f, o->c.kind ? o->b : o->a), y = get<S>(f, o->c.kind ? o->c : o->b);
    const int64_t p = (int64_t)sx<S>(x) * sx<S>(y);
    const uint32_t r = (uint32_t)p & MASK<S>;
    const bool ov = p != (int64_t)sx<S>(r);
    sreg<S>(f, o->a, r);
    nc_cc_set(f, NC_FL_ARITH, (ov ? NC_FL_CF | NC_FL_OF : 0) | szp<S>(r));
    return true;
}

template <int SIGNED, int S> static bool div1(NcFrame *f, const Op *o)
{
    const uint32_t d = get<S>(f, o->a);
    if (!d) {
        return sysop(f, NC_SYSOP_DIVIDE_ZERO, o->len);
    }
    const uint64_t n = S == 1 ? greg<2>(f, NC_EAX)
                              : (uint64_t)greg<S>(f, NC_EDX) << BITS<S> | greg<S>(f, NC_EAX);
    uint32_t q, r;
    if (SIGNED) {
        const int64_t sn = S == 4 ? (int64_t)n : S == 2 ? (int32_t)(uint32_t)n : (int16_t)(uint16_t)n;
        const int64_t sd = sx<S>(d);
        if (sn == INT64_MIN && sd == -1) {
            return sysop(f, NC_SYSOP_DIVIDE_OVERFLOW, o->len);
        }
        const int64_t sq = sn / sd, sr = sn % sd;
        if (sq != (int64_t)sx<S>((uint32_t)sq & MASK<S>)) {
            return sysop(f, NC_SYSOP_DIVIDE_OVERFLOW, o->len);
        }
        q = (uint32_t)sq & MASK<S>;
        r = (uint32_t)sr & MASK<S>;
    } else {
        const uint64_t uq = n / d;
        if (uq > MASK<S>) {
            return sysop(f, NC_SYSOP_DIVIDE_OVERFLOW, o->len);
        }
        q = (uint32_t)uq;
        r = (uint32_t)(n % d);
    }
    if (S == 1) {
        sreg<2>(f, NC_EAX, q | r << 8);
    } else {
        sreg<S>(f, NC_EAX, q);
        sreg<S>(f, NC_EDX, r);
    }
    return true;
}

/* -------------------------------------------------------------- shifts */

enum { SH_ROL, SH_ROR, SH_RCL, SH_RCR, SH_SHL, SH_SHR, SH_SAR };

template <int K, int S> static bool shift(NcFrame *f, const Op *o)
{
    const uint32_t a = addr_of(f, o->a);
    const uint32_t v = get<S>(f, o->a, a);
    const unsigned c = (o->b.kind ? get<1>(f, o->b) : 1) & 31;
    if (!c) {
        return true;
    }
    constexpr unsigned B = BITS<S>;
    uint32_t r, cf, of, mask = NC_FL_ARITH;
    switch (K) {
    case SH_SHL:
        if (c < B) {
            r = (v << c) & MASK<S>;
            cf = (v >> (B - c)) & 1;
        } else {
            r = 0;
            cf = c == B ? v & 1 : 0;
        }
        of = ((r >> (B - 1)) & 1) ^ cf;
        break;
    case SH_SHR:
        r = c < B ? v >> c : 0;
        cf = c <= B ? (v >> (c - 1)) & 1 : 0;
        of = (v >> (B - 1)) & 1;
        break;
    case SH_SAR: {
        const int32_t s = sx<S>(v);
        r = (uint32_t)(s >> (c < B ? c : B - 1)) & MASK<S>;
        cf = (uint32_t)(s >> (c <= B ? c - 1 : B - 1)) & 1;
        of = 0;
        break;
    }
    case SH_ROL: {
        const unsigned n = c % B;
        r = n ? ((v << n) | (v >> (B - n))) & MASK<S> : v;
        cf = r & 1;
        of = ((r >> (B - 1)) ^ r) & 1;
        mask = NC_FL_CF | NC_FL_OF;
        break;
    }
    case SH_ROR: {
        const unsigned n = c % B;
        r = n ? ((v >> n) | (v << (B - n))) & MASK<S> : v;
        cf = (r >> (B - 1)) & 1;
        of = ((r >> (B - 1)) ^ (r >> (B - 2))) & 1;
        mask = NC_FL_CF | NC_FL_OF;
        break;
    }
    default: {
        /* RCL / RCR: through CF, a (B + 1)-bit rotation */
        const unsigned n = c % (B + 1);
        if (!n) {
            return true;
        }
        const uint32_t cin = nc_cc_cf(f);
        const uint64_t m = (2ull << B) - 1;
        uint64_t t = (uint64_t)cin << B | v;
        if (K == SH_RCL) {
            t = ((t << n) | (t >> (B + 1 - n))) & m;
        } else {
            t = ((t >> n) | (t << (B + 1 - n))) & m;
        }
        r = (uint32_t)t & MASK<S>;
        cf = (uint32_t)(t >> B) & 1;
        of = K == SH_RCL ? ((r >> (B - 1)) & 1) ^ cf : ((v >> (B - 1)) & 1) ^ cin;
        mask = NC_FL_CF | NC_FL_OF;
        break;
    }
    }
    put<S>(f, o->a, a, r);
    nc_cc_set(f, mask, cf | (of ? NC_FL_OF : 0) | szp<S>(r));
    return true;
}

/* SHLD / SHRD r/m, r, imm8 / CL */
template <int RIGHT, int S> static bool shiftd(NcFrame *f, const Op *o)
{
    const uint32_t a = addr_of(f, o->a);
    const uint32_t v = get<S>(f, o->a, a), s = greg<S>(f, o->b);
    const unsigned c = get<1>(f, o->c) & 31;
    if (!c) {
        return true;
    }
    constexpr unsigned B = BITS<S>;
    uint32_t r, cf;
    if (RIGHT) {
        const uint64_t t = (uint64_t)s << B | v;
        r = (uint32_t)(t >> c) & MASK<S>;
        cf = (uint32_t)(t >> (c - 1)) & 1;
    } else {
        const uint64_t t = (uint64_t)v << B | s;
        r = (uint32_t)((t << c) >> B) & MASK<S>;
        cf = (uint32_t)(t >> (2 * B - c)) & 1;
    }
    put<S>(f, o->a, a, r);
    nc_cc_set(f, NC_FL_ARITH, cf | (((r ^ v) & SIGN<S>) ? NC_FL_OF : 0) | szp<S>(r));
    return true;
}

/* ---------------------------------------------------------------- bits */

enum { BT_TEST, BT_SET, BT_RESET, BT_COMPLEMENT };

template <int K, int S> static bool bt(NcFrame *f, const Op *o)
{
    uint32_t a = 0, bit;
    if (o->a.kind == K_MEM) {
        a = ea(f, o->a);
        if (o->b.kind == K_IMM) {
            bit = o->b.disp & (BITS<S> - 1);
        } else {
            /* a register's offset reaches beyond the operand */
            const int32_t off = sx<S>(greg<S>(f, o->b));
            a += (uint32_t)((off >> (S == 2 ? 4 : 5)) * S);
            bit = (uint32_t)off & (BITS<S> - 1);
        }
    } else {
        bit = get<S>(f, o->b) & (BITS<S> - 1);
    }
    const uint32_t v = get<S>(f, o->a, a);
    const uint32_t cf = (v >> bit) & 1;
    if (K != BT_TEST) {
        const uint32_t r = K == BT_SET ? v | 1u << bit : K == BT_RESET ? v & ~(1u << bit) : v ^ 1u << bit;
        put<S>(f, o->a, a, r);
    }
    nc_cc_set(f, NC_FL_CF, cf);
    return true;
}

template <int REV, int S> static bool bsf(NcFrame *f, const Op *o)
{
    const uint32_t v = get<S>(f, o->b);
    if (!v) {
        nc_cc_set(f, NC_FL_ZF, NC_FL_ZF);
        return true;
    }
    sreg<S>(f, o->a, REV ? 31 - __builtin_clz(v) : __builtin_ctz(v));
    nc_cc_set(f, NC_FL_ZF, 0);
    return true;
}

template <int S> static bool setcc(NcFrame *f, const Op *o)
{
    const uint32_t a = addr_of(f, o->a);
    put<1>(f, o->a, a, nc_cc_cond(f, o->aux));
    return true;
}

template <int S> static bool cmov(NcFrame *f, const Op *o)
{
    const uint32_t v = get<S>(f, o->b);
    if (nc_cc_cond(f, o->aux)) {
        sreg<S>(f, o->a, v);
    }
    return true;
}

/* ----------------------------------------------------------------- moves */

template <int S> static bool mov(NcFrame *f, const Op *o)
{
    const uint32_t a = addr_of(f, o->a);
    put<S>(f, o->a, a, get<S>(f, o->b));
    return true;
}

template <int SIGNED, int SRC, int S> static bool movx(NcFrame *f, const Op *o)
{
    const uint32_t v = get<SRC>(f, o->b);
    sreg<S>(f, o->a, SIGNED ? (uint32_t)sx<SRC>(v) : v);
    return true;
}

template <int S> static bool lea(NcFrame *f, const Op *o)
{
    sreg<S>(f, o->a, ea(f, o->b));
    return true;
}

template <int S> static bool xchg(NcFrame *f, const Op *o)
{
    const uint32_t a = addr_of(f, o->a), b = addr_of(f, o->b);
    const uint32_t x = get<S>(f, o->a, a), y = get<S>(f, o->b, b);
    if (o->b.kind == K_MEM) {
        mwr<S>(b, x);
        sreg<S>(f, o->a, y);
    } else {
        put<S>(f, o->a, a, y);
        sreg<S>(f, o->b, x);
    }
    return true;
}

template <int S> static bool xadd(NcFrame *f, const Op *o)
{
    const uint32_t a = addr_of(f, o->a);
    const uint32_t x = get<S>(f, o->a, a), y = greg<S>(f, o->b);
    const uint32_t r = (x + y) & MASK<S>;
    put<S>(f, o->a, a, r);
    sreg<S>(f, o->b, x);
    cc(f, NC_CC_ADD | SZ<S>, r, x, y);
    return true;
}

template <int S> static bool cmpxchg(NcFrame *f, const Op *o)
{
    const uint32_t a = addr_of(f, o->a);
    const uint32_t x = get<S>(f, o->a, a), acc = greg<S>(f, NC_EAX);
    const bool eq = x == acc;
    /* the destination written either way, as the processor does */
    put<S>(f, o->a, a, eq ? greg<S>(f, o->b) : x);
    if (!eq) {
        sreg<S>(f, NC_EAX, x);
    }
    cc(f, NC_CC_SUB | SZ<S>, (acc - x) & MASK<S>, acc, x);
    return true;
}

static bool cmpxchg8b(NcFrame *f, const Op *o)
{
    const uint32_t a = ea(f, o->a);
    const uint64_t m = nc_imem_rd64(a);
    const uint64_t dx = (uint64_t)greg<4>(f, NC_EDX) << 32 | greg<4>(f, NC_EAX);
    const bool eq = m == dx;
    nc_imem_wr64(a, eq ? (uint64_t)greg<4>(f, NC_ECX) << 32 | greg<4>(f, NC_EBX) : m);
    if (!eq) {
        f->gregs[NC_EAX] = (uint32_t)m;
        f->gregs[NC_EDX] = (uint32_t)(m >> 32);
    }
    nc_cc_set(f, NC_FL_ZF, eq ? NC_FL_ZF : 0);
    return true;
}

static bool bswap(NcFrame *f, const Op *o)
{
    f->gregs[o->a.reg] = __builtin_bswap32((uint32_t)f->gregs[o->a.reg]);
    return true;
}

/* CBW / CWDE (aux 0), CWD / CDQ (aux 1) */
template <int S> static bool cwd(NcFrame *f, const Op *o)
{
    if (o->aux == 0) {
        if (S == 2) {
            sreg<2>(f, NC_EAX, (uint32_t)(int8_t)f->gregs[NC_EAX]);
        } else {
            f->gregs[NC_EAX] = (uint32_t)(int16_t)f->gregs[NC_EAX];
        }
    } else {
        sreg<S>(f, NC_EDX, (greg<S>(f, NC_EAX) & SIGN<S>) ? MASK<S> : 0);
    }
    return true;
}

static bool xlat(NcFrame *f, const Op *o)
{
    uint32_t a = (uint32_t)f->gregs[NC_EBX] + (uint32_t)(f->gregs[NC_EAX] & 0xFF);
    if (o->a.flags & OPND_FS) {
        a += f->fs_base;
    }
    sreg<1>(f, NC_EAX, nc_imem_rd8(a));
    return true;
}

static bool lahf(NcFrame *f, const Op *o)
{
    sreg<1>(f, NC_EAX, (nc_cc_flags(f) & 0xD5) | 0x2, true);
    return true;
}

static bool sahf(NcFrame *f, const Op *o)
{
    nc_cc_set(f, 0xD5, greg<1>(f, NC_EAX, true));
    return true;
}

/* CLC STC CMC CLD STD (aux: which) */
static bool flagop(NcFrame *f, const Op *o)
{
    switch (o->aux) {
    case 0: nc_cc_set(f, NC_FL_CF, 0); break;
    case 1: nc_cc_set(f, NC_FL_CF, NC_FL_CF); break;
    case 2: nc_cc_set(f, NC_FL_CF, nc_cc_cf(f) ^ 1); break;
    case 3: f->eflags &= ~NC_FL_DF; break;
    default: f->eflags |= NC_FL_DF; break;
    }
    return true;
}

static bool nop(NcFrame *f, const Op *o)
{
    return true;
}

/* ----------------------------------------------------------------- stack */

template <int S> static bool push(NcFrame *f, const Op *o)
{
    const uint32_t v = get<S>(f, o->a);
    const uint32_t sp = esp(f) - S;
    mwr<S>(sp, v);
    f->gregs[NC_ESP] = sp;
    return true;
}

template <int S> static bool pop(NcFrame *f, const Op *o)
{
    const uint32_t sp = esp(f);
    const uint32_t v = mrd<S>(sp);
    if (o->a.kind == K_MEM) {
        /* the address with ESP as it is after the pop */
        uint32_t a = ea(f, o->a);
        if (o->a.base == NC_ESP) {
            a += S;
        }
        mwr<S>(a, v);
        f->gregs[NC_ESP] = sp + S;
    } else {
        f->gregs[NC_ESP] = sp + S;
        sreg<S>(f, o->a, v);
    }
    return true;
}

/* PUSH sreg (the flat model's selector, aux), POP sreg */
static bool push_sel(NcFrame *f, const Op *o)
{
    const uint32_t sp = esp(f) - 4;
    nc_imem_wr32(sp, o->aux);
    f->gregs[NC_ESP] = sp;
    return true;
}

static bool pop_sel(NcFrame *f, const Op *o)
{
    f->gregs[NC_ESP] = esp(f) + 4;
    return true;
}

template <int S> static bool pusha(NcFrame *f, const Op *o)
{
    const uint32_t sp = esp(f);
    for (int i = 0; i < 8; i++) {
        mwr<S>(sp - S * (i + 1), i == NC_ESP ? sp : (uint32_t)f->gregs[i]);
    }
    f->gregs[NC_ESP] = sp - 8 * S;
    return true;
}

template <int S> static bool popa(NcFrame *f, const Op *o)
{
    const uint32_t sp = esp(f);
    uint32_t v[8];
    for (int i = 0; i < 8; i++) {
        v[7 - i] = mrd<S>(sp + S * i);
    }
    for (int i = 0; i < 8; i++) {
        if (i != NC_ESP) {
            sreg<S>(f, i, v[i]);
        }
    }
    f->gregs[NC_ESP] = sp + 8 * S;
    return true;
}

template <int S> static bool pushf(NcFrame *f, const Op *o)
{
    const uint32_t sp = esp(f) - S;
    mwr<S>(sp, nc_eflags_get(f));
    f->gregs[NC_ESP] = sp;
    return true;
}

template <int S> static bool popf(NcFrame *f, const Op *o)
{
    const uint32_t sp = esp(f);
    uint32_t v = mrd<S>(sp);
    if (S == 2) {
        v |= nc_eflags_get(f) & 0xFFFF0000u;
    }
    f->gregs[NC_ESP] = sp + S;
    nc_eflags_set(f, v);
    return true;
}

static bool enter(NcFrame *f, const Op *o)
{
    const uint32_t size = o->a.disp & 0xFFFF, level = o->b.disp & 31;
    uint32_t sp = esp(f), bp = (uint32_t)f->gregs[NC_EBP];
    sp -= 4;
    nc_imem_wr32(sp, bp);
    const uint32_t frame = sp;
    if (level) {
        for (uint32_t i = 1; i < level; i++) {
            bp -= 4;
            const uint32_t v = nc_imem_rd32(bp);
            sp -= 4;
            nc_imem_wr32(sp, v);
        }
        sp -= 4;
        nc_imem_wr32(sp, frame);
    }
    f->gregs[NC_EBP] = frame;
    f->gregs[NC_ESP] = sp - size;
    return true;
}

template <int S> static bool leave(NcFrame *f, const Op *o)
{
    const uint32_t bp = (uint32_t)f->gregs[NC_EBP];
    const uint32_t v = mrd<S>(bp);
    f->gregs[NC_ESP] = bp + S;
    sreg<S>(f, NC_EBP, v);
    return true;
}

/* ---------------------------------------------------------- control flow */

static bool jmp_rel(NcFrame *f, const Op *o)
{
    f->rip = o->imm;
    return false;
}

template <int S> static bool jmp_ind(NcFrame *f, const Op *o)
{
    f->rip = get<S>(f, o->a);
    return false;
}

static bool call_rel(NcFrame *f, const Op *o)
{
    const uint32_t sp = esp(f) - 4;
    nc_imem_wr32(sp, o->eip + o->len);
    f->gregs[NC_ESP] = sp;
    f->rip = o->imm;
    return false;
}

template <int S> static bool call_ind(NcFrame *f, const Op *o)
{
    const uint32_t to = get<S>(f, o->a);
    const uint32_t sp = esp(f) - 4;
    nc_imem_wr32(sp, o->eip + o->len);
    f->gregs[NC_ESP] = sp;
    f->rip = to;
    return false;
}

template <int S> static bool ret(NcFrame *f, const Op *o)
{
    const uint32_t sp = esp(f);
    const uint32_t to = mrd<S>(sp);
    f->gregs[NC_ESP] = sp + S + o->imm;
    f->rip = to;
    return false;
}

static bool jcc(NcFrame *f, const Op *o)
{
    f->rip = nc_cc_cond(f, o->aux) ? o->imm : o->eip + o->len;
    return false;
}

/* JECXZ / LOOP / LOOPE / LOOPNE (aux 0-3); a 67 prefix counts in CX */
static bool loop(NcFrame *f, const Op *o)
{
    const uint32_t m = o->asize == 2 ? 0xFFFFu : 0xFFFFFFFFu;
    uint32_t c = (uint32_t)f->gregs[NC_ECX] & m;
    bool take;
    if (o->aux == 0) {
        take = c == 0;
    } else {
        c = (c - 1) & m;
        f->gregs[NC_ECX] = ((uint32_t)f->gregs[NC_ECX] & ~m) | c;
        take = c != 0;
        if (o->aux == 2) {
            take = take && nc_cc_cond(f, 0x4);
        } else if (o->aux == 3) {
            take = take && !nc_cc_cond(f, 0x4);
        }
    }
    f->rip = take ? o->imm : o->eip + o->len;
    return false;
}

/* --------------------------------------------------------------- strings */

enum { ST_MOVS, ST_CMPS, ST_SCAS, ST_LODS, ST_STOS };

/* ESI / EDI (SI / DI with a 67 prefix) moved by d */
static inline void index_add(NcFrame *f, int r, int d, bool a16)
{
    const uint32_t v = (uint32_t)f->gregs[r];
    f->gregs[r] = a16 ? (v & 0xFFFF0000u) | ((v + (uint32_t)d) & 0xFFFF) : v + (uint32_t)d;
}

template <int K, int S> static inline void str_one(NcFrame *f, const Op *o, int d, bool a16)
{
    const uint32_t m = a16 ? 0xFFFFu : 0xFFFFFFFFu;
    const uint32_t si = ((uint32_t)f->gregs[NC_ESI] & m) + ((o->b.flags & OPND_FS) ? f->fs_base : 0);
    const uint32_t di = (uint32_t)f->gregs[NC_EDI] & m;
    switch (K) {
    case ST_MOVS:
        mwr<S>(di, mrd<S>(si));
        index_add(f, NC_ESI, d, a16);
        index_add(f, NC_EDI, d, a16);
        break;
    case ST_CMPS: {
        const uint32_t x = mrd<S>(si), y = mrd<S>(di);
        index_add(f, NC_ESI, d, a16);
        index_add(f, NC_EDI, d, a16);
        cc(f, NC_CC_SUB | SZ<S>, (x - y) & MASK<S>, x, y);
        break;
    }
    case ST_SCAS: {
        const uint32_t x = greg<S>(f, NC_EAX), y = mrd<S>(di);
        index_add(f, NC_EDI, d, a16);
        cc(f, NC_CC_SUB | SZ<S>, (x - y) & MASK<S>, x, y);
        break;
    }
    case ST_LODS: {
        const uint32_t v = mrd<S>(si);
        index_add(f, NC_ESI, d, a16);
        sreg<S>(f, NC_EAX, v);
        break;
    }
    default:
        mwr<S>(di, greg<S>(f, NC_EAX));
        index_add(f, NC_EDI, d, a16);
        break;
    }
}

template <int K, int S> static bool str(NcFrame *f, const Op *o)
{
    const int d = (f->eflags & NC_FL_DF) ? -S : S;
    const bool a16 = o->asize == 2;
    if (!o->rep) {
        str_one<K, S>(f, o, d, a16);
        return true;
    }
    const uint32_t m = a16 ? 0xFFFFu : 0xFFFFFFFFu;
    for (;;) {
        const uint32_t c = (uint32_t)f->gregs[NC_ECX] & m;
        if (!c) {
            break;
        }
        str_one<K, S>(f, o, d, a16);
        f->gregs[NC_ECX] = ((uint32_t)f->gregs[NC_ECX] & ~m) | ((c - 1) & m);
        if (K == ST_CMPS || K == ST_SCAS) {
            const bool zf = f->cc_dst == 0;
            if (o->rep == 1 ? !zf : zf) {
                break;
            }
        }
    }
    return true;
}

/* ------------------------------------------------------------------- BCD */

static uint32_t szp8(uint32_t v)
{
    return szp<1>(v);
}

/* DAA DAS AAA AAS AAM AAD SALC (aux) */
static bool bcd(NcFrame *f, const Op *o)
{
    const uint32_t fl = nc_cc_flags(f);
    const bool cf = fl & NC_FL_CF, af = fl & NC_FL_AF;
    const uint32_t eax = (uint32_t)f->gregs[NC_EAX];
    uint8_t al = (uint8_t)eax, ah = (uint8_t)(eax >> 8);
    switch (o->aux) {
    case 0:
    case 1: {
        const bool add = o->aux == 0;
        const uint8_t old_al = al;
        bool ncf = false, naf = false;
        if ((al & 0x0F) > 9 || af) {
            ncf = cf || (add ? al > 0xF9 : al < 6);
            al = add ? (uint8_t)(al + 6) : (uint8_t)(al - 6);
            naf = true;
        }
        if (old_al > 0x99 || cf) {
            al = add ? (uint8_t)(al + 0x60) : (uint8_t)(al - 0x60);
            ncf = true;
        } else if (add) {
            ncf = false;
        }
        f->gregs[NC_EAX] = (eax & 0xFFFFFF00u) | al;
        nc_cc_set(f, NC_FL_ARITH & ~NC_FL_OF, (ncf ? NC_FL_CF : 0) | (naf ? NC_FL_AF : 0) | szp8(al));
        break;
    }
    case 2:
    case 3: {
        uint16_t ax = (uint16_t)eax;
        const bool adjust = (al & 0x0F) > 9 || af;
        if (adjust) {
            ax = o->aux == 2 ? (uint16_t)(ax + 0x106) : (uint16_t)(ax - 6 - 0x100);
        }
        ax &= 0xFF0F;
        f->gregs[NC_EAX] = (eax & 0xFFFF0000u) | ax;
        nc_cc_set(f, NC_FL_CF | NC_FL_AF, adjust ? NC_FL_CF | NC_FL_AF : 0);
        break;
    }
    case 4: {
        const uint8_t base = (uint8_t)o->a.disp;
        if (!base) {
            return sysop(f, NC_SYSOP_OTHER, o->len); /* the divide error: the core's (D4 00) */
        }
        ah = al / base;
        al = al % base;
        f->gregs[NC_EAX] = (eax & 0xFFFF0000u) | (uint32_t)ah << 8 | al;
        nc_cc_set(f, NC_FL_ARITH, szp8(al));
        break;
    }
    case 5: {
        al = (uint8_t)(al + ah * (uint8_t)o->a.disp);
        f->gregs[NC_EAX] = (eax & 0xFFFF0000u) | al;
        nc_cc_set(f, NC_FL_ARITH, szp8(al));
        break;
    }
    default:
        f->gregs[NC_EAX] = (eax & 0xFFFFFF00u) | (cf ? 0xFF : 0);
        break;
    }
    return true;
}

/* ---------------------------------------------------------------- system */

static bool sys(NcFrame *f, const Op *o)
{
    return sysop(f, (enum NcSysOp)o->aux, o->len);
}

static bool hlt(NcFrame *f, const Op *o)
{
    return halt(f);
}

static bool into(NcFrame *f, const Op *o)
{
    return (nc_cc_flags(f) & NC_FL_OF) ? sysop(f, NC_SYSOP_INTO, o->len) : true;
}

template <int S> static bool bound(NcFrame *f, const Op *o)
{
    const uint32_t a = ea(f, o->b);
    const int32_t lo = sx<S>(mrd<S>(a)), hi = sx<S>(mrd<S>(a + S)), idx = sx<S>(greg<S>(f, o->a));
    return idx < lo || idx > hi ? sysop(f, NC_SYSOP_OTHER, o->len) : true;
}

static bool rdtsc(NcFrame *f, const Op *o)
{
    const uint64_t t = nc_frame_rdtsc(f);
    f->gregs[NC_EAX] = (uint32_t)t;
    f->gregs[NC_EDX] = (uint32_t)(t >> 32);
    return true;
}

/* SIDT (aux 1) / SGDT (aux 0): the core's values */
static bool store_table(NcFrame *f, const Op *o)
{
    uint16_t limit;
    uint32_t base;
    table_regs(f, o->aux != 0, &limit, &base);
    const uint32_t a = ea(f, o->a);
    nc_imem_wr16(a, limit);
    nc_imem_wr32(a + 2, base);
    return true;
}

/* MOV r/m, sreg and SMSW: a fixed value (aux) */
static bool store_fixed(NcFrame *f, const Op *o)
{
    if (o->a.kind == K_MEM) {
        nc_imem_wr16(ea(f, o->a), o->aux);
    } else {
        f->gregs[o->a.reg] = o->aux;
    }
    return true;
}

/* LDS / LES: the offset (the segment stays flat) */
template <int S> static bool lptr(NcFrame *f, const Op *o)
{
    sreg<S>(f, o->a, mrd<S>(ea(f, o->b)));
    return true;
}

static uint16_t selector(ZydisRegister s)
{
    switch (s) {
    case ZYDIS_REGISTER_CS: return 0x08;
    case ZYDIS_REGISTER_FS: return 0x28;
    case ZYDIS_REGISTER_GS: return 0;
    default: return 0x10;
    }
}

static unsigned cond_of(const ZydisDecodedInstruction &in)
{
    return in.opcode & 15; /* 7x, 0F 8x, 0F 9x, 0F 4x alike */
}

static void set_sys(Op &op, enum NcSysOp s)
{
    op.fn = sys;
    op.aux = (uint16_t)s;
    op.end = 1;
}

} // namespace

bool decode_int(const ZydisDecodedInstruction &in, const ZydisDecodedOperand *ops, Op &op)
{
    const unsigned s = op.osize;
    const uint32_t next = op.eip + in.length;
    const unsigned nvis = in.operand_count_visible;
    auto seg_class = [&](unsigned i) {
        return i < nvis && ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
               ZydisRegisterGetClass(ops[i].reg.value) == ZYDIS_REGCLASS_SEGMENT;
    };
    auto two = [&]() { return nvis >= 2 && opnd(ops[0], op.a) && opnd(ops[1], op.b); };
    auto one = [&]() { return nvis >= 1 && opnd(ops[0], op.a); };
    switch (in.mnemonic) {
    case ZYDIS_MNEMONIC_ADD: op.fn = BY_SIZE(s, alu, A_ADD); return two();
    case ZYDIS_MNEMONIC_OR: op.fn = BY_SIZE(s, alu, A_OR); return two();
    case ZYDIS_MNEMONIC_ADC: op.fn = BY_SIZE(s, alu, A_ADC); return two();
    case ZYDIS_MNEMONIC_SBB: op.fn = BY_SIZE(s, alu, A_SBB); return two();
    case ZYDIS_MNEMONIC_AND: op.fn = BY_SIZE(s, alu, A_AND); return two();
    case ZYDIS_MNEMONIC_SUB: op.fn = BY_SIZE(s, alu, A_SUB); return two();
    case ZYDIS_MNEMONIC_XOR: op.fn = BY_SIZE(s, alu, A_XOR); return two();
    case ZYDIS_MNEMONIC_CMP: op.fn = BY_SIZE(s, alu, A_CMP); return two();
    case ZYDIS_MNEMONIC_TEST: op.fn = BY_SIZE(s, alu, A_TEST); return two();
    case ZYDIS_MNEMONIC_INC: op.fn = BY_SIZE(s, incdec, 0); return one();
    case ZYDIS_MNEMONIC_DEC: op.fn = BY_SIZE(s, incdec, 1); return one();
    case ZYDIS_MNEMONIC_NEG: op.fn = BY_SIZE0(s, neg); return one();
    case ZYDIS_MNEMONIC_NOT: op.fn = BY_SIZE0(s, not_); return one();
    case ZYDIS_MNEMONIC_MUL: op.fn = BY_SIZE(s, mul1, 0); return one();
    case ZYDIS_MNEMONIC_DIV: op.fn = BY_SIZE(s, div1, 0); return one();
    case ZYDIS_MNEMONIC_IDIV: op.fn = BY_SIZE(s, div1, 1); return one();
    case ZYDIS_MNEMONIC_IMUL:
        if (nvis == 1) {
            op.fn = BY_SIZE(s, mul1, 1);
            return one();
        }
        op.fn = BY_SIZE_WD(s, imul2);
        return two() && (nvis < 3 || opnd(ops[2], op.c));
    case ZYDIS_MNEMONIC_ROL: case ZYDIS_MNEMONIC_ROR: case ZYDIS_MNEMONIC_RCL: case ZYDIS_MNEMONIC_RCR:
    case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR: {
        switch (in.mnemonic) {
        case ZYDIS_MNEMONIC_ROL: op.fn = BY_SIZE(s, shift, SH_ROL); break;
        case ZYDIS_MNEMONIC_ROR: op.fn = BY_SIZE(s, shift, SH_ROR); break;
        case ZYDIS_MNEMONIC_RCL: op.fn = BY_SIZE(s, shift, SH_RCL); break;
        case ZYDIS_MNEMONIC_RCR: op.fn = BY_SIZE(s, shift, SH_RCR); break;
        case ZYDIS_MNEMONIC_SHL: op.fn = BY_SIZE(s, shift, SH_SHL); break;
        case ZYDIS_MNEMONIC_SHR: op.fn = BY_SIZE(s, shift, SH_SHR); break;
        default: op.fn = BY_SIZE(s, shift, SH_SAR); break;
        }
        if (!one()) {
            return false;
        }
        /* the count: CL, an immediate, or 1 (D0-D3 /r: its operand may be hidden) */
        return in.operand_count < 2 || ops[1].type == ZYDIS_OPERAND_TYPE_UNUSED || opnd(ops[1], op.b);
    }
    case ZYDIS_MNEMONIC_SHLD: op.fn = BY_SIZE_WD1(s, shiftd, 0); return two() && nvis >= 3 && opnd(ops[2], op.c);
    case ZYDIS_MNEMONIC_SHRD: op.fn = BY_SIZE_WD1(s, shiftd, 1); return two() && nvis >= 3 && opnd(ops[2], op.c);
    case ZYDIS_MNEMONIC_BT: op.fn = BY_SIZE_WD1(s, bt, BT_TEST); return two();
    case ZYDIS_MNEMONIC_BTS: op.fn = BY_SIZE_WD1(s, bt, BT_SET); return two();
    case ZYDIS_MNEMONIC_BTR: op.fn = BY_SIZE_WD1(s, bt, BT_RESET); return two();
    case ZYDIS_MNEMONIC_BTC: op.fn = BY_SIZE_WD1(s, bt, BT_COMPLEMENT); return two();
    case ZYDIS_MNEMONIC_BSF: op.fn = BY_SIZE_WD1(s, bsf, 0); return two();
    case ZYDIS_MNEMONIC_BSR: op.fn = BY_SIZE_WD1(s, bsf, 1); return two();
    case ZYDIS_MNEMONIC_SETB: case ZYDIS_MNEMONIC_SETBE: case ZYDIS_MNEMONIC_SETL: case ZYDIS_MNEMONIC_SETLE:
    case ZYDIS_MNEMONIC_SETNB: case ZYDIS_MNEMONIC_SETNBE: case ZYDIS_MNEMONIC_SETNL: case ZYDIS_MNEMONIC_SETNLE:
    case ZYDIS_MNEMONIC_SETNO: case ZYDIS_MNEMONIC_SETNP: case ZYDIS_MNEMONIC_SETNS: case ZYDIS_MNEMONIC_SETNZ:
    case ZYDIS_MNEMONIC_SETO: case ZYDIS_MNEMONIC_SETP: case ZYDIS_MNEMONIC_SETS: case ZYDIS_MNEMONIC_SETZ:
        op.fn = setcc<1>;
        op.aux = (uint16_t)cond_of(in);
        return one();
    case ZYDIS_MNEMONIC_CMOVB: case ZYDIS_MNEMONIC_CMOVBE: case ZYDIS_MNEMONIC_CMOVL: case ZYDIS_MNEMONIC_CMOVLE:
    case ZYDIS_MNEMONIC_CMOVNB: case ZYDIS_MNEMONIC_CMOVNBE: case ZYDIS_MNEMONIC_CMOVNL: case ZYDIS_MNEMONIC_CMOVNLE:
    case ZYDIS_MNEMONIC_CMOVNO: case ZYDIS_MNEMONIC_CMOVNP: case ZYDIS_MNEMONIC_CMOVNS: case ZYDIS_MNEMONIC_CMOVNZ:
    case ZYDIS_MNEMONIC_CMOVO: case ZYDIS_MNEMONIC_CMOVP: case ZYDIS_MNEMONIC_CMOVS: case ZYDIS_MNEMONIC_CMOVZ:
        op.fn = BY_SIZE_WD(s, cmov);
        op.aux = (uint16_t)cond_of(in);
        return two();

    case ZYDIS_MNEMONIC_MOV:
        for (unsigned i = 0; i < nvis; i++) {
            if (ops[i].type != ZYDIS_OPERAND_TYPE_REGISTER) {
                continue;
            }
            const ZydisRegisterClass c = ZydisRegisterGetClass(ops[i].reg.value);
            if (c == ZYDIS_REGCLASS_CONTROL) {
                set_sys(op, NC_SYSOP_MOVCR);
                return true;
            }
            if (c == ZYDIS_REGCLASS_DEBUG) {
                set_sys(op, NC_SYSOP_MOVDR);
                return true;
            }
        }
        if (seg_class(0)) {
            op.fn = nop; /* a segment load: the flat model's selectors stay */
            return true;
        }
        if (seg_class(1)) {
            op.fn = store_fixed;
            op.aux = selector(ops[1].reg.value);
            return opnd(ops[0], op.a);
        }
        op.fn = BY_SIZE0(s, mov);
        return two();
    case ZYDIS_MNEMONIC_MOVZX:
    case ZYDIS_MNEMONIC_MOVSX: {
        if (!two()) {
            return false;
        }
        const bool sx = in.mnemonic == ZYDIS_MNEMONIC_MOVSX;
        if (op.b.size == 1) {
            op.fn = s == 2 ? (sx ? movx<1, 1, 2> : movx<0, 1, 2>) : (sx ? movx<1, 1, 4> : movx<0, 1, 4>);
        } else {
            op.fn = s == 2 ? movx<0, 2, 2> : (sx ? movx<1, 2, 4> : movx<0, 2, 4>);
        }
        return true;
    }
    case ZYDIS_MNEMONIC_LEA:
        if (!two()) {
            return false;
        }
        op.b.flags &= (uint8_t)~OPND_FS; /* an address: no segment's base */
        op.fn = BY_SIZE_WD(s, lea);
        return true;
    case ZYDIS_MNEMONIC_XCHG: op.fn = BY_SIZE0(s, xchg); return two();
    case ZYDIS_MNEMONIC_XADD: op.fn = BY_SIZE0(s, xadd); return two();
    case ZYDIS_MNEMONIC_CMPXCHG: op.fn = BY_SIZE0(s, cmpxchg); return two();
    case ZYDIS_MNEMONIC_CMPXCHG8B: op.fn = cmpxchg8b; return one();
    case ZYDIS_MNEMONIC_BSWAP: op.fn = bswap; return one() && op.a.size == 4;
    case ZYDIS_MNEMONIC_CBW: case ZYDIS_MNEMONIC_CWDE:
        op.fn = BY_SIZE_WD(s, cwd);
        op.aux = 0;
        return true;
    case ZYDIS_MNEMONIC_CWD: case ZYDIS_MNEMONIC_CDQ:
        op.fn = BY_SIZE_WD(s, cwd);
        op.aux = 1;
        return true;
    case ZYDIS_MNEMONIC_XLAT:
        op.fn = xlat;
        op.a.flags = 0;
        for (unsigned i = 0; i < in.operand_count; i++) {
            if (ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY && ops[i].mem.segment == ZYDIS_REGISTER_FS) {
                op.a.flags = OPND_FS;
            }
        }
        return in.address_width == 32;
    case ZYDIS_MNEMONIC_LAHF: op.fn = lahf; return true;
    case ZYDIS_MNEMONIC_SAHF: op.fn = sahf; return true;
    case ZYDIS_MNEMONIC_CLC: op.fn = flagop; op.aux = 0; return true;
    case ZYDIS_MNEMONIC_STC: op.fn = flagop; op.aux = 1; return true;
    case ZYDIS_MNEMONIC_CMC: op.fn = flagop; op.aux = 2; return true;
    case ZYDIS_MNEMONIC_CLD: op.fn = flagop; op.aux = 3; return true;
    case ZYDIS_MNEMONIC_STD: op.fn = flagop; op.aux = 4; return true;
    case ZYDIS_MNEMONIC_NOP: case ZYDIS_MNEMONIC_PAUSE: case ZYDIS_MNEMONIC_PREFETCHNTA:
    case ZYDIS_MNEMONIC_PREFETCHT0: case ZYDIS_MNEMONIC_PREFETCHT1: case ZYDIS_MNEMONIC_PREFETCHT2:
    case ZYDIS_MNEMONIC_SFENCE:
        op.fn = nop;
        return true;

    /* ---- the stack ---- */
    case ZYDIS_MNEMONIC_PUSH:
        if (seg_class(0)) {
            op.fn = push_sel;
            op.aux = selector(ops[0].reg.value);
            return true;
        }
        op.fn = BY_SIZE_WD(s, push);
        return one();
    case ZYDIS_MNEMONIC_POP:
        if (seg_class(0)) {
            op.fn = pop_sel;
            return true;
        }
        op.fn = BY_SIZE_WD(s, pop);
        return one();
    case ZYDIS_MNEMONIC_PUSHAD: op.fn = pusha<4>; return true;
    case ZYDIS_MNEMONIC_POPAD: op.fn = popa<4>; return true;
    case ZYDIS_MNEMONIC_PUSHA: op.fn = pusha<2>; return true;
    case ZYDIS_MNEMONIC_POPA: op.fn = popa<2>; return true;
    case ZYDIS_MNEMONIC_PUSHFD: op.fn = pushf<4>; return true;
    case ZYDIS_MNEMONIC_POPFD: op.fn = popf<4>; return true;
    case ZYDIS_MNEMONIC_PUSHF: op.fn = pushf<2>; return true;
    case ZYDIS_MNEMONIC_POPF: op.fn = popf<2>; return true;
    case ZYDIS_MNEMONIC_ENTER: op.fn = enter; return s == 4 && two();
    case ZYDIS_MNEMONIC_LEAVE: op.fn = BY_SIZE_WD(s, leave); return true;

    /* ---- control flow ---- */
    case ZYDIS_MNEMONIC_JMP:
        op.end = 1;
        if (in.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR) {
            set_sys(op, NC_SYSOP_OTHER);
            return true;
        }
        if (ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            op.fn = jmp_rel;
            op.imm = next + (uint32_t)ops[0].imm.value.s;
            if (s == 2) {
                op.imm &= 0xFFFF;
            }
            return true;
        }
        op.fn = BY_SIZE_WD(s, jmp_ind);
        return one();
    case ZYDIS_MNEMONIC_CALL:
        op.end = 1;
        if (in.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR || s != 4) {
            set_sys(op, NC_SYSOP_OTHER);
            return true;
        }
        if (ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            op.fn = call_rel;
            op.imm = next + (uint32_t)ops[0].imm.value.s;
            return true;
        }
        op.fn = call_ind<4>;
        return one();
    case ZYDIS_MNEMONIC_RET:
        op.end = 1;
        if (in.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR) {
            set_sys(op, NC_SYSOP_OTHER);
            return true;
        }
        op.fn = BY_SIZE_WD(s, ret);
        op.imm = nvis && ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? (uint16_t)ops[0].imm.value.u : 0;
        return true;
    case ZYDIS_MNEMONIC_JB: case ZYDIS_MNEMONIC_JBE: case ZYDIS_MNEMONIC_JL: case ZYDIS_MNEMONIC_JLE:
    case ZYDIS_MNEMONIC_JNB: case ZYDIS_MNEMONIC_JNBE: case ZYDIS_MNEMONIC_JNL: case ZYDIS_MNEMONIC_JNLE:
    case ZYDIS_MNEMONIC_JNO: case ZYDIS_MNEMONIC_JNP: case ZYDIS_MNEMONIC_JNS: case ZYDIS_MNEMONIC_JNZ:
    case ZYDIS_MNEMONIC_JO: case ZYDIS_MNEMONIC_JP: case ZYDIS_MNEMONIC_JS: case ZYDIS_MNEMONIC_JZ:
        op.end = 1;
        op.fn = jcc;
        op.aux = (uint16_t)cond_of(in);
        op.imm = next + (uint32_t)ops[0].imm.value.s;
        return true;
    case ZYDIS_MNEMONIC_JECXZ: case ZYDIS_MNEMONIC_JCXZ: case ZYDIS_MNEMONIC_LOOP: case ZYDIS_MNEMONIC_LOOPE:
    case ZYDIS_MNEMONIC_LOOPNE:
        op.end = 1;
        op.fn = loop;
        op.aux = in.mnemonic == ZYDIS_MNEMONIC_LOOP ? 1 : in.mnemonic == ZYDIS_MNEMONIC_LOOPE ? 2
               : in.mnemonic == ZYDIS_MNEMONIC_LOOPNE ? 3 : 0;
        op.asize = (uint8_t)(in.address_width / 8);
        op.imm = next + (uint32_t)ops[0].imm.value.s;
        return true;

    /* ---- strings ---- */
    case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_MOVSD:
    case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_CMPSD:
    case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD:
    case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD:
    case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_STOSD: {
        if (in.mnemonic == ZYDIS_MNEMONIC_MOVSD && in.operand_count_visible == 2 &&
            ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            return false; /* SSE2's MOVSD */
        }
        int k;
        switch (in.mnemonic) {
        case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_MOVSD: k = ST_MOVS; break;
        case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_CMPSD: k = ST_CMPS; break;
        case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD: k = ST_SCAS; break;
        case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD: k = ST_LODS; break;
        default: k = ST_STOS; break;
        }
        switch (k) {
        case ST_MOVS: op.fn = BY_SIZE(s, str, ST_MOVS); break;
        case ST_CMPS: op.fn = BY_SIZE(s, str, ST_CMPS); break;
        case ST_SCAS: op.fn = BY_SIZE(s, str, ST_SCAS); break;
        case ST_LODS: op.fn = BY_SIZE(s, str, ST_LODS); break;
        default: op.fn = BY_SIZE(s, str, ST_STOS); break;
        }
        op.asize = (uint8_t)(in.address_width / 8);
        op.rep = (in.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE)) ? 1
               : (in.attributes & ZYDIS_ATTRIB_HAS_REPNE) ? 2 : 0;
        if (k != ST_CMPS && k != ST_SCAS && op.rep) {
            op.rep = 1;
        }
        /* the source's segment (ESI's): FS adds its base */
        for (unsigned i = 0; i < in.operand_count; i++) {
            const ZydisDecodedOperand &z = ops[i];
            if (z.type == ZYDIS_OPERAND_TYPE_MEMORY && z.mem.segment == ZYDIS_REGISTER_FS &&
                (z.mem.base == ZYDIS_REGISTER_ESI || z.mem.base == ZYDIS_REGISTER_SI)) {
                op.b.flags = OPND_FS;
            }
        }
        return true;
    }

    /* ---- BCD ---- */
    case ZYDIS_MNEMONIC_DAA: op.fn = bcd; op.aux = 0; return true;
    case ZYDIS_MNEMONIC_DAS: op.fn = bcd; op.aux = 1; return true;
    case ZYDIS_MNEMONIC_AAA: op.fn = bcd; op.aux = 2; return true;
    case ZYDIS_MNEMONIC_AAS: op.fn = bcd; op.aux = 3; return true;
    case ZYDIS_MNEMONIC_AAM: op.fn = bcd; op.aux = 4; return one();
    case ZYDIS_MNEMONIC_AAD: op.fn = bcd; op.aux = 5; return one();
    case ZYDIS_MNEMONIC_SALC: op.fn = bcd; op.aux = 6; return true;

    /* ---- system ---- */
    case ZYDIS_MNEMONIC_HLT: op.fn = hlt; op.end = 1; return true;
    case ZYDIS_MNEMONIC_CLI: set_sys(op, NC_SYSOP_CLI); return true;
    case ZYDIS_MNEMONIC_STI: set_sys(op, NC_SYSOP_STI); return true;
    case ZYDIS_MNEMONIC_IN: set_sys(op, NC_SYSOP_IN); return true;
    case ZYDIS_MNEMONIC_OUT: set_sys(op, NC_SYSOP_OUT); return true;
    case ZYDIS_MNEMONIC_INSB: case ZYDIS_MNEMONIC_INSW: case ZYDIS_MNEMONIC_INSD:
        set_sys(op, NC_SYSOP_INS);
        return true;
    case ZYDIS_MNEMONIC_OUTSB: case ZYDIS_MNEMONIC_OUTSW: case ZYDIS_MNEMONIC_OUTSD:
        set_sys(op, NC_SYSOP_OUTS);
        return true;
    case ZYDIS_MNEMONIC_INT: set_sys(op, NC_SYSOP_INT); return true;
    case ZYDIS_MNEMONIC_INT3: set_sys(op, NC_SYSOP_INT3); return true;
    case ZYDIS_MNEMONIC_INT1: set_sys(op, NC_SYSOP_INT1); return true;
    case ZYDIS_MNEMONIC_INTO: op.fn = into; return true;
    case ZYDIS_MNEMONIC_UD0: case ZYDIS_MNEMONIC_UD1: case ZYDIS_MNEMONIC_UD2:
        set_sys(op, NC_SYSOP_UD2);
        return true;
    case ZYDIS_MNEMONIC_RDMSR: set_sys(op, NC_SYSOP_RDMSR); return true;
    case ZYDIS_MNEMONIC_WRMSR: set_sys(op, NC_SYSOP_WRMSR); return true;
    case ZYDIS_MNEMONIC_RDPMC: set_sys(op, NC_SYSOP_RDPMC); return true;
    case ZYDIS_MNEMONIC_WBINVD: set_sys(op, NC_SYSOP_WBINVD); return true;
    case ZYDIS_MNEMONIC_INVD: set_sys(op, NC_SYSOP_INVD); return true;
    case ZYDIS_MNEMONIC_INVLPG: set_sys(op, NC_SYSOP_INVLPG); return true;
    case ZYDIS_MNEMONIC_CLTS: set_sys(op, NC_SYSOP_CLTS); return true;
    case ZYDIS_MNEMONIC_LGDT: set_sys(op, NC_SYSOP_LGDT); return true;
    case ZYDIS_MNEMONIC_LIDT: set_sys(op, NC_SYSOP_LIDT); return true;
    case ZYDIS_MNEMONIC_LLDT: set_sys(op, NC_SYSOP_LLDT); return true;
    case ZYDIS_MNEMONIC_LTR: set_sys(op, NC_SYSOP_LTR); return true;
    case ZYDIS_MNEMONIC_LMSW: set_sys(op, NC_SYSOP_LMSW); return true;
    case ZYDIS_MNEMONIC_CPUID: set_sys(op, NC_SYSOP_CPUID); return true;
    case ZYDIS_MNEMONIC_IRETD: case ZYDIS_MNEMONIC_IRET: case ZYDIS_MNEMONIC_SYSENTER:
    case ZYDIS_MNEMONIC_SYSEXIT: case ZYDIS_MNEMONIC_LFS: case ZYDIS_MNEMONIC_LGS: case ZYDIS_MNEMONIC_LSS:
    case ZYDIS_MNEMONIC_STR: case ZYDIS_MNEMONIC_SLDT: case ZYDIS_MNEMONIC_LAR: case ZYDIS_MNEMONIC_LSL:
    case ZYDIS_MNEMONIC_VERR: case ZYDIS_MNEMONIC_VERW: case ZYDIS_MNEMONIC_ARPL:
        set_sys(op, NC_SYSOP_OTHER);
        return true;
    case ZYDIS_MNEMONIC_RDTSC: op.fn = rdtsc; return true;
    case ZYDIS_MNEMONIC_SIDT: op.fn = store_table; op.aux = 1; return one();
    case ZYDIS_MNEMONIC_SGDT: op.fn = store_table; op.aux = 0; return one();
    case ZYDIS_MNEMONIC_SMSW: op.fn = store_fixed; op.aux = 0x3B; return one();
    case ZYDIS_MNEMONIC_LDS: case ZYDIS_MNEMONIC_LES: op.fn = BY_SIZE_WD(s, lptr); return two();
    case ZYDIS_MNEMONIC_BOUND: op.fn = BY_SIZE_WD(s, bound); return two();
    default:
        return false;
    }
}

} // namespace interp
