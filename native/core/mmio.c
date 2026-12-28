/*
 * xbased native core — device MMIO through fault decoding (mmio.h): the
 * faulting host instruction replayed (cpu/x64emu.h) against the device.
 * On arm64 it is decoded here: guest memory is reached with ordinary
 * loads and stores, and the fault address is the access address, so only
 * the transfer (size, direction, extension, register) needs decoding.
 */
#include "native/core/devenv.h"
#include "native/core/mmio.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <stdio.h>
#include <ucontext.h>
#include <unistd.h>

#define MAX_DEVS  16
#define MAX_SITES 1024
#define LOG_FIRST 400

static NcMmioDev g_devs[MAX_DEVS];
static unsigned g_ndevs;

static struct {
    uint32_t addr;
    bool write;
    uint32_t count;
    uint64_t last;
} g_sites[MAX_SITES];
static unsigned g_logged;
static uint64_t g_total;
static uint64_t g_other;       /* accesses whose site found no slot in a few probes */
static unsigned g_unreplayed;  /* host instructions that couldn't be replayed, logged (the first 16) */

void nc_mmio_register(const NcMmioDev *dev)
{
    if (g_ndevs < MAX_DEVS) {
        g_devs[g_ndevs++] = *dev;
    }
}

static const NcMmioDev *dev_at(uint32_t addr)
{
    for (unsigned i = 0; i < g_ndevs; i++) {
        if (addr - g_devs[i].base < g_devs[i].size) {
            return !g_devs[i].owns || g_devs[i].owns(g_devs[i].opaque, addr - g_devs[i].base) ? &g_devs[i] : NULL;
        }
    }
    return NULL;
}

/* The per-site tally (nc_mmio_dump_stats), a few probes at most: with the
 * table full (the APU's voice registers alone fill it), each access probed
 * all 1024 slots, a fifth of Crimson Sea's guest thread in push-buffer mode
 * (its trap handler's ~110k register accesses a second). */
#define SITE_PROBES 8

static void count(uint32_t addr, bool write, uint64_t value)
{
    unsigned h = ((addr ^ write) * 2654435761u) % MAX_SITES;
    for (unsigned n = 0; n < SITE_PROBES; n++, h = (h + 1) % MAX_SITES) {
        if (!g_sites[h].count || (g_sites[h].addr == addr && g_sites[h].write == write)) {
            g_sites[h].addr = addr;
            g_sites[h].write = write;
            g_sites[h].count++;
            g_sites[h].last = value;
            return;
        }
    }
    g_other++;
}

/* An access to dev's window at off. A device is handed only what is inside
 * its window: it indexes its registers with the offset. An access that
 * reaches past an end of the window (a dword at its last two bytes, or one
 * that begins below it) went to the device whole, and a register file was
 * read and written past its end. Of such an access the bytes inside go to
 * the device one at a time; the rest are no device's: they read as ones and
 * writes to them go nowhere. So do sizes a device isn't asked for (3, 5-7). */
static uint64_t dev_read(const NcMmioDev *dev, uint32_t off, unsigned bytes)
{
    if (off < dev->size && bytes <= dev->size - off && bytes <= 8 && !(bytes & (bytes - 1))) {
        return dev->read(dev->opaque, off, bytes);
    }
    uint64_t v = 0;
    for (unsigned i = 0; i < bytes && i < 8; i++) {
        const uint32_t o = off + i;
        v |= (o < dev->size ? dev->read(dev->opaque, o, 1) & 0xFF : 0xFFull) << (8 * i);
    }
    return v;
}

static void dev_write(const NcMmioDev *dev, uint32_t off, uint64_t v, unsigned bytes)
{
    if (off < dev->size && bytes <= dev->size - off && bytes <= 8 && !(bytes & (bytes - 1))) {
        dev->write(dev->opaque, off, v, bytes);
        return;
    }
    for (unsigned i = 0; i < bytes && i < 8; i++) {
        const uint32_t o = off + i;
        if (o < dev->size) {
            dev->write(dev->opaque, o, (v >> (8 * i)) & 0xFF, 1);
        }
    }
}

#if defined(__aarch64__)
#include "native/core/fault_a64.h"

/* The transfer a load/store instruction makes: one or two elements (LDP/STP)
 * of `bytes` each (16 for a Q register), and the base register writeback of
 * the pre- and post-indexed forms. */
typedef struct Access {
    unsigned bytes, count;
    bool store, sign, to64, fp, prefetch;
    unsigned rt, rt2, rn;
    int wb;        /* 0 none, 1 post-index, 2 pre-index */
    int64_t imm;   /* writeback amount; for pairs also the offset of the first element */
    bool multi;       /* LD1/ST1: count registers from rt on, post-index by Rm (31: imm) */
    unsigned rm;
} Access;

static int64_t sext(uint64_t v, unsigned bits)
{
    return (int64_t)(v << (64 - bits)) >> (64 - bits);
}

/* LDR/STR family (single register). */
static bool decode_single(uint32_t insn, Access *a)
{
    const bool imm12 = (insn & 0x3b000000u) == 0x39000000u;
    const bool regoff = (insn & 0x3b200c00u) == 0x38200800u;
    const bool unscaled = (insn & 0x3b200c00u) == 0x38000000u;
    const bool post = (insn & 0x3b200c00u) == 0x38000400u;
    const bool pre = (insn & 0x3b200c00u) == 0x38000c00u;
    if (!imm12 && !regoff && !unscaled && !post && !pre) {
        return false;
    }
    const unsigned size = insn >> 30, opc = (insn >> 22) & 3;
    memset(a, 0, sizeof(*a));
    a->count = 1;
    a->rt = insn & 31;
    a->rn = (insn >> 5) & 31;
    if (post || pre) {
        a->wb = post ? 1 : 2;
        a->imm = sext((insn >> 12) & 0x1ff, 9);
    }
    a->fp = (insn >> 26) & 1;
    if (a->fp) {
        if (opc & 2) {
            if (size != 0) {
                return false;
            }
            a->bytes = 16; /* Q */
            a->store = opc == 2;
            return true;
        }
        a->bytes = 1u << size;
        a->store = opc == 0;
        return true;
    }
    a->bytes = 1u << size;
    switch (opc) {
    case 0:
        a->store = true;
        break;
    case 1:
        a->to64 = size == 3;
        break;
    case 2:
        if (size == 3) {
            a->prefetch = true;
        } else {
            a->sign = a->to64 = true;
        }
        break;
    default:
        if (size >= 2) {
            return false;
        }
        a->sign = true;
        break;
    }
    return true;
}

/* LDP/STP/LDNP/STNP/LDPSW: opc 101 V 0 idx L imm7 Rt2 Rn Rt. */
static bool decode_pair(uint32_t insn, Access *a)
{
    if ((insn & 0x3a000000u) != 0x28000000u) {
        return false;
    }
    const unsigned opc = insn >> 30, idx = (insn >> 23) & 3;
    memset(a, 0, sizeof(*a));
    a->count = 2;
    a->fp = (insn >> 26) & 1;
    a->store = !((insn >> 22) & 1);
    a->rt = insn & 31;
    a->rt2 = (insn >> 10) & 31;
    a->rn = (insn >> 5) & 31;
    if (a->fp) {
        if (opc == 3) {
            return false;
        }
        a->bytes = 4u << opc; /* S, D, Q */
    } else {
        if (opc == 3 || (opc == 1 && a->store)) {
            return false;
        }
        a->bytes = opc == 2 ? 8 : 4;
        a->sign = a->to64 = opc == 1; /* LDPSW */
        a->to64 |= opc == 2;
    }
    a->imm = sext((insn >> 15) & 0x7f, 7) * (int64_t)a->bytes;
    a->wb = idx == 1 ? 1 : idx == 3 ? 2 : 0;
    return true;
}

static bool decode(uint32_t insn, Access *a)
{
    return decode_single(insn, a) || decode_pair(insn, a);
}

bool nc_mmio_fault(const NcVm *vm, const siginfo_t *info, void *ucontext)
{
    const uint64_t guest = nc_vm_guest_of(vm, info->si_addr);
    if (guest == UINT64_MAX) {
        return false;
    }
    const NcMmioDev *dev = dev_at((uint32_t)guest);
    if (!dev) {
        return false;
    }
    ucontext_t *uc = ucontext;
    NcA64Mc *mc = nc_a64_mc(uc);
    Access a;
    const uint32_t insn = *(const uint32_t *)(uintptr_t)mc->pc;
    if (!decode(insn, &a)) {
        if (g_unreplayed++ < 16) {
            nc_log("xbased-native-mmio", "%s %08x: the host instruction at %p isn't one to replay (%08x)", dev->name,
                   (uint32_t)guest, (const void *)(uintptr_t)mc->pc, insn);
        }
        return false;
    }
    if (a.prefetch) {
        mc->pc += 4;
        return true;
    }
    __uint128_t *fp = a.fp ? nc_a64_vregs(uc) : NULL;
    if (a.fp && !fp) {
        return false;
    }
    /* The first element's guest address: the fault address, except for pairs
     * (either element may be the one that faulted): from the base register. */
    uint64_t *rn = a.rn == 31 ? (uint64_t *)&mc->sp : (uint64_t *)&mc->regs[a.rn];
    uint32_t first = (uint32_t)guest;
    if (a.count == 2) {
        const uint64_t host = *rn + (a.wb == 1 ? 0 : a.imm);
        const uint64_t g = nc_vm_guest_of(vm, (void *)(uintptr_t)host);
        if (g == UINT64_MAX) {
            return false;
        }
        first = (uint32_t)g;
    }
    uint64_t v = 0;
    for (unsigned e = 0; e < a.count; e++) {
        const unsigned rt = e ? a.rt2 : a.rt;
        const uint32_t off = first + e * a.bytes - dev->base;
        if (a.bytes == 16) {
            if (a.store) {
                const __uint128_t q = fp[rt];
                dev_write(dev, off, (uint64_t)q, 8);
                dev_write(dev, off + 8, (uint64_t)(q >> 64), 8);
                v = (uint64_t)q;
            } else {
                const uint64_t lo = dev_read(dev, off, 8), hi = dev_read(dev, off + 8, 8);
                fp[rt] = (__uint128_t)lo | ((__uint128_t)hi << 64);
                v = lo;
            }
            continue;
        }
        const uint64_t mask = a.bytes < 8 ? (1ull << (8 * a.bytes)) - 1 : ~0ull;
        if (a.store) {
            v = (a.fp ? (uint64_t)fp[rt] : rt == 31 ? 0 : mc->regs[rt]) & mask;
            dev_write(dev, off, v, a.bytes);
        } else {
            v = dev_read(dev, off, a.bytes) & mask;
            if (a.fp) {
                fp[rt] = (__uint128_t)v;
            } else if (rt != 31) {
                uint64_t r = v;
                if (a.sign) {
                    const int64_t sv = sext(v, 8 * a.bytes);
                    r = a.to64 ? (uint64_t)sv : (uint32_t)sv;
                }
                mc->regs[rt] = r;
            }
        }
    }
    if (a.wb) {
        *rn += a.imm;
    }
    mc->pc += 4;

    g_total++;
    count(first, a.store, v);
    if (g_logged < LOG_FIRST) {
        g_logged++;
        char line[160];
        int n = snprintf(line, sizeof(line), "xbased-native-mmio: %s %s+%06x %s %0*llx (%u)\n", dev->name,
                         a.store ? "w" : "r", first - dev->base, a.store ? "<-" : "->",
                         (int)(2 * (a.bytes > 8 ? 8 : a.bytes)), (unsigned long long)v, a.bytes);
        nc_dump_line(2, line, (size_t)n);
    }
    return true;
}

/* The host address a decoded load or store's first element is at: its base
 * register and offset (the fault address may lie further in, an access
 * that crosses into the page that faulted, or be either of a pair's) */
static bool access_ea(uint32_t insn, const Access *a, const NcA64Mc *mc, uint64_t *ea)
{
    const uint64_t base = a->rn == 31 ? mc->sp : mc->regs[a->rn];
    if (a->count == 2) {
        *ea = base + (a->wb == 1 ? 0 : a->imm);
        return true;
    }
    if ((insn & 0x3b000000u) == 0x39000000u) {          /* unsigned offset, scaled */
        *ea = base + ((insn >> 10) & 0xfff) * (uint64_t)a->bytes;
        return true;
    }
    if ((insn & 0x3b200c00u) == 0x38200800u) {          /* register offset */
        const unsigned rm = (insn >> 16) & 31;
        uint64_t off = rm == 31 ? 0 : mc->regs[rm];
        switch ((insn >> 13) & 7) {
        case 2:                                         /* UXTW */
            off = (uint32_t)off;
            break;
        case 6:                                         /* SXTW */
            off = (uint64_t)(int64_t)(int32_t)off;
            break;
        case 3: case 7:                                 /* LSL (UXTX), SXTX */
            break;
        default:
            return false;
        }
        *ea = base + (((insn >> 12) & 1) ? off << __builtin_ctz(a->bytes) : off);
        return true;
    }
    /* unscaled, pre-index: base + simm9; post-index: base */
    *ea = base + (a->wb == 1 ? 0 : (uint64_t)sext((insn >> 12) & 0x1ff, 9));
    return true;
}

/* The access's first element's guest address, the fault address within
 * the access */
static bool ram_first(const NcVm *vm, const siginfo_t *info, const NcA64Mc *mc, uint32_t insn,
                      const Access *a, uint32_t *first)
{
    uint64_t ea;
    if (!access_ea(insn, a, mc, &ea)) {
        return false;
    }
    const uint64_t fa = (uint64_t)(uintptr_t)info->si_addr;
    if (fa < ea || fa - ea >= (uint64_t)a->count * a->bytes) {
        return false;
    }
    const uint64_t guest = nc_vm_guest_of(vm, (void *)(uintptr_t)ea);
    if (guest == UINT64_MAX) {
        return false;
    }
    *first = (uint32_t)guest;
    return true;
}

bool nc_ram_access_span(const NcVm *vm, const siginfo_t *info, void *ucontext, uint32_t *lo,
                        uint32_t *hi, bool *store)
{
    const NcA64Mc *mc = nc_a64_mc(ucontext);
    Access a;
    uint32_t first;
    const uint32_t insn = *(const uint32_t *)(uintptr_t)mc->pc;
    if (!decode(insn, &a) || a.prefetch || !ram_first(vm, info, mc, insn, &a, &first)) {
        return false;
    }
    const uint32_t n = a.count * a.bytes, p0 = nc_vm_phys(vm, first);
    if (p0 == UINT32_MAX || (p0 & (NC_PAGE - 1)) + n > NC_PAGE || (uint64_t)p0 + n > vm->phys_end) {
        return false;
    }
    *lo = p0;
    *hi = p0 + n;
    *store = a.store;
    return true;
}

bool nc_ram_fault_reads(const siginfo_t *info, void *ucontext)
{
    const NcA64Mc *mc = nc_a64_mc(ucontext);
    Access a;
    return decode(*(const uint32_t *)(uintptr_t)mc->pc, &a) && !a.store;
}

bool nc_ram_emulate(NcVm *vm, const siginfo_t *info, void *ucontext,
                    void (*stored)(uint32_t pa, uint32_t n))
{
    ucontext_t *uc = ucontext;
    NcA64Mc *mc = nc_a64_mc(uc);
    Access a;
    uint32_t first;
    const uint32_t insn = *(const uint32_t *)(uintptr_t)mc->pc;
    if (!decode(insn, &a) || a.prefetch || !ram_first(vm, info, mc, insn, &a, &first)) {
        return false;
    }
    __uint128_t *fp = a.fp ? nc_a64_vregs(uc) : NULL;
    const uint32_t n = a.count * a.bytes, pa = nc_vm_phys(vm, first);
    if ((a.fp && !fp) || pa == UINT32_MAX || (pa & (NC_PAGE - 1)) + n > NC_PAGE ||
        (uint64_t)pa + n > vm->phys_end) {
        return false;
    }
    for (unsigned e = 0; e < a.count; e++) {
        const unsigned rt = e ? a.rt2 : a.rt;
        const uint32_t at = pa + e * a.bytes;
        uint8_t *m = vm->phys + at;
        if (a.bytes == 16) {
            if (a.store) {
                stored(at, 16);
                memcpy(m, &fp[rt], 16);
            } else {
                memcpy(&fp[rt], m, 16);
            }
            continue;
        }
        if (a.store) {
            const uint64_t v = a.fp ? (uint64_t)fp[rt] : rt == 31 ? 0 : mc->regs[rt];
            stored(at, a.bytes);
            memcpy(m, &v, a.bytes);     /* little-endian: the low bytes */
            continue;
        }
        uint64_t v = 0;
        memcpy(&v, m, a.bytes);
        if (a.fp) {
            fp[rt] = (__uint128_t)v; /* a scalar load clears the rest */
        } else if (rt != 31) {
            uint64_t r = v;
            if (a.sign) {
                const int64_t sv = sext(v, 8 * a.bytes);
                r = a.to64 ? (uint64_t)sv : (uint32_t)sv;
            }
            mc->regs[rt] = r;
        }
    }
    if (a.wb) {
        uint64_t *rn = a.rn == 31 ? (uint64_t *)&mc->sp : (uint64_t *)&mc->regs[a.rn];
        *rn += a.imm;
    }
    mc->pc += 4;
    return true;
}

#ifdef NC_VM_GROUPS
/* Host pages larger than the guest's (vm.c): n bytes from guest va through
 * the host's view of RAM, page by page */
static bool grp_copy(NcVm *vm, uint32_t va, uint8_t *buf, uint32_t n, bool store, bool zero,
                     void (*stored)(uint32_t pa, uint32_t n))
{
    while (n) {
        const uint32_t left = NC_PAGE - (va & (NC_PAGE - 1)), k = left < n ? left : n;
        const uint32_t pa = nc_vm_phys(vm, va);
        if (pa == UINT32_MAX || (uint64_t)pa + k > vm->phys_end) {
            return false;
        }
        if (!store) {
            memcpy(buf, vm->phys + pa, k);
        } else {
            if (stored && vm->wp[pa / NC_PAGE] == NC_WP_CLEAN) {
                stored(pa, k);          /* (tracked again meanwhile: the store counted as its first) */
            }
            if (zero) {
                memset(vm->phys + pa, 0, k);
            } else {
                memcpy(vm->phys + pa, buf, k);
            }
        }
        va += k;
        n -= k;
        if (!zero) {
            buf += k;
        }
    }
    return true;
}

/* LD1/ST1 of one to four whole registers (multiple structures, no offset or
 * post-indexed): the registers' bytes one after the other */
static bool decode_multi(uint32_t insn, Access *a)
{
    const bool noff = (insn & 0xBFBF0000u) == 0x0C000000u, post = (insn & 0xBFA00000u) == 0x0C800000u;
    if (!noff && !post) {
        return false;
    }
    static const signed char regs[16] = {[7] = 1, [10] = 2, [6] = 3, [2] = 4};
    const unsigned n = (unsigned)regs[(insn >> 12) & 15];
    if (!n) {
        return false;                   /* LD2..LD4 (interleaved) */
    }
    memset(a, 0, sizeof(*a));
    a->multi = a->fp = true;
    a->count = n;
    a->bytes = (insn >> 30) & 1 ? 16 : 8;
    a->store = !((insn >> 22) & 1);
    a->rt = insn & 31;
    a->rn = (insn >> 5) & 31;
    if (post) {
        a->wb = 1;
        a->rm = (insn >> 16) & 31;
        a->imm = (int64_t)(n * a->bytes);   /* Rm 31: the bytes moved */
    }
    return true;
}

static uint64_t grp_ld(const uint8_t *m, unsigned bytes)
{
    switch (bytes) {
    case 1:
        return __atomic_load_n(m, __ATOMIC_SEQ_CST);
    case 2:
        return __atomic_load_n((const uint16_t *)m, __ATOMIC_SEQ_CST);
    case 4:
        return __atomic_load_n((const uint32_t *)m, __ATOMIC_SEQ_CST);
    default:
        return __atomic_load_n((const uint64_t *)m, __ATOMIC_SEQ_CST);
    }
}

static void grp_st(uint8_t *m, unsigned bytes, uint64_t v)
{
    switch (bytes) {
    case 1:
        __atomic_store_n(m, (uint8_t)v, __ATOMIC_SEQ_CST);
        break;
    case 2:
        __atomic_store_n((uint16_t *)m, (uint16_t)v, __ATOMIC_SEQ_CST);
        break;
    case 4:
        __atomic_store_n((uint32_t *)m, (uint32_t)v, __ATOMIC_SEQ_CST);
        break;
    default:
        __atomic_store_n((uint64_t *)m, v, __ATOMIC_SEQ_CST);
        break;
    }
}

/* compare and swap: true if *m was *old (now nw), else *old what it is */
static bool grp_cas(uint8_t *m, unsigned bytes, uint64_t *old, uint64_t nw)
{
    switch (bytes) {
    case 1: {
        uint8_t o = (uint8_t)*old;
        const bool ok = __atomic_compare_exchange_n(m, &o, (uint8_t)nw, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        *old = o;
        return ok;
    }
    case 2: {
        uint16_t o = (uint16_t)*old;
        const bool ok = __atomic_compare_exchange_n((uint16_t *)m, &o, (uint16_t)nw, false, __ATOMIC_SEQ_CST,
                                                    __ATOMIC_SEQ_CST);
        *old = o;
        return ok;
    }
    case 4: {
        uint32_t o = (uint32_t)*old;
        const bool ok = __atomic_compare_exchange_n((uint32_t *)m, &o, (uint32_t)nw, false, __ATOMIC_SEQ_CST,
                                                    __ATOMIC_SEQ_CST);
        *old = o;
        return ok;
    }
    default:
        return __atomic_compare_exchange_n((uint64_t *)m, old, nw, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
}

/* An exclusive, ordered or atomic access to one element (LDXR/STXR, LDAR/
 * STLR, LDAPR, CAS, SWP, LDADD and the rest), made atomically through the
 * host's view of RAM. 1 made, 2 the page's own fault (*real), 0 can't, -1
 * not such an access. An exclusive store succeeds (its load was made here,
 * no monitor to lose). */
static int grp_atomic(NcVm *vm, uint32_t insn, NcA64Mc *mc, void (*stored)(uint32_t pa, uint32_t n),
                      uint32_t *real)
{
    enum { LOAD, STORE, STX, CAS, AMO } kind;
    unsigned op = 0;
    if ((insn & 0x3F000000u) == 0x08000000u) {
        const unsigned o2 = (insn >> 23) & 1, l = (insn >> 22) & 1, o1 = (insn >> 21) & 1;
        if (!o2 && !o1) {
            kind = l ? LOAD : STX;
        } else if (o2 && !o1) {
            kind = l ? LOAD : STORE;
        } else if (o2 && o1 && ((insn >> 10) & 31) == 31) {
            kind = CAS;
        } else {
            return -1;                  /* pairs */
        }
    } else if ((insn & 0x3F200C00u) == 0x38200000u) {
        const unsigned o3 = (insn >> 15) & 1, opc = (insn >> 12) & 7;
        if (o3 && opc == 4) {
            kind = LOAD;                /* LDAPR */
        } else if (o3 && opc == 0) {
            kind = AMO;                 /* SWP */
            op = 8;
        } else if (!o3) {
            kind = AMO;
            op = opc;
        } else {
            return -1;
        }
    } else {
        return -1;
    }
    const unsigned bytes = 1u << (insn >> 30), rn = (insn >> 5) & 31, rt = insn & 31, rs = (insn >> 16) & 31;
    const uint64_t g = nc_vm_guest_of(vm, (void *)(uintptr_t)(rn == 31 ? mc->sp : mc->regs[rn]));
    if (g == UINT64_MAX || (g & (bytes - 1))) {
        return 0;
    }
    if (!nc_vm_grp_allows(vm, (uint32_t)g, kind != LOAD)) {
        *real = (uint32_t)g;
        return 2;
    }
    const uint32_t pa = nc_vm_phys(vm, (uint32_t)g);
    if (pa == UINT32_MAX || (uint64_t)pa + bytes > vm->phys_end) {
        return 0;
    }
    uint8_t *m = vm->phys + pa;
    const uint64_t mask = bytes == 8 ? ~0ull : (1ull << (8 * bytes)) - 1;
    const uint64_t vt = (rt == 31 ? 0 : mc->regs[rt]) & mask, vs = (rs == 31 ? 0 : mc->regs[rs]) & mask;
    if (kind != LOAD && stored && vm->wp[pa / NC_PAGE] == NC_WP_CLEAN) {
        stored(pa, bytes);
    }
    uint64_t old = 0;
    switch (kind) {
    case LOAD:
        old = grp_ld(m, bytes);
        break;
    case STORE:
    case STX:
        grp_st(m, bytes, vt);
        break;
    case CAS:
        old = vs;
        grp_cas(m, bytes, &old, vt);    /* Rs gets what was there */
        break;
    case AMO:
        old = grp_ld(m, bytes);
        for (;;) {
            const int sh = 64 - 8 * (int)bytes;
            const int64_t so = (int64_t)(old << sh) >> sh, sv = (int64_t)(vt << sh) >> sh;
            uint64_t nw;
            switch (op) {
            case 0: nw = old + vt; break;                       /* LDADD */
            case 1: nw = old & ~vt; break;                      /* LDCLR */
            case 2: nw = old ^ vt; break;                       /* LDEOR */
            case 3: nw = old | vt; break;                       /* LDSET */
            case 4: nw = so > sv ? old : vt; break;             /* LDSMAX */
            case 5: nw = so < sv ? old : vt; break;             /* LDSMIN */
            case 6: nw = old > vt ? old : vt; break;            /* LDUMAX */
            case 7: nw = old < vt ? old : vt; break;            /* LDUMIN */
            default: nw = vt; break;                            /* SWP */
            }
            if (grp_cas(m, bytes, &old, nw & mask)) {
                break;
            }
        }
        break;
    }
    if (kind == STX) {
        if (rs != 31) {
            mc->regs[rs] = 0;           /* (succeeded) */
        }
    } else if (kind == CAS) {
        if (rs != 31) {
            mc->regs[rs] = old;
        }
    } else if (kind != STORE && rt != 31) {
        mc->regs[rt] = old;
    }
    mc->pc += 4;
    return 1;
}

uint64_t g_nc_grp_faults;
static unsigned g_unreachable;  /* accesses the host can't make, logged (the first 16) */

/* one more access the host made: told at 10^3, 10^4... (a log says how
 * much the larger pages cost) */
static void grp_counted(NcVm *vm, uint32_t va, bool store, uint64_t pc)
{
    const uint64_t n = __atomic_add_fetch(&g_nc_grp_faults, 1, __ATOMIC_RELAXED);
    uint64_t p = 1000;
    while (p < n && p < 100000000000ull) {
        p *= 10;
    }
    if (n == p) {
        char why[65];
        nc_vm_grp_why(vm, va, why);
        nc_log("xbased-native", "vm: %llu accesses the host made so far (pages a neighbour's protection closed), "
               "this one a %s at guest %08x from %llx, its host page's guest pages %s",
               (unsigned long long)n, store ? "store" : "load", va, (unsigned long long)pc, why);
    }
}

/* A fault only a neighbouring guest page's protection made (the host page
 * takes the strictest of its guest pages'): the access made by the host,
 * each page it reaches open to it on its own. 1 made; 2 it reaches a page
 * whose own protection stops it, or the host can't make it and a neighbour
 * that can open is that page, *real the address (its fault taken as this
 * one's: the tracking counts the store, or the image is read back); 0 not
 * such a fault, or none of that possible. */
int nc_vm_grp_fault(NcVm *vm, const siginfo_t *info, void *ucontext, void (*stored)(uint32_t pa, uint32_t n),
                    void (*beside)(uint32_t pa, uint32_t n), uint32_t *real)
{
    if (g_nc_grp <= 1 || info->si_signo != SIGSEGV) {
        return 0;
    }
    const uint64_t g = nc_vm_guest_of(vm, info->si_addr);
    ucontext_t *uc = ucontext;
    NcA64Mc *mc = nc_a64_mc(uc);
    const bool write = (nc_a64_esr(uc) >> 6) & 1;   /* (0 without the ESR: the decoded access decides) */
    if (g == UINT64_MAX || !nc_vm_grp_allows(vm, (uint32_t)g, write)) {
        return 0;                       /* the page's own fault */
    }
    const uint32_t insn = *(const uint32_t *)(uintptr_t)mc->pc;
    const int at = grp_atomic(vm, insn, mc, stored, real);
    if (at == 1) {
        grp_counted(vm, (uint32_t)g, true, mc->pc);
    }
    if (at > 0) {
        return at;
    }
    Access a;
    uint64_t ea = 0;
    bool zva = false, ok = at < 0;      /* (0: an atomic one the host can't make) */
    if (ok && (insn & ~31u) == 0xD50B7420u) {     /* DC ZVA, Xt: a block of zeros (memset) */
        uint64_t dczid;
        __asm__ volatile("mrs %0, dczid_el0" : "=r"(dczid));
        memset(&a, 0, sizeof(a));
        a.count = 1;
        a.bytes = 4u << (dczid & 15);
        a.store = zva = true;
        ea = ((insn & 31) == 31 ? 0 : mc->regs[insn & 31]) & ~(uint64_t)(a.bytes - 1);
    } else if (ok && decode_multi(insn, &a)) {
        ea = a.rn == 31 ? mc->sp : mc->regs[a.rn];
    } else if (ok) {
        ok = decode(insn, &a) && access_ea(insn, &a, mc, &ea);
    }
    if (ok && a.prefetch) {
        mc->pc += 4;
        return 1;
    }
    const uint32_t n = ok ? a.count * a.bytes : 0;
    const uint64_t first = ok ? nc_vm_guest_of(vm, (void *)(uintptr_t)ea) : UINT64_MAX;
    if (first == UINT64_MAX || first + n > (1ull << 32) || (!zva && n > 64)) {
        if (g_unreachable++ < 16) {
            nc_log("xbased-native", "vm: an access at guest %08x the host can't make (%08x at %p): a neighbour's "
                   "fault instead (first 16 logged)", (uint32_t)g, insn, (void *)(uintptr_t)mc->pc);
        }
        return nc_vm_grp_neighbour(vm, (uint32_t)g, write, real) ? 2 : 0;
    }
    /* every page it reaches: mapped and open to it, else that page's fault */
    for (uint64_t v = first; v < first + n; v = (v | (NC_PAGE - 1)) + 1) {
        if (!nc_vm_grp_allows(vm, (uint32_t)v, a.store)) {
            *real = (uint32_t)v;
            return 2;
        }
    }
    __uint128_t *fp = a.fp ? nc_a64_vregs(uc) : NULL;
    if (a.fp && !fp) {
        return 0;
    }
    uint8_t buf[64];
    if (a.store) {
        for (unsigned e = 0; !zva && e < a.count; e++) {
            const unsigned rt = a.multi ? (a.rt + e) & 31 : e ? a.rt2 : a.rt;
            if (a.bytes == 16) {
                memcpy(buf + 16 * e, &fp[rt], 16);
            } else {
                const uint64_t v = a.fp ? (uint64_t)fp[rt] : rt == 31 ? 0 : mc->regs[rt];
                memcpy(buf + e * a.bytes, &v, a.bytes);     /* little-endian: the low bytes */
            }
        }
        if (!grp_copy(vm, (uint32_t)first, buf, n, true, zva, stored)) {
            return 0;
        }
    } else {
        if (!grp_copy(vm, (uint32_t)first, buf, n, false, false, NULL)) {
            return 0;
        }
        for (unsigned e = 0; e < a.count; e++) {
            const unsigned rt = a.multi ? (a.rt + e) & 31 : e ? a.rt2 : a.rt;
            const uint8_t *m = buf + e * a.bytes;
            if (a.bytes == 16) {
                memcpy(&fp[rt], m, 16);
                continue;
            }
            uint64_t v = 0;
            memcpy(&v, m, a.bytes);
            if (a.fp) {
                fp[rt] = (__uint128_t)v; /* a scalar or 64-bit vector load clears the rest */
            } else if (rt != 31) {
                uint64_t r = v;
                if (a.sign) {
                    const int64_t sv = sext(v, 8 * a.bytes);
                    r = a.to64 ? (uint64_t)sv : (uint32_t)sv;
                }
                mc->regs[rt] = r;
            }
        }
    }
    if (a.wb) {
        uint64_t *rn = a.rn == 31 ? (uint64_t *)&mc->sp : (uint64_t *)&mc->regs[a.rn];
        *rn += a.multi && a.rm != 31 ? mc->regs[a.rm] : (uint64_t)a.imm;
    }
    mc->pc += 4;
    if (a.store) {
        nc_vm_grp_stored(vm, (uint32_t)first, beside);
    }
    grp_counted(vm, (uint32_t)first, a.store, mc->pc - 4);
    return 1;
}
#endif /* NC_VM_GROUPS */

#else /* x86-64: the faulting instruction run against a buffer */

#include "native/cpu/x64emu.h"
#include "native/cpu/cpu.h"

/* A string instruction's elements: a device's registers where its window
 * is, ordinary memory elsewhere (a copy between RAM and a device). */
static uint64_t str_rd(void *opaque, uint64_t addr, unsigned bytes)
{
    const NcMmioDev *dev = addr >> 32 ? NULL : dev_at((uint32_t)addr);
    uint64_t v = 0;
    if (dev) {
        v = dev_read(dev, (uint32_t)addr - dev->base, bytes);
        g_total++;
        count((uint32_t)addr, false, v);
    } else {
        memcpy(&v, (const void *)(uintptr_t)addr, bytes);
    }
    return v;
}

static void str_wr(void *opaque, uint64_t addr, uint64_t v, unsigned bytes)
{
    const NcMmioDev *dev = addr >> 32 ? NULL : dev_at((uint32_t)addr);
    if (dev) {
        dev_write(dev, (uint32_t)addr - dev->base, v, bytes);
        g_total++;
        count((uint32_t)addr, true, v);
    } else {
        memcpy((void *)(uintptr_t)addr, &v, bytes);
    }
}

bool nc_mmio_fault(const NcVm *vm, const siginfo_t *info, void *ucontext)
{
    const uint64_t guest = nc_vm_guest_of(vm, info->si_addr);
    if (guest == UINT64_MAX) {
        return false;
    }
    const NcMmioDev *dev = dev_at((uint32_t)guest);
    if (!dev) {
        return false;
    }
    const NcX64Mem sm = {str_rd, str_wr, NULL};
    if (nc_x64_string(ucontext, &sm)) {
        return true;
    }
    NcX64Access a;
    if (!nc_x64_access(ucontext, (uint64_t)(uintptr_t)info->si_addr, &a)) {
        if (g_unreplayed++ < 16) {
            const uint8_t *pc = (const uint8_t *)nc_cpu_context_pc(ucontext);
            nc_log("xbased-native-mmio", "%s %08x: the host instruction at %p isn't one to replay "
                   "(%02x %02x %02x %02x %02x %02x %02x %02x)", dev->name, (uint32_t)guest, (const void *)pc, pc[0],
                   pc[1], pc[2], pc[3], pc[4], pc[5], pc[6], pc[7]);
        }
        return false;
    }
    const uint64_t first64 = nc_vm_guest_of(vm, (void *)(uintptr_t)a.ea);
    if (first64 == UINT64_MAX) {
        return false;
    }
    const uint32_t first = (uint32_t)first64;
    uint8_t data[16] = {0};
    uint64_t v = 0;
    if (a.read) {
        if (a.bytes == 16) {
            const uint64_t lo = dev_read(dev, first - dev->base, 8), hi = dev_read(dev, first + 8 - dev->base, 8);
            memcpy(data, &lo, 8);
            memcpy(data + 8, &hi, 8);
        } else {
            v = dev_read(dev, first - dev->base, a.bytes);
            memcpy(data, &v, 8);
        }
    }
    if (!nc_x64_run(ucontext, data)) {
        return false;
    }
    if (a.write) {
        if (a.bytes == 16) {
            uint64_t lo, hi;
            memcpy(&lo, data, 8);
            memcpy(&hi, data + 8, 8);
            dev_write(dev, first - dev->base, lo, 8);
            dev_write(dev, first + 8 - dev->base, hi, 8);
        } else {
            v = 0;
            memcpy(&v, data, a.bytes > 8 ? 8 : a.bytes);
            dev_write(dev, first - dev->base, v, a.bytes);
        }
    }

    g_total++;
    count(first, a.write, v);
    if (g_logged < LOG_FIRST) {
        g_logged++;
        char line[160];
        int n = snprintf(line, sizeof(line), "xbased-native-mmio: %s %s+%06x %s %0*llx (%u)\n", dev->name,
                         a.write ? "w" : "r", first - dev->base, a.write ? "<-" : "->",
                         (int)(2 * (a.bytes > 8 ? 8 : a.bytes)), (unsigned long long)v, a.bytes);
        nc_dump_line(2, line, (size_t)n);
    }
    return true;
}

bool nc_ram_access_span(const NcVm *vm, const siginfo_t *info, void *ucontext, uint32_t *lo,
                        uint32_t *hi, bool *store)
{
    NcX64Access a;
    if (!nc_x64_access(ucontext, (uint64_t)(uintptr_t)info->si_addr, &a)) {
        return false;
    }
    const uint64_t g = nc_vm_guest_of(vm, (void *)(uintptr_t)a.ea);
    const uint32_t p0 = g == UINT64_MAX ? UINT32_MAX : nc_vm_phys(vm, (uint32_t)g);
    if (p0 == UINT32_MAX || (p0 & (NC_PAGE - 1)) + a.bytes > NC_PAGE || (uint64_t)p0 + a.bytes > vm->phys_end) {
        return false;
    }
    *lo = p0;
    *hi = p0 + a.bytes;
    *store = a.write;
    return true;
}

bool nc_ram_fault_reads(const siginfo_t *info, void *ucontext)
{
    return nc_x64_fault_reads(ucontext, (uint64_t)(uintptr_t)info->si_addr);
}

bool nc_ram_emulate(NcVm *vm, const siginfo_t *info, void *ucontext,
                    void (*stored)(uint32_t pa, uint32_t n))
{
    NcX64Access a;
    if (!nc_x64_access(ucontext, (uint64_t)(uintptr_t)info->si_addr, &a)) {
        return false;
    }
    const uint64_t g = nc_vm_guest_of(vm, (void *)(uintptr_t)a.ea);
    const uint32_t pa = g == UINT64_MAX ? UINT32_MAX : nc_vm_phys(vm, (uint32_t)g);
    if (pa == UINT32_MAX || (pa & (NC_PAGE - 1)) + a.bytes > NC_PAGE || (uint64_t)pa + a.bytes > vm->phys_end) {
        return false;
    }
    uint8_t data[16];
    memcpy(data, vm->phys + pa, a.bytes);
    if (!nc_x64_run(ucontext, data)) {
        return false;
    }
    if (a.write) {
        stored(pa, a.bytes);
        memcpy(vm->phys + pa, data, a.bytes);
    }
    return true;
}
#endif

/* nc_mmio_access's store may run again (nc_mmio_retry); one was asked for */
static __thread bool t_retry_ok, t_retry;

bool nc_mmio_retry(void)
{
    if (!t_retry_ok) {
        return false;
    }
    t_retry = true;
    return true;
}

bool nc_mmio_take_retry(void)
{
    const bool r = t_retry;
    t_retry = false;
    return r;
}

bool nc_mmio_access(uint32_t addr, unsigned bytes, bool store, uint64_t *v)
{
    const NcMmioDev *dev = dev_at(addr);
    if (!dev) {
        return false;
    }
    const uint64_t mask = bytes < 8 ? (1ull << (8 * bytes)) - 1 : ~0ull;
    if (store) {
        t_retry_ok = true;
        dev_write(dev, addr - dev->base, *v & mask, bytes);
        t_retry_ok = false;
    } else {
        *v = dev_read(dev, addr - dev->base, bytes) & mask;
    }
    g_total++;
    count(addr, store, *v);
    return true;
}

uint64_t nc_mmio_total(void)
{
    return g_total;
}

void nc_mmio_end(void)
{
    /* the registry too: each run's devices register again, and an entry
     * left over would send the next run's accesses to a freed device */
    memset(g_devs, 0, sizeof(g_devs));
    g_ndevs = 0;
    memset(g_sites, 0, sizeof(g_sites));
    g_logged = 0;
    g_total = 0;
    g_other = 0;
    g_unreplayed = 0;
#ifdef NC_VM_GROUPS
    __atomic_store_n(&g_nc_grp_faults, 0, __ATOMIC_RELAXED);
    g_unreachable = 0;
#endif
}

void nc_mmio_dump_stats(int fd)
{
    char line[160];
    int n = snprintf(line, sizeof(line), "xbased-native-mmio: %llu accesses (%llu at sites not tallied); "
                     "busiest sites:\n", (unsigned long long)g_total, (unsigned long long)g_other);
    nc_dump_line(fd, line, (size_t)n);
    bool shown[MAX_SITES] = {0};
    const char *top = nc_devenv("NC_MMIO_TOP");
    const int limit = top ? atoi(top) : 16;
    for (int k = 0; k < limit; k++) {
        int best = -1;
        for (int i = 0; i < MAX_SITES; i++) {
            if (g_sites[i].count && !shown[i] && (best < 0 || g_sites[i].count > g_sites[best].count)) {
                best = i;
            }
        }
        if (best < 0) {
            break;
        }
        shown[best] = true;
        const NcMmioDev *dev = dev_at(g_sites[best].addr);
        n = snprintf(line, sizeof(line), "xbased-native-mmio:   %s %08x %s x%u last %llx\n", dev ? dev->name : "?",
                     g_sites[best].addr, g_sites[best].write ? "w" : "r", g_sites[best].count,
                     (unsigned long long)g_sites[best].last);
        nc_dump_line(fd, line, (size_t)n);
    }
}
