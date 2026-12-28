/*
 * xbased front end — the dashboard's sounds (sound.h). Each a few hundred
 * ms of float stereo at 48 kHz: sine sweeps with a soft attack, an
 * exponential tail and a short echo, a filtered-noise whoosh for a launch.
 */
#include "native/app/ui/sound.h"

#include <SDL3/SDL.h>
#ifdef XBASED_UWP
#include "native/compat/uwp/uwp.h"
#endif
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define RATE 48000

static struct {
    SDL_AudioStream *st;
    float *buf[SND_COUNT];
    int len[SND_COUNT];     /* frames */
    bool on;
} S;

/* a tone: frequency f0 -> f1 over its length, amplitude a, decay d (1/s) */
static void tone(float *o, int n, float at, float f0, float f1, float a, float d)
{
    double ph = 0;
    const int start = (int)(at * RATE);
    for (int i = 0; start + i < n; i++) {
        const float t = (float)i / RATE, k = (float)i / (n - start);
        const float f = f0 + (f1 - f0) * k;
        ph += 2 * M_PI * f / RATE;
        const float env = fminf(1.0f, t * 400) * expf(-d * t);
        /* a sine with a little of its octave: glassy */
        const float s = (float)(sin(ph) + 0.25 * sin(2 * ph) + 0.08 * sin(3 * ph)) * a * env;
        o[(start + i) * 2] += s;
        o[(start + i) * 2 + 1] += s;
    }
}

static void echo(float *o, int n, float delay, float g)
{
    const int dl = (int)(delay * RATE);
    for (int i = dl; i < n; i++) {
        o[i * 2] += o[(i - dl) * 2 + 1] * g;    /* crossed: a little width */
        o[i * 2 + 1] += o[(i - dl) * 2] * g;
    }
}

static float *make(int which, int *frames)
{
    /* a launch's as long as its picture breaking (GO_OUT, dash.c): all of it
     * heard before the game starts; the way back's as long, the same backwards */
    static const float k_len[SND_COUNT] = {0.16f, 0.42f, 0.30f, 0.20f, 0.36f, 0.55f, 0.55f};
    const int n = (int)(k_len[which] * RATE);
    float *o = calloc((size_t)n * 2, sizeof(float));
    switch (which) {
    case SND_MOVE:
        tone(o, n, 0, 1800, 2400, 0.10f, 38);
        tone(o, n, 0, 900, 1200, 0.05f, 30);
        echo(o, n, 0.045f, 0.3f);
        break;
    case SND_SELECT:
        tone(o, n, 0, 880, 900, 0.14f, 14);
        tone(o, n, 0.07f, 1320, 1360, 0.13f, 12);
        tone(o, n, 0.14f, 1760, 1800, 0.10f, 10);
        echo(o, n, 0.08f, 0.35f);
        break;
    case SND_BACK:
        tone(o, n, 0, 1320, 700, 0.13f, 14);
        echo(o, n, 0.07f, 0.3f);
        break;
    case SND_TAB:
        tone(o, n, 0, 600, 1500, 0.10f, 22);
        echo(o, n, 0.05f, 0.3f);
        break;
    case SND_ERROR:
        tone(o, n, 0, 220, 200, 0.16f, 8);
        tone(o, n, 0.12f, 180, 170, 0.14f, 8);
        break;
    case SND_LAUNCH: {
        /* a rising whoosh: noise through a sweeping one-pole low-pass, and a
         * chord */
        uint32_t r = 12345;
        float lp = 0;
        for (int i = 0; i < n; i++) {
            const float k = (float)i / n;
            r = r * 1664525u + 1013904223u;
            const float noise = ((r >> 9) / 4194304.0f - 1);
            const float cut = 0.01f + 0.25f * k;
            lp += (noise - lp) * cut;
            const float env = sinf((float)M_PI * k) * 0.25f;
            o[i * 2] += lp * env;
            o[i * 2 + 1] += lp * env;
        }
        tone(o, n, 0.125f, 440, 880, 0.08f, 6);
        tone(o, n, 0.175f, 660, 1320, 0.07f, 6);
        echo(o, n, 0.055f, 0.35f);
        /* faded out over its last 30 ms: nothing cut off as the game starts */
        const int fade = (int)(0.03f * RATE);
        for (int i = n - fade; i < n; i++) {
            const float g = (float)(n - i) / fade;
            o[i * 2] *= g;
            o[i * 2 + 1] *= g;
        }
        break;
    }
    case SND_RETURN: {
        /* back from a game: the launch's sound backwards, as its picture
         * comes together again */
        int m = 0;
        float *l = make(SND_LAUNCH, &m);
        for (int i = 0; l && i < n && i < m; i++) {
            o[i * 2] = l[(m - 1 - i) * 2];
            o[i * 2 + 1] = l[(m - 1 - i) * 2 + 1];
        }
        free(l);
        break;
    }
    }
    *frames = n;
    return o;
}

#ifdef XBASED_UWP
static void open_device(void)
{
    const SDL_AudioSpec spec = {SDL_AUDIO_F32, 2, RATE};
#ifdef XBASED_UWP
    /* the Xbox: XAudio2 (SDL's device never opens there, uwp_audio.c) */
    SDL_AudioStream *st = uwp_audio_open(&spec, 0, NULL, NULL);
#else
    SDL_AudioStream *st = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
#endif
    if (!st) {
#else
void snd_init(void)
{
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        return;
    }
    const SDL_AudioSpec spec = {SDL_AUDIO_F32, 2, RATE};
    S.st = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (!S.st) {
#endif
        return;
    }
    for (int i = 0; i < SND_COUNT; i++) {
        S.buf[i] = make(i, &S.len[i]);
    }
#ifdef XBASED_UWP
#ifdef XBASED_UWP
    uwp_audio_pause(st, false);
#else
    SDL_ResumeAudioStreamDevice(st);
#endif
    SDL_SetAtomicPointer((void **)&S.st, st);     /* the sounds made first */
}


void snd_init(void)
{
#ifndef XBASED_UWP
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        return;
    }
#endif
    S.on = true;
    open_device();
#else
    SDL_ResumeAudioStreamDevice(S.st);
    S.on = true;
#endif
}

void snd_enable(bool on)
{
    S.on = on;
}

void snd_play(int which)
{
#ifdef XBASED_UWP
    SDL_AudioStream *st = (SDL_AudioStream *)SDL_GetAtomicPointer((void **)&S.st);
    if (!st || !S.on || which < 0 || which >= SND_COUNT) {
        return;
    }
    /* a new sound cuts what is still queued: navigation stays crisp */
    SDL_ClearAudioStream(st);
    SDL_PutAudioStreamData(st, S.buf[which], S.len[which] * 2 * (int)sizeof(float));
#else
    if (!S.st || !S.on || which < 0 || which >= SND_COUNT) {
        return;
    }
    /* a new sound cuts what is still queued: navigation stays crisp */
    SDL_ClearAudioStream(S.st);
    SDL_PutAudioStreamData(S.st, S.buf[which], S.len[which] * 2 * (int)sizeof(float));
#endif
}

void snd_finish(int max_ms)
{
#ifdef XBASED_UWP
    SDL_AudioStream *st = (SDL_AudioStream *)SDL_GetAtomicPointer((void **)&S.st);
#else
    SDL_AudioStream *st = S.st;
#endif
    if (!st || SDL_GetAudioStreamQueued(st) <= 0) {
        return;
    }
    const Uint64 end = SDL_GetTicks() + (Uint64)max_ms;
    while (SDL_GetAudioStreamQueued(st) > 0 && SDL_GetTicks() < end) {
        SDL_Delay(4);
    }
    SDL_Delay(20);      /* its last piece, in the device's buffer */
}

void snd_shutdown(void)
{
    if (S.st) {
#ifdef XBASED_UWP
        uwp_audio_close(S.st);
#else
        SDL_DestroyAudioStream(S.st);
#endif
    }
    for (int i = 0; i < SND_COUNT; i++) {
        free(S.buf[i]);
    }
    memset(&S, 0, sizeof(S));
}
