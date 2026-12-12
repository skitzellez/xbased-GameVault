/*
 * xbased — the Xbox build's (XBASED_UWP) app: its folders and its runs.
 *
 * A UWP app is one process that can't start another: each run of the
 * desktop's (the dashboard, a game, the game again for a state loaded or a
 * title's relaunch) is this app restarted (CoreApplication's
 * RequestRestartAsync), the arguments and the XBASED_ environment it would
 * have had written for it in LocalState's next-run.txt, which the next start
 * reads (uwp_next_run) before anything else.
 */
#ifndef NC_UWP_H
#define NC_UWP_H

#ifdef XBASED_UWP
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the app's own data folder (LocalState), a separator at the end ("" if only
 * the Windows Runtime knows it and the app isn't running yet) */
const char *uwp_local_dir(void);
/* SDL runs the app: the Windows Runtime may be used from here on */
void uwp_app_started(void);
/* The arguments the run before left for this one, its XBASED_ variables
 * set in this environment: the count with argv0 first (*argv allocated, kept),
 * 0 when there were none (a start from the console's menu). The note is
 * gone after. */
int uwp_next_run(const char *argv0, char ***argv);
/* The next run's note: argv[0..argc) (none: the dashboard) and this
 * environment's XBASED_ variables, good for valid_s seconds */
void uwp_note_next(int argc, const char *const *argv, int valid_s);
/* This app started again (the note written first, uwp_note_next): returns
 * only if Windows didn't restart it, the note then kept for ten minutes (the
 * next start from the console's menu takes it) */
bool uwp_restart(int argc, const char *const *argv);
/* no note for the next start (a restart refused while the dashboard stays) */
void uwp_note_clear(void);
/* the app closes (CoreApplication's Exit) */
void uwp_exit(void);
/* The memory the app may use (Windows.System.MemoryManager's
 * AppMemoryUsageLimit): 1 GB with Dev Home's App type, 5 GB with Game; 0
 * unknown. Once the app runs (uwp_app_started). */
unsigned long long uwp_mem_limit(void);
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

#ifdef __cplusplus
}
#endif

#endif
#endif
