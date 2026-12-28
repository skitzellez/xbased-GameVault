/*
 * The original Xbox's own controllers (the Duke, the Controller S) on a Mac,
 * through a USB adapter. macOS has no driver for them: xbased reads them over
 * USB itself and gives each to SDL as a virtual gamepad.
 */
#ifndef NATIVE_APP_MAC_OG_PAD_H
#define NATIVE_APP_MAC_OG_PAD_H

#include <SDL3/SDL.h>

/* Looks for the pads from now on, those plugged in later too (SDL's gamepads up first) */
void og_pad_start(void);
/* Their motors stopped and the pads let go, as xbased closes */
void og_pad_stop(void);
/* How hard a button of one of these pads is pressed, 0..1 (-1: not one of
 * them, or a button without a reading) */
float og_pad_pressure(SDL_Gamepad *g, int button);

#endif
