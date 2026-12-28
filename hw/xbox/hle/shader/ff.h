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
                                         size 4 (draw.c sblend_two_pass); or a fade's
                                         in a 16-bit target, 5 to 8 (HLE_FADE_GLSL) */
    uint8_t fbfetch;                  /* HLE_FB_ZEQ's bits: the stored depth read (uZb) */
    uint8_t two_d;                    /* 0: the 2D draws' code is the pixel shaders' (psh.c), this place kept
                                         for the recorded pipelines' sizes */
} HleFfPsKey;

/* One of the two passes of a fade in a 16-bit target (draw.c fade_two_pass),
 * sb 5 and 6 in R5G6B5, 7 and 8 in the 5-5-5 ones: what the console's cut
 * takes off a pixel, of the half step the GPU's rounding gives it, all but
 * half a byte (5, 7), and the output cut to the target's bits (6, 8) */
#define HLE_FADE_GLSL(sb) \
    "  { float g = " sb " > 6 ? 32.0 : 64.0;\n" \
    "    vec3 n = vec3(32.0, g, 32.0);\n" \
    "    if ((" sb " & 1) != 0) oColor = vec4((0.5 - n / 512.0) / (n - 1.0), 0.0);\n" \
    "    else oColor.rgb = floor(floor(clamp(oColor.rgb, 0.0, 1.0) * 255.0 + 0.5) * n / 256.0) / (n - 1.0); }\n"

/* Push constants (std430 layout, <= 256 bytes: 256 used); HLE_PUSH_GLSL
 * declares the same block for every generator. */
typedef struct HleFfPush {
    float mvp[16];                    /* 0-5 the fog left (vsh.c tail), 6 a wide line's
                                         half width (vk/draw.c line_quads), 7
                                         HLE_ZCLIP_INV_GLSL's, 8 and 9 HLE_ZRANGE_GLSL's
                                         (under W-buffering HLE_WBUF_*_GLSL's); once a
                                         matrix */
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

/* mulz(a, b), the vertex programs' product: 0 where either factor is,
 * whatever the other. Mesa's compilers know the usual text for an instruction
 * of their own. Where one can't compile that (HLE_QUIRK_MULZ_MIN) the smaller
 * factor tells, against the smallest normal number, which they leave as it
 * is, and madz(a, b, c) picks the whole sum the same way. */
extern bool g_hle_glsl_mulz_min;
const char *hle_mulz_glsl(void);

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
 * corners, and they were gone (#849).
 * A corner past 1e9 is as good as at infinity, and a projection leaves
 * those just past the far plane (z is far / (far - near) times w). A model
 * under a broken matrix has them in front of the eye and behind it at once,
 * all on one spot of the screen: the NV2A, which takes a triangle's area
 * from there, draws none of it, where a host clips it in front of the eye
 * and the far plane takes the whole of it only up to the rounding of each
 * corner's z and w. What that left covered the screen: seven spectators of
 * RalliSport Challenge 2's Tallbacken stage have a piece of text for a
 * matrix, on the disc itself (#417). Those corners go eight float steps
 * farther. */
#define HLE_ZCLIP_FIT_GLSL(zn, w, out) \
    "  for (int zi = 0; zi < 2; zi++) {\n" \
    "    precise float zq = " out " / " w ";\n" \
    "    if (zq != " zn " && " out " != 0.0) " out " = uintBitsToFloat(floatBitsToUint(" out ") +\n" \
    "        ((zq < " zn ") == (((floatBitsToUint(" out ") ^ floatBitsToUint(" w ")) >> 31) == 0u) ?\n" \
    "         1u : 0xFFFFFFFFu));\n" \
    "  }\n" \
    "  if (" zn " >= 0.0 && " zn " <= 1.0 && abs(" out ") > abs(" w ")) " out " = " w ";\n" \
    "  if (" zn " > 1.0 && abs(" w ") > 1e9) " out " += abs(" w ") * 1e-6;\n"
#define HLE_ZCLIP_GLSL(zn, w, out) \
    "  precise float " out " = " zn " * " w ";\n" \
    HLE_ZCLIP_FIT_GLSL(zn, w, out)
/* The same, the draw's depths upside down in the clip volume where vk/draw.c
 * has them so (pc.mvp[7] 1; the viewport's depth range runs from 1 to 0 and
 * puts them back: HleCaps.zinv). A vertex's depth reaches the buffer through
 * the rasterizer's own division, not the shader's, which the text above
 * checks itself against. Far off, where a world's depths lie within a few
 * hundredths of 1 and a float step is the 24-bit buffer's own, it came out a
 * step or two off: 60% of a triangle's pixels had the depth the console
 * stores on an RTX 4080, under half on a Radeon 890M. The distance from the
 * far plane is a small number there and its error nothing: 95% have it on
 * both. Sonic Heroes draws the letters over a sleeping enemy half a step in
 * front of their balloon, and pieces of them were gone (#564). Under half the
 * range, up to twice the near plane's distance, the plain way is the closer
 * one, but a step is next to nothing there. */
extern bool g_hle_glsl_zinv;
#define HLE_ZCLIP_INV_GLSL(zn, w, out) \
    "  precise float " out ";\n" \
    "  if (pc.mvp[1].w != 0.0) {\n" \
    "    " out " = (1.0 - " zn ") * " w ";\n" \
    "    if (" zn " > 1.0 && abs(" w ") > 1e9) " out " -= abs(" w ") * 1e-6;\n" \
    "  } else {\n" \
    "    " out " = " zn " * " w ";\n" \
    HLE_ZCLIP_FIT_GLSL(zn, w, out) \
    "  }\n"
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
/* first in main (derivatives before any discard), stored last. The depth is
 * cut to the steps the console's buffer holds where the host's image has finer
 * ones (pc.mvp[2].y, HLE_WCUT_*: a 24-bit one on a device without D24S8, and
 * the float formats, 12 and 16 bits of mantissa), as HLE_PSH_ZCUT does over a
 * Z-buffer: what a second program puts within a step of the first's depth is
 * at that depth. */
#define HLE_WCUT_NONE 0.0f
#define HLE_WCUT_INT  1.0f
#define HLE_WCUT_F16  2.0f
#define HLE_WCUT_F24  3.0f
#define HLE_WBUF_CALC_GLSL \
    "  float wRaw = vW + uintBitsToFloat(pc.psc[18]) + uintBitsToFloat(pc.psc[19]) *\n" \
    "      max(abs(dFdx(vW)), abs(dFdy(vW)));\n" \
    "  if (pc.mvp[2].y == 1.0) wRaw = floor(wRaw);\n" \
    "  else if (pc.mvp[2].y != 0.0) wRaw = uintBitsToFloat(floatBitsToUint(wRaw) &\n" \
    "      (pc.mvp[2].y == 2.0 ? 0xFFFFF800u : 0xFFFFFF80u));\n" \
    HLE_ZNORM_GLSL("wRaw", "wN") \
    "  float wDepth = clamp(wN, 0.0, 1.0);\n"
/* The NV2A cuts no triangle at the near plane: its rasterizer leaves out the
 * samples nearer than CLIP_MIN one by one, which under W-buffering is a
 * distance (pc.mvp[2].x; 0: none are, as with its depth clamp on). D3D sets it
 * to the projection's near plane, and a title may set its own: The Matrix:
 * Path of Neo looks into its mirror from behind the wall it hangs on, 270
 * units from the eye being where its world begins, and the wall covered the
 * reflection (#924).
 * Nor may the host cut them there: a triangle so cut has other corners, and a
 * Radeon 890M other depths all over it, than in a pass that doesn't cut it.
 * Halo 2 draws its ground with the clamp off and the soldiers' shadows on it,
 * EQUAL, with the clamp on: they flickered (#319). */
#define HLE_WBUF_STORE_GLSL \
    "  if (vW < pc.mvp[2].x) discard;\n" \
    "  gl_FragDepth = wDepth;\n"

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
/* over a W-buffer, whose depth is the pixel stage's own: wRaw is the distance
 * less what the test allows toward the eye (vk/draw.c, with the 2^-20 of it
 * that is in pc.zscale); as much to the other side, and the stored one's step
 * (HLE_ZEQ_STEP_GLSL) */
#define HLE_ZEQ_WTEST_GLSL \
    HLE_ZNORM_GLSL("((2.0 * vW - wRaw) * (1.0 + 1.0 / 524288.0))", "wBack") \
    "  if (wBack < subpassLoad(uZ).r - %s) discard;\n"
#define HLE_ZEQ_STEP_GLSL(fb) ((fb) & HLE_FB_ZEQ16 ? "1.0 / 65535.0" : "1.0 / 16777215.0")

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
 * covers, Dead or Alive 2's eaves shadows).
 *
 * A vertex drawn on the screen itself (its w, w, is 1) on the edge between
 * two pixels, a whole number, stays there: the truncation leaves it, and a
 * title's own program that covers the frame from 0 to 640 has each pixel's
 * centre on a texel's. Moved like the rest, a pass that reads the frame
 * texel by texel took a thirty-second of the next pixel's texel with its
 * own (at 6x a fifth). Urban Chaos: Riot Response looks its fog up by the
 * bytes of the depth buffer's words, and where one goes from 255 to 0 that
 * bit was another depth's fog, a light line a pixel wide across its walls
 * and ceilings (#865). (hle_scr_place: the same on the CPU) */
#define HLE_SUBPIXEL_GLSL(v, w) \
    "  " v " -= (" w " == 1.0 ? vec2(notEqual(fract(" v "), vec2(0.0))) : vec2(1.0)) * 0.03125;\n"
static inline float hle_scr_place(float v, float w)
{
    return w == 1.0f && v == __builtin_floorf(v) ? v : v - 0.03125f;
}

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
 * NV2A draws it with, and flat2d reads it there, in that primitive. Moved
 * only onto the image's pixel centres, the edges between 2D tiles stayed
 * where they lie: Sonic Heroes' title art, tiles at 256.22 and on as it
 * slides in, put an image pixel on one side and its console pixel's centre
 * on the other at 2x, read past its tile's texture into the next texel row,
 * a seam down and across the picture (#565); Fable's title tiles, 2e-5
 * pixel apart (their corners' float error), one moved and the other didn't,
 * a row of image pixels between them showing the black under the
 * background (#484). The texture coordinates stay where the console has
 * them: the pixel stage gets the vertices' console places (vSnap, the
 * 1/16 ones), interpolated without perspective, and reads each coordinate
 * where the image pixel lies on the console's quad (unsnap). Moved with the
 * vertices, each texel's image ran 0.42 of a texel (at 6x) past where the
 * NV2A's samples stop, and a font's quad sampled its neighbour's first column
 * along its right and bottom edges, a second line beside every letter of Area
 * 51's HUD and menus. Points and lines keep their places (bit 12 set for them:
 * vk/draw.c), a point's square on its centre. The vertex stages declare
 * HLE_SNAP_OUT_GLSL and clear vSnap first. */
#define HLE_TEXEL_EDGE_FLAG 4096u
#define HLE_TEXEL_EDGE_GLSL(v) \
    "  { uint rsc = (pc.flags >> 16) & 255u;\n" \
    "    if (rsc > 1u && (pc.flags & 4096u) == 0u) {\n" \
    "      if ((pc.flags & 8192u) != 0u) {\n" \
    "        vSnap = floor(" v " * 16.0 + 0.5) * 0.0625;\n" \
    "        " v " = ceil(vSnap - 0.5);\n" \
    "      } else {\n" \
    "        " v " -= vec2(equal(fract(" v "), vec2(0.5))) * (0.5 - 0.5 / float(rsc)); } }\n" \
    "    if (rsc > 1u && (pc.flags & 8192u) != 0u)\n" \
    "      vKey = vec3(ivec3(gl_VertexIndex, gl_VertexIndex >> 1, gl_VertexIndex ^ gl_VertexIndex >> 1) & 1) * 2.0 - 1.0; }\n"
/* vSnap (2D draws): the vertex's place on the console (D3D screen pixels).
 * vKey: three signs by the vertex's index, its two low bits and their sum;
 * each sets one corner of a triangle of a list, a strip or a quad apart from
 * the other two, and changes across the triangle from the side those two
 * make to that corner: along x alone where that side is upright, along y
 * alone where it lies flat (quad2d) */
#define HLE_SNAP_OUT_GLSL "layout(location = 22) noperspective out vec2 vSnap;\n" \
    "layout(location = 23) noperspective out vec3 vKey;\n"
/* A 2D draw's pixel stage (vk/draw.c two_d, decided on the CPU once a
 * draw: a menu's, a HUD's, a font's), at a resolution scale, reads its
 * textures as the console does; only its shaders have this code (the key's
 * two_d, a form of their own of the interpreters'), every other draw's
 * samples as interpolated and costs what it did before it: in every draw's
 * shaders (1.2.19, 1.2.21) it cost Midnight Club 3 at 5x 45%, then 14% more
 * GPU time than 1.2.18 (#482); over its screen-facing sprites and 256 x 256
 * effect passes, still 15% at 8x.
 *
 * unsnap: t (an interpolated texture coordinate) where the image pixel lies
 * on the console's primitive, not the moved one (HLE_TEXEL_EDGE_GLSL): t is
 * the console's at vSnap, the point of its primitive with the same weights,
 * and moves by its derivatives as far as vSnap is from the image pixel, in
 * image pixels (gK, quad2d's) through vSnap's own derivatives. The steps on
 * the console's primitive are not the moved one's either: a piece 15.75
 * pixels tall drawn 15 tall reads a twentieth less of its texture a pixel
 * (gM, along each axis). With the moved one's a place three pixels away fell
 * on the next row of texels, a dark line at the foot of some of Metal Slug
 * 3's letters.
 *
 * flat2d (s: the stage; t unsnapped): a texture of the console's resolution
 * (HleFfPush.flags bit 4 + s clear: not a target at the resolution scale)
 * that the console's pixels cross three quarters of a texel or more of along
 * an axis (a font's, an icon's, 1:1) is read along it where the NV2A reads
 * it, at the centres of the console's pixels (HLE_TEX_SMOOTH2D's four, or
 * without it the one of the pixel the image's lies in). Bilinear at every
 * image pixel, the outer ones of each quad took up to 42% of the texel past
 * its edge, the next glyph's, a thin line beside each letter (Area 51); read
 * so only over quads on the console's pixel grid, the letters of one word
 * set off that grid (Prince of Persia: The Sands of Time's menus,
 * proportional places at the depth they stand in) came out some sharp, some
 * smooth. A texture stretched over more pixels than texels keeps its smooth
 * reading, half a console pixel inside the quad (or half a texel, where that
 * is less), so that the outer pixels take none of the texel past its edge
 * either, with HLE_TEX_SMOOTH2D or without it: a quad moved out to whole
 * console pixels has image pixels past the console's own edge, and each tile
 * of Capcom Fighting Evolution's fighters had a line of the next one there
 * with a shader preset on (#928). One drawn smaller than it is both ways
 * (over 1.25 texels a console pixel across and down: a font made at a higher
 * resolution than the screen's) is read at the image's pixels: at the console
 * pixels' centres it came out as the console shows it at 1x, its thin strokes
 * run together (the Chinese letters of a translated Terminator 3 at 4x,
 * #835). A target at the scale keeps its own detail; read by its nearest
 * texel, a texel a pixel: the texel the console takes at each of its pixels'
 * centres, and in it the image pixel's own place. The console's rounding
 * makes such a copy exact; at the image's pixels the same coordinates fell on
 * the texel before or after. Silent Hill 2 pauses by drawing the last frame
 * over the next, 640 x 480 pixels of 641 x 481 texels: its picture closed in
 * on itself a pixel a frame, in thirds at 3x (#167).
 *
 * All before any discard (their derivatives), their branches on the draw's
 * words alone (uniform control flow). */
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
 * flag, HLE_TEX_CONV and HLE_TEX_SMOOTH2D.
 * A coordinate that stays the same shrinks nowhere: what it seems to move is
 * the rounding of some GPUs' interpolation, under 1/131072 of it, either way.
 * Superman Returns takes each wall's colour from a 256 x 16 table, on a
 * texel's edge all over the wall: close to half its pixels had the texel
 * before's on an RTX 4080 (1.3.10 to 1.4.8). */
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
 * 1x; nearest and integer scaling keep the console's pixels square). The
 * draw comes out as the console's picture of it scaled up bilinearly: its
 * whole pixel program runs at the centres of the four console pixels about
 * the image's (places 0 to 3: bit 0 the second across, bit 1 the second
 * down), and mix2d blends the four finished colours as the draw's blend
 * would have blended the console's pixels. Up to 1.4.7 the program ran once,
 * on the four places' texels mixed, and what a program compares came out
 * wrong between two pixels: Halo's combiners tell the bars of its health
 * from the lost ones by comparing the texture with a level, and each lost
 * bar left its outline; the black under a clear texel darkened the edge of
 * every shape, lines round SVC Chaos' and Metal Slug 3's drawings.
 *
 * quad2d keeps the places inside the quad: one past its first or last
 * console pixel counts for the nearest inside, the texel past the quad's
 * edge was a dark line across Area 51's pause panel at 2x (as xemu draws
 * it). Along x the quad's sides are where the sign that changes along x
 * alone is -1 and 1 (vKey), from the pixel by its derivative; along y the
 * same. A side's place misses by more the farther it is from the pixel, and
 * only the pixels by a side are kept off it: taken from the three corners'
 * places, which missed by more the larger the piece, rows of dots came and
 * went along the sides of Double Agent's buttons (1.4.5 to 1.4.7). A side
 * has the first console pixel whose centre it leaves inside (7/256 of a
 * pixel over 0.5: the kept places of points, lines and antialiased targets
 * lie within 1/32 of the console's sixteenths). A piece with no side along
 * an axis has no end along the other.
 * Where the program draws nothing past the edge (mix2d's neutral colour: a
 * glyph's clear border), the place out there counts too, and the quad's last
 * half pixel fades as the console's picture does into what lies under it:
 * the left side of each of Area 51's letters, its glyph's first column, came
 * out hard. Only with every stage on the grid read smoothly (gF): two pieces
 * side by side both let through what lies under them, and a picture put
 * together of pieces is point sampled, its texels whole up to their sides.
 * Up to 1.4.7 those faded too, lines between Metal Slug 3's tiles and across
 * Crazy Taxi 3's panels.
 * Nor does a place out there keep a pixel the places inside leave out (their
 * alpha test): nothing of it shows, and it wrote its depth. Dynasty Warriors
 * 3 draws the frame of its battle menu in front of the menu's panels, and
 * they had a dark line down them along the frame's clear side (#384).
 *
 * Smoothing the finished picture instead (1.2.32 to 1.4.4: the steps at the
 * 2D console pixels' edges found and spread in seven passes) cost Area 51 at
 * 6x 1.2 ms a frame on an RTX 4080, a fifth of its GPU time, and softened 3D
 * pixels it took for 2D ones. */
#define HLE_TEX_SMOOTH2D 0x10000000u
#define HLE_NEAREST_WAY_GLSL \
    "  vec2 q = nvproj(t).xy, g = dFdx(q) + dFdy(q);\n" \
    "  return mix(vec2(1.0), vec2(-1.0), lessThan(g, abs(q) * (-1.0 / 131072.0)));\n"
#define HLE_NEAREST_DIR_GLSL \
    "vec2 gNd[4] = vec2[4](vec2(1.0), vec2(1.0), vec2(1.0), vec2(1.0));\n" \
    "vec2 ndir(uint s, vec4 t) {\n" \
    "  if ((pc.tex[s] & 0x80000000u) == 0u) return vec2(1.0);\n" \
    HLE_NEAREST_WAY_GLSL \
    "}\n"
#define HLE_NEAREST_GLSL(ti) \
    "  if ((pc.tex[s] & 0x80000000u) != 0u)\n" \
    "    uv += gNd[s] * (1.0 / 256.0) / vec2(textureSize(sampler2D(uTex2D[nonuniformEXT(" ti ")], uSmp[0]), 0));\n"
/* What a 2D draw's stages read by (above), in arrays by the stage (psh.c) or
 * the one stage's, for the interpreters, which read each as they set it up:
 * gU its coordinates at the pixel, gX and gY their steps an image pixel, on
 * the console's primitive, gP the places' from it (xy the first ones', zw the
 * second ones'), gG whether it is read on the console's grid along any axis
 * and gL its level there, by those steps (without the smoothing by a console
 * pixel's: the console's picture as it is). The draw's: gA and gB the console
 * pixels' centres about the pixel, gA's always the quad's (by its left and top
 * sides the right and lower ones, the others left and above), gO whether gB's
 * lie past its sides, gC and gD its ends (all from the pixel), gV the weights
 * of gB's; gW the second places' weights, 0 along an axis no stage is read on
 * the console's grid; gOn: one is, along each (the same over a draw): the
 * places to be run. e: a console pixel's steps, in texels, squared. */
#define HLE_2D_GLSL HLE_2D_GLSL_("vec2 gU[4], gX[4], gY[4];\nvec4 gP[4];\nfloat gL[4];\nbool gG[4];\n", "[s]")
#define HLE_2D1_GLSL HLE_2D_GLSL_("vec2 gU, gX, gY;\nvec4 gP;\nfloat gL;\nbool gG;\n", "")
#define HLE_2D_GLSL_(vars, ix) \
    "layout(location = 22) noperspective in vec2 vSnap;\n" \
    "layout(location = 23) noperspective in vec3 vKey;\n" \
    vars \
    "vec2 gA = vec2(0.0), gB = vec2(0.0), gC = vec2(0.0), gD = vec2(0.0), gV = vec2(0.0), gK = vec2(0.0), gM = vec2(1.0), gW = vec2(0.0);\n" \
    "bvec2 gOn = bvec2(false), gO = bvec2(false);\n" \
    "bool gDead = false, gF = true;\n" \
    "void quad2d() {\n" \
    "  float r = float((pc.flags >> 16) & 255u), q = 1.0 / r;\n" \
    "  vec2 f = gl_FragCoord.xy, p = f * q;\n" \
    "  vec3 k = vKey, kx = dFdx(k), ky = dFdy(k);\n" \
    "  bvec3 x0 = lessThan(abs(kx), vec3(1.0e-5)), y0 = lessThan(abs(ky), vec3(1.0e-5));\n" \
    "  vec2 x = y0.x && !x0.x ? vec2(kx.x, k.x) : y0.y && !x0.y ? vec2(kx.y, k.y) : y0.z && !x0.z ? vec2(kx.z, k.z) : vec2(1.0e-9, 0.0);\n" \
    "  vec2 y = x0.x && !y0.x ? vec2(ky.x, k.x) : x0.y && !y0.y ? vec2(ky.y, k.y) : x0.z && !y0.z ? vec2(ky.z, k.z) : vec2(1.0e-9, 0.0);\n" \
    "  vec2 w = 1.0 / vec2(x.x, y.x), c = f - w * vec2(x.y, y.y);\n" \
    "  w = abs(w);\n" \
    "  vec2 lo = ceil((c - w) * q - 0.52734375), hi = max(ceil((c + w) * q - 0.52734375), lo + 1.0);\n" \
    "  vec2 i = floor(p - 0.5), l = vec2(lessThan(i, lo));\n" \
    "  gO = greaterThan(l + vec2(greaterThan(i, hi - 1.5)), vec2(0.5));\n" \
    "  gV = abs(p - 0.5 - i - l);\n" \
    "  gA = (min(i + l, hi - 1.0) + 0.5) * r - f; gB = gA + r - 2.0 * r * l;\n" \
    "  gC = lo * r - f; gD = hi * r - f;\n" \
    "  if ((pc.flags & 4096u) != 0u) return;\n" \
    "  vec2 ox = dFdx(vSnap), oy = dFdy(vSnap), d = p - vSnap;\n" \
    "  float det = ox.x * oy.y - oy.x * ox.y;\n" \
    "  if (abs(det) > 1.0e-12) {\n" \
    "    gK = vec2(d.x * oy.y - oy.x * d.y, ox.x * d.y - d.x * ox.y) / det;\n" \
    "    gM = q / vec2(ox.x, oy.y);\n" \
    "  }\n" \
    "}\n" \
    "vec4 unsnap(vec4 t) { return t + dFdx(t) * gK.x + dFdy(t) * gK.y; }\n" \
    "void flat2d(uint s, vec4 t) {\n" \
    "  vec2 q = nvproj(t).xy, gx = dFdx(q), gy = dFdy(q);\n" \
    "  gU" ix " = q + gx * gK.x + gy * gK.y;\n" \
    "  gx *= gM.x; gy *= gM.y;\n" \
    "  gX" ix " = gx; gY" ix " = gy; gP" ix " = vec4(0.0);\n" \
    "  gL" ix " = 0.0; gG" ix " = false;\n" \
    "  uint fl = pc.flags;\n" \
    "  bool near = (pc.tex[s] & 0x80000000u) != 0u, own = (fl & (16u << s)) != 0u;\n" \
    "  float r = float((fl >> 16) & 255u);\n" \
    "  vec2 z = (fl & (1u << s)) != 0u ? vec2(1.0) :\n" \
    "      vec2(textureSize(sampler2D(uTex2D[nonuniformEXT(pc.tex[s] & 0xFFFFu)], uSmp[0]), 0)) / (own ? r : 1.0);\n" \
    "  vec2 jx = gx * z, jy = gy * z, e = vec2(dot(jx, jx), dot(jy, jy)) * (r * r);\n" \
    "  if (own) {\n" \
    "    if (!near || min(e.x, e.y) < 0.87890625 || max(e.x, e.y) > 1.12890625) return;\n" \
    "    vec2 f = gl_FragCoord.xy, o = (floor(f / r) + 0.5) * r - f;\n" \
    "    vec2 g = jx + jy, c = gU" ix " * z + jx * o.x + jy * o.y;\n" \
    "    gU" ix " += (floor(c + vec2(g.x < 0.0 ? -1.0 : 1.0, g.y < 0.0 ? -1.0 : 1.0) / 256.0) + 0.5 - c) / z;\n" \
    "    return;\n" \
    "  }\n" \
    "  float n = min(e.x, e.y);\n" \
    "  bvec2 c = greaterThanEqual(e, vec2(n > 1.5625 ? 1.0e30 : near && (pc.tex[s] & 0x10000000u) != 0u ? 1.0e-30 : 0.5625));\n" \
    "  gG" ix " = c.x || c.y; gF = gF && !(near && gG" ix ");\n" \
    "  gL" ix " = 0.5 * log2(max(max(e.x, e.y), 1.0e-20) / (r * r));\n" \
    "  vec2 h = 0.5 * r * inversesqrt(max(e, vec2(1.0))), m = clamp(vec2(0.0), gC + h, gD - h);\n" \
    "  if ((pc.tex[s] & 0x10000000u) == 0u) {\n" \
    "    vec2 f = gl_FragCoord.xy;\n" \
    "    gL" ix " += log2(r);\n" \
    "    gP" ix " = mix(m, (floor(f / r) + 0.5) * r - f, c).xyxy;\n" \
    "    return;\n" \
    "  }\n" \
    "  gP" ix " = vec4(mix(m, gA, c), mix(m, gB, c));\n" \
    "  gW = mix(gW, gV, c); gOn = bvec2(gOn.x || c.x, gOn.y || c.y);\n" \
    "}\n" \
    "vec2 at2d(uint s, uint i) {\n" \
    "  return gU" ix " + gX" ix " * ((i & 1u) != 0u ? gP" ix ".z : gP" ix ".x) +\n" \
    "         gY" ix " * ((i & 2u) != 0u ? gP" ix ".w : gP" ix ".y);\n" \
    "}\n" \
    "float set2d(vec4 c, vec4 e, uint n) {\n" \
    "  vec4 d = abs(c - e);\n" \
    "  return (n != 1u && n != 4u && max(d.r, max(d.g, d.b)) > 0.002) || (n != 2u && n < 6u && d.a > 0.002) ? 1.0 : 0.0;\n" \
    "}\n" \
    "vec4 mix2d(uint k, vec4 c0, vec4 c1, vec4 c2, vec4 c3, inout bvec4 x) {\n" \
    "  uint n = (k >> 3) & 7u, m = (k >> 1) & 3u;\n" \
    "  bool f = gF && n != 0u;\n" \
    "  bvec2 o = bvec2(f && gO.x, f && gO.y);\n" \
    "  vec2 v = gW * vec2(equal(gO, o));\n" \
    "  vec4 w = vec4(1.0 - v.x, v.x, 1.0 - v.x, v.x) * vec4(1.0 - v.yy, v.yy);\n" \
    "  if (n != 0u) {\n" \
    "    vec4 e = vec4(vec3(n == 6u ? 1.0 : n == 7u ? 0.5 : 0.0), n >= 4u ? 1.0 : 0.0);\n" \
    "    if (x.x) c0 = e;\n" \
    "    if (x.y) c1 = e;\n" \
    "    if (x.z) c2 = e;\n" \
    "    if (x.w) c3 = e;\n" \
    "    x.x = x.x && (x.y || gO.x) && (x.z || gO.y) && (x.w || gO.x || gO.y);\n" \
    "    if (o.x || o.y) {\n" \
    "      vec3 u = vec3(set2d(c1, e, n), set2d(c2, e, n), set2d(c3, e, n));\n" \
    "      if (o.y) { vec2 t = w.zw * u.yz; w.xy += t; w.zw -= t; }\n" \
    "      if (o.x) { vec2 t = w.yw * u.xz; w.xz += t; w.yw -= t; }\n" \
    "    }\n" \
    "  } else {\n" \
    "    w *= vec4(not(x));\n" \
    "    float d = w.x + w.y + w.z + w.w;\n" \
    "    x.x = d < 0.5;\n" \
    "    w /= max(d, 1.0e-6);\n" \
    "  }\n" \
    "  vec4 a = vec4(c0.a, c1.a, c2.a, c3.a), q = m == 1u ? w * a : m == 2u ? w * (1.0 - a) : w;\n" \
    "  float t = q.x + q.y + q.z + q.w;\n" \
    "  q = t > 1.0e-6 ? q / t : w;\n" \
    "  return vec4(c0.rgb * q.x + c1.rgb * q.y + c2.rgb * q.z + c3.rgb * q.w, dot(w, a));\n" \
    "}\n"

/* GLSL source into buf (NUL-terminated); returns its length, or 0 if it did
 * not fit. */
size_t hle_ff_ps_glsl(const HleFfPsKey *k, char *buf, size_t cap);

#endif
