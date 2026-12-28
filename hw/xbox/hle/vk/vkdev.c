/*
 * xbased HLE GPU — Vulkan instance/device, floor + plus capability tiers.
 */
#ifndef _WIN32
#include <SDL3/SDL_vulkan.h>
#endif
#include "hw/xbox/hle/base.h"

#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/host.h"
#include "hw/xbox/hle/vk/vkdev.h"
#include "hw/xbox/hle/shader/glsl_compile.h"
#include "hw/xbox/hle/shader/spvmark.h"
#include "hw/xbox/hle/vk/back_int.h"
#include "hw/xbox/hle/vk/batch.h"
#include "hw/xbox/hle/vk/compat.h"
#include "hw/xbox/hle/vk/quirks.h"
#include "hw/xbox/hle/vk/drvcrash.h"

#include "native/core/devenv.h"
#include "native/core/props.h"
#include "native/core/debugopts.h"
#include "hw/xbox/hle/prop.h"

HleVk g_hvk;
static HleMutex g_queue_lock;
static bool g_ready;
static bool g_lost;                     /* hle_vk_lose */
static int64_t g_lock_wait_ns;          /* hle_vk_queue_wait_ns */

const char *hle_vk_result_text(VkResult r)
{
    switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_TIMEOUT: return "VK_TIMEOUT";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
    case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
    default: {
        static __thread char s[24];
        snprintf(s, sizeof(s), "VkResult %d", (int)r);
        return s;
    }
    }
}

void hle_vk_lose(VkResult r, const char *what)
{
    if (__atomic_exchange_n(&g_lost, true, __ATOMIC_ACQ_REL)) {
        return;
    }
    char why[160];
    snprintf(why, sizeof(why), "stopped responding (%s in %s)", hle_vk_result_text(r), what);
    hle_log("xbased-hle-back", "FATAL: the GPU %s: nothing more is drawn", why);
    hle_tl_lose();
    hle_host_gpu_lost(why);
}

bool hle_vk_lost(void)
{
    return __atomic_load_n(&g_lost, __ATOMIC_ACQUIRE);
}

bool hle_vk_check(VkResult r, const char *what)
{
    if (r == VK_SUCCESS) {
        return true;
    }
    if (r == VK_ERROR_DEVICE_LOST) {
        hle_vk_lose(r, what);
        return false;
    }
    HLE_RUN_STATIC(unsigned, s_said, 0);
    if (__atomic_fetch_add(&s_said, 1, __ATOMIC_RELAXED) < 16) {
        hle_log("xbased-hle-back", "vk: %s: %s", what, hle_vk_result_text(r));
    }
    return false;
}

void hle_vk_queue_lock(void)
{
    if (pthread_mutex_trylock(&g_queue_lock.m) == 0) {
        return;
    }
    const int64_t t0 = hle_now_ns();
    hle_mutex_lock(&g_queue_lock);
    __atomic_fetch_add(&g_lock_wait_ns, hle_now_ns() - t0, __ATOMIC_RELAXED);
}

void hle_vk_queue_unlock(void)
{
    hle_mutex_unlock(&g_queue_lock);
}

VkResult hle_vk_idle(uint64_t ns, const char *what)
{
    static VkSemaphore s_sem;           /* (a timeline's; both the lock's) */
    static uint64_t s_at;
    VkResult r = VK_SUCCESS;
    hle_vk_queue_lock();
    if (!s_sem) {
        VkSemaphoreTypeCreateInfo ti = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                         .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE };
        VkSemaphoreCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &ti };
        r = g_hvk.t.vkCreateSemaphore(g_hvk.dev, &ci, NULL, &s_sem);
    }
    /* a mark behind all of it */
    const uint64_t v = s_at + 1;
    if (r == VK_SUCCESS) {
        VkSemaphoreSubmitInfo sig = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = s_sem, .value = v,
                                      .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT };
        VkSubmitInfo2 si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .signalSemaphoreInfoCount = 1,
                             .pSignalSemaphoreInfos = &sig };
        r = g_hvk.t.vkQueueSubmit2(g_hvk.queue, 1, &si, VK_NULL_HANDLE);
    }
    s_at = r == VK_SUCCESS ? v : s_at;
    hle_vk_queue_unlock();
    if (r == VK_SUCCESS) {
        do {
            r = hle_tl_sem_wait(s_sem, v, ns ? ns : 100000000ull);
        } while (r == VK_TIMEOUT && !ns && !hle_vk_lost());
    }
    if (r != VK_TIMEOUT) {
        hle_vk_check(r, what);
    }
    return r;
}

int64_t hle_vk_queue_wait_ns(void)
{
    return __atomic_exchange_n(&g_lock_wait_ns, 0, __ATOMIC_RELAXED);
}

bool hle_vk_ready(void)
{
    return hle_atomic_load_acquire(&g_ready);
}

void hle_vk_set_ready(void)
{
    hle_smp_wmb();
    hle_atomic_set(&g_ready, true);
}

static bool has_ext(const VkExtensionProperties *e, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++) {
        if (strcmp(e[i].extensionName, name) == 0) {
            return true;
        }
    }
    return false;
}

static void need(HleCaps *c, bool ok, const char *what)
{
    if (!ok) {
        size_t l = strlen(c->missing);
        c->floor_ok = false;
        snprintf(c->missing + l, sizeof(c->missing) - l, "%s%s", l ? "," : "", what);
    }
}

static void chain(VkBaseOutStructure **tail, void *s)
{
    (*tail)->pNext = s;
    *tail = s;
}

/* VK_EXT_legacy_vertex_attributes' feature, by its numbers (headers before 1.3.285 lack it):
 * with it on, an attribute may lie at an address its component size does not divide, as the
 * console's vertices do (Fable's are 15 bytes, GTA's 9). Without it such a fetch is undefined:
 * most drivers make it all the same, and those that don't get the vertices copied with their
 * attributes aligned (HLE_QUIRK_VB_ALIGN). */
typedef struct HleLegacyVattrFeatures {
    VkStructureType sType;
    void *pNext;
    VkBool32 legacyVertexAttributes;
} HleLegacyVattrFeatures;
#define HLE_STYPE_LEGACY_VATTR_FEATURES ((VkStructureType)1000495000)
#define HLE_LEGACY_VATTR_EXT "VK_EXT_legacy_vertex_attributes"

/* debug.xbased.caps (else XBASED_HLE_CAPS, else the ini's debug.caps, #794),
 * read at device creation: "-name"
 * turns a capability off, so its substitute runs (what other vendors'
 * drivers lack), e.g. "-bc,-vids,-push"; "-vk13" makes a 1.3 device a 1.1 one
 * (an instance of 1.1) */
static char g_caps_v[96];

static void caps_read(void)
{
    g_caps_v[0] = 0;
    hle_prop_get("debug.xbased.caps", g_caps_v);
    if (!g_caps_v[0] && nc_devenv("XBASED_HLE_CAPS")) {
        snprintf(g_caps_v, sizeof(g_caps_v), "%s", nc_devenv("XBASED_HLE_CAPS"));
    }
    if (!g_caps_v[0] && nc_debug_get("caps")) {
        snprintf(g_caps_v, sizeof(g_caps_v), "%s", nc_debug_get("caps"));
    }
}

/* "-name" is in debug.xbased.caps */
static bool caps_off(const char *name)
{
    size_t n = strlen(name);
    for (const char *p = strchr(g_caps_v, '-'); p; p = strchr(p + 1, '-')) {
        if (strncmp(p + 1, name, n) == 0 && (p[1 + n] == 0 || p[1 + n] == ',' || p[1 + n] == ' ')) {
            return true;
        }
    }
    return false;
}

/* Intel's driver for Windows (vendor 0x8086 under Windows is its own; Mesa's
 * under Linux has none of this). Its version is a release in the high 18
 * bits and a build in the low 14: 101.2145 is 0x194861.
 *
 * VK_EXT_vertex_input_dynamic_state: the state set with it doesn't always
 * reach the draw, which reads its vertices by another draw's layout. Objects
 * come out black or not at all, and menus lose their text (#111, #333, #714,
 * #745, #762). Another program's user turned this one extension off on an HD
 * 630 (101.2141) and the black screen was gone, four others changed nothing,
 * and a UHD 620's (101.2145) saw the same; ANGLE never uses it there. The
 * drivers before 2021, which don't have it, draw the games right (#714), and
 * another program's black rectangles are there with 101.7092 as before. The
 * vertex layout is then the pipeline's, as on AMD's older GPUs, whose driver
 * has no such extension, and no pipeline is linked from libraries (gpl.c).
 *
 * Those two together with reads of a target inside its own pass (dynamic
 * rendering's local read, feedback loops): along the edges of translucent
 * triangles, runs of 2x2 blocks have the shader's colour as it is, not
 * blended (white and black dashes in Crash Bandicoot: The Wrath of Cortex,
 * GTA San Andreas, Spyro: A Hero's Tail, dots in OutRun 2; 101.7092 and
 * 101.7095, UHD of the 12th and 13th generations, #899, #880). The versions
 * that linked no pipeline drew them right there, as do whole pipelines on the
 * drivers without local read (#333, #714), and another program with linked
 * ones lost the same dashes as its in-pass reads went off. Neither is used:
 * what reads its own target has a copy of it.
 *
 * VK_EXT_extended_dynamic_state: before 100.9684 the vertex strides set with
 * it are wrong (ANGLE's notes, anglebug.com/42266992).
 *
 * AMD's driver for Windows keeps no pipeline made with dynamic vertex input,
 * neither in its own files nor in a VkPipelineCache (52 bytes, its header):
 * each start compiled all of a title's again, 1100 of Dead or Alive 2's in 2
 * seconds of every core of an 890M (26.x, 0x8001a0). With the layout in the
 * pipeline they take 0.4 ms each from the second run on, 140 before.
 * vids_uncached: that one, the extension itself right. */
typedef struct DriverBans {
    bool vids, eds1, vids_uncached, inpass;
} DriverBans;

static DriverBans driver_bans(const VkPhysicalDeviceProperties *p)
{
    DriverBans b = { 0 };
#ifdef _WIN32
    if (p->vendorID == 0x8086) {
        const uint32_t rel = p->driverVersion >> 14, build = p->driverVersion & 0x3FFFu;
        b.vids = b.inpass = true;
        b.eds1 = rel < 100 || (rel == 100 && build < 9684);
    }
    b.vids_uncached = p->vendorID == 0x1002;
#else
    (void)p;
#endif
    /* XBASED_HLE_BANS (debug): these, on any driver */
    const char *e = nc_devenv("XBASED_HLE_BANS");
    if (e) {
        b.vids = strstr(e, "vids") != NULL;
        b.eds1 = strstr(e, "eds1") != NULL;
        b.vids_uncached = strstr(e, "uncached") != NULL;
        b.inpass = strstr(e, "inpass") != NULL;
    }
    return b;
}

static void caps_override(HleCaps *c)
{
    char v[sizeof(g_caps_v)];
    snprintf(v, sizeof(v), "%s", g_caps_v);
    if (!v[0]) {
        return;
    }
    static const struct { const char *name; size_t off; } k_caps[] = {
        { "bc", offsetof(HleCaps, bc) },             { "vids", offsetof(HleCaps, vids) },
        { "push", offsetof(HleCaps, push) },         { "pushdesc", offsetof(HleCaps, push_desc) },
        { "cbc", offsetof(HleCaps, cbc) },           { "d24s8", offsetof(HleCaps, d24s8) },
        { "4444", offsetof(HleCaps, x4444) },        { "bindless", offsetof(HleCaps, bindless) },
        { "dclamp", offsetof(HleCaps, depth_clamp) }, { "v3", offsetof(HleCaps, vfmt3) },
        { "fbfetch", offsetof(HleCaps, fbfetch) },   { "vk13", offsetof(HleCaps, vk13) },
        { "dynrender", offsetof(HleCaps, dyn_render) }, { "sync2", offsetof(HleCaps, sync2) },
        { "eds1", offsetof(HleCaps, eds1) },         { "eds2", offsetof(HleCaps, eds2) },
        { "fbloop", offsetof(HleCaps, fbloop) },     { "lodbias", offsetof(HleCaps, lod_bias) },
        { "eds3", offsetof(HleCaps, eds3) },         { "gpl", offsetof(HleCaps, gpl) },
        { "zinv", offsetof(HleCaps, zinv) },
        { "logicop", offsetof(HleCaps, logic_op) },
    };
    for (char *save = NULL, *t = strtok_r(v, ", ", &save); t; t = strtok_r(NULL, ", ", &save)) {
        const char *name = *t == '-' ? t + 1 : t;
        size_t i = 0;
        while (i < ARRAY_SIZE(k_caps) && strcmp(name, k_caps[i].name)) {
            i++;
        }
        if (*t != '-' || i == ARRAY_SIZE(k_caps)) {
            hle_log("xbased-hle-back", "caps: \"%s\" ignored (\"-name\" turns one off)", t);
            continue;
        }
        *(bool *)((char *)c + k_caps[i].off) = false;
        hle_log("xbased-hle-back", "caps: %s off (debug)", name);
    }
}

int hle_vk_memtype(uint32_t bits, VkMemoryPropertyFlags want,
                   VkMemoryPropertyFlags avoid)
{
    for (uint32_t i = 0; i < g_hvk.mem.memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = g_hvk.mem.memoryTypes[i].propertyFlags;
        if ((bits & (1u << i)) && (f & want) == want && !(f & avoid)) {
            return (int)i;
        }
    }
    return -1;
}

/* debug: debug.xbased.vram=<MiB>, no more room in the GPU's memory once that
 * much went to images (what they give back isn't counted) */
static bool vram_full(VkDeviceSize size)
{
    static uint64_t s_taken;
    char v[NC_PROP_VALUE_MAX] = "";
    return hle_prop_get("debug.xbased.vram", v) > 0 && atoi(v) > 0 &&
           __atomic_add_fetch(&s_taken, size, __ATOMIC_RELAXED) > (uint64_t)atoi(v) << 20;
}

/* AMD's driver for Windows builds its shaders by what the device was made
 * with: with VK_EXT_vertex_input_dynamic_state enabled their inputs have
 * other registers. What it keeps of them on the disk, by the program's path,
 * doesn't say how they were built. Since 1.4.7 leaves that extension off
 * (driver_bans), a folder where an older version had run drew with those
 * shaders, the menu too, all of it black (Vega and Polaris, driver 0x800117:
 * #884, #920). With VK_EXT_graphics_pipeline_library in one run and not in the
 * next, a Radeon 890M (driver 26.11.2) stopped responding at the first shader
 * it had kept. The mark is of all that is enabled: with something else on,
 * none of ours is one of those kept. */
static uint32_t shader_mark(const char *const *exts, uint32_t nx, const VkPhysicalDeviceFeatures *f)
{
    uint32_t h = 2166136261u;           /* (FNV-1a) */
    for (uint32_t i = 0; i < nx; i++) {
        for (const char *p = exts[i]; *p; p++) {
            h = (h ^ (uint8_t)*p) * 16777619u;
        }
    }
    for (const uint8_t *p = (const uint8_t *)f, *end = p + sizeof(*f); p < end; p++) {
        h = (h ^ *p) * 16777619u;
    }
    return h | 1u;                      /* (0: none) */
}

VkShaderModule hle_vk_module(const uint32_t *spv, size_t nw)
{
    if (!spv) {
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = nw * 4, .pCode = spv };
    g_autofree uint32_t *own = g_hvk.shader_mark ? g_new(uint32_t, nw + HLE_SPV_MARK_WORDS) : NULL;
    if (own && hle_spv_mark(own, spv, nw, g_hvk.shader_mark)) {
        ci.codeSize += HLE_SPV_MARK_WORDS * 4;
        ci.pCode = own;
    }
    VkShaderModule m = VK_NULL_HANDLE;
    return g_hvk.t.vkCreateShaderModule(g_hvk.dev, &ci, NULL, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}

bool hle_vk_image_memory(VkImage img, VkDeviceMemory *mem, const char *what)
{
    VkMemoryRequirements req;
    g_hvk.t.vkGetImageMemoryRequirements(g_hvk.dev, img, &req);
    const int own = hle_vk_memtype(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    const int sys = hle_vk_memtype(req.memoryTypeBits, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                                 .memoryTypeIndex = (uint32_t)own };
    VkResult r = own < 0 || vram_full(req.size) ? VK_ERROR_OUT_OF_DEVICE_MEMORY :
                                                  g_hvk.t.vkAllocateMemory(g_hvk.dev, &mai, NULL, mem);
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY && sys >= 0) {
        HLE_RUN_STATIC(bool, s_told, 0);
        if (own >= 0 && !__atomic_exchange_n(&s_told, true, __ATOMIC_RELAXED)) {
            hle_log("xbased-hle-back", "the GPU's memory is full: what else it needs goes into the system's, "
                    "slower (a lower scale needs less)");
        }
        mai.memoryTypeIndex = (uint32_t)sys;
        r = g_hvk.t.vkAllocateMemory(g_hvk.dev, &mai, NULL, mem);
    }
    if (r == VK_SUCCESS) {
        r = g_hvk.t.vkBindImageMemory(g_hvk.dev, img, *mem, 0);
        if (r == VK_SUCCESS) {
            return true;
        }
        g_hvk.t.vkFreeMemory(g_hvk.dev, *mem, NULL);
    }
    *mem = VK_NULL_HANDLE;
    return hle_vk_check(r, what);
}

/* What the player is told when no GPU takes Vulkan: the games ran with
 * sound and a black screen, nothing said (a GPU without a Vulkan driver) */
static const char k_no_vulkan[] =
    "No graphics card with a Vulkan driver was found, so the game can't be shown. xbased needs "
    "Vulkan 1.1 or newer: update your graphics driver from your GPU maker's site.";

static int vk_init_one(void);

int hle_vk_init(void)
{
    int r = vk_init_one();
    if (r != 0 && hle_host_vk_custom()) {
        /* a GPU driver of the user's own (Android) that gave no instance, no
         * device or not enough of one: the system's driver instead, from the
         * system's loader (hle_host_vk_loader gives none from now on) */
        HleVk *v = &g_hvk;
        if (v->inst) {
            vkDestroyInstance(v->inst, NULL);
            v->inst = VK_NULL_HANDLE;
        }
        memset(&v->caps, 0, sizeof(v->caps));
        g_hle_unavailable[0] = 0;
        hle_host_vk_custom_failed();
        if (volkInitialize() == VK_SUCCESS) {
            r = vk_init_one();
        }
    }
    return r;
}

static int vk_init_one(void)
{
    HleVk *v = &g_hvk;
    HleCaps *c = &v->caps;
    if (v->dev) {
        return 0;
    }
    if (volkGetInstanceVersion() == 0) {
        PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)hle_host_vk_loader();
        if (gipa) {
            volkInitializeCustom(gipa);
        } else if (volkInitialize() != VK_SUCCESS) {
            hle_log("xbased-hle-back", "vk: volkInitialize failed");
            return -1;
        }
    }
    hle_mutex_init(&g_queue_lock);
    caps_read();
    /* debug: a 1.3 device used as a 1.1 one (every 1.3 part from its extension
     * or vk/compat.c, as on the drivers below 1.3) */
    const bool force11 = caps_off("vk13");
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "xbased-hle",
        .apiVersion = force11 ? VK_API_VERSION_1_1 : VK_API_VERSION_1_3,
    };
    /* the window's surface (vk/swapchain.c): where the loader has it */
    uint32_t nie = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &nie, NULL);
    g_autofree VkExtensionProperties *iext = g_new(VkExtensionProperties, nie ? nie : 1);
    vkEnumerateInstanceExtensionProperties(NULL, &nie, iext);
    const char *iexts[8];
    uint32_t nix = 0;
#ifdef PRESENT_WAIT
    bool surface2 = false;          /* VK_KHR_get_surface_capabilities2 */
#endif
#ifndef _WIN32
    /* Linux: the window system's surface extensions as SDL asks for them
     * (X11's or Wayland's), when the instance has them all */
    Uint32 nsdl = 0;
    const char *const *sdl_ext = SDL_Vulkan_GetInstanceExtensions(&nsdl);
    bool all = sdl_ext && nsdl && nsdl <= 6;
    for (Uint32 i = 0; all && i < nsdl; i++) {
        all = has_ext(iext, nie, sdl_ext[i]);
    }
    for (Uint32 i = 0; all && i < nsdl; i++) {
        iexts[nix++] = sdl_ext[i];
    }
#else
    if (has_ext(iext, nie, VK_KHR_SURFACE_EXTENSION_NAME) &&
        has_ext(iext, nie, VK_KHR_WIN32_SURFACE_EXTENSION_NAME)) {
        iexts[nix++] = VK_KHR_SURFACE_EXTENSION_NAME;
        iexts[nix++] = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
#ifdef PRESENT_WAIT
        if (has_ext(iext, nie, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) {
            iexts[nix++] = VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME;    /* (present wait 2's) */
            surface2 = true;
        }
#endif
    }
#endif
    VkInstanceCreateFlags iflags = 0;
#ifdef __APPLE__
    /* MoltenVK: a portability driver, listed through a loader only when asked */
    if (has_ext(iext, nie, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        iexts[nix++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
        iflags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
#endif
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .flags = iflags,
        .pApplicationInfo = &app,
        .enabledExtensionCount = nix, .ppEnabledExtensionNames = iexts,
    };
    if (vkCreateInstance(&ici, NULL, &v->inst) != VK_SUCCESS) {
        hle_log("xbased-hle-back", "vk: vkCreateInstance failed");
        snprintf(g_hle_unavailable, sizeof(g_hle_unavailable), "%s", k_no_vulkan);
        return -1;
    }
    volkLoadInstanceOnly(v->inst);
    /* a PC may have several: a discrete GPU first, then an integrated one
     * (XBASED_GPU=N, or the ini's debug.gpu=N, picks the Nth as the loader lists them) */
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(v->inst, &n, NULL);
    if (!n) {
        hle_log("xbased-hle-back", "vk: no physical device");
        snprintf(g_hle_unavailable, sizeof(g_hle_unavailable), "%s", k_no_vulkan);
        return -1;
    }
    {
        VkPhysicalDevice all[16];
        uint32_t na = n > 16 ? 16 : n;
        vkEnumeratePhysicalDevices(v->inst, &na, all);
        int best = -1, best_rank = -1;
        const char *pick = getenv("XBASED_GPU") ? getenv("XBASED_GPU") : nc_debug_get("gpu");
        for (uint32_t i = 0; i < na; i++) {
            VkPhysicalDeviceProperties p;
            vkGetPhysicalDeviceProperties(all[i], &p);
            const int rank = pick                                                ? (atoi(pick) == (int)i ? 9 : 0)
                             : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU   ? 4
                             : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 3
                             : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU    ? 2
                                                                                      : 1;
            hle_log("xbased-hle-back", "vk: GPU %u: %s (type %d)", i, p.deviceName, p.deviceType);
            if (rank > best_rank) {
                best = (int)i;
                best_rank = rank;
            }
        }
        v->phys = all[best];
    }
    vkGetPhysicalDeviceProperties(v->phys, &v->props);
    vkGetPhysicalDeviceMemoryProperties(v->phys, &v->mem);

    VkQueueFamilyProperties qf[16];
    uint32_t nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(v->phys, &nq, qf);
    /* graphics, and compute too where a family has both (nothing dispatches) */
    v->qfam = UINT32_MAX;
    for (int pass = 0; pass < 2 && v->qfam == UINT32_MAX; pass++) {
        VkQueueFlags want = VK_QUEUE_GRAPHICS_BIT | (pass ? 0 : VK_QUEUE_COMPUTE_BIT);
        for (uint32_t i = 0; i < nq && v->qfam == UINT32_MAX; i++) {
            if ((qf[i].queueFlags & want) == want) {
                v->qfam = i;
            }
        }
    }
    for (uint32_t i = 0; i < nq; i++) {
        hle_log("xbased-hle-back", "vk: queue family %u: flags %x, %u queues%s", i, qf[i].queueFlags,
                qf[i].queueCount, i == v->qfam ? " (used)" : "");
    }

    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(v->phys, NULL, &ne, NULL);
    g_autofree VkExtensionProperties *ext = g_new(VkExtensionProperties, ne);
    vkEnumerateDeviceExtensionProperties(v->phys, NULL, &ne, ext);
    const DriverBans bans = driver_bans(&v->props);
    bool e_vids = has_ext(ext, ne, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
    if (e_vids && bans.vids) {
        e_vids = false;
        hle_log("xbased-hle-back", "vk: this driver's dynamic vertex input is wrong: the vertex layout in the pipelines");
    }
    const bool vi_uncached = e_vids && bans.vids_uncached;
    if (vi_uncached) {
        e_vids = false;
        hle_log("xbased-hle-back", "vk: this driver keeps no pipeline with dynamic vertex input: the vertex "
                "layout in the pipelines");
    }
    bool e_lva = e_vids && has_ext(ext, ne, HLE_LEGACY_VATTR_EXT);     /* (it needs the other) */
    bool e_eds2 = has_ext(ext, ne, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME);
    bool e_cbc = has_ext(ext, ne, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    bool e_pv = has_ext(ext, ne, VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
    bool e_dce = has_ext(ext, ne, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
    bool e_4444 = has_ext(ext, ne, VK_EXT_4444_FORMATS_EXTENSION_NAME);
    bool e_iu8x = has_ext(ext, ne, "VK_EXT_index_type_uint8");
    bool e_iu8k = has_ext(ext, ne, "VK_KHR_index_type_uint8");
    bool e_unu = has_ext(ext, ne, VK_EXT_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_EXTENSION_NAME);
    bool e_eds3 = has_ext(ext, ne, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
    bool e_fsr = has_ext(ext, ne, VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
    bool e_gpl = has_ext(ext, ne, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) &&
                 has_ext(ext, ne, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
    bool e_lr = has_ext(ext, ne, VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME) && !bans.inpass;
    bool e_fbl = has_ext(ext, ne, VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME) && !bans.inpass;
    if (bans.inpass) {
        hle_log("xbased-hle-back", "vk: no reads of a target in its own pass with this driver");
    }
    bool e_pd = has_ext(ext, ne, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    /* Below 1.3 (vk/compat.c): what 1.2 and 1.3 made core, from extensions;
     * a 1.2 device has 1.2's in its core (the structs are core 1.2's then) */
    const uint32_t api = force11 ? VK_API_VERSION_1_1 : v->props.apiVersion;
    const bool v13 = api >= VK_API_VERSION_1_3, v12 = api >= VK_API_VERSION_1_2;
    bool e_tl = v12 || has_ext(ext, ne, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
    bool e_di = v12 || has_ext(ext, ne, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
    bool e_hqr = v12 || has_ext(ext, ne, VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME);
    bool e_s2 = has_ext(ext, ne, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
    /* KHR_dynamic_rendering needs depth_stencil_resolve (and create_renderpass2) below 1.2 */
    bool e_dr = has_ext(ext, ne, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME) &&
                (v12 || (has_ext(ext, ne, VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME) &&
                         has_ext(ext, ne, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME)));
    bool e_eds1 = has_ext(ext, ne, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) && !bans.eds1;
    bool e_pcc = has_ext(ext, ne, VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME);
    if (api < VK_API_VERSION_1_1) {     /* no vkGetPhysicalDeviceFeatures2 */
        hle_log("xbased-hle-back", "vk: \"%s\" is a Vulkan 1.0 device", v->props.deviceName);
        snprintf(g_hle_unavailable, sizeof(g_hle_unavailable), "%s lacks vulkan1.1",
                 v->props.deviceName);
        vkDestroyInstance(v->inst, NULL);
        v->inst = VK_NULL_HANDLE;
        return -2;
    }
    {   /* the memory types (index:property flags), for reports */
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(v->phys, &mp);
        char mt[160];
        int o = 0;
        for (uint32_t i = 0; i < mp.memoryTypeCount && o < (int)sizeof(mt) - 12; i++) {
            o += snprintf(mt + o, sizeof(mt) - (size_t)o, " %u:%x", i, mp.memoryTypes[i].propertyFlags);
        }
        hle_log("xbased-hle-back", "vk: memory types%s", mt);
    }

    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT q_vids = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT };
    HleLegacyVattrFeatures q_lva = { .sType = HLE_STYPE_LEGACY_VATTR_FEATURES };
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT q_eds2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT };
    VkPhysicalDeviceCustomBorderColorFeaturesEXT q_cbc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT };
    VkPhysicalDeviceProvokingVertexFeaturesEXT q_pv = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT };
    VkPhysicalDeviceDepthClipEnableFeaturesEXT q_dce = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT };
    VkPhysicalDevice4444FormatsFeaturesEXT q_4444 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT };
    VkPhysicalDeviceIndexTypeUint8FeaturesEXT q_iu8 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_EXT };
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT q_eds3 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT };
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT q_gpl = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT };
    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR q_lr = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR };
    VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT q_fbl = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT };
    VkPhysicalDeviceVulkan13Features q13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features q12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &q13 };
    VkPhysicalDeviceFeatures2 q = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = v13 ? &q12 : NULL };
    /* below 1.3: each part's own struct (Vulkan12/13Features need 1.2/1.3) */
    VkPhysicalDeviceTimelineSemaphoreFeatures q_tl = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES };
    VkPhysicalDeviceDescriptorIndexingFeatures q_di = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES };
    VkPhysicalDeviceHostQueryResetFeatures q_hqr = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES };
    VkPhysicalDeviceSynchronization2Features q_s2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES };
    VkPhysicalDeviceDynamicRenderingFeatures q_dr = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES };
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT q_eds1 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT };
    VkPhysicalDevicePipelineCreationCacheControlFeatures q_pcc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES };
#ifdef PRESENT_WAIT
    const bool e_pw = has_ext(ext, ne, VK_KHR_SWAPCHAIN_EXTENSION_NAME) &&
                      has_ext(ext, ne, VK_KHR_PRESENT_ID_EXTENSION_NAME) &&
                      has_ext(ext, ne, VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
    VkPhysicalDevicePresentIdFeaturesKHR q_pid = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR };
    VkPhysicalDevicePresentWaitFeaturesKHR q_pw = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR };
    /* the second version, which AMD's Windows driver has alone */
    const bool e_pw2 = !e_pw && surface2 && has_ext(ext, ne, VK_KHR_SWAPCHAIN_EXTENSION_NAME) &&
                       has_ext(ext, ne, VK_KHR_PRESENT_ID_2_EXTENSION_NAME) &&
                       has_ext(ext, ne, VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
    VkPhysicalDevicePresentId2FeaturesKHR q_pid2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR };
    VkPhysicalDevicePresentWait2FeaturesKHR q_pw2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR };
#endif
    VkBaseOutStructure *tail = v13 ? (VkBaseOutStructure *)&q13 : (VkBaseOutStructure *)&q;
    if (!v13) {
        if (e_tl) chain(&tail, &q_tl);
        if (e_di) chain(&tail, &q_di);
        if (e_hqr) chain(&tail, &q_hqr);
        if (e_s2) chain(&tail, &q_s2);
        if (e_dr) chain(&tail, &q_dr);
        if (e_eds1) chain(&tail, &q_eds1);
        if (e_pcc) chain(&tail, &q_pcc);
    }
    if (e_vids) chain(&tail, &q_vids);
    if (e_lva) chain(&tail, &q_lva);
    if (e_eds2) chain(&tail, &q_eds2);
    if (e_cbc) chain(&tail, &q_cbc);
    if (e_pv) chain(&tail, &q_pv);
    if (e_dce) chain(&tail, &q_dce);
    if (e_4444) chain(&tail, &q_4444);
    if (e_iu8x || e_iu8k) chain(&tail, &q_iu8);
    if (e_eds3) chain(&tail, &q_eds3);
    VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT q_unu = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_FEATURES_EXT };
    if (e_unu) chain(&tail, &q_unu);
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR q_fsr = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR };
    if (e_fsr) chain(&tail, &q_fsr);
    if (e_gpl) chain(&tail, &q_gpl);
    if (e_lr) chain(&tail, &q_lr);
    if (e_fbl) chain(&tail, &q_fbl);
#ifdef PRESENT_WAIT
    if (e_pw) {
        chain(&tail, &q_pid);
        chain(&tail, &q_pw);
    }
    if (e_pw2) {
        chain(&tail, &q_pid2);
        chain(&tail, &q_pw2);
    }
#endif
    vkGetPhysicalDeviceFeatures2(v->phys, &q);
    /* the limits the bindless set and the samplers need (Vulkan 1.2's: a 1.1
     * device fails the floor without them) */
    VkPhysicalDeviceCustomBorderColorPropertiesEXT p_cbc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT };
    VkPhysicalDeviceVulkan12Properties p12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES,
        .pNext = e_cbc ? &p_cbc : NULL };
    VkPhysicalDeviceDescriptorIndexingProperties p_di = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES,
        .pNext = e_cbc ? &p_cbc : NULL };
    VkPhysicalDeviceProperties2 p2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = v13 ? (void *)&p12 : e_di ? (void *)&p_di : e_cbc ? (void *)&p_cbc : NULL };
    vkGetPhysicalDeviceProperties2(v->phys, &p2);
    /* the bindless limits, from whichever struct has them */
    const uint32_t l_img = v13 ? p12.maxPerStageDescriptorUpdateAfterBindSampledImages
                               : p_di.maxPerStageDescriptorUpdateAfterBindSampledImages;
    const uint32_t l_set_img = v13 ? p12.maxDescriptorSetUpdateAfterBindSampledImages
                                   : p_di.maxDescriptorSetUpdateAfterBindSampledImages;
    const uint32_t l_smp = v13 ? p12.maxPerStageDescriptorUpdateAfterBindSamplers
                               : p_di.maxPerStageDescriptorUpdateAfterBindSamplers;
    const uint32_t l_set_smp = v13 ? p12.maxDescriptorSetUpdateAfterBindSamplers
                                   : p_di.maxDescriptorSetUpdateAfterBindSamplers;
    /* the 1.2 features, from whichever struct has them */
    const bool ok_tl = v13 ? q12.timelineSemaphore : e_tl && q_tl.timelineSemaphore;
    const bool ok_rda = v13 ? q12.runtimeDescriptorArray : e_di && q_di.runtimeDescriptorArray;
    const bool ok_pb = v13 ? q12.descriptorBindingPartiallyBound
                          : e_di && q_di.descriptorBindingPartiallyBound;
    const bool ok_uab = v13 ? q12.descriptorBindingSampledImageUpdateAfterBind
                           : e_di && q_di.descriptorBindingSampledImageUpdateAfterBind;
    const bool ok_nui = v13 ? q12.shaderSampledImageArrayNonUniformIndexing
                           : e_di && q_di.shaderSampledImageArrayNonUniformIndexing;

    /* The floor: what every path needs. What some drivers lack and the back
     * end works without is enabled where present: logicOp, dualSrcBlend, BC,
     * EDS2, provoking vertex, depth clip, uint8 indices, vertex input. */
    memset(c, 0, sizeof(*c));
    c->floor_ok = true;
    need(c, v->qfam != UINT32_MAX, "graphics queue");
    c->wide_lines = q.features.wideLines && !caps_off("wlines");
    c->fill_lines = q.features.fillModeNonSolid;
#ifdef XBASED_DOZEN
    c->large_points = q.features.largePoints && !caps_off("lpoints");
    c->point_quads = !c->large_points && q.features.geometryShader;
    c->line_quads = !c->wide_lines && q.features.geometryShader;
#else
    need(c, q.features.largePoints, "largePoints");
    c->logic_op = q.features.logicOp;   /* (D3D12's are an integer target's only) */
#endif
    c->depth_clamp = q.features.depthClamp;
    /* NVIDIA's and AMD's GPUs, measured with their own drivers. Qualcomm's
     * driver, MoltenVK and Mesa's Intel one are known to get such a viewport
     * wrong, and D3D12 under Dozen has it as an option. */
    c->zinv = p12.driverID == VK_DRIVER_ID_NVIDIA_PROPRIETARY ||
              p12.driverID == VK_DRIVER_ID_MESA_NVK ||
              p12.driverID == VK_DRIVER_ID_AMD_PROPRIETARY ||
              p12.driverID == VK_DRIVER_ID_AMD_OPEN_SOURCE ||
              p12.driverID == VK_DRIVER_ID_MESA_RADV;
    c->zsteps = 1;                      /* (until they are known: vk/zcheck.h) */
    c->bias_unit = c->bias_unit16 = 1.0f;
    need(c, ok_tl, "timelineSemaphore");
    /* the bindless set: its arrays indexed nonuniformEXT, written while bound */
    c->bindless = ok_rda && ok_pb && ok_uab && ok_nui &&
                  l_img >= 3 * HLE_MAX_IMAGES && l_set_img >= 3 * HLE_MAX_IMAGES &&
                  l_smp >= HLE_MAX_SAMPLERS && l_set_smp >= HLE_MAX_SAMPLERS;
#ifdef __APPLE__
    if (v13 && p12.driverID == VK_DRIVER_ID_MOLTENVK) {
        c->bindless = false;    /* (MoltenVK's update-after-bind sets: the plain ones) */
    }
#endif
    need(c, v->props.limits.maxBoundDescriptorSets >= 4, "4 descriptor sets");
    if (v13) {                          /* both required of a 1.3 driver */
        need(c, q13.synchronization2, "synchronization2");
        need(c, q13.dynamicRendering, "dynamicRendering");
    }
    c->vk13 = v13;
    c->dyn_render = v13 || (e_dr && q_dr.dynamicRendering);
    c->sync2 = v13 || (e_s2 && q_s2.synchronization2);
    c->eds1 = v13 || (e_eds1 && q_eds1.extendedDynamicState);
    c->eds2 = v13 || (e_eds2 && q_eds2.extendedDynamicState2);
#ifdef XBASED_DOZEN
    /* (Dozen has neither, and that build's pipelines take the depth offsets and
     * the stencil masks from the key of a device without them: DsKey) */
    c->eds1 = c->eds2 = false;
#endif
    /* custom border colours and A4R4G4B4: substituted where missing */
    c->cbc = e_cbc && q_cbc.customBorderColors;
    c->x4444 = e_4444 && q_4444.formatA4R4G4B4;
    if (!c->x4444 && v13) {             /* core in 1.3, its extension listed or not */
        VkFormatProperties f4;
        const VkFormatFeatureFlags want = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        vkGetPhysicalDeviceFormatProperties(v->phys, VK_FORMAT_A4R4G4B4_UNORM_PACK16, &f4);
        c->x4444 = (f4.optimalTilingFeatures & want) == want;
    }
    c->bc = q.features.textureCompressionBC;
    if (!c->bc) {
        /* the formats themselves, without the feature */
        static const VkFormat k_bc[3] = { VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC2_UNORM_BLOCK,
                                          VK_FORMAT_BC3_UNORM_BLOCK };
        const VkFormatFeatureFlags want = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        c->bc = true;
        for (unsigned i = 0; i < 3; i++) {
            VkFormatProperties bp;
            vkGetPhysicalDeviceFormatProperties(v->phys, k_bc[i], &bp);
            c->bc &= (bp.optimalTilingFeatures & want) == want;
        }
    }
    c->vids = e_vids && q_vids.vertexInputDynamicState && !caps_off("vids");
    c->legacy_vattr = c->vids && e_lva && q_lva.legacyVertexAttributes && !caps_off("lva");
    c->push = v->props.limits.maxPushConstantsSize >= HLE_PUSH_BYTES;
    c->push_desc = e_pd;
    c->cbc_any = q_cbc.customBorderColorWithoutFormat &&
                 p_cbc.maxCustomBorderColorSamplers >= HLE_MAX_SAMPLERS;
    {   /* D24S8, unless it can't be filtered and D32S8 can (shadow maps are
         * gathered linearly, psh.c); AMD's drivers have no D24S8 at all */
        VkFormatProperties dp, fp;
        const VkFormatFeatureFlags ds = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        const VkFormatFeatureFlags lin = ds | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        vkGetPhysicalDeviceFormatProperties(v->phys, VK_FORMAT_D24_UNORM_S8_UINT, &dp);
        vkGetPhysicalDeviceFormatProperties(v->phys, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
        c->d24s8 = (dp.optimalTilingFeatures & ds) == ds &&
                   ((dp.optimalTilingFeatures & lin) == lin || (fp.optimalTilingFeatures & lin) != lin);
    }
    c->vfmt3 = true;
    c->max_lod_bias = v->props.limits.maxSamplerLodBias;
    c->lod_bias = true;
#ifdef __APPLE__
    if (has_ext(ext, ne, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME)) {
        /* Metal's samplers have none before the M5's GPU: MoltenVK drops it,
         * says so here and still gives a limit near 16 */
        VkPhysicalDevicePortabilitySubsetFeaturesKHR ps = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR };
        VkPhysicalDeviceFeatures2 pf = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &ps };
        vkGetPhysicalDeviceFeatures2(v->phys, &pf);
        c->lod_bias = ps.samplerMipLodBias;
    }
#endif
    c->max_aniso = v->props.limits.maxSamplerAnisotropy;
    /* (unused, enabled where present: on 1.3 only) */
    c->gpl = v13 && e_gpl && q_gpl.graphicsPipelineLibrary;
    c->eds3 = v13 && e_eds3 && q_eds3.extendedDynamicState3ColorBlendEnable &&
              q_eds3.extendedDynamicState3ColorBlendEquation &&
              q_eds3.extendedDynamicState3ColorWriteMask &&
              q_eds3.extendedDynamicState3LogicOpEnable;
    /* (vi_uncached: the interpreters read the arrays themselves, draw.c uber_setup) */
    c->eds3_ub = c->eds3 && (c->vids || vi_uncached) && c->eds1 && c->eds2 && c->fill_lines && c->depth_clamp &&
                 q_eds3.extendedDynamicState3PolygonMode && q_eds3.extendedDynamicState3DepthClampEnable;
    c->unused_att = c->eds3_ub && e_unu && q_unu.dynamicRenderingUnusedAttachments;
    if (c->eds3_ub) {
        VkPhysicalDeviceExtendedDynamicState3PropertiesEXT p3 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 pp = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p3 };
        vkGetPhysicalDeviceProperties2(v->phys, &pp);
        c->any_topology = p3.dynamicPrimitiveTopologyUnrestricted;
    }
    /* (two by two at one sample: every device with it has that rate) */
    c->coarse = v13 && e_fsr && q_fsr.pipelineFragmentShadingRate && !caps_off("coarse");
    c->descriptor_buffer = has_ext(ext, ne, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME);
    c->maint5 = has_ext(ext, ne, "VK_KHR_maintenance5");
    /* local read is dynamic rendering's: 1.3 devices only */
    c->local_read = v13 && e_lr && q_lr.dynamicRenderingLocalRead;
    c->fbfetch = c->local_read && !nc_devenv("XBASED_HLE_NO_FBFETCH");
    /* feedback loops in dynamic rendering's passes (compat.c's render passes don't take them) */
    c->fbloop = v13 && e_fbl && q_fbl.attachmentFeedbackLoopLayout && !nc_devenv("XBASED_HLE_NO_FBLOOP");
    c->aniso = q.features.samplerAnisotropy;
    c->host_query_reset = v13 ? q12.hostQueryReset : e_hqr && q_hqr.hostQueryReset;
    c->cache_control = v13 ? q13.pipelineCreationCacheControl
                           : e_pcc && q_pcc.pipelineCreationCacheControl;
    c->occl_precise = q.features.occlusionQueryPrecise;
    c->swapchain = nix && has_ext(ext, ne, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
#ifdef PRESENT_WAIT
    if (c->swapchain && !nc_devenv("XBASED_HLE_NO_PRESENT_WAIT")) {
        c->present_wait = e_pw && q_pid.presentId && q_pw.presentWait      ? 1
                          : e_pw2 && q_pid2.presentId2 && q_pw2.presentWait2 ? 2 : 0;
    }
#endif
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(v->phys, VK_FORMAT_R16G16_SSCALED, &fp);
    c->sscaled = fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT;
    caps_override(c);
    if (!c->eds3 || !(c->vids || vi_uncached) || !c->eds1 || !c->eds2 || !c->depth_clamp) {     /* (what they need, turned off) */
        c->eds3_ub = c->unused_att = c->any_topology = false;
    }
    c->fbfetch = c->fbfetch && c->dyn_render;  /* local read is dynamic rendering's */
    c->cbc_any = c->cbc_any && c->cbc;
    c->bindless = c->bindless && c->lod_bias;   /* (the shader's bias goes with a draw's own places) */
    if (!c->bindless) {                 /* the draw sets' arrays, by the push block's index */
        need(c, q.features.shaderSampledImageArrayDynamicIndexing, "sampledImageDynamicIndexing");
    }
    if (!c->floor_ok) {
        hle_log("xbased-hle-back", "vk: floor not met on \"%s\": missing %s",
                v->props.deviceName, c->missing);
        snprintf(g_hle_unavailable, sizeof(g_hle_unavailable), "%s lacks %s", v->props.deviceName,
                 c->missing);
        vkDestroyInstance(v->inst, NULL);
        v->inst = VK_NULL_HANDLE;
        return -2;
    }

    /* Enable exactly the features used (never "everything supported"), and
     * those the floor used to need where present. */
    const bool u_vids = e_vids && q_vids.vertexInputDynamicState;
    const bool u_eds2 = v13 ? e_eds2 && q_eds2.extendedDynamicState2 : c->eds2;
    const bool u_pv = e_pv && q_pv.provokingVertexLast;
    const bool u_dce = e_dce && q_dce.depthClipEnable;
    const bool u_iu8 = (e_iu8x || e_iu8k) && q_iu8.indexTypeUint8;
    const bool u_4444 = c->x4444 && e_4444 && q_4444.formatA4R4G4B4;
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT f_vids = q_vids;
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT f_eds2 = {
        .sType = q_eds2.sType, .extendedDynamicState2 = VK_TRUE,
        .extendedDynamicState2LogicOp = q_eds2.extendedDynamicState2LogicOp };
    VkPhysicalDeviceCustomBorderColorFeaturesEXT f_cbc = {
        .sType = q_cbc.sType, .customBorderColors = VK_TRUE,
        .customBorderColorWithoutFormat = q_cbc.customBorderColorWithoutFormat };
    VkPhysicalDeviceProvokingVertexFeaturesEXT f_pv = {
        .sType = q_pv.sType, .provokingVertexLast = VK_TRUE };
    VkPhysicalDeviceDepthClipEnableFeaturesEXT f_dce = {
        .sType = q_dce.sType, .depthClipEnable = VK_TRUE };
    VkPhysicalDevice4444FormatsFeaturesEXT f_4444 = {
        .sType = q_4444.sType, .formatA4R4G4B4 = VK_TRUE };
    VkPhysicalDeviceIndexTypeUint8FeaturesEXT f_iu8 = {
        .sType = q_iu8.sType, .indexTypeUint8 = VK_TRUE };
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT f_eds3 = {
        .sType = q_eds3.sType,
        .extendedDynamicState3ColorBlendEnable = VK_TRUE,
        .extendedDynamicState3ColorBlendEquation = VK_TRUE,
        .extendedDynamicState3ColorWriteMask = VK_TRUE,
        .extendedDynamicState3PolygonMode = c->eds3_ub,
        .extendedDynamicState3DepthClampEnable = c->eds3_ub,
        .extendedDynamicState3LogicOpEnable = VK_TRUE };
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT f_gpl = {
        .sType = q_gpl.sType, .graphicsPipelineLibrary = VK_TRUE };
    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR f_lr = {
        .sType = q_lr.sType, .dynamicRenderingLocalRead = VK_TRUE };
    VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT f_fbl = {
        .sType = q_fbl.sType, .attachmentFeedbackLoopLayout = VK_TRUE };
    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE,
        .pipelineCreationCacheControl = c->cache_control,
        /* SPIR-V 1.6: glslang makes a discard a demote */
        .shaderDemoteToHelperInvocation = q13.shaderDemoteToHelperInvocation };
    /* the descriptor indexing parts only for the bindless set, as below 1.3
     * (f_di): a 1.3 driver without them refused the device otherwise
     * (VK_ERROR_FEATURE_NOT_PRESENT), and the draws' own sets need none of
     * them (Mesa's hasvk on Broadwell's HD 5500, #378) */
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13,
        .timelineSemaphore = VK_TRUE,
        .runtimeDescriptorArray = c->bindless, .descriptorBindingPartiallyBound = c->bindless,
        .descriptorBindingSampledImageUpdateAfterBind = c->bindless,
        .shaderSampledImageArrayNonUniformIndexing = c->bindless,
        .hostQueryReset = c->host_query_reset };
    VkPhysicalDeviceFeatures2 f = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = v13 ? &f12 : NULL };
    /* below 1.3: the parts' own structs (no demote: SPIR-V 1.3 discards) */
    VkPhysicalDeviceTimelineSemaphoreFeatures f_tl = {
        .sType = q_tl.sType, .timelineSemaphore = VK_TRUE };
    VkPhysicalDeviceDescriptorIndexingFeatures f_di = {
        .sType = q_di.sType, .runtimeDescriptorArray = VK_TRUE,
        .descriptorBindingPartiallyBound = VK_TRUE,
        .descriptorBindingSampledImageUpdateAfterBind = VK_TRUE,
        .shaderSampledImageArrayNonUniformIndexing = VK_TRUE };
    VkPhysicalDeviceHostQueryResetFeatures f_hqr = {
        .sType = q_hqr.sType, .hostQueryReset = VK_TRUE };
    VkPhysicalDeviceSynchronization2Features f_s2 = {
        .sType = q_s2.sType, .synchronization2 = VK_TRUE };
    VkPhysicalDeviceDynamicRenderingFeatures f_dr = {
        .sType = q_dr.sType, .dynamicRendering = VK_TRUE };
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT f_eds1 = {
        .sType = q_eds1.sType, .extendedDynamicState = VK_TRUE };
    VkPhysicalDevicePipelineCreationCacheControlFeatures f_pcc = {
        .sType = q_pcc.sType, .pipelineCreationCacheControl = VK_TRUE };
    f.features.wideLines = c->wide_lines;
    f.features.fillModeNonSolid = c->fill_lines;
#ifdef XBASED_DOZEN
    f.features.largePoints = c->large_points;
    f.features.geometryShader = c->point_quads || c->line_quads;
#else
    f.features.largePoints = VK_TRUE;
#endif
    f.features.depthClamp = c->depth_clamp;
    f.features.shaderSampledImageArrayDynamicIndexing = !c->bindless;
    f.features.logicOp = c->logic_op;
    f.features.dualSrcBlend = q.features.dualSrcBlend;
    f.features.textureCompressionBC = q.features.textureCompressionBC;
    f.features.samplerAnisotropy = c->aniso;
    f.features.occlusionQueryPrecise = c->occl_precise;
    f_vids.pNext = NULL;
    f_vids.vertexInputDynamicState = VK_TRUE;
    HleLegacyVattrFeatures f_lva = { .sType = HLE_STYPE_LEGACY_VATTR_FEATURES,
                                     .legacyVertexAttributes = VK_TRUE };
    tail = v13 ? (VkBaseOutStructure *)&f13 : (VkBaseOutStructure *)&f;
    if (!v13) {
        chain(&tail, &f_tl);
        if (c->bindless) chain(&tail, &f_di);
        if (c->host_query_reset) chain(&tail, &f_hqr);
        if (c->sync2) chain(&tail, &f_s2);
        if (c->dyn_render) chain(&tail, &f_dr);
        if (c->eds1) chain(&tail, &f_eds1);
        if (c->cache_control) chain(&tail, &f_pcc);
    }
    if (u_vids) chain(&tail, &f_vids);
    if (c->legacy_vattr) chain(&tail, &f_lva);
    if (u_eds2) chain(&tail, &f_eds2);
    if (c->cbc) chain(&tail, &f_cbc);
    if (u_pv) chain(&tail, &f_pv);
    if (u_dce) chain(&tail, &f_dce);
    if (u_4444) chain(&tail, &f_4444);
    if (u_iu8) chain(&tail, &f_iu8);
    if (c->eds3) chain(&tail, &f_eds3);
    VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT f_unu = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_FEATURES_EXT,
        .dynamicRenderingUnusedAttachments = VK_TRUE };
    if (c->unused_att) chain(&tail, &f_unu);
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR f_fsr = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR,
        .pipelineFragmentShadingRate = VK_TRUE };
    if (c->coarse) chain(&tail, &f_fsr);
    if (c->gpl) chain(&tail, &f_gpl);
    if (c->fbfetch) chain(&tail, &f_lr);
    if (c->fbloop) chain(&tail, &f_fbl);
#ifdef PRESENT_WAIT
    VkPhysicalDevicePresentIdFeaturesKHR f_pid = { .sType = q_pid.sType, .presentId = VK_TRUE };
    VkPhysicalDevicePresentWaitFeaturesKHR f_pw = { .sType = q_pw.sType, .presentWait = VK_TRUE };
    VkPhysicalDevicePresentId2FeaturesKHR f_pid2 = { .sType = q_pid2.sType, .presentId2 = VK_TRUE };
    VkPhysicalDevicePresentWait2FeaturesKHR f_pw2 = { .sType = q_pw2.sType, .presentWait2 = VK_TRUE };
    if (c->present_wait == 1) {
        chain(&tail, &f_pid);
        chain(&tail, &f_pw);
    } else if (c->present_wait == 2) {
        chain(&tail, &f_pid2);
        chain(&tail, &f_pw2);
    }
#endif

    const char *exts[40];
    uint32_t nx = 0;
    if (!v13) {
        if (!v12) {                     /* core in 1.2 */
            exts[nx++] = VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME;
            if (c->bindless) exts[nx++] = VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME;
            if (c->host_query_reset) exts[nx++] = VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME;
#ifdef XBASED_DOZEN
        } else if (c->bindless && has_ext(ext, ne, VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME)) {
            /* named too where 1.2 has it: Dozen binds its descriptors from
             * the heap (what the sets' unsized arrays need) only for the
             * extension or 1.2's descriptorIndexing, not for f_di's parts */
            exts[nx++] = VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME;
#endif
        }
        if (c->sync2) exts[nx++] = VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME;
        if (c->dyn_render) {
            exts[nx++] = VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME;
            if (!v12) {
                exts[nx++] = VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME;
                exts[nx++] = VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME;
            }
        }
        if (c->eds1) exts[nx++] = VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME;
        if (c->cache_control) exts[nx++] = VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME;
    }
    if (u_vids) exts[nx++] = VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME;
    if (c->legacy_vattr) exts[nx++] = HLE_LEGACY_VATTR_EXT;
    if (u_eds2) exts[nx++] = VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME;
    if (c->cbc) exts[nx++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
    if (u_pv) exts[nx++] = VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME;
    if (u_dce) exts[nx++] = VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME;
    if (u_4444) exts[nx++] = VK_EXT_4444_FORMATS_EXTENSION_NAME;
    if (u_iu8) exts[nx++] = e_iu8k ? "VK_KHR_index_type_uint8" : "VK_EXT_index_type_uint8";
    if (c->eds3) exts[nx++] = VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME;
    if (c->unused_att) exts[nx++] = VK_EXT_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_EXTENSION_NAME;
    if (c->coarse) exts[nx++] = VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME;
    if (c->gpl) {
        exts[nx++] = VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME;
        exts[nx++] = VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME;
    }
    if (c->fbfetch) {
        exts[nx++] = VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME;
        if (e_pd) {
            exts[nx++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
        }
    }
    if (c->fbloop) {
        exts[nx++] = VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME;
    }
    if (c->swapchain) {
        exts[nx++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    }
#ifdef PRESENT_WAIT
    if (c->present_wait) {
        exts[nx++] = c->present_wait == 1 ? VK_KHR_PRESENT_ID_EXTENSION_NAME : VK_KHR_PRESENT_ID_2_EXTENSION_NAME;
        exts[nx++] = c->present_wait == 1 ? VK_KHR_PRESENT_WAIT_EXTENSION_NAME : VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME;
    }
#endif
#ifdef __APPLE__
    /* a device that lists it must have it enabled (MoltenVK) */
    if (has_ext(ext, ne, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME)) {
        exts[nx++] = VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME;
    }
#endif
    /* The presents have a queue of their own where there is another in the
     * family. A driver may hold vkQueuePresentKHR, and the queue it is called
     * on with it: NVIDIA's holds each until its place comes, now and then with
     * its panel as installed, always with a "Max Frame Rate" or "Low Latency
     * Mode" there. A GeForce GTX 1660 SUPER's took 6 to 11 ms each at 60 Hz,
     * up to 677 ms of a second. On the one queue the render thread waited for
     * that to send the game's next work, and games that had run at 60 fps went
     * at 23 to 58 (#938). */
#ifdef PRESENT_WAIT
    const bool own_present = c->swapchain && qf[v->qfam].queueCount > 1 && !nc_devenv("XBASED_ONE_QUEUE");
#else
    const bool own_present = false;
#endif
    const float prio[2] = { 1.0f, 1.0f };
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = v->qfam, .queueCount = own_present ? 2 : 1, .pQueuePriorities = prio };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
        .enabledExtensionCount = nx, .ppEnabledExtensionNames = exts };
    v->shader_mark = vi_uncached ? shader_mark(exts, nx, &f.features) : 0;
    VkResult r = vkCreateDevice(v->phys, &dci, NULL, &v->dev);
    if (r != VK_SUCCESS) {
        hle_log("xbased-hle-back", "vk: vkCreateDevice failed (%d)", r);
        vkDestroyInstance(v->inst, NULL);
        v->inst = VK_NULL_HANDLE;
        v->dev = VK_NULL_HANDLE;
        return -1;
    }
    volkLoadDeviceTable(&v->t, v->dev);
    hle_compat_install(&v->t);          /* below 1.3: its parts from extensions or emulated */
    hle_batch_install(&v->t);           /* strip batching sees every recorded command */
    g_hle_glsl_vk11 = !c->vk13;
    v->t.vkGetDeviceQueue(v->dev, v->qfam, 0, &v->queue);
    v->present = v->queue;
    if (own_present) {
        v->t.vkGetDeviceQueue(v->dev, v->qfam, 1, &v->present);
    }
    hle_log("xbased-hle-back", "vk: device \"%s\" api %u.%u.%u driver 0x%x floor=ok "
            "plus: gpl=%d eds3=%d dbuf=%d m5=%d sscaled=%d local_read=%d fbfetch=%d fbloop=%d "
            "cache_control=%d swapchain=%d legacy_vattr=%d present_wait=%d coarse=%d",
            v->props.deviceName, VK_API_VERSION_MAJOR(v->props.apiVersion),
            VK_API_VERSION_MINOR(v->props.apiVersion),
            VK_API_VERSION_PATCH(v->props.apiVersion), v->props.driverVersion,
            c->gpl, c->eds3, c->descriptor_buffer, c->maint5, c->sscaled,
            c->local_read, c->fbfetch, c->fbloop, c->cache_control, c->swapchain, c->legacy_vattr,
            c->present_wait, c->coarse);
    hle_log("xbased-hle-back", "vk: bc=%d vids=%d push=%d push_desc=%d cbc=%d cbc_any=%d "
            "x4444=%d d24s8=%d vk13=%d dyn_render=%d sync2=%d eds1=%d eds2=%d "
#ifdef XBASED_DOZEN
            "bindless=%d depth_clamp=%d lod_bias=%d large_points=%d point_quads=%d line_quads=%d (0: the substitute runs)",
            c->bc, c->vids, c->push, c->push_desc, c->cbc, c->cbc_any, c->x4444, c->d24s8, c->vk13,
            c->dyn_render, c->sync2, c->eds1, c->eds2, c->bindless, c->depth_clamp, c->lod_bias,
            c->large_points, c->point_quads, c->line_quads);
#else
            "bindless=%d depth_clamp=%d lod_bias=%d (0: the substitute runs)", c->bc, c->vids, c->push,
            c->push_desc, c->cbc, c->cbc_any, c->x4444, c->d24s8, c->vk13,
            c->dyn_render, c->sync2, c->eds1, c->eds2, c->bindless, c->depth_clamp, c->lod_bias);
#endif
    hle_quirks_init(v->phys, c->legacy_vattr); /* what this driver needs worked around */
#ifdef XBASED_DOZEN
    if (hle_quirk(HLE_QUIRK_FLOAT_DEPTH) && c->d24s8) {
        VkFormatProperties fp;
        const VkFormatFeatureFlags ds = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        vkGetPhysicalDeviceFormatProperties(v->phys, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
        if ((fp.optimalTilingFeatures & ds) == ds) {
            c->d24s8 = false;           /* D24S8 as D32S8 with the 24-bit cut (quirks.h) */
            hle_log("xbased-hle-back", "vk: depth D24S8 as D32S8 with the 24-bit cut (float_depth)");
        }
    }
#endif
    hle_drvcrash_init(v->phys);         /* pipelines that crashed it before (drvcrash.h) */
    return 0;
}

