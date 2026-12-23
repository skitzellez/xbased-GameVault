/*
 * xbased front end — the mouse pointer: xbased's own, a green dart in the
 * dashboard's colours (a light top, the console's green below, a dark edge
 * and a soft glow), drawn here at the display's scale rather than an image
 * scaled up. xbased's window takes it, the dashboard's and the games'.
 */
#ifndef XBASED_POINTER_H
#define XBASED_POINTER_H

#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>

/* xbased.ini's pointer=system: the system's own pointer in place of
 * xbased's, everywhere (#772). Only in the file, not in the settings. */
bool ptr_system(void);

/* The pointer set for SDL's windows in this process (made once, at the
 * window's display scale); shown or hidden as before. */
void ptr_install(SDL_Window *win);

#ifdef XBASED_UWP
/* The pointer hidden (SDL_HideCursor). On the Xbox SDL3-uwp shows its arrow
 * for that while no window has the mouse, so always there: the window's
 * own pointer is taken off as well. */
void ptr_hide(SDL_Window *win);
#endif

#endif
