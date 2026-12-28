/*
 * xbased HLE GPU — Vulkan driver quirks (see quirks.h).
 */
#include "hw/xbox/hle/base.h"
#include "hw/xbox/hle/vk/quirks.h"

#include "hw/xbox/hle/hle.h"

#include "native/core/devenv.h"
#include "native/core/props.h"
#include "native/core/debugopts.h"
#include "hw/xbox/hle/prop.h"

uint32_t g_hle_quirks;

typedef struct HleDriver {
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceDriverProperties drv;
    bool legacy_vattr;                  /* VK_EXT_legacy_vertex_attributes on */
} HleDriver;

typedef struct HleQuirk {
    uint32_t bit;
    const char *name;
    bool (*on)(const HleDriver *d);     /* the drivers it is on for; NULL: none */
} HleQuirk;

static bool qualcomm_proprietary(const HleDriver *d)
{
    return d->drv.driverID == VK_DRIVER_ID_QUALCOMM_PROPRIETARY;
}

static bool mesa_turnip(const HleDriver *d)
{
    return d->drv.driverID == VK_DRIVER_ID_MESA_TURNIP;
}

static bool arm_proprietary(const HleDriver *d)
{
    return d->drv.driverID == VK_DRIVER_ID_ARM_PROPRIETARY;
}

/* Mali hardware, any driver (vendor 0x13B5: Arm's, PanVK) */
static bool mali(const HleDriver *d)
{
    return d->props.vendorID == 0x13B5;
}

static bool not_adreno(const HleDriver *d)
{
    return !qualcomm_proprietary(d) && !mesa_turnip(d);
}

/* PowerVR (vendor 0x1010) before driver 0x00582558 (ARMSX2's and PPSSPP's bound) */
static bool powervr_old(const HleDriver *d)
{
    return d->props.vendorID == 0x1010 && d->props.driverVersion < 0x00582558u;
}

static bool mali_g615(const HleDriver *d)
{
    return mali(d) && strstr(d->props.deviceName, "Mali-G615") != NULL;
}

static bool mali_g57(const HleDriver *d)
{
    return mali(d) && strstr(d->props.deviceName, "Mali-G57") != NULL;
}

/* AMD hardware (vendor 0x1002, and Samsung's Xclipse, 0x144D, its RDNA in
 * the Exynos) but RADV with VK_EXT_legacy_vertex_attributes, which fetches an
 * attribute at any address itself */
static bool amd_vb(const HleDriver *d)
{
    return (d->props.vendorID == 0x1002 || d->props.vendorID == 0x144D) &&
           !(d->drv.driverID == VK_DRIVER_ID_MESA_RADV && d->legacy_vattr);
}

static bool vb_align_on(const HleDriver *d)
{
    return mali(d) || amd_vb(d);
}

/* malisx2 reports Arm's vendor and driver IDs; "malisx2" in driverInfo tells
 * it apart. Some Arm quirks are blob bugs and must not apply to it. */
static bool malisx2(const HleDriver *d)
{
    return mali(d) && strstr(d->drv.driverInfo, "malisx2") != NULL;
}

/* Arm's own Mali driver. */
static bool arm_blob(const HleDriver *d)
{
    return arm_proprietary(d) && !malisx2(d);
}

/* A G615 run by Arm's blob, not malisx2. */
static bool mali_g615_blob(const HleDriver *d)
{
    return mali_g615(d) && !malisx2(d);
}

/* Arm's own driver's release, from its driverInfo ("v1.r34p0-01eac0.<build>":
 * 34); 0 for another driver (malisx2 too) or info that names none */
static unsigned arm_release(const HleDriver *d)
{
    const char *r = arm_blob(d) ? d->drv.driverInfo : NULL;
    while (r && (r = strstr(r, ".r")) != NULL) {
        unsigned n = 0;
        for (r += 2; *r >= '0' && *r <= '9' && n < 1000; r++) {
            n = n * 10 + (unsigned)(*r - '0');
        }
        if (n && *r == 'p') {
            return n;
        }
    }
    return 0;
}

/* Arm's own driver before r40: its host wait on a timeline semaphore loses
 * the device (no_sem_wait) */
static bool arm_before_r40(const HleDriver *d)
{
    const unsigned r = arm_release(d);
    return r && r < 40;
}

/* A Mali-G52 under Arm's own driver (the r34p0 build of an Anbernic RG Vita,
 * Unisoc T618, showed the quirks below; PanVK, malisx2 and other drivers for
 * the same GPU are not it: their measurements were the blob's). */
static bool mali_g52_arm(const HleDriver *d)
{
    return arm_blob(d) && strstr(d->props.deviceName, "Mali-G52") != NULL;
}

/* Timestamp queries that never resolve: ARMSX2's Mali-G615, and the G52's
 * r34p0 measured the same way (a 60 s profile armed both query pools, the
 * pass histogram logged every second, and not one pass or whole-buffer GPU
 * time came back). Without the quirk the profiler silently produces nothing. */
static bool no_timestamps_on(const HleDriver *d)
{
    return mali_g615_blob(d) || mali_g52_arm(d);
}

/* AMD's own drivers (Windows' and AMDVLK), not Mesa's RADV */
static bool amd_own(const HleDriver *d)
{
    return d->drv.driverID == VK_DRIVER_ID_AMD_PROPRIETARY || d->drv.driverID == VK_DRIVER_ID_AMD_OPEN_SOURCE;
}

#ifdef XBASED_DOZEN
/* Mesa's Vulkan over D3D12 (the Xbox build's) */
static bool dozen(const HleDriver *d)
{
    return d->drv.driverID == VK_DRIVER_ID_MESA_DOZEN;
}
#endif

/* The present CPU wait works around Qualcomm's driver, whose present holds
 * the queue's lock for 3-6 ms while it waits. Everywhere it was measured
 * without it, it only cost. The Mali-G52 (Arm's r34p0, Vulkan 1.1,
 * 2026-10-30): the presenter spent 620-730 ms/s waiting for its passes,
 * without it 0.3 ms/s, the picture the same (Sega GT 2002, Beyond Good &
 * Evil). A GeForce RTX 4080 and a Radeon 890M under Windows (2026-12-22,
 * Dead or Alive 2 Ultimate and 007 Everything or Nothing, on time or at the
 * GPU's limit): 75-470 ms/s, then 1; the queue held no longer. On the Radeon
 * one run in four put its pictures on screen 5 ms off their beat on average
 * with it, 0.6 without: a present made once the pass is done queues behind
 * what the game submitted meanwhile, and waited for the next frame. Arm's
 * other GPUs, the other Android drivers and MoltenVK are untested, so they
 * keep it. */
static bool present_waits_on(const HleDriver *d)
{
#ifdef __ANDROID__
    return !mesa_turnip(d) && !mali_g52_arm(d);
#else
    return qualcomm_proprietary(d) || d->drv.driverID == VK_DRIVER_ID_MOLTENVK
#ifdef XBASED_DOZEN
           || dozen(d)
#endif
        ;
#endif
}

static bool moltenvk(const HleDriver *d)
{
    return d->drv.driverID == VK_DRIVER_ID_MOLTENVK;
}

/* Dozen and MoltenVK, whose GPUs draw no fans */
static bool no_fans(const HleDriver *d)
{
#ifdef XBASED_DOZEN
    if (dozen(d)) {
        return true;
    }
#endif
    return moltenvk(d);
}

/* Seen on (driver, version, what showed it). */
static const HleQuirk k_quirks[] = {
    { HLE_QUIRK_STATE_AFTER_PIPELINE, "state_after_pipeline", NULL },
    /* Qualcomm's driver: a present waiting on the pass's semaphore waited
     * 3-6 ms a refresh in the driver, the queue's lock held (Halo 2).
     * Turnip's makes a sync file and returns (Mesa vk_android.c). */
    { HLE_QUIRK_PRESENT_CPU_WAIT, "present_cpu_wait", present_waits_on },
    /* Mali-G57 MC2, Arm's r54p1 (an Infinix X6858 user's diag log,
     * 2026-10-26): Mortal Kombat Shaolin Monks' meshes exploded; its vertices
     * are 18 bytes, two floats at offset 10, and the diag build counted 7.8
     * million misaligned attribute fetches in 230 s, nothing else wrong.
     * The driver has no VK_EXT_legacy_vertex_attributes. A Mali-G77 MC9
     * (r32p1, a Retroid Pocket 4 Pro, #824): Sonic Heroes' hint ring drawn as
     * a band across the screen; its vertices are 14 and 18 bytes, three
     * floats first. On for every Mali since. AMD's proprietary
     * driver (Radeon 890M, 26.10.1, an ROG Xbox Ally X, 2026-11-04): Grand
     * Theft Auto San Andreas' and Vice City's characters stretched into
     * spikes; their vertices are 9 bytes, three 16-bit integers at offset 3,
     * which AMD's vertex fetch reads only at an offset their size divides. */
    { HLE_QUIRK_VB_ALIGN, "vb_align", vb_align_on },
    /* AMD's proprietary driver (RX 6600, Halo 2 after the Bungie logo, #325;
     * Radeon 890M, 24.8.1, Azurik's training room, #548): an access violation
     * inside vkCreateGraphicsPipelines linking a pipeline from its libraries */
    { HLE_QUIRK_NO_GPL, "no_gpl", amd_own },
#ifdef XBASED_DOZEN
    /* Dozen on the Xbox Series X (another emulator's findings on the
     * console, 2026): E_INVALIDARG for an input element's AlignedByteOffset
     * 4 doesn't divide, and garbage models with the binding moved instead */
    { HLE_QUIRK_VB_ALIGN4, "vb_align4", dozen },
#endif
    /* Dozen without options15 (the console's caps emulated on a GeForce,
     * 2026-12-03): Sniper Elite and Conflict Desert Storm II at a quarter
     * of their speed. MoltenVK 1.4.2 on an M2 Pro (#821): quads drawn as
     * fans with one triangle each. */
    { HLE_QUIRK_FAN_LISTS, "fan_lists", no_fans },
#ifdef XBASED_DOZEN
    /* Dozen without options13 (the console's caps emulated on a GeForce,
     * 2026-12-03): SNK vs. Capcom at two thirds of its speed */
    { HLE_QUIRK_COPY_ALIGN, "copy_align", dozen },
    /* Dozen on the Xbox Series X (2026-12-11): Halo's lake reflected black
     * on its left half. Its sky is a 64x64 DXT1 cube whose faces 2 and 3
     * sampled black at their full size and face 4 at a quarter of it; the
     * same cube decoded samples whole, and desktop Dozen on a GeForce
     * samples the DXT one right */
    { HLE_QUIRK_CUBE_DXT, "cube_dxt", dozen },
    /* Dozen on the Xbox Series S (2026-12-16): Halo 2's ground dotted and
     * dark, its player shadows speckled, until D24S8 was D32S8 with the cut */
    { HLE_QUIRK_FLOAT_DEPTH, "float_depth", dozen },
#endif
    /* Adreno 840 stock driver 0x8034a02c: Forza's menu text picks its glyph
     * layer with a per-vertex mask (v4); after a pipeline change the draw
     * read v4 from offset 144 of the vertex instead of 64 (wrong letters). */
    { HLE_QUIRK_VI_AFTER_PIPELINE, "vi_after_pipeline", qualcomm_proprietary },
    /* Turnip: Halo's floors flashed unlit in single frames, its lighting
     * passes over the base pass split by a mid-frame kick; the stock Adreno
     * driver drew them right (A/B, 2026-10-14). */
    { HLE_QUIRK_EQ_DEPTH_STEP, "eq_depth_step", mesa_turnip },
    /* Turnip 26.3 (Adreno 650): Blood Wake's boat select and Crazy Taxi 3's
     * driver select showed the model in blocks only; both clear, draw a
     * backdrop with the depth test off, then the model. TU_DEBUG=nolrzfc
     * (LRZ cleared by a blit) drew them right (2026-10-22). */
    { HLE_QUIRK_LRZ_CLEAR, "lrz_clear", mesa_turnip },
    /* Turnip (tu_pipeline.cc: no colour attachments, a static dummy blend
     * group): Fatal Frame's afterimage (CONSTANT_ALPHA over the last frame)
     * dropped out on the frames whose post pass shared a command buffer with
     * its depth-only shadow pass, and the scene flickered (2026-10-23). */
    { HLE_QUIRK_BLEND_CONST_RESET, "blend_const_reset", mesa_turnip },
    /* ARMSX2 (GSDeviceVK.cpp): "Arm's Mali blob crashes in
     * vkCmdPushDescriptorSetKHR even where it advertises the extension".
     * malisx2 is not the blob: it serves push descriptors, so it keeps them. */
    { HLE_QUIRK_NO_PUSH_DESC, "no_push_desc", arm_blob },
    /* ARMSX2 after PPSSPP: depth vs stencil load ops that differ corrupt on Mali */
    { HLE_QUIRK_DS_SAME_LOAD, "ds_same_load", mali },
    /* ARMSX2 (tfx.glsl GPU_PROFILE_MALI) after PPSSPP's EQUAL_WZ_CORRUPTS_DEPTH */
    { HLE_QUIRK_Z_EQ_W, "z_eq_w", mali },
    { HLE_QUIRK_FRESH_CLEAR, "fresh_clear", not_adreno },
    /* ARMSX2 (VKSwapChain.cpp) after PPSSPP: older PowerVR swapchain widths */
    { HLE_QUIRK_SWAP_W32, "swap_w32", powervr_old },
    /* ARMSX2: "Mali-G615's timestamp queries never resolve" under Arm's
     * blob (malisx2 reports the same device name but resolves them); the
     * Mali-G52's r34p0 too (no_timestamps_on) */
    { HLE_QUIRK_NO_TIMESTAMPS, "no_timestamps", no_timestamps_on },
    /* Mali-G57 MC4, Arm's r40p0 (Anbernic RG556, Unisoc T820, GammaOS;
     * 2026-10-31): Morrowind lost the device 0.2 s into its loading screen,
     * every time, the kernel log "JS: Job Hard-Stopped (took more than 10
     * ticks)" and "GPU fault 0x4002 from job slot 0" (fragment). Its fixed-
     * function draws are W-buffered (ZENABLE 2); XBASED_HLE_DBGFLAGS=8 alone
     * (W-buffering off) ran it at 60 fps, 4, 16 and 1|2|32 still hung, and
     * caps -bindless,-bda,-ahb,-vk13 and -cbc changed nothing. */
    { HLE_QUIRK_NO_WBUF, "no_wbuf", mali_g57 },
    /* Mali-G52 MP2, Arm's r34p0 (an Anbernic RG Vita, Unisoc T618, Vulkan
     * 1.1, 2026-10-30): the host wait on the timeline semaphore returned
     * VK_ERROR_DEVICE_LOST mid-game ("vkWaitSemaphores", hle_tl_wait), across
     * titles and at random moments, while the GPU had run everything up to
     * the call. The counter query never failed, so the waits poll it
     * (hle_tl_sem_wait): no loss in ~40 minutes of play after, where before
     * a session lost the device several times. The watcher's wait, for a
     * value already submitted (back.c counts it after vkQueueSubmit2), lost
     * it too: not a wait before its signal. Mali-G57, the same r34p0 (a
     * Galaxy A03 user's diag log, 2026-10-26): JSRF lost the device at its
     * title screen in every run the same way, in the decoder's wait, every
     * submitted command buffer done and the GPU idle for 251 ms. r40p0 (the
     * RG556's, no_wbuf above) and r54p1 (the X6858's) ran without it and the
     * releases between are untested, so on for Arm's driver before r40;
     * XBASED_HLE_QUIRKS=+no_sem_wait tries it elsewhere. */
    { HLE_QUIRK_NO_SEM_WAIT, "no_sem_wait", arm_before_r40 },
    /* From Apple's tables, not seen on a Mac */
    { HLE_QUIRK_FOG_NAN, "fog_nan", moltenvk },
    /* Arm's driver (Mali-G77 MC9, r32p1, #824's log, 2026-12-20): with
     * several builders each build took as long as those before it (30, 40,
     * 53, 66, 81 ms, and up to 634). */
    { HLE_QUIRK_NO_INTERP, "no_interp", arm_proprietary },
    /* Turnip 27.0.0-devel (git-4679de8e41, a Xiaomi Mi 11i's Adreno 660,
     * 2026-12-27): Fable crashed as a new game began, building three of its
     * programs: "Unhandled ALU op: fmadz" in the phone's log. The releases
     * up to 26.2 turn that one into others. */
    { HLE_QUIRK_MULZ_MIN, "mulz_min", mesa_turnip },
    /* Adreno 660, the driver a Xiaomi Mi 11i comes with (Vulkan 1.1.128,
     * 2026-12-28): white squares, eight pixels a side, on Fable's ground and
     * its far walls in every picture (#925 has them on an Adreno 830). The
     * game clears its picture, draws its shadow map and comes back, and the
     * ground is tested as the shadow map's last draw was. Cured by recording
     * the depth test, its comparison and the depth write in the new pass, not
     * by the pipeline bound again, a full barrier before each pass or the
     * depth cleared another way; Turnip draws it right on the same phone. */
    { HLE_QUIRK_DEPTH_AFTER_PASS, "depth_after_pass", qualcomm_proprietary },
    /* The same phone and driver, the same night: Fable's glow came and went.
     * It is made from the picture through a small target that held a
     * character's shine earlier in the frame, and in five pictures of six it
     * was made of that shine again. The target had the right picture at the
     * frame's end, a copy of it before the read cured it, the validation
     * layer finds no barrier missing, and with the accesses named it is
     * right in every picture. */
    { HLE_QUIRK_NAME_ACCESSES, "name_accesses", qualcomm_proprietary },
};

static uint32_t g_defaults;

static void names(uint32_t mask, char *out, size_t len)
{
    size_t n = 0;
    out[0] = 0;
    for (size_t i = 0; i < ARRAY_SIZE(k_quirks); i++) {
        if (mask & k_quirks[i].bit) {
            n += (size_t)snprintf(out + n, n < len ? len - n : 0, "%s%s", n ? "," : "",
                                  k_quirks[i].name);
        }
    }
    if (!n) {
        snprintf(out, len, "-");
    }
}

/* The defaults with an override's "+name" / "-name" applied. */
static uint32_t apply(uint32_t mask, const char *spec)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", spec ? spec : "");
    for (char *save = NULL, *t = strtok_r(buf, ", ", &save); t; t = strtok_r(NULL, ", ", &save)) {
        bool off = *t == '-';
        const char *name = *t == '-' || *t == '+' ? t + 1 : t;
        uint32_t bits = 0;
        if (!strcmp(name, "all")) {
            for (size_t i = 0; i < ARRAY_SIZE(k_quirks); i++) {
                bits |= k_quirks[i].bit;
            }
        }
        for (size_t i = 0; i < ARRAY_SIZE(k_quirks); i++) {
            if (!strcmp(name, k_quirks[i].name)) {
                bits = k_quirks[i].bit;
            }
        }
        if (!bits) {
            hle_log("xbased-hle-back", "quirks: \"%s\" is not a quirk (ignored)", name);
        }
        mask = off ? mask & ~bits : mask | bits;
    }
    return mask;
}

static void set(uint32_t mask, const char *why)
{
    char on[256], def[256];
    g_hle_quirks = mask;
    names(mask, on, sizeof(on));
    names(g_defaults, def, sizeof(def));
    hle_log("xbased-hle-back", "quirks: %s (driver defaults %s%s%s)", on, def, why ? "; " : "",
            why ? why : "");
}

void hle_quirks_init(VkPhysicalDevice phys, bool legacy_vattr)
{
    HleDriver d = { .drv = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES },
                    .legacy_vattr = legacy_vattr };
    VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                       .pNext = &d.drv };
    vkGetPhysicalDeviceProperties2(phys, &p2);
    d.props = p2.properties;
    g_defaults = 0;
    for (size_t i = 0; i < ARRAY_SIZE(k_quirks); i++) {
        if (k_quirks[i].on && k_quirks[i].on(&d)) {
            g_defaults |= k_quirks[i].bit;
        }
    }
    hle_log("xbased-hle-back", "vk: driver \"%s\" (id %u) %s", d.drv.driverName, d.drv.driverID,
            d.drv.driverInfo);
    hle_quirks_title();
}

/* A run's start: the overrides read again over the driver's defaults (kept
 * for the process: the driver's) */
void hle_quirks_title(void)
{
    const char *e = nc_devenv("XBASED_HLE_QUIRKS");
    const char *why = "XBASED_HLE_QUIRKS";
    if (!e && (e = nc_debug_get("quirks"))) {
        why = "the ini's debug.quirks";     /* (#794) */
    }
    set(apply(g_defaults, e), e ? why : NULL);
}

void hle_quirks_poll(void)
{
    HLE_RUN_ARRAY(char, last, [NC_PROP_VALUE_MAX])
    HLE_RUN_STATIC(uint32_t, polls, 0)
    if (polls++ % 30) {
        return;
    }
    char v[NC_PROP_VALUE_MAX] = "";
    hle_prop_get("debug.xbased.quirks", v);
    if (strcmp(v, last)) {
        strcpy(last, v);
        set(apply(g_defaults, v), v[0] ? "debug.xbased.quirks" : NULL);
    }
}

