/*
 * xbased (xbased for PC) — scripted input and pictures (win_auto.h).
 */
#include "native/app/win_auto.h"
#include "native/app/win_session.h"
#include "native/core/nc.h"
#include "native/cpu/cpu.h"
#include "native/net/net.h"
#include "hw/xbox/hle/vk/swapchain.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "native/app/desk.h"
#include <SDL3/SDL.h>

#define AUTO_MAX 256

typedef struct {
    double at;
    char act[48];
} AutoEvent;

static struct {
    bool on;
    double t0;              /* the run's start, s (the system clock: relaunches share it) */
    AutoEvent ev[AUTO_MAX];
    unsigned n, next;
    char dir[MAX_PATH];
    char cmd[MAX_PATH];
    long long cmd_off;
    double cmd_seen;
    double until[32];       /* k_ctl's, held until then */
    float amount[32];       /* a stick's push, 0..1 ("LUP=0.3"): 1 unless given */
    void (*save)(int), (*load)(int);
    void (*dash)(void);     /* "dash": back to the dashboard (nc_auto_set_dash) */
    bool menu;              /* the in-game menu asked for */
    bool sticks_set;        /* "STICKS lx ly rx ry": the sticks held there till the next (up positive) */
    int16_t sticks[4];
} g_auto;

static double now_s(void)
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return (double)(((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 1e7;
}

/* The controls by name: a digital bit, an analog button's index, or a
 * stick's direction. */
static const struct {
    const char *name;
    uint16_t bit;
    int analog;             /* -1: none */
    int stick;              /* 1 + (0 lx, 1 ly, 2 rx, 3 ry), the sign in dir */
    int dir;
} k_ctl[] = {
    {"A", 0, 0, 0, 0},      {"B", 0, 1, 0, 0},       {"X", 0, 2, 0, 0},       {"Y", 0, 3, 0, 0},
    {"BLACK", 0, 4, 0, 0},  {"WHITE", 0, 5, 0, 0},   {"LT", 0, 6, 0, 0},      {"RT", 0, 7, 0, 0},
    {"UP", NC_PAD_DPAD_UP, -1, 0, 0},       {"DOWN", NC_PAD_DPAD_DOWN, -1, 0, 0},
    {"LEFT", NC_PAD_DPAD_LEFT, -1, 0, 0},   {"RIGHT", NC_PAD_DPAD_RIGHT, -1, 0, 0},
    {"START", NC_PAD_START, -1, 0, 0},      {"BACK", NC_PAD_BACK, -1, 0, 0},
    {"LS", NC_PAD_LTHUMB, -1, 0, 0},        {"RS", NC_PAD_RTHUMB, -1, 0, 0},
    {"LUP", 0, -1, 2, 1},   {"LDOWN", 0, -1, 2, -1}, {"LLEFT", 0, -1, 1, -1}, {"LRIGHT", 0, -1, 1, 1},
    {"RUP", 0, -1, 4, 1},   {"RDOWN", 0, -1, 4, -1}, {"RLEFT", 0, -1, 3, -1}, {"RRIGHT", 0, -1, 3, 1},
};
#define NCTL (sizeof(k_ctl) / sizeof(k_ctl[0]))

static void shot(const char *name)
{
    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), "%s/shot_%s.bmp", g_auto.dir, name);
    hle_present_shot(path);
    nc_log("xbased-auto", "%.1f s: picture %s", now_s() - g_auto.t0, path);
}

/* "VWHEEL axis <n> <value>", "VWHEEL button <n> <1|0>", "VWHEEL hat
 * <mask>", "VWHEEL off": a virtual steering wheel (#556), as SDL gives the
 * app one (a G920's ids, no gamepad mapping: one SDL doesn't know), plugged
 * in at rest by the first command (which does nothing else); its axes 0
 * the steering, 1 and 2 the pedals, 3 a clutch (up at 32767, pushed down
 * to -32768) */
void nc_auto_vwheel(const char *a)
{
    static SDL_Joystick *vw;
    char what[16] = "";
    int n = 0, v = 0;
    const int got = sscanf(a, "%15s %d %d", what, &n, &v);
    if (!_stricmp(what, "off")) {
        if (vw) {
            const SDL_JoystickID id = SDL_GetJoystickID(vw);
            SDL_CloseJoystick(vw);
            SDL_DetachVirtualJoystick(id);
            vw = NULL;
            nc_log("xbased-auto", "%.1f s: virtual wheel unplugged", now_s() - g_auto.t0);
        }
        return;
    }
    if (!vw) {
        SDL_VirtualJoystickDesc d;
        SDL_INIT_INTERFACE(&d);
        d.type = SDL_JOYSTICK_TYPE_WHEEL;
        d.vendor_id = 0x046d;
        d.product_id = 0xc262;
        d.naxes = 4;
        d.nbuttons = 16;
        d.nhats = 1;
        d.name = "xbased virtual wheel";
        vw = SDL_OpenJoystick(SDL_AttachVirtualJoystick(&d));
        for (int i = 1; vw && i < 4; i++) {
            SDL_SetJoystickVirtualAxis(vw, i, 32767);   /* the pedals at rest, at one end as a G920's */
        }
        nc_log("xbased-auto", "%.1f s: virtual wheel plugged in", now_s() - g_auto.t0);
        return;     /* (at rest as the app opens it: the next command moves it) */
    }
    if (vw && got >= 2) {
        if (!_stricmp(what, "axis") && got == 3) {
            SDL_SetJoystickVirtualAxis(vw, n, (Sint16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v));
        } else if (!_stricmp(what, "button") && got == 3) {
            SDL_SetJoystickVirtualButton(vw, n, v != 0);
        } else if (!_stricmp(what, "hat")) {
            SDL_SetJoystickVirtualHat(vw, 0, (Uint8)n);
        }
        nc_log("xbased-auto", "%.1f s: virtual wheel %s %d %d", now_s() - g_auto.t0, what, n, v);
    }
}

#ifdef XBASED_DEVCTL
/* "VJOY <0|1> button <n> <1|0>", "axis <n> <value>", "hat <mask>", "off": a
 * virtual joystick SDL has no gamepad mapping for, as a generic DirectInput
 * pad (twelve buttons, a hat, four axes), the two of a kind; plugged in by
 * its first command (rawpad.h) */
void nc_auto_vjoy(const char *a)
{
    static SDL_Joystick *vj[2];
    char what[16] = "";
    int k = 0, n = 0, v = 0;
    const int got = sscanf(a, "%d %15s %d %d", &k, what, &n, &v);
    if (got < 1 || k < 0 || k > 1) {
        return;
    }
    if (!_stricmp(what, "off")) {
        if (vj[k]) {
            const SDL_JoystickID id = SDL_GetJoystickID(vj[k]);
            SDL_CloseJoystick(vj[k]);
            SDL_DetachVirtualJoystick(id);
            vj[k] = NULL;
            nc_log("xbased-auto", "%.1f s: virtual joystick %d unplugged", now_s() - g_auto.t0, k);
        }
        return;
    }
    if (!vj[k]) {
        SDL_VirtualJoystickDesc d;
        SDL_INIT_INTERFACE(&d);
        d.type = SDL_JOYSTICK_TYPE_UNKNOWN;
        d.vendor_id = 0x1234;
        d.product_id = 0x5678;
        d.naxes = 4;
        d.nbuttons = 12;
        d.nhats = 1;
        d.name = "xbased virtual joystick";
        vj[k] = SDL_OpenJoystick(SDL_AttachVirtualJoystick(&d));
        nc_log("xbased-auto", "%.1f s: virtual joystick %d plugged in", now_s() - g_auto.t0, k);
    }
    if (vj[k] && got >= 3) {
        if (!_stricmp(what, "axis")) {
            SDL_SetJoystickVirtualAxis(vj[k], n, (Sint16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v));
        } else if (!_stricmp(what, "button")) {
            SDL_SetJoystickVirtualButton(vj[k], n, v != 0);
        } else if (!_stricmp(what, "hat")) {
            SDL_SetJoystickVirtualHat(vj[k], 0, (Uint8)n);
        }
        nc_log("xbased-auto", "%.1f s: virtual joystick %d %s %d %d", now_s() - g_auto.t0, k, what, n, v);
    }
}
#endif

static void act(const char *a, const char *label)
{
    if (!_strnicmp(a, "shot", 4)) {
        const char *name = a[4] == ' ' ? a + 5 : label;
        shot(name);
        return;
    }
    if (!_strnicmp(a, "prof ", 5)) {
        nc_log("xbased-auto", "%.1f s: profile for %s s", now_s() - g_auto.t0, a + 5);
        nc_cpu_prof_start((unsigned)atoi(a + 5));
        return;
    }
    if (!_strnicmp(a, "save ", 5) || !_strnicmp(a, "load ", 5)) {
        nc_log("xbased-auto", "%.1f s: %s", now_s() - g_auto.t0, a);
        (a[0] == 's' || a[0] == 'S' ? g_auto.save : g_auto.load)(atoi(a + 5));
        return;
    }
    if (!_stricmp(a, "test") || !_stricmp(a, "service")) {
        nc_log("xbased-auto", "%.1f s: the cabinet's %s button", now_s() - g_auto.t0, a);
        nc_win_cabinet_press(a[0] == 't' || a[0] == 'T');
        return;
    }
    if (!_stricmp(a, "card")) {
        nc_log("xbased-auto", "%.1f s: player 1's card in or out", now_s() - g_auto.t0);
        nc_win_card_toggle();
        return;
    }
    if (!_stricmp(a, "ff")) {
        nc_win_ff_toggle();
        return;
    }
    if (!_stricmp(a, "menu")) {
        g_auto.menu = true;
        return;
    }
    if (!_strnicmp(a, "sticks ", 7)) {
        /* "STICKS lx ly rx ry" (-32768..32767, up positive): both sticks held
         * there until the next STICKS (all 0 lets them go); a direction's
         * own press (LUP...) still goes over its axis. A stick turned
         * slowly round (Splinter Cell's lock picks) needs both axes at once. */
        int v[4] = {0};
        sscanf(a + 7, "%d %d %d %d", &v[0], &v[1], &v[2], &v[3]);
        g_auto.sticks_set = false;
        for (int i = 0; i < 4; i++) {
            g_auto.sticks[i] = (int16_t)(v[i] > 32767 ? 32767 : v[i] < -32768 ? -32768 : v[i]);
            g_auto.sticks_set |= v[i] != 0;
        }
        return;
    }
    if (!_strnicmp(a, "vwheel ", 7)) {
        nc_auto_vwheel(a + 7);
        return;
    }
#ifdef XBASED_DEVCTL
    if (!_strnicmp(a, "vjoy ", 5)) {
        nc_auto_vjoy(a + 5);
        return;
    }
#endif
    if (!_strnicmp(a, "vpad ", 5)) {
        /* "VPAD <button> <1|0>": a virtual gamepad, plugged in the first time,
         * its button pressed or let go; a gamepad as SDL gives the app one
         * (its controls mapping and all), not the scripted inputs' path.
         * "VPAD axis <n> <value>": its axis n (SDL's order: the sticks, then
         * the triggers, -32768 let go) */
        static SDL_Joystick *vj;
        static const struct { const char *n; SDL_GamepadButton b; } k_b[] = {
            {"A", SDL_GAMEPAD_BUTTON_SOUTH}, {"B", SDL_GAMEPAD_BUTTON_EAST}, {"X", SDL_GAMEPAD_BUTTON_WEST},
            {"Y", SDL_GAMEPAD_BUTTON_NORTH}, {"START", SDL_GAMEPAD_BUTTON_START}, {"BACK", SDL_GAMEPAD_BUTTON_BACK},
            {"UP", SDL_GAMEPAD_BUTTON_DPAD_UP}, {"DOWN", SDL_GAMEPAD_BUTTON_DPAD_DOWN},
            {"LEFT", SDL_GAMEPAD_BUTTON_DPAD_LEFT}, {"RIGHT", SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
            {"LB", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER}, {"RB", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER}};
        if (!_stricmp(a + 5, "off")) {
            /* "VPAD off": the virtual gamepad unplugged (a controller gone) */
            if (vj) {
                const SDL_JoystickID id = SDL_GetJoystickID(vj);
                SDL_CloseJoystick(vj);
                SDL_DetachVirtualJoystick(id);
                vj = NULL;
                nc_log("xbased-auto", "%.1f s: virtual gamepad unplugged", now_s() - g_auto.t0);
            }
            return;
        }
        if (!vj) {
            SDL_VirtualJoystickDesc d;
            SDL_INIT_INTERFACE(&d);
            d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
            d.naxes = SDL_GAMEPAD_AXIS_COUNT;
            d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT + 2;  /* (two past its mapping: a handheld's own) */
            d.name = "xbased virtual gamepad";
            vj = SDL_OpenJoystick(SDL_AttachVirtualJoystick(&d));
            for (int i = SDL_GAMEPAD_AXIS_LEFT_TRIGGER; vj && i <= SDL_GAMEPAD_AXIS_RIGHT_TRIGGER; i++) {
                SDL_SetJoystickVirtualAxis(vj, i, -32768);  /* (the triggers let go) */
            }
        }
        char bn[16] = "";
        int down = 0, v = 0;
        if (vj && sscanf(a + 5, "axis %d %d", &down, &v) == 2) {
            SDL_SetJoystickVirtualAxis(vj, down, (Sint16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v));
            nc_log("xbased-auto", "%.1f s: virtual gamepad axis %d %d", now_s() - g_auto.t0, down, v);
            return;
        }
        sscanf(a + 5, "%15s %d", bn, &down);
        if (vj && (bn[0] == '#')) {
            /* "VPAD #<n> <1|0>": its button by number (past the mapping too) */
            SDL_SetJoystickVirtualButton(vj, atoi(bn + 1), down != 0);
            nc_log("xbased-auto", "%.1f s: virtual gamepad button %s %s", now_s() - g_auto.t0, bn + 1,
                   down ? "down" : "up");
            return;
        }
        for (unsigned i = 0; vj && i < sizeof(k_b) / sizeof(k_b[0]); i++) {
            if (!_stricmp(bn, k_b[i].n)) {
                SDL_SetJoystickVirtualButton(vj, k_b[i].b, down != 0);
                nc_log("xbased-auto", "%.1f s: virtual gamepad %s %s", now_s() - g_auto.t0, k_b[i].n,
                       down ? "down" : "up");
            }
        }
        return;
    }
    if (!_stricmp(a, "dash")) {
        nc_log("xbased-auto", "%.1f s: back to the dashboard", now_s() - g_auto.t0);
        if (g_auto.dash) {
            g_auto.dash();
        }
        return;
    }
    if (!_stricmp(a, "quit")) {
        nc_log("xbased-auto", "%.1f s: quit", now_s() - g_auto.t0);
        nc_net_stop();
        xs_wl_settle();
        fflush(NULL);
        _exit(0);
    }
    char name[48];
    snprintf(name, sizeof(name), "%s", a);
    double hold = 0.2;
    char *star = strchr(name, '*');
    if (star) {
        *star = 0;
        hold = atof(star + 1);
    }
    float amount = 1;
    char *eq = strchr(name, '=');
    if (eq) {
        *eq = 0;
        amount = (float)atof(eq + 1);
        amount = amount < 0 ? 0 : amount > 1 ? 1 : amount;
    }
    for (unsigned i = 0; i < NCTL; i++) {
        if (!_stricmp(name, k_ctl[i].name)) {
            g_auto.until[i] = now_s() + hold;
            g_auto.amount[i] = amount;
            nc_log("xbased-auto", "%.1f s: %s for %.1f s", now_s() - g_auto.t0, k_ctl[i].name, hold);
            return;
        }
    }
    nc_log("xbased-auto", "unknown action \"%s\"", a);
}

#ifdef XBASED_DEVCTL
/* (dev control, win_devctl.c) one action now, as a command line's: the
 * scripted inputs on from then */
void nc_auto_act(const char *a)
{
    if (!g_auto.on) {
        g_auto.on = true;
        g_auto.t0 = now_s();
    }
    act(a, "dev");
}
#endif

static int by_time(const void *x, const void *y)
{
    const double a = ((const AutoEvent *)x)->at, b = ((const AutoEvent *)y)->at;
    return a < b ? -1 : a > b;
}

void nc_auto_set_dash(void (*dash)(void))
{
    g_auto.dash = dash;
}

void nc_auto_init(const char *exe_dir, void (*save)(int slot), void (*load)(int slot))
{
    const char *script = getenv("XBASED_AUTO");
    const char *cmd = getenv("XBASED_AUTO_CMD");
#ifdef XBASED_DEVCTL
    g_auto.save = save;             /* (the dev control's actions too: win_devctl.c) */
    g_auto.load = load;
    if (!script && !cmd) {
        snprintf(g_auto.dir, sizeof(g_auto.dir), "%sshots", exe_dir);
        return;
    }
#else
    if (!script && !cmd) {
        return;
    }
    g_auto.save = save;
    g_auto.load = load;
#endif
    g_auto.on = true;
    const char *t0 = getenv("XBASED_AUTO_T0");
    g_auto.t0 = t0 ? atof(t0) : now_s();
    if (!t0) {
        char v[64];
        snprintf(v, sizeof(v), "%.3f", g_auto.t0);
        SetEnvironmentVariableA("XBASED_AUTO_T0", v); /* a relaunch's process inherits it */
        setenv("XBASED_AUTO_T0", v, 1);
    }
    const char *dir = getenv("XBASED_AUTO_DIR");
    if (dir) {
        snprintf(g_auto.dir, sizeof(g_auto.dir), "%s", dir);
    } else {
        snprintf(g_auto.dir, sizeof(g_auto.dir), "%sshots", exe_dir);
    }
    CreateDirectoryA(g_auto.dir, NULL);
    const double el = now_s() - g_auto.t0;
    for (const char *p = script; p && *p && g_auto.n < AUTO_MAX;) {
        const char *e = strchr(p, ',');
        const size_t len = e ? (size_t)(e - p) : strlen(p);
        char item[64];
        snprintf(item, sizeof(item), "%.*s", (int)(len < sizeof(item) ? len : sizeof(item) - 1), p);
        char *colon = strchr(item, ':');
        if (colon) {
            *colon = 0;
            AutoEvent *ev = &g_auto.ev[g_auto.n];
            ev->at = atof(item);
            snprintf(ev->act, sizeof(ev->act), "%s", colon + 1);
            if (ev->at >= el) { /* a relaunch: the ones before it were the last process's */
                g_auto.n++;
            }
        }
        p = e ? e + 1 : NULL;
    }
    qsort(g_auto.ev, g_auto.n, sizeof(g_auto.ev[0]), by_time);
    if (cmd) {
        snprintf(g_auto.cmd, sizeof(g_auto.cmd), "%s", cmd);
        struct _stat64 st;
        g_auto.cmd_off = _stat64(cmd, &st) == 0 ? st.st_size : 0; /* lines from now on */
    }
    nc_log("xbased-auto", "%u scripted actions%s%s, %.1f s into the run, pictures in %s", g_auto.n,
           cmd ? ", commands from " : "", cmd ? cmd : "", el, g_auto.dir);
}

static void poll_cmd(double now)
{
    if (!g_auto.cmd[0] || now - g_auto.cmd_seen < 0.1) {
        return;
    }
    g_auto.cmd_seen = now;
    FILE *f = fopen(g_auto.cmd, "rb");
    if (!f) {
        return;
    }
    if (_fseeki64(f, g_auto.cmd_off, SEEK_SET) == 0) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            const size_t len = strlen(line);
            if (!len || line[len - 1] != '\n') {
                break; /* half written: the next poll */
            }
            g_auto.cmd_off += (long long)len;
            line[strcspn(line, "\r\n")] = 0;
            if (line[0]) {
                char label[32];
                snprintf(label, sizeof(label), "%.0f", now - g_auto.t0);
                act(line, label);
            }
        }
    }
    fclose(f);
}

void nc_auto_tick(void)
{
    if (!g_auto.on) {
        return;
    }
    const double now = now_s();
    while (g_auto.next < g_auto.n && now - g_auto.t0 >= g_auto.ev[g_auto.next].at) {
        char label[32];
        snprintf(label, sizeof(label), "%03.0f", g_auto.ev[g_auto.next].at);
        act(g_auto.ev[g_auto.next].act, label);
        g_auto.next++;
    }
    poll_cmd(now);
}

void nc_auto_pad(NcPadState *s)
{
    if (!g_auto.on) {
        return;
    }
    const double now = now_s();
    if (g_auto.sticks_set) {
        s->lx = g_auto.sticks[0];
        s->ly = g_auto.sticks[1];
        s->rx = g_auto.sticks[2];
        s->ry = g_auto.sticks[3];
    }
    for (unsigned i = 0; i < NCTL; i++) {
        if (g_auto.until[i] <= now) {
            continue;
        }
        if (k_ctl[i].analog >= 0) {
            /* "A=0.4": a pressure-sensitive button pressed that hard */
            const uint8_t v = (uint8_t)(g_auto.amount[i] * 255.0f + 0.5f);
            s->analog[k_ctl[i].analog] = v > s->analog[k_ctl[i].analog] ? v : s->analog[k_ctl[i].analog];
        } else if (k_ctl[i].stick) {
            int16_t *axis[4] = {&s->lx, &s->ly, &s->rx, &s->ry};
            *axis[k_ctl[i].stick - 1] = (int16_t)(k_ctl[i].dir * g_auto.amount[i] * 32767);
        } else {
            s->buttons |= k_ctl[i].bit;
        }
    }
}

bool nc_auto_take_menu(void)
{
    const bool m = g_auto.menu;
    g_auto.menu = false;
    return m;
}

void nc_auto_resync(void)
{
    struct _stat64 st;
    if (g_auto.cmd[0] && _stat64(g_auto.cmd, &st) == 0) {
        g_auto.cmd_off = st.st_size;    /* what was typed meanwhile was someone else's (the menu's) */
    }
}
