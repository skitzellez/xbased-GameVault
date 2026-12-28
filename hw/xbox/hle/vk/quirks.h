/*
 * xbased HLE GPU — Vulkan driver quirks: what a driver gets wrong that the
 * back end works around. Each quirk is a bit with a name and the drivers it
 * is on for by default, picked from the driver's identity at device
 * creation (quirks.c). A new one is a row in that table and a test of
 * hle_quirk() where the back end works around it.
 *
 * A/B on any driver: XBASED_HLE_QUIRKS at start, or the live property
 * debug.xbased.quirks: names separated by commas or spaces, "+name" (or the
 * bare name) on and "-name" off on top of the driver's defaults, "+all" /
 * "-all" every quirk. Empty: the driver's defaults.
 */
#ifndef HW_XBOX_HLE_VK_QUIRKS_H
#define HW_XBOX_HLE_VK_QUIRKS_H

#include "hw/xbox/hle/vk/vkdev.h"

#include <stdbool.h>
#include <stdint.h>

enum {
    /* Every dynamic state recorded again after a pipeline bind: for telling
     * whether a driver loses state a pipeline bind should keep (A/B; on for
     * no driver). */
    HLE_QUIRK_STATE_AFTER_PIPELINE = 1u << 0,
    /* A present with a semaphore to wait on waits for it on the CPU, the
     * queue held (Qualcomm's: Android's present asks the driver for a fence
     * over it): the presenter waits for its pass itself, unlocked, and
     * presents with nothing to wait for (vk/swapchain.c). On for Qualcomm's
     * and the drivers it hasn't been measured without (quirks.c);
     * -present_cpu_wait presents with the wait. */
    HLE_QUIRK_PRESENT_CPU_WAIT = 1u << 1,
    /* A vertex attribute whose address its component size doesn't divide
     * (Vulkan's rule: a float at a 2-byte boundary, as an Xbox vertex of 18
     * bytes puts every other one) is read wrong (AMD's vertex fetch), and the
     * meshes explode (Mali): such a binding's vertices are copied to the
     * arena with each attribute moved to an offset its components divide
     * (pb/pbdraw.c). */
    HLE_QUIRK_VB_ALIGN = 1u << 2,
#ifdef XBASED_DOZEN
    /* The same with every attribute at an offset 4 divides (D3D12 under
     * Mesa's Dozen, the Xbox build's Vulkan: the console's driver refuses an
     * input element at another offset, and its vertex fetch drops the low
     * bits of an address, so moving the binding instead reads garbage). */
    HLE_QUIRK_VB_ALIGN4 = 1u << 3,
#endif
    /* Triangle fans (and polygons) drawn as triangle lists, the indices
     * made here (pb/pbres.c). D3D12 draws fans only with
     * options15.TriangleFanSupported, which the Xbox's driver doesn't give,
     * and Dozen then rewrites each fan draw's indices with a compute shader
     * of its own and a barrier around it (Sniper Elite's title screen, its
     * ~700 draws a frame mostly fans, at 7 fps instead of 30). Metal has no
     * fans either, and MoltenVK converts a draw only when its pipeline was
     * made with the fan topology: set at draw time (extended dynamic
     * state), a fan went to Metal as a list, and each quad drawn as a fan
     * lost its second triangle (Halo, Halo 2, Dead or Alive 3 and Munch's
     * Oddysee on an M2 Pro, #821). */
    HLE_QUIRK_FAN_LISTS = 1u << 4,
#ifdef XBASED_DOZEN
    /* Textures laid out in the arena as D3D12 copies them in one go: each
     * level at a 512-byte boundary, its rows 256 bytes apart rounded up
     * (pb/pbres.c, HleCmdTex.row_align). Without
     * options13.UnrestrictedBufferTextureCopyPitchSupported, which the
     * Xbox's driver doesn't give, Dozen copies any other layout a row at a
     * time (SNK vs. Capcom's sprites in a fight: 38 fps instead of 58). */
    HLE_QUIRK_COPY_ALIGN = 1u << 5,
#endif
    /* No pipelines linked from libraries (vk/gpl.c): pipelines built whole,
     * the interpreters too. AMD's own drivers crash in the link itself, at
     * the first draw that needs a new one (Halo 2 on an RX 6600, #325;
     * Azurik's training room on a Radeon 890M, 24.8.1, #548), while every
     * validation check passes; drvcrash.c only turned them off from the run
     * after such a crash. */
    HLE_QUIRK_NO_GPL = 1u << 6,
#ifdef XBASED_DOZEN
    /* DXT cube maps decoded to A8R8G8B8 (pb/pbres.c), as on a GPU without
     * BC: the Xbox's driver samples parts of a BC cube black although its
     * faces hold the right blocks (read back after the copy, byte for
     * byte). */
    HLE_QUIRK_CUBE_DXT = 1u << 7,
    /* D32S8 with the pixel stage's 24-bit cut (draw.c HLE_PSH_ZCUT) for
     * D24S8, as on AMD's own drivers: the Xbox's GPU keeps a D24S8 image's
     * depth as a float, unrounded to 24 bits, and two passes over the same
     * surface (Halo 2's ground and its lighting, each player's shadow over
     * it) came out a hair apart and failed their depth test in scattered
     * pixels: dark, dotted ground and speckled shadows on Xbox Series.
     * Game Vault's own: numbered from the top, away from xbased's next ones
     * (as 8 it was VI_AFTER_PIPELINE too, and Scaler's shadow was a box). */
    HLE_QUIRK_FLOAT_DEPTH = 1u << 30,
#endif
    /* Binding a pipeline drops the dynamic vertex input: a draw whose input
     * equals the last one's (so the back end does not record it again)
     * fetches another layout's attributes. The narrow form of
     * HLE_QUIRK_STATE_AFTER_PIPELINE: the vertex input is recorded again
     * after a pipeline bind (vk/draw.c), and a signed blend is not drawn in
     * two passes, whose second binds a pipeline between the same vertices
     * (sblend_two_pass). */
    HLE_QUIRK_VI_AFTER_PIPELINE = 1u << 8,
    /* Two programs with the same invariant position math come out a depth
     * step apart when they run in different command buffers: an EQUAL pass
     * that does not write misses whole triangles. Such passes test a step
     * toward the eye (vk/draw.c eq_band, here one step) and discard in the
     * shader what is further in front, the depth buffer read as an input
     * attachment (hle_draw_zeq; the depth buffers made while it is on can
     * be read so, vk/surf.c). */
    HLE_QUIRK_EQ_DEPTH_STEP = 1u << 9,
    /* A depth clear by the pass's loadOp (an LRZ fast clear the driver keeps
     * on chip) is lost when the pass's first draws run without LRZ (the
     * depth test off: a backdrop): the depth-tested draws after them read
     * the LRZ state stored at the last pass's end and are rejected in blocks
     * of 128 x 32 pixels against the previous frame's depth. Such a pass is
     * preceded by an empty one of one pixel that clears depth, whose end
     * stores the cleared state (back.c open_pass). */
    HLE_QUIRK_LRZ_CLEAR = 1u << 10,
    /* A pipeline without a colour attachment sets the blend constants to
     * zero but keeps the ones set last as current: set again unchanged they
     * record nothing, and draws blending by them use zero. The first colour
     * draw after such a pipeline sets other constants before its own
     * (vk/draw.c). */
    HLE_QUIRK_BLEND_CONST_RESET = 1u << 11,
    /* From ARMSX2 (pcsx2/GS/Renderers/Vulkan GSDeviceVK, VKSwapChain), most of
     * them PPSSPP's first, for the drivers other than Adreno's. */
    /* vkCmdPushDescriptorSetKHR crashes even where the extension is listed
     * (Arm's driver): fbfetch's set 2 comes from a pool (vk/draw.c). Read
     * when the back end starts. */
    HLE_QUIRK_NO_PUSH_DESC = 1u << 12,
    /* A packed depth/stencil attachment whose depth and stencil load ops
     * differ corrupts (Mali): such a pass loads both and clears the other
     * aspect in it (back.c open_pass). */
    HLE_QUIRK_DS_SAME_LOAD = 1u << 13,
    /* A clip-space z equal to w corrupts the depth buffer (Mali): the vertex
     * shaders move such a vertex a hair inside (shader/ff.h). Read when the
     * back end starts: it changes the shaders. */
    HLE_QUIRK_Z_EQ_W = 1u << 14,
    /* A colour target's first pass loads its undefined contents (no clear
     * pending): zeros on Adreno, anything on GPUs that compress their
     * attachments (Mali's AFBC, Xclipse's DCC): it clears to zero there
     * (back.c open_pass). On for every driver but Adreno's (Qualcomm's and
     * Turnip). */
    HLE_QUIRK_FRESH_CLEAR = 1u << 15,
    /* Older PowerVR drivers corrupt the output unless the swapchain is a
     * multiple of 32 pixels wide: its width is rounded down to one. */
    HLE_QUIRK_SWAP_W32 = 1u << 16,
    /* Timestamp queries never resolve (Mali-G615, and the Mali-G52 under
     * Arm's r34p0): the GPU time profile (debug) is off, and so is the
     * frame-rate counter's GPU time (back.c hle_back_gpu_time). */
    HLE_QUIRK_NO_TIMESTAMPS = 1u << 17,
    /* A pixel shader that writes gl_FragDepth from vW (W-buffering) hangs
     * the fragment job until the kernel hard-stops it (Mali-G57, Arm's r40p0:
     * VK_ERROR_DEVICE_LOST, "Job Hard-Stopped", GPU fault 0x4002 on job slot
     * 0): W-buffered draws test and store the rasterizer's z instead
     * (vk/draw.c), as XBASED_HLE_DBGFLAGS bit 8 does. Read per draw. */
    HLE_QUIRK_NO_WBUF = 1u << 18,
    /* The host wait on a timeline semaphore (vkWaitSemaphores) returns
     * VK_ERROR_DEVICE_LOST and takes the session down, while the counter
     * query (vkGetSemaphoreCounterValue) keeps working: the waits poll the
     * counter in userspace instead (hle_tl_sem_wait, vk/timeline.c). On for
     * Arm's driver before r40, whose r34p0 lost the device this way on a
     * Mali-G52 (mid-game, across titles) and on a Mali-G57 (JSRF). */
    HLE_QUIRK_NO_SEM_WAIT = 1u << 19,
    /* A NaN or an infinity in a value the pixel stage reads interpolated may
     * not arrive (Apple's feature tables: kept from the M6's GPU on). The
     * fog of a draw D3D gave a NaN is none (Otogi's characters), so the
     * vertex stage writes numbers for them (shader/ff.h HLE_FOGNAN_*). */
    HLE_QUIRK_FOG_NAN = 1u << 20,
    /* New shaders without the interpreters, their draws left out until they
     * are built and never waited for, on two builders (vk/draw.c uber_setup,
     * vk/pipeasync.c). Arm's own compiler takes one pipeline after another:
     * an interpreter's two stages are 180 KB of SPIR-V, and the dozen of
     * them held up the game's own shaders. */
    HLE_QUIRK_NO_INTERP = 1u << 21,
    /* The vertex programs' product by the smaller factor (shader/ff.h
     * hle_mulz_glsl). Mesa's own instruction for the usual text, joined to a
     * sum with one factor negated, reached the last step of a Turnip's
     * compiler, which knows no such thing and crashed. */
    HLE_QUIRK_MULZ_MIN = 1u << 22,
    /* The depth and stencil tests set before a pass began don't reach the
     * low-resolution depth the GPU leaves blocks of 8x8 pixels out by: a
     * pass whose first draws go on with the tests of the one before (so the
     * back end does not record them again) is held against older depths, and
     * loses blocks. They are recorded again in each pass (back.c open_pass). */
    HLE_QUIRK_DEPTH_AFTER_PASS = 1u << 23,
    /* A barrier's "any write" and "any read" don't make a draw see what the
     * pass before rendered into the texture it samples: it reads what the
     * texture held before that. The barriers between any two uses name each
     * kind of access as well (hle_any_write, hle_any_read below). */
    HLE_QUIRK_NAME_ACCESSES = 1u << 24,
};

extern uint32_t g_hle_quirks;

static inline bool hle_quirk(uint32_t q)
{
    return (g_hle_quirks & q) != 0;
}

/* The accesses of a barrier between any two uses, as this driver takes them */
static inline VkAccessFlags2 hle_any_write(void)
{
    const VkAccessFlags2 named = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
    return VK_ACCESS_2_MEMORY_WRITE_BIT | (hle_quirk(HLE_QUIRK_NAME_ACCESSES) ? named : 0);
}

static inline VkAccessFlags2 hle_any_read(void)
{
    const VkAccessFlags2 named = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT |
                                 VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_UNIFORM_READ_BIT |
                                 VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT |
                                 VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
    return VK_ACCESS_2_MEMORY_READ_BIT | (hle_quirk(HLE_QUIRK_NAME_ACCESSES) ? named : 0);
}

/* The driver's quirks (the device is created; legacy_vattr: it has
 * VK_EXT_legacy_vertex_attributes on), and XBASED_HLE_QUIRKS. */
void hle_quirks_init(VkPhysicalDevice phys, bool legacy_vattr);
/* A run's start: XBASED_HLE_QUIRKS / the ini's debug.quirks applied again */
void hle_quirks_title(void);

/* Once a frame: debug.xbased.quirks changed. */
void hle_quirks_poll(void);

#endif
