/*
 * xbased front end — controller mapping (input_map.h).
 */
#include "native/app/ui/input_map.h"
#ifdef __APPLE__
#include "native/app/mac/og_pad.h"
#endif
#include "native/arcade/profiles.h"
#include "native/core/nc.h"
#include "native/dev/usb.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const k_name[IM_INPUTS] = {"a", "b", "x", "y", "black", "white", "lt", "rt", "start", "back",
                                              "ls", "rs", "up", "down", "left", "right", "lup", "ldown", "lleft",
                                              "lright", "rup", "rdown", "rleft", "rright", "press"};
static const char *const k_label[IM_INPUTS] = {
    "A", "B", "X", "Y", "Black", "White", "Left trigger", "Right trigger", "Start", "Back", "Left stick (click)",
    "Right stick (click)", "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Left stick up", "Left stick down",
    "Left stick left", "Left stick right", "Right stick up", "Right stick down", "Right stick left",
    "Right stick right", "Pressure modifier"};
/* the keyboard's defaults (player 1): the sticks under the left hand (WASD,
 * TFGH), the face buttons where they are on the controller under the right one
 * (IJKL) and the triggers above them, all of them at hand at once (#893) */
static const SDL_Keycode k_kb_def[IM_INPUTS] = {
    SDLK_K, SDLK_L, SDLK_J, SDLK_I, SDLK_E, SDLK_Q, SDLK_U, SDLK_O, SDLK_RETURN, SDLK_BACKSPACE, SDLK_LSHIFT, SDLK_SPACE,
    SDLK_UP, SDLK_DOWN, SDLK_LEFT, SDLK_RIGHT, SDLK_W, SDLK_S, SDLK_A, SDLK_D, SDLK_T, SDLK_G, SDLK_F, SDLK_H,
    SDLK_UNKNOWN};
/* and until 1.4.7 (im_keys_migrate) */
static const SDL_Keycode k_kb_147[IM_INPUTS] = {
    SDLK_SPACE, SDLK_LSHIFT, SDLK_Q, SDLK_E, SDLK_C, SDLK_Z, SDLK_1, SDLK_3, SDLK_RETURN, SDLK_BACKSPACE, SDLK_F, SDLK_H,
    SDLK_UP, SDLK_DOWN, SDLK_LEFT, SDLK_RIGHT, SDLK_W, SDLK_S, SDLK_A, SDLK_D, SDLK_I, SDLK_K, SDLK_J, SDLK_L,
    SDLK_UNKNOWN};
/* the gamepad's: 1 + button, 1000 + axis * 2 + negative */
#define B(x) (1 + (x))
#define AX(a, neg) (1000 + (a) * 2 + (neg))
static const int k_pad_def[IM_INPUTS] = {
    B(SDL_GAMEPAD_BUTTON_SOUTH), B(SDL_GAMEPAD_BUTTON_EAST), B(SDL_GAMEPAD_BUTTON_WEST), B(SDL_GAMEPAD_BUTTON_NORTH),
    B(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER), B(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER), AX(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 0),
    AX(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 0), B(SDL_GAMEPAD_BUTTON_START), B(SDL_GAMEPAD_BUTTON_BACK),
    B(SDL_GAMEPAD_BUTTON_LEFT_STICK), B(SDL_GAMEPAD_BUTTON_RIGHT_STICK), B(SDL_GAMEPAD_BUTTON_DPAD_UP),
    B(SDL_GAMEPAD_BUTTON_DPAD_DOWN), B(SDL_GAMEPAD_BUTTON_DPAD_LEFT), B(SDL_GAMEPAD_BUTTON_DPAD_RIGHT),
    AX(SDL_GAMEPAD_AXIS_LEFTY, 1), AX(SDL_GAMEPAD_AXIS_LEFTY, 0), AX(SDL_GAMEPAD_AXIS_LEFTX, 1),
    AX(SDL_GAMEPAD_AXIS_LEFTX, 0), AX(SDL_GAMEPAD_AXIS_RIGHTY, 1), AX(SDL_GAMEPAD_AXIS_RIGHTY, 0),
    AX(SDL_GAMEPAD_AXIS_RIGHTX, 1), AX(SDL_GAMEPAD_AXIS_RIGHTX, 0), 0};
static const char *const k_hk_name[IM_HOTKEYS] = {"menu", "save", "load", "turbo",   "turbotoggle", "pause",
                                                  "shot", "full", "fps",  "arctest", "arcservice"};
/* (the frame rate's and the cabinet's none until set: keys of their own
 * taken from no one) */
static const SDL_Keycode k_hk_def[IM_HOTKEYS] = {SDLK_F1, SDLK_F5, SDLK_F8,      SDLK_TAB,     SDLK_F3,     SDLK_F2,
                                                 SDLK_F12, SDLK_F11, SDLK_UNKNOWN, SDLK_UNKNOWN, SDLK_UNKNOWN};
static const enum UiStr k_hk_label[IM_HOTKEYS] = {S_HK_MENU,  S_HK_SAVE, S_HK_LOAD, S_HK_TURBO,   S_HK_TURBO_TOGGLE, S_HK_PAUSE,
                                                  S_HK_SHOT,  S_HK_FULL, S_HK_FPS,  S_HK_ARC_TEST, S_HK_ARC_SERVICE};

const char *im_input_label(int i)
{
    /* the face buttons and Start/Back as the controller prints them; the rest in the interface's language */
    static char buf[96];
    static const enum UiStr k_dir[4] = {S_DIR_UP, S_DIR_DOWN, S_DIR_LEFT, S_DIR_RIGHT};
    switch (i) {
    case IM_BLACK: return T(S_IN_BLACK);
    case IM_WHITE: return T(S_IN_WHITE);
    case IM_LT: return T(S_IN_LT);
    case IM_RT: return T(S_IN_RT);
    case IM_LS: return T(S_IN_LS);
    case IM_RS: return T(S_IN_RS);
    case IM_PRESS: return T(S_IN_PRESS);
    default: break;
    }
    if (i >= IM_DUP && i <= IM_DRIGHT) {
        snprintf(buf, sizeof(buf), "%s %s", T(S_IN_DPAD), T(k_dir[i - IM_DUP]));
        return buf;
    }
    if (i >= IM_LUP && i <= IM_LRIGHT) {
        snprintf(buf, sizeof(buf), "%s %s", T(S_IN_LSTICK), T(k_dir[i - IM_LUP]));
        return buf;
    }
    if (i >= IM_RUP && i <= IM_RRIGHT) {
        snprintf(buf, sizeof(buf), "%s %s", T(S_IN_RSTICK), T(k_dir[i - IM_RUP]));
        return buf;
    }
    return k_label[i];
}

enum UiStr im_hotkey_label(int h)
{
    return k_hk_label[h];
}

static const char *const k_mouse_name[6] = {NULL, "Mouse Left", "Mouse Middle", "Mouse Right", "Mouse X1",
                                             "Mouse X2"};

static const char *key_name(SDL_Keycode k)
{
    if (k & IM_KEY_MOUSE) {
        const unsigned b = k & 7u;
        return b >= 1 && b <= 5 ? k_mouse_name[b] : "Mouse";
    }
    return SDL_GetKeyName(k);
}

static SDL_Keycode key_from_name(const char *n)
{
    for (unsigned b = 1; b <= 5; b++) {
        if (!SDL_strcasecmp(n, k_mouse_name[b])) {
            return IM_KEY_MOUSE | b;
        }
    }
    return SDL_GetKeyFromName(n);
}

static void map_key(int player, int input, char *out, size_t n)
{
    snprintf(out, n, "map.p%d.%s", player + 1, k_name[input]);
}

/* a pad element ("b3", "a5+", "a1-") up to the next '|', 0 none */
static int parse_elem(const char *p)
{
    const char *bar = strchr(p, '|');
    if (p[0] == 'b') {
        return 1 + atoi(p + 1);
    }
    if (p[0] == 'a') {
        const char *minus = strchr(p, '-');
        return 1000 + atoi(p + 1) * 2 + (minus && (!bar || minus < bar));
    }
    return 0;
}

/* "<key name>|<pad element>|<second pad element>" -> its parts (the second:
 * the Duke's inputs alone, #760; a version before it reads up to it) */
static void parse_value2(const char *v, SDL_Keycode *key, int *pad, int *pad2)
{
    char kb[64];
    const char *bar = strchr(v, '|');
    snprintf(kb, sizeof(kb), "%.*s", bar ? (int)(bar - v) : (int)strlen(v), v);
    *key = kb[0] ? key_from_name(kb) : SDLK_UNKNOWN;
    const char *p = bar ? bar + 1 : "";
    *pad = parse_elem(p);
    const char *bar2 = bar ? strchr(p, '|') : NULL;
    *pad2 = bar2 ? parse_elem(bar2 + 1) : 0;
}

static void parse_value(const char *v, SDL_Keycode *key, int *pad)
{
    int pad2;
    parse_value2(v, key, pad, &pad2);
}

static void elem_str(int pad, char *pe, size_t n)
{
    pe[0] = 0;
    if (pad >= 1000) {
        snprintf(pe, n, "a%d%c", (pad - 1000) / 2, (pad & 1) ? '-' : '+');
    } else if (pad > 0) {
        snprintf(pe, n, "b%d", pad - 1);
    }
}

static void value_str2(SDL_Keycode key, int pad, int pad2, char *v, size_t n)
{
    char pe[16], pe2[16];
    elem_str(pad, pe, sizeof(pe));
    elem_str(pad2, pe2, sizeof(pe2));
    snprintf(v, n, "%s|%s%s%s", key ? key_name(key) : "", pe, pad2 ? "|" : "", pe2);
}

static void value_str(SDL_Keycode key, int pad, char *v, size_t n)
{
    value_str2(key, pad, 0, v, n);
}

/* the Duke's input's, the defaults where absent */
static void parse2(const Config *c, int player, int input, SDL_Keycode *key, int *pad, int *pad2)
{
    char k[48];
    map_key(player, input, k, sizeof(k));
    const char *v = cfg_get(c, k);
    *key = player == 0 ? k_kb_def[input] : SDLK_UNKNOWN;
    *pad = k_pad_def[input];
    *pad2 = 0;
    if (v) {
        parse_value2(v, key, pad, pad2);
    }
}

static void store2(Config *c, int player, int input, SDL_Keycode key, int pad, int pad2)
{
    char k[48], v[96];
    map_key(player, input, k, sizeof(k));
    value_str2(key, pad, pad2 != pad ? pad2 : 0, v, sizeof(v));
    cfg_set(c, k, v);
}

/* a pad's input as its face says it: A, LB, RT, Left stick X+, D-pad up */
static void pad_name(int pad, char *out, size_t n)
{
    static const char *const buttons[] = {"A", "B", "X", "Y", "Back", "Guide", "Start", "LS", "RS", "LB", "RB",
                                          "D-pad up", "D-pad down", "D-pad left", "D-pad right"};
    static const char *const axes[] = {"Left stick X", "Left stick Y", "Right stick X", "Right stick Y", "LT", "RT"};
    if (!pad) {
        snprintf(out, n, "-");
    } else if (pad >= 1000) {
        const int a = (pad - 1000) / 2;
        const char *nm = a < 6 ? axes[a] : SDL_GetGamepadStringForAxis((SDL_GamepadAxis)a);
        snprintf(out, n, "%s%s", nm ? nm : "axis", a >= SDL_GAMEPAD_AXIS_LEFT_TRIGGER ? "" : (pad & 1) ? "-" : "+");
    } else {
        const int b = pad - 1;
        const char *nm = b < 15 ? buttons[b] : SDL_GetGamepadStringForButton((SDL_GamepadButton)b);
        snprintf(out, n, "%s", nm ? nm : "?");
    }
}

/* the pad's element and the second one: "A", "A, RB", "RB" (the first one cleared) */
static void pad_names(int p, int p2, char *out, size_t n)
{
    char a[48], b[48];
    pad_name(p, a, sizeof(a));
    if (!p2) {
        snprintf(out, n, "%s", a);
        return;
    }
    pad_name(p2, b, sizeof(b));
    if (p) {
        snprintf(out, n, "%s, %s", a, b);
    } else {
        snprintf(out, n, "%s", b);
    }
}

void im_binding_parts(const Config *c, int player, int input, char *key, size_t kn, char *pad, size_t pn)
{
    SDL_Keycode k;
    int p, p2;
    parse2(c, player, input, &k, &p, &p2);
    snprintf(key, kn, "%s", k ? key_name(k) : "-");
    pad_names(p, p2, pad, pn);
}

int im_binding_pad(const Config *c, int player, int input)
{
    SDL_Keycode k;
    int p, p2;
    parse2(c, player, input, &k, &p, &p2);
    return p ? p : p2;
}

void im_bind_key(Config *c, int player, int input, SDL_Keycode key)
{
    SDL_Keycode k;
    int p, p2;
    parse2(c, player, input, &k, &p, &p2);
    store2(c, player, input, key, p, p2);
}

/* the pad's element (second: the second one, #760; the other one kept) */
static void bind_elem(Config *c, int player, int input, int pe, bool second)
{
    SDL_Keycode k;
    int p, p2;
    parse2(c, player, input, &k, &p, &p2);
    if (second) {
        store2(c, player, input, k, p, pe);
    } else {
        store2(c, player, input, k, pe, p2);
    }
}

void im_bind_button(Config *c, int player, int input, int button)
{
    bind_elem(c, player, input, 1 + button, false);
}

void im_bind_axis(Config *c, int player, int input, int sa)
{
    const int a = (sa < 0 ? -sa : sa) - 1;
    bind_elem(c, player, input, 1000 + a * 2 + (sa < 0), false);
}

void im_bind_button2(Config *c, int player, int input, int button)
{
    bind_elem(c, player, input, 1 + button, true);
}

void im_bind_axis2(Config *c, int player, int input, int sa)
{
    const int a = (sa < 0 ? -sa : sa) - 1;
    bind_elem(c, player, input, 1000 + a * 2 + (sa < 0), true);
}

void im_unbind(Config *c, int player, int input)
{
    store2(c, player, input, SDLK_UNKNOWN, 0, 0);
}

/* ---- the buttons' modes (#543): "mode.p1.a=toggle|hold", with the mapping */

static const char *const k_mode_name[IM_MODE_COUNT] = {"normal", "toggle", "hold"};

static void mode_key(int player, int input, char *out, size_t n)
{
    snprintf(out, n, "mode.p%d.%s", player + 1, k_name[input]);
}

int im_mode(const Config *c, int player, int input)
{
    if (input < 0 || input >= IM_MODES) {
        return IM_MODE_NORMAL;
    }
    char k[48];
    mode_key(player, input, k, sizeof(k));
    const char *v = cfg_get(c, k);
    for (int i = 1; v && i < IM_MODE_COUNT; i++) {
        if (!strcmp(v, k_mode_name[i])) {
            return i;
        }
    }
    return IM_MODE_NORMAL;
}

void im_cycle_mode(Config *c, const Config *shown, int player, int input, int delta)
{
    if (input < 0 || input >= IM_MODES) {
        return;
    }
    const int m = (im_mode(shown, player, input) + (delta < 0 ? IM_MODE_COUNT - 1 : 1)) % IM_MODE_COUNT;
    char k[48];
    mode_key(player, input, k, sizeof(k));
    if (m == IM_MODE_NORMAL && c != shown) {
        cfg_set(c, k, k_mode_name[m]);  /* (a game's, over a global one that isn't) */
    } else if (m == IM_MODE_NORMAL) {
        cfg_unset(c, k);
    } else {
        cfg_set(c, k, k_mode_name[m]);
    }
}

bool im_keys_migrate(Config *c, const Config *base)
{
    bool any = false, own = false;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < IM_INPUTS; i++) {
            char k[48];
            map_key(0, i, k, sizeof(k));
            const char *v = cfg_get(c, k);
            SDL_Keycode key = k_kb_147[i];
            int pad = k_pad_def[i], pad2 = 0;
            if (v) {
                parse_value2(v, &key, &pad, &pad2);
            }
            if (!pass) {
                any |= v != NULL;
                own |= key != k_kb_147[i];
            } else if (own ? !v && key && !(base && cfg_get(base, k)) : v != NULL) {
                store2(c, 0, i, own ? key : k_kb_def[i], pad, pad2);
            }
        }
        if (!any) {
            break;
        }
    }
    return any;
}

void im_clear_map(Config *c, int player)
{
    for (int i = 0; i < IM_INPUTS; i++) {
        char k[48];
        map_key(player, i, k, sizeof(k));
        cfg_unset(c, k);
        if (i < IM_MODES) {
            mode_key(player, i, k, sizeof(k));
            cfg_unset(c, k);
        }
    }
}

/* ---- the steering wheel's inputs (#556) ------------------------------------------- */

/* the keyboard's, player 1's (A and D turn, W and S the pedals, Q and E the
 * gears: X and Y off them), and a gamepad's (its left stick turns, its
 * triggers the pedals, B and X its gears already) */
static const SDL_Keycode k_kb_wdef[IW_INPUTS] = {
    SDLK_A, SDLK_D, SDLK_W, SDLK_S, SDLK_SPACE, SDLK_LSHIFT, SDLK_R, SDLK_F, SDLK_C, SDLK_Z, SDLK_RETURN,
    SDLK_BACKSPACE, SDLK_UP, SDLK_DOWN, SDLK_LEFT, SDLK_RIGHT, SDLK_E, SDLK_Q};
static const int k_pad_wdef[IW_INPUTS] = {
    AX(SDL_GAMEPAD_AXIS_LEFTX, 1), AX(SDL_GAMEPAD_AXIS_LEFTX, 0), AX(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 0),
    AX(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 0), B(SDL_GAMEPAD_BUTTON_SOUTH), B(SDL_GAMEPAD_BUTTON_EAST),
    B(SDL_GAMEPAD_BUTTON_WEST), B(SDL_GAMEPAD_BUTTON_NORTH), B(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER),
    B(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER), B(SDL_GAMEPAD_BUTTON_START), B(SDL_GAMEPAD_BUTTON_BACK),
    B(SDL_GAMEPAD_BUTTON_DPAD_UP), B(SDL_GAMEPAD_BUTTON_DPAD_DOWN), B(SDL_GAMEPAD_BUTTON_DPAD_LEFT),
    B(SDL_GAMEPAD_BUTTON_DPAD_RIGHT), 0, 0};

const char *im_wheel_label(int input)
{
    static char buf[96];
    static const enum UiStr k_dir[4] = {S_DIR_UP, S_DIR_DOWN, S_DIR_LEFT, S_DIR_RIGHT};
    switch (input) {
    case IW_STEER_L: return T(S_W_STEER_L);
    case IW_STEER_R: return T(S_W_STEER_R);
    case IW_GAS: return T(S_W_GAS);
    case IW_BRAKE: return T(S_W_BRAKE);
    case IW_GEAR_UP: return T(S_W_GEAR_UP);
    case IW_GEAR_DOWN: return T(S_W_GEAR_DOWN);
    case IW_BLACK: return T(S_IN_BLACK);
    case IW_WHITE: return T(S_IN_WHITE);
    default: break;
    }
    if (input >= IW_UP && input <= IW_RIGHT) {
        snprintf(buf, sizeof(buf), "%s %s", T(S_IN_DPAD), T(k_dir[input - IW_UP]));
        return buf;
    }
    return input == IW_START ? k_label[IM_START] : input == IW_BACK ? k_label[IM_BACK]
           : input >= IW_A && input <= IW_Y ? k_label[IM_A + input - IW_A] : "";
}

static void wmap_key(int player, int input, char *out, size_t n)
{
    snprintf(out, n, "whl.p%d.%s", player + 1, wh_input_key(input));
}

static void wparse(const Config *c, int player, int input, SDL_Keycode *key, int *pad)
{
    char k[48];
    wmap_key(player, input, k, sizeof(k));
    const char *v = cfg_get(c, k);
    *key = player == 0 ? k_kb_wdef[input] : SDLK_UNKNOWN;
    *pad = k_pad_wdef[input];
    if (v) {
        parse_value(v, key, pad);
    }
}

static void wstore(Config *c, int player, int input, SDL_Keycode key, int pad)
{
    char k[48], v[96];
    wmap_key(player, input, k, sizeof(k));
    value_str(key, pad, v, sizeof(v));
    cfg_set(c, k, v);
}

/* a wheel's model's key for an input ("deg": its degrees) */
static void model_key(int wheel, const char *what, char *out, size_t n)
{
    char model[16];
    wh_model(wheel, model, sizeof(model));
    snprintf(out, n, "wheel.%s.%s", model, what);
}

static int wheel_code(const Config *c, int wheel, int input)
{
    char k[48];
    model_key(wheel, wh_input_key(input), k, sizeof(k));
    const int v = wh_code_parse(cfg_get(c, k));
    return v >= 0 ? v : wh_default(wheel, input);
}

void im_wbinding_parts(const Config *c, int player, int wheel, int input, char *key, size_t kn, char *el, size_t en)
{
    if (wheel >= 0) {
        snprintf(key, kn, "-");
        wh_code_name(wheel_code(c, wheel, input), el, en);
        return;
    }
    SDL_Keycode k;
    int p;
    wparse(c, player, input, &k, &p);
    snprintf(key, kn, "%s", k ? key_name(k) : "-");
    pad_name(p, el, en);
}

bool im_wgroup_name(const Config *c, int player, int wheel, int input, char *out, size_t n)
{
    int e[4];
    const int ways = input == IW_STEER_L ? 2 : input == IW_UP ? 4 : 0;
    for (int i = 0; i < ways; i++) {
        SDL_Keycode k;
        if (wheel >= 0) {
            e[i] = wheel_code(c, wheel, input + i);
        } else {
            wparse(c, player, input + i, &k, &e[i]);
        }
    }
    if (ways == 2 && wheel >= 0) {
        /* the steering: one axis's halves, left its negative one */
        const int a = (e[0] - WH_AXIS) / 4;
        if (e[0] == WH_AXIS + a * 4 + 2 && e[1] == WH_AXIS + a * 4 + 1 && e[0] >= WH_AXIS && e[0] < WH_HAT) {
            wh_code_name(WH_AXIS + a * 4, out, n);
            return true;
        }
    } else if (ways == 2) {
        /* a stick's X (the gamepad's axis 0 or 2), left its negative half */
        for (int s = 0; s < 2; s++) {
            if (e[0] == 1000 + s * 4 + 1 && e[1] == 1000 + s * 4) {
                snprintf(out, n, "%s", T(s ? S_IN_RSTICK : S_IN_LSTICK));
                return true;
            }
        }
    } else if (ways == 4 && wheel >= 0) {
        /* one hat's four ways (its codes up, right, down, left) */
        const int h = (e[0] - WH_HAT) / 4, b = WH_HAT + h * 4;
        if (e[0] >= WH_HAT && e[0] < WH_EXT && e[0] == b && e[1] == b + 2 && e[2] == b + 3 && e[3] == b + 1) {
            snprintf(out, n, h ? "%s %d" : "%s", T(S_IN_DPAD), h + 1);
            return true;
        }
    } else if (ways == 4) {
        if (e[0] == 1 + SDL_GAMEPAD_BUTTON_DPAD_UP && e[1] == 1 + SDL_GAMEPAD_BUTTON_DPAD_DOWN &&
            e[2] == 1 + SDL_GAMEPAD_BUTTON_DPAD_LEFT && e[3] == 1 + SDL_GAMEPAD_BUTTON_DPAD_RIGHT) {
            snprintf(out, n, "%s", T(S_IN_DPAD));
            return true;
        }
    }
    return false;
}

void im_wbind_key(Config *c, int player, int input, SDL_Keycode key)
{
    SDL_Keycode k;
    int p;
    wparse(c, player, input, &k, &p);
    wstore(c, player, input, key, p);
}

void im_wbind_button(Config *c, int player, int input, int button)
{
    SDL_Keycode k;
    int p;
    wparse(c, player, input, &k, &p);
    wstore(c, player, input, k, 1 + button);
}

void im_wbind_axis(Config *c, int player, int input, int sa)
{
    SDL_Keycode k;
    int p;
    wparse(c, player, input, &k, &p);
    const int a = (sa < 0 ? -sa : sa) - 1;
    wstore(c, player, input, k, 1000 + a * 2 + (sa < 0));
}

void im_wbind_code(Config *c, int wheel, int input, int code)
{
    char k[48], v[16];
    model_key(wheel, wh_input_key(input), k, sizeof(k));
    wh_code_str(code, v, sizeof(v));
    cfg_set(c, k, v);
}

void im_wunbind(Config *c, int player, int wheel, int input)
{
    if (wheel >= 0) {
        im_wbind_code(c, wheel, input, 0);
    } else {
        wstore(c, player, input, SDLK_UNKNOWN, 0);
    }
}

void im_wclear(Config *c, int player, int wheel)
{
    for (int i = 0; i < IW_INPUTS; i++) {
        char k[48];
        if (wheel >= 0) {
            model_key(wheel, wh_input_key(i), k, sizeof(k));
        } else {
            wmap_key(player, i, k, sizeof(k));
        }
        cfg_unset(c, k);
    }
}

int im_wheel_degrees(const Config *c, int wheel)
{
    char k[48];
    model_key(wheel, "deg", k, sizeof(k));
    const int d = cfg_int(c, k, 270);
    return d < 90 ? 90 : d > 1080 ? 1080 : d;
}

void im_set_wheel_degrees(Config *c, int wheel, int deg)
{
    char k[48];
    model_key(wheel, "deg", k, sizeof(k));
    cfg_set_int(c, k, deg < 90 ? 90 : deg > 1080 ? 1080 : deg);
}

bool im_wheel_ready(const Config *c, int wheel)
{
    if (wh_known(wheel)) {
        return true;
    }
    char k[48];
    model_key(wheel, "", k, sizeof(k));
    for (int i = 0; i < c->n; i++) {
        if (!strncmp(c->key[i], k, strlen(k)) && strcmp(c->key[i] + strlen(k), "deg")) {
            return true;
        }
    }
    return false;
}

/* ---- the Steel Battalion controller's inputs (#373) ------------------------------- */

/* The keyboard's, player 1's: the mouse aims and fires (left the main
 * weapon, right the lock on, the middle one the sub weapon), W and S the
 * accelerator and the brake, Space the slide step, A and D turn, R and F
 * the gears, the arrows the sight; the panel's rows on the keys' rows: the
 * radio's 1 to 5 and the system switches on 6 to 0, the functions on the
 * bottom row, the dial on Insert and Home (keys every layout has as they
 * are). A gamepad's: the right stick aims, the left one turns, the
 * triggers the pedals, the shoulders the gears, the d-pad the sight; A B X
 * Y fire, Back the panel on the screen for the rest. */
static const SDL_Keycode k_kb_sdef[ISB_INPUTS] = {
    [ISB_MAIN_WEAPON] = IM_KEY_MOUSE | SDL_BUTTON_LEFT, [ISB_SUB_WEAPON] = IM_KEY_MOUSE | SDL_BUTTON_MIDDLE,
    [ISB_LOCK_ON] = IM_KEY_MOUSE | SDL_BUTTON_RIGHT, [ISB_EJECT] = SDLK_END, [ISB_HATCH] = SDLK_H,
    [ISB_IGNITION] = SDLK_I, [ISB_START] = SDLK_RETURN, [ISB_OPEN_CLOSE] = SDLK_O, [ISB_MAP_ZOOM] = SDLK_P,
    [ISB_MODE_SELECT] = SDLK_K, [ISB_SUB_MONITOR] = SDLK_L, [ISB_ZOOM_IN] = SDLK_PAGEUP,
    [ISB_ZOOM_OUT] = SDLK_PAGEDOWN, [ISB_FSS] = SDLK_B, [ISB_MANIPULATOR] = SDLK_M, [ISB_LINE_COLOR] = SDLK_COMMA,
    [ISB_WASHING] = SDLK_Z, [ISB_EXTINGUISHER] = SDLK_X, [ISB_CHAFF] = SDLK_C, [ISB_TANK_DETACH] = SDLK_DELETE,
    [ISB_OVERRIDE] = SDLK_PERIOD, [ISB_NIGHT_SCOPE] = SDLK_N, [ISB_F1] = SDLK_T, [ISB_F2] = SDLK_Y,
    [ISB_F3] = SDLK_U, [ISB_WEAPON_MAIN] = SDLK_Q, [ISB_WEAPON_SUB] = SDLK_E, [ISB_MAGAZINE] = SDLK_G,
    [ISB_COMM1] = SDLK_1, [ISB_COMM2] = SDLK_2, [ISB_COMM3] = SDLK_3, [ISB_COMM4] = SDLK_4, [ISB_COMM5] = SDLK_5,
    [ISB_SIGHT_CHANGE] = SDLK_V, [ISB_FILTER] = SDLK_6, [ISB_OXYGEN] = SDLK_7, [ISB_FUEL] = SDLK_8,
    [ISB_BUFFER] = SDLK_9, [ISB_VT] = SDLK_0, [ISB_ROT_LEFT] = SDLK_A, [ISB_ROT_RIGHT] = SDLK_D,
    [ISB_SIGHT_UP] = SDLK_UP, [ISB_SIGHT_DOWN] = SDLK_DOWN, [ISB_SIGHT_LEFT] = SDLK_LEFT,
    [ISB_SIGHT_RIGHT] = SDLK_RIGHT, [ISB_SLIDE] = SDLK_SPACE, [ISB_BRAKE] = SDLK_S, [ISB_ACCEL] = SDLK_W,
    [ISB_GEAR_UP] = SDLK_R, [ISB_GEAR_DOWN] = SDLK_F, [ISB_TUNER_LEFT] = SDLK_INSERT,
    [ISB_TUNER_RIGHT] = SDLK_HOME, [ISB_PANEL] = SDLK_BACKSPACE};
static const int k_pad_sdef[ISB_INPUTS] = {
    [ISB_MAIN_WEAPON] = B(SDL_GAMEPAD_BUTTON_SOUTH), [ISB_SUB_WEAPON] = B(SDL_GAMEPAD_BUTTON_EAST),
    [ISB_LOCK_ON] = B(SDL_GAMEPAD_BUTTON_WEST), [ISB_SIGHT_CHANGE] = B(SDL_GAMEPAD_BUTTON_NORTH),
    [ISB_START] = B(SDL_GAMEPAD_BUTTON_START), [ISB_PANEL] = B(SDL_GAMEPAD_BUTTON_BACK),
    [ISB_AIM_UP] = AX(SDL_GAMEPAD_AXIS_RIGHTY, 1), [ISB_AIM_DOWN] = AX(SDL_GAMEPAD_AXIS_RIGHTY, 0),
    [ISB_AIM_LEFT] = AX(SDL_GAMEPAD_AXIS_RIGHTX, 1), [ISB_AIM_RIGHT] = AX(SDL_GAMEPAD_AXIS_RIGHTX, 0),
    [ISB_ROT_LEFT] = AX(SDL_GAMEPAD_AXIS_LEFTX, 1), [ISB_ROT_RIGHT] = AX(SDL_GAMEPAD_AXIS_LEFTX, 0),
    [ISB_SIGHT_UP] = B(SDL_GAMEPAD_BUTTON_DPAD_UP), [ISB_SIGHT_DOWN] = B(SDL_GAMEPAD_BUTTON_DPAD_DOWN),
    [ISB_SIGHT_LEFT] = B(SDL_GAMEPAD_BUTTON_DPAD_LEFT), [ISB_SIGHT_RIGHT] = B(SDL_GAMEPAD_BUTTON_DPAD_RIGHT),
    [ISB_SLIDE] = B(SDL_GAMEPAD_BUTTON_LEFT_STICK), [ISB_BRAKE] = AX(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 0),
    [ISB_ACCEL] = AX(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 0), [ISB_GEAR_UP] = B(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER),
    [ISB_GEAR_DOWN] = B(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)};

static void smap_key(int player, int input, char *out, size_t n)
{
    snprintf(out, n, "sbc.p%d.%s", player + 1, sbc_input_key(input));
}

static void sparse(const Config *c, int player, int input, SDL_Keycode *key, int *pad)
{
    char k[48];
    smap_key(player, input, k, sizeof(k));
    const char *v = cfg_get(c, k);
    *key = player == 0 ? k_kb_sdef[input] : SDLK_UNKNOWN;
    *pad = k_pad_sdef[input];
    if (v) {
        parse_value(v, key, pad);
    }
}

static void sstore(Config *c, int player, int input, SDL_Keycode key, int pad)
{
    char k[48], v[96];
    smap_key(player, input, k, sizeof(k));
    value_str(key, pad, v, sizeof(v));
    cfg_set(c, k, v);
}

void im_sbinding_parts(const Config *c, int player, int input, char *key, size_t kn, char *el, size_t en)
{
    SDL_Keycode k;
    int p;
    sparse(c, player, input, &k, &p);
    snprintf(key, kn, "%s", k ? key_name(k) : "-");
    pad_name(p, el, en);
}

void im_sbind_key(Config *c, int player, int input, SDL_Keycode key)
{
    SDL_Keycode k;
    int p;
    sparse(c, player, input, &k, &p);
    sstore(c, player, input, key, p);
}

void im_sbind_button(Config *c, int player, int input, int button)
{
    SDL_Keycode k;
    int p;
    sparse(c, player, input, &k, &p);
    sstore(c, player, input, k, 1 + button);
}

void im_sbind_axis(Config *c, int player, int input, int sa)
{
    SDL_Keycode k;
    int p;
    sparse(c, player, input, &k, &p);
    const int a = (sa < 0 ? -sa : sa) - 1;
    sstore(c, player, input, k, 1000 + a * 2 + (sa < 0));
}

void im_sunbind(Config *c, int player, int input)
{
    sstore(c, player, input, SDLK_UNKNOWN, 0);
}

void im_sclear(Config *c, int player)
{
    for (int i = 0; i < ISB_INPUTS; i++) {
        char k[48];
        smap_key(player, i, k, sizeof(k));
        cfg_unset(c, k);
    }
}

/* ---- a light gun's inputs -------------------------------------------------------- */

static const char *const k_gun_keys[IG_INPUTS] = {
    "trigger", "reload", "aimup", "aimdown", "aimleft", "aimright", "b", "x", "y", "black", "white", "start", "back",
    "up", "down", "left", "right", "tup", "tdown", "tleft", "tright"};

/* The keyboard's, player 1's: the mouse's left button the trigger and its
 * right one the reload, I J K L the sight (the mouse points it anyway), the
 * rest on the Duke's own keys (W A S D its left stick: the gun's stick). A
 * gamepad's: RT the trigger and LT the reload, the right stick the sight,
 * the left one the gun's stick, the rest the Duke's own. */
static const SDL_Keycode k_kb_gdef[IG_INPUTS] = {
    [IG_TRIGGER] = IM_KEY_MOUSE | SDL_BUTTON_LEFT, [IG_RELOAD] = IM_KEY_MOUSE | SDL_BUTTON_RIGHT,
    [IG_AIM_UP] = SDLK_I, [IG_AIM_DOWN] = SDLK_K, [IG_AIM_LEFT] = SDLK_J, [IG_AIM_RIGHT] = SDLK_L,
    [IG_B] = SDLK_LSHIFT, [IG_X] = SDLK_Q, [IG_Y] = SDLK_E, [IG_BLACK] = SDLK_C, [IG_WHITE] = SDLK_Z,
    [IG_START] = SDLK_RETURN, [IG_BACK] = SDLK_BACKSPACE, [IG_UP] = SDLK_UP, [IG_DOWN] = SDLK_DOWN,
    [IG_LEFT] = SDLK_LEFT, [IG_RIGHT] = SDLK_RIGHT, [IG_TUP] = SDLK_W, [IG_TDOWN] = SDLK_S, [IG_TLEFT] = SDLK_A,
    [IG_TRIGHT] = SDLK_D};
static const int k_pad_gdef[IG_INPUTS] = {
    [IG_TRIGGER] = AX(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 0), [IG_RELOAD] = AX(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 0),
    [IG_AIM_UP] = AX(SDL_GAMEPAD_AXIS_RIGHTY, 1), [IG_AIM_DOWN] = AX(SDL_GAMEPAD_AXIS_RIGHTY, 0),
    [IG_AIM_LEFT] = AX(SDL_GAMEPAD_AXIS_RIGHTX, 1), [IG_AIM_RIGHT] = AX(SDL_GAMEPAD_AXIS_RIGHTX, 0),
    [IG_B] = B(SDL_GAMEPAD_BUTTON_EAST), [IG_X] = B(SDL_GAMEPAD_BUTTON_WEST), [IG_Y] = B(SDL_GAMEPAD_BUTTON_NORTH),
    [IG_BLACK] = B(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER), [IG_WHITE] = B(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER),
    [IG_START] = B(SDL_GAMEPAD_BUTTON_START), [IG_BACK] = B(SDL_GAMEPAD_BUTTON_BACK),
    [IG_UP] = B(SDL_GAMEPAD_BUTTON_DPAD_UP), [IG_DOWN] = B(SDL_GAMEPAD_BUTTON_DPAD_DOWN),
    [IG_LEFT] = B(SDL_GAMEPAD_BUTTON_DPAD_LEFT), [IG_RIGHT] = B(SDL_GAMEPAD_BUTTON_DPAD_RIGHT),
    [IG_TUP] = AX(SDL_GAMEPAD_AXIS_LEFTY, 1), [IG_TDOWN] = AX(SDL_GAMEPAD_AXIS_LEFTY, 0),
    [IG_TLEFT] = AX(SDL_GAMEPAD_AXIS_LEFTX, 1), [IG_TRIGHT] = AX(SDL_GAMEPAD_AXIS_LEFTX, 0)};

const char *im_gun_label(int input)
{
    static char buf[4][96];
    static int at;
    static const enum UiStr k_dir[4] = {S_DIR_UP, S_DIR_DOWN, S_DIR_LEFT, S_DIR_RIGHT};
    char *b = buf[at++ & 3];
    switch (input) {
    case IG_TRIGGER: return T(S_G_TRIGGER);
    case IG_RELOAD: return T(S_G_RELOAD);
    case IG_B: return k_label[IM_B];
    case IG_X: return k_label[IM_X];
    case IG_Y: return k_label[IM_Y];
    case IG_BLACK: return T(S_IN_BLACK);
    case IG_WHITE: return T(S_IN_WHITE);
    case IG_START: return k_label[IM_START];
    case IG_BACK: return k_label[IM_BACK];
    default: break;
    }
    if (input >= IG_AIM_UP && input <= IG_AIM_RIGHT) {
        snprintf(b, 96, "%s %s", T(S_G_AIM), T(k_dir[input - IG_AIM_UP]));
    } else if (input >= IG_UP && input <= IG_RIGHT) {
        snprintf(b, 96, "%s %s", T(S_IN_DPAD), T(k_dir[input - IG_UP]));
    } else if (input >= IG_TUP && input <= IG_TRIGHT) {
        snprintf(b, 96, "%s %s", T(S_G_THUMB), T(k_dir[input - IG_TUP]));
    } else {
        return "";
    }
    return b;
}

static void gmap_key(int player, int input, char *out, size_t n)
{
    snprintf(out, n, "gun.p%d.%s", player + 1, k_gun_keys[input]);
}

static void gparse(const Config *c, int player, int input, SDL_Keycode *key, int *pad)
{
    char k[48];
    gmap_key(player, input, k, sizeof(k));
    const char *v = c ? cfg_get(c, k) : NULL;
    *key = player == 0 ? k_kb_gdef[input] : SDLK_UNKNOWN;
    *pad = k_pad_gdef[input];
    if (v) {
        parse_value(v, key, pad);
    }
}

static void gstore(Config *c, int player, int input, SDL_Keycode key, int pad)
{
    char k[48], v[96];
    gmap_key(player, input, k, sizeof(k));
    value_str(key, pad, v, sizeof(v));
    cfg_set(c, k, v);
}

void im_gbinding_parts(const Config *c, int player, int input, char *key, size_t kn, char *el, size_t en)
{
    SDL_Keycode k;
    int p;
    gparse(c, player, input, &k, &p);
    snprintf(key, kn, "%s", k ? key_name(k) : "-");
    pad_name(p, el, en);
}

int im_gbinding_pad(const Config *c, int player, int input)
{
    SDL_Keycode k;
    int p;
    gparse(c, player, input, &k, &p);
    return p;
}

void im_gbind_key(Config *c, int player, int input, SDL_Keycode key)
{
    SDL_Keycode k;
    int p;
    gparse(c, player, input, &k, &p);
    gstore(c, player, input, key, p);
}

void im_gbind_button(Config *c, int player, int input, int button)
{
    SDL_Keycode k;
    int p;
    gparse(c, player, input, &k, &p);
    gstore(c, player, input, k, 1 + button);
}

void im_gbind_axis(Config *c, int player, int input, int sa)
{
    SDL_Keycode k;
    int p;
    gparse(c, player, input, &k, &p);
    const int a = (sa < 0 ? -sa : sa) - 1;
    gstore(c, player, input, k, 1000 + a * 2 + (sa < 0));
}

void im_gunbind(Config *c, int player, int input)
{
    gstore(c, player, input, SDLK_UNKNOWN, 0);
}

void im_gclear(Config *c, int player)
{
    for (int i = 0; i < IG_INPUTS; i++) {
        char k[48];
        gmap_key(player, i, k, sizeof(k));
        cfg_unset(c, k);
    }
}

/* ---- the kind each port shows ---------------------------------------------------- */

static const char *const k_kind_v[IM_KINDS] = {"pad", "wheel", "sbc", "gun"};

int im_kind_set(const Config *c, int player)
{
    char k[16];
    snprintf(k, sizeof(k), "kind.p%d", player + 1);
    const char *v = c ? cfg_get(c, k) : NULL;
    for (int i = 0; v && i < IM_KINDS; i++) {
        if (!strcmp(v, k_kind_v[i])) {
            return i;
        }
    }
    return IM_KIND_AUTO;
}

void im_cycle_kind(Config *c, int player, int delta)
{
    const int n = IM_KINDS + 1;     /* auto, then the kinds */
    const int at = im_kind_set(c, player) + 1;
    const int to = (at + (delta < 0 ? n - 1 : 1)) % n - 1;
    char k[16];
    snprintf(k, sizeof(k), "kind.p%d", player + 1);
    if (to == IM_KIND_AUTO) {
        cfg_unset(c, k);
    } else {
        cfg_set(c, k, k_kind_v[to]);
    }
}

const char *im_kind_name(int kind)
{
    return T(kind == IM_KIND_PAD     ? S_KIND_PAD
             : kind == IM_KIND_WHEEL ? S_KIND_WHEEL
             : kind == IM_KIND_SBC   ? S_KIND_SBC
             : kind == IM_KIND_GUN   ? S_KIND_GUN
                                     : S_AUTO);
}

/* the games made for a light gun, which see one in every port on automatic
 * (aimed with the mouse or a sight on the right stick): The House of the
 * Dead III */
/* House of the Dead III's Xbox disc, and the arcade gun games (a Chihiro's
 * JVS reads the light gun's aim as its analog channels) */
static bool gun_title(uint32_t title_id)
{
    if (NC_ARC_IS_ID(title_id)) {
        char serial[16];
        nc_arc_serial(title_id, 0, serial, sizeof(serial));
        const NcArcGame *a = nc_arc_game(serial);
        return a && a->kind == NC_ARC_GUN;
    }
    return title_id == 0x53450008u;
}

/* The games that take one light gun, player 1's, and pads in the other
 * ports on automatic: Silent Scope Complete (Europe), whose menu says only
 * one light gun can be used and calibrates it (#688) */
static bool gun1_title(uint32_t title_id)
{
    return title_id == 0x4B4E001Au;
}

int im_kind_of(int game_set, int global_set, int player, bool device_is_wheel, uint32_t title_id)
{
    if (game_set != IM_KIND_AUTO) {
        return game_set;
    }
    if (player == 0 && sbc_title(title_id)) {
        return IM_KIND_SBC;
    }
    if (gun_title(title_id) || (player == 0 && gun1_title(title_id))) {
        return IM_KIND_GUN;
    }
    if (global_set != IM_KIND_AUTO) {
        return global_set;
    }
    return device_is_wheel ? IM_KIND_WHEEL : IM_KIND_PAD;
}

bool im_keyboard(void)
{
#if defined(XBASED_UWP) || defined(__ANDROID__)
    return SDL_HasKeyboard();
#else
    return true;
#endif
}

static int device_of(const Config *c, int player)
{
    char k[16];
    snprintf(k, sizeof(k), "pad.p%d", player + 1);
    const char *v = cfg_get(c, k);
    if (!v || !strcmp(v, "auto")) {
        return 0;
    }
    if (!strcmp(v, "none")) {
        return -2;
    }
    if (!strcmp(v, "keyboard")) {
        return im_keyboard() ? -1 : 0;    /* (the Xbox without one: auto) */
    }
    if (!strncmp(v, "wheel", 5) && atoi(v + 5) > 0) {
        return IM_DEV_WHEEL + atoi(v + 5);
    }
#ifdef __ANDROID__
    if (!strcmp(v, "touch")) {
        return IM_DEV_TOUCH;
    }
#endif
    return !strncmp(v, "pad", 3) ? atoi(v + 3) : 0;
}

int im_device(const Config *c, int player)
{
    return device_of(c, player);
}

void im_digital_triggers(SDL_JoystickID id)
{
#ifdef __ANDROID__
    /* A handheld whose L2 and R2 send KEYCODE_BUTTON_L2 and R2 alone (no
     * trigger axes, #829): SDL makes them the joystick's buttons 15
     * and 16, and the layout it makes for an Android controller leaves
     * them out (it maps triggers from axes only), so LT and RT had
     * nothing. Its GUID holds which keys the device has (bit 15: L2). */
    const SDL_GUID g = SDL_GetJoystickGUIDForID(id);
    const unsigned keys = (unsigned)g.data[12] | (unsigned)g.data[13] << 8;
    char *m = SDL_GetGamepadMappingForID(id);
    if (m && (keys & 0x8000u) && !strstr(m, "lefttrigger:") && !strstr(m, "righttrigger:")) {
        const size_t n = strlen(m);
        char *fix = SDL_malloc(n + 40);
        if (fix) {
            snprintf(fix, n + 40, "%s%slefttrigger:b15,righttrigger:b16,", m, n && m[n - 1] != ',' ? "," : "");
            SDL_AddGamepadMapping(fix);
            nc_log("xbased-app", "controller \"%s\": its L2 and R2 keys as the triggers",
                   SDL_GetJoystickNameForID(id) ? SDL_GetJoystickNameForID(id) : "?");
            SDL_free(fix);
        }
    }
    SDL_free(m);
#else
    (void)id;
#endif
}

int im_touch_player_of(const int device[4])
{
#ifdef __ANDROID__
    for (int p = 0; p < 4; p++) {
        if (device[p] == IM_DEV_TOUCH) {
            return p;
        }
    }
    /* auto: a controller connected takes player 1, and the touch screen's
     * goes away */
    return device[0] == 0 && !SDL_HasGamepad() ? 0 : -1;
#else
    (void)device;
    return -1;
#endif
}

int im_touch_player(const Config *global, const Config *game)
{
    int d[4];
    for (int p = 0; p < 4; p++) {
        d[p] = im_device_for(global, game, p);
    }
    return im_touch_player_of(d);
}

bool im_device_own(const Config *game, int player)
{
    char k[16];
    snprintf(k, sizeof(k), "pad.p%d", player + 1);
    return game && cfg_get(game, k) != NULL;
}

int im_device_for(const Config *global, const Config *game, int player)
{
    return device_of(im_device_own(game, player) ? game : global, player);
}

void im_cycle_game_device(Config *game, int player, int delta)
{
    char k[16];
    snprintf(k, sizeof(k), "pad.p%d", player + 1);
    if (!im_device_own(game, player)) {
        /* from the global one: the first of its own (auto), or the last (none) */
        cfg_set(game, k, delta < 0 ? "none" : "auto");
        return;
    }
    const int d = device_of(game, player);
    if ((d == 0 && delta < 0) || (d == IM_DEV_NONE && delta > 0)) {
        cfg_unset(game, k);     /* past its ends: the global one */
        return;
    }
    im_cycle_device(game, player, delta);
}

/* ---- a game's own controls over the global ones ------------------------------ */

static bool own_control_key(const char *k)
{
    static const char *const pre[] = {"map.p", "mode.p", "whl.p", "sbc.p", "gun.p", "wheel."};
    for (size_t i = 0; i < sizeof(pre) / sizeof(pre[0]); i++) {
        if (!strncmp(k, pre[i], strlen(pre[i]))) {
            return true;
        }
    }
    return false;
}

bool im_custom(const Config *game)
{
    return game && cfg_bool(game, "map.custom", false);
}

void im_custom_set(Config *game, bool on)
{
    for (int i = game->n - 1; i >= 0; i--) {
        if (own_control_key(game->key[i])) {
            char k[48];
            snprintf(k, sizeof(k), "%s", game->key[i]);
            cfg_unset(game, k);
        }
    }
    if (on) {
        cfg_set(game, "map.custom", "1");
    } else {
        cfg_unset(game, "map.custom");
    }
}

void im_custom_tidy(Config *game)
{
    for (int i = 0; i < game->n; i++) {
        if (own_control_key(game->key[i])) {
            return;
        }
    }
    cfg_unset(game, "map.custom");
}

void im_merge(Config *out, const Config *global, const Config *game)
{
    *out = *global;
    out->path[0] = 0;
    if (!im_custom(game)) {
        return;
    }
    for (int i = 0; i < game->n; i++) {
        if (own_control_key(game->key[i])) {
            cfg_set(out, game->key[i], game->val[i]);
        }
    }
}

/* the settings an input's key is read from: the game's own over the global ones */
static const Config *pick(const Config *global, const Config *own, const char *key)
{
    return own && cfg_get(own, key) ? own : global;
}

#ifdef XBASED_UWP
/* The Xbox's controller names come in Windows' test pseudo-language:
 * "Xbox One Game Controller" with each letter a look-alike (Greek, Cyrillic,
 * accented Latin). A name whose letters are mostly such look-alikes, all of
 * them known here, is shown in plain letters. A real name in another
 * language (most letters plain, or one these don't cover) stays as it is. */
static char plain_letter(uint32_t c)
{
    /* U+00C0..U+017F: Latin-1's and Latin Extended-A's letters, by base */
    static const char k_latin[] = "AAAAAAACEEEEIIIIDNOOOOO\0OUUUUYPsaaaaaaaceeeeiiiidnooooo\0ouuuuypy"
                                  "AaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGgGgGgHhHhIiIiIiIiIiJjJjKkkLlLlLlLlLlNnNnNnnNnOoOoOoOoRrRrRrSsSsSsSsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";
    static const struct { uint16_t c; char a; } k_alike[] = {
        {0x0180, 'b'}, {0x0187, 'C'}, {0x0188, 'c'}, {0x0191, 'F'}, {0x0192, 'f'}, {0x0193, 'G'}, {0x0197, 'I'},
        {0x0198, 'K'}, {0x0199, 'k'}, {0x019A, 'l'}, {0x019D, 'N'}, {0x019E, 'n'}, {0x019F, 'O'}, {0x01A0, 'O'},
        {0x01A1, 'o'}, {0x01A4, 'P'}, {0x01A5, 'p'}, {0x01AB, 't'}, {0x01AC, 'T'}, {0x01AD, 't'}, {0x01AE, 'T'},
        {0x01AF, 'U'}, {0x01B0, 'u'}, {0x01B3, 'Y'}, {0x01B4, 'y'}, {0x01B5, 'Z'}, {0x01B6, 'z'}, {0x01CD, 'A'},
        {0x01CE, 'a'}, {0x01CF, 'I'}, {0x01D0, 'i'}, {0x01D1, 'O'}, {0x01D2, 'o'}, {0x01D3, 'U'}, {0x01D4, 'u'},
        {0x01E6, 'G'}, {0x01E7, 'g'}, {0x01E8, 'K'}, {0x01E9, 'k'}, {0x01F4, 'G'}, {0x01F5, 'g'}, {0x01F8, 'N'},
        {0x01F9, 'n'}, {0x0386, 'A'}, {0x0388, 'E'}, {0x0389, 'H'}, {0x038A, 'I'}, {0x038C, 'O'}, {0x038E, 'Y'},
        {0x038F, 'O'}, {0x0391, 'A'}, {0x0392, 'B'}, {0x0395, 'E'}, {0x0396, 'Z'}, {0x0397, 'H'}, {0x0399, 'I'},
        {0x039A, 'K'}, {0x039C, 'M'}, {0x039D, 'N'}, {0x039F, 'O'}, {0x03A1, 'P'}, {0x03A4, 'T'}, {0x03A5, 'Y'},
        {0x03A7, 'X'}, {0x03A9, 'O'}, {0x03AC, 'a'}, {0x03AD, 'e'}, {0x03AE, 'n'}, {0x03AF, 'i'}, {0x03B1, 'a'},
        {0x03B2, 'b'}, {0x03B3, 'y'}, {0x03B4, 'd'}, {0x03B5, 'e'}, {0x03B7, 'n'}, {0x03B9, 'i'}, {0x03BA, 'k'},
        {0x03BD, 'v'}, {0x03BF, 'o'}, {0x03C0, 'n'}, {0x03C1, 'p'}, {0x03C3, 'o'}, {0x03C4, 't'}, {0x03C5, 'u'},
        {0x03C7, 'X'}, {0x03C9, 'w'}, {0x03CC, 'o'}, {0x03CD, 'u'}, {0x03CE, 'w'}, {0x0400, 'E'}, {0x0401, 'E'},
        {0x0405, 'S'}, {0x0406, 'I'}, {0x0407, 'I'}, {0x0408, 'J'}, {0x0410, 'A'}, {0x0412, 'B'}, {0x0415, 'E'},
        {0x0416, 'X'}, {0x041A, 'K'}, {0x041C, 'M'}, {0x041D, 'H'}, {0x041E, 'O'}, {0x0420, 'P'}, {0x0421, 'C'},
        {0x0422, 'T'}, {0x0423, 'Y'}, {0x0425, 'X'}, {0x042C, 'b'}, {0x0430, 'a'}, {0x0432, 'b'}, {0x0435, 'e'},
        {0x0436, 'x'}, {0x043A, 'k'}, {0x043C, 'm'}, {0x043D, 'h'}, {0x043E, 'o'}, {0x043F, 'n'}, {0x0440, 'p'},
        {0x0441, 'c'}, {0x0442, 't'}, {0x0443, 'y'}, {0x0445, 'x'}, {0x044C, 'b'}, {0x0450, 'e'}, {0x0451, 'e'},
        {0x0455, 's'}, {0x0456, 'i'}, {0x0457, 'i'}, {0x0458, 'j'}, {0x1F70, 'a'}, {0x1F71, 'a'}, {0x1F72, 'e'},
        {0x1F73, 'e'}, {0x1F74, 'n'}, {0x1F75, 'n'}, {0x1F76, 'i'}, {0x1F77, 'i'}, {0x1F78, 'o'}, {0x1F79, 'o'},
        {0x1F7A, 'u'}, {0x1F7B, 'u'}, {0x1F7C, 'w'}, {0x1F7D, 'w'}, {0x2126, 'O'},
    };
    if (c >= 0xC0 && c <= 0x17F) {
        return k_latin[c - 0xC0];
    }
    for (size_t i = 0; i < sizeof(k_alike) / sizeof(k_alike[0]); i++) {
        if (k_alike[i].c == c) {
            return k_alike[i].a;
        }
    }
    return 0;
}

static const char *plain_name(const char *in, char *out, size_t n)
{
    size_t o = 0;
    int letters = 0, alike = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 1 < n;) {
        uint32_t c = *p++;
        int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (c >= 0x80) {
            c &= more == 3 ? 7 : more == 2 ? 15 : 31;
            for (; more && (*p & 0xC0) == 0x80; more--) {
                c = c << 6 | (*p++ & 63);
            }
            const char a = plain_letter(c);
            if (!a) {
                return in;      /* a letter none of these: a real name */
            }
            out[o++] = a;
            letters++;
            alike++;
        } else {
            out[o++] = (char)c;
            letters += (c | 32) >= 'a' && (c | 32) <= 'z';
        }
    }
    out[o] = 0;
    return alike * 2 >= letters && alike ? out : in;
}
#endif

void im_device_name(const Config *c, int player, char *out, size_t n)
{
    const int d = device_of(c, player);
    if (d == IM_DEV_NONE) {
        snprintf(out, n, "%s", T(S_NONE));
    } else if (d == IM_DEV_KEYBOARD) {
        snprintf(out, n, "%s", T(S_KB_MOUSE));
#ifdef __ANDROID__
    } else if (d == IM_DEV_TOUCH) {
        snprintf(out, n, "%s", T(S_TOUCH_DEV));
#endif
    } else if (d == 0) {
#ifdef __ANDROID__
        /* player 1 on auto with no controller connected: the touch screen's
         * (none set to it elsewhere) */
        int dev[4];
        for (int p = 0; p < 4; p++) {
            dev[p] = device_of(c, p);
        }
        if (player == 0 && im_touch_player_of(dev) == 0) {
            snprintf(out, n, "%s (%s)", T(S_AUTO), T(S_TOUCH_DEV));
            return;
        }
#endif
        snprintf(out, n, "%s", T(S_AUTO));
    } else if (d > IM_DEV_WHEEL) {
        /* a wheel, by its name; one that isn't set up yet says so */
        const int k = d - IM_DEV_WHEEL - 1;
        if (k >= wh_count()) {
            snprintf(out, n, "%d: - (%s)", d - IM_DEV_WHEEL, T(S_WHEEL_TAG));
        } else if (!im_wheel_ready(c, k)) {
            snprintf(out, n, "%d: %s %s", d - IM_DEV_WHEEL, wh_name(k), T(S_W_UNSET));
        } else {
            snprintf(out, n, "%d: %s (%s)", d - IM_DEV_WHEEL, wh_name(k), T(S_WHEEL_TAG));
        }
    } else {
        int cnt = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&cnt);
        const char *nm = ids && d <= cnt ? SDL_GetGamepadNameForID(ids[d - 1]) : NULL;
#ifdef XBASED_UWP
        char plain[128];
        nm = nm ? plain_name(nm, plain, sizeof(plain)) : NULL;
        for (const char *q = nm; q && *q; q++) {
            if ((unsigned char)*q >= 0x80) {
                /* still not plain letters (look-alikes these don't know):
                 * the kind of controller instead */
                const SDL_GamepadType t = SDL_GetGamepadTypeForID(ids[d - 1]);
                nm = t == SDL_GAMEPAD_TYPE_XBOX360 ? "Xbox 360"
                     : t == SDL_GAMEPAD_TYPE_XBOXONE ? "Xbox"
                     : t == SDL_GAMEPAD_TYPE_PS4 ? "DualShock 4"
                     : t == SDL_GAMEPAD_TYPE_PS5 ? "DualSense" : T(S_HK_PAD);
                break;
            }
        }
#endif
        snprintf(out, n, "%d: %s", d, nm ? nm : "-");
        SDL_free(ids);
    }
}

void im_cycle_device(Config *c, int player, int delta)
{
    int cnt = 0;
    SDL_free(SDL_GetGamepads(&cnt));
    const int wheels = wh_count();
    /* auto, the touch screen (Android), keyboard and mouse, pad1..padN,
     * wheel1..wheelM, none (the Xbox without a keyboard: none there) */
#ifdef __ANDROID__
    const int tc = 1;
#else
    const int tc = 0;
#endif
    const int kb = (im_keyboard() ? 1 : 0) + tc;
    const int slots = 1 + kb + cnt + wheels + 1;
    const int d = device_of(c, player);
    int pos = d == 0                ? 0
              : d == IM_DEV_TOUCH    ? 1
              : d == IM_DEV_KEYBOARD ? 1 + tc
              : d == IM_DEV_NONE     ? slots - 1
              : d > IM_DEV_WHEEL     ? 1 + kb + cnt + (d - IM_DEV_WHEEL - 1)
                                     : kb + d;
    pos = pos < 0 ? 0 : pos >= slots ? slots - 1 : pos;
    pos = (pos + delta + slots) % slots;
    char k[16], v[16];
    snprintf(k, sizeof(k), "pad.p%d", player + 1);
    if (pos == 0) {
        snprintf(v, sizeof(v), "auto");
    } else if (tc && pos == 1) {
        snprintf(v, sizeof(v), "touch");
    } else if (kb > tc && pos == 1 + tc) {
        snprintf(v, sizeof(v), "keyboard");
    } else if (pos == slots - 1) {
        snprintf(v, sizeof(v), "none");
    } else if (pos > kb + cnt) {
        snprintf(v, sizeof(v), "wheel%d", pos - kb - cnt);
    } else {
        snprintf(v, sizeof(v), "pad%d", pos - kb);
    }
    cfg_set(c, k, v);
}

void im_hotkey_name(const Config *c, int h, char *out, size_t n)
{
    char k[24];
    snprintf(k, sizeof(k), "hk.%s", k_hk_name[h]);
    const char *v = cfg_get(c, k);
    if (v && *v ? !SDL_strcasecmp(v, "none") : k_hk_def[h] == SDLK_UNKNOWN) {
        snprintf(out, n, "%s", T(S_NONE));
        return;
    }
    snprintf(out, n, "%s", v && *v ? v : SDL_GetKeyName(k_hk_def[h]));
}

bool im_clear_hotkey(Config *c, int h)
{
    if (h == IM_HK_MENU) {
        return false;   /* the keyboard's way into the menu stays */
    }
    char k[24];
    snprintf(k, sizeof(k), "hk.%s", k_hk_name[h]);
    cfg_set(c, k, "none");
    return true;
}

void im_set_hotkey(Config *c, int h, SDL_Keycode key, SDL_Keymod mod)
{
    char k[24], v[96];
    snprintf(k, sizeof(k), "hk.%s", k_hk_name[h]);
    snprintf(v, sizeof(v), "%s%s%s%s", (mod & SDL_KMOD_CTRL) ? "Ctrl+" : "", (mod & SDL_KMOD_ALT) ? "Alt+" : "",
             (mod & SDL_KMOD_SHIFT) ? "Shift+" : "", SDL_GetKeyName(key));
    cfg_set(c, k, v);
}

/* "Ctrl+Alt+Shift+F5": the key, and the modifiers (1 Ctrl, 2 Alt, 4 Shift) */
static SDL_Keycode hotkey_parse(const char *v, uint8_t *mod)
{
    static const struct { const char *p; uint8_t bit; } k_mods[] = {{"Ctrl+", 1}, {"Alt+", 2}, {"Shift+", 4}};
    *mod = 0;
    if (!SDL_strcasecmp(v, "none")) {
        return SDLK_UNKNOWN;    /* taken off (im_clear_hotkey) */
    }
    for (bool more = true; more;) {
        more = false;
        for (unsigned i = 0; i < 3; i++) {
            const size_t n = strlen(k_mods[i].p);
            if (!SDL_strncasecmp(v, k_mods[i].p, n) && v[n]) {
                *mod |= k_mods[i].bit;
                v += n;
                more = true;
            }
        }
    }
    return SDL_GetKeyFromName(v);
}

/* the controller's choices for a shortcut */
static const struct { const char *v, *label; int code; } k_hkp[] = {
    {"none", NULL, IM_HKP_NONE},
    {"guide", "Guide", IM_HKP_GUIDE},
    {"touchpad", "Touchpad", IM_HKP_TOUCHPAD},
    {"share", "Share", IM_HKP_SHARE},
    {"guide+a", "Guide + A", IM_HKP_WITH + SDL_GAMEPAD_BUTTON_SOUTH},
    {"guide+b", "Guide + B", IM_HKP_WITH + SDL_GAMEPAD_BUTTON_EAST},
    {"guide+x", "Guide + X", IM_HKP_WITH + SDL_GAMEPAD_BUTTON_WEST},
    {"guide+y", "Guide + Y", IM_HKP_WITH + SDL_GAMEPAD_BUTTON_NORTH},
    {"guide+lb", "Guide + LB", IM_HKP_WITH + SDL_GAMEPAD_BUTTON_LEFT_SHOULDER},
    {"guide+rb", "Guide + RB", IM_HKP_WITH + SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
    {"guide+back", "Guide + Back", IM_HKP_WITH + SDL_GAMEPAD_BUTTON_BACK},
    {"guide+start", "Guide + Start", IM_HKP_WITH + SDL_GAMEPAD_BUTTON_START},
    {"guide+ls", "Guide + LS", IM_HKP_WITH + SDL_GAMEPAD_BUTTON_LEFT_STICK},
    {"guide+rs", "Guide + RS", IM_HKP_WITH + SDL_GAMEPAD_BUTTON_RIGHT_STICK},
    {"guide+up", "Guide + D-pad up", IM_HKP_WITH + SDL_GAMEPAD_BUTTON_DPAD_UP},
    {"guide+down", "Guide + D-pad down", IM_HKP_WITH + SDL_GAMEPAD_BUTTON_DPAD_DOWN},
    {"guide+left", "Guide + D-pad left", IM_HKP_WITH + SDL_GAMEPAD_BUTTON_DPAD_LEFT},
    {"guide+right", "Guide + D-pad right", IM_HKP_WITH + SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
    {"back+a", "Back + A", IM_HKP_BACK_WITH + SDL_GAMEPAD_BUTTON_SOUTH},
    {"back+b", "Back + B", IM_HKP_BACK_WITH + SDL_GAMEPAD_BUTTON_EAST},
    {"back+x", "Back + X", IM_HKP_BACK_WITH + SDL_GAMEPAD_BUTTON_WEST},
    {"back+y", "Back + Y", IM_HKP_BACK_WITH + SDL_GAMEPAD_BUTTON_NORTH},
    {"back+lb", "Back + LB", IM_HKP_BACK_WITH + SDL_GAMEPAD_BUTTON_LEFT_SHOULDER},
    {"back+rb", "Back + RB", IM_HKP_BACK_WITH + SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
    {"back+ls", "Back + LS", IM_HKP_BACK_WITH + SDL_GAMEPAD_BUTTON_LEFT_STICK},
    {"back+rs", "Back + RS", IM_HKP_BACK_WITH + SDL_GAMEPAD_BUTTON_RIGHT_STICK},
    {"back+up", "Back + D-pad up", IM_HKP_BACK_WITH + SDL_GAMEPAD_BUTTON_DPAD_UP},
    {"back+down", "Back + D-pad down", IM_HKP_BACK_WITH + SDL_GAMEPAD_BUTTON_DPAD_DOWN},
    {"back+left", "Back + D-pad left", IM_HKP_BACK_WITH + SDL_GAMEPAD_BUTTON_DPAD_LEFT},
    {"back+right", "Back + D-pad right", IM_HKP_BACK_WITH + SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
    /* the back paddles alone (an Elite's P1-P4, a Steam Deck's R4 R5 L4 L5,
     * a DualSense Edge's), and the extra buttons past Share */
    {"paddle1", "Paddle P1 (R4)", IM_HKP_ALONE + SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1},
    {"paddle2", "Paddle P2 (R5)", IM_HKP_ALONE + SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2},
    {"paddle3", "Paddle P3 (L4)", IM_HKP_ALONE + SDL_GAMEPAD_BUTTON_LEFT_PADDLE1},
    {"paddle4", "Paddle P4 (L5)", IM_HKP_ALONE + SDL_GAMEPAD_BUTTON_LEFT_PADDLE2},
    {"misc2", "Misc 2", IM_HKP_ALONE + SDL_GAMEPAD_BUTTON_MISC2},
    {"misc3", "Misc 3", IM_HKP_ALONE + SDL_GAMEPAD_BUTTON_MISC3},
    {"misc4", "Misc 4", IM_HKP_ALONE + SDL_GAMEPAD_BUTTON_MISC4},
    {"misc5", "Misc 5", IM_HKP_ALONE + SDL_GAMEPAD_BUTTON_MISC5},
    {"misc6", "Misc 6", IM_HKP_ALONE + SDL_GAMEPAD_BUTTON_MISC6},
#ifdef XBASED_UWP
    /* (the menu's, which Back + Start opens whatever is set: the Xbox's
     * menu row says so) */
    {"back+start", "Back + Start", IM_HKP_BACK_WITH + SDL_GAMEPAD_BUTTON_START},
#endif
};
/* the menu keeps the Guide button's tap (it always opened it), a
 * screenshot the Share button's; the rest none until set */
#ifdef XBASED_UWP
/* the Xbox keeps Guide and Share for itself (games never see them) and has
 * no touchpad: only Back with a button there, and the menu stays on Back +
 * Start */
static const char *const k_hkp_def[IM_HOTKEYS] = {"back+start", "none", "none", "none", "none", "none",
                                                  "none",       "none", "none", "none", "none"};

static bool hkp_shown(int i)
{
    return k_hkp[i].code == IM_HKP_NONE || k_hkp[i].code >= IM_HKP_BACK_WITH;
}
#else
static const char *const k_hkp_def[IM_HOTKEYS] = {"guide", "none", "none", "none", "none", "none",
                                                  "share", "none", "none", "none", "none"};

static bool hkp_shown(int i)
{
    (void)i;
    return true;
}
#endif

/* the i-th choice this build offers */
static int hkp_at(int i)
{
    for (int k = 0; k < (int)(sizeof(k_hkp) / sizeof(k_hkp[0])); k++) {
        if (hkp_shown(k) && i-- == 0) {
            return k;
        }
    }
    return 0;
}

int im_hkpad_count(void)
{
    int n = 0;
    for (int k = 0; k < (int)(sizeof(k_hkp) / sizeof(k_hkp[0])); k++) {
        n += hkp_shown(k);
    }
    return n;
}

const char *im_hkpad_value(int i)
{
    return k_hkp[hkp_at(i)].v;
}

const char *im_hkpad_label(int i)
{
    const int k = hkp_at(i);
    return k_hkp[k].label ? k_hkp[k].label : T(S_NONE);
}

const char *im_hkpad_default(int h)
{
    return k_hkp_def[h];
}

static int hkpad_code(const char *v)
{
    for (int i = 0; v && i < im_hkpad_count(); i++) {
        if (!SDL_strcasecmp(v, im_hkpad_value(i))) {
            return k_hkp[hkp_at(i)].code;
        }
    }
    int n = -1;
    if (v && !SDL_strncasecmp(v, "button", 6) && SDL_sscanf(v + 6, "%d", &n) == 1 && n >= 0 && n < 64) {
        return IM_HKP_RAW + n;  /* (a joystick's button by its number) */
    }
    return IM_HKP_NONE;
}

void im_hkpad_key(int h, char *out, size_t n)
{
    snprintf(out, n, "hkpad.%s", k_hk_name[h]);
}

void im_hkpad_label_of(const char *v, char *out, size_t n)
{
    const int code = hkpad_code(v);
    if (code >= IM_HKP_RAW) {
        snprintf(out, n, "Button %d", code - IM_HKP_RAW);
        return;
    }
    for (int i = 0; i < im_hkpad_count(); i++) {
        if (k_hkp[hkp_at(i)].code == code) {
            snprintf(out, n, "%s", im_hkpad_label(i));
            return;
        }
    }
    snprintf(out, n, "%s", T(S_NONE));
}

void im_hkpad_value_of(int code, char *out, size_t n)
{
    out[0] = 0;
    if (code >= IM_HKP_RAW && code < IM_HKP_RAW + 64) {
        snprintf(out, n, "button%d", code - IM_HKP_RAW);
        return;
    }
    for (int i = 0; code != IM_HKP_NONE && i < im_hkpad_count(); i++) {
        if (k_hkp[hkp_at(i)].code == code) {
            snprintf(out, n, "%s", im_hkpad_value(i));
            return;
        }
    }
}

bool im_hkp_alone(int b)
{
    return (b >= SDL_GAMEPAD_BUTTON_MISC1 && b <= SDL_GAMEPAD_BUTTON_TOUCHPAD) ||
           (b >= SDL_GAMEPAD_BUTTON_MISC2 && b <= SDL_GAMEPAD_BUTTON_MISC6);
}

int im_pad_extra_button(SDL_JoystickID id, int raw)
{
    SDL_Gamepad *g = SDL_GetGamepadFromID(id);
    if (!g || raw < 0 || raw >= 64 || im_duke_bw_shoulder(id, raw) >= 0) {
        return -1;
    }
    int n = 0;
    SDL_GamepadBinding **b = SDL_GetGamepadBindings(g, &n);
    bool used = false;
    for (int i = 0; b && i < n && !used; i++) {
        used = b[i]->input_type == SDL_GAMEPAD_BINDTYPE_BUTTON && b[i]->input.button == raw;
    }
    SDL_free(b);
    return used ? -1 : raw;
}

/* a stick's inverted axes (stick.linvert, stick.rinvert: off, y, x, xy),
 * the game's over the global one: 1 X, 2 Y */
static uint8_t invert_bits(const Config *game, const Config *global, const char *key)
{
    const char *v = game && cfg_get(game, key) ? cfg_get(game, key) : cfg_get(global, key);
    if (!v) {
        return 0;
    }
    return (strchr(v, 'x') ? 1 : 0) | (strchr(v, 'y') ? 2 : 0);
}

static const char *const k_sk_both[IM_SK_COUNT] = {"deadzone",  "stick.antidz", "stick.range",
                                                    "stick.shape", "stick.curve", "stick.cp1",
                                                    "stick.cp2", "stick.cp3",   "stick.cp4"};
static const char *const k_sk[2][IM_SK_COUNT] = {
    {"stick.ldeadzone", "stick.lantidz", "stick.lrange", "stick.lshape", "stick.lcurve", "stick.lcp1", "stick.lcp2",
     "stick.lcp3", "stick.lcp4"},
    {"stick.rdeadzone", "stick.rantidz", "stick.rrange", "stick.rshape", "stick.rcurve", "stick.rcp1", "stick.rcp2",
     "stick.rcp3", "stick.rcp4"},
};

const char *im_stick_key(int stick, int what)
{
    return k_sk[stick ? 1 : 0][what];
}

const char *im_stick_value(const Config *game, const Config *global, int stick, int what)
{
    const Config *c[2] = {game, global};
    for (int i = 0; i < 2; i++) {
        const char *v = c[i] ? cfg_get(c[i], k_sk[stick ? 1 : 0][what]) : NULL;
        if (!v && c[i]) {
            v = cfg_get(c[i], k_sk_both[what]);
        }
        if (v) {
            return v;
        }
    }
    return NULL;
}

/* The response curves (#356): the output at 20, 40, 60 and 80 % of the
 * stick's travel. Many Xbox shooters turn the camera on a steep curve of
 * their own, slow over most of the travel and fast at its end: aggressive
 * (the travel to the power of 2/3) and strong (its square root) give the
 * game more early, so that curve comes out about even (x^1.5 and x^2
 * undone); relaxed (x^1.5) gives it less, for finer aim. */
bool im_stick_curve(const Config *game, const Config *global, int stick, float out[4])
{
    static const struct {
        const char *name;
        int p[4];
    } k_curves[] = {
        {"relaxed", {9, 25, 46, 72}},
        {"aggressive", {34, 54, 71, 86}},
        {"strong", {45, 63, 77, 89}},
    };
    const char *v = im_stick_value(game, global, stick, IM_SK_CURVE);
    if (!v || !strcmp(v, "linear")) {
        return false;
    }
    int p[4] = {20, 40, 60, 80};
    if (!strcmp(v, "custom")) {
        for (int i = 0; i < 4; i++) {
            const char *c = im_stick_value(game, global, stick, IM_SK_CP1 + i);
            p[i] = c ? atoi(c) : p[i];
        }
    } else {
        bool known = false;
        for (size_t i = 0; i < sizeof(k_curves) / sizeof(k_curves[0]); i++) {
            if (!strcmp(v, k_curves[i].name)) {
                memcpy(p, k_curves[i].p, sizeof(p));
                known = true;
            }
        }
        if (!known) {
            return false;
        }
    }
    for (int i = 0; i < 4; i++) {
        out[i] = (p[i] < 0 ? 0 : p[i] > 100 ? 100 : p[i]) / 100.0f;
    }
    return true;
}

bool im_stick_split(Config *c)
{
    bool changed = false;
    for (int w = 0; w < IM_SK_COUNT; w++) {
        const char *v = cfg_get(c, k_sk_both[w]);
        if (!v) {
            continue;
        }
        char both[64];
        snprintf(both, sizeof(both), "%s", v);
        for (int s = 0; s < 2; s++) {
            if (!cfg_get(c, k_sk[s][w])) {
                cfg_set(c, k_sk[s][w], both);
            }
        }
        cfg_unset(c, k_sk_both[w]);
        changed = true;
    }
    return changed;
}

void im_resolve(ImMap *m, const Config *global, const Config *game)
{
    memset(m, 0, sizeof(*m));
    /* each input's binding and mode the game's own if it has one (#404),
     * else the global one's */
    const Config *own = im_custom(game) ? game : NULL;
    for (int p = 0; p < 4; p++) {
        m->device[p] = im_device_for(global, game, p);
        m->kind[p] = im_kind_set(game, p);
        m->kind_global[p] = im_kind_set(global, p);
        char k[48];
        for (int i = 0; i < IM_INPUTS; i++) {
            map_key(p, i, k, sizeof(k));
            parse2(pick(global, own, k), p, i, &m->key[p][i], &m->pad[p][i], &m->pad2[p][i]);
        }
        for (int i = 0; i < IW_INPUTS; i++) {
            wmap_key(p, i, k, sizeof(k));
            wparse(pick(global, own, k), p, i, &m->wkey[p][i], &m->wpad[p][i]);
        }
        for (int i = 0; i < ISB_INPUTS; i++) {
            smap_key(p, i, k, sizeof(k));
            sparse(pick(global, own, k), p, i, &m->skey[p][i], &m->spad[p][i]);
        }
        for (int i = 0; i < IG_INPUTS; i++) {
            gmap_key(p, i, k, sizeof(k));
            gparse(pick(global, own, k), p, i, &m->gkey[p][i], &m->gpad[p][i]);
        }
        for (int i = 0; i < IM_MODES; i++) {
            mode_key(p, i, k, sizeof(k));
            m->mode[p][i] = (uint8_t)im_mode(pick(global, own, k), p, i);
        }
    }
    /* the wheels' models set (wheel.<model>.<input>), whichever are plugged
     * in: the global ones', then the game's own over them */
    for (int i = 0, n = global->n + (own ? own->n : 0); i < n; i++) {
        const Config *mc = i < global->n ? global : own;
        const int at = i < global->n ? i : i - global->n;
        const char *key = mc->key[at];
        if (strncmp(key, "wheel.", 6) || !strchr(key + 6, '.')) {
            continue;
        }
        const char *dot = strchr(key + 6, '.');
        char model[12];
        snprintf(model, sizeof(model), "%.*s", (int)(dot - key - 6), key + 6);
        int w = 0;
        while (w < m->nwm && strcmp(m->wm_model[w], model)) {
            w++;
        }
        if (w == m->nwm) {
            if (m->nwm == 8) {
                continue;
            }
            m->nwm++;
            snprintf(m->wm_model[w], sizeof(m->wm_model[w]), "%s", model);
            for (int j = 0; j < IW_INPUTS; j++) {
                m->wm_src[w][j] = -1;
            }
            m->wm_deg[w] = 270;
        }
        if (!strcmp(dot + 1, "deg")) {
            const int d = atoi(mc->val[at]);
            m->wm_deg[w] = d < 90 ? 90 : d > 1080 ? 1080 : d;
            continue;
        }
        for (int j = 0; j < IW_INPUTS; j++) {
            if (!strcmp(dot + 1, wh_input_key(j))) {
                m->wm_src[w][j] = wh_code_parse(mc->val[at]);
            }
        }
    }
    for (int h = 0; h < IM_HOTKEYS; h++) {
        char k[24];
        snprintf(k, sizeof(k), "hk.%s", k_hk_name[h]);
        const char *v = cfg_get(global, k);
        m->hk_mod[h] = 0;
        m->hotkey[h] = v && *v ? hotkey_parse(v, &m->hk_mod[h]) : k_hk_def[h];
        snprintf(k, sizeof(k), "hkpad.%s", k_hk_name[h]);
        const char *pv = cfg_get(global, k);
        m->hk_pad[h] = hkpad_code(pv ? pv : k_hkp_def[h]);
    }
    m->ff_speed = (unsigned)SDL_clamp(cfg_int(global, "ff.speed", IM_FF_SPEED), 2, 16);
    for (int s = 0; s < 2; s++) {
        const char *v = im_stick_value(game, global, s, IM_SK_DEADZONE);
        m->deadzone[s] = (v ? atoi(v) : 5) / 100.0f;
        v = im_stick_value(game, global, s, IM_SK_ANTIDZ);
        m->stick_antidz[s] = (v ? atoi(v) : 0) / 100.0f;
        v = im_stick_value(game, global, s, IM_SK_RANGE);
        m->stick_range[s] = (v ? atoi(v) : 100) / 100.0f;
        v = im_stick_value(game, global, s, IM_SK_SHAPE);
        m->stick_round[s] = !v || strcmp(v, "square");
        m->curve_on[s] = im_stick_curve(game, global, s, m->curve[s]);
    }
    m->linvert = invert_bits(game, global, "stick.linvert");
    m->rinvert = invert_bits(game, global, "stick.rinvert");
    const Config *td = game && cfg_get(game, "trigger.deadzone") ? game : global;
    m->trigger_dz = cfg_int(td, "trigger.deadzone", 10) / 100.0f;
    const Config *tf = game && cfg_get(game, "trigger.full") ? game : global;
    m->trigger_full = cfg_int(tf, "trigger.full", 100) / 100.0f;
    const Config *pa = game && cfg_get(game, "press.amount") ? game : global;
    m->press_amount = cfg_int(pa, "press.amount", 50) / 100.0f;
    /* rumble: on (1), off (0) or its strength in percent (#543), the game's
     * over the global */
    const Config *rc = game && cfg_get(game, "rumble") ? game : global;
    const char *rv = cfg_get(rc, "rumble");
    m->rumble = cfg_bool(rc, "rumble", true);
    m->rumble_gain = !m->rumble ? 0.0f : !rv || !strcmp(rv, "1") || !strcmp(rv, "on") || !strcmp(rv, "true")
                                             ? 1.0f
                                             : SDL_clamp(atoi(rv), 0, 300) / 100.0f;
    m->dc_pause = cfg_bool(global, "pad.dcpause", true);
#ifdef XBASED_UWP
    m->bg_ignore = false;   /* (the Xbox: the app is always the one in front) */
#else
    m->bg_ignore = cfg_bool(global, "pad.bgignore", false);
#endif
    im_set_face(global);
    const Config *ms = game && cfg_get(game, "mouse.stick") ? game : global;
    const char *stick = cfg_get(ms, "mouse.stick");
    m->mouse_stick = !stick ? 0 : !strcmp(stick, "left") ? 1 : !strcmp(stick, "right") ? 2 : 0;
    const Config *mv = game && cfg_get(game, "mouse.sens") ? game : global;
    m->mouse_sens = cfg_int(mv, "mouse.sens", 100) / 100.0f;
    /* the light guns' sights: none with a real gun working as a mouse */
    const Config *gs = game && cfg_get(game, "gun.sight") ? game : global;
    const char *sight = cfg_get(gs, "gun.sight");
    m->gun_sight = !sight ? 2 : !strcmp(sight, "off") ? 0 : !strcmp(sight, "stick") ? 1 : 2;
    /* a stick aiming a light gun: it moves the sight (move), or points at
     * the spot, the frame's middle at rest (point, xbased.ini only, #771) */
    const Config *ga = game && cfg_get(game, "gun.aim") ? game : global;
    const char *aim = cfg_get(ga, "gun.aim");
    m->gun_point = aim && !strcmp(aim, "point");
}

static bool g_face_swap;

void im_set_face(const Config *global)
{
    const char *v = cfg_get(global, "pad.face");
    g_face_swap = v && !strcmp(v, "nintendo");
}

int im_face(int b)
{
    if (!g_face_swap) {
        return b;
    }
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return SDL_GAMEPAD_BUTTON_EAST;
    case SDL_GAMEPAD_BUTTON_EAST: return SDL_GAMEPAD_BUTTON_SOUTH;
    case SDL_GAMEPAD_BUTTON_WEST: return SDL_GAMEPAD_BUTTON_NORTH;
    case SDL_GAMEPAD_BUTTON_NORTH: return SDL_GAMEPAD_BUTTON_WEST;
    default: return b;
    }
}

static float pad_value(SDL_Gamepad *g, int pad)
{
    if (!g || !pad) {
        return 0;
    }
    if (pad < 1000) {
        return SDL_GetGamepadButton(g, (SDL_GamepadButton)im_face(pad - 1)) ? 1.0f : 0.0f;
    }
    const float v = SDL_GetGamepadAxis(g, (SDL_GamepadAxis)((pad - 1000) / 2)) / 32767.0f;
    return (pad & 1) ? (v < 0 ? -v : 0) : (v > 0 ? v : 0);
}

/* How hard a button of a controller that reports it is pressed, 0..1 (-1:
 * no such reading): the DualShock 3's face buttons, shoulders and d-pad are
 * pressure sensitive as the Duke's face buttons are, and SDL's PS3 drivers
 * give their pressure as ten axes after the six, in the order of the
 * buttons' enumeration (SDL_hidapi_ps3.c: sixteen axes, no other count).
 * Only while the button is down: a driver whose extra axes rest at their
 * centre would have every button half pressed. A clone that reports none (0
 * while pressed) is the button's press. Their eleven buttons too: DsHidMini's
 * SDF mode, read as a plain joystick, has seventeen and its own order. */
static float pad_pressure(SDL_Gamepad *g, int button)
{
    static const signed char k_axis[SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1] = {
        [SDL_GAMEPAD_BUTTON_SOUTH] = 6, [SDL_GAMEPAD_BUTTON_EAST] = 7, [SDL_GAMEPAD_BUTTON_WEST] = 8,
        [SDL_GAMEPAD_BUTTON_NORTH] = 9, [SDL_GAMEPAD_BUTTON_LEFT_SHOULDER] = 10,
        [SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER] = 11, [SDL_GAMEPAD_BUTTON_DPAD_UP] = 12,
        [SDL_GAMEPAD_BUTTON_DPAD_DOWN] = 13, [SDL_GAMEPAD_BUTTON_DPAD_LEFT] = 14,
        [SDL_GAMEPAD_BUTTON_DPAD_RIGHT] = 15};
#ifdef __APPLE__
    const float og = og_pad_pressure(g, button);
    if (og >= 0) {
        return og;
    }
#endif
    if (!g || button < 0 || button > SDL_GAMEPAD_BUTTON_DPAD_RIGHT || !k_axis[button] ||
        SDL_GetGamepadType(g) != SDL_GAMEPAD_TYPE_PS3) {
        return -1;
    }
    SDL_Joystick *j = SDL_GetGamepadJoystick(g);
    if (!j || SDL_GetNumJoystickAxes(j) != 16 || SDL_GetNumJoystickButtons(j) != 11) {
        return -1;
    }
    if (!SDL_GetGamepadButton(g, (SDL_GamepadButton)button)) {
        return 0;
    }
    const float v = (SDL_GetJoystickAxis(j, k_axis[button]) + 32768) / 65535.0f;
    return v > 0.02f ? v : 1.0f;
}

/* An original Xbox pad (the Duke, the Controller S) on Linux's xpad driver
 * reports black and white as BTN_C and BTN_Z, which SDL's gamepad mapping
 * leaves out; SDL numbers the joystick's buttons in evdev code order (A 0,
 * B 1, C 2, X 3, Y 4, Z 5), so they are its raw buttons 2 and 5. Read as
 * well as the mapped ones, on those pads only (#286). */
#ifdef __linux__
static bool is_duke(SDL_Gamepad *g)
{
    if (!g || SDL_GetGamepadVendor(g) != 0x045e) {
        return false;
    }
    const Uint16 pr = SDL_GetGamepadProduct(g);
    if (pr != 0x0202 && pr != 0x0285 && pr != 0x0287 && pr != 0x0289) {
        return false;
    }
    SDL_Joystick *j = SDL_GetGamepadJoystick(g);
    return j && SDL_GetNumJoystickButtons(j) >= 6;
}
#endif

static bool duke_bw(SDL_Gamepad *g, bool black)
{
#ifdef __linux__
    return is_duke(g) && SDL_GetJoystickButton(SDL_GetGamepadJoystick(g), black ? 2 : 5);
#else
    (void)g;
    (void)black;
    return false;
#endif
}

int im_duke_bw_shoulder(SDL_JoystickID id, int raw)
{
#ifdef __linux__
    if ((raw == 2 || raw == 5) && is_duke(SDL_GetGamepadFromID(id))) {
        return raw == 5 ? SDL_GAMEPAD_BUTTON_LEFT_SHOULDER : SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;
    }
#else
    (void)id;
    (void)raw;
#endif
    return -1;
}

/* A stick as the game gets it. The dead zone is a circle around the centre,
 * not a band along each axis (that cut diagonals), and round (the default)
 * gives what the stick does, as the console would: full on an axis pushed
 * straight, and on a diagonal a little past the circle, where a controller's
 * stick still goes (an Xbox Series one's reads some 0.8 on each axis there).
 * Games were made for that: cut at the circle, 0.71, Ed, Edd n Eddy's
 * characters walked on diagonals and only ran straight (#917). It ends at
 * IM_STICK_PAST, for keys and sticks that do give the square's corners.
 * Square stretches the circle onto the square, full on both axes at any
 * angle, and a half push with it: Halo 2's aim, as fast on a full diagonal
 * either way, is over five times as fast on a half one. The range scales the
 * result, for a stick that doesn't reach its edge (above 100%) or games too
 * quick to it (below). */
void im_stick(float x, float y, float dz, float antidz, float range, bool round, float *ox, float *oy)
{
    im_stick_c(x, y, dz, antidz, range, round, NULL, ox, oy);
}

void im_stick_c(float x, float y, float dz, float antidz, float range, bool round, const float *curve, float *ox,
                float *oy)
{
    const float r = sqrtf(x * x + y * y);
    *ox = *oy = 0;
    if (r <= dz || r <= 0) {
        return;
    }
    float len = (r - dz) / (1 - dz);
    const float past = !round || len <= 1 ? 1 : len < IM_STICK_PAST ? len : IM_STICK_PAST;
    len = len > 1 ? 1 : len;
    if (curve) {
        /* the response curve: straight lines through 0, its four points
         * and the end (#356) */
        const float at[6] = {0, curve[0], curve[1], curve[2], curve[3], 1};
        const int i = len >= 1 ? 4 : (int)(len * 5);
        const float f = len * 5 - (float)i;
        len = at[i] + (at[i + 1] - at[i]) * f;
    }
    /* the anti dead zone: past its own dead zone the stick starts at antidz,
     * not at 0, so a game's dead zone of that size is crossed at once (many
     * Xbox games ignore the first quarter or more of the travel themselves,
     * made for the Duke's loose sticks) */
    len = (antidz + len * (1 - antidz)) * range * past;
    const float ux = x / r, uy = y / r;
    const float m = round ? 1 : fabsf(ux) > fabsf(uy) ? fabsf(ux) : fabsf(uy);
    const float sx = ux / m * len, sy = uy / m * len;
    *ox = sx > 1 ? 1 : sx < -1 ? -1 : sx;
    *oy = sy > 1 ? 1 : sy < -1 ? -1 : sy;
}

/* A worn trigger that stops short of its end still reaches 255 (full), and
 * the travel past the dead zone is spread over the whole range, not cut off
 * (the old fixed 10% jumped from 0 to 26). Keys give 1, a full press. */
float im_trigger(float a, float dz, float full)
{
    if (a <= dz) {
        return 0;
    }
    if (full <= dz || a >= full) {
        return 1;
    }
    return (a - dz) / (full - dz);
}

static void stick(const ImMap *m, int s, float xpos, float xneg, float ypos, float yneg, uint8_t inv, int16_t *ox,
                  int16_t *oy)
{
    float x, y;
    im_stick_c(xpos - xneg, ypos - yneg, m->deadzone[s], m->stick_antidz[s], m->stick_range[s], m->stick_round[s],
               m->curve_on[s] ? m->curve[s] : NULL, &x, &y);
    *ox = (int16_t)((inv & 1 ? -x : x) * 32767);
    *oy = (int16_t)((inv & 2 ? -y : y) * 32767);
}

/* The mouse (im_mouse_move, im_mouse_buttons): the moves since the last
 * read, and the buttons down; the window's thread only. */
static struct {
    float dx, dy;                   /* moved since the last read */
    float sx, sy;                   /* the speed, smoothed (pixels a second) */
    uint32_t buttons;
    bool held;
    uint64_t last_ns;
} g_mouse;

void im_mouse_move(float dx, float dy)
{
    if (g_mouse.held) {
        g_mouse.dx += dx;
        g_mouse.dy += dy;
    }
}

/* the mouse as a wheel's steering: moved sideways it turns, and stays
 * turned as a wheel does (-1..1) */
static float g_msteer;

void im_mouse_buttons(uint32_t mask, bool held)
{
    g_mouse.held = held;
    g_mouse.buttons = held ? mask : 0;
    if (!held) {
        g_mouse.dx = g_mouse.dy = g_mouse.sx = g_mouse.sy = 0;
        g_msteer = 0;
    }
}

/* The mouse as a stick (#255). A stick tells a game where it is, a mouse
 * how far it moved: the moves since the last read over the time since are
 * its speed, smoothed over ~30 ms (reads come at the window's pace, the
 * moves in bursts), and the stick is pushed in proportion, full at 2000
 * pixels a second at 100% (a brisk turn), back at the centre as it stops.
 * The anti dead zone and the range then apply as to a stick: games turn
 * the stick with dead zones and curves of their own, which the anti dead
 * zone crosses. */
#define MOUSE_FULL_PPS 2000.0f
#define MOUSE_TAU_S 0.03f

static bool mouse_stick(const ImMap *m, float *ox, float *oy)
{
    const uint64_t now = SDL_GetTicksNS();
    float dt = g_mouse.last_ns ? (float)((now - g_mouse.last_ns) / 1e9) : 0.016f;
    g_mouse.last_ns = now;
    dt = dt < 0.001f ? 0.001f : dt > 0.1f ? 0.1f : dt;
    const float k = 1.0f - expf(-dt / MOUSE_TAU_S);
    g_mouse.sx += (g_mouse.dx / dt - g_mouse.sx) * k;
    g_mouse.sy += (g_mouse.dy / dt - g_mouse.sy) * k;
    g_mouse.dx = g_mouse.dy = 0;
    const float full = MOUSE_FULL_PPS / (m->mouse_sens > 0.05f ? m->mouse_sens : 0.05f);
    float x = g_mouse.sx / full, y = -g_mouse.sy / full;   /* the screen's down, the stick's up */
    const float r = sqrtf(x * x + y * y);
    if (r < 0.01f) {
        return false;
    }
    const int s = m->mouse_stick == 1 ? 0 : 1;     /* the stick it moves: that one's settings */
    im_stick(x, y, 0, m->stick_antidz[s], m->stick_range[s], m->stick_round[s], ox, oy);
    return true;
}

/* a Duke's input as a pad's element gives it */
static float elem_value(const ImMap *m, SDL_Gamepad *pad, int i, int pe)
{
    float pv = pad_value(pad, pe);
    if (i >= IM_A && i <= IM_WHITE && pe > 0 && pe < 1000) {
        /* the Duke's pressure-sensitive buttons: a controller's own pressure */
        const float pr = pad_pressure(pad, im_face(pe - 1));
        pv = pr >= 0 ? pr : pv;
    } else if (i >= IM_A && i <= IM_WHITE && (pe - 1000) / 2 >= SDL_GAMEPAD_AXIS_LEFT_TRIGGER) {
        /* ... or a trigger's travel, as the triggers take it */
        pv = im_trigger(pv, m->trigger_dz, m->trigger_full);
    }
    return pv;
}

void im_read_mouse(const ImMap *m, int p, const bool *keys, SDL_Gamepad *pad, bool mouse, ImPad *out)
{
    float v[IM_INPUTS];
    for (int i = 0; i < IM_INPUTS; i++) {
        const SDL_Keycode k = m->key[p][i];
        float kv = 0;
        if (k & IM_KEY_MOUSE) {
            kv = mouse && (g_mouse.buttons & SDL_BUTTON_MASK(k & 7u)) ? 1.0f : 0.0f;
        } else if (keys && k) {
            const SDL_Scancode sc = SDL_GetScancodeFromKey(k, NULL);
            kv = keys[sc] ? 1.0f : 0.0f;
        }
        float pv = elem_value(m, pad, i, m->pad[p][i]);
        if (m->pad2[p][i]) {
            /* the second element (#760): the one pressed further */
            pv = fmaxf(pv, elem_value(m, pad, i, m->pad2[p][i]));
        }
        if ((i == IM_BLACK || i == IM_WHITE) && pv < 1 && duke_bw(pad, i == IM_BLACK)) {
            pv = 1;
        }
        v[i] = kv > pv ? kv : pv;
    }
    memset(out, 0, sizeof(*out));
    static const int k_bits[] = {IM_DUP, IM_DDOWN, IM_DLEFT, IM_DRIGHT, IM_START, IM_BACK, IM_LS, IM_RS};
    for (int b = 0; b < 8; b++) {
        if (v[k_bits[b]] > 0.5f) {
            out->buttons |= (uint16_t)(1u << b);
        }
    }
    for (int i = 0; i < 8; i++) {
        float a = v[IM_A + i];
        if (IM_A + i == IM_LT || IM_A + i == IM_RT) {
            a = im_trigger(a, m->trigger_dz, m->trigger_full);
            out->analog[i] = (uint8_t)(a >= 1 ? 255 : a * 255);
            continue;
        }
        out->analog[i] = (uint8_t)(a >= 1 ? 255 : a <= 0.1f ? 0 : a * 255);
        if (v[IM_PRESS] > 0.5f && out->analog[i]) {
            /* the pressure modifier held: a lighter press, never none */
            const float q = out->analog[i] * m->press_amount;
            out->analog[i] = (uint8_t)(q < 1 ? 1 : q);
        }
    }
    stick(m, 0, v[IM_LRIGHT], v[IM_LLEFT], v[IM_LUP], v[IM_LDOWN], m->linvert, &out->lx, &out->ly);
    stick(m, 1, v[IM_RRIGHT], v[IM_RLEFT], v[IM_RUP], v[IM_RDOWN], m->rinvert, &out->rx, &out->ry);
    float mx, my;
    if (mouse && m->mouse_stick && mouse_stick(m, &mx, &my)) {
        /* the mouse moving: its stick, the axes turned over as the stick's */
        const uint8_t inv = m->mouse_stick == 1 ? m->linvert : m->rinvert;
        int16_t *sx = m->mouse_stick == 1 ? &out->lx : &out->rx, *sy = m->mouse_stick == 1 ? &out->ly : &out->ry;
        *sx = (int16_t)((inv & 1 ? -mx : mx) * 32767);
        *sy = (int16_t)((inv & 2 ? -my : my) * 32767);
    }
}

/* The mouse across this many pixels at 100% turns the wheel lock to lock */
#define MOUSE_STEER_PX 1200.0f

void im_wheel_inputs(const ImMap *m, int p, int wheel, const bool *keys, SDL_Gamepad *pad, bool mouse,
                     float v[IW_INPUTS], float *steer)
{
    int mi = -1;
    if (wheel >= 0) {
        char model[16];
        wh_model(wheel, model, sizeof(model));
        for (int i = 0; i < m->nwm; i++) {
            if (!strcmp(m->wm_model[i], model)) {
                mi = i;
            }
        }
    }
    float wv[IW_INPUTS];
    for (int i = 0; i < IW_INPUTS; i++) {
        const SDL_Keycode k = m->wkey[p][i];
        float kv = 0;
        if (k & IM_KEY_MOUSE) {
            kv = mouse && (g_mouse.buttons & SDL_BUTTON_MASK(k & 7u)) ? 1.0f : 0.0f;
        } else if (keys && k) {
            kv = keys[SDL_GetScancodeFromKey(k, NULL)] ? 1.0f : 0.0f;
        }
        const int pe = m->wpad[p][i];
        float pv = pad_value(pad, pe);
        if (pe >= 1000 && (pe - 1000) / 2 >= SDL_GAMEPAD_AXIS_LEFT_TRIGGER) {
            pv = im_trigger(pv, m->trigger_dz, m->trigger_full);
        }
        v[i] = kv > pv ? kv : pv;
        const int code = wheel < 0 ? 0 : mi >= 0 && m->wm_src[mi][i] >= 0 ? m->wm_src[mi][i] : wh_default(wheel, i);
        wv[i] = wh_value(wheel, code);
    }
    /* the steering: a stick's past the left stick's dead zone, a wheel's at
     * its degrees for a full turn, the mouse's where it was turned to */
    float s = v[IW_STEER_R] - v[IW_STEER_L];
    const float dz = m->deadzone[0], as = fabsf(s);
    s = as <= dz ? 0 : copysignf((as - dz) / (1 - dz), s);
    if (wheel >= 0) {
        const int deg = mi >= 0 ? m->wm_deg[mi] : 270;
        const float w = (wv[IW_STEER_R] - wv[IW_STEER_L]) * (float)wh_range(wheel) / (float)deg;
        s = fabsf(w) > fabsf(s) ? w : s;
    }
    if (mouse) {
        const float sens = m->mouse_sens > 0.05f ? m->mouse_sens : 0.05f;
        g_msteer += g_mouse.dx * 2 / (MOUSE_STEER_PX / sens);
        g_msteer = g_msteer > 1 ? 1 : g_msteer < -1 ? -1 : g_msteer;
        g_mouse.dx = g_mouse.dy = 0;
        if (fabsf(s) < 0.01f) {
            s = g_msteer;   /* (keys turning: theirs, the mouse's back as they're let go) */
        }
    }
    *steer = s > 1 ? 1 : s < -1 ? -1 : s;
    for (int i = 0; i < IW_INPUTS; i++) {
        v[i] = wv[i] > v[i] ? wv[i] : v[i];
    }
}

void im_read_wheel(const ImMap *m, int p, int wheel, const bool *keys, SDL_Gamepad *pad, bool mouse, ImPad *out)
{
    float v[IW_INPUTS], s;
    im_wheel_inputs(m, p, wheel, keys, pad, mouse, v, &s);
    memset(out, 0, sizeof(*out));
    out->lx = (int16_t)(s * 32767);
    /* A B X Y Black White, the gears on B (up) and X (down) as Forza and
     * the wheel's games set them; the pedals on the triggers */
    const float an[8] = {v[IW_A], fmaxf(v[IW_B], v[IW_GEAR_UP]), fmaxf(v[IW_X], v[IW_GEAR_DOWN]), v[IW_Y],
                         v[IW_BLACK], v[IW_WHITE], v[IW_BRAKE], v[IW_GAS]};
    for (int i = 0; i < 8; i++) {
        out->analog[i] = (uint8_t)(an[i] >= 1 ? 255 : i < 6 && an[i] <= 0.1f ? 0 : an[i] * 255);
    }
    static const int k_bits[6] = {IW_UP, IW_DOWN, IW_LEFT, IW_RIGHT, IW_START, IW_BACK};
    for (int b = 0; b < 6; b++) {
        if (v[k_bits[b]] > 0.5f) {
            out->buttons |= (uint16_t)(1u << b);
        }
    }
}

/* ---- the Steel Battalion controller at play (#373) ------------------------------- */

typedef struct SbcRun {
    uint64_t prev;      /* the inputs down at the last read */
    uint8_t switches;   /* bit n: ISB_FILTER + n up */
    int8_t gear;
    uint8_t tuner;
} SbcRun;
static SbcRun g_sbr[4] = {{0, 0, -1, 0}, {0, 0, -1, 0}, {0, 0, -1, 0}, {0, 0, -1, 0}};

/* a lever's two ways (-1..1) past a dead zone */
static float lever(float neg, float pos, float dz)
{
    const float v = pos - neg, a = fabsf(v);
    return a <= dz ? 0 : copysignf(fminf(1.0f, (a - dz) / (1 - dz)), v);
}

/* an input's value from its key (or mouse button) and its gamepad element */
static float sbc_input(const ImMap *m, int p, const bool *keys, SDL_Gamepad *pad, bool mouse, int i)
{
    const SDL_Keycode k = m->skey[p][i];
    float kv = 0;
    if (k & IM_KEY_MOUSE) {
        kv = mouse && (g_mouse.buttons & SDL_BUTTON_MASK(k & 7u)) ? 1.0f : 0.0f;
    } else if (keys && k) {
        kv = keys[SDL_GetScancodeFromKey(k, NULL)] ? 1.0f : 0.0f;
    }
    const int pe = m->spad[p][i];
    float pv = pad_value(pad, pe);
    if (pe >= 1000 && (pe - 1000) / 2 >= SDL_GAMEPAD_AXIS_LEFT_TRIGGER) {
        pv = im_trigger(pv, m->trigger_dz, m->trigger_full);
    }
    return kv > pv ? kv : pv;
}

/* ---- a light gun at play ---------------------------------------------------------- */

void im_gun_inputs(const ImMap *m, int p, const bool *keys, SDL_Gamepad *pad, uint32_t mouse, float v[IG_INPUTS])
{
    for (int i = 0; i < IG_INPUTS; i++) {
        const SDL_Keycode k = m->gkey[p][i];
        float kv = 0;
        if (k & IM_KEY_MOUSE) {
            kv = mouse & SDL_BUTTON_MASK(k & 7u) ? 1.0f : 0.0f;
        } else if (keys && k) {
            kv = keys[SDL_GetScancodeFromKey(k, NULL)] ? 1.0f : 0.0f;
        }
        const int pe = m->gpad[p][i];
        float pv = pad_value(pad, pe);
        if (pe >= 1000 && (pe - 1000) / 2 >= SDL_GAMEPAD_AXIS_LEFT_TRIGGER) {
            pv = im_trigger(pv, m->trigger_dz, m->trigger_full);
        }
        v[i] = kv > pv ? kv : pv;
    }
}

bool im_sbc_held(const ImMap *m, int p, const bool *keys, SDL_Gamepad *pad, bool mouse, int input)
{
    return input >= 0 && input < ISB_INPUTS && sbc_input(m, p, keys, pad, mouse, input) > 0.5f;
}

void im_read_sbc(const ImMap *m, int p, const bool *keys, SDL_Gamepad *pad, bool mouse, uint64_t extra,
                 NcSbcState *out, uint64_t *down)
{
    float v[ISB_INPUTS];
    uint64_t held = 0;
    for (int i = 0; i < ISB_INPUTS; i++) {
        v[i] = sbc_input(m, p, keys, pad, mouse, i);
        if (extra >> i & 1) {
            v[i] = 1;
        }
        if (v[i] > 0.5f) {
            held |= 1ull << i;
        }
    }
    SbcRun *r = &g_sbr[p & 3];
    const uint64_t pressed = held & ~r->prev;
    r->prev = held;
    for (int i = ISB_FILTER; i <= ISB_VT; i++) {
        if (pressed >> i & 1) {
            r->switches ^= (uint8_t)(1u << (i - ISB_FILTER));
        }
    }
    /* the gear lever: R, N, 1 to 5, a step a press */
    if (pressed >> ISB_GEAR_UP & 1) {
        r->gear = r->gear == -2 ? -1 : r->gear == -1 ? 1 : r->gear < 5 ? r->gear + 1 : 5;
    }
    if (pressed >> ISB_GEAR_DOWN & 1) {
        r->gear = r->gear == 1 ? -1 : r->gear == -1 ? -2 : r->gear > 1 ? r->gear - 1 : r->gear;
    }
    if (pressed >> ISB_TUNER_LEFT & 1) {
        r->tuner = (uint8_t)((r->tuner + 15) & 15);
    }
    if (pressed >> ISB_TUNER_RIGHT & 1) {
        r->tuner = (uint8_t)((r->tuner + 1) & 15);
    }
    memset(out, 0, sizeof(*out));
    const uint64_t buttons = held & ((1ull << ISB_BUTTONS) - 1) & ~(0x1full << ISB_FILTER);
    out->buttons = buttons | (uint64_t)r->switches << ISB_FILTER;
    /* the levers: the aiming lever as the right stick takes it (the
     * mouse's moves push it), the rotation lever as the left one */
    float ax = lever(v[ISB_AIM_LEFT], v[ISB_AIM_RIGHT], m->deadzone[1]);
    float ay = lever(v[ISB_AIM_UP], v[ISB_AIM_DOWN], m->deadzone[1]);
    float mx, my;
    if (mouse && mouse_stick(m, &mx, &my)) {
        ax = mx;
        ay = -my;
    }
    out->aim_x = (uint8_t)(128 + (int)lroundf(ax * 127));
    out->aim_y = (uint8_t)(128 + (int)lroundf(ay * 127));
    out->rotation = (int16_t)(lever(v[ISB_ROT_LEFT], v[ISB_ROT_RIGHT], m->deadzone[0]) * 32767);
    out->sight_x = (int16_t)((v[ISB_SIGHT_RIGHT] - v[ISB_SIGHT_LEFT]) * 32767);
    out->sight_y = (int16_t)((v[ISB_SIGHT_DOWN] - v[ISB_SIGHT_UP]) * 32767);
    out->pedal[0] = (uint16_t)(v[ISB_SLIDE] * 65535);
    out->pedal[1] = (uint16_t)(v[ISB_BRAKE] * 65535);
    out->pedal[2] = (uint16_t)(v[ISB_ACCEL] * 65535);
    out->tuner = r->tuner;
    out->gear = r->gear;
    *down = held;
}

void im_sbc_seed(int p, uint8_t switches, int gear, int tuner)
{
    SbcRun *r = &g_sbr[p & 3];
    r->switches = switches & 0x1f;
    r->gear = (int8_t)gear;
    r->tuner = (uint8_t)(tuner & 15);
}

void im_sbc_status(int p, uint8_t *switches, int *gear, int *tuner)
{
    const SbcRun *r = &g_sbr[p & 3];
    *switches = r->switches;
    *gear = r->gear;
    *tuner = r->tuner;
}

/* ---- the modes at play (#543) ---------------------------------------------------- */

/* A held button's taps: down this long, then up as long before the next,
 * so a game reading its pad at 30 or even 20 a second sees each one. */
#define TAP_MS 70

typedef struct ModeState {
    bool phys;          /* the button as pressed */
    bool latched;       /* toggle: held for the game */
    uint8_t taps;       /* hold: taps to give */
    bool tap_down;      /* ... the one being given, down (else the gap after it) */
    uint64_t tap_at;    /* ... since */
} ModeState;
static ModeState g_mode[4][IM_MODES];

/* the button's state in io: pressed (analog past a light press, a bit set),
 * with some slack on the way up so a press held at the edge doesn't flicker */
/* (Start, Back, the sticks' clicks and the d-pad: ImPad's bits) */
static const int k_mode_bit[IM_MODES] = {-1, -1, -1, -1, -1, -1, -1, -1, 4, 5, 6, 7, 0, 1, 2, 3};

static bool mode_pressed(const ImPad *io, int input, bool was)
{
    if (input < 8) {
        return io->analog[input] > (was ? 12 : 30);
    }
    return (io->buttons >> k_mode_bit[input]) & 1;
}

static void mode_set(ImPad *io, int input, bool down)
{
    if (input < 8) {
        io->analog[input] = down ? 255 : 0;
    } else if (down) {
        io->buttons |= (uint16_t)(1u << k_mode_bit[input]);
    } else {
        io->buttons &= (uint16_t)~(1u << k_mode_bit[input]);
    }
}

void im_apply_modes(const ImMap *m, int p, ImPad *io, uint64_t now_ms)
{
    if (p < 0 || p > 3) {
        return;
    }
    for (int i = 0; i < IM_MODES; i++) {
        const int mode = m->mode[p][i];
        ModeState *s = &g_mode[p][i];
        const bool down = mode_pressed(io, i, s->phys);
        const bool pressed = down && !s->phys, released = !down && s->phys;
        s->phys = down;
        if (mode == IM_MODE_TOGGLE) {
            s->taps = 0;
            if (pressed) {
                s->latched = !s->latched;
            }
            mode_set(io, i, s->latched);
            continue;
        }
        s->latched = false;
        if (mode != IM_MODE_HOLD) {
            s->taps = 0;
            continue;
        }
        if ((pressed || released) && s->taps < 4) {
            s->taps++;
        }
        if (s->taps && !s->tap_down && now_ms - s->tap_at >= TAP_MS) {
            s->tap_down = true;     /* the next tap */
            s->tap_at = now_ms;
        } else if (s->tap_down && now_ms - s->tap_at >= TAP_MS) {
            s->tap_down = false;    /* its gap */
            s->tap_at = now_ms;
            s->taps--;
        }
        mode_set(io, i, s->tap_down);
    }
}

uint16_t im_rumble(const ImMap *m, uint16_t v)
{
    if (!m->rumble) {
        return 0;
    }
    const float g = (float)v * m->rumble_gain;
    return (uint16_t)(g >= 65535.0f ? 65535 : g);
}
