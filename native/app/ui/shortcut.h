/*
 * xbased front end — a game's shortcut on the desktop (shortcut.c): xbased
 * with the game's file as its argument, which boots it straight away.
 */
#ifndef NATIVE_APP_UI_SHORTCUT_H
#define NATIVE_APP_UI_SHORTCUT_H

#include <stdbool.h>
#include <stddef.h>

/* name: the shortcut's (the game's title); game: its disc image; icon_png,
 * icon_ico: its icon (either may be NULL: xbased's). Windows: a .lnk on the
 * desktop; Linux: a .desktop file there and in the applications menu.
 * *where: the file made. */
bool sc_make(const char *name, const char *game, const char *icon_png, const char *icon_ico, char *where,
             size_t n);

/* Windows: the games' shortcuts made before 1.2.34 on the desktop (this
 * xbased.exe with a game's file) marked as sc_make marks them now, so the
 * shell never takes one for xbased itself (#600); in the background, once
 * as the dashboard starts. Nothing elsewhere. */
void sc_repair(void);

/* A game's title as a file's name: none of the characters Windows or the
 * desktop refuse, a subtitle's ": " a " - ". none: its name when nothing is left. */
void sc_file_name(const char *title, const char *none, char *out, size_t n);

#endif
