/*
 * xbased HLE GPU — the picture's place in the window (hw/xbox/hle/vk/fit.c).
 */
#include "hle_test.h"

#include "hw/xbox/hle/vk/fit.h"

#include <math.h>
#include <stdlib.h>

#define TV (4.0f / 3.0f)
#define WIDE (16.0f / 9.0f)

#define NEAR(a, b, e) do { \
    const double _a = (a), _b = (b); \
    if (!(fabs(_a - _b) <= (e))) { \
        fprintf(stderr, "%s:%d: %s == %g, expected %g\n", __FILE__, __LINE__, #a, _a, _b); \
        ht_failures++; \
    } \
} while (0)

static HleFitIn in_of(float ww, float wh, float shape)
{
    return (HleFitIn){ .ww = ww, .wh = wh, .shape = shape };
}

/* a rectangle's size in the window's pixels */
static float wide_of(const HleFitIn *in, const float r[4])
{
    return (r[2] - r[0]) * 0.5f * in->ww;
}

static float tall_of(const HleFitIn *in, const float r[4])
{
    return (r[3] - r[1]) * 0.5f * in->wh;
}

/* the frame's part in sight, in console pixels: left, top, right, bottom */
static void seen(const HleFit *f, float c[4])
{
    for (int i = 0; i < 4; i++) {
        const int a = i & 1;
        c[i] = (f->sight[i] - f->frame[a]) / (f->frame[a + 2] - f->frame[a]) * (a ? 480.0f : 640.0f);
    }
}

static void check_seen(const HleFit *f, float l, float t, float r, float b)
{
    float c[4];
    seen(f, c);
    NEAR(c[0], l, 0.05);
    NEAR(c[1], t, 0.05);
    NEAR(c[2], r, 0.05);
    NEAR(c[3], b, 0.05);
}

/* No crop, no overscan: the whole frame in its shape, as large as fits */
static void test_plain(void)
{
    HleFit f;
    HleFitIn in = in_of(2560, 1440, TV);
    hle_fit(&in, &f);
    NEAR(wide_of(&in, f.frame), 1920, 0.1);
    NEAR(tall_of(&in, f.frame), 1440, 0.1);
    check_seen(&f, 0, 0, 640, 480);
    in = in_of(1280, 960, WIDE);
    hle_fit(&in, &f);
    NEAR(wide_of(&in, f.frame), 1280, 0.1);
    NEAR(tall_of(&in, f.frame), 720, 0.1);
    in = in_of(1000, 300, 0);
    hle_fit(&in, &f);
    NEAR(wide_of(&in, f.frame), 1000, 0.1);
    NEAR(tall_of(&in, f.frame), 300, 0.1);
    /* San Andreas: 4:3 in a 10x11 mode, as a TV shows it */
    in = in_of(2560, 1440, TV);
    in.narrow = true;
    hle_fit(&in, &f);
    NEAR(wide_of(&in, f.frame), 1920.0 * 10 / 11, 0.1);
    NEAR(tall_of(&in, f.frame), 1440, 0.1);
}

/* A 16:9 title in a 10x11 mode in Automatic (Burnout 3): no bar on a 16:9
 * screen, the 448 lines a TV showed all in sight, 3 % off its proportions */
static void test_fill(void)
{
    HleFit f;
    HleFitIn in = in_of(2560, 1440, WIDE);
    in.narrow = in.fill = true;
    hle_fit(&in, &f);
    NEAR(wide_of(&in, f.sight), 2560, 0.1);
    NEAR(tall_of(&in, f.sight), 1440, 0.1);
    check_seen(&f, 0, 16, 640, 464);
    NEAR(wide_of(&in, f.frame) / tall_of(&in, f.frame) / (WIDE * 10 / 11), 1.0267, 0.001);
    /* the player's own crop of the same lines changes nothing */
    HleFit g;
    in.crop[2] = in.crop[3] = 16;
    hle_fit(&in, &g);
    check_seen(&g, 0, 16, 640, 464);
    NEAR(wide_of(&in, g.sight), 2560, 0.1);
    /* a 16:10 screen has the frame's own shape: every line of it, no stretch */
    in = in_of(1280, 800, WIDE);
    in.narrow = in.fill = true;
    hle_fit(&in, &f);
    check_seen(&f, 0, 0, 640, 480);
    NEAR(wide_of(&in, f.sight), 1280, 0.1);
    NEAR(tall_of(&in, f.sight), 1280 / (WIDE * 10 / 11), 0.1);
    /* wider than 16:9: the same picture as on a 16:9 one, bars beside it */
    in = in_of(3440, 1440, WIDE);
    in.narrow = in.fill = true;
    hle_fit(&in, &f);
    check_seen(&f, 0, 16, 640, 464);
    NEAR(wide_of(&in, f.sight), 2560, 0.1);
}

/* A crop's rest covers what the frame did, and grows where there's room */
static void test_crop(void)
{
    HleFit f;
    /* Metal Gear Solid 2's 448 lines on a 16:9 screen: in proportion */
    HleFitIn in = in_of(2560, 1440, TV);
    in.crop[2] = in.crop[3] = 16;
    hle_fit(&in, &f);
    NEAR(tall_of(&in, f.sight), 1440, 0.1);
    NEAR(wide_of(&in, f.sight), 1440 * TV * 480 / 448, 0.1);
    check_seen(&f, 0, 16, 640, 464);
    /* ... on a 4:3 one it fills it */
    in = in_of(1024, 768, TV);
    in.crop[2] = in.crop[3] = 16;
    hle_fit(&in, &f);
    NEAR(tall_of(&in, f.sight), 768, 0.1);
    NEAR(wide_of(&in, f.sight), 1024, 0.1);
    /* 16:9 chosen, a 16:9 screen: no black where the lines were */
    in = in_of(1920, 1080, WIDE);
    in.crop[2] = in.crop[3] = 16;
    hle_fit(&in, &f);
    NEAR(tall_of(&in, f.sight), 1080, 0.1);
    NEAR(wide_of(&in, f.sight), 1920, 0.1);
    /* one side alone: what's left is in the middle */
    in = in_of(1920, 1080, TV);
    in.crop[3] = 8;
    hle_fit(&in, &f);
    check_seen(&f, 0, 0, 640, 472);
    NEAR(f.sight[1], -1, 1e-5);
    NEAR(f.sight[3], 1, 1e-5);
    in.crop[3] = 0;
    in.crop[1] = 10;
    hle_fit(&in, &f);
    check_seen(&f, 0, 0, 630, 480);
    NEAR(wide_of(&in, f.sight), 1440, 0.1);
    /* stretched: always the whole window */
    in = in_of(1920, 1080, 0);
    in.crop[0] = 32;
    in.crop[2] = 48;
    hle_fit(&in, &f);
    check_seen(&f, 32, 48, 640, 480);
    NEAR(wide_of(&in, f.sight), 1920, 0.1);
    NEAR(tall_of(&in, f.sight), 1080, 0.1);
}

static void test_overscan(void)
{
    HleFit f;
    /* a 4:3 game on a wide screen: every edge of it hidden, as on a TV (#165) */
    HleFitIn in = in_of(2560, 1440, TV);
    in.overscan = 10;
    hle_fit(&in, &f);
    NEAR(wide_of(&in, f.sight), 1920, 0.1);
    NEAR(tall_of(&in, f.sight), 1440, 0.1);
    check_seen(&f, 32, 24, 608, 456);
    /* a border */
    in.overscan = -10;
    hle_fit(&in, &f);
    NEAR(wide_of(&in, f.sight), 1728, 0.1);
    NEAR(tall_of(&in, f.sight), 1296, 0.1);
    check_seen(&f, 0, 0, 640, 480);
    /* ... and what a crop took stays out of it */
    in.crop[2] = in.crop[3] = 24;
    hle_fit(&in, &f);
    check_seen(&f, 0, 24, 640, 456);
    /* the black beside a 10x11 mode's picture goes before its edges */
    in = in_of(2560, 1440, TV);
    in.narrow = true;
    in.overscan = 5;
    hle_fit(&in, &f);
    check_seen(&f, 0, 12, 640, 468);
    NEAR(wide_of(&in, f.sight), 1920.0 * 10 / 11 / 0.95, 0.1);
    in.overscan = 20;
    hle_fit(&in, &f);
    NEAR(wide_of(&in, f.sight), 1920, 0.1);
    /* Burnout 3 in Automatic: over the whole screen, edge to edge */
    in = in_of(2560, 1440, WIDE);
    in.narrow = in.fill = true;
    in.overscan = 5;
    hle_fit(&in, &f);
    NEAR(wide_of(&in, f.sight), 2560, 0.1);
    NEAR(tall_of(&in, f.sight), 1440, 0.1);
    check_seen(&f, 16, 16 + 11.2f, 624, 464 - 11.2f);
}

static float rnd(float lo, float hi)
{
    return lo + (hi - lo) * (float)rand() / (float)RAND_MAX;
}

/* Whatever the settings: nothing cropped in sight, nothing past the window,
 * and never less of it covered than without the crop */
static void test_any(void)
{
    srand(1);
    for (int i = 0; i < 200000; i++) {
        static const float shapes[] = { 0, TV, WIDE, 1.6f };
        HleFitIn in = in_of(rnd(320, 4000), rnd(240, 2400), shapes[rand() % 4]);
        in.narrow = rand() % 2;
        in.fill = in.narrow && in.shape == WIDE && rand() % 2;
        in.overscan = rand() % 3 ? rand() % 41 - 20 : 0;
        HleFitIn bare = in;
        for (int k = 0; k < 4; k++) {
            in.crop[k] = rand() % 2 ? rand() % (k < 2 ? 97 : 73) : 0;
        }
        HleFit f, g;
        hle_fit(&in, &f);
        hle_fit(&bare, &g);
        float c[4];
        seen(&f, c);
        bool ok = c[0] >= in.crop[0] - 0.01f && c[1] >= in.crop[2] - 0.01f && c[2] <= 640.01f - in.crop[1] &&
                  c[3] <= 480.01f - in.crop[3];
        for (int k = 0; k < 4; k++) {
            ok &= fabsf(f.sight[k]) <= 1.00001f;
        }
        ok &= wide_of(&in, f.sight) >= wide_of(&in, g.sight) - 0.1f;
        ok &= tall_of(&in, f.sight) >= tall_of(&in, g.sight) - 0.1f;
        HT_CHECK(ok);
        if (!ok) {
            fprintf(stderr, "window %g x %g shape %g narrow %d fill %d crop %d %d %d %d overscan %d\n", in.ww, in.wh,
                    in.shape, in.narrow, in.fill, in.crop[0], in.crop[1], in.crop[2], in.crop[3], in.overscan);
            return;
        }
        /* the same in whole multiples, on whole pixels */
        const uint32_t w = (uint32_t)in.ww, h = (uint32_t)in.wh, s = 1 + (uint32_t)rand() % 4;
        in.ww = (float)w;
        in.wh = (float)h;
        hle_fit_whole(&in, w, h, 640.0f * s, 480.0f * s, 640, 480, &f);
        hle_fit_whole(&bare, w, h, 640, 480, 640, 480, &g);
        const float mw = wide_of(&in, f.frame) / 640, mh = tall_of(&in, f.frame) / 480;
        seen(&f, c);
        ok = fabsf(mw - roundf(mw)) < 0.01f && fabsf(mh - roundf(mh)) < 0.01f && mw > 0.5f && mh > 0.5f;
        ok &= c[0] >= in.crop[0] - 0.02f && c[1] >= in.crop[2] - 0.02f && c[2] <= 640.02f - in.crop[1] &&
              c[3] <= 480.02f - in.crop[3];
        for (int k = 0; k < 4; k++) {
            const float at = (f.frame[k] + 1) * 0.5f * (k & 1 ? in.wh : in.ww);
            ok &= fabsf(at - roundf(at)) < 0.02f && fabsf(f.sight[k]) <= 1.00001f;
        }
        /* a crop leaves the pixels their shape: as many columns or more for
         * the same lines */
        if (s == 1 && roundf(mh) == roundf(tall_of(&in, g.frame) / 480)) {
            ok &= mw >= wide_of(&in, g.frame) / 640 - 0.01f;
        }
        HT_CHECK(ok);
        if (!ok) {
            fprintf(stderr, "whole: window %u x %u shape %g narrow %d fill %d crop %d %d %d %d overscan %d scale %u: "
                    "%g x %g\n", w, h, in.shape, in.narrow, in.fill, in.crop[0], in.crop[1], in.crop[2], in.crop[3],
                    in.overscan, s, mw, mh);
            return;
        }
    }
}

static bool whole(const HleFitIn *in, float scale, HleFit *f)
{
    return hle_fit_whole(in, (uint32_t)in->ww, (uint32_t)in->wh, 640 * scale, 480 * scale, 640, 480, f);
}

static void test_whole(void)
{
    HleFit f;
    HleFitIn in = in_of(1920, 1080, TV);
    whole(&in, 1, &f);
    NEAR(wide_of(&in, f.frame), 1280, 0.01);
    NEAR(tall_of(&in, f.frame), 960, 0.01);
    check_seen(&f, 0, 0, 640, 480);
    /* overscan that lets no larger multiple in changes nothing */
    in.overscan = 10;
    whole(&in, 1, &f);
    NEAR(tall_of(&in, f.sight), 960, 0.01);
    check_seen(&f, 0, 0, 640, 480);
    /* 5x at 2160 lines hides 10 %: in at 10, not at 7 */
    in = in_of(3840, 2160, TV);
    in.overscan = 7;
    whole(&in, 1, &f);
    NEAR(tall_of(&in, f.frame), 1920, 0.01);
    in.overscan = 10;
    whole(&in, 1, &f);
    NEAR(tall_of(&in, f.frame), 2400, 0.01);
    NEAR(wide_of(&in, f.frame), 3200, 0.01);
    NEAR(tall_of(&in, f.sight), 2160, 0.01);
    NEAR(wide_of(&in, f.sight), 2880, 0.01);
    /* San Andreas at 1440 lines: 3x3, not two thirds of its width */
    in = in_of(2560, 1440, TV);
    in.narrow = true;
    whole(&in, 1, &f);
    NEAR(wide_of(&in, f.frame), 1920, 0.01);
    NEAR(tall_of(&in, f.frame), 1440, 0.01);
    /* Burnout 3 in Automatic: 4x3, the whole screen, no line off it */
    in = in_of(2560, 1440, WIDE);
    in.narrow = in.fill = true;
    whole(&in, 1, &f);
    NEAR(wide_of(&in, f.sight), 2560, 0.01);
    NEAR(tall_of(&in, f.sight), 1440, 0.01);
    check_seen(&f, 0, 0, 640, 480);
    /* its black lines cut: the same pixels, 3x2 at 1080 lines */
    in = in_of(1920, 1080, WIDE);
    in.narrow = in.fill = true;
    in.crop[2] = in.crop[3] = 16;
    HT_CHECK(!whole(&in, 1, &f));
    NEAR(wide_of(&in, f.sight), 1920, 0.01);
    NEAR(tall_of(&in, f.sight), 896, 0.01);
    /* rendered at 2x it fits once, squeezed to 4:3: the console's pixels */
    HT_CHECK(whole(&in, 2, &f));
    NEAR(wide_of(&in, f.sight), 1920, 0.01);
    NEAR(tall_of(&in, f.sight), 896, 0.01);
    /* ... as at 3x at 1440 lines, 4x3; at 2160 2x's own go in 3x2 */
    in = in_of(2560, 1440, WIDE);
    HT_CHECK(whole(&in, 3, &f));
    NEAR(wide_of(&in, f.frame), 2560, 0.01);
    NEAR(tall_of(&in, f.frame), 1440, 0.01);
    in = in_of(3840, 2160, WIDE);
    HT_CHECK(!whole(&in, 2, &f));
    NEAR(wide_of(&in, f.frame), 3840, 0.01);
    NEAR(tall_of(&in, f.frame), 1920, 0.01);
    /* stretched: all the room there is each way */
    in = in_of(1920, 1199, 0);
    HT_CHECK(!whole(&in, 1, &f));
    NEAR(wide_of(&in, f.frame), 1920, 0.01);
    NEAR(tall_of(&in, f.frame), 960, 0.01);
    /* the rendered frame is the unit while it fits once */
    in = in_of(2560, 1440, TV);
    whole(&in, 2, &f);
    NEAR(tall_of(&in, f.frame), 960, 0.01);
    whole(&in, 4, &f);
    NEAR(tall_of(&in, f.frame), 1440, 0.01);
    /* the crop's lines out of sight, to the pixel */
    in.crop[3] = 5;
    in.crop[0] = 3;
    whole(&in, 1, &f);
    check_seen(&f, 3, 0, 640, 475);
}

static void test_pixels(void)
{
    int32_t px[4];
    const float all[4] = { -1, -1, 1, 1 }, half[4] = { -0.5f, -0.75f, 0.5f, 0.75f }, past[4] = { -2, -1, 1, 3 };
    hle_fit_pixels(all, 1921, 1081, px);
    HT_EQ_INT(px[0], 0);
    HT_EQ_INT(px[1], 0);
    HT_EQ_INT(px[2], 1921);
    HT_EQ_INT(px[3], 1081);
    hle_fit_pixels(half, 2560, 1440, px);
    HT_EQ_INT(px[0], 640);
    HT_EQ_INT(px[1], 180);
    HT_EQ_INT(px[2], 1920);
    HT_EQ_INT(px[3], 1260);
    hle_fit_pixels(past, 100, 100, px);
    HT_EQ_INT(px[0], 0);
    HT_EQ_INT(px[3], 100);
}

int main(void)
{
    HT_RUN(test_plain);
    HT_RUN(test_fill);
    HT_RUN(test_crop);
    HT_RUN(test_overscan);
    HT_RUN(test_any);
    HT_RUN(test_whole);
    HT_RUN(test_pixels);
    HT_DONE();
}
