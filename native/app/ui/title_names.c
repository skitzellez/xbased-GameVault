/*
 * The games' full names (title_names.h), from the list tools/db/build_names.py
 * makes.
 */
#include "native/app/ui/title_names.h"

#include <SDL3/SDL.h>
#include <stddef.h>

typedef struct {
    uint32_t id;
    uint8_t regions;        /* 1 North America, 2 Japan, 4 the rest; with version, the edition (0, 0: any other) */
    uint32_t version;
    const char *own, *full;
} TitleName;

static const TitleName k_names[] = {
#include "native/app/ui/title_names.inc"
};

/* s's letters and digits alone, in lower case */
static void bare(const char *s, char *out, size_t n)
{
    size_t o = 0;
    for (; *s && o + 1 < n; s++) {
        const unsigned char c = (unsigned char)*s;
        if (c < 0x80 && SDL_isalnum(c)) {
            out[o++] = (char)SDL_tolower(c);
        }
    }
    out[o] = 0;
}

bool title_name_same(const char *a, const char *b)
{
    if (!SDL_strcasecmp(a, b)) {
        return true;
    }
    char x[128], y[128];
    bare(a, x, sizeof(x));
    bare(b, y, sizeof(y));
    return x[0] && !SDL_strcmp(x, y);
}

const char *title_full_name(uint32_t title_id, const char *own, uint32_t regions, uint32_t version)
{
    /* the title ID's first row (they go by title ID) */
    size_t lo = 0, hi = sizeof(k_names) / sizeof(k_names[0]);
    while (lo < hi) {
        const size_t m = (lo + hi) / 2;
        if (k_names[m].id < title_id) {
            lo = m + 1;
        } else {
            hi = m;
        }
    }
    /* the name as it is, then by its letters (a save's: "007™: Everything or Nothing™") */
    for (int loose = 0; loose < 2; loose++) {
        for (size_t i = lo; i < sizeof(k_names) / sizeof(k_names[0]) && k_names[i].id == title_id; i++) {
            const TitleName *n = &k_names[i];
            if (((!n->regions && !n->version) || (n->regions == (regions & 7) && n->version == version)) &&
                (loose ? title_name_same(n->own, own) || title_name_same(n->full, own) :
                         !SDL_strcasecmp(n->own, own))) {
                return SDL_strcmp(n->full, own) ? n->full : NULL;
            }
        }
    }
    return NULL;
}
