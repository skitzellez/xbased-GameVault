/*
 * The games' full names (title_names.c). A disc's certificate has room for
 * 40 characters of name: many hold an abbreviation (LOTR3, DJFFNY, "Prince
 * of Persia WW") and a few nothing at all.
 */
#ifndef NATIVE_APP_UI_TITLE_NAMES_H
#define NATIVE_APP_UI_TITLE_NAMES_H

#include <stdbool.h>
#include <stdint.h>

/* The full name of the game with this title ID whose certificate says own
 * (any case, "" for none), its edition told by its regions and version (0, 0:
 * not known); NULL where the list hasn't it, or own is the full name already.
 * A disc that borrows a game's title ID (a homebrew, a prototype) has a name
 * of its own, so it isn't given the game's. */
const char *title_full_name(uint32_t title_id, const char *own, uint32_t regions, uint32_t version);

/* Two names with the same letters and digits (signs, spaces and case aside). */
bool title_name_same(const char *a, const char *b);

#endif
