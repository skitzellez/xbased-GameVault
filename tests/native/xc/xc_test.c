/*
 * Host test of native/kernel/xc_crypto.c against published vectors:
 * FIPS 180-1 (SHA-1), RFC 2202 (HMAC-SHA1), FIPS 46 worked example (DES),
 * the classic RC4 vector, and modexp against a 128-bit reference.
 *
 *   gcc -O1 -I<repo> tests/native/xc/xc_test.c native/kernel/xc_crypto.c -o xc_test && ./xc_test
 */
#include "native/kernel/xc_crypto.h"

#include <stdio.h>
#include <string.h>

static int g_fail;

static void hex(const char *want, const uint8_t *got, size_t len, const char *what)
{
    char s[256];
    for (size_t i = 0; i < len; i++) {
        sprintf(s + 2 * i, "%02x", got[i]);
    }
    const int ok = strcmp(s, want) == 0;
    g_fail += !ok;
    printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", what, ok ? "" : ": got ", ok ? "" : s);
}

static void sha(const char *msg, const char *want)
{
    NcSha1 s;
    uint8_t d[20];
    nc_sha1_init(&s);
    /* Fed in uneven pieces to exercise buffering. */
    size_t len = strlen(msg), off = 0, step = 1;
    while (off < len) {
        size_t take = step < len - off ? step : len - off;
        nc_sha1_update(&s, msg + off, take);
        off += take;
        step = step * 3 + 1;
    }
    nc_sha1_final(&s, d);
    hex(want, d, 20, "sha1");
}

static uint64_t powmod_ref(uint64_t b, uint64_t e, uint64_t m)
{
    unsigned __int128 r = 1, x = b % m;
    while (e) {
        if (e & 1) {
            r = r * x % m;
        }
        x = x * x % m;
        e >>= 1;
    }
    return (uint64_t)r;
}

int main(void)
{
    sha("", "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    sha("abc", "a9993e364706816aba3e25717850c26c9cd0d89d");
    sha("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    {
        static char million[1000001];
        memset(million, 'a', 1000000);
        sha(million, "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
    }

    uint8_t d[20], key[80];
    memset(key, 0x0b, 20);
    nc_hmac_sha1(key, 20, "Hi There", 8, NULL, 0, d);
    hex("b617318655057264e28bc0b6fb378c8ef146be00", d, 20, "hmac rfc2202 #1");
    nc_hmac_sha1((const uint8_t *)"Jefe", 4, "what do ya want ", 16, "for nothing?", 12, d);
    hex("effcdf6ae5eb2fa2d27416d5f184df9c259a7c79", d, 20, "hmac rfc2202 #2 (split input)");
    memset(key, 0xaa, 80);
    nc_hmac_sha1(key, 80, "Test Using Larger Than Block-Size Key - Hash Key First", 54, NULL, 0, d);
    hex("aa4ae5e15272d00e95705637ce8a3b55ed402112", d, 20, "hmac rfc2202 #6 (long key)");

    NcRc4 r;
    uint8_t pt[] = "Plaintext";
    nc_rc4_key(&r, (const uint8_t *)"Key", 3);
    nc_rc4_crypt(&r, pt, 4);
    nc_rc4_crypt(&r, pt + 4, 5);
    hex("bbf316e8d940af0ad3", pt, 9, "rc4");

    const uint8_t dk[8] = {0x13, 0x34, 0x57, 0x79, 0x9B, 0xBC, 0xDF, 0xF1};
    const uint8_t dp[8] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF};
    NcDes des[3];
    uint8_t c[8], back[8];
    nc_des_key(&des[0], dk);
    nc_des_block(&des[0], c, dp, true);
    hex("85e813540f0ab405", c, 8, "des encrypt");
    nc_des_block(&des[0], back, c, false);
    hex("0123456789abcdef", back, 8, "des decrypt");
    des[1] = des[2] = des[0];
    nc_des3_block(des, c, dp, true);
    hex("85e813540f0ab405", c, 8, "3des with one key = des");
    const uint8_t k2[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    nc_des_key(&des[1], k2);
    nc_des3_block(des, c, dp, true);
    nc_des3_block(des, back, c, false);
    hex("0123456789abcdef", back, 8, "3des round trip");
    uint8_t par[2] = {0x00, 0xFF};
    nc_des_parity(par, 2);
    hex("01fe", par, 2, "des parity");

    uint32_t a[4], b[4] = {4}, e[4] = {13}, m[4] = {497};
    nc_modexp(a, b, e, m, 1);
    g_fail += a[0] != 445;
    printf("%s modexp 4^13 mod 497 = %u\n", a[0] == 445 ? "PASS" : "FAIL", a[0]);
    uint64_t x = 0x0123456789ABCDEFull, mod = 0xFFFFFFFFFFFFFFC5ull; /* largest 64-bit prime */
    for (int i = 0; i < 4; i++) {
        uint64_t ex = i == 0 ? 65537 : x * (uint64_t)(i + 7) + 3;
        b[0] = (uint32_t)x, b[1] = (uint32_t)(x >> 32);
        e[0] = (uint32_t)ex, e[1] = (uint32_t)(ex >> 32);
        m[0] = (uint32_t)mod, m[1] = (uint32_t)(mod >> 32);
        nc_modexp(a, b, e, m, 2);
        uint64_t got = a[0] | (uint64_t)a[1] << 32, want = powmod_ref(x, ex, mod);
        g_fail += got != want;
        printf("%s modexp 64-bit #%d\n", got == want ? "PASS" : "FAIL", i);
        x = x * 6364136223846793005ull + 1442695040888963407ull;
    }

    /* Blowfish: Eric Young's ECB vectors (key, plaintext, ciphertext) */
    static const uint32_t bfv[4][6] = {
        {0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x4EF99745, 0x6198DD78},
        {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0x51866FD5, 0xB85ECB8A},
        {0x30000000, 0x00000000, 0x10000000, 0x00000001, 0x7D856F9A, 0x613063F2},
        {0x11111111, 0x11111111, 0x11111111, 0x11111111, 0x2466DD87, 0x8B963C9D},
    };
    static NcBlowfish bf;
    for (int i = 0; i < 4; i++) {
        uint8_t key[8];
        for (int j = 0; j < 8; j++) {
            key[j] = (uint8_t)(bfv[i][j / 4] >> (24 - 8 * (j % 4)));
        }
        nc_bf_key(&bf, key, 8);
        uint32_t l = bfv[i][2], r = bfv[i][3];
        nc_bf_encrypt(&bf, &l, &r);
        const bool enc = l == bfv[i][4] && r == bfv[i][5];
        nc_bf_decrypt(&bf, &l, &r);
        const bool dec = l == bfv[i][2] && r == bfv[i][3];
        g_fail += !enc + !dec;
        printf("%s blowfish #%d\n", enc && dec ? "PASS" : "FAIL", i);
    }

    /* MT19937: mt19937ar.c's init_by_array({0x123, 0x234, 0x345, 0x456}) */
    static const uint32_t mtk[4] = {0x123, 0x234, 0x345, 0x456};
    static const uint32_t mtw[5] = {1067595299u, 955945823u, 477289528u, 4107218783u, 4228976476u};
    static NcMt mt;
    nc_mt_seed(&mt, mtk, 4);
    bool mok = true;
    for (int i = 0; i < 5; i++) {
        mok &= nc_mt_next(&mt) == mtw[i];
    }
    g_fail += !mok;
    printf("%s mt19937 init_by_array\n", mok ? "PASS" : "FAIL");
    printf("%s\n", g_fail ? "FAILED" : "all passed");
    return g_fail != 0;
}
