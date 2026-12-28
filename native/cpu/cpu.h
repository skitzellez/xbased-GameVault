/*
 * xbased native core — the guest CPU (the x86-32 to x86-64 translator,
 * cpu/cpu_x86.cpp; or the portable interpreter, cpu/interp).
 *
 * C interface to it for the rest of the core. One CPU runs the guest;
 * privileged and system instructions come back through a system-op callback,
 * with the guest frame available through the accessors.
 */
#ifndef NATIVE_CPU_CPU_H
#define NATIVE_CPU_CPU_H

#include "native/core/nc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Same order as x86 encodings. */
enum { NC_EAX, NC_ECX, NC_EDX, NC_EBX, NC_ESP, NC_EBP, NC_ESI, NC_EDI };

/* What a system op hands back to the core (cpu_x86.cpp). */
enum NcSysOp {
    NC_SYSOP_NONE = 0,
    NC_SYSOP_IN,
    NC_SYSOP_OUT,
    NC_SYSOP_INS,
    NC_SYSOP_OUTS,
    NC_SYSOP_CLI,
    NC_SYSOP_STI,
    NC_SYSOP_HLT,
    NC_SYSOP_INT,
    NC_SYSOP_INTO,
    NC_SYSOP_INT1,
    NC_SYSOP_INT3,
    NC_SYSOP_UD2,
    NC_SYSOP_RDMSR,
    NC_SYSOP_WRMSR,
    NC_SYSOP_RDPMC,
    NC_SYSOP_WBINVD,
    NC_SYSOP_INVD,
    NC_SYSOP_INVLPG,
    NC_SYSOP_CLTS,
    NC_SYSOP_MOVCR,
    NC_SYSOP_MOVDR,
    NC_SYSOP_LGDT,
    NC_SYSOP_LIDT,
    NC_SYSOP_LLDT,
    NC_SYSOP_LTR,
    NC_SYSOP_LMSW,
    NC_SYSOP_CPUID,
    NC_SYSOP_OTHER,
    /* Not an instruction: an interrupt was requested (nc_cpu_request_interrupt);
     * EIP is the first instruction of the guest block about to run, size 0. */
    NC_SYSOP_INTERRUPT,
    /* Not an instruction: EIP is a hooked address (NcCpuConfig.hook_query)
     * about to run, size 0. To run it instead, nc_frame_bypass_hook. */
    NC_SYSOP_HOOK,
    /* A DIV / IDIV's divide error (#DE) from a back end that divides in
     * software (the host faults for it in the x86-64 translator): a zero
     * divisor, or a quotient too big for its register. EIP is the
     * instruction, size its length. */
    NC_SYSOP_DIVIDE_ZERO,
    NC_SYSOP_DIVIDE_OVERFLOW,
    /* Not an instruction: EIP begins a spin-wait (cpu/spin.h, with
     * NcCpuConfig.spin_waits), size 0. To run it, nc_frame_bypass_hook. */
    NC_SYSOP_SPIN,
};

typedef struct NcCpu NcCpu;
typedef struct NcFrame NcFrame; /* the guest register file while in a system op */

/* A guest thread's architectural CPU state while it isn't running (opaque;
 * big enough for the JIT's register file). */
typedef struct NcCpuContext {
    /* 16-aligned: the x86-64 translator's FXSAVE image is in it (aligned
     * SSE stores; a context 8 bytes off faulted) */
    _Alignas(16) uint64_t blob[256];
} NcCpuContext;

/* A context's architectural state as a savestate stores it (the JIT's own
 * layout stays private): GPRs, flags, x87 / MMX, SSE, segments. */
typedef struct NcCpuState {
    uint64_t rip;
    uint64_t gregs[16];
    uint32_t pf_raw, af_raw;
    uint8_t flags[48];
    uint64_t xmm[16][2];
    uint64_t mm[8][2];
    uint32_t mxcsr;
    uint16_t fcw;
    uint8_t ftw;
    uint16_t es_idx, cs_idx, ss_idx, ds_idx, gs_idx, fs_idx;
    uint32_t es_cached, cs_cached, ss_cached, ds_cached;
    uint64_t gs_cached, fs_cached;
} NcCpuState;

void nc_context_export(const NcCpuContext *c, NcCpuState *s);
void nc_context_import(NcCpuContext *c, const NcCpuState *s);

/* Context switches happen inside system ops: save the running thread's state
 * from the frame, load another's into it. */
void nc_frame_save(const NcFrame *f, NcCpuContext *c);
void nc_frame_load(NcFrame *f, const NcCpuContext *c);

uint32_t nc_frame_gpr(const NcFrame *f, int reg);
void nc_frame_set_gpr(NcFrame *f, int reg, uint32_t v);
uint32_t nc_frame_eip(const NcFrame *f);
void nc_frame_set_eip(NcFrame *f, uint32_t eip);
bool nc_frame_if(const NcFrame *f);
void nc_frame_set_if(NcFrame *f, bool on);

/* Called for every system op with the guest stopped at the instruction (EIP
 * is the instruction, size its length). Returns false if it can't handle it. */
typedef bool (*NcSysOpFn)(void *opaque, NcFrame *f, enum NcSysOp op, unsigned size);

typedef struct NcCpuConfig {
    uint8_t *membase;   /* host address of guest VA 0 */
    NcSysOpFn sysop;
    void *opaque;
    /* Hooked guest addresses, asked at translation time (optional). Answers
     * must stay put for translated code (nc_cpu_invalidate when they change). */
    bool (*hook_query)(void *opaque, uint32_t eip);
    /* A guest page that gets its first translated block (optional): the core
     * may watch it for stores, and invalidate it when one comes (core.c).
     * True where it doesn't any more, data beside the code written all the
     * time: a block there looks whether its code is still what it was made
     * from each time it runs, and is made again where it isn't. */
    bool (*code_page)(void *opaque, uint32_t page_va);
    uint32_t idt_base; /* what SIDT reports */
    uint16_t idt_limit;
    uint32_t gdt_base; /* what SGDT reports */
    uint16_t gdt_limit;
    bool spin_waits;   /* spin-waits leave with NC_SYSOP_SPIN each pass */
#if defined(__aarch64__)
    /* host pages over 4 KiB: per guest page, the address of its view in the
     * contiguous window when its host page isn't one block of RAM (vm.c
     * nc_vm_grp_win), 0 for the rest; NULL with 4 KiB host pages */
    const uint32_t *grp_win;
    bool grp_check_all;     /* every block made so (tests/native/cpu/a64diff.cpp -w) */
#endif
} NcCpuConfig;

#if defined(__aarch64__)
/* A guest access the host made for code at host_pc (a host page that isn't
 * one block of RAM, vm.c): the block it came from is made again with its
 * accesses through the window table once it takes them often. */
void nc_cpu_grp_slow(NcCpu *cpu, uintptr_t host_pc);
#endif

/* Creates the JIT and its one host thread state: flat segments, FS at
 * fs_base (the KPCR, shared by all guest threads). */
NcCpu *nc_cpu_create(const NcCpuConfig *cfg, uint32_t fs_base);
/* The run's end (core.c nc_core_end): everything nc_cpu_create made goes
 * (translations, the code buffer, the frame, a profile still sampling) and
 * the back end's statics are as a fresh process has them, so that the next
 * nc_cpu_create starts over. The CPU's thread has returned from nc_cpu_run
 * and nothing calls into the CPU any more (no interrupt requests, no
 * invalidations: devices and the HLE stopped). NULL: nothing. */
void nc_cpu_destroy(NcCpu *cpu);

/* A new guest thread's initial state: the JIT's reset state (EFLAGS 0x202,
 * default x87 control word and MXCSR) at eip with esp. */
void nc_context_init(NcCpu *cpu, NcCpuContext *c, uint32_t eip, uint32_t esp);
void nc_context_set_gpr(NcCpuContext *c, int reg, uint32_t v);
uint32_t nc_context_gpr(const NcCpuContext *c, int reg);
uint32_t nc_context_eip(const NcCpuContext *c);
void nc_context_set_eip(NcCpuContext *c, uint32_t eip);

/* Runs the guest from context c until it executes HLT (the core's stop stub). */
void nc_cpu_run(NcCpu *cpu, const NcCpuContext *c);

/* Drops translations of guest code in [va, va+len) (it was replaced). */
void nc_cpu_invalidate(NcCpu *cpu, uint32_t va, uint32_t len);
/* Whether the caller is the guest CPU's own host thread (the one that may
 * invalidate its translations from a fault). */
bool nc_cpu_on_own_thread(NcCpu *cpu);

/* From any host thread: the guest leaves with NC_SYSOP_INTERRUPT at the start
 * of its next block (or the next system op sees it pending). */
void nc_cpu_request_interrupt(NcCpu *cpu);
/* The guest CPU's thread: its RDTSC leaves out ticks more host counter ticks
 * (the time the emulation was paused). */
void nc_cpu_cycle_offset_add(NcCpu *cpu, uint64_t ticks);
/* The host cycle counter (CNTVCT), the ticks nc_cpu_cycle_offset_add takes. */
uint64_t nc_cpu_host_cycles(void);
/* The guest CPU's thread: its RDTSC goes at this rate from now on (Q32: 1 << 32
 * the console's own, core/irq.h nc_speed_q32). */
void nc_cpu_tsc_rate(NcCpu *cpu, uint64_t rate);
/* The guest's RDTSC count as the host's counter was at `at`, and setting it
 * (WRMSR's, a savestate's: the count goes on from there). */
uint64_t nc_cpu_guest_tsc(NcCpu *cpu, uint64_t at);
void nc_cpu_guest_tsc_set(NcCpu *cpu, uint64_t count);
/* The host counter's ticks a second. */
uint64_t nc_cpu_host_hz(void);
/* Inside a system op: the request was taken. */
void nc_frame_clear_interrupt(NcFrame *f);
/* Inside an NC_SYSOP_HOOK: the hooked instruction at EIP runs next time. */
void nc_frame_bypass_hook(NcFrame *f);
/* The frame's CS selector. */
uint16_t nc_frame_cs(const NcFrame *f);
/* The frame's flags as EFLAGS (for host code that wants them whole). */
uint32_t nc_frame_eflags(NcFrame *f);
void nc_frame_set_eflags(NcFrame *f, uint32_t eflags);
/* The frame's GPRs (x86 order, low 32 bits used) and EIP, for code that
 * moves all of them at once (the HLE hook glue). */
uint64_t *nc_frame_regs(NcFrame *f);
uint64_t *nc_frame_rip(NcFrame *f);

/* Guest EIP for a host PC inside JIT code (fault reports), or 0. */
uint32_t nc_cpu_guest_eip_at(NcCpu *cpu, uintptr_t host_pc);
/* For a sampling profiler (a signal handler on the vCPU thread; lock-free):
 * true when host_pc is in JIT code, *eip then the guest instruction it runs;
 * false in host code (the kernel, a hook, the JIT compiler), *eip the last
 * synced RIP. */
bool nc_cpu_sample_pc(NcCpu *cpu, uintptr_t host_pc, uint32_t *eip);

/* A host fault (ucontext a ucontext_t *) in translated guest code, as for an
 * exception the guest takes: the guest state at the faulting instruction is
 * written back to the frame (EIP is that instruction) and returned, or NULL
 * when the fault isn't in translated code. The frame may then be changed
 * (an exception frame pushed, EIP at a handler) and nc_cpu_fault_resume
 * makes the guest run from it when the signal handler returns. */
NcFrame *nc_cpu_fault_frame(NcCpu *cpu, void *ucontext);
void nc_cpu_fault_resume(NcCpu *cpu, void *ucontext);
#ifdef XBASED_UWP
/* the code written since it last ran executable again (core/jit_mem.h:
 * W^X on the Xbox), before a fault's handler goes back to it */
void nc_cpu_code_ready(void);
#endif
/* The faulting access was a write (the front end's exception handler noted it). */
bool nc_cpu_fault_is_write(const void *ucontext);

/* Windows (cpu_x86.cpp): the front end's exception handler notes whether
 * the access was a write before it hands the CONTEXT to the core; whether a
 * host pc is in the translator's code; the one CPU. */
void nc_cpu_fault_note_write(int write);
/* A fault's host pc (ucontext: the exception's CONTEXT). */
uintptr_t nc_cpu_context_pc(const void *ucontext);
/* The profile (XBASED_PROF) from now, for secs seconds. */
void nc_cpu_prof_start(unsigned secs);
/* Builds made with NC_CPU_DIAG (the tests' cputest; never a release): the
 * translation buffer's size, to reach its flush with a small program. */
void nc_cpu_set_code_limit(NcCpu *cpu, size_t bytes);

#ifdef __cplusplus
}
#endif

#endif
