/*
 * xbased front end — the picture's calibration (#692, dash_int.h): RGB
 * range, brightness, contrast, colour saturation and gamma, each with a
 * test pattern beside the list that goes through the same curve as the
 * game's picture (hw/xbox/hle/calib.h). The global settings' (every game),
 * or a game's own over them; Original (0, nothing kept) the picture as the
 * game makes it. In a game's menu the game's picture behind changes with
 * it (win_main.c live_cfg).
 */
#include "native/app/ui/dash_int.h"

#include "hw/xbox/hle/calib.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { R_RANGE, R_BRIGHT, R_CONTRAST, R_SAT, R_GAMMA, R_RESET, R_N };

static const char *const k_key[] = {"cal.range", "cal.bright", "cal.contrast", "cal.sat", "cal.gamma"};
static const enum UiStr k_label[] = {S_CAL_RANGE, S_BRIGHTNESS, S_CAL_CONTRAST, S_CAL_SAT, S_CAL_GAMMA};
static const enum UiStr k_help[] = {S_H_CAL_RANGE, S_H_CAL_BRIGHT, S_H_CAL_CONTRAST, S_H_CAL_SAT, S_H_CAL_GAMMA};

/* the pattern shown: its texture, made again when what it shows changes */
static struct {
    UiTex *tex;
    int pat, w, h;
    HleCalib cal;
} P = {.pat = -1};

static Config *edited(void)
{
    return D.editing_game ? &D.game : &D.global;
}

/* a value of the global settings (Original unless set) */
static int global_val(int k)
{
    const char *v = cfg_get(&D.global, k_key[k]);
    if (k == R_RANGE) {
        return v && !strcmp(v, "limited");
    }
    return v ? hle_calib_clamp(atoi(v)) : 0;
}

/* a game's own value: set (*own), else the global one's; 1.3.4's brightness
 * of a game its gamma (the same curve) */
static int game_val(int k, bool *own)
{
    const char *v = cfg_get(&D.game, k_key[k]);
    if (!v && k == R_GAMMA) {
        v = cfg_get(&D.game, "brightness");
    }
    *own = v != NULL;
    if (!v) {
        return global_val(k);
    }
    return k == R_RANGE ? !strcmp(v, "limited") : hle_calib_clamp(atoi(v));
}

static int val(int k, bool *own)
{
    if (D.editing_game) {
        return game_val(k, own);
    }
    *own = true;
    return global_val(k);
}

static void calib_now(HleCalib *c)
{
    bool own;
    c->limited = val(R_RANGE, &own);
    c->bright = val(R_BRIGHT, &own);
    c->contrast = val(R_CONTRAST, &own);
    c->sat = val(R_SAT, &own);
    c->gamma = val(R_GAMMA, &own);
}

static void set_val(int k, int x)
{
    Config *c = edited();
    if (k == R_GAMMA && D.editing_game) {
        cfg_unset(c, "brightness");     /* 1.3.4's, now the gamma */
    }
    const int base = D.editing_game ? global_val(k) : 0;
    if (x == base) {
        cfg_unset(c, k_key[k]);         /* Original, or a game's back at the global value */
    } else if (k == R_RANGE) {
        cfg_set(c, k_key[k], x ? "limited" : "full");
    } else {
        cfg_set_int(c, k_key[k], x);
    }
}

static const char *val_name(int k, int x)
{
    static char b[4][32];
    static int n;
    n = (n + 1) & 3;
    if (k == R_RANGE) {
        snprintf(b[n], sizeof(b[n]), "%s", T(x ? S_CAL_LIMITED : S_CAL_FULL));
    } else if (x) {
        snprintf(b[n], sizeof(b[n]), "%+d", x);
    } else {
        snprintf(b[n], sizeof(b[n]), "%s", T(S_BRIGHT_ORIGINAL));
    }
    return b[n];
}

/* The settings' row: Original, Custom, or a game's global one */
void opt_calib(List *l)
{
    bool any = false, own_any = false;
    for (int k = 0; k < R_RESET; k++) {
        bool own;
        any |= val(k, &own) != 0;
        own_any |= D.editing_game && own;
    }
    const char *name = T(any ? S_CAL_CUSTOM : S_BRIGHT_ORIGINAL);
    char text[128];
    if (D.editing_game && !own_any) {
        snprintf(text, sizeof(text), "%s (%s)", T(S_DEFAULT_GLOBAL), name);
    } else {
        snprintf(text, sizeof(text), "%s", name);
    }
    const bool go = list_row(l, T(S_CALIBRATION), text, NULL);
    if (list_selected(l)) {
        dash_help(T(S_H_CALIBRATION), HELP_NOW);
    }
    if (go) {
        D.sel[SCR_CALIB] = 0;
        D.scroll[SCR_CALIB] = 0;
        dash_push(SCR_CALIB);
    }
}

/* ---- the patterns, in the levels the game would draw (0-255) ---- */

static void fill(uint8_t *px, int w, int x0, int y0, int x1, int y1, int r, int g, int b)
{
    for (int y = y0; y < y1; y++) {
        uint8_t *p = px + ((size_t)y * w + x0) * 4;
        for (int x = x0; x < x1; x++, p += 4) {
            p[0] = (uint8_t)r, p[1] = (uint8_t)g, p[2] = (uint8_t)b, p[3] = 255;
        }
    }
}

/* the bars of a row: n of them across [y0, y1), levels lv */
static const int k_dark[] = {0, 5, 10, 15, 20, 25, 30};
static const int k_light[] = {225, 230, 235, 240, 245, 250, 255};
static const int k_pluge[] = {1, 2, 3, 4, 6, 8, 10, 12, 16, 20};
static const int k_white[] = {254, 253, 252, 250, 248, 246, 244, 240, 236, 230};
/* 2.2 and its neighbours: the level whose light is half of white's */
static const float k_gammas[] = {1.8f, 2.2f, 2.5f};

/* where a pattern's squares are (fractions of the box): its labels' too */
static void square_at(int i, int n, float *x0, float *x1)
{
    const float cell = 0.9f / (float)n;
    *x0 = 0.05f + cell * (float)i + cell * 0.12f;
    *x1 = 0.05f + cell * (float)(i + 1) - cell * 0.12f;
}

static void draw_pattern(int pat, uint8_t *px, int w, int h)
{
    switch (pat) {
    case R_RANGE:
        fill(px, w, 0, 0, w, h, 128, 128, 128);
        for (int i = 0; i < 7; i++) {
            const int x0 = w * i / 7, x1 = w * (i + 1) / 7;
            fill(px, w, x0, h * 8 / 100, x1, h * 40 / 100, k_dark[i], k_dark[i], k_dark[i]);
            fill(px, w, x0, h * 55 / 100, x1, h * 87 / 100, k_light[i], k_light[i], k_light[i]);
        }
        break;
    case R_BRIGHT:
    case R_CONTRAST: {
        const int bg = pat == R_BRIGHT ? 0 : 255;
        const int *lv = pat == R_BRIGHT ? k_pluge : k_white;
        fill(px, w, 0, 0, w, h, bg, bg, bg);
        for (int i = 0; i < 10; i++) {
            float a, b;
            square_at(i, 10, &a, &b);
            fill(px, w, (int)(a * w), h * 30 / 100, (int)(b * w), h * 62 / 100, lv[i], lv[i], lv[i]);
        }
        break;
    }
    case R_SAT: {
        static const uint8_t bars[7][3] = {{191, 191, 191}, {191, 191, 0}, {0, 191, 191}, {0, 191, 0},
                                           {191, 0, 191},   {191, 0, 0},   {0, 0, 191}};
        for (int i = 0; i < 7; i++) {
            fill(px, w, w * i / 7, 0, w * (i + 1) / 7, h * 55 / 100, bars[i][0], bars[i][1], bars[i][2]);
        }
        /* ramps from black: grey, red, green, blue, and a skin tone's */
        static const uint8_t ramp[5][3] = {{255, 255, 255}, {255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {224, 172, 138}};
        for (int r = 0; r < 5; r++) {
            const int y0 = h * (55 + 9 * r) / 100, y1 = h * (55 + 9 * (r + 1)) / 100;
            for (int x = 0; x < w; x++) {
                const float t = (float)x / (float)(w - 1);
                fill(px, w, x, y0, x + 1, y1, (int)(ramp[r][0] * t + 0.5f), (int)(ramp[r][1] * t + 0.5f),
                     (int)(ramp[r][2] * t + 0.5f));
            }
        }
        break;
    }
    case R_GAMMA:
        /* lines of black and white a pixel each: half white's light, the
         * squares solid levels that give the same at each gamma */
        for (int y = 0; y < h * 85 / 100; y++) {
            const int v = y & 1 ? 255 : 0;
            fill(px, w, 0, y, w, y + 1, v, v, v);
        }
        fill(px, w, 0, h * 85 / 100, w, h, 0, 0, 0);
        for (int i = 0; i < 3; i++) {
            const int v = (int)(255.0f * powf(0.5f, 1.0f / k_gammas[i]) + 0.5f);
            const int cx = w * (2 * i + 1) / 6;
            fill(px, w, cx - w / 10, h * 22 / 100, cx + w / 10, h * 64 / 100, v, v, v);
        }
        break;
    default:
        /* a test card: grey steps, full colour bars */
        for (int i = 0; i < 16; i++) {
            const int v = i * 17;
            fill(px, w, w * i / 16, 0, w * (i + 1) / 16, h / 2, v, v, v);
        }
        {
            static const uint8_t bars[8][3] = {{255, 255, 255}, {255, 255, 0}, {0, 255, 255}, {0, 255, 0},
                                               {255, 0, 255},   {255, 0, 0},   {0, 0, 255},   {0, 0, 0}};
            for (int i = 0; i < 8; i++) {
                fill(px, w, w * i / 8, h / 2, w * (i + 1) / 8, h, bars[i][0], bars[i][1], bars[i][2]);
            }
        }
        break;
    }
}

/* the pattern's texture at the window's own pixels (the gamma lines one
 * each), through the calibration as it is */
static UiTex *pattern(int pat, int w, int h)
{
    HleCalib c;
    calib_now(&c);
    if (P.tex && P.pat == pat && P.w == w && P.h == h && !memcmp(&P.cal, &c, sizeof(c))) {
        return P.tex;
    }
    uint8_t *px = malloc((size_t)w * h * 4);
    if (!px) {
        return P.tex;
    }
    draw_pattern(pat, px, w, h);
    uint8_t curve[256];
    hle_calib_curve(&c, curve);
    const float sat = hle_calib_sat(&c);
    for (size_t i = 0; i < (size_t)w * h; i++) {
        hle_calib_pixel(curve, sat, px + i * 4);
    }
    ui_texture_free(P.tex);
    P.tex = ui_texture_rgba(px, w, h);
    free(px);
    P.pat = pat, P.w = w, P.h = h, P.cal = c;
    return P.tex;
}

/* the labels over a pattern (the box at x, y, w, h) */
static void labels(int pat, float x, float y, float w, float h)
{
    char s[16];
    if (pat == R_RANGE) {
        for (int i = 0; i < 7; i++) {
            const float cx = x + w * ((float)i + 0.5f) / 7.0f;
            snprintf(s, sizeof(s), "%d", k_dark[i]);
            ui_text(cx, y + h * 0.42f, s, 16, UI_FONT_REGULAR, UI_BLACK, UI_ALIGN_CENTER);
            snprintf(s, sizeof(s), "%d", k_light[i]);
            ui_text(cx, y + h * 0.89f, s, 16, UI_FONT_REGULAR, UI_BLACK, UI_ALIGN_CENTER);
        }
    } else if (pat == R_BRIGHT || pat == R_CONTRAST) {
        const int *lv = pat == R_BRIGHT ? k_pluge : k_white;
        const UiColor col = pat == R_BRIGHT ? (UiColor){0x70, 0x70, 0x70, 0xFF} : (UiColor){0x50, 0x50, 0x50, 0xFF};
        for (int i = 0; i < 10; i++) {
            float a, b;
            square_at(i, 10, &a, &b);
            snprintf(s, sizeof(s), "%d", lv[i]);
            ui_text(x + w * (a + b) / 2, y + h * 0.68f, s, 16, UI_FONT_REGULAR, col, UI_ALIGN_CENTER);
        }
    } else if (pat == R_GAMMA) {
        for (int i = 0; i < 3; i++) {
            snprintf(s, sizeof(s), "%.1f", (double)k_gammas[i]);
            ui_text(x + w * (float)(2 * i + 1) / 6.0f, y + h * 0.87f, s, 18, UI_FONT_REGULAR, UI_WHITE,
                    UI_ALIGN_CENTER);
        }
    }
}

void scr_calib(void)
{
    const float W = ui_w(), sc = ui_scale();
    draw_header(T(S_CALIBRATION), D.editing_game && D.cur ? D.cur->g.title : NULL);
    const float lx = 74, ly = 190, lw = 600, lh = dash_list_h(ly, 58);
    List l;
    list_begin(&l, lx, ly, lw, lh, 58);
    l.focused = !D.ask;
    int pat = R_RESET;
    for (int k = 0; k < R_RESET; k++) {
        bool own;
        const int x = val(k, &own);
        char text[96];
        if (D.editing_game && !own) {
            snprintf(text, sizeof(text), "%s (%s)", T(S_DEFAULT_GLOBAL), val_name(k, x));
        } else {
            snprintf(text, sizeof(text), "%s", val_name(k, x));
        }
        int delta = 0;
        const bool ok = list_row(&l, T(k_label[k]), text, &delta);
        if (list_selected(&l)) {
            pat = k;
            dash_help(T(k_help[k]), HELP_NOW);
        }
        if (k == R_RANGE && (delta || ok)) {
            set_val(k, !x);
        } else if (delta) {
            set_val(k, hle_calib_clamp(x + delta));
        }
    }
    if (list_row(&l, T(D.editing_game ? S_CAL_RESET_GAME : S_CAL_RESET), NULL, NULL)) {
        for (int k = 0; k < R_RESET; k++) {
            cfg_unset(edited(), k_key[k]);
        }
        if (D.editing_game) {
            cfg_unset(&D.game, "brightness");
        }
    }
    if (list_selected(&l)) {
        dash_help(T(D.editing_game ? S_H_CAL_RESET_GAME : S_H_CAL_RESET), HELP_NOW);
    }
    list_end(&l);
    /* the pattern beside the list, on whole window pixels */
    const float bx = lx + lw + 40, by = ly, bw = W - 74 - bx, bh = dash_help_top() - 26 - by;
    const float x0 = floorf(bx * sc) / sc, y0 = floorf(by * sc) / sc;
    const int pw = (int)(bw * sc), ph = (int)(bh * sc);
    if (pw > 16 && ph > 16) {
        UiTex *t = pattern(pat, pw, ph);
        if (t) {
            ui_image(t, x0, y0, (float)pw / sc, (float)ph / sc, 1.0f);
            labels(pat, x0, y0, (float)pw / sc, (float)ph / sc);
        }
        ui_round_outline(x0 - 1, y0 - 1, (float)pw / sc + 2, (float)ph / sc + 2, 2, 1, UI_GREEN_DIM);
    }
    dash_help_draw();
    if (D.in.back && !D.ask) {
        ui_texture_free(P.tex);
        P.tex = NULL;
        P.pat = -1;
        dash_pop();
        return;
    }
    draw_hints(NULL, T(S_BACK), NULL, NULL);
}
