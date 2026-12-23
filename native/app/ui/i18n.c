/*
 * xbased front end — the interface's languages (i18n.h).
 */
#include "native/app/ui/i18n.h"

#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>
#ifdef XBASED_UWP
#include "native/compat/uwp/uwp.h"
#endif
#ifdef _WIN32
#include <windows.h>
#else
#include <langinfo.h>
#include <locale.h>
#endif

static const char *const k_str[S_COUNT][L_COUNT] = {
#define X(id, ...) {__VA_ARGS__},
#include "native/app/ui/i18n_strings.h"
#undef X
};

static const char *const k_code[L_COUNT] = {"en", "es", "fr", "de", "it", "pt", "ru", "pl", "ja", "zh", "ko"};
static const char *const k_name[L_COUNT] = {"English", "Español", "Français", "Deutsch", "Italiano", "Português",
                                            "Русский", "Polski", "日本語", "简体中文", "한국어"};

static enum UiLang g_lang = L_EN;

static int from_code(const char *code)
{
    for (int i = 0; i < L_COUNT; i++) {
        if (code && !SDL_strncasecmp(code, k_code[i], 2)) {
            return i;
        }
    }
    return -1;
}

void i18n_set(const char *code)
{
    int l = code && strcmp(code, "auto") ? from_code(code) : -1;
#ifdef XBASED_UWP
    if (l < 0) {
        /* the Xbox: the user's languages (SDL's locales there are the app's
         * own, its manifest's English) */
        char tags[8][16];
        const int nt = uwp_user_languages(tags, 8);
        for (int i = 0; i < nt && l < 0; i++) {
            l = from_code(tags[i]);
        }
    }
#endif
    if (l < 0) {
        int n = 0;
        SDL_Locale **loc = SDL_GetPreferredLocales(&n);
        for (int i = 0; loc && i < n && l < 0; i++) {
            l = from_code(loc[i]->language);
        }
        SDL_free(loc);
    }
    g_lang = l < 0 ? L_EN : (enum UiLang)l;
}

enum UiLang i18n_lang(void)
{
    return g_lang;
}

const char *i18n_code(enum UiLang l)
{
    return k_code[l];
}

const char *i18n_name(enum UiLang l)
{
    return k_name[l];
}

const char *T(enum UiStr s)
{
    const char *t = k_str[s][g_lang];
    return t && *t ? t : k_str[s][L_EN];
}

int i18n_console_lang(void)
{
    /* XC_LANGUAGE: 1 English, 2 Japanese, 3 German, 4 French, 5 Spanish,
     * 6 Italian, 7 Korean, 8 Chinese, 9 Portuguese */
    static const int k_map[L_COUNT] = {1, 5, 4, 3, 6, 9, 1, 1, 2, 8, 7};
    return k_map[g_lang];
}

/* The system's region's dates, Windows' long one ("dddd, MMMM d, yyyy" in
 * the United States, "dd MMMM yyyy" in Britain) or Linux's LC_TIME one
 * ("%m/%d/%Y", "%d/%m/%y"): its day of the month before its month. Read
 * once. None to be had (Linux's C locale): the month first, as before. */
bool i18n_day_first(void)
{
    static int s_first = -1;
    if (s_first >= 0) {
        return s_first;
    }
    s_first = 0;
#ifdef _WIN32
    wchar_t f[96];
    if (GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SLONGDATE, f, 96) > 0) {
        int day = -1, mon = -1;
        bool quoted = false;
        for (int i = 0; f[i] && (day < 0 || mon < 0); ) {
            if (f[i] == L'\'') {
                quoted = !quoted;
                i++;
                continue;
            }
            int k = 1;
            while (!quoted && f[i + k] == f[i]) {
                k++;
            }
            if (!quoted && f[i] == L'd' && k <= 2 && day < 0) {
                day = i;    /* (dddd: the weekday) */
            } else if (!quoted && f[i] == L'M' && mon < 0) {
                mon = i;
            }
            i += quoted ? 1 : k;
        }
        s_first = day >= 0 && mon >= 0 && day < mon;
    }
#elif defined(__APPLE__)
    /* macOS: an app opened from the Finder has no LANG, the system's
     * country is the preferred languages' (es-ES): the month first in the
     * United States' and the Philippines' */
    int n = 0;
    SDL_Locale **loc = SDL_GetPreferredLocales(&n);
    for (int i = 0; loc && i < n; i++) {
        if (loc[i]->country && loc[i]->country[0]) {
            static const char *const k_month_first[] = {"US", "PH", "CA", "PR", "GU", "VI", "AS", "MP", "UM"};
            s_first = 1;
            for (size_t j = 0; j < sizeof(k_month_first) / sizeof(k_month_first[0]); j++) {
                if (!strcmp(loc[i]->country, k_month_first[j])) {
                    s_first = 0;
                }
            }
            break;
        }
    }
    SDL_free(loc);
#else
    locale_t l = newlocale(LC_TIME_MASK, "", (locale_t)0);
    if (l) {
        const char *f = nl_langinfo_l(D_FMT, l);
        const char *day = f ? strstr(f, "%d") : NULL, *mon = f ? strstr(f, "%m") : NULL;
        day = day ? day : f ? strstr(f, "%e") : NULL;
        s_first = day && mon && day < mon;
        freelocale(l);
    } else {
        /* its locale not installed: by its territory (en_GB.UTF-8), the
         * month first in the United States' and the Philippines' */
        const char *v = getenv("LC_ALL");
        v = v && *v ? v : getenv("LC_TIME");
        v = v && *v ? v : getenv("LANG");
        const char *u = v ? strchr(v, '_') : NULL;
        if (u && strlen(u) >= 3) {
            static const char *const k_month_first[] = {"US", "PH", "CA", "PR", "GU", "VI", "AS", "MP", "UM"};
            s_first = 1;
            for (size_t i = 0; i < sizeof(k_month_first) / sizeof(k_month_first[0]); i++) {
                if (!strncmp(u + 1, k_month_first[i], 2)) {
                    s_first = 0;
                }
            }
        }
    }
#endif
    return s_first;
}
