/*
 * Copyright (c) 2026 Skitzelles - part of xbased for Game Vault (github.com/skitzellez/xbased-GameVault). GPL-3.0.
 *
 * Remote play: Game Vault starts a game with "remote=<port>.<token>" when a linked phone (Game Vault for Android,
 * FROM XBOX) asked for it. xbased then listens for that phone (gvrp_host.cpp, protocol 1 in Game Vault's
 * remote-stream/PROTOCOL.md), sends it the game's picture (the presenter's copy of it each frame, as its screenshots
 * are taken: hw/xbox/hle/vk/swapchain.c) and its sound (native/dev/apu/out.c), and takes the phone's controller as
 * player 1 next to the TV's. The phone pressing back twice closes the game, back to Game Vault. As Game Vault's xemu
 * and RetroArch do.
 */
#include "native/app/gvrp/gv_remote.h"
#include "native/app/gvrp/gvrp_host.h"
#include "native/core/nc.h"

#include <stdio.h>
#include <string.h>

/* (swapchain.c, out.c: their taps, set while a phone may come) */
extern bool (*hle_stream_wants)(void);
extern void (*hle_stream_frame)(const void *px, uint32_t w, uint32_t h, bool rgba);
extern void (*apu_out_tap)(const void *pcm, int bytes, int channels);

static bool g_on;

static void remote_log(const char *line)
{
    nc_log("xbased-remote", "%s", line);
}

static bool stream_wants(void)
{
    return g_on && gvrp_wants_frame();
}

static void stream_frame(const void *px, uint32_t w, uint32_t h, bool rgba)
{
    if (!g_on) {
        return;
    }
    if (rgba) {
        gvrp_frame_rgba(px, (int)w, (int)h, (int)w * 4, 0);
    } else {
        gvrp_frame_bgra(px, (int)w, (int)h, (int)w * 4);
    }
}

/* 16-bit sound, 2 or 6 channels at 48 kHz: stereo to the phone (6: front left/right with the centre and the
 * rear ones mixed in at half) */
static void sound_tap(const void *pcm, int bytes, int channels)
{
    if (!g_on || !gvrp_active()) {
        return;
    }
    if (channels == 2) {
        gvrp_audio(pcm, (size_t)bytes, 0, 48000);
        return;
    }
    if (channels != 6) {
        return;
    }
    static int16_t st[4096 * 2];
    const int16_t *s = pcm;
    int frames = bytes / (6 * 2);
    while (frames > 0) {
        const int n = frames < 4096 ? frames : 4096;
        for (int i = 0; i < n; i++, s += 6) {
            /* FL FR C LFE BL BR */
            int l = s[0] + s[2] / 2 + s[4] / 2, r = s[1] + s[2] / 2 + s[5] / 2;
            st[2 * i] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
            st[2 * i + 1] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
        }
        gvrp_audio(st, (size_t)n * 4, 0, 48000);
        frames -= n;
    }
}

/* "<port>.<token>": a port of 1024-65535 and 32 hex characters */
bool gv_remote_start(const char *arg)
{
    const char *dot = arg ? strchr(arg, '.') : NULL;
    if (!dot || g_on) {
        return false;
    }
    int port = 0;
    for (const char *c = arg; c < dot; c++) {
        if (*c < '0' || *c > '9' || port > 65535) {
            return false;
        }
        port = port * 10 + (*c - '0');
    }
    const char *token = dot + 1;
    bool ok = port >= 1024 && port <= 65535 && strlen(token) == 32;
    for (const char *c = token; ok && *c; c++) {
        ok = (*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f');
    }
    if (!ok) {
        nc_log("xbased-remote", "remote play: link value refused");
        return false;
    }
    gvrp_set_log(remote_log);
    g_on = gvrp_start(port, token);
    nc_log("xbased-remote", "remote play: %s on port %d", g_on ? "waiting for the phone" : "could not listen", port);
    if (g_on) {
        hle_stream_wants = stream_wants;
        hle_stream_frame = stream_frame;
        apu_out_tap = sound_tap;
    }
    return g_on;
}

/* the phone's controller onto player 1's: its buttons with the TV's, the further-pushed stick and trigger */
void gv_remote_pad(NcPadState *s)
{
    gvrp_pad_state p;
    if (!g_on || !gvrp_pad(&p)) {
        return;
    }
    /* PROTOCOL.md bits: 0 A, 1 B, 2 X, 3 Y, 4 LB (white), 5 RB (black), 6 View (Back), 7 Menu (Start), 8 LS, 9 RS,
     * 10 up, 11 down, 12 left, 13 right */
    static const struct {
        int from;
        uint16_t to;
    } dig[] = {{6, NC_PAD_BACK}, {7, NC_PAD_START}, {8, NC_PAD_LTHUMB}, {9, NC_PAD_RTHUMB}, {10, NC_PAD_DPAD_UP},
               {11, NC_PAD_DPAD_DOWN}, {12, NC_PAD_DPAD_LEFT}, {13, NC_PAD_DPAD_RIGHT}};
    for (size_t i = 0; i < sizeof(dig) / sizeof(dig[0]); i++) {
        if (p.buttons & (1u << dig[i].from)) {
            s->buttons |= dig[i].to;
        }
    }
    /* analog: A B X Y black white LT RT (LB = white, RB = black, as the TV's controller is mapped) */
    static const int an[6] = {0, 1, 2, 3, 5, 4};
    for (int i = 0; i < 6; i++) {
        if (p.buttons & (1u << an[i])) {
            s->analog[i] = 255;
        }
    }
    if (p.lt > s->analog[6]) {
        s->analog[6] = p.lt;
    }
    if (p.rt > s->analog[7]) {
        s->analog[7] = p.rt;
    }
#define FURTHER(a, b) ((a) < 0 ? -(a) : (a)) > ((b) < 0 ? -(b) : (b))
    if (FURTHER(p.lx, s->lx) || FURTHER(p.ly, s->ly)) {
        s->lx = p.lx;
        s->ly = p.ly;
    }
    if (FURTHER(p.rx, s->rx) || FURTHER(p.ry, s->ry)) {
        s->rx = p.rx;
        s->ry = p.ry;
    }
#undef FURTHER
}

bool gv_remote_quit_requested(void)
{
    return g_on && gvrp_quit_requested();
}

void gv_remote_stop(void)
{
    if (g_on) {
        g_on = false;
        hle_stream_wants = NULL;
        hle_stream_frame = NULL;
        apu_out_tap = NULL;
        gvrp_stop();
    }
}
