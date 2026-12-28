/*
 * xbased front end — the dashboard's settings: the global ones (tabs), a
 * game's, its mods and cheats, its save states, the controls and their
 * remapping, online play.
 */
#include "native/app/ui/console_cfg.h"
#include "native/app/ui/dash_int.h"
#include "native/app/ui/dash_disc.h"
#include "native/app/ui/dash.h"
#include "native/app/ui/cheat_text.h"
#include "native/app/ui/input_map.h"
#include "native/app/ui/sbc.h"
#include "native/arcade/profiles.h"
#include "native/app/mod_fit.h"
#include "native/app/mod_jmp.h"
#include "native/core/fold_image.h"
#include "native/app/presets.h"
#include "native/app/shader_opts.h"
#include "native/app/win_mods.h"
#include "native/core/xcheat.h"
#include "native/kernel/kernel.h"
#ifdef __ANDROID__
#include "native/app/gpu_driver.h"
#include "native/compat/android/android_app.h"
#endif
/* (a state's JPEG thumbnail, load_thumb) */
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#include "stb_image.h"

#include <ctype.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "native/net/share.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

int nc_io_title_device_mode(uint32_t title_id, const char *name); /* native/kernel/io.c: a title's disc speed */
bool nc_io_title_disc_fast(uint32_t title_id);                     /* ... fast unless its settings say */
int nc_dev_nv2a_title_pace_mode(uint32_t title_id, const char *name); /* native/dev/nv2a.c: its own frame rate */

/* a game folder (or file) to take out of the library, once the user says so */
static char g_unlist[1024], g_unlist_q[1200];
static bool g_unlist_file;

static void unlist_yes(Dash *d)
{
    cfg_remove_value(&d->global, g_unlist_file ? "gamefile" : "gamedir", g_unlist);
    cfg_save(&d->global);
}

/* ------------------------------------------------------------ shared rows */

/* a setting as it applies to what's being edited: a game's own, else the
 * global one, else def */
static const char *applied(const char *key, const char *def)
{
    const char *v = D.editing_game ? cfg_get(&D.game, key) : NULL;
    v = v ? v : cfg_get(&D.global, key);
    return v ? v : def;
}

/* The beam simulator can be had on this display: its refresh 2-4 times a
 * console's (60 or 50 Hz), or full screen at a multiple of 60 Hz (fsrate)
 * and a mode of the display's that is one (win_main.c fs_mode). Looked at
 * once a second. */
static bool beam_avail(void)
{
    static double t;
    static bool ok;
    const double now = ui_time();
    if (t > 0 && now - t < 1.0) {
        return ok;
    }
    t = now;
    ok = false;
    SDL_Window *w = dash_win();
    const SDL_DisplayID d = w ? SDL_GetDisplayForWindow(w) : SDL_GetPrimaryDisplay();
    const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(d);
    if (m && (nc_presets_beam_fit(m->refresh_rate, 60.0f) || nc_presets_beam_fit(m->refresh_rate, 50.0f))) {
        ok = true;
        return ok;
    }
    const char *fr = applied("fsrate", "desktop");    /* (a game's own, editing it) */
    const SDL_DisplayMode *dm = SDL_GetDesktopDisplayMode(d);
    if (strcmp(fr, "60") != 0 || !dm) {
        return ok;
    }
    int n = 0;
    SDL_DisplayMode **ms = SDL_GetFullscreenDisplayModes(d, &n);
    for (int i = 0; ms && i < n && !ok; i++) {
        ok = ms[i]->w == dm->w && ms[i]->h == dm->h && ms[i]->refresh_rate <= dm->refresh_rate + 0.5f &&
             nc_presets_beam_fit(ms[i]->refresh_rate, 60.0f);
    }
    SDL_free(ms);
    return ok;
}

/* The selected row's filter has options: A opens them (#805), its hint says
 * so (the settings' screens clear it each frame) */
static bool g_sopt_row;

/* v (a "crt" value, or "signal"'s: sig) has options; looked at again when
 * it changes or after a while (a preset's files read) */
static bool sopt_has(const char *v, bool sig)
{
    static char last[2][160];
    static bool has[2];
    static double at[2];
    if (strcmp(last[sig], v) != 0 || ui_time() - at[sig] > 5.0) {
        static NcShaderOpt o[NC_SOPT_MAX];
        snprintf(last[sig], sizeof(last[sig]), "%s", v);
        at[sig] = ui_time();
        has[sig] = nc_sopt_list(v, sig, o, NC_SOPT_MAX) > 0;
    }
    return has[sig];
}

/* the next opt_choice for key's filter: A on it its options (sig: the
 * video signal's) */
static bool sopt_before(const char *key, const char *def, bool sig)
{
    const bool has = sopt_has(applied(key, def), sig);
    if (has) {
        opt_next_opens();
    }
    return has;
}

/* ... after it: the options opened, titled as the row names the value */
static void sopt_after(List *l, bool has, const char *key, const char *def, bool sig, const char *const *vals,
                       const char *const *names, int n)
{
    if (has && list_selected(l)) {
        g_sopt_row = true;
    }
    if (opt_opened()) {
        const char *v = applied(key, def), *title = v;
        for (int i = 0; i < n; i++) {
            if (!strcmp(vals[i], v)) {
                title = names[i];
            }
        }
        shader_opts_open(v, sig, title);
    }
}

/* The CRT filter: off, the built-in ones, the presets shipped that are in
 * the shaders folder, then the user's own .slangp files at its top (#463);
 * the beam simulator greyed where the display can't run it. */
static void row_crt(List *l)
{
    enum { MAXV = 4 + 4 + 24 };
    static char user[24][128], uval[24][160], uname[24][128];
    static int nu = -1;
    static double scanned;
    if (nu < 0 || ui_time() - scanned > 2.0) {
        scanned = ui_time();
        nu = nc_presets_user(user, 24);
        for (int i = 0; i < nu; i++) {
            snprintf(uval[i], sizeof(uval[i]), "%s%s", NC_CRT_FILE, user[i]);
            snprintf(uname[i], sizeof(uname[i]), "%s", user[i]);
            char *dot = strrchr(uname[i], '.');
            if (dot) {
                *dot = 0;
            }
        }
    }
    const char *vals[MAXV], *names[MAXV];
    bool avail[MAXV];
    int n = 0;
    static const char *const bv[] = {"0", "1", "2", "3"};
    const char *bn[] = {T(S_OFF), T(S_CRT_SOFT), T(S_CRT_TV), T(S_CRT_ARCADE)};
    for (int i = 0; i < 4; i++) {
        vals[n] = bv[i];
        names[n] = bn[i];
        avail[n++] = true;
    }
    static const char *const pv[] = {NC_CRT_GUEST, NC_CRT_LOTTES, NC_CRT_GEOM, NC_CRT_BEAM};
    const char *pn[] = {"CRT Guest Advanced", "CRT Lottes", "CRT Geom", T(S_CRT_BEAM)};
    for (int i = 0; i < 4; i++) {
        char p[1200];
        if (nc_presets_crt_path(pv[i], p, sizeof(p))) {
            vals[n] = pv[i];
            names[n] = pn[i];
            avail[n++] = !nc_presets_is_beam(pv[i]) || beam_avail();
        }
    }
    for (int i = 0; i < nu && n < MAXV; i++) {
        vals[n] = uval[i];
        names[n] = uname[i];
        avail[n++] = true;
    }
    /* the beam simulator's own help while it's the value; not with black
     * frames (#697) */
    const bool bfi = atoi(applied("bfi", "0")) > 0;
    for (int i = 0; i < n; i++) {
        avail[i] = avail[i] && !(bfi && nc_presets_is_beam(vals[i]));
    }
    if (nc_presets_is_beam(applied("crt", "0"))) {
        list_next_off(LIST_ON, S_H_BEAM);
        if (!beam_avail()) {
            list_next_off(LIST_OFF_VALUE, S_H_BEAM_NA);
        }
    }
    const bool has = sopt_before("crt", "0", false);
    opt_choice_avail(l, S_CRT, "crt", vals, names, n, "0", avail, bfi ? S_H_BEAM_BFI : S_H_BEAM_NA);
    sopt_after(l, has, "crt", "0", false, vals, names, n);
}

#ifndef XBASED_UWP
/* The display's refresh as a game gets it, in whole Hz: its mode's, or full
 * screen's highest multiple of 60 Hz when that's set (fsrate, win_main.c
 * fs_mode); *k its refreshes a 60 Hz frame (2 to 8, within 1 %; 0 none).
 * Looked at once a second. */
static int bfi_display(int *k)
{
    static double t;
    static int hz, kk;
    const double now = ui_time();
    if (t > 0 && now - t < 1.0) {
        *k = kk;
        return hz;
    }
    t = now;
    SDL_Window *w = dash_win();
    const SDL_DisplayID d = w ? SDL_GetDisplayForWindow(w) : SDL_GetPrimaryDisplay();
    const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(d);
    float r = m ? m->refresh_rate : 0;
    const SDL_DisplayMode *dm = SDL_GetDesktopDisplayMode(d);
    if (!strcmp(applied("fsrate", "desktop"), "60") && dm) {
        int n = 0;
        SDL_DisplayMode **ms = SDL_GetFullscreenDisplayModes(d, &n);
        for (int i = 0; ms && i < n; i++) {
            const float f = ms[i]->refresh_rate;
            const int j = (int)(f / 60.0f + 0.5f);
            if (ms[i]->w == dm->w && ms[i]->h == dm->h && f <= dm->refresh_rate + 0.5f && j >= 2 &&
                fabsf(f - 60.0f * (float)j) <= 0.6f * (float)j && f > r) {
                r = f;
            }
        }
        SDL_free(ms);
    }
    const int j = (int)(r / 60.0f + 0.5f);
    kk = j >= 2 && j <= 8 && fabsf(r - 60.0f * (float)j) <= 0.6f * (float)j ? j : 0;
    hz = (int)(r + 0.5f);
    *k = kk;
    return hz;
}

/* Black frame insertion (#697): each frame on its first refreshes, black on
 * the last ones; as many as fit the display's refresh at 60 Hz, which the
 * help under it tells; not with the beam simulator */
static void row_bfi(List *l)
{
    int k;
    const int hz = bfi_display(&k);
    static const char *const v[] = {"0", "1", "2", "3", "4", "5", "6", "7"};
    static char nm[8][64];
    const char *names[8];
    bool avail[8];
    for (int i = 0; i < 8; i++) {
        if (i == 0) {
            snprintf(nm[i], sizeof(nm[i]), "%s", T(S_OFF));
        } else if (i == 1) {
            snprintf(nm[i], sizeof(nm[i]), "%s", T(S_BFI_ONE));
        } else {
            snprintf(nm[i], sizeof(nm[i]), T(S_BFI_MANY), i);
        }
        names[i] = nm[i];
        avail[i] = i < (k ? k : 1);
    }
    const bool beam = nc_presets_is_beam(applied("crt", "0"));
    if (beam) {
        list_next_off(LIST_OFF, S_H_BFI_BEAM);
    }
    opt_choice_avail(l, S_BFI, "bfi", v, names, 8, "0", avail, S_H_BFI);
    if (list_selected(l) && !beam) {
        /* what fits this display */
        static char help[512];
        if (k >= 3) {
            snprintf(help, sizeof(help), T(S_H_BFI_FITN), hz, k - 1, k - 1);
        } else if (k == 2) {
            snprintf(help, sizeof(help), T(S_H_BFI_FIT1), hz);
        } else if (hz > 0) {
            snprintf(help, sizeof(help), T(S_H_BFI_NA), hz);
        } else {
            snprintf(help, sizeof(help), "%s", T(S_H_BFI));
        }
        dash_help(help, HELP_NOW);
    }
}
#endif

/* The video signal (#463): the console's analog cable, alone or under any
 * CRT filter; the ones shipped that are in the shaders folder. */
static void row_signal(List *l)
{
    static const char *const sv[] = {"off", "ntsc-composite", "ntsc-svideo", "pal-composite", "rf"};
    const char *sn[] = {T(S_SIG_RGB), T(S_SIG_NTSC_COMP), T(S_SIG_NTSC_SVIDEO), T(S_SIG_PAL_COMP), T(S_SIG_RF)};
    const char *vals[5], *names[5];
    int n = 0;
    for (int i = 0; i < 5; i++) {
        char p[1200];
        if (i == 0 || nc_presets_signal_path(sv[i], p, sizeof(p))) {
            vals[n] = sv[i];
            names[n++] = sn[i];
        }
    }
    if (n > 1) {
        const bool has = sopt_before("signal", "off", true);
        opt_choice(l, S_SIGNAL, "signal", vals, names, n, "off");
        sopt_after(l, has, "signal", "off", true, vals, names, n);
    }
}

/* player 1's mouse moving a stick (#255) and how fast. The Xbox has no
 * keyboard or mouse rows (a controller's only there). */
#ifdef __ANDROID__
/* The run before's log (xbased.old.log: a game's, its app gone) and this
 * one's, in one file in the shared folder, to the app the user picks. */
static bool share_log(void)
{
    char dir[1100], to[1200];
    if (!nc_android_string("xbasedSharedDir", dir, sizeof(dir))) {
        return false;
    }
    snprintf(to, sizeof(to), "%sxbased-log.txt", dir);
    FILE *out = fopen(to, "wb");
    if (!out) {
        return false;
    }
    static const char *const k_part[2] = {"xbased.old.log", "xbased.log"};
    for (int i = 0; i < 2; i++) {
        char from[1100];
        snprintf(from, sizeof(from), "%s%s", cfg_data_dir(), k_part[i]);
        FILE *in = fopen(from, "rb");
        if (!in) {
            continue;
        }
        fprintf(out, "==== %s\n", k_part[i]);
        char buf[16384];
        for (size_t n; (n = fread(buf, 1, sizeof(buf), in)) > 0;) {
            fwrite(buf, 1, n, out);
        }
        fclose(in);
    }
    fclose(out);
    return nc_android_share(to, T(S_SHARE_LOG));
}
#endif

static void mouse_rows(List *l)
{
#if defined(XBASED_UWP) || defined(__ANDROID__)
    (void)l;
#else
    static const char *const mv[] = {"off", "right", "left"};
    const char *mn[] = {T(S_OFF), T(S_IN_RSTICK), T(S_IN_LSTICK)};
    opt_choice(l, S_MOUSE_STICK, "mouse.stick", mv, mn, 3, "off");
    opt_int(l, S_MOUSE_SENS, "mouse.sens", 10, 400, 10, 100, "%");
#endif
}

/* the light guns' sights over the game: all, those aimed with a stick or
 * keys (a real gun working as a mouse needs none), or none */
static void row_gun_sight(List *l)
{
    static const char *const sv[] = {"on", "stick", "off"};
    const char *sn[] = {T(S_ON), T(S_SIGHT_STICK), T(S_OFF)};
    opt_choice(l, S_GUN_SIGHT, "gun.sight", sv, sn, 3, "on");
}

/* How many times as fast fast forward goes (#910), under its shortcuts */
static void row_ff_speed(List *l)
{
    static const char *const sv[] = {"2", "3", "4", "6", "8", "10"};
    static const char *const sn[] = {"2x", "3x", "4x", "6x", "8x", "10x"};
    opt_choice(l, S_FF_SPEED, "ff.speed", sv, sn, 6, "4");
}

/* V-Sync: on, adaptive (#554: a frame late for its refresh shown at once,
 * torn; on while the beam simulator runs) or off. The Xbox has no row: it's
 * always on there (swapchain.c). */
static void opt_vsync(List *l)
{
#ifdef XBASED_UWP
    (void)l;
#else
    static const char *const vv[] = {"1", "2", "0"};
    const char *vn[] = {T(S_ON), T(S_VSYNC_ADAPTIVE), T(S_OFF)};
    opt_choice(l, S_VSYNC, "vsync", vv, vn, 3, "1");
#endif
}

/* What the picture looks like: the render scale, its filtering and scaling,
 * the CRT filter and video signal and the rows they turn off, black frame
 * insertion (its beam a CRT's); the Graphics tab, global or a game's (#787) */
#ifdef __ANDROID__
/* The GPU driver (gpu_driver.h): the phone's or one installed, for every
 * game or a game's own, from the game's next start; X takes the installed one
 * chosen away (the global settings), the row after installs one from its
 * .zip. Only where the GPU takes them (an Adreno, a Mali). */
static GpuDriver g_drv[24];
static int g_ndrv = -1;                 /* -1: to be listed again */
static char g_drv_gone[96], g_drv_ask[400];
static bool g_drv_removable;            /* the selected row's X takes a driver away */

static void driver_removed(Dash *d)
{
    (void)d;
    if (gpu_driver_remove(g_drv_gone)) {
        const char *v = cfg_get(&D.global, "gpu.driver");
        if (v && !strcmp(v, g_drv_gone)) {
            cfg_unset(&D.global, "gpu.driver");     /* the phone's again */
            cfg_save(&D.global);
        }
    }
    g_ndrv = -1;
}

static void SDLCALL driver_zip_chosen(void *ud, const char *const *list, int filter)
{
    (void)ud;
    (void)filter;
    if (!list || !list[0] || !list[0][0]) {
        return;
    }
    char folder[96];
    const int r = gpu_driver_install(list[0], folder, sizeof(folder));
    g_ndrv = -1;
    GpuDriver d;
    if (r == GPU_INSTALL_OK && gpu_driver_get(folder, &d)) {
        char label[200], msg[300];
        gpu_driver_label(&d, label, sizeof(label));
        snprintf(msg, sizeof(msg), T(S_GPU_DRIVER_INSTALLED), label);
        dash_toast(msg);
    } else {
        dash_toast(T(r == GPU_INSTALL_NOT_PACKAGE ? S_GPU_DRIVER_NOT_PACKAGE
                     : r == GPU_INSTALL_NEEDS_API ? S_GPU_DRIVER_NEEDS_API
                                                  : S_GPU_DRIVER_FAILED));
    }
}

/* the driver xbased's GPU device is made with, once, as it starts (one
 * for every game: no game's own) */
static void rows_gpu_driver(List *l)
{
    g_drv_removable = false;
    if (!gpu_driver_supported() || D.editing_game) {
        return;
    }
    if (g_ndrv < 0) {
        g_ndrv = gpu_driver_list(g_drv, 24);
    }
    static char labels[24][200];
    const char *vals[25], *names[25];
    vals[0] = "system";
    names[0] = T(S_GPU_DRIVER_SYSTEM);
    for (int i = 0; i < g_ndrv; i++) {
        gpu_driver_label(&g_drv[i], labels[i], sizeof(labels[i]));
        vals[i + 1] = g_drv[i].folder;
        names[i + 1] = labels[i];
    }
    opt_choice(l, S_GPU_DRIVER, "gpu.driver", vals, names, g_ndrv + 1, "system");
    if (list_selected(l)) {
        const char *v = cfg_get(&D.global, "gpu.driver");
        GpuDriver d;
        if (v && strcmp(v, "system") && gpu_driver_get(v, &d)) {
            g_drv_removable = true;
            if (D.in.x) {
                char label[200];
                gpu_driver_label(&d, label, sizeof(label));
                snprintf(g_drv_gone, sizeof(g_drv_gone), "%s", d.folder);
                snprintf(g_drv_ask, sizeof(g_drv_ask), T(S_GPU_DRIVER_REMOVE_ASK), label);
                dash_ask(g_drv_ask, driver_removed);
            }
        }
    }
    if (list_row(l, T(S_GPU_DRIVER_INSTALL), NULL, NULL)) {
        dash_browse_file(T(S_GPU_DRIVER_INSTALL), "zip", driver_zip_chosen, NULL);
    }
    if (list_selected(l)) {
        dash_help(T(S_H_GPU_DRIVER_INSTALL), HELP_NOW);
    }
}
#endif

static void rows_graphics(List *l)
{
    static const char *const sv[] = {"1", "2", "3", "4", "5", "6", "7", "8"};
    static const char *const sn[] = {"1x  (640x480)",   "2x  (1280x960)",  "3x  (1920x1440)", "4x  (2560x1920)",
                                     "5x  (3200x2400)", "6x  (3840x2880)", "7x  (4480x3360)", "8x  (5120x3840)"};
    opt_choice(l, S_RENDER_SCALE, "scale", sv, sn, 8, "1");
    /* a CRT filter that's a preset scales the picture itself from the
     * console's resolution; a video signal starts from it (#463) */
    const char *crt = applied("crt", "0"), *sig = applied("signal", "off");
    char pp[1200];
    const bool tube = !nc_presets_crt_builtin(crt) && nc_presets_crt_path(crt, pp, sizeof(pp));
    const bool signal = nc_presets_signal_path(sig, pp, sizeof(pp));
    if (tube) {
        list_next_off(LIST_OFF, S_H_BY_TUBE);
    }
    opt_bool(l, S_FXAA, "fxaa", false, false);
    static const char *anv[] = {"0", "2", "4", "8", "16"};
    const char *ann[] = {T(S_OFF), "2x", "4x", "8x", "16x"};
    opt_choice(l, S_ANISO, "aniso", anv, ann, 5, "0");
    static const char *uv[] = {"bilinear", "fsr", "nearest", "integer"};
    const char *un[] = {T(S_BILINEAR), "AMD FSR 1", T(S_NEAREST), T(S_INTEGER)};
    if (tube) {
        list_next_off(LIST_OFF, S_H_BY_TUBE);
    }
    opt_choice(l, S_UPSCALE, "upscale", uv, un, 4, "bilinear");
    /* the frame at the render scale averaged to the console's resolution
     * (times 2 or 4) before it's scaled to the screen (#427) */
    static const char *dsv[] = {"0", "1", "2", "4"};
    const char *dsn[] = {T(S_OFF), "1x", "2x", "4x"};
    if (tube || signal) {
        list_next_off(LIST_OFF, tube ? S_H_BY_TUBE : S_H_BY_SIGNAL);
    }
    opt_choice(l, S_DOWNSAMPLE, "downsample", dsv, dsn, 4, "0");
    row_crt(l);
#ifndef XBASED_UWP
    row_bfi(l);         /* (the Xbox: its compositor's vsyncs are 60 Hz whatever the TV's) */
#endif
    row_signal(l);
#ifdef __ANDROID__
    rows_gpu_driver(l);
#endif
}

#ifdef __ANDROID__
/* The screen's orientation (#915), for the menus and the games alike: held
 * sideways either way up, as the phone turns it, or always one of the two.
 * XbasedActivity's start reads it by itself; a change here is told at once. */
static void row_phone_turn(List *l)
{
    static const char *const tv[] = {"auto", "landscape", "reversed"};
    const char *tn[] = {T(S_AUTO), T(S_PHONE_LANDSCAPE), T(S_PHONE_REVERSED)};
    opt_choice(l, S_PHONE_TURN, "android.orientation", tv, tn, 3, "auto");
    static char told[16];
    const char *v = cfg_get(&D.global, "android.orientation");
    if (strcmp(told, v ? v : tv[0])) {
        snprintf(told, sizeof(told), "%s", v ? v : tv[0]);
        nc_android_bool_arg("turnScreen", told);
    }
}
#endif

/* The picture on the display: full screen or a window, full screen at the
 * panel's highest refresh a multiple of 60 Hz (win_main.c fs_mode),
 * V-Sync and the limit of the games set to Uncapped (never under 60: the
 * console's own rate), the picture's shape and framing on the screen, its
 * calibration to the screen, and the frame rate's counter; a game's over
 * the global ones (win_main.c live_read); the Display tab (#787). The Xbox:
 * always the whole screen, the TV's mode. */
static void rows_display(List *l)
{
#if !defined(XBASED_UWP) && !defined(__ANDROID__)   /* (Android: always the whole screen) */
    opt_bool(l, S_FULLSCREEN, "fullscreen", true, true);
    static const char *const fv[] = {"desktop", "60"};
    const char *fn[] = {T(S_FSRATE_DESKTOP), T(S_FSRATE_60)};
    opt_choice(l, S_FSRATE, "fsrate", fv, fn, 2, "desktop");
#endif
#ifdef __ANDROID__
    if (!D.editing_game) {
        row_phone_turn(l);
        /* the screen's mode and the clocks (XbasedActivity.displayPrefs, at
         * its start: the global settings only) */
        static const char *const rv[] = {"auto", "system"};
        const char *rn[] = {T(S_PHONE_REFRESH_AUTO), T(S_PHONE_REFRESH_SYSTEM)};
        opt_choice(l, S_PHONE_REFRESH, "android.refresh", rv, rn, 2, "auto");
        opt_bool(l, S_PHONE_SUSTAINED, "android.sustained", false, true);
    }
#endif
    opt_vsync(l);
#ifdef XBASED_UWP
    /* (the Xbox: a TV's 60 or 120 Hz) */
    static const char *const mv[] = {"refresh", "60", "120", "0"};
    const char *mn[] = {T(S_MAXFPS_REFRESH), "60 fps", "120 fps", T(S_MAXFPS_NONE)};
    opt_choice(l, S_MAXFPS, "maxfps", mv, mn, 4, "refresh");
#else
    static const char *const mv[] = {"refresh", "60", "90", "120", "144", "240", "0"};
    const char *mn[] = {T(S_MAXFPS_REFRESH), "60 fps", "90 fps", "120 fps", "144 fps", "240 fps", T(S_MAXFPS_NONE)};
    opt_choice(l, S_MAXFPS, "maxfps", mv, mn, 7, "refresh");
#endif
    static const char *av[] = {"auto", "4:3", "16:9", "stretch"};
    const char *an[] = {T(S_AUTO), "4:3", "16:9", T(S_STRETCH)};
    opt_choice(l, S_ASPECT, "aspect", av, an, 4, "auto");
    /* overscan as a TV's, in any shape: the share of the picture hidden
     * past the screen's edges (a CRT hid some 5-10%; 7% and 10% the
     * action-safe areas, EBU's and the classic), or underscan's border;
     * 1-2% for a thin edge (#756) */
    static const char *const ov[] = {"-10", "-5", "-3", "-2", "-1", "0", "1", "2", "3", "5", "7", "10", "15", "20"};
    const char *on[] = {"-10%", "-5%", "-3%", "-2%", "-1%", T(S_OFF), "1%", "2%", "3%", "5%", "7%", "10%", "15%", "20%"};
    opt_choice(l, S_OVERSCAN, "overscan", ov, on, 14, "0");
    opt_crop(l);            /* the four sides' crops, on a screen of their own */
    opt_calib(l);           /* the picture's calibration, the global or the game's own (#692) */
    /* the frame rate's counter, by levels (#690 #699; osd.c) */
    static const char *const sv[] = {"0", "1", "2", "3", "4"};
    const char *sn[] = {T(S_OFF), T(S_FPS_ONLY), T(S_FPS_TIMES), T(S_FPS_GRAPH), T(S_FPS_FULL)};
    opt_choice(l, S_SHOW_FPS, "showfps", sv, sn, 5, "0");
}

/* A game's black borders cut off, each side on its own (in console pixels,
 * of 640x480): what overscan, the same all round, doesn't fit; from 1 px,
 * and one edge alone (#756: Tomb Raider's bottom edge). One row, Off or
 * Custom (a game's: the global one's unless it has its own), the four sides
 * on their screen. */
static const char *const k_crop_key[4] = {"cropl", "cropr", "cropt", "cropb"};

void opt_crop(List *l)
{
    bool any = false, own = false;
    for (int i = 0; i < 4; i++) {
        const char *g = D.editing_game ? cfg_get(&D.game, k_crop_key[i]) : NULL;
        const char *v = g ? g : cfg_get(&D.global, k_crop_key[i]);
        own |= g != NULL;
        any |= v && atoi(v) != 0;
    }
    const char *name = T(any ? S_CROP_CUSTOM : S_OFF);
    char text[128];
    if (D.editing_game && !own) {
        snprintf(text, sizeof(text), "%s (%s)", T(S_DEFAULT_GLOBAL), name);
    } else {
        snprintf(text, sizeof(text), "%s", name);
    }
    const bool go = list_row(l, T(S_CROP), text, NULL);
    if (list_selected(l)) {
        dash_help(T(S_H_CROP), HELP_NOW);
    }
    if (go) {
        D.sel[SCR_CROP] = 0;
        D.scroll[SCR_CROP] = 0;
        dash_push(SCR_CROP);
    }
}

void scr_crop(void)
{
    draw_header(T(S_CROP), D.editing_game && D.cur ? D.cur->g.title : NULL);
    const float ly = 190;
    List l;
    list_begin(&l, 74, ly, ui_w() - 148, dash_list_h(ly, 58), 58);
    l.focused = !D.ask;
    static const char *const crv[] = {"0", "1", "2", "3", "4", "6", "8", "12", "16", "24", "32", "48"};
    const char *crn[] = {T(S_OFF), "1 px", "2 px", "3 px", "4 px", "6 px", "8 px", "12 px", "16 px", "24 px", "32 px", "48 px"};
    static const enum UiStr label[4] = {S_CROP_LEFT, S_CROP_RIGHT, S_CROP_TOP, S_CROP_BOTTOM};
    for (int i = 0; i < 4; i++) {
        opt_choice(&l, label[i], k_crop_key[i], crv, crn, 12, "0");
        if (list_selected(&l)) {
            dash_help(T(S_H_CROP), HELP_NOW);
        }
    }
    list_end(&l);
    dash_help_draw();
    if (D.in.back && !D.ask) {
        dash_save_cfg();
        dash_pop();
        return;
    }
    draw_hints(T(S_CHANGE), T(S_BACK), NULL, NULL);
}

/* PAL games at 60 Hz, as a PAL console with PAL-60 on runs them, or 50 Hz */
static void rows_pal(List *l)
{
    static const char *const pv[] = {"1", "0"};
    static const char *const pn[] = {"60 Hz", "50 Hz"};
    opt_choice(l, S_PAL_GAMES, "pal60", pv, pn, 2, "1");
}

/* The controllers' vibration: off, or how strong (#543); "1" is the full
 * strength the games ask for (the on of before), above it a weak rumble
 * comes through harder, up to what the motors can do. A game's over the
 * global one. */
static void row_rumble(List *l)
{
    static const char *const rv[] = {"0", "25", "50", "75", "1", "125", "150", "200", "300"};
    const char *rn[] = {T(S_OFF), "25%", "50%", "75%", "100%", "125%", "150%", "200%", "300%"};
    opt_choice(l, S_RUMBLE, "rumble", rv, rn, 9, "1");
}

/* the console's memory: 64 MiB, or a debug kit's 128 for the betas and
 * debug builds that need it (titles marked for 64 MiB keep 64: core.c) */
static void rows_ram(List *l)
{
    static const char *const rv[] = {"64", "128"};
    const char *rn[] = {T(S_RAM_64), T(S_RAM_128)};
    opt_choice(l, S_RAM_SIZE, "ram", rv, rn, 2, "64");
}

/* the console's AV cable: the video modes a title finds it can use (HD
 * ones need component) */
static void rows_avpack(List *l)
{
    static const char *pv[] = {"hdtv", "standard", "svideo", "scart"};
    static const char *pn[] = {"HDTV (component)", "Standard (composite)", "S-Video", "SCART (RGB)"};
    opt_choice(l, S_AVPACK, "avpack", pv, pn, 4, "hdtv");
}

/* The console's language: "auto" (the interface's, named) or one; a game's
 * without "auto", its first choice the global setting (opt_choice). */
static void rows_language(List *l)
{
    static const char *lv[] = {"auto", "1", "2", "3", "4", "5", "6", "7", "8", "9"};
    static const char *const names[] = {"English", "日本語", "Deutsch", "Français", "Español", "Italiano", "한국어",
                                        "中文", "Português"};
    static char auto_name[96];
    snprintf(auto_name, sizeof(auto_name), "%s · %s", T(S_AUTO), names[i18n_console_lang() - 1]);
    const char *ln[] = {auto_name, names[0], names[1], names[2], names[3], names[4], names[5], names[6], names[7],
                        names[8]};
    if (D.editing_game) {
        const char *v = cfg_get(&D.game, "lang");
        if (v && !strcmp(v, "auto")) {
            cfg_unset(&D.game, "lang");         /* an earlier build's: the global setting */
        }
        static char global[4];      /* "global (X)": the language the global setting gives now */
        snprintf(global, sizeof(global), "%d", cc_lang(&D.global));
        opt_choice(l, S_CONSOLE_LANG, "lang", lv + 1, ln + 1, 9, global);
    } else {
        opt_choice(l, S_CONSOLE_LANG, "lang", lv, ln, 10, "auto");
    }
}

static void rows_console(List *l)
{
    rows_language(l);
    opt_videoflag(l, S_WIDESCREEN, 0x10000);
}

/* ------------------------------------------------------------ settings */

/* a shoulder button's name on a dark key, as the tab bar's ends show them
 * with a gamepad (LB and RB turn the tabs, #322); its width */
static float shoulder_key_at(float x, float y, const char *name)
{
    const float w = ui_text_width(name, 17, UI_FONT_BOLD) + 22;
    ui_round(x, y, w, 30, 15, ui_alpha((UiColor){0x30, 0x34, 0x30, 0xFF}, 0.95f));
    ui_round_outline(x, y, w, 30, 15, 1, UI_GREEN_DIM);
    ui_text(x + w / 2, y + 4, name, 17, UI_FONT_BOLD, UI_WHITE, UI_ALIGN_CENTER);
    return w;
}

static float shoulder_key(float x, const char *name)
{
    return shoulder_key_at(x, 131, name);
}

static void tab_bar(const enum UiStr *tabs, int n)
{
    const float W = ui_w();
    /* the tabs as wide as their names, narrower when they'd pass the
     * screen's edge (a 4:3 interface, longer languages, LB and RB beside
     * them: #336) */
    const float sk = D.in.pad ? ui_text_width("LB", 17, UI_FONT_BOLD) + ui_text_width("RB", 17, UI_FONT_BOLD) + 68 : 0;
    float names = 0;
    for (int i = 0; i < n; i++) {
        names += ui_text_width(T(tabs[i]), 24, UI_FONT_BOLD);
    }
    const float room = W - 120 - sk, full = names + n * 44 + (n - 1) * 12;
    const float k = full > room ? room / full : 1;
    const float fs = 24 * (k > 0.7f ? k : 0.7f), pad = 44 * k, gap = 12 * k;
    float x = 60;
    if (D.in.pad) {
        x += shoulder_key(x, "LB") + 12;
    }
    for (int i = 0; i < n; i++) {
        const char *t = T(tabs[i]);
        const float w = ui_text_width(t, fs, UI_FONT_BOLD) + pad;
        const bool s = D.tab == i;
        const bool over = D.in.mx >= x && D.in.mx < x + w && D.in.my >= 124 && D.in.my < 168;
        if (over && D.in.click) {
            D.tab = i;
            D.sel[dash_top()] = 0;
        }
        ui_capsule(x, 124, w, 44, s, 1);
        ui_capsule_text(x + w / 2, 146 - fs * 0.58f, t, fs, UI_FONT_BOLD, s ? UI_WHITE : UI_GREY, UI_ALIGN_CENTER, w);
        x += w + gap;
    }
    x += 12 - gap;
    if (D.in.pad) {
        x += shoulder_key(x, "RB") + 12;
    }
    if (x < W - 200) {
        draw_button_glyph(x + 8, 132, 0, 0); /* nothing: keeps the layout simple */
    }
    if (D.in.lb) {
        D.tab = (D.tab + n - 1) % n;
        D.sel[dash_top()] = 0;
    }
    if (D.in.rb) {
        D.tab = (D.tab + 1) % n;
        D.sel[dash_top()] = 0;
    }
}

/* a game file played once, not added to the library (the dialog's, or one
 * dropped on the window): started from the UI's thread (dash_take_folder) */
static char g_play_file[1024];
static SDL_AtomicInt g_play_file_set;

void dash_play_file_later(const char *path)
{
    if (path && path[0] && !SDL_GetAtomicInt(&g_play_file_set)) {
        snprintf(g_play_file, sizeof(g_play_file), "%s", path);
        SDL_SetAtomicInt(&g_play_file_set, 1);
    }
}

static void SDLCALL play_file_cb(void *ud, const char *const *files, int filter)
{
    (void)ud;
    (void)filter;
    if (files && files[0]) {
        dash_play_file_later(files[0]);
    }
}

void dash_pick_play_file(void)
{
    dash_browse_file(T(S_PLAY_GAME_FILE), "iso;xiso;cci;chd", play_file_cb, NULL);
}

void dash_take_folder(void)
{
    if (SDL_GetAtomicInt(&g_play_file_set)) {
        static LibGame once;
        memset(&once, 0, sizeof(once));
        if (xd_read_game(g_play_file, &once.g)) {
            xd_free_game(&once.g);
            launch_game(&once, NULL);
        } else {
            xd_free_game(&once.g);
            dash_toast(T(S_NOT_A_GAME));
        }
        SDL_SetAtomicInt(&g_play_file_set, 0);
    }
}


/* the sticks' inverted axes (#324): a camera on the right stick that turns
 * the other way than the player is used to; the game's own or the global */
static void invert_rows(List *l)
{
    static const char *const iv[] = {"off", "y", "x", "xy"};
    const char *in[] = {T(S_OFF), T(S_INVERT_Y), T(S_INVERT_X), T(S_INVERT_XY)};
    opt_choice(l, S_INVERT_RSTICK, "stick.rinvert", iv, in, 4, "off");
    opt_choice(l, S_INVERT_LSTICK, "stick.linvert", iv, in, 4, "off");
}

/* A stick's setting as the screens show it: the game's own when a game's
 * are edited, else the global one (0 the left stick, 1 the right one) */
static int stick_int(int s, int what, int def)
{
    const char *v = im_stick_value(D.editing_game ? &D.game : NULL, &D.global, s, what);
    return v ? atoi(v) : def;
}

static bool stick_round(int s)
{
    const char *v = im_stick_value(D.editing_game ? &D.game : NULL, &D.global, s, IM_SK_SHAPE);
    return !v || strcmp(v, "square");
}

/* "10%" when both sticks have it, "10% / 20%" (left / right) when not */
static void stick_pair(char *out, size_t n, int l, int r)
{
    if (l == r) {
        snprintf(out, n, "%d%%", l);
    } else {
        snprintf(out, n, "%d%% / %d%%", l, r);
    }
}

/* Both sticks' setting stepped at once, each from its own value */
static void stick_step(Config *c, int what, int l, int r, int by, int lo, int hi)
{
    const int v[2] = {l + by, r + by};
    for (int s = 0; s < 2; s++) {
        cfg_set_int(c, im_stick_key(s, what), v[s] < lo ? lo : v[s] > hi ? hi : v[s]);
    }
}

/* the cache partitions emptied now, asked first */
static void clear_cache_now(Dash *d)
{
    const char *set = cfg_get(&d->global, "hdd");
    char hdd[1100];
    if (set && set[0]) {
        snprintf(hdd, sizeof(hdd), "%s", set);
    } else {
        snprintf(hdd, sizeof(hdd), "%shdd", cfg_data_dir());
    }
    struct stat st;
    const bool there = stat(hdd, &st) == 0 && S_ISDIR(st.st_mode);
    if (there) {
        nc_io_closes_wait(-1);  /* (the last game's files, the drives' among them) */
        nc_io_cache_drives_begin(hdd, true);
    }
    dash_toast(T(there ? S_CACHE_CLEARED : S_CACHE_CLEAR_FAIL));
}

/* The game cache (#308): emptied before each game (cache.clear=, off by
 * default; a game's own or the global), and emptied now; selected, what it
 * is and why one would */
static void cache_rows(List *l)
{
    opt_bool(l, S_CACHE_CLEAR, "cache.clear", false, false);
    if (list_selected(l)) {
        dash_help(T(S_CACHE_HELP), HELP_NEXT_START);
    }
    if (list_row(l, T(S_CACHE_CLEAR_NOW), NULL, NULL)) {
        dash_ask(T(S_CACHE_CLEAR_ASK), clear_cache_now);
    }
    if (list_selected(l)) {
        dash_help(T(S_CACHE_HELP), HELP_NEXT_START);
    }
}

/* the soundtracks' folder picked (dash_browse_folder) */
static void SDLCALL soundtracks_chosen(void *ud, const char *const *list, int filter)
{
    (void)ud;
    (void)filter;
    if (list && list[0] && list[0][0]) {
        cfg_set(&D.global, "soundtracks", list[0]);
        cfg_save(&D.global);
        dash_soundtracks_sync();
    }
}

void scr_settings(void)
{
    const float W = ui_w(), H = ui_h();
    draw_header(T(S_SETTINGS), NULL);
    /* the tabs from what's set most to what's set once: the console's, the
     * menu's and the shortcuts at the end (#787) */
    enum { TAB_DISPLAY, TAB_GRAPHICS, TAB_AUDIO, TAB_CONTROLS, TAB_SYSTEM, TAB_INTERFACE, TAB_HOTKEYS, TAB_N };
    static const enum UiStr tabs[TAB_N] = {S_DISPLAY, S_GRAPHICS, S_AUDIO, S_CONTROLS, S_SYSTEM, S_INTERFACE, S_HOTKEYS};
    D.editing_game = false;
#ifdef XBASED_UWP
    bool room_back = false;     /* the selected row the saves' folder, on a drive: X, the console again */
    dash_room_poll();
#endif
    dash_import_poll();     /* (a memory unit's image: the toast once it's done) */
    tab_bar(tabs, TAB_N);
    g_sopt_row = false;
    List l;
    /* the rows end above the selected one's help (dash_help) */
    list_begin(&l, 74, 190, W - 148, dash_list_h(190, 58), 58);
    (void)H;
    bool removable = false;     /* the selected row a folder or file X takes out of the library */
    bool clearable = false;     /* the selected row a shortcut X takes off (#468) */
    switch (D.tab) {
    case TAB_DISPLAY:
        rows_display(&l);
        break;
    case TAB_GRAPHICS:
        rows_graphics(&l);
#ifdef __ANDROID__
        removable = g_drv_removable;
#endif
        break;
    case TAB_AUDIO: {
        /* the console's audio setting and the speakers it plays on: stereo,
         * or 5.1 (the Xbox's Dolby Digital: the games' six channels) */
        static const char *av[] = {"stereo", "5.1"};
        const char *an[] = {T(S_STEREO), T(S_SURROUND51)};
        opt_choice(&l, S_AUDIO_OUTPUT, "audio", av, an, 2, "stereo");
        opt_int(&l, S_VOLUME, "volume", 0, 200, 5, 100, "%");
        opt_bool(&l, S_HRTF, "hrtf", true, false);
#if !defined(XBASED_UWP) && !defined(__ANDROID__)   /* (Android: a game behind another app waits) */
        opt_bool(&l, S_MUTE_BG, "mutebg", true, false);
#endif
        {
            /* the custom soundtracks (#366): a folder of the user's songs
             * made into the console's (native/app/soundtracks.c); X off */
            const char *sd = cfg_get(&D.global, "soundtracks");
            const bool on = sd && sd[0];
            if (list_row(&l, T(S_SOUNDTRACKS), on ? sd : T(S_OFF), NULL)) {
                dash_browse_folder(T(S_SOUNDTRACKS), soundtracks_chosen, NULL);
            }
            if (list_selected(&l)) {
                dash_help(T(S_H_SOUNDTRACKS), HELP_NOW);
                removable = on;
                if (on && D.in.x) {
                    cfg_set(&D.global, "soundtracks", "");
                    cfg_save(&D.global);
                    dash_soundtracks_sync();
                }
            }
        }
        break;      /* the interface's sounds: on Interface (#400: they were on both) */
    }
    case TAB_SYSTEM: {
        rows_language(&l);
        opt_videoflag(&l, S_WIDESCREEN, 0x10000);
        opt_videoflag(&l, S_P480, 0x80000);
        opt_videoflag(&l, S_P720, 0x20000);
        opt_videoflag(&l, S_I1080, 0x40000);
        rows_pal(&l);
        rows_ram(&l);
        rows_avpack(&l);
        {
            /* the disc's speed for every game (devtime=): the console
             * drive's by default, fast with a warning; a game's own setting
             * over it, and a title that needs the drive's own has that
             * anyway (native/kernel/io.c) */
            static const char *const dv[] = {"2", "0"};
            const char *dn[] = {T(S_DISC_CONSOLE), T(S_DISC_FAST)};
            opt_choice(&l, S_DISC_SPEED, "devtime", dv, dn, 2, "2");
        }
        {
            /* E:'s size (hdde=, the core's: native/kernel/io.c), the console's
             * by default; the hard disk is every game's, so no game's own (#777) */
            static const char *const ev[] = {"0", "16", "64", "256"};
            static char e16[24], e64[24], e256[24];
            snprintf(e16, sizeof(e16), T(S_GB_N), 16u);
            snprintf(e64, sizeof(e64), T(S_GB_N), 64u);
            snprintf(e256, sizeof(e256), T(S_GB_N), 256u);
            const char *en[] = {T(S_HDD_E_CONSOLE), e16, e64, e256};
            opt_choice(&l, S_HDD_E, "hdde", ev, en, 4, "0");
        }
#ifndef XBASED_UWP
#ifndef __ANDROID__
        /* the game's image read into memory before it boots (#696; the
         * Xbox: its app's 5 GB don't hold one; Android: a phone's memory is
         * the system's to share out) */
        opt_bool(&l, S_LOAD_RAM, "loadram", false, false);
#endif
        {
            /* new shaders (shaders=, native/core/options.h): the interpreters'
             * meanwhile, their draws skipped meanwhile, or waited for (the
             * Xbox: no choice, its one mode, nc_option) */
            static const char *const sv[] = {"hybrid", "async", "sync"};
            const char *sn[] = {T(S_SHADERS_HYBRID), T(S_SHADERS_ASYNC), T(S_SHADERS_SYNC)};
            opt_choice(&l, S_SHADERS_MODE, "shaders", sv, sn, 3, "hybrid");
        }
#endif
        opt_bool(&l, S_PREBUILD, "prebuild", true, false);
#ifdef XBASED_UWP
        if (!dash_over_game()) {    /* (its hard disk is open under a game) */
            room_back = dash_room_row(&l);
        }
#endif
        cache_rows(&l);
        {
            /* the boot animation before each game (#819, bootanim=, win_main.c):
             * greyed while the hard disk hasn't one, looked for once a
             * second while this page is up */
            static uint64_t next_look;
            static bool have;
            if (SDL_GetTicks() >= next_look) {
                char x[600];
                have = dash_bootanim_find(NULL, x, sizeof(x));
                next_look = SDL_GetTicks() + 1000;
            }
            if (!have) {
                list_next_off(LIST_OFF, S_BOOT_ANIM_MISSING);
            }
            opt_bool(&l, S_BOOT_ANIM, "bootanim", false, false);
        }
        {
            /* the console's own dashboard (#516): its clock, language, video
             * and audio settings, which become the app's (console_cfg.c);
             * greyed while the hard disk hasn't it */
            const bool have = dash_xbox_dashboard_installed();
#ifdef XBASED_UWP
            /* (the Xbox: only once its files are there, its hard disk being in
             * the app's own storage, out of reach but through the Device Portal) */
            if (have) {
#endif
            if (!have) {
                list_next_off(LIST_OFF, S_XBOX_DASH_MISSING);
            }
            if (list_row(&l, T(S_XBOX_DASH), have ? NULL : T(S_NOT_INSTALLED), NULL)) {
                dash_open_xbox_dashboard();
            }
            if (list_selected(&l)) {
                dash_help(T(have ? S_XBOX_DASH_SYS_HELP : S_XBOX_DASH_MISSING), HELP_NOW);
            }
#ifdef XBASED_UWP
            }
#endif
        }
#ifdef __ANDROID__
        /* the log handed to another app (a report's attachment): a phone
         * has no file manager to find it with */
        if (list_row(&l, T(S_SHARE_LOG), NULL, NULL) && !share_log()) {
            dash_toast(T(S_SHARE_LOG_FAILED));
        }
        if (list_selected(&l)) {
            dash_help(T(S_H_SHARE_LOG), HELP_NOW);
        }
#endif
        break;
    }
    case TAB_INTERFACE: {
        /* the interface's language: "auto" (the system's) or one */
        static const char *uv[L_COUNT + 1];
        static const char *un[L_COUNT + 1];
        uv[0] = "auto";
        un[0] = T(S_AUTO);
        for (int i = 0; i < L_COUNT; i++) {
            uv[i + 1] = i18n_code((enum UiLang)i);
            un[i + 1] = i18n_name((enum UiLang)i);
        }
        const char *before = cfg_get(&D.global, "ui.lang");
        char was[16];
        snprintf(was, sizeof(was), "%s", before ? before : "auto");
        opt_choice(&l, S_UI_LANG, "ui.lang", uv, un, L_COUNT + 1, "auto");
        const char *now = cfg_get(&D.global, "ui.lang");
        if (now && strcmp(now, was)) {
            i18n_set(now);
        }
        opt_bool(&l, S_COVERS_ONLINE, "covers", true, false);
        {
            static const char *const bv[] = {"1", "0", "2"};
            const char *bn[] = {T(S_BG_ANIMATED), T(S_BG_STILL), T(S_BG_DARK)};
            opt_choice(&l, S_BACKGROUND, "ui.anim", bv, bn, 3, "1");
        }
        opt_bool(&l, S_TRANSITIONS, "ui.fx", true, false);
        opt_bool(&l, S_UI_43, "ui.43", false, false);   /* menus in a centered 4:3 area (ui_set_frame43) */
        opt_bool(&l, S_UI_SOUNDS, "ui.sounds", true, false);
#ifndef XBASED_UWP
        {
            /* the game menu's last option: back to the dashboard, xbased
             * closed (a launcher like LaunchBox started the game, #502; the
             * Xbox has none), or the two (#587) */
            static const char *const qv[] = {"dash", "exit", "both"};
            const char *qn[] = {T(S_QUIT_TO_DASH), T(S_QUIT_CLOSE), T(S_QUIT_BOTH)};
            opt_choice(&l, S_QUIT_MODE, "ui.quit", qv, qn, 3, "dash");
        }
#endif
        /* a question before xbased closes, the dashboard's Exit and the game
         * menu's alike (#587) */
        opt_bool(&l, S_QUIT_CONFIRM, "ui.quitask", true, false);
        opt_bool(&l, S_CHECK_UPDATES, "update.check", true, false);
        opt_bool(&l, S_SHOW_HIDDEN, "ui.showhidden", false, false);
        opt_bool(&l, S_CLOCK_12H, "ui.clock12", false, false);
        opt_bool(&l, S_FAV_FIRST, "ui.favfirst", true, false);
        opt_bool(&l, S_LAST_FIRST, "ui.lastfirst", true, false);
        if (dash_find_has_arcade()) {
            opt_bool(&l, S_ARCADE_LAST, "ui.arcadelast", true, false);
        }
        const char *dirs[16];
        const int nd = cfg_all(&D.global, "gamedir", dirs, 16);
        for (int i = 0; i < nd; i++) {
            char label[64];
            snprintf(label, sizeof(label), "%s %d", T(S_GAME_FOLDERS), i + 1);
            const bool chosen = list_row(&l, label, dirs[i], NULL);
            if (list_selected(&l)) {
                dash_help(T(S_H_FOLDER), HELP_NOW);
                removable = true;
            }
            if (chosen || (list_selected(&l) && D.in.x)) {
                /* out of the library, once asked (a press on it alone used to take it out) */
                snprintf(g_unlist, sizeof(g_unlist), "%s", dirs[i]);
                snprintf(g_unlist_q, sizeof(g_unlist_q), T(S_REMOVE_FOLDER_Q), dirs[i]);
                g_unlist_file = false;
                dash_ask(g_unlist_q, unlist_yes);
                break;
            }
        }
        if (list_row(&l, T(S_ADD_GAMES), "+", NULL)) {
            dash_browse_games();
        }
        if (list_selected(&l)) {
            dash_help(T(S_H_ADD_GAMES), HELP_NOW);
        }
        const char *files[32];
        const int nf = cfg_all(&D.global, "gamefile", files, 32);
        for (int i = 0; i < nf; i++) {
            char label[64];
            snprintf(label, sizeof(label), "%s %d", T(S_GAME_FILE), i + 1);
            const bool chosen = list_row(&l, label, files[i], NULL);
            if (list_selected(&l)) {
                dash_help(T(S_H_GAME_FILE), HELP_NOW);
                removable = true;
            }
            if (chosen || (list_selected(&l) && D.in.x)) {
                snprintf(g_unlist, sizeof(g_unlist), "%s", files[i]);
                snprintf(g_unlist_q, sizeof(g_unlist_q), T(S_REMOVE_FILE_Q), files[i]);
                g_unlist_file = true;
                dash_ask(g_unlist_q, unlist_yes);
                break;
            }
        }
        if (list_row(&l, T(S_PLAY_GAME_FILE), ">", NULL)) {
            dash_pick_play_file();
        }
        if (list_selected(&l)) {
            dash_help(T(S_H_PLAY_FILE), HELP_NOW);
        }
        break;
    }
    case TAB_CONTROLS:
        for (int p = 0; p < 4; p++) {
            char label[48], val[128];
            snprintf(label, sizeof(label), "%s %d", T(S_PLAYER), p + 1);
            im_device_name(&D.global, p, val, sizeof(val));
            {
                /* what the console sees there, when it isn't what the device is (#556) */
                const int dev = im_device(&D.global, p), set = im_kind_set(&D.global, p);
                const bool wheel = dash_player_wheel(p, dev) >= 0 || dev > IM_DEV_WHEEL;
                if (set != IM_KIND_AUTO && set != im_kind_of(IM_KIND_AUTO, IM_KIND_AUTO, p, wheel, dash_seen_title())) {
                    snprintf(val + strlen(val), sizeof(val) - strlen(val), "  ·  %s: %s", T(S_SEES),
                             im_kind_name(set));
                }
            }
            int delta = 0;
            if (list_row(&l, label, val, &delta)) {
                D.player = p;
                dash_push(SCR_PADMAP);
            }
            if (list_selected(&l)) {
                dash_help(T(S_H_PLAYER), HELP_ON_RESUME);
            }
            if (delta) {
                im_cycle_device(&D.global, p, delta);
            }
        }
        {
            /* the dead zone of both sticks at once; each one's on the
             * sticks' screen (#404) */
            const int dl = stick_int(0, IM_SK_DEADZONE, 5), dr = stick_int(1, IM_SK_DEADZONE, 5);
            char val[64];
            stick_pair(val, sizeof(val), dl, dr);
            int delta = 0;
            list_row(&l, T(S_DEADZONE), val, &delta);
            if (list_selected(&l)) {
                dash_help(T(S_H_DEADZONE), HELP_ON_RESUME);
            }
            if (delta) {
                stick_step(&D.global, IM_SK_DEADZONE, dl, dr, delta * 5, 0, 50);
            }
        }
        {
            /* the sticks' range and shape, set on their own screen while
             * they're watched; left and right step both ranges here too */
            const int rl = stick_int(0, IM_SK_RANGE, 100), rr = stick_int(1, IM_SK_RANGE, 100);
            const bool ol = stick_round(0), orr = stick_round(1);
            char ranges[64], val[160];
            stick_pair(ranges, sizeof(ranges), rl, rr);
            if (ol == orr) {
                snprintf(val, sizeof(val), "%s  ·  %s", ranges, T(ol ? S_SHAPE_ROUND : S_SHAPE_SQUARE));
            } else {
                snprintf(val, sizeof(val), "%s  ·  %s / %s", ranges, T(ol ? S_SHAPE_ROUND : S_SHAPE_SQUARE),
                         T(orr ? S_SHAPE_ROUND : S_SHAPE_SQUARE));
            }
            int delta = 0;
            if (list_row(&l, T(S_STICK_RANGE), val, &delta)) {
                dash_push(SCR_STICKS);
            }
            if (list_selected(&l)) {
                dash_help(T(S_H_STICK_RANGE), HELP_ON_RESUME);
            }
            if (delta) {
                stick_step(&D.global, IM_SK_RANGE, rl, rr, delta * 5, 50, 150);
            }
        }
        invert_rows(&l);
        {
            /* the triggers' dead zone and full press, set on their own screen */
            char val[64];
            snprintf(val, sizeof(val), "%d%%  ·  %d%%", cfg_int(&D.global, "trigger.deadzone", 10),
                     cfg_int(&D.global, "trigger.full", 100));
            if (list_row(&l, T(S_TRIGGERS), val, NULL)) {
                dash_push(SCR_TRIGGERS);
            }
            if (list_selected(&l)) {
                dash_help(T(S_H_TRIGGERS), HELP_ON_RESUME);
            }
        }
        opt_int(&l, S_PRESS_AMOUNT, "press.amount", 10, 90, 5, 50, "%");   /* the pressure modifier's (#420) */
        row_rumble(&l);
        opt_bool(&l, S_PAUSE_DC, "pad.dcpause", true, false);  /* the game's menu as a player's pad goes (win_main.c) */
#if !defined(XBASED_UWP) && !defined(__ANDROID__)
        opt_bool(&l, S_PAD_BG, "pad.bgignore", false, false);  /* another program's while the game is behind it (#592) */
#endif
#ifdef __ANDROID__
        if (!D.editing_game) {
            /* the controller over the game (touch.h): its layout from the in-game
             * menu; the global settings only (win_main.c touch_reload) */
            static const char *const tv[] = {"auto", "game", "menus", "off"};
            const char *tn[] = {T(S_TOUCH_ALL), T(S_TOUCH_GAME), T(S_TOUCH_MENUS), T(S_OFF)};
            opt_choice(&l, S_TOUCH_PAD, "touch", tv, tn, 4, "auto");
            opt_int(&l, S_TOUCH_OPACITY, "touch.opacity", 10, 100, 10, 60, "%");
            /* the sticks' clicks: L3 and R3 on the screen, the editor's to
             * move, or the stick tapped twice (#854) */
            static const char *const cv[] = {"buttons", "tap"};
            const char *cn[] = {T(S_TOUCH_STICKS_BTN), T(S_TOUCH_STICKS_TAP)};
            opt_choice(&l, S_TOUCH_STICKS, "touch.sticks", cv, cn, 2, "buttons");
            /* the device's own vibrator with player 1's rumble: while the
             * touch controller plays, or always (a controller clipped to
             * the phone with no motors of its own, #836) */
            static const char *const vv[] = {"0", "1", "always"};
            const char *vn[] = {T(S_OFF), T(S_VIB_TOUCH), T(S_VIB_ALWAYS)};
            opt_choice(&l, S_TOUCH_VIBRATE, "touch.vibrate", vv, vn, 3, "1");
        }
#endif
        {
            /* the face buttons as the controller prints them: a Nintendo
             * layout's A on the right (#337) */
            static const char *const fv[] = {"xbox", "nintendo"};
            const char *fn[] = {T(S_FACE_XBOX), T(S_FACE_NINTENDO)};
            opt_choice(&l, S_FACE_LAYOUT, "pad.face", fv, fn, 2, "xbox");
        }
        {
            mouse_rows(&l);
            row_gun_sight(&l);
            /* the Communicator in player 1's controller (#254: voice=, the core's) */
            opt_bool(&l, S_COMMUNICATOR, "voice", false, false);
            /* a memory unit in it (#533: mu=, the core's), its image in and
             * out while no game has it */
            opt_bool(&l, S_MEMORY_UNIT, "mu", false, false);
            if (D.stack[0] != SCR_INGAME) {
                dash_mu_rows(&l);
            }
        }
        break;
    case TAB_HOTKEYS:
        /* the keyboard's (a key, Ctrl/Alt/Shift with it if held), then the
         * controller's: Guide with a button, the touchpad or Share, buttons
         * the Xbox controller hasn't (no game means them), or Back with a
         * button for controllers without Guide. The Xbox: the keyboard's
         * only while one is plugged in. */
        for (int h = 0; h < IM_HOTKEYS && im_keyboard(); h++) {     /* (the Xbox: while one is plugged in) */
            char val[64];
            im_hotkey_name(&D.global, h, val, sizeof(val));
            if (list_row(&l, T(im_hotkey_label(h)), val, NULL)) {
                D.remap_target = 1000 + h;
                D.remap_since = ui_time();
                dash_push(SCR_REMAP);
            }
            if (list_selected(&l)) {
                dash_help(T(S_H_HOTKEY), HELP_ON_RESUME);
                /* X (Delete) takes its key off: none (#468) */
                clearable = h != IM_HK_MENU;
                if (D.in.x && im_clear_hotkey(&D.global, h)) {
                    dash_save_cfg();
                }
            }
            if (h == IM_HK_TURBO_TOGGLE) {
                row_ff_speed(&l);
            }
        }
        for (int h = 0; h < IM_HOTKEYS; h++) {
#ifdef XBASED_UWP
            if (h == IM_HK_FULL || h == IM_HK_SHOT) {
                continue;   /* (the Xbox: always the whole screen; its own
                             * captures, on the controller's Share button) */
            }
#elif defined(__ANDROID__)
            if (h == IM_HK_FULL) {
                continue;   /* (always the whole screen) */
            }
#endif
            char key[24], label[96], shown[64];
            im_hkpad_key(h, key, sizeof(key));
#ifdef XBASED_UWP
            snprintf(label, sizeof(label), "%s", T(im_hotkey_label(h)));
#else
            snprintf(label, sizeof(label), "%s  (%s)", T(im_hotkey_label(h)), T(S_HK_PAD));
#endif
            const char *v = cfg_get(&D.global, key);
            if (!v) {
                v = im_hkpad_default(h);
            }
            const int n = im_hkpad_count();
            int cur = 0;
            for (int i = 0; i < n; i++) {
                if (!SDL_strcasecmp(v, im_hkpad_value(i))) {
                    cur = i;
                }
            }
            im_hkpad_label_of(v, shown, sizeof(shown));    /* (a button by its number too) */
            int delta = 0;
            if (list_row(&l, label, shown, &delta)) {
                /* A: the button pressed for it (#813) */
                D.remap_target = 2000 + h;
                D.remap_since = ui_time();
                dash_push(SCR_REMAP);
            }
            if (list_selected(&l)) {
                dash_help(T(S_H_HOTKEY_PAD), HELP_ON_RESUME);
                clearable = SDL_strcasecmp(v, "none") != 0;     /* (a button by its number too) */
                if (D.in.x) {
                    cfg_set(&D.global, key, "none");    /* (#468) */
                }
            }
            if (delta) {
                cfg_set(&D.global, key, im_hkpad_value((cur + (delta > 0 ? 1 : n - 1)) % n));
            }
            if (h == IM_HK_TURBO_TOGGLE && !im_keyboard()) {
                row_ff_speed(&l);       /* (the Xbox without a keyboard: here) */
            }
        }
        break;
    }
    list_end(&l);
    dash_help_draw();   /* the selected row's, under the list */
    if (D.in.back) {
        dash_save_cfg();
        dash_pop();
    }
    /* X takes the selected folder or file out: said only on them (#336) */
#ifdef XBASED_UWP
    const char *const x_hint = room_back ? T(S_ROOM_CONSOLE) : removable ? T(S_REMOVE) : clearable ? T(S_CLEAR) : NULL;
#else
    const char *const x_hint = removable ? T(S_REMOVE) : clearable ? T(S_CLEAR) : NULL;
#endif
    draw_hints(T(g_sopt_row ? S_SO_OPTIONS : S_CHANGE), T(S_BACK), x_hint,
               NULL);
}

/* ------------------------------------------------------------ a game's */

/* what the game's Mods and cheats page sets: its mods and cheats, the
 * cheat files' codes on, online mode and the frame rate's choice; a reset
 * of the game's settings keeps them (the .etm codes, online mode and the
 * frame rate went with the rest before #787) */
static bool mods_page_key(const char *k)
{
    static const char *const keys[] = {"mod", "cheat", "xcheat", "online", "uncap", "fpscap"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (!strcmp(k, keys[i])) {
            return true;
        }
    }
    return false;
}

static void reset_game(Dash *d)
{
    /* everything but its Mods and cheats page's */
    char kept[64][464], keys[64][48];
    int nk = 0;
    for (int i = 0; i < d->game.n && nk < 64; i++) {
        if (mods_page_key(d->game.key[i])) {
            snprintf(keys[nk], sizeof(keys[nk]), "%s", d->game.key[i]);
            snprintf(kept[nk], sizeof(kept[nk]), "%s", d->game.val[i]);
            nk++;
        }
    }
    char path[1024];
    snprintf(path, sizeof(path), "%s", d->game.path);
    memset(&d->game, 0, sizeof(d->game));
    snprintf(d->game.path, sizeof(d->game.path), "%s", path);
    for (int i = 0; i < nk; i++) {
        cfg_add(&d->game, keys[i], kept[i]);
    }
    dash_save_cfg();
}

/* a game's console rows: language, the video modes, PAL, memory, the AV
 * cable and the disc's speed */
static void rows_game_console(List *l)
{
    rows_language(l);
    opt_videoflag(l, S_WIDESCREEN, 0x10000);
    opt_videoflag(l, S_P480, 0x80000);
    opt_videoflag(l, S_P720, 0x20000);
    opt_videoflag(l, S_I1080, 0x40000);
    rows_pal(l);
    rows_ram(l);
    rows_avpack(l);
    if (dash_disc_is(D.cur) || dash_real_drive()) {
        /* the disc in a drive, played from it (#606): the drive's speed */
        list_next_off(LIST_OFF, S_H_REAL_DRIVE);
        list_row(l, T(S_DISC_SPEED), T(S_REAL_DRIVE), NULL);
    } else if (!nc_io_title_device_mode(D.cur->g.title_id, lib_disc_name(D.cur))) {
        /* the disc's speed (devtime=): the console drive's, or as fast
         * as the PC reads; a title that needs the drive's own always has
         * it, and no choice (native/kernel/io.c) */
        static const char *const dv[] = {"2", "0"};
        const char *dn[] = {T(S_DISC_CONSOLE), T(S_DISC_FAST)};
        if (nc_io_title_disc_fast(D.cur->g.title_id)) {
            opt_next_game_default("0");     /* fast unless set here (#517) */
        }
        opt_choice(l, S_DISC_SPEED, "devtime", dv, dn, 2, "2");
    }
#if !defined(XBASED_UWP) && !defined(__ANDROID__)   /* (Android: a phone's memory is the system's to share out) */
    if (!dash_disc_is(D.cur) && !dash_real_drive()) {
        opt_bool(l, S_LOAD_RAM, "loadram", false, false);     /* (#696) */
    }
#endif
}

/* A game's controls (#404), the global Controls tab's for this game: each
 * player's device and what the console sees, its buttons on their screen
 * (a change there the game's own, the rest the global ones), the sticks,
 * the triggers and the rest, its own or the global ones */
static void rows_game_controls(List *l)
{
    for (int p = 0; p < 4; p++) {
        char label[48], val[192];
        snprintf(label, sizeof(label), "%s %d", T(S_PLAYER), p + 1);
        dash_device_text(p, val, sizeof(val));
        {
            /* what the console sees there (the game's choice, what it
             * needs, the global one's), when it isn't what the device is */
            const int dev = im_device_for(&D.global, &D.game, p);
            const bool wheel = dash_player_wheel(p, dev) >= 0 || dev > IM_DEV_WHEEL;
            const int set = im_kind_of(im_kind_set(&D.game, p), im_kind_set(&D.global, p), p, wheel, dash_seen_title());
            if (set != im_kind_of(IM_KIND_AUTO, IM_KIND_AUTO, p, wheel, dash_seen_title())) {
                snprintf(val + strlen(val), sizeof(val) - strlen(val), "  ·  %s: %s", T(S_SEES), im_kind_name(set));
            }
        }
        int delta = 0;
        if (list_row(l, label, val, &delta)) {
            D.player = p;
            D.sel[SCR_PADMAP] = 0;
            dash_push(SCR_PADMAP);
        }
        if (list_selected(l)) {
            dash_help(T(S_H_GAME_PLAYER), HELP_ON_RESUME);
        }
        if (delta) {
            im_cycle_game_device(&D.game, p, delta);
            dash_save_cfg();
        }
    }
    {
        /* the sticks (dead zone, anti dead zone, range, shape) and the
         * triggers, on the screens the global ones are set on */
        char val[160], dz[48], adz[48], both[112];
        bool own = false;
        for (int s = 0; s < 2; s++) {
            for (int w = 0; w < IM_SK_COUNT; w++) {
                own |= cfg_get(&D.game, im_stick_key(s, w)) != NULL;
            }
        }
        stick_pair(dz, sizeof(dz), stick_int(0, IM_SK_DEADZONE, 5), stick_int(1, IM_SK_DEADZONE, 5));
        stick_pair(adz, sizeof(adz), stick_int(0, IM_SK_ANTIDZ, 0), stick_int(1, IM_SK_ANTIDZ, 0));
        snprintf(both, sizeof(both), "%s  ·  %s", dz, adz);
        if (own) {
            snprintf(val, sizeof(val), "%s", both);
        } else {
            snprintf(val, sizeof(val), "%s (%s)", T(S_DEFAULT_GLOBAL), both);
        }
        if (list_row(l, T(S_STICK_ZONES), val, NULL)) {
            dash_push(SCR_STICKS);
        }
    }
    invert_rows(l);
    {
        const Config *tc = cfg_get(&D.game, "trigger.deadzone") ? &D.game : &D.global;
        const Config *fc = cfg_get(&D.game, "trigger.full") ? &D.game : &D.global;
        const bool town = cfg_get(&D.game, "trigger.deadzone") || cfg_get(&D.game, "trigger.full");
        char val[160];
        if (town) {
            snprintf(val, sizeof(val), "%d%%  ·  %d%%", cfg_int(tc, "trigger.deadzone", 10),
                     cfg_int(fc, "trigger.full", 100));
        } else {
            snprintf(val, sizeof(val), "%s (%d%%  ·  %d%%)", T(S_DEFAULT_GLOBAL), cfg_int(tc, "trigger.deadzone", 10),
                     cfg_int(fc, "trigger.full", 100));
        }
        if (list_row(l, T(S_TRIGGERS), val, NULL)) {
            dash_push(SCR_TRIGGERS);
        }
        if (list_selected(l)) {
            dash_help(T(S_H_TRIGGERS), HELP_ON_RESUME);
        }
    }
    opt_int(l, S_PRESS_AMOUNT, "press.amount", 10, 90, 5, 50, "%");    /* the pressure modifier's (#420) */
    row_rumble(l);
    mouse_rows(l);
    row_gun_sight(l);
    /* the Communicator in player 1's controller (#254: voice=, the core's) */
    opt_bool(l, S_COMMUNICATOR, "voice", false, false);
    opt_bool(l, S_MEMORY_UNIT, "mu", false, false);     /* (#533) */
}

void scr_game_settings(void)
{
    const float W = ui_w(), H = ui_h();
    draw_header(T(S_GAME_SETTINGS), D.cur->g.title);
    D.editing_game = true;
    /* the global settings' tabs in their order, LB and RB turning them
     * (#463, #787), its controls among them as the global ones (#404) */
    enum { GT_DISPLAY, GT_GRAPHICS, GT_AUDIO, GT_CONTROLS, GT_SYSTEM, GT_N };
    static const enum UiStr tabs[GT_N] = {S_DISPLAY, S_GRAPHICS, S_AUDIO, S_CONTROLS, S_SYSTEM};
    if (D.tab < 0 || D.tab >= GT_N) {
        D.tab = 0;
    }
    tab_bar(tabs, GT_N);
    g_sopt_row = false;
    List l;
    list_begin(&l, 74, 190, W - 148, dash_list_h(190, 58), 58);    /* above the help (dash_help) */
    (void)H;
    switch (D.tab) {
    case GT_DISPLAY:
        rows_display(&l);
        break;
    case GT_GRAPHICS:
        rows_graphics(&l);
        break;
    case GT_AUDIO: {
        /* the sound: a game mixed louder or quieter than the others has its
         * own volume (#336) */
        static const char *av[] = {"stereo", "5.1"};
        const char *an[] = {T(S_STEREO), T(S_SURROUND51)};
        opt_choice(&l, S_AUDIO_OUTPUT, "audio", av, an, 2, "stereo");
        opt_int(&l, S_VOLUME, "volume", 0, 200, 5, 100, "%");
        opt_bool(&l, S_HRTF, "hrtf", true, false);
#if !defined(XBASED_UWP) && !defined(__ANDROID__)
        opt_bool(&l, S_MUTE_BG, "mutebg", true, false);
#endif
        break;
    }
    case GT_CONTROLS:
        rows_game_controls(&l);
        break;
    case GT_SYSTEM:
    default:
        /* a Chihiro has none of the console's rows: its memory 128 MiB, its
         * disc read into the board's memory before it starts. Its region is
         * the board's, which no game's test menu sets (#750: Japan before,
         * the language of most of them then Japanese). */
        if (!xd_is_arcade(&D.cur->g)) {
            rows_game_console(&l);
        } else {
            static const char *const rv[] = {"jp", "us", "export"};
            const char *rn[] = {T(S_ARC_JAPAN), T(S_ARC_USA), T(S_ARC_EXPORT)};
            opt_choice(&l, S_ARC_REGION, "arcregion", rv, rn, 3, "jp");
            if (list_selected(&l)) {
                dash_help(T(S_H_ARC_REGION), HELP_NOW);
            }
        }
#ifndef XBASED_UWP
        {
            static const char *const sv[] = {"hybrid", "async", "sync"};
            const char *sn[] = {T(S_SHADERS_HYBRID), T(S_SHADERS_ASYNC), T(S_SHADERS_SYNC)};
            opt_choice(&l, S_SHADERS_MODE, "shaders", sv, sn, 3, "hybrid");
        }
#endif
        opt_bool(&l, S_PREBUILD, "prebuild", true, false);
        /* the game's caches at the end */
        cache_rows(&l);
        break;
    }
    list_end(&l);
    dash_help_draw();   /* the selected row's, under the list */
    /* Y the game's own settings back to the global ones, asked first, from
     * any tab, which stays where it is (#787); said only while the game has
     * some besides its Mods and cheats page's (and the shaders' reset mark,
     * no setting: dash.c game_cfg_set) */
    bool own = false;
    for (int i = 0; i < D.game.n && !own; i++) {
        own = !mods_page_key(D.game.key[i]) && strcmp(D.game.key[i], "shaders.reset");
    }
    if (own && D.in.y) {
        dash_ask(T(S_RESET_GAME_Q), reset_game);
    }
    if (D.in.back) {
        dash_pop();
    }
    draw_hints(T(g_sopt_row ? S_SO_OPTIONS : S_CHANGE), T(S_BACK), NULL, own ? T(S_RESET_GAME) : NULL);
    (void)rows_console;
}

/* ------------------------------------------------------------ mods and cheats */

typedef struct {
    char id[160], name[160], desc[512];
    bool cheat;
} ModItem;

static ModItem g_mods[96];
static int g_nmods;
static char g_mods_key[24];

/* The Xbox scene's cheat files for the title (cheats/<TITLE ID>/<name>.etm,
 * .xbtf: core/xcheat.h), an entry an option, kept in the game's settings
 * as xcheat=cheats/<TITLE ID>/<file>|<its options' states, 1 on>. */
typedef struct {
    char file[160];                 /* cheats/<TITLE ID>/<file> */
    char from[88];                  /* the file's own title */
    char label[88];
    char shown[160];                /* the label as the screen says it (cheat_text) */
    int shown_lang;                 /* in that language, -1 not yet */
    int idx, nopts;
    int rank;                       /* 2 its trainer checks this disc's build, 1 it checks none,
                                     * 0 made for another build */
    bool dup;                       /* another trainer's option of the same name comes first */
    bool left;                      /* a trainer left out (rank): listed only while on */
} XOpt;

static XOpt g_xopts[256];
static int g_nxopts, g_nxvis;       /* the options, the first g_nxvis the disc's */

static void xcheats_scan(const char *root, const FitXbe *xbe)
{
    char dir[1400];
    snprintf(dir, sizeof(dir), "%scheats/%08X", root, D.cur->g.title_id);
    int n = 0;
    char **names = SDL_GlobDirectory(dir, NULL, 0, &n);
    for (int i = 0; names && i < n; i++) {
        char rel[160], full[1600];
        snprintf(rel, sizeof(rel), "cheats/%08X/%s", D.cur->g.title_id, names[i]);
        bool dup = false;
        for (int k = 0; k < g_nxopts; k++) {
            dup |= !SDL_strcasecmp(g_xopts[k].file, rel);
        }
        snprintf(full, sizeof(full), "%s/%s", dir, names[i]);
        NcXCheat x;
        if (dup || !nc_xcheat_load(full, &x)) {
            continue;
        }
        /* one made for another build (another region, another release:
         * most name theirs) would patch nothing here: left out (rank 0) */
        uint32_t builds[32];
        bool checks = false;
        const int nb = fit_cheat_builds(x.data, x.size, builds, 32, &checks);
        const bool other_build = xbe && !fit_cheat_for_build(x.data, x.size, xbe->time);
        if (nc_xcheat_for_title(&x, D.cur->g.title_id)) {
            for (int o = 0; o < x.nopts && g_nxopts < 256; o++) {
                XOpt *e = &g_xopts[g_nxopts++];
                snprintf(e->file, sizeof(e->file), "%s", rel);
                snprintf(e->from, sizeof(e->from), "%s", x.name);
                snprintf(e->label, sizeof(e->label), "%s", x.labels[o]);
                e->shown_lang = -1;
                e->idx = o;
                e->nopts = x.nopts;
                e->rank = other_build ? 0 : xbe && nb > 0 ? 2 : 1;
                e->dup = false;
                e->left = false;
            }
        }
        nc_xcheat_free(&x);
    }
    SDL_free(names);
}

static void xcheats_load(void)
{
    g_nxopts = 0;
    /* the disc's executable: its build, for the cheats that check theirs */
    FitXbe xbe;
    const int fd = open(D.cur->g.path, O_RDONLY | O_BINARY);
    const bool have = fd >= 0 && fit_read_xbe(fd, &xbe);
    if (fd >= 0) {
        close(fd);
    }
    xcheats_scan(cfg_data_dir(), have ? &xbe : NULL);     /* the user's first */
    if (strcmp(cfg_data_dir(), cfg_exe_dir())) {
        xcheats_scan(cfg_exe_dir(), have ? &xbe : NULL);
    }
    /* the trainers that check this disc's build, when there are any: the
     * others (that check nothing) may be another release's. The ones left
     * out come after, listed only while an option of theirs is on: the
     * game's settings kept it (on another build's page of the same title
     * and version, another disc of the set, an older version that listed
     * it) and the game got it, with no row to turn it off (#134). */
    int best = 1;
    for (int i = 0; i < g_nxopts; i++) {
        best = g_xopts[i].rank > best ? g_xopts[i].rank : best;
    }
    static XOpt left[256];
    int k = 0, nl = 0;
    for (int i = 0; i < g_nxopts; i++) {
        if (g_xopts[i].rank == best) {
            g_xopts[k++] = g_xopts[i];
        } else {
            left[nl] = g_xopts[i];
            left[nl++].left = true;
        }
    }
    g_nxvis = k;
    memcpy(g_xopts + k, left, sizeof(XOpt) * (size_t)nl);
    /* the trainer with the most options first (then a trainer's revision,
     * "rev"), its options in their order, then the others' */
    for (int i = 1; i < g_nxvis; i++) {
        for (int j = i; j > 0; j--) {
            const XOpt *a = &g_xopts[j - 1], *b = &g_xopts[j];
            if (!strcmp(a->file, b->file)) {
                break;
            }
            const int sa = a->nopts * 4 + (SDL_strcasestr(a->from, "rev") ? 1 : 0);
            const int sb = b->nopts * 4 + (SDL_strcasestr(b->from, "rev") ? 1 : 0);
            if (sb <= sa) {
                break;
            }
            const XOpt t = g_xopts[j - 1];
            g_xopts[j - 1] = g_xopts[j];
            g_xopts[j] = t;
        }
    }
    /* an option another trainer already gives (the same name): one row */
    for (int i = 0; i < g_nxvis; i++) {
        char a[160], b[160];
        cheat_text(g_xopts[i].label, L_EN, a, sizeof(a));
        for (int j = 0; j < i && !g_xopts[i].dup; j++) {
            cheat_text(g_xopts[j].label, L_EN, b, sizeof(b));
            g_xopts[i].dup = !SDL_strcasecmp(a, b) && strcmp(g_xopts[i].file, g_xopts[j].file);
        }
    }
}

/* the game's states for a cheat file ("" if none) */
static const char *xcheat_states(const char *file)
{
    const char *v[64];
    const int n = cfg_all(&D.game, "xcheat", v, 64);
    const size_t fl = strlen(file);
    for (int i = 0; i < n; i++) {
        if (!strncmp(v[i], file, fl) && v[i][fl] == '|') {
            return v[i] + fl + 1;
        }
    }
    return "";
}

static void xcheat_toggle(const XOpt *e)
{
    char states[NC_XCHEAT_MAX_OPTS + 1], old[NC_XCHEAT_MAX_OPTS + 1];
    snprintf(old, sizeof(old), "%s", xcheat_states(e->file));
    bool any = false;
    for (int i = 0; i < e->nopts; i++) {
        char c = i < (int)strlen(old) && old[i] == '1' ? '1' : '0';
        if (i == e->idx) {
            c = c == '1' ? '0' : '1';
        }
        states[i] = c;
        any |= c == '1';
    }
    states[e->nopts] = 0;
    if (old[0]) {
        char was[300];
        snprintf(was, sizeof(was), "%s|%s", e->file, old);
        cfg_remove_value(&D.game, "xcheat", was);
    }
    if (any) {
        char now[300];
        snprintf(now, sizeof(now), "%s|%s", e->file, states);
        cfg_add(&D.game, "xcheat", now);
    }
}

/* A .jmp patch (Jay's Magic Patcher's, #391) listed when it is for the
 * disc's executable (its game, its build's CRC-32, every record's bytes
 * there: mod_jmp.h); its name the file's, its notes said with it */
static void jmp_item(int disc_fd, const char *path, const char *id)
{
    JmpInfo info;
    char why[200] = "";
    if (!nc_win_mods_jmp_fits(disc_fd, path, &info, why, sizeof(why))) {
        nc_log("xbased-app", "mods: %s: not for this executable (%s)", path, why);
        return;
    }
    ModItem *m = &g_mods[g_nmods++];
    memset(m, 0, sizeof(*m));
    snprintf(m->id, sizeof(m->id), "%s", id);
    snprintf(m->name, sizeof(m->name), "%s", id);
    if (info.notes[0]) {
        snprintf(m->desc, sizeof(m->desc), "%s %s", T(S_JMP_PATCH), info.notes);
    } else {
        snprintf(m->desc, sizeof(m->desc), "%s", T(S_JMP_PATCH));
    }
}

static void mods_load(void)
{
    if (!strcmp(g_mods_key, D.cur->g.key)) {
        return;
    }
    snprintf(g_mods_key, sizeof(g_mods_key), "%s", D.cur->g.key);
    g_nmods = 0;
    /* as the run finds them (win_mods.c): the shipped mods, then the user's
     * (the data folder's mods/); a release's folder, then the title's */
    char dirs[4][1200];
    snprintf(dirs[0], sizeof(dirs[0]), "%smods/%s", cfg_exe_dir(), D.cur->g.key);
    snprintf(dirs[1], sizeof(dirs[1]), "%smods/%.8s", cfg_exe_dir(), D.cur->g.key);
    snprintf(dirs[2], sizeof(dirs[2]), "%smods/%s", cfg_data_dir(), D.cur->g.key);
    snprintf(dirs[3], sizeof(dirs[3]), "%smods/%.8s", cfg_data_dir(), D.cur->g.key);
    const char *dir = dirs[0];
    const int ndirs = strcmp(cfg_data_dir(), cfg_exe_dir()) ? 4 : 2;
    /* the disc (or the folder as one), for whether the database's patches fit its executable */
    char xbe[1200];
    const int disc_fd = open(nc_fold_xbe_path(D.cur->g.path, xbe, sizeof(xbe)) ? xbe : D.cur->g.path, O_RDONLY | O_BINARY);
    for (int di = 0; di < ndirs; di++) {
    int n = 0;
    char **names = SDL_GlobDirectory(dirs[di], NULL, 0, &n);
    for (int i = 0; names && i < n && g_nmods < 96; i++) {
        char p[1400];
        const size_t nl = strlen(names[i]);
        const bool ips = nl > 4 && !SDL_strcasecmp(names[i] + nl - 4, ".ips");
        const bool jmp = nc_jmp_name(names[i]);
        char id[160];
        snprintf(id, sizeof(id), "%.*s", (int)(ips || jmp ? nl - 4 : nl), names[i]);
        bool dup = false;
        for (int k = 0; k < g_nmods; k++) {
            dup |= !SDL_strcasecmp(g_mods[k].id, id);
        }
        if (dup) {
            continue;
        }
        char why[160] = "";
        if (ips && !nc_win_mods_ips_fits(cfg_exe_dir(), disc_fd, dirs[di], id, why, sizeof(why))) {
            continue;       /* made for another release's executable */
        }
        if (jmp) {
            snprintf(p, sizeof(p), "%s/%s", dirs[di], names[i]);
            jmp_item(disc_fd, p, id);
            continue;
        }
        if (ips) {
            /* an IPS patch: its name the file's, underscores as spaces */
            ModItem *m = &g_mods[g_nmods++];
            memset(m, 0, sizeof(*m));
            snprintf(m->id, sizeof(m->id), "%s", id);
            snprintf(m->name, sizeof(m->name), "%s", id);
            for (char *c = m->name; *c; c++) {
                *c = *c == '_' ? ' ' : *c;
            }
            snprintf(m->desc, sizeof(m->desc), "%s", T(S_IPS_PATCH));
            continue;
        }
        snprintf(p, sizeof(p), "%s/%s/mod.txt", dirs[di], names[i]);
        size_t len = 0;
        char *t = SDL_LoadFile(p, &len);
        if (!t) {
            continue;
        }
        ModItem *m = &g_mods[g_nmods++];
        memset(m, 0, sizeof(*m));
        snprintf(m->id, sizeof(m->id), "%s", names[i]);
        snprintf(m->name, sizeof(m->name), "%s", names[i]);
        for (char *s = t; s && *s;) {
            char *e = strchr(s, '\n');
            if (e) {
                *e = 0;
            }
            if (!strncmp(s, "name:", 5)) {
                snprintf(m->name, sizeof(m->name), "%s", s + 5 + strspn(s + 5, " "));
            } else if (!strncmp(s, "description:", 12)) {
                snprintf(m->desc, sizeof(m->desc), "%s", s + 12 + strspn(s + 12, " "));
            }
            s = e ? e + 1 : NULL;
        }
        m->name[strcspn(m->name, "\r")] = 0;
        m->desc[strcspn(m->desc, "\r")] = 0;
        SDL_free(t);
    }
    SDL_free(names);
    }
    /* .jmp patches in mods/ itself: the ones that name this title */
    const char *roots[2] = {cfg_data_dir(), cfg_exe_dir()};
    for (int r = 0; r < (strcmp(roots[0], roots[1]) ? 2 : 1); r++) {
        char rd[1200];
        snprintf(rd, sizeof(rd), "%smods", roots[r]);
        int n = 0;
        char **names = SDL_GlobDirectory(rd, "*.jmp", SDL_GLOB_CASEINSENSITIVE, &n);
        for (int i = 0; names && i < n && g_nmods < 96; i++) {
            char p[1400], id[160];
            snprintf(p, sizeof(p), "%s/%s", rd, names[i]);
            if (strchr(names[i], '/') || nc_jmp_title(p) != D.cur->g.title_id) {
                continue;
            }
            snprintf(id, sizeof(id), "%.*s", (int)(strlen(names[i]) - 4), names[i]);
            bool dup = false;
            for (int k = 0; k < g_nmods; k++) {
                dup |= !SDL_strcasecmp(g_mods[k].id, id);
            }
            if (!dup) {
                jmp_item(disc_fd, p, id);
            }
        }
        SDL_free(names);
    }
    const bool ws = nc_win_mods_ws_fits(cfg_exe_dir(), disc_fd, D.cur->g.title_id);
    if (disc_fd >= 0) {
        close(disc_fd);
    }
    /* cheats.txt: its [names] */
    char p[1400];
    snprintf(p, sizeof(p), "%s/cheats.txt", dir);
    size_t len = 0;
    char *t = SDL_LoadFile(p, &len);
    for (char *s = t; s && *s && g_nmods < 96;) {
        char *e = strchr(s, '\n');
        if (e) {
            *e = 0;
        }
        s[strcspn(s, "\r")] = 0;
        if (s[0] == '[' && strchr(s, ']')) {
            ModItem *m = &g_mods[g_nmods++];
            memset(m, 0, sizeof(*m));
            *strchr(s, ']') = 0;
            snprintf(m->id, sizeof(m->id), "%s", s + 1);
            snprintf(m->name, sizeof(m->name), "%s", s + 1);
            m->cheat = true;
        } else if (!strncmp(s, "note:", 5) && g_nmods && g_mods[g_nmods - 1].cheat) {
            snprintf(g_mods[g_nmods - 1].desc, sizeof(g_mods[0].desc), "%s", s + 5 + strspn(s + 5, " "));
        }
        s = e ? e + 1 : NULL;
    }
    SDL_free(t);
    /* the widescreen database's patch for it (win_mods.c) */
    if (ws && g_nmods < 96) {
        ModItem *m = &g_mods[g_nmods++];
        memset(m, 0, sizeof(*m));
        snprintf(m->id, sizeof(m->id), "widescreen-db");
        snprintf(m->name, sizeof(m->name), "%s", T(S_WS_DB));
        snprintf(m->desc, sizeof(m->desc), "%s", T(S_WS_DB_HELP));
    }
    xcheats_load();
}

static bool mod_on(const ModItem *m)
{
    const char *v[64];
    const int n = cfg_all(&D.game, m->cheat ? "cheat" : "mod", v, 64);
    for (int i = 0; i < n; i++) {
        if (!strcmp(v[i], m->id)) {
            return true;
        }
    }
    return false;
}

/* the game's frame rate patch in the list (60 or 120 fps), if it has one */
/* a patch or cheat for a higher frame rate, by its name */
static bool fps_named(const ModItem *m)
{
    char s[sizeof(m->id) + sizeof(m->name) + 2];
    snprintf(s, sizeof(s), "%s %s", m->id, m->name);
    for (char *c = s; *c; c++) {
        *c = (char)tolower((unsigned char)*c);
    }
    return strstr(s, "60fps") || strstr(s, "60 fps") || strstr(s, "120fps") || strstr(s, "120 fps");
}

static const ModItem *fps_patch(void)
{
    for (int i = 0; i < g_nmods; i++) {
        if (!g_mods[i].cheat && fps_named(&g_mods[i])) {
            return &g_mods[i];
        }
    }
    return NULL;
}

/* s, then a space and the warning that frame rate patches and an unlocked
 * frame rate get players banned on Insignia (#400), in a buffer of n */
static const char *with_ban_warning(char *out, size_t n, const char *s)
{
    snprintf(out, n, "%s%s%s", s && s[0] ? s : "", s && s[0] ? " " : "", T(S_INSIGNIA_FPS_WARN));
    return out;
}

void scr_mods(void)
{
    const float W = ui_w(), H = ui_h();
    draw_header(T(S_MODS), D.cur->g.title);
    mods_load();
    List l;
    list_begin(&l, 74, 150, W - 148, dash_list_h(150, 58), 58);
    (void)H;
    const ModItem *shown = NULL;
    /* the frame rate, this game's choice: the console's pace (Original), or
     * lifted ("uncap") up to 30, 60 or 120 frames a second ("fpscap") or
     * without a limit (the global one); a game that breaks lifted
     * (native/dev/nv2a.c's list) shows it locked at Original, and why. Up
     * to 30 (#351): a game that swaps without waiting for a vblank (D3D's
     * IMMEDIATE presents) was made for a console that drew it at 30 or so,
     * and some run too fast at 60 */
    const char *help = NULL;
    /* online mode (#278): the game as the console runs it, the frame rate,
     * patches, mods and cheats left as they are but not used */
    const bool online = cfg_bool(&D.game, "online", false);
    {
        int delta = 0;
        if (list_row(&l, T(S_ONLINE_MODE), online ? T(S_ON) : T(S_OFF), &delta) || delta) {
            if (online) {
                cfg_unset(&D.game, "online");
            } else {
                cfg_set(&D.game, "online", "1");
            }
        }
        if (list_selected(&l)) {
            help = T(S_ONLINE_HELP);
        }
    }
    if (online) {
        list_row(&l, T(S_FRAMERATE), T(S_FR_ONLINE), NULL);
        if (list_selected(&l)) {
            help = T(S_ONLINE_HELP);
        }
    } else if (nc_dev_nv2a_title_pace_mode(D.cur->g.title_id, lib_disc_name(D.cur))) {
        list_row(&l, T(S_FRAMERATE), T(S_FR_LOCKED), NULL);
        if (list_selected(&l)) {
            help = T(S_FR_LOCKED_HELP);
        }
    } else {
        static const enum UiStr k_names[5] = { S_FR_CAPPED, S_FR_30, S_FR_60, S_FR_120, S_FR_UNCAPPED };
        static const char *const k_caps[5] = { NULL, "30", "60", "120", NULL };
        const char *cap = cfg_get(&D.game, "fpscap");
        const int cur = !cfg_bool(&D.game, "uncap", false) ? 0
                        : cap && atoi(cap) == 30 ? 1 : cap && atoi(cap) == 60 ? 2 : cap && atoi(cap) == 120 ? 3 : 4;
        int delta = 0;
        if (list_row(&l, T(S_FRAMERATE), T(k_names[cur]), &delta)) {
            delta = 1;
        } else if (D.in.repeat) {
            delta = 0;                      /* a step a press */
        }
        if (delta) {
            const int to = (cur + (delta > 0 ? 1 : 4)) % 5;
            if (to == 0) {
                cfg_unset(&D.game, "uncap");
            } else {
                cfg_set(&D.game, "uncap", "1");
            }
            if (k_caps[to]) {
                cfg_set(&D.game, "fpscap", k_caps[to]);
            } else {
                cfg_unset(&D.game, "fpscap");
            }
            /* unlocked: Insignia's ban for it (#400), and where the game
             * has a patch of its own for it, that the patch, made for the
             * game, is the better way; while the row is on */
            dash_toast_row_done("uncap");
            if (cur == 0 && to != 0) {
                const ModItem *fp = fps_patch();
                static char tip[600], toast[1024];
                tip[0] = 0;
                bool fps_on = false;    /* (one of its frame rate patches on already: no tip) */
                for (int i = 0; i < g_nmods; i++) {
                    fps_on |= !g_mods[i].cheat && fps_named(&g_mods[i]) && mod_on(&g_mods[i]);
                }
                if (fp && !fps_on) {
                    snprintf(tip, sizeof(tip), T(S_FPS_PATCH_TIP), fp->name);
                }
                dash_toast_row(with_ban_warning(toast, sizeof(toast), tip), "uncap");
            }
        }
        if (list_selected(&l)) {
            const ModItem *fp = fps_patch();
            static char tip[600], text[1024];
            if (fp) {
                snprintf(tip, sizeof(tip), T(S_FPS_PATCH_TIP), fp->name);
            }
            help = with_ban_warning(text, sizeof(text), fp ? tip : T(S_UNCAP_HELP));
        }
    }
    /* the mods and patches, then the cheats in a section of their own,
     * their names written properly in the interface's language */
    bool any_cheat = g_nxvis > 0;
    for (int i = g_nxvis; i < g_nxopts && !any_cheat; i++) {
        const char *st = xcheat_states(g_xopts[i].file);
        any_cheat = g_xopts[i].idx < (int)strlen(st) && st[g_xopts[i].idx] == '1';
    }
    for (int pass = 0; pass < 2 && !online; pass++) {
        for (int i = 0; i < g_nmods; i++) {
            ModItem *m = &g_mods[i];
            if (m->cheat != (pass == 1)) {
                any_cheat |= m->cheat;
                continue;
            }
            char label[160];
            if (m->cheat) {
                cheat_text(m->name, i18n_lang(), label, sizeof(label));
            }
            if (!m->cheat || !label[0]) {
                snprintf(label, sizeof(label), "%s", m->name);
            }
            int delta = 0;
            if (list_row(&l, label, mod_on(m) ? T(S_ON) : T(S_OFF), &delta) || delta) {
                dash_toast_row_done("mod");
                if (mod_on(m)) {
                    cfg_remove_value(&D.game, m->cheat ? "cheat" : "mod", m->id);
                } else {
                    cfg_add(&D.game, m->cheat ? "cheat" : "mod", m->id);
                    if (fps_named(m)) {
                        dash_toast_row(T(S_INSIGNIA_FPS_WARN), "mod");  /* Insignia bans for it (#400) */
                    }
                }
            }
            if (list_selected(&l)) {
                shown = m;
            }
        }
        if (pass == 0 && any_cheat) {
            list_heading(&l, T(S_CHEATS));
        }
    }
    static char xhelp[512];
    for (int i = 0; i < g_nxopts && !online; i++) {
        XOpt *e = &g_xopts[i];
        if (e->shown_lang != (int)i18n_lang()) {
            cheat_text(e->label, i18n_lang(), e->shown, sizeof(e->shown));
            e->shown_lang = (int)i18n_lang();
        }
        if (!e->shown[0]) {
            continue;       /* a trainer's empty slot ("", "---") */
        }
        const char *label = e->shown;
        const char *st = xcheat_states(e->file);
        const bool on = e->idx < (int)strlen(st) && st[e->idx] == '1';
        if ((e->dup || e->left) && !on) {
            continue;       /* the first trainer's row gives it, or it isn't the disc's (one left on stays, to turn off) */
        }
        int delta = 0;
        if (list_row(&l, label, on ? T(S_ON) : T(S_OFF), &delta) || delta) {
            xcheat_toggle(e);
        }
        if (list_selected(&l)) {
            const char *base = strrchr(e->file, '/');
            snprintf(xhelp, sizeof(xhelp), "%s %s (%s). %s", T(S_XCHEAT_FROM), e->from, base ? base + 1 : e->file,
                     T(S_XCHEAT_HELP));
            help = xhelp;
        }
    }
    list_end(&l);
    /* the selected row's help (a notice, the frame rate patch's, in its
     * place); a frame rate patch's with Insignia's ban for it */
    static char fps_help[1024];
    if (!help && shown && fps_named(shown)) {
        help = with_ban_warning(fps_help, sizeof(fps_help), shown->desc);
    }
    dash_help(help ? help : shown && shown->desc[0] ? shown->desc : NULL, HELP_NEXT_START);
    dash_help_draw();
    if (D.in.back) {
        dash_pop();
    }
    draw_hints(T(S_CHANGE), T(S_BACK), NULL, NULL);
}

/* ------------------------------------------------------------ save states */

static UiTex *g_thumb[11];
static SDL_Time g_thumb_at[11];     /* its picture file's time when it was read (-1: to read) */
static char g_thumb_key[24];
static int g_del_slot;

static void del_state(Dash *d)
{
    char dir[1100], p[1200];
    states_dir(d->cur, dir, sizeof(dir));
    snprintf(p, sizeof(p), "%s/slot%d.hxs", dir, g_del_slot);
    remove(p);
    snprintf(p, sizeof(p), "%s/slot%d.bmp", dir, g_del_slot);
    remove(p);
    snprintf(p, sizeof(p), "%s/slot%d.jpg", dir, g_del_slot);
    remove(p);
    g_thumb_key[0] = 0;
}

/* a state slot's picture (a BMP the save wrote of the frame) */
static UiTex *load_bmp(const char *path)
{
    SDL_Surface *s = SDL_LoadBMP(path);
    if (!s) {
        return NULL;
    }
    UiTex *t = ui_texture_surface(s);
    SDL_DestroySurface(s);
    return t;
}

/* a state's picture: slot<N>.jpg, else the .bmp a state saved before 1.0.105 has */
UiTex *load_thumb(const char *dir, int slot)
{
    char p[1200];
    snprintf(p, sizeof(p), "%s/slot%d.jpg", dir, slot);
    int w, h, c;
    unsigned char *px = stbi_load(p, &w, &h, &c, 4);
    if (px) {
        SDL_Surface *s = SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_RGBA32, px, w * 4);
        UiTex *t = s ? ui_texture_surface(s) : NULL;
        if (s) {
            SDL_DestroySurface(s);
        }
        stbi_image_free(px);
        return t;
    }
    snprintf(p, sizeof(p), "%s/slot%d.bmp", dir, slot);
    return load_bmp(p);
}

/* the thumbnails go when the list does (another game, a slot saved) */
void states_forget(void)
{
    g_thumb_key[0] = 0;
}

/* a slot's picture file's time (slot<N>.jpg, else .bmp), 0 none */
static SDL_Time thumb_time(const char *dir, int slot)
{
    char p[1200];
    SDL_PathInfo pi;
    snprintf(p, sizeof(p), "%s/slot%d.jpg", dir, slot);
    if (SDL_GetPathInfo(p, &pi)) {
        return pi.modify_time;
    }
    snprintf(p, sizeof(p), "%s/slot%d.bmp", dir, slot);
    return SDL_GetPathInfo(p, &pi) ? pi.modify_time : 0;
}

void scr_states(void)
{
    const float W = ui_w(), H = ui_h();
    draw_header(T(S_SAVESTATES), D.cur->g.title);
    char dir[1100];
    states_dir(D.cur, dir, sizeof(dir));
    if (strcmp(g_thumb_key, D.cur->g.key)) {
        for (int i = 0; i < 11; i++) {
            g_thumb_at[i] = -1;
        }
        snprintf(g_thumb_key, sizeof(g_thumb_key), "%s", D.cur->g.key);
    }
    /* A slot's picture read again when its file changed: a state the game
     * saved since the list read it kept the picture from before, another
     * place's (#439) */
    for (int i = 1; i <= 10; i++) {
        const SDL_Time at = thumb_time(dir, i);
        if (at != g_thumb_at[i]) {
            if (g_thumb[i]) {
                ui_texture_free(g_thumb[i]);
                g_thumb[i] = NULL;
            }
            g_thumb[i] = at ? load_thumb(dir, i) : NULL;
            g_thumb_at[i] = at;
        }
    }
    List l;
    list_begin(&l, 74, 150, W * 0.5f - 74, H - 244, 64);
    int chosen = -1, sel = 0;
    bool sel_has = false;
    for (int s = 1; s <= 10; s++) {
        char p[1200], label[64], when[64] = "";
        snprintf(p, sizeof(p), "%s/slot%d.hxs", dir, s);
        SDL_PathInfo pi;
        const bool has = SDL_GetPathInfo(p, &pi);
        if (has) {
            SDL_DateTime dt;
            SDL_TimeToDateTime(pi.modify_time, &dt, true);
            snprintf(when, sizeof(when), "%04d-%02d-%02d %s", dt.year, dt.month, dt.day, dash_hm(dt.hour, dt.minute));
        }
        snprintf(label, sizeof(label), "%s %d", T(S_SLOT), s);
        if (list_row_icon(&l, g_thumb[s], label, has ? when : T(S_EMPTY), NULL, NULL) && has) {
            chosen = s;
        }
        if (list_selected(&l)) {
            sel = s;
            sel_has = has;
            if (D.in.x && has) {
                g_del_slot = s;
                dash_ask(T(S_CONFIRM_DELETE), del_state);
            }
        }
    }
    list_end(&l);
    /* the preview: the selected slot's picture, large (outside the list's clip) */
    if (sel) {
        const float px = W * 0.5f + 30, pw = W * 0.5f - 104, ph = pw * 3 / 4;
        ui_round(px - 8, 142, pw + 16, ph + 16, 12, UI_PANEL);
        if (g_thumb[sel]) {
            ui_image(g_thumb[sel], px, 150, pw, ph, 1);
        } else {
            ui_text(px + pw / 2, 150 + ph / 2 - 16, sel_has ? "" : T(S_EMPTY), 28, UI_FONT_REGULAR, UI_GREY,
                    UI_ALIGN_CENTER);
        }
    }
    if (chosen > 0) {
        char arg[1300];
        snprintf(arg, sizeof(arg), "loadstate=%s/slot%d.hxs", dir, chosen);
        launch_game(D.cur, arg);
    }
    if (D.in.back) {
        dash_pop();
    }
    draw_hints(T(S_LOAD_STATE), T(S_BACK), T(S_DELETE), NULL);
}

/* ------------------------------------------------------------ the sticks */

/* The farthest each stick went, per direction: the stick's own position
 * (x, y: -1..1, up positive), so the outline follows the settings as they
 * change. */
#define STICK_DIRS 72
static float g_reach[2][STICK_DIRS][2];
static double g_sticks_seen;

static void stick_box(int s, SDL_Gamepad *pad, float bx, float by, float S, float dz, float adz, float range,
                      bool round, bool on)
{
    float cvb[4];   /* its response curve (#356), as the game gets the stick */
    const float *cv = im_stick_curve(D.editing_game ? &D.game : NULL, &D.global, s, cvb) ? cvb : NULL;
    const float cx = bx + S / 2, cy = by + S / 2, h = S / 2;
    /* the stick the rows below set: its name and its panel lit */
    ui_text(cx, by - 30, T(s ? S_IN_RSTICK : S_IN_LSTICK), 20, UI_FONT_BOLD, on ? UI_GREEN_HI : UI_GREY,
            UI_ALIGN_CENTER);
    ui_round(bx - 12, by - 12, S + 24, S + 24, 12, UI_PANEL);
    if (on) {
        ui_round_outline(bx - 12, by - 12, S + 24, S + 24, 12, 2, UI_GREEN_HI);
    }
    /* the whole range, as its shape gives it at full deflection: the circle
     * (round), the square's corners (square) */
    if (round) {
        ui_circle(cx, cy, h, ui_alpha(UI_GREEN, 0.07f));
        ui_ring(cx, cy, h, h, 0, 2, UI_GREEN);
    } else {
        ui_rect(bx, by, S, S, ui_alpha(UI_GREEN, 0.07f));
        ui_round_outline(bx, by, S, S, 2, 2, UI_GREEN);
    }
    ui_line(cx, by, cx, by + S, 1, ui_alpha(UI_GREEN, 0.18f));
    ui_line(bx, cy, bx + S, cy, 1, ui_alpha(UI_GREEN, 0.18f));
    if (dz > 0) {
        ui_ring(cx, cy, dz * h, dz * h, 0, 1.5f, ui_alpha(UI_GREY, 0.5f));
    }
    /* the anti dead zone: what the game gets at the least push past the
     * dead zone, a disc it never sees inside of */
    if (adz > 0) {
        const float ar = adz * range * h;
        ui_circle(cx, cy, ar, ui_alpha(UI_RED, 0.12f));
        ui_ring(cx, cy, ar, ar, 0, 2, ui_alpha(UI_RED, 0.8f));
    }
    float x = 0, y = 0;
    if (pad) {
        x = SDL_GetGamepadAxis(pad, s ? SDL_GAMEPAD_AXIS_RIGHTX : SDL_GAMEPAD_AXIS_LEFTX) / 32767.0f;
        y = -SDL_GetGamepadAxis(pad, s ? SDL_GAMEPAD_AXIS_RIGHTY : SDL_GAMEPAD_AXIS_LEFTY) / 32767.0f;
        x = x < -1 ? -1 : x;
        y = y < -1 ? -1 : y;
        const float r = sqrtf(x * x + y * y);
        if (r > dz) {
            int d = (int)lroundf(atan2f(y, x) / (2 * (float)M_PI) * STICK_DIRS);
            d = (d % STICK_DIRS + STICK_DIRS) % STICK_DIRS;
            float *k = g_reach[s][d];
            if (r > sqrtf(k[0] * k[0] + k[1] * k[1])) {
                k[0] = x;
                k[1] = y;
            }
        }
    }
    /* the range the stick reached, as the game gets it: filled, outlined.
     * Directions a quick turn skipped (up to 30 degrees) take the line
     * between their neighbours. */
    float out[STICK_DIRS][2];
    bool got[STICK_DIRS];
    int ngot = 0;
    for (int i = 0; i < STICK_DIRS; i++) {
        const float *k = g_reach[s][i];
        got[i] = k[0] != 0 || k[1] != 0;
        if (got[i]) {
            im_stick_c(k[0], k[1], dz, adz, range, round, cv, &out[i][0], &out[i][1]);
            ngot++;
        }
    }
    bool fill[STICK_DIRS] = {false};
    for (int i = 0; i < STICK_DIRS && ngot > 1; i++) {
        if (!got[i] || got[(i + 1) % STICK_DIRS]) {
            continue;
        }
        int j = 2;
        while (j <= 7 && !got[(i + j) % STICK_DIRS]) {
            j++;
        }
        if (j > 7) {
            continue;
        }
        const float *p0 = out[i], *p1 = out[(i + j) % STICK_DIRS];
        for (int g = 1; g < j; g++) {
            const float t = (float)g / j;
            float *q = out[(i + g) % STICK_DIRS];
            q[0] = p0[0] + (p1[0] - p0[0]) * t;
            q[1] = p0[1] + (p1[1] - p0[1]) * t;
            fill[(i + g) % STICK_DIRS] = true;
        }
    }
    float reach = 0, px = 0, py = 0;
    bool prev = false;
    for (int i = 0; i <= STICK_DIRS; i++) {
        const int d = i % STICK_DIRS;
        if (!got[d] && !fill[d]) {
            prev = false;
            continue;
        }
        const float ox = out[d][0], oy = out[d][1];
        const float qx = cx + ox * h, qy = cy - oy * h;
        if (i < STICK_DIRS) {
            ui_line(cx, cy, qx, qy, 4, ui_alpha(UI_WHITE, 0.10f));
            /* against the full range's edge in that direction: the
             * circle's (round), the square's */
            const float m = round ? sqrtf(ox * ox + oy * oy) : fmaxf(fabsf(ox), fabsf(oy));
            reach += m > 1 ? 1 : m;
        }
        if (prev) {
            ui_line(px, py, qx, qy, 2.5f, UI_WHITE);
        }
        px = qx;
        py = qy;
        prev = true;
    }
    reach /= STICK_DIRS;
    if (pad) {
        float ox, oy;
        im_stick_c(x, y, dz, adz, range, round, cv, &ox, &oy);
        ui_circle(cx + x * h, cy - y * h, 5, ui_alpha(UI_GREY, 0.8f));      /* the stick itself */
        ui_glow(cx + ox * h, cy - oy * h, 22, ui_alpha(UI_GREEN_HI, 0.5f));
        ui_circle(cx + ox * h, cy - oy * h, 8, UI_GREEN_HI);                /* what the game gets */
    }
    char t[64];
    snprintf(t, sizeof(t), "%s: %d%%", T(S_STICK_REACH), (int)lroundf(reach * 100));
    ui_text(cx, by + S + 18, t, 22, UI_FONT_BOLD, reach >= 0.95f ? UI_GREEN_HI : reach >= 0.8f ? UI_WHITE : UI_RED,
            UI_ALIGN_CENTER);
}

/* the stick the sticks' screen sets (0 left, 1 right): LB and RB, or a
 * click on its picture, take the other one (#404) */
static int g_stick_on;

void scr_sticks(void)
{
    const float W = ui_w(), H = ui_h();
    if (ui_time() - g_sticks_seen > 0.5) {
        memset(g_reach, 0, sizeof(g_reach));    /* a fresh look each time it opens */
        g_stick_on = 0;
    }
    g_sticks_seen = ui_time();
    if (D.in.lb || D.in.rb) {
        g_stick_on ^= 1;
    }
    char title[128];
    snprintf(title, sizeof(title), "%s — %s", T(S_STICK_RANGE), T(g_stick_on ? S_IN_RSTICK : S_IN_LSTICK));
    draw_header(title, D.editing_game && D.cur ? D.cur->g.title : NULL);
    float range[2], dz[2], adz[2];
    bool round[2];
    for (int s = 0; s < 2; s++) {
        range[s] = stick_int(s, IM_SK_RANGE, 100) / 100.0f;
        dz[s] = stick_int(s, IM_SK_DEADZONE, 5) / 100.0f;
        adz[s] = stick_int(s, IM_SK_ANTIDZ, 0) / 100.0f;
        round[s] = stick_round(s);
    }

    /* the legend: the square, the outline, the dead zone's ring and the
     * anti dead zone's disc */
    const float ly = 128;
    const enum UiStr leg[4] = {S_STICK_NEEDED, S_STICK_REACHED, S_DEADZONE, S_ANTI_DEADZONE};
    float lw = 0;
    for (int i = 0; i < 4; i++) {
        lw += ui_text_width(T(leg[i]), 16, UI_FONT_REGULAR) + (i ? 54 : 24);
    }
    float lx = W / 2 - lw / 2;
    for (int i = 0; i < 4; i++) {
        if (i) {
            lx += 30;
        }
        if (i == 0 && round[g_stick_on]) {
            ui_ring(lx + 8, ly + 10, 8, 8, 0, 2, UI_GREEN);
        } else if (i == 0) {
            ui_round_outline(lx, ly + 2, 16, 16, 2, 2, UI_GREEN);
        } else if (i == 1) {
            ui_line(lx, ly + 10, lx + 18, ly + 10, 2.5f, UI_WHITE);
        } else if (i == 2) {
            ui_ring(lx + 8, ly + 10, 7, 7, 0, 1.5f, ui_alpha(UI_GREY, 0.8f));
        } else {
            ui_circle(lx + 8, ly + 10, 7, ui_alpha(UI_RED, 0.2f));
            ui_ring(lx + 8, ly + 10, 7, 7, 0, 2, ui_alpha(UI_RED, 0.8f));
        }
        lx += 24;
        lx += ui_text(lx, ly, T(leg[i]), 16, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_LEFT);
    }

    SDL_Gamepad *pad = dash_active_pad();
    const float by = 196;
    /* the boxes as large as the screen leaves above the settings: five, or
     * nine with a custom response curve's points (#356), fewer shown (the
     * list scrolls) rather than boxes under 140 */
    const char *cur = im_stick_value(D.editing_game ? &D.game : NULL, &D.global, g_stick_on, IM_SK_CURVE);
    int rows = cur && !strcmp(cur, "custom") ? 9 : 5;
    while (rows > 4 && H - by - 96 - rows * 44 - 70 < 140) {
        rows--;
    }
    const float S = fminf(fminf(220, (W - 200) / 2 - 60), H - by - 96 - rows * 44 - 70);
    const float gap = fminf(160, W - 2 * S - 200);
    const float bx[2] = {W / 2 - S - gap / 2, W / 2 + gap / 2};
    for (int s = 0; s < 2; s++) {
        stick_box(s, pad, bx[s], by, S, dz[s], adz[s], range[s], round[s], s == g_stick_on);
        if (D.in.click && D.in.mx >= bx[s] - 12 && D.in.mx < bx[s] + S + 12 && D.in.my >= by - 40 &&
            D.in.my < by + S + 12) {
            g_stick_on = s;
        }
    }
    if (D.in.pad) {
        /* LB and RB beside the pictures, as at a tab bar's ends */
        const float kw = ui_text_width("LB", 17, UI_FONT_BOLD) + 22;
        shoulder_key_at(bx[0] - 12 - 18 - kw, by + S / 2 - 15, "LB");
        shoulder_key_at(bx[1] + S + 12 + 18, by + S / 2 - 15, "RB");
    }
    ui_text(W / 2, by + S + 52, T(pad ? S_STICK_ROTATE : S_STICK_NO_PAD), 18, UI_FONT_REGULAR,
            pad ? UI_GREY : UI_RED, UI_ALIGN_CENTER);

    List l;
    list_begin(&l, 74, by + S + 96, W - 148, rows * 44, 44);
    const int s = g_stick_on;
    opt_int(&l, S_STICK_RANGE, im_stick_key(s, IM_SK_RANGE), 50, 150, 5, 100, "%");
    static const char *const sv[] = {"round", "square"};
    const char *sn[] = {T(S_SHAPE_ROUND), T(S_SHAPE_SQUARE)};
    opt_choice(&l, S_STICK_SHAPE, im_stick_key(s, IM_SK_SHAPE), sv, sn, 2, "round");
    opt_int(&l, S_DEADZONE, im_stick_key(s, IM_SK_DEADZONE), 0, 50, 5, 5, "%");
    opt_int(&l, S_ANTI_DEADZONE, im_stick_key(s, IM_SK_ANTIDZ), 0, 50, 5, 0, "%");
    /* the response curve (#356): presets, or four points of its own */
    static const char *const cv[] = {"linear", "relaxed", "aggressive", "strong", "custom"};
    const char *cn[] = {T(S_CURVE_LINEAR), T(S_CURVE_RELAXED), T(S_CURVE_AGGRESSIVE), T(S_CURVE_STRONG),
                        T(S_CURVE_CUSTOM)};
    opt_choice(&l, S_STICK_CURVE, im_stick_key(s, IM_SK_CURVE), cv, cn, 5, "linear");
    if (cur && !strcmp(cur, "custom")) {
        static const enum UiStr cp[4] = {S_CURVE_AT20, S_CURVE_AT40, S_CURVE_AT60, S_CURVE_AT80};
        for (int i = 0; i < 4; i++) {
            opt_int(&l, cp[i], im_stick_key(s, IM_SK_CP1 + i), 0, 100, 5, 20 * (i + 1), "%");
        }
    }
    list_end(&l);
    if (D.in.x) {
        memset(g_reach, 0, sizeof(g_reach));
    }
    if (D.in.back) {
        dash_save_cfg();
        dash_pop();
    }
    draw_hints(T(S_CHANGE), T(S_BACK), T(S_CLEAR), NULL);
}

/* ------------------------------------------------------------ the triggers */

/* The farthest each trigger went since the screen opened (0..1) */
static float g_tpeak[2];
static double g_triggers_seen;

/* A trigger's travel in a bar (the travel up, as a trigger is pulled) with
 * its dead zone and full-press zone, and beside it what the game gets */
static void trigger_bar(int t, SDL_Gamepad *pad, float cx, float by, float BH, float dz, float full)
{
    const float TW = 64, OW = 30, tx = cx - 62, ox = cx + 30;
    const float bot = by + BH;
#define TY(v) (bot - (v) * BH)
    ui_text(cx, by - 46, T(t ? S_IN_RT : S_IN_LT), 20, UI_FONT_BOLD, UI_WHITE, UI_ALIGN_CENTER);
    ui_round(cx - 118, by - 16, 236, BH + 32, 14, UI_PANEL);
    float a = 0;
    if (pad) {
        a = SDL_GetGamepadAxis(pad, t ? SDL_GAMEPAD_AXIS_RIGHT_TRIGGER : SDL_GAMEPAD_AXIS_LEFT_TRIGGER) / 32767.0f;
        a = a < 0 ? 0 : a > 1 ? 1 : a;
        g_tpeak[t] = a > g_tpeak[t] ? a : g_tpeak[t];
    }
    const float out = im_trigger(a, dz, full);
    /* the scale: a tick every quarter, labelled at the ends and the middle */
    for (int q = 0; q <= 4; q++) {
        const float y = TY(q / 4.0f);
        ui_line(tx - 12, y, tx - 4, y, 1.5f, ui_alpha(UI_GREEN, 0.45f));
        if (q % 2 == 0) {
            char s[8];
            snprintf(s, sizeof(s), "%d", q * 25);
            ui_text(tx - 16, y - 8, s, 14, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_RIGHT);
        }
    }
    /* the trigger's travel: the track, the dead zone (grey) at the start, the
     * full press (green) at the end */
    ui_round(tx, by, TW, BH, 10, ui_alpha(UI_GREEN_DARK, 0.95f));
    if (dz > 0) {
        ui_rect(tx + 3, TY(dz), TW - 6, dz * BH - 3, ui_alpha(UI_GREY, 0.20f));
        ui_line(tx + 3, TY(dz), tx + TW - 3, TY(dz), 1.5f, ui_alpha(UI_GREY, 0.7f));
    }
    if (full < 1) {
        ui_rect(tx + 3, by + 3, TW - 6, TY(full) - by - 3, ui_alpha(UI_GREEN, 0.16f));
        ui_line(tx + 3, TY(full), tx + TW - 3, TY(full), 1.5f, ui_alpha(UI_GREEN, 0.8f));
    }
    if (a > 0) {
        ui_rect_grad(tx + 6, TY(a), TW - 12, a * BH - 6, ui_alpha(UI_WHITE, 0.55f), ui_alpha(UI_WHITE, 0.12f));
    }
    if (g_tpeak[t] > 0) {   /* the farthest it went */
        const float py = TY(g_tpeak[t]);
        ui_line(tx - 2, py, tx + TW + 2, py, 2, UI_WHITE);
    }
    ui_round_outline(tx, by, TW, BH, 10, 1.5f, ui_alpha(UI_GREEN, 0.55f));
    /* what the game gets, its fill joined to the trigger's position */
    ui_round(ox, by, OW, BH, 8, ui_alpha(UI_GREEN_DARK, 0.95f));
    if (out > 0) {
        ui_rect_grad(ox + 4, TY(out), OW - 8, out * BH - 4, UI_GREEN_HI, UI_GREEN_DIM);
        ui_glow(ox + OW / 2, TY(out), 26, ui_alpha(UI_GREEN_HI, 0.45f));
    }
    if (pad) {
        ui_line(tx + TW + 2, TY(a), ox - 2, TY(out), 1.5f, ui_alpha(UI_GREEN_HI, 0.6f));
        ui_circle(tx + TW + 2, TY(a), 4, UI_WHITE);
        ui_circle(ox - 2, TY(out), 4, UI_GREEN_HI);
    }
    ui_round_outline(ox, by, OW, BH, 8, out >= 1 ? 2.5f : 1.5f, out >= 1 ? UI_GREEN_HI : ui_alpha(UI_GREEN, 0.55f));
    char s[64];
    snprintf(s, sizeof(s), "%d%%", (int)lroundf(out * 100));
    ui_text(ox + OW + 10, TY(out) - 10, s, 18, UI_FONT_BOLD, out >= 1 ? UI_GREEN_HI : UI_WHITE, UI_ALIGN_LEFT);
#undef TY
    /* the reach: what the game got at the farthest press */
    const float reach = im_trigger(g_tpeak[t], dz, full);
    snprintf(s, sizeof(s), "%s: %d%%", T(S_STICK_REACH), (int)lroundf(reach * 100));
    ui_text(cx, bot + 30, s, 22, UI_FONT_BOLD, reach >= 0.99f ? UI_GREEN_HI : reach >= 0.8f ? UI_WHITE : UI_RED,
            UI_ALIGN_CENTER);
}

void scr_triggers(void)
{
    const float W = ui_w();
    draw_header(T(S_TRIGGERS), D.editing_game && D.cur ? D.cur->g.title : NULL);
    if (ui_time() - g_triggers_seen > 0.5) {
        memset(g_tpeak, 0, sizeof(g_tpeak));    /* a fresh look each time it opens */
    }
    g_triggers_seen = ui_time();
    Config *c = D.editing_game ? &D.game : &D.global;
    const Config *dc = cfg_get(c, "trigger.deadzone") ? c : &D.global;
    const Config *fc = cfg_get(c, "trigger.full") ? c : &D.global;
    const float dz = cfg_int(dc, "trigger.deadzone", 10) / 100.0f, full = cfg_int(fc, "trigger.full", 100) / 100.0f;

    /* the legend: the trigger's travel, what the game gets */
    const float ly = 128;
    float lx = W / 2 - (ui_text_width(T(S_TRIGGER_YOURS), 18, UI_FONT_REGULAR) +
                        ui_text_width(T(S_TRIGGER_GAME), 18, UI_FONT_REGULAR) + 80) / 2;
    ui_round(lx, ly + 2, 16, 18, 4, ui_alpha(UI_WHITE, 0.45f));
    lx += 24;
    lx += ui_text(lx, ly, T(S_TRIGGER_YOURS), 18, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_LEFT) + 32;
    ui_rect_grad(lx, ly + 2, 16, 18, UI_GREEN_HI, UI_GREEN_DIM);
    lx += 24;
    ui_text(lx, ly, T(S_TRIGGER_GAME), 18, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_LEFT);

    SDL_Gamepad *pad = dash_active_pad();
    const float by = 214, BH = 230, gap = fminf(420, W - 480);
    trigger_bar(0, pad, W / 2 - gap / 2, by, BH, dz, full);
    trigger_bar(1, pad, W / 2 + gap / 2, by, BH, dz, full);
    ui_text(W / 2, by + BH + 70, T(pad ? S_TRIGGER_PRESS : S_TRIGGER_NO_PAD), 18, UI_FONT_REGULAR,
            pad ? UI_GREY : UI_RED, UI_ALIGN_CENTER);

    List l;
    list_begin(&l, 74, by + BH + 112, W - 148, 2 * 44, 44);
    opt_int(&l, S_TRIGGER_DEADZONE, "trigger.deadzone", 0, 50, 2, 10, "%");
    opt_int(&l, S_TRIGGER_FULL, "trigger.full", 50, 100, 5, 100, "%");
    list_end(&l);
    if (D.in.x) {
        memset(g_tpeak, 0, sizeof(g_tpeak));
    }
    if (D.in.back) {
        dash_save_cfg();
        dash_pop();
    }
    draw_hints(T(S_CHANGE), T(S_BACK), T(S_CLEAR), NULL);
}

/* A shortcut's controller buttons being set (#813): Guide or Back held with
 * a button, or one the game never has, alone (Guide's tap, the touchpad,
 * Share, a back paddle, a handheld's own extra button); B alone leaves it as
 * it was, X alone takes it off. A button of the game's alone says so. */
static void remap_pad_hotkey(void)
{
    static bool guide_alone;
    static int told;    /* 1 a button of the game's pressed, 2 the menu's */
    const float W = ui_w(), H = ui_h();
    const int h = D.remap_target - 2000;
    ui_rect(0, 0, W, H, (UiColor){0, 0, 0, 150});
    ui_orb(W / 2, H * 0.36f, 50, 0.5f);
    ui_text(W / 2, H * 0.55f, T(S_PRESS_HKPAD), 28, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_CENTER);
    ui_text(W / 2, H * 0.62f, T(im_hotkey_label(h)), 40, UI_FONT_BOLD, UI_GREEN_HI, UI_ALIGN_CENTER);
    const float left = 8 - (float)(ui_time() - D.remap_since);
    char t[48];
    snprintf(t, sizeof(t), "%.0f", left > 0 ? left : 0);
    ui_text(W / 2, H * 0.72f, t, 26, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_CENTER);
    if (told) {
        ui_text_fit(W / 2, H * 0.79f, T(told == 2 ? S_HKP_MENU : S_HKP_HOLD), 22, UI_FONT_REGULAR, UI_GREEN_HI,
                    UI_ALIGN_CENTER, W - 120);
    }
    draw_hints(NULL, T(S_CANCEL), h != IM_HK_MENU ? T(S_CLEAR) : NULL, NULL);
    if (ui_time() - D.remap_since < 0.3) {
        guide_alone = false;     /* (the press that opened it) */
        told = 0;
        return;
    }
    const int b = D.in.pad_button;
    char key[24], v[24] = "";
    im_hkpad_key(h, key, sizeof(key));
    bool done = left <= 0;
    if (D.in.key == SDLK_ESCAPE || D.in.key == SDLK_AC_BACK) {
        done = true;    /* (Android's back: the gesture's, a handheld's key) */
    } else if (D.in.pad_raw) {
        im_hkpad_value_of(IM_HKP_RAW + D.in.pad_raw - 1, v, sizeof(v));
    } else if (b >= 0 && D.in.pad_with) {
        im_hkpad_value_of((D.in.pad_with - 1 == SDL_GAMEPAD_BUTTON_GUIDE ? IM_HKP_WITH : IM_HKP_BACK_WITH) + b, v,
                          sizeof(v));
    } else if (b == SDL_GAMEPAD_BUTTON_GUIDE) {
        guide_alone = true;     /* a tap, or held for another */
    } else if (b == SDL_GAMEPAD_BUTTON_TOUCHPAD || b == SDL_GAMEPAD_BUTTON_MISC1 || im_hkp_alone(b)) {
        im_hkpad_value_of(b == SDL_GAMEPAD_BUTTON_TOUCHPAD ? IM_HKP_TOUCHPAD
                          : b == SDL_GAMEPAD_BUTTON_MISC1  ? IM_HKP_SHARE
                                                           : IM_HKP_ALONE + b,
                          v, sizeof(v));
    } else if (b == SDL_GAMEPAD_BUTTON_EAST) {
        done = true;
    } else if (b == SDL_GAMEPAD_BUTTON_WEST && h != IM_HK_MENU) {
        snprintf(v, sizeof(v), "none");
    } else if (b >= 0 && b != SDL_GAMEPAD_BUTTON_BACK) {
        told = 1;               /* the game's: with Guide or Back held */
    }
    if (b >= 0 && b != SDL_GAMEPAD_BUTTON_GUIDE) {
        guide_alone = false;
    }
    if (D.in.pad_up == 1 + SDL_GAMEPAD_BUTTON_GUIDE && guide_alone) {
        im_hkpad_value_of(IM_HKP_GUIDE, v, sizeof(v));
    }
    /* one shortcut a button: the menu's stays the menu's, another's moves here */
    for (int o = 0; v[0] && SDL_strcasecmp(v, "none") && o < IM_HOTKEYS; o++) {
        char ok[24];
        im_hkpad_key(o, ok, sizeof(ok));
        const char *ov = cfg_get(&D.global, ok);
        if (o == h || SDL_strcasecmp(v, ov ? ov : im_hkpad_default(o))) {
            continue;
        }
        if (o == IM_HK_MENU) {
            told = 2;
            v[0] = 0;
            break;
        }
        cfg_set(&D.global, ok, "none");
    }
    if (v[0]) {
        cfg_set(&D.global, key, v);
        done = true;
    }
    if (done) {
        dash_save_cfg();
        D.sp--;     /* back without the press reaching the list */
    }
}

void scr_remap(void)
{
    if (D.remap_target >= 2000) {
        remap_pad_hotkey();
        return;
    }
    const float W = ui_w(), H = ui_h();
    const bool hotkey = D.remap_target >= 1000;
    const bool run = !hotkey && D.remap_qn > 1;     /* one of a run (a stick's ways, all of them) */
    /* a wheel's inputs (#556): a gamepad's and keys' as a wheel, or a wheel's
     * own elements; Steel Battalion's controller's (#373) */
    const bool wset = !hotkey && D.remap_set == 1, sset = !hotkey && D.remap_set == 2;
    const bool gset = !hotkey && D.remap_set == 3;     /* a light gun's */
    const int wk = wset ? D.remap_wheel : -1;
    /* a Chihiro game's Back: its coin (jvs.c, #665) */
    const bool coin = !hotkey && !sset && NC_ARC_IS_ID(dash_seen_title()) &&
                      D.remap_target == (wset ? IW_BACK : gset ? IG_BACK : IM_BACK);
    const char *what = coin     ? T(S_IN_BACK_COIN)
                       : hotkey ? T(im_hotkey_label(D.remap_target - 1000))
                       : wset ? im_wheel_label(D.remap_target)
                       : sset ? sbc_input_label(D.remap_target)
                       : gset ? im_gun_label(D.remap_target)
                              : im_input_label(D.remap_target);
    ui_rect(0, 0, W, H, (UiColor){0, 0, 0, 150});
    if (hotkey) {
        ui_orb(W / 2, H * 0.36f, 50, 0.5f);
    } else if (sset) {
        /* its panel, the control being set framed */
        const float sw = fminf(W * 0.6f, H * 0.44f / 0.6f);
        sbc_draw((W - sw) / 2, H * 0.08f, sw, 1.0f, sbc_box_of(D.remap_target), NULL, NULL, 0, -3, -1);
    } else if (wset) {
        pad_draw_wheel_target(W / 2, H * 0.06f, fminf(430, W * 0.44f), D.remap_target);
    } else if (gset) {
        pad_draw_gun_target(W / 2, H * 0.06f, fminf(430, W * 0.44f), D.remap_target);
    } else {
        pad_draw_target(W / 2, H * 0.06f, fminf(430, W * 0.44f), D.remap_target);   /* the Duke, it lit (#455) */
    }
    /* (the keyboard's keys too where there's one: not on an Xbox without) */
    const bool kb = im_keyboard();
    /* (a second button of the controller's: its buttons alone, #760) */
    const bool second = !hotkey && !wset && !sset && !gset && D.remap_second;
    ui_text(W / 2, H * 0.55f, T(second ? S_PRESS_SECOND : wk >= 0 ? S_W_PRESS : kb ? S_PRESS_INPUT : S_PRESS_BUTTON),
            28, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_CENTER);
    ui_text(W / 2, H * 0.62f, what, 40, UI_FONT_BOLD, UI_GREEN_HI, UI_ALIGN_CENTER);
    const float left = 6 - (float)(ui_time() - D.remap_since);
    char t[48];
    if (run) {
        snprintf(t, sizeof(t), "%.0f      %d / %d", left > 0 ? left : 0, D.remap_qi + 1, D.remap_qn);
    } else {
        snprintf(t, sizeof(t), "%.0f", left > 0 ? left : 0);
    }
    ui_text(W / 2, H * 0.72f, t, 26, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_CENTER);
    /* how to leave it as it was, and a shortcut's how to have none (#468):
     * Esc and Delete, or B and X (a shortcut takes keys, not buttons); a
     * game's input takes any button, so only the keyboard's */
    const bool clearable = hotkey && D.remap_target - 1000 != IM_HK_MENU;
    if (hotkey || wk >= 0 || !D.in.pad) {
        draw_hints(NULL, T(S_CANCEL), clearable ? T(S_CLEAR) : NULL, NULL);
    }
    /* a wheel's element just moved (read every frame: one held isn't taken) */
    const int wcode = wk >= 0 ? wh_moved(wk) : 0;
    if (ui_time() - D.remap_since < 0.3) {
        return;     /* the press that opened it */
    }
    bool done = left <= 0, cancel = false;
    const SDL_Keycode k = kb ? D.in.key : 0;
    const int mbutton = kb ? D.in.mouse_button : 0;
    const bool modifier = k == SDLK_LCTRL || k == SDLK_RCTRL || k == SDLK_LALT || k == SDLK_RALT ||
                          k == SDLK_LSHIFT || k == SDLK_RSHIFT || k == SDLK_LGUI || k == SDLK_RGUI;
    /* in a run, the key or element the last one took isn't this one's: still
     * held from it (a key repeating, a stick still pushed) */
    const int axis = D.in.pad_axis ? 1000 + ((D.in.pad_axis < 0 ? -D.in.pad_axis : D.in.pad_axis) - 1) * 2 +
                                         (D.in.pad_axis < 0)
                                   : 0;
    if (k == SDLK_ESCAPE || ((hotkey || wk >= 0) && D.in.pad_button == SDL_GAMEPAD_BUTTON_EAST)) {
        done = cancel = true;
    } else if (wk >= 0) {
        /* a wheel's own: its elements only (the menu's keys and buttons aren't its) */
        if (wcode) {
            im_wbind_code(dash_pad_edit(), wk, D.remap_target, wcode);
            done = true;
        }
    } else if (clearable && (k == SDLK_DELETE || D.in.pad_button == SDL_GAMEPAD_BUTTON_WEST)) {
        im_clear_hotkey(dash_pad_edit(), D.remap_target - 1000);
        done = true;
    } else if (hotkey && modifier) {
        /* Ctrl, Alt or Shift: the key that goes with them still to come */
    } else if (k && !second && !(run && k == D.remap_last_key)) {
        if (hotkey) {
            im_set_hotkey(dash_pad_edit(), D.remap_target - 1000, k, D.in.mod);
        } else {
            if (wset) {
                im_wbind_key(dash_pad_edit(), D.player, D.remap_target, k);
            } else if (sset) {
                im_sbind_key(dash_pad_edit(), D.player, D.remap_target, k);
            } else if (gset) {
                im_gbind_key(dash_pad_edit(), D.player, D.remap_target, k);
            } else {
                im_bind_key(dash_pad_edit(), D.player, D.remap_target, k);
            }
            D.remap_last_key = k;
            D.remap_last_pad = -1;
        }
        done = true;
    } else if (!hotkey && D.in.pad_button >= 0 && !(run && 1 + D.in.pad_button == D.remap_last_pad)) {
        if (wset) {
            im_wbind_button(dash_pad_edit(), D.player, D.remap_target, D.in.pad_button);
        } else if (sset) {
            im_sbind_button(dash_pad_edit(), D.player, D.remap_target, D.in.pad_button);
        } else if (gset) {
            im_gbind_button(dash_pad_edit(), D.player, D.remap_target, D.in.pad_button);
        } else if (second) {
            im_bind_button2(dash_pad_edit(), D.player, D.remap_target, D.in.pad_button);
        } else {
            im_bind_button(dash_pad_edit(), D.player, D.remap_target, D.in.pad_button);
        }
        D.remap_last_pad = 1 + D.in.pad_button;
        D.remap_last_key = 0;
        done = true;
    } else if (!hotkey && !second && mbutton >= SDL_BUTTON_LEFT && mbutton <= SDL_BUTTON_X2) {
        /* a mouse button, in the key's place (#255) */
        const SDL_Keycode mk = (SDL_Keycode)(IM_KEY_MOUSE | (unsigned)mbutton);
        if (!(run && mk == D.remap_last_key)) {
            if (wset) {
                im_wbind_key(dash_pad_edit(), D.player, D.remap_target, mk);
            } else if (sset) {
                im_sbind_key(dash_pad_edit(), D.player, D.remap_target, mk);
            } else if (gset) {
                im_gbind_key(dash_pad_edit(), D.player, D.remap_target, mk);
            } else {
                im_bind_key(dash_pad_edit(), D.player, D.remap_target, mk);
            }
            D.remap_last_key = mk;
            D.remap_last_pad = -1;
            done = true;
        }
    } else if (!hotkey && axis && !(run && axis == D.remap_last_pad)) {
        if (wset) {
            im_wbind_axis(dash_pad_edit(), D.player, D.remap_target, D.in.pad_axis);
        } else if (sset) {
            im_sbind_axis(dash_pad_edit(), D.player, D.remap_target, D.in.pad_axis);
        } else if (gset) {
            im_gbind_axis(dash_pad_edit(), D.player, D.remap_target, D.in.pad_axis);
        } else if (second) {
            im_bind_axis2(dash_pad_edit(), D.player, D.remap_target, D.in.pad_axis);
        } else {
            im_bind_axis(dash_pad_edit(), D.player, D.remap_target, D.in.pad_axis);
        }
        D.remap_last_pad = axis;
        D.remap_last_key = 0;
        done = true;
    }
    if (done) {
        dash_save_cfg();
        if (!cancel && !hotkey && D.remap_qi + 1 < D.remap_qn) {
            /* the run's next (Esc ends it; one let time out stays as it was) */
            D.remap_qi++;
            D.remap_target = D.remap_queue[D.remap_qi];
            D.remap_since = ui_time();
            return;
        }
        D.remap_qn = 0;
        D.sp--;     /* back without the back press reaching the list */
    }
}

/* ------------------------------------------------------------ online */

static enum UiStr g_edit_label;    /* the field the keyboard's panel types into */

static void text_field(List *l, enum UiStr label, const char *key, const char *def)
{
    const char *v = cfg_get(&D.global, key);
    if (D.edit_key != key) {
        if (list_row(l, T(label), v ? v : def, NULL)) {
            dash_edit_begin(key, v ? v : def);
            g_edit_label = label;
        }
        return;
    }
    dash_edit_keys();
    if (dash_edit_row(l, T(label))) {
        cfg_set(&D.global, key, D.edit_tmp);
        dash_edit_end();
    } else if (D.in.key == SDLK_ESCAPE) {
        dash_edit_end();    /* left as it was */
        D.in.back = false;
    } else if (!list_selected(l)) {
        cfg_set(&D.global, key, D.edit_tmp);    /* moved off: what was typed kept */
        dash_edit_end();
    }
}

void scr_online(void)
{
    const float W = ui_w(), H = ui_h();
    draw_header(T(S_ONLINE), NULL);
    D.editing_game = false;
    /* a field typed into with the on-screen keyboard: its panel takes the input */
    const bool was_editing = D.edit_key != NULL && D.edit_osk;
    In osk = D.in;
    if (was_editing) {
        dash_text_take(&osk);
    }
    List l;
    list_begin(&l, 74, 150, W - 148, 330, 58);
    static const char *nv[] = {"off", "nat", "kai", "lan"};
    const char *nn[] = {T(S_NET_OFF), T(S_NET_INSIGNIA), T(S_NET_KAI), T(S_NET_LAN)};
    opt_choice(&l, S_NETWORK, "net", nv, nn, 4, "off");
    const char *net = cfg_get(&D.global, "net");
    const char *help = T(S_NET_OFF);
    const char *site = NULL;
    if (net && !strcmp(net, "nat")) {
        text_field(&l, S_DNS, "dns", "46.101.64.175");
        help = T(S_INSIGNIA_HELP);
        site = "https://insignia.live";
    } else if (net && !strcmp(net, "kai")) {
        text_field(&l, S_KAI_ENGINE, "kai", "127.0.0.1");
        help = T(S_KAI_HELP);
        site = "https://www.teamxlink.co.uk";
    } else if (net && !strcmp(net, "lan")) {
        text_field(&l, S_LAN_PEERS, "lanpeers", "");
        help = T(S_LAN_HELP);
    }
    if (site && list_row(&l, T(S_OPEN_WEBSITE), site, NULL)) {
        SDL_OpenURL(site);
    }
#ifdef XBASED_UWP
    /* (the Xbox: only once its files are there, its hard disk being in the
     * app's own storage, out of reach but through the Device Portal) */
    if (net && !strcmp(net, "nat") && dash_xbox_dashboard_installed()) {
#else
    if (net && !strcmp(net, "nat")) {
#endif
        /* Insignia's sign-up and the accounts: the Xbox dashboard's Xbox Live */
        if (list_row(&l, T(S_XBOX_DASH), dash_xbox_dashboard_installed() ? NULL : T(S_NOT_INSTALLED), NULL)) {
            dash_open_xbox_dashboard();
        }
        if (list_selected(&l)) {
            help = T(S_XBOX_DASH_HELP);
        }
    }
    list_end(&l);
    /* the help as the settings' (#336): under the list, scrolled when long */
    dash_help(help, HELP_NOW);
    dash_help_draw();
    (void)H;
    if (D.edit_key && D.edit_osk) {
        if (!was_editing) {
            /* started this frame (the row chosen): the press isn't a key's */
            memset(&osk, 0, sizeof(osk));
            osk.mx = osk.my = -1;
            osk.pad = D.in.pad;
        }
        if (dash_text_panel(&osk, T(g_edit_label))) {
            cfg_set(&D.global, D.edit_key, D.edit_tmp);
            dash_edit_end();
        }
        D.in = osk;     /* the hints' glyphs: the input's own */
        dash_text_hints(&osk);
        return;
    }
#ifdef XBASED_UWP
    D.typing = false;   /* (Esc on a keyboard left the field) */
#endif
    if (D.in.back && !D.edit_key) {
        dash_save_cfg();
        dash_pop();
    }
    draw_hints(T(S_CHANGE), T(S_BACK), NULL, NULL);
}
