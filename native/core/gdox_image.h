/*
 * xbased native core — an Xbox disc in a compatible optical drive, read
 * through GDOX's drive code (deps/gdox, CC0, https://signalspike.games/tools/gdox/): the
 * exact drives it knows (model and firmware, its drives page), opened as
 * GDOX opens them (a reversible change in the drive's working memory, undone
 * when it's closed; no firmware written). The disc's game partition is read
 * as an image, as an XISO is.
 *
 * The disc's descriptor is a small marker file naming the drive
 * (nc_gdox_marker_write), as nbd_image.h's: every dup of it, as the core and
 * the front end open the disc, shares the one drive (nc_gdox_attach), opened
 * while any of them has it and given back when the last lets go.
 *
 * XBASED_GDOX_FAKE=<an image> (development): a drive that isn't there, its
 * disc that image (a full dump or an XISO), taken out while <image>.out
 * exists; XBASED_GDOX_FAKE_MBPS slows its reads to that many MB/s.
 */
#ifndef NATIVE_CORE_GDOX_IMAGE_H
#define NATIVE_CORE_GDOX_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* this build reads drives (not the Xbox's: no access to one there) */
bool nc_gdox_built(void);

typedef struct NcGdoxDrive {
    char id[1024];          /* the physical device's (GDOX's), not its letter */
    char name[160];         /* its model, as the drive says */
    bool accessible;        /* this user may open it */
    bool media_known, media;
    bool can_eject;         /* its tray opens (the others open by hand) */
    bool fake;              /* XBASED_GDOX_FAKE's */
} NcGdoxDrive;

/* The compatible drives connected, at most max. query: whether each has a
 * disc in is asked too (a drive another program holds says it doesn't
 * know); skip_id's drive isn't asked (this process has it open). */
int nc_gdox_list(NcGdoxDrive *out, int max, bool query, const char *skip_id);
/* Its tray opened (a drive that can; the others are opened by hand). */
bool nc_gdox_eject(const char *id);

/* The marker for the disc in drive id at path (created or replaced). */
bool nc_gdox_marker_write(const char *path, const char *id);
/* path is a marker: its drive's id */
bool nc_gdox_marker_id(const char *path, char *id, size_t n);

/* fd a marker: its drive opened (or shared) and fd registered. */
bool nc_gdox_attach(int fd);
void nc_gdox_detach(int fd);
bool nc_gdox_is(int fd);
/* len bytes of the game partition at off; zeros past its end. A disc taken
 * out meanwhile: the read waits until it's back (nc_gdox_waiting). */
bool nc_gdox_read(int fd, void *buf, size_t len, uint64_t off);
uint64_t nc_gdox_size(int fd);

/* A read waits for the disc taken out (the game paused meanwhile). */
bool nc_gdox_waiting(void);
/* ... let go: that read fails (a copy stopped), as the next waits do until
 * a drive is opened again */
void nc_gdox_abort_wait(void);

/* Why the last open failed, for the disc's page: */
enum {
    NC_GDOX_OK = 0,
    NC_GDOX_NO_ACCESS,      /* the system didn't let this user open it */
    NC_GDOX_NOT_XBOX,       /* a disc, not an original Xbox game's */
    NC_GDOX_FAILED,         /* the drive's own error (in msg) */
};
int nc_gdox_last_error(char *msg, size_t n);

/* Every drive this process has open given back (its state restored), the
 * reads waiting for a disc let go: at a run's end (after nc_core_end), and
 * before the process ends. A later attach opens the drive again, as the
 * first did. */
void nc_gdox_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif
