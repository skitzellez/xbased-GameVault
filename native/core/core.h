/*
 * xbased native core — boot and run a title.
 */
#ifndef NATIVE_CORE_CORE_H
#define NATIVE_CORE_CORE_H

/* siginfo's si_code of a SIGFPE the platform's fault handler passes on: a
 * quotient that doesn't fit, not a divisor of zero (fault_win.c) */
#define NC_FPE_OVERFLOW 0x4E43

#include "native/core/vm.h"
#include "native/core/xbe_load.h"
#include "native/core/xdvdfs.h"
#include "native/cpu/cpu.h"
#include "native/kernel/kernel.h"

#include <signal.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NcCore {
    NcVm vm;
    NcDisc disc;
    NcKernel kernel;
    NcXbe xbe;
    NcCpu *cpu;
} NcCore;

/* Sets up guest memory and the kernel, loads default.xbe from the disc and
 * prepares the title's main thread. Takes ownership of disc_fd. */
bool nc_core_boot(NcCore *c, int disc_fd);
/* The next boot goes into the savestate at path (native/state): the XBE it
 * was running boots, then the state replaces what the boot made. */
void nc_core_set_loadstate(const char *path);
/* The disc's program to boot instead of default.xbe (its path on the disc,
 * either slash; "" or "default.xbe" for that one), the xbe= option. */
void nc_core_set_xbe(const char *name);
/* The next boot is a relaunch: it boots the XBE the launch data page the
 * run before handed over names (nc_kernel_relaunch_take) instead of
 * default.xbe. */
void nc_core_set_relaunch(bool on);
/* The next boot is the dashboard's (C:\xboxdash.xbe), with no disc: the app's
 * Dashboard, where Xbox Live accounts are made. */
void nc_core_set_dashboard(bool on);
/* The next boot is the hard disk's program at path (an Xbox path,
 * \Device\Harddisk0\PartitionN\...), with no disc, as the dashboard's:
 * the boot animation before a game (#819). NULL or "": none. */
void nc_core_set_hdd_xbe(const char *path);

/* Runs the guest until it stops; logs its summary. */
void nc_core_run(NcCore *c);
/* Any thread: the run stops, the guest's CPU leaving at its next kernel
 * entry (why: the log's reason), so nc_core_run returns; asked before the
 * guest runs, it doesn't start. A read on the disc waiting lets go. */
void nc_core_stop(NcCore *c, const char *why);
/* The run's end, after nc_core_stop and with nc_core_run's thread joined:
 * the GPU's, the devices' and the kernel's threads stopped, then every part
 * as a new process has it (the process's own kept: the address space, the
 * presenter, the fault handlers), so the next nc_core_boot boots as the
 * first did. relaunch: the title's handoff (its launch page, the memory it
 * keeps) stays for the next boot, which the app makes a relaunch's
 * (nc_core_set_relaunch); otherwise it is dropped. */
void nc_core_end(NcCore *c, bool relaunch);
/* nc_core_end leaves the title's translated code and its memory maps to a
 * thread of its own: this waits for it, before anything of the next run
 * starts (win_main.c game_run). */
void nc_core_left_wait(void);
/* The part nc_core_end is in (for the log when it doesn't finish), NULL
 * outside it */
extern const char *volatile nc_core_end_step;
/* Counts up as its long parts go on (a pipeline, a texture let go of): slow is not stuck */
extern volatile uint32_t nc_core_end_beat;
/* Set when it is stuck: called again and again by the app's thread while it waits (Game Vault opened again from there:
 * no other thread can), NULL otherwise */
extern void (*volatile nc_core_end_stuck)(void);

/* The core works through faults: device registers (MMIO), the HLE GPU's
 * dirty tracking and the JIT's call-ret stack all trap. A front end's
 * SIGSEGV/SIGBUS handler calls this first; true means handled (return from
 * the handler), false that the fault is someone else's. */
bool nc_core_fault(NcCore *c, int sig, siginfo_t *info, void *ucontext);
/* x86-64 (fault_win.c; on Linux over SIGSEGV): a vectored exception handler that hands the
 * process's access violations to nc_core_fault for c. */
void nc_core_fault_install(NcCore *c);
/* Called first by the crash handler (an unhandled exception): the HLE GPU's
 * note of a driver crash (hw/xbox/hle/vk/drvcrash.h). NULL: none. */
extern void (*nc_crash_hook)(void);
/* Linux, Android, macOS (crash_posix.c): the crash handler, as the app starts
 * and before the first nc_core_fault_install, which installs Windows' own. */
void nc_crash_install(void);

#ifdef __cplusplus
}
#endif

#endif
