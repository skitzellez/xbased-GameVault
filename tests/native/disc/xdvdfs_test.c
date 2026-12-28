/*
 * Host test of the XDVDFS reader's directory walk (native/core/xdvdfs.c,
 * nc_disc_dir_each) on tables as a disc has them and as a damaged or crafted
 * image may: a list-shaped tree, links that loop, entries that overlap.
 * A disc image comes from outside: no table may make the walk write past its
 * own memory or run for ever. Built with the address sanitizer where the
 * compiler has it (tools/native/host-tests.sh), which is what catches a
 * write past the walk's stack.
 *
 *   clang -O1 -g -fsanitize=address -I<repo> tests/native/disc/xdvdfs_test.c native/core/xdvdfs.c -o xdvdfs_test
 */
#include "native/core/xdvdfs.h"
#include "native/core/ram_image.h"
#include "native/core/chd_image.h"
#include "native/core/fold_image.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef O_BINARY
#define O_BINARY 0
#endif

/* what xdvdfs.c links to, not used by the walk */
void nc_log(const char *tag, const char *fmt, ...)
{
    (void)tag;
    (void)fmt;
}
bool nc_chd_attach(int fd) { (void)fd; return false; }
bool nc_nbd_attach(int fd) { (void)fd; return false; }
void nc_nbd_detach(int fd) { (void)fd; }
bool nc_nbd_is(int fd) { (void)fd; return false; }
bool nc_nbd_read(int fd, void *buf, size_t len, uint64_t off) { (void)fd; (void)buf; (void)len; (void)off; return false; }
void nc_chd_detach(int fd) { (void)fd; }
bool nc_chd_is(int fd) { (void)fd; return false; }
bool nc_chd_read(int fd, void *buf, size_t len, uint64_t off) { (void)fd; (void)buf; (void)len; (void)off; return false; }
uint64_t nc_chd_size(int fd) { (void)fd; return 0; }
uint64_t nc_nbd_size(int fd) { (void)fd; return 0; }
bool nc_ram_image_wanted(void) { return false; }
static unsigned g_reads;     /* of the image (each asks here first) */
bool nc_ram_image_read(int fd, void *buf, size_t len, uint64_t off) { (void)fd; (void)buf; (void)len; (void)off; g_reads++; return false; }
void *nc_chd_reader_open(int fd) { (void)fd; return NULL; }
bool nc_chd_reader_read(void *r, void *buf, size_t len, uint64_t off) { (void)r; (void)buf; (void)len; (void)off; return false; }
void nc_chd_reader_close(void *r) { (void)r; }
void nc_ram_image_load(int fd, const NcRamPart *parts, size_t n, const NcRamSource *src) { (void)fd; (void)parts; (void)n; (void)src; }
void nc_ram_image_detach(int fd) { (void)fd; }
bool nc_fold_attach(int fd) { (void)fd; return false; }
void nc_fold_detach(int fd) { (void)fd; }
bool nc_fold_is(int fd) { (void)fd; return false; }
bool nc_fold_file_at(int fd, uint64_t off, uint64_t *start, uint64_t *end) { (void)fd; (void)off; (void)start; (void)end; return false; }
bool nc_fold_fd_path(int fd, char *out, size_t cap) { (void)fd; (void)out; (void)cap; return false; }
bool nc_fold_read(int fd, void *buf, size_t len, uint64_t off) { (void)fd; (void)buf; (void)len; (void)off; return false; }

static int g_fail;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                                       \
            g_fail++;                                                                                                  \
        }                                                                                                              \
    } while (0)

static void w16(uint8_t *p, unsigned v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/* An entry at off: links in dwords, a one-letter name and its number. */
static uint32_t put(uint8_t *dir, uint32_t off, unsigned left, unsigned right, const char *name)
{
    const size_t n = strlen(name);
    w16(dir + off, left);
    w16(dir + off + 2, right);
    memset(dir + off + 4, 0, 8);
    dir[off + 12] = 0x20;
    dir[off + 13] = (uint8_t)n;
    memcpy(dir + off + 14, name, n);
    return (uint32_t)((off + 14 + n + 3) & ~3u);
}

typedef struct {
    unsigned n;
    char names[64][16];
} Seen;

static bool collect(void *ctx, const uint8_t *e)
{
    Seen *s = ctx;
    if (s->n < 64) {
        memcpy(s->names[s->n], e + 14, e[13] < 15 ? e[13] : 15);
        s->names[s->n][e[13] < 15 ? e[13] : 15] = 0;
    }
    s->n++;
    return false;
}

static bool count(void *ctx, const uint8_t *e)
{
    (void)e;
    ++*(unsigned *)ctx;
    return false;
}

/* a tree as a disc has it: B at the root, A to its left, C to its right */
static void test_tree(void)
{
    uint8_t dir[2048];
    memset(dir, 0xFF, sizeof(dir));
    uint32_t a = put(dir, 0, 0, 0, "B");
    uint32_t c = put(dir, a, 0, 0, "A");
    put(dir, c, 0, 0, "C");
    w16(dir + 0, a / 4);
    w16(dir + 2, c / 4);
    Seen s = {0};
    CHECK(!nc_disc_dir_each(dir, sizeof(dir), collect, &s));
    CHECK(s.n == 3);
    CHECK(!strcmp(s.names[0], "A") && !strcmp(s.names[1], "B") && !strcmp(s.names[2], "C"));
    printf("%s tree in order\n", s.n == 3 ? "PASS" : "FAIL");
}

/* a tree an image tool left a list: every entry the next one's left child */
static void test_list(void)
{
    enum { N = 300 };
    static uint8_t dir[N * 20 + 2048];
    memset(dir, 0xFF, sizeof(dir));
    uint32_t off = 0;
    for (unsigned i = 0; i < N; i++) {
        char name[8];
        snprintf(name, sizeof(name), "F%03u", i);
        /* entries don't cross a sector's end */
        if (2048 - off % 2048 < 20) {
            off = (off / 2048 + 1) * 2048;
        }
        const uint32_t next = put(dir, off, 0, 0, name);
        uint32_t at = next;
        if (2048 - at % 2048 < 20) {
            at = (at / 2048 + 1) * 2048;
        }
        if (i + 1 < N) {
            w16(dir + off, at / 4);
        }
        off = next;
    }
    unsigned n = 0;
    CHECK(!nc_disc_dir_each(dir, off, count, &n));
    CHECK(n == N);
    printf("%s a list-shaped tree, %u deep\n", n == N ? "PASS" : "FAIL", (unsigned)N);
}

/* links that loop: each entry once, and an end */
static void test_loop(void)
{
    uint8_t dir[2048];
    memset(dir, 0xFF, sizeof(dir));
    uint32_t b = put(dir, 0, 0, 0, "A");
    put(dir, b, 0, 0, "B");
    w16(dir + 0, b / 4);        /* A's left is B */
    w16(dir + b, 0);            /* B has none... */
    w16(dir + b + 2, b / 4);    /* ...and its right is itself */
    unsigned n = 0;
    CHECK(!nc_disc_dir_each(dir, sizeof(dir), count, &n));
    CHECK(n == 2);
    printf("%s links that loop\n", n == 2 ? "PASS" : "FAIL");
}

/* Entries that overlap, one every 4 bytes, each the next one's left child:
 * four times the entries a table of whole ones holds. The walk's stack was
 * sized for whole entries and this chain wrote past it. An entry's name
 * length (its byte 13) is the high byte of the left link three slots on, so
 * the chain starts where the links are 256 or more. */
static void test_overlap(void)
{
    enum { SIZE = 0x10000 };
    uint8_t *dir = calloc(1, SIZE);
    const unsigned first = 256, last = (SIZE - 14 - 255) / 4 - 4;
    for (unsigned s = first; s <= last + 3; s++) {
        w16(dir + 4 * s, s + 1);
    }
    w16(dir + 4 * last, 0);     /* the chain's end */
    w16(dir + 0, first);        /* the root's left: the chain */
    dir[13] = 1;                /* the root's own name length */
    unsigned n = 0;
    CHECK(!nc_disc_dir_each(dir, SIZE, count, &n));
    /* the chain's slots once each (but its last three, whose name length is the cut link's high byte):
     * more than three times the whole entries the table could hold */
    const unsigned whole = SIZE / 14;
    CHECK(n > 3 * whole && n <= SIZE / 4);
    printf("%s overlapping entries: %u seen where %u whole ones fit\n", n > 3 * whole && n <= SIZE / 4 ? "PASS" : "FAIL",
           n, whole);
    free(dir);
}

/* ---- the overlay's renamed files (nc_disc_overlay_rename, #661) ----
 * A disc image made here: the root with doa2.txt ("doa1"), Doa1.xbe and a
 * folder media holding a.bin. */
#define SEC 2048u

static void w32(uint8_t *p, uint32_t v)
{
    w16(p, v & 0xFFFF);
    w16(p + 2, v >> 16);
}

/* an entry at off whose right link is the next one (0: the last) */
static uint32_t put_file_entry(uint8_t *dir, uint32_t off, bool last, uint32_t sector, uint32_t size, uint8_t attr,
                               const char *name)
{
    const size_t n = strlen(name);
    const uint32_t next = (uint32_t)((off + 14 + n + 3) & ~3u);
    w16(dir + off, 0);
    w16(dir + off + 2, last ? 0 : next / 4);
    w32(dir + off + 4, sector);
    w32(dir + off + 8, size);
    dir[off + 12] = attr;
    dir[off + 13] = (uint8_t)n;
    memcpy(dir + off + 14, name, n);
    return next;
}

static char g_iso[600], g_host[600];

static bool make_image(void)
{
    const char *tmp = getenv("TMP");
    snprintf(g_iso, sizeof(g_iso), "%s/xdvdfs_test_%d.iso", tmp && tmp[0] ? tmp : ".", (int)getpid());
    snprintf(g_host, sizeof(g_host), "%s/xdvdfs_test_%d.mod", tmp && tmp[0] ? tmp : ".", (int)getpid());
    static uint8_t img[39 * SEC];
    static const char magic[] = "MICROSOFT*XBOX*MEDIA";
    memset(img, 0, sizeof(img));
    uint8_t *vd = img + 32 * SEC;
    memcpy(vd, magic, 20);
    memcpy(vd + 0x7EC, magic, 20);
    w32(vd + 20, 33);
    w32(vd + 24, SEC);
    uint8_t *root = img + 33 * SEC;
    memset(root, 0xFF, SEC);
    uint32_t off = put_file_entry(root, 0, false, 34, 4, 0x20, "doa2.txt");
    off = put_file_entry(root, off, false, 35, 6, 0x20, "Doa1.xbe");
    put_file_entry(root, off, true, 36, SEC, 0x10, "media");
    memcpy(img + 34 * SEC, "doa1", 4);
    memcpy(img + 35 * SEC, "XBEH!!", 6);
    uint8_t *media = img + 36 * SEC;
    memset(media, 0xFF, SEC);
    put_file_entry(media, 0, true, 37, 3, 0x20, "a.bin");
    memcpy(img + 37 * SEC, "abc", 3);
    const int fd = open(g_iso, O_CREAT | O_TRUNC | O_WRONLY | O_BINARY, 0666);
    const bool ok = fd >= 0 && write(fd, img, sizeof(img)) == (ssize_t)sizeof(img);
    if (fd >= 0) {
        close(fd);
    }
    FILE *fp = fopen(g_host, "wb");
    const bool host = fp && fwrite("mod!!", 1, 5, fp) == 5;
    if (fp) {
        fclose(fp);
    }
    return ok && host;
}

static bool open_image(NcDisc *d)
{
    const int fd = open(g_iso, O_RDONLY | O_BINARY);
    if (fd < 0 || !nc_disc_open(d, fd)) {
        if (fd >= 0) {
            close(fd);
        }
        return false;
    }
    return true;
}

typedef struct {
    unsigned n;
    char name[8][32];
    uint32_t size[8];
    bool gone[8];
} OvSeen;

static void ov_seen(void *ctx, const char *name, uint32_t size, bool is_dir, bool gone)
{
    OvSeen *s = ctx;
    (void)is_dir;
    if (s->n < 8) {
        snprintf(s->name[s->n], sizeof(s->name[0]), "%s", name);
        s->size[s->n] = size;
        s->gone[s->n++] = gone;
    }
}

static void test_rename(void)
{
    CHECK(make_image());
    NcDisc d;
    NcDiscFile f;
    char buf[8] = {0};
    CHECK(open_image(&d));
    /* the disc as it is, no overlay made by refused renames */
    CHECK(nc_disc_find(&d, "doa2.txt", &f) && f.sector == 34 && f.size == 4);
    CHECK(!nc_disc_find(&d, "doa1.txt", &f));
    CHECK(!nc_disc_overlay_rename(&d, "doa3.txt", "doa1.txt"));        /* not on the disc */
    CHECK(!nc_disc_overlay_rename(&d, "doa2.txt", "Doa1.xbe"));        /* the disc has it */
    CHECK(!nc_disc_overlay_rename(&d, "media", "media2"));             /* a folder */
    CHECK(!nc_disc_overlay_rename(&d, "doa2.txt", "media\\doa1.txt"));  /* another folder */
    CHECK(!nc_disc_overlay_rename(&d, "doa2.txt", "doa2.TXT"));        /* the same name */
    CHECK(d.ov == NULL);
    /* doa2.txt as doa1.txt: found by any spelling, read as the disc's, the other name gone */
    CHECK(nc_disc_overlay_rename(&d, "\\doa2.txt", "doa1.txt"));
    nc_disc_overlay_seal(&d);
    CHECK(!nc_disc_overlay_rename(&d, "Doa1.xbe", "doa3.xbe"));        /* sealed */
    CHECK(nc_disc_find(&d, "doa1.txt", &f) && f.sector == 34 && f.size == 4 && !(f.attr & 0x10));
    CHECK(nc_disc_find(&d, "\\DOA1.TXT", &f) && f.sector == 34);
    CHECK(nc_disc_read(&d, &f, 0, buf, 4) && !memcmp(buf, "doa1", 4));
    CHECK(nc_disc_read_file(&d, &f, 0, buf, 4) && !memcmp(buf, "doa1", 4));
    CHECK(!nc_disc_find(&d, "doa2.txt", &f));
    CHECK(!nc_disc_find(&d, "/DOA2.txt", &f));
    CHECK(nc_disc_find_orig(&d, "doa2.txt", &f) && f.sector == 34);  /* the disc's own, for savestates */
    CHECK(nc_disc_find(&d, "Doa1.xbe", &f) && f.size == 6);
    CHECK(nc_disc_find(&d, "media\\a.bin", &f) && f.size == 3);
    OvSeen s = {0};
    nc_disc_overlay_list(&d, "", ov_seen, &s);
    CHECK(s.n == 2);
    CHECK(s.n == 2 && !strcmp(s.name[0], "doa1.txt") && s.size[0] == 4 && !s.gone[0]);
    CHECK(s.n == 2 && !strcmp(s.name[1], "doa2.txt") && s.gone[1]);
    memset(&s, 0, sizeof(s));
    nc_disc_overlay_list(&d, "media", ov_seen, &s);
    CHECK(s.n == 0);
    nc_disc_close(&d);

    /* a mod's file at the new name, added after it, is what shows */
    CHECK(open_image(&d));
    CHECK(nc_disc_overlay_rename(&d, "doa2.txt", "doa1.txt"));
    CHECK(nc_disc_overlay_file(&d, "doa1.txt", g_host));
    nc_disc_overlay_seal(&d);
    CHECK(nc_disc_find(&d, "doa1.txt", &f) && f.sector >= NC_DISC_OVERLAY && f.size == 5);
    CHECK(nc_disc_read(&d, &f, 0, buf, 5) && !memcmp(buf, "mod!!", 5));
    CHECK(!nc_disc_find(&d, "doa2.txt", &f));
    nc_disc_close(&d);

    /* a mod's file at the old name, added after it, takes its place again */
    CHECK(open_image(&d));
    CHECK(nc_disc_overlay_rename(&d, "doa2.txt", "doa1.txt"));
    CHECK(nc_disc_overlay_file(&d, "doa2.txt", g_host));
    nc_disc_overlay_seal(&d);
    CHECK(nc_disc_find(&d, "doa2.txt", &f) && f.size == 5);
    CHECK(nc_disc_find(&d, "doa1.txt", &f) && f.sector == 34);
    nc_disc_close(&d);

    /* the disc alone: no overlay, a seal does nothing */
    CHECK(open_image(&d));
    nc_disc_overlay_seal(&d);
    CHECK(d.ov == NULL && nc_disc_find(&d, "doa2.txt", &f) && !nc_disc_find(&d, "doa1.txt", &f));
    nc_disc_close(&d);
    unlink(g_iso);
    unlink(g_host);
    printf("%s renamed disc files\n", g_fail ? "FAIL?" : "PASS");
}

/* each folder's table read once, however many files are opened by their path */
static void test_folders(void)
{
    const int was = g_fail;
    static uint8_t table[SEC];
    CHECK(make_image());
    NcDisc d;
    NcDiscFile f;
    CHECK(open_image(&d));
    g_reads = 0;
    CHECK(nc_disc_find(&d, "media\\a.bin", &f) && f.sector == 37);
    CHECK(g_reads == 2);                /* the root's and media's */
    CHECK(nc_disc_find(&d, "media\\a.bin", &f) && nc_disc_find(&d, "Doa1.xbe", &f));
    CHECK(!nc_disc_find(&d, "media\\b.bin", &f) && !nc_disc_find(&d, "none\\a.bin", &f));
    /* a folder listed: the same table */
    CHECK(nc_disc_find(&d, "media", &f) && (f.attr & 0x10) && f.size == SEC);
    CHECK(nc_disc_read_file(&d, &f, 0, table, SEC));
    unsigned n = 0;
    CHECK(!nc_disc_dir_each(table, SEC, count, &n) && n == 1 && !memcmp(table + 14, "a.bin", 5));
    CHECK(g_reads == 2);
    /* a part of it, and a file's bytes: from the image */
    CHECK(nc_disc_read_file(&d, &f, 14, table, 5) && !memcmp(table, "a.bin", 5) && g_reads == 3);
    CHECK(nc_disc_find(&d, "doa2.txt", &f) && nc_disc_read_file(&d, &f, 0, table, 4) && !memcmp(table, "doa1", 4));
    CHECK(g_reads == 4);
    nc_disc_close(&d);
    CHECK(d.folders == NULL);
    /* another disc's are its own */
    CHECK(open_image(&d));
    g_reads = 0;
    CHECK(nc_disc_find(&d, "Doa1.xbe", &f) && g_reads == 1);
    /* the others read ahead, one at a time, then none left: a file's found with none more */
    CHECK(nc_disc_folder_ahead(&d) && g_reads == 2 && !nc_disc_folder_ahead(&d) && g_reads == 2);
    CHECK(nc_disc_find(&d, "media\\a.bin", &f) && f.sector == 37 && g_reads == 2);
    nc_disc_close(&d);
    /* from the root, nothing opened before */
    CHECK(open_image(&d));
    g_reads = 0;
    CHECK(nc_disc_folder_ahead(&d) && nc_disc_folder_ahead(&d) && !nc_disc_folder_ahead(&d) && g_reads == 2);
    nc_disc_close(&d);
    unlink(g_iso);
    unlink(g_host);
    printf("%s each folder's table read once\n", g_fail == was ? "PASS" : "FAIL");
}

int main(void)
{
    test_tree();
    test_list();
    test_loop();
    test_overlap();
    test_rename();
    test_folders();
    printf(g_fail ? "%d checks failed\n" : "all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
