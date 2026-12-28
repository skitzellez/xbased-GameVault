/*
 * xbased native core, app front end — presenting the HLE GPU's front image.
 *
 * Once per display refresh the window's thread hands its window to the HLE
 * GPU's presenter (hw/xbox/hle/vk/swapchain.h), which draws the
 * front frame into it through a Vulkan swapchain: here, the frame's place in
 * the window (letterboxed to the chosen shape) and the anti-aliasing chosen
 * (nc_present_set_fxaa, nc_present_set_upscale).
 */
#include "native/app/app.h"
#include "native/dev/dev.h"
#include "hw/xbox/hle/host.h"
#include "hw/xbox/hle/pb/pbdraw.h"
#include "hw/xbox/hle/vk/display.h"
#include "hw/xbox/hle/vk/swapchain.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "native/core/devenv.h"
#include "native/core/props.h"
#include "hw/xbox/hle/prop.h"
#include <time.h>

static int g_aspect = NC_ASPECT_AUTO;
static bool g_widescreen;
static bool g_ws_patch;     /* a widescreen patch on: auto's SD frames 16:9 (#532) */
static int g_overscan;          /* percent: > 0 the edges cut off, < 0 a border */
static int g_crop_l, g_crop_r, g_crop_t, g_crop_b;  /* console pixels off each edge */
static bool g_fxaa;
static int g_upscale = NC_UPSCALE_BILINEAR;
static int g_down;              /* downsampling: the console's resolution times it (0 off) */
static bool g_shown;

/* Frame rate from the HLE GPU's presented frames. */
static uint64_t g_win_presented, g_win_start_ns, g_last_present_ns, g_seen_presented;
static float g_fps, g_avg_ms, g_last_ms;

/* debug.xbased.present, for comparisons on the device (read every 64
 * refreshes): "fxaa" / "nofxaa", "fsr" / "bilinear" (the upscaling),
 * "noaverage" (a larger frame sampled bilinearly); otherwise the settings. */
static struct {
    int fxaa, upscale;      /* -1: the setting's */
    bool average;
} g_dbg = {-1, -1, true};

int nc_upscale_from_name(const char *v)
{
    return v && (!strcmp(v, "fsr") || !strcmp(v, "sgsr")) ? NC_UPSCALE_FSR
           : v && !strcmp(v, "nearest")                     ? NC_UPSCALE_NEAREST
           : v && !strcmp(v, "integer")                     ? NC_UPSCALE_INTEGER
                                                            : NC_UPSCALE_BILINEAR;
}

static pthread_t g_prep;
static bool g_prep_on;

static void *prep_thread(void *arg)
{
    hle_present_prepare(arg);
    return NULL;
}

void nc_present_prepare_start(HleWindow *win)
{
    g_prep_on = pthread_create(&g_prep, NULL, prep_thread, win) == 0;
}

void nc_present_prepare_wait(void)
{
    if (g_prep_on) {
        pthread_join(g_prep, NULL);
        g_prep_on = false;
    }
}

bool nc_present_init(void)
{
    hle_disp_gamma_by_consumer(true); /* before the core starts: frames come without it */
    nc_log("xbased-app", "present: Vulkan; FXAA %s, upscaling %s", g_fxaa ? "on" : "off",
           g_upscale == NC_UPSCALE_FSR ? "FSR" : g_upscale == NC_UPSCALE_NEAREST ? "nearest" :
           g_upscale == NC_UPSCALE_INTEGER ? "integer" : "bilinear");
    return true;
}

void nc_present_set_fxaa(bool on)
{
    g_fxaa = on;
}

void nc_present_set_upscale(int mode)
{
    g_upscale = mode;
}

void nc_present_set_down(int k)
{
    g_down = k == 1 || k == 2 || k == 4 ? k : 0;
}

void nc_present_set_aspect(int mode)
{
    g_aspect = mode;
}

void nc_present_set_widescreen(bool on)
{
    g_widescreen = on;
}

void nc_present_set_widescreen_patch(bool on)
{
    g_ws_patch = on;
    hle_pbd_movies(on);
}

static int crop_side(int v, int max)
{
    return v < 0 ? 0 : v > max ? max : v;
}

void nc_present_set_crop(int l, int r, int t, int b)
{
    g_crop_l = crop_side(l, 96);
    g_crop_r = crop_side(r, 96);
    g_crop_t = crop_side(t, 72);
    g_crop_b = crop_side(b, 72);
}

void nc_present_set_overscan(int pct)
{
    g_overscan = pct < -20 ? -20 : pct > 20 ? 20 : pct;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void count_frames(void)
{
    const uint64_t now = now_ns();
    const uint64_t presented = hle_disp_stats().presented;
    nc_osd_tick(presented);
    if (!g_win_start_ns) {
        g_win_start_ns = now;
        g_win_presented = g_seen_presented = presented;
        return;
    }
    if (presented > g_seen_presented) {
        if (g_last_present_ns) {
            g_last_ms = (float)(now - g_last_present_ns) / 1e6f / (float)(presented - g_seen_presented);
        }
        g_last_present_ns = now;
        g_seen_presented = presented;
    }
    /* Frames over the time between the first and the last of them seen, a
     * second or more apart: counted in fixed half seconds, a frame more or
     * less in one read as 58 or 62 at a steady 60. */
    if (g_last_present_ns > g_win_start_ns && g_last_present_ns - g_win_start_ns >= 1000000000ull) {
        const uint64_t n = presented - g_win_presented;
        const float ms = (float)(g_last_present_ns - g_win_start_ns) / 1e6f;
        g_fps = (float)n * 1000.0f / ms;
        g_avg_ms = n ? ms / (float)n : 0.0f;
        g_win_start_ns = g_last_present_ns;
        g_win_presented = presented;
    } else if (now - g_win_start_ns >= 2000000000ull) {
        g_fps = 0.0f;                       /* nothing shown for a while */
        g_avg_ms = 0.0f;
        g_win_start_ns = now;
        g_win_presented = presented;
    }
}

void nc_present_stats(float *fps, float *avg_ms, float *last_ms)
{
    *fps = g_fps;
    *avg_ms = g_avg_ms;
    *last_ms = g_last_ms;
}

bool nc_present_shown(void)
{
    return __atomic_load_n(&g_shown, __ATOMIC_RELAXED);
}

static void debug_poll(void)
{
    static unsigned n;
    if (n++ % 64) {
        return;
    }
    char v[NC_PROP_VALUE_MAX] = "";
    hle_prop_get("debug.xbased.present", v);
    g_dbg.fxaa = strstr(v, "nofxaa") ? 0 : strstr(v, "fxaa") ? 1 : -1;
    g_dbg.upscale = strstr(v, "fsr")        ? NC_UPSCALE_FSR
                    : strstr(v, "integer")  ? NC_UPSCALE_INTEGER
                    : strstr(v, "nearest")  ? NC_UPSCALE_NEAREST
                    : strstr(v, "bilinear") ? NC_UPSCALE_BILINEAR
                                            : -1;
    g_dbg.average = !strstr(v, "noaverage");
}

/* What the frame's place in the window goes by (vk/fit.h): the shape
 * chosen, a TV's for a standard definition frame in Automatic and an HD
 * frame's own, 4:3, 16:9 or the window's (stretched), the crops and overscan. */
static HleFitIn fit_in(uint32_t fw, uint32_t fh, uint32_t ww, uint32_t wh)
{
    const uint32_t m = nc_dev_nv2a_av_mode(), reg = (m >> 16) & 0xFFu;
    HleFitIn in = {.ww = (float)ww, .wh = (float)wh, .crop = {g_crop_l, g_crop_r, g_crop_t, g_crop_b},
                   .overscan = g_overscan};
    bool wide = false;
    switch (g_aspect) {
    case NC_ASPECT_4_3:
        in.shape = 4.0f / 3.0f;
        break;
    case NC_ASPECT_16_9:
        in.shape = 16.0f / 9.0f;
        break;
    case NC_ASPECT_STRETCH:
        break;
    default:
        in.shape = (float)fw / (float)fh;
        /* A standard-definition frame (640x480, 720x480, 640x576, 720x576:
         * under 16:10) is the TV's whole 4:3 picture, whatever its pixel
         * count (the XDK's video modes: all four are native resolutions of
         * one picture; 720x480 at its own 3:2 was 12 % too wide, PAL's
         * 576 lines 6 to 17 % too narrow), or anamorphic 16:9: 16:9 only
         * for a title that draws it, 4:3 for one that doesn't, whatever
         * the console's setting. The title's own D3DPRESENTFLAG_WIDESCREEN
         * (native/kernel/ex.c nc_kernel_av_title_scan: the one choice that
         * holds at 480p, whose AV mode is the same for both shapes); else,
         * on a standard-definition output, the AV mode's WSS flag (bit 28,
         * which D3D sets from it); else the console's setting. A
         * widescreen patch's picture is 16:9 whatever the title says: Bloody
         * Roar Extreme's and Rayman 3's still tell D3D 4:3, and their 16:9
         * came out squeezed into a 4:3 box (#532). But not a movie's frame,
         * which the patch leaves as it was: the shape it has without one
         * (#898). */
        if (in.shape < 1.6f) {
            const uint32_t t = nc_dev_nv2a_av_title();
            wide = g_ws_patch && !hle_present_frame_movie() ? true
                   : t        ? t == 2
                   : m && !(m & 0x80000000u) ? (m & 0x10000000u) != 0
                                             : g_widescreen;
            in.shape = wide ? 16.0f / 9.0f : 4.0f / 3.0f;
        }
        break;
    }
    /* The 10x11 pixel modes (D3DPRESENTFLAG_10X11PIXELASPECTRATIO, the AV
     * mode's registers 0x0F-0x12, 640 pixels wide only): a TV shows their
     * pixels taller and thinner, the picture 10/11 of its shape's width with
     * black at each side, and their titles draw for that (the XDK: a
     * projection of 4:3.3). Filling the shape made them 10 % too wide:
     * Grand Theft Auto San Andreas's round map an ellipse (#754). A 16:9
     * title's fills the shape in Automatic all the same, in proportion: the
     * black beside it was past the edges of a widescreen TV, and on a 16:9
     * screen Burnout 3 had bars all round. Not when the picture is
     * stretched, or set to 16:9 whatever the title draws. */
    in.narrow = m && reg >= 0x0F && reg <= 0x12 && (g_aspect == NC_ASPECT_AUTO || g_aspect == NC_ASPECT_4_3);
    in.fill = in.narrow && wide;
    return in;
}

/* A change of the shape chosen (Settings, the in-game menu's over the
 * picture) eases the frame into its new place over a fifth of a second
 * instead of jumping; the frame's own changes (a game's mode) don't. */
static HleFit g_cur, g_from;
static bool g_cur_on;           /* g_cur: this run's last picture's place */
static uint64_t g_tween_t0;
static uint64_t g_shape = ~0ull;

/* the four crops in one number, 8 bits each */
static uint64_t crops(void)
{
    return (uint64_t)(uint32_t)g_crop_l | (uint64_t)(uint32_t)g_crop_r << 8 | (uint64_t)(uint32_t)g_crop_t << 16 |
           (uint64_t)(uint32_t)g_crop_b << 24;
}

static void tween(HleFit *to)
{
    const uint64_t shape = (uint64_t)(uint32_t)g_aspect | (uint64_t)g_widescreen << 4 |
                           (uint64_t)(uint32_t)(g_overscan + 64) << 8 | crops() << 16;
    const uint64_t now = now_ns();
    if (!g_cur_on) {
        g_shape = shape;
    } else if (shape != g_shape) {
        g_shape = shape;
        g_from = g_cur;
        g_tween_t0 = now;
    }
    if (g_tween_t0) {
        const float k = (float)(now - g_tween_t0) / 220e6f;
        if (k >= 1.0f) {
            g_tween_t0 = 0;
        } else {
            const float e = 1.0f - (1.0f - k) * (1.0f - k) * (1.0f - k);
            for (int i = 0; i < 4; i++) {
                to->frame[i] = g_from.frame[i] + (to->frame[i] - g_from.frame[i]) * e;
                to->sight[i] = g_from.sight[i] + (to->sight[i] - g_from.sight[i]) * e;
            }
        }
    }
    g_cur = *to;
    g_cur_on = true;
}

static uint64_t g_presented_ns;     /* the last picture's present */
static uint64_t g_fresh_ns;         /* the last one with a new frame of the game's */
static bool g_run_over;             /* the game's run ended (nc_present_run_end): no frame of its to come */
#ifdef XBASED_UWP
static uint32_t g_fronts;           /* the game's frames seen (nc_vsync_presented) */
#endif

/* With nothing new to show, the refresh goes by: the panel keeps the image,
 * and the loop waits for the next vsync, as acquiring an image paced it. */
static void wait_next_vsync(void)
{
    const uint64_t now = now_ns(), next = nc_dev_nv2a_next_vsync(now);
    uint64_t until = next ? next + 500000ull : now + 4000000ull;
    /* (or till the subframes start again: hle_present_subframes_at) */
    const int64_t sub = hle_present_subframes_at();
    if (sub > 0 && (uint64_t)sub < until) {
        until = (uint64_t)sub > now ? (uint64_t)sub : now;
    }
    const struct timespec ts = {(time_t)(until / 1000000000ull), (long)(until % 1000000000ull)};
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
}

/* ---- pictures faster than the display ----
 * With V-Sync a present waits for its refresh once a few are queued, on some
 * drivers (NVIDIA's) with the queue the game's draws go by: a game over the
 * display's rate, its own lifted or fast forward's, went no faster than it.
 * One a refresh then goes out, the newest picture there is, and the others
 * are never sent. By the clock, up to half a refresh early: a game at the
 * display's rate, give or take, sends them all.
 *
 * Never more than a refresh from now: those that keep to the vblanks or have
 * their refreshes (fill_due) take their turns too and wait for none, each a
 * little sooner than the mode's rate has it perhaps. The first picture after
 * them, the dashboard's as a game ends, waits for one refresh and not for
 * the sum of theirs. */
static uint64_t g_turn_ns;          /* the next one's turn */

static uint64_t display_refresh(void)
{
#ifdef XBASED_UWP
    return nc_dev_nv2a_display_period();
#else
    return nc_dev_nv2a_mode_period();
#endif
}

static void turn_taken(uint64_t now)
{
    const uint64_t pd = display_refresh(), next = g_turn_ns + pd, least = now + pd / 2, most = now + pd;
    g_turn_ns = !pd || !hle_present_vsynced() ? 0 : next < least ? least : next > most ? most : next;
}

/* Waits for it (true: it did) */
static bool turn_wait(void)
{
    if (g_turn_ns <= now_ns()) {
        return false;
    }
    const struct timespec ts = {(time_t)(g_turn_ns / 1000000000ull), (long)(g_turn_ns % 1000000000ull)};
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    return true;
}

#if !defined(__ANDROID__) && !defined(__APPLE__)
#define FILL_REFRESHES 1
/* ---- a picture for each refresh ----
 * With V-Sync on, each vblank's picture goes out as many times as the display
 * refreshes in one: once at 60 Hz beside 60, twice at 120, four times at 240.
 * One rule for every display. One with a fixed rate shows the same as with
 * one present, and a variable one (G-Sync, FreeSync) is never left without a
 * picture: given one every 16.7 or 33 ms it repeats the last by itself, when
 * the driver sees fit, and a new one coming meanwhile waits for that to end
 * (Dead or Alive 2 Ultimate on a Radeon 890M, 120 Hz: 57 % of the pictures
 * more than 4 ms off their beat).
 *
 * Each present has its refresh, one after another (g_fill.next). What one is
 * off by when it goes on, all those after it are (fill_went_on). The driver
 * tells when (hle_present_on: a thread waits for them, never this one), and
 * with a driver that can't, the display's own refreshes do (vsync.c,
 * hle_present_refreshed).
 *
 * A new picture goes on as many refreshes after the last new one as their
 * vblanks are apart (fill_line, fill_slot), whenever it came. One that misses
 * its refresh, whatever for, leaves all those after it as late: they keep
 * their beat, and the vblank goes back to its place before them bit by bit
 * (hle_host_display_sync, nv2a.c place_vblank), which nobody sees. Made up
 * for at once, by a refresh less, each hitch was two pictures off their beat.
 * A refresh with no new picture by its last moment has the last one again
 * (fill_turn, fill_ahead).
 *
 * The lead, from a vblank to its picture's refresh, is what the slowest of
 * late take from the vblank to their flip, from there to the GPU's end of
 * them (fill_ended), and the driver's room to put them on, which grows when
 * one ready in time went on late twice in a while (fill_missed). LEAD_LEAST
 * at least: what games' odd pictures come late by, the most part of them.
 *
 * Where the refreshes are no whole number in a frame (50 beside 120, 60
 * beside 144) no vsync evens them out: the presents are handed to the display
 * at instants spread evenly over the frame (hle_present_at), theirs to keep
 * with a variable rate. All together there, the second was over long before
 * the next picture and the driver repeated it by itself: one picture in three
 * of Serious Sam at 50, on that Radeon, went on 8 to 12 ms late.
 *
 * The Xbox shows the newest picture at each of its compositor's refreshes, 60
 * a second (vk/swapchain.c MAILBOX), and tells nothing of them: none queues,
 * the vblank keeps to those refreshes by vsync.c, and all that is left there
 * is one a vblank, a new picture at once, the last again once none came. Its
 * output is a variable one all the same where the TV is: Far Cry Instincts at
 * 30 went on unevenly at 120 Hz where Rayman 3 at 60 did not. */
#ifdef XBASED_UWP
#define FILL_TOLD 0
#define FILL_AFTER 3000000ull       /* its two images: a picture right behind a repeat waits a refresh for its own */
#define LEAD_FIRST 5000000ull
#define LEAD_LEAST 5000000ull
#else
#define FILL_TOLD 1
#define LEAD_FIRST 12000000ull      /* (the first 2 * LEAD_WATCH pictures, their times not known yet) */
#define LEAD_LEAST 8000000ull
#endif
#define LEAD_WATCH   64
#define LEAD_DOWN    200000ull       /* a picture */
#define ROOM_FIRST   3000000ull
#define ROOM_STEP    1000000ull
#define ROOM_HELD    1000000ull     /* ... for one handed over at its instant */
#define ROOM_AGAIN   10000000000ull
#define ROOM_FORGET  3000.0         /* a present */
#define ROOM_DOWN    32768u         /* presents on time since the last that spoke for more: a step less */
#define FILL_WAY     16             /* presents on their way, at most */
#define FILL_REACH   1000000ull     /* the soonest a present sent now goes on */
#define FILL_WAKE    500000ull      /* what the presenter wakes late by */
#define FILL_QUIET   200000000ull   /* no new picture for as long: the next one starts a beat of its own */
#define FILL_GAP     4              /* refreshes */
#define FILL_BEHIND  2              /* frames behind its place: the same */
#define FILL_FAR     240            /* vblanks */
#define FILL_REST    4096
#define FILL_SLIDE   250000.0       /* a vblank */
#define FILL_PARTS   16
#define FILL_MANY    1.25f          /* pictures a vblank */
#define VSYNC_MOVED  1500000.0
/* How long the slowest of the last SLOW_ALL took: what SLOW_NEAR of the last
 * LEAD_WATCH did, or SLOW_APART far from each other, and any up to SLOW_ODD
 * longer. Beyond that it's a load's hitch or a menu's, seen whatever the
 * lead: given it, a slow start of Halo 2 left 42 ms from its vblanks to the
 * display for half a minute. */
#define SLOW_ALL     1024u
#define SLOW_NEAR    4
#define SLOW_APART   3
#define SLOW_ODD     3000u          /* us */
typedef struct FillSlow {
    uint32_t took[SLOW_ALL];        /* us */
    unsigned n;
    uint64_t slow;
    double most;                    /* what most of them take, about */
} FillSlow;
typedef struct FillSent {
    uint64_t id, picture;           /* the present, and its pass on the GPU */
    double on;                      /* when it is to go on */
    uint64_t went, looked, done;    /* when it went to the GPU, was last seen on it, and ended (0: not yet) */
    bool fresh, full, seen;         /* with a new picture; it waited for its image; its end seen as it came */
} FillSent;
static struct {
    unsigned chain;                 /* the swapchain all this is of */
    unsigned m;                     /* presents a vblank */
    bool spread;                    /* ... at instants of their own, no whole number of refreshes */
    double period, step;            /* the display's refresh as its presents go on, and from one present to the next */
    double next;                    /* when the next present goes on (0: not known) */
    FillSent q[FILL_WAY];           /* those before it not told of yet */
    unsigned nq;
    double pic;                     /* when the last new picture goes on (0: none yet), */
    uint64_t vb;                    /* ... of this vblank */
    uint32_t front;                 /* the newest picture (HleDispLook fronts), */
    uint64_t came, of;              /* ... when it came, and its vblank */
    uint64_t first;                 /* the vblank of the first since the last shown (0: none) */
    unsigned second;                /* pictures in a row that were the second of their vblank */
    float rate;                     /* pictures a vblank, of late */
    float comes[FILL_PARTS];        /* where in a frame the pictures come (fill_when), */
    uint64_t begin;                 /* ... and how long after a vblank those of it begin */
    bool again;                     /* the present due is the last picture again, */
    uint64_t turn;                  /* ... and when it goes out; */
    unsigned missed_on;             /* the refreshes that went by with it due */
    FillSlow late, took;            /* from the vblanks to their pictures, from those to the GPU's end */
    uint64_t lead, room;
    uint64_t missed, had;           /* one ready in time went on late: when, and the time it had */
    double enough;                  /* the least time one had that went on in time, of late */
    unsigned pics, told, steady;    /* new pictures sent, presents told of, and those on time since one wasn't, */
    unsigned calm;                  /* ... or since one wasn't for want of room */
    unsigned far;                   /* vblanks in a row far from their place, however long it is taken there */
    uint64_t fed;                   /* the last vblank told of the display's */
    uint64_t went;                  /* the last present went out */
} g_fill;

static void fill_slow_add(FillSlow *f, uint64_t t)
{
    uint32_t near[SLOW_NEAR] = {0}, part[SLOW_ALL / LEAD_WATCH + 3] = {0}, often = 0;     /* (parts: the newest at 1) */
    f->took[f->n % SLOW_ALL] = t < 1000000000ull ? (uint32_t)(t / 1000) : 1000000u;
    f->most += ((double)t - f->most) / (f->n < 16 ? f->n + 1 : 16);
    const unsigned at = f->n++, n = f->n < SLOW_ALL ? f->n : SLOW_ALL;
    for (unsigned i = 0; i < n; i++) {
        uint32_t v = f->took[(at - i) % SLOW_ALL], *p = &part[1 + at / LEAD_WATCH - (at - i) / LEAD_WATCH];
        *p = v > *p ? v : *p;
        for (unsigned k = 0; i < LEAD_WATCH && k < SLOW_NEAR; k++) {
            const uint32_t was = near[k];
            near[k] = v > was ? v : was;
            v = v > was ? was : v;
        }
    }
    for (unsigned k = 0; k < SLOW_APART; k++) {
        unsigned most = 1;
        for (unsigned i = 2; i < sizeof(part) / sizeof(part[0]) - 1; i++) {
            most = part[i] > part[most] ? i : most;
        }
        often = part[most];
        part[most - 1] = part[most] = part[most + 1] = 0;
    }
    often = near[SLOW_NEAR - 1] > often ? near[SLOW_NEAR - 1] : often;
    uint32_t slow = often;
    for (unsigned i = 0; i < n; i++) {
        slow = f->took[i] > slow && f->took[i] <= often + SLOW_ODD ? f->took[i] : slow;
    }
    f->slow = 1000ull * slow;
}

static uint64_t fill_room(void)
{
    return g_fill.spread ? ROOM_HELD : g_fill.room;
}

/* The lead for the slowest of them: up at once, down LEAD_DOWN a picture; no
 * more than the window's images take on their way */
static void fill_lead(void)
{
    const uint64_t late = g_fill.late.slow, two = 2 * nc_dev_nv2a_vblank_period();
    const uint64_t way = (uint64_t)(fmax(hle_present_images() - 2.5, 1) * g_fill.step), most = late + (way < two ? way : two);
    const uint64_t least = (g_fill.pics < 2 * LEAD_WATCH ? LEAD_FIRST : LEAD_LEAST) -
                           (g_fill.spread ? ROOM_FIRST - ROOM_HELD : 0);
    uint64_t want = late + FILL_WAKE + g_fill.took.slow + fill_room();
    want = want > most ? most : want;
    want = want < least ? least : want;
    g_fill.lead = want >= g_fill.lead || g_fill.lead - want < LEAD_DOWN ? want : g_fill.lead - LEAD_DOWN;
}

#ifndef XBASED_UWP                  /* (the Xbox has none) */
/* ---- a limiter ----
 * One lets so many presents a second through and no more: "Max Frame Rate" in
 * NVIDIA's panel (a little under the display's rate, as G-Sync's users set
 * it, or 60 for every game), a laptop's on its battery, RivaTuner's. It holds
 * each call until its rate has it. With two a vblank asked for at 120 Hz, 117
 * a second had each picture go on later than the one before and the vblank,
 * which keeps to them, later with it: the game ran at 58.6 fps (Burnout 3, a
 * GeForce RTX 4080). At 60 a second the last picture went out again in every
 * other one's place.
 *
 * So where the calls are held most of the time and end further apart than
 * asked for, a picture goes out as it comes, once, as with no refreshes to
 * fill. On a variable display, as many as the limiter lets through, at
 * instants spread evenly over the frame. One a vblank at 60 Hz and a limiter
 * a little under it (58, 59) stay as they are: the game goes at its pace, a
 * little slow and even. A GPU that can't keep up for a while may hold them
 * too: all of them asked for again after LIMIT_REST, each time a longer one. */
#define LIMIT_WATCH 128
#define LIMIT_REST  60000000000ull
static struct {
    unsigned chain;                 /* the swapchain it is so for */
    uint64_t calls, last;           /* the calls looked at, and when the last of them ended */
    unsigned m;                     /* this watch's: the presents a vblank asked for, */
    unsigned n, apart;              /* ... the calls, and those that ended half as far again apart as asked for, */
    double all, others, held;       /* ... their time from one's end to the next's, without those, and within the calls */
    unsigned most;                  /* the presents a vblank it lets through */
    uint64_t till, rest;            /* ... until then (0: all), and for how long the next time */
} g_limit;

static void limit_watch(unsigned m)
{
    g_limit.m = m;
    g_limit.n = g_limit.apart = 0;
    g_limit.all = g_limit.others = g_limit.held = 0;
}

/* The presents a vblank of the m asked for that a limiter leaves (0: as the
 * pictures come) */
static unsigned limited(uint64_t now, unsigned m)
{
    uint64_t end, took;
    if (g_limit.chain != g_fill.chain) {
        memset(&g_limit, 0, sizeof(g_limit));
        g_limit.chain = g_fill.chain;
        g_limit.calls = hle_present_calls(0, &end, &took);
        g_limit.rest = LIMIT_REST;
    }
    if (g_limit.till && now >= g_limit.till) {
        g_limit.till = 0;
        g_limit.rest *= 4;
        limit_watch(0);
    }
    for (; g_limit.calls < hle_present_calls(g_limit.calls, &end, &took); g_limit.calls++) {
        const double d = (double)(end - g_limit.last), step = g_fill.step;
        g_limit.last = end;
        if (!g_fill.m || g_fill.m != g_limit.m || d > step * 8) {
            limit_watch(g_fill.m);      /* (another pace, a pause) */
            continue;
        }
        g_limit.all += d;
        g_limit.held += (double)took;
        if (d > step * 1.5) {
            g_limit.apart++;
        } else {
            g_limit.others += d;
        }
        if (++g_limit.n < LIMIT_WATCH) {
            continue;
        }
        const bool low = g_limit.apart > LIMIT_WATCH / 4;
        const double each = low ? g_limit.all / g_limit.n : g_limit.others / (g_limit.n - g_limit.apart);
        if (g_limit.held > g_limit.all * 3 / 4 && each > step * (g_fill.m == 1 ? 1.04 : 1.01)) {
            g_limit.most = (unsigned)((double)nc_dev_nv2a_vblank_period() * 1.01 / each);
            g_limit.till = now + g_limit.rest;
            nc_log("xbased-app", "present: a limiter holds the calls (%.0f %% of the time, %.2f ms apart where %.2f were "
                   "asked for): %u a vblank at most", 100 * g_limit.held / g_limit.all, each / 1e6, step / 1e6, g_limit.most);
        }
        limit_watch(g_fill.m);
    }
    return !g_limit.till || m <= g_limit.most ? m : nc_dev_nv2a_display_variable() ? g_limit.most : 0;
}
#endif

/* The presents a vblank (0: as the pictures come) */
static unsigned fill_refreshes(uint64_t now)
{
    if (g_fill.chain != hle_present_chain()) {
        memset(&g_fill, 0, sizeof(g_fill));     /* another window size, screen or mode */
        g_fill.chain = hle_present_chain();
        g_fill.room = ROOM_FIRST;
        g_fill.lead = LEAD_FIRST;
        g_fill.enough = 1e9;
    }
    const uint64_t vb = nc_dev_nv2a_last_vblank(), pd = display_refresh(), frame = nc_dev_nv2a_vblank_period();
    const uint64_t tol = nc_dev_nv2a_lock_near(frame);
    unsigned m = pd ? (unsigned)((frame + tol) / pd) : 0;
    if (!m || !vb || nc_dev_nv2a_uncapped() || g_run_over || now > vb + 3 * frame || !hle_present_vsynced() ||
        (FILL_TOLD && g_presented_ns && !hle_present_id())) {
        m = 0;
    }
    m = m < 8 ? m : 8;
    const unsigned all = m;
#ifndef XBASED_UWP
    m = m ? limited(now, m) : 0;
#endif
    const bool spread = m && (m < all || pd * m + tol < frame);
    if (m != g_fill.m || spread != g_fill.spread) {
        g_fill.m = m;
        g_fill.spread = spread;
        g_fill.next = g_fill.pic = 0;
        g_fill.nq = g_fill.steady = 0;
        g_fill.period = (double)pd;
    }
    g_fill.step = spread ? (double)frame / m : g_fill.period;
    return m;
}

/* Where a vblank's picture has its refresh by the last new one's: as many
 * after it as their vblanks are apart */
static double fill_line(uint64_t vb)
{
    const double n = round(((double)vb - (double)g_fill.vb) / (double)nc_dev_nv2a_vblank_period());
    return g_fill.pic + n * g_fill.m * g_fill.step;
}

/* How long before its refresh a present goes out at the latest: what the GPU
 * and the driver take, but not before a new picture comes, as most have of
 * late, that is on time for it. (The lead may just have grown, the vblank not
 * there yet: the last picture went out again in the new one's place, and
 * GTA III had one a refresh late every second.) */
static double fill_ahead(void)
{
    const uint64_t vb = nc_dev_nv2a_last_vblank();
    const double needs = (double)(g_fill.took.slow + fill_room());
    const double has = (g_fill.pic ? fill_line(vb) - (double)vb : (double)g_fill.lead) - g_fill.late.most - (double)FILL_WAKE;
    return has < needs && has > (double)(FILL_REACH + 2 * FILL_WAKE) ? has : needs;
}

/* A new picture's refresh: its vblank's, or the next one's after a picture
 * of the same one. The nearest to the lead after the vblank with none before
 * it, or so far behind (a load's hitch) that it starts again.
 *
 * One that came before the last was shown has the place of that one, the
 * delay as much less from there on. In its own, more than a frame before it
 * goes out, the next came first and had a later one still: after a hitch of
 * 50 ms the last picture stayed on for half a second more, 33 coming
 * meanwhile (Halo 2 at 60 fps, a Radeon 890M). */
static double fill_slot(void)
{
    const double p = g_fill.step, frame = (double)nc_dev_nv2a_vblank_period(), to = (double)(g_fill.of + g_fill.lead);
    if (g_fill.pic && g_fill.of <= g_fill.vb + FILL_QUIET) {
        const double next = g_fill.pic + g_fill.m * p, t = fmax(fill_line(g_fill.first ? g_fill.first : g_fill.of), next);
        if (t < to + FILL_BEHIND * frame + p / 2) {
            const double slide = FILL_SLIDE * (t - g_fill.pic) / frame;
            return g_fill.spread ? t + fmax(fmin(to - t, slide), -slide) : t;   /* (no refresh to keep to: back to the lead so) */
        }
    }
    return g_fill.spread ? to : g_fill.next + round((to - g_fill.next) / p) * p;
}

/* When the next present goes out, and with which picture (g_fill.again). One
 * a newer picture could come for waits to the last moment; none goes out
 * longer before its refresh than the lead. */
static uint64_t fill_turn(bool fresh)
{
    const uint64_t frame = nc_dev_nv2a_vblank_period();
    const double p = g_fill.step;
    g_fill.again = !fresh;
#if !FILL_TOLD
    if (!g_fill.spread) {
        return fresh ? 1 : g_fill.vb + frame + g_fill.late.slow + FILL_AFTER;
    }
#endif
    /* (the last new one's own, not those of a still picture) */
    bool sure = g_fill.pic && g_fill.vb < g_fill.of + 2 * frame && g_fill.next + p / 2 < g_fill.pic + g_fill.m * p;
    if (fresh) {
        const double t = fill_slot();
        g_fill.again = g_fill.next + p / 2 < t;
        /* (the second of its vblank, one its refreshes all went by for, and those of a game faster than the
         * vblanks: a newer one may come in its place) */
        sure = g_fill.again || ((!g_fill.pic || g_fill.of > g_fill.vb + frame / 2) &&
                                g_fill.next + p / 2 < t + g_fill.m * p && g_fill.rate < FILL_MANY);
    }
    const double at = g_fill.next - (sure ? (double)g_fill.lead + p / 2 : fill_ahead());
    return at > 1 ? (uint64_t)at : 1;
}

/* The vblank a picture that came then is of (fill_when) */
static uint64_t fill_vblank(uint64_t came)
{
    const uint64_t frame = nc_dev_nv2a_vblank_period(), vb = nc_dev_nv2a_last_vblank(), t = came - g_fill.begin;
    return vb - (t < vb ? (vb - t + frame - 1) / frame * frame : 0);
}

/* Where in a frame the pictures come of late. They are of the vblank before
 * them; where some come right before one and some right after it (a game that
 * waits for the vblank after its flip, pictures taken as they are written),
 * of the last one before the longest while none comes in. */
static void fill_when(uint64_t came)
{
    const uint64_t frame = nc_dev_nv2a_vblank_period(), vb = nc_dev_nv2a_last_vblank();
    const uint64_t x = came >= vb ? (came - vb) % frame : frame - 1 - (vb - 1 - came) % frame;
    unsigned run = 0, best = 0, end = 0;
    for (unsigned i = 0; i < FILL_PARTS; i++) {
        g_fill.comes[i] *= 1.0f - 1.0f / LEAD_WATCH;
    }
    g_fill.comes[x * FILL_PARTS / frame] += 1;
    for (unsigned i = 0; i < 2 * FILL_PARTS; i++) {
        run = g_fill.comes[i % FILL_PARTS] < 1.5f ? run + 1 : 0;
        if (run > best && run <= FILL_PARTS) {
            best = run;
            end = i + 1;            /* (the part after it) */
        }
    }
    const bool over = g_fill.comes[FILL_PARTS - 1] >= 1.5f && g_fill.comes[0] >= 1.5f && best >= 3;
    const uint64_t begin = over ? (end * 4 - best) * frame / (4 * FILL_PARTS) % frame : 0;
    if (begin == g_fill.begin) {
        return;
    }
    const uint64_t was = fill_vblank(g_fill.came);
    g_fill.begin = begin;
    const uint64_t is = fill_vblank(g_fill.came);
    if (is != was && g_fill.came) {
        /* the same pictures, of another vblank from now on, their lead as much less or more */
        const uint64_t less = is > was ? is - was : 0;
        g_fill.vb += is - was;
        g_fill.first += g_fill.first ? is - was : 0;
        g_fill.lead = !less ? g_fill.lead + (was - is) : g_fill.lead > LEAD_LEAST + less ? g_fill.lead - less : LEAD_LEAST;
        memset(&g_fill.late, 0, sizeof(g_fill.late));
    }
}

/* A new picture */
static void fill_new(const HleDispLook *l)
{
    const uint64_t frame = nc_dev_nv2a_vblank_period(), of = g_fill.of;
    fill_when(l->came_ns);
    g_fill.of = fill_vblank(l->came_ns);
    g_fill.first = g_fill.first ? g_fill.first : g_fill.of;
    const unsigned n = l->fronts - g_fill.front, vbs = g_fill.of > of ? (unsigned)((g_fill.of - of + frame / 2) / frame) : 0;
    g_fill.rate = !g_fill.came || vbs > 32 ? 1 : g_fill.rate * powf(0.875f, (float)vbs) + (n < 8 ? (float)n : 8) / 8;
    g_fill.front = l->fronts;
    g_fill.came = l->came_ns;
    if (g_fill.rate < FILL_MANY) {
        fill_slow_add(&g_fill.late, g_fill.came - g_fill.of);
    }
}

/* Whether a present goes out now, a new picture there or not (fresh) */
static bool fill_due(uint64_t now, bool fresh, const HleDispLook *l)
{
    const double p = g_fill.step, soon = (double)(now + FILL_REACH);
    if (!g_fill.next) {
        g_fill.next = soon;
    } else if (g_fill.next < soon) {
        g_fill.next = g_fill.spread ? soon : g_fill.next + ceil((soon - g_fill.next) / p) * p;
        g_fill.missed_on++;
    }
    if (fresh && l->fronts != g_fill.front) {
        fill_new(l);
    }
    g_fill.turn = fill_turn(fresh);
    if (g_fill.missed_on > 1 && FILL_TOLD && g_fill.turn > now) {
        g_fill.turn = now;          /* (two refreshes went by with none: whatever the reckoning, out it goes) */
    }
    return now >= g_fill.turn;
}

/* The image is there, waited for or not: which picture goes in it (true: the new one) */
static bool fill_which(uint64_t now, bool fresh, const HleDispLook *l)
{
    fill_due(now, fresh, l);
    if (g_fill.spread) {
        const double t = g_fill.again ? 0 : fill_slot();
        g_fill.next = t > g_fill.next - g_fill.step / 2 && t > (double)(now + FILL_REACH) ? t : g_fill.next;
        hle_present_at((uint64_t)g_fill.next);
    }
    return !g_fill.again;
}

/* The present went out */
static void fill_sent(bool fresh)
{
    const uint64_t frame = nc_dev_nv2a_vblank_period();
    if (hle_present_sent() > g_fill.went + (uint64_t)(FILL_GAP * g_fill.period)) {
        g_fill.told = 0;            /* a while with none: the display takes a few to its step again */
    }
    g_fill.went = hle_present_sent();
    if (g_fill.nq == FILL_WAY) {
        memmove(&g_fill.q[0], &g_fill.q[1], --g_fill.nq * sizeof(g_fill.q[0]));
    }
    g_fill.q[g_fill.nq++] = (FillSent){ .id = hle_present_id(), .picture = hle_present_last(), .on = g_fill.next,
                                        .went = hle_present_sent(), .looked = hle_present_sent(), .fresh = fresh,
                                        .full = hle_present_waited() };
    if (fresh) {
        /* the second of its vblank, no newer one by its last moment, has the
         * next one's place; one after another, though no more come than
         * vblanks do, they are the vblank's before from now on */
        const bool second = g_fill.pic && g_fill.of < g_fill.vb + frame / 2;
        g_fill.second = second && g_fill.rate < FILL_MANY ? g_fill.second + 1 : 0;
        g_fill.pic = g_fill.next;
        g_fill.vb = FILL_TOLD && second && g_fill.second < 3 ? g_fill.vb + frame : g_fill.of;
        g_fill.first = 0;
        g_fill.pics++;
        fill_lead();
    }
#if !FILL_TOLD
    else if (!g_fill.spread) {
        /* (for the vblank after its last one's, or the last there was where
         * none had gone out for a while: a load with no picture yet sent
         * them one behind the other, 2000 a second, from the first vblank on) */
        const uint64_t begin = g_fill.begin, vb = nc_dev_nv2a_last_vblank();
        g_fill.begin = 0;
        g_fill.vb = fill_vblank(g_fill.vb + frame * 3 / 2);
        g_fill.vb = vb > g_fill.vb + FILL_BEHIND * frame ? vb : g_fill.vb;
        g_fill.begin = begin;
    }
#endif
    g_fill.next += g_fill.step;
    g_fill.missed_on = 0;
}

/* A present ready in time went on late, with so much time to spare: twice
 * near each other, and the driver takes more room than thought. Not where
 * others went on in time with less: one now and then it leaves for the next
 * refresh however long it was there (14 ms, every 20 s or so, on a Radeon
 * 890M). */
static void fill_missed(uint64_t had, uint64_t now)
{
    const uint64_t most = nc_dev_nv2a_vblank_period() * 3 / 2;
    if ((double)had >= g_fill.enough) {
        return;
    }
    g_fill.calm = 0;
    if (!g_fill.missed || now > g_fill.missed + ROOM_AGAIN) {
        g_fill.had = had;
        g_fill.missed = now;
        return;
    }
    had = had < g_fill.had ? had : g_fill.had;
    g_fill.room = (had > g_fill.room ? had : g_fill.room) + ROOM_STEP;
    g_fill.room = g_fill.room < most ? g_fill.room : most;
    g_fill.missed = 0;
    fill_lead();
}

/* A present went on at: all those after it as much later, or sooner */
static void fill_went_on(const FillSent *s, uint64_t at)
{
    const double p = g_fill.period, mode = (double)display_refresh();
    double e = (double)at - s->on;
    g_fill.told++;
    if (fabs(e) <= VSYNC_MOVED) {
        g_fill.steady++;
        if (s->done) {
            g_fill.enough = fmin(s->on - (double)s->done, g_fill.enough + ROOM_FORGET);
        }
        if (++g_fill.calm % ROOM_DOWN == 0) {
            g_fill.room = g_fill.room > ROOM_FIRST + ROOM_STEP ? g_fill.room - ROOM_STEP : ROOM_FIRST;
        }
        g_fill.period = fmax(fmin(p + e / 512, mode + mode / 250), mode - mode / 250);
        e *= g_fill.steady < 8 ? 0.5 : 0.125;
    } else {
        if (e > 0 && g_fill.told > 8 && !s->full) {
            /* the GPU's, or the driver's */
            const double had = s->on - (double)s->done;
            if (!s->done) {
                fill_slow_add(&g_fill.took, (uint64_t)fmax(s->on + fmin(e, p / 2) - (double)(s->went + fill_room()), 0));
            } else if (had >= (double)(fill_room() - FILL_WAKE)) {
                fill_missed((uint64_t)had, at);
            } else if (s->seen && !s->fresh) {
                fill_slow_add(&g_fill.took, s->done - s->went);
            }
        }
        g_fill.steady = 0;
    }
    g_fill.next += e;
    for (unsigned i = 0; i < g_fill.nq; i++) {
        g_fill.q[i].on += e;
    }
    if (g_fill.pic && g_fill.pic + p / 2 > s->on) {
        g_fill.pic += e;
    }
}

/* What the driver told of since, and the vblank to its place before the
 * pictures' refreshes */
static void fill_learn(uint64_t now)
{
    uint64_t at, next;
    if (g_fill.spread || !FILL_TOLD) {
        return;
    }
    while (g_fill.nq && hle_present_on(g_fill.q[0].id, &at)) {
        const FillSent s = g_fill.q[0];
        if (at && (double)at > s.on + VSYNC_MOVED) {
            /* late, or told of late: the next one says */
            const bool two = g_fill.nq > 1 && hle_present_on(g_fill.q[1].id, &next);
            if (!two && now < at + (uint64_t)g_fill.period + 1000000) {
                break;
            }
            if (two && next && (double)(next - at) < g_fill.period - VSYNC_MOVED) {
                at = 0;
            }
        }
        memmove(&g_fill.q[0], &g_fill.q[1], --g_fill.nq * sizeof(g_fill.q[0]));
        if (at) {
            fill_went_on(&s, at);
        }
    }
    if (g_fill.steady < 3 || !g_fill.next || !g_fill.pic) {
        return;
    }
    const uint64_t vb = nc_dev_nv2a_last_vblank();
    if (vb > g_fill.vb + FILL_QUIET) {
        /* (a still picture: the count from it would go wrong by and by. The vblank before's: this one's place is free) */
        g_fill.pic = fill_line(vb) - g_fill.m * g_fill.step;
        g_fill.vb = vb - nc_dev_nv2a_vblank_period();
    }
    const double p = g_fill.period, on = g_fill.next + round((fill_line(vb) - g_fill.next) / p) * p;
    const double is = on - (double)vb, off = (double)g_fill.lead - is;
    if (vb != g_fill.fed) {
        g_fill.fed = vb;
        g_fill.far = fabs(off) > p / 4 && g_fill.far < FILL_FAR + FILL_REST ? g_fill.far + 1 : 0;
    }
    /* (the short way round the refresh is this one's. Never there: the times told are the presents' own, not the
     * display's, and the vblank stays where it is for a while) */
    double to = g_fill.far > FILL_FAR ? is : is + fmax(fmin(off, p * 3 / 8), -p * 3 / 8);
    while (to < 0) {
        to += p;
    }
    hle_host_display_sync((uint64_t)on, (uint64_t)p, (uint64_t)to);
}

/* Waits for the GPU's end of what is on its way, no longer than nothing else
 * is due (false: none to wait for) */
static bool fill_ended(void)
{
    if (!FILL_TOLD && !g_fill.spread) {
        return false;
    }
    for (unsigned i = 0; i < g_fill.nq; i++) {
        FillSent *s = &g_fill.q[i];
        if (s->done) {
            continue;
        }
        const uint64_t frame = nc_dev_nv2a_vblank_period(), vb = nc_dev_nv2a_last_vblank() + frame;
        const uint64_t held = hle_present_held_next(), again = g_fill.turn, new = g_fill.came + frame - FILL_REACH;
        const uint64_t was = now_ns();
        uint64_t till = again < vb ? again : vb;
        till = held && held < till ? held : till;
        till = new > was && new < till ? new : till;
        const bool before = hle_present_done(s->picture, 0);
        if (!before && (was >= till || !hle_present_done(s->picture, till - was))) {
            s->looked = now_ns();
            return was < till;
        }
        s->done = now_ns();
        s->seen = !s->full && (!before || was - s->looked < FILL_REACH);    /* (else done long before this look) */
        if (s->seen && s->fresh) {
            fill_slow_add(&g_fill.took, s->done - s->went);
        }
        if (g_fill.spread) {
            g_fill.nq -= i + 1;     /* (none is told of) */
            memmove(&g_fill.q[0], &g_fill.q[i + 1], g_fill.nq * sizeof(g_fill.q[0]));
        }
        return true;
    }
    return false;
}
#endif

/* Desktop, the vblank not locked to the display (a variable refresh rate
 * display, G-Sync or FreeSync, or a refresh a frame isn't a whole number
 * of): with nothing new to show, the loop waits for the next frame and
 * shows it as it comes, at most until the next vsync (+0.5 ms; 4 ms without
 * one) for the window's events. Waiting for the vsync instead, a frame went
 * out on the panel's first tick after it came: at 60 fps beside a 280 Hz
 * mode 8 to 26 ms apart, and a variable refresh rate display, whose refresh
 * follows each present, swung with the game at a steady 60. Locked (60 Hz,
 * 120 Hz), the presents keep to the vsyncs as before: shown as they came
 * there, they were a little less even (0.8 to 1.1 ms of jitter, 0.7 to
 * 0.95 before). */
static void wait_next_frame(uint32_t seen, unsigned fill)
{
    const uint64_t now = now_ns(), next = nc_dev_nv2a_next_vsync(now);
    const uint64_t until = next ? next + 500000ull : now + 4000000ull;
    /* the subframes starting again before (hle_present_subframes_at): a new
     * frame looked for till then, to the instant */
    int64_t sub = hle_present_subframes_at();
#ifdef FILL_REFRESHES
    if (fill) {
        const uint64_t held = hle_present_held_next(), due = g_fill.turn;
        sub = (int64_t)(held && held < due ? held : due);
    }
#else
    (void)fill;
#endif
    if (sub > 0 && (uint64_t)sub < until) {
        if ((uint64_t)sub > now + 1000000ull && hle_disp_wait_front(seen, (int)(((uint64_t)sub - now) / 1000000ull))) {
            return;
        }
        if ((uint64_t)sub > now_ns()) {
            const struct timespec ts = {(time_t)((uint64_t)sub / 1000000000ull), (long)((uint64_t)sub % 1000000000ull)};
            clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        }
        return;
    }
    const int ms = until > now ? (int)((until - now + 999999ull) / 1000000ull) : 1;
    hle_disp_wait_front(seen, ms);
}

/* debug: XBASED_HLE_EARLY=0, every frame as it's flipped (A/B) */
static bool early_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = nc_devenv("XBASED_HLE_EARLY");
        on = !(e && !strcmp(e, "0"));
    }
    return on;
}

bool nc_present_frame(HleWindow *win)
{
    nc_present_prepare_wait();
#ifdef FILL_REFRESHES
    hle_present_held(now_ns());
#endif
    count_frames();
    debug_poll();
    const bool fxaa = g_dbg.fxaa < 0 ? g_fxaa : g_dbg.fxaa != 0;
    const int upscale = g_dbg.upscale < 0 ? g_upscale : g_dbg.upscale;
    /* what places and filters the frame, beside it and the window (the
     * crops folded over the AV mode's bits: a change of one is a change of
     * the key, and the shape's tween catches any other) */
    const uint64_t key = ((uint64_t)fxaa | (uint64_t)upscale << 1 | (uint64_t)g_dbg.average << 4 |
                          (uint64_t)g_widescreen << 5 | (uint64_t)(g_down == 4 ? 3 : g_down) << 6 |
                          (uint64_t)(uint32_t)g_aspect << 8 | (uint64_t)(uint32_t)(g_overscan + 64) << 16 |
                          (uint64_t)(nc_dev_nv2a_av_mode() >> 16) << 40 | (uint64_t)nc_dev_nv2a_av_title() << 56) ^
                         crops() << 24;
    /* A display that shows each frame as it comes, and a GPU behind the
     * flips: each one taken as it's written, to queue right behind it
     * (hle_disp_early_after). With the vblank locked to the display a frame
     * has a refresh to be done in, and goes out by the vsyncs. */
    const bool locked = nc_dev_nv2a_vblank_locked();
    bool as_they_come = !locked || nc_dev_nv2a_vblank_timed(), send = false;
#ifdef __ANDROID__
    as_they_come = true;                            /* (the vblank has its place for it: nv2a.c g_disp_takes_ns) */
#endif
    HleDispLook look;
    bool fresh = hle_present_front_new(&look);
    const uint32_t fronts = look.fronts;            /* (one coming meanwhile ends the wait) */
    bool by_vsync = locked;
    unsigned fill = 0;
#ifdef FILL_REFRESHES
    fill = fill_refreshes(now_ns());
    by_vsync &= !(FILL_TOLD && fill);
#ifndef XBASED_UWP
    nc_dev_nv2a_display_filled(fill != 0);
#endif
    hle_present_set_repeats(fill);
    if (fill) {
        as_they_come = true;
        fill_learn(now_ns());
        send = fill_due(now_ns(), fresh, &look);
    }
#endif
    hle_disp_early_after(!by_vsync && early_on() && !hle_present_each_refresh() ? 1000000 : 0);
    hle_present_by_vsync(by_vsync);
    /* Without a new frame of the game's, the overlay's changes (a notice
     * fading in or out, a menu's) go out with its next one while it sends
     * them (one in the last 50 ms), and at most once a refresh when it
     * doesn't. Presented each time the loop came round, each picture the
     * frame filtered and scaled down from its render size again, up to 360
     * a second beside the game's 60, the game's own frames waited behind
     * them on the GPU: Dead or Alive 2 Ultimate at 5x on a GTX 1060 dropped
     * frames as the notice of a screenshot faded (#628). */
    bool again = false;
    if (g_presented_ns && !fresh && !fill && !hle_present_each_refresh()) {
        const uint64_t now = now_ns(), next = nc_dev_nv2a_next_vsync(g_presented_ns);
        again = now < (next ? next : g_presented_ns + 4000000ull) || (!g_run_over && now - g_fresh_ns < 50000000ull);
    }
    if (fill ? !send : again || (!g_tween_t0 && hle_present_unchanged(win, key))) {
#ifdef FILL_REFRESHES
        if (fill && fill_ended()) {
            return true;
        }
#endif
        if (as_they_come) {
            wait_next_frame(fronts, fill);
        } else {
            nc_dev_nv2a_display_pickup(now_ns()); /* it looked: the vblank keeps clear of it */
            wait_next_vsync();
        }
        return true;
    }
    if (!fill && (!locked || nc_dev_nv2a_uncapped()) && turn_wait()) {
        return true;
    }
    uint32_t ww = 0, wh = 0, fw = 0, fh = 0;
    if (!hle_present_begin(win, &ww, &wh)) {
        return false;
    }
    if (!as_they_come) {
        nc_dev_nv2a_display_pickup(now_ns()); /* the vblank keeps clear of it */
        if (fresh) {
            nc_dev_nv2a_display_came(look.came_ns);
        }
    }
#ifdef __ANDROID__
    if (as_they_come && locked && fresh) {
        nc_dev_nv2a_display_came(look.came_ns);
    }
#endif
#ifdef FILL_REFRESHES
    if (fill) {
        fresh = hle_present_front_new(&look);
        fresh = fill_which(now_ns(), fresh, &look);
        hle_present_keep(!fresh);
    }
#endif
    HleFitIn in = {.ww = (float)ww, .wh = (float)wh};
    HleFit fit = HLE_FIT_WINDOW;
    if (hle_present_frame(&fw, &fh)) {
        in = fit_in(fw, fh, ww, wh);
        hle_fit(&in, &fit);
        tween(&fit);
        /* (the run before's last picture isn't this one's first: a state's load
         * faded into it, drawn in a shape this run hadn't told yet, #860) */
        if (!hle_present_frame_kept()) {
            __atomic_store_n(&g_shown, true, __ATOMIC_RELAXED);
        }
    }
    const float fps = nc_osd_fps();
    hle_present_set_osd(nc_osd_level() ? (fps > 0 ? fps : 0.01f) : 0);
    hle_present_end(&in, &fit, fxaa, upscale, g_dbg.average, g_down, key);
    g_presented_ns = now_ns();
    turn_taken(g_presented_ns);
#ifdef FILL_REFRESHES
    if (fill) {
        fill_sent(fresh);
    }
#endif
    if (fresh) {
        g_fresh_ns = g_presented_ns;
    }
#ifdef XBASED_UWP
    if (fronts != g_fronts) {
        g_fronts = fronts;
        nc_vsync_presented(now_ns());   /* a new frame's (its lead after its vblank) */
    }
#endif
    return true;
}

void nc_present_run_end(void)
{
    g_run_over = true;
}

void nc_present_run_reset(void)
{
    g_run_over = false;
    g_aspect = NC_ASPECT_AUTO;
    g_widescreen = g_ws_patch = false;
    g_overscan = 0;
    g_crop_l = g_crop_r = g_crop_t = g_crop_b = 0;
    g_fxaa = false;
    g_upscale = NC_UPSCALE_BILINEAR;
    g_down = 0;
    __atomic_store_n(&g_shown, false, __ATOMIC_RELAXED);
    g_win_presented = g_win_start_ns = g_last_present_ns = g_seen_presented = 0;
    g_fps = g_avg_ms = g_last_ms = 0.0f;
    g_cur_on = false;
    g_tween_t0 = 0;
    g_shape = ~0ull;
    g_presented_ns = g_fresh_ns = g_turn_ns = 0;
#ifdef XBASED_UWP
    g_fronts = 0;
#endif
}
