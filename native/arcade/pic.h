/*
 * xbased native core — a Chihiro game's key (pic.c). Each cabinet has a
 * security chip (a PIC) for its game, which gives the DIMM board the key
 * its image is encrypted with and the name of the disc's loader file, a
 * 256-byte file naming the image. Read from MAME's dump of the chip: the
 * game's zip beside the disc's image or in the folder above it (MAME's own
 * layout: roms/outr2.zip, roms/outr2/gdx-0004a.chd), or the .pic or .data
 * taken out of it. No key ships with xbased.
 */
#ifndef NATIVE_ARCADE_PIC_H
#define NATIVE_ARCADE_PIC_H

#include "native/arcade/gdrom.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NcArcKey {
    uint8_t key[8];             /* for nc_arc_des_board_key */
    NcGdromFile loader, image;  /* the disc's: the file the chip names, the image that names */
    char from[1024];            /* the file it was found in */
} NcArcKey;

enum {
    NC_ARC_KEY_OK,
    NC_ARC_KEY_NONE,            /* no chip's dump beside the disc */
    NC_ARC_KEY_OTHER,           /* some, none of them this disc's */
};

/* path: the disc's image (g, open) */
int nc_arc_key(const char *path, NcGdrom *g, NcArcKey *out);

/* A chip's dump (the 80 bytes MAME calls .data, or the whole PIC's, 16 KiB)
 * against a disc: its key and files if they're this disc's. */
bool nc_arc_key_from(NcGdrom *g, const uint8_t *pic, size_t len, NcArcKey *out);

#ifdef __cplusplus
}
#endif

#endif
