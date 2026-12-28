/*
 * Host test of the kernel's files and devices (native/kernel/io.c) with no
 * title: the exports are called as a title's XAPI calls them, on a guest
 * memory and a hard disk folder of the test's own, under the address
 * sanitizer. What a title's paths, partitions and handles may do to the
 * emulator itself is what is looked at: nothing outside the hard disk
 * folder, nothing past a table or a buffer of the kernel's. Built with
 * -DCACHE_DRIVE the same cases are a cache drive's, whose files are in
 * memory (native/core/memfs.h).
 *
 *   clang -O1 -g -fsanitize=address -I<repo> tests/native/kernel/io_test.c \
 *       native/kernel/io.c native/kernel/ob.c native/kernel/pool.c native/core/xdvdfs.c \
 *       native/core/memfs.c native/core/hostmem.c native/state/state.c -lz -lpthread -o io_test
 */
#include "native/kernel/kernel.h"
#include "native/core/memfs.h"
#include "native/core/irq.h"
#include "native/core/xdvdfs.h"
#include "native/core/chd_image.h"
#include "native/core/ram_image.h"
#include "native/state/sections.h"
#include "native/state/state.h"

#include <fcntl.h>
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---- the kernel around io.c, as far as it is called ---- */

struct NcFrame {
    uint32_t r[8];
};
uint32_t nc_frame_gpr(const NcFrame *f, int reg) { return f->r[reg]; }

static struct {
    const char *name;
    NcKFn fn;
} g_exports[96];
static unsigned g_nexports;

void nc_kernel_impl(NcKernel *k, const char *name, NcKFn fn)
{
    (void)k;
    if (g_nexports < sizeof(g_exports) / sizeof(g_exports[0])) {
        g_exports[g_nexports].name = name;
        g_exports[g_nexports++].fn = fn;
    }
}

static bool g_work;
void nc_irq_post_work(void) { __atomic_store_n(&g_work, true, __ATOMIC_RELEASE); }
bool nc_irq_take_work(void) { return __atomic_exchange_n(&g_work, false, __ATOMIC_ACQ_REL); }
bool nc_apc_queue(NcKernel *k, NcThread *t, const NcApc *a) { (void)k; (void)t; (void)a; return true; }
void nc_ke_block(NcKernel *k) { (void)k; }
void nc_ke_clear_event(NcKernel *k, uint32_t event) { (void)k; (void)event; }
void nc_ke_init_event(NcKernel *k, uint32_t event, unsigned type, bool signaled) { (void)k; (void)event; (void)type; (void)signaled; }
uint32_t nc_ke_set_event(NcKernel *k, uint32_t event) { (void)k; (void)event; return 0; }
void nc_ke_wake(NcKernel *k, NcThread *t, uint32_t status) { (void)k; (void)t; (void)status; }
bool nc_ke_object_waited(NcKernel *k, uint32_t object) { (void)k; (void)object; return false; }
void nc_timer_forget(NcKernel *k, uint32_t timer) { (void)k; (void)timer; }
void nc_ke_port_queue(NcKernel *k, uint32_t port, uint32_t key, uint32_t ctx, uint32_t status, uint32_t info)
{
    (void)k; (void)port; (void)key; (void)ctx; (void)status; (void)info;
}
static uint32_t g_port_gone;     /* the port whose object went last */
void nc_ke_port_gone(uint32_t obj) { g_port_gone = obj; }
static uint64_t g_later_ns;      /* the guest's clock, put forward */
uint64_t nc_ke_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec + g_later_ns;
}
void nc_kernel_frame_chain(NcKernel *k, NcFrame *f, char *buf, size_t len)
{
    (void)k; (void)f;
    if (len) {
        buf[0] = 0;
    }
}
bool nc_kernel_resident(NcKernel *k, uint32_t va, uint32_t len, bool write) { (void)k; (void)va; (void)len; (void)write; return true; }
void nc_kernel_trace_trigger(const char *what) { (void)what; }
bool nc_xc_security_sector(NcKernel *k, uint8_t *d, uint32_t n) { (void)k; (void)d; (void)n; return false; }
void nc_vm_pin(NcVm *vm, uint32_t pa, bool known, int lock) { (void)vm; (void)pa; (void)known; (void)lock; }
uint32_t nc_vm_alloc_phys_high(NcVm *vm, uint32_t len) { (void)vm; (void)len; return UINT32_MAX; }
bool nc_mm_make_room(NcKernel *k, uint32_t want) { (void)k; (void)want; return false; }
void nc_mm_log_use(NcKernel *k, const char *why) { (void)k; (void)why; }
uint32_t nc_vm_free_bytes(const NcVm *vm) { (void)vm; return 0; }
void nc_vm_free_runs(const NcVm *vm, char *buf, size_t len)
{
    (void)vm;
    if (len) {
        buf[0] = 0;
    }
}
void nc_vm_free_phys(NcVm *vm, uint32_t pa, uint32_t len) { (void)vm; (void)pa; (void)len; }
/* the disc's other image formats (xdvdfs.c): none here */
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
bool nc_ram_image_read(int fd, void *buf, size_t len, uint64_t off) { (void)fd; (void)buf; (void)len; (void)off; return false; }
void *nc_chd_reader_open(int fd) { (void)fd; return NULL; }
bool nc_chd_reader_read(void *r, void *buf, size_t len, uint64_t off) { (void)r; (void)buf; (void)len; (void)off; return false; }
void nc_chd_reader_close(void *r) { (void)r; }
void nc_ram_image_load(int fd, const NcRamPart *parts, size_t n, const NcRamSource *src) { (void)fd; (void)parts; (void)n; (void)src; }
void nc_ram_image_detach(int fd) { (void)fd; }
void nc_vm_kpool(NcVm *vm, uint32_t pa, uint32_t len) { (void)vm; (void)pa; (void)len; }
NcThread *nc_ps_thread_of(NcKernel *k, uint32_t ethread) { (void)k; (void)ethread; return NULL; }
uint32_t nc_ke_mutant_owner(NcKernel *k, uint32_t mutant) { (void)k; (void)mutant; return 0; }
bool nc_fold_attach(int fd) { (void)fd; return false; }
void nc_fold_detach(int fd) { (void)fd; }
bool nc_fold_is(int fd) { (void)fd; return false; }
bool nc_fold_file_at(int fd, uint64_t off, uint64_t *start, uint64_t *end) { (void)fd; (void)off; (void)start; (void)end; return false; }
bool nc_fold_fd_path(int fd, char *out, size_t cap) { (void)fd; (void)out; (void)cap; return false; }
bool nc_fold_read(int fd, void *buf, size_t len, uint64_t off) { (void)fd; (void)buf; (void)len; (void)off; return false; }
NcVmDma nc_vm_dma;
void (*nc_vm_write_hook)(uint32_t va, uint32_t len);
void (*nc_vm_read_hook)(uint32_t va, uint32_t len);
static char g_last_log[512];
void nc_log(const char *tag, const char *fmt, ...)
{
    (void)tag;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_last_log, sizeof(g_last_log), fmt, ap);
    va_end(ap);
}

/* ---- the machine: 4 MiB of RAM at the contiguous window (0x80000000 up),
 * where the kernel keeps its own (the named objects' list at 0x8001A400);
 * the calls' arguments, a buffer and the pool above that ---- */

#define MEM         (4u << 20)
#define RAM_VA      0x80000000u
#define SCRATCH     (RAM_VA + 0x40000u)
#define SCRATCH_END (RAM_VA + 0x80000u)
#define BUF         (RAM_VA + 0x80000u)
#define POOL        (RAM_VA + 0x100000u)
static uint8_t *g_ram;                  /* the RAM itself */
static uint8_t *g_mem;                  /* guest address 0 (g_ram - RAM_VA): g_mem + va is a guest address's byte */
static uint32_t *g_pte;
static NcVm g_vm;
static NcKernel g_k;
static NcFrame g_f;
static NcDisc g_disc;
struct NcKernel *nc_state_kernel(void) { return &g_k; }

static int g_fail;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                                       \
            g_fail++;                                                                                                  \
        }                                                                                                              \
    } while (0)

static uint32_t rd(uint32_t va) { return nc_vm_rd32(&g_vm, va); }
static void wr(uint32_t va, uint32_t v) { nc_vm_wr32(&g_vm, va, v); }

static uint64_t call(const char *name, const uint32_t *a)
{
    for (unsigned i = 0; i < g_nexports; i++) {
        if (!strcmp(g_exports[i].name, name)) {
            return g_exports[i].fn(&g_k, &g_f, a);
        }
    }
    printf("FAIL no export %s\n", name);
    exit(2);
}

/* a call's arguments in guest memory: the area starts again at each call */
static uint32_t g_at = SCRATCH;
static uint32_t take(uint32_t n)
{
    const uint32_t va = g_at;
    g_at += (n + 3) & ~3u;
    if (g_at > SCRATCH_END) {
        printf("FAIL scratch full\n");
        exit(2);
    }
    memset(g_mem + va, 0, n);
    return va;
}

/* an ANSI_STRING { Length, MaximumLength, Buffer } of s */
static uint32_t astr(const char *s)
{
    const uint32_t len = (uint32_t)strlen(s), buf = take(len + 1), va = take(8);
    memcpy(g_mem + buf, s, len + 1);
    *(uint16_t *)(g_mem + va) = (uint16_t)len;
    *(uint16_t *)(g_mem + va + 2) = (uint16_t)(len + 1);
    wr(va + 4, buf);
    return va;
}

/* OBJECT_ATTRIBUTES { RootDirectory, ObjectName, Attributes } */
static uint32_t oattr(const char *path)
{
    const uint32_t name = astr(path), va = take(12);
    wr(va + 4, name);
    wr(va + 8, 0x40);
    return va;
}

enum {
    FILE_OPEN = 1, FILE_CREATE = 2, FILE_OPEN_IF = 3, FILE_OVERWRITE_IF = 5,
    OPT_DIR = 0x01, SYNC = 0x20, NOT_DIR = 0x40,
    GENERIC_READ = (int)0x80000000u, GENERIC_WRITE = 0x40000000, DELETE = 0x00010000,
};
#define ST_OK 0u

static uint32_t nt_create(const char *path, uint32_t access, uint32_t share, uint32_t disp, uint32_t options,
                          uint32_t *handle)
{
    g_at = SCRATCH;
    const uint32_t h = take(4), iosb = take(8);
    const uint32_t a[9] = {h, access, oattr(path), iosb, 0, 0x80, share, disp, options};
    const uint32_t st = (uint32_t)call("NtCreateFile", a);
    *handle = st == ST_OK ? rd(h) : 0;
    return st;
}

static uint32_t nt_close(uint32_t handle)
{
    const uint32_t a[1] = {handle};
    return (uint32_t)call("NtClose", a);
}

/* NtWriteFile / NtReadFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length, ByteOffset) */
static uint32_t nt_io(const char *which, uint32_t handle, uint32_t buf, uint32_t len, int64_t off, uint32_t *done)
{
    g_at = SCRATCH;
    const uint32_t iosb = take(8), o = take(8);
    memcpy(g_mem + o, &off, 8);
    const uint32_t a[8] = {handle, 0, 0, 0, iosb, buf, len, off >= 0 ? o : 0};
    const uint32_t st = (uint32_t)call(which, a);
    if (done) {
        *done = rd(iosb + 4);
    }
    return st;
}

static uint32_t nt_delete(const char *path)
{
    g_at = SCRATCH;
    const uint32_t a[1] = {oattr(path)};
    return (uint32_t)call("NtDeleteFile", a);
}

static char g_root[256];

static bool exists(const char *fmt, ...)
{
    char p[1400];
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
        char p[1400];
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

#ifdef CACHE_DRIVE
#define PN "Partition5"
#define ROOT NC_MEM_ROOT
#else
#define PN "Partition1"
#define ROOT g_root
#endif
#define P1 "\\Device\\Harddisk0\\" PN

/* ---- the cases ---- */

static void test_files(void)
{
    const int before = g_fail;
    uint32_t h, n = 0;
    CHECK(nt_create(P1 "\\saves", GENERIC_READ, 3, FILE_CREATE, OPT_DIR | SYNC, &h) == ST_OK);
    CHECK(nt_close(h) == ST_OK);
    CHECK(nt_create(P1 "\\saves\\a.sav", GENERIC_WRITE, 0, FILE_CREATE, SYNC | NOT_DIR, &h) == ST_OK);
    memcpy(g_mem + BUF, "hello, xbox", 11);
    CHECK(nt_io("NtWriteFile", h, BUF, 11, 0, &n) == ST_OK && n == 11);
    CHECK(nt_close(h) == ST_OK);
    CHECK(exists("%s/" PN "/saves/a.sav", ROOT));
    /* the name in another case, as FATX finds it */
    CHECK(nt_create(P1 "\\SAVES\\A.SAV", GENERIC_READ, 1, FILE_OPEN, SYNC | NOT_DIR, &h) == ST_OK);
    memset(g_mem + BUF, 0, 64);
    CHECK(nt_io("NtReadFile", h, BUF, 64, 0, &n) == ST_OK && n == 11 && !memcmp(g_mem + BUF, "hello, xbox", 11));
    /* a second handle that wants to write while the first shares reading only */
    uint32_t h2;
    CHECK(nt_create(P1 "\\saves\\a.sav", GENERIC_WRITE, 3, FILE_OPEN, SYNC | NOT_DIR, &h2) == 0xC0000043u);
    CHECK(nt_close(h) == ST_OK);
    CHECK(nt_create(P1 "\\saves\\none.sav", GENERIC_READ, 1, FILE_OPEN, SYNC, &h) == 0xC0000034u);
    CHECK(nt_create(P1 "\\nowhere\\none.sav", GENERIC_READ, 1, FILE_OPEN, SYNC, &h) == 0xC000003Au);
    printf("%s files are made, written, read and shared\n", g_fail == before ? "PASS" : "FAIL");
}

/* A name the console takes and hosts don't, as it is on them: made, found again
 * in either case and listed under its own; and one put there by other means */
static uint32_t listed(uint32_t dir, const char *name)
{
    g_at = SCRATCH;
    const uint32_t info = take(0x40 + 256), iosb = take(8);
    for (uint32_t n = 0, restart = 1;; n++, restart = 0) {
        const uint32_t a[10] = {dir, 0, 0, 0, iosb, info, 0x40 + 255, 1, 0, restart};
        if ((uint32_t)call("NtQueryDirectoryFile", a) != ST_OK) {
            return 0;
        }
        const uint32_t len = rd(info + 0x3C);
        if (len == strlen(name) && !memcmp(g_mem + info + 0x40, name, len)) {
            return n + 1;
        }
    }
}

static void test_names(void)
{
    const int before = g_fail;
    static const struct {
        const char *name, *other, *host;
    } t[] = {{"donn\xE9" "es du jeu", "DONN\xC9" "ES DU JEU", "donn=E9es du jeu"},
             {" ", " ", "=20"},
             {"a.", "A.", "a=2E"},
             {"con.sav", "CON.SAV", "=63on.sav"}};
    uint32_t h, dir;
    CHECK(nt_create(P1 "\\names", GENERIC_READ, 3, FILE_CREATE, OPT_DIR | SYNC, &dir) == ST_OK);
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        char p[64];
        snprintf(p, sizeof(p), P1 "\\names\\%s", t[i].name);
        CHECK(nt_create(p, GENERIC_WRITE, 0, FILE_CREATE, SYNC | NOT_DIR, &h) == ST_OK && nt_close(h) == ST_OK);
        CHECK(exists("%s/" PN "/names/%s", ROOT, t[i].host));
        snprintf(p, sizeof(p), P1 "\\names\\%s", t[i].other);
        CHECK(nt_create(p, GENERIC_READ, 1, FILE_OPEN, SYNC | NOT_DIR, &h) == ST_OK && nt_close(h) == ST_OK);
        CHECK(listed(dir, t[i].name));
    }
#ifndef CACHE_DRIVE
    char p[1400];
    snprintf(p, sizeof(p), "%s/Partition1/names/\xC3\xA9t\xC3\xA9", g_root);
    FILE *f = fopen(p, "wb");
    CHECK(f && !fclose(f));
    CHECK(nt_create(P1 "\\names\\\xE9t\xE9", GENERIC_READ, 1, FILE_OPEN, SYNC | NOT_DIR, &h) == ST_OK && nt_close(h) == ST_OK);
    CHECK(listed(dir, "\xE9t\xE9"));
#ifdef __linux__
    /* the byte alone, as it was kept there up to 1.4.7 */
    snprintf(p, sizeof(p), "%s/Partition1/names/\xE0 moi", g_root);
    f = fopen(p, "wb");
    if (f) {                                /* (not every file system takes it) */
        fclose(f);
        CHECK(nt_create(P1 "\\names\\\xE0 moi", GENERIC_READ, 1, FILE_OPEN, SYNC | NOT_DIR, &h) == ST_OK && nt_close(h) == ST_OK);
        CHECK(listed(dir, "\xE0 moi"));
    }
#endif
#endif
    CHECK(nt_close(dir) == ST_OK);
    printf("%s names no host takes as they are\n", g_fail == before ? "PASS" : "FAIL");
}

/* The attributes of a name (NtQueryFullAttributesFile), read without opening
 * it, are those its open handle gives, and where there are none the answer is
 * the open's */
static uint32_t attributes(const char *path, uint8_t o[0x38])
{
    g_at = SCRATCH;
    const uint32_t oa = oattr(path), info = take(0x38), a[2] = {oa, info};
    const uint32_t st = (uint32_t)call("NtQueryFullAttributesFile", a);
    memcpy(o, g_mem + info, 0x38);
    return st;
}

static uint32_t as_opened(const char *path)
{
    uint8_t by_name[0x38], by_handle[0x38] = {0};
    uint32_t h;
    const uint32_t st = attributes(path, by_name), so = nt_create(path, 0, 7, FILE_OPEN, 0, &h);
    CHECK(st == so);
    if (so == ST_OK) {
        g_at = SCRATCH;
        const uint32_t iosb = take(8), info = take(0x38), a[5] = {h, iosb, info, 0x38, 34};
        CHECK(call("NtQueryInformationFile", a) == ST_OK);
        memcpy(by_handle, g_mem + info, 0x38);
        CHECK(nt_close(h) == ST_OK);
        memset(by_name + 8, 0, 8);      /* (the last access, which may move on) */
        memset(by_handle + 8, 0, 8);
        CHECK(!memcmp(by_name, by_handle, 0x38));
    }
    return st;
}

static void test_attributes(void)
{
    const int before = g_fail;
    uint32_t h, n = 0;
    CHECK(nt_create(P1 "\\facts", GENERIC_READ, 3, FILE_CREATE, OPT_DIR | SYNC, &h) == ST_OK && nt_close(h) == ST_OK);
    CHECK(nt_create(P1 "\\facts\\A long name for it.sav", GENERIC_WRITE, 3, FILE_CREATE, SYNC | NOT_DIR, &h) == ST_OK);
    CHECK(nt_io("NtWriteFile", h, BUF, 5000, 0, &n) == ST_OK && n == 5000);
    CHECK(as_opened(P1 "\\facts\\A long name for it.sav") == ST_OK);        /* open and written to */
    CHECK(nt_close(h) == ST_OK);
    uint8_t o[0x38];
    CHECK(attributes(P1 "\\facts\\A long name for it.sav", o) == ST_OK && *(uint64_t *)(o + 0x28) == 5000 &&
          *(uint64_t *)(o + 0x20) == 8192 && *(uint32_t *)(o + 0x30) == 0x80);
    CHECK(as_opened(P1 "\\facts\\A long name for it.sav") == ST_OK);
    CHECK(as_opened(P1 "\\FACTS\\a LONG name for IT.SAV") == ST_OK);
    CHECK(as_opened(P1 "\\facts") == ST_OK && as_opened(P1 "\\Facts\\") == ST_OK && as_opened(P1) == ST_OK);
    CHECK(attributes(P1 "\\facts", o) == ST_OK && *(uint32_t *)(o + 0x30) == 0x10);
    CHECK(as_opened(P1 "\\facts\\none.sav") == 0xC0000034u);
    CHECK(as_opened(P1 "\\facts\\ALONGN~1.SAV") == 0xC0000034u);          /* no name of the console's */
    CHECK(as_opened(P1 "\\facts\\*.sav") == 0xC0000034u);
    CHECK(as_opened(P1 "\\nowhere\\none.sav") == 0xC000003Au);
    as_opened(P1 "\\facts\\A long name for it.sav\\inside");
    static const char *const odd[] = {" ", "nul", "\xE9t\xE9.sav", "dots..."};
    for (size_t i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) {
        char p[128];
        snprintf(p, sizeof(p), P1 "\\facts\\%s", odd[i]);
        CHECK(as_opened(p) == 0xC0000034u);
        CHECK(nt_create(p, GENERIC_WRITE, 3, FILE_CREATE, SYNC | NOT_DIR, &h) == ST_OK && nt_close(h) == ST_OK);
        CHECK(as_opened(p) == ST_OK);
    }
    /* deleted while a handle has it open: neither opens nor tells it */
    CHECK(nt_create(P1 "\\facts\\gone.sav", GENERIC_WRITE | DELETE, 7, FILE_CREATE, SYNC | NOT_DIR, &h) == ST_OK);
    CHECK(nt_delete(P1 "\\facts\\gone.sav") == ST_OK);
    as_opened(P1 "\\facts\\gone.sav");
    CHECK(nt_close(h) == ST_OK);
    CHECK(as_opened(P1 "\\facts\\gone.sav") == 0xC0000034u);
    printf("%s a name's attributes are its handle's\n", g_fail == before ? "PASS" : "FAIL");
}

static void test_dotdot(void)
{
    const int before = g_fail;
    uint32_t h;
    /* ".." folds inside the object namespace: past a partition it names no device */
    CHECK(nt_create(P1 "\\..\\..\\..\\io_escape.txt", GENERIC_WRITE, 0, FILE_OPEN_IF, SYNC, &h) != ST_OK);
    CHECK(nt_create(P1 "\\saves\\..\\..\\..\\..\\..\\io_escape.txt", GENERIC_WRITE, 0, FILE_OPEN_IF, SYNC, &h) != ST_OK);
    g_at = SCRATCH;
    const uint32_t link[2] = {astr("\\??\\E:"), astr(P1)};
    CHECK((uint32_t)call("IoCreateSymbolicLink", link) == ST_OK);
    CHECK(nt_create("\\??\\E:\\..\\..\\..\\io_escape.txt", GENERIC_WRITE, 0, FILE_OPEN_IF, SYNC, &h) != ST_OK);
    CHECK(nt_create("\\??\\E:/../../../io_escape.txt", GENERIC_WRITE, 0, FILE_OPEN_IF, SYNC, &h) != ST_OK);
    CHECK(!exists("%s/io_escape.txt", g_root) && !exists("%s/../io_escape.txt", g_root) &&
          !exists("%s/../../io_escape.txt", g_root));
    /* and to another partition it is that partition's file */
    CHECK(nt_create("\\??\\E:\\saves\\..\\..\\Partition2\\b.txt", GENERIC_WRITE, 0, FILE_OPEN_IF, SYNC, &h) == ST_OK);
    CHECK(nt_close(h) == ST_OK);
    CHECK(exists("%s/Partition2/b.txt", g_root));
    printf("%s \"..\" never leaves the hard disk folder\n", g_fail == before ? "PASS" : "FAIL");
}

/* The target of a link, by the title's calls; "" when there is none */
static const char *link_to(const char *name)
{
    static char to[128];
    g_at = SCRATCH;
    const uint32_t oa[2] = {SCRATCH + 0x800, SCRATCH + 0x820};
    wr(oa[1] + 4, astr(name));
    to[0] = 0;
    if ((uint32_t)call("NtOpenSymbolicLinkObject", oa) == ST_OK) {
        const uint32_t h = rd(oa[0]), str = SCRATCH + 0x840;
        *(uint16_t *)(g_mem + str) = 0;
        *(uint16_t *)(g_mem + str + 2) = sizeof(to) - 1;
        wr(str + 4, SCRATCH + 0x880);
        const uint32_t q[3] = {h, str, 0};
        if ((uint32_t)call("NtQuerySymbolicLinkObject", q) == ST_OK) {
            snprintf(to, sizeof(to), "%.*s", *(uint16_t *)(g_mem + str), (const char *)g_mem + SCRATCH + 0x880);
        }
        nt_close(h);
    }
    return to;
}

static uint32_t link_make(const char *name, const char *target)
{
    g_at = SCRATCH;
    const uint32_t link[2] = {astr(name), astr(target)};
    return (uint32_t)call("IoCreateSymbolicLink", link);
}

/* D: is the title's to make as it starts (the disc's root), but for one a
 * launcher started in a folder of its own: made by the kernel, it stays. */
static void test_links(void)
{
    const int before = g_fail;
    CHECK(link_make("\\??\\D:", "\\Device\\CdRom0") == ST_OK);
    CHECK(!strcmp(link_to("\\??\\D:"), "\\Device\\CdRom0"));
    CHECK(link_make("\\??\\D:", P1) == 0xC0000035u);
    CHECK(!strcmp(link_to("\\??\\d:"), "\\Device\\CdRom0"));
    nc_io_set_launch_dir("\\Device\\CdRom0\\TW");
    CHECK(link_make("\\??\\D:", "\\Device\\CdRom0") == 0xC0000035u);
    CHECK(!strcmp(link_to("\\??\\D:"), "\\Device\\CdRom0\\TW"));
    g_at = SCRATCH;
    const uint32_t name = astr("\\??\\D:");
    CHECK((uint32_t)call("IoDeleteSymbolicLink", &name) == ST_OK);
    CHECK(link_make("\\??\\D:", "\\Device\\CdRom0") == ST_OK);
    printf("%s a link stays as it was made, a launch's D: too\n", g_fail == before ? "PASS" : "FAIL");
}

/* A cache drive's format writes its FATX superblock to the partition raw:
 * the cluster size is kept per partition, for any partition a path can name. */
static void test_partitions(void)
{
    const int before = g_fail;
    static const char *const parts[] = {"\\Device\\Harddisk0\\Partition5", "\\Device\\Harddisk0\\Partition6",
                                        "\\Device\\Harddisk0\\Partition7", "\\Device\\Harddisk0\\Partition9"};
    for (unsigned i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        uint32_t h, n = 0;
        CHECK(nt_create(parts[i], GENERIC_READ | GENERIC_WRITE, 3, FILE_OPEN, SYNC, &h) == ST_OK);
        memset(g_mem + BUF, 0, 4096);
        memcpy(g_mem + BUF, "FATX", 4);
        wr(BUF + 4, 0x12345678);        /* the volume's id */
        wr(BUF + 8, 32);                /* sectors a cluster */
        CHECK(nt_io("NtWriteFile", h, BUF, 4096, 0, &n) == ST_OK && n == 4096);
        CHECK(nt_close(h) == ST_OK);
    }
    printf("%s a superblock written to any partition stays in the kernel's tables\n", g_fail == before ? "PASS" : "FAIL");
}

/* A drive by itself is its volume and not a folder, with a "\\" after it (the
 * name's or its link's) the folder at its root (#363). */
static void test_volumes(void)
{
    const int before = g_fail;
    uint32_t h;
#define P5 "\\Device\\Harddisk0\\Partition5"
    CHECK(nt_create(P5, GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &h) == 0xC0000103u);
    CHECK(nt_create(P5, GENERIC_READ, 3, FILE_OPEN, SYNC, &h) == ST_OK && nt_close(h) == ST_OK);
    CHECK(nt_create(P5 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &h) == ST_OK && nt_close(h) == ST_OK);
    CHECK(link_make("\\??\\Z:", P5) == ST_OK && link_make("\\??\\Y:", P5 "\\") == ST_OK &&
          link_make("\\??\\T:", P1 "\\saves") == ST_OK);
    CHECK(!strcmp(link_to("\\??\\Z:"), P5));
    CHECK(!strcmp(link_to("\\??\\Y:"), P5 "\\"));
    CHECK(nt_create("\\??\\z:", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &h) == 0xC0000103u);
    CHECK(nt_create("\\??\\Z:\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &h) == ST_OK && nt_close(h) == ST_OK);
    CHECK(nt_create("\\??\\Y:", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &h) == ST_OK && nt_close(h) == ST_OK);
    CHECK(nt_create("\\??\\T:", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &h) == ST_OK && nt_close(h) == ST_OK);
#undef P5
    printf("%s a drive by itself is no folder, its root is\n", g_fail == before ? "PASS" : "FAIL");
}

/* Partition0 is the disk raw: no file system to rename into or delete from. */
static void test_partition0(void)
{
    const int before = g_fail;
    uint32_t h;
    CHECK(nt_delete("\\Device\\Harddisk0\\Partition0\\x.bin") != ST_OK);
    CHECK(nt_create(P1 "\\saves\\move.sav", GENERIC_WRITE | DELETE, 0, FILE_OPEN_IF, SYNC | NOT_DIR, &h) == ST_OK);
    /* FILE_RENAME_INFORMATION { ReplaceIfExists, RootDirectory, FileName (an ANSI_STRING) } */
    g_at = SCRATCH;
    const uint32_t name = astr("\\Device\\Harddisk0\\Partition0\\moved.sav"), info = take(16), iosb = take(8);
    memcpy(g_mem + info + 8, g_mem + name, 8);
    const uint32_t a[5] = {h, iosb, info, 16, 10};
    CHECK((uint32_t)call("NtSetInformationFile", a) != ST_OK);
    CHECK(nt_close(h) == ST_OK);
    CHECK(exists("%s/" PN "/saves/move.sav", ROOT) && !exists("%s/Partition0", g_root));
    printf("%s nothing is renamed into or deleted from the raw disk\n", g_fail == before ? "PASS" : "FAIL");
}

/* A file renamed: within its drive, in place of another where it's asked for;
 * to another drive the console's kernel doesn't (a title copies it then) */
static uint32_t nt_rename(uint32_t h, const char *to, bool replace)
{
    g_at = SCRATCH;
    const uint32_t name = astr(to), info = take(16), iosb = take(8);
    wr(info, replace);
    memcpy(g_mem + info + 8, g_mem + name, 8);
    const uint32_t a[5] = {h, iosb, info, 16, 10};
    return (uint32_t)call("NtSetInformationFile", a);
}

static void test_rename(void)
{
    const int before = g_fail;
    uint32_t h, n;
    CHECK(nt_create(P1 "\\saves\\one.sav", GENERIC_READ | GENERIC_WRITE | DELETE, 0, FILE_CREATE, SYNC | NOT_DIR, &h) == ST_OK);
    memcpy(g_mem + BUF, "one", 3);
    CHECK(nt_io("NtWriteFile", h, BUF, 3, 0, &n) == ST_OK && n == 3);
    CHECK(nt_rename(h, P1 "\\saves\\two.sav", false) == ST_OK);
    CHECK(exists("%s/" PN "/saves/two.sav", ROOT) && !exists("%s/" PN "/saves/one.sav", ROOT));
    CHECK(nt_rename(h, P1 "\\saves\\a.sav", false) == 0xC0000035u);
    CHECK(nt_rename(h, P1 "\\saves\\a.sav", true) == ST_OK);
#ifdef CACHE_DRIVE
    CHECK(nt_rename(h, "\\Device\\Harddisk0\\Partition2\\other.sav", true) == 0xC00000D4u);
#else
    CHECK(nt_rename(h, "\\Device\\Harddisk0\\Partition5\\other.sav", true) == 0xC00000D4u);
#endif
    CHECK(nt_close(h) == ST_OK);
    CHECK(nt_create(P1 "\\saves\\A.sav", GENERIC_READ, 1, FILE_OPEN, SYNC | NOT_DIR, &h) == ST_OK);
    CHECK(nt_io("NtReadFile", h, BUF, 64, 0, &n) == ST_OK && n == 3 && !memcmp(g_mem + BUF, "one", 3));
    CHECK(nt_close(h) == ST_OK);
    printf("%s a file renamed keeps to its drive\n", g_fail == before ? "PASS" : "FAIL");
}

/* A title at a session's start with its cache drive, as XMountUtilityDrive
 * does: the drive the console's table (the disk's sector 4) has as its own,
 * used as it is or, where the title wants it clean, formatted; else drive
 * and table taken, and formatted. Then one file made there (name NULL:
 * none). */
static void mount_cache(uint32_t title, unsigned drive, bool clean, const char *name)
{
    char path[64], file[96];
    uint32_t h, n;
    CHECK(nt_create("\\Device\\Harddisk0\\Partition0", GENERIC_READ | GENERIC_WRITE, 3, FILE_OPEN, SYNC, &h) == ST_OK);
    CHECK(nt_io("NtReadFile", h, BUF, 512, 4 * 512, &n) == ST_OK && n == 512);
    const uint32_t at = 8 + drive * 12;
    if (rd(BUF) != 0x97315286u) {
        memset(g_mem + BUF, 0, 512);
        wr(BUF, 0x97315286u);
        wr(BUF + 4, 2);
        g_mem[BUF + 510] = 0x55;
        g_mem[BUF + 511] = 0xAA;
    }
    const bool own = rd(BUF + at) == title && rd(BUF + at + 4) == drive;
    wr(BUF + at, title);
    wr(BUF + at + 4, drive);
    wr(BUF + at + 8, 1);
    CHECK(nt_io("NtWriteFile", h, BUF, 512, 4 * 512, &n) == ST_OK && n == 512 && nt_close(h) == ST_OK);
    snprintf(path, sizeof(path), "\\Device\\Harddisk0\\Partition%u", drive + 3);
    CHECK(nt_create(path, GENERIC_READ | GENERIC_WRITE, 3, FILE_OPEN, SYNC, &h) == ST_OK);
    if (!own || clean) {
        memset(g_mem + BUF, 0, 4096);
        memcpy(g_mem + BUF, "FATX", 4);
        wr(BUF + 4, title);
        wr(BUF + 8, 32);
        g_k.title_id = title;
        CHECK(nt_io("NtWriteFile", h, BUF, 4096, 0, &n) == ST_OK && n == 4096);
    }
    CHECK(nt_close(h) == ST_OK);
    if (name) {
        snprintf(file, sizeof(file), "%s\\%s", path, name);
        CHECK(nt_create(file, GENERIC_WRITE, 0, FILE_OVERWRITE_IF, SYNC | NOT_DIR, &h) == ST_OK);
        memset(g_mem + BUF, (int)title, 4096);
        CHECK(nt_io("NtWriteFile", h, BUF, 4096, 0, &n) == ST_OK && n == 4096 && nt_close(h) == ST_OK);
    }
}

static bool cached(unsigned drive, const char *name)
{
    char p[96];
    snprintf(p, sizeof(p), NC_MEM_ROOT "/Partition%u/%s", drive + 3, name);
    return exists("%s", p);
}

/* The cache drives over sessions, each as another process has it: what a
 * title left is there the next time; not what one leaves that formats its
 * drive at each start; nor a session's with a savestate in it, which leaves
 * those from before and their table; and a drive given to another title
 * since is empty. */
static void test_cache_drives(void)
{
    const int before = g_fail;
    enum { KEEPS = 0x4D530004, CLEAN = 0x4D53004B, OTHER = 0x41410001 };
    const uint32_t was = g_k.title_id;
#define BEGIN(clear) nc_io_cache_drives_begin(g_root, clear)
#define END()                                                                                                          \
    do {                                                                                                               \
        nc_io_cache_drives_end();                                                                                      \
        CHECK(nc_io_cache_drives_wait(20000));                                                                         \
        nc_mem_drop();                                                                                                 \
    } while (0)
    /* emptied at each start: nothing of the session is written */
    BEGIN(true);
    mount_cache(KEEPS, 2, false, "map");
    mount_cache(CLEAN, 1, true, "one");
    CHECK(!exists("%s/Partition5/map", g_root) && cached(2, "map") && cached(1, "one"));
    END();
    CHECK(!cached(2, "map") && !exists("%s/cache-drives.bin.idx", g_root));
    BEGIN(false);
    CHECK(!cached(2, "map") && !cached(1, "one"));
    mount_cache(KEEPS, 2, false, "map");
    mount_cache(CLEAN, 1, true, "one");
    END();
    CHECK(!cached(2, "map") && exists("%s/cache-drives.bin.idx", g_root));
    BEGIN(false);
    CHECK(cached(2, "map") && cached(1, "one"));
    mount_cache(KEEPS, 2, false, NULL);
    CHECK(cached(2, "map"));
    mount_cache(CLEAN, 1, true, "two");             /* (its own again: it's one that always does) */
    CHECK(!cached(1, "one") && cached(1, "two"));
    END();
    BEGIN(false);
    CHECK(cached(2, "map") && !cached(1, "two"));
    mount_cache(CLEAN, 1, true, "three");
    END();
    BEGIN(false);
    CHECK(cached(2, "map") && !cached(1, "three"));
    /* a savestate's session: OTHER takes both, none of it stays */
    nc_io_cache_drives_state();
    mount_cache(OTHER, 2, false, "state");
    mount_cache(OTHER, 1, false, "state");
    CHECK(!cached(2, "map"));
    END();
    BEGIN(false);
    CHECK(cached(2, "map") && !cached(2, "state") && !cached(1, "state"));
    mount_cache(KEEPS, 2, false, NULL);
    CHECK(cached(2, "map"));
    /* given to another, and the session never got to its end */
    mount_cache(OTHER, 2, false, "lost");
    nc_mem_drop();
    BEGIN(false);
    CHECK(!cached(2, "map") && !cached(2, "lost"));
    mount_cache(KEEPS, 2, false, "map");
    END();
    BEGIN(false);
    CHECK(cached(2, "map"));
    END();
    BEGIN(true);
    CHECK(!cached(2, "map"));
    mount_cache(KEEPS, 2, false, "again");          /* (its own, never formatted since: used as it is) */
    END();
    BEGIN(false);
    CHECK(!cached(2, "map") && !cached(2, "again"));
    mount_cache(KEEPS, 2, false, "again");
    END();
    for (int i = 0; i < 2; i++) {
        BEGIN(false);
        CHECK(!cached(2, "map") && cached(2, "again"));
        END();
    }
    BEGIN(true);
    END();
    BEGIN(false);
    CHECK(!cached(2, "again") && nc_mem_usage(NC_MEM_ROOT "/Partition5", 512) == 0);
#undef BEGIN
#undef END
    g_k.title_id = was;
    printf("%s the cache drives over sessions\n", g_fail == before ? "PASS" : "FAIL");
}

/* A handle's number is the last one closed, as the console's kernel gives
 * them: a file closed and opened again has the same one, and what a title
 * reads by the first handle is that file (#528). With none closed it's the
 * lowest never given. The two low bits of a handle are the title's. The
 * order is in the table, for a state to keep; one without it (from before)
 * gives the lowest free first. */
static void test_handle_order(void)
{
    const int before = g_fail;
    uint32_t h[6], again, x;
    for (unsigned i = 0; i < 6; i++) {
        CHECK(nt_create(P1 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &h[i]) == ST_OK);
        CHECK(!i || h[i] == h[i - 1] + 4);
    }
    CHECK(nt_close(h[2]) == ST_OK);
    CHECK(nt_create(P1 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &again) == ST_OK && again == h[2]);
    CHECK(nt_close(h[1]) == ST_OK && nt_close(h[4]) == ST_OK && nt_close(h[0]) == ST_OK);
    CHECK(nt_close(h[4]) != ST_OK);         /* closed already: its place in the order stays */
    /* the table loaded from a state: the order with it */
    CHECK(nc_ob_more_reset(0));
    CHECK(nt_create(P1 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &x) == ST_OK && x == h[0]);
    CHECK(nt_create(P1 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &x) == ST_OK && x == h[4]);
    CHECK(nt_create(P1 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &x) == ST_OK && x == h[1]);
    CHECK(nt_create(P1 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &x) == ST_OK && x == h[5] + 4);
    CHECK(nc_ob_lookup(&g_k, h[3] | 1, NULL) == nc_ob_lookup(&g_k, h[3], NULL) && nc_ob_lookup(&g_k, h[3], NULL));
    CHECK(!nc_ob_lookup(&g_k, 0, NULL) && !nc_ob_lookup(&g_k, 3, NULL) && !nc_ob_lookup(&g_k, 0xFFFFFFFFu, NULL));
    CHECK(nt_close(x) == ST_OK);
    /* a state from before the order: what is free has no place in it */
    CHECK(nt_close(h[3] | 2) == ST_OK && nt_close(h[1]) == ST_OK);
    g_k.handle_table[0].type = g_k.handle_table[h[1] / 4].type = g_k.handle_table[h[3] / 4].type = NC_OB_THREAD;
    g_k.handle_table[x / 4].type = NC_OB_THREAD;
    CHECK(nc_ob_more_reset(0));
    CHECK(nt_create(P1 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &x) == ST_OK && x == h[1]);
    CHECK(nt_create(P1 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &x) == ST_OK && x == h[3]);
    CHECK(nt_create(P1 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &x) == ST_OK && x == h[5] + 4);
    CHECK(nt_close(x) == ST_OK);
    /* a list that goes round (a damaged state) is made again too */
    CHECK(nt_close(h[1]) == ST_OK && nt_close(h[3]) == ST_OK);
    g_k.handle_table[h[1] / 4].type = g_k.handle_table[0].type;
    CHECK(nc_ob_more_reset(0));
    CHECK(nt_create(P1 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &x) == ST_OK && x == h[1]);
    CHECK(nt_create(P1 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &x) == ST_OK && x == h[3]);
    for (unsigned i = 0; i < 6; i++) {
        CHECK(nt_close(h[i]) == ST_OK);
    }
    printf("%s a closed handle's number is the next one given\n", g_fail == before ? "PASS" : "FAIL");
}

/* The handle table grows past NcKernel's slots as it fills, as the
 * console's does: handles past them name their object and close. With every
 * handle there is taken, an open that gets none isn't open: its file's
 * share isn't held by nobody afterwards. */
static void test_handles(void)
{
    const int before = g_fail;
    static uint32_t held[NC_HANDLES_MAX];
    uint32_t h0 = 0, h, st;
    CHECK(nt_create(P1 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &h0) == ST_OK);
    enum NcObType type = NC_OB_TYPES;
    const uint32_t obj = nc_ob_lookup(&g_k, h0, &type);
    CHECK(obj && type == NC_OB_FILE);
    /* the folder's handles in every slot but the first (no handle 0) and h0's */
    unsigned n = 0;
    while (obj && n < NC_HANDLES_MAX && (h = nc_ob_handle(&g_k, obj, NC_OB_FILE)) != 0) {
        held[n++] = h;
    }
    CHECK(n == NC_HANDLES_MAX - 2);
    CHECK(nc_ob_more_slots() == NC_HANDLES_MAX - NC_HANDLES_FIXED);
    CHECK(n && held[n - 1] / 4 >= NC_HANDLES_FIXED && nc_ob_lookup(&g_k, held[n - 1], NULL) == obj);
    CHECK(nt_create(P1 "\\saves\\only.sav", GENERIC_WRITE, 0, FILE_OPEN_IF, SYNC | NOT_DIR, &h) ==
          NC_STATUS_INSUFFICIENT_RESOURCES);
    CHECK(n && nt_close(held[--n]) == ST_OK);
    CHECK(nt_create(P1 "\\saves\\only.sav", GENERIC_WRITE, 0, FILE_OPEN_IF, SYNC | NOT_DIR, &h) == ST_OK);
    CHECK(nt_close(h) == ST_OK);
    while (n) {
        CHECK(nt_close(held[--n]) == ST_OK);
    }
    CHECK(nt_close(h0) == ST_OK);
    CHECK(!nc_ob_lookup(&g_k, h0, NULL) && nt_close(h0) != ST_OK);
    /* a handle past the table is none */
    CHECK(!nc_ob_lookup(&g_k, NC_HANDLES_MAX * 4, NULL) && nt_close(NC_HANDLES_MAX * 4) != ST_OK);
    /* files open at once stop at the kernel's file slots (as many as the
     * table's fixed part), handles to spare: the next open fails with
     * nothing left open, and a close lets one more in */
    n = 0;
    while (n < NC_HANDLES_MAX && (st = nt_create(P1 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &h)) == ST_OK) {
        held[n++] = h;
    }
    CHECK(st == NC_STATUS_INSUFFICIENT_RESOURCES && n >= NC_HANDLES_FIXED - 8 && n <= NC_HANDLES_FIXED);
    CHECK(n && nt_close(held[--n]) == ST_OK);
    CHECK(nt_create(P1 "\\", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &h) == ST_OK);
    CHECK(nt_close(h) == ST_OK);
    while (n) {
        CHECK(nt_close(held[--n]) == ST_OK);
    }
    CHECK(nc_ob_more_reset(0));         /* the table as at power-on for the tests after */
    printf("%s the handle table grows to its limit; an open that gets no handle or file slot leaves nothing open\n",
           g_fail == before ? "PASS" : "FAIL");
}

/* A path through folders deep enough that the host's path is longer than
 * the kernel's buffers: no such path, and no byte past the buffer. Made on
 * the host directly (through the kernel a path that long can't be made);
 * skipped where the host can't hold one. */
#ifndef CACHE_DRIVE
static void test_long_path(void)
{
    const int before = g_fail;
    char host[1400], guest[600] = P1;
    int hl = snprintf(host, sizeof(host), "%s/Partition1", g_root);
    bool made = true;
    for (int i = 0; made && i < 4; i++) {
        char name[116];
        memset(name, 'a' + i, sizeof(name) - 1);
        name[sizeof(name) - 1] = 0;
        hl += snprintf(host + hl, sizeof(host) - (size_t)hl, "/%s", name);
        made = mkdir(host, 0775) == 0;
        snprintf(guest + strlen(guest), sizeof(guest) - strlen(guest), "\\%s", name);
    }
    if (!made || hl <= 512) {
        printf("skip a host path longer than the kernel's buffers (%s)\n",
               made ? "the folder's own path is too short for it" : "this host can't hold one");
        return;
    }
    uint32_t h;
    char path[700];
    snprintf(path, sizeof(path), "%s\\q\\r", guest);
    CHECK(nt_create(path, GENERIC_READ, 3, FILE_OPEN, SYNC, &h) != ST_OK);
    snprintf(path, sizeof(path), "%s\\q", guest);
    CHECK(nt_create(path, GENERIC_WRITE, 3, FILE_OPEN_IF, SYNC, &h) != ST_OK);
    CHECK(nt_delete(path) != ST_OK);
    printf("%s a host path longer than the kernel's buffers is no path\n", g_fail == before ? "PASS" : "FAIL");
}

/* A title's saves have each its own second, in the order they had, whatever
 * the host's folders say (#646); another folder's entries keep theirs */
static void test_save_dates(void)
{
    const int before = g_fail;
    static const char *const dir[] = {"UDATA/4156002d", "UDATA/other"}, *const name[] = {"AA", "BB", "CC", "DD"};
    static const long at[] = {1000000007, 1000000005, 1000000005, 1000000005};
    char p[600];
    snprintf(p, sizeof(p), "%s/Partition1/UDATA", g_root);
    mkdir(p, 0775);
    for (unsigned i = 0; i < 2; i++) {
        snprintf(p, sizeof(p), "%s/Partition1/%s", g_root, dir[i]);
        mkdir(p, 0775);
        for (unsigned s = 0; s < 4; s++) {
            snprintf(p, sizeof(p), "%s/Partition1/%s/%s", g_root, dir[i], name[s]);
            mkdir(p, 0775);
            const struct timespec ts[2] = {{.tv_sec = at[s]}, {.tv_sec = at[s]}};
            CHECK(utimensat(AT_FDCWD, p, ts, 0) == 0);
        }
        uint32_t h;
        CHECK(nt_create(i ? P1 "\\UDATA\\other" : P1 "\\UDATA\\4156002d", GENERIC_READ, 3, FILE_OPEN, OPT_DIR | SYNC, &h) == ST_OK);
        long got[4] = {0};
        for (unsigned s = 0; s < 4; s++) {
            CHECK(listed(h, name[s]));
            const uint32_t info = SCRATCH;
            const uint64_t t = (uint64_t)rd(info + 8 + 8 * 2 + 4) << 32 | rd(info + 8 + 8 * 2);
            got[s] = (long)(t / 10000000 - 11644473600ull);
        }
        CHECK(nt_close(h) == ST_OK);
        unsigned same = 0;
        for (unsigned s = 0; s < 4; s++) {
            same += got[s] == at[s];
            for (unsigned o = 0; o < s; o++) {
                CHECK(i || got[o] != got[s]);
            }
        }
        CHECK(i ? same == 4 : got[0] == 1000000011 && same == 1);
    }
    printf("%s a title's saves have each its own second\n", g_fail == before ? "PASS" : "FAIL");
}
#endif

/* A completion port lasts as long as a handle or an open file has it, in
 * whichever order they close (#922). */
static uint32_t port_for(uint32_t file, uint32_t *handle)
{
    const uint32_t port = nc_ob_create(&g_k, NC_OB_IOCOMPLETION, NC_PORT_SIZE);
    *handle = nc_ob_handle(&g_k, port, NC_OB_IOCOMPLETION);
    wr(BUF, *handle);
    wr(BUF + 4, 0x1234);
    const uint32_t a[5] = {file, SCRATCH, BUF, 8, 30 /* FileCompletionInformation */};
    CHECK((uint32_t)call("NtSetInformationFile", a) == ST_OK);
    return port;
}

static void test_ports(void)
{
    const int before = g_fail;
    uint32_t f[2], h, h2;
    for (int i = 0; i < 2; i++) {
        CHECK(nt_create(P1 "\\saves\\port.sav", GENERIC_READ, 3, FILE_OPEN_IF, NOT_DIR, &f[i]) == ST_OK);
    }
    const int slot = nc_io_async_slot(&g_k, nc_ob_lookup(&g_k, f[0], NULL));
    CHECK(slot >= 0);
    g_port_gone = 0;
    uint32_t port = port_for(f[0], &h);
    CHECK(slot >= 0 && nc_io_file_port((unsigned)slot)->port == port && nc_io_file_port((unsigned)slot)->key == 0x1234);
    CHECK(nt_close(h) == ST_OK && !g_port_gone);        /* the file still has it */
    CHECK(nt_close(f[0]) == ST_OK && g_port_gone == port);
    CHECK(slot >= 0 && !nc_io_file_port((unsigned)slot)->port);
    g_port_gone = 0;
    port = port_for(f[1], &h);
    const uint32_t port2 = port_for(f[1], &h2);         /* another in its place */
    CHECK(!g_port_gone);
    CHECK(nt_close(h) == ST_OK && g_port_gone == port); /* no file had it any more */
    g_port_gone = 0;
    CHECK(nt_close(f[1]) == ST_OK && !g_port_gone);
    CHECK(nt_close(h2) == ST_OK && g_port_gone == port2);
    printf("%s a completion port goes with its last handle and file\n", g_fail == before ? "PASS" : "FAIL");
}

/* No state while the title's save is being written, and one again once its
 * file, still open, has been left alone (Legacy of Kain: Defiance, #832) */
#ifndef CACHE_DRIVE
static void test_state_while_saving(void)
{
    const int before = g_fail;
    uint32_t h;
    CHECK(nt_create(P1 "\\saves\\open.sav", GENERIC_READ | GENERIC_WRITE, 3, FILE_OPEN_IF, SYNC | NOT_DIR, &h) == ST_OK);
    CHECK(!nc_io_state_drain(&g_k, 0));
    for (unsigned i = 0; i < 2; i++) {
        CHECK(nt_io("NtWriteFile", h, BUF, 16, 16 * i, NULL) == ST_OK);
        CHECK(nc_io_state_drain(&g_k, 0) != NULL);
        g_later_ns += 1500000000ull;
        CHECK(nc_io_state_drain(&g_k, 0) != NULL);
        g_later_ns += 1500000000ull;
        CHECK(!nc_io_state_drain(&g_k, 0));
    }
    CHECK(nt_io("NtWriteFile", h, BUF, 16, 32, NULL) == ST_OK);
    CHECK(nt_close(h) == ST_OK);
    CHECK(!nc_io_state_drain(&g_k, 0));
    printf("%s a state waits for the save being written, not for its file to close\n", g_fail == before ? "PASS" : "FAIL");
}
#endif

/* The open files in a savestate: a state names each by its place in the
 * hard disk folder, and one that names a place outside is refused. Last:
 * a refused load leaves no file open. */
static void test_state(void)
{
    const int before = g_fail;
    uint32_t h;
    CHECK(nt_create(P1 "\\saves\\state.sav", GENERIC_READ | GENERIC_WRITE, 3, FILE_OPEN_IF, SYNC | NOT_DIR, &h) == ST_OK);
    NcBuf b = {0};
    CHECK(nc_file_state_save(&b) && !b.fail);
    NcRd r = {b.p, b.len, 0, false};
    CHECK(nc_file_state_load(&r, NC_STATE_V_FILE));
    static const char was[] = PN "/saves/state.sav";
    static const char *const bad[] = {"../io_escape_state.sav", PN "/../../io_escape_state.sav",
                                      "/io_escape_state.sav", "C:\\io_escape_state.sav"};
    uint8_t *at = NULL;
    for (size_t i = 0; b.p && i + sizeof(was) <= b.len && !at; i++) {
        at = !memcmp(b.p + i, was, sizeof(was)) ? b.p + i : NULL;
    }
    CHECK(at);
    for (unsigned i = 0; at && i < sizeof(bad) / sizeof(bad[0]); i++) {
        memset(at, 0, 64);
        memcpy(at, bad[i], strlen(bad[i]));
        NcRd r2 = {b.p, b.len, 0, false};
        if (nc_file_state_load(&r2, NC_STATE_V_FILE)) {
            printf("FAIL a state's file at \"%s\" was opened\n", bad[i]);
            g_fail++;
        }
    }
    nc_buf_free(&b);
    printf("%s a state's file outside the hard disk folder is refused\n", g_fail == before ? "PASS" : "FAIL");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* a line is out before the sanitizer may stop the program */
    const char *tmp = getenv("TMP");
    char top[200];
    snprintf(top, sizeof(top), "%s/io_test_%d", tmp && tmp[0] ? tmp : ".", (int)getpid());
    snprintf(g_root, sizeof(g_root), "%s/a_hard_disk_folder_with_a_name_long_enough_for_the_path_test", top);
    mkdir(top, 0775);
    mkdir(g_root, 0775);

    g_ram = calloc(1, MEM);
    g_pte = calloc((size_t)1 << 20, sizeof(uint32_t));
    if (!g_ram || !g_pte) {
        return 2;
    }
    g_mem = (uint8_t *)((uintptr_t)g_ram - RAM_VA);
    for (uint32_t i = 0; i < MEM / NC_PAGE; i++) {
        g_pte[RAM_VA / NC_PAGE + i] = (i * NC_PAGE) | NC_PTE_VALID;
    }
    g_vm.base = g_mem;
    g_vm.phys = g_ram;
    g_vm.pte = g_pte;
    g_vm.ram_size = MEM;
    g_vm.phys_end = MEM;
    g_k.vm = &g_vm;
    g_disc.fd = -1;
    g_k.disc = &g_disc;
    g_f.r[NC_ESP] = SCRATCH;            /* (a log line's return address) */
    for (unsigned t = 0; t < NC_OB_TYPES; t++) {
        g_k.type_va[t] = 0x8000 + 16 * t;
    }
    nc_pool_init(&g_k, POOL, RAM_VA + MEM - POOL);
    nc_io_set_hdd_root(g_root);
    nc_ob_register(&g_k);
    nc_io_register(&g_k);

    test_files();
    test_names();
    test_attributes();
    test_dotdot();
    test_links();
#ifdef CACHE_DRIVE
    CHECK(exists(NC_MEM_ROOT "/Partition5/saves"));
#endif
    test_partitions();
#ifdef CACHE_DRIVE
    CHECK(!exists(NC_MEM_ROOT "/Partition5/saves"));    /* (formatted) */
    test_files();
#endif
    test_volumes();
    test_partition0();
    test_rename();
    test_cache_drives();
#ifdef CACHE_DRIVE
    test_files();                       /* (the drives emptied) */
#else
    test_save_dates();
    test_long_path();
    test_state_while_saving();
#endif
    test_handle_order();
    test_handles();
    test_ports();
    test_state();

    usleep(300000);                     /* the files closed on their thread */
    remove_tree(top);
    printf(g_fail ? "%d checks failed\n" : "all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
