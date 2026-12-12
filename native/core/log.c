/*
 * xbased native core — logging (stderr, the log file).
 */
#include "native/core/nc.h"

#include <stdio.h>
#include <unistd.h>

/* the log's own file where stderr can't be turned into one (the Xbox: an
 * app there has no standard streams, so freopen left xbased.log empty) */
static FILE *g_log_file;
/* a second copy (the Xbox: Game Vault's shared logs folder, which its
 * problem reports carry), up to 2 MB */
static FILE *g_log_mirror;
static long g_mirror_left;

void nc_log_set_file(FILE *f)
{
    g_log_file = f;
}

void nc_log_set_mirror(FILE *f)
{
    g_log_mirror = f;
    g_mirror_left = 2L << 20;
}

void nc_log(const char *tag, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fprintf(g_log_file ? g_log_file : stderr, "%s: %s\n", tag, buf);
    if (g_log_mirror && g_mirror_left > 0) {
        const int n = fprintf(g_log_mirror, "%s: %s\n", tag, buf);
        g_mirror_left -= n > 0 ? n : 0;
    }
}

void nc_dump_line(int fd, const char *line, size_t len)
{
    if (fd >= 0) {
        write(fd, line, len);
        return;
    }
    char tag[64] = "xbased-native";
    const char *colon = memchr(line, ':', len);
    if (colon && (size_t)(colon - line) < sizeof(tag)) {
        memcpy(tag, line, (size_t)(colon - line));
        tag[colon - line] = '\0';
        len -= (size_t)(colon - line) + 1;
        line = colon + 1;
    }
    while (len && *line == ' ') {
        line++;
        len--;
    }
    while (len && line[len - 1] == '\n') {
        len--;
    }
    nc_log(tag, "%.*s", (int)len, line);
}
