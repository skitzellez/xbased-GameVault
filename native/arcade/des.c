/*
 * xbased native core — DES (des.h), FIPS 46-3's tables.
 *
 * Its initial and final permutations a table a byte, each round's S-boxes
 * and P permutation one table each (built once from the standard's own),
 * so a block takes some 150 lookups: a game's image of half a gigabyte
 * reads at disk speed or near it.
 */
#include "native/arcade/des.h"

#include <pthread.h>
#include <stdbool.h>
#include <string.h>

static const uint8_t k_ip[64] = {
    58, 50, 42, 34, 26, 18, 10, 2, 60, 52, 44, 36, 28, 20, 12, 4, 62, 54, 46, 38, 30, 22, 14, 6,
    64, 56, 48, 40, 32, 24, 16, 8, 57, 49, 41, 33, 25, 17, 9,  1, 59, 51, 43, 35, 27, 19, 11, 3,
    61, 53, 45, 37, 29, 21, 13, 5, 63, 55, 47, 39, 31, 23, 15, 7};
static const uint8_t k_fp[64] = {
    40, 8, 48, 16, 56, 24, 64, 32, 39, 7, 47, 15, 55, 23, 63, 31, 38, 6, 46, 14, 54, 22, 62, 30,
    37, 5, 45, 13, 53, 21, 61, 29, 36, 4, 44, 12, 52, 20, 60, 28, 35, 3, 43, 11, 51, 19, 59, 27,
    34, 2, 42, 10, 50, 18, 58, 26, 33, 1, 41, 9,  49, 17, 57, 25};
static const uint8_t k_p[32] = {16, 7, 20, 21, 29, 12, 28, 17, 1,  15, 23, 26, 5,  18, 31, 10,
                                2,  8, 24, 14, 32, 27, 3,  9,  19, 13, 30, 6,  22, 11, 4,  25};
static const uint8_t k_pc1[56] = {57, 49, 41, 33, 25, 17, 9,  1,  58, 50, 42, 34, 26, 18,
                                  10, 2,  59, 51, 43, 35, 27, 19, 11, 3,  60, 52, 44, 36,
                                  63, 55, 47, 39, 31, 23, 15, 7,  62, 54, 46, 38, 30, 22,
                                  14, 6,  61, 53, 45, 37, 29, 21, 13, 5,  28, 20, 12, 4};
static const uint8_t k_pc2[48] = {14, 17, 11, 24, 1,  5,  3,  28, 15, 6,  21, 10, 23, 19, 12, 4,
                                  26, 8,  16, 7,  27, 20, 13, 2,  41, 52, 31, 37, 47, 55, 30, 40,
                                  51, 45, 33, 48, 44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32};
static const uint8_t k_shift[16] = {1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1};
static const uint8_t k_s[8][64] = {
    {14, 4,  13, 1, 2,  15, 11, 8,  3,  10, 6,  12, 5,  9,  0, 7,  0, 15, 7,  4,  14, 2,
     13, 1,  10, 6, 12, 11, 9,  5,  3,  8,  4,  1,  14, 8,  13, 6, 2,  11, 15, 12, 9,  7,
     3,  10, 5,  0, 15, 12, 8,  2,  4,  9,  1,  7,  5,  11, 3,  14, 10, 0, 6,  13},
    {15, 1,  8,  14, 6,  11, 3,  4,  9,  7, 2,  13, 12, 0, 5,  10, 3,  13, 4,  7, 15, 2,
     8,  14, 12, 0,  1,  10, 6,  9,  11, 5, 0,  14, 7,  11, 10, 4,  13, 1, 5,  8, 12, 6,
     9,  3,  2,  15, 13, 8,  10, 1,  3,  15, 4,  2,  11, 6,  7,  12, 0,  5,  14, 9},
    {10, 0,  9,  14, 6, 3,  15, 5,  1,  13, 12, 7,  11, 4,  2,  8,  13, 7, 0,  9,  3,  4,
     6,  10, 2,  8,  5, 14, 12, 11, 15, 1,  13, 6,  4,  9,  8,  15, 3,  0, 11, 1,  2,  12,
     5,  10, 14, 7,  1, 10, 13, 0,  6,  9,  8,  7,  4,  15, 14, 3,  11, 5,  2, 12},
    {7,  13, 14, 3, 0,  6,  9,  10, 1,  2, 8,  5,  11, 12, 4,  15, 13, 8,  11, 5,  6, 15,
     0,  3,  4,  7, 2,  12, 1,  10, 14, 9, 10, 6,  9,  0,  12, 11, 7,  13, 15, 1,  3, 14,
     5,  2,  8,  4, 3,  15, 0,  6,  10, 1, 13, 8,  9,  4,  5,  11, 12, 7,  2,  14},
    {2,  12, 4,  1,  7,  10, 11, 6, 8,  5,  3,  15, 13, 0, 14, 9,  14, 11, 2,  12, 4,  7,
     13, 1,  5,  0,  15, 10, 3,  9, 8,  6,  4,  2,  1,  11, 10, 13, 7,  8,  15, 9,  12, 5,
     6,  3,  0,  14, 11, 8,  12, 7, 1,  14, 2,  13, 6,  15, 0,  9,  10, 4,  5,  3},
    {12, 1,  10, 15, 9,  2,  6,  8,  0,  13, 3, 4,  14, 7,  5,  11, 10, 15, 4,  2,  7,  12,
     9,  5,  6,  1,  13, 14, 0,  11, 3,  8,  9, 14, 15, 5,  2,  8,  12, 3,  7,  0,  4,  10,
     1,  13, 11, 6,  4,  3,  2,  12, 9,  5,  15, 10, 11, 14, 1,  7,  6,  0,  8,  13},
    {4,  11, 2,  14, 15, 0, 8,  13, 3,  12, 9,  7, 5,  10, 6, 1,  13, 0, 11, 7,  4,  9,
     1,  10, 14, 3,  5,  12, 2, 15, 8,  6,  1,  4, 11, 13, 12, 3, 7,  14, 10, 15, 6,  8,
     0,  5,  9,  2,  6,  11, 13, 8, 1,  4,  10, 7, 9,  5,  0,  15, 14, 2,  3,  12},
    {13, 2,  8,  4,  6,  15, 11, 1,  10, 9, 3,  14, 5,  0,  12, 7,  1,  15, 13, 8,  10, 3,
     7,  4,  12, 5,  6,  11, 0,  14, 9,  2, 7,  11, 4,  1,  9,  12, 14, 2,  0,  6,  10, 13,
     15, 3,  5,  8,  2,  1,  14, 7,  4,  10, 8, 13, 15, 12, 9,  0,  3,  5,  6,  11}};

static uint64_t g_ip[8][256], g_fp[8][256];    /* a byte's bits where each permutation puts them */
static uint32_t g_sp[8][64];                   /* S-box j's output, through P */
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

/* in's n_in bits (bit 1 the top) to n_out as t lists them */
static uint64_t permute(uint64_t in, int n_in, const uint8_t *t, int n_out)
{
    uint64_t out = 0;
    for (int i = 0; i < n_out; i++) {
        out = out << 1 | (in >> (n_in - t[i]) & 1);
    }
    return out;
}

static void build(void)
{
    for (int b = 0; b < 8; b++) {
        for (int v = 0; v < 256; v++) {
            const uint64_t x = (uint64_t)v << (56 - 8 * b);
            g_ip[b][v] = permute(x, 64, k_ip, 64);
            g_fp[b][v] = permute(x, 64, k_fp, 64);
        }
    }
    for (int j = 0; j < 8; j++) {
        for (int v = 0; v < 64; v++) {
            const int row = (v >> 4 & 2) | (v & 1), col = v >> 1 & 15;
            g_sp[j][v] = (uint32_t)permute((uint64_t)k_s[j][row * 16 + col] << (28 - 4 * j), 32, k_p, 32);
        }
    }
}

void nc_arc_des_key(NcArcDes *d, uint64_t key)
{
    pthread_once(&g_once, build);
    const uint64_t cd = permute(key, 64, k_pc1, 56);
    uint32_t c = (uint32_t)(cd >> 28), dd = (uint32_t)(cd & 0x0FFFFFFF);
    for (int r = 0; r < 16; r++) {
        const int s = k_shift[r];
        c = (c << s | c >> (28 - s)) & 0x0FFFFFFF;
        dd = (dd << s | dd >> (28 - s)) & 0x0FFFFFFF;
        const uint64_t k = permute((uint64_t)c << 28 | dd, 56, k_pc2, 48);
        for (int j = 0; j < 8; j++) {
            d->k[r][j] = (uint8_t)(k >> (42 - 6 * j) & 0x3F);
        }
    }
}

static inline uint32_t rotr(uint32_t x, unsigned n)
{
    return n ? x >> n | x << (32 - n) : x;
}

/* E(r) ^ k through the S-boxes and P: E's j-th 6 bits are r's bits 4j..4j+5
 * (bit 0 its 32nd) */
static inline uint32_t f(uint32_t r, const uint8_t *k)
{
    return g_sp[0][(rotr(r, 27) ^ k[0]) & 0x3F] | g_sp[1][(rotr(r, 23) ^ k[1]) & 0x3F] |
           g_sp[2][(rotr(r, 19) ^ k[2]) & 0x3F] | g_sp[3][(rotr(r, 15) ^ k[3]) & 0x3F] |
           g_sp[4][(rotr(r, 11) ^ k[4]) & 0x3F] | g_sp[5][(rotr(r, 7) ^ k[5]) & 0x3F] |
           g_sp[6][(rotr(r, 3) ^ k[6]) & 0x3F] | g_sp[7][(rotr(r, 31) ^ k[7]) & 0x3F];
}

static uint64_t run(const NcArcDes *d, uint64_t x, bool dec)
{
    uint64_t ip = 0;
    for (int b = 0; b < 8; b++) {
        ip |= g_ip[b][x >> (56 - 8 * b) & 0xFF];
    }
    uint32_t l = (uint32_t)(ip >> 32), r = (uint32_t)ip;
    for (int i = 0; i < 16; i++) {
        const uint32_t t = r;
        r = l ^ f(r, d->k[dec ? 15 - i : i]);
        l = t;
    }
    const uint64_t pre = (uint64_t)r << 32 | l, *fp = &g_fp[0][0];
    uint64_t out = 0;
    for (int b = 0; b < 8; b++) {
        out |= fp[b * 256 + (pre >> (56 - 8 * b) & 0xFF)];
    }
    return out;
}

uint64_t nc_arc_des_encrypt(const NcArcDes *d, uint64_t block)
{
    return run(d, block, false);
}

uint64_t nc_arc_des_decrypt(const NcArcDes *d, uint64_t block)
{
    return run(d, block, true);
}

/* ------------------------------------------------------------ the board's */

static uint64_t le64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) {
        v = v << 8 | p[i];
    }
    return v;
}

static void put_le64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

void nc_arc_des_board_key(NcArcDes *d, const uint8_t key[8])
{
    nc_arc_des_key(d, le64(key));     /* the board takes its key's bytes the other way round */
}

static void board(const NcArcDes *d, void *buf, size_t n, bool dec)
{
    uint8_t *p = buf;
    for (size_t i = 0; i + 8 <= n; i += 8) {
        put_le64(p + i, run(d, le64(p + i), dec));
    }
}

void nc_arc_des_board_decrypt(const NcArcDes *d, void *buf, size_t n)
{
    board(d, buf, n, true);
}

void nc_arc_des_board_encrypt(const NcArcDes *d, void *buf, size_t n)
{
    board(d, buf, n, false);
}
