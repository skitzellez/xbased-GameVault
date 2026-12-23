/*
 * The debug options of the ini files (native/core/debugopts.c, #794): which
 * names are taken, the last value winning, an empty one unsetting, the off
 * values and the list the notices show.
 */
#include "native/core/debugopts.h"

#include <stdio.h>
#include <string.h>

static int g_fail;

#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);      \
            g_fail++;                                               \
        }                                                           \
    } while (0)

static bool eq(const char *a, const char *b)
{
    return a && b && !strcmp(a, b);
}

int main(void)
{
    char list[200];
    CHECK(nc_debug_list(list, sizeof(list)) == 0 && !list[0]);

    /* only debug.<one of them> */
    CHECK(!nc_debug_set("nocache=1"));
    CHECK(!nc_debug_set("debug.xbased.state=save:1"));
    CHECK(!nc_debug_set("debug.nocach=1"));
    CHECK(!nc_debug_set("debug.nocache2=1"));
    CHECK(nc_debug_get("nocache") == NULL);

    CHECK(nc_debug_set("debug.nocache=1"));
    CHECK(eq(nc_debug_get("nocache"), "1"));
    CHECK(nc_debug_set("debug.caps= -bc,-eds2 "));
    CHECK(eq(nc_debug_get("caps"), "-bc,-eds2"));
    CHECK(nc_debug_list(list, sizeof(list)) == 2 && !strcmp(list, "nocache, caps"));

    /* the game's after the global one: the last one wins, an empty one unsets */
    CHECK(nc_debug_set("debug.nocache=0"));
    CHECK(eq(nc_debug_get("nocache"), "0"));
    CHECK(nc_debug_list(list, sizeof(list)) == 1 && !strcmp(list, "caps"));
    CHECK(nc_debug_set("debug.caps="));
    CHECK(nc_debug_get("caps") == NULL);
    CHECK(nc_debug_list(list, sizeof(list)) == 0);

    /* off values: each its own; the rest are on with any value */
    CHECK(!nc_debug_on("gamma", "1") && nc_debug_on("gamma", "0"));
    CHECK(!nc_debug_on("dsprec", "1") && nc_debug_on("dsprec", "0"));
    CHECK(!nc_debug_on("visible", "0") && nc_debug_on("visible", "1"));
    CHECK(!nc_debug_on("audiostats", "0") && nc_debug_on("audiostats", "1"));
    CHECK(nc_debug_on("interpreters", "0") && nc_debug_on("interpreters", "2"));
    CHECK(nc_debug_on("asyncbuild", "0") && nc_debug_on("gpu", "1"));
    CHECK(nc_debug_on("quirks", "+no_gpl") && !nc_debug_on("quirks", ""));
    CHECK(!nc_debug_on("nosuch", "1") && !nc_debug_on("caps", NULL));

    /* a flag line ("debug.visible") is 1; the list in the options' order */
    CHECK(nc_debug_set("debug.visible"));
    CHECK(eq(nc_debug_get("visible"), "1"));
    CHECK(nc_debug_set("debug.dsprec=0") && nc_debug_set("debug.interpreters=2"));
    CHECK(nc_debug_list(list, sizeof(list)) == 3 && !strcmp(list, "interpreters, visible, dsprec"));
    /* a short buffer: cut, counted whole */
    char small[8];
    CHECK(nc_debug_list(small, sizeof(small)) == 3 && strlen(small) == 7);

    if (!g_fail) {
        printf("PASS debugopts\n");
    }
    return g_fail != 0;
}
