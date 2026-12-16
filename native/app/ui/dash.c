/*
 * xbased front end — the dashboard (dash.h): its loop, input, lists, and
 * the main, games and game screens. Settings, controls, memory and online
 * are in dash_settings.c, dash_memory.c.
 */
#include "native/app/ui/dash.h"
#include "native/app/ui/console_cfg.h"
#include "native/app/ui/dash_int.h"
#include "native/app/ui/dash_disc.h"
#include "native/app/soundtracks.h"
#include "native/app/ui/input_map.h"
#include "native/app/ui/pointer.h"
#include "native/app/ui/shortcut.h"
#include "native/app/ui/sound.h"
#include "native/app/ui/update.h"
#include "native/app/win_auto.h"
#include "native/app/win_session.h"
#include "native/core/nc.h"
#include "native/arcade/card.h"
#include "native/arcade/chihiro.h"
#include "native/arcade/jvs.h"
#include "native/arcade/pic.h"
#include "native/arcade/profiles.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>

#include "native/app/win_aslr.h"
#else
#include <unistd.h>
#endif

#include "xbased_version.h"         /* XBASED_VERSION (cmake/app_win.cmake) */
#ifdef XBASED_UWP
#include "native/compat/uwp/uwp.h"
#endif

Dash D;
static SDL_Window *g_win;
/* the in-game menu's (dash_ingame): a game runs, its kernel the EEPROM's
 * writer till it ends; the settings meet the EEPROM back in the dashboard */
static bool g_game_running;
/* the dashboard's: a game of this data folder runs that isn't its own
 * child (started on its own beside it, win_session.h): the gamepads the
 * game's alone, no game started from here meanwhile */
static bool g_game_elsewhere;
static float g_help_under;  /* under the last list begun: where its help goes (dash_help_draw) */
static void (*g_fs_hook)(void);

void dash_set_fullscreen_hook(void (*toggle)(void))
{
    g_fs_hook = toggle;
}

SDL_Window *dash_win(void)
{
    return g_win;
}

static bool (*g_ptr_hook)(float *x, float *y);
static void (*g_pump_hook)(void);

void dash_set_pointer_hook(bool (*where)(float *x, float *y))
{
    g_ptr_hook = where;
}

void dash_set_pump_hook(void (*pump)(void))
{
    g_pump_hook = pump;
}

static bool (*g_front_hook)(void);

void dash_set_front_hook(bool (*front)(void))
{
    g_front_hook = front;
}
static UiTex *g_layer, *g_prev;   /* this screen's foreground, the last one's */
static float g_trans = 1;               /* the transition's progress, 0-1 */
static int g_trans_dir = 1;
static SDL_Gamepad *g_pads[8];
static SDL_JoystickID g_last_pad;

/* The controllers open as SDL has them connected now: one plugged in while a
 * game ran (its events only drained here then) or whose event went by is
 * opened, one gone is closed. A controller connected during a game drove the
 * game and not the menu after it (#514). */
static void pads_sync(void)
{
    for (int i = 0; i < 8; i++) {
        if (g_pads[i] && !SDL_GamepadConnected(g_pads[i])) {
            SDL_CloseGamepad(g_pads[i]);
            g_pads[i] = NULL;
        }
    }
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int k = 0; ids && k < n; k++) {
        bool open = wh_is_wheel(ids[k]);    /* (a wheel: wheel.c's, #556) */
        for (int i = 0; i < 8 && !open; i++) {
            open = g_pads[i] && SDL_GetGamepadID(g_pads[i]) == ids[k];
        }
        for (int i = 0; i < 8 && !open; i++) {
            if (!g_pads[i]) {
                g_pads[i] = SDL_OpenGamepad(ids[k]);
                open = true;
            }
        }
    }
    SDL_free(ids);
    wh_sync();
}

SDL_Gamepad *dash_active_pad(void)
{
    for (int i = 0; i < 8; i++) {
        if (g_pads[i] && SDL_GetGamepadID(g_pads[i]) == g_last_pad) {
            return g_pads[i];
        }
    }
    for (int i = 0; i < 8; i++) {
        if (g_pads[i]) {
            return g_pads[i];
        }
    }
    /* in game the controllers were opened before the menu: one of them */
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    SDL_Gamepad *g = NULL;
    for (int k = 0; k < n && !g; k++) {
        g = wh_is_wheel(ids[k]) ? NULL : SDL_OpenGamepad(ids[k]);
    }
    SDL_free(ids);
    if (g) {
        g_pads[0] = g;
    }
    return g;
}

SDL_Gamepad *dash_player_pad(int p, int device)
{
    if (device < 0) {
        return NULL;
    }
    if (device == 0) {
        for (int i = 0, k = 0; i < 8; i++) {
            if (g_pads[i] && k++ == p) {
                return g_pads[i];
            }
        }
        return NULL;
    }
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    SDL_Gamepad *g = ids && device <= n ? SDL_GetGamepadFromID(ids[device - 1]) : NULL;
    SDL_free(ids);
    return g;
}

int dash_player_wheel(int p, int device)
{
    if (device > IM_DEV_WHEEL) {
        const int k = device - IM_DEV_WHEEL - 1;
        return k < wh_count() ? k : -1;
    }
    if (device != 0 || dash_player_pad(p, 0)) {
        return -1;
    }
    /* auto: the wheels in turn for the players without a gamepad of their own */
    int k = 0;
    for (int q = 0; q < p; q++) {
        k += im_device_for(&D.global, D.editing_game ? &D.game : NULL, q) == 0 && !dash_player_pad(q, 0);
    }
    return k < wh_count() ? k : -1;
}

/* ------------------------------------------------------------ screens */

/* The old "sgsr" upscaler became AMD FSR 1 (1.0.11): a setting that chose it
 * chooses FSR, written so; true when it changed. */
static bool upscale_migrate(Config *c)
{
    const char *v = cfg_get(c, "upscale");
    if (v && !strcmp(v, "sgsr")) {
        cfg_set(c, "upscale", "fsr");
        return true;
    }
    return false;
}

/* A settings file as this build keeps it: the upscaler's old name, and the
 * sticks' settings for both turned into each stick's own (#404); true when
 * something changed. */
static bool cfg_migrate(Config *c)
{
    const bool up = upscale_migrate(c);
    const bool st = im_stick_split(c);
    return up || st;
}

/* a text field's typing ends with its screen (B can leave one mid-word) */
static void typing_off(void)
{
    if (D.typing) {
        D.typing = false;
        D.edit_key = NULL;
        SDL_StopTextInput(SDL_GetKeyboardFocus());
    }
}

void dash_push(enum Screen s)
{
    typing_off();
    if (D.sp < 15) {
        D.stack[++D.sp] = s;
        D.anim = 0;
    }
}

void dash_pop(void)
{
    typing_off();
    if (D.ask) {
        D.ask = NULL;
        return;
    }
    if (D.sp > 0) {
        if (dash_top() == SCR_GAME_SETTINGS || dash_top() == SCR_MODS || dash_top() == SCR_PADMAP) {
            dash_save_cfg();
        }
        D.sp--;
        D.anim = 0;
        /* (back on a screen a game's settings opened: still the game's) */
        D.editing_game = dash_top() == SCR_GAME_SETTINGS || dash_top() == SCR_MODS ||
                         ((dash_top() == SCR_PADMAP || dash_top() == SCR_STICKS || dash_top() == SCR_TRIGGERS) &&
                          D.editing_game);
    }
}

enum Screen dash_top(void)
{
    return D.stack[D.sp];
}

void dash_toast(const char *msg)
{
    snprintf(D.toast, sizeof(D.toast), "%s", msg);
    /* time to read it: longer for a longer one */
    const double t = 3 + strlen(D.toast) / 30.0;
    D.toast_until = ui_time() + (t < 12 ? t : 12);
    D.toast_row.on = false;
}

void dash_toast_row(const char *msg, const char *key)
{
    dash_toast(msg);
    const enum Screen top = dash_top();
    D.toast_row.on = true;
    D.toast_row.top = top;
    D.toast_row.sp = D.sp;
    D.toast_row.tab = D.tab;
    D.toast_row.sel = D.sel[top];
    D.toast_row.key = key;
}

/* a setting changed: its warning (if showing) goes, the new value may bring its own */
void dash_toast_row_done(const char *key)
{
    if (D.toast_row.on && D.toast_row.key && !strcmp(D.toast_row.key, key)) {
        D.toast_row.on = false;
        D.toast_until = 0;
    }
}

bool dash_toast_on(void)
{
    if (D.toast_row.on) {
        const int t = D.toast_row.top;
        if (dash_top() != t || D.sp != D.toast_row.sp || D.tab != D.toast_row.tab || D.sel[t] != D.toast_row.sel) {
            D.toast_row.on = false;
            D.toast_until = 0;
        }
    }
    return D.toast[0] && ui_time() < D.toast_until;
}

/* s in lines no wider than max_w (at spaces; CJK, which has none, between
 * characters): their count, at most max. */
int dash_wrap_lines(const char *s, float size, int font, float max_w, char lines[][512], int max)
{
    int nl = 0;
    while (*s && nl < max) {
        size_t n = 0, last_space = 0;
        char *line = lines[nl];
        while (s[n] && n < 511) {
            line[n] = s[n];
            line[n + 1] = 0;
            const unsigned char *u = (const unsigned char *)s + n;
            if (s[n] == ' ') {
                last_space = n;
            } else if (n > 0 && u[0] >= 0xE3 && u[0] <= 0xE9 && !(u[0] == 0xE3 && u[1] == 0x80)) {
                /* before kana and CJK ideographs too (U+3040-9FFF), as
                 * Japanese and Chinese break lines; not before their 、。」
                 * marks (U+3000-303F); Korean breaks at its spaces */
                last_space = n;
            }
            if (ui_text_width(line, size, font) > max_w) {
                if (last_space) {
                    n = last_space;
                } else {
                    while (n > 1 && (s[n] & 0xC0) == 0x80) {
                        n--;
                    }
                }
                break;
            }
            n++;
        }
        snprintf(line, 512, "%.*s", (int)n, s);
        nl++;
        s += n ? n : 1;
        while (*s == ' ') {
            s++;
        }
    }
    return nl;
}

/* The toast: a line, or lines wrapped to the screen's width (from the
 * bottom up), in a rounded box. */
static void draw_toast(void)
{
    const float W = ui_w();
    char lines[8][512];
    const int nl = dash_wrap_lines(D.toast, 22, UI_FONT_REGULAR, W - 240, lines, 8);
    float widest = 0;
    for (int i = 0; i < nl; i++) {
        const float w = ui_text_width(lines[i], 22, UI_FONT_REGULAR);
        widest = w > widest ? w : widest;
    }
    const float tw = widest + 40, th = 14 + 30.0f * (float)nl, y = ui_h() - 76 - th;
    ui_round((W - tw) / 2, y, tw, th, 22, (UiColor){0x10, 0x30, 0x08, 0xF0});
    ui_round_outline((W - tw) / 2, y, tw, th, 22, 1.5f, UI_GREEN);
    for (int i = 0; i < nl; i++) {
        ui_text(W / 2, y + 10 + 30.0f * (float)i, lines[i], 22, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_CENTER);
    }
}

/* the clock's left end this frame (draw_header), 0 if no screen drew one */
static float g_clock_left;

/* While the library is read: the games so far, in a corner, on every
 * screen; what's there can be played meanwhile. Beside the clock where a
 * screen has one: under it is the day. */
static void draw_scan_badge(void)
{
    const float W = ui_w(), h = 28, y = g_clock_left > 0 ? 30 : 78;
    char t[96];
    snprintf(t, sizeof(t), T(S_LOADING_GAMES), lib_count());
    const float tw = ui_text_width(t, 18, UI_FONT_REGULAR), w = tw + 58;
    const float x = (g_clock_left > 0 ? g_clock_left - 24 : W - 60) - w;
    ui_round(x, y, w, h, h / 2, (UiColor){0x10, 0x30, 0x08, 0xE0});
    ui_round_outline(x, y, w, h, h / 2, 1, UI_GREEN_DIM);
    /* an orbit turning, as the menu's orb's: it's working */
    ui_ring(x + 19, y + h / 2, 9, 3.5f, (float)ui_time() * 4.0f, 2, UI_GREEN_HI);
    ui_circle(x + 19, y + h / 2, 3, UI_GREEN_HI);
    ui_text(x + 36, y + 4, t, 18, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_LEFT);
}

void dash_ask(const char *q, void (*on_yes)(Dash *))
{
    D.ask = q;
    D.on_yes = on_yes;
    D.nchoices = 0;
}

void dash_choose(const char *q, const char *const *choices, int n, void (*on_choice)(Dash *, int))
{
    snprintf(D.ask_buf, sizeof(D.ask_buf), "%s", q);
    D.ask = D.ask_buf;
    D.nchoices = n < 1 ? 1 : n > 3 ? 3 : n;    /* one: a notice and its OK */
    for (int i = 0; i < D.nchoices; i++) {
        D.choices[i] = choices[i];
    }
    D.on_choice = on_choice;
}


#ifdef XBASED_UWP
/* The Xbox: the settings written on a thread of their own, from copies, in
 * the order saved (a file on the USB drive is the broker's quarter second a
 * step and a save is several: it stood the menu still for a second and
 * more). dash_save_wait waits for them before the app ends or restarts. */
typedef struct SaveJob {
    struct SaveJob *next;
    Config *global, *game;  /* game: NULL none */
    char gone[1024];        /* a game's file taken away ("" none) */
    bool sync;              /* cc_sync after */
} SaveJob;

static struct {
    SDL_Mutex *mu;
    SDL_Condition *cv;
    SDL_Thread *th;
    SaveJob *head, *tail;
    bool busy;
} SV;

static int save_thread(void *arg)
{
    (void)arg;
    SDL_LockMutex(SV.mu);
    for (;;) {
        while (!SV.head) {
            SDL_WaitCondition(SV.cv, SV.mu);
        }
        SaveJob *j = SV.head;
        SV.head = j->next;
        if (!SV.head) {
            SV.tail = NULL;
        }
        SV.busy = true;
        SDL_UnlockMutex(SV.mu);
        cfg_save(j->global);
        if (j->sync) {
            cc_sync(j->global);
        }
        if (j->game) {
            cfg_save(j->game);
        }
        if (j->gone[0]) {
            remove(j->gone);
        }
        free(j->global);
        free(j->game);
        free(j);
        SDL_LockMutex(SV.mu);
        SV.busy = false;
        SDL_BroadcastCondition(SV.cv);
    }
    return 0;
}

static bool save_behind(void)
{
    if (!SV.th) {
        SV.mu = SV.mu ? SV.mu : SDL_CreateMutex();
        SV.cv = SV.cv ? SV.cv : SDL_CreateCondition();
        SV.th = SV.mu && SV.cv ? SDL_CreateThread(save_thread, "dash.save", NULL) : NULL;
    }
    if (!SV.th) {
        return false;
    }
    SaveJob *j = calloc(1, sizeof(*j));
    Config *g = j ? malloc(sizeof(*g)) : NULL;
    const bool game = D.cur && D.game.path[0] && D.game.n;
    Config *gm = game && g ? malloc(sizeof(*gm)) : NULL;
    if (!j || !g || (game && !gm)) {
        free(j);
        free(g);
        free(gm);
        return false;
    }
    *g = D.global;
    if (gm) {
        *gm = D.game;
    }
    j->global = g;
    j->game = gm;
    if (D.cur && D.game.path[0] && !D.game.n) {
        snprintf(j->gone, sizeof(j->gone), "%s", D.game.path);
    }
    j->sync = !g_game_running;
    SDL_LockMutex(SV.mu);
    if (SV.tail) {
        SV.tail->next = j;
    } else {
        SV.head = j;
    }
    SV.tail = j;
    SDL_SignalCondition(SV.cv);
    SDL_UnlockMutex(SV.mu);
    return true;
}

void dash_save_wait(void)
{
    lib_save_wait();        /* playtime.txt's too */
    if (!SV.th) {
        return;
    }
    SDL_LockMutex(SV.mu);
    while (SV.head || SV.busy) {
        SDL_WaitCondition(SV.cv, SV.mu);
    }
    SDL_UnlockMutex(SV.mu);
}
#endif

void dash_save_cfg(void)
{
#ifdef XBASED_UWP
    if (save_behind()) {
        return;
    }
#endif
    cfg_save(&D.global);
    if (!g_game_running) {
        cc_sync(&D.global); /* the console's language and video flags: the EEPROM's too */
    }
    if (D.cur && D.game.path[0]) {
        if (D.game.n) {
            cfg_save(&D.game);
        } else {
            remove(D.game.path);   /* nothing set: the global settings */
        }
    }
}

float ease(float t)
{
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    return 1 - (1 - t) * (1 - t) * (1 - t);
}

/* ------------------------------------------------------------ input */

static double g_rep_at;
static int g_rep_dir;   /* held: 1 up 2 down 3 left 4 right */

static void held(int dir, bool down)
{
    if (down) {
        g_rep_dir = dir;
        g_rep_at = ui_time() + 0.38;
    } else if (g_rep_dir == dir) {
        g_rep_dir = 0;
    }
}

static void press(int dir)
{
    D.in.up |= dir == 1;
    D.in.down |= dir == 2;
    D.in.left |= dir == 3;
    D.in.right |= dir == 4;
    D.in.any = true;
}

static double g_cursor_at;  /* when the pointer showed; 0 hidden */

static void cursor(bool show)
{
    if (show) {
        if (g_cursor_at <= 0) {
            SDL_ShowCursor();
        }
        g_cursor_at = ui_time();
    } else if (g_cursor_at > 0) {
#ifdef XBASED_UWP
        ptr_hide(g_win);
#else
        SDL_HideCursor();
#endif
        g_cursor_at = 0;
    }
}

/* In a game's menu: the shortcuts that opened it (dash_ingame), so that
 * pressing it again closes it as Resume does (#404) */
static ImMap g_ig_map;

/* the menu's shortcut on the controller, its button as pressed (im_face's) */
static bool menu_pad_shortcut(const SDL_GamepadButtonEvent *b, int button)
{
    SDL_Gamepad *gp = SDL_GetGamepadFromID(b->which);
    int code = IM_HKP_NONE;
    if (button == SDL_GAMEPAD_BUTTON_GUIDE) {
        code = IM_HKP_GUIDE;
    } else if (button == SDL_GAMEPAD_BUTTON_TOUCHPAD) {
        code = IM_HKP_TOUCHPAD;
    } else if (button == SDL_GAMEPAD_BUTTON_MISC1) {
        code = IM_HKP_SHARE;
    } else if (gp && SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_GUIDE)) {
        code = IM_HKP_WITH + button;
    } else if (gp && button != SDL_GAMEPAD_BUTTON_BACK && SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_BACK)) {
        code = IM_HKP_BACK_WITH + button;
    }
    return code != IM_HKP_NONE && code == g_ig_map.hk_pad[IM_HK_MENU];
}

#ifdef XBASED_UWP
static bool g_pad_first;  /* (poll_input; each UI's start sets it) */
#endif

/* the controllers another program's while this window is behind it, when
 * asked (pad.bgignore, #592; the Xbox has no such setting) */
static bool pads_away(void)
{
#ifdef XBASED_UWP
    (void)g_front_hook;
    return false;
#else
    if (g_game_elsewhere) {
        return true;
    }
    if (!g_win || !cfg_bool(&D.global, "pad.bgignore", false)) {
        return false;
    }
    return g_front_hook ? !g_front_hook() : !(SDL_GetWindowFlags(g_win) & SDL_WINDOW_INPUT_FOCUS);
#endif
}

/* The clipboard's text for a one-line field (#603): its first line (empty
 * ones before it skipped), its spaces as they are ("Big " put in a name),
 * tabs and other control characters as spaces, as many whole characters as
 * fit in cap */
static void clip_line(char *out, size_t cap)
{
    out[0] = 0;
    char *t = SDL_HasClipboardText() ? SDL_GetClipboardText() : NULL;
    if (!t) {
        return;
    }
    const char *s = t;
    while (*s == '\r' || *s == '\n') {
        s++;
    }
    size_t n = 0;
    for (; *s && *s != '\r' && *s != '\n' && n + 1 < cap; s++) {
        out[n++] = (unsigned char)*s < 0x20 || *s == 0x7F ? ' ' : *s;
    }
    if (*s && *s != '\r' && *s != '\n') {
        /* cut: not inside a character */
        while (n > 0 && ((unsigned char)s[0] & 0xC0) == 0x80) {
            s--;
            n--;
        }
    }
    out[n] = 0;
    SDL_free(t);
}

/* The pointer where it was last taken as moved (the screen's): a window
 * shown, raised or placed under a pointer at rest sent moves of its own
 * (a dashboard back in front after a game, the selection gone to the row
 * under the pointer, A opening Settings for Games) */
static float g_ptr_gx, g_ptr_gy;
static bool g_ptr_known;

static void pointer_rest(void)
{
    SDL_GetGlobalMouseState(&g_ptr_gx, &g_ptr_gy);
    g_ptr_known = true;
}

static void poll_input(void)
{
    static float ax[2];
    static bool s_held;     /* the left button down (its release not seen yet) */
    static bool s_shift;    /* Shift down as of the events read so far (a click's, in its order) */
    In *in = &D.in;
#ifdef XBASED_UWP
    /* the Xbox: its controller's buttons in the hints until a keyboard is
     * used (no press yet showed Enter and Esc on a console), in each of
     * the dashboard and the in-game menu (one process for both) */
    if (g_pad_first) {
        g_pad_first = false;
        in->pad = true;
    }
#endif
    const bool pad = in->pad;
    memset(in, 0, sizeof(*in));
    in->pad = pad;
    in->pad_button = -1;
    in->mouse_button = 0;
    im_set_face(&D.global);
    if (g_pump_hook) {
        g_pump_hook();  /* the session frame's mouse, as this window's events (win_main.c) */
    }
    SDL_Event e;
    for (;;) {
        /* one key and one text a frame: a second waits in the queue for the
         * next frame (two letters typed in one frame kept the last only,
         * "abcd" typed fast came in as "bd"); Ctrl, Shift, Alt and the
         * Windows key don't count, the key they go with comes now (on
         * Windows they're read as held when it's taken) */
        SDL_Event nx;
        const bool took = (in->key && !(in->key >= SDLK_LCTRL && in->key <= SDLK_RGUI)) || in->text;
        if (took && SDL_PeepEvents(&nx, 1, SDL_PEEKEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) == 1 &&
            (nx.type == SDL_EVENT_KEY_DOWN || (nx.type == SDL_EVENT_TEXT_INPUT && in->text))) {
            break;
        }
        if (!SDL_PollEvent(&e)) {
            break;
        }
        switch (e.type) {
        case SDL_EVENT_QUIT:
            D.quit = true;
            break;
        case SDL_EVENT_WINDOW_MOUSE_ENTER:
        case SDL_EVENT_WINDOW_SHOWN:
        case SDL_EVENT_WINDOW_MOVED:
            pointer_rest();     /* (the pointer where it is now: no move yet) */
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            pointer_rest();
            /* Alt+Tab's Alt let go elsewhere: not taken as still held (#276) */
            SDL_SetModState(SDL_GetModState() & ~(SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_SHIFT | SDL_KMOD_GUI));
            s_held = s_shift = false;   /* (their release may come to another window) */
            if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST && pads_away()) {
                g_rep_dir = 0;      /* a direction held as it went: its release isn't seen now (#592) */
                ax[0] = ax[1] = 0;
            }
            break;
        case SDL_EVENT_KEY_UP:
            if (e.key.key == SDLK_LSHIFT || e.key.key == SDLK_RSHIFT) {
                s_shift = false;
            }
            break;
        case SDL_EVENT_KEY_DOWN: {
            s_shift |= e.key.key == SDLK_LSHIFT || e.key.key == SDLK_RSHIFT;
#ifdef XBASED_UWP
            if (e.key.key != SDLK_UNKNOWN) {
                in->pad = false;
            }
#else
            in->pad = false;
#endif
            cursor(false);
            in->key = e.key.key;
            in->mod = e.key.mod;
#if defined(_WIN32) && !defined(XBASED_UWP)
            /* Ctrl, Alt and Shift as held now: Alt+Tab's Alt let go in another
             * window still read as held (#276) */
            in->mod &= ~(SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_SHIFT);
            in->mod |= (GetAsyncKeyState(VK_CONTROL) & 0x8000) ? SDL_KMOD_LCTRL : 0;
            in->mod |= (GetAsyncKeyState(VK_MENU) & 0x8000) ? SDL_KMOD_LALT : 0;
            in->mod |= (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? SDL_KMOD_LSHIFT : 0;
            e.key.mod = (SDL_Keymod)in->mod;
#endif
            in->repeat |= e.key.repeat;
            in->any = true;
            const SDL_Keycode k = e.key.key;
            if (g_game_running && !e.key.repeat && k != SDLK_UNKNOWN && k == g_ig_map.hotkey[IM_HK_MENU]) {
                /* the menu's key, with the Ctrl and Alt it was set with, Shift if it was */
                const uint8_t held = ((in->mod & SDL_KMOD_CTRL) ? 1 : 0) | ((in->mod & SDL_KMOD_ALT) ? 2 : 0) |
                                     ((in->mod & SDL_KMOD_SHIFT) ? 4 : 0);
                const uint8_t need = g_ig_map.hk_mod[IM_HK_MENU];
                in->menu |= (held & 3) == (need & 3) && (!(need & 4) || (held & 4));
            }
            if (D.typing && (((e.key.mod & SDL_KMOD_CTRL) && k == SDLK_V) ||
                             ((e.key.mod & SDL_KMOD_SHIFT) && k == SDLK_INSERT))) {
                /* a paste: the clipboard's text typed into the field (#603) */
                static char pasted[256];
                clip_line(pasted, sizeof(pasted));
                in->text = pasted[0] ? pasted : NULL;
                in->key = 0;
                break;
            }
            if (D.typing && ((k >= SDLK_A && k <= SDLK_Z) || (k >= SDLK_0 && k <= SDLK_9) || k == SDLK_SPACE ||
                             k == SDLK_BACKSPACE || k == SDLK_DELETE || k == SDLK_TAB)) {
                break;  /* a letter for the text field (in->key, in->text) */
            }
            if (D.typing && D.edit_key && (k == SDLK_LEFT || k == SDLK_RIGHT || k == SDLK_HOME || k == SDLK_END)) {
                break;  /* a field typed into in place: its caret's (dash_edit_keys) */
            }
            if (k == SDLK_F3 || (k == SDLK_F && (e.key.mod & SDL_KMOD_CTRL))) {
                in->find = true;
            } else if (k == SDLK_Z) {
                in->lt = true;
            } else if (k == SDLK_C) {
                in->rt = true;
            } else if (k == SDLK_V) {
                in->view = true;
            } else if (k == SDLK_UP || k == SDLK_W) {
                press(1);
            } else if (k == SDLK_DOWN || k == SDLK_S) {
                press(2);
            } else if (k == SDLK_LEFT || k == SDLK_A) {
                press(3);
            } else if (k == SDLK_RIGHT || k == SDLK_D) {
                press(4);
            } else if ((k == SDLK_RETURN || k == SDLK_KP_ENTER || k == SDLK_SPACE) && !(e.key.mod & SDL_KMOD_ALT)) {
                in->ok = true;
            } else if (k == SDLK_ESCAPE || k == SDLK_BACKSPACE) {
                in->back = true;
            } else if (k == SDLK_Q || k == SDLK_PAGEUP) {
                in->lb = true;
            } else if (k == SDLK_E || k == SDLK_PAGEDOWN) {
                in->rb = true;
            } else if (k == SDLK_X || k == SDLK_DELETE) {
                in->x = true;
            } else if (k == SDLK_Y || k == SDLK_TAB) {
                in->y = true;
            } else if (k == SDLK_F11 || (k == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT))) {
                if (g_fs_hook) {
                    g_fs_hook();
                } else {
                    SDL_SetWindowFullscreen(g_win, !(SDL_GetWindowFlags(g_win) & SDL_WINDOW_FULLSCREEN));
                }
            }
            break;
        }
        case SDL_EVENT_DROP_FILE:
            /* a disc image dropped on the window: played once, not added */
            dash_play_file_later(e.drop.data);

            break;
        case SDL_EVENT_TEXT_INPUT:
            in->text = e.text.text;
            break;
        case SDL_EVENT_MOUSE_MOTION: {
            /* a real move, not the window appearing under the pointer: 2 pixels
             * in all, events added up (a mouse that reports often sends 1-pixel
             * steps, and judged one at a time a slow move never counted: the
             * highlight stayed on the key it had left, #147), and the pointer
             * itself 2 pixels away on the screen from where it rested */
            static float s_moved;
            s_moved += fabsf(e.motion.xrel) + fabsf(e.motion.yrel);
            float gx = 0, gy = 0;
            SDL_GetGlobalMouseState(&gx, &gy);
            if (!g_ptr_known) {
                pointer_rest();
            }
            if (s_moved >= 2 && fabsf(gx - g_ptr_gx) + fabsf(gy - g_ptr_gy) >= 2) {
                s_moved = 0;
                g_ptr_gx = gx;
                g_ptr_gy = gy;
                in->moved = true;
                in->pad = false;
                cursor(true);
            }
            break;
        }
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            in->pad = false;
            cursor(true);
            in->any = true;
            in->mouse_button = e.button.button;
            if (e.button.button == SDL_BUTTON_LEFT) {
                in->click = true;
                in->clicks = e.button.clicks;
                in->shift = s_shift;    /* (a quick Shift+click's Shift may be let go by the frame's end) */
                s_held = true;
            } else if (e.button.button == SDL_BUTTON_RIGHT) {
                in->rclick = true;
                in->back = true;
            } else if (e.button.button == SDL_BUTTON_X1) {
                in->back = true;
            }
            break;
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (e.button.button == SDL_BUTTON_LEFT) {
                s_held = false;
            }
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            in->wheel += e.wheel.y;
            cursor(true);
            break;
        case SDL_EVENT_JOYSTICK_ADDED:
        case SDL_EVENT_JOYSTICK_REMOVED:
            wh_sync();      /* a wheel plugged in or out (#556) */
            break;
        case SDL_EVENT_GAMEPAD_ADDED:
            {
                bool open = wh_is_wheel(e.gdevice.which);  /* (opened already by pads_sync; a wheel wheel.c's) */
                for (int i = 0; i < 8 && !open; i++) {
                    open = g_pads[i] && SDL_GetGamepadID(g_pads[i]) == e.gdevice.which;
                }
                for (int i = 0; i < 8 && !open; i++) {
                    if (!g_pads[i]) {
                        g_pads[i] = SDL_OpenGamepad(e.gdevice.which);
                        open = true;
                    }
                }
            }
            dash_toast_row_done("pad.dc");      /* a controller back: its notice goes */
            break;
        case SDL_EVENT_GAMEPAD_REMOVED:
            for (int i = 0; i < 8; i++) {
                if (g_pads[i] && SDL_GetGamepadID(g_pads[i]) == e.gdevice.which) {
                    SDL_CloseGamepad(g_pads[i]);
                    g_pads[i] = NULL;
                }
            }
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP: {
            const bool down = e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
            if (down && pads_away()) {
                break;
            }
            const int button = im_face(e.gbutton.button);   /* as its label says (pad.face) */
            g_last_pad = e.gbutton.which;
            in->pad = true;
            cursor(false);
            if (down) {
                in->pad_button = button;
                in->any = true;
                in->menu |= g_game_running && menu_pad_shortcut(&e.gbutton, button);
            }
            switch (button) {
            case SDL_GAMEPAD_BUTTON_DPAD_UP: held(1, down); if (down) press(1); break;
            case SDL_GAMEPAD_BUTTON_DPAD_DOWN: held(2, down); if (down) press(2); break;
            case SDL_GAMEPAD_BUTTON_DPAD_LEFT: held(3, down); if (down) press(3); break;
            case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: held(4, down); if (down) press(4); break;
            case SDL_GAMEPAD_BUTTON_SOUTH: in->ok |= down; break;
            case SDL_GAMEPAD_BUTTON_EAST: in->back |= down; break;
            case SDL_GAMEPAD_BUTTON_WEST: in->x |= down; break;
            case SDL_GAMEPAD_BUTTON_NORTH: in->y |= down; break;
            case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: in->lb |= down; break;
            case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: in->rb |= down; break;
            case SDL_GAMEPAD_BUTTON_START: in->start |= down; break;
            case SDL_GAMEPAD_BUTTON_BACK: in->view |= down; break;
            case SDL_GAMEPAD_BUTTON_LEFT_STICK: in->ls |= down; break;
            case SDL_GAMEPAD_BUTTON_RIGHT_STICK: in->rs |= down; break;
            default: break;
            }
            break;
        }
        case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
            if (pads_away()) {
                g_rep_dir = 0;      /* (a stick let go meanwhile) */
                ax[0] = ax[1] = 0;
                break;
            }
            const float v = e.gaxis.value / 32767.0f;
            if (fabsf(v) > 0.5f) {
                in->pad_axis = (e.gaxis.axis + 1) * (v < 0 ? -1 : 1);
            }
            g_last_pad = e.gaxis.which;
            if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) {
                /* a trigger pulled past half (once a pull) */
                static bool pulled[2];
                const int t = e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
                if (v > 0.5f && !pulled[t]) {
                    pulled[t] = true;
                    *(t ? &in->rt : &in->lt) = true;
                    in->any = in->pad = true;
                } else if (v < 0.3f) {
                    pulled[t] = false;
                }
            }
            in->pad |=(dash_top() == SCR_STICKS || dash_top() == SCR_TRIGGERS) && fabsf(v) > 0.5f; /* its hints: the gamepad's */
            /* the sticks' screen: the stick is being looked at, not steering */
            if (dash_top() != SCR_STICKS &&
                (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY)) {
                const int a = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY;
                const float was = ax[a];
                ax[a] = v;
                const int neg = a ? 1 : 3, pos = a ? 2 : 4;
                if (fabsf(v) > 0.6f && fabsf(was) <= 0.6f) {
                    in->pad = true;
                    held(v < 0 ? neg : pos, true);
                    press(v < 0 ? neg : pos);
                } else if (fabsf(v) < 0.4f && fabsf(was) >= 0.4f) {
                    held(neg, false);
                    held(pos, false);
                }
            }
            break;
        }
        default:
            break;
        }
    }
    /* the pointer: hidden until the mouse moves, hidden again by the
     * keyboard or a gamepad or after a few still seconds; nothing points
     * while it's hidden */
    if (g_cursor_at > 0 && ui_time() - g_cursor_at > 3) {
        cursor(false);
    }
    float mx = 0, my = 0;
    float dpi = 1.0f;
    if (!g_ptr_hook || !g_ptr_hook(&mx, &my)) {
        SDL_GetMouseState(&mx, &my);
        dpi = SDL_GetWindowPixelDensity(g_win);
    }
    in->mx = g_cursor_at > 0 ? (mx * dpi - ui_ox()) / ui_scale() : -1;
    in->my = g_cursor_at > 0 ? my * dpi / ui_scale() : -1;
    if (g_cursor_at <= 0) {
        in->moved = in->click = in->rclick = false;
        in->wheel = 0;
    }
    in->held = s_held && g_cursor_at > 0;
#if defined(_WIN32) && !defined(XBASED_UWP)
    in->shift |= (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;    /* (as held now: #276) */
#else
    in->shift |= (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
#endif
    if (g_rep_dir && ui_time() >= g_rep_at) {
        press(g_rep_dir);
        in->repeat = true;
        g_rep_at = ui_time() + 0.09;
    }
}

/* Scripted input and pictures (tests): XBASED_AUTO_CMD=<file>, a command a
 * line as it grows: UP DOWN LEFT RIGHT OK BACK X Y LB RB, "shot <name>" (a
 * BMP in XBASED_AUTO_DIR), "quit"; real input events too: "KEY <name>",
 * "MOUSE x y" (720p units), CLICK, RCLICK, "WHEEL n", "VWHEEL ..." (the
 * virtual steering wheel's). */
static char g_shot_req[256];
static long long g_auto_off = -1;   /* -1: from the file's end at the next look */

static void auto_poll(void)
{
    long long off = g_auto_off;
    static double seen;
    const char *path = getenv("XBASED_AUTO_CMD");
    if (!path || ui_time() - seen < 0.1) {
        return;
    }
    seen = ui_time();
    FILE *f = fopen(path, "rb");
    if (!f) {
        return;
    }
    if (off < 0) {
        fseek(f, 0, SEEK_END);
        off = ftell(f);
        g_auto_off = off;
    }
    fseek(f, (long)off, SEEK_SET);
    char line[300];
    while (fgets(line, sizeof(line), f)) {
        const size_t n = strlen(line);
        if (!n || line[n - 1] != '\n') {
            break;
        }
        off += (long long)n;
        g_auto_off = off;
        line[strcspn(line, "\r\n")] = 0;
        In *in = &D.in;
        in->any = true;
        if (!strcmp(line, "UP")) {
            in->up = true;
        } else if (!strcmp(line, "DOWN")) {
            in->down = true;
        } else if (!strcmp(line, "LEFT")) {
            in->left = true;
        } else if (!strcmp(line, "RIGHT")) {
            in->right = true;
        } else if (!strcmp(line, "OK")) {
            in->ok = true;
        } else if (!strcmp(line, "BACK")) {
            in->back = true;
        } else if (!strcmp(line, "X")) {
            in->x = true;
        } else if (!strcmp(line, "Y")) {
            in->y = true;
        } else if (!strcmp(line, "LB")) {
            in->lb = true;
        } else if (!strcmp(line, "RB")) {
            in->rb = true;
        } else if (!strcmp(line, "PAD")) {
            in->pad = true;
        } else if (!strncmp(line, "STICKS ", 7)) {
            /* a virtual gamepad's sticks (SDL's values: lx ly rx ry, down
             * positive) and optionally its triggers (lt rt, 0..32767),
             * plugged in the first time */
            static SDL_Joystick *vj;
            int v[6] = {0};
            const int nv = sscanf(line + 7, "%d %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
            if (nv >= 2) {
                if (!vj) {
                    SDL_VirtualJoystickDesc d;
                    SDL_INIT_INTERFACE(&d);
                    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
                    d.naxes = SDL_GAMEPAD_AXIS_COUNT;
                    d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
                    d.name = "xbased virtual gamepad";
                    vj = SDL_OpenJoystick(SDL_AttachVirtualJoystick(&d));
                }
                for (int a = 0; vj && a < (nv > 4 ? 6 : 4); a++) {
                    SDL_SetJoystickVirtualAxis(vj, a, (Sint16)(v[a] > 32767 ? 32767 : v[a] < -32768 ? -32768 : v[a]));
                }
            }
        } else if (!strncmp(line, "VWHEEL ", 7)) {
            nc_auto_vwheel(line + 7);   /* (the virtual wheel, win_auto.c's) */
        } else if (!strncmp(line, "PADBTN ", 7)) {
            /* "PADBTN <SDL button number> <1|0>": a button of the virtual
             * gamepad the game plugged in (its "VPAD"), from the menu */
            int b = -1, down = 0;
            sscanf(line + 7, "%d %d", &b, &down);
            int n = 0;
            SDL_JoystickID *ids = SDL_GetJoysticks(&n);
            for (int i = 0; ids && i < n; i++) {
                SDL_Joystick *j = SDL_IsJoystickVirtual(ids[i]) ? SDL_GetJoystickFromID(ids[i]) : NULL;
                if (j && b >= 0) {
                    SDL_SetJoystickVirtualButton(j, b, down != 0);
                }
            }
            SDL_free(ids);
        } else if (!strncmp(line, "shot ", 5)) {
            const char *dir = getenv("XBASED_AUTO_DIR");
            snprintf(g_shot_req, sizeof(g_shot_req), "%s/shot_%s.bmp", dir ? dir : ".", line + 5);
        } else if (!strncmp(line, "size ", 5)) {
            int w = 0, h = 0;
            if (sscanf(line + 5, "%d %d", &w, &h) == 2) {
                SDL_SetWindowFullscreen(g_win, false);
                SDL_SetWindowSize(g_win, w, h);
            }
        } else if (!strncmp(line, "TEXT ", 5)) {
            /* text typed into a text field, as the keyboard sends it */
            static char typed[256];
            snprintf(typed, sizeof(typed), "%s", line + 5);
            in->text = typed;
        } else if (!strncmp(line, "KEY ", 4)) {
            /* a key as the keyboard sends it (its SDL name: Return, Backspace, Down, X) */
            SDL_Event e = {0};
            e.type = SDL_EVENT_KEY_DOWN;
            e.key.key = SDL_GetKeyFromName(line + 4);
            e.key.windowID = SDL_GetWindowID(g_win);
            e.key.down = true;
            SDL_PushEvent(&e);
            e.type = SDL_EVENT_KEY_UP;
            e.key.down = false;
            SDL_PushEvent(&e);
        } else if (!strncmp(line, "MOUSE ", 6)) {
            /* the pointer to (x, y) in 720p units, as a mouse moves it */
            float x = 0, y = 0;
            if (sscanf(line + 6, "%f %f", &x, &y) == 2) {
                const float k = ui_scale() / SDL_GetWindowPixelDensity(g_win);
                x += ui_ox() / ui_scale();      /* (the 4:3 area's left edge) */
                SDL_WarpMouseInWindow(g_win, x * k, y * k);
                SDL_Event e = {0};
                e.type = SDL_EVENT_MOUSE_MOTION;
                e.motion.windowID = SDL_GetWindowID(g_win);
                e.motion.x = x * k;
                e.motion.y = y * k;
                e.motion.xrel = 4;
                e.motion.yrel = 4;
                SDL_PushEvent(&e);
            }
        } else if (!strcmp(line, "CLICK") || !strcmp(line, "RCLICK")) {
            SDL_Event e = {0};
            e.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
            e.button.windowID = SDL_GetWindowID(g_win);
            e.button.button = line[0] == 'R' ? SDL_BUTTON_RIGHT : SDL_BUTTON_LEFT;
            e.button.down = true;
            e.button.clicks = 1;
            SDL_PushEvent(&e);
            e.type = SDL_EVENT_MOUSE_BUTTON_UP;
            e.button.down = false;
            SDL_PushEvent(&e);
        } else if (!strncmp(line, "WHEEL ", 6)) {
            SDL_Event e = {0};
            e.type = SDL_EVENT_MOUSE_WHEEL;
            e.wheel.windowID = SDL_GetWindowID(g_win);
            e.wheel.y = (float)atof(line + 6);
            SDL_PushEvent(&e);
        } else if (!strcmp(line, "full")) {
            SDL_SetWindowFullscreen(g_win, true);
        } else if (!strcmp(line, "quit")) {
            D.quit = true;
        }
#ifdef XBASED_UWP
        if (in->up || in->down || in->left || in->right || in->ok || in->back || in->x || in->y || in->lb ||
            in->rb) {
            break;      /* a press a poll: several read at once were one */
        }
#endif
    }
    fclose(f);
}

/* the frame drawn, before it is presented: the picture asked for */
static void auto_shot(void)
{
    if (!g_shot_req[0]) {
        return;
    }
    ui_shot(g_shot_req);
    g_shot_req[0] = 0;
}

/* ------------------------------------------------------------ drawing helpers */

static const char *const k_key[6] = {"Enter", "Esc", "Del", "Tab", "Z / C", "V"};
static const char *const k_pad_wide[6] = {NULL, NULL, NULL, NULL, "LT / RT", "Back"};  /* the original controller's name for it (#322) */

void draw_button_glyph(float x, float y, int which, float size)
{
    static const UiColor k_col[4] = {{0x5E, 0xC8, 0x2C, 0xFF}, {0xE0, 0x3A, 0x30, 0xFF},
                                     {0x30, 0x7C, 0xE8, 0xFF}, {0xF0, 0xC0, 0x20, 0xFF}};
    static const char *const k_pad[4] = {"A", "B", "X", "Y"};
    if (D.in.pad && which >= 4) {
        /* the triggers, the Back button: their names on a dark key */
        const float w = ui_text_width(k_pad_wide[which], size * 0.56f, UI_FONT_BOLD) + size * 0.7f;
        ui_round(x, y + size * 0.08f, w, size * 0.84f, size * 0.42f, ui_alpha((UiColor){0x30, 0x34, 0x30, 0xFF}, 0.95f));
        ui_text(x + w / 2, y + size * 0.19f, k_pad_wide[which], size * 0.56f, UI_FONT_BOLD, UI_WHITE, UI_ALIGN_CENTER);
    } else if (D.in.pad) {
        ui_circle(x + size / 2, y + size / 2, size / 2, k_col[which]);
        ui_glow(x + size / 2, y + size / 2, size, ui_alpha(k_col[which], 0.35f));
        ui_text(x + size / 2, y + size * 0.06f, k_pad[which], size * 0.8f, UI_FONT_BOLD, UI_WHITE, UI_ALIGN_CENTER);
    } else {
        const float w = ui_text_width(k_key[which], size * 0.62f, UI_FONT_BOLD) + size * 0.6f;
        ui_round(x, y + size * 0.08f, w, size * 0.84f, 5, ui_alpha(UI_WHITE, 0.9f));
        ui_text(x + w / 2, y + size * 0.16f, k_key[which], size * 0.62f, UI_FONT_BOLD, UI_BLACK, UI_ALIGN_CENTER);
    }
}

static float glyph_w(int which, float size)
{
    if (D.in.pad && which >= 4) {
        return ui_text_width(k_pad_wide[which], size * 0.56f, UI_FONT_BOLD) + size * 0.7f;
    }
    return D.in.pad ? size : ui_text_width(k_key[which], size * 0.62f, UI_FONT_BOLD) + size * 0.6f;
}

float draw_hint_at(float px, int which, const char *text)
{
    const float py = ui_h() - 58, s = 30;
    draw_button_glyph(px, py, which, s);
    px += glyph_w(which, s) + 10;
    return px + ui_text(px, py + 3, text, 22, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_LEFT) + 34;
}

/* A hint whose glyph is a name of its own (a combination: "L3 + R3") on a
 * dark key, filled from the left as far as fill (0..1: a hold's progress) */
float draw_hint_named(float px, const char *glyph, const char *text, float fill)
{
    const float py = ui_h() - 58, s = 30;
    const float w = ui_text_width(glyph, s * 0.56f, UI_FONT_BOLD) + s * 0.7f, h = s * 0.84f;
    ui_round(px, py + s * 0.08f, w, h, h / 2, ui_alpha((UiColor){0x30, 0x34, 0x30, 0xFF}, 0.95f));
    if (fill > 0) {
        const float fw = w * fminf(fill, 1);
        ui_round(px, py + s * 0.08f, fw, h, fminf(h, fw) / 2, ui_alpha(UI_GREEN, 0.9f));
    }
    ui_text(px + w / 2, py + s * 0.19f, glyph, s * 0.56f, UI_FONT_BOLD, UI_WHITE, UI_ALIGN_CENTER);
    px += w + 10;
    return px + ui_text(px, py + 3, text, 22, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_LEFT) + 34;
}

float draw_hints(const char *a, const char *b, const char *x, const char *y)
{
    const char *t[4] = {a, b, x, y};
    float px = 60;
    for (int i = 0; i < 4; i++) {
        if (t[i]) {
            px = draw_hint_at(px, i, t[i]);
        }
    }
    return px;
}

/* The day as the console's corner says it, under the time, in the
 * interface's language: the weekday, the day and the month (the month's
 * genitive in Russian and Polish) */
static void date_text(const struct tm *t, char *out, size_t n)
{
    static const char *const k_wd[L_COUNT][7] = {
        {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"},
        {"domingo", "lunes", "martes", "miércoles", "jueves", "viernes", "sábado"},
        {"dimanche", "lundi", "mardi", "mercredi", "jeudi", "vendredi", "samedi"},
        {"Sonntag", "Montag", "Dienstag", "Mittwoch", "Donnerstag", "Freitag", "Samstag"},
        {"domenica", "lunedì", "martedì", "mercoledì", "giovedì", "venerdì", "sabato"},
        {"domingo", "segunda-feira", "terça-feira", "quarta-feira", "quinta-feira", "sexta-feira", "sábado"},
        {"воскресенье", "понедельник", "вторник", "среда", "четверг", "пятница", "суббота"},
        {"niedziela", "poniedziałek", "wtorek", "środa", "czwartek", "piątek", "sobota"},
        {"日", "月", "火", "水", "木", "金", "土"},
        {"星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"},
        {"일", "월", "화", "수", "목", "금", "토"},
    };
    static const char *const k_mon[L_COUNT][12] = {
        {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October",
         "November", "December"},
        {"enero", "febrero", "marzo", "abril", "mayo", "junio", "julio", "agosto", "septiembre", "octubre",
         "noviembre", "diciembre"},
        {"janvier", "février", "mars", "avril", "mai", "juin", "juillet", "août", "septembre", "octobre",
         "novembre", "décembre"},
        {"Januar", "Februar", "März", "April", "Mai", "Juni", "Juli", "August", "September", "Oktober",
         "November", "Dezember"},
        {"gennaio", "febbraio", "marzo", "aprile", "maggio", "giugno", "luglio", "agosto", "settembre", "ottobre",
         "novembre", "dicembre"},
        {"janeiro", "fevereiro", "março", "abril", "maio", "junho", "julho", "agosto", "setembro", "outubro",
         "novembro", "dezembro"},
        {"января", "февраля", "марта", "апреля", "мая", "июня", "июля", "августа", "сентября", "октября",
         "ноября", "декабря"},
        {"stycznia", "lutego", "marca", "kwietnia", "maja", "czerwca", "lipca", "sierpnia", "września",
         "października", "listopada", "grudnia"},
        {"", "", "", "", "", "", "", "", "", "", "", ""},
        {"", "", "", "", "", "", "", "", "", "", "", ""},
        {"", "", "", "", "", "", "", "", "", "", "", ""},
    };
    const int l = (int)i18n_lang(), wd = t->tm_wday % 7, mo = t->tm_mon % 12, d = t->tm_mday;
    const char *w = k_wd[l][wd], *m = k_mon[l][mo];
    switch (l) {
    case L_EN: snprintf(out, n, "%s, %s %d", w, m, d); break;
    case L_ES: case L_PT: snprintf(out, n, "%s, %d de %s", w, d, m); break;
    case L_FR: case L_IT: snprintf(out, n, "%s %d %s", w, d, m); break;
    case L_DE: snprintf(out, n, "%s, %d. %s", w, d, m); break;
    case L_RU: case L_PL: snprintf(out, n, "%s, %d %s", w, d, m); break;
    case L_JA: snprintf(out, n, "%d月%d日 (%s)", mo + 1, d, w); break;
    case L_ZH: snprintf(out, n, "%d月%d日 %s", mo + 1, d, w); break;
    default: snprintf(out, n, "%d월 %d일 (%s)", mo + 1, d, w); break;
    }
    /* the weekday first, a capital letter (Latin-1's and Cyrillic's too) */
    unsigned char *u = (unsigned char *)out;
    if (u[0] >= 'a' && u[0] <= 'z') {
        u[0] = (unsigned char)(u[0] - 32);
    } else if (u[0] == 0xC5 && u[1] == 0x9B) {
        u[1] = 0x9A;                            /* ś: Ś */
    } else if (u[0] == 0xD0 && u[1] >= 0xB0 && u[1] <= 0xBF) {
        u[1] = (unsigned char)(u[1] - 0x20);
    } else if (u[0] == 0xD1 && u[1] >= 0x80 && u[1] <= 0x8F) {
        u[0] = 0xD0;
        u[1] = (unsigned char)(u[1] + 0x20);
    }
}

void draw_header(const char *title, const char *sub)
{
    const float W = ui_w();
    ui_rect_hgrad(0, 34, W * 0.7f, 2, ui_alpha(UI_GREEN, 0.0f), ui_alpha(UI_GREEN, 0.0f));
    ui_glow(110, 62, 120, ui_alpha(UI_GREEN, 0.25f));
    ui_text(60, 30, title, 46, UI_FONT_BOLD, UI_GREEN_HI, UI_ALIGN_LEFT);
    if (sub) {
        ui_text(62, 82, sub, 20, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_LEFT);
    }
    ui_rect_hgrad(60, 110, W - 120, 2, ui_alpha(UI_GREEN, 0.9f), ui_alpha(UI_GREEN, 0.0f));
    /* the clock */
    time_t now = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &now);
#else
    localtime_r(&now, &tmv);
#endif
    /* the time, its colon breathing with the seconds, the day under it */
    char hm[16];
    snprintf(hm, sizeof(hm), "%s", dash_hm(tmv.tm_hour, tmv.tm_min));
    g_clock_left = W - 60 - ui_text_width(hm, 30, UI_FONT_BOLD);
    char *colon = strchr(hm, ':');
    if (colon) {
        *colon = 0;
        const char *right = colon + 1;
        const float rw = ui_text_width(right, 30, UI_FONT_BOLD), cw = ui_text_width(":", 30, UI_FONT_BOLD);
        const double frac = fmod(ui_time(), 1.0);
        const float a = 0.45f + 0.55f * (float)(0.5 + 0.5 * cos(frac * 6.2831853));
        ui_text(W - 60, 26, right, 30, UI_FONT_BOLD, UI_GREEN_HI, UI_ALIGN_RIGHT);
        ui_text(W - 60 - rw - cw, 24, ":", 30, UI_FONT_BOLD, ui_alpha(UI_GREEN_HI, a), UI_ALIGN_LEFT);
        ui_text(W - 60 - rw - cw - 1, 26, hm, 30, UI_FONT_BOLD, UI_GREEN_HI, UI_ALIGN_RIGHT);
    } else {
        ui_text(W - 60, 26, hm, 30, UI_FONT_BOLD, UI_GREEN_HI, UI_ALIGN_RIGHT);
    }
    char day[96];
    date_text(&tmv, day, sizeof(day));
    ui_text(W - 60, 66, day, 19, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_RIGHT);
}

const char *dash_hm(int hour, int minute)
{
    static char b[4][16];
    static int k;
    k = (k + 1) & 3;
    if (cfg_bool(&D.global, "ui.clock12", false)) {
        snprintf(b[k], sizeof(b[k]), "%d:%02d %s", hour % 12 ? hour % 12 : 12, minute, hour < 12 ? "AM" : "PM");
    } else {
        snprintf(b[k], sizeof(b[k]), "%02d:%02d", hour, minute);
    }
    return b[k];
}

/* ------------------------------------------------------------ lists */

void list_begin(List *l, float x, float y, float w, float h, float row_h)
{
    memset(l, 0, sizeof(*l));
    l->x = x;
    l->y = y;
    l->w = w;
    l->h = h;
    l->row_h = row_h;
    l->sel = &D.sel[dash_top()];
    l->scroll = &D.scroll[dash_top()];
    l->visible = (int)(h / row_h);
    l->focused = !D.ask;
    dash_help(NULL, HELP_NOW);  /* a list's rows give this frame's (another screen's went with it) */
    g_help_under = y + h + 30;  /* its frame (14) and a gap */
    ui_round(x - 14, y - 14, w + 28, h + 28, 14, UI_PANEL);
    ui_round_outline(x - 14, y - 14, w + 28, h + 28, 14, 1.5f, ui_alpha(UI_GREEN, 0.35f));
    ui_clip(x - 12, y - 4, w + 24, h + 8);
}

static bool row_common(List *l, int *delta, float *ry, bool *is_sel)
{
    const int i = l->count++;
    if (*l->sel == i && l->focused) {
        if (delta) {
            *delta = D.in.left ? -1 : D.in.right ? 1 : 0;
        }
    } else if (delta) {
        *delta = 0;
    }
    if (i < *l->scroll || i >= *l->scroll + l->visible) {
        return false;
    }
    *ry = l->y + (i - *l->scroll) * l->row_h;
    /* the mouse: hover selects, a click chooses */
    const bool over = D.in.mx >= l->x && D.in.mx < l->x + l->w && D.in.my >= *ry && D.in.my < *ry + l->row_h;
    if (over && D.in.moved && l->focused && !(D.typing && D.edit_key)) {
        *l->sel = i;    /* (not while a field is typed into: the pointer passing ended it) */
    }
    *is_sel = *l->sel == i;
    if (*is_sel) {
        const float pulse = 0.75f + 0.25f * sinf((float)ui_time() * 4);
        ui_round(l->x - 6, *ry + 3, l->w + 12, l->row_h - 6, 8, ui_alpha(UI_GREEN, 0.22f * pulse));
        ui_round_outline(l->x - 6, *ry + 3, l->w + 12, l->row_h - 6, 8, 2, ui_alpha(UI_GREEN_HI, 0.8f * pulse));
        ui_rect(l->x - 6, *ry + 9, 4, l->row_h - 18, UI_GREEN_HI);
    }
    return true;
}

static bool row_chosen(List *l, int i)
{
    if (!l->focused) {
        return false;
    }
    const float ry = l->y + (i - *l->scroll) * l->row_h;
    const bool over = D.in.mx >= l->x && D.in.mx < l->x + l->w && D.in.my >= ry && D.in.my < ry + l->row_h;
    return (*l->sel == i && D.in.ok) || (over && D.in.click && i >= *l->scroll && i < *l->scroll + l->visible);
}

/* the next row's state (list_next_off) and the last row's */
static int g_row_off;
static enum UiStr g_row_off_help, g_last_off_help;

void list_next_off(int how, enum UiStr help)
{
    g_row_off = how;
    g_row_off_help = help;
}

bool list_row(List *l, const char *label, const char *value, int *delta)
{
    float ry;
    bool sel = false;
    const int i = l->count;
    const int off = g_row_off;
    g_last_off_help = g_row_off_help;
    g_row_off = 0;
    g_row_off_help = 0;
    if (off == LIST_OFF && delta) {
        *delta = 0;
        delta = NULL;           /* drawn without its arrows, as a row that can't change */
    }
    if (row_common(l, delta, &ry, &sel)) {
        const float ty = ry + (l->row_h - 26) / 2 - 2;
        /* the label and the value share the row: each its width while
         * they fit, else the value at least half of it, the label the rest
         * (#336: a long label cut while a short value left room, a game's
         * "global (...)" values cut beside short labels) */
        const bool arrows = delta && sel;
        const int vfont = arrows ? UI_FONT_BOLD : UI_FONT_REGULAR, lfont = sel ? UI_FONT_BOLD : UI_FONT_REGULAR;
        const float lw = ui_text_width(label, 26, lfont), lfree = l->w - 24 - lw - (arrows ? 52 : 0) - 40;
        const float vmax = lfree > l->w * 0.5f ? lfree : l->w * 0.5f;
        const float vwant = value ? ui_text_width(value, 26, vfont) : 0;
        const float vroom = value ? (vwant < vmax ? vwant : vmax) + (arrows ? 52 : 0) + 28 : 0;
        const UiColor lc = off == LIST_OFF ? ui_alpha(UI_GREY, 0.5f) : sel ? UI_WHITE : UI_GREY;
        ui_text_fit(l->x + 12, ty, label, 26, sel ? UI_FONT_BOLD : UI_FONT_REGULAR, lc, UI_ALIGN_LEFT,
                    l->w - 24 - vroom);
        if (value) {
            const float vx = l->w - 12;
            UiColor vc = off ? ui_alpha(UI_GREY, off == LIST_OFF ? 0.5f : 0.8f) : sel ? UI_GREEN_HI : UI_GREEN;
            if (arrows) {
                ui_text(l->x + vx, ty, ">", 26, UI_FONT_BOLD, vc, UI_ALIGN_RIGHT);
                const float vw = ui_text_fit(l->x + vx - 22, ty, value, 26, UI_FONT_BOLD, vc, UI_ALIGN_RIGHT, vmax);
                ui_text(l->x + vx - 30 - vw, ty, "<", 26, UI_FONT_BOLD, vc, UI_ALIGN_RIGHT);
            } else {
                ui_text_fit(l->x + vx, ty, value, 26, UI_FONT_REGULAR, vc, UI_ALIGN_RIGHT, vmax);
            }
        }
        /* mouse: a click on a value's arrows changes it */
        if (delta && sel && D.in.click && D.in.my >= ry && D.in.my < ry + l->row_h && D.in.mx > l->x + l->w * 0.55f) {
            *delta = D.in.mx > l->x + l->w - 40 ? 1 : -1;
            D.in.click = false;
        }
    }
    if (off == LIST_OFF) {
        return false;
    }
    return row_chosen(l, i);
}

void list_heading(List *l, const char *title)
{
    const int i = l->count++;
    if (l->nhead < 8) {
        l->head[l->nhead++] = i;
    }
    if (i < *l->scroll || i >= *l->scroll + l->visible) {
        return;
    }
    /* the section's name small and green over a line, its rows under it */
    const float ry = l->y + (i - *l->scroll) * l->row_h, ty = ry + l->row_h - 34;
    const float tw = ui_text(l->x + 12, ty, title, 20, UI_FONT_BOLD, UI_GREEN_HI, UI_ALIGN_LEFT);
    ui_rect_hgrad(l->x + 26 + tw, ty + 11, l->w - 38 - tw, 2, ui_alpha(UI_GREEN, 0.55f), ui_alpha(UI_GREEN, 0.0f));
}

static bool is_heading(const List *l, int i)
{
    for (int k = 0; k < l->nhead; k++) {
        if (l->head[k] == i) {
            return true;
        }
    }
    return false;
}

bool list_row_icon(List *l, UiTex *icon, const char *label, const char *sub, const char *value, int *delta)
{
    float ry;
    bool sel;
    const int i = l->count;
    if (row_common(l, delta, &ry, &sel)) {
        const float is = l->row_h - 14;
        ui_round(l->x + 6, ry + 7, is, is, 6, ui_alpha(UI_GREEN_DARK, 1));
        if (icon) {
            ui_image(icon, l->x + 8, ry + 9, is - 4, is - 4, 1);
        }
        const float tx = l->x + is + 22;
        ui_text_fit(tx, ry + (sub ? l->row_h * 0.16f : (l->row_h - 26) / 2 - 2), label, 26,
                    sel ? UI_FONT_BOLD : UI_FONT_REGULAR, sel ? UI_WHITE : UI_GREY, UI_ALIGN_LEFT, l->w - is - 200);
        if (sub) {
            ui_text_fit(tx, ry + l->row_h * 0.55f, sub, 18, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_LEFT, l->w - is - 200);
        }
        if (value) {
            ui_text(l->x + l->w - 12, ry + (l->row_h - 22) / 2, value, 22, UI_FONT_REGULAR, UI_GREEN, UI_ALIGN_RIGHT);
        }
    }
    return row_chosen(l, i);
}

bool list_selected(const List *l)
{
    return l->count > 0 && *l->sel == l->count - 1;
}

void list_end(List *l)
{
    ui_unclip();
    if (!l->count) {
        return;
    }
    bool jumped = false;
    if (l->focused) {
        if (D.in.up) {
            *l->sel = (*l->sel + l->count - 1) % l->count;
        }
        if (D.in.down) {
            *l->sel = (*l->sel + 1) % l->count;
        }
        /* a list in sections (a game's settings: video, audio, system):
         * LB and RB to the previous and the next one's first row (#400).
         * A section starts after each heading, and at the top when rows
         * come before the first heading. */
        if (l->nhead && (D.in.lb || D.in.rb)) {
            int starts[9], ns = 0;
            if (l->head[0] > 0) {
                starts[ns++] = 0;
            }
            for (int k = 0; k < l->nhead; k++) {
                if (l->head[k] + 1 < l->count) {
                    starts[ns++] = l->head[k] + 1;
                }
            }
            int cur = 0;    /* the section the selection is in */
            while (cur + 1 < ns && starts[cur + 1] <= *l->sel) {
                cur++;
            }
            const int to = D.in.rb ? cur + 1 : cur - 1;
            if (ns && to >= 0 && to < ns) {
                *l->sel = starts[to];
                *l->scroll = starts[to] > 0 ? starts[to] - 1 : 0;     /* on top, under its heading */
                jumped = true;
            }
        }
        /* the wheel: the view moved, the row under the pointer selected
         * (as the pointer moving onto it does), so left, right and A act
         * on a row in sight */
        const bool over = D.in.mx >= l->x && D.in.mx < l->x + l->w && D.in.my >= l->y && D.in.my < l->y + l->h;
        if (D.in.wheel && over && l->count > l->visible) {
            static double s_wheel_at;   /* the last wheel step over a list */
            const int end = l->count - l->visible;
            int s = *l->scroll - (int)D.in.wheel;
            /* on past an end it was at already, after a pause: round to the
             * other end, as up and down do at the first and last rows (#404);
             * the steps of one spin, coming to the end, stop there */
            if (ui_time() - s_wheel_at > 0.35) {
                s = s > end && *l->scroll == end ? 0 : s < 0 && *l->scroll == 0 ? end : s;
            }
            s_wheel_at = ui_time();
            s = s > end ? end : s < 0 ? 0 : s;
            if (s != *l->scroll) {
                *l->scroll = s;
                const int last = s + l->visible - 1;
                int at = s + (int)((D.in.my - l->y) / l->row_h);
                at = at > last ? last : at < s ? s : at;
                if (is_heading(l, at)) {
                    at = at < last ? at + 1 : at - 1;
                }
                *l->sel = at;
            }
        }
    }
    if (*l->sel >= l->count) {
        *l->sel = l->count - 1;
    }
    /* never on a heading: on past it, the way the selection went */
    for (int guard = 0; l->nhead && guard < l->count && is_heading(l, *l->sel); guard++) {
        *l->sel = (*l->sel + (D.in.up ? l->count - 1 : 1)) % l->count;
    }
    /* The view follows the selection when the selection moves (a press,
     * the pointer, a tab or a screen changed, rows came or went), and
     * otherwise stays where the wheel put it (#400: it was pulled back to
     * the selection the next frame, and the wheel never moved a list whose
     * selected row would have left the view; a section's first row on top
     * brought its heading back the same way). What the selection was when
     * this screen's list last ended tells. */
    static struct { int sel, tab, count, sp; bool seen; } s_was[SCR_COUNT];
    const int si = (int)(l->sel - D.sel);
    bool moved = true;
    if (si >= 0 && si < SCR_COUNT) {
        moved = !s_was[si].seen || s_was[si].sel != *l->sel || s_was[si].tab != D.tab ||
                s_was[si].count != l->count || s_was[si].sp != D.sp || D.anim == 0;
        s_was[si].sel = *l->sel;
        s_was[si].tab = D.tab;
        s_was[si].count = l->count;
        s_was[si].sp = D.sp;
        s_was[si].seen = true;
    }
    if (D.in.up || D.in.down || jumped || (moved && !D.in.wheel)) {
        if (*l->sel > 0 && is_heading(l, *l->sel - 1) && *l->sel - 1 < *l->scroll) {
            *l->scroll = *l->sel - 1;   /* a section's first row: its heading in sight */
        }
        if (*l->sel < *l->scroll) {
            *l->scroll = *l->sel;
        }
        if (*l->sel >= *l->scroll + l->visible) {
            *l->scroll = *l->sel - l->visible + 1;
        }
    }
    if (*l->scroll > l->count - l->visible) {
        *l->scroll = l->count - l->visible;
    }
    if (*l->scroll < 0) {
        *l->scroll = 0;
    }
    /* the scroll bar */
    if (l->count > l->visible) {
        const float bh = l->h * l->visible / l->count, by = l->y + (l->h - bh) * *l->scroll / (l->count - l->visible);
        ui_round(l->x + l->w + 6, l->y, 4, l->h, 2, ui_alpha(UI_GREEN, 0.15f));
        ui_round(l->x + l->w + 6, by, 4, bh, 2, ui_alpha(UI_GREEN, 0.8f));
    }
}

/* ------------------------------------------------------------ the help */

/* The selected row's help (dash_help), drawn under the list by
 * dash_help_draw: plain text on the backdrop, three lines in sight; a
 * longer one scrolls up through the rest, holds, and comes back (#336:
 * cut at three lines, the end of the longer ones couldn't be read). */
static const char *g_help;
static int g_help_when;
static uint32_t g_help_seen;    /* the text shown (a hash): a new one from its top */
static double g_help_t0;

void dash_help(const char *text, int when)
{
    g_help = text && text[0] ? text : NULL;
    g_help_when = when;
}

float dash_help_top(void)
{
    return ui_h() - 156;
}

float dash_list_h(float y, float row_h)
{
    /* the list's frame (list_begin: 14 round it) and a gap over the help */
    const int rows = (int)((dash_help_top() - 26 - y) / row_h);
    return (rows < 3 ? 3 : rows) * row_h;
}

void dash_help_draw(void)
{
    const char *s = g_help;
    const int when = g_help_when;
    g_help = NULL;
    if (!s || dash_toast_on()) {
        return;     /* a notice in its place */
    }
    /* in a game's menu: when the setting takes effect */
    const char *note = !g_game_running ? NULL
                       : when == HELP_NEXT_START ? T(S_NEEDS_RESTART)
                       : when == HELP_ON_RESUME ? T(S_H_APPLIES_NOW) : NULL;
    const float W = ui_w(), x = 76, tw = W - 172, fs = 20, lh = 28;
    const float top = g_help_under < dash_help_top() ? g_help_under : dash_help_top();
    enum { VIS = 3, MAXL = 16 };
    static char lines[MAXL][512];
    const int nt = dash_wrap_lines(s, fs, UI_FONT_REGULAR, tw, lines, MAXL - 2);
    const int n = nt + (note ? dash_wrap_lines(note, fs, UI_FONT_BOLD, tw, lines + nt, MAXL - nt) : 0);
    uint32_t h = 2166136261u;
    for (const char *c = s; *c; c++) {
        h = (h ^ (unsigned char)*c) * 16777619u;
    }
    h = (h ^ (uint32_t)(note != NULL)) * 16777619u;
    if (h != g_help_seen) {
        g_help_seen = h;
        g_help_t0 = ui_time();
    }
    /* longer than its place: held at the top, up to its end at a reading
     * pace, held, faded back to the top */
    float off = 0, a = 1;
    const float travel = n > VIS ? (n - VIS) * lh : 0;
    if (travel > 0) {
        const double hold = 2.8, speed = 14, fade = 0.35, run = travel / speed;
        const double t = fmod(ui_time() - g_help_t0, hold + run + hold + 2 * fade);
        if (t < hold) {
            off = 0;
        } else if (t < hold + run) {
            off = (float)((t - hold) * speed);
        } else if (t < hold + run + hold) {
            off = travel;
        } else if (t < hold + run + hold + fade) {
            off = travel;
            a = (float)(1 - (t - hold - run - hold) / fade);
        } else {
            a = (float)((t - hold - run - hold - fade) / fade);
        }
    }
    /* a thin green mark beside it: whose the text is */
    ui_round(60, top + 3, 3, (n < VIS ? n : VIS) * lh - 8, 1.5f, ui_alpha(UI_GREEN, 0.55f));
    ui_clip(x - 2, top - 2, tw + 8, VIS * lh);
    for (int i = 0; i < n; i++) {
        const float y = top + i * lh - off;
        if (y < top - lh || y > top + VIS * lh) {
            continue;
        }
        const bool is_note = i >= nt;
        ui_text(x, y, lines[i], fs, is_note ? UI_FONT_BOLD : UI_FONT_REGULAR,
                ui_alpha(is_note ? UI_GREEN_HI : UI_WHITE, a), UI_ALIGN_LEFT);
    }
    ui_unclip();
    if (travel > 0) {
        /* where in it the lines in sight are */
        const float th = VIS * lh - 8, bh = th * VIS / n, by = top + 3 + (th - bh) * off / travel;
        ui_round(W - 66, top + 3, 3, th, 1.5f, ui_alpha(UI_GREEN, 0.15f));
        ui_round(W - 66, by, 3, bh, 1.5f, ui_alpha(UI_GREEN_HI, 0.8f));
    }
}

/* ------------------------------------------------------------ option rows */

/* each option's help (#336), and when it takes effect in a game's menu */
static const struct {
    enum UiStr label, help;
    int when;
} k_opt_help[] = {
    {S_RENDER_SCALE, S_H_SCALE, HELP_ON_RESUME}, {S_ASPECT, S_H_ASPECT, HELP_NOW},
    {S_OVERSCAN, S_H_OVERSCAN, HELP_NOW}, {S_CROP_H, S_H_CROP, HELP_NOW}, {S_CROP_V, S_H_CROP, HELP_NOW},
    {S_FXAA, S_H_FXAA, HELP_NOW}, {S_ANISO, S_H_ANISO, HELP_ON_RESUME}, {S_UPSCALE, S_H_UPSCALE, HELP_NOW},
    {S_DOWNSAMPLE, S_H_DOWNSAMPLE, HELP_NOW}, {S_SMOOTH2D, S_H_SMOOTH2D, HELP_NOW},
    {S_CRT, S_H_CRT, HELP_NOW}, {S_BFI, S_H_BFI, HELP_NOW}, {S_SIGNAL, S_H_SIGNAL, HELP_NOW}, {S_FULLSCREEN, S_H_FULLSCREEN, HELP_NOW},
    {S_SHOW_FPS, S_H_SHOW_FPS, HELP_NOW},
#ifndef XBASED_UWP
    {S_VSYNC, S_H_VSYNC_MODES, HELP_NOW},   /* (adaptive's too; the Xbox has no row) */
#endif
    {S_FSRATE, S_H_FSRATE, HELP_NOW},
    {S_MAXFPS, S_H_MAXFPS, HELP_ON_RESUME}, {S_AUDIO_OUTPUT, S_H_AUDIO_OUT, HELP_NEXT_START},
    {S_VOLUME, S_H_VOLUME, HELP_ON_RESUME}, {S_HRTF, S_H_HRTF, HELP_ON_RESUME}, {S_MUTE_BG, S_H_MUTE_BG, HELP_ON_RESUME},
    {S_UI_SOUNDS, S_H_UI_SOUNDS, HELP_NOW}, {S_CONSOLE_LANG, S_H_CONSOLE_LANG, HELP_NEXT_START},
    {S_WIDESCREEN, S_H_WIDESCREEN, HELP_NEXT_START}, {S_P480, S_H_VMODE, HELP_NEXT_START},
    {S_P720, S_H_VMODE, HELP_NEXT_START}, {S_I1080, S_H_VMODE, HELP_NEXT_START},
    {S_PAL_GAMES, S_H_PAL, HELP_NEXT_START}, {S_RAM_SIZE, S_H_RAM, HELP_NEXT_START},
    {S_AVPACK, S_H_AVPACK, HELP_NEXT_START}, {S_DISC_SPEED, S_H_DISC, HELP_ON_RESUME},
    {S_LOAD_RAM, S_H_LOAD_RAM, HELP_NEXT_START},
    {S_SHADERS_MODE, S_H_SHADERS, HELP_ON_RESUME}, {S_PREBUILD, S_H_PREBUILD, HELP_NEXT_START},
    {S_UI_LANG, S_H_UI_LANG, HELP_NOW}, {S_COVERS_ONLINE, S_H_COVERS, HELP_NOW},
    {S_ANIMATED_BG, S_H_ANIM_BG, HELP_NOW}, {S_TRANSITIONS, S_H_TRANSITIONS, HELP_NOW},
    {S_UI_43, S_H_UI43, HELP_NOW}, {S_CHECK_UPDATES, S_H_CHECK_UPDATES, HELP_NOW},
    {S_SHOW_HIDDEN, S_H_SHOW_HIDDEN, HELP_NOW}, {S_CLOCK_12H, S_H_CLOCK12, HELP_NOW},
    {S_FAV_FIRST, S_H_FAV_FIRST, HELP_NOW}, {S_LAST_FIRST, S_H_LAST_FIRST, HELP_NOW},
    {S_ARCADE_LAST, S_H_ARCADE_LAST, HELP_NOW},
    {S_QUIT_MODE, S_H_QUIT_MODE, HELP_NOW}, {S_QUIT_CONFIRM, S_H_QUIT_CONFIRM, HELP_NOW},
    {S_DEADZONE, S_H_DEADZONE, HELP_ON_RESUME}, {S_INVERT_RSTICK, S_H_INVERT, HELP_ON_RESUME},
    {S_INVERT_LSTICK, S_H_INVERT, HELP_ON_RESUME}, {S_RUMBLE, S_H_RUMBLE, HELP_ON_RESUME},
    {S_PAUSE_DC, S_H_PAUSE_DC, HELP_ON_RESUME}, {S_PAD_BG, S_H_PAD_BG, HELP_ON_RESUME},
    {S_FACE_LAYOUT, S_H_FACE, HELP_ON_RESUME}, {S_MOUSE_STICK, S_H_MOUSE, HELP_ON_RESUME},
    {S_MOUSE_SENS, S_H_MOUSE_SENS, HELP_ON_RESUME}, {S_GUN_SIGHT, S_H_GUN_SIGHT, HELP_ON_RESUME},
    {S_PRESS_AMOUNT, S_H_PRESS_AMOUNT, HELP_ON_RESUME},
    {S_COMMUNICATOR, S_H_COMMUNICATOR, HELP_NEXT_START}, {S_MEMORY_UNIT, S_H_MEMORY_UNIT, HELP_NEXT_START},
};

/* the option's help when its row is the selected one */
static void opt_help(const List *l, enum UiStr label)
{
    if (!list_selected(l)) {
        return;
    }
    for (size_t i = 0; i < sizeof(k_opt_help) / sizeof(k_opt_help[0]); i++) {
        if (k_opt_help[i].label == label) {
            /* a game's volume: its own, over the others' */
            enum UiStr h = label == S_VOLUME && D.editing_game ? S_H_GAME_VOLUME : k_opt_help[i].help;
            if (g_last_off_help) {
                h = g_last_off_help;    /* why the row can't change, its value can't be had, or the value's own */
            } else if (label == S_VOLUME) {
                /* over 100%: boosted past the game's own mix, so loud parts can clip (#673) */
                const char *v = cfg_get(D.editing_game ? &D.game : &D.global, "volume");
                const char *gv = cfg_get(&D.global, "volume");
                if ((v ? atoi(v) : gv ? atoi(gv) : 100) > 100) {
                    static char loud[1024];
                    snprintf(loud, sizeof(loud), "%s %s", T(h), T(S_H_VOLUME_LOUD));
                    dash_help(loud, k_opt_help[i].when);
                    return;
                }
            }
            dash_help(T(h), k_opt_help[i].when);
            return;
        }
    }
}

static Config *edited(void)
{
    return D.editing_game ? &D.game : &D.global;
}

/* a game's value, else "global (X)" with the global one's name */
static void value_text(const char *v, const char *gv, const char *(*name)(const char *, void *), void *ctx, char *out,
                       size_t n)
{
    if (D.editing_game && !v) {
        snprintf(out, n, "%s (%s)", T(S_DEFAULT_GLOBAL), name(gv, ctx));
    } else {
        snprintf(out, n, "%s", name(v ? v : gv, ctx));
    }
}

typedef struct {
    const char *const *vals, *const *names;
    int n;
    const char *def;
} ChoiceCtx;

static const char *choice_name(const char *v, void *p)
{
    ChoiceCtx *c = p;
    for (int i = 0; i < c->n; i++) {
        if (v && !strcmp(v, c->vals[i])) {
            return c->names[i];
        }
    }
    for (int i = 0; i < c->n; i++) {
        if (!strcmp(c->def, c->vals[i])) {
            return c->names[i];
        }
    }
    return v ? v : "";
}

/* a value that can't be had (opt_choice_avail) shown while its row is the
 * selected one: its key and place among the row's slots */
static struct {
    const char *key;
    int pos;
} g_unavail;

void opt_choice(List *l, enum UiStr label, const char *key, const char *const *vals, const char *const *names, int n,
                const char *def)
{
    opt_choice_avail(l, label, key, vals, names, n, def, NULL, 0);
}

/* the next opt_choice's value for a game whose setting is unset: its own
 * default instead of the global one (opt_next_game_default) */
static const char *g_game_def;

void opt_next_game_default(const char *v)
{
    g_game_def = v;
}

void opt_choice_avail(List *l, enum UiStr label, const char *key, const char *const *vals, const char *const *names,
                      int n, const char *def, const bool *avail, enum UiStr why)
{
    Config *c = edited();
    const char *v = cfg_get(c, key), *gv = cfg_get(&D.global, key);
    const char *game_def = D.editing_game ? g_game_def : NULL;
    g_game_def = NULL;
    ChoiceCtx ctx = {vals, names, n, def};
    char text[256];
    const bool shown = avail && g_unavail.key && !strcmp(g_unavail.key, key) && g_unavail.pos >= 0 &&
                       g_unavail.pos < (D.editing_game ? n + 1 : n);
    if (shown) {
        /* the value stepped on, greyed, its help why; the setting as it was */
        snprintf(text, sizeof(text), "%s", names[D.editing_game ? g_unavail.pos - 1 : g_unavail.pos]);
        list_next_off(LIST_OFF_VALUE, why);
    } else if (game_def && !v) {
        snprintf(text, sizeof(text), "%s (%s)", T(S_DEFAULT_GAME), choice_name(game_def, &ctx));
    } else {
        value_text(D.editing_game ? v : (v ? v : def), gv ? gv : def, choice_name, &ctx, text, sizeof(text));
    }
    int delta = 0;
    const bool chosen = list_row(l, T(label), text, &delta);
    opt_help(l, label);
    if (shown && !list_selected(l)) {
        g_unavail.key = NULL;   /* gone from the row: the setting's own value again */
    }
    if (chosen) {
        delta = 1;
    }
    if (!delta) {
        return;
    }
    /* the values in turn; a game's: "global" before the first */
    int cur = -1;
    const char *now = D.editing_game ? v : (v ? v : def);
    for (int i = 0; now && i < n; i++) {
        if (!strcmp(now, vals[i])) {
            cur = i;
        }
    }
    const int slots = D.editing_game ? n + 1 : n;
    int pos = D.editing_game ? cur + 1 : (cur < 0 ? 0 : cur);
    if (shown) {
        pos = g_unavail.pos;    /* on from the one shown */
    }
    pos = (pos + delta + slots) % slots;
    const int vi = D.editing_game ? pos - 1 : pos;
    if (avail && vi >= 0 && !avail[vi]) {
        g_unavail.key = key;    /* shown, not set */
        g_unavail.pos = pos;
        return;
    }
    g_unavail.key = NULL;
    dash_toast_row_done(key);   /* the value's warning goes with it */
    if (D.editing_game && pos == 0) {
        cfg_unset(c, key);
    } else {
        cfg_set(c, key, vals[D.editing_game ? pos - 1 : pos]);
        const char *now_v = vals[D.editing_game ? pos - 1 : pos];
        /* the warnings while the row is on: they would cover the rows and
         * tabs gone to next (#400) */
        if (!strcmp(key, "devtime") && !strcmp(now_v, "0")) {
            dash_toast_row(T(S_DISC_WARN), key);    /* a few titles need the drive's time (native/kernel/io.c) */
        } else if (!strcmp(key, "ram") && !strcmp(now_v, "128")) {
            dash_toast_row(T(S_RAM_WARN), key);     /* retail titles meet a debug kit's memory map */
        } else if (!strcmp(key, "fsrate") && !strcmp(now_v, "60")) {
            dash_toast_row(T(S_FSRATE_TIP), key);   /* what it does, and the switch's black moment */
        } else if (!strcmp(key, "shaders") && !strcmp(now_v, "async")) {
            dash_toast_row(T(S_ASYNC_WARN), key);   /* draws wait for no shader: they are skipped */
        }
    }
}

static const char *bool_name(const char *v, void *p)
{
    (void)p;
    return v && strcmp(v, "0") ? T(S_ON) : T(S_OFF);
}

void opt_bool(List *l, enum UiStr label, const char *key, bool def, bool flag_style)
{
    Config *c = edited();
    const char *v = cfg_get(c, key), *gv = cfg_get(&D.global, key);
    char text[256];
    value_text(D.editing_game ? v : (v ? v : def ? "1" : "0"), gv ? gv : def ? "1" : "0", bool_name, NULL, text,
               sizeof(text));
    int delta = 0;
    const bool chosen = list_row(l, T(label), text, &delta);
    opt_help(l, label);
    if (chosen) {
        delta = 1;
    } else if (D.in.repeat) {
        /* an on/off row steps once a press: a held direction's repeat went on
         * to the next value at once (a game's: on, then its global value
         * again, which read as the option turning itself off) */
        delta = 0;
    }
    if (!delta) {
        return;
    }
    const bool on = v ? strcmp(v, "0") != 0 : (gv ? strcmp(gv, "0") != 0 : def);
    if (D.editing_game && v) {
        /* a game's: on, off, global in turn */
        if (on == (delta > 0)) {
            cfg_unset(c, key);
            return;
        }
    }
    if (flag_style) {
        /* a flag option ("uncap"): present or "0" */
        cfg_set(c, key, on ? "0" : "1");
    } else {
        cfg_set(c, key, on ? "0" : "1");
    }
}

typedef struct {
    const char *unit;
} IntCtx;

static const char *int_name(const char *v, void *p)
{
    static char b[4][32];
    static int k;
    IntCtx *c = p;
    k = (k + 1) & 3;
    snprintf(b[k], sizeof(b[k]), "%s%s", v ? v : "0", c->unit ? c->unit : "");
    return b[k];
}

void opt_int(List *l, enum UiStr label, const char *key, int lo, int hi, int step, int def, const char *unit)
{
    Config *c = edited();
    const char *v = cfg_get(c, key), *gv = cfg_get(&D.global, key);
    char dv[16];
    snprintf(dv, sizeof(dv), "%d", def);
    IntCtx ctx = {unit};
    char text[256];
    value_text(D.editing_game ? v : (v ? v : dv), gv ? gv : dv, int_name, &ctx, text, sizeof(text));
    int delta = 0;
    list_row(l, T(label), text, &delta);
    opt_help(l, label);
    if (delta) {
        const int g = gv ? atoi(gv) : def;
        int x = v ? atoi(v) : g;
        x += delta * step;
        x = x < lo ? lo : x > hi ? hi : x;
        if (D.editing_game && x == g) {
            cfg_unset(c, key);      /* a game's back at the global value: the global setting again */
        } else {
            cfg_set_int(c, key, x);
        }
    }
}

/* one bit of the console's video flags (video=0x...) */
void opt_videoflag(List *l, enum UiStr label, unsigned bit)
{
    Config *c = edited();
    const char *v = cfg_get(c, "video"), *gv = cfg_get(&D.global, "video");
    const unsigned def = 0x80000;   /* 480p (the app's default) */
    const unsigned flags = v ? (unsigned)strtoul(v, NULL, 16) : gv ? (unsigned)strtoul(gv, NULL, 16) : def;
    char text[256];
    const char *own = D.editing_game ? cc_video_key(bit) : NULL;
    if (own) {
        /* a game's flag alone (#593 widescreen, then the modes): its own
         * key over the global flags (cc_game_video), back to the global
         * setting as its third choice; a whole "video" an older version
         * wrote counts as set, each flag the game's own once one changes */
        const char *w = cfg_get(c, own);
        const unsigned gflags = gv ? (unsigned)strtoul(gv, NULL, 16) : def;
        int st = w ? (strcmp(w, "0") ? 1 : 2) : v ? (flags & bit ? 1 : 2) : 0;
        if (!st) {
            snprintf(text, sizeof(text), "%s (%s)", T(S_DEFAULT_GLOBAL), gflags & bit ? T(S_ON) : T(S_OFF));
        } else {
            snprintf(text, sizeof(text), "%s", st == 1 ? T(S_ON) : T(S_OFF));
        }
        int delta = 0;
        const bool chosen = list_row(l, T(label), text, &delta);
        opt_help(l, label);
        if (chosen) {
            delta = 1;
        }
        if (delta) {
            st = (st + (delta > 0 ? 1 : 2)) % 3;
            if (v) {
                static const unsigned k_bits[] = {0x10000u, 0x80000u, 0x20000u, 0x40000u};
                for (int i = 0; i < 4; i++) {
                    if (!cfg_get(c, cc_video_key(k_bits[i]))) {
                        cfg_set(c, cc_video_key(k_bits[i]), flags & k_bits[i] ? "1" : "0");
                    }
                }
                cfg_unset(c, "video");
            }
            if (st) {
                cfg_set(c, own, st == 1 ? "1" : "0");
            } else {
                cfg_unset(c, own);
            }
        }
        return;
    }
    if (D.editing_game && !v) {
        snprintf(text, sizeof(text), "%s (%s)", T(S_DEFAULT_GLOBAL), flags & bit ? T(S_ON) : T(S_OFF));
    } else {
        snprintf(text, sizeof(text), "%s", flags & bit ? T(S_ON) : T(S_OFF));
    }
    int delta = 0;
    const bool chosen = list_row(l, T(label), text, &delta);
    opt_help(l, label);
    if (chosen) {
        delta = 1;
    }
    if (delta) {
        char b[16];
        snprintf(b, sizeof(b), "0x%x", flags ^ bit);
        cfg_set(c, "video", b);
    }
}

/* ------------------------------------------------------------ the game's files */

void game_cfg_path(const LibGame *g, char *out, size_t n)
{
    cfg_game_path(g->g.key, out, n);
}

void states_dir(const LibGame *g, char *out, size_t n)
{
    snprintf(out, n, "%sstates/%s", cfg_data_dir(), g->g.key);
}

static SDL_Process *g_child;
static double g_hide_at;    /* the window's hiding: the game's taking over, or this time (0: hidden) */
static bool child_running(void);

/* The way into a game and back: the screen as it was breaks into shards
 * (the launch's sound over it), the game's window comes up on the black
 * left behind; back from it, the screen rushes in out of black. The
 * screen's picture: a layer of the window's size (drawn into, the frame
 * the launch was asked in; each frame on the way back). */
#define GO_OUT 0.5          /* seconds */
#define GO_BACK 0.42
static struct {
    bool on;                /* breaking */
    double t0;              /* since (< 0: the screen's picture not taken yet) */
    double back;            /* coming back since (0: not) */
    char path[1024], extra[1300];
    bool has_extra;
    UiTex *pic;
    char game[1024];        /* the game's disc (the library's path), its time played counted as it ends */
    uint64_t t_start;       /* when its process started (SDL_GetTicks), 0: none */
} g_go;

#ifdef XBASED_UWP
static bool g_uwp_go;   /* go_spawn: the game in this process (dash_uwp_go) */

bool dash_uwp_go(const char **path, const char **extra)
{
    *path = g_go.path;
    *extra = g_go.has_extra ? g_go.extra : NULL;
    return g_uwp_go;
}
#endif

#ifdef _WIN32
static HANDLE g_follow;     /* the game's process on Windows (follow below) */

/* s, quoted for a Windows command line, after cmd's n bytes */
static size_t quote_arg(char *cmd, size_t n, size_t size, const char *s)
{
    size_t slashes = 0;
    if (n && n + 1 < size) {
        cmd[n++] = ' ';
    }
    if (n + 1 < size) {
        cmd[n++] = '"';
    }
    for (; *s && n + 4 < size; s++) {
        slashes = *s == '\\' ? slashes + 1 : 0;
        cmd[n++] = *s;
    }
    for (; slashes && n + 3 < size; slashes--) {
        cmd[n++] = '\\';    /* a closing quote after backslashes: each doubled */
    }
    if (n + 1 < size) {
        cmd[n++] = '"';
    }
    cmd[n] = 0;
    return n;
}
#endif

/* The file a game's processes note their time paused in (win_main.c
 * paused_note: a line of milliseconds each, a restart's run its own), for
 * the session the dashboard starts (#379) */
static void paused_file(char *out, size_t n)
{
    snprintf(out, n, "%ssession_paused.txt", cfg_data_dir());
}

/* the session's time paused, its file gone after */
static uint64_t session_paused_ms(void)
{
    char p[1200];
    paused_file(p, sizeof(p));
    uint64_t sum = 0;
    FILE *f = fopen(p, "r");
    if (f) {
        unsigned long long v;
        while (fscanf(f, "%llu", &v) == 1) {
            sum += v;
        }
        fclose(f);
    }
    remove(p);
    return sum;
}

static void go_spawn(void)
{
    dash_mu_sync();     /* what xemu wrote to the unit's image, in before the game */
    {
        char p[1200];
        paused_file(p, sizeof(p));
        remove(p);      /* (one an earlier session's crash left) */
        /* this process waits for the game's: its Quit to dashboard comes
         * back here, where one started on its own starts a dashboard
         * (win_main.c quit_to_dash, #404) */
        char pid[24];
#ifdef _WIN32
        snprintf(pid, sizeof(pid), "%lu", (unsigned long)GetCurrentProcessId());
#else
        snprintf(pid, sizeof(pid), "%ld", (long)getpid());
#endif
#ifdef _WIN32
        SetEnvironmentVariableA("XBASED_PAUSED_FILE", p);
        SetEnvironmentVariableA("XBASED_DASH_PID", pid);
#else
        setenv("XBASED_PAUSED_FILE", p, 1);
        setenv("XBASED_DASH_PID", pid, 1);
#endif
    }
#ifdef XBASED_UWP
    {
        /* the Xbox: the game is this app started again with it (uwp.h);
         * the session (the game, when it started) goes with it, for the
         * dashboard's next start to count its time played (uwp_session) */
        char t0[32];
        snprintf(t0, sizeof(t0), "%lld", (long long)time(NULL));
        SetEnvironmentVariableA("XBASED_SESSION_GAME", g_go.game[0] ? g_go.game : NULL);
        SetEnvironmentVariableA("XBASED_SESSION_T0", g_go.game[0] ? t0 : NULL);
        dash_save_wait();       /* the settings written before the app starts again */
        if (!g_go.has_extra || !strncmp(g_go.extra, "loadstate=", 10) || !strncmp(g_go.extra, "xbe=", 4)) {
            /* the game in this process: the dashboard closes and win_main.c
             * goes on into the game, the screen black between them, as on
             * the PC (the app started again showed the console's splash
             * screen, the app's logo, between them); the Xbox's own
             * dashboard still through a restart */
            g_uwp_go = true;
            D.quit = true;
            return;
        }
        const char *av[2] = {g_go.path, g_go.has_extra ? g_go.extra : NULL};
        uwp_restart(g_go.has_extra ? 2 : 1, av);
        uwp_note_clear();       /* refused: no game at the next start */
        SetEnvironmentVariableA("XBASED_SESSION_GAME", NULL);
        SetEnvironmentVariableA("XBASED_SESSION_T0", NULL);
        dash_toast("The game couldn't start (the console didn't restart the app)");
        g_go.back = ui_time();
        return;
    }
#else
#ifdef _WIN32
    {   /* the game gives this window the foreground as it quits (win_main.c give_foreground) */
        char hv[32];
        void *h = SDL_GetPointerProperty(SDL_GetWindowProperties(g_win), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
        snprintf(hv, sizeof(hv), "%llx", (unsigned long long)(uintptr_t)h);
        SetEnvironmentVariableA("XBASED_DASH_HWND", hv);
    }
    /* the game's process with Windows' address randomization on for it
     * (win_aslr.h), followed as a run started again is */
    static char cmd[4096];
    size_t n = quote_arg(cmd, 0, sizeof(cmd), D.exe);
    n = quote_arg(cmd, n, sizeof(cmd), g_go.path);
    if (g_go.has_extra) {
        quote_arg(cmd, n, sizeof(cmd), g_go.extra);
    }
    PROCESS_INFORMATION pi;
    AllowSetForegroundWindow(ASFW_ANY);     /* the game's window, and its frame's process, may take it */
    if (xb_spawn(D.exe, cmd, NULL, &pi)) {
        CloseHandle(pi.hThread);
        g_follow = pi.hProcess;
        g_go.t_start = SDL_GetTicks();
    } else {
        char e[96];
        snprintf(e, sizeof(e), "The game couldn't start (error %lu)", GetLastError());
        dash_toast(e);
#else
    /* the game with this process's environment as it is now (setenv's
     * above, unsetenv's at the start): SDL_CreateProcess on its own passes
     * SDL's copy taken as SDL started. Without XBASED_DASH_PID the game's
     * Quit to dashboard started another dashboard while this one came back
     * too, both reading the pads (a game started over another, the
     * settings one changed written over by the other's as it closed, #590,
     * #601), and a dashboard so started passed its XBASED_READY_FD on: each
     * game wrote to and closed whatever file had that number. */
    const char *args[4] = {D.exe, g_go.path, g_go.has_extra ? g_go.extra : NULL, NULL};
    SDL_Environment *env = SDL_CreateEnvironment(true);
    const SDL_PropertiesID pr = SDL_CreateProperties();
    SDL_SetPointerProperty(pr, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, (void *)args);
    if (env) {
        SDL_SetPointerProperty(pr, SDL_PROP_PROCESS_CREATE_ENVIRONMENT_POINTER, env);
    }
    g_child = SDL_CreateProcessWithProperties(pr);
    SDL_DestroyProperties(pr);
    if (env) {
        SDL_DestroyEnvironment(env);
    }
    if (g_child) {
        g_go.t_start = SDL_GetTicks();
    } else {
        dash_toast(SDL_GetError());
#endif
        g_go.back = ui_time();      /* the screen back */
        return;
    }
    /* shown until the game's window takes the screen (no desktop between) */
    g_hide_at = ui_time() + 8.0;
#endif
}

/* The hard disk's folder: the setting's, else hdd beside the settings */
static void hdd_dir(char *out, size_t n)
{
    const char *hdd = cfg_get(&D.global, "hdd");
    if (hdd && hdd[0]) {
        snprintf(out, n, "%s", hdd);
    } else {
        snprintf(out, n, "%shdd", cfg_data_dir());
    }
}

void dash_soundtracks_sync(void)
{
    char hdd[1200];
    hdd_dir(hdd, sizeof(hdd));
    st_sync_start(hdd, cfg_get(&D.global, "soundtracks"));
}

/* The soundtracks' sync as it goes: its count while it converts, then what
 * it made (only when it made or missed something: not at every start) */
static void soundtracks_notice(void)
{
    static unsigned seen_gen;
    static double next;
    StStatus st;
    st_status(&st);
    char msg[256];
    if (st.running && st.converted + st.failed > 0 && st.done < st.total && ui_time() >= next) {
        snprintf(msg, sizeof(msg), T(S_ST_PREPARING), st.done, st.total);
        dash_toast(msg);
        next = ui_time() + 2.0;
    }
    if (st.gen != seen_gen) {
        seen_gen = st.gen;
        if (st.converted || st.failed) {
            int n = snprintf(msg, sizeof(msg), T(S_ST_READY), st.done - st.failed, st.soundtracks);
            if (st.failed && n > 0 && n < (int)sizeof(msg)) {
                snprintf(msg + n, sizeof(msg) - (size_t)n, ". ");
                snprintf(msg + n + 2, sizeof(msg) - (size_t)n - 2, T(S_ST_FAILED), st.failed);
            }
            dash_toast(msg);
        }
    }
}

/* The Xbox dashboard (its Xbox Live account pages, Insignia's sign-up) from
 * the hard disk's C: drive, the tray empty: win_main's "none dash". */
#ifdef XBASED_UWP
static void xbox_dashboard_path(char *p, size_t n)
{
    const char *hdd = cfg_get(&D.global, "hdd");
    if (hdd && hdd[0]) {
        snprintf(p, n, "%s/Partition2/xboxdash.xbe", hdd);
    } else {
        snprintf(p, n, "%shdd/Partition2/xboxdash.xbe", cfg_data_dir());
    }
}

bool dash_xbox_dashboard_installed(void)
{
    char p[1400];
    xbox_dashboard_path(p, sizeof(p));
    return SDL_GetPathInfo(p, NULL);
}

#ifdef XBASED_UWP
/* a path looked at on a thread of its own (p allocated): its folder's listing
 * is there before the screen asks (Settings asks for the dashboard each frame) */
static int look_behind(void *p)
{
    SDL_GetPathInfo(p, NULL);
    SDL_free(p);
    return 0;
}
#endif
#else
bool dash_xbox_dashboard_installed(void)
{
    const char *hdd = cfg_get(&D.global, "hdd");
    char p[1400];
    if (hdd && hdd[0]) {
        snprintf(p, sizeof(p), "%s/Partition2/xboxdash.xbe", hdd);
    } else {
        snprintf(p, sizeof(p), "%shdd/Partition2/xboxdash.xbe", cfg_data_dir());
    }
    return SDL_GetPathInfo(p, NULL);
}
#endif

void dash_open_xbox_dashboard(void)
{
    if (g_go.on || child_running()) {
        return;
    }
    if (g_game_elsewhere) {
        dash_toast(T(S_GAME_RUNNING));
        return;
    }
    if (!dash_xbox_dashboard_installed()) {
        dash_toast(T(S_NO_XBOX_DASH));
        return;
    }
    dash_save_cfg();
    snprintf(g_go.path, sizeof(g_go.path), "none");
    g_go.game[0] = 0;       /* no game's time */
    g_go.has_extra = true;
    snprintf(g_go.extra, sizeof(g_go.extra), "dash");
    snd_play(SND_LAUNCH);
    g_go.back = 0;
    if (!cfg_bool(&D.global, "ui.fx", true)) {
        SDL_Delay(400);
        go_spawn();
        return;
    }
    g_go.on = true;
    g_go.t0 = -1;
}

void launch_game(LibGame *g, const char *extra)
{
    if (g_go.on || child_running()) {
        return;
    }
    if (g_game_elsewhere) {
        dash_toast(T(S_GAME_RUNNING));
        return;
    }
    dash_save_cfg();
    lib_set_played(g);      /* the last played first, when the Games screen wants it */
    snprintf(g_go.path, sizeof(g_go.path), "%s", g->g.path);
    snprintf(g_go.game, sizeof(g_go.game), "%s", g->g.path);
    g_go.has_extra = extra != NULL;
    snprintf(g_go.extra, sizeof(g_go.extra), "%s", extra ? extra : "");
    snd_play(SND_LAUNCH);
    g_go.back = 0;
    if (!cfg_bool(&D.global, "ui.fx", true)) {
        SDL_Delay(400);         /* the launch's sound, then the game */
        go_spawn();
        return;
    }
    g_go.on = true;
    g_go.t0 = -1;
}

#ifdef _WIN32
/* A game run again (a state loaded, a restart) is a new process on
 * Windows: the one that ends says its id (exit code, bit 30), and the
 * dashboard follows that one instead of coming back. */

static bool follow(DWORD code)
{
    if (!(code & 0x40000000u) || code == STILL_ACTIVE) {
        return false;
    }
    g_follow = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, code & 0x3FFFFFFFu);
    return g_follow != NULL;
}
#endif

#ifdef XBASED_UWP
static int64_t g_last_played;   /* (below) */

/* The Xbox: the session the game's runs ended (their note's XBASED_SESSION_
 * variables, dash.c go_spawn): its time played, minus its time paused, added
 * once the library has its game (the scan may find it after the start) */
static struct {
    char game[1024];
    int64_t secs;
    bool on;
} g_uwp_session;

static void uwp_session_start(void)
{
    const char *g = getenv("XBASED_SESSION_GAME"), *t = getenv("XBASED_SESSION_T0");
    if (g && g[0] && t && t[0]) {
        const int64_t secs = (int64_t)time(NULL) - strtoll(t, NULL, 10);
        const uint64_t paused = session_paused_ms() / 1000;
        snprintf(g_uwp_session.game, sizeof(g_uwp_session.game), "%s", g);
        g_uwp_session.secs = secs > (int64_t)paused ? secs - (int64_t)paused : 0;
        g_uwp_session.on = secs > 0 && secs < 7 * 24 * 3600;
    }
    static const char *const k_session[] = {"XBASED_SESSION_GAME", "XBASED_SESSION_T0", "XBASED_PAUSED_FILE",
                                            "XBASED_HOLD", "XBASED_DASH_PID"};
    for (unsigned i = 0; i < sizeof(k_session) / sizeof(k_session[0]); i++) {
        SetEnvironmentVariableA(k_session[i], NULL);
    }
}

static void uwp_session_poll(bool scanning)
{
    if (!g_uwp_session.on) {
        return;
    }
    const int n = lib_count();
    for (int i = 0; i < n; i++) {
        LibGame *g = lib_get(i);
        if (g && !strcmp(g->g.path, g_uwp_session.game)) {
            lib_add_playtime(g, g_uwp_session.secs);
            g_uwp_session.on = false;
            g_last_played = lib_last_played_time();
            return;
        }
    }
    if (!scanning) {
        g_uwp_session.on = false;   /* not in the library (gone meanwhile) */
    }
}
#endif

static bool child_running(void)
{
#ifdef _WIN32
    if (g_follow) {
        return true;
    }
#endif
    return g_child != NULL;
}

/* a game over (this one's or one started on its own): what it may have
 * changed read again */
static void come_back(void)
{
    cfg_load(&D.global, D.global.path);     /* the game may have changed settings */
    cfg_migrate(&D.global);
    cfg_shaders_migrate(&D.global);
    if (D.cur && D.game.path[0]) {
        /* and its own (the in-game menu's Game settings): the ones read
         * before it ran went back over them as it was played again (#210) */
        cfg_load(&D.game, D.game.path);
        cfg_migrate(&D.game);
        cfg_shaders_migrate(&D.game);
    }
    cc_sync(&D.global);                     /* ... or its EEPROM (a title's own options) */
    g_auto_off = -1;    /* the scripted commands meanwhile were the game's */
}

static void wait_child(void)
{
    int code = 0;
#ifdef _WIN32
    if (g_follow) {
        if (WaitForSingleObject(g_follow, 0) != WAIT_OBJECT_0) {
            return;
        }
        DWORD c = 0;
        GetExitCodeProcess(g_follow, &c);
        CloseHandle(g_follow);
        g_follow = NULL;
        if (follow(c)) {
            return;
        }
        code = (int)c;
    } else
#endif
    if (g_child && SDL_WaitProcess(g_child, false, &code)) {
        SDL_DestroyProcess(g_child);
        g_child = NULL;
#ifdef _WIN32
        if (follow((DWORD)code)) {
            return;
        }
#endif
    } else {
        return;
    }
    dash_mu_sync();     /* what the game saved on the unit, out to its image */
    if (g_go.t_start && g_go.game[0]) {
        /* the session's over (its restarts and loaded states the same one):
         * the game's time played grows by it (#188), its time paused left
         * out (#379) */
        const uint64_t ms = SDL_GetTicks() - g_go.t_start, paused = session_paused_ms();
        const int64_t secs = (int64_t)((ms > paused ? ms - paused : 0) / 1000);
        const int n = lib_count();
        for (int i = 0; i < n; i++) {
            LibGame *g = lib_get(i);
            if (g && !strcmp(g->g.path, g_go.game)) {
                lib_add_playtime(g, secs);
                break;
            }
        }
        if (dash_disc_path(g_go.game) && dash_disc_game()) {
            lib_add_playtime(dash_disc_game(), secs);  /* played from the disc: its game's (the copy's too) */
        }
    }
    g_go.t_start = 0;
    g_hide_at = 0;
    g_go.back = cfg_bool(&D.global, "ui.fx", true) ? ui_time() : 0;   /* the screen rushes back in */
    SDL_ShowWindow(g_win);
    /* the game had the screen: past Windows' lock on the foreground, so the
     * dashboard has the keyboard and the gamepads again, not just its picture
     * (the game grants it as it ends, this attaches to the foreground's input
     * where that wasn't enough) */
    SDL_SetHint(SDL_HINT_FORCE_RAISEWINDOW, "1");
    SDL_RaiseWindow(g_win);
    SDL_SetHint(SDL_HINT_FORCE_RAISEWINDOW, "0");
    come_back();
    if (code == DASH_EXIT_CLOSE) {
        D.quit = true;  /* the game's Quit xbased: the dashboard goes with it (#502) */
    }
}

/* ------------------------------------------------------------ main */

static const char *k_main_items[] = {NULL, NULL, NULL, NULL, NULL};

/* Exit, confirmed: the app closes (from a gamepad too, full screen) */
static void exit_yes(Dash *d)
{
    d->quit = true;
}

static void scr_main(void)
{
    const float W = ui_w(), H = ui_h();
    const enum UiStr items[] = {S_GAMES, S_MEMORY, S_SETTINGS, S_ONLINE, S_EXIT};
    const int n = 5;
    int *sel = &D.sel[SCR_MAIN];
    (void)k_main_items;
    /* a tall window: the orb on top, the menu under it */
    const bool tall = W < H * 1.1f;
    const float ox = tall ? W * 0.5f : W * 0.32f, oy = tall ? H * 0.27f : H * 0.5f;
    const float orb_r = tall ? fminf(H * 0.11f, W * 0.18f) : H * 0.13f;
    ui_orb(ox, oy, orb_r, 0);
    /* the logo, over the orb */
    ui_text(ox, oy - orb_r * 0.36f, "xbased", orb_r * 0.56f, UI_FONT_BOLD, UI_WHITE, UI_ALIGN_CENTER);
    /* the items: green capsules fanned on the orb's right */
    for (int i = 0; i < n; i++) {
        const float t = ease(D.anim * 3 - i * 0.12f);
        const float ang = (i - (n - 1) / 2.0f) * 0.32f;
        const float bw = tall ? W * 0.7f : W * 0.30f, bh = 56;
        const float bx = tall ? (W - bw) / 2 + (1 - t) * 60 : ox + orb_r * 1.5f + cosf(ang) * 40 - 30 + (1 - t) * 60;
        const float by = tall ? oy + orb_r * 1.9f + i * (bh + 18) : oy + sinf(ang) * orb_r * 2.9f - 28;
        const bool s = *sel == i;
        const bool over = D.in.mx >= bx && D.in.mx < bx + bw && D.in.my >= by && D.in.my < by + bh;
        if (over && D.in.moved) {
            *sel = i;
        }
        if (!tall) {
            ui_line(ox + orb_r * 0.9f * cosf(ang), oy + orb_r * 0.9f * sinf(ang), bx, by + bh / 2, s ? 3 : 1.5f,
                    ui_alpha(UI_GREEN, (s ? 0.8f : 0.35f) * t));
        }
        if (s) {
            ui_glow(bx + bw / 2, by + bh / 2, bw * 0.7f, ui_alpha(UI_GREEN, 0.25f * t));
        }
        ui_round(bx, by, bw, bh, bh / 2, ui_alpha(s ? (UiColor){0x3C, 0x9A, 0x12, 0xFF} : (UiColor){0x14, 0x3A, 0x08, 0xFF}, 0.92f * t));
        ui_round_outline(bx, by, bw, bh, bh / 2, s ? 2.5f : 1.5f, ui_alpha(s ? UI_GREEN_HI : UI_GREEN_DIM, t));
        ui_text(bx + 34, by + 11, T(items[i]), 32, UI_FONT_BOLD, ui_alpha(s ? UI_WHITE : UI_GREY, t), UI_ALIGN_LEFT);
        if ((s && D.in.ok) || (over && D.in.click)) {
            switch (items[i]) {
            case S_GAMES: dash_push(SCR_GAMES); break;
            case S_MEMORY: dash_push(SCR_MEMORY); break;
            case S_SETTINGS: dash_push(SCR_SETTINGS); break;
            case S_ONLINE: dash_push(SCR_ONLINE); break;
            default:
                if (cfg_bool(&D.global, "ui.quitask", true)) {
                    dash_ask(T(S_CONFIRM_EXIT), exit_yes);
                } else {
                    exit_yes(&D);
                }
                break;
            }
        }
    }
    if (D.in.up) {
        *sel = (*sel + n - 1) % n;
    }
    if (D.in.down) {
        *sel = (*sel + 1) % n;
    }
    if (D.in.y) {
        dash_push(SCR_ABOUT);
    }
    char v[64];
    snprintf(v, sizeof(v), "xbased %s", XBASED_VERSION);
    ui_text(W - 60, H - 52, v, 20, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_RIGHT);
    draw_hints(T(S_SELECT), NULL, NULL, T(S_ABOUT));
}

/* ------------------------------------------------------------ games */

/* A Chihiro game's marks: orange where an Xbox game's are green */
static const UiColor k_arc_orange = {0xF0, 0x8A, 0x1A, 0xFF};
static const UiColor k_arc_dark = {0x22, 0x10, 0x02, 0xFF};

/* a cabinet's stick, its ball at the top, where an Xbox game's icon goes
 * (a Chihiro disc has none): s its square's side, centered on cx, cy */
static void draw_arcade_stick(float cx, float cy, float s, UiColor c)
{
    ui_round(cx - s * 0.36f, cy + s * 0.2f, s * 0.72f, s * 0.16f, s * 0.06f, c);
    ui_line(cx, cy + s * 0.22f, cx, cy - s * 0.12f, s * 0.08f, c);
    ui_circle(cx, cy - s * 0.2f, s * 0.14f, c);
}

/* a lock on a dark disc (a game that can't be played), centered on cx, cy */
static void draw_lock(float cx, float cy, float s, float alpha)
{
    ui_circle(cx, cy, s, ui_alpha((UiColor){0x08, 0x10, 0x04, 0xFF}, 0.85f * alpha));
    const UiColor c = ui_alpha((UiColor){0xDC, 0xE0, 0xD8, 0xFF}, alpha);
    const float bw = s * 0.92f, bh = s * 0.66f, by = cy - s * 0.12f;
    ui_ring(cx, by, s * 0.28f, s * 0.36f, 0, s * 0.12f, c);
    ui_round(cx - bw / 2, by, bw, bh, s * 0.1f, c);
    ui_circle(cx, by + bh * 0.4f, s * 0.09f, ui_alpha((UiColor){0x08, 0x10, 0x04, 0xFF}, alpha));
}

/* the ARCADE band along a card's top, inside its frame */
static void draw_arcade_band(float x, float y, float w, float alpha)
{
    const float fs = fminf(15, fmaxf(8, w * 0.075f)), bh = fs + 8;
    ui_rect(x + 4, y + 4, w - 8, bh, ui_alpha(k_arc_orange, alpha));
    ui_text_fit(x + w / 2, y + 7, T(S_ARCADE_TAG), fs, UI_FONT_BOLD, ui_alpha(k_arc_dark, alpha), UI_ALIGN_CENTER,
                w - 16);
}

static void draw_card(LibGame *g, float x, float y, float w, float h, bool sel, float alpha)
{
    if (g->hidden) {
        alpha *= 0.45f;     /* a hidden game, shown (Show hidden games) */
    }
    const bool arcade = xd_is_arcade(&g->g), locked = lib_locked(g);
    const float a0 = alpha;
    if (locked) {
        alpha *= 0.5f;      /* greyed, a lock on it */
    }
    if (sel) {
        ui_glow(x + w / 2, y + h / 2, w * 1.1f, ui_alpha(UI_GREEN, 0.35f * alpha));
    }
    ui_round(x, y, w, h, 10, ui_alpha((UiColor){0x0E, 0x26, 0x07, 0xFF}, alpha));
    const float lock_x = x + w / 2;
    float lock_y = y + h / 2, lock_s = fminf(34, fmaxf(12, w * 0.16f));
    UiTex *cv = lib_cover(g);
    if (cv) {
        ui_image(cv, x + 4, y + 4, w - 8, h - 8, alpha);
    } else {
        /* no box art: the disc's own icon on a green card (a Chihiro's
         * orange, its stick), its title under */
        ui_rect_grad(x + 4, y + 4, w - 8, h - 8,
                     ui_alpha(arcade ? (UiColor){0x5A, 0x2E, 0x08, 0xFF} : (UiColor){0x1E, 0x52, 0x0A, 0xFF}, alpha),
                     ui_alpha(arcade ? (UiColor){0x16, 0x0A, 0x02, 0xFF} : (UiColor){0x06, 0x14, 0x03, 0xFF}, alpha));
        UiTex *ic = lib_icon(g);
        /* sized to the card: the small covers' view has them a third as big */
        const float fs = fminf(17, fmaxf(10, w * 0.13f)), is = fminf(w * 0.62f, h - fs * 4.2f);
        if (ic) {
            ui_image(ic, x + (w - is) / 2, y + h * 0.12f, is, is, alpha);
        } else if (locked) {
            lock_y = y + h * 0.12f + is / 2;    /* the lock where its stick goes */
            lock_s = is * 0.3f;
        } else if (arcade) {
            draw_arcade_stick(x + w / 2, y + h * 0.12f + is / 2, is, ui_alpha(k_arc_orange, alpha));
        } else {
            ui_text(x + w / 2, y + h * 0.12f + is * 0.12f, "X", is * 0.7f, UI_FONT_BOLD, ui_alpha(UI_GREEN, alpha),
                    UI_ALIGN_CENTER);
        }
        ui_text_fit(x + w / 2, y + h - fs * 2.6f, g->g.title, fs, UI_FONT_BOLD, ui_alpha(UI_WHITE, alpha),
                    UI_ALIGN_CENTER, w - 10);
    }
    if (arcade) {
        draw_arcade_band(x, y, w, alpha);
    }
    if (locked) {
        draw_lock(lock_x, lock_y, lock_s, a0);
    }
    ui_round_outline(x, y, w, h, 10, sel ? 3 : 1, ui_alpha(sel ? UI_GREEN_HI : UI_GREEN_DIM, alpha));
}

/* when the game played last was played: that game's card is marked (a
 * frame round it, a tag), the Games screen's each frame */
static int64_t g_last_played;

static bool is_last_played(const LibGame *g)
{
    return g_last_played > 0 && g->played == g_last_played;
}

/* the last played game's mark, round its card (or tile) at x, y: a thin
 * frame a little out from it and a tag on its bottom edge */
static void draw_last_mark(float x, float y, float w, float h, float r, float alpha)
{
    const float o = w > h ? 4 : 5;
    ui_round_outline(x - o, y - o, w + o * 2, h + o * 2, r + o, 1.5f, ui_alpha(UI_GREEN, 0.75f * alpha));
    const char *tag = T(S_LAST_PLAYED_TAG);
    const float fs = w > h ? 11 : fminf(12, fmaxf(8, w * 0.075f));
    /* the small covers' tag a little wider than its card, its words whole */
    const float tw = fminf(ui_text_width(tag, fs, UI_FONT_BOLD) + fs * 1.4f, w > h ? w - 8 : w + 26), th = fs + 8;
    const float tx = w > h ? x + w - tw - 8 : x + (w - tw) / 2, ty = y + h - th / 2 + (w > h ? 0 : 1);
    ui_round(tx, ty, tw, th, th / 2, ui_alpha((UiColor){0x0A, 0x1E, 0x05, 0xFF}, alpha));
    ui_round_outline(tx, ty, tw, th, th / 2, 1.2f, ui_alpha(UI_GREEN, alpha));
    ui_text_fit(tx + tw / 2, ty + 3, tag, fs, UI_FONT_BOLD, ui_alpha(UI_GREEN_HI, alpha), UI_ALIGN_CENTER,
                tw - fs * 0.8f);
}

/* g's time played and when it was last played, as the Games screen says
 * them ("" when never played) */
static void played_text(const LibGame *g, char *out, size_t n)
{
    out[0] = 0;
    char tp[64] = "", lp[96] = "";
    if (g->playtime >= 60) {
        const int m = (int)(g->playtime / 60);
        if (m >= 60) {
            snprintf(tp, sizeof(tp), T(S_HOURS_MINS), m / 60, m % 60);
        } else {
            snprintf(tp, sizeof(tp), T(S_MINS), m);
        }
    } else if (g->playtime > 0) {
        snprintf(tp, sizeof(tp), "< %s", "1 min");
    }
    if (g->played > 0) {
        const time_t now = time(NULL), then = (time_t)g->played;
        struct tm a = *localtime(&now), b = *localtime(&then);
        a.tm_hour = b.tm_hour = 12;     /* calendar days apart, not 24 hours */
        a.tm_min = b.tm_min = a.tm_sec = b.tm_sec = 0;
        const int days = (int)((mktime(&a) - mktime(&b) + 43200) / 86400);
        if (days <= 0) {
            snprintf(lp, sizeof(lp), "%s", T(S_TODAY));
        } else if (days == 1) {
            snprintf(lp, sizeof(lp), "%s", T(S_YESTERDAY));
        } else if (days < 30) {
            snprintf(lp, sizeof(lp), T(S_DAYS_AGO), days);
        } else {
            strftime(lp, sizeof(lp), "%Y-%m-%d", localtime(&then));
        }
    }
    if (tp[0] && lp[0]) {
        snprintf(out, n, "%s %s  ·  %s %s", T(S_TIME_PLAYED), tp, T(S_LAST_PLAYED_ON), lp);
    } else if (lp[0]) {
        snprintf(out, n, "%s %s", T(S_LAST_PLAYED_ON), lp);
    } else if (tp[0]) {
        snprintf(out, n, "%s %s", T(S_TIME_PLAYED), tp);
    }
}

/* the last card of the grid: the file browser, games added */
static void draw_add_card(float x, float y, float w, float h, bool sel, float alpha)
{
    if (w > h) {
        /* the icons view's tile, laid out as a game's (draw_tile): the ring
         * where the icon goes, the words beside it */
        const UiColor fg = ui_alpha(sel ? UI_GREEN_HI : UI_GREEN, alpha);
        if (sel) {
            ui_glow(x + w / 2, y + h / 2, w * 0.7f, ui_alpha(UI_GREEN, 0.3f * alpha));
        }
        ui_round(x, y, w, h, 8, ui_alpha(sel ? (UiColor){0x1A, 0x44, 0x0C, 0xFF} : (UiColor){0x0E, 0x26, 0x07, 0xFF},
                                         alpha));
        const float is = h - 10, cx = x + 5 + is / 2, cy = y + h / 2, r = is * 0.36f;
        ui_ring(cx, cy, r, r, 0, 2.5f, fg);
        ui_rect(cx - r * 0.5f, cy - 2, r, 4, fg);
        ui_rect(cx - 2, cy - r * 0.5f, 4, r, fg);
        ui_text_fit(x + is + 14, y + h / 2 - 12, T(S_ADD_GAMES), 19, sel ? UI_FONT_BOLD : UI_FONT_REGULAR,
                    ui_alpha(sel ? UI_WHITE : UI_GREY, alpha), UI_ALIGN_LEFT, w - is - 22);
        ui_round_outline(x, y, w, h, 8, sel ? 2.5f : 1, ui_alpha(sel ? UI_GREEN_HI : UI_GREEN_DIM, alpha));
        return;
    }
    if (sel) {
        ui_glow(x + w / 2, y + h / 2, w * 1.1f, ui_alpha(UI_GREEN, 0.35f * alpha));
    }
    ui_round(x, y, w, h, 10, ui_alpha((UiColor){0x08, 0x16, 0x05, 0xE8}, alpha));
    const float cx = x + w / 2, cy = y + h * 0.4f, r = w * 0.26f;
    ui_ring(cx, cy, r, r, 0, 3, ui_alpha(sel ? UI_GREEN_HI : UI_GREEN, alpha));
    ui_rect(cx - r * 0.5f, cy - 3, r, 6, ui_alpha(sel ? UI_GREEN_HI : UI_GREEN, alpha));
    ui_rect(cx - 3, cy - r * 0.5f, 6, r, ui_alpha(sel ? UI_GREEN_HI : UI_GREEN, alpha));
    ui_text_fit(cx, y + h * 0.68f, T(S_ADD_GAMES), 20, UI_FONT_BOLD, ui_alpha(sel ? UI_WHITE : UI_GREY, alpha),
                UI_ALIGN_CENTER, w - 14);
    ui_round_outline(x, y, w, h, 10, sel ? 3 : 1, ui_alpha(sel ? UI_GREEN_HI : UI_GREEN_DIM, alpha));
}

/* a favorite's star: five points on a dark disc, top right of a card */
static void draw_star(float cx, float cy, float r, float alpha)
{
    ui_circle(cx, cy, r * 1.25f, ui_alpha((UiColor){0x08, 0x10, 0x04, 0xFF}, 0.85f * alpha));
    SDL_FPoint p[10];
    for (int i = 0; i < 10; i++) {
        const float a = -1.5707963f + i * 0.6283185f, k = i % 2 ? r * 0.45f : r;
        p[i] = (SDL_FPoint){cx + cosf(a) * k, cy + sinf(a) * k};
    }
    const UiColor gold = ui_alpha((UiColor){0xF0, 0xC0, 0x20, 0xFF}, alpha);
    for (int i = 0; i < 10; i++) {
        ui_line(cx, cy, p[i].x, p[i].y, r * (i % 2 ? 0.5f : 0.36f), gold);
        ui_line(p[i].x, p[i].y, p[(i + 1) % 10].x, p[(i + 1) % 10].y, 1.6f, gold);
    }
}

/* The disc in a drive's card (#606): a disc in its corner, and on the big
 * cards its state along the bottom ("In the drive", the copy's progress) */
static void draw_disc_mark(float x, float y, float w, float h, float alpha)
{
    const bool tile = w > h;
    const float r = tile ? 8 : fminf(15, fmaxf(8, w * 0.085f));
    const float cx = x + r + (tile ? 3 : 9), cy = y + r + (tile ? 3 : 9);
    ui_circle(cx, cy, r * 1.25f, ui_alpha((UiColor){0x08, 0x10, 0x04, 0xFF}, 0.85f * alpha));
    ui_circle(cx, cy, r, ui_alpha((UiColor){0xC8, 0xD4, 0xC0, 0xFF}, alpha));
    ui_ring(cx, cy, r * 0.62f, r * 0.62f, 0, 1.2f, ui_alpha((UiColor){0x8A, 0x9A, 0x84, 0xFF}, alpha));
    ui_circle(cx, cy, r * 0.26f, ui_alpha((UiColor){0x08, 0x10, 0x04, 0xFF}, alpha));
    const char *st = dash_disc_status();
    if (!tile && st[0] && w > 90) {
        const float fs = fminf(15, fmaxf(10, w * 0.075f)), bh = fs + 12;
        ui_round(x + 6, y + h - bh - 6, w - 12, bh, 8, ui_alpha((UiColor){0x06, 0x12, 0x03, 0xFF}, 0.88f * alpha));
        ui_text_fit(x + w / 2, y + h - bh - 6 + 5, st, fs, UI_FONT_BOLD, ui_alpha(UI_GREEN_HI, alpha), UI_ALIGN_CENTER,
                    w - 22);
    }
}

/* The regions a disc's certificate allows, as the console's names */
static const char *region_text(uint32_t regions)
{
    static const char *const k_reg[8] = {"-", "NTSC-U", "NTSC-J", "NTSC-U/J", "PAL", "NTSC-U/PAL",
                                         "NTSC-J/PAL", "World"};
    return k_reg[regions & 7];
}

/* Another game in the library has g's name (two releases, two versions):
 * its tile tells them apart by region and version (1), or by the file's
 * name when those are the same too (2: a modified disc beside the game) */
static int title_repeats(const LibGame *g)
{
    const int n = lib_count();
    int r = 0;
    for (int i = 0; i < n; i++) {
        const LibGame *o = lib_get(i);
        if (o && o != g && !o->hidden && !SDL_strcasecmp(o->g.title, g->g.title)) {
            if (o->g.regions == g->g.regions && o->g.version == g->g.version) {
                return 2;
            }
            r = 1;
        }
    }
    return r;
}

/* g's file's name, whole (a modded copy's name is often in brackets),
 * without the folder or the extension: what tells apart two discs of the
 * same name, region and version (title_repeats 2) */
static void file_label(const LibGame *g, char *info, size_t n)
{
    const char *b = g->g.path, *prev = NULL;
    for (const char *q = b; *q; q++) {
        if (*q == '/' || *q == '\\') {
            prev = b;
            b = q + 1;
        }
    }
    if (prev && !SDL_strcasecmp(b, "default.xbe")) {
        /* an extracted game's XBE: its folder's name */
        snprintf(info, n, "%.*s", (int)(b - 1 - prev), prev);
        return;
    }
    snprintf(info, n, "%s", b);
    char *dot = strrchr(info, '.');
    if (dot && dot != info) {
        const bool cci = !SDL_strcasecmp(dot, ".cci");
        *dot = 0;
        char *x = strrchr(info, '.');
        if (x && x != info && !SDL_strcasecmp(x, ".xiso")) {
            *x = 0;         /* name.xiso.iso */
        } else if (cci && x && x != info && x[1] && strspn(x + 1, "0123456789") == strlen(x + 1)) {
            *x = 0;         /* a split CCI's name.1.cci */
        }
    }
}

/* the icons view's tile: the disc's icon, the title, the publisher and year under */
static void draw_tile(LibGame *g, float x, float y, float w, float h, bool sel, float alpha)
{
    if (g->hidden) {
        alpha *= 0.45f;
    }
    const bool arcade = xd_is_arcade(&g->g), locked = lib_locked(g);
    const float a0 = alpha;
    if (locked) {
        alpha *= 0.5f;
    }
    if (sel) {
        ui_glow(x + w / 2, y + h / 2, w * 0.7f, ui_alpha(UI_GREEN, 0.3f * alpha));
    }
    ui_round(x, y, w, h, 8, ui_alpha(sel ? (UiColor){0x1A, 0x44, 0x0C, 0xFF} : (UiColor){0x0E, 0x26, 0x07, 0xFF}, alpha));
    const float is = h - 10;
    UiTex *ic = lib_icon(g);
    if (ic) {
        ui_image(ic, x + 5, y + 5, is, is, alpha);
    } else if (arcade) {
        ui_round(x + 5, y + 5, is, is, 6, ui_alpha((UiColor){0x5A, 0x2E, 0x08, 0xFF}, alpha));
        if (!locked) {
            draw_arcade_stick(x + 5 + is / 2, y + 5 + is / 2, is, ui_alpha(k_arc_orange, alpha));
        }
    } else {
        ui_round(x + 5, y + 5, is, is, 6, ui_alpha((UiColor){0x1E, 0x52, 0x0A, 0xFF}, alpha));
        ui_text(x + 5 + is / 2, y + 5 + is * 0.18f, "X", is * 0.6f, UI_FONT_BOLD, ui_alpha(UI_GREEN, alpha),
                UI_ALIGN_CENTER);
    }
    if (locked) {
        draw_lock(x + 5 + is / 2, y + 5 + is / 2, is * 0.34f, a0);
    }
    const float tx = x + is + 14;
    /* a Chihiro game's: a small ARCADE tag after its name */
    const char *tag = T(S_ARCADE_TAG);
    const float tagw = arcade ? ui_text_width(tag, 11, UI_FONT_BOLD) + 12 : 0;
    const float tw = w - is - 22 - (g->fav ? 18 : 0) - (arcade ? tagw + 8 : 0);
    const float nw = ui_text_fit(tx, y + 6, g->g.title, 19, sel ? UI_FONT_BOLD : UI_FONT_REGULAR,
                                 ui_alpha(UI_WHITE, alpha), UI_ALIGN_LEFT, tw);
    if (arcade) {
        ui_round(tx + nw + 8, y + 9, tagw, 17, 4, ui_alpha(k_arc_orange, alpha));
        ui_text(tx + nw + 8 + tagw / 2, y + 11, tag, 11, UI_FONT_BOLD, ui_alpha(k_arc_dark, alpha), UI_ALIGN_CENTER);
    }
    char info[120];
    const char *pub = lib_publisher(g);
    const int rep = title_repeats(g);
    if (dash_disc_is(g)) {
        snprintf(info, sizeof(info), "%s", dash_disc_status());     /* the disc's state */
    } else if (rep == 2) {
        file_label(g, info, sizeof(info));
    } else if (rep && arcade) {
        /* a Chihiro game's: its product number tells them apart */
        char serial[16];
        nc_arc_serial(g->g.title_id, g->g.version, serial, sizeof(serial));
        snprintf(info, sizeof(info), "%s%s%.0d", serial, g->g.year ? " · " : "", g->g.year);
    } else if (rep) {
        /* the same name twice: what tells them apart, region and version */
        snprintf(info, sizeof(info), "%s · v%u%s%.0d", region_text(g->g.regions), g->g.version,
                 g->g.year ? " · " : "", g->g.year);
    } else if (g->g.year) {
        snprintf(info, sizeof(info), "%s%s%d", pub, *pub ? " · " : "", g->g.year);
    } else {
        snprintf(info, sizeof(info), "%s", pub);
    }
    ui_text_fit(tx, y + h - 26, info, 15, UI_FONT_REGULAR, ui_alpha(UI_GREY, alpha), UI_ALIGN_LEFT, w - is - 22);
    if (g->fav) {
        draw_star(x + w - 14, y + 15, 7, alpha);
    }
    ui_round_outline(x, y, w, h, 8, sel ? 2.5f : 1, ui_alpha(sel ? UI_GREEN_HI : UI_GREEN_DIM, alpha));
}

static void open_game(LibGame *g)
{
    D.cur = g;
    if (xd_is_arcade(&g->g)) {
        lib_arc_key(g);     /* its MAME file looked for again (put there since the scan) */
    }
    char p[1200];
    game_cfg_path(g, p, sizeof(p));
    cfg_load(&D.game, p);
    cfg_migrate(&D.game);
    if (cfg_shaders_migrate(&D.game)) {
        cfg_save(&D.game);
    }
    D.sel[SCR_GAME] = 0;
    dash_push(SCR_GAME);
}

#define MAX_SHOWN 16384

/* The user's own order changed on the Games screen (#575): a game picked up
 * (A, a click), carried (the d-pad, the mouse) and put down (A, a click, or
 * the mouse's button let go where it was dragged to), B putting it back */
static struct {
    bool on;
    LibGame *held;
    int pos, from;      /* where it is now, where it was picked up */
    bool drag;          /* picked by the mouse's press: let go after a move puts it down */
} R;

void dash_games_reorder(void)
{
    R.on = true;
    R.held = NULL;
}

/* v's game at from moved to to (those between moving up one) */
static void vis_move(LibGame **v, int from, int to)
{
    LibGame *g = v[from];
    if (from < to) {
        memmove(v + from, v + from + 1, (size_t)(to - from) * sizeof(*v));
    } else if (from > to) {
        memmove(v + to + 1, v + to, (size_t)(from - to) * sizeof(*v));
    }
    v[to] = g;
}

/* the game held put down where it is shown (before the game after it) */
static void put_down(LibGame **v, int n)
{
    lib_order_move(R.held, R.pos + 1 < n ? v[R.pos + 1] : NULL);
    R.held = NULL;
    R.drag = false;
    snd_play(SND_TAB);
}

static void scr_games(void)
{
    const float W = ui_w(), H = ui_h();
    /* hidden games left out here only (the rest of the dashboard sees them all) */
    lib_show_hidden(cfg_bool(&D.global, "ui.showhidden", false));
    static LibGame *vis[MAX_SHOWN];
    const int total = lib_count();
    int n = dash_find_list(vis, MAX_SHOWN);
    g_last_played = lib_last_played_time();
    const char *desc = dash_find_desc();
    const bool filtered = desc[0] != 0;
    char sub[300];
    if (filtered) {
        char cnt[64];
        snprintf(cnt, sizeof(cnt), T(S_SHOWING), n, total);
        snprintf(sub, sizeof(sub), "%s    %s", cnt, desc);
    } else {
        snprintf(sub, sizeof(sub), "%d", total);
    }
    /* the games hidden and left out: how many (Search shows them again) */
    const int nhid = cfg_bool(&D.global, "ui.showhidden", false) ? 0 : lib_hidden_count();
    if (nhid) {
        char hid[64];
        snprintf(hid, sizeof(hid), T(S_N_HIDDEN), nhid);
        const size_t sl = strlen(sub);
        snprintf(sub + sl, sizeof(sub) - sl, "    %s", hid);
    }
    const bool custom = dash_find_custom();
    if (!custom || filtered) {
        R.on = false;
        R.held = NULL;
    }
    draw_header(T(S_GAMES), R.on ? T(S_ORDER_HOWTO) : sub);
    if ((D.in.y || D.in.find) && !R.on) {
        dash_find_open(true);   /* the search, the keyboard up */
        return;
    }
    if (D.in.view) {
        dash_find_next_view();
    }
    /* the disc in a drive (#606): first, outside a search and the user's order */
    LibGame *disc = filtered || R.on ? NULL : dash_disc_game();
    if (disc && n < MAX_SHOWN) {
        memmove(vis + 1, vis, sizeof(*vis) * (size_t)n);
        vis[0] = disc;
        n++;
    }
    if (D.in.ls || D.in.rs) {
        /* the hidden games shown or left out, without the search (#516) */
        const bool show = !cfg_bool(&D.global, "ui.showhidden", false);
        cfg_set_bool(&D.global, "ui.showhidden", show);
        cfg_save(&D.global);
        dash_toast(T(show ? S_HIDDEN_SHOWN : S_HIDDEN_LEFT_OUT));
    }
    if (!total && !disc) {
        /* (every game hidden: not "no games yet", Search shows them) */
        ui_text(W / 2, H * 0.45f, lib_scanning() ? T(S_SCANNING) : nhid ? T(S_ALL_HIDDEN) : T(S_NO_GAMES), 26,
                UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_CENTER);
        if (D.in.back) {
            dash_pop();
        }
        draw_hints(T(S_ADD_GAMES), T(S_BACK), NULL, nhid ? T(S_FIND) : NULL);    /* while it scans too */
        if (D.in.ok || D.in.click) {
            dash_browse_games();
        }
        return;
    }
    if (!n) {
        /* the search found nothing: say so, B clears it */
        ui_text(W / 2, H * 0.42f, T(S_NO_MATCH), 26, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_CENTER);
        if (D.in.back) {
            dash_find_clear();
        }
        draw_hints(NULL, T(S_CLEAR_FILTERS), NULL, T(S_FIND));
        return;
    }
    /* the games, then (no search on, the order not being changed) a card that
     * adds more (the file browser) */
    const int nc = n + (filtered || R.on ? 0 : 1);
    int hi = -1;    /* the game held: where the order has it */
    for (int i = 0; R.held && i < n; i++) {
        if (vis[i] == R.held) {
            hi = i;
        }
    }
    if (hi < 0) {
        R.held = NULL;
    }
    const int view = dash_find_view();
    const float top = 140, bottom = H - 150, gw = W - 120;
    float cw, ch, gx, gy;   /* a cell, the gaps between */
    int cols, vrows;        /* across, and rows on screen */
    if (view == 0) {
        /* big box-shaped cards (box art is 7:10): the largest whose rows (one
         * or two) hold every game; more: two rows that scroll */
        gx = 24;
        gy = 36;
        ch = (bottom - top) / 2 - 18;
        cw = ch * 0.70f;
        cols = (int)((gw + gx) / (cw + gx)) > 0 ? (int)((gw + gx) / (cw + gx)) : 1;
        float best = 0;
        for (int r = 1; r <= 2; r++) {
            const int need = (nc + r - 1) / r;
            const float by_h = (bottom - top - 30) / r - (r > 1 ? 18 : 0);
            const float by_w = ((gw + gx) / need - gx) / 0.70f;
            const float chr = fminf(by_h, by_w);
            if (chr > best && chr >= ch * 0.9f) {
                best = chr;
                ch = chr;
                cw = chr * 0.70f;
                cols = (int)((gw + gx) / (cw + gx));
            }
        }
        vrows = 2;
    } else if (view == 1) {
        /* small covers: four rows */
        gx = 14;
        gy = 16;
        vrows = 4;
        ch = (bottom - top + 10 - gy * (vrows - 1)) / vrows;
        cw = ch * 0.70f;
        cols = (int)((gw + gx) / (cw + gx));
    } else {
        /* icons and names: rows of tiles */
        gx = 14;
        gy = 10;
        ch = 58;
        cw = 272;
        vrows = (int)((bottom - top + 10 + gy) / (ch + gy));
        cols = (int)((gw + gx) / (cw + gx));
    }
    cols = cols > 0 ? cols : 1;
    const float x0 = (W - (cols * (cw + gx) - gx)) / 2;
    /* the selection is the game's: it stays on it while games join or the order changes */
    static LibGame *s_selg;
    static bool s_on_add;
    int *sel = &D.sel[SCR_GAMES], *scroll = &D.scroll[SCR_GAMES];
    if (R.held) {
        *sel = R.pos;   /* the game held, where it was carried */
    } else if (s_on_add && !filtered && !R.on) {
        *sel = n;
    } else if (s_selg) {
        for (int i = 0; i < n; i++) {
            if (vis[i] == s_selg) {
                *sel = i;
                break;
            }
        }
    }
    *sel = *sel >= nc ? nc - 1 : *sel < 0 ? 0 : *sel;
    if (D.in.left) {
        *sel = *sel > 0 ? *sel - 1 : nc - 1;
    }
    if (D.in.right) {
        *sel = (*sel + 1) % nc;
    }
    if (D.in.up && *sel >= cols) {
        *sel -= cols;
    }
    if (D.in.down) {
        *sel = *sel + cols < nc ? *sel + cols : nc - 1;
    }
    if (D.in.lb) {
        *sel = *sel >= cols * vrows ? *sel - cols * vrows : 0;
    }
    if (D.in.rb) {
        *sel = *sel + cols * vrows < nc ? *sel + cols * vrows : nc - 1;
    }
    if (R.held) {
        /* shown where it is carried to, the rest making room */
        R.pos = *sel < n ? *sel : n - 1;
        *sel = R.pos;
        vis_move(vis, hi, R.pos);
    }
    /* the triggers: the next (or this, then the last) group's first game,
     * by the order (a letter, a publisher, a year; the favorites); in the
     * user's own order the order changed or left */
    static double s_jump_at;
    static char s_jump[80];
    if (custom && (D.in.lt || D.in.rt) && !filtered) {
        R.on = !R.on;
        R.held = NULL;
        snd_play(SND_TAB);
    } else if ((D.in.lt || D.in.rt) && n && !custom) {
        int i = *sel < n ? *sel : n - 1;
        const int gcur = dash_find_group(vis[i]);
        if (D.in.rt) {
            while (i < n && dash_find_group(vis[i]) == gcur) {
                i++;
            }
            i = i < n ? i : *sel < n ? *sel : n - 1;    /* the last group: stays */
        } else {
            if ((*sel >= n || i > 0) && (*sel >= n || dash_find_group(vis[i - 1]) == gcur)) {
                /* within a group (or on the add card, after the last): this group's first */
                while (i > 0 && dash_find_group(vis[i - 1]) == gcur) {
                    i--;    /* this group's first */
                }
            } else if (i > 0) {
                const int gprev = dash_find_group(vis[i - 1]);
                i--;
                while (i > 0 && dash_find_group(vis[i - 1]) == gprev) {
                    i--;
                }
            }
        }
        *sel = i;
        snprintf(s_jump, sizeof(s_jump), "%s", dash_find_group_name(vis[i]));
        s_jump_at = ui_time();
        snd_play(SND_TAB);
    }
    if (D.in.wheel) {
        *scroll -= (int)D.in.wheel;
    }
    const int rows = (nc + cols - 1) / cols;
    static int s_prev = -1, s_prev_cols, s_prev_view;
    if (*sel != s_prev || cols != s_prev_cols || view != s_prev_view) {
        /* the selection moved (a press, a jump, games joining before it): in sight */
        if (*sel / cols < *scroll) {
            *scroll = *sel / cols;
        }
        if (*sel / cols > *scroll + vrows - 1) {
            *scroll = *sel / cols - vrows + 1;
        }
    }
    *scroll = *scroll > rows - vrows ? rows - vrows : *scroll;
    *scroll = *scroll < 0 ? 0 : *scroll;
    /* the rows on screen (and the selected card's glow), not the next one's top */
    ui_clip(0, top - 20, W, vrows * (ch + gy) - gy + 20 + (view == 2 ? 6 : 16));
    float hx = 0, hy = 0, hk = 1;     /* the game held: drawn last, over the rest */
    bool hdraw = false, drop = false;
    for (int r = 0; r <= vrows; r++) {
        for (int c = 0; c < cols; c++) {
            const int i = (*scroll + r) * cols + c;
            if (i >= nc) {
                break;
            }
            const bool s = i == *sel;
            const bool held = R.held && i == R.pos;
            const float k = held ? (view < 2 ? 1.16f : 1.06f) : s && view < 2 ? (view ? 1.08f : 1.06f) : 1.0f;
            const float x = x0 + c * (cw + gx) - cw * (k - 1) / 2, y = top + r * (ch + gy) - ch * (k - 1) / 2;
            const bool over = D.in.mx >= x && D.in.mx < x + cw && D.in.my >= y && D.in.my < y + ch &&
                              D.in.my < bottom + 20;
            if (over && D.in.moved) {
                *sel = i;
            }
            const float a = ease(D.anim * 4 - (r * cols + c) * (view ? 0.01f : 0.04f));
            if (i == n) {
                draw_add_card(x, y, cw * k, ch * k, s, a);
                if (over && D.in.click) {
                    dash_browse_games();
                }
                continue;
            }
            LibGame *g = vis[i];
            if (R.on) {
                if (over && D.in.click) {
                    /* picked up (dragged, or carried to the next click), or put down here */
                    if (!R.held) {
                        R.held = g;
                        R.pos = R.from = i;
                        R.drag = true;
                        snd_play(SND_TAB);
                    } else {
                        *sel = i;
                        drop = true;
                    }
                    D.in.click = false;
                }
                if (held) {
                    hx = x;
                    hy = y;
                    hk = k;
                    hdraw = true;
                    continue;
                }
            }
            if (view == 2) {
                draw_tile(g, x, y, cw, ch, s, a);
                if (dash_disc_is(g)) {
                    draw_disc_mark(x, y, cw, ch, a);
                } else if (is_last_played(g)) {
                    draw_last_mark(x, y, cw, ch, 8, a);
                }
            } else {
                draw_card(g, x, y, cw * k, ch * k, s, a);
                if (dash_disc_is(g)) {
                    draw_disc_mark(x, y, cw * k, ch * k, a);
                } else {
                    if (g->fav) {
                        draw_star(x + cw * k - (view ? 11 : 18), y + (view ? 11 : 18), view ? 6 : 10, a);
                    }
                    if (is_last_played(g)) {
                        draw_last_mark(x, y, cw * k, ch * k, 10, a);
                    }
                }
            }
            if (over && D.in.click) {
                open_game(g);
            }
        }
    }
    if (hdraw) {
        /* lifted: bigger, a shadow under it */
        ui_round(hx + 8, hy + 10, cw * hk, ch * hk, 10, ui_alpha(UI_BLACK, 0.45f));
        if (view == 2) {
            draw_tile(R.held, hx, hy, cw * hk, ch * hk, true, 1);
        } else {
            draw_card(R.held, hx, hy, cw * hk, ch * hk, true, 1);
        }
    }
    ui_unclip();
    if (R.held) {
        /* carried by the mouse (or clicked) to another place: shown there now */
        const int to = *sel < n ? *sel : n - 1;
        vis_move(vis, R.pos, to);
        R.pos = to;
        *sel = to;
        if (R.drag && !(SDL_GetGlobalMouseState(NULL, NULL) & SDL_BUTTON_LMASK)) {
            /* the button let go: dragged elsewhere, put down; else a click,
             * the next one puts it down */
            if (*sel != R.from) {
                drop = true;
            }
            R.drag = false;
        }
    }
    s_prev = *sel;
    s_prev_cols = cols;
    s_prev_view = view;
    s_on_add = *sel == n && !filtered;
    s_selg = *sel < n ? vis[*sel] : NULL;
    /* the letter (or group) jumped to, big, for a moment */
    if (s_jump[0] && ui_time() - s_jump_at < 0.9) {
        const float t = (float)(ui_time() - s_jump_at), al = t < 0.6f ? 1 : 1 - (t - 0.6f) / 0.3f;
        const float tw = ui_text_width(s_jump, 64, UI_FONT_BOLD), bw = fmaxf(tw + 60, 130), bh = 104;
        ui_round((W - bw) / 2, (H - bh) / 2 - 20, bw, bh, 18, ui_alpha((UiColor){0x08, 0x1A, 0x04, 0xF0}, al));
        ui_round_outline((W - bw) / 2, (H - bh) / 2 - 20, bw, bh, 18, 2, ui_alpha(UI_GREEN_HI, al));
        ui_text(W / 2, (H - bh) / 2 - 2, s_jump, 64, UI_FONT_BOLD, ui_alpha(UI_WHITE, al), UI_ALIGN_CENTER);
    }
    LibGame *g = s_selg;
    if (*sel == n) {
        ui_text_fit(60, H - 128, T(S_ADD_GAMES), 32, UI_FONT_BOLD, UI_WHITE, UI_ALIGN_LEFT, W - 400);
        if (D.in.ok) {
            dash_browse_games();
        }
    }
    if (g) {
        const float tw = ui_text_fit(60, H - 128, g->g.title, 32, UI_FONT_BOLD, UI_WHITE, UI_ALIGN_LEFT, W - 560);
        if (g->fav) {
            draw_star(60 + tw + 22, H - 110, 10, 1);
        }
        char info[200];
        const char *pub = lib_publisher(g);
        char year[16] = "";
        if (g->g.year) {
            snprintf(year, sizeof(year), "%d  ", g->g.year);
        }
        char file[160] = "";
        if (title_repeats(g) == 2 && !dash_disc_is(g)) {  /* (the disc's mark tells it apart) */
            file_label(g, file, sizeof(file) - 2);
            strcat(file, "  ");
        }
        /* a game folder's size isn't known (its files aren't added up) */
        char gb[24] = "";
        if (g->g.size > 0) {
            snprintf(gb, sizeof(gb), "  %.1f GB", g->g.size / 1073741824.0);
        }
        if (xd_is_arcade(&g->g)) {
            /* a Chihiro game's: its product number (the list file's size isn't the game's) */
            char serial[16];
            nc_arc_serial(g->g.title_id, g->g.version, serial, sizeof(serial));
            snprintf(info, sizeof(info), "%s%s%s%s", file, pub, *pub ? "  " : "", year);
            snprintf(info + strlen(info), sizeof(info) - strlen(info), "%s", serial);
        } else {
            snprintf(info, sizeof(info), "%s%s%s%s%s  v%u%s", file, pub, *pub ? "  " : "", year,
                     region_text(g->g.regions), g->g.version, gb);
        }
        if (dash_disc_is(g) && !dash_disc_ready()) {
            info[0] = 0;    /* a drive, no game read */
        }
        ui_text_fit(W - 60, H - 120, info, 20, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_RIGHT, 480);
        char played[256];
        played_text(g, played, sizeof(played));
        if (dash_disc_is(g)) {
            snprintf(played, sizeof(played), "%s", dash_disc_status());   /* the disc's state instead */
        }
        if (played[0]) {
            ui_text_fit(W - 60, H - 94, played, 18, UI_FONT_REGULAR, UI_GREEN, UI_ALIGN_RIGHT, 560);
        }
        if (R.on) {
            if (D.in.ok && !R.held) {
                R.held = g;
                R.pos = R.from = *sel;
                R.drag = false;
                snd_play(SND_TAB);
            } else if (D.in.ok) {
                drop = true;
            }
        } else {
            if (D.in.ok) {
                open_game(g);
            }
            if (D.in.x && (!dash_disc_is(g) || dash_disc_playable())) {
                launch_game(g, NULL);   /* straight in */
            }
        }
    }
    if (drop && R.held) {
        put_down(vis, n);
    }
    const char *fs = lib_fetch_status();
    if (fs) {
        ui_text(W - 60, lib_scanning() ? 116 : 84, fs, 18, UI_FONT_REGULAR, UI_GREEN, UI_ALIGN_RIGHT);
    }
    if (D.in.back) {
        if (R.held) {
            R.held = NULL;      /* put back where it was */
            R.drag = false;
        } else if (R.on) {
            R.on = false;
        } else if (filtered) {
            dash_find_clear();  /* the search off first, then out */
        } else {
            dash_pop();
        }
    }
    if (R.on) {
        draw_hints(T(R.held ? S_PUT_HERE : S_PICK_UP), T(R.held ? S_CANCEL : S_KB_DONE), NULL, NULL);
        return;
    }
    const bool playable = g && (!dash_disc_is(g) || dash_disc_playable());  /* (a drive with no game: none) */
    float px = draw_hints(T(S_SELECT), T(filtered ? S_CLEAR_FILTERS : S_BACK), playable ? T(S_PLAY) : NULL, T(S_FIND));
    px = draw_hint_at(px, 4, T(custom && !filtered ? S_CHANGE_ORDER : S_JUMP));
    draw_hint_at(px, 5, T(S_VIEW));
}

/* ------------------------------------------------------------ a game */

static char g_cover_file[1024];
static SDL_AtomicInt g_cover_file_set;

static void SDLCALL cover_file_cb(void *ud, const char *const *files, int filter)
{
    (void)ud;
    (void)filter;
    if (files && files[0] && !SDL_GetAtomicInt(&g_cover_file_set)) {
        snprintf(g_cover_file, sizeof(g_cover_file), "%s", files[0]);
        SDL_SetAtomicInt(&g_cover_file_set, 1);
    }
}

/* ------------------------------------------------------------ text fields */

void dash_edit_begin(const char *key, const char *text)
{
    D.edit_key = key;
    snprintf(D.edit_tmp, sizeof(D.edit_tmp), "%s", text);
    D.edit_cur = D.edit_anc = strlen(D.edit_tmp);
    D.edit_drag = false;
    D.edit_sx = 0;
    D.edit_t = ui_time();
    D.typing = true;    /* a keyboard's letters type (not the keys' moves) */
    /* the on-screen keyboard: the Xbox's for all, the PC's when a gamepad
     * opened the field (a keyboard's or a mouse's: typed in place) */
#ifdef XBASED_UWP
    D.edit_osk = true;
#else
    D.edit_osk = D.in.pad;
#endif
    SDL_StartTextInput(SDL_GetKeyboardFocus());
}

void dash_edit_end(void)
{
    D.edit_key = NULL;
    D.edit_osk = false;
    D.typing = false;
    SDL_StopTextInput(SDL_GetKeyboardFocus());
}

/* the UTF-8 characters' starts before and after byte i */
static size_t u8_prev(const char *s, size_t i)
{
    while (i > 0 && ((unsigned char)s[--i] & 0xC0) == 0x80) {
    }
    return i;
}

static size_t u8_next(const char *s, size_t i)
{
    if (s[i]) {
        while (((unsigned char)s[++i] & 0xC0) == 0x80) {
        }
    }
    return i;
}

/* the caret and the selection's end inside the text; touched: the caret
 * shown steady a moment (a key's) */
static void edit_cur_fix(bool touched)
{
    const size_t n = strlen(D.edit_tmp);
    if (D.edit_cur > n) {
        D.edit_cur = n;
    }
    if (D.edit_anc > n) {
        D.edit_anc = n;
    }
    if (touched) {
        D.edit_t = ui_time();
    }
}

/* the selection: bytes a to b (a == b: none) */
static void edit_sel(size_t *a, size_t *b)
{
    *a = D.edit_cur < D.edit_anc ? D.edit_cur : D.edit_anc;
    *b = D.edit_cur < D.edit_anc ? D.edit_anc : D.edit_cur;
}

/* the selection taken out of the text, the caret where it began; false: none */
static bool edit_sel_out(void)
{
    size_t a, b;
    edit_sel(&a, &b);
    if (a == b) {
        return false;
    }
    memmove(D.edit_tmp + a, D.edit_tmp + b, strlen(D.edit_tmp) - b + 1);
    D.edit_cur = D.edit_anc = a;
    return true;
}

/* the selection to the clipboard (#617); none: the whole text (#603) */
static void edit_copy(void)
{
    size_t a, b;
    edit_sel(&a, &b);
    if (a == b) {
        SDL_SetClipboardText(D.edit_tmp);
        return;
    }
    char t[sizeof(D.edit_tmp)];
    memcpy(t, D.edit_tmp + a, b - a);
    t[b - a] = 0;
    SDL_SetClipboardText(t);
}

void dash_edit_type(const char *s)
{
    edit_cur_fix(true);
    edit_sel_out();     /* typed over the selection */
    D.edit_anc = D.edit_cur;
    const size_t n = strlen(D.edit_tmp);
    size_t k = strlen(s);
    if (n + k >= sizeof(D.edit_tmp)) {
        /* (a paste longer than the room left: the whole characters that fit) */
        k = sizeof(D.edit_tmp) - 1 - n;
        while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80) {
            k--;
        }
        if (!k) {
            return;
        }
    }
    memmove(D.edit_tmp + D.edit_cur + k, D.edit_tmp + D.edit_cur, n - D.edit_cur + 1);
    memcpy(D.edit_tmp + D.edit_cur, s, k);
    D.edit_cur += k;
    D.edit_anc = D.edit_cur;
}

void dash_edit_rub_out(void)
{
    edit_cur_fix(true);
    if (edit_sel_out()) {
        return;
    }
    const size_t n = strlen(D.edit_tmp), p = u8_prev(D.edit_tmp, D.edit_cur);
    memmove(D.edit_tmp + p, D.edit_tmp + D.edit_cur, n - D.edit_cur + 1);
    D.edit_cur = D.edit_anc = p;
}

void dash_edit_left(void)
{
    edit_cur_fix(true);
    size_t a, b;
    edit_sel(&a, &b);
    D.edit_cur = D.edit_anc = a != b ? a : u8_prev(D.edit_tmp, D.edit_cur);
}

void dash_edit_right(void)
{
    edit_cur_fix(true);
    size_t a, b;
    edit_sel(&a, &b);
    D.edit_cur = D.edit_anc = a != b ? b : u8_next(D.edit_tmp, D.edit_cur);
}

void dash_edit_keys(void)
{
    char *b = D.edit_tmp;
    if (D.in.text) {
        dash_edit_type(D.in.text);
    }
    const bool word = (D.in.mod & SDL_KMOD_CTRL) != 0, shift = (D.in.mod & SDL_KMOD_SHIFT) != 0;
    edit_cur_fix(D.in.key != 0);
    size_t sa, sb;
    edit_sel(&sa, &sb);
    if (word && D.in.key == SDLK_A) {
        D.edit_anc = 0;     /* all of it selected */
        D.edit_cur = strlen(b);
        return;
    }
    if ((word && (D.in.key == SDLK_C || D.in.key == SDLK_INSERT || D.in.key == SDLK_X)) ||
        (shift && D.in.key == SDLK_DELETE && sa != sb)) {
        /* the selection (none: the field's text) to the clipboard, Ctrl+X
         * and Shift+Delete taking it out (#603, #617; Ctrl+V's paste comes
         * as typed text, poll_input) */
        edit_copy();
        if (D.in.key == SDLK_X || D.in.key == SDLK_DELETE) {
            if (!edit_sel_out()) {
                b[0] = 0;
                D.edit_cur = D.edit_anc = 0;
            }
        }
        D.in.x = false;
        return;
    }
    const size_t n = strlen(b);
    switch (D.in.key) {
    case SDLK_BACKSPACE:
        dash_edit_rub_out();
        D.in.back = false;
        break;
    case SDLK_DELETE:
        if (!edit_sel_out() && D.edit_cur < n) {
            const size_t q = u8_next(b, D.edit_cur);
            memmove(b + D.edit_cur, b + q, n - q + 1);
        }
        D.in.x = false;
        break;
    case SDLK_LEFT:
        if (sa != sb && !shift) {
            D.edit_cur = sa;    /* (a selection's start, it let go) */
        } else {
            do {
                D.edit_cur = u8_prev(b, D.edit_cur);    /* Ctrl: to the word's start */
            } while (word && D.edit_cur > 0 && (b[D.edit_cur - 1] != ' ' || b[D.edit_cur] == ' '));
        }
        D.in.left = false;
        break;
    case SDLK_RIGHT:
        if (sa != sb && !shift) {
            D.edit_cur = sb;
        } else {
            do {
                D.edit_cur = u8_next(b, D.edit_cur);    /* Ctrl: to the next word's start */
            } while (word && D.edit_cur < n && (b[D.edit_cur] == ' ' || b[D.edit_cur - 1] != ' '));
        }
        D.in.right = false;
        break;
    case SDLK_HOME:
        D.edit_cur = 0;
        break;
    case SDLK_END:
        D.edit_cur = n;
        break;
    default:
        return;
    }
    if (!shift) {
        D.edit_anc = D.edit_cur;    /* moved without Shift: nothing selected */
    }
}

/* the width of D.edit_tmp's first n bytes */
static float edit_width(size_t n, float size)
{
    char t[sizeof(D.edit_tmp)];
    memcpy(t, D.edit_tmp, n);
    t[n] = 0;
    return ui_text_width(t, size, UI_FONT_REGULAR);
}

void dash_edit_draw(float x, float w, float ty, float size, bool right)
{
    edit_cur_fix(false);
    const float total = edit_width(strlen(D.edit_tmp), size), cx = edit_width(D.edit_cur, size);
    float sx = D.edit_sx;
    if (total <= w - 3) {
        sx = right ? w - 3 - total : 0;
    } else {
        /* longer than the field: its end in sight unless the caret is before it */
        if (sx + total < w - 3) {
            sx = w - 3 - total;
        }
        if (sx > 0) {
            sx = 0;
        }
        if (cx + sx < 0) {
            sx = -cx;
        }
        if (cx + sx > w - 3) {
            sx = w - 3 - cx;
        }
    }
    D.edit_sx = sx;
    ui_clip(x - 2, ty - 6, w + 4, size + 16);
    size_t a, b;
    edit_sel(&a, &b);
    if (a != b) {
        const float ax = edit_width(a, size);
        ui_rect(x + sx + ax, ty - 1, edit_width(b, size) - ax, size + 6, ui_alpha(UI_GREEN, 0.4f));
    }
    ui_text(x + sx, ty, D.edit_tmp, size, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_LEFT);
    if (((int)((ui_time() - D.edit_t) * 2) & 1) == 0) {
        ui_rect(x + sx + cx, ty, 2, size + 4, UI_GREEN_HI);
    }
    ui_unclip();
    ui_rect(x, ty + size + 8, w, 1.5f, ui_alpha(UI_GREEN, 0.5f));   /* the field's line */
}

/* the caret's byte for a click at mx, the text starting at x0 */
static size_t edit_hit(float mx, float x0, float size)
{
    size_t best = 0;
    float bd = 1e9f;
    for (size_t i = 0;; i = u8_next(D.edit_tmp, i)) {
        const float d = fabsf(x0 + edit_width(i, size) - mx);
        if (d < bd) {
            bd = d;
            best = i;
        }
        if (!D.edit_tmp[i]) {
            break;
        }
    }
    return best;
}

bool dash_edit_row(List *l, const char *label)
{
    const int i = l->count;
    const bool shown = i >= *l->scroll && i < *l->scroll + l->visible;
    const float ry = l->y + (i - *l->scroll) * l->row_h, ty = ry + (l->row_h - 26) / 2 - 2;
    const float lw = ui_text_width(label, 26, UI_FONT_BOLD);
    float fx = l->x + 12 + lw + 40;
    if (fx < l->x + l->w * 0.3f) {
        fx = l->x + l->w * 0.3f;
    }
    const float fw = l->x + l->w - 12 - fx;
    /* a click on the text places the caret (not the row's choice: Enter
     * keeps it), dragging selects from there, Shift+click from the caret,
     * a double click selects a word (#617) */
    if (shown && D.in.click && D.in.my >= ry && D.in.my < ry + l->row_h && D.in.mx >= fx - 8 &&
        D.in.mx < fx + fw + 8) {
        edit_cur_fix(true);
        D.edit_cur = edit_hit(D.in.mx, fx + D.edit_sx, 26);
        if (D.in.clicks >= 3) {
            D.edit_anc = 0;     /* a triple click: all of it */
            D.edit_cur = strlen(D.edit_tmp);
        } else if (D.in.clicks == 2) {
            const char *b = D.edit_tmp;
            size_t s0 = D.edit_cur, s1 = D.edit_cur;
            while (s0 > 0 && b[u8_prev(b, s0)] != ' ') {
                s0 = u8_prev(b, s0);
            }
            while (b[s1] && b[s1] != ' ') {
                s1 = u8_next(b, s1);
            }
            D.edit_anc = s0;
            D.edit_cur = s1;
        } else if (!D.in.shift) {
            D.edit_anc = D.edit_cur;
        }
        D.edit_drag = D.in.clicks < 2;
        D.in.click = false;
    } else if (D.edit_drag && D.in.held && D.in.mx >= 0) {
        D.edit_cur = edit_hit(D.in.mx, fx + D.edit_sx, 26);
        D.edit_t = ui_time();
        D.in.moved = false;     /* (a row passed over isn't chosen: the field stays) */
    } else if (!D.in.held) {
        D.edit_drag = false;
    }
    const bool r = list_row(l, label, NULL, NULL);
    if (shown) {
        dash_edit_draw(fx, fw, ty, 26, true);
    }
    return r;
}

/* The game's name, edited in place: Enter (A) to type and again to keep,
 * Esc to leave it; kept empty, the disc's own again. */
static void rename_row(List *l, LibGame *g)
{
    static const char k_rename[] = "rename";
    if (D.edit_key != k_rename) {
        if (list_row(l, T(S_RENAME), g->g.title, NULL)) {
            dash_edit_begin(k_rename, g->g.title);
        }
        return;
    }
    dash_edit_keys();
    if (dash_edit_row(l, T(S_RENAME))) {
        lib_set_name(g, D.edit_tmp);
        dash_edit_end();
    } else if (D.in.key == SDLK_ESCAPE || D.in.back || !list_selected(l)) {
        /* left as it was (B, Esc, another row) */
        dash_edit_end();
        D.in.back = false;
    }
}

void dash_cover_from_file(void)
{
    dash_browse_file(T(S_CHOOSE_COVER), "png;jpg;jpeg", cover_file_cb, NULL);
}

bool dash_cover_file_take(char *out, size_t n)
{
    if (!SDL_GetAtomicInt(&g_cover_file_set)) {
        return false;
    }
    snprintf(out, n, "%s", g_cover_file);
    SDL_SetAtomicInt(&g_cover_file_set, 0);
    return true;
}

static void scr_game(void)
{
    LibGame *g = D.cur;
    const float W = ui_w(), H = ui_h();
    draw_header(g->g.title, NULL);
    const bool disc = dash_disc_is(g);
    if (disc && !dash_disc_ready()) {
        /* a drive with no game read (#606): what to do, and nothing else */
        const float ch = H - 300, cw = ch * 0.7f;
        draw_card(g, 70, 150, cw, ch, false, ease(D.anim * 4));
        draw_disc_mark(70, 150, cw, ch, ease(D.anim * 4));
        List l;
        list_begin(&l, 110 + cw, 150, W - 180 - cw, ch, 60);
        dash_disc_rows(&l);
        const int rows = l.count;
        list_end(&l);
        dash_disc_message(110 + cw + 12, 160 + rows * 60 + (rows ? 20 : 0), W - 200 - cw);
        if (D.in.back) {
            dash_pop();
        }
        draw_hints(rows ? T(S_SELECT) : NULL, T(S_BACK), NULL, NULL);
        return;
    }
    /* its name typed into with the on-screen keyboard: its panel takes the input */
    const bool was_editing = D.edit_key != NULL && D.edit_osk;
    In osk = D.in;
    if (was_editing) {
        dash_text_take(&osk);
    }
    const float ch = H - 300, cw = ch * 0.7f;
    draw_card(g, 70, 150, cw, ch, false, ease(D.anim * 4));
    if (disc) {
        draw_disc_mark(70, 150, cw, ch, ease(D.anim * 4));
        dash_disc_message(110 + cw, 160 + ch, W - 180 - cw);   /* (experimental), under the actions */
    }
    /* the facts under the cover */
    /* the facts under the cover, a line each, as wide as its column (one
     * line under the whole screen ran under the menu beside it) */
    char info[3][160];
    const char *pub = lib_publisher(g);
    /* a Chihiro game's: its product number for the title ID, and whether
     * its MAME file (its key) is beside it */
    const bool arcade = xd_is_arcade(&g->g), locked = lib_locked(g);
    char serial[16] = "";
    if (arcade) {
        nc_arc_serial(g->g.title_id, g->g.version, serial, sizeof(serial));
        snprintf(info[0], sizeof(info[0]), "%s", serial);
    } else {
        snprintf(info[0], sizeof(info[0]), "%s %08X   v%u", T(S_TITLE_ID), g->g.title_id, g->g.version);
    }
    snprintf(info[1], sizeof(info[1]), "%s %s", T(S_REGION), region_text(g->g.regions));
    char year[16] = "";
    if (g->g.year) {
        snprintf(year, sizeof(year), "%s%d", *pub ? "   " : "", g->g.year);
    }
    char gb[24] = "";
    if (g->g.size > (arcade ? 1 << 20 : 0)) {     /* (a .cue's or .gdi's is the list's, not the game's) */
        snprintf(gb, sizeof(gb), "   %.1f GB", g->g.size / 1073741824.0);
    }
    snprintf(info[2], sizeof(info[2]), "%s%s%s", pub, year, gb);
    for (int i = 0; i < 3; i++) {
        ui_text_fit(70, 160 + ch + 26 * i, info[i], 18, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_LEFT, cw + 20);
    }
    {   /* its time played, when last played (#188), under the actions */
        char played[256];
        played_text(g, played, sizeof(played));
        if (played[0]) {
            ui_text_fit(110 + cw, 160 + ch + 26, played, 18, UI_FONT_REGULAR, UI_GREEN, UI_ALIGN_LEFT, W - 180 - cw);
        }
    }
    /* without its MAME file: what's missing, and where it goes, over the actions */
    float top = 150;
    if (locked) {
        const NcArcGame *a = nc_arc_game(serial);
        char zip[64], msg[320], lines[6][512];
        snprintf(zip, sizeof(zip), "%s.zip", a ? a->set : serial);
        snprintf(msg, sizeof(msg), T(S_ARC_NEEDS_ZIP), zip);
        const float mx = 110 + cw + 12, mw = W - 200 - cw;
        int n = dash_wrap_lines(msg, 24, UI_FONT_BOLD, mw, lines, 3);
        for (int i = 0; i < n; i++, top += 32) {
            ui_text(mx, top + 6, lines[i], 24, UI_FONT_BOLD, k_arc_orange, UI_ALIGN_LEFT);
        }
        top += 6;
        n = dash_wrap_lines(T(g->arc_key == 1 + NC_ARC_KEY_OTHER ? S_ARC_ZIP_OTHERS : S_ARC_ZIP_WHERE), 20,
                            UI_FONT_REGULAR, mw, lines, 3);
        for (int i = 0; i < n; i++, top += 28) {
            ui_text(mx, top + 6, lines[i], 20, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_LEFT);
        }
        if (g->arc_key == 1 + NC_ARC_KEY_OTHER) {
            n = dash_wrap_lines(T(S_ARC_ZIP_WHERE), 20, UI_FONT_REGULAR, mw, lines, 3);
            for (int i = 0; i < n; i++, top += 28) {
                ui_text(mx, top + 6, lines[i], 20, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_LEFT);
            }
        }
        top += 24;
    }
    List l;
    list_begin(&l, 110 + cw, top, W - 180 - cw, ch - (top - 150), 60);
    if (disc) {
        dash_disc_rows(&l);     /* from the disc, its copy's, copied, ejected (#606) */
    } else {
        if (locked) {
            list_next_off(LIST_OFF, 0);
        }
        if (list_row(&l, T(S_PLAY), NULL, NULL)) {
            launch_game(g, NULL);
        }
        /* Dead or Alive Ultimate (#632): both games on each of its two
         * discs (54430006, every region's four, xemu's title database),
         * its default.xbe booting the one that disc is for; either one
         * here, booted as that launcher boots it */
        static const struct {
            uint32_t title_id;
            const char *xbe, *name;
        } k_disc_games[] = {
            {0x54430006u, "Doa1.xbe", "Dead or Alive 1 Ultimate"},
            {0x54430006u, "DOA2.xbe", "Dead or Alive 2 Ultimate"},
        };
        for (size_t i = 0; i < sizeof(k_disc_games) / sizeof(k_disc_games[0]); i++) {
            if (g->g.title_id != k_disc_games[i].title_id) {
                continue;
            }
            char label[160];
            snprintf(label, sizeof(label), T(S_START_PROGRAM), k_disc_games[i].name);
            if (locked) {
                list_next_off(LIST_OFF, 0);
            }
            if (list_row(&l, label, NULL, NULL)) {
                char arg[64];
                snprintf(arg, sizeof(arg), "xbe=%s", k_disc_games[i].xbe);
                launch_game(g, arg);
            }
        }
    }
    if (locked) {
        list_next_off(LIST_OFF, 0);
    }
    if (list_row(&l, T(S_LOAD_STATE), NULL, NULL)) {
        D.sel[SCR_STATES] = 0;
        dash_push(SCR_STATES);
    }
    /* (a Chihiro has no memory units, no mods, no box art online) */
    if (!arcade && list_row(&l, T(S_SAVED_GAMES), NULL, NULL)) {  /* its saves: the list, where they are, in and out (#563) */
        D.sel[SCR_GAME_SAVES] = 0;
        dash_push(SCR_GAME_SAVES);
    }
    if (list_row(&l, T(S_GAME_SETTINGS), NULL, NULL)) {
        D.editing_game = true;
        D.sel[SCR_GAME_SETTINGS] = 0;
        D.tab = 0;
        dash_push(SCR_GAME_SETTINGS);
    }
    if (!arcade && list_row(&l, T(S_MODS), NULL, NULL)) {
        D.editing_game = true;
        D.sel[SCR_MODS] = 0;
        dash_push(SCR_MODS);
    }
    if (list_row(&l, T(S_COVERS), NULL, NULL)) {      /* the cover and where another comes from (dash_cover.c) */
        dash_cover_open(g);
    }
    if (disc) {
        /* (a disc's game isn't the library's: no favorite, name or shortcut) */
    } else if (list_row(&l, T(g->fav ? S_REMOVE_FAV : S_ADD_FAV), NULL, NULL)) {
        lib_set_favorite(g, !g->fav);
        dash_toast(T(g->fav ? S_FAV_ADDED : S_FAV_REMOVED));
    }
    if (!disc) {
        rename_row(&l, g);
    }
#ifndef XBASED_UWP
    if (!disc && list_row(&l, T(S_SHORTCUT), NULL, NULL)) {      /* (the Xbox has no desktop) */
        char png[1200], ico[1200], where[1200];
        const bool icon = lib_icon_files(g, png, sizeof(png), ico, sizeof(ico));
        dash_toast(sc_make(g->g.title, g->g.path, icon ? png : NULL, icon ? ico : NULL, where, sizeof(where))
                       ? T(S_SHORTCUT_DONE) : T(S_SHORTCUT_FAIL));
    }
#endif
    if (!disc && list_row(&l, T(g->hidden ? S_UNHIDE_GAME : S_HIDE_GAME), NULL, NULL)) {
        lib_set_hidden(g, !g->hidden);
        dash_toast(T(g->hidden ? S_GAME_HIDDEN : S_GAME_SHOWN));    /* and where to see it again */
        if (g->hidden && !cfg_bool(&D.global, "ui.showhidden", false)) {
            ui_unclip();    /* (the list's, list_end left out) */
            dash_pop();     /* gone from the Games screen */
            return;
        }
    }
    list_end(&l);
    /* a cover image picked (the dialog's callback may run on a thread of its own) */
    char cover_file[1200];
    if (dash_cover_file_take(cover_file, sizeof(cover_file)) && !lib_set_cover_file(g, cover_file)) {
        dash_toast(T(S_COVER_BAD));
    }
    /* Download cover's end, said: no name fitting the game did nothing to
     * be seen (#385), the picker opened for one */
    switch (lib_fetch_ended(g)) {
    case LIB_COVER_GOT:
        dash_toast(T(S_COVER_SET));
        break;
    case LIB_COVER_NONE:
        dash_toast(T(S_COVER_NOT_FOUND));
        dash_cover_open(g);
        break;
    case LIB_COVER_FAILED:
        dash_toast(T(S_COVER_DL_FAILED));
        break;
    }
    const char *fs = lib_fetch_status();
    if (fs) {
        ui_text(W - 60, lib_scanning() ? 116 : 84, fs, 18, UI_FONT_REGULAR, UI_GREEN, UI_ALIGN_RIGHT);
    }
    if (D.edit_key && D.edit_osk) {
        if (!was_editing) {
            /* started this frame (the row chosen): the press isn't a key's */
            memset(&osk, 0, sizeof(osk));
            osk.mx = osk.my = -1;
            osk.pad = D.in.pad;
        }
        if (dash_text_panel(&osk, T(S_RENAME))) {
            lib_set_name(g, D.edit_tmp);
            dash_edit_end();
        }
        D.in = osk;     /* the hints' glyphs: the input's own */
        dash_text_hints(&osk);
        return;
    }
    if (D.in.back) {
        dash_pop();
    }
    draw_hints(T(S_SELECT), T(S_BACK), NULL, NULL);
}

static void update_chosen(Dash *d, int choice);
static bool g_upd_asked;    /* the newer release asked about (update_ask) */
static bool g_upd_manual;   /* About's check asked for: its answer shown there */

/* a newer release: update now, not now, or no more checks */
static void update_ask(void)
{
    g_upd_asked = true;
    char msg[256];
    snprintf(msg, sizeof(msg), T(S_UPDATE_AVAILABLE), upd_version(), XBASED_VERSION);
    const char *choices[3] = {T(S_UPDATE_NOW), T(S_NOT_NOW), T(S_DONT_ASK)};
    dash_choose(msg, choices, 3, update_chosen);
}

static void scr_about(void)
{
    const float W = ui_w(), H = ui_h();
    draw_header(T(S_ABOUT), NULL);
    ui_orb(W / 2, H * 0.30f, 48, 0);
    char v[96];
    snprintf(v, sizeof(v), "%s %s", T(S_VERSION), XBASED_VERSION);
    ui_text(W / 2, H * 0.44f, "xbased", 54, UI_FONT_BOLD, UI_GREEN_HI, UI_ALIGN_CENTER);
    ui_text(W / 2, H * 0.535f, v, 22, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_CENTER);
    ui_text_fit(W / 2, H * 0.585f, T(S_ABOUT_LINE), 20, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_CENTER, W - 80);
    ui_text_fit(W / 2, H * 0.63f, "xbased-emu.com  ·  github.com/crazyriddler/xbased", 20, UI_FONT_REGULAR, UI_GREY,
                UI_ALIGN_CENTER, W - 80);
    ui_text_fit(W / 2, H * 0.675f, "Fonts: Play (SIL OFL). Box art: libretro-thumbnails.", 18, UI_FONT_REGULAR,
                UI_GREY, UI_ALIGN_CENTER, W - 80);
    /* the update check (#336): its button, chosen with A, a click or X;
     * its answer under it */
    const UpdState st = upd_state();
    const bool busy = st == UPD_CHECKING || st == UPD_INSTALLING || st == UPD_INSTALLED;
    const char *bl = T(S_CHECK_NOW);
    const float tw = ui_text_width(bl, 24, UI_FONT_BOLD);
    const float bw = tw + 96 > 340 ? tw + 96 : 340, bh = 52, bx = (W - bw) / 2, by = H * 0.735f;
    const bool over = D.in.mx >= bx && D.in.mx < bx + bw && D.in.my >= by && D.in.my < by + bh;
    const float pulse = 0.75f + 0.25f * sinf((float)ui_time() * 4);
    ui_glow(W / 2, by + bh / 2, bw * 0.6f, ui_alpha(UI_GREEN, (busy ? 0.10f : 0.22f) * pulse));
    ui_round(bx, by, bw, bh, bh / 2, busy ? (UiColor){0x14, 0x3A, 0x08, 0xFF} : (UiColor){0x3C, 0x9A, 0x12, 0xFF});
    ui_round_outline(bx, by, bw, bh, bh / 2, 2, ui_alpha(busy ? UI_GREEN_DIM : UI_GREEN_HI, busy ? 1 : pulse));
    float lx = W / 2;
    if (st == UPD_CHECKING) {
        /* working: an orbit turning beside the words */
        ui_ring(bx + bw / 2 - tw / 2 - 6, by + bh / 2, 10, 4, (float)ui_time() * 4.0f, 2, UI_GREEN_HI);
        lx += 14;
    }
    ui_text(lx, by + 12, bl, 24, UI_FONT_BOLD, busy ? UI_GREY : UI_WHITE, UI_ALIGN_CENTER);
    if (!busy && (D.in.ok || D.in.x || (over && D.in.click))) {
        g_upd_manual = true;
        g_upd_asked = false;
        upd_check_start(XBASED_VERSION);
    }
    char ans[160] = "";
    UiColor ac = UI_GREY;
    if (st == UPD_AVAILABLE) {
        snprintf(ans, sizeof(ans), T(S_UPD_FOUND), upd_version());
        ac = UI_GREEN_HI;
        if (g_upd_manual && !g_upd_asked && !D.ask) {
            update_ask();
        }
    } else if (g_upd_manual && st == UPD_CHECKING) {
        snprintf(ans, sizeof(ans), "%s", T(S_UPD_CHECKING));
    } else if (g_upd_manual && st == UPD_IDLE) {
        snprintf(ans, sizeof(ans), "%s", T(upd_version()[0] ? S_UPD_LATEST : S_UPD_NO_ANSWER));
        ac = upd_version()[0] ? UI_GREEN : UI_GREY;
    }
    if (ans[0]) {
        ui_text_fit(W / 2, by + bh + 16, ans, 20, UI_FONT_REGULAR, ac, UI_ALIGN_CENTER, W - 80);
    }
    if (D.in.back) {
        dash_pop();
    }
    draw_hints(T(S_CHECK_NOW), T(S_BACK), NULL, NULL);
}

/* ------------------------------------------------------------ the question */

static void draw_ask(void)
{
    const float W = ui_w(), H = ui_h();
    ui_rect(0, 0, W, H, (UiColor){0, 0, 0, 170});
    /* three answers take a wider panel (and the longer questions they come
     * with); a notice with its one OK the widest, its text the largest */
    const bool notice = D.nchoices == 1;
    const float w = notice ? (W - 80 < 1080 ? W - 80 : 1080) : D.nchoices == 3 ? 900 : 620;
    const float fs = notice ? 28 : D.nchoices == 3 ? 24 : 26;
    /* a longer question on lines of its own, the panel taller for them */
    char qlines[8][512];
    const int nq = dash_wrap_lines(D.ask, fs, UI_FONT_BOLD, notice ? w - 60 : w - 40, qlines, notice ? 8 : 5);
    const float extra = (nq > 1 ? nq - 1 : 0) * (fs + 8);
    const float h = 230 + extra, x = (W - w) / 2, y = (H - h) / 2;
    ui_glow(W / 2, H / 2, w * 0.8f, ui_alpha(UI_GREEN, 0.18f));
    ui_round(x, y, w, h, 18, (UiColor){0x0A, 0x1C, 0x06, 0xF4});
    ui_round_outline(x, y, w, h, 18, notice ? 3 : 2, UI_GREEN);
    for (int i = 0; i < nq; i++) {
        ui_text_fit(W / 2, y + 50 + i * (fs + 8), qlines[i], fs, UI_FONT_BOLD, UI_WHITE, UI_ALIGN_CENTER, w - 40);
    }
    /* the selection: No for a yes/no question (the safe one), else the first */
    static int sel = -1;
    static const char *sel_for;
    if (sel_for != D.ask) {
        sel_for = D.ask;     /* a new question (one closed elsewhere left its selection) */
        sel = -1;
    }
    const int n = D.nchoices ? D.nchoices : 2;
    const char *opts[3] = {T(S_YES), T(S_NO), NULL};
    for (int i = 0; D.nchoices && i < n; i++) {
        opts[i] = D.choices[i];
    }
    if (sel < 0) {
        sel = D.nchoices ? 0 : 1;
    }
    const float bw = n == 2 ? 220 : 260, gap = n == 3 ? 24 : 40, bh = 56;
    const float x0 = x + (w - (n * bw + (n - 1) * gap)) / 2;
    for (int i = 0; i < n; i++) {
        const float bx = x0 + i * (bw + gap), by = y + 130 + extra;
        const bool over = D.in.mx >= bx && D.in.mx < bx + bw && D.in.my >= by && D.in.my < by + bh;
        if (over && D.in.moved) {
            sel = i;
        }
        const bool s = i == sel;
        ui_round(bx, by, bw, bh, 28, s ? (UiColor){0x3C, 0x9A, 0x12, 0xFF} : (UiColor){0x14, 0x3A, 0x08, 0xFF});
        ui_round_outline(bx, by, bw, bh, 28, 2, s ? UI_GREEN_HI : UI_GREEN_DIM);
        ui_text_fit(bx + bw / 2, by + 14, opts[i], n == 3 ? 22 : 28, UI_FONT_BOLD, UI_WHITE, UI_ALIGN_CENTER,
                    bw - 16);
        if (over && D.in.click) {
            sel = i;
            D.in.ok = true;
        }
    }
    if (D.in.left) {
        sel = (sel + n - 1) % n;
    } else if (D.in.right) {
        sel = (sel + 1) % n;
    }
    if (D.in.ok || D.in.back) {
        const int chosen = D.in.ok ? sel : -1;
        void (*yes_cb)(Dash *) = D.nchoices ? NULL : D.on_yes;
        void (*choice_cb)(Dash *, int) = D.nchoices ? D.on_choice : NULL;
        D.ask = NULL;
        D.nchoices = 0;
        sel = -1;
        if (yes_cb && chosen == 0) {
            yes_cb(&D);
        } else if (choice_cb) {
            choice_cb(&D, chosen);
        }
    }
}

/* ------------------------------------------------------------ updates */

static void update_chosen(Dash *d, int choice)
{
    if (choice == 0) {
        if (upd_can_install()) {
            upd_install_start();
        } else {
            SDL_OpenURL(upd_page());    /* a copy that can't replace itself: the release's page */
        }
    } else if (choice == 2) {
        cfg_set_bool(&d->global, "update.check", false);
        cfg_save(&d->global);
        dash_toast(T(S_UPDATE_TURNED_OFF));
    }
}

/* A newer release (update.c): asked about once, on the main screen; then
 * its install's progress, and the new version started in this one's place. */
static void update_poll(void)
{
    static bool failed;
    char msg[256];
    switch (upd_state()) {
    case UPD_AVAILABLE:
        if (!g_upd_asked && !D.ask && dash_top() == SCR_MAIN) {
            update_ask();
        }
        break;
    case UPD_INSTALLING:
        snprintf(msg, sizeof(msg), T(S_UPDATING), upd_version());
        snprintf(D.toast, sizeof(D.toast), "%s", msg);
        D.toast_until = ui_time() + 0.5;
        D.toast_row.on = false;
        break;
    case UPD_INSTALLED:
        if (upd_relaunch()) {
            D.quit = true;
            break;
        }
        /* fall through: started by hand, from the page */
    case UPD_FAILED:
        if (!failed) {
            failed = true;
            dash_toast(T(S_UPDATE_FAILED));
            SDL_OpenURL(upd_page());
        }
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------ the loop */

/* what the library scans: the game folders, and the game files added one by one */
static void folders(const char ***out, int *n)
{
    static const char *v[48];
    *n = cfg_all(&D.global, "gamedir", v, 16);
    *n += cfg_all(&D.global, "gamefile", v + *n, 32);
    *out = v;
}

void dash_rescan(void)
{
    const char **fv;
    int fn;
    folders(&fv, &fn);
    lib_scan(fv, fn);
}

/* A game started on its own that quit to the dashboard started this one
 * (win_main.c quit_to_dash) and waits for its first picture before it
 * goes, so the desktop doesn't show between the two: told once (#404). */
static double g_told_at = -1;   /* when ready_signal told the game waiting (-1: not yet) */

/* a game started on its own waits for this one (ready_signal) */
static bool game_waits(void)
{
#ifdef _WIN32
    const char *v = getenv("XBASED_READY");
#else
    const char *v = getenv("XBASED_READY_FD");
#endif
    return v && v[0];
}

static void ready_signal(void)
{
    static bool told;
    if (told) {
        return;
    }
    told = true;
    g_told_at = ui_time();
#ifdef _WIN32
    const char *rv = getenv("XBASED_READY");
    if (rv && rv[0]) {
        HANDLE ev = OpenEventA(EVENT_MODIFY_STATE, FALSE, rv);
        if (ev) {
            SetEvent(ev);
            CloseHandle(ev);
        }
    }
    SetEnvironmentVariableA("XBASED_READY", NULL);  /* the games this one starts: none */
#else
    const char *rf = getenv("XBASED_READY_FD");
    if (rf && rf[0]) {
        const int fd = atoi(rf);
        if (fd > 2) {
            (void)!write(fd, "1", 1);
            close(fd);
        }
    }
    unsetenv("XBASED_READY_FD");
#endif
}

#ifdef XBASED_UWP
void gv_link_poll(void);     /* win_main.c: a Game Vault link's game */
static void app_type_ok(Dash *d, int choice)
{
    (void)choice;   /* OK or Back: either closes the app */
    d->quit = true;
}

/* Dev Home's App type gives the app 1 GB of memory instead of a Game's 5:
 * games crawl and crash there (#734). Said before anything else, in the
 * user's language, and the app closes on its OK to be started as a Game. */
static void app_type_check(void)
{
    const unsigned long long lim = uwp_mem_limit();
    if (lim && lim < (2048ull << 20)) {
        const char *ok[1] = {T(S_ACCEPT)};
        dash_choose(T(S_XBOX_APP_TYPE), ok, 1, app_type_ok);
    }
}
#endif

int dash_run(SDL_Window *win, const char *exe)
{
    memset(&D, 0, sizeof(D));
#ifdef XBASED_UWP
    g_pad_first = true;
#endif
    g_win = win;
    ptr_install(win);   /* xbased's pointer (pointer.h) */
#ifdef XBASED_UWP
    ptr_hide(win);      /* it shows when the mouse moves (poll_input) */
#else
    SDL_HideCursor();   /* it shows when the mouse moves (poll_input) */
#endif
    g_cursor_at = 0;
    snprintf(D.exe, sizeof(D.exe), "%s", exe);
    char p[1200];
    snprintf(p, sizeof(p), "%s", cfg_global_path());
    cfg_load(&D.global, p);
    const bool up = cfg_migrate(&D.global), sh = cfg_shaders_migrate(&D.global);
    if (up || sh) {
        cfg_save(&D.global);
    }
    if (cfg_get(&D.global, "uncap")) {
        /* the frame rate is each game's now (Mods & patches): no global one left unseen */
        cfg_unset(&D.global, "uncap");
        cfg_save(&D.global);
    }
    i18n_set(cfg_get(&D.global, "ui.lang"));
    {
        /* the games' own settings out of the games folder (#641) */
        const int moved = cfg_game_settings_move();
        if (moved) {
            nc_log("xbased-dash", "%d game settings files moved from games/ to settings/", moved);
        }
    }
    cc_sync(&D.global);     /* the EEPROM changed by hand or by a title meanwhile */
    dash_soundtracks_sync();    /* songs added to the soundtracks' folder meanwhile */
    upd_cleanup();
    sc_repair();        /* the games' desktop shortcuts made before, never xbased's own (#600) */
    if (cfg_bool(&D.global, "update.check", true)) {
        upd_check_start(XBASED_VERSION);
    }
    char fonts[1200];
    snprintf(fonts, sizeof(fonts), "%sfonts/", cfg_exe_dir());
    if (!ui_init(win, fonts)) {
        return 1;
    }
    /* the gamepads drive the dashboard with its window behind another (no
     * clicking it first after a game, a launcher or the desktop took the
     * focus); while a game runs their events are only drained (the loop
     * below), the game's process reads them */
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    snd_init();
    const char **fv;
    int fn;
    folders(&fv, &fn);
    lib_scan(fv, fn);
#ifdef XBASED_UWP
    uwp_session_start();
    app_type_check();
#endif
    if (cfg_bool(&D.global, "covers", true) && fn) {
        /* box art for games without, once the scan is done (lib_poll) */
    }
    bool was_scanning = true;
    bool was_child = false;
    double pads_at = 0;
    /* a game run without the dashboard, or the image changed meanwhile;
     * when a game started on its own quit to this one, once it's told and
     * gone (it has the unit's files open till then) */
    bool mu_sync_due = game_waits();
    if (!mu_sync_due) {
        dash_mu_sync();
    }
    while (!D.quit) {
#ifdef XBASED_UWP
        gv_link_poll();     /* Game Vault brought this app back with a game */
#endif
        /* the disc in a drive (#606): looked for while no game has the drive */
        dash_disc_poll(child_running() || g_go.on || g_game_elsewhere);
        lib_set_busy(child_running());  /* the scan goes on while a game plays, gently */
        if (child_running()) {
            was_child = true;
            SDL_Event e;
            while (SDL_PollEvent(&e)) {
                if (e.type == SDL_EVENT_QUIT) {
                    D.quit = true;
                } else if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST && g_hide_at > 0) {
                    /* the game's window in front: this one behind it a moment
                     * more, until the screen has it (gone at once, the desktop
                     * showed for a picture before the game's) */
                    const double soon = ui_time() + 0.3;
                    g_hide_at = soon < g_hide_at ? soon : g_hide_at;
                }
            }
            if (g_hide_at > 0 && ui_time() >= g_hide_at) {
                SDL_HideWindow(g_win);
                g_hide_at = 0;
            }
            xs_raise_taken();   /* (asked meanwhile: it comes back with its game's end) */
            g_game_elsewhere = false;
            wait_child();
            SDL_Delay(50);
            continue;
        }
#ifndef XBASED_UWP
        static double session_at;
        if (ui_time() >= session_at) {
            /* a few times a second: a game of this folder started on its
             * own (win_session.h) */
            session_at = ui_time() + 0.25;
            const bool elsewhere = xs_game_running();
            if (elsewhere != g_game_elsewhere) {
                nc_log("xbased-dash", elsewhere ? "a game started on its own runs: the gamepads the game's alone"
                                                : "the game started on its own is over");
                g_game_elsewhere = elsewhere;
                if (!elsewhere) {
                    dash_mu_sync();     /* what it saved on the unit, out to its image */
                    come_back();        /* its settings, its EEPROM */
                }
            }
        }
#endif
        if (was_child || ui_time() >= pads_at) {
            pads_sync();        /* (a game ended, or once a second) */
            was_child = false;
            pads_at = ui_time() + 1.0;
        }
        poll_input();
        if (!g_game_elsewhere) {
            auto_poll();        /* (the scripted commands meanwhile are the game's, come_back) */
        }
        dash_take_folder();
        lib_poll();
        update_poll();
        /* a scan done: box art for the games without (those found since too) */
        const bool scanning = lib_scanning();
#ifdef XBASED_UWP
        uwp_session_poll(scanning);
        if (was_scanning && !scanning) {
            dash_browse_warm();     /* the drives looked at once the library is read: the broker takes one call at a time */
            char xp[1400];
            xbox_dashboard_path(xp, sizeof(xp));
            char *xd = SDL_strdup(xp);
            SDL_Thread *lt = xd ? SDL_CreateThread(look_behind, "dash.look", xd) : NULL;
            if (lt) {
                SDL_DetachThread(lt);
            } else {
                SDL_free(xd);
            }
        }
#endif
        if (was_scanning && !scanning && cfg_bool(&D.global, "covers", true) && lib_count()) {
            lib_fetch_all_covers();
        }
        was_scanning = scanning;
        const In saved = D.in;
        const bool asked = D.ask != NULL;  /* a question asked this frame answers from the next */
        if (D.ask) {
            /* a question takes the input; the screen under it sees none */
            memset(&D.in, 0, sizeof(D.in));
            D.in.mx = D.in.my = -1;
            D.in.pad = saved.pad;
        }
        /* the sounds of what was pressed */
        if (!D.ask && dash_top() != SCR_REMAP && !pad_testing()) {
            if (saved.ok || saved.click) {
                snd_play(SND_SELECT);
            } else if (saved.back) {
                snd_play(D.sp ? SND_BACK : SND_ERROR);
            } else if (saved.lb || saved.rb) {
                snd_play(SND_TAB);
            } else if (saved.up || saved.down || saved.left || saved.right) {
                snd_play(SND_MOVE);
            }
        }
        snd_enable(cfg_bool(&D.global, "ui.sounds", true));
        if (g_go.on && g_go.t0 >= 0) {
            /* into the game: the screen's picture breaks; the game's window
             * comes up on the black it leaves */
            const float k = (float)((ui_time() - g_go.t0) / GO_OUT);
            ui_set_frame43(cfg_bool(&D.global, "ui.43", false));
            ui_begin();
            ui_fx_shatter(g_go.pic, k);
            auto_shot();
            ui_end();
            if (k >= 1) {
                g_go.on = false;
                go_spawn();
            }
            continue;
        }
        const bool go_pic = g_go.on;    /* the frame the launch was asked in, again: its picture */
        const bool go_back = g_go.back > 0 && ui_time() - g_go.back < GO_BACK;
        if (!go_back) {
            g_go.back = 0;
        }
        const int sp_before = D.sp;
        const enum Screen top_before = dash_top();
        ui_set_frame43(cfg_bool(&D.global, "ui.43", false));
        ui_begin();
        if (go_pic || go_back) {
            g_go.pic = ui_layer_begin(g_go.pic);
        }
        ui_backdrop(cfg_bool(&D.global, "ui.anim", true) ? 1.0f : 0.0f);
        /* the screen's foreground in a layer: the transitions turn it in 3D */
        g_layer = ui_layer_begin(g_layer);
        lib_show_hidden(true);     /* the Games screen leaves hidden games out while it draws */
        g_clock_left = 0;
        switch (dash_top()) {
        case SCR_MAIN: scr_main(); break;
        case SCR_GAMES: scr_games(); break;
        case SCR_GAME: scr_game(); break;
        case SCR_GAME_SETTINGS: scr_game_settings(); break;
        case SCR_MODS: scr_mods(); break;
        case SCR_STATES: scr_states(); break;
        case SCR_SETTINGS: scr_settings(); break;
        case SCR_PADMAP: scr_padmap(); break;
        case SCR_REMAP: scr_remap(); break;
        case SCR_STICKS: scr_sticks(); break;
        case SCR_TRIGGERS: scr_triggers(); break;
        case SCR_MEMORY: scr_memory(); break;
        case SCR_MEMORY_TITLE: scr_memory_title(); break;
        case SCR_GAME_SAVES: scr_game_saves(); break;
        case SCR_ONLINE: scr_online(); break;
        case SCR_ABOUT: scr_about(); break;
        case SCR_BROWSE: scr_browse(); break;
        case SCR_FIND: scr_find(); break;
        case SCR_COVER: scr_cover(); break;
        case SCR_CALIB: scr_calib(); break;
        default: break;
        }
        soundtracks_notice();
        ui_layer_end();
        /* a screen pushed: the old one swings away to the left, the new one
         * in from the right (popped: the other way), in perspective */
        if (D.sp != sp_before || dash_top() != top_before) {
            UiTex *t = g_prev;
            g_prev = g_layer;
            g_layer = t;
            g_trans = 0;
            g_trans_dir = D.sp >= sp_before ? 1 : -1;
            if (dash_top() == SCR_REMAP || top_before == SCR_REMAP) {
                g_trans = 1;    /* the remap overlay: no swing */
            }
            /* the new screen this frame: drawn again next frame into its layer */
        }
        if (g_trans < 1) {
            const float k = ease(g_trans), a = 1.2f * g_trans_dir;
            ui_layer_draw3d(g_prev, -a * k, 0.35f * k, 1 - k);
            ui_layer_draw3d(g_layer, a * (1 - k), 0.35f * (1 - k), k);
            g_trans += 1.0f / (60 * 0.38f);
        } else {
            ui_layer_draw3d(g_layer, 0, 0, 1);
        }
        if (D.ask) {
            if (asked) {
                D.in = saved;
            } else {
                memset(&D.in, 0, sizeof(D.in));
                D.in.mx = D.in.my = -1;
                D.in.pad = saved.pad;
            }
            draw_ask();
        }
        if (scanning && dash_top() != SCR_REMAP) {
            draw_scan_badge();
        }
        if (dash_toast_on()) {
            draw_toast();
        }
        if (go_pic || go_back) {
            ui_layer_end();
            if (go_pic) {
                ui_layer_draw3d(g_go.pic, 0, 0, 1);
                g_go.t0 = ui_time();
            } else {
                ui_fx_flash_in(g_go.pic, (float)((ui_time() - g_go.back) / GO_BACK), UI_BLACK);
            }
        }
        auto_shot();
        ui_end();
        ready_signal();
        if (mu_sync_due && ui_time() - g_told_at > 2.0 && !child_running()) {
            mu_sync_due = false;
            dash_mu_sync();
        }
        D.anim += 1.0f / 60;
        /* xbased.ini changed by hand while xbased runs (a folder added in a
         * text editor): read again, or leaving would write the old one over it.
         * Not on the Xbox: its USB drive's file took 0.22 s to look at there,
         * the menu stalled each second, and nothing edits it there meanwhile. */
#ifndef XBASED_UWP
        static double ini_checked;
        if (ui_time() - ini_checked > 1.0) {
            ini_checked = ui_time();
            if (cfg_changed_outside(&D.global)) {
                cfg_load(&D.global, D.global.path);
                cfg_migrate(&D.global);
                i18n_set(cfg_get(&D.global, "ui.lang"));
            }
        }
#endif
                /* the folders changed (one added, removed or swapped for another): scan again */
        static unsigned last_sig;
        folders(&fv, &fn);
        unsigned sig = 2166136261u;
        for (int i = 0; i < fn; i++) {
            for (const char *s = fv[i]; *s; s++) {
                sig = (sig ^ (unsigned char)*s) * 16777619u;
            }
            sig = (sig ^ 0xFF) * 16777619u;
        }
        if (last_sig && sig != last_sig) {
            lib_scan(fv, fn);
        }
        last_sig = sig;
#ifndef XBASED_UWP
        /* an ask to come to the front (win_session.h), a few times a second:
         * last, so a dashboard quitting leaves it to the one that asked,
         * which takes its place */
        static double raise_at;
        if (!D.quit && ui_time() >= raise_at) {
            raise_at = ui_time() + 0.25;
            if (xs_raise_taken()) {
                nc_log("xbased-dash", "asked to come to the front");
                SDL_ShowWindow(g_win);
                if (SDL_GetWindowFlags(g_win) & SDL_WINDOW_MINIMIZED) {
                    SDL_RestoreWindow(g_win);
                }
                SDL_SetHint(SDL_HINT_FORCE_RAISEWINDOW, "1");
                SDL_RaiseWindow(g_win);
                SDL_SetHint(SDL_HINT_FORCE_RAISEWINDOW, "0");
            }
        }
#endif
    }
    dash_save_cfg();
#ifndef XBASED_UWP
    xs_dash_drop();     /* (the settings written: another opened now the dashboard at once) */
#endif
#ifdef XBASED_UWP
    dash_save_wait();
#endif
    dash_disc_shutdown();
    lib_shutdown();
    snd_shutdown();
    pad_forget();
    ui_shutdown();
    return 0;
}

/* ------------------------------------------------------------ the in-game menu */

UiTex *load_bmp(const char *path);
UiTex *load_thumb(const char *dir, int slot);
void states_forget(void);

static int g_ig_result, g_ig_slot;
static bool g_ig_saving;            /* the slots screen: saving (else loading) */
static bool g_ig_thumbs_stale;   /* the slots' pictures to read again */
static bool g_ig_done;

static void ig_close_yes(Dash *d)
{
    (void)d;
    g_ig_result = DASH_INGAME_CLOSE;
    g_ig_done = true;
}

static void scr_ingame(void)
{
    const float W = ui_w(), H = ui_h();
    draw_header(D.cur->g.title, NULL);
    /* the last option: back to the dashboard, or xbased closed (Interface >
     * Quit from a game: a launcher like LaunchBox started the game, #502),
     * or the two (#587) */
    const char *qm = cfg_get(&D.global, "ui.quit");
    const bool close = qm && !strcmp(qm, "exit"), both = qm && !strcmp(qm, "both");
    List l;
    const float lw = 520;
    /* its rows in sight, the quit ones among them */
    const bool card = xd_is_arcade(&D.cur->g) && nc_card_present();
    /* Test and Service together once the game is in its test mode (its
     * input tests end that way only) */
    const bool cab2 = xd_is_arcade(&D.cur->g) && (nc_chihiro_test_run() || nc_jvs_test_pressed());
    const float rh =
        fminf(56, floorf((H - 236) / ((both ? 8 : 7) + (xd_is_arcade(&D.cur->g) ? 2 : 0) + card + cab2)));
    list_begin(&l, (W - lw) / 2, 140, lw, H - 236, rh);
    if (list_row(&l, T(S_RESUME), NULL, NULL)) {
        g_ig_result = DASH_INGAME_RESUME;
        g_ig_done = true;
    }
    if (xd_is_arcade(&D.cur->g)) {
        /* the cabinet's own buttons: the operator's menu, a service credit */
        if (list_row(&l, T(S_ARC_TEST), NULL, NULL)) {
            g_ig_result = DASH_INGAME_TEST;
            g_ig_done = true;
        }
        if (list_row(&l, T(S_ARC_SERVICE), NULL, NULL)) {
            g_ig_result = DASH_INGAME_SERVICE;
            g_ig_done = true;
        }
        if (cab2 && list_row(&l, T(S_ARC_BOTH), NULL, NULL)) {
            g_ig_result = DASH_INGAME_TEST_SERVICE;
            g_ig_done = true;
        }
        /* a game with a card reader (it talked to one): player 1's card */
        if (card && list_row(&l, T(nc_card_inside() ? S_ARC_CARD_OUT : S_ARC_CARD_IN), NULL, NULL)) {
            g_ig_result = DASH_INGAME_CARD;
            g_ig_done = true;
        }
    }
    if (list_row(&l, T(S_SAVE_STATE), NULL, NULL)) {
        g_ig_saving = true;
        D.sel[SCR_INGAME_SLOTS] = 0;
        states_forget();
        g_ig_thumbs_stale = true;
        dash_push(SCR_INGAME_SLOTS);
    }
    if (list_row(&l, T(S_LOAD_STATE), NULL, NULL)) {
        g_ig_saving = false;
        D.sel[SCR_INGAME_SLOTS] = 0;
        states_forget();
        g_ig_thumbs_stale = true;
        dash_push(SCR_INGAME_SLOTS);
    }
    if (list_row(&l, T(S_GAME_SETTINGS), NULL, NULL)) {
        D.editing_game = true;
        D.sel[SCR_GAME_SETTINGS] = 0;
        D.tab = 0;
        dash_push(SCR_GAME_SETTINGS);
    }
    if (list_row(&l, T(S_RESTART), NULL, NULL)) {
        g_ig_result = DASH_INGAME_RESTART;
        g_ig_done = true;
    }
    if (!close && list_row(&l, T(S_QUIT_GAME), NULL, NULL)) {
        g_ig_result = DASH_INGAME_QUIT;
        g_ig_done = true;
    }
    if ((close || both) && list_row(&l, T(S_QUIT_XBASED), NULL, NULL)) {
        if (cfg_bool(&D.global, "ui.quitask", true)) {
            dash_ask(T(S_CONFIRM_EXIT), ig_close_yes);  /* No picked first: a stray press */
        } else {
            ig_close_yes(&D);
        }
    }
    list_end(&l);
    if (D.in.back || D.in.start) {
        g_ig_result = DASH_INGAME_RESUME;
        g_ig_done = true;
    }
    draw_hints(T(S_SELECT), T(S_RESUME), NULL, NULL);
}

static UiTex *g_ig_thumb[11];

static void scr_ingame_slots(void)
{
    const float W = ui_w(), H = ui_h();
    draw_header(g_ig_saving ? T(S_SAVE_STATE) : T(S_LOAD_STATE), D.cur->g.title);
    char dir[1100];
    states_dir(D.cur, dir, sizeof(dir));
    if (g_ig_thumbs_stale) {    /* the pictures read again each time the list opens */
        g_ig_thumbs_stale = false;
        for (int i = 0; i < 11; i++) {
            if (g_ig_thumb[i]) {
                ui_texture_free(g_ig_thumb[i]);
                g_ig_thumb[i] = NULL;
            }
            g_ig_thumb[i] = load_thumb(dir, i);
        }
    }
    List l;
    int sel = 0;
    list_begin(&l, 74, 150, W * 0.5f - 74, H - 244, 64);
    for (int s = 1; s <= 10; s++) {
        char p[1200], label[64], when[64] = "";
        snprintf(p, sizeof(p), "%s/slot%d.hxs", dir, s);
        SDL_PathInfo pi;
        const bool has = SDL_GetPathInfo(p, &pi);
        if (has) {
            SDL_DateTime dt;
            SDL_TimeToDateTime(pi.modify_time, &dt, true);
            snprintf(when, sizeof(when), "%04d-%02d-%02d %s", dt.year, dt.month, dt.day, dash_hm(dt.hour, dt.minute));
        }
        snprintf(label, sizeof(label), "%s %d", T(S_SLOT), s);
        if (list_row_icon(&l, g_ig_thumb[s], label, has ? when : T(S_EMPTY), NULL, NULL) && (has || g_ig_saving)) {
            g_ig_result = g_ig_saving ? DASH_INGAME_SAVE : DASH_INGAME_LOAD;
            g_ig_slot = s;
            g_ig_done = true;
        }
        if (list_selected(&l)) {
            sel = s;
        }
    }
    list_end(&l);
    /* the selected slot's picture, large (outside the list's clip) */
    if (sel) {
        const float px = W * 0.5f + 30, pw = W * 0.5f - 104, ph = pw * 3 / 4;
        ui_round(px - 8, 142, pw + 16, ph + 16, 12, UI_PANEL);
        if (g_ig_thumb[sel]) {
            ui_image(g_ig_thumb[sel], px, 150, pw, ph, 1);
        }
    }
    if (D.in.back) {
        dash_pop();
    }
    draw_hints(g_ig_saving ? T(S_SAVE_STATE) : T(S_LOAD_STATE), T(S_BACK), NULL, NULL);
}

static char g_ig_notice[256];

void dash_ingame_notice(const char *msg)
{
    snprintf(g_ig_notice, sizeof(g_ig_notice), "%s", msg ? msg : "");
}

uint32_t dash_seen_title(void)
{
    return D.cur && (g_game_running || D.editing_game) ? D.cur->g.title_id : 0;
}

int dash_ingame(SDL_Window *win, const char *key, const char *title, const char *frame_bmp, int *slot,
                void (*live)(const struct Config *global, const struct Config *game))
{
    memset(&D, 0, sizeof(D));
#ifdef XBASED_UWP
    g_pad_first = true;
#endif
    g_game_running = true;
    g_win = win;
    ptr_install(win);   /* xbased's pointer (pointer.h) */
#ifdef XBASED_UWP
    ptr_hide(win);      /* it shows when the mouse moves (poll_input) */
#else
    SDL_HideCursor();   /* it shows when the mouse moves (poll_input) */
#endif
    g_cursor_at = 0;
    char p[1200];
    snprintf(p, sizeof(p), "%s", cfg_global_path());
    cfg_load(&D.global, p);
    const bool up = cfg_migrate(&D.global), sh = cfg_shaders_migrate(&D.global);
    if (up || sh) {
        cfg_save(&D.global);
    }
    i18n_set(cfg_get(&D.global, "ui.lang"));
    static LibGame game;
    memset(&game, 0, sizeof(game));
    snprintf(game.g.key, sizeof(game.g.key), "%s", key);
    game.g.title_id = (uint32_t)strtoul(key, NULL, 16);    /* ("%08X.%u") */
    xd_clean_name(title, game.g.title, sizeof(game.g.title));
    D.cur = &game;
    game_cfg_path(&game, p, sizeof(p));
    cfg_load(&D.game, p);
    cfg_migrate(&D.game);
    if (cfg_shaders_migrate(&D.game)) {
        cfg_save(&D.game);
    }
    D.stack[0] = SCR_INGAME;
    D.sel[SCR_INGAME] = 0;  /* on Resume each time, as a console's: no Quit by habit */
    im_resolve(&g_ig_map, &D.global, NULL);     /* its shortcut closes it too */
    g_auto_off = -1;
    /* the game's overlay (its presenter draws the menu over its picture),
     * or a renderer of this menu's own on the window */
    const bool ov = ui_is_overlay();
    if (!ov) {
        char fonts[1200];
        snprintf(fonts, sizeof(fonts), "%sfonts/", cfg_exe_dir());
        if (!ui_init(win, fonts)) {
            return DASH_INGAME_RESUME;
        }
    }
    snd_init();
    snd_enable(cfg_bool(&D.global, "ui.sounds", true));
    if (g_ig_notice[0]) {
        /* why the menu came up (win_main.c: a controller gone): until the
         * selection moves or a controller is connected again */
        dash_toast_row(g_ig_notice, "pad.dc");
        D.toast_until = ui_time() + 120;
        g_ig_notice[0] = 0;
    }
    UiTex *frame = ov ? NULL : load_bmp(frame_bmp);
    g_ig_done = false;
    g_ig_result = DASH_INGAME_RESUME;
    snd_play(SND_TAB);
    /* over the overlay: the game's picture blurs and the menu fades in (a
     * fifth of a second), and the other way out, back to the game */
    const double t_open = ui_time();
    double t_close = 0;
    for (;;) {
        if ((g_ig_done || D.quit) && !t_close) {
            const bool away = D.quit || g_ig_result == DASH_INGAME_QUIT || g_ig_result == DASH_INGAME_CLOSE ||
                              g_ig_result == DASH_INGAME_RESTART;
            if (!ov || away) {
                break;  /* the game breaks away itself (win_main.c) */
            }
            t_close = ui_time();
        }
        float k = (float)((ui_time() - t_open) / 0.2);
        if (t_close) {
            k = 1.0f - (float)((ui_time() - t_close) / 0.16);
            if (k <= 0) {
                break;
            }
        }
        k = k < 0 ? 0 : k > 1 ? 1 : k;
        const float ek = ease(k);
        poll_input();
        auto_poll();
        if (D.in.menu && dash_top() != SCR_REMAP && !t_close) {
            /* its own shortcut again (Guide, F1): closed as Resume does (#404); not
             * while a shortcut or a button is being set */
            dash_save_cfg();
            g_ig_result = DASH_INGAME_RESUME;
            g_ig_done = true;
            memset(&D.in, 0, sizeof(D.in));
            D.in.mx = D.in.my = -1;
        }
        if (t_close) {
            memset(&D.in, 0, sizeof(D.in));     /* closing: nothing more chosen */
            D.in.mx = D.in.my = -1;
        }
        const In saved = D.in;
        const bool asked = D.ask != NULL;  /* a question asked this frame answers from the next */
        if (D.ask) {
            memset(&D.in, 0, sizeof(D.in));
            D.in.mx = D.in.my = -1;
            D.in.pad = saved.pad;
        }
        if (!D.ask && dash_top() != SCR_REMAP && !pad_testing()) {
            if (saved.ok || saved.click) {
                snd_play(SND_SELECT);
            } else if (saved.back) {
                snd_play(SND_BACK);
            } else if (saved.up || saved.down || saved.left || saved.right) {
                snd_play(SND_MOVE);
            }
        }
        ui_set_frame43(cfg_bool(&D.global, "ui.43", false));
        ui_begin();
        /* the paused game under a green veil: blurred, over the overlay */
        if (ov) {
            ui_cover(true);
            ui_fill(ui_scene(false), UI_WHITE);
            ui_fill(ui_scene(true), ui_alpha(UI_WHITE, ek));
            ui_set_alpha(ek);
        } else if (frame) {
            ui_fill(frame, UI_WHITE);
        }
        ui_fill_grad((UiColor){0, 12, 0, ov ? 150 : 200}, (UiColor){0, 24, 0, ov ? 190 : 225});
        ui_glow(ui_w() / 2, ui_h() / 2, ui_h() * 0.8f, ui_alpha(UI_GREEN, 0.10f));
        switch (dash_top()) {
        case SCR_INGAME: scr_ingame(); break;
        case SCR_INGAME_SLOTS: scr_ingame_slots(); break;
        case SCR_GAME_SETTINGS: scr_game_settings(); break;
        case SCR_PADMAP: scr_padmap(); break;
        case SCR_REMAP: scr_remap(); break;
        case SCR_STICKS: scr_sticks(); break;
        case SCR_TRIGGERS: scr_triggers(); break;
        case SCR_SETTINGS: scr_settings(); break;
        case SCR_CALIB: scr_calib(); break;
        default: dash_pop(); break;
        }
        if (D.ask) {
            if (asked) {
                D.in = saved;
            } else {
                memset(&D.in, 0, sizeof(D.in));
                D.in.mx = D.in.my = -1;
                D.in.pad = saved.pad;
            }
            draw_ask();
        }
        if (dash_toast_on()) {
            draw_toast();   /* a setting's warning in a game's menu too (its help made way for it, unseen) */
        }
        ui_set_alpha(1);
        if (live) {
            live(&D.global, &D.game);   /* the picture's shape and filters under the menu, as chosen */
        }
        auto_shot();
        ui_end();
        D.anim += 1.0f / 60;
    }
    dash_save_cfg();
    for (int i = 0; i < 11; i++) {
        if (g_ig_thumb[i]) {
            ui_texture_free(g_ig_thumb[i]);
            g_ig_thumb[i] = NULL;
        }
    }
    ui_texture_free(frame);
    states_forget();
    snd_shutdown();
    pad_forget();
    if (!ov) {
        ui_shutdown();
    }
    *slot = g_ig_slot;
    return D.quit ? DASH_INGAME_EXIT : g_ig_result;
}
