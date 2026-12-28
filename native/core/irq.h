/*
 * xbased native core — interrupt lines.
 *
 * Devices set line levels from any host thread (PCI lines are level
 * triggered, a Latched interrupt's line takes its rises: nc_irq_edge). An
 * asserted line rings the CPU's doorbell, so the guest leaves at its next
 * block for the kernel to deliver the interrupt, and wakes the scheduler if
 * the guest CPU is idle.
 */
#ifndef NATIVE_CORE_IRQ_H
#define NATIVE_CORE_IRQ_H

#include "native/cpu/cpu.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NC_IRQ_LINES 16

/* The CPU whose doorbell asserted lines ring (set once it exists), on its
 * host thread. */
void nc_irq_attach(NcCpu *cpu);
/* Whether the caller is that thread (the guest CPU's). */
bool nc_irq_cpu_thread(void);
void nc_irq_set(unsigned line, bool level);
/* Bit n set: line n asserted. */
uint32_t nc_irq_lines(void);
/* The longest a line stayed up before the guest took it (ns), since the last
 * reset. */
uint64_t nc_irq_latency_max(unsigned line, bool reset);
/* When an asserted line rose (host monotonic ns; 0: not up), and now. */
uint64_t nc_irq_rise_ns(unsigned line);
uint64_t nc_irq_now_ns(void);
/* The guest CPU's host thread: its CPU time when an asserted line rose, and
 * now (ns; 0: unknown). Over a late delivery, how long it ran: about all of
 * it, translated code or a host call kept it from the kernel; little, the
 * host didn't run it. */
uint64_t nc_irq_rise_cpu_ns(unsigned line);
uint64_t nc_irq_cpu_ns(void);
/* debug (NC_IRQ_SCHED=1): the thread's run delay (runnable, waiting for a
 * host CPU; schedstat) when the line rose, and now (ns; 0: off). Over a late
 * delivery it ran little: this much of it waited for a CPU, the rest it
 * slept or blocked. */
uint64_t nc_irq_rise_delay_ns(unsigned line);
uint64_t nc_irq_delay_ns(void);
/* Unmasks (on) or masks a line: KeConnectInterrupt / KeDisconnectInterrupt. */
void nc_irq_enable(unsigned line, bool on);
/* A line in edge mode (on: its interrupt is Latched) or level mode. In edge
 * mode a rise is pending until nc_irq_take, as the PIC latches it; the
 * line's level after that doesn't count. */
void nc_irq_edge(unsigned line, bool on);
void nc_irq_take(unsigned line);
/* Blocks until a line is asserted, work is posted, or the host monotonic
 * time reaches deadline_ns (0: wait for a line only, up to max_ns). Returns
 * the lines. */
uint32_t nc_irq_idle_wait(uint64_t deadline_ns, uint64_t max_ns);
/* The kernel's clock thread at each tick: ends such a wait whose time has
 * come (by itself it ends up to two milliseconds late on Windows). */
void nc_irq_tick(void);
/* A spin-wait's idle wait (kernel/ke.c nc_ke_spin), which a device's write
 * to a word the loop reads also ends (nc_irq_ram_written): the GPU's
 * semaphores and reports, which no interrupt follows. Entered with the
 * words' physical addresses (at most 4) before they are read (its count of
 * such writes back), then waited with that count (*written whether one
 * ended it), or left without waiting. */
uint32_t nc_irq_spin_enter(const uint32_t *pa, int n);
void nc_irq_spin_leave(void);
uint32_t nc_irq_spin_wait(uint64_t deadline_ns, uint64_t max_ns, uint32_t writes, bool *written);
/* A device wrote guest RAM at physical [pa, pa + len) (hle dirty tracking):
 * ends a spin-wait's wait on a word there */
void nc_irq_ram_written(uint32_t pa, uint32_t len);
/* Work for the kernel from a host thread (a disc read done): rings the
 * doorbell and wakes an idle wait as a line does, but delivers no interrupt.
 * nc_irq_take_work says whether any was posted since it last asked. */
void nc_irq_post_work(void);
bool nc_irq_take_work(void);
/* The console's speed, 1 its own (fast forward: n times as fast, #871): its
 * clocks (the kernel's, RDTSC), its vblanks, its sound's frames and its
 * drives' time all go by it, so whatever a title paces itself by goes as
 * fast, as far as the computer keeps up. Any thread; the devices look at it
 * as they go, the guest's clocks change at the guest CPU's next kernel entry. */
void nc_speed_set(unsigned n);
unsigned nc_speed(void);
/* The fine part of it, beside a display a little faster or slower than the
 * console's own refresh rate (nv2a.c keep_time): in millionths over the
 * console's speed (0: its own). The whole console goes by it, as above. */
void nc_speed_fine_set(int ppm);
int nc_speed_fine(void);
/* The two as one, Q32, and a time of the console's as long as the host has it
 * at them. */
#define NC_SPEED_OWN (1ull << 32)
uint64_t nc_speed_q32(void);
uint64_t nc_speed_host(uint64_t t);
/* The emulation paused or resumed (the front end's pause). The
 * guest's CPU stops at its next kernel entry (nc_kernel_pause_point); a
 * device thread that runs on its own checks nc_paused and waits in
 * nc_pause_wait (until resumed). */
void nc_pause_set(bool on);
/* A savestate's load holds the machine while it replaces it, whatever the
 * front end asks meanwhile. */
void nc_pause_load(bool on);
bool nc_paused(void);
void nc_pause_wait(void);
/* Savestates: a device thread that waits in nc_pause_wait registers once
 * (its name for the logs); nc_pause_quiesce waits, paused, until every
 * registered thread is there (false after timeout_ns: *who names one that
 * isn't). nc_pause_kick wakes the guest CPU's pause wait for its work
 * (nc_pause_cpu_work) without resuming. */
void nc_pause_register(const char *name);
/* A registered thread idle in a wait of its own (nothing to do until the
 * guest acts): counts as parked meanwhile. */
void nc_pause_idle(bool on);
bool nc_pause_quiesce(uint64_t timeout_ns, const char **who);
void nc_pause_kick(void);
/* The guest CPU's thread, paused: whether nc_pause_kick asked since it last
 * looked. */
bool nc_pause_cpu_work(void);
/* The lines' mask and levels (a savestate's), and setting them back. */
void nc_irq_state(uint32_t *enabled, uint32_t *lines);
void nc_irq_state_set(uint32_t enabled, uint32_t lines);
/* set while the guest CPU's thread waits in nc_irq_idle_wait (the samplers' idle) */
extern volatile int g_nc_idle_waiting;
/* The run ending (native/dev nc_dev_stop): the registered device threads'
 * nc_pause_wait returns at once from now on, paused or not, so each sees
 * its stop and ends. Undone by nc_irq_end. */
void nc_pause_release(void);
/* The run ended (nc_dev_end, every device thread joined, the guest CPU's
 * thread gone): lines, mask, the CPU attached, the pause (not paused) and
 * its registered threads as before the first run. The next run's
 * nc_irq_attach attaches its CPU. */
void nc_irq_end(void);

#ifdef __cplusplus
}
#endif

#endif
