/*
 * xbased native core — a game folder as a disc (fold_image.c): an extracted
 * game (its default.xbe and the files beside it, or a Chihiro game's folder
 * with its boot.id) read as the XDVDFS image they would make, its
 * directory tables built in memory and each file's
 * sectors read from the file itself.
 */
#ifndef NATIVE_CORE_FOLD_IMAGE_H
#define NATIVE_CORE_FOLD_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* An open descriptor of a game folder's default.xbe: the folder as a disc,
 * registered by the descriptor, so the disc's reads (nc_fold_read on it) go
 * through it. False: not an XBE (a disc image), or a folder that can't be
 * read. */
bool nc_fold_attach(int fd);
/* Game Vault: the disc's path as the app was given it, for nc_fold_attach where a
 * descriptor's own path can't be read back (the Xbox) */
void nc_fold_note_disc(const char *path);
void nc_fold_detach(int fd);
/* fd registered as a folder */
bool nc_fold_is(int fd);
/* len bytes of the image at off; zeros past its end. False: a file that
 * can't be read. Any thread. */
bool nc_fold_read(int fd, void *buf, size_t len, uint64_t off);
/* The file the image's byte at off is of: where its sectors start and end.
 * False: none (the tables, the space between two). */
bool nc_fold_file_at(int fd, uint64_t off, uint64_t *start, uint64_t *end);

/* A path the front end may hand over for a game: a folder holding a
 * default.xbe (or that file itself) gives the default.xbe's path in out,
 * true; a Chihiro game's folder (its boot.id) the program the boot.id
 * names, and that program given itself, itself. Anything else (a disc
 * image) false, out untouched. */
bool nc_fold_xbe_path(const char *path, char *out, size_t cap);

/* An open file's path, from its descriptor. False: unknown. */
bool nc_fold_fd_path(int fd, char *out, size_t cap);

/* A folder as a modded Xbox keeps its disc images (#367): the game's image
 * with an ISO attacher's default.xbe beside it, a small XBE with the
 * game's name and title ID that mounts the image as the DVD drive and
 * starts it. path: the folder or its default.xbe. The folder's one image
 * (.iso .xiso .chd, over 1 MiB) in out, true; none, or more than one (a
 * split image's parts), false, out untouched. */
bool nc_fold_attached_image(const char *path, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
