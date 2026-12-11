/*
 * libusb's build configuration for xbased's Linux build (native/CMakeLists.txt
 * builds NC_DEPS/libusb itself, static): what its configure script finds on
 * glibc Linux, without udev (devices found through sysfs and netlink), so the
 * program needs no libusb or libudev of the system's.
 */
#define DEFAULT_VISIBILITY __attribute__((visibility("default")))
#define PRINTF_FORMAT(a, b) __attribute__((__format__(__printf__, a, b)))
#define ENABLE_LOGGING 1
#define PLATFORM_POSIX 1
#define HAVE_ASM_TYPES_H 1
#define HAVE_CLOCK_GETTIME 1
#define HAVE_EVENTFD 1
#define HAVE_TIMERFD 1
#define HAVE_NFDS_T 1
#define HAVE_PIPE2 1
#define HAVE_PTHREAD_CONDATTR_SETCLOCK 1
#define HAVE_PTHREAD_SETNAME_NP 1
#define HAVE_SYS_TIME_H 1
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
