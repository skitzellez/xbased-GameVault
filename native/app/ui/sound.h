/*
 * xbased front end — the dashboard's sounds (sound.c): sci-fi blips and
 * chimes synthesized at start, no files.
 */
#ifndef NATIVE_APP_UI_SOUND_H
#define NATIVE_APP_UI_SOUND_H

#include <stdbool.h>

enum { SND_MOVE, SND_SELECT, SND_BACK, SND_TAB, SND_ERROR, SND_LAUNCH, SND_RETURN, SND_COUNT };

void snd_init(void);
void snd_enable(bool on);
void snd_play(int which);
/* Waits, up to max_ms, for the sound playing to end (a launch's, all of
 * it heard before the game starts). */
void snd_finish(int max_ms);
void snd_shutdown(void);

#endif
