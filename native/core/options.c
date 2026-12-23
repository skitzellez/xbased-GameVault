/*
 * xbased native core — a run's options (options.h), from the app's front end
 * (native/app/win_main.c).
 */
#include "native/core/options.h"
#include "native/core/core.h"
#include "native/core/mods.h"
#include "native/core/xcheat.h"
#include "native/hle/hle_native.h"
#include "native/kernel/kernel.h"
#include "native/net/net.h"
#include "native/state/save.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void nc_audio_set_channels(int n);  /* dev/apu/out.c */
void nc_apu_set_hrtf(bool on);      /* dev/apu/apu.c */

/* The variables the options set for the parts that read them at boot (and
 * nc_options_apply's), as the process found them: each run's options start
 * from those, as a fresh process's would, not from the last run's. */
static const char *const k_env[] = {
    "NC_RAM_MB", "NC_ARC_REGION", "NC_PAD_MASK", "NC_VOICE", "NC_MU", "XBASED_HLE_UNCAP", "XBASED_HLE_FPSCAP",
};
#define NENV (sizeof(k_env) / sizeof(k_env[0]))
static bool g_env_kept;
static char *g_env[NENV];           /* (NULL: unset) */

static void env_as_found(void)
{
    if (!g_env_kept) {
        for (size_t i = 0; i < NENV; i++) {
            const char *e = getenv(k_env[i]);
            g_env[i] = e ? strdup(e) : NULL;
        }
        g_env_kept = true;
        return;
    }
    for (size_t i = 0; i < NENV; i++) {
        if (g_env[i]) {
            setenv(k_env[i], g_env[i], 1);
        } else {
            unsetenv(k_env[i]);
        }
    }
}

void nc_options_init(NcOptions *o)
{
    env_as_found();
    /* shaders built when first drawn, no prebuild: timed in-game from savestates
     * with the caches cleared (Fable, Burnout 3, Vice City, The Two Thrones),
     * built in place stuttered no more than asynchronously, and asynchronous
     * building skipped the draws waiting for theirs (5 to 88 in a minute:
     * objects missing or flickering for a frame); asynchronous shaders stay a
     * setting, off unless turned on (its warning says what they can break) */
    /* (1.1.2: the cached shaders built before the game by default, in both
     * precisions: a game's second run starts without its first one's builds) */
    *o = (NcOptions){ .shaders = NC_SHADERS_HYBRID, .prebuild = true, .video = -1, .av_pack = NC_AV_PACK_HDTV };
}

static const char *value(const char *arg, const char *name)
{
    const size_t n = strlen(name);
    return !strncmp(arg, name, n) ? arg + n : NULL;
}

bool nc_option(NcOptions *o, const char *arg)
{
    const char *v;
    if (nc_net_option(arg)) {
        /* net=, dns=, lanport=, lanbcast=, lanpeers=, kai= (native/net/net.h) */
    } else if (!strcmp(arg, "uncap")) {
        o->uncap = true;
    } else if (!strcmp(arg, "relaunch")) {
        nc_core_set_relaunch(true);
    } else if (!strcmp(arg, "dash")) {
        nc_core_set_dashboard(true);            /* no disc: the disc argument is "none" */
    } else if ((v = value(arg, "xcheat="))) {
        /* a cheat file and its options' states: <file>|<1s and 0s> */
        char path[1024];
        snprintf(path, sizeof(path), "%s", v);
        char *bar = strrchr(path, '|');
        if (bar) {
            *bar = 0;
        }
        nc_xcheat_set(path, bar ? bar + 1 : "");
    } else if ((v = value(arg, "ram="))) {
        /* 64 (retail) or 128 MiB (a debug kit's: core.c, for titles not marked for 64) */
        if (atoi(v) == 128) {
            setenv("NC_RAM_MB", "128", 1);
        } else {
            unsetenv("NC_RAM_MB");
        }
    } else if ((v = value(arg, "fpscap="))) {
        o->fps_cap = atoi(v) > 0 ? atoi(v) : 0;
    } else if ((v = value(arg, "xbe="))) {
        nc_core_set_xbe(v);                     /* another of the disc's programs (#632) */
    } else if ((v = value(arg, "loadstate="))) {
        nc_core_set_loadstate(v);
        nc_log("xbased-app", "savestate %s", v);
    } else if ((v = value(arg, "mods="))) {
        nc_mods_set_manifest(v);                /* read as the disc opens */
    } else if ((v = value(arg, "version="))) {
        nc_state_set_core_version(v);
    } else if ((v = value(arg, "aniso="))) {
        nc_hle_set_anisotropy(atoi(v));
        nc_log("xbased-app", "anisotropic filtering %sx", v);
    } else if ((v = value(arg, "scale="))) {
        nc_hle_set_render_scale(atoi(v));
        nc_log("xbased-app", "render scale %sx", v);
    } else if ((v = value(arg, "shaders="))) {
#ifndef XBASED_UWP
        o->shaders = !strcmp(v, "async") ? NC_SHADERS_ASYNC : !strcmp(v, "sync") ? NC_SHADERS_SYNC : NC_SHADERS_HYBRID;
#endif
        /* (the Xbox: hybrid whatever an older setting says, its one mode:
         * asynchronous builds skipped draws, sync ones stalled every frame) */
    } else if ((v = value(arg, "asyncpipe="))) {
#ifndef XBASED_UWP
        if (atoi(v) != 0) {
            o->shaders = NC_SHADERS_ASYNC;  /* (0: the mode as it is) */
        }
#endif
    } else if ((v = value(arg, "precision="))) {
        (void)v;                        /* (taken and left: the GPU has one form here) */
    } else if ((v = value(arg, "prebuild="))) {
        o->prebuild = atoi(v) != 0;
    } else if ((v = value(arg, "devtime="))) {
        nc_io_set_device_time(atoi(v) ? 2 : 0); /* console timing (native/kernel/io.c): 0 fast, 2 the drive's
                                                 * (1, a quarter of it, gone in 1.0.80: the drive's) */
    } else if ((v = value(arg, "hdde="))) {
        nc_io_set_e_size((unsigned)atoi(v));    /* E:'s size in GiB, 0 the console's (#777) */
    } else if ((v = value(arg, "arcregion="))) {
        setenv("NC_ARC_REGION", v, 1);          /* a Chihiro board's region, read at boot (arcade/baseboard.c) */
    } else if ((v = value(arg, "pads="))) {
        setenv("NC_PAD_MASK", v, 1);            /* read by the USB at boot (ohci.c) */
    } else if ((v = value(arg, "voice="))) {
        /* the Communicator in player 1's controller (dev/communicator.c), read at boot */
        if (atoi(v) != 0) {
            setenv("NC_VOICE", "1", 1);
        } else {
            unsetenv("NC_VOICE");
        }
    } else if ((v = value(arg, "mu="))) {
        /* a memory unit in player 1's controller (dev/xmu.c), read at boot */
        if (atoi(v) != 0) {
            setenv("NC_MU", "1", 1);
        } else {
            unsetenv("NC_MU");
        }
    } else if ((v = value(arg, "video="))) {
        o->video = (int64_t)strtoul(v, NULL, 16);
    } else if ((v = value(arg, "avpack="))) {
        o->av_pack = !strcmp(v, "standard") ? NC_AV_PACK_STANDARD
                     : !strcmp(v, "svideo") ? NC_AV_PACK_SVIDEO
                     : !strcmp(v, "scart")  ? NC_AV_PACK_SCART
                                            : NC_AV_PACK_HDTV;  /* vga too: a Chihiro's own only (kernel/ex.c av_pack) */
    } else if ((v = value(arg, "audio="))) {
        /* stereo, or 5.1: the console set to Dolby Digital and the games'
         * six channels out (dev/apu/out.c) */
        const bool surround = !strcmp(v, "5.1");
        nc_kernel_set_audio(surround);
        nc_audio_set_channels(surround ? 6 : 2);
        nc_log("xbased-app", "audio %s", surround ? "5.1 (Dolby Digital)" : "stereo");
    } else if ((v = value(arg, "hrtf="))) {
        nc_apu_set_hrtf(atoi(v) != 0);          /* the 3D voices' HRTF filters (on by default) */
        nc_log("xbased-app", "HRTF filtering %s", atoi(v) ? "on" : "off");
    } else if ((v = value(arg, "pal60="))) {
        nc_kernel_set_pal60(atoi(v) != 0);      /* PAL titles at 60 Hz (default) or 50 */
    } else if ((v = value(arg, "lang="))) {
        nc_kernel_set_language(atoi(v));
        nc_log("xbased-app", "console language %s", v);
    } else if ((v = value(arg, "langfixed="))) {
        nc_kernel_set_language_fixed(atoi(v) != 0);     /* the game's own: kept on any disc */
    } else if ((v = value(arg, "clock="))) {
        nc_kernel_set_clock(strtoll(v, NULL, 10));  /* none: the computer's time */
    } else if ((v = value(arg, "tz="))) {
        nc_kernel_set_time_zone(atoi(v));           /* none: the computer's zone */
    } else {
        return false;
    }
    return true;
}

void nc_options_apply(const NcOptions *o)
{
    /* The console's video settings: what the title may show (widescreen,
     * 480p/720p/1080i) and the cable it finds (HD modes need component). */
    nc_kernel_set_video(o->video, o->av_pack);
    if (o->video >= 0) {
        nc_log("xbased-app", "video flags %08llx, AV pack %d", (unsigned long long)o->video, o->av_pack);
    }
    if (o->uncap) {
        setenv("XBASED_HLE_UNCAP", "1", 1);
    } else {
        unsetenv("XBASED_HLE_UNCAP");
    }
    if (o->uncap && o->fps_cap > 0) {
        char n[16];
        snprintf(n, sizeof(n), "%d", o->fps_cap);
        setenv("XBASED_HLE_FPSCAP", n, 1);
        nc_log("xbased-app", "frame rate uncapped, at most %d fps", o->fps_cap);
    } else {
        unsetenv("XBASED_HLE_FPSCAP");
    }
    nc_hle_set_pipeline_options(o->shaders == NC_SHADERS_ASYNC, o->prebuild, o->shaders == NC_SHADERS_HYBRID);
    nc_log("xbased-app", "shaders: new ones %s, cached ones built before the game %s",
           o->shaders == NC_SHADERS_ASYNC ? "built asynchronously (their draws skipped meanwhile)" :
           o->shaders == NC_SHADERS_SYNC ? "waited for" : "drawn by the interpreters while they build",
           o->prebuild ? "on" : "off");
}
