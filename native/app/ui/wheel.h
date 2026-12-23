/*
 * xbased front end — steering wheels (wheel.c, #556): the joysticks SDL
 * reports as wheels, kept apart from the gamepads and read raw, their
 * buttons and axes as the wheel numbers them (a wheel's own buttons have no
 * gamepad name), each pedal's rest found as the wheel is opened.
 *
 * An element of a wheel is a code: 0 none, 1 + button, WH_AXIS + axis * 4 +
 * how (0 the whole travel from its rest, a pedal's; 1 its positive half; 2
 * its negative half), WH_HAT + hat * 4 + direction (up, right, down, left).
 * An element of another controller that is neither a gamepad nor a wheel
 * (pedals on a USB cable of their own, a shifter: #801) is WH_EXT + its
 * place among those * WH_EXT_DEV + the element's code on it.
 * The menu and the game share the list (both open the wheels by it).
 */
#ifndef NATIVE_APP_UI_WHEEL_H
#define NATIVE_APP_UI_WHEEL_H

#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WH_MAX 4
#define WH_AXIS 1000
#define WH_HAT 3000
#define WH_EXT 10000
#define WH_EXT_DEV 4000

/* What a game gets from a wheel: the Duke's inputs a steering wheel
 * drives (its report is the Duke's): the steering on the left stick's X,
 * the pedals on the triggers, the paddles on the gears Forza and its kind
 * set (B up, X down) */
enum {
    IW_STEER_L, IW_STEER_R, IW_GAS, IW_BRAKE, IW_A, IW_B, IW_X, IW_Y, IW_BLACK, IW_WHITE, IW_START, IW_BACK,
    IW_UP, IW_DOWN, IW_LEFT, IW_RIGHT, IW_GEAR_UP, IW_GEAR_DOWN,
    IW_INPUTS
};

/* The wheels SDL has now opened, the ones gone closed; true when the list changed. */
bool wh_sync(void);
/* A device worth opening (not one looked at and left, nor one that failed
 * three times), and one that wasn't opened: unwanted, or it failed */
bool wh_may_open(SDL_JoystickID id);
void wh_not_opened(SDL_JoystickID id, bool unwanted);
/* A joystick that is a wheel (kept out of the gamepads). */
bool wh_is_wheel(SDL_JoystickID id);
int wh_count(void);                     /* open wheels, in the order plugged in */
SDL_Joystick *wh_joystick(int k);
const char *wh_name(int k);
/* Its model as the settings name it ("046d_c262"), the same for every one of that model */
void wh_model(int k, char *out, size_t n);
/* Known: SDL has a gamepad mapping for it (its defaults come from it) */
bool wh_known(int k);
/* Its turn lock to lock, degrees (the model's, else 900) */
int wh_range(int k);
/* The default element for one of the game's inputs */
int wh_default(int k, int input);
/* An element's reading now, 0..1 */
float wh_value(int k, int code);
/* An element just pressed or pushed most of its way (the remapping), 0 none;
 * called every frame while one is awaited, so a held one isn't taken */
int wh_moved(int k);
/* "Button 13", "Axis 3", "Axis 1 +", "Hat up"; another controller's with its name first */
void wh_code_name(int code, char *out, size_t n);
/* As the settings keep it ("b12", "a2", "a0+", "a0-", "h0u"; another controller's "x0a1")
 * and back (-1: not one) */
void wh_code_str(int code, char *out, size_t n);
int wh_code_parse(const char *s);
/* The input's name in the settings ("steerl", "gas", "gearup") */
const char *wh_input_key(int input);

struct NcWheelForce;
/* The k-th wheel's own force, a Chihiro game's motor (nc_wheel_force) at
 * gain 0..1 through its force feedback (DirectInput, evdev), opened the
 * first time; NULL: nothing (its effects at rest). False: it has none (its
 * rumble then). */
bool wh_force(int k, const struct NcWheelForce *f, float gain);

#endif
