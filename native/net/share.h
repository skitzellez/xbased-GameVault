/*
 * xbased native core — network folders (SMB) on Linux, macOS and Android.
 *
 * Windows and the Xbox open \\PC\folder as they open any path. Elsewhere a
 * share has to be mounted first, which a phone can't do and a Steam Deck
 * makes hard; the client here is xbased's own (libsmb2), read only, for the
 * games. Its paths are smb://PC/folder/..., and the functions below take
 * them, and the descriptors opened from them, giving any other to the
 * system's own.
 *
 * A file that opens, lists or reads what may be a game includes this after
 * the system's headers: open, stat, pread... are these from there on, as
 * compat/win's are in the whole Windows build. The descriptor of a share's
 * file is a real one (of /dev/null), so no other file ever has its number.
 */
#ifndef NATIVE_NET_SHARE_H
#define NATIVE_NET_SHARE_H

#include <stdbool.h>
#include <stddef.h>

#ifdef NC_HAVE_SMB

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NC_SHARE_SCHEME "smb://"

/* path is a network folder's, or of a file in one */
bool nc_share_path(const char *path);
/* What someone may type or have copied from Windows for one (\\PC\folder,
 * //PC/folder, smb://PC/folder, PC\folder) as its path here, with no
 * separator at the end; false: no computer and folder in it. */
bool nc_share_tidy(const char *typed, char *out, size_t cap);
/* the computer's name in a path; false: not a share's */
bool nc_share_server(const char *path, char *out, size_t cap);

/* How the last try to use path's computer went (the browser's to tell) */
typedef enum NcShareState {
    NC_SHARE_OK,        /* it answers (or wasn't tried) */
    NC_SHARE_AWAY,      /* no computer of that name, or no answer from it */
    NC_SHARE_LOGIN,     /* it asks who: a user and password (nc_share_login) */
    NC_SHARE_NONE       /* it has no such folder */
} NcShareState;
NcShareState nc_share_state(const char *path);

/* The user and password for a computer's shares, "" for a guest: what they
 * are until told otherwise. Its connections are made again with them.
 * nc_share_logins: the file they are kept in, only its owner's to read; the
 * ones it has are used from there on. */
void nc_share_login(const char *server, const char *user, const char *password);
void nc_share_logins(const char *file);

/* The path a share's descriptor was opened with; false: another file's */
bool nc_share_fd_path(int fd, char *out, size_t cap);

typedef struct NcShareDir NcShareDir;
int nc_sh_open(const char *path, int flags, ...);
int nc_sh_close(int fd);
int nc_sh_dup(int fd);
ssize_t nc_sh_pread(int fd, void *buf, size_t n, off_t off);
off_t nc_sh_lseek(int fd, off_t off, int whence);   /* a share's: its size (0, SEEK_END) alone */
int nc_sh_fstat(int fd, struct stat *st);
int nc_sh_stat(const char *path, struct stat *st);
FILE *nc_sh_fopen(const char *path, const char *mode);
NcShareDir *nc_sh_opendir(const char *path);
struct dirent *nc_sh_readdir(NcShareDir *d);
int nc_sh_closedir(NcShareDir *d);

#ifdef __cplusplus
}
#endif

#ifndef NC_SHARE_OWN
#define open(...) nc_sh_open(__VA_ARGS__)
#define close(fd) nc_sh_close(fd)
#define dup(fd) nc_sh_dup(fd)
#define pread(fd, buf, n, off) nc_sh_pread(fd, buf, n, off)
#define lseek(fd, off, whence) nc_sh_lseek(fd, off, whence)
#define fstat(fd, st) nc_sh_fstat(fd, st)
#define stat(path, st) nc_sh_stat(path, st)
#define fopen(path, mode) nc_sh_fopen(path, mode)
#define DIR NcShareDir
#define opendir(path) nc_sh_opendir(path)
#define readdir(d) nc_sh_readdir(d)
#define closedir(d) nc_sh_closedir(d)
#endif

#else   /* the system opens them as any path */

#define nc_share_path(path) ((void)(path), false)
#define nc_share_tidy(typed, out, cap) false
#define nc_share_fd_path(fd, out, cap) false

#endif /* NC_HAVE_SMB */

#endif
