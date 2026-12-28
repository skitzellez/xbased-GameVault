/*
 * xbased native core — guest memory.
 */
#include <stdio.h>
#include "native/core/devenv.h"
#include "native/core/vm.h"

#include <dlfcn.h>

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>
#if defined(__APPLE__)
#include <fcntl.h>
#elif !defined(_WIN32)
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
/* log lines' counts (each run logs its first ones, nc_vm_end) */
static unsigned g_twice_logged, g_unmapped_logged, g_freed_logged;

static bool guest_ro(uint32_t va)
{
    return g_ro && va < NC_CONTIG_WINDOW && __atomic_load_n(&g_ro[va / NC_PAGE], __ATOMIC_ACQUIRE);
}

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1u
#endif

#ifdef NC_VM_GROUPS
/* Hosts whose pages are larger than the guest's 4 KiB: 16 KiB (Apple
 * silicon, Asahi Linux, the Raspberry Pi 5's own kernel, newer Android
 * phones), 64 KiB. Each guest page keeps its own state as on any host (its
 * mapping, its tracking, no access, read-only) and the protection the code
 * here gives it (g_hw); a host page, g_nc_grp guest pages, is mapped and
 * protected for all of them at once: onto RAM where they are RAM's
 * consecutive pages from a host page's boundary, with the strictest of
 * their protections. An access only a neighbour's protection stops faults
 * and the host makes it (mmio.c nc_vm_grp_fault). Virtual memory is placed
 * so that its host pages stay whole: RAM a host page at a time, the pages
 * of it not mapped yet kept for the same host page (slack, free to the
 * guest's eyes). XBASED_PAGEGROUP=4 or 16 does the same on a 4 KiB host
 * (tests). Nothing of it runs on 4 KiB hosts otherwise. */
unsigned g_nc_grp = 1;
static unsigned g_hshift = 12;          /* log2 of the host page */
static uint8_t *g_hw;                   /* per guest page: the PROT_* given it here */
static uint32_t *g_bpa;                 /* per host page of the guest's space: the RAM offset it maps + 1, 0 none */
static uint8_t *g_bprot;                /* ... its protection now */
static uint8_t *g_bbusy;                /* ... 1 being made, 2 asked for again meanwhile */
static uint8_t *g_bhot;                 /* ... stores the host made for it since its neighbours' tracking last gave way */
static uint8_t *g_slack;                /* per RAM page: kept for its host page's guest pages (used, counted free) */
static uint32_t *g_owner;               /* per RAM block (host page): the guest host page it was given to + 1 */
static uint32_t g_nslack;
uint64_t g_nc_grp_misfit;
static bool g_moving;                   /* blocks of RAM moving (grp_move_out): host pages between two places */
/* Host pages found in pieces (blk_make: guest hb + 1 per slot, 0 free),
 * packed again on the CPU's thread once what held them goes (a page an I/O
 * had locked, no free block of RAM then): nc_vm_grp_retry */
static uint32_t g_pend[32];
static unsigned g_npend;
/* the group layer's log lines and its retry's clock, per run (nc_vm_end) */
static unsigned g_misfit_logged, g_repacked_logged, g_split_logged;
static uint64_t g_retry_last;

static bool grp_on(void)
{
    return g_nc_grp > 1;
}

/* Host page hb as its guest pages want it now. */
/* per guest page, its window view while its host page isn't one block, or is
 * closed for guest pages not mapped (nc_vm_grp_win) */
static uint32_t *g_win;

const uint32_t *nc_vm_grp_win(void)
{
    return g_win;
}

uint32_t nc_vm_grp_win_at(uint64_t va)
{
    return g_win && va < (1ull << 32) ? __atomic_load_n(&g_win[va / NC_PAGE], __ATOMIC_RELAXED) : 0;
}

/* the window table's entries for host page hb: misfit (or closed for its
 * pages not mapped), each page's view where it is RAM open to loads and
 * stores; else none */
static void win_set(const NcVm *vm, uint32_t hb, bool misfit)
{
    if (!g_win) {
        return;
    }
    const uint32_t vp0 = hb * g_nc_grp;
    for (uint32_t i = 0; i < g_nc_grp; i++) {
        const uint32_t e = __atomic_load_n(&vm->pte[vp0 + i], __ATOMIC_ACQUIRE), pa = e & ~(NC_PAGE - 1);
        const uint32_t rw = PROT_READ | PROT_WRITE;
        const uint32_t w = misfit && (e & NC_PTE_VALID) && pa < vm->ram_size &&
                                   (__atomic_load_n(&g_hw[vp0 + i], __ATOMIC_ACQUIRE) & rw) == rw
                               ? NC_CONTIG_WINDOW + pa : 0;
        if (__atomic_load_n(&g_win[vp0 + i], __ATOMIC_RELAXED) != w) {
            __atomic_store_n(&g_win[vp0 + i], w, __ATOMIC_RELEASE);
        }
    }
}

static void blk_make(NcVm *vm, uint32_t hb)
{
    const uint32_t hsz = 1u << g_hshift, vp0 = hb * g_nc_grp;
    uint32_t base = 0, holes = 0;
    bool any = false, fit = true;
    int prot = PROT_READ | PROT_WRITE;
    for (uint32_t i = 0; i < g_nc_grp; i++) {
        const uint32_t e = __atomic_load_n(&vm->pte[vp0 + i], __ATOMIC_ACQUIRE);
        if (!(e & NC_PTE_VALID)) {
            holes |= 1u << i;
            continue;
        }
        const uint32_t b = (e & ~(NC_PAGE - 1)) - i * NC_PAGE;
        fit &= !any || b == base;
        base = b;
        any = true;
        prot &= __atomic_load_n(&g_hw[vp0 + i], __ATOMIC_ACQUIRE);
    }
    fit &= any && !(base & (hsz - 1)) && (uint64_t)base + hsz <= nc_vm_backing(vm);
    /* a guest page not mapped: onto RAM kept for this host page (an access
     * there reaches pages no one else has), else every access faults (its
     * faults are the guest's) */
    bool shut = false;
    for (uint32_t i = 0; fit && holes && i < g_nc_grp; i++) {
        const uint32_t p = base / NC_PAGE + i;
        if ((holes >> i & 1) && (base >= vm->ram_size || g_owner[base >> g_hshift] != hb + 1 ||
                                 !__atomic_load_n(&g_slack[p], __ATOMIC_ACQUIRE))) {
            prot = PROT_NONE;
            shut = true;
        }
    }
    uint8_t *at = vm->base + ((uint64_t)hb << g_hshift);
    if (!fit) {
        /* nothing mapped, or pages that aren't one block of RAM: every access
         * faults and the host makes it */
        if (g_bpa[hb]) {
            mmap(at, hsz, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
            g_bpa[hb] = 0;
        }
        g_bprot[hb] = PROT_NONE;
        win_set(vm, hb, any);
        if (any && !g_moving) {
            __atomic_fetch_add(&g_nc_grp_misfit, 1, __ATOMIC_RELAXED);
            bool have = false;
            for (unsigned i = 0; i < 32 && !have; i++) {
                have = __atomic_load_n(&g_pend[i], __ATOMIC_ACQUIRE) == hb + 1;
            }
            for (unsigned i = 0; i < 32 && !have; i++) {
                uint32_t none = 0;
                if (__atomic_compare_exchange_n(&g_pend[i], &none, hb + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    __atomic_fetch_add(&g_npend, 1, __ATOMIC_RELEASE);
                    have = true;
                }
            }
            if (g_misfit_logged++ < 8) {
                nc_log("xbased-native", "vm: guest %08x..%08x aren't one block of RAM: its accesses made by the host "
                       "(first 8 logged)", hb << g_hshift, ((hb + 1) << g_hshift) - 1);
            }
        }
        return;
    }
    /* closed for the pages not mapped alone (RAM ran short and those kept for
     * it were given back: a thread's stack's top page, say), its own pages
     * have their views, as a misfit's do */
    win_set(vm, hb, shut);
    if (g_bpa[hb] != base + 1) {
        if (mmap(at, hsz, prot, MAP_SHARED | MAP_FIXED, vm->ram_fd, base) != at) {
            nc_log("xbased-native", "vm: map of guest %08x onto RAM %08x failed: %s", hb << g_hshift, base,
                   strerror(errno));
            return;
        }
        g_bpa[hb] = base + 1;
    } else if (g_bprot[hb] != prot) {
        mprotect(at, hsz, prot);
    }
    g_bprot[hb] = (uint8_t)prot;
}

/* Made again for what changed (any thread, a fault handler's too): one at a
 * time per host page, its maker making it again for whoever asked meanwhile;
 * the caller goes on once it's done (a page protected is so when its caller
 * reads it). */
static void blk_apply(NcVm *vm, uint32_t hb)
{
    uint8_t *b = &g_bbusy[hb];
    uint8_t cur = __atomic_fetch_or(b, 2, __ATOMIC_ACQ_REL) | 2;
    for (;;) {
        if (cur & 1) {
            while (__atomic_load_n(b, __ATOMIC_ACQUIRE)) {
                __asm__ volatile("yield");
            }
            return;
        }
        if (__atomic_compare_exchange_n(b, &cur, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    for (;;) {
        blk_make(vm, hb);
        uint8_t one = 1;
        if (__atomic_compare_exchange_n(b, &one, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return;
        }
        __atomic_store_n(b, 1, __ATOMIC_RELEASE);
    }
}

static void grp_apply_range(NcVm *vm, uint32_t va, uint64_t len)
{
    if (!len) {
        return;
    }
    const uint64_t last = ((uint64_t)va + len - 1) >> g_hshift;
    for (uint64_t hb = va >> g_hshift; hb <= last; hb++) {
        blk_apply(vm, (uint32_t)hb);
    }
}

/* the guest pages' protection, made (apply) or only noted */
static void grp_set(NcVm *vm, uint32_t va, uint64_t len, int prot, bool apply)
{
    for (uint64_t p = va / NC_PAGE; p < ((uint64_t)va + len + NC_PAGE - 1) / NC_PAGE; p++) {
        __atomic_store_n(&g_hw[p], (uint8_t)prot, __ATOMIC_RELEASE);
    }
    if (apply) {
        grp_apply_range(vm, va & ~(NC_PAGE - 1), len + (va & (NC_PAGE - 1)));
    }
}

static bool grp_init(NcVm *vm)
{
    const long hp = sysconf(_SC_PAGESIZE);
    unsigned grp = hp > (long)NC_PAGE ? (unsigned)(hp / NC_PAGE) : 1;
    const char *t = nc_devenv("XBASED_PAGEGROUP");
    if (grp == 1 && t && (atoi(t) == 4 || atoi(t) == 16)) {
        grp = (unsigned)atoi(t);
    }
    if (grp == 1) {
        return true;
    }
    if ((long)grp * NC_PAGE < hp || (grp & (grp - 1)) || grp > 16 || ((uintptr_t)vm->base & (grp * NC_PAGE - 1))) {
        nc_log("xbased-native", "vm: host pages of %ld bytes, guest base %p: not usable", hp, (void *)vm->base);
        nc_vm_why = "xbased can't use this kernel's page size.";
        return false;
    }
    const uint32_t blocks = (uint32_t)((1ull << 32) / (grp * NC_PAGE));
    g_hw = calloc((1ull << 32) / NC_PAGE, 1);
    g_bpa = calloc(blocks, sizeof(*g_bpa));
    g_bprot = calloc(blocks, 1);
    g_bbusy = calloc(blocks, 1);
    g_bhot = calloc(blocks, 1);
    g_win = calloc((1ull << 32) / NC_PAGE, sizeof(*g_win));     /* (4 MiB, its pages taken as used) */
    if (!g_hw || !g_bpa || !g_bprot || !g_bbusy || !g_bhot || !g_win) {
        return false;
    }
    g_nc_grp = grp;
    g_hshift = 12 + (unsigned)__builtin_ctz(grp);
    nc_log("xbased-native", "vm: host pages of %u KiB%s: the guest's 4 KiB pages mapped %u at a time", grp * 4,
           hp == (long)NC_PAGE ? " (XBASED_PAGEGROUP)" : "", grp);
    return true;
}

/* The guest's page at va: mapped and open to the access (its own protection,
 * whatever its host page's) */
bool nc_vm_grp_allows(const NcVm *vm, uint32_t va, bool write)
{
    return (vm->pte[va / NC_PAGE] & NC_PTE_VALID) &&
           (__atomic_load_n(&g_hw[va / NC_PAGE], __ATOMIC_ACQUIRE) & (write ? PROT_WRITE : PROT_READ));
}

/* A neighbour of va's in its host page whose own fault, taken as the access's,
 * lets the host page open: a tracked page (its store counted) or one without
 * access (its image read back). Not a title's read-only page or one it
 * hasn't mapped: those faults are the title's. */
bool nc_vm_grp_neighbour(const NcVm *vm, uint32_t va, bool write, uint32_t *at)
{
    const uint32_t vp0 = (va >> g_hshift) * g_nc_grp;
    for (uint32_t i = 0; i < g_nc_grp; i++) {
        const uint32_t vp = vp0 + i, e = vm->pte[vp];
        if (!(e & NC_PTE_VALID) || (g_hw[vp] & (write ? PROT_WRITE : PROT_READ))) {
            continue;
        }
        const uint32_t pg = e / NC_PAGE;
        if ((g_na && g_na[pg]) || (write && vm->wp[pg] && !guest_ro(vp * NC_PAGE))) {
            *at = vp * NC_PAGE;
            return true;
        }
    }
    return false;
}

/* What closes the host page of va, a letter per guest page: n no access
 * (an image newer than memory), t tracked (no store yet), r the title's
 * read-only, w written through another view and still read-only here, - not
 * mapped, o open (for a log line); then the PROT_* each has here and the
 * host page's: out takes 2 * g_nc_grp + 4 */
void nc_vm_grp_why(NcVm *vm, uint32_t va, char *out)
{
    const uint32_t hb = va >> g_hshift;
    for (uint32_t i = 0; i < g_nc_grp; i++) {
        const uint32_t vp = hb * g_nc_grp + i, e = vm->pte[vp], page = e / NC_PAGE;
        out[i] = !(e & NC_PTE_VALID) ? '-'
               : page >= vm->phys_end / NC_PAGE ? 'o'
               : g_na && g_na[page] ? 'n'
               : guest_ro(vp * NC_PAGE) ? 'r'
               : vm->wp[page] == NC_WP_CLEAN ? 't'
               : vm->wp[page] == NC_WP_WRITTEN && !(g_hw[vp] & PROT_WRITE) ? 'w' : 'o';
    }
    /* then the protection each was given here and the host page's (PROT_* bits) */
    out[g_nc_grp] = ' ';
    for (uint32_t i = 0; i < g_nc_grp; i++) {
        out[g_nc_grp + 1 + i] = (char)('0' + (g_hw[hb * g_nc_grp + i] & 7));
    }
    out[2 * g_nc_grp + 1] = ' ';
    out[2 * g_nc_grp + 2] = (char)('0' + (g_bprot[hb] & 7));
    out[2 * g_nc_grp + 3] = 0;
}

/* A store the host made for the guest at va (nc_vm_grp_fault): a host page
 * that takes them often (a tracked texture beside the title's own data)
 * gets its tracked pages counted written (beside), as a store to them would,
 * so it opens; tracking takes them again at their next use. Not with a page
 * in it closed for an image newer than memory, which keeps it shut whatever
 * is counted: Burnout 3's USB driver writes beside the 64 x 32 target its
 * sky takes its light from, and with that target counted written the sky
 * was read from memory that never had the picture, black (#840). */
void nc_vm_grp_stored(NcVm *vm, uint32_t va, void (*beside)(uint32_t pa, uint32_t n))
{
    const uint32_t hb = va >> g_hshift;
    if (!beside || __atomic_add_fetch(&g_bhot[hb], 1, __ATOMIC_RELAXED) < 16) {
        return;
    }
    __atomic_store_n(&g_bhot[hb], 0, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < g_nc_grp; i++) {
        const uint32_t e = vm->pte[hb * g_nc_grp + i];
        if ((e & NC_PTE_VALID) && nc_vm_noaccess_has(vm, e & ~(NC_PAGE - 1))) {
            return;
        }
    }
    for (uint32_t i = 0; i < g_nc_grp; i++) {
        const uint32_t vp = hb * g_nc_grp + i, e = vm->pte[vp];
        if (!(e & NC_PTE_VALID) || e / NC_PAGE >= vm->phys_end / NC_PAGE || guest_ro(vp * NC_PAGE)) {
            continue;
        }
        /* (a page written through another view is read-only in this one until
         * a store of its own comes: one the title never stores to here, a
         * thread's stack's far end, would keep the host page closed for good) */
        const uint8_t wp = vm->wp[e / NC_PAGE];
        if (wp == NC_WP_CLEAN || (wp == NC_WP_WRITTEN && !(g_hw[vp] & PROT_WRITE))) {
            beside(e & ~(NC_PAGE - 1), 4);
        }
    }
}

/* A guest store's fault opened only the view it came through
 * (hle/dirty.c open_view): its guest page's own protection. */
void nc_vm_grp_open(NcVm *vm, uint32_t va)
{
    grp_set(vm, va & ~(NC_PAGE - 1), NC_PAGE, PROT_READ | PROT_WRITE, true);
}

/* The RAM page block (host page) guest host page hb's mapped pages are on, if
 * they are one */
static bool blk_base(const NcVm *vm, uint32_t hb, uint32_t *base, bool *any)
{
    *any = false;
    const uint32_t vp0 = hb * g_nc_grp;
    for (uint32_t i = 0; i < g_nc_grp; i++) {
        const uint32_t e = vm->pte[vp0 + i];
        if (!(e & NC_PTE_VALID)) {
            continue;
        }
        const uint32_t b = (e & ~(NC_PAGE - 1)) - i * NC_PAGE;
        if (*any && b != *base) {
            return false;
        }
        *base = b;
        *any = true;
    }
    return *any && !(*base & ((1u << g_hshift) - 1));
}

/* The pages kept for host pages given back (memory runs short): their host
 * pages' later pages go where there's room, faulting then (misfit). */
static bool grp_unslack(NcVm *vm)
{
    if (!g_nslack) {
        return false;
    }
    const uint32_t n = g_nslack;
    for (uint32_t b = 0; b < vm->ram_size >> g_hshift; b++) {
        bool had = false;
        for (uint32_t p = b * g_nc_grp; p < (b + 1) * g_nc_grp; p++) {
            if (g_slack[p]) {
                __atomic_store_n(&g_slack[p], 0, __ATOMIC_RELEASE);
                vm->page_used[p] = 0;
                had = true;
            }
        }
        if (had && g_owner[b]) {
            blk_apply(vm, g_owner[b] - 1);     /* its pages not mapped fault again */
        }
    }
    g_nslack = 0;
    nc_log("xbased-native", "vm: RAM short: %u KiB kept for host pages given back", n * (NC_PAGE >> 10));
    return true;
}

/* Pages freed (nc_vm_free_phys): in a RAM block whose other pages a guest
 * host page still maps (virtual memory), kept for it; the block's kept pages
 * freed with its last such one. */
static void grp_freed(NcVm *vm, uint32_t pa, uint32_t pages)
{
    const uint32_t g = g_nc_grp;
    const uint32_t first = pa / NC_PAGE / g, last = (pa / NC_PAGE + pages - 1) / g;
    for (uint32_t b = first; b <= last && (b + 1) * g <= vm->ram_size / NC_PAGE; b++) {
        uint32_t used = 0, kept = 0;
        for (uint32_t i = 0; i < g; i++) {
            const uint32_t p = b * g + i;
            kept += g_slack[p];
            used += vm->page_used[p] && !g_slack[p] && vm->rmap[p];
        }
        if (!g_owner[b] || (!kept && !used)) {
            continue;
        }
        for (uint32_t i = 0; i < g; i++) {
            const uint32_t p = b * g + i;
            const bool freed = p >= pa / NC_PAGE && p < pa / NC_PAGE + pages;
            if (used && freed && !vm->page_used[p]) {
                vm->page_used[p] = 1;           /* kept for the block's host page */
                __atomic_store_n(&g_slack[p], 1, __ATOMIC_RELEASE);
                g_nslack++;
            } else if (!used && g_slack[p]) {
                __atomic_store_n(&g_slack[p], 0, __ATOMIC_RELEASE);  /* its last page gone: all of it free */
                vm->page_used[p] = 0;
                g_nslack--;
            }
        }
        const uint32_t owner = g_owner[b] - 1;
        if (!used) {
            g_owner[b] = 0;
        }
        blk_apply(vm, owner);
    }
}

/* RAM for guest [va, va + len) that keeps its host pages whole: *piece of
 * it from va, at the address returned. A host page some of whose pages are
 * mapped takes the pages kept for it; whole free blocks of RAM otherwise,
 * their pages before va and past the end kept. With none, any pages (the
 * host page then faults, its accesses made by the host). */
uint32_t nc_vm_alloc_phys_va(NcVm *vm, uint32_t va, uint32_t len, uint32_t *piece)
{
    const uint32_t hsz = 1u << g_hshift, off = va & (hsz - 1);
    const uint32_t in_block = hsz - off < len ? hsz - off : len;
    uint32_t base;
    bool any;
    const bool fits = blk_base(vm, va >> g_hshift, &base, &any);
    if (any) {
        if (fits) {
            bool ok = (uint64_t)base + hsz <= vm->ram_size;
            for (uint32_t p = (base + off) / NC_PAGE; ok && p < (base + off + in_block) / NC_PAGE; p++) {
                ok = !vm->page_used[p] || g_slack[p];
            }
            if (ok) {
                for (uint32_t p = (base + off) / NC_PAGE; p < (base + off + in_block) / NC_PAGE; p++) {
                    g_nslack -= g_slack[p];
                    g_slack[p] = 0;
                    vm->page_used[p] = 1;
                }
                *piece = in_block;
                return base + off;
            }
        }
        *piece = in_block;
        return nc_vm_alloc_phys(vm, in_block, 0, vm->ram_size);
    }
    /* the host pages from va's that nothing maps yet, up to the end */
    uint32_t blocks = 0;
    for (uint64_t a = va - off; a < (uint64_t)va + len; a += hsz) {
        bool any2;
        uint32_t b2;
        blk_base(vm, (uint32_t)(a >> g_hshift), &b2, &any2);
        if (any2) {
            break;
        }
        blocks++;
    }
    for (uint32_t n = blocks; n; n /= 2) {
        /* (from the top, as virtual memory goes: nc_vm_alloc_phys_top) */
        uint32_t got = nc_vm_alloc_phys_ex(vm, n * hsz, 0, vm->ram_size, hsz, true);
        if (got == UINT32_MAX && n == 1 && grp_unslack(vm)) {
            got = nc_vm_alloc_phys_ex(vm, hsz, 0, vm->ram_size, hsz, true);
        }
        if (got == UINT32_MAX) {
            continue;
        }
        const uint32_t take = n * hsz - off < len ? n * hsz - off : len;
        for (uint32_t k = 0; k < n; k++) {
            g_owner[(got >> g_hshift) + k] = (va >> g_hshift) + k + 1;
        }
        for (uint32_t p = got / NC_PAGE; p < (got + n * hsz) / NC_PAGE; p++) {
            const uint32_t o = p * NC_PAGE - got;
            if (o < off || o >= off + take) {
                g_slack[p] = 1;                 /* (used, as alloc_phys_ex left it) */
                g_nslack++;
            }
        }
        *piece = take;
        return got + off;
    }
    *piece = in_block;
    return nc_vm_alloc_phys(vm, in_block, 0, vm->ram_size);
}
#endif

#ifdef _WIN32
/* core/vm_win.cpp: the host side on Windows (the guest at address 0) */
bool nc_vmos_init(NcVm *vm, uint32_t backing, uint32_t mirror, uint32_t shadow_base, uint32_t shadow_size);
void nc_vmos_reserve_early(void);
bool nc_vmos_map(NcVm *vm, uint32_t va, uint32_t pa, uint32_t len);
bool nc_vmos_unmap(NcVm *vm, uint32_t va, uint32_t len);
void nc_vmos_protect(NcVm *vm, uint32_t va, uint32_t len, int prot);
void nc_vmos_end(NcVm *vm);
#elif defined(__APPLE__)
/* macOS: no memfd, a shared memory object of a name of its own, the name
 * taken away at once (the descriptor keeps it) */
static int memfd(const char *name)
{
    char n[64];
    snprintf(n, sizeof(n), "/%s-%d", name, (int)getpid());
    shm_unlink(n);
    const int fd = shm_open(n, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd >= 0) {
        shm_unlink(n);
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    return fd;
}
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
#ifdef NC_VM_GROUPS
    if (grp_on()) {
        grp_set(vm, va, len, prot, true);
        return;
    }
#endif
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

#ifndef _WIN32
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
/* The guest's address space, reserved by the first nc_vm_init and kept for
 * the process: a second reservation of the low 4 GiB would find the first
 * one there (MAP_FIXED_NOREPLACE), and between runs the process may put
 * other memory where it was. nc_vm_end turns it back to no access whole. */
static uint8_t *g_resv, *g_resv_base;
static size_t g_resv_len;
/* Guest RAM's memfd. Linux, Android: kept for the process, emptied by
 * nc_vm_end (truncated to nothing: its pages freed) and sized again by the
 * next nc_vm_init, whose RAM reads as zeros, as a fresh process's does.
 * macOS: the run's own (a shared memory object is sized once only). */
static int g_ram_fd = -1;

static bool reserve_guest(NcVm *vm)
{
#if defined(__aarch64__)
    /* The guest's 4 GiB at host address 0 where the low 4 GiB are free, as
     * on x86-64 below; else anywhere 8 GiB are, the guest's and the 4 above
     * it (kept empty, as below): Android's runtime has its heap low, macOS
     * its zero page. The translator and the interpreter add the base to
     * every guest address. XBASED_MEMBASE=high (tests): elsewhere anyway. */
    const char *mb = nc_devenv("XBASED_MEMBASE");
    void *r = MAP_FAILED;
    if (!mb || strcmp(mb, "high") != 0) {
        vm->reservation_len = (1ull << 32) - 0x10000;
        r = mmap((void *)0x10000, vm->reservation_len, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
        if (r != (void *)0x10000) {
            nc_log("xbased-native", "vm: the low 4 GiB aren't free for the guest (%s): elsewhere",
                   r == MAP_FAILED ? strerror(errno) : "placed elsewhere");
            if (r != MAP_FAILED) {
                munmap(r, vm->reservation_len);
            }
            r = MAP_FAILED;
        }
    }
    if (r == MAP_FAILED) {
        vm->reservation_len = 2ull << 32;
        r = mmap(NULL, vm->reservation_len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (r == MAP_FAILED) {
            nc_log("xbased-native", "vm: no 8 GiB of address space for the guest: %s", strerror(errno));
            return false;
        }
        vm->reservation = r;
        vm->base = (uint8_t *)(((uintptr_t)r + 0xFFFF) & ~(uintptr_t)0xFFFF);
    } else {
        vm->reservation = r;
        vm->base = NULL;
        void *const above = (void *)(1ull << 32);
        void *g = mmap(above, 1ull << 32, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
        if (g != above) {
            if (g != MAP_FAILED) {
                munmap(g, 1ull << 32);
            }
            nc_log("xbased-native", "vm: the 4 GiB above the guest's aren't free to keep empty");
        }
    }
#else
    /* The guest's 4 GiB at host address 0 (the translator runs guest code
     * at its own addresses), from 0x10000 (the kernel keeps the first
     * 64 KiB, mmap_min_addr; no title maps there). A PIE executable and its
     * libraries live far above. */
    vm->reservation_len = (1ull << 32) - 0x10000;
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
#endif
    g_resv = vm->reservation;
    g_resv_len = vm->reservation_len;
    g_resv_base = vm->base;
    return true;
}
#endif

bool nc_vm_init(NcVm *vm, uint32_t ram_size)
{
    memset(vm, 0, sizeof(*vm));
    vm->ram_fd = -1;
    nc_vm_why = NULL;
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
    if (g_resv) {
        /* (the reservation an earlier run made: no access anywhere, nc_vm_end) */
        vm->reservation = g_resv;
        vm->reservation_len = g_resv_len;
        vm->base = g_resv_base;
    } else if (!reserve_guest(vm)) {
        return false;
    }

    /* Guest RAM: a memfd, mapped at every address the guest sees it */
    if (g_ram_fd < 0) {
        g_ram_fd = memfd("xbased-ram");
    }
    vm->ram_fd = g_ram_fd;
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

#ifdef NC_VM_GROUPS
    if (!grp_init(vm)) {
        return false;
    }
    if (grp_on() && (!(g_slack = calloc(backing / NC_PAGE, 1)) ||
                     !(g_owner = calloc(backing / NC_PAGE / g_nc_grp + 1, sizeof(*g_owner))))) {
        return false;
    }
#endif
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
#ifdef NC_VM_GROUPS
    if (grp_on()) {
        /* (the host pages made once the pages' entries and protections are in) */
        grp_set(vm, va, len, PROT_READ | PROT_WRITE, false);
    } else
#endif
    {
    void *want = vm->base + va;
    void *m = mmap(want, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, vm->ram_fd, at);
    if (m != want) {
        nc_log("xbased-native", "vm: map va=%08x pa=%08x len=%x failed: %s", va, pa, len,
               strerror(errno));
        return false;
    }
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
                if (g_twice_logged++ < 16) {
                    nc_log("xbased-native", "vm: pa %08x mapped at %08x is mapped again at %08x", pa + off, prev,
                           va + off);
                }
            }
            vm->rmap[page] = va + off;
        }
#ifdef NC_VM_GROUPS
        if (grp_on()) {
            if ((g_na && g_na[page]) || vm->wp[page] == NC_WP_CLEAN || guest_ro(va + off)) {
                grp_set(vm, va + off, NC_PAGE, g_na && g_na[page] ? PROT_NONE : PROT_READ, false);
            }
            continue;
        }
#endif
        if (g_na && g_na[page]) {
            mprotect(vm->base + va + off, NC_PAGE, PROT_NONE); /* still no access (nc_vm_noaccess) */
        } else if (vm->wp[page] == NC_WP_CLEAN || guest_ro(va + off)) {
            mprotect(vm->base + va + off, NC_PAGE, PROT_READ); /* still tracked, or the title's read-only */
        }
    }
#ifdef NC_VM_GROUPS
    if (grp_on()) {
        grp_apply_range(vm, va, len);
    }
#endif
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
#ifdef NC_VM_GROUPS
        if (grp_on()) {
            if ((g_na && g_na[page]) || vm->wp[page] == NC_WP_CLEAN || guest_ro(va + off)) {
                grp_set(vm, va + off, NC_PAGE, g_na && g_na[page] ? PROT_NONE : PROT_READ, true);
            }
            continue;
        }
#endif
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
#ifdef NC_VM_GROUPS
    if (!grp_on() && mmap(want, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1,
                          0) != want) {
        return false;
    }
#else
    if (mmap(want, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1,
             0) != want) {
        return false;
    }
#endif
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
#ifdef NC_VM_GROUPS
    if (grp_on()) {
        grp_set(vm, va, len, PROT_NONE, true);
    }
#endif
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
    for (uint32_t i = 0; i < pages; i++) {
        const uint32_t va = vm->rmap[p + i];
        if (va && vm->pte[va / NC_PAGE] == (((p + i) * NC_PAGE) | NC_PTE_VALID)) {
            vm->pin[p + i] |= NC_PIN_KNOWN;
            if (g_unmapped_logged < 16) {
                g_unmapped_logged++;
                Dl_info di;
                const uintptr_t base = dladdr((void *)check_unmapped, &di) ? (uintptr_t)di.dli_fbase : 0;
                nc_log("xbased-native", "vm: allocated pa %08x (of %u pages) while %08x still maps it, from +%lx",
                       (p + i) * NC_PAGE, pages, va, (unsigned long)((uintptr_t)ra - base));
            }
        }
    }
}

#ifdef NC_VM_GROUPS
static uint32_t alloc_phys_ex(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, bool top_down);

/* (with the pages kept for host pages given back when there's no room otherwise) */
uint32_t nc_vm_alloc_phys_ex(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, bool top_down)
{
    const uint32_t pa = alloc_phys_ex(vm, len, lo, hi, align, top_down);
    return pa != UINT32_MAX || !grp_on() || !grp_unslack(vm) ? pa : alloc_phys_ex(vm, len, lo, hi, align, top_down);
}

static uint32_t alloc_phys_ex(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, bool top_down)
#else
uint32_t nc_vm_alloc_phys_ex(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align,
                             bool top_down)
#endif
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
                if (g_freed_logged++ < 16) {
                    nc_log("xbased-native", "vm: pa %08x freed while %08x still maps it", p * NC_PAGE, va);
                }
            }
        }
        memset(vm->page_used + pa / NC_PAGE, 0, pages);
        memset(vm->pin + pa / NC_PAGE, 0, pages);
#ifdef NC_VM_GROUPS
        if (grp_on()) {
            grp_freed(vm, pa, pages);
        }
#endif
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
#ifdef NC_VM_GROUPS
    if (grp_on() && g_slack[p]) {
        return true;                    /* kept for a host page: goes with its block (grp_move_out) */
    }
#endif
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

#ifdef NC_VM_GROUPS
/* A guest host page whose pages aren't one block of RAM (a state saved on a
 * 4 KiB host, pages moved for a contiguous block): its pages moved onto a
 * free block of RAM, when none is held where it is. False if it can't be. */
static bool movable_known(const NcVm *vm, uint32_t p);

/* known_too: pages whose address went out move too (a compaction's last
 * resort moved them already) */
static bool grp_repack(NcVm *vm, uint32_t hb, bool known_too)
{
    const uint32_t g = g_nc_grp, vp0 = hb * g, ram_pages = vm->ram_size / NC_PAGE;
    for (uint32_t i = 0; i < g; i++) {
        const uint32_t e = vm->pte[vp0 + i];
        if ((e & NC_PTE_VALID) &&
            (e / NC_PAGE >= ram_pages || !(known_too ? movable_known(vm, e / NC_PAGE) : movable(vm, e / NC_PAGE)))) {
            return false;
        }
    }
    uint32_t to = UINT32_MAX;           /* the highest free block of RAM (virtual memory goes high) */
    for (uint32_t b = ram_pages / g; to == UINT32_MAX && b-- > 0;) {
        uint32_t i = 0;
        while (i < g && !vm->page_used[b * g + i]) {
            i++;
        }
        if (i == g) {
            to = b * g;
        }
    }
    if (to == UINT32_MAX) {
        return false;
    }
    g_owner[to / g] = hb + 1;
    for (uint32_t i = 0; i < g; i++) {
        const uint32_t e = vm->pte[vp0 + i];
        if (!(e & NC_PTE_VALID)) {
            vm->page_used[to + i] = 1;  /* kept for the host page */
            g_slack[to + i] = 1;
            g_nslack++;
        } else if (!relocate(vm, e / NC_PAGE, to + i)) {
            return false;
        }
    }
    blk_apply(vm, hb);
    return true;
}

/* The host pages found in pieces packed again where they can be now, every
 * 50 ms at most (the CPU's thread, between blocks: a kernel entry) */
void nc_vm_grp_retry(NcVm *vm)
{
    if (!__atomic_load_n(&g_npend, __ATOMIC_ACQUIRE)) {
        return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    if (now - g_retry_last < 50000000ull) {
        return;
    }
    g_retry_last = now;
    const uint32_t ram_pages = vm->ram_size / NC_PAGE;
    for (unsigned i = 0; i < 32; i++) {
        const uint32_t v = __atomic_load_n(&g_pend[i], __ATOMIC_ACQUIRE);
        if (!v) {
            continue;
        }
        const uint32_t hb = v - 1;
        uint32_t base = 0;
        bool any, beyond = false;
        const bool fits = blk_base(vm, hb, &base, &any);
        for (uint32_t k = 0; k < g_nc_grp; k++) {
            const uint32_t e = vm->pte[hb * g_nc_grp + k];
            beyond |= (e & NC_PTE_VALID) && e / NC_PAGE >= ram_pages;
        }
        bool done = fits || !any || beyond;
        if (!done && grp_repack(vm, hb, false)) {
            done = true;
            if (g_repacked_logged++ < 8) {
                nc_log("xbased-native", "vm: guest %08x..%08x one block of RAM again (first 8 logged)", hb << g_hshift,
                       ((hb + 1) << g_hshift) - 1);
            }
        }
        if (done) {
            __atomic_store_n(&g_pend[i], 0, __ATOMIC_RELEASE);
            __atomic_fetch_sub(&g_npend, 1, __ATOMIC_RELEASE);
        }
    }
}

/* Why a host page's guest pages can or can't move, one letter each: m
 * movable, - none, h not RAM, k its address went out (K: at its place in a
 * block of RAM, grp_build_around), p locked, n no access, f other PTE flags,
 * r mapped at another address first */
static void grp_page_letters(const NcVm *vm, uint32_t hb, char *why)
{
    const uint32_t vp0 = hb * g_nc_grp, ram_pages = vm->ram_size / NC_PAGE;
    uint32_t k = 0;
    for (; k < g_nc_grp && k < 16; k++) {
        const uint32_t e = vm->pte[vp0 + k], q = e / NC_PAGE;
        why[k] = !(e & NC_PTE_VALID) ? '-' : q >= ram_pages ? 'h'
               : vm->pin[q] == NC_PIN_KNOWN ? (q % g_nc_grp == k ? 'K' : 'k') : vm->pin[q] ? 'p'
               : g_na && g_na[q] ? 'n' : e != ((q * NC_PAGE) | NC_PTE_VALID) ? 'f'
               : vm->rmap[q] != (vp0 + k) * NC_PAGE ? 'r' : 'm';
    }
    why[k] = 0;
}

/* A host page whose pages that can't move already sit each at its own place
 * in one block of RAM (a lone one in a state saved on a 4 KiB host: 1 in 4):
 * its other pages moved in around them, what that block held moved out
 * first. False, nothing moved, if it can't be. */
static bool grp_build_around(NcVm *vm, uint32_t hb)
{
    const uint32_t g = g_nc_grp, vp0 = hb * g, ram_pages = vm->ram_size / NC_PAGE;
    uint32_t base = UINT32_MAX, need = 0;
    for (uint32_t i = 0; i < g; i++) {
        const uint32_t e = vm->pte[vp0 + i], q = e / NC_PAGE;
        if (!(e & NC_PTE_VALID)) {
            continue;
        }
        if (q >= ram_pages) {
            return false;
        }
        if (!movable(vm, q)) {
            if (q % g != i || (base != UINT32_MAX && base != q - i)) {
                return false;
            }
            base = q - i;
        }
    }
    if (base == UINT32_MAX || g_owner[base / g]) {
        return false;                   /* (all movable: grp_repack's; or that block is another's) */
    }
    /* what's in the block's other places: free, or a page that can move out */
    for (uint32_t i = 0; i < g; i++) {
        const uint32_t e = vm->pte[vp0 + i], t = base + i;
        if ((e & NC_PTE_VALID) && e / NC_PAGE == t) {
            continue;
        }
        if (vm->page_used[t] && (!movable(vm, t) || g_slack[t])) {
            return false;
        }
        need += vm->page_used[t];
    }
    uint32_t free_pages = 0;
    for (uint32_t q = ram_pages; q-- > 0 && free_pages < need;) {
        free_pages += q / g != base / g && takes_move(vm, q);
    }
    if (free_pages < need) {
        return false;
    }
    for (uint32_t i = 0; i < g; i++) {
        const uint32_t e = vm->pte[vp0 + i], t = base + i;
        if ((e & NC_PTE_VALID) && e / NC_PAGE == t) {
            continue;
        }
        if (vm->page_used[t]) {
            uint32_t to = ram_pages;
            while (to-- > 0 && (to / g == base / g || !takes_move(vm, to))) {
            }
            if (to == UINT32_MAX || !relocate(vm, t, to)) {
                return false;           /* (what moved so far stays moved: still correct) */
            }
        }
        const uint32_t e2 = vm->pte[vp0 + i];
        if (!(e2 & NC_PTE_VALID)) {
            vm->page_used[t] = 1;       /* kept for the host page */
            g_slack[t] = 1;
            g_nslack++;
        } else if (!relocate(vm, e2 / NC_PAGE, t)) {
            return false;
        }
    }
    g_owner[base / g] = hb + 1;
    blk_apply(vm, hb);
    return true;
}

/* After a state's VM came back: nothing kept from this boot (the state's own
 * allocation map is in), its host pages made whole where they can be. */
void nc_vm_grp_loaded(NcVm *vm)
{
    if (!grp_on()) {
        return;
    }
    memset(g_slack, 0, nc_vm_backing(vm) / NC_PAGE);
    memset(g_owner, 0, (nc_vm_backing(vm) / NC_PAGE / g_nc_grp + 1) * sizeof(*g_owner));
    g_nslack = 0;
    uint32_t moved = 0, left = 0;
    /* Virtual memory below the views of RAM, then the host pages above them
     * that map RAM page by page (the threads' stacks at d0000000), found
     * through the pages' own addresses (rmap: the views have none). */
    const uint32_t below = NC_CONTIG_WINDOW >> g_hshift, ram_pages = vm->ram_size / NC_PAGE;
    uint8_t *above = calloc(((1u << (32 - g_hshift)) - below + 7) / 8, 1);
    uint32_t p = 0;
    for (uint32_t hb = 0;; hb++) {
        if (hb >= below) {
            /* the next host page above that a page of RAM maps, each once */
            hb = UINT32_MAX;
            while (above && p < ram_pages && hb == UINT32_MAX) {
                const uint32_t va = vm->rmap[p], h = va >> g_hshift;
                if (va >= NC_CONTIG_WINDOW && vm->pte[va / NC_PAGE] == ((p * NC_PAGE) | NC_PTE_VALID) &&
                    !(above[(h - below) / 8] & (1u << ((h - below) % 8)))) {
                    above[(h - below) / 8] |= (uint8_t)(1u << ((h - below) % 8));
                    hb = h;
                }
                p++;
            }
            if (hb == UINT32_MAX) {
                break;
            }
        }
        uint32_t base = 0;
        bool any;
        const bool fits = blk_base(vm, hb, &base, &any);
        if (!any) {
            continue;
        }
        if (fits) {
            /* one block already: its free pages kept for it */
            if ((uint64_t)base + (1u << g_hshift) <= vm->ram_size && !g_owner[base >> g_hshift]) {
                g_owner[base >> g_hshift] = hb + 1;
                for (uint32_t p = base / NC_PAGE; p < base / NC_PAGE + g_nc_grp; p++) {
                    if (!vm->page_used[p]) {
                        vm->page_used[p] = 1;
                        g_slack[p] = 1;
                        g_nslack++;
                    }
                }
            }
            blk_apply(vm, hb);
            continue;
        }
        if (grp_repack(vm, hb, false) || grp_build_around(vm, hb)) {
            moved++;
        } else {
            if (left < 8) {
                char why[17];
                grp_page_letters(vm, hb, why);
                nc_log("xbased-native", "vm: state's guest %08x..%08x left in pieces (%s; first 8 logged)",
                       hb << g_hshift, ((hb + 1) << g_hshift) - 1, why);
            }
            left++;
        }
    }
    free(above);
    nc_log("xbased-native", "vm: state's host pages made whole: %u moved, %u left as they are", moved, left);
}

/* The allocation map as a state keeps it: the pages kept for host pages free
 * (a 4 KiB host's boot has none) */
void nc_vm_grp_save_used(const NcVm *vm, uint8_t *out, uint32_t pages)
{
    for (uint32_t p = 0; p < pages; p++) {
        out[p] = grp_on() && g_slack[p] ? 0 : vm->page_used[p];
    }
}

/* A free page or block of RAM (host page) outside [w0, w1): from the top
 * (below the top reserve, then in it) or the bottom. */
static uint32_t grp_free_at(const NcVm *vm, uint32_t w0, uint32_t w1, uint32_t n, bool high)
{
    const uint32_t count = vm->ram_size / NC_PAGE / n;
    const uint32_t tr = NC_TOP_RESERVE / NC_PAGE / n, below = tr < count ? count - tr : count;
    for (int pass = 0; pass < (high ? 2 : 1); pass++) {
        const uint32_t lo = high && pass == 0 ? 0 : high ? below : 0, hi = high && pass == 0 ? below : count;
        for (uint32_t k = 0; k < hi - lo; k++) {
            const uint32_t b = high ? hi - 1 - k : lo + k;
            if (b * n < w1 && (b + 1) * n > w0) {
                continue;
            }
            uint32_t i = 0;
            while (i < n && takes_move(vm, b * n + i)) {
                i++;
            }
            if (i == n) {
                return b * n;
            }
        }
    }
    return UINT32_MAX;
}

/* The used pages of RAM pages [w0, w0 + n) moved out of the way (a
 * contiguous block's window): each block of RAM a guest host page maps whole
 * to a free block, its kept pages with it; page by page otherwise (that host
 * page then faults). */
/* Host pages grp_move_out left in pieces (pages of theirs moved one at a
 * time: no longer one block of RAM, so every access to them the host's,
 * 10 million in MvC2's first minutes): packed again by grp_repack_split once
 * the window they left is taken. */
static uint32_t g_split[64];
static unsigned g_nsplit;
static bool g_split_known;

static void grp_repack_split(NcVm *vm)
{
    for (unsigned i = 0; i < g_nsplit; i++) {
        const bool packed = grp_repack(vm, g_split[i], g_split_known);
        if (!packed) {
            blk_apply(vm, g_split[i]);      /* (as it is: logged, counted) */
        }
        if (g_split_logged++ < 8) {
            char why[17];
            grp_page_letters(vm, g_split[i], why);
            nc_log("xbased-native", "vm: guest %08x..%08x, its pages moved one at a time for a contiguous block: %s "
                   "(%s; first 8 logged)", g_split[i] << g_hshift, ((g_split[i] + 1) << g_hshift) - 1,
                   packed ? "one block of RAM again" : "left in pieces", why);
        }
    }
    g_nsplit = 0;
}

static bool grp_move_out(NcVm *vm, uint32_t w0, uint32_t n, bool high, bool known_too, uint32_t *moved)
{
    const uint32_t g = g_nc_grp, hsz = 1u << g_hshift, w1 = w0 + n;
    bool ok = true;
    g_moving = true;
    g_split_known = known_too;
    for (uint32_t b = w0 / g; ok && b * g < w1; b++) {
        bool need = false, whole = true;
        uint32_t hb = UINT32_MAX;
        for (uint32_t i = 0; i < g; i++) {
            const uint32_t p = b * g + i;
            need |= p >= w0 && p < w1 && vm->page_used[p];
            if (!vm->page_used[p] || g_slack[p]) {
                continue;
            }
            const uint32_t va = vm->rmap[p];
            if (!(known_too ? movable_known(vm, p) : movable(vm, p)) || ((va & (hsz - 1)) / NC_PAGE) != i ||
                (hb != UINT32_MAX && va >> g_hshift != hb)) {
                whole = false;
                break;
            }
            hb = va >> g_hshift;
        }
        if (!need) {
            continue;
        }
        const uint32_t to = whole ? grp_free_at(vm, w0 / g * g, (w1 + g - 1) / g * g, g, high) : UINT32_MAX;
        if (to != UINT32_MAX) {
            for (uint32_t i = 0; ok && i < g; i++) {
                const uint32_t p = b * g + i, q = to + i;
                if (g_slack[p]) {
                    g_slack[p] = 0;
                    vm->page_used[p] = 0;
                    g_slack[q] = 1;
                    vm->page_used[q] = 1;
                } else if (vm->page_used[p]) {
                    ok = relocate(vm, p, q);
                    (*moved)++;
                }
            }
            const uint32_t owner = hb != UINT32_MAX ? hb + 1 : g_owner[b];
            g_owner[b] = 0;
            g_owner[to / g] = owner;
            if (owner) {
                g_moving = false;
                blk_apply(vm, owner - 1);
                g_moving = true;
            }
            continue;
        }
        for (uint32_t i = 0; ok && i < g; i++) {
            const uint32_t p = b * g + i;
            if (p < w0 || p >= w1 || !vm->page_used[p]) {
                continue;
            }
            if (g_slack[p]) {
                g_slack[p] = 0;                 /* its host page's page not mapped faults from here on */
                vm->page_used[p] = 0;
                g_nslack--;
                if (g_owner[b]) {
                    blk_apply(vm, g_owner[b] - 1);
                }
                continue;
            }
            const uint32_t q = grp_free_at(vm, w0, w1, 1, high);
            const uint32_t split = vm->rmap[p] >> g_hshift;
            ok = q != UINT32_MAX && relocate(vm, p, q);
            (*moved)++;
            unsigned k = 0;
            while (k < g_nsplit && g_split[k] != split) {
                k++;
            }
            if (ok && k == g_nsplit && g_nsplit < sizeof(g_split) / sizeof(g_split[0])) {
                g_split[g_nsplit++] = split;
            }
        }
    }
    g_moving = false;
    return ok;
}

/* Contiguous windows that keep host pages whole first (g_avoid_cuts, set by
 * the callers' first try): a window whose edge cuts through a host page
 * with pages of it inside and one outside that can't move would leave that
 * host page in pieces for good (MvC2's 00594000: three pages moved out,
 * the fourth locked), every access to it the host's. *at: that page. */
static bool g_avoid_cuts;

static bool grp_cuts(const NcVm *vm, uint32_t w0, uint32_t n, bool known_too, uint32_t *at)
{
    const uint32_t g = g_nc_grp, w1 = w0 + n, edge[2] = {w0 / g, (w1 - 1) / g};
    for (int k = 0; k < 2; k++) {
        if (k && edge[1] == edge[0]) {
            break;
        }
        bool in = false, fixed = false;
        for (uint32_t i = 0; i < g; i++) {
            const uint32_t q = edge[k] * g + i;
            if (!vm->page_used[q] || g_slack[q]) {
                continue;
            }
            if (q >= w0 && q < w1) {
                in = true;
            } else if (!(known_too ? movable_known(vm, q) : movable(vm, q))) {
                fixed = true;
                *at = q;
            }
        }
        if (in && fixed) {
            return true;
        }
    }
    return false;
}
#endif

uint32_t nc_vm_settle_low(NcVm *vm, uint32_t pa)
{
    const uint32_t q = pa / NC_PAGE;
    if (pa >= vm->ram_size || !movable(vm, q)) {
        return pa;
    }
#ifdef NC_VM_GROUPS
    if (grp_on()) {
        return pa;                      /* (its host page's other pages stay: whole blocks move, grp_move_out) */
    }
#endif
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
#ifdef NC_VM_GROUPS
    if (grp_on() && g_slack[p]) {
        return true;
    }
#endif
    const uint32_t va = vm->rmap[p];
    return va && (!vm->pin[p] || vm->pin[p] == NC_PIN_KNOWN) && !(g_na && g_na[p]) &&
           vm->pte[va / NC_PAGE] == ((p * NC_PAGE) | NC_PTE_VALID);
}

static uint32_t compact(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *moved,
                        bool known_too);

uint32_t nc_vm_alloc_phys_compact(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *moved)
{
#ifdef NC_VM_GROUPS
    g_avoid_cuts = grp_on();
    uint32_t pa = compact(vm, len, lo, hi, align, moved, false);
    g_avoid_cuts = false;
    if (pa == UINT32_MAX && grp_on()) {
        pa = compact(vm, len, lo, hi, align, moved, false);
    }
    return pa != UINT32_MAX || !grp_on() || !grp_unslack(vm) ? pa : compact(vm, len, lo, hi, align, moved, false);
#else
    return compact(vm, len, lo, hi, align, moved, false);
#endif
}

uint32_t nc_vm_alloc_phys_compact_known(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align,
                                        uint32_t *moved)
{
#ifdef NC_VM_GROUPS
    g_avoid_cuts = grp_on();
    uint32_t pa = compact(vm, len, lo, hi, align, moved, true);
    g_avoid_cuts = false;
    if (pa == UINT32_MAX && grp_on()) {
        pa = compact(vm, len, lo, hi, align, moved, true);
    }
    return pa != UINT32_MAX || !grp_on() || !grp_unslack(vm) ? pa : compact(vm, len, lo, hi, align, moved, true);
#else
    return compact(vm, len, lo, hi, align, moved, true);
#endif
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
#ifdef NC_VM_GROUPS
        uint32_t cut;
        if (ok && g_avoid_cuts && grp_cuts(vm, (uint32_t)s, pages, known_too, &cut)) {
            ok = false;
        }
#endif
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
#ifdef NC_VM_GROUPS
    if (grp_on()) {
        if (!grp_move_out(vm, best, pages, false, known_too, moved)) {
            return UINT32_MAX;
        }
    } else
#endif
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
#ifdef NC_VM_GROUPS
    grp_repack_split(vm);
#endif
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
#ifdef NC_VM_GROUPS
static uint32_t alloc_phys_top(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *moved);

uint32_t nc_vm_alloc_phys_top(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *moved)
{
    g_avoid_cuts = grp_on();
    uint32_t pa = alloc_phys_top(vm, len, lo, hi, align, moved);
    g_avoid_cuts = false;
    if (pa == UINT32_MAX && grp_on()) {
        pa = alloc_phys_top(vm, len, lo, hi, align, moved);
    }
    return pa != UINT32_MAX || !grp_on() || !grp_unslack(vm) ? pa : alloc_phys_top(vm, len, lo, hi, align, moved);
}

static uint32_t alloc_phys_top(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *moved)
#else
uint32_t nc_vm_alloc_phys_top(NcVm *vm, uint32_t len, uint32_t lo, uint32_t hi, uint32_t align, uint32_t *moved)
#endif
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
#ifdef NC_VM_GROUPS
            uint32_t cut;
            if (!g_avoid_cuts || !grp_cuts(vm, p, pages, false, &cut)) {
                break;
            }
            i = cut / g_nc_grp * g_nc_grp + 1 - p;     /* (u: its host page's first, modulo 2^32) */
#else
            break;
#endif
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
#ifdef NC_VM_GROUPS
    if (grp_on()) {
        if (used && !grp_move_out(vm, p, pages, true, false, moved)) {
            return UINT32_MAX;
        }
        used = 0;
    }
#endif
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
#ifdef NC_VM_GROUPS
    grp_repack_split(vm);
#endif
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
#ifdef NC_VM_GROUPS
    if (p == UINT32_MAX && grp_on() && grp_unslack(vm)) {
        p = smallest_run(vm, first, last, pages, &run);
    }
#endif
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
#ifdef NC_VM_GROUPS
    return (free_pages(vm) + g_nslack) * NC_PAGE;   /* (the pages kept for host pages are the guest's free ones) */
#else
    return free_pages(vm) * NC_PAGE;
#endif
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
#ifdef NC_VM_GROUPS
        if (grp_on() && !pa_out) {
            pa = nc_vm_alloc_phys_va(vm, va + done, piece, &piece);
        } else
#endif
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

/* The run's end (vm.h): last of the core's parts, after everything that
 * reached guest memory has stopped. */
void nc_vm_end(NcVm *vm)
{
    /* Every guest mapping goes; the address space stays the process's. */
#ifdef _WIN32
    nc_vmos_end(vm);
#else
    if (vm->phys) {
        munmap(vm->phys, nc_vm_backing(vm));    /* (the hidden memory's mirror inside it too) */
    }
    if (g_resv && mmap(g_resv, g_resv_len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) !=
                      (void *)g_resv) {
        nc_log("xbased-native", "vm: the guest's address space couldn't be emptied: %s", strerror(errno));
    }
    if (g_ram_fd >= 0) {
#if defined(__APPLE__)
        close(g_ram_fd);
        g_ram_fd = -1;
#else
        if (ftruncate(g_ram_fd, 0) != 0) {
            /* (its pages can't go: a new one for the next run) */
            close(g_ram_fd);
            g_ram_fd = -1;
        }
#endif
    }
#endif
    free(vm->page_used);
    free(vm->pte);
    free(vm->rmap);
    free(vm->wp);
    free(vm->pin);
    free(g_na);
    free(g_ro);
    g_na = NULL;
    g_ro = NULL;
    g_twice_logged = g_unmapped_logged = g_freed_logged = 0;
#ifdef NC_VM_GROUPS
    free(g_hw);
    free(g_bpa);
    free(g_bprot);
    free(g_bbusy);
    free(g_bhot);
    free(g_slack);
    free(g_owner);
    free(g_win);
    g_hw = NULL;
    g_bpa = NULL;
    g_bprot = NULL;
    g_bbusy = NULL;
    g_bhot = NULL;
    g_slack = NULL;
    g_owner = NULL;
    g_win = NULL;
    g_nc_grp = 1;
    g_hshift = 12;
    g_nslack = 0;
    g_nc_grp_misfit = 0;
    g_moving = false;
    memset(g_pend, 0, sizeof(g_pend));
    g_npend = 0;
    memset(g_split, 0, sizeof(g_split));
    g_nsplit = 0;
    g_split_known = false;
    g_avoid_cuts = false;
    g_misfit_logged = g_repacked_logged = g_split_logged = 0;
    g_retry_last = 0;
#endif
    /* the hooks the run's modules set (the HLE's dirty tracking, its and the
     * APU's grow hooks): theirs to set again */
    nc_vm_write_hook = NULL;
    nc_vm_read_hook = NULL;
    nc_vm_free_hook = NULL;
    nc_vm_short_hook = NULL;
    memset(&nc_vm_dma, 0, sizeof(nc_vm_dma));
    memset(nc_vm_grow_hooks, 0, sizeof(nc_vm_grow_hooks));
    nc_vm_why = NULL;
    memset(vm, 0, sizeof(*vm));
    vm->ram_fd = -1;
}
