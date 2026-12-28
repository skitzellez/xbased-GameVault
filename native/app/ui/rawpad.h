/*
 * xbased front end — the joysticks SDL has no gamepad mapping for (rawpad.c),
 * the generic DirectInput pads. One of them gets the usual layout of those,
 * and a player, once a button of it is pressed, not as it is found: some
 * never send a thing (the Xbox lists a second "Xbox One Game Controller"
 * that isn't one, vJoy its devices), and some are the other half of a
 * controller already there and send what it does. Given a player at once,
 * the first held its stick up and left for good (#778), and the second
 * moved player 2 with player 1.
 * The menu and the game share the list.
 */
#ifndef NATIVE_APP_UI_RAWPAD_H
#define NATIVE_APP_UI_RAWPAD_H

#include <SDL3/SDL.h>
#include <stdbool.h>

/* The ones connected now looked over: as a joystick comes or goes, and as a
 * loop that takes SDL's events begins. */
void rp_look(void);
/* A button of theirs pressed (each pass of that loop): its joystick is a
 * gamepad from then on, SDL_EVENT_GAMEPAD_ADDED telling of it. */
void rp_tick(void);
/* A gamepad by the layout of another of its kind, none of its own buttons
 * pressed yet: no player's. */
bool rp_waits(SDL_JoystickID id);

#endif
