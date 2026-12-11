/*
 * xbased front end — what the dashboard reads from discs and saves
 * (xbox_data.c): an image's game (its XBE's certificate and title image),
 * XPR0 images (title and save icons) as RGBA.
 */
#ifndef NATIVE_APP_UI_XBOX_DATA_H
#define NATIVE_APP_UI_XBOX_DATA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct XdGame {
    char path[1024];        /* the image */
    char title[128];        /* the certificate's name (UTF-8), else the file's */
    uint32_t title_id, version, regions;
    int year;               /* the certificate's date's (the release's, near enough), 0 unknown */
    char key[24];           /* "%08X.%u": its settings', mods', states' folder */
    uint8_t *icon;          /* RGBA, icon_w x icon_h, or NULL */
    int icon_w, icon_h;
    int64_t size;
    uint32_t disc_sig;      /* this disc (xd_read_game): another dump of it the same, a modified one not; 0 unknown */
    bool foreign;           /* another machine's disc (a CD's list, a Dreamcast's GD-ROM): not a game here */
    /* the certificate's save signing keys: its own (+0xC0), and for each
     * alternate title ID (+0x5C) that title's (+0xD0); not in the library's
     * cache (xemu_import.c reads the disc again) */
    bool has_keys;
    uint8_t sig_key[16];
    uint32_t alt_ids[16];
    uint8_t alt_keys[16][16];
} XdGame;

/* The game on an Xbox disc image (XISO, or a full dump's game partition),
 * or a Sega Chihiro's GD-ROM (.cue, .gdi, .chd: native/arcade, its title ID
 * NC_ARC_TITLE_ID's). False when it isn't one; the title is the file's
 * name then. */
bool xd_read_game(const char *path, XdGame *g);
/* g is a Chihiro game's */
bool xd_is_arcade(const XdGame *g);
void xd_free_game(XdGame *g);
/* Every XBE's titles on a disc image (XISO, or a full dump's game partition; a 2-in-1 disc's games each have their
 * own, beside its menu's default.xbe): each XBE's own title and its alternate titles, with their save signing keys.
 * Up to max, each title once; the count. */
int xd_disc_titles(const char *path, uint32_t *ids, uint8_t (*keys)[16], int max);
/* A file's name without its folders, extension and (...) [...] groups. */
void xd_clean_name(const char *path, char *out, size_t n);

/* An XPR0 texture (a title or save image) as RGBA (malloc'ed). */
uint8_t *xd_xpr_decode(const uint8_t *b, size_t n, int *w, int *h);

/* UTF-16LE (n code units) to UTF-8. */
void xd_utf16_to_utf8(const uint16_t *s, size_t n, char *out, size_t cap);

#endif
