/*
 * xbased native core — a Chihiro game's files (fatx.c). The image its DIMM
 * board holds (dimm.h) is an Xbox FATX volume: a 4 KiB header ("FATX", the
 * cluster's size, the root folder's first cluster), the FAT (16-bit
 * entries, 32-bit on a volume past 65520 clusters), then the clusters.
 * The volume's size isn't in its header (the DIMM's, not the image's), so
 * the FAT's end is found by the root folder it leads to, the one with the
 * game's boot.id.
 */
#ifndef NATIVE_ARCADE_FATX_H
#define NATIVE_ARCADE_FATX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NcFatx NcFatx;

typedef struct NcFatxEntry {
    char name[43];          /* up to 42 bytes */
    bool dir;
    uint32_t cluster;       /* its first (0: an empty file) */
    uint32_t size;          /* a file's bytes */
} NcFatxEntry;

/* path: a Chihiro game's GD-ROM (.cue .gdi .chd) with its key beside it
 * (pic.h), or its image already decrypted (nc_fatx_image_name): the
 * image's volume. NULL: not one, no key, or not FATX. */
NcFatx *nc_fatx_open_gdrom(const char *path);
/* path is a Chihiro game's image already decrypted, the volume as it is:
 * a .bin that starts with FATX's header (a netboot image, made from the
 * GD-ROM and its key for xemu's Chihiro fork: #639). A GD-ROM's own
 * tracks (.bin too) don't. */
bool nc_fatx_image_name(const char *path);
void nc_fatx_close(NcFatx *v);
uint64_t nc_fatx_size(const NcFatx *v);    /* the image's bytes */
uint32_t nc_fatx_root(const NcFatx *v);
/* the folder starting at cluster: its entries in *out (free it), how many;
 * -1 unreadable */
int nc_fatx_list(NcFatx *v, uint32_t cluster, NcFatxEntry **out);
/* len bytes at off of the file starting at cluster. False: past its chain
 * or unreadable. Any thread. */
bool nc_fatx_read(NcFatx *v, uint32_t cluster, uint64_t off, void *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif
