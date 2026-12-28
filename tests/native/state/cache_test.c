/*
 * Host test of the savestate's cache-drive section read as a state from
 * anywhere (native/state/cache.c, nc_cache_state_load). What the section
 * lists is created and written in the hard disk folder, with content from
 * the store beside the state: the folders and files it names have to stay
 * inside their partition's folder, and its counts inside the section. Each
 * case builds a section by hand, loads it on a hard disk folder of the
 * test's own and drives in memory (native/core/memfs.h), as the core has
 * them, and looks at what is there afterwards. Last, drives saved, changed
 * and loaded again.
 *
 * And the records of any section (native/state/state.c, nc_rec_get): what an
 * older version of one stored, the fields dropped since included.
 *
 *   clang -O1 -g -fsanitize=address -I<repo> -I<deps>/xxhash tests/native/state/cache_test.c \
 *       native/state/cache.c native/state/state.c native/core/memfs.c native/core/hostmem.c -lz -lpthread \
 *       -o cache_test
 */
#include "native/core/memfs.h"
#include "native/state/sections.h"
#include "native/state/state.h"

#include <dirent.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* what cache.c asks the core for */
static char g_root[400], g_state[480];
static unsigned g_drives;       /* the cache drives a state takes */
const char *nc_io_part_root(int part) { return part >= 3 ? NC_MEM_ROOT : g_root; }
void nc_io_cache_drives_state(void) {}
const char *nc_state_path(void) { return g_state; }
unsigned nc_io_cache_partitions(void) { return g_drives; }
void nc_log(const char *tag, const char *fmt, ...) { (void)tag; (void)fmt; }

static int g_fail;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                                       \
            g_fail++;                                                                                                  \
        }                                                                                                              \
    } while (0)

/* A record as three versions stored it: `ticks` until 3, `count` since 3, and
 * a record dropped in 2 between them. A dropped field's value reaches its
 * member: a loader that made the new one of it got 0, and every state from
 * before had its title's clock start again as it loaded. */
typedef struct Sub {
    uint16_t a;
    bool b;
} Sub;
typedef struct Rec {
    uint64_t ticks;
    Sub sub[2];
    uint32_t still;
    uint64_t count;
} Rec;

static void records(void)
{
    static const NcField k_sub[] = {{"a", offsetof(Sub, a), NC_FT_U16, 2, 1, 1, 0, NULL},
                                    {"b", offsetof(Sub, b), NC_FT_BOOL, 1, 1, 1, 0, NULL}};
    static const NcRecord k_subs = {"Sub", k_sub, 2};
    static const NcField k_f[] = {{"ticks", offsetof(Rec, ticks), NC_FT_U64, 8, 1, 1, 3, NULL},
                                  {"sub", offsetof(Rec, sub), NC_FT_REC, sizeof(Sub), 2, 1, 2, &k_subs},
                                  {"still", offsetof(Rec, still), NC_FT_U32, 4, 1, 1, 0, NULL},
                                  {"count", offsetof(Rec, count), NC_FT_U64, 8, 1, 3, 0, NULL}};
    static const NcRecord k_rec = {"Rec", k_f, 4};
    static const uint8_t v1[] = {8, 7, 6, 5, 4, 3, 2, 1, 0x34, 0x12, 1, 0x78, 0x56, 0, 0xEF, 0xBE, 0xAD, 0xDE};
    static const uint8_t v2[] = {8, 7, 6, 5, 4, 3, 2, 1, 0xEF, 0xBE, 0xAD, 0xDE};
    const int before = g_fail;
    Rec o = {.count = 9};
    NcRd r = {v1, sizeof(v1), 0, false};
    nc_rec_get(&r, &k_rec, &o, 1);
    CHECK(!r.fail && r.pos == sizeof(v1) && o.ticks == 0x0102030405060708u && o.still == 0xDEADBEEFu);
    CHECK(o.sub[0].a == 0x1234 && o.sub[0].b && o.sub[1].a == 0x5678 && !o.sub[1].b && o.count == 9);
    o = (Rec){.sub = {{7, true}}, .count = 9};
    r = (NcRd){v2, sizeof(v2), 0, false};
    nc_rec_get(&r, &k_rec, &o, 2);
    CHECK(!r.fail && r.pos == sizeof(v2) && o.ticks == 0x0102030405060708u && o.still == 0xDEADBEEFu);
    CHECK(o.sub[0].a == 7 && o.count == 9);
    /* what this version writes has none of the dropped ones, and reads back the same */
    NcBuf b = {0};
    o = (Rec){.ticks = 5, .sub = {{7, true}}, .still = 3, .count = 0x1122334455667788u};
    nc_rec_put(&b, &k_rec, &o);
    CHECK(!b.fail && b.len == 12);
    Rec n = {0};
    r = (NcRd){b.p, b.len, 0, false};
    nc_rec_get(&r, &k_rec, &n, 3);
    CHECK(!r.fail && r.pos == b.len && n.still == 3 && n.count == o.count && !n.ticks && !n.sub[0].a);
    /* cut short, it says so */
    r = (NcRd){v1, 9, 0, false};
    nc_rec_get(&r, &k_rec, &n, 1);
    CHECK(r.fail);
    nc_buf_free(&b);
    printf("%s a record's older versions, the fields dropped since included\n", g_fail == before ? "PASS" : "FAIL");
}

static bool exists(const char *fmt, ...)
{
    char p[900];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p, sizeof(p), fmt, ap);
    va_end(ap);
    struct stat st;
    return nc_fs_stat(p, &st) == 0;
}

static void remove_tree(const char *path)
{
    DIR *d = opendir(path);
    struct dirent *de;
    while (d && (de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
            continue;
        }
        char p[900];
        struct stat st;
        snprintf(p, sizeof(p), "%s/%s", path, de->d_name);
        if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
            remove_tree(p);
        } else {
            unlink(p);
        }
    }
    if (d) {
        closedir(d);
    }
    rmdir(path);
}

/* The section's bytes, as cache.def lays them out: NcCacheState { nparts },
 * then per partition NcCachePart { part, raw_len, ndirs, nfiles }, its raw
 * head, its folders (a 256-byte path each) and its files (path, size, time,
 * content hash). */
static uint8_t g_sec[1 << 16];
static size_t g_len;

static void put32(uint32_t v)
{
    memcpy(g_sec + g_len, &v, 4);
    g_len += 4;
}

static void put_path(const char *p)
{
    memset(g_sec + g_len, 0, 256);
    snprintf((char *)g_sec + g_len, 256, "%s", p);
    g_len += 256;
}

static const uint8_t k_hash[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                   0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};

/* A section with one partition (3): its folders, and one 5-byte file if named. */
static bool load(const char *const *dirs, unsigned ndirs, const char *file)
{
    g_len = 0;
    put32(1);
    put32(3);
    put32(0);
    put32(ndirs);
    put32(file ? 1 : 0);
    for (unsigned i = 0; i < ndirs; i++) {
        put_path(dirs[i]);
    }
    if (file) {
        put_path(file);
        const uint64_t size = 5, mtime = 1000000000ull * 1000000;
        memcpy(g_sec + g_len, &size, 8);
        memcpy(g_sec + g_len + 8, &mtime, 8);
        memcpy(g_sec + g_len + 16, k_hash, 16);
        g_len += 32;
    }
    NcRd r = {g_sec, g_len, 0, false};
    return nc_cache_state_load(&r, NC_STATE_V_CACHE);
}

/* A file of the drives' (path below their root): len bytes from seed */
static void put_file(const char *path, uint32_t len, uint32_t seed)
{
    char p[900];
    snprintf(p, sizeof(p), NC_MEM_ROOT "/%s", path);
    uint8_t *b = malloc(len ? len : 1);
    for (uint32_t i = 0; i < len; i++) {
        b[i] = (uint8_t)((i * 2654435761u + seed) >> 13);
    }
    const int fd = nc_fs_open(p, O_WRONLY | O_CREAT | O_TRUNC);
    CHECK(fd >= 0 && nc_fs_pwrite(fd, b, len, 0) == (ssize_t)len && nc_fs_close(fd) == 0);
    free(b);
}

static bool has_file(const char *path, uint32_t len, uint32_t seed)
{
    char p[900];
    snprintf(p, sizeof(p), NC_MEM_ROOT "/%s", path);
    struct stat st;
    uint8_t *b = malloc(len + 1);
    const int fd = nc_fs_open(p, O_RDONLY);
    bool same = fd >= 0 && nc_fs_fstat(fd, &st) == 0 && st.st_size == (off_t)len &&
                nc_fs_pread(fd, b, len + 1, 0) == (ssize_t)len;
    for (uint32_t i = 0; same && i < len; i++) {
        same = b[i] == (uint8_t)((i * 2654435761u + seed) >> 13);
    }
    if (fd >= 0) {
        nc_fs_close(fd);
    }
    free(b);
    return same;
}

/* Drives saved to the store and a section, changed every way a title may
 * (a file rewritten at its size and time, one longer, one gone, one more),
 * then as they were. */
static void round_trip(const char *top)
{
    const int before = g_fail;
#define P5 NC_MEM_ROOT "/Partition5"
    g_drives = 1u << 5 | 1u << 3;
    nc_fs_mkdir(P5);
    nc_fs_mkdir(P5 "/deep");
    nc_fs_mkdir(P5 "/deep/er");
    put_file("Partition5/a.map", 9000001, 1);
    put_file("Partition5/deep/b.wav", 70000, 2);
    put_file("Partition5/deep/er/c", 0, 3);
    put_file("Partition5/d.bin", 5000, 4);
    put_file("raw-partition5.bin", 4096, 5);
    const struct timespec old[2] = {{.tv_sec = 1000000001}, {.tv_sec = 1000000001}};
    CHECK(nc_fs_utimens(P5 "/d.bin", old) == 0);
    for (unsigned round = 0; round < 3; round++) {
        NcBuf b = {0};
        CHECK(nc_cache_state_save(&b) && !b.fail);
        nc_cache_end();                     /* (the index as another session reads it) */
        if (round == 2) {
            nc_mem_drop();                  /* another session: nothing there at all */
        } else {
            put_file("Partition5/d.bin", 5000, 40);
            CHECK(nc_fs_utimens(P5 "/d.bin", old) == 0);    /* the same size and time, another content */
            put_file("Partition5/deep/b.wav", 90000, 2);
            put_file("Partition5/more", 10, 6);
            put_file("raw-partition5.bin", 4096, 50);
            CHECK(!round || nc_fs_unlink(P5 "/a.map") == 0);
        }
        NcRd r = {b.p, b.len, 0, false};
        CHECK(nc_cache_state_load(&r, NC_STATE_V_CACHE) && r.pos == b.len);
        CHECK(has_file("Partition5/a.map", 9000001, 1) && has_file("Partition5/deep/b.wav", 70000, 2));
        CHECK(has_file("Partition5/deep/er/c", 0, 3) && has_file("Partition5/d.bin", 5000, 4));
        CHECK(has_file("raw-partition5.bin", 4096, 5) && !exists(P5 "/more"));
        struct stat st;
        CHECK(nc_fs_stat(P5 "/d.bin", &st) == 0 && st.st_mtime == 1000000001);
        nc_buf_free(&b);
    }
    nc_cache_end();
    CHECK(exists("%s/states/blobs/index", top));
#undef P5
    printf("%s drives come back as they were saved\n", g_fail == before ? "PASS" : "FAIL");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* a line is out before the sanitizer may stop the program */
    records();
    const char *tmp = getenv("TMP");
    char top[300];
    snprintf(top, sizeof(top), "%s/cache_test_%d", tmp && tmp[0] ? tmp : ".", (int)getpid());
    snprintf(g_root, sizeof(g_root), "%s/hdd", top);
    snprintf(g_state, sizeof(g_state), "%s/states/slot1.hxs", top);
    char p[900];
    mkdir(top, 0775);
    mkdir(g_root, 0775);
    snprintf(p, sizeof(p), "%s/states", top);
    mkdir(p, 0775);
    snprintf(p, sizeof(p), "%s/states/blobs", top);
    mkdir(p, 0775);
    /* the store's copy of the 5-byte file every case below names */
    snprintf(p, sizeof(p), "%s/states/blobs/00112233445566778899aabbccddeeff", top);
    FILE *fp = fopen(p, "wb");
    CHECK(fp && fwrite("hello", 1, 5, fp) == 5);
    if (fp) {
        fclose(fp);
    }

    /* a drive as a state lists it: folders and a file inside the partition's folder */
    {
        const char *const dirs[] = {"data", "data/lang"};
        CHECK(load(dirs, 2, "data/lang/text.big"));
        CHECK(exists(NC_MEM_ROOT "/Partition3/data/lang"));
        CHECK(exists(NC_MEM_ROOT "/Partition3/data/lang/text.big"));
        printf("%s a drive's folders and files come back\n", g_fail ? "FAIL" : "PASS");
    }
    /* a folder named out of the partition's folder */
    {
        const int before = g_fail;
        const char *const up[] = {"../escape_dir"};
        CHECK(!load(up, 1, NULL));
        CHECK(!exists(NC_MEM_ROOT "/escape_dir"));
        const char *const deep[] = {"data", "data/../../escape_dir2"};
        CHECK(!load(deep, 2, NULL));
        CHECK(!exists(NC_MEM_ROOT "/escape_dir2"));
        const char *const back[] = {"..\\escape_dir3"};
        CHECK(!load(back, 1, NULL));
        CHECK(!exists(NC_MEM_ROOT "/escape_dir3"));
        printf("%s a folder outside the partition's is refused\n", g_fail == before ? "PASS" : "FAIL");
    }
    /* a file named out of it: the store has its content, and it was written there */
    {
        const int before = g_fail;
        CHECK(!load(NULL, 0, "../escape.bin"));
        CHECK(!exists(NC_MEM_ROOT "/escape.bin"));
        CHECK(!load(NULL, 0, "data/../../../escape2.bin"));
        CHECK(!exists("%s/escape2.bin", top));
        printf("%s a file outside the partition's is refused\n", g_fail == before ? "PASS" : "FAIL");
    }
    /* paths that are no path inside a folder: rooted, a drive's, empty parts, names FATX's can't be here */
    {
        const int before = g_fail;
        static const char *const bad[] = {"/rooted", "\\rooted", "C:/drive", "a//b", "a/", "", ".", "a/./b",
                                          "ends.in.dot.", "ends in space ", "stream:name"};
        for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            const char *const one[] = {bad[i]};
            if (load(one, 1, NULL)) {
                printf("FAIL the folder \"%s\" was taken\n", bad[i]);
                g_fail++;
            }
        }
        printf("%s what is no path inside a folder is refused\n", g_fail == before ? "PASS" : "FAIL");
    }
    /* counts the section can't hold: refused at once, nothing that size allocated or read */
    {
        const int before = g_fail;
        g_len = 0;
        put32(1);
        put32(3);
        put32(0);
        put32(0x01000000u);             /* 16 million folders in a section of 20 bytes */
        put32(0);
        NcRd r = {g_sec, g_len, 0, false};
        CHECK(!nc_cache_state_load(&r, NC_STATE_V_CACHE));
        g_len = 0;
        put32(1);
        put32(3);
        put32(0);
        put32(0);
        put32(0xFFFFFFFFu);
        NcRd r2 = {g_sec, g_len, 0, false};
        CHECK(!nc_cache_state_load(&r2, NC_STATE_V_CACHE));
        g_len = 0;
        put32(200);                     /* partitions past the six there are */
        NcRd r3 = {g_sec, g_len, 0, false};
        CHECK(!nc_cache_state_load(&r3, NC_STATE_V_CACHE));
        printf("%s counts the section can't hold are refused\n", g_fail == before ? "PASS" : "FAIL");
    }
    round_trip(top);
    nc_mem_drop();
    remove_tree(top);
    printf(g_fail ? "%d checks failed\n" : "all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
