/*
 * xbased front end — a game's covers (dash_int.h): the cover it has, and
 * where another comes from, each once. Download from the internet:
 * libretro-thumbnails' list (library.c lib_cover_candidates), the names
 * that fit the game first and a search for the others (the on-screen
 * keyboard's, dash_find.c), the selected name's picture fetched while it
 * is the one looked at; a title two editions share (Dead or Alive
 * Ultimate's two discs) or a name the list spells another way had the
 * wrong cover or none (#318). Your covers: the game's own folder, those
 * downloaded, added from a file or copied there by hand. From a file, the
 * folder opened (not on the Xbox), the cover taken off.
 */
#include "native/app/ui/dash_int.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define ROWS 40             /* names shown */
#define MINE 200            /* the game's own pictures listed */

enum { HUB, ONLINE, OWN };

static struct {
    LibGame *g;
    int view;
    int hub_sel;            /* the first view's row, kept while another is open */
    char q[64];             /* the search ("": the names that fit the game) */
    bool editing;           /* typing it */
    bool best;              /* the selection to the best name once the list is read */
    char files[MINE][256];  /* the game's own pictures (OWN), listed as it opens */
    int nfiles;
    char del[256];          /* the one asked to be deleted */
} C;

static void edit(bool on)
{
    C.editing = on;
    D.typing = on;
    if (on) {
#ifdef __ANDROID__
        dash_phone_keyboard(true);  /* (a finger's: the phone's keyboard) */
#endif
        SDL_StartTextInput(SDL_GetKeyboardFocus());
    } else {
        SDL_StopTextInput(SDL_GetKeyboardFocus());
    }
}

static void view(int v)
{
    if (C.view == HUB) {
        C.hub_sel = D.sel[SCR_COVER];
    }
    C.view = v;
    D.scroll[SCR_COVER] = 0;
    if (v == HUB) {
        D.sel[SCR_COVER] = C.hub_sel;
        C.nfiles = lib_cover_files(C.g, C.files, MINE);
    } else if (v == ONLINE) {
        C.q[0] = 0;
        lib_cover_picker_open();
        D.sel[SCR_COVER] = 0;
        C.best = true;          /* the best name (row 0 is the search) as soon as there is one */
    } else {
        C.nfiles = lib_cover_files(C.g, C.files, MINE);
        D.sel[SCR_COVER] = 0;
        for (int i = 0; i < C.nfiles; i++) {
            if (lib_cover_is(C.g, C.files[i])) {
                D.sel[SCR_COVER] = i;
            }
        }
    }
    edit(false);
}

void dash_cover_open(LibGame *g)
{
    C.g = g;
    C.view = HUB;
    C.hub_sel = 0;
    C.nfiles = lib_cover_files(g, C.files, MINE);     /* (counted on Your covers' row) */
    D.sel[SCR_COVER] = 0;
    D.scroll[SCR_COVER] = 0;
    dash_push(SCR_COVER);
    edit(false);
}

/* a name as its row shows it: without its extension */
static void row_name(const char *nm, char *out, size_t n)
{
    snprintf(out, n, "%s", nm);
    char *dot = strrchr(out, '.');
    if (dot && dot != out && (!SDL_strcasecmp(dot, ".png") || !SDL_strcasecmp(dot, ".jpg") ||
                              !SDL_strcasecmp(dot, ".jpeg"))) {
        *dot = 0;
    }
}

/* a picture in the box (x, y, w, h), as big as it fits, its shape kept */
static void fit_image(UiTex *t, float x, float y, float w, float h)
{
    float tw = 1, th = 1;
    ui_texture_size(t, &tw, &th);
    if (tw <= 0 || th <= 0) {
        return;
    }
    const float s = fminf(w / tw, h / th), dw = tw * s, dh = th * s;
    ui_image(t, x + (w - dw) / 2, y + (h - dh) / 2, dw, dh, 1.0f);
}

/* the picture box on the left: t, or what's said in its place (note) */
static void picture(UiTex *t, const char *note)
{
    const float ch = ui_h() - 300, cw = ch * 0.7f, px = 70, py = 150;
    ui_round(px, py, cw, ch, 10, (UiColor){0x0E, 0x26, 0x07, 0xFF});
    if (t) {
        fit_image(t, px + 6, py + 6, cw - 12, ch - 12);
    } else if (note) {
        ui_text_fit(px + cw / 2, py + ch / 2 - 12, note, 22, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_CENTER, cw - 20);
    }
    ui_round_outline(px, py, cw, ch, 10, 1, UI_GREEN_DIM);
}

static void delete_yes(Dash *d)
{
    (void)d;
    if (C.g && C.del[0] && lib_delete_cover_file(C.g, C.del)) {
        const int keep = D.sel[SCR_COVER];
        C.nfiles = lib_cover_files(C.g, C.files, MINE);
        D.sel[SCR_COVER] = keep < C.nfiles ? keep : (C.nfiles ? C.nfiles - 1 : 0);
    }
    C.del[0] = 0;
}

/* the first view: the cover, and where another comes from */
static void hub(LibGame *g, float lx, float ly, float lw, float lh)
{
    const bool arcade = xd_is_arcade(&g->g);
    UiTex *cur = lib_cover(g);
    picture(cur, T(S_COVER_NO_COVER));
    List l;
    list_begin(&l, lx, ly, lw, lh, 60);
    l.focused = !D.ask;
    /* (a Chihiro game's box isn't in the list: OutRun 2's would be its Xbox port's) */
    if (!arcade && list_row(&l, T(S_COVER_ONLINE), NULL, NULL)) {
        view(ONLINE);
        list_end(&l);
        return;
    }
    char count[16] = "";
    if (C.nfiles) {
        snprintf(count, sizeof(count), "%d", C.nfiles);
    }
    if (list_row(&l, T(S_COVER_MINE), count[0] ? count : NULL, NULL)) {
        view(OWN);
        list_end(&l);
        return;
    }
    if (list_row(&l, T(S_COVER_FILE), NULL, NULL)) {
        dash_cover_from_file();
    }
#if !defined(XBASED_UWP) && !defined(__ANDROID__)   /* (a phone: nothing opens a path) */
    const bool open_dir = list_row(&l, T(S_COVER_OPEN_DIR), NULL, NULL);
    if (list_selected(&l)) {
        dash_help(T(S_H_COVER_DIR), HELP_NOW);  /* what goes in it */
    }
    if (open_dir) {
        char dir[1200];
        lib_cover_dir(g, dir, sizeof(dir));
        SDL_CreateDirectory(dir);
#ifdef _WIN32
        for (char *c = dir; *c; c++) {
            *c = *c == '/' ? '\\' : *c;
        }
#endif
        if (!SDL_OpenURL(dir)) {
            dash_toast(SDL_GetError());
        }
    }
#endif
    if (lib_has_cover(g) && list_row(&l, T(S_COVER_REMOVE), NULL, NULL)) {
        lib_remove_cover(g);
        C.nfiles = lib_cover_files(g, C.files, MINE);
        dash_toast(T(S_COVER_REMOVED));
    }
    list_end(&l);
    dash_help_draw();
    if (D.in.back) {
        dash_pop();
        return;
    }
    draw_hints(T(S_SELECT), T(S_BACK), NULL, NULL);
}

/* the game's own pictures, the one in use marked */
static void own(LibGame *g, float lx, float ly, float lw, float lh)
{
    List l;
    list_begin(&l, lx, ly, lw, lh, 52);
    l.focused = !D.ask;
    const char *looked = NULL;
    for (int i = 0; i < C.nfiles; i++) {
        char nm[256];
        row_name(C.files[i], nm, sizeof(nm));
        if (list_row(&l, nm, lib_cover_is(g, C.files[i]) ? T(S_COVER_IN_USE) : NULL, NULL)) {
            if (lib_use_cover(g, C.files[i])) {
                dash_toast(T(S_COVER_SET));
                view(HUB);
                list_end(&l);
                return;
            }
            dash_toast(T(S_COVER_BAD));
        }
        if (list_selected(&l)) {
            looked = C.files[i];
        }
    }
    list_end(&l);
    if (!C.nfiles) {
        char lines[6][512];
        const int nl = dash_wrap_lines(T(S_COVER_MINE_NONE), 22, UI_FONT_REGULAR, lw - 40, lines, 6);
        for (int i = 0; i < nl; i++) {
            ui_text(lx + 20, ly + 14 + 32 * i, lines[i], 22, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_LEFT);
        }
    }
    picture(looked ? lib_cover_file_tex(g, looked) : NULL, looked ? T(S_COVER_BAD) : NULL);
    if (D.in.x && looked && !D.ask) {
        snprintf(C.del, sizeof(C.del), "%s", looked);
        dash_ask(T(S_COVER_DELETE_Q), delete_yes);
    } else if (D.in.back && !D.ask) {
        view(HUB);
        return;
    }
    draw_hints(C.nfiles ? T(S_SELECT) : NULL, T(S_BACK), C.nfiles ? T(S_DELETE) : NULL, NULL);
}

/* box art from the internet: the names that fit, best first, or searched */
static void online(LibGame *g, float px, float py, float W, float H)
{
    const float ch = H - 300, cw = ch * 0.7f;
    const char *names[ROWS];
    const int n = lib_cover_candidates(g, C.q, names, ROWS);
    if (C.best && n != -1) {
        D.sel[SCR_COVER] = n > 0 ? 1 : 0;
        C.best = false;
    }
    const bool was_editing = C.editing;
    In in = D.in;
    if (C.editing) {
        /* the keys go to the keyboard, typed or on the screen */
        if (D.in.text) {
            dash_text_type(C.q, sizeof(C.q), D.in.text);
        }
        if (D.in.key == SDLK_BACKSPACE || D.in.key == SDLK_DELETE || D.in.x) {
            dash_text_rub_out(C.q);
        }
        if (D.in.y) {
            dash_text_type(C.q, sizeof(C.q), " ");
        }
        if (D.in.back || D.in.key == SDLK_RETURN || D.in.key == SDLK_KP_ENTER) {
            edit(false);
            in.ok = false;
        }
        memset(&D.in, 0, sizeof(D.in));
        D.in.mx = D.in.my = -1;
        D.in.pad = in.pad;
    }
    const float lx = C.editing ? px : px + cw + 40, ly = py;
    float lw = W - lx - 70, ks = 52;
    if (C.editing) {
        dash_osk_fit(lx, 560, 50, &lw, &ks);    /* (the keyboard beside it) */
    }
    const float lh = H - ly - 110;
    List l;
    list_begin(&l, lx, ly, lw, lh, 52);
    l.focused = !C.editing && !D.ask;
    char shown[96];
    snprintf(shown, sizeof(shown), "%s%s", C.q[0] ? C.q : (C.editing ? "" : T(S_SEARCH_HINT)),
             C.editing && (int)(ui_time() * 2) % 2 ? "_" : "");
    if (list_row(&l, T(S_SEARCH), shown, NULL)) {
        edit(true);
    }
    const char *picked = NULL, *looked = NULL;
    for (int i = 0; i < n; i++) {
        char nm[300];
        row_name(names[i], nm, sizeof(nm));
        if (list_row(&l, nm, NULL, NULL)) {
            picked = names[i];
        }
        if (list_selected(&l)) {
            looked = names[i];
        }
    }
    list_end(&l);
    /* the list's state: being read, unreadable, no name fits; under the
     * rows (on the second it was over From a file's, #385) */
    const char *note = n == -1 ? T(S_COVER_LOADING) : n == -2 ? T(S_COVER_OFFLINE) : n == 0 ? T(S_COVER_NONE) : NULL;
    if (note) {
        ui_text_fit(lx + 20, ly + 52 * 2.25f, note, 20, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_LEFT, lw - 40);
    }
    if (picked) {
        if (lib_set_cover_name(g, picked)) {
            dash_toast(T(S_COVER_SET));
            view(HUB);
            return;
        }
        bool failed = false;
        lib_cover_preview(picked, &failed);
        dash_toast(T(failed ? S_COVER_NOPIC : S_COVER_WAIT));
    }
    if (C.editing) {
        /* the keyboard beside the names */
        const float kx = lx + lw + 50;
        if (!was_editing) {
            /* started this frame (the search row chosen): the press isn't a key's */
            memset(&in, 0, sizeof(in));
            in.mx = in.my = -1;
            in.pad = D.in.pad;
        }
        if (dash_osk(kx, ly, ks, &in, C.q, sizeof(C.q))) {
            edit(false);
        }
        D.in = in;  /* the hints' glyphs: the input's own */
        if (in.pad) {
            draw_hints(T(S_KB_TYPE), T(S_KB_DONE), T(S_DELETE), T(S_KB_SPACE));
        } else {
            draw_hints(T(S_KB_DONE), NULL, T(S_DELETE), NULL);
        }
        return;
    }
    /* the selected name's picture as it downloads, or the game's cover as it is */
    bool failed = false;
    UiTex *t = looked ? lib_cover_preview(looked, &failed) : lib_cover(g);
    picture(t, looked ? T(failed ? S_COVER_NOPIC : S_COVER_DOWNLOADING) : NULL);
    if (D.in.back) {
        view(HUB);
        return;
    }
    draw_hints(T(S_SELECT), T(S_BACK), NULL, NULL);
}

void scr_cover(void)
{
    LibGame *g = C.g;
    if (!g) {
        dash_pop();
        return;
    }
    const float W = ui_w(), H = ui_h();
    const float ch = H - 300, cw = ch * 0.7f, px = 70, py = 150;
    const float lx = px + cw + 40, ly = py, lw = W - lx - 70;
    const float lh = C.view == HUB ? dash_list_h(ly, 60) : H - ly - 110;
    draw_header(T(C.view == ONLINE ? S_COVER_ONLINE : C.view == OWN ? S_COVER_MINE : S_COVERS), g->g.title);
    /* a picture file picked (its dialog's callback may run on a thread of its own) */
    char file[1200];
    if (dash_cover_file_take(file, sizeof(file))) {
        dash_toast(T(lib_set_cover_file(g, file) ? S_COVER_SET : S_COVER_BAD));
        C.nfiles = lib_cover_files(g, C.files, MINE);
    }
    switch (C.view) {
    case ONLINE:
        online(g, px, py, W, H);
        break;
    case OWN:
        own(g, lx, ly, lw, lh);
        break;
    default:
        hub(g, lx, ly, lw, lh);
        break;
    }
}
