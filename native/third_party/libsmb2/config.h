/*
 * libsmb2's build configuration for xbased's Linux, macOS and Android builds
 * (native/CMakeLists.txt builds NC_DEPS/libsmb2 itself, static): what its
 * configure script finds there, with its own NTLM alone for the login (no
 * Kerberos, no OpenSSL).
 */
#define _U_ __attribute__((unused))
#define CONFIGURE_OPTION_TCP_LINGER 1
#define STDC_HEADERS 1
#define HAVE_ARPA_INET_H 1
#define HAVE_DLFCN_H 1
#define HAVE_ERRNO_H 1
#define HAVE_FCNTL_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_LINGER 1
#define HAVE_NETDB_H 1
#define HAVE_NETINET_IN_H 1
#define HAVE_NETINET_TCP_H 1
#define HAVE_POLL_H 1
#define HAVE_SOCKADDR_STORAGE 1
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRINGS_H 1
#define HAVE_STRING_H 1
#define HAVE_SYS_ERRNO_H 1
#define HAVE_SYS_FCNTL_H 1
#define HAVE_SYS_IOCTL_H 1
#define HAVE_SYS_POLL_H 1
#define HAVE_SYS_SOCKET_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TIME_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_SYS_UIO_H 1
#define HAVE_SYS_UNISTD_H 1
#define HAVE_TIME_H 1
#define HAVE_UNISTD_H 1

/* where its random numbers come from */
#ifdef __APPLE__
#define HAVE_SOCKADDR_LEN 1
#define HAVE_ARC4RANDOM_BUF 1
#else
#define HAVE_DEV_URANDOM 1
#ifndef __ANDROID__
#define HAVE_SYS_RANDOM_H 1
#define HAVE_GETRANDOM 1
#endif
#endif
