/*
 * xbased HLE GPU — pipelines built off the render thread, and before the game
 * runs (pipeasync.c):
 * - Asynchronous builds (the app's "Asynchronous shader compilation"): a
 *   pipeline that would compile is built by worker threads while draws that
 *   need it are skipped (vk/draw.c decides which).
 * - The pipelines a title made, recorded per title and XBE
 *   (<base>/hle_pipelines/<title>-<timedate>.bin: their keys and vertex
 *   programs) and built again before the game runs ("Build cached shaders
 *   before starting").
 * The keys are draw.c's, opaque here: a size given at init and a build
 * function that may run on any thread.
 */
#ifndef HW_XBOX_HLE_VK_PIPEASYNC_H
#define HW_XBOX_HLE_VK_PIPEASYNC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <volk.h>

typedef enum { HLE_PB_OK, HLE_PB_FAILED, HLE_PB_COMPILE } HlePbResult;

/* Builds key's pipeline (tok, nslots: its vertex program's tokens, NULL for
 * none). cache_only: from the SPIR-V on disk and the driver's pipeline cache
 * only, HLE_PB_COMPILE when anything would compile. Any thread. */
typedef HlePbResult (*HlePipeBuildFn)(const void *key, const uint32_t *tok, uint32_t nslots,
                                      bool cache_only, VkPipeline *out);

/* The app's settings, before the back end starts. */
void hle_pipe_set_options(bool async, bool prebuild, bool hybrid);
/* the app's setting for new shaders: drawn by the interpreters meanwhile (vk/draw.c g_ub) */
bool hle_pipe_hybrid(void);
/* This thread below the emulation's (a builder of pipelines). */
void hle_pipe_lower_priority(void);
/* The device can't have the interpreters (draw.c uber_init, before
 * hle_pipe_init): hybrid's new shaders built asynchronously instead, their
 * draws waiting a little for them (hle_pipe_wait_on). */
void hle_pipe_no_interpreters(void);
/* Nor do the draws wait there (hle_pipe_wait_on false). */
void hle_pipe_no_waits(void);
/* The interpreters are built whole (no pipeline libraries; draw.c uber_init,
 * before hle_pipe_init): the draws' own pipelines built asynchronously, a
 * key the interpreters can't draw yet waiting a little for its own. */
void hle_pipe_whole_interpreters(void);
/* The threads that build pipelines (the workers, the look-ahead's, the
 * prebuild's): before the game every processor, while it runs all but the
 * two the emulation keeps busy; least at least, HLE_BUILD_THREADS_MAX at
 * most. */
#define HLE_BUILD_THREADS_MAX 16
unsigned hle_pipe_build_threads(bool in_game, unsigned least);
/* draw.c's init: the key size and the build function; the debug overrides
 * (debug.xbased.asyncpipe, debug.xbased.prebuild, debug.xbased.nocache) read.
 * variant: a suffix of the record's name for keys of another kind (the
 * vertex layout in them: "-vi"), so either kind keeps its own; "" none. */
void hle_pipe_init(size_t key_size, HlePipeBuildFn build, const char *variant);
/* A run's start, before the interpreters decide (draw.c): the last run's
 * decisions gone. Then hle_pipe_options: the app's settings and the debug
 * switches read again (hle_pipe_init reads them the first time). */
void hle_pipe_title_reset(void);
void hle_pipe_options(void);
/* The run's end: queued jobs dropped, those being built left to end by
 * themselves (abandon: hle_pipe_take gives only the ones done before; not
 * where the builds keep parts in the run's tables, gpl.c: waited for there),
 * then with none in flight the title's record written and closed. */
void hle_pipe_drop_queued(void);
void hle_pipe_abandon(void);
void hle_pipe_title_end(void);
/* The asynchronous branch is on. */
bool hle_pipe_async(void);
/* No disk caches this run: SPIR-V, the pipeline cache and the record are
 * neither read nor written (a first boot without deleting them). */
bool hle_pipe_nocache(void);
/* This thread is one of the pipeline workers (or the prebuild's, or the
 * look-ahead's: vk/draw.c); _mark: it is one from here on */
bool hle_pipe_on_worker(void);
void hle_pipe_mark_worker(void);
/* The workers start no new job while fn() (vk/draw.c: the render thread or the
 * look-ahead building pipelines a frame waits for); the ones they are on go on */
void hle_pipe_set_yield(bool (*fn)(void));

/* Render thread: key's build queued on the workers (vsh: its vertex
 * program's hash, for the record); false if the queue is full. */
bool hle_pipe_queue(uint64_t hash, const void *key, uint64_t vsh, const uint32_t *tok,
                    uint32_t nslots);
/* Render thread: a build finished since the last call (recorded when made);
 * false when none. */
bool hle_pipe_take(uint64_t *hash, VkPipeline *p, HlePbResult *r);
/* Builds queued or running. */
uint32_t hle_pipe_inflight(void);
/* Hybrid with no interpreters (hle_pipe_no_interpreters), or with theirs
 * built whole (hle_pipe_whole_interpreters): a new shader's draw waits a
 * little for its build (vk/draw.c pipe_wait) before it is skipped. */
bool hle_pipe_wait_on(void);
/* Render thread: hash's queued build waited for until `until`
 * (g_get_monotonic_time); true once it is done (hle_pipe_take has it). */
bool hle_pipe_wait(uint64_t hash, int64_t until);

/* The title (back end start): its record read, kept compact, appended to. */
void hle_pipe_title(uint32_t title_id, uint32_t timedate);
/* Render thread: a pipeline made this session, recorded (vsh: its vertex
 * program's hash, 0 for none, its tokens with it). */
void hle_pipe_record(uint64_t hash, const void *key, uint64_t vsh, const uint32_t *tok,
                     uint32_t nslots);
/* Render thread: a prebuilt pipeline's first use this session. */
void hle_pipe_touch(uint64_t hash);
/* Render thread, at each swap: the new records appended to the file, at most
 * once a second (now: at once, a run about to exit). */
void hle_pipe_flush(bool now);

/* Before the game runs (the back end's start, on the boot thread): the
 * recorded pipelines built, the most recently used first and at most max,
 * each made handed to add on this thread. Nothing when the setting is off. */
void hle_pipe_prebuild(uint32_t max, void (*add)(uint64_t hash, VkPipeline p));
/* The record's keys, each with its program (before the prebuild) */
void hle_pipe_each(void (*fn)(const void *key, const uint32_t *tok, uint32_t ns, void *u), void *u);

#endif
