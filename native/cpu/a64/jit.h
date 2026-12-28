/*
 * xbased native core — the AArch64 translator's insides (cpu/a64): its
 * register assignment, its private state beside the shared frame, blocks
 * and the translator's entry points.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Guest code runs with its state in host registers:
 *
 *   w19-w26  EAX..EDI          x27  the frame (the JitState before it)
 *   x28      the guest's base  x29  the x87's TOP at the block's start
 *   NZCV     CF ZF SF OF (C = CF at block boundaries; a subtraction's
 *            inverted C inside a block, known to the translator)
 *   v16-v23  XMM0-7            d8-d15  the x87 stack's slots a block uses
 *   d24-d31  MM0-7 in a block of MMX code (loaded as used)
 *   SP       the return predictions (pairs: host return, guest return)
 *
 * PF and AF are lazy: pf_res holds a result whose low byte's parity is PF,
 * pf_res ^ af_aux bit 4 is AF. A block keeps the x87 slots it touches in
 * d8-d15 (slot s relative to its entry TOP in d(8+s)) and writes them back,
 * with TOP and the tag word, at its exits. Everything else is scratch.
 */
#ifndef NATIVE_CPU_A64_JIT_H
#define NATIVE_CPU_A64_JIT_H

#include "native/cpu/cpu_common.h"
#include "native/cpu/a64/emit.h"

#include <Zydis/Zydis.h>

#include <unordered_map>
#include <vector>

namespace a64jit {

enum : unsigned {
    RG = 19,
    RS = 27,
    RM = 28,
    RTOP = 29,
    VX = 16,
    VST = 8,
    VMM = 24,
};
static inline unsigned greg(unsigned r) { return RG + (r & 7); }

/* The translator's own state, before the frame: x27 points at the frame,
 * these are at small negative offsets from it (the pair and unscaled
 * forms' reach). */
struct JitState {
    uint32_t pf_res, af_aux;    /* the lazy PF and AF */
    uint64_t nzcv;              /* NZCV as code at a block boundary leaves or finds it */
    uint64_t host_sp;           /* nc_cpu_run's stack, for the way out */
    uint64_t shadow_top;        /* the return predictions' empty stack */
    uint64_t next_code;         /* where the restore stub goes */
    uint64_t host_fpcr, guest_fpcr;
    uint32_t shadow_reset;      /* the predictions go at the next restore */
    uint32_t exit_info;         /* why the code left (EXIT_*), for the C side */
    uint64_t lr_save;           /* the in-place interpreter stub's return */
    uint64_t grp_win;           /* vm.c's window table (nc_vm_grp_win), 0 without host pages larger than 4 KiB */
    uint64_t spill[4];
    alignas(64) NcFrame f;
};

/* The exception flags guest code raised since FPSR was last cleared, as
 * MXCSR's (and the x87 status word's: the same bits) into d (t scratch):
 * FPSR's IOC, DZC, OFC, UFC, IXC are IE, ZE, OE, UE, PE. A masked underflow
 * is inexact on x86 (UE comes with PE), which ARM leaves out of IXC when it
 * flushes to zero. DE has no counterpart (ARM flags a denormal input only
 * where it flushes one). Guest code runs with FPSR cleared (load_guest), its
 * flags go into the frame's MXCSR and status word on the way to C
 * (save_guest), STMXCSR and FNSTSW add them to what they store. SSE and the
 * x87 (done in double precision) share FPSR: each shows the other's flags
 * raised in between (the C library's status reads both anyway; FNCLEX and
 * LDMXCSR go through C, which clears them). */
static inline void fpsr_flags(a64::Asm &a, unsigned d, unsigned t)
{
    a.mrs_fpsr(d);
    a.logici(false, 0, t, d, 0x1E);
    a.logici(false, 0, d, d, 0x1);
    a.orr(d, d, t, false, a64::LSL, 1);
    a.logici(false, 0, t, d, 0x10);
    a.orr(d, d, t, false, a64::LSL, 1);
}

static inline JitState *js_of(NcFrame *f)
{
    return (JitState *)((uint8_t *)f - offsetof(JitState, f));
}

#define JS_OFF(field) ((int32_t)offsetof(JitState, field) - (int32_t)offsetof(JitState, f))
enum : int32_t {
    JS_PF = JS_OFF(pf_res),
    JS_NZCV = JS_OFF(nzcv),
    JS_HOST_SP = JS_OFF(host_sp),
    JS_SHADOW_TOP = JS_OFF(shadow_top),
    JS_NEXT = JS_OFF(next_code),
    JS_HOST_FPCR = JS_OFF(host_fpcr),
    JS_GUEST_FPCR = JS_OFF(guest_fpcr),
    JS_SHADOW_RESET = JS_OFF(shadow_reset),
    JS_EXIT = JS_OFF(exit_info),
    JS_SPILL = JS_OFF(spill),
    JS_LR = JS_OFF(lr_save),
    JS_GRP_WIN = JS_OFF(grp_win),
};
enum {
    F_GREGS = offsetof(NcFrame, gregs),
    F_RIP = offsetof(NcFrame, rip),
    F_EFLAGS = offsetof(NcFrame, eflags),
    F_POLL = offsetof(NcFrame, poll),
    F_SYSOP = offsetof(NcFrame, sysop_info),
    F_ST = offsetof(NcFrame, st),
    F_FCW = offsetof(NcFrame, fcw),
    F_FSW = offsetof(NcFrame, fsw),
    F_TOP = offsetof(NcFrame, top),
    F_FTW = offsetof(NcFrame, ftw),
    F_MMX = offsetof(NcFrame, mmx),
    F_MXCSR = offsetof(NcFrame, mxcsr),
    F_XMM = offsetof(NcFrame, xmm),
    F_CYCLE_OFFSET = offsetof(NcFrame, cycle_offset),
    F_TSC_RATIO = offsetof(NcFrame, tsc_ratio),
};
static_assert(JS_PF >= -256, "the private state within the unscaled forms' reach");
static_assert(offsetof(JitState, af_aux) == offsetof(JitState, pf_res) + 4, "pf_res, af_aux are a pair");

/* Why generated code left for the C side (exit_info). */
/* EXIT_STALE(_BYPASS): the block's guest code isn't what it was made from
 * (Translator::self_check). EXIT_REFCW_BYPASS: a bypass translation (a hook skipped once) made for
 * another x87 precision. EXIT_UNMMX(_BYPASS): an x87 block found registers
 * holding MMX values (a state loaded, FRSTOR): made x87 values first. */
enum { EXIT_NONE, EXIT_INTERP, EXIT_REFCW, EXIT_REFCW_BYPASS, EXIT_UNMMX, EXIT_UNMMX_BYPASS, EXIT_STALE, EXIT_STALE_BYPASS };

/* The x87 cache's state at a point: TOP's change since the block's start,
 * the slots in d8-d15 (relative to the entry TOP) and which changed, the
 * tag word's bits set and cleared (relative slots). In a block of MMX code
 * (mmx): the MMX registers in d24-d31 and which changed (loaded, dirty),
 * the x87 state an MMX instruction leaves (TOP 0, all valid; EMMS: none). */
struct X87State {
    int8_t delta = 0;
    uint8_t loaded = 0, dirty = 0;
    uint8_t tag_set = 0, tag_clr = 0;
    uint8_t pushed = 0;     /* slots this block pushed (a pop of one changes nothing at the exit) */
    bool used = false;
    bool mmx = false, emms = false;
    bool operator==(const X87State &o) const
    {
        return delta == o.delta && loaded == o.loaded && dirty == o.dirty && tag_set == o.tag_set &&
               tag_clr == o.tag_clr && pushed == o.pushed && used == o.used && mmx == o.mmx && emms == o.emms;
    }
};

/* A host instruction in a block that may fault as a guest access. */
struct FaultPoint {
    uint32_t host_off;      /* from the block's code */
    uint32_t eip;           /* its guest instruction */
    uint8_t inv;            /* C is CF inverted there */
    uint8_t pad;
    uint16_t x87;           /* its x87 state's index in the block's list */
};

struct InsnMap {
    uint32_t host_off;
    uint32_t eip;
};

struct Exit {
    uint32_t *site;         /* the branch to patch */
    uint32_t *stub;         /* its unchained target: the dispatcher with the guest address */
    uint32_t target;
    uint32_t *tramp;        /* a B.cond's B to targets out of its reach, or nullptr */
};

struct Block {
    uint32_t eip = 0, end = 0;
    uint32_t *code = nullptr, *code_end = nullptr;
    uint32_t *entry = nullptr;      /* where it's run from: code, or the look at its guest code first (self_check) */
    bool bypass = false, dead = false, probe = false;
    bool checked = false;   /* made with its accesses through the window table (grp_checked) */
    uint16_t slow = 0;      /* its accesses the host made for it (nc_cpu_grp_slow) */
    bool variant = false;   /* made for another x87 precision or rounding than the eip's first block */
    uint16_t fcw_pc = 0;    /* the x87 precision and rounding it was made for (FCW & 0xF00, blocks with x87 arithmetic) */
    uint32_t *pc_fail = nullptr;    /* the branch taken for another precision */
    Block *next_variant = nullptr;
    std::vector<uint32_t> extra_pages;  /* pages of the code after it whose flags it relies on */
    std::vector<InsnMap> map;
    std::vector<FaultPoint> faults;
    std::vector<X87State> x87;
    std::vector<Exit> exits;
};

struct L1Entry {
    uint64_t eip;
    uint32_t *code;
};
constexpr unsigned L1_BITS = 16;
constexpr unsigned L1_SIZE = 1u << L1_BITS;

/* The stubs generated code jumps to (jit.cpp). */
struct Stubs {
    uint32_t *enter, *restore, *exit, *sysop, *lookup, *dispatch, *interp, *hlt, *ret_miss, *interrupt;
    uint32_t *interp_here;  /* BL: one instruction by the interpreter, back into the block (w0 0) */
    uint32_t *resume;       /* the frame's EIP through the dispatcher */
};

/* Translates the block at eip (translate.cpp); nullptr when the code buffer is full. */
Block *translate_block(NcCpu *cpu, uint32_t eip, bool bypass);

/* The block at eip made with its accesses through the window table (jit.cpp) */
bool grp_checked(NcCpu *cpu, uint32_t eip);

/* Whether the blocks on guest page p look at their own code each time they
 * run (jit.cpp; NcCpuConfig code_page, asked for the page's first one) */
bool page_checked(NcCpu *cpu, uint32_t p);

/* What translate.cpp needs from the runtime (jit.cpp). */
struct Runtime {
    const Stubs *stubs;
    const NcCpuConfig *cfg;
    uint32_t fs_base;
    JitState *js;
    uint32_t *code_p, *code_end;
    ZydisDecoder *dec;
    bool afp;               /* FEAT_AFP: FPCR.AH, FIZ, NEP */
    bool flagm, flagm2;     /* FEAT_FlagM (CFINV, RMIF), FEAT_FlagM2 (AXFLAG) */
    bool frint;             /* FEAT_FRINTTS (FRINT32/64) */
    unsigned diag;          /* DIAG_* (builds with NC_CPU_DIAG) */
    unsigned max_insns;
};

/* diagnostics: what the translator leaves to the interpreter */
enum { DIAG_INTERP = 1, DIAG_NO_FP = 2, DIAG_NO_SSE = 4, DIAG_NO_X87 = 8, DIAG_DUMP = 16, DIAG_INTERP_EXIT = 32 };
Runtime runtime_of(NcCpu *cpu);
void runtime_commit(NcCpu *cpu, uint32_t *code_p);

/* Whether guest memory at [va, va+n) can be read by the translator. */
bool guest_readable(uint32_t va, uint32_t n);

} // namespace a64jit

#endif
