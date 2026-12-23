/*
 * xbased native core — the environment's debug switches (XBASED_HLE_...,
 * NC_TRACE_...): read in the builds made to investigate alone (the dev
 * control's, XBASED_DEVCTL, or XBASED_DIAG's). In a release each is as if
 * it weren't set, and the code behind it isn't there.
 */
#ifndef NATIVE_CORE_DEVENV_H
#define NATIVE_CORE_DEVENV_H

#include <stdlib.h>

#if defined(XBASED_DEVCTL) || (defined(XBASED_DIAG) && XBASED_DIAG)
#define NC_DEV_BUILD 1
#define nc_devenv(name) getenv(name)
#else
#define NC_DEV_BUILD 0
#define nc_devenv(name) ((char *)0)
#endif

#endif
