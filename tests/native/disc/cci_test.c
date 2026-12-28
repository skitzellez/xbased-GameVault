/*
 * Host test of the CCI reader (native/core/cci_image.c) under the disc's
 * reads (native/core/xdvdfs.c): an image made here, written as a CCI (its
 * sectors LZ4 blocks or kept as they are) whole and split in three, reads
 * back byte for byte at any offset and length, past its end as zeros; LZ4
 * blocks that overlap themselves decode, damaged ones and damaged indexes
 * are refused without reading past memory (the address sanitizer,
 * tools/native/host-tests.sh).
 */
#include "native/core/cci_image.h"
#include "native/core/fold_image.h"
#include "native/core/ram_image.h"
#include "native/core/xdvdfs.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef O_BINARY
#define O_BINARY 0
#endif

/* what xdvdfs.c and cci_image.c link to (the arcade's and GDOX's in tests/native/stubs.c) */
void nc_log(const char *tag, const char *fmt, ...)
{
    (void)tag;
    (void)fmt;
}
static char g_open_path[700];     /* the path the next descriptor names */
bool nc_fold_fd_path(int fd, char *out, size_t cap)
{
    (void)fd;
    snprintf(out, cap, "%s", g_open_path);
    return g_open_path[0] != 0;
}
bool nc_fold_is(int fd) { (void)fd; return false; }
bool nc_fold_file_at(int fd, uint64_t off, uint64_t *start, uint64_t *end) { (void)fd; (void)off; (void)start; (void)end; return false; }
bool nc_fold_read(int fd, void *buf, size_t len, uint64_t off) { (void)fd; (void)buf; (void)len; (void)off; return false; }
bool nc_fold_attach(int fd) { (void)fd; return false; }
void nc_fold_detach(int fd) { (void)fd; }
bool nc_chd_attach(int fd) { (void)fd; return false; }
void nc_chd_detach(int fd) { (void)fd; }
bool nc_chd_is(int fd) { (void)fd; return false; }
bool nc_chd_read(int fd, void *buf, size_t len, uint64_t off) { (void)fd; (void)buf; (void)len; (void)off; return false; }
uint64_t nc_chd_size(int fd) { (void)fd; return 0; }
void *nc_chd_reader_open(int fd) { (void)fd; return NULL; }
bool nc_chd_reader_read(void *r, void *buf, size_t len, uint64_t off) { (void)r; (void)buf; (void)len; (void)off; return false; }
void nc_chd_reader_close(void *r) { (void)r; }
bool nc_nbd_attach(int fd) { (void)fd; return false; }
void nc_nbd_detach(int fd) { (void)fd; }
bool nc_nbd_is(int fd) { (void)fd; return false; }
bool nc_nbd_read(int fd, void *buf, size_t len, uint64_t off) { (void)fd; (void)buf; (void)len; (void)off; return false; }
uint64_t nc_nbd_size(int fd) { (void)fd; return 0; }
bool nc_ram_image_wanted(void) { return false; }
bool nc_ram_image_read(int fd, void *buf, size_t len, uint64_t off) { (void)fd; (void)buf; (void)len; (void)off; return false; }
void nc_ram_image_load(int fd, const NcRamPart *parts, size_t n, const NcRamSource *src) { (void)fd; (void)parts; (void)n; (void)src; }
void nc_ram_image_detach(int fd) { (void)fd; }

static int g_fail;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                                       \
            g_fail++;                                                                                                  \
        }                                                                                                              \
    } while (0)

#define SEC 2048u
#define NSEC 96u

static uint32_t g_rng = 12345;
static uint32_t rnd(void)
{
    g_rng = g_rng * 1103515245u + 12345u;
    return g_rng >> 8;
}

static void w32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24);
}

static void w64(uint8_t *p, uint64_t v)
{
    w32(p, (uint32_t)v);
    w32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t r32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* A plain LZ4 block of in (greedy, as a real encoder's: the last 5 bytes
 * literals, no match starting in the last 12): its bytes */
static size_t lz4_pack(const uint8_t *in, size_t n, uint8_t *out)
{
    int32_t table[4096];
    memset(table, -1, sizeof(table));
    size_t ip = 0, anchor = 0, op = 0;
    while (n >= 13 && ip + 12 <= n) {
        const uint32_t seq = r32(in + ip), h = (seq * 2654435761u) >> 20;
        const int32_t ref = table[h];
        table[h] = (int32_t)ip;
        if (ref < 0 || ip - (size_t)ref > 65535 || r32(in + ref) != seq) {
            ip++;
            continue;
        }
        size_t ml = 4;
        while (ip + ml < n - 5 && in[ref + ml] == in[ip + ml]) {
            ml++;
        }
        const size_t lit = ip - anchor, mlx = ml - 4;
        uint8_t *tok = out + op++;
        *tok = (uint8_t)((lit < 15 ? lit : 15) << 4 | (mlx < 15 ? mlx : 15));
        if (lit >= 15) {
            size_t l = lit - 15;
            for (; l >= 255; l -= 255) {
                out[op++] = 255;
            }
            out[op++] = (uint8_t)l;
        }
        memcpy(out + op, in + anchor, lit);
        op += lit;
        out[op++] = (uint8_t)(ip - (size_t)ref);
        out[op++] = (uint8_t)((ip - (size_t)ref) >> 8);
        if (mlx >= 15) {
            size_t l = mlx - 15;
            for (; l >= 255; l -= 255) {
                out[op++] = 255;
            }
            out[op++] = (uint8_t)l;
        }
        ip += ml;
        anchor = ip;
    }
    const size_t lit = n - anchor;
    out[op++] = (uint8_t)((lit < 15 ? lit : 15) << 4);
    if (lit >= 15) {
        size_t l = lit - 15;
        for (; l >= 255; l -= 255) {
            out[op++] = 255;
        }
        out[op++] = (uint8_t)l;
    }
    memcpy(out + op, in + anchor, lit);
    return op + lit;
}

/* sectors [first, first + n) of img as a CCI at path; lz4: LZ4 blocks where
 * they come out smaller */
static bool write_cci(const char *path, const uint8_t *img, uint32_t first, uint32_t n, bool lz4)
{
    const size_t cap = 32 + (size_t)n * (SEC + 4) + ((size_t)n + 1) * 4;
    uint8_t *f = calloc(1, cap), tmp[SEC * 2];
    uint32_t *index = calloc(n + 1, 4);
    size_t pos = 32;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *s = img + (size_t)(first + i) * SEC;
        const size_t c = lz4 ? lz4_pack(s, SEC, tmp) : SEC;
        index[i] = (uint32_t)(pos >> 2);
        if (lz4 && c < SEC - 8) {
            const size_t pad = ((c + 1 + 3) & ~(size_t)3) - (c + 1);
            f[pos] = (uint8_t)pad;
            memcpy(f + pos + 1, tmp, c);
            pos += 1 + c + pad;
            index[i] |= 0x80000000u;
        } else {
            memcpy(f + pos, s, SEC);
            pos += SEC;
        }
    }
    index[n] = (uint32_t)(pos >> 2);
    memcpy(f, "CCIM", 4);
    w32(f + 4, 32);
    w64(f + 8, (uint64_t)n * SEC);
    w64(f + 16, pos);
    w32(f + 24, SEC);
    f[28] = 1;
    f[29] = 2;
    for (uint32_t i = 0; i <= n; i++) {
        w32(f + pos + (size_t)i * 4, index[i]);
    }
    const size_t total = pos + ((size_t)n + 1) * 4;
    const int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY | O_BINARY, 0666);
    const bool ok = fd >= 0 && write(fd, f, total) == (ssize_t)total;
    if (fd >= 0) {
        close(fd);
    }
    free(f);
    free(index);
    return ok;
}

/* an XDVDFS image: the volume at 32, sectors of text, runs, noise */
static void make_image(uint8_t *img)
{
    static const char magic[] = "MICROSOFT*XBOX*MEDIA";
    memset(img, 0, (size_t)NSEC * SEC);
    for (uint32_t s = 34; s < NSEC; s++) {
        uint8_t *p = img + (size_t)s * SEC;
        switch (s % 4) {
        case 0:
            for (unsigned i = 0; i < SEC; i++) {
                p[i] = (uint8_t)("xbased reads a CCI image "[i % 25]);
            }
            break;
        case 1:
            for (unsigned i = 0; i < SEC; i++) {
                p[i] = (uint8_t)rnd();      /* incompressible: kept raw */
            }
            break;
        case 2:
            memset(p, (int)s, SEC);         /* one byte over: overlapping matches */
            break;
        default:
            for (unsigned i = 0; i < SEC; i++) {
                p[i] = (uint8_t)(rnd() % 4 ? i / 7 : rnd());
            }
        }
    }
    uint8_t *vd = img + 32 * SEC;
    memcpy(vd, magic, 20);
    memcpy(vd + 0x7EC, magic, 20);
    w32(vd + 20, 33);
    w32(vd + 24, SEC);
    memset(img + 33 * SEC, 0xFF, SEC);
}

static char g_dir[600];

static bool open_disc(NcDisc *d, const char *path)
{
    snprintf(g_open_path, sizeof(g_open_path), "%s", path);
    const int fd = open(path, O_RDONLY | O_BINARY);
    if (fd < 0 || !nc_disc_open(d, fd)) {
        if (fd >= 0) {
            close(fd);
        }
        return false;
    }
    return true;
}

static void compare(NcDisc *d, const uint8_t *img)
{
    CHECK(nc_disc_image_size(d) == (uint64_t)NSEC * SEC);
    uint8_t *buf = malloc((size_t)NSEC * SEC + 4096);
    CHECK(nc_disc_image_read(d, 0, buf, (size_t)NSEC * SEC));
    CHECK(!memcmp(buf, img, (size_t)NSEC * SEC));
    for (int i = 0; i < 400; i++) {
        const uint64_t off = rnd() % ((uint64_t)NSEC * SEC);
        size_t len = 1 + rnd() % (SEC * 5);
        if (off + len > (uint64_t)NSEC * SEC) {
            len = (size_t)((uint64_t)NSEC * SEC - off);
        }
        memset(buf, 0xAA, len);
        CHECK(nc_disc_image_read(d, off, buf, len));
        if (memcmp(buf, img + off, len)) {
            printf("FAIL read at %llu, %zu bytes\n", (unsigned long long)off, len);
            g_fail++;
            break;
        }
    }
    /* across the end: the image's bytes, then zeros */
    memset(buf, 0xAA, 3 * SEC);
    CHECK(nc_disc_image_read(d, (uint64_t)(NSEC - 1) * SEC + 100, buf, 3 * SEC));
    CHECK(!memcmp(buf, img + (size_t)(NSEC - 1) * SEC + 100, SEC - 100));
    bool zero = true;
    for (unsigned i = SEC - 100; i < 3 * SEC; i++) {
        zero &= buf[i] == 0;
    }
    CHECK(zero);
    free(buf);
}

static void test_lz4(void)
{
    uint8_t out[64];
    /* "ab", then 10 bytes from 2 back: ababababab... (a match over itself) */
    static const uint8_t over[] = {0x26, 'a', 'b', 2, 0, 0x10, 'z'};
    CHECK(nc_lz4_block_decode(over, sizeof(over), out, sizeof(out)) == 13);
    CHECK(!memcmp(out, "ababababababz", 13));
    /* refused: a match from before the start, from 0 back, cut short, too long for the room */
    static const uint8_t before[] = {0x10, 'a', 2, 0, 0x00};
    static const uint8_t zero[] = {0x10, 'a', 0, 0, 0x00};
    static const uint8_t cut[] = {0xF0, 255};
    CHECK(nc_lz4_block_decode(before, sizeof(before), out, sizeof(out)) < 0);
    CHECK(nc_lz4_block_decode(zero, sizeof(zero), out, sizeof(out)) < 0);
    CHECK(nc_lz4_block_decode(cut, sizeof(cut), out, sizeof(out)) < 0);
    CHECK(nc_lz4_block_decode(over, sizeof(over), out, 8) < 0);
    CHECK(nc_lz4_block_decode(over, 0, out, sizeof(out)) < 0);
    /* a round trip through the test's encoder, every kind of sector */
    static uint8_t img[NSEC * SEC];
    make_image(img);
    bool all = true;
    for (uint32_t s = 34; s < 40; s++) {
        uint8_t packed[SEC * 2], back[SEC];
        const size_t n = lz4_pack(img + (size_t)s * SEC, SEC, packed);
        all &= nc_lz4_block_decode(packed, n, back, SEC) == SEC && !memcmp(back, img + (size_t)s * SEC, SEC);
    }
    CHECK(all);
    printf("%s LZ4 blocks\n", g_fail ? "FAIL?" : "PASS");
}

static void test_whole(void)
{
    static uint8_t img[NSEC * SEC];
    make_image(img);
    char path[700];
    snprintf(path, sizeof(path), "%s/game.cci", g_dir);
    NcDisc d;
    CHECK(write_cci(path, img, 0, NSEC, true));
    CHECK(open_disc(&d, path));
    CHECK(d.root_sector == 33);
    compare(&d, img);
    nc_disc_close(&d);
    /* every sector raw */
    CHECK(write_cci(path, img, 0, NSEC, false));
    CHECK(open_disc(&d, path));
    compare(&d, img);
    nc_disc_close(&d);
    unlink(path);
    printf("%s whole CCI\n", g_fail ? "FAIL?" : "PASS");
}

static void test_split(void)
{
    static uint8_t img[NSEC * SEC];
    make_image(img);
    char p1[700], p2[700], p3[700];
    snprintf(p1, sizeof(p1), "%s/disc.1.cci", g_dir);
    snprintf(p2, sizeof(p2), "%s/disc.2.cci", g_dir);
    snprintf(p3, sizeof(p3), "%s/disc.3.cci", g_dir);
    CHECK(write_cci(p1, img, 0, 37, true));
    CHECK(write_cci(p2, img, 37, 40, true));
    CHECK(write_cci(p3, img, 77, NSEC - 77, true));
    NcDisc d;
    CHECK(open_disc(&d, p1));
    compare(&d, img);
    nc_disc_close(&d);
    /* opened by a later part: the same image from the first */
    CHECK(open_disc(&d, p2));
    compare(&d, img);
    nc_disc_close(&d);
    CHECK(nc_cci_later_part("x/disc.2.cci") && !nc_cci_later_part("x/disc.1.cci") &&
          !nc_cci_later_part("x/disc.cci") && !nc_cci_later_part("x/v1.2.iso"));
    {
        /* a split image's parts from its first one's name (#785) */
        char pn[64];
        CHECK(nc_cci_part_name("x/disc.1.cci", 3, pn, sizeof(pn)) && !strcmp(pn, "x/disc.3.cci"));
        CHECK(nc_cci_part_name("x/Disc.1.CCI", 2, pn, sizeof(pn)) && !strcmp(pn, "x/Disc.2.CCI"));
        CHECK(!nc_cci_part_name("x/disc.2.cci", 3, pn, sizeof(pn)));
        CHECK(!nc_cci_part_name("x/disc.cci", 2, pn, sizeof(pn)));
        CHECK(!nc_cci_part_name("x/disc.1.cci", 17, pn, sizeof(pn)) && !nc_cci_part_name("x/disc.1.cci", 2, pn, 8));
    }
    /* a part missing past the first: the first alone (no volume past it) */
    unlink(p2);
    CHECK(open_disc(&d, p1));
    CHECK(nc_disc_image_size(&d) == 37ull * SEC);
    nc_disc_close(&d);
    unlink(p1);
    unlink(p3);
    printf("%s split CCI\n", g_fail ? "FAIL?" : "PASS");
}

static void test_damaged(void)
{
    static uint8_t img[NSEC * SEC];
    make_image(img);
    char path[700];
    snprintf(path, sizeof(path), "%s/bad.cci", g_dir);
    CHECK(write_cci(path, img, 0, NSEC, true));
    int fd = open(path, O_RDWR | O_BINARY);
    uint8_t h[32], e[8];
    CHECK(pread(fd, h, 32, 0) == 32);
    const uint64_t index_off = r32(h + 16);
    /* sector 34's block: its LZ4 data made garbage */
    CHECK(pread(fd, e, 8, (off_t)(index_off + 34 * 4)) == 8);
    const uint64_t at = (uint64_t)(r32(e) & 0x7fffffffu) << 2;
    CHECK(r32(e) & 0x80000000u);
    uint8_t junk[16];
    memset(junk, 0xFF, sizeof(junk));
    CHECK(pwrite(fd, junk, sizeof(junk), (off_t)at + 1) == (ssize_t)sizeof(junk));
    close(fd);
    NcDisc d;
    uint8_t buf[SEC];
    CHECK(open_disc(&d, path));
    CHECK(!nc_disc_image_read(&d, 34ull * SEC, buf, SEC));
    CHECK(nc_disc_image_read(&d, 35ull * SEC, buf, SEC) && !memcmp(buf, img + 35 * SEC, SEC));
    nc_disc_close(&d);
    /* an index out of order: not read at all */
    fd = open(path, O_RDWR | O_BINARY);
    w32(e, 0x7ffffff0u);
    CHECK(pwrite(fd, e, 4, (off_t)(index_off + 40 * 4)) == 4);
    close(fd);
    snprintf(g_open_path, sizeof(g_open_path), "%s", path);
    fd = open(path, O_RDONLY | O_BINARY);
    CHECK(fd >= 0 && !nc_cci_attach(fd));
    close(fd);
    /* cut short: the index past the end */
    CHECK(write_cci(path, img, 0, NSEC, true));
    fd = open(path, O_RDWR | O_BINARY);
    CHECK(ftruncate(fd, (off_t)index_off) == 0);
    CHECK(!nc_cci_attach(fd));
    close(fd);
    unlink(path);
    printf("%s damaged CCI\n", g_fail ? "FAIL?" : "PASS");
}

int main(void)
{
    const char *t = getenv("TMP") ? getenv("TMP") : getenv("TEMP");
    snprintf(g_dir, sizeof(g_dir), "%s", t ? t : "/tmp");
    test_lz4();
    test_whole();
    test_split();
    test_damaged();
    printf(g_fail ? "%d checks failed\n" : "all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
