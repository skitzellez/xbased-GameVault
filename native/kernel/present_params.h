/*
 * xbased native core — whether a piece of a title's memory is its
 * D3DPRESENT_PARAMETERS, by its look (ex.c nc_kernel_av_title_scan).
 */
#ifndef NATIVE_KERNEL_PRESENT_PARAMS_H
#define NATIVE_KERNEL_PRESENT_PARAMS_H

#include "native/core/nc.h"

#include <stdbool.h>
#include <stdint.h>

enum NcPresentLook { NC_PP_NO, NC_PP_LIKE, NC_PP_SURE };

/* p: 0x34 bytes. Its start: a display mode's size, a format, a back buffer
 * count of 0 - 3, Windowed and EnableAutoDepthStencil 0 or 1, no flag but
 * D3D's own (0x3F1), a refresh of 0, 50 or 60. Other things start the same: a
 * picture's width, height and bytes a pixel with zeros after them read as
 * parameters without a flag, a 4:3 title's (ToeJam & Earl III's menus, 16:9,
 * came out narrow by one). A sure one has the rest as a title can give it
 * too: no window, a multisample type, a swap effect or else a depth buffer
 * asked for, that one of a depth format, a presentation interval. */
static inline enum NcPresentLook nc_present_look(const uint8_t *p)
{
    const uint32_t w = nc_rd32(p), h = nc_rd32(p + 4), fmt = nc_rd32(p + 8), count = nc_rd32(p + 12);
    const uint32_t windowed = nc_rd32(p + 28), autods = nc_rd32(p + 32), flags = nc_rd32(p + 40);
    const uint32_t hz = nc_rd32(p + 44);
    if ((w != 640 && w != 720 && w != 1280 && w != 1920) || (h != 480 && h != 576 && h != 720 && h != 1080) || !fmt ||
        fmt >= 0x80 || count > 3 || windowed > 1 || autods > 1 || (flags & ~0x3F1u) || (hz && hz != 50 && hz != 60)) {
        return NC_PP_NO;
    }
    const uint32_t ms = nc_rd32(p + 16), swap = nc_rd32(p + 20), window = nc_rd32(p + 24), ds = nc_rd32(p + 36);
    const uint32_t interval = nc_rd32(p + 48) & 0x7FFFFFFFu;
    /* D3DMULTISAMPLE_TYPE: 0, or samples across and down (1 - 3 each) under
     * its kind and filter (0x0011 none, 0x1021, 0x2022, 0x1233...) */
    const uint32_t type = ms & 0xFFFFu;
    const bool sampled = !type || (!(type & 0xCCCCu) && (type & 0x0Fu) && (type & 0xF0u));
    const bool depth = autods && ds >= 0x2A && ds <= 0x31;      /* D3DFMT_D24S8 - D3DFMT_LIN_F16 */
    const bool sure = !window && !windowed && ms < 0x100000 && sampled && swap <= 3 && (swap || depth) &&
                      (depth || !autods) && interval < 0x100;
    return sure ? NC_PP_SURE : NC_PP_LIKE;
}

#endif
