/*
 * xbased native core — CHD disc images (chd_image.c): MAME's compressed hunks
 * (chdman createdvd, or createcd: its first track, from an XISO or a full
 * dump; a GD-ROM's high-density area) read as the plain image they hold,
 * through libchdr.
 */
#ifndef NATIVE_CORE_CHD_IMAGE_H
#define NATIVE_CORE_CHD_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* An open file descriptor's image as a CHD, if it is one: registered by the
 * descriptor, so the disc's reads (nc_chd_read on it) go through it. False:
 * not a CHD (or one that can't be read). */
bool nc_chd_attach(int fd);
void nc_chd_detach(int fd);
/* fd registered as a CHD */
bool nc_chd_is(int fd);
/* ... of a GD-ROM: its image is the high-density area's data, its sector 0
 * the disc's 45000 (native/arcade/gdrom.c) */
bool nc_chd_gdrom(int fd);
/* len bytes of the image it holds at off; zeros past its end. False: a
 * hunk that can't be read. Any thread. */
bool nc_chd_read(int fd, void *buf, size_t len, uint64_t off);
/* the image's bytes (0: not a CHD) */
uint64_t nc_chd_size(int fd);
/* A reader of fd's CHD of its own, its hunks decompressed beside the other
 * readers' (the image into memory on several threads, ram_image.c): NULL
 * none (not a CHD, or it couldn't be opened again). One thread's at a time. */
void *nc_chd_reader_open(int fd);
bool nc_chd_reader_read(void *r, void *buf, size_t len, uint64_t off);
void nc_chd_reader_close(void *r);

#ifdef __cplusplus
}
#endif

#endif
