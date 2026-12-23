/*
 * xbased native core — debug: guest memory scans (debug.xbased.memscan) for
 * writing mods and cheats; memscan.c lists the commands.
 */
#ifndef NATIVE_CORE_MEMSCAN_H
#define NATIVE_CORE_MEMSCAN_H

#include "native/core/vm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The guest CPU's thread, once a vblank (mods.c). */
void nc_memscan_poll(const NcVm *vm);
/* The run's end (nc_mods_end): the snapshot freed (its RAM's size may change
 * with the next run's), the command last seen forgotten. */
void nc_memscan_end(void);

#ifdef __cplusplus
}
#endif

#endif
