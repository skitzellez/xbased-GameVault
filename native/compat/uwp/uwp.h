/*
 * xbased — the Xbox build's (XBASED_UWP) app: its folders and its start.
 *
 * A UWP app is one process that can't start another, its one window the
 * dashboard's and every game's, as xbased everywhere. The dev tools start
 * it with a game through LocalState's next-run.txt (the arguments and the
 * XBASED_ environment), which the start reads (uwp_next_run) before
 * anything else.
 *
 * Android's app is the same (XBASED_SOLE_APP: the system starts the app
 * once, and the app has no window to close back to: compat/android,
 * android/).
 */
#ifndef NC_UWP_H
#define NC_UWP_H

#if defined(XBASED_UWP) || defined(__ANDROID__)
#define XBASED_SOLE_APP 1
#endif

#ifdef XBASED_SOLE_APP
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the app's own data folder (LocalState; Android's: cfg_data_dir), a
 * separator at the end ("" if only the Windows Runtime knows it and the app
 * isn't running yet) */
const char *uwp_local_dir(void);
/* SDL runs the app: the Windows Runtime may be used from here on */
void uwp_app_started(void);
/* The arguments the dev tools left for this start, its XBASED_ variables
 * set in this environment: the count with argv0 first (*argv allocated,
 * kept), 0 when there were none (a start from the console's menu). The
 * note is gone after. */
int uwp_next_run(const char *argv0, char ***argv);
/* the app closes (CoreApplication's Exit; Android: the activity finished) */
void uwp_exit(void);
/* The app closes and the system starts it again (CoreApplication's
 * RequestRestartAsync; Android: the activity asked for anew, the process
 * then left to its caller to end). False: it can't be, the app goes on. The
 * window's thread. */
bool uwp_restart(void);
#endif

#ifdef XBASED_UWP
/* The memory the app may use (Windows.System.MemoryManager's
 * AppMemoryUsageLimit): 1 GB with Dev Home's App type, 5 GB with Game; 0
 * unknown. Once the app runs (uwp_app_started). */
unsigned long long uwp_mem_limit(void);
/* What it uses of it now (AppMemoryUsage); 0 unknown. */
unsigned long long uwp_mem_usage(void);
/* A message over the app from a thread that isn't the window's (SDL's box
 * pumps the window's events, which on another thread is a crash inside
 * SDL), till it's closed or max_s seconds went by. */
void uwp_message(const char *title, const char *msg, int max_s);
/* the console user's languages, first the preferred, as tags ("es-ES"):
 * how many went in tags (up to max) */
int uwp_user_languages(char tags[][16], int max);
/* The TV back in the console's own mode (HdmiDisplayInformation's
 * SetDefaultDisplayModeAsync), after SDL-uwp moved it to the sharpest mode
 * the TV lists: a TV that takes a 4K signal on a 1080p panel showed its
 * middle, the menu twice too big. The window's thread, after SDL_Init. */
void uwp_tv_mode_restore(void);
/* *w, *h no bigger than that mode (unchanged if unknown) */
void uwp_tv_size(int *w, int *h);
/* the game's window: SDL's CoreWindow (IInspectable) */
void *uwp_core_window(void *sdl_window);
/* no pointer over the window (its PointerCursor none): SDL3-uwp's hidden
 * cursor is its arrow while no window has the mouse. The window's thread. */
void uwp_pointer_hide(void *sdl_window);
/* url's body into the file to, as curl -sfL gets it (redirects followed,
 * true for an HTTP 2xx answer within max_s seconds): msxml6's
 * IXMLHTTPRequest2 (uwp_http.cpp). accept: an Accept header, or NULL. */
bool uwp_http_get(const char *url, const char *to, int max_s, const char *accept);
/* The sound out (uwp_audio.c): XAudio2 plays an SDL_AudioStream of spec's
 * format, as SDL_OpenAudioDeviceStream's would (cb, if any, asked for more
 * the same way; frames a buffer, 0: 10 ms). Paused until
 * uwp_audio_pause(st, false). NULL if no stream could be made. */
struct SDL_AudioSpec;
struct SDL_AudioStream;
struct SDL_AudioStream *uwp_audio_open(const struct SDL_AudioSpec *spec, int frames,
                                       void (*cb)(void *, struct SDL_AudioStream *, int, int), void *user);
void uwp_audio_pause(struct SDL_AudioStream *st, bool on);
/* the stream's sound stopped, the stream destroyed */
void uwp_audio_close(struct SDL_AudioStream *st);

#endif

#ifdef XBASED_SOLE_APP
#ifdef __cplusplus
}
#endif
#endif

#endif
