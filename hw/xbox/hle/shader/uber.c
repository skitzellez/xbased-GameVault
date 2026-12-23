/*
 * xbased HLE GPU — interpreter shaders (uber.h). Pure.
 *
 * The vertex stage runs the program's steps (hle_uber_prog: each parsed on the
 * CPU once into words) on the same register files as vsh.c's text names them
 * (R0-R11, R12 = oPos, v0-v15, c[192], the outputs, A0), with the same
 * operations in plain floats (vsh.c's k_lib), the MAC and the ILU operation of
 * a step both read before either writes; then vsh.c's tail with the key's
 * switches read from the config. The pixel stage samples the four stages by
 * their mode and runs the eight combiners and the final one from the key's
 * words, as psh.c writes them out: the same arithmetic as their own shaders.
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "hw/xbox/hle/shader/ff.h"
#include "hw/xbox/hle/shader/ffhw.h"
#include "hw/xbox/hle/shader/uber.h"
#include "subprojects/nv2a_vsh_cpu/src/nv2a_vsh_disassembler.h"

typedef struct Buf {
    char *p;
    size_t cap, len;
    bool overflow;
} Buf;

static __attribute__((format(printf, 2, 3))) void put(Buf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->p + b->len, b->cap > b->len ? b->cap - b->len : 0, fmt, ap);
    va_end(ap);
    if (n < 0 || b->len + (size_t)n >= b->cap) {
        b->overflow = true;
        b->len = b->cap;
        return;
    }
    b->len += (size_t)n;
}

/* ---- the program's steps ---------------------------------------------------------
 * A step: word 0 the MAC opcode (bits 0-4), the ILU's (8-12); 1-3 the MAC's
 * inputs, 4 its two outputs (low and high half), 6-8 the ILU's inputs, 9 its
 * outputs. An input: register file (0-2: Nv2aVshRegisterType), index (3-10),
 * swizzle (11-18, 2 bits a component), negated (19), relative to A0 (20). An
 * output: file (0-2), index (3-10), write mask x y z w = bits 14 13 12 11. */
static uint32_t in_word(const Nv2aVshInput *in)
{
    uint32_t sw = 0;
    for (unsigned i = 0; i < 4; i++) {
        sw |= (uint32_t)(in->swizzle[i] & 3u) << (2 * i);
    }
    return ((uint32_t)in->type & 7u) | (in->index & 255u) << 3 | sw << 11 | (in->is_negated ? 1u << 19 : 0u) |
           (in->type == NV2ART_CONTEXT && in->is_relative ? 1u << 20 : 0u);   /* (a constant's alone: vsh.c identity_swz) */
}

static uint32_t out_word(const Nv2aVshOutput *o)
{
    return ((uint32_t)o->type & 7u) | (o->index & 255u) << 3 | ((uint32_t)o->writemask & 15u) << 11;
}

unsigned hle_uber_prog(const uint32_t *tokens, unsigned nslots, uint32_t *cfg)
{
    unsigned n = 0;
    for (unsigned s = 0; s < nslots && s < HLE_VSH_MAX_SLOTS; s++) {
        Nv2aVshStep st;
        memset(&st, 0, sizeof(st));
        if (nv2a_vsh_parse_step(&st, tokens + 4 * s) != NV2AVPR_SUCCESS) {
            return 0;
        }
        uint32_t *w = cfg + HLE_UBER_STEPS_AT + HLE_UBER_STEP_WORDS * n;
        memset(w, 0, HLE_UBER_STEP_WORDS * 4);
        w[0] = ((uint32_t)st.mac.opcode & 31u) | ((uint32_t)st.ilu.opcode & 31u) << 8;
        for (unsigned i = 0; i < 3; i++) {
            w[1 + i] = in_word(&st.mac.inputs[i]);
            w[6 + i] = in_word(&st.ilu.inputs[i]);
        }
        w[4] = out_word(&st.mac.outputs[0]) | out_word(&st.mac.outputs[1]) << 16;
        w[9] = out_word(&st.ilu.outputs[0]) | out_word(&st.ilu.outputs[1]) << 16;
        n++;
        if (st.is_final) {
            return n;
        }
    }
    return 0;
}

void hle_uber_keys(const HleVshKey *vk, const HlePshKey *pk, uint32_t nsteps, uint32_t *cfg)
{
    memset(cfg, 0, HLE_UBER_STEPS_AT * 4);
    cfg[0] = vk->in_mask;
    cfg[1] = (uint32_t)vk->int_mask | (uint32_t)vk->cmp_mask << 16;
    cfg[2] = (uint32_t)vk->w1_mask;
    cfg[3] = 0;                         /* a point list's size: vk/draw.c sets it */
    cfg[4] = (vk->flat ? HLE_UBER_V_FLAT : 0u) | (vk->spec_off ? HLE_UBER_V_SPECOFF : 0u) |
             (vk->wbuf ? HLE_UBER_V_WBUF : 0u) | (vk->zfree ? HLE_UBER_V_ZFREE : 0u) |
             (uint32_t)vk->fog_table << 8;
    cfg[5] = nsteps;
    if (pk) {
        for (unsigned s = 0; s < 8; s++) {
            cfg[8 + s] = pk->rgb_in[s];
            cfg[16 + s] = pk->rgb_out[s];
            cfg[24 + s] = pk->alpha_in[s];
            cfg[32 + s] = pk->alpha_out[s];
        }
        cfg[40] = pk->final_abcd;
        cfg[41] = pk->final_efg;
        cfg[42] = pk->count;
        cfg[43] = pk->tex_modes;
        cfg[44] = pk->dot_map;
        cfg[45] = pk->input_tex;
        cfg[46] = pk->compare;
        for (unsigned s = 0; s < 4; s++) {
            cfg[47 + s] = pk->ckey[s];
        }
        cfg[51] = (uint32_t)pk->alpha_test | (uint32_t)pk->alpha_func << 1 | (uint32_t)pk->fog << 4 |
                  (uint32_t)pk->fog_abs << 8 | (uint32_t)pk->out_bgra << 9 | (uint32_t)pk->specular << 10 |
                  (uint32_t)pk->flat << 11 | (uint32_t)pk->alpha_kill << 12 | (uint32_t)pk->two_side << 16 |
                  (uint32_t)pk->vol << 20;
        cfg[52] = (uint32_t)pk->shadow | (uint32_t)pk->shadow_fmt << 8;
        cfg[53] = pk->dither;           /* (psh.h HlePshKey.dither) */
    }
}

/* ---- the vertex stage ------------------------------------------------------------ */

static const char k_vs_head[] =
    "layout(set = 1, binding = 0, std140) uniform VshConst { vec4 c[192]; vec4 vcur[16]; };\n"
    "layout(set = %u, binding = 0, std140) uniform UberCfg { uvec4 u[%u]; };\n"
    "invariant gl_Position;\n"
    "%s"                                                /* VIN(i): attribute i (vs_head) */
    "layout(location = 0) out vec4 vDiffuse;\n"
    "layout(location = 1) out vec4 vSpecular;\n"
    "layout(location = 2) out vec4 vTex0;\n"
    "layout(location = 3) out vec4 vTex1;\n"
    "layout(location = 4) out vec4 vTex2;\n"
    "layout(location = 5) out vec4 vTex3;\n"
    "layout(location = 6) out float vFog;\n"
    "layout(location = 7) out vec4 vBack0;\n"
    "layout(location = 8) out vec4 vBack1;\n"
    "layout(location = 9) out float vW;\n"
    /* the colours again, flat: the pixel stage takes these under SHADEMODE FLAT */
    "layout(location = 18) flat out vec4 vDiffuseF;\n"
    "layout(location = 19) flat out vec4 vSpecularF;\n"
    "layout(location = 20) flat out vec4 vBack0F;\n"
    "layout(location = 21) flat out vec4 vBack1F;\n"
    HLE_SNAP_OUT_GLSL
    "uint cw(uint i) { return u[i >> 2][i & 3u]; }\n"
    /* vsh.c's k_lib: the operations as the stand-ins do them */
    HLE_NVDOT_GLSL
    "vec4 mulz(vec4 a, vec4 b) {\n"
    "  vec4 r = a * b;\n"
    "  vec4 z = vec4(equal(a, vec4(0.0))) + vec4(equal(b, vec4(0.0)));\n"
    "  return mix(r, vec4(0.0), greaterThan(z, vec4(0.0)));\n"
    "}\n"
    "vec4 dst4(vec4 a, vec4 b) { return vec4(1.0, a.y * b.y, a.z, b.w); }\n"
    "vec4 rcp4(float x) { return vec4(x == 0.0 ? uintBitsToFloat(0x7F800000u) : 1.0 / x); }\n"
    "vec4 rcc4(float x) {\n"
    "  float r = 1.0 / x;\n"
    "  float m = clamp(abs(r), uintBitsToFloat(0x1F800000u), uintBitsToFloat(0x5F800000u));\n"
    "  return vec4((r < 0.0 || (r == 0.0 && floatBitsToUint(r) != 0u)) ? -m : m);\n"
    "}\n"
    "vec4 rsq4(float x) {\n"
    "  float a = abs(x);\n"
    "  return vec4(a == 0.0 ? uintBitsToFloat(0x7F800000u) : inversesqrt(a));\n"
    "}\n"
    "vec4 exp4(float x) {\n"
    "  float f = floor(x);\n"
    "  return vec4(exp2(f), x - f, exp2(x), 1.0);\n"
    "}\n"
    "vec4 log4(float x) {\n"
    "  float a = abs(x);\n"
    "  if (a == 0.0) return vec4(-uintBitsToFloat(0x7F800000u), 1.0,\n"
    "                            -uintBitsToFloat(0x7F800000u), 1.0);\n"
    "  float e = floor(log2(a));\n"
    "  return vec4(e, a / exp2(e), log2(a), 1.0);\n"
    "}\n"
    "vec4 lit4(vec4 s) {\n"
    "  float x = max(s.x, 0.0), y = max(s.y, 0.0);\n"
    "  float w = clamp(s.w, -127.9961, 127.9961);\n"
    "  return vec4(1.0, x, x > 0.0 ? exp2(w * log2(y)) : 0.0, 1.0);\n"
    "}\n"
    "vec4 R[12];\n"
    "vec4 O[16];\n"
    "vec4 V[16];\n"
    "int A0;\n"
    "bool fogw;\n"
    /* an input: its file, index, A0 relative, swizzle, sign (uber.c in_word) */
    "vec4 rd(uint w) {\n"
    "  uint ty = w & 7u, ix = (w >> 3) & 255u;\n"
    "  vec4 v = vec4(0.0);\n"
    "  if (ty == 1u) v = ix == 12u ? O[0] : R[min(ix, 11u)];\n"
    "  else if (ty == 2u) v = V[ix & 15u];\n"
    "  else if (ty == 4u) v = c[((w >> 20) & 1u) != 0u ? clamp(A0 + int(ix), 0, 191) : int(ix %% 192u)];\n"
    "  uint sw = (w >> 11) & 255u;\n"
    "  v = vec4(v[sw & 3u], v[(sw >> 2) & 3u], v[(sw >> 4) & 3u], v[(sw >> 6) & 3u]);\n"
    "  return ((w >> 19) & 1u) != 0u ? -v : v;\n"
    "}\n"
    /* Nv2aVshOpcode */
    "vec4 op(uint o, vec4 a, vec4 b, vec4 c3) {\n"
    "  switch (o) {\n"
    "  case 1u: return a;\n"
    "  case 2u: return mulz(a, b);\n"
    "  case 3u: return a + b;\n"
    "  case 4u: return mulz(a, b) + c3;\n"
    "  case 5u: return vec4(nvdot(vec4(a.xyz, 0.0), vec4(b.xyz, 0.0)));\n"
    "  case 6u: return vec4(nvdot(vec4(a.xyz, 1.0), b));\n"
    "  case 7u: return vec4(nvdot(a, b));\n"
    "  case 8u: return dst4(a, b);\n"
    "  case 9u: return min(a, b);\n"
    "  case 10u: return max(a, b);\n"
    "  case 11u: return vec4(lessThan(a, b));\n"
    "  case 12u: return vec4(greaterThanEqual(a, b));\n"
    "  case 13u: return a;\n"
    "  case 14u: return rcp4(a.x);\n"
    "  case 15u: return rcc4(a.x);\n"
    "  case 16u: return rsq4(a.x);\n"
    "  case 17u: return exp4(a.x);\n"
    "  case 18u: return log4(a.x);\n"
    "  case 19u: return lit4(a);\n"
    "  }\n"
    "  return vec4(0.0);\n"
    "}\n"
    /* an output (vsh.c out_write): R12 is oPos; oFog takes the most significant masked component;
     * A0 the floor of x a little over (an index computed as a whole number lands on it).
     * Each written component is picked on its own: mix() with the bvec4 mask lost components
     * on the Series X's D3D12 driver (a lamp's light without its red) */
    "void wr(uint w, vec4 v) {\n"
    "  uint ty = w & 7u, ix = (w >> 3) & 255u, m = (w >> 11) & 15u;\n"
    "  bvec4 mk = bvec4((m & 8u) != 0u, (m & 4u) != 0u, (m & 2u) != 0u, (m & 1u) != 0u);\n"
    "  if (ty == 1u && m != 0u) {\n"
    "    if (ix == 12u) O[0] = vec4(mk.x ? v.x : O[0].x, mk.y ? v.y : O[0].y, mk.z ? v.z : O[0].z, mk.w ? v.w : O[0].w);\n"
    "    else { uint r = ix %% 12u;\n"
    "      R[r] = vec4(mk.x ? v.x : R[r].x, mk.y ? v.y : R[r].y, mk.z ? v.z : R[r].z, mk.w ? v.w : R[r].w); }\n"
    "  } else if (ty == 3u && m != 0u) {\n"
    "    if ((ix & 15u) == 5u) { O[5].x = (m & 1u) != 0u ? v.w : (m & 2u) != 0u ? v.z : (m & 4u) != 0u ? v.y : v.x;\n"
    "      fogw = true; } else { uint r = ix & 15u;\n"
    "      O[r] = vec4(mk.x ? v.x : O[r].x, mk.y ? v.y : O[r].y, mk.z ? v.z : O[r].z, mk.w ? v.w : O[r].w); }\n"
    "  } else if (ty == 5u) {\n"
    "    A0 = int(floor(v.x + 1.0 / 1024.0));\n"
    "  }\n"
    "}\n";

static const char k_vs_main[] =
    "void main() {\n"
    "  vSnap = vec4(0.0);\n"
    "  vKey = vec4(0.0);\n"
    "  uint inm = cw(0u), cmpm = cw(1u) >> 16, w1m = cw(2u) & 0xFFFFu;\n"
    "  uint fl = cw(4u);\n"
    "  for (int i = 0; i < 16; i++) {\n"
    "    uint bit = 1u << uint(i);\n"
    "    vec4 a = vec4(0.0);\n"
    "    if ((inm & bit) != 0u) a = VIN(i);\n"
    "    if ((inm & bit) == 0u) {\n"
    "      V[i] = vcur[i];\n"            /* not in the arrays: the register's current value */
    "    } else if ((cmpm & bit) != 0u) {\n"
    "      int p = int(a.x) | (int(a.y) << 16);\n"     /* packed 11:11:10 as two 16-bit halves */
    "      V[i] = vec4(vec3(bitfieldExtract(p, 0, 11), bitfieldExtract(p, 11, 11), bitfieldExtract(p, 22, 10)) /\n"
    "                  vec3(1023.0, 1023.0, 511.0), 1.0);\n"
    "    } else {\n"
    "      V[i] = (w1m & bit) != 0u ? vec4(a.xyz, 1.0) : a;\n"
    "    }\n"
    "    if ((inm & (inm >> 16) & bit) != 0u) V[i] = vec4(V[i].xy, 0.0, V[i].z);\n"   /* "3W" (vsh.h) */
    "  }\n"
    "  for (int i = 0; i < 12; i++) R[i] = vec4(0.0);\n"
    "  for (int i = 0; i < 16; i++) O[i] = vec4(0.0, 0.0, 0.0, 1.0);\n"
    "  O[6].x = float(cw(3u)) / 8.0;\n"            /* a point list's size register (vsh.h psize) */
    "  A0 = 0;\n"
    "  fogw = false;\n";

static const char k_vs_prog[] =
    "  uint ns = min(cw(5u), %uu);\n"
    "  for (uint s = 0u; s < ns; s++) {\n"
    "    uint b = %uu + s * %uu, w0 = cw(b), mo = w0 & 31u, io = (w0 >> 8) & 31u;\n"
    "    vec4 m = vec4(0.0), il = vec4(0.0);\n"
    "    if (mo != 0u) m = op(mo, rd(cw(b + 1u)), rd(cw(b + 2u)), rd(cw(b + 3u)));\n"
    "    if (io != 0u) il = op(io, rd(cw(b + 6u)), rd(cw(b + 7u)), rd(cw(b + 8u)));\n"
    "    if (mo != 0u) { uint o = cw(b + 4u); wr(o & 0xFFFFu, m); wr(o >> 16, m); }\n"
    "    if (io != 0u) { uint o = cw(b + 9u); wr(o & 0xFFFFu, il); wr(o >> 16, il); }\n"
    "  }\n";

static const char k_vs_tail[] =
    "  vec4 oPos = O[0], oD0 = O[3], oD1 = O[4], oFog = O[5], oPts = O[6], oB0 = O[7], oB1 = O[8];\n"
    "  bool so = (fl & %uu) != 0u;\n"
    "  vDiffuse = clamp(oD0, 0.0, 1.0);\n"
    "  vSpecular = so ? vec4(0.0, 0.0, 0.0, 1.0) : clamp(oD1, 0.0, 1.0);\n"
    "  vBack0 = clamp(oB0, 0.0, 1.0);\n"
    "  vBack1 = so ? vec4(0.0, 0.0, 0.0, 1.0) : clamp(oB1, 0.0, 1.0);\n"
    "  vDiffuseF = vDiffuse; vSpecularF = vSpecular; vBack0F = vBack0; vBack1F = vBack1;\n"
    "  vTex0 = O[9]; vTex1 = O[10]; vTex2 = O[11]; vTex3 = O[12];\n"
    "  uint ft = (fl >> 8) & 255u;\n"
    "  vFog = fogw ? oFog.x : ft != 0u ? 0.0 : 1.0;\n"
    /* (the NV2A's 64-pixel point limit, vsh.c) */
    "  gl_PointSize = clamp(oPts.x, 1.0, 63.875) * float(max((pc.flags >> 16) & 255u, 1u)) * " HLE_POINT_AA_GLSL ";\n"
    "  float w = oPos.w;\n"
    "  if (w == 0.0) w = 1.0;\n"
    "  if (isinf(w)) w = w > 0.0 ? uintBitsToFloat(0x5F800000u) : uintBitsToFloat(0xDF800000u);\n"
    "  vec2 scr = oPos.xy;\n"
    "%s"
    "  vec2 ndc = scr * pc.vp + vec2(-1.0, 1.0);\n"
    "%s"
    "  gl_Position = vec4(ndc * w, (fl & %uu) != 0u ? 0.0 : zC, w);\n"
    "%s%s"
    "  vW = w;\n"
    "}\n";


/* the outputs (vsh.c tail) */
static void vs_tail(Buf *b)
{
    put(b, k_vs_tail, HLE_UBER_V_SPECOFF, HLE_SUBPIXEL_GLSL("scr") HLE_TEXEL_EDGE_GLSL("scr"),
        HLE_ZNORM_GLSL("oPos.z", "zN") HLE_ZRANGE_GLSL("zN") HLE_ZCLIP_GLSL("zN", "w", "zC"), HLE_UBER_V_WBUF | HLE_UBER_V_ZFREE,
        g_hle_glsl_fognan ? HLE_FOGNAN_VS_GLSL : "", g_hle_glsl_zw ? HLE_ZW_NUDGE_GLSL : "");
}

/* An attribute read from the arrays (uber.h pull) as the host's vertex fetch
 * gives it: missing components 0, 0, 1. The words may lie off a word's edge
 * (a 16-bit attribute's place in a vertex). */
static const char k_vs_pull[] =
    "layout(set = %u, binding = 1) uniform usamplerBuffer uArr;\n"
    "vec4 pull(int i) {\n"
    "  uint d = u[(%uu + uint(i)) >> 2][(%uu + uint(i)) & 3u], ty = d & 7u, n = ((d >> 3) & 3u) + 1u, b = 10u + ((d >> 5) & 15u);\n"
    "  uint p = pc.mvp[b >> 2][b & 3u], at = d >> 9, sh = (at & 3u) * 8u;\n"
    "  int w = int((p >> 7) + (p & 127u) * uint(gl_VertexIndex) + (at >> 2));\n"
    "  uint nw = ty == 1u ? n : (ty == 2u || ty == 3u) ? 1u : (n + 1u) >> 1;\n"
    "  uvec4 r = uvec4(0u);\n"
    "  uint lo = texelFetch(uArr, w).r;\n"
    "  for (uint k = 0u; k < nw; k++) {\n"
    "    uint hi = sh != 0u || k + 1u < nw ? texelFetch(uArr, w + 1 + int(k)).r : 0u;\n"
    "    r[k] = sh == 0u ? lo : (lo >> sh) | (hi << (32u - sh));\n"
    "    lo = hi;\n"
    "  }\n"
    "  vec4 v;\n"
    "  if (ty == 1u) v = uintBitsToFloat(r);\n"
    "  else if (ty == 2u) v = unpackUnorm4x8(r.x).zyxw;\n"
    "  else if (ty == 3u) v = unpackUnorm4x8(r.x);\n"
    "  else if (ty == 4u) v = vec4(unpackSnorm2x16(r.x), unpackSnorm2x16(r.y));\n"
    "  else if (ty == 5u) v = vec4(bitfieldExtract(ivec4(r.xx, r.yy), 0, 16)) * vec4(1.0, 0.0, 1.0, 0.0) +\n"
    "                         vec4(bitfieldExtract(ivec4(r.xx, r.yy), 16, 16)) * vec4(0.0, 1.0, 0.0, 1.0);\n"
    "  else v = vec4(r.x & 0xFFFFu, r.x >> 16, r.y & 0xFFFFu, r.y >> 16);\n"
    "  return vec4(v.x, n > 1u ? v.y : 0.0, n > 2u ? v.z : 0.0, n > 3u ? v.w : 1.0);\n"
    "}\n"
    "#define VIN(i) pull(i)\n";

/* from's places in b's text made to; false without room */
static bool reword(Buf *b, const char *from, const char *to)
{
    const size_t fl = strlen(from), tl = strlen(to);
    for (char *p = strstr(b->p, from); p; p = strstr(p + tl, from)) {
        if (b->len + tl - fl >= b->cap) {
            return false;
        }
        memmove(p + tl, p + fl, b->len - (size_t)(p - b->p) - fl + 1);
        memcpy(p, to, tl);
        b->len += tl - fl;
    }
    return true;
}

static void vs_head(Buf *b, unsigned set, bool pull)
{
    char in[2560];
    if (pull) {
        snprintf(in, sizeof(in), k_vs_pull, set, (unsigned)HLE_UBER_LAYOUT_AT, (unsigned)HLE_UBER_LAYOUT_AT);
    } else {
        snprintf(in, sizeof(in), "layout(location = 0) in vec4 vin[16];\n#define VIN(i) vin[i]\n");
    }
    put(b, k_vs_head, set, (unsigned)(HLE_UBER_WORDS / 4), in);
}

/* (pull) the push block's mvp as words, what the text reads of it as floats the
 * same: the arrays' places aren't floats a driver may flush */
static bool vs_words(Buf *b)
{
    return reword(b, "mat4 mvp;", "uvec4 mvp[4];") && reword(b, "pc.mvp[2]", "uintBitsToFloat(pc.mvp[2])") &&
           reword(b, "pc.mvp[m >> 2]", "uintBitsToFloat(pc.mvp[m >> 2])");
}

/* ---- the fixed function's vertex stage (ffhw.h) -------------------------------------
 * ffhw.c's arithmetic, as its text has it, from the key in words 64 - 75 (HleFfhwKey's
 * bytes): skinning, the normal, texture coordinate generation and matrices, the
 * lights (one side, D3D's spot, the specular power through pow), the colours, the
 * fog coordinate, the point size, the screen position. */
static const char k_ff_lib[] =
    "const int CC = %d, CMV = %d, CIMV = %d, CTM = %d, CTG = %d, CVP = %d, CFP = %d, CEYE = %d;\n"
    "const int CAMB = %d, CEMI = %d, CPAR = %d, CPT = %d, CL = %d, LV = %d;\n"
    "const int LAMB = %d, LDIF = %d, LSPC = %d, LRNG = %d, LHALF = %d, LDIR = %d, LSPOT = %d, LPOS = %d, LATT = %d;\n"
    "uint kb(uint i) { return (cw(%uu + (i >> 2)) >> (8u * (i & 3u))) & 255u; }\n"
    "vec4 XF(vec4 v, int b) { return vec4(dot(v, c[b]), dot(v, c[b + 1]), dot(v, c[b + 2]), dot(v, c[b + 3])); }\n"
    "vec4 XFN(vec4 v, int b) {\n"
    "  return vec4(nvdot(v, c[b]), nvdot(v, c[b + 1]), nvdot(v, c[b + 2]), nvdot(v, c[b + 3]));\n"
    "}\n"
    /* ffhw.c src_rgb: the material's (the register holds it), the diffuse or the specular register */
    "vec3 srgb(uint s) { return s == 1u ? V[3].rgb : s == 2u ? V[4].rgb : vec3(1.0); }\n";

static const char k_ff_body[] =
    "  vec4 pos = V[0], n4 = vec4(V[2].xyz, 0.0), tPos;\n"
    "  vec3 tN;\n"
    "  uint sk = kb(4u);\n"
    "  if (sk == 0u || sk > 6u) {\n"          /* (ffhw.c skinning: k_skin's n 0 past 6 too) */
    "    tPos = XF(pos, CMV);\n"
    "    tN = XF(n4, CIMV).xyz;\n"
    "  } else {\n"                          /* 1 2G 2 2 3 3G 3 4G 4 (ffhw.c k_skin) */
    "    uint n = (sk + 3u) / 2u;\n"
    "    bool mw = (sk & 1u) != 0u;\n"
    "    tPos = vec4(0.0);\n"
    "    tN = vec3(0.0);\n"
    "    float wn = 1.0, wi;\n"
    "    for (uint i = 0u; i < n; i++) {\n"
    "      if (mw && i == n - 1u) wi = wn;\n"
    "      else { wi = V[1][i]; if (mw) wn -= wi; }\n"
    "      tPos += XF(pos, CMV + 4 * int(i)) * wi;\n"
    "      tN += XF(n4, CIMV + 4 * int(i)).xyz * wi;\n"
    "    }\n"
    "  }\n"
    "  if (kb(6u) != 0u) tN = normalize(tN);\n"
    /* ffhw.c texgen */
    "  for (int s = 0; s < 4; s++) {\n"
    "    vec4 t = V[9 + s];\n"
    "    for (int j = 0; j < 4; j++) {\n"
    "      uint g = kb(24u + uint(4 * s + j));\n"
    "      int pl = CTG + 4 * s + j;\n"
    "      if (g == 1u) t[j] = dot(c[pl], tPos);\n"
    "      else if (g == 2u) t[j] = dot(c[pl], pos);\n"
    "      else if (g == 3u && j < 2) { vec3 r = reflect(normalize(tPos.xyz), tN);\n"
    "        t[j] = r[j] / (2.0 * length(r + vec3(0.0, 0.0, 1.0))) + 0.5; }\n"
    "      else if (g == 4u && j < 3) t[j] = reflect(normalize(tPos.xyz), tN)[j];\n"
    "      else if (g == 5u && j < 3) t[j] = tN[j];\n"
    "    }\n"
    "    if (((kb(40u) >> uint(s)) & 1u) != 0u) t = XF(t, CTM + 4 * s);\n"
    "    O[9 + s] = t;\n"
    "  }\n"
    /* ffhw.c lighting */
    "  uint lt = kb(5u);\n"
    "  vec4 fD0, fD1;\n"
    "  if (lt == 0u) {\n"
    "    fD0 = V[3]; fD1 = V[4];\n"
    "  } else {\n"
    "    uint s0 = kb(12u), s1 = kb(13u), s2 = kb(14u), s3 = kb(15u);\n"
    "    float a = s2 == 1u ? V[3].a : s2 == 2u ? V[4].a : c[CAMB].w;\n"
    "    fD0 = vec4((s1 == 0u ? c[CAMB].rgb : srgb(s1)) * c[CEMI].rgb + (s0 == 0u ? c[CAMB].rgb : srgb(s0)), a);\n"
    "    fD1 = vec4(0.0, 0.0, 0.0, V[4].a);\n"
    "    bool le = kb(7u) != 0u;\n"
    "    vec3 eyeV = le ? normalize(c[CEYE].xyz / c[CEYE].w - tPos.xyz / tPos.w) : vec3(0.0, 0.0, -1.0);\n"
    "    [[dont_unroll]] for (int li = 0; li < 8; li++) {\n"
    "      uint t = kb(16u + uint(li));\n"
    "      if (t == 0u) continue;\n"
    "      int L = CL + LV * li;\n"
    "      float att = 1.0, nl, nh;\n"
    "      bool lit = true;\n"
    "      if (t == 1u) {\n"
    "        vec3 Ld = normalize(c[L + LDIR].xyz);\n"
    "        nl = max(dot(tN, Ld), 0.0);\n"
    "        nh = le ? max(dot(tN, normalize(Ld + eyeV)), 0.0) : max(dot(tN, c[L + LHALF].xyz), 0.0);\n"
    "      } else {\n"
    "        vec3 VP = c[L + LPOS].xyz - tPos.xyz / tPos.w;\n"
    "        float d = length(VP);\n"
    "        lit = d <= c[L + LRNG].x;\n"
    "        VP = normalize(VP);\n"
    "        vec3 at = c[L + LATT].xyz;\n"
    "        att = 1.0 / (at.x + at.y * d + at.z * d * d);\n"
    "        nl = max(dot(tN, VP), 0.0);\n"
    "        nh = max(dot(tN, normalize(VP + eyeV)), 0.0);\n"
    "        if (t == 3u) {\n"                /* D3D's spot (ffhw.c) */
    "          vec4 sd = c[L + LSPOT];\n"
    "          float inv = 1.0 / length(sd.xyz), cphi = -inv * sd.w;\n"
    "          float sdv = dot(sd.xyz, VP), rho = inv * sdv;\n"
    "          if (rho <= cphi) att = 0.0;\n"
    "          else if (rho <= inv + cphi) att *= sdv + sd.w;\n"
    "        }\n"
    "      }\n"
    "      if (lit) {\n"
    "        float pf = nl == 0.0 || nh == 0.0 ? 0.0 : pow(nh, c[CPAR].x);\n"
    "        fD0.rgb += c[L + LAMB].rgb * att;\n"
    "        fD0.rgb += srgb(s2) * c[L + LDIF].rgb * (att * nl);\n"
    "        fD1.rgb += srgb(s3) * c[L + LSPC].rgb * (att * pf);\n"
    "      }\n"
    "    }\n"
    "  }\n"
    /* ffhw.c's colours after */
    "  vec4 fB0 = V[7], fB1 = V[8];\n"
    "  if (kb(10u) == 0u) {\n"
    "    fD1 = vec4(0.0, 0.0, 0.0, 1.0); fB1 = vec4(0.0, 0.0, 0.0, 1.0);\n"
    "  } else {\n"
    "    if (kb(8u) == 0u) {\n"
    "      if (lt != 0u) fD0.rgb += fD1.rgb;\n"
    "      fD1 = V[4];\n"
    "    }\n"
    "    if (kb(9u) == 0u) { fD1.a = 1.0; fB1.a = 1.0; }\n"
    "  }\n"
    "  O[3] = fD0; O[4] = fD1; O[7] = fB0; O[8] = fB1;\n"
    /* ffhw.c's fog coordinate */
    "  uint fg = kb(11u);\n"
    "  fogw = fg != 0u;\n"
    "  if (fogw) {\n"
    "    uint m = fg - 1u;\n"
    "    vec3 fE = tPos.w != 0.0 && tPos.w != 1.0 ? tPos.xyz / tPos.w : tPos.xyz;\n"
    "    O[5].x = m == 0u ? clamp(V[4].a, 0.0, 1.0) : m == 1u ? length(fE) : m == 2u ? dot(c[CFP].xyz, fE) + c[CFP].w :\n"
    "             m == 3u ? abs(dot(c[CFP].xyz, fE) + c[CFP].w) : V[5].x;\n"
    "  }\n"
    "  if (kb(41u) != 0u) {\n"
    "    float de = length(tPos.xyz);\n"
    "    float pmin = min(c[CPT + 1].w, 63.875), pmax = min(c[CPT].w + pmin, 63.875);\n"
    "    O[6].x = clamp((inversesqrt(c[CPT].x + c[CPT].y * de + c[CPT].z * de * de) + c[CPT + 1].z) * c[CPT].w +\n"
    "                   c[CPT + 1].w, pmin, pmax);\n"
    "  } else {\n"
    "    O[6].x = max(c[CPAR].z, 1.0);\n"
    "  }\n"
    /* ffhw.c's screen position: DP4s rounded once, RCC and a multiply */
    "  vec4 sp = XFN(sk != 0u ? tPos : pos, CC);\n"
    "  float aw = clamp(abs(sp.w), 5.421011e-20, 1.8446744e19);\n"
    "  float sw = sp.w < 0.0 ? -aw : aw;\n"
    "  O[0] = vec4((mulz(sp.xyzz, rcc4(sp.w)) + c[CVP].xyzz).xyz, sw);\n";

/* The two in one text, by the config's step count (0: the fixed function's key):
 * a pipeline each was twice the pipelines to have ready, and what a driver
 * takes its time on is the pixel stage beside it. */
size_t hle_uber_vs_glsl(char *buf, size_t cap, unsigned set, bool pull)
{
    Buf b = { buf, cap, 0, false };
    put(&b, "#version 450\n#extension GL_EXT_control_flow_attributes : enable\n%s", hle_push_glsl());
    vs_head(&b, set, pull);
    put(&b, k_ff_lib, HLE_FFHW_C_COMPOSITE, HLE_FFHW_C_MODELVIEW, HLE_FFHW_C_INVMODELVIEW, HLE_FFHW_C_TEXMAT,
        HLE_FFHW_C_TEXGEN, HLE_FFHW_C_VPOFF, HLE_FFHW_C_FOGPLANE, HLE_FFHW_C_EYE, HLE_FFHW_C_AMBIENT,
        HLE_FFHW_C_EMISSION, HLE_FFHW_C_PARAMS, HLE_FFHW_C_POINT, HLE_FFHW_C_LIGHTS, HLE_FFHW_LIGHT_VEC4,
        HLE_FFHW_L_AMBIENT, HLE_FFHW_L_DIFFUSE, HLE_FFHW_L_SPECULAR, HLE_FFHW_L_RANGE, HLE_FFHW_L_HALF,
        HLE_FFHW_L_DIRECTION, HLE_FFHW_L_SPOT, HLE_FFHW_L_POSITION, HLE_FFHW_L_ATTENUATION,
        (unsigned)HLE_UBER_STEPS_AT);
    put(&b, "%s  if (cw(5u) == 0u) {\n%s  } else {\n", k_vs_main, k_ff_body);
    put(&b, k_vs_prog, (unsigned)HLE_VSH_MAX_SLOTS, (unsigned)HLE_UBER_STEPS_AT, (unsigned)HLE_UBER_STEP_WORDS);
    /* a program writing no oFog: the fog its vertex finds left (vsh.c tail) */
    put(&b, "  if (!fogw) { int m = gl_VertexIndex %% 6; O[5].x = pc.mvp[m >> 2][m & 3]; fogw = true; }\n  }\n");
    vs_tail(&b);
    return b.overflow || (pull && !vs_words(&b)) ? 0 : b.len;
}

bool hle_uber_ff(const uint32_t *tokens, unsigned nslots, uint32_t *cfg)
{
    if (!hle_ffhw_is(tokens, nslots)) {
        return false;
    }
    memcpy(cfg + HLE_UBER_STEPS_AT, tokens, sizeof(HleFfhwKey));
    return true;
}

bool hle_uber_ff_ok(const HleVshKey *k, const uint32_t *tokens, unsigned nslots)
{
    return hle_ffhw_is(tokens, nslots) && !(k->zclamp && g_hle_glsl_zclamp);
}

/* ---- the pixel stage --------------------------------------------------------------
 * psh.c's arithmetic for the keys hle_uber_ps_ok takes: the colours as the
 * vertex stage gives them, the fog factor by its mode, the four stages by
 * their mode with their signed channels, the alpha kill and the colour key,
 * the combiners and the final one on a register file (psh.c reg: 0 zero, 1 C0,
 * 2 C1, 3 fog, 4 v0, 5 v1, 8 - 11 t0 - t3, 12 r0, 13 r1, the final combiner's
 * 14 v1 + r0 and 15 E F), the alpha test. */
static const char k_fs_head[] =
    "#extension GL_EXT_nonuniform_qualifier : require\n"
    "#extension GL_EXT_control_flow_attributes : enable\n"
    "%s"
    "layout(set = %u, binding = 0, std140) uniform UberCfg { uvec4 u[%u]; };\n"
    "layout(set = 0, binding = 0) uniform texture2D uTex2D[];\n"
    "layout(set = 0, binding = 1) uniform sampler uSmp[];\n"
    "layout(set = 0, binding = 2) uniform textureCube uTexCube[];\n"
    "layout(set = 0, binding = 3) uniform texture3D uTex3D[];\n"
    "layout(location = 0) in vec4 vDiffuse;\n"
    "layout(location = 1) in vec4 vSpecular;\n"
    "layout(location = 2) in vec4 vTex0i;\n"
    "layout(location = 3) in vec4 vTex1i;\n"
    "layout(location = 4) in vec4 vTex2i;\n"
    "layout(location = 5) in vec4 vTex3i;\n"
    "layout(location = 6) in float vFog;\n"
    "layout(location = 18) flat in vec4 vDiffuseF;\n"
    "layout(location = 19) flat in vec4 vSpecularF;\n"
    "layout(location = 7) in vec4 vBack0;\n"
    "layout(location = 8) in vec4 vBack1;\n"
    "layout(location = 20) flat in vec4 vBack0F;\n"
    "layout(location = 21) flat in vec4 vBack1F;\n"
    "%s"
    "layout(location = 0) out vec4 oColor;\n"
    HLE_DITHER_GLSL
    HLE_YUV_GLSL
    "uint cw(uint i) { return u[i >> 2][i & 3u]; }\n"
    "vec4 col(uint c) { return unpackUnorm4x8(c).zyxw; }\n"
    HLE_NVPROJ_GLSL
    HLE_BORDER_WHITE_GLSL
    HLE_NVRECT_GLSL
    HLE_UNSNAP1_GLSL
    "uint gVb;\n"                       /* the key's vol (HLE_PSH_RECT, HLE_PSH_RECT4) */
    /* psh.c rect_code: a linear texture kept to its own size */
    "vec2 rect(uint s, vec2 uv) {\n"
    "  if ((gVb & 0x20u) != 0u) {\n"
    "    uint r = floatBitsToUint(pc.scr[s]);\n"
    "    if (r != 0u)\n"
    "      uv = nvrectr(uv, r, (pc.flags & (256u << s)) != 0u ? 0.5 / float(pc.flags >> 24) : 0.5);\n"
    "  } else if ((gVb & 0x10u) != 0u) {\n"
    "    uint r = floatBitsToUint(pc.fog.w);\n"
    "    if (r != 0u && s == ((r >> 28 & 1u) | (r >> 30 & 2u)))\n"
    "      uv = nvrect(uv, (pc.flags & (256u << s)) != 0u ? 0.5 / float(pc.flags >> 24) : 0.5);\n"
    "  }\n"
    "  return uv;\n"
    "}\n"
    /* A stage's texture read, one place in the text for each kind of image: 0 a 2D
     * one as psh.c's samp reads it, 1 a 2D one as it comes, 2 a volume, 3 a cube
     * map. psh.c's text has only the reads its key needs; here each place the
     * drivers found one was all of its reads again, the filters and the 2D
     * smoothing in it: 56 a call, five calls, 4 s of an RTX 4080's compiler and
     * 17 of the Xbox Series X's. samp's: the texel coordinates of a linear
     * texture, HLE_NEAREST_GLSL's nudge (nd), the convolution's taps (sconv: j)
     * about each of the smoothing's places (HLE_SAMP4_GLSL: p, the four console
     * pixels, then the two past an edge). The indices are the draw's: no
     * nonuniformEXT, which AMD's compilers make a loop of. */
    "vec4 fetch(uint s, uint kind, vec3 q, vec2 nd) {\n"
    "  uint tw = pc.tex[s], ti = tw & 0xFFFFu, si = (tw >> 16) & 0x0FFFu;\n"
    "  if (kind == 2u) return texture(sampler3D(uTex3D[ti], uSmp[si]), q);\n"
    "  if (kind == 3u) {\n"
    "    if (q == vec3(0.0)) return vec4(0.0, 0.0, 0.0, 1.0);\n"
    "    return texture(samplerCube(uTexCube[ti], uSmp[si]), q);\n"
    "  }\n"
    "  bool raw = kind == 1u, four = !raw && gQ;\n"
    "  bool bw = !raw && (tw & 0x60000000u) == 0x60000000u;\n"
    "  uint cv = raw || bw ? 0u : tw >> 29 & 3u, nt = cv == 0u ? 1u : cv == 1u ? 3u : 4u, n = four ? 6u * nt : nt;\n"
    "  vec2 sz = vec2(textureSize(sampler2D(uTex2D[ti], uSmp[0]), 0)), dv = vec2(1.0), nn = vec2(0.0), ea = vec2(0.0);\n"
    "  if (!raw && (pc.flags & (1u << s)) != 0u) dv = sz / ((pc.flags & (256u << s)) != 0u ? float(pc.flags >> 24) : 1.0);\n"
    "  if (!raw && (tw & 0x80000000u) != 0u) nn = nd * (1.0 / 256.0) / sz;\n"
    "  vec4 c = vec4(0.0);\n"
    "  [[dont_unroll]] for (uint i = 0u; i < n; i++) {\n"
    "    uint p = i / nt, j = i %% nt;\n"
    "    vec2 uv = q.xy, o = vec2(0.0);\n"
    "    float w = cv == 0u ? 1.0 : cv == 1u && j == 0u ? 0.5 : 0.25;\n"
    "    if (four) {\n"
    "      bool hx = (p & 1u) != 0u, hy = (p & 2u) != 0u;\n"
    "      if (p < 4u) {\n"
    "        uv += gSx * (hx ? gO.z : gO.x) + gSy * (hy ? gO.w : gO.y);\n"
    "        w *= (hx ? gW.x : 1.0 - gW.x) * (hy ? gW.y : 1.0 - gW.y);\n"
    "      } else {\n"
    "        if ((hx ? gEw.y : gEw.x) <= 0.0) continue;\n"
    "        uv += hx ? gSy * gEo.y : gSx * gEo.x;\n"
    "      }\n"
    "    }\n"
    "    if (!raw) uv = rect(s, uv) / dv + nn;\n"
    "    if (cv == 1u && j != 0u) o = vec2(j == 1u ? -1.0 : 1.0, 0.5);\n"
    "    if (cv >= 2u) o = vec2((j & 1u) != 0u ? 0.5 : -0.5, (j & 2u) != 0u ? 0.5 : -0.5);\n"
    "    vec4 t = texture(sampler2D(uTex2D[ti], uSmp[si]), uv + o / sz);\n"
    "    if (bw) t = bwhite(s, ti, uv, t);\n"
    "    t *= w;\n"
    "    if (p < 4u) c += t; else if (p == 4u) ea.x += t.a; else ea.y += t.a;\n"
    "  }\n"
    "  if (four) {\n"
    "    if (gEw.x > 0.0 && ea.x < 0.002) c.a *= 1.0 - gEw.x;\n"
    "    if (gEw.y > 0.0 && ea.y < 0.002) c.a *= 1.0 - gEw.y;\n"
    "  }\n"
    "  return c;\n"
    "}\n"
    /* HLE_NEAREST_DIR_GLSL's, the stage's own */
    "vec2 ndir(uint s, vec4 t) {\n"
    "  vec2 q = nvproj(t).xy, g = dFdx(q) + dFdy(q);\n"
    "  return vec2(g.x < 0.0 ? -1.0 : 1.0, g.y < 0.0 ? -1.0 : 1.0);\n"
    "}\n"
    /* psh.c sfun: the signed channels converted, then filtered */
    "vec4 sgn4(vec4 c) {\n"
    "  vec4 v = floor(c * 255.0 + 0.5);\n"
    "  return max(mix(v, v - 256.0, greaterThanEqual(v, vec4(128.0))) / 127.0, -1.0);\n"
    "}\n"
    /* psh.c sbilod: a level's four texels signed, then blended (the stage's sampler, its
     * addressing with them), the next level's after them */
    "vec4 samps(uint s, vec2 uv, vec4 f, bvec4 m, bool pt) {\n"
    "  if (pt) return mix(f, sgn4(f), m);\n"
    "  uint ti = pc.tex[s] & 0xFFFFu, si = (pc.tex[s] >> 16) & 0x0FFFu;\n"
    "  uv = rect(s, uv);\n"
    "  if ((pc.flags & (1u << s)) != 0u)\n"
    "    uv /= vec2(textureSize(sampler2D(uTex2D[ti], uSmp[0]), 0)) / ((pc.flags & (256u << s)) != 0u ? float(pc.flags >> 24) : 1.0);\n"
    "  int nl = textureQueryLevels(sampler2D(uTex2D[ti], uSmp[si])), l0 = 0;\n"
    "  float lf = 0.0;\n"
    "  if (nl > 1) {\n"
    "    float lx = textureQueryLod(sampler2D(uTex2D[ti], uSmp[si]), uv).x;\n"
    "    l0 = min(int(floor(lx)), nl - 1);\n"
    "    lf = l0 + 1 < nl ? lx - float(l0) : 0.0;\n"
    "  }\n"
    "  vec4 v = vec4(0.0);\n"
    "  [[dont_unroll]] for (uint i = 0u; i < (lf > 0.0 ? 8u : 4u); i++) {\n"
    "    int l = l0 + int(i >> 2);\n"
    "    vec2 h = vec2(float(i & 1u), float((i >> 1) & 1u)), sz = vec2(textureSize(sampler2D(uTex2D[ti], uSmp[0]), l));\n"
    "    vec2 p = uv * sz - 0.5, b = floor(p), w = mix(1.0 - (p - b), p - b, h);\n"
    "    v += sgn4(textureLod(sampler2D(uTex2D[ti], uSmp[si]), (b + h + 0.5) / sz, float(l))) *\n"
    "         (w.x * w.y * (i < 4u ? 1.0 - lf : lf));\n"
    "  }\n"
    "  return mix(f, v, m);\n"
    "}\n"
    /* PSDotMapping of a texel to a vector (psh.c dmap; HILO_1 as the halves) */
    "vec3 dmap(uint m, vec4 c) {\n"
    "  if (m == 0u) return c.rgb;\n"
    "  if (m == 4u) { uvec4 i = uvec4(c * 255.0 + 0.5);\n"
    "    return vec3(float(i.a << 8 | i.r), float(i.g << 8 | i.b), 65535.0) / 65535.0; }\n"
    "  if (m == 3u) { vec3 v = floor(c.rgb * 255.0 + 0.5);\n"
    "    return mix(v, v - 256.0, greaterThanEqual(v, vec3(128.0))) / 127.0; }\n"
    "  if (m >= 4u) { vec2 h = c.rg * 2.0 - 1.0;\n"
    "    return vec3(h, sqrt(max(1.0 - dot(h, h), 0.0))); }\n"
    "  return c.rgb * 2.0 - 1.0;\n"
    "}\n"
    /* bytes as two's complement over 127 (bump offsets) */
    "vec2 sgn8(vec2 c) {\n"
    "  vec2 v = floor(c * 255.0 + 0.5);\n"
    "  return mix(v, v - 256.0, greaterThanEqual(v, vec2(128.0))) / 127.0;\n"
    "}\n"
    /* psh.c: the other kind of texture than a mode fetches (HLE_PSH_TKIND) */
    "vec2 cube2d(vec3 d) {\n"
    "  vec3 a = abs(d);\n"
    "  if (a.x > a.y && a.x > a.z) return vec2(d.x > 0.0 ? -d.z : d.z, d.y) / a.x;\n"
    "  if (a.y > a.x && a.y > a.z) return vec2(d.x, d.y > 0.0 ? -d.z : d.z) / a.y;\n"
    "  return vec2(d.z > 0.0 ? d.x : -d.x, d.y) / a.z;\n"
    "}\n"
    /* a shadow buffer (psh.c shadow_sample): the stored depth against r by the
     * function, the four results weighted; shw: the key's shadow | shadow_fmt << 8 */
    "vec4 shsamp(uint s, vec4 tc, bool p3, uint shw) {\n"
    "  uint fn = (shw >> 4) & 7u, fmt = (shw >> (8u + 2u * s)) & 3u;\n"
    "  if (fn == 0u || fn == 7u) return vec4(fn != 0u ? 1.0 : 0.0);\n"
    "  uint ti = pc.tex[s] & 0xFFFFu, si = (pc.tex[s] >> 16) & 0x0FFFu;\n"
    "  vec3 pq = nvproj(tc);\n"
    "  vec2 uv = rect(s, pq.xy);\n"
    "  vec2 sz = vec2(textureSize(sampler2D(uTex2D[ti], uSmp[0]), 0));\n"
    "  if ((pc.flags & (1u << s)) != 0u)\n"
    "    uv /= sz / ((pc.flags & (256u << s)) != 0u ? float(pc.flags >> 24) : 1.0);\n"
    "  float m = fmt == 1u ? 16777215.0 : fmt == 2u ? 65535.0 : fmt == 3u ? 511.9375 : 1.0;\n"
    "  float r = p3 ? clamp(pq.z, 0.0, m) : 0.0;\n"
    "  vec4 d = textureGather(sampler2D(uTex2D[ti], uSmp[si]), uv) * m;\n"
    /* r at a 24 or 16-bit word's top, rounding only: just under it (psh.c
     * shadow_sample, #786); past that, beyond the range: the top itself */
    "  bool hi = (fmt == 1u || fmt == 2u) && r >= m && pq.z < m * 1.000003814697265625;\n"
    "  vec4 dd = hi ? d - m : d, rr = vec4(hi ? -0.5 : r);\n"
    "  vec4 q = vec4(fn == 1u ? lessThan(dd, rr) : fn == 2u ? equal(dd, rr) : fn == 3u ? lessThanEqual(dd, rr) :\n"
    "                fn == 4u ? greaterThan(dd, rr) : fn == 5u ? notEqual(dd, rr) : greaterThanEqual(dd, rr));\n"
    "  vec2 f = fract(uv * sz - 0.5);\n"
    "  return vec4(mix(mix(q.w, q.z, f.x), mix(q.x, q.y, f.x), f.y));\n"
    "}\n"
    "bool ckey(vec4 t, uint key, uint mask) {\n"
    "  uvec4 c = uvec4(clamp(t, 0.0, 1.0) * 255.0 + 0.5);\n"
    "  return (((c.a << 24) | (c.r << 16) | (c.g << 8) | c.b) & mask) == (key & mask);\n"
    "}\n"
    /* the registers as variables, picked by a switch on the config's (uniform) words: an
     * array indexed by them went to the GPU's local memory */
    "vec4 rC0, rC1, rFog, rV0, rV1, rT0, rT1, rT2, rT3, rR0, rR1, rVR, rEF;\n"
    "vec4 tR0, tR1, tR2, tR3;\n"
    "vec4 gT(uint i) { return i == 0u ? rT0 : i == 1u ? rT1 : i == 2u ? rT2 : rT3; }\n"
    "vec4 gTR(uint i) { return i == 0u ? tR0 : i == 1u ? tR1 : i == 2u ? tR2 : tR3; }\n"
    "float hb;\n"
    /* an input of a combiner (psh.c in_expr): fin, the final combiner's (14, 15 read) */
    "vec3 inm(uint i, vec3 x) {\n"
    "  switch ((i >> 5) & 7u) {\n"
    "  case 0u: return max(x, 0.0);\n"
    "  case 1u: return 1.0 - clamp(x, 0.0, 1.0);\n"
    "  case 2u: return 2.0 * max(x, 0.0) - 1.0;\n"
    "  case 3u: return -2.0 * max(x, 0.0) + 1.0;\n"
    "  case 4u: return max(x, 0.0) - hb;\n"
    "  case 5u: return -max(x, 0.0) + hb;\n"
    "  case 6u: return x;\n"
    "  }\n"
    "  return -x;\n"
    "}\n"
    "vec4 grd(uint i, bool fin) {\n"
    "  switch (i & 15u) {\n"
    "  case 1u: return rC0;\n"
    "  case 2u: return rC1;\n"
    "  case 3u: return rFog;\n"
    "  case 4u: return rV0;\n"
    "  case 5u: return rV1;\n"
    "  case 8u: return rT0;\n"
    "  case 9u: return rT1;\n"
    "  case 10u: return rT2;\n"
    "  case 11u: return rT3;\n"
    "  case 12u: return rR0;\n"
    "  case 13u: return rR1;\n"
    "  case 14u: return fin ? rVR : vec4(0.0);\n"
    "  case 15u: return fin ? rEF : vec4(0.0);\n"
    "  }\n"
    "  return vec4(0.0);\n"
    "}\n"
    "vec3 inr(uint i, bool fin) {\n"
    "  vec4 g = grd(i, fin);\n"
    "  vec3 x = (i & 0x10u) != 0u ? g.aaa : g.rgb;\n"
    "  return inm(i, x);\n"
    "}\n"
    "float ina(uint i, bool fin) {\n"
    "  vec4 g = grd(i, fin);\n"
    "  return inm(i, vec3((i & 0x10u) != 0u ? g.a : g.b)).x;\n"
    "}\n"
    /* a stage's result through its output mapping (psh.c out_expr) */
    "vec3 outm(uint o, vec3 v) {\n"
    "  switch ((o >> 15) & 7u) {\n"
    "  case 1u: return v - hb;\n"
    "  case 2u: return v * 2.0;\n"
    "  case 3u: return (v - hb) * 2.0;\n"
    "  case 4u: return v * 4.0;\n"
    "  case 6u: return v * 0.5;\n"
    "  }\n"
    "  return v;\n"
    "}\n"
    /* the writable registers (psh.c dst) */
    "void wr3(uint d, vec3 v) {\n"
    "  switch (d & 15u) {\n"
    "  case 4u: rV0.rgb = v; break;\n"
    "  case 5u: rV1.rgb = v; break;\n"
    "  case 8u: rT0.rgb = v; break;\n"
    "  case 9u: rT1.rgb = v; break;\n"
    "  case 10u: rT2.rgb = v; break;\n"
    "  case 11u: rT3.rgb = v; break;\n"
    "  case 12u: rR0.rgb = v; break;\n"
    "  case 13u: rR1.rgb = v; break;\n"
    "  }\n"
    "}\n"
    "void wr1(uint d, float v) {\n"
    "  switch (d & 15u) {\n"
    "  case 4u: rV0.a = v; break;\n"
    "  case 5u: rV1.a = v; break;\n"
    "  case 8u: rT0.a = v; break;\n"
    "  case 9u: rT1.a = v; break;\n"
    "  case 10u: rT2.a = v; break;\n"
    "  case 11u: rT3.a = v; break;\n"
    "  case 12u: rR0.a = v; break;\n"
    "  case 13u: rR1.a = v; break;\n"
    "  }\n"
    "}\n";

static const char k_fs_main[] =
    "void main() {\n"
    "  tri2d();\n"
    "  uint pf = cw(51u), cnt = cw(42u), tm = cw(43u), cmp = cw(46u), vb = pf >> 20, shw = cw(52u);\n"
    "  uint dm = cw(44u), itx = cw(45u), tsg = dm >> 16, sgm = 0u;\n"
    "  gVb = vb;\n"
    "  bool fl = (pf & 0x800u) != 0u;\n"
    "  vec4 v0 = fl ? vDiffuseF : vDiffuse, v1 = fl ? vSpecularF : vSpecular;\n"
    "  if ((pf & 0x10000u) != 0u && !gl_FrontFacing) {\n"
    "    v0 = fl ? vBack0F : vBack0;\n"
    "    v1 = fl ? vBack1F : vBack1;\n"
    "  }\n"
    "%s"
    /* the fog factor (psh.c: 0 none, 1 the vertex's, 2 EXP, 3 EXP2, 4 LINEAR, of the
     * signed distance or |distance| (fog_abs)) */
    "  uint fm = (pf >> 4) & 15u;\n"
    "  float fd = (pf & 0x100u) != 0u ? abs(vFog) : vFog;\n"
    "  float fogf = 1.0;\n"
    "  if (fm == 1u) fogf = isnan(vFog) ? 1.0 : clamp(vFog, 0.0, 1.0);\n"
    "  else if (fm == 2u) fogf = exp(-fd * pc.fog.z);\n"
    "  else if (fm == 3u) { float e = fd * pc.fog.z; fogf = exp(-e * e); }\n"
    "  else if (fm >= 4u) fogf = (pc.fog.y - fd) / (pc.fog.y - pc.fog.x);\n"
    "  if (fm >= 2u) fogf = NOFOG ? 1.0 : clamp(fogf, 0.0, 1.0);\n"
    /* the stages by their mode (psh.c: NONE, PROJECT2D, PROJECT3D, CUBEMAP, PASSTHRU,
     * CLIPPLANE; the full form: shadow buffers, BUMPENVMAP, BUMPENVMAP_LUM, the dot-product
     * and dependent stages, signed channels), each mode's coordinates and kind of read
     * (fetch), then the read, its alpha kill and colour key after it. A pixel is
     * discarded after the last stage: the others' derivatives need it till then */
    "  bool kill = false;\n"
    "  float dt1 = 0.0, dt2 = 0.0, dt3 = 0.0;\n"
    "  [[dont_unroll]] for (uint s = 0u; s < 4u; s++) {\n"
    "    uint m = (tm >> (5u * s)) & 31u;\n"
    "    vec4 tc = unsnap(s == 0u ? vTex0i : s == 1u ? vTex1i : s == 2u ? vTex2i : vTex3i), t = vec4(0.0, 0.0, 0.0, 1.0);\n"
    /* a point sprite's stage 3 reads the point's own coordinates (psh.c; this
     * form only for point lists: Dozen makes every stage before a pixel stage
     * reading them write them) */
    "#if UB_PSPRITE\n"
    "    if (s == 3u) tc = vec4(gl_PointCoord, 1.0, 1.0);\n"
    "#endif\n"
    "    bool tk = ((cmp >> (16u + s)) & 1u) != 0u, vol = ((vb >> s) & 1u) != 0u, sh = ((shw >> s) & 1u) != 0u;\n"
    "    bool shp = sh && (m == 1u || m == 2u);\n"
    /* the way into a quad of a point-sampled stage's coordinates (ff.h
     * HLE_TEX_NEAREST) */
    "    vec2 nd = ndir(s, tc);\n"
    /* a plain 2D stage over a 2D quad, read at the console pixel's centre
     * (ff.h snap2d; uniform: the draw's words) */
    "    gQ = false;\n"
    "    if (m == 1u && !vol && !tk && !sh && (UB_PSPRITE == 0 || s != 3u)) tc = snap2d(s, tc);\n"
    "    vec3 pj = nvproj(tc), q = pj, cd = tc.xyz;\n"
    "    uint kind = 9u;\n"
    "    bool cube = m == 3u;\n"                    /* (cd: a cube map's direction) */
    "#if UB_FULL\n"
    "    uint ins = s == 3u ? (itx >> 20) & 3u : s == 2u ? (itx >> 16) & 1u : 0u;\n"
    "    vec4 tin = gTR(ins);\n"
    "    if (s != 0u && (m == 17u || (m >= 9u && m <= 14u) || m == 18u)) {\n"
    "      float dv = dot(tc.xyz, dmap((dm >> (4u * (s - 1u))) & 7u, tin));\n"
    "      if (s == 1u) dt1 = dv; else if (s == 2u) dt2 = dv; else dt3 = dv;\n"
    "    }\n"
    "    if (s == 2u && m == 11u) {\n"
    "#if UB_PSPRITE\n"
    "      vec3 t3 = vec3(gl_PointCoord, 1.0);\n"
    "#else\n"
    "      vec3 t3 = vTex3i.xyz;\n"
    "#endif\n"
    "      dt3 = dot(t3, dmap((dm >> 8) & 7u, gTR((itx >> 20) & 3u)));\n"
    "    }\n"
    "#endif\n"
    "    if (m == 1u) {\n"
    "      kind = tk ? 3u : vol ? 2u : 0u;\n"
    "      q = tk ? normalize(vec3(1.0, pj.y, -pj.x)) : vec3(pj.xy, 0.0);\n"
    "    } else if (m == 2u) kind = 2u;\n"
    "    else if (m == 4u) t = clamp(tc, 0.0, 1.0);\n"
    "    else if (m == 5u) {\n"
    "      t = vec4(0.0);\n"
    "      bvec4 ge = notEqual(uvec4(cmp >> (4u * s)) & uvec4(1u, 2u, 4u, 8u), uvec4(0u));\n"
    "      if (any(equal(ge, greaterThanEqual(tc, vec4(0.0))))) kill = true;\n"
    "    }\n"
    "#if UB_FULL\n"
    "    else if (m == 6u || m == 7u) {\n"
    /* bump-env (stages 1 - 3): the input stage's (b, g) as signed bytes, or as the
     * texture unit gives them signed (psh.c bump_in), through the matrix; LUM's scale
     * by its r */
    "      uint mi = ((sgm >> ins) & 1u) != 0u ? (tsg >> (4u * ins)) & 12u : 0u;\n"
    "      vec2 bi = mi == 12u ? gT(ins).bg : sgn8(tin.bg);\n"
    "      uvec2 mt = s == 1u ? pc.bump.xy : s == 2u ? pc.bump.zw : pc.bump3;\n"
    /* ((s, t) not divided by q: psh.c's offset texture) */
    "      q = vec3(tc.xy + mat2(unpackHalf2x16(mt.x), unpackHalf2x16(mt.y)) * bi, tc.z);\n"
    "      kind = vol ? 2u : 0u;\n"
    "    } else if (m == 9u) { kind = 0u; q.xy = s == 2u ? vec2(dt1, dt2) : vec2(dt2, dt3); }\n"
    "    else if (m == 11u || m == 14u || m == 12u || m == 18u) {\n"
    "      vec3 nv = vec3(dt1, dt2, dt3), e = vec3(vTex1i.w, vTex2i.w, UB_PSPRITE == 0 ? vTex3i.w : 1.0);\n"
    "      cube = true;\n"
    "      cd = m == 11u || m == 14u ? nv : 2.0 * nv * dot(nv, e) / max(dot(nv, nv), 1e-8) - e;\n"
    "    } else if (m == 13u) { kind = tk ? 1u : 2u; q = vec3(dt1, dt2, dt3); }\n"
    "    else if (m == 15u || m == 16u) { kind = 1u; q.xy = m == 15u ? tin.ar : tin.gb; }\n"
    "    else if (m == 17u) t = vec4(0.0);\n"
    "    else if (m == 8u || m == 10u) kind = 0u;\n"
    "#endif\n"
    "    if (cube) { kind = tk ? 1u : 3u; q = tk ? vec3(cube2d(cd), 0.0) : cd; }\n"
    "#if UB_FULL\n"
    "    if (shp) t = shsamp(s, tc, m == 2u, shw); else\n"
    "#endif\n"
    "    if (kind != 9u) t = fetch(s, kind, q, nd);\n"
    "#if UB_FULL\n"
    "    if (m == 7u) {\n"
    "      vec2 l = unpackHalf2x16(pc.bumpl[s - 1u]);\n"
    "      t.rgb *= clamp(l.x * tin.r + l.y, 0.0, 1.0);\n"
    "    }\n"
    "#endif\n"
    /* a signed stage (psh.c signed_stage): its texel as sampled kept (tr), the channels
     * the texture unit gives signed converted: flipped bytes centred on 0x80, a 2D
     * image gathered and filtered as signed, the others as sampled */
    "    vec4 tr = t;\n"
    "#if UB_FULL\n"
    "    uint sg = (tsg >> (4u * s)) & 15u;\n"
    "    if (sg != 0u && m != 0u && m != 4u && m != 5u && m != 17u && !shp) {\n"
    "      sgm |= 1u << s;\n"
    "      bvec4 mk = bvec4((sg & 2u) != 0u, (sg & 4u) != 0u, (sg & 8u) != 0u, (sg & 1u) != 0u);\n"
    "      if (((itx >> s) & 1u) != 0u) {\n"
    "        tr = mix(t, mod(floor(t * 255.0 + 0.5) + 128.0, 256.0) / 255.0, mk);\n"
    "        t = mix(t, clamp((t * 255.0 - 128.0) / 127.0, -1.0, 1.0), mk);\n"
    "      } else if (m == 1u && !vol) {\n"
    "        t = samps(s, pj.xy, t, mk, ((dm >> (12u + s)) & 1u) != 0u);\n"
    "      } else {\n"
    "        t = mix(t, sgn4(t), mk);\n"
    "      }\n"
    "    }\n"
    "#endif\n"
    "    if (s == 0u) tR0 = tr; else if (s == 1u) tR1 = tr; else if (s == 2u) tR2 = tr; else tR3 = tr;\n"
    "    if (m != 0u && m != 4u && m != 5u && m != 17u) {\n"
    /* a YUY2 / UYVY texel back in YCbCr (psh.h HLE_PSH_YUV) */
    "      if (((cmp >> (20u + s)) & 1u) != 0u) t.rgb = nvycc(t.rgb);\n"
    "      if (((pf >> (12u + s)) & 1u) != 0u && t.a == 0.0) kill = true;\n"
    "      uint ko = (tm >> (20u + 2u * s)) & 3u;\n"
    "      if (ko != 0u && ckey(t, cw(47u + s), ((tm >> (28u + s)) & 1u) != 0u ? 0x00FFFFFFu : 0xFFFFFFFFu)) {\n"
    "        if (ko == 1u) t.a = 0.0; else if (ko == 2u) t = vec4(0.0); else kill = true;\n"
    "      }\n"
    "    }\n"
    "    if (s == 0u) rT0 = t; else if (s == 1u) rT1 = t; else if (s == 2u) rT2 = t; else rT3 = t;\n"
    "  }\n"
    "  if (kill) discard;\n"
    "  rFog = vec4(col(pc.fog_color).rgb, fogf); rV0 = v0; rV1 = v1;\n"
    "  rR0 = vec4(0.0, 0.0, 0.0, rT0.a); rR1 = vec4(0.0); rVR = vec4(0.0); rEF = vec4(0.0);\n"
    /* the bias's half: 0x80 / 0xFF where a MUX is on the MSB (psh.c) */
    "  uint n = min(cnt & 0xFFu, 8u);\n"
    "  hb = 0.5;\n"
    "  if ((cnt & 0x100u) != 0u)\n"
    "    for (uint s = 0u; s < n; s++) if (((cw(16u + s) | cw(32u + s)) & 0x4000u) != 0u) hb = 128.0 / 255.0;\n"
    "  [[dont_unroll]] for (uint s = 0u; s < n; s++) {\n"
    "    uint ri = cw(8u + s), ro = cw(16u + s), ai = cw(24u + s), ao = cw(32u + s);\n"
    "    rC0 = col(pc.psc[(cnt & 0x1000u) != 0u ? s : 0u]);\n"
    "    rC1 = col(pc.psc[8u + ((cnt & 0x10000u) != 0u ? s : 0u)]);\n"
    /* the four inputs, then the three results (and the blue of two to alpha), each
     * by one place in the text */
    "    vec4 A, B, C, D;\n"
    "    [[dont_unroll]] for (uint j = 0u; j < 4u; j++) {\n"
    "      uint sh = 24u - 8u * j;\n"
    "      vec4 x = vec4(inr(ri >> sh, false), ina(ai >> sh, false));\n"
    "      if (j == 0u) A = x; else if (j == 1u) B = x; else if (j == 2u) C = x; else D = x;\n"
    "    }\n"
    "    bool mx = (cnt & 0x100u) != 0u ? rR0.a > 0.5 : (uint(rR0.a * 255.0) & 1u) == 1u;\n"
    "    vec4 ab = vec4((ro & 0x2000u) != 0u ? vec3(dot(A.rgb, B.rgb)) : A.rgb * B.rgb, A.a * B.a);\n"
    "    vec4 cd = vec4((ro & 0x1000u) != 0u ? vec3(dot(C.rgb, D.rgb)) : C.rgb * D.rgb, C.a * D.a);\n"
    "    vec4 ms = vec4((ro & 0x4000u) != 0u ? (mx ? cd.rgb : ab.rgb) : ab.rgb + cd.rgb,\n"
    "                   (ao & 0x4000u) != 0u ? (mx ? cd.a : ab.a) : ab.a + cd.a);\n"
    "    [[dont_unroll]] for (uint j = 0u; j < 5u; j++) {\n"
    "      uint d3 = 0u, d1 = 0u;\n"
    "      vec4 v = j == 0u ? ab : j == 1u ? cd : ms;\n"
    "      if (j < 3u) {\n"
    "        uint sh = j == 0u ? 4u : j == 1u ? 0u : 8u;\n"
    "        v = clamp(vec4(outm(ro, v.rgb), outm(ao, v.aaa).x), -1.0, 1.0);\n"
    "        if (j == 0u) ab.b = v.b; else if (j == 1u) cd.b = v.b;\n"
    "        d3 = ro >> sh; d1 = ao >> sh;\n"
    "      } else if (j == 3u) { v.a = ab.b; d1 = (ro & 0x80000u) != 0u ? ro >> 4 : 0u; }\n"
    "      else { v.a = cd.b; d1 = (ro & 0x40000u) != 0u ? ro : 0u; }\n"
    "      wr3(d3, v.rgb);\n"
    "      wr1(d1, v.a);\n"
    "    }\n"
    "  }\n"
    "  uint fa = cw(40u), fe = cw(41u);\n"
    "  vec4 outc;\n"
    "  if (fa == 0u && fe == 0u) {\n"
    "    vec3 b = (pf & 0x400u) != 0u ? rV1.rgb + rR0.rgb : rR0.rgb;\n"
    "    outc = vec4(mix(rFog.rgb, clamp(b, 0.0, 1.0), fogf), clamp(rR0.a, 0.0, 1.0));\n"
    "  } else {\n"
    "    rC0 = col(pc.psc[16]); rC1 = col(pc.psc[17]);\n"
    "    rVR = vec4(((fe & 0x40u) != 0u ? 1.0 - rV1.rgb : rV1.rgb) +\n"
    "               ((fe & 0x20u) != 0u ? 1.0 - rR0.rgb : rR0.rgb), 0.0);\n"
    "    if ((fe & 0x80u) != 0u) rVR = clamp(rVR, 0.0, 1.0);\n"
    "    vec3 A, B, C, E;\n"
    "    outc = vec4(0.0);\n"
    "    [[dont_unroll]] for (uint j = 0u; j < 6u; j++) {\n"      /* E F, then A B C D */
    "      vec3 x = clamp(inr(j < 2u ? fe >> (24u - 8u * j) : fa >> (40u - 8u * j), j >= 2u), 0.0, 1.0);\n"
    "      if (j == 0u) E = x; else if (j == 1u) rEF = vec4(E * x, 0.0);\n"
    "      else if (j == 2u) A = x; else if (j == 3u) B = x; else if (j == 4u) C = x; else outc.rgb = A * B + (1.0 - A) * C + x;\n"
    "    }\n"
    "    outc.a = clamp(ina(fe >> 8, true), 0.0, 1.0);\n"
    "  }\n"
    "  outc = clamp(outc, 0.0, 1.0);\n"
    "  if (((cmp >> 24) & 1u) != 0u) outc.rgb = clamp(nvrgb(outc.rgb), 0.0, 1.0);\n"
    /* the alpha test (psh.c k_cmp) */
    "  if ((pf & 1u) != 0u) {\n"
    "    uint af = (pf >> 1) & 7u;\n"
    "    float a = floor(outc.a * 255.0 + 0.5), r = floor(pc.alpha_ref * 255.0 + 0.5);\n"   /* bytes (psh.c) */
    "    bool ok = af == 1u ? a < r : af == 2u ? a == r : af == 3u ? a <= r : af == 4u ? a > r :\n"
    "              af == 5u ? a != r : af == 6u ? a >= r : af == 7u;\n"
    "    if (!ok) discard;\n"
    "  }\n"
    "  oColor = (pf & 0x200u) != 0u ? outc.bgra : outc;\n"
    "  uint dth = cw(53u);\n"
    "  if (dth != 0u) oColor.rgb = nvdither(oColor.rgb, vec3(1.0 / 31.0, dth == 1u ? 1.0 / 63.0 : 1.0 / 31.0, 1.0 / 31.0));\n"
    "%s"
    "}\n";

size_t hle_uber_fs_glsl(char *buf, size_t cap, unsigned set, unsigned depth, unsigned form)
{
    /* the depth as psh.c stores it: the rasterizer's, cut to a D24 buffer's steps
     * (1: HLE_PSH_ZCUT), or W-buffering's w (3); the others the rasterizer's here */
    const bool wb = depth == 3;
    Buf b = { buf, cap, 0, false };
    put(&b, "#version 450\n#define UB_FULL %u\n#define UB_PSPRITE %u\n#define NOFOG %s\n", form & 1u, form >> 1 & 1u,
        g_hle_glsl_fognan ? HLE_FOGNAN_PS_GLSL : "isnan(fogf)");
    put(&b, k_fs_head, hle_push_glsl(), set, (unsigned)(HLE_UBER_WORDS / 4), wb ? HLE_WBUF_IN_GLSL : "");
    put(&b, k_fs_main, wb ? HLE_WBUF_CALC_GLSL : "",
        wb ? HLE_WBUF_STORE_GLSL :
        depth == 1 ? "  { float zo = uintBitsToFloat(pc.psc[18]) + uintBitsToFloat(pc.psc[19]) *\n"
        "        max(abs(dFdx(gl_FragCoord.z)), abs(dFdy(gl_FragCoord.z))) * 16777215.0;\n"
        "    float zd = clamp(floor(gl_FragCoord.z * 16777215.0 + zo), 0.0, 16777215.0);\n"
        HLE_D24_STEP_GLSL("zd", "gl_FragDepth") "  }\n" : "");
    return b.overflow ? 0 : b.len;
}

unsigned hle_uber_fs_form(const HlePshKey *k)
{
    return (hle_uber_fs_full(k) ? 1u : 0u) | (k->point_sprite ? 2u : 0u);
}

bool hle_uber_fs_full(const HlePshKey *k)
{
    if (HLE_PSH_TSIGN(k)) {
        return true;
    }
    for (unsigned s = 0; s < 4; s++) {
        const unsigned m = (k->tex_modes >> (5 * s)) & 0x1F;
        if (m >= HLE_PST_BUMPENVMAP ||
            (((k->shadow >> s) & 1) && (m == HLE_PST_PROJECT2D || m == HLE_PST_PROJECT3D))) {
            return true;
        }
    }
    return false;
}

unsigned hle_uber_fs_depth(const HlePshKey *k)
{
    return k->wbuf ? 3u : (k->vol & HLE_PSH_ZCUT) ? 1u : 0u;
}

/* ---- what the interpreters draw ----------------------------------------------- */

bool hle_uber_vs_ok(const HleVshKey *k, const uint32_t *tokens, unsigned nslots)
{
    if (!tokens || !nslots || hle_ffhw_is(tokens, nslots) || (k->zclamp && g_hle_glsl_zclamp)) {
        return false;                   /* (the fixed function's key: not theirs) */
    }
    unsigned fin = 0;
    while (fin < nslots && fin < HLE_VSH_MAX_SLOTS && !(tokens[4 * fin + 3] & 1)) {
        fin++;
    }
    return fin < nslots && fin < HLE_VSH_MAX_SLOTS;
}

bool hle_uber_ps_ok(const HlePshKey *k)
{
    /* psh.c's text past this subset: the target's pixel, signed blending, debug
     * views */
    if (k->compare & ~0x1FFFFFFu) {     /* (bits 20-24: HLE_PSH_YUV, done here too) */
        return false;
    }
    /* (nor a cylinder wrap's coordinates: psh.c nvcyl, vk/draw.c cylwrap_text) */
    if (k->fbfetch || k->sblend || k->wbuf > 1 || k->debug || k->fog > 4 ||
        (k->alpha_test && k->alpha_func >= 8) || (k->input_tex & HLE_PSH_CYLWRAP)) {
        return false;
    }
    for (unsigned s = 0; s < 4; s++) {
        const unsigned m = (k->tex_modes >> (5 * s)) & 0x1F;
        /* (stage 0 fetches by its own coordinates alone; DOT_ST on stage 2 or 3,
         * as psh.c reads the dot before it) */
        if (m > HLE_PST_DOT_RFLCT_SPEC_CONST || (m >= HLE_PST_BUMPENVMAP && !s) ||
            (m == HLE_PST_DOT_ST && s < 2)) {
            return false;
        }
    }
    return true;
}
