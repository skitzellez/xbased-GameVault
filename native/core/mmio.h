/*
 * xbased native core — device MMIO.
 *
 * Device windows (0xFD000000 NV2A, 0xFE800000 APU, ...) stay unmapped in the
 * guest reservation. A guest access faults; the fault handler replays the
 * x86-64 instruction the translator emitted (cpu/x64emu.h) against the
 * device and resumes after it. Accesses are counted per (guest address,
 * direction) for the dumps.
 */
#ifndef NATIVE_CORE_MMIO_H
#define NATIVE_CORE_MMIO_H

#include "native/core/vm.h"

#include <signal.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NcMmioDev {
    const char *name;
    uint32_t base, size;
    /* off is relative to base; size is 1, 2, 4 or 8 bytes. */
    uint64_t (*read)(void *opaque, uint32_t off, unsigned size);
    void (*write)(void *opaque, uint32_t off, uint64_t value, unsigned size);
    void *opaque;
    /* optional: false while the guest's own mapping has the address (its
     * access then runs as one to memory) */
    bool (*owns)(void *opaque, uint32_t off);
} NcMmioDev;

void nc_mmio_register(const NcMmioDev *dev);

/* From a SIGSEGV/SIGBUS handler: handles the fault if it is a device access
 * the decoder knows. Returns false to let the caller report the fault. */
bool nc_mmio_fault(const NcVm *vm, const siginfo_t *info, void *ucontext);

/* From a SIGSEGV handler on guest RAM: the guest physical bytes [*lo, *hi)
 * the faulting load or store reaches, and whether it stores. False if the
 * decoder doesn't know the instruction or its bytes aren't on one page. */
bool nc_ram_access_span(const NcVm *vm, const siginfo_t *info, void *ucontext, uint32_t *lo,
                        uint32_t *hi, bool *store);
/* Whether the faulting access only reads (a copy's source included, which
 * nc_ram_access_span turns down); false if unsure. */
bool nc_ram_fault_reads(const siginfo_t *info, void *ucontext);
/* ... that access done through the host's view of RAM (the guest's page
 * keeps its protection), stored(pa, n) told before each store, and the
 * guest resumed after the instruction. False if it can't be (the caller
 * lets the access run on its own). */
bool nc_ram_emulate(NcVm *vm, const siginfo_t *info, void *ucontext,
                    void (*stored)(uint32_t pa, uint32_t n));
#ifdef NC_VM_GROUPS
/* Host pages larger than the guest's (vm.c): a fault a neighbouring guest
 * page's protection made, the access made by the host. 1 made; 2 the fault
 * is the guest page at *real's own, handled as if there; 0 neither. stored:
 * a store made, told before it; beside: a page of the same host page, not
 * stored to, counted written so that the host page opens
 * (nc_vm_grp_stored). And how many so far. */
int nc_vm_grp_fault(NcVm *vm, const siginfo_t *info, void *ucontext, void (*stored)(uint32_t pa, uint32_t n),
                    void (*beside)(uint32_t pa, uint32_t n), uint32_t *real);
extern uint64_t g_nc_grp_faults;
#endif

/* Writes the busiest MMIO sites to fd. */
void nc_mmio_dump_stats(int fd);
/* A device access at guest physical/virtual addr (the windows are identity
 * mapped) without a fault: false if no device is there. */
bool nc_mmio_access(uint32_t addr, unsigned bytes, bool store, uint64_t *v);
/* A device's write handler, its store unable to complete yet (the APU's
 * voice locks): true if the guest's instruction runs again (nc_mmio_access's
 * stores, the x86mmio sites: interrupts are taken in between), the write
 * then undone; false, it must complete as it is. */
bool nc_mmio_retry(void);
/* After nc_mmio_access: the device asked for its store to run again. */
bool nc_mmio_take_retry(void);
/* Accesses emulated so far. */
uint64_t nc_mmio_total(void);
/* The run ended (nc_dev_end): no device registered, the counts at 0. */
void nc_mmio_end(void);
/* Host faults the core handled, by kind (core.c nc_core_fault; each costs an
 * exception): guest stores to pages write tracking cleaned, device registers
 * reached by a fault (not yet hooked sites). */
extern uint64_t g_nc_faults_dirty, g_nc_faults_mmio;
/* ... the same as arrays: up to max of the busiest, their counts; cleared */
unsigned nc_mmio_fault_top(uint32_t *eips, uint32_t *counts, unsigned max);
/* debug: the guest RAM pages (PA >> 12) of write-tracking faults, sampled
 * (1 in 64), the busiest since the last call, with their counts; cleared
 * (native/hle/dirty.c) */
unsigned nc_hle_dirty_top(uint32_t *pages, uint32_t *counts, unsigned max);

#ifdef __cplusplus
}
#endif

#endif
