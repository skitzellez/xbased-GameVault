/*
 * xbased (xbased for PC) — the front end: an SDL3 window, the controllers and
 * the keyboard, the core on its own thread, the HLE GPU's frames presented
 * into the window once per display refresh (present.c).
 *
 *   xbased [disc image] [option...]
 *
 * With no disc image, a file dialog asks for one. Options: the core's (native/core/options.h: scale=, loadstate=,
 * video=, lang=, net=, mods=, uncap, ...), the window's (aspect=auto|4:3|
 * 16:9|stretch, fxaa=0|1, upscale=bilinear|fsr), and
 *   hdd=DIR      the hard disk folder (default: hdd beside the executable)
 *   mod=ID       a mod of the game's on (its folder in mods\<TITLE ID>.<version>
 *                beside the executable; mod=* all of them), cheat=NAME a cheat
 *   fullscreen=0 start in a window (full screen, borderless, otherwise)
 *   console      a console window for the log (it always goes to xbased.log)
 * xbased.ini beside the executable holds options too, one a line ('#'
 * comments): the command line's come after, and win.
 *
 * Keys: F11 or Alt+Enter full screen, F2 pause, F5 save the state, F8 load
 * it (slot 1; Shift: slot 2), Esc leaves full screen. Player 1 plays on the
 * keyboard while no controller is plugged in (win_keys below).
 *
 * Loading a state, a title's relaunch (XLaunchNewImage) and its reboot
 * start the core again: the process runs itself again with the option for
 * it (loadstate=, relaunch).
 */
#include "native/app/app.h"
#include "native/app/ui/config.h"
#include "native/app/ui/console_cfg.h"
#include "native/app/ui/dash.h"
#include "native/app/ui/i18n.h"
#include "native/app/ui/input_map.h"
#include "native/app/ui/pointer.h"
#include "native/app/ui/ui.h"
#include "hw/xbox/hle/calib.h"
#include "hw/xbox/hle/vk/swapchain.h"
#include "hw/xbox/hle/vk/share.h"
#include "native/app/ui/xbox_data.h"
#include "native/app/ui/xemu_import.h"
#ifdef XBASED_UWP
#include "native/app/gvrp/gv_remote.h"   /* Game Vault's remote play */
#endif
#include "native/app/win_aslr.h"
#include "native/core/nbd_image.h"
#include "native/core/gdox_image.h"
#include "native/core/ram_image.h"
#include "native/net/net.h"
#include "native/core/fold_image.h"
#include "native/app/win_frame.h"
#include "native/app/win_session.h"
#ifndef _WIN32
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#endif
#include "native/app/win_auto.h"
#include "native/app/win_devctl.h"
#include "native/app/win_mods.h"
#include "native/app/presets.h"
#include "native/dev/dev.h"
#include "native/core/cheats.h"
#include "native/core/core.h"
#include "native/core/mods.h"
#include "native/core/vm.h"   /* nc_vm_reserve_early */
#include "native/core/options.h"
#include "native/dev/usb.h"
#include "native/arcade/card.h"
#include "native/arcade/jvs.h"
#include "native/kernel/kernel.h"
#include "native/net/net.h"
#include "native/state/save.h"
#include "native/hle/hle_native.h"
#include "hw/xbox/hle/vk/window.h"

#include <SDL3/SDL.h>
#ifdef XBASED_UWP
#define SDL_MAIN_HANDLED 1  /* the entry's ours (main, below): the next run's note before SDL */
#include "native/compat/uwp/uwp.h"
#endif
#include <SDL3/SDL_main.h>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>
#include <sys/stat.h>
#include "native/core/props.h"
#include <unistd.h>

#include "native/app/desk.h"   /* windows.h, or its few calls over POSIX */
#ifdef _WIN32
#include <shellapi.h>
#endif

/* native/dev/apu/out.c */
void nc_audio_set_paused(bool on);
static bool g_disc_out;     /* the drive's disc taken out (#606): the game held */
/* the sound paused or let go (still paused while the drive's disc is out) */
static void audio_pause(bool on)
{
    nc_audio_set_paused(on || g_disc_out);
}
void nc_audio_set_volume(float v);
void nc_apu_set_hrtf(bool on);      /* dev/apu/apu.c */
/* native/dev/ohci.c */
void nc_dev_ohci_set_pads(unsigned mask);
/* native/dev/xid.c (usb.h) */
bool nc_xid_set_kind(unsigned player, int kind);
/* hw/xbox/hle/pb/pbmode.h */
bool hle_pb_active(void);

#define MAX_ARGS 512

static NcCore g_core;

static void pause_core(bool on);
static int g_disc_fd = -1;
/* the disc in a drive (#606): held open for the run */
static bool g_real_drive;
static int g_drive_fd = -1;
#ifndef XBASED_UWP
static bool g_loadram;          /* the game's image read into memory before it boots (#696) */
#endif
static char g_drive_title[128];     /* its game's (the window's title) */
static SDL_AtomicInt g_core_state; /* 0 booting, 1 running, -1 failed or stopped */
static HleWindow g_nw;
static char g_exe_dir[MAX_PATH];
static char g_data_dir[MAX_PATH]; /* settings, saves, states, the log (cfg_data_dir) */
static char g_disc[1024];
static char *g_args[MAX_ARGS];     /* the options: xbased.ini's, the game's, the command line's */
static int g_nargs;
/* The command line's own options, which a run started again gets: the
 * settings' and the game's are read again by the new run. Passing all of
 * them on, each run added the settings again: a few relaunches or loaded
 * states filled the list, and what came last (the state to load, the
 * relaunch flag) was dropped, so a state loaded restarted the game, and a
 * title that relaunches (Chicago Enforcer) did so over and over. */
static char *g_cmdline[MAX_ARGS];
static int g_ncmdline;
static int g_ncfg_args;            /* how many of them xbased.ini gave */
static ImMap g_map;     /* the controls: the game's file over xbased.ini (input_map.h) */
static char g_key[24];  /* the game's "<TITLE ID>.<version>" */
static uint32_t g_title_id;  /* ... its title id */

/* ------------------------------------------------------------ helpers */

static void exe_dir(void)
{
    DWORD n = GetModuleFileNameA(NULL, g_exe_dir, sizeof(g_exe_dir));
    while (n && g_exe_dir[n - 1] != '\\' && g_exe_dir[n - 1] != '/') {
        n--;
    }
    g_exe_dir[n] = 0;
    snprintf(g_data_dir, sizeof(g_data_dir), "%s", cfg_data_dir());
}

static void add_arg(const char *a)
{
    static bool told;
    if (g_nargs < MAX_ARGS && a && a[0]) {
        g_args[g_nargs++] = strdup(a);
    } else if (a && a[0] && !told) {
        told = true;
        nc_log("xbased-app", "more than %d options: %s and those after it left out", MAX_ARGS, a);
    }
}

/* xbased.ini: one option a line */
static void read_ini(void)
{
    char path[MAX_PATH + 16];
    snprintf(path, sizeof(path), "%s", cfg_global_path());
    {   /* the old shader settings gone first (cfg_shaders_migrate) */
        Config c;
        cfg_load(&c, path);
        if (cfg_shaders_migrate(&c)) {
            cfg_save(&c);
        }
    }
    FILE *f = cfg_open(path);
    if (!f) {
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        size_t n = strlen(p);
        while (n && (p[n - 1] == '\n' || p[n - 1] == '\r' || p[n - 1] == ' ' || p[n - 1] == '\t')) {
            p[--n] = 0;
        }
        if (n && p[0] != '#' && p[0] != ';') {
            add_arg(p);
        }
    }
    fclose(f);
}

static const char *opt_value(const char *name)
{
    const size_t n = strlen(name);
    const char *v = NULL;
    for (int i = 0; i < g_nargs; i++) {
        if (!strncmp(g_args[i], name, n) && g_args[i][n] == '=') {
            v = g_args[i] + n + 1; /* the last one wins */
        }
    }
    return v;
}

static bool opt_flag(const char *name)
{
    for (int i = 0; i < g_nargs; i++) {
        if (!strcmp(g_args[i], name)) {
            return true;
        }
    }
    return false;
}

/* Full screen (borderless, the desktop's mode) unless told otherwise
 * ("fullscreen=0"): a console's picture, not a window's. */
static bool want_fullscreen(void)
{
    const char *v = opt_value("fullscreen");
    return v ? strcmp(v, "0") != 0 : true;
}

/* The game's own options (settings/<TITLE ID>.<version>.ini) after the global
 * ones and before the command line's (which come last and win); the
 * console's language and video flags as console_cfg.c keeps them; the dashboard's
 * "uncap=1" as the flag the core takes, "fullscreen" (on unless "=0") once. */
static void game_options(const char *disc)
{
    XdGame g;
    xd_read_game(disc, &g);
    xd_free_game(&g);
    char path[MAX_PATH + 64];
    Config c;
    if (g.key[0]) {
        cfg_game_path(g.key, path, sizeof(path));
        cfg_load(&c, path);
        if (cfg_shaders_migrate(&c)) {
            cfg_save(&c);
        }
    } else {
        memset(&c, 0, sizeof(c));   /* a disc that can't be read: no options of its own (no settings/.ini) */
        path[0] = 0;
    }
    /* the command line's options after the game's: move them to the end */
    char *cmdline[MAX_ARGS];
    int ncmd = 0;
    for (int i = g_ncfg_args; i < g_nargs; i++) {
        cmdline[ncmd++] = g_args[i];
    }
    g_nargs = g_ncfg_args;
    for (int i = 0; i < c.n; i++) {
        char a[600];
        if (c.flag[i]) {
            snprintf(a, sizeof(a), "%s", c.key[i]);
        } else {
            snprintf(a, sizeof(a), "%s=%s", c.key[i], c.val[i]);
        }
        add_arg(a);
    }
    if (g_real_drive) {
        /* the drive's own time is the disc's: none emulated on top (#606) */
        add_arg("devtime=0");
    } else if (!cfg_get(&c, "devtime") && nc_io_title_disc_fast(g.title_id)) {
        /* its disc fast unless its own settings say (native/kernel/io.c) */
        add_arg("devtime=0");
        nc_log("xbased-app", "disc speed: fast, the game's default");
    }
    for (int i = 0; i < ncmd; i++) {
        if (g_nargs < MAX_ARGS) {
            g_args[g_nargs++] = cmdline[i];
        }
    }
    if (c.n) {
        nc_log("xbased-app", "%d options of the game's (%s)", c.n, path);
    }
    snprintf(g_key, sizeof(g_key), "%s", g.key);
    g_title_id = g.title_id;
    if (g_real_drive) {
        snprintf(g_drive_title, sizeof(g_drive_title), "%s", g.title);
    }
    Config global;
    snprintf(path, sizeof(path), "%s", cfg_global_path());
    cfg_load(&global, path);
    im_resolve(&g_map, &global, &c);
    /* flags written as values */
    static const char *const k_flags[] = {"uncap", "fullscreen"};
    for (int f = 0; f < 2; f++) {
        const char *v = opt_value(k_flags[f]);
        bool on = opt_flag(k_flags[f]) || f == 1;  /* full screen by default */
        if (v) {
            on = strcmp(v, "0") != 0;
        }
        for (int i = 0; i < g_nargs; i++) {
            const size_t n = strlen(k_flags[f]);
            if (!strncmp(g_args[i], k_flags[f], n) && (g_args[i][n] == '=' || g_args[i][n] == 0)) {
                g_args[i][0] = 0;  /* gone; added back once below */
            }
        }
        if (on) {
            add_arg(k_flags[f]);
        } else if (f == 1) {
            add_arg("fullscreen=0");
        }
    }
    i18n_set(opt_value("ui.lang"));     /* the app's messages */
    /* The console's language and video flags: what changed in the EEPROM
     * taken into the global settings first (console_cfg.c), then the
     * command line's, else the game's own, else the global ones (for "auto"
     * or none, the interface's language). */
    cc_sync(&global);
    const char *cl_lang = NULL, *cl_video = NULL;
    for (int i = 0; i < ncmd; i++) {
        if (!strncmp(cmdline[i], "lang=", 5)) {
            cl_lang = cmdline[i] + 5;
        } else if (!strncmp(cmdline[i], "video=", 6)) {
            cl_video = cmdline[i] + 6;
        }
    }
    const int asked = cl_lang ? atoi(cl_lang) : cfg_get(&c, "lang") ? atoi(cfg_get(&c, "lang")) : 0;
    const bool fixed = asked >= 1 && asked <= 9;
    char a[32];
    snprintf(a, sizeof(a), "lang=%d", fixed ? asked : cc_lang(&global));
    add_arg(a);
    if (fixed) {
        add_arg("langfixed=1");
    }
    if (!cl_video && !cfg_get(&c, "video")) {
        /* the game's own flags over the global ones (#593: widescreen,
         * 480p, 720p and 1080i each its own setting, the rest the global
         * ones) */
        snprintf(a, sizeof(a), "video=0x%x", cc_game_video(&global, &c));
        add_arg(a);
    }
}

static void make_hdd(const char *root)
{
    char p[1024];
    mkdir(root, 0775);
    for (int i = 0; i <= 5; i++) {
        snprintf(p, sizeof(p), "%s/Partition%d", root, i);
        mkdir(p, 0775);
    }
}

/* The game's window has the screen: the one shown next (the dashboard back,
 * a relaunched title's) is to have it, with the keyboard and the gamepad.
 * Windows locks the foreground: without help that one stayed behind
 * whatever window came next, its taskbar button flashing, as if minimized.
 * Any process may take it (the grant); and back to the dashboard, the game
 * shows the dashboard's window and gives it the foreground itself (its
 * owner may give it to any window): the dashboard that started it says its
 * window in XBASED_DASH_HWND. The grant alone left the dashboard without
 * the gamepad on an ROG Xbox Ally X. While this process still has the
 * foreground: before its window hides (hidden, another window has it). */
/* (a dashboard this game started as it quit, start_dashboard: the window
 * the screen goes to in place of XBASED_DASH_HWND's) */
static void *g_hand_to;

static void give_foreground(bool to_dash)
{
#if defined(_WIN32) && !defined(XBASED_UWP)
    AllowSetForegroundWindow(ASFW_ANY);
    const char *e = to_dash && !g_hand_to ? getenv("XBASED_DASH_HWND") : NULL;
    HWND h = !to_dash ? NULL : g_hand_to ? (HWND)g_hand_to : e ? (HWND)(uintptr_t)strtoull(e, NULL, 16) : NULL;
    if (h && IsWindow(h)) {
        ShowWindow(h, SW_SHOW);
        SetForegroundWindow(h);
    }
#else
    (void)to_dash;
#endif
}

/* The process ends at once with code. On Windows ExitProcess would first
 * run every DLL's detach (the GPU driver's, the gamepads', the audio's) with
 * the emulation's threads cut off wherever they were, and one waiting on
 * another there hangs the process: a black full-screen window, and the
 * dashboard waiting behind it. TerminateProcess skips that; what the run
 * wrote is written (stderr isn't buffered, files are closed as they go).
 * A code with bit 30 is a run started again (run_again): no dashboard. */
static void *g_frame;   /* the session's frame (win_frame.h), NULL: the run's window on its own */
static bool g_frame_hidden;     /* the run's window out of sight in it: the frame presents the pictures */
static bool g_mgrab;            /* the mouse held for a game's stick (mouse_hold) */
static uint32_t g_mbuttons;     /* ... its buttons down (SDL_BUTTON_MASK) */
static SDL_Window *g_mgrab_win;
static bool g_frame_keep;   /* this run ends for another (run_again): the frame stays */

/* The run's time paused (the pause hotkey, the in-game menu, the window
 * minimized, a restart's handover), in SDL_GetTicks milliseconds: as the
 * process ends its total goes on a line of the dashboard's file for the
 * session (XBASED_PAUSED_FILE, dash.c), and the game's time played leaves
 * it out (#379). */
static struct {
    bool on;
    uint64_t since, total;
} g_paused_ms;

static void paused_note(void)
{
    const char *p = getenv("XBASED_PAUSED_FILE");
    if (!p || !*p) {
        return;
    }
    const uint64_t t = g_paused_ms.total + (g_paused_ms.on ? SDL_GetTicks() - g_paused_ms.since : 0);
    FILE *f = fopen(p, "a");
    if (f) {
        fprintf(f, "%llu\n", (unsigned long long)t);
        fclose(f);
    }
}

/* The emulation paused or let go, its time paused counted (g_paused_ms) */
static void pause_core(bool on)
{
    on = on || g_disc_out;  /* (the drive's disc out: held whatever else lets go) */
    nc_kernel_set_paused(&g_core.kernel, on);
    const uint64_t now = SDL_GetTicks();
    if (on && !g_paused_ms.on) {
        g_paused_ms.since = now;
    } else if (!on && g_paused_ms.on) {
        g_paused_ms.total += now - g_paused_ms.since;
    }
    g_paused_ms.on = on;
}

/* Whether the game is held: paused, or its window minimized, but not then
 * over a network game, whose far end doesn't wait (#642) */
static bool held(bool paused, bool minimized)
{
    return paused || (minimized && !nc_net_in_play());
}

static void saves_finish(void);

#ifdef XBASED_UWP
/* The Xbox: the app closed by the console (its menu's Quit): no dashboard
 * after (exit_now) */
static bool g_uwp_closed;
static SDL_Window *g_dash_win;  /* the dashboard's window, a game after it in this process */
#endif

#ifndef _WIN32
static void on_hangup(int sig)
{
    (void)sig;
    raise(SIGTERM);     /* (SDL's: a quit event at its next look) */
}
#endif

#ifdef XBASED_UWP
/* ---- Game Vault (xbased for Game Vault) ----
 * Game Vault starts a game with the link xbased-gv:?disc=<path>&launchOnExit=<link>
 * (disc=dash: the Xbox dashboard from the hard disk's C: drive, the tray empty, xbased's "none dash"; 12-15)
 * (our SDL3-uwp puts the link in the hint SDL_WINRT_ACTIVATION_URI). The game
 * runs as xbased's own runs do (the app started again with the disc); the
 * link back is kept in XBASED_GVRET, which the runs' notes carry, and opened
 * when the game ends instead of xbased's dashboard. */
extern SDL_DECLSPEC bool SDLCALL SDL_WinRTLaunchUriWait(const char *url, int timeout_ms);
static char g_gv_seen[2048];

static int gv_hex(int c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* the value of key in the link's query, %XX and + decoded */
static bool gv_query(const char *uri, const char *key, char *out, size_t n)
{
    const char *q = strchr(uri, '?');
    const size_t kl = strlen(key);
    out[0] = 0;
    while (q) {
        q++;
        if (!strncmp(q, key, kl) && q[kl] == '=') {
            const char *v = q + kl + 1;
            size_t o = 0;
            while (*v && *v != '&' && o + 1 < n) {
                if (*v == '%' && gv_hex(v[1]) >= 0 && gv_hex(v[2]) >= 0) {
                    out[o++] = (char)(gv_hex(v[1]) * 16 + gv_hex(v[2]));
                    v += 3;
                } else {
                    out[o++] = *v == '+' ? ' ' : *v;
                    v++;
                }
            }
            out[o] = 0;
            return true;
        }
        q = strchr(q, '&');
    }
    return false;
}

/* A Game Vault link not seen before (the app's start, or brought back to the
 * front with a new one): the app started again with its game. Returns only
 * when there is none (or the restart was refused). */
void gv_link_poll(void)
{
    if (!g_gv_seen[0]) {
        /* a run Game Vault's link started: that link is this game's */
        GetEnvironmentVariableA("XBASED_GVLINK", g_gv_seen, sizeof(g_gv_seen));
    }
    const char *u = SDL_GetHint("SDL_WINRT_ACTIVATION_URI");
    if (!u || SDL_strncasecmp(u, "xbased-gv:", 10) || !strcmp(u, g_gv_seen)) {
        return;
    }
    snprintf(g_gv_seen, sizeof(g_gv_seen), "%s", u);
    char disc[1024], back[1024];
    if (!gv_query(u, "disc", disc, sizeof(disc)) || !disc[0]) {
        return;
    }
    gv_query(u, "launchOnExit", back, sizeof(back));
    /* Game Vault's Patches choice for the game (60fps,widescreen / none: win_mods.c) */
    char patches[256];
    gv_query(u, "patches", patches, sizeof(patches));
    SetEnvironmentVariableA("XBASED_GVPATCHES", patches[0] ? patches : NULL);
    char toml[1100];
    gv_query(u, "xemutoml", toml, sizeof(toml));
    SetEnvironmentVariableA("XBASED_GVTOML", toml[0] ? toml : NULL);
    /* the Xbox Live network for this game (xnet=insignia / xnet=xbl, xnetdns= XB Online's resolver): gv_xnet */
    char xnet[32], xdns[64];
    gv_query(u, "xnet", xnet, sizeof(xnet));
    gv_query(u, "xnetdns", xdns, sizeof(xdns));
    /* remote play (remote=<port>.<token>): a linked phone plays this game (native/app/gvrp/gv_remote.c) */
    char rem[64];
    gv_query(u, "remote", rem, sizeof(rem));
    SetEnvironmentVariableA("XBASED_GVREMOTE", rem[0] ? rem : NULL);
    SetEnvironmentVariableA("XBASED_GVXNET", xnet[0] ? xnet : NULL);
    SetEnvironmentVariableA("XBASED_GVXNETDNS_LINK", xdns[0] ? xdns : NULL);
    SetEnvironmentVariableA("XBASED_GVXNETDNS", NULL);
    /* (tests on a console: autocmd=1 reads scripted inputs from auto_cmd.txt in the data folder as it grows, win_auto.c;
     * pictures in its shots folder. Game Vault never sends it) */
    char ac[8], acp[MAX_PATH + 32];
    if (gv_query(u, "autocmd", ac, sizeof(ac)) && ac[0] == '1') {
        snprintf(acp, sizeof(acp), "%sauto_cmd.txt", g_data_dir);
        SetEnvironmentVariableA("XBASED_AUTO_CMD", acp);
        snprintf(acp, sizeof(acp), "%sshots", g_data_dir);
        SetEnvironmentVariableA("XBASED_AUTO_DIR", acp);
    }
    nc_log("xbased-app", "Game Vault: %s", disc);
    SetEnvironmentVariableA("XBASED_GVRET", back[0] ? back : NULL);
    SetEnvironmentVariableA("XBASED_GVLINK", u);
    if (!strcmp(disc, "dash")) {   /* the Xbox dashboard (Game Vault's Xbox Dashboard, 1.3.7.2) */
        const char *dv[2] = {"none", "dash"};
        uwp_restart(2, dv);
        nc_log("xbased-app", "Game Vault: the restart was refused");
        return;
    }
    const char *av[1] = {disc};
    uwp_restart(1, av);
    nc_log("xbased-app", "Game Vault: the restart was refused");
}

#endif

/* (also on Windows: XBASED_GVLINK and XBASED_GVTOML set by hand, a test of Game Vault's path on a computer) */
#ifdef _WIN32
/* xemu's saves for this disc's games, the first time each starts here (xemu_import.c, xi_start_titles): Game Vault names
 * xemu's files (XBASED_GVTOML, its xbased-xemu.toml); only while xbased has no saves of that game, so nothing
 * made here is ever replaced. Waits for the copy (a game's saves: a moment). */
/* xbased's own saves of a title: a save folder in its UDATA folder (the title's own files, TitleMeta.xbx and its
 * image, some games write as they start, before any save) */
static bool gv_has_saves(const char *hdd, uint32_t id)
{
    char ud[1200];
    for (int c = 0; c < 2; c++) {
        snprintf(ud, sizeof(ud), c ? "%s/Partition1/UDATA/%08x" : "%s/Partition1/UDATA/%08X", hdd, id);
        int n = 0;
        char **e = SDL_GlobDirectory(ud, NULL, 0, &n);
        for (int i = 0; e && i < n; i++) {
            char p[1400];
            SDL_PathInfo pi;
            snprintf(p, sizeof(p), "%s/%s", ud, e[i]);
            if (SDL_GetPathInfo(p, &pi) && pi.type == SDL_PATHTYPE_DIRECTORY) {
                SDL_free(e);
                return true;
            }
        }
        SDL_free(e);
    }
    return false;
}

/* Game Vault's xnet= for this run: that network's accounts on the disk (xemu_import.c, xi_gv_xnet); on XB Online
 * its resolver for the Live lookups (XBASED_GVXNETDNS, native/net/nat.c) */
extern char nc_net_xnet_dns[64];   /* native/net/nat.c */
static void gv_xnet(const char *hdd)
{
    char want[32] = "", toml[1100] = "", dns[64] = "";
    SetEnvironmentVariableA("XBASED_GVXNETDNS", NULL);
    if (!GetEnvironmentVariableA("XBASED_GVXNET", want, sizeof(want)) ||
        !GetEnvironmentVariableA("XBASED_GVTOML", toml, sizeof(toml))) {
        return;
    }
    const int w = !strcmp(want, "xbl") ? 2 : !strcmp(want, "insignia") ? 1 : 0;
    if (!w) {
        return;
    }
    const char *why = "";
    if (!xi_gv_xnet(toml, hdd, w, &why)) {
        nc_log("xbased-app", "online: %s not set up: %s; network left as it is", w == 2 ? "XB Online" : "Insignia", why);
        return;
    }
    if (w == 2) {
        if (!GetEnvironmentVariableA("XBASED_GVXNETDNS_LINK", dns, sizeof(dns)) || !dns[0]) {
            snprintf(dns, sizeof(dns), "%s", "152.42.145.249");   /* xb.live's, 2026-11-17 */
        }
        SetEnvironmentVariableA("XBASED_GVXNETDNS", dns);
        snprintf(nc_net_xnet_dns, sizeof(nc_net_xnet_dns), "%s", dns);
    }
    nc_log("xbased-app", "online: %s for this game (%s)", w == 2 ? "XB Online (xb.live)" : "Insignia", why);
}

static void gv_import_saves(const char *hdd, const char *disc)
{
    char toml[1100], link[16];
    DWORD tn = GetEnvironmentVariableA("XBASED_GVTOML", toml, sizeof(toml));
    if (!tn || tn >= sizeof(toml)) {
        toml[0] = 0;
        tn = 0;
    }
    /* a run Game Vault started (its link), with or without xemu's files */
    const DWORD ln = GetEnvironmentVariableA("XBASED_GVLINK", link, sizeof(link));
    if (ln && tn && (!disc || !strcmp(disc, "none"))) {
        /* Game Vault's Xbox Dashboard (disc=dash, 1.3.7.2): xemu's console, its Xbox Live accounts and its dashboard
         * (when xbased has none), no game's saves */
        nc_log("xbased-app", "Game Vault: the Xbox dashboard, xemu's console and dashboard brought in");
        xi_gv_prepare(toml, hdd, NULL, 0, NULL);
        return;
    }
    if ((!ln && !tn) || !disc || !strcmp(disc, "none")) {
        return;
    }
    /* the disc's games: its default.xbe's, and every other XBE's (a 2-in-1 disc: the menu, then each game's own) */
    uint32_t all[64], ids[64];
    int na = 0, n = 0;
    XdGame g;
    if (xd_read_game(disc, &g) && g.title_id) {
        all[na++] = g.title_id;
    }
    xd_free_game(&g);
    uint32_t more[64];
    const int nm = xi_disc_titles(disc, more, 64);
    for (int i = 0; i < nm && na < 64; i++) {
        bool dup = false;
        for (int j = 0; j < na; j++) {
            dup |= all[j] == more[i];
        }
        if (!dup) {
            all[na++] = more[i];
        }
    }
    /* the console made xemu's (its EEPROM, its Xbox Live accounts, retail title keys), this disc's games' saves made
     * here before moved to those keys (xemu_import.c) */
    xi_gv_prepare(toml, hdd, all, na, disc);
    if (!tn) {
        return;
    }
    for (int i = 0; i < na; i++) {
        if (gv_has_saves(hdd, all[i])) {
            nc_log("xbased-app", "Game Vault: %08X has saves here: kept, xemu's not brought in", all[i]);
        } else {
            ids[n++] = all[i];
        }
    }
    if (!n) {
        return;
    }
    const uint32_t id = ids[0];
    nc_log("xbased-app", "Game Vault: xemu's saves of %08X (%d titles on the disc), from %s", id, n, toml);
    xi_start_titles(toml, hdd, ids, n, disc);
    const uint64_t t0 = SDL_GetTicks();
    while (xi_running() && SDL_GetTicks() - t0 < 60000) {
        SDL_Delay(20);
    }
    XiReport r;
    if (xi_take_report(&r)) {
        if (r.ok) {
            nc_log("xbased-app", "Game Vault: xemu's saves: %d files, %d signatures replaced, %d without one, BIOS key %s",
                   r.files, r.resigned, r.unsigned_files, r.no_cert ? "missing" : "found");
        } else {
            nc_log("xbased-app", "Game Vault: xemu's saves not brought in: %s", r.error);
        }
    }
}

/* A game Game Vault started: the network Insignia's (net=nat, its DNS server xbased's default) while the player never
 * chose one here, as Game Vault's xemu plays online (SamuraiLegion 12-05: off, he had to find it in the settings) */
static void gv_net_default(void)
{
    char link[16];
    if (!GetEnvironmentVariableA("XBASED_GVLINK", link, sizeof(link))) {
        return;
    }
    Config c;
    cfg_load(&c, cfg_global_path());
    if (!cfg_get(&c, "net")) {
        cfg_set(&c, "net", "nat");
        if (cfg_save(&c)) {
            nc_log("xbased-app", "Game Vault: network set to Insignia (net=nat), none chosen before");
        }
    }
    /* Xbox Live's port forwarded (UDP 3074), as players set it in xemu for Insignia (RobotsWake 12-06: Halo 2 online
     * kept dropping); a fwd= of the player's own (even "fwd=" none) is kept */
    if (!cfg_get(&c, "fwd")) {
        cfg_set(&c, "fwd", "udp:3074");
        if (cfg_save(&c)) {
            nc_log("xbased-app", "Game Vault: UDP 3074 forwarded (fwd=udp:3074), none chosen before");
        }
    }
}

#endif

#ifdef XBASED_UWP
/* the game ends: Game Vault's link back opened (true), the note's copy dropped */
static bool gv_return(void)
{
    char back[1024];
    const DWORD n = GetEnvironmentVariableA("XBASED_GVRET", back, sizeof(back));
    SetEnvironmentVariableA("XBASED_GVRET", NULL);
    SetEnvironmentVariableA("XBASED_GVLINK", NULL);
    SetEnvironmentVariableA("XBASED_GVTOML", NULL);
    if (!n || n >= sizeof(back)) {
        return false;
    }
    nc_log("xbased-app", "back to Game Vault: %s", back);
    fflush(NULL);
    return SDL_WinRTLaunchUriWait(back, 3000);
}

/* a game Game Vault started (its link back kept): only asked, nothing opened */
static bool gv_started(void)
{
    return GetEnvironmentVariableA("XBASED_GVRET", NULL, 0) > 0;
}
#endif

#ifdef XBASED_UWP
/* A launcher in the package may start xbased from this module (xbased_top_main,
 * beside main) and pass this table. */
typedef struct {
    uint32_t size, version;
    void (*log)(const wchar_t *line);
    const char *(*av_version_info)(void);
    const wchar_t *local_folder;
    uint8_t *top_base;
    uint64_t top_size;
    const wchar_t *top_version;
    const wchar_t *top_from;
    void (*mark_good)(void);
    void (*set_crash_filter)(long (*filter)(void *exception_pointers));
} XbBaseApi;
static const XbBaseApi *g_gv_base;

/* how the last run ended (LocalState\\run_state.txt): running, closed, suspended or crashed */
static void gv_run_state(const char *state)
{
    if (!g_gv_base || !g_gv_base->local_folder) {
        return;
    }
    wchar_t path[MAX_PATH * 2];
    _snwprintf(path, MAX_PATH * 2, L"%ls\\run_state.txt", g_gv_base->local_folder);
    path[MAX_PATH * 2 - 1] = 0;
    HANDLE f = CreateFile2(path, GENERIC_WRITE, 0, CREATE_ALWAYS, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD written = 0;
    WriteFile(f, state, (DWORD)strlen(state), &written, NULL);
    FlushFileBuffers(f);
    CloseHandle(f);
}

/* core/fault_win.c's crash filter: Windows skips a filter in this module when
 * the launcher loaded it, so the launcher's own filter calls it */
static LONG(WINAPI *g_gv_crash)(EXCEPTION_POINTERS *);
static long gv_crash_filter(void *ep)
{
    gv_run_state("crashed");
    return g_gv_crash ? g_gv_crash((EXCEPTION_POINTERS *)ep) : EXCEPTION_CONTINUE_SEARCH;
}

void xb_gv_use_crash_filter(LONG(WINAPI *filter)(EXCEPTION_POINTERS *))
{
    g_gv_crash = filter;
    if (g_gv_base && g_gv_base->version >= 2 && g_gv_base->set_crash_filter) {
        g_gv_base->set_crash_filter(gv_crash_filter);
    }
}

static bool SDLCALL gv_lifecycle(void *data, SDL_Event *e)
{
    (void)data;
    if (e->type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
        gv_run_state("suspended");
    } else if (e->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
        gv_run_state("running");
    }
    return true;
}
#endif

static _Noreturn void exit_now(int code)
{
    nc_gdox_shutdown();     /* a drive's disc given back (its state restored) */
    nc_net_stop();          /* kai: the engine lets this run's client go */
    saves_finish();         /* a savestate being written: whole first */
    nc_hle_save_caches();   /* the shaders built since their last write */
    paused_note();
#ifdef XBASED_UWP
    gv_run_state("closed");
    dash_save_wait();       /* the settings the in-game menu saved: written */
    /* one process for all (uwp.h): back to the dashboard is the app started
     * again with no game; closed (the console's Quit, xbased's Quit), the
     * session's note kept for the dashboard's next start (its time played) */
    fflush(NULL);
    if (!g_uwp_closed && !(code & 0x40000000) && gv_return()) {
        /* Game Vault started this game: back to it, not to xbased's dashboard */
        uwp_note_next(0, NULL, 30 * 24 * 3600);
        TerminateProcess(GetCurrentProcess(), (UINT)code);
    }
    if (!g_uwp_closed && code != DASH_EXIT_CLOSE && !(code & 0x40000000)) {
        uwp_restart(0, NULL);
    }
    uwp_note_next(0, NULL, 30 * 24 * 3600);
    TerminateProcess(GetCurrentProcess(), (UINT)code);
#endif
    const bool closing = g_frame && !(code & 0x40000000) && !g_frame_keep;
    if (closing) {
        nc_frame_close(g_frame, g_hand_to, code);    /* the session's end: the frame hands the screen back to the dashboard */
    }
    xs_wl_settle();
    fflush(NULL);
#ifdef _WIN32
    if (!closing) {
        give_foreground(!(code & 0x40000000));
    }
    TerminateProcess(GetCurrentProcess(), (UINT)code);
#endif
    _exit(code);
}

static void fatal_box(const char *title, const char *msg)
{
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title, msg, NULL);
}

static void hold_picture(char *path, size_t n);
static void wait_next_run(void *ev, void *proc);

/* The process again, with the same disc and options plus extra (minus any
 * earlier option of extra's name). hold: the next run shows this one's
 * picture until its first frame (a state loaded, a title relaunched),
 * otherwise black (what this one shows at the end of a transition). On
 * Windows the next run's window comes up under this one, held on top, and
 * this one goes once that one has drawn: no desktop, nor a window without
 * the keyboard, between the two. */
static void run_again(const char *extra, bool hold)
{
    pause_core(true);    /* the picture held is the last one */
    audio_pause(true);
    nc_hle_save_caches();   /* read by the next run */
    nc_gdox_shutdown();     /* a drive's disc given back before the next run opens it */
    nc_net_stop();          /* kai: the engine lets this run's client go (the next has its own) */
#ifdef XBASED_UWP
    /* the Xbox: the console's splash screen, plain black (the manifest's),
     * comes between the two runs whatever this one does; after it the
     * screen stays black until the title's first frame, as a game started
     * from the dashboard, not this run's picture back for a moment */
    hold = false;
#endif
    char hold_path[MAX_PATH + 32] = "";
    if (hold) {
        hold_picture(hold_path, sizeof(hold_path));
    }
    char cmd[8192];
    char exe[MAX_PATH];
    GetModuleFileNameA(NULL, exe, sizeof(exe));
    int n = snprintf(cmd, sizeof(cmd), "\"%s\" \"%s\"", exe, g_disc[0] ? g_disc : "none");
    const char *eq = extra ? strchr(extra, '=') : NULL;
    const size_t name_len = eq ? (size_t)(eq - extra) : extra ? strlen(extra) : 0;
    for (int i = 0; i < g_ncmdline && n < (int)sizeof(cmd) - 8; i++) {
        const char *a = g_cmdline[i];
        if (extra && !strncmp(a, extra, name_len) && (a[name_len] == '=' || a[name_len] == 0)) {
            continue;
        }
        if (!a[0] || !strcmp(a, "relaunch") || !strncmp(a, "loadstate=", 10)) {
            continue; /* one run's */
        }
        n += snprintf(cmd + n, sizeof(cmd) - (size_t)n, " \"%s\"", a);
    }
    if (extra) {
        n += snprintf(cmd + n, sizeof(cmd) - (size_t)n, " \"%s\"", extra);
    }
    nc_log("xbased-app", "running again: %s", cmd);
#if defined(XBASED_UWP)
    {
        /* the app started again with these (uwp.h) */
        SetEnvironmentVariableA("XBASED_HOLD", hold_path[0] ? hold_path : NULL);
        const char *av[MAX_ARGS + 4];
        int k = 0;
        av[k++] = g_disc[0] ? g_disc : "none";
        for (int i = 0; i < g_ncmdline && k < MAX_ARGS; i++) {
            const char *a = g_cmdline[i];
            if (extra && !strncmp(a, extra, name_len) && (a[name_len] == '=' || a[name_len] == 0)) {
                continue;
            }
            if (!a[0] || !strcmp(a, "relaunch") || !strncmp(a, "loadstate=", 10)) {
                continue;
            }
            av[k++] = a;
        }
        if (extra) {
            av[k++] = extra;
        }
        saves_finish();
        paused_note();
        dash_save_wait();
        uwp_restart(k, av);
        /* (refused: the note kept for the app's next start) */
        nc_log("xbased-app", "the app couldn't start again: it closes, the run left for its next start");
        fflush(NULL);
        TerminateProcess(GetCurrentProcess(), 0);
    }
#elif defined(_WIN32)
    SetEnvironmentVariableA("XBASED_HOLD", hold_path[0] ? hold_path : NULL);
    char ev_name[96];
    snprintf(ev_name, sizeof(ev_name), "Local\\xbased-ready-%lu-%llu", (unsigned long)GetCurrentProcessId(),
             (unsigned long long)GetTickCount64());
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, ev_name);
    SetEnvironmentVariableA("XBASED_READY", ev ? ev_name : NULL);
    char rect[64] = "";
    if (!g_frame && g_nw.sdl_window && !(SDL_GetWindowFlags(g_nw.sdl_window) & SDL_WINDOW_FULLSCREEN)) {
        int x = 0, y = 0, w = 0, h = 0;
        SDL_GetWindowPosition(g_nw.sdl_window, &x, &y);
        SDL_GetWindowSize(g_nw.sdl_window, &w, &h);
        snprintf(rect, sizeof(rect), "%d,%d,%d,%d", x, y, w, h);
    }
    SetEnvironmentVariableA("XBASED_RECT", rect[0] ? rect : NULL);
    if (g_nw.hwnd && !g_frame) {
        SetWindowPos((HWND)g_nw.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    PROCESS_INFORMATION pi;
    void *claim = xs_pass_on();     /* the game's claim on to the next run (win_session.h) */
    /* the next run held till this one lets go of the game's files: it
     * formats, overwrites and deletes them as the console's reboot left
     * them (nc_io_release, #740); not let go of before, for a run that
     * didn't start goes on with the game */
    const bool spawned = xb_spawn_flags(exe, cmd, g_exe_dir, &pi, claim, CREATE_SUSPENDED);
    xs_pass_done();
    if (spawned) {
        saves_finish();
        nc_io_release();
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        wait_next_run(ev, pi.hProcess);
        CloseHandle(pi.hProcess);
        /* the dashboard waits for this process: the new one's id in the
         * exit code (bit 30 set) lets it follow the game on (dash.c) */
        exit_now((int)(0x40000000u | (pi.dwProcessId & 0x3FFFFFFFu)));
    }
    if (g_nw.hwnd && !g_frame) {
        SetWindowPos((HWND)g_nw.hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
#else
    if (hold_path[0]) {
        setenv("XBASED_HOLD", hold_path, 1);
    } else {
        unsetenv("XBASED_HOLD");
    }
    /* this process becomes the new run (the same arguments as above) */
    char *argv[MAX_ARGS + 4];
    int k = 0;
    argv[k++] = exe;
    argv[k++] = g_disc[0] ? g_disc : (char *)"none";
    for (int i = 0; i < g_ncmdline; i++) {
        char *a = g_cmdline[i];
        if (extra && !strncmp(a, extra, name_len) && (a[name_len] == '=' || a[name_len] == 0)) {
            continue;
        }
        if (!a[0] || !strcmp(a, "relaunch") || !strncmp(a, "loadstate=", 10)) {
            continue;
        }
        argv[k++] = a;
    }
    if (extra) {
        argv[k++] = (char *)extra;
    }
    argv[k] = NULL;
    fflush(stderr);
    if (g_frame) {
        /* inside the frame: the next run a process of its own, its window
         * coming up under this one's, this one going once it has drawn
         * (it writes to the pipe); exec'ing this one dropped its window */
        int rp[2];
        if (pipe(rp) == 0) {
            char fd[16];
            snprintf(fd, sizeof(fd), "%d", rp[1]);
            setenv("XBASED_READY_FD", fd, 1);
            const pid_t pid = fork();
            if (pid == 0) {
                close(rp[0]);
                xs_pass_on();   /* the game's claim, on to the next run (win_session.h) */
                nc_frame_pass_on();
                execv(exe, argv);
                _exit(127);
            }
            close(rp[1]);
            unsetenv("XBASED_READY_FD");
            if (pid > 0) {
                wait_next_run((void *)(intptr_t)(rp[0] + 1), (void *)(intptr_t)pid);
                close(rp[0]);
                g_frame_keep = true;
                exit_now(0);
            }
            close(rp[0]);
        }
    }
    xs_wl_settle();     /* (exec drops the connection as an exit does) */
    xs_pass_on();
    nc_frame_pass_on();
    execv(exe, argv);
#endif
    exit_now(0);
}

/* ------------------------------------------------------------- the core */

static void *core_thread(void *arg)
{
    nc_win_thread_name("vcpu");
    nc_win_thread_priority(1);
    if (!nc_core_boot(&g_core, g_disc_fd)) {
        nc_log("xbased-app", "core: boot failed");
        if (!nc_hle_fatal()) {
            nc_hle_set_fatal(NC_FATAL_BOOT, "The game stopped while starting.");
        }
        SDL_SetAtomicInt(&g_core_state, -1);
        return NULL;
    }
    SDL_SetAtomicInt(&g_core_state, 1);
    nc_core_run(&g_core);
    nc_log("xbased-app", "core: stopped");
    nc_wheel_force_off();
    SDL_SetAtomicInt(&g_core_state, -1);
    return NULL;
}

/* ------------------------------------------------------------ the input */

/* Controllers by player: each one plugged in takes the first free port. */
static SDL_Gamepad *g_pads[4];
static uint16_t g_rumble[4][2];


/* Player p's gamepad: its device's (auto: the p-th plugged in, padK: the
 * K-th), NULL for the keyboard, none, or nothing plugged. */
static SDL_Gamepad *player_pad(int p)
{
    const int d = g_map.device[p];
    if (d < 0) {
        return NULL;
    }
    const int k = d == 0 ? p : d - 1;
    return k < 4 ? g_pads[k] : NULL;
}

/* Player p's wheel (#556): the k-th open one, -1 none. Its device's, or on
 * auto the wheels in turn for the players whose own slot has no gamepad
 * (one wheel alone: player 1's). */
static int player_wheel(int p)
{
    const int d = g_map.device[p];
    if (d > IM_DEV_WHEEL) {
        const int k = d - IM_DEV_WHEEL - 1;
        return k < wh_count() ? k : -1;
    }
    if (d != 0 || g_pads[p]) {
        return -1;
    }
    int k = 0;
    for (int q = 0; q < p; q++) {
        k += g_map.device[q] == 0 && !g_pads[q];
    }
    return k < wh_count() ? k : -1;
}

static unsigned g_pad_mask;         /* the players plugged in (pads_changed) */
static uint64_t g_replug_at[4];     /* a port pulled out till then: its kind changed */

/* The kind of controller each port shows the game, as its setting and its
 * device say. A port plugged in whose kind changes while the game runs is
 * pulled out a moment and plugged in again, as on the console, so the game
 * finds the new one (a title reads the kind as it finds a controller). */
static void kinds_update(void)
{
    for (int p = 0; p < 4; p++) {
        const int kind = im_kind_of(g_map.kind[p], g_map.kind_global[p], p, player_wheel(p) >= 0, g_title_id);
        if (nc_xid_set_kind((unsigned)p, kind) && (g_pad_mask >> p & 1) && SDL_GetAtomicInt(&g_core_state) == 1) {
            g_replug_at[p] = SDL_GetTicks() + 500;
        }
    }
}

static void pads_changed(void)
{
    kinds_update();
    const uint64_t now = SDL_GetTicks();
    unsigned mask = 0;
    bool out = false;
    for (int p = 0; p < 4; p++) {
        const int d = g_map.device[p];
        if (now < g_replug_at[p]) {
            out = true;     /* (pulled out a moment: its kind changed) */
            continue;
        }
        /* player 1 always (the keyboard, unless set to none); the others with a pad or a wheel */
        if (d != IM_DEV_NONE && (player_pad(p) || player_wheel(p) >= 0 || (p == 0 && d <= 0) || d == IM_DEV_KEYBOARD)) {
            mask |= 1u << p;
        }
    }
    g_pad_mask = mask;
    nc_dev_ohci_set_pads(mask || out ? mask : 1);
}

/* The ports pulled out for a kind's change plugged in again once their moment is over */
static void replug_tick(void)
{
    bool due = false;
    const uint64_t now = SDL_GetTicks();
    for (int p = 0; p < 4; p++) {
        if (g_replug_at[p] && now >= g_replug_at[p]) {
            g_replug_at[p] = 0;
            due = true;
        }
    }
    if (due) {
        pads_changed();
    }
}

/* A player's controller gone while the game runs (1-4, 0 none): the menu
 * opens with a notice and the game waits (pad.dcpause, #400) */
static int g_dc_player;

/* A wheel plugged in or out (#556): the list's, and a player's gone opens
 * the menu as a gamepad's does */
static void wheels_changed(void)
{
    int had[4];
    for (int p = 0; p < 4; p++) {
        had[p] = player_wheel(p) >= 0 ? (int)SDL_GetJoystickID(wh_joystick(player_wheel(p))) : 0;
    }
    if (!wh_sync()) {
        return;
    }
    for (int p = 0; p < 4 && !g_dc_player; p++) {
        bool still = false;
        for (int k = 0; had[p] && k < wh_count(); k++) {
            still |= (int)SDL_GetJoystickID(wh_joystick(k)) == had[p];
        }
        if (had[p] && !still) {
            g_dc_player = p + 1;
        }
    }
    pads_changed();
}

static void pad_added(SDL_JoystickID id)
{
    if (wh_is_wheel(id)) {
        return;     /* a wheel SDL has a gamepad mapping for: read as a wheel (wheels_changed) */
    }
    for (unsigned i = 0; i < 4; i++) {
        if (g_pads[i] && SDL_GetGamepadID(g_pads[i]) == id) {
            return;
        }
    }
    for (unsigned i = 0; i < 4; i++) {
        if (!g_pads[i]) {
            g_pads[i] = SDL_OpenGamepad(id);
            nc_log("xbased-app", "controller for player %u: %s", i + 1,
                   g_pads[i] ? SDL_GetGamepadName(g_pads[i]) : SDL_GetError());
            pads_changed();
            return;
        }
    }
}

/* A joystick SDL has no gamepad mapping for (the generic DirectInput pads):
 * the usual layout of those (buttons 0-3 the face buttons, 4-5 the
 * shoulders, 6-7 the triggers, 8-9 Back and Start, 10-11 the sticks'
 * clicks, the hat the d-pad, axes 0-1 and 2-3 the sticks), so it becomes a
 * gamepad. gamecontrollerdb.txt beside the executable, if there, has the
 * right one for many more. */
/* Not a controller though it comes up as a joystick: a keyboard's or mouse's
 * extra interfaces (System Control, Consumer Control, a knob), touchpads,
 * pen tablets; or a device with too few buttons for a pad. Given the generic
 * layout, a Keychron keyboard's System Control took player 2, its resting
 * axis held a direction, and the Tony Hawk games, which read every port,
 * turned their menus by themselves (#581). */
static bool not_a_controller(SDL_JoystickID id, const char *name)
{
    static const char *const words[] = {"keyboard", "mouse", "system control", "consumer control",
                                        "touchpad", "trackpad", "wacom", "stylus"};
    char low[128];
    size_t n = 0;
    for (; name && name[n] && n + 1 < sizeof(low); n++) {
        low[n] = (char)tolower((unsigned char)name[n]);
    }
    low[n] = 0;
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (strstr(low, words[i])) {
            return true;
        }
    }
    SDL_Joystick *j = SDL_OpenJoystick(id);
    if (!j) {
        return true;
    }
    const int buttons = SDL_GetNumJoystickButtons(j);
    const int axes = SDL_GetNumJoystickAxes(j);
    const int hats = SDL_GetNumJoystickHats(j);
    SDL_CloseJoystick(j);
    /* (a dance mat or an arcade panel: its directions buttons too, 8 and more) */
    return buttons < 4 || (axes < 2 && hats < 1 && buttons < 8);
}

static void joystick_added(SDL_JoystickID id)
{
    if (wh_is_wheel(id)) {
        wheels_changed();   /* a wheel: read raw, never the generic gamepad layout (#556) */
        return;
    }
    if (SDL_IsGamepad(id)) {
        return;
    }
    char guid[64];
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), guid, sizeof(guid));
    const char *name = SDL_GetJoystickNameForID(id);
    if (not_a_controller(id, name)) {
        nc_log("xbased-app", "joystick \"%s\" (%s) left out: not a controller", name ? name : "?", guid);
        return;
    }
    char map[512];
    snprintf(map, sizeof(map),
             "%s,%s,a:b0,b:b1,x:b2,y:b3,leftshoulder:b4,rightshoulder:b5,lefttrigger:b6,righttrigger:b7,"
             "back:b8,start:b9,leftstick:b10,rightstick:b11,dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8,"
             "leftx:a0,lefty:a1,rightx:a2,righty:a3,",
             guid, name ? name : "Joystick");
    nc_log("xbased-app", "joystick without a gamepad mapping: \"%s\" (%s); the generic layout given", name ? name : "?",
           guid);
    SDL_AddGamepadMapping(map); /* a gamepad now: SDL_EVENT_GAMEPAD_ADDED follows */
}

static void pad_removed(SDL_JoystickID id)
{
    for (unsigned i = 0; i < 4; i++) {
        if (g_pads[i] && SDL_GetGamepadID(g_pads[i]) == id) {
            for (int p = 0; p < 4 && !g_dc_player; p++) {
                if (player_pad(p) == g_pads[i]) {
                    g_dc_player = p + 1;
                }
            }
            SDL_CloseGamepad(g_pads[i]);
            g_pads[i] = NULL;
            nc_log("xbased-app", "player %u's controller unplugged", i + 1);
            pads_changed();
        }
    }
}

/* The controllers as they are now: the in-game menu's own loop takes the
 * events of the ones plugged in or out while it is up, which the game never
 * saw (one connected again there stayed out of the game). */
static void pads_resync(void)
{
    for (unsigned i = 0; i < 4; i++) {
        if (g_pads[i] && !SDL_GamepadConnected(g_pads[i])) {
            SDL_CloseGamepad(g_pads[i]);
            g_pads[i] = NULL;
            nc_log("xbased-app", "player %u's controller unplugged", i + 1);
        }
    }
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int k = 0; ids && k < n; k++) {
        pad_added(ids[k]);      /* (ones already in keep their place) */
    }
    SDL_free(ids);
    wh_sync();
    pads_changed();
}

/* Keys a shortcut with Ctrl or Alt took: the game doesn't see them until
 * they're let go (Ctrl+1 a shortcut, 1 the left trigger) */
static bool g_hk_eaten[SDL_SCANCODE_COUNT];
static bool g_hk_any_eaten;
/* Gamepads whose Guide button is held: the shortcuts' layer, the game
 * seeing that pad let go meanwhile (Guide + A no A in the game) */
static bool pad_guide_held(SDL_Gamepad *pad)
{
    return pad && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_GUIDE);
}

/* The pad whose Back + button shortcut went: let go for the game until
 * Back and that button are both up (Back + X no X in the game, even with
 * Back let go first) */
static SDL_Gamepad *g_back_pad;
static int g_back_btn;

static bool pad_in_shortcut(SDL_Gamepad *pad)
{
    if (!pad) {
        return false;
    }
    if (pad == g_back_pad) {
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK) ||
            SDL_GetGamepadButton(pad, (SDL_GamepadButton)im_face(g_back_btn))) {
            return true;
        }
        g_back_pad = NULL;
    }
    return pad_guide_held(pad);
}

/* The run's window in front. Inside the session's frame (Windows) its focus
 * events don't come: the frame is the window activated, the run's a child
 * of it, so the window in front is asked (#592; "Mute in background" never
 * muted there). On its own, or X11's frame, SDL's events say. */
static bool g_front = true;

static bool run_front(bool focused)
{
#if defined(_WIN32) && !defined(XBASED_UWP)
    if (g_frame && g_nw.hwnd) {
        const HWND fg = GetForegroundWindow(), c = (HWND)g_nw.hwnd;
        return fg && (fg == (HWND)g_frame || fg == c || IsChild(fg, c));
    }
#endif
    return focused;
}

#if defined(_WIN32) && !defined(XBASED_UWP)
static bool menu_front(void)    /* (the in-game menu's, dash_set_front_hook) */
{
    return run_front(true);
}
#endif

/* ---- the Steel Battalion controller's panel on the screen (#373) ---- */

/* Its button (Back on a gamepad) opens it over the game, which goes on: a
 * frame moves over its controls with the d-pad or the stick (the arrows),
 * A presses the one framed (Enter), B, Back or its button again closes it
 * (Backspace). Lit as the game lights the controller's. The gamepad and
 * the keys work the panel alone while it's open, and after it closes till
 * what closed it is let go (B is a weapon in the game). */
static struct {
    bool open, settle;
    int player;
    int sel;                /* the box framed (sbc_box) */
    int rdx, rdy;           /* the direction held, repeating at rep_at */
    uint64_t rep_at;
    bool a_was, b_was, p_was;
} g_sbp = {.sel = -1};

static void sbp_close(void)
{
    g_sbp.open = false;
    g_sbp.settle = true;
}

/* the panel's own controls held */
typedef struct {
    int dx, dy;
    bool a, b, panel;
} SbpKeys;

static SbpKeys sbp_keys(int p, SDL_Gamepad *pad, const bool *keys, bool mouse)
{
    const Sint16 lx = pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX) : 0;
    const Sint16 ly = pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY) : 0;
    const bool up = (pad && (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_UP) || ly < -20000)) ||
                    (keys && keys[SDL_SCANCODE_UP]);
    const bool down = (pad && (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_DOWN) || ly > 20000)) ||
                      (keys && keys[SDL_SCANCODE_DOWN]);
    const bool left = (pad && (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT) || lx < -20000)) ||
                      (keys && keys[SDL_SCANCODE_LEFT]);
    const bool right = (pad && (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || lx > 20000)) ||
                       (keys && keys[SDL_SCANCODE_RIGHT]);
    const bool a = (pad && SDL_GetGamepadButton(pad, (SDL_GamepadButton)im_face(SDL_GAMEPAD_BUTTON_SOUTH))) ||
                   (keys && keys[SDL_SCANCODE_RETURN]);
    const bool b = (pad && (SDL_GetGamepadButton(pad, (SDL_GamepadButton)im_face(SDL_GAMEPAD_BUTTON_EAST)) ||
                            SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK))) ||
                   (keys && keys[SDL_SCANCODE_BACKSPACE]);
    return (SbpKeys){right - left, down - up, a, b, im_sbc_held(&g_map, p, keys, pad, mouse, ISB_PANEL)};
}

/* the panel's inputs this frame: the input pressed (bit ISB_*), 0 none */
static uint64_t sbp_input(int p, SDL_Gamepad *pad, const bool *keys, bool mouse)
{
    const SbpKeys k = sbp_keys(p, pad, keys, mouse);
    const int dx = k.dx, dy = k.dy;
    const uint64_t now = SDL_GetTicks();
    if ((dx || dy) && ((dx != g_sbp.rdx || dy != g_sbp.rdy) || now >= g_sbp.rep_at)) {
        const bool first = dx != g_sbp.rdx || dy != g_sbp.rdy;
        g_sbp.sel = dx ? sbc_box_move(g_sbp.sel, dx, 0) : sbc_box_move(g_sbp.sel, 0, dy);
        g_sbp.rep_at = now + (first ? 450 : 110);
    }
    g_sbp.rdx = dx;
    g_sbp.rdy = dy;
    if ((k.b && !g_sbp.b_was) || (k.panel && !g_sbp.p_was)) {
        sbp_close();
    }
    g_sbp.b_was = k.b;
    g_sbp.p_was = k.panel;
    const bool a = k.a;
    const SbcBox *box = sbc_box(g_sbp.sel);
    uint64_t press = 0;
    if (a && box) {
        if (box->input == ISB_PANEL) {
            if (!g_sbp.a_was) {
                sbp_close();
            }
        } else if (g_sbp.open) {
            press = 1ull << box->input;
        }
    }
    g_sbp.a_was = a;
    return press;
}

/* Player p's Steel Battalion controller: its state from their devices, and
 * the panel on the screen */
static void sbc_update(int p, const bool *keys, SDL_Gamepad *pad, bool mouse)
{
    uint8_t sw, tuner;
    int8_t gear;
    if (nc_sbc_restored((unsigned)p, &sw, &gear, &tuner)) {
        im_sbc_seed(p, sw, gear, tuner);    /* (a state loaded: where it had them) */
    }
    bool quiet = false;     /* the gamepad and keys the panel's */
    uint64_t extra = 0;
    if (g_sbp.player == p && g_sbp.open) {
        extra = sbp_input(p, pad, keys, mouse);
        quiet = true;
    } else if (g_sbp.player == p && g_sbp.settle) {
        const SbpKeys k = sbp_keys(p, pad, keys, mouse);
        quiet = k.dx || k.dy || k.a || k.b || k.panel;
        g_sbp.settle = quiet;
    }
    NcSbcState st;
    uint64_t down;
    im_read_sbc(&g_map, p, quiet ? NULL : keys, quiet ? NULL : pad, mouse, extra, &st, &down);
    static uint64_t was[4];
    if (!quiet && !g_sbp.open && ((down & ~was[p]) >> ISB_PANEL & 1)) {
        g_sbp.open = true;
        g_sbp.settle = false;
        g_sbp.player = p;
        g_sbp.a_was = g_sbp.b_was = g_sbp.p_was = true;   /* (the press that opened it) */
        g_sbp.rdx = g_sbp.rdy = 0;
        if (g_sbp.sel < 0) {
            g_sbp.sel = sbc_box_of(ISB_HATCH);
        }
    }
    was[p] = down;
    nc_sbc_set((unsigned)p, &st);
}

/* ------------------------------------------------------------ the light gun */

/* A port showing a light gun: where it points, and its inputs as bound
 * (gun.pN, im_gun_inputs). The keyboard and mouse's player aims with the
 * mouse, at the very spot of the frame under the pointer (its sight there
 * instead of the pointer); the sight's inputs (a gamepad's right stick, I J
 * K L) move it instead. Whichever of the two moved last aims. By default
 * the mouse's left button or RT is the trigger, its right one or LT a shot
 * off the screen (a reload). The sights are drawn over the game
 * (gun_sights), a ring in the player's colour. */
static SDL_Window *g_play_win;   /* the game's (ptr_hide) */
static struct {
    float mx, my;           /* the pointer over the game's window (its own coordinates); mx < 0 none */
    bool moved;             /* it moved since the last update */
    uint32_t buttons;       /* the mouse's buttons down there (SDL_BUTTON_MASK) */
    uint64_t shot[6];       /* a click's press held for the game till then (ns), by button: a quick
                             * click's down and up in one loop would be no shot at all */
    bool mouse;             /* a gun follows the mouse now (gun_pointer) */
    int mp;                 /* its port (gun_sights) */
    bool stick[4];          /* each port's gun aimed with a gamepad's sight now */
    bool off[4];            /* pointed off the screen */
    float sx[4], sy[4];     /* that sight, -1..1 across the frame (y down) */
    float push[4];          /* the sight's push at the last update (a push past a third takes the aim) */
    bool reload[4];         /* the reload held at the last update */
    uint64_t off_from[4], off_until[4];     /* its last press (ns), and its shot off the screen held till then */
    uint64_t at[4];         /* its last update (ns): none 0 (gun_sights) */
} g_gun = {.mx = -1.0f, .my = -1.0f};
#ifdef XBASED_DEVCTL
static struct {
    bool on;
    float x, y;             /* (dev control) player 1's gun's aim, -1..1 on the frame */
    uint32_t buttons;
} g_dev_gun;
#endif

/* the pointer's spot on the whole frame, -1..1 each way (y down), past
 * that over the bars beside it: false none (not over the window) */
static bool gun_mouse_xy(float *x, float *y)
{
    float w = 0, h = 0;
    if (g_frame && g_frame_hidden && hle_present_remote()) {
        uint32_t cw = 0, ch = 0;
        hle_present_remote_size(&cw, &ch);
        w = (float)cw;
        h = (float)ch;
    } else if (g_play_win) {
        int iw = 0, ih = 0;
        SDL_GetWindowSize(g_play_win, &iw, &ih);
        w = (float)iw;
        h = (float)ih;
    }
    if (g_gun.mx < 0 || w <= 0 || h <= 0) {
        return false;
    }
    float r[4];
    hle_present_frame_rect(r);
    if (r[2] <= r[0] || r[3] <= r[1]) {
        return false;
    }
    *x = ((g_gun.mx + 0.5f) / w * 2.0f - 1.0f - r[0]) / (r[2] - r[0]) * 2.0f - 1.0f;
    *y = ((g_gun.my + 0.5f) / h * 2.0f - 1.0f - r[1]) / (r[3] - r[1]) * 2.0f - 1.0f;
    return true;
}

/* ... on the frame: false off it */
static bool gun_mouse_at(float *x, float *y)
{
    return gun_mouse_xy(x, y) && *x >= -1.0f && *x <= 1.0f && *y >= -1.0f && *y <= 1.0f;
}

/* No pointer while the mouse aims, its sight instead (the run's own
 * window, or the session's frame through frame_mouse_pump); xbased's arrow
 * again after, hidden till the mouse moves */
static void gun_pointer(bool on)
{
    if (on == g_gun.mouse) {
        return;
    }
    g_gun.mouse = on;
#ifndef XBASED_UWP
    if (!on) {
        ptr_install(g_play_win);
    }
    SDL_HideCursor();
#endif
}

/* s: the port's report, made from the gun's inputs as bound. keys and
 * mouse: the keyboard and mouse's player's; pad: its gamepad (a port with
 * neither keys nor a gamepad has no sight of its own to move: the mouse's,
 * while the window is in front, or none) */
static void gun_update(int p, NcPadState *s, const bool *keys, SDL_Gamepad *pad, bool mouse)
{
    const uint64_t now = SDL_GetTicksNS();
    const float dt = g_gun.at[p] ? fminf((float)(now - g_gun.at[p]) / 1e9f, 0.1f) : 0.0f;
    /* the mouse's buttons down for it (a quick click's press kept a few frames) */
    uint32_t mb = 0;
    if (mouse) {
        mb = g_gun.buttons;
        for (int b = 1; b <= 5; b++) {
            if (now < g_gun.shot[b]) {
                mb |= SDL_BUTTON_MASK(b);
            }
        }
    }
#ifdef XBASED_DEVCTL
    if (p == 0 && g_dev_gun.on) {
        mb = g_dev_gun.buttons;         /* (dev control) the mouse's, without the real one */
    }
#endif
    float v[IG_INPUTS];
    im_gun_inputs(&g_map, p, keys, pad, mb, v);
#ifdef XBASED_DEVCTL
    if (p == 0 && g_dev_gun.on) {
        /* (dev control) 0x100 its Start, 0x200 its Back, 0x400 white, 0x800 black */
        v[IG_START] = g_dev_gun.buttons & 0x100 ? 1.0f : v[IG_START];
        v[IG_BACK] = g_dev_gun.buttons & 0x200 ? 1.0f : v[IG_BACK];
        v[IG_WHITE] = g_dev_gun.buttons & 0x400 ? 1.0f : v[IG_WHITE];
        v[IG_BLACK] = g_dev_gun.buttons & 0x800 ? 1.0f : v[IG_BLACK];
    }
#endif
    /* the sight's inputs move it: slow near the middle for aiming, across
     * the screen in about half a second pushed all the way */
    const float vx = v[IG_AIM_RIGHT] - v[IG_AIM_LEFT], vy = v[IG_AIM_DOWN] - v[IG_AIM_UP];
    const float m = fminf(1.0f, sqrtf(vx * vx + vy * vy));
    const bool aims = pad != NULL || keys != NULL;
    /* pushed past a third just now, not resting there (a stick or an axis
     * held off its middle takes the aim from the mouse once, not each time) */
    const bool pushed = m > 0.3f && g_gun.at[p] && g_gun.push[p] <= 0.3f;
    g_gun.push[p] = m;
    g_gun.at[p] = now;
    float x = 0.0f, y = 0.0f;
    bool at_mouse = mouse && gun_mouse_at(&x, &y);
    if (!aims) {
        g_gun.stick[p] = false;
    } else if (!mouse) {
        g_gun.stick[p] = true;
    } else if (g_gun.moved && g_gun.mx >= 0) {
        g_gun.stick[p] = false;
    } else if (pushed && !g_gun.stick[p]) {
        g_gun.stick[p] = true;
        if (at_mouse) {
            g_gun.sx[p] = x;        /* from where the mouse was */
            g_gun.sy[p] = y;
        }
    }
    /* the reload: a shot off the screen, as a hand makes it, the gun pointed
     * away first and the trigger pulled a moment after (a game reads where
     * it points before the pull: both at once would be a shot at the
     * screen), long enough for a quick tap's to reach the game */
    const bool rl = v[IG_RELOAD] > 0.5f;
    if (rl && !g_gun.reload[p]) {
        g_gun.off_from[p] = now;
        g_gun.off_until[p] = now + 150000000u;
    }
    g_gun.reload[p] = rl;
    const bool off = rl || now < g_gun.off_until[p];
    const bool fire = v[IG_TRIGGER] > 0.5f || (off && now - g_gun.off_from[p] >= 30000000u);
#ifdef XBASED_DEVCTL
    if (p == 0 && g_dev_gun.on) {
        g_gun.stick[p] = false;         /* (dev control) aimed as the mouse over the frame */
        x = g_dev_gun.x;
        y = g_dev_gun.y;
        at_mouse = fabsf(x) <= 1.0f && fabsf(y) <= 1.0f;
    }
#endif
    bool on;
    if (g_gun.stick[p]) {
        if (m > 0.1f) {
            const float k = 4.0f * m;
            g_gun.sx[p] = fmaxf(-1.0f, fminf(1.0f, g_gun.sx[p] + vx * k * dt));
            g_gun.sy[p] = fmaxf(-1.0f, fminf(1.0f, g_gun.sy[p] + vy * k * dt));
        }
        x = g_gun.sx[p];
        y = g_gun.sy[p];
        on = true;
    } else {
        on = at_mouse;
    }
    on = on && !off;
    g_gun.off[p] = off;
    memset(s, 0, sizeof(*s));
    s->analog[0] = fire ? 0xFF : 0;     /* a gun's trigger is its A (the XDK's XINPUT_GAMEPAD) */
    static const int k_an[5] = {IG_B, IG_X, IG_Y, IG_BLACK, IG_WHITE};
    for (int i = 0; i < 5; i++) {
        s->analog[1 + i] = (uint8_t)lrintf(fminf(1.0f, v[k_an[i]]) * 255.0f);
    }
    static const struct {
        int in;
        uint16_t bit;
    } k_bit[6] = {{IG_UP, NC_PAD_DPAD_UP},   {IG_DOWN, NC_PAD_DPAD_DOWN}, {IG_LEFT, NC_PAD_DPAD_LEFT},
                  {IG_RIGHT, NC_PAD_DPAD_RIGHT}, {IG_START, NC_PAD_START},     {IG_BACK, NC_PAD_BACK}};
    for (int i = 0; i < 6; i++) {
        if (v[k_bit[i].in] > 0.5f) {
            s->buttons |= k_bit[i].bit;
        }
    }
    /* its thumbstick (sThumbRX, RY), as the left stick's settings have a stick */
    float tx, ty;
    im_stick(v[IG_TRIGHT] - v[IG_TLEFT], v[IG_TUP] - v[IG_TDOWN], g_map.deadzone[0], g_map.stick_antidz[0],
             g_map.stick_range[0], g_map.stick_round[0], &tx, &ty);
    s->rx = (int16_t)lrintf(fmaxf(-1.0f, fminf(1.0f, tx)) * 32767.0f);
    s->ry = (int16_t)lrintf(fmaxf(-1.0f, fminf(1.0f, ty)) * 32767.0f);
    if (on) {
        s->buttons |= NC_PAD_GUN_ONSCREEN;
        s->lx = (int16_t)lrintf(x * 32767.0f);
        s->ly = (int16_t)lrintf(-y * 32767.0f);
        if (!s->lx && !s->ly) {
            s->lx = 1;          /* 0,0 is also a gun's "off the screen" */
        }
    }
}

/* The guns' sights over the game (overlay_tick): a ring in the player's
 * colour, fainter off the screen; the mouse's where it is as this is drawn */
static bool gun_sights(bool draw)
{
    /* green, red, yellow and blue, players 1 to 4 */
    static const UiColor k_col[4] = {
        {0x50, 0xE0, 0x50, 0xFF}, {0xF0, 0x40, 0x30, 0xFF}, {0xF8, 0xD0, 0x30, 0xFF}, {0x40, 0x90, 0xFF, 0xFF}};
    const uint64_t now = SDL_GetTicksNS();
    float r[4];
    hle_present_frame_rect(r);
    bool any = false;
    for (int p = 0; p < 4; p++) {
        /* (a port the game has: plugged in) */
        if (!(g_pad_mask >> p & 1) || !g_gun.at[p] || now - g_gun.at[p] > 200000000u || r[2] <= r[0]) {
            continue;
        }
        if (g_map.gun_sight < (g_gun.stick[p] ? 1 : 2)) {
            continue;   /* (none, or the mouse's hidden: a real gun working as one) */
        }
        float x = g_gun.sx[p], y = g_gun.sy[p];
        bool off = g_gun.off[p];
        if (!g_gun.stick[p]) {
            if (!g_gun.mouse || g_gun.mp != p || !gun_mouse_xy(&x, &y)) {
                continue;
            }
            off |= x < -1.0f || x > 1.0f || y < -1.0f || y > 1.0f;  /* (over the bars beside the frame) */
        }
        any = true;
        if (!draw) {
            continue;
        }
        const float cx = ((r[0] + (x + 1.0f) * 0.5f * (r[2] - r[0])) + 1.0f) * 0.5f * ui_w();
        const float cy = ((r[1] + (y + 1.0f) * 0.5f * (r[3] - r[1])) + 1.0f) * 0.5f * ui_h();
        const float rad = fmaxf(9.0f, ui_h() * 0.018f), t = fmaxf(1.5f, rad * 0.16f);
        const UiColor c = ui_alpha(k_col[p], off ? 0.35f : 0.95f);
        const UiColor dark = {0, 0, 0, (uint8_t)(off ? 50 : 140)};
        ui_ring(cx, cy, rad, rad, 0, t + 2.0f, dark);
        ui_ring(cx, cy, rad, rad, 0, t, c);
        ui_rect(cx - rad * 1.6f, cy - t / 2, rad * 0.9f, t, c);
        ui_rect(cx + rad * 0.7f, cy - t / 2, rad * 0.9f, t, c);
        ui_rect(cx - t / 2, cy - rad * 1.6f, t, rad * 0.9f, c);
        ui_rect(cx - t / 2, cy + rad * 0.7f, t, rad * 0.9f, c);
        ui_circle(cx, cy, t * 0.8f, c);
    }
    return any;
}

/* ------------------------------------------------------------ an arcade's cabinet */

/* The cabinet's Test or Service button the in-game menu pressed, or the
 * two: held a third of a second once the game runs again, long enough for
 * the game's reads of its I/O board to see it */
static struct {
    bool on;
    uint64_t until;     /* ns */
} g_cab;

static void cabinet_press(int act)
{
    g_cab.on = true;
    g_cab.until = SDL_GetTicksNS() + 330000000ull;
    if (act != DASH_INGAME_SERVICE) {
        nc_jvs_set_test(true);
    }
    if (act != DASH_INGAME_TEST) {
        nc_jvs_set_service(true);
    }
}

void nc_win_cabinet_press(bool test)
{
    cabinet_press(test ? DASH_INGAME_TEST : DASH_INGAME_SERVICE);
}

/* The cabinet's buttons on shortcuts of their own (IM_HK_TEST,
 * IM_HK_SERVICE): down while the key or the controller's button is, a
 * tenth of a second at least (a tap the game's reads of its I/O board still
 * see), so a test menu's thirty presses are thirty */
static struct {
    bool held, down;
    uint64_t until;     /* ns: the shortest press's end */
} g_cab_key[2];         /* Test, Service */

static void cabinet_line(int which, bool down)
{
    if (which) {
        nc_jvs_set_service(down);
    } else {
        nc_jvs_set_test(down);
    }
}

static void cabinet_key(int which, bool down)
{
    if (down) {
        g_cab_key[which].held = g_cab_key[which].down = true;
        g_cab_key[which].until = SDL_GetTicksNS() + 100000000ull;
        cabinet_line(which, true);
    } else {
        g_cab_key[which].down = false;
    }
}

/* Player 1's card, as the in-game menu's row says: put in the reader's slot
 * (the game takes it when it wants one), or out of it and the machine */
static void card_toggle(void)
{
    if (nc_card_inside()) {
        nc_card_remove();
    } else {
        nc_card_insert();
    }
}

void nc_win_card_toggle(void)
{
    card_toggle();
}

static void cabinet_tick(void)
{
    const uint64_t now = SDL_GetTicksNS();
    if (g_cab.on && now >= g_cab.until) {
        for (int i = 0; i < 2; i++) {
            if (!g_cab_key[i].held) {
                cabinet_line(i, false);
            }
        }
        g_cab.on = false;
    }
    for (int i = 0; i < 2; i++) {
        if (g_cab_key[i].held && !g_cab_key[i].down && now >= g_cab_key[i].until) {
            g_cab_key[i].held = false;
            if (!g_cab.on) {
                cabinet_line(i, false);
            }
        }
    }
}

static void update_pads(bool focused)
{
    replug_tick();
    cabinet_tick();
    const bool *keys = SDL_GetKeyboardState(NULL);
    static bool kept[SDL_SCANCODE_COUNT];
    if (g_hk_any_eaten) {
        memcpy(kept, keys, sizeof(kept));
        bool any = false;
        for (int i = 0; i < SDL_SCANCODE_COUNT; i++) {
            if (g_hk_eaten[i] && !keys[i]) {
                g_hk_eaten[i] = false;      /* let go */
            }
            if (g_hk_eaten[i]) {
                kept[i] = false;
                any = true;
            }
        }
        g_hk_any_eaten = any;
        keys = kept;
    }
    /* the controllers another program's while the window is behind it,
     * when asked (pad.bgignore, #592): the game's at rest, no rumble */
    const bool pads = g_front || !g_map.bg_ignore;
    bool sbc_seen = false, mouse_gun = false;
    int forced_wk = -1;     /* the wheel a Chihiro game's motor drives */
    for (unsigned i = 0; i < 4; i++) {
        NcPadState s;
        memset(&s, 0, sizeof(s));
        SDL_Gamepad *pad = pads ? player_pad((int)i) : NULL;
        /* the keyboard: player 1 on auto, any player set to it */
        const bool kb = focused && (g_map.device[i] == -1 || (i == 0 && g_map.device[i] == 0));
        ImPad m;
        im_mouse_buttons(g_mbuttons, g_mgrab);
        /* a wheel, or the port showing one: the wheel's inputs (#556) */
        const int wk = pads ? player_wheel((int)i) : -1;
        const int kind = im_kind_of(g_map.kind[i], g_map.kind_global[i], (int)i, wk >= 0, g_title_id);
        if (kind == IM_KIND_SBC) {
            /* the Steel Battalion controller (#373) */
            sbc_seen |= g_sbp.player == (int)i;
            sbc_update((int)i, kb ? keys : NULL, pad_in_shortcut(pad) ? NULL : pad, kb && i == 0 && g_mgrab);
            continue;
        }
        if (kind == IM_KIND_GUN) {
            /* a light gun: its own inputs */
            gun_update((int)i, &s, kb ? keys : NULL, pad_in_shortcut(pad) ? NULL : pad, kb);
            if (i == 0) {
                nc_auto_pad(&s);
            }
            if (kb && g_gun.mx >= 0 && !g_gun.stick[i] && !mouse_gun) {
                mouse_gun = true;
                g_gun.mp = (int)i;
            }
        } else {
            if (wk >= 0 || kind == IM_KIND_WHEEL) {
                im_read_wheel(&g_map, (int)i, wk, kb ? keys : NULL, pad_in_shortcut(pad) ? NULL : pad,
                              kb && i == 0 && g_mgrab, &m);
            } else {
                im_read_mouse(&g_map, (int)i, kb ? keys : NULL, pad_in_shortcut(pad) ? NULL : pad,
                              kb && i == 0 && g_mgrab, &m);
            }
            s.buttons = m.buttons;
            memcpy(s.analog, m.analog, sizeof(s.analog));
            s.lx = m.lx;
            s.ly = m.ly;
            s.rx = m.rx;
            s.ry = m.ry;
            if (i == 0) {
                nc_auto_pad(&s);
#ifdef XBASED_UWP
                gv_remote_pad(&s);   /* Game Vault's remote play: the phone's controller as player 1's too */
#endif
            }
            /* toggled and held buttons (#543), on what the game would get */
            m.buttons = s.buttons;
            memcpy(m.analog, s.analog, sizeof(m.analog));
            im_apply_modes(&g_map, (int)i, &m, SDL_GetTicks());
            s.buttons = m.buttons;
            memcpy(s.analog, m.analog, sizeof(s.analog));
        }
        nc_pad_set(i, &s);
        uint16_t l = 0, r = 0;
        nc_pad_rumble(i, &l, &r);
        l = pads ? im_rumble(&g_map, l) : 0;   /* at the strength set (#543) */
        r = pads ? im_rumble(&g_map, r) : 0;
        /* player 1's wheel with force feedback: a Chihiro game's motor
         * turns it, at the rumble's strength (its shakes come with it) */
        bool forced = false;
        if (i == 0 && wk >= 0) {
            NcWheelForce f;
            nc_wheel_force(&f);
            const float gain = (float)im_rumble(&g_map, 32768) / 32768.0f;
            forced = wh_force(wk, f.on && gain > 0 ? &f : NULL, gain);
            forced_wk = forced ? wk : -1;
        }
        SDL_Gamepad *rp = pad ? pad : player_pad((int)i);
        if ((rp || (wk >= 0 && !forced)) && (l != g_rumble[i][0] || r != g_rumble[i][1])) {
            if (rp) {
                SDL_RumbleGamepad(rp, l, r, l || r ? 1000 : 0);
            } else {
                SDL_RumbleJoystick(wh_joystick(wk), l, r, l || r ? 1000 : 0);    /* (a wheel that has it) */
            }
            g_rumble[i][0] = l;
            g_rumble[i][1] = r;
        }
    }
    for (int k = 0; k < wh_count(); k++) {
        if (k != forced_wk) {
            wh_force(k, NULL, 0);   /* (at rest: not player 1's, the game's motor stopped) */
        }
    }
    if (!sbc_seen) {
        g_sbp.open = g_sbp.settle = false;  /* (its port isn't one any more) */
    }
    gun_pointer(mouse_gun);
    g_gun.moved = false;
}

/* ------------------------------------------------------------ states */

/* states\<TITLE ID>.<version>\slot<N>.hxs, its picture slot<N>.jpg beside (.bmp from
 * before 1.0.105) */
static void state_path(int slot, char *out, size_t n)
{
    char dir[MAX_PATH + 64];
    snprintf(dir, sizeof(dir), "%sstates", g_data_dir);
    mkdir(dir, 0775);
    snprintf(dir, sizeof(dir), "%sstates/%s", g_data_dir, g_key);
    mkdir(dir, 0775);
    snprintf(out, n, "%s/slot%d.hxs", dir, slot);
}

/* The save runs on a thread of its own: it
 * waits for the GPU to park at a frame, which the window's thread presents
 * meanwhile (from that thread, it waited on itself). */
static SDL_AtomicInt g_saving;
static SDL_AtomicInt g_saved_slot;  /* for the notice: slot + 1, or -1 not now (overlay_tick) */
static void notice(const char *text, const char *after_file);

static void *save_thread(void *arg)
{
    const int slot = (int)(intptr_t)arg;
    char path[MAX_PATH * 2];
    state_path(slot, path, sizeof(path));
    /* the state taken with the game held, then (the game going on) its
     * picture asked for at once, the frame it was taken at still on the
     * screen, and the file written (#401: the write held the game too) */
    const char *err = nc_state_save_begin(path);
    char pic[MAX_PATH * 2];
    if (!err) {
        /* its picture: the frame shown, the dashboard's thumbnail */
        snprintf(pic, sizeof(pic), "%.*s.bmp", (int)(strlen(path) - 4), path);
        remove(pic);                        /* (an older one's picture) */
        snprintf(pic, sizeof(pic), "%.*s.jpg", (int)(strlen(path) - 4), path);
        remove(pic);
        hle_present_shot(pic);
        err = nc_state_save_finish();
    }
    nc_log("xbased-app", "savestate %d: %s", slot, err ? err : "saved");
    if (!err) {
        /* the notice after the picture: not in it */
        for (int i = 0; i < 100 && GetFileAttributesA(pic) == INVALID_FILE_ATTRIBUTES; i++) {
            SDL_Delay(10);
        }
    }
    SDL_SetAtomicInt(&g_saved_slot, err ? -1 : slot + 1);
    SDL_SetAtomicInt(&g_saving, 0);
    return NULL;
}

static void save_state(int slot)
{
    if (SDL_GetAtomicInt(&g_core_state) != 1 || !hle_pb_active()) {
        nc_log("xbased-app", "savestate: not available now");
        SDL_SetAtomicInt(&g_saved_slot, -1);
        return;
    }
    if (!SDL_CompareAndSwapAtomicInt(&g_saving, 0, 1)) {
        return; /* one at a time */
    }
    pthread_t t;
    if (pthread_create(&t, NULL, save_thread, (void *)(intptr_t)slot) == 0) {
        pthread_detach(t);
    } else {
        SDL_SetAtomicInt(&g_saving, 0);
    }
}

/* A savestate still being written: its file, before it's read or the run
 * ends (exit_now) */
static void saves_finish(void)
{
    for (int i = 0; i < 500 && SDL_GetAtomicInt(&g_saving); i++) {
        SDL_Delay(10);
    }
}

static void load_state(int slot)
{
    saves_finish();
    char path[MAX_PATH * 2], opt[MAX_PATH * 2 + 16];
    state_path(slot, path, sizeof(path));
    const char *err = nc_state_compat(path);
    if (err) {
        nc_log("xbased-app", "savestate %d: %s", slot, err);
        return;
    }
    snprintf(opt, sizeof(opt), "loadstate=%s", path);
    run_again(opt, true);
}

/* A render scale or shaders' mode changed in the in-game menu (#567): the
 * renderer's images and pipelines are made for the run's, so the game goes
 * on in a run with the new one, from a state taken as the menu closes, the
 * way a state loads (the frame holds the picture meanwhile). The window's
 * loop starts the run once the state is written (reload_poll); that run
 * deletes it once it plays (g_reload_tmp). */
static bool g_online;               /* (below) */
static SDL_AtomicInt g_reload;     /* 1: the state written, run again; -1 it couldn't be */
static char g_reload_path[MAX_PATH * 2];
static char g_reload_tmp[MAX_PATH * 2];    /* this run's own, loaded: deleted once it plays */

static void *reload_thread(void *arg)
{
    (void)arg;
    const char *err = nc_state_save_begin(g_reload_path);
    if (!err) {
        err = nc_state_save_finish();
    }
    if (err) {
        nc_log("xbased-app", "the state to go on from: %s (the setting applies at the next start)", err);
    }
    SDL_SetAtomicInt(&g_reload, err ? -1 : 1);
    SDL_SetAtomicInt(&g_saving, 0);
    return NULL;
}

static void reload_start(const char *why)
{
    if (g_online || SDL_GetAtomicInt(&g_core_state) != 1 || !hle_pb_active()) {
        nc_log("xbased-app", "%s: at the next start (no state can be taken now)", why);
        return;
    }
    saves_finish();
    if (!SDL_CompareAndSwapAtomicInt(&g_saving, 0, 1)) {
        return;
    }
    char p[MAX_PATH * 2];
    state_path(0, p, sizeof(p));            /* (its folder made) */
    char *s = strrchr(p, '/');
    snprintf(g_reload_path, sizeof(g_reload_path), "%.*s/reload.hxs", s ? (int)(s - p) : 0, p);
    nc_log("xbased-app", "%s: the game goes on in a run with it, from a state taken now", why);
    pthread_t t;
    if (pthread_create(&t, NULL, reload_thread, NULL) == 0) {
        pthread_detach(t);
    } else {
        SDL_SetAtomicInt(&g_saving, 0);
    }
}

/* the window's loop: the reload's run once its state is written, and this
 * run's own reload state gone once the game plays */
static void reload_poll(void)
{
    if (SDL_SetAtomicInt(&g_reload, 0) > 0) {
        char opt[MAX_PATH * 2 + 16];
        snprintf(opt, sizeof(opt), "loadstate=%s", g_reload_path);
        run_again(opt, true);
    }
    if (g_reload_tmp[0] && SDL_GetAtomicInt(&g_core_state) == 1) {
        remove(g_reload_tmp);
        if (!SDL_GetAtomicInt(&g_saving)) {
            nc_cache_gc(g_reload_tmp);      /* the cache copies only it used */
        }
        g_reload_tmp[0] = 0;
    }
}

static bool g_uncap;    /* the run's frame rate setting (fast forward goes back to it) */
/* online mode (a game's "online", #278): the game as the console runs it for
 * playing with others (Insignia bans players whose emulators run faster or
 * patched): its original frame rate, no patches, mods or cheats, and no fast
 * forward. The disc's speed stays the game's (#663): loading faster gives no
 * advantage, as a console playing the game from its hard disk loads faster,
 * and Halo 2's map copies at the drive's speed made its online loads long. */
static bool g_online;
static int g_crop[2];   /* croph=, cropv= of the run's options */
static int g_maxfps = -1;   /* maxfps=: an uncapped game's limit (-1 the display's refresh, 0 none) */
static bool g_fs60;         /* fsrate=60: full screen in the panel's highest mode a multiple of 60 Hz */

#ifdef __linux__
/* Linux: the window's display mode, the vblank's check on the period the
 * presents' completions give (vk/swapchain.c, nv2a.c), looked at again now
 * and then (another mode, another display). */
static void display_nominal(SDL_Window *w)
{
    static uint64_t s_last, s_told;
    const uint64_t now = SDL_GetTicksNS();
    if (s_last && now - s_last < 2000000000ull) {
        return;
    }
    s_last = now;
    const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(w));
    uint64_t ns = 0;
    if (m && m->refresh_rate_numerator > 0 && m->refresh_rate_denominator > 0) {
        ns = 1000000000ull * (uint64_t)m->refresh_rate_denominator / (uint64_t)m->refresh_rate_numerator;
    } else if (m && m->refresh_rate >= 20.0f) {
        ns = (uint64_t)(1e9 / m->refresh_rate);
    }
    ns = ns >= 2000000ull && ns <= 50000000ull ? ns : 0;
    nc_dev_nv2a_display_nominal(ns);
    if (ns != s_told) {
        s_told = ns;
        nc_log("xbased-app", "vsync: the display runs at %.3f Hz", ns ? 1e9 / ns : 0.0);
    }
}
#endif

/* The display's refresh rate (Hz, rounded; 60 if unknown) */
static int display_hz(SDL_Window *w)
{
    const SDL_DisplayMode *m = SDL_GetDesktopDisplayMode(w ? SDL_GetDisplayForWindow(w) : SDL_GetPrimaryDisplay());
    const int hz = m && m->refresh_rate > 0 ? (int)(m->refresh_rate + 0.5f) : 60;
    return hz < 60 ? 60 : hz;
}

/* Full screen, fsrate=60: the display's highest mode at its desktop size
 * whose refresh is a whole number of 60 Hz (59.94 too), no faster than the
 * desktop's: 120 Hz on a 144 or 165 Hz panel, 240 on a 280. The emulated
 * vblank then keeps to the panel's (nv2a.c), and every frame shows for as
 * long as on the console; at 144 Hz a 30 fps game's frames showed 28 and 35
 * ms in turn. Already a multiple, or none: the desktop's, borderless. */
static void fs_mode(SDL_Window *w)
{
    if (!g_fs60) {
        SDL_SetWindowFullscreenMode(w, NULL);
        return;
    }
    const SDL_DisplayID d = SDL_GetDisplayForWindow(w);
    const SDL_DisplayMode *dm = SDL_GetDesktopDisplayMode(d);
    if (!dm || dm->refresh_rate <= 0) {
        SDL_SetWindowFullscreenMode(w, NULL);
        return;
    }
    /* the desktop's own rate: a run started again (a state loaded) comes
     * up while the last one's mode is still on the panel, and took that
     * for the desktop's (the game then stayed at the desktop's 280 Hz) */
    const char *was = getenv("XBASED_DESKTOP_HZ");
    const float r0 = was && atof(was) > 0 ? (float)atof(was) : dm->refresh_rate;
    if (!was) {
        char hz[24];
        snprintf(hz, sizeof(hz), "%.3f", r0);
        setenv("XBASED_DESKTOP_HZ", hz, 1);  /* for the runs this one starts */
    }
    const int k0 = (int)(r0 / 60.0f + 0.5f);
    if (k0 >= 1 && k0 <= 4 && fabsf(r0 - 60.0f * (float)k0) <= 0.01f * 60.0f * (float)k0) {
        SDL_SetWindowFullscreenMode(w, NULL);  /* the desktop's is one */
        return;
    }
    int n = 0;
    SDL_DisplayMode **ms = SDL_GetFullscreenDisplayModes(d, &n);
    const SDL_DisplayMode *best = NULL;
    for (int i = 0; ms && i < n; i++) {
        const SDL_DisplayMode *m = ms[i];
        const int k = (int)(m->refresh_rate / 60.0f + 0.5f);
        if (m->w == dm->w && m->h == dm->h && k >= 1 && k <= 4 && m->refresh_rate <= r0 + 0.5f &&
            fabsf(m->refresh_rate - 60.0f * (float)k) <= 0.01f * 60.0f * (float)k &&
            (!best || m->refresh_rate > best->refresh_rate)) {
            best = m;
        }
    }
    SDL_SetWindowFullscreenMode(w, best);
    nc_log("xbased-app", "full screen: %s", best ? "the panel's highest mode a multiple of 60 Hz" : "the desktop's");
    if (best) {
        nc_log("xbased-app", "full screen mode %dx%d at %.2f Hz (the desktop's %.2f)", best->w, best->h,
               best->refresh_rate, r0);
    }
    SDL_free(ms);
}
static int g_fps_cap;   /* ... its limit, uncapped (0: none) */
static float g_volume = 1.0f;
#ifdef XBASED_UWP
static bool g_mute_bg = false;  /* (the Xbox: the console sets the sound of an app behind) */
#else
static bool g_mute_bg = true;   /* silent while the window isn't the active one */
#endif

static char g_shot_asked[MAX_PATH + 128];  /* the shortcut's picture, its end not seen yet */
static double g_shot_asked_t;

/* screenshots\<title>-<date>.jpg in the data folder: said in the log, and a
 * notice once it is written or why it wasn't (screenshot_end) */
static void screenshot(void)
{
    char dir[MAX_PATH + 32], p[MAX_PATH + 128];
    snprintf(dir, sizeof(dir), "%sscreenshots", g_data_dir);
    mkdir(dir, 0775);
    SYSTEMTIME t;
    GetLocalTime(&t);
    snprintf(p, sizeof(p), "%s/%s-%04d%02d%02d-%02d%02d%02d.jpg", dir, g_key, t.wYear, t.wMonth, t.wDay, t.wHour,
             t.wMinute, t.wSecond);
    hle_present_shot_game(p);       /* the game's picture, the black bars around it left out (#468) */
    nc_log("xbased-app", "screenshot: %s", p);
    snprintf(g_shot_asked, sizeof(g_shot_asked), "%s", p);
    g_shot_asked_t = ui_time();
    notice(T(S_SHOT_SAVED), p);
}

/* (each refresh) the shortcut's picture not had: said, instead of the
 * notice that waits for its file (nothing seen, nothing in the log, #383) */
static void screenshot_end(void)
{
    if (!g_shot_asked[0]) {
        return;
    }
    char why[160] = "";
    const int end = hle_present_shot_end(g_shot_asked, why, sizeof(why));
    if (end < 0 || (!end && ui_time() - g_shot_asked_t > 5)) {
        nc_log("xbased-app", "screenshot: not saved (%s)", end < 0 ? why : "no picture shown in 5 s");
        notice(T(S_SHOT_FAILED), NULL);
        g_shot_asked[0] = 0;
    } else if (end > 0) {
        g_shot_asked[0] = 0;
    }
}

/* ------------------------------------------------------------ the overlay */

/* The interface is the game's overlay (ui_init_overlay): its presenter
 * composites it over the picture in its own window pass, so the window is
 * never handed to anything else. Up only while something is drawn (the
 * in-game menu, a transition, a notice); otherwise the presenter draws as
 * if there were none. */
static bool g_fx = true;        /* ui.fx: the transitions */
static UiTex *g_hold;           /* the picture the run before this one left (XBASED_HOLD) */
static char g_hold_path[MAX_PATH + 32];
static int g_boot;              /* 0 before the first frame, 1 coming in, 2 done */
static double g_boot_t0;
static bool g_ov_up;            /* an overlay of the window loop's is set */
static char g_notice[200];
static double g_notice_t0;
static bool g_notice_held;      /* the notice stays up (the drive's disc out) */
static char g_notice_file[MAX_PATH + 160];  /* shown once this is written (a picture) */
#ifdef _WIN32
static HANDLE g_ready_ev;       /* the run before this one waits on it (run_again) */
#else
static int g_ready_fd = -1;     /* the run before this one waits on it (run_again, inside the frame) */
#endif

static void ov_present(void)
{
    if (g_nw.width <= 0 || !nc_present_frame(&g_nw)) {
        SDL_Delay(8);
    }
}

static void ov_size(int *w, int *h)
{
    uint32_t fw = 0, fh = 0;
    if (hle_present_remote()) {
        hle_present_remote_size(&fw, &fh);  /* the frame's pictures: its size */
    }
    *w = fw ? (int)fw : g_nw.width;
    *h = fh ? (int)fh : g_nw.height;
}

/* the frame's pointer (its pictures: the frame has the mouse) */
static float g_frame_mx = -1, g_frame_my = -1;

static bool frame_pointer(float *x, float *y)
{
    if (!hle_present_remote()) {
        return false;
    }
    *x = g_frame_mx;
    *y = g_frame_my;
    return true;
}

/* The mouse held for a game's stick (#255, mouse.stick): a click in the
 * window takes it (the click isn't the game's), Esc, the in-game menu or
 * another window in front let it go. Held, the pointer is hidden and kept
 * in the window and its moves are raw: the frame's (hle_present_remote_grab,
 * its moves as type 5 events) or, a window of its own, SDL's relative mode.
 * The moves and buttons go to player 1's pad (im_read_mouse). */
static void mouse_hold(bool on)
{
    if (on == g_mgrab) {
        return;
    }
    g_mgrab = on;
    g_mbuttons = 0;
    im_mouse_buttons(0, on);
    if (g_frame && g_frame_hidden && hle_present_remote()) {
        hle_present_remote_grab(on);
    } else if (g_mgrab_win) {
        SDL_SetWindowRelativeMouseMode(g_mgrab_win, on);
    }
    nc_log("xbased-app", "mouse %s", on ? "held for the game's stick (Esc lets it go)" : "let go");
}

#ifdef XBASED_DEVCTL
/* (dev control) player 1's light gun aimed and fired as the mouse would (win_devctl.h) */
void nc_win_dev_gun(int on, float x, float y, uint32_t buttons)
{
    g_dev_gun.on = on != 0;
    g_dev_gun.x = x;
    g_dev_gun.y = y;
    g_dev_gun.buttons = buttons;
}

/* (dev control) the mouse as held, without the real one taken (win_devctl.h) */
void nc_win_dev_mouse(float dx, float dy, uint32_t buttons, int held)
{
    if (held >= 0) {
        g_mgrab = held != 0;
        im_mouse_buttons(0, g_mgrab);
    }
    g_mbuttons = g_mgrab ? buttons : 0;
    im_mouse_move(dx, dy);
}
#endif

/* The frame's mouse, as this window's events (the in-game menu's and the
 * game's pointer), and whether the pointer is wanted told back. From the
 * main loop and the in-game menu's (dash_set_pump_hook): the menu's loop
 * had no mouse in the frame, the pointer never showed there (#323). The
 * first position isn't a move (the window come up under the pointer). */
static SDL_Window *g_pump_win;

static void frame_mouse_pump(void)
{
    if (!g_frame || !g_frame_hidden || !g_pump_win || !hle_present_remote()) {
        return;
    }
    HleShareMouse ms[32];
    static int64_t at;
    const uint32_t n = hle_present_remote_mouse(ms, 32, &at);
    for (uint32_t k = 0; k < n; k++) {
        SDL_Event e;
        SDL_zero(e);
        if (ms[k].type == 5) {
            if (g_mgrab) {
                im_mouse_move((float)ms[k].x, (float)ms[k].y);     /* a held mouse's raw move */
            }
            continue;
        }
        if (ms[k].type == 1) {
            e.type = SDL_EVENT_MOUSE_MOTION;
            e.motion.windowID = SDL_GetWindowID(g_pump_win);
            e.motion.x = (float)ms[k].x;
            e.motion.y = (float)ms[k].y;
            e.motion.xrel = g_frame_mx < 0 ? 0.0f : (float)ms[k].x - g_frame_mx;
            e.motion.yrel = g_frame_my < 0 ? 0.0f : (float)ms[k].y - g_frame_my;
            g_frame_mx = (float)ms[k].x;
            g_frame_my = (float)ms[k].y;
        } else if (ms[k].type == 2 || ms[k].type == 3) {
            e.type = ms[k].type == 2 ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
            e.button.windowID = SDL_GetWindowID(g_pump_win);
            e.button.button = (Uint8)ms[k].button;
            e.button.down = ms[k].type == 2;
            e.button.clicks = 1;
            e.button.x = (float)ms[k].x;
            e.button.y = (float)ms[k].y;
        } else {
            e.type = SDL_EVENT_MOUSE_WHEEL;
            e.wheel.windowID = SDL_GetWindowID(g_pump_win);
            e.wheel.y = (float)ms[k].wheel;
        }
        SDL_PushEvent(&e);
    }
    hle_present_remote_cursor(!g_gun.mouse && SDL_CursorVisible());     /* (aiming: its sight instead) */
}

/* The pointer over the game: hidden, shown as the mouse moves (2 pixels in
 * all) or clicks, hidden again after 3 still seconds, as the dashboard's */
static double g_play_ptr_at;    /* when it showed; 0 hidden */
static float g_play_moved;

static void play_pointer(float moved)
{
    if (g_mgrab || g_gun.mouse) {
        return;         /* the mouse held for the game, or aiming a light gun (its sight): no pointer */
    }
    g_play_moved += moved;
    if (g_play_moved < 2) {
        return;
    }
    g_play_moved = 0;
    if (g_play_ptr_at <= 0) {
        SDL_ShowCursor();
    }
    g_play_ptr_at = SDL_GetTicks() / 1000.0;
}

static void play_pointer_tick(void)
{
    if (g_gun.mouse) {
        return;
    }
    if (g_play_ptr_at > 0 && SDL_GetTicks() / 1000.0 - g_play_ptr_at > 3) {
#ifdef XBASED_UWP
        ptr_hide(g_play_win);
#else
        SDL_HideCursor();
#endif
        g_play_ptr_at = 0;
        g_play_moved = 0;
    }
}

static void play_pointer_off(void)
{
#ifdef XBASED_UWP
    ptr_hide(g_play_win);
#else
    SDL_HideCursor();
#endif
    g_play_ptr_at = 0;
    g_play_moved = 0;
}

static bool ov_ok(void)
{
    return ui_is_overlay() && hle_ov_ready();
}

/* A picture of what the window shows now, for the next run (run_again). */
static void hold_picture(char *path, size_t n)
{
    path[0] = 0;
    if (!ov_ok()) {
        return;
    }
    ui_overlay_off();
    g_ov_up = false;
    snprintf(path, n, "%shandoff.bmp", g_data_dir);
    remove(path);
    hle_present_shot(path);
    for (int i = 0; i < 60 && GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES; i++) {
        ov_present();
    }
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) {
        path[0] = 0;
    }
}

/* The next run's window under this one's until it has drawn (its event),
 * it ended, or 15 seconds: this window keeps showing what it shows. */
static void wait_next_run(void *ev, void *proc)
{
#ifdef _WIN32
    const uint64_t until = SDL_GetTicks() + 15000;
    while (SDL_GetTicks() < until) {
        if ((ev && WaitForSingleObject((HANDLE)ev, 0) == WAIT_OBJECT_0) ||
            WaitForSingleObject((HANDLE)proc, 0) == WAIT_OBJECT_0) {
            break;
        }
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
        }
        ov_present();
    }
    if (ev) {
        CloseHandle((HANDLE)ev);
    }
#else
    /* ev: the pipe's read end + 1, proc the next run's pid */
    const int fd = (int)(intptr_t)ev - 1;
    const pid_t pid = (pid_t)(intptr_t)proc;
    const uint64_t until = SDL_GetTicks() + 15000;
    while (fd >= 0 && SDL_GetTicks() < until) {
        struct pollfd pf = {fd, POLLIN, 0};
        if (poll(&pf, 1, 0) > 0 || waitpid(pid, NULL, WNOHANG) == pid) {
            break;      /* drawn (a byte, or its end: gone) */
        }
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
        }
        ov_present();
        SDL_Delay(4);
    }
#endif
}

/* Out of the game: its picture breaks into shards, black behind (what the
 * dashboard's window, or the next run's, comes up on). */
static void fx_out(void)
{
    if (!ov_ok()) {
        return;
    }
    const double t0 = ui_time();
    for (;;) {
        const float k = g_fx ? (float)((ui_time() - t0) / 0.5) : 1.0f;
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
        }
        nc_auto_tick();     /* scripted pictures of it too */
        ui_begin();
        ui_cover(true);
        ui_fx_shatter(ui_scene(false), k);
        ui_end();
        if (k >= 1) {
            break;
        }
    }
    g_ov_up = true;     /* black stays up */
}

static void notice(const char *text, const char *after_file)
{
    snprintf(g_notice, sizeof(g_notice), "%s", text);
    snprintf(g_notice_file, sizeof(g_notice_file), "%s", after_file ? after_file : "");
    g_notice_t0 = after_file ? 0 : ui_time();
}

static void presets_tick(void);

/* Each refresh of the window's loop, before it: the overlay it needs, if
 * any. Before the game's first frame, the picture the run before left (or
 * black); then that picture fading into the game's, or the game's rushing
 * in out of white; a notice over the game a moment. */
static void overlay_tick(void)
{
    screenshot_end();
    presets_tick();
    if (!ui_is_overlay()) {
        return;
    }
    const int saved = SDL_SetAtomicInt(&g_saved_slot, 0);
    if (saved) {
        char t[200];
        if (saved > 0) {
            snprintf(t, sizeof(t), T(S_STATE_SAVED), saved - 1);
        } else {
            snprintf(t, sizeof(t), "%s", T(S_STATE_NOT_NOW));
        }
        notice(t, NULL);
    }
    if (g_notice_file[0] && GetFileAttributesA(g_notice_file) != INVALID_FILE_ATTRIBUTES) {
        g_notice_file[0] = 0;   /* written: the notice now, not in the picture */
        g_notice_t0 = ui_time();
    }
    const double now = ui_time();
    static bool ram_told;
    if (!ram_told && nc_ram_image_result() == NC_RAM_NO_ROOM && nc_present_shown()) {
        ram_told = true;
        notice(T(S_RAM_NO_ROOM), NULL);     /* (#696: read from the disc as always) */
    }
    const int ram = nc_ram_image_progress();
    if (ram >= 0 && g_boot < 2 && !nc_present_shown()) {
        /* the game's image read into memory before it boots (#696): how far */
        ui_begin();
        if (g_hold) {
            ui_fill(g_hold, UI_WHITE);
            ui_rect(0, 0, ui_w(), ui_h(), (UiColor){0, 0, 0, 150});
        }
        const float w = 420, x = (ui_w() - w) / 2, y = ui_h() - 120;
        char t[160];
        snprintf(t, sizeof(t), "%s  %d%%", T(S_RAM_LOADING), ram / 10);
        ui_text_fit(ui_w() / 2, y, t, 20, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_CENTER, ui_w() - 80);
        ui_round(x, y + 36, w, 8, 4, (UiColor){0x20, 0x30, 0x18, 0xFF});
        ui_round(x, y + 36, w * (float)ram / 1000.0f, 8, 4, UI_GREEN);
        ui_overlay_submit(true);
        g_ov_up = true;
        return;
    }
    if (g_boot < 2) {
        const bool shown = nc_present_shown();
        if (!shown && (g_hold || g_fx)) {
            ui_begin();
            if (g_hold) {
                ui_fill(g_hold, UI_WHITE);
                /* a while on: darker, and the console's ring turning */
                const float d = (float)(now - 0.8);
                if (d > 0) {
                    ui_rect(0, 0, ui_w(), ui_h(), (UiColor){0, 0, 0, (uint8_t)(d > 1 ? 110 : 110 * d)});
                    const float a = d > 0.5f ? 1.0f : d * 2;
                    ui_ring(ui_w() - 64, ui_h() - 64, 22, 22, 0, 3, ui_alpha(UI_GREEN_DIM, 0.6f * a));
                    const float r = (float)(now * 5.0);
                    for (int i = 0; i < 3; i++) {
                        ui_circle(ui_w() - 64 + 22 * cosf(r + i * 0.35f), ui_h() - 64 + 22 * sinf(r + i * 0.35f),
                                  3.2f - i * 0.6f, ui_alpha(UI_GREEN_HI, a * (1 - i * 0.25f)));
                    }
                }
            }
            ui_overlay_submit(true);
            g_ov_up = true;
            return;
        }
        if (shown && g_boot == 0) {
            g_boot = 1;
            g_boot_t0 = now;
        }
        const double len = g_hold ? 0.3 : 0.42;
        if (g_boot == 1 && now - g_boot_t0 < len && (g_hold || g_fx)) {
            const float k = (float)((now - g_boot_t0) / len);
            ui_begin();
            if (g_hold) {
                ui_fill(ui_scene(false), UI_WHITE);
                ui_fill(g_hold, ui_alpha(UI_WHITE, 1 - k));
            } else {
                ui_fx_flash_in(ui_scene(false), k, (UiColor){255, 255, 255, 230});
            }
            ui_overlay_submit(true);
            g_ov_up = true;
            return;
        }
        if (shown || !(g_hold || g_fx)) {
            g_boot = 2;
            if (g_hold) {
                ui_texture_free(g_hold);
                g_hold = NULL;
                remove(g_hold_path);
            }
        }
    }
    if (g_sbp.open) {
        /* the Steel Battalion controller's panel (#373), the game going on under it */
        uint8_t lights[NC_SBC_LIGHTS], sw;
        int gear, tuner;
        nc_sbc_lights((unsigned)g_sbp.player, lights);
        im_sbc_status(g_sbp.player, &sw, &gear, &tuner);
        ui_begin();
        const float w = fminf(ui_w() * 0.94f, ui_h() * 0.78f / 0.6f), h = w * 0.6f;
        const float x = (ui_w() - w) / 2, y = (ui_h() - h) / 2 - 18;
        sbc_draw(x, y, w, 1.0f, g_sbp.sel, lights, NULL, sw, gear, tuner);
        ui_text_fit(ui_w() / 2, y + h + 18, T(S_SB_HINT), 18, UI_FONT_REGULAR, UI_GREEN_HI, UI_ALIGN_CENTER, w);
        nc_osd_draw();
        ui_overlay_submit(false);
        g_ov_up = true;
        return;
    }
    if (g_notice_held && g_notice[0] && g_notice_t0 > 0 && now - g_notice_t0 > 1.0) {
        g_notice_t0 = now - 1.0;
    }
    if (g_notice[0] && g_notice_t0 > 0 && now - g_notice_t0 < 2.4) {
        const float t = (float)(now - g_notice_t0);
        const float a = t < 0.15f ? t / 0.15f : t > 2.0f ? (2.4f - t) / 0.4f : 1.0f;
        ui_begin();
        ui_set_alpha(a);
        const float sz = 22, w = ui_text_width(g_notice, sz, UI_FONT_REGULAR) + 56;
        const float x = (ui_w() - w) / 2, y = ui_h() - 96 + (1 - a) * 12;
        ui_round(x, y, w, 46, 23, (UiColor){0x08, 0x16, 0x05, 0xE0});
        ui_round_outline(x, y, w, 46, 23, 1.5f, ui_alpha(UI_GREEN, 0.7f));
        ui_glow(x + 24, y + 23, 14, ui_alpha(UI_GREEN, 0.8f));
        ui_text(x + 40, y + 10, g_notice, sz, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_LEFT);
        ui_set_alpha(1.0f);
        gun_sights(true);
        nc_osd_draw();
        ui_overlay_submit(false);
        g_ov_up = true;
        return;
    }
    if (g_notice[0] && g_notice_t0 > 0) {
        g_notice[0] = 0;
    }
    /* the light guns' sights, the frame rate's panel (#699) */
    if (gun_sights(false) || nc_osd_panel()) {
        ui_begin();
        gun_sights(true);
        nc_osd_draw();
        ui_overlay_submit(false);
        g_ov_up = true;
        return;
    }
    if (g_ov_up) {
        ui_overlay_off();
        g_ov_up = false;
    }
}

/* ------------------------------------------------------------ shader presets */

/* The CRT filter ("crt": a built-in one, 1-3, or a preset) and the video
 * signal ("signal") as set (#463); the beam simulator only while the
 * emulated vblank keeps to 2-4 of the display's refreshes (presets_tick). */
static struct {
    char crt[160], sig[64];
    bool beam;              /* the beam simulator asked for */
    unsigned k;             /* ... running at k refreshes a frame (0: not) */
    double bad_t0;          /* the refreshes not fitting it since (0: they do) */
    bool told;              /* this run's notice of it given */
    uint32_t seq;           /* the presets' outcome last looked at */
    /* black frame insertion (#697): the black refreshes a frame asked for,
     * the refreshes a frame it runs at (0: not), as the beam's */
    int bfi;
    unsigned bfi_k;
    double bfi_bad_t0;
    bool bfi_told;
} g_pre;

static void presets_apply(void)
{
    char tube[1200], sig[1200];
    hle_present_set_crt(nc_presets_crt_builtin(g_pre.crt));
    const bool beam = nc_presets_is_beam(g_pre.crt);
    if (!nc_presets_crt_path(g_pre.crt, tube, sizeof(tube)) && g_pre.crt[0] &&
        !nc_presets_crt_builtin(g_pre.crt) && strcmp(g_pre.crt, "0") != 0) {
        nc_log("xbased-app", "CRT filter: %s isn't in the shaders folder: none", g_pre.crt);
    }
    nc_presets_signal_path(g_pre.sig, sig, sizeof(sig));
    if (beam != g_pre.beam) {
        g_pre.beam = beam;
        g_pre.k = 0;
        g_pre.bad_t0 = 0;
    }
    if (beam && !g_pre.k) {
        tube[0] = 0;        /* not before the display's refreshes are seen to fit it */
    }
    /* black frames: not with the beam simulator, the vblank let lock to up
     * to 8 refreshes for them (480 Hz) */
    const bool bfi = !beam && g_pre.bfi > 0;
    if (!bfi) {
        g_pre.bfi_k = 0;
        g_pre.bfi_bad_t0 = 0;
    }
    nc_dev_nv2a_set_lock_max(bfi ? 8 : 4);
    const unsigned k = beam ? g_pre.k : g_pre.bfi_k;
    hle_present_set_subframes(k ? k : 1);
    hle_present_set_bfi(bfi && g_pre.bfi_k ? ((unsigned)g_pre.bfi < g_pre.bfi_k ? (unsigned)g_pre.bfi : g_pre.bfi_k - 1) : 0);
    hle_present_set_presets(sig, tube);
}

/* crt, sig: the settings' values (NULL: as they were); bfi the black
 * frames' (-1: as it was) */
static void presets_set(const char *crt, const char *sig, int bfi)
{
    if (bfi >= 0 && bfi != g_pre.bfi) {
        g_pre.bfi = bfi;
        g_pre.bfi_k = 0;
        g_pre.bfi_bad_t0 = 0;
    }
    if (crt) {
        snprintf(g_pre.crt, sizeof(g_pre.crt), "%s", crt);
    }
    if (sig) {
        snprintf(g_pre.sig, sizeof(g_pre.sig), "%s", sig);
    }
    presets_apply();
}

/* Each refresh, black frame insertion asked for (#697): on while the vblank
 * keeps to 2-8 of the display's refreshes (as many black as asked, up to
 * all but the first), off once it doesn't for a while (a notice, once a
 * run), as the beam simulator below. */
static void bfi_tick(void)
{
    if (g_pre.bfi <= 0) {
        return;
    }
    const unsigned k = nc_dev_nv2a_vblank_refreshes();
    const double now = ui_time();
    if (k >= 2 && k <= 8) {
        g_pre.bfi_bad_t0 = 0;
        if (k != g_pre.bfi_k) {
            g_pre.bfi_k = k;
            nc_log("xbased-app", "black frame insertion: %u refreshes a frame, %u of them black", k,
                   (unsigned)g_pre.bfi < k ? (unsigned)g_pre.bfi : k - 1);
            presets_apply();
        }
        return;
    }
    if (g_pre.bfi_bad_t0 <= 0) {
        g_pre.bfi_bad_t0 = now;
    }
    if (now - g_pre.bfi_bad_t0 < (g_pre.bfi_k ? 1.5 : 4.0)) {
        return;
    }
    if (g_pre.bfi_k) {
        g_pre.bfi_k = 0;
        presets_apply();
    }
    if (!g_pre.bfi_told) {
        g_pre.bfi_told = true;
        nc_log("xbased-app", "black frame insertion: off, the vblank keeps to %u of the display's refreshes "
               "(needs 2-8: a multiple of 60 Hz up to 480 for 60 Hz games, no G-Sync or FreeSync)", k);
        notice(T(S_BFI_OFF), NULL);
    }
}

/* Each refresh: a preset that couldn't be made told; the beam simulator on
 * while the vblank keeps to 2-4 of the display's refreshes (its subframes
 * that many), off once it doesn't for a while (a notice, once a run). */
static void presets_tick(void)
{
    char why[300];
    uint32_t seq = 0;
    const int st = hle_present_presets_state(why, sizeof(why), &seq);
    if (seq != g_pre.seq) {
        g_pre.seq = seq;
        if (st < 0) {
            char *c = strchr(why, ':');
            if (c) {
                *c = 0;
            }
            char t[400];
            snprintf(t, sizeof(t), T(S_PRESET_FAILED), why);
            notice(t, NULL);
        }
    }
    if (!g_pre.beam) {
        bfi_tick();
        return;
    }
    const unsigned k = nc_dev_nv2a_vblank_refreshes();
    const double now = ui_time();
    if (k >= 2 && k <= 4) {
        g_pre.bad_t0 = 0;
        if (k != g_pre.k) {
            g_pre.k = k;
            nc_log("xbased-app", "CRT beam simulator: %u refreshes a frame", k);
            presets_apply();
        }
        return;
    }
    if (g_pre.bad_t0 <= 0) {
        g_pre.bad_t0 = now;
    }
    /* a moment for the display's refreshes to be measured (a run's start, a
     * window going full screen), a lock lost for a moment kept */
    if (now - g_pre.bad_t0 < (g_pre.k ? 1.5 : 4.0)) {
        return;
    }
    if (g_pre.k) {
        g_pre.k = 0;
        presets_apply();
    }
    if (!g_pre.told) {
        g_pre.told = true;
        nc_log("xbased-app", "CRT beam simulator: off, the vblank keeps to %u of the display's refreshes "
               "(needs 2-4: 120, 180 or 240 Hz for 60 Hz games, no G-Sync or FreeSync)", k);
        notice(T(S_BEAM_OFF), NULL);
    }
}

/* A setting as it applies: the game's, else the global one, else def */
static const char *cfg_eff(const Config *global, const Config *game, const char *key, const char *def)
{
    const char *v = game ? cfg_get(game, key) : NULL;
    if (!v || !v[0]) {
        v = cfg_get(global, key);
    }
    return v && v[0] ? v : def;
}

/* The picture's calibration (#692) as it applies: each value the game's,
 * else the global one; 1.3.4's brightness of a game (the same curve) its
 * gamma when it has none of its own. */
static void cfg_calib(const Config *global, const Config *game, HleCalib *c)
{
    c->limited = !strcmp(cfg_eff(global, game, "cal.range", "full"), "limited");
    c->bright = atoi(cfg_eff(global, game, "cal.bright", "0"));
    c->contrast = atoi(cfg_eff(global, game, "cal.contrast", "0"));
    c->sat = atoi(cfg_eff(global, game, "cal.sat", "0"));
    const char *g = game ? cfg_get(game, "cal.gamma") : NULL, *old = game ? cfg_get(game, "brightness") : NULL;
    c->gamma = atoi(g && g[0] ? g : old && old[0] ? old : cfg_eff(global, NULL, "cal.gamma", "0"));
}

/* The settings the in-game menu changes with the game going on (#567), as
 * the files said when the run started or they last applied: each applies as
 * it changes (the full screen shortcut's window stays as it is otherwise). */
static struct {
    bool seen;
    int aniso, devtime, maxfps, scale;
    bool fs, fs60;
    char shaders[16];
} g_live;
static int g_cap_own;   /* the game's own frame limit (fpscap=), over maxfps */

static void live_read(const Config *global, const Config *game, int *aniso, int *devtime, int *maxfps, int *scale,
                      bool *fs, bool *fs60, char *shaders, size_t sn)
{
    *aniso = atoi(cfg_eff(global, game, "aniso", "0"));
    /* (a game whose disc is fast unless its own settings say: game_options) */
    const char *dt = game ? cfg_get(game, "devtime") : NULL;
    *devtime = atoi(dt && dt[0] ? dt : nc_io_title_disc_fast(g_title_id) ? "0" : cfg_eff(global, NULL, "devtime", "2"))
                   ? 2
                   : 0;
    if (g_real_drive) {
        *devtime = 0;   /* the drive's own time (#606) */
    }
    const char *mf = cfg_eff(global, game, "maxfps", "refresh");
    *maxfps = !strcmp(mf, "refresh") ? -1 : atoi(mf);
    *scale = atoi(cfg_eff(global, game, "scale", "1"));
    *fs = strcmp(cfg_eff(global, game, "fullscreen", "1"), "0") != 0;
    *fs60 = !strcmp(cfg_eff(global, game, "fsrate", "desktop"), "60");
    snprintf(shaders, sn, "%s", cfg_eff(global, game, "shaders", "hybrid"));
}

/* the run's start: what its settings' files say */
static void live_baseline(void)
{
    Config global, game;
    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), "%s", cfg_global_path());
    cfg_load(&global, path);
    cfg_game_path(g_key, path, sizeof(path));
    cfg_load(&game, path);
    live_read(&global, &game, &g_live.aniso, &g_live.devtime, &g_live.maxfps, &g_live.scale, &g_live.fs, &g_live.fs60,
              g_live.shaders, sizeof(g_live.shaders));
    g_live.seen = true;
}

static void ff_apply(void);

static void live_apply(const Config *global, const Config *game)
{
    if (!g_live.seen) {
        return;
    }
    int aniso, devtime, maxfps, scale;
    bool fs, fs60;
    char shaders[16];
    live_read(global, game, &aniso, &devtime, &maxfps, &scale, &fs, &fs60, shaders, sizeof(shaders));
    if (aniso != g_live.aniso) {
        g_live.aniso = aniso;
        nc_hle_set_anisotropy(aniso);
        nc_log("xbased-app", "anisotropic filtering %dx (the in-game menu)", aniso);
    }
    if (devtime != g_live.devtime) {
        g_live.devtime = devtime;
        nc_io_set_device_time(devtime);
    }
    if (maxfps != g_live.maxfps) {
        g_live.maxfps = maxfps;
        g_maxfps = maxfps;
        if (g_uncap && g_cap_own <= 0) {
            /* an unlocked game's limit (main's), never under 60 */
            g_fps_cap = maxfps == 0 ? 0 : maxfps < 0 ? display_hz(g_nw.sdl_window) : maxfps < 60 ? 60 : maxfps;
            ff_apply();
            nc_log("xbased-app", "frame rate uncapped, at most %d fps (the in-game menu)", g_fps_cap);
        }
    }
#ifndef XBASED_UWP
    if (fs != g_live.fs || fs60 != g_live.fs60) {
        g_live.fs = fs;
        g_live.fs60 = fs60;
        if (g_frame) {
            nc_frame_set_fullscreen(g_frame, fs, fs60);
        } else if (g_nw.sdl_window) {
            g_fs60 = fs60;
            fs_mode(g_nw.sdl_window);
            SDL_SetWindowFullscreen(g_nw.sdl_window, fs);
        }
        nc_log("xbased-app", "%s (the in-game menu)", fs ? fs60 ? "full screen, a multiple of 60 Hz" : "full screen"
                                                       : "windowed");
    }
#endif
}

static void reload_start(const char *why);

/* As the in-game menu closes: a render scale or shaders' mode other than
 * the run's goes on in a run with it (reload_start) */
static void live_reload(const Config *global, const Config *game)
{
    if (!g_live.seen) {
        return;
    }
    int aniso, devtime, maxfps, scale;
    bool fs, fs60;
    char shaders[16];
    live_read(global, game, &aniso, &devtime, &maxfps, &scale, &fs, &fs60, shaders, sizeof(shaders));
    const bool rs = scale != g_live.scale, sh = strcmp(shaders, g_live.shaders) != 0;
    if (rs || sh) {
        g_live.scale = scale;
        snprintf(g_live.shaders, sizeof(g_live.shaders), "%s", shaders);
        reload_start(rs ? "render scale" : "shaders' mode");
    }
}

/* What applies at once of the settings (the picture's shape and filters,
 * the volume): the game's over the global ones. */
static void apply_cfg(const Config *global, const Config *game, bool sound)
{
    live_apply(global, game);
    const Config *pick[2] = {game, global};
    int crop_h = 0, crop_v = 0;     /* none unless set (a game's back to "global" leaves none) */
    bool smooth2d = true;           /* (#657) */
    const char *crt = "0", *sig = "off";
    int fps_level = -1;             /* (the counter's level once, the game's over the global one) */
    int bfi = 0;
    for (int k = 1; k >= 0; k--) {
        const Config *c = pick[k];
        const char *v;
        if ((v = cfg_get(c, "aspect"))) {
            nc_present_set_aspect(!strcmp(v, "4:3") ? NC_ASPECT_4_3 : !strcmp(v, "16:9") ? NC_ASPECT_16_9
                                  : !strcmp(v, "stretch") ? NC_ASPECT_STRETCH : NC_ASPECT_AUTO);
        }
        if ((v = cfg_get(c, "overscan"))) {
            nc_present_set_overscan(atoi(v));
        }
        if ((v = cfg_get(c, "croph"))) {
            crop_h = atoi(v);
        }
        if ((v = cfg_get(c, "cropv"))) {
            crop_v = atoi(v);
        }
        if ((v = cfg_get(c, "fxaa"))) {
            nc_present_set_fxaa(atoi(v) != 0);
        }
        if ((v = cfg_get(c, "smooth2d"))) {
            smooth2d = atoi(v) != 0;
        }
        if ((v = cfg_get(c, "upscale"))) {
            nc_present_set_upscale(nc_upscale_from_name(v));
        }
        if ((v = cfg_get(c, "downsample"))) {
            nc_present_set_down(atoi(v));
        }
        if ((v = cfg_get(c, "crt"))) {
            crt = v;
        }
        if ((v = cfg_get(c, "signal"))) {
            sig = v;
        }
        if ((v = cfg_get(c, "vsync"))) {
            hle_present_set_vsync(atoi(v));   /* 0 off, 1 on, 2 adaptive (#554) */
        }
        if ((v = cfg_get(c, "showfps"))) {
            fps_level = atoi(v);
        }
#ifndef XBASED_UWP
        if ((v = cfg_get(c, "bfi"))) {
            bfi = atoi(v);      /* black frames (#697; the Xbox: its compositor's vsyncs are 60 Hz) */
        }
#endif
        if (!sound) {
            continue;
        }
        if ((v = cfg_get(c, "volume"))) {
            g_volume = atoi(v) / 100.0f;
            nc_audio_set_volume(g_volume);
        }
#ifndef XBASED_UWP
        if ((v = cfg_get(c, "mutebg"))) {
            g_mute_bg = atoi(v) != 0;
        }
#endif
        if ((v = cfg_get(c, "hrtf"))) {
            nc_apu_set_hrtf(atoi(v) != 0);
        }
    }
    nc_present_set_crop(crop_h, crop_v);
    nc_present_set_smooth2d(smooth2d);
    presets_set(crt, sig, bfi);
    if (fps_level >= 0) {
        nc_osd_set_level(fps_level);
    }
    /* the picture's calibration (#692): the game's own values, else the
     * global ones, Original unless set */
    HleCalib cal = {0};
    cfg_calib(global, game, &cal);
    hle_present_set_calib(&cal);
    g_fx = cfg_bool(global, "ui.fx", true);
}

/* the menu's settings as they are being changed: the picture under it */
static void live_cfg(const struct Config *global, const struct Config *game)
{
    apply_cfg(global, game, false);
}

/* The dashboard that started this game, still there to come back to. A
 * game started on its own (a desktop shortcut, a front end like Playnite,
 * the command line) has none. */
static bool dash_waiting(void)
{
#ifdef XBASED_UWP
    return true;    /* the dashboard comes back as the app starts again (exit_now) */
#endif
    const char *e = getenv("XBASED_DASH_PID");
    const unsigned long pid = e && e[0] ? strtoul(e, NULL, 10) : 0;
    if (!pid) {
        return false;
    }
    /* the data folder's dashboard (win_session.h): its process that one, not
     * another's that got its number after it ended */
    const long d = xs_dash_pid();
    if (d >= 0) {
        return d == (long)pid;
    }
    /* (its number not written yet, or no locks here: as before) */
#ifdef _WIN32
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
    if (!h) {
        return false;
    }
    const bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
#else
    return kill((pid_t)pid, 0) == 0 || errno == EPERM;
#endif
}

#if defined(_WIN32) && !defined(XBASED_UWP)
typedef struct {
    DWORD pid;
    HWND h;
} WinOf;

/* the first visible top-level window of a process */
static BOOL CALLBACK win_of(HWND h, LPARAM p)
{
    WinOf *w = (WinOf *)p;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == w->pid && IsWindowVisible(h) && !GetWindow(h, GW_OWNER)) {
        w->h = h;
        return FALSE;
    }
    return TRUE;
}
#endif

/* Quit to dashboard in a game started on its own went to the desktop,
 * since no dashboard was waiting for it. Now it starts one, and this
 * process goes once that one's window has drawn, handing it the screen
 * and the keyboard (#404). */
static void start_dashboard(void)
{
    /* the session's own, which the dashboard's games make again (the
     * native base from this game's hard disk: kept, a hard disk chosen in
     * that dashboard left the games' shader caches on the old one's) */
    static const char *const k_session[] = {"XBASED_FRAME_HWND", "XBASED_FRAME_TOKEN", "XBASED_FRAME_XID",
                                            "XBASED_DESKTOP_HZ", "XBASED_ASLR_RUN",   "XBASED_HOLD",
                                            "XBASED_RECT",       "XBASED_PAUSED_FILE", "XBASED_NATIVE_BASE",
                                            "XBASED_FRAME_LIFE"};
    for (unsigned i = 0; i < sizeof(k_session) / sizeof(k_session[0]); i++) {
#ifdef _WIN32
        SetEnvironmentVariableA(k_session[i], NULL);
#else
        unsetenv(k_session[i]);
#endif
    }
    nc_log("xbased-app", "started on its own, no dashboard waits for it: one started to go back to");
#if defined(XBASED_UWP)
    /* (exit_now starts the app again as the dashboard) */
#elif defined(_WIN32)
    char exe[MAX_PATH], cmd[MAX_PATH + 4];
    GetModuleFileNameA(NULL, exe, sizeof(exe));
    snprintf(cmd, sizeof(cmd), "\"%s\"", exe);
    char ev_name[96];
    snprintf(ev_name, sizeof(ev_name), "Local\\xbased-dash-%lu-%llu", (unsigned long)GetCurrentProcessId(),
             (unsigned long long)GetTickCount64());
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, ev_name);
    SetEnvironmentVariableA("XBASED_READY", ev ? ev_name : NULL);
    PROCESS_INFORMATION pi;
    const bool ok = xb_spawn(exe, cmd, g_exe_dir, &pi);
    SetEnvironmentVariableA("XBASED_READY", NULL);
    if (!ok) {
        nc_log("xbased-app", "the dashboard couldn't start (error %lu)", GetLastError());
        if (ev) {
            CloseHandle(ev);
        }
        return;
    }
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    wait_next_run(ev, pi.hProcess);
    WinOf w = {pi.dwProcessId, NULL};
    EnumWindows(win_of, (LPARAM)&w);
    g_hand_to = w.h;
    CloseHandle(pi.hProcess);
#else
    /* the AppImage itself, not its mounted copy, which goes with this
     * session's first process */
    const char *ai = getenv("APPIMAGE");
    char self[PATH_MAX];
    const char *exe = ai && ai[0] ? ai : NULL;
    if (!exe) {
        const ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
        if (n <= 0) {
            return;
        }
        self[n] = 0;
        exe = self;
    }
    int rp[2] = {-1, -1};
    if (pipe(rp) == 0) {
        char fd[16];
        snprintf(fd, sizeof(fd), "%d", rp[1]);
        setenv("XBASED_READY_FD", fd, 1);
    }
    const pid_t pid = fork();
    if (pid == 0) {
        if (rp[0] >= 0) {
            close(rp[0]);
        }
        /* an AppImage run with --appimage-extract-and-run (no FUSE): the
         * dashboard the same way, or it couldn't mount itself */
        const char *ad = getenv("APPDIR");
        if (exe == ai && ad && strstr(ad, "/appimage_extracted_")) {
            setenv("APPIMAGE_EXTRACT_AND_RUN", "1", 1);
        }
        setsid();   /* a session of its own: not ended with the game's */
        execl(exe, exe, (char *)NULL);
        _exit(127);
    }
    unsetenv("XBASED_READY_FD");
    if (rp[1] >= 0) {
        close(rp[1]);
    }
    if (pid > 0 && rp[0] >= 0) {
        wait_next_run((void *)(intptr_t)(rp[0] + 1), (void *)(intptr_t)pid);
    }
    if (rp[0] >= 0) {
        close(rp[0]);
    }
#endif
}

/* asked: the menu's Quit to dashboard (else the window closed while the
 * menu was up, which ends a game started on its own as before) */
static void quit_to_dash(SDL_Window *win, bool asked)
{
    /* straight out: nothing of the run is taken back first (the
     * presenter's swapchain, the paused threads), so nothing can hold the
     * window */
    nc_log("xbased-app", "quit to the dashboard");
    if (asked && !dash_waiting()) {
        /* a dashboard of this data folder there already (the game started
         * on its own beside it): that one to the front, never a second
         * (win_session.h) */
        const long d = xs_dash_pid();
        if (d > 0 || d == -1) {
            nc_log("xbased-app", "the dashboard running (%ld) asked to come to the front", d);
            xs_raise_ask(d);
        } else {
            start_dashboard();
        }
    }
    if (!g_frame) {
        give_foreground(true);  /* else the frame hands it back (exit_now) */
    }
    SDL_HideWindow(win);
    exit_now(0);
}

/* the menu's Quit xbased (Interface > Quit from a game: Close xbased): no
 * dashboard started for a game started on its own, and one waiting for
 * this game closes too (DASH_EXIT_CLOSE, dash.c wait_child). A launcher
 * like LaunchBox gets its screen back (#502). */
static void close_xbased(SDL_Window *win)
{
    nc_log("xbased-app", "quit: xbased closes");
    const bool waited = dash_waiting();
    if (!g_frame) {
        give_foreground(true);
    }
    SDL_HideWindow(win);
    exit_now(waited ? DASH_EXIT_CLOSE : 0);
}

/* The in-game menu: the emulation paused, the menu drawn by the game's own
 * presenter over its picture, blurred (the overlay). Without the overlay:
 * the presenter off the window (its Vulkan surface dropped) while the
 * dashboard's renderer draws the menu over the last frame; then the
 * presenter takes the window back.
 * Over a network game the game goes on under it, its controllers let go: a
 * console held still there was dropped from the match by the others, who
 * played on (#642). */
static void ingame_menu(SDL_Window *win, bool *paused, bool minimized)
{
    if (SDL_GetAtomicInt(&g_core_state) != 1) {
        return;
    }
    if (nc_net_in_play()) {
        NcPadState none;
        memset(&none, 0, sizeof(none));
        for (unsigned i = 0; i < 4; i++) {
            nc_pad_set(i, &none);
        }
        nc_log("xbased-app", "in-game menu over a network game: the game goes on, its controllers let go");
    } else {
        pause_core(true);
        audio_pause(true);
    }
    mouse_hold(false);      /* the menu's pointer */
    gun_pointer(false);
    g_gun.buttons = 0;
    memset(g_gun.shot, 0, sizeof(g_gun.shot));
    int slot = 0;
    const char *title = strrchr(g_disc, '\\');
    if (ov_ok()) {
        ui_overlay_off();
        g_ov_up = false;
        g_notice[0] = 0;
        const int act = dash_ingame(win, g_key, g_drive_title[0] ? g_drive_title : title ? title + 1 : g_disc, NULL,
                                    &slot, live_cfg);
        pads_resync();
        play_pointer_off();
        nc_auto_resync();
        if (act == DASH_INGAME_QUIT || act == DASH_INGAME_EXIT) {
            fx_out();
            quit_to_dash(win, act == DASH_INGAME_QUIT);
        }
        if (act == DASH_INGAME_CLOSE) {
            fx_out();
            close_xbased(win);
        }
        if (act == DASH_INGAME_RESTART) {
            fx_out();
            run_again(NULL, false);
        }
        ui_overlay_off();
        g_ov_up = false;
        pause_core(held(*paused, minimized));
        audio_pause(held(*paused, minimized));
        char path[MAX_PATH + 64];
        snprintf(path, sizeof(path), "%s", cfg_global_path());
        Config global, game;
        cfg_load(&global, path);
        cfg_game_path(g_key, path, sizeof(path));
        cfg_load(&game, path);
        im_resolve(&g_map, &global, &game);
        pads_changed();
        apply_cfg(&global, &game, true);
        if (act == DASH_INGAME_SAVE) {
            save_state(slot);
        } else if (act == DASH_INGAME_LOAD) {
            load_state(slot);
        } else if (act == DASH_INGAME_TEST || act == DASH_INGAME_SERVICE || act == DASH_INGAME_TEST_SERVICE) {
            cabinet_press(act);
        } else if (act == DASH_INGAME_CARD) {
            card_toggle();
        }
        live_reload(&global, &game);
        return;
    }
    char pic[MAX_PATH + 32];
    snprintf(pic, sizeof(pic), "%smenu_frame.bmp", g_data_dir);
    remove(pic);
    hle_present_shot(pic);
    for (int i = 0; i < 30 && GetFileAttributesA(pic) == INVALID_FILE_ATTRIBUTES; i++) {
        nc_present_frame(&g_nw);
        SDL_Delay(5);
    }
    nc_present_frame(NULL);     /* the surface goes */
    const int act = dash_ingame(win, g_key, title ? title + 1 : g_disc, pic, &slot, NULL);
    pads_resync();
    remove(pic);
    if (act == DASH_INGAME_QUIT || act == DASH_INGAME_EXIT) {
        quit_to_dash(win, act == DASH_INGAME_QUIT);
    }
    if (act == DASH_INGAME_CLOSE) {
        close_xbased(win);
    }
    play_pointer_off();   /* the game doesn't use the mouse; the menu may have shown it */
    nc_auto_resync();
    /* the presenter back on the window before anything is shown or saved */
    SDL_Delay(50);
    nc_present_frame(&g_nw);
    pause_core(held(*paused, minimized));
    audio_pause(held(*paused, minimized));
    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), "%s", cfg_global_path());
    Config global, game;
    cfg_load(&global, path);
    cfg_game_path(g_key, path, sizeof(path));
    cfg_load(&game, path);
    im_resolve(&g_map, &global, &game);
    pads_changed();
    apply_cfg(&global, &game, true);
    switch (act) {
    case DASH_INGAME_SAVE:
        save_state(slot);
        break;
    case DASH_INGAME_LOAD:
        load_state(slot);
        break;
    case DASH_INGAME_RESTART:
        run_again(NULL, false);
        break;
    case DASH_INGAME_TEST:
    case DASH_INGAME_SERVICE:
    case DASH_INGAME_TEST_SERVICE:
        cabinet_press(act);
        break;
    case DASH_INGAME_CARD:
        card_toggle();
        break;
    default:
        break;
    }
    live_reload(&global, &game);
}

/* debug.xbased.state ("save:<slot>", "load:<slot>"), as the app's menu would */
static void state_request_poll(void)
{
    static char last[NC_PROP_VALUE_MAX];
    static bool primed;
    static unsigned n;
    if (n++ % 30) {
        return;
    }
    char v[NC_PROP_VALUE_MAX] = "";
    nc_prop_get("debug.xbased.state", v);
    if (!primed || !strcmp(v, last)) {
        primed = true;
        snprintf(last, sizeof(last), "%s", v);
        return;
    }
    snprintf(last, sizeof(last), "%s", v);
    if (!strncmp(v, "save:", 5)) {
        save_state(atoi(v + 5));
    } else if (!strncmp(v, "load:", 5)) {
        load_state(atoi(v + 5));
    }
}

/* ------------------------------------------------------------- main */

/* xbased.log beside the executable: a run the process started again (a
 * title's relaunch, a state loaded) goes on in the same log. */

/* The log emptied for a new session, then always written at its end: a
 * dashboard and the game beside it (or after it) share the file, and each
 * writing at its own place in it wrote over the other's lines. */
static void log_empty(const char *path, bool again)
{
    FILE *t = again ? NULL : fopen(path, "w");
    if (t) {
        fclose(t);
    }
}

static void log_setup(bool console, bool again)
{
    char path[MAX_PATH + 16];
    snprintf(path, sizeof(path), "%sxbased.log", g_data_dir);
#if defined(_WIN32) && !defined(XBASED_UWP)
    if (console && AllocConsole()) {
        freopen("CONOUT$", "w", stdout);
        freopen("CONOUT$", "w", stderr);
    } else {
        log_empty(path, again);
        freopen(path, "a", stderr);
    }
#elif defined(XBASED_UWP)
    (void)console;
    log_empty(path, again);
    FILE *f = fopen(path, "a");
    if (f) {
        setvbuf(f, NULL, _IONBF, 0);
        nc_log_set_file(f);
    }
    {
        /* a copy in Game Vault's shared logs folder (<Local>\Publishers\<publisher>\games\logs, the
         * "games" publisher cache folder beside this app's LocalState): Game Vault's problem reports
         * carry it, as they carry the other emulators' logs; xbased's own stayed in its LocalState */
        char mp[MAX_PATH + 64];
        snprintf(mp, sizeof(mp), "%s", g_data_dir);
        char *pk = strstr(mp, "\\Packages\\");
        if (pk) {
            snprintf(pk, sizeof(mp) - (size_t)(pk - mp), "\\Publishers\\w8c8c10g47ykp\\games\\logs");
            CreateDirectoryA(mp, NULL);
            strncat(mp, "\\Xbox (xbased).log", sizeof(mp) - strlen(mp) - 1);
            FILE *m = fopen(mp, again ? "a" : "w");
            if (m) {
                setvbuf(m, NULL, _IONBF, 0);
                nc_log_set_mirror(m);
            }
        }
    }
#else
    (void)console;
    log_empty(path, again);
    freopen(path, "a", stderr);
#endif
    setvbuf(stderr, NULL, _IONBF, 0);
}

/* The file dialog's answer (SDL calls back on a thread of its own). */
static SDL_AtomicInt g_dialog_done;
static char g_dialog_path[1024];

static void SDLCALL dialog_cb(void *ud, const char *const *list, int filter)
{
    if (list && list[0]) {
        snprintf(g_dialog_path, sizeof(g_dialog_path), "%s", list[0]);
    }
    SDL_SetAtomicInt(&g_dialog_done, 1);
}

static const char *pick_disc(void)
{
    static const SDL_DialogFileFilter filters[] = {
        {"Xbox disc images (*.iso, *.xiso)", "iso;xiso"},
        {"All files", "*"},
    };
    SDL_ShowOpenFileDialog(dialog_cb, NULL, NULL, filters, 2, NULL, false);
    while (!SDL_GetAtomicInt(&g_dialog_done)) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
        }
        SDL_Delay(20);
    }
    return g_dialog_path[0] ? g_dialog_path : NULL;
}

#include "xbased_version.h"         /* XBASED_VERSION (cmake/app_win.cmake) */

static void rm_tree(const char *path)
{
    DIR *d = opendir(path);
    if (!d) {
        remove(path);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) {
            continue;
        }
        char p[1400];
        snprintf(p, sizeof(p), "%s/%s", path, e->d_name);
        struct stat st;
        if (!stat(p, &st) && S_ISDIR(st.st_mode)) {
            rm_tree(p);
        } else {
            remove(p);
        }
    }
    closedir(d);
    rmdir(path);
}

/* "a.b.c" at least 1.2.36 */
static bool version_from_1236(const char *v)
{
    int a = 0, b = 0, c = 0;
    if (sscanf(v, "%d.%d.%d", &a, &b, &c) < 2) {
        return false;
    }
    return a > 1 || (a == 1 && (b > 2 || (b == 2 && c >= 36)));
}

/* The shader caches (hle_spirv*, hle_pipeline_cache) from another version
 * go: each update starts them again, so nothing a build before kept is used
 * (they are keyed by their content, and old entries only took space). The
 * version they were made with: hle/version.txt. The pipeline records
 * (hle_pipelines, the list of a game's pipelines its prebuild makes before
 * it starts) stay: gone with the rest, each game's first run after an
 * update built them all again as it drew, and those that took long held
 * its frames (House of the Dead III at 53 to 57 fps through a level with
 * new shaders waited for, 280 of its 1590 over 20 ms, #648). A record of a
 * key that changed doesn't load (pipeasync.c's REC_VERSION); those from
 * before 1.2.36, whose pixel keys were another layout's under the same
 * number, go with the rest. */
static void shader_cache_by_version(const char *base)
{
    if (!base) {
        return;
    }
    char vf[1200], seen[64] = "";
    snprintf(vf, sizeof(vf), "%s/version.txt", base);
    FILE *f = fopen(vf, "r");
    if (f) {
        if (fgets(seen, sizeof(seen), f)) {
            seen[strcspn(seen, "\r\n")] = 0;
        }
        fclose(f);
    }
    if (!strcmp(seen, XBASED_VERSION)) {
        return;
    }
    DIR *d = opendir(base);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strncmp(e->d_name, "hle_spirv", 9) || !strcmp(e->d_name, "hle_pipeline_cache") ||
                (!strcmp(e->d_name, "hle_pipelines") && !version_from_1236(seen))) {
                char p[1300];
                snprintf(p, sizeof(p), "%s/%s", base, e->d_name);
                rm_tree(p);
            }
        }
        closedir(d);
    }
    f = fopen(vf, "w");
    if (f) {
        fprintf(f, "%s\n", XBASED_VERSION);
        fclose(f);
    }
    nc_log("xbased-app", "shader caches of %s cleared (%s)%s", seen[0] ? seen : "an earlier version", XBASED_VERSION,
           version_from_1236(seen) ? ", the games' pipeline records kept" : "");
}
#ifdef _WIN32
#define NC_PLATFORM_NAME "Windows"
#else
#define NC_PLATFORM_NAME "Linux"
#endif

/* A shortcut pressed (down) or let go: only fast forward lasts while held;
 * slot: quick save and load's (Shift with the key: 2) */
static int g_pad_held_hk = -1, g_pad_held_code;
static bool g_guide_alone;      /* Guide pressed, nothing with it yet: a tap opens the menu */

/* Ctrl, Alt, Shift and the Windows key let go, as the window gains or loses
 * the keyboard: Alt+Tab away leaves Alt's release with the other window, and
 * SDL went on taking Alt as held (#276), the F keys' shortcuts never matching
 * and Enter alone switching to full screen. A key held as the window comes
 * back sets them again as it repeats. */
static void mods_released(void)
{
    SDL_SetModState(SDL_GetModState() & ~(SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_SHIFT | SDL_KMOD_GUI));
}

/* A key's Ctrl, Alt and Shift as the keyboard holds them now (Windows: the
 * run's window sits inside the frame's, and its focus events may not come
 * when Alt+Tab takes the frame away), else as SDL tracked them. */
static SDL_Keymod mods_held(SDL_Keymod m)
{
#if defined(_WIN32) && !defined(XBASED_UWP)
    m &= ~(SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_SHIFT);
    m |= (GetAsyncKeyState(VK_CONTROL) & 0x8000) ? SDL_KMOD_LCTRL : 0;
    m |= (GetAsyncKeyState(VK_MENU) & 0x8000) ? SDL_KMOD_LALT : 0;
    m |= (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? SDL_KMOD_LSHIFT : 0;
#endif
    return m;
}

/* Fast forward: its shortcut held, or the toggle's on (#404), never in
 * online mode (the console's pace only): frames as fast as they come, its
 * sign in the picture's corner; off, the run's frame rate setting again */
static bool g_ff_hold, g_ff_on;

static void ff_apply(void)
{
    const bool on = (g_ff_hold || g_ff_on) && !g_online;
    if (!g_online) {
        nc_prop_set("debug.xbased.uncap", on || g_uncap ? "1" : "0");
        char cap[16];
        snprintf(cap, sizeof(cap), "%d", on ? 0 : g_fps_cap);
        nc_prop_set("debug.xbased.fpscap", cap);
    }
    hle_present_set_ff(on);
}

/* The frame rate's counter on or off (its shortcut, #468), on again at the
 * level it had (the number alone, off from the start): its setting
 * changed where it is set, the game's file if the game has it, else
 * xbased.ini, so the menu shows it as it is and the next run starts so. */
static void fps_toggle(void)
{
    static int last = 1;
    if (nc_osd_level()) {
        last = nc_osd_level();
    }
    const int level = nc_osd_level() ? 0 : last;
    Config global, game;
    cfg_load(&global, cfg_global_path());
    Config *c = &global;
    if (g_key[0]) {
        char path[MAX_PATH + 64];
        cfg_game_path(g_key, path, sizeof(path));
        cfg_load(&game, path);
        if (cfg_get(&game, "showfps")) {
            c = &game;
        }
    }
    char v[8];
    snprintf(v, sizeof(v), "%d", level);
    cfg_set(c, "showfps", v);
    cfg_save(c);
    nc_osd_set_level(level);
    nc_log("xbased-app", "frame rate %s", level ? "shown" : "hidden");
}

static void hotkey_do(SDL_Window *win, int h, bool down, int slot, bool *paused, bool minimized)
{
    if (!down) {
        if (h == IM_HK_TURBO) {
            g_ff_hold = false;
            ff_apply();
        } else if (h == IM_HK_TEST || h == IM_HK_SERVICE) {
            cabinet_key(h == IM_HK_SERVICE, false);
        }
        return;
    }
    switch (h) {
    case IM_HK_TEST:
    case IM_HK_SERVICE:
        cabinet_key(h == IM_HK_SERVICE, true);
        break;
    case IM_HK_FULL:
        if (g_frame) {
            nc_frame_toggle_fullscreen(g_frame);
            break;
        }
        fs_mode(win);
        SDL_SetWindowFullscreen(win, !(SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN));
        break;
    case IM_HK_PAUSE:
        if (!*paused && nc_net_in_play()) {
            notice(T(S_NO_PAUSE_NET), NULL);    /* the others play on (#642) */
            nc_log("xbased-app", "not paused: a network game");
            break;
        }
        *paused = !*paused;
        pause_core(held(*paused, minimized));
        audio_pause(held(*paused, minimized));
        nc_log("xbased-app", "%s", *paused ? "paused" : "resumed");
        break;
    case IM_HK_SAVE:
        save_state(slot);
        break;
    case IM_HK_LOAD:
        load_state(slot);
        break;
    case IM_HK_TURBO:
        g_ff_hold = true;       /* while held */
        ff_apply();
        break;
    case IM_HK_TURBO_TOGGLE:
        g_ff_on = !g_ff_on && !g_online;
        nc_log("xbased-app", "fast forward %s", g_ff_on ? "on" : "off");
        ff_apply();
        break;
    case IM_HK_SHOT:
#ifndef XBASED_UWP
        screenshot();   /* (the Xbox: its own captures, a shortcut set before left unused) */
#endif
        break;
    case IM_HK_MENU:
        ingame_menu(win, paused, minimized);
        break;
    case IM_HK_FPS:
        fps_toggle();
        break;
    default:
        break;
    }
}

/* The in-game menu's full screen key (dash.c): the frame's */
static void frame_fullscreen(void)
{
    nc_frame_toggle_fullscreen(g_frame);
}

/* -h, --help: what the command line takes (#226). Windows: into the console
 * it was started from, if any, else a message box. */
static const char k_usage[] =
    "xbased " XBASED_VERSION ", an original Xbox emulator\n"
    "\n"
    "Usage: xbased [options] [disc image]\n"
    "\n"
    "  -i, --input FILE     the disc image to play (.iso, .xiso, .chd, .cci), or nbd://host:port/export\n"
    "  -c, --config FILE    the settings file to use instead of xbased.ini\n"
    "  -h, --help           this help\n"
    "\n"
    "With no disc image the dashboard opens. Options of the form name=value\n"
    "(or a lone name for a switch), the same as xbased.ini's lines:\n"
    "  fullscreen=0|1       start in a window or full screen\n"
    "  scale=N              internal resolution (1 to 8)\n"
    "  aspect=auto|4:3|16:9|stretch\n"
    "  upscale=bilinear|fsr, fxaa=0|1, smooth2d=0|1, crt=N\n"
    "  downsample=0|1|2|4   the picture averaged to the console's resolution (times N) first\n"
    "  shaders=hybrid|async|sync\n"
    "  uncap, fpscap=N      the frame rate lifted, up to N a second\n"
    "  online               online mode: the console's frame rate and speed, no mods or cheats\n"
    "  lang=N               the console's language (1 English ... 9 Portuguese)\n"
    "  loadstate=FILE       start from a save state\n"
    "  hdd=DIR              the hard disk folder\n"
    "  mod=ID, cheat=NAME   a mod or cheat of the game's on\n"
    "  net=off|nat|lan|kai  the network\n"
    "  dash                 the Xbox dashboard from the hard disk (no disc)\n"
    "  pick                 choose a disc image in a file dialog\n"
    "  console              a console window with the log (it always goes to xbased.log)\n";

static void show_usage(void)
{
#ifdef _WIN32
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE && GetFileType(out) != FILE_TYPE_UNKNOWN &&
        GetFileType(out) != FILE_TYPE_CHAR) {
        DWORD put = 0;
        WriteFile(out, k_usage, (DWORD)strlen(k_usage), &put, NULL);    /* a pipe or a file the shell redirected to */
        return;
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE *f = freopen("CONOUT$", "w", stdout);
        if (f) {
            fputs("\n", stdout);
            fputs(k_usage, stdout);
            fflush(stdout);
            return;
        }
    }
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "xbased", k_usage, NULL);
#else
    fputs(k_usage, stdout);
#endif
}

/* The command line's -h, -c and -i forms (#226) taken out of argv: -c sets
 * the settings file (XBASED_CONFIG, inherited by the runs it starts), -i's
 * image stays as the disc argument. False: only the help was asked for. */
static bool short_options(int *argc, char **argv)
{
    int n = 1;
    for (int i = 1; i < *argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-h") || !strcmp(a, "--help") || !strcmp(a, "/?") || !strcmp(a, "-?")) {
            show_usage();
            return false;
        }
        const char *cfg = NULL;
        if ((!strcmp(a, "-c") || !strcmp(a, "--config")) && i + 1 < *argc) {
            cfg = argv[++i];
        } else if (!strncmp(a, "--config=", 9)) {
            cfg = a + 9;
        }
        if (cfg) {
            char full[4096];
#ifdef _WIN32
            if (!_fullpath(full, cfg, sizeof(full))) {
                snprintf(full, sizeof(full), "%s", cfg);
            }
            char env[4200];
            snprintf(env, sizeof(env), "XBASED_CONFIG=%s", full);
            _putenv(env);
#else
            if (!realpath(cfg, full)) {
                snprintf(full, sizeof(full), "%s", cfg);   /* a file not made yet */
            }
            setenv("XBASED_CONFIG", full, 1);
#endif
            continue;
        }
        if ((!strcmp(a, "-i") || !strcmp(a, "--input")) && i + 1 < *argc) {
            argv[n++] = argv[++i];
            continue;
        }
        if (!strncmp(a, "--input=", 8)) {
            argv[n++] = (char *)a + 8;
            continue;
        }
        argv[n++] = argv[i];
    }
    *argc = n;
    return true;
}

#ifdef XBASED_UWP
/* The Xbox's entry: the run the one before left (uwp.h), the guest's
 * addresses held for a game's before anything else (SDL, the app's
 * window), then SDL runs the app (a CoreWindow) and calls xb_main. */
static int xb_main(int argc, char *argv[]);
static int g_uwp_argc;
static char **g_uwp_argv;

static int SDLCALL uwp_app_main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    uwp_app_started();
    return xb_main(g_uwp_argc, g_uwp_argv);
}

int main(int argc, char *argv[])
{
    char **next = NULL;
    const int n = uwp_next_run(argc > 0 ? argv[0] : "xbased", &next);
    /* (a start from the console's menu: no arguments of ours, only the
     * app's activation, -ServerName:App.AppX...mca, no disc) */
    g_uwp_argc = n > 0 ? n : argc > 1 ? 1 : argc;
    g_uwp_argv = n > 0 ? next : argv;
    /* (the dashboard's too: its game runs in this process, dash_uwp_go) */
    nc_vm_reserve_early();
    return SDL_RunApp(g_uwp_argc, g_uwp_argv, uwp_app_main, NULL);
}

static DWORD WINAPI gv_mark_good(void *unused)
{
    (void)unused;
    Sleep(45000);
    g_gv_base->mark_good();
    return 0;
}

__declspec(dllexport) int xbased_top_main(const XbBaseApi *api)
{
    static char exe[] = "xbased.exe";
    static char *argv[] = {exe, NULL};
    g_gv_base = api;
    if (api->version >= 2) {
        gv_run_state("running");
        if (api->set_crash_filter) {
            api->set_crash_filter(gv_crash_filter);
        }
        if (api->mark_good) {
            HANDLE t = CreateThread(NULL, 0, gv_mark_good, NULL, 0, NULL);
            if (t) {
                CloseHandle(t);
            }
        }
    }
    return main(1, argv);
}

static int xb_main(int argc, char *argv[])
#else
int main(int argc, char *argv[])
#endif
{
#if defined(_WIN32) && !defined(XBASED_UWP)
    if (argc > 1 && !strcmp(argv[1], "frame")) {
        return nc_frame_main(argc, argv);      /* the game's frame (win_frame.h) */
    }
    xb_aslr_check();    /* Windows' first memory where the guest's goes: run again without (win_aslr.h) */
#endif
    if (!short_options(&argc, argv)) {
        return 0;
    }
    /* The gamepads with the window in the background (the dashboard behind a
     * launcher, a game after a click elsewhere): as the environment's, which
     * SDL takes where the hint set at run time didn't (a virtual gamepad's
     * moves behind another window were dropped with it), inherited by the
     * game's process. */
    if (!getenv("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS")) {
#ifdef _WIN32
        _putenv("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS=1");
#else
        setenv("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1", 0);
#endif
        SDL_SetEnvironmentVariable(SDL_GetEnvironment(), "SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1", false);
    }
    exe_dir();
#ifdef _WIN32
    gv_net_default();
#endif
    read_ini();
    g_ncfg_args = g_nargs;
    const char *disc = NULL;
    for (int i = 1; i < argc; i++) {
        if (!disc && !strchr(argv[i], '=') && strcmp(argv[i], "uncap") && strcmp(argv[i], "relaunch") &&
            strcmp(argv[i], "fullscreen") && strcmp(argv[i], "console") && strcmp(argv[i], "dash")) {
            disc = argv[i];
        } else {
            add_arg(argv[i]);
            if (g_ncmdline < MAX_ARGS && argv[i][0]) {
                g_cmdline[g_ncmdline++] = strdup(argv[i]);
            }
        }
    }
    bool log_kept = false;  /* a dashboard opened beside a game playing: the game's log stays */
#ifndef XBASED_UWP
    {
        /* one dashboard and one game at a time a data folder (#590,
         * win_session.h): before the log (the one playing's left as it is)
         * and the frame's window */
        const bool dash_only = !opt_flag("dash") && !opt_flag("pick") && (!disc || !strcmp(disc, "none"));
        if (dash_only ? !xs_dash_claim() : !xs_game_claim()) {
            if (!dash_only) {
                nc_log("xbased-app", "a game of this data folder runs already: this one goes");
            }
            return 0;
        }
        log_kept = dash_only && xs_game_running();
    }
#endif
    if (disc && strcmp(disc, "none")) {
        nc_vm_reserve_early();      /* the guest's addresses before SDL and the window's hooks (#321) */
    }
    bool again = opt_flag("relaunch");
    for (int i = 0; i < g_nargs; i++) {
        again |= !strncmp(g_args[i], "loadstate=", 10);
    }
#ifndef _WIN32
    {
        /* a game's run, X11: this process stays as the session's frame, a
         * child of it goes on as the run (win_frame.h); frame=0, the
         * dashboard or a disc to pick: as before */
        const char *fv = opt_value("frame");
        const char *fr = opt_value("fsrate");
        if (disc && strcmp(disc, "none") && !opt_flag("pick") && (!fv || strcmp(fv, "0"))) {
            nc_frame_fork(want_fullscreen(), fr && !strcmp(fr, "60"));
            nc_frame_watch();
        }
    }
#endif
    log_setup(opt_flag("console"), again || log_kept);
    if (again) {
        nc_log("xbased-app", "---- started again (%s)", opt_flag("relaunch") ? "the title's relaunch" : "a state loaded");
    } else if (log_kept) {
        nc_log("xbased-app", "---- the dashboard, opened beside the game playing");
    }
    nc_log("xbased-app", "xbased " XBASED_VERSION " (an original Xbox emulator by crazyriddler), " NC_PLATFORM_NAME);
    nc_win_mods_cleanup(g_exe_dir);     /* what an update took away (win_mods.h) */

    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
#ifdef XBASED_UWP
    /* SDL3-uwp's one joystick driver, Windows.Gaming.Input: off unless asked
     * (no controller worked on the console) */
    SDL_SetHint(SDL_HINT_JOYSTICK_WGI, "1");
#endif
    /* SDL's own PS3 drivers, off unless asked, the DualShock 3's buttons'
     * pressure with them (input_map.c pad_pressure, #420). Windows: the one
     * for Sony's driver (sixaxis.sys) and DsHidMini's SXS mode, which takes
     * the pad's state as a feature report. The other one with it took every
     * DualShock 3 first, being first in SDL's list, and reads them as their
     * USB reports: none from those two drivers, no pressure (#634). Linux:
     * that one, through hidraw. PCSX2 asks for them the same way. */
#ifdef _WIN32
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS3_SIXAXIS_DRIVER, "1");
#else
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS3, "1");
#endif
#ifndef _WIN32
    /* PulseAudio's API first: PipeWire desktops serve it too, and where
     * PipeWire's own is missing (WSLg) SDL waits half a minute on it */
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "pulseaudio,pipewire,alsa");
#endif
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        fatal_box("xbased", SDL_GetError());
        return 1;
    }
#ifdef XBASED_UWP
    uwp_tv_mode_restore();      /* the console's own TV mode, not SDL-uwp's sharpest (uwp.h) */
#endif
#ifndef _WIN32
    {
        /* a hangup (the terminal xbased was started from, closed) taken as
         * SDL takes SIGTERM: a quit, the windows taken down first
         * (xs_wl_settle), not an end in the middle of things */
        struct sigaction hup;
        if (sigaction(SIGHUP, NULL, &hup) == 0 && hup.sa_handler == SIG_DFL) {
            signal(SIGHUP, on_hangup);
        }
    }
#endif
#ifdef XBASED_UWP
    SDL_AddEventWatch(gv_lifecycle, NULL);
    /* the app's activation comes as an event: SDL activates its CoreWindow
     * (the console's splash screen goes) only as events are taken. Taken
     * here, before anything waits (the dashboard's sound device opening
     * waited for good with the splash screen up). */
    for (int i = 0; i < 20; i++) {
        SDL_PumpEvents();
        SDL_Delay(5);
    }
    gv_link_poll();     /* started by Game Vault's link: its game */
#endif
    {
        char db[MAX_PATH + 32];
        snprintf(db, sizeof(db), "%sgamecontrollerdb.txt", g_exe_dir);
        const int n = SDL_AddGamepadMappingsFromFile(db);
        if (n > 0) {
            nc_log("xbased-app", "%d gamepad mappings from %s", n, db);
        }
    }
    bool app_type = false;
#ifdef XBASED_UWP
    if (uwp_mem_limit() && uwp_mem_limit() < (2048ull << 20)) {
        /* Dev Home's App type (1 GB): no game, only the dashboard's notice
         * and its OK, which closes the app (dash.c app_type_check, #734) */
        nc_log("xbased-app", "App type: the dashboard's notice only%s", disc ? ", the game asked for left" : "");
        disc = NULL;
        app_type = true;
    }
#endif
    /* "dash" with no disc: the Xbox dashboard from the hard disk's C: drive,
     * the tray empty (its Xbox Live account pages, its settings) */
    const bool xbox_dash = !app_type && opt_flag("dash") && (!disc || !strcmp(disc, "none"));
    if (!xbox_dash && (!disc || !strcmp(disc, "none"))) {
        if (!app_type && opt_flag("pick")) {
            disc = pick_disc();
            if (!disc) {
                return 0;
            }
        } else {
            /* the dashboard: the library and settings; each game in a process of its own */
            SDL_Window *dw = SDL_CreateWindow("xbased", 1280, 720,
                                              SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY |
                                                  (want_fullscreen() ? SDL_WINDOW_FULLSCREEN : 0));
            if (!dw) {
                fatal_box("xbased", SDL_GetError());
                return 1;
            }
            char exe[MAX_PATH];
            GetModuleFileNameA(NULL, exe, sizeof(exe));
            const int r = dash_run(dw, exe);
#ifdef XBASED_UWP
            const char *go_extra = NULL;
            if (dash_uwp_go(&disc, &go_extra)) {
                /* the game chosen there, in this process: the options again
                 * as the dashboard left them, its window the game's */
                nc_log("xbased-app", "---- the game, in the dashboard's process");
                g_nargs = 0;
                g_ncmdline = 0;
                read_ini();
                g_ncfg_args = g_nargs;
                if (go_extra) {
                    add_arg(go_extra);
                    g_cmdline[g_ncmdline++] = strdup(go_extra);
                }
                g_dash_win = dw;
            } else {
                /* the Xbox: xbased's Exit closes the app now, SDL left as it
                 * is (the window's end, SDL_Quit and the return after them
                 * left the process waiting behind a black screen) */
                fflush(NULL);
                uwp_note_clear();
                uwp_exit();
                TerminateProcess(GetCurrentProcess(), (UINT)r);
            }
#else
            xs_dash_drop();
            xs_wl_settle();
            SDL_DestroyWindow(dw);
            SDL_Quit();
            return r;
#endif
        }
    }
    static char nbd_marker[MAX_PATH + 32];
    if (!xbox_dash && nc_nbd_is_uri(disc)) {
        /* an NBD server's image (nbd://host:port/export: GDOX's drive, #236):
         * the disc is a marker file naming it, which every opening of the
         * disc reads to share the one connection (core/nbd_image.h) */
        snprintf(nbd_marker, sizeof(nbd_marker), "%snbd_disc.txt", g_data_dir);
        if (!nc_nbd_marker_write(nbd_marker, disc)) {
            fatal_box("xbased", "Can't write the NBD disc's marker file in the data folder.");
            return 1;
        }
        nc_log("xbased-app", "disc from %s", disc);
        disc = nbd_marker;
    }
    if (!xbox_dash) {
        snprintf(g_disc, sizeof(g_disc), "%s", disc);
        {
            /* a folder with an ISO attacher's default.xbe beside the game's
             * image, as a modded Xbox keeps them: the image (#367) */
            char img[MAX_PATH * 2];
            if (nc_fold_attached_image(g_disc, img, sizeof(img))) {
                nc_log("xbased-app", "%s: an attacher's folder, its image %s", g_disc, img);
                snprintf(g_disc, sizeof(g_disc), "%s", img);
            }
        }
        char drive[1024];
        bool drive_ok = true;
        if (nc_gdox_marker_id(g_disc, drive, sizeof(drive))) {
            /* the disc in a drive (#606): opened once for the whole run,
             * every opening of the disc after sharing it (core/gdox_image.h) */
            g_real_drive = true;
            g_drive_fd = open(g_disc, O_RDONLY | O_BINARY);
            drive_ok = g_drive_fd >= 0 && nc_gdox_attach(g_drive_fd);
        }
        game_options(g_disc);
        if (g_real_drive) {
            if (!drive_ok) {
                char why[400], msg[600];
                nc_gdox_last_error(why, sizeof(why));
                nc_log("xbased-app", "the drive's disc can't be opened: %s", why[0] ? why : "-");
                snprintf(msg, sizeof(msg), "%s%s%s", T(S_DRIVE_FAILED), why[0] ? "\n\n" : "", why);
                fatal_box("xbased", msg);
                return 1;
            }
            dash_set_real_drive(true);
            nc_log("xbased-app", "disc: the one in the drive %s", drive);
        }
        /* an extracted game: its folder (or default.xbe) read as the disc it makes */
        char xbe[MAX_PATH * 2];
        nc_fold_note_disc(g_disc);  /* Game Vault: a Chihiro GD-ROM's path, where its handle's can't be read */
        g_disc_fd = open(nc_fold_xbe_path(g_disc, xbe, sizeof(xbe)) ? xbe : g_disc, O_RDONLY | O_BINARY);
        if (g_disc_fd < 0) {
            nc_log("xbased-app", "can't open the disc %s", g_disc);
        }
    } else {
        /* the controls as a game's (game_options), xbased.ini's alone: left
         * unresolved, the Xbox dashboard got no controller until the in-game
         * menu resolved them on Resume (#124) */
        char path[MAX_PATH + 16];
        snprintf(path, sizeof(path), "%s", cfg_global_path());
        Config global, none;
        cfg_load(&global, path);
        memset(&none, 0, sizeof(none));
        im_resolve(&g_map, &global, &none);
    }
    char hdd[1024];
    const char *hv = opt_value("hdd");
    if (hv) {
        snprintf(hdd, sizeof(hdd), "%s", hv);
    } else {
        snprintf(hdd, sizeof(hdd), "%shdd", g_data_dir);
    }
    make_hdd(hdd);
#ifdef _WIN32
    gv_import_saves(hdd, disc);     /* Game Vault: xemu's saves of this game, the first time */
    gv_xnet(hdd);                   /* Game Vault: the game's Xbox Live network (Insignia or XB Online) */
#ifdef XBASED_UWP
    {
        char rem[64];
        if (GetEnvironmentVariableA("XBASED_GVREMOTE", rem, sizeof(rem)) && rem[0]) {
            SetEnvironmentVariableA("XBASED_GVREMOTE", NULL);   /* this run's only (a relaunch is not the phone's) */
            gv_remote_start(rem);
        }
    }
#endif
    if (xi_gv_keys_on(hdd)) {
        /* a console Game Vault made xemu's: a retail kernel's title keys, in every run (its saves are xemu's kind) */
        uint8_t ck[16];
        if (xi_gv_cert_key(ck)) {
            nc_kernel_set_cert_key(ck);
            nc_log("xbased-app", "Game Vault: retail title keys (xemu's console)");
        }
        memset(ck, 0, sizeof(ck));
    }
#endif
    {
        /* cache.clear=1: the cache partitions emptied before each game, as
         * a console's cache cleared (the game's files from the disc again,
         * not an older copy; #308). Not on the title's own relaunch: the
         * game is the same one, and what it copied to its cache before it
         * is what it reads after (Splinter Cell Chaos Theory's 33 mission
         * files copied after the briefing, its mission hung without them,
         * #675) */
        const char *cc = opt_value("cache.clear");
        if (cc && strcmp(cc, "0") && !opt_flag("relaunch")) {
            const int n = cfg_clear_game_cache(hdd);
            nc_log("xbased-app", "game cache (partitions 3 to 5) cleared: %d file(s) removed", n < 0 ? 0 : n);
        }
    }
    if (g_title_id) {
        /* downloaded content and title updates copied in by hand: signed for this console */
        const int resigned = xi_resign_downloads(hdd, g_title_id);
        if (resigned) {
            nc_log("xbased-app", "%d downloaded content file(s) of %08x re-signed for this console", resigned, g_title_id);
        }
    }
    nc_io_set_hdd_root(hdd);
    {
        char base[1100];
        snprintf(base, sizeof(base), "%s/../hle", hdd);
        mkdir(base, 0775);
        setenv("XBASED_NATIVE_BASE", base, 0);
        shader_cache_by_version(getenv("XBASED_NATIVE_BASE"));
    }

    NcOptions opt;
    nc_options_init(&opt);
    for (int i = 0; i < g_nargs; i++) {
        const char *a = g_args[i];
        if (!strcmp(a, "online") || (!strncmp(a, "online=", 7) && strcmp(a + 7, "0"))) {
            g_online = true;
        }
    }
    if (g_online) {
        int dropped = 0;
        for (int i = 0; i < g_nargs; i++) {
            char *a = g_args[i];
            if (!strcmp(a, "uncap") || !strncmp(a, "uncap=", 6) || !strncmp(a, "fpscap=", 7) ||
                !strncmp(a, "xcheat=", 7) || !strncmp(a, "mod=", 4) || !strncmp(a, "cheat=", 6)) {
                a[0] = 0;
                dropped++;
            }
        }
        nc_log("xbased-app", "online mode: original frame rate and speed, no patches, mods or cheats (%d settings "
               "left out)", dropped);
    }
    HleCalib cal = {0};     /* the picture's calibration (#692): the global values, then the game's */
    for (int i = 0; i < g_nargs; i++) {
        const char *a = g_args[i];
        char resolved[2400];
        if (!strncmp(a, "xcheat=", 7) && a[7] && a[7] != '/' && a[7] != '\\' && a[8] != ':') {
            /* a cheat file under cheats/ (the shipped ones beside the
             * executable, the user's in the data folder) */
            char p[1300];
            snprintf(p, sizeof(p), "%s", a + 7);
            char *bar = strrchr(p, '|');
            const char *states = bar ? bar + 1 : "";
            if (bar) {
                *bar = 0;
            }
            char full[1400];
            snprintf(full, sizeof(full), "%s%s", g_data_dir, p);
            if (access(full, 0) != 0) {
                snprintf(full, sizeof(full), "%s%s", g_exe_dir, p);
            }
            snprintf(resolved, sizeof(resolved), "xcheat=%s|%s", full, states);
            a = resolved;
        }
        if (nc_option(&opt, a)) {
            continue; /* the core's */
        }
        if (!strncmp(a, "aspect=", 7)) {
            const char *v = a + 7;
            nc_present_set_aspect(!strcmp(v, "4:3")       ? NC_ASPECT_4_3
                                  : !strcmp(v, "16:9")    ? NC_ASPECT_16_9
                                  : !strcmp(v, "stretch") ? NC_ASPECT_STRETCH
                                                          : NC_ASPECT_AUTO);
        } else if (!strncmp(a, "overscan=", 9)) {
            nc_present_set_overscan(atoi(a + 9));
        } else if (!strncmp(a, "maxfps=", 7)) {
            g_maxfps = !strcmp(a + 7, "refresh") ? -1 : atoi(a + 7);
        } else if (!strncmp(a, "fsrate=", 7)) {
            g_fs60 = !strcmp(a + 7, "60");
        } else if (!strncmp(a, "croph=", 6)) {
            g_crop[0] = atoi(a + 6);
            nc_present_set_crop(g_crop[0], g_crop[1]);
        } else if (!strncmp(a, "cropv=", 6)) {
            g_crop[1] = atoi(a + 6);
            nc_present_set_crop(g_crop[0], g_crop[1]);
        } else if (!strncmp(a, "fxaa=", 5)) {
            nc_present_set_fxaa(atoi(a + 5) != 0);
        } else if (!strncmp(a, "smooth2d=", 9)) {
            nc_present_set_smooth2d(atoi(a + 9) != 0);
        } else if (!strncmp(a, "upscale=", 8)) {
            nc_present_set_upscale(nc_upscale_from_name(a + 8));
        } else if (!strncmp(a, "downsample=", 11)) {
            nc_present_set_down(atoi(a + 11));
        } else if (!strncmp(a, "crt=", 4)) {
            presets_set(a + 4, NULL, -1);
        } else if (!strncmp(a, "signal=", 7)) {
            presets_set(NULL, a + 7, -1);
#ifndef XBASED_UWP
        } else if (!strncmp(a, "bfi=", 4)) {
            presets_set(NULL, NULL, atoi(a + 4));
#endif
        } else if (!strncmp(a, "vsync=", 6)) {
            hle_present_set_vsync(atoi(a + 6));
        } else if (!strncmp(a, "cal.range=", 10)) {
            cal.limited = !strcmp(a + 10, "limited");
        } else if (!strncmp(a, "cal.bright=", 11)) {
            cal.bright = atoi(a + 11);
        } else if (!strncmp(a, "cal.contrast=", 13)) {
            cal.contrast = atoi(a + 13);
        } else if (!strncmp(a, "cal.sat=", 8)) {
            cal.sat = atoi(a + 8);
        } else if (!strncmp(a, "cal.gamma=", 10) || !strncmp(a, "brightness=", 11)) {
            cal.gamma = atoi(strchr(a, '=') + 1);   /* (brightness: 1.3.4's of a game, the same curve) */
        } else if (!strncmp(a, "volume=", 7)) {
            g_volume = atoi(a + 7) / 100.0f;
            nc_audio_set_volume(g_volume);
        } else if (!strncmp(a, "showfps=", 8)) {
            nc_osd_set_level(atoi(a + 8));
        } else if (!strncmp(a, "loadram=", 8)) {
#ifndef XBASED_UWP
            g_loadram = atoi(a + 8) != 0;   /* (the Xbox: its app's 5 GB don't hold a game's image) */
#endif
        } else if (!strncmp(a, "mutebg=", 7)) {
#ifndef XBASED_UWP
            g_mute_bg = atoi(a + 7) != 0;
#endif
        }
    }
    hle_present_set_calib(&cal);
    if (g_online) {
        nc_win_mods_cleanup(g_exe_dir);     /* none of the mods, the widescreen database's included */
    } else {
        nc_win_mods_prepare(g_exe_dir, g_disc_fd, g_args, g_nargs);
    }
    g_cap_own = opt.fps_cap;
    if (opt.uncap && opt.fps_cap <= 0 && g_maxfps != 0) {
        /* uncapped with no limit of the game's own: the global one, never
         * under 60 (games without a frame cap of their own ran at hundreds) */
        opt.fps_cap = g_maxfps < 0 ? display_hz(NULL) : g_maxfps < 60 ? 60 : g_maxfps;
    }
    nc_options_apply(&opt);
    g_uncap = opt.uncap;
    g_fps_cap = opt.fps_cap;
    live_baseline();
    {
        /* a reload's state (reload_start): gone once this run plays */
        const char *ls = opt_value("loadstate");
        const size_t ln = ls ? strlen(ls) : 0;
        if (ln > 11 && !strcmp(ls + ln - 11, "/reload.hxs")) {
            snprintf(g_reload_tmp, sizeof(g_reload_tmp), "%s", ls);
        }
    }
#ifdef _WIN32
    {
        /* Game Vault's widescreen patch on: the console set to widescreen too (the game draws 16:9 only then), and
         * the picture 16:9, as Game Vault's xemu does */
        const char *gp = getenv("XBASED_GVPATCHES");
        if (!g_online && gp && strstr(gp, "widescreen")) {
            const int64_t had = opt.video;
            opt.video = (opt.video >= 0 ? opt.video : (int64_t)(NC_VIDEO_480P | NC_VIDEO_720P)) | NC_VIDEO_WIDESCREEN;
            if (had != opt.video) {
                nc_options_apply(&opt);
                nc_log("xbased-app", "Game Vault: widescreen patch on, the console set to widescreen");
            }
        }
    }
#endif
    nc_present_set_widescreen(opt.video >= 0 && (opt.video & NC_VIDEO_WIDESCREEN));
    nc_present_set_widescreen_patch(!g_online && nc_win_mods_widescreen());
    nc_log("xbased-app", "native core: disc %s, hdd %s%s", g_disc, hdd, opt.uncap ? ", frame rate uncapped" : "");

    const char *title = strrchr(g_disc, '\\');
    const char *title2 = strrchr(g_disc, '/');
    title = title2 > title ? title2 : title;
    char wtitle[512];
    snprintf(wtitle, sizeof(wtitle), "xbased - %s",
             xbox_dash ? "Xbox Dashboard" : g_drive_title[0] ? g_drive_title : title ? title + 1 : g_disc);
#ifdef _WIN32
    const SDL_WindowFlags vk_flag = 0;            /* the presenter makes its own Win32 surface */
#else
    const SDL_WindowFlags vk_flag = SDL_WINDOW_VULKAN; /* SDL_Vulkan_CreateSurface's (swapchain.c) */
#endif
    const SDL_WindowFlags hidden = SDL_WINDOW_HIDDEN;   /* shown inside the frame, or on its own below */
#ifdef XBASED_UWP
    /* (after the dashboard: its window, the console's one) */
    SDL_Window *win = g_dash_win ? g_dash_win
                                 : SDL_CreateWindow(wtitle, 1280, 960,
                                                    vk_flag | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | hidden);
#else
    SDL_Window *win = SDL_CreateWindow(wtitle, 1280, 960,
                                       vk_flag | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | hidden);
#endif
    if (!win) {
        fatal_box("xbased", SDL_GetError());
        return 1;
    }
    {
        /* the session's frame (win_frame.h): a run started again comes up
         * inside the same window; frame=0 the run's window on its own */
        const char *fv = opt_value("frame");
        if (!fv || strcmp(fv, "0")) {
            g_frame = nc_frame_get(wtitle, want_fullscreen(), g_fs60);
        }
        if (g_frame) {
            /* the frame presents this run's pictures (hle_present_set_remote):
             * its window out of sight; else (no token, or they can't be had,
             * below) filling the frame and presenting itself */
            const char *tok = nc_frame_token();
            g_frame_hidden = tok && tok[0];
            if (g_frame_hidden) {
                hle_present_set_remote(tok);
                dash_set_pointer_hook(frame_pointer);
                dash_set_pump_hook(frame_mouse_pump);
                g_pump_win = win;
            }
            nc_frame_adopt(g_frame, win, wtitle, g_frame_hidden);
            dash_set_fullscreen_hook(frame_fullscreen);
#if defined(_WIN32) && !defined(XBASED_UWP)
            dash_set_front_hook(menu_front);
#endif
            nc_log("xbased-app", "window: inside the session's frame");
        }
    }
    if (!g_frame) {
        fs_mode(win);       /* the full screen's mode before it's full screen */
        if (want_fullscreen()) {
            SDL_SetWindowFullscreen(win, true);
        }
        /* the run before's window's place (run_again), windowed */
        const char *r = getenv("XBASED_RECT");
        int x, y, w, h;
        if (r && sscanf(r, "%d,%d,%d,%d", &x, &y, &w, &h) == 4 && w > 0 && h > 0 &&
            !(SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN)) {
            SDL_SetWindowSize(win, w, h);
            SDL_SetWindowPosition(win, x, y);
        }
        SDL_ShowWindow(win);
    }
    ptr_install(win);   /* xbased's pointer (pointer.h) */
    g_play_win = win;
#ifdef XBASED_UWP
    ptr_hide(win);      /* the game doesn't use the mouse; it shows as the mouse moves (play_pointer) */
    SDL_PropertiesID props = SDL_GetWindowProperties(win);
#ifdef XBASED_UWP
    g_nw.hwnd = uwp_core_window(win);   /* Dozen's surface takes the CoreWindow (vk/swapchain.c) */
#else
    g_nw.hwnd = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
#endif
#else
    SDL_HideCursor();   /* the game doesn't use the mouse; it shows as the mouse moves (play_pointer) */
    SDL_PropertiesID props = SDL_GetWindowProperties(win);
    g_nw.hwnd = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
#endif
    g_nw.hinstance = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_INSTANCE_POINTER, NULL);
    g_nw.sdl_window = win;
    int pw = 0, ph = 0;
    SDL_GetWindowSizeInPixels(win, &pw, &ph);
#ifdef XBASED_UWP
    uwp_tv_size(&pw, &ph);
#endif
    g_nw.width = pw;
    g_nw.height = ph;

    if (!nc_present_init()) {
        return 1;
    }
    {
        /* the interface as the game's overlay: the in-game menu, the
         * transitions, the notices (its fonts beside the executable) */
        char fonts[MAX_PATH + 16];
        snprintf(fonts, sizeof(fonts), "%sfonts/", g_exe_dir);
        if (!ui_init_overlay(fonts, ov_present, ov_size)) {
            nc_log("xbased-app", "no overlay: the in-game menu on a renderer of its own");
        }
        char path[MAX_PATH + 16];
        snprintf(path, sizeof(path), "%s", cfg_global_path());
        Config global;
        cfg_load(&global, path);
        g_fx = cfg_bool(&global, "ui.fx", true);
        const char *hp = getenv("XBASED_HOLD");
        if (hp && hp[0] && ui_is_overlay()) {
            SDL_Surface *sf = SDL_LoadBMP(hp);
            if (sf) {
                g_hold = ui_texture_surface(sf);
                SDL_DestroySurface(sf);
                snprintf(g_hold_path, sizeof(g_hold_path), "%s", hp);
            }
        }
#ifdef _WIN32
        const char *rv = getenv("XBASED_READY");
        if (rv && rv[0]) {
            g_ready_ev = OpenEventA(EVENT_MODIFY_STATE, FALSE, rv);
        }
        SetEnvironmentVariableA("XBASED_READY", NULL);
        SetEnvironmentVariableA("XBASED_HOLD", NULL);
        SetEnvironmentVariableA("XBASED_RECT", NULL);
#else
        unsetenv("XBASED_HOLD");
        const char *rf = getenv("XBASED_READY_FD");
        if (rf && rf[0]) {
            g_ready_fd = atoi(rf);
        }
        unsetenv("XBASED_READY_FD");
#endif
    }
    nc_vsync_start();
    nc_auto_init(g_data_dir, save_state, load_state);
#ifdef XBASED_DEVCTL
    nc_devctl_init(g_data_dir, &g_core);   /* (dev builds: win_devctl.h) */
#endif
    nc_core_fault_install(&g_core);
#ifdef XBASED_UWP
    if (g_dash_win) {
        pads_resync();  /* the controllers the dashboard had: their events taken there */
    }
#endif
    wh_sync();          /* the wheels there already: each port's kind from the start (#556) */
    pads_changed();

#ifndef XBASED_UWP
    nc_ram_image_want(g_loadram && !g_real_drive);
#endif
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u << 20);
    pthread_t core;
    pthread_create(&core, &attr, core_thread, NULL);
    pthread_attr_destroy(&attr);
    nc_osd_set_vcpu(core);

    nc_win_thread_name("window");
    bool quit = false, paused = false, minimized = false, focused = true, told = false;
    while (!quit) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            switch (ev.type) {
            case SDL_EVENT_QUIT:
                quit = true;
#ifdef XBASED_UWP
                g_uwp_closed = true;    /* the console closed the app */
#endif
                break;
            case SDL_EVENT_KEY_DOWN: {
                if (ev.key.repeat) {
                    break;
                }
                if (ev.key.key == SDLK_ESCAPE && g_mgrab) {
                    mouse_hold(false);
                    break;
                }
                /* the shortcuts (Settings > Shortcuts): the key with the
                 * Ctrl and Alt it was set with (exactly), Shift too if it
                 * was; Shift with quick save/load otherwise: slot 2 */
                const SDL_Keymod mod = mods_held(ev.key.mod);
                const uint8_t held = ((mod & SDL_KMOD_CTRL) ? 1 : 0) | ((mod & SDL_KMOD_ALT) ? 2 : 0) |
                                     ((mod & SDL_KMOD_SHIFT) ? 4 : 0);
                if (ev.key.key == SDLK_RETURN && (held & 2) && !(held & 1)) {
                    hotkey_do(win, IM_HK_FULL, true, 1, &paused, minimized);
                    break;
                }
                for (int h = 0; h < IM_HOTKEYS; h++) {
                    const uint8_t need = g_map.hk_mod[h];
                    if (ev.key.key == g_map.hotkey[h] && g_map.hotkey[h] != SDLK_UNKNOWN && (held & 3) == (need & 3) &&
                        (!(need & 4) || (held & 4))) {
                        if (need & 3) {
                            g_hk_eaten[ev.key.scancode] = true;   /* the game doesn't get the key */
                            g_hk_any_eaten = true;
                        }
                        hotkey_do(win, h, true, (held & 4) && !(need & 4) ? 2 : 1, &paused, minimized);
                        break;
                    }
                }
                break;
            }
            case SDL_EVENT_KEY_UP:
                /* the held shortcuts: fast forward, the cabinet's buttons */
                for (int h = 0; h < IM_HOTKEYS; h++) {
                    if ((h == IM_HK_TURBO || h == IM_HK_TEST || h == IM_HK_SERVICE) && ev.key.key == g_map.hotkey[h] &&
                        ev.key.key != SDLK_UNKNOWN) {
                        hotkey_do(win, h, false, 1, &paused, minimized);
                    }
                }
                break;
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN: {
                /* the controller's shortcuts: Guide with a button (Guide
                 * alone, a tap: on its release, nothing else pressed), the
                 * touchpad, Share, Back with a button; and the menu with
                 * Back and Start */
                if (!g_front && g_map.bg_ignore) {
                    break;      /* another program's (#592) */
                }
                SDL_Gamepad *gp = SDL_GetGamepadFromID(ev.gbutton.which);
                const int b = im_face(ev.gbutton.button);   /* as its label says (pad.face) */
                int code = IM_HKP_NONE;
                if (b == SDL_GAMEPAD_BUTTON_GUIDE) {
                    g_guide_alone = true;
                } else if (b == SDL_GAMEPAD_BUTTON_TOUCHPAD) {
                    code = IM_HKP_TOUCHPAD;
                } else if (b == SDL_GAMEPAD_BUTTON_MISC1) {
                    code = IM_HKP_SHARE;
                } else if (pad_guide_held(gp)) {
                    code = IM_HKP_WITH + b;
                    g_guide_alone = false;
                } else if (gp && SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_BACK) &&
                           SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_START)) {
                    ingame_menu(win, &paused, minimized);
                } else if (gp && b != SDL_GAMEPAD_BUTTON_BACK && SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_BACK)) {
                    code = IM_HKP_BACK_WITH + b;
                }
                for (int h = 0; code != IM_HKP_NONE && h < IM_HOTKEYS; h++) {
                    if (g_map.hk_pad[h] == code) {
                        g_pad_held_hk = h;
                        g_pad_held_code = code;
                        if (code >= IM_HKP_BACK_WITH) {
                            g_back_pad = gp;        /* the game doesn't get the button */
                            g_back_btn = b;
                        }
                        hotkey_do(win, h, true, 1, &paused, minimized);
                        break;
                    }
                }
                break;
            }
            case SDL_EVENT_GAMEPAD_BUTTON_UP: {
                const int b = im_face(ev.gbutton.button);
                if (b == SDL_GAMEPAD_BUTTON_GUIDE && g_guide_alone) {
                    g_guide_alone = false;
                    for (int h = 0; h < IM_HOTKEYS; h++) {
                        if (g_map.hk_pad[h] == IM_HKP_GUIDE) {
                            hotkey_do(win, h, true, 1, &paused, minimized);
                            hotkey_do(win, h, false, 1, &paused, minimized);
                            break;
                        }
                    }
                }
                /* a held shortcut (fast forward) ends with either button let go */
                if (g_pad_held_hk >= 0 &&
                    (b == SDL_GAMEPAD_BUTTON_GUIDE || IM_HKP_WITH + b == g_pad_held_code ||
                     IM_HKP_BACK_WITH + b == g_pad_held_code ||
                     (b == SDL_GAMEPAD_BUTTON_BACK && g_pad_held_code >= IM_HKP_BACK_WITH) ||
                     (b == SDL_GAMEPAD_BUTTON_TOUCHPAD && g_pad_held_code == IM_HKP_TOUCHPAD) ||
                     (b == SDL_GAMEPAD_BUTTON_MISC1 && g_pad_held_code == IM_HKP_SHARE))) {
                    hotkey_do(win, g_pad_held_hk, false, 1, &paused, minimized);
                    g_pad_held_hk = -1;
                }
                break;
            }
            case SDL_EVENT_JOYSTICK_ADDED:
                joystick_added(ev.jdevice.which);
                break;
            case SDL_EVENT_GAMEPAD_ADDED:
                pad_added(ev.gdevice.which);
                break;
            case SDL_EVENT_GAMEPAD_REMOVED:
                pad_removed(ev.gdevice.which);
                break;
            case SDL_EVENT_JOYSTICK_REMOVED:
                wheels_changed();
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
#ifdef XBASED_UWP
                uwp_tv_size(&ev.window.data1, &ev.window.data2);
#endif
                g_nw.width = ev.window.data1;
                g_nw.height = ev.window.data2;
                break;
            case SDL_EVENT_WINDOW_MINIMIZED:
            case SDL_EVENT_WINDOW_RESTORED:
                minimized = ev.type == SDL_EVENT_WINDOW_MINIMIZED;
                pause_core(held(paused, minimized));
                audio_pause(held(paused, minimized));
                break;
            case SDL_EVENT_WINDOW_FOCUS_GAINED:
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                focused = ev.type == SDL_EVENT_WINDOW_FOCUS_GAINED;   /* (run_front, below) */
                mods_released();
                g_gun.buttons = 0;
                memset(g_gun.shot, 0, sizeof(g_gun.shot));
                break;
            case SDL_EVENT_WINDOW_MOUSE_LEAVE:
                g_gun.mx = g_gun.my = -1.0f;
                break;
            case SDL_EVENT_MOUSE_MOTION:
                g_gun.mx = ev.motion.x;     /* (a light gun's aim) */
                g_gun.my = ev.motion.y;
                g_gun.moved |= ev.motion.xrel != 0 || ev.motion.yrel != 0;
                if (g_mgrab && SDL_GetWindowRelativeMouseMode(win)) {
                    im_mouse_move(ev.motion.xrel, ev.motion.yrel);  /* its own window's relative mode */
                }
                play_pointer(fabsf(ev.motion.xrel) + fabsf(ev.motion.yrel));
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
                if (g_gun.mouse && !paused) {
                    g_gun.buttons |= SDL_BUTTON_MASK(ev.button.button);     /* a light gun's trigger */
                    if (ev.button.button >= 1 && ev.button.button <= 5) {
                        /* a few of the game's frames at least */
                        g_gun.shot[ev.button.button] = SDL_GetTicksNS() + 80000000u;
                    }
                    break;
                }
                if (g_mgrab) {
                    g_mbuttons |= SDL_BUTTON_MASK(ev.button.button);
                } else if (g_map.mouse_stick && g_front && !paused) {
                    g_mgrab_win = win;
                    mouse_hold(true);       /* the click that takes it isn't the game's */
                    break;
                }
                play_pointer(2);
                break;
            case SDL_EVENT_MOUSE_BUTTON_UP:
                g_mbuttons &= ~SDL_BUTTON_MASK(ev.button.button);
                g_gun.buttons &= ~SDL_BUTTON_MASK(ev.button.button);
                break;
            default:
                break;
            }
        }
        play_pointer_tick();
        nc_auto_tick();
#ifdef XBASED_DEVCTL
        nc_devctl_tick(&paused, minimized);
#endif
        if (nc_auto_take_menu()) {
            ingame_menu(win, &paused, minimized);
        }
        if (g_dc_player) {
            /* a player's controller gone: the menu, which pauses, and why */
            const int p = g_dc_player;
            g_dc_player = 0;
            if (g_map.dc_pause && SDL_GetAtomicInt(&g_core_state) == 1) {
                char msg[256];
                snprintf(msg, sizeof(msg), T(S_PAD_DC), p);
                nc_log("xbased-app", "player %d's controller disconnected: the menu opens", p);
                dash_ingame_notice(msg);
                ingame_menu(win, &paused, minimized);
            }
        }
        {
            /* the window in front or behind another (run_front): the mouse
             * let go, the sound off if asked, a Guide tap forgotten */
            const bool front = run_front(focused);
            if (front != g_front) {
                g_front = front;
                mods_released();
                if (front) {
                    nc_audio_set_volume(g_volume);
                } else {
                    mouse_hold(false);
                    g_guide_alone = false;
                    if (g_mute_bg) {
                        nc_audio_set_volume(0);
                    }
                }
            }
        }
        update_pads(focused);
        /* Game Vault 12-08 (bizzle6791 10-28: one combo back to Game Vault in
         * every emulator): Menu + LB + RB without View, held 2 s, in a game
         * Game Vault started: back to it (as the in-game menu's Close) */
#ifdef XBASED_UWP
        if (gv_started()) {
            static Uint64 quick_since;
            bool held = false;
            for (int i = 0; i < 4; i++) {
                SDL_Gamepad *q = g_pads[i];
                if (q && SDL_GetGamepadButton(q, SDL_GAMEPAD_BUTTON_START) &&
                    SDL_GetGamepadButton(q, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) &&
                    SDL_GetGamepadButton(q, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) &&
                    !SDL_GetGamepadButton(q, SDL_GAMEPAD_BUTTON_BACK)) {
                    held = true;
                }
            }
            const Uint64 now_q = SDL_GetTicks();
            if (!held) {
                quick_since = 0;
            } else if (!quick_since) {
                quick_since = now_q;
            } else if (now_q - quick_since > 2000) {
                nc_log("xbased-app", "Menu + LB + RB held 2 s: back to Game Vault");
                close_xbased(win);
            }
        }
        if (gv_remote_quit_requested()) {   /* the phone pressed back twice (remote play) */
            nc_log("xbased-app", "remote play: the phone closed the game: back to Game Vault");
            gv_remote_stop();
            close_xbased(win);
        }
#endif
        state_request_poll();

        /* the GPU can't draw the game (no Vulkan device, a driver lacking
         * what it needs): the game ran on with its sound over a black
         * window, the reason only in the log */
        if (!told && nc_hle_fatal_kind() == NC_FATAL_DRIVER) {
            told = true;
            pause_core(true);           /* (its sound went on under the box, #378) */
            audio_pause(true);
            fatal_box("xbased", nc_hle_fatal());
            break;
        }
        const int state = SDL_GetAtomicInt(&g_core_state);
        if (state < 0) {
            if (g_core.kernel.relaunch) {
                run_again("relaunch", true);
            }
            if (g_core.kernel.quit) {
                if (g_core.kernel.quit_no_dash) {
                    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "xbased", T(S_NO_DASHBOARD), win);
                } else if (g_core.kernel.quit_dash_update) {
                    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "xbased", T(S_NO_DASH_UPDATE), win);
                } else {
                    fx_out();
                }
                break;
            }
            if (!told) {
                told = true;
                const char *why = nc_hle_fatal();
                if (why) {
                    fatal_box("xbased", why);
                    break;
                }
            }
        }
        overlay_tick();
        reload_poll();
#ifdef XBASED_UWP
        gv_link_poll();     /* Game Vault brought this app back with another game */
#endif
#ifdef __linux__
        display_nominal(win);
#endif
        if (minimized || g_nw.width <= 0 || !nc_present_frame(&g_nw)) {
            SDL_Delay(8); /* nothing to wait for the display on */
        }
#if defined(_WIN32) && !defined(XBASED_UWP)
        if (g_frame && !IsWindow((HWND)g_frame)) {
            /* the frame's window went (its process fell), this run's with it:
             * not left running unseen, back to the dashboard */
            const char *why = hle_present_remote_why();
            nc_log("xbased-app", "window: the frame's gone%s%s: leaving", why[0] ? ": " : "", why);
            exit_now(0);
        }
#endif
        if (g_frame && g_frame_hidden) {
            if (hle_present_remote_state() < 0) {
                g_frame_hidden = false;     /* no shared pictures: the window fills the frame, as before */
                nc_frame_fill(g_frame, win);
                nc_log("xbased-app", "window: the frame's pictures can't be had: drawn in the window");
            } else {
                frame_mouse_pump();
            }
        }
        static bool raised;
        if (g_frame && !raised && hle_present_count() > 0) {
            raised = true;
            nc_frame_raise(g_frame, win);   /* over the run before's, which goes next */
        }
        if (g_real_drive && nc_gdox_waiting() != g_disc_out) {
            /* the drive's disc taken out: the game held, a note up, until
             * the same disc is back (core/gdox_image.c waits for it) */
            g_disc_out = !g_disc_out;
            g_notice_held = g_disc_out;
            if (g_disc_out) {
                notice(T(S_INSERT_DISC), NULL);
            }
            nc_log("xbased-app", "the drive's disc %s", g_disc_out ? "taken out: the game held" : "back");
            pause_core(held(paused, minimized));
            audio_pause(held(paused, minimized));
        }
        if (g_frame) {
            const bool m = nc_frame_minimized(g_frame);
            if (m != minimized) {
                minimized = m;      /* a child window hears nothing of its frame's minimizing */
                pause_core(held(paused, minimized));
                audio_pause(held(paused, minimized));
            }
        }
#ifndef _WIN32
        if (g_ready_fd >= 0 && hle_present_count() > 0) {
            if (write(g_ready_fd, "1", 1) < 0) {
            }
            close(g_ready_fd);  /* drawn: the run before may go */
            g_ready_fd = -1;
        }
#else
        if (g_ready_ev && hle_present_count() > 0) {
            SetEvent(g_ready_ev);   /* drawn: the run before may go */
            CloseHandle(g_ready_ev);
            g_ready_ev = NULL;
        }
#endif
    }
    nc_log("xbased-app", "native core: leaving");
    exit_now(0); /* the core thread has no stop yet */
}
