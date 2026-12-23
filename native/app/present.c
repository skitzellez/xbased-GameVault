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
#include "hw/xbox/hle/vk/display.h"
#include "hw/xbox/hle/vk/swapchain.h"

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

/* the console's pixels left after the crop, across and down */
static float crop_w(void)
{
    return 640.0f - (float)(g_crop_l + g_crop_r);
}

static float crop_h(void)
{
    return 480.0f - (float)(g_crop_t + g_crop_b);
}

/* How much overscan and the crop grow the frame, each axis: what's past
 * the frame's place is cut off (hle_present_set_clip) */
static void growth(float *kx, float *ky)
{
    const float k = g_overscan > 0 ? 100.0f / (100.0f - (float)g_overscan) : 1.0f + (float)g_overscan / 100.0f;
    *kx = k * 640.0f / crop_w();
    *ky = k * 480.0f / crop_h();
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

/* The frame's half size in the window (clip space): letterboxed to the
 * chosen shape: auto (a TV's for standard definition, HD frames their
 * own), 4:3, 16:9, or the window's (stretched). */
static void place(uint32_t fw, uint32_t fh, uint32_t ww, uint32_t wh, float *sx, float *sy)
{
    const float wa = (float)ww / (float)wh;
    float fa = (float)fw / (float)fh;
    switch (g_aspect) {
    case NC_ASPECT_4_3:
        fa = 4.0f / 3.0f;
        break;
    case NC_ASPECT_16_9:
        fa = 16.0f / 9.0f;
        break;
    case NC_ASPECT_STRETCH:
        fa = wa;
        break;
    default:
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
         * which D3D sets from it); else the console's setting. A frame
         * fills its shape, but for the 10x11 pixel modes (below). A
         * widescreen patch's picture is 16:9 whatever the title says: Bloody
         * Roar Extreme's and Rayman 3's still tell D3D 4:3, and their 16:9
         * came out squeezed into a 4:3 box (#532). */
        if (fa < 1.6f) {
            const uint32_t t = nc_dev_nv2a_av_title(), m = nc_dev_nv2a_av_mode();
            const bool wide = g_ws_patch ? true
                              : t        ? t == 2
                              : m && !(m & 0x80000000u) ? (m & 0x10000000u) != 0
                                                        : g_widescreen;
            fa = wide ? 16.0f / 9.0f : 4.0f / 3.0f;
        }
        break;
    }
    /* The 10x11 pixel modes (D3DPRESENTFLAG_10X11PIXELASPECTRATIO, the AV
     * mode's registers 0x0F-0x12, 640 pixels wide only): a TV shows their
     * pixels taller and thinner, the picture 10/11 of its shape's width with
     * black at each side, and their titles draw for that (the XDK: a
     * projection of 4:3.3). Filling the shape made them 10 % too wide:
     * Grand Theft Auto San Andreas's round map an ellipse (#754). Not when
     * the picture is stretched, or set to 16:9 whatever the title draws. */
    if (g_aspect != NC_ASPECT_STRETCH && g_aspect != NC_ASPECT_16_9) {
        const uint32_t m = nc_dev_nv2a_av_mode(), reg = (m >> 16) & 0xFFu;
        if (m && reg >= 0x0F && reg <= 0x12) {
            fa *= 10.0f / 11.0f;
        }
    }
    /* the crop cuts the frame, it doesn't stretch it: the place takes the
     * shape of what is left (Metal Gear Solid 2's 640 x 448 picture inside
     * its 480 lines, 16 cut off the top and the bottom: 1.43, not 4:3 with
     * the picture stretched 7 % taller), and the frame, grown each way by
     * what is cut off that way (growth), keeps its own */
    if (g_aspect != NC_ASPECT_STRETCH) {
        fa *= crop_w() / 640.0f * 480.0f / crop_h();
    }
    *sx = *sy = 1.0f;
    if (wa > fa) {
        *sx = fa / wa;
    } else {
        *sy = wa / fa;
    }
    /* overscan as a TV's: that much of the frame hidden past its place's
     * edges (the frame grown: 10% hidden, 90% shown), or underscan, that
     * much border; the same shape */
    float kx, ky;
    growth(&kx, &ky);
    *sx *= kx;
    *sy *= ky;
}

/* A change of the shape chosen (Settings, the in-game menu's over the
 * picture) eases the frame into its new place over a fifth of a second
 * instead of jumping; the frame's own changes (a game's mode) don't. */
static float g_cur_sx = -1.0f, g_cur_sy, g_from_sx, g_from_sy;
static uint64_t g_tween_t0;
static uint64_t g_shape = ~0ull;

/* the four crops in one number, 8 bits each */
static uint64_t crops(void)
{
    return (uint64_t)(uint32_t)g_crop_l | (uint64_t)(uint32_t)g_crop_r << 8 | (uint64_t)(uint32_t)g_crop_t << 16 |
           (uint64_t)(uint32_t)g_crop_b << 24;
}

static void tween(float *sx, float *sy)
{
    const uint64_t shape = (uint64_t)(uint32_t)g_aspect | (uint64_t)g_widescreen << 4 |
                           (uint64_t)(uint32_t)(g_overscan + 64) << 8 | crops() << 16;
    const uint64_t now = now_ns();
    if (g_cur_sx < 0.0f) {
        g_shape = shape;
    } else if (shape != g_shape) {
        g_shape = shape;
        g_from_sx = g_cur_sx;
        g_from_sy = g_cur_sy;
        g_tween_t0 = now;
    }
    if (g_tween_t0) {
        const float k = (float)(now - g_tween_t0) / 220e6f;
        if (k >= 1.0f) {
            g_tween_t0 = 0;
        } else {
            const float e = 1.0f - (1.0f - k) * (1.0f - k) * (1.0f - k);
            *sx = g_from_sx + (*sx - g_from_sx) * e;
            *sy = g_from_sy + (*sy - g_from_sy) * e;
        }
    }
    g_cur_sx = *sx;
    g_cur_sy = *sy;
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
static void wait_next_frame(uint32_t seen)
{
    const uint64_t now = now_ns(), next = nc_dev_nv2a_next_vsync(now);
    const uint64_t until = next ? next + 500000ull : now + 4000000ull;
    /* the subframes starting again before (hle_present_subframes_at): a new
     * frame looked for till then, to the instant */
    const int64_t sub = hle_present_subframes_at();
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
    const uint32_t fronts = hle_disp_fronts();     /* before the look: one coming meanwhile ends the wait */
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
    const bool locked = nc_dev_nv2a_vblank_locked(), as_they_come = !locked || nc_dev_nv2a_vblank_timed();
    hle_disp_early_after(!locked && early_on() && !hle_present_each_refresh() ? 1000000 : 0);
    hle_present_by_vsync(locked);
    /* Without a new frame of the game's, the overlay's changes (a notice
     * fading in or out, a menu's) go out with its next one while it sends
     * them (one in the last 50 ms), and at most once a refresh when it
     * doesn't. Presented each time the loop came round, each picture the
     * frame filtered and scaled down from its render size again, up to 360
     * a second beside the game's 60, the game's own frames waited behind
     * them on the GPU: Dead or Alive 2 Ultimate at 5x on a GTX 1060 dropped
     * frames as the notice of a screenshot faded (#628). */
    const bool fresh = hle_present_front_new();
    bool again = false;
    if (g_presented_ns && !fresh && !hle_present_each_refresh()) {
        const uint64_t now = now_ns(), next = nc_dev_nv2a_next_vsync(g_presented_ns);
        again = now < (next ? next : g_presented_ns + 4000000ull) || (!g_run_over && now - g_fresh_ns < 50000000ull);
    }
    if (again || (!g_tween_t0 && hle_present_unchanged(win, key))) {
        if (as_they_come) {
            wait_next_frame(fronts);
        } else {
            nc_dev_nv2a_display_pickup(now_ns()); /* it looked: the vblank keeps clear of it */
            wait_next_vsync();
        }
        return true;
    }
    uint32_t ww = 0, wh = 0, fw = 0, fh = 0;
    if (!hle_present_begin(win, &ww, &wh)) {
        return false;
    }
    if (!as_they_come) {
        nc_dev_nv2a_display_pickup(now_ns()); /* the vblank keeps clear of it */
    }
    float sx = 1.0f, sy = 1.0f;
    if (hle_present_frame(&fw, &fh)) {
        place(fw, fh, ww, wh, &sx, &sy);
        tween(&sx, &sy);
        /* grown (overscan, the crop): what's past the frame's place is cut
         * off there, as a TV's frame does, not shown over the bars beside
         * it (a 4:3 game's edges in a wide window stayed in sight) */
        float kx, ky;
        growth(&kx, &ky);
        hle_present_set_clip(kx > 1.0f ? sx / kx : 1.0f, ky > 1.0f ? sy / ky : 1.0f);
        hle_present_set_growth(kx, ky);
        /* a crop more on one side than the other: the frame moved over by
         * half the difference, so what is left of it fills the place (#756:
         * Tomb Raider's flicker at the bottom alone cut off, the top kept) */
        hle_present_set_shift((float)(g_crop_l - g_crop_r) / 640.0f, (float)(g_crop_t - g_crop_b) / 480.0f);
        __atomic_store_n(&g_shown, true, __ATOMIC_RELAXED);
    }
    const float fps = nc_osd_fps();
    hle_present_set_osd(nc_osd_level() ? (fps > 0 ? fps : 0.01f) : 0);
    hle_present_end(sx, sy, fxaa, upscale, g_dbg.average, g_down, key);
    g_presented_ns = now_ns();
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
    g_cur_sx = -1.0f;
    g_cur_sy = g_from_sx = g_from_sy = 0.0f;
    g_tween_t0 = 0;
    g_shape = ~0ull;
    g_presented_ns = g_fresh_ns = 0;
#ifdef XBASED_UWP
    g_fronts = 0;
#endif
}
