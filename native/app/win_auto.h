/*
 * xbased (xbased for PC) — scripted input and pictures (win_auto.c): a run
 * driven and looked at without the desktop (tests, profiles).
 */
#ifndef NATIVE_APP_WIN_AUTO_H
#define NATIVE_APP_WIN_AUTO_H

#include "native/dev/usb.h"

/* XBASED_AUTO="<s>:<action>,...": at s seconds since the first process of
 * the run started (relaunches go on with its clock), the action. Actions:
 * a button pressed for 0.2 s (A B X Y BLACK WHITE LT RT START BACK UP DOWN
 * LEFT RIGHT LS RS, the sticks LUP LDOWN LLEFT LRIGHT RUP RDOWN RLEFT
 * RRIGHT), or held for d seconds (<button>*<d>), a stick pushed part of the
 * way (<stick>=<0..1>, LUP=0.3*2: a third up for 2 s); "shot" (a picture of the
 * window, XBASED_AUTO_DIR\shot_<s>.bmp, the exe's shots folder by default);
 * "prof <secs>" (the vCPU's profile, XBASED_PROF's, from then); "save <slot>"
 * and "load <slot>" (the front end's states, F5 and F8's); "test" and
 * "service" (an arcade cabinet's buttons, the in-game menu's); "card"
 * (player 1's card in its reader or out, the menu's row too); "ff" (fast
 * forward on or off, its shortcut's); "quit".
 * XBASED_AUTO_CMD=<file>: the same actions, one per line, done as
 * they are appended ("shot <name>" names the picture). */
void nc_auto_init(const char *exe_dir, void (*save)(int slot), void (*load)(int slot));
#ifdef XBASED_DEVCTL
/* One action now (dev control): the scripted inputs on from then. */
void nc_auto_act(const char *a);
#endif
/* what "dash" calls: the game's session over, back to the dashboard */
void nc_auto_set_dash(void (*dash)(void));
/* The virtual wheel's action ("axis 0 -20000", "button 3 1", "hat 1",
 * "off"), the game's and the menu's (VWHEEL) */
void nc_auto_vwheel(const char *a);
/* ... and a virtual joystick's that has no gamepad mapping, the second of a
 * kind with 1 ("0 button 3 1", "1 axis 0 -32768", "0 hat 1", "0 off"): VJOY
 * (dev control) */
#ifdef XBASED_DEVCTL
void nc_auto_vjoy(const char *a);
#endif
/* (win_main.c) an arcade cabinet's Test (true) or Service button pressed */
void nc_win_cabinet_press(bool test);
/* (win_main.c) player 1's card put in its reader or taken out */
void nc_win_card_toggle(void);
/* (win_main.c) fast forward's toggle */
void nc_win_ff_toggle(void);
/* Each pass of the window's loop: the actions due. */
void nc_auto_tick(void);
/* Player 1's state with the scripted buttons held now. */
void nc_auto_pad(NcPadState *s);
/* The "menu" action happened since the last look (the in-game menu). */
bool nc_auto_take_menu(void);
/* The command file's lines so far skipped (the in-game menu read them). */
void nc_auto_resync(void);

#endif
