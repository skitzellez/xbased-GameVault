/*
 * xbased HLE GPU — the picture's place in the window.
 *
 * The shape chosen, the crops, overscan and integer scaling worked out in one
 * place and in one order, each knowing of the others:
 *
 *  1. The crops cut the frame. What is left is the picture from there on, and
 *     nothing of what was cut is in sight again, whatever the rest do.
 *  2. The picture has a shape: its own (the frame's, less what was cut), or
 *     nearer the window's if that covers more of it, but never past the one
 *     the whole frame has. So what a crop leaves covers at least the place
 *     the frame had, grows where there is room and keeps its proportions
 *     there: Metal Gear Solid 2's 448 lines on a 16:9 screen are 1.43:1 and
 *     as tall as it, and on a 4:3 one they fill it, 7 % taller.
 *  3. It goes in the middle, as large as fits.
 *  4. Overscan grows it from there and hides what goes past its place, as a
 *     TV did past its glass. A picture with black at its sides that belongs
 *     to the pixels' shape (narrow, below) covers that first. Under 0 it
 *     leaves a border.
 *  5. Integer scaling (hle_fit_whole) takes the largest multiple of the
 *     picture that fits. A crop makes room for a larger one and never changes
 *     the pixels' shape. Overscan lets a larger one in if what that hides is
 *     within its share, and does nothing otherwise: it never paints black
 *     over the picture.
 */
#ifndef HW_XBOX_HLE_VK_FIT_H
#define HW_XBOX_HLE_VK_FIT_H

#include <stdbool.h>
#include <stdint.h>

typedef struct HleFitIn {
    float ww, wh;       /* the window's pixels */
    float shape;        /* the whole frame's shape: 4:3, 16:9; 0 the window's (stretched) */
    /* a 10x11 pixel mode: a TV shows the frame's 640 pixels in the middle
     * 10/11 of that shape, black at each side */
    bool narrow;
    /* ... and the picture is to fill it all the same (a 16:9 title in
     * Automatic): up to 16 lines go off the top and the bottom, the ones
     * past the 448 a TV showed (many of these titles leave them black, as
     * Burnout 3 does), and what little is left to cover is stretched */
    bool fill;
    int crop[4];        /* off its left, right, top and bottom, in console pixels, of 640x480 */
    int overscan;       /* percent: over 0 hidden past the edges, under 0 a border */
} HleFitIn;

/* Both x0, y0, x1, y1 in clip space: -1 the window's left and top edges, 1
 * its right and bottom ones. */
typedef struct HleFit {
    float frame[4];     /* where the whole frame goes, what is out of sight too */
    float sight[4];     /* the part of the window it is seen in */
} HleFit;

#define HLE_FIT_WINDOW { { -1.0f, -1.0f, 1.0f, 1.0f }, { -1.0f, -1.0f, 1.0f, 1.0f } }

void hle_fit(const HleFitIn *in, HleFit *out);

/* With integer scaling, on whole pixels of an image of iw x ih: multiples of
 * the frame's pixels (fw x fh, as rendered) while it fits once and they give
 * its shape, else of the console's (cw x ch; true). A 16:9 title rendered at
 * twice the console's fits a 1920x1080 screen once, squeezed to 4:3, where
 * the console's go in 3x2. */
bool hle_fit_whole(const HleFitIn *in, uint32_t iw, uint32_t ih, float fw, float fh, float cw, float ch,
                   HleFit *out);

/* The pixels of a w x h image whose centres r covers: x0, y0, x1, y1 */
void hle_fit_pixels(const float r[4], uint32_t w, uint32_t h, int32_t px[4]);

#endif
