/*
 * xbased front end — the dashboard (dash.c): the console-style menus
 * before a game: the library, settings, saves, online. Runs until the user
 * leaves; each game it starts runs in a process of its own.
 */
#ifndef NATIVE_APP_UI_DASH_H
#define NATIVE_APP_UI_DASH_H

#include <SDL3/SDL.h>

/* The dashboard in win until the user leaves. exe: this executable (the
 * games' process). */
int dash_run(SDL_Window *win, const char *exe);
#ifdef XBASED_UWP
/* After dash_run: the game chosen to run in this process (its disc, and the
 * option it starts with or NULL), false if none (the app closes) */
bool dash_uwp_go(const char **path, const char **extra);
#endif

/* The in-game menu over the paused game in win: with the interface up as
 * the game's overlay (ui_init_overlay), drawn by the game's presenter over
 * its picture, blurred; otherwise (frame_bmp: its last frame) on a renderer
 * of its own in win, whose presenter let it go. What the player chose, and
 * for a state the slot. Settings changed are saved to the files; live (may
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
       DASH_INGAME_TEST, DASH_INGAME_SERVICE, DASH_INGAME_CARD, DASH_INGAME_TEST_SERVICE };
/* The exit code of a game closing xbased: the dashboard it came from (one
 * waiting for it) closes too */
#define DASH_EXIT_CLOSE 88
struct Config;
/* Full screen in the in-game menu (F11, Alt+Enter): this instead of the
 * window's own, when the game's window is inside a frame (win_frame.h) */
void dash_set_fullscreen_hook(void (*toggle)(void));
/* The pointer's place (window pixels) from elsewhere (the game's frame):
 * false, none; NULL, SDL's own. */
void dash_set_pointer_hook(bool (*where)(float *x, float *y));
/* Called as the dashboard reads its input: the run's pump of the session
 * frame's mouse into this window's events, while the in-game menu's loop
 * has the window (win_main.c). */
void dash_set_pump_hook(void (*pump)(void));
/* The in-game menu's window in front, asked of the run inside the session's
 * frame (its focus events don't come there); else SDL's (#592). */
void dash_set_front_hook(bool (*front)(void));
/* A notice the in-game menu shows as it next opens (a controller gone). */
void dash_ingame_notice(const char *msg);
/* The game's disc is in a drive, read in place (#606): its disc speed is
 * the drive's (Game settings say so, greyed). */
void dash_set_real_drive(bool on);
bool dash_real_drive(void);
int dash_ingame(SDL_Window *win, const char *key, const char *title, const char *frame_bmp, int *slot,
                void (*live)(const struct Config *global, const struct Config *game));
#ifdef XBASED_UWP
/* The settings saved behind (the Xbox writes them on a thread) all written:
 * before the app ends or starts again */
void dash_save_wait(void);
#endif

#endif
