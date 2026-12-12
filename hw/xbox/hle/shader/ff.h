/*
 * xbased HLE GPU — fixed-function shader generators (pure).
 * Keys are built by the back end from the draw state (render/texture-state
 * arrays + FVF); the generators emit GLSL 4.50 for glslang.
 *
 * Interface shared with vk/draw.c:
 * - vertex inputs: location 0 position, 1 normal, 2 diffuse, 3 specular,
 *   4..7 texcoord 0..3 (VIDS supplies the formats from the FVF);
 * - set 0: binding 0 sampled images[], binding 1 samplers[] (bindless);
 * - push constants: HleFfPush.
 */
#ifndef HW_XBOX_HLE_SHADER_FF_H
#define HW_XBOX_HLE_SHADER_FF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Xbox FVF bits (D3DFVF_*) */
#define HLE_FVF_POSITION_MASK 0x00E
#define HLE_FVF_XYZ           0x002
#define HLE_FVF_XYZRHW        0x004
#define HLE_FVF_NORMAL        0x010
#define HLE_FVF_PSIZE         0x020
#define HLE_FVF_DIFFUSE       0x040
#define HLE_FVF_SPECULAR      0x080
#define HLE_FVF_TEXCOUNT_MASK 0xF00
#define HLE_FVF_TEXCOUNT_SHIFT 8

/* Texture coordinate components for coordinate set i of an FVF (1-4). */
static inline unsigned hle_fvf_tex_size(uint32_t fvf, unsigned i)
{
    static const unsigned k_size[4] = { 2, 3, 4, 1 };
    return k_size[(fvf >> (16 + 2 * i)) & 3];
}

#define HLE_FF_STAGES 4
/* With POINTSPRITEENABLE the runtime builds the FF cascade from texture
 * stage 3 alone (4134 0x1e95e0 starts its stage loop at 3): the NV2A gives
 * unit 3 the point-sprite coordinates. The FF keys then describe that one
 * stage as their stage 0. */
#define HLE_FF_SPRITE_STAGE 3

/* Texture-coordinate generation (TEXCOORDINDEX >> 16) */
enum { HLE_TCI_PASSTHRU = 0, HLE_TCI_CAMERANORMAL, HLE_TCI_CAMERAPOSITION,
       HLE_TCI_CAMERAREFLECTION, HLE_TCI_SPHEREMAP };
/* Fog distance source (HleFfVsKey.fog_src), as D3D programs the NV2A fog
 * generator: FOGTABLEMODE NONE takes the vertex specular alpha as the fog
 * factor, RANGEFOGENABLE the eye distance, otherwise the eye depth. */
enum { HLE_FOG_SRC_OFF = 0, HLE_FOG_SRC_PLANAR, HLE_FOG_SRC_RADIAL, HLE_FOG_SRC_SPEC_ALPHA };
/* Light types (D3DLIGHTTYPE) */
enum { HLE_LIGHT_POINT = 1, HLE_LIGHT_SPOT = 2, HLE_LIGHT_DIRECTIONAL = 3 };
#define HLE_FF_LIGHTS 8

typedef struct HleFfVsKey {
    uint32_t fvf;
    uint8_t texcoord[HLE_FF_STAGES];  /* TSS TEXCOORDINDEX (low 3 bits) per stage */
    uint8_t texgen[HLE_FF_STAGES];    /* HLE_TCI_* per stage */
    uint8_t texxform[HLE_FF_STAGES];  /* texture transform: element count (0 off) |
                                         0x10 projected */
    uint8_t ntex;                     /* stages with a texture coordinate output */
    uint8_t flat;                     /* SHADEMODE FLAT */
    uint8_t lighting;                 /* LIGHTING (without a vertex normal N.L is 0) */
    uint8_t nlights;                  /* enabled lights */
    uint8_t light_type[HLE_FF_LIGHTS];
    uint8_t specular;                 /* SPECULARENABLE */
    uint8_t local_viewer;             /* LOCALVIEWER */
    uint8_t normalize;                /* NORMALIZENORMALS */
    uint8_t colorvertex;              /* COLORVERTEX */
    uint8_t src[4];                   /* diffuse, ambient, specular, emissive material
                                         source: 0 material, 1 color1, 2 color2 */
    uint8_t blend;                    /* vertex blending: matrices (0 = off, 2..4) */
    uint8_t blend_mix;                /* the last weight is 1 - the vertex's others
                                         (D3DRS_VERTEXBLEND 1 / 3 / 5); else every
                                         weight is the vertex's (2 / 4 / 6) */
    uint8_t fog_src;                  /* HLE_FOG_SRC_* (OFF: eye depth, no block) */
    uint8_t points;                   /* point lists: 1 POINTSIZE (or the vertex PSIZE),
                                         2 scaled by eye distance (POINTSCALEENABLE) */
    uint8_t wbuf;                     /* W-buffering (XYZRHW): vW = 1 / rhw */
    uint8_t cmp_normal;               /* the normal is NV2A CMP (11:11:10 signed), fetched
                                         as two 16-bit halves (a declaration's) */
    uint8_t zclamp;                   /* depth clamped, not clipped (the pipeline's: in
                                         the padding, as HleVshKey's) */
} HleFfVsKey;

/* The FF uniform block (set 1, binding 0: the dynamic window the vertex
 * programs use for their constants), vec4 slots: */
enum {
    HLE_FFU_WV = 0,                   /* world0 * view, column-major mat4 */
    HLE_FFU_PROJ = 4,                 /* projection, column-major mat4 */
    HLE_FFU_NORMAL = 8,               /* inverse transpose of WV (3 columns) */
    HLE_FFU_AMBIENT = 11,             /* AMBIENT render state */
    HLE_FFU_MATERIAL = 12,            /* diffuse, ambient, specular, emissive, (power) */
    HLE_FFU_LIGHTS = 20,              /* per light 7 vec4: diffuse, specular, ambient,
                                         position (eye), direction (eye),
                                         (range, falloff, att0, att1),
                                         (att2, cos theta/2, cos phi/2, 0) */
    HLE_FFU_TEXMAT = 76,              /* 4 texture matrices (column-major mat4) */
    HLE_FFU_BLEND = 92,               /* worldN * view for N = 1..3 (column-major) */
    HLE_FFU_POINT = 104,              /* (POINTSIZE, _MIN, _MAX, viewport height),
                                         (POINTSCALE_A, _B, _C, target pixel scale) */
    HLE_FFU_COUNT = 106,
};
#define HLE_FFU_LIGHT_VEC4 7

/* The FF VS reads the uniform block (lighting, texgen, texture transforms,
 * vertex blending or fog by eye distance); otherwise it only needs the push
 * constants. */
static inline int hle_ff_vs_needs_ubo(const HleFfVsKey *k)
{
    int n = k->lighting || k->blend || k->points || k->fog_src == HLE_FOG_SRC_PLANAR ||
            k->fog_src == HLE_FOG_SRC_RADIAL;
    for (unsigned s = 0; s < HLE_FF_STAGES; s++) {
        n |= k->texgen[s] || k->texxform[s];
    }
    return n;
}

typedef struct HleFfStage {
    uint32_t colorop, colorarg0, colorarg1, colorarg2;
    uint32_t alphaop, alphaarg0, alphaarg1, alphaarg2;
    uint32_t resultarg;
    uint8_t texture;                  /* a texture is bound to this stage */
    uint8_t tex_dim;                  /* 2 = 2D, 3 = cube, 4 = volume */
    uint8_t alpha_kill;               /* D3DTSS_ALPHAKILL: texel alpha 0 discards */
    uint8_t unset;                    /* no texture set (D3D's Textures[stage] NULL): an
                                         op reading the texture passes CURRENT through */
} HleFfStage;

typedef struct HleFfPsKey {
    HleFfStage st[HLE_FF_STAGES];
    uint8_t nstages;                  /* stages up to the first COLOROP DISABLE */
    uint8_t alpha_test;               /* ALPHATESTENABLE */
    uint8_t alpha_func;               /* D3DCMP_* - 0x200 (0..7) */
    uint8_t specular;                 /* SPECULARENABLE (add specular) */
    uint8_t flat;
    uint8_t fog;                      /* 0 off; FOGTABLEMODE + 1 (NONE 1 .. LINEAR 4) */
    uint8_t point_sprite;             /* POINTSPRITEENABLE on a point list: stage 0
                                         (texture stage 3, see HLE_FF_SPRITE_STAGE)
                                         samples at the point's coordinates */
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
    uint8_t fbfetch;                  /* stages (bits) whose texture is the colour target:
                                         its pixel as the earlier draws left it (uFb),
                                         as the NV2A's texture unit reads the memory
                                         the draw renders */
    uint8_t two_d;                    /* a 2D draw at a resolution scale (HleCmdDraw
                                         flat2d): its stages read where the console reads
                                         (HLE_UNSNAP_GLSL); 0: as interpolated, no code */
} HleFfPsKey;

/* Push constants (std430 layout, <= 256 bytes: 256 used); HLE_PUSH_GLSL
 * declares the same block for every generator. */
typedef struct HleFfPush {
    float mvp[16];                    /* world * view * projection, column-major */
    float vp[2];                      /* D3D screen pixels -> NDC: 2 aa / target w,
                                         -2 aa / target h, then + (-1, 1) (aa: the
                                         NV2A's antialiasing scale, else 1) */
    uint32_t bump3[2];                /* stage 3's BUMPENVMAT (as bump) */
    uint32_t tex[HLE_FF_STAGES];      /* image index | sampler index << 16, bit 31:
                                         HLE_TEX_NEAREST */
    uint32_t tfactor;                 /* TEXTUREFACTOR (D3DCOLOR) */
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
    float fog[4];                     /* FOGSTART, FOGEND, FOGDENSITY, then (bits) the
                                         stage, size and address modes a linear
                                         texture is kept inside (HLE_NVRECT_GLSL) */
    uint32_t psc[20];                 /* pixel shaders: C0[8], C1[8], final C0, C1
                                         (D3DCOLOR), W-buffer offset and slope */
    float scr[4];                     /* fixed function: D3D screen pixels = xy *
                                         scr.xy + scr.zw (XYZRHW: the vertex's;
                                         transformed: NDC), the screen-space offset
                                         included */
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
 * Moved one float step at a time toward zn, twice at most. */
#define HLE_ZCLIP_GLSL(zn, w, out) \
    "  precise float " out " = " zn " * " w ";\n" \
    "  for (int zi = 0; zi < 2; zi++) {\n" \
    "    precise float zq = " out " / " w ";\n" \
    "    if (zq != " zn " && " out " != 0.0) " out " = uintBitsToFloat(floatBitsToUint(" out ") +\n" \
    "        ((zq < " zn ") == (((floatBitsToUint(" out ") ^ floatBitsToUint(" w ")) >> 31) == 0u) ?\n" \
    "         1u : 0xFFFFFFFFu));\n" \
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
/* first in main (derivatives before any discard), stored last */
#define HLE_WBUF_CALC_GLSL \
    "  float wRaw = vW + uintBitsToFloat(pc.psc[18]) + uintBitsToFloat(pc.psc[19]) *\n" \
    "      max(abs(dFdx(vW)), abs(dFdy(vW)));\n" \
    HLE_ZNORM_GLSL("wRaw", "wN") \
    "  float wDepth = clamp(wN, 0.0, 1.0);\n"
#define HLE_WBUF_STORE_GLSL "  gl_FragDepth = wDepth;\n"

/* A transparent white border (0x00FFFFFF) where the device has no custom
 * border colours (Xbox Series' driver): the stage's sampler has a transparent
 * black one and pc.tex's bit 30 (HLE_TEX_BORDER_WHITE; bit 31 is HLE_TEX_NEAREST)
 * asks for the white this adds back, by how much of the filtered sample lies
 * outside the texture (bilinear: 1 a texel past the edge, 0 a half texel
 * in). The alpha stays 0 there, as the console's. Halo 2's player shadows
 * are a 128x128 texture with it, projected around each player: as black,
 * the ground past its square went dark, a box around the player. */
#define HLE_BORDER_WHITE_GLSL \
    "vec4 bwhite(uint s, uint ti, vec2 uv, vec4 c) {\n" \
    "  if ((pc.tex[s] & 0x40000000u) == 0u) return c;\n" \
    "  vec2 z = vec2(textureSize(sampler2D(uTex2D[nonuniformEXT(ti)], uSmp[0]), 0)), p = uv * z;\n" \
    "  vec2 w = clamp(min(p + 0.5, z + 0.5 - p), 0.0, 1.0);\n" \
    "  return vec4(c.rgb + (1.0 - w.x * w.y), c.a);\n" \
    "}\n"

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
    "        " v " -= vec2(equal(fract(" v "), vec2(0.5))) * (0.5 - 0.5 / float(rsc)); } } }\n"
/* vSnap (2D draws): xy the vertex's place on the console, zw where it was
 * moved to (D3D screen pixels) */
#define HLE_SNAP_OUT_GLSL "layout(location = 22) noperspective out vec4 vSnap;\n"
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
 * snap2d (s: the stage, a 2D one; t unsnapped): a texture of the console's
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
 * detail. Both before any discard (their derivatives), their branches
 * on the draw's words alone (uniform control flow).
 * In every draw's shaders (1.2.19, 1.2.21) the 2D reading cost Midnight
 * Club 3 at 5x 45%, then 14% more GPU time than 1.2.18 (#482); over its
 * screen-facing sprites and 256 x 256 effect passes, still 15% at 8x. */
#define HLE_FLAT2D_FLAG 8192u
/* A stage whose sampler takes the nearest texel (a point MAGFILTER or
 * MINFILTER) reads 1/256 of a texel on: where a pixel's centre lies on the
 * edge of a quad, its coordinate is the vertex's own, on a texel's edge, and
 * the NV2A takes the texel after it; interpolated here it came out a hair
 * short, and the texel before it showed. Sonic Heroes' letters are point
 * sampled quads of a font texture: the column before each one's, the end of
 * its neighbour in the texture, a thin bar beside some of them (#566). The
 * shaders' sampler index is the 15 bits under it. */
#define HLE_TEX_NEAREST 0x80000000u
#define HLE_TEX_BORDER_WHITE 0x40000000u   /* Game Vault: HLE_BORDER_WHITE_GLSL; the sampler index is the 14 bits under it */
#define HLE_NEAREST_GLSL(ti) \
    "  if ((pc.tex[s] & 0x80000000u) != 0u)\n" \
    "    uv += (1.0 / 256.0) / vec2(textureSize(sampler2D(uTex2D[nonuniformEXT(" ti ")], uSmp[0]), 0));\n"
#define HLE_UNSNAP_GLSL \
    "layout(location = 22) noperspective in vec4 vSnap;\n" \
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
    "  if (rsc <= 1u || (pc.flags & 8192u) == 0u || (pc.flags & (16u << s)) != 0u) return t;\n" \
    "  vec4 dx = dFdx(t), dy = dFdy(t);\n" \
    "  vec2 u = (pc.flags & (1u << s)) != 0u ? vec2(1.0) :\n" \
    "      vec2(textureSize(sampler2D(uTex2D[nonuniformEXT(pc.tex[s] & 0xFFFFu)], uSmp[0]), 0));\n" \
    "  float r = float(rsc);\n" \
    "  vec2 o = (floor(gl_FragCoord.xy / r) + 0.5) * r - gl_FragCoord.xy;\n" \
    "  return t + (length(dx.xy * u) * r >= 0.75 ? dx * o.x : vec4(0.0)) +\n" \
    "             (length(dy.xy * u) * r >= 0.75 ? dy * o.y : vec4(0.0));\n" \
    "}\n"

/* GLSL source into buf (NUL-terminated); returns its length, or 0 if it did
 * not fit. */
size_t hle_ff_vs_glsl(const HleFfVsKey *k, char *buf, size_t cap);
size_t hle_ff_ps_glsl(const HleFfPsKey *k, char *buf, size_t cap);

#endif
