/*
 * xbased native core — spin-waits in the title's code (spin.h).
 *
 * A loop qualifies when, from its first instruction to its last jump back
 * there, every instruction is a load into a register, a compare or a
 * register-only operation, or a branch: forward inside the loop, back to
 * its start, or out. No memory is written, no lock taken, nothing read
 * through FS or GS, no time read. Each pass must write a register before
 * it reads it (or never write it), the flags too, so a pass gives the same
 * result as long as memory stays as it is: only an interrupt, another
 * thread or a device can end it. Addresses taken from a register the loop
 * writes (a pointer it follows) aren't looked at: the loop is left as it is.
 *
 * Only what a pass reaches from the start counts. A compiler puts a switch's
 * cases after the code that follows it, each with a jump back there, and that
 * code is no loop: Soldier of Fortune II's blend function was taken for one
 * (its GL factors to D3D's, called for every surface) and every call slept up
 * to a millisecond, 26 fps of 60; Black and Rayman 3 have the like (#923).
 */
#include "native/cpu/spin.h"

#include <string.h>

#define SPIN_INSNS 16
#define SPIN_BYTES 64
#define SPIN_MEMS  4
#define FLAGS_BIT  8    /* a mask's bit for the arithmetic flags, after the 8 registers' */

typedef struct {
    int8_t base, index;  /* x86 register numbers, -1 none */
    uint8_t scale;
    int32_t disp;
} SpinMem;

typedef struct {
    uint32_t at, len;
    uint32_t target;     /* a branch's */
    bool branch, cond, mem;
    uint16_t reads, writes;
    SpinMem m;
} Insn;

typedef struct {
    bool used;
    uint32_t eip, end;
    uint8_t nmem;
    SpinMem mem[SPIN_MEMS];
    /* a delay loop (its counter mem[0]): what a pass adds, what the counter
     * is compared with (bound_reg, or bound), and while what it goes on */
    bool delay;
    int32_t step;
    int8_t bound_reg;
    uint32_t bound;
    ZydisMnemonic cond;
} SpinLoop;

/* the loops found, the last one per slot (the guest CPU's thread only) */
#define SPIN_SLOTS 1024
static SpinLoop g_loops[SPIN_SLOTS];

static unsigned slot(uint32_t eip)
{
    return (eip ^ (eip >> 10)) & (SPIN_SLOTS - 1);
}

/* the last analysis' decoder and memory, nc_spin_goes_on's */
static const ZydisDecoder *g_dec;
static const uint8_t *g_base;

/* the loops refused (nc_spin_refuse): open addressing on the eip, 0 empty */
#define REFUSED 256
static uint32_t g_refused[REFUSED];

static bool refused(uint32_t eip)
{
    for (unsigned n = 0, h = slot(eip) & (REFUSED - 1); n < REFUSED && g_refused[h]; n++, h = (h + 1) & (REFUSED - 1)) {
        if (g_refused[h] == eip) {
            return true;
        }
    }
    return false;
}

void nc_spin_refuse(uint32_t eip)
{
    for (unsigned n = 0, h = slot(eip) & (REFUSED - 1); n < REFUSED; n++, h = (h + 1) & (REFUSED - 1)) {
        if (g_refused[h] == eip) {
            return;
        }
        if (!g_refused[h]) {
            g_refused[h] = eip;
            break;
        }
    }
    SpinLoop *l = &g_loops[slot(eip)];
    if (l->eip == eip) {
        l->used = false;
    }
}

void nc_spin_reset(void)
{
    /* keyed by the last title's EIPs: the next one's code may be anything there */
    memset(g_loops, 0, sizeof(g_loops));
    memset(g_refused, 0, sizeof(g_refused));
}

static int gpr_of(ZydisRegister r)
{
    const ZydisRegister e = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LEGACY_32, r);
    return e >= ZYDIS_REGISTER_EAX && e <= ZYDIS_REGISTER_EDI ? (int)(e - ZYDIS_REGISTER_EAX) : -1;
}

static bool allowed(ZydisMnemonic m)
{
    switch (m) {
    case ZYDIS_MNEMONIC_MOV: case ZYDIS_MNEMONIC_MOVZX: case ZYDIS_MNEMONIC_MOVSX:
    case ZYDIS_MNEMONIC_CMP: case ZYDIS_MNEMONIC_TEST: case ZYDIS_MNEMONIC_BT:
    case ZYDIS_MNEMONIC_AND: case ZYDIS_MNEMONIC_OR: case ZYDIS_MNEMONIC_XOR:
    case ZYDIS_MNEMONIC_ADD: case ZYDIS_MNEMONIC_SUB: case ZYDIS_MNEMONIC_INC: case ZYDIS_MNEMONIC_DEC:
    case ZYDIS_MNEMONIC_NOT: case ZYDIS_MNEMONIC_NEG:
    case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR:
    case ZYDIS_MNEMONIC_LEA: case ZYDIS_MNEMONIC_NOP: case ZYDIS_MNEMONIC_PAUSE:
        return true;
    default:
        return false;
    }
}

/* One instruction: false if a spin-wait can't have it. */
static bool decode(const ZydisDecoder *dec, const uint8_t *base, uint32_t at, bool (*readable)(uint32_t va, uint32_t n),
                   Insn *o)
{
    if (!readable(at, 1)) {
        return false;
    }
    const uint32_t avail = readable(at, ZYDIS_MAX_INSTRUCTION_LENGTH) ? ZYDIS_MAX_INSTRUCTION_LENGTH
                                                                      : 0x1000 - (at & 0xFFF);
    ZydisDecodedInstruction in;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(dec, (const void *)((uintptr_t)base + at), avail, &in, ops))) {
        return false;
    }
    memset(o, 0, sizeof(*o));
    o->at = at;
    o->len = in.length;
    if (in.attributes & ZYDIS_ATTRIB_HAS_LOCK) {
        return false;
    }
    if (in.meta.category == ZYDIS_CATEGORY_COND_BR || in.meta.category == ZYDIS_CATEGORY_UNCOND_BR) {
        switch (in.mnemonic) {
        case ZYDIS_MNEMONIC_JCXZ: case ZYDIS_MNEMONIC_JECXZ:
        case ZYDIS_MNEMONIC_LOOP: case ZYDIS_MNEMONIC_LOOPE: case ZYDIS_MNEMONIC_LOOPNE:
            return false;
        default:
            break;
        }
        ZyanU64 t;
        if ((in.meta.category == ZYDIS_CATEGORY_UNCOND_BR && in.mnemonic != ZYDIS_MNEMONIC_JMP) ||
            ops[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !ops[0].imm.is_relative ||
            !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&in, &ops[0], at, &t))) {
            return false;
        }
        o->branch = true;
        o->cond = in.meta.category == ZYDIS_CATEGORY_COND_BR;
        o->target = (uint32_t)t;
        if (o->cond) {
            o->reads = 1u << FLAGS_BIT;
        }
        return true;
    }
    if (!allowed(in.mnemonic)) {
        return false;
    }
    /* the two-byte no-ops a compiler pads with (mov edi, edi; lea esi, [esi]) */
    if (in.operand_count_visible == 2 && ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
        ((in.mnemonic == ZYDIS_MNEMONIC_MOV && ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
          ops[1].reg.value == ops[0].reg.value) ||
         (in.mnemonic == ZYDIS_MNEMONIC_LEA && ops[1].mem.base == ops[0].reg.value &&
          ops[1].mem.index == ZYDIS_REGISTER_NONE && !ops[1].mem.disp.value))) {
        return true;
    }
    for (unsigned i = 0; i < in.operand_count; i++) {
        const ZydisDecodedOperand *op = &ops[i];
        switch (op->type) {
        case ZYDIS_OPERAND_TYPE_REGISTER: {
            const ZydisRegisterClass c = ZydisRegisterGetClass(op->reg.value);
            int bit;
            if (c == ZYDIS_REGCLASS_FLAGS) {
                bit = FLAGS_BIT;
            } else if (c == ZYDIS_REGCLASS_GPR8 || c == ZYDIS_REGCLASS_GPR16 || c == ZYDIS_REGCLASS_GPR32) {
                bit = gpr_of(op->reg.value);
            } else if (c == ZYDIS_REGCLASS_IP) {
                continue;
            } else {
                return false;               /* a segment, control, x87 or vector register */
            }
            if (bit < 0) {
                return false;
            }
            if (op->actions & ZYDIS_OPERAND_ACTION_MASK_READ) {
                o->reads |= (uint16_t)(1u << bit);
            }
            if (op->actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) {
                o->writes |= (uint16_t)(1u << bit);
            }
            break;
        }
        case ZYDIS_OPERAND_TYPE_MEMORY: {
            const bool agen = op->mem.type == ZYDIS_MEMOP_TYPE_AGEN;     /* LEA's: an address, no access */
            if (!agen && (op->mem.type != ZYDIS_MEMOP_TYPE_MEM || (op->actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) ||
                          op->mem.segment == ZYDIS_REGISTER_FS || op->mem.segment == ZYDIS_REGISTER_GS || o->mem)) {
                return false;
            }
            const int b = op->mem.base == ZYDIS_REGISTER_NONE ? -1 : gpr_of(op->mem.base);
            const int x = op->mem.index == ZYDIS_REGISTER_NONE ? -1 : gpr_of(op->mem.index);
            if ((op->mem.base != ZYDIS_REGISTER_NONE && b < 0) || (op->mem.index != ZYDIS_REGISTER_NONE && x < 0)) {
                return false;
            }
            if (b >= 0) {
                o->reads |= (uint16_t)(1u << b);
            }
            if (x >= 0) {
                o->reads |= (uint16_t)(1u << x);
            }
            if (!agen) {
                /* BT's register bit offset reaches past the operand */
                if (in.mnemonic == ZYDIS_MNEMONIC_BT && ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                    return false;
                }
                o->mem = true;
                o->m = (SpinMem){(int8_t)b, (int8_t)x, op->mem.scale ? op->mem.scale : 1, (int32_t)op->mem.disp.value};
            }
            break;
        }
        case ZYDIS_OPERAND_TYPE_IMMEDIATE:
            break;
        default:
            return false;
        }
    }
    return true;
}

/* Every pass from instruction i on (def: what it has written so far) reads
 * the registers and flags the loop writes only after writing them. */
static bool clean(const Insn *ins, int n, uint32_t eip, uint32_t stop, int i, uint16_t def, uint16_t written)
{
    for (; i < n; i++) {
        const Insn *p = &ins[i];
        if (p->reads & written & ~def) {
            return false;
        }
        def |= p->writes;
        if (!p->branch) {
            continue;
        }
        if (p->target != eip && p->target > eip && p->target < stop) {
            int j = i + 1;
            while (j < n && ins[j].at != p->target) {
                j++;
            }
            if (!clean(ins, n, eip, stop, j, def, written)) {
                return false;
            }
        }
        if (!p->cond) {
            return true;        /* the jump's way only: back to the start, out, or the one above */
        }
    }
    return true;                /* past the loop's end: out */
}

/* A delay loop at eip: add, sub, inc or dec of a dword in memory, a compare
 * of it with a register or a number, the jump back. */
static bool delay_loop(const ZydisDecoder *dec, const uint8_t *base, uint32_t eip,
                       bool (*readable)(uint32_t va, uint32_t n), uint32_t *end)
{
    ZydisDecodedInstruction in;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    SpinLoop l = {.used = true, .delay = true, .eip = eip, .nmem = 1, .bound_reg = -1};
    uint32_t at = eip;
    for (int i = 0; i < 3; i++, at += in.length) {
        if (!readable(at, ZYDIS_MAX_INSTRUCTION_LENGTH) ||
            !ZYAN_SUCCESS(ZydisDecoderDecodeFull(dec, (const void *)((uintptr_t)base + at),
                                                 ZYDIS_MAX_INSTRUCTION_LENGTH, &in, ops)) ||
            (in.attributes & ZYDIS_ATTRIB_HAS_LOCK)) {
            return false;
        }
        if (i == 2) {
            ZyanU64 t;
            switch (in.mnemonic) {
            case ZYDIS_MNEMONIC_JB: case ZYDIS_MNEMONIC_JBE: case ZYDIS_MNEMONIC_JL: case ZYDIS_MNEMONIC_JLE:
            case ZYDIS_MNEMONIC_JNB: case ZYDIS_MNEMONIC_JNBE: case ZYDIS_MNEMONIC_JNL: case ZYDIS_MNEMONIC_JNLE:
            case ZYDIS_MNEMONIC_JNZ:
                break;
            default:
                return false;
            }
            if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&in, &ops[0], at, &t)) || (uint32_t)t != eip) {
                return false;
            }
            l.cond = in.mnemonic;
            continue;
        }
        const ZydisDecodedOperand *m = &ops[0], *o = &ops[1];
        if (m->type != ZYDIS_OPERAND_TYPE_MEMORY || m->size != 32 || m->mem.segment == ZYDIS_REGISTER_FS ||
            m->mem.segment == ZYDIS_REGISTER_GS) {
            return false;
        }
        const SpinMem at_m = {(int8_t)(m->mem.base == ZYDIS_REGISTER_NONE ? -1 : gpr_of(m->mem.base)),
                              (int8_t)(m->mem.index == ZYDIS_REGISTER_NONE ? -1 : gpr_of(m->mem.index)),
                              m->mem.scale ? m->mem.scale : 1, (int32_t)m->mem.disp.value};
        if (i == 0) {
            switch (in.mnemonic) {
            case ZYDIS_MNEMONIC_INC: l.step = 1; break;
            case ZYDIS_MNEMONIC_DEC: l.step = -1; break;
            case ZYDIS_MNEMONIC_ADD: case ZYDIS_MNEMONIC_SUB:
                if (o->type != ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    return false;
                }
                l.step = in.mnemonic == ZYDIS_MNEMONIC_ADD ? (int32_t)o->imm.value.s : -(int32_t)o->imm.value.s;
                break;
            default:
                return false;
            }
            l.mem[0] = at_m;
        } else {
            if (in.mnemonic != ZYDIS_MNEMONIC_CMP || at_m.base != l.mem[0].base || at_m.index != l.mem[0].index ||
                at_m.scale != l.mem[0].scale || at_m.disp != l.mem[0].disp) {
                return false;
            }
            if (o->type == ZYDIS_OPERAND_TYPE_REGISTER) {
                l.bound_reg = (int8_t)gpr_of(o->reg.value);
            } else {
                l.bound = (uint32_t)o->imm.value.s;
            }
        }
    }
    if (!l.step) {
        return false;
    }
    g_loops[slot(eip)] = l;
    *end = at;
    return true;
}

bool nc_spin_analyze(const ZydisDecoder *dec, const uint8_t *base, uint32_t eip, bool (*readable)(uint32_t va, uint32_t n),
                     uint32_t *end)
{
    Insn ins[SPIN_INSNS];
    int n = 0, last_back = -1;
    uint32_t at = eip;
    if (!eip || refused(eip)) {
        return false;
    }
    if (delay_loop(dec, base, eip, readable, end)) {
        return true;
    }
    while (n < SPIN_INSNS && at - eip < SPIN_BYTES && decode(dec, base, at, readable, &ins[n])) {
        at += ins[n].len;
        n++;
    }
    /* what a pass reaches from the start (a bit an instruction): in one go,
     * the branches inside being forward */
    uint32_t reach = 1;
    for (int i = 0; i < n; i++) {
        const Insn *p = &ins[i];
        if (!(reach >> i & 1)) {
            continue;
        }
        if (!p->branch || p->cond) {
            reach |= 2u << i;
        }
        if (p->branch && p->target == eip) {
            last_back = i;
        }
        for (int j = i + 1; p->branch && j < n; j++) {
            reach |= (uint32_t)(ins[j].at == p->target) << j;
        }
    }
    if (last_back < 0) {
        return false;
    }
    n = last_back + 1;
    const uint32_t stop = ins[last_back].at + ins[last_back].len;
    uint16_t written = 0;
    for (int i = 0; i < n; i++) {
        written |= reach >> i & 1 ? ins[i].writes : 0;
    }
    unsigned nmem = 0;
    for (int i = 0; i < n; i++) {
        const Insn *p = &ins[i];
        if (!(reach >> i & 1)) {
            continue;
        }
        if (p->branch && p->target != eip && p->target > eip && p->target < stop) {
            /* inside: forward only (no loop within the loop), to an instruction */
            int j = i + 1;
            while (j < n && ins[j].at != p->target) {
                j++;
            }
            if (p->target <= p->at || j == n) {
                return false;
            }
        }
        if (p->mem) {
            if ((p->m.base >= 0 && (written >> p->m.base & 1)) || (p->m.index >= 0 && (written >> p->m.index & 1)) ||
                nmem == SPIN_MEMS) {
                return false;
            }
            nmem++;
        }
    }
    if (!clean(ins, n, eip, stop, 0, 0, written)) {
        return false;
    }
    SpinLoop *l = &g_loops[slot(eip)];
    memset(l, 0, sizeof(*l));
    l->used = true;
    l->eip = eip;
    l->end = stop;
    for (int i = 0; i < n; i++) {
        if (ins[i].mem && (reach >> i & 1)) {
            l->mem[l->nmem++] = ins[i].m;
        }
    }
    g_dec = dec;
    g_base = base;
    *end = stop;
    return true;
}

static uint32_t address(const SpinMem *m, const uint32_t gpr[8])
{
    return (uint32_t)m->disp + (m->base >= 0 ? gpr[m->base] : 0) + (m->index >= 0 ? gpr[m->index] * m->scale : 0);
}

int nc_spin_reads(uint32_t eip, const uint32_t gpr[8], uint32_t *ea, int max)
{
    const SpinLoop *l = &g_loops[slot(eip)];
    if (!l->used || l->eip != eip) {
        return -1;
    }
    int k = 0;
    for (unsigned i = 0; i < l->nmem && k < max; i++) {
        ea[k++] = address(&l->mem[i], gpr);
    }
    return k;
}

/* a register's place in r[]: its shift there and its mask */
static uint32_t *reg_in(uint32_t r[8], ZydisRegister g, unsigned *shift, uint32_t *mask)
{
    const ZydisRegisterClass c = ZydisRegisterGetClass(g);
    *shift = g >= ZYDIS_REGISTER_AH && g <= ZYDIS_REGISTER_BH ? 8 : 0;
    *mask = c == ZYDIS_REGCLASS_GPR8 ? 0xFF : c == ZYDIS_REGCLASS_GPR16 ? 0xFFFF : 0xFFFFFFFFu;
    return &r[gpr_of(g)];
}

static uint32_t value(const ZydisDecodedOperand *o, uint32_t r[8], uint32_t (*read)(void *ctx, uint32_t va, unsigned n),
                      void *ctx)
{
    if (o->type == ZYDIS_OPERAND_TYPE_REGISTER) {
        unsigned shift;
        uint32_t mask;
        const uint32_t *v = reg_in(r, o->reg.value, &shift, &mask);
        return *v >> shift & mask;
    }
    if (o->type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        return (uint32_t)o->imm.value.u;
    }
    const uint32_t ea = (uint32_t)o->mem.disp.value +
                        (o->mem.base != ZYDIS_REGISTER_NONE ? r[gpr_of(o->mem.base)] : 0) +
                        (o->mem.index != ZYDIS_REGISTER_NONE ? r[gpr_of(o->mem.index)] * o->mem.scale : 0);
    return o->mem.type == ZYDIS_MEMOP_TYPE_AGEN ? ea : read(ctx, ea, o->size / 8);
}

/* A pass on a copy of the registers. The flags are kept as what they came
 * from: the result and its size, and the carry and overflow. */
bool nc_spin_goes_on(uint32_t eip, const uint32_t gpr[8], uint32_t (*read)(void *ctx, uint32_t va, unsigned n), void *ctx)
{
    const SpinLoop *l = &g_loops[slot(eip)];
    if (!l->used || l->eip != eip || l->delay) {
        return false;
    }
    uint32_t r[8], at = eip, res = 0, top = 1;
    bool cf = false, of = false;
    memcpy(r, gpr, sizeof(r));
    while (at >= eip && at < l->end) {
        ZydisDecodedInstruction in;
        ZydisDecodedOperand op[ZYDIS_MAX_OPERAND_COUNT];
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(g_dec, (const void *)((uintptr_t)g_base + at), l->end - at, &in, op))) {
            return false;
        }
        at += in.length;
        const bool zf = !res, sf = res & top, pf = !(__builtin_popcount(res & 0xFF) & 1);
        bool go = false, jump = true;
        switch (in.mnemonic) {
        case ZYDIS_MNEMONIC_JMP: go = true; break;
        case ZYDIS_MNEMONIC_JO: go = of; break;
        case ZYDIS_MNEMONIC_JNO: go = !of; break;
        case ZYDIS_MNEMONIC_JB: go = cf; break;
        case ZYDIS_MNEMONIC_JNB: go = !cf; break;
        case ZYDIS_MNEMONIC_JZ: go = zf; break;
        case ZYDIS_MNEMONIC_JNZ: go = !zf; break;
        case ZYDIS_MNEMONIC_JBE: go = cf || zf; break;
        case ZYDIS_MNEMONIC_JNBE: go = !cf && !zf; break;
        case ZYDIS_MNEMONIC_JS: go = sf; break;
        case ZYDIS_MNEMONIC_JNS: go = !sf; break;
        case ZYDIS_MNEMONIC_JP: go = pf; break;
        case ZYDIS_MNEMONIC_JNP: go = !pf; break;
        case ZYDIS_MNEMONIC_JL: go = sf != of; break;
        case ZYDIS_MNEMONIC_JNL: go = sf == of; break;
        case ZYDIS_MNEMONIC_JLE: go = zf || sf != of; break;
        case ZYDIS_MNEMONIC_JNLE: go = !zf && sf == of; break;
        default: jump = false; break;
        }
        if (jump) {
            at += go ? (uint32_t)op[0].imm.value.s : 0;
            if (go && at == eip) {
                return true;
            }
            continue;
        }
        if (in.mnemonic == ZYDIS_MNEMONIC_NOP || in.mnemonic == ZYDIS_MNEMONIC_PAUSE) {
            continue;
        }
        const uint32_t mask = op[0].size == 32 ? 0xFFFFFFFFu : (1u << op[0].size) - 1, sign = (mask >> 1) + 1;
        const bool load = in.mnemonic == ZYDIS_MNEMONIC_MOV || in.mnemonic == ZYDIS_MNEMONIC_MOVZX ||
                          in.mnemonic == ZYDIS_MNEMONIC_MOVSX || in.mnemonic == ZYDIS_MNEMONIC_LEA;
        const uint32_t a = load ? 0 : value(&op[0], r, read, ctx) & mask;
        const uint32_t b = in.operand_count_visible > 1 ? value(&op[1], r, read, ctx) & (load ? 0xFFFFFFFFu : mask) : 1;
        uint32_t v = 0;
        bool flags = true, store = true;
        switch (in.mnemonic) {
        case ZYDIS_MNEMONIC_MOV: case ZYDIS_MNEMONIC_MOVZX: case ZYDIS_MNEMONIC_LEA:
            v = b;
            flags = false;
            break;
        case ZYDIS_MNEMONIC_MOVSX:
            v = op[1].size == 8 ? (uint32_t)(int8_t)b : (uint32_t)(int16_t)b;
            flags = false;
            break;
        case ZYDIS_MNEMONIC_NOT:
            v = ~a;
            flags = false;
            break;
        case ZYDIS_MNEMONIC_BT:
            cf = a >> (b & (op[0].size - 1u)) & 1;
            flags = store = false;
            break;
        case ZYDIS_MNEMONIC_CMP: case ZYDIS_MNEMONIC_SUB: case ZYDIS_MNEMONIC_DEC:
            v = a - b;
            cf = in.mnemonic == ZYDIS_MNEMONIC_DEC ? cf : a < b;
            of = (a ^ b) & (a ^ v) & sign;
            store = in.mnemonic != ZYDIS_MNEMONIC_CMP;
            break;
        case ZYDIS_MNEMONIC_NEG:
            v = 0 - a;
            cf = a != 0;
            of = a == sign;
            break;
        case ZYDIS_MNEMONIC_ADD: case ZYDIS_MNEMONIC_INC:
            v = a + b;
            cf = in.mnemonic == ZYDIS_MNEMONIC_INC ? cf : (v & mask) < a;
            of = ~(a ^ b) & (a ^ v) & sign;
            break;
        case ZYDIS_MNEMONIC_AND: case ZYDIS_MNEMONIC_TEST:
            v = a & b;
            cf = of = false;
            store = in.mnemonic != ZYDIS_MNEMONIC_TEST;
            break;
        case ZYDIS_MNEMONIC_OR: case ZYDIS_MNEMONIC_XOR:
            v = in.mnemonic == ZYDIS_MNEMONIC_OR ? a | b : a ^ b;
            cf = of = false;
            break;
        default: {                                          /* SHL, SHR, SAR: a bit at a time */
            const bool left = in.mnemonic == ZYDIS_MNEMONIC_SHL, keep = in.mnemonic == ZYDIS_MNEMONIC_SAR;
            v = a;
            flags = (b & 31) != 0;
            for (unsigned i = b & 31; i; i--) {
                cf = left ? v & sign : v & 1;
                v = left ? v << 1 & mask : v >> 1 | (keep ? v & sign : 0);
            }
            of = !flags ? of : left ? ((v & sign) != 0) != cf : !keep && (a & sign);
            break;
        }
        }
        if (flags) {
            res = v & mask;
            top = sign;
        }
        if (store) {
            unsigned shift;
            uint32_t m;
            uint32_t *to = reg_in(r, op[0].reg.value, &shift, &m);
            *to = (*to & ~(m << shift)) | (v & m) << shift;
        }
    }
    return false;
}

bool nc_spin_counter(uint32_t eip, const uint32_t gpr[8], uint32_t *ea)
{
    const SpinLoop *l = &g_loops[slot(eip)];
    if (!l->used || l->eip != eip || !l->delay) {
        return false;
    }
    *ea = address(&l->mem[0], gpr);
    return true;
}

uint32_t nc_spin_passes(uint32_t eip, const uint32_t gpr[8], uint32_t count, int32_t *step)
{
    const SpinLoop *l = &g_loops[slot(eip)];
    if (!l->used || l->eip != eip || !l->delay) {
        return 0;
    }
    const uint32_t bound = l->bound_reg >= 0 ? gpr[l->bound_reg] : l->bound;
    const int64_t s = l->step;
    bool sign = false, equal = false, up = true;    /* signed; equal goes on too; goes on while below */
    *step = l->step;
    switch (l->cond) {
    case ZYDIS_MNEMONIC_JNZ:
        /* one at a time alone: it meets every value */
        return s == 1 ? bound - count : s == -1 ? count - bound : 0;
    case ZYDIS_MNEMONIC_JB: break;
    case ZYDIS_MNEMONIC_JBE: equal = true; break;
    case ZYDIS_MNEMONIC_JL: sign = true; break;
    case ZYDIS_MNEMONIC_JLE: sign = equal = true; break;
    case ZYDIS_MNEMONIC_JNBE: up = false; break;
    case ZYDIS_MNEMONIC_JNB: up = false; equal = true; break;
    case ZYDIS_MNEMONIC_JNLE: up = false; sign = true; break;
    case ZYDIS_MNEMONIC_JNL: up = false; sign = equal = true; break;
    default: return 0;
    }
    const int64_t c = sign ? (int64_t)(int32_t)count : (int64_t)count, b = sign ? (int64_t)(int32_t)bound : (int64_t)bound;
    const int64_t far = up ? b - c : c - b, by = up ? s : -s;
    int64_t n = 1;                      /* (the test comes after the count) */
    if (by < 0 ? far - by > 0 || (equal && far == by) : false) {
        return 0;                       /* it goes away from the bound */
    }
    if (by > 0 && (far > 0 || (equal && far == 0))) {
        n = equal ? far / by + 1 : (far + by - 1) / by;
    }
    const int64_t last = c + n * s;
    if (last < (sign ? INT32_MIN : 0) || last > (sign ? INT32_MAX : (int64_t)UINT32_MAX) || n > UINT32_MAX) {
        return 0;
    }
    return (uint32_t)n;
}
