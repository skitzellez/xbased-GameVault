/*
 * xbased front end — the Steel Battalion controller (#373): its inputs'
 * names, its games, and its panel's picture (sbc.h).
 */
#include "native/app/ui/sbc.h"
#include "native/app/ui/i18n.h"
#include "native/app/ui/ui.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* the settings' names, ISB_*'s order */
static const char *const k_keys[ISB_INPUTS] = {
    "main", "sub", "lockon", "eject", "hatch", "ignition", "start", "openclose", "mapzoom", "modeselect",
    "submonitor", "zoomin", "zoomout", "fss", "manipulator", "linecolor", "washing", "extinguisher", "chaff",
    "tankdetach", "override", "nightscope", "f1", "f2", "f3", "wmain", "wsub", "magazine", "comm1", "comm2",
    "comm3", "comm4", "comm5", "sightchange", "filter", "oxygen", "fuel", "buffer", "vt", "aimup", "aimdown",
    "aimleft", "aimright", "rotleft", "rotright", "sightup", "sightdown", "sightleft", "sightright", "slide",
    "brake", "accel", "gearup", "geardown", "tunerleft", "tunerright", "panel"};

/* The panel's buttons and switches as the controller prints them (the
 * game's own names for them, in every language) */
static const char *const k_printed[ISB_BUTTONS] = {
    "Main weapon", "Sub weapon", "Lock on", "Eject", "Cockpit hatch", "Ignition", "Start", "Open/Close",
    "Map zoom in/out", "Mode select", "Sub monitor mode", "Zoom in", "Zoom out", "F.S.S.", "Manipulator",
    "Line color change", "Washing", "Extinguisher", "Chaff", "Tank detach", "Override", "Night scope", "F1", "F2",
    "F3", "Weapon main", "Weapon sub", "Magazine change", "Comm 1", "Comm 2", "Comm 3", "Comm 4", "Comm 5",
    "Sight change", "Filt control system", "Oxygen supply system", "Fuel flow rate", "Buffer material",
    "VT-location measurement"};

const char *sbc_input_key(int input)
{
    return input >= 0 && input < ISB_INPUTS ? k_keys[input] : "";
}

const char *sbc_input_label(int input)
{
    static char buf[4][96];
    static int at;
    if (input >= 0 && input < ISB_BUTTONS) {
        return k_printed[input];
    }
    char *b = buf[at++ & 3];
    static const enum UiStr k_dir[4] = {S_DIR_UP, S_DIR_DOWN, S_DIR_LEFT, S_DIR_RIGHT};
    if (input >= ISB_AIM_UP && input <= ISB_AIM_RIGHT) {
        snprintf(b, 96, "%s %s", T(S_SB_AIM), T(k_dir[input - ISB_AIM_UP]));
    } else if (input == ISB_ROT_LEFT || input == ISB_ROT_RIGHT) {
        snprintf(b, 96, "%s %s", T(S_SB_ROTATION), T(input == ISB_ROT_LEFT ? S_DIR_LEFT : S_DIR_RIGHT));
    } else if (input >= ISB_SIGHT_UP && input <= ISB_SIGHT_RIGHT) {
        snprintf(b, 96, "%s %s", k_printed[ISB_SIGHT_CHANGE], T(k_dir[input - ISB_SIGHT_UP]));
    } else if (input == ISB_TUNER_LEFT || input == ISB_TUNER_RIGHT) {
        snprintf(b, 96, "%s %s", T(S_SB_TUNER), T(input == ISB_TUNER_LEFT ? S_DIR_LEFT : S_DIR_RIGHT));
    } else {
        const enum UiStr s = input == ISB_SLIDE     ? S_SB_SLIDE
                             : input == ISB_BRAKE   ? S_SB_BRAKE
                             : input == ISB_ACCEL   ? S_SB_ACCEL
                             : input == ISB_GEAR_UP ? S_W_GEAR_UP
                             : input == ISB_GEAR_DOWN ? S_W_GEAR_DOWN
                                                      : S_SB_PANEL;
        snprintf(b, 96, "%s", T(s));
    }
    return b;
}

bool sbc_title(uint32_t title_id)
{
    /* Steel Battalion (CC-002, every region), Line of Contact (CC-009) */
    return title_id == 0x43430002u || title_id == 0x43430009u;
}

/* ---- the picture ---- */

/* The light of a button's: the report's lights go with its buttons from
 * Eject to Comm 5 */
#define LIGHT(i) ((i) - ISB_EJECT)

/* The center block's rows as the controller has them, then the two levers
 * (the rotation lever with the sight's stick and the gears, the aiming
 * lever with its buttons) and the pedals */
static const SbcBox k_boxes[] = {
    {ISB_EJECT, 10, 10, 110, 56, LIGHT(ISB_EJECT)},
    {ISB_HATCH, 125, 10, 130, 56, LIGHT(ISB_HATCH)},
    {ISB_IGNITION, 260, 10, 115, 56, LIGHT(ISB_IGNITION)},
    {ISB_START, 380, 10, 110, 56, LIGHT(ISB_START)},
    {ISB_OPEN_CLOSE, 510, 10, 115, 56, LIGHT(ISB_OPEN_CLOSE)},
    {ISB_MAP_ZOOM, 630, 10, 120, 56, LIGHT(ISB_MAP_ZOOM)},
    {ISB_MODE_SELECT, 755, 10, 110, 56, LIGHT(ISB_MODE_SELECT)},
    {ISB_SUB_MONITOR, 870, 10, 120, 56, LIGHT(ISB_SUB_MONITOR)},

    {ISB_ZOOM_IN, 10, 76, 110, 56, LIGHT(ISB_ZOOM_IN)},
    {ISB_ZOOM_OUT, 125, 76, 110, 56, LIGHT(ISB_ZOOM_OUT)},
    {ISB_WASHING, 260, 76, 135, 56, LIGHT(ISB_WASHING)},
    {ISB_EXTINGUISHER, 400, 76, 145, 56, LIGHT(ISB_EXTINGUISHER)},
    {ISB_CHAFF, 550, 76, 115, 56, LIGHT(ISB_CHAFF)},
    {ISB_F1, 690, 76, 95, 56, LIGHT(ISB_F1)},
    {ISB_F2, 790, 76, 95, 56, LIGHT(ISB_F2)},
    {ISB_F3, 890, 76, 100, 56, LIGHT(ISB_F3)},

    {ISB_FSS, 10, 142, 150, 56, LIGHT(ISB_FSS)},
    {ISB_MANIPULATOR, 165, 142, 160, 56, LIGHT(ISB_MANIPULATOR)},
    {ISB_LINE_COLOR, 330, 142, 180, 56, LIGHT(ISB_LINE_COLOR)},
    {ISB_TANK_DETACH, 515, 142, 150, 56, LIGHT(ISB_TANK_DETACH)},
    {ISB_OVERRIDE, 670, 142, 150, 56, LIGHT(ISB_OVERRIDE)},
    {ISB_NIGHT_SCOPE, 825, 142, 165, 56, LIGHT(ISB_NIGHT_SCOPE)},

    {ISB_WEAPON_MAIN, 10, 208, 150, 56, LIGHT(ISB_WEAPON_MAIN)},
    {ISB_WEAPON_SUB, 165, 208, 150, 56, LIGHT(ISB_WEAPON_SUB)},
    {ISB_MAGAZINE, 320, 208, 190, 56, LIGHT(ISB_MAGAZINE)},
    {ISB_COMM1, 530, 208, 88, 56, LIGHT(ISB_COMM1)},
    {ISB_COMM2, 622, 208, 88, 56, LIGHT(ISB_COMM2)},
    {ISB_COMM3, 714, 208, 88, 56, LIGHT(ISB_COMM3)},
    {ISB_COMM4, 806, 208, 88, 56, LIGHT(ISB_COMM4)},
    {ISB_COMM5, 898, 208, 92, 56, LIGHT(ISB_COMM5)},

    {ISB_FILTER, 10, 274, 151, 56, -1},
    {ISB_OXYGEN, 166, 274, 151, 56, -1},
    {ISB_FUEL, 322, 274, 151, 56, -1},
    {ISB_BUFFER, 478, 274, 151, 56, -1},
    {ISB_VT, 634, 274, 151, 56, -1},
    {ISB_TUNER_LEFT, 795, 274, 55, 56, -1},
    {ISB_TUNER_RIGHT, 935, 274, 55, 56, -1},

    {ISB_SLIDE, 10, 340, 180, 56, -1},
    {ISB_BRAKE, 195, 340, 180, 56, -1},
    {ISB_ACCEL, 380, 340, 180, 56, -1},
    {ISB_PANEL, 840, 340, 150, 56, -1},

    {ISB_ROT_LEFT, 10, 412, 115, 56, -1},
    {ISB_ROT_RIGHT, 130, 412, 115, 56, -1},
    {ISB_SIGHT_CHANGE, 10, 474, 235, 56, -1},
    {ISB_GEAR_DOWN, 10, 536, 115, 56, -1},
    {ISB_GEAR_UP, 130, 536, 115, 56, -1},
    {ISB_SIGHT_UP, 350, 412, 80, 56, -1},
    {ISB_SIGHT_LEFT, 265, 474, 80, 56, -1},
    {ISB_SIGHT_RIGHT, 435, 474, 80, 56, -1},
    {ISB_SIGHT_DOWN, 350, 536, 80, 56, -1},

    {ISB_AIM_UP, 625, 412, 80, 56, -1},
    {ISB_AIM_LEFT, 540, 474, 80, 56, -1},
    {ISB_AIM_RIGHT, 710, 474, 80, 56, -1},
    {ISB_AIM_DOWN, 625, 536, 80, 56, -1},
    {ISB_MAIN_WEAPON, 810, 412, 180, 56, -1},
    {ISB_SUB_WEAPON, 810, 474, 180, 56, -1},
    {ISB_LOCK_ON, 810, 536, 180, 56, -1},
};
#define NBOX ((int)(sizeof(k_boxes) / sizeof(k_boxes[0])))
#define PANEL_H 600.0f

int sbc_boxes(void)
{
    return NBOX;
}

const SbcBox *sbc_box(int i)
{
    return i >= 0 && i < NBOX ? &k_boxes[i] : NULL;
}

int sbc_box_of(int input)
{
    for (int i = 0; i < NBOX; i++) {
        if (k_boxes[i].input == input) {
            return i;
        }
    }
    return -1;
}

int sbc_box_move(int from, int dx, int dy)
{
    if (from < 0 || from >= NBOX) {
        return 0;
    }
    const SbcBox *a = &k_boxes[from];
    const float ax = a->x + a->w * 0.5f, ay = a->y + a->h * 0.5f;
    int best = from;
    float bd = 1e9f;
    for (int i = 0; i < NBOX; i++) {
        const SbcBox *b = &k_boxes[i];
        const float bx = b->x + b->w * 0.5f, by = b->y + b->h * 0.5f;
        const float along = dx ? (bx - ax) * dx : (by - ay) * dy, side = dx ? fabsf(by - ay) : fabsf(bx - ax);
        if (i == from || along < 8) {
            continue;
        }
        /* the nearest that way, the ones off to the side farther */
        const float d = along + side * 2.5f;
        if (d < bd) {
            bd = d;
            best = i;
        }
    }
    return best;
}

static const UiColor k_amber = {0xFF, 0xB0, 0x30, 0xFF};

/* A name in a box: on one line, else on two split at the space nearest its
 * middle, else fitted */
static void label(float cx, float y, float h, const char *t, float size, UiColor c, float max_w)
{
    if (ui_text_width(t, size, UI_FONT_BOLD) <= max_w) {
        ui_text(cx, y + h / 2 - size * 0.62f, t, size, UI_FONT_BOLD, c, UI_ALIGN_CENTER);
        return;
    }
    const size_t n = strlen(t);
    int cut = -1;
    for (size_t i = 0; i < n; i++) {
        if (t[i] == ' ' && (cut < 0 || abs((int)i - (int)n / 2) < abs(cut - (int)n / 2))) {
            cut = (int)i;
        }
    }
    if (cut < 0) {
        ui_text_fit(cx, y + h / 2 - size * 0.62f, t, size, UI_FONT_BOLD, c, UI_ALIGN_CENTER, max_w);
        return;
    }
    char a[96], b[96];
    snprintf(a, sizeof(a), "%.*s", cut, t);
    snprintf(b, sizeof(b), "%s", t + cut + 1);
    const float s2 = size * 0.9f;
    ui_text_fit(cx, y + h / 2 - s2 * 1.2f, a, s2, UI_FONT_BOLD, c, UI_ALIGN_CENTER, max_w);
    ui_text_fit(cx, y + h / 2 - s2 * 0.05f, b, s2, UI_FONT_BOLD, c, UI_ALIGN_CENTER, max_w);
}

/* A value in a box: smaller where it's long, on two lines where it still
 * doesn't fit (split at its " · ", else at the space nearest its middle) */
static void value_text(float cx, float y, float h, const char *v, float size, UiColor c, float max_w)
{
    float sz = size;
    const float vw = ui_text_width(v, size, UI_FONT_REGULAR);
    if (vw > max_w) {
        sz = size * fmaxf(0.8f, max_w / vw);
    }
    const char *dot = strstr(v, " \xc2\xb7 ");
    int cut = -1, skip = 4;
    if (dot) {
        cut = (int)(dot - v);
    } else {
        const int n = (int)strlen(v);
        for (int i = 0; i < n; i++) {
            if (v[i] == ' ' && (cut < 0 || abs(i - n / 2) < abs(cut - n / 2))) {
                cut = i;
            }
        }
        skip = 1;
    }
    if (ui_text_width(v, sz, UI_FONT_REGULAR) <= max_w || cut < 0) {
        ui_text_fit(cx, y + h * 0.5f - sz * 0.62f, v, sz, UI_FONT_REGULAR, c, UI_ALIGN_CENTER, max_w);
        return;
    }
    char a[96];
    snprintf(a, sizeof(a), "%.*s", cut, v);
    const float s2 = size * 0.85f;
    ui_text_fit(cx, y + h * 0.5f - s2 * 1.15f, a, s2, UI_FONT_REGULAR, c, UI_ALIGN_CENTER, max_w);
    ui_text_fit(cx, y + h * 0.5f, v + cut + skip, s2, UI_FONT_REGULAR, c, UI_ALIGN_CENTER, max_w);
}

void sbc_draw(float x, float y, float w, float alpha, int sel, const uint8_t *lights, SbcValueFn value,
              uint8_t switches, int gear, int tuner)
{
    const float k = w / 1000.0f;
    ui_round(x - 8 * k, y - 8 * k, w + 16 * k, PANEL_H * k + 16 * k, 14 * k, ui_alpha((UiColor){4, 10, 3, 255}, 0.7f * alpha));
    ui_round_outline(x - 8 * k, y - 8 * k, w + 16 * k, PANEL_H * k + 16 * k, 14 * k, 1.5f,
                     ui_alpha(UI_GREEN_DIM, alpha));
    for (int i = 0; i < NBOX; i++) {
        const SbcBox *b = &k_boxes[i];
        const float bx = x + b->x * k, by = y + b->y * k, bw = b->w * k, bh = b->h * k;
        const float lit = lights && b->light >= 0 ? lights[b->light] / 15.0f : 0;
        const bool sw = ISB_IS_SWITCH(b->input), up = sw && (switches >> (b->input - ISB_FILTER) & 1);
        UiColor fill = {0x10, 0x1c, 0x0c, 0xff};
        if (lit > 0) {
            fill = ui_mix(fill, k_amber, 0.25f + 0.55f * lit);
        } else if (up) {
            fill = ui_mix(fill, UI_GREEN_DIM, 0.6f);
        }
        ui_round(bx, by, bw, bh, 6 * k, ui_alpha(fill, (lit > 0 || up ? 0.95f : 0.82f) * alpha));
        if (lit > 0) {
            ui_glow(bx + bw / 2, by + bh / 2, bw * 0.45f, ui_alpha(k_amber, 0.35f * lit * alpha));
        }
        const bool on = i == sel;
        ui_round_outline(bx, by, bw, bh, 6 * k, on ? 3.0f : 1.0f,
                         ui_alpha(on ? UI_GREEN_HI : ui_alpha(UI_GREEN_DIM, 0.8f), alpha));
        const char *name = sbc_input_label(b->input);
        /* the ways of a lever: an arrow, the lever's name on the first */
        char nb[96];
        static const char *const k_arrow[4] = {"\xe2\x96\xb2", "\xe2\x96\xbc", "\xe2\x97\x80", "\xe2\x96\xb6"};
        if ((b->input >= ISB_AIM_UP && b->input <= ISB_AIM_RIGHT) ||
            (b->input >= ISB_SIGHT_UP && b->input <= ISB_SIGHT_RIGHT)) {
            const int d = b->input >= ISB_SIGHT_UP ? b->input - ISB_SIGHT_UP : b->input - ISB_AIM_UP;
            snprintf(nb, sizeof(nb), "%s", k_arrow[d]);
            name = nb;
        } else if (b->input == ISB_TUNER_LEFT || b->input == ISB_TUNER_RIGHT) {
            snprintf(nb, sizeof(nb), "%s", b->input == ISB_TUNER_LEFT ? k_arrow[2] : k_arrow[3]);
            name = nb;
        } else if (b->input == ISB_ROT_LEFT || b->input == ISB_ROT_RIGHT) {
            snprintf(nb, sizeof(nb), "%s %s", b->input == ISB_ROT_LEFT ? k_arrow[2] : k_arrow[3], T(S_SB_ROTATION));
            name = nb;
        }
        const UiColor tc = lit > 0.5f ? (UiColor){0x20, 0x10, 0, 0xff} : UI_WHITE;
        const float fs = 15 * k;
        if (value) {
            /* the name over what it's bound to */
            char v[96];
            value(b->input, v, sizeof(v));
            const float ns = 13 * k, nw = ui_text_width(name, ns, UI_FONT_BOLD);
            ui_text_fit(bx + bw / 2, by + 4 * k, name, nw > bw - 8 * k ? ns * fmaxf(0.72f, (bw - 8 * k) / nw) : ns,
                        UI_FONT_BOLD, ui_alpha(UI_GREY, alpha), UI_ALIGN_CENTER, bw - 8 * k);
            value_text(bx + bw / 2, by + 20 * k, bh - 20 * k, v, 14 * k, ui_alpha(on ? UI_GREEN_HI : UI_GREEN, alpha),
                       bw - 8 * k);
        } else {
            label(bx + bw / 2, by, bh, name, fs, ui_alpha(tc, alpha), bw - 10 * k);
        }
        if (sw) {
            /* the switch's position: up, lit */
            ui_circle(bx + bw - 10 * k, by + 10 * k, 4 * k, ui_alpha(up ? UI_GREEN_HI : UI_GREY, alpha));
        }
    }
    /* the gear lever's place and the dial's, and the lever's lights */
    if (gear >= -2) {
        static const char *const k_g[7] = {"R", "N", "1", "2", "3", "4", "5"};
        const float gx = x + 585 * k, gy = y + 352 * k;
        for (int g = 0; g < 7; g++) {
            const int at = g == 0 ? -2 : g == 1 ? -1 : g - 1;
            const float lv = lights ? lights[31 + g] / 15.0f : 0;
            const float cx = gx + g * 34 * k;
            if (lv > 0) {
                ui_glow(cx + 8 * k, gy + 14 * k, 16 * k, ui_alpha(k_amber, 0.5f * lv * alpha));
            }
            ui_text(cx, gy, k_g[g], 26 * k, UI_FONT_BOLD,
                    ui_alpha(at == gear ? UI_GREEN_HI : lv > 0 ? k_amber : UI_GREY, alpha), UI_ALIGN_LEFT);
        }
    }
    /* the levers' names in their crosses, the dial's between its steps */
    label(x + 390 * k, y + 474 * k, 56 * k, T(S_SB_SIGHT), 12 * k, ui_alpha(UI_GREY, alpha), 84 * k);
    label(x + 665 * k, y + 474 * k, 56 * k, T(S_SB_AIM), 12 * k, ui_alpha(UI_GREY, alpha), 84 * k);
    ui_text_fit(x + 892 * k, y + 280 * k, T(S_SB_TUNER), 11 * k, UI_FONT_BOLD, ui_alpha(UI_GREY, alpha),
                UI_ALIGN_CENTER, 80 * k);
    if (tuner >= 0) {
        char t[16];
        snprintf(t, sizeof(t), "%d", tuner);
        ui_text(x + 892 * k, y + 298 * k, t, 22 * k, UI_FONT_BOLD, ui_alpha(UI_GREEN_HI, alpha), UI_ALIGN_CENTER);
    }
}
