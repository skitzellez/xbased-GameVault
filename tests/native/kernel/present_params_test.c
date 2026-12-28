/*
 * Which pieces of a title's memory are its D3DPRESENT_PARAMETERS
 * (native/kernel/present_params.h): real ones, and things that start the
 * same, as found in titles' memory.
 */
#include "native/kernel/present_params.h"

#include <stdio.h>

typedef struct Row {
    const char *what;
    enum NcPresentLook look;
    uint32_t v[13];     /* width, height, format, count, multisample, swap, window, windowed, depth, its format,
                           flags, refresh, interval */
} Row;

static const Row k_rows[] = {
    {"ToeJam & Earl III", NC_PP_SURE, {640, 480, 0x06, 1, 0x11, 1, 0, 0, 1, 0x2A, 0x10, 60, 1}},
    {"Colin McRae Rally 3", NC_PP_SURE, {640, 480, 0x12, 1, 0x11, 1, 0, 0, 1, 0x2E, 0x30, 60, 0}},
    {"a multisample type with more above it", NC_PP_SURE, {640, 480, 0x1E, 2, 0x31121, 1, 0, 0, 1, 0x2A, 0, 0, 1}},
    {"an interval of 4", NC_PP_SURE, {640, 480, 0x12, 1, 0x11, 1, 0, 0, 1, 0x2A, 0x40, 60, 4}},
    {"no swap effect, a depth buffer", NC_PP_SURE, {640, 480, 0x06, 0, 0, 0, 0, 0, 1, 0x2A, 0, 0, 0}},
    {"no swap effect, at once", NC_PP_SURE, {640, 480, 0x12, 1, 0x11, 0, 0, 0, 1, 0x2A, 0x40, 0, 0x80000002}},
    {"no depth buffer, its format given", NC_PP_SURE, {640, 480, 0x12, 2, 0, 1, 0, 0, 0, 0x2A, 0x30, 60, 1}},
    {"no depth buffer", NC_PP_SURE, {640, 480, 0x12, 1, 0x11, 1, 0, 0, 0, 0, 0x01, 60, 1}},
    {"50 Hz, two samples", NC_PP_SURE, {640, 480, 0x12, 1, 0x1121, 1, 0, 0, 1, 0x30, 0x20, 50, 0x80000001}},
    {"720p", NC_PP_SURE, {1280, 720, 0x12, 1, 0x11, 1, 0, 0, 1, 0x2E, 0x50, 60, 1}},

    {"ToeJam & Earl III's other", NC_PP_LIKE, {640, 480, 3, 0, 4, 4, 0, 0, 0, 0, 0, 0, 0}},
    {"Colin McRae Rally 3's other", NC_PP_LIKE, {640, 480, 0x12, 0, 0x2E, 0x11, 1, 1, 1, 0, 0, 0, 0}},
    {"a picture's size and nothing else", NC_PP_LIKE, {640, 480, 3, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
    {"a texture", NC_PP_LIKE, {640, 480, 0x12, 1, 0, 0x910520, 0, 0, 0, 1, 0, 0, 0}},
    {"numbers of its own", NC_PP_LIKE, {640, 480, 0x10, 0, 0x0C, 1, 0x0C, 0, 1, 0x9876543, 0, 0, 0x44200333}},
    {"a surface's", NC_PP_LIKE, {640, 480, 0x20, 0, 0, 0x9008001, 0, 0, 0, 0, 0, 0, 0}},

    {"another size", NC_PP_NO, {640, 448, 0x12, 1, 0x11, 1, 0, 0, 1, 0x2A, 0, 60, 1}},
    {"flags D3D doesn't have", NC_PP_NO, {640, 480, 0x12, 1, 0x11, 1, 0, 0, 1, 0x2A, 0x810, 60, 1}},
    {"a refresh of 75", NC_PP_NO, {640, 480, 0x12, 1, 0x11, 1, 0, 0, 1, 0x2A, 0x10, 75, 1}},
};

int main(void)
{
    int bad = 0;
    for (unsigned i = 0; i < sizeof(k_rows) / sizeof(k_rows[0]); i++) {
        uint8_t p[52];
        for (unsigned j = 0; j < 13; j++) {
            for (unsigned b = 0; b < 4; b++) {
                p[4 * j + b] = (uint8_t)(k_rows[i].v[j] >> (8 * b));
            }
        }
        const enum NcPresentLook look = nc_present_look(p);
        if (look != k_rows[i].look) {
            printf("FAIL %s: %d, not %d\n", k_rows[i].what, look, k_rows[i].look);
            bad++;
        }
    }
    printf("present_params_test: %s\n", bad ? "FAILED" : "all passed");
    return bad != 0;
}
