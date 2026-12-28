/*
 * xbased front end — controller mapping (input_map.c): which key and which
 * gamepad button or axis drive each of the Duke's inputs, per player, as
 * the settings files keep it ("map.p1.a=Space|b0"), the devices players get
 * ("pad.p2=auto|keyboard|none|pad2"), and the keyboard shortcuts.
 */
#ifndef NATIVE_APP_UI_INPUT_MAP_H
#define NATIVE_APP_UI_INPUT_MAP_H

#include "native/app/ui/config.h"
#include "native/app/ui/i18n.h"
#include "native/app/ui/sbc.h"
#include "native/app/ui/wheel.h"

#include <SDL3/SDL.h>
#include <stdint.h>

enum {
    IM_A, IM_B, IM_X, IM_Y, IM_BLACK, IM_WHITE, IM_LT, IM_RT, IM_START, IM_BACK, IM_LS, IM_RS,
    IM_DUP, IM_DDOWN, IM_DLEFT, IM_DRIGHT,
    IM_LUP, IM_LDOWN, IM_LLEFT, IM_LRIGHT, IM_RUP, IM_RDOWN, IM_RLEFT, IM_RRIGHT,
    /* held: the face buttons pressed at press.amount (the Duke's are
     * pressure sensitive: MGS2 aims on a light press of X and fires on a
     * full one, #420) */
    IM_PRESS,
    IM_INPUTS
};
/* How a button reaches the game (#543): as it is; toggle, a press holding it
 * down until the next press (a game that wants a crouch held); hold, a
 * press and the release each tapping it (a game that toggles its sights:
 * aimed while held). The buttons and the d-pad have one, IM_A..IM_DRIGHT. */
enum { IM_MODE_NORMAL, IM_MODE_TOGGLE, IM_MODE_HOLD, IM_MODE_COUNT };
#define IM_MODES (IM_DRIGHT + 1)

/* (IM_HK_TURBO_TOGGLE: fast forward on until pressed again, #404; IM_HK_FPS:
 * the frame rate's counter's next level, then off, #468 #787; IM_HK_TEST,
 * IM_HK_SERVICE: an arcade cabinet's Test and Service buttons, held while
 * held, for the test menus' long runs of presses) */
enum { IM_HK_MENU, IM_HK_SAVE, IM_HK_LOAD, IM_HK_TURBO, IM_HK_TURBO_TOGGLE, IM_HK_PAUSE, IM_HK_SHOT, IM_HK_FULL,
       IM_HK_FPS, IM_HK_TEST, IM_HK_SERVICE, IM_HOTKEYS };

/* The Duke's state, as the core's NcPadState (usb.h) holds it. */
typedef struct ImPad {
    uint16_t buttons;       /* d-pad 1 2 4 8, Start 0x10, Back 0x20, LS 0x40, RS 0x80 */
    uint8_t analog[8];      /* A B X Y black white LT RT */
    int16_t lx, ly, rx, ry;
} ImPad;

const char *im_input_label(int i);
enum UiStr im_hotkey_label(int h);

/* dashboard: names and edits */
/* An input's key's name ("-" none) and its controller's element's ("-"
 * none); and the element itself (0 none, 1 + button, 1000 + axis * 2 +
 * negative), the Duke's picture's (dash_pad.c, #455) */
void im_binding_parts(const Config *c, int player, int input, char *key, size_t kn, char *pad, size_t pn);
int im_binding_pad(const Config *c, int player, int input);
void im_bind_key(Config *c, int player, int input, SDL_Keycode k);
void im_bind_button(Config *c, int player, int input, int button);
void im_bind_axis(Config *c, int player, int input, int signed_axis);   /* (axis + 1) * sign */
/* a second element of the controller's for the input, the first one kept
 * (either one presses it: a button and a back paddle, #760) */
void im_bind_button2(Config *c, int player, int input, int button);
void im_bind_axis2(Config *c, int player, int input, int signed_axis);
void im_unbind(Config *c, int player, int input);
/* a button's mode (IM_MODE_*), and the next one in turn (delta +1 or -1)
 * after the one shown, in c (shown: the controls as they are, a game's own
 * over the global ones; c itself for the global ones) */
int im_mode(const Config *c, int player, int input);
void im_cycle_mode(Config *c, const Config *shown, int player, int input, int delta);
void im_clear_map(Config *c, int player);
/* c's keyboard as it was set up until 1.4.7, whose default keys were others
 * (#893): the keys it had left at the default written with it (a game's own
 * settings, base the global ones: those base has no line for); one only
 * written beside a controller's change takes the new default. True if c had
 * any. */
bool im_keys_migrate(Config *c, const Config *base);
void im_device_name(const Config *c, int player, char *out, size_t n);
void im_cycle_device(Config *c, int player, int delta);
/* A player's device as the settings have it: IM_DEV_NONE, IM_DEV_KEYBOARD,
 * IM_DEV_TOUCH (Android: the touch screen's controller), 0 auto, k the k-th
 * gamepad, IM_DEV_WHEEL + k the k-th wheel */
#define IM_DEV_TOUCH (-3)
#define IM_DEV_NONE (-2)
#define IM_DEV_KEYBOARD (-1)
#define IM_DEV_WHEEL 100
/* Android: a controller whose L2 and R2 are keys (no trigger axes) gets
 * them as the triggers, before it's opened as a gamepad (#829). Nothing
 * elsewhere. */
void im_digital_triggers(SDL_JoystickID id);
int im_device(const Config *c, int player);
/* The player the touch screen's controller plays, -1 none: the first set to
 * it, or on auto player 1 while no controller is connected (Android; -1
 * elsewhere). From the devices as resolved, or from the settings. */
int im_touch_player_of(const int device[4]);
int im_touch_player(const Config *global, const Config *game);
/* A game's own device for a player ("pad.p1" in its settings, "auto" one
 * too), the global one's when it has none; and the game's in turn, none of
 * its own (the global one) before the first */
bool im_device_own(const Config *game, int player);
int im_device_for(const Config *global, const Config *game, int player);
void im_cycle_game_device(Config *game, int player, int delta);

/* A game's own controls ("map.custom", on from the first change on its
 * screens): the inputs it has its own binding or mode for, of any player,
 * the controller or the wheel or Steel Battalion's controller; the rest the
 * global ones'. On, with none yet (any old ones left from before, gone);
 * off, all of its own gone. */
bool im_custom(const Config *game);
void im_custom_set(Config *game, bool on);
/* off once none of its own is left */
void im_custom_tidy(Config *game);
/* the controls a game has: the global ones, its own over them (out a copy
 * to show, never saved) */
void im_merge(Config *out, const Config *global, const Config *game);
/* The keyboard and mouse among the devices: always on a computer, on the
 * Xbox while one is plugged in (without, it looks like a console) */
bool im_keyboard(void);

/* The kind of controller a port shows the game ("kind.p1", what the console
 * sees): auto, as its device is (a wheel a wheel, the rest the Duke) and
 * the game is (Steel Battalion's controller on player 1's port in its
 * games, #373), or one chosen, plugged into that port for every game as on
 * a console. A game's own choice comes first, then what the game needs
 * (Steel Battalion's controller, a light gun), then the global one.
 * (NC_XID_*'s order.) */
enum { IM_KIND_AUTO = -1, IM_KIND_PAD, IM_KIND_WHEEL, IM_KIND_SBC, IM_KIND_GUN, IM_KINDS };
int im_kind_set(const Config *c, int player);       /* the setting in c: IM_KIND_AUTO if none */
void im_cycle_kind(Config *c, int player, int delta);
const char *im_kind_name(int kind);
/* The kind a port shows: the game's setting (game_set), else what the game
 * needs, else the global setting (global_set), else as the device is
 * (title_id: the game's, 0 none) */
int im_kind_of(int game_set, int global_set, int player, bool device_is_wheel, uint32_t title_id);

/* A steering wheel's inputs (IW_*, wheel.h) as a player's gamepad and keys
 * give them ("whl.p1.gas=W|a5+", the Duke's syntax), and as a wheel's own
 * elements give them, by its model ("wheel.046d_c262.gas=a2"), with its
 * degrees for a full turn in the game ("wheel.046d_c262.deg=270"). wheel:
 * the k-th open wheel, -1 a gamepad and keys. */
const char *im_wheel_label(int input);
void im_wbinding_parts(const Config *c, int player, int wheel, int input, char *key, size_t kn, char *el,
                       size_t en);
/* The steering's (input IW_STEER_L) or the d-pad's (IW_UP) elements as one
 * name, when they are one axis's halves or one hat's (a stick's X, the
 * gamepad's d-pad): "Axis 1", "D-pad"; false when they aren't */
bool im_wgroup_name(const Config *c, int player, int wheel, int input, char *out, size_t n);
void im_wbind_key(Config *c, int player, int input, SDL_Keycode k);
void im_wbind_button(Config *c, int player, int input, int button);
void im_wbind_axis(Config *c, int player, int input, int signed_axis);
void im_wbind_code(Config *c, int wheel, int input, int code);
void im_wunbind(Config *c, int player, int wheel, int input);
void im_wclear(Config *c, int player, int wheel);
int im_wheel_degrees(const Config *c, int wheel);
void im_set_wheel_degrees(Config *c, int wheel, int deg);
/* The wheel set up: SDL knows it, or its elements were set */
bool im_wheel_ready(const Config *c, int wheel);
/* The Steel Battalion controller's inputs (ISB_*, sbc.h) as a player's
 * gamepad and keys give them ("sbc.p1.hatch=H|b3", the Duke's syntax) */
void im_sbinding_parts(const Config *c, int player, int input, char *key, size_t kn, char *el, size_t en);
void im_sbind_key(Config *c, int player, int input, SDL_Keycode k);
void im_sbind_button(Config *c, int player, int input, int button);
void im_sbind_axis(Config *c, int player, int input, int signed_axis);
void im_sunbind(Config *c, int player, int input);
void im_sclear(Config *c, int player);
/* A light gun's inputs as a player's gamepad and keys give them
 * ("gun.p1.trigger=Mouse Left|a5+", the Duke's syntax): the trigger (its A),
 * a shot off the screen (a reload), its sight moved four ways (the mouse
 * points it where the pointer is, whatever is bound), its buttons, its
 * d-pad and its thumbstick (sThumbRX, RY) */
enum {
    IG_TRIGGER, IG_RELOAD, IG_AIM_UP, IG_AIM_DOWN, IG_AIM_LEFT, IG_AIM_RIGHT,
    IG_B, IG_X, IG_Y, IG_BLACK, IG_WHITE, IG_START, IG_BACK,
    IG_UP, IG_DOWN, IG_LEFT, IG_RIGHT, IG_TUP, IG_TDOWN, IG_TLEFT, IG_TRIGHT,
    IG_INPUTS
};
const char *im_gun_label(int input);
void im_gbinding_parts(const Config *c, int player, int input, char *key, size_t kn, char *el, size_t en);
int im_gbinding_pad(const Config *c, int player, int input);
void im_gbind_key(Config *c, int player, int input, SDL_Keycode k);
void im_gbind_button(Config *c, int player, int input, int button);
void im_gbind_axis(Config *c, int player, int input, int signed_axis);
void im_gunbind(Config *c, int player, int input);
void im_gclear(Config *c, int player);
void im_hotkey_name(const Config *c, int h, char *out, size_t n);
/* A shortcut's key with the modifiers held (SDL_KMOD_*: Ctrl, Alt and
 * Shift kept), as "Ctrl+Alt+Shift+F5"; a modifier alone isn't one. */
void im_set_hotkey(Config *c, int h, SDL_Keycode k, SDL_Keymod mod);
/* A shortcut's key taken off ("none", #468): the shortcut has none, the key
 * goes to the game alone. The menu's can't be: false. */
bool im_clear_hotkey(Config *c, int h);

/* A shortcut's controller combination: none, the Guide button alone (a tap),
 * Guide with another button, the touchpad, Share, a back paddle or another
 * extra button alone (buttons the Xbox controller hasn't: no game can mean
 * them; a handheld's own, as a Retroid's M1 and M2, outside SDL's mapping:
 * by their number, #813), or Back with another button for controllers
 * without a Guide button (the game sees Back pressed, not the button with
 * it) (hkpad.<shortcut>). */
enum { IM_HKP_NONE, IM_HKP_GUIDE, IM_HKP_TOUCHPAD, IM_HKP_SHARE, IM_HKP_WITH,
       IM_HKP_BACK_WITH = IM_HKP_WITH + 64,     /* IM_HKP_WITH / IM_HKP_BACK_WITH + SDL button */
       IM_HKP_ALONE = IM_HKP_BACK_WITH + 64,    /* + SDL button: a paddle, MISC2-6 */
       IM_HKP_RAW = IM_HKP_ALONE + 64 };        /* + the joystick's button: one SDL's mapping hasn't */
int im_hkpad_count(void);                   /* the choices, for the settings' row */
const char *im_hkpad_value(int i);          /* "none", "guide", "guide+a", ... */
const char *im_hkpad_label(int i);          /* "Guide + A" */
const char *im_hkpad_default(int h);
/* the setting a shortcut's controller combination is kept in (hkpad.<name>) */
void im_hkpad_key(int h, char *out, size_t n);
/* a value's label ("button17": "Button 17"), one the list hasn't too */
void im_hkpad_label_of(const char *v, char *out, size_t n);
/* the value of a code (the button pressed for it), "" if none */
void im_hkpad_value_of(int code, char *out, size_t n);
/* a gamepad button the game never has (alone it can be a shortcut) */
bool im_hkp_alone(int sdl_button);
/* a joystick's button that its gamepad mapping doesn't use (a handheld's
 * extra buttons on Android, #813): its number, else -1 */
int im_pad_extra_button(SDL_JoystickID id, int raw);

/* The mouse's buttons, bound in a key's place ("Mouse Left"): this flag
 * and SDL's button (SDL_BUTTON_LEFT..X2); no key's code has it. */
#define IM_KEY_MOUSE 0x10000000u

/* The face buttons' layout (pad.face, global): "nintendo" swaps A and B,
 * and X and Y (A on the right, B at the bottom, as Nintendo prints them),
 * everywhere a controller's buttons are read: the menus, the games, the
 * buttons assigned and the shortcuts (#337). im_face turns a button SDL
 * reports by position into the one it stands for, and back. */
void im_set_face(const Config *global);
int im_face(int button);
/* An original Xbox pad's white or black on Linux's xpad driver (raw
 * joystick buttons SDL's gamepad mapping leaves out): the shoulder button
 * it stands for in the menus, white LB and black RB (#793). -1: not one. */
int im_duke_bw_shoulder(SDL_JoystickID id, int raw);

/* the game: the mapping resolved (the game's file over the global one) */
typedef struct ImMap {
    SDL_Keycode key[4][IM_INPUTS];
    int pad[4][IM_INPUTS];      /* 0 none; 1 + button; 1000 + axis * 2 + (negative) */
    int pad2[4][IM_INPUTS];     /* a second one, the same way (#760) */
    int device[4];              /* im_device's */
    int kind[4];                /* IM_KIND_*: the game's choice (auto: none, im_kind_of) */
    int kind_global[4];         /* and the global one */
    /* the wheel's inputs: a gamepad's and keys (whl.pN), and the wheels'
     * own by model (wheel.<model>.<input>; -1: the wheel's default) */
    SDL_Keycode wkey[4][IW_INPUTS];
    int wpad[4][IW_INPUTS];
    int nwm;
    char wm_model[8][12];
    int wm_src[8][IW_INPUTS];
    int wm_deg[8];
    /* the Steel Battalion controller's (sbc.pN) */
    SDL_Keycode skey[4][ISB_INPUTS];
    int spad[4][ISB_INPUTS];
    /* a light gun's (gun.pN) */
    SDL_Keycode gkey[4][IG_INPUTS];
    int gpad[4][IG_INPUTS];
    SDL_Keycode hotkey[IM_HOTKEYS];
    uint8_t hk_mod[IM_HOTKEYS];     /* 1 Ctrl, 2 Alt, 4 Shift: held with the key */
    int hk_pad[IM_HOTKEYS];         /* IM_HKP_* */
    unsigned ff_speed;              /* ff.speed: how many times as fast fast forward goes (#910) */
    /* each stick's own, [0] the left one and [1] the right one (im_stick_value) */
    float deadzone[2];
    float stick_antidz[2];      /* the least a stick out of its dead zone gives, 0..1 */
    float stick_range[2];       /* the output's scale, 1 = the stick's own */
    bool stick_round[2];        /* shape "round": the stick's circle kept, not the Duke's square */
    bool curve_on[2];           /* a response curve other than linear (#356) */
    float curve[2][4];          /* ... the output at 20, 40, 60 and 80 % of the travel, 0..1 */
    uint8_t linvert, rinvert;   /* stick.linvert, stick.rinvert: the axes turned over, 1 X, 2 Y */
    float trigger_dz;           /* trigger.deadzone: travel ignored at the start, 0..1 */
    float trigger_full;         /* trigger.full: the travel that is already a full press */
    float press_amount;         /* press.amount: the face buttons' pressure while IM_PRESS is held, 0..1 */
    bool rumble;
    float rumble_gain;          /* rumble: its strength, 1 = the game's own (0..3, the game's over the global) */
    uint8_t mode[4][IM_MODES];  /* each button's IM_MODE_* (mode.p1.a), with the mapping */
    bool dc_pause;          /* a player's controller gone mid-game: the menu (pad.dcpause, #400) */
    bool bg_ignore;         /* the controllers not the game's while its window isn't in front (pad.bgignore, #592) */
    /* the mouse (#255): the stick it moves (mouse.stick: 0 none, 1 left, 2
     * right) and how fast (mouse.sens, 1 = 100%), the game's over the global */
    int mouse_stick;
    float mouse_sens;
    int gun_sight;          /* gun.sight: the light guns' sights drawn, 2 all, 1 those aimed with a stick or keys, 0 none */
    bool gun_point;         /* gun.aim=point: a stick's push is where the sight is, the middle at rest (#771) */
} ImMap;
void im_resolve(ImMap *m, const Config *global, const Config *game);
/* Fast forward's speed (ff.speed, #910): 4 unless set, at most the 16 the
 * console's own can go to (nc_speed_set) */
#define IM_FF_SPEED 4

/* The sticks' settings, each stick its own (#404): stick.ldeadzone,
 * stick.lantidz, stick.lrange and stick.lshape for the left one, the same
 * with "r" for the right one. The keys of before, without a side
 * (deadzone, stick.antidz, stick.range, stick.shape), set both sticks.
 * The response curve (#356): stick.lcurve linear, relaxed, aggressive,
 * strong or custom, custom's points stick.lcp1-4 (the output in % at 20,
 * 40, 60 and 80 % of the travel). */
enum { IM_SK_DEADZONE, IM_SK_ANTIDZ, IM_SK_RANGE, IM_SK_SHAPE, IM_SK_CURVE, IM_SK_CP1, IM_SK_CP2, IM_SK_CP3,
       IM_SK_CP4, IM_SK_COUNT };
const char *im_stick_key(int stick, int what);
/* A stick's setting as it applies: the game's own (its side's key, else the
 * one for both sticks), else the global one the same way; NULL when none
 * is set. game may be NULL. */
const char *im_stick_value(const Config *game, const Config *global, int stick, int what);
/* A file's keys for both sticks turned into each side's (a side already
 * set keeps its value), so the two can be set apart; true when it changed. */
bool im_stick_split(Config *c);
/* A stick's response curve as it applies (game may be NULL): its four
 * points (0..1) in out; false when it's linear. */
bool im_stick_curve(const Config *game, const Config *global, int stick, float out[4]);
/* How far a round stick goes on a diagonal, of its push straight: past the
 * circle, as controllers' sticks do (im_stick). Between what one gives there
 * (some 1.1) and the square's corners (1.41). */
#define IM_STICK_PAST 1.2f
/* A stick's position (x, y: -1..1, up positive) as the title gets it,
 * -1..1 on each axis: the dead zone, the shape and the range applied. */
void im_stick(float x, float y, float deadzone, float antidz, float range, bool round, float *ox, float *oy);
/* ... with a response curve (its four points, NULL linear) between the dead
 * zone and the anti dead zone */
void im_stick_c(float x, float y, float deadzone, float antidz, float range, bool round, const float *curve,
                float *ox, float *oy);
/* A trigger's travel (0..1) as the title gets it, 0..1: nothing up to the
 * dead zone, full from full on, in proportion between. */
float im_trigger(float a, float deadzone, float full);

/* The mouse held by the game's window (win_main.c): its moves (pixels,
 * raw), and its buttons (SDL_BUTTON_MASK) as they are now; held false lets
 * them go (the stick back to the centre, the buttons up). im_read_mouse gives
 * them to the player it's called with mouse true for: the moves since its
 * last read as a speed, the stick pushed in proportion. */
void im_mouse_move(float dx, float dy);
void im_mouse_buttons(uint32_t mask, bool held);
void im_read_mouse(const ImMap *m, int p, const bool *keys, SDL_Gamepad *pad, bool mouse, ImPad *out);
/* Player p's state as a steering wheel gives it (IW_*): the k-th open
 * wheel's elements (wheel -1: none), keys, a gamepad and the mouse, whose
 * moves sideways turn it */
void im_read_wheel(const ImMap *m, int p, int wheel, const bool *keys, SDL_Gamepad *pad, bool mouse, ImPad *out);
/* The same before it becomes the Duke's: each input's reading (0..1) and
 * the steering (-1..1, right positive) */
void im_wheel_inputs(const ImMap *m, int p, int wheel, const bool *keys, SDL_Gamepad *pad, bool mouse,
                     float v[IW_INPUTS], float *steer);
/* Player p's state as the Steel Battalion controller gives it (NcSbcState's
 * fields, usb.h): keys, a gamepad and the mouse (it moves the aiming
 * lever), with `extra` the inputs the panel on the screen presses (bit
 * ISB_*); the system switches flip, the gear lever and the dial step on
 * their inputs' presses. down: the inputs down now (bit ISB_*). */
struct NcSbcState;
void im_read_sbc(const ImMap *m, int p, const bool *keys, SDL_Gamepad *pad, bool mouse, uint64_t extra,
                 struct NcSbcState *out, uint64_t *down);
/* Player p's light gun's inputs (IG_*) as bound, each 0..1: keys, a
 * gamepad and the mouse's buttons down for it (SDL_BUTTON_MASK) */
void im_gun_inputs(const ImMap *m, int p, const bool *keys, SDL_Gamepad *pad, uint32_t mouse,
                   float v[IG_INPUTS]);
/* Whether one of its inputs (ISB_*) is held now */
bool im_sbc_held(const ImMap *m, int p, const bool *keys, SDL_Gamepad *pad, bool mouse, int input);
/* Where player p's switches (bit n: ISB_FILTER + n up), gear lever (-2 R,
 * -1 N, 1..5) and dial (0..15) are */
void im_sbc_status(int p, uint8_t *switches, int *gear, int *tuner);
/* ... set there (a state's, nc_sbc_restored) */
void im_sbc_seed(int p, uint8_t switches, int gear, int tuner);

/* The buttons' modes (#543) on player p's read state, now_ms the time it was
 * read: toggled buttons held down until pressed again, held ones tapped as
 * they go down and as they come up. Called once a read, in order. */
void im_apply_modes(const ImMap *m, int p, ImPad *io, uint64_t now_ms);
/* a game's rumble (0..65535 each motor) at the strength set */
uint16_t im_rumble(const ImMap *m, uint16_t v);

#endif
