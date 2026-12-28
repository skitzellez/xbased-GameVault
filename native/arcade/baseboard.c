/*
 * xbased native core — the Chihiro's base board on USB: its two AN2131s
 * with Sega's firmware's descriptors and vendor requests, as MAME's
 * ohci_hlean2131qc and ohci_hlean2131sc devices answer them
 * (src/mame/sega/chihiro.cpp). Each vendor request's data stage gives
 * the firmware's status (byte 0: 0 done, 0x99 not supported) and the port
 * pins it reads; the transfers it starts go on the bulk endpoints.
 * Its two EEPROMs and the 8051's external memory hold the game's settings
 * (the operator's menu, the guns' calibration, the bookkeeping): kept per
 * game in <hdd>/chihiro/<its save name>.nv (chihiro.h), the first EEPROM,
 * the second and the memory one after the other.
 */
#include "native/arcade/baseboard.h"
#include "native/arcade/arcstate.h"
#include "native/arcade/card.h"
#include "native/arcade/chihiro.h"
#include "native/arcade/iccard.h"
#include "native/arcade/jvs.h"
#include "native/arcade/profiles.h"
#include "native/core/nc.h"
#include "native/core/vm.h"
#include "native/kernel/kernel.h"
#include "native/core/irq.h"
#include "native/dev/usb.h"
#include "hw/xbox/hle/host.h"
#include "hw/xbox/hle/vk/back.h"

#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef O_BINARY
#define O_BINARY 0
#endif

#define EPS NC_BB_EPS
#define NV_EEPROM1 NC_BB_EEPROM1
#define NV_EEPROM2 NC_BB_EEPROM2
#define EEPROM2_SIZE NC_BB_EEPROM2_SIZE
#define NV_MEM NC_BB_MEM
#define NV_SIZE NC_BB_NV_SIZE

typedef NcBbEp Ep;

typedef NcBoard Board;

static const uint8_t k_jvs_dev[18] = {
    0x12, 0x01, 0x00, 0x01, 0x60, 0x00, 0x00, 0x40, 0xA3, 0x0C, 0x02, 0x00, 0x08, 0x01, 0x01, 0x02, 0x00, 0x01,
};
static const uint8_t k_jvs_cfg[9 + 9 + 10 * 7] = {
    0x09, 0x02, 0x58, 0x00, 0x01, 0x01, 0x00, 0x80, 0x96,
    0x09, 0x04, 0x00, 0x00, 0x0A, 0xFF, 0x00, 0x00, 0x00,
    0x07, 0x05, 0x01, 0x02, 0x40, 0x00, 0x00, 0x07, 0x05, 0x02, 0x02, 0x40, 0x00, 0x00,
    0x07, 0x05, 0x03, 0x02, 0x40, 0x00, 0x00, 0x07, 0x05, 0x04, 0x02, 0x40, 0x00, 0x00,
    0x07, 0x05, 0x05, 0x02, 0x40, 0x00, 0x00, 0x07, 0x05, 0x81, 0x02, 0x40, 0x00, 0x00,
    0x07, 0x05, 0x82, 0x02, 0x40, 0x00, 0x00, 0x07, 0x05, 0x83, 0x02, 0x40, 0x00, 0x00,
    0x07, 0x05, 0x84, 0x02, 0x40, 0x00, 0x00, 0x07, 0x05, 0x85, 0x02, 0x40, 0x00, 0x00,
};
static const uint8_t k_serial_dev[18] = {
    0x12, 0x01, 0x00, 0x01, 0x60, 0x01, 0x00, 0x40, 0xA3, 0x0C, 0x03, 0x00, 0x10, 0x01, 0x01, 0x02, 0x00, 0x01,
};
static const uint8_t k_serial_cfg[9 + 9 + 6 * 7] = {
    0x09, 0x02, 0x3C, 0x00, 0x01, 0x01, 0x00, 0x80, 0x96,
    0x09, 0x04, 0x00, 0x00, 0x06, 0xFF, 0x00, 0x00, 0x00,
    0x07, 0x05, 0x01, 0x02, 0x40, 0x00, 0x00, 0x07, 0x05, 0x02, 0x02, 0x40, 0x00, 0x00,
    0x07, 0x05, 0x03, 0x02, 0x40, 0x00, 0x00, 0x07, 0x05, 0x81, 0x02, 0x40, 0x00, 0x00,
    0x07, 0x05, 0x82, 0x02, 0x40, 0x00, 0x00, 0x07, 0x05, 0x83, 0x02, 0x40, 0x00, 0x00,
};
static const char *const k_strings[] = {"SEGA", "BASEBD"};

static void ep_in(Ep *e, const uint8_t *from, int n)
{
    e->pos = from;
    e->remain = n;
}

static void ep_out(Ep *e, uint8_t *to, int n)
{
    e->wpos = to;
    e->remain = n;
}

static void nv_wrote(Board *b, int off, int n);

/* Free play, as the operator would set it in the system's coin settings:
 * the Sega library's block in the second EEPROM ("ACBU0001", its 13 words'
 * byte sum, twice), whose coin settings' setting 10 is free play (the
 * games check its flag against their table of settings). The game writes
 * the block the first time it runs: free play from its second boot on,
 * Start's coin (jvs.c) before that. */
#define SYS_BLOCK 0x40
#define SYS_COINS 0x1C              /* the coin settings in a block */

static void free_play(Board *b)
{
    bool on = false;
    for (int c = 0; c < 2; c++) {
        uint8_t *e = b->nv + NV_EEPROM2 + c * SYS_BLOCK;
        unsigned sum = 0;
        for (int i = 12; i < SYS_BLOCK; i++) {
            sum += e[i];
        }
        if (memcmp(e, "ACBU0001", 8) || (e[8] | e[9] << 8) != 13 || (e[10] | e[11] << 8) != sum) {
            continue;
        }
        uint8_t *k = e + SYS_COINS;
        if (k[6] != 10 || k[7] != 1) {
            /* setting 10: free play, a coin a credit at every slot */
            k[6] = 10, k[7] = 1, k[8] = 1, k[9] = 1, k[10] = 0, k[11] = 1;
            sum = 0;
            for (int i = 12; i < SYS_BLOCK; i++) {
                sum += e[i];
            }
            e[10] = (uint8_t)sum, e[11] = (uint8_t)(sum >> 8);
            nv_wrote(b, NV_EEPROM2 + c * SYS_BLOCK, SYS_BLOCK);
        }
        on = true;
    }
    nc_jvs_set_free_play(on);
}

/* The Maximum Tunes steer by the wheel's channel less the center their
 * settings keep, which the cabinet's test mode sets to the wheel's rest; the
 * factory's is 0, where the wheel would only turn right. Their settings are
 * a file of the Sega library's in the 8051 memory: its name ("<id>0000"),
 * its size in words, then the settings (their byte sum past the first four,
 * the wheel's center, the gas and brake pedals' rests). The game reads them
 * once, as it starts: a center of 0 becomes our wheel's rest (0x8000)
 * before that, and when the game makes them anew (its first boot, the test
 * mode's data clear) in the game's own copy too, found by its bytes. */
#define WHEEL_REST 0x8000

/* The game's settings file in the 8051 memory, whole (its byte sum right):
 * the settings, their offset in the memory in *at and their size in *size;
 * NULL with none, or one not whole yet. */
static uint8_t *game_settings(Board *b, uint32_t *at, uint32_t *size)
{
    const NcChihiroBootId *id = nc_chihiro_game();
    if (!id) {
        return NULL;
    }
    char name[8];
    memcpy(name, id->game_id, 4);
    memcpy(name + 4, "0000", 4);
    uint8_t *m = b->nv + NV_MEM;
    for (uint32_t a = 0; a + 12 + 8 <= 0x10000; a += 4) {
        if (memcmp(m + a, name, 8)) {
            continue;
        }
        const uint32_t n = (nc_rd32(m + a + 8) & 0xFFFF) * 4u;
        uint8_t *s = m + a + 12;
        if (n < 10 || n > 0x10000 - (a + 12)) {
            return NULL;
        }
        uint32_t sum = 0;
        for (uint32_t i = 4; i < n; i++) {
            sum += s[i];
        }
        if (nc_rd32(s) != sum) {
            return NULL;
        }
        *at = a + 12;
        *size = n;
        return s;
    }
    return NULL;
}

static void wheel_rest(Board *b, bool made)
{
    uint32_t at, size;
    uint8_t *s = b->wheel_rest ? game_settings(b, &at, &size) : NULL;
    if (!s || nc_rd16(s + 4) != 0) {
        return;         /* not whole yet, or calibrated */
    }
    const uint32_t sum = nc_rd32(s);
    const uint32_t now = sum + (WHEEL_REST & 0xFF) + (WHEEL_REST >> 8);
    int copies = 0;
    if (made && b->vm) {
        /* the game's copy, and any other the library kept, as written */
        uint8_t *r = b->vm->phys;
        for (uint32_t pa = 0; pa + size <= b->vm->ram_size; pa += 4) {
            if (nc_rd32(r + pa) == sum && !memcmp(r + pa, s, size)) {
                nc_wr16(r + pa + 4, WHEEL_REST);
                nc_wr32(r + pa, now);
                hle_host_mem_set_dirty(pa, 6);
                copies++;
            }
        }
    }
    nc_wr16(s + 4, WHEEL_REST);
    nc_wr32(s, now);
    nv_wrote(b, NV_MEM + at, 6);
    nc_log("xbased-arcade", "base board: the wheel's rest kept as its center (%d copies in memory)", copies);
}

/* The Maximum Tunes want their card reader's heads cleaned a few days after
 * the last time: past that, every boot stops at "Please clean the card R/W"
 * until the operator runs the cleaning in the test mode (Card Test, a
 * cleaning card through the slot). Their settings keep the day the count
 * began (16 bits each: the year, the month, the day; then a 0 and a 1):
 * Maximum Tune's at 0x90, Maximum Tune 2's at 0xF4. Nine days after their
 * first boot Maximum Tune 1 and 2 Export stopped there; with that day moved
 * to today they started past it, as after a cleaning. Our reader has no
 * heads to get dirty: the day is the console clock's today as the game
 * starts. */
static void card_day(Board *b)
{
    const NcChihiroBootId *id = nc_chihiro_game();
    const uint32_t off = !b->wheel_rest || !id ? 0 : !memcmp(id->game_id, "SBHQ", 4) ? 0x90
                                                   : !memcmp(id->game_id, "SBKD", 4) ? 0xF4 : 0;
    uint32_t at, size;
    uint8_t *s = off ? game_settings(b, &at, &size) : NULL;
    if (!s || off + 8 > size) {
        return;
    }
    uint8_t *d = s + off;
    const unsigned y = nc_rd16(d), mo = nc_rd16(d + 2), dy = nc_rd16(d + 4);
    if (y < 2000 || y > 2199 || mo < 1 || mo > 12 || dy < 1 || dy > 31 || d[6] != 0 || d[7] != 1) {
        return;         /* not one: the game makes it as it starts */
    }
    const time_t t = (time_t)(nc_ke_system_time() / 10000000u) - (time_t)11644473600ll;
    struct tm tm;
    if (!gmtime_r(&t, &tm) || tm.tm_year + 1900 < 2001 ||
        (tm.tm_year + 1900 == (int)y && tm.tm_mon + 1 == (int)mo && tm.tm_mday == (int)dy)) {
        return;
    }
    nc_wr16(d, (uint16_t)(tm.tm_year + 1900));
    nc_wr16(d + 2, (uint16_t)(tm.tm_mon + 1));
    nc_wr16(d + 4, (uint16_t)tm.tm_mday);
    uint32_t sum = 0;
    for (uint32_t i = 4; i < size; i++) {
        sum += s[i];
    }
    nc_wr32(s, sum);
    nv_wrote(b, NV_MEM + at, 4);
    nv_wrote(b, NV_MEM + at + off, 6);
    nc_log("xbased-arcade", "base board: the card reader's cleaning count from %04u-%02u-%02u now from today", y, mo,
           dy);
}

/* The board's identity in its first EEPROM, as the factory left it (MAME's
 * ic10 dump): a 1 and 0xFE at 0x1F00, its serial number at 0x1F10, the
 * rest 0xFF. The library reads it as it starts, for the test mode's board
 * information; G-B.O.S. stops at "Error 5" without the 1 (#667). Written
 * where it's still empty (a new file, or one from before this). */
#define BOARD_ID 0x1F00

static void board_id(Board *b)
{
    uint8_t *e = b->nv + NV_EEPROM1 + BOARD_ID;
    bool empty = true;
    for (int i = 0; i < 0x20 && empty; i++) {
        empty = !e[i];
    }
    if (empty) {
        memset(e, 0xFF, 0x20);
        memcpy(e + 0x10, "AAEE-01A21000416", 16);
    }
    /* its first byte the board's region and the next its complement: 1
     * Japan, 2 USA, 3 Export, kept in the board and set by no game's test menu.
     * A disc's boot.id allows the regions by their bit (1 << region): Sega
     * Golf 2006 and OutRun 2 SP, both only for Japan, 0x02. The games take
     * their language from it: Ghost Squad's texts in English on an Export
     * board, Japanese on a Japanese one (#750), and The House of the Dead 3
     * offers its five languages in its game assignments only at 3; 4, as it
     * was, it took for a USA board (#771) */
    const char *r = getenv("NC_ARC_REGION");
    e[0] = r && !strcmp(r, "us") ? 0x02 : r && !strcmp(r, "export") ? 0x03 : 0x01;
    e[1] = (uint8_t)~e[0];
    nc_log("xbased-arcade", "board region: %s", e[0] == 3 ? "Export" : e[0] == 2 ? "USA" : "Japan");
}

/* The game's settings from its file, none (zeros) the first time */
static void nv_load(Board *b)
{
    const char *name = nc_chihiro_save_name();
    const char *hdd = nc_io_hdd_root();
    if (!name || !hdd || !hdd[0]) {
        return;
    }
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s/chihiro", hdd);
    mkdir(dir, 0755);
    snprintf(b->nv_path, sizeof(b->nv_path), "%s/%s.nv", dir, name);
    FILE *f = fopen(b->nv_path, "rb");
    if (f) {
        const size_t n = fread(b->nv, 1, sizeof(b->nv), f);
        fclose(f);
        nc_log("xbased-arcade", "base board: settings from %s (%zu bytes)", b->nv_path, n);
    }
    free_play(b);
    wheel_rest(b, false);
    card_day(b);
}

/* n bytes the game wrote at off: to the file too */
static void nv_wrote(Board *b, int off, int n)
{
    if (!b->nv_path[0] || n <= 0) {
        return;
    }
    const int fd = open(b->nv_path, O_WRONLY | O_CREAT | O_BINARY, 0644);
    if (fd < 0) {
        return;
    }
    struct stat st;
    if (fstat(fd, &st) == 0 && st.st_size < NV_SIZE) {
        /* new or short: all of it, so the parts not written yet read as zeros */
        pwrite(fd, b->nv, NV_SIZE, 0);
    } else {
        pwrite(fd, b->nv + off, (size_t)n, off);
    }
    close(fd);
}

/* the status bytes a request's data stage starts with */
static void status(uint8_t *data, int len, uint8_t pins_a, uint8_t pins_b)
{
    for (int i = 0; i < len; i++) {
        data[i] = (uint8_t)(0x50 ^ i);
    }
    if (len > 3) {
        data[1] = pins_a, data[2] = pins_b, data[3] = 0x53;
    }
}

/* the packets request 0x20 sent, each to its board, the replies kept for 0x19 */
static void jvs_packets(Board *b)
{
    const uint8_t *in = b->jvs_in;
    const int count = b->jvs_in_len > 1 ? in[1] : 0;
    int p = 2;
    for (int i = 0; i < count; i++) {
        p++;                                    /* a zero before each */
        if (p + 3 > b->jvs_in_len || in[p] != 0xE0) {
            break;
        }
        const int dest = in[p + 1], len = in[p + 2];
        p += 3;
        if (len < 1 || p + len > b->jvs_in_len) {
            break;
        }
        int sum = dest + len;
        for (int m = 0; m < len - 1; m++) {
            sum += in[p + m];
        }
        if ((sum & 0xFF) != in[p + len - 1]) {
            p += len;                           /* a bad checksum: not delivered */
            continue;
        }
        if (b->jvs_out_used < 2) {
            /* the replies' header: a status, their count */
            b->jvs_out_packets = 0;
            b->jvs_out[0] = 0, b->jvs_out[1] = 0;
            b->jvs_out_used = 2;
        }
        uint8_t *o = b->jvs_out + b->jvs_out_used;
        const int room = (int)sizeof(b->jvs_out) - b->jvs_out_used - 6;
        const int got = room > 8 ? nc_jvs_message((uint8_t)dest, in + p, len - 1, o + 5, room) : 0;
        if (got > 0) {
            int c = 0;
            for (int m = 0; m < got; m++) {
                c += o[5 + m];
            }
            o[5 + got] = (uint8_t)c;            /* its checksum */
            const int follow = got + 2;         /* the sync byte, the reply, the checksum */
            o[0] = (uint8_t)(dest == 0xFF ? 0 : dest);
            o[1] = 0;
            o[2] = (uint8_t)follow, o[3] = (uint8_t)(follow >> 8);
            o[4] = 0xE0;
            b->jvs_out_used += 4 + follow;
            b->jvs_out[1] = (uint8_t)++b->jvs_out_packets;
        }
        p += len;
    }
}

static int jvs_control(NcUsbDev *d, const uint8_t *setup, uint8_t *data, int len)
{
    Board *b = d->opaque;
    const uint8_t req = setup[1];
    const uint16_t value = nc_rd16(setup + 2), index = nc_rd16(setup + 4);
    /* the first pins: the board's own Test (bit 6) and Service (bit 7)
     * buttons, low while pressed, and its DIP switches (bits 1-4). Service
     * low would be held for good: the Maximum Tunes' test menus wait for
     * it to come up before the cursor moves again */
    status(data, len, 0xCB, (uint8_t)(0x52 | (nc_jvs_addressed() ? 0 : 3)));
    uint8_t st = 0;
    switch (req) {
    case 0x16:                                  /* the first EEPROM, read on endpoint 1 */
        ep_in(&b->in[1], b->nv + NV_EEPROM1 + (value & 0x1FFF),
              (index & 255) <= 0x2000 - (value & 0x1FFF) ? index & 255 : 0);
        break;
    case 0x17:                                  /* the second, on endpoint 2 */
        ep_in(&b->in[2], b->nv + NV_EEPROM2 + (value & 0xFF),
              (index & 255) <= EEPROM2_SIZE - (value & 0xFF) ? index & 255 : 0);
        break;
    case 0x18:                                  /* the 8051's external memory, on endpoint 3 */
        ep_in(&b->in[3], b->nv + NV_MEM + value, index <= 0x10000 - value ? index : 0);
        break;
    case 0x1D:                                  /* writes: the first EEPROM, on endpoint 1 */
        ep_out(&b->out[1], b->nv + NV_EEPROM1 + (value & 0x1FFF),
               (index & 255) <= 0x2000 - (value & 0x1FFF) ? index & 255 : 0);
        break;
    case 0x1E:                                  /* the second, on endpoint 2 */
        ep_out(&b->out[2], b->nv + NV_EEPROM2 + (value & 0xFF),
               (index & 255) <= EEPROM2_SIZE - (value & 0xFF) ? index & 255 : 0);
        break;
    case 0x1F:                                  /* the memory, on endpoint 3 */
        ep_out(&b->out[3], b->nv + NV_MEM + value, index <= 0x10000 - value ? index : 0);
        break;
    case 0x19:                                  /* the JVS replies, on endpoint 4 */
        if (len > 5) {
            data[4] = (uint8_t)b->jvs_out_used, data[5] = (uint8_t)(b->jvs_out_used >> 8);
        }
        ep_in(&b->in[4], b->jvs_out, b->jvs_out_used);
        b->jvs_out_used = 0;
        break;
    case 0x20:                                  /* JVS packets to send, on endpoint 4 */
        b->jvs_in_len = index < sizeof(b->jvs_in) ? index : (int)sizeof(b->jvs_in);
        ep_out(&b->out[4], b->jvs_in, b->jvs_in_len);
        break;
    case 0x30:                                  /* its interrupt on or off, a count of them */
        if (len > 5) {
            data[4] = (value & 255) == 0 ? 0 : (value & 255) < 128 ? 1 : data[4];
            data[5] = 0;
        }
        break;
    case 0x1C:                                  /* the clock chip: nothing to read, writes taken */
    case 0x24:
        break;
    default:
        st = 0x99;
        break;
    }
    if (len > 0) {
        data[0] = st;
    }
    return (setup[0] & 0x80) ? len : 0;
}

/* The motor board's effects (0xFB, the kind in the second byte's low four
 * bits, 0x10 the car's left side), as OutRun 2 picks them: 8 and 9 a
 * contact (9 the harder), 0xA a change of ground, 0xC to 0xF and 6, 7 the
 * ground's shake (resent as long as it lasts), 1 to 4 a spin, 0 none.
 * Player 1's controller shakes for them, the side's motor at the strength
 * and the other at half, for about as long as the game holds the effect
 * before it picks the next. A wheel with a motor of its own is pushed from
 * that side instead (the wheel turns away from it), or shaken for the
 * ground's. */
static const struct {
    uint16_t strength, ms;
    bool shake;
} k_drive_fx[16] = {
    [0x1] = {30000, 140}, [0x2] = {26000, 110}, [0x3] = {30000, 140}, [0x4] = {26000, 110},
    [0x6] = {22000, 170, true}, [0x7] = {16000, 170, true}, [0x8] = {40000, 140}, [0x9] = {56000, 280},
    [0xA] = {24000, 140}, [0xB] = {60000, 140}, [0xC] = {18000, 250, true}, [0xD] = {26000, 250, true},
    [0xE] = {18000, 250, true}, [0xF] = {26000, 130, true},
};
#define DRIVE_SHAKE_PERIOD 60

static void drive_effect(uint8_t fx)
{
    const uint16_t s = k_drive_fx[fx & 15].strength, half = s / 2, ms = s ? k_drive_fx[fx & 15].ms : 0;
    const bool left = (fx & 0x10) != 0;
    nc_pad_rumble_pulse(0, left ? s : half, left ? half : s, ms);
    if (k_drive_fx[fx & 15].shake) {
        nc_wheel_push(0, 0);
        nc_wheel_shake(half, DRIVE_SHAKE_PERIOD, ms);
    } else {
        nc_wheel_shake(0, 0, 0);
        nc_wheel_push((int16_t)(left ? half : -half), ms);
    }
}

/* The motor board's spring: 0x8B its stiffness in the first value's top
 * four bits (4 standing to 15, more as the car goes faster; the second
 * value is how quickly the board gets there), 0x87 where it pulls the wheel
 * to (255 less the wheel's position, the high bit first, 0x80 the middle;
 * before a race starts it follows the wheel, up to 0x58 either side, so the
 * wheel stays where it's left). A wheel with a motor of its own takes them
 * as its spring. */
#define DRIVE_SPRING_STEP 1400
static int g_drive_spring, g_drive_center;

/* the second board's serial port: a packet's answer (the motor board's),
 * its status twice (the low bits 0: fine, the game's alarms 1 to 3 else).
 * Its start as the games run it: 2 after a reset (0xFF), 1 to the motor's
 * setting (0x81) until the wheel is centered (0xFC, 3 while it does); 0 from
 * then on, OutRun 2 SP's drive takes any other as an alarm. A packet is the
 * command, two 7-bit values and their sum. */
static void serial_packet(Board *b)
{
    uint8_t r = 0;
    switch (b->packet[0]) {
    case 0xFF:
        r = 2, b->centered = false;
        g_drive_spring = g_drive_center = 0;
        nc_wheel_force_off();
        break;
    case 0x81: r = b->centered ? 0 : 1; break;
    case 0xFC: r = 3, b->centered = true; break;
    case 0xFB: drive_effect(b->packet[2]); break;
    case 0x8B:
        g_drive_spring = (b->packet[1] >> 3) * DRIVE_SPRING_STEP;
        nc_wheel_spring((int16_t)g_drive_spring, (int16_t)g_drive_center);
        break;
    case 0x87: {
        const int at = 0xFF - ((b->packet[1] & 1) << 7 | b->packet[2]);
        g_drive_center = (at - 0x80) * 256;
        nc_wheel_spring((int16_t)g_drive_spring, (int16_t)g_drive_center);
        break;
    }
    default: r = 0; break;
    }
    if (b->reply_len < (int)sizeof(b->reply)) {
        b->reply[b->reply_len++] = (uint8_t)(r | r << 4);
    }
}

/* uart 1 in rs232 mode: the Maximum Tunes' wheel, powered by the game's
 * driver output 7, says "C01" once it starts and "C06" once it stops (the
 * games wait 20 s for each, error E20 else); every packet the game sends it
 * gets where it is back ('H' and the position) */
#define SERIAL_RS232 1
#define WHEEL_POWER 0x80
#define WHEEL_APART_FRAMES 3
#define WHEEL_APART_NS 50000000ull

/* A Maximum Tune wheel packet (0xFF 0xFF, 0xFF 0x03, the spring, 0, the
 * damper, 0, the motor's torque signed, 0): its torque is mostly the
 * steering's own feel, a hit kicks it to the end and a scrape against a
 * wall shakes it packet to packet. That quick part, not the torque itself,
 * shakes player 1's controller (a packet every two frames: each keeps it
 * going a little longer than that). A wheel with a motor of its own gets
 * them all: the spring (more as the car goes faster, 0x48 to 0x60 in a
 * race, none after a crash), the damper (0x7E) and the torque, which turns
 * the wheel left when positive (back to the middle as it's turned right). */
#define WHEEL_SHAKE_MIN 8
#define WHEEL_SHAKE_MS 120
#define WHEEL_SPRING_STEP 160
#define WHEEL_DAMPER_STEP 64
#define WHEEL_TORQUE_STEP 258

static int g_wheel_torque = INT_MIN;    /* the last packet's, INT_MIN none yet */

static void wheel_packet(const uint8_t *p, int n)
{
    if (n < 10 || p[0] != 0xFF || p[1] != 0xFF) {
        return;
    }
    const int t = (int8_t)p[8], d = g_wheel_torque == INT_MIN ? 0 : abs(t - g_wheel_torque);
    g_wheel_torque = t;
    nc_wheel_spring((int16_t)((p[4] & 0x7F) * WHEEL_SPRING_STEP), 0);
    nc_wheel_damper((int16_t)((p[6] & 0x7F) * WHEEL_DAMPER_STEP));
    nc_wheel_push((int16_t)(-t * WHEEL_TORQUE_STEP), 0);
    if (d >= WHEEL_SHAKE_MIN) {
        const uint16_t s = (uint16_t)(d * 600 > 65535 ? 65535 : d * 600);
        nc_pad_rumble_pulse(0, s, s, WHEEL_SHAKE_MS);
    }
}

static void wheel_poll(Board *b)
{
    if (b->mode != SERIAL_RS232) {
        return;
    }
    const bool on = (nc_jvs_outputs() & WHEEL_POWER) != 0;
    if (on != b->wheel_on && b->reply_len + 6 <= (int)sizeof(b->reply)) {
        /* its motor's state when it changes: running (C01), stopped (C06) */
        const uint8_t m[6] = {'C', '0', on ? '1' : '6', 0, 0, 0};
        memcpy(b->reply + b->reply_len, m, sizeof(m));
        b->reply_len += (int)sizeof(m);
    }
    if (b->wheel_on && !on) {
        nc_wheel_force_off();
    }
    b->wheel_on = on;
}

/* the n bytes in buf, received by a serial port, for the game to read on an
 * endpoint, and their count in the request's answer */
static void uart_received(Board *b, int ep, const uint8_t *buf, int n, uint8_t *data, int len)
{
    if (len > 5) {
        data[1] = 0;
        data[4] = (uint8_t)n, data[5] = (uint8_t)(n >> 8);
    }
    ep_in(&b->in[ep], buf, n);
}

/* how much of a buffer of size bytes a request for index of them (0: all
 * there is) fills */
static int uart_room(int index, size_t size)
{
    return index == 0 || index > (int)size ? (int)size : index;
}

static int serial_control(NcUsbDev *d, const uint8_t *setup, uint8_t *data, int len)
{
    Board *b = d->opaque;
    const uint8_t req = setup[1];
    const uint16_t value = nc_rd16(setup + 2), index = nc_rd16(setup + 4);
    status(data, len, 0, 0x52);
    if (len > 7) {
        data[4] = 0, data[5] = 0, data[6] = 0x56, data[7] = 0x57;
    }
    uint8_t st = 0;
    switch (req) {
    case 0x16:                                  /* its EEPROM, on endpoint 1 */
        ep_in(&b->in[1], b->nv + NV_EEPROM1 + (value & 0x1FFF),
              (index & 255) <= 0x2000 - (value & 0x1FFF) ? index & 255 : 0);
        break;
    case 0x1A:                                  /* what uart 0 received (the card reader), on endpoint 2 */
        uart_received(b, 2, b->uart0_buf, nc_card_tx(b->uart0_buf, uart_room(index, sizeof(b->uart0_buf))), data, len);
        break;
    case 0x22:                                  /* bytes for uart 0 to send, on endpoint 2 */
        ep_out(&b->out[2], NULL, index);
        break;
    case 0x1B: {                                /* what uart 1 received, on endpoint 3 */
        if (nc_iccard_present()) {
            uart_received(b, 3, b->uart_buf, nc_iccard_tx(b->uart_buf, uart_room(index, sizeof(b->uart_buf))), data, len);
            break;
        }
        wheel_poll(b);
        int n = index == 0 || index > b->reply_len ? b->reply_len : index;
        if (b->mode == SERIAL_RS232 && n > 0) {
            /* the wheel's messages one a read, and one of the other kind
             * than the last only once the game drew a few frames since: its
             * library gathers what reads bring, and its parser takes all
             * that came since it last looked as one message, of its first
             * byte's kind (an answer and "C01" together lose the "C01") */
            const bool h = b->reply[0] == 'H';
            const uint64_t f = hle_back_swap_count(), now = nc_irq_now_ns();
            if (h != b->wheel_h && (f - b->wheel_frame < WHEEL_APART_FRAMES || now - b->wheel_ns < WHEEL_APART_NS)) {
                n = 0;
            } else {
                const int m = h ? 3 : 6;
                n = n < m ? n : m;
                b->wheel_h = h, b->wheel_frame = f, b->wheel_ns = now;
            }
        }
        memcpy(b->uart_buf, b->reply, (size_t)n);
        memmove(b->reply, b->reply + n, (size_t)(b->reply_len - n));
        b->reply_len -= n;
        uart_received(b, 3, b->uart_buf, n, data, len);
        break;
    }
    case 0x23:                                  /* bytes for uart 1 to send, on endpoint 3 */
        ep_out(&b->out[3], NULL, index);
        break;
    case 0x2E:                                  /* uart 1: rs232 or MIDI */
        b->mode = (uint8_t)value;
        break;
    case 0x2F:
        if (len > 4) {
            data[4] = b->mode;
        }
        break;
    case 0x30:
        if (len > 5) {
            data[4] = (value & 255) == 0 ? 0 : (value & 255) < 128 ? 1 : data[4];
            data[5] = 0;
        }
        break;
    case 0x17:
    case 0x1E:
        st = 0x90;
        break;
    case 0x1D:
    case 0x25:
    case 0x26:
    case 0x27:
    case 0x31:
        break;
    default:
        st = 0x99;
        break;
    }
    if (len > 0) {
        data[0] = st;
    }
    return (setup[0] & 0x80) ? len : 0;
}

static int board_data(NcUsbDev *d, bool in, int ep, uint8_t *buf, int len)
{
    Board *b = d->opaque;
    if (ep < 1 || ep >= EPS) {
        return in ? 0 : len;
    }
    if (in) {
        Ep *e = &b->in[ep];
        const int n = len < e->remain ? len : e->remain;
        if (n > 0) {
            memcpy(buf, e->pos, (size_t)n);
            e->pos += n;
            e->remain -= n;
        }
        return n > 0 ? n : 0;
    }
    Ep *e = &b->out[ep];
    const int n = len < e->remain ? len : e->remain;
    if (n <= 0) {
        return len;
    }
    if (d->dev_desc == k_jvs_dev && ep == 4) {
        memcpy(e->wpos, buf, (size_t)n);
        e->wpos += n;
        e->remain -= n;
        if (!e->remain) {
            jvs_packets(b);
        }
    } else if (d->dev_desc == k_jvs_dev && ep >= 1 && ep <= 3) {
        /* the EEPROMs, the memory: kept */
        memcpy(e->wpos, buf, (size_t)n);
        nv_wrote(b, (int)(e->wpos - b->nv), n);
        e->wpos += n;
        e->remain -= n;
        if (ep == 3 && !e->remain) {
            wheel_rest(b, true);
        }
    } else if (d->dev_desc == k_serial_dev && ep == 2) {
        nc_card_rx(buf, n);                     /* uart 0: the card reader */
        e->remain -= n;
    } else if (d->dev_desc == k_serial_dev && ep == 3 && nc_iccard_present()) {
        nc_iccard_rx(buf, n);                   /* uart 1: Gundam's */
        e->remain -= n;
    } else if (d->dev_desc == k_serial_dev && ep == 3 && b->mode == SERIAL_RS232) {
        e->remain -= n;                         /* the wheel's force: taken, */
        wheel_packet(buf, n);
        if (!e->remain && b->reply_len + 3 <= (int)sizeof(b->reply)) {
            /* and its answer, where it is ('H', big-endian) */
            const uint16_t at = nc_jvs_wheel();
            b->reply[b->reply_len++] = 'H';
            b->reply[b->reply_len++] = (uint8_t)(at >> 8);
            b->reply[b->reply_len++] = (uint8_t)at;
        }
    } else if (d->dev_desc == k_serial_dev && ep == 3) {
        e->remain -= n;
        for (int i = 0; i < n; i++) {
            const uint8_t c = buf[i];
            if (b->step == 0 && !(c & 0x80)) {
                continue;
            }
            b->packet[b->step++] = c;
            if (b->step == 4) {
                b->step = 0;
                serial_packet(b);
            }
        }
    }
    return n;
}

static void board_reset(NcUsbDev *d)
{
    Board *b = d->opaque;
    memset(b->in, 0, sizeof(b->in));
    memset(b->out, 0, sizeof(b->out));
    b->jvs_out_used = b->jvs_in_len = 0;
    b->reply_len = b->step = 0;
    b->wheel_on = false;
    if (d->dev_desc == k_serial_dev) {
        nc_card_reset();
        nc_iccard_reset();
        g_drive_spring = g_drive_center = 0;
        nc_wheel_force_off();
    }
}

static NcUsbDev *board_new(const char *name, const uint8_t *dev, const uint8_t *cfg, unsigned cfg_len,
                           int (*control)(NcUsbDev *, const uint8_t *, uint8_t *, int))
{
    Board *b = calloc(1, sizeof(*b));
    if (!b) {
        return NULL;
    }
    b->usb.name = name;
    b->usb.dev_desc = dev;
    b->usb.dev_desc_len = 18;
    b->usb.cfg_desc = cfg;
    b->usb.cfg_desc_len = cfg_len;
    b->usb.strings = k_strings;
    b->usb.nstrings = 2;
    b->usb.control = control;
    b->usb.data = board_data;
    b->usb.reset = board_reset;
    b->usb.opaque = b;
    b->usb.pending_addr = -1;
    return &b->usb;
}

/* the machine's first board, whose 8051 memory the games keep settings in */
static Board *g_jvs_board;

NcUsbDev *nc_baseboard_jvs_new(NcVm *vm)
{
    NcUsbDev *d = board_new("baseboard-jvs", k_jvs_dev, k_jvs_cfg, sizeof(k_jvs_cfg), jvs_control);
    if (d) {
        Board *b = d->opaque;
        const NcChihiroBootId *id = nc_chihiro_game();
        const NcArcGame *g = id ? nc_arc_game_boot(id->game_id) : NULL;
        b->vm = vm;
        b->wheel_rest = g && g->kind == NC_ARC_DRIVE && g->card;     /* the Maximum Tunes */
        nv_load(b);
        board_id(b);
        g_jvs_board = b;
    }
    return d;
}

bool nc_baseboard_mem(uint32_t addr, void *out, unsigned n)
{
    if (!g_jvs_board || addr > 0x10000 || n > 0x10000 - addr) {
        return false;
    }
    memcpy(out, g_jvs_board->nv + NV_MEM + addr, n);
    return true;
}

bool nc_baseboard_ram(uint32_t va, void *buf, unsigned n, bool write)
{
    NcVm *vm = g_jvs_board ? g_jvs_board->vm : NULL;
    for (unsigned i = 0; i < n; i++) {
        const uint32_t pa = vm ? nc_vm_phys(vm, va + i) : UINT32_MAX;
        if (pa == UINT32_MAX || pa >= vm->ram_size) {
            return false;
        }
    }
    uint8_t *p = buf;
    for (unsigned i = 0; i < n; i++) {
        const uint32_t pa = nc_vm_phys(vm, va + i);
        if (write) {
            vm->phys[pa] = p[i];
            hle_host_mem_set_dirty(pa, 1);
        } else {
            p[i] = vm->phys[pa];
        }
    }
    return true;
}

static Board *g_serial_board;

NcUsbDev *nc_baseboard_serial_new(void)
{
    NcUsbDev *d = board_new("baseboard-serial", k_serial_dev, k_serial_cfg, sizeof(k_serial_cfg), serial_control);
    if (d) {
        const NcChihiroBootId *id = nc_chihiro_game();
        const NcArcGame *g = id ? nc_arc_game_boot(id->game_id) : NULL;
        g_serial_board = d->opaque;
        nc_iccard_start(g && g->kind == NC_ARC_TWIN && g->card);
    }
    return d;
}

/* The run ended (chihiro.c nc_arc_end, OHCI's devices let go of): both
 * boards freed (their settings written as the game wrote them), the motor
 * board's and the wheel's last values as before the first run. */
void nc_baseboard_end(void)
{
    free(g_jvs_board);
    g_jvs_board = NULL;
    free(g_serial_board);
    g_serial_board = NULL;
    g_drive_spring = g_drive_center = 0;
    g_wheel_torque = INT_MIN;
}

NcBoard *nc_baseboard_state(int which)
{
    return which == 0 ? g_jvs_board : which == 1 ? g_serial_board : NULL;
}

void nc_baseboard_loaded(void)
{
    for (int i = 0; i < 2; i++) {
        Board *b = nc_baseboard_state(i);
        if (b) {
            /* the wheel's messages: kept apart from now on */
            b->wheel_frame = 0;
            b->wheel_ns = 0;
            if (b->nv_path[0]) {
                FILE *f = fopen(b->nv_path, "wb");
                if (f) {
                    fwrite(b->nv, 1, NV_SIZE, f);
                    fclose(f);
                }
            }
        }
    }
}
