/*
 * xbased front end — the game library (library.c): the game folders'
 * disc images, their titles and icons (cached), and box art downloaded
 * from the libretro thumbnails (Microsoft - Xbox, Named_Boxarts).
 */
#ifndef NATIVE_APP_UI_LIBRARY_H
#define NATIVE_APP_UI_LIBRARY_H

#include "native/app/ui/ui.h"
#include "native/app/ui/xbox_data.h"

#include <SDL3/SDL.h>
#include <stdbool.h>

typedef struct LibGame {
    XdGame g;               /* g.title: the name shown (the user's if renamed, else its full one, title_names.h) */
    UiTex *icon_tex, *cover_tex;
    bool cover_tried;       /* its file looked for */
    uint8_t own_cover;      /* library.c's: 0 not looked at, 1 the key's cover, 2 a cover of its own (#671) */
    bool icon_tried;        /* the same, its icon */
    unsigned pic_asked[2];  /* library.c's: the last read asked for (icon, cover) */
    double pic_used[2];     /* library.c's: when last drawn (icon, cover), ui_time */
    int pic_w[2], pic_h[2]; /* library.c's: the texture's size (0 none) */
    int pic_src[2];         /* library.c's: the file's height (0 not read yet) */
    int pic_ask_h[2];       /* library.c's: the height the last read was asked at (0 the file's) */
    bool pic_none[2];       /* library.c's: the last read gave no picture */
    uint8_t *mini;          /* library.c's: its cover small (RGBA), kept when its texture goes */
    int mini_w, mini_h;
    int64_t mtime;
    char orig[128];         /* the disc's own name where another is shown; "" otherwise (lib_disc_name) */
    bool hidden;            /* hidden from the Games screen (lib_show_hidden) */
    bool fav;               /* a favorite (first on the Games screen) */
    int64_t played;         /* when it was last played (time_t), 0 never */
    int64_t playtime;       /* how long it has been played, in seconds */
    int order;              /* its place in the user's own order (1 the first), 0 none yet */
    /* the library's own (library.c): a file is an entry for good (its
     * pointer stays valid until lib_shutdown); one that went away, or a
     * second copy of a game and version another entry shows, isn't shown */
    bool gone, dup;
    bool replaced;          /* its file changed: another entry has it now */
    bool fetch_tried;       /* box art looked for online this run */
    bool fetch_if_none;     /* queued by lib_fetch_all_covers: fetched only if there's no cover yet */
    unsigned seen;          /* the scan pass that found it last */
    bool loose;             /* not the library's: the disc in a drive (dash_disc.c), lib_adopt's */
    uint8_t arc_key;        /* a Chihiro game's key: 0 not looked for yet, else 1 + nc_arc_key's (native/arcade/pic.h) */
} LibGame;

/* Scans the folders (folders: n paths, folders or game files) on a thread:
 * the games the last run found show at once (the cache), each file found
 * joins as it's read, and those not found any more leave at the end. A
 * scan asked for while one runs replaces it (the folders changed). */
void lib_scan(const char *const *folders, int n);
bool lib_scanning(void);
/* A game is being played: the scan goes easy on the disks meanwhile. */
void lib_set_busy(bool busy);
int lib_count(void);
LibGame *lib_get(int i);
/* The games shown (lib_count's), in their order (by title: numbers and
 * the like first, then A to Z); at most max. */
int lib_list(LibGame **out, int max);
/* A title's letter group: 0 for numbers and the rest, 1-26 A to Z. */
int lib_title_group(const char *title);
/* The name its disc gives itself, whatever the one shown is. */
const char *lib_disc_name(const LibGame *g);
/* The name the library shows for a disc read apart from it (x: xd_read_game's):
 * the user's, else its full one, else its disc's. */
void lib_name_for(const XdGame *x, char *out, size_t n);
/* A save's folder has the title ID and a name alone, the disc's or not
 * ("Bond: FRWL"): the name the library shows for that game, else its full
 * one; name as it was where neither is known. */
void lib_name_of_title(uint32_t title_id, char *name, size_t n);
/* The publisher the title ID's first two letters stand for, "" if unknown. */
const char *lib_publisher(const LibGame *g);
/* Textures for the ones on screen (the UI's thread). */
UiTex *lib_icon(LibGame *g);
UiTex *lib_cover(LibGame *g);
/* its cover made for a picture h high (the UI's units: made at the screen's
 * pixels, not the file's), larger later if a larger one is asked */
UiTex *lib_cover_fit(LibGame *g, float h);
/* ... and only read, for a card about to come on the screen */
void lib_cover_ahead(LibGame *g, float h);
/* its cover being read (no picture yet, none found either) */
bool lib_cover_wait(const LibGame *g);
/* a game about to run: the covers and icons kept cut down to a few (those
 * drawn last), the rest read again when the dashboard is back */
void lib_pictures_trim(void);
/* g's cover and icon let go (an entry that isn't the library's: the drive's) */
void lib_pictures_drop(LibGame *g);
/* Box art: g's (or every game's without one) fetched on a thread. */
void lib_fetch_cover(LibGame *g);
/* how the cover lib_fetch_cover asked for ended, once (0: not yet) */
enum { LIB_COVER_GOT = 1, LIB_COVER_NONE, LIB_COVER_FAILED };
int lib_fetch_ended(const LibGame *g);
void lib_fetch_all_covers(void);
/* A game read from where the scan doesn't look (the disc in a drive, g's
 * own and kept: g->loose): its icon kept as the library's are, its box art
 * fetched as theirs when fetch and it has none. */
void lib_adopt(LibGame *g, bool fetch);
const char *lib_fetch_status(void);   /* NULL: idle */
/* The cover picker (the UI's thread): box art names for g, best first,
 * those that fit the game or (query not empty) have the words typed;
 * -1 while the list is still being read, -2 when it couldn't be. */
void lib_cover_picker_open(void);
int lib_cover_candidates(const LibGame *g, const char *query, const char **out, int max);
/* A name's picture: its texture once fetched (NULL meanwhile, fetched on a
 * thread; *failed when it couldn't be). */
UiTex *lib_cover_preview(const char *name, bool *failed);
/* g's cover set to a name's fetched picture: false if it isn't here yet. */
bool lib_set_cover_name(LibGame *g, const char *name);
void lib_poll(void);
/* A Chihiro game's key (MAME's dump of its chip beside it) looked for
 * again: NC_ARC_KEY_OK, _NONE or _OTHER (native/arcade/pic.h). The scan
 * looks each time it passes; this, its page as it opens. */
int lib_arc_key(LibGame *g);
/* g can't be played: a Chihiro game without its key, as last looked */
bool lib_locked(const LibGame *g);
/* A game with this key ("%08X.%u", any case) is in the library (its file
 * found by the scan): its icon and cover are the library's. */
bool lib_has_key(const char *key);
/* Any version of this title ID in the library (none gone) */
bool lib_has_title(uint32_t title_id);
void lib_shutdown(void);
/* A PNG (or JPEG) file as a texture, NULL if it can't be read. */
UiTex *lib_load_png(const char *path);
/* The user's own for a game, kept in <data>/playtime.txt: a name
 * (NULL or "": its own again), hidden or not; hidden games are left out
 * of lib_count / lib_get unless shown. */
void lib_set_name(LibGame *g, const char *name);
void lib_set_hidden(LibGame *g, bool hidden);
void lib_show_hidden(bool show);
/* The games hidden (the copies left out as lib_count leaves them out). */
int lib_hidden_count(void);
/* A favorite or not; played now (launched). Kept in playtime.txt too. */
void lib_set_favorite(LibGame *g, bool fav);
/* The user's own order (#575): g put before `before` (NULL: last), the
 * games numbered again (those not in it yet after the rest, by title). */
void lib_order_move(LibGame *g, LibGame *before);
void lib_set_played(LibGame *g);
/* A session of g's ended after seconds of play: its time played grows. */
void lib_add_playtime(LibGame *g, int64_t seconds);
#ifdef XBASED_UWP
/* the Xbox: the user's changes (names, hidden, favorites, time played)
 * written, as they are on a thread of their own there */
void lib_save_wait(void);
#endif
/* When the game played last was played (time_t), 0 none: the Games screen
 * marks that game. */
int64_t lib_last_played_time(void);
/* A picture file (PNG or JPEG) as the game's box art: false if it can't
 * be read. The UI's thread. */
bool lib_set_cover_file(LibGame *g, const char *path);
/* A game's own covers (its folder, covers/<key>): those downloaded, set
 * from a file or copied there by hand, their file names (A to Z); a cover
 * from before the folder is put in it first. */
void lib_cover_dir(const LibGame *g, char *out, size_t n);
int lib_cover_files(LibGame *g, char (*names)[256], int max);
bool lib_cover_is(const LibGame *g, const char *name);    /* the one in use */
bool lib_use_cover(LibGame *g, const char *name);
/* (the one in use: the game's cover goes too, as lib_remove_cover's) */
bool lib_delete_cover_file(LibGame *g, const char *name);
UiTex *lib_cover_file_tex(const LibGame *g, const char *name);
bool lib_has_cover(const LibGame *g);
/* The cover taken off (it stays in the folder): the default card, and no
 * cover downloaded for the game by itself again until one is set. */
bool lib_remove_cover(LibGame *g);
/* The game's title icon as a file: its PNG; *ico an ICO of it (made on
 * the first call). False without one. */
bool lib_icon_files(const LibGame *g, char *png, size_t pn, char *ico, size_t in);

#endif
