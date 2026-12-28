/*
 * xbased native core — XDVDFS (Xbox game disc filesystem) reader.
 *
 * Reads files from an Xbox disc image: an extracted XISO or a full disc dump
 * (the game partition at one of the XGD1/2/3 offsets).
 */
#ifndef NATIVE_CORE_XDVDFS_H
#define NATIVE_CORE_XDVDFS_H

#include "native/core/nc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NC_XDVDFS_SECTOR 2048u

/* A directory table's size at most: far above any disc's (a folder of ten
 * thousand files is well under 1 MiB), below what a damaged or crafted size
 * field would have a reader allocate and fill (up to 4 GiB). */
#define NC_DISC_DIR_MAX (64u << 20)

/* Mods (native/core/mods.c): host files over the disc's and byte patches of
 * its files. An overlay file or folder's sector is NC_DISC_OVERLAY plus its
 * index in the overlay, sorted by path (the same whatever the mods' order). */
#define NC_DISC_OVERLAY 0xF0000000u

typedef struct NcDiscOverlay NcDiscOverlay;
typedef struct NcDiscFolders NcDiscFolders;

typedef struct NcDisc {
    int fd;
    uint64_t part_off;     /* byte offset of the game partition in the image */
    uint32_t root_sector;
    uint32_t root_size;
    NcDiscOverlay *ov;     /* NULL: the disc as it is */
    NcDiscFolders *folders; /* the folders' tables read so far (NULL: none kept) */
} NcDisc;

typedef struct NcDiscFile {
    uint32_t sector;
    uint32_t size;
    uint8_t attr;          /* 0x10: directory */
} NcDiscFile;

bool nc_disc_open(NcDisc *d, int fd);
/* The image let go: its layers (memory, CHD, CCI, NBD, drive, folder), its
 * descriptor, and the overlay with the mods' files. */
void nc_disc_close(NcDisc *d);
/* The calling thread reads for the run (its guest's, its drives'): once the
 * run is over its reads of the disc fail at once. The library's go on. */
void nc_disc_run_thread(void);
/* The run's stop, before the threads that read the disc are joined: what
 * they read from here on (until nc_disc_end) is nobody's, and a read under
 * way lets go, failed (one on a network folder may take long, or never end
 * with its computer gone; an NBD server's; a drive's whose disc went). */
void nc_disc_abort(void);
/* the calling thread is the run's, and the run is over */
bool nc_disc_over(void);
/* The run's end, after its disc closed: the image in memory let go, nothing
 * wanted (nc_ram_image_end), the disc's logs as before the first run. A
 * drive's disc is given back by nc_gdox_shutdown. */
void nc_disc_end(void);
/* The image into memory before the title runs (#696, ram_image.h): the
 * parts the disc's files and folders take, when the app wants it. */
void nc_disc_load_ram(NcDisc *d);
/* The title's reads kept in memory from here on, until the disc is closed,
 * and what comes next read ahead (disc_cache.h); nothing to do if all of it
 * is there already. One disc at a time: the run's. */
void nc_disc_keep(const NcDisc *d);
/* These bytes of a file of the disc are in memory: read at once. */
bool nc_disc_in_memory(const NcDisc *d, const NcDiscFile *f, uint64_t off, size_t len);

/* For a thread with nothing to do: the next folder's table nobody has read
 * yet, read and kept for the title's opens. False when none is left. */
bool nc_disc_folder_ahead(const NcDisc *d);

/* Finds a path such as "\\default.xbe" or "media/x.bin" (either slash,
 * case-insensitive). */
bool nc_disc_find(const NcDisc *d, const char *path, NcDiscFile *out);

/* Each entry of a directory table (u16 left, u16 right, u32 sector, u32 size,
 * u8 attributes, u8 name length, name): its tree in order, then any entry the
 * tree doesn't reach. Stops when fn returns true, and returns that. */
bool nc_disc_dir_each(const uint8_t *dir, uint32_t size, bool (*fn)(void *ctx, const uint8_t *entry), void *ctx);

/* The image's own bytes and size: a CHD's or a server's as the plain image
 * they hold (what identifies the disc for savestates, whatever holds it). */
bool nc_disc_image_read(const NcDisc *d, uint64_t off, void *buf, size_t len);
uint64_t nc_disc_image_size(const NcDisc *d);

/* Reads len bytes at offset off of a file. */
bool nc_disc_read(const NcDisc *d, const NcDiscFile *f, uint64_t off, void *buf, size_t len);
/* ... as the title's file I/O sees it: the overlay's files, but not the XBE
 * patches. Those patch the image the core boots, and a title reading an XBE
 * as a file gets the disc's bytes: a title update's patch, built against the
 * disc's XBE and applied by the title's updater, came out damaged over a mod's
 * byte (PGR2, Forza with their 60 fps mods). */
bool nc_disc_read_file(const NcDisc *d, const NcDiscFile *f, uint64_t off, void *buf, size_t len);

/* The overlay, before the title boots: a host file at a disc path (either
 * slash); a later one at the same path takes its place. Folders the disc
 * doesn't have come with it. Then seal (sorted; nc_disc_find sees it), then
 * patches: bytes over a file's content at off (the overlay's file if it
 * replaced it). */
bool nc_disc_overlay_file(NcDisc *d, const char *path, const char *host);
/* The disc's file from (not a folder) under another name in its folder, to
 * (not on the disc): from is gone. False when it can't be. */
bool nc_disc_overlay_rename(NcDisc *d, const char *from, const char *to);
void nc_disc_overlay_seal(NcDisc *d);
bool nc_disc_overlay_patch(NcDisc *d, const char *path, uint64_t off, const uint8_t *bytes, uint32_t len);
/* The disc's own file and bytes, past the overlay and its patches (what
 * identifies the game for savestates, the bytes a patch replaced). */
bool nc_disc_find_orig(const NcDisc *d, const char *path, NcDiscFile *out);
bool nc_disc_read_orig(const NcDisc *d, const NcDiscFile *f, uint64_t off, void *buf, size_t len);
/* The overlay's files and folders in the disc folder dir: replaced ones
 * with their new size, added ones, gone ones (gone: directory listings). */
void nc_disc_overlay_list(const NcDisc *d, const char *dir,
                          void (*fn)(void *ctx, const char *name, uint32_t size, bool is_dir, bool gone), void *ctx);

#ifdef __cplusplus
}
#endif

#endif
