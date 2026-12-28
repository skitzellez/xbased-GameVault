/*
 * xbased native core — the AArch64 translator (native/cpu/a64) against the
 * interpreter (native/cpu/interp): random guest code, run by both from the
 * same state, compared.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Each case is a short random sequence of one group's instructions (Zydis
 * encodes them) and a HLT, with random registers, flags, x87 stack, SSE
 * registers and data. The translator runs it through the CPU (cpu.h), the
 * interpreter on a copy of the frame and memory; then the registers, the
 * flags (those the last instructions don't leave undefined), the x87 stack's
 * valid registers with TOP and the tag word, the condition codes, XMM0-7
 * (the sse group: MXCSR's exception flags too) and the data and stack areas
 * must be equal. The x87 groups run under a random control word's precision
 * and rounding.
 *
 *   a64diff [-v] [-f] [-w] [-k] [-n cases] [-s seed] [-c one case] [group...]
 *           -f: a small translation buffer, flushed all the time
 *           -w: every block checked (cpu.h grp_win), the data and stack
 *               areas' pages reached through a second view of them (three
 *               of four pages; the fourth as it is); not on Windows, whose
 *               pages are the guest's size
 *           -k: every block looks at its own code (cpu.h code_page), and a
 *               case's code replaces the last one's with no word of it
 *           XBASED_MEMBASE=high: the guest's addresses above a base of
 *               their own, as the app's where the low 4 GiB aren't free
 *               (always on macOS)
 *           A64DIFF_ONE=1: one instruction a case
 *           A64DIFF_FSWFL=1: the x87 status word's exception flags compared
 *           A64DIFF_SHOW=n: the first n failed cases shown (40)
 *           A64DIFF_TRIM=k: -c's case cut to its first k instructions
 *   a64diff -b [-p cpu]   kernels timed on both (ns an iteration), on one CPU
 *   groups: alu shift muldiv misc x87 x87t sse mmx string flow fault
 *
 * Exit code: the number of failed cases (at most 255).
 */
#include "native/cpu/cpu_common.h"
#include "native/cpu/interp/interp.h"
#include "native/core/fault_a64.h"

#ifdef _WIN32
#include <windows.h>
#endif
#include <Zydis/Zydis.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <fcntl.h>
#include <sys/sysctl.h>
#elif !defined(_WIN32)
#include <sys/auxv.h>
#include <sys/syscall.h>
#endif

#include <algorithm>
#include <cmath>
#include <ctime>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static bool g_verbose;

extern "C" {
volatile int g_nc_idle_waiting;
volatile int g_nc_in_sysop;
void nc_log(const char *tag, const char *fmt, ...)
{
    if (!g_verbose) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%s: ", tag);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}
}

/* the guest's areas (guest address = host address) */
#define CODE   0x10400000u
#define DATA   0x10500000u
#define STACK  0x10600000u
#define AREA   0x10000u
#define HOLE   0x10700000u /* a page no access is allowed to: the fault group's */
#define VIEW   0x10000000u /* -w: the data and stack areas' second view, this far above them */

/* the host address of guest address 0: 0, or a reservation's (XBASED_MEMBASE=high, macOS) */
static uint8_t *g_mb;
#define HOST(a) ((void *)(g_mb + (uint32_t)(a)))

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd()
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)g_rng;
}
static uint32_t rn(uint32_t n)
{
    return rnd() % n;
}

/* ------------------------------------------------------------- encoding */

struct Code {
    std::vector<uint8_t> bytes;
    std::vector<std::string> text;
    bool ok = true;
};

static ZydisEncoderOperand R(ZydisRegister r)
{
    ZydisEncoderOperand o {};
    o.type = ZYDIS_OPERAND_TYPE_REGISTER;
    o.reg.value = r;
    return o;
}
static ZydisEncoderOperand I(int64_t v)
{
    ZydisEncoderOperand o {};
    o.type = ZYDIS_OPERAND_TYPE_IMMEDIATE;
    o.imm.s = v;
    return o;
}
static ZydisEncoderOperand M(ZydisRegister base, int32_t disp, unsigned size, ZydisRegister index = ZYDIS_REGISTER_NONE,
                             unsigned scale = 0)
{
    ZydisEncoderOperand o {};
    o.type = ZYDIS_OPERAND_TYPE_MEMORY;
    o.mem.base = base;
    o.mem.index = index;
    o.mem.scale = (uint8_t)(index == ZYDIS_REGISTER_NONE ? 0 : scale);
    o.mem.displacement = disp;
    o.mem.size = (uint16_t)size;
    return o;
}

static void emit(Code &c, ZydisMnemonic m, std::initializer_list<ZydisEncoderOperand> ops,
                 ZydisInstructionAttributes prefixes = 0)
{
    ZydisEncoderRequest req {};
    req.machine_mode = ZYDIS_MACHINE_MODE_LEGACY_32;
    req.mnemonic = m;
    req.prefixes = prefixes;
    for (const auto &o : ops) {
        req.operands[req.operand_count++] = o;
    }
    uint8_t buf[ZYDIS_MAX_INSTRUCTION_LENGTH];
    ZyanUSize len = sizeof(buf);
    if (!ZYAN_SUCCESS(ZydisEncoderEncodeInstruction(&req, buf, &len))) {
        c.ok = false;
        c.text.push_back(std::string("(no encoding for ") + ZydisMnemonicGetString(m) + ")");
        return;
    }
    c.bytes.insert(c.bytes.end(), buf, buf + len);
    c.text.push_back("");
}

static void emit_raw(Code &c, std::initializer_list<uint8_t> b)
{
    c.bytes.insert(c.bytes.end(), b);
    c.text.push_back("");
}

/* the general registers a case may write: not EBX (the data pointer) or ESP */
static const ZydisRegister k_w32[] = {ZYDIS_REGISTER_EAX, ZYDIS_REGISTER_ECX, ZYDIS_REGISTER_EDX, ZYDIS_REGISTER_EBP,
                                      ZYDIS_REGISTER_ESI, ZYDIS_REGISTER_EDI};
static ZydisRegister r32() { return k_w32[rn(6)]; }
static ZydisRegister any32()
{
    static const ZydisRegister all[] = {ZYDIS_REGISTER_EAX, ZYDIS_REGISTER_ECX, ZYDIS_REGISTER_EDX, ZYDIS_REGISTER_EBX,
                                        ZYDIS_REGISTER_ESP, ZYDIS_REGISTER_EBP, ZYDIS_REGISTER_ESI, ZYDIS_REGISTER_EDI};
    return all[rn(8)];
}
static ZydisRegister r16() { return (ZydisRegister)(ZYDIS_REGISTER_AX + (k_w32[rn(6)] - ZYDIS_REGISTER_EAX)); }
static ZydisRegister r8()
{
    static const ZydisRegister b[] = {ZYDIS_REGISTER_AL, ZYDIS_REGISTER_CL, ZYDIS_REGISTER_DL, ZYDIS_REGISTER_AH,
                                      ZYDIS_REGISTER_CH, ZYDIS_REGISTER_DH};
    return b[rn(6)];
}
static ZydisRegister rsz(unsigned size)
{
    return size == 4 ? r32() : size == 2 ? r16() : r8();
}
/* a data operand: [EBX + disp], [ESP + disp], [EBX + 4*EBX - ...] (an index's scale) */
static ZydisEncoderOperand mem(unsigned size)
{
    switch (rn(3)) {
    case 0: return M(ZYDIS_REGISTER_EBX, (int32_t)rn(0x200) - 0x100, size);
    case 1: return M(ZYDIS_REGISTER_ESP, (int32_t)(16 + (rn(2) ? rn(0x40) * 4 : rn(0x700))), size);
    default: return M(ZYDIS_REGISTER_EBX, (int32_t)(0u - 4 * (DATA + 0x800)) + (int32_t)rn(0x100), size, ZYDIS_REGISTER_EBX, 4);
    }
}
static int64_t imm(unsigned size)
{
    const uint32_t v = rn(4) == 0 ? rn(16) : rnd();
    return size == 1 ? (int8_t)v : size == 2 ? (int16_t)v : (int32_t)v;
}

/* ------------------------------------------------------------ the groups */

static void g_alu(Code &c)
{
    static const ZydisMnemonic ops[] = {ZYDIS_MNEMONIC_ADD, ZYDIS_MNEMONIC_SUB, ZYDIS_MNEMONIC_ADC, ZYDIS_MNEMONIC_SBB,
                                        ZYDIS_MNEMONIC_AND, ZYDIS_MNEMONIC_OR, ZYDIS_MNEMONIC_XOR, ZYDIS_MNEMONIC_CMP,
                                        ZYDIS_MNEMONIC_TEST};
    const ZydisMnemonic m = ops[rn(9)];
    const unsigned size = rn(3) == 0 ? (rn(2) ? 1 : 2) : 4;
    switch (rn(4)) {
    case 0: emit(c, m, {R(rsz(size)), R(rsz(size))}); break;
    case 1: emit(c, m, {R(rsz(size)), I(imm(size))}); break;
    case 2: emit(c, m, {mem(size), m == ZYDIS_MNEMONIC_TEST ? R(rsz(size)) : (rn(2) ? R(rsz(size)) : I(imm(size)))}); break;
    default: emit(c, m == ZYDIS_MNEMONIC_TEST ? ZYDIS_MNEMONIC_CMP : m, {R(rsz(size)), mem(size)}); break;
    }
    switch (rn(6)) {
    case 0: emit(c, ZYDIS_MNEMONIC_INC, {R(rsz(size))}); break;
    case 1: emit(c, ZYDIS_MNEMONIC_DEC, {rn(2) ? R(rsz(size)) : mem(size)}); break;
    case 2: emit(c, ZYDIS_MNEMONIC_NEG, {R(rsz(size))}); break;
    case 3: emit(c, ZYDIS_MNEMONIC_NOT, {mem(size)}); break;
    default: break;
    }
}

static void g_shift(Code &c)
{
    static const ZydisMnemonic ops[] = {ZYDIS_MNEMONIC_SHL, ZYDIS_MNEMONIC_SHR, ZYDIS_MNEMONIC_SAR, ZYDIS_MNEMONIC_ROL,
                                        ZYDIS_MNEMONIC_ROR};
    const ZydisMnemonic m = ops[rn(5)];
    const unsigned size = rn(3) == 0 ? (rn(2) ? 1 : 2) : 4;
    const ZydisEncoderOperand d = rn(3) ? R(rsz(size)) : mem(size);
    switch (rn(3)) {
    case 0: emit(c, m, {d, I(1)}); break;
    case 1: emit(c, m, {d, I((int64_t)rn(size * 8))}); break;
    default: emit(c, m, {d, R(ZYDIS_REGISTER_CL)}); break;
    }
    if (rn(4) == 0) {
        emit(c, rn(2) ? ZYDIS_MNEMONIC_RCL : ZYDIS_MNEMONIC_RCR, {rn(2) ? R(rsz(size)) : mem(size), rn(2) ? I(1) : I(rn(size * 8))});
    }
    if (rn(3) == 0) {
        emit(c, rn(2) ? ZYDIS_MNEMONIC_SHLD : ZYDIS_MNEMONIC_SHRD,
             {R(r32()), R(r32()), rn(2) ? I((int64_t)(1 + rn(31))) : R(ZYDIS_REGISTER_CL)});
    }
}

static void g_muldiv(Code &c)
{
    switch (rn(6)) {
    case 0: emit(c, ZYDIS_MNEMONIC_IMUL, {R(r32()), R(r32())}); break;
    case 1: emit(c, ZYDIS_MNEMONIC_IMUL, {R(r32()), mem(4), I(imm(4))}); break;
    case 2: emit(c, rn(2) ? ZYDIS_MNEMONIC_MUL : ZYDIS_MNEMONIC_IMUL, {R(rn(2) ? ZYDIS_REGISTER_ECX : ZYDIS_REGISTER_ESI)}); break;
    case 3: emit(c, ZYDIS_MNEMONIC_IMUL, {R(r16()), R(r16())}); break;
    case 4:
        /* a division that fits: EDX below the divisor */
        emit(c, ZYDIS_MNEMONIC_MOV, {R(ZYDIS_REGISTER_EDX), I(rn(1000))});
        emit(c, ZYDIS_MNEMONIC_OR, {R(ZYDIS_REGISTER_ESI), I(0x40000000)});
        emit(c, ZYDIS_MNEMONIC_DIV, {R(ZYDIS_REGISTER_ESI)});
        break;
    default:
        emit(c, ZYDIS_MNEMONIC_CDQ, {});
        emit(c, ZYDIS_MNEMONIC_OR, {R(ZYDIS_REGISTER_ECX), I(0x10000)});
        emit(c, ZYDIS_MNEMONIC_IDIV, {R(ZYDIS_REGISTER_ECX)});
        break;
    }
}

static void g_misc(Code &c)
{
    const unsigned cc = rn(16);
    switch (rn(13)) {
    case 0: emit(c, (ZydisMnemonic)(ZYDIS_MNEMONIC_SETB), {R(r8())}); break;
    case 1: emit_raw(c, {0x0F, (uint8_t)(0x90 + cc), (uint8_t)(0xC0 + rn(3))}); break;          /* setcc al/cl/dl */
    case 2: emit_raw(c, {0x0F, (uint8_t)(0x40 + cc), (uint8_t)(0xC0 + rn(3) * 8 + rn(8))}); break; /* cmovcc */
    case 3: emit(c, ZYDIS_MNEMONIC_MOVZX, {R(r32()), rn(2) ? R(r8()) : mem(2)}); break;
    case 4: emit(c, ZYDIS_MNEMONIC_MOVSX, {R(r32()), rn(2) ? R(r16()) : mem(1)}); break;
    case 5: emit(c, ZYDIS_MNEMONIC_LEA, {R(r32()), M(any32() == ZYDIS_REGISTER_ESP ? ZYDIS_REGISTER_EAX : ZYDIS_REGISTER_EDX, (int32_t)rnd() % 5000, 4, ZYDIS_REGISTER_ECX, 1u << rn(4))}); break;
    case 6: emit(c, ZYDIS_MNEMONIC_XCHG, {R(r32()), rn(2) ? R(r32()) : mem(4)}); break;
    case 7: emit(c, rn(2) ? ZYDIS_MNEMONIC_BT : ZYDIS_MNEMONIC_BTS, {R(r32()), rn(2) ? R(r32()) : I(rn(32))}); break;
    case 8: emit(c, rn(2) ? ZYDIS_MNEMONIC_BSF : ZYDIS_MNEMONIC_BSR, {R(r32()), R(r32())}); break;
    case 9:
        emit(c, ZYDIS_MNEMONIC_PUSH, {R(r32())});
        emit(c, ZYDIS_MNEMONIC_POP, {R(r32())});
        break;
    case 10:
        switch (rn(4)) {
        case 0: emit(c, ZYDIS_MNEMONIC_SAHF, {}); break;
        case 1: emit(c, ZYDIS_MNEMONIC_LAHF, {}); break;
        case 2: emit(c, ZYDIS_MNEMONIC_PUSHFD, {}); emit(c, ZYDIS_MNEMONIC_POP, {R(r32())}); break;
        default: emit(c, ZYDIS_MNEMONIC_PUSH, {R(r32())}); emit(c, ZYDIS_MNEMONIC_POPFD, {}); break;
        }
        break;
    case 11:
        /* equal half the time: EAX first copied from the destination */
        if (rn(2)) {
            emit(c, ZYDIS_MNEMONIC_MOV, {R(ZYDIS_REGISTER_EAX), rn(2) ? R(ZYDIS_REGISTER_EDX) : mem(4)});
        }
        emit(c, ZYDIS_MNEMONIC_CMPXCHG, {rn(2) ? R(ZYDIS_REGISTER_EDX) : mem(4), R(r32())});
        break;
    default: emit(c, rn(2) ? ZYDIS_MNEMONIC_CMC : ZYDIS_MNEMONIC_STC, {}); break;
    }
}

/* the x87: the stack's depth kept between 1 and 7 */
static int g_depth;
static int g_maybe; /* pushes that may not have been (FSINCOS, FPTAN past 2^63: C2, nothing pushed) */

static ZydisEncoderOperand st(unsigned i)
{
    return R((ZydisRegister)(ZYDIS_REGISTER_ST0 + i));
}

static void g_x87(Code &c)
{
    const unsigned k = rn(16);
    const unsigned si = rn((unsigned)g_depth);
    if (g_depth < 7 && k < 4) {
        switch (k) {
        case 0: emit(c, ZYDIS_MNEMONIC_FLD, {M(ZYDIS_REGISTER_EBX, (int32_t)rn(16) * 8, rn(2) ? 4 : 8)}); break;
        case 1: emit(c, ZYDIS_MNEMONIC_FLD, {st(si)}); break;
        case 2: emit(c, ZYDIS_MNEMONIC_FILD, {M(ZYDIS_REGISTER_EBX, 0x200 + (int32_t)rn(16) * 8, 2u << rn(3))}); break;
        default: emit(c, rn(2) ? ZYDIS_MNEMONIC_FLD1 : ZYDIS_MNEMONIC_FLDPI, {}); break;
        }
        g_depth++;
        return;
    }
    static const ZydisMnemonic ar[] = {ZYDIS_MNEMONIC_FADD, ZYDIS_MNEMONIC_FSUB, ZYDIS_MNEMONIC_FSUBR, ZYDIS_MNEMONIC_FMUL,
                                       ZYDIS_MNEMONIC_FDIV, ZYDIS_MNEMONIC_FDIVR};
    static const ZydisMnemonic arp[] = {ZYDIS_MNEMONIC_FADDP, ZYDIS_MNEMONIC_FSUBP, ZYDIS_MNEMONIC_FSUBRP,
                                        ZYDIS_MNEMONIC_FMULP, ZYDIS_MNEMONIC_FDIVP, ZYDIS_MNEMONIC_FDIVRP};
    switch (k) {
    case 4: emit(c, ar[rn(6)], {st(0), M(ZYDIS_REGISTER_EBX, (int32_t)rn(16) * 8, rn(2) ? 4 : 8)}); break;
    case 5: emit(c, ar[rn(6)], {st(0), st(si)}); break;
    case 6: emit(c, ar[rn(6)], {st(si), st(0)}); break;
    case 7:
        if (g_depth > 1) {
            emit(c, arp[rn(6)], {st(1 + rn((unsigned)g_depth - 1)), st(0)});
            g_depth--;
        }
        break;
    case 8: emit(c, rn(2) ? ZYDIS_MNEMONIC_FCHS : ZYDIS_MNEMONIC_FABS, {}); break;
    case 9: emit(c, ZYDIS_MNEMONIC_FXCH, {st(0), st(si)}); break;
    case 10:
        emit(c, rn(2) ? ZYDIS_MNEMONIC_FCOM : ZYDIS_MNEMONIC_FUCOM, {st(0), st(si)});
        emit(c, ZYDIS_MNEMONIC_FNSTSW, {R(ZYDIS_REGISTER_AX)});
        break;
    case 11:
        emit(c, rn(2) ? ZYDIS_MNEMONIC_FCOMI : ZYDIS_MNEMONIC_FUCOMI, {st(0), st(si)});
        break;
    case 12:
        if (g_depth > 1) {
            const bool p = rn(2);
            emit(c, p ? ZYDIS_MNEMONIC_FSTP : ZYDIS_MNEMONIC_FST, {M(ZYDIS_REGISTER_EBX, 0x400 + (int32_t)rn(16) * 8, rn(2) ? 4 : 8)});
            g_depth -= p;
        }
        break;
    case 13:
        if (g_depth > 1) {
            emit(c, ZYDIS_MNEMONIC_FISTP, {M(ZYDIS_REGISTER_EBX, 0x400 + (int32_t)rn(16) * 8, 2u << rn(3))});
            g_depth--;
        }
        break;
    case 14: emit(c, ZYDIS_MNEMONIC_FSQRT, {}); break;
    default:
        if (g_depth > 1) {
            if (rn(4)) {
                emit(c, ZYDIS_MNEMONIC_FSTP, {st(si)});
            } else {
                emit(c, ZYDIS_MNEMONIC_FFREEP, {st(0)});
            }
            g_depth--;
        }
        break;
    }
}

/* the x87's transcendentals and the rest the interpreter runs in place,
 * among translated loads, stores and exchanges; the status word after */
static void g_x87t(Code &c)
{
    static const ZydisMnemonic unary[] = {ZYDIS_MNEMONIC_FSIN, ZYDIS_MNEMONIC_FCOS, ZYDIS_MNEMONIC_F2XM1};
    static const ZydisMnemonic native[] = {ZYDIS_MNEMONIC_FRNDINT, ZYDIS_MNEMONIC_FSQRT, ZYDIS_MNEMONIC_FCHS};
    static const ZydisMnemonic push[] = {ZYDIS_MNEMONIC_FSINCOS, ZYDIS_MNEMONIC_FPTAN, ZYDIS_MNEMONIC_FXTRACT};
    static const ZydisMnemonic pop[] = {ZYDIS_MNEMONIC_FPATAN, ZYDIS_MNEMONIC_FYL2X, ZYDIS_MNEMONIC_FYL2XP1};
    static const ZydisMnemonic two[] = {ZYDIS_MNEMONIC_FSCALE, ZYDIS_MNEMONIC_FPREM, ZYDIS_MNEMONIC_FPREM1};
    const unsigned si = rn((unsigned)g_depth);
    bool interp = false;
    switch (rn(8)) {
    case 0:
        if (g_depth + g_maybe < 7) {
            emit(c, ZYDIS_MNEMONIC_FLD, {M(ZYDIS_REGISTER_EBX, (int32_t)rn(16) * 8, 8)});
            g_depth++;
        }
        break;
    case 1: emit(c, ZYDIS_MNEMONIC_FXCH, {st(0), st(si)}); break;
    case 2:
        if (rn(3)) {
            emit(c, unary[rn(3)], {});
            interp = true;
        } else {
            emit(c, native[rn(3)], {}); /* (their C1 and PE aren't modelled: not checked) */
        }
        break;
    case 3:
        if (g_depth + g_maybe < 7) {
            const ZydisMnemonic m = push[rn(3)];
            emit(c, m, {});
            if (m == ZYDIS_MNEMONIC_FXTRACT) {
                g_depth++;
            } else {
                g_maybe++;
            }
            interp = true;
        }
        break;
    case 4:
        if (g_depth >= 2) {
            emit(c, pop[rn(3)], {});
            g_depth--;
            interp = true;
        }
        break;
    case 5:
        if (g_depth >= 2) {
            emit(c, two[rn(3)], {});
            interp = true;
        }
        break;
    case 6:
        if (g_depth > 1) {
            emit(c, ZYDIS_MNEMONIC_FSTP, {M(ZYDIS_REGISTER_EBX, 0x400 + (int32_t)rn(16) * 8, 8)});
            g_depth--;
        }
        break;
    default:
        emit(c, ZYDIS_MNEMONIC_FST, {M(ZYDIS_REGISTER_EBX, 0x400 + (int32_t)rn(16) * 8, rn(2) ? 4 : 8)});
        break;
    }
    if (interp && rn(2)) {
        /* its condition codes C0-C3 (C1 and C2 included), kept: the exception
         * bits are the interpreter's alone (translated loads and stores set none) */
        emit(c, ZYDIS_MNEMONIC_FNSTSW, {R(ZYDIS_REGISTER_AX)});
        emit(c, ZYDIS_MNEMONIC_AND, {R(ZYDIS_REGISTER_EAX), I(0x4700)});
        emit(c, ZYDIS_MNEMONIC_MOV, {M(ZYDIS_REGISTER_EBX, 0x600 + (int32_t)c.bytes.size(), 4), R(ZYDIS_REGISTER_EAX)});
    }
}

static ZydisEncoderOperand xmm(unsigned i)
{
    return R((ZydisRegister)(ZYDIS_REGISTER_XMM0 + i));
}

static void g_sse(Code &c)
{
    static const ZydisMnemonic ps[] = {ZYDIS_MNEMONIC_ADDPS, ZYDIS_MNEMONIC_SUBPS, ZYDIS_MNEMONIC_MULPS,
                                       ZYDIS_MNEMONIC_DIVPS, ZYDIS_MNEMONIC_MINPS, ZYDIS_MNEMONIC_MAXPS,
                                       ZYDIS_MNEMONIC_ANDPS, ZYDIS_MNEMONIC_ORPS, ZYDIS_MNEMONIC_XORPS,
                                       ZYDIS_MNEMONIC_ANDNPS, ZYDIS_MNEMONIC_UNPCKLPS, ZYDIS_MNEMONIC_UNPCKHPS,
                                       ZYDIS_MNEMONIC_SQRTPS, ZYDIS_MNEMONIC_RCPPS, ZYDIS_MNEMONIC_RSQRTPS};
    static const ZydisMnemonic ss[] = {ZYDIS_MNEMONIC_ADDSS, ZYDIS_MNEMONIC_SUBSS, ZYDIS_MNEMONIC_MULSS,
                                       ZYDIS_MNEMONIC_DIVSS, ZYDIS_MNEMONIC_MINSS, ZYDIS_MNEMONIC_MAXSS,
                                       ZYDIS_MNEMONIC_SQRTSS, ZYDIS_MNEMONIC_RCPSS, ZYDIS_MNEMONIC_RSQRTSS};
    const unsigned d = rn(8), s = rn(8);
    switch (rn(12)) {
    case 0: case 1: emit(c, ps[rn(15)], {xmm(d), xmm(s)}); break;
    case 2: emit(c, ps[rn(15)], {xmm(d), M(ZYDIS_REGISTER_EBX, (int32_t)rn(16) * 16, 16)}); break;
    case 3: emit(c, ss[rn(9)], {xmm(d), rn(2) ? xmm(s) : M(ZYDIS_REGISTER_EBX, (int32_t)rn(64) * 4, 4)}); break;
    case 4: emit(c, rn(2) ? ZYDIS_MNEMONIC_MOVAPS : ZYDIS_MNEMONIC_MOVUPS,
                 {rn(2) ? xmm(d) : M(ZYDIS_REGISTER_EBX, 0x400 + (int32_t)rn(16) * 16, 16), xmm(s)}); break;
    case 5: emit(c, ZYDIS_MNEMONIC_MOVSS, {xmm(d), rn(2) ? xmm(s) : M(ZYDIS_REGISTER_EBX, (int32_t)rn(64) * 4, 4)}); break;
    case 6: emit(c, ZYDIS_MNEMONIC_SHUFPS, {xmm(d), xmm(s), I(rn(256))}); break;
    case 7: emit(c, rn(2) ? ZYDIS_MNEMONIC_CMPPS : ZYDIS_MNEMONIC_CMPSS, {xmm(d), xmm(s), I(rn(8))}); break;
    case 8: emit(c, rn(2) ? ZYDIS_MNEMONIC_COMISS : ZYDIS_MNEMONIC_UCOMISS, {xmm(d), xmm(s)}); break;
    case 9: emit(c, rn(2) ? ZYDIS_MNEMONIC_CVTTSS2SI : ZYDIS_MNEMONIC_CVTSS2SI, {R(r32()), xmm(s)}); break;
    case 10: emit(c, ZYDIS_MNEMONIC_CVTSI2SS, {xmm(d), R(any32())}); break;
    default:
        switch (rn(4)) {
        case 0: emit(c, ZYDIS_MNEMONIC_MOVHLPS, {xmm(d), xmm(s)}); break;
        case 1: emit(c, ZYDIS_MNEMONIC_MOVLHPS, {xmm(d), xmm(s)}); break;
        case 2: emit(c, rn(2) ? ZYDIS_MNEMONIC_MOVLPS : ZYDIS_MNEMONIC_MOVHPS, {xmm(d), M(ZYDIS_REGISTER_EBX, (int32_t)rn(32) * 8, 8)}); break;
        default: emit(c, ZYDIS_MNEMONIC_MOVMSKPS, {R(r32()), xmm(s)}); break;
        }
        break;
    }
}

static ZydisEncoderOperand mm(unsigned i)
{
    return R((ZydisRegister)(ZYDIS_REGISTER_MM0 + i));
}

static void g_mmx(Code &c)
{
    static const ZydisMnemonic ops[] = {
        ZYDIS_MNEMONIC_PADDB, ZYDIS_MNEMONIC_PADDW, ZYDIS_MNEMONIC_PADDD, ZYDIS_MNEMONIC_PADDSB, ZYDIS_MNEMONIC_PADDSW,
        ZYDIS_MNEMONIC_PADDUSB, ZYDIS_MNEMONIC_PADDUSW, ZYDIS_MNEMONIC_PSUBB, ZYDIS_MNEMONIC_PSUBW, ZYDIS_MNEMONIC_PSUBD,
        ZYDIS_MNEMONIC_PSUBSB, ZYDIS_MNEMONIC_PSUBSW, ZYDIS_MNEMONIC_PSUBUSB, ZYDIS_MNEMONIC_PSUBUSW, ZYDIS_MNEMONIC_PMULLW,
        ZYDIS_MNEMONIC_PMULHW, ZYDIS_MNEMONIC_PMULHUW, ZYDIS_MNEMONIC_PMADDWD, ZYDIS_MNEMONIC_PAND, ZYDIS_MNEMONIC_POR,
        ZYDIS_MNEMONIC_PXOR, ZYDIS_MNEMONIC_PANDN, ZYDIS_MNEMONIC_PCMPEQB, ZYDIS_MNEMONIC_PCMPEQW, ZYDIS_MNEMONIC_PCMPEQD,
        ZYDIS_MNEMONIC_PCMPGTB, ZYDIS_MNEMONIC_PCMPGTW, ZYDIS_MNEMONIC_PCMPGTD, ZYDIS_MNEMONIC_PUNPCKLBW,
        ZYDIS_MNEMONIC_PUNPCKLWD, ZYDIS_MNEMONIC_PUNPCKLDQ, ZYDIS_MNEMONIC_PUNPCKHBW, ZYDIS_MNEMONIC_PUNPCKHWD,
        ZYDIS_MNEMONIC_PUNPCKHDQ, ZYDIS_MNEMONIC_PACKSSWB, ZYDIS_MNEMONIC_PACKSSDW, ZYDIS_MNEMONIC_PACKUSWB,
        ZYDIS_MNEMONIC_PAVGB, ZYDIS_MNEMONIC_PAVGW, ZYDIS_MNEMONIC_PMINUB, ZYDIS_MNEMONIC_PMAXUB, ZYDIS_MNEMONIC_PMINSW,
        ZYDIS_MNEMONIC_PMAXSW, ZYDIS_MNEMONIC_PSADBW};
    static const ZydisMnemonic sh[] = {ZYDIS_MNEMONIC_PSLLW, ZYDIS_MNEMONIC_PSLLD, ZYDIS_MNEMONIC_PSLLQ,
                                       ZYDIS_MNEMONIC_PSRLW, ZYDIS_MNEMONIC_PSRLD, ZYDIS_MNEMONIC_PSRLQ,
                                       ZYDIS_MNEMONIC_PSRAW, ZYDIS_MNEMONIC_PSRAD};
    const unsigned d = rn(8), s = rn(8);
    switch (rn(10)) {
    case 0: case 1: case 2: emit(c, ops[rn(44)], {mm(d), mm(s)}); break;
    case 3: emit(c, ops[rn(44)], {mm(d), M(ZYDIS_REGISTER_EBX, (int32_t)rn(64) * 8, 8)}); break;
    case 4: emit(c, sh[rn(8)], {mm(d), rn(3) ? I(rn(70)) : mm(s)}); break;
    case 5:
        switch (rn(4)) {
        case 0: emit(c, ZYDIS_MNEMONIC_MOVD, {mm(d), R(any32())}); break;
        case 1: emit(c, ZYDIS_MNEMONIC_MOVD, {R(r32()), mm(s)}); break;
        case 2: emit(c, ZYDIS_MNEMONIC_MOVQ, {mm(d), M(ZYDIS_REGISTER_EBX, (int32_t)rn(64) * 8, 8)}); break;
        default: emit(c, ZYDIS_MNEMONIC_MOVQ, {M(ZYDIS_REGISTER_EBX, 0x400 + (int32_t)rn(64) * 8, 8), mm(s)}); break;
        }
        break;
    case 6: emit(c, ZYDIS_MNEMONIC_PSHUFW, {mm(d), mm(s), I(rn(256))}); break;
    case 7: emit(c, rn(2) ? ZYDIS_MNEMONIC_PEXTRW : ZYDIS_MNEMONIC_PINSRW, rn(2) ? std::initializer_list<ZydisEncoderOperand>{R(r32()), mm(s), I(rn(4))} : std::initializer_list<ZydisEncoderOperand>{mm(d), R(r32()), I(rn(4))}); break;
    case 8: emit(c, ZYDIS_MNEMONIC_PMOVMSKB, {R(r32()), mm(s)}); break;
    default:
        switch (rn(3)) {
        case 0: emit(c, ZYDIS_MNEMONIC_CVTPI2PS, {xmm(rn(8)), mm(s)}); break;
        case 1: emit(c, ZYDIS_MNEMONIC_CVTPS2PI, {mm(d), xmm(rn(8))}); break;
        default: emit(c, ZYDIS_MNEMONIC_CVTTPS2PI, {mm(d), xmm(rn(8))}); break;
        }
        break;
    }
    if (rn(12) == 0) {
        emit(c, ZYDIS_MNEMONIC_EMMS, {});
    }
}

/* REP string instructions on the data area: ESI and EDI in it, a short count */
static void g_string(Code &c)
{
    static const uint8_t ops[] = {0xA4, 0xA5, 0xAA, 0xAB, 0xAC, 0xAD, 0xA6, 0xA7, 0xAE, 0xAF};
    emit(c, ZYDIS_MNEMONIC_LEA, {R(ZYDIS_REGISTER_ESI), M(ZYDIS_REGISTER_EBX, (int32_t)rn(0x400) - 0x200, 4)});
    emit(c, ZYDIS_MNEMONIC_LEA, {R(ZYDIS_REGISTER_EDI), M(ZYDIS_REGISTER_EBX, (int32_t)rn(0x400) - 0x200, 4)});
    emit(c, ZYDIS_MNEMONIC_MOV, {R(ZYDIS_REGISTER_ECX), I(rn(40))});
    emit_raw(c, {(uint8_t)(rn(5) ? 0xFC : 0xFD)}); /* CLD / STD (the interpreter's) */
    const uint8_t op = ops[rn(10)];
    const bool cmp = op == 0xA6 || op == 0xA7 || op == 0xAE || op == 0xAF;
    if (cmp && rn(2)) {
        /* something equal to find: the source copied over the destination in part */
        emit(c, ZYDIS_MNEMONIC_MOV, {R(ZYDIS_REGISTER_EAX), M(ZYDIS_REGISTER_ESI, 0, 4)});
        emit(c, ZYDIS_MNEMONIC_MOV, {M(ZYDIS_REGISTER_EDI, (int32_t)rn(8), 4), R(ZYDIS_REGISTER_EAX)});
    }
    const uint8_t rep = cmp ? (rn(2) ? 0xF3 : 0xF2) : 0xF3;
    if (op == 0xAC || op == 0xAD || rn(4) == 0) {
        emit_raw(c, {op});
    } else if (rn(3) == 0) {
        emit_raw(c, {0x66, rep, op});
    } else {
        emit_raw(c, {rep, op});
    }
    emit_raw(c, {0xFC});
}

/* branches inside the case: a Jcc over an instruction, LOOP, JECXZ, a CALL and its RET */
static void g_flow(Code &c)
{
    Code inner;
    switch (rn(4)) {
    case 0: {
        g_alu(c);
        g_alu(inner);
        if (!inner.ok || inner.bytes.size() > 120) {
            break;
        }
        emit_raw(c, {(uint8_t)(0x70 + rn(16)), (uint8_t)inner.bytes.size()});
        c.bytes.insert(c.bytes.end(), inner.bytes.begin(), inner.bytes.end());
        c.text.insert(c.text.end(), inner.text.begin(), inner.text.end());
        break;
    }
    case 1:
        /* mov ecx, n; L: add eax, edx; loop L (or jecxz past it) */
        emit(c, ZYDIS_MNEMONIC_MOV, {R(ZYDIS_REGISTER_ECX), I(rn(6))});
        emit_raw(c, {0xE3, 0x04});     /* jecxz past the loop (a count of 0 would go 4G times) */
        emit_raw(c, {0x01, 0xD0});     /* add eax, edx */
        emit_raw(c, {(uint8_t)(0xE0 + rn(3)), 0xFC}); /* loopne/loope/loop back to the add */
        break;
    case 2: {
        /* call L; jmp past; L: <alu>; ret */
        g_alu(inner);
        if (!inner.ok || inner.bytes.size() > 100) {
            break;
        }
        emit_raw(c, {0xE8, 2, 0, 0, 0});                                   /* call over the jmp */
        emit_raw(c, {0xEB, (uint8_t)(inner.bytes.size() + 1)});            /* jmp past the routine */
        c.bytes.insert(c.bytes.end(), inner.bytes.begin(), inner.bytes.end());
        c.text.insert(c.text.end(), inner.text.begin(), inner.text.end());
        emit_raw(c, {0xC3});
        break;
    }
    default:
        /* a computed jump: to the next instruction through a register */
        emit_raw(c, {0xE8, 0, 0, 0, 0}); /* call $+5 */
        emit_raw(c, {0x58});             /* pop eax */
        emit_raw(c, {0x83, 0xC0, 0x06}); /* add eax, 6: past the jmp */
        emit_raw(c, {0xFF, 0xE0});       /* jmp eax */
        break;
    }
}

/* some of another group's code, then an access to the hole (a guest page
 * fault: the frame there is compared), then more */
static uint32_t g_fault_off;  /* the faulting instruction's offset in the case */
static unsigned g_fault_which; /* the group its code is from (5: MMX) */
static void g_fault(Code &c)
{
    static void (*const gens[])(Code &) = {g_alu, g_shift, g_misc, g_x87, g_sse, g_mmx};
    static unsigned which;
    if (c.bytes.empty()) {
        g_fault_off = UINT32_MAX;
        which = rn(6);
        g_fault_which = which;
    }
    gens[which](c);
    if (g_fault_off == UINT32_MAX && rn(2)) {
        g_fault_off = (uint32_t)c.bytes.size();
        switch (rn(6)) {
        case 0: emit(c, ZYDIS_MNEMONIC_MOV, {R(r32()), M(ZYDIS_REGISTER_NONE, (int32_t)(HOLE + rn(0x100)), 4)}); break;
        case 1: emit(c, ZYDIS_MNEMONIC_ADD, {M(ZYDIS_REGISTER_NONE, (int32_t)(HOLE + rn(0x100)), 4), R(r32())}); break;
        case 2: emit(c, ZYDIS_MNEMONIC_PUSH, {M(ZYDIS_REGISTER_NONE, (int32_t)HOLE, 4)}); break;
        case 3: emit(c, ZYDIS_MNEMONIC_MOVAPS, {xmm(rn(8)), M(ZYDIS_REGISTER_NONE, (int32_t)HOLE, 16)}); break;
        case 4: emit(c, ZYDIS_MNEMONIC_FADD, {st(0), M(ZYDIS_REGISTER_NONE, (int32_t)HOLE, 8)}); break;
        default: emit(c, ZYDIS_MNEMONIC_MOVQ, {mm(rn(8)), M(ZYDIS_REGISTER_NONE, (int32_t)HOLE, 8)}); break;
        }
    }
}

struct Group {
    const char *name;
    void (*gen)(Code &);
};
static const Group k_groups[] = {{"alu", g_alu}, {"shift", g_shift}, {"muldiv", g_muldiv},
                                 {"misc", g_misc}, {"x87", g_x87}, {"x87t", g_x87t}, {"sse", g_sse}, {"mmx", g_mmx},
                                 {"string", g_string}, {"flow", g_flow}, {"fault", g_fault}};

/* ----------------------------------------------------------- the states */

static bool g_specials; /* x87 values from the edges: NaNs, infinities, denormals, past 2^63 */
/* SSE cases: lanes from the edges too (signalling NaNs, the largest and the
 * smallest values) and MXCSR's exception flags compared */
static bool g_sse_case;
static bool g_afp; /* the translator's FEAT_AFP (cpu/a64/jit.cpp), XBASED_A64_FEAT=-afp honoured */
/* x87 cases: the status word's exception flags compared too (A64DIFF_FSWFL=1;
 * not by default: the translator's x87 computes in doubles, under the single
 * precision control with a double's exponent range, and without FEAT_AFP
 * finds a result tiny before rounding, x86 after) */
static bool g_fsw_flags;

static bool host_afp()
{
#if defined(__APPLE__)
    int v = 0;
    size_t n = sizeof(v);
    if (sysctlbyname("hw.optional.arm.FEAT_AFP", &v, &n, nullptr, 0) != 0) {
        v = 0;
    }
#elif defined(_WIN32)
    const int v = 0;    /* (the translator leaves it alone there) */
#else
#ifndef HWCAP2_AFP
#define HWCAP2_AFP (1ul << 20)
#endif
    const int v = (getauxval(AT_HWCAP2) & HWCAP2_AFP) != 0;
#endif
    const char *e = getenv("XBASED_A64_FEAT");
    return v && !(e && strstr(e, "-afp"));
}

static double rnd_double()
{
    if (g_specials && rn(3) == 0) {
        static const double edge[] = {INFINITY, -INFINITY, NAN, -NAN, 5e-320, -2e-310, 1e19, -3e20, 9.3e18,
                                      1e300, -1e-300, 3.14159265358979, -1.5707963267949, 1.0, -1.0, 0.5};
        return edge[rn(16)];
    }
    switch (rn(10)) {
    case 0: return 0.0;
    case 1: return -0.0;
    case 2: return (double)(int32_t)rnd();
    case 3: return std::ldexp((double)(rnd() & 0xFFFF), (int)rn(40) - 20);
    default: return ((double)(int32_t)rnd() / 65536.0) * (rn(2) ? 1.0 : 1e-3);
    }
}
static float rnd_float()
{
    switch (rn(16)) {
    case 0: return 0.0f;
    case 1: return -0.0f;
    case 2: return INFINITY;
    case 3: return NAN;
    case 4: return 1e-40f;
    default: return (float)rnd_double();
    }
}

static void random_frame(NcFrame *f, bool x87, bool mmx)
{
    memset(f, 0, sizeof(*f));
    for (int i = 0; i < 8; i++) {
        f->gregs[i] = rnd();
    }
    f->gregs[NC_EBX] = DATA + 0x800;
    f->gregs[NC_ESP] = STACK + 0x800;
    if (rn(2)) {
        f->gregs[NC_ECX] &= 31;
    }
    f->eflags = 0x202 | (rnd() & NC_FL_ARITH);
    f->cc_op = NC_CC_EFLAGS;
    f->vif = 1;
    nc_fpu_reset(f);
    f->mxcsr = 0x1F80;
    if (x87) {
        /* the control word's precision (single, double, extended) and rounding */
        static const uint16_t pcs[3] = {0x000, 0x200, 0x300};
        f->fcw = (uint16_t)(0x7F | pcs[rn(3)] | rn(4) << 10);
        f->top = (uint8_t)rn(8);
        for (int i = 0; i < g_depth; i++) {
            const unsigned p = (f->top + i) & 7;
            f->st[p].f = rnd_double();
            f->ftw |= (uint8_t)(1u << p);
        }
    }
    if (mmx) {
        for (int i = 0; i < 8; i++) {
            f->st[i].m = (uint64_t)rnd() << 32 | rnd();
        }
        f->mmx = 0xFF;
        f->ftw = 0xFF;
    }
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 4; j++) {
            const float v = rnd_float();
            memcpy(&f->xmm[i][j], &v, 4);
        }
    }
    if (g_sse_case) {
        static const uint32_t edge[] = {0x7FA00001, 0xFFA00000, 0x7F7FFFFF, 0xFF7FFFFF, 0x00800000,
                                        0x80800000, 0x00000001, 0x007FFFFF, 0x3F800000, 0x7FC00000};
        for (int i = 0; i < 8; i++) {
            for (int j = 0; j < 4; j++) {
                if (rn(4) == 0) {
                    f->xmm[i][j] = edge[rn(sizeof(edge) / sizeof(edge[0]))];
                }
            }
        }
    }
}

static void random_memory()
{
    uint32_t *d = (uint32_t *)HOST(DATA);
    for (unsigned i = 0; i < AREA / 4; i++) {
        d[i] = rnd();
    }
    /* doubles and integers where the x87 cases read them */
    double *dd = (double *)HOST(DATA + 0x800);
    for (int i = 0; i < 16; i++) {
        dd[i] = rnd_double();
    }
    float *ff = (float *)HOST(DATA + 0x800);
    for (int i = 0; i < 64; i += 3) {
        ff[i] = rnd_float();
    }
    uint32_t *s = (uint32_t *)HOST(STACK);
    for (unsigned i = 0; i < AREA / 4; i++) {
        s[i] = rnd();
    }
}

/* --------------------------------------------------- the CPUs' callbacks */

static uint32_t g_hlt_at;
static bool g_bench_sysops;  /* benchmarks: a system op goes on after its instruction */
static NcCpu *g_test_cpu;
struct Code;
static const Code *g_case;
static void disasm(const Code &code);

static NcFrame g_fault_frame;
static bool g_faulted;

/* a crash in the translated code: where, for the report; a guest page
 * fault in the hole: its frame kept, the guest on at the HLT */
static void on_crash(int sig, siginfo_t *si, void *ucv)
{
    /* (Darwin: SIGBUS for a page's protection) */
    if ((sig == SIGSEGV || sig == SIGBUS) && (uintptr_t)si->si_addr - (uintptr_t)HOST(HOLE) < 0x1000 + 16) {
        NcFrame *f = nc_cpu_fault_frame(g_test_cpu, ucv);
        if (f) {
            g_fault_frame = *f;
            g_faulted = true;
            nc_frame_set_eip(f, g_hlt_at);
            nc_cpu_fault_resume(g_test_cpu, ucv);
            return;
        }
    }
    const NcA64Mc *mc = nc_a64_mc(ucv);
    const uintptr_t pc = mc->pc;
    fprintf(stderr, "a64diff: signal %d at pc %p (insn %08x), address %p, sp %p, guest eip %08x\n", sig, (void *)pc,
            pc ? *(const uint32_t *)pc : 0, si->si_addr, (void *)mc->sp, nc_cpu_guest_eip_at(g_test_cpu, pc));
    for (int i = 0; i < 31; i++) {
        fprintf(stderr, "x%d=%llx%s", i, (unsigned long long)mc->regs[i], i % 6 == 5 ? "\n" : " ");
    }
    fputc('\n', stderr);
    if (g_case) {
        disasm(*g_case);
    }
    _exit(254);
}

#ifdef _WIN32
/* Windows' exceptions as the signals on_crash takes */
static LONG CALLBACK on_exception(PEXCEPTION_POINTERS ep)
{
    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    siginfo_t si {};
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
        si.si_signo = SIGSEGV;
        si.si_addr = (void *)er->ExceptionInformation[1];
    } else if (er->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION) {
        si.si_signo = SIGILL;
    } else {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    on_crash(si.si_signo, &si, ep->ContextRecord);
    return EXCEPTION_CONTINUE_EXECUTION;
}
#endif

/* a system op ends the case where it is (as the HLT would) */
static bool sysop(void *opaque, NcFrame *f, enum NcSysOp op, unsigned size)
{
    (void)opaque;
    (void)size;
    if (g_bench_sysops) {
        nc_frame_set_eip(f, nc_frame_eip(f) + size);
        return true;
    }
    if (op != NC_SYSOP_INTERRUPT) {
        f->eflags |= 0x80000000u; /* marked: it left through a system op */
    }
    nc_frame_set_eip(f, g_hlt_at);
    return true;
}

/* ------------------------------------------------------------ comparing */

static std::vector<uint8_t> g_mem_a, g_mem_b;

static void snap(std::vector<uint8_t> &v)
{
    v.resize(2 * AREA);
    memcpy(v.data(), HOST(DATA), AREA);
    memcpy(v.data() + AREA, HOST(STACK), AREA);
}

/* Two floats, or two doubles' high words, that differ only in which operand's
 * NaN an operation gave. x86 takes the first operand's in SSE, ARM without
 * FEAT_AFP a signalling one before a quiet one. The x87 takes the positive one
 * of two with the same significand, ARM the first operand's. Left as they are
 * (cpu/a64/translate_fp.cpp): no game reads them */
static bool nan_apart(uint32_t a, uint32_t b)
{
    if ((a & 0x7FFFFFFFu) <= 0x7F800000u || (b & 0x7FFFFFFFu) <= 0x7F800000u) {
        return false;
    }
    return g_sse_case ? !g_afp : a << 1 == b << 1;
}

static int compare(const NcFrame *a, const NcFrame *b, uint32_t flag_mask, std::string &why)
{
    enum { MX_FLAGS = 0x3D }; /* IE ZE OE UE PE (DE: no counterpart on ARM, cpu/a64/jit.h) */
    char line[256];
    int bad = 0;
    auto note = [&](const char *s) {
        why += s;
        why += "\n";
        bad++;
    };
    for (int i = 0; i < 8; i++) {
        if ((uint32_t)a->gregs[i] != (uint32_t)b->gregs[i]) {
            snprintf(line, sizeof(line), "  gpr %d: jit %08x interp %08x", i, (uint32_t)a->gregs[i], (uint32_t)b->gregs[i]);
            note(line);
        }
    }
    const uint32_t fa = nc_eflags_get(a) & flag_mask, fb = nc_eflags_get(b) & flag_mask;
    if (fa != fb) {
        snprintf(line, sizeof(line), "  eflags (mask %03x): jit %03x interp %03x", flag_mask, fa, fb);
        note(line);
    }
    if (a->top != b->top || a->ftw != b->ftw) {
        snprintf(line, sizeof(line), "  x87 top/ftw: jit %u/%02x interp %u/%02x", a->top, a->ftw, b->top, b->ftw);
        note(line);
    }
    if (g_sse_case && ((a->mxcsr ^ b->mxcsr) & MX_FLAGS)) {
        snprintf(line, sizeof(line), "  mxcsr flags: jit %02x interp %02x", a->mxcsr & MX_FLAGS, b->mxcsr & MX_FLAGS);
        note(line);
    }
    if (a->mmx != b->mmx) {
        snprintf(line, sizeof(line), "  mmx mask: jit %02x interp %02x", a->mmx, b->mmx);
        note(line);
    }
    for (int i = 0; i < 8; i++) {
        /* under the single precision control a NaN result keeps a float's
         * payload in the translator (cpu/a64/translate_fp.cpp x87_round) */
        const uint64_t nan_low = 0x1FFFFFFFull;
        if ((b->fcw & 0x300) == 0 && std::isnan(a->st[i].f) && std::isnan(b->st[i].f) &&
            (a->st[i].m & ~nan_low) == (b->st[i].m & ~nan_low)) {
            continue;
        }
        if (nan_apart((uint32_t)(a->st[i].m >> 32), (uint32_t)(b->st[i].m >> 32)) &&
            (uint32_t)a->st[i].m == (uint32_t)b->st[i].m) {
            continue;
        }
        if ((b->ftw >> i & 1) && a->st[i].m != b->st[i].m) {
            snprintf(line, sizeof(line), "  st phys %d: jit %016llx (%g) interp %016llx (%g)", i,
                     (unsigned long long)a->st[i].m, a->st[i].f, (unsigned long long)b->st[i].m, b->st[i].f);
            note(line);
        }
    }
    if ((a->fsw & NC_FSW_CC & ~NC_FSW_C1) != (b->fsw & NC_FSW_CC & ~NC_FSW_C1)) {
        snprintf(line, sizeof(line), "  fsw cc: jit %04x interp %04x", a->fsw, b->fsw);
        note(line);
    }
    if (g_fsw_flags && !g_sse_case && (a->fsw & 0x3D) != (b->fsw & 0x3D)) {
        snprintf(line, sizeof(line), "  fsw flags: jit %04x interp %04x", a->fsw, b->fsw);
        note(line);
    }
    for (int i = 0; i < 8; i++) {
        uint32_t ja[4];
        memcpy(ja, a->xmm[i], 16);
        for (int j = 0; j < 4; j++) {
            if (nan_apart(ja[j], b->xmm[i][j])) {
                ja[j] = b->xmm[i][j];
            }
        }
        if (memcmp(ja, b->xmm[i], 16)) {
            snprintf(line, sizeof(line), "  xmm%d: jit %08x %08x %08x %08x interp %08x %08x %08x %08x", i, a->xmm[i][0],
                     a->xmm[i][1], a->xmm[i][2], a->xmm[i][3], b->xmm[i][0], b->xmm[i][1], b->xmm[i][2], b->xmm[i][3]);
            note(line);
        }
    }
    for (size_t k = 0; k < g_mem_a.size(); k++) {
        if (g_mem_a[k] != g_mem_b[k]) {
            uint32_t wa, wb;
            memcpy(&wa, &g_mem_a[k & ~(size_t)3], 4);
            memcpy(&wb, &g_mem_b[k & ~(size_t)3], 4);
            if (nan_apart(wa, wb)) {
                k |= 3;
                continue;
            }
            snprintf(line, sizeof(line), "  memory at %08x: jit %02x interp %02x", k < AREA ? DATA + (uint32_t)k : STACK + (uint32_t)(k - AREA),
                     g_mem_a[k], g_mem_b[k]);
            note(line);
            break;
        }
    }
    return bad;
}

/* the flags the case's instructions define at its end: those the last
 * writer of each leaves undefined are not compared */
static uint32_t defined_flags(const Code &code)
{
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    uint32_t defined = NC_FL_ARITH;
    for (size_t off = 0; off < code.bytes.size();) {
        ZydisDecodedInstruction in;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, code.bytes.data() + off, code.bytes.size() - off, &in, ops))) {
            break;
        }
        if (in.cpu_flags) {
            const uint32_t und = in.cpu_flags->undefined & NC_FL_ARITH;
            const uint32_t set = (in.cpu_flags->modified | in.cpu_flags->set_0 | in.cpu_flags->set_1) & NC_FL_ARITH;
            defined = (defined | set) & ~und;
            /* a shift's OF is defined for a count of 1 only */
            if ((in.mnemonic == ZYDIS_MNEMONIC_SHL || in.mnemonic == ZYDIS_MNEMONIC_SHR || in.mnemonic == ZYDIS_MNEMONIC_SAR ||
                 in.mnemonic == ZYDIS_MNEMONIC_ROL || in.mnemonic == ZYDIS_MNEMONIC_ROR || in.mnemonic == ZYDIS_MNEMONIC_SHLD ||
                 in.mnemonic == ZYDIS_MNEMONIC_SHRD) &&
                !(ops[in.operand_count_visible - 1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                  ops[in.operand_count_visible - 1].imm.value.u == 1)) {
                defined &= ~NC_FL_OF;
            }
        }
        off += in.length;
    }
    return defined;
}

static void disasm(const Code &code)
{
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    ZydisFormatter fmt;
    ZydisFormatterInit(&fmt, ZYDIS_FORMATTER_STYLE_INTEL);
    for (size_t off = 0; off < code.bytes.size();) {
        ZydisDecodedInstruction in;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, code.bytes.data() + off, code.bytes.size() - off, &in, ops))) {
            break;
        }
        char txt[128];
        ZydisFormatterFormatInstruction(&fmt, &in, ops, in.operand_count_visible, txt, sizeof(txt), CODE + off, nullptr);
        fprintf(stderr, "    %08zx  %s\n", (size_t)(CODE + off), txt);
        off += in.length;
    }
}


/* ------------------------------------------------------------ benchmarks */

struct Kernel {
    const char *name;
    std::vector<uint8_t> code; /* the loop's body; ECX counts it down */
};

static double now_s()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void bench(NcCpu *cpu, NcInterp *ip)
{
    std::vector<Kernel> ks;
    /* integer: a hash over a table, loads, stores, a multiply, flags into a branch */
    ks.push_back({"int", {0x8B, 0x06,                         /* mov eax, [esi] */
                          0x01, 0xD8,                         /* add eax, ebx */
                          0x69, 0xC0, 0xB1, 0x79, 0x37, 0x9E, /* imul eax, eax, 0x9E3779B1 */
                          0x31, 0xC3,                         /* xor ebx, eax */
                          0x89, 0x1E,                         /* mov [esi], ebx */
                          0x83, 0xC6, 0x04,                   /* add esi, 4 */
                          0x81, 0xE6, 0xFC, 0x0F, 0x50, 0x10, /* and esi, 0x10500FFC */
                          0x85, 0xC0,                         /* test eax, eax */
                          0x79, 0x01, 0x42}});                /* jns +1; inc edx */
    /* x87: a dot product's step */
    ks.push_back({"x87", {0xD9, 0x06,                         /* fld dword [esi] */
                          0xD8, 0x4E, 0x04,                   /* fmul dword [esi+4] */
                          0xD8, 0x46, 0x08,                   /* fadd dword [esi+8] */
                          0xD9, 0x5E, 0x08,                   /* fstp dword [esi+8] */
                          0xDB, 0x46, 0x0C,                   /* fild dword [esi+12] */
                          0xDB, 0x5E, 0x10}});                /* fistp dword [esi+16] */
    /* SSE: a 4x4 matrix row step */
    ks.push_back({"sse", {0x0F, 0x28, 0x06,                   /* movaps xmm0, [esi] */
                          0x0F, 0x59, 0xC1,                   /* mulps xmm0, xmm1 */
                          0x0F, 0x58, 0xC2,                   /* addps xmm0, xmm2 */
                          0x0F, 0xC6, 0xC0, 0x1B,             /* shufps xmm0, xmm0, 0x1B */
                          0x0F, 0x59, 0xC3,                   /* mulps xmm0, xmm3 */
                          0x0F, 0x29, 0x46, 0x10}});          /* movaps [esi+16], xmm0 */
    /* calls: a small function called and returned from */
    ks.push_back({"call", {0xE8, 0x02, 0x00, 0x00, 0x00,      /* call +2 */
                           0xEB, 0x04,                        /* jmp over the function */
                           0x01, 0xD8,                        /* add eax, ebx */
                           0x40,                              /* inc eax */
                           0xC3}});                           /* ret */
    /* memcpy: 64 bytes with REP MOVSD */
    ks.push_back({"movsd", {0x56, 0x57, 0x51,                  /* push esi, edi, ecx */
                            0xB9, 0x10, 0x00, 0x00, 0x00,      /* mov ecx, 16 */
                            0xF3, 0xA5,                        /* rep movsd */
                            0x59, 0x5F, 0x5E}});               /* pop ecx, edi, esi */
    /* an x87 sine: the interpreter's, from the middle of a block */
    ks.push_back({"fsin", {0xD9, 0x06,                         /* fld dword [esi] */
                           0xD9, 0xFE,                         /* fsin */
                           0xD9, 0x5E, 0x04}});                /* fstp dword [esi+4] */
    /* system ops: the round trip to the core and back (a kernel call's) */
    ks.push_back({"sysop", {0xCD, 0x3F}});                     /* int 0x3F */
    g_bench_sysops = true;
    const uint32_t iters = 2000000;
    for (const Kernel &k : ks) {
        /* the loop: body; dec ecx; jnz body; hlt */
        std::vector<uint8_t> code = k.code;
        code.push_back(0x49); /* dec ecx */
        const int32_t back = -(int32_t)(code.size() + 6);
        code.push_back(0x0F);
        code.push_back(0x85);
        for (int i = 0; i < 4; i++) {
            code.push_back((uint8_t)((uint32_t)back >> (8 * i)));
        }
        /* the code after a loop sets flags before it reads any (as compiled code does) */
        code.push_back(0x85);
        code.push_back(0xED); /* test ebp, ebp */
        g_hlt_at = CODE + (uint32_t)code.size();
        code.push_back(0xF4);
        nc_cpu_invalidate(cpu, CODE, AREA);
        nc_interp_invalidate(ip, CODE, AREA);
        memcpy(HOST(CODE), code.data(), code.size());
        __builtin___clear_cache((char *)HOST(CODE), (char *)HOST(CODE + code.size()));
        g_depth = 0;
        NcFrame f0;
        random_frame(&f0, false, false);
        random_memory();
        f0.rip = CODE;
        f0.gregs[NC_ECX] = iters;
        f0.gregs[NC_ESI] = DATA + 0x100;
        f0.gregs[NC_EDI] = DATA + 0x800;
        for (int i = 0; i < 8; i++) {
            const float one = 1.0f;
            for (int j = 0; j < 4; j++) {
                memcpy(&f0.xmm[i][j], &one, 4);
            }
        }
        NcCpuContext ctx;
        nc_frame_save(&f0, &ctx);
        /* the best of five (the clock's governor ramps up meanwhile) */
        double jit = 1e9;
        for (int r = 0; r < 5; r++) {
            const double t0 = now_s();
            nc_cpu_run(cpu, &ctx);
            jit = std::min(jit, (now_s() - t0) * 1e9 / iters);
        }
        double t = now_s();
        NcFrame fb = f0;
        fb.cpu = nullptr;
        fb.gregs[NC_ECX] = iters / 20;
        t = now_s();
        while (nc_interp_step(ip, &fb) != NC_INTERP_HALT) {
        }
        const double in = (now_s() - t) * 1e9 / (iters / 20);
        printf("%-6s jit %7.2f ns/iter  interpreter %8.2f ns/iter  (x%.1f)\n", k.name, jit, in, in / jit);
    }
}

int main(int argc, char **argv)
{
    g_afp = host_afp();
    g_fsw_flags = getenv("A64DIFF_FSWFL") != nullptr;
    unsigned cases = 2000;
    int only = -1;
    bool do_bench = false, view = false, check = false;
    size_t code_limit = 0;
    std::vector<const Group *> groups;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) {
            g_verbose = true;
        } else if (!strcmp(argv[i], "-w")) {
            view = true;
        } else if (!strcmp(argv[i], "-k")) {
            check = true;
        } else if (!strcmp(argv[i], "-n") && i + 1 < argc) {
            cases = (unsigned)atoi(argv[++i]);
        } else if (!strcmp(argv[i], "-p") && i + 1 < argc) {
#if defined(__APPLE__)
            ++i;    /* (no affinity on macOS) */
#elif defined(_WIN32)
            SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << atoi(argv[++i]));
#else
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(atoi(argv[++i]), &set);
            sched_setaffinity(0, sizeof(set), &set);
#endif
        } else if (!strcmp(argv[i], "-f")) {
            code_limit = 128u << 10; /* a translation buffer that fills up all the time */
        } else if (!strcmp(argv[i], "-b")) {
            do_bench = true;
        } else if (!strcmp(argv[i], "-c") && i + 1 < argc) {
            only = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "-s") && i + 1 < argc) {
            g_rng = strtoull(argv[++i], nullptr, 0) | 1;
        } else {
            for (const Group &g : k_groups) {
                if (!strcmp(argv[i], g.name)) {
                    groups.push_back(&g);
                }
            }
        }
    }
    if (groups.empty()) {
        for (const Group &g : k_groups) {
            groups.push_back(&g);
        }
    }
    /* a base of the guest's own: 4 GiB reserved anywhere, the areas mapped
     * over it (MAP_FIXED in our own reservation) */
#ifdef _WIN32
    const int fixed = MAP_FIXED;    /* (VirtualAlloc's: only where it's free) */
    if (view) {
        fprintf(stderr, "a64diff: no -w on Windows\n");
        return 255;
    }
#else
    int fixed = MAP_FIXED_NOREPLACE;
    const char *mb = getenv("XBASED_MEMBASE");
#if defined(__APPLE__)
    mb = "high";
#endif
    if (mb && !strcmp(mb, "high")) {
        void *r = mmap(nullptr, 1ull << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (r == MAP_FAILED) {
            fprintf(stderr, "a64diff: no 4 GiB for the guest\n");
            return 255;
        }
        g_mb = (uint8_t *)r;
        fixed = MAP_FIXED;
    }
#endif
    if (mmap(HOST(HOLE), 0x1000, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | fixed, -1, 0) != HOST(HOLE)) {
        fprintf(stderr, "a64diff: no hole at %08x\n", HOLE);
        return 255;
    }
    static std::vector<uint32_t> win;
#ifndef _WIN32
    for (uint32_t base : {DATA, STACK}) {
        if (!view) {
            continue;
        }
        /* the area and its second view on the same pages */
#if defined(__APPLE__)
        char shm[64];
        snprintf(shm, sizeof(shm), "/a64diff-%d", (int)getpid());
        const int fd = shm_open(shm, O_RDWR | O_CREAT | O_EXCL, 0600);
        shm_unlink(shm);
#else
        const int fd = (int)syscall(SYS_memfd_create, "a64diff", 0);
#endif
        if (fd < 0 || ftruncate(fd, AREA)) {
            fprintf(stderr, "a64diff: no shared memory\n");
            return 255;
        }
        for (uint32_t at : {base, base + VIEW}) {
            if (mmap(HOST(at), AREA, PROT_READ | PROT_WRITE, MAP_SHARED | fixed, fd, 0) != HOST(at)) {
                fprintf(stderr, "a64diff: no guest memory at %08x\n", at);
                return 255;
            }
        }
        close(fd);
        win.resize(1u << 20);
        for (uint32_t p = base / 0x1000; p < (base + AREA) / 0x1000; p++) {
            win[p] = (p & 3) != 3 ? p * 0x1000 + VIEW : 0;
        }
    }
#endif
    for (uint32_t base : {CODE, DATA, STACK}) {
        if (view && base != CODE) {
            continue;
        }
#if defined(__APPLE__)
        const int prot = PROT_READ | PROT_WRITE;    /* (write and run at once only with MAP_JIT; never run) */
#else
        const int prot = PROT_READ | PROT_WRITE | PROT_EXEC;
#endif
        if (mmap(HOST(base), AREA, prot, MAP_PRIVATE | MAP_ANONYMOUS | fixed, -1, 0) != HOST(base)) {
            fprintf(stderr, "a64diff: no guest memory at %08x\n", base);
            return 255;
        }
    }
    NcCpuConfig cfg {};
    cfg.sysop = sysop;
    cfg.membase = g_mb;
    if (view) {
        cfg.grp_win = win.data();
        cfg.grp_check_all = true;
    }
    if (check) {
        cfg.code_page = [](void *, uint32_t) { return true; };
    }
    NcCpu *cpu = nc_cpu_create(&cfg, DATA);
    NcInterp *ip = nc_interp_create(&cfg);
    g_test_cpu = cpu;
    if (code_limit) {
        nc_cpu_set_code_limit(cpu, code_limit);
    }
#ifdef _WIN32
    AddVectoredExceptionHandler(1, on_exception);
#else
    {
        static uint8_t alt[1 << 16];
        stack_t ss {};
        ss.ss_sp = alt;
        ss.ss_size = sizeof(alt);
        sigaltstack(&ss, nullptr);
        struct sigaction sa {};
        sa.sa_sigaction = on_crash;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigaction(SIGSEGV, &sa, nullptr);
        sigaction(SIGBUS, &sa, nullptr);
        sigaction(SIGILL, &sa, nullptr);
    }
#endif
    if (!cpu || !ip) {
        fprintf(stderr, "a64diff: no CPU\n");
        return 255;
    }
    if (do_bench) {
        bench(cpu, ip);
        return 0;
    }
    unsigned failed = 0, done = 0;
    for (unsigned n = 0; n < cases; n++) {
        const Group *g = groups[n % groups.size()];
        Code code;
        g_depth = 1 + (int)rn(5);
        g_maybe = 0;
        const int depth0 = g_depth;
        unsigned len = 1 + rn(8);
        if (getenv("A64DIFF_ONE")) {
            len = 1; /* one instruction a case: which one differs */
        }
        for (unsigned k = 0; k < len; k++) {
            g->gen(code);
        }
        if (!code.ok) {
            continue;
        }
        if (only >= 0 && (int)n != only) {
            /* the same random numbers as a full run */
            NcFrame skip;
            g_depth = depth0;
            const bool skip_mmx = !strcmp(g->name, "fault") && g_fault_which == 5;
            g_specials = !strcmp(g->name, "x87t");
            g_sse_case = !strcmp(g->name, "sse");
            random_frame(&skip, !strcmp(g->name, "x87") || !strcmp(g->name, "x87t") || (!strcmp(g->name, "fault") && !skip_mmx),
                         !strcmp(g->name, "mmx") || skip_mmx);
            random_memory();
            continue;
        }
        if (const char *trim = getenv("A64DIFF_TRIM")) {
            /* -c's case cut to its first instructions: which one differs */
            ZydisDecoder dec;
            ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
            size_t at = 0;
            for (int k = atoi(trim); k > 0 && at < code.bytes.size(); k--) {
                ZydisDecodedInstruction in;
                if (ZYAN_FAILED(ZydisDecoderDecodeInstruction(&dec, nullptr, code.bytes.data() + at,
                                                              code.bytes.size() - at, &in))) {
                    break;
                }
                at += in.length;
            }
            code.bytes.resize(at);
        }
        g_hlt_at = CODE + (uint32_t)code.bytes.size();
        code.bytes.push_back(0xF4); /* HLT */
        if (!check) {
            nc_cpu_invalidate(cpu, CODE, AREA);
            nc_interp_invalidate(ip, CODE, AREA);
        }
        memcpy(HOST(CODE), code.bytes.data(), code.bytes.size());
        __builtin___clear_cache((char *)HOST(CODE), (char *)HOST(CODE + code.bytes.size()));

        g_depth = depth0;
        NcFrame f0;
        const bool fault_mmx = !strcmp(g->name, "fault") && g_fault_which == 5;
        g_specials = !strcmp(g->name, "x87t");
        g_sse_case = !strcmp(g->name, "sse");
        random_frame(&f0, !strcmp(g->name, "x87") || !strcmp(g->name, "x87t") || (!strcmp(g->name, "fault") && !fault_mmx),
                     !strcmp(g->name, "mmx") || fault_mmx);
        f0.rip = CODE;
        random_memory();
        std::vector<uint8_t> mem0;
        snap(mem0);

        g_case = &code;
        const bool fault_case = !strcmp(g->name, "fault");
        if (fault_case && g_fault_off == UINT32_MAX) {
            continue;
        }
        g_faulted = false;
        NcCpuContext ctx;
        nc_frame_save(&f0, &ctx);
        nc_cpu_run(cpu, &ctx);
        NcFrame fa = *nc_cpu_frame(cpu);
        if (fault_case) {
            if (!g_faulted) {
                failed++;
                fprintf(stderr, "case %u (fault): no fault taken\n", n);
                disasm(code);
                continue;
            }
            fa = g_fault_frame;
        }
        snap(g_mem_a);

        memcpy(HOST(DATA), mem0.data(), AREA);
        memcpy(HOST(STACK), mem0.data() + AREA, AREA);
        NcFrame fb = f0;
        fb.cpu = nullptr;
        for (int steps = 0; steps < 1000; steps++) {
            if (fault_case && (uint32_t)fb.rip == CODE + g_fault_off) {
                break; /* where the fault comes: the state compared */
            }
            if (nc_interp_step(ip, &fb) == NC_INTERP_HALT) {
                break;
            }
        }
        if (fault_case && (uint32_t)fa.rip != CODE + g_fault_off) {
            failed++;
            fprintf(stderr, "case %u (fault): the frame's eip %08x, the fault's %08x\n", n, (uint32_t)fa.rip,
                    CODE + g_fault_off);
            disasm(code);
            continue;
        }
        snap(g_mem_b);
        done++;
        std::string why;
        /* (at a fault in a block the flags nothing reads after it aren't kept) */
        if (compare(&fa, &fb, fault_case ? 0 : defined_flags(code), why)) {
            failed++;
            if (failed <= (getenv("A64DIFF_SHOW") ? (unsigned)atoi(getenv("A64DIFF_SHOW")) : 40u)) {
                fprintf(stderr, "case %u (%s): fcw %04x\n", n, g->name, f0.fcw);
                disasm(code);
                fprintf(stderr, "%s", why.c_str());
            }
        }
    }
    printf("a64diff: %u cases, %u failed\n", done, failed);
    return failed > 255 ? 255 : (int)failed;
}
