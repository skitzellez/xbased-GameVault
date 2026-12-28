/*
 * xbased native core — threads and the scheduler.
 *
 * Every guest thread runs on the core's one JIT thread. A thread that isn't
 * running keeps its CPU state in NcThread.ctx; switching happens inside a
 * system op (a kernel call) by saving the frame and loading another context.
 * Like the Xbox's one CPU, only one guest thread runs at a time; the highest
 * priority ready thread runs, round-robin within a priority.
 *
 * Guest layouts (nxdk xboxkrnl.h, CC0; 32-bit):
 *   KTHREAD (0x110): Header 0x00 (Type, Size 0x02, SignalState 0x04, WaitListHead 0x08),
 *     MutantListHead 0x10, StackBase 0x1C, StackLimit 0x20, KernelStack 0x24, TlsData 0x28,
 *     State 0x2C, NpxState 0x30, Priority 0x32, ApcState.ApcListHead[2] 0x34, ApcState.Process 0x44,
 *     Quantum 0x6C, BasePriority 0x70, ThreadListEntry 0x104
 *   KPROCESS (0x1C): ReadyListHead 0x00, ThreadListHead 0x08, StackCount 0x10,
 *     ThreadQuantum 0x14 (XSetProcessQuantumLength: ms * 3), BasePriority 0x18
 *   ETHREAD (0x140): Tcb 0x00, ExitStatus 0x120, UniqueThread 0x12C, StartAddress 0x130
 *   KPCR: NT_TIB (ExceptionList 0x00, StackBase 0x04, StackLimit 0x08),
 *     PRCB at 0x28 starting with CurrentThread
 */
#include <stdlib.h>
#include "native/core/devenv.h"
#include "native/kernel/kernel.h"

#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define KT_TYPE          0x00
#define KT_SIZE          0x02
#define KT_SIGNAL_STATE  0x04
#define KT_WAIT_LIST     0x08
#define KT_MUTANT_LIST   0x10
#define KT_STACK_BASE    0x1C
#define KT_STACK_LIMIT   0x20
#define KT_KERNEL_STACK  0x24
#define KT_TLS_DATA      0x28
#define KT_STATE         0x2C
#define KT_NPX_STATE     0x30
#define KT_PRIORITY      0x32
#define KT_APC_LISTS     0x34
#define KT_APC_PROCESS   0x44
#define KT_QUANTUM       0x6C
#define KT_BASE_PRIORITY 0x70
#define KT_THREAD_LIST   0x104
#define KTHREAD_SIZE     0x110
#define ET_EXIT_STATUS   0x120
#define ET_UNIQUE_THREAD 0x12C
#define ET_START_ADDRESS 0x130
#define ETHREAD_SIZE     0x140
#define THREAD_OBJECT    6
#define KP_READY_LIST    0x00
#define KP_THREAD_LIST   0x08
#define KP_QUANTUM       0x14
#define KP_BASE_PRIORITY 0x18
#define KPROCESS_SIZE    0x1C

#define PCR_EXCEPTION_LIST 0x00
#define PCR_STACK_BASE     0x04
#define PCR_STACK_LIMIT    0x08
#define PCR_CURRENT_THREAD 0x28
#define PCR_IRQL           0x24
#define DISPATCH_LEVEL     2

/* FX_SAVE_AREA (nboxkrnl ki.hpp): FLOATING_SAVE_AREA (an FXSAVE image, 512
 * bytes, then Cr0NpxState) and 12 bytes of alignment */
#define FX_SAVE_AREA          0x210
#define FX_CONTROL_WORD       0x00
#define FX_MXCSR              0x18
#define FX_CR0_NPX_STATE      0x200
#define NPX_STATE_NOT_LOADED  0x0A      /* CR0_TS | CR0_MP */

#define STACK_REGION   0xD0000000u
#define STACK_GUARD    0x10000u
#define DEFAULT_STACK  0x10000u
#define KERNEL_STACK_SIZE 0x3000u       /* the least the kernel makes (nboxkrnl kernel.hpp) */
#define STACK_OVER     0x4000u          /* zeroed pages over a thread's stack top (thread_create) */
#define DEFAULT_PRIORITY 8

/* STACK_OVER's pages over a stack's top, those not mapped yet, zeroed; how
 * many were */
static unsigned stack_over_map(NcVm *vm, uint32_t top)
{
    unsigned n = 0;
    for (uint32_t p = top; p < top + STACK_OVER; p += NC_PAGE) {
        if (!nc_vm_free_bytes(vm)) {
            break;                      /* (none of what others have: nc_ps_over_give_back) */
        }
        if (nc_vm_phys(vm, p) == UINT32_MAX && nc_vm_alloc_at(vm, p, NC_PAGE, NULL)) {
            memset(nc_vm_host(vm, p), 0, NC_PAGE);
            n++;
        }
    }
    return n;
}

static void list_init(NcVm *vm, uint32_t head)
{
    nc_vm_wr32(vm, head, head);
    nc_vm_wr32(vm, head + 4, head);
}

/* Stack slots in the kernel stack region, each with an unmapped guard below.
 * A slot given back (a thread's end, MmDeleteKernelStack) is taken again by
 * a stack it holds, what it has over kept as a slot of its own; the region
 * ends at the GPU's view of RAM, where an allocation fails instead of
 * mapping over it (titles start a thread per movie and load). */
bool nc_ps_stack_alloc(NcKernel *k, uint32_t size, uint32_t *base)
{
    if (!k->next_stack_va) {
        k->next_stack_va = STACK_REGION;
    }
    const uint32_t span = STACK_GUARD + nc_align_up(size, STACK_GUARD);
    for (unsigned i = 0; i < k->nstack_free; i++) {
        const uint32_t va = k->stack_free[i].va, have = k->stack_free[i].span;
        if (have < span || !nc_vm_alloc_at(k->vm, va + STACK_GUARD, size, NULL)) {
            continue;
        }
        k->stack_free[i] = k->stack_free[--k->nstack_free];
        if (have - span >= 2 * STACK_GUARD) {
            k->stack_free[k->nstack_free].va = va + span;   /* the rest, a slot of its own */
            k->stack_free[k->nstack_free++].span = have - span;
        }
        *base = va + STACK_GUARD;
        return true;
    }
    const uint32_t slot = k->next_stack_va;
    if (span > NC_GPU_WINDOW - slot) {
        nc_log("xbased-native", "ps: the stack region is full (%u KiB more asked)", size >> 10);
        return false;
    }
    if (!nc_vm_alloc_at(k->vm, slot + STACK_GUARD, size, NULL)) {
        return false;
    }
    k->next_stack_va = slot + span;
    *base = slot + STACK_GUARD;
    return true;
}

void nc_ps_stack_free(NcKernel *k, uint32_t base, uint32_t size)
{
    const uint32_t slot = base - STACK_GUARD, span = STACK_GUARD + nc_align_up(size, STACK_GUARD);
    if (base < STACK_REGION + STACK_GUARD || base % STACK_GUARD || !size || span > k->next_stack_va - slot ||
        k->nstack_free == sizeof(k->stack_free) / sizeof(k->stack_free[0])) {
        return;     /* not a slot of the region, or no room to keep it: its addresses stay used */
    }
    for (unsigned i = 0; i < k->nstack_free; i++) {
        if (slot < k->stack_free[i].va + k->stack_free[i].span && k->stack_free[i].va < slot + span) {
            return; /* given back already */
        }
    }
    k->stack_free[k->nstack_free].va = slot;
    k->stack_free[k->nstack_free++].span = span;
}

static NcThread *thread_create(NcKernel *k, uint32_t stack_size, uint32_t tls_size, uint32_t ext_size)
{
    NcThread *t = NULL;
    for (unsigned i = 0; i < NC_MAX_THREADS && !t; i++) {
        if (k->threads[i].state == NC_T_FREE) {
            t = &k->threads[i];
        }
    }
    if (!t) {
        nc_log("xbased-native", "ps: out of thread slots");
        return NULL;
    }
    if ((unsigned)(t - k->threads) + 1 > k->threads_hi) {
        k->threads_hi = (unsigned)(t - k->threads) + 1;
    }
    uint32_t et = nc_ob_create(k, NC_OB_THREAD, ETHREAD_SIZE + ext_size);
    if (!et) {
        return NULL;
    }
    /* The stack's top as the Xbox kernel lays it out (KiInitializeContextThread;
     * nboxkrnl, after Cxbx-Reloaded): the FX save area right under StackBase,
     * the TLS under it, the thread's frames under that. The TIB's StackBase
     * (fs:[4]) is the save area's bottom: XAPI sizes the TLS as
     * align16(template) + 4 and indexes it from there with a negative TLS
     * index, so its first dword (pointing at the 16-byte aligned block after
     * it) is at exactly fs:[4] - TlsDataSize. Without the save area a title's
     * frames sat 0x210 bytes nearer the top than on the console: Silent
     * Hill 2 reads 0x170 bytes over its stack pointer near the bottom of its
     * calls, into the save area there, past the stack here (a fault the
     * title doesn't handle: the game gone, loading a room). The kernel
     * makes no stack under KERNEL_STACK_SIZE, the save area and TLS in it
     * (PsCreateSystemThreadEx): Splinter Cell - Double Agent asks for less
     * than a page and its thread's frames went past the one page it got,
     * the save area and TLS taking 0x2A4 of it. */
    const uint32_t tls = nc_align_up(tls_size, 4);
    uint32_t size = nc_align_up((stack_size ? stack_size : DEFAULT_STACK) + FX_SAVE_AREA + tls + 16, NC_PAGE);
    if (size < KERNEL_STACK_SIZE) {
        size = KERNEL_STACK_SIZE;
    }
    uint32_t base;
    if (!nc_ps_stack_alloc(k, size, &base)) {
        return NULL;
    }
    const uint32_t top = base + size;
    const uint32_t tib = top - FX_SAVE_AREA;

    NcVm *vm = k->vm;
    /* Pages over the top, zeroed (the slot's room past the stack, or the
     * next slot's guard: never anyone else's): on the console a title's
     * thread starts under more of the kernel's and XAPI's frames, and a read
     * past the top lands in memory there. Dave Mirra Freestyle BMX 2 indexes
     * an array on its stack with a stray byte (0xFF) at its title screen,
     * 0x80 bytes over the top here; Shin Sangoku Musou 3 (Japan, Asia) walks
     * a model's table from a copy of its header on its stack, the table's
     * offset taken from the whole file, up to 0x3030 bytes over the top as a
     * battle starts (#316): faults the titles don't handle. They go with the
     * stack (the scheduler's free of a terminated thread). */
    stack_over_map(vm, top);
    uint8_t *fx = nc_vm_host(vm, tib);         /* the top page's: a slot may come back used */
    memset(fx, 0, FX_SAVE_AREA);
    *(uint16_t *)(fx + FX_CONTROL_WORD) = 0x27F;
    nc_vm_wr32(vm, tib + FX_MXCSR, 0x1F80);
    nc_vm_wr32(vm, tib + FX_CR0_NPX_STATE, NPX_STATE_NOT_LOADED);
    uint8_t *kt = nc_vm_host(vm, et);
    kt[KT_TYPE] = THREAD_OBJECT;
    kt[KT_SIZE] = KTHREAD_SIZE / 4;
    kt[KT_NPX_STATE] = NPX_STATE_NOT_LOADED;
    list_init(vm, et + KT_WAIT_LIST);
    list_init(vm, et + KT_MUTANT_LIST);
    list_init(vm, et + KT_APC_LISTS);
    list_init(vm, et + KT_APC_LISTS + 8);
    nc_vm_wr32(vm, et + KT_STACK_BASE, top);
    nc_vm_wr32(vm, et + KT_STACK_LIMIT, base);
    nc_vm_wr32(vm, et + KT_KERNEL_STACK, (tib - tls) & ~15u);
    nc_vm_wr32(vm, et + KT_TLS_DATA, tls ? tib - tls : 0);
    if (tls >= 4) {
        nc_vm_wr32(vm, tib - tls, tib - tls + 4);
    }
    kt[KT_PRIORITY] = DEFAULT_PRIORITY;
    kt[KT_BASE_PRIORITY] = DEFAULT_PRIORITY;
    nc_vm_wr32(vm, et + KT_QUANTUM, 36);
    if (!k->kprocess && (k->kprocess = nc_pool_alloc(k, KPROCESS_SIZE)) != 0) {
        memset(nc_vm_host(vm, k->kprocess), 0, KPROCESS_SIZE);
        list_init(vm, k->kprocess + KP_READY_LIST);
        list_init(vm, k->kprocess + KP_THREAD_LIST);
        nc_vm_wr32(vm, k->kprocess + KP_QUANTUM, 60); /* 20 ms */
        *(uint8_t *)nc_vm_host(vm, k->kprocess + KP_BASE_PRIORITY) = DEFAULT_PRIORITY;
    }
    nc_vm_wr32(vm, et + KT_APC_PROCESS, k->kprocess);

    NcApc *apcs = t->apcs; /* the slot's APC queue storage is reused */
    const unsigned apc_cap = t->apc_cap;
    memset(t, 0, sizeof(*t));
    t->apcs = apcs;
    t->apc_cap = apc_cap;
    t->state = NC_T_SUSPENDED;
    t->ethread = et;
    t->id = ++k->next_thread_id * 4;
    t->priority = DEFAULT_PRIORITY;
    t->stack_base = top;
    t->stack_limit = base;
    t->tib_base = tib;
    t->frame_top = (tib - tls) & ~15u;
    t->exception_list = 0xFFFFFFFFu;
    nc_vm_wr32(vm, et + ET_UNIQUE_THREAD, t->id);
    return t;
}

/* After a state saved before the FX save area (THRD v1): its threads' frames
 * sit where they were, 0x210 bytes nearer their stacks' tops than the
 * console has them. A page over each such stack, zeroed, gives a title's
 * reads past the top what the save area gives them there (Silent Hill 2's
 * main thread reads 12 bytes over its top loading a room); it goes with the
 * stack (the scheduler's free of a terminated thread). Nothing else is ever
 * there: the region's slots begin with their guards. */
void nc_ps_old_stacks(NcKernel *k)
{
    unsigned n = 0;
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        const NcThread *t = &k->threads[i];
        /* every thread now (thread_create's pages): a state from before
         * them too, or with the one page there was before #316 */
        if (t->state == NC_T_FREE || t->stack_base >= NC_GPU_WINDOW) {
            continue;
        }
        if (stack_over_map(k->vm, t->stack_base)) {
            n++;
        }
    }
    if (n) {
        nc_log("xbased-native", "ps: %u threads from an older state: the pages over their stacks", n);
    }
}

/* RAM ran out (vm.c nc_vm_short_hook): the pages over the stacks' tops
 * (thread_create) go back, the running thread's last, at least want bytes
 * if there are; the console spends no RAM there. SSX on Tour sizes its heap
 * by failures and leaves 1408 KiB for the rest, as the console does; with
 * 16 KiB over each of its ten threads' stacks, the stack of its last loader
 * thread (the .big archives' reader) found no page, and the loading screen
 * stayed up with every thread waiting for it (#505). */
static unsigned g_over_logged;         /* nc_ps_over_give_back's, the first 8 */

/* the bytes nc_ps_over_give_back could give back */
uint32_t nc_ps_over_bytes(NcKernel *k)
{
    uint32_t n = 0;
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        const NcThread *t = &k->threads[i];
        if (t->state == NC_T_FREE || t->stack_base >= NC_GPU_WINDOW) {
            continue;
        }
        for (uint32_t p = t->stack_base; p < t->stack_base + STACK_OVER; p += NC_PAGE) {
            n += nc_vm_phys(k->vm, p) != UINT32_MAX ? NC_PAGE : 0;
        }
    }
    return n;
}

uint32_t nc_ps_over_give_back(NcKernel *k, uint32_t want)
{
    uint32_t freed = 0;
    for (unsigned pass = 0; pass < 2 && freed < want; pass++) {
        for (unsigned i = 0; i < NC_MAX_THREADS && freed < want; i++) {
            const NcThread *t = &k->threads[i];
            if (t->state == NC_T_FREE || t->stack_base >= NC_GPU_WINDOW || (t == k->current) != (pass == 1)) {
                continue;
            }
            for (uint32_t p = t->stack_base; p < t->stack_base + STACK_OVER; p += NC_PAGE) {
                const uint32_t pa = nc_vm_phys(k->vm, p);
                if (pa != UINT32_MAX) {
                    nc_vm_unmap(k->vm, p, NC_PAGE);
                    nc_vm_free_phys(k->vm, pa & ~(NC_PAGE - 1), NC_PAGE);
                    freed += NC_PAGE;
                }
            }
        }
    }
    if (freed && g_over_logged++ < 8) {
        nc_log("xbased-native", "ps: no page of RAM free: the %u KiB over the threads' stacks given back (first 8 "
               "logged)", freed >> 10);
    }
    return freed;
}

/* KPCR fields that follow the running thread. */
static void pcr_enter(NcKernel *k, NcThread *t)
{
    nc_vm_wr32(k->vm, k->kpcr_va + PCR_EXCEPTION_LIST, t->exception_list);
    nc_vm_wr32(k->vm, k->kpcr_va + PCR_STACK_BASE, t->tib_base ? t->tib_base : t->stack_base);
    nc_vm_wr32(k->vm, k->kpcr_va + PCR_STACK_LIMIT, t->stack_limit);
    nc_vm_wr32(k->vm, k->kpcr_va + PCR_CURRENT_THREAD, t->ethread);
}

NcThread *nc_kernel_boot_thread(NcKernel *k, NcCpu *cpu, uint32_t entry, uint32_t stack_size)
{
    k->cpu = cpu;
    NcThread *t = thread_create(k, stack_size, 0, 0);
    if (!t) {
        return NULL;
    }
    nc_vm_wr32(k->vm, t->ethread + ET_START_ADDRESS, entry);
    uint32_t esp = t->frame_top - 16 - 4;
    nc_vm_wr32(k->vm, esp, k->thread_return_va);
    nc_context_init(cpu, &t->ctx, entry, esp);
    t->state = NC_T_RUNNING;
    k->current = t;
    pcr_enter(k, t);
    nc_irq_attach(cpu);
    return t;
}

NcThread *nc_ps_thread_of(NcKernel *k, uint32_t ethread)
{
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        if (k->threads[i].state != NC_T_FREE && k->threads[i].ethread == ethread) {
            return &k->threads[i];
        }
    }
    return NULL;
}

NcThread *nc_ps_kernel_thread(NcKernel *k, uint32_t stack_size, int priority)
{
    NcThread *t = thread_create(k, stack_size, 0, 0);
    if (t) {
        t->priority = priority;
        nc_log("xbased-native", "ps: kernel thread %u, priority %d, stack %08x-%08x", t->id, priority,
               t->stack_limit, t->stack_base);
    }
    return t;
}

/* The process quantum: KPROCESS ThreadQuantum, in thirds of a millisecond
 * (60: 20 ms; XSetProcessQuantumLength writes it). */
static int g_quantum_over = -1;     /* debug: NC_QUANTUM_US=<us> for every thread */

static uint64_t quantum_ns(NcKernel *k)
{
    if (g_quantum_over < 0) {
        const char *e = nc_devenv("NC_QUANTUM_US");
        g_quantum_over = e ? atoi(e) : 0;
    }
    if (g_quantum_over > 0) {
        return (uint64_t)g_quantum_over * 1000u;
    }
    const uint32_t q = k->kprocess ? nc_vm_rd32(k->vm, k->kprocess + KP_QUANTUM) : 0;
    return (uint64_t)(q ? q : 60) * 1000000u / 3;
}

/* The console's kernel charges a thread's quantum for its waits too, a sixth
 * of it each (10 of its 60 units), so a boost is gone after six waits however
 * little the thread runs. Here each wait gives a new quantum, and the boost
 * of one that only sleeps and looks never ended: Tork's loading picture is
 * painted by a thread that sleeps between frames, and once it had waited for
 * a lock it stayed a step up for good. The game's main thread raises itself
 * that one step to move its heap's blocks with nobody in the middle: where
 * that took longer than its quantum, the painter ran, used a block already
 * moved and the game stopped at the door of each world (#764). A signal that
 * boosts the thread again starts the count again: the game's own wakes keep
 * theirs. From priority 14 on waits cost nothing, as on the console. */
void nc_ps_boost_spend(NcKernel *k, NcThread *t, uint64_t ns)
{
    if (t->boost && t->priority < 14 && (t->boost_ns += ns) >= quantum_ns(k)) {
        t->boost--;
        t->boost_ns = 0;
    }
}

/* Threads of one priority share the CPU in slices. Without them a thread
 * polling at that priority kept it for good once interrupts handed it back:
 * Bink's scheduler in Halo spins on a zero-timeout wait for a task mutex the
 * title's thread holds, ready at the same priority, and the movie stopped. */
void nc_ps_slice_end(NcKernel *k, uint64_t now)
{
    NcThread *cur = k->current;
    if (!cur || cur != k->slice_thread || cur->state != NC_T_RUNNING) {
        return; /* an ISR or a DPC runs: the slice ends once its thread is back */
    }
    if (cur->boost) {
        cur->boost--;   /* NT's quantum end: a step of its wait boost */
        cur->boost_ns = 0;
    }
    for (unsigned i = 0; i < k->threads_hi; i++) {
        const NcThread *t = &k->threads[i];
        if (t != cur && t->state == NC_T_READY && !t->suspend && nc_thread_prio(t) >= nc_thread_prio(cur)) {
            /* the back of its priority's queue (nc_ps_schedule), a new quantum */
            cur->slice_expired = true;
            k->resched = true;
            k->slice_due_ns = 0;
            g_nc_sched.slices++;
            return;
        }
    }
    cur->slice_used_ns = 0;
    cur->slice_start_ns = now;
    k->slice_due_ns = now + quantum_ns(k);
}

bool nc_ps_yield(NcKernel *k)
{
    /* With no other thread ready, NT's NtYieldExecution switches to none and
     * returns STATUS_NO_YIELD_PERFORMED, the thread's quantum and boost as
     * they were (SwitchToThread's FALSE). */
    bool other = false;
    for (unsigned i = 0; k->current && i < k->threads_hi; i++) {
        const NcThread *t = &k->threads[i];
        if (t != k->current && t->state == NC_T_READY && !t->suspend && t != k->isr_thread && t != k->dpc_thread) {
            other = true;
            break;
        }
    }
    if (k->current && !other) {
        k->resched = true;      /* the timers, I/O and interrupts looked at all the same */
        return false;
    }
    if (k->current) {
        k->current->slice_expired = true;   /* behind the threads it gives way to */
        /* and a step of its wait boost, as NT's NtYieldExecution takes it
         * (KiComputeNewPriority): each yield gave it a new quantum, so its
         * quantum never ended and the boost stayed. NFL Fever 2004's loader
         * yields until a worker of its own priority, ready, runs: boosted a
         * step above, it got the CPU back every time, 2.3 million yields a
         * second, and the game's load never ended. */
        if (k->current->boost) {
            k->current->boost--;
            k->current->boost_ns = 0;
        }
        /* With none of its priority or above ready, NT's NtYieldExecution
         * gives the CPU to the highest priority ready thread below it
         * (KiFindReadyThread's lowest priority is 1), and that thread keeps
         * it until it waits or its quantum ends. Here the yielding thread
         * got it straight back: FIFA World Cup 2006's main thread yields
         * until the cache worker it started a step below its own priority
         * reaches a checkpoint, and with the cache from an earlier boot to
         * check, the worker was mid-work when asked: the game froze on its
         * first frame, two million yields a second. (Sleep(0) and polls
         * give way only to their priority and above, as NT's do.) */
        NcThread *const cur = k->current;
        NcThread *low = NULL;
        for (unsigned i = 0; i < k->threads_hi; i++) {
            NcThread *t = &k->threads[i];
            if (t == cur || t->state != NC_T_READY || t->suspend || t == k->isr_thread || t == k->dpc_thread) {
                continue;
            }
            if (nc_thread_prio(t) >= nc_thread_prio(cur)) {
                low = NULL;     /* one of its own priority or above: the usual turn */
                break;
            }
            if (!low || nc_thread_prio(t) > nc_thread_prio(low)) {
                low = t;
            }
        }
        if (low) {
            k->yield_from = cur;
            k->yield_to = low;
        }
    }
    k->resched = true;
    return true;
}

void nc_ps_schedule(NcKernel *k, NcFrame *f)
{
    g_nc_sched.schedules++;
    k->resched = false;
    NcThread *cur = k->current;
    /* The frame always goes back through the saved context: a wait that ends
     * in this call writes its status there, even when the same thread
     * continues. */
    if (cur && cur->state != NC_T_TERMINATED && !cur->fresh) {
        nc_frame_save(f, &cur->ctx);
        cur->exception_list = nc_vm_rd32(k->vm, k->kpcr_va + PCR_EXCEPTION_LIST);
    }
    /* Threads of one priority take turns in the order they became ready, as
     * the NT scheduler's queues have them. Round-robin by slot after the
     * thread that switched out, the threads in the slots between two
     * periodic threads and a spinning one never ran: Splinter Cell Chaos
     * Theory's DirectSound thread polls at the main thread's priority, three
     * timer threads woke every few milliseconds, and each wait handed the CPU
     * back to the poller (the slots after them), which got a new quantum
     * every time; the main thread, ready in an earlier slot, starved and the
     * load stalled behind its loading picture. A thread switched out while
     * running keeps its place and the rest of its quantum; one whose quantum
     * ran out goes to the back with a new one; one that waits gets a new one
     * and its place when it is ready again. */
    const uint64_t now = nc_ke_now_ns();
    if (cur && cur->state == NC_T_RUNNING) {
        if (cur->slice_expired) {
            cur->ready_seq = ++k->ready_clock;
            cur->slice_used_ns = 0;
        } else {
            cur->ready_seq = cur->run_seq ? cur->run_seq : ++k->ready_clock;
            if (cur == k->slice_thread && cur->slice_start_ns) {
                cur->slice_used_ns += now - cur->slice_start_ns;
            }
        }
        cur->slice_expired = false;
        cur->state = NC_T_READY;
    } else if (cur) {
        nc_ps_boost_spend(k, cur, cur->slice_used_ns +
                                      (cur == k->slice_thread && cur->slice_start_ns ? now - cur->slice_start_ns : 0));
        cur->slice_used_ns = 0;         /* it waits or ends: a new quantum when it runs again */
        cur->slice_expired = false;
        cur->ready_seq = 0;
        if (cur == k->slice_thread) {
            k->slice_thread = NULL;
        }
        /* A wait at DISPATCH_LEVEL or above keeps its IRQL for the thread
         * (NT's KTHREAD WaitIrql), not for the CPU: the other threads run at
         * theirs and the idle loop runs the DPCs. Kept on the CPU, the DPC
         * that ends the wait never ran: Virtua Cop 3 raises to DISPATCH_LEVEL,
         * sends the base board a USB request and waits for the completion its
         * OHCI DPC signals, and the boot stopped there. */
        uint8_t *const irql = nc_vm_host(k->vm, k->kpcr_va + PCR_IRQL);
        if (cur->state == NC_T_WAITING && cur != k->isr_thread && cur != k->dpc_thread && !k->in_dpc) {
            if (!k->in_isr && *irql >= DISPATCH_LEVEL) {
                cur->wait_irql = *irql;
                *irql = 0;
            } else if (k->in_isr && k->isr_interrupted == cur && k->isr_saved_irql >= DISPATCH_LEVEL) {
                /* an interrupt taken as the wait began: its IRQL is the one
                 * the ISR goes back to, which the next thread ran at, and
                 * Virtua Cop 3's loader, there at DISPATCH_LEVEL, stopped
                 * in its own IRQL check (KeBugCheck 0x0A) */
                cur->wait_irql = k->isr_saved_irql;
                k->isr_saved_irql = 0;
            }
        }
    }

    k->force_switch = false;

    /* A yield to a lower priority thread lasts while that thread runs: its
     * wait or its quantum's end gives the CPU back. */
    if (k->yield_from && cur == k->yield_to && (cur->state != NC_T_READY || cur->slice_used_ns == 0)) {
        k->yield_from = k->yield_to = NULL;
    }

    /* Code an ISR interrupted above DISPATCH_LEVEL continues first. Then the
     * highest priority ready thread, round-robin after the current one. When
     * every thread waits, the guest CPU idles until the next timeout, timer
     * or interrupt. */
    const unsigned start = cur ? (unsigned)(cur - k->threads) + 1 : 0;
    NcThread *next = NULL;
    uint64_t idle_since = 0;
    for (;;) {
        bool fired;
        const uint64_t timer_due = nc_timer_poll(k, &fired);
        nc_io_poll(k); /* a disc read done sets the event a thread waits on */
        nc_intr_dispatch(k, true);
        nc_dpc_dispatch(k);
        uint64_t deadline = nc_ke_check_waits(k);
        if (timer_due && (!deadline || timer_due < deadline)) {
            deadline = timer_due;
        }
        if (k->resume_first && k->resume_first->state == NC_T_READY && !k->in_isr) {
            next = k->resume_first;
        } else {
            for (unsigned n = 0; n < NC_MAX_THREADS; n++) {
                NcThread *t = &k->threads[(start + n) % NC_MAX_THREADS];
                if (t->state != NC_T_READY || t->suspend || t == k->yield_from) {
                    continue;
                }
                if (!t->ready_seq) {
                    t->ready_seq = ++k->ready_clock;    /* ready since the last pass */
                }
                if (!next || nc_thread_prio(t) > nc_thread_prio(next) ||
                    (nc_thread_prio(t) == nc_thread_prio(next) && t->ready_seq < next->ready_seq)) {
                    next = t;
                }
            }
        }
        if (next) {
            break;
        }
        if (k->yield_from) {
            k->yield_from = k->yield_to = NULL;     /* nothing else to run: the yielding thread */
            continue;
        }
        /* Idle. With no timeout pending only an interrupt can wake a thread:
         * give up after a while without one. Paused meanwhile, here it
         * waits (the pause's wake brings it round). */
        nc_kernel_pause_point(k, f, true);
        if (nc_kernel_host_stop_take(k)) {
            return;                     /* the host ends the run (nc_kernel_stop_guest) */
        }
        const uint64_t now = nc_ke_now_ns();
        if (!idle_since) {
            idle_since = now;
        }
        if (!deadline && now - idle_since > 30ull * 1000000000u) {
            nc_kernel_request_stop(k, f, "no runnable thread: every thread waits with no timeout (idle 30 s)");
            return;
        }
        g_nc_sched.idles++;
        nc_irq_idle_wait(deadline ? nc_ke_host_ns(deadline) : 0, 1000000000u);    /* on the host's clock */
        nc_ke_update_time(k);
    }
    if (next == k->resume_first) {
        k->resume_first = NULL;
    }
    if (k->yield_from && next != k->yield_to && next != k->isr_thread && next != k->dpc_thread) {
        k->yield_from = k->yield_to = NULL;         /* a higher priority thread came first */
    }
    if (next != cur) {
        g_nc_sched.switches++;
    }
    if (cur && cur != next && cur->state == NC_T_TERMINATED) {
        /* Off its stack for good: the pages go back (titles start threads per
         * movie and load), the slot can hold a new thread. Its ETHREAD stays,
         * signaled, for whoever still holds a handle, and goes with the last
         * of them (now, if none is left: nc_ob_thread_gone). */
        const uint32_t end = cur->stack_base + STACK_OVER;  /* the pages over the top (thread_create, nc_ps_old_stacks) */
        for (uint32_t p = cur->stack_limit; p < end; p += NC_PAGE) {
            const uint32_t pa = nc_vm_phys(k->vm, p);
            if (pa != UINT32_MAX) {
                nc_vm_unmap(k->vm, p, NC_PAGE); /* unmapped before it can be handed out again */
                nc_vm_free_phys(k->vm, pa & ~(NC_PAGE - 1), NC_PAGE);
            }
        }
        nc_ps_stack_free(k, cur->stack_limit, cur->stack_base - cur->stack_limit);
        nc_ob_thread_id_close(k, cur->ethread, nc_vm_rd32(k->vm, cur->ethread + ET_UNIQUE_THREAD));
        cur->state = NC_T_FREE;
        nc_ob_thread_gone(k, cur->ethread);
    }
    nc_frame_load(f, &next->ctx);
    next->fresh = false;
    pcr_enter(k, next);
    if (next->wait_irql) {
        *(uint8_t *)nc_vm_host(k->vm, k->kpcr_va + PCR_IRQL) = next->wait_irql;    /* the IRQL it waited at */
        next->wait_irql = 0;
    }
    k->current = next;
    next->state = NC_T_RUNNING;
    next->run_seq = next->ready_seq;    /* its place, kept if it is switched out */
    next->ready_seq = 0;
    if (next != k->isr_thread && next != k->dpc_thread) {
        /* the rest of its quantum (an ISR or a DPC neither ends nor restarts it) */
        const uint64_t q = quantum_ns(k), t0 = nc_ke_now_ns();
        k->slice_thread = next;
        next->slice_start_ns = t0;
        k->slice_due_ns = t0 + (next->slice_used_ns < q ? q - next->slice_used_ns : 1);
        nc_kernel_clock_arm(k); /* back from an ISR, its slice may be over */
    }
}

void nc_ps_terminate_current(NcKernel *k, uint32_t status)
{
    NcThread *t = k->current;
    if (!t) {
        return;
    }
    t->state = NC_T_TERMINATED;
    nc_vm_wr32(k->vm, t->ethread + ET_EXIT_STATUS, status);
    nc_vm_wr32(k->vm, t->ethread + KT_SIGNAL_STATE, 1); /* the thread object is signaled */
    k->resched = true;
}

/* PsCreateSystemThreadEx(ThreadHandle, ThreadExtensionSize, KernelStackSize, TlsDataSize,
 *   ThreadId, StartRoutine, StartContext, CreateSuspended, DebuggerThread, SystemRoutine).
 * TLS data sits at the top of the stack. With a SystemRoutine the thread starts in
 * SystemRoutine(StartRoutine, StartContext), else in StartRoutine(StartContext). */
static uint64_t PsCreateSystemThreadEx(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcThread *t = thread_create(k, a[2], a[3], a[1]);
    if (!t) {
        return NC_STATUS_INSUFFICIENT_RESOURCES;
    }
    nc_vm_wr32(k->vm, t->ethread + ET_START_ADDRESS, a[5]);
    uint32_t esp = t->frame_top - 16;
    uint32_t eip;
    if (a[9]) {
        esp -= 12;
        nc_vm_wr32(k->vm, esp, k->thread_return_va);
        nc_vm_wr32(k->vm, esp + 4, a[5]);
        nc_vm_wr32(k->vm, esp + 8, a[6]);
        eip = a[9];
    } else {
        esp -= 8;
        nc_vm_wr32(k->vm, esp, k->thread_return_va);
        nc_vm_wr32(k->vm, esp + 4, a[6]);
        eip = a[5];
    }
    nc_context_init(k->cpu, &t->ctx, eip, esp);

    /* its id first, a handle of the thread (ob.c), then the handle asked for */
    const uint32_t id = nc_ob_thread_id(k, t->ethread);
    if (id) {
        nc_vm_wr32(k->vm, t->ethread + ET_UNIQUE_THREAD, id);
    }
    uint32_t h = nc_ob_handle(k, t->ethread, NC_OB_THREAD);
    if (a[0]) {
        nc_vm_wr32(k->vm, a[0], h);
    }
    if (a[4]) {
        nc_vm_wr32(k->vm, a[4], id ? id : t->id);
    }
    t->state = NC_T_READY;
    t->suspend = (a[7] & 0xff) ? 1 : 0;
    nc_log("xbased-native", "ps: thread %u created: start %08x (%s), stack %08x-%08x, tls %u%s, handle %x", t->id,
           a[5], a[9] ? "via system routine" : "direct", t->stack_limit, t->stack_base, a[3],
           t->suspend ? ", suspended" : "", h);
    return NC_STATUS_SUCCESS;
}

/* The thread a handle names (NtCurrentThread is -2). */
static NcThread *thread_of_handle(NcKernel *k, uint32_t handle)
{
    if (handle == 0xFFFFFFFEu) {
        return k->current;
    }
    enum NcObType type;
    uint32_t obj = nc_ob_lookup(k, handle, &type);
    return obj && type == NC_OB_THREAD ? nc_ps_thread_of(k, obj) : NULL;
}

static uint32_t suspend(NcKernel *k, NcThread *t)
{
    uint32_t prev = t->suspend++;
    if (t == k->current) {
        k->resched = true;
    }
    return prev;
}

static uint32_t resume(NcKernel *k, NcThread *t)
{
    uint32_t prev = t->suspend;
    if (t->suspend && !--t->suspend) {
        k->resched = true;
        if (t->state == NC_T_WAITING) {
            nc_ke_check_waits(k);           /* its wait, left while it was suspended */
        }
    }
    return prev;
}

void nc_ps_debug_resume(NcKernel *k, unsigned id)
{
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        NcThread *t = &k->threads[i];
        if (t->state != NC_T_FREE && t->id == id) {
            nc_log("xbased-native", "debug: t%u resumed (suspend count was %u)", id, resume(k, t));
            return;
        }
    }
}

/* NtSuspendThread(ThreadHandle, PreviousSuspendCount) / NtResumeThread(...) */
static uint64_t NtSuspendThread(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcThread *t = thread_of_handle(k, a[0]);
    if (!t) {
        return NC_STATUS_INVALID_HANDLE;
    }
    uint32_t prev = suspend(k, t);
    if (a[1]) {
        nc_vm_wr32(k->vm, a[1], prev);
    }
    return NC_STATUS_SUCCESS;
}

static uint64_t NtResumeThread(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcThread *t = thread_of_handle(k, a[0]);
    if (!t) {
        /* a thread that has exited: nothing to resume (a valid handle still) */
        enum NcObType type;
        if (!nc_ob_lookup(k, a[0], &type) || type != NC_OB_THREAD) {
            return NC_STATUS_INVALID_HANDLE;
        }
        if (a[1]) {
            nc_vm_wr32(k->vm, a[1], 0);
        }
        return NC_STATUS_SUCCESS;
    }
    uint32_t prev = resume(k, t);
    if (a[1]) {
        nc_vm_wr32(k->vm, a[1], prev);
    }
    return NC_STATUS_SUCCESS;
}

/* KeSuspendThread(Thread) / KeResumeThread(Thread) -> previous suspend count */
static uint64_t KeSuspendThread(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcThread *t = nc_ps_thread_of(k, a[0]);
    return t ? suspend(k, t) : 0;
}

static uint64_t KeResumeThread(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcThread *t = nc_ps_thread_of(k, a[0]);
    return t ? resume(k, t) : 0;
}

/* PsTerminateSystemThread(ExitStatus): never returns. */
static uint64_t PsTerminateSystemThread(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_log("xbased-native", "ps: thread %u exits (%08x)", k->current ? k->current->id : 0, a[0]);
    nc_ps_terminate_current(k, a[0]);
    return 0;
}

void nc_ps_end(void)
{
    g_over_logged = 0;
    g_quantum_over = -1;
}

void nc_ps_register(NcKernel *k)
{
    nc_kernel_impl(k, "PsCreateSystemThreadEx", PsCreateSystemThreadEx);
    nc_kernel_impl(k, "PsTerminateSystemThread", PsTerminateSystemThread);
    nc_kernel_impl(k, "NtSuspendThread", NtSuspendThread);
    nc_kernel_impl(k, "NtResumeThread", NtResumeThread);
    nc_kernel_impl(k, "KeSuspendThread", KeSuspendThread);
    nc_kernel_impl(k, "KeResumeThread", KeResumeThread);
}

/* Every thread for a fault or timeout report: what it is doing or waiting
 * for (dispatcher type, signal state), and the top of its stack. */
void nc_kernel_dump_threads(NcKernel *k, int fd)
{
    static const char *const k_state[] = {"free", "ready", "running", "waiting", "suspended", "terminated"};
    char line[640];
    const uint64_t now = nc_ke_now_ns();
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        const NcThread *t = &k->threads[i];
        if (t->state == NC_T_FREE) {
            continue;
        }
        const bool cur = t == k->current;
        const uint32_t eip = cur && k->frame ? nc_frame_eip(k->frame) : nc_context_eip(&t->ctx);
        const uint32_t esp = cur && k->frame ? nc_frame_gpr(k->frame, NC_ESP) : nc_context_gpr(&t->ctx, NC_ESP);
        int n = snprintf(line, sizeof(line), "xbased-native:   thread t%u %s prio %d%s eip %08x esp %08x",
                         t->id, k_state[t->state], t->priority, t->suspend ? " suspended" : "", eip, esp);
        if (t->state == NC_T_WAITING) {
            n += snprintf(line + n, sizeof(line) - (size_t)n, " | wait%s%s", t->wait.wait_all ? " all" : "",
                          t->wait.alertable ? " alertable" : "");
            if (t->wait.deadline_ns) {
                n += snprintf(line + n, sizeof(line) - (size_t)n, " in %lld ms",
                              (long long)((int64_t)(t->wait.deadline_ns - now) / 1000000));
            }
            for (unsigned w = 0; w < t->wait.count && w < 6; w++) {
                const uint32_t o = t->wait.objects[w];
                n += snprintf(line + n, sizeof(line) - (size_t)n, " %08x(type %u sig %d)", o,
                              nc_vm_phys(k->vm, o) != UINT32_MAX ? *(const uint8_t *)nc_vm_host(k->vm, o) : 0xFF,
                              nc_vm_phys(k->vm, o + 4) != UINT32_MAX ? (int)nc_vm_rd32(k->vm, o + 4) : -1);
            }
            if (t->wait.cs) {
                n += snprintf(line + n, sizeof(line) - (size_t)n, " cs %08x", t->wait.cs);
            }
        }
        if (nc_vm_phys(k->vm, esp) != UINT32_MAX) {
            n += snprintf(line + n, sizeof(line) - (size_t)n, " | stack");
            for (unsigned w = 0; w < 8 && nc_vm_phys(k->vm, esp + 4 * w) != UINT32_MAX; w++) {
                n += snprintf(line + n, sizeof(line) - (size_t)n, " %08x", nc_vm_rd32(k->vm, esp + 4 * w));
            }
            /* Return address candidates deeper down: dwords inside the title image. */
            n += snprintf(line + n, sizeof(line) - (size_t)n, " | calls");
            unsigned found = 0;
            for (unsigned w = 8; w < 512 && found < 12 && nc_vm_phys(k->vm, esp + 4 * w) != UINT32_MAX; w++) {
                const uint32_t v = nc_vm_rd32(k->vm, esp + 4 * w);
                if (v >= k->xbe_base && v < k->xbe_base + k->xbe_size) {
                    n += snprintf(line + n, sizeof(line) - (size_t)n, " %08x", v);
                    found++;
                }
            }
        }
        line[n++] = '\n';
        nc_dump_line(fd, line, (size_t)n);
    }
}
