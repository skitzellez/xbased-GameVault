/*
 * xbased native core — the portable interpreter (interp.h): the title's
 * x86-32 code (a Pentium III's: integer, x87, MMX, SSE) decoded by Zydis
 * into blocks of handlers and run in C++, on any host.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Blocks are kept per guest EIP and listed under the pages their bytes are
 * on; a page's first block goes to the core's code_page callback, and
 * nc_interp_invalidate drops a page's blocks (a dead block still running
 * ends after its current instruction; blocks are freed only between
 * blocks). Privileged and system instructions, the kernel calls' INT 0x3F
 * and hooked addresses go to the core's system-op callback as the x86-64
 * translator sends them (cpu_x86.cpp). The cpu.h back end over this is
 * interp_backend.cpp.
 */
#include "native/cpu/interp/interp.h"
#include "native/cpu/interp/interp_impl.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>
#include <vector>

using namespace interp;

struct Block {
    uint32_t eip, end;          /* guest [eip, end) */
    uint32_t page0, page1;      /* the pages its bytes are on */
    bool bypass;                /* the hook at eip skipped (nc_frame_bypass_hook) */
    bool dead;
    std::vector<Op> ops;        /* the last one leaves the block */
    std::vector<uint8_t> src;   /* its bytes, on a page the core can't watch: looked at each time it runs (same_code) */
    /* the blocks it went on to last (a taken branch's, the fall-through's),
     * good while no block died since (epoch) */
    struct {
        uint32_t eip;
        Block *b;
        uint64_t epoch;
    } next[2];
};

#define L1_SIZE 65536u

struct L1Entry {
    uint32_t eip;
    Block *b;
};

struct NcInterp {
    NcCpuConfig cfg {};
    ZydisDecoder dec {};
    std::unordered_map<uint32_t, Block *> blocks;      /* by guest eip (not bypass) */
    std::unordered_map<uint32_t, Block *> bypass;
    std::unordered_map<uint32_t, std::vector<Block *>> pages;
    std::vector<uint64_t> page_bits = std::vector<uint64_t>(1u << 14);
    std::vector<uint64_t> check_bits = std::vector<uint64_t>(1u << 14); /* ... whose blocks look at their code (code_page) */
    std::vector<Block *> graveyard;                     /* dead, freed between blocks */
    std::vector<L1Entry> l1 = std::vector<L1Entry>(L1_SIZE);
    std::vector<Op> build;                              /* the block being decoded */
    uint64_t epoch = 1;                                 /* bumped by every block that dies */
    volatile bool in_guest = false;                     /* running guest instructions */
    bool halted = false;
    bool left = false;                                  /* a system op ran (nc_interp_step) */
    uint64_t made = 0;
};

/* the interpreter running on this thread (its handlers' system ops, HLT) */
static thread_local NcInterp *t_ip;
/* the "no interpretation" lines' count (decode_one): each run logs its first 64 */
static unsigned g_unknown_logged;

/* ------------------------------------------------- what handlers call */

namespace interp {

bool sysop(NcFrame *f, enum NcSysOp op, unsigned size)
{
    NcInterp *ip = t_ip;
    ip->in_guest = false;
    ip->left = true;
    f->sysop_info = 0;
    if (!ip->cfg.sysop(ip->cfg.opaque, f, op, size)) {
        nc_log("xbased-native", "cpu: unhandled system op %d at %08x", (int)op, (uint32_t)f->rip);
        abort();
    }
    return false;
}

bool halt(NcFrame *f)
{
    t_ip->halted = true;
    return false;
}

void table_regs(const NcFrame *f, bool idt, uint16_t *limit, uint32_t *base)
{
    const NcCpuConfig &c = t_ip->cfg;
    *limit = idt ? c.idt_limit : c.gdt_limit;
    *base = idt ? c.idt_base : c.gdt_base;
}

bool opnd(const ZydisDecodedOperand &z, Opnd &o)
{
    memset(&o, 0, sizeof(o));
    o.base = o.index = NOREG;
    o.size = (uint8_t)(z.size / 8);
    auto gpr = [](ZydisRegister r, uint8_t &out) {
        if (r == ZYDIS_REGISTER_NONE) {
            out = NOREG;
            return true;
        }
        const ZydisRegisterClass c = ZydisRegisterGetClass(r);
        if (c != ZYDIS_REGCLASS_GPR32 && c != ZYDIS_REGCLASS_GPR16) {
            return false;
        }
        out = (uint8_t)ZydisRegisterGetId(r);
        return true;
    };
    switch (z.type) {
    case ZYDIS_OPERAND_TYPE_REGISTER: {
        const ZydisRegisterClass c = ZydisRegisterGetClass(z.reg.value);
        const uint8_t id = (uint8_t)ZydisRegisterGetId(z.reg.value);
        o.kind = K_REG;
        switch (c) {
        case ZYDIS_REGCLASS_GPR8:
            o.reg = id & 3;
            o.hi = id >= 4;
            return id < 8;
        case ZYDIS_REGCLASS_GPR16:
        case ZYDIS_REGCLASS_GPR32:
        case ZYDIS_REGCLASS_MMX:
        case ZYDIS_REGCLASS_XMM:
        case ZYDIS_REGCLASS_X87:
            o.reg = id;
            return id < 8;
        default:
            return false;
        }
    }
    case ZYDIS_OPERAND_TYPE_MEMORY: {
        o.kind = K_MEM;
        if (!gpr(z.mem.base, o.base) || !gpr(z.mem.index, o.index)) {
            return false;
        }
        if (o.index != NOREG) {
            o.scale = (uint8_t)(z.mem.scale == 8 ? 3 : z.mem.scale == 4 ? 2 : z.mem.scale == 2 ? 1 : 0);
        }
        o.disp = z.mem.disp.has_displacement ? (uint32_t)z.mem.disp.value : 0;
        if (z.mem.segment == ZYDIS_REGISTER_FS) {
            o.flags |= OPND_FS;
        }
        if ((z.mem.base != ZYDIS_REGISTER_NONE && ZydisRegisterGetClass(z.mem.base) == ZYDIS_REGCLASS_GPR16) ||
            (z.mem.index != ZYDIS_REGISTER_NONE && ZydisRegisterGetClass(z.mem.index) == ZYDIS_REGCLASS_GPR16)) {
            o.flags |= OPND_A16;
        }
        return true;
    }
    case ZYDIS_OPERAND_TYPE_IMMEDIATE:
        o.kind = K_IMM;
        o.disp = (uint32_t)z.imm.value.u;
        return true;
    default:
        return false;
    }
}

} // namespace interp

/* ---------------------------------------------------------- the blocks */

static bool op_goto(NcFrame *f, const Op *o)
{
    f->rip = o->imm;
    return false;
}

static bool op_hook(NcFrame *f, const Op *o)
{
    return sysop(f, NC_SYSOP_HOOK, 0);
}

static bool op_sysop(NcFrame *f, const Op *o)
{
    return sysop(f, (enum NcSysOp)o->aux, o->len);
}

/* 0F xx: an MMX instruction on a Pentium III (MMX, and SSE's integer ones on
 * MMX registers), which a 66 prefix would make SSE2's elsewhere */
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

static Op make_op(OpFn fn, uint32_t eip, unsigned len)
{
    Op op;
    memset(&op, 0, sizeof(op));
    op.fn = fn;
    op.eip = eip;
    op.len = (uint8_t)len;
    op.end = 1;
    return op;
}

/* The instruction at at into op; false when it ends the block before it
 * (its bytes run onto the next page and it isn't the block's first). A
 * fetch that faults is the guest's, at the block's start (EIP there). */
static bool decode_one(NcInterp *ip, uint32_t at, bool first, Op &op)
{
    uint8_t ib[ZYDIS_MAX_INSTRUCTION_LENGTH];
    unsigned avail = std::min<unsigned>(ZYDIS_MAX_INSTRUCTION_LENGTH, 0x1000 - (at & 0xFFF));
    for (unsigned i = 0; i < avail; i++) {
        ib[i] = nc_imem_rd8(at + i);
    }
    ZydisDecodedInstruction in;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    for (;;) {
        /* The Pentium III's MMX with a 66 prefix: the prefix ignored (cpu_x86.cpp) */
        const bool mmx66 = avail >= 3 && ib[0] == 0x66 && ib[1] == 0x0F && mmx_opcode(ib[2]);
        const ZyanStatus st = ZydisDecoderDecodeFull(&ip->dec, ib + mmx66, avail - mmx66, &in, ops);
        if (ZYAN_SUCCESS(st)) {
            in.length += mmx66;
            break;
        }
        if (st == ZYDIS_STATUS_NO_MORE_DATA && avail < ZYDIS_MAX_INSTRUCTION_LENGTH) {
            if (!first) {
                return false;
            }
            for (; avail < ZYDIS_MAX_INSTRUCTION_LENGTH; avail++) {
                ib[avail] = nc_imem_rd8(at + avail);
            }
            continue;
        }
        op = make_op(op_sysop, at, 0);
        op.aux = NC_SYSOP_UD2;
        return true;
    }
    memset(&op, 0, sizeof(op));
    op.eip = at;
    op.len = (uint8_t)in.length;
    op.osize = (uint8_t)(in.operand_width ? in.operand_width / 8 : 4);
    op.asize = (uint8_t)(in.address_width / 8);
    if (decode_int(in, ops, op) || decode_x87(in, ops, op) || decode_simd(in, ops, op)) {
        return true;
    }
    if (g_unknown_logged++ < 64) {
        char txt[96] = "?";
        ZydisFormatter fmt;
        ZydisFormatterInit(&fmt, ZYDIS_FORMATTER_STYLE_INTEL);
        ZydisFormatterFormatInstruction(&fmt, &in, ops, in.operand_count_visible, txt, sizeof(txt), at, nullptr);
        nc_log("xbased-native", "cpu: no interpretation for %08x: %s (a system op)", at, txt);
    }
    op = make_op(op_sysop, at, in.length);
    op.aux = NC_SYSOP_OTHER;
    return true;
}

static void l1_drop(NcInterp *ip, uint32_t eip)
{
    L1Entry &e = ip->l1[eip & (L1_SIZE - 1)];
    if (e.eip == eip) {
        e.b = nullptr;
    }
}

static Block *translate(NcInterp *ip, uint32_t eip, bool bypass)
{
    std::vector<Op> &v = ip->build;
    v.clear();
    const unsigned max_ops = 64;
    uint32_t at = eip, end = eip + 1;
    ip->in_guest = true; /* (a fetch's fault is the guest's) */
    for (;;) {
        const bool hooked = ip->cfg.hook_query && !(bypass && v.empty()) && ip->cfg.hook_query(ip->cfg.opaque, at);
        if (hooked) {
            if (v.empty()) {
                v.push_back(make_op(op_hook, at, 0));
            } else {
                Op g = make_op(op_goto, at, 0);
                g.imm = at;
                v.push_back(g);
            }
            break;
        }
        if (!v.empty() && (v.size() >= max_ops || (at & 0xFFF) == 0)) {
            Op g = make_op(op_goto, at, 0);
            g.imm = at;
            v.push_back(g);
            break;
        }
        Op op;
        if (!decode_one(ip, at, v.empty(), op)) {
            Op g = make_op(op_goto, at, 0);
            g.imm = at;
            v.push_back(g);
            break;
        }
        v.push_back(op);
        at += op.len;
        end = std::max(end, at);
        if (op.end) {
            break;
        }
    }
    ip->in_guest = false;
    Block *b = new Block();
    b->eip = eip;
    b->end = end;
    b->bypass = bypass;
    b->ops = v;
    b->page0 = eip >> 12;
    b->page1 = (end - 1) >> 12;
    if (b->page1 < b->page0) {
        b->page1 = b->page0; /* (wrapped at 4 GiB) */
    }
    bool check = false;
    for (uint32_t p = b->page0; p <= b->page1; p++) {
        const uint64_t bit = 1ull << (p & 63);
        if (!(ip->page_bits[p >> 6] & bit) && ip->cfg.code_page && ip->cfg.code_page(ip->cfg.opaque, p << 12)) {
            ip->check_bits[p >> 6] |= bit;
        }
        ip->pages[p].push_back(b);
        ip->page_bits[p >> 6] |= bit;
        check |= (ip->check_bits[p >> 6] & bit) != 0;
    }
    if (check) {
        for (at = eip; at != end; at++) {
            b->src.push_back(nc_imem_rd8(at));
        }
    }
    if (bypass) {
        ip->bypass[eip] = b;
    } else {
        ip->blocks[eip] = b;
    }
    ip->made++;
    return b;
}

static inline Block *lookup(NcInterp *ip, uint32_t eip)
{
    L1Entry &e = ip->l1[eip & (L1_SIZE - 1)];
    if (e.b && e.eip == eip) {
        return e.b;
    }
    auto it = ip->blocks.find(eip);
    Block *b = it != ip->blocks.end() ? it->second : translate(ip, eip, false);
    if (!b->dead) {
        e.eip = eip;
        e.b = b;
    }
    return b;
}

/* The block the frame goes to next: its EIP's, or the bypass one. */
static Block *next_block(NcInterp *ip, NcFrame *f)
{
    const uint32_t eip = (uint32_t)f->rip;
    if (f->hook_bypass && f->hook_bypass == eip) {
        f->hook_bypass = 0;
        auto it = ip->bypass.find(eip);
        return it != ip->bypass.end() ? it->second : translate(ip, eip, true);
    }
    return lookup(ip, eip);
}

static void kill_block(NcInterp *ip, Block *b, uint32_t page_done)
{
    if (b->dead) {
        return;
    }
    b->dead = true;
    ip->epoch++;
    for (uint32_t p = b->page0; p <= b->page1; p++) {
        if (p == page_done) {
            continue;
        }
        auto it = ip->pages.find(p);
        if (it == ip->pages.end()) {
            continue;
        }
        auto &list = it->second;
        list.erase(std::remove(list.begin(), list.end(), b), list.end());
        if (list.empty()) {
            ip->pages.erase(it);
            ip->page_bits[p >> 6] &= ~(1ull << (p & 63));
            ip->check_bits[p >> 6] &= ~(1ull << (p & 63));
        }
    }
    if (b->bypass) {
        ip->bypass.erase(b->eip);
    } else {
        ip->blocks.erase(b->eip);
        l1_drop(ip, b->eip);
    }
    ip->graveyard.push_back(b);
}

static void reap(NcInterp *ip)
{
    for (Block *b : ip->graveyard) {
        delete b;
    }
    ip->graveyard.clear();
}

/* ------------------------------------------------------------- running */

static void run_ops(NcInterp *ip, NcFrame *f, Block *b, bool single)
{
    ip->in_guest = true;
    for (const Op *op = b->ops.data();; op++) {
        f->rip = op->eip;
        if (!op->fn(f, op)) {
            break;
        }
        if (single || b->dead) {
            f->rip = op->eip + op->len;
            break;
        }
    }
    ip->in_guest = false;
}

/* Whether a block's guest code is still what it was decoded from (src) */
static bool same_code(NcInterp *ip, const Block *b)
{
    const uint32_t n = (uint32_t)b->src.size();
    bool same = true;
    uint32_t i = 0;
    ip->in_guest = true; /* (a fault is the guest's) */
    for (; same && i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, &b->src[i], 8);
        same = nc_imem_rd64(b->eip + i) == v;
    }
    for (; same && i < n; i++) {
        same = nc_imem_rd8(b->eip + i) == b->src[i];
    }
    ip->in_guest = false;
    return same;
}

/* Blocks from f->rip on: one instruction (single), one block, or (poll)
 * block after block until a system op, HLT or *poll at a block's start. */
static enum NcInterpStatus run(NcInterp *ip, NcFrame *f, bool single, const uint32_t *poll)
{
    NcInterp *const outer = t_ip;
    t_ip = ip;
    if (!ip->graveyard.empty()) {
        reap(ip);
    }
    ip->halted = false;
    ip->left = false;
    Block *b = next_block(ip, f);
    for (;;) {
        if (!b->src.empty() && !same_code(ip, b)) {
            const bool skip = b->bypass;
            kill_block(ip, b, UINT32_MAX);
            b = skip ? translate(ip, (uint32_t)f->rip, true) : lookup(ip, (uint32_t)f->rip);
        }
        run_ops(ip, f, b, single);
        if (!poll || ip->halted || ip->left || __atomic_load_n(poll, __ATOMIC_RELAXED)) {
            break;
        }
        const uint32_t eip = (uint32_t)f->rip;
        auto &n = b->next[eip == b->end];
        if (n.eip == eip && n.epoch == ip->epoch) {
            b = n.b;
            continue;
        }
        Block *to = lookup(ip, eip);
        if (!b->dead && !to->dead) {
            n.eip = eip;
            n.b = to;
            n.epoch = ip->epoch;
        }
        b = to;
    }
    t_ip = outer;
    return ip->halted ? NC_INTERP_HALT : ip->left ? NC_INTERP_LEFT : NC_INTERP_NEXT;
}

extern "C" enum NcInterpStatus nc_interp_step(NcInterp *ip, NcFrame *f)
{
    return run(ip, f, true, nullptr);
}

extern "C" enum NcInterpStatus nc_interp_run(NcInterp *ip, NcFrame *f, const uint32_t *poll)
{
    return run(ip, f, false, poll);
}

extern "C" void nc_interp_sysop(NcInterp *ip, NcFrame *f, enum NcSysOp op, unsigned size)
{
    NcInterp *const outer = t_ip;
    t_ip = ip;
    sysop(f, op, size);
    t_ip = outer;
}

extern "C" NcInterp *nc_interp_create(const NcCpuConfig *cfg)
{
    auto *ip = new NcInterp();
    ip->cfg = *cfg;
    g_nc_imem_base = cfg->membase;
    ZydisDecoderInit(&ip->dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
#if defined(__aarch64__)
    /* the Pentium III's BSF and BSR for F3 0F BC and F3 0F BD (cpu/a64/jit.cpp);
     * on x86 the host's own, which cputest-interp compares it with */
    ZydisDecoderEnableMode(&ip->dec, ZYDIS_DECODER_MODE_TZCNT, ZYAN_FALSE);
    ZydisDecoderEnableMode(&ip->dec, ZYDIS_DECODER_MODE_LZCNT, ZYAN_FALSE);
#endif
    return ip;
}

extern "C" void nc_interp_destroy(NcInterp *ip)
{
    if (!ip) {
        return;
    }
    /* every block, live (by its eip, or a bypass one) or dead */
    for (auto &e : ip->blocks) {
        delete e.second;
    }
    for (auto &e : ip->bypass) {
        delete e.second;
    }
    reap(ip);
    if (t_ip == ip) {
        t_ip = nullptr;
    }
    delete ip;
    g_nc_imem_base = nullptr;
    g_unknown_logged = 0;
}

extern "C" bool nc_interp_in_guest(const NcInterp *ip)
{
    return ip->in_guest;
}

extern "C" void nc_interp_invalidate(NcInterp *ip, uint32_t va, uint32_t len)
{
    if (!len) {
        return;
    }
    const uint32_t first = va >> 12;
    const uint32_t last = (uint32_t)std::min<uint64_t>(((uint64_t)va + len - 1) >> 12, 0xFFFFFu);
    for (uint32_t w = first >> 6; w <= (last >> 6); w++) {
        uint64_t bits = ip->page_bits[w];
        if (w == (first >> 6)) {
            bits &= ~0ull << (first & 63);
        }
        if (w == (last >> 6)) {
            bits &= ~0ull >> (63 - (last & 63));
        }
        while (bits) {
            const unsigned bit = (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1;
            const uint32_t p = (w << 6) | bit;
            ip->page_bits[w] &= ~(1ull << bit);
            ip->check_bits[w] &= ~(1ull << bit);
            auto it = ip->pages.find(p);
            if (it == ip->pages.end()) {
                continue;
            }
            std::vector<Block *> list;
            list.swap(it->second);
            ip->pages.erase(it);
            for (Block *b : list) {
                kill_block(ip, b, p);
            }
        }
    }
}
