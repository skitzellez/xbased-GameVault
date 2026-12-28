/*
 * xbased native core — the guest CPU (cpu.h) on AArch64 hosts: a dynamic
 * translator from the title's x86-32 code to A64 (cpu/a64), with the
 * portable interpreter (cpu/interp) for what it doesn't translate.
 *
 * Copyright (C) 2026 Daniel Martin <dmanlfc@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The guest's 4 GiB live at host address 0 (core/vm.c): a guest address,
 * zero-extended, is a host one. Translated blocks run on the guest's state
 * in host registers (jit.h) and leave through a few stubs: to the
 * dispatcher (a table of guest addresses' blocks), to the C side for a
 * block not made yet, a system op or an instruction the interpreter runs.
 * Direct jumps between blocks are chained. A guest CALL keeps the host's
 * return address and the guest's on SP, so its RET is a host RET the
 * processor predicts when the guest returns where it was called from.
 *
 * Every block starts with a look at the frame's poll word (an interrupt
 * request from another thread sets it) and leaves for NC_SYSOP_INTERRUPT
 * when it is set.
 */
#include "native/cpu/a64/jit.h"
#include "native/cpu/interp/interp.h"
#include "native/core/devenv.h"
#include "native/core/fault_a64.h"
#include "native/cpu/rcp_p3.h"
#include "native/cpu/rsqrt_p3.h"
#include "native/cpu/spin.h"

#ifdef _WIN32
#include <windows.h>
#endif
#include <dlfcn.h>
#include <signal.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/sysctl.h>
#elif !defined(_WIN32)
#include <sys/auxv.h>
#endif
#include <time.h>
#include <sys/mman.h>
#ifndef _WIN32
#include <sys/uio.h>
#endif
#include <errno.h>
#include <unistd.h>
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifndef HWCAP_FLAGM
#define HWCAP_FLAGM (1ul << 27)
#endif
#ifndef HWCAP2_FLAGM2
#define HWCAP2_FLAGM2 (1ul << 7)
#endif
#ifndef HWCAP2_FRINT
#define HWCAP2_FRINT (1ul << 8)
#endif
#ifndef HWCAP2_AFP
#define HWCAP2_AFP (1ul << 20)
#endif

using namespace a64;
using namespace a64jit;

namespace a64jit {
uint64_t translate_dep_end();
void translate_reset();
}

#define L1_BYTES   (L1_SIZE * sizeof(L1Entry))
#define STUB_BYTES (64u << 10)
#define CODE_BYTES ((128u << 20) - STUB_BYTES)
#define SHADOW_BYTES (16u << 20)

struct NcCpu {
    NcCpuConfig cfg {};
    uint32_t fs_base = 0;
    JitState *js = nullptr;
    NcInterp *interp = nullptr;     /* the fallback for what isn't translated */
    uint8_t *region = nullptr;
    size_t region_len = 0;
    L1Entry *l1 = nullptr;
    uint32_t *stub_base = nullptr, *code_begin = nullptr, *code_p = nullptr, *code_end = nullptr;
    Stubs st {};
    uint32_t *s_resume = nullptr;
    uint8_t *shadow_map = nullptr;
    size_t shadow_map_len = 0;
    std::unordered_map<uint32_t, Block *> blocks;     /* by guest eip (not bypass) */
    std::unordered_map<uint32_t, Block *> bypass;
    std::unordered_map<uint32_t, std::vector<Block *>> pages;
    std::vector<uint64_t> page_bits = std::vector<uint64_t>(1u << 14);
    std::vector<uint64_t> check_bits = std::vector<uint64_t>(1u << 14); /* ... whose blocks look at their code (code_page) */
    std::unordered_map<uint32_t, std::vector<std::pair<Block *, unsigned>>> incoming;
    std::vector<Block *> by_host;                      /* in code order */
    std::unordered_set<uint32_t> checked;              /* eips made with the window table (grp_checked) */
    pthread_t thread {};
    bool has_thread = false;
    bool afp = false, flagm = false, flagm2 = false, frint = false;
    unsigned diag = 0, max_insns = 256;
    uint64_t translated = 0, flushes = 0;
    uint64_t killed = 0, refcw = 0, probes = 0;  /* statistics */
    uint64_t interps = 0, interps_here = 0, sysops = 0, lookups = 0;
    ZydisDecoder dec {};
};

/* the run's CPU (nc_cpu_create to nc_cpu_destroy), for the profile's start */
static NcCpu *g_cpu;
/* nc_cpu_grp_slow's lines: each run logs its first 8 */
static unsigned g_slow_logged;
static inline void prof_poll(NcCpu *cpu);
static inline void prof_exit(uint32_t eip, unsigned kind);

/* ------------------------------------------------------ the runtime */

namespace a64jit {

Runtime runtime_of(NcCpu *cpu)
{
    return {&cpu->st, &cpu->cfg, cpu->fs_base, cpu->js, cpu->code_p, cpu->code_end, &cpu->dec, cpu->afp, cpu->flagm, cpu->flagm2, cpu->frint, cpu->diag, cpu->max_insns};
}

void runtime_commit(NcCpu *cpu, uint32_t *code_p)
{
    cpu->code_p = code_p;
}

/* The last page found mapped: good for one translation (the guest may unmap it). */
static thread_local uint64_t g_ok_page = UINT64_MAX;
/* Host address of guest address 0 (NcCpuConfig.membase; one guest a process). */
static uint8_t *g_membase;

/* Whether the host may read p. mincore() answers for PROT_NONE pages too
 * (the guest's unmapped ones are those), and wants the host's page size:
 * the kernel's own read of a byte tells. */
static bool host_readable(const void *p)
{
#if defined(_WIN32)
    unsigned char c;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), p, &c, 1, &got) && got == 1;
#else
#if defined(__linux__)
    unsigned char c;
    struct iovec l = {&c, 1}, r = {(void *)p, 1};
    if (process_vm_readv(getpid(), &l, 1, &r, 1, 0) == 1) {
        return true;
    }
    if (errno == EFAULT) {
        return false;
    }
#elif defined(__APPLE__)
    unsigned char c;
    mach_vm_size_t got = 0;
    return mach_vm_read_overwrite(mach_task_self(), (mach_vm_address_t)(uintptr_t)p, 1,
                                  (mach_vm_address_t)(uintptr_t)&c, &got) == KERN_SUCCESS && got == 1;
#endif
    /* (no process_vm_readv: whether the page is mapped at all) */
    const uintptr_t pg = (uintptr_t)sysconf(_SC_PAGESIZE);
#if defined(__APPLE__)
    char v;
#else
    unsigned char v;
#endif
    return mincore((void *)((uintptr_t)p & ~(pg - 1)), pg, &v) == 0;
#endif
}

bool guest_readable(uint32_t va, uint32_t n)
{
    for (uint64_t p = va & ~0xFFFu; p < (uint64_t)va + n; p += 0x1000) {
        if (p == g_ok_page) {
            continue;
        }
        if (p > 0xFFFFFFFFull || !host_readable(g_membase + p)) {
            return false;
        }
        g_ok_page = p;
    }
    return true;
}

} // namespace a64jit

/* ---------------------------------------------------------- the flags */

/* The lazy flags generated code left (NZCV, pf_res, af_aux) into eflags. */
static void sync_in(JitState *js)
{
    NcFrame *f = &js->f;
    const uint64_t n = js->nzcv;
    uint32_t fl = 0;
    fl |= (n >> 29 & 1) ? NC_FL_CF : 0;
    fl |= (n >> 30 & 1) ? NC_FL_ZF : 0;
    fl |= (n >> 31 & 1) ? NC_FL_SF : 0;
    fl |= (n >> 28 & 1) ? NC_FL_OF : 0;
    fl |= nc_parity(js->pf_res);
    fl |= (js->pf_res ^ js->af_aux) & NC_FL_AF;
    f->eflags = (f->eflags & ~NC_FL_ARITH) | fl;
    f->cc_op = NC_CC_EFLAGS;
}

/* FPCR for the guest's MXCSR: its rounding and flush to zero; with
 * FEAT_AFP x86's NaN, min/max and denormal input handling (AH, FIZ) and
 * scalar operations that keep a vector's other lanes (NEP). */
static uint64_t fpcr_of(const NcCpu *cpu, uint32_t mxcsr)
{
    static const uint64_t rmode[4] = {0, 2, 1, 3};
    uint64_t v = rmode[(mxcsr >> 13) & 3] << 22;
    if (mxcsr & 0x8000) {
        v |= 1ull << 24;
    }
    if (cpu->afp) {
        v |= 1ull << 1 | 1ull << 2;
        if (mxcsr & 0x40) {
            v |= 1ull << 0;
        }
    }
    return v;
}

/* eflags into what generated code keeps (NZCV, pf_res, af_aux), FPCR. */
static void sync_out(NcCpu *cpu, JitState *js)
{
    NcFrame *f = &js->f;
    nc_cc_materialize(f);
    const uint32_t e = f->eflags;
    js->nzcv = (uint64_t)((e & NC_FL_CF) ? 1u << 29 : 0) | ((e & NC_FL_ZF) ? 1u << 30 : 0) |
               ((e & NC_FL_SF) ? 1u << 31 : 0) | ((e & NC_FL_OF) ? 1u << 28 : 0);
    js->pf_res = (e & NC_FL_PF) ? 0 : 1;
    js->af_aux = js->pf_res ^ (e & NC_FL_AF);
    js->guest_fpcr = fpcr_of(cpu, f->mxcsr);
}

/* -------------------------------------------------------- the L1 table */

static void l1_set(NcCpu *cpu, uint32_t eip, uint32_t *code)
{
    L1Entry &e = cpu->l1[eip & (L1_SIZE - 1)];
    e.eip = eip;
    e.code = code;
}

static void l1_drop(NcCpu *cpu, uint32_t eip)
{
    L1Entry &e = cpu->l1[eip & (L1_SIZE - 1)];
    if (e.eip == eip) {
        e.eip = UINT64_MAX;
        e.code = cpu->st.lookup;
    }
}

static void l1_clear(NcCpu *cpu)
{
    for (unsigned i = 0; i < L1_SIZE; i++) {
        cpu->l1[i].eip = UINT64_MAX;
        cpu->l1[i].code = cpu->st.lookup;
    }
}

/* ----------------------------------------------------------- the blocks */

#if defined(__APPLE__)
/* macOS gives code memory (MAP_JIT) to each thread either writable or
 * runnable: writable while one of these lives on the thread. The CPU's
 * thread leaves its blocks' code through C (the lookup, the system ops), so
 * it never runs code while writing it. A fault scope left by longjmp (a
 * guest page gone under the translator) skips the destructor: nc_cpu_run
 * puts it back (jit_runnable). */
static thread_local int g_jit_writes;
struct JitWritable {
    JitWritable()
    {
        if (!g_jit_writes++) {
            pthread_jit_write_protect_np(0);
        }
    }
    ~JitWritable()
    {
        if (!--g_jit_writes) {
            pthread_jit_write_protect_np(1);
        }
    }
};

static void jit_runnable()
{
    if (g_jit_writes) {
        g_jit_writes = 0;
        pthread_jit_write_protect_np(1);
    }
}
#else
struct [[maybe_unused]] JitWritable {};

static void jit_runnable() {}
#endif

static void repatch(uint32_t *site, const void *target)
{
    JitWritable w;
    Asm::patch(site, target);
    __builtin___clear_cache((char *)site, (char *)(site + 1));
}

/* an exit chained to code: a B.cond through its trampoline when out of its reach */
static void chain(const Exit &e, const void *code)
{
    JitWritable w;
    if (!e.tramp || Asm::bcond_reaches(e.site, code)) {
        repatch(e.site, code);
    } else {
        repatch(e.tramp, code);
        repatch(e.site, e.tramp);
    }
}

static void free_all_blocks(NcCpu *cpu)
{
    for (Block *b : cpu->by_host) {
        delete b;
    }
    cpu->by_host.clear();
    cpu->blocks.clear();
    cpu->bypass.clear();
    cpu->pages.clear();
    std::fill(cpu->page_bits.begin(), cpu->page_bits.end(), 0);
    std::fill(cpu->check_bits.begin(), cpu->check_bits.end(), 0);
    cpu->incoming.clear();
}

/* Everything translated goes (the code buffer is full): only from the C
 * side, between blocks. */
static void flush_all(NcCpu *cpu)
{
    JitWritable w;
    free_all_blocks(cpu);
    l1_clear(cpu);
    cpu->code_p = cpu->code_begin;
    cpu->js->shadow_reset = 1; /* the return predictions point into what went */
    cpu->flushes++;
    nc_log("xbased-native", "cpu: translation buffer flushed (%llu so far)", (unsigned long long)cpu->flushes);
}

static void link_block(NcCpu *cpu, Block *b)
{
    for (unsigned i = 0; i < b->exits.size(); i++) {
        Exit &e = b->exits[i];
        auto it = cpu->blocks.find(e.target);
        if (it != cpu->blocks.end() && !it->second->dead) {
            chain(e, it->second->entry);
        }
        cpu->incoming[e.target].push_back({b, i});
    }
    if (b->bypass || b->variant) {
        return;
    }
    auto in = cpu->incoming.find(b->eip);
    if (in != cpu->incoming.end()) {
        size_t live = 0; /* (dead ones' sites go: code that keeps changing would leave more each time) */
        for (auto &site : in->second) {
            if (!site.first->dead) {
                chain(site.first->exits[site.second], b->entry);
                in->second[live++] = site;
            }
        }
        in->second.resize(live);
    }
}

/* A block unlinked (its code was replaced): it isn't freed, as it may be
 * running (an invalidation from a fault in it) or a return predicted into
 * it may come back; its exits go through the dispatcher from now on. */
static void kill_block(NcCpu *cpu, Block *b)
{
    if (b->dead) {
        return;
    }
    b->dead = true;
    cpu->killed++;
    for (Exit &e : b->exits) {
        repatch(e.site, e.stub);
    }
    if (b->variant) {
        return;
    }
    if (b->bypass) {
        cpu->bypass.erase(b->eip);
        return;
    }
    cpu->blocks.erase(b->eip);
    l1_drop(cpu, b->eip);
    auto in = cpu->incoming.find(b->eip);
    if (in != cpu->incoming.end()) {
        for (auto &site : in->second) {
            if (!site.first->dead) {
                Exit &e = site.first->exits[site.second];
                repatch(e.site, e.stub);
            }
        }
    }
}

static Block *translate(NcCpu *cpu, uint32_t eip, bool bypass, bool variant = false)
{
    JitWritable w;
    g_ok_page = UINT64_MAX;
    Block *b = translate_block(cpu, eip, bypass);
    if (!b) {
        flush_all(cpu);
        g_ok_page = UINT64_MAX;
        b = translate_block(cpu, eip, bypass);
        if (!b) {
            nc_log("xbased-native", "cpu: no translation for the block at %08x", eip);
            abort();
        }
    }
    const uint64_t dep_end = translate_dep_end();
#ifdef NC_CPU_DIAG
    if (cpu->diag & DIAG_DUMP) {
        /* the block's code as words, for a disassembler */
        fprintf(stderr, "a64-block %08x %p:", eip, (void *)b->code);
        for (uint32_t *w = b->code; w < b->code_end; w++) {
            fprintf(stderr, " %08x", *w);
        }
        fputc('\n', stderr);
    }
#endif
    __builtin___clear_cache((char *)b->code, (char *)b->code_end);
    cpu->by_host.push_back(b);
    if (b->probe) {
        cpu->probes++;
        b->dead = true; /* made again each time it is reached, until the page is there */
    } else {
        auto on_page = [cpu, b](uint32_t p) {
            auto &list = cpu->pages[p];
            if (!list.empty() && list.back() == b) {
                return;
            }
            list.push_back(b);
        };
        for (uint64_t p = eip >> 12; p <= ((dep_end - 1) >> 12) && p <= 0xFFFFFu; p++) {
            on_page((uint32_t)p);
        }
        for (uint32_t p : b->extra_pages) {
            if (p < (eip >> 12) || p > ((dep_end - 1) >> 12)) {
                on_page(p);
            }
        }
        if (variant) {
            b->variant = true;
        } else if (bypass) {
            cpu->bypass[eip] = b;
        } else {
            cpu->blocks[eip] = b;
            l1_set(cpu, eip, b->entry);
        }
    }
    link_block(cpu, b);
    if (++cpu->translated % 20000 == 0) {
        nc_log("xbased-native", "cpu: %llu blocks translated (%llu dropped, %llu for another x87 precision, %llu probes), "
               "%.1f MiB of code", (unsigned long long)cpu->translated, (unsigned long long)cpu->killed,
               (unsigned long long)cpu->refcw, (unsigned long long)cpu->probes,
               (double)((cpu->code_p - cpu->code_begin) * 4) / (1 << 20));
    }
    return b;
}

static uint32_t *code_for(NcCpu *cpu, uint32_t eip)
{
    const L1Entry &e = cpu->l1[eip & (L1_SIZE - 1)];
    if (e.eip == eip) {
        return e.code;
    }
    auto it = cpu->blocks.find(eip);
    if (it != cpu->blocks.end()) {
        l1_set(cpu, eip, it->second->entry);
        return it->second->entry;
    }
    return translate(cpu, eip, false)->entry;
}

/* Where the frame goes next: its EIP's translation, or the bypass one. */
static uint32_t *next_for(NcCpu *cpu, NcFrame *f)
{
    const uint32_t eip = (uint32_t)f->rip;
    if (f->hook_bypass && f->hook_bypass == eip) {
        f->hook_bypass = 0;
        auto it = cpu->bypass.find(eip);
        return it != cpu->bypass.end() ? it->second->entry : translate(cpu, eip, true)->entry;
    }
    return code_for(cpu, eip);
}

/* -------------------------------------------- the C side of the stubs */

extern "C" int nc_a64_sysop(NcFrame *frame)
{
    JitState *js = js_of(frame);
    NcCpu *cpu = js->f.cpu;
    NcFrame *f = &js->f;
    sync_in(js);
    const uint32_t info = f->sysop_info;
    f->sysop_info = 0;
    const auto op = (enum NcSysOp)(info & 0xFF);
    const unsigned size = (info >> 8) & 0xFF;
    if (op == NC_SYSOP_INTERRUPT) {
        /* an exchange: a later acquire load (LDAPR) may pass a plain store,
         * and a device's poll = 1 would be lost behind the old lines */
        (void)__atomic_exchange_n(&f->poll, 0u, __ATOMIC_ACQ_REL);
    }
    cpu->sysops++;
    prof_exit((uint32_t)f->rip, op);
    prof_poll(cpu);
    if (!cpu->cfg.sysop(cpu->cfg.opaque, f, op, size)) {
        nc_log("xbased-native", "cpu: unhandled system op %d at %08x", (int)op, (uint32_t)f->rip);
        abort();
    }
    js->next_code = (uint64_t)(uintptr_t)next_for(cpu, f);
    sync_out(cpu, js);
    return 1;
}

extern "C" int nc_a64_interp(NcFrame *frame)
{
    JitState *js = js_of(frame);
    NcCpu *cpu = js->f.cpu;
    NcFrame *f = &js->f;
    cpu->interps++;
    prof_exit((uint32_t)js->f.rip, 0xFF);
    sync_in(js);
    if (nc_interp_step(cpu->interp, f) == NC_INTERP_HALT) {
        return 0;
    }
    js->next_code = (uint64_t)(uintptr_t)next_for(cpu, f);
    sync_out(cpu, js);
    return 1;
}

/* RCPSS/RCPPS, RSQRTSS/RSQRTPS: n lanes in place, by the Pentium III's tables */
extern "C" void nc_a64_rcp_lanes(uint32_t *v, unsigned n, unsigned rsqrt)
{
    for (unsigned i = 0; i < n; i++) {
        v[i] = rsqrt ? nc_rsqrt_model(v[i]) : nc_rcp_model(v[i]);
    }
}

/* One instruction (w0's) the translator left to the interpreter, from the
 * middle of a block, which goes on after it (0) unless the instruction went
 * elsewhere: a system op, a jump (1: to the frame's EIP through the
 * dispatcher, as nothing may be translated here, under a block that runs),
 * HLT (2). */
extern "C" int nc_a64_interp_here(NcFrame *frame, uint32_t next)
{
    JitState *js = js_of(frame);
    NcCpu *cpu = frame->cpu;
    cpu->interps++;
    cpu->interps_here++;
    prof_exit((uint32_t)frame->rip, 0xFF);
    sync_in(js);
    const enum NcInterpStatus st = nc_interp_step(cpu->interp, frame);
    if (st == NC_INTERP_HALT) {
        return 2;
    }
    sync_out(cpu, js);
    if (st == NC_INTERP_NEXT && (uint32_t)frame->rip == next) {
        return 0;
    }
    js->next_code = (uint64_t)(uintptr_t)cpu->st.resume;
    return 1;
}

extern "C" void nc_a64_lookup(NcFrame *frame)
{
    JitState *js = js_of(frame);
    NcCpu *cpu = js->f.cpu;
    NcFrame *f = &js->f;
    cpu->lookups++;
    prof_poll(cpu);
    if (js->exit_info == EXIT_UNMMX || js->exit_info == EXIT_UNMMX_BYPASS) {
        /* registers an x87 block reads that hold MMX values: as the x87
         * reads them (exponent and sign all ones: -inf or a NaN) */
        const bool bypass = js->exit_info == EXIT_UNMMX_BYPASS;
        js->exit_info = EXIT_NONE;
        for (unsigned i = 0; i < 8; i++) {
            if (f->mmx & (1u << i)) {
                uint8_t p[10];
                memcpy(p, &f->st[i].m, 8);
                p[8] = p[9] = 0xFF;
                f->st[i].f = nc_f80_to_double(p);
            }
        }
        f->mmx = 0;
        if (bypass) {
            f->hook_bypass = (uint32_t)f->rip;
        }
        js->next_code = (uint64_t)(uintptr_t)next_for(cpu, f);
        return;
    }
    if (js->exit_info == EXIT_STALE || js->exit_info == EXIT_STALE_BYPASS) {
        /* the block's guest code isn't what it was made from: made again */
        const bool bypass = js->exit_info == EXIT_STALE_BYPASS;
        js->exit_info = EXIT_NONE;
        const uint32_t eip = (uint32_t)f->rip;
        auto &made = bypass ? cpu->bypass : cpu->blocks;
        auto it = made.find(eip);
        for (Block *b = it != made.end() ? it->second : nullptr; b; b = b->next_variant) {
            kill_block(cpu, b);
        }
        if (bypass) {
            f->hook_bypass = eip;
        }
        js->next_code = (uint64_t)(uintptr_t)next_for(cpu, f);
        return;
    }
    if (js->exit_info == EXIT_REFCW_BYPASS) {
        /* the hook skipped once, in code made for another precision: made
         * again (the eip's own block is the hook's, which would fire again) */
        js->exit_info = EXIT_NONE;
        cpu->refcw++;
        const uint32_t eip = (uint32_t)f->rip;
        auto it = cpu->bypass.find(eip);
        if (it != cpu->bypass.end()) {
            kill_block(cpu, it->second);
        }
        f->hook_bypass = eip;
        js->next_code = (uint64_t)(uintptr_t)next_for(cpu, f);
        return;
    }
    if (js->exit_info == EXIT_REFCW) {
        /* the block was made for another x87 precision or rounding: one for this one,
         * at the end of the block's chain of variants */
        js->exit_info = EXIT_NONE;
        cpu->refcw++;
        const uint32_t eip = (uint32_t)f->rip;
        auto it = cpu->blocks.find(eip);
        if (it != cpu->blocks.end()) {
            const uint16_t pc = f->fcw & 0xF00;
            Block *last = it->second;
            for (Block *v = last; v; v = v->next_variant) {
                if (!v->dead && v->fcw_pc == pc) {
                    js->next_code = (uint64_t)(uintptr_t)v->code;
                    return;
                }
                last = v;
            }
            const uint64_t flushes = cpu->flushes;
            Block *nv = translate(cpu, eip, false, true);
            if (cpu->flushes != flushes) {
                /* everything went: it is the eip's block now */
                nv->variant = false;
                cpu->blocks[eip] = nv;
                l1_set(cpu, eip, nv->entry);
            } else if (last->pc_fail) {
                repatch(last->pc_fail, nv->code);
                last->next_variant = nv;
            }
            js->next_code = (uint64_t)(uintptr_t)nv->code;
            return;
        }
    }
    js->next_code = (uint64_t)(uintptr_t)next_for(cpu, f);
}

/* --------------------------------------------------------- the stubs */

/* The guest's registers into the frame on the way to C, the host's FPCR. */
static void save_guest(Asm &a)
{
    for (unsigned i = 0; i < 8; i += 2) {
        a.stp(RG + i, RG + i + 1, RS, F_GREGS + 8 * i, true);
    }
    a.mrs_nzcv(16);
    a.str(16, RS, JS_NZCV, true);
    for (unsigned i = 0; i < 8; i += 2) {
        a.fldstp(2, false, VX + i, VX + i + 1, RS, F_XMM + 16 * i);
    }
    fpsr_flags(a, 16, 17);
    a.ldr(17, RS, F_MXCSR);
    a.orr(17, 17, 16);
    a.str(17, RS, F_MXCSR);
    a.ldrh(17, RS, F_FSW);
    a.orr(17, 17, 16);
    a.strh(17, RS, F_FSW);
    a.ldr(16, RS, JS_HOST_FPCR, true);
    a.msr_fpcr(16);
}

static void load_guest(Asm &a)
{
    for (unsigned i = 0; i < 8; i++) {
        a.ldr(RG + i, RS, F_GREGS + 8 * i);
    }
    for (unsigned i = 0; i < 8; i += 2) {
        a.fldstp(2, true, VX + i, VX + i + 1, RS, F_XMM + 16 * i);
    }
    a.ldr(16, RS, JS_GUEST_FPCR, true);
    a.msr_fpcr(16);
    a.msr_fpsr(ZR);
    a.ldr(16, RS, JS_NZCV, true);
    a.msr_nzcv(16);
}

/* SP grown into the predictions' lower half: emptied, for C's stack */
static void stack_room(Asm &a)
{
    a.mov_sp(16, SP);
    uint32_t *ok = a.p;
    a.tbnz(16, 23, a.p);
    a.ldr(16, RS, JS_SHADOW_TOP, true);
    a.mov_sp(SP, 16);
    Asm::patch(ok, a.p);
}

static void call_c(Asm &a, const void *fn)
{
    a.mov(0, RS, true);
    a.addr(16, fn);
    a.blr(16);
}

static void align64(Asm &a)
{
    while ((uintptr_t)a.p & 63) {
        a.brk(0);
    }
}

static bool build_stubs(NcCpu *cpu)
{
    JitWritable w;
    Asm a(cpu->stub_base, cpu->stub_base + STUB_BYTES / 4);
    Stubs &s = cpu->st;

    /* the forward ones first as placeholders: their addresses are needed */
    align64(a);
    s.exit = a.p;
    a.ldr(16, RS, JS_HOST_SP, true);
    a.mov_sp(SP, 16);
    for (int i = 6; i >= 0; i -= 2) {
        a.fldstp(1, true, VST + i, VST + i + 1, SP, 16, 1);
    }
    for (int i = 8; i >= 0; i -= 2) {
        a.ldp(19 + i, 20 + i, SP, 16, true, 1);
    }
    a.ldp(29, 30, SP, 16, true, 1);
    a.ret();

    /* restore: the frame into the registers, then next_code */
    align64(a);
    s.restore = a.p;
    {
        a.ldr(16, RS, JS_SHADOW_RESET);
        uint32_t *keep = a.p;
        a.cbz(16, a.p);
        a.str(ZR, RS, JS_SHADOW_RESET);
        a.ldr(16, RS, JS_SHADOW_TOP, true);
        a.mov_sp(SP, 16);
        Asm::patch(keep, a.p);
    }
    load_guest(a);
    a.ldr(16, RS, JS_NEXT, true);
    a.br(16);

    /* enter(frame): from nc_cpu_run */
    align64(a);
    s.enter = a.p;
    a.stp(29, 30, SP, -16, true, 3);
    for (int i = 0; i <= 8; i += 2) {
        a.stp(19 + i, 20 + i, SP, -16, true, 3);
    }
    for (int i = 0; i <= 6; i += 2) {
        a.fldstp(1, false, VST + i, VST + i + 1, SP, -16, 3);
    }
    a.mov(RS, 0, true);
    a.mov_sp(16, SP);
    a.str(16, RS, JS_HOST_SP, true);
    a.mrs_fpcr(16);
    a.str(16, RS, JS_HOST_FPCR, true);
    a.movi(RM, (uint64_t)(uintptr_t)cpu->cfg.membase, true);
    a.ldr(16, RS, JS_SHADOW_TOP, true);
    a.mov_sp(SP, 16);
    a.b(s.restore);

    /* lookup: w0 the guest address of a block not in the table */
    align64(a);
    s.lookup = a.p;
    a.str(0, RS, F_RIP, true);
    save_guest(a);
    stack_room(a);
    call_c(a, (const void *)nc_a64_lookup);
    a.b(s.restore);

    /* dispatch: w0 the guest address, flags live */
    align64(a);
    s.dispatch = a.p;
    a.addr(16, cpu->l1);
    a.ubfiz(17, 0, 4, L1_BITS, true);
    a.add(16, 16, 17, true);
    a.ldp(17, 16, 16, 0);
    a.sub(17, 17, 0, true);
    a.cbnz(17, s.lookup, true);
    a.br(16);

    /* ret_miss: a return not to where the prediction says: they all go */
    align64(a);
    s.ret_miss = a.p;
    a.ldr(16, RS, JS_SHADOW_TOP, true);
    a.mov_sp(SP, 16);
    a.b(s.dispatch);

    /* hlt: w0 the HLT's address; out of nc_cpu_run */
    align64(a);
    s.hlt = a.p;
    a.str(0, RS, F_RIP, true);
    save_guest(a);
    a.b(s.exit);

    /* sysop: w0 the instruction, w1 op | size << 8 */
    align64(a);
    s.sysop = a.p;
    a.str(0, RS, F_RIP, true);
    a.str(1, RS, F_SYSOP);
    save_guest(a);
    stack_room(a);
    call_c(a, (const void *)nc_a64_sysop);
    a.cbz(0, s.exit);
    a.b(s.restore);

    /* interrupt: w0 the block's address */
    align64(a);
    s.interrupt = a.p;
    a.movz(1, NC_SYSOP_INTERRUPT);
    a.b(s.sysop);

    /* interp: w0 the instruction to run in the interpreter */
    align64(a);
    s.interp = a.p;
    a.str(0, RS, F_RIP, true);
    save_guest(a);
    stack_room(a);
    call_c(a, (const void *)nc_a64_interp);
    a.cbz(0, s.exit);
    a.b(s.restore);

    /* resume: the frame's EIP (a fault's handler changed it) */
    align64(a);
    cpu->s_resume = s.resume = a.p;
    a.ldr(16, RS, JS_GUEST_FPCR, true);  /* (a fault in an x87 operation made for its own rounding) */
    a.msr_fpcr(16);
    a.ldr(0, RS, F_RIP);
    a.b(s.dispatch);

    /* interp_here (BL): w0 the instruction, w1 the next one; w0 back 0
     * (the guest's registers reloaded, x87 cache to load again), 1, 2 */
    align64(a);
    s.interp_here = a.p;
    a.str(LR, RS, JS_LR, true);
    a.str(0, RS, F_RIP, true);
    save_guest(a);
    stack_room(a);
    call_c(a, (const void *)nc_a64_interp_here);
    load_guest(a);
    a.ldr(LR, RS, JS_LR, true);
    a.ret();

    __builtin___clear_cache((char *)cpu->stub_base, (char *)a.p);
    if (a.failed) {
        nc_log("xbased-native", "cpu: the stubs don't assemble");
        return false;
    }
    return true;
}

/* --------------------------------------------------- host pc to guest */

static Block *block_at_host(NcCpu *cpu, uintptr_t pc)
{
    if (pc < (uintptr_t)cpu->code_begin || pc >= (uintptr_t)cpu->code_p) {
        return nullptr;
    }
    auto it = std::upper_bound(cpu->by_host.begin(), cpu->by_host.end(), pc,
                               [](uintptr_t v, const Block *b) { return v < (uintptr_t)b->code; });
    if (it == cpu->by_host.begin()) {
        return nullptr;
    }
    Block *b = *(it - 1);
    return pc < (uintptr_t)b->code_end ? b : nullptr;
}

static const InsnMap *insn_at(const Block *b, uintptr_t pc)
{
    const uint32_t off = (uint32_t)(pc - (uintptr_t)b->code);
    const InsnMap *best = nullptr;
    for (const InsnMap &m : b->map) {
        if (m.host_off <= off) {
            best = &m;
        } else {
            break;
        }
    }
    return best;
}

/* ------------------------------------------------------------ profile */

/* A sampling profile of the vCPU thread (nc_cpu_prof_start; XBASED_A64_PROF
 * = <start s>,<seconds> in builds with NC_CPU_DIAG): a timer thread signals
 * it at about 4 kHz, the handler keeps the host PC and whether the guest was
 * idle or in a system op (Windows, without signals: the timer thread stops it
 * and looks); the vCPU thread itself sorts the samples out (its blocks are
 * its own) at its next C entry after the window. */
extern "C" volatile int g_nc_idle_waiting;
extern "C" volatile int g_nc_in_sysop;

#if defined(__APPLE__)
#define PROF_SIG SIGUSR2    /* (no real-time signals on Darwin) */
#elif !defined(_WIN32)
#define PROF_SIG (SIGRTMIN + 3)
#endif
#define PROF_MAX (1u << 20)
enum { PROF_IDLE = 1, PROF_SYSOP = 2 };

static uintptr_t *g_prof_pc;
static uint8_t *g_prof_state;
static volatile uint32_t g_prof_n;
static volatile int g_prof_phase;   /* 1 sampling, 2 done: report */
static uint64_t g_prof_counts[4];   /* the CPU's interpreted instructions, system ops, lookups at the start */
/* while sampling: interpreted instructions and system ops by guest EIP (op << 32 | eip) */
static std::unordered_map<uint64_t, unsigned> *g_prof_exits;

static inline void prof_exit(uint32_t eip, unsigned kind)
{
    if (g_prof_phase == 1 && g_prof_exits) {
        (*g_prof_exits)[(uint64_t)kind << 32 | eip]++;
    }
}
static unsigned g_prof_secs;
/* The timer thread signals the vCPU's: it is joined before that thread
 * ends (nc_cpu_run's return), and after that none starts this run
 * (g_prof_stop, which nc_cpu_destroy clears for the next). g_prof_mu: its
 * start (any thread) against that and against g_cpu going. */
static pthread_mutex_t g_prof_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_prof_thread;
static bool g_prof_joinable;
static volatile int g_prof_stop;

static void prof_sample(uintptr_t pc)
{
    const uint32_t n = g_prof_n;
    if (g_prof_phase != 1 || n >= PROF_MAX) {
        return;
    }
    g_prof_pc[n] = pc;
    g_prof_state[n] = (uint8_t)((g_nc_idle_waiting ? PROF_IDLE : 0) | (g_nc_in_sysop ? PROF_SYSOP : 0));
    g_prof_n = n + 1;
}

#ifdef _WIN32
static void prof_look(pthread_t t)
{
    const HANDLE th = (HANDLE)pthread_gethandle(t);
    if (SuspendThread(th) == (DWORD)-1) {
        return;
    }
    CONTEXT c;
    memset(&c, 0, sizeof(c));
    c.ContextFlags = CONTEXT_CONTROL;
    if (GetThreadContext(th, &c)) {
        prof_sample((uintptr_t)c.Pc);
    }
    ResumeThread(th);
}
#else
static void prof_signal(int sig, siginfo_t *si, void *uc)
{
    (void)sig;
    (void)si;
    prof_sample((uintptr_t)nc_a64_mc(uc)->pc);
}
#endif

struct ProfArgs {
    NcCpu *cpu;
    pthread_t target;
    unsigned start_s, secs;
};

static void *prof_thread(void *arg)
{
    ProfArgs pa = *(ProfArgs *)arg;
    delete (ProfArgs *)arg;
    /* (the wait to its start cut short when the guest stops) */
    for (unsigned ms = 0; ms < pa.start_s * 1000u && !g_prof_stop; ms += 50) {
        const struct timespec slice = {0, 50000000};
        nanosleep(&slice, nullptr);
    }
    if (g_prof_stop) {
        return nullptr;
    }
    g_prof_secs = pa.secs;
    g_prof_n = 0;
    g_prof_counts[0] = pa.cpu->interps;
    g_prof_counts[1] = pa.cpu->sysops;
    g_prof_counts[2] = pa.cpu->lookups;
    g_prof_counts[3] = pa.cpu->interps_here;
    g_prof_phase = 1;
    nc_log("xbased-prof", "sampling the vCPU thread for %u s", pa.secs);
    const uint64_t samples = (uint64_t)pa.secs * 4000;
    for (uint64_t i = 0; i < samples && g_prof_n < PROF_MAX && !g_prof_stop; i++) {
#ifdef _WIN32
        prof_look(pa.target);
#else
        pthread_kill(pa.target, PROF_SIG);
#endif
        const struct timespec gap = {0, 250000};
        nanosleep(&gap, nullptr);
    }
    g_prof_phase = 2;
    return nullptr;
}

/* (g_prof_mu held) */
static void prof_begin_locked(NcCpu *cpu, unsigned start_s, unsigned secs)
{
    if (g_prof_pc || !secs || g_prof_stop) {
        return;
    }
    g_prof_pc = new uintptr_t[PROF_MAX];
    g_prof_exits = new std::unordered_map<uint64_t, unsigned>();
    g_prof_state = new uint8_t[PROF_MAX];
#ifndef _WIN32
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = prof_signal;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(PROF_SIG, &sa, nullptr);
#endif
    if (pthread_create(&g_prof_thread, nullptr, prof_thread, new ProfArgs {cpu, cpu->thread, start_s, secs}) == 0) {
        g_prof_joinable = true;
    }
}

#ifdef NC_CPU_DIAG
static void prof_begin(NcCpu *cpu, unsigned start_s, unsigned secs)
{
    pthread_mutex_lock(&g_prof_mu);
    prof_begin_locked(cpu, start_s, secs);
    pthread_mutex_unlock(&g_prof_mu);
}
#endif

/* The profile's thread stopped and joined; none starts after it until
 * nc_cpu_destroy. */
static void prof_end()
{
    pthread_mutex_lock(&g_prof_mu);
    g_prof_stop = 1;
    const bool join = g_prof_joinable;
    g_prof_joinable = false;
    pthread_mutex_unlock(&g_prof_mu);
    if (join) {
        pthread_join(g_prof_thread, nullptr);
    }
}

static void prof_report(NcCpu *cpu)
{
    g_prof_phase = 0;
    const uint32_t n = g_prof_n;
    if (!n) {
        return;
    }
    Dl_info info {};
    dladdr((void *)prof_report, &info);
    const uintptr_t exe = (uintptr_t)info.dli_fbase;
    unsigned idle = 0, jit = 0, stubs = 0, host = 0, sysop = 0, other = 0;
    std::map<uint32_t, unsigned> blocks, insns, exe_off;
    std::map<std::string, unsigned> mods;
    for (uint32_t i = 0; i < n; i++) {
        const uintptr_t pc = g_prof_pc[i];
        sysop += (g_prof_state[i] & PROF_SYSOP) != 0;
        if (g_prof_state[i] & PROF_IDLE) {
            idle++;
            continue;
        }
        if (Block *b = block_at_host(cpu, pc)) {
            jit++;
            blocks[b->eip]++;
            if (const InsnMap *m = insn_at(b, pc)) {
                insns[m->eip]++;
            }
        } else if (pc >= (uintptr_t)cpu->stub_base && pc < (uintptr_t)cpu->code_begin) {
            stubs++;
        } else {
            Dl_info d {};
            if (dladdr((void *)pc, &d) && d.dli_fbase == info.dli_fbase) {
                host++;
                exe_off[(uint32_t)((pc - exe) & ~0xFull)]++;
            } else {
                other++;
                const char *name = d.dli_fname ? strrchr(d.dli_fname, '/') : nullptr;
                mods[name ? name + 1 : d.dli_fname ? d.dli_fname : "?"]++;
            }
        }
    }
    auto pct = [n](unsigned v) { return 100.0 * v / n; };
    nc_log("xbased-prof", "%u samples in %u s: idle %.1f%%; translated code %.1f%%, stubs %.1f%%, xbased %.1f%%, "
           "other modules %.1f%% (in system ops %.1f%%)", n, g_prof_secs, pct(idle), pct(jit), pct(stubs), pct(host),
           pct(other), pct(sysop));
    auto top = [&](auto &m, const char *what, unsigned max) {
        std::vector<std::pair<unsigned, typename std::decay_t<decltype(m)>::key_type>> v;
        for (auto &e : m) {
            v.push_back({e.second, e.first});
        }
        std::sort(v.begin(), v.end(), [](const auto &x, const auto &y) { return x.first > y.first; });
        for (unsigned i = 0; i < v.size() && i < max; i++) {
            if constexpr (std::is_same_v<std::decay_t<decltype(v[i].second)>, std::string>) {
                nc_log("xbased-prof", "  %s %s %.1f%%", what, v[i].second.c_str(), pct(v[i].first));
            } else {
                nc_log("xbased-prof", "  %s %x %.1f%%", what, (unsigned)v[i].second, pct(v[i].first));
            }
        }
    };
    nc_log("xbased-prof", "a second: %.0f instructions interpreted (%.0f in place), %.0f system ops, %.0f dispatcher misses",
           (double)(cpu->interps - g_prof_counts[0]) / g_prof_secs,
           (double)(cpu->interps_here - g_prof_counts[3]) / g_prof_secs, (double)(cpu->sysops - g_prof_counts[1]) / g_prof_secs,
           (double)(cpu->lookups - g_prof_counts[2]) / g_prof_secs);
    {
        std::vector<std::pair<unsigned, uint64_t>> v;
        for (auto &e : *g_prof_exits) {
            v.push_back({e.second, e.first});
        }
        std::sort(v.begin(), v.end(), [](const auto &x, const auto &y) { return x.first > y.first; });
        for (unsigned i = 0; i < v.size() && i < 16; i++) {
            const unsigned kind = (unsigned)(v[i].second >> 32);
            nc_log("xbased-prof", "  %s %u at %08x: %.0f a second", kind == 0xFF ? "interpreted" : "system op", kind == 0xFF ? 0 : kind,
                   (uint32_t)v[i].second, (double)v[i].first / g_prof_secs);
        }
    }
    top(mods, "module", 8);
    top(exe_off, "xbased+", 30);
    top(blocks, "guest block", 20);
    std::vector<std::pair<unsigned, uint32_t>> hot;
    for (auto &e : insns) {
        hot.push_back({e.second, e.first});
    }
    std::sort(hot.begin(), hot.end(), [](const auto &x, const auto &y) { return x.first > y.first; });
    ZydisFormatter fmt;
    ZydisFormatterInit(&fmt, ZYDIS_FORMATTER_STYLE_INTEL);
    for (unsigned i = 0; i < hot.size() && i < 40; i++) {
        const uint32_t at = hot[i].second;
        char txt[96] = "?";
        ZydisDecodedInstruction in;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        if (guest_readable(at, 16) &&
            ZYAN_SUCCESS(ZydisDecoderDecodeFull(&cpu->dec, cpu->cfg.membase + at, 16, &in, ops))) {
            ZydisFormatterFormatInstruction(&fmt, &in, ops, in.operand_count_visible, txt, sizeof(txt), at, nullptr);
        }
        nc_log("xbased-prof", "  insn %08x %.1f%%  %s", at, pct(hot[i].first), txt);
    }
    nc_log("xbased-prof", "translated %llu blocks, %llu flushes, %.1f MiB of code", (unsigned long long)cpu->translated,
           (unsigned long long)cpu->flushes, (double)((cpu->code_p - cpu->code_begin) * 4) / (1 << 20));
}

static inline void prof_poll(NcCpu *cpu)
{
    if (g_prof_phase == 2) {
        prof_report(cpu);
    }
}

/* ---------------------------------------------------------------- API */

extern "C" NcFrame *nc_cpu_frame(NcCpu *cpu)
{
    return &cpu->js->f;
}

extern "C" NcCpu *nc_cpu_create(const NcCpuConfig *cfg, uint32_t fs_base)
{
    auto *cpu = new NcCpu();
    cpu->cfg = *cfg;
    g_membase = cfg->membase;
    cpu->fs_base = fs_base;
    /* what beyond ARMv8.0 the translator may use (each has another way without) */
#if defined(__APPLE__)
    const auto feat = [](const char *name) {
        int v = 0;
        size_t n = sizeof(v);
        return sysctlbyname(name, &v, &n, nullptr, 0) == 0 && v;
    };
    cpu->afp = feat("hw.optional.arm.FEAT_AFP");
    cpu->flagm = feat("hw.optional.arm.FEAT_FlagM");
    cpu->flagm2 = feat("hw.optional.arm.FEAT_FlagM2");
    cpu->frint = feat("hw.optional.arm.FEAT_FRINTTS");
#elif defined(_WIN32)
    /* Windows keeps the ID registers in the registry, by their encoding:
     * ID_AA64ISAR0_EL1's TS (1 FlagM, 2 FlagM2), ID_AA64ISAR1_EL1's FRINTTS.
     * FEAT_AFP is left alone: it is FPCR bits, and nothing says that Windows
     * keeps them for a thread through an exception. */
    const auto id_reg = [](const char *name) {
        uint64_t v = 0;
        DWORD n = sizeof(v);
        return RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", name,
                            RRF_RT_REG_QWORD, nullptr, &v, &n) == ERROR_SUCCESS ? v : 0;
    };
    const unsigned ts = (unsigned)(id_reg("CP 4030") >> 52) & 15;
    cpu->flagm = ts >= 1;
    cpu->flagm2 = ts >= 2;
    cpu->frint = ((id_reg("CP 4031") >> 32) & 15) != 0;
#else
    const unsigned long hw = getauxval(AT_HWCAP), hw2 = getauxval(AT_HWCAP2);
    cpu->afp = (hw2 & HWCAP2_AFP) != 0;
    cpu->flagm = (hw & HWCAP_FLAGM) != 0;
    cpu->flagm2 = (hw2 & HWCAP2_FLAGM2) != 0;
    cpu->frint = (hw2 & HWCAP2_FRINT) != 0;
#endif
#ifdef NC_CPU_DIAG
    /* XBASED_A64_FEAT=-afp,-flagm,-flagm2,-frint: the code for cores without them */
    if (const char *e = nc_devenv("XBASED_A64_FEAT")) {
        char list[128];
        snprintf(list, sizeof(list), "%s", e);
        for (char *save = nullptr, *t = strtok_r(list, ",", &save); t; t = strtok_r(nullptr, ",", &save)) {
            cpu->afp &= strcmp(t, "-afp") != 0;
            cpu->flagm &= strcmp(t, "-flagm") != 0;
            cpu->flagm2 &= strcmp(t, "-flagm2") != 0;
            cpu->frint &= strcmp(t, "-frint") != 0;
        }
    }
#endif
    ZydisDecoderInit(&cpu->dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    /* F3 0F BC and F3 0F BD as the Pentium III runs them: BSF and BSR, the
     * prefix ignored (compilers write TZCNT's encoding for a count of
     * trailing zeros, nxdk's homebrew among them) */
    ZydisDecoderEnableMode(&cpu->dec, ZYDIS_DECODER_MODE_TZCNT, ZYAN_FALSE);
    ZydisDecoderEnableMode(&cpu->dec, ZYDIS_DECODER_MODE_LZCNT, ZYAN_FALSE);
    cpu->interp = nc_interp_create(cfg);
    if (!cpu->interp) {
        nc_cpu_destroy(cpu);
        return nullptr;
    }

#if defined(__APPLE__)
    /* code (MAP_JIT: JitWritable), the L1 table apart as plain data */
    cpu->region_len = STUB_BYTES + CODE_BYTES;
    void *r = mmap(nullptr, cpu->region_len, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT,
                   -1, 0);
    void *l1m = mmap(nullptr, L1_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    cpu->l1 = l1m != MAP_FAILED ? (L1Entry *)l1m : nullptr;
#else
    cpu->region_len = L1_BYTES + STUB_BYTES + CODE_BYTES;
    void *r = mmap(nullptr, cpu->region_len, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    /* the return predictions' stack: 16 MiB aligned to its size (its
     * lower half's bit tells generated code it has grown too deep) */
    cpu->shadow_map_len = 2 * SHADOW_BYTES;
    void *sm = mmap(nullptr, cpu->shadow_map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                    -1, 0);
    cpu->region = r != MAP_FAILED ? (uint8_t *)r : nullptr;
    cpu->shadow_map = sm != MAP_FAILED ? (uint8_t *)sm : nullptr;
#if defined(__APPLE__)
    if (!cpu->l1) {
        r = MAP_FAILED;
    }
#endif
    if (r == MAP_FAILED || sm == MAP_FAILED) {
        nc_log("xbased-native", "cpu: no translation buffer");
        nc_cpu_destroy(cpu);
        return nullptr;
    }
#if defined(__APPLE__)
    cpu->stub_base = (uint32_t *)cpu->region;
    cpu->code_begin = cpu->code_p = (uint32_t *)(cpu->region + STUB_BYTES);
#else
    cpu->l1 = (L1Entry *)cpu->region;
    cpu->stub_base = (uint32_t *)(cpu->region + L1_BYTES);
    cpu->code_begin = cpu->code_p = (uint32_t *)(cpu->region + L1_BYTES + STUB_BYTES);
#endif
    cpu->code_end = (uint32_t *)(cpu->region + cpu->region_len);

    void *jsm = nullptr;
    if (posix_memalign(&jsm, 64, sizeof(JitState))) {
        nc_cpu_destroy(cpu);
        return nullptr;
    }
    auto *js = new (jsm) JitState();
    memset(js, 0, sizeof(*js));
    cpu->js = js;
    js->grp_win = (uint64_t)(uintptr_t)cfg->grp_win;
    NcFrame *f = &js->f;
    f->cpu = cpu;
    f->vif = 1;
    f->eflags = 0x202;
    f->cc_op = NC_CC_EFLAGS;
    f->fs_base = fs_base;
    f->tsc_ratio = nc_tsc_ratio_q32();
    f->cycle_offset = nc_cpu_host_cycles();
    nc_fpu_reset(f);
    f->mxcsr = 0x1F80;

    const uintptr_t sbase = ((uintptr_t)sm + SHADOW_BYTES - 1) & ~(uintptr_t)(SHADOW_BYTES - 1);
    js->shadow_top = sbase + SHADOW_BYTES - 64;

    if (!build_stubs(cpu)) {
        nc_cpu_destroy(cpu);
        return nullptr;
    }
    /* the empty predictions' sentinel: no guest return matches it */
    uint64_t *sent = (uint64_t *)(uintptr_t)js->shadow_top;
    sent[0] = (uint64_t)(uintptr_t)cpu->st.ret_miss;
    sent[1] = UINT64_MAX;
    l1_clear(cpu);
    pthread_mutex_lock(&g_prof_mu);
    g_cpu = cpu;
    pthread_mutex_unlock(&g_prof_mu);
    nc_log("xbased-native", "cpu: AArch64 translator (%sAFP, %sFlagM, %sFlagM2, %sFRINTTS), counter %.1f MHz, KPCR at %08x",
           cpu->afp ? "" : "no ", cpu->flagm ? "" : "no ", cpu->flagm2 ? "" : "no ", cpu->frint ? "" : "no ",
           733.333 * 4294967296.0 / (double)f->tsc_ratio, fs_base);
    return cpu;
}

extern "C" void nc_cpu_destroy(NcCpu *cpu)
{
    if (!cpu) {
        return;
    }
    pthread_mutex_lock(&g_prof_mu);
    if (g_cpu == cpu) {
        g_cpu = nullptr;
    }
    pthread_mutex_unlock(&g_prof_mu);
    prof_end();     /* (nc_cpu_run's return ended it already; a CPU that never ran has none) */
    free_all_blocks(cpu);
    nc_interp_destroy(cpu->interp);
#ifdef _WIN32
    _aligned_free(cpu->js);
#else
    free(cpu->js);  /* (posix_memalign's; a plain struct) */
#endif
    /* the code buffer, its table and the predictions' stack go with the
     * run: the next run's are new ones, as a fresh process has them */
    if (cpu->region) {
        munmap(cpu->region, cpu->region_len);
    }
#if defined(__APPLE__)
    if (cpu->l1) {
        munmap(cpu->l1, L1_BYTES);
    }
#endif
    if (cpu->shadow_map) {
        munmap(cpu->shadow_map, cpu->shadow_map_len);
    }
    delete cpu;
    nc_spin_reset();
    translate_reset();
    g_membase = nullptr;
    g_slow_logged = 0;
    /* the profile's samples and counts, for a profile of the next run */
    delete[] g_prof_pc;
    delete[] g_prof_state;
    delete g_prof_exits;
    g_prof_pc = nullptr;
    g_prof_state = nullptr;
    g_prof_exits = nullptr;
    g_prof_n = 0;
    g_prof_phase = 0;
    memset(g_prof_counts, 0, sizeof(g_prof_counts));
    g_prof_secs = 0;
    g_prof_stop = 0;
}

#ifdef _WIN32
/* While translated code runs SP is in the predictions' stack, and the C
 * functions it calls run there too. Windows knows a thread's stack by three
 * words of its TEB, which a fiber's switch changes as this does: a system
 * library's __chkstk touches every page from the limit down to a big frame,
 * and an exception's unwinding stops at both ends. */
class TebStack {
    uint64_t *base, *limit, *alloc;
    uint64_t old[3];

public:
    TebStack(uintptr_t lo, uintptr_t hi)
    {
        uint8_t *teb;
        __asm__("mov %0, x18" : "=r"(teb));
        base = (uint64_t *)(teb + 0x08);
        limit = (uint64_t *)(teb + 0x10);
        alloc = (uint64_t *)(teb + 0x1478);
        old[0] = *base;
        old[1] = *limit;
        old[2] = *alloc;
        *base = hi;
        *limit = lo;
        *alloc = lo;
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    ~TebStack()
    {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        *base = old[0];
        *limit = old[1];
        *alloc = old[2];
    }
};
#endif

extern "C" void nc_cpu_run(NcCpu *cpu, const NcCpuContext *c)
{
    jit_runnable();
    JitState *js = cpu->js;
    NcFrame *f = &js->f;
    cpu->thread = pthread_self();
    cpu->has_thread = true;
#ifdef NC_CPU_DIAG
    unsigned ps = 0, pn = 0;
    if (const char *pe = nc_devenv("XBASED_A64_PROF")) {
        if (sscanf(pe, "%u,%u", &ps, &pn) == 2) {
            prof_begin(cpu, ps, pn);
        }
    }
#endif
    nc_frame_load(f, c);
    js->next_code = (uint64_t)(uintptr_t)next_for(cpu, f);
    sync_out(cpu, js);
    {
#ifdef _WIN32
        const TebStack stack((uintptr_t)js->shadow_top & ~(uintptr_t)(SHADOW_BYTES - 1),
                             ((uintptr_t)js->shadow_top | (SHADOW_BYTES - 1)) + 1);
#endif
        reinterpret_cast<void (*)(NcFrame *)>(cpu->st.enter)(&js->f);
    }
    sync_in(js);
    /* (the profile signals this thread: it ends before the thread does) */
    prof_end();
}

extern "C" void nc_cpu_invalidate(NcCpu *cpu, uint32_t va, uint32_t len)
{
    if (!len) {
        return;
    }
    nc_interp_invalidate(cpu->interp, va, len);
    const uint32_t first = va >> 12;
    const uint32_t last = (uint32_t)std::min<uint64_t>(((uint64_t)va + len - 1) >> 12, 0xFFFFFu);
    for (uint32_t w = first >> 6; w <= (last >> 6); w++) {
        uint64_t bits = cpu->page_bits[w];
        if (w == (first >> 6)) {
            bits &= ~0ull << (first & 63);
        }
        if (w == (last >> 6)) {
            bits &= ~0ull >> (63 - (last & 63));
        }
        while (bits) {
            const unsigned bit = (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1;
            cpu->page_bits[w] &= ~(1ull << bit);
            cpu->check_bits[w] &= ~(1ull << bit);
            auto it = cpu->pages.find((w << 6) | bit);
            if (it == cpu->pages.end()) {
                continue;
            }
            for (Block *b : it->second) {
                kill_block(cpu, b);
            }
            cpu->pages.erase(it);
        }
    }
}

namespace a64jit {

bool grp_checked(NcCpu *cpu, uint32_t eip)
{
    return cpu->js->grp_win && (cpu->cfg.grp_check_all || cpu->checked.count(eip));
}

bool page_checked(NcCpu *cpu, uint32_t p)
{
    const uint64_t bit = 1ull << (p & 63);
    if (!(cpu->page_bits[p >> 6] & bit)) {
        cpu->page_bits[p >> 6] |= bit;
        if (cpu->cfg.code_page && cpu->cfg.code_page(cpu->cfg.opaque, p << 12)) {
            cpu->check_bits[p >> 6] |= bit;
        }
    }
    return (cpu->check_bits[p >> 6] & bit) != 0;
}

} // namespace a64jit

/* A block whose accesses the host makes often (a state saved with 4 KiB
 * host pages left the guest pages it uses in host pages that aren't one
 * block of RAM: their pages the title or a device holds by address can't
 * move) is made again with them through the window table: a few
 * instructions each instead of a fault. Its kill from the fault in it (it
 * isn't freed: it runs on to its end). */
extern "C" void nc_cpu_grp_slow(NcCpu *cpu, uintptr_t host_pc)
{
    if (!cpu || !cpu->js->grp_win || !nc_cpu_on_own_thread(cpu)) {
        return;
    }
    Block *b = block_at_host(cpu, host_pc);
    if (!b || b->dead || b->checked || ++b->slow < 64) {
        return;
    }
    cpu->checked.insert(b->eip);
    if (g_slow_logged++ < 8) {
        nc_log("xbased-native", "cpu: the block at %08x made again with its accesses through the window "
               "(the host made 64; first 8 logged)", b->eip);
    }
    kill_block(cpu, b);
}

extern "C" bool nc_cpu_on_own_thread(NcCpu *cpu)
{
    return cpu && cpu->has_thread && pthread_equal(pthread_self(), cpu->thread);
}

extern "C" uint32_t nc_cpu_guest_eip_at(NcCpu *cpu, uintptr_t host_pc)
{
    if (!cpu) {
        return 0;
    }
    Block *b = block_at_host(cpu, host_pc);
    const InsnMap *m = b ? insn_at(b, host_pc) : nullptr;
    return m ? m->eip : (uint32_t)cpu->js->f.rip;
}

extern "C" bool nc_cpu_sample_pc(NcCpu *cpu, uintptr_t host_pc, uint32_t *eip)
{
    if (!cpu) {
        *eip = 0;
        return false;
    }
    Block *b = block_at_host(cpu, host_pc);
    const InsnMap *m = b ? insn_at(b, host_pc) : nullptr;
    *eip = m ? m->eip : (uint32_t)cpu->js->f.rip;
    return m != nullptr;
}

extern "C" NcFrame *nc_cpu_fault_frame(NcCpu *cpu, void *ucontext)
{
    if (!nc_cpu_on_own_thread(cpu)) {
        return nullptr;
    }
    ucontext_t *uc = static_cast<ucontext_t *>(ucontext);
    NcA64Mc *mc = nc_a64_mc(uc);
    const uintptr_t pc = mc->pc;
    JitState *js = cpu->js;
    NcFrame *f = &js->f;
    if (nc_imem_owns(pc)) {
        return f; /* the interpreter's access: the frame is at the instruction */
    }
    Block *b = block_at_host(cpu, pc);
    if (!b) {
        return nullptr;
    }
    const uint32_t off = (uint32_t)(pc - (uintptr_t)b->code);
    auto fp = std::lower_bound(b->faults.begin(), b->faults.end(), off,
                               [](const FaultPoint &p, uint32_t v) { return p.host_off < v; });
    if (fp == b->faults.end() || fp->host_off != off) {
        return nullptr;
    }
    const __uint128_t *fpc = nc_a64_vregs(uc);
    if (!fpc) {
        return nullptr;
    }
    for (unsigned i = 0; i < 8; i++) {
        f->gregs[i] = (uint32_t)mc->regs[RG + i];
    }
    f->rip = fp->eip;
    uint64_t nzcv = nc_a64_pstate(uc) & 0xF0000000u;
    if (fp->inv) {
        nzcv ^= 1u << 29;
    }
    js->nzcv = nzcv;
    sync_in(js);
    for (unsigned i = 0; i < 8; i++) {
        memcpy(f->xmm[i], &fpc[VX + i], 16);
    }
    const X87State &x = b->x87[fp->x87];
    if (x.mmx) {
        for (unsigned i = 0; i < 8; i++) {
            if (x.dirty & (1u << i)) {
                memcpy(&f->st[i].m, &fpc[VMM + i], 8);
            }
        }
        f->top = 0;
        f->ftw = x.emms ? 0 : 0xFF;
        f->mmx |= x.dirty;
    } else if (x.used) {
        const unsigned top = f->top & 7;
        auto rot = [top](uint8_t m) { return (uint8_t)((m << top) | (m >> ((8 - top) & 7))); };
        for (unsigned rel = 0; rel < 8; rel++) {
            if (x.dirty & (1u << rel)) {
                const unsigned phys = (top + rel) & 7;
                memcpy(&f->st[phys].m, &fpc[VST + rel], 8);
            }
        }
        f->ftw = (uint8_t)((f->ftw & ~rot(x.tag_clr)) | rot(x.tag_set));
        f->mmx &= (uint8_t)~rot(x.dirty);
        f->top = (uint8_t)((top + (unsigned)x.delta) & 7);
    }
    return f;
}

extern "C" void nc_cpu_fault_resume(NcCpu *cpu, void *ucontext)
{
    NcA64Mc *mc = nc_a64_mc(ucontext);
    JitState *js = cpu->js;
    sync_out(cpu, js);
    jit_runnable();
    js->next_code = (uint64_t)(uintptr_t)cpu->s_resume;
    mc->pc = (uintptr_t)cpu->st.restore;
    mc->sp = js->shadow_top;
    mc->regs[RS] = (uintptr_t)&js->f;
    mc->regs[RM] = (uintptr_t)cpu->cfg.membase;
}

extern "C" void nc_cpu_prof_start(unsigned secs)
{
    /* (g_prof_mu: g_cpu kept till the thread is made, against nc_cpu_destroy) */
    pthread_mutex_lock(&g_prof_mu);
    if (g_cpu && g_cpu->has_thread) {
        prof_begin_locked(g_cpu, 0, secs);
    }
    pthread_mutex_unlock(&g_prof_mu);
}

extern "C" void nc_cpu_set_code_limit(NcCpu *cpu, size_t bytes)
{
    if (bytes >= (128u << 10) && bytes <= CODE_BYTES) {
        cpu->code_end = cpu->code_begin + bytes / 4;
        if (cpu->code_p > cpu->code_end) {
            flush_all(cpu);
        }
    }
}
