/*
 * xbased native core — saves a title encrypts under the console's MAC address
 * (save_mac.h).
 *
 * Dead or Alive 2 Ultimate's profiles (ups.dat): a signature at 0 over the
 * rest, locked to the console; a seed; the profile, Blowfish-encrypted (ECB,
 * a block's halves little-endian words), then XORed with a Mersenne
 * Twister's words. The twister is seeded by {seed, the MAC's bytes 0-3, its
 * bytes 4-5} (init_by_array); its first 14 words are Blowfish's key, the
 * ones after them the XOR's. The profile's first byte counts the padding at
 * its end, after "Lightning Offering Guy". Imported from another console
 * (xemu's: #23), signed anew, it was "damaged and cannot be retrieved".
 */
#include "native/kernel/save_mac.h"
#include "native/kernel/xc_crypto.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static const struct {
    uint32_t title;
    const char *name;
} k_files[] = {
    {0x54430006u, "ups.dat"},   /* Dead or Alive 2 Ultimate */
};

static const char k_doa2u_tail[23] = "Lightning Offering Guy";   /* (its NUL too) */

static uint32_t rd32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

bool nc_save_mac_file(uint32_t title_id, const char *name)
{
    for (size_t i = 0; i < sizeof(k_files) / sizeof(k_files[0]); i++) {
        if (k_files[i].title == title_id && !strcasecmp(k_files[i].name, name)) {
            return true;
        }
    }
    return false;
}

typedef struct MacKeys {
    NcMt mt;
    NcBlowfish bf;
} MacKeys;

static void mac_keys(MacKeys *k, uint32_t seed, const uint8_t mac[6])
{
    const uint32_t key[3] = {seed, rd32(mac), mac[4] | (uint32_t)mac[5] << 8};
    nc_mt_seed(&k->mt, key, 3);
    uint8_t bk[56];
    for (int i = 0; i < 14; i++) {
        wr32(bk + 4 * i, nc_mt_next(&k->mt));
    }
    nc_bf_key(&k->bf, bk, sizeof(bk));
}

/* body (len a multiple of 8) decrypted in place; false: its end isn't the
 * profile's (not encrypted under mac). */
static bool doa2u_decrypt(MacKeys *k, uint8_t *body, size_t len, uint32_t seed, const uint8_t mac[6])
{
    mac_keys(k, seed, mac);
    for (size_t i = 0; i < len; i += 4) {
        wr32(body + i, rd32(body + i) ^ nc_mt_next(&k->mt));
    }
    for (size_t i = 0; i < len; i += 8) {
        uint32_t l = rd32(body + i), r = rd32(body + i + 4);
        nc_bf_decrypt(&k->bf, &l, &r);
        wr32(body + i, l);
        wr32(body + i + 4, r);
    }
    const size_t pad = body[0];
    return pad < 8 && len >= pad + 1 + sizeof(k_doa2u_tail) &&
           !memcmp(body + len - pad - sizeof(k_doa2u_tail), k_doa2u_tail, sizeof(k_doa2u_tail));
}

static void doa2u_encrypt(MacKeys *k, uint8_t *body, size_t len, uint32_t seed, const uint8_t mac[6])
{
    mac_keys(k, seed, mac);
    for (size_t i = 0; i < len; i += 8) {
        uint32_t l = rd32(body + i), r = rd32(body + i + 4);
        nc_bf_encrypt(&k->bf, &l, &r);
        wr32(body + i, l);
        wr32(body + i + 4, r);
    }
    for (size_t i = 0; i < len; i += 4) {
        wr32(body + i, rd32(body + i) ^ nc_mt_next(&k->mt));
    }
}

bool nc_save_mac_recrypt(uint32_t title_id, const char *name, uint8_t *d, size_t n, const uint8_t from[6],
                         const uint8_t to[6])
{
    if (!nc_save_mac_file(title_id, name) || n < 24 + 32 || (n - 24) % 8) {
        return false;
    }
    const size_t len = n - 24;
    const uint32_t seed = rd32(d + 20);
    MacKeys *k = malloc(sizeof(*k));
    uint8_t *body = malloc(len);
    bool ok = k && body;
    if (ok) {
        memcpy(body, d + 24, len);
        ok = doa2u_decrypt(k, body, len, seed, from);
    }
    if (ok) {
        doa2u_encrypt(k, body, len, seed, to);
        memcpy(d + 24, body, len);
    }
    free(body);
    free(k);
    return ok;
}

static uint8_t *load(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    if (!f) {
        return NULL;
    }
    uint8_t *d = NULL;
    long len = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (len > 0 && len <= (64 << 20) && fseek(f, 0, SEEK_SET) == 0) {
        d = malloc((size_t)len);
        if (d && fread(d, 1, (size_t)len, f) != (size_t)len) {
            free(d);
            d = NULL;
        }
    }
    fclose(f);
    *n = d ? (size_t)len : 0;
    return d;
}

/* The file whole or not at all: a new one put in its place. */
static bool store(const char *p, const uint8_t *d, size_t n)
{
    char tmp[1100];
    snprintf(tmp, sizeof(tmp), "%s.new", p);
    FILE *f = fopen(tmp, "wb");
    bool ok = f && fwrite(d, 1, n, f) == n;
    if (f) {
        ok = fflush(f) == 0 && ok;
        ok = fclose(f) == 0 && ok;
    }
    if (!ok || rename(tmp, p) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

/* One save file moved: its signature at 0 over the rest, as xbased's kernel
 * makes it (XCalculateSignature's title key zeros), locked to the console
 * or not as it was; a file it doesn't check with is left alone. */
static bool move_file(const char *p, uint32_t title, const char *name, const uint8_t from[6], const uint8_t to[6],
                      const uint8_t hd_key[16])
{
    static const uint8_t zero[16];
    size_t n = 0;
    uint8_t *d = load(p, &n);
    bool ok = d && n > 20;
    uint8_t roam[20], lock[20];
    bool locked = false;
    if (ok) {
        nc_hmac_sha1(zero, 16, d + 20, n - 20, NULL, 0, roam);
        nc_hmac_sha1(hd_key, 16, roam, 20, NULL, 0, lock);
        locked = !memcmp(d, lock, 20);
        ok = locked || !memcmp(d, roam, 20);
    }
    ok = ok && nc_save_mac_recrypt(title, name, d, n, from, to);
    if (ok) {
        nc_hmac_sha1(zero, 16, d + 20, n - 20, NULL, 0, roam);
        nc_hmac_sha1(hd_key, 16, roam, 20, NULL, 0, lock);
        memcpy(d, locked ? lock : roam, 20);
        ok = store(p, d, n);
    }
    free(d);
    return ok;
}

static bool is_dir(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

int nc_save_mac_move(const char *udata, const uint8_t from[6], const uint8_t to[6], const uint8_t hd_key[16])
{
    int moved = 0;
    if (!memcmp(from, to, 6)) {
        return 0;
    }
    DIR *td = opendir(udata);
    struct dirent *te;
    while (td && (te = readdir(td))) {
        char *end;
        const uint32_t title = (uint32_t)strtoul(te->d_name, &end, 16);
        bool listed = false;
        for (size_t i = 0; i < sizeof(k_files) / sizeof(k_files[0]); i++) {
            listed |= k_files[i].title == title;
        }
        if (strlen(te->d_name) != 8 || *end || !listed) {
            continue;
        }
        char tp[700];
        snprintf(tp, sizeof(tp), "%s/%s", udata, te->d_name);
        DIR *sd = opendir(tp);
        struct dirent *se;
        while (sd && (se = readdir(sd))) {
            char sp[800];
            snprintf(sp, sizeof(sp), "%s/%s", tp, se->d_name);
            if (se->d_name[0] == '.' || !is_dir(sp)) {
                continue;
            }
            DIR *fd = opendir(sp);
            struct dirent *fe;
            while (fd && (fe = readdir(fd))) {
                char fp[1000];
                snprintf(fp, sizeof(fp), "%s/%s", sp, fe->d_name);
                if (nc_save_mac_file(title, fe->d_name) && move_file(fp, title, fe->d_name, from, to, hd_key)) {
                    moved++;
                }
            }
            if (fd) {
                closedir(fd);
            }
        }
        if (sd) {
            closedir(sd);
        }
    }
    if (td) {
        closedir(td);
    }
    return moved;
}
