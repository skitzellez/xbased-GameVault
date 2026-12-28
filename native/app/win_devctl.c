/*
 * xbased (xbased for PC) — the dev tools' control of a run (win_devctl.h).
 * Dev builds only (XBASED_DEVCTL). On Windows and the Xbox over Winsock, on
 * Linux and Android over POSIX's sockets and threads (a phone's dev build,
 * reached through the dev app's host: android/app/src/dev).
 */
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE                     /* (cpu_set_t: the host threads' cores) */
#endif
#ifdef XBASED_DEVCTL
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <sys/socket.h>
#include "native/app/desk.h"
#include "nc_winapi.h"                  /* (compat/linux: Sleep, GetTickCount64, LONG) */
#endif

#include "native/app/win_devctl.h"
#include "native/app/win_auto.h"
#include "native/core/irq.h"
#include "native/core/mods.h"
#include "native/core/nc.h"
#include "native/core/vm.h"
#include "native/cpu/cpu.h"
#include "native/dev/dev.h"
#include "native/kernel/kernel.h"
#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/vk/back.h"
#include "hw/xbox/hle/vk/devcap.h"
#include "hw/xbox/hle/vk/swapchain.h"

#include <Zydis/Zydis.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>
#include "native/core/props.h"

void nc_audio_set_paused(bool on);
void nc_present_stats(float *fps, float *avg_ms, float *last_ms);

#ifdef _WIN32
#define SEND_FLAGS 0
#else
/* the Windows calls this file makes, over POSIX's */
typedef pthread_mutex_t CRITICAL_SECTION;
typedef pthread_cond_t CONDITION_VARIABLE;
typedef int SOCKET;
#define INVALID_SOCKET (-1)
#define closesocket close
#define WSAGetLastError() errno
#define GetCurrentProcessId() ((unsigned long)getpid())
#define EnterCriticalSection pthread_mutex_lock
#define LeaveCriticalSection pthread_mutex_unlock
#define WakeAllConditionVariable pthread_cond_broadcast
#define CloseHandle(h) ((void)(h))
#define SEND_FLAGS MSG_NOSIGNAL         /* (a client gone: an error, not SIGPIPE) */

static void InitializeCriticalSection(CRITICAL_SECTION *m)
{
    pthread_mutex_init(m, NULL);
}

static void InitializeConditionVariable(CONDITION_VARIABLE *c)
{
    pthread_cond_init(c, NULL);
}

/* false when ms passed first */
static bool SleepConditionVariableCS(CONDITION_VARIABLE *c, CRITICAL_SECTION *m, unsigned ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    return pthread_cond_timedwait(c, m, &ts) == 0;
}

static LONG InterlockedExchange(volatile LONG *p, LONG v)
{
    return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST);
}

/* the value before: x stored when it was c */
static LONG InterlockedCompareExchange(volatile LONG *p, LONG x, LONG c)
{
    __atomic_compare_exchange_n(p, &c, x, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return c;
}

typedef struct DcStart {
    DWORD (*fn)(void *);
    void *arg;
} DcStart;

static void *dc_start(void *p)
{
    const DcStart s = *(DcStart *)p;
    free(p);
    s.fn(s.arg);
    return NULL;
}

/* a detached thread running fn(arg) */
static HANDLE CreateThread(void *sa, size_t stack, DWORD (*fn)(void *), void *arg, DWORD flags, DWORD *id)
{
    (void)sa, (void)stack, (void)flags, (void)id;
    DcStart *s = malloc(sizeof(*s));
    pthread_t t;
    if (!s) {
        return NULL;
    }
    s->fn = fn;
    s->arg = arg;
    if (pthread_create(&t, NULL, dc_start, s)) {
        free(s);
        return NULL;
    }
    pthread_detach(t);
    return (HANDLE)(uintptr_t)t;
}
#endif

#define REPLY_MAX (300u << 10)
#define WATCH_MAX 16
#define WATCH_EVENTS 256
#define FREEZE_MAX 16
#define WRITE_MAX 4096

static struct {
    NcCore *core;
    char data_dir[MAX_PATH];
    char token[128];
    int port;
    bool lan;                           /* listening on the network (the Xbox's), not 127.0.0.1 */
    uint64_t t0;                        /* GetTickCount64 at init */
    /* the window thread's command: posted, done */
    CRITICAL_SECTION mu;
    CONDITION_VARIABLE cv;
    char wcmd[1024];
    int wstate;                         /* 0 none, 1 posted, 2 done */
    char wreply[2048];
    /* the loop's pause, and a step */
    bool paused;
    uint64_t step_to;                   /* the swap the step ends at, 0 none */
    /* memory: a write for the CPU's thread, the frozen values */
    uint32_t w_va, w_len;
    uint8_t w_buf[WRITE_MAX];
    volatile LONG w_state;              /* 0 none, 1 posted, 2 done (ok), 3 failed */
    struct {
        uint32_t va, len;
        uint8_t v[16];
    } fz[FREEZE_MAX];
    unsigned nfz;
    /* watches: sampled by their own thread */
    struct {
        uint32_t va, len;
        uint8_t last[16];
        bool have;
        struct {
            uint64_t ms, vblank, swap;
            uint32_t thread;
            uint8_t old[16], now[16];
        } ev[WATCH_EVENTS];
        unsigned nev, lost;
    } wt[WATCH_MAX];
    unsigned nwt;
    CRITICAL_SECTION wmu;
    /* clients: each on a thread of its own, their commands one at a time */
    CRITICAL_SECTION cmu;
    /* a game's run up (its memory, threads): between runs no command reads them */
    volatile bool live;
    bool last;                          /* the loop's pause at the last tick */
} g_dc;

/* ---- the reply ---------------------------------------------------------------- */

typedef struct Out {
    char *p;
    size_t n, cap;
} Out;

static void out(Out *o, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const int k = vsnprintf(o->p + o->n, o->cap > o->n ? o->cap - o->n : 0, fmt, ap);
    va_end(ap);
    if (k > 0) {
        o->n = o->n + (size_t)k < o->cap ? o->n + (size_t)k : o->cap - 1;
    }
}

/* a JSON string's text (quotes added) */
static void out_str(Out *o, const char *s)
{
    out(o, "\"");
    for (; *s && o->n + 8 < o->cap; s++) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            out(o, "\\%c", c);
        } else if (c < 0x20) {
            out(o, "\\u%04x", c);
        } else {
            o->p[o->n++] = (char)c;
            o->p[o->n] = 0;
        }
    }
    out(o, "\"");
}

static void out_hex(Out *o, const uint8_t *b, unsigned n)
{
    out(o, "\"");
    for (unsigned i = 0; i < n && o->n + 4 < o->cap; i++) {
        out(o, "%02x", b[i]);
    }
    out(o, "\"");
}

static unsigned parse_hex(const char *s, uint8_t *b, unsigned max)
{
    unsigned n = 0;
    while (s[0] && s[1] && n < max) {
        unsigned v;
        if (sscanf(s, "%2x", &v) != 1) {
            break;
        }
        b[n++] = (uint8_t)v;
        s += 2;
    }
    return n;
}

/* ---- guest memory --------------------------------------------------------------- */

/* n bytes from guest VA va (phys: a physical address) into b; false where unmapped */
static bool mem_get(uint32_t va, uint8_t *b, unsigned n, bool phys)
{
    const NcVm *vm = &g_dc.core->vm;
    for (unsigned i = 0; i < n; i++) {
        const uint32_t pa = phys ? va + i : nc_vm_phys(vm, va + i);
        if (pa == UINT32_MAX || pa >= vm->phys_end) {
            return false;
        }
        b[i] = vm->phys[pa];
    }
    return true;
}

/* (the guest CPU's thread, each vblank: mods.c) the posted write, the frozen values */
static void on_vblank(void)
{
    if (InterlockedCompareExchange(&g_dc.w_state, 1, 1) == 1) {
        const bool ok = nc_mods_write(g_dc.w_va, g_dc.w_buf, g_dc.w_len);
        InterlockedExchange(&g_dc.w_state, ok ? 2 : 3);
    }
    for (unsigned i = 0; i < g_dc.nfz; i++) {
        nc_mods_write(g_dc.fz[i].va, g_dc.fz[i].v, g_dc.fz[i].len);
    }
}

static bool mem_put(uint32_t va, const uint8_t *b, unsigned n)
{
    if (nc_paused()) {                  /* the CPU waits: no vblank comes, nothing races */
        return nc_mods_write(va, b, n);
    }
    memcpy(g_dc.w_buf, b, n);
    g_dc.w_va = va;
    g_dc.w_len = n;
    InterlockedExchange(&g_dc.w_state, 1);
    for (int i = 0; i < 200 && InterlockedCompareExchange(&g_dc.w_state, 1, 1) == 1; i++) {
        Sleep(5);
    }
    const LONG st = InterlockedExchange(&g_dc.w_state, 0);
    return st == 2;
}

static uint32_t va_of(uint32_t pa)
{
    const NcVm *vm = &g_dc.core->vm;
    const uint32_t v = vm->rmap[pa / NC_PAGE];
    return v ? (v & ~(NC_PAGE - 1)) | (pa & (NC_PAGE - 1)) : NC_CONTIG_WINDOW | pa;
}

static DWORD WINAPI watch_main(void *arg)
{
    (void)arg;
    for (;;) {
        Sleep(1);
        EnterCriticalSection(&g_dc.wmu);
        for (unsigned i = 0; g_dc.live && i < g_dc.nwt; i++) {
            uint8_t now[16];
            if (!mem_get(g_dc.wt[i].va, now, g_dc.wt[i].len, false)) {
                continue;
            }
            if (g_dc.wt[i].have && memcmp(now, g_dc.wt[i].last, g_dc.wt[i].len)) {
                if (g_dc.wt[i].nev < WATCH_EVENTS) {
                    __typeof__(g_dc.wt[0].ev[0]) *e = &g_dc.wt[i].ev[g_dc.wt[i].nev++];
                    e->ms = GetTickCount64() - g_dc.t0;
                    e->vblank = nc_dev_nv2a_vblanks();
                    e->swap = hle_back_swap_count();
                    const NcThread *t = g_dc.core->kernel.current;
                    e->thread = t ? t->id : 0;
                    memcpy(e->old, g_dc.wt[i].last, g_dc.wt[i].len);
                    memcpy(e->now, now, g_dc.wt[i].len);
                } else {
                    g_dc.wt[i].lost++;
                }
            }
            memcpy(g_dc.wt[i].last, now, g_dc.wt[i].len);
            g_dc.wt[i].have = true;
        }
        LeaveCriticalSection(&g_dc.wmu);
    }
    return 0;
}

/* ---- the guest's threads ------------------------------------------------------------ */

static const char *const k_tstate[] = { "free", "ready", "running", "waiting", "suspended", "terminated" };
static const char *const k_greg[8] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };

static void cmd_threads(Out *o)
{
    NcKernel *k = &g_dc.core->kernel;
    NcFrame *f = g_nc_paused_frame;
    out(o, "{\"ok\":true,\"paused_frame\":%s,\"current\":%u,\"threads\":[", f ? "true" : "false",
        k->current ? k->current->id : 0);
    bool first = true;
    for (unsigned i = 0; i < k->threads_hi && i < NC_MAX_THREADS; i++) {
        const NcThread *t = &k->threads[i];
        if (t->state == NC_T_FREE) {
            continue;
        }
        uint32_t r[8], eip;
        const bool live = t == k->current && f;
        if (live) {
            for (int g = 0; g < 8; g++) {
                r[g] = nc_frame_gpr(f, g);
            }
            eip = nc_frame_eip(f);
        } else {
            NcCpuState st;
            nc_context_export(&t->ctx, &st);
            for (int g = 0; g < 8; g++) {
                r[g] = (uint32_t)st.gregs[g];
            }
            eip = (uint32_t)st.rip;
        }
        out(o, "%s{\"id\":%u,\"ethread\":\"%08x\",\"state\":\"%s\",\"priority\":%d,\"suspend\":%u,"
               "\"stack\":[\"%08x\",\"%08x\"],\"waits\":%u,\"regs_exact\":%s,\"eip\":\"%08x\"",
            first ? "" : ",", t->id, t->ethread, t->state < 6 ? k_tstate[t->state] : "?", t->priority, t->suspend,
            t->stack_limit, t->stack_base, t->state == NC_T_WAITING ? t->wait.count : 0,
            live || t != k->current ? "true" : "false", eip);
        for (int g = 0; g < 8; g++) {
            out(o, ",\"%s\":\"%08x\"", k_greg[g], r[g]);
        }
        /* its APCs: queued, one running (and how deep), the wait alertable */
        out(o, ",\"apcs\":%u,\"in_apc\":%s,\"apc_nest\":%u,\"alertable\":%s", t->napcs,
            t->apc.in_apc ? "true" : "false", t->apc_nest,
            t->state == NC_T_WAITING && t->wait.alertable ? "true" : "false");
        /* the EBP chain: return addresses */
        out(o, ",\"frames\":[");
        uint32_t bp = r[5];
        for (int d = 0; d < 12 && bp; d++) {
            uint32_t w[2];
            if (!mem_get(bp, (uint8_t *)w, 8, false) || w[0] <= bp) {
                break;
            }
            out(o, "%s\"%08x\"", d ? "," : "", w[1]);
            bp = w[0];
        }
        out(o, "]}");
        first = false;
    }
    out(o, "]}");
}

static void cmd_disasm(Out *o, uint32_t va, unsigned count)
{
    uint8_t b[16 * 64];
    count = count > 64 ? 64 : count ? count : 16;
    unsigned have = 0;
    while (have < sizeof(b) && mem_get(va + have, b + have, 1, false)) {
        have++;
    }
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    ZydisFormatter fmt;
    ZydisFormatterInit(&fmt, ZYDIS_FORMATTER_STYLE_INTEL);
    out(o, "{\"ok\":true,\"insns\":[");
    unsigned at = 0;
    for (unsigned i = 0; i < count && at < have; i++) {
        ZydisDecodedInstruction in;
        ZydisDecodedOperand op[ZYDIS_MAX_OPERAND_COUNT];
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, b + at, have - at, &in, op))) {
            out(o, "%s[\"%08x\",\"%02x\",\"(bad)\"]", i ? "," : "", va + at, b[at]);
            at++;
            continue;
        }
        char text[128];
        ZydisFormatterFormatInstruction(&fmt, &in, op, in.operand_count_visible, text, sizeof(text), va + at, NULL);
        out(o, "%s[\"%08x\",", i ? "," : "", va + at);
        out_hex(o, b + at, in.length);
        out(o, ",");
        out_str(o, text);
        out(o, "]");
        at += in.length;
    }
    out(o, "]}");
}

/* ---- commands ---------------------------------------------------------------------- */

/* (the window's thread) one of its commands */
static void run_window(const char *c, char *reply, size_t cap)
{
    if (!strncmp(c, "shot ", 5)) {
        hle_present_shot(c + 5);
        snprintf(reply, cap, "{\"ok\":true}");
    } else if (!strncmp(c, "act ", 4)) {
        nc_auto_act(c + 4);
        snprintf(reply, cap, "{\"ok\":true}");
    } else if (!strncmp(c, "mouse ", 6)) {
        float dx = 0, dy = 0;
        unsigned b = 0;
        int held = -1;
        sscanf(c + 6, "%f %f %u %d", &dx, &dy, &b, &held);
        nc_win_dev_mouse(dx, dy, b, held);
        snprintf(reply, cap, "{\"ok\":true}");
    } else if (!strncmp(c, "gun ", 4)) {
        float x = 0, y = 0;
        unsigned b = 0;
        int on = 0;
        sscanf(c + 4, "%d %f %f %u", &on, &x, &y, &b);
        nc_win_dev_gun(on, x, y, b);
        snprintf(reply, cap, "{\"ok\":true}");
    } else if (!strcmp(c, "pause") || !strcmp(c, "resume")) {
        g_dc.paused = c[0] == 'p';
        g_dc.step_to = 0;
        snprintf(reply, cap, "{\"ok\":true,\"paused\":%s}", g_dc.paused ? "true" : "false");
    } else if (!strncmp(c, "step ", 5)) {
        const unsigned n = (unsigned)strtoul(c + 5, NULL, 10);
        g_dc.step_to = hle_back_swap_count() + (n ? n : 1);
        g_dc.paused = false;
        snprintf(reply, cap, "{\"ok\":true,\"until_swap\":%llu}", (unsigned long long)g_dc.step_to);
    } else {
        snprintf(reply, cap, "{\"ok\":false,\"error\":\"unknown window command\"}");
    }
}

void nc_devctl_tick(bool *paused, bool minimized)
{
    if (!g_dc.core) {
        return;
    }
    /* the loop's own pause (the hotkey's) seen first */
    if (*paused != g_dc.last) {
        g_dc.paused = *paused;
    }
    EnterCriticalSection(&g_dc.mu);
    if (g_dc.wstate == 1) {
        run_window(g_dc.wcmd, g_dc.wreply, sizeof(g_dc.wreply));
        g_dc.wstate = 2;
        WakeAllConditionVariable(&g_dc.cv);
    }
    LeaveCriticalSection(&g_dc.mu);
    if (g_dc.step_to && hle_back_swap_count() >= g_dc.step_to) {
        g_dc.step_to = 0;
        g_dc.paused = true;
    }
    if (g_dc.paused != *paused) {
        *paused = g_dc.paused;
        nc_kernel_set_paused(&g_dc.core->kernel, *paused || minimized);
        nc_audio_set_paused(*paused || minimized);
        nc_log("xbased-dev", "%s (dev control)", *paused ? "paused" : "resumed");
    }
    g_dc.last = *paused;
}

/* a controller's button pressed in the menus ("act A" with no game running) */
static bool menu_button(const char *name)
{
    static const struct {
        const char *name;
        SDL_GamepadButton b;
    } k_btn[] = {
        {"A", SDL_GAMEPAD_BUTTON_SOUTH},      {"B", SDL_GAMEPAD_BUTTON_EAST},
        {"X", SDL_GAMEPAD_BUTTON_WEST},       {"Y", SDL_GAMEPAD_BUTTON_NORTH},
        {"UP", SDL_GAMEPAD_BUTTON_DPAD_UP},   {"DOWN", SDL_GAMEPAD_BUTTON_DPAD_DOWN},
        {"LEFT", SDL_GAMEPAD_BUTTON_DPAD_LEFT}, {"RIGHT", SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
        {"LB", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER}, {"RB", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
        {"START", SDL_GAMEPAD_BUTTON_START},  {"BACK", SDL_GAMEPAD_BUTTON_BACK},
    };
    for (size_t i = 0; i < sizeof(k_btn) / sizeof(k_btn[0]); i++) {
        if (!SDL_strcasecmp(name, k_btn[i].name)) {
            for (int up = 0; up < 2; up++) {
                SDL_Event e = {0};
                e.type = up ? SDL_EVENT_GAMEPAD_BUTTON_UP : SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                e.gbutton.button = (Uint8)k_btn[i].b;
                e.gbutton.down = !up;
                SDL_PushEvent(&e);
            }
            return true;
        }
    }
    /* "type <text>", "key <SDL's name>": a keyboard's (a text field's) */
    static char typed[256];
    const bool type = !strncmp(name, "type ", 5), key = !strncmp(name, "key ", 4);
    if (type) {
        snprintf(typed, sizeof(typed), "%s", name + 5);
        SDL_Event e = {0};
        e.type = SDL_EVENT_TEXT_INPUT;
        e.text.text = typed;
        SDL_PushEvent(&e);
    }
    for (int up = 0; key && up < 2; up++) {
        SDL_Event e = {0};
        e.type = up ? SDL_EVENT_KEY_UP : SDL_EVENT_KEY_DOWN;
        e.key.key = SDL_GetKeyFromName(name + 4);
        e.key.scancode = SDL_GetScancodeFromKey(e.key.key, NULL);
        e.key.down = !up;
        SDL_PushEvent(&e);
    }
    return type || key;
}

void nc_devctl_idle(void)
{
    if (!g_dc.core) {
        return;
    }
    EnterCriticalSection(&g_dc.mu);
    if (g_dc.wstate == 1) {
        const char *c = g_dc.wcmd;
        if (!strncmp(c, "shot ", 5) || !strcmp(c, "act quit")) {
            run_window(c, g_dc.wreply, sizeof(g_dc.wreply));
        } else if (!strncmp(c, "act ", 4) && menu_button(c + 4)) {
            snprintf(g_dc.wreply, sizeof(g_dc.wreply), "{\"ok\":true}");
        } else {
            snprintf(g_dc.wreply, sizeof(g_dc.wreply), "{\"ok\":false,\"error\":\"no game running\"}");
        }
        g_dc.wstate = 2;
        WakeAllConditionVariable(&g_dc.cv);
    }
    LeaveCriticalSection(&g_dc.mu);
}

/* the commands that read the game's run (its memory, threads, code) */
static bool reads_run(const char *c)
{
    return !strncmp(c, "mem ", 4) || !strncmp(c, "watch", 5) || !strncmp(c, "freeze ", 7) ||
           !strcmp(c, "threads") || !strncmp(c, "disasm ", 7);
}

void nc_devctl_run(bool live)
{
    if (!g_dc.core) {
        return;
    }
    if (live) {
        g_dc.live = true;
        return;
    }
    /* (a command in flight finishes first; its window part waits 5 s at most) */
    EnterCriticalSection(&g_dc.cmu);
    EnterCriticalSection(&g_dc.wmu);
    g_dc.live = false;
    g_dc.nwt = 0;
    g_dc.nfz = 0;
    InterlockedExchange(&g_dc.w_state, 0);
    g_dc.paused = false;
    g_dc.step_to = 0;
    g_dc.last = false;
    LeaveCriticalSection(&g_dc.wmu);
    LeaveCriticalSection(&g_dc.cmu);
}

/* (the server's thread) a window command, waited for */
static void post_window(const char *c, Out *o)
{
    EnterCriticalSection(&g_dc.mu);
    snprintf(g_dc.wcmd, sizeof(g_dc.wcmd), "%s", c);
    g_dc.wstate = 1;
    bool done = true;
    while (g_dc.wstate != 2) {
        if (!SleepConditionVariableCS(&g_dc.cv, &g_dc.mu, 5000)) {
            done = false;
            break;
        }
    }
    if (done) {
        out(o, "%s", g_dc.wreply);
    } else {
        out(o, "{\"ok\":false,\"error\":\"the window's loop did not take it (a menu open?)\"}");
    }
    g_dc.wstate = 0;
    LeaveCriticalSection(&g_dc.mu);
}

static void cmd_status(Out *o)
{
    float fps = 0, avg = 0, lastf = 0;
    nc_present_stats(&fps, &avg, &lastf);
    const HleXbeInfo *x = &g_hle.title.xbe;
    char stats[2048];
    hle_devcap_stats(stats, sizeof(stats));
    out(o, "{\"ok\":true,\"pid\":%lu,\"title_id\":\"%08x\",\"paused\":%s,\"stepping\":%s,\"uptime_ms\":%llu,"
           "\"swaps\":%llu,\"vblanks\":%llu,\"fps\":%.2f,\"frame_ms\":%.2f,\"last_ms\":%.2f,\"data_dir\":",
        GetCurrentProcessId(), x->title_id, g_dc.paused ? "true" : "false", g_dc.step_to ? "true" : "false",
        (unsigned long long)(GetTickCount64() - g_dc.t0), (unsigned long long)hle_back_swap_count(),
        (unsigned long long)nc_dev_nv2a_vblanks(), fps, avg, lastf);
    out_str(o, g_dc.data_dir);
    out(o, ",\"draw\":{%s}}", stats);
}

static void cmd_mem(Out *o, char *a)
{
    char sub[16] = "";
    unsigned long va = 0, len = 0;
    int pos = 0;
    sscanf(a, "%15s %lx%n", sub, &va, &pos);
    if (!strcmp(sub, "read") || !strcmp(sub, "pread")) {
        len = strtoul(a + pos, NULL, 0);
        len = len > 65536 ? 65536 : len ? len : 16;
        uint8_t *b = malloc(len);
        if (!b || !mem_get((uint32_t)va, b, (unsigned)len, sub[0] == 'p')) {
            out(o, "{\"ok\":false,\"error\":\"not mapped\"}");
        } else {
            out(o, "{\"ok\":true,\"va\":\"%08lx\",\"len\":%lu,\"hex\":", va, len);
            out_hex(o, b, (unsigned)len);
            out(o, "}");
        }
        free(b);
    } else if (!strcmp(sub, "write")) {
        uint8_t b[WRITE_MAX];
        while (a[pos] == ' ') {
            pos++;
        }
        const unsigned n = parse_hex(a + pos, b, sizeof(b));
        if (!n) {
            out(o, "{\"ok\":false,\"error\":\"no bytes\"}");
        } else {
            const bool ok = mem_put((uint32_t)va, b, n);
            out(o, "{\"ok\":%s,\"written\":%u%s}", ok ? "true" : "false", ok ? n : 0,
                ok ? "" : ",\"error\":\"not mapped, or no vblank came\"");
        }
    } else if (!strcmp(sub, "find")) {
        /* (the pattern is the first word after "find": va took it as hex) */
        char pat[512];
        unsigned long max = 64;
        sscanf(a, "%15s %511s %lu", sub, pat, &max);
        uint8_t b[256];
        const unsigned n = parse_hex(pat, b, sizeof(b));
        const NcVm *vm = &g_dc.core->vm;
        out(o, "{\"ok\":true,\"hits\":[");
        unsigned hits = 0;
        for (uint32_t pa = 0; n && pa + n <= vm->ram_size && hits < max; pa++) {
            if (vm->phys[pa] == b[0] && !memcmp(vm->phys + pa, b, n)) {
                out(o, "%s[\"%08x\",\"%08x\"]", hits ? "," : "", va_of(pa), pa);
                hits++;
            }
        }
        out(o, "],\"count\":%u}", hits);
    } else {
        out(o, "{\"ok\":false,\"error\":\"mem read|pread|write|find\"}");
    }
}

static void cmd_watch(Out *o, const char *a)
{
    EnterCriticalSection(&g_dc.wmu);
    unsigned long va = 0, len = 4;
    if (!strncmp(a, "add ", 4) && sscanf(a + 4, "%lx %lu", &va, &len) >= 1 && g_dc.nwt < WATCH_MAX) {
        memset(&g_dc.wt[g_dc.nwt], 0, sizeof(g_dc.wt[0]));
        g_dc.wt[g_dc.nwt].va = (uint32_t)va;
        g_dc.wt[g_dc.nwt].len = len > 16 ? 16 : len ? (uint32_t)len : 4;
        g_dc.nwt++;
        out(o, "{\"ok\":true,\"watches\":%u}", g_dc.nwt);
    } else if (!strcmp(a, "clear")) {
        g_dc.nwt = 0;
        out(o, "{\"ok\":true}");
    } else {
        out(o, "{\"ok\":true,\"watches\":[");
        for (unsigned i = 0; i < g_dc.nwt; i++) {
            out(o, "%s{\"va\":\"%08x\",\"len\":%u,\"now\":", i ? "," : "", g_dc.wt[i].va, g_dc.wt[i].len);
            out_hex(o, g_dc.wt[i].last, g_dc.wt[i].len);
            out(o, ",\"lost\":%u,\"changes\":[", g_dc.wt[i].lost);
            for (unsigned e = 0; e < g_dc.wt[i].nev; e++) {
                out(o, "%s{\"ms\":%llu,\"vblank\":%llu,\"swap\":%llu,\"thread\":%u,\"old\":", e ? "," : "",
                    (unsigned long long)g_dc.wt[i].ev[e].ms, (unsigned long long)g_dc.wt[i].ev[e].vblank,
                    (unsigned long long)g_dc.wt[i].ev[e].swap, g_dc.wt[i].ev[e].thread);
                out_hex(o, g_dc.wt[i].ev[e].old, g_dc.wt[i].len);
                out(o, ",\"new\":");
                out_hex(o, g_dc.wt[i].ev[e].now, g_dc.wt[i].len);
                out(o, "}");
            }
            out(o, "]}");
            g_dc.wt[i].nev = 0;         /* (read: from now on) */
            g_dc.wt[i].lost = 0;
        }
        out(o, "]}");
    }
    LeaveCriticalSection(&g_dc.wmu);
}

#ifndef _WIN32
/* a cpu_set_t as a list (0-3,7) */
static void cpus_text(const cpu_set_t *set, char *t, size_t n)
{
    t[0] = 0;
    for (int c = 0; c < CPU_SETSIZE && c < 256; c++) {
        if (!CPU_ISSET(c, set)) {
            continue;
        }
        int e = c;
        while (e + 1 < CPU_SETSIZE && CPU_ISSET(e + 1, set)) {
            e++;
        }
        const size_t at = strlen(t);
        snprintf(t + at, n - at, e > c ? "%s%d-%d" : "%s%d", at ? "," : "", c, e);
        c = e;
    }
}

/* The host's threads of this process (Linux, Android): each one's name, state,
 * CPU time (clock ticks), the core it last ran on and the cores it may run on. */
static void cmd_hostthreads(Out *o)
{
    out(o, "{\"ok\":true,\"tick_hz\":%ld,\"cores\":%ld,\"threads\":[", sysconf(_SC_CLK_TCK),
        sysconf(_SC_NPROCESSORS_CONF));
    DIR *d = opendir("/proc/self/task");
    bool first = true;
    for (struct dirent *e; d && (e = readdir(d));) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') {
            continue;
        }
        char p[64], b[1024];
        snprintf(p, sizeof(p), "/proc/self/task/%s/stat", e->d_name);
        FILE *f = fopen(p, "r");
        if (!f) {
            continue;
        }
        const size_t n = fread(b, 1, sizeof(b) - 1, f);
        fclose(f);
        b[n] = 0;
        char *l = strchr(b, '('), *r = strrchr(b, ')');
        if (!l || !r || r[1] != ' ') {
            continue;
        }
        *r = 0;
        /* after the name: state (field 3), utime 14, stime 15, processor 39 */
        char state = '?', *save = NULL;
        unsigned long ut = 0, st = 0;
        int cpu = -1, field = 3;
        for (char *t = strtok_r(r + 2, " ", &save); t; t = strtok_r(NULL, " ", &save), field++) {
            if (field == 3) {
                state = t[0];
            } else if (field == 14) {
                ut = strtoul(t, NULL, 10);
            } else if (field == 15) {
                st = strtoul(t, NULL, 10);
            } else if (field == 39) {
                cpu = atoi(t);
                break;
            }
        }
        cpu_set_t set;
        char allowed[160] = "?";
        if (sched_getaffinity((pid_t)atoi(e->d_name), sizeof(set), &set) == 0) {
            cpus_text(&set, allowed, sizeof(allowed));
        }
        out(o, "%s{\"tid\":%s,\"name\":", first ? "" : ",", e->d_name);
        out_str(o, l + 1);
        out(o, ",\"state\":\"%c\",\"ticks\":%lu,\"cpu\":%d,\"allowed\":\"%s\"}", state, ut + st, cpu,
            allowed);
        first = false;
    }
    if (d) {
        closedir(d);
    }
    out(o, "]}");
}

/* affinity <tid> <cores: 4-6, 4,5,6, all>: a thread of this process on those cores */
static void cmd_affinity(Out *o, const char *a)
{
    char *end = NULL;
    const long tid = strtol(a, &end, 10);
    while (end && *end == ' ') {
        end++;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    if (end && !strcmp(end, "all")) {
        for (long c = 0; c < sysconf(_SC_NPROCESSORS_CONF) && c < CPU_SETSIZE; c++) {
            CPU_SET((int)c, &set);
        }
    } else {
        for (const char *q = end; q && *q;) {
            char *e2 = NULL;
            const long lo = strtol(q, &e2, 10);
            long hi = lo;
            if (e2 == q) {
                break;
            }
            if (*e2 == '-') {
                hi = strtol(e2 + 1, &e2, 10);
            }
            for (long c = lo; c <= hi && c >= 0 && c < CPU_SETSIZE; c++) {
                CPU_SET((int)c, &set);
            }
            q = *e2 == ',' ? e2 + 1 : e2;
            if (*q && *q != ',' && (*q < '0' || *q > '9')) {
                break;
            }
        }
    }
    if (tid <= 0 || !CPU_COUNT(&set)) {
        out(o, "{\"ok\":false,\"error\":\"affinity <tid> <cores>\"}");
        return;
    }
    const int r = sched_setaffinity((pid_t)tid, sizeof(set), &set);
    char t[160];
    cpus_text(&set, t, sizeof(t));
    out(o, r == 0 ? "{\"ok\":true,\"tid\":%ld,\"allowed\":\"%s\"}" :
                    "{\"ok\":false,\"tid\":%ld,\"error\":\"not set (%s)\"}", tid, t);
}
#endif

static void command(char *c, Out *o)
{
    if (!strcmp(c, "ping")) {
        out(o, "{\"ok\":true,\"pong\":true}");
    } else if (!strcmp(c, "status")) {
        cmd_status(o);
    } else if (!strcmp(c, "stats")) {
        char stats[2048];
        hle_devcap_stats(stats, sizeof(stats));
        out(o, "{\"ok\":true,%s}", stats);
    } else if (!strncmp(c, "shot ", 5) || !strncmp(c, "act ", 4) || !strcmp(c, "pause") || !strcmp(c, "resume") ||
               !strncmp(c, "step ", 5) || !strncmp(c, "mouse ", 6) || !strncmp(c, "gun ", 4)) {
        post_window(c, o);
    } else if (!strcmp(c, "quit")) {
        post_window("act quit", o);
    } else if (!strncmp(c, "mem ", 4)) {
        cmd_mem(o, c + 4);
    } else if (!strncmp(c, "watch ", 6) || !strcmp(c, "watch")) {
        cmd_watch(o, c[5] ? c + 6 : "get");
    } else if (!strncmp(c, "freeze ", 7)) {
        unsigned long va;
        int pos = 0;
        if (sscanf(c + 7, "%lx %n", &va, &pos) >= 1 && g_dc.nfz < FREEZE_MAX) {
            const unsigned n = parse_hex(c + 7 + pos, g_dc.fz[g_dc.nfz].v, 16);
            if (n) {
                g_dc.fz[g_dc.nfz].va = (uint32_t)va;
                g_dc.fz[g_dc.nfz].len = n;
                g_dc.nfz++;
            }
        }
        out(o, "{\"ok\":true,\"frozen\":%u}", g_dc.nfz);
    } else if (!strcmp(c, "unfreeze")) {
        g_dc.nfz = 0;
        out(o, "{\"ok\":true}");
    } else if (!strcmp(c, "threads")) {
        cmd_threads(o);
#ifndef _WIN32
    } else if (!strcmp(c, "hostthreads")) {
        cmd_hostthreads(o);
    } else if (!strncmp(c, "affinity ", 9)) {
        cmd_affinity(o, c + 9);
#endif
    } else if (!strncmp(c, "disasm ", 7)) {
        unsigned long va = 0, n = 16;
        sscanf(c + 7, "%lx %lu", &va, &n);
        cmd_disasm(o, (uint32_t)va, (unsigned)n);
    } else if (!strncmp(c, "prop get ", 9)) {
        char v[NC_PROP_VALUE_MAX] = "";
        nc_prop_get(c + 9, v);
        out(o, "{\"ok\":true,\"value\":");
        out_str(o, v);
        out(o, "}");
    } else if (!strncmp(c, "prop set ", 9)) {
        char name[NC_PROP_NAME_MAX] = "";
        int pos = 0;
        sscanf(c + 9, "%31s %n", name, &pos);
        nc_prop_set(name, c[9 + pos] ? c + 9 + pos : NULL);
        out(o, "{\"ok\":true}");
    } else if (!strncmp(c, "capture ", 8)) {
        char path[512] = "";
        int detail = -1;
        sscanf(c + 8, "%511s %d", path, &detail);
        hle_devcap_arm(path, detail);
        out(o, "{\"ok\":true,\"from_swap\":%llu}", (unsigned long long)hle_back_swap_count());
    } else if (!strncmp(c, "frames ", 7)) {
        uint64_t next = 0;
        out(o, "{\"ok\":true,\"rows\":[");
        o->n += hle_devcap_frames(strtoull(c + 7, NULL, 10), o->p + o->n, o->cap - o->n - 64, &next);
        out(o, "],\"next\":%llu}", (unsigned long long)next);
    } else if (!strncmp(c, "skip", 4)) {
        hle_devcap_skip(c[4] == ' ' ? c + 5 : "");
        out(o, "{\"ok\":true}");
    } else {
        out(o, "{\"ok\":false,\"error\":\"unknown command\"}");
    }
}

/* (a client's thread) its lines, each command's reply sent back */
static DWORD WINAPI client_main(void *arg)
{
    const SOCKET s = (SOCKET)(uintptr_t)arg;
    char *reply = malloc(REPLY_MAX);
    if (!reply) {
        closesocket(s);
        return 0;
    }
    bool authed = !g_dc.token[0];
    char line[8192];
    size_t have = 0;
    for (;;) {
        const int r = recv(s, line + have, (int)(sizeof(line) - 1 - have), 0);
        if (r <= 0) {
            break;
        }
        have += (size_t)r;
        line[have] = 0;
        char *nl;
        while ((nl = strchr(line, '\n')) != NULL) {
            *nl = 0;
            if (nl > line && nl[-1] == '\r') {
                nl[-1] = 0;
            }
            Out o = { reply, 0, REPLY_MAX };
            reply[0] = 0;
            if (!authed) {
                authed = !strncmp(line, "auth ", 5) && !strcmp(line + 5, g_dc.token);
                out(&o, authed ? "{\"ok\":true}" : "{\"ok\":false,\"error\":\"auth\"}");
            } else {
                EnterCriticalSection(&g_dc.cmu);
                if (!g_dc.live && reads_run(line)) {
                    out(&o, "{\"ok\":false,\"error\":\"no game running\"}");
                } else {
                    command(line, &o);
                }
                LeaveCriticalSection(&g_dc.cmu);
            }
            out(&o, "\n");
            for (size_t sent = 0; sent < o.n;) {
                const int w = send(s, reply + sent, (int)(o.n - sent), SEND_FLAGS);
                if (w <= 0) {
                    break;
                }
                sent += (size_t)w;
            }
            const size_t used = (size_t)(nl + 1 - line);
            memmove(line, nl + 1, have - used + 1);
            have -= used;
        }
        if (have >= sizeof(line) - 1) {
            have = 0;               /* (a line too long: dropped) */
        }
    }
    closesocket(s);
    free(reply);
    return 0;
}

static DWORD WINAPI server_main(void *arg)
{
    (void)arg;
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)g_dc.port);
    if (g_dc.lan && !g_dc.token[0]) {
        nc_log("xbased-dev", "dev control: not on the network without XBASED_DEVCTL_TOKEN, 127.0.0.1 only");
        g_dc.lan = false;
    }
    sa.sin_addr.s_addr = htonl(g_dc.lan ? INADDR_ANY : INADDR_LOOPBACK);
    /* (an xbased the dev tools just closed may hold the port a moment longer:
     * taken once it lets go) */
    SOCKET ls = INVALID_SOCKET;
    for (int tries = 0; tries < 120; tries++) {
        ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#ifndef _WIN32
        /* (the xbased before's connections in TIME_WAIT hold no claim on it) */
        const int one = 1;
        if (ls != INVALID_SOCKET) {
            setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        }
#endif
        if (ls != INVALID_SOCKET && !bind(ls, (struct sockaddr *)&sa, sizeof(sa)) && !listen(ls, 2)) {
            break;
        }
        if (ls != INVALID_SOCKET) {
            closesocket(ls);
            ls = INVALID_SOCKET;
        }
        Sleep(250);
    }
    if (ls == INVALID_SOCKET) {
        nc_log("xbased-dev", "dev control: port %d not taken (%d)", g_dc.port, WSAGetLastError());
        return 0;
    }
    nc_log("xbased-dev", "dev control on %s:%d%s", g_dc.lan ? "every address" : "127.0.0.1", g_dc.port,
           g_dc.token[0] ? " (token)" : "");
    for (;;) {
        SOCKET s = accept(ls, NULL, NULL);
        if (s != INVALID_SOCKET) {
            CloseHandle(CreateThread(NULL, 0, client_main, (LPVOID)(uintptr_t)s, 0, NULL));
        }
    }
    return 0;
}

void nc_devctl_init(const char *data_dir, NcCore *core)
{
    g_dc.core = core;
    g_dc.t0 = GetTickCount64();
    snprintf(g_dc.data_dir, sizeof(g_dc.data_dir), "%s", data_dir);
    const char *p = getenv("XBASED_DEVCTL_PORT"), *t = getenv("XBASED_DEVCTL_TOKEN");
    const char *b = getenv("XBASED_DEVCTL_BIND");
    g_dc.port = p && *p ? atoi(p) : 47860;
    snprintf(g_dc.token, sizeof(g_dc.token), "%s", t ? t : "");
    /* "lan" (any address): the tools on another machine, as on the Xbox, where
     * the control is reached from the PC; the default there */
#ifdef XBASED_UWP
    g_dc.lan = !b || !*b || !strcmp(b, "lan");
#else
    g_dc.lan = b && !strcmp(b, "lan");
#endif
    InitializeCriticalSection(&g_dc.mu);
    InitializeCriticalSection(&g_dc.wmu);
    InitializeCriticalSection(&g_dc.cmu);
    InitializeConditionVariable(&g_dc.cv);
    nc_mods_vblank_hook = on_vblank;
    CreateThread(NULL, 0, server_main, NULL, 0, NULL);
    CreateThread(NULL, 0, watch_main, NULL, 0, NULL);
}
#endif
