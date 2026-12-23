/*
 * xbased native core — what the native core gives the HLE GPU
 * (hw/xbox/hle/host.h): the guest's registers at a probe, guest memory
 * by VA, the JIT and configuration. Write tracking of guest RAM
 * is dirty.c's, the GPU device's interrupts and display timing dev/nv2a.c's.
 */
#include "native/hle/hle_native.h"
#include "native/dev/dev.h"

#include "hw/xbox/hle/host.h"
#ifdef XBASED_UWP
#include "native/compat/uwp/uwp.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <vulkan/vulkan.h>
#ifdef __APPLE__
#include <dlfcn.h>
#endif

HleCpu nc_hle_regs;

static NcKernel *g_k;
static NcVm *g_vm;
static NcCpu *g_cpu;
static bool g_flush;
static unsigned g_flushes;
static unsigned g_holds;            /* (hle_host_guest_hold) */
static bool g_hold_on;
static uint64_t g_hold_c0;

void nc_hle_host_init(NcKernel *k, NcVm *vm, NcCpu *cpu)
{
    g_k = k;
    g_vm = vm;
    g_cpu = cpu;
}

/* The run's end (nc_hle_end): nothing of the run's kernel, VM or CPU known
 * any more, the render scale and anisotropy back to their defaults (the
 * next game's options set them before its boot, when it has them). The
 * Vulkan loader and the base path are the process's. */
static int g_render_scale = 1;   /* nc_hle_set_render_scale */
static int g_anisotropy;         /* nc_hle_set_anisotropy */

void nc_hle_host_end(void)
{
    g_k = NULL;
    g_vm = NULL;
    g_cpu = NULL;
    g_flush = false;
    g_flushes = 0;
    g_holds = 0;
    g_hold_on = false;
    g_hold_c0 = 0;
    memset(&nc_hle_regs, 0, sizeof(nc_hle_regs));
    g_render_scale = 1;     /* (the next game's own options, or none) */
    g_anisotropy = 0;
}

/* ---------------------------------------------------------- the guest CPU */

HleCpu *hle_host_cpu(void)
{
    return g_vm ? &nc_hle_regs : NULL;
}

void hle_host_kick(void)
{
    if (g_cpu) {
        nc_cpu_request_interrupt(g_cpu); /* leave the JIT at the next block */
    }
}

/* The guest CPU's thread alone counts its holds; RDTSC leaves out what the
 * kernel's time does (nc_ke_hold_end), the APU's sample count not (it
 * played on). Within a pause (its work storing into guest memory) a hold
 * has nothing to do. */
void hle_host_guest_hold(bool on)
{
    if (!g_cpu || !nc_irq_cpu_thread()) {
        return;
    }
    if (on) {
        if (g_holds++ == 0 && (g_hold_on = nc_ke_hold_begin())) {
            g_hold_c0 = nc_cpu_host_cycles();
        }
    } else if (g_holds && --g_holds == 0 && g_hold_on) {
        g_hold_on = false;
        const uint64_t cycles = nc_cpu_host_cycles() - g_hold_c0;
        uint64_t held;
        const uint64_t out = nc_ke_hold_end(&held);
        if (out && held) {
            nc_cpu_cycle_offset_add(g_cpu, (uint64_t)((unsigned __int128)cycles * out / held));
            nc_dev_apu_time_held(out);
        }
    }
}

void hle_host_frame_wait(void)
{
    if (g_k && nc_irq_cpu_thread()) {
        nc_ke_frame_wait_request(g_k);
    }
}

void hle_host_frame_flipped(void)
{
    nc_ke_frame_flipped();
}

uint32_t hle_host_frame_holds_timed_out(void)
{
    return nc_ke_frame_holds_timed_out();
}

void hle_host_code_changed(void)
{
    g_flush = true;
}

unsigned hle_host_code_flushes(void)
{
    return __atomic_load_n(&g_flushes, __ATOMIC_RELAXED);
}

/* At the end of a system op: the JIT drops what the HLE made stale. */
void nc_hle_host_flush(void)
{
    if (g_flush) {
        g_flush = false;
        __atomic_add_fetch(&g_flushes, 1, __ATOMIC_RELAXED);
        nc_cpu_invalidate(g_cpu, 0, 0xFFFFF000u);
    }
}

/* The title starts before any of its code is translated: nothing to drop. */
void nc_hle_host_flush_discard(void)
{
    g_flush = false;
}

/* ----------------------------------------------------------- guest memory */

static uint32_t va_to_pa(uint32_t va)
{
    return g_vm ? nc_vm_phys(g_vm, va) : UINT32_MAX;
}

int hle_va_rw(uint32_t va, void *buf, size_t len, bool write)
{
    uint8_t *b = buf;
    while (len) {
        const size_t left = NC_PAGE - (va & (NC_PAGE - 1));
        const size_t n = len < left ? len : left;
        const uint32_t pa = va_to_pa(va);
        if (pa == UINT32_MAX || va >= 0xFD000000u) {
            return -1; /* unmapped, or a device window */
        }
        if (pa < g_vm->phys_end) {
            /* The RAM view, never protected; a write is a guest write. */
            if (write) {
                memcpy(g_vm->phys + pa, b, n);
                hle_host_mem_set_dirty(pa, (uint32_t)n);
            } else {
                memcpy(b, g_vm->phys + pa, n);
            }
        }
        va += (uint32_t)n;
        b += n;
        len -= n;
    }
    return 0;
}

/* ---------------------------------------------------------- configuration */

const char *hle_host_base_path(void)
{
    static char path[256];
    if (!path[0]) {
        const char *b = getenv("XBASED_NATIVE_BASE");
        snprintf(path, sizeof(path), "%s/", b ? b : "/data/local/tmp/native/hle");
        for (char *p = path + 1; *p; p++) {
            if (*p == '/') {
                *p = 0;
                mkdir(path, 0775);
                *p = '/';
            }
        }
    }
    return path;
}

unsigned long long hle_host_mem_limit(void)
{
#ifdef XBASED_UWP
    return uwp_mem_limit();
#else
    return 0;
#endif
}


void nc_hle_set_render_scale(int scale)
{
    g_render_scale = scale < 1 ? 1 : scale > 8 ? 8 : scale;
}

int hle_host_render_scale(void)
{
    return g_render_scale;
}


void nc_hle_set_anisotropy(int level)
{
    g_anisotropy = level >= 16 ? 16 : level >= 8 ? 8 : level >= 4 ? 4 : level >= 2 ? 2 : 0;
}

int hle_host_anisotropy(void)
{
    return g_anisotropy;
}

#ifdef XBASED_UWP
#include <windows.h>
WINBASEAPI HMODULE WINAPI LoadPackagedLibrary(LPCWSTR lpwLibFileName, DWORD Reserved);
#endif

static void *(*g_vk_loader)(void);
static char g_vk_loader_name[160];
static bool g_vk_custom;
static void *g_vk_custom_gipa;

void nc_hle_set_vk_loader(void *(*loader)(void), const char *name)
{
    g_vk_loader = loader;
    snprintf(g_vk_loader_name, sizeof(g_vk_loader_name), "%s", name ? name : "");
}

/* The driver's entry point: the app's own loader's (a GPU driver of the
 * user's, nc_hle_set_vk_loader) when it gives one, else the system's. */
void *hle_host_vk_loader(void)
{
    static PFN_vkGetInstanceProcAddr gipa;
    static bool custom_tried;
    if (g_vk_loader && !custom_tried) {
        custom_tried = true;
        g_vk_custom_gipa = g_vk_loader();
        g_vk_custom = g_vk_custom_gipa != NULL;
        nc_log("xbased-native", "vk: GPU driver %s %s", g_vk_loader_name,
               g_vk_custom ? "loaded" : "didn't load: the system's");
    }
    if (g_vk_custom) {
        return g_vk_custom_gipa;
    }
#ifdef XBASED_UWP
    /* the Xbox: no Vulkan loader, the package's own driver (Mesa's Dozen,
     * Vulkan on Direct3D 12) called as the loader would, through its ICD
     * entry points */
    static bool tried;
    if (!tried) {
        tried = true;
        HMODULE m = LoadPackagedLibrary(L"vulkan_dzn.dll", 0);
        if (!m) {
            nc_log("xbased-native", "vk: vulkan_dzn.dll didn't load: %lu", GetLastError());
            return NULL;
        }
        typedef VkResult(VKAPI_PTR * NegotiateFn)(uint32_t *);
        NegotiateFn neg = (NegotiateFn)(void *)GetProcAddress(m, "vk_icdNegotiateLoaderICDInterfaceVersion");
        uint32_t ver = 5;
        if (neg) {
            neg(&ver);
        }
        gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(m, "vk_icdGetInstanceProcAddr");
        nc_log("xbased-native", "vk: Dozen (vulkan_dzn.dll), ICD interface %u", ver);
    }
#elif defined(__APPLE__)
    /* macOS: MoltenVK in the app (or the one nc_vk_library_path finds),
     * called as the loader would be; volk's own search doesn't look inside
     * the app */
    static bool tried;
    if (!tried) {
        tried = true;
        const char *path = nc_vk_library_path();
        void *lib = path ? dlopen(path, RTLD_NOW | RTLD_LOCAL) : NULL;
        gipa = lib ? (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr") : NULL;
        if (gipa) {
            nc_log("xbased-native", "vk: %s", path);
        } else {
            nc_log("xbased-native", "vk: no MoltenVK (%s): %s", path ? path : "none found", lib ? "no vkGetInstanceProcAddr" : dlerror());
        }
    }
#endif
    /* (desktop: none here, volk finds the system's loader, vulkan-1.dll or libvulkan.so.1) */
    return (void *)gipa;
}

bool hle_host_vk_custom(void)
{
    return g_vk_custom;
}

void hle_host_vk_custom_failed(void)
{
    if (g_vk_custom) {
        nc_log("xbased-native", "vk: GPU driver %s gave no device: the system's", g_vk_loader_name);
    }
    g_vk_custom = false;
}

/* A lost device stays lost for the process (vkdev.c's flag, every timeline
 * value reached, the presenter failed): there is no new device to make in
 * its place. Its reason is kept on purpose for the runs after it
 * (nc_hle_gpu_lost_why). */
static char g_gpu_lost[160];

/* The app tells the user and goes back to the library (nc_hle_fatal). */
void hle_host_gpu_lost(const char *why)
{
    snprintf(g_gpu_lost, sizeof(g_gpu_lost), "%s", why && why[0] ? why : "?");
    nc_hle_set_fatal(NC_FATAL_GPU_LOST, why);
}

const char *nc_hle_gpu_lost_why(void)
{
    return g_gpu_lost[0] ? g_gpu_lost : NULL;
}

