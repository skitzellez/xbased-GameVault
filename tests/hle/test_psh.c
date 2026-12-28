#include "hw/xbox/hle/shader/psh.h"
#include "hw/xbox/hle/shader/ff.h"
#include "hle_test.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the render states a key is made of: the program's, then the YCbCr formats' */
#define REGS (HLE_RS_NV_YUV + 1)

static char buf[65536];

static void dump(const char *name)
{
    const char *dir = getenv("HLE_TEST_DUMP");
    if (dir) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s.frag", dir, name);
        FILE *f = fopen(path, "wb");
        if (f) {
            fputs(buf, f);
            fclose(f);
        }
    }
}

/* register-combiner encodings (XDK PS_* macros) */
#define IN4(a, b, c, d) (((uint32_t)(a) << 24) | ((b) << 16) | ((c) << 8) | (d))
#define R_ZERO 0x0
#define R_C0   0x1
#define R_FOG  0x3
#define R_V0   0x4
#define R_T0   0x8
#define R_T1   0x9
#define R_R0   0xC
#define R_R1   0xD
#define CH_A   0x10
#define INVERT 0x20
#define EXPAND 0x40

/* tex t0; mul r0, t0, v0 */
static void test_modulate(void)
{
    uint32_t rs[REGS] = { 0 };
    rs[HLE_PS_RGB_IN] = IN4(R_T0, R_V0, R_ZERO, R_ZERO);
    rs[HLE_PS_ALPHA_IN] = IN4(R_T0 | CH_A, R_V0 | CH_A, R_ZERO, R_ZERO);
    rs[HLE_PS_RGB_OUT] = R_R0 << 4;
    rs[HLE_PS_ALPHA_OUT] = R_R0 << 4;
    rs[HLE_PS_COUNT] = 1;
    rs[HLE_PS_TEXMODES] = 1;                            /* t0 PROJECT2D */
    rs[HLE_PS_RGB_IN + 5] = 0xDEADBEEF;                 /* past the count: ignored */
    HlePshKey k;
    hle_psh_key(rs, &k);
    HT_EQ_U32(k.rgb_in[5], 0);
    unsigned un = 99;
    size_t n = hle_psh_glsl(&k, buf, sizeof(buf), &un);
    HT_CHECK(n > 0 && n == strlen(buf));
    dump("psh_modulate");
    HT_EQ_INT(un, 0);
    HT_CHECK(strstr(buf, "vec4 t0 = samp(0u, nvproj(vTex0S).xy);") != NULL);
    HT_CHECK(strstr(buf, "vec3 nvproj(vec4 t)") != NULL);
    HT_CHECK(strstr(buf, "vec3 A = max(t0.rgb, 0.0);") != NULL);
    HT_CHECK(strstr(buf, "float Aa = max(t0.a, 0.0);") != NULL);
    HT_CHECK(strstr(buf, "vec3 ab = A * B") != NULL);
    HT_CHECK(strstr(buf, "r0.rgb = ab;") != NULL);
    HT_CHECK(strstr(buf, "r0.a = aab;") != NULL);
    /* no final combiner: D3D's own (fog over r0, alpha r0.a) */
    HT_CHECK(strstr(buf, "outc = vec4(mix(fogr.rgb, clamp(r0.rgb, 0.0, 1.0), fogf), "
                         "clamp(r0.a, 0.0, 1.0));") != NULL);
    HT_CHECK(strstr(buf, "r0 = vec4(0.0, 0.0, 0.0, t0.a)") != NULL);
    k.specular = 1;                                     /* SPECULARENABLE: v1 + r0 */
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    HT_CHECK(strstr(buf, "clamp(v1.rgb + r0.rgb, 0.0, 1.0), fogf)") != NULL);
    /* no descriptor indexing: every array sized, nothing nonuniform */
    HT_CHECK(hle_glsl_fixed_slots(buf, sizeof(buf)) == strlen(buf));
    HT_CHECK(strstr(buf, "nonuniform") == NULL && strstr(buf, "[]") == NULL);
    HT_CHECK(strstr(buf, "uniform textureCube uTexCube[4];") != NULL);
    HT_CHECK(strstr(buf, "uniform texture3D uTex3D[4];") != NULL);
    HT_CHECK(strstr(buf, "uTex2D[(ti)]") != NULL);
    dump("psh_fixed");
}

/* W-buffering (ff.h HLE_WBUF_CALC_GLSL): a pixel's depth is cut to the buffer's
 * steps, and what is nearer than the range's start is left out by the pixel,
 * after the program's own discards */
static void test_w_depth(void)
{
    uint32_t rs[REGS] = { 0 };
    rs[HLE_PS_RGB_IN] = IN4(R_T0, R_V0, R_ZERO, R_ZERO);
    rs[HLE_PS_RGB_OUT] = R_R0 << 4;
    rs[HLE_PS_COUNT] = 1;
    rs[HLE_PS_TEXMODES] = 1;
    HlePshKey k;
    hle_psh_key(rs, &k);
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    HT_CHECK(strstr(buf, "vW") == NULL && strstr(buf, "gl_FragDepth") == NULL);
    k.wbuf = 1;
    k.alpha_test = 1;
    k.alpha_func = 5;
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    dump("psh_wbuf");
    const char *cut = strstr(buf, "if (pc.mvp[2].y == 1.0) wRaw = floor(wRaw);"), *kill = strstr(buf, "discard");
    HT_CHECK(cut && kill && cut < kill);
    const char *front = kill ? strstr(kill + 1, "if (vW < pc.mvp[2].x) discard;") : NULL;
    HT_CHECK(front && strstr(front, "gl_FragDepth = wDepth;\n}\n"));
    /* EQUAL where two programs' depths are a step apart: the stored one read,
     * against the distance the pixel stage made */
    k.fbfetch = HLE_FB_ZEQ24;
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    dump("psh_wbuf_zeq");
    HT_CHECK(strstr(buf, "if (wBack < subpassLoad(uZ).r - 1.0 / 16777215.0) discard;") != NULL);
    HT_CHECK(strstr(buf, "gl_FragCoord.z") == NULL);
    k.fbfetch = HLE_FB_ZEQ16;
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    HT_CHECK(strstr(buf, "if (wBack < subpassLoad(uZ).r - 1.0 / 65535.0) discard;") != NULL);
    k.wbuf = 0;
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    HT_CHECK(strstr(buf, "if (gl_FragCoord.z < subpassLoad(uZ).r - 2.0 / 65535.0) discard;") != NULL);
}

/* fog through the final combiner: xfc fog.a, r0, fog.rgb, zero, zero, zero, r0.a;
 * alpha test GREATEREQUAL; linear fog */
static void test_final_fog(void)
{
    uint32_t rs[REGS] = { 0 };
    rs[HLE_PS_RGB_IN] = IN4(R_T0, R_ZERO | INVERT, R_ZERO, R_ZERO);   /* t0 * 1 */
    rs[HLE_PS_RGB_OUT] = R_R0 << 4;
    rs[HLE_PS_COUNT] = 1;
    rs[HLE_PS_TEXMODES] = 1;
    rs[HLE_PS_FINAL_ABCD] = IN4(R_FOG | CH_A, R_R0, R_FOG, R_ZERO);
    rs[HLE_PS_FINAL_EFG] = IN4(R_ZERO, R_ZERO, R_R0 | CH_A, 0x80);
    HlePshKey k;
    hle_psh_key(rs, &k);
    k.fog = 4;
    k.alpha_test = 1;
    k.alpha_func = 6;
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    dump("psh_fog");
    HT_CHECK(strstr(buf, "vec3 B = max(r0.rgb, 0.0)") == NULL ||
             strstr(buf, "(1.0 - clamp(vec4(0.0).rgb, 0.0, 1.0))") != NULL);
    HT_CHECK(strstr(buf, "vec3 A = clamp(max(fogr.aaa, 0.0), 0.0, 1.0);") != NULL);
    HT_CHECK(strstr(buf, "outc = vec4(A * B + (1.0 - A) * C + D, G);") != NULL);
    HT_CHECK(strstr(buf, "float G = clamp(max(r0.a, 0.0), 0.0, 1.0);") != NULL);
    HT_CHECK(strstr(buf, "v1r0 = clamp(v1r0, 0.0, 1.0);") != NULL);
    HT_CHECK(strstr(buf, "(pc.fog.y - vFog) / (pc.fog.y - pc.fog.x)") != NULL);
    HT_CHECK(strstr(buf, "a >= r") != NULL);
    k.fog_abs = 1;                      /* an _ABS fog mode the title pushed */
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    HT_CHECK(strstr(buf, "(pc.fog.y - abs(vFog)) / (pc.fog.y - pc.fog.x)") != NULL);
    k.fog_abs = 0;
    k.tex_modes = 2;                    /* PROJECT3D: (s, t, r) / q */
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    HT_CHECK(strstr(buf, "vec4 t0 = samp3(0u, nvproj(vTex0));") != NULL);
    k.tex_modes = 1;
    k.vol = 1;                          /* PROJECT2D on a volume: its first slice */
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    HT_CHECK(strstr(buf, "vec4 t0 = samp3(0u, vec3(nvproj(vTex0).xy, 0.0));") != NULL);
    k.vol = 0;
}

/* two stages: dot3 with expanded normals and MSB mux, unique C0, clip plane,
 * an unsupported (cube) mode, blue-to-alpha and output scaling */
static void test_dot_mux(void)
{
    uint32_t rs[REGS] = { 0 };
    rs[HLE_PS_TEXMODES] = 1 | (3u << 5) | (5u << 10);   /* t0 2D, t1 cube, t2 clip */
    rs[HLE_PS_COMPARE] = 0x5u << 8;                      /* t2: s >= 0, r >= 0 */
    rs[HLE_PS_RGB_IN] = IN4(R_T0 | EXPAND, R_V0 | EXPAND, R_C0, R_T1);
    rs[HLE_PS_RGB_OUT] = (R_R1 << 4) | R_R0 | (0x2000) | (0x80000) | (2u << 15);
    rs[HLE_PS_RGB_IN + 1] = IN4(R_R0, R_C0, R_R1, R_C0);
    rs[HLE_PS_RGB_OUT + 1] = (R_R0 << 8) | 0x4000;      /* r0 = mux */
    rs[HLE_PS_COUNT] = 2 | 0x100 | 0x1000;
    HlePshKey k;
    hle_psh_key(rs, &k);
    unsigned un = 0;
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), &un) > 0);
    dump("psh_dot");
    HT_EQ_U32(un, 0);
    HT_CHECK(strstr(buf, "vec4 t1 = sampc(1u, vTex1.xyz);") != NULL);
    HT_CHECK(strstr(buf, "vec3 ab = vec3(dot(A, B))") != NULL);
    HT_CHECK(strstr(buf, "(2.0 * max(t0.rgb, 0.0) - 1.0)") != NULL);
    HT_CHECK(strstr(buf, "r1.a = ab.b;") != NULL);
    HT_CHECK(strstr(buf, "ab = clamp((ab * 2.0), -1.0, 1.0);") != NULL);
    HT_CHECK(strstr(buf, "bool mx = r0.a > 0.5;") != NULL);
    HT_CHECK(strstr(buf, "vec3 ms = mx ? cd : ab;") != NULL);
    HT_CHECK(strstr(buf, "col(pc.psc[1])") != NULL);    /* stage 1's own C0 */
    HT_CHECK(strstr(buf, "if (vTex2.x >= 0.0) discard;") != NULL);
    HT_CHECK(strstr(buf, "if (vTex2.y < 0.0) discard;") != NULL);
}

/* Halo 2's scope mask: r0.a = 0.5 - t0.b (HALFBIAS_NEGATE), then a MUX on
 * its MSB picks black (CD) where t0.b is 0: the bias's 0.5 is 0x80 / 0xFF
 * in shaders that MUX on the MSB, 0.5 in the others */
static void test_mux_bias(void)
{
    uint32_t rs[REGS] = { 0 };
    rs[HLE_PS_TEXMODES] = 1;
    rs[HLE_PS_ALPHA_IN + 1] = IN4(R_C0 | CH_A, R_ZERO | INVERT, R_T0 | 0xA0, R_ZERO | INVERT);
    rs[HLE_PS_ALPHA_OUT + 1] = R_R0 << 8;               /* r0.a = C0.a + (0.5 - t0.b) */
    rs[HLE_PS_RGB_IN + 2] = IN4(R_C0, R_ZERO | INVERT, R_R0, R_ZERO | INVERT);
    rs[HLE_PS_RGB_OUT + 2] = (R_T1 << 8) | 0x4000;      /* t1 = mux(C0, r0) */
    rs[HLE_PS_COUNT] = 3 | 0x100;
    HlePshKey k;
    hle_psh_key(rs, &k);
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    dump("psh_mux_bias");
    HT_CHECK(strstr(buf, "float Ca = (-max(t0.b, 0.0) + (128.0 / 255.0));") != NULL);
    HT_CHECK(strstr(buf, "bool mx = r0.a > 0.5;") != NULL);
    HT_CHECK(strstr(buf, "vec3 ms = mx ? cd : ab;") != NULL);
    /* a MUX in the alpha portion only; the output BIAS takes the same 0x80 */
    rs[HLE_PS_RGB_OUT + 2] = R_T1 << 8;
    rs[HLE_PS_ALPHA_IN + 2] = IN4(R_C0 | CH_A, R_ZERO | INVERT, R_R0 | CH_A, R_ZERO | INVERT);
    rs[HLE_PS_ALPHA_OUT + 2] = (R_T1 << 8) | 0x4000;
    rs[HLE_PS_RGB_IN + 1] = IN4(R_T0 | 0x80, R_ZERO | INVERT, R_ZERO, R_ZERO);  /* HALFBIAS_NORMAL */
    rs[HLE_PS_RGB_OUT + 1] = (R_R1 << 4) | (3u << 15);  /* SHIFTLEFT_1_BIAS */
    hle_psh_key(rs, &k);
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    HT_CHECK(strstr(buf, "ams = mx ? acd : aab;") != NULL);
    HT_CHECK(strstr(buf, "vec3 A = (max(t0.rgb, 0.0) - (128.0 / 255.0));") != NULL);
    HT_CHECK(strstr(buf, "ab = clamp(((ab - (128.0 / 255.0)) * 2.0), -1.0, 1.0);") != NULL);
    rs[HLE_PS_RGB_IN + 1] = 0;
    rs[HLE_PS_RGB_OUT + 1] = 0;
    rs[HLE_PS_ALPHA_IN + 2] = 0;
    rs[HLE_PS_ALPHA_OUT + 2] = 0;
    rs[HLE_PS_RGB_OUT + 2] = (R_T1 << 8) | 0x4000;
    rs[HLE_PS_COUNT] = 3;                               /* MUX on the LSB */
    hle_psh_key(rs, &k);
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    HT_CHECK(strstr(buf, "float Ca = (-max(t0.b, 0.0) + 0.5);") != NULL);
    rs[HLE_PS_COUNT] = 3 | 0x100;
    rs[HLE_PS_RGB_OUT + 2] = R_T1 << 8;                 /* no MUX: sum */
    rs[HLE_PS_ALPHA_OUT + 1] = (R_R0 << 8) | (1u << 15);   /* BIAS */
    hle_psh_key(rs, &k);
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    HT_CHECK(strstr(buf, "float Ca = (-max(t0.b, 0.0) + 0.5);") != NULL);
    HT_CHECK(strstr(buf, "ams = clamp((ams - 0.5), -1.0, 1.0);") != NULL);
}

/* PGR2's car paint: t0 normal map, t1/t2 DOTPRODUCT, t3 DOT_RFLCT_SPEC */
static void test_reflect(void)
{
    uint32_t rs[REGS] = { 0 };
    rs[HLE_PS_TEXMODES] = 0x64621;
    rs[HLE_PS_DOTMAP] = 0x111;                          /* MINUS1_TO_1_D3D */
    rs[HLE_PS_RGB_IN] = IN4(R_T0, R_V0, R_ZERO, R_ZERO);
    rs[HLE_PS_RGB_OUT] = R_R0 << 4;
    rs[HLE_PS_COUNT] = 1;
    HlePshKey k;
    hle_psh_key(rs, &k);
    unsigned un = 99;
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), &un) > 0);
    dump("psh_reflect");
    HT_EQ_U32(un, 0);
    HT_CHECK(strstr(buf, "dot1 = dot(vTex1.xyz, dmap(1u, t0));") != NULL);
    HT_CHECK(strstr(buf, "dot2 = dot(vTex2.xyz, dmap(1u, t0));") != NULL);
    HT_CHECK(strstr(buf, "dot3 = dot(vTex3.xyz, dmap(1u, t0));") != NULL);
    HT_CHECK(strstr(buf, "e = vec3(vTex1.w, vTex2.w, vTex3.w)") != NULL);
    HT_CHECK(strstr(buf, "t3 = sampc(3u,") != NULL);
}

/* NGB's shadow receivers: t0 a D24 shadow buffer (PROJECT3D, SHADOWFUNC
 * GREATEREQUAL). The coordinates go through NV2A's projection, so a
 * receiver with oT0 = 0 compares r = 0 (lit) instead of NaN weights. An r
 * at the top word compares as just under it, a float buffer's as it is
 * (#786); one past the top's rounding as the top word itself. */
static void test_shadow_project(void)
{
    uint32_t rs[REGS] = { 0 };
    rs[HLE_PS_RGB_IN] = IN4(R_T0, R_C0, R_ZERO, R_ZERO);
    rs[HLE_PS_RGB_OUT] = R_R0 << 4;
    rs[HLE_PS_COUNT] = 1;
    rs[HLE_PS_TEXMODES] = 2;                            /* t0 PROJECT3D */
    HlePshKey k;
    hle_psh_key(rs, &k);
    k.shadow = 1 | (6u << 4);
    k.shadow_fmt = 1;
    size_t n = hle_psh_glsl(&k, buf, sizeof(buf), NULL);
    HT_CHECK(n > 0 && n == strlen(buf));
    dump("psh_shadow");
    HT_CHECK(strstr(buf, "vec3 pq = nvproj(vTex0);") != NULL);
    HT_CHECK(strstr(buf, "float m = 16777215.0, r = clamp(pq.z, 0.0, m);") != NULL);
    HT_CHECK(strstr(buf, "bool hi = r >= m && pq.z < m * 1.000003814697265625;") != NULL);
    HT_CHECK(strstr(buf, "greaterThanEqual(hi ? d - m : d, vec4(hi ? -0.5 : r))") != NULL);
    HT_CHECK(strstr(buf, "/ vTex0.w") == NULL);
    k.shadow_fmt = 3;
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
    HT_CHECK(strstr(buf, "greaterThanEqual(d, vec4(r))") != NULL);
    HT_CHECK(strstr(buf, "bool hi") == NULL);
}

/* Otogi's title ripple (modes 0x004c1): t0 the bump map, t1 BUMPENVMAP of
 * the copied scene, t2 2D; then t2 BUMPENVMAP_LUM reading t1 (PSInputTexture) */
static void test_bumpenv(void)
{
    uint32_t rs[REGS] = { 0 };
    rs[HLE_PS_RGB_IN] = IN4(R_T1, R_ZERO | INVERT, R_ZERO, R_ZERO);
    rs[HLE_PS_RGB_OUT] = R_R0 << 4;
    rs[HLE_PS_COUNT] = 1;
    rs[HLE_PS_TEXMODES] = 0x004c1;
    HlePshKey k;
    hle_psh_key(rs, &k);
    unsigned un = 99;
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), &un) > 0);
    dump("psh_bumpenv");
    HT_EQ_U32(un, 0);
    HT_CHECK(strstr(buf, "uvec4 bump;") != NULL);
    HT_CHECK(strstr(buf, "vec2 d = mat2(unpackHalf2x16(pc.bump.x), unpackHalf2x16(pc.bump.y)) * "
                         "sgn8(t0.bg);") != NULL);
    HT_CHECK(strstr(buf, "t1 = samp(1u, vTex1.xy + d);") != NULL);      /* (s, t) not divided by q (4ce115b94e) */
    HT_CHECK(strstr(buf, "vec4 t2 = samp(2u, nvproj(vTex2S).xy);") != NULL);
    k.vol = 2;                          /* t1 a volume: r passes through */
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), &un) > 0);
    HT_CHECK(strstr(buf, "t1 = samp3(1u, vec3(vTex1.xy + d, vTex1.z));") != NULL);
    rs[HLE_PS_TEXMODES] = 1 | (1u << 5) | (7u << 10);
    rs[HLE_PS_INPUTTEX] = 1u << 16;                     /* t2 reads t1 */
    hle_psh_key(rs, &k);
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), &un) > 0);
    HT_EQ_U32(un, 0);
    HT_CHECK(strstr(buf, "sgn8(t1.bg);") != NULL);
    HT_CHECK(strstr(buf, "t2.rgb *= clamp(l.x * t1.r + l.y, 0.0, 1.0);") != NULL);
}

/* The colour key: a stage's fetched texel equal to SET_COLOR_KEY_COLOR, by the stage's mode */
static void test_color_key(void)
{
    uint32_t rs[REGS] = { 0 };
    rs[HLE_PS_RGB_IN] = IN4(R_T0, R_V0, R_ZERO, R_ZERO);
    rs[HLE_PS_ALPHA_IN] = IN4(R_T0 | CH_A, R_V0 | CH_A, R_ZERO, R_ZERO);
    rs[HLE_PS_RGB_OUT] = R_R0 << 4;
    rs[HLE_PS_ALPHA_OUT] = R_R0 << 4;
    rs[HLE_PS_COUNT] = 1;
    /* t0 PROJECT2D, t1 CUBEMAP, t2 PASSTHRU, t3 PROJECT2D */
    rs[HLE_PS_TEXMODES] = 1 | 3 << 5 | 4 << 10 | 1 << 15;
    HlePshKey k;
    hle_psh_key(rs, &k);
    unsigned un = 99;
    size_t n = hle_psh_glsl(&k, buf, sizeof(buf), &un);
    HT_CHECK(n > 0);
    HT_CHECK(strstr(buf, "ckey") == NULL);              /* no key: the text as it was */
    /* stage 0 discards on magenta, alpha compared; stage 1 loses its alpha on a key whose alpha
     * is not compared; stage 2's mode fetches nothing: no test; stage 3 goes to (0, 0, 0, 0) */
    k.tex_modes |= HLE_PSH_CKEY_BITS(0, 3, false) | HLE_PSH_CKEY_BITS(1, 1, true) |
                   HLE_PSH_CKEY_BITS(2, 3, false) | HLE_PSH_CKEY_BITS(3, 2, false);
    k.ckey[0] = 0xFFFF00FFu;
    k.ckey[1] = 0x00102030u;
    k.ckey[2] = 0xFF000000u;
    k.ckey[3] = 0x00000000u;
    HT_EQ_U32(HLE_PSH_CKEY(&k, 0), 3);
    HT_EQ_U32(HLE_PSH_CKEY(&k, 1), 1);
    HT_EQ_U32(HLE_PSH_CKEY_NOALPHA(&k, 1), 1);
    HT_EQ_U32(HLE_PSH_CKEY_NOALPHA(&k, 0), 0);
    HT_EQ_U32((k.tex_modes >> 5) & 0x1F, 3);            /* the modes untouched */
    n = hle_psh_glsl(&k, buf, sizeof(buf), &un);
    HT_CHECK(n > 0 && n == strlen(buf));
    dump("psh_color_key");
    HT_EQ_INT(un, 0);
    HT_CHECK(strstr(buf, "bool ckey(vec4 t, uint key, uint mask)") != NULL);
    HT_CHECK(strstr(buf, "uvec4 c = uvec4(clamp(t, 0.0, 1.0) * 255.0 + 0.5);") != NULL);
    HT_CHECK(strstr(buf, "if (ckey(t0, 0xffff00ffu, 0xffffffffu)) { discard; }") != NULL);
    HT_CHECK(strstr(buf, "if (ckey(t1, 0x00102030u, 0x00ffffffu)) { t1.a = 0.0; }") != NULL);
    HT_CHECK(strstr(buf, "ckey(t2,") == NULL);
    HT_CHECK(strstr(buf, "if (ckey(t3, 0x00000000u, 0xffffffffu)) { t3 = vec4(0.0); }") != NULL);
    /* the test follows the fetch and comes before the combiners read the texel */
    const char *fetch = strstr(buf, "vec4 t0 = samp(0u, nvproj(vTex0S).xy);");
    const char *test = strstr(buf, "if (ckey(t0,");
    const char *comb = strstr(buf, "/* combiner stage 0 */");
    HT_CHECK(fetch && test && comb && fetch < test && test < comb);
}

/* A texture of another kind than its stage's mode fetches: a 2D one under the cube modes and
 * DOT_STR_3D, a cube under PROJECT2D */
static void test_texture_kind(void)
{
    uint32_t rs[REGS] = { 0 };
    rs[HLE_PS_RGB_IN] = IN4(R_T0, R_V0, R_ZERO, R_ZERO);
    rs[HLE_PS_RGB_OUT] = R_R0 << 4;
    rs[HLE_PS_COUNT] = 1;
    /* t0 PROJECT2D, t1 CUBEMAP */
    rs[HLE_PS_TEXMODES] = HLE_PST_PROJECT2D | HLE_PST_CUBEMAP << 5;
    HlePshKey k;
    hle_psh_key(rs, &k);
    unsigned un = 99;
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), &un) > 0);
    HT_CHECK(strstr(buf, "cube2d") == NULL && strstr(buf, "samp2(") == NULL);  /* as it was */
    HT_CHECK(strstr(buf, "vec4 t0 = samp(0u, nvproj(vTex0S).xy);") != NULL);
    HT_CHECK(strstr(buf, "vec4 t1 = sampc(1u, vTex1.xyz);") != NULL);
    k.compare |= HLE_PSH_TKIND_BIT(0) | HLE_PSH_TKIND_BIT(1);
    HT_EQ_U32(HLE_PSH_TKIND(&k, 0), 1);
    HT_EQ_U32(HLE_PSH_TKIND(&k, 2), 0);
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), &un) > 0);
    dump("psh_kind_cube");
    HT_EQ_INT(un, 0);
    /* a cube under PROJECT2D: along (1, t, -s) */
    HT_CHECK(strstr(buf, "t0 = sampc(0u, normalize(vec3(1.0, p.y, -p.x)));") != NULL);
    /* a 2D texture under CUBEMAP: the minor coordinates over the major one */
    HT_CHECK(strstr(buf, "vec2 cube2d(vec3 d)") != NULL);
    HT_CHECK(strstr(buf, "vec4 t1 = samp2(1u, cube2d(vTex1.xyz));") != NULL);

    /* the dot-product modes: t1 DOTPRODUCT, t2 DOT_RFLCT_DIFF, t3 DOT_RFLCT_SPEC, 2D textures */
    rs[HLE_PS_TEXMODES] = HLE_PST_PROJECT2D | HLE_PST_DOTPRODUCT << 5 | HLE_PST_DOT_RFLCT_DIFF << 10 |
                          HLE_PST_DOT_RFLCT_SPEC << 15;
    hle_psh_key(rs, &k);
    k.compare |= HLE_PSH_TKIND_BIT(2) | HLE_PSH_TKIND_BIT(3);
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), &un) > 0);
    dump("psh_kind_reflect");
    HT_CHECK(strstr(buf, "vec4 t2 = samp2(2u, cube2d(vec3(dot1, dot2, dot3)));") != NULL);
    HT_CHECK(strstr(buf, "t3 = samp2(3u, cube2d(rv));") != NULL);
    HT_CHECK(strstr(buf, "sampc(2u") == NULL && strstr(buf, "sampc(3u") == NULL);

    /* t3 DOT_STR_3D and DOT_STR_CUBE with a 2D texture */
    rs[HLE_PS_TEXMODES] = HLE_PST_PROJECT2D | HLE_PST_DOTPRODUCT << 5 | HLE_PST_DOTPRODUCT << 10 |
                          HLE_PST_DOT_STR_3D << 15;
    hle_psh_key(rs, &k);
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), &un) > 0);
    HT_CHECK(strstr(buf, "vec4 t3 = samp3(3u, vec3(dot1, dot2, dot3));") != NULL);
    k.compare |= HLE_PSH_TKIND_BIT(3);
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), &un) > 0);
    dump("psh_kind_str3d");
    HT_CHECK(strstr(buf, "vec4 t3 = samp(3u, vec2(dot1, dot2));") != NULL);     /* a linear one's in texels */
    rs[HLE_PS_TEXMODES] = HLE_PST_PROJECT2D | HLE_PST_DOTPRODUCT << 5 | HLE_PST_DOTPRODUCT << 10 |
                          HLE_PST_DOT_STR_CUBE << 15;
    hle_psh_key(rs, &k);
    k.compare |= HLE_PSH_TKIND_BIT(3);
    HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), &un) > 0);
    dump("psh_kind_strcube");
    HT_CHECK(strstr(buf, "vec4 t3 = samp2(3u, cube2d(vec3(dot1, dot2, dot3)));") != NULL);
    /* the comparison bits of a clip-plane stage are not the kind's: the kind above them */
    HT_EQ_U32(k.compare & 0xFFFF, 0);
}

/* where s is in the text from "from" on; NULL if not there */
static const char *at(const char *from, const char *s)
{
    return from ? strstr(from, s) : NULL;
}

/* the text each key's extras put in the preamble, each in its own place:
 * the rect helpers before samp() and their test inside it, HILO_1's inside
 * dmap(), YCbCr's before main(). One argument without its place moved all
 * those after it: the helpers inside samp(), a shader that didn't compile
 * and drew through the interpreters (Splinter Cell Pandora Tomorrow's night
 * vision, a few frames a second on a phone). */
static void test_preamble_slots(void)
{
    uint32_t rs[REGS] = { 0 };
    rs[HLE_PS_RGB_IN] = IN4(R_T0, R_V0, R_ZERO, R_ZERO);
    rs[HLE_PS_ALPHA_IN] = IN4(R_T0 | CH_A, R_V0 | CH_A, R_ZERO, R_ZERO);
    rs[HLE_PS_RGB_OUT] = R_R0 << 4;
    rs[HLE_PS_ALPHA_OUT] = R_R0 << 4;
    rs[HLE_PS_COUNT] = 1;
    rs[HLE_PS_TEXMODES] = 1;
    static const unsigned k_vol[2] = { HLE_PSH_RECT, HLE_PSH_RECT4 };
    for (unsigned yuv = 0; yuv < 2; yuv++) {
        for (unsigned i = 0; i < 2; i++) {
            HlePshKey k;
            hle_psh_key(rs, &k);
            k.vol |= k_vol[i];
            k.dot_map = 4u << 4;                    /* stage 1 HILO_1 */
            if (yuv) {
                k.compare |= 0x11u << 20;           /* stage 0 and the output in YCbCr */
            }
            HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
            dump(yuv ? "psh_slots_yuv" : "psh_slots");
            const char *samp = strstr(buf, "vec4 samp1(uint s, vec2 uv) {"), *samp3 = at(samp, "vec4 samp3(");
            const char *dmap = at(samp3, "vec3 dmap(uint m, vec4 c) {"), *sgn8 = at(dmap, "vec2 sgn8(");
            const char *mn = at(sgn8, "void main() {");
            HT_CHECK(samp && samp3 && dmap && sgn8 && mn);
            const char *helper = strstr(buf, "float nvaxis(");
            HT_CHECK(helper && helper < samp);
            const char *test = at(samp, i ? "uv = nvrectr(uv, r," : "uv = nvrect(uv,");
            HT_CHECK(test && test < samp3);
            const char *hilo = at(dmap, "if (m == 4u) { uvec4 i");
            HT_CHECK(hilo && hilo < sgn8);
            const char *ycc = strstr(buf, "vec3 nvycc(");
            HT_CHECK(yuv ? ycc && ycc > sgn8 && ycc < mn : ycc == NULL);
        }
    }
}

/* a 2D draw at a resolution scale: its program apart (pix), run at the
 * pixel's places and mixed (ff.h mix2d): no pixel left out in the program
 * itself, main the text's last function (vk/draw.c dither_text) */
static void test_two_d(void)
{
    uint32_t rs[REGS] = { 0 };
    rs[HLE_PS_RGB_IN] = IN4(R_T0, R_V0, R_ZERO, R_ZERO);
    rs[HLE_PS_ALPHA_IN] = IN4(R_T0 | CH_A, R_V0 | CH_A, R_ZERO, R_ZERO);
    rs[HLE_PS_RGB_OUT] = R_R0 << 4;
    rs[HLE_PS_ALPHA_OUT] = R_R0 << 4;
    rs[HLE_PS_COUNT] = 1;
    static const char *const k_n[] = { "psh_2d", "psh_2d_fade", "psh_2d_dither", "psh_2d_signed", "psh_2d_two",
                                       "psh_2d_lodbias" };
    for (unsigned i = 0; i < 6; i++) {
        rs[HLE_PS_TEXMODES] = 1 | (i < 4 ? HLE_PST_BUMPENVMAP : HLE_PST_PROJECT2D) << 5;
        HlePshKey k;
        hle_psh_key(rs, &k);
        k.two_d = 1 | hle_psh_2d_mix(0x302, 0x303, 0x8006);
        HT_EQ_U32(k.two_d, 1 | HLE_2D_MIX(1, 1));
        k.alpha_test = 1;
        k.alpha_func = 5;
        k.alpha_kill = 3;
        k.tex_modes |= HLE_PSH_CKEY_BITS(0, 3, 0);
        k.sblend = i == 1 ? 6 : 0;
        k.dither = i == 2;
        k.wbuf = i == 3;
        k.dot_map |= i == 3 ? 1u << 16 : 0;             /* stage 0 with a signed channel */
        g_hle_glsl_lodb = i == 5;                       /* (a device without a sampler's bias: ff_gen.c) */
        HT_CHECK(hle_psh_glsl(&k, buf, sizeof(buf), NULL) > 0);
        g_hle_glsl_lodb = false;
        HT_CHECK(i != 5 || (hle_glsl_fixed_slots(buf, sizeof(buf)) && hle_glsl_lod_bias(buf, sizeof(buf))));
        HT_CHECK(!!strstr(buf, "gL[s] + lodb(si))") == (i == 5));
        HT_CHECK(!!strstr(buf, "gS[s] = read2d(s, i)") == (i >= 4));
        dump(k_n[i]);
        const char *pix = strstr(buf, "vec4 pix(uint pl, "), *mn = at(pix, "void main() {");
        HT_CHECK(pix && mn && at(pix, "samp2d(0u, pl)"));
        const char *kill = strstr(buf, "discard");
        HT_CHECK(kill && kill > mn && at(mn, "mix2d(11u, outc, c1, c2, c3, x);"));
        HT_CHECK(at(kill, "vec4 ") == NULL || k.sblend || k.dither);
        /* a place past the quad's sides keeps no pixel of its own (#384) */
        HT_CHECK(strstr(buf, "x.x = x.x && (x.y || gO.x) && (x.z || gO.y) && (x.w || gO.x || gO.y);"));
    }
}

/* the colour hle_psh_2d_mix names leaves any target as it is, by the blend
 * it is of; and the console's pixels mixed as mix2d does, then blended, are
 * those pixels blended, then mixed */
static float factor(uint32_t f, const float s[4], const float d[4], unsigned c)
{
    switch (f) {
    case 0:     return 0.0f;
    case 1:     return 1.0f;
    case 0x300: return s[c];
    case 0x301: return 1.0f - s[c];
    case 0x302: return s[3];
    case 0x303: return 1.0f - s[3];
    case 0x304: return d[3];
    case 0x305: return 1.0f - d[3];
    case 0x306: return d[c];
    case 0x307: return 1.0f - d[c];
    default:    return 0.3f;                            /* the constant */
    }
}

static float blend(uint32_t sf, uint32_t df, uint32_t op, const float s[4], const float d[4], unsigned c)
{
    const float a = s[c] * factor(sf, s, d, c), b = d[c] * factor(df, s, d, c);
    return op == 0x8006 ? a + b : op == 0x800B ? b - a : a - b;
}

static void test_2d_mix(void)
{
    static const uint32_t k_f[] = { 0, 1, 0x300, 0x301, 0x302, 0x303, 0x304, 0x305, 0x306, 0x307, 0x8001 };
    static const uint32_t k_op[] = { 0x8006, 0x800A, 0x800B };
    static const float k_nul[8][4] = { { 0 }, { .7f, .2f, .4f, 0 }, { 0, 0, 0, .6f }, { 0, 0, 0, 0 }, { .7f, .2f, .4f, 1 },
                                       { 0, 0, 0, 1 }, { 1, 1, 1, .6f }, { .5f, .5f, .5f, .6f } };
    static const float d[4] = { .8f, .35f, .1f, .45f }, w[4] = { .1f, .2f, .3f, .4f };
    static const float c[4][4] = { { .9f, .1f, .5f, 1 }, { .2f, .6f, .4f, .25f }, { 0, 0, 0, 0 }, { 1, .3f, .7f, .8f } };
    unsigned named = 0;
    for (unsigned i = 0; i < sizeof(k_f) / sizeof(k_f[0]); i++) {
        for (unsigned j = 0; j < sizeof(k_f) / sizeof(k_f[0]); j++) {
            for (unsigned o = 0; o < 3; o++) {
                const uint32_t sf = k_f[i], df = k_f[j], op = k_op[o];
                const unsigned m = hle_psh_2d_mix(sf, df, op), weight = (m >> 1) & 3, nul = (m >> 3) & 7;
                HT_CHECK(!(m & 1));
                if (nul) {
                    named++;
                    for (unsigned ch = 0; ch < 3; ch++) {
                        HT_CHECK(fabsf(blend(sf, df, op, k_nul[nul], d, ch) - d[ch]) < 1e-5f);
                    }
                }
                if (sf == 0x300 || sf == 0x301 || df == 0x300 || df == 0x301) {
                    continue;                           /* (by the colour itself: near enough) */
                }
                float q[4], t = 0.0f, mix[4] = { 0 };
                for (unsigned p = 0; p < 4; p++) {
                    q[p] = w[p] * (weight == 1 ? c[p][3] : weight == 2 ? 1.0f - c[p][3] : 1.0f);
                    t += q[p];
                    mix[3] += w[p] * c[p][3];
                }
                for (unsigned ch = 0; ch < 3; ch++) {
                    float want = 0.0f;
                    for (unsigned p = 0; p < 4; p++) {
                        mix[ch] += q[p] / t * c[p][ch];
                        want += w[p] * blend(sf, df, op, c[p], d, ch);
                    }
                    HT_CHECK(fabsf(blend(sf, df, op, mix, d, ch) - want) < 1e-5f);
                }
            }
        }
    }
    HT_EQ_INT(named, 92);
}

/* The stages a program draws by: whatever register their texels go through */
static void test_tex_used(void)
{
    /* Midtown Madness 3's copy of its frame: t0 alone, three more stages on */
    HlePshKey k = { .count = 1, .tex_modes = 0x8421, .rgb_in = { 0x08200000 }, .rgb_out = { 0xC00 },
                    .alpha_in = { 0x14200000 }, .alpha_out = { 0xC00 }, .final_abcd = 0x0C, .final_efg = 0x1C80 };
    HT_EQ_INT(hle_psh_tex_used(&k), 1);
    k.rgb_in[0] = 0x04200000;                           /* v0's colour, and its alpha for r0's */
    HT_EQ_INT(hle_psh_tex_used(&k), 0);
    k.alpha_out[0] = 0;                                 /* r0's alpha is t0's until written */
    HT_EQ_INT(hle_psh_tex_used(&k), 1);
    k.alpha_out[0] = 0xC00;
    k.alpha_in[0] = 0x14200B20;                         /* t3's blue; t2's alpha by the final one */
    k.final_abcd = 0x1A0C;
    HT_EQ_INT(hle_psh_tex_used(&k), 4 | 8);
    k.rgb_out[0] |= 0x4000;                             /* the mux reads r0's alpha */
    HT_EQ_INT(hle_psh_tex_used(&k), 1 | 4 | 8);
    /* t1 written by the first combiner (its colour, its alpha from CD's blue),
     * then read by the second; E * F and v1 + r0 of the final one */
    k = (HlePshKey){ .count = 2, .tex_modes = 0x8421, .rgb_in = { 0x04200000, 0x09191909 },
                     .rgb_out = { 0x40099, 0xC00 }, .alpha_out = { 0xC00, 0xC00 }, .final_abcd = 0x0E0F0000,
                     .final_efg = 0x0A1B1C00 };
    HT_EQ_INT(hle_psh_tex_used(&k), 4 | 8);
    k.rgb_out[0] = 0xC90;
    HT_EQ_INT(hle_psh_tex_used(&k), 2 | 4 | 8);
    /* no combiner, no final one: r0, black with t0's alpha */
    k = (HlePshKey){ .tex_modes = 0x8421 };
    HT_EQ_INT(hle_psh_tex_used(&k), 1);
    /* a kill, a clip plane, a key; a stage that reads another's texel */
    k.alpha_kill = 2;
    k.tex_modes = 0x8021 | HLE_PST_CLIPPLANE << 10;
    HT_EQ_INT(hle_psh_tex_used(&k), 1 | 2 | 4);
    k.tex_modes |= 1u << 26;
    HT_EQ_INT(hle_psh_tex_used(&k), 15);
    k = (HlePshKey){ .tex_modes = HLE_PST_PROJECT2D | HLE_PST_BUMPENVMAP << 5 };
    HT_EQ_INT(hle_psh_tex_used(&k), 15);
}

static void test_overflow(void)
{
    uint32_t rs[REGS] = { 0 };
    rs[HLE_PS_COUNT] = 8;
    HlePshKey k;
    hle_psh_key(rs, &k);
    HT_CHECK(hle_psh_glsl(&k, buf, 1024, NULL) == 0);
}

int main(void)
{
    HT_RUN(test_modulate);
    HT_RUN(test_w_depth);
    HT_RUN(test_final_fog);
    HT_RUN(test_dot_mux);
    HT_RUN(test_mux_bias);
    HT_RUN(test_reflect);
    HT_RUN(test_shadow_project);
    HT_RUN(test_bumpenv);
    HT_RUN(test_color_key);
    HT_RUN(test_texture_kind);
    HT_RUN(test_preamble_slots);
    HT_RUN(test_two_d);
    HT_RUN(test_2d_mix);
    HT_RUN(test_tex_used);
    HT_RUN(test_overflow);
    HT_DONE();
}
