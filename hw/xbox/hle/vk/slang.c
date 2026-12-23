/*
 * xbased HLE GPU — RetroArch's slang shader presets through librashader
 * (slang.h). librashader (MPL-2.0, SnowflakePowered/librashader) reads a
 * preset, builds its passes' shaders and records them over our images; it
 * is loaded from the program's folder at the first preset, so a build
 * without it only loses the presets.
 */
#include "hw/xbox/hle/base.h"
#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/vk/slang.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
/* Linux: librashader.so from the program's folder (the AppImage's usr/bin),
 * else wherever the loader finds it. Windows' LoadLibraryW looks in the
 * program's folder first already. */
#include <dlfcn.h>
#include <limits.h>
#include <unistd.h>
#ifdef __APPLE__
#define LIBRA_FILE "librashader.dylib"  /* (macOS: beside the program in the app's MacOS) */
#else
#define LIBRA_FILE "librashader.so"
#endif
static void *slang_dlopen(void)
{
    char p[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", p, sizeof(p) - 32);
    if (n > 0) {
        p[n] = 0;
        char *s = strrchr(p, '/');
        if (s) {
            strcpy(s + 1, LIBRA_FILE);
            void *h = dlopen(p, RTLD_LAZY);
            if (h) {
                return h;
            }
        }
    }
    return dlopen(LIBRA_FILE, RTLD_LAZY);
}
#define _LIBRASHADER_LOAD slang_dlopen()
#endif

#define LIBRA_RUNTIME_VULKAN
#include "native/third_party/librashader/librashader_ld.h"

#define T (g_hvk.t)

typedef struct SlParam {
    char name[48];
    float def;                          /* the preset's own value */
} SlParam;

struct HleSlang {
    libra_vk_filter_chain_t chain;
    bool told;                          /* a frame's error logged */
    SlParam *param;                     /* its parameters (hle_slang_set_params) */
    int nparam;
};

static libra_instance_t g_libra;
static int g_state;                     /* 0 not tried, 1 loaded, -1 not there */

/* e's message into why (and e freed) */
static void libra_why(libra_error_t e, const char *what, char *why, size_t n)
{
    char *s = NULL;
    if (e && g_libra.error_write(e, &s) == 0 && s) {
        snprintf(why, n, "%s: %s", what, s);
        g_libra.error_free_string(&s);
    } else {
        snprintf(why, n, "%s failed", what);
    }
    if (e) {
        g_libra.error_free(&e);
    }
}

bool hle_slang_ready(char *why, size_t n)
{
    if (!g_hvk.caps.dyn_render) {
        snprintf(why, n, "the graphics driver has no dynamic rendering (Vulkan 1.3)");
        return false;
    }
    if (g_state == 0) {
        g_libra = librashader_load_instance();
        g_state = g_libra.instance_loaded ? 1 : -1;
        if (g_state > 0) {
            hle_log("xbased-hle-back", "shader presets: librashader loaded (API %u, ABI %u)",
                    (unsigned)g_libra.instance_api_version(), (unsigned)g_libra.instance_abi_version());
        } else {
            hle_log("xbased-hle-back", "shader presets: librashader not found beside the program");
        }
    }
    if (g_state < 0) {
        snprintf(why, n, "librashader isn't beside the program");
        return false;
    }
    return true;
}

HleSlang *hle_slang_new(const char *path, char *why, size_t n)
{
    if (!hle_slang_ready(why, n)) {
        return NULL;
    }
    libra_shader_preset_t preset = NULL;
    libra_error_t e = g_libra.preset_create(path, &preset);
    if (e) {
        libra_why(e, "the preset", why, n);
        return NULL;
    }
    /* its parameters' names (their values the chain's, once it's made) */
    SlParam *param = NULL;
    int nparam = 0;
    libra_preset_param_list_t pl = { 0 };
    e = g_libra.preset_get_runtime_params(&preset, &pl);
    if (e) {
        g_libra.error_free(&e);
    } else {
        param = g_new0(SlParam, pl.length ? pl.length : 1);
        for (uint64_t i = 0; i < pl.length; i++) {
            const libra_preset_param_t *q = &pl.parameters[i];
            if (q->name && strlen(q->name) < sizeof(param[0].name)) {
                snprintf(param[nparam++].name, sizeof(param[0].name), "%s", q->name);
            }
        }
        g_libra.preset_free_runtime_params(pl);
    }
    /* the chain's own first commands (its textures, its history) in a
     * command buffer of ours, submitted and waited for here */
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .queueFamilyIndex = g_hvk.qfam };
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (T.vkCreateCommandPool(g_hvk.dev, &pci, NULL, &pool) != VK_SUCCESS ||
        (cai.commandPool = pool, T.vkAllocateCommandBuffers(g_hvk.dev, &cai, &cb)) != VK_SUCCESS ||
        T.vkCreateFence(g_hvk.dev, &fci, NULL, &fence) != VK_SUCCESS ||
        T.vkBeginCommandBuffer(cb, &bi) != VK_SUCCESS) {
        snprintf(why, n, "no command buffer for the preset's setup");
        g_libra.preset_free(&preset);
        g_free(param);
        if (fence) {
            T.vkDestroyFence(g_hvk.dev, fence, NULL);
        }
        if (pool) {
            T.vkDestroyCommandPool(g_hvk.dev, pool, NULL);
        }
        return NULL;
    }
    libra_device_vk_t dev = { .physical_device = g_hvk.phys, .instance = g_hvk.inst, .device = g_hvk.dev,
                              .queue = g_hvk.queue, .entry = vkGetInstanceProcAddr };
    filter_chain_vk_opt_t opt = { .version = LIBRASHADER_CURRENT_VERSION, .frames_in_flight = 3,
                                  .use_dynamic_rendering = true };
    libra_vk_filter_chain_t chain = NULL;
    e = g_libra.vk_filter_chain_create_deferred(&preset, dev, cb, &opt, &chain);
    T.vkEndCommandBuffer(cb);
    bool ok = !e && chain;
    if (ok) {
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
        hle_vk_queue_lock();
        ok = T.vkQueueSubmit(g_hvk.queue, 1, &si, fence) == VK_SUCCESS;
        hle_vk_queue_unlock();
        ok = ok && T.vkWaitForFences(g_hvk.dev, 1, &fence, VK_TRUE, 10000000000ull) == VK_SUCCESS;
        if (!ok) {
            snprintf(why, n, "the preset's setup didn't complete on the GPU");
        }
    } else {
        libra_why(e, "the preset's passes", why, n);
    }
    T.vkDestroyFence(g_hvk.dev, fence, NULL);
    T.vkDestroyCommandPool(g_hvk.dev, pool, NULL);
    if (preset) {
        g_libra.preset_free(&preset);
    }
    if (!ok) {
        if (chain) {
            g_libra.vk_filter_chain_free(&chain);
        }
        g_free(param);
        return NULL;
    }
    HleSlang *s = g_new0(HleSlang, 1);
    s->chain = chain;
    s->param = param;
    /* each one's value as made: the source's, or the preset's over it */
    for (int i = 0; i < nparam; i++) {
        float v;
        e = g_libra.vk_filter_chain_get_param(&s->chain, param[i].name, &v);
        if (e) {
            g_libra.error_free(&e);
            continue;
        }
        param[s->nparam] = param[i];
        param[s->nparam++].def = v;
    }
    return s;
}

bool hle_slang_frame(HleSlang *s, VkCommandBuffer cb, uint64_t frame, const HleSlangImg *in, const HleSlangImg *out,
                     const float vp[4], uint32_t sub, uint32_t nsub, float fps)
{
    libra_image_vk_t i = { .handle = in->img, .format = in->fmt, .width = in->w, .height = in->h };
    libra_image_vk_t o = { .handle = out->img, .format = out->fmt, .width = out->w, .height = out->h };
    libra_viewport_t v = { .x = vp[0], .y = vp[1], .width = (uint32_t)vp[2], .height = (uint32_t)vp[3] };
    frame_vk_opt_t opt;
    memset(&opt, 0, sizeof(opt));
    opt.version = LIBRASHADER_CURRENT_VERSION;
    opt.frame_direction = 1;
    opt.total_subframes = nsub ? nsub : 1;
    opt.current_subframe = sub ? sub : 1;
    opt.frames_per_second = fps;
    libra_error_t e = g_libra.vk_filter_chain_frame(&s->chain, cb, (size_t)frame, i, o, &v, NULL, &opt);
    if (e) {
        char why[256];
        libra_why(e, "a frame", why, sizeof(why));
        if (!s->told) {
            s->told = true;
            hle_log("xbased-hle-back", "shader presets: %s", why);
        }
        return false;
    }
    return true;
}

void hle_slang_free(HleSlang *s)
{
    if (!s) {
        return;
    }
    if (s->chain) {
        g_libra.vk_filter_chain_free(&s->chain);
    }
    g_free(s->param);
    g_free(s);
}

static void set_param(HleSlang *s, const char *name, float v)
{
    libra_error_t e = g_libra.vk_filter_chain_set_param(&s->chain, name, v);
    if (e) {
        g_libra.error_free(&e);
    }
}

void hle_slang_set_params(HleSlang *s, const char *params)
{
    for (int i = 0; i < s->nparam; i++) {
        set_param(s, s->param[i].name, s->param[i].def);
    }
    for (const char *p = params ? params : ""; *p;) {
        const char *eq = strchr(p, '='), *end = strchr(p, ';');
        end = end ? end : p + strlen(p);
        if (eq && eq < end && eq - p < 48) {
            char name[48];
            snprintf(name, sizeof(name), "%.*s", (int)(eq - p), p);
            set_param(s, name, strtof(eq + 1, NULL));
        }
        p = *end ? end + 1 : end;
    }
}
