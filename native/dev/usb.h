/*
 * xbased native core — USB devices behind the OHCI controller (ohci.c).
 *
 * A device answers its standard requests from descriptor tables (usb.c);
 * class and vendor requests go to its control callback, other endpoints to
 * its data callback. A hub also finds the devices downstream of it.
 */
#ifndef NATIVE_DEV_USB_H
#define NATIVE_DEV_USB_H

#include "native/core/nc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NC_USB_STALL (-1)
#define NC_USB_NAK   (-2)

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

typedef struct NcUsbDev NcUsbDev;
struct NcUsbDev {
    const char *name;
    uint8_t addr;           /* 0 until SET_ADDRESS */
    uint8_t config;         /* SET_CONFIGURATION value */
    bool low_speed;

    const uint8_t *dev_desc;
    unsigned dev_desc_len;
    const uint8_t *cfg_desc;
    unsigned cfg_desc_len;
    const char *const *strings; /* index 1.. (0 is the language table) */
    unsigned nstrings;

    /* Class and vendor requests. IN: fill data (len = wLength), return the
     * length; OUT: data holds wLength bytes, return 0. NC_USB_STALL refuses. */
    int (*control)(NcUsbDev *d, const uint8_t *setup, uint8_t *data, int len);
    /* Endpoints 1-15: IN returns the bytes written to buf or NC_USB_NAK;
     * OUT returns the bytes taken. */
    int (*data)(NcUsbDev *d, bool in, int ep, uint8_t *buf, int len);
    /* Hubs: the downstream device with this address (after a port reset, the
     * one at address 0), or NULL. */
    NcUsbDev *(*find)(NcUsbDev *d, uint8_t addr);
    /* A bus reset reached the device. */
    void (*reset)(NcUsbDev *d);
    void *opaque;

    /* Endpoint 0's transfer in progress. */
    uint8_t setup[8];
    uint8_t buf[512];
    int len, pos;
    bool in, data_stage, stalled;
    int pending_addr;
};

/* Endpoint 0 stages. Each returns bytes moved, 0 for an empty packet, or
 * NC_USB_STALL. */
int nc_usb_setup(NcUsbDev *d, const uint8_t setup[8]);
int nc_usb_ep0_in(NcUsbDev *d, uint8_t *buf, int len);
int nc_usb_ep0_out(NcUsbDev *d, const uint8_t *buf, int len);
/* A port reset: address 0, unconfigured. */
void nc_usb_reset(NcUsbDev *d);
/* d or a device below it with this address. */
NcUsbDev *nc_usb_find(NcUsbDev *d, uint8_t addr);

/* usb_hub.c: a hub with nports downstream ports (1-based). */
NcUsbDev *nc_usb_hub_new(unsigned nports);
void nc_usb_hub_attach(NcUsbDev *hub, unsigned port, NcUsbDev *child);
/* the run ended (nc_dev_ohci_end): every hub it made freed */
void nc_usb_hub_end(void);

/* Savestates: a hub's ports (status and change, 1-based, up to 4) and the
 * device on each; a port whose device came or went since (the controllers
 * plugged in now aren't the state's) reports the change. */
typedef struct NcUsbHubState {
    uint32_t nports;
    uint16_t status[5], change[5];
} NcUsbHubState;
void nc_usb_hub_state(NcUsbDev *hub, NcUsbHubState *s);
void nc_usb_hub_state_set(NcUsbDev *hub, const NcUsbHubState *s);
NcUsbDev *nc_usb_hub_child(NcUsbDev *hub, unsigned port);
void nc_usb_hub_port_changed(NcUsbDev *hub, unsigned port);

/* communicator.c: the Xbox Communicator (the voice headset), its microphone
 * and earpiece the system's (#254). */
NcUsbDev *nc_comm_new(void);
/* The run's end: the system's devices closed (stop, after OHCI's frame
 * thread is joined), then the communicators freed (end) */
void nc_comm_stop(void);
void nc_comm_end(void);

/* xmu.c: an Xbox memory unit (#533), USB mass storage, its files the
 * kernel's (native/kernel/io.c). */
NcUsbDev *nc_xmu_new(void);
/* the run ended (nc_dev_ohci_end): its memory units freed */
void nc_xmu_end(void);

/* xid.c: an Xbox gamepad (Duke) for player 0-3, and its input. */
NcUsbDev *nc_xid_gamepad_new(unsigned player);
/* the run ended (nc_dev_ohci_end): its pads freed, what the title left in
 * them (rumble, lights, forces) as before the first run */
void nc_xid_end(void);
/* The kind of controller player 0-3's port shows the title, from its next
 * enumeration (a change takes the port's replug: nc_dev_ohci_set_pads);
 * true when it changed */
enum { NC_XID_GAMEPAD, NC_XID_WHEEL, NC_XID_SBC, NC_XID_GUN, NC_XID_KINDS };
bool nc_xid_set_kind(unsigned player, int kind);
/* Every gamepad's next poll reports (a savestate's load: xid.c sends only changes) */
void nc_xid_resend(void);
typedef struct NcPadState {
    uint16_t buttons;      /* NC_PAD_* digital buttons */
    uint8_t analog[8];     /* A, B, X, Y, black, white, left trigger, right trigger */
    int16_t lx, ly, rx, ry;
} NcPadState;
#define NC_PAD_DPAD_UP    0x0001
#define NC_PAD_DPAD_DOWN  0x0002
#define NC_PAD_DPAD_LEFT  0x0004
#define NC_PAD_DPAD_RIGHT 0x0008
#define NC_PAD_START      0x0010
#define NC_PAD_BACK       0x0020
#define NC_PAD_LTHUMB     0x0040
#define NC_PAD_RTHUMB     0x0080
/* a light gun's (NC_XID_GUN): where it points in the left stick (-32768
 * left and bottom of the picture to 32767; 0, 0 off the screen), and this
 * bit while it sees the screen (XINPUT_LIGHTGUN_ONSCREEN) */
#define NC_PAD_GUN_ONSCREEN 0x2000
void nc_pad_set(unsigned player, const NcPadState *s);
/* What the front end last set for player 0-3 (a Chihiro's I/O board reads it). */
bool nc_pad_get(unsigned player, NcPadState *out);
/* The last rumble strengths the title sent. */
void nc_pad_rumble(unsigned player, uint16_t *left, uint16_t *right);
/* A board's motor on player 0-3's controller (a Chihiro's drive board):
 * these strengths for ms, 0 stops them. */
void nc_pad_rumble_pulse(unsigned player, uint16_t left, uint16_t right, unsigned ms);

/* Player 1's steering wheel's own force, as a Chihiro game runs its wheel's
 * motor: a spring to a center (spring 0..32767 its stiffness, center -32768
 * left to 32767 right of the middle), a damper (0..32767), a push (-32768 to
 * the left to 32767 to the right) and a shake (0..32767, its period in ms).
 * A push or a shake given ms lasts that long (0: until the next). on: the
 * game runs the motor (an Xbox game only rumbles). Paused, it's all 0. */
typedef struct NcWheelForce {
    bool on;
    int16_t spring, center, damper, push;
    uint16_t shake, shake_period;
} NcWheelForce;
void nc_wheel_force(NcWheelForce *out);
void nc_wheel_spring(int16_t spring, int16_t center);
void nc_wheel_damper(int16_t damper);
void nc_wheel_push(int16_t push, unsigned ms);
void nc_wheel_shake(uint16_t shake, uint16_t period, unsigned ms);
/* The motor stopped (the game's power to it off, a machine's start) */
void nc_wheel_force_off(void);

/* The Steel Battalion controller's state (#373), as its report gives it:
 * the panel's buttons and switches (bits 0-31 the report's bytes 2-5,
 * 32-38 its byte 6: Comm 5, the sight change, the five system switches,
 * which stay where they were flipped), the aiming lever (0..255 each axis,
 * 128 centred), the rotation lever and the sight's stick (centred 0), the
 * three pedals (0 up), the radio's dial (0..15) and the gear lever (-2 R,
 * -1 N, 1..5). */
typedef struct NcSbcState {
    uint64_t buttons;
    uint8_t aim_x, aim_y;
    int16_t rotation, sight_x, sight_y;
    uint16_t pedal[3];      /* left (slide step), middle (brake), right (accelerator) */
    uint8_t tuner;
    int8_t gear;
} NcSbcState;
void nc_sbc_set(unsigned player, const NcSbcState *s);
/* Its lights as the title last lit them, 0..15 each, in its report's order:
 * the 30 the panel's buttons have (button bit i + 3's), one unused, then
 * the gear lever's R, N, 1-5 */
#define NC_SBC_LIGHTS 38
void nc_sbc_lights(unsigned player, uint8_t out[NC_SBC_LIGHTS]);
/* Where a state just loaded had its switches (bit n: Filt control + n up),
 * gear lever and dial, once (true): the front end goes on from there */
bool nc_sbc_restored(unsigned player, uint8_t *switches, int8_t *gear, uint8_t *tuner);

/* ohci.c: the Xbox's first USB controller (0xFED00000, IRQ 1), with gamepads
 * for the players in NC_PAD_MASK (or NC_PADS from player 1; default 1). */
struct NcVm;
void nc_dev_ohci_init(struct NcVm *vm);
/* The players with a controller now (bit n: player n + 1): the others'
 * controllers pulled out, theirs plugged in, as the title would see it. */
void nc_dev_ohci_set_pads(unsigned mask);
/* The run's end (nc_dev_stop / nc_dev_end): the frame thread joined (stop);
 * the controller's registers and its devices let go of, freed (end). Its
 * lock stays for the process: nc_dev_ohci_set_pads may come between runs
 * and is kept for the next boot. */
void nc_dev_ohci_stop(void);
void nc_dev_ohci_end(void);

#ifdef __cplusplus
}
#endif

#endif
