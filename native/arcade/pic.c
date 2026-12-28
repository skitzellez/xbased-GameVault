/*
 * xbased native core — a Chihiro game's key (pic.h).
 *
 * The chip's dump as MAME's naomigd.cpp reads it: in the 80 bytes it
 * calls .data, the key's top 7 bytes at 0x31 and its low one at 0x29, the
 * loader's name at 33 (7 characters) and 25 (7 more); in the whole chip's
 * 16 KiB, a byte every other one from 0x780 (key), 0x7A0 (its low byte),
 * 0x7C0 and 0x7E0 (the name). A zip's entries found by its central
 * directory, the small ones read whole (stored or deflated).
 */
#include "native/arcade/pic.h"
#include "native/core/nc.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "native/net/share.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define PIC_DATA 0x50
#define PIC_FULL 0x4000

static bool ends_with(const char *s, const char *tail)
{
    const size_t n = strlen(s), t = strlen(tail);
    if (n < t) {
        return false;
    }
    for (size_t i = 0; i < t; i++) {
        if (tolower((unsigned char)s[n - t + i]) != tail[i]) {
            return false;
        }
    }
    return true;
}

static bool pic_size(uint32_t n)
{
    return n == PIC_DATA || (n >= PIC_FULL && n <= PIC_FULL + 0x100);
}

bool nc_arc_key_from(NcGdrom *g, const uint8_t *pic, size_t len, NcArcKey *out)
{
    char name[16] = "";
    uint8_t key[8];
    if (len >= PIC_FULL) {
        if (pic[0x6EE]) {
            return false;   /* a network board's chip (its game on a DVD's ROM folder): not a GD-ROM's */
        }
        for (int i = 0; i < 7; i++) {
            name[i] = (char)pic[0x7C0 + i * 2];
            name[i + 7] = (char)pic[0x7E0 + i * 2];
            key[i] = pic[0x780 + i * 2];
        }
        key[7] = pic[0x7A0];
    } else if (len >= PIC_DATA) {
        memcpy(name, pic + 33, 7);
        memcpy(name + 7, pic + 25, 7);
        memcpy(key, pic + 0x31, 7);
        key[7] = pic[0x29];
    } else {
        return false;
    }
    name[14] = 0;
    /* the loader: the name whole, else its first 7 characters (the second
     * half's empty for the names that fit) */
    NcGdromFile loader;
    bool found = nc_gdrom_find(g, name, &loader);
    if (!found && strlen(name) > 7) {
        name[7] = 0;
        found = nc_gdrom_find(g, name, &loader);
    }
    uint8_t s[2048];
    if (!found || loader.size != 0x100 || !nc_gdrom_read(g, loader.lba, 1, s)) {
        return false;
    }
    char image[33];
    memcpy(image, s + 0xC0, 32);
    image[32] = 0;
    NcGdromFile img;
    if (!image[0] || !nc_gdrom_find(g, image, &img)) {
        return false;
    }
    memcpy(out->key, key, sizeof(key));
    out->loader = loader;
    out->image = img;
    return true;
}

/* ------------------------------------------------------------ zips */

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* entry at local header off: its bytes (len of them), stored or deflated */
static uint8_t *zip_entry(int fd, uint32_t off, int method, uint32_t csize, uint32_t len)
{
    uint8_t h[30];
    if (pread(fd, h, sizeof(h), off) != (ssize_t)sizeof(h) || rd32(h) != 0x04034B50 || csize > (1u << 20)) {
        return NULL;
    }
    const uint64_t at = (uint64_t)off + 30 + rd16(h + 26) + rd16(h + 28);
    uint8_t *c = malloc(csize ? csize : 1), *out = malloc(len);
    bool ok = c && out && pread(fd, c, csize, (int64_t)at) == (ssize_t)csize;
    if (ok && method == 0) {
        ok = csize == len;
        if (ok) {
            memcpy(out, c, len);
        }
    } else if (ok && method == 8) {
        z_stream z;
        memset(&z, 0, sizeof(z));
        ok = inflateInit2(&z, -MAX_WBITS) == Z_OK;
        if (ok) {
            z.next_in = c;
            z.avail_in = csize;
            z.next_out = out;
            z.avail_out = len;
            ok = inflate(&z, Z_FINISH) == Z_STREAM_END && z.total_out == len;
            inflateEnd(&z);
        }
    } else {
        ok = false;
    }
    free(c);
    if (!ok) {
        free(out);
        return NULL;
    }
    return out;
}

/* a zip's chip dumps against g; *seen counts those found */
static bool try_zip(const char *path, NcGdrom *g, NcArcKey *out, int *seen)
{
    const int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    bool found = false;
    enum { TAIL = 22 + 65535 };     /* the record and the longest comment */
    uint8_t *tail = malloc(TAIL);
    const uint64_t size = fstat(fd, &st) == 0 ? (uint64_t)st.st_size : 0;
    const size_t tn = size < TAIL ? (size_t)size : TAIL;
    if (tail && tn >= 22 && pread(fd, tail, tn, (int64_t)(size - tn)) == (ssize_t)tn) {
        /* the end of central directory record, its comment after it */
        for (size_t i = tn - 22 + 1; i-- > 0 && !found;) {
            if (rd32(tail + i) != 0x06054B50) {
                continue;
            }
            const uint32_t cn = rd32(tail + i + 12), co = rd32(tail + i + 16);
            uint8_t *cd = cn && cn <= (4u << 20) && (uint64_t)co + cn <= size ? malloc(cn) : NULL;
            if (cd && pread(fd, cd, cn, co) == (ssize_t)cn) {
                for (uint32_t p = 0; p + 46 <= cn && rd32(cd + p) == 0x02014B50 && !found;) {
                    const uint32_t nl = rd16(cd + p + 28), el = rd16(cd + p + 30), cl = rd16(cd + p + 32);
                    if (p + 46 + nl > cn) {
                        break;
                    }
                    char name[256];
                    snprintf(name, sizeof(name), "%.*s", (int)nl, (const char *)cd + p + 46);
                    const uint32_t len = rd32(cd + p + 24);
                    if ((ends_with(name, ".pic") || ends_with(name, ".data")) && pic_size(len)) {
                        uint8_t *d = zip_entry(fd, rd32(cd + p + 42), rd16(cd + p + 10), rd32(cd + p + 20), len);
                        if (d) {
                            ++*seen;
                            found = nc_arc_key_from(g, d, len, out);
                            free(d);
                        }
                    }
                    p += 46 + nl + el + cl;
                }
            }
            free(cd);
            break;
        }
    }
    free(tail);
    close(fd);
    return found;
}

static bool try_loose(const char *path, NcGdrom *g, NcArcKey *out, int *seen)
{
    FILE *f = fopen(path, "rb");
    uint8_t b[PIC_FULL + 0x100];
    const size_t n = f ? fread(b, 1, sizeof(b), f) : 0;
    if (f) {
        fclose(f);
    }
    if (!pic_size((uint32_t)n)) {
        return false;
    }
    ++*seen;
    return nc_arc_key_from(g, b, n, out);
}

static bool try_dir(const char *dir, NcGdrom *g, NcArcKey *out, int *seen)
{
    DIR *d = opendir(dir[0] ? dir : ".");
    if (!d) {
        return false;
    }
    bool found = false;
    for (struct dirent *de; !found && (de = readdir(d));) {
        const char *n = de->d_name;
        const bool zip = ends_with(n, ".zip"), loose = ends_with(n, ".pic") || ends_with(n, ".data");
        if (!zip && !loose) {
            continue;
        }
        char p[1300];
        snprintf(p, sizeof(p), "%s%s", dir, n);
        found = zip ? try_zip(p, g, out, seen) : try_loose(p, g, out, seen);
        if (found) {
            snprintf(out->from, sizeof(out->from), "%s", p);
        }
    }
    closedir(d);
    return found;
}

int nc_arc_key(const char *path, NcGdrom *g, NcArcKey *out)
{
    memset(out, 0, sizeof(*out));
    char dir[1100];
    snprintf(dir, sizeof(dir), "%s", path);
    int seen = 0;
    /* its folder, then the one above */
    for (int up = 0; up < 2; up++) {
        char *s1 = strrchr(dir, '/'), *s2 = strrchr(dir, '\\'), *sl = s1 > s2 ? s1 : s2;
        if (!sl) {
            break;
        }
        sl[1] = 0;
        if (try_dir(dir, g, out, &seen)) {
            return NC_ARC_KEY_OK;
        }
        sl[0] = 0;  /* the folder's own name off: its parent next */
    }
    return seen ? NC_ARC_KEY_OTHER : NC_ARC_KEY_NONE;
}
