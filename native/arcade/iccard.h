/*
 * xbased native core — a contactless card reader and writer (iccard.c), the
 * one Gundam Battle Operating Simulator keeps its pilots on, on the base
 * board's uart 1. Its slot is the cabinet's: a switch says a card is in
 * (the I/O board's, player 1's third button) and a lock holds it there (its
 * driver output NC_ICCARD_LOCK). The card is a file beside the game's
 * settings (<its save name>.card), 64 blocks of 8 bytes.
 */
#ifndef NATIVE_ARCADE_ICCARD_H
#define NATIVE_ARCADE_ICCARD_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NC_ICCARD_SWITCH 0x0080     /* player 1's switches (jvs.c) */
#define NC_ICCARD_LOCK 0x40         /* the driver outputs' */

/* A run's boards made (baseboard.c), or gone: its cabinet has this reader. */
void nc_iccard_start(bool on);
/* The reader as its board starts it: the slot empty (the card's file has
 * all that was written on it). */
void nc_iccard_reset(void);
/* n bytes the game sent it. */
void nc_iccard_rx(const uint8_t *b, int n);
/* Its bytes for the game, at most cap of them in out: how many. */
int nc_iccard_tx(uint8_t *out, int cap);
/* The game reads the slot's switch: a card is in. */
bool nc_iccard_switch(void);
/* The game sets the slot's lock. */
void nc_iccard_lock(bool on);

/* For card.c, whose functions are the front end's for either reader. */
void nc_iccard_insert(void);
void nc_iccard_remove(void);
bool nc_iccard_present(void);       /* the run's cabinet has this reader */
bool nc_iccard_inside(void);

#ifdef __cplusplus
}
#endif

#endif
