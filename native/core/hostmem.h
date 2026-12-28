/*
 * xbased native core — the memory the computer has to spare: what's kept in
 * it instead of on the disk goes by it (memfs.h, disc_cache.h, ram_image.h).
 */
#ifndef NATIVE_CORE_HOSTMEM_H
#define NATIVE_CORE_HOSTMEM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The physical memory free now (what the system can give without swapping),
 * and in all (NULL: not asked): bytes, 0 unknown. On the Xbox, the app's own
 * share. */
uint64_t nc_host_memory(uint64_t *total);

#ifdef __cplusplus
}
#endif

#endif
