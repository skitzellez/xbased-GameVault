/*
 * xbased native core — the debug options (#794): debug.<name>=<value> lines
 * in xbased.ini or a game's own, the command line's too, for narrowing a bug
 * down. Nothing about them in the settings screens; while any is on, the
 * dashboard says so each time it opens and the game as it starts, and the
 * log has each. The app sets the run's before the core starts; each is read
 * where it acts (once, as the device, the pipelines or the DSP start).
 *
 *   nocache=1        shaders and pipelines built again, none of the saved ones
 *   interpreters=0|1|2  the shader interpreters off, only while a draw's own
 *                    shader builds, or for every draw they take
 *   asyncbuild=0|1   pipelines built before their draw, or in the background
 *   caps=-a,-b       GPU features taken as missing (vkdev.c caps_override)
 *   quirks=+a,-b     driver workarounds on or off (quirks.c)
 *   gpu=<n>          the graphics card by its number in the log's list
 *   gamma=0          the game's own gamma ramp left out
 *   visible=1        every visibility test passes
 *   dsprec=0         the audio DSP on its interpreter
 *   audiostats=1     the audio's stats in the log
 */
#ifndef NATIVE_CORE_DEBUGOPTS_H
#define NATIVE_CORE_DEBUGOPTS_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* "debug.<name>=<value>": the run's value of name (the last one wins, an
 * empty value unsets it). False when it isn't one of the debug options. */
bool nc_debug_set(const char *arg);
/* name's value for this run (name without "debug."), NULL when unset. */
const char *nc_debug_get(const char *name);
/* name=value (without "debug.") is a debug option that is on: one of them,
 * with a value other than its off one (nocache=0 is off, caps=-bc on). */
bool nc_debug_on(const char *name, const char *value);
/* The run's options that are on, "nocache, caps" (empty if none); how many. */
int nc_debug_list(char *out, size_t n);
/* The run's end (core.c nc_core_end): every option unset, for the next
 * run's ini files and command line to set again. */
void nc_debug_reset(void);

#ifdef __cplusplus
}
#endif

#endif
