/*
 * xbased HLE GPU — the texts' last touches for a device's limits, and the
 * pixel stage of a draw without combiners (pure): see ff.h.
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hw/xbox/hle/shader/ff.h"

typedef struct Buf {
    char *p;
    size_t cap, len;
    bool overflow;
} Buf;

static __attribute__((format(printf, 2, 3))) void put(Buf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b->p + b->len, b->len < b->cap ? b->cap - b->len : 0, fmt, ap);
    va_end(ap);
    if (n < 0 || b->len + (size_t)n >= b->cap) {
        b->overflow = true;
        b->len = b->cap;
        return;
    }
    b->len += (size_t)n;
}

bool g_hle_push_ssbo;                   /* ff.h */
bool g_hle_glsl_zw;                     /* ff.h */
bool g_hle_glsl_zclamp;                 /* ff.h */
bool g_hle_glsl_fixed;                  /* ff.h */
bool g_hle_glsl_lodb;                   /* ff.h */
bool g_hle_glsl_fognan;                 /* ff.h */

size_t hle_glsl_fixed_slots(char *src, size_t cap)
{
    _Static_assert(HLE_FF_STAGES == 4, "the sizes below");
    static const struct { const char *from, *to; } k_rw[] = {
        { "#extension GL_EXT_nonuniform_qualifier : require\n", "" },
        { "nonuniformEXT(", "(" },
        { "uTex2D[];", "uTex2D[4];" }, { "uTexCube[];", "uTexCube[4];" },
        { "uTex3D[];", "uTex3D[4];" }, { "uSmp[];", "uSmp[5];" },
    };
    const size_t nrw = sizeof(k_rw) / sizeof(k_rw[0]);
    size_t n = strlen(src), o = 0;
    char *out = malloc(cap);
    if (!out) {
        return 0;
    }
    for (size_t i = 0; i < n;) {
        size_t j = 0;
        while (j < nrw && strncmp(src + i, k_rw[j].from, strlen(k_rw[j].from))) {
            j++;
        }
        const char *rep = j < nrw ? k_rw[j].to : src + i;
        size_t len = j < nrw ? strlen(k_rw[j].to) : 1;
        if (o + len >= cap) {
            free(out);
            return 0;
        }
        memcpy(out + o, rep, len);
        o += len;
        i += j < nrw ? strlen(k_rw[j].from) : 1;
    }
    out[o] = 0;
    memcpy(src, out, o + 1);
    free(out);
    return o;
}

/* The ')' or ']' that closes what opens at s[0]; NULL if none */
static const char *closing(const char *s)
{
    int d = 0;
    for (; *s; s++) {
        d += *s == '(' || *s == '[' ? 1 : *s == ')' || *s == ']' ? -1 : 0;
        if (!d) {
            return s;
        }
    }
    return NULL;
}

/* Text s of n bytes with its texture reads rewritten; false if one is not
 * of the generators' forms */
static bool lodb_text(Buf *b, const char *s, size_t n)
{
    static const char k_smp[] = "uSmp[", k_tex[] = "texture(sampler", k_lod[] = "textureQueryLod(";
    for (const char *e = s + n; s < e;) {
        const bool smp = !strncmp(s, k_smp, sizeof(k_smp) - 1) && strncmp(s, "uSmp[0]", 7);
        const bool tex = !strncmp(s, k_tex, sizeof(k_tex) - 1), lod = !strncmp(s, k_lod, sizeof(k_lod) - 1);
        if (!smp && !tex && !lod) {
            size_t run = 1 + strcspn(s + 1, "ut");
            run = run < (size_t)(e - s) ? run : (size_t)(e - s);
            put(b, "%.*s", (int)run, s);
            s += run;
            continue;
        }
        const char *o = strpbrk(s, "[("), *c = closing(o);
        if (!c || c >= e) {
            return false;
        }
        if (smp) {
            if (c == o + 1 || (o[1] >= '0' && o[1] <= '9')) {       /* its declaration */
                put(b, "%.*s", (int)(c + 1 - s), s);
            } else {
                put(b, "uSmp[(%.*s) & 7u]", (int)(c - o - 1), o + 1);
            }
            s = c + 1;
            continue;
        }
        const char *i = strstr(o, k_smp), *ie = i && i < c ? closing(i + 4) : NULL;
        if (!ie || (lod && strncmp(c + 1, ".x", 2))) {
            return false;
        }
        put(b, "%s%.*s", lod ? "max(" : "", (int)(o + 1 - s), s);
        if (!lodb_text(b, o + 1, (size_t)(c - o - 1))) {
            return false;
        }
        put(b, lod ? ").y + lodb(%.*s), 0.0)" : ", lodb(%.*s))", (int)(ie - i - 5), i + 5);
        s = c + (lod ? 3 : 1);
    }
    return true;
}

size_t hle_glsl_lod_bias(char *src, size_t cap)
{
    _Static_assert(HLE_FF_STAGES < 1 << HLE_LODB_SHIFT, "the draw set's samplers under the bias");
    static const char k_decl[] = "uniform sampler uSmp[5];\n";
    const char *d = strstr(src, k_decl);
    if (!d) {
        return strlen(src);             /* no textures */
    }
    d += sizeof(k_decl) - 1;
    char *out = malloc(cap);
    if (!out) {
        return 0;
    }
    Buf b = { out, cap, 0, false };
    put(&b, "%.*sfloat lodb(uint si) { return float(int(si << 20) >> %u) / 16.0; }\n", (int)(d - src), src,
        20 + HLE_LODB_SHIFT);
    const bool ok = lodb_text(&b, d, strlen(d)) && !b.overflow;
    if (ok) {
        memcpy(src, out, b.len + 1);
    }
    free(out);
    return ok ? b.len : 0;
}

/* ---- pixel side -------------------------------------------------------------- */

static const char *k_cmp[8] = {
    "false", "a < r", "a == r", "a <= r", "a > r", "a != r", "a >= r", "true",
};

size_t hle_ff_ps_glsl(const HleFfPsKey *k, char *buf, size_t cap)
{
    Buf b = { buf, cap, 0, false };
    const char *interp = k->flat ? "flat " : "";
    put(&b, "#version 450\n#extension GL_EXT_nonuniform_qualifier : require\n%s", hle_push_glsl());
    put(&b, "layout(set = 0, binding = 0) uniform texture2D uTex2D[];\n"
            "layout(set = 0, binding = 1) uniform sampler uSmp[];\n");
    put(&b, "layout(location = 0) %sin vec4 vDiffuse;\n", interp);
    put(&b, "layout(location = 1) %sin vec4 vSpecular;\n", interp);
    if (k->fog) {
        put(&b, "layout(location = 6) in float vFog;\n");
    }
    if (k->wbuf) {
        put(&b, HLE_WBUF_IN_GLSL);
    }
    put(&b, "layout(location = 0) out vec4 oColor;\n" HLE_NVPROJ_GLSL HLE_BORDER_WHITE_GLSL HLE_NEAREST_DIR_GLSL HLE_CONV_GLSL "%s",
        k->two_d ? HLE_UNSNAP_GLSL : "");
    if (k->two_d) {
        /* a 2D stage's read (its native coordinates: a linear texture's in
         * texels), four times over with the 2D smoothing (ff.h HLE_SAMP4_GLSL) */
        put(&b, "vec4 fsamp1(uint s, vec2 uv) {\n"
                "  uint ti = pc.tex[s] & 0xFFFFu, si = (pc.tex[s] >> 16) & 0x0FFFu;\n"
                "  if ((pc.flags & (1u << s)) != 0u)\n"
                "    uv /= vec2(textureSize(sampler2D(uTex2D[nonuniformEXT(ti)], uSmp[0]), 0)) /\n"
                "          ((pc.flags & (256u << s)) != 0u ? float(pc.flags >> 24) : 1.0);\n"
                HLE_NEAREST_GLSL("ti")
                HLE_CONV_CALL_GLSL("ti", "si", "s", "uv")
                "  return bwhite(s, ti, uv, texture(sampler2D(uTex2D[nonuniformEXT(ti)], uSmp[nonuniformEXT(si)]), uv));\n"
                "}\n"
                HLE_SAMP4_GLSL("fsamp", "fsamp1"));
    }
    if (k->sblend == 1 || k->sblend == 2) {
        put(&b, "layout(input_attachment_index = 0, set = 2, binding = 0) "
                "uniform subpassInput uFb;\n");
    }
    if (k->fbfetch & HLE_FB_ZEQ) {
        put(&b, HLE_ZEQ_DECL_GLSL);
    }
    put(&b, "void main() {\n  vec4 cur = vDiffuse, tmp = vec4(0.0), r;\n");
    if (k->two_d) {
        put(&b, "  tri2d();\n");
    }
    if (k->wbuf) {
        put(&b, HLE_WBUF_CALC_GLSL);
    }
    if (k->specular) {
        put(&b, "  cur.rgb = clamp(cur.rgb + vSpecular.rgb, 0.0, 1.0);\n");
    }
    /* fog: the final combiner's mix towards FOGCOLOR by the fog factor */
    switch (k->fog) {
    case 0:  break;
    /* a NaN factor is 1, unfogged; the distance signed, as D3D's fog modes
     * (psh.c) */
    case 1:  put(&b, "  float fogf = isnan(vFog) ? 1.0 : clamp(vFog, 0.0, 1.0);\n"); break;
    case 2:  put(&b, "  float fogf = clamp(exp(-vFog * pc.fog.z), 0.0, 1.0);\n"); break;
    case 3:  put(&b, "  float fd = vFog * pc.fog.z;\n"
                     "  float fogf = clamp(exp(-fd * fd), 0.0, 1.0);\n"); break;
    default: put(&b, "  float fogf = clamp((pc.fog.y - vFog) / "
                     "(pc.fog.y - pc.fog.x), 0.0, 1.0);\n"); break;
    }
    if (k->fog >= 2 && g_hle_glsl_fognan) {
        put(&b, "  if (vFog > 1e20) fogf = 1.0;\n");
    }
    if (k->fog) {
        put(&b, "  cur.rgb = mix(unpackUnorm4x8(pc.fog_color).zyx, cur.rgb, fogf);\n");
    }
    if (k->alpha_test && k->alpha_func < 8) {
        /* bytes, as psh.c's */
        put(&b, "  { float a = floor(cur.a * 255.0 + 0.5), r = floor(pc.alpha_ref * 255.0 + 0.5);\n"
                "    if (!(%s)) discard; }\n",
            k_cmp[k->alpha_func]);
    }
    if (k->fbfetch & HLE_FB_ZEQ) {
        put(&b, "%s", HLE_ZEQ_TEST_GLSL(k->fbfetch));
    }
    put(&b, "  oColor = %s;\n", k->out_bgra ? "cur.bgra" : "cur");
    if (k->sblend >= 3) {
        /* one pass of a signed blend the GPU blends (draw.c sblend_two_pass):
         * the output as a two's-complement byte, its positive part (3) or
         * its negative part's size (4) */
        put(&b, "  { ivec4 sv = ivec4(floor(clamp(oColor, 0.0, 1.0) * 255.0 + 0.5));\n"
        "    sv -= 256 * (sv >> 7);\n"
        "    oColor = vec4(max(%ssv, ivec4(0))) / 255.0; }\n", k->sblend == 3 ? "" : "-");
    } else if (k->sblend) {
        /* the NV2A's (draw.c signed_blend): the target's byte as it is, the
         * output's two's complement, from 0 to 255 */
        put(&b, "  { ivec4 sv = ivec4(floor(clamp(oColor, 0.0, 1.0) * 255.0 + 0.5));\n"
        "    ivec4 dv = ivec4(floor(clamp(subpassLoad(uFb), 0.0, 1.0) * 255.0 + 0.5));\n"
        "    sv -= 256 * (sv >> 7);\n"
        "    oColor = vec4(clamp(dv %s sv, ivec4(0), ivec4(255))) / 255.0; }\n", k->sblend == 1 ? "+" : "-");
    }
    put(&b, "%s}\n", k->wbuf ? HLE_WBUF_STORE_GLSL : "");
    return b.overflow ? 0 : b.len;
}
