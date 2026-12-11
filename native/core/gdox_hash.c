/*
 * xbased native core — GDOX's digest stream (its gdox/hash.h) for the drive
 * code built into xbased (core/gdox_image.c): one of its drives (the HP
 * AD-7701H) checks its firmware's SHA-256 before it's used. GDOX's own
 * backends wrap the system's crypto (BCrypt, OpenSSL); this is a plain
 * SHA-256 and CRC-32 of xbased's, so the build needs neither. MD5 and SHA-1
 * are left zero: nothing in the drive code reads them.
 */
#include "gdox/hash.h"

#include <stdlib.h>
#include <string.h>

struct gdox_hash_stream {
    uint32_t h[8];
    uint8_t block[64];
    size_t fill;
    uint64_t total;
    uint32_t crc;
};

static const uint32_t k_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static uint32_t ror(uint32_t v, unsigned n)
{
    return v >> n | v << (32 - n);
}

static void sha_block(uint32_t h[8], const uint8_t *p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        const uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ w[i - 15] >> 3;
        const uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ w[i - 2] >> 10;
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
        const uint32_t t1 = hh + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + k_k[i] + w[i];
        const uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        hh = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
}

static uint32_t crc_update(uint32_t crc, const uint8_t *p, size_t n)
{
    static uint32_t table[256];
    static int made;
    if (!made) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) {
                c = c & 1 ? 0xEDB88320u ^ c >> 1 : c >> 1;
            }
            table[i] = c;
        }
        made = 1;
    }
    for (size_t i = 0; i < n; i++) {
        crc = table[(crc ^ p[i]) & 0xFF] ^ crc >> 8;
    }
    return crc;
}

bool gdox_hash_stream_create(gdox_hash_stream **output, gdox_error *error)
{
    gdox_hash_stream *s = calloc(1, sizeof(*s));
    if (!output || !s) {
        free(s);
        gdox_error_set(error, GDOX_ERROR_INTERNAL, "could not allocate a digest stream");
        return false;
    }
    static const uint32_t init[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    memcpy(s->h, init, sizeof(init));
    s->crc = 0xFFFFFFFFu;
    *output = s;
    return true;
}

bool gdox_hash_stream_update(gdox_hash_stream *s, const uint8_t *bytes, size_t length, gdox_error *error)
{
    if (!s || (!bytes && length)) {
        gdox_error_set(error, GDOX_ERROR_INVALID_ARGUMENT, "a digest stream and its bytes are required");
        return false;
    }
    s->crc = crc_update(s->crc, bytes, length);
    s->total += length;
    while (length) {
        const size_t n = length < 64 - s->fill ? length : 64 - s->fill;
        memcpy(s->block + s->fill, bytes, n);
        s->fill += n;
        bytes += n;
        length -= n;
        if (s->fill == 64) {
            sha_block(s->h, s->block);
            s->fill = 0;
        }
    }
    return true;
}

bool gdox_hash_stream_finish(gdox_hash_stream *s, gdox_hashes *output, gdox_error *error)
{
    if (!s || !output) {
        gdox_error_set(error, GDOX_ERROR_INVALID_ARGUMENT, "a digest stream and its output are required");
        return false;
    }
    const uint64_t bits = s->total * 8;
    s->block[s->fill++] = 0x80;
    if (s->fill > 56) {
        memset(s->block + s->fill, 0, 64 - s->fill);
        sha_block(s->h, s->block);
        s->fill = 0;
    }
    memset(s->block + s->fill, 0, 56 - s->fill);
    for (int i = 0; i < 8; i++) {
        s->block[56 + i] = (uint8_t)(bits >> (56 - 8 * i));
    }
    sha_block(s->h, s->block);
    memset(output, 0, sizeof(*output));
    for (int i = 0; i < 8; i++) {
        output->sha256[i * 4] = (uint8_t)(s->h[i] >> 24);
        output->sha256[i * 4 + 1] = (uint8_t)(s->h[i] >> 16);
        output->sha256[i * 4 + 2] = (uint8_t)(s->h[i] >> 8);
        output->sha256[i * 4 + 3] = (uint8_t)s->h[i];
    }
    output->crc32 = s->crc ^ 0xFFFFFFFFu;
    return true;
}

void gdox_hash_stream_destroy(gdox_hash_stream *s)
{
    free(s);
}
