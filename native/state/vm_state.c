/*
 * xbased native core — guest memory in a savestate: RAM (RAM) and the page
 * tables over it (VM).
 */
#include "native/core/vm.h"
#include "native/kernel/kernel.h"

#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>      /* sysconf */
#include <zlib.h>

typedef struct NcRamState {
    uint32_t ram_size, block;
} NcRamState;

typedef struct NcVmState {
    uint32_t ram_size, nruns;
} NcVmState;

typedef struct NcVmRun {
    uint32_t va, pa, pages;
} NcVmRun;

#define NC_DEF_SECTION RAM
#define NC_DEF_FILE "native/state/ram.def"
#include "native/state/def.h"
#undef NC_DEF_SECTION
#undef NC_DEF_FILE
#define NC_DEF_SECTION VM
#define NC_DEF_FILE "native/state/vm.def"
#include "native/state/def.h"
#include "native/state/sections.h"

#define RAM_BLOCK 0x10000u

enum { BLK_ZERO = 0, BLK_DEFLATE = 1, BLK_STORED = 2 };

static bool all_zero(const uint8_t *p, size_t n)
{
    const uint64_t *q = (const uint64_t *)p;
    for (size_t i = 0; i < n / 8; i++) {
        if (q[i]) {
            return false;
        }
    }
    return true;
}

/* A run of RAM's blocks, encoded into its own buffer as the section holds
 * them: the runs one after another are the section. */
typedef struct RamPart {
    const uint8_t *ram;
    uint32_t from, to;                  /* byte offsets */
    uint32_t again, again_len;          /* the hidden memory's 27-bit view, stored where it is */
    NcBuf out;
    uint32_t zero, deflated;
    uint64_t bytes;
    pthread_t th;
    bool started;
} RamPart;

static void *ram_part(void *arg)
{
    RamPart *rp = arg;
    uint8_t *z = malloc(compressBound(RAM_BLOCK));
    if (!z) {
        rp->out.fail = true;
        return NULL;
    }
    for (uint32_t off = rp->from; off < rp->to; off += RAM_BLOCK) {
        const uint8_t *p = rp->ram + off;
        if (off - rp->again < rp->again_len || all_zero(p, RAM_BLOCK)) {
            nc_buf_u8(&rp->out, BLK_ZERO);
            rp->zero++;
            continue;
        }
        uLongf zl = compressBound(RAM_BLOCK);
        if (compress2(z, &zl, p, RAM_BLOCK, 1) == Z_OK && zl < RAM_BLOCK) {
            nc_buf_u8(&rp->out, BLK_DEFLATE);
            nc_buf_u32(&rp->out, (uint32_t)zl);
            nc_buf_put(&rp->out, z, zl);
            rp->bytes += zl;
            rp->deflated++;
        } else {
            nc_buf_u8(&rp->out, BLK_STORED);
            nc_buf_put(&rp->out, p, RAM_BLOCK);
            rp->bytes += RAM_BLOCK;
        }
    }
    free(z);
    return NULL;
}

/* The blocks are deflated in parts, one a thread, while the guest waits:
 * on one, they were most of Halo 2's save. As many
 * parts as the CPU has threads, 4 to 16 (#401: 4 before); the parts' runs
 * one after another are the same bytes whatever their number. */
#define RAM_PARTS 16

bool nc_ram_state_save(NcBuf *b)
{
    const NcVm *vm = nc_state_kernel()->vm;
    /* RAM, and the hidden memory past it once opened (vm.c nc_vm_shadow_open):
     * a state without hidden blocks is what it was */
    const NcRamState st = {vm->phys_end, RAM_BLOCK};
    nc_rec_put(b, &nc_rec_NcRamState, &st);
    const uint32_t nblk = vm->phys_end / RAM_BLOCK;
    const long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    const unsigned np = ncpu < 4 ? 4 : ncpu > RAM_PARTS ? RAM_PARTS : (unsigned)ncpu;
    RamPart parts[RAM_PARTS];
    memset(parts, 0, sizeof(parts));
    for (unsigned i = 0; i < np; i++) {
        parts[i].ram = vm->phys;
        parts[i].from = nblk * i / np * RAM_BLOCK;
        parts[i].to = nblk * (i + 1) / np * RAM_BLOCK;
        parts[i].again = nc_vm_shadow_mirror(vm);
        parts[i].again_len = vm->phys_end > vm->ram_size ? vm->shadow_size : 0;
        if (i) {
            parts[i].started = pthread_create(&parts[i].th, NULL, ram_part, &parts[i]) == 0;
        }
    }
    ram_part(&parts[0]);
    uint32_t zero = 0, deflated = 0;
    uint64_t bytes = 0;
    for (unsigned i = 0; i < np; i++) {
        if (i && parts[i].started) {
            pthread_join(parts[i].th, NULL);
        } else if (i) {
            ram_part(&parts[i]);                /* no thread: here */
        }
        nc_buf_put(b, parts[i].out.p, parts[i].out.len);
        b->fail |= parts[i].out.fail;
        nc_buf_free(&parts[i].out);
        zero += parts[i].zero;
        deflated += parts[i].deflated;
        bytes += parts[i].bytes;
    }
    nc_log("xbased-native-state", "RAM: %u MiB, %u blocks zero, %u deflated, %.1f MiB stored", vm->phys_end >> 20, zero,
           deflated, bytes / 1048576.0);
    return !b->fail;
}

bool nc_ram_state_load(NcRd *r, unsigned v)
{
    NcVm *vm = nc_state_kernel()->vm;
    NcRamState st = {0};
    nc_rec_get(r, &nc_rec_NcRamState, &st, v);
    const bool hidden = vm->shadow_size && st.ram_size == nc_vm_backing(vm);
    if ((st.ram_size != vm->ram_size && !hidden) || st.block != RAM_BLOCK || (hidden && !nc_vm_shadow_open(vm))) {
        nc_log("xbased-native-state", "RAM: the state's is %u MiB in %u-byte blocks, this one %u MiB", st.ram_size >> 20,
               st.block, vm->ram_size >> 20);
        return false;
    }
    for (uint32_t off = 0; off < st.ram_size; off += RAM_BLOCK) {
        uint8_t *p = vm->phys + off;
        const uint8_t kind = nc_rd_u8(r);
        if (kind == BLK_ZERO && hidden && off - nc_vm_shadow_mirror(vm) < vm->shadow_size) {
            continue;                   /* the hidden memory's 27-bit view: it comes where it is */
        } else if (kind == BLK_ZERO) {
            memset(p, 0, RAM_BLOCK);
        } else if (kind == BLK_DEFLATE) {
            const uint32_t zl = nc_rd_u32(r);
            const void *z = nc_rd_ptr(r, zl);
            uLongf out = RAM_BLOCK;
            if (!z || uncompress(p, &out, z, zl) != Z_OK || out != RAM_BLOCK) {
                return false;
            }
        } else if (kind == BLK_STORED) {
            if (!nc_rd_get(r, p, RAM_BLOCK)) {
                return false;
            }
        } else {
            return false;
        }
    }
    return !r->fail;
}

/* ------------------------------------------------------------------- VM */

/* the GPU window's length: RAM, twice on a 64 MiB console (vm.c) */
static uint64_t gpu_span(const NcVm *vm)
{
    return vm->ram_size < NC_GPU_APERTURE ? 2ull * vm->ram_size : vm->ram_size;
}

/* (the hidden memory's two views too, vm.c nc_vm_shadow_open) */
static bool in_window(const NcVm *vm, uint32_t va)
{
    return (va >= NC_CONTIG_WINDOW && va - NC_CONTIG_WINDOW < vm->ram_size) ||
           (va >= NC_GPU_WINDOW && va - NC_GPU_WINDOW < gpu_span(vm)) ||
           (vm->shadow_size && (va - (NC_CONTIG_WINDOW + vm->shadow_base) < vm->shadow_size ||
                                va - (NC_CONTIG_WINDOW + nc_vm_shadow_mirror(vm)) < vm->shadow_size));
}

/* [va, va + len) reaches into one of the two views of all of RAM: a state's
 * run never does (runs() leaves them out), and one that did would map other
 * pages where the kernel takes address and page for the same. */
static bool over_window(const NcVm *vm, uint32_t va, uint64_t len)
{
    const uint64_t end = (uint64_t)va + len, sw = (uint64_t)NC_CONTIG_WINDOW + vm->shadow_base;
    const uint64_t mw = (uint64_t)NC_CONTIG_WINDOW + nc_vm_shadow_mirror(vm);
    return (va < (uint64_t)NC_CONTIG_WINDOW + vm->ram_size && end > NC_CONTIG_WINDOW) ||
           (va < (uint64_t)NC_GPU_WINDOW + gpu_span(vm) && end > NC_GPU_WINDOW) ||
           (vm->shadow_size && ((va < sw + vm->shadow_size && end > sw) || (va < mw + vm->shadow_size && end > mw)));
}

/* The mappings outside the windows, as runs of pages mapped in order:
 * fn(run) each; returns how many. */
static uint32_t runs(const NcVm *vm, void (*fn)(void *ctx, const NcVmRun *run), void *ctx)
{
    uint32_t n = 0;
    NcVmRun run = {0, 0, 0};
    for (uint64_t page = 0; page <= (1ull << 32) / NC_PAGE; page++) {
        const uint32_t va = (uint32_t)(page * NC_PAGE);
        const uint32_t e = page < (1ull << 32) / NC_PAGE && !in_window(vm, va) ? vm->pte[page] : 0;
        const uint32_t pa = e & ~(NC_PAGE - 1);
        if (run.pages && (e & NC_PTE_VALID) && va == run.va + run.pages * NC_PAGE &&
            pa == run.pa + run.pages * NC_PAGE) {
            run.pages++;
            continue;
        }
        if (run.pages) {
            if (fn) {
                fn(ctx, &run);
            }
            n++;
        }
        run = (NcVmRun){va, pa, (e & NC_PTE_VALID) ? 1u : 0u};
    }
    return n;
}

static void put_run(void *ctx, const NcVmRun *run)
{
    nc_rec_put(ctx, &nc_rec_NcVmRun, run);
}

bool nc_vm_state_save(NcBuf *b)
{
    const NcVm *vm = nc_state_kernel()->vm;
    const NcVmState st = {vm->phys_end, runs(vm, NULL, NULL)};
    nc_rec_put(b, &nc_rec_NcVmState, &st);
    runs(vm, put_run, b);
    const uint32_t pages = vm->phys_end / NC_PAGE;
#if defined(__aarch64__)
    if (g_nc_grp > 1) {
        uint8_t *used = malloc(pages);
        if (!used) {
            return false;
        }
        nc_vm_grp_save_used(vm, used, pages);
        nc_buf_put(b, used, pages);
        free(used);
    } else
#endif
    nc_buf_put(b, vm->page_used, pages);
    nc_buf_put(b, vm->rmap, (size_t)pages * sizeof(uint32_t));
    nc_buf_put(b, vm->pin, pages);
    nc_log("xbased-native-state", "VM: %u runs mapped", st.nruns);
    return !b->fail;
}

static void unmap_run(void *ctx, const NcVmRun *run)
{
    nc_vm_unmap(ctx, run->va, run->pages * NC_PAGE);
}

bool nc_vm_state_load(NcRd *r, unsigned v)
{
    NcVm *vm = nc_state_kernel()->vm;
    NcVmState st = {0};
    nc_rec_get(r, &nc_rec_NcVmState, &st, v);
    if (st.ram_size != vm->ram_size && !(vm->shadow_size && st.ram_size == nc_vm_backing(vm) &&
                                         nc_vm_shadow_open(vm))) {
        return false;
    }
    /* what this boot mapped goes; the state's mappings come back */
    runs(vm, unmap_run, vm);
    for (uint32_t i = 0; i < st.nruns; i++) {
        NcVmRun run = {0};
        nc_rec_get(r, &nc_rec_NcVmRun, &run, v);
        if (r->fail || !run.pages || run.pages > vm->ram_size / NC_PAGE ||
            over_window(vm, run.va, (uint64_t)run.pages * NC_PAGE) ||
            !nc_vm_map(vm, run.va, run.pa, run.pages * NC_PAGE)) {
            return false;
        }
    }
    const uint32_t pages = st.ram_size / NC_PAGE;
    nc_rd_get(r, vm->page_used, pages);
    nc_rd_get(r, vm->rmap, (size_t)pages * sizeof(uint32_t));
    nc_rd_get(r, vm->pin, pages);
    nc_log("xbased-native-state", "VM: %u runs mapped", st.nruns);
#if defined(__aarch64__)
    if (!r->fail) {
        nc_vm_grp_loaded(vm);
    }
#endif
    return !r->fail;
}
