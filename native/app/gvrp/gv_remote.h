/* Copyright (c) 2026 Skitzelles - part of xbased for Game Vault. GPL-3.0. Remote play (gv_remote.c). */
#ifndef GV_REMOTE_H
#define GV_REMOTE_H

#include <stdbool.h>
#include "native/dev/usb.h"

/* Game Vault's remote=<port>.<token>: waits for the phone; false when refused or the port can't be opened */
bool gv_remote_start(const char *arg);
/* the phone's controller onto player 1's state (nothing while no phone is connected) */
void gv_remote_pad(NcPadState *s);
/* the phone pressed back twice: close the game, back to Game Vault */
bool gv_remote_quit_requested(void);
void gv_remote_stop(void);

#endif
