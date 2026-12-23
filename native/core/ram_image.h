/*
 * xbased native core — the game's image in memory (#696).
 *
 * Read once before the title runs, the disc's reads after it served from
 * memory: for images on slow storage (a hard drive, a network share, an SD
 * card), whose loads then don't wait on it. A plain image or a CHD's
 * contents, the boot's disc only, and of it the parts its files and folders
 * take (a full dump's filler stays out); only with the memory for it to
 * spare, otherwise the disc is read as always.
 */
#ifndef NATIVE_CORE_RAM_IMAGE_H
#define NATIVE_CORE_RAM_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The app, before the boot: the disc read into memory before the title runs. */
void nc_ram_image_want(bool on);
bool nc_ram_image_wanted(void);
/* While it loads: 0 to 1000; -1 otherwise. Any thread. */
int nc_ram_image_progress(void);
/* How it went: none yet, loaded, or not for want of free memory. */
enum { NC_RAM_NONE, NC_RAM_LOADED, NC_RAM_NO_ROOM };
int nc_ram_image_result(void);

/* A part of the image: from off, len bytes. */
typedef struct NcRamPart {
    uint64_t off, len;
} NcRamPart;

/* How the image is read: by threads at once, each with its own reader
 * (begin's, NULL none) that read gets and end closes. */
typedef struct NcRamSource {
    unsigned threads;
    void *(*begin)(int fd);
    bool (*read)(void *own, int fd, void *buf, size_t len, uint64_t off);
    void (*end)(void *own);
} NcRamSource;

/* nc_disc_load_ram's (xdvdfs.c): fd's parts (sorted, apart) into memory;
 * then its reads (false: not all of it there, read it from the image) and
 * its end. */
void nc_ram_image_load(int fd, const NcRamPart *parts, size_t n, const NcRamSource *src);
bool nc_ram_image_read(int fd, void *buf, size_t len, uint64_t off);
void nc_ram_image_detach(int fd);
/* The run's end (nc_disc_end): the image let go if its disc wasn't closed,
 * nothing wanted or loaded, as before the first run. */
void nc_ram_image_end(void);

#ifdef __cplusplus
}
#endif

#endif
