/*
 * xbased native core — the HLE GPU (hw/xbox/hle) on the native core: boot,
 * the debug probes and the PC samplers. What the HLE asks of its host
 * (host.h) is host_native.c's.
 *
 * A probe's address is a translator hook (NcCpuConfig.hook_query, a system
 * op before the instruction runs); the guest's registers go from the JIT
 * frame to the HLE's HleCpu for it. The title starts at boot, before any guest
 * code is translated.
 */
#include "native/hle/hle_native.h"

#include "hw/xbox/hle/base.h"
#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/core/probe.h"
#include "hw/xbox/hle/vk/pipeasync.h"
#include "hw/xbox/hle/vk/back.h"
#include "hw/xbox/hle/vk/drvcrash.h"
#include "native/core/core.h"
#include "hw/xbox/hle/mem/guestmem.h"
#include "hw/xbox/hle/mem/barrier.h"
#include "hw/xbox/hle/hitch.h"
#include "native/core/irq.h"
#include "hw/xbox/hle/pb/pbmode.h"
#include "hw/xbox/hle/pb/pbdraw.h"
#include "hw/xbox/hle/pb/pbres.h"
#include "hw/xbox/hle/pb/kelvin.h"
#include "hw/xbox/hle/host.h"

#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <ucontext.h>
#if defined(__aarch64__)
#include "native/core/fault_a64.h"
#endif

void nc_hle_dirty_init(NcVm *vm);
void nc_hle_dirty_open(void);
void nc_hle_dirty_end(void);

static NcCpu *g_cpu;
static uint32_t g_fs_base;
static bool g_active;
static bool g_booted, g_stopped;   /* a run to end (nc_hle_stop, nc_hle_end) */

void nc_hle_set_pipeline_options(bool async, bool prebuild, bool hybrid)
{
    hle_pipe_set_options(async, prebuild, hybrid);
    nc_crash_hook = hle_drvcrash_crashed;      /* a driver crash in a pipeline build: kept out next run */
}

/* ------------------------------------------------------------------ boot */

static char g_fatal[384];  /* why the title can't run here (nc_hle_fatal) */
static int g_fatal_kind;   /* NC_FATAL_* (nc_hle_fatal_kind) */

/* The front end polls nc_hle_fatal from its own thread while this is set
 * (a lost GPU device: the render thread's): the text goes first, its first
 * byte last. */
void nc_hle_set_fatal(int kind, const char *why)
{
    char s[sizeof(g_fatal)];
    snprintf(s, sizeof(s), "%s", why && why[0] ? why : "?");
    g_fatal_kind = kind;
    memcpy(g_fatal + 1, s + 1, sizeof(g_fatal) - 1);
    __atomic_store_n(&g_fatal[0], s[0], __ATOMIC_RELEASE);
}

static void smp_setup(void);
static void smp_end(void);

/* Memory kept for the next title (native/kernel/mm.c): push-buffer mode's
 * images over it go back into guest RAM first. */
static void keep(uint32_t pa, uint32_t len)
{
    if (hle_pb_active()) {
        hle_pbd_keep(pa, len);
    }
}

static bool keep_wait(uint64_t timeout_ns)
{
    return !hle_pb_active() || hle_pbd_keep_wait(timeout_ns);
}

/* The core's hidden memory opened (vm.c nc_vm_shadow_open): the GPU's and
 * the tracking's reach past RAM */
static void hle_grow(uint32_t phys_end)
{
    hle_guestmem_grow(phys_end);
    hle_barrier_bound(phys_end);
}

void nc_hle_boot(NcKernel *k, NcVm *vm, NcCpu *cpu, const NcCpuContext *boot)
{
    g_cpu = cpu;
    g_fs_base = k->kpcr_va;
    smp_setup();
    nc_hle_host_init(k, vm, cpu);
    nc_hle_dirty_init(vm);

    hle_guestmem_init(vm->phys, vm->ram_size, 0);
    hle_guestmem_reserve(nc_vm_backing(vm));
    nc_vm_grow_hooks[0] = hle_grow;
    hle_init();
    k->hle_keep = keep;
    k->hle_keep_wait = keep_wait;
    {   /* the last title's kept memory, restored by the host: its pages
         * counted as written */
        uint32_t pa[8], len[8];
        const unsigned n = nc_mm_kept(pa, len, 8);
        for (unsigned i = 0; i < n; i++) {
            hle_host_mem_set_dirty(pa[i], len[i]);
        }
    }
    g_active = true;
    g_booted = true;
    g_stopped = false;

    /* The registers the diagnostics read (hle_host_cpu) start as the boot
     * thread's. */
    HleCpu *env = &nc_hle_regs;
    memset(env, 0, sizeof(*env));
    env->regs[R_ESP] = nc_context_gpr(boot, NC_ESP);
    env->eip = nc_context_eip(boot);
    env->eflags = 0x202;
    env->fs_base = g_fs_base;
    if (nc_hle_gpu_lost_why()) {
        /* lost in an earlier run of this process: there is no device to draw with */
        nc_hle_set_fatal(NC_FATAL_GPU_LOST, nc_hle_gpu_lost_why());
        nc_log("xbased-native-hle", "can't run the title: the GPU %s", g_fatal);
        return;
    }
    hle_title_start();
    nc_hle_host_flush_discard(); /* nothing translated yet */
    if (hle_pb_active()) {
        nc_log("xbased-native-hle", "title %08x in push-buffer mode", g_hle.title.xbe.title_id);
    } else {
        nc_log("xbased-native-hle", "title %08x: no push-buffer mode, nothing is drawn",
               g_hle.title.xbe.title_id);
    }
    if (g_hle_unavailable[0]) {
        /* the Vulkan driver lacks what the HLE GPU needs (vkdev.c says what) */
        nc_hle_set_fatal(NC_FATAL_DRIVER, g_hle_unavailable);
        nc_log("xbased-native-hle", "can't run the title: %s", g_fatal);
    }
}

/* Phase 1 of the run's end (core.c nc_core_end: the vCPU thread returned,
 * the devices and the VM still there): the kernel's last kept-memory
 * requests served, the decoder stopped (the barrier's callbacks with it),
 * the run's GPU work done with its landings and reports in guest memory,
 * every page the tracking or the barrier closed opened again. Nothing of
 * the run runs on a host thread after it, and nothing writes guest RAM for
 * it. */
void nc_hle_stop(void)
{
    if (!g_booted || g_stopped) {
        return;
    }
    g_stopped = true;
    g_active = false;                       /* the probes' hooks inert */
    if (hle_pb_active()) {
        hle_pbd_keep_wait(2000000000ull);
    }
    hle_title_stop();
    hle_back_run_stop();
    hle_hitch_pause();
    nc_hle_dirty_open();
    smp_end();
}

/* Phase 2 (nc_core_end, first of the parts, before nc_vm_end): the run's
 * objects on the render thread let go of and the title's caches written,
 * the VM's hooks off, every front-end table as a new process has it, the
 * run counted (hle_run_next: the function statics start again). The device,
 * the presenter with the last picture, the overlay and the back end's
 * threads stay for the next run and the app's screens. */
void nc_hle_end(void)
{
    if (!g_booted) {
        /* a boot that failed before the GPU's: its reason gone with the
         * run, as a booted one's below (the next run's fall showed it) */
        memset(g_fatal, 0, sizeof(g_fatal));
        g_fatal_kind = NC_FATAL_NONE;
        return;
    }
    nc_hle_stop();
    hle_back_run_end();
    nc_hle_dirty_end();
    if (nc_vm_grow_hooks[0] == hle_grow) {
        nc_vm_grow_hooks[0] = NULL;
    }
    hle_pb_end();
    hle_pbd_end();
    hle_kelvin_end();
    hle_res_end();
    hle_title_end();
    hle_hitch_end();
    hle_end();
    hle_guestmem_end();
    nc_hle_host_end();
    g_cpu = NULL;
    g_fs_base = 0;
    g_active = false;
    g_booted = g_stopped = false;
    memset(g_fatal, 0, sizeof(g_fatal));
    g_fatal_kind = NC_FATAL_NONE;
    hle_run_next();
}

/* At the app's start, once, before the first nc_hle_boot: the GPU device,
 * its queues and the presenter's readiness, kept for the process (the app's
 * own screens draw through the presenter's overlay, with no run too).
 * False: no usable Vulkan device (or it was lost), why says so. */
bool nc_hle_gpu_init(char *why, size_t n)
{
    const char *lost = nc_hle_gpu_lost_why();
    const int r = lost ? -1 : hle_back_init();
    if (r && why && n) {
        snprintf(why, n, "%s", lost ? lost : g_hle_unavailable[0] ? g_hle_unavailable :
                 "no usable Vulkan device");
    }
    return r == 0;
}

void nc_hle_warm(void)
{
    if (!g_active && !nc_hle_gpu_lost_why()) {
        hle_back_warm();
    }
}

const char *nc_hle_fatal(void)
{
    return __atomic_load_n(&g_fatal[0], __ATOMIC_ACQUIRE) ? g_fatal : NULL;
}

int nc_hle_fatal_kind(void)
{
    return __atomic_load_n(&g_fatal[0], __ATOMIC_ACQUIRE) ? g_fatal_kind : NC_FATAL_NONE;
}

void nc_hle_save_caches(void)
{
    if (nc_hle_fatal_kind() != NC_FATAL_GPU_LOST && !nc_hle_gpu_lost_why()) {
        hle_back_save_caches();
    }
}

/* ------------------------------------------------------- the PC samplers */

/* The HLE's samplers (the stall monitor, the perf capture) read env->eip,
 * which here changes only at hooks and kernel calls: a long stretch of guest
 * code read as the last call's address (the DPC return stub, 80010f10). They
 * ask the vCPU thread instead: a SIGPROF there reads the host PC it stopped
 * at, a guest EIP in JIT code (the translator's block map) or the offset in
 * the executable in host code (addr2line on the unstripped build). */
#define SMP_SIGNAL SIGPROF
#define SMP_OUTSIDE 0x07FFFFFFu /* a host PC outside this library (libc, the driver) */

static bool g_smp_ready;
static uintptr_t g_smp_base;
static pthread_mutex_t g_smp_mu = PTHREAD_MUTEX_INITIALIZER;
#ifndef _WIN32
static pthread_t g_smp_thread;
static volatile uint32_t g_smp_pc;
static uint32_t g_smp_seq;
#endif

#ifdef _WIN32
/* Windows: the vCPU thread is suspended for the sample and its context read
 * (no signals); the same answers as smp_signal's. */
#include <windows.h>

static HANDLE g_smp_handle;

static uint32_t smp_value(uintptr_t pc)
{
    uint32_t eip;
    if (g_nc_idle_waiting) {
        return HLE_PC_IDLE;
    }
    if (nc_cpu_sample_pc(g_cpu, pc, &eip)) {
        return eip;
    }
    const uintptr_t off = pc - g_smp_base;
    return HLE_PC_HOST | (g_nc_in_sysop ? HLE_PC_SYSOP : 0) |
           (pc >= g_smp_base && off < ((uintptr_t)SMP_OUTSIDE << 4) ? (uint32_t)(off >> 4) : SMP_OUTSIDE);
}

static bool smp_sample(uint32_t *pc)
{
    if (!g_smp_ready) {
        return false;
    }
    bool ok = false;
    pthread_mutex_lock(&g_smp_mu);
    if (g_smp_ready && SuspendThread(g_smp_handle) != (DWORD)-1) {   /* (smp_end: under the lock) */
        CONTEXT ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(g_smp_handle, &ctx)) {
            *pc = smp_value(nc_cpu_context_pc(&ctx));
            ok = true;
        }
        ResumeThread(g_smp_handle);
    }
    pthread_mutex_unlock(&g_smp_mu);
    return ok;
}

/* The run's end: no samples of a vCPU thread that's gone, its handle closed */
static void smp_end(void)
{
    pthread_mutex_lock(&g_smp_mu);
    g_smp_ready = false;
    g_hle_pc_sampler = NULL;
    if (g_smp_handle) {
        CloseHandle(g_smp_handle);
        g_smp_handle = NULL;
    }
    pthread_mutex_unlock(&g_smp_mu);
}

/* On the vCPU thread, before it runs the title. */
static void smp_setup(void)
{
    Dl_info info;
    if (!dladdr((void *)smp_setup, &info) || !info.dli_fbase) {
        return;
    }
    g_smp_base = (uintptr_t)info.dli_fbase;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_smp_handle,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0)) {
        return;
    }
    g_smp_ready = true;
    g_hle_pc_sampler = smp_sample;
    nc_log("xbased-native-hle", "pc sampler: the vCPU thread suspended per sample, core at %p", info.dli_fbase);
}
#else
static void smp_signal(int sig, siginfo_t *si, void *uc)
{
#if defined(__aarch64__)
    const uintptr_t pc = (uintptr_t)nc_a64_mc(uc)->pc;
#else
    const uintptr_t pc = (uintptr_t)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
    uint32_t eip;
    uint32_t v;
    if (g_nc_idle_waiting) {
        v = HLE_PC_IDLE;
    } else if (nc_cpu_sample_pc(g_cpu, pc, &eip)) {
        v = eip;
    } else {
        const uintptr_t off = pc - g_smp_base;
        v = HLE_PC_HOST | (g_nc_in_sysop ? HLE_PC_SYSOP : 0) |
            (pc >= g_smp_base && off < ((uintptr_t)SMP_OUTSIDE << 4) ? (uint32_t)(off >> 4) : SMP_OUTSIDE);
    }
    g_smp_pc = v;
    __atomic_add_fetch(&g_smp_seq, 1, __ATOMIC_RELEASE);
}

static bool smp_sample(uint32_t *pc)
{
    if (!g_smp_ready) {
        return false;
    }
    bool ok = false;
    pthread_mutex_lock(&g_smp_mu);
    const uint32_t seq = __atomic_load_n(&g_smp_seq, __ATOMIC_ACQUIRE);
    if (g_smp_ready && pthread_kill(g_smp_thread, SMP_SIGNAL) == 0) {   /* (smp_end: under the lock) */
        /* the handler runs at the vCPU thread's next instruction: microseconds */
        for (int i = 0; i < 200 && !ok; i++) {
            if (__atomic_load_n(&g_smp_seq, __ATOMIC_ACQUIRE) != seq) {
                *pc = g_smp_pc;
                ok = true;
            } else {
                const struct timespec ts = {0, 10000};
                nanosleep(&ts, NULL);
            }
        }
    }
    pthread_mutex_unlock(&g_smp_mu);
    return ok;
}

/* The run's end: no signal to a vCPU thread that's gone (the handler stays
 * installed: SIGPROF is ours, the next run's vCPU thread takes it again) */
static void smp_end(void)
{
    pthread_mutex_lock(&g_smp_mu);
    g_smp_ready = false;
    g_hle_pc_sampler = NULL;
    pthread_mutex_unlock(&g_smp_mu);
}

/* On the vCPU thread, before it runs the title. */
static void smp_setup(void)
{
    Dl_info info;
    if (!dladdr((void *)smp_setup, &info) || !info.dli_fbase) {
        return;
    }
    g_smp_base = (uintptr_t)info.dli_fbase;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = smp_signal;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SMP_SIGNAL, &sa, NULL) != 0) {
        return;
    }
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SMP_SIGNAL);
    pthread_sigmask(SIG_UNBLOCK, &set, NULL);
    g_smp_thread = pthread_self();
    g_smp_ready = true;
    g_hle_pc_sampler = smp_sample;
    nc_log("xbased-native-hle", "pc sampler: SIGPROF on the vCPU thread, core library at %p", info.dli_fbase);
}


#endif

/* ------------------------------------------------------------ the probes */

bool nc_hle_hook_query(void *opaque, uint32_t eip)
{
    return g_active && hle_probe_at(eip);
}

void nc_hle_hook(NcKernel *k, NcFrame *f)
{
    HleCpu *env = &nc_hle_regs;
    const uint64_t *r = nc_frame_regs(f);
    for (int i = 0; i < 8; i++) {
        env->regs[i] = (uint32_t)r[i];
    }
    env->eip = (uint32_t)*nc_frame_rip(f);
    env->eflags = nc_frame_if(f) ? 0x202u : 0x002u;
    env->fs_base = g_fs_base;
    if (hle_probe_at(env->eip)) {
        hle_probe_hit(env);
    }
    nc_frame_bypass_hook(f); /* the title's code at eip runs */
}

void nc_hle_after_sysop(NcKernel *k)
{
    nc_hle_watch_rearm();
    nc_hle_host_flush();
}
