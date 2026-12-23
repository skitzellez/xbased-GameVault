/*
 * xbased front end — the picture's shader presets (presets.h).
 */
#include "native/app/presets.h"
#include "native/app/ui/config.h"

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

typedef struct Entry {
    const char *id, *path;      /* the setting's value; the file under shaders/ */
} Entry;

/* libretro's slang-shaders, as tools/release/bundle_shaders.py copies them */
static const Entry k_crt[] = {
    {NC_CRT_GUEST, "crt/crt-guest-advanced.slangp"},
    {NC_CRT_LOTTES, "crt/crt-lottes.slangp"},
    {NC_CRT_GEOM, "crt/crt-geom.slangp"},
    {NC_CRT_BEAM, "subframe-bfi/crt-beam-simulator.slangp"},
};
/* the signal alone, no tube: Guest's decoupled NTSC and PAL passes */
static const Entry k_sig[] = {
    {"ntsc-composite", "ntsc/shaders/decoupled-guest/decoupled-guest-advanced-ntsc 1-Composite.slangp"},
    {"ntsc-svideo", "ntsc/decoupled-guest-advanced-ntsc 0-Svideo.slangp"},
    {"pal-composite", "pal/shaders/decoupled-guest/decoupled-guest-advanced-pal 2-Composite.slangp"},
    {"rf", "ntsc/decoupled-guest-advanced-ntsc 2-RF.slangp"},
};

static bool is_file(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

/* rel under a shaders folder: the data folder's, then the program's */
static bool find(const char *rel, char *out, size_t n)
{
#ifdef XBASED_UWP
    /* the Xbox: no librashader (its DLL a desktop one), the built-in filters only */
    (void)rel;
    out[0] = 0;
    return false;
#endif
    const char *dirs[2] = {cfg_data_dir(), cfg_exe_dir()};
    for (int i = 0; i < 2; i++) {
        snprintf(out, n, "%sshaders/%s", dirs[i], rel);
        if (is_file(out)) {
            return true;
        }
        if (i == 0 && !strcmp(dirs[0], dirs[1])) {
            break;
        }
    }
    out[0] = 0;
    return false;
}

static bool lookup(const Entry *e, size_t ne, const char *v, char *out, size_t n)
{
    out[0] = 0;
    if (!v || !v[0]) {
        return false;
    }
    for (size_t i = 0; i < ne; i++) {
        if (!strcmp(v, e[i].id)) {
            return find(e[i].path, out, n);
        }
    }
    return false;
}

int nc_presets_crt_builtin(const char *v)
{
    if (!v || v[0] < '0' || v[0] > '9') {
        return 0;
    }
    const int k = atoi(v);
    return k >= 1 && k <= 3 ? k : 0;
}

bool nc_presets_crt_path(const char *v, char *out, size_t n)
{
    if (v && !strncmp(v, NC_CRT_FILE, strlen(NC_CRT_FILE))) {
        const char *name = v + strlen(NC_CRT_FILE);
        if (!name[0] || strchr(name, '/') || strchr(name, '\\')) {
            out[0] = 0;
            return false;
        }
        return find(name, out, n);
    }
    return lookup(k_crt, sizeof(k_crt) / sizeof(k_crt[0]), v, out, n);
}

bool nc_presets_signal_path(const char *v, char *out, size_t n)
{
    return lookup(k_sig, sizeof(k_sig) / sizeof(k_sig[0]), v, out, n);
}

bool nc_presets_is_beam(const char *v)
{
    return v && !strcmp(v, NC_CRT_BEAM);
}

static int by_name(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

int nc_presets_user(char (*names)[128], int max)
{
#ifdef XBASED_UWP
    (void)names;
    (void)max;
    return 0;
#endif
    const char *dirs[2] = {cfg_data_dir(), cfg_exe_dir()};
    int n = 0;
    for (int i = 0; i < 2 && n < max; i++) {
        if (i == 1 && !strcmp(dirs[0], dirs[1])) {
            break;
        }
        char d[1200];
        snprintf(d, sizeof(d), "%sshaders", dirs[i]);
        DIR *dd = opendir(d);
        if (!dd) {
            continue;
        }
        struct dirent *e;
        while ((e = readdir(dd)) && n < max) {
            const size_t len = strlen(e->d_name);
            if (len < 7 || len >= 128 || strcasecmp(e->d_name + len - 7, ".slangp") != 0) {
                continue;
            }
            bool dup = false;
            for (int k = 0; k < n && !dup; k++) {
                dup = !strcmp(names[k], e->d_name);
            }
            if (!dup) {
                snprintf(names[n++], 128, "%s", e->d_name);
            }
        }
        closedir(dd);
    }
    qsort(names, (size_t)n, sizeof(names[0]), by_name);
    return n;
}

int nc_presets_beam_fit(float hz, float console_hz)
{
    if (hz <= 0 || console_hz <= 0) {
        return 0;
    }
    const int k = (int)(hz / console_hz + 0.5f);
    /* 2 to 8 refreshes a frame within 1 %: what the emulated vblank keeps to
     * with the beam simulator on (nv2a.c place_vblank, win_main.c presets_apply) */
    if (k < 2 || k > 8 || fabsf(hz - console_hz * (float)k) > 0.01f * console_hz * (float)k) {
        return 0;
    }
    return k;
}
