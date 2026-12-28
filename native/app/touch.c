/*
 * xbased — the touch screen's controller (Android, touch.h).
 */
#ifdef __ANDROID__
#include "native/app/touch.h"
#include "native/app/ui/config.h"
#include "native/app/ui/i18n.h"
#include "native/app/ui/input_map.h"
#include "native/app/ui/ui.h"
#include "native/compat/android/android_app.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TC_STICK, TC_DPAD, TC_BUTTON, TC_TRIGGER, TC_SMALL, TC_MENU, TC_CLICK };
/* touch=: in the games and the menus (auto), the games only, the menus
 * only, nowhere */
enum { TM_ALL, TM_GAME, TM_MENUS, TM_OFF };
enum { AX_L, AX_R, AX_C };
enum { AY_T, AY_B };

typedef struct TouchCtl {
    const char *key;        /* its name in touch.layout */
    const char *label;
    int kind;
    int out;                /* a button's or trigger's analog index, a small one's or a click's NC_PAD_* bit, a stick's 0/1 */
    int ax, ay;             /* the screen's edge it keeps to */
    float x, y, r;          /* its place from that edge and its radius (half its width), in 720ths of the height */
    UiColor color;
} TouchCtl;

#define FACE(r_, g_, b_) ((UiColor){r_, g_, b_, 0xFF})

static const TouchCtl k_ctl[] = {
    {"ls", "", TC_STICK, 0, AX_L, AY_B, 190, 250, 95, FACE(0xE0, 0xE8, 0xDC)},
    {"dpad", "", TC_DPAD, 0, AX_L, AY_B, 400, 115, 72, FACE(0xE0, 0xE8, 0xDC)},
    {"rs", "", TC_STICK, 1, AX_R, AY_B, 430, 115, 78, FACE(0xE0, 0xE8, 0xDC)},
    {"a", "A", TC_BUTTON, 0, AX_R, AY_B, 175, 175, 42, FACE(0x5C, 0xC8, 0x3A)},
    {"b", "B", TC_BUTTON, 1, AX_R, AY_B, 88, 262, 42, FACE(0xE8, 0x4A, 0x3C)},
    {"x", "X", TC_BUTTON, 2, AX_R, AY_B, 262, 262, 42, FACE(0x3A, 0x8C, 0xE8)},
    {"y", "Y", TC_BUTTON, 3, AX_R, AY_B, 175, 349, 42, FACE(0xF0, 0xC8, 0x30)},
    {"black", "", TC_BUTTON, 4, AX_R, AY_B, 80, 425, 30, FACE(0x18, 0x18, 0x18)},
    {"white", "", TC_BUTTON, 5, AX_R, AY_B, 160, 455, 30, FACE(0xF4, 0xF4, 0xF4)},
    {"lt", "LT", TC_TRIGGER, 6, AX_L, AY_T, 110, 70, 80, FACE(0xE0, 0xE8, 0xDC)},
    {"rt", "RT", TC_TRIGGER, 7, AX_R, AY_T, 110, 70, 80, FACE(0xE0, 0xE8, 0xDC)},
    {"back", "BACK", TC_SMALL, NC_PAD_BACK, AX_C, AY_T, -120, 48, 48, FACE(0xE0, 0xE8, 0xDC)},
    {"start", "START", TC_SMALL, NC_PAD_START, AX_C, AY_T, 120, 48, 48, FACE(0xE0, 0xE8, 0xDC)},
    {"menu", "", TC_MENU, 0, AX_C, AY_T, 0, 48, 28, FACE(0xE0, 0xE8, 0xDC)},
    /* the sticks' clicks as buttons of their own (touch.sticks: not with tap) */
    {"l3", "L3", TC_CLICK, NC_PAD_LTHUMB, AX_L, AY_B, 190, 437, 34, FACE(0xE0, 0xE8, 0xDC)},
    {"r3", "R3", TC_CLICK, NC_PAD_RTHUMB, AX_R, AY_B, 440, 270, 34, FACE(0xE0, 0xE8, 0xDC)},
};
#define NCTL ((int)(sizeof(k_ctl) / sizeof(k_ctl[0])))
#define NFINGER 10

static struct {
    int mode;               /* TM_*: where it shows */
    int opacity;            /* 10..100 */
    bool clicks;            /* L3 and R3 on the screen, the sticks only steer (touch.sticks: not with tap) */
    float dx[NCTL], dy[NCTL], size[NCTL];   /* as the editor left them */
    /* the overlay's last frame: its size and place in the window */
    float uw, uh, scale, ox;
    struct {
        SDL_FingerID id;
        int ctl;            /* -1: none (a finger the controller let pass) */
        float lx, ly;       /* its last place (the editor's drag) */
        bool dead;          /* down beside a control: nothing's, the menu's neither */
        bool still;         /* down on a stick in the menus, or beside one, and not moved yet: a tap (touch_take_tap) */
        float x0, y0;       /* where it went down, */
        uint64_t t0;        /* and when (ms) */
        bool click;         /* still: the stick's click, once it isn't a tap */
        bool on;
    } f[NFINGER];
    struct {
        int held;           /* fingers on it */
        float vx, vy;       /* a stick's, -1..1 (y down) */
        uint16_t dpad;
        bool click;         /* a stick's: tapped twice, held */
        uint64_t up_at;     /* its last finger's lift (ms) */
        uint64_t until;     /* pressed at least till then (ms): a tap shorter than a refresh still counts */
    } s[NCTL];
    bool menu;              /* the menu button pressed (touch_take_menu) */
    bool tap;               /* a stick tapped in the menus (touch_take_tap) */
    int vibrate;            /* touch.vibrate: 0 off, 1 the touch controller's, 2 always */
    bool no_vib;            /* the phone has no vibrator */
    int vib_strength;       /* the last pulse's (1..255) */
    uint64_t vib_until;     /* its end (ms), 0 still */
    uint16_t vib_m;         /* the game's last strength */
    uint64_t vib_changed;   /* when it last changed (ms) */
    bool configured;        /* touch_config called */
    int player;             /* touch_set_player's, -2 not told yet */
    bool menus;             /* touch_in_menus's: the menus' screens, not the game */
    bool menu_btn;          /* its menu button there (a game's menu: it closes it) */
    bool editing;
    int sel;                /* the editor's control, -1 none */
    int bar_hit;            /* the editor's bar button under a finger */
} g_tc = {.opacity = 60, .sel = -1, .bar_hit = -1, .player = -2, .menu_btn = true};

void touch_config(const char *mode, int opacity, const char *layout, const char *vibrate, const char *sticks)
{
    g_tc.configured = true;
    g_tc.mode = !mode                    ? TM_ALL
                : !strcmp(mode, "game")  ? TM_GAME
                : !strcmp(mode, "menus") ? TM_MENUS
                : !strcmp(mode, "off")   ? TM_OFF
                                         : TM_ALL;    /* (auto; "on" from a test build too) */
    g_tc.vibrate = !vibrate || !*vibrate ? 1 : !strcmp(vibrate, "always") ? 2 : atoi(vibrate) != 0;
    g_tc.opacity = opacity < 10 ? 10 : opacity > 100 ? 100 : opacity;
    g_tc.clicks = !sticks || strcmp(sticks, "tap") != 0;
    for (int i = 0; i < NCTL; i++) {
        g_tc.dx[i] = g_tc.dy[i] = 0;
        g_tc.size[i] = 100;
    }
    /* "<name>:<x>,<y>,<size>;..." */
    for (const char *p = layout; p && *p;) {
        const char *colon = strchr(p, ':'), *end = strchr(p, ';');
        if (!end) {
            end = p + strlen(p);
        }
        if (colon && colon < end) {
            for (int i = 0; i < NCTL; i++) {
                if ((size_t)(colon - p) == strlen(k_ctl[i].key) && !strncmp(p, k_ctl[i].key, (size_t)(colon - p))) {
                    float x = 0, y = 0, s = 100;
                    if (sscanf(colon + 1, "%f,%f,%f", &x, &y, &s) >= 2) {
                        g_tc.dx[i] = x;
                        g_tc.dy[i] = y;
                        g_tc.size[i] = s < 50 ? 50 : s > 200 ? 200 : s;
                    }
                }
            }
        }
        p = *end ? end + 1 : end;
    }
}

void touch_set_player(int p)
{
    g_tc.player = p;
}

void touch_in_menus(bool menus, bool menu_button)
{
    if (menus != g_tc.menus) {
        touch_release_all();    /* (fingers held over the change: their lifts come to the other side) */
    }
    g_tc.menus = menus;
    g_tc.menu_btn = menu_button;
}

bool touch_shown(void)
{
    if (!g_tc.configured) {
        touch_config(NULL, 60, NULL, NULL, NULL);     /* (a run with no settings read: the Xbox dashboard's) */
    }
    if (g_tc.editing) {
        return true;
    }
    /* in a game, a player's controller (set to it, or player 1's on auto
     * with no controller connected); in the menus, the way round them while
     * no controller is (a player set to it keeps it there too); where its
     * setting has it */
    if (g_tc.mode == TM_OFF || g_tc.mode == (g_tc.menus ? TM_GAME : TM_MENUS)) {
        return false;
    }
    const int p = g_tc.player != -2 ? g_tc.player : SDL_HasGamepad() ? -1 : 0;
    return p >= 0 || (g_tc.menus && !SDL_HasGamepad());
}

/* a control left out here: the menu button in the menus outside a game, L3
 * and R3 while the sticks have their own clicks, and in the menus (over
 * their rows, for nothing) */
static bool hidden(int i)
{
    if (k_ctl[i].kind == TC_CLICK) {
        return !g_tc.clicks || (g_tc.menus && !g_tc.editing);
    }
    return k_ctl[i].kind == TC_MENU && g_tc.menus && !g_tc.menu_btn && !g_tc.editing;
}

/* a control's centre and radius, in the overlay's units */
static void place(int i, float *cx, float *cy, float *r)
{
    const TouchCtl *c = &k_ctl[i];
    const float W = g_tc.uw, H = g_tc.uh;
    *cx = (c->ax == AX_L ? c->x : c->ax == AX_R ? W - c->x : W / 2 + c->x) + g_tc.dx[i];
    *cy = (c->ay == AY_T ? c->y : H - c->y) + g_tc.dy[i];
    *r = c->r * g_tc.size[i] / 100.0f;
}

/* the control under (x, y), the nearest of those it's on (a margin round
 * each), -1 none; only those of kind `only` if >= 0 */
static int hit(float x, float y, int only)
{
    int best = -1;
    float best_d = 1e9f;
    for (int i = 0; i < NCTL; i++) {
        const TouchCtl *c = &k_ctl[i];
        if ((only >= 0 && c->kind != only) || hidden(i)) {
            continue;
        }
        float cx, cy, r;
        place(i, &cx, &cy, &r);
        const float dx = x - cx, dy = y - cy;
        bool in;
        if (c->kind == TC_TRIGGER || c->kind == TC_SMALL) {
            const float hw = r * 1.15f, hh = (c->kind == TC_TRIGGER ? r * 0.42f : r * 0.36f) + 14;
            in = fabsf(dx) < hw && fabsf(dy) < hh;
        } else {
            const float m = c->kind == TC_STICK ? 1.35f : c->kind == TC_DPAD ? 1.45f : 1.3f;
            in = dx * dx + dy * dy < r * r * m * m;
        }
        const float d = dx * dx + dy * dy;
        if (in && d < best_d) {
            best = i;
            best_d = d;
        }
    }
    return best;
}

/* (x, y) beside a control, a margin round the place it takes: a finger
 * put down a little off one presses nothing under it either (a menu's row) */
static bool near_ctl(float x, float y, bool *stick)
{
    /* 40 round what's drawn (some 3-4 mm on a phone), and at least a little
     * past where a finger takes it */
    const float m = 40, past = 12;
    *stick = false;
    for (int i = 0; i < NCTL; i++) {
        if (hidden(i)) {
            continue;
        }
        const TouchCtl *c = &k_ctl[i];
        float cx, cy, r;
        place(i, &cx, &cy, &r);
        const float dx = x - cx, dy = y - cy;
        if (c->kind == TC_TRIGGER || c->kind == TC_SMALL) {
            const float dh = c->kind == TC_TRIGGER ? r * 0.42f : r * 0.34f;
            const float hw = fmaxf(r * 1.15f + past, r + m), hh = fmaxf(dh + 14 + past, dh + m);
            if (fabsf(dx) < hw && fabsf(dy) < hh) {
                return true;
            }
        } else {
            const float drawn = c->kind == TC_DPAD ? r * 1.08f : r;
            const float taken = r * (c->kind == TC_STICK ? 1.35f : c->kind == TC_DPAD ? 1.45f : 1.3f);
            const float rr = fmaxf(taken + past, drawn + m);
            if (dx * dx + dy * dy < rr * rr) {
                *stick = c->kind == TC_STICK;
                return true;
            }
        }
    }
    return false;
}

/* a finger's place on a stick or the d-pad into its state */
static void steer(int i, float x, float y)
{
    float cx, cy, r;
    place(i, &cx, &cy, &r);
    float vx = (x - cx) / r, vy = (y - cy) / r;
    const float len = sqrtf(vx * vx + vy * vy);
    if (k_ctl[i].kind == TC_STICK) {
        /* past its ring as far as a controller's stick goes on a diagonal
         * (im_stick) */
        const float k = len > IM_STICK_PAST ? IM_STICK_PAST / len : 1;
        g_tc.s[i].vx = fmaxf(-1, fminf(1, vx * k));
        g_tc.s[i].vy = fmaxf(-1, fminf(1, vy * k));
        return;
    }
    uint16_t d = 0;
    if (len > 0.22f) {
        /* eight ways: 45 degrees each round the four */
        const float a = atan2f(-vy, vx);    /* 0 right, up positive */
        const int sector = (int)floorf((a + (float)M_PI / 8) / ((float)M_PI / 4)) & 7;
        static const uint16_t k_dir[8] = {
            NC_PAD_DPAD_RIGHT, NC_PAD_DPAD_RIGHT | NC_PAD_DPAD_UP, NC_PAD_DPAD_UP, NC_PAD_DPAD_UP | NC_PAD_DPAD_LEFT,
            NC_PAD_DPAD_LEFT, NC_PAD_DPAD_LEFT | NC_PAD_DPAD_DOWN, NC_PAD_DPAD_DOWN, NC_PAD_DPAD_DOWN | NC_PAD_DPAD_RIGHT,
        };
        d = k_dir[sector];
    }
    g_tc.s[i].dpad = d;
}

static void let_go(int i)
{
    if (i < 0 || --g_tc.s[i].held > 0) {
        return;
    }
    g_tc.s[i].held = 0;
    g_tc.s[i].vx = g_tc.s[i].vy = 0;
    g_tc.s[i].click = false;
    g_tc.s[i].up_at = SDL_GetTicks();
    if (k_ctl[i].kind != TC_DPAD || SDL_GetTicks() >= g_tc.s[i].until) {
        g_tc.s[i].dpad = 0;     /* (a tapped direction kept as long as a tapped button) */
    }
}

void touch_release_all(void)
{
    for (int i = 0; i < NCTL; i++) {
        g_tc.s[i].until = 0;
        if (g_tc.s[i].held) {
            g_tc.s[i].held = 1;
            let_go(i);
        }
    }
    memset(g_tc.f, 0, sizeof(g_tc.f));
    g_tc.bar_hit = -1;
}

static void take(int i, float x, float y)
{
    if (k_ctl[i].kind == TC_STICK && !g_tc.clicks && !g_tc.s[i].held && SDL_GetTicks() - g_tc.s[i].up_at < 300) {
        g_tc.s[i].click = true;    /* tapped twice: its click, held with the finger */
    }
    if (k_ctl[i].kind == TC_MENU && !g_tc.s[i].held) {
        g_tc.menu = true;
    }
    g_tc.s[i].held++;
    g_tc.s[i].until = SDL_GetTicks() + 60;
    if (k_ctl[i].kind == TC_STICK || k_ctl[i].kind == TC_DPAD) {
        steer(i, x, y);
    }
}

/* ---- the editor ---- */

enum { BAR_SMALLER, BAR_BIGGER, BAR_FAINTER, BAR_STRONGER, BAR_RESET, BAR_DONE, BAR_N };

static void bar_box(int b, float *x, float *y, float *w, float *h)
{
    *w = 150;
    *h = 54;
    const float gap = 14, all = BAR_N * *w + (BAR_N - 1) * gap;
    *x = (g_tc.uw - all) / 2 + b * (*w + gap);
    *y = g_tc.uh / 2 - *h / 2;
}

static int bar_hit(float x, float y)
{
    for (int b = 0; b < BAR_N; b++) {
        float bx, by, bw, bh;
        bar_box(b, &bx, &by, &bw, &bh);
        if (x >= bx && x < bx + bw && y >= by && y < by + bh) {
            return b;
        }
    }
    return -1;
}

static void save(void)
{
    char layout[1024] = "";
    size_t n = 0;
    for (int i = 0; i < NCTL; i++) {
        if (g_tc.dx[i] != 0 || g_tc.dy[i] != 0 || g_tc.size[i] != 100) {
            const int k = snprintf(layout + n, sizeof(layout) - n, "%s%s:%.0f,%.0f,%.0f", n ? ";" : "", k_ctl[i].key,
                                   g_tc.dx[i], g_tc.dy[i], g_tc.size[i]);
            if (k > 0 && n + (size_t)k < sizeof(layout)) {
                n += (size_t)k;
            }
        }
    }
    Config c;
    cfg_load(&c, cfg_global_path());
    if (layout[0]) {
        cfg_set(&c, "touch.layout", layout);
    } else {
        cfg_unset(&c, "touch.layout");
    }
    if (g_tc.opacity != 60) {
        cfg_set_int(&c, "touch.opacity", g_tc.opacity);
    } else {
        cfg_unset(&c, "touch.opacity");
    }
    cfg_save(&c);
}

static void bar_do(int b)
{
    const int from = g_tc.sel >= 0 ? g_tc.sel : 0, to = g_tc.sel >= 0 ? g_tc.sel + 1 : NCTL;
    switch (b) {
    case BAR_SMALLER:
    case BAR_BIGGER:
        for (int i = from; i < to; i++) {
            const float s = g_tc.size[i] + (b == BAR_BIGGER ? 10 : -10);
            g_tc.size[i] = s < 50 ? 50 : s > 200 ? 200 : s;
        }
        break;
    case BAR_FAINTER:
        g_tc.opacity = g_tc.opacity > 20 ? g_tc.opacity - 10 : 10;
        break;
    case BAR_STRONGER:
        g_tc.opacity = g_tc.opacity < 90 ? g_tc.opacity + 10 : 100;
        break;
    case BAR_RESET:
        for (int i = 0; i < NCTL; i++) {
            g_tc.dx[i] = g_tc.dy[i] = 0;
            g_tc.size[i] = 100;
        }
        g_tc.opacity = 60;
        g_tc.sel = -1;
        break;
    case BAR_DONE:
        save();
        g_tc.editing = false;
        g_tc.sel = -1;
        break;
    }
}

void touch_edit(bool on)
{
    g_tc.editing = on;
    g_tc.sel = -1;
    g_tc.bar_hit = -1;
    for (int i = 0; i < NCTL; i++) {
        g_tc.s[i].held = 0;
        let_go(i);
        g_tc.s[i].until = 0;
        g_tc.s[i].dpad = 0;
    }
    memset(g_tc.f, 0, sizeof(g_tc.f));
}

bool touch_editing(void)
{
    return g_tc.editing;
}

/* ---- the fingers ---- */

/* a tap on a stick: lifted before this long (ms), moved less than this (720ths of the screen's height) */
enum { TAP_MS = 220, TAP_MOVE = 14 };

/* finger k no tap (moved, or held): the stick's */
static void moved(int k)
{
    g_tc.f[k].still = false;
    if (g_tc.f[k].ctl >= 0 && g_tc.f[k].click) {
        g_tc.s[g_tc.f[k].ctl].click = true;
    }
}

bool touch_at(float px, float py)
{
    if (!touch_shown() || g_tc.scale <= 0) {
        return false;
    }
    for (int i = 0; i < NFINGER; i++) {
        if (g_tc.f[i].on && (g_tc.f[i].ctl >= 0 || g_tc.f[i].dead)) {
            return true;
        }
    }
    const float x = (px - g_tc.ox) / g_tc.scale, y = py / g_tc.scale;
    bool stick;
    return hit(x, y, -1) >= 0 || near_ctl(x, y, &stick);
}

bool touch_event(const SDL_Event *e)
{
    if (!touch_shown() || g_tc.uw <= 0 || g_tc.scale <= 0) {
        for (int i = 0; i < NFINGER; i++) {
            if (g_tc.f[i].on) {
                touch_release_all();    /* (hidden with fingers on it: their lifts won't come here) */
                break;
            }
        }
        return false;
    }
    int w = 0, h = 0;
    SDL_Window *win = SDL_GetWindowFromID(e->tfinger.windowID);
    if (win) {
        SDL_GetWindowSizeInPixels(win, &w, &h);
    }
    if (w <= 0 || h <= 0) {
        return false;
    }
    const float x = (e->tfinger.x * (float)w - g_tc.ox) / g_tc.scale, y = e->tfinger.y * (float)h / g_tc.scale;
    int k = -1;
    for (int i = 0; i < NFINGER; i++) {
        if (g_tc.f[i].on && g_tc.f[i].id == e->tfinger.fingerID) {
            k = i;
        }
    }
    switch (e->type) {
    case SDL_EVENT_FINGER_DOWN: {
        if (k >= 0 && !g_tc.editing) {
            let_go(g_tc.f[k].ctl);      /* (its lift went elsewhere: a menu's; the id comes again) */
        }
        if (k < 0) {
            for (int i = 0; i < NFINGER && k < 0; i++) {
                if (!g_tc.f[i].on) {
                    k = i;
                }
            }
        }
        if (k < 0) {
            return true;
        }
        if (g_tc.editing) {
            const int b = bar_hit(x, y);
            if (b >= 0) {
                g_tc.bar_hit = b;
                g_tc.f[k] = (typeof(g_tc.f[k])){.id = e->tfinger.fingerID, .ctl = -1, .lx = x, .ly = y, .on = true};
                return true;
            }
            const int c = hit(x, y, -1);
            g_tc.sel = c;
            g_tc.f[k] = (typeof(g_tc.f[k])){.id = e->tfinger.fingerID, .ctl = c, .lx = x, .ly = y, .on = true};
            return true;
        }
        const int c = hit(x, y, -1);
        bool stick = false;
        const bool dead = c < 0 && near_ctl(x, y, &stick);
        stick |= c >= 0 && k_ctl[c].kind == TC_STICK;
        g_tc.f[k] = (typeof(g_tc.f[k])){.id = e->tfinger.fingerID, .ctl = c, .lx = x, .ly = y, .dead = dead, .on = true,
                                        .still = stick && g_tc.menus, .x0 = x, .y0 = y, .t0 = SDL_GetTicks()};
        if (c >= 0) {
            take(c, x, y);
            if (g_tc.f[k].still) {
                /* (a tap may be the row's under it: the stick's once it isn't one) */
                g_tc.s[c].vx = g_tc.s[c].vy = 0;
                g_tc.f[k].click = g_tc.s[c].click;
                g_tc.s[c].click = false;
            }
        }
        return c >= 0 || dead;
    }
    case SDL_EVENT_FINGER_MOTION: {
        if (k < 0) {
            return false;
        }
        const int c = g_tc.f[k].ctl;
        if (g_tc.editing) {
            if (c >= 0) {
                g_tc.dx[c] += x - g_tc.f[k].lx;
                g_tc.dy[c] += y - g_tc.f[k].ly;
            }
            g_tc.f[k].lx = x;
            g_tc.f[k].ly = y;
            return true;
        }
        if (g_tc.f[k].still && fabsf(x - g_tc.f[k].x0) + fabsf(y - g_tc.f[k].y0) > TAP_MOVE) {
            moved(k);
        }
        if (g_tc.f[k].still) {
            /* (nothing yet) */
        } else if (c >= 0 && (k_ctl[c].kind == TC_STICK || k_ctl[c].kind == TC_DPAD)) {
            steer(c, x, y);
        } else if (c >= 0 && k_ctl[c].kind == TC_BUTTON) {
            /* a thumb slid onto another face button: that one now */
            const int to = hit(x, y, TC_BUTTON);
            if (to >= 0 && to != c) {
                let_go(c);
                take(to, x, y);
                g_tc.f[k].ctl = to;
            }
        }
        g_tc.f[k].lx = x;
        g_tc.f[k].ly = y;
        return c >= 0 || g_tc.f[k].dead;
    }
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED: {
        if (k < 0) {
            return false;
        }
        const int c = g_tc.f[k].ctl;
        g_tc.f[k].on = false;
        if (g_tc.editing) {
            if (e->type == SDL_EVENT_FINGER_UP && g_tc.bar_hit >= 0 && bar_hit(x, y) == g_tc.bar_hit) {
                bar_do(g_tc.bar_hit);
            }
            g_tc.bar_hit = -1;
            return true;
        }
        let_go(c);
        if (g_tc.f[k].still && e->type == SDL_EVENT_FINGER_UP && SDL_GetTicks() - g_tc.f[k].t0 < TAP_MS) {
            g_tc.tap = true;
        }
        return c >= 0 || g_tc.f[k].dead;
    }
    default:
        return false;
    }
}

void touch_pad(NcPadState *s)
{
    if (!touch_shown() || g_tc.editing) {
        return;
    }
    const uint64_t now = SDL_GetTicks();
    for (int i = 0; i < NFINGER; i++) {
        if (g_tc.f[i].on && g_tc.f[i].still && now - g_tc.f[i].t0 >= TAP_MS) {
            moved(i);
            if (g_tc.f[i].ctl >= 0) {
                steer(g_tc.f[i].ctl, g_tc.f[i].lx, g_tc.f[i].ly);
            }
        }
    }
    for (int i = 0; i < NCTL; i++) {
        const TouchCtl *c = &k_ctl[i];
        if (!g_tc.s[i].held && now >= g_tc.s[i].until) {
            if (c->kind == TC_DPAD) {
                g_tc.s[i].dpad = 0;
            }
            continue;
        }
        switch (c->kind) {
        case TC_BUTTON:
        case TC_TRIGGER:
            s->analog[c->out] = 255;
            break;
        case TC_SMALL:
        case TC_CLICK:
            s->buttons |= (uint16_t)c->out;
            break;
        case TC_DPAD:
            s->buttons |= g_tc.s[i].dpad;
            break;
        case TC_STICK: {
            const int16_t ax = (int16_t)lrintf(g_tc.s[i].vx * 32767), ay = (int16_t)lrintf(-g_tc.s[i].vy * 32767);
            if (c->out == 0) {
                s->lx = ax;
                s->ly = ay;
            } else {
                s->rx = ax;
                s->ry = ay;
            }
            if (g_tc.s[i].click) {
                s->buttons |= c->out == 0 ? NC_PAD_LTHUMB : NC_PAD_RTHUMB;
            }
            break;
        }
        default:
            break;
        }
    }
}

void touch_rumble(uint16_t l, uint16_t r)
{
    const uint16_t m = l > r ? l : r;
    const uint64_t now = SDL_GetTicks();
    if (m != g_tc.vib_m) {
        g_tc.vib_m = m;
        g_tc.vib_changed = now;
    }
    /* a strength the game leaves as it is ends after a second, as a
     * controller's (SDL_RumbleGamepad's 1000 ms, sent at each change): a
     * pause doesn't keep the phone shaking */
    if (!m || now - g_tc.vib_changed > 1000 || !g_tc.vibrate || g_tc.editing ||
        (g_tc.vibrate == 1 && !touch_shown()) || g_tc.no_vib) {
        if (g_tc.vib_until > now) {
            nc_android_rumble(0, 0);
        }
        g_tc.vib_until = 0;
        return;
    }
    /* pulses of 150 ms renewed while it lasts (one left on stops by
     * itself), again at once for a strength an eighth away (not for each
     * frame's small change: the motor restarted 60 times a second) */
    const int strength = (int)(((uint32_t)m * 255 + 65534) / 65535);
    if (now + 50 >= g_tc.vib_until || abs(strength - g_tc.vib_strength) >= 32) {
        if (!nc_android_rumble(strength, 150)) {
            g_tc.no_vib = true;     /* (a phone without one) */
            return;
        }
        g_tc.vib_until = now + 150;
        g_tc.vib_strength = strength;
    }
}

bool touch_vibrate_always(void)
{
    return g_tc.vibrate == 2;
}

bool touch_take_tap(void)
{
    const bool t = g_tc.tap;
    g_tc.tap = false;
    return t;
}

bool touch_take_menu(void)
{
    const bool m = g_tc.menu;
    g_tc.menu = false;
    return m;
}

/* ---- the picture ---- */

static UiColor fade(UiColor c, float a)
{
    return ui_alpha(c, a);
}

static void draw_ctl(int i, float a)
{
    const TouchCtl *c = &k_ctl[i];
    float cx, cy, r;
    place(i, &cx, &cy, &r);
    const bool on = g_tc.s[i].held > 0;
    const UiColor shade = {0x08, 0x10, 0x06, 0xFF}, line = {0xF2, 0xFF, 0xEA, 0xFF};
    switch (c->kind) {
    case TC_STICK: {
        ui_circle(cx, cy, r, fade(shade, a * 0.45f));
        ui_ring(cx, cy, r, r, 0, 2.5f, fade(line, a * 0.55f));
        const float kx = cx + g_tc.s[i].vx * r * 0.6f, ky = cy + g_tc.s[i].vy * r * 0.6f;
        ui_circle(kx, ky, r * 0.46f, fade(c->color, a * (on ? 0.85f : 0.55f)));
        if (g_tc.s[i].click) {
            ui_ring(kx, ky, r * 0.46f, r * 0.46f, 0, 3, fade(UI_GREEN_HI, a));
        }
        break;
    }
    case TC_DPAD: {
        const float arm = r * 0.36f;
        static const uint16_t k_bit[4] = {NC_PAD_DPAD_UP, NC_PAD_DPAD_DOWN, NC_PAD_DPAD_LEFT, NC_PAD_DPAD_RIGHT};
        static const float k_dx[4] = {0, 0, -1, 1}, k_dy[4] = {-1, 1, 0, 0};
        ui_circle(cx, cy, r * 1.08f, fade(shade, a * 0.35f));
        for (int d = 0; d < 4; d++) {
            const bool p = (g_tc.s[i].dpad & k_bit[d]) != 0;
            const float bx = cx + k_dx[d] * r * 0.62f, by = cy + k_dy[d] * r * 0.62f;
            ui_round(bx - arm, by - arm, 2 * arm, 2 * arm, arm * 0.3f, fade(c->color, a * (p ? 0.85f : 0.45f)));
        }
        ui_round(cx - arm, cy - arm, 2 * arm, 2 * arm, arm * 0.2f, fade(c->color, a * 0.3f));
        break;
    }
    case TC_BUTTON: {
        ui_circle(cx, cy, r, fade(c->color, a * (on ? 0.9f : 0.5f)));
        ui_ring(cx, cy, r, r, 0, 2, fade(line, a * (on ? 0.9f : 0.45f)));
        if (c->label[0]) {
            const float sz = r * 0.9f;
            ui_text(cx, cy - sz * 0.59f, c->label, sz, UI_FONT_BOLD, fade(UI_WHITE, a), UI_ALIGN_CENTER);
        }
        break;
    }
    case TC_TRIGGER:
    case TC_SMALL: {
        const float hw = r, hh = c->kind == TC_TRIGGER ? r * 0.42f : r * 0.34f;
        ui_round(cx - hw, cy - hh, 2 * hw, 2 * hh, hh, fade(shade, a * (on ? 0.75f : 0.45f)));
        ui_round_outline(cx - hw, cy - hh, 2 * hw, 2 * hh, hh, 2, fade(line, a * (on ? 0.95f : 0.5f)));
        const float sz = hh * 0.95f;
        ui_text(cx, cy - sz * 0.59f, c->label, sz, UI_FONT_BOLD, fade(UI_WHITE, a * (on ? 1.0f : 0.8f)),
                UI_ALIGN_CENTER);
        break;
    }
    case TC_CLICK: {
        ui_circle(cx, cy, r, fade(shade, a * (on ? 0.75f : 0.45f)));
        ui_ring(cx, cy, r, r, 0, 2, fade(line, a * (on ? 0.95f : 0.5f)));
        const float sz = r * 0.78f;
        ui_text(cx, cy - sz * 0.59f, c->label, sz, UI_FONT_BOLD, fade(UI_WHITE, a * (on ? 1.0f : 0.8f)),
                UI_ALIGN_CENTER);
        break;
    }
    case TC_MENU: {
        ui_circle(cx, cy, r, fade(shade, a * (on ? 0.75f : 0.45f)));
        ui_ring(cx, cy, r, r, 0, 2, fade(line, a * 0.5f));
        for (int l = -1; l <= 1; l++) {
            ui_rect(cx - r * 0.45f, cy + l * r * 0.3f - 1.5f, r * 0.9f, 3, fade(UI_WHITE, a * 0.85f));
        }
        break;
    }
    default:
        break;
    }
    if (g_tc.editing && i == g_tc.sel) {
        ui_ring(cx, cy, r * 1.25f, r * 1.25f, 0, 3, UI_GREEN_HI);
    }
}

static void draw_all(void)
{
    g_tc.uw = ui_w();
    g_tc.uh = ui_h();
    g_tc.scale = ui_scale();
    g_tc.ox = 0;
    if (!touch_shown()) {
        return;
    }
    const float a = g_tc.opacity / 100.0f;
    for (int i = 0; i < NCTL; i++) {
        if (!hidden(i)) {
            draw_ctl(i, g_tc.editing ? fmaxf(a, 0.5f) : a);
        }
    }
    if (!g_tc.editing) {
        return;
    }
    static const enum UiStr k_bar[BAR_N] = {S_TOUCH_SMALLER, S_TOUCH_BIGGER, S_TOUCH_FAINTER,
                                            S_TOUCH_STRONGER, S_TOUCH_RESET, S_TOUCH_DONE};
    float bx, by, bw, bh;
    bar_box(0, &bx, &by, &bw, &bh);
    {
        /* the hint on a panel of its own, over any picture */
        const float tw = fminf(ui_text_width(T(S_TOUCH_HINT), 20, UI_FONT_REGULAR), g_tc.uw - 80) + 48;
        ui_round((g_tc.uw - tw) / 2, by - 62, tw, 40, 20, UI_PANEL);
        ui_text_fit(g_tc.uw / 2, by - 42 - 20 * 0.59f, T(S_TOUCH_HINT), 20, UI_FONT_REGULAR, UI_WHITE,
                    UI_ALIGN_CENTER, g_tc.uw - 80);
    }
    for (int b = 0; b < BAR_N; b++) {
        bar_box(b, &bx, &by, &bw, &bh);
        const bool down = g_tc.bar_hit == b;
        ui_round(bx, by, bw, bh, 12, down ? (UiColor){0x3E, 0x7A, 0x12, 0xF0} : UI_PANEL);
        ui_round_outline(bx, by, bw, bh, 12, 1.5f, b == BAR_DONE ? UI_GREEN_HI : UI_GREEN);
        ui_text_fit(bx + bw / 2, by + bh / 2 - 18 * 0.59f, T(k_bar[b]), 18, UI_FONT_REGULAR, UI_WHITE,
                    UI_ALIGN_CENTER, bw - 12);
    }
}

void touch_draw(void)
{
    /* over the whole screen: the menus' 4:3 area (ui43) doesn't squeeze it */
    ui_whole_begin();
    draw_all();
    ui_whole_end();
}
#endif
