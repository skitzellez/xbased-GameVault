/*
 * xbased HLE GPU — a draw's triangles as strips, so that it can go in one
 * draw with the ones beside it (pb/pbdraw.c join_*).
 *
 * Strips are left as they are. A list, quads or a fan become a strip of
 * three corners a triangle, the triangles in the same order and each begun
 * at the same corner as the GPU has them in a draw of their own (Vulkan's
 * order; quads as pb/pbres.c hle_draw_prim_indices makes triangles of them):
 * the same pixels. (Not a flat colour's corner, a fan's being its middle one.)
 */
#ifndef HW_XBOX_HLE_PB_STRIPS_H
#define HW_XBOX_HLE_PB_STRIPS_H

#include <stdint.h>

#define HLE_STRIP_SEP UINT32_MAX        /* between two strips (0xFFFF in the GPU's indices: restart) */

/* SET_BEGIN_END's primitives made of triangles: 5 a list, 6 a strip, 7 a
 * fan, 8 quads, 9 a strip of quads (a strip's order), 10 a polygon (a fan) */
static inline int hle_strips_kind(uint32_t prim)
{
    return prim >= 5 && prim <= 10;
}

/* The most entries n indices of prim become; 0: no triangle in them */
static inline uint32_t hle_strips_room(uint32_t prim, uint32_t n)
{
    switch (prim) {
    case 5:  return n >= 3 ? 4 * (n / 3) + 1 : 0;
    case 6:
    case 9:  return n >= 3 ? n : 0;
    case 7:
    case 10: return n >= 3 ? 4 * (n - 2) + 1 : 0;
    case 8:  return n >= 4 ? 8 * (n / 4) + 1 : 0;
    default: return 0;
    }
}

/* n indices of prim at v (hle_strips_room not 0, and as much room there)
 * made strips in place; how many entries they are. The last one stays the
 * draw's last vertex, whose attributes are the current ones after it. */
static inline uint32_t hle_strips_make(uint32_t prim, uint32_t *v, uint32_t n)
{
    const uint32_t last = v[n - 1];
    uint32_t t;                             /* triangles, the last one first: none is written over unread */
    if (prim == 5) {
        t = n / 3;
        for (uint32_t i = t; i-- > 0;) {
            const uint32_t a = v[3 * i], b = v[3 * i + 1], c = v[3 * i + 2];
            uint32_t *const w = v + 4 * i;
            w[0] = a, w[1] = b, w[2] = c, w[3] = HLE_STRIP_SEP;
        }
    } else if (prim == 8) {
        t = n / 4 * 2;
        for (uint32_t q = n / 4; q-- > 0;) {
            const uint32_t a = v[4 * q], b = v[4 * q + 1], c = v[4 * q + 2], d = v[4 * q + 3];
            uint32_t *const w = v + 8 * q;
            w[0] = a, w[1] = b, w[2] = c, w[3] = HLE_STRIP_SEP;
            w[4] = a, w[5] = c, w[6] = d, w[7] = HLE_STRIP_SEP;
        }
    } else if (prim == 7 || prim == 10) {
        const uint32_t hub = v[0];
        t = n - 2;
        for (uint32_t i = t; i-- > 0;) {
            const uint32_t a = v[i + 1], b = v[i + 2];
            uint32_t *const w = v + 4 * i;
            w[0] = a, w[1] = b, w[2] = hub, w[3] = HLE_STRIP_SEP;
        }
    } else {
        return n;
    }
    if (v[4 * t - 2] == last) {
        return 4 * t - 1;                   /* (the last separator isn't one) */
    }
    v[4 * t] = last;                        /* a strip of one corner: nothing drawn */
    return 4 * t + 1;
}

#endif
