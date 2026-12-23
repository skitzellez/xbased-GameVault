/*
 * xbased HLE GPU — interpreter shaders ("uber"): one vertex stage and one pixel
 * stage that read the draw's vertex program and pixel-stage key from a buffer
 * (HLE_UBER_WORDS) instead of having them compiled in, for the draws whose own
 * pipeline (the stand-in, vk/draw.c) is still being built: they draw at once,
 * the specific pipeline replaces them when it is there. The arithmetic of their
 * own shaders (vsh.c, psh.c); the subset they cover is hle_uber_vs_ok /
 * hle_uber_ps_ok's, the other keys wait for their own pipeline as before. Pure:
 * text and words.
 */
#ifndef HW_XBOX_HLE_SHADER_UBER_H
#define HW_XBOX_HLE_SHADER_UBER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "hw/xbox/hle/shader/psh.h"
#include "hw/xbox/hle/shader/vsh.h"

/* The config, words of a UBO both stages read (binding 0 of a set of its own,
 * after the draws' layout's: uvec4 u[HLE_UBER_WORDS / 4]): the vertex key's,
 * the pixel key's, the program's steps. */
#define HLE_UBER_STEP_WORDS 12
#define HLE_UBER_STEPS_AT   64
/* the vertex attributes by location, for a vertex stage that reads the arrays
 * itself (pull, below): vk/draw.c uber_layout's words, 0 none */
#define HLE_UBER_LAYOUT_AT  (HLE_UBER_STEPS_AT + HLE_VSH_MAX_SLOTS * HLE_UBER_STEP_WORDS)
#define HLE_UBER_WORDS      (HLE_UBER_LAYOUT_AT + 16)
#define HLE_UBER_BYTES      (HLE_UBER_WORDS * 4)

/* word 4's switches */
#define HLE_UBER_V_FLAT     1u
#define HLE_UBER_V_SPECOFF  2u      /* spec_off: oD1 / oB1 read (0, 0, 0, 1) */
#define HLE_UBER_V_WBUF     8u
#define HLE_UBER_V_ZFREE    16u

/* GLSL of the two stages into buf (NUL-terminated); their length, 0 if it did not fit.
 * set: the config's. The pixel stage's depth: 0 the rasterizer's, 1 cut to a D24
 * buffer's steps (HLE_PSH_ZCUT), 3 W-buffering's (the others the rasterizer's):
 * hle_uber_fs_depth. */
/* pull: the vertex stage reads the arrays from a buffer of 32-bit words
 * (binding 1 of the config's set) rather than as inputs: one stage for every
 * vertex layout, where the layout is built into the pipeline (D3D12: each one
 * compiled the stage again, 60 to 300 ms on the Xbox Series X). The layout is
 * the config's (HLE_UBER_LAYOUT_AT), the arrays' places the draw's: words 10 to
 * 15 of pc.mvp, HLE_UBER_PULL_BIND of them (offset / 4) << 7 | stride / 4. */
#define HLE_UBER_PULL_BIND  6u
size_t hle_uber_vs_glsl(char *buf, size_t cap, unsigned set, bool pull);
/* An attribute's layout word: its type (HLE_UBER_AT_*), components, array and offset */
enum { HLE_UBER_AT_F32 = 1, HLE_UBER_AT_BGRA8, HLE_UBER_AT_UNORM8, HLE_UBER_AT_SNORM16, HLE_UBER_AT_SINT16,
       HLE_UBER_AT_UINT16 };
#define HLE_UBER_LAYOUT(type, n, bind, off) ((uint32_t)(type) | ((n) - 1u) << 3 | (bind) << 5 | (uint32_t)(off) << 9)
size_t hle_uber_fs_glsl(char *buf, size_t cap, unsigned set, unsigned depth, unsigned form);
unsigned hle_uber_fs_depth(const HlePshKey *k);
/* The pixel stage's full form: shadow buffers, bump-env and dot-product stages,
 * signed channels (the key has one); without them it builds in half the
 * driver's time, first */
bool hle_uber_fs_full(const HlePshKey *k);
/* The pixel stage's text for the key (hle_uber_fs_glsl's form): bit 0 the full
 * form, bit 1 a point sprite's (stage 3 reads gl_PointCoord: point lists alone) */
unsigned hle_uber_fs_form(const HlePshKey *k);

/* The program's steps as the vertex stage reads them, from word HLE_UBER_STEPS_AT:
 * how many (0: a slot that does not parse, or no final one) */
unsigned hle_uber_prog(const uint32_t *tokens, unsigned nslots, uint32_t *cfg);

/* The keys the interpreters draw as their own stages would (plain floats) */
bool hle_uber_vs_ok(const HleVshKey *k, const uint32_t *tokens, unsigned nslots);
bool hle_uber_ps_ok(const HlePshKey *k);

/* The fixed function's key (ffhw.h, push-buffer mode's as a program's tokens)
 * for the same vertex stage, from word HLE_UBER_STEPS_AT with no steps (false:
 * tokens are no such key), and the keys it draws */
bool hle_uber_ff(const uint32_t *tokens, unsigned nslots, uint32_t *cfg);
bool hle_uber_ff_ok(const HleVshKey *k, const uint32_t *tokens, unsigned nslots);

/* The keys' words (cfg[0 .. HLE_UBER_STEPS_AT)) */
void hle_uber_keys(const HleVshKey *vk, const HlePshKey *pk, uint32_t nsteps, uint32_t *cfg);

#endif
