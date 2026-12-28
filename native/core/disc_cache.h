/*
 * xbased native core — what's read of the game's disc, kept in memory.
 *
 * The running title's reads of its disc go through here: what each brings
 * stays, the least used making room as the memory for it fills, and what
 * comes next is read ahead by a thread of its own while the title asks for
 * nothing. The disc may be an image on a network folder, an SD card or a
 * slow hard disk, a compressed one, a folder, or a real one in a drive: the
 * title waits for any of them as little as it can. (All of it in memory
 * before the title starts is another thing, asked for: ram_image.h.)
 */
#ifndef NATIVE_CORE_DISC_CACHE_H
#define NATIVE_CORE_DISC_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The disc under it */
typedef struct NcDiscSource {
    /* len bytes at off, whole sectors of one extent (any of the run's
     * threads, and the one that reads ahead) */
    bool (*read)(void *ctx, void *buf, size_t len, uint64_t off);
    /* What off is in that may be read in a row: a folder's file, or the
     * image. False: nothing to keep (a folder's tables, in memory already). */
    bool (*extent)(void *ctx, uint64_t off, uint64_t *start, uint64_t *end);
    void *ctx;
} NcDiscSource;

/* From the run's start to its end, with none of its threads reading at
 * either; most: the bytes kept at most (0: by the memory free). */
void nc_disc_cache_open(const NcDiscSource *src, uint64_t most);
void nc_disc_cache_close(void);
/* len bytes at off; false: not here, nor could they be brought (to be read
 * as if there were no such memory). Any of the run's threads. */
bool nc_disc_cache_read(void *buf, size_t len, uint64_t off);
/* All of them are here now */
bool nc_disc_cache_holds(uint64_t off, size_t len);

#ifdef __cplusplus
}
#endif

#endif
