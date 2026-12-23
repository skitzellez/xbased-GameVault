/*
 * xbased front end — a player's controls on a picture of the Duke, the
 * console's own controller (#455): its silhouette (duke_art.h) in the
 * interface's colours, its parts drawn on it where the Duke has them (the
 * left stick over the d-pad, the face buttons with White and Black over
 * them, Back and Start under the middle, the triggers behind), each input
 * named beside it with a line to its place. The selected one lights up, and
 * so does whatever the player's own controller or keys press now, as the
 * game would get it. A sets one (a stick: its four ways in turn), X clears
 * it, Y sets them all in turn, View puts the defaults back; LB and RB change
 * the player. L3 and R3 held two seconds test the controls (#475), T on the
 * keyboard (#641): what's pressed lights up and nothing moves or changes,
 * till they're held again.
 */
#include "native/app/ui/dash_int.h"
#include "native/app/ui/input_map.h"
#include "native/app/ui/sbc.h"
#include "native/app/ui/sound.h"
#include "native/arcade/profiles.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#include "stb_image.h"

#include "native/app/ui/duke_art.h"

/* ------------------------------------------------------------ the picture */

/* The picture's units are its source's pixels: 1500 wide, the rows from
 * 130 (the triggers' tops) to 1370 (the handles' ends) */
#define DK_X0 0.0f
#define DK_Y0 130.0f
#define DK_CW 1500.0f
#define DK_CH 1240.0f

/* The parts: where they are (units) and how big */
static const float k_jewel[3] = {749, 593, 176};
static const float k_lstick[3] = {300, 556, 78}, k_rstick[3] = {1091, 873, 78};
static const float k_dpad[2] = {407, 870};
/* the buttons: ovals as the Duke's, their semi-axes across and along and
 * how far they lean (degrees, the top to the left: the face buttons and
 * White and Black lean as the Duke's do) */
static const struct { int input; float x, y, rx, ry, lean; UiColor c; const char *t; } k_btn[] = {
    {IM_Y, 1103, 487, 40, 56, 22.4f, {0xF0, 0xC0, 0x20, 0xFF}, "Y"},
    {IM_B, 1222, 546, 40, 56, 22.4f, {0xE0, 0x3A, 0x30, 0xFF}, "B"},
    {IM_X, 1099, 622, 40, 56, 22.4f, {0x30, 0x7C, 0xE8, 0xFF}, "X"},
    {IM_A, 1219, 683, 40, 56, 22.4f, {0x5E, 0xC8, 0x2C, 0xFF}, "A"},
    {IM_WHITE, 1157, 363, 28, 41, 20.4f, {0xE8, 0xEE, 0xE2, 0xFF}, NULL},
    {IM_BLACK, 1277, 425, 28, 41, 20.4f, {0x14, 0x16, 0x12, 0xFF}, NULL},
    {IM_BACK, 652, 996, 49, 34, 0, {0x16, 0x1E, 0x12, 0xFF}, "BACK"},
    {IM_START, 844, 996, 49, 34, 0, {0x16, 0x1E, 0x12, 0xFF}, "START"},
};
#define NBTN (int)(sizeof(k_btn) / sizeof(k_btn[0]))
static const float k_trig[2][4] = {{335, 140, 180, 90}, {985, 140, 180, 90}};   /* x, y, w, h */

/* ------------------------------------------------------------ the pictures, smooth */

static float clamp1(float v)
{
    return v < 0 ? 0 : v > 1 ? 1 : v;
}

static float sd_box(float px, float py, float cx, float cy, float hx, float hy, float r)
{
    const float qx = fabsf(px - cx) - hx + r, qy = fabsf(py - cy) - hy + r;
    const float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
    return sqrtf(ox * ox + oy * oy) + fminf(fmaxf(qx, qy), 0) - r;
}

/* a point's distance to a triangle's inside (negative in it), roughly: its edges' */
static float sd_tri(float px, float py, const float *t)
{
    float d = -1e9f;
    for (int i = 0; i < 3; i++) {
        const float ax = t[i * 2], ay = t[i * 2 + 1], bx = t[(i + 1) % 3 * 2], by = t[(i + 1) % 3 * 2 + 1];
        const float ex = bx - ax, ey = by - ay, l = sqrtf(ex * ex + ey * ey);
        /* the outward normal of a clockwise triangle (y down) */
        d = fmaxf(d, ((px - ax) * ey - (py - ay) * ex) / l);
    }
    return d;
}

static UiColor mixc(UiColor a, UiColor b, float t)
{
    return ui_mix(a, b, clamp1(t));
}

/* A part's picture, smooth at its own pixels: a rounded box w x h (r its
 * corners: w/2 a capsule or a circle) or the d-pad's cross (arm: its arms'
 * width, arrows on them), filled from top to bottom, a light near its top
 * left (shine), a rim of rim_px; a margin of 2 pixels round it */
enum { SP_BOX, SP_CROSS, SP_STICK, SP_OVAL };
static UiTex *sprite_at(int kind, float w, float h, float r, float arm, float lean, UiColor top, UiColor bot,
                        UiColor rim, float rim_px, float shine)
{
    /* an oval w x h leaning by `lean` degrees (its top to the left): its
     * canvas the box round it leaning */
    const float th = -lean * 3.14159265f / 180, ct = cosf(th), st = sinf(th);
    const float a = w / 2, b = h / 2;
    const float bw = kind == SP_OVAL ? 2 * sqrtf(a * a * ct * ct + b * b * st * st) : w;
    const float bh = kind == SP_OVAL ? 2 * sqrtf(a * a * st * st + b * b * ct * ct) : h;
    const int m = 2, W = (int)ceilf(bw) + 2 * m, H = (int)ceilf(bh) + 2 * m;
    uint8_t *px = calloc((size_t)W * H, 4);
    if (!px || W <= 0 || H <= 0) {
        free(px);
        return NULL;
    }
    const float cx = W / 2.0f, cy = H / 2.0f;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            const float fx = x + 0.5f, fy = y + 0.5f;
            float d;
            /* the point in the shape's own frame (an oval's leaning) */
            float lx = fx - cx, ly = fy - cy;
            if (kind == SP_OVAL) {
                const float rx = lx * ct + ly * st, ry = -lx * st + ly * ct;
                lx = rx;
                ly = ry;
                const float u = lx / a, v = ly / b, k = sqrtf(u * u + v * v);
                const float g = sqrtf((u / a) * (u / a) + (v / b) * (v / b));
                d = k > 1e-6f && g > 1e-9f ? (k - 1) * k / g : -fminf(a, b);
            } else if (kind == SP_CROSS) {
                d = fminf(sd_box(fx, fy, cx, cy, w / 2, arm / 2, r), sd_box(fx, fy, cx, cy, arm / 2, h / 2, r));
            } else {
                d = sd_box(fx, fy, cx, cy, w / 2, h / 2, r);
            }
            const float cov = clamp1(0.5f - d);
            if (cov <= 0) {
                continue;
            }
            UiColor c = mixc(top, bot, (fy - (cy - bh / 2)) / bh);
            const float sx = (lx + w * 0.16f) / (w * 0.42f), sy = (ly + h * 0.2f) / (h * 0.36f);
            const float s = clamp1(1 - sqrtf(sx * sx + sy * sy)) * shine;
            c = mixc(c, (UiColor){0xFF, 0xFF, 0xFF, 0xFF}, s * s);
            if (kind == SP_STICK) {
                /* its top: a darker hollow with a ring */
                const float dd = sqrtf((fx - cx) * (fx - cx) + (fy - cy) * (fy - cy)) - w * 0.31f;
                c = mixc(c, mixc(bot, (UiColor){0, 0, 0, 0xFF}, 0.45f), clamp1(0.5f - dd));
                c = mixc(c, rim, clamp1(1.0f - fabsf(dd)) * 0.7f);
            }
            if (kind == SP_CROSS) {
                /* the four arrows near the arms' ends */
                const float k = arm * 0.30f, o = w / 2 - arm * 0.45f;
                const float tr[4][6] = {
                    {cx - k, cy - o + k * 0.6f, cx, cy - o - k * 0.4f, cx + k, cy - o + k * 0.6f},
                    {cx + k, cy + o - k * 0.6f, cx, cy + o + k * 0.4f, cx - k, cy + o - k * 0.6f},
                    {cx - o + k * 0.6f, cy + k, cx - o - k * 0.4f, cy, cx - o + k * 0.6f, cy - k},
                    {cx + o - k * 0.6f, cy - k, cx + o + k * 0.4f, cy, cx + o - k * 0.6f, cy + k},
                };
                for (int i = 0; i < 4; i++) {
                    c = mixc(c, rim, clamp1(0.5f - sd_tri(fx, fy, tr[i])) * 0.9f);
                }
            }
            c = mixc(c, rim, clamp1(d + rim_px + 0.5f));
            uint8_t *o = px + ((size_t)y * W + x) * 4;
            o[0] = c.r;
            o[1] = c.g;
            o[2] = c.b;
            o[3] = (uint8_t)lrintf(cov * c.a);
        }
    }
    UiTex *t = ui_texture_rgba(px, W, H);
    free(px);
    return t;
}

static UiTex *sprite(int kind, float w, float h, float r, float arm, UiColor top, UiColor bot, UiColor rim,
                     float rim_px, float shine)
{
    return sprite_at(kind, w, h, r, arm, 0, top, bot, rim, rim_px, shine);
}

/* n values (stride sn apart) averaged down to m (stride dm apart): each
 * one the mean of the span of the source it covers */
static void area_1d(const float *s, int n, int sn, float *d, int m, int dm)
{
    const double k = (double)n / m;
    for (int i = 0; i < m; i++) {
        const double a = i * k, b = (i + 1) * k;
        int j = (int)a;
        double acc = 0;
        for (double x = a; x < b - 1e-9 && j < n; j++) {
            const double e = fmin(b, j + 1.0);
            acc += s[(size_t)j * sn] * (e - x);
            x = e;
        }
        d[(size_t)i * dm] = (float)(acc / k);
    }
}

/* a box blur of radius r over a w x h plane, in place (three of them: near a Gaussian's) */
static void blur(float *p, int w, int h, int r)
{
    float *t = malloc(sizeof(float) * (size_t)(w > h ? w : h));
    if (!t) {
        return;
    }
    for (int pass = 0; pass < 3; pass++) {
        for (int y = 0; y < h; y++) {
            float acc = 0;
            for (int x = -r; x <= r; x++) {
                acc += p[(size_t)y * w + (x < 0 ? 0 : x >= w ? w - 1 : x)];
            }
            for (int x = 0; x < w; x++) {
                t[x] = acc / (2 * r + 1);
                const int xo = x - r < 0 ? 0 : x - r, xi = x + r + 1 >= w ? w - 1 : x + r + 1;
                acc += p[(size_t)y * w + xi] - p[(size_t)y * w + xo];
            }
            memcpy(p + (size_t)y * w, t, sizeof(float) * (size_t)w);
        }
        for (int x = 0; x < w; x++) {
            float acc = 0;
            for (int y = -r; y <= r; y++) {
                acc += p[(size_t)(y < 0 ? 0 : y >= h ? h - 1 : y) * w + x];
            }
            for (int y = 0; y < h; y++) {
                t[y] = acc / (2 * r + 1);
                const int yo = y - r < 0 ? 0 : y - r, yi = y + r + 1 >= h ? h - 1 : y + r + 1;
                acc += p[(size_t)yi * w + x] - p[(size_t)yo * w + x];
            }
            for (int y = 0; y < h; y++) {
                p[(size_t)y * w + x] = t[y];
            }
        }
    }
    free(t);
}

/* the body's picture, w pixels wide: the silhouette's masks averaged down
 * to it, coloured as the interface (a dark green body lit at its rim, its
 * outline, seams and rings green, its hollows darker, a glow round it) */
static UiTex *make_body(int w)
{
    int sw, sh, sc;
    uint8_t *src = stbi_load_from_memory(k_duke_png, (int)sizeof(k_duke_png), &sw, &sh, &sc, 3);
    if (!src) {
        return NULL;
    }
    if (w > sw) {
        w = sw;
    }
    const int h = (int)((double)w * sh / sw + 0.5);
    /* the three masks (lines, hollows, body) as floats, across then down */
    float *plane = malloc(sizeof(float) * (size_t)sw * sh);
    float *across = malloc(sizeof(float) * (size_t)w * sh);
    float *m[3];
    for (int c = 0; c < 3; c++) {
        m[c] = malloc(sizeof(float) * (size_t)w * h);
    }
    uint8_t *px = malloc((size_t)w * h * 4);
    if (!plane || !across || !m[0] || !m[1] || !m[2] || !px) {
        free(plane);
        free(across);
        for (int c = 0; c < 3; c++) {
            free(m[c]);
        }
        free(px);
        stbi_image_free(src);
        return NULL;
    }
    for (int c = 0; c < 3; c++) {
        for (size_t i = 0; i < (size_t)sw * sh; i++) {
            plane[i] = src[i * 3 + c] / 255.0f;
        }
        for (int y = 0; y < sh; y++) {
            area_1d(plane + (size_t)y * sw, sw, 1, across + (size_t)y * w, w, 1);
        }
        for (int x = 0; x < w; x++) {
            area_1d(across + x, sh, w, m[c] + x, h, w);
        }
    }
    stbi_image_free(src);
    free(plane);
    free(across);
    /* the glow: the body blurred, outside it; the rim: inside its edge */
    float *glow = malloc(sizeof(float) * (size_t)w * h);
    if (glow) {
        memcpy(glow, m[2], sizeof(float) * (size_t)w * h);
        blur(glow, w, h, w / 160 + 2);
    }
    for (int y = 0; y < h; y++) {
        const float t = (float)y / h;
        const float fr = (0x19 + (0x08 - 0x19) * t) / 255.0f, fg = (0x2E + (0x13 - 0x2E) * t) / 255.0f,
                    fb = (0x13 + (0x06 - 0x13) * t) / 255.0f;
        for (int x = 0; x < w; x++) {
            const size_t i = (size_t)y * w + x;
            const float l = m[0][i], ho = m[1][i], b = m[2][i], g = glow ? glow[i] : b;
            float r = fr, gg = fg, bb = fb;
            const float rim = clamp1((b - g) * 2.2f) * 0.20f;
            r += (0x8C / 255.0f - r) * rim;
            gg += (0xF0 / 255.0f - gg) * rim;
            bb += (0x2A / 255.0f - bb) * rim;
            r += (0x03 / 255.0f - r) * ho * 0.9f;
            gg += (0x08 / 255.0f - gg) * ho * 0.9f;
            bb += (0x02 / 255.0f - bb) * ho * 0.9f;
            const float la = clamp1(l) * 0.95f;
            r += (0x8C / 255.0f - r) * la;
            gg += (0xF0 / 255.0f - gg) * la;
            bb += (0x2A / 255.0f - bb) * la;
            /* over the glow (green, outside the body) */
            const float ga = clamp1(g * 1.6f) * 0.32f * (1 - b);
            const float a = b + ga * (1 - b);
            if (a > 0) {
                r = (r * b + (0x8C / 255.0f) * ga * (1 - b)) / a;
                gg = (gg * b + (0xF0 / 255.0f) * ga * (1 - b)) / a;
                bb = (bb * b + (0x2A / 255.0f) * ga * (1 - b)) / a;
            }
            uint8_t *o = px + i * 4;
            o[0] = (uint8_t)lrintf(clamp1(r) * 255);
            o[1] = (uint8_t)lrintf(clamp1(gg) * 255);
            o[2] = (uint8_t)lrintf(clamp1(bb) * 255);
            o[3] = (uint8_t)lrintf(clamp1(a) * 255);
        }
    }
    free(glow);
    for (int c = 0; c < 3; c++) {
        free(m[c]);
    }
    UiTex *tex = ui_texture_rgba(px, w, h);
    free(px);
    return tex;
}

/* The pictures at one size (this screen's, the remapping's): the body and
 * its parts, each made smooth at its own pixels, idle and lit */
typedef struct {
    int w;                          /* the picture's width in pixels: 0 none */
    UiTex *body, *jewel;
    UiTex *btn[NBTN][2], *stick[2], *trig[2];
    UiTex *cross, *arm_v, *arm_h;   /* the d-pad, an arm of it lit */
} Pics;
static Pics g_pics[2];
static int g_pics_next;

static void pics_free(Pics *p)
{
    UiTex **all[] = {&p->body, &p->jewel, &p->stick[0], &p->stick[1], &p->trig[0], &p->trig[1], &p->cross,
                     &p->arm_v, &p->arm_h};
    for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        ui_texture_free(*all[i]);
        *all[i] = NULL;
    }
    for (int i = 0; i < NBTN; i++) {
        for (int k = 0; k < 2; k++) {
            ui_texture_free(p->btn[i][k]);
            p->btn[i][k] = NULL;
        }
    }
    p->w = 0;
}

static void gun_forget(void);

void pad_forget(void)
{
    for (int i = 0; i < 2; i++) {
        pics_free(&g_pics[i]);
    }
    gun_forget();
}

static UiColor dim(UiColor c, float k)
{
    return (UiColor){(uint8_t)(c.r * k), (uint8_t)(c.g * k), (uint8_t)(c.b * k), c.a};
}

/* the pictures for a picture w pixels wide: made the first time a size is shown */
static const Pics *pics(int w)
{
    for (int k = 0; k < 2; k++) {
        if (g_pics[k].w == w) {
            return &g_pics[k];
        }
    }
    Pics *p = &g_pics[g_pics_next];
    g_pics_next ^= 1;
    pics_free(p);
    p->w = w;
    const float s = w / DK_CW;     /* pixels a unit */
    p->body = make_body(w);
    const float jr = k_jewel[2] * s * 2;
    p->jewel = sprite(SP_BOX, jr, jr, jr / 2, 0, (UiColor){0x18, 0x4C, 0x06, 0xFF}, (UiColor){0x08, 0x22, 0x02, 0xFF},
                      ui_alpha(UI_GREEN, 0.8f), 1.5f, 0.35f);
    for (int i = 0; i < NBTN; i++) {
        const UiColor c = k_btn[i].c;
        const float bw = k_btn[i].rx * s * 2, bh = k_btn[i].ry * s * 2, r = fminf(bw, bh) / 2;
        const int in = k_btn[i].input;
        if (in <= IM_Y) {
            p->btn[i][0] = sprite_at(SP_OVAL, bw, bh, r, 0, k_btn[i].lean, dim(c, 0.62f), dim(c, 0.40f), dim(c, 0.30f), 1.6f, 0.35f);
            p->btn[i][1] = sprite_at(SP_OVAL, bw, bh, r, 0, k_btn[i].lean, ui_mix(c, UI_WHITE, 0.18f), dim(c, 0.85f),
                                  ui_mix(c, UI_WHITE, 0.55f), 2.0f, 0.55f);
        } else if (in == IM_WHITE) {
            p->btn[i][0] = sprite_at(SP_OVAL, bw, bh, r, 0, k_btn[i].lean, (UiColor){0xEE, 0xF2, 0xE8, 0xFF},
                                  (UiColor){0xA8, 0xB0, 0xA2, 0xFF}, (UiColor){0x5A, 0x62, 0x56, 0xFF}, 1.4f, 0.3f);
            p->btn[i][1] = sprite_at(SP_OVAL, bw, bh, r, 0, k_btn[i].lean, (UiColor){0xFF, 0xFF, 0xFF, 0xFF},
                                  (UiColor){0xD8, 0xFF, 0xB0, 0xFF}, UI_GREEN_HI, 2.0f, 0.4f);
        } else if (in == IM_BLACK) {
            p->btn[i][0] = sprite_at(SP_OVAL, bw, bh, r, 0, k_btn[i].lean, (UiColor){0x2C, 0x30, 0x2A, 0xFF},
                                  (UiColor){0x0C, 0x0E, 0x0A, 0xFF}, (UiColor){0x3E, 0x7A, 0x12, 0xFF}, 1.4f, 0.3f);
            p->btn[i][1] = sprite_at(SP_OVAL, bw, bh, r, 0, k_btn[i].lean, (UiColor){0x3A, 0x52, 0x30, 0xFF},
                                  (UiColor){0x16, 0x24, 0x10, 0xFF}, UI_GREEN_HI, 2.0f, 0.4f);
        } else {
            p->btn[i][0] = sprite_at(SP_OVAL, bw, bh, r, 0, k_btn[i].lean, (UiColor){0x24, 0x32, 0x1C, 0xFF},
                                  (UiColor){0x0E, 0x16, 0x0A, 0xFF}, UI_GREEN_DIM, 1.4f, 0.25f);
            p->btn[i][1] = sprite_at(SP_OVAL, bw, bh, r, 0, k_btn[i].lean, (UiColor){0x4C, 0xB0, 0x18, 0xFF},
                                  (UiColor){0x2A, 0x70, 0x0C, 0xFF}, UI_GREEN_HI, 2.0f, 0.35f);
        }
    }
    const float sd = k_lstick[2] * s * 2;
    p->stick[0] = sprite(SP_STICK, sd, sd, sd / 2, 0, (UiColor){0x1C, 0x2C, 0x16, 0xFF},
                         (UiColor){0x0C, 0x14, 0x0A, 0xFF}, UI_GREEN_DIM, 1.8f, 0.18f);
    p->stick[1] = sprite(SP_STICK, sd, sd, sd / 2, 0, (UiColor){0x2A, 0x5C, 0x12, 0xFF},
                         (UiColor){0x12, 0x30, 0x08, 0xFF}, UI_GREEN_HI, 2.2f, 0.25f);
    const float tw = k_trig[0][2] * s, th = k_trig[0][3] * s;
    p->trig[0] = sprite(SP_BOX, tw, th, 24 * s, 0, (UiColor){0x18, 0x26, 0x12, 0xFF}, (UiColor){0x0C, 0x14, 0x08, 0xFF},
                        UI_GREEN_DIM, 1.6f, 0.15f);
    p->trig[1] = sprite(SP_BOX, tw, th, 24 * s, 0, (UiColor){0x4C, 0xB0, 0x18, 0xFF}, (UiColor){0x2A, 0x70, 0x0C, 0xFF},
                        UI_GREEN_HI, 2.0f, 0.25f);
    const float ca = 200 * s, cw = 66 * s;
    p->cross = sprite(SP_CROSS, ca, ca, 8 * s, cw, (UiColor){0x20, 0x2E, 0x1A, 0xFF}, (UiColor){0x0E, 0x16, 0x0A, 0xFF},
                      UI_GREEN_DIM, 1.4f, 0.15f);
    p->arm_v = sprite(SP_BOX, cw, ca * 0.42f, 8 * s, 0, ui_alpha(UI_GREEN, 0.75f), ui_alpha(UI_GREEN_DIM, 0.75f),
                      UI_GREEN_HI, 1.6f, 0.0f);
    p->arm_h = sprite(SP_BOX, ca * 0.42f, cw, 8 * s, 0, ui_alpha(UI_GREEN, 0.75f), ui_alpha(UI_GREEN_DIM, 0.75f),
                      UI_GREEN_HI, 1.6f, 0.0f);
    return p;
}

/* a part's picture centred at (cx, cy), at its own pixels */
static void put(UiTex *t, float cx, float cy, float alpha)
{
    if (!t || alpha <= 0) {
        return;
    }
    float tw, th;
    ui_texture_size(t, &tw, &th);
    const float k = 1.0f / ui_scale();
    ui_image(t, cx - tw * k / 2, cy - th * k / 2, tw * k, th * k, alpha);
}

/* the picture's place on the screen: its left and top (the canvas's), its scale */
typedef struct {
    float x, y, s;
} Place;

static float PX(const Place *p, float ux)
{
    return p->x + (ux - DK_X0) * p->s;
}

static float PY(const Place *p, float uy)
{
    return p->y + (uy - DK_Y0) * p->s;
}

/* how lit each input is (0..1): the selected ones and those pressed now */
typedef struct {
    float on[IM_INPUTS];
    float lx, ly, rx, ry;   /* the sticks as the game gets them, -1..1, up positive */
    bool combo;             /* the test's: L3 and R3 held (the controller's own, or as bound), or T */
} Lit;

static float lit_max(const Lit *l, int a, int n)
{
    float m = 0;
    for (int i = a; i < a + n; i++) {
        m = fmaxf(m, l->on[i]);
    }
    return m;
}

/* The Duke at p, w pixels wide: its back (the triggers, the body, the
 * middle's orb), under the lines to its parts */
static void duke_back(const Place *p, const Lit *l, int w)
{
    const Pics *pc = pics(w);
    for (int t = 0; t < 2; t++) {
        const float on = l->on[t ? IM_RT : IM_LT];
        const float *k = k_trig[t];
        const float cx = PX(p, k[0] + k[2] / 2), cy = PY(p, k[1] + k[3] / 2);
        if (on > 0) {
            ui_glow(cx, cy - k[3] * p->s * 0.2f, k[2] * p->s * 0.8f, ui_alpha(UI_GREEN, 0.5f * on));
        }
        put(pc->trig[0], cx, cy, 1);
        put(pc->trig[1], cx, cy, on);
    }
    if (pc->body) {
        ui_image(pc->body, p->x, p->y, DK_CW * p->s, DK_CH * p->s, 1);
    }
    const float cx = PX(p, k_jewel[0]), cy = PY(p, k_jewel[1]), r = k_jewel[2] * p->s;
    ui_glow(cx, cy, r * 1.15f, ui_alpha((UiColor){0x50, 0xD0, 0x10, 0xFF}, 0.28f));
    put(pc->jewel, cx, cy, 1);
    const double t = ui_time();
    for (int i = 0; i < 3; i++) {
        const float rot = (float)(t * (0.4 + i * 0.25) + i * 1.1);
        ui_ring(cx, cy, r * (0.62f + i * 0.12f), r * (0.22f + i * 0.05f), rot, 1.5f,
                ui_alpha(UI_GREEN_HI, 0.55f - i * 0.12f));
    }
}

/* ... and its parts over them: the sticks moved as the game would get
 * them, the d-pad, the buttons; lit as l says */
static void duke_parts(const Place *p, const Lit *l, int w)
{
    const Pics *pc = pics(w);
    for (int s = 0; s < 2; s++) {
        const float *st = s ? k_rstick : k_lstick;
        const float on = fmaxf(lit_max(l, s ? IM_RUP : IM_LUP, 4), l->on[s ? IM_RS : IM_LS]);
        const float cx = PX(p, st[0] + (s ? l->rx : l->lx) * 16), cy = PY(p, st[1] - (s ? l->ry : l->ly) * 16);
        if (on > 0) {
            ui_glow(cx, cy, st[2] * p->s * 2.4f, ui_alpha(UI_GREEN, 0.45f * on));
        }
        put(pc->stick[0], cx, cy, 1);
        put(pc->stick[1], cx, cy, on);
    }
    {
        const float cx = PX(p, k_dpad[0]), cy = PY(p, k_dpad[1]), a = 100 * p->s;
        put(pc->cross, cx, cy, 1);
        static const float dir[4][2] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
        for (int i = 0; i < 4; i++) {
            const float on = l->on[IM_DUP + i];
            if (on <= 0) {
                continue;
            }
            const float ax = cx + dir[i][0] * a * 0.62f, ay = cy + dir[i][1] * a * 0.62f;
            ui_glow(ax, ay, a * 0.9f, ui_alpha(UI_GREEN, 0.5f * on));
            put(dir[i][0] ? pc->arm_h : pc->arm_v, ax, ay, on);
        }
    }
    const float pxs = p->s * ui_scale();     /* pixels a unit */
    for (int i = 0; i < NBTN; i++) {
        const float on = l->on[k_btn[i].input];
        const float cx = PX(p, k_btn[i].x), cy = PY(p, k_btn[i].y);
        const bool face = k_btn[i].input <= IM_Y;
        if (on > 0) {
            ui_glow(cx, cy, fmaxf(k_btn[i].rx, k_btn[i].ry) * p->s * 2.4f,
                    ui_alpha(face ? k_btn[i].c : UI_GREEN, 0.55f * on));
        }
        put(pc->btn[i][0], cx, cy, 1);
        put(pc->btn[i][1], cx, cy, on);
        const float fs = fminf(k_btn[i].rx, k_btn[i].ry) * p->s * 1.15f;
        if (face && k_btn[i].t) {
            ui_text(cx, cy - fs * 0.62f, k_btn[i].t, fs, UI_FONT_BOLD, ui_alpha(UI_WHITE, 0.8f + 0.2f * on),
                    UI_ALIGN_CENTER);
        } else if (k_btn[i].t && 30 * pxs >= 12) {
            /* BACK and START, printed over them (when big enough to read) */
            const float ls = 30 * p->s;
            ui_text(cx, cy - k_btn[i].ry * p->s - ls - 6 * p->s, k_btn[i].t, ls, UI_FONT_BOLD,
                    ui_alpha(UI_GREY, 0.85f), UI_ALIGN_CENTER);
        }
    }
}

/* ------------------------------------------------------------ the steering wheel (#556) */

/* A wheel's picture in the Duke's units (the same place on the screen):
 * the pedals under it, the paddles behind it, the rim on its spokes and its
 * top's mark turned as the steering is, the hub with its buttons */
#define WH_CX 750.0f
#define WH_CY 600.0f
#define WH_R 390.0f

static const struct {
    int input;
    float x, y, r;
    UiColor c;
    const char *t;
} k_wbtn[] = {
    {IW_Y, 880, 590, 25, {0xF0, 0xC0, 0x20, 0xFF}, "Y"},
    {IW_X, 832, 638, 25, {0x30, 0x7C, 0xE8, 0xFF}, "X"},
    {IW_B, 928, 638, 25, {0xE0, 0x3A, 0x30, 0xFF}, "B"},
    {IW_A, 880, 686, 25, {0x5E, 0xC8, 0x2C, 0xFF}, "A"},
    {IW_BACK, 705, 745, 19, {0x24, 0x32, 0x1C, 0xFF}, NULL},
    {IW_START, 795, 745, 19, {0x24, 0x32, 0x1C, 0xFF}, NULL},
    {IW_WHITE, 715, 862, 21, {0xE8, 0xEE, 0xE2, 0xFF}, NULL},
    {IW_BLACK, 785, 862, 21, {0x2C, 0x30, 0x2A, 0xFF}, NULL},
};
#define NWBTN (int)(sizeof(k_wbtn) / sizeof(k_wbtn[0]))
static const float k_wdpad[2] = {620, 638};
static const float k_paddle[2][4] = {{505, 470, 54, 140}, {995, 470, 54, 140}};    /* centre, size: down, up */
static const float k_pedal[2][4] = {{640, 1205, 130, 190}, {860, 1190, 110, 230}}; /* brake, gas */

_Static_assert(IW_INPUTS <= IM_INPUTS, "a wheel's inputs light in Lit");

static void wheel_draw(const Place *p, const Lit *l)
{
    const float s = p->s;
    const UiColor body = {0x19, 0x2E, 0x13, 0xFF}, deep = {0x0C, 0x16, 0x0A, 0xFF};
    /* the pedals: pushed, they go down a little */
    for (int i = 0; i < 2; i++) {
        const float *k = k_pedal[i];
        const float on = l->on[i ? IW_GAS : IW_BRAKE];
        const float w = k[2] * s, h = k[3] * s, x = PX(p, k[0]) - w / 2, y = PY(p, k[1] + on * 22) - h / 2;
        if (on > 0) {
            ui_glow(x + w / 2, y + h / 2, w * 1.3f, ui_alpha(UI_GREEN, 0.5f * on));
        }
        ui_round(x, y, w, h, 16 * s, on > 0 ? ui_mix(body, UI_GREEN_DIM, on) : body);
        ui_round_outline(x, y, w, h, 16 * s, on > 0 ? 2.2f : 1.4f, on > 0 ? UI_GREEN_HI : UI_GREEN_DIM);
        for (int r = 1; r < 6; r++) {
            ui_line(x + w * 0.22f, y + h * r / 6, x + w * 0.78f, y + h * r / 6, 1.2f,
                    ui_alpha(on > 0 ? UI_GREEN_HI : UI_GREEN_DIM, 0.7f));
        }
    }
    /* the paddles, behind the rim */
    for (int i = 0; i < 2; i++) {
        const float *k = k_paddle[i];
        const float on = l->on[i ? IW_GEAR_UP : IW_GEAR_DOWN];
        const float w = k[2] * s, h = k[3] * s, x = PX(p, k[0]) - w / 2, y = PY(p, k[1]) - h / 2;
        if (on > 0) {
            ui_glow(x + w / 2, y + h / 2, h * 0.8f, ui_alpha(UI_GREEN, 0.5f * on));
        }
        ui_round(x, y, w, h, w / 2, on > 0 ? ui_mix(deep, UI_GREEN_DIM, on) : deep);
        ui_round_outline(x, y, w, h, w / 2, on > 0 ? 2.2f : 1.4f, on > 0 ? UI_GREEN_HI : UI_GREEN_DIM);
        const float fs = 34 * s;
        ui_text(x + w / 2, y + h / 2 - fs * 0.62f, i ? "+" : "-", fs, UI_FONT_BOLD, on > 0 ? UI_GREEN_HI : UI_GREY,
                UI_ALIGN_CENTER);
    }
    /* the rim on its three spokes, turned (a quarter turn at full lock) */
    const float cx = PX(p, WH_CX), cy = PY(p, WH_CY), R = WH_R * s, t = 62 * s;
    const float ang = l->lx * 1.5707963f;
    const float steer = fmaxf(l->on[IW_STEER_L], l->on[IW_STEER_R]);
    if (steer > 0) {
        ui_glow(cx, cy, R * 1.25f, ui_alpha(UI_GREEN, 0.25f * steer));
    }
    static const float k_spoke[3] = {0, 3.1415927f, 1.5707963f};
    for (int i = 0; i < 3; i++) {
        const float a = k_spoke[i] + ang, c = cosf(a), sn = sinf(a);
        ui_line(cx + c * 60 * s, cy + sn * 60 * s, cx + c * R, cy + sn * R, 50 * s, body);
        ui_line(cx + c * 60 * s, cy + sn * 60 * s, cx + c * R, cy + sn * R, 1.2f, ui_alpha(UI_GREEN_DIM, 0.8f));
    }
    ui_ring(cx, cy, R, R, 0, t, body);
    ui_ring(cx, cy, R + t / 2, R + t / 2, 0, steer > 0 ? 2.4f : 1.8f,
            ui_alpha(steer > 0 ? UI_GREEN_HI : UI_GREEN, 0.9f));
    ui_ring(cx, cy, R - t / 2, R - t / 2, 0, 1.4f, ui_alpha(UI_GREEN_DIM, 0.9f));
    {
        const float a = -1.5707963f + ang, c = cosf(a), sn = sinf(a);
        ui_line(cx + c * (R - t / 2), cy + sn * (R - t / 2), cx + c * (R + t / 2), cy + sn * (R + t / 2), 16 * s,
                steer > 0 ? UI_GREEN_HI : UI_GREEN);
    }
    /* the hub */
    const float hx = PX(p, 540), hy = PY(p, 545), hw = 420 * s, hh = 240 * s;
    ui_round(hx, hy, hw, hh, 70 * s, body);
    ui_round_outline(hx, hy, hw, hh, 70 * s, 1.6f, ui_alpha(UI_GREEN, 0.7f));
    /* the d-pad */
    {
        const float dx = PX(p, k_wdpad[0]), dy = PY(p, k_wdpad[1]), a = 52 * s, arm = 34 * s;
        ui_round(dx - a, dy - arm / 2, 2 * a, arm, 6 * s, deep);
        ui_round(dx - arm / 2, dy - a, arm, 2 * a, 6 * s, deep);
        static const float k_dir[4][2] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
        for (int i = 0; i < 4; i++) {
            const float on = l->on[IW_UP + i];
            const float ax = dx + k_dir[i][0] * a * 0.6f, ay = dy + k_dir[i][1] * a * 0.6f;
            if (on > 0) {
                ui_glow(ax, ay, a, ui_alpha(UI_GREEN, 0.5f * on));
                ui_circle(ax, ay, arm * 0.42f, ui_alpha(UI_GREEN_HI, on));
            } else {
                ui_circle(ax, ay, arm * 0.16f, ui_alpha(UI_GREEN_DIM, 0.9f));
            }
        }
    }
    /* the buttons */
    for (int i = 0; i < NWBTN; i++) {
        const float on = l->on[k_wbtn[i].input];
        const float bx = PX(p, k_wbtn[i].x), by = PY(p, k_wbtn[i].y), r = k_wbtn[i].r * s;
        const bool face = k_wbtn[i].t != NULL;
        if (on > 0) {
            ui_glow(bx, by, r * 2.4f, ui_alpha(face ? k_wbtn[i].c : UI_GREEN, 0.55f * on));
        }
        const UiColor c = face ? (on > 0 ? ui_mix(k_wbtn[i].c, UI_WHITE, 0.2f) : dim(k_wbtn[i].c, 0.55f))
                               : (on > 0 ? ui_mix(k_wbtn[i].c, UI_GREEN, 0.6f) : k_wbtn[i].c);
        ui_circle(bx, by, r, c);
        ui_ring(bx, by, r, r, 0, on > 0 ? 2.0f : 1.3f, on > 0 ? UI_GREEN_HI : ui_alpha(UI_GREEN_DIM, 0.9f));
        if (face) {
            const float fs = r * 1.15f;
            ui_text(bx, by - fs * 0.62f, k_wbtn[i].t, fs, UI_FONT_BOLD, ui_alpha(UI_WHITE, 0.8f + 0.2f * on),
                    UI_ALIGN_CENTER);
        }
    }
}

/* ------------------------------------------------------------ a light gun */

/* A light gun from its side, its muzzle to the left: the body made smooth
 * at its own pixels (gun_body), the parts drawn on it, each where a gun
 * has it: the trigger in its guard, the reload's button under the barrel,
 * the face buttons on the front of the slide, Back, Start, White and Black
 * on its back, the d-pad under them and the thumbstick on the grip, where
 * the thumb rests; the sight out in front of the muzzle */
static const float k_grip[8] = {1000, 610, 1255, 610, 1355, 1195, 1120, 1205};    /* clockwise, rounded 30 */

/* a point's distance to a convex polygon's edge (negative inside), its n
 * points clockwise (y down) */
static float sd_poly(float px, float py, const float *pt, int n)
{
    float in = -1e9f, out = 1e9f;
    for (int i = 0; i < n; i++) {
        const float ax = pt[i * 2], ay = pt[i * 2 + 1], bx = pt[(i + 1) % n * 2], by = pt[(i + 1) % n * 2 + 1];
        const float ex = bx - ax, ey = by - ay, l2 = ex * ex + ey * ey;
        in = fmaxf(in, ((px - ax) * ey - (py - ay) * ex) / sqrtf(l2));
        const float t = clamp1(((px - ax) * ex + (py - ay) * ey) / l2);
        const float dx = px - ax - ex * t, dy = py - ay - ey * t;
        out = fminf(out, sqrtf(dx * dx + dy * dy));
    }
    return in <= 0 ? in : out;
}

/* the body at a point (units): its distance to the edge, negative inside */
static float gun_sd(float x, float y)
{
    float d = sd_box(x, y, 740, 455, 550, 112, 46);                         /* the slide */
    d = fminf(d, sd_box(x, y, 165, 455, 40, 78, 16));                       /* the muzzle */
    d = fminf(d, sd_box(x, y, 730, 333, 500, 16, 8));                       /* the rib along its top */
    d = fminf(d, sd_box(x, y, 250, 305, 14, 26, 5));                        /* the sights */
    d = fminf(d, sd_box(x, y, 1215, 303, 30, 26, 5));
    d = fminf(d, sd_box(x, y, 1125, 580, 165, 80, 8));                      /* the frame */
    d = fminf(d, sd_poly(x, y, k_grip, 4) - 30);                            /* the grip */
    d = fminf(d, fmaxf(fabsf(sd_box(x, y, 840, 690, 140, 105, 80)) - 15, 560 - y));  /* the trigger guard */
    d = fminf(d, sd_box(x, y, 440, 585, 105, 38, 22));                      /* the reload's housing */
    return d;
}

/* the body w pixels wide, coloured as the Duke's (a dark green body lit at
 * its rim, its outline green, a glow round it) */
static UiTex *make_gun(int w)
{
    const float s = w / DK_CW;
    const int h = (int)(DK_CH * s + 0.5f);
    uint8_t *px = malloc((size_t)w * h * 4);
    if (!px || h <= 0) {
        free(px);
        return NULL;
    }
    const float gw = w / 160.0f + 2;    /* the glow's and the rim's reach (pixels) */
    const UiColor top = {0x19, 0x2E, 0x13, 0xFF}, bot = {0x08, 0x13, 0x06, 0xFF}, hi = {0x8C, 0xF0, 0x2A, 0xFF};
    for (int y = 0; y < h; y++) {
        const UiColor fill = mixc(top, bot, (float)y / h);
        for (int x = 0; x < w; x++) {
            const float d = gun_sd((x + 0.5f) / s + DK_X0, (y + 0.5f) / s + DK_Y0) * s;
            const float b = clamp1(0.5f - d);
            UiColor c = mixc(fill, hi, d < 0 ? clamp1(1 + d / (gw * 1.5f)) * 0.20f : 0.20f);
            const float la = clamp1(1.2f - fabsf(d)) * 0.95f;     /* the outline */
            c = mixc(c, hi, la);
            const float ba = fmaxf(b, la);
            const float ga = d > 0 ? 0.32f * expf(-d / gw) : 0;     /* the glow, outside */
            const float a = ba + ga * (1 - ba);
            uint8_t *o = px + ((size_t)y * w + x) * 4;
            if (a <= 0) {
                memset(o, 0, 4);
                continue;
            }
            o[0] = (uint8_t)lrintf((c.r * ba + hi.r * ga * (1 - ba)) / a);
            o[1] = (uint8_t)lrintf((c.g * ba + hi.g * ga * (1 - ba)) / a);
            o[2] = (uint8_t)lrintf((c.b * ba + hi.b * ga * (1 - ba)) / a);
            o[3] = (uint8_t)lrintf(clamp1(a) * 255);
        }
    }
    UiTex *t = ui_texture_rgba(px, w, h);
    free(px);
    return t;
}

/* the body at this screen's size and the remapping's: made the first time a size is shown */
static struct {
    int w;
    UiTex *t;
} g_gbody[2];
static int g_gbody_next;

static void gun_forget(void)
{
    for (int i = 0; i < 2; i++) {
        ui_texture_free(g_gbody[i].t);
        g_gbody[i].t = NULL;
        g_gbody[i].w = 0;
    }
}

static UiTex *gun_body(int w)
{
    for (int i = 0; i < 2; i++) {
        if (g_gbody[i].w == w) {
            return g_gbody[i].t;
        }
    }
    const int i = g_gbody_next;
    g_gbody_next ^= 1;
    ui_texture_free(g_gbody[i].t);
    g_gbody[i].w = w;
    g_gbody[i].t = make_gun(w);
    return g_gbody[i].t;
}

static const struct {
    int input;
    float x, y, r;
    UiColor c;
    const char *t;
} k_gbtn[] = {
    {IG_Y, 560, 395, 30, {0xF0, 0xC0, 0x20, 0xFF}, "Y"},
    {IG_X, 500, 470, 30, {0x30, 0x7C, 0xE8, 0xFF}, "X"},
    {IG_B, 620, 470, 30, {0xE0, 0x3A, 0x30, 0xFF}, "B"},
    {IG_WHITE, 1170, 385, 24, {0xE8, 0xEE, 0xE2, 0xFF}, NULL},
    {IG_BLACK, 1250, 385, 24, {0x2C, 0x30, 0x2A, 0xFF}, NULL},
};
#define NGBTN (int)(sizeof(k_gbtn) / sizeof(k_gbtn[0]))
static const float k_gcaps[2][3] = {{965, 385, IG_BACK}, {1065, 385, IG_START}};   /* Back, Start: centre, input */
static const float k_gdpad[2] = {1120, 490}, k_gthumb[2] = {1160, 735}, k_gaim[2] = {70, 455};
static const float k_greload[4] = {440, 642, 130, 40};                               /* centre, size */
static const float k_gtrig[2] = {850, 605};                                         /* the trigger's pivot */

_Static_assert(IG_INPUTS <= IM_INPUTS, "a gun's inputs light in Lit");

/* The body and its seams, under the lines to its parts (w: its width in pixels) */
static void gun_back(const Place *p, int w)
{
    const float s = p->s;
    ui_image(gun_body(w), p->x, p->y, DK_CW * s, DK_CH * s, 1.0f);
    const UiColor seam = ui_alpha(UI_GREEN_DIM, 0.8f), ridge = ui_alpha(UI_GREEN_DIM, 0.45f);
    ui_line(PX(p, 205), PY(p, 383), PX(p, 205), PY(p, 527), 1.3f, seam);          /* the muzzle's */
    for (int i = 0; i < 3; i++) {
        const float y = 420 + i * 35;
        ui_line(PX(p, 140), PY(p, y), PX(p, 192), PY(p, y), 2.0f * s * 4, ui_alpha(UI_BLACK, 0.35f));
    }
    ui_line(PX(p, 975), PY(p, 567), PX(p, 1280), PY(p, 567), 1.3f, seam);         /* the slide's */
    /* the grip's ridges, across it as it leans */
    for (int i = 0; i < 5; i++) {
        const float y = 840 + i * 70, l = 1000 + (y - 610) * 120 / 595, r = 1255 + (y - 610) * 100 / 585;
        ui_line(PX(p, l + 20), PY(p, y), PX(p, r - 20), PY(p, y + 6), 1.2f, ridge);
    }
}

/* a round button: the face ones lettered, in their colours */
static void gun_button(float bx, float by, float r, UiColor col, const char *text, float on)
{
    const bool face = text != NULL;
    if (on > 0) {
        ui_glow(bx, by, r * 2.4f, ui_alpha(face ? col : UI_GREEN, 0.55f * on));
    }
    const UiColor c = face ? (on > 0 ? ui_mix(col, UI_WHITE, 0.2f) : dim(col, 0.55f))
                           : (on > 0 ? ui_mix(col, UI_GREEN, 0.6f) : col);
    ui_circle(bx, by, r, c);
    ui_ring(bx, by, r, r, 0, on > 0 ? 2.0f : 1.3f, on > 0 ? UI_GREEN_HI : ui_alpha(UI_GREEN_DIM, 0.9f));
    if (face) {
        const float fs = r * 1.15f;
        ui_text(bx, by - fs * 0.62f, text, fs, UI_FONT_BOLD, ui_alpha(UI_WHITE, 0.8f + 0.2f * on), UI_ALIGN_CENTER);
    }
}

/* The parts, over the lines: l->lx, ly the sight's push, rx, ry the thumbstick's */
static void gun_parts(const Place *p, const Lit *l)
{
    const float s = p->s;
    const UiColor body = {0x19, 0x2E, 0x13, 0xFF}, deep = {0x0C, 0x16, 0x0A, 0xFF};
    /* the trigger: a blade curving forward, pulled back round its pivot */
    {
        const float on = l->on[IG_TRIGGER], a = on * 0.32f, c = cosf(a), sn = sinf(a);
        static const float k_blade[5][2] = {{850, 610}, {858, 655}, {853, 700}, {836, 742}, {812, 768}};
        enum { N = 48 };
        float bx[N], by[N];
        for (int i = 0; i < N; i++) {
            const float t = i / (N - 1.0f) * 4, f = t - floorf(fminf(t, 3.999f));
            const int k = (int)fminf(t, 3.999f);
            const float ux = k_blade[k][0] + (k_blade[k + 1][0] - k_blade[k][0]) * f - k_gtrig[0];
            const float uy = k_blade[k][1] + (k_blade[k + 1][1] - k_blade[k][1]) * f - k_gtrig[1];
            bx[i] = PX(p, k_gtrig[0] + ux * c + uy * sn);
            by[i] = PY(p, k_gtrig[1] - ux * sn + uy * c);
        }
        if (on > 0) {
            ui_glow(bx[N / 2], by[N / 2], 90 * s, ui_alpha(UI_GREEN, 0.5f * on));
        }
        for (int pass = 0; pass < 2; pass++) {
            for (int i = 0; i < N; i++) {
                const float r = (15 - i * 4.5f / N) * s;
                ui_circle(bx[i], by[i], pass ? r : r + 1.6f,
                          pass ? (on > 0 ? ui_mix(body, UI_GREEN_DIM, on) : body)
                               : (on > 0 ? UI_GREEN_HI : UI_GREEN_DIM));
            }
        }
    }
    /* the reload's button under the barrel */
    {
        const float on = l->on[IG_RELOAD];
        const float w = k_greload[2] * s, h = k_greload[3] * s;
        const float x = PX(p, k_greload[0]) - w / 2, y = PY(p, k_greload[1] + on * 6) - h / 2;
        if (on > 0) {
            ui_glow(x + w / 2, y + h / 2, w * 0.9f, ui_alpha(UI_GREEN, 0.5f * on));
        }
        ui_round(x, y, w, h, h / 2, on > 0 ? ui_mix(deep, UI_GREEN_DIM, on) : deep);
        ui_round_outline(x, y, w, h, h / 2, on > 0 ? 2.2f : 1.4f, on > 0 ? UI_GREEN_HI : UI_GREEN_DIM);
    }
    /* Back and Start */
    for (int i = 0; i < 2; i++) {
        const float on = l->on[(int)k_gcaps[i][2]];
        const float w = 78 * s, h = 34 * s, x = PX(p, k_gcaps[i][0]) - w / 2, y = PY(p, k_gcaps[i][1]) - h / 2;
        if (on > 0) {
            ui_glow(x + w / 2, y + h / 2, w * 0.9f, ui_alpha(UI_GREEN, 0.5f * on));
        }
        ui_round(x, y, w, h, h / 2, on > 0 ? ui_mix(deep, UI_GREEN, 0.6f) : deep);
        ui_round_outline(x, y, w, h, h / 2, on > 0 ? 2.0f : 1.3f, on > 0 ? UI_GREEN_HI : UI_GREEN_DIM);
    }
    /* the buttons */
    for (int i = 0; i < NGBTN; i++) {
        gun_button(PX(p, k_gbtn[i].x), PY(p, k_gbtn[i].y), k_gbtn[i].r * s, k_gbtn[i].c, k_gbtn[i].t,
                   l->on[k_gbtn[i].input]);
    }
    /* the d-pad */
    {
        const float dx = PX(p, k_gdpad[0]), dy = PY(p, k_gdpad[1]), a = 62 * s, arm = 40 * s;
        ui_round(dx - a, dy - arm / 2, 2 * a, arm, 6 * s, deep);
        ui_round(dx - arm / 2, dy - a, arm, 2 * a, 6 * s, deep);
        ui_round_outline(dx - a, dy - arm / 2, 2 * a, arm, 6 * s, 1.2f, ui_alpha(UI_GREEN_DIM, 0.8f));
        ui_round_outline(dx - arm / 2, dy - a, arm, 2 * a, 6 * s, 1.2f, ui_alpha(UI_GREEN_DIM, 0.8f));
        ui_round(dx - arm / 2 + 1, dy - arm / 2 + 1, arm - 2, arm - 2, 4 * s, deep);
        static const float k_dir[4][2] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
        for (int i = 0; i < 4; i++) {
            const float on = l->on[IG_UP + i];
            const float ax = dx + k_dir[i][0] * a * 0.6f, ay = dy + k_dir[i][1] * a * 0.6f;
            if (on > 0) {
                ui_glow(ax, ay, a, ui_alpha(UI_GREEN, 0.5f * on));
                ui_circle(ax, ay, arm * 0.42f, ui_alpha(UI_GREEN_HI, on));
            } else {
                ui_circle(ax, ay, arm * 0.16f, ui_alpha(UI_GREEN_DIM, 0.9f));
            }
        }
    }
    /* the thumbstick, pushed as it is */
    {
        const float on = fmaxf(fmaxf(l->on[IG_TUP], l->on[IG_TDOWN]), fmaxf(l->on[IG_TLEFT], l->on[IG_TRIGHT]));
        const float cx = PX(p, k_gthumb[0]), cy = PY(p, k_gthumb[1]);
        const float kx = cx + l->rx * 20 * s, ky = cy - l->ry * 20 * s, r = 44 * s;
        ui_circle(cx, cy, 60 * s, deep);
        ui_ring(cx, cy, 60 * s, 60 * s, 0, 1.3f, ui_alpha(UI_GREEN_DIM, 0.9f));
        if (on > 0) {
            ui_glow(kx, ky, r * 2.2f, ui_alpha(UI_GREEN, 0.5f * on));
        }
        ui_circle(kx, ky, r, on > 0 ? ui_mix(body, UI_GREEN_DIM, on) : body);
        ui_ring(kx, ky, r, r, 0, on > 0 ? 2.2f : 1.5f, on > 0 ? UI_GREEN_HI : UI_GREEN_DIM);
        ui_ring(kx, ky, r * 0.6f, r * 0.6f, 0, 1.2f, ui_alpha(on > 0 ? UI_GREEN_HI : UI_GREEN_DIM, 0.7f));
    }
    /* the sight in front of the muzzle, moved the way it's pushed */
    {
        const float on = fmaxf(fmaxf(l->on[IG_AIM_UP], l->on[IG_AIM_DOWN]),
                               fmaxf(l->on[IG_AIM_LEFT], l->on[IG_AIM_RIGHT]));
        const float cx = PX(p, k_gaim[0] + l->lx * 26), cy = PY(p, k_gaim[1] - l->ly * 26), r = 30 * s;
        const UiColor c = on > 0 ? UI_GREEN_HI : ui_alpha(UI_GREEN, 0.75f);
        const float t = on > 0 ? 2.4f : 1.6f;
        if (on > 0) {
            ui_glow(cx, cy, r * 2.4f, ui_alpha(UI_GREEN, 0.5f * on));
        }
        ui_ring(cx, cy, r, r, 0, t, c);
        ui_line(cx - r * 1.55f, cy, cx - r * 0.55f, cy, t, c);
        ui_line(cx + r * 0.55f, cy, cx + r * 1.55f, cy, t, c);
        ui_line(cx, cy - r * 1.55f, cx, cy - r * 0.55f, t, c);
        ui_line(cx, cy + r * 0.55f, cx, cy + r * 1.55f, t, c);
        ui_circle(cx, cy, t * 0.9f, c);
    }
}

/* ------------------------------------------------------------ the names */

/* An input's name beside the picture: one input, a stick's four ways (a
 * wheel's d-pad's), a wheel's steering (its two ways), or a wheel's row of
 * its own */
typedef struct {
    int input;
    int ways;           /* 4: input's up, down, left, right; 2: left, right; 0: a row of its own */
    float x, y;         /* where its line ends (units); x < 0: none */
} Item;
#define IT_DEGREES 900  /* a wheel's degrees for a full turn in the game */
#define IT_TEST 901     /* a wheel's test (a wheel has no L3 and R3) */

/* the columns, top to bottom as their parts are on the Duke */
static const Item k_left[] = {
    {IM_LT, 1, 425, 180}, {IM_LUP, 4, 300, 556}, {IM_LS, 1, 300, 556}, {IM_DUP, 1, 407, 800},
    {IM_DLEFT, 1, 337, 870}, {IM_DRIGHT, 1, 477, 870}, {IM_DDOWN, 1, 407, 940}, {IM_BACK, 1, 652, 996},
    {IM_PRESS, 1, -1, 0},
};
static const Item k_right[] = {
    {IM_RT, 1, 1075, 180}, {IM_WHITE, 1, 1157, 363}, {IM_BLACK, 1, 1277, 425}, {IM_Y, 1, 1103, 487},
    {IM_B, 1, 1222, 546}, {IM_X, 1, 1099, 622}, {IM_A, 1, 1219, 683}, {IM_RUP, 4, 1091, 873},
    {IM_RS, 1, 1091, 873}, {IM_START, 1, 844, 996},
};
/* ... and on a wheel (the last rows only for a wheel itself) */
static const Item k_wleft[] = {
    {IW_GEAR_DOWN, 1, 505, 470}, {IW_STEER_L, 2, 360, 600}, {IW_UP, 4, 620, 638}, {IW_BACK, 1, 705, 745},
    {IW_WHITE, 1, 715, 862}, {IW_BRAKE, 1, 640, 1205}, {IT_DEGREES, 0, -1, 0},
};
static const Item k_wright[] = {
    {IW_GEAR_UP, 1, 995, 470}, {IW_Y, 1, 880, 590}, {IW_X, 1, 832, 638}, {IW_B, 1, 928, 638},
    {IW_A, 1, 880, 686}, {IW_START, 1, 795, 745}, {IW_BLACK, 1, 785, 862}, {IW_GAS, 1, 860, 1190},
    {IT_TEST, 0, -1, 0},
};
/* ... and on a light gun: its front, its back */
static const Item k_gleft[] = {
    {IG_AIM_UP, 4, 70, 455}, {IG_Y, 1, 560, 395}, {IG_X, 1, 500, 470}, {IG_B, 1, 620, 470},
    {IG_RELOAD, 1, 440, 642}, {IG_TRIGGER, 1, 838, 700},
};
static const Item k_gright[] = {
    {IG_BACK, 1, 965, 385}, {IG_START, 1, 1065, 385}, {IG_WHITE, 1, 1170, 385}, {IG_BLACK, 1, 1250, 385},
    {IG_UP, 4, 1120, 490}, {IG_TUP, 4, 1160, 735},
};
#define NL (int)(sizeof(k_left) / sizeof(k_left[0]))
#define NR (int)(sizeof(k_right) / sizeof(k_right[0]))
#define NWL (int)(sizeof(k_wleft) / sizeof(k_wleft[0]))
#define NWR (int)(sizeof(k_wright) / sizeof(k_wright[0]))
#define NGL (int)(sizeof(k_gleft) / sizeof(k_gleft[0]))
#define NGR (int)(sizeof(k_gright) / sizeof(k_gright[0]))

/* What the screen shows now: the Duke's inputs, a wheel's or a light gun's
 * (g_set, as D.remap_set has them; Steel Battalion's controller's page is
 * its own), the wheel whose own elements they are (g_wk; -1: a gamepad and
 * keys), and the columns */
enum { SET_DUKE, SET_WHEEL, SET_SBC, SET_GUN };
static int g_set;
static int g_wk = -1;
static const Item *g_col[2];
static int g_ncol[2];

static void set_columns(void)
{
    if (g_set == SET_GUN) {
        g_col[0] = k_gleft;
        g_col[1] = k_gright;
        g_ncol[0] = NGL;
        g_ncol[1] = NGR;
        return;
    }
    const bool w = g_set == SET_WHEEL;
    g_col[0] = w ? k_wleft : k_left;
    g_col[1] = w ? k_wright : k_right;
    g_ncol[0] = !w ? NL : g_wk >= 0 ? NWL : NWL - 1;
    g_ncol[1] = !w ? NR : g_wk >= 0 ? NWR : NWR - 1;
}

static const char *item_label(const Item *it)
{
    /* a Chihiro game's Back: its coin (jvs.c, #665) */
    const bool coin = NC_ARC_IS_ID(dash_seen_title()) &&
                      (g_set == SET_GUN     ? it->ways != 4 && it->input == IG_BACK
                       : g_set == SET_WHEEL ? it->input == IW_BACK
                                            : it->ways != 4 && it->input == IM_BACK);
    if (coin) {
        return T(S_IN_BACK_COIN);
    }
    if (g_set == SET_GUN) {
        return it->ways != 4         ? im_gun_label(it->input)
               : it->input == IG_UP  ? T(S_IN_DPAD)
               : it->input == IG_TUP ? T(S_G_THUMB)
                                     : T(S_G_AIM);
    }
    if (g_set == SET_WHEEL) {
        return it->input == IT_DEGREES ? T(S_W_DEGREES)
               : it->input == IT_TEST  ? T(S_W_TEST)
               : it->ways == 2         ? T(S_W_STEER)
               : it->ways == 4         ? T(S_IN_DPAD)
                                       : im_wheel_label(it->input);
    }
    if (it->ways == 4) {
        return T(it->input == IM_LUP ? S_IN_LSTICK : S_IN_RSTICK);
    }
    return im_input_label(it->input);
}

static void binding_parts(const Config *c, int input, char *k, size_t kn, char *pd, size_t pn)
{
    if (g_set == SET_WHEEL) {
        im_wbinding_parts(c, D.player, g_wk, input, k, kn, pd, pn);
    } else if (g_set == SET_GUN) {
        im_gbinding_parts(c, D.player, input, k, kn, pd, pn);
    } else {
        im_binding_parts(c, D.player, input, k, kn, pd, pn);
    }
}

/* the keys beside the elements: not on an Xbox without a keyboard, not for a wheel's own */
static bool keys_shown(void)
{
    return im_keyboard() && !(g_set == SET_WHEEL && g_wk >= 0);
}

/* "key  ·  element": a stick's four keys (up, left, down, right: WASD) and
 * its stick's name when its four ways are that stick's own */
static void item_value(const Config *c, const Item *it, char *out, size_t n)
{
    char k[48], pd[48];
    if (it->input == IT_DEGREES) {
        snprintf(out, n, "%d°", im_wheel_degrees(c, g_wk));
        return;
    }
    if (it->input == IT_TEST) {
        snprintf(out, n, "%s", pad_testing() ? T(S_ON) : "");
        return;
    }
    if (it->ways == 1 && g_set == SET_GUN) {
        /* (an unbound side, "-", left out where the other has one) */
        binding_parts(c, it->input, k, sizeof(k), pd, sizeof(pd));
        const bool kn = keys_shown() && strcmp(k, "-"), pn = strcmp(pd, "-") != 0;
        if (kn && pn) {
            snprintf(out, n, "%s  ·  %s", k, pd);
        } else {
            snprintf(out, n, "%s", kn ? k : pd);
        }
        return;
    }
    if (it->ways == 1) {
        binding_parts(c, it->input, k, sizeof(k), pd, sizeof(pd));
        /* its mode (#543) after it, where it has one */
        const int md = g_set != SET_DUKE ? IM_MODE_NORMAL : im_mode(c, D.player, it->input);
        const char *ms = md == IM_MODE_TOGGLE ? T(S_MODE_TOGGLE) : md == IM_MODE_HOLD ? T(S_MODE_HOLD) : "";
        if (keys_shown()) {
            snprintf(out, n, "%s  ·  %s%s%s", k, pd, md ? "  ·  " : "", ms);
        } else {
            snprintf(out, n, "%s%s%s", pd, md ? "  ·  " : "", ms);
        }
        return;
    }
    static const int k_order[4] = {0, 2, 1, 3};     /* up left down right; a wheel's steering: left right */
    char keys[96] = "", pads[160] = "";
    bool any_key = false;
    for (int i = 0; i < it->ways; i++) {
        binding_parts(c, it->input + (it->ways == 4 ? k_order[i] : i), k, sizeof(k), pd, sizeof(pd));
        snprintf(keys + strlen(keys), sizeof(keys) - strlen(keys), "%s%s", i ? " " : "", k);
        snprintf(pads + strlen(pads), sizeof(pads) - strlen(pads), "%s%s", i ? " " : "", pd);
        any_key |= strcmp(k, "-") != 0;
    }
    if (g_set == SET_WHEEL) {
        /* the steering one axis's, the d-pad one hat's: its name */
        im_wgroup_name(c, D.player, g_wk, it->input, pads, sizeof(pads));
    } else if (g_set == SET_GUN) {
        /* a stick's four ways, the d-pad's four buttons: its name */
        int pe[4];
        for (int i = 0; i < 4; i++) {
            pe[i] = im_gbinding_pad(c, D.player, it->input + i);
        }
        for (int st = 0; st < 2; st++) {
            const int ax = 1000 + st * 4;
            if (pe[0] == ax + 3 && pe[1] == ax + 2 && pe[2] == ax + 1 && pe[3] == ax) {
                snprintf(pads, sizeof(pads), "%s", T(st ? S_IN_RSTICK : S_IN_LSTICK));
            }
        }
        if (pe[0] == 1 + SDL_GAMEPAD_BUTTON_DPAD_UP && pe[1] == 1 + SDL_GAMEPAD_BUTTON_DPAD_DOWN &&
            pe[2] == 1 + SDL_GAMEPAD_BUTTON_DPAD_LEFT && pe[3] == 1 + SDL_GAMEPAD_BUTTON_DPAD_RIGHT) {
            snprintf(pads, sizeof(pads), "%s", T(S_IN_DPAD));
        }
        if (!any_key || !keys_shown()) {
            snprintf(out, n, "%s", pads);
            return;
        }
    } else {
        /* the axes of one stick each way as a stick's own: its name */
        int pe[4];
        for (int i = 0; i < 4; i++) {
            pe[i] = im_binding_pad(c, D.player, it->input + i);
        }
        for (int s = 0; s < 2; s++) {
            const int ax = 1000 + s * 4;    /* the stick's X axis, Y the next: up Y-, down Y+, left X-, right X+ */
            if (pe[0] == ax + 3 && pe[1] == ax + 2 && pe[2] == ax + 1 && pe[3] == ax) {
                snprintf(pads, sizeof(pads), "%s", T(s ? S_IN_RSTICK : S_IN_LSTICK));
            }
        }
    }
    if (keys_shown()) {
        snprintf(out, n, "%s  ·  %s", keys, pads);
    } else {
        snprintf(out, n, "%s", pads);
    }
}

/* ------------------------------------------------------------ the live input */

static void read_lit(Lit *l)
{
    memset(l, 0, sizeof(*l));
    ImMap m;
    im_resolve(&m, &D.global, D.editing_game ? &D.game : NULL);
    const int p = D.player, dev = m.device[p];
    const bool kb = dev == IM_DEV_KEYBOARD || (p == 0 && dev == 0);
    SDL_Gamepad *pad = dash_player_pad(p, dev);
    const bool *keys = kb ? SDL_GetKeyboardState(NULL) : NULL;
    if (!keys && !pad && g_wk < 0) {
        return;
    }
    /* The keyboard's is T, held: the keys a player put the stick clicks on
     * may be the menu's own (C and V: V put the defaults back first, #641).
     * A controller's, its own L3 and R3 or the buttons bound to them. */
    l->combo = (pad && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_STICK) &&
                SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_STICK)) ||
               (keys && keys[SDL_SCANCODE_T]);
    if (pad && !l->combo && g_set == SET_DUKE) {
        ImPad o;
        im_read_mouse(&m, p, NULL, pad, false, &o);
        l->combo = (o.buttons >> 6 & 1) && (o.buttons >> 7 & 1);   /* (IM_LS, IM_RS as k_bits has them) */
    }
    if (g_set == SET_GUN) {
        /* (the mouse's buttons the keyboard's player's: its trigger and reload) */
        float v[IG_INPUTS];
        im_gun_inputs(&m, p, keys, pad, kb ? SDL_GetMouseState(NULL, NULL) : 0, v);
        for (int i = 0; i < IG_INPUTS; i++) {
            l->on[i] = v[i];
        }
        l->lx = v[IG_AIM_RIGHT] - v[IG_AIM_LEFT];
        l->ly = v[IG_AIM_UP] - v[IG_AIM_DOWN];
        l->rx = v[IG_TRIGHT] - v[IG_TLEFT];
        l->ry = v[IG_TUP] - v[IG_TDOWN];
        return;
    }
    if (g_set == SET_WHEEL) {
        float v[IW_INPUTS], steer;
        im_wheel_inputs(&m, p, g_wk, keys, pad, false, v, &steer);
        for (int i = 0; i < IW_INPUTS; i++) {
            l->on[i] = v[i];
        }
        l->lx = steer;
        return;
    }
    ImPad o;
    im_read_mouse(&m, p, keys, pad, false, &o);
    for (int i = 0; i < 8; i++) {
        l->on[IM_A + i] = o.analog[i] / 255.0f;
    }
    static const int k_bits[8] = {IM_DUP, IM_DDOWN, IM_DLEFT, IM_DRIGHT, IM_START, IM_BACK, IM_LS, IM_RS};
    for (int b = 0; b < 8; b++) {
        l->on[k_bits[b]] = (o.buttons >> b) & 1 ? 1.0f : 0.0f;
    }
    l->lx = o.lx / 32767.0f;
    l->ly = o.ly / 32767.0f;
    l->rx = o.rx / 32767.0f;
    l->ry = o.ry / 32767.0f;
    const float dz = 0.25f;
    l->on[IM_LUP] = l->ly > dz;
    l->on[IM_LDOWN] = l->ly < -dz;
    l->on[IM_LLEFT] = l->lx < -dz;
    l->on[IM_LRIGHT] = l->lx > dz;
    l->on[IM_RUP] = l->ry > dz;
    l->on[IM_RDOWN] = l->ry < -dz;
    l->on[IM_RLEFT] = l->rx < -dz;
    l->on[IM_RRIGHT] = l->rx > dz;
}

/* ------------------------------------------------------------ the screen */

/* the layout for this screen size: the picture between two columns */
typedef struct {
    Place pic;
    float colw, lx, rx, top, row_h;
    int tex_w;
} Layout;

static void layout(Layout *L, float top)
{
    const float W = ui_w(), H = ui_h();
    const float margin = W < 1100 ? 36 : 56, gap = 22;
    L->top = top;
    const float bottom = H - 86;
    /* the picture as wide as the columns leave, as tall as the rows */
    float pw = W - 2 * margin - 2 * gap - 2 * 250;
    pw = fminf(pw, (bottom - L->top + 10) * DK_CW / DK_CH);
    pw = pw > 560 ? 560 : pw < 280 ? 280 : pw;
    L->colw = (W - 2 * margin - 2 * gap - pw) / 2;
    L->lx = margin;
    L->rx = W - margin - L->colw;
    L->row_h = fminf(48, (bottom - L->top) / (float)NR);
    const float s = pw / DK_CW;
    const float ph = DK_CH * s;
    L->pic.s = s;
    L->pic.x = margin + L->colw + gap;
    L->pic.y = L->top + ((bottom - L->top) - ph) / 2;
    L->tex_w = (int)(pw * ui_scale() + 0.5f);
}

static float item_on(const Item *it, const Lit *lit)
{
    float on = 0;
    for (int i = 0; i < it->ways; i++) {
        on = fmaxf(on, lit->on[it->input + i]);
    }
    return on;
}

/* a name's line: out of its row, along to the picture's edge, to its part
 * (under the parts) */
static void draw_line(const Layout *L, const Item *it, bool right, int row, bool sel, const Lit *lit)
{
    if (it->x < 0) {
        return;
    }
    const float x = right ? L->rx : L->lx, y = L->top + row * L->row_h, w = L->colw, h = L->row_h - 4;
    const float on = item_on(it, lit);
    const float ly = y + h / 2, sx = right ? x - 10 : x + w + 10;
    const float ex = PX(&L->pic, it->x), ey = PY(&L->pic, it->y);
    const float bx = right ? fmaxf(ex + 26, PX(&L->pic, 1500) - 6) : fminf(ex - 26, PX(&L->pic, 0) + 6);
    const float a = sel ? 0.95f : on > 0 ? 0.7f : 0.13f;
    const UiColor lc = ui_alpha(sel || on > 0 ? UI_GREEN_HI : UI_GREEN, a);
    ui_line(sx, ly, bx, ly, sel ? 2.0f : 1.2f, lc);
    ui_line(bx, ly, ex, ey, sel ? 2.0f : 1.2f, lc);
}

/* one name: its row (selected: the list's highlight) */
static bool draw_item(const Layout *L, const Config *c, const Item *it, bool right, int row, bool sel, const Lit *lit)
{
    const float x = right ? L->rx : L->lx, y = L->top + row * L->row_h, w = L->colw, h = L->row_h - 2;
    const bool over = D.in.mx >= x && D.in.mx < x + w && D.in.my >= y && D.in.my < y + h;
    const float on = item_on(it, lit);
    if (sel) {
        const float pulse = 0.75f + 0.25f * sinf((float)ui_time() * 4);
        ui_round(x - 6, y - 1, w + 12, h, 8, ui_alpha(UI_GREEN, 0.22f * pulse));
        ui_round_outline(x - 6, y - 1, w + 12, h, 8, 2, ui_alpha(UI_GREEN_HI, 0.8f * pulse));
        ui_rect(right ? x + w + 2 : x - 6, y + 6, 4, h - 12, UI_GREEN_HI);
    } else if (on > 0) {
        ui_round(x - 6, y - 1, w + 12, h, 8, ui_alpha(UI_GREEN, 0.12f * on));
    }
    char val[200];
    item_value(c, it, val, sizeof(val));
    if (sel && it->input == IT_DEGREES) {
        char v2[200];
        snprintf(v2, sizeof(v2), "<  %s  >", val);
        memcpy(val, v2, sizeof(val));
    }
    const int align = right ? UI_ALIGN_LEFT : UI_ALIGN_RIGHT;
    const float tx = right ? x + 8 : x + w - 8, fs1 = L->row_h >= 44 ? 17 : 15, fs2 = L->row_h >= 44 ? 21 : 19;
    ui_text_fit(tx, y + 1, item_label(it), fs1, sel ? UI_FONT_BOLD : UI_FONT_REGULAR, sel ? UI_WHITE : UI_GREY, align,
                w - 16);
    ui_text_fit(tx, y + fs1 + 2, val, fs2, sel ? UI_FONT_BOLD : UI_FONT_REGULAR,
                sel || on > 0 ? UI_GREEN_HI : UI_GREEN, align, w - 16);
    return over;
}

/* the remapping: these inputs one after another (scr_remap goes through
 * them), the set shown's */
static void remap_queue(const int *inputs, int n)
{
    D.remap_qn = n < (int)(sizeof(D.remap_queue) / sizeof(D.remap_queue[0])) ? n
                                                                                 : (int)(sizeof(D.remap_queue) /
                                                                                         sizeof(D.remap_queue[0]));
    memcpy(D.remap_queue, inputs, sizeof(int) * (size_t)D.remap_qn);
    D.remap_qi = 0;
    D.remap_last_key = 0;
    D.remap_last_pad = -1;
    D.remap_second = false;
    D.remap_target = D.remap_queue[0];
    D.remap_since = ui_time();
    D.remap_set = g_set;
    D.remap_wheel = g_set == SET_WHEEL ? g_wk : -1;
    dash_push(SCR_REMAP);
}

/* a wheel's inputs as its guided setup asks for them: the steering, the
 * pedals, then the buttons */
static void remap_wheel_all(void)
{
    static const int k_all[IW_INPUTS] = {IW_STEER_R, IW_STEER_L, IW_GAS,   IW_BRAKE, IW_A,       IW_B,
                                         IW_X,       IW_Y,       IW_BLACK, IW_WHITE, IW_START,   IW_BACK,
                                         IW_UP,      IW_DOWN,    IW_LEFT,  IW_RIGHT, IW_GEAR_UP, IW_GEAR_DOWN};
    remap_queue(k_all, IW_INPUTS);
}

/* the wheels whose guided setup opened by itself this run: once each
 * (cancelled, Y starts it again) */
static bool setup_asked(int k)
{
    static char asked[8][12];
    char m[12];
    wh_model(k, m, sizeof(m));
    for (int i = 0; i < 8; i++) {
        if (!strcmp(asked[i], m)) {
            return true;
        }
        if (!asked[i][0]) {
            snprintf(asked[i], sizeof(asked[i]), "%s", m);
            return false;
        }
    }
    return true;
}

/* The test (#475): on while the screen shows (a visit's), L3 and R3 held
 * TEST_HOLD seconds turn it on or off, once a hold (a wheel's: its row on,
 * Back or Esc off) */
#define TEST_HOLD 2.0
static bool g_test, g_hold_done;
static double g_hold_t, g_seen_t;

bool pad_testing(void)
{
    return g_test && ui_time() - g_seen_t < 0.5;
}

/* the combination's glyph: the sticks' clicks, or the keyboard's T */
static void combo_glyph(const Config *c, char *out, size_t n)
{
    (void)c;
    snprintf(out, n, "%s", D.in.pad ? "L3 + R3" : "T");
}

static bool g_sbcp;     /* Steel Battalion's controller's page shown */

static void reset_yes(Dash *d)
{
    (void)d;
    /* (a game's: its own gone, the global ones again) */
    if (D.editing_game && !im_custom(&D.game)) {
        /* none of its own */
    } else if (g_sbcp) {
        im_sclear(dash_pad_edit(), D.player);
    } else if (g_set == SET_WHEEL) {
        im_wclear(dash_pad_edit(), D.player, g_wk);
    } else if (g_set == SET_GUN) {
        im_gclear(dash_pad_edit(), D.player);
    } else {
        im_clear_map(dash_pad_edit(), D.player);
    }
    if (D.editing_game) {
        im_custom_tidy(&D.game);
    }
    dash_save_cfg();
}

/* ---- the rows over the picture: the device, what the console sees, whose controls are shown */

enum { TOP_DEVICE, TOP_KIND, TOP_VIEW };
static const enum UiStr k_top_label[3] = {S_DEVICE, S_KIND, S_VIEW_OF};

/* A game's controls as its screens show them: the global ones, its own over
 * them (#404); what's changed on them the game's own, which that turns on */
static Config g_shown;

const Config *dash_pad_shown(void)
{
    if (!D.editing_game) {
        return &D.global;
    }
    im_merge(&g_shown, &D.global, &D.game);
    return &g_shown;
}

Config *dash_pad_edit(void)
{
    if (!D.editing_game) {
        return &D.global;
    }
    if (!im_custom(&D.game)) {
        im_custom_set(&D.game, true);
    }
    return &D.game;
}

/* a player's device on these screens: the game's own over the global one */
static int device_shown(int p)
{
    return im_device_for(&D.global, D.editing_game ? &D.game : NULL, p);
}

void dash_device_text(int p, char *out, size_t n)
{
    if (D.editing_game && !im_device_own(&D.game, p)) {
        char g[96];
        im_device_name(&D.global, p, g, sizeof(g));
        snprintf(out, n, "%s (%s)", T(S_DEFAULT_GLOBAL), g);
    } else {
        im_device_name(D.editing_game ? &D.game : &D.global, p, out, n);
    }
}
static int g_view[4] = {-1, -1, -1, -1};    /* "Show controls of": IM_KIND_*, -1 what the console sees */

/* what the console sees in this port: the game's choice over the global one, auto as the device is */
static int kind_seen(bool device_is_wheel)
{
    const int set = D.editing_game ? im_kind_set(&D.game, D.player) : IM_KIND_AUTO;
    return im_kind_of(set, im_kind_set(&D.global, D.player), D.player, device_is_wheel, dash_seen_title());
}

static void top_value(int what, bool device_is_wheel, char *out, size_t n)
{
    if (what == TOP_DEVICE) {
        dash_device_text(D.player, out, n);
    } else if (what == TOP_KIND) {
        const int set = im_kind_set(D.editing_game ? &D.game : &D.global, D.player);
        if (set == IM_KIND_AUTO) {
            /* what that gives, after it */
            snprintf(out, n, "%s (%s)", T(S_AUTO), im_kind_name(kind_seen(device_is_wheel)));
        } else {
            snprintf(out, n, "%s", im_kind_name(set));
        }
    } else {
        snprintf(out, n, "%s",
                 im_kind_name(g_view[D.player] >= 0 ? g_view[D.player] : kind_seen(device_is_wheel)));
    }
}

static void top_cycle(int what, int delta, bool device_is_wheel)
{
    if (what == TOP_DEVICE) {
        if (D.editing_game) {
            im_cycle_game_device(&D.game, D.player, delta);
        } else {
            im_cycle_device(&D.global, D.player, delta);
        }
        g_view[D.player] = -1;
    } else if (what == TOP_KIND) {
        im_cycle_kind(D.editing_game ? &D.game : &D.global, D.player, delta);
        g_view[D.player] = -1;      /* (the controls shown follow it) */
    } else {
        const int cur = g_view[D.player] >= 0 ? g_view[D.player] : kind_seen(device_is_wheel);
        g_view[D.player] = (cur + (delta < 0 ? IM_KINDS - 1 : 1)) % IM_KINDS;
        return;
    }
    dash_save_cfg();
}

/* ---- Steel Battalion's controller (#373): its panel, each control with what it's bound to */

static const Config *g_sc;      /* the settings its values come from */
static int g_sbc_last;          /* the box left for the rows over it */

static void sbc_value(int input, char *out, size_t n)
{
    char k[48], pd[48];
    im_sbinding_parts(g_sc, D.player, input, k, sizeof(k), pd, sizeof(pd));
    /* (an unbound side, "-", left out where the other has one) */
    const bool kn = keys_shown() && strcmp(k, "-"), pn = strcmp(pd, "-") != 0;
    if (kn && pn) {
        snprintf(out, n, "%s \xc2\xb7 %s", k, pd);
    } else {
        snprintf(out, n, "%s", kn ? k : pd);
    }
}

/* the remapping of all of them: the levers and pedals, the buttons on the
 * levers, then the panel's from the top */
static void sbc_remap_all(void)
{
    int q[ISB_INPUTS], n = 0;
    for (int i = ISB_AIM_UP; i <= ISB_GEAR_DOWN; i++) {
        q[n++] = i;
    }
    q[n++] = ISB_MAIN_WEAPON;
    q[n++] = ISB_SUB_WEAPON;
    q[n++] = ISB_LOCK_ON;
    q[n++] = ISB_SIGHT_CHANGE;
    for (int i = ISB_EJECT; i <= ISB_COMM5; i++) {
        q[n++] = i;
    }
    for (int i = ISB_FILTER; i <= ISB_VT; i++) {
        q[n++] = i;
    }
    q[n++] = ISB_TUNER_LEFT;
    q[n++] = ISB_TUNER_RIGHT;
    q[n++] = ISB_PANEL;
    remap_queue(q, n);
    D.remap_set = 2;
}

/* The page under the rows over it (col 0, those rows; col 3, the panel's
 * boxes) */
static void sbc_page(const Config *c, float top, int *sel, int ntop, const int *tops, bool dev_wheel, bool focused)
{
    const float W = ui_w(), bottom = ui_h() - 98;
    const float w = fminf(W - 2 * (W < 1100 ? 36 : 56), (bottom - top) / 0.6f), x = (W - w) / 2, k = w / 1000;
    int col = *sel / 100, row = *sel % 100;
    g_sc = c;
    sbc_draw(x, top + 6, w, 1.0f, col == 3 ? row : -1, NULL, sbc_value, 0, -3, -1);
    int hover = -1;
    for (int i = 0; i < sbc_boxes(); i++) {
        const SbcBox *b = sbc_box(i);
        const float bx = x + b->x * k, by = top + 6 + b->y * k;
        if (D.in.mx >= bx && D.in.mx < bx + b->w * k && D.in.my >= by && D.in.my < by + b->h * k) {
            hover = i;
        }
    }
    if (focused) {
        if (hover >= 0 && D.in.moved) {
            col = 3;
            row = hover;
        }
        if (col == 0) {
            if (D.in.up && row > 0) {
                row--;
            } else if (D.in.down) {
                if (row < ntop - 1) {
                    row++;
                } else {
                    col = 3;
                    row = g_sbc_last;
                }
            } else if (D.in.left || D.in.right) {
                top_cycle(tops[row], D.in.right ? 1 : -1, dev_wheel);
            }
        } else {
            const int dx = D.in.left ? -1 : D.in.right ? 1 : 0, dy = D.in.up ? -1 : D.in.down ? 1 : 0;
            if (dx || dy) {
                const int to = sbc_box_move(row, dx, dy);
                if (to == row && dy < 0) {
                    /* over its top row: the rows over it */
                    g_sbc_last = row;
                    col = 0;
                    row = ntop - 1;
                } else {
                    row = to;
                }
            }
        }
        *sel = col * 100 + row;
        const int in = col == 3 ? sbc_box(row)->input : -1;
        if (in >= 0 && (D.in.ok || (D.in.click && hover == row))) {
            remap_queue(&in, 1);
            D.remap_set = 2;
        } else if (in >= 0 && D.in.x) {
            im_sunbind(dash_pad_edit(), D.player, in);
            dash_save_cfg();
        } else if (D.in.y) {
            sbc_remap_all();
        } else if (D.in.view) {
            dash_ask(T(D.editing_game ? S_RESET_GAME_CONTROLS_Q : S_RESET_CONTROLS_Q), reset_yes);
        } else if (D.in.lb || D.in.rb) {
            D.player = (D.player + (D.in.rb ? 1 : 3)) % 4;
        } else if (D.in.back) {
            dash_save_cfg();
            dash_pop();
        }
    }
    const int t = col == 0 ? tops[row] : -1;
    const char *line = t == TOP_KIND ? T(S_H_KIND_SBC) : t == TOP_VIEW ? T(S_H_VIEW_OF) : NULL;
    if (line) {
        ui_text_fit(W / 2, ui_h() - 84, line, 16, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_CENTER, W - 120);
    }
    const float px = draw_hints(col == 3 ? T(S_CHANGE) : NULL, T(S_BACK), col == 3 ? T(S_CLEAR) : NULL, T(S_MAP_ALL));
    draw_hint_at(px, 5, T(S_RESET_DEFAULTS));
}

void scr_padmap(void)
{
    const float W = ui_w();
    const Config *c = dash_pad_shown();
    char title[96];
    snprintf(title, sizeof(title), "%s — %s %d", T(D.editing_game ? S_GAME_CONTROLS : S_CONTROLS), T(S_PLAYER),
             D.player + 1);
    draw_header(title, D.editing_game && D.cur ? D.cur->g.title : NULL);
    /* the device and the inputs shown: a wheel's own for a wheel, else the
     * kind chosen to see, else what the console sees */
    const int dev = device_shown(D.player);
    g_wk = dash_player_wheel(D.player, dev);
    const bool dev_wheel = g_wk >= 0 || dev > IM_DEV_WHEEL;
    const int shown_kind = g_view[D.player] >= 0 ? g_view[D.player] : kind_seen(dev_wheel);
    g_set = g_wk >= 0 || shown_kind == IM_KIND_WHEEL ? SET_WHEEL : shown_kind == IM_KIND_GUN ? SET_GUN : SET_DUKE;
    const bool sbc = g_set == SET_DUKE && shown_kind == IM_KIND_SBC;
    g_sbcp = sbc;
    set_columns();
    /* the rows over the picture: the device and what the console sees (a
     * game's: its own, else the global ones), whose controls are shown (not
     * for a wheel: its own) */
    int tops[3], ntop = 0;
    tops[ntop++] = TOP_DEVICE;
    tops[ntop++] = TOP_KIND;
    if (!D.editing_game && g_wk < 0) {
        tops[ntop++] = TOP_VIEW;
    }
    /* under the header's line (110) with room around it, apart from each other */
    const float top_y = 124, top_h = 32, top_gap = 8;
    Layout L;
    layout(&L, top_y + ntop * (top_h + top_gap) + 2);
    /* the selection: row r of the rows over the picture (col 0), 100 + row
     * the left column, 200 + row the right */
    int *sel = &D.sel[SCR_PADMAP];
    {
        const int sc = *sel / 100, sr = *sel % 100;
        if (sc > 3 || (sc && (sc == 3) != sbc)) {
            *sel = sbc ? 300 : 0;
        } else if (sc == 0 && sr >= ntop) {
            *sel = ntop - 1;
        } else if (sc == 3 && sr >= sbc_boxes()) {
            *sel = 300;
        } else if (sc && sc < 3 && sr >= g_ncol[sc - 1]) {
            *sel = sc * 100 + g_ncol[sc - 1] - 1;
        }
    }
    const bool focused = !D.ask;
    Lit lit;
    read_lit(&lit);
    if (ui_time() - g_seen_t > 0.5) {
        g_test = g_hold_done = false;   /* a new visit: no test */
        g_hold_t = 0;
    }
    g_seen_t = ui_time();
    if (sbc) {
        g_test = false;     /* (its page has no test) */
    }
    if (g_wk >= 0 && focused && !im_wheel_ready(c, g_wk) && !setup_asked(g_wk)) {
        /* a wheel SDL doesn't know and nobody set up yet: its guided setup first */
        remap_wheel_all();
        return;
    }
    float hold = 0;
    if (!focused || !lit.combo || sbc) {
        g_hold_t = 0;
        g_hold_done = false;
    } else if (!g_hold_done) {
        if (!g_hold_t) {
            g_hold_t = ui_time();
        }
        hold = (float)((ui_time() - g_hold_t) / TEST_HOLD);
        if (hold >= 1) {
            g_test = !g_test;
            g_hold_done = true;     /* (let go before the next) */
            hold = 0;
            snd_play(SND_SELECT);
        }
    }
    if (g_test && g_wk >= 0 && focused && (D.in.back || D.in.key == SDLK_ESCAPE)) {
        g_test = false;             /* (a wheel's: Back or Esc end it, its buttons aren't the menu's) */
        D.in.back = false;
    }
    const bool testing = g_test;
    int col = *sel / 100, row = *sel % 100;
    /* the selected one lit on the picture (testing: what's pressed alone) */
    Lit shown = lit;
    if (col && col < 3 && !testing) {
        const Item *it = &g_col[col - 1][row];
        for (int i = 0; i < it->ways; i++) {
            const float pulse = 0.65f + 0.35f * sinf((float)ui_time() * 4);
            shown.on[it->input + i] = fmaxf(shown.on[it->input + i], pulse);
        }
    }
    /* the rows over the picture */
    for (int i = 0; i < ntop; i++) {
        char val[160], line[240];
        top_value(tops[i], dev_wheel, val, sizeof(val));
        const bool s0 = col == 0 && row == i && !testing;
        snprintf(line, sizeof(line), "%s   %s%s%s", T(k_top_label[tops[i]]), s0 ? "<  " : "", val, s0 ? "  >" : "");
        const float tw = fminf(ui_text_width(line, 20, UI_FONT_BOLD) + 48, W - 160), bx = (W - tw) / 2;
        const float by = top_y + i * (top_h + top_gap);
        ui_capsule(bx, by, tw, top_h, s0, 1);
        ui_capsule_text(W / 2, by + 5, line, 20, s0 ? UI_FONT_BOLD : UI_FONT_REGULAR, s0 ? UI_WHITE : UI_GREY,
                        UI_ALIGN_CENTER, tw - 24);
        if (focused && !testing && D.in.mx >= bx && D.in.mx < bx + tw && D.in.my >= by && D.in.my < by + top_h) {
            if (D.in.moved) {
                *sel = i;
            }
            if (D.in.click) {
                top_cycle(tops[i], D.in.mx > W / 2 ? 1 : -1, dev_wheel);
            }
        }
    }
    if (sbc) {
        sbc_page(c, L.top, sel, ntop, tops, dev_wheel, focused);
        return;
    }
    if (g_set == SET_WHEEL) {
        wheel_draw(&L.pic, &shown);
    } else if (g_set == SET_GUN) {
        gun_back(&L.pic, L.tex_w);
    } else {
        duke_back(&L.pic, &shown, L.tex_w);
    }
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < g_ncol[k]; i++) {
            draw_line(&L, &g_col[k][i], k == 1, i, !testing && col == k + 1 && row == i, &lit);
        }
    }
    if (g_set == SET_DUKE) {
        duke_parts(&L.pic, &shown, L.tex_w);
    } else if (g_set == SET_GUN) {
        gun_parts(&L.pic, &shown);
    }
    int hover = -1;
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < g_ncol[k]; i++) {
            if (draw_item(&L, c, &g_col[k][i], k == 1, i, !testing && col == k + 1 && row == i, &lit)) {
                hover = (k + 1) * 100 + i;
            }
        }
    }
    if (focused && !testing) {
        if (hover >= 0 && D.in.moved) {
            *sel = hover;
        }
        col = *sel / 100;
        row = *sel % 100;
        const int n = col ? g_ncol[col - 1] : ntop;
        const Item *cur = col ? &g_col[col - 1][row] : NULL;
        if (D.in.up) {
            if (row > 0) {
                row--;
            } else if (col) {
                col = 0;
                row = ntop - 1;
            }
        } else if (D.in.down) {
            if (row < n - 1) {
                row++;
            } else if (col == 0) {
                col = 1;
                row = 0;
            } else {
                col = 0;
                row = 0;
            }
        } else if ((D.in.left || D.in.right) && col == 0) {
            top_cycle(tops[row], D.in.right ? 1 : -1, dev_wheel);
        } else if ((D.in.left || D.in.right) && cur && cur->input == IT_DEGREES) {
            im_set_wheel_degrees(dash_pad_edit(), g_wk, im_wheel_degrees(c, g_wk) + (D.in.right ? 10 : -10));
            dash_save_cfg();
        } else if (D.in.left && col == 2) {
            col = 1;
            row = (int)lrintf(row * (g_ncol[0] - 1) / (float)(g_ncol[1] - 1));
        } else if (D.in.right && col == 1) {
            col = 2;
            row = (int)lrintf(row * (g_ncol[1] - 1) / (float)(g_ncol[0] - 1));
        }
        *sel = col * 100 + row;
        const Item *it = col ? &g_col[col - 1][row] : NULL;
        const bool binds = it && it->ways;
        const bool pick = D.in.ok || (D.in.click && hover == *sel);
        if (it && it->input == IT_TEST && pick) {
            g_test = true;
            snd_play(SND_SELECT);
        } else if (binds && pick) {
            int q[4];
            for (int i = 0; i < it->ways; i++) {
                q[i] = it->input + i;
            }
            remap_queue(q, it->ways);
        } else if (binds && D.in.x) {
            for (int i = 0; i < it->ways; i++) {
                if (g_set == SET_WHEEL) {
                    im_wunbind(dash_pad_edit(), D.player, g_wk, it->input + i);
                } else if (g_set == SET_GUN) {
                    im_gunbind(dash_pad_edit(), D.player, it->input + i);
                } else {
                    im_unbind(dash_pad_edit(), D.player, it->input + i);
                }
            }
            dash_save_cfg();
        } else if (binds && g_set == SET_DUKE && D.in.start) {
            /* a second button of the controller's for it, the first one kept:
             * either presses it (a face button and a back paddle, #760) */
            int q[4];
            for (int i = 0; i < it->ways; i++) {
                q[i] = it->input + i;
            }
            remap_queue(q, it->ways);
            D.remap_second = true;
        } else if (g_set == SET_DUKE && it && it->ways == 1 && it->input < IM_MODES && (D.in.lt || D.in.rt)) {
            /* the button's mode: as it is, toggle, hold (#543) */
            im_cycle_mode(dash_pad_edit(), c, D.player, it->input, D.in.lt ? -1 : 1);
            dash_save_cfg();
        } else if (D.in.y) {
            if (g_set == SET_WHEEL) {
                remap_wheel_all();
            } else if (g_set == SET_GUN) {
                /* all of them in their order: the trigger, the reload, the sight, the buttons, the d-pad, the stick */
                int q[IG_INPUTS];
                for (int i = 0; i < IG_INPUTS; i++) {
                    q[i] = i;
                }
                remap_queue(q, IG_INPUTS);
            } else {
                /* all of them, in the console's order (the pressure modifier left as it is) */
                int q[IM_INPUTS], nq = 0;
                for (int i = 0; i < IM_INPUTS; i++) {
                    if (i != IM_PRESS) {
                        q[nq++] = i;
                    }
                }
                remap_queue(q, nq);
            }
        } else if (D.in.view) {
            dash_ask(T(D.editing_game ? S_RESET_GAME_CONTROLS_Q : S_RESET_CONTROLS_Q), reset_yes);
        } else if (D.in.lb || D.in.rb) {
            D.player = (D.player + (D.in.rb ? 1 : 3)) % 4;
        } else if (D.in.back) {
            dash_save_cfg();
            dash_pop();
        }
    }
    char glyph[112];
    combo_glyph(c, glyph, sizeof(glyph));
    if (testing) {
        ui_text_fit(W / 2, ui_h() - 84, T(g_set == SET_WHEEL ? S_H_W_TEST : S_PAD_TEST_ON), 16, UI_FONT_REGULAR, UI_GREEN_HI,
                    UI_ALIGN_CENTER, W - 120);
        if (g_wk >= 0) {
            draw_hints(NULL, T(S_BACK), NULL, NULL);
        } else {
            draw_hint_named(60, glyph, T(S_PAD_TEST_STOP), hold);
        }
        return;
    }
    const Item *si = col ? &g_col[col - 1][row] : NULL;
    const bool moded = g_set == SET_DUKE && si && si->ways == 1 && si->input < IM_MODES;
    const int smode = moded ? im_mode(c, D.player, si->input) : IM_MODE_NORMAL;
    const int top = col ? -1 : tops[row];
    const char *line = smode                ? T(smode == IM_MODE_TOGGLE ? S_H_MODE_TOGGLE : S_H_MODE_HOLD)
                       : top == TOP_KIND    ? T(kind_seen(dev_wheel) == IM_KIND_WHEEL ? S_H_KIND_WHEEL
                                             : kind_seen(dev_wheel) == IM_KIND_GUN ? S_H_KIND_GUN
                                                                                   : S_H_KIND)
                       : top == TOP_VIEW    ? T(S_H_VIEW_OF)
                       : si && si->input == IT_DEGREES ? T(S_H_DEGREES)
                       : si && si->input == IT_TEST    ? T(S_H_W_TEST)
                       : si && g_set == SET_GUN && si->ways == 4 && si->input == IG_AIM_UP ? T(S_H_G_AIM)
                       : si && g_set == SET_GUN && si->input == IG_RELOAD ? T(S_H_G_RELOAD)
                                                       : NULL;
    if (line) {
        /* what the selected row does, a line over the hints */
        ui_text_fit(W / 2, ui_h() - 84, line, 16, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_CENTER, W - 120);
    }
    const bool binds = si && si->ways;
    const char *change = binds || (si && si->input == IT_TEST) ? T(S_CHANGE) : NULL;
    const bool second = binds && g_set == SET_DUKE && D.in.pad;
    /* (all of them at 1280 x 720 and in the longer languages: smaller where
     * they'd pass the right edge) */
    float w = (change ? hint_width(0, NULL, change) : 0) + hint_width(1, NULL, T(S_BACK)) +
              (binds ? hint_width(2, NULL, T(S_CLEAR)) : 0) + hint_width(3, NULL, T(S_MAP_ALL)) +
              (moded ? hint_width(4, NULL, T(S_MODE)) : 0) +
              (second ? hint_width(0, "Start", T(S_ADD_SECOND)) : 0) + hint_width(5, NULL, T(S_RESET_DEFAULTS)) +
              (g_wk < 0 ? hint_width(0, glyph, T(S_PAD_TEST)) : 0);
    draw_hints_fit(w);
    float px = draw_hints(change, T(S_BACK), binds ? T(S_CLEAR) : NULL, T(S_MAP_ALL));
    if (moded) {
        px = draw_hint_at(px, 4, T(S_MODE));
    }
    if (second) {
        px = draw_hint_named(px, "Start", T(S_ADD_SECOND), 0);
    }
    px = draw_hint_at(px, 5, T(S_RESET_DEFAULTS));
    if (g_wk < 0) {
        draw_hint_named(px, glyph, T(S_PAD_TEST), hold);
    }
    draw_hints_fit(0);
}

/* The remapping screen's picture: the Duke, the input being set lit */
void pad_draw_target(float cx, float top, float w, int input)
{
    Place p;
    p.s = w / DK_CW;
    p.x = cx - w / 2;
    p.y = top;
    Lit l;
    memset(&l, 0, sizeof(l));
    const float pulse = 0.6f + 0.4f * sinf((float)ui_time() * 5);
    if (input >= 0 && input < IM_INPUTS) {
        l.on[input] = pulse;
        /* a stick's way: the stick shown pushed that way */
        static const float k_way[4][2] = {{0, 1}, {0, -1}, {-1, 0}, {1, 0}};
        if (input >= IM_LUP && input <= IM_LRIGHT) {
            l.lx = k_way[input - IM_LUP][0] * pulse;
            l.ly = k_way[input - IM_LUP][1] * pulse;
        } else if (input >= IM_RUP && input <= IM_RRIGHT) {
            l.rx = k_way[input - IM_RUP][0] * pulse;
            l.ry = k_way[input - IM_RUP][1] * pulse;
        }
    }
    duke_back(&p, &l, (int)(w * ui_scale() + 0.5f));
    duke_parts(&p, &l, (int)(w * ui_scale() + 0.5f));
}

/* ... a light gun's, the sight or its stick pushed the way being set */
void pad_draw_gun_target(float cx, float top, float w, int input)
{
    Place p;
    p.s = w / DK_CW;
    p.x = cx - w / 2;
    p.y = top;
    Lit l;
    memset(&l, 0, sizeof(l));
    const float pulse = 0.6f + 0.4f * sinf((float)ui_time() * 5);
    static const float k_way[4][2] = {{0, 1}, {0, -1}, {-1, 0}, {1, 0}};
    if (input >= 0 && input < IG_INPUTS) {
        l.on[input] = pulse;
        if (input >= IG_AIM_UP && input <= IG_AIM_RIGHT) {
            l.lx = k_way[input - IG_AIM_UP][0] * pulse;
            l.ly = k_way[input - IG_AIM_UP][1] * pulse;
        } else if (input >= IG_TUP && input <= IG_TRIGHT) {
            l.rx = k_way[input - IG_TUP][0] * pulse;
            l.ry = k_way[input - IG_TUP][1] * pulse;
        }
    }
    gun_back(&p, (int)(w * ui_scale() + 0.5f));
    gun_parts(&p, &l);
}

/* ... and a wheel's, turned the way being set */
void pad_draw_wheel_target(float cx, float top, float w, int input)
{
    Place p;
    p.s = w / DK_CW;
    p.x = cx - w / 2;
    p.y = top;
    Lit l;
    memset(&l, 0, sizeof(l));
    const float pulse = 0.6f + 0.4f * sinf((float)ui_time() * 5);
    if (input >= 0 && input < IW_INPUTS) {
        l.on[input] = pulse;
        l.lx = input == IW_STEER_L ? -0.5f * pulse : input == IW_STEER_R ? 0.5f * pulse : 0;
    }
    wheel_draw(&p, &l);
}
