/*
 * xbased native core — the AArch64 translator's block compiler: decoding a
 * guest block, its flag liveness, the integer instructions and the block's
 * exits (cpu/a64).
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * A block is decoded whole first; a backward pass then gives each
 * instruction the arithmetic flags still read after it (all of them at the
 * block's end), so flags nobody reads are never computed. An instruction
 * this file doesn't translate ends the block with an exit to the
 * interpreter, which runs it on the frame (the block is made again up to
 * it, so that the flags it may read are all there).
 *
 * Guest memory is reached by one load or store each (core/mmio.c replays
 * them), and every one is listed with its guest instruction, for a fault to
 * find the guest's state there. An instruction changes guest registers only
 * after its last access that may fault.
 */
#include "native/cpu/a64/translate.h"
#include "native/cpu/code_read.h"
#include "native/cpu/spin.h"

#include <algorithm>
#include <cstdio>

namespace a64jit {

GReg gr(ZydisRegister r)
{
    if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_EDI) {
        return {(int)(r - ZYDIS_REGISTER_EAX), 4, false};
    }
    if (r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_DI) {
        return {(int)(r - ZYDIS_REGISTER_AX), 2, false};
    }
    if (r >= ZYDIS_REGISTER_AL && r <= ZYDIS_REGISTER_BL) {
        return {(int)(r - ZYDIS_REGISTER_AL), 1, false};
    }
    if (r >= ZYDIS_REGISTER_AH && r <= ZYDIS_REGISTER_BH) {
        return {(int)(r - ZYDIS_REGISTER_AH), 1, true};
    }
    return {-1, 0, false};
}

/* 0F xx: an MMX instruction on a Pentium III (see cpu_x86.cpp), which a 66
 * prefix would make SSE2's elsewhere */
static bool mmx_opcode(uint8_t op)
{
    switch (op) {
    case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: case 0x67:
    case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6E: case 0x6F:
    case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x7E: case 0x7F:
    case 0xC4: case 0xC5:
    case 0xD1: case 0xD2: case 0xD3: case 0xD5: case 0xD7: case 0xD8: case 0xD9: case 0xDA: case 0xDB:
    case 0xDC: case 0xDD: case 0xDE: case 0xDF:
    case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5: case 0xE7: case 0xE8: case 0xE9:
    case 0xEA: case 0xEB: case 0xEC: case 0xED: case 0xEE: case 0xEF:
    case 0xF1: case 0xF2: case 0xF3: case 0xF5: case 0xF6: case 0xF7: case 0xF8: case 0xF9: case 0xFA:
    case 0xFC: case 0xFD: case 0xFE:
        return true;
    default:
        return false;
    }
}

Translator::Translator(NcCpu *c, Block *blk, uint32_t *code, uint32_t *limit)
    : rt(runtime_of(c)), cpu(c), a(code, limit), b(blk)
{
}

/* ------------------------------------------------------------- memory */

/* (the x87 and MMX state as the instruction found it: an instruction
 * changes them after its accesses, the flags may be its own by then) */
void Translator::fault_point()
{
    b->faults.push_back({(uint32_t)((a.p - b->code) * 4), eip(), (uint8_t)inv, 0, x87_state_index(insn_x87)});
}

uint16_t Translator::x87_state_index(const X87State &s)
{
    if (b->x87.empty() || !(b->x87.back() == s)) {
        b->x87.push_back(s);
    }
    return (uint16_t)(b->x87.size() - 1);
}

bool Translator::ea(const ZydisDecodedOperand &o, unsigned tmp, MemRef &m, int32_t extra)
{
    if (I().in.address_width != 32) {
        return false;
    }
    const GReg base = gr(o.mem.base), index = gr(o.mem.index);
    if ((o.mem.base != ZYDIS_REGISTER_NONE && (base.idx < 0 || base.size != 4)) ||
        (o.mem.index != ZYDIS_REGISTER_NONE && (index.idx < 0 || index.size != 4))) {
        return false;
    }
    uint32_t disp = (o.mem.disp.has_displacement ? (uint32_t)o.mem.disp.value : 0) + (uint32_t)extra;
    if (o.mem.segment == ZYDIS_REGISTER_FS && I().in.mnemonic != ZYDIS_MNEMONIC_LEA) {
        disp += rt.fs_base;
    }
    const bool has_base = base.idx >= 0, has_index = index.idx >= 0;
    if (!has_base && !has_index) {
        a.movi(tmp, disp);
        m = {tmp, 0, false};
        return true;
    }
    /* a stack or frame pointer with a small displacement: the host address
     * directly (guest memory at host 0; these never wrap at 4 GiB) */
    if (has_base && !has_index && !rt.cfg->membase && (base.idx == NC_ESP || base.idx == NC_EBP) &&
        (int32_t)disp >= -256 && (int32_t)disp < 4096) {
        m = {greg(base.idx), (int32_t)disp, true};
        return true;
    }
    unsigned r;
    if (has_base && has_index) {
        a.add(tmp, greg(base.idx), greg(index.idx), false, LSL, (unsigned)__builtin_ctz(o.mem.scale));
        r = tmp;
    } else if (has_base) {
        r = greg(base.idx);
    } else if (o.mem.scale == 1) {
        r = greg(index.idx);
    } else {
        a.lsl_i(tmp, greg(index.idx), (unsigned)__builtin_ctz(o.mem.scale));
        r = tmp;
    }
    if (disp) {
        if (Asm::addsub_imm_ok(disp)) {
            a.addsub_imm(false, false, false, tmp, r, disp);
        } else if (Asm::addsub_imm_ok(0u - disp)) {
            a.addsub_imm(false, true, false, tmp, r, 0u - disp);
        } else {
            a.movi(17, disp);
            a.add(tmp, r, 17);
        }
        r = tmp;
    }
    m = {r, 0, false};
    return true;
}

bool Translator::ea_reg(const ZydisDecodedOperand &o, unsigned tmp, int32_t extra)
{
    MemRef m;
    if (!ea(o, tmp, m, extra)) {
        return false;
    }
    if (m.direct) {
        if (m.off >= 0) {
            a.addsub_imm(false, false, false, tmp, m.reg, (uint32_t)m.off);
        } else {
            a.addsub_imm(false, true, false, tmp, m.reg, (uint32_t)-m.off);
        }
    } else if (m.reg != tmp) {
        a.mov(tmp, m.reg);
    }
    return true;
}

/* A 32-bit stack access at a guest register plus off: directly at the
 * register with guest memory at host 0, else the 32-bit sum (it wraps as the
 * guest's does) off the base in RM. */
void Translator::stk(unsigned opc, unsigned rtr, unsigned reg, int32_t off)
{
    if (checked) {
        const unsigned r = chk(reg, off, 4);
        fault_point();
        a.ldst_reg(2, opc, rtr, RM, r, UXTW);
        return;
    }
    if (!rt.cfg->membase) {
        fault_point();
        a.ldst(2, opc, rtr, reg, off);
        return;
    }
    unsigned r = reg;
    if (off) {
        if (off > 0) {
            a.addsub_imm(false, false, false, 17, reg, (uint32_t)off);
        } else {
            a.addsub_imm(false, true, false, 17, reg, (uint32_t)-off);
        }
        r = 17;
    }
    fault_point();      /* (at the access: the sum before it doesn't fault) */
    a.ldst_reg(2, opc, rtr, RM, r, UXTW);
}

/* A checked block's address (grp_checked): a guest page of a host page that
 * isn't one block of RAM reached through its view in the contiguous window
 * (vm.c nc_vm_grp_win), where its RAM page sits in a whole host page, not
 * by a fault each time; an access across the page's end, or a page the
 * table has no view for, as it is. reg + off (32 bits, as the guest's) in
 * w13, the address used; x12, x14, x15 scratch (no other code uses x12-x15). */
unsigned Translator::chk(unsigned reg, int32_t off, unsigned bytes)
{
    if (off > 0) {
        a.addsub_imm(false, false, false, 13, reg, (uint32_t)off);
    } else if (off < 0) {
        a.addsub_imm(false, true, false, 13, reg, (uint32_t)-off);
    } else {
        a.mov(13, reg);
    }
    a.ldr(15, RS, JS_GRP_WIN, true);
    a.lsr_i(14, 13, 12);
    a.ldst_reg(2, 1, 14, 15, 14, UXTW, true);   /* the page's view, 0 none */
    uint32_t *none = a.p;
    a.cbz(14, a.p);
    a.ubfx(15, 13, 0, 12);
    a.addsub_imm(false, false, false, 12, 15, bytes - 1);
    uint32_t *across = a.p;
    a.tbnz(12, 12, a.p);        /* (no flags touched: they may be the guest's) */
    a.orr(13, 14, 15);
    Asm::patch(none, a.p);
    Asm::patch(across, a.p);
    return 13;
}

/* a direct reference whose offset no immediate form takes: base + off in x17 */
static MemRef direct_fit(Asm &a, const MemRef &m, unsigned size)
{
    if (!m.direct || Asm::ldst_fits(size, m.off)) {
        return m;
    }
    if (m.off >= 0) {
        a.addsub_imm(false, false, false, 17, m.reg, (uint32_t)m.off);
    } else {
        a.addsub_imm(false, true, false, 17, m.reg, (uint32_t)-m.off);
    }
    return {17, 0, false};
}

void Translator::mem(unsigned size, unsigned opc, unsigned rtr, const MemRef &mr)
{
    if (checked) {
        const unsigned r = chk(mr.reg, mr.direct ? mr.off : 0, 1u << size);
        fault_point();
        a.ldst_reg(size, opc, rtr, RM, r, UXTW);
        return;
    }
    const MemRef m = direct_fit(a, mr, size);
    fault_point();
    if (m.direct) {
        a.ldst(size, opc, rtr, m.reg, m.off);
    } else {
        a.ldst_reg(size, opc, rtr, RM, m.reg, UXTW);
    }
}

void Translator::fmem(unsigned size, bool load, unsigned vt, const MemRef &mr)
{
    if (checked) {
        const unsigned r = chk(mr.reg, mr.direct ? mr.off : 0, 1u << size);
        fault_point();
        a.fldst_reg(size, load, vt, RM, r, UXTW);
        return;
    }
    const MemRef m = direct_fit(a, mr, size);
    fault_point();
    if (m.direct) {
        a.fldst(size, load, vt, m.reg, m.off);
    } else {
        a.fldst_reg(size, load, vt, RM, m.reg, UXTW);
    }
}

static unsigned lg(unsigned bytes)
{
    return bytes == 1 ? 0 : bytes == 2 ? 1 : bytes == 4 ? 2 : bytes == 8 ? 3 : 4;
}

/* ---------------------------------------------------------- registers */

unsigned Translator::rreg(const GReg &g, unsigned tmp, bool zext)
{
    const unsigned r = greg(g.idx);
    if (g.size == 4) {
        return r;
    }
    if (g.hi) {
        a.ubfx(tmp, r, 8, 8);
        return tmp;
    }
    if (!zext) {
        return r;
    }
    if (g.size == 2) {
        a.uxth(tmp, r);
    } else {
        a.uxtb(tmp, r);
    }
    return tmp;
}

void Translator::wreg(const GReg &g, unsigned src)
{
    const unsigned r = greg(g.idx);
    if (g.size == 4) {
        if (src != r) {
            a.mov(r, src);
        }
    } else if (g.size == 2) {
        a.bfi(r, src, 0, 16);
    } else {
        a.bfi(r, src, g.hi ? 8 : 0, 8);
    }
}

/* -------------------------------------------------------------- flags */

void Translator::cfinv()
{
    if (rt.flagm) {
        a.cfinv();
        return;
    }
    a.mrs_nzcv(16);
    a.logici(true, 2, 16, 16, 1ull << 29);
    a.msr_nzcv(16);
}

/* NZCV's bits in mask (contiguous) from (xn ROR rot) */
void Translator::rmif(unsigned xn, unsigned rot, unsigned mask)
{
    if (rt.flagm) {
        a.rmif(xn, rot, mask);
        return;
    }
    const unsigned lo = (unsigned)__builtin_ctz(mask), len = (unsigned)__builtin_popcount(mask);
    const unsigned r = (rot + lo) & 63;
    unsigned src = xn;
    if (r) {
        a.extr(17, xn, xn, r, true);
        src = 17;
    }
    a.mrs_nzcv(16);
    a.bfi(16, src, 28 + lo, len, true);
    a.msr_nzcv(16);
}

/* after an FCMP: Z = equal or unordered, C = greater or equal, N = V = 0 */
void Translator::axflag()
{
    if (rt.flagm2) {
        a.axflag();
        return;
    }
    a.cset(16, EQ);
    a.csinc(16, 16, ZR, VC);        /* unordered: 1 */
    a.cset(17, GE);                 /* greater or equal (N == V): ordered and not less */
    a.lsl_i(17, 17, 29);
    a.orr(16, 17, 16, false, LSL, 30);
    a.msr_nzcv(16);
}

void Translator::flags_normal()
{
    if (inv) {
        cfinv();
        inv = false;
    }
}

void Translator::store_pfaf(unsigned res, unsigned aux)
{
    a.stp(res, aux, RS, JS_PF, false);
}

Cond Translator::cond(unsigned cc)
{
    Cond c;
    switch (cc >> 1) {
    case 0: c = VS; break;
    case 1: c = inv ? CC : CS; break;
    case 2: c = EQ; break;
    case 3:
        if (!inv) {
            cfinv();
            inv = true;
        }
        c = LS;
        break;
    case 4: c = MI; break;
    case 6: c = LT; break;
    default: c = LE; break;
    }
    return (cc & 1) ? invert(c) : c;
}

/* The parity of pf_res's low byte: a branch to *site taken when it is even
 * (want_even: PF set) or odd. */
void Translator::parity_branch(bool want_even, uint32_t **site)
{
    a.ldr(16, RS, JS_PF);
    a.eor(16, 16, 16, false, LSR, 4);
    a.logici(false, 0, 16, 16, 15);
    a.movz(17, 0x6996);
    a.lsrv(17, 17, 16);
    *site = a.p;
    if (want_even) {
        a.tbz(17, 0, a.p);
    } else {
        a.tbnz(17, 0, a.p);
    }
}

/* -------------------------------------------------------------- exits */

void Translator::exit_prep(bool block_end)
{
    if (x87.used || x87.mmx) {
        x87_writeback();
    }
    if (!block_end || (live_out & FL_CF)) {
        flags_normal();
    }
}

void Translator::exit_to(uint32_t target)
{
    exits.push_back({a.p, target, false});
    a.b(a.p);
}

void Translator::exit_dispatch_w0()
{
    a.b(rt.stubs->dispatch);
}

void Translator::exit_sysop(uint32_t at, unsigned op, unsigned size)
{
    exit_prep();
    a.movi(0, at);
    a.movi(1, op | size << 8);
    a.b(rt.stubs->sysop);
}

/* the instruction run by the interpreter where it is, the block going on
 * after it (unless it went elsewhere: then out through the C side's choice) */
void Translator::interp_here()
{
    if (x87.used || x87.mmx) {
        x87_writeback();
    }
    flags_normal();
    a.movi(0, eip());
    a.movi(1, next_eip());
    a.bl(rt.stubs->interp_here);
    uint32_t *left = a.p;
    a.cbnz(0, a.p);
    cold_branch(left, [this]() {
        uint32_t *halt = a.p;
        a.tbnz(0, 1, a.p);
        a.b(rt.stubs->restore);
        Asm::patch(halt, a.p);
        a.b(rt.stubs->exit);
    });
    /* the frame is the interpreter's now: the x87 and MMX state loaded again as used */
    x87 = X87State();
}

void Translator::exit_interp(uint32_t at)
{
    exit_prep();
    a.movi(0, at);
    a.b(rt.stubs->interp);
}

/* ------------------------------------------------------------ decoding */

bool Translator::fp_class(const ZydisDecodedInstruction &in) const
{
    return in.meta.isa_ext == ZYDIS_ISA_EXT_X87;
}

/* anything on the MMX registers (MMX's own, and SSE's integer forms on them) */
bool Translator::mmx_class(const Insn &i) const
{
    for (unsigned k = 0; k < i.in.operand_count_visible; k++) {
        if (i.ops[k].type == ZYDIS_OPERAND_TYPE_REGISTER && ZydisRegisterGetClass(i.ops[k].reg.value) == ZYDIS_REGCLASS_MMX) {
            return true;
        }
    }
    return i.in.mnemonic == ZYDIS_MNEMONIC_EMMS;
}

static bool ends_block(const ZydisDecodedInstruction &in)
{
    switch (in.meta.category) {
    case ZYDIS_CATEGORY_COND_BR:
    case ZYDIS_CATEGORY_UNCOND_BR:
    case ZYDIS_CATEGORY_CALL:
    case ZYDIS_CATEGORY_RET:
    case ZYDIS_CATEGORY_SYSTEM:
    case ZYDIS_CATEGORY_INTERRUPT:
    case ZYDIS_CATEGORY_IO:
    case ZYDIS_CATEGORY_IOSTRINGOP:
    case ZYDIS_CATEGORY_SYSCALL:
    case ZYDIS_CATEGORY_SYSRET:
        return true;
    default:
        break;
    }
    switch (in.mnemonic) {
    case ZYDIS_MNEMONIC_HLT: case ZYDIS_MNEMONIC_CLI: case ZYDIS_MNEMONIC_STI: case ZYDIS_MNEMONIC_CPUID:
    case ZYDIS_MNEMONIC_UD0: case ZYDIS_MNEMONIC_UD1: case ZYDIS_MNEMONIC_UD2: case ZYDIS_MNEMONIC_RDMSR:
    case ZYDIS_MNEMONIC_WRMSR: case ZYDIS_MNEMONIC_RDPMC: case ZYDIS_MNEMONIC_WBINVD: case ZYDIS_MNEMONIC_INVD:
    case ZYDIS_MNEMONIC_INVLPG: case ZYDIS_MNEMONIC_CLTS: case ZYDIS_MNEMONIC_LGDT: case ZYDIS_MNEMONIC_LIDT:
    case ZYDIS_MNEMONIC_LLDT: case ZYDIS_MNEMONIC_LTR: case ZYDIS_MNEMONIC_LMSW:
    /* the x87's and SSE's control state: what follows may be made for another */
    case ZYDIS_MNEMONIC_FLDCW: case ZYDIS_MNEMONIC_FNINIT: case ZYDIS_MNEMONIC_FRSTOR: case ZYDIS_MNEMONIC_FXRSTOR:
    case ZYDIS_MNEMONIC_FLDENV: case ZYDIS_MNEMONIC_LDMXCSR: case ZYDIS_MNEMONIC_FNSAVE: case ZYDIS_MNEMONIC_EMMS:
    /* the flags as a whole */
    case ZYDIS_MNEMONIC_POPFD: case ZYDIS_MNEMONIC_POPF:
        return true;
    case ZYDIS_MNEMONIC_MOV:
        /* to and from control and debug registers */
        return in.opcode_map == ZYDIS_OPCODE_MAP_0F && in.opcode >= 0x20 && in.opcode <= 0x23;
    default:
        return false;
    }
}

enum Tail { TAIL_NONE, TAIL_EXIT, TAIL_HOOK, TAIL_UD, TAIL_PROBE, TAIL_SPIN };

struct Decoded {
    Tail tail = TAIL_NONE;
    uint32_t tail_eip = 0;
    uint64_t dep_end = 0;
};

static thread_local Decoded g_dec;
/* the "interpreted" lines' count (Translator::run): each run logs its first 200 */
static unsigned g_interp_logged;

bool Translator::decode()
{
    const uint32_t start = b->eip;
    uint32_t at = start;
    unsigned n = 0;
    Decoded &d = g_dec;
    d = Decoded();
    d.dep_end = (uint64_t)start + 1;
    /* a spin-wait's start (cpu/spin.h): the kernel decides each pass whether
     * the host waits for an interrupt meanwhile, then runs it (the bypass
     * translation). Its whole loop is what the block depends on. */
    uint32_t spin_end;
    if (!b->bypass && rt.cfg->spin_waits && !(rt.cfg->hook_query && rt.cfg->hook_query(rt.cfg->opaque, start)) &&
        nc_spin_analyze(rt.dec, rt.cfg->membase, start, guest_readable, &spin_end)) {
        d.dep_end = spin_end;
        d.tail = TAIL_SPIN;
        d.tail_eip = start;
        b->end = start;
        return true;
    }
    int domain = 0; /* 1 x87, 2 MMX */
    for (;;) {
        const bool hooked = rt.cfg->hook_query && !(b->bypass && n == 0) && rt.cfg->hook_query(rt.cfg->opaque, at);
        if (hooked) {
            d.dep_end = std::max(d.dep_end, (uint64_t)at + 1);
            d.tail = TAIL_HOOK;
            d.tail_eip = at;
            break;
        }
        if (n >= rt.max_insns || (n && ((at ^ start) & ~0xFFFu) && (at & 0xFFF) == 0 && n > 32)) {
            d.tail = TAIL_EXIT;
            d.tail_eip = at;
            break;
        }
        if (!guest_readable(at, 1)) {
            d.tail = n ? TAIL_EXIT : TAIL_PROBE;
            d.tail_eip = at;
            break;
        }
        const uint32_t avail = guest_readable(at, ZYDIS_MAX_INSTRUCTION_LENGTH) ? ZYDIS_MAX_INSTRUCTION_LENGTH
                                                                               : 0x1000 - (at & 0xFFF);
        Insn ins;
        const uint8_t *ib = rt.cfg->membase + at;
        const bool mmx66 = avail >= 3 && ib[0] == 0x66 && ib[1] == 0x0F && mmx_opcode(ib[2]);
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(rt.dec, ib + (mmx66 ? 1 : 0),
                                                 avail - (mmx66 ? 1 : 0), &ins.in, ins.ops))) {
            d.dep_end = std::max(d.dep_end, (uint64_t)at + 1);
            d.tail = TAIL_UD;
            d.tail_eip = at;
            break;
        }
        if (mmx66) {
            ins.in.length++;
        }
        const int dom = fp_class(ins.in) ? 1 : mmx_class(ins) ? 2 : 0;
        if (dom && domain && dom != domain) {
            d.tail = TAIL_EXIT;
            d.tail_eip = at;
            break;
        }
        if (dom) {
            domain = dom;
        }
        ins.eip = at;
        ins.live = FL_ALL;
        insns.push_back(ins);
        n++;
        at += ins.in.length;
        if (ends_block(ins.in)) {
            break;
        }
    }
    if (at > start) {
        d.dep_end = std::max(d.dep_end, (uint64_t)at);
    }
    b->end = at;
    return true;
}

/* flags an instruction reads and writes (Zydis's tables, with what they
 * can't say: a shift by CL that is 0 changes nothing) */
static void flag_use(const Insn &i, uint32_t &rd, uint32_t &wr)
{
    rd = 0;
    wr = 0;
    if (i.in.cpu_flags) {
        rd = i.in.cpu_flags->tested & FL_ALL;
        wr = (i.in.cpu_flags->modified | i.in.cpu_flags->set_0 | i.in.cpu_flags->set_1 | i.in.cpu_flags->undefined) &
             FL_ALL;
    }
    switch (i.in.mnemonic) {
    case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR: case ZYDIS_MNEMONIC_ROL:
    case ZYDIS_MNEMONIC_ROR: case ZYDIS_MNEMONIC_RCL: case ZYDIS_MNEMONIC_RCR: case ZYDIS_MNEMONIC_SHLD:
    case ZYDIS_MNEMONIC_SHRD:
        if (i.ops[i.in.operand_count_visible - 1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            rd |= wr;
        } else if (!(i.ops[i.in.operand_count_visible - 1].imm.value.u & 31)) {
            wr = 0; /* a count of 0: nothing changes */
        }
        break;
    /* the flags they leave undefined stay as they were (as the interpreter
     * leaves them) */
    case ZYDIS_MNEMONIC_BSF: case ZYDIS_MNEMONIC_BSR:
        wr = FL_ZF;
        break;
    case ZYDIS_MNEMONIC_BT: case ZYDIS_MNEMONIC_BTS: case ZYDIS_MNEMONIC_BTR: case ZYDIS_MNEMONIC_BTC:
        wr = FL_CF;
        break;
    /* exits to the interpreter part way (a direction flag set): all of them */
    case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_MOVSD:
    case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_STOSD:
    case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD:
    case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD:
    case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_CMPSD:
        rd = FL_ALL;
        break;
    default:
        break;
    }
}

/* The flags guest code from at on reads before it writes them, following
 * direct jumps and calls, both ways of a conditional one (depth deep),
 * at most budget instructions; what it can't see the end of (a return, an
 * indirect jump, a system op, a hook) reads all it hasn't written. The
 * pages it decodes are the block's too: its code changed, the block goes.
 * Code that changes unwatched (page_checked) can't be told from here. */
uint32_t Translator::flags_read_from(uint32_t at, int depth, unsigned &budget)
{
    uint32_t needed = 0, written = 0;
    for (;;) {
        if ((written & FL_ALL) == FL_ALL) {
            return needed;
        }
        if (at == b->eip) {
            /* back to the block (a loop): what it reads before it writes them */
            return needed | (self_in & ~written);
        }
        if (!budget || (rt.cfg->hook_query && rt.cfg->hook_query(rt.cfg->opaque, at)) || !guest_readable(at, 1)) {
            break;
        }
        budget--;
        const uint32_t avail = guest_readable(at, ZYDIS_MAX_INSTRUCTION_LENGTH) ? ZYDIS_MAX_INSTRUCTION_LENGTH
                                                                               : 0x1000 - (at & 0xFFF);
        Insn ins;
        const uint8_t *ib = rt.cfg->membase + at;
        const bool mmx66 = avail >= 3 && ib[0] == 0x66 && ib[1] == 0x0F && mmx_opcode(ib[2]);
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(rt.dec, ib + (mmx66 ? 1 : 0),
                                                 avail - (mmx66 ? 1 : 0), &ins.in, ins.ops))) {
            break;
        }
        if (mmx66) {
            ins.in.length++;
        }
        for (uint32_t p : {at >> 12, (at + ins.in.length - 1) >> 12}) {
            if (page_checked(cpu, p)) {
                return needed | (FL_ALL & ~written);
            }
            if (std::find(b->extra_pages.begin(), b->extra_pages.end(), p) == b->extra_pages.end()) {
                b->extra_pages.push_back(p);
            }
        }
        uint32_t rd, wr;
        flag_use(ins, rd, wr);
        needed |= rd & ~written;
        written |= wr;
        const uint32_t next = at + ins.in.length;
        const ZydisDecodedOperand &o0 = ins.ops[0];
        const bool rel = o0.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && ins.in.meta.branch_type != ZYDIS_BRANCH_TYPE_FAR &&
                         ins.in.operand_width == 32;
        switch (ins.in.meta.category) {
        case ZYDIS_CATEGORY_COND_BR:
            if (!rel || depth <= 0) {
                return needed | (FL_ALL & ~written);
            }
            return needed | ((flags_read_from(next + (uint32_t)o0.imm.value.s, depth - 1, budget) |
                              flags_read_from(next, depth - 1, budget)) & ~written);
        case ZYDIS_CATEGORY_UNCOND_BR:
        case ZYDIS_CATEGORY_CALL:
            if (!rel) {
                return needed | (FL_ALL & ~written);
            }
            at = next + (uint32_t)o0.imm.value.s;
            continue;
        default:
            break;
        }
        if (ends_block(ins.in)) {
            /* a system op or another of the core's: all of them (it may switch threads) */
            return needed | (FL_ALL & ~written);
        }
        at = next;
    }
    return needed | (FL_ALL & ~written);
}

/* The flags read after the block: its successors' (the end it was decoded to) */
uint32_t Translator::block_live_out(int tail, uint32_t tail_eip)
{
    unsigned budget = 48;
    if (tail == 1) {
        return flags_read_from(tail_eip, 2, budget);
    }
    if (tail != 0 || insns.empty()) {
        return FL_ALL;
    }
    const Insn &last = insns.back();
    const uint32_t next = last.eip + last.in.length;
    const ZydisDecodedOperand &o0 = last.ops[0];
    const bool rel = o0.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && last.in.meta.branch_type != ZYDIS_BRANCH_TYPE_FAR &&
                     last.in.operand_width == 32;
    switch (last.in.meta.category) {
    case ZYDIS_CATEGORY_COND_BR:
        return rel ? flags_read_from(next + (uint32_t)o0.imm.value.s, 2, budget) | flags_read_from(next, 2, budget)
                   : FL_ALL;
    case ZYDIS_CATEGORY_UNCOND_BR:
    case ZYDIS_CATEGORY_CALL:
        return rel ? flags_read_from(next + (uint32_t)o0.imm.value.s, 2, budget) : FL_ALL;
    default:
        /* (a FLDCW and the like ends a block: what follows goes on) */
        return ends_block(last.in) && last.in.meta.category != ZYDIS_CATEGORY_X87_ALU &&
                       last.in.meta.isa_ext != ZYDIS_ISA_EXT_X87 && last.in.mnemonic != ZYDIS_MNEMONIC_LDMXCSR &&
                       last.in.mnemonic != ZYDIS_MNEMONIC_EMMS
                   ? FL_ALL
                   : flags_read_from(next, 2, budget);
    }
}

/* the flags the block reads before it writes them (liveness() run with what follows reading none) */
uint32_t Translator::block_live_in()
{
    uint32_t rd, wr;
    flag_use(insns[0], rd, wr);
    return (insns[0].live & ~wr) | rd;
}

void Translator::liveness()
{
    uint32_t live = live_out;
    for (size_t k = insns.size(); k-- > 0;) {
        insns[k].live = live;
        uint32_t rd, wr;
        flag_use(insns[k], rd, wr);
        live = (live & ~wr) | rd;
    }
}

/* ------------------------------------------------------------- the ALU */

/* the immediate operand, sign-extended as decoded, cut to the size */
static uint32_t imm_of(const ZydisDecodedOperand &o, unsigned size)
{
    const uint32_t v = (uint32_t)o.imm.value.u;
    return size == 4 ? v : size == 2 ? (v & 0xFFFF) : (v & 0xFF);
}

Translator::Result Translator::alu(ZydisMnemonic m)
{
    const Insn &ins = I();
    const ZydisDecodedOperand &d = ins.ops[0], &s = ins.ops[1];
    const unsigned size = ins.in.operand_width / 8;
    if (size != 1 && size != 2 && size != 4) {
        return FALLBACK;
    }
    const bool cmp = m == ZYDIS_MNEMONIC_CMP, test = m == ZYDIS_MNEMONIC_TEST;
    const bool writes = !cmp && !test;
    const bool logic = m == ZYDIS_MNEMONIC_AND || m == ZYDIS_MNEMONIC_OR || m == ZYDIS_MNEMONIC_XOR || test;
    const bool carry_in = m == ZYDIS_MNEMONIC_ADC || m == ZYDIS_MNEMONIC_SBB;
    const bool sub = m == ZYDIS_MNEMONIC_SUB || cmp || m == ZYDIS_MNEMONIC_SBB;
    const bool nz = (live() & FL_NZCV) != 0;
    const bool pa = (live() & (FL_PF | FL_AF)) != 0;
    if (carry_in && size != 4 && nz) {
        return FALLBACK;
    }

    /* the operands: a (the destination's value), b */
    MemRef md{};
    const bool dmem = d.type == ZYDIS_OPERAND_TYPE_MEMORY;
    bool late_carry = false;    /* ADC / SBB to memory: the flags after the store */
    GReg gd{};
    unsigned ra;
    if (dmem) {
        if (!ea(d, T0, md)) {
            return FALLBACK;
        }
        mem(lg(size), 1, T1, md);
        ra = T1;
    } else {
        gd = gr(d.reg.value);
        if (gd.idx < 0) {
            return FALLBACK;
        }
        ra = rreg(gd, T1, false);
    }
    bool bimm = false;
    uint32_t imm = 0;
    unsigned rb = T2;
    if (s.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        bimm = true;
        imm = imm_of(s, size);
    } else if (s.type == ZYDIS_OPERAND_TYPE_REGISTER) {
        const GReg gs = gr(s.reg.value);
        if (gs.idx < 0) {
            return FALLBACK;
        }
        rb = rreg(gs, T2, false);
    } else {
        MemRef ms;
        if (!ea(s, T3, ms)) {
            return FALLBACK;
        }
        mem(lg(size), 1, T2, ms);
        rb = T2;
    }
    auto b_in_reg = [&]() {
        if (bimm) {
            a.movi(T2, imm);
            bimm = false;
            rb = T2;
        }
    };

    /* the result's register: the guest's own for a 32-bit register destination */
    const unsigned res = (!dmem && size == 4 && writes) ? greg(gd.idx) : T4;
    unsigned aux = T5;
    if (pa && !logic) {
        if (bimm) {
            a.movi(T6, imm);
            a.eor(aux, ra, T6);
        } else {
            a.eor(aux, ra, rb);
        }
    }

    if (size == 4 || !nz) {
        const bool fl = nz && size == 4;
        switch (m) {
        case ZYDIS_MNEMONIC_ADD:
        case ZYDIS_MNEMONIC_SUB:
        case ZYDIS_MNEMONIC_CMP: {
            const unsigned rd = writes || pa ? res : (fl ? (unsigned)ZR : res);
            bool sw = false; /* the opposite operation with -imm */
            if (bimm && !Asm::addsub_imm_ok(imm) && imm && Asm::addsub_imm_ok(0u - imm) && size == 4) {
                sw = true;
            }
            if (bimm && !sw && !Asm::addsub_imm_ok(imm)) {
                b_in_reg();
            }
            const bool op_sub = sub != sw;
            if (bimm) {
                a.addsub_imm(false, op_sub, fl, rd, ra, sw ? 0u - imm : imm);
            } else {
                a.addsub_r(false, op_sub, fl, rd, ra, rb);
            }
            if (fl) {
                inv = sub;
            }
            break;
        }
        case ZYDIS_MNEMONIC_ADC:
        case ZYDIS_MNEMONIC_SBB:
            b_in_reg();
            if (sub) {
                if (!inv) {
                    cfinv();
                }
            } else {
                flags_normal();
            }
            /* to memory: the flags only once the store is done, so a store
             * that faults and is run again (a title's own page fault, SEH)
             * finds the carry it started with */
            late_carry = fl && dmem && writes;
            a.adc(false, sub, fl && !late_carry, res, ra, rb);
            inv = sub;
            break;
        default: {
            const unsigned opc = m == ZYDIS_MNEMONIC_OR ? 1 : m == ZYDIS_MNEMONIC_XOR ? 2 : (fl ? 3 : 0);
            const unsigned rd = writes || pa ? res : (fl ? (unsigned)ZR : res);
            if (!bimm || !a.logic_imm(false, opc, rd, ra, imm)) {
                b_in_reg();
                a.logic_r(false, opc, false, rd, ra, rb);
            }
            if (fl) {
                if (opc != 3) {
                    a.tst(rd, rd);
                }
                inv = false;
            }
            break;
        }
        }
    } else {
        /* 8 and 16 bits with flags: the operands at the top of 32 bits */
        const unsigned sh = 32 - 8 * size;
        b_in_reg();
        if (logic) {
            const unsigned opc = m == ZYDIS_MNEMONIC_OR ? 1 : m == ZYDIS_MNEMONIC_XOR ? 2 : 0;
            a.logic_r(false, opc, false, res, ra, rb);
            a.lsl_i(T6, res, sh);
            a.tst(T6, T6);
            inv = false;
        } else {
            a.lsl_i(T6, ra, sh);
            a.addsub_r(false, sub, true, T6, T6, rb, LSL, sh);
            inv = sub;
            if (writes || pa) {
                a.lsr_i(res, T6, sh);
            }
        }
    }

    if (pa) {
        store_pfaf(res, logic ? res : aux);
    }
    if (writes) {
        if (dmem) {
            mem(lg(size), 0, res, md);
            if (late_carry) {
                a.adc(false, m == ZYDIS_MNEMONIC_SBB, true, ZR, ra, rb);
            }
        } else if (res != greg(gd.idx)) {
            wreg(gd, res);
        }
    }
    return CONTINUE;
}

Translator::Result Translator::incdec(bool dec)
{
    const Insn &ins = I();
    const ZydisDecodedOperand &d = ins.ops[0];
    const unsigned size = ins.in.operand_width / 8;
    const bool nzv = (live() & (FL_ZF | FL_SF | FL_OF)) != 0;
    const bool cf = (live() & FL_CF) != 0;
    const bool pa = (live() & (FL_PF | FL_AF)) != 0;
    MemRef md{};
    GReg gd{};
    unsigned ra;
    const bool dmem = d.type == ZYDIS_OPERAND_TYPE_MEMORY;
    if (dmem) {
        if (!ea(d, T0, md)) {
            return FALLBACK;
        }
        mem(lg(size), 1, T1, md);
        ra = T1;
    } else {
        gd = gr(d.reg.value);
        if (gd.idx < 0) {
            return FALLBACK;
        }
        ra = rreg(gd, T1, false);
    }
    const unsigned res = (!dmem && size == 4) ? greg(gd.idx) : T4;
    if (pa && res == ra) {
        a.mov(T5, ra);
        ra = T5;
    }
    if (nzv && cf) {
        a.cset(T3, inv ? CC : CS);
    }
    if (size == 4 || !nzv) {
        a.addsub_imm(false, dec, nzv && size == 4, res, ra, 1);
    } else {
        const unsigned sh = 32 - 8 * size;
        a.lsl_i(T6, ra, sh);
        a.movi(T7, 1u << sh);
        a.addsub_r(false, dec, true, T6, T6, T7);
        a.lsr_i(res, T6, sh);
    }
    if (nzv) {
        if (cf) {
            rmif(T3, 63, 2);
            inv = false;
        } else {
            inv = dec;
        }
    }
    if (pa) {
        store_pfaf(res, ra);
    }
    if (dmem) {
        mem(lg(size), 0, res, md);
    } else if (res != greg(gd.idx)) {
        wreg(gd, res);
    }
    return CONTINUE;
}

/* ------------------------------------------------------------- shifts */

Translator::Result Translator::shift(ZydisMnemonic m)
{
    const Insn &ins = I();
    const ZydisDecodedOperand &d = ins.ops[0], &c = ins.ops[1];
    const unsigned size = ins.in.operand_width / 8, bits = 8 * size;
    const bool rot = m == ZYDIS_MNEMONIC_ROL || m == ZYDIS_MNEMONIC_ROR;
    const bool fl = (live() & (rot ? (FL_CF | FL_OF) : FL_ALL)) != 0;
    const bool pa = !rot && (live() & (FL_PF | FL_AF)) != 0;
    const bool by_cl = c.type == ZYDIS_OPERAND_TYPE_REGISTER;
    unsigned n = by_cl ? 0 : (unsigned)(c.imm.value.u & 31);
    if (!by_cl && n == 0) {
        return CONTINUE;
    }
    if (!by_cl && !rot && n >= bits) {
        return FALLBACK;
    }
    MemRef md{};
    GReg gd{};
    unsigned ra;
    const bool dmem = d.type == ZYDIS_OPERAND_TYPE_MEMORY;
    if (dmem) {
        if (!ea(d, T0, md)) {
            return FALLBACK;
        }
        mem(lg(size), 1, T1, md);
        ra = T1;
    } else {
        gd = gr(d.reg.value);
        if (gd.idx < 0) {
            return FALLBACK;
        }
        ra = rreg(gd, T1, true);
        if (size < 4 && m == ZYDIS_MNEMONIC_SAR) {
            if (size == 1) {
                a.sxtb(T1, ra);
            } else {
                a.sxth(T1, ra);
            }
            ra = T1;
        }
    }
    if (dmem && size < 4) {
        if (m == ZYDIS_MNEMONIC_SAR) {
            if (size == 1) {
                a.sxtb(T1, T1);
            } else {
                a.sxth(T1, T1);
            }
        }
    }
    uint32_t *skip = nullptr;
    if (by_cl) {
        /* a count of 0 changes nothing, flags included: one state either way */
        if (fl) {
            flags_normal();
        }
        if (rot && size < 4) {
            /* the count's rotation within the operand */
            a.logici(false, 0, T2, greg(NC_ECX), 31);
            skip = a.p;
            a.cbz(T2, a.p);
            a.logici(false, 0, T2, T2, bits - 1);
        } else {
            a.logici(false, 0, T2, greg(NC_ECX), 31);
            skip = a.p;
            a.cbz(T2, a.p);
        }
    }
    const unsigned res = T4;
    /* T6: the 64-bit form whose bit 32 (left) or 31 (right) is CF */
    switch (m) {
    case ZYDIS_MNEMONIC_SHL:
        if (by_cl) {
            a.lsl_i(T6, ra, 32 - bits, true);
            a.lslv(T6, T6, T2, true);
            a.lsr_i(res, T6, 32 - bits, true);
        } else {
            a.lsl_i(T6, ra, 32 - bits + n, true);
            a.lsr_i(res, T6, 32 - bits, true);
        }
        break;
    case ZYDIS_MNEMONIC_SHR:
        a.lsl_i(T6, ra, 32, true);
        if (by_cl) {
            a.lsrv(T6, T6, T2, true);
        } else {
            a.lsr_i(T6, T6, n, true);
        }
        a.lsr_i(res, T6, 32, true);
        break;
    case ZYDIS_MNEMONIC_SAR:
        a.lsl_i(T6, ra, 32, true);
        if (by_cl) {
            a.asrv(T6, T6, T2, true);
        } else {
            a.asr_i(T6, T6, n, true);
        }
        a.lsr_i(res, T6, 32, true);
        break;
    case ZYDIS_MNEMONIC_ROL:
    case ZYDIS_MNEMONIC_ROR:
        if (size == 4) {
            if (by_cl) {
                if (m == ZYDIS_MNEMONIC_ROL) {
                    a.sub(T3, ZR, T2);
                    a.rorv(res, ra, T3);
                } else {
                    a.rorv(res, ra, T2);
                }
            } else {
                a.ror_i(res, ra, m == ZYDIS_MNEMONIC_ROL ? (32 - n) & 31 : n);
            }
        } else {
            /* the value repeated to fill 32 bits, rotated */
            const unsigned k = by_cl ? 0 : n % bits;
            if (size == 1) {
                a.orr(T3, ra, ra, false, LSL, 8);
                a.orr(T3, T3, T3, false, LSL, 16);
            } else {
                a.orr(T3, ra, ra, false, LSL, 16);
            }
            if (by_cl) {
                if (m == ZYDIS_MNEMONIC_ROL) {
                    a.sub(T5, ZR, T2);
                    a.rorv(res, T3, T5);
                } else {
                    a.rorv(res, T3, T2);
                }
            } else {
                a.ror_i(res, T3, m == ZYDIS_MNEMONIC_ROL ? (32 - k) & 31 : k);
            }
            if (size == 1) {
                a.uxtb(res, res);
            } else {
                a.uxth(res, res);
            }
        }
        break;
    default:
        return FALLBACK;
    }
    if (fl) {
        const unsigned top = bits - 1;
        if (rot) {
            /* CF and OF only: C from CF, V from OF */
            if (m == ZYDIS_MNEMONIC_ROL) {
                a.logici(false, 0, T3, res, 1);                 /* CF: bit 0 */
                a.eor(T5, T3, res, false, LSR, top);               /* OF: MSB ^ CF */
            } else {
                a.ubfx(T3, res, top, 1);                           /* CF: MSB */
                a.eor(T5, res, res, false, LSR, 1);
                a.ubfx(T5, T5, top - 1, 1);                        /* OF: the two top bits differ */
            }
            a.orr(T3, T5, T3, false, LSL, 1);
            rmif(T3, 0, 3);
            inv = false;
        } else {
            /* SF ZF from the result, CF from T6, OF for a count of 1 */
            a.lsl_i(T5, res, 32 - bits);
            a.tst(T5, T5);
            if (m == ZYDIS_MNEMONIC_SHL) {
                a.lsr_i(T3, T6, 32, true);   /* bit 0: CF (the bit above the result) */
            } else {
                a.lsr_i(T3, T6, 31, true);   /* bit 0: CF (the bit below) */
            }
            a.logici(false, 0, T3, T3, 1);
            unsigned mask = 2;
            if (m == ZYDIS_MNEMONIC_SHL) {
                /* OF = MSB ^ CF (defined for a count of 1; given for any) */
                a.eor(T5, T3, res, false, LSR, top);
                a.logici(false, 0, T5, T5, 1);
                a.orr(T3, T5, T3, false, LSL, 1);
                mask = 3;
            } else if (m == ZYDIS_MNEMONIC_SHR) {
                /* OF = the operand's MSB */
                a.ubfx(T5, ra, top, 1);
                a.orr(T3, T5, T3, false, LSL, 1);
                mask = 3;
            } else {
                a.lsl_i(T3, T3, 1);
            }
            rmif(T3, 0, mask);
            inv = false;
        }
    }
    if (pa) {
        store_pfaf(res, res);
    }
    if (dmem) {
        mem(lg(size), 0, res, md);
    } else {
        wreg(gd, res);
    }
    if (skip) {
        Asm::patch(skip, a.p);
    }
    return CONTINUE;
}

Translator::Result Translator::shiftd(bool left)
{
    const Insn &ins = I();
    const ZydisDecodedOperand &d = ins.ops[0], &s = ins.ops[1], &c = ins.ops[2];
    if (ins.in.operand_width != 32 || s.type != ZYDIS_OPERAND_TYPE_REGISTER) {
        return FALLBACK;
    }
    const bool fl = (live() & FL_ALL) != 0;
    const bool by_cl = c.type == ZYDIS_OPERAND_TYPE_REGISTER;
    const unsigned n = by_cl ? 0 : (unsigned)(c.imm.value.u & 31);
    if (!by_cl && !n) {
        return CONTINUE;
    }
    MemRef md{};
    unsigned ra;
    const bool dmem = d.type == ZYDIS_OPERAND_TYPE_MEMORY;
    if (dmem) {
        if (!ea(d, T0, md)) {
            return FALLBACK;
        }
        mem(2, 1, T1, md);
        ra = T1;
    } else {
        ra = greg(gr(d.reg.value).idx);
    }
    const unsigned rs = greg(gr(s.reg.value).idx);
    uint32_t *skip = nullptr;
    if (by_cl) {
        if (fl) {
            flags_normal();
        }
        a.logici(false, 0, T2, greg(NC_ECX), 31);
        skip = a.p;
        a.cbz(T2, a.p);
    } else {
        a.movz(T2, n);
    }
    /* T7: the pair (left dst:src, right src:dst), T6 it shifted, T4 the result */
    a.lsl_i(T7, left ? ra : rs, 32, true);
    a.orr(T7, T7, left ? rs : ra, true);
    if (left) {
        a.lslv(T6, T7, T2, true);
        a.lsr_i(T4, T6, 32, true);
    } else {
        a.lsrv(T4, T7, T2, true);
    }
    if (fl) {
        /* CF: the last bit out (left: pair bit 64-n; right: pair bit n-1) */
        if (left) {
            a.movz(T8, 64);
            a.sub(T8, T8, T2);
        } else {
            a.addsub_imm(false, true, false, T8, T2, 1);
        }
        a.lsrv(T3, T7, T8, true);
        a.logici(false, 0, T3, T3, 1);
        a.lsl_i(T3, T3, 1);
        /* OF: the sign changed (defined for a count of 1; the others as the
         * Pentium III gives it, the same sum) */
        a.eor(T9, T4, ra);
        a.lsr_i(T9, T9, 31);
        a.orr(T3, T3, T9);
        a.tst(T4, T4);
        rmif(T3, 0, 3);
        inv = false;
        if (live() & (FL_PF | FL_AF)) {
            store_pfaf(T4, T4);
        }
    }
    if (dmem) {
        mem(2, 0, T4, md);
    } else {
        a.mov(ra, T4);
    }
    if (skip) {
        Asm::patch(skip, a.p);
    }
    return CONTINUE;
}

/* --------------------------------------------------- multiply, divide */

Translator::Result Translator::muldiv(ZydisMnemonic m)
{
    const Insn &ins = I();
    const unsigned size = ins.in.operand_width / 8;
    const bool fl = (live() & (FL_CF | FL_OF)) != 0;
    const bool pa = (live() & (FL_PF | FL_AF)) != 0;
    auto operand = [&](const ZydisDecodedOperand &o, unsigned tmp, unsigned memtmp, bool sign) -> int {
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            const GReg g = gr(o.reg.value);
            if (g.idx < 0) {
                return -1;
            }
            const unsigned r = rreg(g, tmp, true);
            if (sign && g.size < 4) {
                if (g.size == 1) {
                    a.sxtb(tmp, r);
                } else {
                    a.sxth(tmp, r);
                }
                return (int)tmp;
            }
            return (int)r;
        }
        if (o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            a.movi(tmp, (uint32_t)o.imm.value.s);
            return (int)tmp;
        }
        MemRef mr;
        if (!ea(o, memtmp, mr)) {
            return -1;
        }
        const unsigned sz = o.size / 8;
        mem(lg(sz), sign && sz < 4 ? 3 : 1, tmp, mr);
        return (int)tmp;
    };
    /* CF = OF = the full product doesn't fit (Z clear) */
    auto cfof_from_ne = [&]() {
        a.cset(T7, NE);
        a.orr(T7, T7, T7, false, LSL, 1);
        rmif(T7, 0, 3);
        inv = false;
    };
    if (m == ZYDIS_MNEMONIC_IMUL && ins.in.operand_count_visible >= 2) {
        const GReg gd = gr(ins.ops[0].reg.value);
        if (gd.idx < 0 || (size != 4 && size != 2)) {
            return FALLBACK;
        }
        int r1, r2;
        if (ins.in.operand_count_visible == 3) {
            r1 = operand(ins.ops[1], T1, T0, true);
            r2 = operand(ins.ops[2], T2, T0, true);
        } else {
            r1 = operand(ins.ops[0], T1, T0, true);
            r2 = operand(ins.ops[1], T2, T0, true);
        }
        if (r1 < 0 || r2 < 0) {
            return FALLBACK;
        }
        if (size == 4 && !fl) {
            a.mul(T3, (unsigned)r1, (unsigned)r2);
        } else if (size == 4) {
            a.smull(T3, (unsigned)r1, (unsigned)r2);
            a.addsub_x(true, true, true, ZR, T3, T3, SXTW);
            cfof_from_ne();
        } else {
            a.mul(T3, (unsigned)r1, (unsigned)r2);
            if (fl) {
                a.addsub_x(false, true, true, ZR, T3, T3, SXTH);
                cfof_from_ne();
            }
        }
        if (pa) {
            store_pfaf(T3, T3);
        }
        wreg(gd, T3);
        return CONTINUE;
    }
    const bool sign = m == ZYDIS_MNEMONIC_IMUL || m == ZYDIS_MNEMONIC_IDIV;
    const unsigned eax = greg(NC_EAX), edx = greg(NC_EDX);
    const int rs = operand(ins.ops[0], T2, T0, sign);
    if (rs < 0) {
        return FALLBACK;
    }
    if (m == ZYDIS_MNEMONIC_MUL || m == ZYDIS_MNEMONIC_IMUL) {
        if (size == 4) {
            if (sign) {
                a.smull(T3, eax, (unsigned)rs);
            } else {
                a.umull(T3, eax, (unsigned)rs);
            }
            if (fl) {
                if (sign) {
                    a.addsub_x(true, true, true, ZR, T3, T3, SXTW);
                } else {
                    a.cmp(ZR, T3, true, LSR, 32);
                }
                cfof_from_ne();
            }
            a.lsr_i(edx, T3, 32, true);
            a.mov(eax, T3);
        } else if (size == 2) {
            if (sign) {
                a.sxth(T1, eax);
            } else {
                a.uxth(T1, eax);
            }
            a.mul(T3, T1, (unsigned)rs);
            if (fl) {
                if (sign) {
                    a.addsub_x(false, true, true, ZR, T3, T3, SXTH);
                } else {
                    a.cmp(ZR, T3, false, LSR, 16);
                }
                cfof_from_ne();
            }
            a.bfi(eax, T3, 0, 16);
            a.lsr_i(T3, T3, 16);
            a.bfi(edx, T3, 0, 16);
        } else {
            if (sign) {
                a.sxtb(T1, eax);
            } else {
                a.uxtb(T1, eax);
            }
            a.mul(T3, T1, (unsigned)rs);
            if (fl) {
                if (sign) {
                    a.addsub_x(false, true, true, ZR, T3, T3, SXTB);
                } else {
                    a.cmp(ZR, T3, false, LSR, 8);
                }
                cfof_from_ne();
            }
            a.bfi(eax, T3, 0, 16);
        }
        if (pa) {
            store_pfaf(T3, T3);
        }
        return CONTINUE;
    }
    /* DIV / IDIV: a zero divisor or a quotient that doesn't fit is #DE (the
     * flags are undefined after one, and taken here) */
    uint32_t *zero, *over1 = nullptr, *over2 = nullptr;
    zero = a.p;
    a.cbz((unsigned)rs, a.p);
    if (size == 4) {
        a.lsl_i(T1, edx, 32, true);
        a.orr(T1, T1, eax, true);
        if (sign) {
            a.sxtw(T6, (unsigned)rs);
            a.sdiv(T3, T1, T6, true);
            a.addsub_x(true, true, true, ZR, T3, T3, SXTW);
            over1 = a.p;
            a.bcond(NE, a.p);
            a.msub(T4, T3, T6, T1, true);
        } else {
            a.cmp(edx, (unsigned)rs);
            over1 = a.p;
            a.bcond(CS, a.p);
            a.mov(T6, (unsigned)rs);
            a.udiv(T3, T1, T6, true);
            a.msub(T4, T3, T6, T1, true);
        }
        a.mov(eax, T3);
        a.mov(edx, T4);
    } else if (size == 2) {
        a.uxth(T1, eax);
        a.orr(T1, T1, edx, false, LSL, 16);
        if (sign) {
            a.sdiv(T3, T1, (unsigned)rs);
            a.addsub_x(false, true, true, ZR, T3, T3, SXTH);
        } else {
            a.udiv(T3, T1, (unsigned)rs);
            a.cmp(ZR, T3, false, LSR, 16);
        }
        over1 = a.p;
        a.bcond(NE, a.p);
        a.msub(T4, T3, (unsigned)rs, T1);
        a.bfi(eax, T3, 0, 16);
        a.bfi(edx, T4, 0, 16);
    } else {
        if (sign) {
            a.sxth(T1, eax);
            a.sdiv(T3, T1, (unsigned)rs);
            a.addsub_x(false, true, true, ZR, T3, T3, SXTB);
        } else {
            a.uxth(T1, eax);
            a.udiv(T3, T1, (unsigned)rs);
            a.cmp(ZR, T3, false, LSR, 8);
        }
        over1 = a.p;
        a.bcond(NE, a.p);
        a.msub(T4, T3, (unsigned)rs, T1);
        a.bfi(eax, T3, 0, 8);
        a.bfi(eax, T4, 8, 8);
    }
    (void)over2;
    /* the flags are the comparisons' now: CF / OF are undefined after a
     * division, the others too */
    inv = false;
    const uint32_t at = eip(), len = ins.in.length;
    const bool save_inv = inv;
    const X87State save_x87 = x87;
    cold_branch(zero, [this, at, len, save_inv, save_x87]() {
        inv = save_inv;
        x87 = save_x87;
        exit_sysop(at, NC_SYSOP_DIVIDE_ZERO, len);
    });
    cold_branch(over1, [this, at, len, save_inv, save_x87]() {
        inv = save_inv;
        x87 = save_x87;
        exit_sysop(at, NC_SYSOP_DIVIDE_OVERFLOW, len);
    });
    return CONTINUE;
}

/* ------------------------------------------------------------ strings */

Translator::Result Translator::string_op(ZydisMnemonic m)
{
    const Insn &ins = I();
    if (ins.in.address_width != 32) {
        return FALLBACK;
    }
    unsigned size;
    enum { MOVS, STOS, LODS, CMPS, SCAS } kind;
    switch (m) {
    case ZYDIS_MNEMONIC_CMPSB: size = 1; kind = CMPS; break;
    case ZYDIS_MNEMONIC_CMPSW: size = 2; kind = CMPS; break;
    case ZYDIS_MNEMONIC_CMPSD: size = 4; kind = CMPS; break;
    case ZYDIS_MNEMONIC_SCASB: size = 1; kind = SCAS; break;
    case ZYDIS_MNEMONIC_SCASW: size = 2; kind = SCAS; break;
    case ZYDIS_MNEMONIC_SCASD: size = 4; kind = SCAS; break;
    case ZYDIS_MNEMONIC_MOVSB: size = 1; kind = MOVS; break;
    case ZYDIS_MNEMONIC_MOVSW: size = 2; kind = MOVS; break;
    case ZYDIS_MNEMONIC_MOVSD: size = 4; kind = MOVS; break;
    case ZYDIS_MNEMONIC_STOSB: size = 1; kind = STOS; break;
    case ZYDIS_MNEMONIC_STOSW: size = 2; kind = STOS; break;
    case ZYDIS_MNEMONIC_STOSD: size = 4; kind = STOS; break;
    case ZYDIS_MNEMONIC_LODSB: size = 1; kind = LODS; break;
    case ZYDIS_MNEMONIC_LODSW: size = 2; kind = LODS; break;
    case ZYDIS_MNEMONIC_LODSD: size = 4; kind = LODS; break;
    default: return FALLBACK;
    }
    /* a source from FS: the interpreter's */
    for (unsigned i = 0; i < ins.in.operand_count; i++) {
        if (ins.ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY && ins.ops[i].mem.segment == ZYDIS_REGISTER_FS) {
            return FALLBACK;
        }
    }
    const bool rep = (ins.in.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE | ZYDIS_ATTRIB_HAS_REPNE)) != 0;
    if (rep && kind == LODS) {
        return FALLBACK;
    }
    /* DF set: the interpreter's (rare) */
    a.ldr(16, RS, F_EFLAGS);
    a.ubfx(16, 16, 10, 1);
    uint32_t *df = a.p;
    a.cbnz(16, a.p);        /* (CBNZ: a long block's tail is past TBNZ's 32 KiB) */
    {
        const uint32_t at = eip();
        const bool save_inv = inv;
        const X87State save_x87 = x87;
        cold_branch(df, [this, at, save_inv, save_x87]() {
            inv = save_inv;
            x87 = save_x87;
            exit_interp(at);
        });
    }
    const unsigned esi = greg(NC_ESI), edi = greg(NC_EDI), ecx = greg(NC_ECX), eax = greg(NC_EAX);
    const unsigned sz = lg(size);
    uint32_t *done = nullptr, *top = nullptr;
    if (kind == CMPS || kind == SCAS) {
        /* the flags of CMP a, b each time (a: [ESI] or the accumulator, b:
         * [EDI]); REPE/REPNE stop on ZF. With a count of 0 nothing changes:
         * both ways leave C = CF. */
        const bool repne = (ins.in.attributes & ZYDIS_ATTRIB_HAS_REPNE) != 0;
        const bool pa = (live() & (FL_PF | FL_AF)) != 0;
        const unsigned sh = 32 - 8 * size;
        flags_normal();
        if (rep) {
            done = a.p;
            a.cbz(ecx, a.p);
        }
        top = a.p;
        if (kind == CMPS) {
            const unsigned s = checked ? chk(esi, 0, size) : esi;
            fault_point();
            a.ldst_reg(sz, 1, T1, RM, s, UXTW);
        } else if (size < 4) {
            a.ubfx(T1, eax, 0, 8 * size);
        } else {
            a.mov(T1, eax);
        }
        const unsigned d = checked ? chk(edi, 0, size) : edi;
        fault_point();
        a.ldst_reg(sz, 1, T2, RM, d, UXTW);
        if (kind == CMPS) {
            a.addsub_imm(false, false, false, esi, esi, size);
        }
        a.addsub_imm(false, false, false, edi, edi, size);
        if (pa) {
            a.eor(T5, T1, T2);
            a.sub(T4, T1, T2);
        }
        if (size < 4) {
            a.lsl_i(T3, T1, sh);
            a.cmp(T3, T2, false, LSL, sh);
        } else {
            a.cmp(T1, T2);
        }
        if (rep) {
            a.addsub_imm(false, true, false, ecx, ecx, 1);
            uint32_t *stop = a.p;
            a.bcond(repne ? EQ : NE, a.p);
            a.cbnz(ecx, top);
            Asm::patch(stop, a.p);
        }
        if (pa) {
            store_pfaf(T4, T5);
        }
        cfinv();
        if (done) {
            Asm::patch(done, a.p);
        }
        inv = false;
        return CONTINUE;
    }
    if (rep) {
        done = a.p;
        a.cbz(ecx, a.p);
        top = a.p;
    }
    switch (kind) {
    case MOVS: {
        const unsigned s = checked ? chk(esi, 0, size) : esi;
        fault_point();
        a.ldst_reg(sz, 1, T1, RM, s, UXTW);
        const unsigned d = checked ? chk(edi, 0, size) : edi;
        fault_point();
        a.ldst_reg(sz, 0, T1, RM, d, UXTW);
        a.addsub_imm(false, false, false, esi, esi, size);
        a.addsub_imm(false, false, false, edi, edi, size);
        break;
    }
    case STOS: {
        const unsigned d = checked ? chk(edi, 0, size) : edi;
        fault_point();
        a.ldst_reg(sz, 0, eax, RM, d, UXTW);
        a.addsub_imm(false, false, false, edi, edi, size);
        break;
    }
    case LODS: {
        const unsigned s = checked ? chk(esi, 0, size) : esi;
        fault_point();
        a.ldst_reg(sz, 1, T1, RM, s, UXTW);
        wreg({NC_EAX, size, false}, T1);
        a.addsub_imm(false, false, false, esi, esi, size);
        break;
    }
    default:
        break;
    }
    if (rep) {
        a.addsub_imm(false, true, false, ecx, ecx, 1);
        a.cbnz(ecx, top);
        Asm::patch(done, a.p);
    }
    return CONTINUE;
}

/* ------------------------------------------------------- control flow */

Translator::Result Translator::jcc(unsigned cc)
{
    const uint32_t target = next_eip() + (uint32_t)I().ops[0].imm.value.s;
    const uint32_t fall = next_eip();
    uint32_t *site;
    if ((cc & 0xE) == 0xA) {
        parity_branch(!(cc & 1), &site);
    } else {
        const Cond c = cond(cc);
        site = a.p;
        a.bcond(c, a.p);
    }
    const bool save_inv = inv;
    const X87State save_x87 = x87;
    /* nothing to do on the way out: the B.cond is the taken way's exit */
    const bool direct = (cc & 0xE) != 0xA && !x87.used && !x87.mmx && !(inv && (live_out & FL_CF));
    if (direct) {
        exits.push_back({site, target, true});
    }
    exit_prep(true);
    exit_to(fall);
    if (direct) {
        return END;
    }
    Asm::patch(site, a.p);
    inv = save_inv;
    x87 = save_x87;
    exit_prep(true);
    exit_to(target);
    return END;
}

Translator::Result Translator::loopcc(ZydisMnemonic m)
{
    const Insn &ins = I();
    if (ins.in.address_width != 32) {
        return FALLBACK;
    }
    const uint32_t target = next_eip() + (uint32_t)ins.ops[0].imm.value.s;
    const uint32_t fall = next_eip();
    const unsigned ecx = greg(NC_ECX);
    uint32_t *taken, *zf = nullptr;
    if (m == ZYDIS_MNEMONIC_JECXZ) {
        taken = a.p;
        a.cbz(ecx, a.p);
    } else {
        a.addsub_imm(false, true, false, ecx, ecx, 1);
        if (m == ZYDIS_MNEMONIC_LOOP) {
            taken = a.p;
            a.cbnz(ecx, a.p);
        } else {
            /* LOOPE: ECX != 0 and ZF; LOOPNE: ECX != 0 and !ZF */
            uint32_t *out = a.p;
            a.cbz(ecx, a.p);
            taken = a.p;
            a.bcond(m == ZYDIS_MNEMONIC_LOOPE ? EQ : NE, a.p);
            zf = out;
        }
    }
    const bool save_inv = inv;
    const X87State save_x87 = x87;
    if (zf) {
        Asm::patch(zf, a.p);
    }
    exit_prep(true);
    exit_to(fall);
    Asm::patch(taken, a.p);
    inv = save_inv;
    x87 = save_x87;
    exit_prep(true);
    exit_to(target);
    return END;
}

Translator::Result Translator::call()
{
    const Insn &ins = I();
    const ZydisDecodedOperand &o = ins.ops[0];
    if (ins.in.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR || ins.in.operand_width != 32) {
        exit_sysop(eip(), NC_SYSOP_OTHER, ins.in.length);
        return END;
    }
    const uint32_t ret_to = next_eip();
    const unsigned esp = greg(NC_ESP);
    bool direct = o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE;
    if (!direct) {
        /* the target first: its operand may be ESP-relative */
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            a.mov(T2, greg(gr(o.reg.value).idx));
        } else {
            MemRef m;
            if (!ea(o, T1, m)) {
                return FALLBACK;
            }
            mem(2, 1, T2, m);
        }
    }
    a.movi(T0, ret_to);
    stk(0, T0, esp, -4);
    a.addsub_imm(false, true, false, esp, esp, 4);
    exit_prep(true);
    /* the return prediction: (host return, guest return) on SP, which is
     * reset when it has grown into the stack's lower half */
    a.mov_sp(16, SP);
    uint32_t *ok = a.p;
    a.tbnz(16, 23, a.p);
    a.ldr(16, RS, JS_SHADOW_TOP, true);
    a.mov_sp(SP, 16);
    Asm::patch(ok, a.p);
    uint32_t *adr = a.p;
    a.adr(16, a.p);
    a.stp(16, T0, SP, -16, true, 3);
    if (direct) {
        exits.push_back({a.p, ret_to + (uint32_t)o.imm.value.s, false});
        a.bl(a.p);
    } else {
        a.mov(T0, T2);
        a.bl(rt.stubs->dispatch);
    }
    /* the return lands here */
    {
        const int64_t d = (uint8_t *)a.p - (uint8_t *)adr;
        *adr = 0x10000000u | ((uint32_t)d & 3) << 29 | (((uint32_t)(d >> 2)) & 0x7FFFF) << 5 | 16;
    }
    exit_to(ret_to);
    return END;
}

Translator::Result Translator::ret()
{
    const Insn &ins = I();
    if (ins.in.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR || ins.in.operand_width != 32) {
        exit_sysop(eip(), NC_SYSOP_OTHER, ins.in.length);
        return END;
    }
    const uint32_t extra = ins.ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? (uint32_t)(uint16_t)ins.ops[0].imm.value.u : 0;
    const unsigned esp = greg(NC_ESP);
    fault_point();
    stk(1, T0, esp, 0);
    if (!a.addsub_imm(false, false, false, esp, esp, 4 + extra)) {
        a.movi(T1, 4 + extra);      /* (RET 0x1000 and the like: no immediate form) */
        a.add(esp, esp, T1);
    }
    exit_prep();
    a.ldp(16, 17, SP, 16, true, 1);
    a.sub(17, 17, T0, true);
    uint32_t *miss = a.p;
    a.cbnz(17, a.p, true);
    a.ret(16);
    cold_branch(miss, [this]() { a.b(rt.stubs->ret_miss); });
    return END;
}

Translator::Result Translator::push()
{
    const Insn &ins = I();
    const ZydisDecodedOperand &o = ins.ops[0];
    const unsigned esp = greg(NC_ESP);
    unsigned v;
    if (ins.in.operand_width != 32) {
        return FALLBACK;
    }
    if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) {
        if (ZydisRegisterGetClass(o.reg.value) == ZYDIS_REGCLASS_SEGMENT) {
            const ZydisRegister s = o.reg.value;
            a.movi(T1, s == ZYDIS_REGISTER_CS ? 0x08 : s == ZYDIS_REGISTER_FS ? 0x28 : s == ZYDIS_REGISTER_GS ? 0 : 0x10);
            v = T1;
        } else {
            v = greg(gr(o.reg.value).idx);
        }
    } else if (o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        a.movi(T1, (uint32_t)o.imm.value.s);
        v = T1;
    } else {
        MemRef m;
        if (!ea(o, T0, m)) {
            return FALLBACK;
        }
        mem(2, 1, T1, m);
        v = T1;
    }
    stk(0, v, esp, -4);
    a.addsub_imm(false, true, false, esp, esp, 4);
    return CONTINUE;
}

Translator::Result Translator::pop()
{
    const Insn &ins = I();
    const ZydisDecodedOperand &o = ins.ops[0];
    const unsigned esp = greg(NC_ESP);
    if (ins.in.operand_width != 32) {
        return FALLBACK;
    }
    if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) {
        if (ZydisRegisterGetClass(o.reg.value) == ZYDIS_REGCLASS_SEGMENT) {
            a.addsub_imm(false, false, false, esp, esp, 4);
            return CONTINUE;
        }
        const unsigned r = greg(gr(o.reg.value).idx);
        stk(1, r, esp, 0);
        if (r != esp) {
            a.addsub_imm(false, false, false, esp, esp, 4);
        }
        return CONTINUE;
    }
    /* to memory: the store first, at the address with ESP already popped */
    stk(1, T1, esp, 0);
    MemRef m;
    const int32_t after = o.mem.base == ZYDIS_REGISTER_ESP ? 4 : 0;
    if (!ea(o, T0, m, after)) {
        return FALLBACK;
    }
    mem(2, 0, T1, m);
    a.addsub_imm(false, false, false, esp, esp, 4);
    return CONTINUE;
}

/* --------------------------------------------------------------- bits */

Translator::Result Translator::bt(ZydisMnemonic m)
{
    const Insn &ins = I();
    const ZydisDecodedOperand &d = ins.ops[0], &s = ins.ops[1];
    const unsigned size = ins.in.operand_width / 8;
    if (size != 4) {
        return FALLBACK;
    }
    const bool cf = (live() & FL_CF) != 0;
    MemRef md{};
    unsigned ra;
    const bool dmem = d.type == ZYDIS_OPERAND_TYPE_MEMORY;
    if (dmem) {
        if (s.type != ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            return FALLBACK; /* a bit string beyond the dword */
        }
        if (!ea(d, T0, md)) {
            return FALLBACK;
        }
        mem(2, 1, T1, md);
        ra = T1;
    } else {
        ra = greg(gr(d.reg.value).idx);
    }
    /* T2: the bit number (0-31) */
    if (s.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        a.movi(T2, (uint32_t)s.imm.value.u & 31);
    } else {
        a.logici(false, 0, T2, greg(gr(s.reg.value).idx), 31);
    }
    if (cf) {
        a.lsrv(T3, ra, T2);
        a.lsl_i(T3, T3, 1);
        rmif(T3, 0, 2);
        inv = false;
    }
    if (m == ZYDIS_MNEMONIC_BT) {
        return CONTINUE;
    }
    a.movz(T4, 1);
    a.lslv(T4, T4, T2);
    const unsigned res = dmem ? T5 : ra;
    if (m == ZYDIS_MNEMONIC_BTS) {
        a.orr(res, ra, T4);
    } else if (m == ZYDIS_MNEMONIC_BTR) {
        a.bic(res, ra, T4);
    } else {
        a.eor(res, ra, T4);
    }
    if (dmem) {
        mem(2, 0, res, md);
    }
    return CONTINUE;
}

Translator::Result Translator::bitscan(bool rev)
{
    const Insn &ins = I();
    const GReg gd = gr(ins.ops[0].reg.value);
    if (ins.in.operand_width != 32 || gd.idx < 0) {
        return FALLBACK;
    }
    unsigned rs;
    if (ins.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
        rs = greg(gr(ins.ops[1].reg.value).idx);
    } else {
        MemRef m;
        if (!ea(ins.ops[1], T0, m)) {
            return FALLBACK;
        }
        mem(2, 1, T1, m);
        rs = T1;
    }
    if (rev) {
        a.clz(T2, rs);
        a.movz(T3, 31);
        a.sub(T2, T3, T2);
    } else {
        a.rbit(T2, rs);
        a.clz(T2, T2);
    }
    /* ZF alone: the source was 0 (the destination left as it was) */
    a.clz(T3, rs);
    a.lsr_i(T3, T3, 5);
    a.lsl_i(T3, T3, 2);
    rmif(T3, 0, 4);
    const unsigned d = greg(gd.idx);
    a.csel(d, d, T2, EQ);
    return CONTINUE;
}

Translator::Result Translator::setcc_cmov(ZydisMnemonic m, unsigned cc)
{
    const Insn &ins = I();
    if ((cc & 0xE) == 0xA) {
        return FALLBACK;
    }
    const bool set = ins.in.meta.category == ZYDIS_CATEGORY_SETCC;
    const ZydisDecodedOperand &d = ins.ops[0];
    if (set) {
        const Cond c = cond(cc);
        a.cset(T1, c);
        if (d.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            wreg(gr(d.reg.value), T1);
        } else {
            MemRef m;
            if (!ea(d, T0, m)) {
                return FALLBACK;
            }
            mem(0, 0, T1, m);
        }
        return CONTINUE;
    }
    (void)m;
    const GReg gd = gr(d.reg.value);
    const unsigned size = ins.in.operand_width / 8;
    unsigned rs;
    if (ins.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
        rs = greg(gr(ins.ops[1].reg.value).idx);
    } else {
        MemRef mr;
        if (!ea(ins.ops[1], T0, mr)) {
            return FALLBACK;
        }
        mem(lg(size), 1, T1, mr);
        rs = T1;
    }
    const Cond c = cond(cc);
    const unsigned rd = greg(gd.idx);
    if (size == 4) {
        a.csel(rd, rs, rd, c);
    } else {
        a.csel(T2, rs, rd, c);
        a.bfi(rd, T2, 0, 16);
    }
    return CONTINUE;
}

Translator::Result Translator::xchg_like(ZydisMnemonic m)
{
    const Insn &ins = I();
    const ZydisDecodedOperand &d = ins.ops[0], &s = ins.ops[1];
    const unsigned size = ins.in.operand_width / 8;
    if (m == ZYDIS_MNEMONIC_XCHG) {
        if (d.type == ZYDIS_OPERAND_TYPE_REGISTER && s.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            const GReg g1 = gr(d.reg.value), g2 = gr(s.reg.value);
            const unsigned v1 = rreg(g1, T1, true), v2 = rreg(g2, T2, true);
            a.mov(T3, v1);
            wreg(g1, v2);
            wreg(g2, T3);
            return CONTINUE;
        }
        const ZydisDecodedOperand &mo = d.type == ZYDIS_OPERAND_TYPE_MEMORY ? d : s;
        const ZydisDecodedOperand &ro = d.type == ZYDIS_OPERAND_TYPE_MEMORY ? s : d;
        const GReg g = gr(ro.reg.value);
        MemRef mr;
        if (!ea(mo, T0, mr)) {
            return FALLBACK;
        }
        mem(lg(size), 1, T1, mr);
        const unsigned v = rreg(g, T2, false);
        mem(lg(size), 0, v, mr);
        wreg(g, T1);
        return CONTINUE;
    }
    if (m == ZYDIS_MNEMONIC_XADD) {
        if (size != 4) {
            return FALLBACK;
        }
        const GReg g = gr(s.reg.value);
        const unsigned rs = greg(g.idx);
        const bool nz = (live() & FL_NZCV) != 0, pa = (live() & (FL_PF | FL_AF)) != 0;
        if (d.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            const unsigned rd = greg(gr(d.reg.value).idx);
            if (pa) {
                a.eor(T5, rd, rs);
            }
            a.addsub_r(false, false, nz, T3, rd, rs);
            a.mov(rs, rd);
            a.mov(rd, T3);
        } else {
            MemRef mr;
            if (!ea(d, T0, mr)) {
                return FALLBACK;
            }
            mem(2, 1, T1, mr);
            if (pa) {
                a.eor(T5, T1, rs);
            }
            a.addsub_r(false, false, nz, T3, T1, rs);
            mem(2, 0, T3, mr);
            a.mov(rs, T1);
        }
        if (nz) {
            inv = false;
        }
        if (pa) {
            store_pfaf(T3, T5);
        }
        return CONTINUE;
    }
    /* CMPXCHG: compare EAX with the destination; equal: the source to it,
     * else the destination to EAX */
    if (size != 4) {
        return FALLBACK;
    }
    const unsigned eax = greg(NC_EAX), rs = greg(gr(s.reg.value).idx);
    const bool pa = (live() & (FL_PF | FL_AF)) != 0;
    if (d.type == ZYDIS_OPERAND_TYPE_REGISTER) {
        const unsigned rd = greg(gr(d.reg.value).idx);
        a.mov(T1, rd);
        a.subs(T3, eax, T1);
        inv = true;
        if (pa) {
            a.eor(T5, eax, T1);     /* (AF: EAX before the exchange may change it) */
        }
        a.csel(rd, rs, rd, EQ);
        a.csel(eax, eax, T1, EQ);
    } else {
        MemRef mr;
        if (!ea(d, T0, mr)) {
            return FALLBACK;
        }
        mem(2, 1, T1, mr);
        a.subs(T3, eax, T1);
        inv = true;
        if (pa) {
            a.eor(T5, eax, T1);
        }
        a.csel(T2, rs, T1, EQ);
        mem(2, 0, T2, mr);
        a.csel(eax, eax, T1, EQ);
    }
    if (pa) {
        store_pfaf(T3, T5);
    }
    return CONTINUE;
}

Translator::Result Translator::rdtsc()
{
    /* host ticks since the offset, times the ratio (Q32): EDX:EAX */
    a.mrs_cntvct(T0);
    a.ldr(T1, RS, F_CYCLE_OFFSET, true);
    a.sub(T0, T0, T1, true);
    a.ldr(T1, RS, F_TSC_RATIO, true);
    a.mul(T2, T0, T1, true);
    a.umulh(T3, T0, T1);
    a.extr(T0, T3, T2, 32, true);
    a.mov(greg(NC_EAX), T0);
    a.lsr_i(greg(NC_EDX), T0, 32, true);
    return CONTINUE;
}

Translator::Result Translator::lahf_sahf(bool load)
{
    const unsigned eax = greg(NC_EAX);
    if (load) {
        /* AH = SF ZF 0 AF 0 PF 1 CF */
        const Cond ccf = inv ? CC : CS;
        a.cset(T1, ccf);
        a.cset(T2, MI);
        a.orr(T1, T1, T2, false, LSL, 7);
        a.cset(T2, EQ);
        a.orr(T1, T1, T2, false, LSL, 6);
        a.ldp(T2, T3, RS, JS_PF, false);
        a.eor(T3, T3, T2);
        a.logici(false, 0, T3, T3, 0x10);
        a.orr(T1, T1, T3);
        a.eor(T2, T2, T2, false, LSR, 4);
        a.logici(false, 0, T2, T2, 15);
        a.movz(T3, 0x6996);
        a.lsrv(T3, T3, T2);
        a.logici(false, 0, T3, T3, 1);
        a.logici(false, 2, T3, T3, 1);
        a.orr(T1, T1, T3, false, LSL, 2);
        a.logici(false, 1, T1, T1, 2);
        a.bfi(eax, T1, 8, 8);
        return CONTINUE;
    }
    /* SAHF: SF ZF AF PF CF from AH; OF kept */
    rmif(eax, 12, 0xC);       /* AH bit 7 -> N, bit 6 -> Z */
    rmif(eax, 7, 0x2);        /* AH bit 0 -> C */
    inv = false;
    a.ubfx(T1, eax, 10, 1);
    a.logici(false, 2, T1, T1, 1);   /* pf_res: even parity when PF */
    a.lsr_i(T2, eax, 8);
    a.logici(false, 0, T2, T2, 0x10);
    a.eor(T2, T2, T1);                  /* af_aux: pf_res ^ AF */
    store_pfaf(T1, T2);
    return CONTINUE;
}

/* --------------------------------------------- one integer instruction */

static uint16_t selector(ZydisRegister s)
{
    switch (s) {
    case ZYDIS_REGISTER_CS: return 0x08;
    case ZYDIS_REGISTER_FS: return 0x28;
    case ZYDIS_REGISTER_GS: return 0;
    default: return 0x10;
    }
}

Translator::Result Translator::insn_int()
{
    const Insn &ins = I();
    const ZydisDecodedInstruction &in = ins.in;
    const ZydisDecodedOperand *ops = ins.ops;
    const ZydisDecodedOperand &o0 = ops[0];
    const uint32_t at = eip(), len = in.length;
    switch (in.mnemonic) {
    /* ---- control flow ---- */
    case ZYDIS_MNEMONIC_JMP:
        if (in.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR) {
            exit_sysop(at, NC_SYSOP_OTHER, len);
            return END;
        }
        if (o0.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            exit_prep(true);
            exit_to(next_eip() + (uint32_t)o0.imm.value.s);
            return END;
        }
        if (in.operand_width != 32) {
            return FALLBACK;
        }
        if (o0.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            a.mov(T0, greg(gr(o0.reg.value).idx));
        } else {
            MemRef m;
            if (!ea(o0, T1, m)) {
                return FALLBACK;
            }
            mem(2, 1, T0, m);
        }
        exit_prep();
        exit_dispatch_w0();
        return END;
    case ZYDIS_MNEMONIC_CALL: return call();
    case ZYDIS_MNEMONIC_RET: return ret();
    case ZYDIS_MNEMONIC_JB: case ZYDIS_MNEMONIC_JBE: case ZYDIS_MNEMONIC_JL: case ZYDIS_MNEMONIC_JLE:
    case ZYDIS_MNEMONIC_JNB: case ZYDIS_MNEMONIC_JNBE: case ZYDIS_MNEMONIC_JNL: case ZYDIS_MNEMONIC_JNLE:
    case ZYDIS_MNEMONIC_JNO: case ZYDIS_MNEMONIC_JNP: case ZYDIS_MNEMONIC_JNS: case ZYDIS_MNEMONIC_JNZ:
    case ZYDIS_MNEMONIC_JO: case ZYDIS_MNEMONIC_JP: case ZYDIS_MNEMONIC_JS: case ZYDIS_MNEMONIC_JZ:
        return jcc(in.opcode & 15);
    case ZYDIS_MNEMONIC_JECXZ: case ZYDIS_MNEMONIC_LOOP: case ZYDIS_MNEMONIC_LOOPE: case ZYDIS_MNEMONIC_LOOPNE:
        return loopcc(in.mnemonic);
    case ZYDIS_MNEMONIC_IRETD: case ZYDIS_MNEMONIC_IRET: case ZYDIS_MNEMONIC_SYSENTER: case ZYDIS_MNEMONIC_SYSEXIT:
    case ZYDIS_MNEMONIC_SYSCALL: case ZYDIS_MNEMONIC_SYSRET:
        exit_sysop(at, NC_SYSOP_OTHER, len);
        return END;

    /* ---- the stack ---- */
    case ZYDIS_MNEMONIC_PUSH: return push();
    case ZYDIS_MNEMONIC_POP: return pop();
    case ZYDIS_MNEMONIC_PUSHAD:
    case ZYDIS_MNEMONIC_POPAD: {
        if (in.operand_width != 32) {
            return FALLBACK;
        }
        const unsigned esp = greg(NC_ESP);
        if (in.mnemonic == ZYDIS_MNEMONIC_PUSHAD) {
            for (int i = 0; i < 8; i++) {
                stk(0, greg(i), esp, -4 * (i + 1));
            }
            a.addsub_imm(false, true, false, esp, esp, 32);
        } else {
            /* the loads into scratch first: a fault leaves the registers */
            for (int i = 7; i >= 0; i--) {
                if (i != NC_ESP) {
                    stk(1, (unsigned)(T0 + i), esp, 4 * (7 - i));
                }
            }
            for (int i = 0; i < 8; i++) {
                if (i != NC_ESP) {
                    a.mov(greg(i), (unsigned)(T0 + i));
                }
            }
            a.addsub_imm(false, false, false, esp, esp, 32);
        }
        return CONTINUE;
    }
    case ZYDIS_MNEMONIC_LEAVE: {
        if (in.operand_width != 32) {
            return FALLBACK;
        }
        stk(1, T0, greg(NC_EBP), 0);
        a.addsub_imm(false, false, false, greg(NC_ESP), greg(NC_EBP), 4);
        a.mov(greg(NC_EBP), T0);
        return CONTINUE;
    }

    /* ---- system ---- */
    case ZYDIS_MNEMONIC_HLT:
        exit_prep();
        a.movi(0, at);
        a.b(rt.stubs->hlt);
        return END;
    case ZYDIS_MNEMONIC_CLI: exit_sysop(at, NC_SYSOP_CLI, len); return END;
    case ZYDIS_MNEMONIC_STI: exit_sysop(at, NC_SYSOP_STI, len); return END;
    case ZYDIS_MNEMONIC_IN: exit_sysop(at, NC_SYSOP_IN, len); return END;
    case ZYDIS_MNEMONIC_OUT: exit_sysop(at, NC_SYSOP_OUT, len); return END;
    case ZYDIS_MNEMONIC_INSB: case ZYDIS_MNEMONIC_INSW: case ZYDIS_MNEMONIC_INSD:
        exit_sysop(at, NC_SYSOP_INS, len);
        return END;
    case ZYDIS_MNEMONIC_OUTSB: case ZYDIS_MNEMONIC_OUTSW: case ZYDIS_MNEMONIC_OUTSD:
        exit_sysop(at, NC_SYSOP_OUTS, len);
        return END;
    case ZYDIS_MNEMONIC_INT: exit_sysop(at, NC_SYSOP_INT, len); return END;
    case ZYDIS_MNEMONIC_INT3: exit_sysop(at, NC_SYSOP_INT3, len); return END;
    case ZYDIS_MNEMONIC_INTO: exit_sysop(at, NC_SYSOP_INTO, len); return END;
    case ZYDIS_MNEMONIC_INT1: exit_sysop(at, NC_SYSOP_INT1, len); return END;
    case ZYDIS_MNEMONIC_UD0: case ZYDIS_MNEMONIC_UD1: case ZYDIS_MNEMONIC_UD2:
        exit_sysop(at, NC_SYSOP_UD2, len);
        return END;
    case ZYDIS_MNEMONIC_RDMSR: exit_sysop(at, NC_SYSOP_RDMSR, len); return END;
    case ZYDIS_MNEMONIC_WRMSR: exit_sysop(at, NC_SYSOP_WRMSR, len); return END;
    case ZYDIS_MNEMONIC_RDPMC: exit_sysop(at, NC_SYSOP_RDPMC, len); return END;
    case ZYDIS_MNEMONIC_WBINVD: exit_sysop(at, NC_SYSOP_WBINVD, len); return END;
    case ZYDIS_MNEMONIC_INVD: exit_sysop(at, NC_SYSOP_INVD, len); return END;
    case ZYDIS_MNEMONIC_INVLPG: exit_sysop(at, NC_SYSOP_INVLPG, len); return END;
    case ZYDIS_MNEMONIC_CLTS: exit_sysop(at, NC_SYSOP_CLTS, len); return END;
    case ZYDIS_MNEMONIC_LGDT: exit_sysop(at, NC_SYSOP_LGDT, len); return END;
    case ZYDIS_MNEMONIC_LIDT: exit_sysop(at, NC_SYSOP_LIDT, len); return END;
    case ZYDIS_MNEMONIC_LLDT: exit_sysop(at, NC_SYSOP_LLDT, len); return END;
    case ZYDIS_MNEMONIC_LTR: exit_sysop(at, NC_SYSOP_LTR, len); return END;
    case ZYDIS_MNEMONIC_LMSW: exit_sysop(at, NC_SYSOP_LMSW, len); return END;
    case ZYDIS_MNEMONIC_CPUID: exit_sysop(at, NC_SYSOP_CPUID, len); return END;
    case ZYDIS_MNEMONIC_RDTSC: return rdtsc();
    case ZYDIS_MNEMONIC_SIDT:
    case ZYDIS_MNEMONIC_SGDT: {
        const bool idt = in.mnemonic == ZYDIS_MNEMONIC_SIDT;
        MemRef m;
        if (!ea(o0, T0, m)) {
            return FALLBACK;
        }
        a.movi(T1, idt ? rt.cfg->idt_limit : rt.cfg->gdt_limit);
        mem(1, 0, T1, m);
        MemRef m2;
        if (!ea(o0, T0, m2, 2)) {
            return FALLBACK;
        }
        a.movi(T1, idt ? rt.cfg->idt_base : rt.cfg->gdt_base);
        mem(2, 0, T1, m2);
        return CONTINUE;
    }
    case ZYDIS_MNEMONIC_SMSW:
        if (o0.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            const GReg g = gr(o0.reg.value);
            a.movi(T1, 0x3B);
            wreg({g.idx, g.size == 1 ? 2u : g.size, false}, T1);
        } else {
            MemRef m;
            if (!ea(o0, T0, m)) {
                return FALLBACK;
            }
            a.movi(T1, 0x3B);
            mem(1, 0, T1, m);
        }
        return CONTINUE;
    case ZYDIS_MNEMONIC_MOV: {
        for (unsigned i = 0; i < in.operand_count_visible; i++) {
            if (ops[i].type != ZYDIS_OPERAND_TYPE_REGISTER) {
                continue;
            }
            const ZydisRegisterClass c = ZydisRegisterGetClass(ops[i].reg.value);
            if (c == ZYDIS_REGCLASS_CONTROL) {
                exit_sysop(at, NC_SYSOP_MOVCR, len);
                return END;
            }
            if (c == ZYDIS_REGCLASS_DEBUG) {
                exit_sysop(at, NC_SYSOP_MOVDR, len);
                return END;
            }
            if (c == ZYDIS_REGCLASS_SEGMENT) {
                if (i == 0) {
                    return CONTINUE; /* the flat model's selectors stay */
                }
                a.movi(T1, selector(ops[1].reg.value));
                if (o0.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                    const GReg g = gr(o0.reg.value);
                    wreg({g.idx, g.size == 4 ? 4u : 2u, false}, T1);
                } else {
                    MemRef m;
                    if (!ea(o0, T0, m)) {
                        return FALLBACK;
                    }
                    mem(1, 0, T1, m);
                }
                return CONTINUE;
            }
        }
        const unsigned size = o0.size / 8;
        if (size != 1 && size != 2 && size != 4) {
            return FALLBACK;
        }
        const ZydisDecodedOperand &s = ops[1];
        if (o0.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            const GReg g = gr(o0.reg.value);
            if (g.idx < 0) {
                return FALLBACK;
            }
            if (s.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                if (size == 4) {
                    a.movi(greg(g.idx), (uint32_t)s.imm.value.u);
                } else {
                    a.movi(T1, imm_of(s, size));
                    wreg(g, T1);
                }
            } else if (s.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                const GReg gs = gr(s.reg.value);
                if (gs.idx < 0) {
                    return FALLBACK;
                }
                wreg(g, rreg(gs, T1, false));
            } else {
                MemRef m;
                if (!ea(s, T0, m)) {
                    return FALLBACK;
                }
                if (size == 4) {
                    mem(2, 1, greg(g.idx), m);
                } else {
                    mem(lg(size), 1, T1, m);
                    wreg(g, T1);
                }
            }
            return CONTINUE;
        }
        MemRef m;
        unsigned v;
        if (s.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            const uint32_t imm = imm_of(s, size);
            if (imm == 0) {
                v = ZR;
            } else {
                a.movi(T1, imm);
                v = T1;
            }
        } else {
            const GReg gs = gr(s.reg.value);
            if (gs.idx < 0) {
                return FALLBACK;
            }
            v = rreg(gs, T1, false);
        }
        if (!ea(o0, T0, m)) {
            return FALLBACK;
        }
        mem(lg(size), 0, v, m);
        return CONTINUE;
    }
    case ZYDIS_MNEMONIC_MOVZX:
    case ZYDIS_MNEMONIC_MOVSX: {
        const bool sx = in.mnemonic == ZYDIS_MNEMONIC_MOVSX;
        const GReg g = gr(o0.reg.value);
        const ZydisDecodedOperand &s = ops[1];
        const unsigned ss = s.size / 8;
        if (g.idx < 0) {
            return FALLBACK;
        }
        unsigned v;
        if (s.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            const GReg gs = gr(s.reg.value);
            v = rreg(gs, T1, false);
            if (gs.hi) {
                if (sx) {
                    a.sxtb(T1, T1);
                }
            } else if (ss == 1) {
                if (sx) {
                    a.sxtb(T1, v);
                } else {
                    a.uxtb(T1, v);
                }
                v = T1;
            } else {
                if (sx) {
                    a.sxth(T1, v);
                } else {
                    a.uxth(T1, v);
                }
                v = T1;
            }
            wreg(g, v);
        } else {
            MemRef m;
            if (!ea(s, T0, m)) {
                return FALLBACK;
            }
            if (g.size == 4) {
                mem(lg(ss), sx ? 3 : 1, greg(g.idx), m);
            } else {
                mem(lg(ss), sx ? 3 : 1, T1, m);
                wreg(g, T1);
            }
        }
        return CONTINUE;
    }
    case ZYDIS_MNEMONIC_LEA: {
        const GReg g = gr(o0.reg.value);
        if (g.idx < 0 || g.size == 1) {
            return FALLBACK;
        }
        if (g.size == 4) {
            if (!ea_reg(ops[1], greg(g.idx))) {
                return FALLBACK;
            }
        } else {
            if (!ea_reg(ops[1], T1)) {
                return FALLBACK;
            }
            wreg(g, T1);
        }
        return CONTINUE;
    }
    case ZYDIS_MNEMONIC_XCHG: case ZYDIS_MNEMONIC_XADD: case ZYDIS_MNEMONIC_CMPXCHG:
        return xchg_like(in.mnemonic);
    case ZYDIS_MNEMONIC_NOP: case ZYDIS_MNEMONIC_PAUSE: case ZYDIS_MNEMONIC_FWAIT:
    case ZYDIS_MNEMONIC_PREFETCHNTA: case ZYDIS_MNEMONIC_PREFETCHT0: case ZYDIS_MNEMONIC_PREFETCHT1:
    case ZYDIS_MNEMONIC_PREFETCHT2:
        return CONTINUE;
    case ZYDIS_MNEMONIC_SFENCE: case ZYDIS_MNEMONIC_LFENCE: case ZYDIS_MNEMONIC_MFENCE:
        /* x86 orders the rest by itself; this host only at a barrier */
        a.dmb_ish();
        return CONTINUE;
    case ZYDIS_MNEMONIC_LDS: case ZYDIS_MNEMONIC_LES: {
        const GReg g = gr(o0.reg.value);
        MemRef m;
        if (g.idx < 0 || g.size != 4 || !ea(ops[1], T0, m)) {
            return FALLBACK;
        }
        mem(2, 1, greg(g.idx), m);
        return CONTINUE;
    }

    /* ---- arithmetic ---- */
    case ZYDIS_MNEMONIC_ADD: case ZYDIS_MNEMONIC_SUB: case ZYDIS_MNEMONIC_ADC: case ZYDIS_MNEMONIC_SBB:
    case ZYDIS_MNEMONIC_AND: case ZYDIS_MNEMONIC_OR: case ZYDIS_MNEMONIC_XOR: case ZYDIS_MNEMONIC_CMP:
    case ZYDIS_MNEMONIC_TEST:
        return alu(in.mnemonic);
    case ZYDIS_MNEMONIC_INC: return incdec(false);
    case ZYDIS_MNEMONIC_DEC: return incdec(true);
    case ZYDIS_MNEMONIC_NEG:
    case ZYDIS_MNEMONIC_NOT: {
        const unsigned size = in.operand_width / 8;
        const bool neg = in.mnemonic == ZYDIS_MNEMONIC_NEG;
        const bool nz = neg && (live() & FL_NZCV) != 0, pa = neg && (live() & (FL_PF | FL_AF)) != 0;
        MemRef m{};
        GReg g{};
        unsigned v;
        const bool dm = o0.type == ZYDIS_OPERAND_TYPE_MEMORY;
        if (dm) {
            if (!ea(o0, T0, m)) {
                return FALLBACK;
            }
            mem(lg(size), 1, T1, m);
            v = T1;
        } else {
            g = gr(o0.reg.value);
            if (g.idx < 0) {
                return FALLBACK;
            }
            v = rreg(g, T1, false);
        }
        if (!neg) {
            a.mvn(T4, v);
        } else if (nz && size < 4) {
            a.addsub_r(false, true, true, T6, ZR, v, LSL, 32 - 8 * size);
            a.lsr_i(T4, T6, 32 - 8 * size);
            inv = true;
        } else {
            a.addsub_r(false, true, nz, T4, ZR, v);
            if (nz) {
                inv = true;
            }
        }
        if (pa) {
            store_pfaf(T4, v);
        }
        if (dm) {
            mem(lg(size), 0, T4, m);
        } else {
            wreg(g, T4);
        }
        return CONTINUE;
    }
    case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR: case ZYDIS_MNEMONIC_ROL:
    case ZYDIS_MNEMONIC_ROR:
        return shift(in.mnemonic);
    case ZYDIS_MNEMONIC_SHLD: return shiftd(true);
    case ZYDIS_MNEMONIC_SHRD: return shiftd(false);
    case ZYDIS_MNEMONIC_MUL: case ZYDIS_MNEMONIC_IMUL: case ZYDIS_MNEMONIC_DIV: case ZYDIS_MNEMONIC_IDIV:
        return muldiv(in.mnemonic);
    case ZYDIS_MNEMONIC_CDQ:
        a.asr_i(greg(NC_EDX), greg(NC_EAX), 31);
        return CONTINUE;
    case ZYDIS_MNEMONIC_CWDE:
        a.sxth(greg(NC_EAX), greg(NC_EAX));
        return CONTINUE;
    case ZYDIS_MNEMONIC_CBW:
        a.sxtb(T1, greg(NC_EAX));
        a.bfi(greg(NC_EAX), T1, 0, 16);
        return CONTINUE;
    case ZYDIS_MNEMONIC_CWD:
        a.sbfx(T1, greg(NC_EAX), 15, 1);
        a.bfi(greg(NC_EDX), T1, 0, 16);
        return CONTINUE;
    case ZYDIS_MNEMONIC_BSWAP: {
        const GReg g = gr(o0.reg.value);
        if (g.size != 4) {
            return FALLBACK;
        }
        a.rev(greg(g.idx), greg(g.idx));
        return CONTINUE;
    }
    case ZYDIS_MNEMONIC_BT: case ZYDIS_MNEMONIC_BTS: case ZYDIS_MNEMONIC_BTR: case ZYDIS_MNEMONIC_BTC:
        return bt(in.mnemonic);
    case ZYDIS_MNEMONIC_BSF: return bitscan(false);
    case ZYDIS_MNEMONIC_BSR: return bitscan(true);
    case ZYDIS_MNEMONIC_SETB: case ZYDIS_MNEMONIC_SETBE: case ZYDIS_MNEMONIC_SETL: case ZYDIS_MNEMONIC_SETLE:
    case ZYDIS_MNEMONIC_SETNB: case ZYDIS_MNEMONIC_SETNBE: case ZYDIS_MNEMONIC_SETNL: case ZYDIS_MNEMONIC_SETNLE:
    case ZYDIS_MNEMONIC_SETNO: case ZYDIS_MNEMONIC_SETNP: case ZYDIS_MNEMONIC_SETNS: case ZYDIS_MNEMONIC_SETNZ:
    case ZYDIS_MNEMONIC_SETO: case ZYDIS_MNEMONIC_SETP: case ZYDIS_MNEMONIC_SETS: case ZYDIS_MNEMONIC_SETZ:
    case ZYDIS_MNEMONIC_CMOVB: case ZYDIS_MNEMONIC_CMOVBE: case ZYDIS_MNEMONIC_CMOVL: case ZYDIS_MNEMONIC_CMOVLE:
    case ZYDIS_MNEMONIC_CMOVNB: case ZYDIS_MNEMONIC_CMOVNBE: case ZYDIS_MNEMONIC_CMOVNL: case ZYDIS_MNEMONIC_CMOVNLE:
    case ZYDIS_MNEMONIC_CMOVNO: case ZYDIS_MNEMONIC_CMOVNP: case ZYDIS_MNEMONIC_CMOVNS: case ZYDIS_MNEMONIC_CMOVNZ:
    case ZYDIS_MNEMONIC_CMOVO: case ZYDIS_MNEMONIC_CMOVP: case ZYDIS_MNEMONIC_CMOVS: case ZYDIS_MNEMONIC_CMOVZ:
        return setcc_cmov(in.mnemonic, in.opcode & 15);
    case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_MOVSD:
    case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_STOSD:
    case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD:
    case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_CMPSD:
    case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD:
        if (in.meta.category != ZYDIS_CATEGORY_STRINGOP) {
            return FALLBACK; /* MOVSD the SSE2 move (not on a Pentium III) */
        }
        return string_op(in.mnemonic);
    case ZYDIS_MNEMONIC_CLC:
        rmif(ZR, 0, 2);
        inv = false;
        return CONTINUE;
    case ZYDIS_MNEMONIC_STC:
        a.movz(T1, 2);
        rmif(T1, 0, 2);
        inv = false;
        return CONTINUE;
    case ZYDIS_MNEMONIC_CMC:
        cfinv();
        return CONTINUE;
    case ZYDIS_MNEMONIC_CLD:
    case ZYDIS_MNEMONIC_STD:
        a.ldr(T1, RS, F_EFLAGS);
        a.logici(false, in.mnemonic == ZYDIS_MNEMONIC_STD ? 1 : 0, T1, T1,
                    in.mnemonic == ZYDIS_MNEMONIC_STD ? NC_FL_DF : ~NC_FL_DF);
        a.str(T1, RS, F_EFLAGS);
        return CONTINUE;
    case ZYDIS_MNEMONIC_LAHF: return lahf_sahf(true);
    case ZYDIS_MNEMONIC_SAHF: return lahf_sahf(false);
    default:
        return FALLBACK;
    }
}

/* ------------------------------------------------------------ a block */

bool Translator::run()
{
    decode();
    const Decoded dec = g_dec;
    if (dec.tail != TAIL_PROBE) {
        for (uint64_t p = b->eip >> 12; p <= ((dec.dep_end - 1) >> 12) && p <= 0xFFFFFu; p++) {
            own_check |= page_checked(cpu, (uint32_t)p);
        }
    }
    live_out = 0;
    liveness();
    self_in = insns.empty() ? FL_ALL : block_live_in();
    live_out = own_check ? FL_ALL : block_live_out(dec.tail == TAIL_NONE ? 0 : dec.tail == TAIL_EXIT ? 1 : 2, dec.tail_eip);
    liveness();
    for (int attempt = 0; attempt < 2; attempt++) {
        uint32_t *const start = a.p;
        b->code = start;
        b->map.clear();
        b->faults.clear();
        b->x87.clear();
        exits.clear();
        cold.clear();
        inv = false;
        x87 = X87State();
        x87_block = false;
        fcw_pc = 0;
        fcw_rc = 0;
        rc_on = false;

        /* the interrupt poll, the x87 precision check */
        uint32_t *poll = nullptr;
        if (!b->bypass) {
            a.ldr(16, RS, F_POLL);
            poll = a.p;
            a.cbnz(16, a.p);
        }
        uint32_t *pc_check = nullptr;
        for (const Insn &i : insns) {
            if (fp_class(i.in) && i.in.mnemonic != ZYDIS_MNEMONIC_FLDCW && i.in.mnemonic != ZYDIS_MNEMONIC_FNSTCW &&
                i.in.mnemonic != ZYDIS_MNEMONIC_FNSTSW) {
                x87_block = true;
            }
        }
        if (x87_block) {
            /* made for the control word's precision and rounding */
            const uint16_t key = rt.js->f.fcw & 0xF00;
            fcw_pc = key & 0x300;
            fcw_rc = (key >> 10) & 3;
            b->fcw_pc = key;
            a.ldrh(16, RS, F_FCW);
            a.logici(false, 0, 16, 16, 0xF00);
            if (key) {
                a.logici(false, 2, 16, 16, key);
            }
            pc_check = a.p;
            a.cbnz(16, a.p);
        }
        /* x87 code reads its registers as doubles: one that holds an MMX
         * value (FRSTOR / FXRSTOR, a state loaded: an 80-bit -inf or negative
         * NaN reads as one) is made the x87 value first, by the C side. Not
         * in a block with MMX code, which reads them as they are. */
        uint32_t *mmx_check = nullptr;
        if (x87_block) {
            bool has_mmx = false;
            for (const Insn &i : insns) {
                has_mmx |= i.in.meta.isa_ext == ZYDIS_ISA_EXT_MMX || mmx_class(i);
            }
            if (!has_mmx) {
                a.ldrb(16, RS, F_MMX);
                mmx_check = a.p;
                a.cbnz(16, a.p);
            }
        }

        size_t stop = insns.size();
        bool ended = false, fallback = false;
        for (cur = 0; cur < insns.size(); cur++) {
            if (rc_on && (I().in.meta.isa_ext != ZYDIS_ISA_EXT_X87 || ends_block(I().in))) {
                rc_mode(false); /* MXCSR's rounding again */
            }
            b->map.push_back({(uint32_t)((a.p - start) * 4), eip()});
            uint32_t *const insn_start = a.p;
            const size_t nfaults = b->faults.size();
            const bool save_inv = inv;
            const bool save_rc = rc_on;
            const X87State save_x87 = x87;
            insn_x87 = x87;
            const size_t ncold = cold.size();
            const ZydisISAExt ext = I().in.meta.isa_ext;
            /* a locked one (XCHG with memory is) is a full barrier on x86:
             * the APU's and GPU's threads see guest memory around it */
            bool locked = (I().in.attributes & ZYDIS_ATTRIB_HAS_LOCK) != 0;
            if (I().in.mnemonic == ZYDIS_MNEMONIC_XCHG) {
                for (unsigned k = 0; k < I().in.operand_count_visible; k++) {
                    locked |= I().ops[k].type == ZYDIS_OPERAND_TYPE_MEMORY;
                }
            }
            if (locked) {
                a.dmb_ish();
            }
            Result r = (rt.diag & DIAG_INTERP) ? FALLBACK : ext == ZYDIS_ISA_EXT_X87 || ext == ZYDIS_ISA_EXT_SSE || ext == ZYDIS_ISA_EXT_MMX || mmx_class(I())
                           ? insn_fp()
                           : insn_int();
            if (locked && r != FALLBACK && r != FAIL) {
                a.dmb_ish();
            }
            if (r == FAIL) {
                r = FALLBACK;
            }
            if (a.failed && a.p < a.end) {
                /* an encoding out of its range: a bug, said where */
                char txt[96] = "?";
                ZydisFormatter fmt;
                ZydisFormatterInit(&fmt, ZYDIS_FORMATTER_STYLE_INTEL);
                ZydisFormatterFormatInstruction(&fmt, &I().in, I().ops, I().in.operand_count_visible, txt, sizeof(txt),
                                                eip(), nullptr);
                nc_log("xbased-native", "cpu: %08x %s: no encoding for its translation", eip(), txt);
                return false;
            }
            if (r == END && cur + 1 < insns.size() && attempt == 0) {
                /* a block end the decoder didn't see coming: again, ending here */
                a.p = insn_start;
                stop = cur + 1;
                fallback = true;
                break;
            }
            if (r == FALLBACK) {
                a.p = insn_start;
                b->faults.resize(nfaults);
                cold.resize(ncold);
                inv = save_inv;
                x87 = save_x87;
                rc_on = save_rc;
                if (g_interp_logged++ < 200) {
                    char txt[96] = "?";
                    ZydisFormatter fmt;
                    ZydisFormatterInit(&fmt, ZYDIS_FORMATTER_STYLE_INTEL);
                    ZydisFormatterFormatInstruction(&fmt, &I().in, I().ops, I().in.operand_count_visible, txt,
                                                    sizeof(txt), eip(), nullptr);
                    nc_log("xbased-a64", "interpreted: %08x %s", eip(), txt);
                }
                if (ends_block(I().in) || (rt.diag & DIAG_INTERP_EXIT)) {
                    rc_mode(false);
                    exit_interp(eip());
                    ended = true;
                    break;
                }
                interp_here();
                rc_on = false;  /* (its way back sets the guest's FPCR) */
                continue;
            }
            if (r == END) {
                ended = true;
                break;
            }
        }
        if (fallback) {
            insns.resize(stop);
            live_out = FL_ALL;
            liveness();
            a.p = start;
            continue;
        }
        if (!ended) {
            rc_mode(false);
            const uint32_t t = dec.tail_eip ? dec.tail_eip : b->end;
            switch (dec.tail) {
            case TAIL_HOOK:
                b->map.push_back({(uint32_t)((a.p - start) * 4), t});
                exit_sysop(t, NC_SYSOP_HOOK, 0);
                break;
            case TAIL_UD:
                b->map.push_back({(uint32_t)((a.p - start) * 4), t});
                exit_sysop(t, NC_SYSOP_UD2, 0);
                break;
            case TAIL_SPIN:
                b->map.push_back({(uint32_t)((a.p - start) * 4), t});
                exit_sysop(t, NC_SYSOP_SPIN, 0);
                break;
            case TAIL_PROBE:
                /* fetching it faults as a guest read at eip: the core's page fault path */
                b->probe = true;
                b->map.push_back({(uint32_t)((a.p - start) * 4), t});
                b->faults.push_back({(uint32_t)((a.p - start) * 4), t, 0, 0, x87_state_index(x87)});
                a.movi(T0, t);
                a.ldst_reg(0, 1, T1, RM, T0, UXTW);
                exit_prep();
                exit_to(t);
                break;
            default:
                exit_prep(true);
                exit_to(t);
                break;
            }
        }
        /* cold paths and stubs after the code */
        if (poll) {
            Asm::patch(poll, a.p);
            a.movi(0, b->eip);
            a.b(rt.stubs->interrupt);
        }
        if (pc_check) {
            /* made for another precision: to its variant (patched when made) or the C side */
            Asm::patch(pc_check, a.p);
            b->pc_fail = a.p;
            a.b(a.p + 1);
            a.movi(16, b->bypass ? EXIT_REFCW_BYPASS : EXIT_REFCW);
            a.str(16, RS, JS_EXIT);
            a.movi(0, b->eip);
            a.b(rt.stubs->lookup);
        }
        if (mmx_check) {
            Asm::patch(mmx_check, a.p);
            a.movi(16, b->bypass ? EXIT_UNMMX_BYPASS : EXIT_UNMMX);
            a.str(16, RS, JS_EXIT);
            a.movi(0, b->eip);
            a.b(rt.stubs->lookup);
        }
        for (size_t k = 0; k < cold.size(); k++) {
            Asm::patch(cold[k].site, a.p);
            cold[k].emit();
        }
        for (const PendingExit &pe : exits) {
            uint32_t *stub = a.p;
            a.movi(0, pe.target);
            a.b(rt.stubs->dispatch);
            uint32_t *tramp = nullptr;
            if (pe.cond) {
                tramp = a.p;
                a.b(stub);
            }
            Asm::patch(pe.site, stub);
            b->exits.push_back({pe.site, stub, pe.target, tramp});
        }
        b->code_end = a.p;
        return !a.failed;
    }
    return !a.failed;
}

/* The way into a block on a page the core can't watch: the guest bytes it
 * depends on against a copy of them, then its code; to the lookup, which
 * makes it again, when they differ. The guest's flags are live. */
bool Translator::self_check()
{
    b->entry = b->code;
    const uint64_t len = g_dec.dep_end - b->eip;
    if (!own_check || !guest_readable(b->eip, (uint32_t)len)) {
        return true;
    }
    const std::vector<CodeRead> reads = code_reads(b->eip, (uint32_t)len);
    while ((uintptr_t)a.p & 15) {
        a.brk(0);
    }
    uint32_t *const copy = a.p;
    auto put = [this](const uint8_t *from) {
        uint32_t v[4];
        memcpy(v, from, sizeof(v));
        for (uint32_t w : v) {
            a.w(w);
        }
    };
    for (const CodeRead &r : reads) {
        put(rt.cfg->membase + r.va);
    }
    int32_t other = (int32_t)(16 * reads.size());
    for (const CodeRead &r : reads) {
        if (r.part) {
            put(r.other);
        }
    }
    b->map.push_back({(uint32_t)((a.p - b->code) * 4), b->eip});
    b->entry = a.p;
    a.addr(17, copy);
    int64_t base = INT64_MIN;       /* x16's guest address */
    for (size_t i = 0; i < reads.size(); i++) {
        const CodeRead &r = reads[i];
        /* (a page whose host page isn't one block of RAM: through its window view) */
        const uint32_t win = rt.cfg->grp_win ? rt.cfg->grp_win[r.va >> 12] : 0;
        const int64_t at = win ? win + (r.va & 0xFFF) : r.va;
        if (base < 0 || at < base || !Asm::ldst_fits(4, (int32_t)(at - base))) {
            a.movi(16, (uint32_t)at);
            a.add(16, RM, 16, true);
            base = at;
        }
        const unsigned v = i ? 0 : 2;
        b->faults.push_back({(uint32_t)((a.p - b->code) * 4), b->eip, 0, 0, x87_state_index(X87State())});
        a.fldst(4, true, v, 16, (int32_t)(at - base));
        a.fldst(4, true, 1, 17, (int32_t)(16 * i));
        a.v3(0x2E201C00u, true, 0, v, v, 1);        /* EOR */
        if (r.part) {
            a.fldst(4, true, 1, 17, other);
            a.v3(0x0E201C00u, true, 1, v, v, 1);    /* BIC */
            other += 16;
        }
        if (i) {
            a.v3(0x0E201C00u, true, 2, 2, 2, v);    /* ORR */
        }
    }
    a.fmov_to_gp(1, 16, 2);
    a.fmov_to_gp_hi(17, 2);
    a.orr(16, 16, 17, true);
    a.cbz(16, b->code, true);
    a.movi(16, b->bypass ? EXIT_STALE_BYPASS : EXIT_STALE);
    a.str(16, RS, JS_EXIT);
    a.movi(0, b->eip);
    a.b(rt.stubs->lookup);
    return !a.failed;
}

Block *translate_block(NcCpu *cpu, uint32_t eip, bool bypass)
{
    Runtime rt = runtime_of(cpu);
    if ((size_t)(rt.code_end - rt.code_p) < 64 * 1024 / 4) {
        return nullptr;
    }
    Block *b = new Block();
    b->eip = eip;
    b->bypass = bypass;
    Translator t(cpu, b, rt.code_p, rt.code_end - 1024);
    t.checked = b->checked = grp_checked(cpu, eip);
    if (!t.run() || !t.self_check()) {
        delete b;
        return nullptr;
    }
    b->code_end = t.a.p;
    runtime_commit(cpu, (uint32_t *)(((uintptr_t)t.a.p + 15) & ~(uintptr_t)15));
    return b;
}

uint64_t translate_dep_end()
{
    return g_dec.dep_end;
}

/* the run's end (nc_cpu_destroy): its log counts as a fresh process has them */
void translate_reset()
{
    g_interp_logged = 0;
}

} // namespace a64jit
