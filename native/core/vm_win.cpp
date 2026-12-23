/*
 * xbased native core — guest memory on Windows (core/vm.c's host side).
 *
 * The guest's address space is the low 4 GiB of the process itself: guest
 * VA x is host address x (vm->base is null), which the translator relies on
 * (cpu/cpu_x86.cpp). The process keeps its own memory above 4 GiB
 * (high-entropy ASLR), and the low 4 GiB are reserved as placeholders before
 * anything else can land there. Guest RAM is one pagefile-backed section,
 * mapped page-granular at every guest address that reaches it: views of 4
 * KiB at 4 KiB file offsets replace placeholders (MapViewOfFile3 with
 * MEM_REPLACE_PLACEHOLDER, Windows 10 1803 up), as Linux's mmap of a memfd
 * does (core/vm.c).
 *
 * Windows wants a view replaced or protected whole, so the regions (views
 * and placeholders) are kept in a map: mapping over part of a view unmaps
 * it, splits the placeholder left behind and maps the parts that stay
 * again, with their protection (vm.c's nc_vm_reprotect).
 */
#include "native/core/vm.h"

#include <windows.h>

#include <map>

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
#ifndef MEM_COALESCE_PLACEHOLDERS
#define MEM_COALESCE_PLACEHOLDERS 0x00000001
#endif

extern "C" void nc_vm_reprotect(NcVm *vm, uint32_t va, uint32_t len);

#ifdef XBASED_UWP
/* The Xbox's (an app's container): the placeholder functions' own, from
 * api-ms-win-core-memory-l1-1-6 (Windows 10 1803 up, as Dolphin's UWP
 * build has them for its fastmem) */
extern "C" {
WINBASEAPI PVOID WINAPI VirtualAlloc2FromApp(HANDLE Process, PVOID BaseAddress, SIZE_T Size, ULONG AllocationType,
                                             ULONG PageProtection, MEM_EXTENDED_PARAMETER *ExtendedParameters,
                                             ULONG ParameterCount);
WINBASEAPI PVOID WINAPI MapViewOfFile3FromApp(HANDLE FileMapping, HANDLE Process, PVOID BaseAddress, ULONG64 Offset,
                                              SIZE_T ViewSize, ULONG AllocationType, ULONG PageProtection,
                                              MEM_EXTENDED_PARAMETER *ExtendedParameters, ULONG ParameterCount);
}
#endif

namespace {

typedef PVOID(WINAPI *VirtualAlloc2Fn)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *MapViewOfFile3Fn)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL(WINAPI *UnmapViewOfFile2Fn)(HANDLE, PVOID, ULONG);

VirtualAlloc2Fn p_VirtualAlloc2;
MapViewOfFile3Fn p_MapViewOfFile3;
UnmapViewOfFile2Fn p_UnmapViewOfFile2;

struct Region {
    uint32_t pages;
    bool view;
    uint32_t pa;    /* a view's first physical address */
};

/* by first page; covers the reserved low 4 GiB */
std::map<uint32_t, Region> g_regions;
/* The placeholders as they were made (first page, pages): the guest's
 * address space, kept for the process. A run splits them as it maps;
 * nc_vmos_end makes them whole again, so that every run starts from these. */
std::map<uint32_t, uint32_t> g_held;
/* the run's RAM (nc_vmos_init to nc_vmos_end) */
HANDLE g_section;
NcVm *g_vm;
SRWLOCK g_lock = SRWLOCK_INIT;
/* The host's view of the backing (vm->phys): one view of the section, or
 * (with the hidden memory) phys_views' three pieces side by side. */
uint8_t *g_phys;
bool g_phys_pieces;
uint32_t g_piece_at[3], g_piece_len[3];
/* the 4 GiB above the guest's, kept empty from the first run on (once) */
bool g_guarded;
unsigned g_protect_logged;      /* (nc_vmos_protect: each run logs its first 8) */

void *addr(uint32_t page)
{
    return (void *)((uintptr_t)page << 12);
}

std::map<uint32_t, Region>::iterator region_of(uint32_t page)
{
    auto it = g_regions.upper_bound(page);
    if (it == g_regions.begin()) {
        return g_regions.end();
    }
    --it;
    return page < it->first + it->second.pages ? it : g_regions.end();
}

bool map_view(uint32_t page, uint32_t pages, uint32_t pa)
{
    void *want = addr(page);
    void *m = p_MapViewOfFile3(g_section, GetCurrentProcess(), want, pa, (SIZE_T)pages << 12,
                               MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
    if (m != want) {
        nc_log("xbased-native", "vm: view at %08x (pa %08x, %u pages) failed: %lu", page << 12, pa, pages,
               GetLastError());
        return false;
    }
    return true;
}

/* A view back to a placeholder of the same extent. */
bool unmap_view(std::map<uint32_t, Region>::iterator it)
{
    if (!p_UnmapViewOfFile2(GetCurrentProcess(), addr(it->first), MEM_PRESERVE_PLACEHOLDER)) {
        nc_log("xbased-native", "vm: unmapping the view at %08x failed: %lu", it->first << 12, GetLastError());
        return false;
    }
    it->second.view = false;
    return true;
}

/* page becomes a region boundary. */
bool split(uint32_t page)
{
    auto it = region_of(page);
    if (it == g_regions.end() || it->first == page) {
        return true;
    }
    const uint32_t start = it->first;
    const Region r = it->second;
    if (r.view && !unmap_view(it)) {
        return false;
    }
    if (!VirtualFree(addr(start), (SIZE_T)(page - start) << 12, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
        nc_log("xbased-native", "vm: splitting the placeholder at %08x at %08x failed: %lu", start << 12, page << 12,
               GetLastError());
        return false;
    }
    it->second.pages = page - start;
    g_regions[page] = Region{r.pages - (page - start), false, 0};
    if (r.view) {
        /* both parts mapped again, as they were */
        const uint32_t pa2 = r.pa + ((page - start) << 12);
        if (!map_view(start, page - start, r.pa) || !map_view(page, r.pages - (page - start), pa2)) {
            return false;
        }
        it->second.view = true;
        it->second.pa = r.pa;
        g_regions[page] = Region{r.pages - (page - start), true, pa2};
        nc_vm_reprotect(g_vm, start << 12, r.pages << 12);
    }
    return true;
}

/* The player's words when Windows' memory holds the guest's addresses: the
 * process runs with bottom-up ASLR on (app/win_aslr.c) unless something
 * keeps it off. */
const char k_low_taken[] =
    "Windows put other memory where the Xbox's memory has to go. Usually that's \"Randomize memory allocations "
    "(Bottom-up ASLR)\" turned off in Windows Security > App & browser control > Exploit protection. Turning it "
    "back on (or on for xbased.exe in Program settings) fixes it.";

/* What holds host memory in the low 4 GiB, for the log: a DLL by its file,
 * a mapped file by its name, private memory by its size. */
void log_taken(const MEMORY_BASIC_INFORMATION &mbi, uint64_t lo, uint64_t hi)
{
    char what[MAX_PATH * 3] = "";
    if (mbi.Type == MEM_IMAGE || mbi.Type == MEM_MAPPED) {
        wchar_t w[MAX_PATH] = L"";
        DWORD n = 0;
        if (mbi.Type == MEM_IMAGE) {
            n = GetModuleFileNameW((HMODULE)mbi.AllocationBase, w, MAX_PATH);
        }
        if (!n) {
            typedef DWORD(WINAPI * MappedFn)(HANDLE, LPVOID, LPWSTR, DWORD);
            static MappedFn mapped = (MappedFn)(void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"),
                                                                      "K32GetMappedFileNameW");
            n = mapped ? mapped(GetCurrentProcess(), (void *)(uintptr_t)lo, w, MAX_PATH) : 0;
        }
        if (n) {
            WideCharToMultiByte(CP_UTF8, 0, w, -1, what, sizeof(what), nullptr, nullptr);
        }
    }
    nc_log("xbased-native", "vm: host memory at %08llx-%08llx (%s %s) %s", (unsigned long long)lo,
           (unsigned long long)hi, mbi.State == MEM_RESERVE ? "reserved" : "committed",
           mbi.Type == MEM_IMAGE ? "image" : mbi.Type == MEM_MAPPED ? "mapped" : "private", what);
}

/* The low 4 GiB's free ranges as placeholders, once (nc_vmos_reserve_early
 * or nc_vmos_init): false if one couldn't be made (its error in *err). */
bool g_early;

bool reserve_low(uint64_t *bad_lo, uint64_t *bad_hi, DWORD *err)
{
    uint64_t at = 0x10000;
    while (at < (1ull << 32)) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)(uintptr_t)at, &mbi, sizeof(mbi))) {
            break;
        }
        uint64_t lo = (uint64_t)(uintptr_t)mbi.BaseAddress, hi = lo + mbi.RegionSize;
        if (hi > (1ull << 32)) {
            hi = 1ull << 32;
        }
        if (mbi.State == MEM_FREE) {
            const uint64_t a = (lo + 0xFFFF) & ~0xFFFFull, b = hi & ~0xFFFFull;
            if (b > a) {
                void *p = p_VirtualAlloc2(GetCurrentProcess(), (void *)(uintptr_t)a, (SIZE_T)(b - a),
                                          MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
                if (p != (void *)(uintptr_t)a) {
                    *bad_lo = a;
                    *bad_hi = b;
                    *err = GetLastError();
                    return false;
                }
                g_regions[(uint32_t)(a >> 12)] = Region{(uint32_t)((b - a) >> 12), false, 0};
                g_held[(uint32_t)(a >> 12)] = (uint32_t)((b - a) >> 12);
            }
        }
        at = hi;
    }
    return true;
}

bool load_api()
{
#ifdef XBASED_UWP
    p_VirtualAlloc2 = (VirtualAlloc2Fn)(void *)VirtualAlloc2FromApp;
    p_MapViewOfFile3 = (MapViewOfFile3Fn)(void *)MapViewOfFile3FromApp;
    p_UnmapViewOfFile2 = UnmapViewOfFile2;
    return true;
#endif
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    p_VirtualAlloc2 = (VirtualAlloc2Fn)(void *)GetProcAddress(kb, "VirtualAlloc2");
    p_MapViewOfFile3 = (MapViewOfFile3Fn)(void *)GetProcAddress(kb, "MapViewOfFile3");
    p_UnmapViewOfFile2 = (UnmapViewOfFile2Fn)(void *)GetProcAddress(kb, "UnmapViewOfFile2");
    return p_VirtualAlloc2 && p_MapViewOfFile3 && p_UnmapViewOfFile2;
}

} // namespace

/* The guest's addresses held before anything else can take them: a game's
 * process, first thing, before SDL and its window. Programs that hook every
 * window (clipboard managers, overlays) load their DLL into the process as
 * its window takes messages, some at a fixed address in the guest's low
 * 4 GiB (0x400000, where a title's code goes: "no memory for section .text",
 * the game not starting while they ran, #321). Reserved first, the DLL
 * goes elsewhere or not into this process at all. nc_vmos_init takes the
 * placeholders over. */
extern "C" void nc_vmos_reserve_early(void)
{
    uint64_t lo, hi;
    DWORD err;
    if (g_early || !load_api()) {
        return;
    }
    g_early = reserve_low(&lo, &hi, &err);
    if (!g_early) {
        /* (nc_vmos_init reserves what's free then, and tells) */
        for (auto &r : g_regions) {
            VirtualFree(addr(r.first), 0, MEM_RELEASE);
        }
        g_regions.clear();
        g_held.clear();
    }
}

/* Host code's view of all the backing (vm->phys), outside the guest's
 * space; with the hidden memory, [mirror, mirror + len) is the hidden
 * memory again (vm.h nc_vm_shadow_mirror): three views side by side in one
 * placeholder. NULL if they couldn't be made. */
static uint8_t *phys_views(uint32_t backing, uint32_t mirror, uint32_t shadow_base, uint32_t len)
{
    uint8_t *b = (uint8_t *)p_VirtualAlloc2(GetCurrentProcess(), nullptr, backing,
                                            MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
    if (!b) {
        return nullptr;
    }
    const uint32_t rest = mirror + len;
    const struct {
        uint32_t at, off, len;
    } piece[3] = {{0, 0, mirror}, {mirror, shadow_base, len}, {rest, rest, backing - rest}};
    /* the placeholder split where the pieces meet, each one replaced by its view */
    bool ok = VirtualFree(b, mirror, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) &&
              (rest == backing || VirtualFree(b + mirror, len, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
    for (unsigned i = 0; ok && i < 3; i++) {
        ok = !piece[i].len || p_MapViewOfFile3(g_section, GetCurrentProcess(), b + piece[i].at, piece[i].off,
                                               piece[i].len, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr,
                                               0) == b + piece[i].at;
    }
    if (!ok) {
        nc_log("xbased-native", "vm: the host's views of the hidden memory failed: %lu", GetLastError());
        return nullptr;                 /* (the address space it took stays taken) */
    }
    for (unsigned i = 0; i < 3; i++) {
        g_piece_at[i] = piece[i].at;
        g_piece_len[i] = piece[i].len;
    }
    g_phys_pieces = true;
    return b;
}

extern "C" bool nc_vmos_init(NcVm *vm, uint32_t ram_size, uint32_t mirror, uint32_t shadow_base, uint32_t shadow_size)
{
    if (!load_api()) {
        nc_log("xbased-native", "vm: Windows 10 1803 or later is needed (no placeholder API)");
        return false;
    }
    g_vm = vm;

    /* Every free range of the low 4 GiB becomes a placeholder. */
    uint64_t at = 0x10000;
    unsigned ranges = 0, taken = 0;
    uint64_t reserved = 0;
    while (at < (1ull << 32)) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)(uintptr_t)at, &mbi, sizeof(mbi))) {
            break;
        }
        uint64_t lo = (uint64_t)(uintptr_t)mbi.BaseAddress, hi = lo + mbi.RegionSize;
        if (hi > (1ull << 32)) {
            hi = 1ull << 32;
        }
        /* a placeholder of ours: nc_vmos_reserve_early's, or an earlier run's */
        auto own = g_regions.find((uint32_t)(lo >> 12));
        const bool ours = mbi.State == MEM_RESERVE && own != g_regions.end() && !own->second.view &&
                          ((uint64_t)own->second.pages << 12) == hi - lo;
        if (ours) {
            ranges++;
            reserved += hi - lo;
        } else if (mbi.State == MEM_FREE) {
            const uint64_t a = (lo + 0xFFFF) & ~0xFFFFull, b = hi & ~0xFFFFull;
            if (b > a) {
                void *p = p_VirtualAlloc2(GetCurrentProcess(), (void *)(uintptr_t)a, (SIZE_T)(b - a),
                                          MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
                if (p != (void *)(uintptr_t)a) {
                    nc_log("xbased-native", "vm: reserving %08llx-%08llx failed: %lu", (unsigned long long)a,
                           (unsigned long long)b, GetLastError());
                    return false;
                }
                g_regions[(uint32_t)(a >> 12)] = Region{(uint32_t)((b - a) >> 12), false, 0};
                g_held[(uint32_t)(a >> 12)] = (uint32_t)((b - a) >> 12);
                ranges++;
                reserved += b - a;
            }
        } else if (!(lo >= 0x7FFE0000ull && hi <= 0x7FFF0000ull) && taken++ < 16) {
            log_taken(mbi, lo, hi);     /* Windows' shared pages aside, in every process */
        }
        if (!ours && mbi.State != MEM_FREE && lo < 0x80000000ull + 0x08000000ull && hi > 0x80000000ull) {
            nc_log("xbased-native", "vm: host memory at %08llx-%08llx, inside the guest's RAM window",
                   (unsigned long long)lo, (unsigned long long)hi);
            nc_vm_why = k_low_taken;
            return false;
        }
        at = hi;
    }
    if (taken > 16) {
        nc_log("xbased-native", "vm: and %u more", taken - 16);
    }
    nc_log("xbased-native", "vm: %llu MiB of the low 4 GiB reserved for the guest (%u ranges%s)",
           (unsigned long long)(reserved >> 20), ranges, g_early ? ", held from the process's start" : "");

    /* The 4 GiB above the guest's stay empty too, as far as they are free.
     * Host code reaches guest memory as address + length, both the guest's
     * (a kernel call's buffer and its size): at most 4 GiB past the guest's
     * last byte. Nothing of the process may ever be there to be read or
     * written that way: with these reserved, such an access faults and is
     * reported as the title's. Reserved by the first run, for the process. */
    uint64_t guard = 0;
    for (at = g_guarded ? 2ull << 32 : 1ull << 32; at < (2ull << 32);) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)(uintptr_t)at, &mbi, sizeof(mbi))) {
            break;
        }
        const uint64_t lo = (uint64_t)(uintptr_t)mbi.BaseAddress, end = lo + mbi.RegionSize;
        const uint64_t hi = end < (2ull << 32) ? end : (2ull << 32);
        const uint64_t a = (lo + 0xFFFF) & ~0xFFFFull, b = hi & ~0xFFFFull;
        if (mbi.State == MEM_FREE && b > a &&
            VirtualAlloc((void *)(uintptr_t)a, (SIZE_T)(b - a), MEM_RESERVE, PAGE_NOACCESS) == (void *)(uintptr_t)a) {
            guard += b - a;
        }
        at = end;
    }
    if (!g_guarded && guard != (1ull << 32)) {
        nc_log("xbased-native", "vm: %llu MiB of the 4 GiB above the guest's kept empty (the rest is the process's)",
               (unsigned long long)(guard >> 20));
    }
    g_guarded = true;

    /* Guest RAM: a section of the run's own, made here and closed by
     * nc_vmos_end. A pagefile-backed section can't give its pages back (no
     * truncation, no hole punched): one kept for the process would have to
     * be written over with zeros, all 256 MiB of it made resident, for the
     * next run's RAM to be as a fresh process's. A new one is zeros
     * untouched, of this run's size. */
    g_section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, ram_size, nullptr);
    if (!g_section) {
        nc_log("xbased-native", "vm: guest RAM section failed: %lu", GetLastError());
        return false;
    }
    vm->reservation = nullptr;
    vm->reservation_len = 1ull << 32;
    vm->base = nullptr;
    vm->ram_fd = -1;
    void *phys = shadow_size && mirror && mirror + shadow_size <= shadow_base
                     ? phys_views(ram_size, mirror, shadow_base, shadow_size)
                     : nullptr;
    if (!phys) {
        g_phys_pieces = false;
        phys = MapViewOfFile(g_section, FILE_MAP_ALL_ACCESS, 0, 0, ram_size);
    }
    if (!phys) {
        nc_log("xbased-native", "vm: RAM view failed: %lu", GetLastError());
        return false;
    }
    g_phys = (uint8_t *)phys;
    vm->phys = (uint8_t *)phys;
    return true;
}

/* The run's end (vm.c nc_vm_end): every view goes, the placeholders made
 * whole again as they were reserved (g_held), the host's view and the
 * section let go. The address space stays the process's. */
extern "C" void nc_vmos_end(NcVm *vm)
{
    (void)vm;
    AcquireSRWLockExclusive(&g_lock);
    unsigned views = 0, failed = 0;
    for (const auto &h : g_held) {
        const uint32_t s = h.first, e = h.first + h.second;
        unsigned n = 0;
        for (auto it = g_regions.lower_bound(s); it != g_regions.end() && it->first < e; ++it, n++) {
            if (it->second.view) {
                views++;
                failed += !unmap_view(it);
            }
        }
        if (n <= 1) {
            continue;
        }
        if (VirtualFree(addr(s), (SIZE_T)h.second << 12, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) {
            g_regions.erase(g_regions.upper_bound(s), g_regions.lower_bound(e));
            g_regions[s] = Region{h.second, false, 0};
        } else {
            failed++;
            nc_log("xbased-native", "vm: the placeholder at %08x (%u pages) couldn't be made whole again: %lu", s << 12,
                   h.second, GetLastError());
        }
    }
    if (g_phys && g_phys_pieces) {
        for (unsigned i = 0; i < 3; i++) {
            if (g_piece_len[i]) {
                UnmapViewOfFile(g_phys + g_piece_at[i]);    /* (its address space freed with it) */
            }
        }
    } else if (g_phys) {
        UnmapViewOfFile(g_phys);
    }
    g_phys = nullptr;
    g_phys_pieces = false;
    memset(g_piece_at, 0, sizeof(g_piece_at));
    memset(g_piece_len, 0, sizeof(g_piece_len));
    if (g_section) {
        CloseHandle(g_section);         /* (its last view gone: the RAM is freed) */
        g_section = nullptr;
    }
    g_vm = nullptr;
    g_protect_logged = 0;
    ReleaseSRWLockExclusive(&g_lock);
    nc_log("xbased-native", "vm: %u views of guest RAM unmapped%s", views,
           failed ? ", some of the guest's address space left as it was" : "");
}

extern "C" bool nc_vmos_map(NcVm *vm, uint32_t va, uint32_t pa, uint32_t len)
{
    AcquireSRWLockExclusive(&g_lock);
    const uint32_t s = va >> 12, e = (uint32_t)(((uint64_t)va + len) >> 12);
    bool ok = split(s) && (e >= (1u << 20) || split(e));
    unsigned n = 0;
    for (auto it = g_regions.find(s); ok && it != g_regions.end() && it->first < e; ++it, n++) {
        if (it->second.view) {
            ok = unmap_view(it);
        }
    }
    if (ok && region_of(s) == g_regions.end()) {
        nc_log("xbased-native", "vm: %08x is outside the guest's reservation", va);
        nc_vm_why = k_low_taken;
        ok = false;
    }
    if (ok && n > 1) {
        if (!VirtualFree(addr(s), (SIZE_T)(e - s) << 12, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS)) {
            nc_log("xbased-native", "vm: coalescing %08x+%x failed: %lu", va, len, GetLastError());
            ok = false;
        } else {
            g_regions.erase(g_regions.upper_bound(s), g_regions.lower_bound(e));
            g_regions[s].pages = e - s;
        }
    }
    if (ok) {
        ok = map_view(s, e - s, pa);
        if (ok) {
            g_regions[s] = Region{e - s, true, pa};
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}

extern "C" bool nc_vmos_unmap(NcVm *vm, uint32_t va, uint32_t len)
{
    AcquireSRWLockExclusive(&g_lock);
    const uint32_t s = va >> 12, e = (uint32_t)(((uint64_t)va + len) >> 12);
    bool ok = split(s) && (e >= (1u << 20) || split(e));
    for (auto it = g_regions.find(s); ok && it != g_regions.end() && it->first < e; ++it) {
        if (it->second.view) {
            ok = unmap_view(it);
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}

/* prot over guest [va, va + len): each view's part on its own (Windows
 * changes protection within one view at a time). */
extern "C" void nc_vmos_protect(NcVm *vm, uint32_t va, uint32_t len, int prot)
{
    const DWORD wp = prot & 2 ? PAGE_READWRITE : prot & 1 ? PAGE_READONLY : PAGE_NOACCESS;
    const uint32_t s = va >> 12, e = (uint32_t)(((uint64_t)va + len + 0xFFF) >> 12);
    AcquireSRWLockShared(&g_lock);
    auto it = region_of(s);
    if (it == g_regions.end()) {
        it = g_regions.lower_bound(s);
    }
    for (; it != g_regions.end() && it->first < e; ++it) {
        if (!it->second.view) {
            continue;
        }
        const uint32_t a = it->first > s ? it->first : s;
        const uint32_t b = it->first + it->second.pages < e ? it->first + it->second.pages : e;
        DWORD old;
        if (b > a && !VirtualProtect(addr(a), (SIZE_T)(b - a) << 12, wp, &old)) {
            if (g_protect_logged++ < 8) {
                nc_log("xbased-native", "vm: protecting %08x+%x failed: %lu", a << 12, (b - a) << 12, GetLastError());
            }
        }
    }
    ReleaseSRWLockShared(&g_lock);
}
