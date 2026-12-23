/*
 * xbased native core — the debug options (debugopts.h, #794).
 */
#include "native/core/debugopts.h"

#include <stdio.h>
#include <string.h>

/* each option and its off value (NULL: any value is on, as each overrides
 * what xbased picks by itself) */
static const struct {
    const char *name;
    const char *off;
} k_opts[] = {
    {"nocache", "0"}, {"interpreters", NULL}, {"asyncbuild", NULL}, {"caps", NULL}, {"quirks", NULL},
    {"gpu", NULL},    {"gamma", "1"},         {"visible", "0"},     {"dsprec", "1"}, {"audiostats", "0"},
};
#define NOPTS (sizeof(k_opts) / sizeof(k_opts[0]))

static char g_val[NOPTS][96];

static int find(const char *name, size_t n)
{
    for (size_t i = 0; i < NOPTS; i++) {
        if (strlen(k_opts[i].name) == n && !strncmp(k_opts[i].name, name, n)) {
            return (int)i;
        }
    }
    return -1;
}

bool nc_debug_set(const char *arg)
{
    if (strncmp(arg, "debug.", 6)) {
        return false;
    }
    const char *name = arg + 6, *eq = strchr(name, '=');
    const int i = find(name, eq ? (size_t)(eq - name) : strlen(name));
    if (i < 0) {
        return false;
    }
    const char *v = eq ? eq + 1 : "1";
    while (*v == ' ' || *v == '\t') {
        v++;
    }
    snprintf(g_val[i], sizeof(g_val[i]), "%s", v);
    size_t l = strlen(g_val[i]);
    while (l && (g_val[i][l - 1] == ' ' || g_val[i][l - 1] == '\t')) {
        g_val[i][--l] = 0;
    }
    return true;
}

const char *nc_debug_get(const char *name)
{
    const int i = find(name, strlen(name));
    return i >= 0 && g_val[i][0] ? g_val[i] : NULL;
}

bool nc_debug_on(const char *name, const char *value)
{
    const int i = find(name, strlen(name));
    return i >= 0 && value && value[0] && !(k_opts[i].off && !strcmp(value, k_opts[i].off));
}

int nc_debug_list(char *out, size_t n)
{
    int count = 0;
    size_t len = 0;
    if (n) {
        out[0] = 0;
    }
    for (size_t i = 0; i < NOPTS; i++) {
        if (nc_debug_on(k_opts[i].name, g_val[i])) {
            if (len < n) {
                len += (size_t)snprintf(out + len, n - len, "%s%s", count ? ", " : "", k_opts[i].name);
            }
            count++;
        }
    }
    return count;
}

void nc_debug_reset(void)
{
    memset(g_val, 0, sizeof(g_val));
}
