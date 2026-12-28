/*
 * xbased native core — the Chihiro's devices as a savestate keeps them
 * (native/state/arc.def): the media board (chihiro.c), the JVS I/O board
 * (jvs.c), the card readers (card.c, iccard.c) and the base board's two
 * AN2131s (baseboard.c), each module's own state as these types lay it out.
 */
#ifndef NATIVE_ARCADE_ARCSTATE_H
#define NATIVE_ARCADE_ARCSTATE_H

#include "native/arcade/chihiro.h"
#include "native/dev/usb.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct NcVm;
struct NcBuf;
struct NcRd;

/* the media board (chihiro.c) */
#define NC_MB_AREA 32
typedef struct {
    bool on;
    NcChihiroBootId id;
    uint32_t handshake;         /* port 0x4026, as written */
    uint8_t net[512];           /* 0x800000: the network commands' answers */
    uint8_t sys[512];           /* 0x900000: the system commands' answers */
    bool newer;                 /* the newer board */
    bool test_run;              /* the game's test mode: its test program, or what that chained to */
    uint32_t win_addr, win_mode, ind_addr, ind_mode, run, link;
    uint8_t cause;              /* port 0x40E0 */
    uint8_t nb[3][NC_MB_AREA];  /* the board's answer and command, its ring */
    uint8_t part[2][NC_MB_AREA];        /* the network part's answer and command */
} NcMbState;

/* the JVS I/O board (jvs.c) */
typedef struct {
    int kind;
    uint16_t game;          /* GDX-nnnn, 0 unknown */
    uint8_t address;        /* 0xFF: none yet */
    int resets;             /* reset commands in a row (it takes two) */
    uint16_t coins[2];      /* the slots' counters, 14 bits */
    bool coin_was[2];       /* the coin button held at the last read */
    bool test, service;
    bool test_pressed;      /* Test pressed in this run */
    uint8_t outputs;
    uint16_t wheel;                             /* channel 0 as last reported */
    /* free play: the game's own (its system settings), or else a coin as
     * Start is pressed (not more than one a second), Start then held back a
     * few reads and pressed a few, so the game sees the credit before the
     * press */
    bool free_play;
    uint32_t polls;         /* the reads of the players' inputs */
    uint32_t free_at[2];    /* the read of each player's last free coin */
    bool start_was[2];
    int start_hold[2];      /* reads left: START_HOLD..START_PRESS+1 released, START_PRESS..1 pressed */
    /* a driving cabinet's gear lever (LEVER_*), moved by player 1's paddles
     * (LB, the pad's white: down; RB, black: up) */
    int lever;
    int gear;               /* where it stays: the H gate's 0 (neutral) to 6, drive 0 or reverse 1 */
    bool paddle[2];         /* LB, RB at the last read */
} NcJvsIo;

/* the card reader (card.c) */
#define NC_CARD_TRACK 69
#define NC_CARD_TRACKS 3
typedef struct {
    bool seen;
    uint8_t rx[1024];
    int rx_len;
    uint8_t tx[1024];
    int tx_len;
    uint8_t cmd;
    int step;                   /* the running command's, 0 none */
    uint8_t param[512];
    int param_len;
    uint8_t pos, p, s;
    uint8_t out[512];           /* the command's data, in every packet until the next */
    int out_len;
    uint8_t track[NC_CARD_TRACKS][NC_CARD_TRACK];
    bool has[NC_CARD_TRACKS];
    int given_back;             /* polls since the machine gave the card back, -1 not */
} NcCardState;

/* the contactless card reader (iccard.c) */
#define NC_ICCARD_BLOCK 8
#define NC_ICCARD_BLOCKS 64
typedef struct {
    bool on;                    /* the run's cabinet has it */
    uint8_t rx[512];
    int rx_len;
    uint8_t tx[1024];
    int tx_len;
    bool field;                 /* its antenna on */
    bool in, locked;            /* its slot: a card, the lock */
    bool selected, asleep;      /* the card: with a handle, out of the searches */
    int given_back;             /* reads of the switch since the lock opened, -1 not */
    uint8_t data[NC_ICCARD_BLOCKS * NC_ICCARD_BLOCK];
} NcIcCardState;

/* the base board's AN2131s (baseboard.c) */
#define NC_BB_EPS 6
#define NC_BB_EEPROM1 0
#define NC_BB_EEPROM2 0x2000
#define NC_BB_EEPROM2_SIZE 0x100
#define NC_BB_MEM (NC_BB_EEPROM2 + NC_BB_EEPROM2_SIZE)
#define NC_BB_NV_SIZE (NC_BB_MEM + 0x10000)

typedef struct {
    const uint8_t *pos;     /* an IN transfer's bytes left, or where OUT ones go */
    uint8_t *wpos;
    int remain;
} NcBbEp;

typedef struct {
    NcUsbDev usb;
    NcBbEp in[NC_BB_EPS], out[NC_BB_EPS];
    /* the first EEPROM (8 KiB), the second (256 bytes: the Sega library's
     * system block twice, then the game's own) and the 8051's external
     * memory, as the file keeps them (NC_BB_*) */
    uint8_t nv[NC_BB_NV_SIZE];
    char nv_path[1024];         /* "": not kept */
    /* the JVS packets sent (request 0x20), and the replies they got */
    uint8_t jvs_in[32768];
    int jvs_in_len;
    uint8_t jvs_out[32768];
    int jvs_out_used, jvs_out_packets;
    /* the second board: its serial port's (uart 1's) four-byte packets */
    uint8_t uart_buf[256];
    uint8_t packet[4];
    int step, reply_len;
    bool centered;              /* the motor board centered its wheel (0xFC) */
    uint8_t reply[256];
    uint8_t mode;               /* uart 1: rs232 or MIDI (request 0x2e) */
    bool wheel_on;              /* the Maximum Tunes' wheel: powered (a driver output) */
    bool wheel_h;               /* its last message read: an answer ('H'), else its motor's */
    uint64_t wheel_frame, wheel_ns;     /* the frames drawn, the time then */
    uint8_t uart0_buf[256];     /* uart 0's received bytes read (request 0x1a) */
    struct NcVm *vm;            /* the machine's memory (the first board's) */
    bool wheel_rest;            /* a Maximum Tune: its wheel's rest in its settings (wheel_rest()) */
} NcBoard;

/* each module's state, for the section (arcstate.c); the JVS board's and
 * the card readers' with their lock held until the unlock */
NcMbState *nc_chihiro_state(void);
NcJvsIo *nc_jvs_state_lock(void);
void nc_jvs_state_unlock(void);
NcCardState *nc_card_state_lock(void);
void nc_card_state_unlock(void);
NcIcCardState *nc_iccard_state_lock(void);
void nc_iccard_state_unlock(void);
NcBoard *nc_baseboard_state(int which);     /* 0 the JVS board, 1 the serial one; NULL none */
/* a state's boards loaded: their file kept as the state has them */
void nc_baseboard_loaded(void);

/* the section (save.c): nothing in a run that isn't a Chihiro's */
bool nc_arc_state_save(struct NcBuf *b);
bool nc_arc_state_load(struct NcRd *r, unsigned v);

#ifdef __cplusplus
}
#endif

#endif
