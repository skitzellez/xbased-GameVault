/*
 * xbased native core — a magnetic card reader and writer (card.c), Sanwa's
 * kind the Maximum Tunes keep their players' cars on, on the base board's
 * uart 0. The game polls it (ENQ) and sends it commands (STX ... ETX); the
 * card is a file beside the game's settings (<its save name>.card), three
 * tracks of 69 bytes.
 */
#ifndef NATIVE_ARCADE_CARD_H
#define NATIVE_ARCADE_CARD_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The reader as the machine starts: empty, no command running. */
void nc_card_reset(void);
/* the run ended: the reader empty (chihiro.c nc_arc_end) */
void nc_card_end(void);
/* n bytes the game sent it. */
void nc_card_rx(const uint8_t *b, int n);
/* Its bytes for the game, at most cap of them in out: how many. */
int nc_card_tx(uint8_t *out, int cap);

/* The player's card: put in the slot (the game takes it when it wants a
 * card) or taken out of it. A card the machine holds is given back first. */
void nc_card_insert(void);
void nc_card_remove(void);
/* The game has a card reader (it talked to it in this run). */
bool nc_card_present(void);
/* A card is in the slot or the machine. */
bool nc_card_inside(void);

#ifdef __cplusplus
}
#endif

#endif
