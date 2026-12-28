#pragma once
/* One xbased a data folder (#590): the dashboard and every game run in the
 * one process that holds the folder's lock file (dash.lock, held until the
 * process ends: the system lets go of it as it ends, a crash too). Another
 * xbased started on the same folder (the AppImage or xbased.exe opened
 * twice, a launcher starting a game) asks the one there to come to the
 * front, with the game it was started with, which that one plays if it's
 * in its dashboard; then it goes. The Xbox and Android: one app, none of
 * this.
 *
 * Where the data folder's file system has no locks, all as before. */
#include <stdbool.h>
#include <stddef.h>

/* xbased's start: true, this one has the folder; false, another xbased of
 * this folder runs, asked to come to the front (disc: the game to play
 * there, or NULL; opts[0..nopts) its options) */
bool xs_claim(const char *disc, const char *const *opts, int nopts);
/* Polled a few times a second: true once for each ask to come to the
 * front, disc then the game asked for ("" none), opts its options one a
 * line ("" none) */
bool xs_raise_taken(char *disc, size_t dn, char *opts, size_t on);
/* One of those asks is there: another xbased waits for this one to go, or to
 * come to the front */
bool xs_raise_asked(void);
#ifndef _WIN32
/* Wayland: this process's windows taken down, and the compositor having read
 * that, before its connection drops (an exit): GNOME's mutter 46 crashed
 * when a client went with a window still exported (xdg-foreign). At most
 * 1 s. Other displays: nothing. */
void xs_wl_settle(void);
#else
static inline void xs_wl_settle(void) {}
#endif
