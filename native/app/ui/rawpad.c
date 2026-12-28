/*
 * xbased front end — joysticks without a gamepad mapping (rawpad.h).
 */
#include "native/app/ui/rawpad.h"
#include "native/app/ui/wheel.h"
#include "native/core/nc.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#define RP_MAX 16
/* The generic layout's buttons that count as a press: the faces, the
 * shoulders, the triggers, Back and Start (a pad's extra ones, which its
 * XInput half can't send, would come from the other alone) */
#define RP_BUTTONS 10
/* How far from another controller's a press must be: one that comes with it
 * is that controller's own, by its other half */
#define RP_ALONE_NS 100000000ull

typedef struct RawPad {
    SDL_JoystickID id;          /* 0 none */
    SDL_Joystick *j;            /* NULL: no controller, left out */
    uint32_t let_go;            /* its buttons that were up at the last pass, its hat's ways after them */
    uint64_t pressed_ns;        /* when the press being settled came, 0 none */
    bool in;                    /* a gamepad by its own press */
} RawPad;

static RawPad g_rp[RP_MAX];

static RawPad *rp_find(SDL_JoystickID id)
{
    for (int i = 0; id && i < RP_MAX; i++) {
        if (g_rp[i].id == id) {
            return &g_rp[i];
        }
    }
    return NULL;
}

bool rp_waits(SDL_JoystickID id)
{
    const RawPad *r = rp_find(id);
    return r && !r->in;
}

/* Not a controller though it comes up as a joystick: a keyboard's or mouse's
 * extra interfaces (System Control, Consumer Control, a knob), touchpads,
 * pen tablets; or a device with too few buttons for a pad. Given the generic
 * layout, a Keychron keyboard's System Control took player 2, its resting
 * axis held a direction, and the Tony Hawk games, which read every port,
 * turned their menus by themselves (#581). */
static bool other_name(const char *name)
{
    static const char *const words[] = {"keyboard", "mouse", "system control", "consumer control",
                                        "touchpad", "trackpad", "wacom", "stylus"};
    char low[128];
    size_t n = 0;
    for (; name && name[n] && n + 1 < sizeof(low); n++) {
        low[n] = (char)tolower((unsigned char)name[n]);
    }
    low[n] = 0;
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (strstr(low, words[i])) {
            return true;
        }
    }
    return false;
}

static bool too_few(SDL_Joystick *j)
{
    const int buttons = SDL_GetNumJoystickButtons(j);
    const int axes = SDL_GetNumJoystickAxes(j);
    const int hats = SDL_GetNumJoystickHats(j);
    /* (a dance mat or an arcade panel: its directions buttons too, 8 and more) */
    return buttons < 4 || (axes < 2 && hats < 1 && buttons < 8);
}

static void guid_of(SDL_JoystickID id, char *out, int n)
{
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), out, n);
}

void rp_look(void)
{
    int n = 0;
    SDL_JoystickID *ids = SDL_GetJoysticks(&n);
    for (int i = 0; i < RP_MAX; i++) {
        bool still = false;
        for (int k = 0; ids && k < n && !still; k++) {
            still = ids[k] == g_rp[i].id;
        }
        if (g_rp[i].id && !still) {
            if (g_rp[i].j) {
                SDL_CloseJoystick(g_rp[i].j);
            }
            memset(&g_rp[i], 0, sizeof(g_rp[i]));
        }
    }
    for (int k = 0; ids && k < n; k++) {
        RawPad *r = NULL;
        if (SDL_IsGamepad(ids[k]) || wh_is_wheel(ids[k]) || rp_find(ids[k])) {
            continue;
        }
        for (int i = 0; i < RP_MAX && !r; i++) {
            r = g_rp[i].id ? NULL : &g_rp[i];
        }
        if (!r) {
            break;
        }
        const char *name = SDL_GetJoystickNameForID(ids[k]);
        char guid[64];
        guid_of(ids[k], guid, sizeof(guid));
        r->id = ids[k];
        r->j = other_name(name) ? NULL : SDL_OpenJoystick(ids[k]);
        if (r->j && too_few(r->j)) {
            SDL_CloseJoystick(r->j);
            r->j = NULL;
        }
        nc_log("xbased-app", "joystick \"%s\" (%s) %s", name ? name : "?", guid,
               r->j ? "without a gamepad mapping: a player's once a button of it is pressed"
                    : "left out: not a controller");
    }
    SDL_free(ids);
}

/* What of it is held down: its buttons by bits, the hat's ways after them */
static uint32_t held(SDL_Joystick *j)
{
    const int hats = SDL_GetNumJoystickHats(j);
    int n = SDL_GetNumJoystickButtons(j);
    /* (a dance mat, buttons alone: any of them) */
    n = SDL_min(n, hats > 0 || SDL_GetNumJoystickAxes(j) > 1 ? RP_BUTTONS : 28);
    uint32_t m = 0;
    for (int b = 0; b < n; b++) {
        m |= (uint32_t)SDL_GetJoystickButton(j, b) << b;
    }
    return hats > 0 ? m | (uint32_t)(SDL_GetJoystickHat(j, 0) & 15) << 28 : m;
}

/* When a button of a controller that has its player was last pressed */
static uint64_t g_others_ns;

static void others_look(uint64_t now)
{
    static struct {
        SDL_JoystickID id;
        uint32_t down;
    } was[8];
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int k = 0; ids && k < n && k < 8; k++) {
        SDL_Gamepad *g = rp_waits(ids[k]) ? NULL : SDL_GetGamepadFromID(ids[k]);
        uint32_t m = 0;
        for (int b = 0; g && b < SDL_GAMEPAD_BUTTON_COUNT; b++) {
            m |= (uint32_t)SDL_GetGamepadButton(g, (SDL_GamepadButton)b) << b;
        }
        if (g) {
            m |= (uint32_t)(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 4000) << 30;
            m |= (uint32_t)(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 4000) << 31;
        }
        if (was[k].id == ids[k] && (m & ~was[k].down)) {
            g_others_ns = now;
        }
        was[k].id = ids[k];
        was[k].down = m;
    }
    SDL_free(ids);
}
_Static_assert(SDL_GAMEPAD_BUTTON_COUNT <= 30, "a gamepad's buttons and its two triggers in 32 bits");

/* The usual layout of the generic DirectInput pads (buttons 0-3 the face
 * buttons, 4-5 the shoulders, 6-7 the triggers, 8-9 Back and Start, 10-11
 * the sticks' clicks, the hat the d-pad, axes 0-1 and 2-3 the sticks), so it
 * becomes a gamepad. gamecontrollerdb.txt beside the executable, if there,
 * has the right one for many more. */
static void rp_join(RawPad *r)
{
    const char *name = SDL_GetJoystickName(r->j);
    r->in = true;
    if (SDL_IsGamepad(r->id)) {     /* (another of its kind came before) */
        SDL_Event e;
        SDL_zero(e);
        e.type = SDL_EVENT_GAMEPAD_ADDED;
        e.gdevice.which = r->id;
        SDL_PushEvent(&e);
        return;
    }
    char guid[64], map[512];
    guid_of(r->id, guid, sizeof(guid));
    snprintf(map, sizeof(map),
             "%s,%s,a:b0,b:b1,x:b2,y:b3,leftshoulder:b4,rightshoulder:b5,lefttrigger:b6,righttrigger:b7,"
             "back:b8,start:b9,leftstick:b10,rightstick:b11,dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8,"
             "leftx:a0,lefty:a1,rightx:a2,righty:a3,",
             guid, name ? name : "Joystick");
    nc_log("xbased-app", "joystick without a gamepad mapping: \"%s\" (%s) pressed; the generic layout given",
           name ? name : "?", guid);
    SDL_AddGamepadMapping(map);     /* SDL_EVENT_GAMEPAD_ADDED follows, for all of its kind (rp_waits) */
}

void rp_tick(void)
{
    bool any = false;
    for (int i = 0; i < RP_MAX && !any; i++) {
        any = g_rp[i].j && !g_rp[i].in;
    }
    if (!any) {
        return;
    }
    const uint64_t now = SDL_GetTicksNS();
    others_look(now);
    for (int i = 0; i < RP_MAX; i++) {
        RawPad *r = &g_rp[i];
        if (!r->j || r->in) {
            continue;
        }
        const uint32_t h = held(r->j);
        if ((h & r->let_go) && !r->pressed_ns) {
            r->pressed_ns = now;
        }
        r->let_go = ~h;
        if (r->pressed_ns && now - r->pressed_ns >= RP_ALONE_NS) {
            /* (with a wheel there, the pedals and the shifter are its, wheel.c) */
            if (g_others_ns + RP_ALONE_NS < r->pressed_ns && !wh_count()) {
                rp_join(r);
            }
            r->pressed_ns = 0;
        }
    }
}
