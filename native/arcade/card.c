/*
 * xbased native core — a magnetic card reader and writer (card.h): the
 * protocol of Sanwa's readers as the games use them. A command comes as
 * STX, its length, the command, three status bytes, its parameters, ETX
 * and the XOR of the bytes from the length on; the reader takes it with
 * ACK (NAK a bad one). The game then polls with ENQ: each poll moves the
 * running command one step and gets the reader's packet back (STX, length,
 * the command, where the card is, its two status bytes, the command's
 * data, ETX, the XOR). A person stands at the slot: a card the machine
 * gives back is taken a moment later.
 */
#include "native/arcade/card.h"
#include "native/arcade/arcstate.h"
#include "native/arcade/chihiro.h"
#include "native/arcade/iccard.h"
#include "native/core/nc.h"
#include "native/kernel/kernel.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#ifdef __APPLE__
#define send(...) card_send(__VA_ARGS__)    /* (macOS: sys/socket.h's in every source, nc_macos.h) */
#endif

#define STX 0x02
#define ETX 0x03
#define ENQ 0x05
#define ACK 0x06
#define NAK 0x15

#define TRACK NC_CARD_TRACK
#define TRACKS NC_CARD_TRACKS

/* where the card is: the reader's R byte is 0x30 on */
enum { POS_NONE, POS_HEAD, POS_PRINTER, POS_DISPENSER, POS_SLOT };
/* its P byte: the last error */
enum { P_OK = 0x30, P_READ = 0x31, P_PRINT = 0x35, P_ILLEGAL = 0x38, P_SYSTEM = 0x41 };
/* its S byte: the job */
enum { S_IDLE = 0x30, S_ILLEGAL = 0x32, S_RUNNING = 0x33, S_WAITING = 0x34, S_STOCKED = 0x37 };

/* polls a given back card waits in the slot before the person takes it */
#define TAKE_POLLS 2

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static NcCardState g;

/* The run ended (chihiro.c nc_arc_end): the reader empty, as before the
 * first run (a card held in it was written to its file as it changed) */
void nc_card_end(void)
{
    pthread_mutex_lock(&g_lock);
    memset(&g, 0, sizeof(g));
    pthread_mutex_unlock(&g_lock);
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

/* the card in the slot read into the machine: its tracks from the file */
static void card_load(void)
{
    char path[1100];
    file_path(path, sizeof(path));
    memset(g.has, 0, sizeof(g.has));
    FILE *f = path[0] ? fopen(path, "rb") : NULL;
    if (!f) {
        return;
    }
    for (int t = 0; t < TRACKS; t++) {
        g.has[t] = fread(g.track[t], 1, TRACK, f) == TRACK;
        if (!g.has[t]) {
            break;
        }
    }
    fclose(f);
    nc_log("xbased-arcade", "card: read from %s", path);
}

/* the machine's tracks to the file, the empty ones left as they are */
static void card_save(void)
{
    char path[1100];
    file_path(path, sizeof(path));
    if (!path[0]) {
        return;
    }
    FILE *f = fopen(path, "r+b");
    if (!f) {
        f = fopen(path, "w+b");
    }
    if (!f) {
        return;
    }
    for (int t = 0; t < TRACKS; t++) {
        if (g.has[t]) {
            fseek(f, t * TRACK, SEEK_SET);
            fwrite(g.track[t], 1, TRACK, f);
        }
    }
    fclose(f);
    nc_log("xbased-arcade", "card: written to %s", path);
}

static bool loaded(void)
{
    return g.pos != POS_NONE && g.pos != POS_SLOT;
}

static void finish(void)
{
    g.step = 0;
    if (g.s != S_ILLEGAL) {
        g.s = S_IDLE;
    }
}

static void fail_p(uint8_t p)
{
    g.p = p;
    finish();
}

static void fail_s(uint8_t s)
{
    g.s = s;
    finish();
}

static void give_back(void)
{
    if (loaded()) {
        memset(g.has, 0, sizeof(g.has));
        g.pos = POS_SLOT;
        g.given_back = 0;
    }
}

static void put_out(const uint8_t *b, int n)
{
    if (g.out_len + n <= (int)sizeof(g.out)) {
        memcpy(g.out + g.out_len, b, (size_t)n);
        g.out_len += n;
    }
}

/* a track parameter (0x30 1, 0x31 2, 0x32 3, 0x33 1 and 2, 0x34 1 and 3,
 * 0x35 2 and 3, 0x36 all): its tracks in t, how many */
static int tracks_of(uint8_t k, int t[TRACKS])
{
    static const int8_t m[7][3] = {{0, -1}, {1, -1}, {2, -1}, {0, 1, -1}, {0, 2, -1}, {1, 2, -1}, {0, 1, 2}};
    if (k < 0x30 || k > 0x36) {
        return 0;
    }
    int n = 0;
    for (int i = 0; i < 3 && m[k - 0x30][i] >= 0; i++) {
        t[n++] = m[k - 0x30][i];
    }
    return n;
}

/* the running command, one step on */
static void run(void)
{
    const uint8_t *a = g.param;
    const int n = g.param_len;
    int t[TRACKS], nt;
    switch (g.cmd) {
    case 0x10:                                  /* start: a card inside given back */
        give_back();
        g.p = P_OK, g.s = S_IDLE;
        finish();
        break;
    case 0x20:                                  /* status */
    case 0x40:                                  /* stop the command */
    case 0x78:                                  /* the printer's settings */
    case 0x7A:                                  /* a font */
    case 0xC0:                                  /* its light */
    case 0xC1:                                  /* the printer's retries */
        g.p = P_OK, g.s = S_IDLE;
        finish();
        break;
    case 0x33:                                  /* read tracks, or take the card in (mode 0x32) */
        if (n < 3) {
            fail_p(P_SYSTEM);
            break;
        }
        if (g.step == 2 && a[0] == 0x32) {
            if (g.pos == POS_NONE) {
                g.s = S_WAITING;                /* until a card is put in */
                g.step--;
                break;
            }
            if (g.pos == POS_SLOT) {
                g.pos = POS_HEAD;
                card_load();
            }
        } else if (g.step == 2) {
            nt = tracks_of(a[2], t);
            if (!loaded() || !nt) {
                fail_p(P_ILLEGAL);
                break;
            }
            for (int i = 0; i < nt; i++) {
                if (!g.has[t[i]]) {
                    fail_p(P_READ);
                    return;
                }
            }
            for (int i = 0; i < nt; i++) {
                put_out(g.track[t[i]], TRACK);
            }
        }
        if (g.step >= 2) {
            finish();
        }
        break;
    case 0x35:                                  /* every track */
        if (g.step == 2) {
            if (!loaded()) {
                fail_p(P_ILLEGAL);
                break;
            }
            for (int i = 0; i < TRACKS; i++) {
                if (!g.has[i]) {
                    fail_p(P_READ);
                    return;
                }
            }
            for (int i = 0; i < TRACKS; i++) {
                put_out(g.track[i], TRACK);
            }
        }
        if (g.step >= 2) {
            finish();
        }
        break;
    case 0x53:                                  /* write tracks */
        if (n < 3) {
            fail_p(P_SYSTEM);
            break;
        }
        if (g.step < 2) {
            break;
        }
        nt = tracks_of(a[2], t);
        if (a[0] != 0x30 || !loaded() || !nt || n - 3 != nt * TRACK) {
            fail_p(P_ILLEGAL);
            break;
        }
        for (int i = 0; i < nt; i++) {
            memcpy(g.track[t[i]], a + 3 + i * TRACK, TRACK);
            g.has[t[i]] = true;
        }
        card_save();
        finish();
        break;
    case 0x7B:                                  /* print a picture */
        if (g.pos == POS_NONE) {
            fail_p(P_PRINT);
            break;
        }
        g.p = P_OK, g.s = S_IDLE;
        finish();
        break;
    case 0x7C:                                  /* print a line */
    case 0x7D:                                  /* erase the print */
        if (g.step == 1) {
            if (g.pos == POS_NONE) {
                fail_p(P_PRINT);
                break;
            }
            g.pos = POS_PRINTER;
        } else {
            g.pos = POS_HEAD;
            finish();
        }
        break;
    case 0x7E:                                  /* a barcode */
        if (g.step == 2 && g.pos == POS_NONE) {
            fail_p(P_ILLEGAL);
            break;
        }
        if (g.step >= 2) {
            finish();
        }
        break;
    case 0x80:                                  /* give the card back */
        if (g.step >= 3) {
            give_back();
            finish();
        }
        break;
    case 0xA0:                                  /* clean the heads with a cleaning card */
        if (g.step == 2 && !loaded()) {
            g.pos = POS_PRINTER;
        } else if (g.step >= 3) {
            give_back();
            finish();
        }
        break;
    case 0xB0:                                  /* a new card from the stock (0x32: is there one) */
        if (g.step == 2) {
            if (n > 0 && a[0] == 0x32) {
                g.s = S_STOCKED;
            } else if (loaded()) {
                fail_s(S_ILLEGAL);
                break;
            } else {
                memset(g.has, 0, sizeof(g.has));
                g.pos = POS_DISPENSER;
                nc_log("xbased-arcade", "card: a new one from the stock");
            }
        } else if (g.step >= 3) {
            if (g.pos == POS_DISPENSER) {
                g.pos = POS_HEAD;
            }
            finish();
        }
        break;
    case 0xF0: {                                /* its firmware */
        static const char k_version[] = "AP:S1231-LR01,OS:S1231-0101,0000";
        put_out((const uint8_t *)k_version, (int)sizeof(k_version) - 1);
        g.p = P_OK, g.s = S_IDLE;
        finish();
        break;
    }
    default:                                    /* the shutter (0xD0) and the rest: not this one's */
        nc_log("xbased-arcade", "card: command %02x, unknown", g.cmd);
        fail_s(S_ILLEGAL);
        break;
    }
}

static void send(const uint8_t *b, int n)
{
    if (g.tx_len + n <= (int)sizeof(g.tx)) {
        memcpy(g.tx + g.tx_len, b, (size_t)n);
        g.tx_len += n;
    }
}

/* the poll: the command a step on, the person at the slot, the packet back */
static void poll(void)
{
    if (g.step) {
        run();
        if (g.step) {
            g.step++;
        }
    }
    if (g.given_back >= 0 && ++g.given_back > TAKE_POLLS) {
        if (g.pos == POS_SLOT) {
            g.pos = POS_NONE;
        }
        g.given_back = -1;
    }
    uint8_t h[6] = {STX, (uint8_t)(g.out_len + 6), g.cmd, (uint8_t)(0x30 + g.pos), g.p, g.s};
    uint8_t x = ETX;
    for (int i = 1; i < 6; i++) {
        x ^= h[i];
    }
    for (int i = 0; i < g.out_len; i++) {
        x ^= g.out[i];
    }
    const uint8_t end[2] = {ETX, x};
    send(h, 6);
    send(g.out, g.out_len);
    send(end, 2);
}

/* a command packet (n bytes after its length): taken or not */
static bool command(const uint8_t *b, int n)
{
    if (n < 6 || b[n - 2] != ETX) {
        return false;
    }
    uint8_t x = (uint8_t)n;
    for (int i = 0; i < n; i++) {
        x ^= b[i];
    }
    if (x) {
        return false;
    }
    g.cmd = b[0];
    g.param_len = n - 6;
    memcpy(g.param, b + 4, (size_t)g.param_len);
    g.p = P_OK, g.s = S_RUNNING;
    g.step = 1;
    g.out_len = 0;
    return true;
}

void nc_card_reset(void)
{
    pthread_mutex_lock(&g_lock);
    const uint8_t pos = g.pos;
    memset(&g, 0, sizeof(g));
    g.pos = pos == POS_SLOT ? POS_SLOT : POS_NONE;  /* a card in the slot stays there */
    g.p = P_OK, g.s = S_IDLE;
    g.given_back = -1;
    pthread_mutex_unlock(&g_lock);
}

void nc_card_rx(const uint8_t *b, int n)
{
    pthread_mutex_lock(&g_lock);
    g.seen = true;
    if (n > (int)sizeof(g.rx) - g.rx_len) {
        g.rx_len = 0;                           /* garbage: dropped */
        n = n < (int)sizeof(g.rx) ? n : (int)sizeof(g.rx);
    }
    memcpy(g.rx + g.rx_len, b, (size_t)n);
    g.rx_len += n;
    int at = 0;
    while (at < g.rx_len) {
        const uint8_t c = g.rx[at];
        if (c == ENQ) {
            poll();
            at++;
            continue;
        }
        if (c != STX) {
            at++;
            continue;
        }
        if (g.rx_len - at < 2 || g.rx_len - at - 2 < g.rx[at + 1]) {
            break;                              /* the rest still to come */
        }
        const int len = g.rx[at + 1];
        const uint8_t r = command(g.rx + at + 2, len) ? ACK : NAK;
        send(&r, 1);
        at += 2 + len;
    }
    memmove(g.rx, g.rx + at, (size_t)(g.rx_len - at));
    g.rx_len -= at;
    pthread_mutex_unlock(&g_lock);
}

int nc_card_tx(uint8_t *out, int cap)
{
    pthread_mutex_lock(&g_lock);
    const int n = g.tx_len < cap ? g.tx_len : cap;
    memcpy(out, g.tx, (size_t)n);
    memmove(g.tx, g.tx + n, (size_t)(g.tx_len - n));
    g.tx_len -= n;
    pthread_mutex_unlock(&g_lock);
    return n;
}

/* The front end's: the game's reader, whichever it has */

void nc_card_insert(void)
{
    if (nc_iccard_present()) {
        nc_iccard_insert();
        return;
    }
    pthread_mutex_lock(&g_lock);
    if (g.pos == POS_NONE) {
        g.pos = POS_SLOT;
        g.given_back = -1;
    }
    pthread_mutex_unlock(&g_lock);
}

void nc_card_remove(void)
{
    if (nc_iccard_present()) {
        nc_iccard_remove();
        return;
    }
    pthread_mutex_lock(&g_lock);
    give_back();
    g.pos = POS_NONE;
    g.given_back = -1;
    pthread_mutex_unlock(&g_lock);
}

bool nc_card_present(void)
{
    if (nc_iccard_present()) {
        return true;
    }
    pthread_mutex_lock(&g_lock);
    const bool r = g.seen;
    pthread_mutex_unlock(&g_lock);
    return r;
}

bool nc_card_inside(void)
{
    if (nc_iccard_present()) {
        return nc_iccard_inside();
    }
    pthread_mutex_lock(&g_lock);
    const bool r = g.pos != POS_NONE;
    pthread_mutex_unlock(&g_lock);
    return r;
}

NcCardState *nc_card_state_lock(void)
{
    pthread_mutex_lock(&g_lock);
    return &g;
}

void nc_card_state_unlock(void)
{
    pthread_mutex_unlock(&g_lock);
}
