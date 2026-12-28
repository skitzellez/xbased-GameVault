/*
 * xbased native core, app front end — the frame-rate counter's levels
 * (#690, #699): 1 the number alone; 2 the frame times too; 3 their graph,
 * the stutters in it as they come; 4 everything (the 1% and 0.1% lows, the
 * CPU's and the GPU's use, the PC's and the emulated Xbox's, the memory's,
 * and what it all runs on).
 *
 * The number is the presenter's, seven segments in a corner of the picture
 * (hle_present_set_osd); the rest a panel under it, over the game with the
 * interface's overlay (win_main.c overlay_tick). Measured on the window's
 * thread from the frames its presenter takes (present.c count_frames), as
 * the number always was, and shown every half second.
 */
#include "native/app/app.h"
#include "native/app/ui/i18n.h"
#include "native/app/ui/ui.h"
#include "hw/xbox/hle/hitch.h"
#include "hw/xbox/hle/vk/back.h"

#include <SDL3/SDL.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <sys/utsname.h>
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif
#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif

#define FT_N 8192               /* the frame times kept (the lows' 30 seconds at up to 270 fps) */
#define GRAPH_N 150             /* frames in the graph */
#define LOWS_MS 30000.0f        /* the lows: over the last 30 seconds */

static int g_level;

/* the frames: each one's time (ms), newest at g_ft[(g_head - 1) % FT_N] */
static float g_ft[FT_N];
static uint32_t g_head, g_count;
static uint64_t g_seen, g_last_ns;

/* the half second shown, from the first frame of it to its last */
static uint64_t g_win_ns;
static uint32_t g_win_n;
static float g_win_min, g_win_max;
static float g_fps, g_ms, g_ms_min, g_ms_max, g_low1, g_low01;

/* the full level's, once a second */
static struct {
    uint64_t at, proc, vcpu, render, decode, gpu;
    bool have;
    float cpu, xcpu, gpu_pct, xgpu;    /* percents, < 0: not to be had */
    double ram_gb, ram_total_gb;
    char os[96], cpu_name[64];
} S;
#ifdef _WIN32
static uintptr_t g_vcpu_clk;
#else
static clockid_t g_vcpu_clk;
static bool g_vcpu_clk_ok;
#endif

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void reset(void)
{
    g_head = g_count = 0;
    g_last_ns = g_win_ns = 0;
    g_win_n = 0;
    g_fps = g_ms = g_ms_min = g_ms_max = g_low1 = g_low01 = 0.0f;
    S.have = false;
    S.at = 0;
}

void nc_osd_set_level(int level)
{
    level = level < 0 ? 0 : level > 4 ? 4 : level;
    if (level != g_level) {
        if (!g_level) {
            reset();
        }
        g_level = level;
        hle_back_gpu_time_watch(level >= 4);
    }
}

int nc_osd_level(void)
{
    return g_level;
}

void nc_osd_set_vcpu(pthread_t t)
{
#ifdef _WIN32
    nc_thread_cpu_clock_close(g_vcpu_clk);     /* (the last run's vCPU's) */
    g_vcpu_clk = nc_thread_cpu_clock(t);
#else
    g_vcpu_clk_ok = pthread_getcpuclockid(t, &g_vcpu_clk) == 0;
#endif
}

float nc_osd_fps(void)
{
    return g_fps;
}

/* the k-th largest of v[0..n) (k from 0), v reordered: a selection with a
 * three-way split (frame times are often all one value: vsync's) */
static float kth_largest(float *v, int n, int k)
{
    int lo = 0, hi = n - 1;
    while (lo < hi) {
        const float p = v[lo + (hi - lo) / 2];
        int lt = lo, i = lo, gt = hi;   /* [lo, lt) over p, [lt, i) p, (gt, hi] under it */
        while (i <= gt) {
            if (v[i] > p) {
                const float t = v[lt];
                v[lt++] = v[i];
                v[i++] = t;
            } else if (v[i] < p) {
                const float t = v[gt];
                v[gt--] = v[i];
                v[i] = t;
            } else {
                i++;
            }
        }
        if (k < lt) {
            hi = lt - 1;
        } else if (k > gt) {
            lo = gt + 1;
        } else {
            return p;
        }
    }
    return v[k];
}

/* The 1% and 0.1% lows: the frame rate the slowest 1% (0.1%) of the last
 * 30 seconds' frames run at, from the frame time at the 99th (99.9th)
 * percentile, as the usual tools give them. */
static void lows(void)
{
    static float v[FT_N];
    uint32_t n = 0;
    float sum = 0.0f;
    while (n < g_count && sum < LOWS_MS) {
        v[n] = g_ft[(g_head - 1 - n) % FT_N];
        sum += v[n++];
    }
    if (!n) {
        g_low1 = g_low01 = 0.0f;
        return;
    }
    const float p99 = kth_largest(v, (int)n, (int)(n / 100));
    const float p999 = kth_largest(v, (int)n, (int)(n / 1000));
    g_low1 = p99 > 0.0f ? 1000.0f / p99 : 0.0f;
    g_low01 = p999 > 0.0f ? 1000.0f / p999 : 0.0f;
}

void nc_osd_tick(uint64_t presented)
{
    /* a run's display counts its frames from 0 (hle_disp_run_end): the last
     * run's count kept here, the next game's frames weren't counted until
     * they passed it, 0 shown for minutes (one process since 1.4.0, #823) */
    if (presented < g_seen) {
        g_seen = presented;
        g_last_ns = 0;
    }
    if (!g_level) {
        g_seen = presented;
        return;
    }
    const uint64_t now = now_ns();
    if (presented > g_seen) {
        const uint64_t k = presented - g_seen;
        g_seen = presented;
        if (g_last_ns) {
            /* (a second or more without a frame, a load's or a pause's:
             * not a frame time, the measure starts again) */
            const float ms = (float)(now - g_last_ns) / 1e6f / (float)k;
            if (ms < 1000.0f) {
                for (uint64_t i = 0; i < k && i < 16; i++) {
                    g_ft[g_head++ % FT_N] = ms;
                    g_count += g_count < FT_N;
                }
                g_win_min = g_win_n ? (ms < g_win_min ? ms : g_win_min) : ms;
                g_win_max = g_win_n ? (ms > g_win_max ? ms : g_win_max) : ms;
                g_win_n += (uint32_t)k;
            } else {
                g_win_ns = now;
                g_win_n = 0;
            }
        }
        g_last_ns = now;
        if (!g_win_ns) {
            g_win_ns = now;
            g_win_n = 0;
        }
    }
    if (g_win_n && g_last_ns > g_win_ns && g_last_ns - g_win_ns >= 500000000ull) {
        const float span = (float)(g_last_ns - g_win_ns) / 1e6f;
        g_fps = (float)g_win_n * 1000.0f / span;
        g_ms = span / (float)g_win_n;
        g_ms_min = g_win_min;
        g_ms_max = g_win_max;
        if (g_level >= 4) {
            lows();
        }
        g_win_ns = g_last_ns;
        g_win_n = 0;
    } else if (g_win_ns && now - g_win_ns >= 2000000000ull) {
        g_fps = g_ms = g_ms_min = g_ms_max = 0.0f;   /* nothing shown for a while */
        g_win_ns = now;
        g_win_n = 0;
    }
}

/* ---- what it runs on, and its use ---- */

static void os_name(char *out, size_t n)
{
#if defined(XBASED_UWP)
    snprintf(out, n, "Xbox");
#elif defined(_WIN32)
    typedef LONG(WINAPI * RtlGetVersion_t)(OSVERSIONINFOW *);
    OSVERSIONINFOW ov = {.dwOSVersionInfoSize = sizeof(ov)};
    RtlGetVersion_t rgv = (RtlGetVersion_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    if (!rgv || rgv(&ov)) {
        snprintf(out, n, "Windows");
        return;
    }
    char disp[32] = "";
    DWORD sz = sizeof(disp);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "DisplayVersion",
                     RRF_RT_REG_SZ, NULL, disp, &sz) != ERROR_SUCCESS) {
        disp[0] = 0;
    }
    /* (Windows 11 still says 10 in its version: its builds from 22000) */
    const unsigned major = ov.dwMajorVersion == 10 && ov.dwBuildNumber >= 22000 ? 11 : (unsigned)ov.dwMajorVersion;
    snprintf(out, n, "Windows %u%s%s (%lu)", major, disp[0] ? " " : "", disp, (unsigned long)ov.dwBuildNumber);
#else
    /* the system's name (the host's, from a Flatpak), and its kernel's */
    char pretty[64] = "Linux";
    const char *files[] = {"/run/host/os-release", "/etc/os-release"};
    for (int i = 0; i < 2; i++) {
        FILE *f = fopen(files[i], "r");
        if (!f) {
            continue;
        }
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "PRETTY_NAME=", 12)) {
                char *v = line + 12;
                v += *v == '"';
                const size_t l = strcspn(v, "\"\r\n");
                v[l] = 0;
                if (l) {
                    snprintf(pretty, sizeof(pretty), "%s", v);
                }
                break;
            }
        }
        fclose(f);
        break;
    }
    struct utsname u;
    if (!uname(&u)) {
        char rel[32];
        snprintf(rel, sizeof(rel), "%s", u.release);
        rel[strcspn(rel, "-+")] = 0;
        snprintf(out, n, "%s (Linux %s)", pretty, rel);
    } else {
        snprintf(out, n, "%s", pretty);
    }
#endif
}

static void cpu_name(char *out, size_t n)
{
    out[0] = 0;
#if defined(__x86_64__) || defined(__i386__)
    unsigned r[12];
    if (__get_cpuid_max(0x80000000u, NULL) >= 0x80000004u) {
        for (unsigned i = 0; i < 3; i++) {
            __get_cpuid(0x80000002u + i, &r[i * 4], &r[i * 4 + 1], &r[i * 4 + 2], &r[i * 4 + 3]);
        }
        char b[49];
        memcpy(b, r, 48);
        b[48] = 0;
        /* the spaces it pads with, and "N-Core Processor" after the name */
        char *s = b;
        while (*s == ' ') {
            s++;
        }
        char *c = strstr(s, "-Core Processor");
        if (c) {
            while (c > s && c[-1] != ' ') {
                c--;
            }
            *c = 0;
        }
        size_t l = strlen(s);
        while (l && s[l - 1] == ' ') {
            s[--l] = 0;
        }
        snprintf(out, n, "%s", s);
    }
#elif defined(_WIN32)
    /* Windows on ARM: the name Windows knows it by */
    DWORD sz = (DWORD)n;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString",
                     RRF_RT_REG_SZ, NULL, out, &sz) != ERROR_SUCCESS) {
        out[0] = 0;
    }
#elif defined(__APPLE__)
    size_t len = n;
    if (sysctlbyname("machdep.cpu.brand_string", out, &len, NULL, 0) != 0) {
        out[0] = 0;     /* ("Apple M2 Pro") */
    }
#elif defined(__aarch64__) && defined(__linux__)
    /* /proc/cpuinfo has Arm's part numbers, no names: its cores' kinds, in order */
    static const struct {
        unsigned part;
        const char *name;
    } k_parts[] = {
        {0xd03, "Cortex-A53"}, {0xd04, "Cortex-A35"}, {0xd05, "Cortex-A55"}, {0xd07, "Cortex-A57"},
        {0xd08, "Cortex-A72"}, {0xd09, "Cortex-A73"}, {0xd0a, "Cortex-A75"}, {0xd0b, "Cortex-A76"},
        {0xd0d, "Cortex-A77"}, {0xd41, "Cortex-A78"}, {0xd44, "Cortex-X1"},  {0xd46, "Cortex-A510"},
        {0xd47, "Cortex-A710"}, {0xd48, "Cortex-X2"}, {0xd4d, "Cortex-A715"}, {0xd4e, "Cortex-X3"},
        {0xd80, "Cortex-A520"}, {0xd81, "Cortex-A720"}, {0xd82, "Cortex-X4"}, {0xd85, "Cortex-X925"},
        {0xd87, "Cortex-A725"},
    };
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (!f) {
        return;
    }
    char line[256];
    unsigned impl = 0, seen = 0;
    size_t len = 0;
    while (fgets(line, sizeof(line), f)) {
        unsigned v;
        if (sscanf(line, "CPU implementer : %x", &v) == 1) {
            impl = v;
        } else if (sscanf(line, "CPU part : %x", &v) == 1 && impl == 0x41) {
            for (unsigned i = 0; i < sizeof(k_parts) / sizeof(k_parts[0]); i++) {
                if (k_parts[i].part == v && !(seen & (1u << i)) && len < n) {
                    seen |= 1u << i;
                    len += (size_t)snprintf(out + len, n - len, "%s%s", len ? " + " : "", k_parts[i].name);
                }
            }
        }
    }
    fclose(f);
#endif
}

static bool proc_cpu_ns(uint64_t *ns)
{
#ifdef _WIN32
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) {
        return false;
    }
    *ns = (((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime)) *
          100u;
    return true;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts)) {
        return false;
    }
    *ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    return true;
#endif
}

static void memory(double *used_gb, double *total_gb)
{
    *used_gb = *total_gb = 0.0;
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pm = {.cb = sizeof(pm)};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof(pm))) {
        *used_gb = (double)pm.WorkingSetSize / 1073741824.0;
    }
    MEMORYSTATUSEX ms = {.dwLength = sizeof(ms)};
    if (GlobalMemoryStatusEx(&ms)) {
        *total_gb = (double)ms.ullTotalPhys / 1073741824.0;
    }
#elif defined(__APPLE__)
    mach_task_basic_info_data_t ti;
    mach_msg_type_number_t cnt = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&ti, &cnt) == KERN_SUCCESS) {
        *used_gb = (double)ti.resident_size / 1073741824.0;
    }
    *total_gb = (double)nc_mem_total() / 1073741824.0;
#else
    FILE *f = fopen("/proc/self/statm", "r");
    if (f) {
        unsigned long size, res;
        if (fscanf(f, "%lu %lu", &size, &res) == 2) {
            *used_gb = (double)res * (double)sysconf(_SC_PAGESIZE) / 1073741824.0;
        }
        fclose(f);
    }
    *total_gb = (double)sysconf(_SC_PHYS_PAGES) * (double)sysconf(_SC_PAGESIZE) / 1073741824.0;
#endif
}

static bool thread_ns(int slot, uint64_t *ns)
{
    if (slot < 0) {
#ifdef _WIN32
        *ns = nc_thread_cpu_ns(g_vcpu_clk);
        return *ns != 0;
#else
        struct timespec ts;
        if (!g_vcpu_clk_ok || clock_gettime(g_vcpu_clk, &ts)) {
            return false;
        }
        *ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
        return true;
#endif
    }
    return hle_hitch_cpu(slot, ns);
}

/* the use since the last look, a percent (< 0: none to be had) */
static float pct(bool ok, uint64_t now_v, uint64_t *last, uint64_t dt, float div)
{
    const uint64_t was = *last;
    *last = ok ? now_v : 0;
    if (!ok || !was || now_v < was || !dt) {
        return -1.0f;
    }
    const float p = (float)((double)(now_v - was) * 100.0 / (double)dt) / div;
    return p > 100.0f ? 100.0f : p;
}

static void sample(void)
{
    const uint64_t now = now_ns();
    if (S.at && now - S.at < 1000000000ull) {
        return;
    }
    if (!S.os[0]) {
        os_name(S.os, sizeof(S.os));
        cpu_name(S.cpu_name, sizeof(S.cpu_name));
    }
    const uint64_t dt = S.at ? now - S.at : 0;
    S.at = now;
    uint64_t v = 0, r = 0, d = 0;
    const int cores = SDL_GetNumLogicalCPUCores();
    bool ok = proc_cpu_ns(&v);
    S.cpu = pct(ok, v, &S.proc, dt, (float)(cores > 0 ? cores : 1));
    ok = thread_ns(-1, &v);
    S.xcpu = pct(ok, v, &S.vcpu, dt, 1.0f);
    /* the emulated GPU's: the busier of its two threads, the decoder's
     * (the push buffer) and the renderer's (the Vulkan commands) */
    const float pr = pct(hle_hitch_cpu(HLE_HT_RENDER, &r), r, &S.render, dt, 1.0f);
    const float pd = pct(hle_hitch_cpu(HLE_HT_DECODE, &d), d, &S.decode, dt, 1.0f);
    S.xgpu = pr > pd ? pr : pd;
    ok = hle_back_gpu_time(&v);
    S.gpu_pct = pct(ok, v, &S.gpu, dt, 1.0f);
    memory(&S.ram_gb, &S.ram_total_gb);
    S.have = dt != 0;
}

/* ---- the panel ---- */

bool nc_osd_panel(void)
{
    return g_level >= 2;
}

#define TXT 14.0f               /* text size, 720p units */
#define ROW 19.0f
#define PAD 8.0f
#define GRAPH_H 46.0f

static const UiColor k_bg = {0x02, 0x08, 0x01, 0xC0};
static const UiColor k_label = {0x8C, 0xF0, 0x2A, 0xFF};
static const UiColor k_dim = {0xA8, 0xB8, 0xA0, 0xFF};

static void fmt_pct(char *out, size_t n, float p)
{
    if (p < 0.0f) {
        snprintf(out, n, "-");
    } else {
        snprintf(out, n, "%.0f%%", p);
    }
}

typedef struct Row {
    const char *label;
    char value[96], extra[64];
} Row;

static void graph(float x, float y, float w)
{
    ui_rect(x, y, w, GRAPH_H, (UiColor){0, 0, 0, 0x60});
    const uint32_t n = g_count < GRAPH_N ? g_count : GRAPH_N;
    if (n < 2) {
        return;
    }
    /* the scale: the next of these over the highest frame time shown */
    static const float k_top[] = {8.33f, 16.7f, 33.3f, 50.0f, 66.7f, 100.0f, 200.0f, 500.0f, 1000.0f};
    float hi = 0.0f;
    for (uint32_t i = 0; i < n; i++) {
        const float v = g_ft[(g_head - 1 - i) % FT_N];
        hi = v > hi ? v : hi;
    }
    float top = k_top[0];
    for (size_t i = 0; i < sizeof(k_top) / sizeof(k_top[0]) && top < hi * 1.05f; i++) {
        top = k_top[i];
    }
    /* the middle's line, the scale's top written over it */
    ui_line(x, y + GRAPH_H / 2, x + w, y + GRAPH_H / 2, 1.0f, (UiColor){0x8C, 0xF0, 0x2A, 0x30});
    char t[16];
    snprintf(t, sizeof(t), "%.0f ms", top);
    ui_text(x + w - 3, y + 1, t, 10.0f, UI_FONT_REGULAR, k_dim, UI_ALIGN_RIGHT);
    /* newest on the right */
    const float step = w / (float)(GRAPH_N - 1);
    float px = 0.0f, py = 0.0f;
    for (uint32_t i = 0; i < n; i++) {
        const float v = g_ft[(g_head - 1 - i) % FT_N];
        const float cx = x + w - (float)i * step;
        float k = v / top;
        k = k > 1.0f ? 1.0f : k;
        const float cy = y + GRAPH_H - 1.0f - k * (GRAPH_H - 3.0f);
        if (i) {
            ui_line(px, py, cx, cy, 1.5f, k_label);
        }
        px = cx;
        py = cy;
    }
}

void nc_osd_draw(void)
{
    if (g_level < 2) {
        return;
    }
    if (g_level >= 4) {
        sample();
    }
    Row rows[8];
    int nr = 0;
    Row *r = &rows[nr++];
    r->label = "ms";
    if (g_ms > 0.0f) {
        snprintf(r->value, sizeof(r->value), "%.1f", g_ms);
        snprintf(r->extra, sizeof(r->extra), "min %.1f  max %.1f", g_ms_min, g_ms_max);
    } else {
        snprintf(r->value, sizeof(r->value), "-");
        r->extra[0] = 0;
    }
    if (g_level >= 4) {
        r = &rows[nr++];
        r->label = T(S_OSD_LOW1);
        snprintf(r->value, sizeof(r->value), g_low1 > 0.0f ? "%.0f fps" : "-", g_low1);
        r->extra[0] = 0;
        r = &rows[nr++];
        r->label = T(S_OSD_LOW01);
        snprintf(r->value, sizeof(r->value), g_low01 > 0.0f ? "%.0f fps" : "-", g_low01);
        r->extra[0] = 0;
        char a[16], b[16];
        r = &rows[nr++];
        r->label = "CPU";
        fmt_pct(a, sizeof(a), S.have ? S.cpu : -1.0f);
        fmt_pct(b, sizeof(b), S.have ? S.xcpu : -1.0f);
        snprintf(r->value, sizeof(r->value), "%s", a);
        snprintf(r->extra, sizeof(r->extra), "Xbox %s", b);
        r = &rows[nr++];
        r->label = "GPU";
        fmt_pct(a, sizeof(a), S.have ? S.gpu_pct : -1.0f);
        fmt_pct(b, sizeof(b), S.have ? S.xgpu : -1.0f);
        snprintf(r->value, sizeof(r->value), "%s", a);
        snprintf(r->extra, sizeof(r->extra), "Xbox %s", b);
        r = &rows[nr++];
        r->label = "RAM";
        snprintf(r->value, sizeof(r->value), "%.1f GB", S.ram_gb);
        snprintf(r->extra, sizeof(r->extra), "/ %.0f GB", S.ram_total_gb);
    }
    /* the window's corner, the digits' (swapchain.c: 1% of its width in,
     * their bottom 6% of its height down), in the interface's units */
    const float sc = ui_scale(), ox = (float)ui_ox();
    const float wpx = ui_w() * sc + 2.0f * ox, hpx = ui_h() * sc;
    const float x0 = (0.01f * wpx - ox) / sc, y0 = 0.06f * hpx / sc + 4.0f;
    /* the columns: labels, values, the rest */
    float lw = 0.0f, vw = 0.0f, ew = 0.0f;
    for (int i = 0; i < nr; i++) {
        const float a = ui_text_width(rows[i].label, TXT, UI_FONT_BOLD);
        const float b = ui_text_width(rows[i].value, TXT, UI_FONT_REGULAR);
        const float c = rows[i].extra[0] ? ui_text_width(rows[i].extra, TXT - 2, UI_FONT_REGULAR) : 0.0f;
        lw = a > lw ? a : lw;
        vw = b > vw ? b : vw;
        ew = c > ew ? c : ew;
    }
    /* (the values' column at least a number's width: the extras keep still) */
    const float vmin = ui_text_width("100.0 fps", TXT, UI_FONT_REGULAR);
    vw = vw < vmin ? vmin : vw;
    const char *foot[3] = {NULL, NULL, NULL};
    int nf = 0;
    if (g_level >= 4) {
        const char *g = hle_back_gpu_name();
        const char *all[3] = {S.os, S.cpu_name, g};
        for (int i = 0; i < 3; i++) {
            if (all[i] && all[i][0]) {
                foot[nf++] = all[i];
            }
        }
    }
    float w = lw + 10.0f + vw + (ew > 0.0f ? 12.0f + ew : 0.0f);
    float fw = 0.0f;
    for (int i = 0; i < nf; i++) {
        const float a = ui_text_width(foot[i], TXT - 3, UI_FONT_REGULAR);
        fw = a > fw ? a : fw;
    }
    w = w < 220.0f ? 220.0f : w;
    w = fw > w ? (fw < 360.0f ? fw : 360.0f) : w;
    const float gh = g_level >= 3 ? GRAPH_H + 6.0f : 0.0f;
    const float h = PAD * 2 + (float)nr * ROW + gh + (nf ? 4.0f + (float)nf * (ROW - 3.0f) : 0.0f);
    ui_round(x0, y0, w + PAD * 2, h, 5.0f, k_bg);
    float y = y0 + PAD;
    for (int i = 0; i < nr; i++) {
        ui_text(x0 + PAD, y, rows[i].label, TXT, UI_FONT_BOLD, k_label, UI_ALIGN_LEFT);
        ui_text(x0 + PAD + lw + 10.0f, y, rows[i].value, TXT, UI_FONT_REGULAR, UI_WHITE, UI_ALIGN_LEFT);
        if (rows[i].extra[0]) {
            ui_text(x0 + PAD + lw + 10.0f + vw + 12.0f, y + 1.5f, rows[i].extra, TXT - 2, UI_FONT_REGULAR, k_dim,
                    UI_ALIGN_LEFT);
        }
        y += ROW;
        if (i == 0 && g_level >= 3) {
            /* the graph under the frame times */
            graph(x0 + PAD, y + 2.0f, w);
            y += gh;
        }
    }
    if (nf) {
        y += 4.0f;
        for (int i = 0; i < nf; i++) {
            ui_text_fit(x0 + PAD, y, foot[i], TXT - 3, UI_FONT_REGULAR, k_dim, UI_ALIGN_LEFT, w);
            y += ROW - 3.0f;
        }
    }
}
