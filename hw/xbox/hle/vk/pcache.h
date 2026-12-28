/*
 * xbased HLE GPU — on-disk shader and pipeline caches: SPIR-V by the
 * generated GLSL, and the Vulkan pipeline cache, under the data folder. A later boot skips glslang and most of the driver's compile.
 */
#ifndef HW_XBOX_HLE_VK_PCACHE_H
#define HW_XBOX_HLE_VK_PCACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <volk.h>
#include "hw/xbox/hle/shader/glsl_compile.h"

/* Once a process: the locks (hle_draw_init). */
void hle_pcache_init(void);
/* A run's title: its pipeline cache, loaded from disk (empty if none or
 * rejected), and its SPIR-V pack. */
void hle_pcache_title(void);
/* The run's end (nothing builds any more): the title's cache on its way to
 * the disk (not waited for), it and the title's pack let go of
 * (VK_NULL_HANDLE till the next title). */
void hle_pcache_title_end(void);
VkPipelineCache hle_pcache_get(void);
/* n builds of the run ending go on past it (their results let go of as they
 * end, each with hle_pcache_orphan_done): its cache stays till the last.
 * Before hle_pcache_title_end; any thread. */
void hle_pcache_orphans(unsigned n);
void hle_pcache_orphan_done(void);
/* The interpreters' own caches (vk/draw.c g_ub), the process's, the same for
 * every title: their pipelines and SPIR-V in files of their own, named by
 * their texts (key); another version's files are removed. */
void hle_pcache_own_open(uint64_t key);
/* This thread's builds go by those (on) or by the title's */
void hle_pcache_own(bool on);
/* Their pipelines written if any was compiled since the last write */
void hle_pcache_own_save(void);
/* A pipeline the driver compiled (not one its cache held): the cache has
 * something new to write. Any thread. */
void hle_pcache_compiled(void);
/* Writes the pipeline cache when pipelines were compiled since the last
 * write, at most once a minute unless forced. Back-end thread; forced, any
 * thread (the process about to end). The disk's part is a worker's. */
void hle_pcache_save(bool force);
/* The worker's writes on the disk, ms at most (the process about to end);
 * false: not all. Any thread. */
bool hle_pcache_writes_wait(int ms);

/* SPIR-V for src (g_malloc'd, *nwords): from the disk cache, else compiled
 * with glslang and stored. NULL if it does not compile. */
uint32_t *hle_spirv_get(HleShaderStage stage, const char *src, size_t *nwords);
/* The same from the disk cache only: NULL when glslang would compile. */
uint32_t *hle_spirv_peek(HleShaderStage stage, const char *src, size_t *nwords);

#endif
