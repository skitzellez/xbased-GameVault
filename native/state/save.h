/*
 * xbased native core — savestates: what the core and the app call (save.c).
 */
#ifndef NATIVE_STATE_SAVE_H
#define NATIVE_STATE_SAVE_H

#include "native/state/state.h"

#ifdef __cplusplus
extern "C" {
#endif

struct NcCore;
struct NcKernel;
struct NcFrame;

/* The core whose state is saved and loaded (nc_core_boot). */
void nc_state_attach(struct NcCore *c);
/* The app's version name, for the states' headers. */
void nc_state_set_core_version(const char *name);

/* Saves the running game to path (not on the guest CPU's thread), in two
 * steps (#401): begin holds the game while its state is taken into memory
 * (NULL: taken, or why not), finish writes the file with the game going on
 * (NULL: written, or why not). One begin, then its finish, on the same
 * thread. */
const char *nc_state_save_begin(const char *path);
const char *nc_state_save_finish(void);

/* After nc_core_boot booted the state's XBE (the header's xbe_path): the
 * state replaces it. NULL, or why not (then the core must stop: what the
 * boot made is partly replaced). */
const char *nc_state_load(const char *path);

/* Whether the state at path can load into the running game: NULL, or why
 * not (another game or disc, a section this core can't read). */
const char *nc_state_compat(const char *path);

/* The state file being saved or loaded (its folder holds the game's blob
 * store, cache.c). */
const char *nc_state_path(void);
/* After a save: the blob store keeps what the folder's states use. */
void nc_cache_gc(const char *state_path);

/* The guest CPU at its pause point (nc_kernel_pause_point): a save waiting
 * for it is taken now. */
void nc_state_cpu_work(struct NcKernel *k, const struct NcFrame *f, bool idle);

/* The run's end (core.c nc_core_end), with the guest CPU's thread gone and
 * no save or load under way: a state taken and not yet written is written
 * (as a begin without its finish), the core let go (nc_state_attach makes
 * the next run's), the request, the paths and the blob store's index as
 * before the first run. The app's version name stays. */
void nc_state_end(void);

#ifdef __cplusplus
}
#endif

#endif
