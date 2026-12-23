/*
 * xbased front end — steering wheels (wheel.h, #556).
 */
#include "native/app/ui/wheel.h"
#include "native/app/ui/i18n.h"
#include "native/core/nc.h"
#include "native/dev/usb.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WH_AXES 16

/* a wheel's own force: its effects */
enum { WF_SPRING, WF_DAMPER, WF_PUSH, WF_SHAKE, WF_N };
#define WF_SHAKE_PERIOD 60

typedef struct Wheel {
    SDL_Joystick *j;
    SDL_JoystickID id;
    uint64_t opened_ns;
    bool rested;                /* the axes' rest read (WH_REST_NS after opening, once it has reported) */
    int16_t rest[WH_AXES];
    int def[IW_INPUTS];         /* the defaults: SDL's gamepad mapping's, else the steering alone */
    bool known;
    /* wh_moved: what was down or pushed at its last call */
    uint32_t was_buttons;
    uint16_t was_axes;
    uint8_t was_hats[4];
    /* wh_force: its motor once opened, each effect (-1 none) as last sent */
    SDL_Haptic *h;
    bool h_tried;
    int fx[WF_N];
    SDL_HapticEffect e[WF_N];
} Wheel;
static Wheel g_wh[WH_MAX];
/* the other controllers a wheel's inputs can come from: neither a gamepad
 * nor a wheel, with an axis (pedals on a cable of their own, #801) */
static Wheel g_ex[WH_MAX];

/* The axes read for their rest this long after the wheel opens: a backend
 * whose first report is still on its way reads 0 for all of them before.
 * A wheel that reports only when something on it moves (vJoy, some on
 * Windows) reads 0 until then: its rest is read once it has. */
#define WH_REST_NS 150000000ull

static const char *const k_key[IW_INPUTS] = {"steerl", "steerr", "gas", "brake", "a", "b", "x", "y", "black",
                                             "white", "start", "back", "up", "down", "left", "right", "gearup",
                                             "geardown"};

const char *wh_input_key(int input)
{
    return input >= 0 && input < IW_INPUTS ? k_key[input] : "";
}

bool wh_is_wheel(SDL_JoystickID id)
{
    return SDL_GetJoystickTypeForID(id) == SDL_JOYSTICK_TYPE_WHEEL;
}

/* A gamepad binding's joystick element as a wheel's code (an axis: the
 * half the gamepad's takes, or for a trigger its whole travel) */
static int bind_code(const SDL_GamepadBinding *b, bool whole)
{
    switch (b->input_type) {
    case SDL_GAMEPAD_BINDTYPE_BUTTON:
        return 1 + b->input.button;
    case SDL_GAMEPAD_BINDTYPE_AXIS:
        if (whole) {
            return WH_AXIS + b->input.axis.axis * 4;
        }
        return WH_AXIS + b->input.axis.axis * 4 + (b->input.axis.axis_max < b->input.axis.axis_min ? 2 : 1);
    case SDL_GAMEPAD_BINDTYPE_HAT: {
        const int m = b->input.hat.hat_mask;
        const int d = m & SDL_HAT_UP ? 0 : m & SDL_HAT_RIGHT ? 1 : m & SDL_HAT_DOWN ? 2 : 3;
        return WH_HAT + b->input.hat.hat * 4 + d;
    }
    default:
        return 0;
    }
}

/* The defaults: a wheel SDL knows has a gamepad mapping, its wheel on the
 * left stick's X, its pedals on the triggers, its paddles on the shoulders
 * (the gears); one it doesn't, the steering on its first axis */
static void defaults(Wheel *w)
{
    memset(w->def, 0, sizeof(w->def));
    w->def[IW_STEER_L] = WH_AXIS + 2;
    w->def[IW_STEER_R] = WH_AXIS + 1;
    w->known = false;
    SDL_Gamepad *g = SDL_IsGamepad(w->id) ? SDL_OpenGamepad(w->id) : NULL;
    if (!g) {
        return;
    }
    int n = 0;
    SDL_GamepadBinding **b = SDL_GetGamepadBindings(g, &n);
    static const struct { int button, input; } k_btn[] = {
        {SDL_GAMEPAD_BUTTON_SOUTH, IW_A}, {SDL_GAMEPAD_BUTTON_EAST, IW_B}, {SDL_GAMEPAD_BUTTON_WEST, IW_X},
        {SDL_GAMEPAD_BUTTON_NORTH, IW_Y}, {SDL_GAMEPAD_BUTTON_START, IW_START}, {SDL_GAMEPAD_BUTTON_BACK, IW_BACK},
        {SDL_GAMEPAD_BUTTON_DPAD_UP, IW_UP}, {SDL_GAMEPAD_BUTTON_DPAD_DOWN, IW_DOWN},
        {SDL_GAMEPAD_BUTTON_DPAD_LEFT, IW_LEFT}, {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, IW_RIGHT},
        {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, IW_GEAR_UP}, {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, IW_GEAR_DOWN},
        {SDL_GAMEPAD_BUTTON_RIGHT_STICK, IW_BLACK}, {SDL_GAMEPAD_BUTTON_LEFT_STICK, IW_WHITE},
    };
    for (int i = 0; b && i < n; i++) {
        const SDL_GamepadBinding *x = b[i];
        if (x->output_type == SDL_GAMEPAD_BINDTYPE_AXIS) {
            const int a = x->output.axis.axis;
            if (a == SDL_GAMEPAD_AXIS_LEFTX) {
                const int c = bind_code(x, true);
                if (c >= WH_AXIS && c < WH_HAT) {
                    w->def[IW_STEER_L] = c + 2;
                    w->def[IW_STEER_R] = c + 1;
                }
            } else if (a == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) {
                w->def[IW_GAS] = bind_code(x, true);
            } else if (a == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) {
                w->def[IW_BRAKE] = bind_code(x, true);
            }
        } else if (x->output_type == SDL_GAMEPAD_BINDTYPE_BUTTON) {
            for (size_t k = 0; k < sizeof(k_btn) / sizeof(k_btn[0]); k++) {
                if (k_btn[k].button == x->output.button) {
                    w->def[k_btn[k].input] = bind_code(x, false);
                }
            }
        }
    }
    SDL_free(b);
    SDL_CloseGamepad(g);
    w->known = true;
}

static void rest_read(Wheel *w)
{
    if (w->rested || SDL_GetTicksNS() - w->opened_ns < WH_REST_NS) {
        return;
    }
    const int na = SDL_GetNumJoystickAxes(w->j);
    bool any = false;
    for (int a = 0; a < na && a < WH_AXES; a++) {
        w->rest[a] = SDL_GetJoystickAxis(w->j, a);
        any |= w->rest[a] != 0;
    }
    if (!any && na > 0) {
        return;                 /* no report from it yet */
    }
    w->rested = true;
    char line[160];
    int o = snprintf(line, sizeof(line), "%s \"%s\": axes at rest", w >= g_ex && w < g_ex + WH_MAX ? "controller" : "wheel",
                     SDL_GetJoystickName(w->j));
    for (int a = 0; a < na && a < WH_AXES && o < (int)sizeof(line) - 8; a++) {
        o += snprintf(line + o, sizeof(line) - (size_t)o, " %d", w->rest[a]);
    }
    nc_log("xbased-app", "%s", line);
}

/* The devices that aren't opened again: the ones looked at and not wanted,
 * and those that failed three times. The dashboard looks for new ones once a
 * second, and an open and close can take 60 ms: a gamepad on USB with a
 * second device of buttons alone had it stop for a moment every second
 * (#864). SDL gives a device plugged in again another id. */
#define NO_OPEN 32
static struct {
    SDL_JoystickID id;
    int left;
} g_no[NO_OPEN];
static unsigned g_no_next;

bool wh_may_open(SDL_JoystickID id)
{
    for (int i = 0; i < NO_OPEN; i++) {
        if (g_no[i].id == id) {
            return g_no[i].left > 0;
        }
    }
    return true;
}

void wh_not_opened(SDL_JoystickID id, bool unwanted)
{
    int i = 0;
    while (i < NO_OPEN && g_no[i].id != id) {
        i++;
    }
    if (i == NO_OPEN) {
        i = (int)(g_no_next++ % NO_OPEN);
        g_no[i].id = id;
        g_no[i].left = 3;
    }
    g_no[i].left = unwanted ? 0 : g_no[i].left - 1;
}

/* id opened among the other controllers if it is one and isn't yet */
static void extra_open(SDL_JoystickID id)
{
    if (SDL_IsGamepad(id) || !wh_may_open(id)) {
        return;
    }
    for (int k = 0; k < WH_MAX; k++) {
        if (g_ex[k].j && g_ex[k].id == id) {
            return;
        }
    }
    for (int k = 0; k < WH_MAX; k++) {
        Wheel *w = &g_ex[k];
        if (w->j) {
            continue;
        }
        w->j = SDL_OpenJoystick(id);
        if (!w->j) {
            wh_not_opened(id, false);
        } else if (SDL_GetNumJoystickAxes(w->j) < 1) {
            SDL_CloseJoystick(w->j);    /* (buttons alone: no pedals) */
            w->j = NULL;
            wh_not_opened(id, true);
        }
        if (w->j) {
            w->id = id;
            w->opened_ns = SDL_GetTicksNS();
            nc_log("xbased-app", "controller for wheels %d: \"%s\" (%04x:%04x, %d axes, %d buttons)", k + 1,
                   SDL_GetJoystickName(w->j), SDL_GetJoystickVendor(w->j), SDL_GetJoystickProduct(w->j),
                   SDL_GetNumJoystickAxes(w->j), SDL_GetNumJoystickButtons(w->j));
        }
        return;
    }
}

bool wh_sync(void)
{
    bool changed = false;
    for (int k = 0; k < WH_MAX; k++) {
        Wheel *w = &g_wh[k];
        if (w->j && !SDL_JoystickConnected(w->j)) {
            nc_log("xbased-app", "wheel \"%s\" unplugged", SDL_GetJoystickName(w->j));
            if (w->h) {
                SDL_CloseHaptic(w->h);
            }
            SDL_CloseJoystick(w->j);
            memset(w, 0, sizeof(*w));
            changed = true;
        }
    }
    for (int k = 0; k < WH_MAX; k++) {
        Wheel *w = &g_ex[k];
        if (w->j && !SDL_JoystickConnected(w->j)) {
            nc_log("xbased-app", "controller \"%s\" unplugged", SDL_GetJoystickName(w->j));
            SDL_CloseJoystick(w->j);
            memset(w, 0, sizeof(*w));
            changed = true;
        }
    }
    int n = 0;
    SDL_JoystickID *ids = SDL_GetJoysticks(&n);
    for (int i = 0; ids && i < n; i++) {
        if (!wh_is_wheel(ids[i])) {
            extra_open(ids[i]);
            continue;
        }
        bool open = !wh_may_open(ids[i]);
        for (int k = 0; k < WH_MAX && !open; k++) {
            open = g_wh[k].j && g_wh[k].id == ids[i];
        }
        for (int k = 0; k < WH_MAX && !open; k++) {
            Wheel *w = &g_wh[k];
            if (!w->j) {
                w->j = SDL_OpenJoystick(ids[i]);
                if (!w->j) {
                    wh_not_opened(ids[i], false);
                    break;
                }
                w->id = ids[i];
                w->opened_ns = SDL_GetTicksNS();
                defaults(w);
                nc_log("xbased-app", "wheel %d: \"%s\" (%04x:%04x, %d axes, %d buttons, %d hats%s)", k + 1,
                        SDL_GetJoystickName(w->j), SDL_GetJoystickVendor(w->j), SDL_GetJoystickProduct(w->j),
                        SDL_GetNumJoystickAxes(w->j), SDL_GetNumJoystickButtons(w->j), SDL_GetNumJoystickHats(w->j),
                        w->known ? ", SDL knows it" : "");
                open = changed = true;
            }
        }
    }
    SDL_free(ids);
    for (int k = 0; k < WH_MAX; k++) {
        if (g_wh[k].j) {
            rest_read(&g_wh[k]);
        }
        if (g_ex[k].j) {
            rest_read(&g_ex[k]);
        }
    }
    return changed;
}

/* the k-th open wheel's entry */
static Wheel *at(int k)
{
    for (int i = 0; i < WH_MAX; i++) {
        if (g_wh[i].j && k-- == 0) {
            return &g_wh[i];
        }
    }
    return NULL;
}

/* the k-th open other controller's entry */
static Wheel *at_ex(int k)
{
    for (int i = 0; i < WH_MAX; i++) {
        if (g_ex[i].j && k-- == 0) {
            return &g_ex[i];
        }
    }
    return NULL;
}

int wh_count(void)
{
    int n = 0;
    for (int i = 0; i < WH_MAX; i++) {
        n += g_wh[i].j != NULL;
    }
    return n;
}

SDL_Joystick *wh_joystick(int k)
{
    Wheel *w = at(k);
    return w ? w->j : NULL;
}

const char *wh_name(int k)
{
    Wheel *w = at(k);
    const char *n = w ? SDL_GetJoystickName(w->j) : NULL;
    return n ? n : "-";
}

void wh_model(int k, char *out, size_t n)
{
    Wheel *w = at(k);
    snprintf(out, n, "%04x_%04x", w ? SDL_GetJoystickVendor(w->j) : 0, w ? SDL_GetJoystickProduct(w->j) : 0);
}

bool wh_known(int k)
{
    Wheel *w = at(k);
    return w && w->known;
}

int wh_range(int k)
{
    /* lock to lock as they leave the box (their own software can narrow it) */
    static const struct { uint16_t vid, pid, deg; } k_range[] = {
        {0x046d, 0xc294, 200},  /* Logitech Driving Force / Formula EX */
        {0x046d, 0xca03, 240},  /* Momo Racing */
        {0x046d, 0xc295, 240},  /* Momo Force */
        {0x046d, 0xca04, 240},  /* Formula Vibration Feedback */
        {0x046d, 0xc293, 270},  /* WingMan Formula Force GP */
        {0x044f, 0xb65d, 270},  /* Thrustmaster (generic FFB wheel) */
        {0x044f, 0xb677, 1080}, /* T150 */
        {0x044f, 0xb66e, 1080}, /* T300RS */
        {0x044f, 0xb66f, 1080},
        {0x044f, 0xb66d, 1080},
        {0x044f, 0xb696, 900},  /* T248 */
        {0x044f, 0xb69a, 900},  /* T128 */
    };
    Wheel *w = at(k);
    if (!w) {
        return 900;
    }
    const uint16_t v = SDL_GetJoystickVendor(w->j), p = SDL_GetJoystickProduct(w->j);
    for (size_t i = 0; i < sizeof(k_range) / sizeof(k_range[0]); i++) {
        if (k_range[i].vid == v && k_range[i].pid == p) {
            return k_range[i].deg;
        }
    }
    return 900;     /* the Logitech G25 to G923, most of today's */
}

int wh_default(int k, int input)
{
    Wheel *w = at(k);
    return w && input >= 0 && input < IW_INPUTS ? w->def[input] : 0;
}

static float value_of(Wheel *w, int code)
{
    if (!w || code <= 0) {
        return 0;
    }
    rest_read(w);
    if (code < WH_AXIS) {
        return SDL_GetJoystickButton(w->j, code - 1) ? 1.0f : 0.0f;
    }
    if (code < WH_HAT) {
        const int a = (code - WH_AXIS) / 4, how = (code - WH_AXIS) % 4;
        const float v = SDL_GetJoystickAxis(w->j, a);
        if (how == 1) {
            return v > 0 ? v / 32767.0f : 0;
        }
        if (how == 2) {
            return v < 0 ? -v / 32768.0f : 0;
        }
        /* a pedal: from its rest, at an end of its axis (or its middle: a
         * pedal sharing an axis with the other), to the far end; up while
         * the wheel hasn't reported */
        if (!w->rested) {
            return 0;
        }
        const float r = a < WH_AXES ? w->rest[a] : -32768;
        const float t = fabsf(v - r) / (fabsf(r) > 16384 ? 65535.0f : 32767.0f);
        return t > 1 ? 1 : t < 0.02f ? 0 : t;
    }
    const int h = (code - WH_HAT) / 4, d = (code - WH_HAT) % 4;
    static const uint8_t k_bit[4] = {SDL_HAT_UP, SDL_HAT_RIGHT, SDL_HAT_DOWN, SDL_HAT_LEFT};
    return SDL_GetJoystickHat(w->j, h) & k_bit[d] ? 1.0f : 0.0f;
}

float wh_value(int k, int code)
{
    if (code >= WH_EXT) {
        return at(k) ? value_of(at_ex((code - WH_EXT) / WH_EXT_DEV), (code - WH_EXT) % WH_EXT_DEV) : 0;
    }
    return value_of(at(k), code);
}

static int moved_of(Wheel *w)
{
    if (!w) {
        return 0;
    }
    rest_read(w);
    int got = 0;
    const int nb = SDL_GetNumJoystickButtons(w->j);
    uint32_t buttons = 0;
    for (int b = 0; b < nb && b < 32; b++) {
        if (SDL_GetJoystickButton(w->j, b)) {
            buttons |= 1u << b;
            if (!(w->was_buttons >> b & 1) && !got) {
                got = 1 + b;
            }
        }
    }
    w->was_buttons = buttons;
    const int nh = SDL_GetNumJoystickHats(w->j);
    for (int h = 0; h < nh && h < 4; h++) {
        const uint8_t v = SDL_GetJoystickHat(w->j, h);
        static const uint8_t k_bit[4] = {SDL_HAT_UP, SDL_HAT_RIGHT, SDL_HAT_DOWN, SDL_HAT_LEFT};
        for (int d = 0; d < 4 && !got; d++) {
            if ((v & k_bit[d]) && !(w->was_hats[h] & k_bit[d])) {
                got = WH_HAT + h * 4 + d;
            }
        }
        w->was_hats[h] = v;
    }
    const int na = SDL_GetNumJoystickAxes(w->j);
    uint16_t axes = 0;
    for (int a = 0; a < na && a < WH_AXES; a++) {
        const int v = SDL_GetJoystickAxis(w->j, a), r = w->rested ? w->rest[a] : 0;
        /* a pedal (its rest at an end): pushed half its travel; the
         * steering or a shared axis (its rest in the middle): half a side */
        const bool pedal = abs(r) > 16384;
        const bool on = pedal ? abs(v - r) > 32767 : abs(v) > 16384;
        if (on) {
            axes |= (uint16_t)(1u << a);
            if (!(w->was_axes >> a & 1) && !got) {
                got = WH_AXIS + a * 4 + (pedal ? 0 : v > 0 ? 1 : 2);
            }
        }
    }
    w->was_axes = axes;
    return got;
}

int wh_moved(int k)
{
    if (!at(k)) {
        return 0;
    }
    int got = moved_of(at(k));
    for (int i = 0; at_ex(i); i++) {
        const int c = moved_of(at_ex(i));    /* (each one's state kept up: a held one isn't taken) */
        if (c && !got) {
            got = WH_EXT + i * WH_EXT_DEV + c;
        }
    }
    return got;
}

void wh_code_name(int code, char *out, size_t n)
{
    static const enum UiStr k_dir[4] = {S_DIR_UP, S_DIR_RIGHT, S_DIR_DOWN, S_DIR_LEFT};
    if (code >= WH_EXT) {
        const Wheel *x = at_ex((code - WH_EXT) / WH_EXT_DEV);
        const char *dn = x ? SDL_GetJoystickName(x->j) : NULL;
        char el[64];
        wh_code_name((code - WH_EXT) % WH_EXT_DEV, el, sizeof(el));
        snprintf(out, n, "%s %s", dn ? dn : "-", el);
        return;
    }
    if (code <= 0) {
        snprintf(out, n, "-");
    } else if (code < WH_AXIS) {
        snprintf(out, n, "%s %d", T(S_W_BUTTON), code);
    } else if (code < WH_HAT) {
        const int a = (code - WH_AXIS) / 4, how = (code - WH_AXIS) % 4;
        snprintf(out, n, "%s %d%s", T(S_W_AXIS), a + 1, how == 1 ? " +" : how == 2 ? " -" : "");
    } else {
        const int h = (code - WH_HAT) / 4, d = (code - WH_HAT) % 4;
        if (h) {
            snprintf(out, n, "%s %d %s", T(S_IN_DPAD), h + 1, T(k_dir[d]));
        } else {
            snprintf(out, n, "%s %s", T(S_IN_DPAD), T(k_dir[d]));
        }
    }
}

void wh_code_str(int code, char *out, size_t n)
{
    static const char k_d[4] = {'u', 'r', 'd', 'l'};
    if (code >= WH_EXT) {
        char el[16];
        wh_code_str((code - WH_EXT) % WH_EXT_DEV, el, sizeof(el));
        snprintf(out, n, "x%d%s", (code - WH_EXT) / WH_EXT_DEV, el);
        return;
    }
    if (code <= 0) {
        snprintf(out, n, "-");
    } else if (code < WH_AXIS) {
        snprintf(out, n, "b%d", code - 1);
    } else if (code < WH_HAT) {
        const int a = (code - WH_AXIS) / 4, how = (code - WH_AXIS) % 4;
        snprintf(out, n, "a%d%s", a, how == 1 ? "+" : how == 2 ? "-" : "");
    } else {
        snprintf(out, n, "h%d%c", (code - WH_HAT) / 4, k_d[(code - WH_HAT) % 4]);
    }
}

int wh_code_parse(const char *s)
{
    if (!s || !*s) {
        return -1;
    }
    if (!strcmp(s, "-")) {
        return 0;
    }
    if (s[0] == 'x' && s[1] >= '0' && s[1] < '0' + WH_MAX) {
        const int c = wh_code_parse(s + 2);
        return c > 0 ? WH_EXT + (s[1] - '0') * WH_EXT_DEV + c : -1;
    }
    char *e = NULL;
    const long v = strtol(s + 1, &e, 10);
    if (e == s + 1 || v < 0 || v > 255) {
        return -1;
    }
    switch (s[0]) {
    case 'b':
        return 1 + (int)v;
    case 'a':
        return WH_AXIS + (int)v * 4 + (*e == '+' ? 1 : *e == '-' ? 2 : 0);
    case 'h': {
        const char *d = strchr("urdl", *e);
        return *e && d ? WH_HAT + (int)v * 4 + (int)(d - "urdl") : -1;
    }
    default:
        return -1;
    }
}

/* Its force feedback opened and its effects made and running, at rest:
 * a spring and a damper around a center, a constant push and a shake, all
 * on the steering (SDL's steering axis). Tried once. */
static bool force_open(Wheel *w, int k)
{
    if (w->h || w->h_tried) {
        return w->h != NULL;
    }
    w->h_tried = true;
    static int sub;     /* the haptic subsystem: 1 up, -1 failed */
    if (!sub) {
        sub = SDL_InitSubSystem(SDL_INIT_HAPTIC) ? 1 : -1;
        if (sub < 0) {
            nc_log("xbased-app", "force feedback: %s", SDL_GetError());
        }
    }
    if (sub < 0) {
        return false;
    }
    /* SDL leaves a joystick it also maps as a gamepad to the gamepad's
     * rumble, but a wheel's motor is its haptic device all the same: that
     * check is off while it opens */
    SDL_SetHint("SDL2_COMPAT", "1");
    w->h = SDL_IsJoystickHaptic(w->j) ? SDL_OpenHapticFromJoystick(w->j) : NULL;
    SDL_ResetHint("SDL2_COMPAT");
    if (!w->h) {
        nc_log("xbased-app", "wheel %d: no force feedback (%s)", k + 1, SDL_GetError());
        return false;
    }
    static const struct { uint32_t type; const char *name; } k_fx[WF_N] = {
        {SDL_HAPTIC_SPRING, "spring"}, {SDL_HAPTIC_DAMPER, "damper"}, {SDL_HAPTIC_CONSTANT, "constant"},
        {SDL_HAPTIC_SINE, "sine"},
    };
    const uint32_t has = SDL_GetHapticFeatures(w->h);
    char got[64] = "";
    for (int i = 0; i < WF_N; i++) {
        SDL_HapticEffect *e = &w->e[i];
        memset(e, 0, sizeof(*e));
        w->fx[i] = -1;
        if (!(has & k_fx[i].type)) {
            continue;
        }
        e->type = (Uint16)k_fx[i].type;
        if (i == WF_SPRING || i == WF_DAMPER) {
            e->condition.direction.type = SDL_HAPTIC_STEERING_AXIS;
            e->condition.length = SDL_HAPTIC_INFINITY;
            e->condition.right_sat[0] = e->condition.left_sat[0] = 0xFFFF;
        } else if (i == WF_PUSH) {
            e->constant.direction.type = SDL_HAPTIC_STEERING_AXIS;
            e->constant.length = SDL_HAPTIC_INFINITY;
        } else {
            e->periodic.direction.type = SDL_HAPTIC_STEERING_AXIS;
            e->periodic.length = SDL_HAPTIC_INFINITY;
            e->periodic.period = WF_SHAKE_PERIOD;
        }
        w->fx[i] = SDL_CreateHapticEffect(w->h, e);
        if (w->fx[i] >= 0 && !SDL_RunHapticEffect(w->h, w->fx[i], SDL_HAPTIC_INFINITY)) {
            SDL_DestroyHapticEffect(w->h, w->fx[i]);
            w->fx[i] = -1;
        }
        if (w->fx[i] >= 0) {
            snprintf(got + strlen(got), sizeof(got) - strlen(got), "%s%s", got[0] ? ", " : "", k_fx[i].name);
        }
    }
    if (w->fx[WF_SPRING] < 0 && w->fx[WF_PUSH] < 0) {
        nc_log("xbased-app", "wheel %d: force feedback without a spring or a constant force (%s): rumble only", k + 1,
               SDL_GetError());
        SDL_CloseHaptic(w->h);
        w->h = NULL;
        return false;
    }
    nc_log("xbased-app", "wheel %d: force feedback (%s)", k + 1, got);
    return true;
}

static int16_t force_scale(int v, float gain)
{
    const float x = (float)v * gain;
    return (int16_t)(x > 32767.0f ? 32767 : x < -32767.0f ? -32767 : x);
}

/* an effect sent again if it changed */
static void force_put(Wheel *w, int i, const SDL_HapticEffect *e)
{
    if (w->fx[i] < 0 || !memcmp(&w->e[i], e, sizeof(*e))) {
        return;
    }
    w->e[i] = *e;
    if (!SDL_UpdateHapticEffect(w->h, w->fx[i], &w->e[i])) {
        static unsigned told;
        if (told++ < 8) {
            nc_log("xbased-app", "force feedback: effect %d: %s", i, SDL_GetError());
        }
    }
}

bool wh_force(int k, const NcWheelForce *f, float gain)
{
    Wheel *w = at(k);
    if (!w || ((!f || !f->on) && !w->h) || !force_open(w, k)) {
        return false;
    }
    NcWheelForce z;
    if (!f || !f->on) {
        memset(&z, 0, sizeof(z));
        f = &z;
        gain = 0;
    }
    SDL_HapticEffect e = w->e[WF_SPRING];
    e.condition.right_coeff[0] = e.condition.left_coeff[0] = force_scale(f->spring, gain);
    e.condition.center[0] = f->center;
    force_put(w, WF_SPRING, &e);
    e = w->e[WF_DAMPER];
    e.condition.right_coeff[0] = e.condition.left_coeff[0] = force_scale(f->damper, gain);
    force_put(w, WF_DAMPER, &e);
    /* (on the steering axis a positive level comes from the right: it
     * turns the wheel left) */
    e = w->e[WF_PUSH];
    e.constant.level = force_scale(-f->push, gain);
    force_put(w, WF_PUSH, &e);
    e = w->e[WF_SHAKE];
    e.periodic.magnitude = force_scale(f->shake, gain);
    e.periodic.period = f->shake_period ? f->shake_period : WF_SHAKE_PERIOD;
    force_put(w, WF_SHAKE, &e);
    return f != &z;
}
