/*
 * xbased native core — the Chihiro games xbased knows (profiles.c): each
 * one's name, MAME's set (whose zip holds its key, native/arcade/pic.c),
 * its media board and the controls its cabinet has. A GD-ROM's product
 * number ("GDX-0004A") finds it, revision letter or not.
 */
#ifndef NATIVE_ARCADE_PROFILES_H
#define NATIVE_ARCADE_PROFILES_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    NC_ARC_NONE,        /* nothing to play here: a board's firmware update, the Mahjong games */
    NC_ARC_DRIVE,       /* wheel, pedals, shifter */
    NC_ARC_GUN,         /* light guns */
    NC_ARC_BOARD,       /* Ollie King's skateboard */
    NC_ARC_TWIN,        /* two levers (Gundam) */
    NC_ARC_GOLF,        /* the golf games' shot controller */
};

typedef struct NcArcGame {
    uint16_t number;    /* GDX-nnnn */
    const char *title;
    const char *set;    /* MAME's set the key's zip is named after (the parent's) */
    uint8_t media;      /* media board type, 1 or 3 */
    uint8_t kind;       /* NC_ARC_* */
    bool japan;         /* sold in Japan alone */
    bool card;          /* a card reader */
} NcArcGame;

/* the game of a product number ("GDX-0004A"), NULL unknown */
const NcArcGame *nc_arc_game(const char *serial);
/* the game of a boot.id's id ("SBFZ"), NULL unknown */
const NcArcGame *nc_arc_game_boot(const char *game_id);

/* A Chihiro disc's product number as the library's title ID and version:
 * "gd" (lower case, no Xbox game's) and its number, the revision letter
 * (A 1, none 0). False: not a Chihiro GD-ROM's ("GDX-"). */
bool nc_arc_ids(const char *serial, uint32_t *title_id, uint32_t *version);
#define NC_ARC_TITLE_ID(n) (0x67640000u | (uint32_t)(n))
#define NC_ARC_IS_ID(id) (((id) >> 16) == 0x6764u)
/* ... and back: "GDX-0004A" */
void nc_arc_serial(uint32_t title_id, uint32_t version, char *out, int n);
/* An extracted game's version (its boot.id's id and name), one of its own
 * for each release of the game: the revision letter its name says
 * ("MAXIMUM TUNE 2 Ver.B EXP": 2), else 0, and past 26 for another id of
 * the same game (OutRun 2's prototype) */
uint32_t nc_arc_boot_version(const char *game_id, const char *name);

#ifdef __cplusplus
}
#endif

#endif
