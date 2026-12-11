/*
 * xbased front end — the disc in a compatible optical drive (dash_disc.c,
 * #606; the drives through native/core/gdox_image.h) on the Games screen:
 * its card first, its page's own rows, its copy into a games folder.
 * Nothing shows without a compatible drive, on the Xbox or in a build
 * without the drive code.
 */
#ifndef NATIVE_APP_UI_DASH_DISC_H
#define NATIVE_APP_UI_DASH_DISC_H

#include "native/app/ui/dash_int.h"

/* Each frame (the UI's thread): the drives watched on a thread of their
 * own while no game runs, a disc read as it goes in. */
void dash_disc_poll(bool game_running);
void dash_disc_shutdown(void);
/* the card's entry (NULL: no drive, or one without a disc) */
LibGame *dash_disc_game(void);
bool dash_disc_is(const LibGame *g);
/* its game was read (a disc in, the game's own page and settings) */
bool dash_disc_ready(void);
/* ... and it can be played now (no copy reading it) */
bool dash_disc_playable(void);
/* the card's line ("In the drive", the copy's progress) */
const char *dash_disc_status(void);
/* The disc page's own rows over the game's: false when it has nothing
 * more (the drive can't be opened, the disc can't be read: what to do
 * is drawn instead, from y to the list's end) */
bool dash_disc_rows(List *l);
void dash_disc_message(float x, float y, float w);
/* the path played was the disc's (its time played goes to the disc's game) */
bool dash_disc_path(const char *path);

#endif
