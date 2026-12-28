/*
 * xbased native core — the core's faults on Windows: a vectored exception
 * handler hands access violations to nc_core_fault (MMIO, the dirty
 * tracking, a title's pager, a guest's own page fault) as the Linux
 * build's SIGSEGV handler does (compat/linux/seh.c), the exception's CONTEXT
 * as the ucontext. Anything
 * else, and faults that aren't the core's, go on to whoever handles them
 * (structured exception handlers: the Vulkan driver's own probes among
 * them), then to the front end's report.
 */
#ifdef _WIN32
#include <windows.h>
#else
#include "nc_winapi.h"  /* compat/linux: the vectored handlers over SIGSEGV */
#include <signal.h>
#endif

#include "native/core/core.h"

#if defined(_WIN32) && defined(__aarch64__)
#include "native/core/fault_a64.h"

_Static_assert(offsetof(NcA64WinContext, cpsr) == offsetof(CONTEXT, Cpsr) &&
                   offsetof(NcA64WinContext, mc.regs) == offsetof(CONTEXT, X) &&
                   offsetof(NcA64WinContext, mc.sp) == offsetof(CONTEXT, Sp) &&
                   offsetof(NcA64WinContext, mc.pc) == offsetof(CONTEXT, Pc) &&
                   offsetof(NcA64WinContext, v) == offsetof(CONTEXT, V) &&
                   offsetof(NcA64WinContext, fpcr) == offsetof(CONTEXT, Fpcr),
               "CONTEXT as NcA64WinContext");

uintptr_t nc_cpu_context_pc(const void *ucontext)
{
    return (uintptr_t)((const CONTEXT *)ucontext)->Pc;
}

/* The host's FPCR: a fault in translated code comes with the guest's
 * (rounding, flush to zero), which the handler's own C code mustn't run with.
 * The exception's CONTEXT puts the interrupted one back. */
static uint64_t g_host_fpcr;

static void host_fpcr_on(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, fpcr" : "=r"(v));
    if (v != g_host_fpcr) {
        __asm__ volatile("msr fpcr, %0" ::"r"(g_host_fpcr));
    }
}
#endif

/* The run's core (nc_core_fault_install), NULL between runs: the handler,
 * installed once for the process, passes every fault on then. */
static NcCore *g_fault_core;
static void *g_fault_handler;

static LONG CALLBACK on_exception(PEXCEPTION_POINTERS ep)
{
    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    NcCore *const core = __atomic_load_n(&g_fault_core, __ATOMIC_ACQUIRE);
#if defined(_WIN32) && defined(__aarch64__)
    if (core) {
        host_fpcr_on();
    }
#endif
    siginfo_t info;
    memset(&info, 0, sizeof(info));
#ifdef _WIN32
    if (core && (er->ExceptionCode == EXCEPTION_INT_DIVIDE_BY_ZERO || er->ExceptionCode == EXCEPTION_INT_OVERFLOW)) {
        /* a guest DIV/IDIV's #DE in translated code */
        info.si_signo = SIGFPE;
        info.si_code = er->ExceptionCode == EXCEPTION_INT_OVERFLOW ? NC_FPE_OVERFLOW : 0;
#ifdef XBASED_UWP
        if (!nc_core_fault(core, SIGFPE, &info, ep->ContextRecord)) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        nc_cpu_code_ready();
        return EXCEPTION_CONTINUE_EXECUTION;
#else
        return nc_core_fault(core, SIGFPE, &info, ep->ContextRecord) ? EXCEPTION_CONTINUE_EXECUTION
                                                                     : EXCEPTION_CONTINUE_SEARCH;
#endif
    }
#endif
    if (!core || er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    info.si_signo = SIGSEGV;
    info.si_addr = (void *)er->ExceptionInformation[1];
#ifdef _WIN32
    info.nc_write = er->ExceptionInformation[0] == 1;
#endif
    nc_cpu_fault_note_write(er->ExceptionInformation[0] == 1);
#ifdef XBASED_UWP
    if (!nc_core_fault(core, SIGSEGV, &info, ep->ContextRecord)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    nc_cpu_code_ready();    /* (the fault may have invalidated code: jit_mem.h) */
    return EXCEPTION_CONTINUE_EXECUTION;
#else
    return nc_core_fault(core, SIGSEGV, &info, ep->ContextRecord) ? EXCEPTION_CONTINUE_EXECUTION
                                                                   : EXCEPTION_CONTINUE_SEARCH;
#endif
}

#ifdef _WIN32
/* The frame above c's: false, none to be found */
static bool unwind(CONTEXT *c)
{
    DWORD64 img = 0;
#if defined(__aarch64__)
    const DWORD64 pc = c->Pc;
#else
    const DWORD64 pc = c->Rip;
#endif
    PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(pc, &img, NULL);
    if (fe) {
        void *hd = NULL;
        DWORD64 est = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, pc, fe, c, &hd, &est, NULL);
        return true;
    }
#if defined(__aarch64__)
    c->Pc = c->Lr;      /* a leaf, or translated code (its caller isn't told) */
    return c->Pc != pc;
#else
    if (IsBadReadPtr((void *)c->Rsp, 8)) {
        return false;
    }
    c->Rip = *(DWORD64 *)c->Rsp;
    c->Rsp += 8;
    return true;
#endif
}

/* A crash nobody handled: where (this executable's offsets, for the map or
 * llvm-symbolizer), and the frames under it, in the log. */
static LONG WINAPI on_crash(PEXCEPTION_POINTERS ep)
{
    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    extern IMAGE_DOS_HEADER __ImageBase;
    HMODULE self = (HMODULE)&__ImageBase;     /* this module (also when it is not the .exe) */
    CONTEXT c = *ep->ContextRecord;
    if (nc_crash_hook) {
        nc_crash_hook();                /* a driver crash in a shader build: noted (drvcrash.h) */
    }
    nc_log("xbased-native", "crash: exception %08lx at %p (exe+%llx), address %p, thread %lu",
           er->ExceptionCode, er->ExceptionAddress, (unsigned long long)((uintptr_t)er->ExceptionAddress - (uintptr_t)self),
           er->NumberParameters > 1 ? (void *)er->ExceptionInformation[1] : NULL, GetCurrentThreadId());
    for (int k = 0; k < 24 && nc_cpu_context_pc(&c); k++) {
        const uintptr_t pc = nc_cpu_context_pc(&c);
        HMODULE m = NULL;
        char name[MAX_PATH] = "?";
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)pc, &m);
        if (m) {
            GetModuleFileNameA(m, name, sizeof(name));
        }
        const char *base = strrchr(name, '\\');
        nc_log("xbased-native", "crash:   #%d %s+%llx", k, base ? base + 1 : name,
               (unsigned long long)(pc - (uintptr_t)m));
        if (!unwind(&c)) {
            break;
        }
    }
    fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}

#endif

/* c's run from now; NULL at a run's end (before its CPU and memory go):
 * faults are nobody's until the next run's install. The handler itself is
 * installed by the first call and kept for the process. */
void nc_core_fault_install(NcCore *c)
{
    __atomic_store_n(&g_fault_core, c, __ATOMIC_RELEASE);
    if (c && !g_fault_handler) {
#if defined(_WIN32) && defined(__aarch64__)
        __asm__ volatile("mrs %0, fpcr" : "=r"(g_host_fpcr));
#endif
        /* behind the translator's own (the interrupt poll), in front of the rest */
        g_fault_handler = AddVectoredExceptionHandler(1, on_exception);
#ifdef _WIN32
        SetUnhandledExceptionFilter(on_crash);
#ifdef XBASED_UWP
        {
            extern void xb_gv_use_crash_filter(LONG(WINAPI * filter)(EXCEPTION_POINTERS *));
            xb_gv_use_crash_filter(on_crash);
        }
#endif
#endif
    }
}
