/*
 * xbased native core — files in memory, beside the host's.
 *
 * The console's cache drives (X, Y and Z: the partitions 3 to 5) hold what a
 * game copies there to have it at hand. They're here, in memory: on the
 * host's disk a game filling them wrote hundreds of megabytes again each
 * time it ran, and waited for each file it made where files are slow to
 * make. On a phone's shared storage a new one takes 3.6 ms and up to 20, and
 * Project Gotham Racing 2's first movie stopped for up to 1.6 s while the
 * game copied its sounds to the drive.
 *
 * What a title leaves there for its next time goes to the disk once, as its
 * session is over, and comes back a piece at a time as it's read
 * (nc_mem_keep, nc_mem_begin): Halo's first level takes 29 s at the disc
 * drive's pace, and 3.5 s from the copy it made the time before.
 *
 * A path that begins with NC_MEM_ROOT is one of these, by the console's rules
 * for names (letters' case ignored). The nc_fs_ calls take any path and any
 * descriptor: those of the memory's here, the rest to the system's call of
 * the same name (0 or a count, -1 and errno). A file's pieces take memory as
 * they're written. When the computer has none to spare the next ones go to a
 * file on the disk (nc_mem_begin's), so no game sees an error for it.
 */
#ifndef NATIVE_CORE_MEMFS_H
#define NATIVE_CORE_MEMFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NC_MEM_ROOT "mem:"

static inline bool nc_mem_path(const char *p)
{
    return !strncmp(p, NC_MEM_ROOT, sizeof(NC_MEM_ROOT) - 1);
}

int nc_fs_open(const char *path, int flags);    /* (a file made: 0664) */
int nc_fs_close(int fd);
int nc_fs_dup(int fd);
ssize_t nc_fs_pread(int fd, void *buf, size_t n, int64_t off);
ssize_t nc_fs_pwrite(int fd, const void *buf, size_t n, int64_t off);
int nc_fs_ftruncate(int fd, int64_t len);
int nc_fs_fsync(int fd);
int nc_fs_fstat(int fd, struct stat *st);
int nc_fs_futimens(int fd, const struct timespec ts[2]);

int nc_fs_stat(const char *path, struct stat *st);
int nc_fs_utimens(const char *path, const struct timespec ts[2]);
int nc_fs_rename(const char *from, const char *to);
int nc_fs_unlink(const char *path);
int nc_fs_mkdir(const char *path);
int nc_fs_rmdir(const char *path);

/* ---- the memory's alone */

typedef struct NcMemInfo {
    bool dir;
    uint64_t size;
    uint64_t birth_ns, atime_ns, mtime_ns;  /* since 1970 */
    uint64_t ctime_ns;                      /* its last change of any kind: never the same twice */
} NcMemInfo;

/* path's; false: not there (errno ENOENT: its last name alone isn't) */
bool nc_mem_info(const char *path, NcMemInfo *info);
/* folder dir's entry of that name: its own in real, as it was made */
bool nc_mem_find(const char *dir, const char *name, char *real, size_t cap, NcMemInfo *info);
/* each entry of folder dir, in the order they were made; false: no such folder */
bool nc_mem_each(const char *dir, void (*fn)(void *ud, const char *name, const NcMemInfo *info), void *ud);
/* what the files under folder dir take, in whole clusters */
uint64_t nc_mem_usage(const char *dir, uint32_t cluster);

/* Folder dir with nothing in it any more, at once (what's open, till its close). */
void nc_mem_empty(const char *dir);

/* A session begins, its file on the disk path (made when needed: what
 * there's no memory for, and what's kept): with what's here since the last
 * one, or else what was kept in that file. One process at a time has a
 * file's; another begins with nothing and keeps nothing. */
void nc_mem_begin(const char *path);
/* The session over: what's here goes to the disk for the next one, on a
 * thread of its own, if any of it changed. One that begins meanwhile stops
 * it without waiting for the drive, and nothing is lost: until all of it is
 * there the disk has what was kept before. */
void nc_mem_keep(void);
/* That one done, ms at most (true: none is at it) */
bool nc_mem_keep_wait(int ms);
/* All of it let go of: what was kept stays on the disk, and the next
 * session begins with that. */
void nc_mem_drop(void);
/* ... and nothing kept on the disk either. */
void nc_mem_forget(void);

#ifdef __cplusplus
}
#endif

#endif
