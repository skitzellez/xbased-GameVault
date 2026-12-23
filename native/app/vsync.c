/*
 * xbased native core, app front end — the panel's vsync, for the emulated
 * display. A Choreographer thread hands each vsync's time to the NV2A's
 * vblank clock (native/dev/nv2a.c), which locks to the panel: a frame then
 * becomes the front image just before the presenter picks one up, instead of
 * two now and then falling in one refresh of a panel ticking beside it.
 */
#include "native/app/app.h"
#include "native/dev/dev.h"
#include "native/core/irq.h"

#include <pthread.h>

#if defined(_WIN32) && !defined(XBASED_UWP)
/* Windows: the desktop compositor's frames (DwmFlush returns at each of the
 * primary monitor's vblanks) stand in for Choreographer's vsyncs. */
#include <windows.h>
#include <dwmapi.h>

/* The primary display's mode (DwmFlush follows it): its refresh period,
 * 59 Hz and the like taken as NTSC's x/1.001. */
static void display_mode(void)
{
    DEVMODEA dm = {.dmSize = sizeof(dm)};
    static DWORD logged;
    if (!EnumDisplaySettingsA(NULL, ENUM_CURRENT_SETTINGS, &dm) || dm.dmDisplayFrequency < 20) {
        nc_dev_nv2a_display_nominal(0);
        return;
    }
    const DWORD hz = dm.dmDisplayFrequency;
    const uint64_t ns = (hz + 1) % 60 == 0 || (hz + 1) % 30 == 0 ? 1001000000000ull / ((hz + 1) * 1000ull)
                                                                    : 1000000000ull / hz;
    nc_dev_nv2a_display_nominal(ns);
    if (hz != logged) {
        logged = hz;
        nc_log("xbased-app", "vsync: the display runs at %lu Hz", (unsigned long)hz);
    }
}

static void *vsync_thread(void *arg)
{
    nc_win_thread_priority(2);
    unsigned failed = 0, n = 0;
    for (;;) {
        if (n++ % 256 == 0) {
            display_mode();     /* a mode change (the settings, another display) now and then */
        }
        if (FAILED(DwmFlush())) {
            if (++failed == 1) {
                nc_log("xbased-app", "vsync: no compositor vblank; the vblank runs free");
            }
            Sleep(100);
            continue;
        }
        failed = 0;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        nc_dev_nv2a_display_vsync((uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec);
        if (nc_paused()) {
            Sleep(200); /* the emulation paused: a look now and then */
        }
    }
    return NULL;
}
#elif defined(XBASED_UWP)
/* The Xbox: the console's own vblanks, from its display output through DXGI
 * (WaitForVBlank). Free running, the emulated vblank kept 59.94 Hz by the
 * console's clock beside an output that clock has at 59.44 Hz (the app's
 * output stays 60 Hz with the console at 120 Hz or VRR allowed): a frame too
 * many every 2 s, two presents in one refresh and none in the next (Burnout 3
 * and Rayman 3 at 60 fps, a hitch every 2 s). Locked to them, as the PC's
 * vblank is to its compositor's, and timed: each frame's present a refresh's
 * middle away from the vsyncs (nv2a.c display_grid), its lead the slowest a
 * frame took from its vblank to its present over the last 5 to 10 s. */
#include <windows.h>
#include <dxgi.h>
#include "hw/xbox/hle/host.h"

#define LEAD_WINDOW_NS 5000000000ull
#define LEAD_MIN_NS    250000ull

static uint64_t g_lead_now, g_lead_before, g_lead_window;   /* the slowest this window and the last, ns */

void nc_vsync_presented(uint64_t ns)
{
    const uint64_t vb = nc_dev_nv2a_last_vblank();
    if (!vb || ns <= vb || ns - vb > 100000000ull) {
        return;
    }
    const uint64_t d = ns - vb, w = ns / LEAD_WINDOW_NS;
    const uint64_t cur = __atomic_load_n(&g_lead_window, __ATOMIC_RELAXED);
    if (w != cur) {
        __atomic_store_n(&g_lead_before, w == cur + 1 ? __atomic_load_n(&g_lead_now, __ATOMIC_RELAXED) : 0,
                         __ATOMIC_RELAXED);
        __atomic_store_n(&g_lead_now, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_lead_window, w, __ATOMIC_RELAXED);
    }
    if (d > __atomic_load_n(&g_lead_now, __ATOMIC_RELAXED)) {
        __atomic_store_n(&g_lead_now, d, __ATOMIC_RELAXED);
    }
}

static uint64_t lead_ns(void)
{
    const uint64_t a = __atomic_load_n(&g_lead_now, __ATOMIC_RELAXED);
    const uint64_t b = __atomic_load_n(&g_lead_before, __ATOMIC_RELAXED);
    const uint64_t l = a > b ? a : b;
    return l > LEAD_MIN_NS ? l : LEAD_MIN_NS;
}

/* The console's display output (its DXGI, which the Vulkan driver loads) */
static IDXGIOutput *console_output(void)
{
    static const GUID iid_factory1 = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
    HMODULE d = NULL;
    for (int i = 0; i < 600 && !(d = GetModuleHandleW(L"dxgi.dll")); i++) {
        Sleep(100);
    }
    typedef HRESULT(WINAPI * CreateFactory2)(UINT, REFIID, void **);
    CreateFactory2 create = d ? (CreateFactory2)(void *)GetProcAddress(d, "CreateDXGIFactory2") : NULL;
    IDXGIFactory1 *f = NULL;
    if (!create || FAILED(create(0, &iid_factory1, (void **)&f))) {
        return NULL;
    }
    IDXGIOutput *out = NULL;
    IDXGIAdapter1 *a = NULL;
    for (UINT i = 0; !out && SUCCEEDED(f->lpVtbl->EnumAdapters1(f, i, &a)); i++) {
        if (FAILED(a->lpVtbl->EnumOutputs(a, 0, &out))) {
            out = NULL;
        }
        a->lpVtbl->Release(a);
    }
    f->lpVtbl->Release(f);
    return out;
}

static void *vsync_thread(void *arg)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    IDXGIOutput *out = console_output();
    if (!out) {
        nc_log("xbased-app", "vsync: no display output; the vblank runs free");
        return arg;
    }
    unsigned failed = 0;
    bool told = false;
    for (;;) {
        if (FAILED(out->lpVtbl->WaitForVBlank(out))) {
            if (++failed == 1) {
                nc_log("xbased-app", "vsync: the display output gave no vblank; the vblank runs free meanwhile");
            }
            Sleep(100);
            continue;
        }
        failed = 0;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
        nc_dev_nv2a_display_vsync(ns);
        const uint64_t pd = nc_dev_nv2a_display_period();
        if (pd) {
            hle_host_display_sync(ns, pd, lead_ns());
            if (!told) {
                told = true;
                nc_log("xbased-app", "vsync: the console's display, a refresh every %.3f ms", pd / 1e6);
            }
        }
        if (nc_paused()) {
            Sleep(200); /* the emulation paused: a look now and then */
        }
    }
    return NULL;
}
#elif defined(__ANDROID__)
/* Android: the display's vsyncs from the system's Choreographer. Running
 * free at 59.94 Hz beside a 60 or 120 Hz panel, the vblank drifted through
 * its refreshes, and every 16 s two frames fell in one and the next had
 * none; VK_KHR_present_wait, which gives them to Linux, few phones have. */
#include <android/choreographer.h>
#include <android/looper.h>

static void on_frame(int64_t frame_ns, void *data)
{
    nc_dev_nv2a_display_vsync((uint64_t)frame_ns);
    if (nc_paused()) {
        /* the emulation paused: a look now and then, not each vsync */
        AChoreographer_postFrameCallbackDelayed64(AChoreographer_getInstance(), on_frame, data, 200);
        return;
    }
    AChoreographer_postFrameCallback64(AChoreographer_getInstance(), on_frame, data);
}

static void *vsync_thread(void *arg)
{
    ALooper_prepare(0);
    AChoreographer *c = AChoreographer_getInstance();
    if (!c) {
        nc_log("xbased-app", "vsync: no Choreographer; the vblank runs free");
        return NULL;
    }
    nc_log("xbased-app", "vsync: the display's, from the Choreographer");
    AChoreographer_postFrameCallback64(c, on_frame, NULL);
    for (;;) {
        ALooper_pollOnce(-1, NULL, NULL, NULL);
    }
    return NULL;
}
#else
/* Linux: no compositor's vblanks to wait for here; the presenter hands on
 * the display's from its presents' completions where the driver has them
 * (VK_KHR_present_wait, vk/swapchain.c), and the vblank runs free otherwise
 * (nv2a.c, as with no panel) */
static void *vsync_thread(void *arg)
{
    return arg;
}
#endif

void nc_vsync_start(void)
{
    pthread_t t;
    if (pthread_create(&t, NULL, vsync_thread, NULL) == 0) {
        pthread_detach(t);
    }
}
