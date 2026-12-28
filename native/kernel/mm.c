/*
 * xbased native core — memory manager.
 *
 * Virtual memory (NtAllocateVirtualMemory and friends) in the title's
 * 0x00010000-0x7FFE0000 range: reservations at 64 KiB granularity, commits
 * backed page by page with physical RAM (contiguous runs where possible).
 * Contiguous and system memory come from physical RAM top-down and are
 * reached through the 0x80000000 window, so VA = 0x80000000 | PA there.
 */
#include "native/kernel/kernel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MEM_COMMIT   0x1000u
#define MEM_RESERVE  0x2000u
#define MEM_DECOMMIT 0x4000u
#define MEM_RELEASE  0x8000u
#define MEM_FREE     0x10000u
#define MEM_PRIVATE  0x20000u
#define MEM_TOP_DOWN 0x100000u
#define MEM_NOZERO   0x800000u
#define MEM_IMAGE    0x1000000u

#define PAGE_NOACCESS  0x01u
#define PAGE_READWRITE 0x04u

/* PAGE_READONLY or PAGE_EXECUTE_READ, the cache bits aside: a store faults. */
static bool prot_read_only(uint32_t protect)
{
    return (protect & 0xFFu) == 0x02u || (protect & 0xFFu) == 0x20u;
}

#define USER_LO   0x00010000u
#define USER_HI   0x7FFE0000u
#define VA_GRAIN  0x10000u
#define MAX_REGIONS 4096
/* Contiguous blocks: as many as RAM has pages (128 MiB's), so that only the
 * memory runs out, as on the console. SNK vs. Capcom: SVC Chaos makes
 * thousands of 1365-byte ones at boot: past 4096 every one failed with 10
 * MiB free, and a disc read into a block it didn't get sent it back to the
 * dashboard from the Neo Geo screen. */
#define MAX_CONTIG  32768

typedef struct Region {
    uint32_t base, size, protect;
    bool image;
} Region;

static Region g_regions[MAX_REGIONS];
static unsigned g_nregions;

typedef struct Contig {
    uint32_t va, size;
    uint32_t ra;    /* the caller's return address (who holds the memory) */
    uint32_t slack; /* free pages above it it took (contig_alloc), freed with it */
    uint32_t protect; /* its pages' protection, cache bits included (MmQueryAddressProtect);
                         0: PAGE_READWRITE (a state from before it was kept) */
} Contig;

static Contig g_contig[MAX_CONTIG];
static unsigned g_ncontig;

/* The protection MmSetAddressProtect gave a page of a contiguous block, by
 * its physical page (0: none, the block's own). Each page has its own on the
 * console: Fireblade takes its levels' memory from one 50 MB block, makes
 * the GPU's parts write-combined and asks the next free page's protection
 * before each piece, to start another page where the kind changes. With one
 * for the whole block every small piece took a page of its own, and the
 * first mission ran out of it (a null pointer written, #221). Not in the
 * savestates: after one is loaded the block's own again. */
#define PROT_PAGES 0x10000u
static uint16_t g_page_prot[PROT_PAGES];

/* the pages [va, va + size) of the window: this protection (0: their block's) */
static void page_prot_set(uint32_t va, uint32_t size, uint32_t protect)
{
    const uint32_t p0 = (va & ~NC_CONTIG_WINDOW) / NC_PAGE;
    const uint64_t end = ((uint64_t)(va & ~NC_CONTIG_WINDOW) + size + NC_PAGE - 1) / NC_PAGE;
    for (uint64_t p = p0; p < end && p < PROT_PAGES; p++) {
        g_page_prot[p] = (uint16_t)protect;
    }
}
static uint32_t g_gpu_instance_end;

/* The counts behind the logs a run makes only a few of (each run logs as a
 * fresh process did: nc_mm_end), and contig_alloc's failures since its last
 * success. */
static struct {
    bool holders;               /* log_holders: once */
    unsigned slack_given, protects, unknown_frees, locked_moved, moves, failed;
} g_mm_logs;

void nc_mm_usage(NcKernel *k, uint32_t *contig_bytes, uint32_t *virtual_bytes, unsigned *contig_blocks)
{
    uint32_t c = 0, v = 0;
    for (unsigned i = 0; i < g_ncontig; i++) {
        c += g_contig[i].size;
    }
    for (unsigned i = 0; i < g_nregions; i++) {
        const Region *r = &g_regions[i];
        for (uint32_t p = r->base; p < r->base + r->size; p += NC_PAGE) {
            v += nc_vm_phys(k->vm, p) != UINT32_MAX ? NC_PAGE : 0;
        }
    }
    *contig_bytes = c;
    *virtual_bytes = v;
    *contig_blocks = g_ncontig;
}

/* The return address of the kernel call being served (at [esp] in the trampoline). */
static uint32_t caller_of(NcKernel *k, NcFrame *f)
{
    return f ? nc_vm_rd32(k->vm, nc_frame_gpr(f, NC_ESP)) : 0;
}

/* Who holds the RAM, once, at the first allocation that finds none: the
 * contiguous blocks summed by caller and the regions with the most committed. */
static void log_holders(NcKernel *k, const char *why)
{
    if (g_mm_logs.holders) {
        return;
    }
    g_mm_logs.holders = true;
    enum { N = 64 };
    uint32_t ra[N], bytes[N], blocks[N];
    unsigned n = 0;
    for (unsigned i = 0; i < g_ncontig; i++) {
        unsigned j = 0;
        while (j < n && ra[j] != g_contig[i].ra) {
            j++;
        }
        if (j == n) {
            if (n == N) {
                continue;
            }
            ra[n] = g_contig[i].ra, bytes[n] = blocks[n] = 0;
            n++;
        }
        bytes[j] += g_contig[i].size;
        blocks[j]++;
    }
    char line[640];
    int m = snprintf(line, sizeof(line), "%s: contiguous by caller:", why);
    for (unsigned t = 0; t < 12 && t < n; t++) {
        unsigned best = t;
        for (unsigned j = t + 1; j < n; j++) {
            best = bytes[j] > bytes[best] ? j : best;
        }
        uint32_t x;
        x = ra[t], ra[t] = ra[best], ra[best] = x;
        x = bytes[t], bytes[t] = bytes[best], bytes[best] = x;
        x = blocks[t], blocks[t] = blocks[best], blocks[best] = x;
        m += snprintf(line + m, sizeof(line) - (size_t)m, " %08x %uK/%u", ra[t], bytes[t] >> 10, blocks[t]);
    }
    nc_log("xbased-native-mm", "%s", line);
    m = snprintf(line, sizeof(line), "%s: regions by committed (of %u):", why, g_nregions);
    bool used[MAX_REGIONS] = {false};
    for (unsigned t = 0; t < 12; t++) {
        int best = -1;
        uint32_t best_c = 0;
        for (unsigned i = 0; i < g_nregions; i++) {
            if (used[i]) {
                continue;
            }
            uint32_t c = 0;
            for (uint32_t va = g_regions[i].base; va < g_regions[i].base + g_regions[i].size; va += NC_PAGE) {
                c += nc_vm_phys(k->vm, va) != UINT32_MAX ? NC_PAGE : 0;
            }
            if (best < 0 || c > best_c) {
                best = (int)i, best_c = c;
            }
        }
        if (best < 0 || !best_c) {
            break;
        }
        used[best] = true;
        m += snprintf(line + m, sizeof(line) - (size_t)m, " %08x+%x:%uK%s", g_regions[best].base,
                      g_regions[best].size, best_c >> 10, g_regions[best].image ? "(image)" : "");
    }
    nc_log("xbased-native-mm", "%s", line);
}

static Region *region_at(uint32_t va)
{
    for (unsigned i = 0; i < g_nregions; i++) {
        if (va >= g_regions[i].base && va - g_regions[i].base < g_regions[i].size) {
            return &g_regions[i];
        }
    }
    return NULL;
}

static bool range_free(uint32_t base, uint32_t size)
{
    for (unsigned i = 0; i < g_nregions; i++) {
        const Region *r = &g_regions[i];
        if (base < r->base + r->size && r->base < base + size) {
            return false;
        }
    }
    return true;
}

static Region *add_region(uint32_t base, uint32_t size, uint32_t protect, bool image)
{
    if (g_nregions == MAX_REGIONS) {
        return NULL;
    }
    g_regions[g_nregions] = (Region){base, size, protect, image};
    return &g_regions[g_nregions++];
}

void nc_mm_note_image(uint32_t base, uint32_t size)
{
    add_region(base, nc_align_up(size, NC_PAGE), PAGE_READWRITE, true);
}

static uint32_t find_free(uint32_t size, bool top_down)
{
    size = nc_align_up(size, VA_GRAIN);
    if (top_down) {
        for (uint32_t va = (USER_HI - size) & ~(VA_GRAIN - 1); va >= USER_LO; va -= VA_GRAIN) {
            if (range_free(va, size)) {
                return va;
            }
        }
    } else {
        for (uint32_t va = USER_LO; va + size <= USER_HI; va += VA_GRAIN) {
            if (range_free(va, size)) {
                return va;
            }
        }
    }
    return 0;
}

static void decommit(NcKernel *k, uint32_t va, uint32_t size);

/* The pages over the aligned blocks they took (their slack, contig_alloc)
 * are free RAM on the console: the gaps alignment leaves between blocks,
 * which its virtual memory takes when it has nothing else. They go back
 * when RAM runs out (commit, ram_short, contig_alloc), the blocks last
 * made first, and count as available (MmQueryStatistics). The Warriors at
 * 720p makes some 200 blocks of 9 and 18 KiB, 16 KiB aligned, as a level
 * loads: their slack held 250 KiB more than the console had in use, and
 * its heap ran out with the level half loaded, a write to 0 (#622). */
static uint32_t contig_slack_bytes(void)
{
    uint32_t n = 0;
    for (unsigned i = 0; i < g_ncontig; i++) {
        n += g_contig[i].slack;
    }
    return n;
}

static uint32_t contig_slack_give_back(NcKernel *k, uint32_t want)
{
    uint32_t given = 0;
    for (unsigned i = g_ncontig; i-- > 0 && given < want;) {
        Contig *c = &g_contig[i];
        if (c->slack) {
            nc_vm_free_phys(k->vm, (c->va & ~NC_CONTIG_WINDOW) + c->size, c->slack);
            given += c->slack;
            c->slack = 0;
        }
    }
    if (given && g_mm_logs.slack_given++ < 4) {
        nc_log("xbased-native", "mm: RAM ran out: the %u KiB over aligned blocks given back", given >> 10);
    }
    return given;
}

/* want bytes of RAM free, the pages only the emulation spends given back for
 * them when they make up what's missing: the pool's empty chunks, the slack
 * over aligned blocks (contig_slack_give_back), then the pages over the
 * threads' stacks (ps.c nc_ps_over_give_back). Crimson Skies commits 20 KiB
 * after a mission's review with 12 free (more over its threads' stacks):
 * refused, its allocator wrote to 0 and the game stopped on that screen
 * (#578). NFL 2K3 leaves its kernel 44 KiB, and DirectSound asks the pool
 * for 64: refused, a null pointer read at boot, with 448 KiB over 28
 * threads' stacks (#507). Only then: a title sizing its heap by failures
 * (64 MiB, then half...) would take them for requests refused anyway, the
 * pool's to its heap and the reads past a stack's top they're there for
 * (#316) faulting. */
bool nc_mm_make_room(NcKernel *k, uint32_t want)
{
    const uint32_t free0 = nc_vm_free_bytes(k->vm);
    if (want <= free0) {
        return true;
    }
    if ((uint64_t)free0 + nc_pool_spare_bytes(k) + contig_slack_bytes() + nc_ps_over_bytes(k) < want) {
        return false;
    }
    nc_pool_give_back(k);
    if (want > nc_vm_free_bytes(k->vm)) {
        contig_slack_give_back(k, want - nc_vm_free_bytes(k->vm));
    }
    const uint32_t free1 = nc_vm_free_bytes(k->vm);
    if (want > free1) {
        nc_ps_over_give_back(k, want - free1);
    }
    return want <= nc_vm_free_bytes(k->vm);
}

/* All of it or none: a commit that runs out of physical memory gives back the
 * pages it got. BloodRayne 2 asks for 64 MiB, then half of it, and so on until
 * one fits: the first one's 54 MiB stayed committed, every smaller one failed
 * to its 16 KiB, and the title went on without its heap. */
static bool commit(NcKernel *k, uint32_t va, uint32_t size, bool zero)
{
    uint32_t want = 0;
    for (uint32_t p = va; p < va + size; p += NC_PAGE) {
        want += nc_vm_phys(k->vm, p) == UINT32_MAX ? NC_PAGE : 0;
    }
    if (!nc_mm_make_room(k, want)) {
        return false;
    }
    struct { uint32_t va, len; } *got = NULL;
    unsigned ngot = 0, cap = 0;
    bool ok = true;
    for (uint32_t p = va; ok && p < va + size;) {
        if (nc_vm_phys(k->vm, p) != UINT32_MAX) {
            p += NC_PAGE;
            continue;
        }
        uint32_t run = 0;
        while (p + run < va + size && nc_vm_phys(k->vm, p + run) == UINT32_MAX) {
            run += NC_PAGE;
        }
        /* Largest contiguous physical piece we can get for this run. */
        uint32_t piece = run, pa = UINT32_MAX;
#ifdef NC_VM_GROUPS
        if (g_nc_grp > 1) {
            /* (host pages larger than the guest's: placed to keep them whole, vm.c) */
            pa = nc_vm_alloc_phys_va(k->vm, p, run, &piece);
        } else
#endif
        while (piece >= NC_PAGE && (pa = nc_vm_alloc_phys(k->vm, piece, 0, k->vm->ram_size)) == UINT32_MAX) {
            piece = piece > NC_PAGE ? nc_align_up(piece / 2, NC_PAGE) : 0;
        }
        if (pa == UINT32_MAX) {
            ok = false;
            break;
        }
        if (!nc_vm_map(k->vm, p, pa, piece)) {
            nc_vm_free_phys(k->vm, pa, piece);
            ok = false;
            break;
        }
        if (ngot == cap) {
            cap = cap ? cap * 2 : 16;
            void *n = realloc(got, sizeof(*got) * cap);
            if (!n) {
                decommit(k, p, piece);
                ok = false;
                break;
            }
            got = n;
        }
        got[ngot].va = p;
        got[ngot++].len = piece;
        if (zero) {
            memset(k->vm->ram + pa, 0, piece);
        }
        k->vm_commits += piece / NC_PAGE;
        p += piece;
    }
    for (unsigned i = 0; !ok && i < ngot; i++) {
        decommit(k, got[i].va, got[i].len);
    }
    free(got);
    return ok;
}

/* Memory given back held code that ran, perhaps (a module a title loaded
 * itself): its translations go with it, or the next code put at the same
 * address ran as the old one. The translator finds a range without code at
 * a word per 64 pages. */
static void code_gone(NcKernel *k, uint32_t va, uint32_t size)
{
    if (k->cpu && size) {
        nc_cpu_invalidate(k->cpu, va, size);
    }
}

/* One unmap (a syscall) per run of committed pages, then their physical
 * pages: Riddick decommits ~20k pages in a second or two while it loads, and
 * a syscall a page made 80-180 ms frames. */
static void decommit(NcKernel *k, uint32_t va, uint32_t size)
{
    uint32_t pas[256];
    for (uint32_t p = va; p < va + size;) {
        unsigned n = 0;
        while (n < sizeof(pas) / sizeof(pas[0]) && p + n * NC_PAGE < va + size &&
               (pas[n] = nc_vm_phys(k->vm, p + n * NC_PAGE)) != UINT32_MAX) {
            n++;
        }
        if (!n) {
            p += NC_PAGE;
            continue;
        }
        nc_vm_unmap(k->vm, p, n * NC_PAGE);
        code_gone(k, p, n * NC_PAGE);
        for (unsigned i = 0; i < n; i++) {
            nc_vm_free_phys(k->vm, pas[i] & ~(NC_PAGE - 1), NC_PAGE);
        }
        k->vm_decommits += n;
        p += n * NC_PAGE;
    }
}

/* NtAllocateVirtualMemory(BaseAddress, ZeroBits, RegionSize, AllocationType, Protect) */
static uint64_t NtAllocateVirtualMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t base = nc_vm_rd32(k->vm, a[0]);
    uint32_t size = nc_vm_rd32(k->vm, a[2]);
    const uint32_t type = a[3];
    if (!size || !(type & (MEM_COMMIT | MEM_RESERVE))) {
        return NC_STATUS_INVALID_PARAMETER;
    }
    if (size > USER_HI - USER_LO || (base && (uint64_t)base + size > USER_HI)) {
        /* past the space there is: the sums below wrapped to a region of
         * no pages and the call "succeeded" */
        return base ? 0xC0000018u : NC_STATUS_NO_MEMORY;
    }

    /* A commit at no address reserves the range too (VirtualAlloc(NULL, n, MEM_COMMIT)). */
    bool reserved = false;
    if (type & MEM_RESERVE || !base) {
        if (base) {
            uint32_t end = nc_align_up(base + size, NC_PAGE);
            base &= ~(VA_GRAIN - 1);
            size = end - base;
            if (base < USER_LO || end > USER_HI || !range_free(base, size)) {
                return 0xC0000018u; /* STATUS_CONFLICTING_ADDRESSES */
            }
        } else {
            size = nc_align_up(size, NC_PAGE);
            base = find_free(size, type & MEM_TOP_DOWN);
            if (!base) {
                return NC_STATUS_NO_MEMORY;
            }
        }
        if (!add_region(base, size, a[4], false)) {
            return NC_STATUS_NO_MEMORY;
        }
        reserved = true;
    } else {
        uint32_t end = nc_align_up(base + size, NC_PAGE);
        base &= ~(NC_PAGE - 1);
        size = end - base;
        Region *r = region_at(base);
        if (!r || end > r->base + r->size) {
            nc_log("xbased-native-mm", "commit %08x+%x: not inside a reservation (%s %08x+%x)", base, size,
                   r ? "region" : "no region", r ? r->base : 0, r ? r->size : 0);
            return 0xC000002Du; /* STATUS_CONFLICTING_ADDRESSES-ish: not reserved */
        }
    }
    if ((type & MEM_COMMIT) && !commit(k, base, size, !(type & MEM_NOZERO))) {
        nc_log("xbased-native-mm", "commit %08x+%x: out of physical memory (%u KiB free)", base, size,
               nc_vm_free_bytes(k->vm) >> 10);
        if (reserved) {
            g_nregions--;   /* the reservation this call made goes with it */
        }
        return NC_STATUS_NO_MEMORY;
    }
    if (type & MEM_COMMIT) {
        /* the pages get the protection asked for, those committed already as
         * well: Rainbow Six: Lockdown commits a page of its swapped memory
         * read-only, and again read-write as the title's store faults (the
         * page written) */
        nc_vm_guest_ro(k->vm, base, size, prot_read_only(a[4]));
    }
    nc_vm_wr32(k->vm, a[0], base);
    nc_vm_wr32(k->vm, a[2], size);
    /* Only the big ones: a title's heap commits and decommits pages by the
     * thousand a second while it loads (the counts are in the stats line). */
    if ((type & MEM_COMMIT) && size >= 0x40000) {
        char frames[96];
        nc_kernel_frame_chain(k, f, frames, sizeof(frames)); /* who grows the heap by this much */
        nc_log("xbased-native-mm", "allocate %08x+%x type %x protect %x | frames%s", base, size, type,
               a[4], frames);
    }
    return NC_STATUS_SUCCESS;
}

/* NtFreeVirtualMemory(BaseAddress, RegionSize, FreeType) */
static uint64_t NtFreeVirtualMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t base = nc_vm_rd32(k->vm, a[0]);
    uint32_t size = nc_vm_rd32(k->vm, a[1]);
    Region *r = region_at(base);
    if (!r || r->image) {
        return 0xC00000A0u; /* STATUS_MEMORY_NOT_ALLOCATED */
    }
    if (a[2] & MEM_RELEASE) {
        /* Size 0 frees the whole reservation, from its base only; a size frees
         * those pages of one reservation, trimming or splitting it (Blood Wake
         * keeps the first page of a 1.9 MiB one and releases the rest). */
        const uint32_t r_end = r->base + r->size;
        const uint32_t end = size ? nc_align_up(base + size, NC_PAGE) : r_end;
        base &= ~(NC_PAGE - 1);
        if (!size && base != r->base) {
            return 0xC000009Fu; /* STATUS_FREE_VM_NOT_AT_BASE */
        }
        if (end > r_end) {
            return 0xC000001Au; /* STATUS_UNABLE_TO_FREE_VM */
        }
        if (base > r->base && end < r_end && !add_region(end, r_end - end, r->protect, false)) {
            return NC_STATUS_NO_MEMORY;
        }
        size = end - base;
        decommit(k, base, size);
        if (base > r->base) {
            r->size = base - r->base;
        } else if (end < r_end) {
            r->base = end;
            r->size = r_end - end;
        } else {
            *r = g_regions[--g_nregions];
        }
    } else if (a[2] & MEM_DECOMMIT) {
        uint32_t end = size ? nc_align_up(base + size, NC_PAGE) : r->base + r->size;
        base &= ~(NC_PAGE - 1);
        size = end - base;
        decommit(k, base, size);
    } else {
        return NC_STATUS_INVALID_PARAMETER;
    }
    nc_vm_wr32(k->vm, a[0], base);
    nc_vm_wr32(k->vm, a[1], size);
    return NC_STATUS_SUCCESS;
}

/* NtProtectVirtualMemory(BaseAddress, RegionSize, NewProtect, OldProtect). The
 * protection is recorded for NtQueryVirtualMemory and the old one returned;
 * outside the title's image a read-only one holds on the pages (a store
 * faults to the title, nc_vm_guest_ro), the image's are left writable (the
 * HLE's patches and cheats write there); the range rounds out to pages as
 * the kernel's does (JSRF protects its own pages). The code translated from
 * the range goes: a title patching its code makes it writable, writes, and
 * sets the protection back, and the translations of the old bytes would run
 * on. Rainbow Six 3 points the C runtime's malloc, calloc and free at its own
 * allocator that way at boot; malloc had run already, its old translation
 * kept handing out the system heap's blocks, its free sent them to the
 * allocator, and the first mission's load died on a block it never made. */
static uint64_t NtProtectVirtualMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t base = nc_vm_rd32(k->vm, a[0]);
    const uint32_t end = nc_align_up(base + nc_vm_rd32(k->vm, a[1]), NC_PAGE);
    /* A range past the end of the title's space (or of 4 GiB, above it) is
     * refused and nothing changes, as the kernel's check of the size against
     * the highest user address does. Hummer Badlands protects pages of its
     * heap read-only as it loads a race, now and then with an end a page
     * before the start (a size of 0xfffff000): taken as it wrapped, the rest
     * of the heap went read-only, its next store there faulted and the
     * loading screen stayed (#467). */
    if ((uint64_t)base + nc_vm_rd32(k->vm, a[1]) > (base < USER_HI ? USER_HI : 0x100000000ull)) {
        return NC_STATUS_INVALID_PARAMETER;
    }
    base &= ~(NC_PAGE - 1);
    const uint32_t size = end - base;
    if (!size) {
        return NC_STATUS_INVALID_PARAMETER;
    }
    for (uint32_t p = base; p < end; p += NC_PAGE) {
        if (nc_vm_phys(k->vm, p) == UINT32_MAX) {
            return 0xC000002Du; /* STATUS_NOT_COMMITTED */
        }
    }
    Region *r = region_at(base);
    const uint32_t old = r ? r->protect : PAGE_READWRITE;
    if (r && base == r->base && size == r->size) {
        r->protect = a[2];
    }
    if (r && !r->image) {
        nc_vm_guest_ro(k->vm, base, size, prot_read_only(a[2]));
    }
    nc_vm_wr32(k->vm, a[0], base);
    nc_vm_wr32(k->vm, a[1], size);
    nc_vm_wr32(k->vm, a[3], old);
    if (k->cpu) {
        nc_cpu_invalidate(k->cpu, base, size);
    }
    if (g_mm_logs.protects < 16) {      /* JSRF flips a region's protection every frame */
        nc_log("xbased-native-mm", "protect %08x+%x %x (was %x)%s", base, size, a[2], old,
               ++g_mm_logs.protects == 16 ? " (no more protect logs)" : "");
    }
    return NC_STATUS_SUCCESS;
}

/* NtQueryVirtualMemory(BaseAddress, MemoryInformation) -> MEMORY_BASIC_INFORMATION
 * { BaseAddress, AllocationBase, AllocationProtect, RegionSize, State, Protect, Type } */
static uint64_t NtQueryVirtualMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t va = a[0] & ~(NC_PAGE - 1);
    const uint32_t mbi = a[1];
    if (va >= USER_HI) {
        /* past the last address a region can start at: no answer, as the
         * kernel gives none (STATUS_INVALID_PARAMETER). Each page up there
         * was told free and the call succeeded: a walk of the address space
         * by RegionSize, which ends at this failure on a console, went on
         * to 4 GiB and round again. */
        return NC_STATUS_INVALID_PARAMETER;
    }
    Region *r = region_at(va);
    uint32_t info[7] = {va, 0, 0, 0, MEM_FREE, PAGE_NOACCESS, 0};
    if (!r) {
        uint32_t end = USER_HI;
        for (unsigned i = 0; i < g_nregions; i++) {
            if (g_regions[i].base > va && g_regions[i].base < end) {
                end = g_regions[i].base;
            }
        }
        info[3] = end > va ? end - va : NC_PAGE;
    } else {
        const bool committed = nc_vm_phys(k->vm, va) != UINT32_MAX;
        uint32_t end = va;
        while (end < r->base + r->size && (nc_vm_phys(k->vm, end) != UINT32_MAX) == committed) {
            end += NC_PAGE;
        }
        info[1] = r->base;
        info[2] = r->protect;
        info[3] = end - va;
        info[4] = committed ? MEM_COMMIT : MEM_RESERVE;
        info[5] = committed ? r->protect : 0;
        info[6] = r->image ? MEM_IMAGE : MEM_PRIVATE;
    }
    memcpy(nc_vm_host(k->vm, mbi), info, sizeof(info));
    return NC_STATUS_SUCCESS;
}

/* ------------------------------------------------- contiguous and system */

/* Out-of-memory reports: what holds the small used runs (256 KiB or less)
 * between free runs, which keep the free memory from being one run. */
static void log_splitters(NcKernel *k)
{
    const NcVm *vm = k->vm;
    const uint32_t pages = vm->ram_size / NC_PAGE;
    char line[700];
    int n = snprintf(line, sizeof(line), "mm:   between free runs:");
    for (uint32_t p = 1; p < pages && n < (int)sizeof(line) - 90;) {
        if (!vm->page_used[p] || vm->page_used[p - 1]) {
            p++;
            continue;
        }
        uint32_t q = p;
        while (q < pages && vm->page_used[q]) {
            q++;
        }
        if (q < pages && q - p <= 64) {
            const uint32_t pa = p * NC_PAGE;
            char what[48] = "kernel";
            for (unsigned i = 0; i < g_ncontig; i++) {
                const uint32_t cpa = g_contig[i].va & ~NC_CONTIG_WINDOW;
                if (pa >= cpa && pa - cpa < g_contig[i].size) {
                    snprintf(what, sizeof(what), "contiguous %08x+%uK", g_contig[i].va, g_contig[i].size >> 10);
                    break;
                }
            }
            if (!strcmp(what, "kernel") && vm->rmap[p]) {
                const Region *r = region_at(vm->rmap[p]);
                /* pinned (MmLockUnlockBufferPages): compaction can't move it;
                 * write-protected for dirty tracking: it waits for the GPU */
                snprintf(what, sizeof(what), "va %08x%s%s%s", vm->rmap[p],
                         r && r->image ? " image" : r ? "" : " (no region)", vm->pin[p] ? " pinned" : "",
                         vm->wp[p] ? " tracked" : "");
            }
            n += snprintf(line + n, sizeof(line) - (size_t)n, " %x+%uK=%s", pa, (q - p) * (NC_PAGE >> 10), what);
        }
        p = q;
    }
    nc_log("xbased-native", "%s", line);
}

/* What a used page is to compaction (vm.c movable): kind, and the contiguous
 * block it belongs to (kind 'C'). */
static char page_kind(NcVm *vm, uint32_t p, unsigned *block)
{
    if (!vm->page_used[p]) {
        return '.';
    }
    const uint32_t pa = p * NC_PAGE;
    for (unsigned i = 0; i < g_ncontig; i++) {
        const uint32_t cpa = g_contig[i].va & ~NC_CONTIG_WINDOW;
        if (pa >= cpa && pa - cpa < g_contig[i].size + g_contig[i].slack) {
            *block = i;
            return 'C';
        }
    }
    const uint32_t va = vm->rmap[p];
    if (!va || vm->pte[va / NC_PAGE] != (pa | NC_PTE_VALID)) {
        return 'K';                     /* no user mapping: the kernel's, or the GPU's instance memory */
    }
    if (vm->pin[p]) {
        return 'P';
    }
    return nc_vm_noaccess_has(vm, pa) ? 'N' : 'v';
}

/* Out-of-memory reports: all of RAM in runs of one kind, low to high, the
 * ones that can't move named (contiguous blocks with their holder, the
 * kernel's, pinned, without guest access 'N'): what stands in every window
 * of the size asked for. */
static void log_phys_map(NcKernel *k)
{
    NcVm *vm = k->vm;
    const uint32_t pages = vm->ram_size / NC_PAGE;
    char line[760];
    int n = snprintf(line, sizeof(line), "mm:   map:");
    unsigned lines = 0;
    for (uint32_t p = 0; p < pages && lines < 16;) {
        /* a contiguous run: the blocks of one holder */
        unsigned block = 0, b2 = 0, blocks = 1;
        const char kind = page_kind(vm, p, &block);
        uint32_t q = p + 1;
        for (unsigned prev = block; q < pages && page_kind(vm, q, &b2) == kind &&
                                    (kind != 'C' || g_contig[b2].ra == g_contig[block].ra); q++) {
            blocks += kind == 'C' && b2 != prev;
            prev = b2;
        }
        char what[64];
        if (kind == 'C' && blocks > 1) {
            snprintf(what, sizeof(what), "C%08x.. (%u blocks) by %08x", g_contig[block].va, blocks, g_contig[block].ra);
        } else if (kind == 'C') {
            snprintf(what, sizeof(what), "C%08x by %08x", g_contig[block].va, g_contig[block].ra);
        } else if (kind == 'P' || kind == 'N' || (kind == 'K' && vm->rmap[p])) {
            const Region *r = region_at(vm->rmap[p]);
            snprintf(what, sizeof(what), "%c va %08x%s", kind, vm->rmap[p], r && r->image ? " image" : "");
        } else {
            snprintf(what, sizeof(what), "%c", kind);
        }
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %x+%uK=%s", p * NC_PAGE, (q - p) * (NC_PAGE >> 10), what);
        if (n > (int)sizeof(line) - 80) {
            nc_log("xbased-native", "%s", line);
            n = snprintf(line, sizeof(line), "mm:   map (%u):", ++lines);
        }
        p = q;
    }
    nc_log("xbased-native", "%s", line);
}

void nc_mm_log_use(NcKernel *k, const char *why)
{
    log_phys_map(k);
    log_holders(k, why);
}

/* The last title's RAM after a quick reboot (a relaunch into another XBE).
 * The console keeps RAM as it is over one, and a contiguous block isn't
 * cleared: it holds what the last title left there. Test Drive's race
 * executable sets up its frame buffers where its menu's were and draws the
 * Pong of its loading screen over the menu's last frame (a TV set) without
 * clearing them: here they started black, the TV gone. The core boots
 * afresh for each XBE, so at the reboot the pages with anything in them are
 * copied out (the GPU's images over them written back first) and handed to
 * the next boot (g_stale_hand), whose first contiguous block over each of
 * them gets them back instead of zeros; the rest is cleared as before. */
static uint8_t *g_stale;        /* the pages the last title left, NC_PAGE each, or NULL */
static uint32_t *g_stale_at;    /* per page of RAM: its place in g_stale + 1 while still the last title's, 0 */
static uint32_t g_stale_left;   /* pages of it not taken yet */

/* The handoff's part (nc_mm_keep_save to the next boot's stale_restore,
 * kept in the process over nc_kernel_end): RAM's size then, 0 none, and
 * each page with anything in it, its number and bytes. */
static struct {
    uint32_t ram_size, npages;
    uint32_t *page_no;
    uint8_t *pages;
} g_stale_hand;

static void stale_hand_drop(void)
{
    free(g_stale_hand.page_no);
    free(g_stale_hand.pages);
    memset(&g_stale_hand, 0, sizeof(g_stale_hand));
}

static void stale_drop(void)
{
    free(g_stale);
    free(g_stale_at);
    g_stale = NULL;
    g_stale_at = NULL;
    g_stale_left = 0;
}

/* (pa a page's: a contiguous block's start) */
static void stale_fill(NcKernel *k, uint32_t pa, uint32_t size)
{
    bool any = false;
    for (uint32_t o = 0; o < size; o += NC_PAGE) {
        const uint32_t p = (pa + o) / NC_PAGE, n = size - o < NC_PAGE ? size - o : NC_PAGE;
        if (g_stale && g_stale_at[p]) {
            memcpy(k->vm->ram + pa + o, g_stale + (size_t)(g_stale_at[p] - 1) * NC_PAGE, n);
            g_stale_at[p] = 0;
            g_stale_left--;
            any = true;
        } else {
            memset(k->vm->ram + pa + o, 0, n);
        }
    }
    if (any && nc_vm_dma.wrote) {
        nc_vm_dma.wrote(pa, size);      /* the GPU's copies of it are old */
    }
    if (g_stale && !g_stale_left) {
        stale_drop();
    }
}

static bool page_in_use(const uint8_t *page)
{
    const uint64_t *w = (const uint64_t *)page;
    for (unsigned i = 0; i < NC_PAGE / 8; i++) {
        if (w[i]) {
            return true;
        }
    }
    return false;
}

static void stale_save(NcKernel *k)
{
    stale_hand_drop();
    const uint32_t pages = k->vm->ram_size / NC_PAGE;
    uint32_t n = 0;
    for (uint32_t p = 0; p < pages; p++) {
        n += page_in_use(k->vm->ram + (size_t)p * NC_PAGE);
    }
    bool ok = true;
    if (n) {
        g_stale_hand.page_no = malloc(sizeof(uint32_t) * n);
        g_stale_hand.pages = malloc((size_t)n * NC_PAGE);
        ok = g_stale_hand.page_no && g_stale_hand.pages;
        for (uint32_t p = 0, i = 0; ok && p < pages && i < n; p++) {
            const uint8_t *page = k->vm->ram + (size_t)p * NC_PAGE;
            if (page_in_use(page)) {
                g_stale_hand.page_no[i] = p;
                memcpy(g_stale_hand.pages + (size_t)i * NC_PAGE, page, NC_PAGE);
                i++;
            }
        }
    }
    if (ok) {
        g_stale_hand.ram_size = k->vm->ram_size;
        g_stale_hand.npages = n;
    } else {
        stale_hand_drop();
    }
    nc_log("xbased-native-mm", "the last title's RAM: %u KiB in use%s", n * (NC_PAGE >> 10),
           ok ? ", for the next title" : ": no memory to keep it");
}

static void stale_restore(NcKernel *k)
{
    if (!g_stale_hand.ram_size) {
        return;
    }
    const uint32_t pages = k->vm->ram_size / NC_PAGE;
    stale_drop();
    if (g_stale_hand.ram_size == k->vm->ram_size && (g_stale_at = calloc(pages, sizeof(uint32_t)))) {
        for (uint32_t i = 0; i < g_stale_hand.npages; i++) {
            const uint32_t p = g_stale_hand.page_no[i];
            if (p < pages && !g_stale_at[p]) {
                g_stale_at[p] = i + 1;
                g_stale_left++;
            }
        }
        g_stale = g_stale_hand.pages;   /* the handoff's bytes, taken over */
        g_stale_hand.pages = NULL;
        nc_log("xbased-native-mm", "the last title's RAM: %u KiB back for its blocks", g_stale_left * (NC_PAGE >> 10));
    }
    stale_hand_drop();
    if (!g_stale_left) {
        stale_drop();
    }
}

/* The highest window for a block in the pages an aligned block's alignment
 * left above it (its slack, below the block above): pages the console's
 * allocator leaves free there, and the next contiguous block it finds room
 * for takes them (contig_alloc claims them so that virtual memory doesn't).
 * Maximum Chase's D3D frame buffers (64 KiB aligned) leave 8 KiB under its
 * push buffer, where XAPI's USB pool (8 KiB) goes; placed below them
 * instead, the 1 MiB the title reads into its 700 KiB sound buffer as a
 * stage begins (its cache's copy of a 611 KiB file, padded to its 512 KiB
 * chunks) ran over the pool's endpoints, the gamepad's control endpoint a
 * packet size of 0, and its first rumble divided by zero. The window's
 * start in pa (UINT32_MAX: none), the pages above it in that slack (the new
 * block's own) in rest. */
static uint32_t slack_window(uint32_t size, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *rest)
{
    const uint32_t a = align > NC_PAGE ? align : NC_PAGE;
    int best = -1;
    uint32_t best_pa = 0;
    for (unsigned i = 0; i < g_ncontig; i++) {
        const Contig *c = &g_contig[i];
        const uint32_t w0 = (c->va & ~NC_CONTIG_WINDOW) + c->size, w1 = w0 + c->slack;
        const uint32_t top = hi && hi < w1 ? hi : w1;
        if (c->slack < size || top < w0 + size) {
            continue;
        }
        const uint32_t pa = (top - size) & ~(a - 1);
        if (pa >= w0 && pa >= lo && (best < 0 || pa > best_pa)) {
            best = (int)i;
            best_pa = pa;
        }
    }
    if (best < 0) {
        return UINT32_MAX;
    }
    Contig *c = &g_contig[best];
    const uint32_t w0 = (c->va & ~NC_CONTIG_WINDOW) + c->size, w1 = w0 + c->slack;
    c->slack = best_pa - w0;
    *rest = w1 - (best_pa + size);
    return best_pa;
}

/* The top of RAM, virtual pages moved out of the way (vm.c), then the window
 * needing the fewest moves; neither when there are fewer free pages than
 * asked for. */
static uint32_t contig_place(NcKernel *k, uint32_t size, uint32_t lo, uint32_t hi, uint32_t align,
                             uint32_t *moved)
{
    if (nc_vm_free_bytes(k->vm) < size) {
        return UINT32_MAX;
    }
    uint32_t pa = nc_vm_alloc_phys_top(k->vm, size, lo, hi, align, moved);
    if (pa == UINT32_MAX && g_ncontig < MAX_CONTIG) {
        pa = nc_vm_alloc_phys_compact(k->vm, size, lo, hi, align, moved);
    }
    if (pa == UINT32_MAX && g_ncontig < MAX_CONTIG) {
        /* the last resort: pages whose address went out moved too (vm.h),
         * and the file reads and writes in flight completed first, their
         * buffers' pages locked meanwhile (io.c pin_buffer): Project Gotham
         * Racing copies a city to its cache as it asks for the city's
         * 22.6 MiB, the copy's buffers in the way (#239) */
        pa = nc_vm_alloc_phys_compact_known(k->vm, size, lo, hi, align, moved);
        if (pa == UINT32_MAX && !nc_io_state_drain(k, 2000000000ull)) {
            pa = nc_vm_alloc_phys_compact_known(k->vm, size, lo, hi, align, moved);
        }
        if (pa != UINT32_MAX) {
            nc_log("xbased-native", "mm: contiguous allocation of %u KiB at %08x only with pages whose address "
                   "went out moved (%u pages relocated)", size >> 10, pa, *moved);
        }
    }
    return pa;
}

/* No window of RAM for the block, but one where only the kernel pool's
 * pages stand: the block in the hidden memory (vm.c nc_vm_shadow_open), as
 * much RAM held for it (its pages marked, as the block's own are), so that
 * what the title sees free is what the console's block would leave. The
 * console's pool is never there (its pages come from the bottom of RAM);
 * a block that fails for any other reason fails as before. */
static uint32_t hidden_place(NcKernel *k, uint32_t size, uint32_t lo, uint32_t hi, uint32_t align)
{
    NcVm *vm = k->vm;
    if (!vm->shadow_size || nc_vm_free_bytes(vm) < size) {
        return UINT32_MAX;              /* (a title sizing its heap by failures fails here, quickly) */
    }
    const uint8_t mark = nc_vm_free_mark(vm);
    uint32_t pool = 0;
    const uint32_t win = mark ? nc_vm_hold_for_pool(vm, size, lo, hi, align, mark, &pool) : UINT32_MAX;
    if (win == UINT32_MAX) {
        return UINT32_MAX;
    }
    const uint32_t pa = nc_vm_shadow_open(vm) ? nc_vm_shadow_alloc(vm, size, align, mark) : UINT32_MAX;
    if (pa == UINT32_MAX) {
        nc_vm_release_mark(vm, mark);
        return UINT32_MAX;
    }
    nc_log("xbased-native", "mm: contiguous allocation of %u KiB: no window but for %u kernel pool pages in the "
           "one at %08x; the block in the hidden memory at %08x, as much RAM held for it", size >> 10, pool, win, pa);
    return pa;
}

static uint32_t contig_alloc(NcKernel *k, uint32_t size, uint32_t lo, uint32_t hi, uint32_t align,
                             uint32_t protect, uint32_t ra, bool high_ok)
{
    /* more than the console has: the failure the sizes below end in (and
     * past 0xFFFFF000 the rounding wrapped to nothing, which "succeeded") */
    size = size > k->vm->ram_size ? k->vm->ram_size + NC_PAGE : nc_align_up(size ? size : 1, NC_PAGE);
    uint32_t pa = UINT32_MAX, moved = 0, rest = 0;
    if (g_ncontig < MAX_CONTIG && size <= k->vm->ram_size) {
        pa = slack_window(size, lo, hi, align, &rest);
    }
    const bool in_slack = pa != UINT32_MAX;
    if (!in_slack) {
        pa = contig_place(k, size, lo, hi, align, &moved);
    }
    /* No window: the kernel pool's pages with nothing left in them go back
     * to RAM, and the search runs again. Armed and Dangerous asks for
     * 40 MiB as its second level loads, with 49.4 MiB free: its first
     * level's blocks had filled RAM down to 0x24cd000, the pool grew by a
     * 64 KiB chunk just under them, and once they were freed the chunk,
     * empty, stood in every window of that size: the call failed and the
     * title showed its dirty disc screen (#245). */
    if (pa == UINT32_MAX && g_ncontig < MAX_CONTIG && size <= k->vm->ram_size && nc_pool_give_back(k)) {
        pa = contig_place(k, size, lo, hi, align, &moved);
    }
    /* the slack over the other blocks, when the block fits in RAM with it */
    if (pa == UINT32_MAX && g_ncontig < MAX_CONTIG && size <= k->vm->ram_size &&
        (uint64_t)nc_vm_free_bytes(k->vm) + contig_slack_bytes() >= size && contig_slack_give_back(k, UINT32_MAX)) {
        pa = contig_place(k, size, lo, hi, align, &moved);
    }
    const bool hidden = pa == UINT32_MAX && high_ok && g_ncontig < MAX_CONTIG && size <= k->vm->ram_size &&
                        (pa = hidden_place(k, size, lo, hi, align)) != UINT32_MAX;
    if (pa != UINT32_MAX && moved) {
        const unsigned n = ++g_mm_logs.moves;
        if (n <= 8 || !(n & (n - 1))) {
            nc_log("xbased-native", "mm: contiguous allocation of %u KiB at %08x: %u pages relocated (#%u)",
                   size >> 10, pa, moved, n);
        }
    }
    if (pa == UINT32_MAX || g_ncontig == MAX_CONTIG) {
        /* A failure must be as quick as the kernel's: titles size their heap
         * by asking for less and less (The Warriors: 46.5 MiB down to 38.5
         * in 4 KiB steps after its 18.5 MiB block, 2033 failures), and each
         * report scanned RAM twice and logged three lines: 35 s of its boot.
         * The first 4 failures since a success, then every power of two, are
         * reported: a run's own failure later (Amped 2's 1.4 MiB at a level's
         * load, after ~2500 sizing its heap at boot) is reported whole. */
        const unsigned n = ++g_mm_logs.failed;
        if (n <= 4 || !(n & (n - 1))) {
            char runs[400];
            nc_vm_free_runs(k->vm, runs, sizeof(runs));
            nc_log("xbased-native", "mm: contiguous allocation of %u KiB failed (#%u; free %u KiB:%s)", size >> 10, n,
                   nc_vm_free_bytes(k->vm) >> 10, runs);
            log_splitters(k);
            log_phys_map(k);
            log_holders(k, "contiguous allocation failed");
        }
        return 0;
    }
    g_mm_logs.failed = 0;
    if (hidden) {
        memset(k->vm->phys + pa, 0, size);      /* (no stale bytes past RAM) */
    } else {
        stale_fill(k, pa, size);
    }
    /* An aligned block below another leaves the pages its alignment skipped
     * free between them, and virtual memory takes the highest free pages:
     * the block takes them too. On the console the blocks pack: what runs
     * past one lands in the next. Project Gotham Racing's first boot
     * decompresses a 640x512 loading bitmap into its 640x480 back buffer,
     * 80 KiB past the end; in push-buffer mode D3D's frame buffers (16 KiB
     * aligned) sat 8 KiB below its push buffer, the title's heap took those
     * pages, and the front end died on a null buffer at car select. */
    uint32_t slack = in_slack ? rest : 0;     /* (another block's slack: claimed already) */
    const uint32_t top = pa + size;
    while (!in_slack && align > NC_PAGE && slack + NC_PAGE < align && top + slack < k->vm->ram_size &&
           nc_vm_claim_phys(k->vm, top + slack, NC_PAGE)) {
        slack += NC_PAGE;
    }
    const uint32_t va = NC_CONTIG_WINDOW | pa;
    g_contig[g_ncontig++] = (Contig){va, size, ra, slack, protect};
    page_prot_set(va, size + slack, 0);
    return va;
}

static Contig *contig_at(uint32_t va)
{
    for (unsigned i = 0; i < g_ncontig; i++) {
        if (g_contig[i].va == va) {
            return &g_contig[i];
        }
    }
    return NULL;
}

/* The block whose pages hold va. */
static Contig *contig_holding(uint32_t va)
{
    for (unsigned i = 0; i < g_ncontig; i++) {
        if (va - g_contig[i].va < g_contig[i].size) {
            return &g_contig[i];
        }
    }
    return NULL;
}

static void contig_free(NcKernel *k, uint32_t va, uint32_t ra)
{
    Contig *c = contig_at(va);
    if (c) {
        nc_mm_keep_drop(va);            /* freed, its pages are kept no more */
        code_gone(k, va, c->size + c->slack);
        /* a block in the slack of the one below it: its pages back in that
         * slack (still claimed, slack_window), else free */
        Contig *below = NULL;
        for (unsigned i = 0; i < g_ncontig; i++) {
            if (&g_contig[i] != c && g_contig[i].slack && g_contig[i].va + g_contig[i].size + g_contig[i].slack == va) {
                below = &g_contig[i];
            }
        }
        const uint32_t pa = va & ~NC_CONTIG_WINDOW;
        if (k->vm->shadow_size && pa >= k->vm->shadow_base && pa < k->vm->phys_end) {
            nc_vm_release_mark(k->vm, k->vm->page_used[pa / NC_PAGE]);     /* hidden_place's: it and its RAM */
        } else if (below) {
            below->slack += c->size + c->slack;
        } else {
            nc_vm_free_phys(k->vm, pa, c->size + c->slack);
        }
        *c = g_contig[--g_ncontig];
    } else if (va) {
        if (g_mm_logs.unknown_frees++ < 16) {    /* a free that matches no block keeps its memory */
            nc_log("xbased-native-mm", "contiguous free of %08x from %08x: no such block", va, ra);
        }
    }
}

uint32_t nc_mm_contig_free_callers(NcKernel *k, uint32_t lo, uint32_t hi)
{
    uint32_t bytes = 0;
    /* from the last: a block freed takes the last one's place, already seen */
    for (unsigned i = g_ncontig; i-- > 0;) {
        const Contig c = g_contig[i];
        if (c.ra - lo < hi - lo) {
            bytes += c.size;
            contig_free(k, c.va, 0);
        }
    }
    return bytes;
}

uint32_t nc_mm_contig_alloc(NcKernel *k, uint32_t size)
{
    return contig_alloc(k, size, 0, 0, NC_PAGE, PAGE_READWRITE, 0, false);
}

/* MmAllocateContiguousMemory(NumberOfBytes): read-write (the kernel's Ex
 * with PAGE_READWRITE) */
static uint64_t MmAllocateContiguousMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return contig_alloc(k, a[0], 0, 0, NC_PAGE, PAGE_READWRITE, caller_of(k, f), true);
}

/* MmAllocateContiguousMemoryEx(NumberOfBytes, LowestAcceptableAddress,
 *   HighestAcceptableAddress, Alignment, ProtectionType). The bounds are page
 * frames, as the kernel's: the lowest address's page rounded up, the highest
 * address's page the last one the block may take (all of it, past the
 * address too). Fatal Frame II asks for 0x184E400 bytes in exactly
 * 0x00D0B000..0x025593FF, its texture pool, and uses that memory whether it
 * gets it or not: bounded by the address, the block's last page didn't fit,
 * the call failed, and the title's disc loads went to pages the heap had
 * (a heap block's header overwritten: a crash at boot; or a load's request:
 * a hang before the title screen). */
static uint64_t MmAllocateContiguousMemoryEx(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t hi = a[2] >= k->vm->ram_size - 1 ? 0 : (a[2] | (NC_PAGE - 1)) + 1;
    /* (the hidden memory only for a block the title takes anywhere: past
     * RAM's end and the hidden memory's too) */
    const bool high_ok = (uint64_t)a[2] + 1 >= nc_vm_backing(k->vm);
    return contig_alloc(k, a[0], a[1], hi, a[3] ? a[3] : NC_PAGE, a[4], caller_of(k, f), high_ok);
}

/* MmFreeContiguousMemory(BaseAddress) */
static uint64_t MmFreeContiguousMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    contig_free(k, a[0], caller_of(k, f));
    return 0;
}

/* MmAllocateSystemMemory(NumberOfBytes, Protect) */
static uint64_t MmAllocateSystemMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return contig_alloc(k, a[0], 0, 0, NC_PAGE, a[1], caller_of(k, f), false);
}

/* MmFreeSystemMemory(BaseAddress, NumberOfBytes) -> pages freed */
static uint64_t MmFreeSystemMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    Contig *c = contig_at(a[0]);
    uint32_t pages = c ? c->size / NC_PAGE : 0;
    contig_free(k, a[0], caller_of(k, f));
    return pages;
}

/* MmQueryAllocationSize(BaseAddress) */
static uint64_t MmQueryAllocationSize(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    Contig *c = contig_at(a[0]);
    if (c) {
        return c->size;
    }
    Region *r = region_at(a[0]);
    return r ? r->size : 0;
}

/* MmGetPhysicalAddress(BaseAddress) */
static uint64_t MmGetPhysicalAddress(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t pa = nc_vm_phys(k->vm, a[0]);
    if (pa == UINT32_MAX) {
        return 0;
    }
    nc_vm_pin(k->vm, pa, true, 0); /* the title may keep it: the page stays put */
    return pa;
}

/* MmIsAddressValid(VirtualAddress) */
static uint64_t MmIsAddressValid(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return nc_vm_phys(k->vm, a[0]) != UINT32_MAX;
}

/* MmLockUnlockBufferPages(BaseAddress, NumberOfBytes, UnlockPages): locked
 * pages (DMA) are never relocated; one that still could goes to the bottom
 * of RAM first (vm.h nc_vm_settle_low). */
static uint64_t MmLockUnlockBufferPages(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (!a[1]) {
        return 0;
    }
    const bool unlock = a[2] & 0xFF;
    const uint64_t end = (uint64_t)a[0] + a[1];
    for (uint64_t va = a[0] & ~(NC_PAGE - 1); va < end; va += NC_PAGE) {
        uint32_t pa = nc_vm_phys(k->vm, (uint32_t)va);
        if (pa == UINT32_MAX) {
            continue;
        }
        if (!unlock) {
            const uint32_t to = nc_vm_settle_low(k->vm, pa);
            if (to != pa && g_mm_logs.locked_moved++ < 4) {
                nc_log("xbased-native", "mm: page of %08x locked at %08x, moved down from %08x first", (uint32_t)va,
                       to, pa);
            }
            pa = to;
        }
        nc_vm_pin(k->vm, pa, false, unlock ? -1 : 1);
    }
    return 0;
}

/* MmLockUnlockPhysicalPage(PhysicalAddress, UnlockPage) */
static uint64_t MmLockUnlockPhysicalPage(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_vm_pin(k->vm, a[0], false, a[1] & 0xFF ? -1 : 1);
    return 0;
}

/* MmUnmapIoSpace: nothing to do. */
static uint64_t MmNothing(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return 0;
}

/* ----------------------------------------- memory kept for the next title */

/* MmPersistContiguousMemory(BaseAddress, NumberOfBytes, Persist): contiguous
 * memory kept across a quick reboot. D3D's PersistDisplay keeps the frame on
 * screen for the next title (AvSetSavedDataAddress), which draws its loading
 * screen over it (Splinter Cell Chaos Theory's missions). The core boots
 * afresh for the next XBE: at the reboot the kept ranges are copied out (the
 * HLE GPU's images over them written back first) and handed to the next
 * boot (g_kept_hand), which puts them back, allocated, before the title
 * loads: where they were, but for the saved display (kept_low).
 *
 * A block that is freed is kept no more (contig_free): the console's mark is
 * a bit in the page's own entry, which the free list writes over. A title
 * that leaves by itself calls PersistDisplay and then XLaunchNewImage, which
 * calls it again: the first block freed, a second one kept. Where that one
 * got another place, the first one's mark went on, and its 1204 KiB came
 * back allocated at every relaunch from then on, no one's: Splinter Cell
 * Pandora Tomorrow, played on from level to level, ran out of RAM in
 * Jerusalem (#631). */
#define MAX_KEPT   8

typedef struct KeptRange {
    uint32_t va, len;
} KeptRange;

static KeptRange g_kept[MAX_KEPT];
static unsigned g_nkept;

/* The handoff's part (nc_mm_keep_save to the next boot's
 * nc_mm_keep_restore, kept in the process over nc_kernel_end): the saved
 * display's address and the kept ranges with their bytes; n 0: none. */
static struct {
    uint32_t saved;
    unsigned n;
    struct {
        uint32_t va, len;
        uint8_t *bytes;
    } r[MAX_KEPT];
} g_kept_hand;

static void kept_hand_drop(void)
{
    for (unsigned i = 0; i < g_kept_hand.n; i++) {
        free(g_kept_hand.r[i].bytes);
    }
    memset(&g_kept_hand, 0, sizeof(g_kept_hand));
}

void nc_mm_handoff_drop(void)
{
    kept_hand_drop();
    stale_hand_drop();
}

static uint64_t MmPersistContiguousMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t va = a[0], len = a[1];
    const bool keep = (a[2] & 0xFF) != 0;
    unsigned i = 0;
    while (i < g_nkept && g_kept[i].va != va) {
        i++;
    }
    if (keep && i == g_nkept && g_nkept < MAX_KEPT) {
        g_nkept++;
    }
    if (keep && i < g_nkept) {
        g_kept[i].va = va;
        g_kept[i].len = len;
    } else if (!keep && i < g_nkept) {
        g_kept[i] = g_kept[--g_nkept];
    }
    nc_log("xbased-native-mm", "MmPersistContiguousMemory %08x+%u: %s", va, len, keep ? "kept" : "released");
    return 0;
}

void nc_mm_keep_drop(uint32_t va)
{
    for (unsigned i = 0; i < g_nkept; i++) {
        if (g_kept[i].va == va) {
            g_kept[i] = g_kept[--g_nkept];
            return;
        }
    }
}

static uint32_t kept_pa(NcKernel *k, uint32_t va)
{
    return (va & NC_CONTIG_WINDOW) ? va & ~NC_CONTIG_WINDOW : nc_vm_phys(k->vm, va);
}

void nc_mm_keep_save(NcKernel *k, uint32_t saved)
{
    nc_mm_handoff_drop();               /* (an earlier relaunch's no boot took) */
    for (unsigned i = 0; i < g_nkept && k->hle_keep; i++) {
        k->hle_keep(kept_pa(k, g_kept[i].va), g_kept[i].len);
    }
    if (k->hle_keep) {
        k->hle_keep(0, k->vm->ram_size);    /* all of RAM goes over (stale_save) */
    }
    if (k->hle_keep_wait && !k->hle_keep_wait(2000000000ull)) {
        nc_log("xbased-native-mm", "kept memory: the GPU's copies did not come back; saved as it is");
    }
    nc_vm_will_read(NC_CONTIG_WINDOW, k->vm->ram_size);  /* the window's pages a target closed */
    stale_save(k);
    if (!g_nkept) {
        return;
    }
    uint32_t bytes = 0;
    bool ok = true;
    for (unsigned i = 0; ok && i < g_nkept; i++) {
        const uint32_t pa = kept_pa(k, g_kept[i].va), len = g_kept[i].len;
        ok = pa < k->vm->ram_size && len <= k->vm->ram_size - pa;
        if (ok) {
            nc_vm_will_read(NC_CONTIG_WINDOW + pa, len);    /* the window's pages a target closed */
        }
        uint8_t *copy = ok ? malloc(len ? len : 1) : NULL;
        ok = copy != NULL;
        if (ok) {
            memcpy(copy, k->vm->ram + pa, len);
            g_kept_hand.r[g_kept_hand.n].va = g_kept[i].va;
            g_kept_hand.r[g_kept_hand.n].len = len;
            g_kept_hand.r[g_kept_hand.n++].bytes = copy;
        }
        bytes += len;
    }
    if (ok) {
        g_kept_hand.saved = saved;
    } else {
        kept_hand_drop();               /* all of them or none, as the next boot finds them */
    }
    nc_log("xbased-native-mm", "kept memory: %u range(s), %u KiB, saved display %08x%s", g_nkept, bytes >> 10, saved,
           ok ? " for the next title" : ": not kept");
}

/* The saved display goes back in the lowest free pages, not where the last
 * title had it: the next title finds it by AvGetSavedDataAddress and frees
 * it once its own frame is up. On the console it sits at the bottom of
 * RAM, the new title's image above it, the hole each title's frees and
 * the next one's PersistDisplay takes again (xemu, retail kernel: 1204 KiB
 * at 0x3D000, Call of Duty 2: Big Red One's two programs both ways). Where
 * the last title had it, in the middle, it split the free RAM the next
 * one sizes its memory by: Big Red One's multiplayer program, entered from
 * the single player menu, took a 51 MiB block above it, left 2.8 MiB for a
 * heap where the console leaves too little for one (it then keeps all in
 * its block, as when started alone), and its first disc read into that
 * heap wrote through a null buffer (#779). The pa of the first free run
 * of size from the bottom, UINT32_MAX for none. */
static uint32_t kept_low(NcKernel *k, uint32_t size)
{
    const NcVm *vm = k->vm;
    const uint32_t pages = size / NC_PAGE, all = vm->ram_size / NC_PAGE;
    for (uint32_t p = 0, run = 0; p < all; p++) {
        run = vm->page_used[p] ? 0 : run + 1;
        if (run == pages) {
            return (p + 1 - pages) * NC_PAGE;
        }
    }
    return UINT32_MAX;
}

/* The saved display moved (kept_low): it is the D3D surface the next title
 * gets back (GetPersistedSurface), a header then its pixels, and the
 * header's Data, the pixels' physical address, goes with it. Left where
 * the last title had them, Unreal Championship's match program took that
 * address for its frame buffer and drew its loading screen there, over
 * its own code (#804). at: the header in the block, old and pa: the
 * block's physical address before and after. */
static void kept_surface_moved(NcKernel *k, uint32_t at, uint32_t len, uint32_t old, uint32_t pa)
{
    enum { TYPE_MASK = 0x00070000u, TYPE_SURFACE = 0x00050000u };  /* D3DCOMMON_TYPE_* */
    if (at > len || len - at < 8) {
        return;
    }
    uint8_t *h = k->vm->ram + pa + at;
    const uint32_t common = nc_rd32(h), data = nc_rd32(h + 4), dpa = data & ~NC_CONTIG_WINDOW;
    if ((common & TYPE_MASK) == TYPE_SURFACE && dpa >= old && dpa - old < len) {
        nc_wr32(h + 4, (data & NC_CONTIG_WINDOW) | (dpa - old + pa));
        nc_log("xbased-native-mm", "the saved display's surface: its pixels %08x now %08x", data,
               (data & NC_CONTIG_WINDOW) | (dpa - old + pa));
    }
}

uint32_t nc_mm_keep_restore(NcKernel *k)
{
    stale_restore(k);
    uint32_t saved = g_kept_hand.n ? g_kept_hand.saved : 0;
    for (unsigned i = 0; i < g_kept_hand.n; i++) {
        const uint32_t len = g_kept_hand.r[i].len, size = nc_align_up(len ? len : 1, NC_PAGE);
        const uint32_t was = g_kept_hand.r[i].va;
        uint32_t va = was, pa = va & ~NC_CONTIG_WINDOW;
        bool moved = false;
        if (saved && (saved & ~(NC_PAGE - 1)) == va && (va & NC_CONTIG_WINDOW) && len <= k->vm->ram_size) {
            const uint32_t low = kept_low(k, size);
            if (low != UINT32_MAX && low < pa) {
                nc_log("xbased-native-mm", "kept memory %08x+%u: the saved display, to %08x (the bottom of RAM)", va,
                       len, NC_CONTIG_WINDOW | low);
                saved = (saved - va) + (NC_CONTIG_WINDOW | low);
                pa = low;
                va = NC_CONTIG_WINDOW | low;
                moved = true;
            }
        }
        const bool fits = (va & NC_CONTIG_WINDOW) && pa < k->vm->ram_size && len <= k->vm->ram_size &&
                          size <= k->vm->ram_size - pa && g_ncontig < MAX_CONTIG;
        if (!fits || !nc_vm_claim_phys(k->vm, pa, size)) {
            nc_log("xbased-native-mm", "kept memory %08x+%u: not restored", va, len);
            if (moved) {
                saved = 0;      /* (nothing there to show) */
            }
            continue;
        }
        memcpy(k->vm->ram + pa, g_kept_hand.r[i].bytes, len);
        if (moved) {
            kept_surface_moved(k, saved - va, len, was & ~NC_CONTIG_WINDOW, pa);
        }
        g_contig[g_ncontig++] = (Contig){va, size, 0, 0, PAGE_READWRITE};
        g_kept[g_nkept].va = va;
        g_kept[g_nkept++].len = len;
        nc_log("xbased-native-mm", "kept memory %08x+%u restored", va, len);
    }
    kept_hand_drop();                   /* taken: this boot's alone */
    return saved;
}

unsigned nc_mm_kept(uint32_t *pa, uint32_t *len, unsigned max)
{
    unsigned n = 0;
    for (unsigned i = 0; i < g_nkept && n < max; i++, n++) {
        pa[n] = g_kept[i].va & ~NC_CONTIG_WINDOW;
        len[n] = g_kept[i].len;
    }
    return n;
}

/* MmQueryAddressProtect(VirtualAddress): the page's protection as it was
 * allocated or set, cache bits included. Ultimate Spider-Man's free() tells
 * its write-combined contiguous blocks (PAGE_READWRITE | PAGE_WRITECOMBINE)
 * by them: told PAGE_READWRITE, it freed one as a heap block, through the
 * dword before it (a fault the title doesn't handle, at boot). */
static uint64_t MmQueryAddressProtect(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (nc_vm_phys(k->vm, a[0]) == UINT32_MAX) {
        return 0;
    }
    const Contig *c = contig_holding(a[0]);
    const Region *r = c ? NULL : region_at(a[0]);
    const uint32_t page = (a[0] & ~NC_CONTIG_WINDOW) / NC_PAGE;
    const uint32_t p = c ? (page < PROT_PAGES && g_page_prot[page] ? g_page_prot[page] : c->protect) : r ? r->protect : 0;
    return p ? p : PAGE_READWRITE;
}

/* MmSetAddressProtect(BaseAddress, NumberOfBytes, NewProtect): recorded for
 * MmQueryAddressProtect, for the pages it covers of the contiguous block it
 * falls in (memory is flat here: no access checks) */
static uint64_t MmSetAddressProtect(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const Contig *c = contig_holding(a[0]);
    if (c && a[1]) {
        const uint32_t left = c->va + c->size - a[0];
        page_prot_set(a[0], a[1] < left ? a[1] : left, a[2]);
    }
    return 0;
}

/* The GPU's instance memory pages in [pa, pa + len) D3D left back to RAM:
 * the ones still kept from boot, no block's nor mapped (a state saved before
 * D3D started by a build that kept only D3D's part may have them in use). */
static void gpu_instance_give_back(NcKernel *k, uint32_t pa, uint32_t len)
{
    NcVm *vm = k->vm;
    uint32_t back = 0;
    for (uint32_t p = pa; p < pa + len; p += NC_PAGE) {
        const uint32_t va = vm->rmap[p / NC_PAGE];
        if (vm->page_used[p / NC_PAGE] == 1 && !contig_holding(NC_CONTIG_WINDOW | p) &&
            !(va && vm->pte[va / NC_PAGE] == (p | NC_PTE_VALID))) {
            nc_vm_free_phys(vm, p, NC_PAGE);
            back += NC_PAGE;
        }
    }
    nc_log("xbased-native", "mm: the GPU's instance memory: %u KiB at %08x back to RAM", back >> 10, pa);
}

/* MmClaimGpuInstanceMemory(NumberOfBytes, NumberOfPaddingBytes): the GPU's
 * instance memory sits at the top of RAM below a 64 KiB pad; the result is
 * the end of that block. Its pages below the size claimed go back to RAM, as
 * the console's kernel frees them (MAXULONG: the end asked for only). */
static uint64_t MmClaimGpuInstanceMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t pad = NC_GPU_PAD;
    if (a[1]) {
        nc_vm_wr32(k->vm, a[1], pad);
    }
    if (!g_gpu_instance_end && a[0] != UINT32_MAX) {
        g_gpu_instance_end = k->vm->ram_size - pad;
        /* kept from boot (NC_GPU_TOP, kernel.c): the rest freed, or a
         * larger block's claimed */
        const uint32_t size = nc_align_up(a[0], NC_PAGE), kept = NC_GPU_TOP - pad;
        if (size > kept) {
            nc_vm_claim_phys(k->vm, g_gpu_instance_end - size, size - kept);
        } else if (size < kept) {
            gpu_instance_give_back(k, g_gpu_instance_end - kept, kept - size);
        }
    }
    return NC_CONTIG_WINDOW | (k->vm->ram_size - pad);
}

/* MmMapIoSpace(PhysicalAddress, NumberOfBytes, ProtectType): device windows
 * keep their addresses; RAM is reached through the contiguous window. */
static uint64_t MmMapIoSpace(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return a[0] < k->vm->phys_end ? (NC_CONTIG_WINDOW | a[0]) : a[0];
}

/* MmCreateKernelStack(NumberOfBytes, DebuggerThread) -> top of the new stack */
static uint64_t MmCreateKernelStack(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t base;
    if (!nc_ps_stack_alloc(k, nc_align_up(a[0], NC_PAGE), &base)) {
        return 0;
    }
    return base + nc_align_up(a[0], NC_PAGE);
}

/* MmDeleteKernelStack(StackBase, StackLimit) */
static uint64_t MmDeleteKernelStack(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    decommit(k, a[1], a[0] - a[1]);
    if (a[0] > a[1]) {
        nc_ps_stack_free(k, a[1], a[0] - a[1]);
    }
    return 0;
}

/* MmQueryStatistics(MemoryStatistics): MM_STATISTICS { Length (0x24), TotalPhysicalPages,
 *   AvailablePages, VirtualMemoryBytesCommitted, VirtualMemoryBytesReserved,
 *   CachePagesCommitted, PoolPagesCommitted, StackPagesCommitted, ImagePagesCommitted } */
static uint64_t MmQueryStatistics(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (nc_vm_rd32(k->vm, a[0]) != 0x24) {
        return NC_STATUS_INVALID_PARAMETER;
    }
    const uint32_t total = k->vm->ram_size / NC_PAGE;
    uint32_t used = 0;
    for (uint32_t p = 0; p < total; p++) {
        used += k->vm->page_used[p] != 0;
    }
    uint32_t committed = 0, reserved = 0, image = 0;
    for (unsigned i = 0; i < g_nregions; i++) {
        reserved += g_regions[i].size;
        for (uint32_t p = g_regions[i].base; p < g_regions[i].base + g_regions[i].size; p += NC_PAGE) {
            if (nc_vm_phys(k->vm, p) != UINT32_MAX) {
                if (g_regions[i].image) {
                    image++;
                } else {
                    committed += NC_PAGE;
                }
            }
        }
    }
    /* (the slack over aligned blocks: free on the console) */
    const uint32_t avail = total - used + contig_slack_bytes() / NC_PAGE;
    const uint32_t s[9] = {0x24, total, avail, committed, reserved, 0, k->pool_len / NC_PAGE, 0, image};
    memcpy(nc_vm_host(k->vm, a[0]), s, sizeof(s));
    return NC_STATUS_SUCCESS;
}

/* No page of RAM is free (vm.c nc_vm_short_hook): the slack over aligned
 * blocks goes back (contig_slack_give_back), then the pages mapped over the
 * threads' stack tops (kernel/ps.c nc_ps_over_give_back). */
static NcKernel *g_short_k;
static uint32_t ram_short(NcVm *vm, uint32_t want)
{
    (void)vm;
    if (!g_short_k) {
        return 0;
    }
    const uint32_t given = contig_slack_give_back(g_short_k, want);
    return given >= want ? given : given + nc_ps_over_give_back(g_short_k, want - given);
}

void nc_mm_end(bool relaunch)
{
    memset(g_regions, 0, sizeof(g_regions));
    g_nregions = 0;
    memset(g_contig, 0, sizeof(g_contig));
    g_ncontig = 0;
    memset(g_page_prot, 0, sizeof(g_page_prot));
    g_gpu_instance_end = 0;
    memset(g_kept, 0, sizeof(g_kept));
    g_nkept = 0;
    stale_drop();                       /* (pages no block took) */
    memset(&g_mm_logs, 0, sizeof(g_mm_logs));
    g_short_k = NULL;                   /* (the hook itself goes with nc_vm_end) */
    if (!relaunch) {
        nc_mm_handoff_drop();
    }
}

void nc_mm_register(NcKernel *k)
{
    g_short_k = k;
    nc_vm_short_hook = ram_short;
    nc_kernel_impl(k, "NtAllocateVirtualMemory", NtAllocateVirtualMemory);
    nc_kernel_impl(k, "NtFreeVirtualMemory", NtFreeVirtualMemory);
    nc_kernel_impl(k, "NtQueryVirtualMemory", NtQueryVirtualMemory);
    nc_kernel_impl(k, "NtProtectVirtualMemory", NtProtectVirtualMemory);
    nc_kernel_impl(k, "MmAllocateContiguousMemory", MmAllocateContiguousMemory);
    nc_kernel_impl(k, "MmAllocateContiguousMemoryEx", MmAllocateContiguousMemoryEx);
    nc_kernel_impl(k, "MmFreeContiguousMemory", MmFreeContiguousMemory);
    nc_kernel_impl(k, "MmAllocateSystemMemory", MmAllocateSystemMemory);
    nc_kernel_impl(k, "MmFreeSystemMemory", MmFreeSystemMemory);
    nc_kernel_impl(k, "MmQueryAllocationSize", MmQueryAllocationSize);
    nc_kernel_impl(k, "MmGetPhysicalAddress", MmGetPhysicalAddress);
    nc_kernel_impl(k, "MmIsAddressValid", MmIsAddressValid);
    nc_kernel_impl(k, "MmPersistContiguousMemory", MmPersistContiguousMemory);
    nc_kernel_impl(k, "MmSetAddressProtect", MmSetAddressProtect);
    nc_kernel_impl(k, "MmLockUnlockBufferPages", MmLockUnlockBufferPages);
    nc_kernel_impl(k, "MmLockUnlockPhysicalPage", MmLockUnlockPhysicalPage);
    nc_kernel_impl(k, "MmUnmapIoSpace", MmNothing);
    nc_kernel_impl(k, "MmQueryAddressProtect", MmQueryAddressProtect);
    nc_kernel_impl(k, "MmClaimGpuInstanceMemory", MmClaimGpuInstanceMemory);
    nc_kernel_impl(k, "MmMapIoSpace", MmMapIoSpace);
    nc_kernel_impl(k, "MmCreateKernelStack", MmCreateKernelStack);
    nc_kernel_impl(k, "MmDeleteKernelStack", MmDeleteKernelStack);
    nc_kernel_impl(k, "MmQueryStatistics", MmQueryStatistics);
}

/* ---------------------------------------------------------- savestates */

typedef struct NcMmState {
    uint32_t nregions, ncontig, nkept, gpu_instance_end;
    uint32_t nro; /* runs of pages the title made read-only (v3) */
} NcMmState;

/* A run of pages the title made read-only (nc_vm_guest_ro). */
typedef struct RoRun {
    uint32_t va, len;
} RoRun;

#define NC_DEF_SECTION MM
#define NC_DEF_FILE "native/state/mm.def"
#include "native/state/def.h"
#include "native/state/sections.h"

/* The read-only runs of the regions outside the image, into ro (NULL: only counted). */
static uint32_t ro_runs(const NcVm *vm, RoRun *ro)
{
    uint32_t n = 0, end = 0;
    for (unsigned i = 0; i < g_nregions; i++) {
        const Region *r = &g_regions[i];
        for (uint32_t p = r->base; !r->image && p - r->base < r->size; p += NC_PAGE) {
            if (!nc_vm_guest_ro_has(vm, p)) {
                continue;
            }
            if (n && end == p) {
                if (ro) {
                    ro[n - 1].len += NC_PAGE;
                }
            } else {
                if (ro) {
                    ro[n] = (RoRun){p, NC_PAGE};
                }
                n++;
            }
            end = p + NC_PAGE;
        }
    }
    return n;
}

bool nc_mm_state_save(NcBuf *b)
{
    const NcVm *vm = nc_state_kernel()->vm;
    NcMmState st = {g_nregions, g_ncontig, g_nkept, g_gpu_instance_end, ro_runs(vm, NULL)};
    RoRun *ro = st.nro ? calloc(st.nro, sizeof(*ro)) : NULL;
    if (st.nro && !ro) {
        return false;
    }
    st.nro = ro ? ro_runs(vm, ro) : 0;
    nc_rec_put(b, &nc_rec_NcMmState, &st);
    nc_recs_put(b, &nc_rec_Region, g_regions, sizeof(g_regions[0]), g_nregions);
    nc_recs_put(b, &nc_rec_Contig, g_contig, sizeof(g_contig[0]), g_ncontig);
    nc_recs_put(b, &nc_rec_KeptRange, g_kept, sizeof(g_kept[0]), g_nkept);
    nc_recs_put(b, &nc_rec_RoRun, ro, sizeof(RoRun), st.nro);
    free(ro);
    return true;
}

bool nc_mm_state_load(NcRd *r, unsigned v)
{
    NcMmState st = {0};
    nc_rec_get(r, &nc_rec_NcMmState, &st, v);
    if (st.nregions > MAX_REGIONS || st.ncontig > MAX_CONTIG || st.nkept > MAX_KEPT) {
        return false;
    }
    memset(g_regions, 0, sizeof(g_regions));
    memset(g_contig, 0, sizeof(g_contig));
    memset(g_kept, 0, sizeof(g_kept));
    memset(g_page_prot, 0, sizeof(g_page_prot));
    nc_recs_get(r, &nc_rec_Region, g_regions, sizeof(g_regions[0]), st.nregions, v);
    nc_recs_get(r, &nc_rec_Contig, g_contig, sizeof(g_contig[0]), st.ncontig, v);
    nc_recs_get(r, &nc_rec_KeptRange, g_kept, sizeof(g_kept[0]), st.nkept, v);
    g_nregions = st.nregions;
    g_ncontig = st.ncontig;
    g_nkept = st.nkept;
    g_gpu_instance_end = st.gpu_instance_end;
    /* the pages the title made read-only, over the VM section's pages (loaded
     * before); the session's own go first */
    NcVm *vm = nc_state_kernel()->vm;
    nc_vm_guest_ro(vm, 0, NC_CONTIG_WINDOW, false);
    uint32_t pages = 0;
    for (uint32_t i = 0; i < st.nro && !r->fail; i++) {
        RoRun run = {0};
        nc_rec_get(r, &nc_rec_RoRun, &run, v);
        if (run.va < NC_CONTIG_WINDOW && run.len <= NC_CONTIG_WINDOW - run.va) {
            nc_vm_guest_ro(vm, run.va, run.len, true);
            pages += run.len / NC_PAGE;
        }
    }
    if (st.nro) {
        nc_log("xbased-native-state", "mm: %u read-only pages of the title's (%u runs)", pages, st.nro);
    }
    return !r->fail;
}
