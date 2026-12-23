/*
 * xbased HLE GPU — what every shader generator shares, the push constants
 * and the GLSL below, and the pixel stage of a draw without combiners (pure).
 * The key is built by the back end from the draw state; the generator emits
 * GLSL 4.50 for glslang. (The fixed-function vertex stage: ffhw.h.)
 *
 * Interface shared with vk/draw.c:
 * - set 0: binding 0 sampled images[], binding 1 samplers[] (bindless);
 * - push constants: HleFfPush.
 */
#ifndef HW_XBOX_HLE_SHADER_FF_H
#define HW_XBOX_HLE_SHADER_FF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HLE_FF_STAGES 4

/* The pixel stage of a draw made before the title pushes any register
 * combiners (psh.h's): the vertices' colour, the specular one added, fog and
 * the alpha test. */
typedef struct HleFfPsKey {
    uint32_t was_st[40];              /* 0 always, and the byte after them: texture stages'
                                         states there once, their place kept for the
                                         records made with the key */
    uint8_t was_nstages;
    uint8_t alpha_test;               /* ALPHATESTENABLE */
    uint8_t alpha_func;               /* D3DCMP_* - 0x200 (0..7) */
    uint8_t specular;                 /* SPECULARENABLE (add specular) */
    uint8_t flat;
    uint8_t fog;                      /* 0 off; FOGTABLEMODE + 1 (NONE 1 .. LINEAR 4) */
    uint8_t point_sprite;             /* POINTSPRITEENABLE on a point list (the same
                                         shader; in the keys recorded) */
    uint8_t out_bgra;                 /* 8-bit (B8) target: it stores blue */
    uint8_t wbuf;                     /* W-buffering: depth = vW (HLE_WBUF_*_GLSL) */
    uint8_t sblend;                   /* the NV2A's signed blend equations, any factors
                                         (the fixed-function blend is off): the target's
                                         pixel (uFb, set 2) as its byte is and the
                                         output as a two's-complement one, 1 dst + src
                                         (ADDSIGNED), 2 dst - src (REVSUBTRACTSIGNED),
                                         from 0 to 255 (draw.c signed_blend); or one of
                                         the two passes the GPU blends, no uFb: the
                                         output's positive part 3, its negative part's
                                         size 4 (draw.c sblend_two_pass) */
    uint8_t fbfetch;                  /* HLE_FB_ZEQ's bits: the stored depth read (uZb) */
    uint8_t two_d;                    /* a 2D draw at a resolution scale (HleCmdDraw flat2d) */
} HleFfPsKey;

/* Push constants (std430 layout, <= 256 bytes: 256 used); HLE_PUSH_GLSL
 * declares the same block for every generator. */
typedef struct HleFfPush {
    float mvp[16];                    /* 0-5 the fog left (vsh.c tail), 8 and 9
                                         HLE_ZRANGE_GLSL's, 6 a wide line's half width
                                         (vk/draw.c line_quads); once a matrix */
    float vp[2];                      /* D3D screen pixels -> NDC: 2 aa / target w,
                                         -2 aa / target h, then + (-1, 1) (aa: the
                                         NV2A's antialiasing scale, else 1) */
    uint32_t bump3[2];                /* stage 3's BUMPENVMAT (as bump) */
    uint32_t tex[HLE_FF_STAGES];      /* image index | sampler index << 16, bits
                                         28: HLE_TEX_SMOOTH2D, 29-30: HLE_TEX_CONV,
                                         31: HLE_TEX_NEAREST */
    uint32_t tfactor;                 /* 0 (the texture stages' factor once) */
    uint32_t bumpl[3];                /* stages 1..3: BUMPENVLSCALE, LOFFSET (half
                                         pair) */
    float alpha_ref;                  /* ALPHAREF / 255 */
    uint32_t flags;                   /* bit s: stage s samples a linear texture
                                         (texel coordinates); bit 8 + s: that
                                         texture is a surface rendered at the
                                         resolution scale (not a small target,
                                         at 1x: vk/draw.c stage_slot); bits
                                         12, 13: HLE_TEXEL_EDGE_FLAG,
                                         HLE_FLAT2D_FLAG; 14, 15:
                                         HLE_AA_X2_FLAG, HLE_AA_Y2_FLAG; bits
                                         16-23: the target's scale (point
                                         sizes), 24-31: the resolution scale
                                         (those surfaces' texels) */
    float zscale;                     /* vertex programs: 1 / depth maximum (2^-n for
                                         the integer formats: HLE_ZNORM_GLSL) */
    uint32_t fog_color;               /* FOGCOLOR (D3DCOLOR) */
    float fog[4];                     /* FOGSTART, FOGEND, FOGDENSITY; [3] HLE_PSH_RECT's
                                         (no draw asks for it now) */
    uint32_t psc[20];                 /* pixel shaders: C0[8], C1[8], final C0, C1
                                         (D3DCOLOR), W-buffer offset and slope */
    float scr[4];                     /* (bits) a linear texture's size and address modes
                                         a stage (HLE_NVRECT_GLSL, HLE_PSH_RECT4) */
    uint32_t bump[4];                 /* pixel shaders: BUMPENVMAT 00, 01 | 10, 11
                                         (half-float pairs) of stage 1 (xy) and
                                         stage 2 (zw); each stage has its own
                                         (Halo 2's water distorts its reflection
                                         a quarter as much as the rest) */
} HleFfPush;

/* The NV2A antialiases on x (bit 14) or y (bit 15): its scale on that axis is
 * 2, else 1 (its modes are 1 x 1, 2 x 1 and 2 x 2). */
#define HLE_AA_X2_FLAG 16384u
#define HLE_AA_Y2_FLAG 32768u
/* A point's size is in the console's pixels, and an antialiased target has
 * 2 x 2 of its own in each (its samples): the points' size there (2 x 1:
 * one, a point is square). Juiced tests the sun's visibility with a 16
 * pixel point and lets it glare only near the 1024 samples the console
 * counts for it in 2 x 2; drawn 16 target pixels wide it counted 256 and
 * the sun stayed a flat disk (#547). The point quads' size in NDC (vk/draw.c
 * point_quads) is the target's width or height in console pixels over it. */
#define HLE_POINT_AA_GLSL "((pc.flags & 49152u) == 49152u ? 2.0 : 1.0)"

#define HLE_PUSH_MEMBERS_GLSL \
    "  mat4 mvp;\n  vec2 vp;\n  uvec2 bump3;\n  uvec4 tex;\n  uint tfactor;\n" \
    "  uint bumpl[3];\n" \
    "  float alpha_ref;\n  uint flags;\n  float zscale;\n  uint fog_color;\n" \
    "  vec4 fog;\n  uint psc[20];\n  vec4 scr;\n  uvec4 bump;\n"
#define HLE_PUSH_GLSL \
    "layout(push_constant, std430) uniform Push {\n" HLE_PUSH_MEMBERS_GLSL "} pc;\n"
/* The same block where the push constants are smaller (128 bytes, Vulkan's minimum):
 * a storage buffer, std430 as well (vk/draw.c, set 3) */
#define HLE_PUSH_SSBO_GLSL \
    "layout(set = 3, binding = 0, std430) readonly buffer Push {\n" HLE_PUSH_MEMBERS_GLSL "} pc;\n"

/* The block in a storage buffer (set by the back end before any shader is made) */
extern bool g_hle_push_ssbo;

/* A linear texture is addressed by texel within its own size (its image
 * rect), clamped, bordered or wrapped at its edges. One sampled from a larger
 * surface (a target's top-left part: Munch's Oddysee samples the top 128 rows
 * of its 128 x 2048 shadow target as a 128 x 128 texture, clamped) has its
 * texel coordinates kept inside that size first, as the stage's address mode
 * says: else the sampler's edges are the surface's, and the rows past the
 * texture's (black) drew a box over the ground. The push block's fog.w (bits,
 * vk/draw.c lin_rect; one stage a draw; vertex programs: a word a stage in
 * pc.scr, HLE_PSH_RECT4): width - 1 in 0-11, height - 1 in
 * 12-23 (the NV2A's are 4096 at most), U's and V's mode in 24-25 and 26-27 (0
 * clamp, 1 border, 2 wrap, 3 mirror), the stage's low bit in 28 and high bit
 * in 31, bit 29 set and 30 clear: as a float always a normal, finite number
 * (a driver may flush a denormal or quiet a NaN on its way through a float),
 * never 0. A coordinate outside the rect in border mode goes far outside the
 * image, to the sampler's border colour; every mode ends kept half a texel of
 * the image (e: 0.5 over the resolution scale for a scaled surface) inside the
 * edges, so filtering never reaches a texel past them (a wrap's seam blends
 * with its edge texel instead of the opposite one). Emitted only for the keys
 * that ask (HlePshKey.vol's HLE_PSH_RECT, HLE_PSH_RECT4). */
#define HLE_NVRECT_GLSL \
    "float nvaxis(float u, float n, uint m, float e) {\n" \
    "  if (m == 1u && (u < 0.0 || u > n)) return -65536.0;\n" \
    "  if (m == 2u) u -= n * floor(u / n);\n" \
    "  else if (m == 3u) { u -= 2.0 * n * floor(u / (2.0 * n)); u = u < n ? u : 2.0 * n - u; }\n" \
    "  return clamp(u, e, n - e);\n" \
    "}\n" \
    "vec2 nvrectr(vec2 uv, uint r, float e) {\n" \
    "  return vec2(nvaxis(uv.x, float((r & 0xFFFu) + 1u), (r >> 24) & 3u, e),\n" \
    "              nvaxis(uv.y, float(((r >> 12) & 0xFFFu) + 1u), (r >> 26) & 3u, e));\n" \
    "}\n" \
    "vec2 nvrect(vec2 uv, float e) { return nvrectr(uv, floatBitsToUint(pc.fog.w), e); }\n"

/* Mali (vk/quirks.h HLE_QUIRK_Z_EQ_W, set with g_hle_push_ssbo): a clip-space
 * z equal to w corrupts the depth buffer (PPSSPP's EQUAL_WZ_CORRUPTS_DEPTH,
 * ARMSX2): the vertex shaders end by moving such a vertex a hair inside. */
extern bool g_hle_glsl_zw;
#define HLE_ZW_NUDGE_GLSL "  if (gl_Position.z == gl_Position.w) gl_Position.z *= 0.999999;\n"

/* No depthClamp (vk/vkdev.h HleCaps.depth_clamp off): a
 * z-clamped draw's vertices (the key's zclamp) are clamped to the depth range
 * instead, so the near and far planes don't clip them; depth across a
 * primitive that crosses them comes from its clamped corners. */
extern bool g_hle_glsl_zclamp;
#define HLE_ZCLAMP_GLSL \
    "  if (gl_Position.w > 0.0) gl_Position.z = clamp(gl_Position.z, 0.0, gl_Position.w);\n"

/* No descriptor indexing (HleCaps.bindless off): a pixel shader's bindless arrays become the draw's own set (vk/draw.c
 * fixed_bind): sized (each stage's images, then the default sampler and each
 * stage's), indexed without nonuniformEXT (the push block's indices, the same
 * for the whole draw). g_hle_glsl_fixed: hle_glsl_fixed_slots rewrites the
 * generated text; its new length, 0 if it doesn't fit in cap. */
extern bool g_hle_glsl_fixed;
size_t hle_glsl_fixed_slots(char *src, size_t cap);

/* No LOD bias in samplers (HleCaps.lod_bias off, only with bindless off
 * too): the shader adds it. Its sampler index carries it, in 1/16 of a level
 * (at HLE_LODB_SHIFT, over the draw set's own places, vk/draw.c fixed_bind).
 * hle_glsl_lod_bias rewrites the text hle_glsl_fixed_slots made; its new
 * length, 0 if it doesn't fit in cap. */
#define HLE_LODB_SHIFT 3                /* in the index's 12 bits: 9, two's complement */
#define HLE_LODB_MAX   255
extern bool g_hle_glsl_lodb;
size_t hle_glsl_lod_bias(char *src, size_t cap);

/* No NaN or infinity kept between the stages (HLE_QUIRK_FOG_NAN): the vertex
 * shaders end by writing a fog value of NaN, which the pixel stage reads as no
 * fog, as one no title has, and an infinite one as a large one. */
extern bool g_hle_glsl_fognan;
#define HLE_FOGNAN_VS_GLSL "  vFog = isnan(vFog) ? 1e30 : clamp(vFog, -1e18, 1e18);\n"
#define HLE_FOGNAN_PS_GLSL "(isnan(fogf) || vFog > 1e20)"

static inline const char *hle_push_glsl(void)
{
    return g_hle_push_ssbo ? HLE_PUSH_SSBO_GLSL : HLE_PUSH_GLSL;
}

/* W-buffering (D3DRS_ZENABLE = D3DZB_USEW, NV2A z_perspective): the stored
 * depth is the perspective-correct w (in depth units, as the vertex program
 * left it) with the polygon offset in w: ZOFFSET + ZSLOPESCALE * max |dw|
 * (psc[18], psc[19], float bits; zero when SOLIDOFFSETENABLE is off). The
 * pixel generators declare vW (location 9, from the program vertex shader). */
#define HLE_WBUF_IN_GLSL "layout(location = 9) in float vW;\n"
/* Screen-space depth z (0 .. the buffer's maximum, 2^n - 1) to [0, 1] as
 * `out`: pc.zscale is 2^-n for the integer formats (pbdraw.c), and
 * z 2^-n + z 2^-2n is z / (2^n - 1) to float precision, both products exact
 * and summed once ("precise": not folded into one product, whose scale
 * float32 can't hold). The float nearest 1 / (2^24 - 1) is above it: a
 * vertex a step in front of the far plane (2^24 - 2) came out at 1.0, and
 * Super Monkey Ball Deluxe's movies, drawn there over a depth buffer cleared
 * to the far plane, failed their LESS test (black, the subtitles over it
 * drawn). Any other scale (a float depth buffer's, pbdraw.c zfloat_scale)
 * is the plain product. */
#define HLE_ZNORM_GLSL(z, out) \
    "  precise float " out " = " z " * pc.zscale + " z " * (pc.zscale == uintBitsToFloat(0x33800000u) ||\n" \
    "      pc.zscale == uintBitsToFloat(0x37800000u) ? pc.zscale * pc.zscale : 0.0);\n"
/* The draw's depth clip range (NV2A SET_CLIP_MIN and _MAX, D3D's viewport MinZ
 * and MaxZ): the rasterizer culls the samples outside it, whatever the
 * projection does. IndyCar Series draws the whole circuit's simple model with
 * a CLIP_MIN some hundreds of metres away and the detailed road nearer than
 * that; clipped at the near plane alone, the simple one's long triangles ran
 * over the road under the car (#803). pc.mvp[2] of a vertex program's draw:
 * x the range's start, y 1 / its length (0: the whole depth, nothing to do);
 * the range becomes the clip volume's and the host viewport's depth range
 * puts the depth back (vk/draw.c). */
#define HLE_ZRANGE_GLSL(zn) \
    "  if (pc.mvp[2].y != 0.0) " zn " = (" zn " - pc.mvp[2].x) * pc.mvp[2].y;\n"
/* A 24-bit depth step `d` (a float holding an integer 0..2^24 - 1) as the
 * float the buffer holds for it, d / (2^24 - 1) rounded once, as the CPU
 * converts a clear (pb/pbdraw.c clear). A shader's division may be 2.5 ulp
 * off, and the drivers multiply by the rounded reciprocal: below 1 an ulp
 * is a whole step, and 2^24 - 2 came out 1.0, level with a far clear
 * (Super Monkey Ball Deluxe's movies, LESS over a buffer cleared to the far
 * plane, black wherever the depth cut ran: AMD, #458). d 2^-24 is exact,
 * and so is its 2^-24th (the exponent moved: no product to fold); their sum
 * is the quotient to within 2^-48 of it, under it, rounded once, and ties
 * only at a power of two, where the quotient is past the tie: an ulp up. */
#define HLE_D24_STEP_GLSL(d, out) \
    "    { precise float zq = " d " * uintBitsToFloat(0x33800000u);\n" \
    "      precise float zr = zq + uintBitsToFloat(max(floatBitsToUint(zq), 0x0C000000u) - 0x0C000000u);\n" \
    "      " out " = bitCount(uint(" d ")) == 1u ? uintBitsToFloat(floatBitsToUint(zr) + 1u) : zr; }\n"
/* The clip z `out` whose division by w gives zn back: zn * w alone rounds,
 * and so does the rasterizer's division, and near the far plane a float
 * step is the 24-bit buffer's own step, so a depth could land a step or
 * two off. Jet Set Radio Future draws each Graffiti menu icon, then the
 * tile's face a step or two behind it under LESSEQUAL: the face came out
 * level with the icon or in front of it, and the icons were gone (#572).
 * Moved one float step at a time toward zn, twice at most.
 * Never past w for a depth the buffer holds: a shader's division may be
 * off by a step, w / w too (seen on the Xbox Series' GPU), and a
 * vertex at the far plane then moved a step past it was clipped. Teenage
 * Mutant Ninja Turtles draws its menus' backgrounds there, all four
 * corners, and they were gone (#849). */
#define HLE_ZCLIP_GLSL(zn, w, out) \
    "  precise float " out " = " zn " * " w ";\n" \
    "  for (int zi = 0; zi < 2; zi++) {\n" \
    "    precise float zq = " out " / " w ";\n" \
    "    if (zq != " zn " && " out " != 0.0) " out " = uintBitsToFloat(floatBitsToUint(" out ") +\n" \
    "        ((zq < " zn ") == (((floatBitsToUint(" out ") ^ floatBitsToUint(" w ")) >> 31) == 0u) ?\n" \
    "         1u : 0xFFFFFFFFu));\n" \
    "  }\n" \
    "  if (" zn " >= 0.0 && " zn " <= 1.0 && abs(" out ") > abs(" w ")) " out " = " w ";\n"
/* DP4 (DP3: w 0, DPH: a.w 1) rounded once, as the NV2A's: the products
 * and their sum kept exact (each product's error by fma, the sum's by the
 * two-sum steps) and rounded at the end. A plain dot rounds each product
 * and each partial sum, and in that same menu an icon's depth and its
 * face's (the same DP4 row over 924.19 and 924.28) came out the same
 * float, where the NV2A has them a step apart. A product past the float
 * range takes the plain dot. */
#define HLE_NVDOT_GLSL \
    "float nvdot(vec4 a, vec4 b) {\n" \
    "  precise vec4 p = a * b;\n" \
    "  precise vec4 e = fma(a, b, -p);\n" \
    "  precise float s = p.x + p.y, t = s - p.x;\n" \
    "  precise float r = (p.x - (s - t)) + (p.y - t);\n" \
    "  precise float s2 = s + p.z;\n" \
    "  t = s2 - s;\n" \
    "  r += (s - (s2 - t)) + (p.z - t);\n" \
    "  precise float s3 = s2 + p.w;\n" \
    "  t = s3 - s2;\n" \
    "  r += (s2 - (s3 - t)) + (p.w - t);\n" \
    "  precise float o = s3 + (r + ((e.x + e.y) + (e.z + e.w)));\n" \
    "  return isnan(o) ? dot(a, b) : o;\n" \
    "}\n"
/* first in main (derivatives before any discard), stored last */
#define HLE_WBUF_CALC_GLSL \
    "  float wRaw = vW + uintBitsToFloat(pc.psc[18]) + uintBitsToFloat(pc.psc[19]) *\n" \
    "      max(abs(dFdx(vW)), abs(dFdy(vW)));\n" \
    HLE_ZNORM_GLSL("wRaw", "wN") \
    "  float wDepth = clamp(wN, 0.0, 1.0);\n"
#define HLE_WBUF_STORE_GLSL "  gl_FragDepth = wDepth;\n"

/* A transparent white border (0x00FFFFFF) where the device has no custom
 * border colours (Xbox Series' driver): the stage's sampler has a transparent
 * black one and pc.tex's bits 29-30 both set (HLE_TEX_BORDER_WHITE: the
 * convolution's kernel 3, which no filter has) ask for the white this adds back, by how much of the filtered sample lies
 * outside the texture (bilinear: 1 a texel past the edge, 0 a half texel
 * in). The alpha stays 0 there, as the console's. Halo 2's player shadows
 * are a 128x128 texture with it, projected around each player: as black,
 * the ground past its square went dark, a box around the player. */
#define HLE_BORDER_WHITE_GLSL \
    "vec4 bwhite(uint s, uint ti, vec2 uv, vec4 c) {\n" \
    "  if ((pc.tex[s] & 0x60000000u) != 0x60000000u) return c;\n" \
    "  vec2 z = vec2(textureSize(sampler2D(uTex2D[nonuniformEXT(ti)], uSmp[0]), 0)), p = uv * z;\n" \
    "  vec2 w = clamp(min(p + 0.5, z + 0.5 - p), 0.0, 1.0);\n" \
    "  return vec4(c.rgb + (1.0 - w.x * w.y), c.a);\n" \
    "}\n"
/* EQUAL depth passes that do not write (vk/draw.c eq_band) test LESSEQUAL
 * toward the eye, which passes everything in front of the stored depth too:
 * under HLE_QUIRK_EQ_DEPTH_STEP these shaders discard what is more than a
 * few steps in front of it, read as an input attachment (set 2, binding 1).
 * Bits of the keys' fbfetch, by the depth buffer's step: D24, D16. The
 * declaration's input attachment index (HLE_IA_DEPTH) is stripped from the
 * SPIR-V (glsl_compile.c): one without an index reads the depth attachment
 * (local read's default map). */
#define HLE_FB_ZEQ24 0x20u
#define HLE_FB_ZEQ16 0x40u
#define HLE_FB_ZEQ (HLE_FB_ZEQ24 | HLE_FB_ZEQ16)
#define HLE_IA_DEPTH 7
#define HLE_ZEQ_DECL_GLSL \
    "layout(input_attachment_index = 7, set = 2, binding = 1) uniform subpassInput uZ;\n"
/* after the alpha test (the derivatives' neighbours are still running) */
#define HLE_ZEQ_TEST_GLSL(fb) \
    (((fb) & HLE_FB_ZEQ16) ? \
     "  if (gl_FragCoord.z < subpassLoad(uZ).r - 2.0 / 65535.0) discard;\n" : \
     "  if (gl_FragCoord.z < subpassLoad(uZ).r - 4.0 / 16777215.0) discard;\n")

/* NV2A's projective texture division: coordinates times 1/q, with 1/0 the
 * largest float and 0 times it 0, so q = 0 projects (0, 0, 0) to 0, never
 * NaN. NGB writes oT0 = 0 to turn far shadow receivers' lookups off (lit);
 * 0/0 left NaN in the shadow filter weights and those receivers black.
 * The third coordinate keeps a far wider range than the first two: a shadow
 * stage compares it as a 24-bit depth word (up to 16777215; cut at 1e7, every
 * compare against a far depth failed in nxdk_pgraph_tests'
 * Texture_shadow_comparator 3F24/3P24). */
#define HLE_NVPROJ_GLSL \
    "vec3 nvproj(vec4 t) {\n" \
    "  float iq = abs(t.w) > 1.0e-30 ? 1.0 / t.w : 3.0e38;\n" \
    "  vec3 p = t.xyz * iq;\n" \
    "  return vec3(clamp(p.xy, -1.0e7, 1.0e7), clamp(p.z, -1.0e30, 1.0e30));\n" \
    "}\n"

/* Screen positions v (D3D screen pixels) to where the NV2A rasterizer puts
 * them. It truncates them to 1/16 pixel, and D3D's screen-space offset
 * (0.53125: half a pixel and 1/32, the truncation's rounding bias) lands the
 * positions it gives on pixel centres, which the edge rules then decide.
 * Here every position moves by that 1/32 alone: the same place for D3D's
 * positions, and every vertex by the same amount. Truncating each vertex
 * moved them apart by up to 1/16 pixel: a decal's quad and the surface under
 * it (other vertices) tilted against each other by up to 1/16 of the depth
 * slope per pixel, at a grazing angle more than the decal stands off, and it
 * flickered out as the camera moved (Burnout 3's road stains and manhole
 * covers, Dead or Alive 2's eaves shadows). */
#define HLE_SUBPIXEL_GLSL(v) \
    "  " v " = " v " - 0.03125;\n"

/* Screen positions v (D3D screen pixels, after HLE_SUBPIXEL_GLSL) at a
 * resolution scale s > 1 (HleFfPush.flags bits 16-23; bit 12: the NV2A's
 * antialiasing, whose texels are its samples: not then). The NV2A covers a
 * texel an edge's line passes through the centre of when it is a left or
 * top edge and not when right or bottom; scaled, such an edge crosses the
 * middle of the texel's s x s image pixels and covers about half of them.
 * D3D's full-target quads start on the first texel's centre (its 0.53125
 * offset, to 0.5): scaled they left the image's first column and
 * row as an earlier pass left them, and Splinter Cell Chaos Theory's bloom
 * blurred the blue its EMF vision had left there into a band along the
 * frame's left and top. Positions on a texel's centre move to its first
 * image pixel's: the texel is covered, or not, whole. 3D draws move those
 * alone (a vertex placed apart from the rest tilts a decal against its
 * surface).
 *
 * A 2D draw's (HLE_FLAT2D_FLAG) vertices move to where the console's
 * coverage changes: first to the 1/16 pixel the NV2A's truncation puts them
 * on (here within [-1/32, 1/32) of it: HLE_SUBPIXEL_GLSL), then to the edge
 * of the console pixel whose centre that edge decides, p = ceil(x - 0.5),
 * one rule for left and right edges both, top and bottom too. Each console
 * pixel then is the same primitive's over all its image pixels, the one the
 * NV2A draws it with, and snap2d reads it there, in that primitive. Moved
 * only onto the image's pixel centres, the edges between 2D tiles stayed
 * where they lie: Sonic Heroes' title art, tiles at 256.22 and on as it
 * slides in, put an image pixel on one side and its console pixel's centre
 * on the other at 2x, read past its tile's texture into the next texel row,
 * a seam down and across the picture (#565); Fable's title tiles, 2e-5
 * pixel apart (their corners' float error), one moved and the other didn't,
 * a row of image pixels between them showing the black under the
 * background (#484). The texture coordinates stay where the console has
 * them: the pixel stage gets the vertices' console places (vSnap.xy, the
 * 1/16 ones) and their moved ones (zw), both interpolated without
 * perspective, and reads each coordinate where the image pixel lies on the
 * console's quad (HLE_UNSNAP_GLSL). Moved with the vertices, each texel's
 * image ran 0.42 of a texel (at 6x) past where the NV2A's samples stop,
 * and a font's quad sampled its neighbour's first column along its right
 * and bottom edges, a second line beside every letter of Area 51's HUD and
 * menus. Points and lines keep their places (bit 12 set for them: vk/draw.c),
 * a point's square on its centre. The vertex stages declare
 * HLE_SNAP_OUT_GLSL and clear vSnap first. */
#define HLE_TEXEL_EDGE_FLAG 4096u
#define HLE_TEXEL_EDGE_GLSL(v) \
    "  { uint rsc = (pc.flags >> 16) & 255u;\n" \
    "    if (rsc > 1u && (pc.flags & 4096u) == 0u) {\n" \
    "      if ((pc.flags & 8192u) != 0u) {\n" \
    "        vSnap.xy = floor(" v " * 16.0 + 0.5) * 0.0625;\n" \
    "        " v " = ceil(vSnap.xy - 0.5);\n" \
    "        vSnap.zw = " v ";\n" \
    "      } else {\n" \
    "        " v " -= vec2(equal(fract(" v "), vec2(0.5))) * (0.5 - 0.5 / float(rsc)); } }\n" \
    "    if (rsc > 1u && (pc.flags & 8192u) != 0u)\n" \
    "      vKey = vec4(equal(ivec4(gl_VertexIndex & 3), ivec4(0, 1, 2, 3))); }\n"
/* vSnap (2D draws): xy the vertex's place on the console, zw where it was
 * moved to (D3D screen pixels) */
#define HLE_SNAP_OUT_GLSL "layout(location = 22) noperspective out vec4 vSnap;\n" \
    "layout(location = 23) noperspective out vec4 vKey;\n"
/* A 2D draw's pixel stage (vk/draw.c two_d, decided on the CPU once a
 * draw: positions without perspective on the frame, whatever matrix or
 * program places them, no depth test that decides anything, a texture of
 * the console's resolution: a menu's, a HUD's, a font's), at a resolution
 * scale, reads its textures as the console does; only its shaders have this
 * code (the keys' two_d, HLE_FLAT2D_FLAG for the interpreters), every other
 * draw's samples as interpolated and costs what it did before it.
 *
 * unsnap: t (an interpolated texture coordinate) where the image pixel lies
 * on the console's primitive, not the moved one (HLE_TEXEL_EDGE_GLSL): t is
 * the console's at vSnap.xy, the point of its primitive with the same
 * weights, and moves by its derivatives as far as vSnap.xy is from the image
 * pixel (vSnap.zw), in image pixels through vSnap.xy's own derivatives.
 *
 * snap2d (s: the stage, a 2D one; t unsnapped), without the 2D smoothing
 * (HLE_TEX_SMOOTH2D): a texture of the console's
 * resolution (HleFfPush.flags bit 4 + s clear: not a target at the
 * resolution scale) that the console's pixels cross a texel or more of each
 * (a font's, an icon's, 1:1) is read where the NV2A reads it, at the centre
 * of the console pixel the image pixel lies in: the console's picture of
 * the quad, each of its pixels on the image's. Bilinear at every image
 * pixel, the outer ones of each quad took up to 42% of the texel past its
 * edge, the next glyph's, a thin line beside each letter (Area 51); read so
 * only over quads on the console's pixel grid, the letters of one word set
 * off that grid (Prince of Persia: The Sands of Time's menus, proportional
 * places at the depth they stand in) came out some sharp, some smooth. A
 * texture stretched over more pixels than texels keeps its smooth reading
 * (its edge texels barely move), and a target at the scale keeps its own
 * detail. A texture drawn smaller than it is both ways (over 1.25 texels a
 * console pixel across and down: a font made at a higher resolution than the
 * screen's) keeps its reading at the image's pixels too: read at the console
 * pixels' centres it came out as the console shows it at 1x, its thin
 * strokes run together, and the 2D smoothing then softened those (the
 * Chinese letters of a translated Terminator 3 at 4x, #835). A target at
 * the scale read by its nearest texel, a texel a pixel: the texel the
 * console takes at each of its pixels' centres, and in it the image pixel's
 * own place. The console's rounding makes such a copy exact; at the image's
 * pixels the same coordinates fell on the texel before or after. Silent Hill
 * 2 pauses by drawing the last frame over the next, 640 x 480 pixels of 641 x
 * 481 texels: its picture closed in on itself a pixel a frame, in thirds at
 * 3x (#167). Both before
 * any discard (their derivatives), their branches
 * on the draw's words alone (uniform control flow).
 * In every draw's shaders (1.2.19, 1.2.21) the 2D reading cost Midnight
 * Club 3 at 5x 45%, then 14% more GPU time than 1.2.18 (#482); over its
 * screen-facing sprites and 256 x 256 effect passes, still 15% at 8x. */
#define HLE_FLAT2D_FLAG 8192u
/* A stage whose sampler takes the nearest texel (a point MAGFILTER or
 * MINFILTER) reads 1/256 of a texel into the quad: where a pixel's centre
 * lies on the edge of a quad, its coordinate is the vertex's own, on a
 * texel's edge, and the NV2A takes the texel on the quad's side of it;
 * interpolated here it came out a hair either way. Sonic Heroes' letters are
 * point sampled quads of a font texture: the column before each one's, the
 * end of its neighbour in the texture, a thin bar beside some of them
 * (#566). The pixels a quad keeps on its edges are its left and top ones,
 * so into it is the way its coordinates go to the right and down: 1/256 of
 * a texel on where they grow that way, back where they shrink. Capcom
 * Fighting Jam draws its fighters facing left as mirrored quads, their
 * coordinates shrinking to the right: on 1/256 on, the column on each
 * quad's left edge read its neighbour in the texture, lines through them
 * (#784). The way is each stage's coordinates' own (ndir), found before any
 * stage can discard; the shaders' sampler index is the 12 bits under the
 * flag, HLE_TEX_CONV and HLE_TEX_SMOOTH2D. */
#define HLE_TEX_NEAREST 0x80000000u
#define HLE_TEX_BORDER_WHITE 0x60000000u   /* Game Vault: HLE_BORDER_WHITE_GLSL; HLE_TEX_CONV's kernel 3 (1 and 2 are the filters') */
/* The convolution filters (pb/kelvin.c tss: MIN 7, D3D's QUINCUNX and
 * GAUSSIANCUBIC, the swap that filters an antialiased surface into the
 * frame): the stage's kernel in bits 29-30 of its texture word (1 quincunx,
 * 2 Gaussian), the sampler index in 16-27. Read with the bilinear sampler
 * alone, the swap of the Xbox dashboard's 2x2 surface took one of each
 * pixel's four samples: its menus' letters jagged at 1x, where the console
 * (and xemu) shows them smooth (#833). The Gaussian, (1 2 1) x (1 2 1) / 16
 * over the texels about the point, is four bilinear reads half a texel off
 * it; quincunx, the centre-corner 2x surface's (the XDK's antialiasing
 * filters page: the sample a half, the four corner samples about it an
 * eighth each, a corner sample a texel to each side, its row and the next),
 * three. A texel is the image's own: at a resolution scale the filter
 * spans as many of the scaled surface's samples as the console's. */
#define HLE_TEX_CONV 0x60000000u
#define HLE_TEX_CONV_SHIFT 29
#define HLE_CONV_GLSL \
    "vec4 sconv(uint ti, uint si, vec2 uv, uint k) {\n" \
    "  vec2 e = 1.0 / vec2(textureSize(sampler2D(uTex2D[nonuniformEXT(ti)], uSmp[0]), 0));\n" \
    "  if (k == 1u)\n" \
    "    return 0.5 * texture(sampler2D(uTex2D[nonuniformEXT(ti)], uSmp[nonuniformEXT(si)]), uv) +\n" \
    "           0.25 * texture(sampler2D(uTex2D[nonuniformEXT(ti)], uSmp[nonuniformEXT(si)]), uv + vec2(-1.0, 0.5) * e) +\n" \
    "           0.25 * texture(sampler2D(uTex2D[nonuniformEXT(ti)], uSmp[nonuniformEXT(si)]), uv + vec2(1.0, 0.5) * e);\n" \
    "  return 0.25 * (texture(sampler2D(uTex2D[nonuniformEXT(ti)], uSmp[nonuniformEXT(si)]), uv - 0.5 * e) +\n" \
    "                 texture(sampler2D(uTex2D[nonuniformEXT(ti)], uSmp[nonuniformEXT(si)]), uv + 0.5 * e) +\n" \
    "                 texture(sampler2D(uTex2D[nonuniformEXT(ti)], uSmp[nonuniformEXT(si)]), uv + vec2(-0.5, 0.5) * e) +\n" \
    "                 texture(sampler2D(uTex2D[nonuniformEXT(ti)], uSmp[nonuniformEXT(si)]), uv + vec2(0.5, -0.5) * e));\n" \
    "}\n"
#define HLE_CONV_CALL_GLSL(ti, si, s, uv) \
    "  if (((pc.tex[" s "] >> 29) + 3u & 3u) < 2u) return sconv(" ti ", " si ", " uv ", pc.tex[" s "] >> 29 & 3u);\n"
/* The 2D smoothing (#582), bit 28 of every stage's word in a 2D draw,
 * always on where vk/swapchain.c hle_present_smooth2d has it (the picture
 * scaled up bilinearly or by FSR, no preset, CRT filter or downsampling to
 * 1x; nearest and integer scaling keep the console's pixels square, and at
 * 1x snap2d leaves every read as it is). A stage the console's pixels cross
 * 0.75 texels or more of (each way; a point-sampled one always; one drawn
 * smaller than it is both ways, over 1.25, as interpolated: #835) comes out
 * as the console's picture scaled up bilinearly: each image pixel the
 * bilinear mix of the four console pixels about it, each read where the
 * NV2A reads it, at that pixel's centre with the stage's own filter, so a
 * point-sampled stage stays the console's (HLE_SAMP4_GLSL: four reads in
 * place of one, in 2D draws alone). Over a quad (a triangle with two sides
 * along the screen's axes, within 0.02 of an image pixel, found from vKey,
 * one-hot of each vertex's index & 3, distinct in a triangle of a list,
 * strip or quad: its three varying components are the triangle's weights,
 * their derivatives give each vertex's place from the pixel, tri2d, gTv) the
 * console pixels mixed are the quad's own, those past its first and last
 * console pixel centres the nearest one inside: read past them, a bilinear
 * read took the texel past the quad's edge, a dark line across Area 51's
 * pause panel at 2x (as xemu draws it). Where the texel past the edge is
 * clear, the edge pixel's alpha fades as the console's picture fades it
 * into what lies under the quad (two more reads in those pixels alone): the
 * left side of each of Area 51's letters, its glyph's first column, came
 * out hard. Read at the image's pixels, with only that outer half pinned
 * to the console's value, the two met in steps down every letter. Smoothing
 * the finished picture instead (1.2.32 to 1.4.4: the steps at the 2D
 * console pixels' edges found and spread in seven passes) cost Area 51 at
 * 6x 1.2 ms a frame on an RTX 4080, a fifth of its GPU time, and softened
 * 3D pixels it took for 2D ones; this costs 0.25 ms. */
#define HLE_TEX_SMOOTH2D 0x10000000u
/* the 2D smoothing's read (HLE_TEX_SMOOTH2D): name(s, uv) is base(s, uv)
 * at the four console pixel centres about the pixel, mixed bilinearly,
 * where snap2d set up the stage (gQ); base takes the stage's native
 * coordinates (before a linear texture's division) */
#define HLE_SAMP4_GLSL(name, base) \
    "vec4 " name "(uint s, vec2 uv) {\n" \
    "#ifdef HLE_2D\n" \
    "  if (gQ[s]) {\n" \
    "    vec4 o = gO[s];\n" \
    "    vec2 x = gSx[s], y = gSy[s], w = gW[s];\n" \
    "    vec4 c = mix(mix(" base "(s, uv + x * o.x + y * o.y), " base "(s, uv + x * o.z + y * o.y), w.x),\n" \
    "                 mix(" base "(s, uv + x * o.x + y * o.w), " base "(s, uv + x * o.z + y * o.w), w.x), w.y);\n" \
    "    vec2 eo = gEo[s], ew = gEw[s];\n" \
    "    if (ew.x > 0.0 && " base "(s, uv + x * eo.x).a < 0.002) c.a *= 1.0 - ew.x;\n" \
    "    if (ew.y > 0.0 && " base "(s, uv + y * eo.y).a < 0.002) c.a *= 1.0 - ew.y;\n" \
    "    return c;\n" \
    "  }\n" \
    "#endif\n" \
    "  return " base "(s, uv);\n" \
    "}\n"
#define HLE_NEAREST_DIR_GLSL \
    "vec2 gNd[4] = vec2[4](vec2(1.0), vec2(1.0), vec2(1.0), vec2(1.0));\n" \
    "vec2 ndir(uint s, vec4 t) {\n" \
    "  if ((pc.tex[s] & 0x80000000u) == 0u) return vec2(1.0);\n" \
    "  vec2 q = nvproj(t).xy, g = dFdx(q) + dFdy(q);\n" \
    "  return vec2(g.x < 0.0 ? -1.0 : 1.0, g.y < 0.0 ? -1.0 : 1.0);\n" \
    "}\n"
#define HLE_NEAREST_GLSL(ti) \
    "  if ((pc.tex[s] & 0x80000000u) != 0u)\n" \
    "    uv += gNd[s] * (1.0 / 256.0) / vec2(textureSize(sampler2D(uTex2D[nonuniformEXT(" ti ")], uSmp[0]), 0));\n"
/* tri2d, unsnap and snap2d: the stages' 2D reads in arrays by the stage
 * (HLE_UNSNAP_GLSL) or, for a shader that reads each stage as it sets it up
 * (the interpreters'), the one stage's (HLE_UNSNAP1_GLSL) */
#define HLE_UNSNAP_GLSL HLE_UNSNAP_GLSL_( \
    "bool gQ[4] = bool[4](false, false, false, false);\n" \
    "vec4 gO[4];\n" \
    "vec2 gSx[4], gSy[4], gW[4], gEo[4], gEw[4];\n", "[s]")
#define HLE_UNSNAP1_GLSL HLE_UNSNAP_GLSL_( \
    "bool gQ = false;\n" \
    "vec4 gO;\n" \
    "vec2 gSx, gSy, gW, gEo, gEw;\n", "")
#define HLE_UNSNAP_GLSL_(vars, ix) \
    "#define HLE_2D 1\n" \
    "layout(location = 22) noperspective in vec4 vSnap;\n" \
    "layout(location = 23) noperspective in vec4 vKey;\n" \
    "vec2 gTv[3];\n" \
    "bool gTri = false;\n" \
    vars \
    "void tri2d() {\n" \
    "  vec4 kx = dFdx(vKey), ky = dFdy(vKey);\n" \
    "  vec4 on = vec4(notEqual(abs(vKey) + abs(kx) + abs(ky), vec4(0.0)));\n" \
    "  if (on.x + on.y + on.z + on.w != 3.0) return;\n" \
    "  uint m = on.x == 0.0 ? 0u : on.y == 0.0 ? 1u : on.z == 0.0 ? 2u : 3u;\n" \
    "  uint a = (m + 1u) & 3u, b = (m + 2u) & 3u;\n" \
    "  vec2 ga = vec2(kx[a], ky[a]), gb = vec2(kx[b], ky[b]);\n" \
    "  float det = ga.x * gb.y - ga.y * gb.x;\n" \
    "  if (abs(det) < 1.0e-24) return;\n" \
    "  mat2 inv = mat2(gb.y, -gb.x, -ga.y, ga.x) / det;\n" \
    "  float ba = vKey[a], bb = vKey[b];\n" \
    "  gTv[0] = inv * vec2(1.0 - ba, -bb);\n" \
    "  gTv[1] = inv * vec2(-ba, 1.0 - bb);\n" \
    "  gTv[2] = inv * vec2(-ba, -bb);\n" \
    "  gTri = true;\n" \
    "}\n" \
    "vec4 unsnap(vec4 t) {\n" \
    "  if ((pc.flags & 12288u) != 8192u || ((pc.flags >> 16) & 255u) <= 1u) return t;\n" \
    "  vec4 dx = dFdx(t), dy = dFdy(t);\n" \
    "  vec2 ox = dFdx(vSnap.xy), oy = dFdy(vSnap.xy), d = vSnap.zw - vSnap.xy;\n" \
    "  float det = ox.x * oy.y - oy.x * ox.y;\n" \
    "  if (abs(det) < 1.0e-12) return t;\n" \
    "  vec2 k = vec2(d.x * oy.y - oy.x * d.y, ox.x * d.y - d.x * ox.y) / det;\n" \
    "  return t + dx * k.x + dy * k.y;\n" \
    "}\n" \
    "vec4 snap2d(uint s, vec4 t) {\n" \
    "  uint rsc = (pc.flags >> 16) & 255u;\n" \
    "  if (rsc <= 1u || (pc.flags & 8192u) == 0u) return t;\n" \
    "  vec4 dx = dFdx(t), dy = dFdy(t);\n" \
    "  if ((pc.flags & (16u << s)) != 0u) {\n" \
    "    if ((pc.tex[s] & 0x80000000u) == 0u || abs(t.w - 1.0) > 1.0e-4) return t;\n" \
    "    float r = float(rsc);\n" \
    "    vec2 u = (pc.flags & (1u << s)) != 0u ? vec2(1.0) :\n" \
    "        vec2(textureSize(sampler2D(uTex2D[nonuniformEXT(pc.tex[s] & 0xFFFFu)], uSmp[0]), 0)) / r;\n" \
    "    vec2 d = vec2(length(dx.xy * u), length(dy.xy * u)) * r;\n" \
    "    if (max(abs(d.x - 1.0), abs(d.y - 1.0)) > 0.0625) return t;\n" \
    "    vec2 o = (floor(gl_FragCoord.xy / r) + 0.5) * r - gl_FragCoord.xy, g = dx.xy + dy.xy;\n" \
    "    vec2 c = (t.xy + dx.xy * o.x + dy.xy * o.y) * u;\n" \
    "    vec2 n = floor(c + vec2(g.x < 0.0 ? -1.0 : 1.0, g.y < 0.0 ? -1.0 : 1.0) / 256.0) + 0.5;\n" \
    "    return vec4(t.xy + (n - c) / u, t.zw);\n" \
    "  }\n" \
    "  vec2 u = (pc.flags & (1u << s)) != 0u ? vec2(1.0) :\n" \
    "      vec2(textureSize(sampler2D(uTex2D[nonuniformEXT(pc.tex[s] & 0xFFFFu)], uSmp[0]), 0));\n" \
    "  float r = float(rsc);\n" \
    "  vec2 d = vec2(length(dx.xy * u), length(dy.xy * u)) * r;\n" \
    "  if ((pc.tex[s] & 0x10000000u) != 0u) {\n" \
    "    if (min(d.x, d.y) > 1.25) return t;\n" \
    "    vec2 c = (pc.tex[s] & 0x80000000u) != 0u ? vec2(1.0) : step(vec2(0.75), d);\n" \
    "    if (c.x + c.y == 0.0) return t;\n" \
    "    vec2 f = gl_FragCoord.xy, p = f / r - 0.5, i = floor(p);\n" \
    "    vec2 own = (floor(f / r) + 0.5) * r, h0 = (i + 0.5) * r, h1 = h0 + r, u0 = h0;\n" \
    "    if (gTri) {\n" \
    "      vec2 q0 = f + gTv[0], q1 = f + gTv[1], q2 = f + gTv[2];\n" \
    "      vec2 e = min(abs(q0 - q1), min(abs(q1 - q2), abs(q0 - q2)));\n" \
    "      if (e.x <= 0.02 && e.y <= 0.02) {\n" \
    "        vec2 lo = min(q0, min(q1, q2)), hi = max(q0, max(q1, q2));\n" \
    "        vec2 a = (floor((ceil(lo - 0.5) + 0.5) / r) + 0.5) * r;\n" \
    "        vec2 b = max(a, (floor((ceil(hi - 0.5) - 0.5) / r) + 0.5) * r);\n" \
    "        own = clamp(own, a, b); h0 = clamp(h0, a, b); h1 = clamp(h1, a, b);\n" \
    "      }\n" \
    "    }\n" \
    "    own = mix(f, own, c); h0 = mix(f, h0, c); h1 = mix(f, h1, c);\n" \
    "    vec2 l = vec2(notEqual(h0, mix(f, u0, c))), g = vec2(notEqual(h1, mix(f, u0 + r, c))) * (1.0 - l);\n" \
    "    gEo" ix " = l * (u0 - own) + g * (u0 + r - own);\n" \
    "    gEw" ix " = (l * (1.0 - (p - i)) + g * (p - i)) * c;\n" \
    "    vec4 tc = t + dx * (own.x - f.x) + dy * (own.y - f.y);\n" \
    "    vec2 q = nvproj(tc).xy;\n" \
    "    gQ" ix " = true;\n" \
    "    gO" ix " = vec4(h0 - own, h1 - own);\n" \
    "    gSx" ix " = nvproj(tc + dx).xy - q;\n" \
    "    gSy" ix " = nvproj(tc + dy).xy - q;\n" \
    "    gW" ix " = (p - i) * c;\n" \
    "    return tc;\n" \
    "  }\n" \
    "  vec2 o = (floor(gl_FragCoord.xy / r) + 0.5) * r - gl_FragCoord.xy;\n" \
    "  if (min(d.x, d.y) > 1.25) return t;\n" \
    "  o *= step(vec2(0.75), d);\n" \
    "  return t + dx * o.x + dy * o.y;\n" \
    "}\n"

/* GLSL source into buf (NUL-terminated); returns its length, or 0 if it did
 * not fit. */
size_t hle_ff_ps_glsl(const HleFfPsKey *k, char *buf, size_t cap);

#endif
