/*
 * xbased native core — the Xbox gamepad (Duke): an XID device (class 0x58)
 * with a 20-byte input report on interrupt IN 2 and the rumble report on
 * interrupt OUT 2. A port can show the title another kind of controller
 * (nc_xid_set_kind): the steering wheel is the gamepad's report under
 * another XID subtype (0x10), which titles ask XInputGetCapabilities for.
 * A light gun is the gamepad's report under subtype 0x50, where it points
 * in the left stick and NC_PAD_GUN_ONSCREEN in the buttons; the calibration
 * the title sends it is taken and left (the aim is exact).
 * The Steel Battalion controller (#373) is a device of its own: Capcom's
 * (0A7B:D000), XID type 0x80, its 26-byte report on interrupt IN 2 and the
 * lights the title sets on interrupt OUT 1.
 *
 * Input comes from nc_pad_set, and for headless runs from NC_PAD_SCRIPT:
 * "ms:input[+input...]:hold_ms,..." (inputs: a b x y black white lt rt up
 * down left right start back ls rs, or a stick's position lx= ly= rx= ry=
 * -32767..32767), times from the first report; "60f:a:2" counts frames
 * instead (frame 60, held for 2: the HLE GPU's swaps in this process, after
 * a savestate's load the frames since it), the same each run. "@path" reads
 * it from a file (a long script).
 */
#include "native/dev/usb.h"
#include "native/core/devenv.h"
#include "native/core/irq.h"
#include "hw/xbox/hle/vk/back.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define XID_PLAYERS 4

typedef struct Xid {
    NcUsbDev dev;
    unsigned player;
    /* the report last sent, and the reload count then (nc_xid_resend) */
    uint8_t last[26];
    bool sent;
    unsigned epoch;
    struct Xid *next;               /* the run's pads (nc_xid_end) */
} Xid;

static Xid *g_xids;

/* Bumped by a savestate's load: each pad's next poll reports, whatever it last
 * sent (the title's copy is the state's) */
static unsigned g_xid_epoch;

void nc_xid_resend(void)
{
    __atomic_add_fetch(&g_xid_epoch, 1, __ATOMIC_RELAXED);
}

static const uint8_t k_dev_desc[18] = {
    18, 1, 0x10, 0x01, /* USB 1.1 */
    0, 0, 0,           /* class per interface */
    0x40,
    0x5e, 0x04, 0x02, 0x02, /* Microsoft, controller (0x0202) */
    0x00, 0x01, 1, 2, 3, 1,
};

static const uint8_t k_cfg_desc[32] = {
    9, 2, 32, 0, 1, 1, 0, 0x80, 50,
    9, 4, 0, 0, 2, 0x58, 0x42, 0, 0,  /* XID interface */
    7, 5, 0x82, 0x03, 0x20, 0, 4,     /* report: interrupt IN 2 */
    7, 5, 0x02, 0x03, 0x20, 0, 4,     /* rumble: interrupt OUT 2 */
};

/* The Steel Battalion controller's: Capcom's, its lights on interrupt OUT 1 */
static const uint8_t k_sbc_dev_desc[18] = {
    18, 1, 0x10, 0x01,
    0, 0, 0,
    0x40,
    0x7b, 0x0a, 0x00, 0xd0, /* Capcom, Steel Battalion controller (0xD000) */
    0x00, 0x01, 1, 2, 3, 1,
};

static const uint8_t k_sbc_cfg_desc[32] = {
    9, 2, 32, 0, 1, 1, 0, 0x80, 50,
    9, 4, 0, 0, 2, 0x58, 0x42, 0, 0,  /* XID interface */
    7, 5, 0x82, 0x03, 0x20, 0, 4,     /* report: interrupt IN 2 */
    7, 5, 0x01, 0x03, 0x20, 0, 4,     /* lights: interrupt OUT 1 */
};

static const uint8_t k_xid_desc[16] = {
    16, 0x42, 0x00, 0x01, /* XID 1.00 */
    1, 1,                 /* type and subtype: the port's kind's (k_kinds) */
    20, 6,                /* input, output report sizes (the kind's) */
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
};

/* The kinds a port can show: the XID type and subtype each reports, and its
 * reports' sizes */
static const struct { uint8_t type, subtype, in, out; const char *name; } k_kinds[NC_XID_KINDS] = {
    [NC_XID_GAMEPAD] = {0x01, 0x01, 20, 6, "gamepad"},
    [NC_XID_WHEEL] = {0x01, 0x10, 20, 6, "steering wheel"},
    [NC_XID_SBC] = {0x80, 0x01, 26, 22, "Steel Battalion controller"},
    [NC_XID_GUN] = {0x01, 0x50, 20, 6, "light gun"},
};
static int g_kind[XID_PLAYERS];     /* each player's (nc_xid_set_kind) */

static const char *const k_strings[] = {"xbased", "Microsoft Xbox Controller", "1"};
static const char *const k_sbc_strings[] = {"xbased", "Steel Battalion Controller", "1"};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static NcPadState g_pad[XID_PLAYERS];
static uint16_t g_rumble[XID_PLAYERS][2];
static uint64_t g_rumble_end[XID_PLAYERS];   /* a pulse's (nc_pad_rumble_pulse), 0 none */
static NcSbcState g_sbc[XID_PLAYERS];
static uint8_t g_sbc_out[XID_PLAYERS][20];  /* its lights' report as the title sent it, the header off */
/* the switches' bits in NcSbcState.buttons (Filt control's first) */
#define SBC_SWITCHES_SHIFT 34

/* NC_PAD_SCRIPT. */
typedef struct ScriptStep {
    uint32_t at, hold;  /* ms, or frames */
    bool frames;
    uint16_t buttons;
    uint8_t analog;     /* bit n: analog[n] fully pressed */
    uint8_t sticks;     /* bit n: stick[n] (lx ly rx ry) set */
    int16_t stick[4];
} ScriptStep;
static ScriptStep g_script[64];
static unsigned g_nscript;
static uint64_t g_script_t0;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static bool script_button(const char *name, size_t n, ScriptStep *st)
{
    static const struct {
        const char *name;
        uint16_t buttons;
        uint8_t analog;
    } k_names[] = {
        {"a", 0, 1 << 0}, {"b", 0, 1 << 1}, {"x", 0, 1 << 2}, {"y", 0, 1 << 3},
        {"black", 0, 1 << 4}, {"white", 0, 1 << 5}, {"lt", 0, 1 << 6}, {"rt", 0, 1 << 7},
        {"up", NC_PAD_DPAD_UP, 0}, {"down", NC_PAD_DPAD_DOWN, 0}, {"left", NC_PAD_DPAD_LEFT, 0},
        {"right", NC_PAD_DPAD_RIGHT, 0}, {"start", NC_PAD_START, 0}, {"back", NC_PAD_BACK, 0},
        {"ls", NC_PAD_LTHUMB, 0}, {"rs", NC_PAD_RTHUMB, 0},
    };
    for (size_t i = 0; i < sizeof(k_names) / sizeof(k_names[0]); i++) {
        if (strlen(k_names[i].name) == n && !strncmp(k_names[i].name, name, n)) {
            st->buttons |= k_names[i].buttons;
            st->analog |= k_names[i].analog;
            return true;
        }
    }
    static const char k_sticks[4][3] = {"lx", "ly", "rx", "ry"};
    for (unsigned i = 0; i < 4; i++) {
        if (n > 3 && !strncmp(name, k_sticks[i], 2) && name[2] == '=') {
            const long v = strtol(name + 3, NULL, 10);
            st->stick[i] = (int16_t)(v > 32767 ? 32767 : v < -32767 ? -32767 : v);
            st->sticks |= 1u << i;
            return true;
        }
    }
    return false;
}

static void script_load(void)
{
    const char *s = nc_devenv("NC_PAD_SCRIPT");
    if (!s || g_nscript) {
        return;
    }
    static char file[2048];     /* (scratch: the file's text while it is parsed) */
    if (*s == '@') {
        FILE *f = fopen(s + 1, "r");
        const size_t n = f ? fread(file, 1, sizeof(file) - 1, f) : 0;
        if (f) {
            fclose(f);
        }
        file[n] = 0;
        s = file;
    }
    while (*s && g_nscript < sizeof(g_script) / sizeof(g_script[0])) {
        ScriptStep st = {0};
        char *end;
        st.at = (uint32_t)strtoul(s, &end, 10);
        st.frames = *end == 'f';
        end += st.frames;
        if (*end != ':') {
            break;
        }
        s = end + 1;
        while (*s && *s != ':' && *s != ',') {
            size_t n = strcspn(s, "+:,");
            if (!script_button(s, n, &st)) {
                nc_log("xbased-native-usb", "pad script: unknown input '%.*s'", (int)n, s);
            }
            s += n;
            if (*s == '+') {
                s++;
            }
        }
        st.hold = st.frames ? 9 : 150;
        if (*s == ':') {
            st.hold = (uint32_t)strtoul(s + 1, &end, 10);
            s = end + (*end == 'f');
        }
        g_script[g_nscript++] = st;
        if (*s == ',') {
            s++;
        }
    }
    nc_log("xbased-native-usb", "pad script: %u steps", g_nscript);
}

/* The Steel Battalion controller's report: the buttons, the levers' high
 * bytes (the aiming lever's a byte each, a padding byte between), the
 * pedals', the dial and the gear */
static void make_sbc_report(unsigned player, uint8_t r[26])
{
    NcSbcState s;
    pthread_mutex_lock(&g_lock);
    s = g_sbc[player];
    pthread_mutex_unlock(&g_lock);
    memset(r, 0, 26);
    r[1] = 26;
    nc_wr32(r + 2, (uint32_t)s.buttons);
    r[6] = (uint8_t)(s.buttons >> 32) & 0x7f;
    r[9] = s.aim_x;
    r[11] = s.aim_y;
    nc_wr16(r + 12, (uint16_t)s.rotation);
    nc_wr16(r + 14, (uint16_t)s.sight_x);
    nc_wr16(r + 16, (uint16_t)s.sight_y);
    for (int i = 0; i < 3; i++) {
        nc_wr16(r + 18 + i * 2, s.pedal[i]);
    }
    r[24] = s.tuner & 0x0f;
    r[25] = (uint8_t)s.gear;
}

static void make_report(unsigned player, uint8_t r[20])
{
    NcPadState p;
    pthread_mutex_lock(&g_lock);
    p = g_pad[player];
    pthread_mutex_unlock(&g_lock);

    if (player == 0 && g_nscript) {
        if (!g_script_t0) {
            g_script_t0 = now_ms();
        }
        const uint64_t ms = now_ms() - g_script_t0, frame = hle_back_swap_count();
        for (unsigned i = 0; i < g_nscript; i++) {
            const ScriptStep *st = &g_script[i];
            const uint64_t t = st->frames ? frame : ms;
            if (t >= st->at && t < (uint64_t)st->at + st->hold) {
                p.buttons |= st->buttons;
                for (unsigned b = 0; b < 8; b++) {
                    if (st->analog & (1u << b)) {
                        p.analog[b] = 0xff;
                    }
                }
                int16_t *axis[4] = {&p.lx, &p.ly, &p.rx, &p.ry};
                for (unsigned a = 0; a < 4; a++) {
                    if (st->sticks & (1u << a)) {
                        *axis[a] = st->stick[a];
                    }
                }
            }
        }
    }

    r[0] = 0;  /* report id */
    r[1] = 20; /* length */
    nc_wr16(r + 2, p.buttons);
    memcpy(r + 4, p.analog, 8);
    nc_wr16(r + 12, (uint16_t)p.lx);
    nc_wr16(r + 14, (uint16_t)p.ly);
    nc_wr16(r + 16, (uint16_t)p.rx);
    nc_wr16(r + 18, (uint16_t)p.ry);
}

static void take_rumble(unsigned player, const uint8_t *r, int len);

static bool is_sbc(unsigned player)
{
    return __atomic_load_n(&g_kind[player], __ATOMIC_RELAXED) == NC_XID_SBC;
}

/* the port's report now, its size returned */
static int report(unsigned player, uint8_t r[26])
{
    if (is_sbc(player)) {
        make_sbc_report(player, r);
        return 26;
    }
    make_report(player, r);
    return 20;
}

/* the title's output report: the Duke's rumble, the Steel Battalion
 * controller's lights */
static void take_out(unsigned player, const uint8_t *r, int len)
{
    if (is_sbc(player)) {
        if (len > 2) {
            pthread_mutex_lock(&g_lock);
            memcpy(g_sbc_out[player], r + 2, MIN(len - 2, 20));
            pthread_mutex_unlock(&g_lock);
        }
        return;
    }
    take_rumble(player, r, len);
}

static void take_rumble(unsigned player, const uint8_t *r, int len)
{
    if (len < 6) {
        return;
    }
    pthread_mutex_lock(&g_lock);
    g_rumble[player][0] = nc_rd16(r + 2);
    g_rumble[player][1] = nc_rd16(r + 4);
    g_rumble_end[player] = 0;
    pthread_mutex_unlock(&g_lock);
}

static int xid_control(NcUsbDev *d, const uint8_t *s, uint8_t *data, int len)
{
    Xid *x = (Xid *)d;
    const uint8_t type = s[0], req = s[1];
    const uint16_t value = nc_rd16(s + 2);
    switch ((type << 8) | req) {
    case 0xA101: /* HID GET_REPORT */
        if (value != 0x0100) {
            return NC_USB_STALL;
        }
        {
            uint8_t r[26];
            const int n = report(x->player, r);
            memcpy(data, r, MIN(len, n));
            return MIN(len, n);
        }
    case 0x2109: /* HID SET_REPORT */
        if (value == 0x0201 && __atomic_load_n(&g_kind[x->player], __ATOMIC_RELAXED) == NC_XID_GUN) {
            /* a light gun's calibration (XInputSetLightgunCalibration, the
             * offsets of the player's shots at the middle and the upper
             * left): taken and left unused, the gun's aim is exact already.
             * Refused, the title waits on it (House of the Dead III's
             * calibration screen took no shot). */
            if (len >= 10) {
                nc_log("xbased-native-usb", "light gun %u: calibration %d,%d %d,%d (unused)", x->player + 1,
                       (int16_t)nc_rd16(data + 2), (int16_t)nc_rd16(data + 4), (int16_t)nc_rd16(data + 6),
                       (int16_t)nc_rd16(data + 8));
            }
            return 0;
        }
        if (value != 0x0200) {
            return NC_USB_STALL;
        }
        take_out(x->player, data, len);
        return 0;
    case 0xC106: /* XID GET_DESCRIPTOR */
        if (value != 0x4200) {
            return NC_USB_STALL;
        }
        {
            uint8_t xd[sizeof(k_xid_desc)];
            memcpy(xd, k_xid_desc, sizeof(xd));
            const int k = __atomic_load_n(&g_kind[x->player], __ATOMIC_RELAXED);
            xd[4] = k_kinds[k].type;
            xd[5] = k_kinds[k].subtype;
            xd[6] = k_kinds[k].in;
            xd[7] = k_kinds[k].out;
            memcpy(data, xd, MIN(len, (int)sizeof(xd)));
            return MIN(len, (int)sizeof(xd));
        }
    case 0xC101: /* XID GET_CAPABILITIES: every bit and axis is live */
        if (value == 0x0100 || value == 0x0200) {
            const int k = __atomic_load_n(&g_kind[x->player], __ATOMIC_RELAXED);
            const int n = value == 0x0100 ? k_kinds[k].in : k_kinds[k].out;
            memset(data, 0xff, MIN(len, n));
            data[0] = 0;
            if (len > 1) {
                data[1] = (uint8_t)n;
            }
            return MIN(len, n);
        }
        return NC_USB_STALL;
    default:
        nc_log("xbased-native-usb", "xid: unhandled request %02x %02x value %04x", type, req, value);
        return NC_USB_STALL;
    }
}

/* The port's kind's descriptors: the Steel Battalion controller is a device
 * of its own (taken at its enumeration, after the port's reset) */
static void xid_descs(Xid *x)
{
    const bool sbc = is_sbc(x->player);
    x->dev.name = sbc ? "Steel Battalion controller" : "gamepad";
    x->dev.dev_desc = sbc ? k_sbc_dev_desc : k_dev_desc;
    x->dev.dev_desc_len = 18;
    x->dev.cfg_desc = sbc ? k_sbc_cfg_desc : k_cfg_desc;
    x->dev.cfg_desc_len = 32;
    x->dev.strings = sbc ? k_sbc_strings : k_strings;
    x->dev.nstrings = 3;
}

/* a bus reset: the next poll reports */
static void xid_reset(NcUsbDev *d)
{
    ((Xid *)d)->sent = false;
    xid_descs((Xid *)d);
}

/* each pad's first poll logged, and its buttons as last read (their
 * changes logged, the first 200) */
static bool g_polled[XID_PLAYERS];
static uint16_t g_buttons_seen[XID_PLAYERS];
static unsigned g_buttons_logged;

static int xid_data(NcUsbDev *d, bool in, int ep, uint8_t *buf, int len)
{
    Xid *x = (Xid *)d;
    if (!in && ep == 1 && is_sbc(x->player)) {
        take_out(x->player, buf, len);     /* the lights */
        return len;
    }
    if (ep != 2) {
        return NC_USB_STALL;
    }
    if (in) {
        if (!g_polled[x->player]) {
            g_polled[x->player] = true;
            nc_log("xbased-native-usb", "gamepad %u: polled", x->player);
        }
        uint8_t r[26];
        const int rn = report(x->player, r);
        /* A pad answers its interrupt IN only when its state changed, else NAKs
         * and the request stays (the XDK's XINPUT_STATE: dwPacketNumber moves
         * only when the state does). Reported on every poll, the packet number
         * climbed 125 times a second with nothing touched, and a title waiting
         * for it to stand still (an attract mode, an idle timer) never saw it
         * do so. A bus reset or a savestate's load sends the next one. */
        const unsigned ep = __atomic_load_n(&g_xid_epoch, __ATOMIC_RELAXED);
        if (x->sent && x->epoch == ep && !memcmp(r, x->last, rn)) {
            return NC_USB_NAK;
        }
        memcpy(x->last, r, rn);
        x->sent = true;
        x->epoch = ep;
        {   /* button changes as the title reads them (a few a second at most) */
            const uint16_t b = (uint16_t)(r[2] | r[3] << 8);
            if (b != g_buttons_seen[x->player] && g_buttons_logged < 200 && rn == 20) {
                g_buttons_logged++;
                nc_log("xbased-native-usb", "gamepad %u: buttons %04x -> %04x (A %02x)", x->player,
                       g_buttons_seen[x->player], b, r[4]);
            }
            g_buttons_seen[x->player] = b;
        }
        const int n = MIN(len, rn);
        memcpy(buf, r, n);
        return n;
    }
    take_out(x->player, buf, len);
    return len;
}

NcUsbDev *nc_xid_gamepad_new(unsigned player)
{
    Xid *x = calloc(1, sizeof(Xid));
    if (!x) {
        return NULL;
    }
    x->next = g_xids;
    g_xids = x;
    x->player = player % XID_PLAYERS;
    xid_descs(x);
    x->dev.control = xid_control;
    x->dev.data = xid_data;
    x->dev.reset = xid_reset;
    x->dev.pending_addr = -1;
    script_load();
    return &x->dev;
}

bool nc_xid_set_kind(unsigned player, int kind)
{
    if (player >= XID_PLAYERS || kind < 0 || kind >= NC_XID_KINDS) {
        return false;
    }
    const int was = __atomic_exchange_n(&g_kind[player], kind, __ATOMIC_RELAXED);
    if (was != kind) {
        nc_log("xbased-native-usb", "player %u's port: a %s", player + 1, k_kinds[kind].name);
    }
    return was != kind;
}

void nc_pad_set(unsigned player, const NcPadState *s)
{
    if (player < XID_PLAYERS) {
        pthread_mutex_lock(&g_lock);
        g_pad[player] = *s;
        pthread_mutex_unlock(&g_lock);
    }
}

bool nc_pad_get(unsigned player, NcPadState *out)
{
    if (player >= XID_PLAYERS) {
        memset(out, 0, sizeof(*out));
        return false;
    }
    pthread_mutex_lock(&g_lock);
    *out = g_pad[player];
    pthread_mutex_unlock(&g_lock);
    return true;
}

/* ---- the savestate's part: the Steel Battalion controller's positions */

typedef struct NcXidState {
    bool sbc[4];            /* the port's a Steel Battalion controller */
    uint8_t switches[4];    /* its system switches (bit n: Filt control + n up) */
    int8_t gear[4];         /* its gear lever: -2 R, -1 N, 1..5 */
    uint8_t tuner[4];       /* its radio dial, 0..15 */
    uint8_t lights[4][20];  /* the lights the title last sent it */
} NcXidState;

#define NC_DEF_SECTION XID
#define NC_DEF_FILE "native/state/xid.def"
#include "native/state/def.h"
#include "native/state/sections.h"

/* a loaded state's positions, each port's till the front end takes them
 * (nc_sbc_restored): what it sets meanwhile keeps them */
static NcXidState g_rest;
static unsigned g_rest_pending;

static void keep_restored(unsigned p, NcSbcState *s)
{
    s->buttons = (s->buttons & ~(0x1full << SBC_SWITCHES_SHIFT)) |
                 (uint64_t)(g_rest.switches[p] & 0x1f) << SBC_SWITCHES_SHIFT;
    s->gear = g_rest.gear[p];
    s->tuner = g_rest.tuner[p];
}

bool nc_xid_state_save(NcBuf *b)
{
    NcXidState st;
    memset(&st, 0, sizeof(st));
    pthread_mutex_lock(&g_lock);
    for (unsigned p = 0; p < XID_PLAYERS; p++) {
        st.sbc[p] = is_sbc(p);
        st.switches[p] = (uint8_t)(g_sbc[p].buttons >> SBC_SWITCHES_SHIFT & 0x1f);
        st.gear[p] = g_sbc[p].gear;
        st.tuner[p] = g_sbc[p].tuner;
        memcpy(st.lights[p], g_sbc_out[p], sizeof(st.lights[p]));
    }
    pthread_mutex_unlock(&g_lock);
    nc_rec_put(b, &nc_rec_NcXidState, &st);
    return true;
}

bool nc_xid_state_load(NcRd *r, unsigned v)
{
    NcXidState st;
    memset(&st, 0, sizeof(st));
    nc_rec_get(r, &nc_rec_NcXidState, &st, v);
    if (r->fail) {
        return false;
    }
    pthread_mutex_lock(&g_lock);
    for (unsigned p = 0; p < XID_PLAYERS; p++) {
        if (!st.sbc[p]) {
            continue;
        }
        const int g = st.gear[p];
        g_rest.switches[p] = st.switches[p] & 0x1f;
        g_rest.gear[p] = (int8_t)(g == -2 || g == -1 || (g >= 1 && g <= 5) ? g : -1);
        g_rest.tuner[p] = st.tuner[p] & 15;
        g_rest_pending |= 1u << p;
        keep_restored(p, &g_sbc[p]);
        memcpy(g_sbc_out[p], st.lights[p], sizeof(g_sbc_out[p]));
    }
    pthread_mutex_unlock(&g_lock);
    return true;
}

bool nc_sbc_restored(unsigned player, uint8_t *switches, int8_t *gear, uint8_t *tuner)
{
    bool got = false;
    pthread_mutex_lock(&g_lock);
    if (player < XID_PLAYERS && (g_rest_pending >> player & 1)) {
        *switches = g_rest.switches[player];
        *gear = g_rest.gear[player];
        *tuner = g_rest.tuner[player];
        g_rest_pending &= ~(1u << player);
        got = true;
    }
    pthread_mutex_unlock(&g_lock);
    return got;
}

void nc_sbc_set(unsigned player, const NcSbcState *s)
{
    if (player < XID_PLAYERS) {
        pthread_mutex_lock(&g_lock);
        g_sbc[player] = *s;
        if (g_rest_pending >> player & 1) {
            keep_restored(player, &g_sbc[player]);
        }
        pthread_mutex_unlock(&g_lock);
    }
}

void nc_sbc_lights(unsigned player, uint8_t out[NC_SBC_LIGHTS])
{
    uint8_t r[20] = {0};
    if (player < XID_PLAYERS) {
        pthread_mutex_lock(&g_lock);
        memcpy(r, g_sbc_out[player], sizeof(r));
        pthread_mutex_unlock(&g_lock);
    }
    for (int i = 0; i < NC_SBC_LIGHTS; i++) {
        out[i] = (uint8_t)(r[i / 2] >> (i & 1 ? 4 : 0)) & 0x0f;    /* (low nibble first) */
    }
}

void nc_pad_rumble_pulse(unsigned player, uint16_t left, uint16_t right, unsigned ms)
{
    if (player < XID_PLAYERS) {
        pthread_mutex_lock(&g_lock);
        g_rumble[player][0] = ms ? left : 0;
        g_rumble[player][1] = ms ? right : 0;
        g_rumble_end[player] = ms ? nc_irq_now_ns() + ms * 1000000ull : 0;
        pthread_mutex_unlock(&g_lock);
    }
}

static NcWheelForce g_force;
static uint64_t g_push_end, g_shake_end;    /* a push's or a shake's given time, 0 none */

void nc_wheel_spring(int16_t spring, int16_t center)
{
    pthread_mutex_lock(&g_lock);
    g_force.on = true;
    g_force.spring = spring;
    g_force.center = center;
    pthread_mutex_unlock(&g_lock);
}

void nc_wheel_damper(int16_t damper)
{
    pthread_mutex_lock(&g_lock);
    g_force.on = true;
    g_force.damper = damper;
    pthread_mutex_unlock(&g_lock);
}

void nc_wheel_push(int16_t push, unsigned ms)
{
    pthread_mutex_lock(&g_lock);
    g_force.on = true;
    g_force.push = push;
    g_push_end = push && ms ? nc_irq_now_ns() + ms * 1000000ull : 0;
    pthread_mutex_unlock(&g_lock);
}

void nc_wheel_shake(uint16_t shake, uint16_t period, unsigned ms)
{
    pthread_mutex_lock(&g_lock);
    g_force.on = true;
    g_force.shake = shake;
    g_force.shake_period = period;
    g_shake_end = shake && ms ? nc_irq_now_ns() + ms * 1000000ull : 0;
    pthread_mutex_unlock(&g_lock);
}

void nc_wheel_force_off(void)
{
    pthread_mutex_lock(&g_lock);
    memset(&g_force, 0, sizeof(g_force));
    g_push_end = g_shake_end = 0;
    pthread_mutex_unlock(&g_lock);
}

void nc_wheel_force(NcWheelForce *out)
{
    pthread_mutex_lock(&g_lock);
    const uint64_t now = nc_irq_now_ns();
    if (g_push_end && now >= g_push_end) {
        g_force.push = 0;
        g_push_end = 0;
    }
    if (g_shake_end && now >= g_shake_end) {
        g_force.shake = 0;
        g_shake_end = 0;
    }
    *out = g_force;
    pthread_mutex_unlock(&g_lock);
    if (nc_paused()) {
        const bool on = out->on;
        memset(out, 0, sizeof(*out));
        out->on = on;
    }
}

void nc_pad_rumble(unsigned player, uint16_t *left, uint16_t *right)
{
    if (player < XID_PLAYERS) {
        pthread_mutex_lock(&g_lock);
        if (g_rumble_end[player] && nc_irq_now_ns() >= g_rumble_end[player]) {
            g_rumble[player][0] = g_rumble[player][1] = 0;
            g_rumble_end[player] = 0;
        }
        *left = g_rumble[player][0];
        *right = g_rumble[player][1];
        pthread_mutex_unlock(&g_lock);
    }
    /* Paused (the menu open, the device asleep), the motors stop: the
     * title's last strengths went on shaking the controller meanwhile. Its
     * strengths come back with the emulation. */
    if (nc_paused()) {
        *left = *right = 0;
    }
}

/* The run ended (ohci.c nc_dev_ohci_end, nothing polls the pads any more):
 * its pads freed, and what the title left in them as before the first run
 * (the rumble, the Steel Battalion's lights, a savestate's positions, the
 * wheel's forces, the pad script). The players' own input and their
 * controllers' kinds are the front end's, kept. */
void nc_xid_end(void)
{
    while (g_xids) {
        Xid *x = g_xids;
        g_xids = x->next;
        free(x);
    }
    pthread_mutex_lock(&g_lock);
    memset(g_rumble, 0, sizeof(g_rumble));
    memset(g_rumble_end, 0, sizeof(g_rumble_end));
    memset(g_sbc_out, 0, sizeof(g_sbc_out));
    memset(&g_rest, 0, sizeof(g_rest));
    g_rest_pending = 0;
    memset(&g_force, 0, sizeof(g_force));
    g_push_end = g_shake_end = 0;
    pthread_mutex_unlock(&g_lock);
    __atomic_store_n(&g_xid_epoch, 0, __ATOMIC_RELAXED);
    memset(g_script, 0, sizeof(g_script));
    g_nscript = 0;
    g_script_t0 = 0;
    memset(g_polled, 0, sizeof(g_polled));
    memset(g_buttons_seen, 0, sizeof(g_buttons_seen));
    g_buttons_logged = 0;
}
