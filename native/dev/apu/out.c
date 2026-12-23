/*
 * xbased native core — the APU's output: 48 kHz 16-bit stereo or 5.1 on an
 * SDL3 audio stream.
 *
 * The frame thread pushes each EP frame (256 samples) into a ring; the
 * stream's callback drains it. One producer and one consumer, so the ring is
 * two counters: the producer publishes its writes with the head (release),
 * the callback its reads with the tail. With no output device, a thread
 * drains the ring at the device's rate instead (the sound goes nowhere, the
 * APU keeps its timing).
 */
#include "native/dev/apu/apu_int.h"

#include <SDL3/SDL.h>
#ifdef XBASED_UWP
#include "native/compat/uwp/uwp.h"
#endif

#define OUT_RATE 48000
/* The channels out: 2, or 6 for 5.1 (nc_audio_set_channels: FL FR C LFE BL BR,
 * SDL's order and the Xbox's mixbins'); a sample frame: 16 bits each. */
int g_apu_out_channels = 2;
int16_t g_apu_frame6[256][6];
#define OUT_FRAME_BYTES (2 * g_apu_out_channels)

/* The channels out (2 or 6), before the APU starts (the run's audio=
 * option; back to 2 at the run's end): SDL mixes six down to the device's
 * speakers when it has fewer. */
void nc_audio_set_channels(int n)
{
    g_apu_out_channels = n == 6 ? 6 : 2;
}

/* SDL's audio, started once for the process (kept: the output stream
 * lives as long). A start that failed is tried again by the next run. */
#ifndef XBASED_UWP
static bool g_audio_up;

static bool audio_up(void)
{
    if (!g_audio_up) {
        g_audio_up = SDL_InitSubSystem(SDL_INIT_AUDIO);
    }
    return g_audio_up;
}
#endif

/* 5.1 on a device of one or two speakers (headphones, a TV): the APU's own
 * stereo, the six folded as the console's analog out folds them (gp_ep.c,
 * vp.c), the title still mixing for 5.1. SDL's downmix keeps any sum from
 * clipping, the front pair at 0.29: Shenmue II's intro 7 to 10 dB under
 * the stereo setting's (#550). Decided as the APU starts: a 5.1 device
 * plugged in later plays the folded pair. */
void apu_out_fit_channels(void)
{
#ifndef XBASED_UWP
    if (g_apu_out_channels != 6 || !audio_up()) {
        return;
    }
    SDL_AudioSpec dev = {0};
    if (SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &dev, NULL) &&
        dev.channels > 0 && dev.channels <= 2) {
        g_apu_out_channels = 2;
        nc_log("xbased-apu", "5.1: the device has %d channel%s, the six folded to stereo here",
               dev.channels, dev.channels == 1 ? "" : "s");
    }
#endif
}

static struct {
    uint8_t *buf;
    uint32_t cap;
    uint64_t head, tail;     /* bytes written, bytes read */
    int samples;             /* the callback's size, in frames */
    pthread_cond_t *wake;
    pthread_mutex_t mu;      /* the stream's pause, app_paused */
    bool app_paused;
    uint32_t callbacks, short_callbacks;
    uint32_t asked_max;      /* the most bytes one callback asked for */
    uint32_t fed_callbacks;  /* callbacks since the first frame came, to 64 (fill) */
    /* the run's ring there for fill (apu_out_open to apu_out_stop), and the
     * fills under way: the stream outlives the run */
    bool live;
    int inside;
    /* no device: the drain thread, the run's (joined at its stop) */
    pthread_t drain;
    bool drain_on, drain_stop;
    /* the stream's shape as opened (the process's, with the stream) */
    int open_channels, open_samples;
} g_out = { .mu = PTHREAD_MUTEX_INITIALIZER };

int apu_out_queued(void)
{
    return (int)(apu_ld_acq(&g_out.head) - apu_ld_acq(&g_out.tail));
}

void apu_out_push(const void *frame, int bytes)
{
    const uint64_t head = g_out.head;
    assert(head + (uint64_t)bytes - apu_ld_acq(&g_out.tail) <= g_out.cap);
    const uint32_t at = (uint32_t)(head % g_out.cap);
    const uint32_t first = MIN((uint32_t)bytes, g_out.cap - at);
    memcpy(g_out.buf + at, frame, first);
    memcpy(g_out.buf, (const uint8_t *)frame + first, (uint32_t)bytes - first);
    apu_st_rel(&g_out.head, head + (uint64_t)bytes);
}

static int pop(uint8_t *out, int bytes)
{
    const uint64_t tail = g_out.tail;
    const int n = (int)MIN((uint64_t)bytes, apu_ld_acq(&g_out.head) - tail);
    const uint32_t at = (uint32_t)(tail % g_out.cap);
    const uint32_t first = MIN((uint32_t)n, g_out.cap - at);
    memcpy(out, g_out.buf + at, first);
    memcpy(out + first, g_out.buf, (uint32_t)n - first);
    apu_st_rel(&g_out.tail, tail + (uint64_t)n);
    return n;
}

int apu_out_asked_max(void)
{
    return (int)apu_ld(&g_out.asked_max);
}

void apu_out_stats(uint32_t *callbacks, uint32_t *short_callbacks)
{
    *callbacks = apu_xchg(&g_out.callbacks, 0);
    *short_callbacks = apu_xchg(&g_out.short_callbacks, 0);
}

/* One callback's worth: what the ring has, the rest silence (a short
 * callback). Its size is the device's, whatever was asked at the open:
 * PulseAudio and PipeWire can take larger periods than 512 frames, so the
 * frame thread keeps its watermarks from the largest callback seen
 * (apu_out_asked_max). It never waits: the callback runs on the device's
 * real-time thread, and the frame thread keeps two to four callbacks queued
 * (apu.c's watermarks). Paused (nc_pause_set), silence, the ring kept: the frame
 * thread stops at its high watermark. */
static void fill(uint8_t *stream, int bytes)
{
    /* between runs (apu_out_stop to the next open), silence, nothing of a
     * run's touched: apu_out_stop clears live, then waits for no fill
     * inside (each side's store before its load, sequentially consistent) */
    __atomic_add_fetch(&g_out.inside, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&g_out.live, __ATOMIC_SEQ_CST) || nc_paused()) {
        memset(stream, 0, (size_t)bytes);
        __atomic_sub_fetch(&g_out.inside, 1, __ATOMIC_RELEASE);
        return;
    }
    /* the device's own first fills (SDL asks for its whole buffer as it
     * starts) left out of asked_max: its periods are what the ring is for */
    if (g_out.fed_callbacks < 64) {
        g_out.fed_callbacks += apu_ld_acq(&g_out.head) != 0;
    } else if ((uint32_t)bytes > apu_ld(&g_out.asked_max)) {
        apu_st(&g_out.asked_max, (uint32_t)bytes);
    }
    const int n = pop(stream, bytes);
    apu_inc(&g_out.callbacks);
    if (n < bytes) {
        apu_inc(&g_out.short_callbacks);
        memset(stream + n, 0, (size_t)(bytes - n));
    }
    pthread_cond_broadcast(g_out.wake);
    __atomic_sub_fetch(&g_out.inside, 1, __ATOMIC_RELEASE);
}

/* SDL follows the default device itself (a headset plugged in, the default
 * changed in Windows' settings): one stream, kept for the process (each
 * run's open takes it over; a run of another shape opens a new one). Its
 * callback asks for what the device will play next; the ring gives it,
 * padded with silence. The volume is the front end's, kept too. */
static SDL_AudioStream *g_sdl;
static float g_volume = 1.0f;
/* Game Vault's remote play (native/app/gvrp/gv_remote.c): the sound as it goes out, to the phone too */
void (*apu_out_tap)(const void *pcm, int bytes, int channels);

static void SDLCALL on_sdl(void *user, SDL_AudioStream *s, int additional, int total)
{
    static uint8_t buf[16384];      /* (scratch: the stream's one callback at a time) */
    /* the stream's frames, which a run's channels match only while it's live */
    const int frame_bytes = 2 * __atomic_load_n(&g_out.open_channels, __ATOMIC_RELAXED);
    while (additional > 0) {
        int n = MIN(additional, (int)sizeof(buf));
        n -= n % frame_bytes;
        if (n <= 0) {
            break;
        }
        fill(buf, n);
        SDL_PutAudioStreamData(s, buf, n);
        void (*tap)(const void *, int, int) = apu_out_tap;
        if (tap) {
            tap(buf, n, g_apu_out_channels);
        }
        additional -= n;
    }
}

#ifdef XBASED_UWP
static void stream_pause(bool on)
{
#ifdef XBASED_UWP
    uwp_audio_pause(g_sdl, on);
#else
    if (on) {
        SDL_PauseAudioStreamDevice(g_sdl);
    } else {
        SDL_ResumeAudioStreamDevice(g_sdl);
    }
#endif
}

#endif
/* No device at all: the ring drained at the device's rate, without sound. */
static void *drain_thread(void *arg)
{
    static uint8_t buf[16384];      /* (scratch: one drain thread at a time) */
    const int len = MIN(g_out.samples * OUT_FRAME_BYTES, (int)sizeof(buf));
    const int64_t period_ns = (int64_t)(len / OUT_FRAME_BYTES) * 1000000000LL / OUT_RATE;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int64_t next = (int64_t)t0.tv_sec * 1000000000LL + t0.tv_nsec;
    while (!__atomic_load_n(&g_out.drain_stop, __ATOMIC_ACQUIRE)) {
        next += period_ns;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        const int64_t left = next - ((int64_t)now.tv_sec * 1000000000LL + now.tv_nsec);
        if (left > 0) {
            usleep((unsigned long long)(left / 1000));
        }
        fill(buf, len);
    }
    return NULL;
}

static void stream_close(void)
{
#ifdef XBASED_UWP
    uwp_audio_close(g_sdl);
#else
    SDL_DestroyAudioStream(g_sdl);
#endif
    g_sdl = NULL;
}

int apu_out_open(int capacity_bytes, int samples, pthread_cond_t *wake)
{
    g_out.buf = calloc(1, (size_t)capacity_bytes);
    g_out.cap = (uint32_t)capacity_bytes;
    g_out.samples = samples;
    g_out.wake = wake;

    pthread_mutex_lock(&g_out.mu);
    if (g_sdl && (g_out.open_channels != g_apu_out_channels || g_out.open_samples != samples)) {
        /* an earlier run's stream of another shape: a new one, as this run
         * opened it in a process of its own */
        stream_close();
    }
    if (!g_sdl) {
        char frames[16];
        snprintf(frames, sizeof(frames), "%d", samples);
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, frames);
        const SDL_AudioSpec spec = {SDL_AUDIO_S16LE, g_apu_out_channels, OUT_RATE};
        __atomic_store_n(&g_out.open_channels, g_apu_out_channels, __ATOMIC_RELAXED);
        g_out.open_samples = samples;
#ifdef XBASED_UWP
        /* the Xbox: XAudio2 (SDL's device never opens there, uwp_audio.c) */
        g_sdl = uwp_audio_open(&spec, samples, on_sdl, NULL);
#else
        if (audio_up()) {
            g_sdl = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, on_sdl, NULL);
        }
#endif
    }
    pthread_mutex_unlock(&g_out.mu);
    __atomic_store_n(&g_out.live, true, __ATOMIC_SEQ_CST);
    if (!g_sdl) {
        nc_log("xbased-apu", "no output stream (SDL: %s); draining without sound", SDL_GetError());
        g_out.drain_stop = false;
        apu_thread_start(&g_out.drain, "apu.drain", drain_thread, NULL, true);
        g_out.drain_on = true;
    } else {
        pthread_mutex_lock(&g_out.mu);
        if (!g_out.app_paused) {
#ifdef XBASED_UWP
            stream_pause(false);
        }
        SDL_SetAudioStreamGain(g_sdl, g_volume);
        pthread_mutex_unlock(&g_out.mu);
#ifdef XBASED_UWP
        nc_log("xbased-apu", "output stream: XAudio2, %d frames a buffer, %d channels", samples, g_apu_out_channels);
#else
        /* what the device gives: PipeWire runs every client at the graph's
         * quantum, smaller than asked when another client or the system's
         * settings want it (128 frames, 2.7 ms, on one Linux machine) */
        const SDL_AudioDeviceID dev = SDL_GetAudioStreamDevice(g_sdl);
        SDL_AudioSpec got = {0};
        int got_frames = 0;
        SDL_GetAudioDeviceFormat(dev, &got, &got_frames);
        nc_log("xbased-apu", "output stream: %s (%s), %d frames a callback asked, %d channels; "
                            "the device: %d frames a period, %d channels, %d Hz",
               SDL_GetAudioDeviceName(dev), SDL_GetCurrentAudioDriver(), samples, g_apu_out_channels, got_frames,
               got.channels, got.freq);
#endif
#else
            SDL_ResumeAudioStreamDevice(g_sdl);
        }
        SDL_SetAudioStreamGain(g_sdl, g_volume);
        pthread_mutex_unlock(&g_out.mu);
        /* what the device gives: PipeWire runs every client at the graph's
         * quantum, smaller than asked when another client or the system's
         * settings want it (128 frames, 2.7 ms, on one Linux machine) */
        const SDL_AudioDeviceID dev = SDL_GetAudioStreamDevice(g_sdl);
        SDL_AudioSpec got = {0};
        int got_frames = 0;
        SDL_GetAudioDeviceFormat(dev, &got, &got_frames);
        nc_log("xbased-apu", "output stream: %s (%s), %d frames a callback asked, %d channels; "
                            "the device: %d frames a period, %d channels, %d Hz",
               SDL_GetAudioDeviceName(dev), SDL_GetCurrentAudioDriver(), samples, g_apu_out_channels, got_frames,
               got.channels, got.freq);
#endif
    }
    return samples * OUT_FRAME_BYTES;
}

/* The run's end, phase 1 (apu.c nc_dev_apu_stop, the frame thread joined):
 * no fill touches the run's ring from here on, the drain thread joined, and
 * the stream (the process's) paused with what it queued dropped, so the
 * next run doesn't start on this one's last frames. */
void apu_out_stop(void)
{
    __atomic_store_n(&g_out.live, false, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&g_out.inside, __ATOMIC_SEQ_CST)) {
        usleep(100);
    }
    if (g_out.drain_on) {
        __atomic_store_n(&g_out.drain_stop, true, __ATOMIC_RELEASE);
        pthread_join(g_out.drain, NULL);
        g_out.drain_on = false;
    }
    pthread_mutex_lock(&g_out.mu);
    if (g_sdl) {
#ifdef XBASED_UWP
        stream_pause(true);
#else
        SDL_PauseAudioStreamDevice(g_sdl);
#endif
        SDL_ClearAudioStream(g_sdl);
    }
    pthread_mutex_unlock(&g_out.mu);
}

/* Phase 2 (nc_dev_apu_end): the ring freed, its counts and the channels
 * back to a new process's. The stream, its volume and the front end's pause
 * stay for the process. */
void apu_out_end(void)
{
    free(g_out.buf);
    g_out.buf = NULL;
    g_out.cap = 0;
    g_out.head = g_out.tail = 0;
    g_out.samples = 0;
    g_out.wake = NULL;
    g_out.callbacks = g_out.short_callbacks = 0;
    g_out.asked_max = 0;
    g_out.fed_callbacks = 0;
    g_out.drain_stop = false;
    g_apu_out_channels = 2;
    memset(g_apu_frame6, 0, sizeof(g_apu_frame6));
}

/* The output's gain (0-2, the front end's volume: over 1 boosts a quiet
 * game, #673), before or after it opens. */
void nc_audio_set_volume(float v)
{
    pthread_mutex_lock(&g_out.mu);
    g_volume = v < 0 ? 0 : v > 2 ? 2 : v;
    if (g_sdl) {
        SDL_SetAudioStreamGain(g_sdl, g_volume);
    }
    pthread_mutex_unlock(&g_out.mu);
}

/* The emulation paused (the window minimized, the front end's pause): the
 * device stops pulling silence meanwhile, and starts again on resuming. */
void nc_audio_set_paused(bool on)
{
    pthread_mutex_lock(&g_out.mu);
    g_out.app_paused = on;
    if (g_sdl) {
#ifdef XBASED_UWP
        stream_pause(on);
#else
        if (on) {
            SDL_PauseAudioStreamDevice(g_sdl);
        } else {
            SDL_ResumeAudioStreamDevice(g_sdl);
        }
#endif
    }
    pthread_mutex_unlock(&g_out.mu);
}
