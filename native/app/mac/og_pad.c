/*
 * The original Xbox's controllers on a Mac (og_pad.h).
 *
 * They are USB devices of a class of their own (XID: interface class 0x58,
 * subclass 0x42) behind the hub in the pad. A thread waits for them, reads
 * their 20-byte reports from the interrupt pipe and writes the motors'
 * speeds. SDL takes the newest report as it updates its joysticks.
 *
 * Locks: SDL calls og_update and og_rumble with its joysticks' lock held,
 * and they take g_lock, so g_lock is never held while SDL is called from
 * the thread.
 */
#include "native/app/mac/og_pad.h"
#include "native/core/nc.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define OG_PADS 4
#define OG_REPORT 20
#define OG_RETRIES 15           /* a pad that can't be opened or read: every 2 s, half a minute */
/* A face button counts as pressed from here (of 255), its pressure going to
 * the game as it is: a worn button's rest must not press it. */
#define OG_PRESS 16

enum { AX_A = SDL_GAMEPAD_AXIS_COUNT, AX_B, AX_X, AX_Y, AX_BLACK, AX_WHITE, AX_COUNT };
#define OG_BUTTONS (SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1)

typedef IOUSBInterfaceInterface300 OgIntf;

typedef struct OgPad {
    /* the thread's */
    io_service_t service;       /* 0: a free slot */
    OgIntf **intf;
    CFRunLoopSourceRef source;
    CFRunLoopTimerRef retry;
    int tries, errors;
    UInt8 in, out;
    UInt8 inbuf[64], outbuf[6];
    bool writing;
    SDL_JoystickID id;
    /* g_lock's */
    uint8_t report[OG_REPORT];
    bool known;                 /* report has the state (none before the pad gave one) */
    SDL_JoystickID shown;       /* id, as the SDL callbacks see it */
    uint8_t want[2], sent[2];   /* the motors: left (heavy), right (light) */
} OgPad;

static OgPad g_pad[OG_PADS];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_done = PTHREAD_COND_INITIALIZER;
static CFRunLoopRef g_loop;
static CFRunLoopSourceRef g_kick;   /* the motors' speeds changed, or the stop */
static bool g_stop, g_stopped;

static void pad_open(OgPad *p);

/* ---- SDL's side ---- */

static Sint16 le16(const uint8_t *b)
{
    return (Sint16)(uint16_t)(b[0] | b[1] << 8);
}

/* SDL's sticks have down positive, the pad's up */
static Sint16 flip(Sint16 v)
{
    return (Sint16)(-1 - v);
}

/* 0..255 over an SDL axis' whole range, as SDL has its triggers */
static Sint16 full(uint8_t v)
{
    return (Sint16)(v * 257 - 32768);
}

static void SDLCALL og_update(void *user)
{
    OgPad *p = user;
    uint8_t r[OG_REPORT];
    pthread_mutex_lock(&g_lock);
    const bool known = p->known;
    const SDL_JoystickID id = p->shown;
    memcpy(r, p->report, sizeof(r));
    pthread_mutex_unlock(&g_lock);
    /* given each time, changed or not: a pad closed and opened again (the
     * dashboard, then a game) starts at rest in SDL, and this one says
     * nothing more of a button held or a stick off its centre */
    SDL_Joystick *j = known && id ? SDL_GetJoystickFromID(id) : NULL;
    if (!j) {
        return;
    }
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTX, le16(r + 12));
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFTY, flip(le16(r + 14)));
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHTX, le16(r + 16));
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHTY, flip(le16(r + 18)));
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, full(r[10]));
    SDL_SetJoystickVirtualAxis(j, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, full(r[11]));
    static const uint8_t k_digital[8] = {
        SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_LEFT,
        SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_START, SDL_GAMEPAD_BUTTON_BACK,
        SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK};
    for (int i = 0; i < 8; i++) {
        SDL_SetJoystickVirtualButton(j, k_digital[i], r[2] >> i & 1);
    }
    /* black and white where xbased's own mapping has them: the right and left shoulder */
    static const uint8_t k_analog[6] = {
        SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST,
        SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER};
    for (int i = 0; i < 6; i++) {
        SDL_SetJoystickVirtualButton(j, k_analog[i], r[4 + i] >= OG_PRESS);
        SDL_SetJoystickVirtualAxis(j, AX_A + i, full(r[4 + i]));
    }
}

static bool SDLCALL og_rumble(void *user, Uint16 low, Uint16 high)
{
    OgPad *p = user;
    pthread_mutex_lock(&g_lock);
    p->want[0] = (uint8_t)(low >> 8);
    p->want[1] = (uint8_t)(high >> 8);
    if (g_loop && g_kick) {
        CFRunLoopSourceSignal(g_kick);
        CFRunLoopWakeUp(g_loop);
    }
    pthread_mutex_unlock(&g_lock);
    return true;
}

static bool is_ours(SDL_JoystickID id)
{
    bool ours = false;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; id && i < OG_PADS; i++) {
        ours |= g_pad[i].shown == id;
    }
    pthread_mutex_unlock(&g_lock);
    return ours;
}

float og_pad_pressure(SDL_Gamepad *g, int button)
{
    int axis;
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH: axis = AX_A; break;
    case SDL_GAMEPAD_BUTTON_EAST: axis = AX_B; break;
    case SDL_GAMEPAD_BUTTON_WEST: axis = AX_X; break;
    case SDL_GAMEPAD_BUTTON_NORTH: axis = AX_Y; break;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: axis = AX_BLACK; break;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: axis = AX_WHITE; break;
    default: return -1;
    }
    if (!g || !is_ours(SDL_GetGamepadID(g))) {
        return -1;
    }
    if (!SDL_GetGamepadButton(g, (SDL_GamepadButton)button)) {
        return 0;
    }
    return (SDL_GetJoystickAxis(SDL_GetGamepadJoystick(g), axis) + 32768) / 65535.0f;
}

static bool pad_attach(OgPad *p, uint16_t vendor, uint16_t product)
{
    pthread_mutex_lock(&g_lock);
    memset(p->report, 0, sizeof(p->report));
    memset(p->want, 0, sizeof(p->want));
    memset(p->sent, 0, sizeof(p->sent));
    p->known = false;
    pthread_mutex_unlock(&g_lock);
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.vendor_id = vendor;
    d.product_id = product;
    d.naxes = AX_COUNT;
    d.nbuttons = OG_BUTTONS;    /* (Guide's among them, never pressed: the numbers stay SDL's) */
    d.name = "Original Xbox Controller";
    d.userdata = p;
    d.Update = og_update;
    d.Rumble = og_rumble;
    /* its id known to the callbacks before SDL's lock is let go */
    SDL_LockJoysticks();
    p->id = SDL_AttachVirtualJoystick(&d);
    pthread_mutex_lock(&g_lock);
    p->shown = p->id;
    pthread_mutex_unlock(&g_lock);
    SDL_UnlockJoysticks();
    if (!p->id) {
        nc_log("xbased-app", "original Xbox controller: %s", SDL_GetError());
    }
    return p->id != 0;
}

static void pad_detach(OgPad *p)
{
    if (!p->id) {
        return;
    }
    SDL_DetachVirtualJoystick(p->id);
    p->id = 0;
    pthread_mutex_lock(&g_lock);
    p->shown = 0;
    p->known = false;
    pthread_mutex_unlock(&g_lock);
}

/* A report off the wire: the state's only (others have another type or length) */
static bool pad_report(OgPad *p, const uint8_t *r, size_t n)
{
    if (n < OG_REPORT || r[0] != 0 || r[1] != OG_REPORT) {
        return false;
    }
    pthread_mutex_lock(&g_lock);
    memcpy(p->report, r, OG_REPORT);
    p->known = true;
    pthread_mutex_unlock(&g_lock);
    return true;
}

/* ---- USB, all on the thread ---- */

static void pad_close(OgPad *p)
{
    pad_detach(p);
    if (p->intf) {
        if (p->source) {
            CFRunLoopRemoveSource(CFRunLoopGetCurrent(), p->source, kCFRunLoopDefaultMode);
        }
        (*p->intf)->USBInterfaceClose(p->intf);
        (*p->intf)->Release(p->intf);
    }
    p->source = NULL;
    p->intf = NULL;
    p->writing = false;
}

static void pad_free(OgPad *p)
{
    pad_close(p);
    if (p->retry) {
        CFRunLoopTimerInvalidate(p->retry);
        CFRelease(p->retry);
        p->retry = NULL;
    }
    if (p->service) {
        IOObjectRelease(p->service);
        p->service = 0;
    }
}

static void retry_cb(CFRunLoopTimerRef t, void *user)
{
    (void)t;
    OgPad *p = user;
    CFRelease(p->retry);
    p->retry = NULL;
    pad_open(p);
}

/* Closed, and tried again later if it's still plugged in */
static void pad_failed(OgPad *p, const char *what, IOReturn r)
{
    pad_close(p);
    uint64_t entry;
    const bool gone = r == kIOReturnNoDevice || r == kIOReturnNotAttached ||
                      IORegistryEntryGetRegistryEntryID(p->service, &entry) != KERN_SUCCESS;
    if (gone) {
        nc_log("xbased-app", "original Xbox controller: unplugged");
        pad_free(p);
        return;
    }
    if (p->tries == 0 || p->tries == OG_RETRIES) {
        nc_log("xbased-app", "original Xbox controller: %s failed (0x%08x)%s", what, (unsigned)r,
               r == kIOReturnExclusiveAccess ? ", another program has it" : "");
    }
    if (p->tries++ >= OG_RETRIES) {
        pad_free(p);
        return;
    }
    CFRunLoopTimerContext c = {.info = p};
    p->retry = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 2, 0, 0, 0, retry_cb, &c);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), p->retry, kCFRunLoopDefaultMode);
}

static void pad_write(OgPad *p);

static void write_cb(void *user, IOReturn r, void *arg)
{
    (void)arg;
    OgPad *p = user;
    if (!p->intf) {
        return;
    }
    p->writing = false;
    if (r == kIOReturnSuccess) {
        pad_write(p);   /* (changed meanwhile) */
    }
}

static void pad_write(OgPad *p)
{
    if (!p->intf || !p->out || p->writing) {
        return;
    }
    pthread_mutex_lock(&g_lock);
    const bool changed = memcmp(p->want, p->sent, sizeof(p->want)) != 0;
    memcpy(p->sent, p->want, sizeof(p->want));
    const uint8_t left = p->want[0], right = p->want[1];
    pthread_mutex_unlock(&g_lock);
    if (!changed) {
        return;
    }
    const UInt8 m[6] = {0, 6, left, left, right, right};
    memcpy(p->outbuf, m, sizeof(m));
    p->writing = (*p->intf)->WritePipeAsync(p->intf, p->out, p->outbuf, sizeof(m), write_cb, p) == kIOReturnSuccess;
}

static IOReturn pad_read(OgPad *p);

static void read_cb(void *user, IOReturn r, void *arg)
{
    OgPad *p = user;
    if (!p->intf || r == kIOReturnAborted) {
        if (p->intf) {
            pad_failed(p, "reading", r);
        }
        return;
    }
    if (r == kIOReturnSuccess) {
        if (pad_report(p, p->inbuf, (size_t)(uintptr_t)arg)) {
            p->errors = p->tries = 0;
        }
    } else if (r == kIOReturnNoDevice || r == kIOReturnNotAttached || ++p->errors > 5) {
        pad_failed(p, "reading", r);
        return;
    } else {
        (*p->intf)->ClearPipeStallBothEnds(p->intf, p->in);
    }
    r = pad_read(p);
    if (r != kIOReturnSuccess) {
        pad_failed(p, "reading", r);
    }
}

static IOReturn pad_read(OgPad *p)
{
    return (*p->intf)->ReadPipeAsync(p->intf, p->in, p->inbuf, sizeof(p->inbuf), read_cb, p);
}

/* The state as it is: the pad sends a report only as something changes, and
 * a worn stick rests off the centre */
static void pad_ask(OgPad *p)
{
    UInt8 number = 0;
    (*p->intf)->GetInterfaceNumber(p->intf, &number);
    IOUSBDevRequestTO q = {.bmRequestType = 0xa1, .bRequest = 1, .wValue = 0x0100, .wIndex = number,
                           .wLength = OG_REPORT, .pData = p->inbuf, .noDataTimeout = 200, .completionTimeout = 200};
    if ((*p->intf)->ControlRequestTO(p->intf, 0, &q) == kIOReturnSuccess) {
        pad_report(p, p->inbuf, q.wLenDone);
    }
}

static void pad_open(OgPad *p)
{
    IOCFPlugInInterface **plug = NULL;
    SInt32 score;
    IOReturn r = IOCreatePlugInInterfaceForService(p->service, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID,
                                                   &plug, &score);
    if (r != kIOReturnSuccess || !plug) {
        pad_failed(p, "opening", r);
        return;
    }
    OgIntf **intf = NULL;
    (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300), (LPVOID *)&intf);
    IODestroyPlugInInterface(plug);
    if (!intf) {
        pad_failed(p, "opening", kIOReturnUnsupported);
        return;
    }
    r = (*intf)->USBInterfaceOpen(intf);
    if (r != kIOReturnSuccess) {
        (*intf)->Release(intf);
        pad_failed(p, "opening", r);
        return;
    }
    p->intf = intf;
    p->in = p->out = 0;
    p->errors = 0;
    UInt8 n = 0;
    (*intf)->GetNumEndpoints(intf, &n);
    for (UInt8 i = 1; i <= n; i++) {
        UInt8 dir, num, type, interval;
        UInt16 size;
        if ((*intf)->GetPipeProperties(intf, i, &dir, &num, &type, &size, &interval) != kIOReturnSuccess ||
            type != kUSBInterrupt) {
            continue;
        }
        if (dir == kUSBIn && !p->in) {
            p->in = i;
        } else if (dir == kUSBOut && !p->out) {
            p->out = i;
        }
    }
    r = p->in ? (*intf)->CreateInterfaceAsyncEventSource(intf, &p->source) : kIOReturnUnsupported;
    if (r != kIOReturnSuccess) {
        pad_failed(p, "opening", r);
        return;
    }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), p->source, kCFRunLoopDefaultMode);
    UInt16 vendor = 0, product = 0;
    (*intf)->GetDeviceVendor(intf, &vendor);
    (*intf)->GetDeviceProduct(intf, &product);
    if (!pad_attach(p, vendor, product)) {
        pad_free(p);
        return;
    }
    nc_log("xbased-app", "original Xbox controller %04x:%04x%s", vendor, product, p->out ? "" : ", no motors");
    pad_ask(p);
    r = pad_read(p);
    if (r != kIOReturnSuccess) {
        pad_failed(p, "reading", r);
    }
}

static void found_cb(void *user, io_iterator_t it)
{
    (void)user;
    for (io_service_t s; (s = IOIteratorNext(it));) {
        OgPad *p = NULL;
        for (int i = 0; i < OG_PADS && !p; i++) {
            p = g_pad[i].service ? NULL : &g_pad[i];
        }
        if (!p) {
            IOObjectRelease(s);
            continue;
        }
        p->service = s;
        p->tries = 0;
        pad_open(p);
    }
}

/* The motors, or the stop: written waiting for it, as the process ends next */
static void kick_cb(void *user)
{
    (void)user;
    pthread_mutex_lock(&g_lock);
    const bool stop = g_stop;
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < OG_PADS; i++) {
        OgPad *p = &g_pad[i];
        if (!stop) {
            pad_write(p);
        } else if (p->intf && p->out) {
            UInt8 off[6] = {0, 6, 0, 0, 0, 0};
            (*p->intf)->WritePipe(p->intf, p->out, off, sizeof(off));
        }
    }
    if (stop) {
        CFRunLoopStop(CFRunLoopGetCurrent());
    }
}

static CFMutableDictionaryRef xid_matching(void)
{
    const int cls = 0x58, sub = 0x42;
    CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostInterface");
    CFMutableDictionaryRef props = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                                             &kCFTypeDictionaryValueCallBacks);
    CFNumberRef c = CFNumberCreate(NULL, kCFNumberIntType, &cls), s = CFNumberCreate(NULL, kCFNumberIntType, &sub);
    CFDictionarySetValue(props, CFSTR("bInterfaceClass"), c);
    CFDictionarySetValue(props, CFSTR("bInterfaceSubClass"), s);
    CFDictionarySetValue(m, CFSTR(kIOPropertyMatchKey), props);
    CFRelease(c);
    CFRelease(s);
    CFRelease(props);
    return m;
}

static void *og_thread(void *arg)
{
    (void)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    CFRunLoopRef loop = CFRunLoopGetCurrent();
    CFRunLoopSourceContext c = {.perform = kick_cb};
    CFRunLoopSourceRef kick = CFRunLoopSourceCreate(NULL, 0, &c);
    CFRunLoopAddSource(loop, kick, kCFRunLoopDefaultMode);
    pthread_mutex_lock(&g_lock);
    g_loop = loop;
    g_kick = kick;
    if (g_stop) {
        CFRunLoopSourceSignal(kick);
    }
    pthread_mutex_unlock(&g_lock);

    IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
    CFRunLoopAddSource(loop, IONotificationPortGetRunLoopSource(port), kCFRunLoopDefaultMode);
    io_iterator_t it = 0;
    const kern_return_t kr =
        IOServiceAddMatchingNotification(port, kIOFirstMatchNotification, xid_matching(), found_cb, NULL, &it);
    if (kr == KERN_SUCCESS) {
        found_cb(NULL, it);     /* those there already, and the notification armed */
    } else {
        nc_log("xbased-app", "original Xbox controllers can't be looked for (0x%08x)", (unsigned)kr);
    }
    CFRunLoopRun();

    pthread_mutex_lock(&g_lock);
    g_loop = NULL;
    g_stopped = true;
    pthread_cond_broadcast(&g_done);
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static bool g_started;

void og_pad_start(void)
{
    pthread_t t;
    if (!g_started && pthread_create(&t, NULL, og_thread, NULL) == 0) {
        pthread_detach(t);
        g_started = true;
    }
}

void og_pad_stop(void)
{
    if (!g_started) {
        return;
    }
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 300000000;     /* (a pad that doesn't answer can't hold xbased's end) */
    if (until.tv_nsec >= 1000000000) {
        until.tv_nsec -= 1000000000;
        until.tv_sec++;
    }
    pthread_mutex_lock(&g_lock);
    g_stop = true;
    if (g_loop) {
        CFRunLoopSourceSignal(g_kick);
        CFRunLoopWakeUp(g_loop);
    }
    while (!g_stopped && pthread_cond_timedwait(&g_done, &g_lock, &until) == 0) {
    }
    pthread_mutex_unlock(&g_lock);
}
