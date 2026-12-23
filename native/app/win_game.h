#pragma once
/* Windows takes xbased for a game (#737).
 *
 * Windows runs a recognized game under its Game Mode, and handhelds' makers
 * tune the processor for that: on the ROG Ally the Game Mode profile asks the
 * processor for efficiency (EPP 100) where everything else gets performance
 * (EPP 10 in Turbo). xbased, not recognized, ran Halo 2 at 3.4 GHz and 15 W
 * where the same run as a game took 1.4 GHz and 10 W, at the same 30 fps.
 *
 * At its start xbased puts its executable in Windows' list of games, as Game
 * Bar's "Remember this is a game" does (HKCU\System\GameConfigStore), once
 * for each path it runs from: a mark under HKCU\Software\xbased keeps a
 * choice taken back in Game Bar as it is. Its window, opened after it,
 * counts already: the dashboard and every game run in that one process.
 * Elsewhere, nothing. */

void xb_game_register(void);
