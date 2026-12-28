/*
 * xbased native core — the Chihiro's JVS I/O board, Sega's 837-13551, as
 * MAME's jvs13551 and jvsdev devices answer its commands
 * (src/mame/sega/jvs13551.cpp, src/devices/machine/jvsdev.cpp).
 */
#include "native/arcade/jvs.h"
#include "native/arcade/arcstate.h"
#include "native/arcade/baseboard.h"
#include "native/arcade/iccard.h"
#include "native/arcade/profiles.h"
#include "native/core/nc.h"
#include "native/dev/usb.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#define ID "SEGA ENTERPRISES,LTD.;I/O BD JVS;837-13551 ;Ver1.00;98/10"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static NcJvsIo g_io = {.address = 0xFF};
static unsigned g_unknown_logged;   /* the unknown commands logged (the first 10) */

#define START_PRESS 6
#define START_HOLD 12

enum {
    LEVER_NONE,
    LEVER_SPRING,           /* OutRun 2: up and down, back to the middle (player 2's up and down) */
    LEVER_DR,               /* Crazy Taxi: drive or reverse (player 1's up, down) */
    LEVER_H,                /* the Maximum Tunes: a six-speed H gate (the second byte's 0xF0) */
};

/* the H gate's positions as its switches show them: the left or right
 * column (0x20, 0x10), the upper or lower row (0x80, 0x40) */
static const uint16_t k_gate[7] = {0, 0x00A0, 0x0060, 0x0080, 0x0040, 0x0090, 0x0050};

static int lever_of(uint16_t game)
{
    switch (game) {
    case 2: return LEVER_DR;
    case 4: case 11: case 14: return LEVER_SPRING;
    case 8: case 9: case 15: case 16: return LEVER_H;
    default: return LEVER_NONE;
    }
}

void nc_jvs_start(const NcArcGame *game)
{
    pthread_mutex_lock(&g_lock);
    memset(&g_io, 0, sizeof(g_io));
    g_io.kind = game ? game->kind : NC_ARC_NONE;
    g_io.game = game ? game->number : 0;
    g_io.lever = g_io.kind == NC_ARC_DRIVE ? lever_of(g_io.game) : LEVER_NONE;
    g_io.address = 0xFF;
    pthread_mutex_unlock(&g_lock);
}

/* The run ended (chihiro.c nc_arc_end): no game's I/O, as before the first
 * run (each Chihiro run's nc_jvs_start sets it) */
void nc_jvs_end(void)
{
    pthread_mutex_lock(&g_lock);
    memset(&g_io, 0, sizeof(g_io));
    g_io.address = 0xFF;
    g_unknown_logged = 0;
    pthread_mutex_unlock(&g_lock);
}

bool nc_jvs_addressed(void)
{
    pthread_mutex_lock(&g_lock);
    const bool r = g_io.address != 0xFF;
    pthread_mutex_unlock(&g_lock);
    return r;
}

void nc_jvs_set_test(bool down)
{
    pthread_mutex_lock(&g_lock);
    g_io.test = down;
    g_io.test_pressed |= down;
    pthread_mutex_unlock(&g_lock);
}

void nc_jvs_set_free_play(bool on)
{
    pthread_mutex_lock(&g_lock);
    g_io.free_play = on;
    pthread_mutex_unlock(&g_lock);
}

bool nc_jvs_test_pressed(void)
{
    pthread_mutex_lock(&g_lock);
    const bool r = g_io.test_pressed;
    pthread_mutex_unlock(&g_lock);
    return r;
}

uint8_t nc_jvs_outputs(void)
{
    pthread_mutex_lock(&g_lock);
    const uint8_t r = g_io.outputs;
    pthread_mutex_unlock(&g_lock);
    return r;
}

uint16_t nc_jvs_wheel(void)
{
    pthread_mutex_lock(&g_lock);
    const uint16_t r = g_io.wheel ? g_io.wheel : 0x8000;
    pthread_mutex_unlock(&g_lock);
    return r;
}

void nc_jvs_set_service(bool down)
{
    pthread_mutex_lock(&g_lock);
    g_io.service = down;
    pthread_mutex_unlock(&g_lock);
}

/* -32768..32767 as a channel's 16 bits, the middle 0x8000 */
static uint16_t axis(int16_t v)
{
    return (uint16_t)(v + 32768);
}

/* 0..255 as a channel's 16 bits */
static uint16_t pedal(uint8_t v)
{
    return (uint16_t)(v * 257u);
}

/* A gun game's calibration: what its operator's Gun Adjustment screen
 * keeps, where each gun read its targets. The gun's channels cross the
 * frame's width and height across their 16 bits, the middle 0x8000; the
 * game maps a reading to the screen between the targets' readings, so the
 * aim the front end gives goes back through them, exact whatever the
 * operator set. Two kinds:
 *  - five targets (top, left, centre, right, bottom: x then y), in the
 *    frame's pixels from its middle, y up, in the base board's 8051 memory
 *    (Virtua Cop 3, Ghost Squad)
 *  - three a side (left, centre, right; top, centre, bottom), as the
 *    channels' high bytes, in the game's own memory as it uses them (House
 *    of the Dead 3). Its factory's leave some of the screen's edges out of
 *    reach (a reading's range ends before them): while the game has those,
 *    it gets a gun adjusted straight across instead, as an operator would */
enum { GUN_FIVE, GUN_THREE };

typedef struct {
    uint16_t game;          /* GDX-nnnn */
    uint8_t kind;
    uint32_t at[2];         /* each player's readings: five, in the 8051's memory; three, the game's */
    int16_t def[12];        /* the factory's: five, player 1's; three, each player's */
    float w, h;             /* the frame */
    float margin;           /* five: the targets this far in from its edges */
    int16_t t[3];           /* three: the targets, from the frame's middle (y up) */
    float step[2];          /* one of the game's readings (x, y), in the channel */
    uint16_t off;           /* both channels off the screen (a reload): past its right and bottom */
    /* the gun's switches besides its trigger (push 1): off the screen, LB's
     * (the Duke's white) and RB's (black, the mouse's middle button): the
     * weapon change and the pedal, or Ghost Squad's action and change */
    uint16_t sw_off, sw_lb, sw_rb;
    /* the switch a shot off the screen presses too: House of the Dead 3's
     * pump (its GRIP), its own reload. The game takes a shot off the screen
     * only once the gun has been off it a while (about a tenth of a second
     * or more), longer than the reload's quick tap or a quick pull gives it,
     * which then went unseen (#686); the pump reloads at once */
    uint16_t sw_pump;
} GunCal;

static const GunCal k_gun_cal[] = {
    /* Virtua Cop 3: Gun Adjustment's factory readings */
    {3, GUN_FIVE, {0x8478, 0x8490}, {5, 233, -318, 17, -10, 15, 242, 34, -10, -204}, 640, 480, 16, {0}, {128, 128},
     0xFFFF, 0x0100, 0x0080, 0x0040, 0},
    /* Ghost Squad: player 1's factory readings; a reading is a pixel */
    {12, GUN_FIVE, {0x8480, 0x8498}, {-55, 235, -318, 32, -63, 30, 207, 19, -60, -185}, 640, 480, 16, {0},
     {65536.0f / 640, 65536.0f / 480}, 0xFFFF, 0x0100, 0x0080, 0x0040, 0},
    /* House of the Dead 3: its guns' readings (x then y, three ints each);
     * push 3 its pump (Input Test's GRIP), LB's and a shot off the screen's */
    {1, GUN_THREE, {0x2CB5FC, 0x2CB630}, {2, 118, 220, 27, 136, 227, 18, 136, 243, 18, 128, 229}, 640, 480, 0,
     {-244, 0, 244}, {256, 256}, 0xFFFF, 0x0100, 0x0080, 0x0040, 0x0080},
};

static const GunCal *gun_cal(void)
{
    for (size_t n = 0; n < sizeof(k_gun_cal) / sizeof(k_gun_cal[0]); n++) {
        if (k_gun_cal[n].game == g_io.game) {
            return &k_gun_cal[n];
        }
    }
    return NULL;
}

/* three: the reading for s (pixels from the frame's middle) on one axis,
 * its targets t, the readings r there; the game takes
 * (v - r1) (t - t1) / (r - r1) + t1 on s's side, cut toward t1: the middle
 * of what reads s */
static float three_axis(float s, const int16_t t[3], const int32_t r[3])
{
    const float d = s > t[1] ? 0.5f : s < t[1] ? -0.5f : 0.0f;
    const int k = (s < t[1]) == (t[0] < t[1]) ? 0 : 2;     /* the target on s's side */
    return (float)r[1] + (s + d) * (float)(r[k] - r[1]) / (float)(t[k] - t[1]);
}

/* where (x, y) (0..1 across the frame, top to bottom) reads on player i's
 * gun: its channels */
static void gun_aim(int i, float x, float y, uint16_t *cx, uint16_t *cy)
{
    const GunCal *c = gun_cal();
    float vx, vy;
    if (!c) {
        /* a game not known here: the channels straight across the frame */
        vx = x * 65535.0f;
        vy = y * 65535.0f;
    } else if (c->kind == GUN_THREE) {
        int32_t r[6];
        /* y's targets: x's, as far up and down the frame */
        const int16_t ty[3] = {(int16_t)lrintf(c->t[2] * c->h / c->w), 0, (int16_t)-lrintf(c->t[2] * c->h / c->w)};
        bool got = nc_baseboard_ram(c->at[i], r, sizeof(r), false), factory = got;
        for (int k = 0; k < 6; k++) {
            factory = factory && r[k] == c->def[6 * i + k];
        }
        if (factory) {
            /* straight across: the targets' share of the frame, round the
             * middle of the readings' range */
            const float f = 2.0f * c->t[2] / c->w, half = 32768.0f / c->step[0];
            for (int a = 0; a < 2; a++) {
                r[3 * a + 0] = lrintf(half - f * half);
                r[3 * a + 1] = lrintf(half);
                r[3 * a + 2] = lrintf(half + f * half);
            }
            got = nc_baseboard_ram(c->at[i], r, sizeof(r), true);
        }
        if (!got || r[0] == r[1] || r[1] == r[2] || r[3] == r[4] || r[4] == r[5]) {
            vx = x * 65535.0f;      /* no readings to go by */
            vy = y * 65535.0f;
        } else {
            /* the middle of the reading's step */
            vx = three_axis(x * c->w - c->w / 2, c->t, r) * c->step[0] + c->step[0] / 2;
            vy = three_axis(c->h / 2 - y * c->h, ty, r + 3) * c->step[1] + c->step[1] / 2;
        }
    } else {
        int16_t r[10];
        uint8_t b[20];
        const bool got = nc_baseboard_mem(c->at[i], b, sizeof(b));
        for (int k = 0; k < 10; k++) {
            r[k] = got ? (int16_t)(b[2 * k] | b[2 * k + 1] << 8) : 0;
        }
        /* top, left, centre, right, bottom; the factory's where they make no
         * sense (a fresh board's memory) */
        if (!(r[2] < r[4] && r[4] < r[6] && r[9] < r[5] && r[5] < r[1])) {
            memcpy(r, c->def, sizeof(r));
        }
        const float px = x * c->w, py = y * c->h, mx = c->w / 2, my = c->h / 2;
        const float sx = mx - c->margin, sy = my - c->margin;     /* centre to a target */
        const float ux = r[4] + (px - mx) * (px < mx ? r[4] - r[2] : r[6] - r[4]) / sx;
        const float uy = r[5] + (my - py) * (py < my ? r[1] - r[5] : r[5] - r[9]) / sy;
        /* the middle of the step the game reads the channel in */
        vx = 32768.0f + ux * 65536.0f / c->w + c->step[0] / 2.0f;
        vy = 32768.0f - uy * 65536.0f / c->h + c->step[1] / 2.0f;
    }
    *cx = (uint16_t)lrintf(fminf(fmaxf(vx, 1.0f), 65535.0f));
    *cy = (uint16_t)lrintf(fminf(fmaxf(vy, 1.0f), 65535.0f));
}

/* a player's two switch bytes: Start, Service, up, down, left, right,
 * push buttons 1-2; 3-7 in the second */
static uint16_t switches_of(unsigned player, const NcPadState *p)
{
    uint16_t v = 0;
    v |= (p->buttons & NC_PAD_START) ? 0x8000 : 0;
    v |= player == 0 && g_io.service ? 0x4000 : 0;
    v |= (p->buttons & NC_PAD_DPAD_UP) ? 0x2000 : 0;
    v |= (p->buttons & NC_PAD_DPAD_DOWN) ? 0x1000 : 0;
    v |= (p->buttons & NC_PAD_DPAD_LEFT) ? 0x0800 : 0;
    v |= (p->buttons & NC_PAD_DPAD_RIGHT) ? 0x0400 : 0;
    const GunCal *c = g_io.kind == NC_ARC_GUN ? gun_cal() : NULL;
    if (c) {
        /* the gun: its trigger (the front end's: RT, the mouse's buttons,
         * LT's shot off the screen), off the screen, its other buttons (LB,
         * the Duke's white; RB, black) */
        const bool out = !(p->buttons & NC_PAD_GUN_ONSCREEN);
        v |= p->analog[0] >= 0x80 ? 0x0200 : 0;
        v |= out ? c->sw_off : 0;
        v |= out && p->analog[0] >= 0x80 ? c->sw_pump : 0;
        v |= p->analog[5] >= 0x80 ? c->sw_lb : 0;
        v |= p->analog[4] >= 0x80 ? c->sw_rb : 0;
        return v;
    }
    if (g_io.lever) {
        /* a driving cabinet: A, B (and X) its buttons, the paddles its
         * gear lever, Y its view change; the Maximum Tunes' X their
         * Intrude Change (#807) */
        const bool y = p->analog[3] >= 0x80;
        v |= p->analog[0] >= 0x80 ? 0x0200 : 0;
        v |= p->analog[1] >= 0x80 ? 0x0100 : 0;
        switch (g_io.lever) {
        case LEVER_SPRING:
            v |= p->analog[2] >= 0x80 ? 0x0080 : 0;
            if (player == 0) {
                v |= y ? 0x1000 : 0;
            } else {
                v |= (g_io.paddle[1] ? 0x2000 : 0) | (g_io.paddle[0] ? 0x1000 : 0);
            }
            break;
        case LEVER_DR:
            v |= p->analog[2] >= 0x80 ? 0x0080 : 0;
            v |= player == 0 ? (g_io.gear ? 0x1000 : 0x2000) : 0;
            break;
        case LEVER_H:
            v |= player == 0 ? (uint16_t)(k_gate[g_io.gear] | (y ? 0x0002 : 0) | (p->analog[2] >= 0x80 ? 0x0001 : 0)) : 0;
            break;
        }
        return v;
    }
    v |= p->analog[0] >= 0x80 ? 0x0200 : 0;     /* A: push 1 */
    v |= p->analog[1] >= 0x80 ? 0x0100 : 0;     /* B: push 2 */
    v |= p->analog[2] >= 0x80 ? 0x0080 : 0;     /* X: push 3 */
    v |= p->analog[3] >= 0x80 ? 0x0040 : 0;     /* Y: push 4 */
    v |= p->analog[4] >= 0x80 ? 0x0020 : 0;     /* black: push 5 */
    v |= p->analog[5] >= 0x80 ? 0x0010 : 0;     /* white: push 6 */
    return v;
}

/* a stick as a lever's switches: up, down, left, right */
static uint16_t lever_of_stick(int16_t x, int16_t y)
{
    const int t = 16384;
    return (uint16_t)((y > t ? 0x2000 : 0) | (y < -t ? 0x1000 : 0) | (x < -t ? 0x0800 : 0) | (x > t ? 0x0400 : 0));
}

/* Gundam's two levers (#783): each a player's up, down, left, right, push
 * 1 (its trigger) and push 2 (the button on its top), the right lever
 * player 2's. One pad drives both: the left stick (or the d-pad), LT (or
 * A) and a click of the stick (or B) the left; the right stick, RT (or X)
 * and its click (or Y) the right. A second pad's d-pad, A and B still move
 * the right one, as player 2's controls */
static uint16_t twin_switches(unsigned player, const NcPadState p[2])
{
    const NcPadState *a = &p[0], *q = &p[player];
    uint16_t v = 0;
    v |= (q->buttons & NC_PAD_START) ? 0x8000 : 0;
    v |= player == 0 && g_io.service ? 0x4000 : 0;
    v |= (q->buttons & NC_PAD_DPAD_UP) ? 0x2000 : 0;
    v |= (q->buttons & NC_PAD_DPAD_DOWN) ? 0x1000 : 0;
    v |= (q->buttons & NC_PAD_DPAD_LEFT) ? 0x0800 : 0;
    v |= (q->buttons & NC_PAD_DPAD_RIGHT) ? 0x0400 : 0;
    v |= q->analog[0] >= 0x80 ? 0x0200 : 0;
    v |= q->analog[1] >= 0x80 ? 0x0100 : 0;
    if (player == 0) {
        v |= nc_iccard_switch() ? NC_ICCARD_SWITCH : 0;
        v |= lever_of_stick(a->lx, a->ly);
        v |= a->analog[6] >= 0x80 ? 0x0200 : 0;
        v |= (a->buttons & NC_PAD_LTHUMB) ? 0x0100 : 0;
    } else {
        v |= lever_of_stick(a->rx, a->ry);
        v |= a->analog[7] >= 0x80 || a->analog[2] >= 0x80 ? 0x0200 : 0;
        v |= (a->buttons & NC_PAD_RTHUMB) || a->analog[3] >= 0x80 ? 0x0100 : 0;
    }
    return v;
}

/* the eight channels from the two players' controllers, as the cabinet
 * wires its controls */
static void analogs_of(const NcPadState p[2], uint16_t ch[8])
{
    for (int i = 0; i < 8; i++) {
        ch[i] = 0x8000;
    }
    switch (g_io.kind) {
    case NC_ARC_DRIVE:
        ch[0] = axis(p[0].lx);              /* the wheel */
        ch[1] = pedal(p[0].analog[7]);      /* the accelerator: RT */
        ch[2] = pedal(p[0].analog[6]);      /* the brake: LT */
        break;
    case NC_ARC_GUN:
        for (int i = 0; i < 2; i++) {
            /* where each gun points: the player's light gun (the front
             * end's, its aim in the left stick, y up); off the screen a
             * reading the game puts past its edges */
            if (p[i].buttons & NC_PAD_GUN_ONSCREEN) {
                gun_aim(i, (p[i].lx / 32767.0f + 1.0f) / 2.0f, (1.0f - p[i].ly / 32767.0f) / 2.0f, &ch[2 * i],
                        &ch[2 * i + 1]);
            } else {
                const GunCal *c = gun_cal();
                ch[2 * i] = ch[2 * i + 1] = c ? c->off : 0;
            }
        }
        break;
    case NC_ARC_TWIN: {
        /* Gundam's pedal, on channel 1: LB or RB. At rest it reads the
         * middle, under the game's PEDAL MIN (its GAME ASSIGNMENTS: 140 of
         * 255); held, the top */
        const uint8_t b = p[0].analog[4] > p[0].analog[5] ? p[0].analog[4] : p[0].analog[5];
        ch[1] = (uint16_t)(0x8000 + b * 128);
        break;
    }
    case NC_ARC_BOARD: {
        /* Ollie King's board: its swing, the lean that steers, on channel 1
         * (its input test's BOARD SWING), from the left stick across and the
         * d-pad's left and right, over the factory calibration (its BOARD
         * CALIBRATION: left 90H, centre 80H, right 70H). The generic layout
         * put the stick's up and down there: across, it never turned (#662). */
        int lean = p[0].lx;
        if (p[0].buttons & (NC_PAD_DPAD_LEFT | NC_PAD_DPAD_RIGHT)) {
            lean = p[0].buttons & NC_PAD_DPAD_LEFT ? -32767 : 32767;
        }
        ch[1] = (uint16_t)(0x8000 - lean * 0x1000 / 32767);
        break;
    }
    default:
        ch[0] = axis(p[0].lx), ch[1] = axis((int16_t)(-1 - p[0].ly));
        ch[2] = axis(p[0].rx), ch[3] = axis((int16_t)(-1 - p[0].ry));
        ch[4] = axis(p[1].lx), ch[5] = axis((int16_t)(-1 - p[1].ly));
        break;
    }
}

/* the gear lever as player 1's paddles move it: the H gate a position a
 * press, Crazy Taxi's drive or reverse where it was put */
static void lever_poll(const NcPadState *p)
{
    const bool down = p->analog[5] >= 0x80, up = p->analog[4] >= 0x80;
    if (g_io.lever == LEVER_H) {
        g_io.gear += up && !g_io.paddle[1] && g_io.gear < 6;
        g_io.gear -= down && !g_io.paddle[0] && g_io.gear > 0;
    } else if (g_io.lever == LEVER_DR && up != down) {
        g_io.gear = down;
    }
    g_io.paddle[0] = down, g_io.paddle[1] = up;
}

/* the coin buttons (Back): a coin as each is pressed; and free play's on
 * Start, the Start the game sees in p */
static void coins_poll(NcPadState p[2])
{
    g_io.polls++;
    for (int i = 0; i < 2; i++) {
        const bool down = (p[i].buttons & NC_PAD_BACK) != 0;
        if (down && !g_io.coin_was[i]) {
            g_io.coins[i] = (uint16_t)((g_io.coins[i] + 1) & 0x3FFF);
        }
        g_io.coin_was[i] = down;
        const bool start = (p[i].buttons & NC_PAD_START) != 0;
        if (start && !g_io.free_play && !g_io.start_was[i] && !g_io.start_hold[i] &&
            g_io.polls - g_io.free_at[i] > 60) {
            g_io.coins[i] = (uint16_t)((g_io.coins[i] + 1) & 0x3FFF);
            g_io.free_at[i] = g_io.polls;
            g_io.start_hold[i] = START_HOLD;
        }
        g_io.start_was[i] = start;
        if (g_io.start_hold[i]) {
            p[i].buttons &= (uint16_t)~NC_PAD_START;
            if (g_io.start_hold[i] <= START_PRESS) {
                p[i].buttons |= NC_PAD_START;
            }
            g_io.start_hold[i]--;
        }
    }
}

/* One command at s (left bytes): its reply's bytes at *d, the bytes it
 * took; 0 a bad parameter, -1 an unknown command */
static int command(const uint8_t *s, int left, uint8_t **d, uint8_t *end, const NcPadState p[2])
{
    uint8_t *o = *d;
    const int need = 32;
    if (end - o < need) {
        return 0;
    }
    const int was = g_io.resets;
    g_io.resets = 0;
    switch (s[0]) {
    case 0xF0:                                  /* reset: twice */
        if (left < 2 || s[1] != 0xD9) {
            return 0;
        }
        g_io.resets = was + 1;
        if (g_io.resets == 2) {
            g_io.address = 0xFF;
            g_io.coins[0] = g_io.coins[1] = 0;
            g_io.outputs = 0;
        }
        return 2;
    case 0x10: {                                /* its name */
        const int n = (int)sizeof(ID);
        if (end - o < n + 1) {
            return 0;
        }
        *o++ = 0x01;
        memcpy(o, ID, n);
        *d = o + n;
        return 1;
    }
    case 0x11:                                  /* command format version */
        *o++ = 0x01, *o++ = 0x11, *d = o;
        return 1;
    case 0x12:                                  /* JVS version */
        *o++ = 0x01, *o++ = 0x20, *d = o;
        return 1;
    case 0x13:                                  /* communication version */
        *o++ = 0x01, *o++ = 0x10, *d = o;
        return 1;
    case 0x14: {                                /* what it has */
        static const uint8_t f[] = {
            0x01, 2, 13, 0,                     /* switches: 2 players, 13 each */
            0x02, 2, 0, 0,                      /* coin slots: 2 */
            0x03, 8, 16, 0,                     /* analog: 8 channels, 16 bits */
            0x12, 6, 0, 0,                      /* driver outputs: 6 */
            0x00,
        };
        *o++ = 0x01;
        memcpy(o, f, sizeof(f));
        *d = o + sizeof(f);
        return 1;
    }
    case 0x20: {                                /* switches */
        if (left < 3 || s[1] > 2 || s[2] > 2) {
            return 0;
        }
        *o++ = 0x01;
        *o++ = g_io.test ? 0x80 : 0;            /* the system's: Test */
        for (int i = 0; i < s[1]; i++) {
            const uint16_t v = g_io.kind == NC_ARC_TWIN ? twin_switches((unsigned)i, p) : switches_of((unsigned)i, &p[i]);
            for (int j = 0; j < s[2]; j++) {
                *o++ = (uint8_t)(v >> ((1 - j) * 8));
            }
        }
        *d = o;
        return 3;
    }
    case 0x21:                                  /* coins */
        if (left < 2 || s[1] > 2) {
            return 0;
        }
        *o++ = 0x01;
        for (int i = 0; i < s[1]; i++) {
            *o++ = (uint8_t)(g_io.coins[i] >> 8), *o++ = (uint8_t)g_io.coins[i];
        }
        *d = o;
        return 2;
    case 0x22: {                                /* analog channels */
        if (left < 2 || s[1] > 8) {
            return 0;
        }
        uint16_t ch[8];
        analogs_of(p, ch);
        g_io.wheel = ch[0];
        *o++ = 0x01;
        for (int i = 0; i < s[1]; i++) {
            *o++ = (uint8_t)(ch[i] >> 8), *o++ = (uint8_t)ch[i];
        }
        *d = o;
        return 2;
    }
    case 0x30:                                  /* coins taken */
    case 0x31: {                                /* coins added */
        if (left < 4 || s[1] < 1 || s[1] > 2) {
            return 0;
        }
        const int n = s[2] << 8 | s[3];
        const int c = g_io.coins[s[1] - 1] + (s[0] == 0x30 ? -n : n);
        g_io.coins[s[1] - 1] = (uint16_t)(c < 0 ? 0 : c & 0x3FFF);
        *o++ = 0x01, *d = o;
        return 4;
    }
    case 0x32:                                  /* driver outputs */
        if (left < 2 || left < 2 + s[1] || s[1] > 1) {
            return 0;
        }
        g_io.outputs = s[1] ? s[2] & 0xFC : 0;
        if (g_io.kind == NC_ARC_TWIN) {
            nc_iccard_lock((g_io.outputs & NC_ICCARD_LOCK) != 0);
        }
        *o++ = 0x01, *d = o;
        return 2 + s[1];
    case 0x70:                                  /* Namco's own (the Maximum Tunes): its 0x18 */
        if (left < 6 || s[1] != 0x18) {
            return 0;
        }
        *o++ = 0x01, *o++ = 0xFF, *d = o;       /* four bytes taken, as Namco's board answers */
        return 6;
    default: {
        if (g_unknown_logged++ < 10) {
            nc_log("xbased-arcade", "jvs: command %02x, unknown", s[0]);
        }
        return -1;
    }
    }
}

int nc_jvs_message(uint8_t dest, const uint8_t *body, int n, uint8_t *out, int cap)
{
    if (cap < 8 || n < 1) {
        return 0;
    }
    NcPadState p[2];
    nc_pad_get(0, &p[0]);
    nc_pad_get(1, &p[1]);
    pthread_mutex_lock(&g_lock);
    coins_poll(p);
    lever_poll(&p[0]);
    uint8_t *d = out + 2, *end = out + cap;
    int len = 0;
    if (n == 2 && body[0] == 0xF1) {
        /* its address: the only board on the bus takes it */
        g_io.address = body[1];
        *d++ = 0x01, *d++ = 0x01;
        len = 2;
        nc_log("xbased-arcade", "jvs: address %u", body[1]);
    } else if (dest == 0xFF || dest == g_io.address) {
        *d++ = 0x01;                            /* status: normal */
        for (const uint8_t *s = body; s < body + n;) {
            const int took = command(s, (int)(body + n - s), &d, end, p);
            if (took < 0) {
                out[2] = 0x02;                  /* an unknown command */
                d = out + 3;
                break;
            }
            if (!took) {
                *d++ = 0x02;                    /* a parameter it can't take */
                break;
            }
            s += took;
        }
        len = (int)(d - (out + 2));
    }
    pthread_mutex_unlock(&g_lock);
    if (!len) {
        return 0;
    }
    out[0] = 0x00;                              /* to the host */
    out[1] = (uint8_t)(len + 1);                /* the reply and its checksum */
    return len + 2;
}

NcJvsIo *nc_jvs_state_lock(void)
{
    pthread_mutex_lock(&g_lock);
    return &g_io;
}

void nc_jvs_state_unlock(void)
{
    pthread_mutex_unlock(&g_lock);
}
