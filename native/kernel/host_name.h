/*
 * xbased native core — the console's file names on the host.
 *
 * Names the console's FATX takes that a host can't hold as they are: one
 * ending in spaces or dots (Windows drops them, and the name becomes
 * another), the device names (CON, NUL, COM1 and the like, with or without
 * an extension) and the letters past ASCII, one byte each (Latin-1): hosts'
 * names are UTF-8, where such a byte alone is no letter (Windows keeps
 * another in its place, so the file isn't found again, and macOS or a folder
 * kept in sync take no such name). On the host those characters are kept as
 * =XX (hex), and '=', which FATX doesn't take, as =3D, on every host alike so
 * a hard disk folder moves between them. RalliSport Challenge makes a folder
 * named " " in its save folder for each profile: on Windows that was the save
 * folder itself, the create failed, and the game said the console had no free
 * blocks to save. FIFA Street 2 in French saves in "données du jeu" (#906).
 * Header-only: the kernel's, and the front end's for the saves it brings in.
 */
#ifndef NC_HOST_NAME_H
#define NC_HOST_NAME_H

#include "native/kernel/rtl_case.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

static inline bool nc_dos_device(const char *n)
{
    static const char *const devs[] = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"};
    const size_t len = strcspn(n, ".");
    for (size_t i = 0; i < sizeof(devs) / sizeof(devs[0]); i++) {
        if (len == strlen(devs[i]) && !strncasecmp(n, devs[i], len)) {
            return true;
        }
    }
    return len == 4 && (!strncasecmp(n, "COM", 3) || !strncasecmp(n, "LPT", 3)) && n[3] >= '0' && n[3] <= '9';
}

static inline void nc_name_to_host(const char *g, char *h, size_t cap)
{
    const size_t n = strlen(g);
    if (!strcmp(g, ".") || !strcmp(g, "..")) {
        snprintf(h, cap, "%s", g);
        return;
    }
    size_t keep = n, o = 0;
    while (keep && (g[keep - 1] == ' ' || g[keep - 1] == '.')) {
        keep--;
    }
    const bool dev = nc_dos_device(g);
    for (size_t i = 0; i < n && o + 4 < cap; i++) {
        const unsigned char c = (unsigned char)g[i];
        if (c == '=' || c >= 0x80 || i >= keep || (i == 0 && dev)) {
            o += (size_t)snprintf(h + o, cap - o, "=%02X", c);
        } else {
            h[o++] = (char)c;
        }
    }
    h[o] = 0;
}

static inline int nc_hex_digit(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* Those letters as they come too: in UTF-8 where a console's folder was copied
 * by other means, or the byte alone (what a Linux host kept before) */
static inline void nc_name_from_host(const char *h, char *g, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; h[i] && o + 1 < cap; i++) {
        int hi, lo;
        if (h[i] == '=' && (hi = nc_hex_digit(h[i + 1])) >= 0 && (lo = nc_hex_digit(h[i + 2])) >= 0) {
            g[o++] = (char)(hi << 4 | lo);
            i += 2;
        } else if ((h[i] & 0xFE) == 0xC2 && (h[i + 1] & 0xC0) == 0x80) {
            g[o++] = (char)((h[i] & 3) << 6 | (h[i + 1] & 0x3F));
            i++;
        } else {
            g[o++] = h[i];
        }
    }
    g[o] = 0;
}

/* The same name to the console, whatever the case */
static inline bool nc_name_same(const char *a, const char *b)
{
    while (*a && nc_rtl_upper((uint8_t)*a) == nc_rtl_upper((uint8_t)*b)) {
        a++;
        b++;
    }
    return !*a && !*b;
}

#endif
