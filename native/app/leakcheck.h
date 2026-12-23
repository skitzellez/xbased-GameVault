/*
 * xbased dev builds (XBASED_DEVCTL) — what a run leaves behind: the
 * program's own variables (its writable sections, .data and .bss) copied
 * before the first run, and compared after each one, the bytes that
 * didn't come back to their value written to leaks.txt in the data folder
 * as offsets in the program. tools-local/oneproc/leaks.py names them from
 * the linker's map (Windows) or nm (Linux, Android). On with
 * XBASED_LEAKCHECK=1; off, both calls do nothing.
 *
 * Every part of the core puts its variables back as a new process has them
 * at a run's end (core.h nc_core_end): what the list shows is a variable
 * missed, or one kept for the whole process on purpose (the presenter's,
 * the caches'), which the tool's list of those leaves out.
 */
#ifndef XBASED_LEAKCHECK_H
#define XBASED_LEAKCHECK_H

#ifdef XBASED_DEVCTL
#include <stdbool.h>

/* A run about to start (the copy, before the first one), or just ended
 * (the comparison, title: the run's game for the list) */
void nc_leak_run_start(void);
void nc_leak_run_end(const char *data_dir, const char *title);
#endif

#endif
