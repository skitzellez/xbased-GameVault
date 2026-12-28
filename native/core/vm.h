/*
 * xbased native core — guest memory.
 *
 * The guest's 4 GiB address space is a host reservation; guest VA x lives at
 * base + x, and the JIT reaches it through its guest memory base register.
 * Guest physical RAM is one memfd: mapped whole at 0x80000000 (the Xbox's
 * contiguous window) and page by page wherever the kernel maps it, so every
 * physical page has one set of bytes whatever address reaches it.
 */
#ifndef NATIVE_CORE_VM_H
#define NATIVE_CORE_VM_H

#include "native/core/nc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NC_RAM_RETAIL    (64u << 20)
#define NC_CONTIG_WINDOW 0x80000000u
#define NC_GPU_WINDOW    0xF0000000u /* NV2A BAR1: another view of RAM */
#define NC_GPU_APERTURE  (128u << 20) /* its size: 64 MiB of RAM shows twice */

typedef struct NcVm {
    uint8_t *base;         /* host address of guest VA 0 */
    uint8_t *reservation;  /* base minus the low guard */
    size_t reservation_len;
    int ram_fd;            /* guest physical RAM */
    uint32_t ram_size;
    uint8_t *ram;          /* host view of all of physical RAM (== base + 0x80000000) */
    uint8_t *page_used;    /* physical page allocator: one byte per page */
    uint32_t *pte;         /* per guest page: physical address | NC_PTE_VALID, or 0 */
    uint8_t *phys;         /* host view of physical RAM outside the guest space (never protected) */
    uint32_t *rmap;        /* per physical page: the user VA mapping it (besides the window), or 0 */
    uint8_t *wp;           /* per physical page: dirty tracking's (NC_WP_*); 0 not tracked */
    uint8_t *pin;          /* per physical page: NC_PIN_KNOWN | lock count (nc_vm_pin) */
    /* The hidden memory past RAM (nc_vm_shadow_open): its size, and the end
     * of the physical addresses devices and the HLE take (ram_size until it
     * is opened) */
    uint32_t shadow_base, shadow_size;
    uint32_t phys_end;
} NcVm;

/* The hidden memory's size past retail RAM: a contiguous block the console
 * would have found room for goes there when only the kernel pool's pages
 * stand in the way (mm.c contig_alloc); never seen otherwise. */
#define NC_SHADOW_SIZE (64u << 20)
/* ... at 192 MiB, its window at 0x8C000000: past what titles take for theirs.
 * RalliSport Challenge 2 frees a block inside [its small-block heap's base,
 * the base + its size in KiB shifted as bytes) as a heap block: 0x83FCB000 to
 * 0x8BFCB000, harmless on the console where nothing is past 0x84000000; at
 * 64 MiB its menu's hidden block was never freed and the next race ran out
 * of memory. */
#define NC_SHADOW_BASE (192u << 20)

/* ... and the same memory again at its address in 27 bits, 64 MiB (window
 * 0x84000000): no console has memory past 128 MiB, so the NV2A and titles
 * hold RAM's addresses in 27 bits. Hitman 2 tags its heap's pointers with
 * bit 27 (0x88000000 | the address's 27 bits) and takes the tag off before
 * it uses one: its 44 MiB heap in the hidden memory (USA Rev 2, booted by
 * its Play menu's relaunch with the menu's last frame kept) came back as
 * 0x840F0000, where nothing was, and its textures' addresses (D3D's Data)
 * are those 27 bits too. Every view of the hidden memory reaches it there
 * as well: the guest's and, on Linux, the host's (vm->phys) once opened, the
 * host's on Windows from the start (its views are made then). */
static inline uint32_t nc_vm_shadow_mirror(const NcVm *vm)
{
    return vm->shadow_base & (NC_GPU_APERTURE - 1);
}

/* All the physical memory backed: RAM, the hidden memory past it. */
static inline uint32_t nc_vm_backing(const NcVm *vm)
{
    return vm->shadow_size ? vm->shadow_base + vm->shadow_size : vm->ram_size;
}

/* page_used values: 1 used, NC_PAGE_POOL the kernel pool's (nc_vm_kpool),
 * NC_MARK_FIRST.. the pages a hidden block holds (its own and the RAM it
 * stands for), one value per block. A savestate keeps them (VM section). */
#define NC_PAGE_POOL  2u
#define NC_MARK_FIRST 0x10u
#define NC_MARK_LAST  0x2Fu

/* NcVm.wp: protected in every view, unwritten since; written since (a guest
 * store's fault opened only the view it came through: the others may still
 * be read-only, and a store through one opens that too, hle/dirty.c). */
#define NC_WP_CLEAN   1u
#define NC_WP_WRITTEN 2u

/* A page whose physical address went out (MmGetPhysicalAddress, a title's
 * own page tables) stays where it is until freed; locks count below it. */
#define NC_PIN_KNOWN 0x80u

/* Hosts whose pages may be larger than the guest's 4 KiB: aarch64's Linux,
 * Android and macOS (Windows' are 4 KiB there too). vm.c maps the guest's
 * pages in groups on them. */
#if defined(__aarch64__) && !defined(_WIN32)
#define NC_VM_GROUPS 1
#endif

#ifdef NC_VM_GROUPS
/* Host pages over 4 KiB: per guest page, the address of its view in the
 * contiguous window (where its RAM page is in a whole host page) while its
 * own host page isn't one block of RAM and it is open to loads and stores; 0
 * for the rest. NULL with 4 KiB host pages. Read by translated code
 * (cpu/a64 checked blocks). */
const uint32_t *nc_vm_grp_win(void);
/* that entry for guest address va (above 4 GiB: 0) */
uint32_t nc_vm_grp_win_at(uint64_t va);
#endif

#define NC_PTE_VALID 1u

bool nc_vm_init(NcVm *vm, uint32_t ram_size);
/* Windows: the guest's low 4 GiB held as early as the process can (a
 * game's, before SDL and its window: DLLs that hook every window load at
 * fixed low addresses, #321); nc_vm_init takes them over. Elsewhere: none.
 * Once for the process: what it holds stays held across runs. */
void nc_vm_reserve_early(void);
/* The run's end, the last of the core's parts (core.c nc_core_end): every
 * guest mapping and the host's views of RAM undone, the tables freed, the
 * hooks (nc_vm_write_hook, nc_vm_read_hook, nc_vm_free_hook,
 * nc_vm_short_hook, nc_vm_dma, nc_vm_grow_hooks) and nc_vm_why cleared.
 * The guest's address space stays reserved for the process (Windows: the
 * placeholders, as nc_vm_reserve_early or the first nc_vm_init made them;
 * elsewhere the low 4 GiB, or the 8 GiB placed elsewhere), so the next
 * nc_vm_init, of either size of RAM, maps into it again; its RAM reads as
 * zeros, as a fresh process's. Nothing may touch guest memory meanwhile:
 * the CPU destroyed, devices, kernel and HLE stopped. Safe on a vm whose
 * nc_vm_init failed part way. */
void nc_vm_end(NcVm *vm);

/* Why nc_vm_init failed, in words for the player (NULL: nothing to tell). */
extern const char *nc_vm_why;

/* Map guest VA [va, va+len) onto physical [pa, pa+len). Page-aligned. */
bool nc_vm_map(NcVm *vm, uint32_t va, uint32_t pa, uint32_t len);

/* Write-protects (ro) or unprotects every guest mapping of physical page pa. */
void nc_vm_protect_page(NcVm *vm, uint32_t pa, bool ro);
/* The same for n pages from pa: one mprotect per window, and one per run of
 * pages a guest VA range maps in order. */
void nc_vm_protect_pages(NcVm *vm, uint32_t pa, uint32_t n, bool ro);
/* n pages from pa without any guest access (on: every guest view PROT_NONE,
 * whatever write tracking does meanwhile), or back to what write tracking
 * wants (off). The host's view (vm->phys) keeps its access. */
void nc_vm_noaccess(NcVm *vm, uint32_t pa, uint32_t n, bool on);
bool nc_vm_noaccess_has(NcVm *vm, uint32_t pa);

/* Before host code writes guest memory through a system call (read/pread
 * into a guest buffer: a protected page fails the call instead of faulting):
 * the range becomes writable as a guest write would make it. */
extern void (*nc_vm_write_hook)(uint32_t va, uint32_t len);
static inline void nc_vm_will_write(uint32_t va, uint32_t len)
{
    if (nc_vm_write_hook && len) {
        nc_vm_write_hook(va, len);
    }
}

/* Before host code reads guest memory through a system call (write/pwrite
 * from a guest buffer): pages without access (nc_vm_noaccess) get what the
 * HLE puts there first, as a guest read's fault would, instead of failing
 * the call. */
extern void (*nc_vm_read_hook)(uint32_t va, uint32_t len);
/* Physical [pa, pa + len) freed (nc_vm_free_phys): what the HLE keeps over it
 * goes (its images' guards). */
extern void (*nc_vm_free_hook)(uint32_t pa, uint32_t len);
/* No page of RAM is free: pages the console doesn't spend (the ones over
 * the threads' stack tops, kernel/ps.c) go back, at least want bytes if
 * there are; what was freed (0: none). */
extern uint32_t (*nc_vm_short_hook)(NcVm *vm, uint32_t want);
static inline void nc_vm_will_read(uint32_t va, uint32_t len)
{
    if (nc_vm_read_hook && len) {
        nc_vm_read_hook(va, len);
    }
}

/* A device write to physical [pa, pa + len) that another thread makes
 * later through the RAM view (an overlapped file read): fence, on the guest's
 * CPU before, the value the GPU must reach first (0: none); wait, on the
 * writing thread, for it; wrote, on the guest's CPU after, the write
 * reported (the tracking's dirty pages). Unset: none of it. */
typedef struct NcVmDma {
    uint64_t (*fence)(uint32_t pa, uint32_t len);
    void (*wait)(uint64_t value);
    void (*wrote)(uint32_t pa, uint32_t len);
} NcVmDma;
extern NcVmDma nc_vm_dma;

/* Back guest VA [va, va+len) with nothing again (accesses fault). */
bool nc_vm_unmap(NcVm *vm, uint32_t va, uint32_t len);

/* The title's own protection of its pages (below the contiguous window):
 * ro, a store to one of [va, va+len)'s mapped pages faults to the title, as
 * a PAGE_READONLY page's does on the Xbox; off again, they are what write
 * tracking wants. The other views of the pages keep their access, the
 * host's (vm->phys) as well. Unmapping a page ends it. */
void nc_vm_guest_ro(NcVm *vm, uint32_t va, uint32_t len, bool ro);
bool nc_vm_guest_ro_has(const NcVm *vm, uint32_t va);

/* Physical address behind a guest VA, or UINT32_MAX if unmapped. */
static inline uint32_t nc_vm_phys(const NcVm *vm, uint32_t va)
{
    uint32_t e = vm->pte[va / NC_PAGE];
    return e & NC_PTE_VALID ? (e & ~(NC_PAGE - 1)) | (va & (NC_PAGE - 1)) : UINT32_MAX;
}

/* Allocate len bytes of contiguous physical pages inside [lo, hi), lowest
 * first. Returns the physical address or UINT32_MAX. */
/* The top of RAM virtual memory leaves until nothing else is free: the
 * GPU's instance memory (MmClaimGpuInstanceMemory) is taken from there. */
#define NC_TOP_RESERVE 0x100000u

uint32_t nc_vm_alloc_phys(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi);

/* Same, with an alignment (power of two, at least a page) and optionally the
 * highest fitting address first. */
uint32_t nc_vm_alloc_phys_ex(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align,
                             bool top_down);

/* The kernel's own blocks of more than a page: the highest window that holds
 * them, below NC_TOP_RESERVE if they can. */
uint32_t nc_vm_alloc_phys_high(NcVm *vm, uint32_t len);
/* A kernel block that is freed again (a large pool block): the smallest free
 * run that holds it, below the top reserve if it can, else as
 * nc_vm_alloc_phys_high (virtual pages moved). UINT32_MAX: no room. */
uint32_t nc_vm_alloc_phys_block(NcVm *vm, uint32_t len);

/* The used pages of [pa, pa + len) are the kernel pool's (freed, they are no one's). */
void nc_vm_kpool(NcVm *vm, uint32_t pa, uint32_t len);

/* The hidden memory reachable (its views mapped, phys_end past it, the
 * grow hooks told): once, at its first block or a state that has it. */
bool nc_vm_shadow_open(NcVm *vm);
extern void (*nc_vm_grow_hooks[4])(uint32_t phys_end);

/* For a block no window of RAM holds: the window in [lo, hi) (hi 0: all of
 * RAM) whose used pages can all move or are the kernel pool's, with free
 * pages enough to stand for the block; its free pages, then the lowest
 * others, marked `mark` for the block's size less the pool's pages in it.
 * The window's start, or UINT32_MAX (nothing marked). */
uint32_t nc_vm_hold_for_pool(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint8_t mark,
                             uint32_t *pool_pages);
/* A block of the hidden memory, its pages marked `mark`; UINT32_MAX if none fits. */
uint32_t nc_vm_shadow_alloc(NcVm *vm, uint32_t len, uint32_t align, uint8_t mark);
/* Every page marked `mark` free again (a hidden block's and the RAM held for it). */
void nc_vm_release_mark(NcVm *vm, uint8_t mark);
/* A mark no page has (0: all taken). */
uint8_t nc_vm_free_mark(const NcVm *vm);

void nc_vm_free_phys(NcVm *vm, uint32_t pa, uint32_t len);

/* Pins the page at pa: known (its address went out) or one more lock
 * (lock > 0) or one less (lock < 0). A pinned page is never relocated. */
void nc_vm_pin(NcVm *vm, uint32_t pa, bool known, int lock);

/* A page about to be locked (MmLockUnlockBufferPages) that compaction could
 * still move (vm.c movable: its address never went out, no lock on it) goes
 * to the lowest free page below it first, where the console has the title's
 * image (its kernel loads it at the bottom of RAM) and where it stands in no
 * window of the free memory above. Left where it was, among the virtual pages
 * packed high, it splits every window over them for as long as it is locked:
 * ESPN NFL 2K5 sizes its memory by asking for less and less while its USB
 * driver locks a transfer buffer in its image, got 1.2 MiB less than the
 * console gives, and its last match heap came out empty (#708). Its physical
 * address (the same one when it can't move). */
uint32_t nc_vm_settle_low(NcVm *vm, uint32_t pa);

/* Contiguous physical pages when no free run holds them, as the Xbox
 * kernel's MmAllocateContiguousMemory relocates busy pages: the highest
 * window in [lo, hi) whose used pages can all move (virtual pages mapped
 * at one VA, not pinned) gets them moved to free pages elsewhere and is
 * returned. *moved: pages relocated. UINT32_MAX if no window can be freed. */
uint32_t nc_vm_alloc_phys_compact(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *moved);
/* The same with pages only known moved too (their address went out,
 * MmGetPhysicalAddress, no lock on them): the console's kernel pins neither,
 * and with them in the way the allocation fails, a crash for the title.
 * The last resort, when nothing else gives the window (mm.c contig_alloc,
 * after the file reads and writes in flight complete): Project Gotham
 * Racing's 22.6 MiB as a New York race loads, 42.9 MiB free, pages of its
 * buffers whose addresses it asked for strewn over the 40 MiB at the bottom
 * of RAM (#239). They stay known. */
uint32_t nc_vm_alloc_phys_compact_known(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align,
                                        uint32_t *moved);

/* Contiguous physical pages as the Xbox kernel places them: the highest
 * window in [lo, hi) whose pages are free or can move, the ones that can
 * moved to the highest free pages outside it. *moved: pages relocated.
 * UINT32_MAX if no such window, or nowhere to move its pages. */
uint32_t nc_vm_alloc_phys_top(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *moved);

/* Mark physical [pa, pa+len) as in use (fixed layouts such as the kernel's). */
bool nc_vm_claim_phys(NcVm *vm, uint32_t pa, uint32_t len);

/* Allocate physical pages and map them at va. */
bool nc_vm_alloc_at(NcVm *vm, uint32_t va, uint32_t len, uint32_t *pa_out);
/* Physical RAM not in use (bytes). */
uint32_t nc_vm_free_bytes(const NcVm *vm);

#ifdef NC_VM_GROUPS
/* Hosts whose pages are larger than the guest's (vm.c): guest pages per host
 * page (1 on 4 KiB hosts), and the layer's own calls. */
extern unsigned g_nc_grp;
extern uint64_t g_nc_grp_misfit;
uint32_t nc_vm_alloc_phys_va(NcVm *vm, uint32_t va, uint32_t len, uint32_t *piece);
bool nc_vm_grp_allows(const NcVm *vm, uint32_t va, bool write);
bool nc_vm_grp_neighbour(const NcVm *vm, uint32_t va, bool write, uint32_t *at);
void nc_vm_grp_open(NcVm *vm, uint32_t va);
void nc_vm_grp_stored(NcVm *vm, uint32_t va, void (*beside)(uint32_t pa, uint32_t n));
void nc_vm_grp_why(NcVm *vm, uint32_t va, char *out);
void nc_vm_grp_loaded(NcVm *vm);
void nc_vm_grp_retry(NcVm *vm);
void nc_vm_grp_save_used(const NcVm *vm, uint8_t *out, uint32_t pages);
#endif
/* The free physical runs of 64 KiB or more (pa+size), their count and the
 * largest, as text (out-of-memory reports). */
void nc_vm_free_runs(const NcVm *vm, char *buf, size_t len);

static inline void *nc_vm_host(const NcVm *vm, uint32_t va)
{
    return vm->base + va;
}

static inline uint32_t nc_vm_rd32(const NcVm *vm, uint32_t va)
{
    return nc_rd32(vm->base + va);
}

static inline void nc_vm_wr32(NcVm *vm, uint32_t va, uint32_t v)
{
    nc_wr32(vm->base + va, v);
}

/* Guest VA of a host pointer inside the reservation, or UINT64_MAX. */
static inline uint64_t nc_vm_guest_of(const NcVm *vm, const void *host)
{
    uintptr_t h = (uintptr_t)host, b = (uintptr_t)vm->base;
    return h >= b && h - b < (1ull << 32) ? (uint64_t)(h - b) : UINT64_MAX;
}

/* Guest VA of a host pointer in a guard around the window, or UINT64_MAX:
 * translated code added a displacement to a register past the 32-bit wrap
 * (0xFFFFFFC4 + 0x60), and the guest's access is to the wrapped address. */
static inline uint64_t nc_vm_guest_of_wrapped(const NcVm *vm, const void *host)
{
    uintptr_t h = (uintptr_t)host, r = (uintptr_t)vm->reservation, b = (uintptr_t)vm->base;
    if (h < r || h - r >= vm->reservation_len || nc_vm_guest_of(vm, host) != UINT64_MAX) {
        return UINT64_MAX;
    }
    return (uint32_t)(h - b);
}

#ifdef __cplusplus
}
#endif

#endif
