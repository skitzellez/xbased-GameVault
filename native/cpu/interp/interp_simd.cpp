/*
 * xbased native core — the interpreter's MMX and SSE instructions (a
 * Pentium III's: SSE's integer additions on MMX registers, no SSE2).
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Scalar C on any host, by x86's rules: the default NaN 0xFFC00000, the
 * first operand's NaN before the second's, MINPS/MAXPS's operand order,
 * out-of-range conversions 0x80000000, MXCSR's rounding and FTZ (no DAZ on
 * a Pentium III), its exception flags; RCPPS/RSQRTPS by the Pentium III's
 * tables (rcp_p3.h, rsqrt_p3.h).
 */
#include "native/cpu/interp/interp_impl.h"
#include "native/cpu/rcp_p3.h"
#include "native/cpu/rsqrt_p3.h"

#include <cfenv>
#include <cmath>

#pragma STDC FENV_ACCESS ON

namespace interp {
namespace {

/* ----------------------------------------------------------------- MMX */

union V64 {
    uint64_t q;
    uint32_t d[2];
    int32_t sd[2];
    uint16_t w[4];
    int16_t sw[4];
    uint8_t b[8];
    int8_t sb[8];
};

static inline uint64_t mm(const NcFrame *f, unsigned i)
{
    return nc_st_mmx(f, i);
}

/* an MMX instruction: the x87 stack's TOP 0, every register valid */
static inline void mmx_enter(NcFrame *f)
{
    f->top = 0;
    f->ftw = 0xFF;
}

static inline void set_mm(NcFrame *f, unsigned i, uint64_t v)
{
    mmx_enter(f);
    f->st[i].m = v;
    f->mmx |= (uint8_t)(1u << i);
}

/* an MMX source: a register, or memory of the operand's size (4 or 8 bytes) */
static inline uint64_t mm_src(const NcFrame *f, const Opnd &o)
{
    if (o.kind == K_MEM) {
        const uint32_t a = ea(f, o);
        return o.size == 4 ? nc_imem_rd32(a) : nc_imem_rd64(a);
    }
    if (o.kind == K_IMM) {
        return o.disp & 0xFF;
    }
    return mm(f, o.reg);
}

template <typename T> static inline T sat(int32_t v);
template <> inline int8_t sat<int8_t>(int32_t v) { return (int8_t)(v < -128 ? -128 : v > 127 ? 127 : v); }
template <> inline uint8_t sat<uint8_t>(int32_t v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }
template <> inline int16_t sat<int16_t>(int32_t v) { return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v); }
template <> inline uint16_t sat<uint16_t>(int32_t v) { return (uint16_t)(v < 0 ? 0 : v > 65535 ? 65535 : v); }

enum {
    M_PADDB, M_PADDW, M_PADDD, M_PADDSB, M_PADDSW, M_PADDUSB, M_PADDUSW,
    M_PSUBB, M_PSUBW, M_PSUBD, M_PSUBSB, M_PSUBSW, M_PSUBUSB, M_PSUBUSW,
    M_PMULLW, M_PMULHW, M_PMULHUW, M_PMADDWD,
    M_PCMPEQB, M_PCMPEQW, M_PCMPEQD, M_PCMPGTB, M_PCMPGTW, M_PCMPGTD,
    M_PAND, M_PANDN, M_POR, M_PXOR,
    M_PSLLW, M_PSLLD, M_PSLLQ, M_PSRLW, M_PSRLD, M_PSRLQ, M_PSRAW, M_PSRAD,
    M_PACKSSWB, M_PACKSSDW, M_PACKUSWB,
    M_PUNPCKLBW, M_PUNPCKLWD, M_PUNPCKLDQ, M_PUNPCKHBW, M_PUNPCKHWD, M_PUNPCKHDQ,
    M_PAVGB, M_PAVGW, M_PMAXSW, M_PMAXUB, M_PMINSW, M_PMINUB, M_PSADBW,
};

static uint64_t mmx_compute(unsigned op, uint64_t x, uint64_t y)
{
    V64 a, b, r;
    a.q = x;
    b.q = y;
    r.q = 0;
    const uint64_t n = y;
    switch (op) {
    case M_PADDB: for (int i = 0; i < 8; i++) r.b[i] = (uint8_t)(a.b[i] + b.b[i]); break;
    case M_PADDW: for (int i = 0; i < 4; i++) r.w[i] = (uint16_t)(a.w[i] + b.w[i]); break;
    case M_PADDD: for (int i = 0; i < 2; i++) r.d[i] = a.d[i] + b.d[i]; break;
    case M_PADDSB: for (int i = 0; i < 8; i++) r.sb[i] = sat<int8_t>(a.sb[i] + b.sb[i]); break;
    case M_PADDSW: for (int i = 0; i < 4; i++) r.sw[i] = sat<int16_t>(a.sw[i] + b.sw[i]); break;
    case M_PADDUSB: for (int i = 0; i < 8; i++) r.b[i] = sat<uint8_t>(a.b[i] + b.b[i]); break;
    case M_PADDUSW: for (int i = 0; i < 4; i++) r.w[i] = sat<uint16_t>(a.w[i] + b.w[i]); break;
    case M_PSUBB: for (int i = 0; i < 8; i++) r.b[i] = (uint8_t)(a.b[i] - b.b[i]); break;
    case M_PSUBW: for (int i = 0; i < 4; i++) r.w[i] = (uint16_t)(a.w[i] - b.w[i]); break;
    case M_PSUBD: for (int i = 0; i < 2; i++) r.d[i] = a.d[i] - b.d[i]; break;
    case M_PSUBSB: for (int i = 0; i < 8; i++) r.sb[i] = sat<int8_t>(a.sb[i] - b.sb[i]); break;
    case M_PSUBSW: for (int i = 0; i < 4; i++) r.sw[i] = sat<int16_t>(a.sw[i] - b.sw[i]); break;
    case M_PSUBUSB: for (int i = 0; i < 8; i++) r.b[i] = sat<uint8_t>(a.b[i] - b.b[i]); break;
    case M_PSUBUSW: for (int i = 0; i < 4; i++) r.w[i] = sat<uint16_t>(a.w[i] - b.w[i]); break;
    case M_PMULLW: for (int i = 0; i < 4; i++) r.w[i] = (uint16_t)(a.sw[i] * b.sw[i]); break;
    case M_PMULHW: for (int i = 0; i < 4; i++) r.w[i] = (uint16_t)((a.sw[i] * b.sw[i]) >> 16); break;
    case M_PMULHUW: for (int i = 0; i < 4; i++) r.w[i] = (uint16_t)(((uint32_t)a.w[i] * b.w[i]) >> 16); break;
    case M_PMADDWD:
        for (int i = 0; i < 2; i++) {
            r.d[i] = (uint32_t)(a.sw[2 * i] * b.sw[2 * i]) + (uint32_t)(a.sw[2 * i + 1] * b.sw[2 * i + 1]);
        }
        break;
    case M_PCMPEQB: for (int i = 0; i < 8; i++) r.b[i] = a.b[i] == b.b[i] ? 0xFF : 0; break;
    case M_PCMPEQW: for (int i = 0; i < 4; i++) r.w[i] = a.w[i] == b.w[i] ? 0xFFFF : 0; break;
    case M_PCMPEQD: for (int i = 0; i < 2; i++) r.d[i] = a.d[i] == b.d[i] ? 0xFFFFFFFFu : 0; break;
    case M_PCMPGTB: for (int i = 0; i < 8; i++) r.b[i] = a.sb[i] > b.sb[i] ? 0xFF : 0; break;
    case M_PCMPGTW: for (int i = 0; i < 4; i++) r.w[i] = a.sw[i] > b.sw[i] ? 0xFFFF : 0; break;
    case M_PCMPGTD: for (int i = 0; i < 2; i++) r.d[i] = a.sd[i] > b.sd[i] ? 0xFFFFFFFFu : 0; break;
    case M_PAND: r.q = x & y; break;
    case M_PANDN: r.q = ~x & y; break;
    case M_POR: r.q = x | y; break;
    case M_PXOR: r.q = x ^ y; break;
    /* shifts: the count is the whole source; past the lane's width, zeros (or the sign) */
    case M_PSLLW: for (int i = 0; i < 4; i++) r.w[i] = n > 15 ? 0 : (uint16_t)(a.w[i] << n); break;
    case M_PSLLD: for (int i = 0; i < 2; i++) r.d[i] = n > 31 ? 0 : a.d[i] << n; break;
    case M_PSLLQ: r.q = n > 63 ? 0 : x << n; break;
    case M_PSRLW: for (int i = 0; i < 4; i++) r.w[i] = n > 15 ? 0 : (uint16_t)(a.w[i] >> n); break;
    case M_PSRLD: for (int i = 0; i < 2; i++) r.d[i] = n > 31 ? 0 : a.d[i] >> n; break;
    case M_PSRLQ: r.q = n > 63 ? 0 : x >> n; break;
    case M_PSRAW: for (int i = 0; i < 4; i++) r.sw[i] = (int16_t)(a.sw[i] >> (n > 15 ? 15 : n)); break;
    case M_PSRAD: for (int i = 0; i < 2; i++) r.sd[i] = a.sd[i] >> (n > 31 ? 31 : n); break;
    case M_PACKSSWB:
        for (int i = 0; i < 4; i++) {
            r.sb[i] = sat<int8_t>(a.sw[i]);
            r.sb[i + 4] = sat<int8_t>(b.sw[i]);
        }
        break;
    case M_PACKSSDW:
        for (int i = 0; i < 2; i++) {
            r.sw[i] = (int16_t)(a.sd[i] < -32768 ? -32768 : a.sd[i] > 32767 ? 32767 : a.sd[i]);
            r.sw[i + 2] = (int16_t)(b.sd[i] < -32768 ? -32768 : b.sd[i] > 32767 ? 32767 : b.sd[i]);
        }
        break;
    case M_PACKUSWB:
        for (int i = 0; i < 4; i++) {
            r.b[i] = sat<uint8_t>(a.sw[i]);
            r.b[i + 4] = sat<uint8_t>(b.sw[i]);
        }
        break;
    case M_PUNPCKLBW: for (int i = 0; i < 4; i++) { r.b[2 * i] = a.b[i]; r.b[2 * i + 1] = b.b[i]; } break;
    case M_PUNPCKLWD: for (int i = 0; i < 2; i++) { r.w[2 * i] = a.w[i]; r.w[2 * i + 1] = b.w[i]; } break;
    case M_PUNPCKLDQ: r.d[0] = a.d[0]; r.d[1] = b.d[0]; break;
    case M_PUNPCKHBW: for (int i = 0; i < 4; i++) { r.b[2 * i] = a.b[i + 4]; r.b[2 * i + 1] = b.b[i + 4]; } break;
    case M_PUNPCKHWD: for (int i = 0; i < 2; i++) { r.w[2 * i] = a.w[i + 2]; r.w[2 * i + 1] = b.w[i + 2]; } break;
    case M_PUNPCKHDQ: r.d[0] = a.d[1]; r.d[1] = b.d[1]; break;
    case M_PAVGB: for (int i = 0; i < 8; i++) r.b[i] = (uint8_t)((a.b[i] + b.b[i] + 1) >> 1); break;
    case M_PAVGW: for (int i = 0; i < 4; i++) r.w[i] = (uint16_t)((a.w[i] + b.w[i] + 1) >> 1); break;
    case M_PMAXSW: for (int i = 0; i < 4; i++) r.sw[i] = a.sw[i] > b.sw[i] ? a.sw[i] : b.sw[i]; break;
    case M_PMAXUB: for (int i = 0; i < 8; i++) r.b[i] = a.b[i] > b.b[i] ? a.b[i] : b.b[i]; break;
    case M_PMINSW: for (int i = 0; i < 4; i++) r.sw[i] = a.sw[i] < b.sw[i] ? a.sw[i] : b.sw[i]; break;
    case M_PMINUB: for (int i = 0; i < 8; i++) r.b[i] = a.b[i] < b.b[i] ? a.b[i] : b.b[i]; break;
    default: { /* PSADBW */
        unsigned s = 0;
        for (int i = 0; i < 8; i++) {
            s += (unsigned)std::abs(a.b[i] - b.b[i]);
        }
        r.q = s;
        break;
    }
    }
    return r.q;
}

/* the MMX operations above (aux): mm, mm/m64 or imm8 */
static bool mmx_op(NcFrame *f, const Op *o)
{
    const uint64_t y = mm_src(f, o->b);
    set_mm(f, o->a.reg, mmx_compute(o->aux, mm(f, o->a.reg), y));
    return true;
}

/* MOVQ / MOVD (aux: the size), either way, and MOVNTQ */
static bool mmx_mov(NcFrame *f, const Op *o)
{
    const Opnd &d = o->a, &s = o->b;
    if (d.kind == K_MEM) {
        const uint64_t v = mm(f, s.reg);
        const uint32_t a = ea(f, d);
        if (o->aux == 4) {
            nc_imem_wr32(a, (uint32_t)v);
        } else {
            nc_imem_wr64(a, v);
        }
        mmx_enter(f);
        return true;
    }
    if (d.size == 4) { /* MOVD r32, mm */
        const uint64_t v = mm(f, s.reg);
        mmx_enter(f);
        f->gregs[d.reg] = (uint32_t)v;
        return true;
    }
    uint64_t v;
    if (s.kind == K_REG && s.size == 4) {
        v = (uint32_t)f->gregs[s.reg];
    } else {
        v = mm_src(f, s);
        if (o->aux == 4) {
            v = (uint32_t)v;
        }
    }
    set_mm(f, d.reg, v);
    return true;
}

static bool emms(NcFrame *f, const Op *o)
{
    f->ftw = 0;
    return true;
}

static bool pshufw(NcFrame *f, const Op *o)
{
    V64 s, r;
    s.q = mm_src(f, o->b);
    const unsigned imm = o->c.disp;
    for (int i = 0; i < 4; i++) {
        r.w[i] = s.w[(imm >> (2 * i)) & 3];
    }
    set_mm(f, o->a.reg, r.q);
    return true;
}

static bool pextrw(NcFrame *f, const Op *o)
{
    V64 s;
    s.q = mm(f, o->b.reg);
    mmx_enter(f);
    f->gregs[o->a.reg] = s.w[o->c.disp & 3];
    return true;
}

static bool pinsrw(NcFrame *f, const Op *o)
{
    const uint16_t v = o->b.kind == K_MEM ? nc_imem_rd16(ea(f, o->b)) : (uint16_t)f->gregs[o->b.reg];
    V64 d;
    d.q = mm(f, o->a.reg);
    d.w[o->c.disp & 3] = v;
    set_mm(f, o->a.reg, d.q);
    return true;
}

static bool pmovmskb(NcFrame *f, const Op *o)
{
    V64 s;
    s.q = mm(f, o->b.reg);
    uint32_t m = 0;
    for (int i = 0; i < 8; i++) {
        m |= (uint32_t)(s.b[i] >> 7) << i;
    }
    mmx_enter(f);
    f->gregs[o->a.reg] = m;
    return true;
}

/* MASKMOVQ mm1, mm2: mm1's bytes to [EDI] where mm2's top bits are set */
static bool maskmovq(NcFrame *f, const Op *o)
{
    V64 d, m;
    d.q = mm(f, o->a.reg);
    m.q = mm(f, o->b.reg);
    uint32_t a = (uint32_t)f->gregs[NC_EDI];
    if (o->asize == 2) {
        a &= 0xFFFF;
    }
    if (o->a.flags & OPND_FS) {
        a += f->fs_base;
    }
    for (int i = 0; i < 8; i++) {
        if (m.b[i] & 0x80) {
            nc_imem_wr8(a + i, d.b[i]);
        }
    }
    mmx_enter(f);
    return true;
}

/* ----------------------------------------------------------------- SSE */

constexpr uint32_t QNAN_DEFAULT = 0xFFC00000u;
enum : uint32_t { MX_IE = 1, MX_DE = 2, MX_ZE = 4, MX_OE = 8, MX_UE = 16, MX_PE = 32, MX_FTZ = 0x8000 };

static inline float f32(uint32_t v)
{
    float x;
    memcpy(&x, &v, 4);
    return x;
}

static inline uint32_t u32(float x)
{
    uint32_t v;
    memcpy(&v, &x, 4);
    return v;
}

static inline bool nan32(uint32_t v)
{
    return (v & 0x7FFFFFFFu) > 0x7F800000u;
}

static inline bool snan32(uint32_t v)
{
    return nan32(v) && !(v & 0x00400000u);
}

static inline bool denormal32(uint32_t v)
{
    return (v & 0x7F800000u) == 0 && (v & 0x007FFFFFu);
}

/* MXCSR's rounding while an instruction computes (never around a guest access) */
struct Round {
    int old = -1;
    explicit Round(uint32_t mxcsr)
    {
        static const int modes[4] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
        const unsigned rc = (mxcsr >> 13) & 3;
        if (rc) {
            old = fegetround();
            fesetround(modes[rc]);
        }
    }
    ~Round()
    {
        if (old >= 0) {
            fesetround(old);
        }
    }
};

enum { S_ADD, S_SUB, S_MUL, S_DIV, S_MIN, S_MAX, S_SQRT, S_RCP, S_RSQRT };

/* one lane of an arithmetic operation; flags gets MXCSR's exception bits
 * (an invalid operation's IE before a denormal operand's DE; underflow's
 * tininess before rounding, as Intel's) */
static uint32_t sse_lane(unsigned op, uint32_t a, uint32_t b, uint32_t mxcsr, uint32_t &flags)
{
    switch (op) {
    case S_RCP: return nc_rcp_model(b);
    case S_RSQRT: return nc_rsqrt_model(b);
    case S_MIN:
    case S_MAX: {
        /* a NaN (invalid, a quiet one too) or two zeros: the second operand, as it is */
        if (nan32(a) || nan32(b)) {
            flags |= MX_IE;
        } else if (denormal32(a) || denormal32(b)) {
            flags |= MX_DE;
        }
        if (nan32(a) || nan32(b)) {
            return b;
        }
        const float x = f32(a), y = f32(b);
        return (op == S_MIN ? x < y : x > y) ? a : b;
    }
    case S_SQRT:
        if (nan32(b)) {
            if (snan32(b)) {
                flags |= MX_IE;
            }
            return b | 0x00400000u;
        }
        if ((b & 0x80000000u) && (b & 0x7FFFFFFFu)) {
            flags |= MX_IE;
            return QNAN_DEFAULT;
        }
        break;
    default:
        if (nan32(a) || nan32(b)) {
            if (snan32(a) || snan32(b)) {
                flags |= MX_IE;
            }
            return (nan32(a) ? a : b) | 0x00400000u;
        }
        break;
    }
    const float x = f32(a), y = f32(b);
    const double dx = x, dy = y;
    float r;
    double d, err;      /* the exact result (near enough for its range) and the error of r */
    {
        Round g(mxcsr);
        switch (op) {
        case S_ADD:
        case S_SUB: {
            const double by = op == S_ADD ? dy : -dy;
            r = op == S_ADD ? x + y : x - y;
            d = dx + by;
            const double bb = d - dx;
            err = ((dx - (d - bb)) + (by - bb)) + (d - (double)r);
            break;
        }
        case S_MUL:
            r = x * y;
            d = dx * dy;
            err = d - (double)r;
            break;
        case S_DIV:
            r = x / y;
            d = dx / dy;
            err = std::isfinite(r) && y != 0 ? std::fma(-(double)r, dy, dx) : 0;
            break;
        default:
            r = std::sqrt(y);
            d = std::sqrt(dy);
            err = std::isfinite(r) ? std::fma(-(double)r, (double)r, dy) : 0;
            break;
        }
    }
    uint32_t v = u32(r);
    if (nan32(v)) {
        flags |= MX_IE; /* inf - inf, 0 * inf, 0 / 0, inf / inf */
        return QNAN_DEFAULT;
    }
    if (op == S_DIV && y == 0 && !std::isinf(x)) {
        flags |= MX_ZE;
        return v;
    }
    if ((op != S_SQRT && denormal32(a)) || denormal32(b)) {
        flags |= MX_DE;
    }
    if ((op != S_SQRT && !std::isfinite(x)) || !std::isfinite(y)) {
        return v;
    }
    /* overflow after rounding: to infinity, or to the largest value where the
     * rounding goes toward zero and the exact result reaches 2^128 (between
     * the largest value and the next it rounds back: no overflow) */
    if (std::isinf(r) || (std::fabs(r) == 3.4028234663852886e38f && std::fabs(d) >= 0x1p128)) {
        flags |= MX_OE | MX_PE;
        return v;
    }
    const bool tiny = d != 0 && std::fabs(d) < 1.1754943508222875e-38;
    if (tiny && (mxcsr & MX_FTZ)) {
        flags |= MX_UE | MX_PE;
        return v & 0x80000000u;
    }
    if (err != 0) {
        flags |= MX_PE | (tiny ? MX_UE : 0);
    }
    return v;
}

/* an SSE source: an XMM register, or memory (16 bytes, or 4 for a scalar) */
static inline void xmm_src(const NcFrame *f, const Opnd &o, bool scalar, uint32_t *v)
{
    if (o.kind == K_MEM) {
        const uint32_t a = ea(f, o);
        if (scalar) {
            v[0] = nc_imem_rd32(a);
        } else if (o.size == 8) {
            const uint64_t q = nc_imem_rd64(a);
            memcpy(v, &q, 8);
        } else {
            mrd128(a, v);
        }
    } else {
        memcpy(v, f->xmm[o.reg], 16);
    }
}

/* ADDPS ... RSQRTSS (aux the operation, imm 1 scalar) */
static bool sse_arith(NcFrame *f, const Op *o)
{
    const bool scalar = o->imm & 1;
    uint32_t b[4], flags = 0;
    xmm_src(f, o->b, scalar, b);
    uint32_t *d = f->xmm[o->a.reg];
    uint32_t r[4];
    const unsigned n = scalar ? 1 : 4;
    for (unsigned i = 0; i < n; i++) {
        r[i] = sse_lane(o->aux, d[i], b[i], f->mxcsr, flags);
    }
    memcpy(d, r, 4 * n);
    f->mxcsr |= flags;
    return true;
}

/* CMPPS / CMPSS (imm 1 scalar; the predicate in c) */
static bool sse_cmp(NcFrame *f, const Op *o)
{
    const bool scalar = o->imm & 1;
    uint32_t b[4], flags = 0;
    xmm_src(f, o->b, scalar, b);
    uint32_t *d = f->xmm[o->a.reg];
    const unsigned pred = o->c.disp & 7;
    for (unsigned i = 0; i < (scalar ? 1u : 4u); i++) {
        const bool un = nan32(d[i]) || nan32(b[i]);
        if (snan32(d[i]) || snan32(b[i]) || (un && (pred == 1 || pred == 2 || pred == 5 || pred == 6))) {
            flags |= MX_IE;
        } else if (!un && (denormal32(d[i]) || denormal32(b[i]))) {
            flags |= MX_DE;
        }
        const float x = f32(d[i]), y = f32(b[i]);
        bool r;
        switch (pred) {
        case 0: r = !un && x == y; break;
        case 1: r = !un && x < y; break;
        case 2: r = !un && x <= y; break;
        case 3: r = un; break;
        case 4: r = un || x != y; break;
        case 5: r = un || !(x < y); break;
        case 6: r = un || !(x <= y); break;
        default: r = !un; break;
        }
        d[i] = r ? 0xFFFFFFFFu : 0;
    }
    f->mxcsr |= flags;
    return true;
}

/* COMISS / UCOMISS (aux 1: unordered quiet) */
static bool sse_comi(NcFrame *f, const Op *o)
{
    uint32_t b[4];
    xmm_src(f, o->b, true, b);
    const uint32_t a = f->xmm[o->a.reg][0];
    uint32_t fl;
    if (nan32(a) || nan32(b[0])) {
        if (!o->aux || snan32(a) || snan32(b[0])) {
            f->mxcsr |= MX_IE;
        }
        fl = NC_FL_ZF | NC_FL_PF | NC_FL_CF;
    } else {
        const float x = f32(a), y = f32(b[0]);
        fl = x > y ? 0 : x < y ? NC_FL_CF : NC_FL_ZF;
        if (denormal32(a) || denormal32(b[0])) {
            f->mxcsr |= MX_DE;
        }
    }
    nc_cc_set(f, NC_FL_ARITH, fl);
    return true;
}

/* ANDPS ANDNPS ORPS XORPS (aux 0-3) */
static bool sse_logic(NcFrame *f, const Op *o)
{
    uint32_t b[4];
    xmm_src(f, o->b, false, b);
    uint32_t *d = f->xmm[o->a.reg];
    for (int i = 0; i < 4; i++) {
        d[i] = o->aux == 0 ? d[i] & b[i] : o->aux == 1 ? ~d[i] & b[i] : o->aux == 2 ? d[i] | b[i] : d[i] ^ b[i];
    }
    return true;
}

/* UNPCKLPS (aux 0) / UNPCKHPS (aux 1), SHUFPS (aux 2, imm in c) */
static bool sse_shuffle(NcFrame *f, const Op *o)
{
    uint32_t b[4], a[4];
    xmm_src(f, o->b, false, b);
    memcpy(a, f->xmm[o->a.reg], 16);
    uint32_t *d = f->xmm[o->a.reg];
    if (o->aux == 2) {
        const unsigned imm = o->c.disp;
        d[0] = a[imm & 3];
        d[1] = a[(imm >> 2) & 3];
        d[2] = b[(imm >> 4) & 3];
        d[3] = b[(imm >> 6) & 3];
    } else {
        const unsigned h = o->aux ? 2 : 0;
        d[0] = a[h];
        d[1] = b[h];
        d[2] = a[h + 1];
        d[3] = b[h + 1];
    }
    return true;
}

/* MOVAPS MOVUPS MOVNTPS: 16 bytes either way */
static bool sse_mov(NcFrame *f, const Op *o)
{
    if (o->a.kind == K_MEM) {
        mwr128(ea(f, o->a), f->xmm[o->b.reg]);
    } else {
        uint32_t v[4];
        xmm_src(f, o->b, false, v);
        memcpy(f->xmm[o->a.reg], v, 16);
    }
    return true;
}

static bool movss(NcFrame *f, const Op *o)
{
    if (o->a.kind == K_MEM) {
        nc_imem_wr32(ea(f, o->a), f->xmm[o->b.reg][0]);
    } else if (o->b.kind == K_MEM) {
        const uint32_t v = nc_imem_rd32(ea(f, o->b));
        uint32_t *d = f->xmm[o->a.reg];
        d[0] = v;
        d[1] = d[2] = d[3] = 0;
    } else {
        f->xmm[o->a.reg][0] = f->xmm[o->b.reg][0];
    }
    return true;
}

/* MOVLPS (aux 0) / MOVHPS (aux 2) with memory; MOVHLPS (aux 1) / MOVLHPS (aux 3) */
static bool movlh(NcFrame *f, const Op *o)
{
    const unsigned half = (o->aux & 2) ? 2 : 0;
    if (o->a.kind == K_MEM) {
        uint64_t q;
        memcpy(&q, &f->xmm[o->b.reg][half], 8);
        nc_imem_wr64(ea(f, o->a), q);
        return true;
    }
    uint32_t *d = f->xmm[o->a.reg];
    if (o->b.kind == K_MEM) {
        const uint64_t q = nc_imem_rd64(ea(f, o->b));
        memcpy(&d[half], &q, 8);
    } else if (o->aux == 1) {
        memcpy(&d[0], &f->xmm[o->b.reg][2], 8);
    } else {
        memcpy(&d[2], &f->xmm[o->b.reg][0], 8);
    }
    return true;
}

static bool movmskps(NcFrame *f, const Op *o)
{
    const uint32_t *s = f->xmm[o->b.reg];
    f->gregs[o->a.reg] = (s[0] >> 31) | (s[1] >> 31) << 1 | (s[2] >> 31) << 2 | (s[3] >> 31) << 3;
    return true;
}

/* a float to a 32-bit integer: rounded (MXCSR's mode, or truncated), out of
 * range or a NaN 0x80000000 (IE) */
static uint32_t to_i32(float x, uint32_t mxcsr, bool trunc, uint32_t &flags)
{
    double r;
    if (trunc) {
        r = std::trunc((double)x);
    } else {
        Round g(mxcsr);
        r = std::nearbyint((double)x);
    }
    if (!(r >= -2147483648.0 && r < 2147483648.0)) {
        flags |= MX_IE;
        return 0x80000000u;
    }
    if (r != (double)x) {
        flags |= MX_PE;
    }
    return (uint32_t)(int32_t)r;
}

static uint32_t from_i32(int32_t v, uint32_t mxcsr, uint32_t &flags)
{
    Round g(mxcsr);
    const float r = (float)v;
    if ((double)r != (double)v) {
        flags |= MX_PE;
    }
    return u32(r);
}

/* CVTSI2SS CVTSS2SI CVTTSS2SI CVTPI2PS CVTPS2PI CVTTPS2PI (aux) */
enum { C_SI2SS, C_SS2SI, C_TSS2SI, C_PI2PS, C_PS2PI, C_TPS2PI };

static bool sse_cvt(NcFrame *f, const Op *o)
{
    uint32_t flags = 0;
    switch (o->aux) {
    case C_SI2SS: {
        const uint32_t v = o->b.kind == K_MEM ? nc_imem_rd32(ea(f, o->b)) : (uint32_t)f->gregs[o->b.reg];
        f->xmm[o->a.reg][0] = from_i32((int32_t)v, f->mxcsr, flags);
        break;
    }
    case C_SS2SI:
    case C_TSS2SI: {
        uint32_t s[4];
        xmm_src(f, o->b, true, s);
        f->gregs[o->a.reg] = to_i32(f32(s[0]), f->mxcsr, o->aux == C_TSS2SI, flags);
        break;
    }
    case C_PI2PS: {
        V64 v;
        v.q = mm_src(f, o->b);
        if (o->b.kind == K_REG) {
            mmx_enter(f);
        }
        f->xmm[o->a.reg][0] = from_i32(v.sd[0], f->mxcsr, flags);
        f->xmm[o->a.reg][1] = from_i32(v.sd[1], f->mxcsr, flags);
        break;
    }
    default: {
        uint32_t s[4];
        Opnd src = o->b;
        if (src.kind == K_MEM) {
            src.size = 8;
        }
        xmm_src(f, src, false, s);
        V64 v;
        v.d[0] = to_i32(f32(s[0]), f->mxcsr, o->aux == C_TPS2PI, flags);
        v.d[1] = to_i32(f32(s[1]), f->mxcsr, o->aux == C_TPS2PI, flags);
        set_mm(f, o->a.reg, v.q);
        break;
    }
    }
    f->mxcsr |= flags;
    return true;
}

static bool ldmxcsr(NcFrame *f, const Op *o)
{
    f->mxcsr = nc_imem_rd32(ea(f, o->a)) & 0xFFFF;
    return true;
}

static bool stmxcsr(NcFrame *f, const Op *o)
{
    nc_imem_wr32(ea(f, o->a), f->mxcsr);
    return true;
}

static bool is_class(const ZydisDecodedOperand &z, ZydisRegisterClass c)
{
    return z.type == ZYDIS_OPERAND_TYPE_REGISTER && ZydisRegisterGetClass(z.reg.value) == c;
}

} // namespace

bool decode_simd(const ZydisDecodedInstruction &in, const ZydisDecodedOperand *ops, Op &op)
{
    const unsigned nvis = in.operand_count_visible;
    /* MMX register operands only (SSE2's forms on XMM registers aren't a Pentium III's) */
    auto mmx2 = [&](unsigned m) {
        if (nvis < 2 || !is_class(ops[0], ZYDIS_REGCLASS_MMX) || is_class(ops[1], ZYDIS_REGCLASS_XMM)) {
            return false;
        }
        op.fn = mmx_op;
        op.aux = (uint16_t)m;
        return opnd(ops[0], op.a) && opnd(ops[1], op.b);
    };
    auto xmm2 = [&](OpFn fn, unsigned aux, bool scalar) {
        if (nvis < 2 || !is_class(ops[0], ZYDIS_REGCLASS_XMM) || in.encoding != ZYDIS_INSTRUCTION_ENCODING_LEGACY) {
            return false;
        }
        op.fn = fn;
        op.aux = (uint16_t)aux;
        op.imm = scalar;
        return opnd(ops[0], op.a) && opnd(ops[1], op.b) && (nvis < 3 || opnd(ops[2], op.c));
    };
    switch (in.mnemonic) {
    case ZYDIS_MNEMONIC_PADDB: return mmx2(M_PADDB);
    case ZYDIS_MNEMONIC_PADDW: return mmx2(M_PADDW);
    case ZYDIS_MNEMONIC_PADDD: return mmx2(M_PADDD);
    case ZYDIS_MNEMONIC_PADDSB: return mmx2(M_PADDSB);
    case ZYDIS_MNEMONIC_PADDSW: return mmx2(M_PADDSW);
    case ZYDIS_MNEMONIC_PADDUSB: return mmx2(M_PADDUSB);
    case ZYDIS_MNEMONIC_PADDUSW: return mmx2(M_PADDUSW);
    case ZYDIS_MNEMONIC_PSUBB: return mmx2(M_PSUBB);
    case ZYDIS_MNEMONIC_PSUBW: return mmx2(M_PSUBW);
    case ZYDIS_MNEMONIC_PSUBD: return mmx2(M_PSUBD);
    case ZYDIS_MNEMONIC_PSUBSB: return mmx2(M_PSUBSB);
    case ZYDIS_MNEMONIC_PSUBSW: return mmx2(M_PSUBSW);
    case ZYDIS_MNEMONIC_PSUBUSB: return mmx2(M_PSUBUSB);
    case ZYDIS_MNEMONIC_PSUBUSW: return mmx2(M_PSUBUSW);
    case ZYDIS_MNEMONIC_PMULLW: return mmx2(M_PMULLW);
    case ZYDIS_MNEMONIC_PMULHW: return mmx2(M_PMULHW);
    case ZYDIS_MNEMONIC_PMULHUW: return mmx2(M_PMULHUW);
    case ZYDIS_MNEMONIC_PMADDWD: return mmx2(M_PMADDWD);
    case ZYDIS_MNEMONIC_PCMPEQB: return mmx2(M_PCMPEQB);
    case ZYDIS_MNEMONIC_PCMPEQW: return mmx2(M_PCMPEQW);
    case ZYDIS_MNEMONIC_PCMPEQD: return mmx2(M_PCMPEQD);
    case ZYDIS_MNEMONIC_PCMPGTB: return mmx2(M_PCMPGTB);
    case ZYDIS_MNEMONIC_PCMPGTW: return mmx2(M_PCMPGTW);
    case ZYDIS_MNEMONIC_PCMPGTD: return mmx2(M_PCMPGTD);
    case ZYDIS_MNEMONIC_PAND: return mmx2(M_PAND);
    case ZYDIS_MNEMONIC_PANDN: return mmx2(M_PANDN);
    case ZYDIS_MNEMONIC_POR: return mmx2(M_POR);
    case ZYDIS_MNEMONIC_PXOR: return mmx2(M_PXOR);
    case ZYDIS_MNEMONIC_PSLLW: return mmx2(M_PSLLW);
    case ZYDIS_MNEMONIC_PSLLD: return mmx2(M_PSLLD);
    case ZYDIS_MNEMONIC_PSLLQ: return mmx2(M_PSLLQ);
    case ZYDIS_MNEMONIC_PSRLW: return mmx2(M_PSRLW);
    case ZYDIS_MNEMONIC_PSRLD: return mmx2(M_PSRLD);
    case ZYDIS_MNEMONIC_PSRLQ: return mmx2(M_PSRLQ);
    case ZYDIS_MNEMONIC_PSRAW: return mmx2(M_PSRAW);
    case ZYDIS_MNEMONIC_PSRAD: return mmx2(M_PSRAD);
    case ZYDIS_MNEMONIC_PACKSSWB: return mmx2(M_PACKSSWB);
    case ZYDIS_MNEMONIC_PACKSSDW: return mmx2(M_PACKSSDW);
    case ZYDIS_MNEMONIC_PACKUSWB: return mmx2(M_PACKUSWB);
    case ZYDIS_MNEMONIC_PUNPCKLBW: return mmx2(M_PUNPCKLBW);
    case ZYDIS_MNEMONIC_PUNPCKLWD: return mmx2(M_PUNPCKLWD);
    case ZYDIS_MNEMONIC_PUNPCKLDQ: return mmx2(M_PUNPCKLDQ);
    case ZYDIS_MNEMONIC_PUNPCKHBW: return mmx2(M_PUNPCKHBW);
    case ZYDIS_MNEMONIC_PUNPCKHWD: return mmx2(M_PUNPCKHWD);
    case ZYDIS_MNEMONIC_PUNPCKHDQ: return mmx2(M_PUNPCKHDQ);
    case ZYDIS_MNEMONIC_PAVGB: return mmx2(M_PAVGB);
    case ZYDIS_MNEMONIC_PAVGW: return mmx2(M_PAVGW);
    case ZYDIS_MNEMONIC_PMAXSW: return mmx2(M_PMAXSW);
    case ZYDIS_MNEMONIC_PMAXUB: return mmx2(M_PMAXUB);
    case ZYDIS_MNEMONIC_PMINSW: return mmx2(M_PMINSW);
    case ZYDIS_MNEMONIC_PMINUB: return mmx2(M_PMINUB);
    case ZYDIS_MNEMONIC_PSADBW: return mmx2(M_PSADBW);
    case ZYDIS_MNEMONIC_MOVQ:
    case ZYDIS_MNEMONIC_MOVD:
    case ZYDIS_MNEMONIC_MOVNTQ:
        if (nvis < 2 || is_class(ops[0], ZYDIS_REGCLASS_XMM) || is_class(ops[1], ZYDIS_REGCLASS_XMM)) {
            return false;
        }
        op.fn = mmx_mov;
        op.aux = in.mnemonic == ZYDIS_MNEMONIC_MOVD ? 4 : 8;
        return opnd(ops[0], op.a) && opnd(ops[1], op.b);
    case ZYDIS_MNEMONIC_EMMS: op.fn = emms; return true;
    case ZYDIS_MNEMONIC_PSHUFW: op.fn = pshufw; return nvis == 3 && opnd(ops[0], op.a) && opnd(ops[1], op.b) && opnd(ops[2], op.c);
    case ZYDIS_MNEMONIC_PEXTRW:
    case ZYDIS_MNEMONIC_PINSRW:
    case ZYDIS_MNEMONIC_PMOVMSKB: {
        const unsigned mmx_at = in.mnemonic == ZYDIS_MNEMONIC_PINSRW ? 0 : 1;
        if (nvis < 2 || !is_class(ops[mmx_at], ZYDIS_REGCLASS_MMX)) {
            return false;
        }
        op.fn = in.mnemonic == ZYDIS_MNEMONIC_PEXTRW ? pextrw : in.mnemonic == ZYDIS_MNEMONIC_PINSRW ? pinsrw : pmovmskb;
        return opnd(ops[0], op.a) && opnd(ops[1], op.b) && (nvis < 3 || opnd(ops[2], op.c));
    }
    case ZYDIS_MNEMONIC_MASKMOVQ:
        op.fn = maskmovq;
        if (!(opnd(ops[0], op.a) && opnd(ops[1], op.b))) {
            return false;
        }
        for (unsigned i = 0; i < in.operand_count; i++) {
            if (ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY && ops[i].mem.segment == ZYDIS_REGISTER_FS) {
                op.a.flags |= OPND_FS;
            }
        }
        return true;

    case ZYDIS_MNEMONIC_ADDPS: return xmm2(sse_arith, S_ADD, false);
    case ZYDIS_MNEMONIC_ADDSS: return xmm2(sse_arith, S_ADD, true);
    case ZYDIS_MNEMONIC_SUBPS: return xmm2(sse_arith, S_SUB, false);
    case ZYDIS_MNEMONIC_SUBSS: return xmm2(sse_arith, S_SUB, true);
    case ZYDIS_MNEMONIC_MULPS: return xmm2(sse_arith, S_MUL, false);
    case ZYDIS_MNEMONIC_MULSS: return xmm2(sse_arith, S_MUL, true);
    case ZYDIS_MNEMONIC_DIVPS: return xmm2(sse_arith, S_DIV, false);
    case ZYDIS_MNEMONIC_DIVSS: return xmm2(sse_arith, S_DIV, true);
    case ZYDIS_MNEMONIC_MINPS: return xmm2(sse_arith, S_MIN, false);
    case ZYDIS_MNEMONIC_MINSS: return xmm2(sse_arith, S_MIN, true);
    case ZYDIS_MNEMONIC_MAXPS: return xmm2(sse_arith, S_MAX, false);
    case ZYDIS_MNEMONIC_MAXSS: return xmm2(sse_arith, S_MAX, true);
    case ZYDIS_MNEMONIC_SQRTPS: return xmm2(sse_arith, S_SQRT, false);
    case ZYDIS_MNEMONIC_SQRTSS: return xmm2(sse_arith, S_SQRT, true);
    case ZYDIS_MNEMONIC_RCPPS: return xmm2(sse_arith, S_RCP, false);
    case ZYDIS_MNEMONIC_RCPSS: return xmm2(sse_arith, S_RCP, true);
    case ZYDIS_MNEMONIC_RSQRTPS: return xmm2(sse_arith, S_RSQRT, false);
    case ZYDIS_MNEMONIC_RSQRTSS: return xmm2(sse_arith, S_RSQRT, true);
    case ZYDIS_MNEMONIC_CMPPS: return xmm2(sse_cmp, 0, false) && nvis == 3;
    case ZYDIS_MNEMONIC_CMPSS: return xmm2(sse_cmp, 0, true) && nvis == 3;
    case ZYDIS_MNEMONIC_COMISS: return xmm2(sse_comi, 0, true);
    case ZYDIS_MNEMONIC_UCOMISS: return xmm2(sse_comi, 1, true);
    case ZYDIS_MNEMONIC_ANDPS: return xmm2(sse_logic, 0, false);
    case ZYDIS_MNEMONIC_ANDNPS: return xmm2(sse_logic, 1, false);
    case ZYDIS_MNEMONIC_ORPS: return xmm2(sse_logic, 2, false);
    case ZYDIS_MNEMONIC_XORPS: return xmm2(sse_logic, 3, false);
    case ZYDIS_MNEMONIC_UNPCKLPS: return xmm2(sse_shuffle, 0, false);
    case ZYDIS_MNEMONIC_UNPCKHPS: return xmm2(sse_shuffle, 1, false);
    case ZYDIS_MNEMONIC_SHUFPS: return xmm2(sse_shuffle, 2, false) && nvis == 3;
    case ZYDIS_MNEMONIC_MOVAPS:
    case ZYDIS_MNEMONIC_MOVUPS:
    case ZYDIS_MNEMONIC_MOVNTPS:
        if (in.encoding != ZYDIS_INSTRUCTION_ENCODING_LEGACY) {
            return false;
        }
        op.fn = sse_mov;
        return nvis == 2 && opnd(ops[0], op.a) && opnd(ops[1], op.b);
    case ZYDIS_MNEMONIC_MOVSS:
        if (in.encoding != ZYDIS_INSTRUCTION_ENCODING_LEGACY) {
            return false;
        }
        op.fn = movss;
        return nvis == 2 && opnd(ops[0], op.a) && opnd(ops[1], op.b);
    case ZYDIS_MNEMONIC_MOVLPS: case ZYDIS_MNEMONIC_MOVHPS: case ZYDIS_MNEMONIC_MOVHLPS: case ZYDIS_MNEMONIC_MOVLHPS:
        if (in.encoding != ZYDIS_INSTRUCTION_ENCODING_LEGACY) {
            return false;
        }
        op.fn = movlh;
        op.aux = in.mnemonic == ZYDIS_MNEMONIC_MOVLPS ? 0 : in.mnemonic == ZYDIS_MNEMONIC_MOVHLPS ? 1
               : in.mnemonic == ZYDIS_MNEMONIC_MOVHPS ? 2 : 3;
        return nvis == 2 && opnd(ops[0], op.a) && opnd(ops[1], op.b);
    case ZYDIS_MNEMONIC_MOVMSKPS:
        op.fn = movmskps;
        return in.encoding == ZYDIS_INSTRUCTION_ENCODING_LEGACY && nvis == 2 && opnd(ops[0], op.a) && opnd(ops[1], op.b);
    case ZYDIS_MNEMONIC_CVTSI2SS: case ZYDIS_MNEMONIC_CVTSS2SI: case ZYDIS_MNEMONIC_CVTTSS2SI:
    case ZYDIS_MNEMONIC_CVTPI2PS: case ZYDIS_MNEMONIC_CVTPS2PI: case ZYDIS_MNEMONIC_CVTTPS2PI:
        if (in.encoding != ZYDIS_INSTRUCTION_ENCODING_LEGACY) {
            return false;
        }
        op.fn = sse_cvt;
        switch (in.mnemonic) {
        case ZYDIS_MNEMONIC_CVTSI2SS: op.aux = C_SI2SS; break;
        case ZYDIS_MNEMONIC_CVTSS2SI: op.aux = C_SS2SI; break;
        case ZYDIS_MNEMONIC_CVTTSS2SI: op.aux = C_TSS2SI; break;
        case ZYDIS_MNEMONIC_CVTPI2PS: op.aux = C_PI2PS; break;
        case ZYDIS_MNEMONIC_CVTPS2PI: op.aux = C_PS2PI; break;
        default: op.aux = C_TPS2PI; break;
        }
        return nvis == 2 && opnd(ops[0], op.a) && opnd(ops[1], op.b);
    case ZYDIS_MNEMONIC_LDMXCSR: op.fn = ldmxcsr; return nvis == 1 && opnd(ops[0], op.a);
    case ZYDIS_MNEMONIC_STMXCSR: op.fn = stmxcsr; return nvis == 1 && opnd(ops[0], op.a);
    default:
        return false;
    }
}

} // namespace interp
