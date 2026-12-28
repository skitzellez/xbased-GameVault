/*
 * xbased — Android's app (uwp.h, XBASED_SOLE_APP): one process, the
 * activity's one window, the dashboard and every game in it. The dev
 * tools start it with a game through the data folder's next-run.txt (the
 * arguments and XBASED_ environment), which the start reads
 * (uwp_next_run) before anything else, as the Xbox's (compat/uwp/uwp_sys.c).
 */
#include "native/compat/android/android_app.h"
#include "native/compat/uwp/uwp.h"
#include "native/app/ui/config.h"

#include <SDL3/SDL.h>
#include <jni.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

const char *uwp_local_dir(void)
{
    return cfg_data_dir();
}

void uwp_app_started(void)
{
}

static void note_path(char *out, size_t n)
{
    snprintf(out, n, "%snext-run.txt", uwp_local_dir());
}

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* one value a line: "arg <value>", "env <NAME>=<value>", newlines in a value
 * as \n and backslashes doubled */
static void get_value(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '\\' && s[1]) {
            s++;
            *o++ = *s == 'n' ? '\n' : *s;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
}

/* (XBASED_DATA_DIR and XBASED_APP_DIR, tests' own: not a run's to pass on) */
static bool own_var(const char *e)
{
    return !strncmp(e, "XBASED_DATA_DIR=", 16) || !strncmp(e, "XBASED_APP_DIR=", 15);
}

int uwp_next_run(const char *argv0, char ***argv)
{
    char p[1200];
    note_path(p, sizeof(p));
    *argv = NULL;
    FILE *f = fopen(p, "rb");
    if (!f) {
        return 0;
    }
    static char line[16384];
    int64_t until = 0;
    int n = 0, cap = 8;
    char **v = (char **)malloc(sizeof(char *) * (size_t)cap);
    bool ok = fgets(line, sizeof(line), f) && !strncmp(line, "xbased-next-run 1", 17);
    if (v) {
        v[n++] = strdup(argv0 ? argv0 : "xbased");
    }
    while (ok && v && fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = 0;
        }
        if (!strncmp(line, "until ", 6)) {
            until = strtoll(line + 6, NULL, 10);
        } else if (!strncmp(line, "arg ", 4)) {
            get_value(line + 4);
            if (n + 2 > cap) {
                cap *= 2;
                char **nv = (char **)realloc(v, sizeof(char *) * (size_t)cap);
                if (!nv) {
                    break;
                }
                v = nv;
            }
            v[n++] = strdup(line + 4);
        } else if (!strncmp(line, "env ", 4)) {
            get_value(line + 4);
            char *eq = strchr(line + 4, '=');
            if (eq && !strncmp(line + 4, "XBASED_", 7) && !own_var(line + 4)) {
                *eq = 0;
                setenv(line + 4, eq + 1, 1);
            }
        }
    }
    fclose(f);
    remove(p);
    if (!ok || !v || until < now_ms()) {
        /* none, or one left long ago (a run that never restarted) */
        if (v) {
            for (int i = 0; i < n; i++) {
                free(v[i]);
            }
            free(v);
        }
        return 0;
    }
    v[n] = NULL;
    *argv = v;
    return n;
}

bool nc_android_string(const char *method, char *buf, size_t n)
{
    buf[0] = 0;
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = env ? (jobject)SDL_GetAndroidActivity() : NULL;
    if (!act) {
        return false;
    }
    jclass c = (*env)->GetObjectClass(env, act);
    jmethodID m = c ? (*env)->GetMethodID(env, c, method, "()Ljava/lang/String;") : NULL;
    jstring s = m ? (jstring)(*env)->CallObjectMethod(env, act, m) : NULL;
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        s = NULL;
    }
    if (s) {
        const char *u = (*env)->GetStringUTFChars(env, s, NULL);
        if (u) {
            snprintf(buf, n, "%s", u);
            (*env)->ReleaseStringUTFChars(env, s, u);
        }
        (*env)->DeleteLocalRef(env, s);
    }
    if (c) {
        (*env)->DeleteLocalRef(env, c);
    }
    (*env)->DeleteLocalRef(env, act);
    return buf[0] != 0;
}

bool nc_android_string_arg(const char *method, const char *arg, char *buf, size_t n)
{
    buf[0] = 0;
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = env ? (jobject)SDL_GetAndroidActivity() : NULL;
    if (!act) {
        return false;
    }
    jclass c = (*env)->GetObjectClass(env, act);
    jmethodID m = c ? (*env)->GetMethodID(env, c, method, "(Ljava/lang/String;)Ljava/lang/String;") : NULL;
    if (!m && (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);    /* (no such method: no JNI call may follow its error) */
    }
    jstring ja = m ? (*env)->NewStringUTF(env, arg) : NULL;
    jstring s = m && ja ? (jstring)(*env)->CallObjectMethod(env, act, m, ja) : NULL;
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        s = NULL;
    }
    if (s) {
        const char *u = (*env)->GetStringUTFChars(env, s, NULL);
        if (u) {
            snprintf(buf, n, "%s", u);
            (*env)->ReleaseStringUTFChars(env, s, u);
        }
        (*env)->DeleteLocalRef(env, s);
    }
    if (ja) {
        (*env)->DeleteLocalRef(env, ja);
    }
    if (c) {
        (*env)->DeleteLocalRef(env, c);
    }
    (*env)->DeleteLocalRef(env, act);
    return buf[0] != 0;
}

/* the activity's void method name(), on its own thread's JNI */
static bool activity_call(const char *name)
{
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = env ? (jobject)SDL_GetAndroidActivity() : NULL;
    if (!act) {
        return false;
    }
    jclass c = (*env)->GetObjectClass(env, act);
    jmethodID m = c ? (*env)->GetMethodID(env, c, name, "()V") : NULL;
    bool ok = false;
    if (m) {
        (*env)->CallVoidMethod(env, act, m);
        ok = !(*env)->ExceptionCheck(env);
    }
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
    }
    if (c) {
        (*env)->DeleteLocalRef(env, c);
    }
    (*env)->DeleteLocalRef(env, act);
    return ok;
}

/* the activity's boolean method(String...) with up to three strings and an
 * int after them (sig: its JNI signature) */
static bool activity_bool(const char *name, const char *sig, const char *s0, const char *s1, const char *s2, int i0)
{
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = env ? (jobject)SDL_GetAndroidActivity() : NULL;
    if (!act) {
        return false;
    }
    jclass c = (*env)->GetObjectClass(env, act);
    jmethodID m = c ? (*env)->GetMethodID(env, c, name, sig) : NULL;
    if (!m && (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);    /* (no such method: no JNI call may follow its error) */
    }
    jstring j0 = s0 ? (*env)->NewStringUTF(env, s0) : NULL, j1 = s1 ? (*env)->NewStringUTF(env, s1) : NULL,
            j2 = s2 ? (*env)->NewStringUTF(env, s2) : NULL;
    bool ok = false;
    if (m) {
        /* (the arguments past the method's own are left unread) */
        ok = (*env)->CallBooleanMethod(env, act, m, j0, j1, j2, (jint)i0);
    }
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        ok = false;
    }
    if (j0) {
        (*env)->DeleteLocalRef(env, j0);
    }
    if (j1) {
        (*env)->DeleteLocalRef(env, j1);
    }
    if (j2) {
        (*env)->DeleteLocalRef(env, j2);
    }
    if (c) {
        (*env)->DeleteLocalRef(env, c);
    }
    (*env)->DeleteLocalRef(env, act);
    return ok;
}

bool nc_android_fetch(const char *url, const char *to, int max_s, const char *accept)
{
    return activity_bool("xbasedFetch", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;I)Z", url, to,
                         accept, max_s);
}

bool nc_android_game_asked(char *buf, size_t n, bool take)
{
    static char got[1024];
    static uint64_t next;
    if (SDL_GetTicks() >= next) {
        next = SDL_GetTicks() + 250;
        char g[1024];
        if (nc_android_string("takeGame", g, sizeof(g))) {
            snprintf(got, sizeof(got), "%s", g);
        }
    }
    snprintf(buf, n, "%s", got);
    if (take) {
        got[0] = 0;
    }
    return buf[0] != 0;
}

bool nc_android_install_apk(const char *path)
{
    return activity_bool("installApk", "(Ljava/lang/String;)Z", path, NULL, NULL, 0);
}

bool nc_android_share(const char *path, const char *title)
{
    return activity_bool("shareFile", "(Ljava/lang/String;Ljava/lang/String;)Z", path, title, NULL, 0);
}

bool nc_android_bool_arg(const char *method, const char *arg)
{
    return activity_bool(method, "(Ljava/lang/String;)Z", arg, NULL, NULL, 0);
}

bool nc_android_rumble(int strength, int ms)
{
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = env ? (jobject)SDL_GetAndroidActivity() : NULL;
    if (!act) {
        return false;
    }
    jclass c = (*env)->GetObjectClass(env, act);
    jmethodID m = c ? (*env)->GetMethodID(env, c, "rumble", "(II)Z") : NULL;
    bool ok = m && (*env)->CallBooleanMethod(env, act, m, (jint)strength, (jint)ms);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        ok = false;
    }
    if (c) {
        (*env)->DeleteLocalRef(env, c);
    }
    (*env)->DeleteLocalRef(env, act);
    return ok;
}

unsigned char *nc_android_glyph(unsigned cp, int px, bool bold, int *w, int *h, int *left, int *top, float *adv)
{
    *w = *h = *left = *top = 0;
    *adv = -1;
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    jobject act = env ? (jobject)SDL_GetAndroidActivity() : NULL;
    if (!act) {
        return NULL;
    }
    jclass c = (*env)->GetObjectClass(env, act);
    jmethodID m = c ? (*env)->GetMethodID(env, c, "glyph", "(IIZ)[I") : NULL;
    if (!m && (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
    }
    jintArray r = m ? (jintArray)(*env)->CallObjectMethod(env, act, m, (jint)cp, (jint)px, (jboolean)bold) : NULL;
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        r = NULL;
    }
    unsigned char *out = NULL;
    const jsize n = r ? (*env)->GetArrayLength(env, r) : 0;
    jint *v = n >= 5 ? (*env)->GetIntArrayElements(env, r, NULL) : NULL;
    if (v && v[0] >= 0 && v[1] >= 0 && (jsize)(5 + (int64_t)v[0] * v[1]) == n) {
        *adv = (float)v[4] / 64.0f;
        *left = v[2];
        *top = v[3];
        if (v[0] > 0 && v[1] > 0 && (out = SDL_malloc((size_t)v[0] * v[1]))) {
            *w = v[0];
            *h = v[1];
            for (jsize i = 0; i < n - 5; i++) {
                out[i] = (unsigned char)v[5 + i];
            }
        }
    }
    if (v) {
        (*env)->ReleaseIntArrayElements(env, r, v, JNI_ABORT);
    }
    if (r) {
        (*env)->DeleteLocalRef(env, r);
    }
    if (c) {
        (*env)->DeleteLocalRef(env, c);
    }
    (*env)->DeleteLocalRef(env, act);
    return out;
}

void uwp_exit(void)
{
    fflush(NULL);
    activity_call("exitApp");
}

bool uwp_restart(void)
{
    fflush(NULL);
    return activity_call("restartApp");
}
