/*
 * xbased HLE GPU — the window's presenter (swapchain.h): the front frame
 * (display.h) drawn into the app's window through a Vulkan swapchain, once
 * per display refresh, on the window's thread (native/app/present.c).
 *
 * Each refresh: a swapchain image (waiting for one paces the thread to the
 * panel: FIFO), the front frame, and one pass that letterboxes the frame
 * into the image, the rest black, through the display's gamma ramp. The
 * anti-aliasing on the way:
 *  - FXAA over each new frame at its own size, into an image of ours, once a
 *    frame however many refreshes show it;
 *  - a frame larger than its place in the window (a render scale above the
 *    screen's) is averaged down, each window pixel the mean of the frame
 *    pixels it covers, where a bilinear sample would skip most of them and
 *    keep the edges' stairs;
 *  - a smaller one is scaled up bilinearly, or by AMD FidelityFX Super
 *    Resolution 1: EASU rebuilds its edges into an image of ours at the
 *    size it takes in the window, once a frame, and RCAS sharpens that on
 *    its way into the window;
 *  - downsampling (hle_present_end's down): a frame at a render scale above
 *    it averaged first into an image of ours at the console's resolution
 *    times it (1, 2 or 4), once a frame, which then takes the frame's place
 *    on the way above: the scale's edges, the console's pixels.
 * FXAA is FXAA 3.11 Quality (Timothy Lottes) as PCSX2's fxaa.fx tunes it
 * (GPL-3.0-or-later); FSR 1 is AMD's ffx_fsr1.h (MIT,
 * licenses/amd-fsr1.license.txt).
 *
 * The passes go by the render thread's queue (hle_vk_queue_lock): queue order
 * puts our reads of a frame after its writes, and the render thread's next
 * write of the slot after our reads (its barriers). The presents have one of
 * their own where there is another (own_queue), each behind its pass by its
 * semaphore. The device table is the
 * presenter's own: the render thread's wraps its commands for
 * strip batching (batch.c). The surface follows the window: a new window
 * gets a new surface and swapchain, none drops them.
 */
#include "hw/xbox/hle/base.h"
#include "hw/xbox/hle/calib.h"
#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/shader/glsl_compile.h"
#include "hw/xbox/hle/vk/back_int.h"
#include "hw/xbox/hle/vk/compat.h"
#include "hw/xbox/hle/vk/display.h"
#include "hw/xbox/hle/vk/quirks.h"
#include "hw/xbox/hle/vk/slang.h"
#include "hw/xbox/hle/vk/swapchain.h"

/* the pictures a player keeps (screenshots, savestates' thumbnails) as JPEG:
 * a 32-bit BMP of a scaled frame is 14 MB */
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "native/third_party/stb/stb_image_write.h"

#include "hw/xbox/hle/vk/window.h"
#include <errno.h>
#include <math.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif
#ifndef _WIN32
#include <SDL3/SDL_vulkan.h>
#endif
#ifdef __linux__
#include <pthread.h>
#include <time.h>
#endif

#define T (g_ps.t)
#define PS_FRAMES 3             /* the presenter's submits in flight */
#define PS_IMAGES 3u            /* the window's images, where one present follows each picture */
enum { SET_WINDOW, SET_FXAA, SET_EASU, SET_OSD, SET_DOWN, PS_SETS };  /* a frame's descriptor sets */
#define PS_RAMP 1024            /* a frame's share of the ramp buffer (816 used) */

/* the window's pipelines, then those into images of ours (R8G8B8A8) */
enum { P_BILINEAR, P_AREA, P_RCAS, P_CRT, P_OSD, P_KDOWN, P_KUP, P_FXAA, P_EASU, P_DOWN, P_SLIN, P_COUNT };

/* An image of ours a pass draws into and the window's pass samples. */
typedef struct PsImg {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    uint32_t w, h;
    VkFormat fmt;
    uint64_t serial;            /* the frame it holds (0: none) */
    bool fxaa;                  /* FSR's, downsampling's: made from FXAA's */
    bool down;                  /* FSR's: made from downsampling's */
} PsImg;

typedef struct PsFrame {
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkSemaphore acquired;       /* its swapchain image is ready */
    bool refused;               /* ... and nothing waited for it (image_kept) */
    /* the window pass's, FXAA's, EASU's, the frame counter's: one a pass of a
     * frame, as a set written again after a draw used it changes that draw
     * too where the driver reads sets as the GPU runs (AMD's: FXAA's pass,
     * sharing EASU's, sampled the image it drew into, noise and a seam
     * across the picture with FSR at 1x and 2x) */
    VkDescriptorSet set[PS_SETS];
    uint64_t value;             /* its last submit's on the timeline */
    bool ramp_stale;            /* its share of the ramp buffer is behind */
    /* the overlay's: the scene's and its blur's sets, the blur passes',
     * its vertices and the uploads' staging (host-visible, grown) */
    VkDescriptorSet ovs[2], bset[10];
    VkBuffer vbuf, stage;
    VkDeviceMemory vmem, stage_mem;
    uint8_t *vmap, *stage_map;
    VkDeviceSize vsize, stage_size;
} PsFrame;

static struct {
    struct VolkDeviceTable t;
    bool inited, failed;
    VkSemaphore tl;             /* timeline: each submit's value */
    uint64_t submitted;
    VkSampler smp;
    VkSampler smp_near;         /* the picture's, upscaled as nearest neighbour (HLE_UPSCALE_NEAREST) */
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkDescriptorPool dp;
    VkBuffer ubo;
    VkDeviceMemory ubo_mem;
    uint8_t *ubo_map;
    VkShaderModule vs, fs[P_COUNT];
    VkPipeline pipe[P_COUNT];
    VkFormat pipe_fmt;          /* the window pipelines' */
    PsFrame fr[PS_FRAMES];
    unsigned cur;
    /* the window */
    HleWindow *win;
    int64_t lost_ns;            /* its surface was lost then: tried again a while after */
    VkSurfaceKHR surf;
    VkSwapchainKHR sc;
    VkFormat fmt;
    VkExtent2D ext, wsize;      /* the images' (in the window's orientation), the window's */
    uint32_t top;               /* the images' rows over the window's part, black (HleWindow.top) */
    bool tube;                  /* Android: made for a preset that draws into them (g_tube_on) */
    uint32_t nimg, idx;
    uint32_t repeats, want_imgs; /* hle_present_set_repeats, and the images they take */
    uint32_t most_imgs;         /* ... of those the surface gives */
    unsigned chain;             /* hle_present_chain */
#ifdef PRESENT_WAIT
    PFN_vkWaitForPresent2KHR wait2;
#endif
    VkImage *img;               /* nimg each */
    VkImageView *view;
    VkSemaphore *drawn;         /* its pass done: what its present waits for */
    bool stale;                 /* out of date: made again at the next begin */
    uint32_t vmode;             /* the V-Sync it was made for (vsync_now) */
    bool follows;               /* the surface's transform is none: SUBOPTIMAL means made again */
    /* the frame shown */
    HleDispFrame f;
    bool have, using;           /* f held; inside hle_disp_use_begin */
    uint64_t serial;            /* frames taken */
    /* FXAA's image (the frame's size), FSR's (the frame's in the window),
     * downsampling's (the console's resolution times it) */
    PsImg fx, up, dn;
    /* the display's gamma ramp: the game's (base) through the calibration's
     * curve (cal, the one it was made with; hw/xbox/hle/calib.h) */
    uint8_t ramp[3][256], base[3][256];
    uint32_t ramp_gen;
    uint64_t cal;
    float sat;
    /* the last present went through, of f (have), the ramp and the caller's
     * key (hle_present_unchanged) */
    bool shown;
    uint64_t shown_key;
    /* a picture of the next refresh (hle_present_shot): its image copied
     * into buf after the pass */
    char shot_path[512];
    bool shot_want, shot_can;   /* asked; the images can be copied from */
    bool shot_game;             /* the game's picture only, the bars around it left out */
    VkRect2D shot_rect;         /* the part copied (hle_present_end) */
    VkBuffer shot_buf;
    VkDeviceMemory shot_mem;
    VkDeviceSize shot_size;
    bool shot_flush;            /* its memory isn't coherent: invalidated before it's read */
} g_ps;

/* ---- the panel's orientation ---- */

/* Android: the window's image is made in the panel's own orientation (a
 * phone's is upright, the window lies on its side) and the picture turned
 * into it as it's drawn. One in the window's orientation the system turns
 * itself at every refresh, on many phones with the GPU, time taken from the
 * game: the Odin 3 fell to its 60 Hz mode with it. Everything here goes on
 * in the window's orientation (g_ps.ext too); only what draws into the
 * window's image turns: the vertices (pc.rot), the viewport and the
 * scissor. */
#ifdef __ANDROID__
#define PS_TURNS 1
#define PS_PUSH 48
#define K_PC "layout(push_constant) uniform P { vec4 rect; vec4 extra; vec4 rot; } pc;\n"
#define K_POS "  gl_Position = vec4(pc.rot.x * p.x + pc.rot.y * p.y, pc.rot.z * p.x + pc.rot.w * p.y, 0.0, 1.0);\n"
#define K_FRAG_X "(pc.rot.x != 0.0 ? gl_FragCoord.x : gl_FragCoord.y)"    /* across the window */
static unsigned g_turn;         /* the window's image: quarter turns from the window (0..3) */
static bool g_tube_on;          /* a preset draws into it by itself: not turned then */
#else
#define PS_PUSH 32
#define K_PC "layout(push_constant) uniform P { vec4 rect; vec4 extra; } pc;\n"
#define K_POS "  gl_Position = vec4(p, 0.0, 1.0);\n"
#define K_FRAG_X "gl_FragCoord.x"
#endif
static bool g_to_win;           /* the rendering open is the window's image's */

/* a rectangle of a w x h image, in the window's image as it's turned and
 * under its rows left black */
static VkRect2D ps_rect(VkRect2D r, uint32_t w, uint32_t h)
{
#ifdef PS_TURNS
    const VkRect2D o = r;
    const int32_t rw = (int32_t)o.extent.width, rh = (int32_t)o.extent.height;
    switch (g_to_win ? g_turn : 0) {
    case 1:
        r = (VkRect2D){ { (int32_t)h - o.offset.y - rh, o.offset.x }, { o.extent.height, o.extent.width } };
        break;
    case 2:
        r.offset = (VkOffset2D){ (int32_t)w - o.offset.x - rw, (int32_t)h - o.offset.y - rh };
        break;
    case 3:
        r = (VkRect2D){ { o.offset.y, (int32_t)w - o.offset.x - rw }, { o.extent.height, o.extent.width } };
        break;
    default:
        break;
    }
#endif
    r.offset.y += g_to_win ? (int32_t)g_ps.top : 0;
    return r;
}

static VkViewport ps_viewport(uint32_t w, uint32_t h)
{
    const VkRect2D r = ps_rect((VkRect2D){ { 0, 0 }, { w, h } }, w, h);
    return (VkViewport){ (float)r.offset.x, (float)r.offset.y, (float)r.extent.width, (float)r.extent.height,
                         0.0f, 1.0f };
}

/* ---- shaders ---- */

/* rect: x0, y0, x1, y1 in the window's clip space (rot: ps_push) */
static const char k_vs[] =
    "#version 450\n"
    K_PC
    "layout(location = 0) out vec2 v_uv;\n"
    "void main() {\n"
    "  vec2 c = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);\n"
    "  v_uv = c;\n"
    "  vec2 p = mix(pc.rect.xy, pc.rect.zw, c);\n"
    K_POS
    "}\n";
/* every fragment shader's start: its inputs and the gamma ramp (768 bytes,
 * a channel's 256 after another's, as gamma.c's; then k.x, the
 * calibration's saturation) */
static const char k_fs_head[] =
    "#version 450\n"
    K_PC
    "layout(set = 0, binding = 0) uniform sampler2D u_tex;\n"
    "layout(set = 0, binding = 1, std140) uniform G { uvec4 w[48]; vec4 k; vec4 crt; vec4 glass; } g;\n"
    "layout(location = 0) in vec2 v_uv;\n"
    "layout(location = 0) out vec4 o;\n"
    "uint lut(uint i) {\n"
    "  uint word = g.w[i >> 4][(i >> 2) & 3u];\n"
    "  return (word >> ((i & 3u) * 8u)) & 0xFFu;\n"
    "}\n"
    "vec4 ramp(vec3 c) {\n"
    "  uvec3 v = uvec3(clamp(c, 0.0, 1.0) * 255.0 + 0.5);\n"
    "  vec3 r = vec3(float(lut(v.r)), float(lut(256u + v.g)), float(lut(512u + v.b))) / 255.0;\n"
    "  if (g.k.x != 1.0) {\n"            /* the calibration's saturation (hw/xbox/hle/calib.h) */
    "    float l = dot(r, vec3(0.2126, 0.7152, 0.0722));\n"
    "    r = clamp(vec3(l) + (r - vec3(l)) * g.k.x, 0.0, 1.0);\n"
    "  }\n"
    "  return vec4(r, 1.0);\n"
    "}\n";
static const char k_fs_bilinear[] =
    "void main() {\n"
    "  o = ramp(texture(u_tex, v_uv).rgb);\n"
    "}\n";
/* Down: each window pixel covers extra.xy frame pixels (at most 6 a side
 * counted), each weighted by how much of it it covers: a box filter (on an
 * axis scaled up, 1 pixel wide: the same as bilinear). */
static const char k_fs_area[] =
    "void main() {\n"
    "  vec2 size = vec2(textureSize(u_tex, 0));\n"
    "  vec2 r = clamp(pc.extra.xy, vec2(pc.extra.z), vec2(6.0));\n"
    "  vec2 lo = v_uv * size - 0.5 * r, hi = lo + r;\n"
    "  ivec2 i0 = ivec2(floor(lo)), i1 = ivec2(ceil(hi)) - 1, top = ivec2(size) - 1;\n"
    "  vec3 sum = vec3(0.0);\n"
    "  float wsum = 0.0;\n"
    "  for (int y = i0.y; y <= i1.y; y++) {\n"
    "    float wy = min(hi.y, float(y + 1)) - max(lo.y, float(y));\n"
    "    for (int x = i0.x; x <= i1.x; x++) {\n"
    "      float w = (min(hi.x, float(x + 1)) - max(lo.x, float(x))) * wy;\n"
    "      sum += w * texelFetch(u_tex, clamp(ivec2(x, y), ivec2(0), top), 0).rgb;\n"
    "      wsum += w;\n"
    "    }\n"
    "  }\n"
    "  o = ramp(sum / wsum);\n"
    "}\n";
/* Downsampling (into an image of ours, no ramp yet): each pixel the mean of
 * the extra.xy frame pixels it covers, up to 16 a side (8x down to 1x: 8),
 * each weighted by how much of it it covers. */
#define K_BOX_MEAN \
    "vec3 box_mean() {\n" \
    "  vec2 size = vec2(textureSize(u_tex, 0));\n" \
    "  vec2 r = clamp(pc.extra.xy, vec2(1.0), vec2(16.0));\n" \
    "  vec2 lo = v_uv * size - 0.5 * r, hi = lo + r;\n" \
    "  ivec2 i0 = ivec2(floor(lo)), i1 = ivec2(ceil(hi)) - 1, top = ivec2(size) - 1;\n" \
    "  vec3 sum = vec3(0.0);\n" \
    "  float wsum = 0.0;\n" \
    "  for (int y = i0.y; y <= i1.y; y++) {\n" \
    "    float wy = min(hi.y, float(y + 1)) - max(lo.y, float(y));\n" \
    "    for (int x = i0.x; x <= i1.x; x++) {\n" \
    "      float w = (min(hi.x, float(x + 1)) - max(lo.x, float(x))) * wy;\n" \
    "      sum += w * texelFetch(u_tex, clamp(ivec2(x, y), ivec2(0), top), 0).rgb;\n" \
    "      wsum += w;\n" \
    "    }\n" \
    "  }\n" \
    "  return sum / wsum;\n" \
    "}\n"
static const char k_fs_down[] =
    K_BOX_MEAN
    "void main() {\n"
    "  o = vec4(box_mean(), 1.0);\n"
    "}\n";
/* The presets' input (hle_present_set_presets): the frame's part in sight
 * at the console's resolution, as downsampling's, through the display's
 * ramp (the presets draw the window's picture themselves). */
static const char k_fs_slin[] =
    K_BOX_MEAN
    "void main() {\n"
    "  o = ramp(box_mean());\n"
    "}\n";
/* A CRT's look (hle_present_set_crt): the frame's lines as scanlines (a
 * gaussian beam across each source line, wider where brighter), a phosphor
 * mask on the window's pixels, the tube's curve and its darker corners,
 * each as strong as g.crt says (hle_present_set_crt_look: the kind's own
 * unless its options were changed, #805). extra.y: the render scale (the
 * console's lines are the frame's / it). Lines under ~2 window pixels each
 * fade to flat: finer, they'd beat with the pixel rows into waves where
 * the tube curves. A high definition picture's (720p, 1080i) go by twos or
 * more instead (extra.z, crt_group), as many as make one thick enough: the
 * beam's shape over the picture as it is, none of its detail lost (#869). */
static const char k_fs_crt[] =
    "void main() {\n"
    "  float scan = g.crt.x, maskk = g.crt.y, curve = g.crt.z;\n"
    "  /* on the tube's glass, the part of the frame in sight (g.glass) */\n"
    "  vec2 cc = (v_uv - g.glass.xy) / g.glass.zw * 2.0 - 1.0;\n"
    "  cc *= 1.0 + curve * dot(cc, cc) * vec2(1.0, 1.25);\n"
    "  vec2 tube = cc * 0.5 + 0.5;\n"
    "  if (any(lessThan(tube, vec2(0.0))) || any(greaterThan(tube, vec2(1.0)))) { o = vec4(0.0, 0.0, 0.0, 1.0); return; }\n"
    "  vec2 uv = g.glass.xy + tube * g.glass.zw;\n"
    "  float group = max(pc.extra.z, 1.0);\n"
    "  vec2 size = vec2(textureSize(u_tex, 0)) / vec2(1.0, max(pc.extra.y, 1.0) * group);\n"
    "  float y = uv.y * size.y - 0.5;\n"
    "  float dy = fwidth(y);\n"
    "  scan *= smoothstep(1.2, 2.2, 1.0 / max(dy, 1e-4));\n"
    "  /* the beam (brighter lines are wider), filtered over the pixel and its\n"
    "   * neighbours' halves (a tent, eight samples): lines of 2-4 pixels beat\n"
    "   * with the pixel rows where the tube curves (moire, #151). Under 4.5\n"
    "   * pixels a line, the beam's profile goes to a cosine through its peak\n"
    "   * and trough (its sharper shape's harmonics fold into waves there) */\n"
    "  float soft = 1.0 - smoothstep(2.5, 4.5, 1.0 / max(dy, 1e-4));\n"
    "  vec3 lit = vec3(0.0);\n"
    "  float wsum = 0.0;\n"
    "  for (int k = 0; k < 8; k++) {\n"
    "    float t = (float(k) + 0.5) * 0.25 - 1.0;\n"
    "    float wt = 1.0 - abs(t);\n"
    "    float ys = y + dy * t;\n"
    "    float fy = fract(ys);\n"
    "    vec2 at0 = vec2(uv.x, (floor(ys) + 0.5) / size.y), at1 = at0 + vec2(0.0, 1.0 / size.y);\n"
    "    vec3 c0, c1;\n"
    "    if (group > 1.5) c0 = c1 = texture(u_tex, vec2(uv.x, (ys + 0.5) / size.y)).rgb;\n"
    "    else { c0 = texture(u_tex, at0).rgb; c1 = texture(u_tex, at1).rgb; }\n"
    "    vec3 w0 = exp(-pow(fy / (0.32 + 0.22 * c0), vec3(2.0)) * 2.0);\n"
    "    vec3 w1 = exp(-pow((1.0 - fy) / (0.32 + 0.22 * c1), vec3(2.0)) * 2.0);\n"
    "    vec3 cm = mix(c0, c1, fy), sm = 0.32 + 0.22 * cm;\n"
    "    vec3 pk = 1.0 + exp(-2.0 / (sm * sm)), tr = 2.0 * exp(-0.5 / (sm * sm));\n"
    "    vec3 cs = cm * (0.5 * (pk + tr) + 0.5 * (pk - tr) * cos(6.2831853 * fy));\n"
    "    lit += mix(c0 * w0 + c1 * w1, cs, soft) * wt;\n"
    "    wsum += wt;\n"
    "  }\n"
    "  lit /= wsum;\n"
    "  vec3 flat_ = texture(u_tex, uv).rgb;\n"
    "  vec3 col = mix(flat_, lit * 1.35, scan);\n"
    "  /* the mask: an aperture grille's stripes, R G B */\n"
    "  int m = int(" K_FRAG_X ") % 3;\n"
    "  vec3 mask = vec3(m == 0 ? 1.0 : 1.0 - maskk, m == 1 ? 1.0 : 1.0 - maskk, m == 2 ? 1.0 : 1.0 - maskk);\n"
    "  col *= mask * (1.0 + maskk * 0.9);\n"
    "  /* the corners */\n"
    "  float vig = mix(1.0, clamp(pow(16.0 * tube.x * tube.y * (1.0 - tube.x) * (1.0 - tube.y), 0.18), 0.0, 1.0), g.crt.w);\n"
    "  o = ramp(col * vig);\n"
    "}\n";
/* The frame rate in a corner (hle_present_set_osd): seven-segment digits,
 * green on dark, drawn by the shader alone. extra.x: the number; extra.z:
 * its digits (the quad that wide, #690: two for 60, three for 120).
 * extra.y 1: fast forward's sign instead (hle_present_set_ff), two
 * triangles pointing right. */
static const char k_fs_osd[] =
    "float seg(vec2 p, int m) {\n"
    "  const float t = 0.07;\n"
    "  bool h = p.x > 0.22 && p.x < 0.78, u = p.y > 0.12 && p.y < 0.5, d = p.y > 0.5 && p.y < 0.88;\n"
    "  if ((m & 1) != 0 && abs(p.y - 0.12) < t && h) return 1.0;\n"
    "  if ((m & 2) != 0 && abs(p.x - 0.78) < t && u) return 1.0;\n"
    "  if ((m & 4) != 0 && abs(p.x - 0.78) < t && d) return 1.0;\n"
    "  if ((m & 8) != 0 && abs(p.y - 0.88) < t && h) return 1.0;\n"
    "  if ((m & 16) != 0 && abs(p.x - 0.22) < t && d) return 1.0;\n"
    "  if ((m & 32) != 0 && abs(p.x - 0.22) < t && u) return 1.0;\n"
    "  if ((m & 64) != 0 && abs(p.y - 0.5) < t && h) return 1.0;\n"
    "  return 0.0;\n"
    "}\n"
    "void main() {\n"
    "  if (pc.extra.y > 0.5) {\n"
    "    float lx = fract(v_uv.x * 2.0), y = abs(v_uv.y - 0.5);\n"
    "    float on = lx > 0.14 && lx < 0.86 && y < 0.36 * (0.86 - lx) / 0.72 ? 1.0 : 0.0;\n"
    "    o = mix(vec4(0.02, 0.07, 0.01, 1.0), vec4(0.55, 0.95, 0.16, 1.0), on);\n"
    "    return;\n"
    "  }\n"
    "  const int SEG[10] = int[10](0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F);\n"
    "  int n = int(pc.extra.x + 0.5);\n"
    "  int cells = clamp(int(pc.extra.z + 0.5), 1, 4);\n"
    "  int cell = min(int(v_uv.x * float(cells)), cells - 1);\n"
    "  int pw = 1;\n"
    "  for (int i = 0; i < cells - 1 - cell; i++) pw *= 10;\n"
    "  int digit = (n / pw) % 10;\n"
    "  bool lead = n < pw && cell < cells - 1;\n"
    "  float on = lead ? 0.0 : seg(vec2(fract(v_uv.x * float(cells)), v_uv.y), SEG[digit]);\n"
    "  o = mix(vec4(0.02, 0.07, 0.01, 1.0), vec4(0.55, 0.95, 0.16, 1.0), on);\n"
    "}\n";
/* The overlay's blur of the picture (HLE_OV_SCENE_BLUR): the dual filter
 * (Marius Bjorge, "Bandwidth-efficient rendering", SIGGRAPH 2015), halving
 * down a chain of images and doubling back up, five taps down and eight up
 * each. extra.xy: the offset, a texel of the image read (down) or of the
 * one drawn (up). No ramp: the picture has it. */
static const char k_fs_kdown[] =
    "void main() {\n"
    "  vec2 h = pc.extra.xy;\n"
    "  vec3 s = texture(u_tex, v_uv).rgb * 4.0 + texture(u_tex, v_uv - h).rgb + texture(u_tex, v_uv + h).rgb +\n"
    "           texture(u_tex, v_uv + vec2(h.x, -h.y)).rgb + texture(u_tex, v_uv - vec2(h.x, -h.y)).rgb;\n"
    "  o = vec4(s / 8.0, 1.0);\n"
    "}\n";
static const char k_fs_kup[] =
    "void main() {\n"
    "  vec2 h = pc.extra.xy;\n"
    "  vec3 s = texture(u_tex, v_uv + vec2(-h.x * 2.0, 0.0)).rgb + texture(u_tex, v_uv + vec2(0.0, h.y * 2.0)).rgb +\n"
    "           texture(u_tex, v_uv + vec2(h.x * 2.0, 0.0)).rgb + texture(u_tex, v_uv + vec2(0.0, -h.y * 2.0)).rgb +\n"
    "           (texture(u_tex, v_uv + vec2(-h.x, h.y)).rgb + texture(u_tex, v_uv + vec2(h.x, h.y)).rgb +\n"
    "            texture(u_tex, v_uv + vec2(h.x, -h.y)).rgb + texture(u_tex, v_uv + vec2(-h.x, -h.y)).rgb) * 2.0;\n"
    "  o = vec4(s / 12.0, 1.0);\n"
    "}\n";
/* The overlay's triangles (HleOvVert): window pixels into clip space
 * (rect.xy: 2 / the window's size); texel times colour. */
static const char k_vs_ov[] =
    "#version 450\n"
    K_PC
    "layout(location = 0) in vec2 a_pos;\n"
    "layout(location = 1) in vec2 a_uv;\n"
    "layout(location = 2) in vec4 a_col;\n"
    "layout(location = 0) out vec2 v_uv;\n"
    "layout(location = 1) out vec4 v_col;\n"
    "void main() {\n"
    "  v_uv = a_uv;\n"
    "  v_col = a_col;\n"
    "  vec2 p = a_pos * pc.rect.xy - 1.0;\n"
    K_POS
    "}\n";
static const char k_fs_ov[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D u_tex;\n"
    "layout(location = 0) in vec2 v_uv;\n"
    "layout(location = 1) in vec4 v_col;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() {\n"
    "  o = texture(u_tex, v_uv) * v_col;\n"
    "}\n";
/* FXAA 3.11 Quality as PCSX2 tunes it (edges only: no subpixel blur), into
 * a frame-sized image: no ramp yet. */
#define K_FS_FXAA_HEAD \
    "const float EDGE_THRESHOLD = 0.063, EDGE_THRESHOLD_MIN = 0.0, SUBPIX = 0.0;\n" \
    "const float STEP[12] = float[12](1.5, 2.0, 2.0, 2.0, 2.0, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0, 8.0);\n" \
    "float luma(vec3 c) { return dot(c, vec3(0.2126729, 0.7151522, 0.0721750)); }\n" \
    "#define LUMA_AT(p) luma(textureLod(FXT, p, 0.0).rgb)\n" \
    "#define LUMA_OFF(x, y) luma(textureLodOffset(FXT, posM, 0.0, ivec2(x, y)).rgb)\n"
/* main's body, over the picture FXT */
#define K_FS_FXAA_BODY \
    "  vec2 rcp = 1.0 / vec2(textureSize(FXT, 0));\n" \
    "  vec2 posM = v_uv;\n" \
    "  vec3 rgbM = textureLod(FXT, posM, 0.0).rgb;\n" \
    "  float lumaM = luma(rgbM);\n" \
    "  float lumaS = LUMA_OFF(0, 1), lumaE = LUMA_OFF(1, 0), lumaN = LUMA_OFF(0, -1), lumaW = LUMA_OFF(-1, 0);\n" \
    "  float rangeMax = max(max(lumaN, lumaW), max(lumaE, max(lumaS, lumaM)));\n" \
    "  float rangeMin = min(min(lumaN, lumaW), min(lumaE, min(lumaS, lumaM)));\n" \
    "  float range = rangeMax - rangeMin;\n" \
    "  if (range < max(EDGE_THRESHOLD_MIN, rangeMax * EDGE_THRESHOLD)) {\n" \
    "    o = vec4(rgbM, 1.0);\n" \
    "    return;\n" \
    "  }\n" \
    "  float lumaNW = LUMA_OFF(-1, -1), lumaSE = LUMA_OFF(1, 1), lumaNE = LUMA_OFF(1, -1), lumaSW = LUMA_OFF(-1, 1);\n" \
    "  float lumaNS = lumaN + lumaS, lumaWE = lumaW + lumaE;\n" \
    "  float edgeHorz = abs(-2.0 * lumaW + lumaNW + lumaSW) + 2.0 * abs(-2.0 * lumaM + lumaNS) +\n" \
    "                   abs(-2.0 * lumaE + lumaNE + lumaSE);\n" \
    "  float edgeVert = abs(-2.0 * lumaS + lumaSW + lumaSE) + 2.0 * abs(-2.0 * lumaM + lumaWE) +\n" \
    "                   abs(-2.0 * lumaN + lumaNW + lumaNE);\n" \
    "  bool horzSpan = edgeHorz >= edgeVert;\n" \
    "  float subpixA = 2.0 * (lumaNS + lumaWE) + (lumaNW + lumaSW + lumaNE + lumaSE);\n" \
    "  float lengthSign = horzSpan ? rcp.y : rcp.x;\n" \
    "  if (!horzSpan) {\n" \
    "    lumaN = lumaW;\n" \
    "    lumaS = lumaE;\n" \
    "  }\n" \
    "  float subpixB = subpixA * (1.0 / 12.0) - lumaM;\n" \
    "  float gradientN = lumaN - lumaM, gradientS = lumaS - lumaM;\n" \
    "  float lumaNN = lumaN + lumaM, lumaSS = lumaS + lumaM;\n" \
    "  bool pairN = abs(gradientN) >= abs(gradientS);\n" \
    "  float gradient = max(abs(gradientN), abs(gradientS));\n" \
    "  if (pairN) lengthSign = -lengthSign;\n" \
    "  float subpixC = clamp(abs(subpixB) / range, 0.0, 1.0);\n" \
    "  vec2 offNP = horzSpan ? vec2(rcp.x, 0.0) : vec2(0.0, rcp.y);\n" \
    "  vec2 posB = posM;\n" \
    "  if (horzSpan) posB.y += lengthSign * 0.5; else posB.x += lengthSign * 0.5;\n" \
    "  vec2 posN = posB - offNP, posP = posB + offNP;\n" \
    "  float subpixF = (-2.0 * subpixC + 3.0) * subpixC * subpixC;\n" \
    "  if (!pairN) lumaNN = lumaSS;\n" \
    "  float gradientScaled = gradient * 0.25;\n" \
    "  bool lumaMLTZero = lumaM - lumaNN * 0.5 < 0.0;\n" \
    "  float lumaEndN = LUMA_AT(posN) - lumaNN * 0.5, lumaEndP = LUMA_AT(posP) - lumaNN * 0.5;\n" \
    "  bool doneN = abs(lumaEndN) >= gradientScaled, doneP = abs(lumaEndP) >= gradientScaled;\n" \
    "  if (!doneN) posN -= offNP * STEP[0];\n" \
    "  if (!doneP) posP += offNP * STEP[0];\n" \
    "  for (int i = 1; i < 12 && !(doneN && doneP); i++) {\n" \
    "    if (!doneN) lumaEndN = LUMA_AT(posN) - lumaNN * 0.5;\n" \
    "    if (!doneP) lumaEndP = LUMA_AT(posP) - lumaNN * 0.5;\n" \
    "    doneN = abs(lumaEndN) >= gradientScaled;\n" \
    "    doneP = abs(lumaEndP) >= gradientScaled;\n" \
    "    if (!doneN) posN -= offNP * STEP[i];\n" \
    "    if (!doneP) posP += offNP * STEP[i];\n" \
    "  }\n" \
    "  float dstN = horzSpan ? posM.x - posN.x : posM.y - posN.y;\n" \
    "  float dstP = horzSpan ? posP.x - posM.x : posP.y - posM.y;\n" \
    "  bool goodSpan = dstN < dstP ? (lumaEndN < 0.0) != lumaMLTZero : (lumaEndP < 0.0) != lumaMLTZero;\n" \
    "  float pixelOffset = goodSpan ? 0.5 - min(dstN, dstP) / (dstN + dstP) : 0.0;\n" \
    "  float offset = max(pixelOffset, subpixF * subpixF * SUBPIX);\n" \
    "  if (horzSpan) posM.y += offset * lengthSign; else posM.x += offset * lengthSign;\n" \
    "  o = vec4(textureLod(FXT, posM, 0.0).rgb, 1.0);\n"
static const char k_fs_fxaa[] =
    K_FS_FXAA_HEAD
    "#define FXT u_tex\n"
    "void main() {\n" K_FS_FXAA_BODY "}\n";
/* AMD FidelityFX Super Resolution 1 (ffx_fsr1.h, its 32-bit FsrEasuF and
 * FsrRcasF), MIT: licenses/amd-fsr1.license.txt. EASU draws into an image
 * of the frame's size in the window: extra = the frame's width and height,
 * the image's. Its reciprocal approximations are exact ones here, kept from
 * dividing by zero. */
static const char k_fs_easu[] =
    "// Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved. (MIT)\n"
    "void easuSet(inout vec2 dir, inout float len, float w, float lA, float lB, float lC, float lD,\n"
    "             float lE) {\n"
    "  float lenX = 1.0 / max(max(abs(lD - lC), abs(lC - lB)), 1e-8);\n"
    "  float dirX = lD - lB;\n"
    "  dir.x += dirX * w;\n"
    "  lenX = clamp(abs(dirX) * lenX, 0.0, 1.0);\n"
    "  len += lenX * lenX * w;\n"
    "  float lenY = 1.0 / max(max(abs(lE - lC), abs(lC - lA)), 1e-8);\n"
    "  float dirY = lE - lA;\n"
    "  dir.y += dirY * w;\n"
    "  lenY = clamp(abs(dirY) * lenY, 0.0, 1.0);\n"
    "  len += lenY * lenY * w;\n"
    "}\n"
    "void easuTap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len, float lob, float clp,\n"
    "             vec3 c) {\n"
    "  vec2 v = vec2(off.x * dir.x + off.y * dir.y, off.x * -dir.y + off.y * dir.x) * len;\n"
    "  float d2 = min(dot(v, v), clp);\n"
    "  float wB = 2.0 / 5.0 * d2 - 1.0;\n"
    "  float wA = lob * d2 - 1.0;\n"
    "  wB *= wB;\n"
    "  wA *= wA;\n"
    "  wB = 25.0 / 16.0 * wB - (25.0 / 16.0 - 1.0);\n"
    "  float w = wB * wA;\n"
    "  aC += c * w;\n"
    "  aW += w;\n"
    "}\n"
    "void main() {\n"
    "  vec2 inSz = pc.extra.xy, outSz = pc.extra.zw, rin = 1.0 / inSz;\n"
    "  vec2 pp = floor(gl_FragCoord.xy) * (inSz / outSz) + (0.5 * inSz / outSz - 0.5);\n"
    "  vec2 fp = floor(pp);\n"
    "  pp -= fp;\n"
    "  vec2 p0 = fp * rin + vec2(1.0, -1.0) * rin;\n"
    "  vec2 p1 = p0 + vec2(-1.0, 2.0) * rin;\n"
    "  vec2 p2 = p0 + vec2(1.0, 2.0) * rin;\n"
    "  vec2 p3 = p0 + vec2(0.0, 4.0) * rin;\n"
    "  vec4 bczzR = textureGather(u_tex, p0, 0), bczzG = textureGather(u_tex, p0, 1),\n"
    "       bczzB = textureGather(u_tex, p0, 2);\n"
    "  vec4 ijfeR = textureGather(u_tex, p1, 0), ijfeG = textureGather(u_tex, p1, 1),\n"
    "       ijfeB = textureGather(u_tex, p1, 2);\n"
    "  vec4 klhgR = textureGather(u_tex, p2, 0), klhgG = textureGather(u_tex, p2, 1),\n"
    "       klhgB = textureGather(u_tex, p2, 2);\n"
    "  vec4 zzonR = textureGather(u_tex, p3, 0), zzonG = textureGather(u_tex, p3, 1),\n"
    "       zzonB = textureGather(u_tex, p3, 2);\n"
    "  vec4 bczzL = bczzB * 0.5 + (bczzR * 0.5 + bczzG);\n"
    "  vec4 ijfeL = ijfeB * 0.5 + (ijfeR * 0.5 + ijfeG);\n"
    "  vec4 klhgL = klhgB * 0.5 + (klhgR * 0.5 + klhgG);\n"
    "  vec4 zzonL = zzonB * 0.5 + (zzonR * 0.5 + zzonG);\n"
    "  float bL = bczzL.x, cL = bczzL.y, iL = ijfeL.x, jL = ijfeL.y, fL = ijfeL.z, eL = ijfeL.w;\n"
    "  float kL = klhgL.x, lL = klhgL.y, hL = klhgL.z, gL = klhgL.w, oL = zzonL.z, nL = zzonL.w;\n"
    "  vec2 dir = vec2(0.0);\n"
    "  float len = 0.0;\n"
    "  easuSet(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);\n"
    "  easuSet(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);\n"
    "  easuSet(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);\n"
    "  easuSet(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);\n"
    "  vec2 dir2 = dir * dir;\n"
    "  float dirR = dir2.x + dir2.y;\n"
    "  bool zro = dirR < 1.0 / 32768.0;\n"
    "  dirR = zro ? 1.0 : inversesqrt(dirR);\n"
    "  dir.x = zro ? 1.0 : dir.x;\n"
    "  dir *= dirR;\n"
    "  len = len * 0.5;\n"
    "  len *= len;\n"
    "  float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));\n"
    "  vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
    "  float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;\n"
    "  float clp = 1.0 / lob;\n"
    "  vec3 f = vec3(ijfeR.z, ijfeG.z, ijfeB.z), g = vec3(klhgR.w, klhgG.w, klhgB.w);\n"
    "  vec3 j = vec3(ijfeR.y, ijfeG.y, ijfeB.y), k = vec3(klhgR.x, klhgG.x, klhgB.x);\n"
    "  vec3 min4 = min(min(f, g), min(j, k)), max4 = max(max(f, g), max(j, k));\n"
    "  vec3 aC = vec3(0.0);\n"
    "  float aW = 0.0;\n"
    "  easuTap(aC, aW, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, vec3(bczzR.x, bczzG.x, bczzB.x));\n"
    "  easuTap(aC, aW, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, vec3(bczzR.y, bczzG.y, bczzB.y));\n"
    "  easuTap(aC, aW, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, vec3(ijfeR.x, ijfeG.x, ijfeB.x));\n"
    "  easuTap(aC, aW, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, j);\n"
    "  easuTap(aC, aW, vec2(0.0, 0.0) - pp, dir, len2, lob, clp, f);\n"
    "  easuTap(aC, aW, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, vec3(ijfeR.w, ijfeG.w, ijfeB.w));\n"
    "  easuTap(aC, aW, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, k);\n"
    "  easuTap(aC, aW, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, vec3(klhgR.y, klhgG.y, klhgB.y));\n"
    "  easuTap(aC, aW, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, vec3(klhgR.z, klhgG.z, klhgB.z));\n"
    "  easuTap(aC, aW, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, g);\n"
    "  easuTap(aC, aW, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, vec3(zzonR.z, zzonG.z, zzonB.z));\n"
    "  easuTap(aC, aW, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, vec3(zzonR.w, zzonG.w, zzonB.w));\n"
    "  o = vec4(min(max4, max(min4, aC / aW)), 1.0);\n"
    "}\n";
/* RCAS, over EASU's image on its way into the window (its pixels the
 * window's, one for one): extra.x the sharpness, 2^-stops (FsrRcasCon). */
static const char k_fs_rcas[] =
    "// Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved. (MIT)\n"
    "vec3 at(ivec2 p, ivec2 top) { return texelFetch(u_tex, clamp(p, ivec2(0), top), 0).rgb; }\n"
    "void main() {\n"
    "  ivec2 top = textureSize(u_tex, 0) - 1;\n"
    "  ivec2 sp = clamp(ivec2(v_uv * vec2(top + 1)), ivec2(0), top);\n"
    "  vec3 b = at(sp + ivec2(0, -1), top), d = at(sp + ivec2(-1, 0), top), e = at(sp, top);\n"
    "  vec3 f = at(sp + ivec2(1, 0), top), h = at(sp + ivec2(0, 1), top);\n"
    "  vec3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));\n"
    "  vec3 hitMin = min(mn4, e) / max(4.0 * mx4, vec3(1e-6));\n"
    "  vec3 hitMax = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, vec3(-1e-6));\n"
    "  vec3 lobeC = max(-hitMin, hitMax);\n"
    "  float lobe = max(-(0.25 - 1.0 / 16.0), min(max(lobeC.r, max(lobeC.g, lobeC.b)), 0.0)) * pc.extra.x;\n"
    "  o = ramp((lobe * (b + d + h + f) + e) / (4.0 * lobe + 1.0));\n"
    "}\n";

/* The first picture's shaders, compiled ahead by hle_present_warm while the
 * device is made: the dashboard's first picture waited for them (#831). Each
 * is taken once, by the one who needs it: compiled already, being compiled
 * (waited for), or not begun, which is then its own. */
static struct PsText {
    HleShaderStage stage;
    const char *head, *body;
    int st;                             /* 0 not begun, 1 being compiled, 2 done, 3 taken */
    bool vk11;                          /* the SPIR-V it is (glsl_compile.h) */
    uint32_t *spv;
    size_t n;
} g_text[] = {
    { HLE_SHADER_VERTEX, k_vs, "" }, { HLE_SHADER_FRAGMENT, k_fs_head, k_fs_bilinear },
    { HLE_SHADER_FRAGMENT, k_fs_head, k_fs_area }, { HLE_SHADER_FRAGMENT, k_fs_head, k_fs_rcas },
    { HLE_SHADER_FRAGMENT, k_fs_head, k_fs_crt }, { HLE_SHADER_FRAGMENT, k_fs_head, k_fs_osd },
    { HLE_SHADER_FRAGMENT, k_fs_head, k_fs_kdown }, { HLE_SHADER_FRAGMENT, k_fs_head, k_fs_kup },
    { HLE_SHADER_FRAGMENT, k_fs_head, k_fs_fxaa }, { HLE_SHADER_FRAGMENT, k_fs_head, k_fs_easu },
    { HLE_SHADER_FRAGMENT, k_fs_head, k_fs_down }, { HLE_SHADER_FRAGMENT, k_fs_head, k_fs_slin },
    { HLE_SHADER_VERTEX, "", k_vs_ov }, { HLE_SHADER_FRAGMENT, "", k_fs_ov },
};

void hle_present_warm(void)
{
    for (unsigned i = 0; i < ARRAY_SIZE(g_text); i++) {
        struct PsText *t = &g_text[i];
        int none = 0;
        if (!__atomic_compare_exchange_n(&t->st, &none, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            continue;
        }
        g_autofree char *src = g_strdup_printf("%s%s", t->head, t->body);
        t->vk11 = g_hle_glsl_vk11;
        t->spv = hle_glsl_compile(t->stage, src, &t->n);
        if (t->vk11 != g_hle_glsl_vk11) {   /* (the device's answer came meanwhile: made again) */
            g_free(t->spv);
            t->spv = NULL;
        }
        __atomic_store_n(&t->st, 2, __ATOMIC_RELEASE);
    }
}

/* ... its SPIR-V where there is one (the caller's), else NULL */
static uint32_t *warm_take(HleShaderStage stage, const char *head, const char *body, size_t *n)
{
    for (unsigned i = 0; i < ARRAY_SIZE(g_text); i++) {
        struct PsText *t = &g_text[i];
        if (t->stage != stage || t->head != head || t->body != body) {
            continue;
        }
        int none = 0;
        if (__atomic_compare_exchange_n(&t->st, &none, 3, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return NULL;
        }
        while (__atomic_load_n(&t->st, __ATOMIC_ACQUIRE) == 1) {
            g_usleep(200);
        }
        if (__atomic_exchange_n(&t->st, 3, __ATOMIC_ACQ_REL) != 2) {
            return NULL;
        }
        uint32_t *spv = t->spv;
        t->spv = NULL;
        if (spv && t->vk11 != g_hle_glsl_vk11) {
            g_free(spv);
            return NULL;
        }
        *n = t->n;
        return spv;
    }
    return NULL;
}

static VkShaderModule module(HleShaderStage stage, const char *head, const char *body)
{
    size_t n = 0;
    g_autofree uint32_t *spv = warm_take(stage, head, body, &n);
    if (!spv) {
        g_autofree char *src = g_strdup_printf("%s%s", head, body);
        spv = hle_glsl_compile(stage, src, &n);
    }
    return hle_vk_module(spv, n);
}

static VkPipeline pipeline(VkShaderModule fs, VkFormat fmt)
{
    VkShaderModule vs = g_ps.vs;
    if (!vs || !fs) {
        return VK_NULL_HANDLE;
    }
    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" } };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState ba = { .colorWriteMask = 0xF };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &ba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkPipelineRenderingCreateInfo rci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rci,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pColorBlendState = &cb, .pDynamicState = &ds, .layout = g_ps.pl };
    VkPipeline p = VK_NULL_HANDLE;
#ifdef XBASED_DOZEN
    const VkResult r = T.vkCreateGraphicsPipelines(g_hvk.dev, VK_NULL_HANDLE, 1, &gci, NULL, &p);
    if (r != VK_SUCCESS) {
        hle_log("xbased-hle-back", "present: a pipeline (format %d) failed: %d", (int)fmt, r);
#else
    if (T.vkCreateGraphicsPipelines(g_hvk.dev, VK_NULL_HANDLE, 1, &gci, NULL, &p) != VK_SUCCESS) {
#endif
        p = VK_NULL_HANDLE;
    }
    return p;
}


/* ---- setup ---- */

static bool init(void)
{
    volkLoadDeviceTable(&g_ps.t, g_hvk.dev);
    hle_compat_install(&g_ps.t);        /* below 1.3: as the back end's table */
    VkSemaphoreTypeCreateInfo tci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                      .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE };
    VkSemaphoreCreateInfo tsi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &tci };
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0.0f };
    VkDescriptorSetLayoutBinding b[2] = {
        { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL } };
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = b };
    if (T.vkCreateSemaphore(g_hvk.dev, &tsi, NULL, &g_ps.tl) != VK_SUCCESS ||
        T.vkCreateSampler(g_hvk.dev, &sci, NULL, &g_ps.smp) != VK_SUCCESS ||
        T.vkCreateSampler(g_hvk.dev, &(VkSamplerCreateInfo){ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                                              .magFilter = VK_FILTER_NEAREST,
                                                              .minFilter = VK_FILTER_NEAREST,
                                                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                                              .maxLod = 0.0f },
                          NULL, &g_ps.smp_near) != VK_SUCCESS ||
        T.vkCreateDescriptorSetLayout(g_hvk.dev, &dci, NULL, &g_ps.dsl) != VK_SUCCESS) {
        return false;
    }
    VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, PS_PUSH };
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
        .pSetLayouts = &g_ps.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, PS_FRAMES * PS_SETS },
                                   { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, PS_FRAMES * PS_SETS } };
    VkDescriptorPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = PS_FRAMES * PS_SETS,
        .poolSizeCount = 2, .pPoolSizes = ps };
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = PS_FRAMES * PS_RAMP,
                               .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT };
    if (T.vkCreatePipelineLayout(g_hvk.dev, &lci, NULL, &g_ps.pl) != VK_SUCCESS ||
        T.vkCreateDescriptorPool(g_hvk.dev, &pci, NULL, &g_ps.dp) != VK_SUCCESS ||
        T.vkCreateBuffer(g_hvk.dev, &bci, NULL, &g_ps.ubo) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements mr;
    T.vkGetBufferMemoryRequirements(g_hvk.dev, g_ps.ubo, &mr);
    int mt = hle_vk_memtype(mr.memoryTypeBits,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    if (mt < 0 || T.vkAllocateMemory(g_hvk.dev, &mai, NULL, &g_ps.ubo_mem) != VK_SUCCESS ||
        T.vkBindBufferMemory(g_hvk.dev, g_ps.ubo, g_ps.ubo_mem, 0) != VK_SUCCESS ||
        T.vkMapMemory(g_hvk.dev, g_ps.ubo_mem, 0, VK_WHOLE_SIZE, 0, (void **)&g_ps.ubo_map) != VK_SUCCESS) {
        return false;
    }
    for (unsigned i = 0; i < 256; i++) {
        g_ps.ramp[0][i] = g_ps.ramp[1][i] = g_ps.ramp[2][i] = (uint8_t)i;
        g_ps.base[0][i] = g_ps.base[1][i] = g_ps.base[2][i] = (uint8_t)i;
    }
    g_ps.cal = 0;
    g_ps.sat = 1.0f;
    for (unsigned i = 0; i < PS_FRAMES; i++) {
        PsFrame *f = &g_ps.fr[i];
        VkCommandPoolCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                                        .queueFamilyIndex = g_hvk.qfam };
        VkSemaphoreCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkDescriptorSetLayout l[PS_SETS];
        for (unsigned k = 0; k < PS_SETS; k++) {
            l[k] = g_ps.dsl;
        }
        VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                            .descriptorPool = g_ps.dp, .descriptorSetCount = PS_SETS,
                                            .pSetLayouts = l };
        if (T.vkCreateCommandPool(g_hvk.dev, &cpi, NULL, &f->pool) != VK_SUCCESS ||
            T.vkCreateSemaphore(g_hvk.dev, &si, NULL, &f->acquired) != VK_SUCCESS ||
            T.vkAllocateDescriptorSets(g_hvk.dev, &dai, f->set) != VK_SUCCESS) {
            return false;
        }
        VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                           .commandPool = f->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                           .commandBufferCount = 1 };
        if (T.vkAllocateCommandBuffers(g_hvk.dev, &ai, &f->cb) != VK_SUCCESS) {
            return false;
        }
        f->ramp_stale = true;
    }
    g_ps.vs = module(HLE_SHADER_VERTEX, k_vs, "");
    static const char *const body[P_COUNT] = { k_fs_bilinear, k_fs_area, k_fs_rcas, k_fs_crt, k_fs_osd,
                                               k_fs_kdown, k_fs_kup, k_fs_fxaa, k_fs_easu, k_fs_down,
                                               k_fs_slin };
    for (unsigned i = 0; i < P_COUNT; i++) {
        g_ps.fs[i] = module(HLE_SHADER_FRAGMENT, k_fs_head, body[i]);
    }
    g_ps.pipe[P_FXAA] = pipeline(g_ps.fs[P_FXAA], VK_FORMAT_R8G8B8A8_UNORM);
    g_ps.pipe[P_EASU] = pipeline(g_ps.fs[P_EASU], VK_FORMAT_R8G8B8A8_UNORM);
    g_ps.pipe[P_DOWN] = pipeline(g_ps.fs[P_DOWN], VK_FORMAT_R8G8B8A8_UNORM);
    g_ps.pipe[P_SLIN] = pipeline(g_ps.fs[P_SLIN], VK_FORMAT_R8G8B8A8_UNORM);
    hle_log("xbased-hle-back", "present: ready (shaders: bilinear %d, averaging %d, FSR %d, FXAA %d)",
            g_ps.fs[P_BILINEAR] != VK_NULL_HANDLE, g_ps.fs[P_AREA] != VK_NULL_HANDLE,
            g_ps.fs[P_RCAS] != VK_NULL_HANDLE && g_ps.pipe[P_EASU] != VK_NULL_HANDLE,
            g_ps.pipe[P_FXAA] != VK_NULL_HANDLE);
    return g_ps.fs[P_BILINEAR] != VK_NULL_HANDLE;
}

/* Presents with an instant to go to the display at, their passes with the GPU
 * (hle_present_at) */
#define HELD_MOST 16
static struct { uint64_t at, id; uint32_t idx; } g_held[HELD_MOST];
static unsigned g_nheld;
static uint64_t g_at, g_sent;
#define CALLS_KEPT 16
static struct { uint64_t end, took; } g_call[CALLS_KEPT];   /* the driver's last calls (hle_present_calls) */
static uint64_t g_calls;
/* The presents' numbers, which grow from one swapchain to the next: the last
 * one's, the last handed over's, and the swapchain's first */
static uint64_t g_pid, g_out, g_pid_first;
#define PW_KEPT 32                      /* the last ones: */
static uint64_t g_pvalue[PW_KEPT];      /* their passes on the GPU (the timeline's), by number */
static VkResult hand_over(uint32_t idx, uint64_t id);

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- an image Windows doesn't give back ----
 * A window that covers the screen is shown straight from its images, and at
 * times Windows never lets go of one it showed so. A later picture's pass
 * waits on the GPU to draw into that image, and all that goes to the one
 * queue after it waits as well: a game stayed frozen before its first
 * picture, once in 20 starts on a Radeon 890M with the CPU busy building
 * shaders. It lasted until something had the window composed, as Windows does
 * with one it takes for hung. So a pass kept waiting so long, or a picture
 * with no image to go in, has it composed: nearly opaque (254 of 255, at 255
 * the image stays taken), till the pictures have gone on for a moment. */
#define LATE_NS 200000000ll             /* (a queue of three pictures at 24 Hz: 125 ms) */
#define AHEAD_KEPT 8
static uint64_t g_ahead[AHEAD_KEPT];    /* the game's work ahead of each submit in the queue (hle_tl_submitted) */
static int64_t g_late;                  /* that done, and still no image, since then (0: none is late) */
static int64_t g_composed;              /* the window composed since then (0: it isn't) */

static void window_composed(bool on)
{
#if defined(_WIN32) && !defined(XBASED_UWP)
    if (g_ps.win && on != (g_composed != 0)) {
        const HWND h = (HWND)g_ps.win->hwnd;
        const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        SetWindowLongPtrW(h, GWL_EXSTYLE, on ? ex | WS_EX_LAYERED : ex & ~(LONG_PTR)WS_EX_LAYERED);
        if (on) {
            SetLayeredWindowAttributes(h, 0, 254, LWA_ALPHA);
        }
        g_composed = on ? hle_now_ns() : 0;
    }
#else
    (void)on;
#endif
}

/* A wait for the submit v, or for an image after it, ran out */
static void image_late(uint64_t v)
{
    static int64_t s_next;
    const int64_t now = hle_now_ns();
    if (hle_tl_completed() < g_ahead[v % AHEAD_KEPT]) {
        g_late = 0;                     /* the GPU still at the game's work */
    } else if (!g_late) {
        g_late = now;
        s_next = now + LATE_NS;
    } else if (now > s_next) {
        /* to no avail (a display that is off gives none back either): taken
         * back, and tried again, ever more seldom */
        window_composed(!g_composed);
        s_next = now + (g_composed ? 2 * LATE_NS : MIN(now - g_late, 10000000000ll));
    }
}

/* Another image taken */
static void image_came(void)
{
    const int64_t now = hle_now_ns();
    if (g_late && now - g_late > LATE_NS) {
        HLE_RUN_STATIC(unsigned, said, 0);
        if (said++ < 8) {
            hle_log("xbased-hle-back", "present: one of the window's images not given back for %.0f ms%s",
                    (double)(now - g_late) / 1e6, g_composed ? ", till the window was composed" : "");
        }
    }
    g_late = 0;
    if (g_composed && now - g_composed > LATE_NS) {
        window_composed(false);
    }
}

/* The presenter's submits up to v done, for up to ns */
static VkResult wait_passes(uint64_t v, uint64_t ns)
{
    const int64_t t0 = hle_now_ns();
    VkResult r;
    while ((r = hle_tl_sem_wait(g_ps.tl, v, MIN(ns, 50000000ull))) == VK_TIMEOUT &&
           (uint64_t)(hle_now_ns() - t0) < ns) {
        image_late(v);
    }
    return r;
}

/* The presents go by a queue of their own (vkdev.c), this thread's alone */
static bool own_queue(void)
{
    return g_hvk.present != g_hvk.queue;
}

/* Every submit of the presenter's done (the timeline), and with the queue
 * idle its presents' waits too: what a swapchain or image being replaced
 * may still be used by. */
static void idle(void)
{
    g_nheld = 0;                        /* (their swapchain goes with them) */
    if (hle_vk_lost()) {
        return;                         /* nothing runs on it any more */
    }
    VkResult r;
    do {
        r = wait_passes(g_ps.submitted, 2000000000ull);
    } while (r == VK_TIMEOUT && !hle_vk_lost());
    hle_vk_check(r, "vkWaitSemaphores (present)");
    if (own_queue()) {
        r = T.vkQueueWaitIdle(g_hvk.present);   /* (this thread's alone) */
    } else {
        hle_vk_queue_lock();
        r = T.vkQueueWaitIdle(g_hvk.queue);
        hle_vk_queue_unlock();
    }
    hle_vk_check(r, "vkQueueWaitIdle (present)");
}

#ifdef PRESENT_WAIT
/* Which pictures have been on the display, asked of the driver: each present
 * has a number, which grows from one swapchain to the next. */
static VkResult wait_present(VkSwapchainKHR sc, uint64_t id, uint64_t ns)
{
    if (g_hvk.caps.present_wait == 1) {
        return T.vkWaitForPresentKHR(g_hvk.dev, sc, id, ns);
    }
    const VkPresentWait2InfoKHR wi = { .sType = VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR, .presentId = id, .timeout = ns };
    return g_ps.wait2(g_hvk.dev, sc, &wi);
}

/* The last refresh of the display's (hle_present_refreshed; 0: none told) */
static uint64_t g_refresh_ns;

/* Whether the refreshes say when a present goes on the display (wait_refresh),
 * the driver no word of it */
static bool by_refresh(void)
{
    return !g_hvk.caps.present_wait;
}

/* Whether it's known: not without either */
static bool on_known(void)
{
    const uint64_t at = __atomic_load_n(&g_refresh_ns, __ATOMIC_ACQUIRE);
    return !by_refresh() || (at && mono_ns() < at + 500000000ull);
}

/* The second version asks for them as the swapchain is made, where the
 * window's surface has them */
static VkSwapchainCreateFlagsKHR present_wait_flags(void)
{
    if (g_hvk.caps.present_wait != 2) {
        return 0;
    }
    VkSurfaceCapabilitiesPresentId2KHR ci = { .sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR };
    VkSurfaceCapabilitiesPresentWait2KHR cw = { .sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_WAIT_2_KHR,
                                                .pNext = &ci };
    VkSurfaceCapabilities2KHR c2 = { .sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR, .pNext = &cw };
    const VkPhysicalDeviceSurfaceInfo2KHR si = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR,
                                                 .surface = g_ps.surf };
    g_ps.wait2 = (PFN_vkWaitForPresent2KHR)vkGetDeviceProcAddr(g_hvk.dev, "vkWaitForPresent2KHR");
    if (!g_ps.wait2 || !vkGetPhysicalDeviceSurfaceCapabilities2KHR ||
        vkGetPhysicalDeviceSurfaceCapabilities2KHR(g_hvk.phys, &si, &c2) != VK_SUCCESS ||
        !ci.presentId2Supported || !cw.presentWait2Supported) {
        g_hvk.caps.present_wait = 0;
        return 0;
    }
    return VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR | VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
}

/* ---- when a present went on the display ----
 * A thread waits for them, one at a time, for the caller that sends one for
 * each refresh (hle_present_on) or for the vblank.
 *
 * The caller's: every one, in turn. Asked for the pictures alone, or from two
 * threads at once, AMD's driver told of one only as the next went on.
 *
 * The vblank's, on Linux: the display's vsyncs, as the presents' completions
 * have them. The vblank kept to none there and ran on the console's clock
 * (59.94 Hz) beside the display's (60 Hz on most): every 17 s a frame was
 * shown twice, and as the two clocks passed each other the frames' presents
 * fell around the vsync for seconds at a time, shown for one refresh or two
 * in turn (Tony Hawk's Pro Skater 3 juddering now and then at 60 fps, #645).
 * Windows has the compositor's (app/vsync.c), the Xbox its display output's.
 * With V-Sync on, each present goes on screen at a vsync: the thread waits
 * for the newest and hands the instant it went on to the vblank
 * (hle_host_display_vsync), which keeps to them when a frame is a whole
 * number of their refreshes (native/dev/nv2a.c). On a 60 Hz FIFO display
 * simulated beside the presents, running free left 4 refreshes a minute with
 * no new frame and spells of a frame behind (Pro Skater 3 at 60 fps); kept to
 * them, none at 60 fps and none at 30 (Warrior Within, each frame two
 * refreshes). */
static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool started;
    VkSwapchainKHR sc;          /* the swapchain whose presents are waited for (none: no waits) */
    uint64_t id, done;          /* its newest present; the last waited for */
    uint64_t on[PW_KEPT];       /* when each went on (0: not known), by its number */
    bool vblank;                /* the vblank's: only the newest */
    VkSwapchainKHR busy;        /* the one a wait is on now */
} g_pw = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

#define PW_WAIT_NS 50000000ull  /* a wait's longest: a swapchain made again waits that long at most */

/* The instant so long from now, as a condition's wait takes it */
static struct timespec in_ns(uint64_t ns)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ns += (uint64_t)ts.tv_nsec;
    ts.tv_sec += (time_t)(ns / 1000000000ull);
    ts.tv_nsec = (long)(ns % 1000000000ull);
    return ts;
}

/* The same without the driver's word (none from AMD's for an RX 5500 XT and a
 * Ryzen 5600H's Vega, nor from Intel's for its UHD ones): with V-Sync on one
 * present goes on at each of the display's refreshes, in turn, so this one
 * does at the first that begins once the GPU is done with it and the one
 * before it is on. Beside the driver's word, on a Radeon 890M at 120 Hz with a
 * variable refresh rate, that was so for all but 5 of 5149 presents. For those
 * a refresh went by with the present there (every 20 s or so). Not known here,
 * it leaves one more ahead of the display than thought, till a picture comes
 * late or the window's images run out, which puts the GPU's end of the next one
 * a refresh later: shown as evenly, a refresh later meanwhile. */
#define REFRESH_ROOM 300000ull  /* from the GPU's end to the display, at the least */
static VkResult wait_refresh(VkSwapchainKHR sc, uint64_t id, uint64_t *at)
{
    const VkResult r = hle_tl_sem_wait(g_ps.tl, __atomic_load_n(&g_pvalue[id % PW_KEPT], __ATOMIC_ACQUIRE), PW_WAIT_NS);
    if (r != VK_SUCCESS) {
        return r;
    }
    const uint64_t from = mono_ns() + REFRESH_ROOM;
    const struct timespec till = in_ns(PW_WAIT_NS);
    pthread_mutex_lock(&g_pw.mu);
    while (g_pw.sc == sc && g_refresh_ns < from && pthread_cond_timedwait(&g_pw.cv, &g_pw.mu, &till) == 0) {
    }
    *at = g_refresh_ns;
    pthread_mutex_unlock(&g_pw.mu);
    return *at >= from ? VK_SUCCESS : VK_TIMEOUT;
}

static void *pw_thread(void *arg)
{
    (void)arg;
    unsigned fed = 0;
    for (;;) {
        pthread_mutex_lock(&g_pw.mu);
        while (!g_pw.sc || g_pw.done >= g_pw.id) {
            pthread_cond_wait(&g_pw.cv, &g_pw.mu);
        }
        const VkSwapchainKHR sc = g_pw.sc;
        const bool vblank = g_pw.vblank;
        const uint64_t id = vblank ? g_pw.id : g_pw.done + 1;
        g_pw.busy = sc;
        pthread_mutex_unlock(&g_pw.mu);
        uint64_t now = 0;
        const VkResult r = by_refresh() ? wait_refresh(sc, id, &now) : wait_present(sc, id, PW_WAIT_NS);
        now = now ? now : mono_ns();
        pthread_mutex_lock(&g_pw.mu);
        g_pw.busy = VK_NULL_HANDLE;
        const bool same = g_pw.sc == sc;
        if (same && r != VK_TIMEOUT && (vblank || id > g_pw.done)) {
            g_pw.done = id;             /* (an error: that one left out) */
            g_pw.on[id % PW_KEPT] = r == VK_SUCCESS ? now : 0;
        }
        pthread_cond_broadcast(&g_pw.cv);
        pthread_mutex_unlock(&g_pw.mu);
        if (same && vblank && r == VK_SUCCESS) {
            hle_host_display_vsync(now);
            if (!fed++) {
                hle_log("xbased-hle-back", "present: the display's vsyncs from the presents (present wait), "
                        "for the vblank");
            }
        }
    }
    return NULL;
}

/* The present id, handed over: to wait for */
static void pw_ask(uint64_t id, bool vblank)
{
    pthread_mutex_lock(&g_pw.mu);
    if (!g_pw.started) {
        pthread_t t;
        if (pthread_create(&t, NULL, pw_thread, NULL) != 0) {
            pthread_mutex_unlock(&g_pw.mu);
            return;
        }
        g_pw.started = true;
        pthread_detach(t);
    }
    if (g_pw.sc != g_ps.sc || (g_pw.vblank && !vblank)) {
        g_pw.sc = g_ps.sc;
        g_pw.done = id - 1;
    }
    g_pw.id = id;
    g_pw.vblank = vblank;
    /* By the refreshes, each told of takes one: behind by more than there can
     * be ahead of the display (each has an image of the window's), it would
     * be so for good. */
    while (by_refresh() && g_pw.done + g_ps.nimg <= id) {
        g_pw.on[++g_pw.done % PW_KEPT] = 0;
    }
    pthread_cond_broadcast(&g_pw.cv);
    pthread_mutex_unlock(&g_pw.mu);
}

/* sc about to go: no wait on it from now (one on it now ends first) */
static void pw_forget(VkSwapchainKHR sc)
{
    if (!sc) {
        return;
    }
    pthread_mutex_lock(&g_pw.mu);
    if (g_pw.sc == sc) {
        g_pw.sc = VK_NULL_HANDLE;
        g_pw.id = g_pw.done = 0;
    }
    while (g_pw.busy == sc) {
        pthread_cond_wait(&g_pw.cv, &g_pw.mu);
    }
    pthread_mutex_unlock(&g_pw.mu);
}

/* Till the present before the last is on the display: no more ahead of it than three images let there be, however many
 * there are for the caller that sends one for each refresh. A menu's pictures, made as fast as there are images, would
 * come so much later with five. */
static void pw_keep_up(void)
{
    static unsigned s_deaf;             /* the swapchain whose driver doesn't tell in time: left alone */
    if (g_ps.repeats || !g_ps.vmode || g_ps.nimg <= PS_IMAGES || g_pid <= g_pid_first || s_deaf == g_ps.chain) {
        return;
    }
    const struct timespec ts = in_ns(2 * PW_WAIT_NS);
    pthread_mutex_lock(&g_pw.mu);
    while (g_pw.sc == g_ps.sc && g_pw.done < g_pid - 1) {
        if (pthread_cond_timedwait(&g_pw.cv, &g_pw.mu, &ts) != 0) {
            s_deaf = g_ps.chain;
            break;
        }
    }
    pthread_mutex_unlock(&g_pw.mu);
}
#else
static void pw_forget(VkSwapchainKHR sc)
{
    (void)sc;
}

static void pw_keep_up(void)
{
}
#endif

static void drop_images(void)
{
    for (uint32_t i = 0; i < g_ps.nimg; i++) {
        T.vkDestroyImageView(g_hvk.dev, g_ps.view[i], NULL);
        T.vkDestroySemaphore(g_hvk.dev, g_ps.drawn[i], NULL);
    }
    g_free(g_ps.img);
    g_free(g_ps.view);
    g_free(g_ps.drawn);
    g_ps.img = NULL;
    g_ps.view = NULL;
    g_ps.drawn = NULL;
    g_ps.nimg = 0;
}

/* f's image never went to the display: its submit or its present was refused (the GPU's memory full), which leaves the
 * image taken. With all of them so, there would be none for any later picture, the game's nor the menu's: another
 * swapchain at the next one instead. */
static void image_kept(PsFrame *f)
{
    g_ps.stale = true;
    if (f) {
        f->refused = true;              /* (its semaphore signalled, no submit to wait on it: another too) */
    }
}

/* The window gone, or another: its swapchain and surface go. */
static void drop_window(void)
{
    g_ps.shown = false;
    if (g_ps.sc || g_ps.surf) {
        idle();
    }
    window_composed(false);
    drop_images();
    if (g_ps.sc) {
        pw_forget(g_ps.sc);
        T.vkDestroySwapchainKHR(g_hvk.dev, g_ps.sc, NULL);
        g_ps.sc = VK_NULL_HANDLE;
    }
    if (g_ps.surf) {
        vkDestroySurfaceKHR(g_hvk.inst, g_ps.surf, NULL);
        g_ps.surf = VK_NULL_HANDLE;
    }
    g_ps.win = NULL;
}

static int g_vsync;                 /* hle_present_set_vsync */
static uint32_t vsync_now(void);

static bool make_swapchain(uint32_t w, uint32_t h, uint32_t top)
{
    VkSurfaceCapabilitiesKHR caps;
    VkBool32 ok = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(g_hvk.phys, g_hvk.qfam, g_ps.surf, &ok);
    if (!ok || vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_hvk.phys, g_ps.surf, &caps) != VK_SUCCESS) {
        hle_log("xbased-hle-back", "present: the window's surface can't be presented to");
        return false;
    }
    if (!caps.maxImageExtent.width || !caps.maxImageExtent.height) {
        return false;       /* (minimized: it has no size, and a swapchain needs one) */
    }
    VkSurfaceFormatKHR fmts[32];
    uint32_t nf = 32;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_hvk.phys, g_ps.surf, &nf, fmts);
    /* plain 8-bit UNORM: the frame's values go out as they are (an sRGB
     * format would encode them again) */
    VkSurfaceFormatKHR fmt = nf ? fmts[0] : (VkSurfaceFormatKHR){ VK_FORMAT_R8G8B8A8_UNORM, 0 };
    for (int pass = 0; pass < 2; pass++) {
        const VkFormat want = pass ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
        for (uint32_t i = 0; i < nf; i++) {
            if (fmts[i].format == want && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                fmt = fmts[i];
                pass = 2;
                break;
            }
        }
    }
    /* A driver may make more images than asked for, so the arrays are sized
     * from what the swapchain reports. */
    uint32_t n = MAX(MAX(caps.minImageCount, PS_IMAGES), g_ps.want_imgs);
#ifdef PRESENT_WAIT
    if (on_known() && vsync_now()) {
        /* what a present for each refresh takes up to 165 Hz (hle_present_set_repeats), from the first one on:
         * another swapchain as the first game starts could be seen */
        n = MAX(n, 6u);
    }
#endif
    g_ps.most_imgs = caps.maxImageCount ? caps.maxImageCount : ~0u;
    if (caps.maxImageCount) {
        n = MIN(n, caps.maxImageCount);
    }
    VkSurfaceTransformFlagBitsKHR tf = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
#ifdef PS_TURNS
    /* the panel's orientation now (ps_rect) */
    static const VkSurfaceTransformFlagBitsKHR k_turns[4] = {
        VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR,
        VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR, VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR };
    g_turn = 0;
    for (unsigned i = 0; i < 4 && !g_tube_on; i++) {
        if (caps.currentTransform == k_turns[i] && (caps.supportedTransforms & k_turns[i])) {
            g_turn = i;
        }
    }
    tf = k_turns[g_turn];
    g_ps.tube = g_tube_on;
#endif
    /* (elsewhere the window's: no surface transform, the compositor's own) */
    g_ps.follows = caps.currentTransform == tf;
    g_ps.wsize = (VkExtent2D){ w, h };
    g_ps.top = top;
    h += top;
#ifdef PS_TURNS
    if (g_turn & 1) {
        const uint32_t t = w;   /* a quarter turn: the panel's width is the window's height */
        w = h;
        h = t;
    }
#endif
    w = MIN(MAX(w, caps.minImageExtent.width), caps.maxImageExtent.width);
    h = MIN(MAX(h, caps.minImageExtent.height), caps.maxImageExtent.height);
    if (hle_quirk(HLE_QUIRK_SWAP_W32) && (w & ~31u) >= MAX(caps.minImageExtent.width, 32u)) {
        w &= ~31u;                      /* older PowerVR drivers (quirks.h) */
    }
    VkCompositeAlphaFlagBitsKHR ca = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                                         ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                         : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    VkPresentModeKHR pm = VK_PRESENT_MODE_FIFO_KHR;
    const uint32_t vm = vsync_now();
#ifdef XBASED_UWP
    const bool newest = true;   /* the Xbox's V-Sync, below */
#else
    const bool newest = false;
#endif
    if (vm != 1 || newest) {
        uint32_t nm = 0;
        VkPresentModeKHR modes[16];
        if (vkGetPhysicalDeviceSurfacePresentModesKHR(g_hvk.phys, g_ps.surf, &nm, NULL) == VK_SUCCESS) {
            nm = MIN(nm, 16u);
            vkGetPhysicalDeviceSurfacePresentModesKHR(g_hvk.phys, g_ps.surf, &nm, modes);
        }
        for (uint32_t i = 0; i < nm; i++) {
            if (vm == 1) {
                /* The Xbox: MAILBOX, the newest picture at each vsync,
                 * whole (DXGI's interval 0 without its tearing flag). The
                 * vblank lock (native/app/vsync.c) is the one clock: it
                 * times each frame midway through a refresh, and nothing
                 * here waits for a vsync. FIFO waited: a second present in
                 * one refresh (a frame late for its vsync, the overlay's)
                 * held the presenter until the vsync, and at 60 fps every
                 * frame after it was a refresh late. */
                pm = modes[i] == VK_PRESENT_MODE_MAILBOX_KHR ? modes[i] : pm;
            } else if (vm == 2) {
                /* adaptive: FIFO, an image late for its vblank shown at once (FIFO where there's none) */
                pm = modes[i] == VK_PRESENT_MODE_FIFO_RELAXED_KHR ? modes[i] : pm;
            } else if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) {
                pm = modes[i];
            } else if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR && pm == VK_PRESENT_MODE_FIFO_KHR) {
                pm = modes[i];
            }
        }
    }
    g_ps.vmode = vm;
    VkSwapchainKHR old = g_ps.sc;
    if (old) {
        idle();
        pw_forget(old);         /* (AMD's driver lets it go as the new one is made) */
#ifdef XBASED_UWP
        /* a CoreWindow takes one swapchain at a time (DXGI's): the old one
         * gone before the new one is made */
        drop_images();
        T.vkDestroySwapchainKHR(g_hvk.dev, old, NULL);
        old = g_ps.sc = VK_NULL_HANDLE;
#endif
    }
    for (unsigned i = 0; i < PS_FRAMES; i++) {
        PsFrame *f = &g_ps.fr[i];
        const VkSemaphoreCreateInfo si = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkSemaphore another;
        if (f->refused && T.vkCreateSemaphore(g_hvk.dev, &si, NULL, &another) == VK_SUCCESS) {
            T.vkDestroySemaphore(g_hvk.dev, f->acquired, NULL);
            f->acquired = another;
            f->refused = false;
        }
    }
    g_ps.shot_can = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_ps.surf,
        .minImageCount = n, .imageFormat = fmt.format, .imageColorSpace = fmt.colorSpace,
        .imageExtent = { w, h }, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                      (g_ps.shot_can ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = tf, .compositeAlpha = ca,
        .presentMode = pm, .clipped = VK_TRUE, .oldSwapchain = old };
#ifdef PRESENT_WAIT
    ci.flags = present_wait_flags();
    g_pid_first = g_pid + 1;
#endif
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    VkResult r = T.vkCreateSwapchainKHR(g_hvk.dev, &ci, NULL, &sc);
    drop_images();
    if (old) {
        T.vkDestroySwapchainKHR(g_hvk.dev, old, NULL);
    }
    g_ps.sc = sc;
    if (r != VK_SUCCESS) {
        g_ps.sc = VK_NULL_HANDLE;
        hle_log("xbased-hle-back", "present: vkCreateSwapchainKHR %ux%u: %d", w, h, r);
        return false;
    }
    static VkPresentModeKHR s_told = (VkPresentModeKHR)-1;
    if (pm != s_told) {
        s_told = pm;
        hle_log("xbased-hle-back", "present: V-Sync %s%s",
                pm == VK_PRESENT_MODE_FIFO_KHR                ? "on"
                : pm == VK_PRESENT_MODE_FIFO_RELAXED_KHR      ? "adaptive (FIFO relaxed)"
                : pm == VK_PRESENT_MODE_IMMEDIATE_KHR         ? "off (immediate)"
                : vm == 1                                     ? "on (mailbox)"
                                                              : "off (mailbox)",
                vm == 2 && pm == VK_PRESENT_MODE_FIFO_KHR ? " (adaptive: the surface has no FIFO relaxed)" : "");
    }
    uint32_t ni = 0;
    VkResult ri = T.vkGetSwapchainImagesKHR(g_hvk.dev, sc, &ni, NULL);
    VkImage *imgs = ri == VK_SUCCESS && ni ? g_new0(VkImage, ni) : NULL;
    if (imgs) {
        ri = T.vkGetSwapchainImagesKHR(g_hvk.dev, sc, &ni, imgs);
    }
    if (!imgs || ri != VK_SUCCESS) {
        hle_log("xbased-hle-back", "present: the swapchain's %u images: %d", ni, ri);
        g_free(imgs);
        pw_forget(sc);
        T.vkDestroySwapchainKHR(g_hvk.dev, sc, NULL);
        g_ps.sc = VK_NULL_HANDLE;
        return false;
    }
    g_ps.img = imgs;
    g_ps.view = g_new0(VkImageView, ni);
    g_ps.drawn = g_new0(VkSemaphore, ni);
    for (uint32_t i = 0; i < ni; i++) {
        VkImageViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_ps.img[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt.format,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
        T.vkCreateImageView(g_hvk.dev, &vci, NULL, &g_ps.view[i]);
        const VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        T.vkCreateSemaphore(g_hvk.dev, &sci, NULL, &g_ps.drawn[i]);
    }
    g_ps.nimg = ni;
    g_ps.chain++;
    g_ps.ext = (VkExtent2D){ w, h };
#ifdef PS_TURNS
    if (g_turn & 1) {
        g_ps.ext = (VkExtent2D){ h, w };    /* (the window's orientation) */
    }
#endif
    g_ps.stale = false;
    if (fmt.format != g_ps.pipe_fmt) {
        for (unsigned i = 0; i < P_FXAA; i++) {
            if (g_ps.pipe[i]) {
                T.vkDestroyPipeline(g_hvk.dev, g_ps.pipe[i], NULL);
            }
            g_ps.pipe[i] = pipeline(g_ps.fs[i], fmt.format);
        }
        g_ps.pipe_fmt = fmt.format;
    }
    g_ps.fmt = fmt.format;
#ifdef PS_TURNS
    hle_log("xbased-hle-back", "present: swapchain %ux%u (the window %ux%u, turned %u degrees), %u images, format %d",
            w, h, g_ps.wsize.width, g_ps.wsize.height, g_turn * 90, ni, fmt.format);
#else
    hle_log("xbased-hle-back", "present: swapchain %ux%u (the window %ux%u), %u images, format %d", w, h,
            g_ps.wsize.width, g_ps.wsize.height, ni, fmt.format);
#endif
    return g_ps.pipe[P_BILINEAR] != VK_NULL_HANDLE;
}

/* ---- each refresh ---- */

static bool wait_value(uint64_t v)
{
    const VkResult r = wait_passes(v, 1000000000ull);
    if (r == VK_ERROR_DEVICE_LOST) {
        hle_vk_lose(r, "vkWaitSemaphores (present)");
    }
    return r == VK_SUCCESS;
}

/* the presenter's calls and waits (statistics) */
static int64_t g_submit_ns, g_present_ns, g_wait_ns, g_acquire_ns;

static void lose_window(void)
{
    g_ps.lost_ns = hle_now_ns();
    drop_window();
}

static int g_crt;   /* the CRT filter's kind, 0 none */
/* its look (hle_present_set_crt_look): as asked for (any thread, under its
 * lock), the window's thread's copy in the ramp buffer, bumped at each */
static pthread_mutex_t g_look_lock = PTHREAD_MUTEX_INITIALIZER;
static float g_look_want[4] = { 0.65f, 0.22f, 0.06f, 1.0f }, g_look[4] = { 0.65f, 0.22f, 0.06f, 1.0f };
static uint32_t g_look_serial;
static float g_osd; /* the frame rate shown, 0 none */
static bool g_osd_ff; /* fast forward's sign shown */

static HleFit g_fit = HLE_FIT_WINDOW;   /* where the last refresh put the frame */

void hle_present_frame_rect(float r[4])
{
    memcpy(r, g_fit.frame, sizeof(g_fit.frame));
}

void hle_present_frame_sight(float r[4])
{
    memcpy(r, g_fit.sight, sizeof(g_fit.sight));
}

void hle_present_set_osd(float fps)
{
    g_osd = fps;
}

/* hle_present_set_calib's, packed (a byte each, the values +50): 0 Original */
static uint64_t g_cal;

static uint64_t cal_pack(const HleCalib *c)
{
    if (hle_calib_original(c)) {
        return 0;
    }
    return (uint64_t)(c->limited ? 1 : 0) | (uint64_t)(hle_calib_clamp(c->bright) + 50) << 8 |
           (uint64_t)(hle_calib_clamp(c->contrast) + 50) << 16 | (uint64_t)(hle_calib_clamp(c->sat) + 50) << 24 |
           (uint64_t)(hle_calib_clamp(c->gamma) + 50) << 32;
}

static HleCalib cal_unpack(uint64_t v)
{
    HleCalib c = {0};
    if (v) {
        c.limited = (int)(v & 1);
        c.bright = (int)(v >> 8 & 0xFF) - 50;
        c.contrast = (int)(v >> 16 & 0xFF) - 50;
        c.sat = (int)(v >> 24 & 0xFF) - 50;
        c.gamma = (int)(v >> 32 & 0xFF) - 50;
    }
    return c;
}

void hle_present_set_calib(const HleCalib *c)
{
    __atomic_store_n(&g_cal, c ? cal_pack(c) : 0, __ATOMIC_RELAXED);
}

void hle_present_set_ff(bool on)
{
    g_osd_ff = on;
}

/* V-Sync: on (FIFO, the default), or off for whoever likes tearing
 * (IMMEDIATE, else MAILBOX, else FIFO: what the surface has), or adaptive
 * (#554: FIFO RELAXED, the frame's presenter its own way). A change makes
 * the swapchain again at the next frame. The emulated display's 60 Hz
 * paces the frames either way (present.c).
 * The Xbox: always on, as MAILBOX (make_swapchain). Off, its presents cut
 * the picture where they fell (#610: a line across I-Ninja and Jet Set
 * Radio Future, midway down, where the vblank lock puts them). */
static int g_vsync = 1;

void hle_present_set_vsync(int mode)
{
#ifdef XBASED_UWP
    mode = 1;
#endif
    /* (hle_present_begin makes the swapchain again when it was made for
     * another: set and set back before it looks, it stays) */
    g_vsync = mode < 0 || mode > 2 ? 1 : mode;
}

/* The console's lines that make one of the filter's: 1, but for a high
 * definition picture's, which are too thin for one each in the window's px
 * (a TV of the time showed no more than 576) */
static float crt_group(float lines, float px)
{
    return lines > 600.0f && px > 0.0f ? ceilf(2.2f * lines / px) : 1.0f;
}

void hle_present_set_crt(int kind)
{
    g_crt = kind < 0 ? 0 : kind > 3 ? 3 : kind;
}

void hle_present_set_crt_look(const float look[4])
{
    static const float hi[4] = { 1.0f, 1.0f, 0.1f, 1.0f };
    pthread_mutex_lock(&g_look_lock);
    for (unsigned i = 0; i < 4; i++) {
        g_look_want[i] = look[i] < 0.0f ? 0.0f : look[i] > hi[i] ? hi[i] : look[i];
    }
    pthread_mutex_unlock(&g_look_lock);
}

/* ---- RetroArch slang presets (vk/slang.h) ---- */

enum { SL_SIG, SL_TUBE, SL_N };     /* the video signal's preset, then the tube's */

/* The presets asked for (any thread), built on a thread of their own and
 * taken up by the window's thread at its next refresh: under lock, but run,
 * have and the images (the window's thread's). */
static struct {
    pthread_mutex_t lock;
    char want[SL_N][512];       /* "" none */
    uint32_t want_gen, have_gen;
    /* the builder's: what it was given (make: a slot to build again) and
     * what came of it (done) */
    bool building, done;
    char job[SL_N][512];
    bool make[SL_N];
    uint32_t job_gen;
    HleSlang *ready[SL_N];
    char why[SL_N][256];
    /* hle_present_presets_state's */
    int state;
    char state_why[300];
    uint32_t seq;
    /* the window's thread's: the chains running and what they were made of */
    HleSlang *run[SL_N];
    char have[SL_N][512];
    /* their parameters (hle_present_set_preset_params): asked for, under
     * lock; those each chain running has (fresh: a new one, none yet) */
    char want_par[SL_N][4096];
    uint32_t par_gen, par_have;
    char have_par[SL_N][4096];
    bool fresh[SL_N];
    uint32_t nsub;              /* the refreshes a frame (hle_present_set_subframes) */
    uint32_t sub, cur_nsub;     /* this refresh's subframe, of */
    uint64_t sub_serial;        /* the frame the first was of */
    int64_t scan_at;            /* the vblank the frame's last scan is of (sl_late_at) */
    bool sub_moved;             /* this refresh's subframe not the one before's again */
    PsImg in, mid;              /* the console's lines through the ramp; the signal's at the place's width */
    uint64_t frames;            /* frames shown through them (the shaders' FrameCount) */
} g_sl = { .lock = PTHREAD_MUTEX_INITIALIZER, .nsub = 1, .sub = 1, .cur_nsub = 1 };

void hle_present_set_presets(const char *sig, const char *crt)
{
    const char *p[SL_N] = { sig ? sig : "", crt ? crt : "" };
    pthread_mutex_lock(&g_sl.lock);
    bool changed = false;
    for (unsigned i = 0; i < SL_N; i++) {
        if (strcmp(g_sl.want[i], p[i]) != 0) {
            snprintf(g_sl.want[i], sizeof(g_sl.want[i]), "%s", p[i]);
            changed = true;
        }
    }
    if (changed) {
        g_sl.want_gen++;
        if (g_sl.state < 0) {
            g_sl.state = 0;     /* a new ask: its outcome to come */
        }
    }
    pthread_mutex_unlock(&g_sl.lock);
}

void hle_present_set_preset_params(const char *sig, const char *crt)
{
    const char *p[SL_N] = { sig ? sig : "", crt ? crt : "" };
    pthread_mutex_lock(&g_sl.lock);
    for (unsigned i = 0; i < SL_N; i++) {
        if (strcmp(g_sl.want_par[i], p[i]) != 0) {
            snprintf(g_sl.want_par[i], sizeof(g_sl.want_par[i]), "%s", p[i]);
            g_sl.par_gen++;
        }
    }
    pthread_mutex_unlock(&g_sl.lock);
}

int hle_present_presets_state(char *why, size_t n, uint32_t *seq)
{
    pthread_mutex_lock(&g_sl.lock);
    const int st = g_sl.state;
    if (why && n) {
        snprintf(why, n, "%s", g_sl.state_why);
    }
    if (seq) {
        *seq = g_sl.seq;
    }
    pthread_mutex_unlock(&g_sl.lock);
    return st;
}

void hle_present_set_subframes(uint32_t n)
{
    __atomic_store_n(&g_sl.nsub, n >= 1 && n <= 8 ? n : 1, __ATOMIC_RELAXED);
}

static uint32_t g_bfi;      /* black frame insertion: the last subframes black (#697) */

/* When a frame's subframes start again with no new frame: SL_SCAN_AFTER
 * past the console's next vblank after the one its last scan was of, as a
 * tube scans each field whatever the game draws (#731). Timed by the
 * frames that came instead, a refresh after the next one was due, a 30 fps
 * game's frames were scanned once, every other vblank: black frames lit
 * one refresh in eight at 240 Hz (Halo 2 at 30 fps, 3 of 4 black), a
 * flicker at 30 Hz, and a frame dropped now and then went dark for a
 * vblank. The moment past the vblank is for its new frame, if one comes:
 * it is made front at it. */
#define SL_SCAN_AFTER 400000
static int64_t sl_vblank_ns(void)
{
    const int64_t f = hle_host_vblank_period_ns();
    return f > 1000000 && f < 100000000 ? f : 16683333;
}

static int64_t sl_late_at(void)
{
    return g_sl.scan_at + sl_vblank_ns() + SL_SCAN_AFTER;
}

/* Each refresh its own picture (the beam simulator's subframes, black
 * frames): one still to come of this frame's, or a frame late. After the
 * last nothing more till the next frame comes, or is late: its picture
 * stays on the screen for the refresh. Drawn at once after the last, as
 * fast as the loop ran (350 a second beside a 240 Hz display), the next
 * frame's first subframe was let go for a later one (the frame process
 * shows the newest it finds: the beam simulator's top of the screen left
 * out of two frames in three), or held the frame's presenting up and put
 * the next frame a refresh late (black frames, one in eight at 240 Hz). */
static bool subframes_left(void)
{
    if (!(g_sl.run[SL_TUBE] || __atomic_load_n(&g_bfi, __ATOMIC_RELAXED)) ||
        __atomic_load_n(&g_sl.nsub, __ATOMIC_RELAXED) <= 1) {
        return false;
    }
    return g_ps.serial != g_sl.sub_serial || g_sl.sub < g_sl.cur_nsub || (int64_t)hle_now_ns() >= sl_late_at();
}

int64_t hle_present_subframes_at(void)
{
    if (!(g_sl.run[SL_TUBE] || __atomic_load_n(&g_bfi, __ATOMIC_RELAXED)) ||
        __atomic_load_n(&g_sl.nsub, __ATOMIC_RELAXED) <= 1 || g_sl.sub < g_sl.cur_nsub) {
        return 0;
    }
    return sl_late_at();
}

void hle_present_set_bfi(uint32_t n)
{
    __atomic_store_n(&g_bfi, n <= 7 ? n : 7, __ATOMIC_RELAXED);
}

/* The V-Sync the pictures go out with: on while subframes run (the beam
 * simulator's, black frames), whatever the setting: each refresh its
 * picture, none torn or skipped. With V-Sync off the beam simulator's went
 * out as fast as they were made, most of a frame's four in one refresh of
 * a 240 Hz display (#731: one refresh in twenty got the next subframe). */
static uint32_t vsync_now(void)
{
    return __atomic_load_n(&g_sl.nsub, __ATOMIC_RELAXED) > 1 &&
                   (g_sl.run[SL_TUBE] || __atomic_load_n(&g_bfi, __ATOMIC_RELAXED))
               ? 1u : (uint32_t)g_vsync;
}

/* This refresh's subframe: the first with a new frame, then on in turn;
 * after the last the same again till a new frame comes, or from the first
 * at the next vblank without one (sl_late_at: a frame shown for two
 * vblanks scanned twice, as a tube does, a pause's on and on). */
static void sl_subframe(void)
{
    const uint32_t n = __atomic_load_n(&g_sl.nsub, __ATOMIC_RELAXED);
    const int64_t now = (int64_t)hle_now_ns();
    bool moved = true;
    if (n <= 1) {
        g_sl.sub = 1;
    } else if (g_ps.serial != g_sl.sub_serial) {
        /* (of its due vblank where it has one near: the vblank it came on) */
        const int64_t due = (int64_t)g_ps.f.due_ns;
        g_sl.sub_serial = g_ps.serial;
        g_sl.sub = 1;
        g_sl.scan_at = due && llabs(now - due) < 50000000 ? due : now;
    } else if (g_sl.sub < n) {
        g_sl.sub++;
    } else if (now >= sl_late_at()) {
        /* scanned again, of the last vblank gone (each vblank's after a stall) */
        const int64_t f = sl_vblank_ns();
        g_sl.scan_at += f * ((now - SL_SCAN_AFTER - g_sl.scan_at) / f);
        g_sl.sub = 1;
    } else {
        moved = false;      /* (an overlay's change before the next frame) */
    }
    g_sl.cur_nsub = n;
    g_sl.sub_moved = moved;
}

/* The builder: each preset of the job made (its shaders compiled, its
 * textures loaded: a while for the larger ones), handed back as done. */
static void *sl_build(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_sl.lock);
    char job[SL_N][512];
    bool make[SL_N];
    memcpy(job, g_sl.job, sizeof(job));
    memcpy(make, g_sl.make, sizeof(make));
    pthread_mutex_unlock(&g_sl.lock);
    HleSlang *r[SL_N] = { NULL };
    char why[SL_N][256];
    for (unsigned i = 0; i < SL_N; i++) {
        why[i][0] = 0;
        if (make[i] && job[i][0]) {
            const int64_t t0 = hle_now_ns();
            r[i] = hle_slang_new(job[i], why[i], sizeof(why[i]));
            if (r[i]) {
                hle_log("xbased-hle-back", "shader presets: %s ready (%lld ms)", job[i],
                        (long long)((hle_now_ns() - t0) / 1000000));
            } else {
                hle_log("xbased-hle-back", "shader presets: %s: %s", job[i], why[i]);
            }
        }
    }
    pthread_mutex_lock(&g_sl.lock);
    memcpy(g_sl.ready, r, sizeof(r));
    memcpy(g_sl.why, why, sizeof(why));
    g_sl.done = true;
    pthread_mutex_unlock(&g_sl.lock);
    return NULL;
}

/* A build's outcome or a new ask, for the next refresh. */
static bool sl_pending(void)
{
    return __atomic_load_n(&g_sl.done, __ATOMIC_RELAXED) ||
           __atomic_load_n(&g_sl.want_gen, __ATOMIC_RELAXED) != __atomic_load_n(&g_sl.have_gen, __ATOMIC_RELAXED) ||
           __atomic_load_n(&g_sl.par_gen, __ATOMIC_RELAXED) != __atomic_load_n(&g_sl.par_have, __ATOMIC_RELAXED);
}

static bool wait_value(uint64_t v);

/* The window's thread, each refresh: a build done taken up (the chains it
 * replaces freed once the GPU is done with them), a new ask handed to a
 * builder. */
static void sl_sync(void)
{
    if (!sl_pending()) {
        return;
    }
    pthread_mutex_lock(&g_sl.lock);
    if (g_sl.done) {
        HleSlang *old[SL_N] = { NULL };
        bool waited = false;
        for (unsigned i = 0; i < SL_N; i++) {
            if (!g_sl.make[i]) {
                continue;
            }
            old[i] = g_sl.run[i];
            g_sl.run[i] = g_sl.ready[i];
            g_sl.ready[i] = NULL;
            g_sl.fresh[i] = true;
            snprintf(g_sl.have[i], sizeof(g_sl.have[i]), "%s", g_sl.job[i]);
        }
        g_sl.have_gen = g_sl.job_gen;
        g_sl.done = g_sl.building = false;
        /* the state: each preset asked for running, or why one isn't */
        int st = 1;
        g_sl.state_why[0] = 0;
        bool any = false;
        for (unsigned i = 0; i < SL_N; i++) {
            any = any || g_sl.have[i][0];
            if (g_sl.have[i][0] && !g_sl.run[i]) {
                st = -1;
                const char *name = strrchr(g_sl.have[i], '/');
                const char *name2 = strrchr(g_sl.have[i], '\\');
                name = name2 > name ? name2 : name;
                snprintf(g_sl.state_why, sizeof(g_sl.state_why), "%s: %s", name ? name + 1 : g_sl.have[i],
                         g_sl.why[i][0] ? g_sl.why[i] : "not made");
            }
        }
        g_sl.state = any ? st : 0;
        g_sl.seq++;
        pthread_mutex_unlock(&g_sl.lock);
        for (unsigned i = 0; i < SL_N; i++) {
            if (old[i]) {
                if (!waited) {
                    wait_value(g_ps.submitted);
                    waited = true;
                }
                hle_slang_free(old[i]);
            }
        }
        pthread_mutex_lock(&g_sl.lock);
    }
    /* the parameters: a new chain's, or new ones for one running */
    for (unsigned i = 0; i < SL_N; i++) {
        if (g_sl.run[i] && (g_sl.fresh[i] || strcmp(g_sl.have_par[i], g_sl.want_par[i]) != 0)) {
            snprintf(g_sl.have_par[i], sizeof(g_sl.have_par[i]), "%s", g_sl.want_par[i]);
            hle_slang_set_params(g_sl.run[i], g_sl.have_par[i]);
        }
        g_sl.fresh[i] = false;
    }
    g_sl.par_have = g_sl.par_gen;
    if (!g_sl.building && g_sl.want_gen != g_sl.have_gen) {
        bool any = false;
        for (unsigned i = 0; i < SL_N; i++) {
            snprintf(g_sl.job[i], sizeof(g_sl.job[i]), "%s", g_sl.want[i]);
            g_sl.make[i] = strcmp(g_sl.want[i], g_sl.have[i]) != 0;
            any = any || g_sl.make[i];
        }
        g_sl.job_gen = g_sl.want_gen;
        if (!any) {
            g_sl.have_gen = g_sl.job_gen;   /* back to what runs: nothing to make */
        } else {
            g_sl.building = true;
            g_sl.state = 0;
            g_sl.seq++;
            HleThread th;
            hle_thread_create(&th, "hle-presets", sl_build, NULL, HLE_THREAD_DETACHED);
        }
    }
    pthread_mutex_unlock(&g_sl.lock);
}

/* Game Vault's remote play (native/app/gvrp/gv_remote.c): while a phone wants pictures, each refresh's game picture
 * is copied out as a screenshot is (the same buffer and thread, no file: shot_path empty) and handed over */
bool (*hle_stream_wants)(void);
void (*hle_stream_frame)(const void *px, uint32_t w, uint32_t h, bool rgba);

void hle_present_shot(const char *path)
{
    snprintf(g_ps.shot_path, sizeof(g_ps.shot_path), "%s", path);
    g_ps.shot_game = false;
    g_ps.shot_want = true;
}

void hle_present_shot_game(const char *path)
{
    snprintf(g_ps.shot_path, sizeof(g_ps.shot_path), "%s", path);
    g_ps.shot_game = true;
    g_ps.shot_want = true;
}

/* The pixels of the window's image a rectangle of clip space covers */
static VkRect2D fit_rect(const float r[4], uint32_t iw, uint32_t ih)
{
    int32_t px[4];
    hle_fit_pixels(r, iw, ih, px);
    return (VkRect2D){ { px[0], px[1] },
                       { (uint32_t)MAX(px[2] - px[0], 0), (uint32_t)MAX(px[3] - px[1], 0) } };
}

/* The part of the window's image a picture copies: all of it, or the
 * game's picture alone, what is in sight of it, without the black bars a
 * 4:3 game has on a 16:9 window (#468). */
static VkRect2D shot_rect(const float sight[4], uint32_t iw, uint32_t ih)
{
    const VkRect2D all = { { 0, 0 }, { iw, ih } }, r = fit_rect(sight, iw, ih);
    return !g_ps.shot_game || r.extent.width < 16 || r.extent.height < 16 ? all : r;
}

/* the picture's part of dst (TRANSFER_SRC) into the buffer */
static void shot_copy(VkCommandBuffer cb, VkImage dst)
{
    const bool was = g_to_win;
    g_to_win = true;
    const VkRect2D at = ps_rect(g_ps.shot_rect, g_ps.ext.width, g_ps.ext.height), *s = &at;
    g_to_win = was;
    VkBufferImageCopy r = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                            .imageOffset = { s->offset.x, s->offset.y, 0 },
                            .imageExtent = { s->extent.width, s->extent.height, 1 } };
    T.vkCmdCopyImageToBuffer(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_ps.shot_buf, 1, &r);
}

/* how the last picture ended (hle_present_shot_end): a picture that couldn't
 * be had was asked for again each refresh, said nowhere (#383) */
static struct {
    char path[512], why[160];
    int end;        /* 1 written, -1 not, 0 none since */
} g_shot;

static void shot_ended_at(const char *path, bool ok, const char *why)
{
    snprintf(g_shot.path, sizeof(g_shot.path), "%s", path);
    snprintf(g_shot.why, sizeof(g_shot.why), "%s", why ? why : "");
    __atomic_store_n(&g_shot.end, ok ? 1 : -1, __ATOMIC_RELEASE);
    if (!ok) {
        hle_log("xbased-hle-back", "present: no picture in %s: %s", path, why);
    }
}

static void shot_ended(bool ok, const char *why)
{
    shot_ended_at(g_ps.shot_path, ok, why);
}

int hle_present_shot_end(const char *path, char *why, size_t n)
{
    const int end = __atomic_load_n(&g_shot.end, __ATOMIC_ACQUIRE);
    if (!end || strcmp(path, g_shot.path)) {
        return 0;
    }
    if (why && n) {
        snprintf(why, n, "%s", g_shot.why);
    }
    __atomic_store_n(&g_shot.end, 0, __ATOMIC_RELAXED);
    return end;
}

/* The buffer for a picture of size bytes, host-visible. */
static bool shot_buf(VkDeviceSize size)
{
    if (g_ps.shot_buf && g_ps.shot_size >= size) {
        return true;
    }
    if (g_ps.shot_buf) {
        T.vkDestroyBuffer(g_hvk.dev, g_ps.shot_buf, NULL);
        T.vkFreeMemory(g_hvk.dev, g_ps.shot_mem, NULL);
        g_ps.shot_buf = VK_NULL_HANDLE;
    }
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                               .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    if (T.vkCreateBuffer(g_hvk.dev, &bci, NULL, &g_ps.shot_buf) != VK_SUCCESS) {
        g_ps.shot_buf = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements mr;
    T.vkGetBufferMemoryRequirements(g_hvk.dev, g_ps.shot_buf, &mr);
    /* cached, for the CPU reads it: uncached, the picture's read took 360
     * ms at 1280x967 for the 8 the encoding needs (#401) */
    const VkMemoryPropertyFlags vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, coh = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                cached = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    int mt = hle_vk_memtype(mr.memoryTypeBits, vis | coh | cached, 0);
    g_ps.shot_flush = false;
    if (mt < 0 && (mt = hle_vk_memtype(mr.memoryTypeBits, vis | cached, 0)) >= 0) {
        g_ps.shot_flush = true;     /* not coherent: invalidated before it's read */
    }
    if (mt < 0) {
        mt = hle_vk_memtype(mr.memoryTypeBits, vis | coh, 0);
    }
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    if (mt < 0 || T.vkAllocateMemory(g_hvk.dev, &mai, NULL, &g_ps.shot_mem) != VK_SUCCESS) {
        T.vkDestroyBuffer(g_hvk.dev, g_ps.shot_buf, NULL);
        g_ps.shot_buf = VK_NULL_HANDLE;
        return false;
    }
    T.vkBindBufferMemory(g_hvk.dev, g_ps.shot_buf, g_ps.shot_mem, 0);
    g_ps.shot_size = size;
    return true;
}

/* The picture being written (#401): the present's copy of its image into
 * the buffer (shot_buf), then a thread of its own waits for that pass,
 * reads it, encodes it and writes the file. The presenter did all of it
 * itself, the picture on the screen standing still meanwhile: 354 ms at
 * 1280x967 here (the pass behind the game's frames, the JPEG, the file),
 * more at 4K. One at a time: a picture asked for while the last one is
 * written is taken at the next refresh after it. */
static struct {
    int busy;                   /* (atomic) a thread has the buffer */
    uint64_t value;             /* the timeline's value of the pass with the copy */
    uint32_t w, h;
    bool rgba;
    unsigned turn;              /* Android: as the window's image was turned (ps_rect) */
    char path[512];
    HleThread th;
} g_sj;

/* The picture copied out (the pass done) as a 32-bit top-down BMP, or a
 * JPEG (quality 90) for a path ending in .jpg: g_sj's. */
static void shot_write(void)
{
    const uint32_t w = g_sj.w, h = g_sj.h;
    const bool rgba = g_sj.rgba;
    const char *path = g_sj.path;
    void *map = NULL;
    if (T.vkMapMemory(g_hvk.dev, g_ps.shot_mem, 0, VK_WHOLE_SIZE, 0, &map) != VK_SUCCESS) {
        if (path[0]) {
            shot_ended_at(path, false, "its copy couldn't be read (vkMapMemory)");
        }
        return;
    }
    if (g_ps.shot_flush) {
        const VkMappedMemoryRange mr = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = g_ps.shot_mem,
                                         .size = VK_WHOLE_SIZE };
        T.vkInvalidateMappedMemoryRanges(g_hvk.dev, 1, &mr);
    }
    if (!path[0]) {   /* remote play's picture (hle_stream_frame) */
        void (*give)(const void *, uint32_t, uint32_t, bool) = hle_stream_frame;
        if (give) {
            give(map, w, h, rgba);
        }
        T.vkUnmapMemory(g_hvk.dev, g_ps.shot_mem);
        return;
    }
    const int64_t t0 = hle_now_ns();
    const uint8_t *px = map;
    uint8_t *back = NULL;
    if (g_sj.turn) {
        /* turned back into the window's orientation */
        const uint32_t *from = map;
        uint32_t *to = (uint32_t *)(back = g_malloc((size_t)w * h * 4));
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++) {
                *to++ = g_sj.turn == 1   ? from[(size_t)x * h + (h - 1 - y)]
                        : g_sj.turn == 2 ? from[(size_t)(h - 1 - y) * w + (w - 1 - x)]
                                         : from[(size_t)(w - 1 - x) * h + y];
            }
        }
        px = back;
    }
    const size_t pl = strlen(path);
    if (pl > 4 && !strcasecmp(path + pl - 4, ".jpg")) {
        const uint8_t *src = px;
        uint8_t *rgb = g_malloc((size_t)w * h * 3);
        for (size_t i = 0; i < (size_t)w * h; i++) {
            rgb[i * 3] = src[i * 4 + (rgba ? 0 : 2)];
            rgb[i * 3 + 1] = src[i * 4 + 1];
            rgb[i * 3 + 2] = src[i * 4 + (rgba ? 2 : 0)];
        }
        errno = 0;
        if (stbi_write_jpg(path, (int)w, (int)h, 3, rgb, 90)) {
            hle_log("xbased-hle-back", "present: picture %ux%u in %s (%.0f ms)", w, h, path,
                    (double)(hle_now_ns() - t0) / 1e6);
            shot_ended_at(path, true, NULL);
        } else {
            shot_ended_at(path, false, errno ? strerror(errno) : "the file couldn't be written");
        }
        g_free(rgb);
        g_free(back);
        T.vkUnmapMemory(g_hvk.dev, g_ps.shot_mem);
        return;
    }
    FILE *f = fopen(path, "wb");
    if (f) {
        const uint32_t bytes = w * h * 4;
        uint8_t hd[54] = { 'B', 'M' };
        const uint32_t v[] = { 54 + bytes, 0, 54, 40, w, (uint32_t)-(int32_t)h };
        memcpy(hd + 2, &v[0], 4);
        memcpy(hd + 10, &v[2], 4);
        memcpy(hd + 14, &v[3], 4);
        memcpy(hd + 18, &v[4], 4);
        memcpy(hd + 22, &v[5], 4);
        hd[26] = 1;
        hd[28] = 32;
        fwrite(hd, 1, sizeof(hd), f);
        const uint8_t *src = px;
        uint8_t *row = g_malloc((size_t)w * 4);
        for (uint32_t y = 0; y < h; y++) {
            memcpy(row, src + (size_t)y * w * 4, (size_t)w * 4);
            for (uint32_t x = 0; rgba && x < w; x++) {
                const uint8_t t = row[x * 4];
                row[x * 4] = row[x * 4 + 2];
                row[x * 4 + 2] = t;
            }
            fwrite(row, 1, (size_t)w * 4, f);
        }
        g_free(row);
        fclose(f);
        hle_log("xbased-hle-back", "present: picture %ux%u in %s (%.0f ms)", w, h, path,
                (double)(hle_now_ns() - t0) / 1e6);
        shot_ended_at(path, true, NULL);
    } else {
        shot_ended_at(path, false, strerror(errno));
    }
    g_free(back);
    T.vkUnmapMemory(g_hvk.dev, g_ps.shot_mem);
}

static void *shot_thread(void *arg)
{
    (void)arg;
    const VkResult r = hle_tl_sem_wait(g_ps.tl, g_sj.value, 5000000000ull);
    if (r == VK_SUCCESS) {
        shot_write();
    } else if (g_sj.path[0]) {
        shot_ended_at(g_sj.path, false, "its pass didn't finish (vkWaitSemaphores)");
    }
    __atomic_store_n(&g_sj.busy, 0, __ATOMIC_RELEASE);
    return NULL;
}

/* the pass with the copy submitted (value: its timeline's): the thread
 * takes it from there */
static void shot_start(uint64_t value, uint32_t w, uint32_t h)
{
    g_sj.value = value;
    g_sj.w = w;
    g_sj.h = h;
#ifdef PS_TURNS
    g_sj.turn = g_turn;
#endif
    g_sj.rgba = g_ps.fmt == VK_FORMAT_R8G8B8A8_UNORM || g_ps.fmt == VK_FORMAT_R8G8B8A8_SRGB;
    snprintf(g_sj.path, sizeof(g_sj.path), "%s", g_ps.shot_path);
    __atomic_store_n(&g_sj.busy, 1, __ATOMIC_RELEASE);
    g_ps.shot_want = false;
    hle_thread_create(&g_sj.th, "hle.shot", shot_thread, NULL, HLE_THREAD_DETACHED);
}

static bool ov_on(void);
static bool ov_new(void);
/* the overlay was in the last picture: the one after it goes off isn't
 * unchanged (a still frame, a logo, kept the menu's last fading picture on
 * screen: Dead or Alive 3's, #193) */
static bool g_ov_shown;

bool hle_present_unchanged(HleWindow *win, uint64_t key)
{
    uint32_t ww = win ? (uint32_t)win->width : 0, wh = win ? (uint32_t)win->height : 0;
    const bool have_sc = g_ps.sc != VK_NULL_HANDLE;
    if (hle_present_each_refresh()) {
        return false;
    }
    if (ov_new() || g_ps.shot_want || !g_ps.shown || !win || win != g_ps.win || g_ps.stale || !have_sc ||
        g_ps.vmode != vsync_now() ||
        key != g_ps.shown_key || ww != g_ps.wsize.width || wh != g_ps.wsize.height || (uint32_t)win->top != g_ps.top ||
        hle_disp_gamma_seq() != g_ps.ramp_gen || __atomic_load_n(&g_cal, __ATOMIC_RELAXED) != g_ps.cal) {
        return false;
    }
    HleDispLook look;
    return !hle_present_front_new(&look);
}

bool hle_present_vsynced(void)
{
    return g_ps.vmode != 0 && g_ps.vmode == vsync_now() && !hle_present_each_refresh() &&
           __atomic_load_n(&g_sl.nsub, __ATOMIC_RELAXED) <= 1;
}

void hle_present_set_repeats(unsigned n)
{
    g_ps.repeats = n;
#ifdef PRESENT_WAIT
    n += n ? 4 : 0;         /* as many on their way as a GPU at its limit takes (app/present.c fill_lead) */
#else
    n += n ? 1 : 0;
#endif
    if (n > g_ps.want_imgs) {
        g_ps.want_imgs = n;
        g_ps.stale |= g_ps.nimg && g_ps.nimg < n && g_ps.nimg < g_ps.most_imgs;
    }
}

unsigned hle_present_images(void)
{
    return g_ps.nimg;
}

unsigned hle_present_chain(void)
{
    return g_ps.chain;
}

uint64_t hle_present_id(void)
{
#ifdef PRESENT_WAIT
    return on_known() && g_ps.sc && g_pid >= g_pid_first ? g_pid : 0;
#else
    return 0;
#endif
}

bool hle_present_on(uint64_t id, uint64_t *when)
{
    *when = 0;
#ifdef PRESENT_WAIT
    pthread_mutex_lock(&g_pw.mu);
    const bool ours = g_pw.sc && g_pw.sc == g_ps.sc && id >= g_pid_first, told = !ours || g_pw.done >= id;
    if (ours && told && g_pw.done < id + PW_KEPT) {
        /* (told of only along with the next, as AMD's driver does now and
         * then: it went on a refresh before) */
        const uint64_t on = g_pw.on[id % PW_KEPT], next = g_pw.done > id ? g_pw.on[(id + 1) % PW_KEPT] : 0;
        *when = next && next - on < 1000000 ? 0 : on;
    }
    pthread_mutex_unlock(&g_pw.mu);
    return told;
#else
    (void)id;
    return true;
#endif
}

void hle_present_refreshed(uint64_t ns)
{
#ifdef PRESENT_WAIT
    if (!by_refresh()) {
        return;
    }
    pthread_mutex_lock(&g_pw.mu);
    __atomic_store_n(&g_refresh_ns, ns, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&g_pw.cv);
    pthread_mutex_unlock(&g_pw.mu);
#else
    (void)ns;
#endif
}

void hle_present_refresh_rest(unsigned ms)
{
#ifdef PRESENT_WAIT
    const struct timespec till = in_ns(ms * 1000000ull);
    pthread_mutex_lock(&g_pw.mu);
    while ((!by_refresh() || !g_pw.sc || g_pw.done >= g_pw.id) && pthread_cond_timedwait(&g_pw.cv, &g_pw.mu, &till) == 0) {
    }
    pthread_mutex_unlock(&g_pw.mu);
#else
    const struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000};
    nanosleep(&ts, NULL);
#endif
}

bool hle_present_waited(void)
{
    /* (its image was that of the present nimg before it, free once the one after that is on) */
    uint64_t when;
    return hle_present_id() && g_pid >= g_pid_first + g_ps.nimg - 1 && !hle_present_on(g_pid - (g_ps.nimg - 1), &when);
}

uint64_t hle_present_last(void)
{
    return g_ps.submitted;
}

bool hle_present_done(uint64_t picture, uint64_t timeout_ns)
{
    return picture && hle_tl_sem_wait(g_ps.tl, picture, timeout_ns) == VK_SUCCESS;
}

void hle_present_at(uint64_t ns)
{
    g_at = ns;
}

uint64_t hle_present_sent(void)
{
    return g_sent;
}

uint64_t hle_present_calls(uint64_t n, uint64_t *end, uint64_t *took)
{
    *end = g_call[n % CALLS_KEPT].end;
    *took = g_call[n % CALLS_KEPT].took;
    return g_calls;
}

uint64_t hle_present_held_next(void)
{
    return g_nheld ? g_held[0].at : 0;
}

void hle_present_held(uint64_t now)
{
    while (g_nheld && g_held[0].at <= now) {
        const uint32_t idx = g_held[0].idx;
        const uint64_t id = g_held[0].id;
        memmove(&g_held[0], &g_held[1], --g_nheld * sizeof(g_held[0]));
        hand_over(idx, id);
    }
}


bool hle_present_each_refresh(void)
{
    /* a preset to take up, or the tube's refreshes each presented, or the
     * black ones between the frames (#697) */
    return sl_pending() || subframes_left();
}

bool hle_present_front_new(HleDispLook *l)
{
    if (!hle_disp_front(l)) {
        /* none: gone (hle_disp_blank), or still being written, which leaves the last one on. Taken for a new one,
         * each frame flipped before its copy was submitted had the last one presented once more ahead of it. */
        return g_ps.have && g_ps.f.gen != hle_disp_gen();
    }
    return !g_ps.have || l->gen != g_ps.f.gen || l->swap_id != g_ps.f.swap_id;
}

/* The presenter set up, the window's surface and its swapchain made: what a
 * frame needs before its picture */
static bool ready_for(HleWindow *win)
{
    if (g_ps.failed || !hle_vk_ready() || hle_vk_lost()) {
        return false;
    }
    if (!g_ps.inited) {
        g_ps.inited = true;
        if (!g_hvk.caps.swapchain || !init()) {
            g_ps.failed = true;
            hle_log("xbased-hle-back", "present: %s: nothing shown",
                    g_hvk.caps.swapchain ? "setup failed" : "no Vulkan swapchain on this device");
            return false;
        }
    }
    /* a lost surface's window may come back at the same address: a while
     * later, whatever window there is gets a new one */
    if (win != g_ps.win && (!win || hle_now_ns() - g_ps.lost_ns > 250000000ll)) {
        drop_window();
        if (win) {
#if defined(__ANDROID__)
            /* the window's surface from the instance's own loader: a GPU
             * driver of the user's (app/gpu_driver.c) has a loader apart from
             * the one SDL opened, which can't take its instance */
            VkAndroidSurfaceCreateInfoKHR sci = {
                .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
                .window = (struct ANativeWindow *)SDL_GetPointerProperty(
                    SDL_GetWindowProperties((SDL_Window *)win->sdl_window), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL) };
            if (!sci.window || vkCreateAndroidSurfaceKHR(g_hvk.inst, &sci, NULL, &g_ps.surf) != VK_SUCCESS) {
#elif !defined(_WIN32)
            if (!SDL_Vulkan_CreateSurface((SDL_Window *)win->sdl_window, g_hvk.inst, NULL, &g_ps.surf)) {
#else
            VkWin32SurfaceCreateInfoKHR sci = { .sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
                                                .hinstance = (HINSTANCE)win->hinstance, .hwnd = (HWND)win->hwnd };
            if (vkCreateWin32SurfaceKHR(g_hvk.inst, &sci, NULL, &g_ps.surf) != VK_SUCCESS) {
#endif
                g_ps.surf = VK_NULL_HANDLE;
                g_ps.lost_ns = hle_now_ns();
                hle_log("xbased-hle-back", "present: no surface for the window");
            } else {
                g_ps.win = win;
            }
        }
    }
    if (!g_ps.surf) {
        return false;
    }
    const uint32_t ww = (uint32_t)win->width, wh = (uint32_t)win->height, top = (uint32_t)win->top;
#ifdef PS_TURNS
    if (g_ps.sc && g_ps.tube != g_tube_on) {
        g_ps.stale = true;              /* a preset that draws into the images came or went (ps_rect) */
    }
#endif
    return (g_ps.sc && !g_ps.stale && g_ps.vmode == vsync_now() && ww == g_ps.wsize.width &&
            wh == g_ps.wsize.height && top == g_ps.top) || make_swapchain(ww, wh, top);
}

bool hle_present_prepare(HleWindow *win)
{
    return ready_for(win);
}

bool hle_present_begin(HleWindow *win, uint32_t *w, uint32_t *h)
{
    if (!ready_for(win)) {
        return false;
    }
    PsFrame *f = &g_ps.fr[g_ps.cur];
    const int64_t tw0 = hle_now_ns();
    if (!wait_value(f->value)) {
        return false;
    }
    while (g_nheld && g_nheld + 2 > g_ps.nimg) {
        /* an image free for this one: the first of them on, at its instant */
        const uint64_t at = g_held[0].at;
        const struct timespec ts = {(time_t)(at / 1000000000ull), (long)(at % 1000000000ull)};
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
        hle_present_held(at);
    }
    pw_keep_up();
    const int64_t ta0 = hle_now_ns();
    g_wait_ns += ta0 - tw0;
    VkResult r = T.vkAcquireNextImageKHR(g_hvk.dev, g_ps.sc, 100000000ull, f->acquired, VK_NULL_HANDLE,
                                         &g_ps.idx);
    g_acquire_ns += hle_now_ns() - ta0;
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        g_ps.stale = true;
        return false;
    }
    if (r == VK_ERROR_SURFACE_LOST_KHR) {
        lose_window();
        return false;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        if (r != VK_TIMEOUT && r != VK_NOT_READY) {
            hle_vk_check(r, "vkAcquireNextImageKHR");
        } else {
            image_late(g_ps.submitted);
        }
        return false;                   /* timed out: the next refresh tries again */
    }
    image_came();
    if (g_ps.idx >= g_ps.nimg) {
        hle_log("xbased-hle-back", "present: acquired image %u of %u", g_ps.idx, g_ps.nimg);
        g_ps.stale = true;
        return false;
    }
    if (r == VK_SUBOPTIMAL_KHR && g_ps.follows) {
        g_ps.stale = true;              /* this image, then another swapchain */
    }
    *w = g_ps.wsize.width;
    *h = g_ps.wsize.height;
    return true;
}

static bool g_keep;

void hle_present_keep(bool on)
{
    g_keep = on;
}

bool hle_present_frame(uint32_t *w, uint32_t *h)
{
    hle_disp_use_begin();               /* the slots' images stay until the submit */
    g_ps.using = true;
    if (g_ps.have && g_ps.f.gen != hle_disp_gen()) {
        g_ps.have = false;              /* the display was made again: its image is gone */
    }
    HleDispFrame f;
    const bool got = !(g_keep && g_ps.have) && hle_disp_acquire(&f);
    g_keep = false;
    if (got && g_ps.have && f.slot == g_ps.f.slot) {
        g_ps.f.swap_id = f.swap_id;     /* (the run's end renames the picture it keeps: hle_disp_run_end) */
    }
    if (got && (!g_ps.have || f.slot != g_ps.f.slot)) {
        /* a new frame: the one shown goes back (its reads are submitted, and
         * the render thread's next write of it comes after them) */
        if (g_ps.have) {
            hle_disp_release(g_ps.f.slot);
        }
        g_ps.f = f;
        g_ps.have = true;
        g_ps.serial++;
    }
    if (g_ps.have) {
        *w = g_ps.f.w;
        *h = g_ps.f.h;
    }
    return g_ps.have;
}

bool hle_present_frame_kept(void)
{
    return g_ps.f.swap_id == 0;
}

bool hle_present_frame_movie(void)
{
    return g_ps.f.movie;
}

/* Image t at w x h (FXAA's at the frame's size, FSR's at the frame's in the
 * window), made again when that changes; false when it can't be. */
static bool img_target(PsImg *t, uint32_t w, uint32_t h, VkFormat fmt, const char *what)
{
    if (t->img && t->w == w && t->h == h && t->fmt == fmt) {
        return true;
    }
    if (t->img) {
        wait_value(g_ps.submitted);
        T.vkDestroyImageView(g_hvk.dev, t->view, NULL);
        T.vkDestroyImage(g_hvk.dev, t->img, NULL);
        T.vkFreeMemory(g_hvk.dev, t->mem, NULL);
        t->img = VK_NULL_HANDLE;
    }
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt, .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (T.vkCreateImage(g_hvk.dev, &ici, NULL, &t->img) != VK_SUCCESS) {
        t->img = VK_NULL_HANDLE;
        return false;
    }
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    if (!hle_vk_image_memory(t->img, &t->mem, what) ||
        T.vkCreateImageView(g_hvk.dev, &vci, NULL, &t->view) != VK_SUCCESS) {
        hle_log("xbased-hle-back", "present: no %ux%u %s image: %s off", w, h, what, what);
        T.vkDestroyImage(g_hvk.dev, t->img, NULL);
        t->img = VK_NULL_HANDLE;
        return false;
    }
    t->w = w;
    t->h = h;
    t->fmt = fmt;
    t->serial = 0;
    return true;
}

static void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to,
                    VkPipelineStageFlags2 src, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst,
                    VkAccessFlags2 dst_access)
{
    VkImageMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = src,
        .srcAccessMask = src_access, .dstStageMask = dst, .dstAccessMask = dst_access,
        .oldLayout = from, .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VkDependencyInfo di = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                            .pImageMemoryBarriers = &b };
    T.vkCmdPipelineBarrier2(cb, &di);
}

/* the sampler set_src gives: the picture's pass upscaling as nearest
 * neighbour (#183, the pixels kept square and sharp), else linear */
static bool g_smp_near;

/* Set ds to sample src (and the frame's share of the ramp). */
static void set_src(PsFrame *f, VkDescriptorSet ds, VkImageView src)
{
    VkDescriptorImageInfo ii = { g_smp_near ? g_ps.smp_near : g_ps.smp, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkDescriptorBufferInfo bi = { g_ps.ubo, (VkDeviceSize)(f - g_ps.fr) * PS_RAMP, 768 + 48 };
    VkWriteDescriptorSet wr[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 1,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi } };
    T.vkUpdateDescriptorSets(g_hvk.dev, 2, wr, 0, NULL);
}

static void ps_push(VkCommandBuffer cb, const float pc[8])
{
    const VkShaderStageFlags st = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
#ifdef PS_TURNS
    /* the window's clip space turned into the image's: x' = rot.x x + rot.y y, y' = rot.z x + rot.w y */
    static const float k_rot[4][4] = { { 1, 0, 0, 1 }, { 0, -1, 1, 0 }, { -1, 0, 0, -1 }, { 0, 1, -1, 0 } };
    float v[12];
    memcpy(v, pc, 8 * sizeof(float));
    memcpy(v + 8, k_rot[g_to_win ? g_turn : 0], 4 * sizeof(float));
    pc = v;
#endif
    T.vkCmdPushConstants(cb, g_ps.pl, st, 0, PS_PUSH, pc);
}

/* A quad of pipeline p over rect (clip space) into the rendering open, cut
 * to the pixels of `in`. */
static void quad_in(VkCommandBuffer cb, PsFrame *f, VkDescriptorSet ds, VkPipeline p, VkImageView src,
                    const float pc[8], uint32_t w, uint32_t h, VkRect2D in)
{
#ifdef XBASED_DOZEN
    if (!p) {
        return;                         /* its pipeline failed (logged where it was made) */
    }
#endif
    set_src(f, ds, src);
    const VkViewport vp = ps_viewport(w, h);
    const VkRect2D sc = ps_rect(in, w, h);
    T.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    T.vkCmdSetViewport(cb, 0, 1, &vp);
    T.vkCmdSetScissor(cb, 0, 1, &sc);
    T.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ps.pl, 0, 1, &ds, 0, NULL);
    ps_push(cb, pc);
    T.vkCmdDraw(cb, 4, 1, 0, 0);
}

static void quad_ds(VkCommandBuffer cb, PsFrame *f, VkDescriptorSet ds, VkPipeline p, VkImageView src,
                    const float pc[8], uint32_t w, uint32_t h)
{
    quad_in(cb, f, ds, p, src, pc, w, h, (VkRect2D){ { 0, 0 }, { w, h } });
}

static void quad(VkCommandBuffer cb, PsFrame *f, unsigned set, VkPipeline p, VkImageView src,
                 const float pc[8], uint32_t w, uint32_t h)
{
    quad_ds(cb, f, f->set[set], p, src, pc, w, h);
}

/* The picture's quad, cut to the part of the window it is seen in */
static void quad_sight(VkCommandBuffer cb, PsFrame *f, unsigned set, VkPipeline p, VkImageView src,
                       const float pc[8], uint32_t w, uint32_t h, const float sight[4])
{
    const bool cut = pc[0] < sight[0] || pc[1] < sight[1] || pc[2] > sight[2] || pc[3] > sight[3];
    quad_in(cb, f, f->set[set], p, src, pc, w, h, cut ? fit_rect(sight, w, h) : (VkRect2D){ { 0, 0 }, { w, h } });
}

static void rendering_op(VkCommandBuffer cb, VkImageView v, uint32_t w, uint32_t h, VkAttachmentLoadOp op)
{
    VkRenderingAttachmentInfo ca = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = op,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = { .color = { { 0, 0, 0, 1 } } } };
    VkRect2D all = ps_rect((VkRect2D){ { 0, 0 }, { w, h } }, w, h);
    all.extent.height += (uint32_t)all.offset.y;    /* (the window's rows left black: cleared with it) */
    all.offset.y = 0;
    VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = all,
                           .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca };
    T.vkCmdBeginRendering(cb, &ri);
}

static void rendering(VkCommandBuffer cb, VkImageView v, uint32_t w, uint32_t h, bool clear)
{
    rendering_op(cb, v, w, h, clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE);
}

/* A pass of pipeline p over image t from src, its quad at rect (clip
 * space: past t's edges, a part of src) (extra: the shader's pc.extra); t
 * is read after it (sampled, or copied: all later commands). */
static void img_pass_rect(VkCommandBuffer cb, PsFrame *f, VkDescriptorSet ds, PsImg *t, VkPipeline p,
                          VkImageView src, const float rect[4], const float extra[4])
{
    barrier(cb, t->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    rendering(cb, t->view, t->w, t->h, false);
    float pc[8];
    memcpy(pc, rect, 4 * sizeof(float));
    memcpy(pc + 4, extra, 4 * sizeof(float));
    quad_ds(cb, f, ds, p, src, pc, t->w, t->h);
    T.vkCmdEndRendering(cb);
    barrier(cb, t->img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, hle_any_read());
}

/* A pass of pipeline p over all of image t from src (extra: the shader's
 * pc.extra); t is sampled after it. */
static void img_pass_ds(VkCommandBuffer cb, PsFrame *f, VkDescriptorSet ds, PsImg *t, VkPipeline p,
                        VkImageView src, const float extra[4])
{
    barrier(cb, t->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    rendering(cb, t->view, t->w, t->h, false);
    float pc[8] = { -1.0f, -1.0f, 1.0f, 1.0f, 0, 0, 0, 0 };
    memcpy(pc + 4, extra, 4 * sizeof(float));
    quad_ds(cb, f, ds, p, src, pc, t->w, t->h);
    T.vkCmdEndRendering(cb);
    barrier(cb, t->img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}

/* The presets' input (g_sl.in): the frame's part in sight at the console's
 * resolution through the ramp, from src (the frame, or FXAA's of it); then
 * the signal's preset over it into g_sl.mid at the place's width (mw). *out:
 * what the tube's preset (or the window's pass) takes. False: no input (the
 * presets not used this refresh). */
static bool sl_input(VkCommandBuffer cb, PsFrame *f, VkImageView src, const HleFit *at, uint32_t mw, HleSlangImg *out)
{
    const uint32_t scale = g_hle_rscale >= 1.0f ? (uint32_t)g_hle_rscale : 1u;
    const float *r = at->frame, *s = at->sight, sw = s[2] - s[0], sh = s[3] - s[1];
    const float fu = sw / (r[2] - r[0]), fv = sh / (r[3] - r[1]);   /* the part in sight, of the frame's size */
    uint32_t w = (uint32_t)((float)(g_ps.f.w / scale) * fu + 0.5f), h = (uint32_t)((float)(g_ps.f.h / scale) * fv + 0.5f);
    w = w ? w : 1;
    h = h ? h : 1;
    if (!(sw > 0.0f && sh > 0.0f) || !g_ps.pipe[P_SLIN] ||
        !img_target(&g_sl.in, w, h, VK_FORMAT_R8G8B8A8_UNORM, "shader presets' input")) {
        return false;
    }
    /* the quad goes past the image's edges by what is out of sight */
    const float rect[4] = { (r[0] - s[0]) / sw * 2.0f - 1.0f, (r[1] - s[1]) / sh * 2.0f - 1.0f,
                            (r[2] - s[0]) / sw * 2.0f - 1.0f, (r[3] - s[1]) / sh * 2.0f - 1.0f };
    const float extra[4] = { (float)g_ps.f.w * fu / (float)w, (float)g_ps.f.h * fv / (float)h, 0.0f, 0.0f };
    img_pass_rect(cb, f, f->set[SET_DOWN], &g_sl.in, g_ps.pipe[P_SLIN], src, rect, extra);
    *out = (HleSlangImg){ g_sl.in.img, VK_FORMAT_R8G8B8A8_UNORM, w, h };
    if (!g_sl.run[SL_SIG]) {
        return true;
    }
    mw = mw < w ? w : mw > 8192 ? 8192 : mw;
    if (!img_target(&g_sl.mid, mw, h, VK_FORMAT_R8G8B8A8_UNORM, "video signal")) {
        return true;
    }
    barrier(cb, g_sl.mid.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    const HleSlangImg mo = { g_sl.mid.img, VK_FORMAT_R8G8B8A8_UNORM, mw, h };
    const float vp[4] = { 0.0f, 0.0f, (float)mw, (float)h };
    if (hle_slang_frame(g_sl.run[SL_SIG], cb, g_sl.frames, out, &mo, vp, 1, 1, 60.0f)) {
        barrier(cb, g_sl.mid.img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, hle_any_read());
        *out = mo;
    }
    return true;
}

/* The pictures' path through the presets, logged when it changes. */
static void sl_log(const HleSlangImg *in, const HleSlangImg *src, const float vp[4])
{
    static uint32_t s[8];
    const uint32_t now[8] = { in->w, in->h, src->w, src->h, (uint32_t)vp[0], (uint32_t)vp[1], (uint32_t)vp[2],
                              (uint32_t)vp[3] };
    if (!memcmp(s, now, sizeof(s))) {
        return;
    }
    memcpy(s, now, sizeof(s));
    hle_log("xbased-hle-back", "present: shader presets: the frame's %ux%u in sight as %ux%u%s%s, %s %ux%u at %u,%u",
            g_ps.f.w, g_ps.f.h, in->w, in->h, g_sl.run[SL_SIG] ? ", the signal's " : "",
            g_sl.run[SL_SIG] ? (src->w == in->w ? "(none)" : "at the place's width") : "",
            g_sl.run[SL_TUBE] ? "the tube's into" : "the window's pass into", (uint32_t)vp[2], (uint32_t)vp[3],
            (uint32_t)vp[0], (uint32_t)vp[1]);
}

static void img_pass(VkCommandBuffer cb, PsFrame *f, unsigned set, PsImg *t, VkPipeline p, VkImageView src,
                     const float extra[4])
{
    img_pass_ds(cb, f, f->set[set], t, p, src, extra);
}

/* How the frame meets the window, logged when that changes. */
static void log_path(unsigned p, bool fxaa, uint32_t dw, uint32_t dh, uint32_t vw, uint32_t vh)
{
    static unsigned s_p = ~0u;
    static bool s_fxaa;
    static uint32_t s_w, s_h, s_dw, s_dh, s_vw, s_vh;
    if (p == s_p && fxaa == s_fxaa && g_ps.f.w == s_w && g_ps.f.h == s_h && dw == s_dw && dh == s_dh &&
        vw == s_vw && vh == s_vh) {
        return;
    }
    s_p = p;
    s_fxaa = fxaa;
    s_w = g_ps.f.w;
    s_h = g_ps.f.h;
    s_dw = dw;
    s_dh = dh;
    s_vw = vw;
    s_vh = vh;
    char d[48] = "";
    if (dw) {
        snprintf(d, sizeof(d), ", downsampled to %ux%u", dw, dh);
    }
    hle_log("xbased-hle-back", "present: %ux%u%s%s into %ux%u: %s", s_w, s_h, fxaa ? " after FXAA" : "", d, vw, vh,
            p == P_AREA ? "averaged down" : p == P_RCAS ? "scaled up by FSR" : "bilinear");
}

/* ---- the overlay (swapchain.h) ----
 *
 * The front end's interface as triangles over the picture, in the window
 * pass itself: textures of its own (uploaded with the refresh that first
 * draws them), and while it covers the window the picture as a texture too,
 * drawn into an image of the window's size as the window would show it,
 * and that blurred (the dual filter's chain, k_fs_kdown/k_fs_kup), both
 * made again only when the picture or its place changes: under the in-game
 * menu the game is paused and they are made once. With no overlay set none
 * of this runs. */

#define OV_TEX_MAX 2048         /* the library's covers kept, a thousand at most (library.c, #838) */
#define OV_BLUR 5               /* the blur's chain: a half .. a 32nd */

typedef struct OvTex {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkDescriptorSet set;
    uint32_t w, h;
    uint8_t state;              /* 0 free, 1 asked for, 2 made, 3 freed: gone once dead_at is done */
    bool fresh;                 /* just made: cleared before anything is written */
    uint64_t dead_at;
} OvTex;

typedef struct OvPut {
    uint32_t id, x, y, w, h;
    uint8_t *px;                /* w * h * 4, packed */
} OvPut;

static struct {
    OvTex tex[OV_TEX_MAX];      /* 0: white, 1x1 */
    OvPut *put;
    uint32_t nput, cput;
    HleOvVert *v;
    HleOvCmd *c;
    uint32_t nv, cv, nc, cc, flags;
    bool on, scene, blur;       /* set; its commands sample the picture, its blur */
    bool targets_drawn;         /* its commands into textures drawn by a refresh */
    bool inited, ok;
    bool dirty;                 /* textures to make, write or let go */
    VkDescriptorPool dp;
    VkShaderModule vs, fs;
    VkPipeline pipe[3];
    VkFormat pipe_fmt;
    VkPipeline tpipe[3];        /* into the textures (targets) */
    PsImg comp, chain[OV_BLUR];
    uint64_t comp_key, blur_key;
} g_ov;

static bool ov_on(void)
{
    return g_ov.on;
}

/* The overlay changes the picture: on and new since the last one, or over
 * the picture itself (its blur), or textures to write; or off now and in
 * the last one. One unchanged since the last picture, which had it, leaves
 * it unchanged too (hle_present_unchanged). */
static bool ov_new(void)
{
    return ov_on() ? !g_ov_shown || g_ov.scene || g_ov.blur || g_ov.dirty : g_ov_shown;
}

uint64_t hle_ov_memory(void)
{
    uint64_t most = 0;
    for (uint32_t i = 0; i < g_hvk.mem.memoryHeapCount; i++) {
        const VkMemoryHeap *h = &g_hvk.mem.memoryHeaps[i];
        if ((h->flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && h->size > most) {
            most = h->size;
        }
    }
    return most;
}

uint32_t hle_ov_tex_new(uint32_t w, uint32_t h)
{
    if (!w || !h || w > 8192 || h > 8192) {
        return 0;
    }
    for (uint32_t i = 1; i < OV_TEX_MAX; i++) {
        OvTex *t = &g_ov.tex[i];
        if (t->state == 0) {
            memset(t, 0, sizeof(*t));
            t->w = w;
            t->h = h;
            t->state = 1;
            g_ov.dirty = true;
            return i;
        }
    }
    hle_log("xbased-hle-back", "present: overlay textures all taken");
    return 0;
}

void hle_ov_tex_put(uint32_t id, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void *rgba, uint32_t stride)
{
    if (id >= OV_TEX_MAX || (g_ov.tex[id].state != 1 && g_ov.tex[id].state != 2) || !w || !h || !rgba ||
        x + w > g_ov.tex[id].w || y + h > g_ov.tex[id].h) {
        return;
    }
    if (g_ov.nput == g_ov.cput) {
        g_ov.cput = g_ov.cput ? g_ov.cput * 2 : 64;
        g_ov.put = g_renew(OvPut, g_ov.put, g_ov.cput);
    }
    OvPut *p = &g_ov.put[g_ov.nput++];
    g_ov.dirty = true;
    p->id = id;
    p->x = x;
    p->y = y;
    p->w = w;
    p->h = h;
    p->px = g_malloc((size_t)w * h * 4);
    for (uint32_t r = 0; r < h; r++) {
        memcpy(p->px + (size_t)r * w * 4, (const uint8_t *)rgba + (size_t)r * stride, (size_t)w * 4);
    }
}

void hle_ov_tex_free(uint32_t id)
{
    if (id == 0 || id >= OV_TEX_MAX) {
        return;
    }
    uint32_t k = 0;
    for (uint32_t i = 0; i < g_ov.nput; i++) {   /* its uploads go; the others keep their order */
        if (g_ov.put[i].id == id) {
            g_free(g_ov.put[i].px);
        } else {
            g_ov.put[k++] = g_ov.put[i];
        }
    }
    g_ov.nput = k;
    OvTex *t = &g_ov.tex[id];
    if (t->state == 1) {
        t->state = 0;
    } else if (t->state == 2) {
        t->state = 3;
        t->dead_at = g_ps.submitted;    /* the last submit that may sample it */
        g_ov.dirty = true;
    }
}

void hle_present_set_overlay(const HleOvVert *v, uint32_t nv, const HleOvCmd *c, uint32_t nc, uint32_t flags)
{
    /* the same as the one on: nothing to draw again (#401: a notice held
     * still, sent each refresh, had every refresh presented, 280 a second
     * on this display instead of the game's 60, the picture scaled down
     * from its render size each time, and games slowed while it showed) */
    if (g_ov.on && v && c && nv == g_ov.nv && nc == g_ov.nc && flags == g_ov.flags &&
        !memcmp(v, g_ov.v, nv * sizeof(*v)) && !memcmp(c, g_ov.c, nc * sizeof(*c))) {
        return;
    }
    g_ps.shown = false;                 /* drawn again, with or without */
    if (!v || !c || !nv || !nc) {
        g_ov.on = false;
        g_ov.nv = g_ov.nc = 0;
        return;
    }
    /* the one on replaced before a refresh drew it: what it drew into
     * textures still drawn, before this one's, but for the textures this
     * one draws into itself (a layer drawn once, then only shown, as the
     * menu's picture the launch breaks, refreshes later) */
    uint32_t keep_v = 0, keep_c = 0;
    HleOvVert *kv = NULL;
    HleOvCmd *kc = NULL;
    if (g_ov.on && !g_ov.targets_drawn) {
        for (uint32_t i = 0; i < g_ov.nc; i++) {
            const uint32_t t = g_ov.c[i].target;
            bool again = !t;
            for (uint32_t j = 0; j < nc && !again; j++) {
                again = c[j].target == t;
            }
            if (!again && g_ov.c[i].first + g_ov.c[i].count <= g_ov.nv) {
                keep_c++;
                keep_v += g_ov.c[i].count;
            }
        }
        if (keep_c) {
            kv = g_new(HleOvVert, keep_v ? keep_v : 1);
            kc = g_new(HleOvCmd, keep_c);
            uint32_t n = 0, m = 0;
            for (uint32_t i = 0; i < g_ov.nc; i++) {
                const uint32_t t = g_ov.c[i].target;
                bool again = !t;
                for (uint32_t j = 0; j < nc && !again; j++) {
                    again = c[j].target == t;
                }
                if (!again && g_ov.c[i].first + g_ov.c[i].count <= g_ov.nv) {
                    kc[n] = g_ov.c[i];
                    kc[n].first = m;
                    memcpy(kv + m, g_ov.v + g_ov.c[i].first, g_ov.c[i].count * sizeof(*kv));
                    m += g_ov.c[i].count;
                    n++;
                }
            }
        }
    }
    const uint32_t tv = keep_v + nv, tc = keep_c + nc;
    if (tv > g_ov.cv) {
        g_ov.cv = tv + tv / 2;
        g_ov.v = g_renew(HleOvVert, g_ov.v, g_ov.cv);
    }
    if (tc > g_ov.cc) {
        g_ov.cc = tc + tc / 2;
        g_ov.c = g_renew(HleOvCmd, g_ov.c, g_ov.cc);
    }
    if (keep_c) {
        memcpy(g_ov.v, kv, keep_v * sizeof(*kv));
        memcpy(g_ov.c, kc, keep_c * sizeof(*kc));
        g_free(kv);
        g_free(kc);
    }
    memcpy(g_ov.v + keep_v, v, nv * sizeof(*v));
    memcpy(g_ov.c + keep_c, c, nc * sizeof(*c));
    for (uint32_t i = keep_c; i < tc; i++) {
        g_ov.c[i].first += keep_v;
    }
    g_ov.nv = tv;
    g_ov.nc = tc;
    g_ov.targets_drawn = false;
    g_ov.flags = flags;
    g_ov.scene = g_ov.blur = false;
    for (uint32_t i = 0; i < tc; i++) {
        g_ov.scene |= g_ov.c[i].tex == HLE_OV_SCENE;
        g_ov.blur |= g_ov.c[i].tex == HLE_OV_SCENE_BLUR;
    }
    g_ov.on = true;
}

static VkPipeline ov_pipeline(VkFormat fmt, uint32_t blend)
{
    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = g_ov.vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = g_ov.fs, .pName = "main" } };
    VkVertexInputBindingDescription vb = { 0, sizeof(HleOvVert), VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[3] = {
        { 0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(HleOvVert, x) },
        { 1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(HleOvVert, u) },
        { 2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(HleOvVert, rgba) } };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .vertexBindingDescriptionCount = 1,
        .pVertexBindingDescriptions = &vb, .vertexAttributeDescriptionCount = 3, .pVertexAttributeDescriptions = va };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    /* straight alpha (SDL's BLEND), added light (ADD), premultiplied */
    VkPipelineColorBlendAttachmentState ba = {
        .blendEnable = VK_TRUE, .colorBlendOp = VK_BLEND_OP_ADD, .alphaBlendOp = VK_BLEND_OP_ADD,
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorWriteMask = 0xF };
    if (blend == HLE_OV_ADD) {
        ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    } else if (blend == HLE_OV_PREMUL) {
        ba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    }
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkPipelineRenderingCreateInfo rci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &fmt };
    VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rci, .stageCount = 2, .pStages = st,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs,
        .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &ds, .layout = g_ps.pl };
    VkPipeline p = VK_NULL_HANDLE;
#ifdef XBASED_DOZEN
    const VkResult r = T.vkCreateGraphicsPipelines(g_hvk.dev, VK_NULL_HANDLE, 1, &gci, NULL, &p);
    if (r != VK_SUCCESS) {
        hle_log("xbased-hle-back", "present: a pipeline failed: %d", r);
#else
    if (T.vkCreateGraphicsPipelines(g_hvk.dev, VK_NULL_HANDLE, 1, &gci, NULL, &p) != VK_SUCCESS) {
#endif
        p = VK_NULL_HANDLE;
    }
    return p;
}

/* Its descriptor pool (the textures', each frame's), shaders, and white. */
static bool ov_init(void)
{
    if (g_ov.inited) {
        return g_ov.ok;
    }
    g_ov.inited = true;
    const uint32_t sets = OV_TEX_MAX + PS_FRAMES * 12;
    VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * sets },   /* g_ps.dsl's three */
                                   { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, sets } };
    VkDescriptorPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT, .maxSets = sets,
        .poolSizeCount = 2, .pPoolSizes = ps };
    if (T.vkCreateDescriptorPool(g_hvk.dev, &pci, NULL, &g_ov.dp) != VK_SUCCESS) {
        hle_log("xbased-hle-back", "present: no overlay (descriptor pool)");
        return false;
    }
    for (unsigned i = 0; i < PS_FRAMES; i++) {
        VkDescriptorSetLayout l[12];
        for (unsigned k = 0; k < 12; k++) {
            l[k] = g_ps.dsl;
        }
        VkDescriptorSet s[12];
        VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                            .descriptorPool = g_ov.dp, .descriptorSetCount = 12, .pSetLayouts = l };
        if (T.vkAllocateDescriptorSets(g_hvk.dev, &dai, s) != VK_SUCCESS) {
            hle_log("xbased-hle-back", "present: no overlay (descriptor sets)");
            return false;
        }
        g_ps.fr[i].ovs[0] = s[0];
        g_ps.fr[i].ovs[1] = s[1];
        memcpy(g_ps.fr[i].bset, s + 2, sizeof(g_ps.fr[i].bset));
    }
    g_ov.vs = module(HLE_SHADER_VERTEX, "", k_vs_ov);
    g_ov.fs = module(HLE_SHADER_FRAGMENT, "", k_fs_ov);
    if (!g_ov.vs || !g_ov.fs || !g_ps.pipe[P_KDOWN] || !g_ps.pipe[P_KUP]) {
        hle_log("xbased-hle-back", "present: no overlay (shaders)");
        return false;
    }
    g_ov.tex[0] = (OvTex){ .w = 1, .h = 1, .state = 1 };
    static const uint32_t white = 0xFFFFFFFFu;
    hle_ov_tex_put(0, 0, 0, 1, 1, &white, 4);
    g_ov.ok = true;
    hle_log("xbased-hle-back", "present: overlay ready");
    return true;
}

bool hle_ov_ready(void)
{
    /* the window's swapchain: the overlay draws over it */
    return g_ps.inited && !g_ps.failed && g_ps.sc != VK_NULL_HANDLE && ov_init();
}

/* A host-visible buffer of at least need bytes, mapped (a frame's own: its
 * last submit is done when the frame comes round again). */
static bool host_buf(VkBuffer *b, VkDeviceMemory *m, uint8_t **map, VkDeviceSize *have, VkDeviceSize need,
                     VkBufferUsageFlags use)
{
    if (*b && *have >= need) {
        return true;
    }
    if (*b) {
        T.vkDestroyBuffer(g_hvk.dev, *b, NULL);
        T.vkFreeMemory(g_hvk.dev, *m, NULL);
        *b = VK_NULL_HANDLE;
        *map = NULL;
        *have = 0;
    }
    need = MAX(need + need / 2, (VkDeviceSize)65536);
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = need, .usage = use };
    if (T.vkCreateBuffer(g_hvk.dev, &bci, NULL, b) != VK_SUCCESS) {
        *b = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements mr;
    T.vkGetBufferMemoryRequirements(g_hvk.dev, *b, &mr);
    const int mt = hle_vk_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    if (mt < 0 || T.vkAllocateMemory(g_hvk.dev, &mai, NULL, m) != VK_SUCCESS) {
        T.vkDestroyBuffer(g_hvk.dev, *b, NULL);
        *b = VK_NULL_HANDLE;
        return false;
    }
    if (T.vkBindBufferMemory(g_hvk.dev, *b, *m, 0) != VK_SUCCESS ||
        T.vkMapMemory(g_hvk.dev, *m, 0, VK_WHOLE_SIZE, 0, (void **)map) != VK_SUCCESS) {
        T.vkDestroyBuffer(g_hvk.dev, *b, NULL);
        T.vkFreeMemory(g_hvk.dev, *m, NULL);
        *b = VK_NULL_HANDLE;
        return false;
    }
    *have = need;
    return true;
}

/* opaque: a game's frame, whose alpha is the game's own business (Burnout 3's
 * is its bloom's: the picture held over a state's load had holes) */
static bool ov_make(OvTex *t, bool opaque)
{
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { t->w, t->h, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (T.vkCreateImage(g_hvk.dev, &ici, NULL, &t->img) != VK_SUCCESS) {
        t->img = VK_NULL_HANDLE;
        return false;
    }
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vci.components.a = opaque ? VK_COMPONENT_SWIZZLE_ONE : VK_COMPONENT_SWIZZLE_IDENTITY;
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = g_ov.dp, .descriptorSetCount = 1,
                                        .pSetLayouts = &g_ps.dsl };
    if (!hle_vk_image_memory(t->img, &t->mem, "memory (window's pictures)")) {
        T.vkDestroyImage(g_hvk.dev, t->img, NULL);
        t->img = VK_NULL_HANDLE;
        return false;
    }
    if (T.vkCreateImageView(g_hvk.dev, &vci, NULL, &t->view) != VK_SUCCESS ||
        T.vkAllocateDescriptorSets(g_hvk.dev, &dai, &t->set) != VK_SUCCESS) {
        T.vkDestroyImage(g_hvk.dev, t->img, NULL);
        T.vkFreeMemory(g_hvk.dev, t->mem, NULL);
        t->img = VK_NULL_HANDLE;
        return false;
    }
    set_src(&g_ps.fr[0], t->set, t->view);
    t->fresh = true;
    return true;
}

static void ov_destroy(OvTex *t)
{
    if (t->img) {
        T.vkFreeDescriptorSets(g_hvk.dev, g_ov.dp, 1, &t->set);
        T.vkDestroyImageView(g_hvk.dev, t->view, NULL);
        T.vkDestroyImage(g_hvk.dev, t->img, NULL);
        T.vkFreeMemory(g_hvk.dev, t->mem, NULL);
    }
    memset(t, 0, sizeof(*t));
}

/* The picture the window shows now (the game's frame as last presented,
 * without the overlay) copied into a new overlay texture: the app's thread,
 * between presents (the run's last frame cross-faded into what comes next).
 * One submit of its own on the queue, after the frame's (the one queue
 * orders them), waited for here. */
uint32_t hle_ov_tex_from_screen(uint32_t *w, uint32_t *h)
{
    if (w) {
        *w = 0;
    }
    if (h) {
        *h = 0;
    }
    if (!g_ov.ok || g_ps.using || !g_ps.have || !hle_vk_ready() || hle_vk_lost()) {
        return 0;
    }
    hle_disp_use_begin();               /* the display's images stay until the copy is done */
    uint32_t id = 0;
    if (g_ps.f.gen == hle_disp_gen() && g_ps.f.img) {
        id = hle_ov_tex_new(g_ps.f.w, g_ps.f.h);
    }
    OvTex *t = id ? &g_ov.tex[id] : NULL;
    if (t && !ov_make(t, true)) {
        memset(t, 0, sizeof(*t));
        id = 0;
        t = NULL;
    }
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool ok = false;
    if (t) {
        t->state = 2;                   /* written whole below: no clear */
        t->fresh = false;
        VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                                        .queueFamilyIndex = g_hvk.qfam };
        VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                           .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
        VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        if (T.vkCreateCommandPool(g_hvk.dev, &pci, NULL, &pool) == VK_SUCCESS &&
            (ai.commandPool = pool, T.vkAllocateCommandBuffers(g_hvk.dev, &ai, &cb) == VK_SUCCESS) &&
            T.vkCreateFence(g_hvk.dev, &fci, NULL, &fence) == VK_SUCCESS &&
            T.vkBeginCommandBuffer(cb, &bi) == VK_SUCCESS) {
            /* the frame's image: drawn and sampled before (ALL_COMMANDS), read
             * by the copy, then sampled again as it was */
            barrier(cb, g_ps.f.img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, hle_any_write(),
                    VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            barrier(cb, t->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkImageCopy r = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                              .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                              .extent = { t->w, t->h, 1 } };
            T.vkCmdCopyImage(cb, g_ps.f.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->img,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
            barrier(cb, g_ps.f.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            barrier(cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            if (T.vkEndCommandBuffer(cb) == VK_SUCCESS) {
                VkCommandBufferSubmitInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                                                  .commandBuffer = cb };
                VkSubmitInfo2 si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1,
                                     .pCommandBufferInfos = &cbi };
                hle_vk_queue_lock();
                VkResult vr = T.vkQueueSubmit2(g_hvk.queue, 1, &si, fence);
                hle_vk_queue_unlock();
                ok = vr == VK_SUCCESS;
                if (ok) {
                    vr = T.vkWaitForFences(g_hvk.dev, 1, &fence, VK_TRUE, 2000000000ull);
                    if (vr != VK_SUCCESS) {
                        /* not done in 2 s: the copy may still run, its
                         * buffer and fence are let go of, not destroyed */
                        hle_vk_check(vr, "the screen's copy");
                        fence = VK_NULL_HANDLE;
                        pool = VK_NULL_HANDLE;
                    }
                } else {
                    hle_vk_check(vr, "the screen's copy");
                }
            }
        }
    }
    if (fence) {
        T.vkDestroyFence(g_hvk.dev, fence, NULL);
    }
    if (pool) {
        T.vkDestroyCommandPool(g_hvk.dev, pool, NULL);
    }
    hle_disp_use_end();
    if (t && !ok) {
        ov_destroy(t);                  /* (nothing samples it yet) */
        id = 0;
        t = NULL;
    }
    if (t) {
        if (w) {
            *w = t->w;
        }
        if (h) {
            *h = t->h;
        }
    }
    return id;
}

static bool rects_meet(const OvPut *a, const OvPut *b)
{
    return a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h && b->y < a->y + a->h;
}

/* Textures gone, made, cleared and written, before the passes (with no
 * overlay up too: what one left goes). */
static void ov_textures(VkCommandBuffer cb, PsFrame *f)
{
    g_ov.dirty = false;
    for (uint32_t i = 1; i < OV_TEX_MAX; i++) {
        OvTex *t = &g_ov.tex[i];
        if (t->state == 3) {
            if (hle_tl_sem_wait(g_ps.tl, t->dead_at, 0) == VK_SUCCESS) {
                ov_destroy(t);
            } else {
                g_ov.dirty = true;      /* still sampled: a later refresh */
            }
        }
    }
    bool any = false;
    for (uint32_t i = 0; i < OV_TEX_MAX; i++) {
        OvTex *t = &g_ov.tex[i];
        if (t->state == 1) {
            if (!ov_make(t, false)) {
                hle_log("xbased-hle-back", "present: no %ux%u overlay texture", t->w, t->h);
            }
            t->state = 2;               /* drawn as nothing if it failed */
        }
        any |= t->fresh;
    }
    VkDeviceSize bytes = 0;
    for (uint32_t i = 0; i < g_ov.nput; i++) {
        bytes += (VkDeviceSize)g_ov.put[i].w * g_ov.put[i].h * 4;
    }
    if (!any && !bytes) {
        return;
    }
    if (bytes && !host_buf(&f->stage, &f->stage_mem, &f->stage_map, &f->stage_size, bytes,
                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
        bytes = 0;                      /* nothing written this refresh: tried again next */
    }
    bool touched[OV_TEX_MAX] = { false };
    for (uint32_t i = 0; i < OV_TEX_MAX; i++) {
        OvTex *t = &g_ov.tex[i];
        if (t->img && t->fresh) {
            barrier(cb, t->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT);
            static const VkClearColorValue clear = { { 0, 0, 0, 0 } };
            const VkImageSubresourceRange rr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            T.vkCmdClearColorImage(cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &rr);
            touched[i] = true;
        }
    }
    if (bytes) {
        for (uint32_t i = 0; i < g_ov.nput; i++) {
            OvTex *t = &g_ov.tex[g_ov.put[i].id];
            if (t->img && !touched[g_ov.put[i].id]) {
                barrier(cb, t->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                        VK_ACCESS_2_TRANSFER_WRITE_BIT);
                touched[g_ov.put[i].id] = true;
            }
        }
        /* after the clears; and a write over an earlier one of this batch after it */
        VkMemoryBarrier2 mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                .srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                                .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                .dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                                .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT };
        VkDependencyInfo di = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                .pMemoryBarriers = &mb };
        if (any) {
            T.vkCmdPipelineBarrier2(cb, &di);
        }
        VkDeviceSize off = 0;
        for (uint32_t i = 0; i < g_ov.nput; i++) {
            const OvPut *p = &g_ov.put[i];
            const VkDeviceSize n = (VkDeviceSize)p->w * p->h * 4;
            memcpy(f->stage_map + off, p->px, (size_t)n);
            OvTex *t = &g_ov.tex[p->id];
            if (t->img) {
                for (uint32_t j = 0; j < i; j++) {
                    if (g_ov.put[j].id == p->id && rects_meet(&g_ov.put[j], p)) {
                        T.vkCmdPipelineBarrier2(cb, &di);
                        break;
                    }
                }
                VkBufferImageCopy r = { .bufferOffset = off,
                                        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                        .imageOffset = { (int32_t)p->x, (int32_t)p->y, 0 },
                                        .imageExtent = { p->w, p->h, 1 } };
                T.vkCmdCopyBufferToImage(cb, f->stage, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
            }
            off += n;
        }
        for (uint32_t i = 0; i < g_ov.nput; i++) {
            g_free(g_ov.put[i].px);
        }
        g_ov.nput = 0;
    }
    for (uint32_t i = 0; i < OV_TEX_MAX; i++) {
        if (touched[i]) {
            barrier(cb, g_ov.tex[i].img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            g_ov.tex[i].fresh = false;
        }
    }
}

static uint64_t mix64(uint64_t h, uint64_t v)
{
    return (h ^ v) * 0x100000001B3ull;
}

/* The picture into comp as the window would show it (p over rect from
 * `from`, in sight there), and its blur, each when what it shows changed. */
static void ov_scene(VkCommandBuffer cb, PsFrame *f, unsigned p, const float pc_in[8], const float sight[4],
                     VkImageView from, uint64_t key)
{
    const uint32_t ww = g_ps.wsize.width, wh = g_ps.wsize.height;
    uint64_t k = 0xCBF29CE484222325ull;
    k = mix64(k, g_ps.have ? g_ps.serial : 0);
    k = mix64(k, key);
    k = mix64(k, (uint64_t)ww << 32 | wh);
    k = mix64(k, g_ps.ramp_gen);
    k = mix64(k, g_ps.cal);
    k = mix64(k, (uint64_t)g_crt << 32 | (uint64_t)g_ps.fmt);
    k = mix64(k, g_look_serial);
    for (unsigned i = 0; i < 4; i++) {
        uint32_t at[2];
        memcpy(&at[0], &pc_in[i], 4);
        memcpy(&at[1], &sight[i], 4);
        k = mix64(k, (uint64_t)at[0] << 32 | at[1]);
    }
    if (!img_target(&g_ov.comp, ww, wh, g_ps.fmt, "overlay")) {
        return;
    }
    if (k != g_ov.comp_key || !g_ov.comp.serial) {
        barrier(cb, g_ov.comp.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        rendering(cb, g_ov.comp.view, ww, wh, true);
        if (g_ps.have && g_ps.pipe[p]) {
            /* (the window pass isn't drawn under a cover) */
            quad_sight(cb, f, SET_WINDOW, g_ps.pipe[p], from, pc_in, ww, wh, sight);
        }
        T.vkCmdEndRendering(cb);
        barrier(cb, g_ov.comp.img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        g_ov.comp_key = k;
        g_ov.comp.serial = 1;           /* it holds a picture (made again: 0) */
    }
    set_src(f, f->ovs[0], g_ov.comp.view);
    if (!g_ov.blur) {
        return;
    }
    bool chain = true;
    for (unsigned i = 0; i < OV_BLUR && chain; i++) {
        chain = img_target(&g_ov.chain[i], MAX(ww >> (i + 1), 1u), MAX(wh >> (i + 1), 1u), g_ps.fmt, "blur");
        chain = chain && g_ov.chain[i].serial;
    }
    if (k != g_ov.blur_key || !chain) {
        for (unsigned i = 0; i < OV_BLUR; i++) {
            if (!img_target(&g_ov.chain[i], MAX(ww >> (i + 1), 1u), MAX(wh >> (i + 1), 1u), g_ps.fmt, "blur")) {
                return;
            }
        }
        unsigned s = 0;
        VkImageView src = g_ov.comp.view;
        uint32_t sw = ww, sh = wh;
        for (unsigned i = 0; i < OV_BLUR; i++) {      /* down */
            const float extra[4] = { 1.0f / (float)sw, 1.0f / (float)sh, 0, 0 };
            img_pass_ds(cb, f, f->bset[s++], &g_ov.chain[i], g_ps.pipe[P_KDOWN], src, extra);
            src = g_ov.chain[i].view;
            sw = g_ov.chain[i].w;
            sh = g_ov.chain[i].h;
            g_ov.chain[i].serial = 1;
        }
        for (int i = OV_BLUR - 2; i >= 0; i--) {     /* and up, into the larger */
            const float extra[4] = { 1.0f / (float)g_ov.chain[i].w, 1.0f / (float)g_ov.chain[i].h, 0, 0 };
            img_pass_ds(cb, f, f->bset[s++], &g_ov.chain[i], g_ps.pipe[P_KUP], g_ov.chain[i + 1].view, extra);
        }
        g_ov.blur_key = k;
    }
    set_src(f, f->ovs[1], g_ov.chain[0].view);
}

/* The overlay's vertices into this frame's buffer (once a refresh: the
 * targets' pass and the window's share it). */
static bool ov_verts(VkCommandBuffer cb, PsFrame *f, bool *done)
{
    if (!*done) {
        const VkDeviceSize n = (VkDeviceSize)g_ov.nv * sizeof(HleOvVert);
        if (!host_buf(&f->vbuf, &f->vmem, &f->vmap, &f->vsize, n, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) {
            return false;
        }
        memcpy(f->vmap, g_ov.v, (size_t)n);
        *done = true;
    }
    const VkDeviceSize zero = 0;
    T.vkCmdBindVertexBuffers(cb, 0, 1, &f->vbuf, &zero);
    return true;
}

static void ov_cmds(VkCommandBuffer cb, PsFrame *f, uint32_t from, uint32_t to, uint32_t target, VkPipeline pipe[3],
                    uint32_t iw, uint32_t ih, const float pc[8], bool scene_ok);

/* The overlay's commands drawn into textures (the interface's layers),
 * before the window pass that samples them: each target cleared at its
 * first run of commands, then drawn; a texture not made is left out. */
static void ov_targets(VkCommandBuffer cb, PsFrame *f, bool scene_ok, bool *vdone)
{
    uint32_t i = 0;
    while (i < g_ov.nc && !g_ov.c[i].target) {
        i++;
    }
    if (i == g_ov.nc || !ov_verts(cb, f, vdone)) {
        return;
    }
    for (unsigned k = 0; k < 3; k++) {
        if (!g_ov.tpipe[k]) {
            g_ov.tpipe[k] = ov_pipeline(VK_FORMAT_R8G8B8A8_UNORM, k);
        }
    }
    bool begun[OV_TEX_MAX] = { false };
    while (i < g_ov.nc) {
        const uint32_t id = g_ov.c[i].target;
        uint32_t end = i + 1;
        while (end < g_ov.nc && g_ov.c[end].target == id) {
            end++;
        }
        OvTex *t = id < OV_TEX_MAX ? &g_ov.tex[id] : NULL;
        if (id && t && t->state == 2 && t->img) {
            const bool first = !begun[id];
            begun[id] = true;
            barrier(cb, t->img, first ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            VkRenderingAttachmentInfo ca = {
                .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = t->view,
                .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                .loadOp = first ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = { .color = { { 0, 0, 0, 0 } } } };
            VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                                   .renderArea = { { 0, 0 }, { t->w, t->h } }, .layerCount = 1,
                                   .colorAttachmentCount = 1, .pColorAttachments = &ca };
            T.vkCmdBeginRendering(cb, &ri);
            const float pc[8] = { 2.0f / (float)t->w, 2.0f / (float)t->h, 0, 0, 0, 0, 0, 0 };
            ov_cmds(cb, f, i, end, id, g_ov.tpipe, t->w, t->h, pc, scene_ok);
            T.vkCmdEndRendering(cb);
            barrier(cb, t->img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        i = end;
        while (i < g_ov.nc && !g_ov.c[i].target) {
            i++;
        }
    }
}

/* The overlay's window triangles into the window pass open (iw x ih). */
static void ov_draw(VkCommandBuffer cb, PsFrame *f, uint32_t iw, uint32_t ih, bool scene_ok, bool *vdone)
{
    if (g_ps.fmt != g_ov.pipe_fmt) {
        for (unsigned i = 0; i < 3; i++) {
            if (g_ov.pipe[i]) {
                T.vkDestroyPipeline(g_hvk.dev, g_ov.pipe[i], NULL);
            }
            g_ov.pipe[i] = ov_pipeline(g_ps.fmt, i);
        }
        g_ov.pipe_fmt = g_ps.fmt;
    }
    if (!ov_verts(cb, f, vdone)) {
        return;
    }
    const float ww = (float)g_ps.wsize.width, wh = (float)g_ps.wsize.height;
    const float pc[8] = { 2.0f / ww, 2.0f / wh, 0, 0, 0, 0, 0, 0 };
    ov_cmds(cb, f, 0, g_ov.nc, 0, g_ov.pipe, iw, ih, pc, scene_ok);
}

/* Commands from..to of one target among them (the window's: 0) into the
 * rendering open, iw x ih. */
static void ov_cmds(VkCommandBuffer cb, PsFrame *f, uint32_t from, uint32_t to, uint32_t target, VkPipeline pipe[3],
                    uint32_t iw, uint32_t ih, const float pc[8], bool scene_ok)
{
    const VkViewport vp = ps_viewport(iw, ih);
    T.vkCmdSetViewport(cb, 0, 1, &vp);
    uint32_t bound = ~0u;
    for (uint32_t i = from; i < to; i++) {
        const HleOvCmd *c = &g_ov.c[i];
        if (c->target != target || !c->count || c->first + c->count > g_ov.nv || c->blend > HLE_OV_PREMUL ||
            !pipe[c->blend]) {
            continue;
        }
        VkDescriptorSet ds;
        if (c->tex == HLE_OV_SCENE || c->tex == HLE_OV_SCENE_BLUR) {
            if (!scene_ok || (c->tex == HLE_OV_SCENE_BLUR && g_ov.blur_key != g_ov.comp_key)) {
                continue;
            }
            ds = f->ovs[c->tex == HLE_OV_SCENE ? 0 : 1];
        } else if (c->tex < OV_TEX_MAX && (!target || c->tex != target) && g_ov.tex[c->tex].state == 2 &&
                   g_ov.tex[c->tex].img) {
            ds = g_ov.tex[c->tex].set;     /* (a target's own texture never: it's being drawn) */
        } else {
            continue;
        }
        if (c->blend != bound) {
            T.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe[c->blend]);
            ps_push(cb, pc);
            bound = c->blend;
        }
        VkRect2D sc = { { 0, 0 }, { iw, ih } };
        if (c->clip[2] > 0 && c->clip[3] > 0) {
            const int32_t x0 = MAX(c->clip[0], 0), y0 = MAX(c->clip[1], 0);
            const int32_t x1 = MIN(c->clip[0] + c->clip[2], (int32_t)iw);
            const int32_t y1 = MIN(c->clip[1] + c->clip[3], (int32_t)ih);
            if (x1 <= x0 || y1 <= y0) {
                continue;
            }
            sc = (VkRect2D){ { x0, y0 }, { (uint32_t)(x1 - x0), (uint32_t)(y1 - y0) } };
        }
        sc = ps_rect(sc, iw, ih);
        T.vkCmdSetScissor(cb, 0, 1, &sc);
        T.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ps.pl, 0, 1, &ds, 0, NULL);
        T.vkCmdDraw(cb, c->count, 1, c->first, 0);
    }
}

static bool g_smooth2d_draw;            /* the frame's 2D draws read smoothly (hle_present_end) */

bool hle_present_smooth2d(void)
{
    return __atomic_load_n(&g_smooth2d_draw, __ATOMIC_RELAXED);
}

/* On a display of a fixed rate, a present made once its pass is done goes on
 * the vsync after it more surely than one that waits for the pass on the
 * GPU: at 60 fps on a GeForce RTX 4080 at 240 Hz, 11 and 26 intervals of 600
 * a refresh off (Crazy Taxi 3, Ninja Gaiden Black) instead of ~30 and ~35.
 * So a pass that takes a moment is waited for there, up to WAIT_BRIEF_NS,
 * and no longer: always to its end, 26 and 41. One that takes longer has the GPU
 * behind it, and meanwhile the game queues more, which the present would go
 * behind (present_waits_on's Radeon): no wait then for the next pictures,
 * twice as many each time it happens again, up to WAIT_SKIP_MAX. */
#define WAIT_BRIEF_NS 2000000
#define WAIT_SKIP 64
#define WAIT_SKIP_MAX 4096

static bool g_by_vsync;

void hle_present_by_vsync(bool on)
{
    g_by_vsync = on;
}

static void wait_brief(uint64_t value)
{
    static unsigned s_skip, s_next = WAIT_SKIP;
    if (s_skip) {
        s_skip--;
    } else if (hle_tl_sem_wait(g_ps.tl, value, WAIT_BRIEF_NS) == VK_TIMEOUT) {
        s_skip = s_next;
        s_next = MIN(s_next * 2, WAIT_SKIP_MAX);
    } else {
        s_next = WAIT_SKIP;
    }
}

#ifdef PRESENT_WAIT
/* A limiter holds vkQueuePresentKHR until its rate has room for one more
 * (RivaTuner's, a driver's own), and a driver may until the display has. Where
 * the presents share the render thread's queue (no other in the family, AMD's
 * and Intel's: own_queue), its lock is held meanwhile, and that thread waits
 * for it with the game's next work to send. So where the last calls were held
 * the wait is ours, before the call and out of the lock, until the shortest
 * time between two of them is almost over. One now and then goes without it,
 * to see whether they still are. */
#define HOLD_NS    2000000              /* a call that long was held, */
#define HOLD_LEFT  1000000              /* what of it is left to the call, */
#define HOLD_AGAIN 600                  /* and the calls until one goes without: twice as many each time it was held */
static struct {
    unsigned chain;                     /* the swapchain it is so for, */
    uint64_t from;                      /* ... its first call */
    uint64_t every;                     /* the calls held end this far apart (0: they aren't held) */
    unsigned left, again;
} g_hold;

/* Before a call: how long it waited (ns); -1: the call to see by */
static int64_t hold_wait(void)
{
    if (g_hold.chain != g_ps.chain) {
        g_hold.chain = g_ps.chain;
        g_hold.from = g_calls;
        g_hold.every = 0;
    }
    if (!g_hold.every) {
        unsigned held = 0;
        uint64_t every = 0;
        for (uint64_t i = g_calls - 1; g_calls >= g_hold.from + CALLS_KEPT && i > g_calls - CALLS_KEPT; i--) {
            const uint64_t apart = g_call[i % CALLS_KEPT].end - g_call[(i - 1) % CALLS_KEPT].end;
            held += g_call[i % CALLS_KEPT].took >= HOLD_NS;
            every = !every || apart < every ? apart : every;
        }
        if (held < CALLS_KEPT * 3 / 4) {
            return 0;
        }
        HLE_RUN_STATIC(unsigned, s_logged, 0)
        if (s_logged++ < 4) {
            hle_log("xbased-hle-back", "present: the calls are held (%.1f ms from one to the next): waited for before them",
                    every / 1e6);
        }
        g_hold.every = every;
        g_hold.left = g_hold.again = HOLD_AGAIN;
    }
    if (!g_hold.left--) {
        return -1;
    }
    const uint64_t now = mono_ns(), till = g_call[(g_calls - 1) % CALLS_KEPT].end + g_hold.every - HOLD_LEFT;
    if (g_hold.every <= HOLD_LEFT || till <= now || till > now + g_hold.every) {
        return 0;
    }
    const struct timespec ts = {(time_t)(till / 1000000000ull), (long)(till % 1000000000ull)};
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    return (int64_t)(mono_ns() - now);
}

/* The call to see by took ns */
static void hold_seen(int64_t ns)
{
    g_hold.from = g_calls;
    g_hold.every = ns >= HOLD_NS ? g_hold.every : 0;
    g_hold.left = g_hold.again = MIN(g_hold.again * 2, HOLD_AGAIN * 64);
}
#endif

/* An image drawn, to the display */
static VkResult hand_over(uint32_t idx, uint64_t id)
{
    VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                            .waitSemaphoreCount = hle_quirk(HLE_QUIRK_PRESENT_CPU_WAIT) ? 0 : 1,
                            .pWaitSemaphores = &g_ps.drawn[idx], .swapchainCount = 1,
                            .pSwapchains = &g_ps.sc, .pImageIndices = &idx };
#ifdef PRESENT_WAIT
    const VkPresentIdKHR id1 = { .sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .swapchainCount = 1, .pPresentIds = &id };
    const VkPresentId2KHR id2 = { .sType = VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR, .swapchainCount = 1, .pPresentIds = &id };
    if (g_hvk.caps.present_wait) {
        pi.pNext = g_hvk.caps.present_wait == 1 ? (const void *)&id1 : &id2;
    }
    const int64_t waited = own_queue() ? 0 : hold_wait();
#else
    const int64_t waited = 0;
#endif
    if (!own_queue()) {
        hle_vk_queue_lock();
    }
    const int64_t t0 = hle_now_ns();
    const VkResult r = T.vkQueuePresentKHR(g_hvk.present, &pi);
    const int64_t took = hle_now_ns() - t0;
    g_present_ns += took;
    g_call[g_calls % CALLS_KEPT].end = mono_ns();
    g_call[g_calls++ % CALLS_KEPT].took = (uint64_t)(took + MAX(waited, 0));
#ifdef PRESENT_WAIT
    if (waited < 0) {
        hold_seen(took);
    }
#endif
    if (!own_queue()) {
        hle_vk_queue_unlock();
    }
    g_out = id;
#ifdef PRESENT_WAIT
#ifdef __linux__
    const bool vblank = !g_ps.repeats && g_ps.vmode == 1;
#else
    const bool vblank = false;
#endif
    if ((r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) && on_known() &&
        (g_ps.repeats || vblank || (g_ps.vmode && g_ps.nimg > PS_IMAGES))) {
        pw_ask(id, vblank);
    }
#endif
    if (r == VK_ERROR_OUT_OF_DATE_KHR || (r == VK_SUBOPTIMAL_KHR && g_ps.follows)) {
        g_ps.stale = true;
    } else if (r == VK_ERROR_SURFACE_LOST_KHR) {
        lose_window();
    } else if (r != VK_SUBOPTIMAL_KHR && !hle_vk_check(r, "vkQueuePresentKHR")) {
        image_kept(NULL);
    }
    return r;
}

void hle_present_end(const HleFitIn *want, const HleFit *fit, bool fxaa, int upscale, bool average, int down,
                     uint64_t key)
{
    g_ps.shown = false;
    /* the presets (hle_present_set_presets): the tube's scales the picture
     * into its place itself, from the console's lines (no FXAA, FSR,
     * downsampling or built-in CRT filter); the signal's alone goes on
     * through the window's pass as the frame would */
    sl_sync();
    HleSlang *const tube = g_ps.have ? g_sl.run[SL_TUBE] : NULL;
#ifdef PS_TURNS
    g_tube_on = tube != NULL;           /* (another swapchain at the next begin when it changes) */
#endif
    const bool presets = g_ps.have && (g_sl.run[SL_SIG] || tube) && g_ps.pipe[P_SLIN];
    if (tube) {
        fxaa = false;
        upscale = HLE_UPSCALE_BILINEAR;
    }
    if (presets) {
        down = 0;
    }
    const int crt = tube ? 0 : g_crt;
    PsFrame *f = &g_ps.fr[g_ps.cur];
    const uint32_t ww = g_ps.wsize.width, wh = g_ps.wsize.height, iw = g_ps.ext.width, ih = g_ps.ext.height - g_ps.top;
    uint8_t rgb[3][256];
    bool identity;
    const uint64_t cal = __atomic_load_n(&g_cal, __ATOMIC_RELAXED);
    bool remake = cal != g_ps.cal;
    if (hle_disp_gamma(rgb, &identity, &g_ps.ramp_gen)) {
        for (unsigned i = 0; i < 256; i++) {
            for (unsigned c = 0; c < 3; c++) {
                g_ps.base[c][i] = identity ? (uint8_t)i : rgb[c][i];
            }
        }
        remake = true;
    }
    if (remake) {
        /* the game's ramp, then the calibration (#692) */
        const HleCalib hc = cal_unpack(cal);
        uint8_t curve[256];
        hle_calib_curve(&hc, curve);
        g_ps.cal = cal;
        g_ps.sat = hle_calib_sat(&hc);
        for (unsigned i = 0; i < 256; i++) {
            for (unsigned c = 0; c < 3; c++) {
                g_ps.ramp[c][i] = curve[g_ps.base[c][i]];
            }
        }
        for (unsigned i = 0; i < PS_FRAMES; i++) {
            g_ps.fr[i].ramp_stale = true;  /* a new ramp shows now, with no new frame */
        }
    }
    pthread_mutex_lock(&g_look_lock);
    if (memcmp(g_look, g_look_want, sizeof(g_look)) != 0) {
        memcpy(g_look, g_look_want, sizeof(g_look));
        g_look_serial++;
        for (unsigned i = 0; i < PS_FRAMES; i++) {
            g_ps.fr[i].ramp_stale = true;
        }
    }
    pthread_mutex_unlock(&g_look_lock);
    if (f->ramp_stale) {
        memcpy(g_ps.ubo_map + (size_t)g_ps.cur * PS_RAMP, g_ps.ramp, 768);
        const float k[4] = {g_ps.sat, 0.0f, 0.0f, 0.0f};
        memcpy(g_ps.ubo_map + (size_t)g_ps.cur * PS_RAMP + 768, k, sizeof(k));
        memcpy(g_ps.ubo_map + (size_t)g_ps.cur * PS_RAMP + 768 + 16, g_look, sizeof(g_look));
        f->ramp_stale = false;
    }
    T.vkResetCommandPool(g_hvk.dev, f->pool, 0);
    VkCommandBuffer cb = f->cb;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    T.vkBeginCommandBuffer(cb, &bi);
    VkImageView src = g_ps.have ? g_ps.f.view : VK_NULL_HANDLE;
    bool fxaa_done = false;
    /* The frame's writes need no barrier here: each writer of a display
     * image (the swap's blit, the gamma pass, the overlay) ends with one
     * into SHADER_READ_ONLY over all later commands of the queue, ours too
     * (a second queue: the CPU saw the frame complete before it was
     * presented). A barrier of our own drained the GPU at every refresh. */
    /* The 2D smoothing (#582) is the draws' own (shader/ff.h HLE_TEX_SMOOTH2D): with
     * the picture scaled up bilinearly or by FSR; nearest and integer
     * scaling keep the console's pixels square, the presets and the CRT
     * filter take the console's lines, downsampling to 1x too. */
    __atomic_store_n(&g_smooth2d_draw, (upscale == HLE_UPSCALE_BILINEAR || upscale == HLE_UPSCALE_FSR) &&
                     !presets && !crt && down != 1, __ATOMIC_RELAXED);
    if (g_ps.have && fxaa && g_ps.pipe[P_FXAA]) {
        if (img_target(&g_ps.fx, g_ps.f.w, g_ps.f.h, VK_FORMAT_R8G8B8A8_UNORM, "FXAA")) {
            if (g_ps.fx.serial != g_ps.serial) {
                static const float none[4];
                img_pass(cb, f, SET_FXAA, &g_ps.fx, g_ps.pipe[P_FXAA], src, none);
                g_ps.fx.serial = g_ps.serial;
            }
            src = g_ps.fx.view;
            fxaa_done = true;
        } else {
            g_ps.pipe[P_FXAA] = VK_NULL_HANDLE;     /* no image for it: FXAA off */
        }
    }
    /* downsampling: a frame at a render scale above `down` averaged into
     * an image at the console's resolution times it, which goes on as the
     * frame (a new frame, FXAA's or not, or a new size: made again) */
    uint32_t fw = g_ps.f.w, fh = g_ps.f.h, dw = 0, dh = 0;
    const int scale = (int)g_hle_rscale;       /* the scale its slots were made at */
    if (g_ps.have && down > 0 && scale > down && g_ps.pipe[P_DOWN]) {
        dw = g_ps.f.w * (uint32_t)down / (uint32_t)scale;
        dh = g_ps.f.h * (uint32_t)down / (uint32_t)scale;
        if (!dw || !dh || dw >= g_ps.f.w || !img_target(&g_ps.dn, dw, dh, VK_FORMAT_R8G8B8A8_UNORM, "downsampling")) {
            dw = dh = 0;
        }
    }
    if (dw) {
        if (g_ps.dn.serial != g_ps.serial || g_ps.dn.fxaa != fxaa_done) {
            const float extra[4] = { (float)g_ps.f.w / (float)dw, (float)g_ps.f.h / (float)dh, 0.0f, 0.0f };
            img_pass(cb, f, SET_DOWN, &g_ps.dn, g_ps.pipe[P_DOWN], src, extra);
            g_ps.dn.serial = g_ps.serial;
            g_ps.dn.fxaa = fxaa_done;
        }
        src = g_ps.dn.view;
        fw = dw;
        fh = dh;
    }
    /* The frame's place (vk/fit.h). With integer scaling (#541), at whole
     * multiples of its pixels and on whole pixels of the window's image,
     * sampled as nearest neighbours: every pixel of it the same size on the
     * screen. (The presets take the console's.) */
    HleFit at = *fit;
    const uint32_t cw = g_ps.f.w / (uint32_t)MAX(scale, 1), ch = g_ps.f.h / (uint32_t)MAX(scale, 1);
    bool console = false;       /* ... the console's, not the frame's as rendered */
    if (g_ps.have && upscale == HLE_UPSCALE_INTEGER && cw && ch && iw && ih) {
        console = hle_fit_whole(want, iw, ih, (float)(presets ? cw : fw), (float)(presets ? ch : fh), (float)cw,
                                (float)ch, &at);
    }
    g_fit = at;
    /* the presets' input: the part in sight at the console's lines (the
     * signal's preset over it), which goes on as the frame, at its place cut
     * to what's in sight */
    HleSlangImg sl_src = { 0 };
    const float *rect = at.frame;
    bool sl = false;
    if (presets) {
        sl = sl_input(cb, f, src, &at, (uint32_t)((at.sight[2] - at.sight[0]) * 0.5f * (float)iw + 0.5f), &sl_src);
        if (sl) {
            src = sl_src.img == g_sl.mid.img ? g_sl.mid.view : g_sl.in.view;
            fw = sl_src.w;
            fh = sl_src.h;
            rect = at.sight;
        }
    }
    const VkRect2D seen = fit_rect(at.sight, iw, ih);
    /* the frame's pixels per window pixel: over 1 (either axis) averaged
     * down, under 1 scaled up as chosen; FSR's EASU into its image first
     * (a new frame, or a new size), its RCAS on the way into the window */
    const float vw = (rect[2] - rect[0]) * 0.5f * (float)ww, vh = (rect[3] - rect[1]) * 0.5f * (float)wh;
    const float rx = g_ps.have ? (float)fw / vw : 1.0f, ry = g_ps.have ? (float)fh / vh : 1.0f;
    const bool area = (rx > 1.01f || ry > 1.01f || console) && average && g_ps.pipe[P_AREA];
    bool fsr = g_ps.have && !area && !crt && (rx < 0.99f || ry < 0.99f) && upscale == HLE_UPSCALE_FSR &&
               g_ps.pipe[P_EASU] && g_ps.pipe[P_RCAS];
    if (fsr && !img_target(&g_ps.up, (uint32_t)(vw + 0.5f), (uint32_t)(vh + 0.5f), VK_FORMAT_R8G8B8A8_UNORM, "FSR")) {
        g_ps.pipe[P_EASU] = VK_NULL_HANDLE;         /* no image for it: bilinear */
        fsr = false;
    }
    if (fsr && (g_ps.up.serial != g_ps.serial || g_ps.up.fxaa != fxaa_done || g_ps.up.down != (dw != 0))) {
        const float extra[4] = { (float)fw, (float)fh, (float)g_ps.up.w, (float)g_ps.up.h };
        img_pass(cb, f, SET_EASU, &g_ps.up, g_ps.pipe[P_EASU], src, extra);
        g_ps.up.serial = g_ps.serial;
        g_ps.up.fxaa = fxaa_done;
        g_ps.up.down = dw != 0;
    }
    /* the picture's pass: p over the frame's place, from `from` */
    unsigned p = P_BILINEAR;
    float pc[8] = { rect[0], rect[1], rect[2], rect[3], 0.0f, 0.0f, 0.0f, 0.0f };
    VkImageView from = src;
    if (area) {
        p = P_AREA;
        pc[4] = rx;
        pc[5] = ry;
        /* a frame pixel at least, so that an axis scaled up is smooth; with
         * whole multiples just what each pixel covers, the console's stay
         * the same size with hard edges */
        pc[6] = console ? 0.0f : 1.0f;
    } else if (fsr) {
        p = P_RCAS;
        pc[4] = 0.8705506f;                 /* sharpness 0.2 stops: 2^-0.2 (FsrRcasCon, AMD's sample's) */
        from = g_ps.up.view;
    }
    if (crt && g_ps.pipe[P_CRT]) {
        p = P_CRT;
        pc[4] = (float)crt;
        pc[5] = sl ? 1.0f : (float)(dw ? down : hle_host_render_scale());   /* the console's lines: the frame's over it */
        pc[6] = crt_group((float)fh / pc[5], vh);
        from = src;
        /* its glass is the part in sight: the curve and the corners go by it */
        const float w = rect[2] - rect[0], h = rect[3] - rect[1];
        const float glass[4] = { (at.sight[0] - rect[0]) / w, (at.sight[1] - rect[1]) / h,
                                 (at.sight[2] - at.sight[0]) / w, (at.sight[3] - at.sight[1]) / h };
        memcpy(g_ps.ubo_map + (size_t)g_ps.cur * PS_RAMP + 768 + 32, glass, sizeof(glass));
    }
    /* the overlay: its textures first, the picture as one under a cover */
    const bool ov = g_ov.on && ov_init();
    g_ov_shown = ov;
    const bool cover = ov && (g_ov.flags & HLE_OV_COVER);
    bool scene_ok = false;
    if (ov || (g_ov.ok && g_ov.dirty)) {
        ov_textures(cb, f);
    }
    bool ov_vdone = false;       /* the overlay's vertices in this frame's buffer */
    if (ov) {
        if (cover && (g_ov.scene || g_ov.blur)) {
            ov_scene(cb, f, p, pc, at.sight, from, key);
            scene_ok = g_ov.comp.serial != 0;
        }
        ov_targets(cb, f, scene_ok, &ov_vdone);
        g_ov.targets_drawn = true;
    }
    VkImage dst = g_ps.img[g_ps.idx];
    barrier(cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    /* the tube's preset into the window's image, over the part in sight
     * (the rest it clears to black), before the rendering the rest draws in */
    bool tube_drawn = false;
    float tvp[4] = { 0 };
    /* this refresh's subframe; with black frame insertion (#697) the last
     * ones black, the overlay over them as over the others (not under a
     * menu, nor for a screenshot) */
    const uint32_t bfi = __atomic_load_n(&g_bfi, __ATOMIC_RELAXED);
    if ((sl && tube && !cover) || bfi) {
        sl_subframe();
    }
    const uint32_t blacks = bfi < g_sl.cur_nsub ? bfi : g_sl.cur_nsub - 1;
    const bool black = bfi && !cover && !g_ps.shot_want && g_sl.sub > g_sl.cur_nsub - blacks;
    if (black && sl && g_sl.sub == g_sl.cur_nsub && g_sl.sub_moved) {
        g_sl.frames++;      /* (the shaders' FrameCount, as below) */
    }
    if (sl && tube && !cover && !black) {
        tvp[0] = (float)seen.offset.x;
        tvp[1] = (float)seen.offset.y;
        tvp[2] = (float)MAX(seen.extent.width, 1u);
        tvp[3] = (float)MAX(seen.extent.height, 1u);
        const HleSlangImg out = { dst, g_ps.fmt, iw, ih + g_ps.top };
        const float vp[4] = { tvp[0], tvp[1] + (float)g_ps.top, tvp[2], tvp[3] };
        tube_drawn = hle_slang_frame(tube, cb, g_sl.frames, &sl_src, &out, vp, g_sl.sub, g_sl.cur_nsub, 60.0f);
    }
    bool shot = false;
    if (!g_ps.shot_want && hle_stream_wants && !__atomic_load_n(&g_sj.busy, __ATOMIC_ACQUIRE) && hle_stream_wants()) {
        /* remote play: this refresh's game picture, copied as a screenshot (no file) */
        g_ps.shot_path[0] = 0;
        g_ps.shot_game = true;
        g_ps.shot_want = true;
    }
    if (g_ps.shot_want && !__atomic_load_n(&g_sj.busy, __ATOMIC_ACQUIRE)) {
        if (!g_ps.shot_can) {
            shot_ended(false, "the window's pictures can't be copied (its swapchain has no transfer source)");
            g_ps.shot_want = false;
        } else {
            g_ps.shot_rect = shot_rect(at.sight, iw, ih);
            if (!shot_buf((VkDeviceSize)g_ps.shot_rect.extent.width * g_ps.shot_rect.extent.height * 4)) {
                shot_ended(false, "no memory for its copy");
                g_ps.shot_want = false;
            } else {
                shot = true;
            }
        }
    }
    bool shot_early = false;    /* copied before the frame rate's counter and the overlay */
    g_to_win = true;
    rendering_op(cb, g_ps.view[g_ps.idx], iw, ih, tube_drawn ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR);
    if (g_ps.have && !cover && !black) {
        if (!tube_drawn) {
            g_smp_near = p == P_BILINEAR && (upscale == HLE_UPSCALE_NEAREST || upscale == HLE_UPSCALE_INTEGER);
            quad_sight(cb, f, SET_WINDOW, g_ps.pipe[p], from, pc, iw, ih, at.sight);
            g_smp_near = false;
        }
        if (shot && g_ps.shot_game) {
            /* a screenshot is the game's picture alone: copied here, before
             * the frame rate's counter and the overlay's notices go over it
             * (#787: the last one's "Screenshot saved" was in the next) */
            T.vkCmdEndRendering(cb);
            barrier(cb, dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            shot_copy(cb, dst);
            barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            rendering_op(cb, g_ps.view[g_ps.idx], iw, ih, VK_ATTACHMENT_LOAD_OP_LOAD);
            shot_early = true;
        }
        if (g_osd > 0 && g_ps.pipe[P_OSD]) {
            /* top left, as many digits as the number has (two at least, four
             * at most), each 0.028 of the window's height wide */
            const float dh = 0.045f, dw = dh * 0.62f * (float)wh / (float)ww;
            const int n = (int)(g_osd + 0.5f), cells = n >= 1000 ? 4 : n >= 100 ? 3 : 2;
            float oc[8] = { -0.98f, -0.97f, -0.98f + (float)cells * dw * 2, -0.97f + dh * 2, g_osd, 0, (float)cells, 0 };
            quad(cb, f, SET_OSD, g_ps.pipe[P_OSD], src, oc, iw, ih);
        }
        if (g_osd_ff && g_ps.pipe[P_OSD]) {
            /* fast forward on (#404): its sign top right, three digits wide */
            const float dh = 0.045f, dw = dh * 0.62f * (float)wh / (float)ww;
            float oc[8] = { 0.98f - 3 * dw * 2, -0.97f, 0.98f, -0.97f + dh * 2, 0, 1, 0, 0 };
            quad(cb, f, SET_OSD, g_ps.pipe[P_OSD], src, oc, iw, ih);
        }
        if (sl) {
            const HleSlangImg in = { g_sl.in.img, VK_FORMAT_R8G8B8A8_UNORM, g_sl.in.w, g_sl.in.h };
            if (!tube_drawn) {
                tvp[0] = (float)seen.offset.x;
                tvp[1] = (float)seen.offset.y;
                tvp[2] = (float)seen.extent.width;
                tvp[3] = (float)seen.extent.height;
            }
            sl_log(&in, &sl_src, tvp);
            if (!tube_drawn || g_sl.cur_nsub <= 1 || (g_sl.sub == g_sl.cur_nsub && g_sl.sub_moved)) {
                g_sl.frames++;      /* the shaders' FrameCount: a frame's last subframe done */
            }
        } else {
            log_path(p, fxaa_done, dw, dh, (uint32_t)(vw + 0.5f), (uint32_t)(vh + 0.5f));
        }
    }
    if (ov) {
        ov_draw(cb, f, iw, ih, scene_ok, &ov_vdone);
    }
    T.vkCmdEndRendering(cb);
    g_to_win = false;
    if (shot && !shot_early) {
        barrier(cb, dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        shot_copy(cb, dst);
        barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                VK_PIPELINE_STAGE_2_COPY_BIT, 0, VK_PIPELINE_STAGE_2_NONE, 0);
    } else {
        barrier(cb, dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_NONE, 0);
    }
    T.vkEndCommandBuffer(cb);

    /* The present waits for the pass on the GPU, and the window's thread
     * goes on to the next refresh. Waiting for the pass here, behind the
     * game's frames on the one queue, held the thread past refreshes whenever
     * the GPU was busy, and the next front frame was replaced before it was
     * picked up ("UI missed").
     * HLE_QUIRK_PRESENT_CPU_WAIT: the image is presented once it's drawn,
     * with nothing left to wait for. Presenting with a semaphore to wait on
     * made Android's present ask Qualcomm's driver for a fence over it,
     * which waited (3-6 ms a refresh) with the queue's lock held, the render
     * thread's submits waiting on it; Halo 2 lost 2% of its frames to GL's
     * presenter. The wait is ours there, unlocked. */
    const bool cpu_wait = hle_quirk(HLE_QUIRK_PRESENT_CPU_WAIT);
    const uint64_t value = g_ps.submitted + 1;
    VkSemaphoreSubmitInfo wait = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = f->acquired,
                                   .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT };
    VkSemaphoreSubmitInfo sig[2] = {
        { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_ps.tl, .value = value,
          .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT },
        { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_ps.drawn[g_ps.idx],
          .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT } };
    VkCommandBufferSubmitInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb };
    VkSubmitInfo2 si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = 1,
                         .pWaitSemaphoreInfos = &wait, .commandBufferInfoCount = 1,
                         .pCommandBufferInfos = &cbi, .signalSemaphoreInfoCount = cpu_wait ? 1 : 2,
                         .pSignalSemaphoreInfos = sig };
    hle_vk_queue_lock();
    const int64_t ts0 = hle_now_ns();
    g_ahead[value % AHEAD_KEPT] = hle_tl_submitted();
    VkResult r = T.vkQueueSubmit2(g_hvk.queue, 1, &si, VK_NULL_HANDLE);
    g_submit_ns += hle_now_ns() - ts0;
    hle_vk_queue_unlock();
    if (r == VK_SUCCESS) {
        g_ps.submitted = value;
        f->value = value;
        if (shot) {
            shot_start(value, g_ps.shot_rect.extent.width, g_ps.shot_rect.extent.height);
        }
    } else {
        hle_vk_check(r, "vkQueueSubmit2 (present)");
        image_kept(f);
    }
    if (g_ps.using) {
        g_ps.using = false;
        hle_disp_use_end();
    }
    VkResult pr = r;
    if (r == VK_SUCCESS) {
        const int64_t tw0 = hle_now_ns();
        g_sent = mono_ns();
        if (cpu_wait) {
            wait_value(value);          /* (timed out: presented all the same, or the image stays ours) */
        } else if (g_by_vsync) {
            wait_brief(value);
        }
        g_wait_ns += hle_now_ns() - tw0;
        const uint64_t at = g_at;
        g_at = 0;
        g_pid++;
        __atomic_store_n(&g_pvalue[g_pid % PW_KEPT], value, __ATOMIC_RELEASE);
        if (at > mono_ns() && g_nheld < HELD_MOST) {
            g_held[g_nheld].at = at;
            g_held[g_nheld].id = g_pid;
            g_held[g_nheld++].idx = g_ps.idx;
        } else {
            hle_present_held(UINT64_MAX);
            pr = hand_over(g_ps.idx, g_pid);
        }
    }
    if (pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR) {
        g_ps.shown = true;
        g_ps.shown_key = key;
    }
    g_ps.cur = (g_ps.cur + 1) % PS_FRAMES;
    static int64_t s_t0;
    const int64_t now = hle_now_ns();
    if (!s_t0) {
        s_t0 = now;
    } else if (now - s_t0 >= 10000000000ll) {
        const double s = (now - s_t0) / 1e9;
        hle_log("xbased-hle-back", "present: the queue's lock waited for %.1f ms/s; the presenter's submits "
                "held it %.1f ms/s, its presents %.1f; it waited %.1f ms/s for its passes (%s), %.1f for images",
                hle_vk_queue_wait_ns() / 1e6 / s, g_submit_ns / 1e6 / s, g_present_ns / 1e6 / s,
                g_wait_ns / 1e6 / s,
                hle_quirk(HLE_QUIRK_PRESENT_CPU_WAIT) ? "each before its present" : "the present waits on the GPU",
                g_acquire_ns / 1e6 / s);
        g_submit_ns = g_present_ns = g_wait_ns = g_acquire_ns = 0;
        s_t0 = now;
    }
}
