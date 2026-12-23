/* xbased on macOS: the signal frame's types (Darwin's <ucontext.h> wants
 * _XOPEN_SOURCE for routines the core never calls) */
#ifndef NC_MACOS_UCONTEXT_H
#define NC_MACOS_UCONTEXT_H
#include <signal.h>
#include <sys/ucontext.h>
#endif
