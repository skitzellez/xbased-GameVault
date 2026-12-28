/*
 * The disc, kernel and USB tests: what the code under test calls in the
 * modules they leave out. No Chihiro and no GD-ROM image in them, so the
 * arcade's and the GD-ROM readers' calls (core/xdvdfs.c, core/fold_image.c,
 * kernel/io.c, dev/ohci.c) answer "not one"; the interrupt clock (a pad's
 * rumble pulse in dev/xid.c) is the host's monotonic one.
 */
#include "native/arcade/baseboard.h"
#include "native/arcade/chihiro.h"
#include "native/arcade/fatx.h"
#include "native/arcade/gdrom.h"
#include "native/arcade/jvs.h"
#include "native/arcade/profiles.h"
#include "native/core/chd_image.h"
#include "native/core/disc_cache.h"
#include "native/core/gdox_image.h"
#include "native/core/memscan.h"
#include "native/core/nbd_image.h"
#include "native/core/ram_image.h"

#include <string.h>
#include <time.h>

uint64_t nc_irq_now_ns(void);

uint64_t nc_irq_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

bool nc_chihiro_on(void)
{
    return false;
}

const NcChihiroBootId *nc_chihiro_game(void)
{
    return NULL;
}

bool nc_chihiro_bootid_file(const char *dir, NcChihiroBootId *out)
{
    (void)dir;
    (void)out;
    return false;
}

bool nc_arc_path(const char *dir, const char *rel, char *out, size_t cap)
{
    (void)dir;
    (void)rel;
    (void)out;
    (void)cap;
    return false;
}

void nc_chihiro_com_read(uint32_t off, uint8_t *buf, uint32_t len)
{
    (void)off;
    memset(buf, 0, len);
}

void nc_chihiro_com_write(uint32_t off, const uint8_t *buf, uint32_t len, uint8_t *(*host)(void *ctx, uint32_t va),
                          void *ctx)
{
    (void)off;
    (void)buf;
    (void)len;
    (void)host;
    (void)ctx;
}

void nc_chihiro_sys_read(uint64_t off, uint8_t *buf, uint32_t len)
{
    (void)off;
    memset(buf, 0, len);
}

void nc_chihiro_sys_write(uint64_t off, const uint8_t *buf, uint32_t len)
{
    (void)off;
    (void)buf;
    (void)len;
}

const NcArcGame *nc_arc_game_boot(const char *game_id)
{
    (void)game_id;
    return NULL;
}

void nc_jvs_start(const struct NcArcGame *game)
{
    (void)game;
}

NcUsbDev *nc_baseboard_jvs_new(struct NcVm *vm)
{
    (void)vm;
    return NULL;
}

NcUsbDev *nc_baseboard_serial_new(void)
{
    return NULL;
}

bool nc_gdrom_name(const char *path)
{
    (void)path;
    return false;
}

bool nc_fatx_image_name(const char *path)
{
    (void)path;
    return false;
}

NcFatx *nc_fatx_open_gdrom(const char *path)
{
    (void)path;
    return NULL;
}

void nc_fatx_close(NcFatx *v)
{
    (void)v;
}

uint32_t nc_fatx_root(const NcFatx *v)
{
    (void)v;
    return 0;
}

int nc_fatx_list(NcFatx *v, uint32_t cluster, NcFatxEntry **out)
{
    (void)v;
    (void)cluster;
    *out = NULL;
    return -1;
}

bool nc_fatx_read(NcFatx *v, uint32_t cluster, uint64_t off, void *buf, size_t len)
{
    (void)v;
    (void)cluster;
    (void)off;
    (void)buf;
    (void)len;
    return false;
}

bool nc_chd_gdrom(int fd)
{
    (void)fd;
    return false;
}

bool nc_gdox_is(int fd)
{
    (void)fd;
    return false;
}

bool nc_gdox_attach(int fd)
{
    (void)fd;
    return false;
}

void nc_gdox_detach(int fd)
{
    (void)fd;
}

bool nc_gdox_read(int fd, void *buf, size_t len, uint64_t off)
{
    (void)fd;
    (void)buf;
    (void)len;
    (void)off;
    return false;
}

uint64_t nc_gdox_size(int fd)
{
    (void)fd;
    return 0;
}

void nc_gdox_abort_wait(void)
{
}

/* the end of a run (core/xdvdfs.c nc_disc_abort and nc_disc_end, core/mods.c):
 * no network disc, RAM image or memory scan in these tests to let go of */
void nc_nbd_abort(void)
{
}

void nc_ram_image_end(void)
{
}

int nc_ram_image_result(void)
{
    return NC_RAM_NONE;
}

/* the disc's reads as they are, none kept in memory (disc_cache_test.c has
 * those) */
void nc_disc_cache_open(const NcDiscSource *src, uint64_t most)
{
    (void)src;
    (void)most;
}

void nc_disc_cache_close(void)
{
}

bool nc_disc_cache_read(void *buf, size_t len, uint64_t off)
{
    (void)buf;
    (void)len;
    (void)off;
    return false;
}

bool nc_disc_cache_holds(uint64_t off, size_t len)
{
    (void)off;
    (void)len;
    return false;
}

void nc_memscan_end(void)
{
}

/* the console at its own speed: no fast forward (core/irq.c) */
unsigned nc_speed(void)
{
    return 1;
}

uint64_t nc_speed_host(uint64_t t)
{
    return t;
}
