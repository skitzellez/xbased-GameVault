/*
 * Host test of the files in memory (native/core/memfs.c): the names by the
 * console's rules, a file renamed over or deleted while it's open, sizes and
 * holes, and files written, cut, grown and read at random against a plain
 * copy of each, with the computer's memory running out meanwhile and coming
 * back (the pieces then on the disk). Then what's kept from one session to
 * the next: whole or as it was the time before, whenever it's cut short.
 *
 *   clang -O1 -g -fsanitize=address -I<repo> tests/native/core/memfs_test.c native/core/memfs.c -lpthread
 */
#include "native/core/hostmem.h"
#include "native/core/memfs.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifndef _WIN32
#include <sys/file.h>
#endif

/* what memfs.c asks the core for: the memory the computer has free here */
static bool g_none;             /* none */
uint64_t nc_host_memory(uint64_t *total)
{
    if (total) {
        *total = 8ull << 30;
    }
    return g_none ? 1ull << 30 : 4ull << 30;
}
void nc_log(const char *tag, const char *fmt, ...) { (void)tag; (void)fmt; }

static int g_fail;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                                       \
            g_fail++;                                                                                                  \
        }                                                                                                              \
    } while (0)

#define RW (O_RDWR | O_CLOEXEC)
#define P5 NC_MEM_ROOT "/Partition5"

static bool holds(const char *path, const char *text)
{
    char b[64] = "";
    const int fd = nc_fs_open(path, O_RDONLY | O_CLOEXEC);
    const ssize_t n = fd >= 0 ? nc_fs_pread(fd, b, sizeof(b) - 1, 0) : -1;
    if (fd >= 0) {
        nc_fs_close(fd);
    }
    return n == (ssize_t)strlen(text) && !strcmp(b, text);
}

static void make(const char *path, const char *text)
{
    const int fd = nc_fs_open(path, RW | O_CREAT | O_TRUNC);
    CHECK(fd >= 0 && nc_fs_pwrite(fd, text, strlen(text), 0) == (ssize_t)strlen(text));
    nc_fs_close(fd);
}

typedef struct Seen {
    unsigned n;
    char names[256];
} Seen;

static void see(void *ud, const char *name, const NcMemInfo *info)
{
    Seen *s = ud;
    s->n++;
    snprintf(s->names + strlen(s->names), sizeof(s->names) - strlen(s->names), "%s%s ", name, info->dir ? "/" : "");
}

static void names(void)
{
    struct stat st;
    CHECK(nc_fs_open(P5 "/a.bin", RW | O_CREAT) < 0 && errno == ENOENT);    /* no such folder yet */
    CHECK(nc_fs_mkdir(P5) == 0 && nc_fs_mkdir(P5) < 0 && errno == EEXIST);
    CHECK(nc_fs_mkdir(NC_MEM_ROOT "/none/such") < 0 && errno == ENOENT);
    CHECK(nc_fs_open(P5 "/a.bin", RW) < 0 && errno == ENOENT);
    make(P5 "/Ambient.wav", "one");
    CHECK(holds(P5 "/AMBIENT.WAV", "one") && holds(P5 "//ambient.wav", "one"));
    CHECK(nc_fs_open(P5 "/ambient.WAV", RW | O_CREAT | O_EXCL) < 0 && errno == EEXIST);
    /* past ASCII, as host_name.h keeps them: É and é the same letter */
    make(P5 "/caf=E9", "two");
    CHECK(holds(P5 "/CAF=C9", "two") && nc_fs_stat(P5 "/CAFE", &st) < 0);
    CHECK(nc_fs_stat(P5, &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(nc_fs_stat(P5 "/ambient.wav", &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 3);
    CHECK(nc_fs_stat(P5 "/ambient.wav/x", &st) < 0);
    CHECK(nc_fs_open(P5, RW) < 0 && errno == EISDIR);

    char real[64];
    NcMemInfo mi;
    CHECK(nc_mem_find(P5, "AMBIENT.WAV", real, sizeof(real), &mi) && !strcmp(real, "Ambient.wav") && mi.size == 3 &&
          !mi.dir);
    CHECK(!nc_mem_find(P5, "ambient", real, sizeof(real), &mi));
    CHECK(nc_fs_mkdir(P5 "/Sub") == 0);
    make(P5 "/Sub/in.bin", "three");
    Seen s = {0};
    CHECK(nc_mem_each(P5, see, &s) && s.n == 3 && !strcmp(s.names, "Ambient.wav caf=E9 Sub/ "));
    CHECK(!nc_mem_each(P5 "/none", see, &s) && !nc_mem_each(P5 "/ambient.wav", see, &s));
    CHECK(nc_mem_usage(P5, 16384) == 3 * 16384);
    CHECK(!nc_mem_info(P5 "/none", &mi) && errno == ENOENT);
    CHECK(!nc_mem_info(P5 "/none/such", &mi) && errno == ENOTDIR);      /* (its folder isn't there) */

    CHECK(nc_fs_rmdir(P5 "/Sub") < 0 && errno == ENOTEMPTY);
    CHECK(nc_fs_rmdir(P5 "/ambient.wav") < 0 && errno == ENOTDIR);
    CHECK(nc_fs_unlink(P5 "/Sub") < 0 && errno == EISDIR);
    CHECK(nc_fs_unlink(P5 "/none") < 0 && errno == ENOENT);

    /* its letters' case changed, a folder moved into another, not into itself */
    CHECK(nc_fs_rename(P5 "/ambient.wav", P5 "/AMBIENT.wav") == 0);
    CHECK(nc_mem_find(P5, "ambient.wav", real, sizeof(real), &mi) && !strcmp(real, "AMBIENT.wav"));
    CHECK(nc_fs_mkdir(NC_MEM_ROOT "/.overwrite") == 0);
    CHECK(nc_fs_rename(P5, P5 "/Sub/deep") < 0 && errno == EINVAL);
    CHECK(nc_fs_rename(P5 "/Sub", NC_MEM_ROOT "/.overwrite/1-1") == 0);
    CHECK(holds(NC_MEM_ROOT "/.overwrite/1-1/IN.BIN", "three") && nc_fs_stat(P5 "/Sub", &st) < 0);
    CHECK(nc_fs_rename(P5 "/none", P5 "/x") < 0 && errno == ENOENT);
    nc_mem_empty(NC_MEM_ROOT "/.overwrite");
    CHECK(nc_mem_info(NC_MEM_ROOT "/.overwrite", &mi) && !nc_mem_info(NC_MEM_ROOT "/.overwrite/1-1", &mi));
    CHECK(holds(P5 "/AMBIENT.wav", "one"));
    CHECK(nc_fs_rename(P5 "/AMBIENT.wav", "elsewhere.wav") < 0 && errno == EXDEV);
}

/* What's open stays what it was, whatever becomes of its name */
static void open_ones(void)
{
    char b[16] = "";
    make(P5 "/old", "old one");
    make(P5 "/new", "new");
    const int fd = nc_fs_open(P5 "/old", RW), fd2 = nc_fs_dup(fd);
    CHECK(fd >= 0 && fd2 >= 0 && fd2 != fd);
    CHECK(nc_fs_rename(P5 "/new", P5 "/old") == 0);
    CHECK(holds(P5 "/old", "new") && nc_fs_pread(fd, b, 7, 0) == 7 && !memcmp(b, "old one", 7));
    CHECK(nc_fs_close(fd) == 0 && nc_fs_close(fd) < 0 && errno == EBADF);
    CHECK(nc_fs_pread(fd, b, 7, 0) < 0 && errno == EBADF);
    CHECK(nc_fs_pread(fd2, b, 7, 0) == 7 && !memcmp(b, "old one", 7));
    CHECK(nc_fs_close(fd2) == 0);

    const int gone = nc_fs_open(P5 "/old", RW);
    CHECK(nc_fs_unlink(P5 "/OLD") == 0 && nc_fs_unlink(P5 "/old") < 0);
    CHECK(nc_fs_pwrite(gone, "!", 1, 3) == 1 && nc_fs_pread(gone, b, sizeof(b), 0) == 4 && !memcmp(b, "new!", 4));
    make(P5 "/old", "again");
    CHECK(nc_fs_close(gone) == 0 && holds(P5 "/old", "again"));

    /* the times: a write's, one set, and a change of any kind never told twice */
    struct stat st;
    NcMemInfo a, c;
    const int t = nc_fs_open(P5 "/old", RW);
    CHECK(nc_mem_info(P5 "/old", &a) && nc_fs_pwrite(t, "x", 1, 0) == 1 && nc_mem_info(P5 "/old", &c));
    CHECK(c.mtime_ns > a.mtime_ns && c.ctime_ns > a.ctime_ns && c.birth_ns == a.birth_ns);
    const struct timespec ts[2] = {{0, UTIME_OMIT}, {1000000000, 500}};
    CHECK(nc_fs_futimens(t, ts) == 0 && nc_mem_info(P5 "/old", &a) && a.mtime_ns == 1000000000000000500ull);
    CHECK(a.ctime_ns > c.ctime_ns && a.atime_ns == c.atime_ns);
    CHECK(nc_fs_fstat(t, &st) == 0 && st.st_mtime == 1000000000);
    CHECK(nc_fs_utimens(P5 "/OLD", ts) == 0 && nc_mem_info(P5 "/old", &c) && c.ctime_ns > a.ctime_ns);
    nc_fs_close(t);
}

/* A file grown past what was written holds zeros, and takes no memory for them */
static void holes(void)
{
    uint8_t b[64];
    const int fd = nc_fs_open(P5 "/big", RW | O_CREAT);
    CHECK(nc_fs_ftruncate(fd, 682ll << 20) == 0);
    memset(b, 1, sizeof(b));
    CHECK(nc_fs_pread(fd, b, sizeof(b), 600 << 20) == (ssize_t)sizeof(b) && !b[0] && !memcmp(b, b + 1, sizeof(b) - 1));
    CHECK(nc_fs_pread(fd, b, sizeof(b), (682ll << 20) - 8) == 8);
    CHECK(nc_fs_pread(fd, b, sizeof(b), 700ll << 20) == 0);
    CHECK(nc_fs_ftruncate(fd, -1) < 0 && errno == EINVAL);
    CHECK(nc_fs_pwrite(fd, "end", 3, (682ll << 20) + 5) == 3);
    struct stat st;
    CHECK(nc_fs_fstat(fd, &st) == 0 && st.st_size == (682ll << 20) + 8);
    nc_fs_close(fd);
    CHECK(nc_fs_unlink(P5 "/big") == 0);
}

/* ---- at random, against a plain copy */
#define FILES 6
#define MOST  (700u << 10)

static uint32_t rnd(uint32_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 17;
    return *s ^= *s << 5;
}

typedef struct Job {
    uint32_t seed;
    unsigned id, steps;
    bool memory_goes;
    int bad;
} Job;

static void *at_random(void *arg)
{
    Job *j = arg;
    uint32_t s = j->seed;
    uint8_t *copy[FILES], *buf = malloc(MOST);
    size_t size[FILES] = {0};
    int fd[FILES];
    char path[64];
    for (unsigned i = 0; i < FILES; i++) {
        copy[i] = calloc(1, MOST);
        snprintf(path, sizeof(path), P5 "/r%u-%u", j->id, i);
        fd[i] = nc_fs_open(path, RW | O_CREAT);
    }
    for (unsigned k = 0; k < j->steps && !j->bad; k++) {
        const unsigned i = rnd(&s) % FILES;
        /* small files as games have them, and large ones */
        const size_t most = i < 3 ? 40000 : MOST;
        const size_t off = rnd(&s) % most, n = 1 + rnd(&s) % ((rnd(&s) & 3 ? 9000 : most) < most - off
                                                                   ? (rnd(&s) & 3 ? 9000 : most) : most - off);
        const size_t len = n < most - off ? n : most - off;
        if (j->memory_goes && rnd(&s) % 64 == 0) {
            __atomic_store_n(&g_none, rnd(&s) & 1, __ATOMIC_RELAXED);
        }
        switch (rnd(&s) % 8) {
        case 0: {       /* cut or grown */
            const size_t to = rnd(&s) % most;
            j->bad |= nc_fs_ftruncate(fd[i], (int64_t)to) != 0;
            if (to < size[i]) {
                memset(copy[i] + to, 0, size[i] - to);
            }
            size[i] = to;
            break;
        }
        case 1: case 2: case 3: case 4:
            for (size_t b = 0; b < len; b++) {
                buf[b] = (uint8_t)(rnd(&s) >> 7);
            }
            j->bad |= nc_fs_pwrite(fd[i], buf, len, (int64_t)off) != (ssize_t)len;
            memcpy(copy[i] + off, buf, len);
            size[i] = off + len > size[i] ? off + len : size[i];
            break;
        case 5:         /* a new one in its place */
            if (rnd(&s) % 4 == 0) {
                snprintf(path, sizeof(path), P5 "/r%u-%u", j->id, i);
                j->bad |= nc_fs_unlink(path) != 0 || nc_fs_close(fd[i]) != 0;
                fd[i] = nc_fs_open(path, RW | O_CREAT | O_EXCL);
                j->bad |= fd[i] < 0;
                memset(copy[i], 0, size[i]);
                size[i] = 0;
            }
            break;
        default: {
            const size_t want = off >= size[i] ? 0 : size[i] - off < len ? size[i] - off : len;
            j->bad |= nc_fs_pread(fd[i], buf, len, (int64_t)off) != (ssize_t)want || memcmp(buf, copy[i] + off, want);
            break;
        }
        }
    }
    for (unsigned i = 0; i < FILES; i++) {
        struct stat st;
        j->bad |= nc_fs_fstat(fd[i], &st) != 0 || (size_t)st.st_size != size[i] ||
                  nc_fs_pread(fd[i], buf, MOST, 0) != (ssize_t)size[i] || memcmp(buf, copy[i], size[i]);
        nc_fs_close(fd[i]);
        free(copy[i]);
    }
    free(buf);
    return NULL;
}

static bool there(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0;
}

static uint64_t size_of(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 ? (uint64_t)st.st_size : 0;
}

/* ---------------------------------------------- kept for the next time */

static uint8_t byte_of(unsigned seed, size_t i)
{
    return (uint8_t)(((i * 2654435761u) >> 13) + seed * 37 + i / 65536);
}

static void put_bytes(const char *path, unsigned seed, size_t at, size_t n)
{
    uint8_t *b = malloc(n + 1);
    for (size_t i = 0; i < n; i++) {
        b[i] = byte_of(seed, at + i);
    }
    const int fd = nc_fs_open(path, RW | O_CREAT);
    CHECK(fd >= 0 && nc_fs_pwrite(fd, b, n, (int64_t)at) == (ssize_t)n && nc_fs_close(fd) == 0);
    free(b);
}

static bool has_bytes(const char *path, unsigned seed, size_t at, size_t n)
{
    uint8_t *b = malloc(n + 1);
    const int fd = nc_fs_open(path, O_RDONLY | O_CLOEXEC);
    bool ok = fd >= 0 && nc_fs_pread(fd, b, n, (int64_t)at) == (ssize_t)n;
    for (size_t i = 0; ok && i < n; i++) {
        ok = b[i] == byte_of(seed, at + i);
    }
    if (fd >= 0) {
        nc_fs_close(fd);
    }
    free(b);
    return ok;
}

/* another session, in another process or not */
static void again(const char *file, bool process)
{
    if (process) {
        nc_mem_drop();
    }
    nc_mem_begin(file);
}

static void what_is_kept(const char *file)
{
    char table[620];
    struct stat a, b;
    snprintf(table, sizeof(table), "%s.idx", file);
    nc_mem_begin(file);
    CHECK(nc_fs_mkdir(P5) == 0 && nc_fs_mkdir(P5 "/In") == 0 && nc_fs_mkdir(P5 "/In/Side") == 0);
    CHECK(nc_fs_mkdir(P5 "/none") == 0);
    put_bytes(P5 "/big.map", 1, 0, 5000123);
    put_bytes(P5 "/In/middle", 2, 0, 40000);
    put_bytes(P5 "/In/Side/small.wav", 3, 0, 3000);
    put_bytes(P5 "/In/Side/nothing", 3, 0, 0);
    put_bytes(P5 "/holes", 4, 3 << 20, 100);
    const struct timespec old[2] = {{.tv_sec = 1000000001}, {.tv_sec = 1000000002, .tv_nsec = 500}};
    CHECK(nc_fs_utimens(P5 "/big.map", old) == 0 && nc_fs_stat(P5 "/In/middle", &a) == 0);
    nc_mem_keep();
    CHECK(nc_mem_keep_wait(20000) && there(table) && size_of(file) >= 5000123);
    for (int i = 0; i < 2; i++) {
        again(file, true);
        CHECK(has_bytes(P5 "/BIG.map", 1, 0, 5000123) && has_bytes(P5 "/in/middle", 2, 0, 40000));
        CHECK(has_bytes(P5 "/In/Side/small.wav", 3, 0, 3000) && has_bytes(P5 "/holes", 4, 3 << 20, 100));
        CHECK(nc_fs_stat(P5 "/In/Side/nothing", &b) == 0 && b.st_size == 0 && nc_fs_stat(P5 "/none", &b) == 0);
        CHECK(nc_fs_stat(P5 "/In/middle", &b) == 0 && a.st_mtime == b.st_mtime && b.st_size == 40000);
        CHECK(nc_fs_stat(P5 "/big.map", &b) == 0 && b.st_mtime == 1000000002 && b.st_size == 5000123);
        char z[64];
        const int fd = nc_fs_open(P5 "/holes", O_RDONLY | O_CLOEXEC);
        CHECK(nc_fs_pread(fd, z, 64, 2 << 20) == 64 && !z[0] && !memcmp(z, z + 1, 63) && nc_fs_close(fd) == 0);
        /* a session that keeps nothing changes nothing of it */
        put_bytes(P5 "/big.map", 9, 1000000, 10);
        put_bytes(P5 "/In/middle", 9, 0, 70000);
        CHECK(nc_fs_unlink(P5 "/holes") == 0 && nc_fs_unlink(P5 "/In/Side/small.wav") == 0);
        put_bytes(P5 "/new", 9, 0, 900000);
        CHECK(has_bytes(P5 "/big.map", 1, 0, 1000000) && has_bytes(P5 "/big.map", 9, 1000000, 10) &&
              has_bytes(P5 "/big.map", 1, 1000010, 4000113));
    }
    /* and one that does writes what it changed */
    const uint64_t was = size_of(file);
    CHECK(nc_fs_unlink(P5 "/new") == 0);
    nc_mem_keep();
    CHECK(nc_mem_keep_wait(20000) && size_of(file) <= was + 4 * 65536);
    again(file, true);
    CHECK(has_bytes(P5 "/big.map", 1, 0, 1000000) && has_bytes(P5 "/big.map", 9, 1000000, 10) &&
          has_bytes(P5 "/big.map", 1, 1000010, 4000113) && has_bytes(P5 "/In/middle", 9, 0, 70000));
    CHECK(nc_fs_stat(P5 "/holes", &b) < 0 && nc_fs_stat(P5 "/new", &b) < 0);
    /* nothing changed: nothing written */
    CHECK(unlink(table) == 0);
    nc_mem_keep();
    CHECK(nc_mem_keep_wait(0) && !there(table));
    put_bytes(P5 "/one", 5, 0, 1);
    nc_mem_keep();
    CHECK(nc_mem_keep_wait(20000) && there(table));

    /* another folder's, and back */
    char file2[620];
    snprintf(file2, sizeof(file2), "%s.2", file);
    nc_mem_begin(file2);
    CHECK(!nc_mem_info(P5, &(NcMemInfo){0}) && nc_fs_mkdir(P5) == 0);
    put_bytes(P5 "/two", 6, 0, 300000);
    nc_mem_keep();
    CHECK(nc_mem_keep_wait(20000));
    nc_mem_begin(file);
    CHECK(has_bytes(P5 "/one", 5, 0, 1) && has_bytes(P5 "/In/middle", 9, 0, 70000) && nc_fs_stat(P5 "/two", &b) < 0);
    nc_mem_begin(file2);
    CHECK(has_bytes(P5 "/two", 6, 0, 300000) && nc_fs_stat(P5 "/one", &b) < 0);

    /* held by another process: nothing of it here, nor touched */
#ifdef _WIN32
    const int held = open(file, O_RDWR | NC_O_ALONE);
#else
    const int held = open(file, O_RDWR);
    CHECK(flock(held, LOCK_EX | LOCK_NB) == 0);
#endif
    CHECK(held >= 0);
    nc_mem_begin(file);
    CHECK(!nc_mem_info(P5, &(NcMemInfo){0}) && nc_fs_mkdir(P5) == 0);
    g_none = true;
    put_bytes(P5 "/mine", 7, 0, 5 << 20);
    CHECK(has_bytes(P5 "/mine", 7, 0, 5 << 20));
    g_none = false;
    nc_mem_keep();
    CHECK(nc_mem_keep_wait(20000));
    close(held);
    nc_mem_begin(file2);
    nc_mem_begin(file);
    CHECK(has_bytes(P5 "/one", 5, 0, 1) && has_bytes(P5 "/In/middle", 9, 0, 70000) && nc_fs_stat(P5 "/mine", &b) < 0);

    /* a table that isn't whole, a file cut short: nothing, and room given back */
    for (int i = 0; i < 2; i++) {
        put_bytes(P5 "/more", 8, 0, 200000 + i);
        nc_mem_keep();
        CHECK(nc_mem_keep_wait(20000));
        nc_mem_begin(file2);
        const int fd = open(i ? file : table, O_RDWR);
        char c;
        if (i) {
            CHECK(ftruncate(fd, 65536) == 0);
        } else {
            CHECK(pread(fd, &c, 1, 100) == 1);
            c++;
            CHECK(pwrite(fd, &c, 1, 100) == 1);
        }
        close(fd);
        nc_mem_begin(file);
        CHECK(!nc_mem_info(P5, &(NcMemInfo){0}) && !there(table) && size_of(file) == 0);
        CHECK(nc_fs_mkdir(P5) == 0);
    }
    /* and all of it forgotten */
    put_bytes(P5 "/more", 8, 0, 200000);
    nc_mem_keep();
    CHECK(nc_mem_keep_wait(20000) && there(table));
    nc_mem_forget();
    CHECK(!there(table) && !nc_mem_info(P5, &(NcMemInfo){0}));
    again(file, true);
    CHECK(!nc_mem_info(P5, &(NcMemInfo){0}));
    nc_mem_begin(file2);
    CHECK(size_of(file) == 0 && unlink(file) == 0);
    nc_mem_forget();
    nc_mem_begin(file);
    unlink(file2);
}

/* Sessions one after another, files changed at random in each: ended in
 * full, begun again while the last one's keeping is at it, or cut short,
 * what's there then the last kept. Against plain copies of both. */
typedef struct Plain {
    uint8_t *b[FILES];
    size_t n[FILES];            /* + 1; 0: not there */
} Plain;

static void copy_plain(Plain *to, const Plain *from)
{
    for (unsigned i = 0; i < FILES; i++) {
        to->n[i] = from->n[i];
        memcpy(to->b[i], from->b[i], MOST);
    }
}

static unsigned next_of(unsigned *s)
{
    *s = *s * 1103515245u + 12345u;
    return *s >> 8;
}

static void sessions(const char *file, unsigned seed, unsigned rounds)
{
    Plain now = {0}, kept = {0};
    for (unsigned i = 0; i < FILES; i++) {
        now.b[i] = calloc(1, MOST);
        kept.b[i] = calloc(1, MOST);
    }
    uint8_t *b = malloc(MOST);
    unsigned full = 0, cut = 0, stopped = 0;
    nc_mem_begin(file);
    for (unsigned r = 0; r < rounds && !g_fail; r++) {
        nc_fs_mkdir(P5);
        for (unsigned k = next_of(&seed) % 30; k-- > 0;) {
            const unsigned i = next_of(&seed) % FILES, what = next_of(&seed) % 10;
            char p[64];
            snprintf(p, sizeof(p), P5 "/file%u", i);
            g_none = next_of(&seed) % 5 == 0;
            if (what == 0) {
                CHECK((nc_fs_unlink(p) == 0) == (now.n[i] != 0));
                now.n[i] = 0;
                memset(now.b[i], 0, MOST);
                continue;
            }
            const int fd = nc_fs_open(p, RW | O_CREAT);
            size_t n = now.n[i] ? now.n[i] - 1 : 0;
            if (what == 1) {
                const size_t to = next_of(&seed) % MOST;
                CHECK(nc_fs_ftruncate(fd, (int64_t)to) == 0);
                if (to < n) {
                    memset(now.b[i] + to, 0, n - to);
                }
                n = to;
            } else {
                const size_t at = next_of(&seed) % (i < 2 ? 20000 : MOST), room = MOST - at;
                size_t len = next_of(&seed) % (what < 5 ? 5000 : 200000);
                len = len < room ? len : room;
                memset(b, (int)next_of(&seed), len);
                CHECK(nc_fs_pwrite(fd, b, len, (int64_t)at) == (ssize_t)len);
                memcpy(now.b[i] + at, b, len);
                n = len && at + len > n ? at + len : n;
            }
            now.n[i] = n + 1;
            nc_fs_close(fd);
        }
        const unsigned end = next_of(&seed) % 4;
        if (end == 0) {                         /* cut short */
            again(file, true);
            copy_plain(&now, &kept);
            cut++;
        } else {
            nc_mem_keep();
            if (end == 1) {                     /* the next one begun at once: all of it still there */
                usleep(next_of(&seed) % 4000);
                again(file, false);
                stopped++;
            } else {
                CHECK(nc_mem_keep_wait(20000));
                copy_plain(&kept, &now);
                full++;
                again(file, end == 2);
            }
            if (end == 1 && nc_mem_keep_wait(0)) {
                /* it may have been done by then: known by what another process finds */
                char table[620];
                snprintf(table, sizeof(table), "%s.idx", file);
                nc_mem_keep();
                CHECK(nc_mem_keep_wait(20000));
                copy_plain(&kept, &now);
            }
        }
        for (unsigned i = 0; i < FILES && !g_fail; i++) {
            char p[64];
            struct stat st;
            snprintf(p, sizeof(p), P5 "/file%u", i);
            const int fd = nc_fs_open(p, O_RDONLY | O_CLOEXEC);
            CHECK((fd >= 0) == (now.n[i] != 0));
            if (fd >= 0) {
                CHECK(nc_fs_fstat(fd, &st) == 0 && (size_t)st.st_size == now.n[i] - 1);
                CHECK(nc_fs_pread(fd, b, MOST, 0) == (ssize_t)(now.n[i] - 1) && !memcmp(b, now.b[i], now.n[i] - 1));
                nc_fs_close(fd);
            }
        }
        /* never more on the disk than what's kept and what's there now */
        CHECK(size_of(file) <= 2 * FILES * (MOST + 131072));
    }
    g_none = false;
    printf("%u sessions ended, %u cut short, %u begun over the last one's end\n", full, cut, stopped);
    CHECK(rounds < 100 || (full && cut && stopped));
    for (unsigned i = 0; i < FILES; i++) {
        free(now.b[i]);
        free(kept.b[i]);
    }
    free(b);
}

int main(int argc, char **argv)
{
    char over[600];
    const char *tmp = getenv("TMP") ? getenv("TMP") : ".";
    snprintf(over, sizeof(over), "%s/memfs_test.over", tmp);
    nc_mem_begin(over);
    names();
    open_ones();
    holes();

    Job one = {.seed = 12345, .id = 9, .steps = 20000};
    at_random(&one);
    CHECK(!one.bad);
    Job goes = {.seed = 777, .id = 8, .steps = 20000, .memory_goes = true};
    at_random(&goes);
    CHECK(!goes.bad);
    /* four at once */
    Job j[4];
    pthread_t t[4];
    for (unsigned i = 0; i < 4; i++) {
        j[i] = (Job){.seed = 99 + i * 7, .id = i, .steps = 8000, .memory_goes = i == 0};
        pthread_create(&t[i], NULL, at_random, &j[i]);
    }
    for (unsigned i = 0; i < 4; i++) {
        pthread_join(t[i], NULL);
        CHECK(!j[i].bad);
    }

    /* all let go of, but for what's open, and the file on the disk with it */
    g_none = true;
    const int fd = nc_fs_open(P5 "/kept", RW | O_CREAT);
    char *big = calloc(1, 5 << 20), b[4];
    CHECK(nc_fs_pwrite(fd, big, 5 << 20, 0) == 5 << 20 && nc_fs_pwrite(fd, "kept", 4, 4 << 20) == 4);
    free(big);
    nc_mem_drop();
    NcMemInfo mi;
    CHECK(!nc_mem_info(P5, &mi) && errno == ENOENT && nc_mem_info(NC_MEM_ROOT, &mi));
    CHECK(nc_fs_pread(fd, b, 4, 4 << 20) == 4 && !memcmp(b, "kept", 4));
    CHECK(nc_fs_close(fd) == 0);
    for (int i = 0; i < 200 && size_of(over); i++) {    /* (the rest goes on a thread of its own) */
        usleep(10000);
    }
    CHECK(size_of(over) == 0);
    CHECK(nc_fs_mkdir(P5) == 0 && nc_mem_usage(P5, 512) == 0);
    nc_mem_drop();
    g_none = false;

    char file[600];
    snprintf(file, sizeof(file), "%s/memfs_test.kept", tmp);
    unlink(file);
    what_is_kept(file);
    sessions(file, argc > 1 ? (unsigned)atoi(argv[1]) : 4711, argc > 2 ? (unsigned)atoi(argv[2]) : 300);
    nc_mem_forget();
    nc_mem_begin(over);
    CHECK(size_of(file) == 0 && unlink(file) == 0);
    nc_mem_begin(file);
    unlink(over);
    unlink(file);

    /* a path of the system's goes to the system */
    char real[620];
    snprintf(real, sizeof(real), "%s/memfs_test.file", tmp);
    make(real, "on the disk");
    CHECK(there(real) && holds(real, "on the disk") && nc_fs_unlink(real) == 0 && !there(real));

    if (!g_fail) {
        printf("PASS memfs\n");
    }
    return g_fail != 0;
}
