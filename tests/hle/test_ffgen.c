#include "hw/xbox/hle/shader/ff.h"
#include "hle_test.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char buf[32768];

static void dump(const char *name, const char *ext)
{
    const char *dir = getenv("HLE_TEST_DUMP");
    if (dir) {
        char path[512];
        snprintf(path, sizeof(path), "%s/ff_%s.%s", dir, name, ext);
        FILE *f = fopen(path, "wb");
        if (f) {
            fputs(buf, f);
            fclose(f);
        }
    }
}

/* a draw before any combiners: the vertices' colour */
static void test_plain(void)
{
    HleFfPsKey pk = { 0 };
    HT_CHECK(hle_ff_ps_glsl(&pk, buf, sizeof(buf)) > 0);
    HT_CHECK(strstr(buf, "vec4 cur = vDiffuse") != NULL);
    HT_CHECK(strstr(buf, "oColor = cur;") != NULL);
    HT_CHECK(strstr(buf, "discard") == NULL && strstr(buf, "vFog") == NULL);
    pk.alpha_test = 1;
    pk.alpha_func = 6;
    pk.specular = 1;
    pk.out_bgra = 1;
    HT_CHECK(hle_ff_ps_glsl(&pk, buf, sizeof(buf)) > 0);
    HT_CHECK(strstr(buf, "a >= r") != NULL);                  /* GREATEREQUAL */
    HT_CHECK(strstr(buf, "discard") != NULL);
    HT_CHECK(strstr(buf, "cur.rgb + vSpecular.rgb") != NULL);
    HT_CHECK(strstr(buf, "oColor = cur.bgra;") != NULL);
    dump("plain", "frag");
}

/* no descriptor indexing: the bindless arrays as the draw set's places */
static void test_fixed_slots(void)
{
    HleFfPsKey pk = { 0 };
    size_t n = hle_ff_ps_glsl(&pk, buf, sizeof(buf));
    HT_CHECK(n > 0 && strstr(buf, "nonuniformEXT(") != NULL);
    size_t m = hle_glsl_fixed_slots(buf, sizeof(buf));
    HT_CHECK(m > 0 && m == strlen(buf));
    HT_CHECK(strstr(buf, "nonuniform") == NULL);
    HT_CHECK(strstr(buf, "uniform texture2D uTex2D[4];") != NULL);
    HT_CHECK(strstr(buf, "uniform sampler uSmp[5];") != NULL);
    HT_CHECK(strstr(buf, "uTex2D[(ti)]") != NULL);
    dump("fixed", "frag");
    /* a cap it doesn't fit in: 0, the text as it was */
    char small[64] = "nonuniformEXT(x) uTex2D[];";
    HT_EQ_INT(hle_glsl_fixed_slots(small, 8), 0);
    HT_EQ_STR(small, "nonuniformEXT(x) uTex2D[];");
    HT_EQ_INT(hle_glsl_fixed_slots(small, sizeof(small)), strlen("(x) uTex2D[4];"));
    HT_EQ_STR(small, "(x) uTex2D[4];");
}

/* no LOD bias in samplers: the shader's reads take it from the sampler's index */
static void test_lod_bias(void)
{    char t[1024] = "layout(set = 0, binding = 1) uniform sampler uSmp[];\n"
                   "a = textureSize(sampler2D(uTex2D[nonuniformEXT(ti)], uSmp[0]), 0);\n"
                   "b = texture(sampler2D(uTex2D[nonuniformEXT(ti)], uSmp[nonuniformEXT(si)]), uv + f(x)) * w;\n"
                   "c = textureQueryLod(sampler2D(uTex2D[ti], uSmp[si]), uv).x;\n";
    HT_CHECK(hle_glsl_fixed_slots(t, sizeof(t)) > 0);
    HT_EQ_INT(hle_glsl_lod_bias(t, sizeof(t)), strlen(t));
    HT_EQ_STR(t, "layout(set = 0, binding = 1) uniform sampler uSmp[5];\n"
                 "float lodb(uint si) { return float(int(si << 20) >> 23) / 16.0; }\n"
                 "a = textureSize(sampler2D(uTex2D[(ti)], uSmp[0]), 0);\n"
                 "b = texture(sampler2D(uTex2D[(ti)], uSmp[((si)) & 7u]), uv + f(x), lodb((si))) * w;\n"
                 "c = max(textureQueryLod(sampler2D(uTex2D[ti], uSmp[(si) & 7u]), uv).y + lodb(si), 0.0);\n");
    char s[64] = "uniform sampler uSmp[5];\n";         /* no room: 0, the text as it was */
    HT_EQ_INT(hle_glsl_lod_bias(s, sizeof(s)), 0);
    HT_EQ_STR(s, "uniform sampler uSmp[5];\n");
    HleFfPsKey pk = { 0 };
    HT_CHECK(hle_ff_ps_glsl(&pk, buf, sizeof(buf)) > 0 && hle_glsl_fixed_slots(buf, sizeof(buf)) > 0);
    HT_CHECK(hle_glsl_lod_bias(buf, sizeof(buf)) == strlen(buf));
    HT_CHECK(strstr(buf, "uSmp[((si)) & 7u]") != NULL);
    dump("lodbias", "frag");
}

/* fog: the factor and mix */
static void test_fog(void)
{
    HleFfPsKey pk = { .fog = 4 };                             /* LINEAR */
    HT_CHECK(hle_ff_ps_glsl(&pk, buf, sizeof(buf)) > 0);
    HT_CHECK(strstr(buf, "in float vFog") != NULL);
    HT_CHECK(strstr(buf, "(pc.fog.y - vFog)") != NULL);
    HT_CHECK(strstr(buf, "mix(unpackUnorm4x8(pc.fog_color).zyx, cur.rgb, fogf)") != NULL);
    dump("fog", "frag");
}

/* a fade in a 16-bit target in two passes (HLE_FADE_GLSL): the text, and
 * what a GPU that rounds to the nearest step leaves of each pixel by each
 * constant: the console's sum, cut (Burnout 3's trail, #637) */
static void test_fade(void)
{
    static const char *const k_names[4] = { "fade5", "fade6", "fade7", "fade8" };
    for (unsigned i = 0; i < 4; i++) {
        HleFfPsKey pk = { .sblend = (uint8_t)(5 + i) };
        HT_CHECK(hle_ff_ps_glsl(&pk, buf, sizeof(buf)) > 0);
        HT_CHECK(strstr(buf, "oColor = vec4((0.5 - n / 512.0) / (n - 1.0), 0.0);") != NULL);
        dump(k_names[i], "frag");
    }
    unsigned bad = 0, stuck = 0;
    for (unsigned nb = 5; nb <= 6; nb++) {
        const float n = (float)(1u << nb), less = (0.5f - n / 512.0f) / (n - 1.0f);
        for (unsigned k = 0; k < 256; k++) {
            for (unsigned d = 0; d < 1u << nb; d++) {
                const float v = (float)d / (n - 1.0f) * ((float)k / 255.0f) - less;
                const unsigned out = v <= 0.0f ? 0 : (unsigned)(v * (n - 1.0f) + 0.5f);
                bad += out != (unsigned)((double)d * k / 255.0 + 0.5 * (1u << nb) / 256.0);
                stuck += k < 0xD0 && d && out == d;
            }
        }
    }
    HT_EQ_INT(bad, 0);
    HT_EQ_INT(stuck, 0);
}

/* a buffer too small fails instead of truncating */
static void test_overflow(void)
{
    HleFfPsKey pk = { 0 };
    char small[64];
    HT_CHECK(hle_ff_ps_glsl(&pk, small, sizeof(small)) == 0);
}

int main(void)
{
    HT_RUN(test_plain);
    HT_RUN(test_fixed_slots);
    HT_RUN(test_lod_bias);
    HT_RUN(test_fog);
    HT_RUN(test_fade);
    HT_RUN(test_overflow);
    HT_DONE();
}
