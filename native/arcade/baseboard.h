/*
 * xbased native core — a Chihiro's base board (baseboard.c): its two
 * AN2131 USB controllers as their Sega firmware answers the game, the
 * first (on root port 1) the JVS bus's master and its EEPROMs, the second
 * (on root port 2) its serial ports, where a driving cabinet's motor board
 * listens. Without Sega's firmware: what it does is done here.
 */
#ifndef NATIVE_ARCADE_BASEBOARD_H
#define NATIVE_ARCADE_BASEBOARD_H

#include "native/dev/usb.h"

#ifdef __cplusplus
extern "C" {
#endif

struct NcVm;

/* the AN2131QC (vm: the machine's memory, where a game keeps its copy of
 * the settings it reads from the board) */
NcUsbDev *nc_baseboard_jvs_new(struct NcVm *vm);
NcUsbDev *nc_baseboard_serial_new(void);    /* the AN2131SC */
/* the run ended: both boards freed (chihiro.c nc_arc_end) */
void nc_baseboard_end(void);

/* n bytes of the first board's 8051 memory from addr, where the games keep
 * their settings (the guns' calibration); false: no board, or past its end */
bool nc_baseboard_mem(uint32_t addr, void *out, unsigned n);

/* n bytes of the game's own memory at va (the guns' calibration a game
 * keeps there), read into buf or (write) written from it; false: no machine
 * yet, or not all of it mapped */
bool nc_baseboard_ram(uint32_t va, void *buf, unsigned n, bool write);

#ifdef __cplusplus
}
#endif

#endif
