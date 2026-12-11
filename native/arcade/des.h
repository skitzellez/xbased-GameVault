/*
 * xbased native core — DES (des.c), the cipher a Chihiro's DIMM board
 * decrypts its game with as it loads it from the GD-ROM: each 8-byte
 * block on its own (ECB), so any part of the image reads on its own.
 */
#ifndef NATIVE_ARCADE_DES_H
#define NATIVE_ARCADE_DES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NcArcDes {
    uint8_t k[16][8];       /* each round's 48 key bits, 6 at a time */
} NcArcDes;

/* key and blocks as FIPS 46 numbers them, bit 1 the top of the uint64 */
void nc_arc_des_key(NcArcDes *d, uint64_t key);
uint64_t nc_arc_des_encrypt(const NcArcDes *d, uint64_t block);
uint64_t nc_arc_des_decrypt(const NcArcDes *d, uint64_t block);

/* The DIMM board's way: its key's 8 bytes as the security chip gives
 * them (native/arcade/pic.c), each block read little-endian; n bytes of
 * buf (a multiple of 8) decrypted in place. */
void nc_arc_des_board_key(NcArcDes *d, const uint8_t key[8]);
void nc_arc_des_board_decrypt(const NcArcDes *d, void *buf, size_t n);
void nc_arc_des_board_encrypt(const NcArcDes *d, void *buf, size_t n);

#ifdef __cplusplus
}
#endif

#endif
