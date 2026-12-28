/*
 * xbased native core — a Chihiro game's files (fatx.h).
 */
#include "native/arcade/fatx.h"
#include "native/arcade/dimm.h"
#include "native/arcade/pic.h"
#include "native/core/nc.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "native/net/share.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define HEADER 0x1000u              /* the FAT starts here */
#define MAX_FAT (1u << 20)          /* 32-bit entries for a 4 GiB volume of 16 KiB clusters */
#define ENTRY 64u

struct NcFatx {
    NcGdrom *g;
    NcDimm *d;
    uint64_t size;                  /* the image's bytes */
    uint32_t csize;                 /* a cluster's bytes */
    uint32_t root;                  /* the root folder's first cluster */
    uint64_t data;                  /* cluster 1's offset */
    uint32_t n;                     /* the FAT's entries */
    uint32_t *next;                 /* each cluster's next, 0 at a chain's end */
    uint32_t *run;                  /* clusters in a row from each one, itself included */
};

/* the FAT read from raw (its entries e bytes each) for a volume of n
 * clusters: chains' ends (and anything not a cluster) 0 */
static bool chains(NcFatx *v, const uint8_t *raw, unsigned e, uint32_t n)
{
    free(v->next);
    free(v->run);
    v->next = malloc(n * sizeof(uint32_t));
    v->run = malloc(n * sizeof(uint32_t));
    v->n = v->next && v->run ? n : 0;
    if (!v->n) {
        return false;
    }
    for (uint32_t c = 0; c < n; c++) {
        uint32_t x = e == 2 ? (uint32_t)raw[c * 2] | (uint32_t)raw[c * 2 + 1] << 8 : nc_rd32(raw + c * 4);
        const bool end = e == 2 ? x >= 0xFFF0u : x >= 0xFFFFFFF0u;
        v->next[c] = end || x < 1 || x >= n ? 0 : x;
    }
    for (uint32_t c = n; c-- > 0;) {
        v->run[c] = c + 1 < n && v->next[c] == c + 1 ? v->run[c + 1] + 1 : 1;
    }
    return true;
}

static bool entry_ok(const uint8_t *b)
{
    if (b[0] == 0xE5) {
        return true;                /* a deleted one */
    }
    if (b[0] < 1 || b[0] > 42) {
        return false;
    }
    for (unsigned i = 0; i < b[0]; i++) {
        if (b[2 + i] < 0x20 || b[2 + i] > 0x7E || b[2 + i] == '/' || b[2 + i] == '\\') {
            return false;
        }
    }
    return true;
}

int nc_fatx_list(NcFatx *v, uint32_t cluster, NcFatxEntry **out)
{
    *out = NULL;
    uint8_t *buf = malloc(v->csize);
    if (!buf) {
        return -1;
    }
    NcFatxEntry *list = NULL;
    int count = 0, cap = 0;
    bool end = false;
    for (uint32_t c = cluster, steps = 0; !end; c = v->next[c]) {
        if (c < 1 || c >= v->n || ++steps > v->n) {
            break;
        }
        if (!nc_dimm_read(v->d, v->data + (uint64_t)(c - 1) * v->csize, buf, v->csize)) {
            free(buf);
            free(list);
            return -1;
        }
        for (uint32_t at = 0; at + ENTRY <= v->csize; at += ENTRY) {
            const uint8_t *b = buf + at;
            if (b[0] == 0x00 || b[0] == 0xFF) {
                end = true;         /* the folder's last */
                break;
            }
            if (b[0] == 0xE5 || !entry_ok(b)) {
                continue;
            }
            if (count == cap) {
                cap = cap ? cap * 2 : 32;
                NcFatxEntry *l = realloc(list, (size_t)cap * sizeof(*l));
                if (!l) {
                    free(buf);
                    free(list);
                    return -1;
                }
                list = l;
            }
            NcFatxEntry *e = &list[count++];
            memcpy(e->name, b + 2, b[0]);
            e->name[b[0]] = 0;
            e->dir = (b[1] & 0x10) != 0;
            e->cluster = nc_rd32(b + 44);
            e->size = e->dir ? 0 : nc_rd32(b + 48);
        }
    }
    free(buf);
    *out = list;
    return count;
}

bool nc_fatx_read(NcFatx *v, uint32_t c, uint64_t off, void *buf, size_t len)
{
    uint8_t *p = buf;
    uint64_t skip = off / v->csize;
    uint32_t in = (uint32_t)(off % v->csize);
    for (uint32_t steps = 0; len;) {
        if (c < 1 || c >= v->n || ++steps > v->n) {
            return false;
        }
        if (skip >= v->run[c]) {
            skip -= v->run[c];
            c = v->next[c + v->run[c] - 1];
            continue;
        }
        c += (uint32_t)skip;
        skip = 0;
        const uint32_t left = v->run[c];        /* c and the ones after it in a row */
        uint64_t n = (uint64_t)left * v->csize - in;
        n = n > len ? len : n;
        if (!nc_dimm_read(v->d, v->data + (uint64_t)(c - 1) * v->csize + in, p, (size_t)n)) {
            return false;
        }
        p += n;
        len -= (size_t)n;
        in = 0;
        c = v->next[c + left - 1];
    }
    return true;
}

/* The FAT's size: each one in turn (a volume's, 4 KiB steps) until the
 * root folder it puts after it has the game's boot.id. */
static bool mount(NcFatx *v)
{
    uint8_t h[16];
    if (!nc_dimm_read(v->d, 0, h, sizeof(h)) || memcmp(h, "FATX", 4)) {
        return false;
    }
    v->csize = nc_rd32(h + 8) * 512u;
    v->root = nc_rd32(h + 12);
    if (v->csize < 512 || v->csize > (1u << 20) || (v->csize & (v->csize - 1)) || v->root < 1 ||
        v->size <= HEADER + v->csize) {
        return false;
    }
    uint64_t most = v->size - HEADER - v->csize;
    most = most > MAX_FAT ? MAX_FAT : most / 0x1000 * 0x1000;
    uint8_t *raw = malloc((size_t)most);
    if (!raw || !nc_dimm_read(v->d, HEADER, raw, (size_t)most)) {
        free(raw);
        return false;
    }
    bool found = false;
    for (uint32_t fat = 0x1000; fat <= most && !found; fat += 0x1000) {
        /* 16-bit entries for up to 65520 clusters (a FAT of 128 KiB at most),
         * 32-bit past them (256 KiB and up) */
        const unsigned e = fat <= 0x20000 ? 2 : 4;
        v->data = HEADER + fat;
        const uint64_t at = v->data + (uint64_t)(v->root - 1) * v->csize;
        uint8_t first[ENTRY];
        if (at + ENTRY > v->size || !nc_dimm_read(v->d, at, first, sizeof(first)) || !entry_ok(first) ||
            !chains(v, raw, e, fat / e)) {
            continue;
        }
        NcFatxEntry *l;
        const int n = nc_fatx_list(v, v->root, &l);
        for (int i = 0; i < n && !found; i++) {
            found = !l[i].dir && !strcasecmp(l[i].name, "boot.id");
        }
        free(l);
        if (found) {
            nc_log("xbased-native", "disc: FATX, %u KiB clusters, %u-bit FAT of %u, clusters from +0x%llx",
                   v->csize >> 10, e * 8, v->n, (unsigned long long)v->data);
        }
    }
    free(raw);
    return found;
}

bool nc_fatx_image_name(const char *path)
{
    const char *dot = strrchr(path, '.');
    if (!dot || strcasecmp(dot, ".bin")) {
        return false;
    }
    const int fd = open(path, O_RDONLY | O_BINARY);
    char magic[4];
    const bool fatx = fd >= 0 && pread(fd, magic, 4, 0) == 4 && !memcmp(magic, "FATX", 4);
    if (fd >= 0) {
        close(fd);
    }
    return fatx;
}

/* an image already decrypted: its volume as the file has it */
static NcFatx *open_image(const char *path)
{
    NcDimm *d = nc_dimm_open_file(open(path, O_RDONLY | O_BINARY));
    NcFatx *v = d ? calloc(1, sizeof(*v)) : NULL;
    if (!v) {
        nc_dimm_close(d);
        return NULL;
    }
    v->d = d;
    v->size = nc_dimm_size(d);
    if (!mount(v)) {
        nc_log("xbased-native", "disc: %s isn't a Chihiro game's FATX volume (no boot.id)", path);
        nc_fatx_close(v);
        return NULL;
    }
    nc_log("xbased-native", "disc: %s: the image as it is, already decrypted (%llu MiB)", path,
           (unsigned long long)(v->size >> 20));
    return v;
}

NcFatx *nc_fatx_open_gdrom(const char *path)
{
    if (nc_fatx_image_name(path)) {
        return open_image(path);
    }
    NcGdrom *g = nc_gdrom_open(path);
    if (!g) {
        return NULL;
    }
    NcArcKey k;
    const int r = nc_arc_key(path, g, &k);
    NcDimm *d = r == NC_ARC_KEY_OK ? nc_dimm_open(g, &k) : NULL;
    NcFatx *v = d ? calloc(1, sizeof(*v)) : NULL;
    if (!v) {
        nc_log("xbased-native", "disc: %s: %s", path,
               r == NC_ARC_KEY_NONE    ? "no key beside it (the game's MAME zip)"
               : r == NC_ARC_KEY_OTHER ? "the MAME files beside it are another game's"
                                       : "out of memory");
        if (d) {
            nc_dimm_close(d);
        }
        nc_gdrom_close(g);
        return NULL;
    }
    v->g = g;
    v->d = d;
    v->size = nc_dimm_size(d);
    if (!mount(v)) {
        nc_log("xbased-native", "disc: %s: its image (%s) isn't a game's FATX volume", path, k.image.name);
        nc_fatx_close(v);
        return NULL;
    }
    nc_log("xbased-native", "disc: %s: the image %s (%llu MiB), key from %s", path, k.image.name,
           (unsigned long long)(v->size >> 20), k.from);
    return v;
}

uint64_t nc_fatx_size(const NcFatx *v)
{
    return v->size;
}

void nc_fatx_close(NcFatx *v)
{
    if (!v) {
        return;
    }
    nc_dimm_close(v->d);
    nc_gdrom_close(v->g);
    free(v->next);
    free(v->run);
    free(v);
}

uint32_t nc_fatx_root(const NcFatx *v)
{
    return v->root;
}
