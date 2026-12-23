/*
 * xbased front end — a CRT filter's or video signal's options (#805,
 * dash_int.h), A on its row: the built-in filters' four, a preset's
 * parameters in its own order under its headings (LB and RB from one to
 * the next), each stepped as the preset says; X puts the selected one back
 * at the filter's own value, the last row every one. In a game's menu a
 * panel at the left over the game's picture itself, which changes with
 * them (win_main.c live_cfg). Kept per filter for every game
 * (shader_opts.h).
 */
#include "native/app/ui/dash_int.h"
#include "native/app/presets.h"
#include "native/app/shader_opts.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static struct {
    char v[160], id[128], title[128];
    bool sig, builtin;
    NcShaderOpt opt[NC_SOPT_MAX];
    int n;
} S;

void shader_opts_open(const char *v, bool sig, const char *title)
{
    if (!nc_sopt_id(v, sig, S.id, sizeof(S.id))) {
        return;
    }
    S.n = nc_sopt_list(v, sig, S.opt, NC_SOPT_MAX);
    if (!S.n) {
        return;
    }
    snprintf(S.v, sizeof(S.v), "%s", v);
    snprintf(S.title, sizeof(S.title), "%s", title);
    S.sig = sig;
    S.builtin = !sig && nc_presets_crt_builtin(v);
    int first = 0;
    while (first < S.n && !S.opt[first].name[0]) {
        first++;        /* (on the first option, under its heading) */
    }
    D.sel[SCR_SHADER_OPTS] = first;
    D.scroll[SCR_SHADER_OPTS] = 0;
    dash_push(SCR_SHADER_OPTS);
}

/* the built-in filters' options' names and help */
static const struct {
    const char *name;
    enum UiStr label, help;
} k_builtin[] = {
    {NC_SOPT_SCAN, S_SO_SCAN, S_H_SO_SCAN},
    {NC_SOPT_MASK, S_SO_MASK, S_H_SO_MASK},
    {NC_SOPT_CURVE, S_SO_CURVE, S_H_SO_CURVE},
    {NC_SOPT_CORNERS, S_SO_CORNERS, S_H_SO_CORNERS},
};

static int builtin_at(const NcShaderOpt *o)
{
    for (int i = 0; S.builtin && i < (int)(sizeof(k_builtin) / sizeof(k_builtin[0])); i++) {
        if (!strcmp(o->name, k_builtin[i].name)) {
            return i;
        }
    }
    return -1;
}

/* the places a value is written to: its step's, or its default's where
 * that has more ("0.031" stepped by 0.01) */
static int places(float x)
{
    for (int d = 0; d < 4; d++) {
        const double s = fabs((double)x) * pow(10.0, d);
        if (fabs(s - floor(s + 0.5)) < 1e-3) {
            return d;
        }
    }
    return 4;
}

static void val_text(const NcShaderOpt *o, float v, char *out, size_t n)
{
    if (builtin_at(o) >= 0) {
        snprintf(out, n, "%d%%", (int)lroundf(v));
        return;
    }
    const int d = places(o->step) > places(o->def) ? places(o->step) : places(o->def);
    snprintf(out, n, "%.*f", d, (double)v);
    if (!strncmp(out, "-0", 2) && strspn(out + 2, ".0") == strlen(out + 2)) {
        memmove(out, out + 1, strlen(out));     /* (no "-0.00") */
    }
}

/* the next value on the option's steps (from its minimum) past v that way */
static float stepped(const NcShaderOpt *o, float v, int dir)
{
    const float st = o->step > 0 ? o->step : 1;
    const double g = ((double)v - o->min) / st;
    const double k = dir > 0 ? floor(g + 1e-4) + 1 : ceil(g - 1e-4) - 1;
    const float r = o->min + (float)(k * st);
    return r < o->min ? o->min : r > o->max ? o->max : r;
}

static void reset_yes(Dash *d)
{
    (void)d;
    nc_sopt_clear(S.id);
}

void scr_shader_opts(void)
{
    const float W = ui_w(), H = ui_h();
    const bool over = dash_over_game();
    const char *kind = T(S.sig ? S_SIGNAL : S_CRT);
    float lx, ly, lw, row;
    if (over) {
        /* a panel at the left, the game's picture beside it */
        const float pw = floorf(fmaxf(W * 0.44f, 520.0f));
        ui_rect(0, 0, pw, H, (UiColor){0x05, 0x0E, 0x04, 0xFF});
        ui_rect_hgrad(pw, 0, 24, H, (UiColor){0x05, 0x0E, 0x04, 0x90}, (UiColor){0x05, 0x0E, 0x04, 0x00});
        ui_rect(pw - 1, 0, 1.5f, H, ui_alpha(UI_GREEN, 0.45f));
        ui_text_fit(44, 30, S.title, 38, UI_FONT_BOLD, UI_GREEN_HI, UI_ALIGN_LEFT, pw - 88);
        ui_text(46, 76, kind, 20, UI_FONT_REGULAR, UI_GREY, UI_ALIGN_LEFT);
        ui_rect_hgrad(44, 106, pw - 88, 2, ui_alpha(UI_GREEN, 0.9f), ui_alpha(UI_GREEN, 0.0f));
        lx = 50;
        ly = 140;
        lw = pw - 100;
        row = 46;
        dash_help_area(lx + 2, lw - 4);
    } else {
        draw_header(S.title, kind);
        lx = 74;
        ly = 190;
        lw = W - 148;
        row = 58;
    }
    List l;
    list_begin(&l, lx, ly, lw, dash_list_h(ly, row), row);
    l.focused = !D.ask;
    l.fs = over ? 21 : 0;
    const NcShaderOpt *sel = NULL;
    float sel_v = 0;
    for (int i = 0; i < S.n; i++) {
        const NcShaderOpt *o = &S.opt[i];
        if (!o->name[0]) {
            list_heading(&l, o->label);
            continue;
        }
        const int b = builtin_at(o);
        const float v = nc_sopt_get(S.id, o->name, o->def);
        char text[32];
        val_text(o, v, text, sizeof(text));
        int delta = 0;
        list_row(&l, b >= 0 ? T(k_builtin[b].label) : o->label, text, &delta);
        if (list_selected(&l)) {
            sel = o;
            sel_v = v;
            char lo[32], hi[32], def[32], range[160], help[512];
            val_text(o, o->min, lo, sizeof(lo));
            val_text(o, o->max, hi, sizeof(hi));
            val_text(o, o->def, def, sizeof(def));
            snprintf(range, sizeof(range), T(S_H_SO_RANGE), lo, hi, def);
            /* (a preset's whole name, cut on its row, with the range below it) */
            snprintf(help, sizeof(help), b >= 0 ? "%s %s" : "%s\n%s", b >= 0 ? T(k_builtin[b].help) : o->label,
                     range);
            dash_help(help, HELP_NOW);
        }
        if (delta) {
            nc_sopt_set(S.id, o->name, stepped(o, v, delta), o->def);
        }
    }
    const bool any = nc_sopt_any(S.id);
    if (!any) {
        list_next_off(LIST_OFF, 0);
    }
    if (list_row(&l, T(S_SO_RESET), NULL, NULL)) {
        static char q[300];
        snprintf(q, sizeof(q), T(S_SO_RESET_Q), S.title);
        dash_ask(q, reset_yes);
    }
    if (list_selected(&l)) {
        dash_help(T(S_H_SO_RESET), HELP_NOW);
    }
    list_end(&l);
    dash_help_draw();
    const bool changed = sel && fabsf(sel_v - sel->def) > 1e-6f * fmaxf(1.0f, fabsf(sel->def));
    if (changed && D.in.x && !D.ask) {
        nc_sopt_set(S.id, sel->name, sel->def, sel->def);
    }
    if (D.in.back && !D.ask) {
        nc_sopt_save();
        dash_pop();
        return;
    }
    draw_hints(NULL, T(S_BACK), changed ? T(S_SO_DEFAULT) : NULL, NULL);
}
