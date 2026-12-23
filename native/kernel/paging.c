/*
 * xbased native core — page tables for titles that keep their own.
 *
 * The core maps guest memory itself (core/vm.c) and titles never see page
 * tables, except one that reads CR3 and edits entries through the 0xF0000000
 * view of RAM, as Fable's pager does: it installs page tables for windows it
 * reserved and maps its pages into them, flushing with INVLPG or a CR3
 * reload. The page directory CR3 names holds what the Xbox kernel's does
 * for RAM: 4 MiB pages mapping it at 0x80000000, already applied (the core
 * maps that view itself). Hitman 2 copies those entries to 0x08000000 and
 * 0x88000000, cached, and works in its 46 MiB heap through the 0x88000000
 * alias: from an empty directory it copied nothing, and the first access
 * there was a fault the title doesn't handle (a black screen at boot).
 * After each flush, what the title wrote is applied to the guest mapping:
 * present PTEs and 4 MiB PDEs map their pages, cleared ones unmap. Entries
 * are compared with the ones applied last, so a flush costs a scan of the
 * title's tables and the changed entries.
 *
 * Between flushes the CPU walks the tables on a TLB miss, and titles count
 * on it: Fable points a PDE at the page directory itself, so its page
 * tables appear as a 4 MiB window, adds a page table and reads its PTEs
 * through the window before any flush. A guest access to a page the guest
 * doesn't have first looks at the tables (nc_paging_fault).
 */
#include "native/kernel/kernel.h"
#include "native/core/mmio.h"

#include <stdlib.h>

#define PTE_PRESENT 0x001u
#define PDE_LARGE   0x080u
#define LARGE_PAGE  0x400000u

static uint32_t g_pd_pa = UINT32_MAX;
static uint32_t g_pd_applied[1024];
static uint32_t *g_pt_applied[1024]; /* per present PDE: the PTEs applied */
static unsigned g_outside_warned;     /* map_page's, the first 8 */
static unsigned g_selfmap_told;       /* selfmap_write's, the first 4 */

uint32_t nc_paging_cr3(NcKernel *k)
{
    if (g_pd_pa == UINT32_MAX) {
        const uint32_t pa = nc_vm_alloc_phys(k->vm, NC_PAGE, 0, k->vm->ram_size);
        if (pa == UINT32_MAX) {
            nc_log("xbased-native", "paging: no page for the page directory");
            return 0;
        }
        memset(k->vm->ram + pa, 0, NC_PAGE);
        g_pd_pa = pa;
        /* present, writable, accessed, dirty, 4 MiB, global */
        for (uint32_t i = 0; i < k->vm->ram_size / LARGE_PAGE && i < 256; i++) {
            const uint32_t pde = (i * LARGE_PAGE) | 0x1E3u;
            nc_wr32(k->vm->ram + pa + 4 * (0x200 + i), pde);
            g_pd_applied[0x200 + i] = pde;
        }
        nc_log("xbased-native", "paging: the title reads CR3; page directory at pa %08x", pa);
    }
    return g_pd_pa;
}

/* Code translated from what was mapped at va goes with the mapping. */
static void unmap(NcKernel *k, uint32_t va, uint32_t len)
{
    nc_vm_unmap(k->vm, va, len);
    nc_cpu_invalidate(k->cpu, va, len);
}

static void map_page(NcKernel *k, uint32_t va, uint32_t pa, uint32_t len)
{
    if ((uint64_t)pa + len > k->vm->ram_size) {
        if (g_outside_warned++ < 8) {
            nc_log("xbased-native", "paging: %08x -> pa %08x is outside RAM: left unmapped", va, pa);
        }
        return;
    }
    nc_vm_map(k->vm, va, pa, len);
    for (uint32_t off = 0; off < len; off += NC_PAGE) {
        nc_vm_pin(k->vm, pa + off, true, 0); /* in the title's tables: it stays put */
    }
}

/* A page table no longer applied: its mapped entries go. */
static void drop_table(NcKernel *k, unsigned i)
{
    uint32_t *applied = g_pt_applied[i];
    for (unsigned j = 0; applied && j < 1024; j++) {
        if (applied[j] & PTE_PRESENT) {
            unmap(k, (i << 22) | (j << 12), NC_PAGE);
        }
        if (applied) {
            applied[j] = 0;
        }
    }
}

/* Applies PDE i and the page table it names. */
static void sync_pde(NcKernel *k, unsigned i)
{
    const uint8_t *ram = k->vm->ram;
    {
        const uint32_t pde = nc_rd32(ram + g_pd_pa + 4 * i), old = g_pd_applied[i];
        if (!(pde & PTE_PRESENT) && !(old & PTE_PRESENT)) {
            return;
        }
        const uint32_t va4m = i << 22;
        /* The PDE changed what it points at: undo the old one first. */
        if ((old & PTE_PRESENT) && pde != old) {
            if (old & PDE_LARGE) {
                unmap(k, va4m, LARGE_PAGE);
            } else if (!(pde & PTE_PRESENT) || (pde & PDE_LARGE) || ((pde ^ old) & ~0xFFFu)) {
                drop_table(k, i);
            }
        }
        g_pd_applied[i] = pde;
        if (!(pde & PTE_PRESENT)) {
            return;
        }
        if (pde & PDE_LARGE) {
            if (pde != old) {
                map_page(k, va4m, pde & 0xFFC00000u, LARGE_PAGE);
            }
            return;
        }
        const uint32_t pt_pa = pde & ~0xFFFu;
        if ((uint64_t)pt_pa + NC_PAGE > k->vm->ram_size) {
            return;
        }
        if (!g_pt_applied[i]) {
            g_pt_applied[i] = calloc(1024, sizeof(uint32_t));
            if (!g_pt_applied[i]) {
                return;
            }
        }
        uint32_t *applied = g_pt_applied[i];
        for (unsigned j = 0; j < 1024; j++) {
            const uint32_t pte = nc_rd32(ram + pt_pa + 4 * j);
            if (pte == applied[j]) {
                continue;
            }
            const uint32_t va = va4m | (j << 12);
            if (pte & PTE_PRESENT) {
                if (!(applied[j] & PTE_PRESENT)) {
                    map_page(k, va, pte & ~0xFFFu, NC_PAGE);
                } else if ((pte ^ applied[j]) & ~0xFFFu) {
                    unmap(k, va, NC_PAGE);
                    map_page(k, va, pte & ~0xFFFu, NC_PAGE);
                }
            } else if (applied[j] & PTE_PRESENT) {
                unmap(k, va, NC_PAGE);
            }
            applied[j] = pte;
        }
    }
}

void nc_paging_flush(NcKernel *k)
{
    if (g_pd_pa == UINT32_MAX) {
        return;
    }
    for (unsigned i = 0; i < 1024; i++) {
        sync_pde(k, i);
    }
}

bool nc_paging_fault(NcKernel *k, uint32_t va)
{
    if (g_pd_pa != UINT32_MAX) {
        sync_pde(k, va >> 22);
        if (nc_vm_phys(k->vm, va) != UINT32_MAX) {
            return true;
        }
    }
    return false;
}

/* The kernel's page tables through their self-map: the PTEs at 0xC0000000,
 * the directory at 0xC0300000. The core keeps no tables, so the window is a
 * device whose entries are made from the guest's mapping when they are read:
 * a PDE for each 4 MiB with a page mapped (4 MiB pages for RAM at 0x80000000,
 * as the Xbox kernel maps it), a PTE for each mapped page, writable unless
 * the title made it read-only and reachable from ring 3, as the flat model
 * lets ring 3 reach any page. Xbox Music Mixer runs its media decoders in
 * ring 3: it grants their pages to ring 3 (U/S in each present PTE, then
 * INVLPG) and checks every pointer the ring-3 code hands back against the
 * tables (a 4 KiB page, present, U/S). Its tables read as empty (a page
 * with nothing present), every check failed and no song played ("Unable to
 * load track", #560). Stores change nothing: what a title sets there is
 * what the window already reads. */
#define SELFMAP_VA   0xC0000000u
#define SELFMAP_SIZE 0x400000u
#define SELFMAP_DIR  0xC0000u   /* the directory's first entry, in entries from SELFMAP_VA */
#define ENTRY_4K     0x067u     /* present, writable, user, accessed, dirty */
#define ENTRY_4M     0x1E3u     /* present, writable, accessed, dirty, 4 MiB, global */

static bool ram_view(const NcVm *vm, uint32_t va)
{
    return va >= 0x80000000u && va - 0x80000000u < vm->ram_size;
}

/* Entry n of the window: the PTE of page n, the directory's from SELFMAP_DIR on. */
static uint32_t selfmap_entry(const NcVm *vm, uint32_t n)
{
    if (n - SELFMAP_DIR < 1024) {
        const uint32_t i = n - SELFMAP_DIR, va = i << 22;
        if (i == SELFMAP_VA >> 22) {
            return ENTRY_4K & ~0x4u; /* the window itself */
        }
        if (ram_view(vm, va)) {
            return (va - 0x80000000u) | ENTRY_4M;
        }
        for (uint32_t p = va / NC_PAGE; p < va / NC_PAGE + 1024; p++) {
            if (vm->pte[p] & NC_PTE_VALID) {
                return ENTRY_4K; /* its table at 0: no title reads tables through the RAM view */
            }
        }
        return 0;
    }
    const uint32_t va = n * NC_PAGE, pa = nc_vm_phys(vm, va);
    if (pa == UINT32_MAX || ram_view(vm, va)) {
        return 0;
    }
    return pa | (nc_vm_guest_ro_has(vm, va) ? ENTRY_4K & ~0x2u : ENTRY_4K);
}

static uint64_t selfmap_read(void *opaque, uint32_t off, unsigned size)
{
    const NcVm *vm = ((NcKernel *)opaque)->vm;
    uint64_t v = 0;
    for (unsigned b = 0; b < size && off + b < SELFMAP_SIZE; b++) {
        const uint32_t at = off + b;
        v |= (uint64_t)((selfmap_entry(vm, at / 4) >> (8 * (at % 4))) & 0xFFu) << (8 * b);
    }
    return v;
}

static void selfmap_write(void *opaque, uint32_t off, uint64_t value, unsigned size)
{
    const uint64_t now = selfmap_read(opaque, off, size);
    const uint64_t mask = size >= 8 ? UINT64_MAX : (1ull << (8 * size)) - 1;
    if (((now ^ value) & mask) && g_selfmap_told < 4) {
        g_selfmap_told++;
        nc_log("xbased-native", "paging: a store of %llx to the page tables' self-map at %08x (it reads %llx): left as it was",
               (unsigned long long)(value & mask), SELFMAP_VA + off, (unsigned long long)now);
    }
}

/* A title's own directory with an entry for the window keeps it (its tables
 * map it, nc_paging_fault). */
static bool selfmap_owns(void *opaque, uint32_t off)
{
    const NcKernel *k = opaque;
    return g_pd_pa == UINT32_MAX ||
           !(nc_rd32(k->vm->ram + g_pd_pa + 4 * ((SELFMAP_VA + off) >> 22)) & PTE_PRESENT);
}

/* The self-map's window, registered once a run (the registry is the run's:
 * core/mmio.c) */
static NcMmioDev g_selfmap_dev = {
    .name = "page tables",
    .base = SELFMAP_VA,
    .size = SELFMAP_SIZE,
    .read = selfmap_read,
    .write = selfmap_write,
    .owns = selfmap_owns,
};

void nc_paging_init(NcKernel *k)
{
    if (!g_selfmap_dev.opaque) {
        g_selfmap_dev.opaque = k;
        nc_mmio_register(&g_selfmap_dev);
    }
}

void nc_paging_end(void)
{
    g_pd_pa = UINT32_MAX;
    memset(g_pd_applied, 0, sizeof(g_pd_applied));
    for (unsigned i = 0; i < 1024; i++) {
        free(g_pt_applied[i]);
        g_pt_applied[i] = NULL;
    }
    g_outside_warned = 0;
    g_selfmap_told = 0;
    g_selfmap_dev.opaque = NULL;        /* registered again by the next run's nc_paging_init */
}

/* ---------------------------------------------------------- savestates */

typedef struct NcPagingState {
    uint32_t pd_pa;
    uint32_t pd_applied[1024];
    uint32_t ntables;
} NcPagingState;

typedef struct NcPagingTable {
    uint32_t pde;
    uint32_t pte[1024];
} NcPagingTable;

#define NC_DEF_SECTION PAGE
#define NC_DEF_FILE "native/state/paging.def"
#include "native/state/def.h"
#include "native/state/sections.h"

bool nc_page_state_save(NcBuf *b)
{
    static NcPagingState st;
    st.pd_pa = g_pd_pa;
    memcpy(st.pd_applied, g_pd_applied, sizeof(st.pd_applied));
    st.ntables = 0;
    for (unsigned i = 0; i < 1024; i++) {
        st.ntables += g_pt_applied[i] != NULL;
    }
    nc_rec_put(b, &nc_rec_NcPagingState, &st);
    for (unsigned i = 0; i < 1024; i++) {
        if (g_pt_applied[i]) {
            static NcPagingTable t;
            t.pde = i;
            memcpy(t.pte, g_pt_applied[i], sizeof(t.pte));
            nc_rec_put(b, &nc_rec_NcPagingTable, &t);
        }
    }
    return true;
}

bool nc_page_state_load(NcRd *r, unsigned v)
{
    static NcPagingState st;
    memset(&st, 0, sizeof(st));
    st.pd_pa = UINT32_MAX;
    nc_rec_get(r, &nc_rec_NcPagingState, &st, v);
    if (st.ntables > 1024) {
        return false;
    }
    /* the directory is a page of RAM, or there is none: its entries are read
     * through the RAM view at this address */
    const NcVm *vm = nc_state_kernel()->vm;
    if (st.pd_pa != UINT32_MAX && ((st.pd_pa & (NC_PAGE - 1)) || (uint64_t)st.pd_pa + NC_PAGE > vm->ram_size)) {
        nc_log("xbased-native-state", "paging: the page directory at %08x isn't a page of RAM (a damaged state)",
               st.pd_pa);
        return false;
    }
    for (unsigned i = 0; i < 1024; i++) {
        free(g_pt_applied[i]);
        g_pt_applied[i] = NULL;
    }
    g_pd_pa = st.pd_pa;
    memcpy(g_pd_applied, st.pd_applied, sizeof(g_pd_applied));
    for (unsigned n = 0; n < st.ntables; n++) {
        static NcPagingTable t;
        memset(&t, 0, sizeof(t));
        nc_rec_get(r, &nc_rec_NcPagingTable, &t, v);
        if (t.pde >= 1024 || g_pt_applied[t.pde]) {
            return false;
        }
        g_pt_applied[t.pde] = malloc(sizeof(t.pte));
        if (!g_pt_applied[t.pde]) {
            return false;
        }
        memcpy(g_pt_applied[t.pde], t.pte, sizeof(t.pte));
    }
    /* A state from before the self-map was a device has a page of nothing
     * present there: it goes, for the window's reads. */
    NcKernel *k = nc_state_kernel();
    for (uint32_t va = SELFMAP_VA; va < SELFMAP_VA + SELFMAP_SIZE && !r->fail; va += NC_PAGE) {
        const uint32_t pa = nc_vm_phys(k->vm, va);
        if (pa != UINT32_MAX && !(g_pd_applied[va >> 22] & PTE_PRESENT)) {
            unmap(k, va, NC_PAGE);
            nc_vm_free_phys(k->vm, pa, NC_PAGE);
        }
    }
    return !r->fail;
}
