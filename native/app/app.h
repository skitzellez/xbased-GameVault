/*
 * xbased native core, app front end (libxbasedcore.so): SDL3 window and input,
 * the core on its own thread, and the HLE GPU's frames presented (through
 * its Vulkan swapchain).
 * Independent of xemu: it talks to native/core and the HLE GPU's display only.
 */
#ifndef NATIVE_APP_APP_H
#define NATIVE_APP_APP_H

#include "native/core/nc.h"

#include <pthread.h>

typedef struct HleWindow HleWindow;

/* present.c — on the window's thread. */
bool nc_present_init(void);
/* A game's run starting: the picture's settings back to their defaults
 * (each run sets its own), no frame of it shown yet, its counts afresh */
void nc_present_run_reset(void);
/* The window's rows, in pixels, left black over what is drawn in it (win_main.c win_size) */
int nc_win_top(void);
/* A game's run over: the overlay's changes no longer held for its next frame
 * (none comes: the way back to the dashboard stood still 50 ms) */
void nc_present_run_end(void);
/* Once per display refresh: the newest frame (or the last one) letterboxed
 * into win, waiting for the panel; false when nothing could be presented
 * (the HLE GPU not up yet, no window). */
bool nc_present_frame(HleWindow *win);
/* The presenter set up for win and its swapchain made on a thread of its
 * own, ahead of the first frame, which waits for it (the driver took 190
 * ms for the swapchain, #831); _wait: done (the process ending) */
void nc_present_prepare_start(HleWindow *win);
void nc_present_prepare_wait(void);
/* The picture's shape on screen: the frame's own (auto: 4:3 for 640x480),
 * 4:3, 16:9 (a widescreen title's anamorphic 640x480), or the whole window. */
enum { NC_ASPECT_AUTO, NC_ASPECT_4_3, NC_ASPECT_16_9, NC_ASPECT_STRETCH };
void nc_present_set_aspect(int mode);
/* The console is set to widescreen: auto shows a 4:3-sized frame as 16:9
 * (a widescreen title renders anamorphic into it). */
void nc_present_set_widescreen(bool on);
void nc_present_set_widescreen_patch(bool on);
/* Overscan as a TV's: pct percent of the frame hidden past the screen's
 * edges (a CRT hid some 5-10%: 90% was the classic action-safe area), the
 * frame grown about its middle to do it; pct < 0 underscan, the frame
 * shrunk to leave that much border. Any shape (4:3, 16:9, ...). */
void nc_present_set_overscan(int pct);
/* The frame's borders cut off, console pixels off its left, right, top and
 * bottom edges (of 640x480; 0 none, each side on its own, #756): a game's
 * black edges hidden, the rest filling the frame's place. */
void nc_present_set_crop(int l, int r, int t, int b);
/* FXAA over each frame before it's scaled to the window. */
void nc_present_set_fxaa(bool on);
/* the 2D smoothing of the picture at a render scale (#582, #657) */
/* The frame rate's counter (osd.c, #690 #699), the window's thread's: its
 * level (0 off; 1 the number in the window's corner, the presenter's; 2 the
 * frame times too; 3 their graph; 4 everything, the lows and the CPU's,
 * GPU's and memory's use); the vCPU's thread (its use, at 4); each loop's
 * look at the frames presented (present.c); the number (0: none yet); and
 * the panel under it (2 to 4), drawn into the overlay (between ui_begin and
 * ui_overlay_submit). */
void nc_osd_set_level(int level);
int nc_osd_level(void);
void nc_osd_set_vcpu(pthread_t t);
void nc_osd_tick(uint64_t presented);
float nc_osd_fps(void);
bool nc_osd_panel(void);
void nc_osd_draw(void);
/* A frame smaller than its place in the window: scaled up bilinearly, or by
 * AMD FidelityFX Super Resolution 1 (a larger one is always averaged down). */
enum { NC_UPSCALE_BILINEAR, NC_UPSCALE_FSR, NC_UPSCALE_NEAREST, NC_UPSCALE_INTEGER };    /* swapchain.h HLE_UPSCALE_*'s */
void nc_present_set_upscale(int mode);
/* An "upscale=" value: "fsr", and "sgsr" (an older setting FSR replaced) as
 * FSR; anything else bilinear. */
int nc_upscale_from_name(const char *v);
/* Downsampling: the frame, drawn at the render scale, averaged to the
 * console's resolution times k (1, 2 or 4; 0 off) before it's scaled to the
 * window (#427). */
void nc_present_set_down(int k);
/* Frames the title presented per second over the last half second, their
 * average interval, and the last one's (ms). */
void nc_present_stats(float *fps, float *avg_ms, float *last_ms);
/* A title frame has been on screen (any thread). */
bool nc_present_shown(void);

/* vsync.c — the panel's vsyncs to the emulated display's vblank clock (hwnd:
 * the window, on Windows: the display it is on). */
void nc_vsync_start(void *hwnd);
#if defined(_WIN32) && !defined(XBASED_UWP)
/* The window may be on another display, or the display in another mode */
void nc_vsync_look(void);
#endif
#ifdef XBASED_UWP
/* A frame presented then (the Xbox: how long after its vblank, for the lead) */
void nc_vsync_presented(uint64_t ns);
#endif

#endif
