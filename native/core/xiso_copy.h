/*
 * xbased native core — a disc copied to an XISO (xiso_copy.c): any image
 * nc_disc_open reads (a disc in a drive, a full dump), its folders and files
 * laid out again one after another in the disc's order (no filler between
 * them), so the copy is the size of the game. Each file's bytes are hashed
 * as they're read, and the copy written is read back and checked against
 * those before it gets its name.
 */
#ifndef NATIVE_CORE_XISO_COPY_H
#define NATIVE_CORE_XISO_COPY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NcXisoCopy {
    volatile int cancel;            /* set by its caller: it stops at the next block */
    volatile int phase;             /* 1 copying, 2 checking the copy */
    volatile uint64_t done, total;  /* bytes, of this phase */
    int why;                        /* failed: NC_XISO_READ, _WRITE or _CHECK */
    char err[256];                  /* ... in words ("" cancelled) */
} NcXisoCopy;

enum { NC_XISO_OK, NC_XISO_READ, NC_XISO_WRITE, NC_XISO_CHECK };

/* src (an image or a disc's marker) copied to out: written as out.part,
 * named out once checked. False: failed or cancelled (no file left). */
bool nc_xiso_copy(const char *src, const char *out, NcXisoCopy *c);

#ifdef __cplusplus
}
#endif

#endif
