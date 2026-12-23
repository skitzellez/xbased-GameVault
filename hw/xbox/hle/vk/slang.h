/*
 * xbased HLE GPU — RetroArch's slang shader presets (.slangp) through
 * librashader, loaded at the first preset from librashader.dll /
 * librashader.so beside the program: a preset's passes recorded into the
 * presenter's command buffer (vk/swapchain.c). Its thread only.
 */
#ifndef HW_XBOX_HLE_VK_SLANG_H
#define HW_XBOX_HLE_VK_SLANG_H

#include "hw/xbox/hle/vk/back_int.h"

typedef struct HleSlang HleSlang;

/* An image of a chain's: its handle, format and size. */
typedef struct HleSlangImg {
    VkImage img;
    VkFormat fmt;
    uint32_t w, h;
} HleSlangImg;

/* The library loads (once) and the device can run its passes; false: why. */
bool hle_slang_ready(char *why, size_t n);
/* The chain of the preset at path (its shaders built, its textures uploaded:
 * submitted and waited for here), NULL and why when it can't be made. */
HleSlang *hle_slang_new(const char *path, char *why, size_t n);
/* The chain's passes into cb, from in (SHADER_READ_ONLY_OPTIMAL) into out
 * (COLOR_ATTACHMENT_OPTIMAL, left so) over the viewport vp (x, y, w, h in
 * out's pixels); frame: the frames shown so far (the shaders' FrameCount),
 * sub of nsub: the refresh within the frame (the subframes' shaders: 1 of
 * 1 for the others), fps the frame rate. Not inside a rendering. */
bool hle_slang_frame(HleSlang *s, VkCommandBuffer cb, uint64_t frame, const HleSlangImg *in, const HleSlangImg *out,
                     const float vp[4], uint32_t sub, uint32_t nsub, float fps);
/* A chain freed (the GPU done with what it recorded). */
void hle_slang_free(HleSlang *s);
/* Its parameters: every one at the preset's own value, then those of
 * params ("name=value;...") at theirs. */
void hle_slang_set_params(HleSlang *s, const char *params);

#endif
