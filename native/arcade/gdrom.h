/*
 * xbased native core — a Sega GD-ROM (gdrom.c): a Chihiro game's disc as
 * Redump dumps it (a .cue and a .bin a track), as a .gdi lists its tracks
 * or as MAME keeps it (a .chd). Its high-density area's data read as
 * 2048-byte sectors by the disc's own numbers (its first, 45000, is where
 * the area's header is), the files of its ISO 9660 root and that header's
 * product number, version, date and name.
 */
#ifndef NATIVE_ARCADE_GDROM_H
#define NATIVE_ARCADE_GDROM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NC_GDROM_HD_LBA 45000u      /* the high-density area's first sector */

typedef struct NcGdrom NcGdrom;

typedef struct NcGdromInfo {
    char serial[12];        /* the product number, "GDX-0004A" */
    char version[8];        /* "V2.000" */
    int year, month, day;   /* its release date */
    char name[129];         /* the header's title, "OUTRUN2" */
} NcGdromInfo;

/* A disc file's name ("BGZ.BIN") would hold this at most, its ";1" left out */
#define NC_GDROM_NAME 32

typedef struct NcGdromFile {
    char name[NC_GDROM_NAME];
    uint32_t lba, size;
} NcGdromFile;

/* path: a .cue, .gdi or .chd. NULL: a CD's, not a GD-ROM's, or one that
 * can't be read. A Dreamcast's or a NAOMI's opens too: the serial in its
 * header tells (a Chihiro game's starts "GDX-"). */
NcGdrom *nc_gdrom_open(const char *path);
void nc_gdrom_close(NcGdrom *g);
const NcGdromInfo *nc_gdrom_info(const NcGdrom *g);
/* count sectors from lba (the disc's numbers); false: one past the disc or
 * unreadable. Any thread. */
bool nc_gdrom_read(NcGdrom *g, uint32_t lba, uint32_t count, void *buf);
/* the root's files (n at most), how many there are */
int nc_gdrom_files(const NcGdrom *g, NcGdromFile *out, int n);
/* a root file by name, any case */
bool nc_gdrom_find(const NcGdrom *g, const char *name, NcGdromFile *out);

/* A file name the library may hand over (.cue .gdi .chd): worth opening. */
bool nc_gdrom_name(const char *path);

#ifdef __cplusplus
}
#endif

#endif
