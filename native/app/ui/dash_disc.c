/*
 * xbased front end — the disc in a compatible optical drive (dash_disc.h).
 *
 * A thread looks at the drives every second and a half while no game runs
 * (a game's process has the drive then): a disc going in is read once (its
 * game, as a library file's), the drive given back after; the card and the
 * disc's page follow what it found. A copy runs on a thread of its own,
 * the watcher leaving that drive alone meanwhile.
 */
#include "native/app/ui/dash_disc.h"
#include "native/app/ui/sound.h"
#include "native/app/ui/xbox_data.h"
#include "native/core/gdox_image.h"
#include "native/core/nc.h"
#include "native/core/xiso_copy.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { DS_NONE, DS_NO_ACCESS, DS_READING, DS_READY, DS_FAILED, DS_OTHER };

static struct {
    SDL_Thread *t;
    SDL_Mutex *mu;
    SDL_AtomicInt stop, paused;
    /* the watcher's findings (mu) */
    int state;
    char id[1024], name[160], msg[400];
    bool can_eject;
    XdGame got;                 /* a disc read, for the UI's thread to take */
    unsigned gen;               /* bumped as one is */
    /* the copy: started by the UI's thread, run on its own */
    SDL_Thread *ct;
    NcXisoCopy cp;
    SDL_AtomicInt copy_end;
    bool copying, ok;
    char copy_id[1024], out[1100];
    double t0;
} W;

static LibGame g_disc;          /* the card's entry (the UI's thread) */
static unsigned g_seen;
static int g_state;
static char g_name[160], g_msg[400];
static bool g_can_eject;
static char g_marker[1100], g_copy_marker[1100];

static bool shown(int st)
{
    return st == DS_NO_ACCESS || st == DS_READING || st == DS_READY || st == DS_FAILED;
}

/* ------------------------------------------------------------ the watcher */

static void set_state(int st, const NcGdoxDrive *d, const char *msg)
{
    SDL_LockMutex(W.mu);
    W.state = st;
    if (d) {
        snprintf(W.id, sizeof(W.id), "%s", d->id);
        snprintf(W.name, sizeof(W.name), "%s", d->name);
        W.can_eject = d->can_eject;
    }
    snprintf(W.msg, sizeof(W.msg), "%s", msg ? msg : "");
    SDL_UnlockMutex(W.mu);
}

static void nap(int ms)
{
    for (int t = 0; t < ms && !SDL_GetAtomicInt(&W.stop); t += 100) {
        SDL_Delay(100);
    }
}

static int watch_thread(void *arg)
{
    (void)arg;
    char cur[1024] = "";
    bool have = false;          /* cur's disc read (or tried) */
    bool again = false;         /* ... read again quietly (after a game: the same disc, as it was) */
    char had_key[24] = "";      /* the disc read last (its game's key, this disc's signature) */
    uint32_t had_sig = 0;
    while (!SDL_GetAtomicInt(&W.stop)) {
        if (SDL_GetAtomicInt(&W.paused)) {
            if (have) {
                have = false;   /* read again after the game: it may have changed meanwhile */
                again = had_key[0] != 0;
            }
            nap(300);
            continue;
        }
        char skip[1024];
        SDL_LockMutex(W.mu);
        snprintf(skip, sizeof(skip), "%s", W.copying ? W.copy_id : "");
        SDL_UnlockMutex(W.mu);
        NcGdoxDrive dr[8];
        const int n = nc_gdox_list(dr, 8, true, skip[0] ? skip : NULL);
        /* one drive: one with a disc, else one that opens, else any */
        int pick = -1;
        for (int i = 0; i < n && pick < 0; i++) {
            if (dr[i].accessible && (dr[i].media || !strcmp(dr[i].id, skip))) {
                pick = i;
            }
        }
        for (int i = 0; i < n && pick < 0; i++) {
            if (dr[i].accessible) {
                pick = i;
            }
        }
        pick = pick < 0 && n ? 0 : pick;
        if (pick < 0) {
            set_state(DS_NONE, NULL, NULL);
            have = again = false;
            cur[0] = 0;
            nap(1500);
            continue;
        }
        const NcGdoxDrive *d = &dr[pick];
        if (strcmp(cur, d->id)) {
            snprintf(cur, sizeof(cur), "%s", d->id);
            have = again = false;
        }
        if (skip[0] && !strcmp(skip, d->id)) {
            nap(1500);          /* copied from: as it was */
            continue;
        }
        if (!d->accessible) {
            set_state(DS_NO_ACCESS, d, NULL);
            have = again = false;
            nap(1500);
            continue;
        }
        if (!d->media_known) {
            nap(1500);          /* (another program has it: as it was) */
            continue;
        }
        if (!d->media) {
            set_state(DS_NONE, d, NULL);
            have = again = false;
            nap(1500);
            continue;
        }
        if (have) {
            nap(1500);
            continue;
        }
        /* a disc went in: its game read, the drive given back after */
        if (!again) {
            set_state(DS_READING, d, NULL);
        }
        XdGame g;
        memset(&g, 0, sizeof(g));
        const bool ok = nc_gdox_marker_write(g_marker, d->id) && xd_read_game(g_marker, &g) && g.title_id;
        const bool same = ok && again && !strcmp(g.key, had_key) && g.disc_sig == had_sig;
        again = false;
        if (same) {
            xd_free_game(&g);   /* the one shown: nothing new */
        } else if (ok) {
            snprintf(had_key, sizeof(had_key), "%s", g.key);
            had_sig = g.disc_sig;
            SDL_LockMutex(W.mu);
            xd_free_game(&W.got);
            W.got = g;
            W.gen++;
            W.state = DS_READY;
            W.msg[0] = 0;
            SDL_UnlockMutex(W.mu);
            nc_log("xbased-app", "disc in %s: %s (%08X)", d->name, g.title, g.title_id);
        } else {
            xd_free_game(&g);
            had_key[0] = 0;
            char m[400];
            const int e = nc_gdox_last_error(m, sizeof(m));
            set_state(e == NC_GDOX_NO_ACCESS ? DS_NO_ACCESS : e == NC_GDOX_NOT_XBOX ? DS_OTHER : DS_FAILED, d, m);
            nc_log("xbased-app", "disc in %s: not read (%s)", d->name, e == NC_GDOX_NOT_XBOX ? "not an Xbox game" : m);
        }
        have = true;
        nap(1500);
    }
    return 0;
}

/* ------------------------------------------------------------ the entry */

static void free_tex(UiTex **t)
{
    if (*t && *t != (UiTex *)1) {
        ui_texture_free(*t);
    }
    *t = NULL;
}

/* the entry emptied: a drive's name, no game */
static void entry_clear(void)
{
    free_tex(&g_disc.icon_tex);
    free_tex(&g_disc.cover_tex);
    xd_free_game(&g_disc.g);
    memset(&g_disc, 0, sizeof(g_disc));
    g_disc.loose = true;
    snprintf(g_disc.g.path, sizeof(g_disc.g.path), "%s", g_marker);
    snprintf(g_disc.g.title, sizeof(g_disc.g.title), "%s", g_name);
}

/* the game in the library from this disc (the same game and disc), NULL none */
static LibGame *hdd_copy(void)
{
    if (g_state != DS_READY) {
        return NULL;
    }
    const int n = lib_count();
    for (int i = 0; i < n; i++) {
        LibGame *g = lib_get(i);
        if (g && !g->gone && !strcmp(g->g.key, g_disc.g.key) &&
            (!g->g.disc_sig || !g_disc.g.disc_sig || g->g.disc_sig == g_disc.g.disc_sig)) {
            return g;
        }
    }
    return NULL;
}

/* the screens about the disc left (it went away): back on the Games screen */
static void leave_pages(void)
{
    if (D.cur != &g_disc) {
        return;
    }
    while (D.sp > 0 && dash_top() != SCR_GAMES && dash_top() != SCR_MAIN) {
        dash_pop();
    }
}

#ifndef _WIN32
/* Linux: GDOX's rules (packaging/60-gdox.rules, CC0) for the drives it
 * knows, in the data folder, for the user to install */
static void rules_path(char *out, size_t n)
{
    snprintf(out, n, "%s60-xbased-drives.rules", cfg_data_dir());
}

static void rules_write(void)
{
    char p[1100];
    rules_path(p, sizeof(p));
    FILE *f = fopen(p, "w");
    if (!f) {
        return;
    }
    fputs("# xbased: optical drives that read Xbox discs (GDOX's rules)\n"
          "SUBSYSTEM==\"scsi_generic\", ATTRS{type}==\"5\", TAG+=\"uaccess\", MODE=\"0660\"\n"
          "SUBSYSTEM==\"bsg\", ATTRS{type}==\"5\", TAG+=\"uaccess\", MODE=\"0660\"\n"
          "SUBSYSTEM==\"usb\", ENV{DEVTYPE}==\"usb_device\", ATTR{idVendor}==\"0e8d\", ATTR{idProduct}==\"1887\", "
          "TAG+=\"uaccess\", MODE=\"0660\"\n"
          "SUBSYSTEM==\"usb\", ENV{DEVTYPE}==\"usb_device\", ATTR{idVendor}==\"152e\", ATTR{idProduct}==\"2507\", "
          "TAG+=\"uaccess\", MODE=\"0660\"\n"
          "SUBSYSTEM==\"usb\", ENV{DEVTYPE}==\"usb_device\", ATTR{idVendor}==\"13fd\", ATTR{idProduct}==\"1640\", "
          "TAG+=\"uaccess\", MODE=\"0660\"\n"
          "SUBSYSTEM==\"usb\", ENV{DEVTYPE}==\"usb_device\", ATTR{idVendor}==\"13fd\", ATTR{idProduct}==\"0840\", "
          "TAG+=\"uaccess\", MODE=\"0660\"\n",
          f);
    fclose(f);
}

static void rules_command(char *out, size_t n)
{
    char p[1100];
    rules_path(p, sizeof(p));
    snprintf(out, n, "sudo cp '%s' /etc/udev/rules.d/ && sudo udevadm control --reload-rules && sudo udevadm trigger",
             p);
}
#endif

/* ------------------------------------------------------------ the copy */

static int copy_thread(void *arg)
{
    (void)arg;
    W.ok = nc_xiso_copy(g_copy_marker, W.out, &W.cp);
    SDL_SetAtomicInt(&W.copy_end, 1);
    return 0;
}

/* the disc's name as a file's (no characters a file name can't have) */
static void file_name(const char *title, char *out, size_t n)
{
    size_t o = 0;
    for (const char *s = title; *s && o + 1 < n; s++) {
        const unsigned char c = (unsigned char)*s;
        out[o++] = c < 0x20 || strchr("<>:\"/\\|?*", c) ? ' ' : (char)c;
    }
    while (o && (out[o - 1] == ' ' || out[o - 1] == '.')) {
        o--;
    }
    out[o] = 0;
    if (!o) {
        snprintf(out, n, "%08X", g_disc.g.title_id);
    }
}

static void copy_to(const char *dir)
{
    if (W.copying || g_state != DS_READY) {
        return;
    }
    char name[160];
    file_name(g_disc.g.title, name, sizeof(name));
    const size_t dl = strlen(dir);
#ifdef _WIN32
    const char *sep = dl && (dir[dl - 1] == '/' || dir[dl - 1] == '\\') ? "" : "\\";
#else
    const char *sep = dl && dir[dl - 1] == '/' ? "" : "/";
#endif
    for (int k = 1; k < 100; k++) {
        if (k == 1) {
            snprintf(W.out, sizeof(W.out), "%s%s%s.xiso.iso", dir, sep, name);
        } else {
            snprintf(W.out, sizeof(W.out), "%s%s%s (%d).xiso.iso", dir, sep, name, k);
        }
        char part[1200];
        snprintf(part, sizeof(part), "%s.part", W.out);
        if (!SDL_GetPathInfo(W.out, NULL) && !SDL_GetPathInfo(part, NULL)) {
            break;
        }
    }
    SDL_LockMutex(W.mu);
    snprintf(W.copy_id, sizeof(W.copy_id), "%s", W.id);
    memset(&W.cp, 0, sizeof(W.cp));
    W.copying = true;
    SDL_UnlockMutex(W.mu);
    if (!nc_gdox_marker_write(g_copy_marker, W.copy_id)) {
        W.copying = false;
        dash_toast(T(S_COPY_FAIL_WRITE));
        return;
    }
    W.t0 = ui_time();
    SDL_SetAtomicInt(&W.copy_end, 0);
    nc_log("xbased-app", "copying the disc to %s", W.out);
    W.ct = SDL_CreateThread(copy_thread, "disc-copy", NULL);
    if (!W.ct) {
        W.copying = false;
    } else if (D.cur == &g_disc && dash_top() == SCR_GAME) {
        D.sel[SCR_GAME] = 0;    /* on its row, "Stop the copy" (the rows above it gone) */
    }
}

static char g_dirs[3][1024];

static void on_dir(Dash *d, int c)
{
    if (c < 0 || c > 2) {
        return;
    }
    cfg_set(&d->global, "disc.copyto", g_dirs[c]);
    dash_save_cfg();
    copy_to(g_dirs[c]);
}

/* The copy's folder: the games folder, the one chosen before, or asked */
static void copy_ask(void)
{
    const char *v[16];
    const int n = cfg_all(&D.global, "gamedir", v, 16);
    if (!n) {
        /* no folder of games yet: one in the data folder, the library's from now */
        char dir[1100];
        snprintf(dir, sizeof(dir), "%sgames", cfg_data_dir());
        SDL_CreateDirectory(dir);
        cfg_add(&D.global, "gamedir", dir);
        dash_save_cfg();
        copy_to(dir);
        return;
    }
    const char *last = cfg_get(&D.global, "disc.copyto");
    for (int i = 0; i < n; i++) {
        if (n == 1 || (last && !strcmp(last, v[i]))) {
            copy_to(v[i]);
            return;
        }
    }
    static char names[3][300];
    const char *ch[3];
    const int k = n < 3 ? n : 3;
    for (int i = 0; i < k; i++) {
        snprintf(g_dirs[i], sizeof(g_dirs[i]), "%s", v[i]);
        /* its last folder or two, as a button holds them */
        const char *b = v[i] + strlen(v[i]);
        int seps = 0;
        while (b > v[i] && seps < 2) {
            b--;
            if ((*b == '/' || *b == '\\') && b[1]) {
                seps++;
            }
        }
        snprintf(names[i], sizeof(names[i]), "%s", seps == 2 ? b + 1 : v[i]);
        ch[i] = names[i];
    }
    dash_choose(T(S_COPY_WHERE), ch, k, on_dir);
}

static void copy_stop(void)
{
    if (W.copying) {
        W.cp.cancel = 1;
        nc_gdox_abort_wait();
    }
}

/* the copy's end: said, the library looked through again */
static void copy_poll(void)
{
    if (!W.copying || !SDL_GetAtomicInt(&W.copy_end)) {
        return;
    }
    SDL_WaitThread(W.ct, NULL);
    W.ct = NULL;
    SDL_LockMutex(W.mu);
    W.copying = false;
    SDL_UnlockMutex(W.mu);
    if (W.ok) {
        dash_toast(T(S_COPY_DONE));
        snd_play(SND_LAUNCH);
        dash_rescan();
    } else if (W.cp.cancel) {
        dash_toast(T(S_COPY_STOPPED));
    } else {
        dash_toast(T(W.cp.why == NC_XISO_READ ? S_COPY_FAIL_READ : W.cp.why == NC_XISO_CHECK ? S_COPY_FAIL_CHECK
                                                                                              : S_COPY_FAIL_WRITE));
    }
}

static const char *copy_text(void)
{
    static char t[160];
    const uint64_t total = W.cp.total, done = W.cp.done;
    const int pct = total ? (int)(done * 100 / total) : 0;
    if (W.cp.phase == 2) {
        snprintf(t, sizeof(t), T(S_COPY_CHECKING), pct);
        return t;
    }
    const double secs = ui_time() - W.t0;
    if (secs < 8 || done < (4u << 20) || !total) {
        snprintf(t, sizeof(t), T(S_COPYING), pct);   /* the speed not known yet */
    } else {
        /* the copy's left at its speed so far, then its check (a tenth of it) */
        const double left = (double)(total - done) / (done / secs) * 1.1;
        snprintf(t, sizeof(t), T(S_COPYING_LEFT), pct, (int)ceil(left / 60) < 1 ? 1 : (int)ceil(left / 60));
    }
    return t;
}

/* ------------------------------------------------------------ the dashboard's */

void dash_disc_poll(bool game_running)
{
    if (!nc_gdox_built()) {
        return;
    }
    if (!W.t) {
        W.mu = SDL_CreateMutex();
        snprintf(g_marker, sizeof(g_marker), "%sgdox_disc.txt", cfg_data_dir());
        snprintf(g_copy_marker, sizeof(g_copy_marker), "%sgdox_copy.txt", cfg_data_dir());
        entry_clear();
        W.t = SDL_CreateThread(watch_thread, "disc-watch", NULL);
        if (!W.t) {
            return;
        }
    }
    SDL_SetAtomicInt(&W.paused, game_running);
    SDL_LockMutex(W.mu);
    const int st = W.state;
    const bool fresh = W.gen != g_seen;
    XdGame got;
    if (fresh) {
        got = W.got;
        W.got.icon = NULL;
        g_seen = W.gen;
    }
    snprintf(g_name, sizeof(g_name), "%s", W.name);
    snprintf(g_msg, sizeof(g_msg), "%s", W.msg);
    g_can_eject = W.can_eject;
    SDL_UnlockMutex(W.mu);
    const int was = g_state;
    g_state = st;
    if (fresh) {
        entry_clear();
        xd_free_game(&g_disc.g);
        g_disc.g = got;
        lib_adopt(&g_disc, cfg_bool(&D.global, "covers", true));
        if (dash_top() == SCR_GAMES) {
            char t[300];
            snprintf(t, sizeof(t), T(S_DISC_TOAST), g_disc.g.title);
            dash_toast(t);
        }
    } else if (st != was && st != DS_READY) {
        if (was == DS_READY || !shown(st)) {
            leave_pages();  /* its game's pages gone, or the drive's with it */
        }
        entry_clear();
#ifndef _WIN32
        if (st == DS_NO_ACCESS) {
            rules_write();
        }
#endif
    }
    copy_poll();
}

void dash_disc_shutdown(void)
{
    if (!W.t) {
        return;
    }
    copy_stop();
    if (W.ct) {
        SDL_WaitThread(W.ct, NULL);
        W.ct = NULL;
    }
    SDL_SetAtomicInt(&W.stop, 1);
    SDL_WaitThread(W.t, NULL);
    W.t = NULL;
    nc_gdox_shutdown();
}

LibGame *dash_disc_game(void)
{
    return nc_gdox_built() && shown(g_state) ? &g_disc : NULL;
}

bool dash_disc_is(const LibGame *g)
{
    return g == &g_disc;
}

bool dash_disc_ready(void)
{
    return g_state == DS_READY;
}

bool dash_disc_playable(void)
{
    return g_state == DS_READY && !W.copying;
}

static bool g_real_drive;

void dash_set_real_drive(bool on)
{
    g_real_drive = on;
}

bool dash_real_drive(void)
{
    return g_real_drive;
}

bool dash_disc_path(const char *path)
{
    return g_marker[0] && path && !strcmp(path, g_marker);
}

const char *dash_disc_status(void)
{
    switch (g_state) {
    case DS_READY:
        if (W.copying && nc_gdox_waiting()) {
            return T(S_INSERT_DISC);
        }
        return W.copying ? copy_text() : T(S_DISC_IN_DRIVE);
    case DS_READING:
        return T(S_DISC_READING);
    case DS_NO_ACCESS:
        return T(S_DRIVE_NO_ACCESS);
    case DS_FAILED:
        return T(S_DISC_CANT_READ);
    }
    return "";
}

static int eject_thread(void *arg)
{
    nc_gdox_eject((const char *)arg);
    free(arg);
    return 0;
}

/* the tray opened (on a thread: the drive takes its time) */
static void eject_row(List *l)
{
    if (!g_can_eject || !list_row(l, T(S_EJECT), NULL, NULL)) {
        return;
    }
    SDL_LockMutex(W.mu);
    char *id = SDL_strdup(W.id);
    SDL_UnlockMutex(W.mu);
    SDL_Thread *t = id ? SDL_CreateThread(eject_thread, "disc-eject", id) : NULL;
    if (t) {
        SDL_DetachThread(t);
    } else {
        free(id);
    }
}

bool dash_disc_rows(List *l)
{
    if (g_state == DS_NO_ACCESS) {
#ifndef _WIN32
        if (list_row(l, T(S_COPY_COMMAND), NULL, NULL)) {
            char cmd[1400];
            rules_command(cmd, sizeof(cmd));
            SDL_SetClipboardText(cmd);
            dash_toast(T(S_COMMAND_COPIED));
        }
#endif
        return false;
    }
    if (g_state != DS_READY) {
        if (g_state == DS_FAILED) {
            eject_row(l);   /* (to clean it and put it in again) */
        }
        return false;
    }
    LibGame *copy = hdd_copy();
    if (copy && list_row(l, T(S_PLAY_HDD_COPY), NULL, NULL)) {
        launch_game(copy, NULL);
    }
    if (!W.copying && list_row(l, T(S_PLAY_FROM_DISC), NULL, NULL)) {
        launch_game(&g_disc, NULL);
    }
    if (W.copying) {
        if (list_row(l, T(S_COPY_STOP), dash_disc_status(), NULL)) {
            copy_stop();
        }
    } else if (!copy && list_row(l, T(S_COPY_TO_HDD), NULL, NULL)) {
        copy_ask();
    }
    if (!W.copying) {
        eject_row(l);
    }
    return true;
}

void dash_disc_message(float x, float y, float w)
{
    const char *text = NULL;
    char detail[500] = "";
    switch (g_state) {
    case DS_READY:
        ui_text(x, y, T(S_DISC_EXPERIMENTAL), 18, UI_FONT_BOLD, (UiColor){0xF0, 0xC0, 0x20, 0xFF}, UI_ALIGN_LEFT);
        return;
    case DS_READING:
        text = T(S_DISC_READING);
        break;
    case DS_NO_ACCESS:
#ifdef _WIN32
        text = T(S_DRIVE_ACCESS_WIN);
#else
        text = T(S_DRIVE_ACCESS_LINUX);
        rules_command(detail, sizeof(detail));
#endif
        break;
    case DS_FAILED:
        text = T(S_DRIVE_FAILED);
        snprintf(detail, sizeof(detail), "%s", g_msg);
        break;
    default:
        return;
    }
    char lines[8][512];
    const int n = dash_wrap_lines(text, 22, UI_FONT_REGULAR, w, lines, 8);
    for (int i = 0; i < n; i++) {
        ui_text(x, y + i * 30, lines[i], 22, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_LEFT);
    }
    if (detail[0]) {
        const int m = dash_wrap_lines(detail, 18, UI_FONT_REGULAR, w, lines, 6);
        for (int i = 0; i < m; i++) {
            ui_text(x, y + n * 30 + 14 + i * 24, lines[i], 18, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_LEFT);
        }
    }
}
