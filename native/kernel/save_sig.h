/*
 * xbased native core — the saves of another console (an Xbox's, xemu's),
 * accepted as the game checks them.
 *
 * XAPI signs a save with HMAC-SHA1 under the title's key (roaming), and that
 * under the HD key for one locked to its console; xbased's console has its
 * own of both, so a save brought in reads as damaged. The import replaces the
 * signatures it can place, but each game has its own idea of what is signed
 * and where the signature goes. The game itself knows: it hashes the data
 * through the kernel (XcSHAInit / Update / Final, XcHMAC) and compares the
 * outcome with what the file holds. So for a game with such saves the same
 * data is hashed under the other console's keys too, and when that signature
 * is in the game's saves and xbased's isn't, it is the one the game gets.
 *
 * Only for the titles the import notes (<hdd>/imported/<title id>.txt).
 */
#ifndef XBASED_NATIVE_KERNEL_SAVE_SIG_H
#define XBASED_NATIVE_KERNEL_SAVE_SIG_H

#include "native/kernel/xc_crypto.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The title's saves in hdd came (some of them) from the console with HD key
 * hd (NULL: not known), signed there under title_key (NULL: the retail
 * consoles', worked out from the game's certificate). Added to its note. */
bool nc_save_sig_note(const char *hdd, uint32_t title_id, const uint8_t *title_key, const uint8_t *hd);

/* A title starts: its signature key and its alternate titles' (their IDs, 0
 * none) as its certificate has them, the HD key it runs with. Without a note
 * nothing below does more than the plain hash. */
void nc_save_sig_title(const char *hdd, uint32_t title_id, const uint8_t sig_key[16], const uint32_t alt_ids[16],
                       const uint8_t alt_keys[16][16], const uint8_t hd[16]);

/* The kernel's exports, ctx the context's address in the guest. */
void nc_save_sig_update(uint32_t ctx, NcSha1 *s, const uint8_t *d, size_t n);
void nc_save_sig_final(uint32_t ctx, NcSha1 *s, uint8_t out[20]);
void nc_save_sig_hmac(const uint8_t *key, size_t key_len, const uint8_t *in1, size_t len1, const uint8_t *in2,
                      size_t len2, uint8_t out[20]);

#ifdef __cplusplus
}
#endif

#endif
