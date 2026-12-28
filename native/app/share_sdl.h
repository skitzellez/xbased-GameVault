/*
 * xbased front end — SDL's looks at files and folders with the network
 * folders' (net/share.h): a file of the app that looks at games' paths with
 * them includes this last.
 */
#ifndef NATIVE_APP_SHARE_SDL_H
#define NATIVE_APP_SHARE_SDL_H

#include "native/net/share.h"

#ifdef NC_HAVE_SMB

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_stdinc.h>

static inline bool share_path_info(const char *path, SDL_PathInfo *info)
{
    if (!nc_share_path(path)) {
        return SDL_GetPathInfo(path, info);
    }
    struct stat st;
    if (nc_sh_stat(path, &st) != 0) {
        return false;
    }
    if (info) {
        SDL_zerop(info);
        info->type = S_ISDIR(st.st_mode) ? SDL_PATHTYPE_DIRECTORY : SDL_PATHTYPE_FILE;
        info->size = (Uint64)st.st_size;
        info->modify_time = SDL_SECONDS_TO_NS((SDL_Time)st.st_mtime);
    }
    return true;
}

static inline bool share_enumerate(const char *path, SDL_EnumerateDirectoryCallback cb, void *ud)
{
    if (!nc_share_path(path)) {
        return SDL_EnumerateDirectory(path, cb, ud);
    }
    NcShareDir *d = nc_sh_opendir(path);
    SDL_EnumerationResult r = d ? SDL_ENUM_CONTINUE : SDL_ENUM_FAILURE;
    for (const struct dirent *e; r == SDL_ENUM_CONTINUE && (e = nc_sh_readdir(d));) {
        r = cb(ud, path, e->d_name);
    }
    if (d) {
        nc_sh_closedir(d);
    }
    return r != SDL_ENUM_FAILURE;
}

#define SDL_GetPathInfo(path, info) share_path_info(path, info)
#define SDL_EnumerateDirectory(path, cb, ud) share_enumerate(path, cb, ud)

#endif /* NC_HAVE_SMB */

#endif
