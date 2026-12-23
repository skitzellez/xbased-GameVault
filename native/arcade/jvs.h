/*
 * xbased native core — a Chihiro's JVS I/O board (jvs.c): Sega's 837-13551,
 * two players' 13 switches each, two coin slots, eight analog channels and
 * six driver outputs, behind the base board (baseboard.c). Its inputs are
 * the players' controllers, laid out for the game's cabinet.
 */
#ifndef NATIVE_ARCADE_JVS_H
#define NATIVE_ARCADE_JVS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct NcArcGame;
/* The board as the machine starts: no address, no coins. game: the
 * cabinet's (its controls), NULL unknown. */
void nc_jvs_start(const struct NcArcGame *game);
/* the run ended: no game's I/O (chihiro.c nc_arc_end) */
void nc_jvs_end(void);
/* Every board on the bus has its address (the sense line). */
bool nc_jvs_addressed(void);
/* One packet the host sent to dest (0xFF: all), its commands (n bytes,
 * without the checksum): the reply as the bus carries it from the sync
 * byte on, without it and its checksum (0x00, its length, the status, the
 * reports) in out; its length, 0 when the board doesn't answer. */
int nc_jvs_message(uint8_t dest, const uint8_t *body, int n, uint8_t *out, int cap);

/* The cabinet's Test and Service buttons (the game's menu has them). */
void nc_jvs_set_test(bool down);
void nc_jvs_set_service(bool down);
/* The game's own free play is on (its system settings, baseboard.c): Start
 * needs no coin */
void nc_jvs_set_free_play(bool on);
/* Test was pressed in this run (the game leaves for the Sega boot program's
 * test menu then) */
bool nc_jvs_test_pressed(void);
/* The driver outputs the game set last (command 0x32's first byte) */
uint8_t nc_jvs_outputs(void);
/* The wheel's analog channel (0) as the game read it last, 0x8000 centre */
uint16_t nc_jvs_wheel(void);

#ifdef __cplusplus
}
#endif

#endif
