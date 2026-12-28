/*
 * xbased front end — what each option in a settings file does (config.h
 * cfg_doc): the note cfg_save writes above its line, so a file read by hand
 * says what "pad.p1=none" is (#794). The names as the settings show them
 * and the values the file takes.
 */
#include "native/app/ui/config.h"

#include <ctype.h>
#include <stddef.h>

/* the key's pattern: '#' a number (a player, a slot), '*' anything */
typedef struct {
    const char *key;
    const char *doc;
} CfgDoc;

static const CfgDoc k_docs[] = {
    /* the debug options (native/core/debugopts.h, #794): only in the files */
    {"debug.nocache", "Debug: 1 builds every shader and pipeline again instead of using the saved ones"},
    {"debug.interpreters", "Debug: the shader interpreters, 0 off, 1 only while a draw's own shader is built, 2 for "
                           "every draw they can take"},
    {"debug.asyncbuild", "Debug: 0 builds each pipeline before its draw instead of in the background"},
    {"debug.caps", "Debug: GPU features taken as missing, each with a minus, like -bc,-eds2 (bc 4444 d24s8 v3 vids "
                   "eds1 eds2 push pushdesc bindless cbc dclamp dynrender sync2 fbfetch fbloop vk13); in xbased.ini, "
                   "for all games, from xbased's next start"},
    {"debug.quirks", "Debug: driver workarounds on with a plus or off with a minus, like -present_cpu_wait,+no_gpl "
                     "(no_gpl vb_align present_cpu_wait state_after_pipeline vi_after_pipeline eq_depth_step "
                     "lrz_clear blend_const_reset no_push_desc ds_same_load z_eq_w fresh_clear swap_w32 "
                     "no_timestamps no_wbuf no_sem_wait vb_align4 fan_lists copy_align cube_dxt fog_nan "
                     "no_interp mulz_min, all for every one)"},
    {"debug.gpu", "Debug: the graphics card by its number (0, 1...), as the log's \"vk: GPU\" lines list them; in "
                  "xbased.ini, for all games, from xbased's next start"},
    {"debug.gamma", "Debug: 0 leaves out the game's own gamma ramp"},
    {"debug.visible", "Debug: 1 makes every visibility test pass"},
    {"debug.dsprec", "Debug: 0 runs the audio DSP on its interpreter instead of the recompiler"},
    {"debug.audiostats", "Debug: 1 writes the audio's stats to the log"},
    /* display */
    {"fullscreen", "Fullscreen: 1 plays games full screen, 0 in a window"},
    {"fsrate", "Full screen refresh: desktop keeps the display's mode, 60 switches to its highest multiple of 60 Hz"},
    {"vsync", "Vertical sync: 1 on, 2 adaptive (a late frame shows at once, torn), 0 off"},
    {"maxfps", "Uncapped games' limit: refresh (the display's rate), frames a second, or 0 for none"},
    {"aspect", "Aspect ratio: auto (16:9 when the game draws widescreen or a widescreen patch is on, its movies in their "
               "own shape, else 4:3), 4:3, 16:9 or stretch"},
    {"overscan", "Overscan: percent of the picture's edges hidden like an old TV, -20 to 20 (below 0 adds a border)"},
    {"crop*", "Crop: console pixels cut off a side, cropl left and cropr right (0 to 96), cropt top and cropb bottom "
              "(0 to 72); what is left grows in its shape"},
    {"cal.range", "RGB range: full for PC monitors, limited (16-235) for displays that expect it"},
    {"cal.*", "Calibration (cal.bright brightness, cal.contrast, cal.sat saturation, cal.gamma): -50 to 50, 0 the "
              "original picture"},
    {"brightness", "The old brightness of a game, read as its gamma when there is no cal.gamma"},
    {"showfps", "Show frame rate: 0 off, 1 the rate, 2 with frame times, 3 with their graph, 4 everything"},
    /* graphics */
    {"scale", "Internal resolution: 1 (640x480) to 8 (5120x3840) times the console's"},
    {"fxaa", "Anti-aliasing (FXAA): 1 on, 0 off"},
    {"aniso", "Anisotropic filtering: 0 off, 2, 4, 8 or 16"},
    {"upscale", "Upscaling to the screen: bilinear, fsr (AMD FSR 1), nearest or integer"},
    {"downsample", "Downsampling: 0 off, or 1, 2 or 4 times the console's resolution the picture is averaged to first"},
    {"crt", "CRT filter: 0 off, 1 soft scanlines, 2 classic TV, 3 arcade monitor, guest, lottes, geom, beam (the "
            "beam simulator) or file:<name>.slangp"},
    {"bfi", "Black frame insertion: black refreshes after each frame, 0 off"},
    {"signal", "Video signal: off, ntsc-composite, ntsc-svideo, pal-composite or rf"},
    {"shaders", "New shaders: hybrid (drawn by interpreters while they build), async (skipped while they build) or "
                "sync (waited for)"},
    {"prebuild", "Build cached shaders first: 1 builds the game's known shaders before it starts, 0 when it needs "
                 "them"},
    {"shaders.reset", "Mark of the settings' one-time migrations, leave it as it is"},
    /* audio */
    {"audio", "Audio output: stereo, or 5.1 for Dolby Digital games"},
    {"volume", "Volume: percent, 0 to 200"},
    {"hrtf", "HRTF filtering (3D sound): 1 on, 0 off"},
    {"mutebg", "Mute in background: 1 silences the game while its window isn't in front, 0 doesn't"},
    {"soundtracks", "Custom soundtracks: a folder of music the games get as the console's soundtracks (empty: off)"},
    /* controls */
    {"pad.p#", "Player's controller (pad.p1 player 1): auto, keyboard, padN (the Nth controller), wheelN, touch "
               "(Android's touch screen controller), or none (no controller at all)"},
    {"kind.p#", "What the console sees in this player's port: pad, wheel, sbc (Steel Battalion) or gun (no line: "
                "the controller's own)"},
    {"map.custom", "1: this game has its own controls (the map., mode., whl., sbc., gun. and wheel. lines here)"},
    {"map.p#.*", "Player's button (map.p1.a: player 1's A): <key>|<controller part>, a key's name and bN (a button) "
                 "or aN+/aN- (half an axis), a side left empty unbound"},
    {"mode.p#.*", "Button mode: normal, toggle (held until the next press) or hold (a press on push and on release)"},
    {"whl.p#.*", "Racing wheel input from a controller or keys: <key>|<controller part>, as the map. lines"},
    {"wheel.*.deg", "Steering degrees of this wheel model (vendor_product): 90 to 1080, the turn for full lock"},
    {"wheel.*", "This wheel model's part for the input (vendor_product): bN a button, aN an axis, aN+/aN- half of "
                "one, hN and u/r/d/l a hat, - none"},
    {"sbc.p#.*", "Steel Battalion controller input from a controller or keys: <key>|<controller part>"},
    {"gun.p#.*", "Light gun input from a controller or keys: <key>|<controller part>"},
    {"stick.*deadzone", "Stick dead zone (l left, r right): percent a stick moves before the game notices, 0 to 50 "
                        "(5 by default)"},
    {"stick.*antidz", "Stick anti dead zone: percent a stick gives as soon as it's out of its dead zone, 0 to 50"},
    {"stick.*range", "Stick range: percent, 50 to 150"},
    {"stick.*shape", "Stick shape: round (the default, as the stick gives it) or square (full on both axes on a "
                     "diagonal)"},
    {"stick.*curve", "Response curve: linear, relaxed, aggressive, strong or custom (the cp1 to cp4 lines)"},
    {"stick.*cp#", "Custom response curve: percent out at 20, 40, 60 and 80% of the travel (cp1 to cp4)"},
    {"stick.*invert", "Invert stick: off, y, x or xy"},
    {"trigger.deadzone", "Trigger dead zone: percent where a trigger starts to count, 0 to 50"},
    {"trigger.full", "Full press at: percent of a trigger's travel that is a full press, 50 to 100"},
    {"press.amount", "Pressure with the modifier: how hard face buttons press while it's held, percent 10 to 90"},
    {"rumble", "Vibration: 0 off, 1 full, or a percent (25 to 300)"},
    {"pad.dcpause", "Pause when a controller disconnects: 1 opens the menu until Resume, 0 doesn't"},
    {"pad.bgignore", "Ignore controllers in background: 1 the game doesn't take them while its window isn't in front"},
    {"pad.face", "Face buttons: xbox, or nintendo (A and B, X and Y swapped)"},
#ifdef __ANDROID__
    {"touch", "Touch controller: auto (in the games and the menus), game (the games only), menus (the menus only) or off; "
              "it goes away while a controller is connected, unless a player is set to it (pad.p1=touch)"},
    {"gpu.driver", "GPU driver: system (the phone's own) or the folder of one installed from Settings, "
                   "Graphics (Adreno and Mali GPUs; xbased.ini only, read as xbased starts; the phone's own when it "
                   "can't start)"},
    {"touch.opacity", "Touch controller opacity: percent 10 to 100"},
    {"touch.sticks", "The touch controller's stick clicks: buttons (L3 and R3 on the screen, moved and sized in the editor) or tap "
                     "(a stick tapped twice and held)"},
    {"touch.vibrate", "The device's vibration with player 1's rumble: 1 while the touch controller plays, always (with any controller too), 0 off"},
    {"android.orientation", "Screen orientation: auto (sideways, turning with the phone while its auto-rotate is on), landscape or "
                            "reversed (always that way up)"},
    {"android.refresh", "Screen refresh rate: auto (the fastest multiple of 60 Hz) or system (as the phone sets it), from the next start"},
    {"android.sustained", "Steady performance: 1 keeps the clocks the phone can hold for long (where it offers it), from the next start"},
    {"touch.layout", "Touch controller layout: the editor's moves and sizes, name:x,y,size;... (Reset in the editor clears it)"},
#endif
    {"mouse.stick", "Player 1's mouse moves a stick: off, right or left"},
    {"mouse.sens", "Mouse sensitivity: percent, 10 to 400"},
    {"gun.sight", "Light gun sight: on, stick (only guns aimed with a stick) or off"},
    {"gun.aim", "A light gun on a stick: move (the stick moves the sight) or point (the stick points at the spot)"},
    {"voice", "Xbox Communicator in player 1's controller: 1 plugged in, 0 not"},
    {"mu", "Memory unit in player 1's controller: 1 plugged in, 0 not"},
    {"ff.speed", "Fast forward speed: how many times faster the game goes, 2 to 16"},
    {"hk.*", "Keyboard shortcut: [Ctrl+][Alt+][Shift+]<key's name>, or none"},
    {"hkpad.*", "Controller shortcut: none, guide, touchpad, share, paddle1-4, misc2-6, button<n> (a controller's own button outside SDL's mapping, a handheld's M1 or M2), or guide+ or back+ a button (back+start)"},
    /* system */
    {"lang", "Console language: 1 English, 2 Japanese, 3 German, 4 French, 5 Spanish, 6 Italian, 7 Korean, "
             "8 Chinese, 9 Portuguese (auto: the interface's)"},
    {"video", "Console video settings, hex flags: 0x10000 widescreen, 0x80000 480p, 0x20000 720p, 0x40000 1080i"},
    {"widescreen", "Widescreen (16:9): 1 the console tells this game the TV is widescreen, 0 it isn't"},
    {"p480", "480p: 1 the console tells this game the TV takes 480p, 0 it doesn't"},
    {"p720", "720p: 1 the console tells this game the TV takes 720p, 0 it doesn't"},
    {"i1080", "1080i: 1 the console tells this game the TV takes 1080i, 0 it doesn't"},
    {"pal60", "PAL games: 1 at 60 Hz, 0 at their original 50 Hz"},
    {"ram", "Console memory in MB: 64 a retail console's, 128 a debug kit's"},
    {"avpack", "AV cable the console reports: hdtv, standard, svideo or scart"},
    {"devtime", "Disc speed: 2 like the console, 0 fast"},
    {"hdde", "E: drive size in GB: 0 the console's 4.5, or 16, 64 or 256"},
    {"hdd", "The hard disk's folder"},
    {"loadram", "Load the game into memory: 1 reads the whole game into RAM before it starts"},
    {"cache.clear", "Clear the game cache at each start: 1 empties X, Y and Z so the game copies its files again"},
    {"bootanim", "Boot animation: 1 plays the hard disk's before each game (Cerbios 3's E:\\Cerbios\\BootAnims\\Xbox, or "
                 "Cerbios 2's C:\\BootAnims\\Xbox, or the one its cerbios.ini names), 0 games start straight away"},
    {"arcregion", "An arcade game's board region: jp, us or export"},
    {"clock", "Console clock: milliseconds ahead of the computer's time (no line: the computer's)"},
    {"tz", "Console time zone: minutes east of UTC (no line: the computer's)"},
    {"online", "Online mode: 1 runs the game as on the console, no patches, mods, cheats or frame rate change"},
    {"uncap", "Frame rate unlocked, up to fpscap, else the uncapped games' limit (no line: the game's own rate)"},
    {"fpscap", "Frame rate limit when unlocked: 30, 60 or 120 (no line: none)"},
    {"mod", "A mod or patch switched on, by its name (a line each)"},
    {"cheat", "A cheat from cheats.txt switched on, by its name (a line each)"},
    {"xcheat", "A cheat file and its options switched on: <file>|<a 1 or 0 for each option>"},
    /* interface and library */
    {"ui.lang", "Interface language: auto (the system's), en, es, fr, de, it, pt, ru, pl, ja, zh or ko"},
    {"ui.anim", "Background: 1 animated, 0 the same without moving, 2 plain dark green"},
    {"ui.fx", "Transitions in and out of games: 1 on, 0 off"},
    {"ui.43", "Interface in 4:3: 1 keeps the menus in a centered 4:3 area"},
    {"ui.sounds", "Interface sounds: 1 on, 0 off"},
    {"ui.quit", "Quit from a game: dash (back to the dashboard), exit (close xbased) or both"},
    {"ui.quitask", "Ask before closing xbased: 1 yes, 0 no"},
    {"update.check", "Check for updates at startup: 1 yes, 0 no"},
    {"ui.clock12", "12-hour clock: 1 with AM and PM, 0 24 hours"},
    {"gamedir", "A folder with games (a line each)"},
    {"gamefile", "A game file of its own in the library (a line each)"},
    {"covers", "Download covers automatically: 1 yes, 0 no"},
    {"ui.showhidden", "Show hidden games: 1 yes, 0 no"},
    {"ui.favfirst", "Favorites first: 1 yes, 0 no"},
    {"ui.lastfirst", "Last played first: 1 yes, 0 no"},
    {"ui.arcadelast", "Arcade games last: 1 yes, 0 no"},
    {"ui.sort", "Order of the games: name, publisher, year or custom"},
    {"ui.view", "View of the games: large, small or icons"},
    {"ui.rows", "Rows of small covers: 3 to 6"},
    {"ui.browse", "The folder the file browser showed last"},
    {"disc.copyto", "The folder a disc was copied to last"},
    {"pointer", "Mouse pointer: system for the system's own, else xbased's"},
    /* online */
    {"net", "Network: off, nat (Insignia), lan (System Link) or kai (XLink Kai)"},
    {"dns", "DNS server with nat (Insignia's when there is no line)"},
    {"kai", "XLink Kai engine's address"},
    {"lanpeers", "System Link consoles reached directly: IP[:port], separated by commas"},
    {"lanport", "System Link UDP port (3075 when there is no line)"},
    {"lanbcast", "System Link broadcast address, with /bits for its mask"},
};

static bool match(const char *p, const char *k)
{
    for (; *p; p++, k++) {
        if (*p == '*') {
            for (const char *t = k;; t++) {
                if (match(p + 1, t)) {
                    return true;
                }
                if (!*t) {
                    return false;
                }
            }
        }
        if (*p == '#') {
            if (!isdigit((unsigned char)*k)) {
                return false;
            }
            while (isdigit((unsigned char)k[1])) {
                k++;
            }
        } else if (*p != *k) {
            return false;
        }
    }
    return !*k;
}

const char *cfg_doc(const char *key)
{
    for (size_t i = 0; i < sizeof(k_docs) / sizeof(k_docs[0]); i++) {
        if (match(k_docs[i].key, key)) {
            return k_docs[i].doc;
        }
    }
    return NULL;
}
