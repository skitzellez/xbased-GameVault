/*
 * xbased front end — settings files (config.c). One option a line, as the
 * command line takes them ("scale=2", "uncap", "mod=60fps"); '#' comments.
 * xbased.ini holds the global ones, settings/<TITLE ID>.<version>.ini a
 * game's (the game's override the global, the command line both).
 */
#ifndef NATIVE_APP_UI_CONFIG_H
#define NATIVE_APP_UI_CONFIG_H

#include <stdbool.h>
#include <stdio.h>

#define CFG_MAX 256

typedef struct Config {
    char path[1024];
    int n;
    char key[CFG_MAX][48];
    char val[CFG_MAX][464];     /* "" for a flag ("uncap"); "1" is written as the flag */
    bool flag[CFG_MAX];
    char comments[2048];        /* the file's leading comment lines, kept */
} Config;

void cfg_load(Config *c, const char *path);
/* A settings file opened to be read ("rb"). On Windows one another program
 * is putting in place (another xbased's cfg_save, an editor's) refuses to
 * open for that moment: tried again, not taken as missing (missing, the
 * defaults were read, and saved over the user's settings later, #601). */
FILE *cfg_open(const char *path);
bool cfg_save(const Config *c);
/* What an option does, as cfg_save notes it above its line (config_doc.c,
 * #794): its name in the settings and its values. NULL: none known. */
const char *cfg_doc(const char *key);
/* The file written by something else (a text editor, a game) since this
 * process last read or wrote it. */
bool cfg_changed_outside(const Config *c);
const char *cfg_get(const Config *c, const char *key);    /* NULL: unset */
int cfg_int(const Config *c, const char *key, int def);
bool cfg_bool(const Config *c, const char *key, bool def);
void cfg_set(Config *c, const char *key, const char *val);
void cfg_set_int(Config *c, const char *key, int v);
void cfg_set_bool(Config *c, const char *key, bool v);
void cfg_unset(Config *c, const char *key);
/* Asynchronous shaders and the prebuild became off by default (1.0.73): a
 * setting of either from before goes, once (a mark keeps one made since).
 * True when one went. */
bool cfg_shaders_migrate(Config *c);
/* Keys that may repeat (mod=, cheat=): all their values. */
int cfg_all(const Config *c, const char *key, const char **out, int max);
void cfg_add(Config *c, const char *key, const char *val);
void cfg_remove_value(Config *c, const char *key, const char *val);

/* Where the emulator keeps its data (xbased.ini, playtime.txt, hdd, states,
 * settings/, covers/, games/): beside the executable (Windows, or a portable.txt there), else
 * the user's data folder (Linux: ~/.local/share/xbased). Ends in a separator. */
const char *cfg_data_dir(void);
/* Where the consoles' hard disk (hdd) and the save states (states) are: the
 * data folder, or on the Xbox the folder of a USB drive chosen for them
 * (Settings > System; dash_room.c). Ends in a separator. The folder chosen
 * is named even while its drive isn't there: cfg_room_there says whether it
 * is, and no game starts without it (a blank hard disk on the console would
 * take the saves made meanwhile). */
const char *cfg_room_dir(void);
#ifdef XBASED_UWP
bool cfg_room_there(void);
bool cfg_room_set(const char *dir);     /* kept for the next starts; the data folder: the console's again */
#endif
/* A game's own settings file, settings/<key>.ini in the data folder (key
 * "<TITLE ID>.<version>"). They were games/<key>.ini, among the games the
 * dashboard copies there (#606) and whatever else a player keeps in it:
 * one left there is moved over when the game's is asked for and there is
 * none in settings/ yet (#641). */
void cfg_game_path(const char *key, char *out, size_t n);
/* Every games/<key>.ini moved to settings/ at once (the dashboard's start),
 * so the games folder holds games only. The files moved. */
int cfg_game_settings_move(void);
/* The debug options on (#794) in xbased.ini and the games' own files, as
 * "xbased.ini: debug.nocache=1, debug.gamma=0 · settings/<key>.ini: debug.caps=-bc"
 * in out; how many. */
int cfg_debug_scan(char *out, size_t n);
#ifdef XBASED_UWP
/* Makes the folder dir if it is not there, once a run: the same folder asked
 * again later is not looked at (it was made, or was there: on the Xbox each
 * look is a slow call through the broker). */
bool cfg_make_dir(const char *dir);
#endif
/* The global settings' file: xbased.ini in the data folder, or the one the
 * command line named (-c, --config) or XBASED_CONFIG names. */
const char *cfg_global_path(void);
/* The hard disk's cache partitions (X, Y and Z: Partition3 to 5 and their
 * heads, raw-partition3 to 5.bin) emptied, as a console's cache cleared:
 * the titles copy their files from the disc there again (#308). hdd: the
 * hard disk's folder, NULL the data folder's. The files removed, or -1. */
int cfg_clear_game_cache(const char *hdd);
/* Beside the executable (fonts, mods). */
const char *cfg_exe_dir(void);
/* Runs a helper program (curl, tar) to its end, with no window of its own
 * (a console's, on Windows); true when it exits with 0. */
bool cfg_run(const char *const *args);
#if defined(XBASED_UWP) || defined(__ANDROID__)
/* url's body into the file to (true for an HTTP 2xx answer within max_s
 * seconds, redirects followed): the system's HTTP (an app on the Xbox
 * starts no programs, curl among them; Android has no curl). accept: an
 * Accept header, or NULL. */
bool cfg_fetch(const char *url, const char *to, int max_s, const char *accept);
#endif

#endif
