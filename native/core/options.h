/*
 * xbased native core — a run's options, the arguments the front end passes on
 * (native/app/win_main.c):
 *
 *   uncap            every frame presented at once, without waiting for
 *                    vblank (the HLE GPU's XBASED_HLE_UNCAP)
 *   fpscap=N         uncapped, at most N frames a second (60, 120: the
 *                    HLE GPU's XBASED_HLE_FPSCAP; 0 or absent, no limit)
 *   xcheat=FILE|ON  a cheat file (.etm, .xbtf: core/xcheat.h) run before the
 *                    title, its options on as the 1s and 0s say
 *   relaunch         a title's reboot into another of its XBEs
 *   loadstate=FILE   boot into a savestate (native/state)
 *   mods=FILE        the run's mods and cheats (native/core/mods.h)
 *   version=NAME     the core's version, recorded in savestates
 *   scale=N          the render scale
 *   shaders=hybrid|async|sync   new shaders (NcShaderMode): drawn by the
 *                    interpreters while they build (the default), their draws
 *                    skipped meanwhile, or waited for
 *   asyncpipe=0|1    the older switch: 1 is shaders=async
 *   prebuild=0|1     the cached shaders built before the game (on)
 *   arcregion=jp|us|export   a Chihiro board's region (#750; jp the default)
 *   pads=MASK        the players with a controller plugged in (hex, bit n
 *                    player n + 1; default player 1)
 *   voice=0|1        the Xbox Communicator in player 1's controller, the
 *                    system's microphone and speakers (#254)
 *   mu=0|1           a memory unit in player 1's controller, its files the
 *                    data folder's mu (#533)
 *   video=FLAGS      the console's video settings (XC_VIDEO_FLAGS, hex)
 *   avpack=hdtv|standard|svideo|scart   its AV cable
 *   hrtf=0|1         the 3D voices' HRTF filters (1, the default)
 *   pal60=0|1        PAL titles at 60 Hz (1, the default: PAL-60 on) or 50
 *   lang=N           its language (XC_LANGUAGE: 1 English ... 9 Portuguese)
 *   langfixed=1      that language kept on a disc that seems to lack it
 *   clock=MS         its clock's distance from the computer's time
 *   tz=MINUTES       its time zone, east of UTC
 *   net=off|nat|lan|kai  its network (native/net/net.h); with it dns=,
 *                    lanport=, lanbcast=, lanpeers=, kai=
 *
 * The front end's own (the picture's shape and filters, the input, the
 * Vulkan driver) stay with it.
 */
#ifndef NATIVE_CORE_OPTIONS_H
#define NATIVE_CORE_OPTIONS_H

#include <stdbool.h>
#include <stdint.h>

/* How a draw whose shaders are new is drawn (shaders=): by the interpreter
 * shaders while its own are built (hle/vk/draw.c, where the device links
 * pipeline libraries; else as NC_SHADERS_SYNC), skipped until they are, or
 * after waiting for them */
typedef enum { NC_SHADERS_HYBRID, NC_SHADERS_ASYNC, NC_SHADERS_SYNC } NcShaderMode;

typedef struct NcOptions {
    bool uncap, prebuild;
    int shaders;                        /* NcShaderMode */
    int fps_cap;                /* uncapped: frames a second at most (0: none) */
    int64_t video;              /* -1: the core's default */
    int av_pack;                /* NC_AV_PACK_* */
} NcOptions;

/* The app's defaults, at the start of each run's options: the environment
 * the options set (ram=, arcregion=, pads=, voice=, mu=, uncap) back as the
 * process started with it. */
void nc_options_init(NcOptions *o);
/* One argument: true if it is one of the core's (applied now, or kept for
 * nc_options_apply). */
bool nc_option(NcOptions *o, const char *arg);
/* After the arguments, before boot: what needs them all (the video
 * settings, the frame pacing, the shader options). */
void nc_options_apply(const NcOptions *o);

#endif
