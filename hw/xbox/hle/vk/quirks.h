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
    /* A present with a semaphore to wait on: the presenter waits for its
     * pass itself and presents with nothing to wait for (vk/swapchain.c).
     * On for every driver; -present_cpu_wait presents with the wait. */
    HLE_QUIRK_PRESENT_CPU_WAIT = 1u << 1,
    /* A vertex attribute whose address its component size doesn't divide
     * (Vulkan's rule: a float at a 2-byte boundary, as an Xbox vertex of 18
     * bytes puts every other one) is read wrong (AMD's vertex fetch): such a
     * binding's vertices are copied to the arena with each attribute moved to
     * an offset its components divide (pb/pbdraw.c). */
    HLE_QUIRK_VB_ALIGN = 1u << 2,
#ifdef XBASED_DOZEN
    /* The same with every attribute at an offset 4 divides (D3D12 under
     * Mesa's Dozen, the Xbox build's Vulkan: the console's driver refuses an
     * input element at another offset, and its vertex fetch drops the low
     * bits of an address, so moving the binding instead reads garbage). */
    HLE_QUIRK_VB_ALIGN4 = 1u << 3,
    /* Triangle fans (and polygons) drawn as triangle lists, the indices
     * made here (pb/pbres.c): D3D12 draws fans only with
     * options15.TriangleFanSupported, which the Xbox's driver doesn't give,
     * and Dozen then rewrites each fan draw's indices with a compute shader
     * of its own and a barrier around it (Sniper Elite's title screen, its
     * ~700 draws a frame mostly fans, at 7 fps instead of 30). */
    HLE_QUIRK_FAN_LISTS = 1u << 4,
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
     * pixels: dark, dotted ground and speckled shadows on Xbox Series. */
    HLE_QUIRK_FLOAT_DEPTH = 1u << 8,
#endif
};

extern uint32_t g_hle_quirks;

static inline bool hle_quirk(uint32_t q)
{
    return (g_hle_quirks & q) != 0;
}

/* The driver's quirks (the device is created; legacy_vattr: it has
 * VK_EXT_legacy_vertex_attributes on), and XBASED_HLE_QUIRKS. */
void hle_quirks_init(VkPhysicalDevice phys, bool legacy_vattr);

/* Once a frame: debug.xbased.quirks changed. */
void hle_quirks_poll(void);

#endif
