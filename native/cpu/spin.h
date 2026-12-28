/*
 * xbased native core — spin-waits in the title's code: a loop that only
 * reads memory and compares, until an interrupt or another thread changes
 * what it reads (Halo 2 waits for its vblank count so, ~25 ms a frame).
 * The translators end such a loop's first block with NC_SYSOP_SPIN
 * (cpu.h), and the kernel lets the host's thread sleep until the next
 * interrupt instead of spinning (ke.c nc_ke_spin).
 *
 * And delay loops: a loop that only counts, its count in memory (a volatile
 * variable's), so that the console's CPU takes a known time in it:
 *     add dword [ebp-8], 1 / cmp dword [ebp-8], eax / jb
 * AFL Live 2003, GTA III, Vice City and Max Payne 2 wait so, 0xFFFFFFF
 * passes, for the controllers to come up after XInitDevices: 2 s on the
 * console, a tenth or less here, and the controllers weren't there yet (no
 * button skipped AFL Live's opening movies, #194). They leave with the same
 * NC_SYSOP_SPIN, and the kernel has them last what they last there. The
 * empty loops a compiler leaves in ordinary code count in a register: those
 * stay as they are.
 */
#ifndef NC_CPU_SPIN_H
#define NC_CPU_SPIN_H

#include <stdbool.h>
#include <stdint.h>

#include <Zydis/Zydis.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Whether the guest code at eip begins a spin-wait: its instructions up to
 * the last jump back to eip (*end: the first byte after it) only load from
 * memory, compare and branch, write no memory, and every register they
 * write is written before it is read in each pass, so a pass changes
 * nothing that the next one could see. readable(va, n): the guest bytes
 * can be read, base + va on the host (NULL where the guest's addresses are
 * the host's). The loop's loads are kept for nc_spin_reads. */
bool nc_spin_analyze(const ZydisDecoder *dec, const uint8_t *base, uint32_t eip, bool (*readable)(uint32_t va, uint32_t n),
                     uint32_t *end);

/* The addresses the spin-wait at eip loads from with these registers (x86
 * order): how many, at most max; -1 if no spin-wait at eip is known. */
int nc_spin_reads(uint32_t eip, const uint32_t gpr[8], uint32_t *ea, int max);

/* Whether a pass of the spin-wait at eip with these registers, and memory as
 * read gives it (n bytes at va), comes back to eip. False: it leaves, what
 * the loop waits for is there already (or no spin-wait at eip is known). */
bool nc_spin_goes_on(uint32_t eip, const uint32_t gpr[8], uint32_t (*read)(void *ctx, uint32_t va, unsigned n), void *ctx);

/* Whether the loop found at eip is a delay loop, and its counter's address. */
bool nc_spin_counter(uint32_t eip, const uint32_t gpr[8], uint32_t *ea);

/* How many passes the delay loop at eip has left, the one that leaves it
 * included, its counter at count; *step: what each adds to it. 0: it wraps
 * round first, or never ends. */
uint32_t nc_spin_passes(uint32_t eip, const uint32_t gpr[8], uint32_t count, int32_t *step);

/* The loop at eip is no spin-wait from now on (what it reads changes without
 * an interrupt: a device's write, the GPU's semaphore): nc_spin_analyze
 * refuses it, its block translated again by the caller runs it as it is. */
void nc_spin_refuse(uint32_t eip);

/* Every loop found and refused forgotten (the CPU's end, nc_cpu_destroy):
 * the next run starts with none, as a fresh process does. */
void nc_spin_reset(void);

#ifdef __cplusplus
}
#endif

#endif
