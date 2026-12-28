/*
 * xbased front end — the dashboard (dash.c): the console-style menus
 * before a game: the library, settings, saves, online. Runs until the user
 * leaves or starts a game, which runs in this process on the same window
 * (win_main.c), the dashboard kept for its return.
 */
#ifndef NATIVE_APP_UI_DASH_H
#define NATIVE_APP_UI_DASH_H

#include <SDL3/SDL.h>

/* The dashboard in win until the user leaves or starts a game (dash_go).
 * The first time it starts; after a game it comes back as it was. exe:
 * this executable (desktop shortcuts). */
int dash_run(SDL_Window *win, const char *exe);
/* After dash_run: the game chosen (its disc, and its options one a line,
 * or NULL), false if none (xbased closes) */
bool dash_go(const char **path, const char **extra);
/* The game's session over (all its runs): its time paused, left out of its
 * time played; closing, xbased closes with it (the dashboard's end) */
void dash_game_over(uint64_t paused_ms, bool closing);
/* SDL's quit came while the dashboard or the in-game menu read the input:
 * xbased closes (not just the window: the system's stop) */
bool dash_app_quit(void);
/* The boot animation before a game (#819, bootanim=1): the one on the hard
 * disk hdd (NULL: the settings' own), its Xbox path in xpath; false if none */
bool dash_bootanim_find(const char *hdd, char *xpath, size_t n);
#ifdef XBASED_UWP
/* a move of the saves to another folder under way: waited for (dash_room.c) */
void dash_room_wait(void);
/* the drive with the saves is away: the dashboard says so as it next opens */
void dash_room_missing(void);
#endif
/* the window to the front, restored if minimized */
void window_raise(SDL_Window *win);

/* The in-game menu over the paused game in win: the interface as the
 * game's overlay (ui_init_overlay), drawn by the game's presenter over its
 * picture, blurred. What the player chose, and for a state the slot. Settings changed are saved to the files; live (may
 * be NULL), each frame, has the ones being changed, to show at once.
 * QUIT is the menu's Quit to dashboard, EXIT the window closed while the
 * menu was up, CLOSE its Quit xbased (Interface > Quit from a game: Close
 * xbased, ui.quit=exit). */
enum { DASH_INGAME_RESUME, DASH_INGAME_SAVE, DASH_INGAME_LOAD, DASH_INGAME_RESTART, DASH_INGAME_QUIT,
       DASH_INGAME_EXIT, DASH_INGAME_CLOSE,
       /* an arcade game's: its cabinet's Test button (the service menu),
        * its Service button, pressed as the game resumes; player 1's card
        * put in its reader or taken out, Test and Service together (what
        * leaves the input tests of a game's test mode) */
       DASH_INGAME_TEST, DASH_INGAME_SERVICE, DASH_INGAME_CARD, DASH_INGAME_TEST_SERVICE,
#ifdef __ANDROID__
       DASH_INGAME_TOUCH,   /* the touch controller's editor over the game */
#endif
};
struct Config;
/* A notice the in-game menu shows as it next opens (a controller gone). */
void dash_ingame_notice(const char *msg);
/* the in-game menu's hints for a controller (it was opened from one, or
 * played with one last) or for the keyboard: the game's last input (#772) */
void dash_pad_hint(bool pad);
/* The game's disc is in a drive, read in place (#606): its disc speed is
 * the drive's (Game settings say so, greyed). */
void dash_set_real_drive(bool on);
bool dash_real_drive(void);
/* The menu over a game: key its "%08X.%u", title the name shown for it and
 * disc_name the one its disc gives itself (library.h). */
int dash_ingame(SDL_Window *win, const char *key, const char *title, const char *disc_name, int *slot,
                void (*live)(const struct Config *global, const struct Config *game));
#ifdef XBASED_UWP
/* The settings saved behind (the Xbox writes them on a thread) all written:
 * before the app ends */
void dash_save_wait(void);
#endif

#endif
