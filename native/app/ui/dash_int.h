/*
 * xbased front end — the dashboard's pieces (dash*.c): the input, the
 * screen stack, the lists every screen is made of.
 */
#ifndef NATIVE_APP_UI_DASH_INT_H
#define NATIVE_APP_UI_DASH_INT_H

#include "native/app/ui/config.h"
#include "native/app/ui/i18n.h"
#include "native/app/ui/library.h"
#include "native/app/ui/ui.h"

#include <stdbool.h>

typedef struct In {
    bool up, down, left, right, ok, back, x, y, lb, rb, start;
    bool ls, rs;            /* the sticks clicked (L3, R3) */
    bool lt, rt;            /* the triggers pulled (Z, C) */
    bool view;              /* the gamepad's View button (V) */
    bool find;              /* F3, Ctrl+F */
    float mx, my, wheel;    /* the mouse, in 720p units */
    bool wheel_ctrl;        /* the wheel turned with Ctrl held (the covers' size, #772) */
    bool click, moved, rclick;
    int clicks;             /* the left click's count (2: a double click) */
    bool held;              /* the left button held down (a drag) */
    bool shift;             /* Shift held (a click's: a text field's selection) */
    bool any;               /* something was pressed (screensaver, hints) */
    bool pad;               /* the last input came from a gamepad (the hints' glyphs) */
    SDL_Keycode key;        /* the key pressed (remapping), 0 none */
    SDL_Keymod mod;         /* the modifiers held with it */
    int pad_button;         /* the gamepad button pressed, -1 none */
    int pad_with;           /* 1 + Guide or Back, held as it was pressed; 0 neither */
    int pad_up;             /* 1 + the gamepad button let go, 0 none */
    int pad_raw;            /* 1 + a controller's button SDL's mapping hasn't (im_pad_extra_button), 0 none */
    int mouse_button;       /* the mouse button pressed (SDL_BUTTON_*), 0 none (remapping) */
    int pad_axis;           /* an axis pushed past half: 1 + axis, negated for negative; 0 none */
    const char *text;       /* text typed (text fields) */
    bool repeat;            /* up/down/left/right came from a held key or stick repeating */
    bool menu;              /* in a game: the menu's own shortcut (Guide, F1), which closes it (#404) */
} In;

enum Screen {
    SCR_MAIN, SCR_GAMES, SCR_GAME, SCR_GAME_SETTINGS, SCR_MODS, SCR_STATES, SCR_SETTINGS,
    SCR_REMAP, SCR_MEMORY, SCR_MEMORY_TITLE, SCR_ONLINE, SCR_ABOUT, SCR_INGAME, SCR_INGAME_SLOTS, SCR_STICKS,
    SCR_TRIGGERS, SCR_BROWSE, SCR_FIND, SCR_COVER, SCR_PADMAP, SCR_GAME_SAVES, SCR_CALIB, SCR_CROP, SCR_SHADER_OPTS, SCR_COUNT
};

typedef struct Dash {
    In in;
    enum Screen stack[16];
    int sp;
    int sel[SCR_COUNT], scroll[SCR_COUNT];
    float anim;                 /* the current screen's age, s */
    Config global, game;        /* xbased.ini, the selected game's */
    LibGame *cur;               /* the game the game screens are about */
    int tab;                    /* the settings' tab */
    int player;                 /* the controls' player (0-3) */
    bool editing_game;          /* lists edit the game's file over the global one */
    /* a question (yes/no), its callback; or one with choices (dash_choose) */
    const char *ask;
    void (*on_yes)(struct Dash *);
    const char *choices[3];
    int nchoices;                               /* 0: yes/no */
    void (*on_choice)(struct Dash *, int);      /* the choice, -1 backed out */
    char ask_buf[768];
    char toast[1024];
    double toast_until;
    /* a setting's warning (dash_toast_row): the row it is about, the
     * screen and tab it is on */
    struct { bool on; int top, sp, tab, sel; const char *key; } toast_row;
    char exe[1024];
    bool quit;
    /* remapping: the input being bound; a run of them (the Duke's screen:
     * a stick's four ways, all of them), the one at and what the last took
     * (a key or a pad element still held isn't taken for the next) */
    int remap_target;
    double remap_since;
    int remap_queue[64], remap_qn, remap_qi;
    SDL_Keycode remap_last_key;
    int remap_last_pad;
    bool remap_second;          /* the controller's second element for it (#760) */
    /* ... the inputs' set: 0 the Duke's, 1 a steering wheel's (IW_*, #556),
     * 2 Steel Battalion's controller's (ISB_*, #373), and the wheel whose
     * own elements they take (-1: a gamepad and keys) */
    int remap_set, remap_wheel;
    /* text entry */
    const char *edit_key;
    char edit_tmp[256];
    size_t edit_cur;            /* the caret: a byte of edit_tmp */
    size_t edit_anc;            /* the selection's other end (edit_cur at it: none) */
    bool edit_drag;             /* the mouse pressed in the field: its moves select */
    float edit_sx;              /* the text's start in its field (scrolled to the caret) */
    double edit_t;              /* the last key typed: the caret shown steady after it */
    bool typing;                /* a text field takes the letters: they don't move or press */
    bool edit_osk;              /* the field typed into with the on-screen keyboard (dash_text_panel) */
    bool edit_secret;           /* a password: drawn as dots, not copied */
} Dash;

extern Dash D;

/* screens */
void dash_push(enum Screen s);
void dash_pop(void);
enum Screen dash_top(void);
void dash_toast(const char *msg);
/* A setting's warning, as it is changed (key, its setting's): gone as soon
 * as its row is left, the tab or the screen changes or the setting is
 * changed again (#400: it stayed over the next rows and tabs until its
 * time ran out). */
void dash_toast_row(const char *msg, const char *key);
/* key's setting changed again: its warning, if showing, goes */
void dash_toast_row_done(const char *key);
/* whether a toast is showing (one about a row left goes here) */
bool dash_toast_on(void);
/* An hour and minute as the user reads clocks (Interface, 12-hour clock). */
const char *dash_hm(int hour, int minute);
void dash_ask(const char *question, void (*on_yes)(Dash *));
/* A question with 2 or 3 answers, the first one selected; the question is
 * copied. */
void dash_choose(const char *question, const char *const *choices, int n, void (*on_choice)(Dash *, int));
void dash_save_cfg(void);
/* the games folders looked through again (a game copied into one) */
void dash_rescan(void);
/* the gamepad used last (its sticks shown), NULL when none */
SDL_Gamepad *dash_active_pad(void);

/* the lists: a panel of rows, the current screen's selection and scroll */
typedef struct List {
    float x, y, w, h, row_h;
    int count;      /* rows so far this frame */
    int *sel, *scroll;
    int visible;
    bool focused;
    int head[40], nhead;    /* the rows that are headings (list_heading): not selectable */
    float fs;               /* its rows' text size (0: 26) */
} List;
void list_begin(List *l, float x, float y, float w, float h, float row_h);
/* A row: its label and value; true when chosen (A, Enter, a click). delta:
 * left/right on it (-1, +1), may be NULL. */
bool list_row(List *l, const char *label, const char *value, int *delta);
/* a section's title over the rows after it, a row the selection steps over */
void list_heading(List *l, const char *title);
bool list_row_icon(List *l, UiTex *icon, const char *label, const char *sub, const char *value, int *delta);
void list_end(List *l);
bool list_selected(const List *l);   /* the last row is the selected one */
/* The next row: LIST_OFF can't change (greyed, its arrows gone), or
 * LIST_OFF_VALUE its value can't be had (greyed); help: its help instead
 * of the option's (why), 0 none. */
enum { LIST_ON, LIST_OFF, LIST_OFF_VALUE };
void list_next_off(int how, enum UiStr help);
/* the dashboard's window (the display it's on) */
SDL_Window *dash_win(void);

/* The selected row's help under the list (#336): the option rows give
 * their own (opt_*), a screen's other rows dash_help; when: in a game's
 * menu, when the setting takes effect (said under it). dash_help_draw
 * draws it once the list is done, then forgets it; dash_list_h: the
 * height of a list from y in rows of row_h that ends above it. */
enum { HELP_NOW, HELP_NEXT_START, HELP_ON_RESUME };
void dash_help(const char *text, int when);
void dash_help_draw(void);
float dash_help_top(void);
float dash_list_h(float y, float row_h);

/* settings rows over D.global or (editing a game) D.game */
void opt_choice(List *l, enum UiStr label, const char *key, const char *const *vals, const char *const *names, int n,
                const char *def);
/* ... with values that can't be had now (avail[i] false): shown greyed when
 * stepped on, their help why, the setting left as it was */
void opt_choice_avail(List *l, enum UiStr label, const char *key, const char *const *vals, const char *const *names,
                      int n, const char *def, const bool *avail, enum UiStr why);
/* the next opt_choice, a game's: unset, it shows the game's own default v */
void opt_next_game_default(const char *v);
/* The next opt_choice's A (or a click on it) opens instead of stepping to
 * the next value: opt_opened() true after it, once. */
void opt_next_opens(void);
bool opt_opened(void);
void opt_bool(List *l, enum UiStr label, const char *key, bool def, bool flag_style);
void opt_int(List *l, enum UiStr label, const char *key, int lo, int hi, int step, int def, const char *unit);
/* The picture's calibration (#692, dash_calib.c): its row in the settings
 * (the global ones, or a game's), and its screen of test patterns. */
void opt_calib(List *l);
void opt_crop(List *l);
void scr_crop(void);
/* A CRT filter's or video signal's options (dash_shader.c, #805): v the
 * setting's value, title its name. */
void shader_opts_open(const char *v, bool sig, const char *title);
void scr_shader_opts(void);
/* The menu is over a game (its picture under it). */
bool dash_over_game(void);
/* The next dash_help_draw in a panel's width from x, not the screen's. */
void dash_help_area(float x, float w);
void scr_calib(void);
void opt_videoflag(List *l, enum UiStr label, unsigned bit);

/* drawing helpers */
/* s in lines no wider than max_w (at spaces; CJK between characters): their
 * count, at most max */
int dash_wrap_lines(const char *s, float size, int font, float max_w, char lines[][512], int max);
void draw_header(const char *title, const char *sub);
/* the hints' row: A, B, X, Y (NULL: left out); its end's x */
float draw_hints(const char *a, const char *b, const char *x, const char *y);
/* one more hint at px (which: as draw_button_glyph's); its end's x */
float draw_hint_at(float px, int which, const char *text);
float draw_hint_named(float px, const char *glyph, const char *text, float fill);
/* a hint's width as drawn (glyph: a named one's, else which's), and the
 * hints drawn smaller while their row's w would pass the right margin
 * (draw_hints_fit(0): as they are again) */
float hint_width(int which, const char *glyph, const char *text);
void draw_hints_fit(float w);
/* The controls' test (#475) on: the screen's presses aren't the menu's */
bool pad_testing(void);
/* 0 A, 1 B, 2 X, 3 Y, 4 the triggers (LT RT), 5 View */
void draw_button_glyph(float x, float y, int which, float size);
float button_glyph_width(int which, float size);    /* (a key's name: its own) */
float ease(float t);

/* the screens */
void scr_settings(void);
void scr_remap(void);
void scr_sticks(void);
void scr_triggers(void);
void scr_memory(void);
#ifdef XBASED_UWP
/* the folder of the hard disk and the states (dash_room.c): Settings' row
 * (true: selected, and X puts it back on the console), a folder chosen or a
 * move's end looked for, a move under way waited for */
bool dash_room_row(List *l);
void dash_room_poll(void);
void dash_room_note(void);
#endif
void dash_saves_changed(void);
void dash_import_poll(void);            /* xemu's saves, a memory unit's image: a file chosen, the outcome */
void dash_mu_rows(List *l);             /* Settings > Controls: a memory unit's image in, the unit out (#533) */
void dash_mu_sync(void);                /* the linked image and the unit made the same (#583) */
void scr_memory_title(void);
void scr_game_saves(void);              /* a game's saves, from its page (#563) */
void scr_online(void);
void scr_game_settings(void);
void scr_mods(void);
void scr_states(void);
/* The Games screen's search, filters, order and view (dash_find.c):
 * dash_find_list fills out with the games they let through, in order;
 * dash_find_group is a game's group in that order (the triggers jump
 * between groups), dash_find_group_name its name; dash_find_desc the
 * search and filters in a few words ("" for none). */
int dash_find_list(LibGame **out, int max);
int dash_find_group(const LibGame *g);
const char *dash_find_group_name(const LibGame *g);
/* the library has Chihiro games (the row that puts them last shows then) */
bool dash_find_has_arcade(void);
const char *dash_find_desc(void);
int dash_find_view(void);   /* 0 large covers, 1 small covers, 2 icons and names */
void dash_find_next_view(void);
/* the small covers' rows (3 to 6, ui.rows); a step bigger (dir < 0) or
 * smaller of the covers, from the big cards to six rows (Ctrl and the
 * wheel, #772) */
int dash_find_rows(void);
void dash_find_zoom(int dir);
/* The search screen pushed; typing: the keyboard up at once */
void dash_find_open(bool typing);
void dash_find_clear(void);    /* no search, no filters */
bool dash_find_custom(void);
/* The game the controls are about: the one running, or whose own settings
 * are open (its title id), 0 neither (what the console sees on auto) */
uint32_t dash_seen_title(void);    /* the games in the user's own order (#575) */
/* The Games screen's order to change (the user's own): a game picked up,
 * moved and put down there */
void dash_games_reorder(void);
void scr_find(void);
/* The on-screen keyboard (dash_find.c) at (x, y), keys of ks, typing into
 * buf (cap) by the input given; true when Done is pressed. dash_text_type
 * and dash_text_rub_out: a text field's typing and backspace. */
/* the width of a list beside dash_osk's keyboard and its keys' size, the
 * list at most want, sp between them (narrower screens: both less) */
void dash_osk_fit(float x, float want, float sp, float *lw, float *ks);
bool dash_osk(float x, float y, float ks, const In *in, char *buf, size_t cap);
void dash_text_type(char *buf, size_t cap, const char *s);
void dash_text_rub_out(char *buf);
/* A text field typed into in place (a game's name, an address): its key in
 * D.edit_key, the text in D.edit_tmp, the caret at D.edit_cur (dash.c).
 * dash_edit_begin starts it (the caret at the end), dash_edit_end ends it;
 * dash_edit_type and dash_edit_rub_out type and delete at the caret (over
 * the selection, D.edit_anc to the caret, when there is one),
 * dash_edit_keys takes a keyboard's typing and keys (the arrows, Home, End,
 * Backspace, Delete; Ctrl a word, Shift selecting; Ctrl+A, C, X, Z, Y);
 * dash_edit_row is the field's row (list_row's), the text and its caret as
 * its value, a click placing the caret and a drag, a Shift+click or a
 * double click selecting: true when chosen (Enter). */
void dash_edit_begin(const char *key, const char *text);
/* a network folder's address, a user's name or a password (secret), in a field at at (the window's pixels) */
void dash_edit_begin_login(const char *key, const char *text, bool secret, const SDL_Rect *at);
void dash_edit_end(void);
#ifdef __ANDROID__
/* the phone's own keyboard for the next text input: a finger's (finger and
 * the last input one), else the dashboard's */
void dash_phone_keyboard(bool finger);
#endif
void dash_edit_type(const char *s);
void dash_edit_rub_out(void);
void dash_edit_left(void);
void dash_edit_right(void);
void dash_edit_keys(void);
bool dash_edit_row(List *l, const char *label);
/* D.edit_tmp drawn from x, w wide, at ty, with its caret (scrolled to it;
 * right: kept at the right while it fits) */
void dash_edit_draw(float x, float w, float ty, float size, bool right);
/* The text fields' on-screen keyboard (an address, a game's name), in a
 * panel over the screen: the Xbox's always (no keyboard comes up there for
 * a gamepad), the PC's for a field opened with a gamepad (D.edit_osk), as
 * the console's. While a field is edited its screen takes the input first
 * (dash_text_take: D.in into *in, its presses gone from D.in, typed text
 * kept), then after its list draws the panel with it: true when it's done
 * (Done, B, Enter), the text in buf (cap) kept. Its hints are the screen's
 * to draw (the keys'). */
void dash_text_take(In *in);
bool dash_text_panel(const In *in, const char *label);     /* (D.edit_tmp's) */
void dash_text_hints(const In *in);
/* A game's covers (dash_cover.c): the one it has; box art to download, by
 * its name or a search; the game's own pictures; a picture file of the
 * user's (dash_cover_from_file, dash.c's file dialog: the file picked,
 * once, from dash_cover_file_take). */
void dash_cover_open(LibGame *g);
void scr_cover(void);
void dash_cover_from_file(void);
bool dash_cover_file_take(char *out, size_t n);
/* The file browser (dash_browse.c), the dashboard's own for the gamepad,
 * the keyboard and the mouse: dash_browse_games adds folders and game
 * files to the library; dash_browse_file has one file chosen (exts:
 * "png;jpg", NULL any) and hands it to cb as a file dialog would. */
void dash_browse_games(void);
void dash_browse_file(const char *title, const char *exts, SDL_DialogFileCallback cb, void *ud);
void dash_browse_folder(const char *title, SDL_DialogFileCallback cb, void *ud);
#ifdef XBASED_UWP
/* the drives looked at behind, ahead of the first browse (the Xbox's broker is slow) */
void dash_browse_warm(void);
#endif
/* the custom soundtracks made again from the folder set (soundtracks.c), on their thread */
void dash_soundtracks_sync(void);
void scr_browse(void);
/* a game file started without adding it to the library: one chosen, or
 * dropped on the window; dash_take_folder starts it from the UI's thread */
void dash_play_file_later(const char *path);
void dash_pick_play_file(void);
void dash_take_folder(void);

/* the game's files */
void game_cfg_path(const LibGame *g, char *out, size_t n);
/* the controls on the Duke's picture (dash_pad.c, #455) */
void scr_padmap(void);
/* the controls the screens show (a game's: the global ones, its own over
 * them), and the ones a change goes to (a game's own, turned on by it) */
const Config *dash_pad_shown(void);
Config *dash_pad_edit(void);
/* player p's device as the screens name it (a game's: its own, or the
 * global one's, said so) */
void dash_device_text(int p, char *out, size_t n);
void pad_draw_target(float cx, float top, float w, int input);
/* ... and a steering wheel's (#556), its input (IW_*) lit */
void pad_draw_wheel_target(float cx, float top, float w, int input);
void pad_draw_gun_target(float cx, float top, float w, int input);
/* player p's wheel in the menu, as the game gives it (win_main.c
 * player_wheel): the k-th open one, -1 none */
int dash_player_wheel(int p, int device);
void pad_forget(void);  /* its textures, before the interface goes */
/* player p's controller as a game gives it (win_main.c player_pad): its
 * device (ImMap's: -2 none, -1 the keyboard, 0 auto: the p-th plugged in,
 * k the k-th), NULL for none or the keyboard */
SDL_Gamepad *dash_player_pad(int p, int device);
void states_dir(const LibGame *g, char *out, size_t n);
void launch_game(LibGame *g, const char *extra);
/* The Xbox dashboard on the hard disk's C: drive (xboxdash.xbe), run with
 * the tray empty; a notice when it isn't there */
bool dash_xbox_dashboard_installed(void);
void dash_open_xbox_dashboard(void);

#endif
