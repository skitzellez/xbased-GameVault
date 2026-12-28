/*
 * xbased HLE GPU — first-write barrier: the guest's first store to a page
 * armed for GPU work waits for that work (a landing, a copy reading it).
 */
#ifndef HW_XBOX_HLE_MEM_BARRIER_H
#define HW_XBOX_HLE_MEM_BARRIER_H

#include <stdbool.h>
#include <stdint.h>

void hle_barrier_init(uint64_t ram_size, uint64_t reserve);
/* The run's end (hle_end): its tables freed, every range and count reset */
void hle_barrier_end(void);
void hle_barrier_bound(uint64_t ram_size);
/* GPU work up to `value` depends on [pa, pa+len): the first CPU write waits. */
void hle_barrier_arm(uint32_t pa, uint32_t len, uint64_t value);
/* GPU work up to `value` (a landing, a copy that reads the range) has the
 * pages wholly inside [pa, pa+len) wait for it: the first CPU write waits
 * (an overlapped read into them too), their dirty bits kept for the
 * trackers (host.h hle_host_mem_rearm); a page the range shares, never (a
 * neighbour's stores there). */
void hle_barrier_arm_keep(uint32_t pa, uint32_t len, uint64_t value);
/* ... a copy queued to read [pa, pa+len) when it lands: every page of it
 * waits (no guard covers a copy's source) */
void hle_barrier_arm_src(uint32_t pa, uint32_t len, uint64_t value);
/* [pa, pa+len) is older than an image over it, until fill(pa, len) puts the
 * image there (push-buffer mode's frame on screen, which the GPU drew into
 * its own image): the guest's first access to a page of it, a read or a
 * write (the pages have no guest access meanwhile: host.h
 * hle_host_mem_noaccess), calls fill on the guest's thread, once, then waits
 * for what fill armed. One range at a time (one set before stays closed till
 * it's touched, and calls fill too); len 0 drops it. */
void hle_barrier_set_stale(uint32_t pa, uint32_t len, void (*fill)(uint32_t pa, uint32_t len));
/* Guards: [pa, pa + len) is older than the image a render target's draws
 * made (push-buffer mode): its pages lose guest access (arming again a range
 * armed already: drawn into again). The guest's first access to its bytes,
 * a read or a write, waits for the image's landing, the one asked for with
 * hle_barrier_guard_landing or else one the fill (hle_barrier_set_guard_fill:
 * on the guest's thread, read: the guest reads; the landing's value, 0 if
 * there is nothing to land) asks for, then has the memory: the guard goes
 * (the pages protected for write tracking first: the guest's stores from
 * then on are seen). Armed again while the guest waited, the pages are
 * given back anyway till the next arming. The guest's own bytes on a page a
 * target only shares are reached for it by the host (native/hle/dirty.c,
 * hle_mem_stale_neighbour), the page kept closed.
 * hle_barrier_set_stale(.., NULL) drops these too; hle_barrier_unguard one
 * (the image is going); hle_barrier_unguard_range every guard over
 * [pa, pa + len): memory there written by the host or a device (newer than
 * any image) or freed. hle_barrier_guard_drops: a count of guards dropped or
 * given back, for a caller that keeps its own note of what it guarded. */
enum { HLE_GUARD_NONE, HLE_GUARD_ARMED, HLE_GUARD_LANDING, HLE_GUARD_OPEN };
void hle_barrier_set_guard_fill(uint64_t (*fill)(uint32_t pa, uint32_t len, bool read));
void hle_barrier_guard(uint32_t pa, uint32_t len);
void hle_barrier_guard_landing(uint32_t pa, uint32_t len, uint64_t v);
int hle_barrier_guard_state(uint32_t pa, uint32_t len, uint64_t *v);
void hle_barrier_unguard(uint32_t pa, uint32_t len);
void hle_barrier_unguard_range(uint32_t pa, uint32_t len);
uint32_t hle_barrier_guard_drops(void);
/* Whether guest bytes [lo, hi) (on one page) are the guest's own beside a
 * guard's: a page a guard closed, none of its bytes a target's or a frame's.
 * 0: not; 1: they are (the host reaches them for the guest); 2: such
 * accesses come often there, and the page is given back (hot: no guard
 * closes it as its edge page from now on, the access runs again).
 * hle_barrier_guard_stats: the accesses served so, the pages made hot. */
int hle_mem_stale_neighbour(uint32_t lo, uint32_t hi);
void hle_barrier_guard_stats(uint64_t *neighbours, uint64_t *hot);
/* Whether the page of pa is hot so (any thread) */
bool hle_barrier_page_hot(uint32_t pa);
/* Guest memory freed (native/core/vm.c): the guards over it dropped, its
 * pages hot no more, the free counted. hle_barrier_frees: how often
 * [pa, pa + len)'s pages were freed so far, a count that moves when the
 * title gives any of them back (mem/pageuse.h: the memory is another
 * owner's from then on). */
void hle_barrier_freed(uint32_t pa, uint32_t len);
uint32_t hle_barrier_frees(uint32_t pa, uint32_t len);
/* The pages between the first and the last of [pa, pa + len), a target's
 * whose image may be newer than memory with no guard over it (pb/pbdraw.c's
 * old paths): their dirty bits alone tell the CPU's writes, so a store to
 * another page of the same host page never sets them (host pages larger
 * than 4 KiB: native/hle/dirty.c nc_hle_beside_stored). on false, or freed:
 * no more. hle_mem_inner_page: any thread. */
void hle_mem_inner(uint32_t pa, uint32_t len, bool on);
bool hle_mem_inner_page(uint32_t pa);
void hle_mem_stale_access_rw(uint32_t pa, bool write);
/* Guest RAM the host wrote through the RAM view (device models, HLE copies:
 * host.h hle_host_mem_set_dirty): counted as its pages' writes. */
void hle_mem_host_wrote(uint32_t pa, uint32_t len);
/* Was [pa, pa+len) written by the CPU since the last call (HLE dirty bits,
 * then cleared)? Texture snapshots use it to see writes made without Lock
 * (a dirty bitmap over the object's range). True when unknown. */
bool hle_mem_written(uint32_t pa, uint32_t len);
/* Guest RAM written by the emulated GPU (a copy the decode performs): the
 * next hle_mem_written() over it sees the write. */
void hle_mem_mark_written(uint32_t pa, uint32_t len);
/* ... by a target's image landing there: the same, the target's guard kept
 * (host.h hle_host_mem_landed). */
void hle_mem_mark_landed(uint32_t pa, uint32_t len);
/* Writes reported to [pa, pa + len)'s pages (first-write faults, host
 * writes), summed, and those of its first and last pages: a range written
 * since an earlier look has a larger sum (0: not counted, XBASED_HLE_NO_CLEAN).
 * each: every page's too, in order (NULL: not wanted). */
uint64_t hle_mem_wseq_sum(uint32_t pa, uint32_t len, uint32_t *first, uint32_t *last, uint32_t *each);
/* ... the same counted by blocks of 64 pages over the range (a coarse look:
 * unchanged, no page of it was written) */
uint64_t hle_mem_wseq_blocks(uint32_t pa, uint32_t len);
/* A count of the writes reported anywhere: unchanged, no sum above moved. */
uint32_t hle_mem_write_epoch(void);
/* GPU progress source (the back end's timeline). */
void hle_barrier_set_waiter(uint64_t (*completed)(void), void (*wait)(uint64_t));
/* Before a first write waits for `value`: the producer that may still hold
 * it open closes it (push-buffer mode's decode thread), else the wait could
 * outlast it. NULL: none. */
void hle_barrier_set_flush(void (*flush)(uint64_t value));
/* Push-buffer mode: [pa, pa + len) was just copied for a draw, and a later
 * draw the decoder hasn't reached may read it again. The guest's first
 * store into those bytes calls catch_up (hle_barrier_set_catch_up) on the
 * guest's thread first: it returns once the decoder has read what the guest
 * pushed before the store. */
void hle_barrier_arm_copied(uint32_t pa, uint32_t len);
void hle_barrier_set_catch_up(void (*catch_up)(void));
/* The guest waits for the decoder at each of its pushes meanwhile, every
 * store after what it copied: hle_barrier_arm_copied has nothing to arm. */
void hle_barrier_set_synced(bool on);
/* Push-buffer mode's visibility-test reports. The console's GPU writes one
 * soon after the guest pushes its GET_REPORT; ours once the GPU ran the
 * test, often after the title has read it. The scout (the guest's thread,
 * at each PUT it writes) passes each report it finds with the frame it is in
 * (the swaps pushed before it): its page goes without guest access. A guest
 * access to the page then waits until the page's reports of earlier frames
 * are written (the decoder caught up, the GPU done; 30 ms at most) and gives
 * the page back. The decoder passes each report it reaches, the back end
 * each it writes. scout: scans to the guest's PUT, returns the frame it is
 * in (NULL: no gate). held: whether the decoder waits on the guest itself (a
 * trap for its interrupt handler, the FIFO access it turned off, a flip
 * stall): a report it hasn't reached can't come while the guest waits. */
void hle_barrier_report_pushed(uint32_t pa, uint32_t frame);
void hle_barrier_report_decoded(uint32_t pa);
void hle_barrier_report_written(uint32_t pa);
void hle_barrier_set_report_scout(uint32_t (*scout)(void), bool (*held)(void));
/* The gate's counts: accesses that waited, their time, waits given up after
 * 30 ms, and at once (the decoder held by the guest short of the report). */
void hle_barrier_report_stats(uint64_t *waits, uint64_t *ns, uint64_t *timeouts, uint64_t *held);
/* The host, at the guest's first store to a page tracking made clean
 * (host.h hle_host_mem_test_and_clear). */
void hle_mem_first_write(uint64_t ram_addr, unsigned size);
/* A device write to [pa, pa + len) that another thread makes later (an
 * overlapped file read): the GPU value it must wait for, as a first write
 * would (0: none), the producer flushed meanwhile; hle_mem_wait_fence on
 * that thread before the write. Leaves the pages' tracking alone: the
 * writer reports the write (hle_host_mem_set_dirty) once done. */
uint64_t hle_mem_write_fence(uint32_t pa, uint32_t len);
void hle_mem_wait_fence(uint64_t value);


typedef struct HleBarrierStats {
    uint64_t traps, waits, wait_ns;
    uint64_t armed;                 /* traps on pages armed for GPU reads (else: dirty tracking) */
    uint64_t unarmed;               /* traps with nothing armed: always a bug */
} HleBarrierStats;
HleBarrierStats hle_barrier_stats(void);
/* debug: the guest RAM pages (PA >> 12) whose first write waited, the last
 * few (newest first); returns how many */
unsigned hle_barrier_wait_pages(uint32_t *pages, unsigned max);

#endif
