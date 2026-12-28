/*
 * xbased HLE GPU — the picture's place in the window (fit.h).
 */
#include "hw/xbox/hle/vk/fit.h"

#include <math.h>

/* What the frame and the settings come to, before any scaling */
typedef struct Parts {
    float l, t, w, h;   /* the picture on the frame: where it starts and its size, of the frame's 1 */
    float px, py;       /* its place's half sizes, of the window's */
    float bx;           /* half the width overscan hides past */
    float k;            /* what overscan grows it by */
    float lo, hi;       /* the shapes the whole frame may take, 0 any (stretched) */
} Parts;

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* lines: `fill` may take lines off (not with integer scaling, where that
 * would only leave black in their place) */
static Parts parts(const HleFitIn *in, bool lines)
{
    const float window = in->ww / in->wh;
    const float whole = in->shape > 0.0f ? in->shape : window;
    const float frame = in->shape > 0.0f && in->narrow ? whole * 10.0f / 11.0f : whole;
    Parts p;
    p.l = (float)in->crop[0] / 640.0f;
    p.w = 1.0f - (float)(in->crop[0] + in->crop[1]) / 640.0f;
    float t = (float)in->crop[2], b = (float)in->crop[3];
    if (in->fill && lines) {
        const float n = clampf(240.0f * (1.0f - frame * p.w / window), 0.0f, 16.0f);
        t = fmaxf(t, n);
        b = fmaxf(b, n);
    }
    p.t = t / 480.0f;
    p.h = 1.0f - (t + b) / 480.0f;
    p.lo = in->shape > 0.0f ? frame : 0.0f;
    p.hi = in->shape > 0.0f ? in->fill ? whole : frame : 0.0f;
    float shape = window;
    if (in->shape > 0.0f) {
        const float own = frame * p.w / p.h;
        shape = clampf(window, fminf(own, frame), fmaxf(own, p.hi));
    }
    p.px = fminf(shape / window, 1.0f);
    p.py = fminf(window / shape, 1.0f);
    p.bx = fmaxf(p.px, fminf(whole / window, 1.0f));
    p.k = in->overscan > 0 ? 100.0f / (100.0f - (float)in->overscan) : 1.0f + (float)in->overscan / 100.0f;
    return p;
}

void hle_fit(const HleFitIn *in, HleFit *out)
{
    const Parts p = parts(in, true);
    const float x = p.px * p.k, y = p.py * p.k;             /* the picture's half sizes */
    const float sx = fminf(x, p.bx), sy = fminf(y, p.py);   /* ... in sight */
    const float w = 2.0f * x / p.w, h = 2.0f * y / p.h;     /* the whole frame's size */
    out->frame[0] = -x - p.l * w;
    out->frame[1] = -y - p.t * h;
    out->frame[2] = out->frame[0] + w;
    out->frame[3] = out->frame[1] + h;
    out->sight[0] = -sx;
    out->sight[1] = -sy;
    out->sight[2] = sx;
    out->sight[3] = sy;
}

/* One axis of hle_fit_whole: a frame of n pixels (the picture its part `size`
 * from `at` on) in the middle of len, cut to its box. */
static void whole_axis(float len, float n, float at, float size, float box, float *f0, float *f1, float *s0, float *s1)
{
    const float a = floorf((len - n * size) * 0.5f - n * at + 0.001f);
    const float lo = roundf((len - box) * 0.5f), hi = roundf((len + box) * 0.5f);
    *f0 = 2.0f * a / len - 1.0f;
    *f1 = 2.0f * (a + n) / len - 1.0f;
    *s0 = 2.0f * fmaxf(roundf(a + n * at), lo) / len - 1.0f;
    *s1 = 2.0f * fminf(roundf(a + n * (at + size)), hi) / len - 1.0f;
}

/* The multiples of a frame of fw x fh pixels whose picture may cover bw x bh:
 * the most lines, and the columns whose shape is nearest the frame's (the
 * most there are when stretched). *off: how many times too wide or too
 * narrow that is. */
static void multiples(const Parts *p, float fw, float fh, float bw, float bh, float *n, float *m, float *off)
{
    const float w = fw * p->w, h = fh * p->h;       /* the picture once */
    const float most = fmaxf(floorf(bw * p->k / w + 0.0001f), 1.0f);
    *m = fmaxf(floorf(bh * p->k / h + 0.0001f), 1.0f);
    const bool any = p->hi <= 0.0f;
    const float lo = any ? *m * h * (bw / bh) / w : *m * fh * p->lo / fw;
    const float hi = any ? lo : *m * fh * p->hi / fw;
    float c = any ? most : fmaxf(floorf(hi + 0.0001f), 1.0f);
    if (c < lo && (c + 1.0f) / hi < lo / c) {
        c += 1.0f;
    }
    *n = fminf(c, most);
    *off = *n < lo ? lo / *n : *n > hi ? *n / hi : 1.0f;
}

bool hle_fit_whole(const HleFitIn *in, uint32_t iw, uint32_t ih, float fw, float fh, float cw, float ch,
                   HleFit *out)
{
    const Parts p = parts(in, false);
    const float W = (float)iw, H = (float)ih, bw = p.bx * W, bh = p.py * H;     /* what it may cover */
    float n, m, off;
    multiples(&p, cw, ch, bw, bh, &n, &m, &off);
    bool console = true;
    if (fw * p.w <= bw * p.k + 0.5f && fh * p.h <= bh * p.k + 0.5f) {
        float rn, rm, roff;
        multiples(&p, fw, fh, bw, bh, &rn, &rm, &roff);
        if (roff <= 1.15f || roff <= off) {
            console = false;
            n = rn;
            m = rm;
        }
    }
    whole_axis(W, n * (console ? cw : fw), p.l, p.w, bw, &out->frame[0], &out->frame[2], &out->sight[0],
               &out->sight[2]);
    whole_axis(H, m * (console ? ch : fh), p.t, p.h, bh, &out->frame[1], &out->frame[3], &out->sight[1],
               &out->sight[3]);
    return console;
}

void hle_fit_pixels(const float r[4], uint32_t w, uint32_t h, int32_t px[4])
{
    for (int i = 0; i < 4; i++) {
        const float n = (float)(i & 1 ? h : w);
        px[i] = (int32_t)ceilf((1.0f + clampf(r[i], -1.0f, 1.0f)) * 0.5f * n - 0.5f);
    }
}
