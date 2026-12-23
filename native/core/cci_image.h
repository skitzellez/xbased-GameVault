/*
 * xbased native core — CCI disc images (cci_image.c): Cerbios' compressed
 * images ("CCIM", Team-Resurgent's XboxToolkit and libCCI), each 2048-byte
 * sector stored as it is or as one LZ4 block, read as the plain image they
 * hold. A split one (name.1.cci, name.2.cci...) reads as one image.
 */
#ifndef NATIVE_CORE_CCI_IMAGE_H
#define NATIVE_CORE_CCI_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* An open file descriptor's image as a CCI, if it is one: registered by the
 * descriptor, so the disc's reads (nc_cci_read on it) go through it. A part
 * of a split image brings in the others beside it. False: not a CCI (or one
 * that can't be read). */
bool nc_cci_attach(int fd);
void nc_cci_detach(int fd);
/* fd registered as a CCI */
bool nc_cci_is(int fd);
/* len bytes of the image it holds at off; zeros past its end. False: a
 * sector that can't be read. Any thread. */
bool nc_cci_read(int fd, void *buf, size_t len, uint64_t off);
/* the image's bytes (0: not a CCI) */
uint64_t nc_cci_size(int fd);
/* A file name of a split image's part past its first (name.2.cci...): a
 * game list shows the first alone */
bool nc_cci_later_part(const char *name);
/* Part n's file name of the split image whose first part is path
 * (name.1.cci: name.<n>.cci). False: path isn't a first part, or n is
 * past the parts an image can have. */
bool nc_cci_part_name(const char *path, unsigned n, char *out, size_t cap);

/* LZ4's block format into dst (cap bytes at most): the bytes written, -1 a
 * block that isn't one (a damaged image). For the tests too. */
int nc_lz4_block_decode(const uint8_t *src, size_t n, uint8_t *dst, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
