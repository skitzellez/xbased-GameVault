/*
 * xbased HLE GPU — what the GPU makes of depths, found out by drawing.
 *
 * Games draw a surface again over itself, for its light or its shade, and
 * count on what the NV2A does: the second time it has the depths of the
 * first. Whether another GPU does is for its maker to know, so as xbased
 * starts a mesh of triangles is drawn twice, as two passes of a game are, and
 * the pixels of the second that fell behind the first's are counted. None, as
 * on NVIDIA's, AMD's and the Xbox Series X's: a pass that draws a surface
 * again is left as it is (vk/draw.c). Some: it gets the fewest steps toward
 * the eye that leave none, and with them a small part of the surface's slope.
 * (Mesa's software renderer is as far off as the slope is steep, once a
 * triangle begins at another corner: sixteen steps alone left one pixel in a
 * hundred behind, four with that part none.)
 *
 * Under W-buffering the depth is a value the pixel stage is given and stores,
 * a question of its own, asked with the same mesh: whether every pixel of the
 * second pass has the first's.
 *
 * The same goes for a polygon offset, whose constant is one step of the depth
 * buffer on the NV2A, and one or two on others, as their driver likes.
 *
 * One rule for every GPU, and no list of them to keep.
 */
#ifndef HW_XBOX_HLE_VK_ZCHECK_H
#define HW_XBOX_HLE_VK_ZCHECK_H

#include "hw/xbox/hle/vk/vkdev.h"

/* The drawing, on a thread of its own (hle_back_init, the device ready). */
void hle_zcheck_start(void);
/* Its answers into g_hvk.caps (zsteps, w_repeats, bias_unit), waited for if they aren't
 * there yet: before a run's first draw (hle_back_start). */
void hle_zcheck_take(void);

/* That part of the slope, in the image's pixels: two places of the grid the
 * rasterizer puts corners on. */
static inline float hle_redraw_slope(void)
{
    return 2.0f / (float)(1u << g_hvk.props.limits.subPixelPrecisionBits);
}

#endif
