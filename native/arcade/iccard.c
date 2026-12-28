/*
 * xbased native core — a contactless card reader and writer (iccard.h), as
 * the game's own library talks to it. A command is a zero, its number, the
 * length of its data (two bytes, the high one first), the data and the XOR
 * of it all; the answer has a 0x10 in the zero's place and a status word
 * before its data. To use a card: the antenna on, a search, the ID of the
 * card found, that card selected (it gets a handle, in every command to it
 * from then on), its blocks read or written, and to sleep.
 *
 * The machine locks the card in its slot while it works with it. The lock
 * opened, a person takes the card a moment later: the game waits for that.
 */
#include "native/arcade/iccard.h"
#include "native/arcade/arcstate.h"
#include "native/arcade/chihiro.h"
#include "native/core/nc.h"
#include "native/kernel/kernel.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BLOCK NC_ICCARD_BLOCK
#define BLOCKS NC_ICCARD_BLOCKS
#define ID_BLOCK 0              /* the card's ID, never written */
#define NUMBER_BLOCK 4          /* the number printed on it, from its third byte */

/* the answers' status words: any of 0x8000 and up is an error to the game */
#define ST_OK 0x0000
#define ST_NO_CARD 0x8000
#define ST_ERROR 0x8001

#define HANDLE 1                /* the only card's */
#define HEAD 4                  /* a command's bytes before its data */
#define DATA_MAX 256

/* reads of the switch (one a frame) from the lock opened to the card gone */
#define TAKE_READS 45

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static NcIcCardState g = {.given_back = -1};

static uint8_t sum(const uint8_t *b, int n)
{
    uint8_t x = 0;
    for (int i = 0; i < n; i++) {
        x ^= b[i];
    }
    return x;
}

static void file_path(char *out, size_t cap)
{
    const char *name = nc_chihiro_save_name();
    const char *hdd = nc_io_hdd_root();
    out[0] = 0;
    if (name && hdd && hdd[0]) {
        snprintf(out, cap, "%s/chihiro/%s.card", hdd, name);
    }
}

static void card_save(void)
{
    char path[1100];
    file_path(path, sizeof(path));
    FILE *f = path[0] ? fopen(path, "wb") : NULL;
    if (!f) {
        return;
    }
    const bool ok = fwrite(g.data, 1, sizeof(g.data), f) == sizeof(g.data);
    if (fclose(f) == 0 && ok) {
        nc_log("xbased-arcade", "card: written to %s", path);
    }
}

/* A card as the machine that sells them gives it: its ID, and the number
 * printed on it (in BCD: 452, the last digit of the others' sum, eight
 * digits); the game writes the rest the first time it takes it */
static void card_new(void)
{
    uint8_t r[12];
    arc4random_buf(r, sizeof(r));
    memset(g.data, 0, sizeof(g.data));
    memcpy(g.data + ID_BLOCK * BLOCK, r, 6);
    g.data[ID_BLOCK * BLOCK + 6] = 0x12, g.data[ID_BLOCK * BLOCK + 7] = 0xE0;
    uint8_t *no = g.data + NUMBER_BLOCK * BLOCK + 2;
    int digits = 0;
    for (int i = 0; i < 4; i++) {
        const int hi = r[6 + i] / 16 % 10, lo = r[6 + i] % 16 % 10;
        no[2 + i] = (uint8_t)(hi << 4 | lo);
        digits += hi + lo;
    }
    no[0] = 0x45, no[1] = (uint8_t)(0x20 | digits % 10);
    nc_log("xbased-arcade", "card: a new one, number 452%x-%02x%02x%02x%02x", no[1] & 15, no[2], no[3], no[4], no[5]);
}

/* the card into the slot: its file's, or a new one */
static void card_load(void)
{
    char path[1100];
    file_path(path, sizeof(path));
    FILE *f = path[0] ? fopen(path, "rb") : NULL;
    const bool ok = f && fread(g.data, 1, sizeof(g.data), f) == sizeof(g.data);
    if (f) {
        fclose(f);
    }
    if (ok) {
        nc_log("xbased-arcade", "card: read from %s", path);
    } else {
        card_new();
        card_save();
    }
}

static void answer(uint8_t cmd, uint16_t status, const uint8_t *data, int n)
{
    uint8_t p[HEAD + 2 + DATA_MAX + 1];
    const int len = 2 + n;
    p[0] = 0x10, p[1] = cmd, p[2] = (uint8_t)(len >> 8), p[3] = (uint8_t)len;
    p[4] = (uint8_t)(status >> 8), p[5] = (uint8_t)status;
    if (n) {
        memcpy(p + 6, data, (size_t)n);
    }
    p[HEAD + len] = sum(p, HEAD + len);
    if (g.tx_len + HEAD + len + 1 <= (int)sizeof(g.tx)) {
        memcpy(g.tx + g.tx_len, p, (size_t)(HEAD + len + 1));
        g.tx_len += HEAD + len + 1;
    }
}

/* n blocks from first on, for the card the handle names: where they are in
 * it, NULL (the game gets the error) */
static uint8_t *blocks(uint8_t cmd, int handle, int first, int n)
{
    if (!g.in || !g.field || !g.selected || handle != HANDLE) {
        answer(cmd, ST_NO_CARD, NULL, 0);
        return NULL;
    }
    if (n < 1 || n * BLOCK > DATA_MAX - 2 || first + n > BLOCKS) {
        answer(cmd, ST_ERROR, NULL, 0);
        return NULL;
    }
    return g.data + first * BLOCK;
}

static void command(uint8_t cmd, const uint8_t *a, int n)
{
    const int w[3] = {n >= 2 ? a[0] << 8 | a[1] : 0, n >= 4 ? a[2] << 8 | a[3] : 0, n >= 6 ? a[4] << 8 | a[5] : 0};
    const bool awake = g.in && g.field && !g.asleep;
    switch (cmd) {
    case 0x11:                                  /* the kind of card to look for */
        answer(cmd, ST_OK, NULL, 0);
        break;
    case 0x14:                                  /* the antenna on, off */
    case 0x15:
        g.field = cmd == 0x14;
        g.selected = g.asleep = false;
        answer(cmd, ST_OK, NULL, 0);
        break;
    case 0x20:                                  /* a search: 1 every card, 0 the ones not asleep */
        if (w[0]) {
            g.asleep = false;
        }
        g.selected = false;
        answer(cmd, g.in && g.field && !g.asleep ? ST_OK : ST_NO_CARD, NULL, 0);
        break;
    case 0x21:                                  /* the ID of the card found */
        answer(cmd, awake ? ST_OK : ST_NO_CARD, g.data + ID_BLOCK * BLOCK, awake ? BLOCK : 0);
        break;
    case 0x22: {                                /* the card with an ID selected: its handle */
        static const uint8_t k_handle[2] = {0, HANDLE};
        g.selected = awake && n >= BLOCK && !memcmp(a, g.data + ID_BLOCK * BLOCK, BLOCK);
        answer(cmd, g.selected ? ST_OK : ST_NO_CARD, k_handle, g.selected ? 2 : 0);
        break;
    }
    case 0x34: {                                /* blocks read */
        const uint8_t *b = blocks(cmd, w[0], w[1], w[2]);
        if (b) {
            answer(cmd, ST_OK, b, w[2] * BLOCK);
        }
        break;
    }
    case 0x35: {                                /* blocks written */
        uint8_t *b = blocks(cmd, w[0], w[1], w[2]);
        if (!b) {
            break;
        }
        if (w[1] == ID_BLOCK || n < 6 + w[2] * BLOCK) {
            answer(cmd, ST_ERROR, NULL, 0);
            break;
        }
        memcpy(b, a + 6, (size_t)(w[2] * BLOCK));
        card_save();
        answer(cmd, ST_OK, NULL, 0);
        break;
    }
    case 0x27:                                  /* the card to sleep, until a search of them all */
        g.asleep = g.selected;
        g.selected = false;
        answer(cmd, ST_OK, NULL, 0);
        break;
    default:
        nc_log("xbased-arcade", "card reader: command %02x, unknown", cmd);
        answer(cmd, ST_ERROR, NULL, 0);
        break;
    }
}

/* the card out of the slot */
static void take(void)
{
    g.in = g.selected = g.asleep = false;
    g.given_back = -1;
}

void nc_iccard_start(bool on)
{
    pthread_mutex_lock(&g_lock);
    memset(&g, 0, sizeof(g));
    g.on = on;
    g.given_back = -1;
    pthread_mutex_unlock(&g_lock);
}

void nc_iccard_reset(void)
{
    nc_iccard_start(nc_iccard_present());
}

void nc_iccard_rx(const uint8_t *b, int n)
{
    pthread_mutex_lock(&g_lock);
    if (n > (int)sizeof(g.rx) - g.rx_len) {
        g.rx_len = 0;                           /* garbage: dropped */
        n = n < (int)sizeof(g.rx) ? n : (int)sizeof(g.rx);
    }
    memcpy(g.rx + g.rx_len, b, (size_t)n);
    g.rx_len += n;
    int at = 0;
    while (g.rx_len - at > HEAD) {
        const uint8_t *p = g.rx + at;
        const int len = p[2] << 8 | p[3], all = HEAD + len + 1;
        if (p[0] || len > DATA_MAX) {
            at++;                               /* not a command's start */
        } else if (g.rx_len - at < all) {
            break;                              /* the rest still to come */
        } else if (sum(p, all)) {
            at++;
        } else {
            command(p[1], p + HEAD, len);
            at += all;
        }
    }
    memmove(g.rx, g.rx + at, (size_t)(g.rx_len - at));
    g.rx_len -= at;
    pthread_mutex_unlock(&g_lock);
}

int nc_iccard_tx(uint8_t *out, int cap)
{
    pthread_mutex_lock(&g_lock);
    const int n = g.tx_len < cap ? g.tx_len : cap;
    memcpy(out, g.tx, (size_t)n);
    memmove(g.tx, g.tx + n, (size_t)(g.tx_len - n));
    g.tx_len -= n;
    pthread_mutex_unlock(&g_lock);
    return n;
}

bool nc_iccard_switch(void)
{
    pthread_mutex_lock(&g_lock);
    if (g.given_back >= TAKE_READS) {
        take();
    } else if (g.given_back >= 0) {
        g.given_back++;
    }
    const bool r = g.in;
    pthread_mutex_unlock(&g_lock);
    return r;
}

void nc_iccard_lock(bool on)
{
    pthread_mutex_lock(&g_lock);
    if (g.locked != on) {
        g.locked = on;
        g.given_back = !on && g.in ? 0 : -1;
    }
    pthread_mutex_unlock(&g_lock);
}

void nc_iccard_insert(void)
{
    pthread_mutex_lock(&g_lock);
    if (!g.in) {
        card_load();
        g.in = true;
        g.given_back = -1;
    }
    pthread_mutex_unlock(&g_lock);
}

void nc_iccard_remove(void)
{
    pthread_mutex_lock(&g_lock);
    take();
    pthread_mutex_unlock(&g_lock);
}

bool nc_iccard_present(void)
{
    pthread_mutex_lock(&g_lock);
    const bool r = g.on;
    pthread_mutex_unlock(&g_lock);
    return r;
}

bool nc_iccard_inside(void)
{
    pthread_mutex_lock(&g_lock);
    const bool r = g.in;
    pthread_mutex_unlock(&g_lock);
    return r;
}

NcIcCardState *nc_iccard_state_lock(void)
{
    pthread_mutex_lock(&g_lock);
    return &g;
}

void nc_iccard_state_unlock(void)
{
    pthread_mutex_unlock(&g_lock);
}
