/*
 * xbased native core — guest memory.
 */
#include <stdio.h>
#include "native/core/vm.h"

#include <dlfcn.h>

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>
#ifndef _WIN32
#include <sys/syscall.h>
#endif
#include <unistd.h>

static uint8_t *g_na;   /* per physical page: no guest access (nc_vm_noaccess), made on first use */
static uint8_t *g_ro;   /* per user page (below the contiguous window): read-only (nc_vm_guest_ro), made on first use */
/* A page's tracking flag and its views' protection change together, one
 * thread at a time (nc_vm_protect_pages, nc_vm_noaccess, nc_vm_guest_ro).
 * Each keeps the flag and the protection in an order a fault can follow,
 * but two at once crossed: the render thread protecting a page again (flag
 * clean, views read-only) while another thread opened it (views writable,
 * flag cleared) left it read-only and cleared, a page nobody tracked whose
 * views no store could get through. The guest's next store there faulted
 * over and over and the title stopped: NBA Street V3 as a Quick Game
 * began, now and then (#724). */
static pthread_mutex_t g_prot_mu = PTHREAD_MUTEX_INITIALIZER;

static bool guest_ro(uint32_t va)
{
    return g_ro && va < NC_CONTIG_WINDOW && __atomic_load_n(&g_ro[va / NC_PAGE], __ATOMIC_ACQUIRE);
}

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1u
#endif

#define NC_GUARD (64u * 1024u)

#ifdef _WIN32
/* core/vm_win.cpp: the host side on Windows (the guest at address 0) */
bool nc_vmos_init(NcVm *vm, uint32_t backing, uint32_t mirror, uint32_t shadow_base, uint32_t shadow_size);
void nc_vmos_reserve_early(void);
bool nc_vmos_map(NcVm *vm, uint32_t va, uint32_t pa, uint32_t len);
bool nc_vmos_unmap(NcVm *vm, uint32_t va, uint32_t len);
void nc_vmos_protect(NcVm *vm, uint32_t va, uint32_t len, int prot);
#else
static int memfd(const char *name)
{
    return (int)syscall(__NR_memfd_create, name, MFD_CLOEXEC);
}
#endif

/* prot over the guest's [va, va + len) */
static void guest_protect(NcVm *vm, uint32_t va, size_t len, int prot)
{
#ifdef _WIN32
    nc_vmos_protect(vm, va, (uint32_t)len, prot);
#else
    mprotect(vm->base + va, len, prot);
#endif
}

const char *nc_vm_why;

void nc_vm_reserve_early(void)
{
#ifdef _WIN32
    nc_vmos_reserve_early();
#endif
}

bool nc_vm_init(NcVm *vm, uint32_t ram_size)
{
    memset(vm, 0, sizeof(*vm));
    vm->ram_fd = -1;
    /* the hidden memory past retail RAM, backed from the start and reached
     * only once opened (nc_vm_shadow_open) */
    const uint32_t shadow = ram_size == NC_RAM_RETAIL ? NC_SHADOW_SIZE : 0;
    const uint32_t backing = shadow ? NC_SHADOW_BASE + shadow : ram_size;
#ifdef _WIN32
    /* (the host's view of the hidden memory's 27 bits made with the rest:
     * nc_vm_shadow_mirror) */
    if (!nc_vmos_init(vm, backing, shadow ? NC_SHADOW_BASE & (NC_GPU_APERTURE - 1) : 0, shadow ? NC_SHADOW_BASE : 0,
                      shadow)) {
        return false;
    }
    vm->ram_size = ram_size;
#else
    /* x86-64 (the translator runs guest code at its own addresses): the
     * guest's 4 GiB at host address 0, from 0x10000 (the kernel keeps the
     * first 64 KiB, mmap_min_addr; no title maps there). A PIE executable
     * and its libraries live far above. */
    vm->reservation_len = (1ull << 32) - 0x10000;
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
    void *r = mmap((void *)0x10000, vm->reservation_len, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (r != (void *)0x10000) {
        nc_log("xbased-native", "vm: the low 4 GiB aren't free for the guest (%s)",
               r == MAP_FAILED ? strerror(errno) : "placed elsewhere");
        if (r != MAP_FAILED) {
            munmap(r, vm->reservation_len);
        }
        return false;
    }
    vm->reservation = r;
    vm->base = NULL;
    /* The 4 GiB above the guest's stay empty too, if they are free. Host
     * code reaches guest memory as address + length, both the guest's (a
     * kernel call's buffer and its size): at most 4 GiB past the guest's
     * last byte. Nothing of the process may be there to be read or written
     * that way: reserved, such an access faults and is reported as the
     * title's. */
    void *const above = (void *)(1ull << 32);
    void *g = mmap(above, 1ull << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
                   -1, 0);
    if (g != above) {
        if (g != MAP_FAILED) {
            munmap(g, 1ull << 32);
        }
        nc_log("xbased-native", "vm: the 4 GiB above the guest's aren't free to keep empty");
    }

    /* Guest RAM: a memfd, mapped at every address the guest sees it */
    vm->ram_fd = memfd("xbased-ram");
    if (vm->ram_fd < 0 || ftruncate(vm->ram_fd, backing) != 0) {
        nc_log("xbased-native", "vm: guest RAM memfd failed: %s", strerror(errno));
        return false;
    }
    vm->ram_size = ram_size;
#endif
    vm->shadow_base = shadow ? NC_SHADOW_BASE : 0;
    vm->shadow_size = shadow;
    vm->phys_end = ram_size;
    vm->page_used = calloc(backing / NC_PAGE, 1);
    vm->pte = calloc((1ull << 32) / NC_PAGE, sizeof(uint32_t));
    vm->rmap = calloc(backing / NC_PAGE, sizeof(uint32_t));
    vm->wp = calloc(backing / NC_PAGE, 1);
    vm->pin = calloc(backing / NC_PAGE, 1);
    if (!vm->page_used || !vm->pte || !vm->rmap || !vm->wp || !vm->pin) {
        return false;
    }

#ifndef _WIN32
    /* Host code's own view of RAM, outside the guest's address space: never
     * write-protected (dirty tracking applies to guest accesses). */
    void *phys = mmap(NULL, backing, PROT_READ | PROT_WRITE, MAP_SHARED, vm->ram_fd, 0);
    if (phys == MAP_FAILED) {
        nc_log("xbased-native", "vm: RAM view failed: %s", strerror(errno));
        return false;
    }
    vm->phys = phys;
#endif

    /* The contiguous window: VA 0x80000000 + pa for all of RAM. And the
     * NV2A's BAR1 aperture at 0xF0000000, another view of RAM, where D3D's
     * tiled locks point (D3DLOCK_TILED). The aperture is 128 MiB: on a
     * 64 MiB console its upper half is the same RAM again. Hydro Thunder
     * (Midway Arcade Treasures 3) samples its locked back buffer well past
     * the lock, into it, and faulted there on its first frame. */
    if (!nc_vm_map(vm, NC_CONTIG_WINDOW, 0, ram_size) || !nc_vm_map(vm, NC_GPU_WINDOW, 0, ram_size) ||
        (ram_size < NC_GPU_APERTURE && !nc_vm_map(vm, NC_GPU_WINDOW + ram_size, 0, ram_size))) {
        return false;
    }
    vm->ram = vm->base + NC_CONTIG_WINDOW;

    /* Physical memory below the kernel image (0x10000) is never handed out,
     * as on the Xbox: devices whose DMA pointers the title hasn't set yet
     * (the APU's notifiers and FE writes, for one) write near address 0. */
    nc_vm_claim_phys(vm, 0, 0x10000);
    nc_log("xbased-native", "vm: guest base %p, RAM %u MiB", (void *)vm->base, ram_size >> 20);
    return true;
}

/* Guest [va, va + len) onto the backing at `at`, its pages physical
 * [pa, pa + len): the same but for the hidden memory's 27-bit view, whose
 * pages are their own addresses over the hidden memory's (nc_vm_shadow_mirror). */
static bool map_at(NcVm *vm, uint32_t va, uint32_t pa, uint32_t at, uint32_t len)
{
    if ((va | pa | at | len) & (NC_PAGE - 1) || (uint64_t)pa + len > nc_vm_backing(vm) ||
        (uint64_t)at + len > nc_vm_backing(vm) || (uint64_t)va + len > (1ull << 32)) {
        nc_log("xbased-native", "vm: bad map va=%08x pa=%08x len=%x", va, pa, len);
        return false;
    }
#ifdef _WIN32
    if (!nc_vmos_map(vm, va, at, len)) {
        return false;
    }
#else
    void *want = vm->base + va;
    void *m = mmap(want, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, vm->ram_fd, at);
    if (m != want) {
        nc_log("xbased-native", "vm: map va=%08x pa=%08x len=%x failed: %s", va, pa, len,
               strerror(errno));
        return false;
    }
#endif
    /* the views of RAM (contiguous, GPU) and of the hidden memory (contiguous, twice) */
    const bool window = va == NC_CONTIG_WINDOW || va == NC_GPU_WINDOW || va == NC_GPU_WINDOW + vm->ram_size ||
                        (vm->shadow_size && (va == NC_CONTIG_WINDOW + vm->shadow_base ||
                                             va == NC_CONTIG_WINDOW + nc_vm_shadow_mirror(vm)));
    for (uint32_t off = 0; off < len; off += NC_PAGE) {
        const uint32_t page = (pa + off) / NC_PAGE;
        vm->pte[(va + off) / NC_PAGE] = (pa + off) | NC_PTE_VALID;
        if (!window) {
            /* A page at a second address: two allocations sharing it corrupt each other. */
            const uint32_t prev = vm->rmap[page];
            if (prev && prev != va + off && vm->pte[prev / NC_PAGE] == ((pa + off) | NC_PTE_VALID)) {
                static unsigned s_warned;
                if (s_warned++ < 16) {
                    nc_log("xbased-native", "vm: pa %08x mapped at %08x is mapped again at %08x", pa + off, prev,
                           va + off);
                }
            }
            vm->rmap[page] = va + off;
        }
        if (g_na && g_na[page]) {
            mprotect(vm->base + va + off, NC_PAGE, PROT_NONE); /* still no access (nc_vm_noaccess) */
        } else if (vm->wp[page] == NC_WP_CLEAN || guest_ro(va + off)) {
            mprotect(vm->base + va + off, NC_PAGE, PROT_READ); /* still tracked, or the title's read-only */
        }
    }
    return true;
}

bool nc_vm_map(NcVm *vm, uint32_t va, uint32_t pa, uint32_t len)
{
    return map_at(vm, va, pa, pa, len);
}

/* What tracking wants of guest [va, va + len)'s pages again, page by page
 * (a view mapped again: Windows splits them so, vm_win.cpp). */
void nc_vm_reprotect(NcVm *vm, uint32_t va, uint32_t len)
{
    for (uint32_t off = 0; off < len; off += NC_PAGE) {
        const uint32_t e = vm->pte[(va + off) / NC_PAGE];
        if (!(e & NC_PTE_VALID)) {
            continue;
        }
        const uint32_t page = e / NC_PAGE;
        if (g_na && g_na[page]) {
            mprotect(vm->base + va + off, NC_PAGE, PROT_NONE);
        } else if (vm->wp[page] == NC_WP_CLEAN || guest_ro(va + off)) {
            mprotect(vm->base + va + off, NC_PAGE, PROT_READ);
        }
    }
}

void (*nc_vm_write_hook)(uint32_t va, uint32_t len);
void (*nc_vm_read_hook)(uint32_t va, uint32_t len);
void (*nc_vm_free_hook)(uint32_t pa, uint32_t len);
uint32_t (*nc_vm_short_hook)(NcVm *vm, uint32_t want);
NcVmDma nc_vm_dma;

/* Pages [page, page + n)'s guest views (the contiguous and GPU windows, the
 * user mappings in rmap as runs of consecutive VAs): prot. */

static void prot_views(NcVm *vm, uint32_t page, uint32_t n, int prot)
{
    guest_protect(vm, NC_CONTIG_WINDOW + page * NC_PAGE, (size_t)n * NC_PAGE, prot);
    if (page < vm->ram_size / NC_PAGE) {    /* (the hidden memory has no GPU view) */
        guest_protect(vm, NC_GPU_WINDOW + page * NC_PAGE, (size_t)n * NC_PAGE, prot);
        if (vm->ram_size < NC_GPU_APERTURE) {   /* and the aperture's second view of it */
            guest_protect(vm, NC_GPU_WINDOW + vm->ram_size + page * NC_PAGE, (size_t)n * NC_PAGE, prot);
        }
    }
    uint32_t run_va = 0, run_n = 0;
    for (uint32_t i = 0; i <= n; i++) {
        uint32_t va = 0;
        if (i < n) {
            va = vm->rmap[page + i];
            if (va && nc_vm_phys(vm, va) != (page + i) * NC_PAGE) {
                va = 0;
            }
            if (va && (prot & PROT_WRITE) && guest_ro(va)) {
                guest_protect(vm, va, NC_PAGE, PROT_READ); /* the title's read-only page stays so */
                va = 0;
            }
        }
        if (run_n && va == run_va + run_n * NC_PAGE) {
            run_n++;
            continue;
        }
        if (run_n) {
            guest_protect(vm, run_va, (size_t)run_n * NC_PAGE, prot);
        }
        run_va = va;
        run_n = va ? 1 : 0;
    }
}

static void protect_pages(NcVm *vm, uint32_t pa, uint32_t n, bool ro)
{
    const uint32_t page = pa / NC_PAGE;
    const int prot = ro ? PROT_READ : PROT_READ | PROT_WRITE;
    /* The flag is set before the pages are protected and cleared after
     * they're writable again: a guest store that faults on another thread
     * meanwhile always finds its page marked (dirty.c takes the fault as a
     * tracking one), never protected and unmarked. */
    if (ro) {
        for (uint32_t i = 0; i < n; i++) {
            __atomic_store_n(&vm->wp[page + i], NC_WP_CLEAN, __ATOMIC_RELEASE);
        }
    }
    /* pages without access stay so (nc_vm_noaccess): only the runs between
     * them change, none opened even for a moment (a guest store there
     * would go untracked); one closed meanwhile is closed again after */
    for (uint32_t i = 0; i < n;) {
        if (g_na && __atomic_load_n(&g_na[page + i], __ATOMIC_ACQUIRE)) {
            i++;
            continue;
        }
        uint32_t k = 1;
        while (i + k < n && !(g_na && __atomic_load_n(&g_na[page + i + k], __ATOMIC_ACQUIRE))) {
            k++;
        }
        prot_views(vm, page + i, k, prot);
        for (uint32_t j = i; g_na && j < i + k; j++) {
            if (__atomic_load_n(&g_na[page + j], __ATOMIC_ACQUIRE)) {
                prot_views(vm, page + j, 1, PROT_NONE);
            }
        }
        i += k;
    }
    if (!ro) {
        for (uint32_t i = 0; i < n; i++) {
            __atomic_store_n(&vm->wp[page + i], 0, __ATOMIC_RELEASE);
        }
    }
}

void nc_vm_protect_pages(NcVm *vm, uint32_t pa, uint32_t n, bool ro)
{
    if (!n) {
        return;
    }
    pthread_mutex_lock(&g_prot_mu);
    protect_pages(vm, pa, n, ro);
    pthread_mutex_unlock(&g_prot_mu);
}

static void noaccess(NcVm *vm, uint32_t pa, uint32_t n, bool on)
{
    const uint32_t page = pa / NC_PAGE;
    if (!n || (uint64_t)page + n > vm->phys_end / NC_PAGE) {
        return;
    }
    if (!g_na) {
        if (!on) {
            return;
        }
        uint8_t *na = calloc(nc_vm_backing(vm) / NC_PAGE, 1);
        uint8_t *none = NULL;
        if (!na || !__atomic_compare_exchange_n(&g_na, &none, na, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            free(na);
        }
    }
    if (on) {
        /* marked first: a fault meanwhile finds its page marked */
        for (uint32_t i = 0; i < n; i++) {
            __atomic_store_n(&g_na[page + i], 1, __ATOMIC_RELEASE);
        }
        prot_views(vm, page, n, PROT_NONE);
        return;
    }
    /* back to what write tracking wants, in runs of the same */
    for (uint32_t i = 0; i < n;) {
        const uint8_t wp = __atomic_load_n(&vm->wp[page + i], __ATOMIC_ACQUIRE);
        uint32_t k = 1;
        while (i + k < n && __atomic_load_n(&vm->wp[page + i + k], __ATOMIC_ACQUIRE) == wp) {
            k++;
        }
        prot_views(vm, page + i, k, wp == NC_WP_CLEAN ? PROT_READ : PROT_READ | PROT_WRITE);
        i += k;
    }
    for (uint32_t i = 0; i < n; i++) {
        __atomic_store_n(&g_na[page + i], 0, __ATOMIC_RELEASE);
    }
}

void nc_vm_noaccess(NcVm *vm, uint32_t pa, uint32_t n, bool on)
{
    pthread_mutex_lock(&g_prot_mu);
    noaccess(vm, pa, n, on);
    pthread_mutex_unlock(&g_prot_mu);
}

bool nc_vm_noaccess_has(NcVm *vm, uint32_t pa)
{
    return g_na && pa < vm->phys_end && __atomic_load_n(&g_na[pa / NC_PAGE], __ATOMIC_ACQUIRE);
}

void nc_vm_protect_page(NcVm *vm, uint32_t pa, bool ro)
{
    nc_vm_protect_pages(vm, pa & ~(NC_PAGE - 1), 1, ro);
}

bool nc_vm_unmap(NcVm *vm, uint32_t va, uint32_t len)
{
    if ((uint64_t)va + len > (1ull << 32)) {
        /* past the guest's end: host memory, which the mapping below would
         * replace (a range from a damaged state) */
        nc_log("xbased-native", "vm: bad unmap va=%08x len=%x", va, len);
        return false;
    }
#ifdef _WIN32
    if (!nc_vmos_unmap(vm, va, len)) {
        return false;
    }
#else
    void *want = vm->base + va;
    if (mmap(want, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1,
             0) != want) {
        return false;
    }
#endif
    for (uint32_t off = 0; off < len; off += NC_PAGE) {
        const uint32_t e = vm->pte[(va + off) / NC_PAGE];
        if ((e & NC_PTE_VALID) && vm->rmap[e / NC_PAGE] == va + off) {
            vm->rmap[e / NC_PAGE] = 0;
        }
        vm->pte[(va + off) / NC_PAGE] = 0;
        if (guest_ro(va + off)) {
            __atomic_store_n(&g_ro[(va + off) / NC_PAGE], 0, __ATOMIC_RELEASE);
        }
    }
    return true;
}

static void guest_ro_set(NcVm *vm, uint32_t va, uint32_t len, bool ro)
{
    va &= ~(NC_PAGE - 1);
    const uint64_t end = (uint64_t)va + len < NC_CONTIG_WINDOW ? (uint64_t)va + len : NC_CONTIG_WINDOW;
    if (!g_ro) {
        if (!ro) {
            return;
        }
        uint8_t *m = calloc(NC_CONTIG_WINDOW / NC_PAGE, 1);
        uint8_t *none = NULL;
        if (!m || !__atomic_compare_exchange_n(&g_ro, &none, m, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            free(m);
        }
        if (!g_ro) {
            return;
        }
    }
    /* Runs of mapped pages whose protection changes: marked before they are
     * protected, unmarked once they are what write tracking wants again (a
     * tracked page stays read-only for its own faults). */
    for (uint64_t p = va; p < end;) {
        const uint32_t e = vm->pte[p / NC_PAGE];
        if (!(e & NC_PTE_VALID) || guest_ro((uint32_t)p) == ro) {
            p += NC_PAGE;
            continue;
        }
        const uint32_t page = e / NC_PAGE;
        const int want = g_na && g_na[page] ? PROT_NONE
                       : ro || vm->wp[page] == NC_WP_CLEAN ? PROT_READ : PROT_READ | PROT_WRITE;
        uint64_t q = p + NC_PAGE;
        while (q < end) {
            const uint32_t e2 = vm->pte[q / NC_PAGE];
            const uint32_t page2 = e2 / NC_PAGE;
            if (!(e2 & NC_PTE_VALID) || guest_ro((uint32_t)q) == ro ||
                (g_na && g_na[page2] ? PROT_NONE
                 : ro || vm->wp[page2] == NC_WP_CLEAN ? PROT_READ : PROT_READ | PROT_WRITE) != want) {
                break;
            }
            q += NC_PAGE;
        }
        if (ro) {
            for (uint64_t r = p; r < q; r += NC_PAGE) {
                __atomic_store_n(&g_ro[r / NC_PAGE], 1, __ATOMIC_RELEASE);
            }
        }
        guest_protect(vm, (uint32_t)p, (size_t)(q - p), want);
        if (!ro) {
            for (uint64_t r = p; r < q; r += NC_PAGE) {
                __atomic_store_n(&g_ro[r / NC_PAGE], 0, __ATOMIC_RELEASE);
            }
        }
        p = q;
    }
}

void nc_vm_guest_ro(NcVm *vm, uint32_t va, uint32_t len, bool ro)
{
    pthread_mutex_lock(&g_prot_mu);
    guest_ro_set(vm, va, len, ro);
    pthread_mutex_unlock(&g_prot_mu);
}

bool nc_vm_guest_ro_has(const NcVm *vm, uint32_t va)
{
    (void)vm;
    return guest_ro(va);
}

/* A page an address still maps, handed out again: its owner and the new one
 * both write it (the new one zeroes it, mostly). Logged, the first 16, with
 * the caller as an offset in this library (llvm-addr2line). That address
 * isn't the new block's, so the page stays put until it is freed (pinned):
 * as the page's own VA it made the page look movable, and moving it took the
 * page from under a block reached through the contiguous window. Hitman 2
 * maps all of RAM again at 0x88000000 through its page tables; DSOUND's
 * region list (a pool block) went to a 0x65000 block made after it, which
 * zeroed it (a fault in IDirectSoundBuffer_SetBufferData at its menu). */
static void check_unmapped(NcVm *vm, uint32_t p, uint32_t pages, void *ra)
{
    static unsigned warned;
    for (uint32_t i = 0; i < pages; i++) {
        const uint32_t va = vm->rmap[p + i];
        if (va && vm->pte[va / NC_PAGE] == (((p + i) * NC_PAGE) | NC_PTE_VALID)) {
            vm->pin[p + i] |= NC_PIN_KNOWN;
            if (warned < 16) {
                warned++;
                Dl_info di;
                const uintptr_t base = dladdr((void *)check_unmapped, &di) ? (uintptr_t)di.dli_fbase : 0;
                nc_log("xbased-native", "vm: allocated pa %08x (of %u pages) while %08x still maps it, from +%lx",
                       (p + i) * NC_PAGE, pages, va, (unsigned long)((uintptr_t)ra - base));
            }
        }
    }
}

uint32_t nc_vm_alloc_phys_ex(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align,
                             bool top_down)
{
    if (len > vm->ram_size) {
        /* more than there is; and past 0xFFFFF000 the rounding up to pages
         * wrapped to none, which every window "held": a title asking for
         * 4 GiB (a size of -1) was given an address */
        return UINT32_MAX;
    }
    const uint32_t pages = nc_align_up(len ? len : 1, NC_PAGE) / NC_PAGE;
    const uint32_t step = (align > NC_PAGE ? align : NC_PAGE) / NC_PAGE;
    const uint32_t first = nc_align_up(lo, step * NC_PAGE) / NC_PAGE;
    const uint32_t last = (hi && hi < vm->ram_size ? hi : vm->ram_size) / NC_PAGE;
    if (last < pages || first > last - pages) {
        return UINT32_MAX;
    }
    const uint32_t top = (last - pages) / step * step;
    /* A window [p, p + pages) that meets a used page u fails, and so does
     * every other window over u: the next candidate is the first past u
     * (bottom-up) or the last that ends at u (top-down), not the next step.
     * Stepping one alignment at a time rescanned the run for every start:
     * The Warriors sizes its heap with ~2000 requests larger than the free
     * run, ~13 ms each that way. */
    uint32_t p = top_down ? top : first;
    for (;;) {
        if (p < first || p > top) {
            return UINT32_MAX;
        }
        uint32_t run = 0;
        while (run < pages && !vm->page_used[p + run]) {
            run++;
        }
        if (run == pages) {
            check_unmapped(vm, p, pages, __builtin_return_address(0));
            memset(vm->page_used + p, 1, pages);
            return p * NC_PAGE;
        }
        const uint32_t u = p + run;     /* the used page */
        if (top_down) {
            if (u < pages) {
                return UINT32_MAX;
            }
            const uint32_t q = (u - pages) / step * step;
            if (q >= p) {               /* (can't happen: u < p + pages) */
                return UINT32_MAX;
            }
            p = q;
        } else {
            p = (u + 1 + step - 1) / step * step;
        }
    }
}

static uint32_t free_pages(const NcVm *vm);

void nc_vm_free_phys(NcVm *vm, uint32_t pa, uint32_t len)
{
    const uint32_t pages = nc_align_up(len, NC_PAGE) / NC_PAGE;
    if ((uint64_t)pa + (uint64_t)pages * NC_PAGE <= vm->phys_end) {
        for (uint32_t p = pa / NC_PAGE; p < pa / NC_PAGE + pages; p++) {
            /* A page freed while an address still maps it is handed out twice. */
            const uint32_t va = vm->rmap[p];
            if (va && vm->pte[va / NC_PAGE] == ((p * NC_PAGE) | NC_PTE_VALID)) {
                static unsigned s_warned;
                if (s_warned++ < 16) {
                    nc_log("xbased-native", "vm: pa %08x freed while %08x still maps it", p * NC_PAGE, va);
                }
            }
        }
        memset(vm->page_used + pa / NC_PAGE, 0, pages);
        memset(vm->pin + pa / NC_PAGE, 0, pages);
        if (nc_vm_free_hook) {
            nc_vm_free_hook(pa, pages * NC_PAGE);
        }
    }
}

void nc_vm_pin(NcVm *vm, uint32_t pa, bool known, int lock)
{
    if (pa >= vm->ram_size) {
        return;
    }
    uint8_t *p = &vm->pin[pa / NC_PAGE];
    const unsigned count = *p & 0x7Fu;
    if (lock > 0 && count < 0x7F) {
        *p = (uint8_t)((*p & NC_PIN_KNOWN) | (count + 1));
    } else if (lock < 0 && count) {
        *p = (uint8_t)((*p & NC_PIN_KNOWN) | (count - 1));
    }
    if (known) {
        *p |= NC_PIN_KNOWN;
    }
}

/* A used page that can move: mapped at exactly the one VA its reverse map
 * names, not pinned, with guest access (without it, its RAM is older than
 * what the HLE puts there at the next access: nc_vm_noaccess). Tracked
 * pages move too (relocate). */
static bool movable(const NcVm *vm, uint32_t p)
{
    const uint32_t va = vm->rmap[p];
    return va && !vm->pin[p] && !(g_na && g_na[p]) && vm->pte[va / NC_PAGE] == ((p * NC_PAGE) | NC_PTE_VALID);
}

/* A free page a moved one can go to: one without guest access may still get
 * what the HLE owes it. */
static bool takes_move(const NcVm *vm, uint32_t p)
{
    return !vm->page_used[p] && !(g_na && g_na[p]);
}

/* Movable page q's contents, and the VA mapping it, to free page `to`.
 * Write tracking follows physical pages, freed ones too, and the HLE knows
 * them by physical address: GPU work may still read either page in place,
 * and what the HLE saw in them is neither page's contents from here on (q
 * goes to the new block, `to` holds the VA's page). A tracked one waits for
 * that GPU work, and both are reported written: dirty, untracked. Copied
 * unreported, a page took over the tracking of what `to` held, faulted as
 * the guest wrote it and never moved again: Project Gotham Racing 2's
 * image pages, moved out of earlier blocks' way onto freed textures,
 * left no window for its attract replay's 20 MiB. */
static bool relocate(NcVm *vm, uint32_t q, uint32_t to)
{
    const bool tracked = vm->wp[q] || vm->wp[to];
    if (tracked && nc_vm_dma.fence) {
        const uint64_t a = nc_vm_dma.fence(q * NC_PAGE, NC_PAGE), b = nc_vm_dma.fence(to * NC_PAGE, NC_PAGE);
        nc_vm_dma.wait(a > b ? a : b);
    }
    const uint32_t va = vm->rmap[q];
    memcpy(vm->ram + (size_t)to * NC_PAGE, vm->ram + (size_t)q * NC_PAGE, NC_PAGE);
    vm->page_used[to] = 1;
    if (!nc_vm_map(vm, va, to * NC_PAGE, NC_PAGE)) {
        vm->page_used[to] = 0;
        return false;
    }
    vm->rmap[q] = 0;
    vm->page_used[q] = 0;
    vm->pin[to] = vm->pin[q];   /* (a page whose address went out stays known where it goes: compact_known) */
    vm->pin[q] = 0;
    if (tracked && nc_vm_dma.wrote) {
        nc_vm_dma.wrote(q * NC_PAGE, NC_PAGE);
        nc_vm_dma.wrote(to * NC_PAGE, NC_PAGE);
    }
    return true;
}

uint32_t nc_vm_settle_low(NcVm *vm, uint32_t pa)
{
    const uint32_t q = pa / NC_PAGE;
    if (pa >= vm->ram_size || !movable(vm, q)) {
        return pa;
    }
    for (const uint8_t *u = vm->page_used, *f = memchr(u, 0, q); f; f = memchr(f + 1, 0, (size_t)(u + q - f - 1))) {
        const uint32_t to = (uint32_t)(f - u);
        if (takes_move(vm, to)) {
            return relocate(vm, q, to) ? to * NC_PAGE : pa;
        }
        if (to + 1 >= q) {
            break;
        }
    }
    return pa;
}

/* movable, or only known (its address went out, no lock on it): the last
 * resort's (nc_vm_alloc_phys_compact_known) */
static bool movable_known(const NcVm *vm, uint32_t p)
{
    const uint32_t va = vm->rmap[p];
    return va && (!vm->pin[p] || vm->pin[p] == NC_PIN_KNOWN) && !(g_na && g_na[p]) &&
           vm->pte[va / NC_PAGE] == ((p * NC_PAGE) | NC_PTE_VALID);
}

static uint32_t compact(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *moved,
                        bool known_too);

uint32_t nc_vm_alloc_phys_compact(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *moved)
{
    return compact(vm, len, lo, hi, align, moved, false);
}

uint32_t nc_vm_alloc_phys_compact_known(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align,
                                        uint32_t *moved)
{
    return compact(vm, len, lo, hi, align, moved, true);
}

static uint32_t compact(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *moved,
                        bool known_too)
{
    *moved = 0;
    if (len > vm->ram_size) {
        return UINT32_MAX;
    }
    const uint32_t pages = nc_align_up(len ? len : 1, NC_PAGE) / NC_PAGE;
    const uint32_t step = (align > NC_PAGE ? align : NC_PAGE) / NC_PAGE;
    const uint32_t first = nc_align_up(lo, step * NC_PAGE) / NC_PAGE;
    const uint32_t last = (hi && hi < vm->ram_size ? hi : vm->ram_size) / NC_PAGE;
    if (last < pages || first > last - pages) {
        return UINT32_MAX;
    }
    const uint32_t free_all = free_pages(vm);
    /* The window needing the fewest moves, the highest of equals. */
    uint32_t best = UINT32_MAX, best_used = UINT32_MAX;
    for (int64_t s = (int64_t)((last - pages) / step * step); s >= first; s -= step) {
        uint32_t used = 0;
        bool ok = true;
        for (uint32_t i = 0; i < pages && ok; i++) {
            const uint32_t p = (uint32_t)s + i;
            if (vm->page_used[p]) {
                ok = known_too ? movable_known(vm, p) : movable(vm, p);
                used++;
            }
        }
        if (ok && free_all - (pages - used) >= used && used < best_used) {
            best = (uint32_t)s;
            best_used = used;
        }
    }
    if (best == UINT32_MAX) {
        return UINT32_MAX;
    }
    /* Each used page goes to the lowest free page outside the window, anywhere
     * in RAM: the range bounds the new block, not the virtual pages moved out
     * of its way (a 16 MiB bound ran the search to page `last`, in use, and
     * mapped two addresses onto it: Blinx's model data). */
    const uint32_t ram_pages = vm->ram_size / NC_PAGE;
    uint32_t to = 0;
    for (uint32_t p = best; p < best + pages; p++) {
        if (!vm->page_used[p]) {
            continue;
        }
        while (to < ram_pages && (!takes_move(vm, to) || (to >= best && to < best + pages))) {
            to++;
        }
        if (to >= ram_pages || !relocate(vm, p, to)) {
            return UINT32_MAX;
        }
        (*moved)++;
    }
    check_unmapped(vm, best, pages, __builtin_return_address(0));
    memset(vm->page_used + best, 1, pages);
    return best * NC_PAGE;
}

/* As the Xbox kernel's MmAllocateContiguousMemory: the highest window in
 * [lo, hi) whose pages are free or can move, the ones that can moved to the
 * highest free pages outside it (below the top reserve while there are
 * any). What never moves (contiguous blocks, the kernel's own) packs at the
 * top of RAM, virtual memory below it, and what is free gathers in one run
 * at the bottom. Taking only free windows put such blocks under the virtual
 * pages (which take the highest free pages first), and once the memory
 * around them was freed they were stranded in the middle: Fable's new game
 * asks for 6.7 MiB with 15 MiB free, and a 56 KiB contiguous block and a
 * 24 KiB kernel block at 0x650000 left no window. */
uint32_t nc_vm_alloc_phys_top(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *moved)
{
    *moved = 0;
    if (len > vm->ram_size) {
        return UINT32_MAX;
    }
    const uint32_t pages = nc_align_up(len ? len : 1, NC_PAGE) / NC_PAGE;
    const uint32_t step = (align > NC_PAGE ? align : NC_PAGE) / NC_PAGE;
    const uint32_t first = nc_align_up(lo, step * NC_PAGE) / NC_PAGE;
    const uint32_t last = (hi && hi < vm->ram_size ? hi : vm->ram_size) / NC_PAGE;
    if (last < pages || first > last - pages) {
        return UINT32_MAX;
    }
    /* A window over a page that can't move fails, and so does every other
     * window over it: the next candidate is the highest that ends below it,
     * so each page is looked at once. */
    uint32_t p = (last - pages) / step * step, used;
    for (;;) {
        if (p < first) {
            return UINT32_MAX;
        }
        uint32_t i = pages;
        used = 0;
        for (; i > 0; i--) {
            const uint32_t q = p + i - 1;
            if (vm->page_used[q]) {
                if (!movable(vm, q)) {
                    break;
                }
                used++;
            }
        }
        if (i == 0) {
            break;
        }
        const uint32_t u = p + i - 1;   /* the page that can't move */
        if (u < first + pages) {
            return UINT32_MAX;
        }
        p = (u - pages) / step * step;
    }
    if (used && free_pages(vm) - (pages - used) < used) {
        return UINT32_MAX;              /* nowhere to move them */
    }
    const uint32_t ram_pages = vm->ram_size / NC_PAGE;
    const uint32_t below = NC_TOP_RESERVE / NC_PAGE < ram_pages ? ram_pages - NC_TOP_RESERVE / NC_PAGE : ram_pages;
    int64_t to = below;
    bool reserve = false;
    for (uint32_t q = p; used && q < p + pages; q++) {
        if (!vm->page_used[q]) {
            continue;
        }
        for (;;) {
            if (--to < (reserve ? (int64_t)below : 0)) {
                if (reserve) {
                    return UINT32_MAX;
                }
                reserve = true;         /* then in the reserve */
                to = ram_pages;
                continue;
            }
            if (takes_move(vm, (uint32_t)to) && (to < p || to >= p + pages)) {
                break;
            }
        }
        if (!relocate(vm, q, (uint32_t)to)) {
            return UINT32_MAX;
        }
        (*moved)++;
    }
    check_unmapped(vm, p, pages, __builtin_return_address(0));
    memset(vm->page_used + p, 1, pages);
    return p * NC_PAGE;
}

bool nc_vm_claim_phys(NcVm *vm, uint32_t pa, uint32_t len)
{
    if ((pa | len) & (NC_PAGE - 1) || (uint64_t)pa + len > vm->ram_size) {
        return false;
    }
    for (uint32_t p = pa / NC_PAGE; p < (pa + len) / NC_PAGE; p++) {
        if (vm->page_used[p]) {
            return false;
        }
        vm->page_used[p] = 1;
    }
    return true;
}

/* The smallest free run in pages [first, last) of at least want pages
 * (the highest of equals): its first page, its length in *run. */
static uint32_t smallest_run(const NcVm *vm, uint32_t first, uint32_t last, uint32_t want, uint32_t *run)
{
    uint32_t best = UINT32_MAX, best_len = UINT32_MAX;
    for (uint32_t p = first; p < last;) {
        if (vm->page_used[p]) {
            p++;
            continue;
        }
        uint32_t q = p;
        while (q < last && !vm->page_used[q]) {
            q++;
        }
        if (q - p >= want && q - p <= best_len) {
            best = p;
            best_len = q - p;
        }
        p = q;
    }
    *run = best_len;
    return best;
}

/* Best fit: the smallest free run that holds it, so that small and
 * long-lived allocations (page tables) fill holes and leave the
 * large runs whole for MmAllocateContiguousMemory; from the top end of the
 * run, the highest of equals, so the kernel's own memory stays high (low RAM
 * is the title's: nc_vm_alloc_at; the pool's first range sits just above
 * the kernel, kernel.c POOL_BASE). */
uint32_t nc_vm_alloc_phys(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi)
{
    if (len > vm->ram_size) {
        return UINT32_MAX;              /* as nc_vm_alloc_phys_ex: more than there is */
    }
    const uint32_t pages = nc_align_up(len ? len : 1, NC_PAGE) / NC_PAGE;
    const uint32_t first = lo / NC_PAGE, last = (hi < vm->ram_size ? hi : vm->ram_size) / NC_PAGE;
    uint32_t run;
    uint32_t p = smallest_run(vm, first, last, pages, &run);
    if (p == UINT32_MAX && !free_pages(vm) && nc_vm_short_hook && nc_vm_short_hook(vm, pages * NC_PAGE)) {
        p = smallest_run(vm, first, last, pages, &run);
    }
    if (p == UINT32_MAX) {
        return UINT32_MAX;
    }
    p += run - pages;
    check_unmapped(vm, p, pages, __builtin_return_address(0));
    memset(vm->page_used + p, 1, pages);
    return p * NC_PAGE;
}

/* The kernel's own blocks of more than a page (large Ex blocks, pool chunks)
 * never move (they are reached through the contiguous window): placed as a
 * contiguous allocation (nc_vm_alloc_phys_top), below the top reserve if
 * they can. */
uint32_t nc_vm_alloc_phys_high(NcVm *vm, uint32_t len)
{
    uint32_t moved;
    const uint32_t pa = nc_vm_alloc_phys_top(vm, len, 0, vm->ram_size - NC_TOP_RESERVE, NC_PAGE, &moved);
    return pa != UINT32_MAX ? pa : nc_vm_alloc_phys_top(vm, len, 0, vm->ram_size, NC_PAGE, &moved);
}

/* A pool block is reached through the contiguous window and never moves, so
 * it takes a hole (the smallest free run, as page tables do) instead of the
 * top of the highest free run, where the next contiguous block goes. Psi-Ops
 * frees its 1.9 MiB text file as a new game starts, creates its
 * cinematics' threads (their kernel blocks, 2-5 pages each) and reads the
 * file into a block of the same size: on the console the block comes back
 * where it was, and the title keeps using a pixel shader pointer into the
 * old one. With the threads' blocks at the top of the hole the new block
 * came 52 KiB lower, the pointer read the text, and the title faulted as the
 * first level came up (#444). */
uint32_t nc_vm_alloc_phys_block(NcVm *vm, uint32_t len)
{
    const uint32_t below = vm->ram_size > NC_TOP_RESERVE ? vm->ram_size - NC_TOP_RESERVE : vm->ram_size;
    uint32_t pa = nc_vm_alloc_phys(vm, len, 0, below);
    if (pa == UINT32_MAX) {
        pa = nc_vm_alloc_phys(vm, len, 0, vm->ram_size);
    }
    return pa != UINT32_MAX ? pa : nc_vm_alloc_phys_high(vm, len);
}

void nc_vm_kpool(NcVm *vm, uint32_t pa, uint32_t len)
{
    const uint64_t end = ((uint64_t)pa + len + NC_PAGE - 1) / NC_PAGE;
    for (uint64_t p = pa / NC_PAGE; p < end && p < vm->ram_size / NC_PAGE; p++) {
        if (vm->page_used[p]) {
            vm->page_used[p] = NC_PAGE_POOL;
        }
    }
}

/* The hidden memory: physical pages past RAM, at their addresses in both
 * views of RAM, for a contiguous block the console would have placed where
 * only the kernel pool's pages are here (mm.c contig_alloc). The console's
 * pool is system memory, page by page from the bottom of RAM with the
 * title's virtual pages, under its own addresses (0xD0000000): it never
 * stands between the contiguous blocks, which come from the top. Ours is
 * reached through the contiguous window and grows a chunk at a time where
 * those blocks go: RalliSport Challenge 2 frees a race's blocks and asks
 * for 25.3 MiB as its main menu comes back, with 48 MiB free, four pool
 * pages with objects still in them stood in every window, and the title
 * showed its dirty disc screen. Nothing reaches the hidden memory before
 * its first block (phys_end stays at RAM's end): every other run is the
 * same. */
void (*nc_vm_grow_hooks[4])(uint32_t phys_end);

bool nc_vm_shadow_open(NcVm *vm)
{
    if (!vm->shadow_size) {
        return false;
    }
    if (vm->phys_end > vm->ram_size) {
        return true;
    }
    /* its contiguous window, and the window of its 27 bits (vm.h
     * nc_vm_shadow_mirror) over the same pages; no GPU view: the aperture's
     * would be where the devices' registers are (0xFC000000 on) */
    const uint32_t mirror = nc_vm_shadow_mirror(vm);
#ifndef _WIN32
    /* the host's view of the same 27 bits, only now: a run that never opens
     * the hidden memory keeps its one mapping of the memfd, as before the
     * hidden memory had this second view */
    if (mmap(vm->phys + mirror, vm->shadow_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, vm->ram_fd,
             vm->shadow_base) != (void *)(vm->phys + mirror)) {
        nc_log("xbased-native", "vm: the hidden memory's host view at %08x failed: %s", mirror, strerror(errno));
        return false;
    }
#endif
    if (!nc_vm_map(vm, NC_CONTIG_WINDOW + vm->shadow_base, vm->shadow_base, vm->shadow_size)) {
        nc_log("xbased-native", "vm: the hidden memory's view failed");
        return false;
    }
    if (!map_at(vm, NC_CONTIG_WINDOW + mirror, mirror, vm->shadow_base, vm->shadow_size)) {
        nc_log("xbased-native", "vm: the hidden memory's view at %08x failed", NC_CONTIG_WINDOW + mirror);
        nc_vm_unmap(vm, NC_CONTIG_WINDOW + vm->shadow_base, vm->shadow_size);
        return false;
    }
    vm->phys_end = vm->shadow_base + vm->shadow_size;
    for (unsigned i = 0; i < sizeof(nc_vm_grow_hooks) / sizeof(nc_vm_grow_hooks[0]); i++) {
        if (nc_vm_grow_hooks[i]) {
            nc_vm_grow_hooks[i](vm->phys_end);
        }
    }
    nc_log("xbased-native", "vm: the hidden memory opened, %u MiB at %08x (in 27 bits %08x)", vm->shadow_size >> 20,
           vm->shadow_base, mirror);
    return true;
}

uint32_t nc_vm_hold_for_pool(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint8_t mark,
                             uint32_t *pool_pages)
{
    *pool_pages = 0;
    if (!len || len > vm->ram_size) {
        return UINT32_MAX;
    }
    const uint32_t pages = nc_align_up(len, NC_PAGE) / NC_PAGE;
    const uint32_t step = (align > NC_PAGE ? align : NC_PAGE) / NC_PAGE;
    const uint32_t first = nc_align_up(lo, step * NC_PAGE) / NC_PAGE;
    const uint32_t last = (hi && hi < vm->ram_size ? hi : vm->ram_size) / NC_PAGE;
    if (last < pages || first > last - pages || free_pages(vm) < pages) {
        return UINT32_MAX;
    }
    /* the highest such window: a page that neither moves nor is the pool's
     * turns down every window over it, the next candidate ends below it */
    int64_t s = (int64_t)((last - pages) / step * step);
    uint32_t pool = 0;
    while (s >= first) {
        uint32_t i = pages;
        pool = 0;
        for (; i > 0; i--) {
            const uint32_t q = (uint32_t)s + i - 1;
            if (vm->page_used[q]) {
                if (vm->page_used[q] == NC_PAGE_POOL) {
                    pool++;
                } else if (!movable(vm, q)) {
                    break;
                }
            }
        }
        if (i == 0) {
            break;
        }
        const uint32_t u = (uint32_t)s + i - 1;
        if (u < pages) {
            return UINT32_MAX;
        }
        s = (int64_t)((u - pages) / step * step);
    }
    if (s < first || !pool) {
        return UINT32_MAX;              /* no such window, or one the pool isn't in (not this fallback's) */
    }
    /* RAM held for the block, as much as it is: the window's free pages
     * (where the console's block would be), then the lowest free ones */
    uint32_t need = pages;
    for (uint32_t p = (uint32_t)s; p < (uint32_t)s + pages && need; p++) {
        if (!vm->page_used[p] && !(g_na && g_na[p])) {
            vm->page_used[p] = mark;
            need--;
        }
    }
    for (uint32_t p = 0; p < vm->ram_size / NC_PAGE && need; p++) {
        if (!vm->page_used[p] && !(g_na && g_na[p])) {
            vm->page_used[p] = mark;
            need--;
        }
    }
    if (need) {
        nc_vm_release_mark(vm, mark);
        return UINT32_MAX;
    }
    *pool_pages = pool;
    return (uint32_t)s * NC_PAGE;
}

uint32_t nc_vm_shadow_alloc(NcVm *vm, uint32_t len, uint32_t align, uint8_t mark)
{
    if (!vm->shadow_size || !len || len > vm->shadow_size) {
        return UINT32_MAX;
    }
    const uint32_t pages = nc_align_up(len, NC_PAGE) / NC_PAGE;
    const uint32_t step = (align > NC_PAGE ? align : NC_PAGE) / NC_PAGE;
    const uint32_t end = (vm->shadow_base + vm->shadow_size) / NC_PAGE;
    uint32_t s = nc_align_up(vm->shadow_base / NC_PAGE, step);
    while (s + pages <= end) {
        uint32_t i = 0;
        while (i < pages && !vm->page_used[s + i]) {
            i++;
        }
        if (i == pages) {
            memset(vm->page_used + s, mark, pages);
            return s * NC_PAGE;
        }
        s = nc_align_up(s + i + 1, step);
    }
    return UINT32_MAX;
}

void nc_vm_release_mark(NcVm *vm, uint8_t mark)
{
    const uint32_t ram_pages = vm->ram_size / NC_PAGE, end = nc_vm_backing(vm) / NC_PAGE;
    for (uint32_t p = 0; p < end; p++) {
        if (vm->page_used[p] != mark) {
            continue;
        }
        vm->page_used[p] = 0;
        vm->pin[p] = 0;
        if (p >= ram_pages && nc_vm_free_hook) {
            nc_vm_free_hook(p * NC_PAGE, NC_PAGE);      /* the block's own: what the HLE knew of them goes */
            if (vm->shadow_size && p * NC_PAGE >= vm->shadow_base) {     /* at their 27 bits too */
                nc_vm_free_hook(p * NC_PAGE - vm->shadow_base + nc_vm_shadow_mirror(vm), NC_PAGE);
            }
        }
    }
}

uint8_t nc_vm_free_mark(const NcVm *vm)
{
    const uint32_t end = nc_vm_backing(vm) / NC_PAGE;
    for (unsigned m = NC_MARK_FIRST; m <= NC_MARK_LAST; m++) {
        uint32_t p = 0;
        while (p < end && vm->page_used[p] != m) {
            p++;
        }
        if (p == end) {
            return (uint8_t)m;
        }
    }
    return 0;
}

static uint32_t free_pages(const NcVm *vm)
{
    uint32_t n = 0;
    for (uint32_t p = 0; p < vm->ram_size / NC_PAGE; p++) {
        n += !vm->page_used[p];
    }
    return n;
}

uint32_t nc_vm_free_bytes(const NcVm *vm)
{
    return free_pages(vm) * NC_PAGE;
}

void nc_vm_free_runs(const NcVm *vm, char *buf, size_t len)
{
    const uint32_t pages = vm->ram_size / NC_PAGE;
    uint32_t runs = 0, largest = 0;
    int n = 0;
    buf[0] = 0;
    for (uint32_t p = 0; p < pages;) {
        if (vm->page_used[p]) {
            p++;
            continue;
        }
        uint32_t q = p;
        while (q < pages && !vm->page_used[q]) {
            q++;
        }
        runs++;
        largest = q - p > largest ? q - p : largest;
        if (q - p >= 16 && n >= 0 && (size_t)n < len - 40) { /* runs of 64 KiB or more */
            n += snprintf(buf + n, len - (size_t)n, " %x+%uK", p * NC_PAGE, (q - p) * (NC_PAGE >> 10));
        }
        p = q;
    }
    if (n >= 0 && (size_t)n < len - 48) {
        snprintf(buf + n, len - (size_t)n, " | %u runs, largest %u KiB", runs, largest * (NC_PAGE >> 10));
    }
}

/* Zeroed pages at va. With pa_out the memory is one physical run; without,
 * any free pages back it: the highest free pages first, below the top
 * NC_TOP_RESERVE (the GPU's instance memory), so that virtual memory packs at
 * the top of RAM with the contiguous allocations (which also come from the
 * top) and what is free gathers in one run at the bottom (pages strewn over
 * RAM left Fable no 3.6 MiB run with 7 MiB free). Low RAM stays free for the
 * title, as on the Xbox: Halo asks for its game state at physical 0x61000,
 * just above the kernel, and 0x3A6000 (25 MiB in all) at start, after its
 * image, heap and stacks have their pages. */
bool nc_vm_alloc_at(NcVm *vm, uint32_t va, uint32_t len, uint32_t *pa_out)
{
    if (len > vm->ram_size) {
        return false;                   /* more than there is (and the rounding below wrapped to none) */
    }
    len = nc_align_up(len, NC_PAGE);
    const uint32_t ram_pages = vm->ram_size / NC_PAGE;
    for (uint32_t done = 0; done < len;) {
        uint32_t piece = len - done, pa = UINT32_MAX;
        if (pa_out) {
            pa = nc_vm_alloc_phys(vm, piece, 0, vm->ram_size);
        } else {
            /* the highest free page below the reserve, else in it */
            const uint32_t reserve = NC_TOP_RESERVE / NC_PAGE < ram_pages ? NC_TOP_RESERVE / NC_PAGE : 0;
            uint32_t top = UINT32_MAX;
            for (uint32_t p = ram_pages - reserve; p-- > 0;) {
                if (!vm->page_used[p]) {
                    top = p;
                    break;
                }
            }
            for (uint32_t p = ram_pages; top == UINT32_MAX && p-- > ram_pages - reserve;) {
                if (!vm->page_used[p]) {
                    top = p;
                }
            }
            if (top != UINT32_MAX) {
                uint32_t q = top + 1, p = top;   /* the run [p, q) down from it */
                while (p > 0 && !vm->page_used[p - 1] && (q - p) * NC_PAGE < piece) {
                    p--;
                }
                piece = (q - p) * NC_PAGE;
                check_unmapped(vm, p, q - p, __builtin_return_address(0));
                memset(vm->page_used + p, 1, q - p);
                pa = p * NC_PAGE;
            }
        }
        /* none free at all: the pages only the emulation spends given back
         * (nc_vm_short_hook), and the search again */
        if (pa == UINT32_MAX && !pa_out && !free_pages(vm) && nc_vm_short_hook &&
            nc_vm_short_hook(vm, len - done)) {
            continue;
        }
        if (pa == UINT32_MAX) {
            nc_log("xbased-native", "vm: out of physical memory for %u KiB at %08x (%u KiB free)", len >> 10, va,
                   free_pages(vm) * (NC_PAGE >> 10));
            for (uint32_t p = va; p < va + done; p += NC_PAGE) {
                const uint32_t got = nc_vm_phys(vm, p);
                if (got != UINT32_MAX) {
                    nc_vm_unmap(vm, p, NC_PAGE);
                    nc_vm_free_phys(vm, got & ~(NC_PAGE - 1), NC_PAGE);
                }
            }
            return false;
        }
        if (!nc_vm_map(vm, va + done, pa, piece)) {
            return false;
        }
        memset(vm->ram + pa, 0, piece);
        if (pa_out) {
            *pa_out = pa;
        }
        done += piece;
    }
    return true;
}
