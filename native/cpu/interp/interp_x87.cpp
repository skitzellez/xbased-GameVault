/*
 * xbased native core — the interpreter's x87 instructions.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * In double precision (cpu_common.h), rounded to single where the control
 * word's precision field asks for it, in the rounding mode it selects.
 * Exceptions are taken as masked (the default response): the status word
 * gets IE, ZE, PE and SF, and C1 as the processor sets it (PE and C1's
 * rounding direction exact for the basic arithmetic, the conversions and
 * the square root; the transcendental functions always inexact), DE for a
 * denormal single or double loaded, OE for a result past a double's range
 * (an 80-bit register's exponent has room for more: there it overflows
 * only when stored). Underflow isn't reported.
 */
#include "native/cpu/interp/interp_impl.h"

#include <cfenv>
#include <cmath>
#include <utility>

#pragma STDC FENV_ACCESS ON

namespace interp {
namespace {

constexpr uint64_t INDEFINITE = 0xFFF8000000000000ull;
constexpr uint16_t FSW_DE = 0x02, FSW_OE = 0x08, FSW_UE = 0x10, FSW_PE = 0x20;

static inline double bits_d(uint64_t b)
{
    double d;
    memcpy(&d, &b, 8);
    return d;
}

static inline uint64_t d_bits(double d)
{
    uint64_t b;
    memcpy(&b, &d, 8);
    return b;
}

static inline bool is_snan(double d)
{
    const uint64_t b = d_bits(d);
    return (b & 0x7FF0000000000000ull) == 0x7FF0000000000000ull && (b & 0x000FFFFFFFFFFFFFull) &&
           !(b & 0x0008000000000000ull);
}

static inline double quiet(double d)
{
    return bits_d(d_bits(d) | 0x0008000000000000ull);
}

/* The guest's rounding mode while an instruction computes (round to
 * nearest is the host's own: nothing to set). Never around a guest
 * access: a fault leaves through a longjmp. */
struct Round {
    int old = -1;
    explicit Round(unsigned rc)
    {
        static const int modes[4] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
        if (rc & 3) {
            old = fegetround();
            fesetround(modes[rc & 3]);
        }
    }
    ~Round()
    {
        if (old >= 0) {
            fesetround(old);
        }
    }
};

static inline unsigned rc_of(const NcFrame *f)
{
    return (f->fcw >> 10) & 3;
}

static inline unsigned phys(const NcFrame *f, unsigned i)
{
    return (f->top + i) & 7;
}

static inline bool empty(const NcFrame *f, unsigned i)
{
    return !(f->ftw & (1u << phys(f, i)));
}

/* ST(i)'s value; an empty one is a stack underflow: IE and SF, the indefinite */
static inline double st(NcFrame *f, unsigned i)
{
    const unsigned p = phys(f, i);
    if (!(f->ftw & (1u << p))) {
        f->fsw = (uint16_t)((f->fsw & ~NC_FSW_C1) | NC_FSW_IE | NC_FSW_SF);
        return bits_d(INDEFINITE);
    }
    if (f->mmx & (1u << p)) {
        uint8_t b[10];
        memcpy(b, &f->st[p].m, 8);
        b[8] = b[9] = 0xFF;
        return nc_f80_to_double(b);
    }
    return f->st[p].f;
}

static inline void set_st(NcFrame *f, unsigned i, double v)
{
    const unsigned p = phys(f, i);
    f->st[p].f = v;
    f->mmx &= (uint8_t)~(1u << p);
    f->ftw |= (uint8_t)(1u << p);
}

static inline void push(NcFrame *f, double v)
{
    f->top = (f->top - 1) & 7;
    if (f->ftw & (1u << f->top)) {
        /* a stack overflow: the indefinite in its place */
        f->fsw |= NC_FSW_IE | NC_FSW_SF | NC_FSW_C1;
        v = bits_d(INDEFINITE);
    }
    set_st(f, 0, v);
}

static inline void pop(NcFrame *f)
{
    f->ftw &= (uint8_t)~(1u << f->top);
    f->top = (f->top + 1) & 7;
}

static inline void cc_clear(NcFrame *f)
{
    f->fsw &= (uint16_t)~NC_FSW_C1;
}

/* PE, and C1 when the rounding went up in magnitude: err is the exact
 * result less the rounded one (its sign is enough) */
static inline void inexact(NcFrame *f, double r, double err)
{
    if (err != 0) {
        f->fsw |= FSW_PE;
        if (std::signbit(err) != std::signbit(r)) {
            f->fsw |= NC_FSW_C1;
        }
    }
}

/* The precision control's rounding (to single), err the error so far */
static inline double precision(NcFrame *f, double r, double err)
{
    if (((f->fcw >> 8) & 3) == 0 && std::isfinite(r)) {
        const double s = (double)(float)r;
        if (s != r) {
            err = r - s;
            r = s;
        }
    }
    inexact(f, r, err);
    return r;
}

/* NaN operands: the result's NaN, quieted (an SNaN is invalid) */
static inline bool nan_in(NcFrame *f, double x, double y, double &r)
{
    const bool nx = std::isnan(x), ny = std::isnan(y);
    if (!nx && !ny) {
        return false;
    }
    if (is_snan(x) || is_snan(y)) {
        f->fsw |= NC_FSW_IE;
    }
    if (nx && ny) {
        /* a QNaN before an SNaN; of two alike, the larger significand (equal: the positive one) */
        const uint64_t mx = d_bits(x) & 0x000FFFFFFFFFFFFFull, my = d_bits(y) & 0x000FFFFFFFFFFFFFull;
        r = quiet(mx > my ? x : my > mx ? y : std::signbit(x) ? y : x);
    } else {
        r = quiet(nx ? x : y);
    }
    return true;
}

/* an invalid operation's result: the indefinite, IE */
static inline double invalid(NcFrame *f)
{
    f->fsw |= NC_FSW_IE;
    return bits_d(INDEFINITE);
}

enum { AR_ADD, AR_MUL, AR_SUB, AR_SUBR, AR_DIV, AR_DIVR };

static double arith(NcFrame *f, int k, double x, double y)
{
    double r;
    if (nan_in(f, x, y, r)) {
        return r;
    }
    if (k == AR_SUBR || k == AR_DIVR) {
        std::swap(x, y);
        k = k == AR_SUBR ? AR_SUB : AR_DIV;
    }
    Round g(rc_of(f));
    double err = 0;
    switch (k) {
    case AR_ADD:
    case AR_SUB: {
        const double b = k == AR_ADD ? y : -y;
        r = x + b;
        if (std::isfinite(r)) {
            /* two-sum: the exact error */
            const double bb = r - x;
            err = (x - (r - bb)) + (b - bb);
        }
        break;
    }
    case AR_MUL:
        r = x * y;
        if (std::isfinite(r)) {
            /* (a result under the normal range: scaled up, its error stays exact) */
            err = std::fabs(r) < 0x1p-960 ? std::fma(std::ldexp(x, 256), y, -std::ldexp(r, 256)) : std::fma(x, y, -r);
        }
        break;
    default:
        if (y == 0 && x != 0 && !std::isinf(x)) {
            f->fsw |= NC_FSW_ZE;
        }
        r = x / y;
        if (std::isfinite(r) && y != 0 && !std::isinf(y)) {
            /* the remainder's sign over the divisor's: the error's */
            err = std::fma(-r, y, x);
            if (std::signbit(y)) {
                err = -err;
            }
        }
        break;
    }
    if (std::isnan(r)) {
        return invalid(f);
    }
    if (std::isinf(r) && !(f->fsw & NC_FSW_ZE) && std::isfinite(x) && std::isfinite(y)) {
        f->fsw |= FSW_OE | FSW_PE; /* past a double's range (not an 80-bit register's) */
    }
    return precision(f, r, err);
}

/* ------------------------------------------------------------- operands */

enum { SRC_ST, SRC_F32, SRC_F64, SRC_I16, SRC_I32, SRC_I64, SRC_F80 };
enum : uint32_t { F_POP = 0x100, F_POP2 = 0x200, F_UNORDERED = 0x400, F_TST = 0x800 };

static void rd80(uint32_t a, uint8_t *b)
{
    const uint64_t m = nc_imem_rd64(a);
    const uint16_t se = nc_imem_rd16(a + 8);
    memcpy(b, &m, 8);
    memcpy(b + 8, &se, 2);
}

static void wr80(uint32_t a, const uint8_t *b)
{
    uint64_t m;
    uint16_t se;
    memcpy(&m, b, 8);
    memcpy(&se, b + 8, 2);
    nc_imem_wr64(a, m);
    nc_imem_wr16(a + 8, se);
}

/* a memory operand's value: a load's (an SNaN quieted, IE), or an
 * operation's source (an SNaN as it is, for the operation's NaN rules) */
static double load_mem(NcFrame *f, const Opnd &o, unsigned kind, bool load = true)
{
    const uint32_t a = ea(f, o);
    switch (kind) {
    case SRC_F32: {
        const uint32_t v = nc_imem_rd32(a);
        float x;
        memcpy(&x, &v, 4);
        if (std::isnan(x)) {
            /* (the conversion to double quiets it: the signal bit put back) */
            const double d = quiet((double)x);
            if (v & 0x00400000u) {
                return d;
            }
            if (load) {
                f->fsw |= NC_FSW_IE;
                return d;
            }
            return bits_d(d_bits(d) & ~0x0008000000000000ull);
        }
        if ((v & 0x7F800000u) == 0 && (v & 0x007FFFFFu)) {
            f->fsw |= FSW_DE;
        }
        return (double)x;
    }
    case SRC_F64: {
        const double x = bits_d(nc_imem_rd64(a));
        if (is_snan(x) && load) {
            f->fsw |= NC_FSW_IE;
            return quiet(x);
        }
        if (std::fpclassify(x) == FP_SUBNORMAL) {
            f->fsw |= FSW_DE;
        }
        return x;
    }
    case SRC_I16: return (double)(int16_t)nc_imem_rd16(a);
    case SRC_I32: return (double)(int32_t)nc_imem_rd32(a);
    case SRC_I64: {
        const int64_t v = (int64_t)nc_imem_rd64(a);
        Round g(rc_of(f));
        return (double)v;
    }
    default: {
        uint8_t b[10];
        rd80(a, b);
        return nc_f80_to_double(b);
    }
    }
}

static inline double src(NcFrame *f, const Op *o)
{
    return o->b.kind == K_MEM ? load_mem(f, o->b, o->imm & 0xFF, false) : st(f, o->b.reg);
}

/* ------------------------------------------------------------- handlers */

/* FADD FMUL FSUB FSUBR FDIV FDIVR and their P and I forms (aux the
 * operation; imm the source's kind, F_POP) */
static bool farith(NcFrame *f, const Op *o)
{
    const double y = src(f, o);
    cc_clear(f);
    const double x = st(f, o->a.reg);
    set_st(f, o->a.reg, arith(f, o->aux, x, y));
    if (o->imm & F_POP) {
        pop(f);
    }
    return true;
}

static bool fld(NcFrame *f, const Op *o)
{
    const double v = o->b.kind == K_MEM ? load_mem(f, o->b, o->imm & 0xFF) : st(f, o->b.reg);
    cc_clear(f);
    push(f, v);
    return true;
}

static bool fldconst(NcFrame *f, const Op *o)
{
    static const double k[7] = {1.0, 3.321928094887362347870, 1.442695040888963407360, 3.141592653589793238463,
                                0.301029995663981195214, 0.693147180559945309417, 0.0};
    cc_clear(f);
    push(f, k[o->aux]);
    return true;
}

/* FST FSTP FIST FISTP to memory (imm the kind, F_POP) or ST(i). The status
 * word is the guest's only once the store is done. */
static bool fst(NcFrame *f, const Op *o)
{
    const uint16_t fsw0 = f->fsw;
    const double x = st(f, 0);
    cc_clear(f);
    if (o->a.kind != K_MEM) {
        set_st(f, o->a.reg, x);
        if (o->imm & F_POP) {
            pop(f);
        }
        return true;
    }
    const uint32_t a = ea(f, o->a);
    const unsigned kind = o->imm & 0xFF;
    switch (kind) {
    case SRC_F32: {
        float s;
        bool over = false, tiny = false;
        if (std::isnan(x)) {
            s = (float)x;
        } else {
            Round g(rc_of(f));
            s = (float)x;
            /* overflow and underflow as x86 has them: the value rounded to
             * a float's 24 bits with no bound on its exponent (scaled into
             * a float's range: exact) past the largest or below the smallest
             * normal one; underflow when inexact too */
            if (std::isfinite(x) && x != 0) {
                over = std::fabs((double)(float)(x * 0x1p-100) * 0x1p100) > 3.4028234663852886e38;
                tiny = std::fabs((double)(float)(x * 0x1p100) * 0x1p-100) < 0x1p-126;
            }
        }
        if (!std::isnan(x) && (double)s != x) {
            inexact(f, (double)s, x - (double)s);
            f->fsw |= over ? FSW_OE : tiny ? FSW_UE : 0;
        }
        uint32_t v;
        memcpy(&v, &s, 4);
        const uint16_t fsw = f->fsw;
        f->fsw = fsw0;
        nc_imem_wr32(a, v);
        f->fsw = fsw;
        break;
    }
    case SRC_F64: {
        const uint16_t fsw = f->fsw;
        f->fsw = fsw0;
        nc_imem_wr64(a, d_bits(x));
        f->fsw = fsw;
        break;
    }
    case SRC_F80: {
        uint8_t b[10];
        nc_double_to_f80(x, b);
        const uint16_t fsw = f->fsw;
        f->fsw = fsw0;
        wr80(a, b);
        f->fsw = fsw;
        break;
    }
    default: {
        /* rounded as the control word says; out of range or a NaN: the
         * integer indefinite, IE */
        const int64_t lo = kind == SRC_I16 ? INT16_MIN : kind == SRC_I32 ? INT32_MIN : INT64_MIN;
        double r;
        {
            Round g(rc_of(f));
            r = std::nearbyint(x);
        }
        int64_t v;
        if (!(r >= (double)lo && r < -(double)lo)) {
            f->fsw |= NC_FSW_IE;
            v = lo;
        } else {
            v = (int64_t)r;
            if (r != x) {
                inexact(f, r, x - r);
            }
        }
        const uint16_t fsw = f->fsw;
        f->fsw = fsw0;
        if (kind == SRC_I16) {
            nc_imem_wr16(a, (uint16_t)v);
        } else if (kind == SRC_I32) {
            nc_imem_wr32(a, (uint32_t)v);
        } else {
            nc_imem_wr64(a, (uint64_t)v);
        }
        f->fsw = fsw;
        break;
    }
    }
    if (o->imm & F_POP) {
        pop(f);
    }
    return true;
}

static bool fxch(NcFrame *f, const Op *o)
{
    cc_clear(f);
    if (empty(f, 0) || empty(f, o->a.reg)) {
        /* an empty one: the stack underflow's indefinite in both */
        const double a = st(f, 0), b = st(f, o->a.reg);
        set_st(f, 0, b);
        set_st(f, o->a.reg, a);
        return true;
    }
    const unsigned pa = phys(f, 0), pb = phys(f, o->a.reg);
    std::swap(f->st[pa], f->st[pb]);
    const bool ma = f->mmx & (1u << pa), mb = f->mmx & (1u << pb);
    f->mmx = (uint8_t)((f->mmx & ~(1u << pa) & ~(1u << pb)) | (mb ? 1u << pa : 0) | (ma ? 1u << pb : 0));
    return true;
}

/* FCHS FABS FSQRT FRNDINT FSIN FCOS F2XM1 on ST0 (aux) */
enum { U_CHS, U_ABS, U_SQRT, U_RNDINT, U_SIN, U_COS, U_F2XM1 };

static bool funary(NcFrame *f, const Op *o)
{
    const double x = st(f, 0);
    cc_clear(f);
    double r;
    switch (o->aux) {
    case U_CHS: r = -x; break;
    case U_ABS: r = std::fabs(x); break;
    case U_SQRT:
        if (std::isnan(x)) {
            if (is_snan(x)) {
                f->fsw |= NC_FSW_IE;
            }
            r = quiet(x);
        } else if (x < 0) {
            r = invalid(f);
        } else {
            Round g(rc_of(f));
            r = std::sqrt(x);
            r = precision(f, r, std::isfinite(r) ? std::fma(-r, r, x) : 0);
        }
        break;
    case U_RNDINT: {
        Round g(rc_of(f));
        r = std::nearbyint(x);
        if (r != x && std::isfinite(x)) {
            inexact(f, r, x - r);
        }
        break;
    }
    default:
        if (std::isnan(x)) {
            r = quiet(x);
        } else if (std::isinf(x)) {
            r = o->aux == U_F2XM1 ? (x < 0 ? -1.0 : x) : invalid(f);
        } else if (o->aux != U_F2XM1 && std::fabs(x) >= 9223372036854775808.0) {
            f->fsw |= NC_FSW_C2; /* out of range: ST0 left as it is */
            return true;
        } else {
            r = o->aux == U_SIN ? std::sin(x) : o->aux == U_COS ? std::cos(x) : std::expm1(x * M_LN2);
            if (o->aux != U_F2XM1) {
                f->fsw &= (uint16_t)~NC_FSW_C2;
            }
            r = precision(f, r, 0);
            f->fsw |= FSW_PE;
        }
        break;
    }
    set_st(f, 0, r);
    return true;
}

/* FPTAN, FSINCOS, FXTRACT: ST0 replaced, one more pushed (aux) */
enum { P_TAN, P_SINCOS, P_XTRACT };

static bool fpush2(NcFrame *f, const Op *o)
{
    const double x = st(f, 0);
    cc_clear(f);
    double a, b;
    if (o->aux == P_XTRACT) {
        if (x == 0) {
            f->fsw |= NC_FSW_ZE;
            a = -HUGE_VAL;
            b = x;
        } else if (std::isinf(x)) {
            a = HUGE_VAL;
            b = x;
        } else if (std::isnan(x)) {
            a = b = quiet(x);
        } else {
            int e;
            b = std::frexp(x, &e) * 2;
            a = e - 1;
        }
    } else if (std::isnan(x)) {
        a = b = quiet(x);
    } else if (std::isinf(x)) {
        a = b = invalid(f);
    } else if (std::fabs(x) >= 9223372036854775808.0) {
        f->fsw |= NC_FSW_C2;
        return true;
    } else {
        f->fsw &= (uint16_t)~NC_FSW_C2;
        if (o->aux == P_TAN) {
            a = precision(f, std::tan(x), 0);
            b = 1.0;
        } else {
            a = precision(f, std::sin(x), 0);
            b = precision(f, std::cos(x), 0);
        }
        f->fsw |= FSW_PE;
    }
    set_st(f, 0, a);
    push(f, b);
    return true;
}

/* FPATAN FYL2X FYL2XP1 FSCALE FPREM FPREM1 (aux), of ST0 and ST1 */
enum { B_PATAN, B_YL2X, B_YL2XP1, B_SCALE, B_PREM, B_PREM1 };

static bool fbinary(NcFrame *f, const Op *o)
{
    const double x = st(f, 0), y = st(f, 1);
    cc_clear(f);
    double r;
    switch (o->aux) {
    case B_PATAN:
        if (!nan_in(f, x, y, r)) {
            r = precision(f, std::atan2(y, x), 0);
            f->fsw |= FSW_PE;
        }
        set_st(f, 1, r);
        pop(f);
        return true;
    case B_YL2X:
    case B_YL2XP1:
        if (!nan_in(f, x, y, r)) {
            if (o->aux == B_YL2X && x < 0) {
                r = invalid(f);
            } else if (o->aux == B_YL2X && x == 0 && y != 0 && !std::isinf(y)) {
                f->fsw |= NC_FSW_ZE;
                r = std::signbit(y) ? HUGE_VAL : -HUGE_VAL;
            } else {
                r = o->aux == B_YL2X ? y * std::log2(x) : y * (std::log1p(x) / M_LN2);
                if (std::isnan(r)) {
                    r = invalid(f);
                } else {
                    r = precision(f, r, 0);
                    f->fsw |= FSW_PE;
                }
            }
        }
        set_st(f, 1, r);
        pop(f);
        return true;
    case B_SCALE:
        if (!nan_in(f, x, y, r)) {
            if (std::isinf(y)) {
                if (y > 0) {
                    r = x == 0 ? invalid(f) : std::copysign(HUGE_VAL, x);
                } else {
                    r = std::isinf(x) ? invalid(f) : std::copysign(0.0, x);
                }
            } else {
                const double t = std::trunc(y);
                r = std::ldexp(x, t > 65536 ? 65536 : t < -65536 ? -65536 : (int)t);
            }
        }
        set_st(f, 0, r);
        return true;
    default: {
        /* the remainder whole (C2 clear), the quotient's low bits in C0 C3 C1 */
        f->fsw &= (uint16_t)~NC_FSW_CC;
        if (nan_in(f, x, y, r)) {
            set_st(f, 0, r);
            return true;
        }
        if (std::isinf(x) || y == 0) {
            set_st(f, 0, invalid(f));
            return true;
        }
        if (std::isinf(y)) {
            return true;
        }
        /* the quotient's low bits: remquo's are the rounded quotient's,
         * one more than the truncated one's when the remainders differ */
        int qn;
        const double rn = std::remquo(x, y, &qn);
        unsigned q = (unsigned)std::abs(qn);
        if (o->aux == B_PREM1) {
            r = rn;
        } else {
            r = std::fmod(x, y);
            if (r != rn) {
                q--;
            }
        }
        q &= 7;
        f->fsw |= (uint16_t)(((q & 4) ? NC_FSW_C0 : 0) | ((q & 2) ? NC_FSW_C3 : 0) | ((q & 1) ? NC_FSW_C1 : 0));
        set_st(f, 0, r);
        return true;
    }
    }
}

/* a comparison's result as C3 C2 C0 (ZF PF CF): 0 greater, 1 less, 4 equal, 7 unordered */
static unsigned compare(NcFrame *f, double x, double y, bool unordered_ok)
{
    if (std::isnan(x) || std::isnan(y)) {
        if (!unordered_ok || is_snan(x) || is_snan(y)) {
            f->fsw |= NC_FSW_IE;
        }
        return 7;
    }
    return x > y ? 0 : x < y ? 1 : 4;
}

/* FCOM FCOMP FCOMPP FUCOM* FICOM* FTST (imm: kind, F_POP, F_POP2, F_UNORDERED, F_TST) */
static bool fcom(NcFrame *f, const Op *o)
{
    const double y = (o->imm & F_TST) ? 0.0 : src(f, o);
    const double x = st(f, 0);
    cc_clear(f);
    const unsigned c = compare(f, x, y, o->imm & F_UNORDERED);
    f->fsw = (uint16_t)((f->fsw & ~(NC_FSW_C0 | NC_FSW_C2 | NC_FSW_C3)) | ((c & 1) ? NC_FSW_C0 : 0) |
                        ((c & 2) ? NC_FSW_C2 : 0) | ((c & 4) ? NC_FSW_C3 : 0));
    if (o->imm & (F_POP | F_POP2)) {
        pop(f);
    }
    if (o->imm & F_POP2) {
        pop(f);
    }
    return true;
}

/* FCOMI FCOMIP FUCOMI FUCOMIP: to EFLAGS (imm as fcom's) */
static bool fcomi(NcFrame *f, const Op *o)
{
    const double x = st(f, 0), y = st(f, o->b.reg);
    cc_clear(f);
    const unsigned c = compare(f, x, y, o->imm & F_UNORDERED);
    nc_cc_set(f, NC_FL_ARITH, ((c & 1) ? NC_FL_CF : 0) | ((c & 2) ? NC_FL_PF : 0) | ((c & 4) ? NC_FL_ZF : 0));
    if (o->imm & F_POP) {
        pop(f);
    }
    return true;
}

static bool fxam(NcFrame *f, const Op *o)
{
    const unsigned p = phys(f, 0);
    const double x = f->st[p].f;
    bool neg = std::signbit(x);
    unsigned c;
    if (empty(f, 0)) {
        c = NC_FSW_C3 | NC_FSW_C0;
    } else if (f->mmx & (1u << p)) {
        c = NC_FSW_C0; /* exponent and sign all ones: a NaN */
        neg = true;
    } else if (std::isnan(x)) {
        c = NC_FSW_C0;
    } else if (std::isinf(x)) {
        c = NC_FSW_C2 | NC_FSW_C0;
    } else if (x == 0) {
        c = NC_FSW_C3;
    } else {
        c = NC_FSW_C2; /* (a double's denormal is normal in 80 bits) */
    }
    f->fsw = (uint16_t)((f->fsw & ~NC_FSW_CC) | c | (neg ? NC_FSW_C1 : 0));
    return true;
}

/* FCMOVcc (aux: the x86 condition) */
static bool fcmov(NcFrame *f, const Op *o)
{
    const double v = st(f, o->b.reg);
    cc_clear(f);
    if (nc_cc_cond(f, o->aux)) {
        set_st(f, 0, v);
    }
    return true;
}

/* FFREE, and FFREEP (F_POP), that pops after it */
static bool ffree(NcFrame *f, const Op *o)
{
    f->ftw &= (uint8_t)~(1u << phys(f, o->a.reg));
    if (o->imm & F_POP) {
        pop(f);
    }
    return true;
}

/* FINCSTP (aux 1) / FDECSTP (aux 0) */
static bool fstp_move(NcFrame *f, const Op *o)
{
    f->top = (uint8_t)((f->top + (o->aux ? 1 : 7)) & 7);
    cc_clear(f);
    return true;
}

static void finit(NcFrame *f)
{
    f->fcw = 0x037F;
    f->fsw = 0;
    f->top = 0;
    f->ftw = 0;
}

static bool fninit(NcFrame *f, const Op *o)
{
    finit(f);
    return true;
}

static bool fnclex(NcFrame *f, const Op *o)
{
    f->fsw &= 0x7F00;
    return true;
}

static uint16_t status(const NcFrame *f)
{
    return (uint16_t)((f->fsw & ~0x3800u) | (f->top & 7u) << 11);
}

static bool fnstsw(NcFrame *f, const Op *o)
{
    if (o->a.kind == K_MEM) {
        nc_imem_wr16(ea(f, o->a), status(f));
    } else {
        sreg<2>(f, NC_EAX, status(f));
    }
    return true;
}

static bool fnstcw(NcFrame *f, const Op *o)
{
    nc_imem_wr16(ea(f, o->a), f->fcw);
    return true;
}

static bool fldcw(NcFrame *f, const Op *o)
{
    f->fcw = (uint16_t)(nc_imem_rd16(ea(f, o->a)) | 0x40);
    return true;
}

/* the full tag word (two bits a physical register) */
static uint16_t full_tags(const NcFrame *f)
{
    uint16_t t = 0;
    for (unsigned p = 0; p < 8; p++) {
        unsigned tag;
        if (!(f->ftw & (1u << p))) {
            tag = 3;
        } else if (f->mmx & (1u << p)) {
            tag = 2;
        } else {
            const double x = f->st[p].f;
            tag = x == 0 ? 1 : std::isfinite(x) ? 0 : 2;
        }
        t |= (uint16_t)(tag << (2 * p));
    }
    return t;
}

/* FNSTENV's 28 bytes (32-bit protected mode; no instruction or operand pointers) */
static void store_env(NcFrame *f, uint32_t a)
{
    nc_imem_wr32(a, 0xFFFF0000u | f->fcw);
    nc_imem_wr32(a + 4, 0xFFFF0000u | status(f));
    nc_imem_wr32(a + 8, 0xFFFF0000u | full_tags(f));
    nc_imem_wr32(a + 12, 0);
    nc_imem_wr32(a + 16, 0);
    nc_imem_wr32(a + 20, 0);
    nc_imem_wr32(a + 24, 0xFFFF0000u);
}

static void load_env(NcFrame *f, uint16_t fcw, uint16_t fsw, uint16_t tags)
{
    f->fcw = fcw;
    f->fsw = fsw & ~0x3800u;
    f->top = (fsw >> 11) & 7;
    f->ftw = 0;
    for (unsigned p = 0; p < 8; p++) {
        if (((tags >> (2 * p)) & 3) != 3) {
            f->ftw |= (uint8_t)(1u << p);
        }
    }
}

static bool fnstenv(NcFrame *f, const Op *o)
{
    store_env(f, ea(f, o->a));
    f->fcw |= 0x3F; /* every exception masked after it */
    return true;
}

static bool fldenv(NcFrame *f, const Op *o)
{
    const uint32_t a = ea(f, o->a);
    const uint16_t fcw = nc_imem_rd16(a), fsw = nc_imem_rd16(a + 4), tags = nc_imem_rd16(a + 8);
    load_env(f, fcw, fsw, tags);
    return true;
}

static void st_store80(const NcFrame *f, unsigned i, uint32_t a)
{
    uint8_t b[10];
    nc_st_to_f80(f, phys(f, i), b);
    wr80(a, b);
}

static bool fnsave(NcFrame *f, const Op *o)
{
    const uint32_t a = ea(f, o->a);
    store_env(f, a);
    for (unsigned i = 0; i < 8; i++) {
        st_store80(f, i, a + 28 + 10 * i);
    }
    finit(f);
    return true;
}

static bool frstor(NcFrame *f, const Op *o)
{
    const uint32_t a = ea(f, o->a);
    const uint16_t fcw = nc_imem_rd16(a), fsw = nc_imem_rd16(a + 4), tags = nc_imem_rd16(a + 8);
    uint8_t b[8][10];
    for (unsigned i = 0; i < 8; i++) {
        rd80(a + 28 + 10 * i, b[i]);
    }
    load_env(f, fcw, fsw, tags);
    for (unsigned i = 0; i < 8; i++) {
        nc_st_from_f80(f, phys(f, i), b[i]);
    }
    return true;
}

static bool fxsave(NcFrame *f, const Op *o)
{
    const uint32_t a = ea(f, o->a);
    nc_imem_wr32(a, (uint32_t)f->fcw | (uint32_t)status(f) << 16);
    nc_imem_wr32(a + 4, f->ftw);
    for (unsigned i = 8; i < 24; i += 4) {
        nc_imem_wr32(a + i, 0);
    }
    nc_imem_wr32(a + 24, f->mxcsr);
    nc_imem_wr32(a + 28, 0xFFFF);
    for (unsigned i = 0; i < 8; i++) {
        st_store80(f, i, a + 32 + 16 * i);
        nc_imem_wr16(a + 32 + 16 * i + 10, 0);
        nc_imem_wr32(a + 32 + 16 * i + 12, 0);
    }
    for (unsigned i = 0; i < 8; i++) {
        mwr128(a + 160 + 16 * i, f->xmm[i]);
    }
    return true;
}

static bool fxrstor(NcFrame *f, const Op *o)
{
    const uint32_t a = ea(f, o->a);
    const uint32_t w0 = nc_imem_rd32(a), w1 = nc_imem_rd32(a + 4), mxcsr = nc_imem_rd32(a + 24);
    uint8_t b[8][10];
    uint32_t x[8][4];
    for (unsigned i = 0; i < 8; i++) {
        rd80(a + 32 + 16 * i, b[i]);
        mrd128(a + 160 + 16 * i, x[i]);
    }
    f->fcw = (uint16_t)w0;
    f->fsw = (uint16_t)((w0 >> 16) & ~0x3800u);
    f->top = (w0 >> 27) & 7;
    f->ftw = (uint8_t)w1;
    for (unsigned i = 0; i < 8; i++) {
        nc_st_from_f80(f, phys(f, i), b[i]);
    }
    f->mxcsr = mxcsr & 0xFFFF;
    memcpy(f->xmm, x, sizeof(x));
    return true;
}

static bool fnop(NcFrame *f, const Op *o)
{
    return true;
}

/* FBLD / FBSTP: 18 packed BCD digits and a sign */
static bool fbld(NcFrame *f, const Op *o)
{
    const uint32_t a = ea(f, o->b);
    const uint64_t lo = nc_imem_rd64(a);
    const uint16_t hi = nc_imem_rd16(a + 8);
    double v = 0;
    for (int i = 8; i >= 0; i--) {
        const unsigned byte = i == 8 ? hi & 0xFF : (unsigned)(lo >> (8 * i)) & 0xFF;
        v = v * 100 + (byte >> 4) * 10 + (byte & 15);
    }
    cc_clear(f);
    push(f, (hi & 0x8000) ? -v : v);
    return true;
}

static bool fbstp(NcFrame *f, const Op *o)
{
    const uint16_t fsw0 = f->fsw;
    const double x = st(f, 0);
    const uint32_t a = ea(f, o->a);
    double r;
    {
        Round g(rc_of(f));
        r = std::nearbyint(x);
    }
    uint64_t lo = 0;
    uint16_t hi = 0;
    uint16_t fsw = (uint16_t)(f->fsw & ~NC_FSW_C1);
    if (!(std::fabs(r) < 1e18)) {
        fsw |= NC_FSW_IE; /* the packed BCD indefinite */
        lo = 0xC000000000000000ull;
        hi = 0xFFFF;
    } else {
        uint64_t n = (uint64_t)std::fabs(r);
        for (int i = 0; i < 9; i++) {
            const unsigned byte = (unsigned)(n % 10) | (unsigned)((n / 10) % 10) << 4;
            n /= 100;
            if (i < 8) {
                lo |= (uint64_t)byte << (8 * i);
            } else {
                hi = (uint16_t)byte;
            }
        }
        if (std::signbit(r)) {
            hi |= 0x8000;
        }
    }
    f->fsw = fsw0;
    nc_imem_wr64(a, lo);
    nc_imem_wr16(a + 8, hi);
    f->fsw = fsw;
    pop(f);
    return true;
}

/* FCMOVcc's x86 conditions: B E BE U and their negations */
static uint16_t fcmov_cond(ZydisMnemonic m)
{
    switch (m) {
    case ZYDIS_MNEMONIC_FCMOVB: return 0x2;
    case ZYDIS_MNEMONIC_FCMOVE: return 0x4;
    case ZYDIS_MNEMONIC_FCMOVBE: return 0x6;
    case ZYDIS_MNEMONIC_FCMOVU: return 0xA;
    case ZYDIS_MNEMONIC_FCMOVNB: return 0x3;
    case ZYDIS_MNEMONIC_FCMOVNE: return 0x5;
    case ZYDIS_MNEMONIC_FCMOVNBE: return 0x7;
    default: return 0xB;
    }
}

/* a memory operand's kind by its size, float or integer */
static unsigned mem_kind(const ZydisDecodedOperand &z, bool integer)
{
    switch (z.size) {
    case 16: return SRC_I16;
    case 32: return integer ? SRC_I32 : SRC_F32;
    case 64: return integer ? SRC_I64 : SRC_F64;
    default: return SRC_F80;
    }
}

static Opnd st_reg(unsigned i)
{
    Opnd o;
    memset(&o, 0, sizeof(o));
    o.kind = K_REG;
    o.reg = (uint8_t)i;
    o.base = o.index = NOREG;
    return o;
}

} // namespace

bool decode_x87(const ZydisDecodedInstruction &in, const ZydisDecodedOperand *ops, Op &op)
{
    const unsigned nvis = in.operand_count_visible;
    /* the explicit operands: a memory one, or ST registers */
    const ZydisDecodedOperand *mem = nullptr;
    unsigned sti[2] = {0, 1}, nst = 0;
    for (unsigned i = 0; i < nvis; i++) {
        if (ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            mem = &ops[i];
        } else if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                   ZydisRegisterGetClass(ops[i].reg.value) == ZYDIS_REGCLASS_X87 && nst < 2) {
            sti[nst++] = (unsigned)ZydisRegisterGetId(ops[i].reg.value);
        }
    }
    auto arith_op = [&](int k, bool integer, bool popit) {
        op.fn = farith;
        op.aux = (uint16_t)k;
        if (mem) {
            op.a = st_reg(0);
            op.imm = mem_kind(*mem, integer);
            return opnd(*mem, op.b);
        }
        if (nst == 0) {         /* (a pop form's short alias: ST1, ST0) */
            sti[0] = 1;
            sti[1] = 0;
        } else if (nst == 1) {
            sti[1] = sti[0];
            sti[0] = 0;
        }
        op.a = st_reg(sti[0]);
        op.b = st_reg(sti[1]);
        op.imm = SRC_ST | (popit ? F_POP : 0);
        return true;
    };
    auto com = [&](uint32_t flags, bool integer) {
        op.fn = fcom;
        if (mem) {
            op.imm = mem_kind(*mem, integer) | flags;
            return opnd(*mem, op.b);
        }
        op.b = st_reg(nst ? sti[nst - 1] : 1);
        op.imm = SRC_ST | flags;
        return true;
    };
    auto store = [&](bool popit, bool integer) {
        op.fn = fst;
        if (mem) {
            op.imm = mem_kind(*mem, integer) | (popit ? F_POP : 0);
            return opnd(*mem, op.a);
        }
        op.a = st_reg(nst ? sti[0] : 1);
        op.imm = SRC_ST | (popit ? F_POP : 0);
        return true;
    };
    auto memop = [&](OpFn fn) {
        op.fn = fn;
        return mem && opnd(*mem, op.a);
    };
    switch (in.mnemonic) {
    case ZYDIS_MNEMONIC_FADD: return arith_op(AR_ADD, false, false);
    case ZYDIS_MNEMONIC_FADDP: return arith_op(AR_ADD, false, true);
    case ZYDIS_MNEMONIC_FIADD: return arith_op(AR_ADD, true, false);
    case ZYDIS_MNEMONIC_FMUL: return arith_op(AR_MUL, false, false);
    case ZYDIS_MNEMONIC_FMULP: return arith_op(AR_MUL, false, true);
    case ZYDIS_MNEMONIC_FIMUL: return arith_op(AR_MUL, true, false);
    case ZYDIS_MNEMONIC_FSUB: return arith_op(AR_SUB, false, false);
    case ZYDIS_MNEMONIC_FSUBP: return arith_op(AR_SUB, false, true);
    case ZYDIS_MNEMONIC_FISUB: return arith_op(AR_SUB, true, false);
    case ZYDIS_MNEMONIC_FSUBR: return arith_op(AR_SUBR, false, false);
    case ZYDIS_MNEMONIC_FSUBRP: return arith_op(AR_SUBR, false, true);
    case ZYDIS_MNEMONIC_FISUBR: return arith_op(AR_SUBR, true, false);
    case ZYDIS_MNEMONIC_FDIV: return arith_op(AR_DIV, false, false);
    case ZYDIS_MNEMONIC_FDIVP: return arith_op(AR_DIV, false, true);
    case ZYDIS_MNEMONIC_FIDIV: return arith_op(AR_DIV, true, false);
    case ZYDIS_MNEMONIC_FDIVR: return arith_op(AR_DIVR, false, false);
    case ZYDIS_MNEMONIC_FDIVRP: return arith_op(AR_DIVR, false, true);
    case ZYDIS_MNEMONIC_FIDIVR: return arith_op(AR_DIVR, true, false);
    case ZYDIS_MNEMONIC_FLD:
    case ZYDIS_MNEMONIC_FILD:
        op.fn = fld;
        if (mem) {
            op.imm = mem_kind(*mem, in.mnemonic == ZYDIS_MNEMONIC_FILD);
            return opnd(*mem, op.b);
        }
        op.b = st_reg(nst ? sti[nst - 1] : 0);
        return true;
    case ZYDIS_MNEMONIC_FLD1: op.fn = fldconst; op.aux = 0; return true;
    case ZYDIS_MNEMONIC_FLDL2T: op.fn = fldconst; op.aux = 1; return true;
    case ZYDIS_MNEMONIC_FLDL2E: op.fn = fldconst; op.aux = 2; return true;
    case ZYDIS_MNEMONIC_FLDPI: op.fn = fldconst; op.aux = 3; return true;
    case ZYDIS_MNEMONIC_FLDLG2: op.fn = fldconst; op.aux = 4; return true;
    case ZYDIS_MNEMONIC_FLDLN2: op.fn = fldconst; op.aux = 5; return true;
    case ZYDIS_MNEMONIC_FLDZ: op.fn = fldconst; op.aux = 6; return true;
    case ZYDIS_MNEMONIC_FST: return store(false, false);
    case ZYDIS_MNEMONIC_FSTP: return store(true, false);
    case ZYDIS_MNEMONIC_FIST: return store(false, true);
    case ZYDIS_MNEMONIC_FISTP: return store(true, true);
    case ZYDIS_MNEMONIC_FXCH: op.fn = fxch; op.a = st_reg(nst ? sti[nst - 1] : 1); return true;
    case ZYDIS_MNEMONIC_FCHS: op.fn = funary; op.aux = U_CHS; return true;
    case ZYDIS_MNEMONIC_FABS: op.fn = funary; op.aux = U_ABS; return true;
    case ZYDIS_MNEMONIC_FSQRT: op.fn = funary; op.aux = U_SQRT; return true;
    case ZYDIS_MNEMONIC_FRNDINT: op.fn = funary; op.aux = U_RNDINT; return true;
    case ZYDIS_MNEMONIC_FSIN: op.fn = funary; op.aux = U_SIN; return true;
    case ZYDIS_MNEMONIC_FCOS: op.fn = funary; op.aux = U_COS; return true;
    case ZYDIS_MNEMONIC_F2XM1: op.fn = funary; op.aux = U_F2XM1; return true;
    case ZYDIS_MNEMONIC_FPTAN: op.fn = fpush2; op.aux = P_TAN; return true;
    case ZYDIS_MNEMONIC_FSINCOS: op.fn = fpush2; op.aux = P_SINCOS; return true;
    case ZYDIS_MNEMONIC_FXTRACT: op.fn = fpush2; op.aux = P_XTRACT; return true;
    case ZYDIS_MNEMONIC_FPATAN: op.fn = fbinary; op.aux = B_PATAN; return true;
    case ZYDIS_MNEMONIC_FYL2X: op.fn = fbinary; op.aux = B_YL2X; return true;
    case ZYDIS_MNEMONIC_FYL2XP1: op.fn = fbinary; op.aux = B_YL2XP1; return true;
    case ZYDIS_MNEMONIC_FSCALE: op.fn = fbinary; op.aux = B_SCALE; return true;
    case ZYDIS_MNEMONIC_FPREM: op.fn = fbinary; op.aux = B_PREM; return true;
    case ZYDIS_MNEMONIC_FPREM1: op.fn = fbinary; op.aux = B_PREM1; return true;
    case ZYDIS_MNEMONIC_FCOM: return com(0, false);
    case ZYDIS_MNEMONIC_FCOMP: return com(F_POP, false);
    case ZYDIS_MNEMONIC_FCOMPP: return com(F_POP2, false);
    case ZYDIS_MNEMONIC_FUCOM: return com(F_UNORDERED, false);
    case ZYDIS_MNEMONIC_FUCOMP: return com(F_UNORDERED | F_POP, false);
    case ZYDIS_MNEMONIC_FUCOMPP: return com(F_UNORDERED | F_POP2, false);
    case ZYDIS_MNEMONIC_FICOM: return com(0, true);
    case ZYDIS_MNEMONIC_FICOMP: return com(F_POP, true);
    case ZYDIS_MNEMONIC_FTST: op.fn = fcom; op.imm = F_TST; return true;
    case ZYDIS_MNEMONIC_FCOMI: case ZYDIS_MNEMONIC_FCOMIP: case ZYDIS_MNEMONIC_FUCOMI: case ZYDIS_MNEMONIC_FUCOMIP:
        op.fn = fcomi;
        op.b = st_reg(nst ? sti[nst - 1] : 1);
        op.imm = (in.mnemonic == ZYDIS_MNEMONIC_FCOMIP || in.mnemonic == ZYDIS_MNEMONIC_FUCOMIP ? F_POP : 0) |
                 (in.mnemonic == ZYDIS_MNEMONIC_FUCOMI || in.mnemonic == ZYDIS_MNEMONIC_FUCOMIP ? F_UNORDERED : 0);
        return true;
    case ZYDIS_MNEMONIC_FXAM: op.fn = fxam; return true;
    case ZYDIS_MNEMONIC_FCMOVB: case ZYDIS_MNEMONIC_FCMOVE: case ZYDIS_MNEMONIC_FCMOVBE: case ZYDIS_MNEMONIC_FCMOVU:
    case ZYDIS_MNEMONIC_FCMOVNB: case ZYDIS_MNEMONIC_FCMOVNE: case ZYDIS_MNEMONIC_FCMOVNBE: case ZYDIS_MNEMONIC_FCMOVNU:
        op.fn = fcmov;
        op.aux = fcmov_cond(in.mnemonic);
        op.b = st_reg(nst ? sti[nst - 1] : 1);
        return true;
    case ZYDIS_MNEMONIC_FFREE: case ZYDIS_MNEMONIC_FFREEP:
        op.fn = ffree;
        op.a = st_reg(nst ? sti[0] : 0);
        op.imm = in.mnemonic == ZYDIS_MNEMONIC_FFREEP ? F_POP : 0;
        return true;
    case ZYDIS_MNEMONIC_FINCSTP: op.fn = fstp_move; op.aux = 1; return true;
    case ZYDIS_MNEMONIC_FDECSTP: op.fn = fstp_move; op.aux = 0; return true;
    case ZYDIS_MNEMONIC_FNINIT: op.fn = fninit; return true;
    case ZYDIS_MNEMONIC_FNCLEX: op.fn = fnclex; return true;
    case ZYDIS_MNEMONIC_FNSTSW:
        op.fn = fnstsw;
        return !mem || opnd(*mem, op.a);
    case ZYDIS_MNEMONIC_FNSTCW: return memop(fnstcw);
    case ZYDIS_MNEMONIC_FLDCW: return memop(fldcw);
    case ZYDIS_MNEMONIC_FNSTENV: return in.operand_width == 32 && memop(fnstenv);
    case ZYDIS_MNEMONIC_FLDENV: return in.operand_width == 32 && memop(fldenv);
    case ZYDIS_MNEMONIC_FNSAVE: return in.operand_width == 32 && memop(fnsave);
    case ZYDIS_MNEMONIC_FRSTOR: return in.operand_width == 32 && memop(frstor);
    case ZYDIS_MNEMONIC_FXSAVE: return memop(fxsave);
    case ZYDIS_MNEMONIC_FXRSTOR: return memop(fxrstor);
    case ZYDIS_MNEMONIC_FBLD: op.fn = fbld; return mem && opnd(*mem, op.b);
    case ZYDIS_MNEMONIC_FBSTP: return memop(fbstp);
    case ZYDIS_MNEMONIC_FNOP: case ZYDIS_MNEMONIC_FWAIT:
    /* the 8087's and the 287's own, nothing since */
    case ZYDIS_MNEMONIC_FENI8087_NOP: case ZYDIS_MNEMONIC_FDISI8087_NOP: case ZYDIS_MNEMONIC_FSETPM287_NOP:
        op.fn = fnop;
        return true;
    default:
        return false;
    }
}

} // namespace interp
