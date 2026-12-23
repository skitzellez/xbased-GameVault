/*
 * xbased native core — the debug switches (debug.xbased.*): values set while
 * running (the frame rate's limit goes so), and in the builds made to
 * investigate (devenv.h) under them props.ini beside the executable
 * (name=value lines, '#' comments, read again when it changes), else the
 * environment, the name upper-cased with '.' as '_' (debug.xbased.perf:
 * DEBUG_XBASED_PERF). Any thread.
 */
#ifndef NATIVE_CORE_PROPS_H
#define NATIVE_CORE_PROPS_H

#define NC_PROP_NAME_MAX 32
#define NC_PROP_VALUE_MAX 92

#ifdef __cplusplus
extern "C" {
#endif

/* name's value in value (NC_PROP_VALUE_MAX bytes; empty when unset), its length. */
int nc_prop_get(const char *name, char *value);
/* A value set while running, over props.ini's (NULL: unset). */
void nc_prop_set(const char *name, const char *value);
/* The run's end (core.c nc_core_end): the values set while running gone
 * (the front end sets the next run's again) and props.ini read afresh when
 * next asked. */
void nc_props_reset(void);

#ifdef __cplusplus
}
#endif

#endif
