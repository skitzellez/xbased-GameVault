/*
 * xbased front end — a CRT filter's or video signal's options (shader_opts.h).
 */
#include "native/app/shader_opts.h"
#include "native/app/presets.h"
#include "native/app/ui/config.h"

#include <SDL3/SDL.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- the built-in filters (vk/swapchain.c's): 1 soft scanlines, 2 a TV, 3
 * an arcade monitor; each in percent, its default the kind's look as it
 * was before it had options */
static const struct {
    const char *name;
    float def[3], step;
} k_builtin[4] = {
    {NC_SOPT_SCAN, {30, 50, 65}, 5},
    {NC_SOPT_MASK, {0, 12, 22}, 5},
    {NC_SOPT_CURVE, {0, 35, 60}, 5},
    {NC_SOPT_CORNERS, {0, 100, 100}, 10},
};
static const char *const k_builtin_id[3] = {"soft", "tv", "arcade"};

bool nc_sopt_id(const char *v, bool sig, char *id, size_t n)
{
    char p[1200];
    id[0] = 0;
    if (!v || !v[0]) {
        return false;
    }
    if (sig) {
        if (!nc_presets_signal_path(v, p, sizeof(p))) {
            return false;
        }
        snprintf(id, n, "%s", v);
        return true;
    }
    const int k = nc_presets_crt_builtin(v);
    if (k) {
        snprintf(id, n, "%s", k_builtin_id[k - 1]);
        return true;
    }
    if (!nc_presets_crt_path(v, p, sizeof(p))) {
        return false;
    }
    /* a user's preset: "file-" and its file's name (no separators in it) */
    const size_t fl = strlen(NC_CRT_FILE);
    snprintf(id, n, "%s%s", strncmp(v, NC_CRT_FILE, fl) ? "" : "file-", strncmp(v, NC_CRT_FILE, fl) ? v : v + fl);
    for (char *c = id; *c; c++) {
        if (*c == '/' || *c == '\\' || *c == ':' || (unsigned char)*c < 32) {
            *c = '_';
        }
    }
    return true;
}

/* ---- a slang preset's parameters, as RetroArch lists them: each pass's
 * source (and what it includes) in turn, a parameter where it first comes;
 * the preset's own values (its lines and those of what it references) over
 * the sources' */

typedef struct Parse {
    int npass;
    char pass[40][1024];
    char key[512][48], val[512][48];
    int nkv;
    NcShaderOpt *out;
    int max, n;
} Parse;

static char *read_text(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    char *b = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        const long len = ftell(f);
        if (len >= 0 && len < (8 << 20) && fseek(f, 0, SEEK_SET) == 0 && (b = malloc((size_t)len + 1))) {
            b[fread(b, 1, (size_t)len, f)] = 0;
        }
    }
    fclose(f);
    return b;
}

/* rel beside the file at path (rel as it is when absolute) */
static void beside(const char *path, const char *rel, char *out, size_t n)
{
    if (rel[0] == '/' || rel[0] == '\\' || (rel[0] && rel[1] == ':')) {
        snprintf(out, n, "%s", rel);
        return;
    }
    const char *s = strrchr(path, '/'), *s2 = strrchr(path, '\\');
    s = s2 > s ? s2 : s;
    snprintf(out, n, "%.*s%s", s ? (int)(s - path + 1) : 0, path, rel);
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) {
        *--e = 0;
    }
    return s;
}

/* a label trimmed, a colon after it too ("VGA Trigger:"), moved to its start */
static void label_trim(char *l)
{
    char *s = trim(l), *e = s + strlen(s);
    while (e > s && (e[-1] == ':' || e[-1] == ' ')) {
        *--e = 0;
    }
    memmove(l, s, strlen(s) + 1);
}

/* a value: quoted, or up to a comment */
static char *unquote(char *v)
{
    v = trim(v);
    if (*v == '"') {
        char *e = strchr(v + 1, '"');
        if (e) {
            *e = 0;
        }
        return v + 1;
    }
    char *c = strchr(v, '#');
    if (c) {
        *c = 0;
    }
    return trim(v);
}

static void preset_read(Parse *P, const char *path, int depth)
{
    char *text = read_text(path);
    if (!text) {
        return;
    }
    for (char *line = text, *next; line; line = next) {
        next = strchr(line, '\n');
        if (next) {
            *next++ = 0;
        }
        char *s = trim(line);
        if (!strncmp(s, "#reference", 10)) {
            char to[1024];
            beside(path, unquote(s + 10), to, sizeof(to));
            if (depth < 8) {
                preset_read(P, to, depth + 1);
            }
            continue;
        }
        char *eq = strchr(s, '=');
        if (s[0] == '#' || !eq) {
            continue;
        }
        *eq = 0;
        const char *k = trim(s), *v = unquote(eq + 1);
        if (!strcmp(k, "shaders")) {
            P->npass = atoi(v) < 40 ? atoi(v) : 40;
        } else if (!strncmp(k, "shader", 6) && k[6] >= '0' && k[6] <= '9' && strspn(k + 6, "0123456789") == strlen(k + 6)) {
            const int i = atoi(k + 6);
            if (i < 40) {
                beside(path, v, P->pass[i], sizeof(P->pass[i]));
            }
        } else if (strlen(k) < sizeof(P->key[0]) && strlen(v) < sizeof(P->val[0])) {
            int i = 0;
            while (i < P->nkv && strcmp(P->key[i], k)) {
                i++;
            }
            if (i < 512) {
                snprintf(P->key[i], sizeof(P->key[i]), "%s", k);
                snprintf(P->val[i], sizeof(P->val[i]), "%s", v);
                P->nkv += i == P->nkv;
            }
        }
    }
    free(text);
}

/* "#pragma parameter NAME "DESCRIPTION" initial min max [step]" */
static void param_line(Parse *P, char *s)
{
    char *name = trim(s);
    char *sp = name + strcspn(name, " \t");
    if (!*sp) {
        return;
    }
    *sp++ = 0;
    char *q = strchr(sp, '"'), *q2 = q ? strchr(q + 1, '"') : NULL;
    if (!q2 || strlen(name) >= sizeof(P->out[0].name)) {
        return;
    }
    *q2 = 0;
    float f[4] = {0, 0, 0, 0};
    const int got = sscanf(q2 + 1, "%f %f %f %f", &f[0], &f[1], &f[2], &f[3]);
    if (got < 3) {
        return;
    }
    for (int i = 0; i < P->n; i++) {
        if (!strcmp(P->out[i].name, name)) {
            return;     /* (where it first came) */
        }
    }
    if (P->n >= P->max) {
        return;
    }
    NcShaderOpt *o = &P->out[P->n++];
    snprintf(o->name, sizeof(o->name), "%s", name);
    snprintf(o->label, sizeof(o->label), "%s", q + 1);
    o->def = f[0];
    o->min = f[1];
    o->max = f[2];
    o->step = got > 3 && f[3] > 0 ? f[3] : (f[2] - f[1]) / 100.0f;
}

static void source_read(Parse *P, const char *path, int depth)
{
    char *text = read_text(path);
    if (!text) {
        return;
    }
    for (char *line = text, *next; line; line = next) {
        next = strchr(line, '\n');
        if (next) {
            *next++ = 0;
        }
        char *s = trim(line);
        if (!strncmp(s, "#include", 8) && depth < 8) {
            char to[1024];
            beside(path, unquote(s + 8), to, sizeof(to));
            source_read(P, to, depth + 1);
        } else if (!strncmp(s, "#pragma", 7)) {
            s = trim(s + 7);
            if (!strncmp(s, "parameter", 9) && (s[9] == ' ' || s[9] == '\t')) {
                param_line(P, s + 9);
            }
        }
    }
    free(text);
}

/* a description as a label: trimmed, a run-together name ("hardScan",
 * Lottes') as words, its first letter a capital */
static void tidy_label(char *l)
{
    label_trim(l);
    if (!strchr(l, ' ')) {
        char o[96];
        size_t k = 0;
        for (size_t i = 0; l[i] && k + 2 < sizeof(o); i++) {
            const bool up = isupper((unsigned char)l[i]);
            if (up && i && islower((unsigned char)l[i - 1])) {
                o[k++] = ' ';
                /* a word ("Scan") lower case, a letter alone ("X") as it is */
                o[k++] = l[i + 1] && islower((unsigned char)l[i + 1]) ? (char)tolower((unsigned char)l[i]) : l[i];
                continue;
            }
            o[k++] = l[i];
        }
        o[k] = 0;
        snprintf(l, 96, "%s", o);
    }
    l[0] = (char)toupper((unsigned char)l[0]);
}

/* "[ CRT MASK OPTIONS ]:" a heading, "CRT mask options" (true): in capitals,
 * its words but the first lower case, those of two or three letters
 * (CRT, RGB) as they are but a few small ones */
static bool heading(char *l)
{
    label_trim(l);
    const char *s = l, *e = strrchr(s, ']');
    if (s[0] != '[' || !e) {
        return false;
    }
    char t[96];
    snprintf(t, sizeof(t), "%.*s", (int)(e - s - 1), s + 1);
    char *h = trim(t);
    bool lower = false;
    for (const char *c = h; *c; c++) {
        lower = lower || islower((unsigned char)*c);
    }
    for (char *w = h; !lower && *w;) {
        size_t n = 0;
        while (isalpha((unsigned char)w[n])) {
            n++;
        }
        static const char *const small[] = {"AND", "OF", "THE", "FOR", "TO", "IN", "ON", "OR", "BY", "AT", "VS"};
        bool keep = n >= 2 && n <= 3;
        for (size_t k = 0; keep && k < sizeof(small) / sizeof(small[0]); k++) {
            keep = !(strlen(small[k]) == n && !strncmp(w, small[k], n));
        }
        for (size_t k = keep || w == h ? 1 : 0; !keep && k < n; k++) {
            w[k] = (char)tolower((unsigned char)w[k]);
        }
        w += n;
        while (*w && !isalpha((unsigned char)*w)) {
            w++;
        }
    }
    snprintf(l, 96, "%s", h);
    return true;
}

/* A word most of a preset's labels start with ("CRTGeom Target Gamma"):
 * out of them, all but two having it */
static void common_word_out(NcShaderOpt *o, int n)
{
    int params = 0;
    for (int i = 0; i < n; i++) {
        params += o[i].name[0] != 0;
    }
    if (params < 6) {
        return;
    }
    char w[48] = "";
    for (int i = 0; i < n && !w[0]; i++) {
        const size_t len = strcspn(o[i].label, " ");
        if (o[i].name[0] && o[i].label[len] && len >= 4 && len < sizeof(w) - 1) {
            snprintf(w, sizeof(w), "%.*s ", (int)len, o[i].label);
        }
    }
    int have = 0;
    for (int i = 0; w[0] && i < n; i++) {
        have += o[i].name[0] && !strncmp(o[i].label, w, strlen(w));
    }
    if (!w[0] || have < params - 2) {
        return;
    }
    for (int i = 0; i < n; i++) {
        if (o[i].name[0] && !strncmp(o[i].label, w, strlen(w)) && o[i].label[strlen(w)]) {
            memmove(o[i].label, o[i].label + strlen(w), strlen(o[i].label + strlen(w)) + 1);
            o[i].label[0] = (char)toupper((unsigned char)o[i].label[0]);
        }
    }
}

static int preset_opts(const char *path, NcShaderOpt *out, int max)
{
    Parse *P = calloc(1, sizeof(*P));
    if (!P) {
        return 0;
    }
    P->out = out;
    P->max = max;
    preset_read(P, path, 0);
    for (int i = 0; i < P->npass; i++) {
        if (P->pass[i][0]) {
            source_read(P, P->pass[i], 0);
        }
    }
    /* the preset's values; headings; notes ("INFO --> ...") and fixed ones out */
    int n = 0;
    for (int i = 0; i < P->n; i++) {
        NcShaderOpt o = out[i];
        for (int k = 0; k < P->nkv; k++) {
            if (!strcmp(P->key[k], o.name)) {
                o.def = strtof(P->val[k], NULL);
            }
        }
        label_trim(o.label);
        const char *t = o.label;
        if (heading(o.label)) {
            o.name[0] = 0;
        } else if ((!strncmp(t, "INFO", 4) && !isalpha((unsigned char)t[4])) || !(o.max > o.min)) {
            continue;
        } else {
            tidy_label(o.label);
        }
        out[n++] = o;
    }
    /* a heading with nothing under it (another next, or the end) out */
    int m = 0;
    for (int i = 0; i < n; i++) {
        if (!out[i].name[0] && (i + 1 == n || !out[i + 1].name[0])) {
            continue;
        }
        out[m++] = out[i];
    }
    common_word_out(out, m);
    free(P);
    return m;
}

int nc_sopt_list(const char *v, bool sig, NcShaderOpt *out, int max)
{
    const int k = sig ? 0 : nc_presets_crt_builtin(v);
    if (k) {
        int n = 0;
        for (int i = 0; i < 4 && n < max; i++, n++) {
            memset(&out[n], 0, sizeof(out[n]));
            snprintf(out[n].name, sizeof(out[n].name), "%s", k_builtin[i].name);
            out[n].def = k_builtin[i].def[k - 1];
            out[n].max = 100;
            out[n].step = k_builtin[i].step;
        }
        return n;
    }
    char p[1200];
    if (!(sig ? nc_presets_signal_path(v, p, sizeof(p)) : nc_presets_crt_path(v, p, sizeof(p)))) {
        return 0;
    }
    return preset_opts(p, out, max);
}

/* ---- the values set: each filter's file, read when first asked for and
 * again when another program changed it, written by nc_sopt_save */

typedef struct Set {
    char id[112];
    int n;
    char name[NC_SOPT_MAX][48];
    float val[NC_SOPT_MAX];
    bool dirty;
    Uint64 checked;         /* its file last looked at (SDL_GetTicks) */
    SDL_Time mtime;         /* ... its time then (0: none) */
} Set;

static Set g_set[4];
static int g_next;          /* the one to make room in next */

static void set_path(const char *id, char *out, size_t n)
{
    snprintf(out, n, "%ssettings/shaders/%s.ini", cfg_data_dir(), id);
}

static SDL_Time file_time(const char *path)
{
    SDL_PathInfo pi;
    return SDL_GetPathInfo(path, &pi) ? pi.modify_time : 0;
}

static void set_load(Set *s)
{
    char path[1300];
    set_path(s->id, path, sizeof(path));
    s->n = 0;
    s->dirty = false;
    s->mtime = file_time(path);
    s->checked = SDL_GetTicks();
    char *text = s->mtime ? read_text(path) : NULL;
    for (char *line = text, *next; line; line = next) {
        next = strchr(line, '\n');
        if (next) {
            *next++ = 0;
        }
        char *t = trim(line), *eq = strchr(t, '=');
        if (t[0] == '#' || !eq || s->n >= NC_SOPT_MAX) {
            continue;
        }
        *eq = 0;
        const char *k = trim(t);
        char *end;
        const float v = strtof(eq + 1, &end);
        if (k[0] && strlen(k) < sizeof(s->name[0]) && end != eq + 1 && isfinite(v)) {
            snprintf(s->name[s->n], sizeof(s->name[0]), "%s", k);
            s->val[s->n++] = v;
        }
    }
    free(text);
}

static void set_write(Set *s)
{
    char path[1300], dir[1300];
    set_path(s->id, path, sizeof(path));
    s->dirty = false;
    if (!s->n) {
        remove(path);
        s->mtime = 0;
        return;
    }
    snprintf(dir, sizeof(dir), "%ssettings/shaders", cfg_data_dir());
    SDL_CreateDirectory(dir);
    FILE *f = fopen(path, "wb");
    if (!f) {
        return;
    }
    fputs("# The options changed from the shader's own values (a line taken out: its own again)\n", f);
    for (int i = 0; i < s->n; i++) {
        fprintf(f, "%s=%.6g\n", s->name[i], (double)s->val[i]);
    }
    fclose(f);
    s->mtime = file_time(path);
}

static Set *set_get(const char *id)
{
    for (int i = 0; i < 4; i++) {
        Set *s = &g_set[i];
        if (!strcmp(s->id, id) && s->id[0]) {
            if (!s->dirty && SDL_GetTicks() - s->checked > 2000) {
                char path[1300];
                set_path(id, path, sizeof(path));
                s->checked = SDL_GetTicks();
                if (file_time(path) != s->mtime) {
                    set_load(s);
                }
            }
            return s;
        }
    }
    Set *s = &g_set[g_next];
    g_next = (g_next + 1) % 4;
    if (s->dirty) {
        set_write(s);
    }
    snprintf(s->id, sizeof(s->id), "%s", id);
    set_load(s);
    return s;
}

float nc_sopt_get(const char *id, const char *name, float def)
{
    const Set *s = set_get(id);
    for (int i = 0; i < s->n; i++) {
        if (!strcmp(s->name[i], name)) {
            return s->val[i];
        }
    }
    return def;
}

void nc_sopt_set(const char *id, const char *name, float v, float def)
{
    Set *s = set_get(id);
    int i = 0;
    while (i < s->n && strcmp(s->name[i], name)) {
        i++;
    }
    if (fabsf(v - def) <= 1e-6f * fmaxf(1.0f, fabsf(def))) {
        if (i < s->n) {
            memmove(&s->name[i], &s->name[i + 1], sizeof(s->name[0]) * (size_t)(s->n - i - 1));
            memmove(&s->val[i], &s->val[i + 1], sizeof(s->val[0]) * (size_t)(s->n - i - 1));
            s->n--;
            s->dirty = true;
        }
        return;
    }
    if (i == s->n) {
        if (s->n >= NC_SOPT_MAX || strlen(name) >= sizeof(s->name[0])) {
            return;
        }
        snprintf(s->name[s->n++], sizeof(s->name[0]), "%s", name);
    }
    s->val[i] = v;
    s->dirty = true;
}

void nc_sopt_clear(const char *id)
{
    Set *s = set_get(id);
    s->dirty = s->dirty || s->n;
    s->n = 0;
}

bool nc_sopt_any(const char *id)
{
    return set_get(id)->n > 0;
}

void nc_sopt_save(void)
{
    for (int i = 0; i < 4; i++) {
        if (g_set[i].dirty) {
            set_write(&g_set[i]);
        }
    }
}

void nc_sopt_line(const char *id, char *out, size_t n)
{
    const Set *s = set_get(id);
    size_t k = 0;
    out[0] = 0;
    for (int i = 0; i < s->n && k < n; i++) {
        k += (size_t)snprintf(out + k, n - k, "%s=%.6g;", s->name[i], (double)s->val[i]);
    }
}

void nc_sopt_builtin_look(int kind, float look[4])
{
    static const float unit[4] = {0.01f, 0.01f, 0.001f, 0.01f};    /* curvature 100: 0.1 */
    const int k = kind >= 1 && kind <= 3 ? kind : 3;
    for (int i = 0; i < 4; i++) {
        look[i] = nc_sopt_get(k_builtin_id[k - 1], k_builtin[i].name, k_builtin[i].def[k - 1]) * unit[i];
    }
}
