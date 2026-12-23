/*
 * xbased HLE GPU — the window's presenter (vk/swapchain.c): the front frame
 * drawn into the window through a Vulkan swapchain.
 */
#ifndef HW_XBOX_HLE_VK_SWAPCHAIN_H
#define HW_XBOX_HLE_VK_SWAPCHAIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct HleWindow HleWindow;

/* A frame smaller than its place in the window: scaled up bilinearly, or by
 * AMD FidelityFX Super Resolution 1 (a larger one is always averaged down). */
enum { HLE_UPSCALE_BILINEAR, HLE_UPSCALE_FSR, HLE_UPSCALE_NEAREST, HLE_UPSCALE_INTEGER };

/* This refresh would put up what win already shows (the same front frame,
 * gamma ramp, window and swapchain, and key: the caller's placement and
 * filters, as at the last present that went through): the caller may skip
 * it, the panel keeping the image. A 30 fps title on a 120 Hz panel drew,
 * submitted and presented each frame four times. */
bool hle_present_unchanged(HleWindow *win, uint64_t key);

/* The game's frame on the display is not the one last presented (a new
 * one, or none now). */
bool hle_present_front_new(void);

/* Each refresh wants its own picture: a shader preset to take up, or the
 * tube's subframes. */
bool hle_present_each_refresh(void);
/* When the subframes start again without a new frame (CLOCK_MONOTONIC ns),
 * for the loop to look then: 0 while none wait for it. */
int64_t hle_present_subframes_at(void);

/* Each display refresh, on the window's thread, these three in order.
 * begin: an image of win's swapchain (made or remade as the window comes,
 * goes or changes size), waiting for one: the panel's pace. *w, *h: the
 * window's size. false: nothing to draw into (the HLE GPU not up yet, no
 * window): skip this refresh, no frame or end. */
/* What hle_present_begin does before the frame (the presenter set up, the
 * window's surface and swapchain made), ahead of the first one: on a thread
 * of its own while the caller makes that frame (#831: the driver took 190 ms
 * for the swapchain). Nothing else presents meanwhile. */
bool hle_present_prepare(HleWindow *win);
/* Its shaders compiled ahead, beside the device's making (any thread, once) */
void hle_present_warm(void);
bool hle_present_begin(HleWindow *win, uint32_t *w, uint32_t *h);
/* frame: the front frame, held until a newer one is taken; its size, false
 * when there is none yet. */
bool hle_present_frame(uint32_t *w, uint32_t *h);
/* end: the frame drawn into the window's middle (sx, sy: its half size in
 * clip space, 1 the whole window), the rest black, through the display's
 * gamma ramp, and presented. fxaa: FXAA over each new frame first; average:
 * false samples a frame larger than its place bilinearly too (comparisons);
 * down: a frame at a render scale above it averaged to the console's
 * resolution times it first (1, 2, 4; 0 none). key: what
 * hle_present_unchanged compares next. */
void hle_present_end(float sx, float sy, bool fxaa, int upscale, bool average, int down, uint64_t key);
/* Whether the presents go by the display's vsyncs (a fixed rate the vblank is
 * locked to), not as the frames come: what hle_present_end waits for. */
void hle_present_by_vsync(bool on);
/* Whether the 2D draws smooth (#582, shader/ff.h HLE_TEX_SMOOTH2D): always,
 * where the picture is scaled up bilinearly or by FSR, as of the last
 * present (no setting: it costs next to nothing). */
bool hle_present_smooth2d(void);

/* A picture of the next refresh that goes through, as the window shows it,
 * written to path (a BMP) on the window's thread. */
void hle_present_shot(const char *path);
/* The same, of the game's picture only: the black bars around it (a 4:3
 * game in a 16:9 window) left out (the player's screenshots, #468). */
void hle_present_shot_game(const char *path);
/* How the picture asked for path ended, once: 1 written, -1 not (why: the
 * reason, in the log too), 0 not yet (or another path's). */
int hle_present_shot_end(const char *path, char *why, size_t n);
/* The CRT filter on the window's picture: 0 none, 1 soft scanlines, 2 a
 * TV, 3 an arcade monitor (any thread; the next refresh). */
void hle_present_set_crt(int kind);
/* Its look (#805): scanlines and the mask's strength (0-1), the tube's
 * curvature (0-0.1) and its darker corners (0-1). */
void hle_present_set_crt_look(const float look[4]);
/* RetroArch slang presets (.slangp paths, NULL or "" none) on the window's
 * picture (vk/slang.h): sig the video signal's (a composite, S-Video or RF
 * look, at the console's lines), crt the tube's, which scales the picture
 * into its place itself (FXAA, FSR, downsampling and the built-in CRT
 * filter then aren't used). Any thread: built on a thread of their own,
 * the picture as before until they're ready. */
void hle_present_set_presets(const char *sig, const char *crt);
/* Their parameters set apart from the presets' own values (#805):
 * "name=value;..." each (NULL or "" none), at the next refresh, the
 * parameters left out back at the presets' own. */
void hle_present_set_preset_params(const char *sig, const char *crt);
/* The presets' state: 1 every one asked for running, 0 still being built
 * (or none asked for), -1 one couldn't be (why: its reason; the picture
 * without it). seq: bumped at each new outcome, for whoever tells it. */
int hle_present_presets_state(char *why, size_t n, uint32_t *seq);
/* The display's refreshes a frame of the console's (2-4: the CRT beam
 * simulator's subframes, each refresh presented, the first one with each
 * new frame; 1 none, the default). */
void hle_present_set_subframes(uint32_t n);
/* Black frame insertion (#697): of each frame's subframes, the last n black
 * (fewer than the subframes; 0 none). */
void hle_present_set_bfi(uint32_t n);
/* V-Sync: 1 on (the default), 0 off (tearing), 2 adaptive (#554: on, a
 * picture that missed its refresh shown at once, torn; on while the beam
 * simulator runs): applied at the next frame */
void hle_present_set_vsync(int mode);
/* The frame rate shown in the window's corner, 0 none (any thread). */
void hle_present_set_osd(float fps);
/* The picture's calibration (#692, hw/xbox/hle/calib.h): RGB range,
 * brightness, contrast, saturation and gamma after the game's own ramp;
 * NULL or all 0 the picture as the game makes it (any thread; the next
 * present). */
struct HleCalib;
void hle_present_set_calib(const struct HleCalib *c);
/* Fast forward on (#404): a >> in the picture's top right corner. */
void hle_present_set_ff(bool on);
/* The picture's pass cut to its middle cx by cy (clip space half sizes, 1:
 * the whole window): the frame grown past its place shows no more of it. */
void hle_present_set_clip(float cx, float cy);
/* ... and how much overscan and the crop grow it, each axis (integer scaling
 * sizes the part in sight) */
void hle_present_set_growth(float kx, float ky);
/* ... and how far it moves over for a crop more on one side than the other:
 * dx (dy) of its half width (height) to the left (up), its place staying
 * where it is */
void hle_present_set_shift(float dx, float dy);
/* Where the last refresh put the whole frame: x0, y0, x1, y1 in clip space
 * (-1 the window's left and top edges, 1 its right and bottom), the parts
 * overscan or the crop hide past its place included. The window's thread. */
void hle_present_frame_rect(float r[4]);
/* The half of it in sight each way (overscan and the crop hide the rest) */
void hle_present_frame_clip(float *x, float *y);

/* The overlay: the front end's interface composited over the picture by the
 * presenter itself (the in-game menu, the transitions, notices), so the
 * window never changes hands. Triangles in window pixels, each command a
 * run of them with one texture, blending and clip. All of it on the
 * window's thread, as the refreshes. With none set, a refresh is drawn as
 * it was before there was one. */
typedef struct HleOvVert {
    float x, y, u, v;
    uint32_t rgba;              /* R | G << 8 | B << 16 | A << 24 */
} HleOvVert;
typedef struct HleOvCmd {
    uint32_t tex;               /* hle_ov_tex_new's, 0 white, or HLE_OV_SCENE* */
    uint32_t blend;             /* HLE_OV_BLEND, _ADD, _PREMUL */
    int32_t clip[4];            /* x, y, w, h in window pixels; w 0: none */
    uint32_t first, count;      /* vertices (three a triangle) */
    /* drawn into: 0 the window, else a texture of hle_ov_tex_new's (a layer
     * of the interface's), in its own pixels. A target's commands are drawn
     * before the window's, the target cleared to transparent at its first
     * (one of count 0 only clears it), targets in the order their commands
     * first come; one no command names keeps what it had. */
    uint32_t target;
} HleOvCmd;
enum { HLE_OV_BLEND, HLE_OV_ADD, HLE_OV_PREMUL };
/* the picture as the window would show it this refresh (letterboxed, its
 * filters, the gamma ramp), and the same blurred: textures of the overlay's
 * while it covers the window (HLE_OV_COVER) */
#define HLE_OV_SCENE 0xFFFFFF01u
#define HLE_OV_SCENE_BLUR 0xFFFFFF02u
/* the overlay draws the whole window (the picture only where it puts it) */
#define HLE_OV_COVER 1u

/* A w x h RGBA texture, transparent until written; 0: none left. */
uint32_t hle_ov_tex_new(uint32_t w, uint32_t h);
/* Its pixels at x, y (w x h, rows stride bytes apart), copied now and
 * uploaded with the next refresh. */
void hle_ov_tex_put(uint32_t id, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *rgba, uint32_t stride);
void hle_ov_tex_free(uint32_t id);
/* A copy of the picture the window shows now (the game's frame as last
 * presented, without the overlay) in a new texture of the overlay's, *w x
 * *h, freed with hle_ov_tex_free; 0 with none (no presenter, nothing shown
 * yet). The app's thread, between presents. */
uint32_t hle_ov_tex_from_screen(uint32_t *w, uint32_t *h);
/* The overlay of the refreshes from the next one (copied), flags HLE_OV_*;
 * nc 0: none. While one is set every refresh is drawn. */
void hle_present_set_overlay(const HleOvVert *v, uint32_t nv, const HleOvCmd *c, uint32_t nc, uint32_t flags);
/* The overlay can be drawn (the presenter and its window up, its pipelines
 * made): on the window's thread. */
bool hle_ov_ready(void);

#endif
