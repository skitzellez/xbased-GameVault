#include "hw/xbox/hle/shader/ff.h"
#include "hw/xbox/hle/shader/vsh.h"
#include "hle_test.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char buf[65536];

/* Instructions from the nv2a_vsh_cpu disassembler tests (comment = meaning). */
static const uint32_t k_prog[][4] = {
    { 0x00000000, 0x0420061B, 0x083613FC, 0x5011F818 }, /* MOV oD0, v3 + RCP R1.w, R1.w */
    { 0x00000000, 0x00EC801B, 0x0836186C, 0x20702800 }, /* DP4 oPos.z, v0, c[100] */
    { 0x00000000, 0x0047401A, 0xC434186C, 0x2070E800 }, /* MUL oPos.xyz, R12.xyz, c[58].xyz */
    { 0x00000000, 0x0400001B, 0x083613FC, 0x2070F82C }, /* RCP oFog, v0.w */
    { 0x00000000, 0x01A00000, 0x0436106C, 0x20700FF8 }, /* ARL A0, R0.x */
    { 0x00000000, 0x006F20BF, 0x9C001456, 0x7C000002 }, /* ADD R0.xy, c[A0+121].zw, -c[A0+121].xy */
    { 0x00000000, 0x0240081B, 0x1436186C, 0x2F20F824 }, /* MUL R2, R1, c[0] + MOV oD1, v4 */
    { 0x00000000, 0x0087601B, 0xC400286C, 0x3070E801 }, /* MAD oPos.xyz, R12, R1.x, c[59] (final) */
};
#define NSLOTS (sizeof(k_prog) / sizeof(k_prog[0]))

static void dump(const char *name)
{
    const char *dir = getenv("HLE_TEST_DUMP");
    if (dir) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s.vert", dir, name);
        FILE *f = fopen(path, "wb");
        if (f) {
            fputs(buf, f);
            fclose(f);
        }
    }
}

static void test_program(void)
{
    HleVshKey k = { .in_mask = (1u << 0) | (1u << 3) | (1u << 4) };
    size_t n = hle_vsh_glsl(&k_prog[0][0], NSLOTS, &k, -1, buf, sizeof(buf));
    HT_CHECK(n > 0 && n == strlen(buf));
    dump("vsh_program");
    HT_CHECK(strstr(buf, "layout(location = 0) in vec4 v0_in;") != NULL);
    HT_CHECK(strstr(buf, "layout(location = 3) in vec4 v3_in;") != NULL);
    HT_CHECK(strstr(buf, "layout(location = 1) in vec4") == NULL);
    /* registers the arrays do not feed read their current values */
    HT_CHECK(strstr(buf, "vec4 v1 = vcur[1];") != NULL);
    HT_CHECK(strstr(buf, "{ vec4 c[192]; vec4 vcur[16]; }") != NULL);
    /* paired MAC + ILU: both computed before either writes */
    HT_CHECK(strstr(buf, "vec4 m = v3.xyzw;\n    vec4 i = rcp4((R1.wwww).x);\n"
                         "    oD0.xyzw = m.xyzw;\n    R1.w = i.w;") != NULL);
    HT_CHECK(strstr(buf, "oPos.z = m.z;") != NULL);
    HT_CHECK(strstr(buf, "mulz(oPos.xyzz, c[58].xyzz)") != NULL);   /* R12 reads oPos */
    HT_CHECK(strstr(buf, "oFog.x = i.w;") != NULL);     /* the top masked component */
    HT_CHECK(strstr(buf, "vFog = oFog.x;") != NULL);
    HT_CHECK(strstr(buf, "A0 = int(floor(m.x + " HLE_ARL_OVER "));") != NULL);
    HT_CHECK(strstr(buf, "c[clamp(A0 + 121, 0, 191)].zwww") != NULL);
    HT_CHECK(strstr(buf, "-c[clamp(A0 + 121, 0, 191)].xyyy") != NULL);
    HT_CHECK(strstr(buf, "oD1.xyzw = ") != NULL);
    HT_CHECK(strstr(buf, "(mulz(oPos.xyzw, R1.xxxx) + c[59].xyzw)") != NULL);
    HT_CHECK(strstr(buf, "gl_Position") != NULL);
    HT_CHECK(strstr(buf, "flat out vec4 vDiffuse") == NULL);
    HT_CHECK(strstr(buf, "layout(location = 22) noperspective out vec2 vSnap;") != NULL);   /* the 2D places (ff.h) */
    k.flat = 1;
    HT_CHECK(hle_vsh_glsl(&k_prog[0][0], NSLOTS, &k, -1, buf, sizeof(buf)) > 0);
    HT_CHECK(strstr(buf, "layout(location = 0) flat out vec4 vDiffuse;") != NULL);
}

/* the product by the smaller factor (HLE_QUIRK_MULZ_MIN): the sum picked whole, none of the usual text left */
static void test_mulz_min(void)
{
    HleVshKey k = { .in_mask = (1u << 0) | (1u << 3) | (1u << 4) };
    HT_CHECK(hle_vsh_glsl(&k_prog[0][0], NSLOTS, &k, -1, buf, sizeof(buf)) > 0);
    HT_CHECK(strstr(buf, "madz") == NULL && strstr(buf, "greaterThan(z, vec4(0.0))") != NULL);
    g_hle_glsl_mulz_min = true;
    HT_CHECK(hle_vsh_glsl(&k_prog[0][0], NSLOTS, &k, -1, buf, sizeof(buf)) > 0);
    dump("vsh_mulz_min");
    HT_CHECK(strstr(buf, "(madz(oPos.xyzw, R1.xxxx, c[59].xyzw))") != NULL);
    HT_CHECK(strstr(buf, "mulz(oPos.xyzz, c[58].xyzz)") != NULL);
    HT_CHECK(strstr(buf, "greaterThan(z, vec4(0.0))") == NULL && strstr(buf, "equal(a, vec4(0.0))") == NULL);
    g_hle_glsl_mulz_min = false;
}

/* what a program reads of the constant block (pb/pbdraw.c copies only that) */
static void test_uses(void)
{
    HleVshUse u;
    /* the whole program: c[0], c[58], c[59], c[100] named, c[A0+121] through A0; v0, v3, v4 read */
    HT_CHECK(hle_vsh_uses(&k_prog[0][0], NSLOTS, &u));
    HT_CHECK(u.lo == 0 && u.hi == 100);
    HT_CHECK(u.rel);
    HT_CHECK(u.inputs == ((1u << 0) | (1u << 3) | (1u << 4)));
    /* without the ARL and its relative read: the named ones only */
    uint32_t p[NSLOTS][4];
    unsigned n = 0;
    for (unsigned i = 0; i < NSLOTS; i++) {
        if (i != 4 && i != 5) {
            memcpy(p[n++], k_prog[i], sizeof(p[0]));
        }
    }
    HT_CHECK(hle_vsh_uses(&p[0][0], n, &u));
    HT_CHECK(u.lo == 0 && u.hi == 100 && !u.rel);
    /* MOV oD0, v3 + RCP R1.w, R1.w: no constant (an empty range), v3 */
    HT_CHECK(hle_vsh_uses(&k_prog[0][0], 1, &u));
    HT_CHECK(u.lo > u.hi && !u.rel && u.inputs == (1u << 3));
    /* DP4 oPos.z, v0, c[100] then MUL oPos.xyz, R12.xyz, c[58].xyz: 58 to 100 */
    HT_CHECK(hle_vsh_uses(&k_prog[1][0], 2, &u));
    HT_CHECK(u.lo == 58 && u.hi == 100 && u.inputs == 1u);
}

/* S32K attributes arrive as ivec4, CMP as one packed int */
static void test_attr_kinds(void)
{
    HleVshKey k = { .in_mask = 0x19, .int_mask = 0x08, .cmp_mask = 0x10 };
    HT_CHECK(hle_vsh_glsl(&k_prog[0][0], NSLOTS, &k, -1, buf, sizeof(buf)) > 0);
    dump("vsh_kinds");
    HT_CHECK(strstr(buf, "layout(location = 0) in vec4 v0_in;") != NULL);
    HT_CHECK(strstr(buf, "layout(location = 3) in ivec4 v3_in;") != NULL);
    HT_CHECK(strstr(buf, "layout(location = 4) in uvec2 v4_in;") != NULL);
    HT_CHECK(strstr(buf, "int v4p = int(v4_in.x | (v4_in.y << 16u));") != NULL);
    HT_CHECK(strstr(buf, "vec4 v3 = vec4(v3_in);") != NULL);
    HT_CHECK(strstr(buf, "bitfieldExtract(v4p, 22, 10)") != NULL);
    /* a "3W" array (size 7, D3D's FLOAT2H): x, y and w, z 0 */
    HleVshKey k3 = { .in_mask = 0x19 | (1u << (16 + 3)), .int_mask = 0x08, .cmp_mask = 0x10 };
    HT_CHECK(hle_vsh_glsl(&k_prog[0][0], NSLOTS, &k3, -1, buf, sizeof(buf)) > 0);
    dump("vsh_3w");
    HT_CHECK(strstr(buf, "v3 = vec4(v3.xy, 0.0, v3.z);") != NULL);
    HT_CHECK(strstr(buf, "v0 = vec4(v0.xy, 0.0, v0.z);") == NULL);
}

/* a program without a FINAL instruction is rejected */
static void test_no_final(void)
{
    HleVshKey k = { .in_mask = 1 };
    HT_CHECK(hle_vsh_glsl(&k_prog[0][0], NSLOTS - 1, &k, -1, buf, sizeof(buf)) == 0);
}

/* stops at the FINAL instruction (trailing garbage ignored) */
static void test_stops_at_final(void)
{
    uint32_t t[NSLOTS + 1][4];
    memcpy(t, k_prog, sizeof(k_prog));
    memset(t[NSLOTS], 0xFF, sizeof(t[NSLOTS]));
    HleVshKey k = { .in_mask = 1 };
    size_t a = hle_vsh_glsl(&t[0][0], NSLOTS + 1, &k, -1, buf, sizeof(buf));
    HT_CHECK(a > 0);
    HT_CHECK(strstr(buf, "slot 8") == NULL);
}

/* a program writing no oFog takes the fog the vertex 6 before it left, by
 * its index from the push block (vk/draw.c puts what was left there, or
 * unfogged: factor 1 under FOGTABLEMODE NONE, distance 0 under the table
 * modes, Halo's Bink movie quad), whatever the fog mode; a program writing
 * oFog its own */
static void test_unwritten_fog(void)
{
    uint32_t t[NSLOTS][4];
    memcpy(t, k_prog, sizeof(k_prog));
    memset(t[3], 0, sizeof(t[3]));              /* RCP oFog -> NOP */
    HleVshKey k = { .in_mask = 1 };
    const char *carry = "{ int m = gl_VertexIndex % 6; vFog = pc.mvp[m >> 2][m & 3]; }";
    HT_CHECK(hle_vsh_glsl(&t[0][0], NSLOTS, &k, -1, buf, sizeof(buf)) > 0);
    HT_CHECK(strstr(buf, carry) != NULL);
    HT_CHECK(strstr(buf, "oFog.x =") == NULL);
    k.fog_table = 1;
    HT_CHECK(hle_vsh_glsl(&t[0][0], NSLOTS, &k, -1, buf, sizeof(buf)) > 0);
    HT_CHECK(strstr(buf, carry) != NULL);
    memcpy(t, k_prog, sizeof(k_prog));
    HT_CHECK(hle_vsh_glsl(&t[0][0], NSLOTS, &k, -1, buf, sizeof(buf)) > 0);
    HT_CHECK(strstr(buf, "vFog = oFog.x;") != NULL && strstr(buf, carry) == NULL);
}

/* the depths upside down where the draw's word has it (ff.h HLE_ZCLIP_INV_GLSL) */
static void test_depth_range(void)
{
    HleVshKey k = { .in_mask = 0x9 };
    HT_CHECK(hle_vsh_glsl(&k_prog[0][0], NSLOTS, &k, -1, buf, sizeof(buf)) > 0);
    HT_CHECK(strstr(buf, "pc.mvp[1]") == NULL);
    g_hle_glsl_zinv = true;
    HT_CHECK(hle_vsh_glsl(&k_prog[0][0], NSLOTS, &k, -1, buf, sizeof(buf)) > 0);
    dump("vsh_zinv");
    HT_CHECK(strstr(buf, "zC = (1.0 - zN) * w;") != NULL);
    k.wbuf = 1;                                         /* the pixel stage's depth */
    HT_CHECK(hle_vsh_glsl(&k_prog[0][0], NSLOTS, &k, -1, buf, sizeof(buf)) > 0);
    HT_CHECK(strstr(buf, "pc.mvp[1]") == NULL);
    /* ... and nothing cut but behind the eye: the range's start is the pixel stage's */
    HT_CHECK(strstr(buf, "vec4(ndc * w, 0.0, w)") != NULL && strstr(buf, "pc.mvp[2]") == NULL);
    k.wbuf = 0;
    k.zfree = 1;
    HT_CHECK(hle_vsh_glsl(&k_prog[0][0], NSLOTS, &k, -1, buf, sizeof(buf)) > 0);
    HT_CHECK(strstr(buf, "vec4(ndc * w, 0.0, w)") != NULL && strstr(buf, "pc.mvp[2]") == NULL);
    g_hle_glsl_zinv = false;
}

/* a buffer too small fails instead of truncating */
static void test_overflow(void)
{
    HleVshKey k = { .in_mask = 1 };
    HT_CHECK(hle_vsh_glsl(&k_prog[0][0], NSLOTS, &k, -1, buf, 512) == 0);
}

/* The screen place of a vertex (ff.h): a whole number of a title's own program
 * for the screen stays, a full-screen pass then reads each pixel's own texel
 * (Urban Chaos: Riot Response's fog, #865); the rest go back 1/32, D3D's
 * 0.53125 to a pixel's centre. */
static void test_screen_place(void)
{
    HT_CHECK(hle_scr_place(0.0f, 1.0f) == 0.0f);
    HT_CHECK(hle_scr_place(640.0f, 1.0f) == 640.0f);
    HT_CHECK(hle_scr_place(-8.0f, 1.0f) == -8.0f);
    HT_CHECK(hle_scr_place(0.53125f, 1.0f) == 0.5f);
    HT_CHECK(hle_scr_place(100.5f, 1.0f) == 100.46875f);    /* only whole ones */
    HT_CHECK(hle_scr_place(640.0f, 2.0f) == 639.96875f);    /* a vertex of the 3D scene */
    HleVshKey k = { 0 };
    HT_CHECK(hle_vsh_glsl(&k_prog[0][0], NSLOTS, &k, -1, buf, sizeof(buf)) > 0);
    HT_CHECK(strstr(buf, "vec2 scr = oPos.xy;\n" HLE_SUBPIXEL_GLSL("scr", "w")) != NULL);
}

int main(void)
{
    HT_RUN(test_program);
    HT_RUN(test_mulz_min);
    HT_RUN(test_uses);
    HT_RUN(test_attr_kinds);
    HT_RUN(test_no_final);
    HT_RUN(test_stops_at_final);
    HT_RUN(test_unwritten_fog);
    HT_RUN(test_depth_range);
    HT_RUN(test_overflow);
    HT_RUN(test_screen_place);
    HT_DONE();
}
