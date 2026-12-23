/*
 * xbased native core — the Sega Chihiro machine (chihiro.c): a game's
 * boot.id (the header its DIMM image starts with, a file at its root once
 * extracted), and the media board as the game sees it: its registers on the
 * LPC ports 0x4000-0x40FF and its communication area (\??\mbcom:), whose
 * commands it answers as a board that has loaded the game and is ready.
 */
#ifndef NATIVE_ARCADE_CHIHIRO_H
#define NATIVE_ARCADE_CHIHIRO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NC_CHIHIRO_BOOTID_SIZE 0x1E0    /* every game's is this size */

typedef struct NcChihiroBootId {
    char game_id[9];        /* "SBFZ" */
    char maker[33];         /* "SEGA-AM2 Co.,LTD" */
    char name[33];          /* "VIRTUA COP 3" */
    char exe[33];           /* the game's program, "\vc3.xbe" */
    char test[33];          /* its test mode's, "\vc3_t.xbe" */
    uint32_t regions;       /* bit 1 Japan, 2 USA, 3 export */
    uint8_t video;          /* its resolutions (a bit mask) */
    bool type3;             /* runs on a Type-3 board */
    int year, month, day;
} NcChihiroBootId;

/* A boot.id's bytes (n of them): false if they aren't one. */
bool nc_chihiro_bootid(const uint8_t *b, size_t n, NcChihiroBootId *out);
/* rel (a boot.id's "\A\V307.xbe", a .gdi's track) in the host folder dir,
 * into out: false if it isn't there. Where file names tell upper case from
 * lower, each name is matched without case: dumps name their files one way
 * and their boot.id or track list another (OutRun 2's \OUTRUN2.XBE is
 * outrun2.xbe, #792), which only Windows took as the same file. */
bool nc_arc_path(const char *dir, const char *rel, char *out, size_t cap);
/* The boot.id file in dir (a host folder): false if there's none. */
bool nc_chihiro_bootid_file(const char *dir, NcChihiroBootId *out);
/* The boot.id of the Chihiro game a host path belongs to: its folder, a
 * program in it, or one in a folder of it (Maximum Tune's A\V307.xbe).
 * False: none. */
bool nc_chihiro_bootid_of(const char *path, NcChihiroBootId *out);

/* The machine, for a Chihiro game's boot (before its devices start). */
void nc_chihiro_start(const NcChihiroBootId *id);
bool nc_chihiro_on(void);
/* The run is the game's test mode (the relaunch that started it says so):
 * its test program, or one that program chained to (Virtua Cop 3's runs
 * the game's own XBE in its test mode) */
void nc_chihiro_set_test_run(bool on);
bool nc_chihiro_test_run(void);
/* The run ended (native/dev nc_dev_end, after the USB devices are let go
 * of): the boards freed, the JVS I/O, the card reader and the media board
 * as before the first run. */
void nc_arc_end(void);
const NcChihiroBootId *nc_chihiro_game(void);
/* What the game's settings and cards are kept as (its id and its name,
 * "SBKD MAXIMUM TUNE 2 Ver.B EXP"), NULL with no game. */
const char *nc_chihiro_save_name(void);

/* The media board's LPC ports: true if port is one of them. */
bool nc_chihiro_port_in(uint16_t port, unsigned bytes, uint32_t *value);
bool nc_chihiro_port_out(uint16_t port, unsigned bytes, uint32_t value);

/* \??\mbcom: read and written at off (the guest's buffer, len bytes; a
 * hardware test's answer goes to the guest memory host maps). */
void nc_chihiro_com_read(uint32_t off, uint8_t *buf, uint32_t len);
void nc_chihiro_com_write(uint32_t off, const uint8_t *buf, uint32_t len, uint8_t *(*host)(void *ctx, uint32_t va),
                          void *ctx);

/* \??\mbsys: the media board's own storage, where the games keep what has
 * to last (OutRun 2 SP its rankings): read and written at off, kept in the
 * game's file next to its settings (<hdd>/chihiro/<save name>.mbsys). */
void nc_chihiro_sys_read(uint64_t off, uint8_t *buf, uint32_t len);
void nc_chihiro_sys_write(uint64_t off, const uint8_t *buf, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif
