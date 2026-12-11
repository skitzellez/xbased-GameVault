#pragma once
/* One xbased a data folder (#590): one dashboard and one game at a time.
 *
 * Two lock files in the data folder, each held by the processes it stands
 * for until they end (the system lets go of a process's as it ends, a crash
 * too): dash.lock the dashboard's, its process id in it; game.lock a game's
 * session, passed on from run to run as the game starts again (a relaunch, a
 * state loaded, Restart), so no other game gets in between. Another
 * dashboard started (the AppImage or xbased.exe opened twice, a game started
 * on its own going back to one) asks the one there to come to the front and
 * goes; another game started while one plays goes at once. The Xbox: one
 * process for all (uwp.h), none of this.
 *
 * Where the data folder's file system has no locks, all as before. */

#include <stdbool.h>

#define XS_UNKNOWN (-2L)

/* the dashboard's, at its start: false, another dashboard of this folder
 * runs (asked to come to the front); true, this one's the dashboard */
bool xs_dash_claim(void);

/* the dashboard on its way out (its window still to go): its claim let go
 * now, another opened meanwhile the dashboard at once */
void xs_dash_drop(void);

/* a game's run, at its start: false, another game of this folder runs; a
 * run started again takes its run's claim (xs_pass_on) */
bool xs_game_claim(void);

/* the X11 frame's (win_frame.c), its run forked: the claim the run's alone,
 * so it ends with the runs, not the frame's linger after them */
void xs_game_drop(void);

/* a game of this folder runs (any process's) */
bool xs_game_running(void);

/* the dashboard of this folder running now: its process id; 0 none; -1 one
 * runs, its id not written yet; XS_UNKNOWN, this folder can't tell */
long xs_dash_pid(void);

/* the dashboard asked to come to the front (dash_pid: xs_dash_pid's, for
 * Windows to let it take the foreground) */
void xs_raise_ask(long dash_pid);

/* the dashboard's: true once for each ask */
bool xs_raise_taken(void);

#ifdef _WIN32
/* run_again's (Windows): the claim's handle, inheritable, for the next run's
 * process (xb_spawn_inherit); NULL, none */
void *xs_pass_on(void);
/* ... and not inheritable again, the next run started or not */
void xs_pass_done(void);
#else
/* run_again's (Linux), in the process about to exec the next run: the
 * claim kept through the exec, its file for the next run to take */
void xs_pass_on(void);
#endif

#ifndef _WIN32
/* Wayland: this process's windows taken down, and the compositor having read
 * that, before its connection drops (an exit, an exec): GNOME's mutter 46
 * crashed when a client went with a window still exported (xdg-foreign). At
 * most 1 s. Other displays: nothing. */
void xs_wl_settle(void);
#else
static inline void xs_wl_settle(void) {}
#endif
