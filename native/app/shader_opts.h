/*
 * xbased front end — a CRT filter's or video signal's options (#805): the
 * built-in filters' scanlines, mask, curvature and corners, and a slang
 * preset's parameters (its passes' #pragma parameter lines, in their
 * order, the "[ ... ]" ones headings), each kept where it differs from the
 * preset's own value in settings/shaders/<id>.ini, a "name=value" a line.
 * The same for every game the filter is used with.
 */
#ifndef NATIVE_APP_SHADER_OPTS_H
#define NATIVE_APP_SHADER_OPTS_H

#include <stdbool.h>
#include <stddef.h>

#define NC_SOPT_MAX 320

typedef struct NcShaderOpt {
    char name[48];          /* the parameter ("" a heading) */
    char label[96];         /* its description, or the heading's text */
    float def, min, max, step;
} NcShaderOpt;

/* The built-in filters' options, by name */
#define NC_SOPT_SCAN "scanlines"
#define NC_SOPT_MASK "mask"
#define NC_SOPT_CURVE "curvature"
#define NC_SOPT_CORNERS "corners"

/* What a "crt" value (sig false) or a "signal" value's options are kept
 * under, *id (false: it has none, off or not there). */
bool nc_sopt_id(const char *v, bool sig, char *id, size_t n);
/* Its options in order, headings among them; how many (0: none). */
int nc_sopt_list(const char *v, bool sig, NcShaderOpt *out, int max);
/* An option's value: as set, else def. */
float nc_sopt_get(const char *id, const char *name, float def);
/* Set (its preset's own value: unset), saved by nc_sopt_save. */
void nc_sopt_set(const char *id, const char *name, float v, float def);
void nc_sopt_clear(const char *id);
bool nc_sopt_any(const char *id);       /* one set */
void nc_sopt_save(void);
/* The ones set as the renderer takes them: "name=value;..." */
void nc_sopt_line(const char *id, char *out, size_t n);
/* A built-in filter's (kind 1-3) look: scanlines, mask, curvature and
 * corners as its shader takes them (hle_present_set_crt_look). */
void nc_sopt_builtin_look(int kind, float look[4]);

#endif
