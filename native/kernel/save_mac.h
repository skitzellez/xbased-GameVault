/*
 * xbased native core — saves a title encrypts under the console's MAC address
 * (its XNADDR's abEnet, the EEPROM's bytes 0x40-0x45). Moved to another
 * console as they are, the title reads them as damaged; signing them anew
 * isn't enough, they're encrypted anew for the console they go to.
 */
#ifndef XBASED_NATIVE_KERNEL_SAVE_MAC_H
#define XBASED_NATIVE_KERNEL_SAVE_MAC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Whether name (the file's own, no folders) in title_id's saves is one the
 * title encrypts under the console's MAC address. */
bool nc_save_mac_file(uint32_t title_id, const char *name);

/* The file's contents as on disk (its signature at 0 too, left as it is: the
 * caller signs the file anew) encrypted for the console with MAC to instead
 * of the one with MAC from. False, d unchanged: not that title's file, or
 * not one encrypted under from. */
bool nc_save_mac_recrypt(uint32_t title_id, const char *name, uint8_t *d, size_t n, const uint8_t from[6],
                         const uint8_t to[6]);

/* The saves under udata (a UDATA folder) of the console with MAC from made
 * the console with MAC to's, signed anew as xbased's kernel signs them (the
 * title key zeros; locked to the console with hd_key, those that were).
 * Returns how many. */
int nc_save_mac_move(const char *udata, const uint8_t from[6], const uint8_t to[6], const uint8_t hd_key[16]);

/* HMAC-SHA1 under a retail Xbox's certificate key (ex.c), the same on every
 * one: over a game's signature key, its first 16 bytes are the key the
 * game's saves are signed with on an Xbox, an Xbox 360 and xemu. */
void nc_cert_hmac(const uint8_t *data, size_t len, uint8_t out[20]);

#ifdef __cplusplus
}
#endif

#endif
