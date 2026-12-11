/*
 * xbased front end — the Steel Battalion controller (#373): its inputs as
 * the settings bind them, and its panel as the screens draw it (sbc.c):
 * the game's page shows each control with what it's bound to, and the
 * panel opened over the game (its button, Back on a gamepad) presses the
 * ones nothing is bound to, lit as the game lights the real controller's.
 */
#ifndef NATIVE_APP_UI_SBC_H
#define NATIVE_APP_UI_SBC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The panel's buttons and switches in the report's order (NcSbcState's
 * bits 0-38), then the levers' and the sight stick's ways, the pedals, the
 * gear lever's and the radio dial's steps, and the panel on the screen */
enum {
    ISB_MAIN_WEAPON, ISB_SUB_WEAPON, ISB_LOCK_ON, ISB_EJECT, ISB_HATCH, ISB_IGNITION, ISB_START,
    ISB_OPEN_CLOSE, ISB_MAP_ZOOM, ISB_MODE_SELECT, ISB_SUB_MONITOR, ISB_ZOOM_IN, ISB_ZOOM_OUT,
    ISB_FSS, ISB_MANIPULATOR, ISB_LINE_COLOR, ISB_WASHING, ISB_EXTINGUISHER, ISB_CHAFF,
    ISB_TANK_DETACH, ISB_OVERRIDE, ISB_NIGHT_SCOPE, ISB_F1, ISB_F2, ISB_F3,
    ISB_WEAPON_MAIN, ISB_WEAPON_SUB, ISB_MAGAZINE, ISB_COMM1, ISB_COMM2, ISB_COMM3, ISB_COMM4, ISB_COMM5,
    ISB_SIGHT_CHANGE, ISB_FILTER, ISB_OXYGEN, ISB_FUEL, ISB_BUFFER, ISB_VT,
    ISB_AIM_UP, ISB_AIM_DOWN, ISB_AIM_LEFT, ISB_AIM_RIGHT,
    ISB_ROT_LEFT, ISB_ROT_RIGHT,
    ISB_SIGHT_UP, ISB_SIGHT_DOWN, ISB_SIGHT_LEFT, ISB_SIGHT_RIGHT,
    ISB_SLIDE, ISB_BRAKE, ISB_ACCEL,
    ISB_GEAR_UP, ISB_GEAR_DOWN, ISB_TUNER_LEFT, ISB_TUNER_RIGHT,
    ISB_PANEL,
    ISB_INPUTS
};
#define ISB_BUTTONS (ISB_VT + 1)
/* the five system switches: each press flips one, which stays */
#define ISB_IS_SWITCH(i) ((i) >= ISB_FILTER && (i) <= ISB_VT)

/* Its name in the settings ("hatch", "accel") and on the screens */
const char *sbc_input_key(int input);
const char *sbc_input_label(int input);
/* A title made for it (Steel Battalion, Line of Contact): player 1's port
 * shows it on auto */
bool sbc_title(uint32_t title_id);

/* ---- the panel's picture ---- */

/* The controls drawn, each a box in the panel's 1000 x 600 space */
typedef struct SbcBox {
    int input;          /* ISB_* */
    int16_t x, y, w, h;
    int8_t light;       /* its light in nc_sbc_lights' order, -1 none */
} SbcBox;
int sbc_boxes(void);
const SbcBox *sbc_box(int i);
/* The box nearest from box `from` in a direction (dx, dy: -1, 0, 1), or
 * `from` when there's none that way */
int sbc_box_move(int from, int dx, int dy);
/* The box of an input, -1 none */
int sbc_box_of(int input);

/* The panel drawn at (x, y), w wide (its height w * 0.6): each box with
 * its name and, when value is given, the text it returns (what it's bound
 * to); lit as lights (NC_SBC_LIGHTS, 0..15, NULL none); sel the box
 * framed (-1 none); switches the system switches' positions (bit n:
 * ISB_FILTER + n up); gear the gear lever's (-2 R, -1 N, 1..5) and tuner
 * the dial's (-1: neither shown) */
typedef void (*SbcValueFn)(int input, char *out, size_t n);
void sbc_draw(float x, float y, float w, float alpha, int sel, const uint8_t *lights, SbcValueFn value,
              uint8_t switches, int gear, int tuner);

#endif
