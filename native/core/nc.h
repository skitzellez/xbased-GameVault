/*
 * xbased native core — common definitions.
 *
 * The native core runs an Xbox title: the translator (native/cpu) runs the
 * 32-bit guest code as x86-64 code, the guest's memory at host address 0,
 * and the Xbox kernel is reimplemented in native/kernel.
 */
#ifndef NATIVE_CORE_NC_H
#define NATIVE_CORE_NC_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NC_PAGE 4096u

/* Log line under the given tag (log.c). */
void nc_log(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void nc_vlog(const char *tag, const char *fmt, va_list ap) __attribute__((format(printf, 2, 0)));
void nc_log_set_file(FILE *f);   /* nc_log to f, not stderr (the Xbox) */
void nc_log_set_mirror(FILE *f);
/* Game Vault: a game's own text before it is logged: long runs of hex digits (9 or more) are starred out. The
 * Insignia setup disc prints the console's serial number, hard drive key and online key, and players send us their
 * logs. An address (8 digits) stays as it is. */
void nc_log_hide_keys(char *text); /* every nc_log line also to f, its first 2 MB */
/* A report line ("tag: text\n") to fd, or with fd < 0 to the log (the app's
 * on-demand dumps). */
void nc_dump_line(int fd, const char *line, size_t len);

static inline uint16_t nc_rd16(const void *p)
{
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}

static inline uint32_t nc_rd32(const void *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline void nc_wr16(void *p, uint16_t v)
{
    memcpy(p, &v, 2);
}

static inline void nc_wr32(void *p, uint32_t v)
{
    memcpy(p, &v, 4);
}

static inline uint32_t nc_align_up(uint32_t v, uint32_t a)
{
    return (v + a - 1) & ~(a - 1);
}

#ifdef __cplusplus
}
#endif

#endif
