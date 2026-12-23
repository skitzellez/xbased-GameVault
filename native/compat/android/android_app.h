/*
 * xbased — Android's app (android_app.c): what only the activity knows.
 */
#ifndef NC_ANDROID_APP_H
#define NC_ANDROID_APP_H

#ifdef __ANDROID__
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the activity's String method() (android/: XbasedActivity) into buf; false
 * (buf "") when there is none. Asked through JNI, not the environment: the
 * app's Java and its native code may have a libc each (an ARM library run
 * by an x86 phone's translator). */
bool nc_android_string(const char *method, char *buf, size_t n);
/* the activity's String method(String arg) into buf; false (buf "") when it
 * gave none */
bool nc_android_string_arg(const char *method, const char *arg, char *buf, size_t n);
/* the activity's boolean method(String arg) */
bool nc_android_bool_arg(const char *method, const char *arg);
/* url's body into the file to (an HTTP 2xx answer within max_s seconds,
 * redirects followed), by the system's HTTP: Android has no curl. accept:
 * an Accept header, or NULL. */
bool nc_android_fetch(const char *url, const char *to, int max_s, const char *accept);
/* The game another app (a front end) asked for while xbased runs (#843):
 * its path into buf, true; take: it's forgotten, else it stays for the next
 * call. The window's thread's; the activity asked four times a second. */
bool nc_android_game_asked(char *buf, size_t n, bool take);
/* the APK at path (in xbasedSharedDir) handed to the system's installer */
bool nc_android_install_apk(const char *path);
/* a file shared with another app the user picks (the log) */
bool nc_android_share(const char *path, const char *title);
/* the phone's vibrator at strength 1..255 for ms, 0 stopped; false: none */
bool nc_android_rumble(int strength, int ms);
/* the character cp drawn by the system's fonts in a line px pixels high: its
 * coverage (SDL_malloc'd, w * h bytes; NULL when no font has it or it has
 * no pixels; *adv < 0: no font has it), its box from the pen and the
 * baseline, its advance */
unsigned char *nc_android_glyph(unsigned cp, int px, bool bold, int *w, int *h, int *left, int *top, float *adv);

#ifdef __cplusplus
}
#endif
#endif
#endif
