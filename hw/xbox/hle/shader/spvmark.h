/*
 * xbased HLE GPU — a mark in a shader's SPIR-V (pure).
 */
#ifndef HW_XBOX_HLE_SHADER_SPVMARK_H
#define HW_XBOX_HLE_SHADER_SPVMARK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define HLE_SPV_MARK_WORDS 4    /* what the mark adds */

/* out (nw + HLE_SPV_MARK_WORDS words): spv with a constant nothing uses, of
 * value mark. The same shader to the GPU, another one to what a driver keeps
 * of earlier runs (a debug instruction could be left out of its key). false
 * when spv isn't SPIR-V or has no 32-bit number type to give the constant. */
static inline bool hle_spv_mark(uint32_t *out, const uint32_t *spv, size_t nw, uint32_t mark)
{
    enum { HEAD = 5, BOUND = 3, TYPE_INT = 21, TYPE_FLOAT = 22, CONSTANT = 43 };
    if (nw < HEAD || spv[0] != 0x07230203u) {
        return false;
    }
    for (size_t i = HEAD; i < nw;) {
        const uint32_t *in = &spv[i], op = in[0] & 0xFFFFu, wc = in[0] >> 16;
        if (!wc || wc > nw - i) {
            return false;
        }
        i += wc;
        if ((op == TYPE_INT || op == TYPE_FLOAT) && wc >= 3 && in[2] == 32) {
            memcpy(out, spv, i * 4);
            out[i] = (uint32_t)HLE_SPV_MARK_WORDS << 16 | CONSTANT;
            out[i + 1] = in[1];
            out[i + 2] = out[BOUND]++;
            out[i + 3] = mark;
            memcpy(&out[i + HLE_SPV_MARK_WORDS], &spv[i], (nw - i) * 4);
            return true;
        }
    }
    return false;
}

#endif
