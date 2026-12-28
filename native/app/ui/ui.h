/*
 * xbased front end — the dashboard's drawing (ui.c): text in the bundled
 * font with the system's CJK fonts behind it, shapes, the console's green
 * theme, over an SDL_Renderer (Direct3D on Windows, OpenGL/Vulkan on Linux),
 * or, in a game's process, as the overlay its own presenter composites over
 * the picture (ui_init_overlay: the window stays the presenter's).
 */
#ifndef NATIVE_APP_UI_UI_H
#define NATIVE_APP_UI_UI_H

#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct { uint8_t r, g, b, a; } UiColor;
/* A texture of the interface's (the renderer's, or the overlay's). */
typedef struct UiTex UiTex;

/* The theme: the original Xbox dashboard's greens on black. */
#define UI_GREEN      ((UiColor){0x8C, 0xF0, 0x2A, 0xFF})
#define UI_GREEN_HI   ((UiColor){0xD8, 0xFF, 0x7A, 0xFF})
#define UI_GREEN_DIM  ((UiColor){0x3E, 0x7A, 0x12, 0xFF})
#define UI_GREEN_DARK ((UiColor){0x0C, 0x24, 0x06, 0xFF})
#define UI_PANEL      ((UiColor){0x08, 0x16, 0x05, 0xD8})
#define UI_WHITE      ((UiColor){0xF2, 0xFF, 0xEA, 0xFF})
#define UI_GREY       ((UiColor){0x9A, 0xB0, 0x90, 0xFF})
#define UI_RED        ((UiColor){0xFF, 0x60, 0x50, 0xFF})
#define UI_BLACK      ((UiColor){0, 0, 0, 0xFF})

static inline UiColor ui_alpha(UiColor c, float a)
{
    c.a = (uint8_t)(c.a * (a < 0 ? 0 : a > 1 ? 1 : a));
    return c;
}
UiColor ui_mix(UiColor a, UiColor b, float t);

enum { UI_FONT_REGULAR, UI_FONT_BOLD, UI_FONTS };
enum { UI_ALIGN_LEFT = 0, UI_ALIGN_CENTER = 1, UI_ALIGN_RIGHT = 2 };

/* Up and down: the renderer for win, the fonts from font_dir (Play) and the
 * system's CJK fonts. */
bool ui_init(SDL_Window *win, const char *font_dir);
/* Or as a game's overlay: what is drawn becomes the presenter's overlay
 * (hw/xbox/hle/vk/swapchain.h) at ui_end, which then calls present (the
 * window's refresh); size gives the window's pixels. */
bool ui_init_overlay(const char *font_dir, void (*present)(void), void (*size)(int *w, int *h));
bool ui_is_overlay(void);
void ui_shutdown(void);
/* The frame: its size (pixels) and scale (1 at 720 lines: sizes are given
 * in 720p units and scaled), then drawing, then ui_end presents. */
void ui_begin(void);
/* The interface in a centered 4:3 area of a wider window (the settings'
 * "ui43"); ui_ox: that area's left edge in window pixels (0: the window). */
void ui_set_frame43(bool on);
int ui_ox(void);
/* Drawing over the whole window until ui_whole_end, the 4:3 area's sides
 * too: ui_w() and the coordinates the window's (the touch screen's
 * controller, which the 4:3 area doesn't squeeze). Everything else is kept
 * inside the 4:3 area. */
void ui_whole_begin(void);
void ui_whole_end(void);
void ui_end(void);
/* The overlay's frame drawn so far set as the presenter's, without
 * presenting (the window's loop presents); cover: it draws the whole
 * window. ui_overlay_off: none any more. */
void ui_overlay_submit(bool cover);
void ui_overlay_off(void);
/* The next ui_end's overlay covers the window (each frame's own). */
void ui_cover(bool on);
/* Everything drawn from now on faded to a (1: as given). */
void ui_set_alpha(float a);
/* A picture of the frame being drawn, to path (a BMP), as it is shown. */
void ui_shot(const char *path);
float ui_w(void);   /* in 720p units */
float ui_h(void);
float ui_scale(void);
double ui_time(void);  /* seconds since ui_init */

/* Text in 720p units: size is the font's pixel height. */
float ui_text(float x, float y, const char *utf8, float size, int font, UiColor c, int align);
float ui_text_width(const char *utf8, float size, int font);
/* Text cut to max_w with an ellipsis. */
float ui_text_fit(float x, float y, const char *utf8, float size, int font, UiColor c, int align, float max_w);

void ui_rect(float x, float y, float w, float h, UiColor c);
void ui_rect_grad(float x, float y, float w, float h, UiColor top, UiColor bottom);
void ui_rect_hgrad(float x, float y, float w, float h, UiColor left, UiColor right);
void ui_round(float x, float y, float w, float h, float r, UiColor c);
/* The same, its colour from top at its top to bottom at its bottom. */
void ui_round_grad(float x, float y, float w, float h, float r, UiColor top, UiColor bottom);
void ui_round_outline(float x, float y, float w, float h, float r, float t, UiColor c);
/* A button as the main menu's: a glassy capsule h tall (its ends round),
 * its shadow under it, lit from above, a sheen on its top half; lit: the
 * chosen one's bright green. a: its opacity. */
void ui_capsule(float x, float y, float w, float h, bool lit, float a);
/* Words on one, a shadow under them (as ui_text_fit). */
void ui_capsule_text(float x, float y, const char *s, float size, int font, UiColor c, int align, float max_w);
void ui_line(float x0, float y0, float x1, float y1, float t, UiColor c);
/* A line through n points (xy: x, y pairs), t wide, its colour from c0 at
 * the first to c1 at the last. */
void ui_polyline(const float *xy, int n, float t, UiColor c0, UiColor c1);
/* A soft radial glow (additive), radius r. */
void ui_glow(float cx, float cy, float r, UiColor c);
void ui_circle(float cx, float cy, float r, UiColor c);
void ui_ring(float cx, float cy, float rx, float ry, float rot, float t, UiColor c);
/* An image (texture) fitted into the box, keeping its shape. */
void ui_image(UiTex *t, float x, float y, float w, float h, float alpha);
UiTex *ui_texture_rgba(const uint8_t *rgba, int w, int h);
/* The memory they are in, in bytes: the graphics card's (0: not known). */
uint64_t ui_texture_memory(void);
UiTex *ui_texture_surface(SDL_Surface *s);
/* The picture the window shows now, kept as a texture of its own (overlay
 * only: a game's last frame under the next run's start); NULL: none. */
UiTex *ui_texture_screen(void);
void ui_texture_free(UiTex *t);
void ui_texture_size(const UiTex *t, float *w, float *h);
/* A texture over the whole window (the 4:3 area's sides too), its colour
 * modulated by c; ui_fill_grad: a gradient over it. */
void ui_fill(UiTex *t, UiColor c);
/* A picture where the window had it: r its corners and in the part of the
 * window it is seen in, as hle_present_frame_rect and _sight give them; the
 * rest of the window black, both as opaque as c. */
void ui_fill_at(UiTex *t, const float r[4], const float in[4], UiColor c);
void ui_fill_grad(UiColor top, UiColor bottom);
/* The game's picture under the overlay, as the window would show it, or
 * that blurred (overlay only, while covering: NULL otherwise). */
UiTex *ui_scene(bool blurred);
void ui_clip(float x, float y, float w, float h);
void ui_unclip(void);

/* Layers: drawing into a transparent texture the window's size (a screen's
 * foreground), then that texture shown turned about the vertical axis
 * (angle, radians: 0 flat), pushed back (depth, in widths) and faded. */
UiTex *ui_layer_begin(UiTex *layer);
void ui_layer_end(void);
void ui_layer_draw3d(UiTex *layer, float angle, float depth, float alpha);

/* The transitions, over the whole window: t's picture breaking into
 * shards that fly at the viewer, a flash at the break, black behind (k 0
 * whole .. 1 gone); and the other way in, t's picture rushing in out of a
 * flash of colour from (k 0 .. 1 settled). */
void ui_fx_shatter(UiTex *t, float k);
void ui_fx_flash_in(UiTex *t, float k, UiColor from);

/* The console's animated backdrop: green smoke and rising specks of light
 * on black; one still moment of it; or a plain dark green (#862). */
enum { UI_BG_STILL, UI_BG_MOVING, UI_BG_DARK };
void ui_backdrop(int kind);
/* The dashboard's orb (its centre and size). */
void ui_orb(float cx, float cy, float r, float pulse);

#endif
