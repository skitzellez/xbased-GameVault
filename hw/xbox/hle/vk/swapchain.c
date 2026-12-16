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
 * The queue is the render thread's too (hle_vk_queue_lock): queue order
 * puts our reads of a frame after its writes, and the render thread's next
 * write of the slot after our reads (its barriers). The device table is the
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
#include "hw/xbox/hle/vk/share.h"
#include <psapi.h>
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
enum { SET_WINDOW, SET_FXAA, SET_EASU, SET_OSD, SET_DOWN, SET_BLOCK, SET_NEAR, SET_RUN, SET_SMOOTH, SET_SMOOTH_V,
       SET_TILES, SET_TILES2, SET_PICK, PS_SETS };  /* a frame's descriptor sets */
#define PS_RAMP 1024            /* a frame's share of the ramp buffer (768 used) */
#define PS_TILE 32              /* the 2D smoothing's tiles, pixels a side: past FXAA's reach (31) */
#define PS_STR_(x) #x
#define PS_STR(x) PS_STR_(x)    /* PS_TILE in the shaders: a constant divides each pixel's place far faster */

/* the window's pipelines, then those into images of ours (R8G8B8A8) */
enum { P_BILINEAR, P_AREA, P_RCAS, P_CRT, P_OSD, P_KDOWN, P_KUP, P_FXAA, P_EASU, P_DOWN, P_SLIN, P_BLOCK, P_NEAR,
       P_RUN, P_SMOOTH, P_TILES, P_TILES2, P_PICK, P_FXAA_PICK, P_COUNT };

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
    bool smooth;                /* FXAA's, FSR's, downsampling's: made from the 2D smoothing's */
} PsImg;

typedef struct PsFrame {
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkSemaphore acquired;       /* its swapchain image is ready */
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
    VkShaderModule vs, vs_tile, fs[P_COUNT];
    VkPipeline pipe[P_COUNT];
    VkPipeline blk[9];          /* Block's for each render scale (block_pipe()) */
    uint32_t blk_tried;         /* the scales it was made for, failed too */
    VkFormat pipe_fmt;          /* the window pipelines' */
    PsFrame fr[PS_FRAMES];
    unsigned cur;
    /* the window */
    HleWindow *win;
    int64_t lost_ns;            /* its surface was lost then: tried again a while after */
    VkSurfaceKHR surf;
    VkSwapchainKHR sc;
    VkFormat fmt;
    VkExtent2D ext, wsize;      /* the images', the window's */
    uint32_t nimg, idx;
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
     * downsampling's (the console's resolution times it), the 2D
     * smoothing's console pixels (bk, bn, bp: its passes'), frames (sh
     * across, then Pick's whole picture without FXAA, sm both ways: their
     * tiles near 2D shapes alone) and tiles (tc, tm: k_fs_tiles') */
    PsImg fx, up, dn, bk, bn, bp, sh, sm, tc, tm;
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

#ifdef _WIN32
/* the game's frame's pictures (hle_present_set_remote, vk/share.h): its
 * D3D12 images and fences, imported */
static struct {
    bool want, on, failed, checked;
    char token[64];
    HANDLE map, ev, frame;      /* the block, its event, the frame's process (its handles) */
    HANDLE freed_ev;            /* our source's freed moved */
    HleShare *sh;
    int slot;                   /* our source in the block */
    int64_t order, gen;
    uint32_t w, h;
    VkImage img[HLE_SHARE_IMAGES];
    VkDeviceMemory mem[HLE_SHARE_IMAGES];
    VkImageView view[HLE_SHARE_IMAGES];
    uint64_t val[HLE_SHARE_IMAGES];   /* the picture last drawn into each */
    VkSemaphore ready;          /* the frame's fence: our pictures drawn (v) */
    uint64_t v;                 /* pictures so far */
    uint32_t next;
} g_rm;
#endif

/* ---- shaders ---- */

/* rect: x0, y0, x1, y1 in the window's clip space */
static const char k_vs[] =
    "#version 450\n"
    "layout(push_constant) uniform P { vec4 rect; vec4 extra; } pc;\n"
    "layout(location = 0) out vec2 v_uv;\n"
    "void main() {\n"
    "  vec2 c = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);\n"
    "  v_uv = c;\n"
    "  vec2 p = mix(pc.rect.xy, pc.rect.zw, c);\n"
    "  gl_Position = vec4(p, 0.0, 1.0);\n"
    "}\n";
/* every fragment shader's start: its inputs and the gamma ramp (768 bytes,
 * a channel's 256 after another's, as gamma.c's; then k.x, the
 * calibration's saturation) */
static const char k_fs_head[] =
    "#version 450\n"
    "layout(push_constant) uniform P { vec4 rect; vec4 extra; } pc;\n"
    "layout(set = 0, binding = 0) uniform sampler2D u_tex;\n"
    "layout(set = 0, binding = 1, std140) uniform G { uvec4 w[48]; vec4 k; } g;\n"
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
    "  vec2 r = clamp(pc.extra.xy, vec2(1.0), vec2(6.0));\n"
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
/* The 2D smoothing (#582), outside the emulation, on the frame as it came:
 * at a render scale a 2D draw's console pixel is one colour over all its
 * image pixels (shader/ff.h snap2d), a block of extra.x a side on the
 * scale's grid, and a HUD's letters and bars showed those blocks where the
 * console's picture, scaled up bilinearly, was smooth. Over a 3D picture a
 * blended one's blocks are not of one colour: what marks them is the step
 * at their edges, which the picture under them doesn't have.
 * Block (at the console's resolution): each console pixel's right and
 * bottom edge, the frame's pixels on each side of it along all its length
 * (j: the step across it, g: the larger one inside either block next to
 * it, channels summed): r, g its step stands out on the whole (summed over
 * the edge, j at least 1.5 g and 3/255 a pixel); b, a a 2D draw's edge for
 * sure: j over 2 g + 8/255 at every pixel and the same step all along
 * (each within a quarter of their mean and 2/255; a 3D picture's texels
 * and edges that happen to lie on the grid change along it).
 * Its pipelines for each scale have the block's size as a constant (BN,
 * block_pipe()): with it read at run time its loops ran one fetch after
 * another (0.8 to 1 ms a frame at 6x on a Radeon 890M, 0.6 with it a
 * constant, #715); the general one (BN 0) reads extra.x. */
#define K_FS_STEP \
    "int idot(ivec2 a, ivec2 b) { return a.x * b.x + a.y * b.y; }\n" \
    "float sa(vec3 v) { return abs(v.r) + abs(v.g) + abs(v.b); }\n" \
    "vec3 px(ivec2 q) { return texelFetch(u_tex, clamp(q, ivec2(0), textureSize(u_tex, 0) - 1), 0).rgb; }\n"
static const char k_fs_block[] =
    K_FS_STEP
    "layout(constant_id = 0) const int BN = 0;\n"
    "vec2 edge(ivec2 b, int n, ivec2 e) {\n"
    "  ivec2 s = ivec2(1) - e, q0 = b * n + e * n;\n"
    "  if (idot(q0, e) + 1 >= idot(textureSize(u_tex, 0), e)) return vec2(0.0);\n"
    "  float sj = 0.0, sg = 0.0;\n"
    "  vec3 jv = vec3(0.0);\n"
    "  bool sure = true;\n"
    "  for (int i = 0; i < n; i++) {\n"
    "    ivec2 q = q0 + s * i;\n"
    "    vec3 a2 = px(q - 2 * e), a1 = px(q - e), b1 = px(q), b2 = px(q + e);\n"
    "    float j = sa(b1 - a1), g = max(sa(a1 - a2), sa(b2 - b1));\n"
    "    sj += j;\n"
    "    sg += g;\n"
    "    jv += b1 - a1;\n"
    "    sure = sure && j > 2.0 * g + 8.0 / 255.0;\n"
    "  }\n"
    "  jv /= float(n);\n"
    "  for (int i = 0; i < n && sure; i++) {\n"
    "    ivec2 q = q0 + s * i;\n"
    "    sure = sa(px(q) - px(q - e) - jv) <= 0.25 * sa(jv) + 2.0 / 255.0;\n"
    "  }\n"
    "  return vec2(sj >= 1.5 * sg && sj >= float(n) * 3.0 / 255.0 ? 1.0 : 0.0, sure ? 1.0 : 0.0);\n"
    "}\n"
    "void main() {\n"
    "  int n = BN > 0 ? BN : int(pc.extra.x + 0.5);\n"
    "  ivec2 b = ivec2(gl_FragCoord.xy);\n"
    "  vec2 r = edge(b, n, ivec2(1, 0)), d = edge(b, n, ivec2(0, 1));\n"
    "  o = vec4(r.x, d.x, r.y, d.y);\n"
    "}\n";
/* Near: a console pixel is in a 2D shape's place when edges with a step at
 * every pixel lie both across and down within 4 console pixels of it (a
 * letter's, an icon's corners): a 3D edge on the grid's lines (an upright
 * wall's at a level view, 1 in extra.x of them) is one line alone. Out:
 * r, g as Block's, b that. */
static const char k_fs_near[] =
    "void main() {\n"
    "  ivec2 b = ivec2(gl_FragCoord.xy), top = textureSize(u_tex, 0) - 1;\n"
    "  bool v = false, h = false;\n"
    "  for (int y = -4; y <= 4; y++) {\n"
    "    for (int x = -4; x <= 4; x++) {\n"
    "      vec4 k = texelFetch(u_tex, clamp(b + ivec2(x, y), ivec2(0), top), 0);\n"
    "      v = v || k.b > 0.5;\n"
    "      h = h || k.a > 0.5;\n"
    "    }\n"
    "  }\n"
    "  vec4 k = texelFetch(u_tex, b, 0);\n"
    "  o = vec4(k.r, k.g, v && h ? 1.0 : 0.0, 1.0);\n"
    "}\n";
/* Run: the shape's place goes on along its straight edges (a bar's sides,
 * past 4 console pixels from its corners, a gradient's steps not all at
 * every pixel): an edge whose step stands out followed along its line,
 * each way as far as it goes on, to a console pixel in the place on either
 * side of it (no fixed reach: Halo's menu lines, ~190 console pixels with
 * their corners at the ends, kept their middles square at 64). Out: r, g
 * as Block's, b in the place. */
static const char k_fs_run[] =
    "int bits(ivec2 q) { vec4 k = texelFetch(u_tex, q, 0); return (k.r > 0.5 ? 2 : 0) + (k.g > 0.5 ? 1 : 0); }\n"
    "bool in2d(ivec2 q) { return texelFetch(u_tex, q, 0).b > 0.5; }\n"
    "void main() {\n"
    "  ivec2 b = ivec2(gl_FragCoord.xy), top = textureSize(u_tex, 0) - 1;\n"
    "  vec4 k = texelFetch(u_tex, b, 0);\n"
    "  bool p = k.b > 0.5;\n"
    "  for (int m = 0; m < 2 && !p; m++) {\n"
    "    int bit = m == 0 ? 2 : 1;\n"
    "    ivec2 across = m == 0 ? ivec2(1, 0) : ivec2(0, 1), along = ivec2(1) - across;\n"
    "    if ((bits(b) & bit) == 0) continue;\n"
    "    for (int s = -1; s <= 1 && !p; s += 2) {\n"
    "      for (int i = 0; i <= top.x * along.x + top.y * along.y; i++) {\n"
    "        ivec2 q = b + along * (s * i);\n"
    "        if (any(lessThan(q, ivec2(0))) || any(greaterThan(q, top)) || (bits(q) & bit) == 0) break;\n"
    "        if (in2d(q) || in2d(min(q + across, top))) {\n"
    "          p = true;\n"
    "          break;\n"
    "        }\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  o = vec4(k.r, k.g, p ? 1.0 : 0.0, 1.0);\n"
    "}\n";
/* Smooth, along one axis (extra.y: 0 across, 1 down; the first's output
 * the second's input, the two a bilinear mix): a pixel takes the step at
 * its console pixel's nearer edge, when it stands out there and a 2D
 * shape's place is on either side, spread as the bilinear mix of the two
 * console pixels' centres spreads it: the step less what the picture
 * under it changes by across a pixel (its slope inside each block), so a
 * blended block keeps the 3D picture under it and one of one colour comes
 * out the exact mix. Any other pixel stays as it is. */
static const char k_fs_smooth[] =
    "layout(set = 0, binding = 2) uniform sampler2D u_blk;\n"
    K_FS_STEP
    "void main() {\n"
    "  int n = int(pc.extra.x + 0.5);\n"
    "  ivec2 e = pc.extra.y < 0.5 ? ivec2(1, 0) : ivec2(0, 1);\n"
    "  ivec2 p = ivec2(gl_FragCoord.xy), nb = textureSize(u_blk, 0), b = p / n;\n"
    "  vec3 c = texelFetch(u_tex, p, 0).rgb;\n"
    "  o = vec4(c, 1.0);\n"
    "  float d = (float(idot(p, e)) + 0.5) / float(n) - (float(idot(b, e)) + 0.5);\n"
    "  if (abs(d) < 1.0e-4) return;\n"
    "  ivec2 lb = d > 0.0 ? b : b - e;\n"
    "  if (any(lessThan(lb, ivec2(0))) || any(greaterThanEqual(lb + e, nb))) return;\n"
    "  vec4 k0 = texelFetch(u_blk, lb, 0), k1 = texelFetch(u_blk, lb + e, 0);\n"
    "  if ((e.x == 1 ? k0.r : k0.g) < 0.5 || max(k0.b, k1.b) < 0.5) return;\n"
    "  ivec2 q = p * (ivec2(1) - e) + e * ((idot(lb, e) + 1) * n);\n"
    "  vec3 a2 = px(q - 2 * e), a1 = px(q - e), b1 = px(q), b2 = px(q + e);\n"
    "  o = vec4(c + ((b1 - a1) - 0.5 * ((a1 - a2) + (b2 - b1))) * d, 1.0);\n"
    "}\n";
/* The 2D smoothing by tiles (PS_TILE pixels a side). Over a 3D picture
 * Smooth changes the few pixels about a 2D shape's edges and copies all
 * the others, and its two passes over the whole frame (at 6x, 4320x2880
 * written twice, then read by FXAA) took a frame over 16.7 ms on smaller
 * GPUs (#715). Smooth now draws the tiles within two of one it may change a
 * pixel in, FXAA reads them in the tiles within one of those and the frame
 * itself elsewhere, the same pixels as far as it reads (31 pixels), and
 * without FXAA a pass picks them so.
 * Tiles: a tile (extra.y pixels a side) in which Smooth may change a pixel:
 * one of its console pixels (extra.x the scale), or the one before it
 * across or down, has a step Smooth spreads (Run's image). */
static const char k_fs_tiles[] =
    "void main() {\n"
    "  int n = int(pc.extra.x + 0.5), ts = int(pc.extra.y + 0.5);\n"
    "  ivec2 t = ivec2(gl_FragCoord.xy), top = textureSize(u_tex, 0) - 1;\n"
    "  ivec2 c0 = max(t * ts / n - 1, ivec2(0)), c1 = min(((t + 1) * ts - 1) / n, top);\n"
    "  bool m = false;\n"
    "  for (int y = c0.y; y <= c1.y && !m; y++) {\n"
    "    for (int x = c0.x; x <= c1.x && !m; x++) {\n"
    "      ivec2 c = ivec2(x, y);\n"
    "      vec4 k = texelFetch(u_tex, c, 0);\n"
    "      m = (k.r >= 0.5 && max(k.b, texelFetch(u_tex, min(c + ivec2(1, 0), top), 0).b) >= 0.5) ||\n"
    "          (k.g >= 0.5 && max(k.b, texelFetch(u_tex, min(c + ivec2(0, 1), top), 0).b) >= 0.5);\n"
    "    }\n"
    "  }\n"
    "  o = vec4(m ? 1.0 : 0.0, 0.0, 0.0, 1.0);\n"
    "}\n";
/* Tiles2: r a tile within one of Tiles' (FXAA reads Smooth's picture
 * there), g within two (Smooth draws them). */
static const char k_fs_tiles2[] =
    "void main() {\n"
    "  ivec2 t = ivec2(gl_FragCoord.xy), top = textureSize(u_tex, 0) - 1;\n"
    "  float r1 = 0.0, r2 = 0.0;\n"
    "  for (int y = -2; y <= 2; y++) {\n"
    "    for (int x = -2; x <= 2; x++) {\n"
    "      if (texelFetch(u_tex, clamp(t + ivec2(x, y), ivec2(0), top), 0).r > 0.5) {\n"
    "        r2 = 1.0;\n"
    "        if (abs(x) <= 1 && abs(y) <= 1) r1 = 1.0;\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  o = vec4(r1, r2, 0.0, 1.0);\n"
    "}\n";
/* Pick: Smooth's picture (binding 2) in the tiles within one of a changed
 * one (binding 3's r, PS_TILE the tile's size), the frame elsewhere. */
static const char k_fs_pick[] =
    "layout(set = 0, binding = 2) uniform sampler2D u_sm;\n"
    "layout(set = 0, binding = 3) uniform sampler2D u_tm;\n"
    "void main() {\n"
    "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "  bool sm = texelFetch(u_tm, p / " PS_STR(PS_TILE) ", 0).r > 0.5;\n"
    "  o = vec4((sm ? texelFetch(u_sm, p, 0) : texelFetch(u_tex, p, 0)).rgb, 1.0);\n"
    "}\n";
/* Smooth's vertex shader: instance i the tile (i % columns, i / columns) of
 * the tile image (binding 3), drawn where its channel rect.z (0 r, 1 g) is
 * set and out of sight elsewhere. rect.xy: the image's size, rect.w: the
 * tile's. */
static const char k_vs_tile[] =
    "#version 450\n"
    "layout(push_constant) uniform P { vec4 rect; vec4 extra; } pc;\n"
    "layout(set = 0, binding = 3) uniform sampler2D u_tm;\n"
    "layout(location = 0) out vec2 v_uv;\n"
    "void main() {\n"
    "  int cols = textureSize(u_tm, 0).x;\n"
    "  ivec2 t = ivec2(gl_InstanceIndex % cols, gl_InstanceIndex / cols);\n"
    "  vec4 m = texelFetch(u_tm, t, 0);\n"
    "  vec2 c = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);\n"
    "  vec2 q = min((vec2(t) + c) * pc.rect.w, pc.rect.xy) / pc.rect.xy;\n"
    "  v_uv = q;\n"
    "  bool on = (pc.rect.z < 0.5 ? m.r : m.g) > 0.5;\n"
    "  gl_Position = on ? vec4(q * 2.0 - 1.0, 0.0, 1.0) : vec4(-2.0, -2.0, 0.0, 1.0);\n"
    "}\n";
/* A CRT's look (hle_present_set_crt): the frame's lines as scanlines (a
 * gaussian beam across each source line, wider where brighter), a phosphor
 * mask on the window's pixels, the tube's curve and its darker corners.
 * extra.x: the kind (1 soft scanlines, 2 a TV, 3 an arcade monitor),
 * extra.y: the render scale (the console's lines are the frame's / it).
 * Lines under ~2 window pixels each fade to flat: finer, they'd beat with
 * the pixel rows into waves where the tube curves. */
static const char k_fs_crt[] =
    "void main() {\n"
    "  int kind = int(pc.extra.x + 0.5);\n"
    "  float scan = kind == 1 ? 0.30 : kind == 2 ? 0.50 : 0.65;\n"
    "  float maskk = kind == 1 ? 0.0 : kind == 2 ? 0.12 : 0.22;\n"
    "  float curve = kind == 1 ? 0.0 : kind == 2 ? 0.035 : 0.06;\n"
    "  vec2 uv = v_uv;\n"
    "  vec2 cc = uv * 2.0 - 1.0;\n"
    "  cc *= 1.0 + curve * dot(cc, cc) * vec2(1.0, 1.25);\n"
    "  uv = cc * 0.5 + 0.5;\n"
    "  if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) { o = vec4(0.0, 0.0, 0.0, 1.0); return; }\n"
    "  vec2 size = vec2(textureSize(u_tex, 0)) / vec2(1.0, max(pc.extra.y, 1.0));\n"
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
    "    vec3 c0 = texture(u_tex, at0).rgb, c1 = texture(u_tex, at1).rgb;\n"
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
    "  int m = int(gl_FragCoord.x) % 3;\n"
    "  vec3 mask = vec3(m == 0 ? 1.0 : 1.0 - maskk, m == 1 ? 1.0 : 1.0 - maskk, m == 2 ? 1.0 : 1.0 - maskk);\n"
    "  col *= mask * (1.0 + maskk * 0.9);\n"
    "  /* the corners */\n"
    "  float vig = kind == 1 ? 1.0 : clamp(pow(16.0 * uv.x * uv.y * (1.0 - uv.x) * (1.0 - uv.y), 0.18), 0.0, 1.0);\n"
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
    "layout(push_constant) uniform P { vec4 rect; vec4 extra; } pc;\n"
    "layout(location = 0) in vec2 a_pos;\n"
    "layout(location = 1) in vec2 a_uv;\n"
    "layout(location = 2) in vec4 a_col;\n"
    "layout(location = 0) out vec2 v_uv;\n"
    "layout(location = 1) out vec4 v_col;\n"
    "void main() {\n"
    "  v_uv = a_uv;\n"
    "  v_col = a_col;\n"
    "  vec2 p = a_pos * pc.rect.xy - 1.0;\n"
    "  gl_Position = vec4(p, 0.0, 1.0);\n"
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
/* FXAA over the 2D smoothing's picture (k_fs_tiles'): Smooth's tiles
 * (binding 2) in the tiles within one of a changed one (binding 3's r,
 * PS_TILE the tile's size), the frame elsewhere. */
static const char k_fs_fxaa_pick[] =
    "layout(set = 0, binding = 2) uniform sampler2D u_sm;\n"
    "layout(set = 0, binding = 3) uniform sampler2D u_tm;\n"
    K_FS_FXAA_HEAD
    "#define FXT u_sm\n"
    "void fxaa_sm() {\n" K_FS_FXAA_BODY "}\n"
    "#undef FXT\n"
    "#define FXT u_tex\n"
    "void fxaa_frame() {\n" K_FS_FXAA_BODY "}\n"
    "void main() {\n"
    "  if (texelFetch(u_tm, ivec2(gl_FragCoord.xy) / " PS_STR(PS_TILE) ", 0).r > 0.5) fxaa_sm(); else fxaa_frame();\n"
    "}\n";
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

static VkShaderModule module(HleShaderStage stage, const char *head, const char *body)
{
    g_autofree char *src = g_strdup_printf("%s%s", head, body);
    size_t n = 0;
    g_autofree uint32_t *spv = hle_glsl_compile(stage, src, &n);
    VkShaderModule m = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = n * 4, .pCode = spv };
    if (spv && T.vkCreateShaderModule(g_hvk.dev, &ci, NULL, &m) != VK_SUCCESS) {
        m = VK_NULL_HANDLE;
    }
    return m;
}

/* si: the fragment shader's constants (NULL: their defaults) */
static VkPipeline pipeline_si(VkShaderModule vs, VkShaderModule fs, VkFormat fmt, const VkSpecializationInfo *si)
{
    if (!vs || !fs) {
        return VK_NULL_HANDLE;
    }
    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main", .pSpecializationInfo = si } };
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

static VkPipeline pipeline_vs(VkShaderModule vs, VkShaderModule fs, VkFormat fmt)
{
    return pipeline_si(vs, fs, fmt, NULL);
}

static VkPipeline pipeline(VkShaderModule fs, VkFormat fmt)
{
    return pipeline_vs(g_ps.vs, fs, fmt);
}

/* Block's pipeline for a block of n pixels a side (the render scale), n a
 * constant in it, made the first time that scale smooths (the general one
 * if it can't be) */
static VkPipeline block_pipe(uint32_t n)
{
    if (n >= ARRAY_SIZE(g_ps.blk)) {
        return g_ps.pipe[P_BLOCK];
    }
    if (!g_ps.blk[n] && !(g_ps.blk_tried & 1u << n)) {
        const int32_t bn = (int32_t)n;
        const VkSpecializationMapEntry me = { 0, 0, sizeof(bn) };
        const VkSpecializationInfo si = { 1, &me, sizeof(bn), &bn };
        g_ps.blk_tried |= 1u << n;
        g_ps.blk[n] = pipeline_si(g_ps.vs, g_ps.fs[P_BLOCK], VK_FORMAT_R8G8B8A8_UNORM, &si);
    }
    return g_ps.blk[n] ? g_ps.blk[n] : g_ps.pipe[P_BLOCK];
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
    /* bindings 2 and 3: a second and third image, the 2D smoothing's (only
     * its sets write them, only its shaders read them, 3 its tiles' vertex
     * shader too) */
    VkDescriptorSetLayoutBinding b[4] = {
        { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
          NULL } };
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 4, .pBindings = b };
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
    VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32 };
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
        .pSetLayouts = &g_ps.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3 * PS_FRAMES * PS_SETS },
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
    g_ps.vs_tile = module(HLE_SHADER_VERTEX, k_vs_tile, "");
    static const char *const body[P_COUNT] = { k_fs_bilinear, k_fs_area, k_fs_rcas, k_fs_crt, k_fs_osd,
                                               k_fs_kdown, k_fs_kup, k_fs_fxaa, k_fs_easu, k_fs_down,
                                               k_fs_slin, k_fs_block, k_fs_near, k_fs_run, k_fs_smooth,
                                               k_fs_tiles, k_fs_tiles2, k_fs_pick, k_fs_fxaa_pick };
    for (unsigned i = 0; i < P_COUNT; i++) {
        g_ps.fs[i] = module(HLE_SHADER_FRAGMENT, k_fs_head, body[i]);
    }
    g_ps.pipe[P_FXAA] = pipeline(g_ps.fs[P_FXAA], VK_FORMAT_R8G8B8A8_UNORM);
    g_ps.pipe[P_EASU] = pipeline(g_ps.fs[P_EASU], VK_FORMAT_R8G8B8A8_UNORM);
    g_ps.pipe[P_DOWN] = pipeline(g_ps.fs[P_DOWN], VK_FORMAT_R8G8B8A8_UNORM);
    g_ps.pipe[P_SLIN] = pipeline(g_ps.fs[P_SLIN], VK_FORMAT_R8G8B8A8_UNORM);
    g_ps.pipe[P_BLOCK] = pipeline(g_ps.fs[P_BLOCK], VK_FORMAT_R8G8B8A8_UNORM);
    g_ps.pipe[P_NEAR] = pipeline(g_ps.fs[P_NEAR], VK_FORMAT_R8G8B8A8_UNORM);
    g_ps.pipe[P_RUN] = pipeline(g_ps.fs[P_RUN], VK_FORMAT_R8G8B8A8_UNORM);
    g_ps.pipe[P_SMOOTH] = pipeline_vs(g_ps.vs_tile, g_ps.fs[P_SMOOTH], VK_FORMAT_R8G8B8A8_UNORM);
    g_ps.pipe[P_TILES] = pipeline(g_ps.fs[P_TILES], VK_FORMAT_R8G8B8A8_UNORM);
    g_ps.pipe[P_TILES2] = pipeline(g_ps.fs[P_TILES2], VK_FORMAT_R8G8B8A8_UNORM);
    g_ps.pipe[P_PICK] = pipeline(g_ps.fs[P_PICK], VK_FORMAT_R8G8B8A8_UNORM);
    g_ps.pipe[P_FXAA_PICK] = pipeline(g_ps.fs[P_FXAA_PICK], VK_FORMAT_R8G8B8A8_UNORM);
    hle_log("xbased-hle-back", "present: ready (shaders: bilinear %d, averaging %d, FSR %d, FXAA %d, 2D smoothing %d)",
            g_ps.fs[P_BILINEAR] != VK_NULL_HANDLE, g_ps.fs[P_AREA] != VK_NULL_HANDLE,
            g_ps.fs[P_RCAS] != VK_NULL_HANDLE && g_ps.pipe[P_EASU] != VK_NULL_HANDLE,
            g_ps.pipe[P_FXAA] != VK_NULL_HANDLE,
            g_ps.pipe[P_BLOCK] && g_ps.pipe[P_NEAR] && g_ps.pipe[P_RUN] && g_ps.pipe[P_SMOOTH] &&
                g_ps.pipe[P_TILES] && g_ps.pipe[P_TILES2] && g_ps.pipe[P_PICK]);
    return g_ps.fs[P_BILINEAR] != VK_NULL_HANDLE;
}

/* Every submit of the presenter's done (the timeline), and with the queue
 * idle its presents' waits too: what a swapchain or image being replaced
 * may still be used by. */
static void idle(void)
{
    if (hle_vk_lost()) {
        return;                         /* nothing runs on it any more */
    }
    VkResult r = hle_tl_sem_wait(g_ps.tl, g_ps.submitted, 2000000000ull);
    if (r != VK_TIMEOUT) {
        hle_vk_check(r, "vkWaitSemaphores (present)");
    }
    hle_vk_queue_lock();
    r = T.vkQueueWaitIdle(g_hvk.queue);
    hle_vk_queue_unlock();
    hle_vk_check(r, "vkQueueWaitIdle (present)");
}

#ifdef __linux__
/* Linux: the display's vsyncs, as the presents' completions have them. The
 * vblank kept to none there and ran on the console's clock (59.94 Hz) beside
 * the display's (60 Hz on most): every 17 s a frame was shown twice, and as
 * the two clocks passed each other the frames' presents fell around the
 * vsync for seconds at a time, shown for one refresh or two in turn (Tony
 * Hawk's Pro Skater 3 juddering now and then at 60 fps, #645). Windows has
 * the compositor's (app/vsync.c), the Xbox its display output's. With V-Sync
 * on, each present goes on screen at a vsync: a thread waits for the newest
 * (VK_KHR_present_wait) and hands the instant it went on to the vblank
 * (hle_host_display_vsync), which keeps to them when a frame is a whole
 * number of their refreshes (native/dev/nv2a.c). On a 60 Hz FIFO display
 * simulated beside the presents, running free left 4 refreshes a minute
 * with no new frame and spells of a frame behind (Pro Skater 3 at 60 fps);
 * kept to them, none at 60 fps and none at 30 (Warrior Within, each frame
 * two refreshes). */
static struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool started;
    VkSwapchainKHR sc;          /* the swapchain whose presents are waited for (none: no waits) */
    uint64_t id, done;          /* its newest present's id; the newest waited for */
    VkSwapchainKHR busy;        /* the one a wait is on now */
    uint64_t next;              /* the next present's id (any swapchain's: they only grow) */
} g_pw = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

#define PW_WAIT_NS 50000000ull  /* a wait's longest: a swapchain made again waits that long at most */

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
        const uint64_t id = g_pw.id;    /* the newest: one vsync's instant a wait */
        g_pw.busy = sc;
        pthread_mutex_unlock(&g_pw.mu);
        const VkResult r = T.vkWaitForPresentKHR(g_hvk.dev, sc, id, PW_WAIT_NS);
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        pthread_mutex_lock(&g_pw.mu);
        g_pw.busy = VK_NULL_HANDLE;
        const bool same = g_pw.sc == sc;
        if (same && r != VK_TIMEOUT) {
            g_pw.done = id;             /* (an error: that one left out) */
        }
        pthread_cond_broadcast(&g_pw.cv);
        pthread_mutex_unlock(&g_pw.mu);
        if (same && r == VK_SUCCESS) {
            hle_host_display_vsync((uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec);
            if (!fed++) {
                hle_log("xbased-hle-back", "present: the display's vsyncs from the presents (present wait), "
                        "for the vblank");
            }
        }
    }
    return NULL;
}

/* The id for a present into the swapchain (0: none, nothing waited for) */
static uint64_t pw_id(void)
{
    if (!g_hvk.caps.present_wait || !g_ps.sc || g_ps.vmode != 1) {
        return 0;
    }
    pthread_mutex_lock(&g_pw.mu);
    if (!g_pw.started) {
        pthread_t t;
        g_pw.started = true;
        if (pthread_create(&t, NULL, pw_thread, NULL) == 0) {
            pthread_detach(t);
        } else {
            g_hvk.caps.present_wait = false;
        }
    }
    const uint64_t id = ++g_pw.next;
    pthread_mutex_unlock(&g_pw.mu);
    return g_hvk.caps.present_wait ? id : 0;
}

/* ... presented: the newest to wait for */
static void pw_presented(uint64_t id)
{
    pthread_mutex_lock(&g_pw.mu);
    if (g_pw.sc != g_ps.sc) {
        g_pw.sc = g_ps.sc;
        g_pw.done = id - 1;
    }
    g_pw.id = id;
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
#else
static void pw_forget(VkSwapchainKHR sc)
{
    (void)sc;
}
#endif

static bool remote_images(void);

static void drop_images(void)
{
    if (remote_images()) {
        g_ps.img = NULL;    /* the frame's pictures' (static, freed by remote_drop) */
        g_ps.view = NULL;
        return;
    }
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

/* The window gone, or another: its swapchain and surface go. */
static void drop_window(void)
{
    g_ps.shown = false;
    if (g_ps.sc || g_ps.surf) {
        idle();
    }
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

static bool make_swapchain(uint32_t w, uint32_t h)
{
    VkSurfaceCapabilitiesKHR caps;
    VkBool32 ok = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(g_hvk.phys, g_hvk.qfam, g_ps.surf, &ok);
    if (!ok || vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_hvk.phys, g_ps.surf, &caps) != VK_SUCCESS) {
        hle_log("xbased-hle-back", "present: the window's surface can't be presented to");
        return false;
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
    uint32_t n = MAX(caps.minImageCount, 3u);
    if (caps.maxImageCount) {
        n = MIN(n, caps.maxImageCount);
    }
    /* the window's orientation (no surface transform: the compositor's own) */
    g_ps.follows = caps.currentTransform == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    g_ps.wsize = (VkExtent2D){ w, h };
    w = MIN(MAX(w, caps.minImageExtent.width), caps.maxImageExtent.width);
    h = MIN(MAX(h, caps.minImageExtent.height), caps.maxImageExtent.height);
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
                 * frame after it was a refresh late (as on the PC,
                 * win_frame.c). */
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
#ifdef XBASED_UWP
        /* a CoreWindow takes one swapchain at a time (DXGI's): the old one
         * gone before the new one is made */
        drop_images();
        pw_forget(old);
        T.vkDestroySwapchainKHR(g_hvk.dev, old, NULL);
        old = g_ps.sc = VK_NULL_HANDLE;
#endif
    }
    g_ps.shot_can = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_ps.surf,
        .minImageCount = n, .imageFormat = fmt.format, .imageColorSpace = fmt.colorSpace,
        .imageExtent = { w, h }, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                      (g_ps.shot_can ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, .compositeAlpha = ca,
        .presentMode = pm, .clipped = VK_TRUE, .oldSwapchain = old };
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    VkResult r = T.vkCreateSwapchainKHR(g_hvk.dev, &ci, NULL, &sc);
    drop_images();
    if (old) {
        pw_forget(old);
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
    g_ps.ext = (VkExtent2D){ w, h };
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
    hle_log("xbased-hle-back", "present: swapchain %ux%u (the window %ux%u), %u images, format %d", w, h,
            g_ps.wsize.width, g_ps.wsize.height, ni, fmt.format);
    return g_ps.pipe[P_BILINEAR] != VK_NULL_HANDLE;
}

/* ---- each refresh ---- */

static bool wait_value(uint64_t v)
{
    const VkResult r = hle_tl_sem_wait(g_ps.tl, v, 1000000000ull);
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
static float g_osd; /* the frame rate shown, 0 none */
static bool g_osd_ff; /* fast forward's sign shown */

static float g_clip_x = 1.0f, g_clip_y = 1.0f;
static float g_grow_x = 1.0f, g_grow_y = 1.0f;
static float g_frame_rect[4] = { -1.0f, -1.0f, 1.0f, 1.0f };

void hle_present_frame_rect(float r[4])
{
    memcpy(r, g_frame_rect, sizeof(g_frame_rect));
}

void hle_present_set_growth(float kx, float ky)
{
    g_grow_x = kx > 0.0f ? kx : 1.0f;
    g_grow_y = ky > 0.0f ? ky : 1.0f;
}

void hle_present_set_clip(float cx, float cy)
{
    g_clip_x = cx < 0.0f ? 0.0f : cx > 1.0f ? 1.0f : cx;
    g_clip_y = cy < 0.0f ? 0.0f : cy > 1.0f ? 1.0f : cy;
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
    mode = mode < 0 || mode > 2 ? 1 : mode;
    if (mode != g_vsync) {
        g_vsync = mode;
        g_ps.stale = true;
    }
}

void hle_present_set_crt(int kind)
{
    g_crt = kind < 0 ? 0 : kind > 3 ? 3 : kind;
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
           __atomic_load_n(&g_sl.want_gen, __ATOMIC_RELAXED) != __atomic_load_n(&g_sl.have_gen, __ATOMIC_RELAXED);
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

/* The part of the window's image a picture copies: all of it, or the
 * game's picture (the place hle_present_end's pass draws it, -sx..sx by
 * -sy..sy around the middle) without the black bars a 4:3 game has on a
 * 16:9 window (#468). The pixels whose centres the picture covers. */
static VkRect2D shot_rect(float sx, float sy, uint32_t iw, uint32_t ih)
{
    VkRect2D r = { { 0, 0 }, { iw, ih } };
    if (!g_ps.shot_game) {
        return r;
    }
    const float cx = sx < 1.0f ? sx : 1.0f, cy = sy < 1.0f ? sy : 1.0f;
    const int x0 = (int)ceilf((1.0f - cx) * 0.5f * (float)iw - 0.5f);
    const int x1 = (int)ceilf((1.0f + cx) * 0.5f * (float)iw - 0.5f);
    const int y0 = (int)ceilf((1.0f - cy) * 0.5f * (float)ih - 0.5f);
    const int y1 = (int)ceilf((1.0f + cy) * 0.5f * (float)ih - 0.5f);
    if (x0 < 0 || y0 < 0 || x1 > (int)iw || y1 > (int)ih || x1 - x0 < 16 || y1 - y0 < 16) {
        return r;
    }
    r.offset.x = x0;
    r.offset.y = y0;
    r.extent.width = (uint32_t)(x1 - x0);
    r.extent.height = (uint32_t)(y1 - y0);
    return r;
}

/* the picture's part of dst (TRANSFER_SRC) into the buffer */
static void shot_copy(VkCommandBuffer cb, VkImage dst)
{
    const VkRect2D *s = &g_ps.shot_rect;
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
    const size_t pl = strlen(path);
    if (pl > 4 && !strcasecmp(path + pl - 4, ".jpg")) {
        const uint8_t *src = map;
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
        const uint8_t *src = map;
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
    bool have_sc = g_ps.sc != VK_NULL_HANDLE;
#ifdef _WIN32
    if (g_rm.on) {
        ww = g_rm.sh->cw;   /* the frame's pictures: its size */
        wh = g_rm.sh->ch;
        have_sc = g_rm.sh->src[g_rm.slot].vsync == vsync_now();
    }
#endif
    if (hle_present_each_refresh()) {
        return false;
    }
    if (ov_new() || g_ps.shot_want || !g_ps.shown || !win || win != g_ps.win || g_ps.stale || !have_sc ||
        key != g_ps.shown_key || ww != g_ps.wsize.width || wh != g_ps.wsize.height ||
        hle_disp_gamma_seq() != g_ps.ramp_gen || __atomic_load_n(&g_cal, __ATOMIC_RELAXED) != g_ps.cal) {
        return false;
    }
    return !hle_present_front_new();
}

bool hle_present_each_refresh(void)
{
    /* a preset to take up, or the tube's refreshes each presented, or the
     * black ones between the frames (#697) */
    return sl_pending() || subframes_left();
}

bool hle_present_front_new(void)
{
    uint32_t gen, swap_id;
    const bool front = hle_disp_front(&gen, &swap_id);
    if (front != g_ps.have) {
        return true;
    }
    return front && (gen != g_ps.f.gen || swap_id != g_ps.f.swap_id);
}

/* ---- the frame's pictures (vk/share.h): a ring of shared images instead
 * of a swapchain, the frame presenting them ---- */

#ifdef _WIN32

static bool remote_images(void)
{
    return g_ps.img && g_ps.img == g_rm.img;
}

int hle_present_remote_state(void)
{
    return g_rm.on ? 1 : g_rm.failed ? -1 : 0;
}

const char *hle_present_remote_why(void)
{
    static char why[sizeof(((HleShare *)0)->why)];
    if (g_rm.sh) {
        memcpy(why, g_rm.sh->why, sizeof(why) - 1);
    }
    return why;
}

void hle_present_set_remote(const char *token)
{
    g_rm.want = token && token[0];
    snprintf(g_rm.token, sizeof(g_rm.token), "%s", token ? token : "");
}

bool hle_present_remote(void)
{
    return g_rm.on;
}

void hle_present_remote_size(uint32_t *w, uint32_t *h)
{
    *w = g_rm.sh ? g_rm.sh->cw : 0;
    *h = g_rm.sh ? g_rm.sh->ch : 0;
}

void hle_present_remote_cursor(bool shown)
{
    if (g_rm.sh) {
        g_rm.sh->cursor = shown ? 1 : 0;
    }
}

void hle_present_remote_grab(bool on)
{
    if (g_rm.sh) {
        g_rm.sh->grab = on ? 1 : 0;
    }
}

/* the frame's mouse events since the last call (n at most), the next read's place in *at */
uint32_t hle_present_remote_mouse(void *out, uint32_t n, int64_t *at)
{
    if (!g_rm.sh) {
        return 0;
    }
    const int64_t head = g_rm.sh->mouse_head;
    if (*at < head - HLE_SHARE_MICE) {
        *at = head - HLE_SHARE_MICE;    /* fell behind: the newest */
    }
    uint32_t k = 0;
    while (*at < head && k < n) {
        ((HleShareMouse *)out)[k++] = g_rm.sh->mouse[*at % HLE_SHARE_MICE];
        (*at)++;
    }
    return k;
}

static void remote_drop(void)
{
    if (g_rm.v) {
        idle();
    }
    for (uint32_t i = 0; i < HLE_SHARE_IMAGES; i++) {
        if (g_rm.view[i]) {
            T.vkDestroyImageView(g_hvk.dev, g_rm.view[i], NULL);
        }
        if (g_rm.img[i]) {
            T.vkDestroyImage(g_hvk.dev, g_rm.img[i], NULL);
        }
        if (g_rm.mem[i]) {
            T.vkFreeMemory(g_hvk.dev, g_rm.mem[i], NULL);
        }
        g_rm.view[i] = VK_NULL_HANDLE;
        g_rm.img[i] = VK_NULL_HANDLE;
        g_rm.mem[i] = VK_NULL_HANDLE;
        g_rm.val[i] = 0;
    }
    if (g_rm.ready) {
        T.vkDestroySemaphore(g_hvk.dev, g_rm.ready, NULL);
    }
    g_rm.ready = VK_NULL_HANDLE;
    g_rm.v = 0;
    g_rm.on = false;
}

/* ReShade in this process (its Vulkan layer, or a DLL of its in the
 * folder): any module that exports its add-on entry */
static bool reshade_loaded(void)
{
#ifdef XBASED_UWP
    return false;   /* (none on the Xbox) */
#endif
    HMODULE mods[512];
    DWORD bytes = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &bytes)) {
        return false;
    }
    const DWORD n = bytes / sizeof(HMODULE) < 512 ? bytes / sizeof(HMODULE) : 512;
    for (DWORD i = 0; i < n; i++) {
        if (GetProcAddress(mods[i], "ReShadeRegisterAddon")) {
            return true;
        }
    }
    return false;
}

/* Whether this GPU's driver imports D3D12 images and fences (as RetroArch
 * asks before presenting Vulkan through DXGI): said once in the log. With
 * ReShade loaded, no: it draws on a swapchain of this process's, which the
 * frame's pictures leave it none of (#198), so the window has its own
 * again, as before the frame. */
static bool remote_can(void)
{
    static int can = -1;
    if (can >= 0) {
        return can != 0;
    }
    if (reshade_loaded()) {
        can = 0;
        hle_log("xbased-hle-back", "present: ReShade is loaded: the window's own swapchain, for it to draw on");
        return false;
    }
    VkPhysicalDeviceExternalSemaphoreInfo si = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
                                                 .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT };
    VkExternalSemaphoreProperties sp = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES };
    vkGetPhysicalDeviceExternalSemaphoreProperties(g_hvk.phys, &si, &sp);
    VkPhysicalDeviceExternalImageFormatInfo ei = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
                                                   .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT };
    VkPhysicalDeviceImageFormatInfo2 fi = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, .pNext = &ei,
                                            .format = VK_FORMAT_B8G8R8A8_UNORM, .type = VK_IMAGE_TYPE_2D,
                                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                                            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT };
    VkExternalImageFormatProperties ep = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES };
    VkImageFormatProperties2 fp = { .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &ep };
    const VkResult r = vkGetPhysicalDeviceImageFormatProperties2(g_hvk.phys, &fi, &fp);
    const bool fences = (sp.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT) != 0;
    const bool images = r == VK_SUCCESS &&
                        (ep.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT);
    can = g_hvk.caps.share && g_hvk.caps.luid_valid && fences && images;
    hle_log("xbased-hle-back", "present: D3D12 pictures: images %s (%d, features %x), fences %s (features %x), LUID %s",
            images ? "importable" : "NOT importable", (int)r, ep.externalMemoryProperties.externalMemoryFeatures,
            fences ? "importable" : "NOT importable", sp.externalSemaphoreFeatures,
            g_hvk.caps.luid_valid ? "valid" : "NOT valid");
    return can != 0;
}

/* one of the frame's handles, ours */
static HANDLE remote_handle(uint64_t theirs)
{
    HANDLE h = NULL;
    if (!g_rm.frame || !DuplicateHandle(g_rm.frame, (HANDLE)(uintptr_t)theirs, GetCurrentProcess(), &h, 0, FALSE,
                                        DUPLICATE_SAME_ACCESS)) {
        return NULL;
    }
    return h;
}

static bool remote_fence(VkSemaphore *sem, uint64_t theirs)
{
    const VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    if (T.vkCreateSemaphore(g_hvk.dev, &sci, NULL, sem) != VK_SUCCESS) {
        return false;
    }
    HANDLE h = remote_handle(theirs);
    if (!h) {
        return false;
    }
    const VkImportSemaphoreWin32HandleInfoKHR ii = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR, .semaphore = *sem,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT, .handle = h };
    const VkResult r = T.vkImportSemaphoreWin32HandleKHR(g_hvk.dev, &ii);
    CloseHandle(h);     /* an NT handle's import doesn't take it */
    if (r != VK_SUCCESS) {
        hle_log("xbased-hle-back", "present: the frame's fence couldn't be imported (%d)", (int)r);
    }
    return r == VK_SUCCESS;
}

/* The frame's images for this run at w x h: asked for, made by the frame,
 * imported. */
static bool remote_make(uint32_t w, uint32_t h)
{
    remote_drop();
    if (!g_rm.sh) {
        wchar_t n[128];
        swprintf(n, 128, HLE_SHARE_BLOCK_FMT, g_rm.token);
        g_rm.map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, n);
        g_rm.sh = g_rm.map ? (HleShare *)MapViewOfFile(g_rm.map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(HleShare)) : NULL;
        swprintf(n, 128, HLE_SHARE_EVENT_FMT, g_rm.token);
        g_rm.ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, n);
        if (!g_rm.sh || !g_rm.ev || g_rm.sh->magic != HLE_SHARE_MAGIC || g_rm.sh->version != HLE_SHARE_VERSION) {
            hle_log("xbased-hle-back", "present: the frame's block isn't there");
            return false;
        }
        g_rm.frame = OpenProcess(PROCESS_DUP_HANDLE, FALSE, g_rm.sh->frame_pid);
        if (!g_rm.frame) {
            hle_log("xbased-hle-back", "present: the frame's process can't be opened (%lu)", GetLastError());
            return false;
        }
        /* the source not shown (an older run's, or none): the newest shows */
        g_rm.slot = g_rm.sh->src[0].order > g_rm.sh->src[1].order ? 1 : 0;
        g_rm.order = InterlockedIncrement64((volatile LONG64 *)&g_rm.sh->orders);
        swprintf(n, 128, HLE_SHARE_FREED_FMT, g_rm.token, g_rm.slot);
        g_rm.freed_ev = OpenEventW(SYNCHRONIZE, FALSE, n);
    }
    if (!remote_can()) {
        return false;
    }
    /* the ask */
    HleShareSrc *src = &g_rm.sh->src[g_rm.slot];
    InterlockedExchange64((volatile LONG64 *)&src->gen, 0);
    src->pid = GetCurrentProcessId();
    src->w = w;
    src->h = h;
    src->vsync = vsync_now();
    memcpy(src->luid, g_hvk.caps.luid, 8);
    src->luid_valid = g_hvk.caps.luid_valid;
    src->latest = 0;
    src->shown = 0;
    src->order = g_rm.order;
    const int64_t gen = ++g_rm.gen;
    InterlockedExchange64((volatile LONG64 *)&src->gen, gen);
    SetEvent(g_rm.ev);
    /* the answer: the frame makes D3D12 itself at the first (a moment) */
    const int64_t t0 = hle_now_ns();
    int64_t made = 0;
    while ((made = src->made) != gen && made != -gen && !g_rm.sh->failed && hle_now_ns() - t0 < 5000000000ll) {
        Sleep(1);
    }
    if (made != gen) {
        char why[sizeof(g_rm.sh->why)];
        memcpy(why, g_rm.sh->why, sizeof(why) - 1);
        why[sizeof(why) - 1] = 0;
        hle_log("xbased-hle-back", "present: the frame made no images for %ux%u (%s)", w, h,
                made == -gen || g_rm.sh->failed ? why : "no answer in 5 s");
        return false;
    }
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_hvk.phys, &mp);
    const VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
    for (uint32_t i = 0; i < HLE_SHARE_IMAGES; i++) {
        VkExternalMemoryImageCreateInfo xi = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                               .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT };
        VkImageCreateInfo ici = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &xi, .imageType = VK_IMAGE_TYPE_2D,
            .format = fmt, .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
        VkResult r = T.vkCreateImage(g_hvk.dev, &ici, NULL, &g_rm.img[i]);
        if (r != VK_SUCCESS) {
            hle_log("xbased-hle-back", "present: no image for the frame's (%d)", (int)r);
            return false;
        }
        VkMemoryRequirements mr;
        T.vkGetImageMemoryRequirements(g_hvk.dev, g_rm.img[i], &mr);
        HANDLE hh = remote_handle(src->res[i]);
        if (!hh) {
            hle_log("xbased-hle-back", "present: the frame's image handle couldn't be had (%lu)", GetLastError());
            return false;
        }
        VkMemoryWin32HandlePropertiesKHR hp = { .sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR };
        r = T.vkGetMemoryWin32HandlePropertiesKHR(g_hvk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, hh, &hp);
        uint32_t type = UINT32_MAX;
        for (uint32_t t = 0; r == VK_SUCCESS && t < mp.memoryTypeCount; t++) {
            if ((mr.memoryTypeBits & hp.memoryTypeBits & (1u << t)) &&
                (type == UINT32_MAX || (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))) {
                type = t;
                if (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
                    break;
                }
            }
        }
        VkImportMemoryWin32HandleInfoKHR ii = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
                                                .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT,
                                                .handle = hh };
        VkMemoryDedicatedAllocateInfo di = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .pNext = &ii,
                                             .image = g_rm.img[i] };
        VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &di,
                                    .allocationSize = mr.size, .memoryTypeIndex = type };
        if (type != UINT32_MAX) {
            r = T.vkAllocateMemory(g_hvk.dev, &ai, NULL, &g_rm.mem[i]);
        }
        CloseHandle(hh);
        if (type == UINT32_MAX || r != VK_SUCCESS ||
            (r = T.vkBindImageMemory(g_hvk.dev, g_rm.img[i], g_rm.mem[i], 0)) != VK_SUCCESS) {
            hle_log("xbased-hle-back", "present: the frame's image couldn't be imported (%d, types %x of %x)", (int)r,
                    hp.memoryTypeBits, mr.memoryTypeBits);
            return false;
        }
        VkImageViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_rm.img[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
        if (T.vkCreateImageView(g_hvk.dev, &vci, NULL, &g_rm.view[i]) != VK_SUCCESS) {
            return false;
        }
    }
    if (!remote_fence(&g_rm.ready, src->ready)) {
        return false;
    }
    g_rm.w = w;
    g_rm.h = h;
    g_rm.next = 0;
    g_rm.on = true;
    /* the window's pass draws into them as into a swapchain's */
    g_ps.ext = (VkExtent2D){ w, h };
    g_ps.wsize = (VkExtent2D){ w, h };
    g_ps.shot_can = true;
    if (fmt != g_ps.pipe_fmt) {
        for (unsigned i = 0; i < P_FXAA; i++) {
            if (g_ps.pipe[i]) {
                T.vkDestroyPipeline(g_hvk.dev, g_ps.pipe[i], NULL);
            }
            g_ps.pipe[i] = pipeline(g_ps.fs[i], fmt);
        }
        g_ps.pipe_fmt = fmt;
    }
    g_ps.fmt = fmt;
    hle_log("xbased-hle-back", "present: %ux%u pictures for the frame (D3D12, source %d)", w, h, g_rm.slot);
    return g_ps.pipe[P_BILINEAR] != VK_NULL_HANDLE;
}

static bool remote_begin(HleWindow *win, uint32_t *w, uint32_t *h)
{
    if (!g_hvk.caps.share || (g_rm.sh && g_rm.sh->failed)) {
        remote_drop();
        g_rm.failed = true;     /* no sharing, or the frame has no presenter: the window's own swapchain */
        return false;
    }
    uint32_t cw = g_rm.sh ? g_rm.sh->cw : 0, ch = g_rm.sh ? g_rm.sh->ch : 0;
    if (!g_rm.sh || !cw || !ch) {
        cw = cw ? cw : 1280;
        ch = ch ? ch : 960;
    }
    if (!g_rm.on || cw != g_rm.w || ch != g_rm.h ||
        (g_rm.sh && g_rm.sh->src[g_rm.slot].vsync != vsync_now())) {
        if (!remote_make(cw, ch)) {
            remote_drop();
            g_rm.failed = true;
            return false;
        }
    }
    if (!g_ps.sc) {
        /* only a window's swapchain goes out of date (V-Sync turned, a
         * present out of date): the frame's pictures follow its size and
         * V-Sync above. Left set, nothing ever looked unchanged and the
         * same picture went to the frame as fast as the loop ran. */
        g_ps.stale = false;
    }
    g_ps.win = win;
    PsFrame *f = &g_ps.fr[g_ps.cur];
    const int64_t tw0 = hle_now_ns();
    if (!wait_value(f->value)) {
        return false;
    }
    /* the image free once the frame is done with what it held (copied it,
     * or a newer one): waited here, on the CPU, as RetroArch's bridge waits
     * its target (no GPU wait on the frame's fence: one for a value not
     * reached yet held the queue for good) */
    const uint32_t idx = g_rm.next % HLE_SHARE_IMAGES;
    const volatile int64_t *freed = &g_rm.sh->src[g_rm.slot].freed;
    /* Each refresh its own picture (the beam simulator's subframes, black
     * frames): none before the frame has taken the last one, which it
     * presents at V-Sync a refresh each (it takes the newest it finds) */
    const int64_t last = (int64_t)(g_rm.next ? g_rm.val[(g_rm.next - 1) % HLE_SHARE_IMAGES] : 0);
    for (int tries = 0; subframes_left() && *freed < last && tries < 2; tries++) {
        if (g_rm.freed_ev) {
            WaitForSingleObject(g_rm.freed_ev, 50);
        } else {
            Sleep(1);
        }
    }
    for (int tries = 0; *freed < (int64_t)g_rm.val[idx] && tries < 3; tries++) {
        if (g_rm.freed_ev) {
            WaitForSingleObject(g_rm.freed_ev, 100);
        } else {
            Sleep(1);
        }
        if (g_rm.sh->failed) {
            g_acquire_ns += hle_now_ns() - tw0;
            return false;   /* the frame's gone to its word: the next begin says so */
        }
    }
    g_acquire_ns += hle_now_ns() - tw0;
    g_rm.next++;
    g_ps.idx = idx;
    g_ps.img = g_rm.img;    /* the pass's target (not freed by drop_images: nimg stays 0) */
    g_ps.view = g_rm.view;
    *w = g_rm.w;
    *h = g_rm.h;
    return true;
}
#else
int hle_present_remote_state(void)
{
    return -1;
}

const char *hle_present_remote_why(void)
{
    return "";
}

static bool remote_images(void)
{
    return false;
}

void hle_present_set_remote(const char *token)
{
    (void)token;
}

bool hle_present_remote(void)
{
    return false;
}

void hle_present_remote_size(uint32_t *w, uint32_t *h)
{
    *w = *h = 0;
}

void hle_present_remote_cursor(bool shown)
{
    (void)shown;
}

void hle_present_remote_grab(bool on)
{
    (void)on;
}

uint32_t hle_present_remote_mouse(void *out, uint32_t n, int64_t *at)
{
    (void)out;
    (void)n;
    (void)at;
    return 0;
}
#endif

bool hle_present_begin(HleWindow *win, uint32_t *w, uint32_t *h)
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
#ifdef _WIN32
    if (g_rm.want && !g_rm.failed) {
        if (remote_begin(win, w, h)) {
            return true;
        }
        if (!g_rm.failed) {
            return false;   /* not this refresh */
        }
        hle_log("xbased-hle-back", "present: the frame's pictures failed: the window's own swapchain");
    }
#endif
    /* a lost surface's window may come back at the same address: a while
     * later, whatever window there is gets a new one */
    if (win != g_ps.win && (!win || hle_now_ns() - g_ps.lost_ns > 250000000ll)) {
        drop_window();
        if (win) {
#ifndef _WIN32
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
    const uint32_t ww = (uint32_t)win->width, wh = (uint32_t)win->height;
    if ((!g_ps.sc || g_ps.stale || g_ps.vmode != vsync_now() || ww != g_ps.wsize.width || wh != g_ps.wsize.height) &&
        !make_swapchain(ww, wh)) {
        return false;
    }
    PsFrame *f = &g_ps.fr[g_ps.cur];
    const int64_t tw0 = hle_now_ns();
    if (!wait_value(f->value)) {
        return false;
    }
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
        }
        return false;                   /* timed out: the next refresh tries again */
    }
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

bool hle_present_frame(uint32_t *w, uint32_t *h)
{
    hle_disp_use_begin();               /* the slots' images stay until the submit */
    g_ps.using = true;
    if (g_ps.have && g_ps.f.gen != hle_disp_gen()) {
        g_ps.have = false;              /* the display was made again: its image is gone */
    }
    HleDispFrame f;
    if (hle_disp_acquire(&f) && (!g_ps.have || f.slot != g_ps.f.slot)) {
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
    VkMemoryRequirements mr;
    T.vkGetImageMemoryRequirements(g_hvk.dev, t->img, &mr);
    int mt = hle_vk_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    if (mt < 0 || T.vkAllocateMemory(g_hvk.dev, &mai, NULL, &t->mem) != VK_SUCCESS ||
        T.vkBindImageMemory(g_hvk.dev, t->img, t->mem, 0) != VK_SUCCESS ||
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
    VkDescriptorBufferInfo bi = { g_ps.ubo, (VkDeviceSize)(f - g_ps.fr) * PS_RAMP, 768 + 16 };
    VkWriteDescriptorSet wr[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 1,
          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi } };
    T.vkUpdateDescriptorSets(g_hvk.dev, 2, wr, 0, NULL);
}

/* A quad of pipeline p over rect (clip space) into the rendering open. */
static void quad_ds(VkCommandBuffer cb, PsFrame *f, VkDescriptorSet ds, VkPipeline p, VkImageView src,
                    const float pc[8], uint32_t w, uint32_t h)
{
#ifdef XBASED_DOZEN
    if (!p) {
        return;                         /* its pipeline failed (logged where it was made) */
    }
#endif
    set_src(f, ds, src);
    VkViewport vp = { 0, 0, (float)w, (float)h, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { w, h } };
    T.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    T.vkCmdSetViewport(cb, 0, 1, &vp);
    T.vkCmdSetScissor(cb, 0, 1, &sc);
    T.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ps.pl, 0, 1, &ds, 0, NULL);
    T.vkCmdPushConstants(cb, g_ps.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    T.vkCmdDraw(cb, 4, 1, 0, 0);
}

static void quad(VkCommandBuffer cb, PsFrame *f, unsigned set, VkPipeline p, VkImageView src,
                 const float pc[8], uint32_t w, uint32_t h)
{
    quad_ds(cb, f, f->set[set], p, src, pc, w, h);
}

/* The picture's quad, cut to the clip rectangle (hle_present_set_clip) */
static void quad_clipped(VkCommandBuffer cb, PsFrame *f, unsigned set, VkPipeline p, VkImageView src,
                         const float pc[8], uint32_t w, uint32_t h)
{
    if (g_clip_x >= 1.0f && g_clip_y >= 1.0f) {
        quad(cb, f, set, p, src, pc, w, h);
        return;
    }
    const float cx = g_clip_x, cy = g_clip_y;
    set_src(f, f->set[set], src);
    VkViewport vp = { 0, 0, (float)w, (float)h, 0.0f, 1.0f };
    const uint32_t sw = (uint32_t)(cx * (float)w + 0.5f), sh = (uint32_t)(cy * (float)h + 0.5f);
    VkRect2D sc = { { (int32_t)((w - sw) / 2), (int32_t)((h - sh) / 2) }, { sw, sh } };
    T.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    T.vkCmdSetViewport(cb, 0, 1, &vp);
    T.vkCmdSetScissor(cb, 0, 1, &sc);
    T.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ps.pl, 0, 1, &f->set[set], 0, NULL);
    T.vkCmdPushConstants(cb, g_ps.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    T.vkCmdDraw(cb, 4, 1, 0, 0);
}

static void rendering_op(VkCommandBuffer cb, VkImageView v, uint32_t w, uint32_t h, VkAttachmentLoadOp op)
{
    VkRenderingAttachmentInfo ca = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = op,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = { .color = { { 0, 0, 0, 1 } } } };
    VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { w, h } },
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
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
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

/* The presets' input (g_sl.in): the frame's part in sight (vx, vy: its half
 * sizes in the window's clip space, the place sx, sy cut to the clip and
 * the window) at the console's resolution through the ramp, from src (the
 * frame, or FXAA's of it); then the signal's preset over it into g_sl.mid
 * at the place's width (mw). *out: what the tube's preset (or the window's
 * pass) takes. False: no input (the presets not used this refresh). */
static bool sl_input(VkCommandBuffer cb, PsFrame *f, VkImageView src, float sx, float sy, float vx, float vy,
                     uint32_t mw, HleSlangImg *out)
{
    const uint32_t scale = g_hle_rscale >= 1.0f ? (uint32_t)g_hle_rscale : 1u;
    const float fu = vx / sx, fv = vy / sy;     /* the part in sight, of the frame's width and height */
    uint32_t w = (uint32_t)((float)(g_ps.f.w / scale) * fu + 0.5f), h = (uint32_t)((float)(g_ps.f.h / scale) * fv + 0.5f);
    w = w ? w : 1;
    h = h ? h : 1;
    if (!g_ps.pipe[P_SLIN] || !img_target(&g_sl.in, w, h, VK_FORMAT_R8G8B8A8_UNORM, "shader presets' input")) {
        return false;
    }
    /* the quad past the image's edges by the part out of sight */
    const float rect[4] = { -1.0f / fu, -1.0f / fv, 1.0f / fu, 1.0f / fv };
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
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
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

/* Binding b (2 or 3, the 2D smoothing's) of ds to sample v (before the
 * window's pass: g_smp_near is off) */
static void set_img(VkDescriptorSet ds, uint32_t b, VkImageView v)
{
    VkDescriptorImageInfo ii = { g_ps.smp, v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet wr = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b,
                                .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                .pImageInfo = &ii };
    T.vkUpdateDescriptorSets(g_hvk.dev, 1, &wr, 0, NULL);
}

/* Smooth's pass (k_vs_tile's) over image t's tiles set in channel ch of the
 * tile image (g_ps.tm, binding 3 of the set), from src; t's other pixels
 * are left undefined (nothing reads them). */
static void img_pass_tiles(VkCommandBuffer cb, PsFrame *f, unsigned set, PsImg *t, VkPipeline p, VkImageView src,
                           float ch, const float extra[4])
{
    barrier(cb, t->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    rendering(cb, t->view, t->w, t->h, false);
    if (p) {
        const float pc[8] = { (float)t->w, (float)t->h, ch, (float)PS_TILE, extra[0], extra[1], extra[2], extra[3] };
        VkDescriptorSet ds = f->set[set];
        set_src(f, ds, src);
        VkViewport vp = { 0, 0, (float)t->w, (float)t->h, 0.0f, 1.0f };
        VkRect2D sc = { { 0, 0 }, { t->w, t->h } };
        T.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        T.vkCmdSetViewport(cb, 0, 1, &vp);
        T.vkCmdSetScissor(cb, 0, 1, &sc);
        T.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ps.pl, 0, 1, &ds, 0, NULL);
        T.vkCmdPushConstants(cb, g_ps.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
        T.vkCmdDraw(cb, 4, g_ps.tm.w * g_ps.tm.h, 0, 0);
    }
    T.vkCmdEndRendering(cb);
    barrier(cb, t->img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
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

#define OV_TEX_MAX 256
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
    bool inited, ok;
    bool dirty;                 /* textures to make, write or let go */
    VkDescriptorPool dp;
    VkShaderModule vs, fs;
    VkPipeline pipe[3];
    VkFormat pipe_fmt;
    PsImg comp, chain[OV_BLUR];
    uint64_t comp_key, blur_key;
    uint64_t presented;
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

uint64_t hle_present_count(void)
{
    return g_ov.presented;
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
    if (nv > g_ov.cv) {
        g_ov.cv = nv + nv / 2;
        g_ov.v = g_renew(HleOvVert, g_ov.v, g_ov.cv);
    }
    if (nc > g_ov.cc) {
        g_ov.cc = nc + nc / 2;
        g_ov.c = g_renew(HleOvCmd, g_ov.c, g_ov.cc);
    }
    memcpy(g_ov.v, v, nv * sizeof(*v));
    memcpy(g_ov.c, c, nc * sizeof(*c));
    g_ov.nv = nv;
    g_ov.nc = nc;
    g_ov.flags = flags;
    g_ov.scene = g_ov.blur = false;
    for (uint32_t i = 0; i < nc; i++) {
        g_ov.scene |= c[i].tex == HLE_OV_SCENE;
        g_ov.blur |= c[i].tex == HLE_OV_SCENE_BLUR;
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
    /* a window of its own (its swapchain), or the frame's pictures: the
     * overlay draws over either. Asked for the swapchain only, the in-game
     * menu took the way without the overlay under the frame and left its
     * last fading picture up when it closed (#193) */
#ifdef _WIN32
    const bool target = g_ps.sc || g_rm.on;
#else
    const bool target = g_ps.sc != VK_NULL_HANDLE;
#endif
    return g_ps.inited && !g_ps.failed && target && ov_init();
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

static bool ov_make(OvTex *t)
{
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { t->w, t->h, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (T.vkCreateImage(g_hvk.dev, &ici, NULL, &t->img) != VK_SUCCESS) {
        t->img = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements mr;
    T.vkGetImageMemoryRequirements(g_hvk.dev, t->img, &mr);
    const int mt = hle_vk_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = g_ov.dp, .descriptorSetCount = 1,
                                        .pSetLayouts = &g_ps.dsl };
    if (mt < 0 || T.vkAllocateMemory(g_hvk.dev, &mai, NULL, &t->mem) != VK_SUCCESS) {
        T.vkDestroyImage(g_hvk.dev, t->img, NULL);
        t->img = VK_NULL_HANDLE;
        return false;
    }
    if (T.vkBindImageMemory(g_hvk.dev, t->img, t->mem, 0) != VK_SUCCESS ||
        T.vkCreateImageView(g_hvk.dev, &vci, NULL, &t->view) != VK_SUCCESS ||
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
            if (!ov_make(t)) {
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
 * `from`), and its blur, each when what it shows changed. */
static void ov_scene(VkCommandBuffer cb, PsFrame *f, unsigned p, const float pc_in[8], VkImageView from,
                     uint64_t key)
{
    const uint32_t ww = g_ps.wsize.width, wh = g_ps.wsize.height;
    uint64_t k = 0xCBF29CE484222325ull;
    k = mix64(k, g_ps.have ? g_ps.serial : 0);
    k = mix64(k, key);
    k = mix64(k, (uint64_t)ww << 32 | wh);
    k = mix64(k, g_ps.ramp_gen);
    k = mix64(k, g_ps.cal);
    k = mix64(k, (uint64_t)g_crt << 32 | (uint64_t)g_ps.fmt);
    uint32_t sxy[2];
    memcpy(&sxy[0], &pc_in[2], 4);
    memcpy(&sxy[1], &pc_in[3], 4);
    k = mix64(k, (uint64_t)sxy[0] << 32 | sxy[1]);
    if (!img_target(&g_ov.comp, ww, wh, g_ps.fmt, "overlay")) {
        return;
    }
    if (k != g_ov.comp_key || !g_ov.comp.serial) {
        barrier(cb, g_ov.comp.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        rendering(cb, g_ov.comp.view, ww, wh, true);
        if (g_ps.have && g_ps.pipe[p]) {
            quad(cb, f, SET_WINDOW, g_ps.pipe[p], from, pc_in, ww, wh);   /* the window pass isn't drawn under a cover */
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

/* The overlay's triangles into the window pass open (iw x ih). */
static void ov_draw(VkCommandBuffer cb, PsFrame *f, uint32_t iw, uint32_t ih, bool scene_ok)
{
    const VkDeviceSize n = (VkDeviceSize)g_ov.nv * sizeof(HleOvVert);
    if (!host_buf(&f->vbuf, &f->vmem, &f->vmap, &f->vsize, n, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT)) {
        return;
    }
    if (g_ps.fmt != g_ov.pipe_fmt) {
        for (unsigned i = 0; i < 3; i++) {
            if (g_ov.pipe[i]) {
                T.vkDestroyPipeline(g_hvk.dev, g_ov.pipe[i], NULL);
            }
            g_ov.pipe[i] = ov_pipeline(g_ps.fmt, i);
        }
        g_ov.pipe_fmt = g_ps.fmt;
    }
    memcpy(f->vmap, g_ov.v, (size_t)n);
    const VkDeviceSize zero = 0;
    T.vkCmdBindVertexBuffers(cb, 0, 1, &f->vbuf, &zero);
    VkViewport vp = { 0, 0, (float)iw, (float)ih, 0.0f, 1.0f };
    T.vkCmdSetViewport(cb, 0, 1, &vp);
    const float ww = (float)g_ps.wsize.width, wh = (float)g_ps.wsize.height;
    const float pc[8] = { 2.0f / ww, 2.0f / wh, 0, 0, 0, 0, 0, 0 };
    uint32_t bound = ~0u;
    for (uint32_t i = 0; i < g_ov.nc; i++) {
        const HleOvCmd *c = &g_ov.c[i];
        if (!c->count || c->first + c->count > g_ov.nv || c->blend > HLE_OV_PREMUL || !g_ov.pipe[c->blend]) {
            continue;
        }
        VkDescriptorSet ds;
        if (c->tex == HLE_OV_SCENE || c->tex == HLE_OV_SCENE_BLUR) {
            if (!scene_ok || (c->tex == HLE_OV_SCENE_BLUR && g_ov.blur_key != g_ov.comp_key)) {
                continue;
            }
            ds = f->ovs[c->tex == HLE_OV_SCENE ? 0 : 1];
        } else if (c->tex < OV_TEX_MAX && g_ov.tex[c->tex].state == 2 && g_ov.tex[c->tex].img) {
            ds = g_ov.tex[c->tex].set;
        } else {
            continue;
        }
        if (c->blend != bound) {
            T.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ov.pipe[c->blend]);
            T.vkCmdPushConstants(cb, g_ps.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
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
        T.vkCmdSetScissor(cb, 0, 1, &sc);
        T.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ps.pl, 0, 1, &ds, 0, NULL);
        T.vkCmdDraw(cb, c->count, 1, c->first, 0);
    }
}

#ifdef _WIN32
/* The pass done into a shared image: handed over to the frame (its queue
 * family the external's), our timeline and the frame's drawn one signalled,
 * the frame told. */
static void remote_end(VkCommandBuffer cb, PsFrame *f, VkImage dst, bool shot, uint32_t iw, uint32_t ih, uint64_t key)
{
    VkImageLayout at = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkPipelineStageFlags2 st = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkAccessFlags2 ac = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    if (shot) {
        barrier(cb, dst, at, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, st, ac, VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT);
        shot_copy(cb, dst);
        at = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        st = VK_PIPELINE_STAGE_2_COPY_BIT;
        ac = 0;
    }
    /* to D3D12 (the external queue family), in the layout its COMMON is */
    VkImageMemoryBarrier2 rel = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = st, .srcAccessMask = ac,
        .dstStageMask = VK_PIPELINE_STAGE_2_NONE, .dstAccessMask = 0, .oldLayout = at,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = g_hvk.qfam,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL, .image = dst,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VkDependencyInfo di = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                            .pImageMemoryBarriers = &rel };
    T.vkCmdPipelineBarrier2(cb, &di);
    T.vkEndCommandBuffer(cb);
    const uint64_t value = g_ps.submitted + 1, v = g_rm.v + 1;
    /* Two batches: the picture, its drawing signalling the frame's `ready`
     * fence = v (a binary semaphore with the D3D12 fence's value, as
     * RetroArch's present gives it: VkD3D12FenceSubmitInfoKHR); then this
     * side's timeline, after it. */
    const VkD3D12FenceSubmitInfoKHR fv = { .sType = VK_STRUCTURE_TYPE_D3D12_FENCE_SUBMIT_INFO_KHR,
                                           .signalSemaphoreValuesCount = 1, .pSignalSemaphoreValues = &v };
    const VkTimelineSemaphoreSubmitInfo tv = { .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                                               .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &value };
    const VkSubmitInfo si[2] = {
        { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &fv, .commandBufferCount = 1,
          .pCommandBuffers = &cb, .signalSemaphoreCount = 1, .pSignalSemaphores = &g_rm.ready },
        { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &tv, .signalSemaphoreCount = 1,
          .pSignalSemaphores = &g_ps.tl } };
    hle_vk_queue_lock();
    const int64_t ts0 = hle_now_ns();
    const VkResult r = T.vkQueueSubmit(g_hvk.queue, 2, si, VK_NULL_HANDLE);
    g_submit_ns += hle_now_ns() - ts0;
    hle_vk_queue_unlock();
    if (g_ps.using) {
        g_ps.using = false;
        hle_disp_use_end();
    }
    if (r != VK_SUCCESS) {
        hle_vk_check(r, "vkQueueSubmit (the frame's picture)");
        g_ps.cur = (g_ps.cur + 1) % PS_FRAMES;
        return;
    }
    g_ps.submitted = value;
    f->value = value;
    g_rm.v = v;
    g_rm.val[g_ps.idx] = v;
    if (shot) {
        shot_start(value, g_ps.shot_rect.extent.width, g_ps.shot_rect.extent.height);
    }
    /* when it is due: a frame's first picture (one drawn again for the
     * overlay over it comes as it is) */
    {
        static uint32_t s_due_serial;
        static LONGLONG s_qpf;
        const bool first = g_ps.have && g_ps.serial != s_due_serial;
        s_due_serial = g_ps.serial;
        LONG64 due = 0;
        /* this process's clock to the counter's, both read now */
        struct timespec ts;
        LARGE_INTEGER c;
        if (!s_qpf) {
            LARGE_INTEGER q;
            QueryPerformanceFrequency(&q);
            s_qpf = q.QuadPart;
        }
        clock_gettime(CLOCK_MONOTONIC, &ts);
        QueryPerformanceCounter(&c);
        const LONG64 mono = (LONG64)ts.tv_sec * 1000000000 + ts.tv_nsec;
        const LONG64 qpc = (LONG64)(c.QuadPart / s_qpf) * 1000000000 + (c.QuadPart % s_qpf) * 1000000000 / s_qpf;
        if (first && g_ps.f.due_ns) {
            due = (LONG64)g_ps.f.due_ns + (qpc - mono);
        }
        InterlockedExchange64((volatile LONG64 *)&g_rm.sh->src[g_rm.slot].due[g_ps.idx], due);
        /* the display's vsyncs as the frame has them, for the vblank: with
         * V-Sync its presents are timed (the lead they keep), without it
         * they come as before */
        static uint32_t s_sync_seq;
        const HleShareSrc *ss = &g_rm.sh->src[g_rm.slot];
        const uint32_t seq = ss->sync_seq;
        if (seq != s_sync_seq && ss->sync_ns > 0 && ss->sync_period_ns > 0) {
            s_sync_seq = seq;
            hle_host_display_sync((uint64_t)(ss->sync_ns - (qpc - mono)), (uint64_t)ss->sync_period_ns,
                                  g_vsync && ss->pace_lead_us > 0 ? (uint64_t)ss->pace_lead_us * 1000 : 0);
        }
        InterlockedExchange((volatile LONG *)&g_rm.sh->src[g_rm.slot].locked, hle_host_vblank_timed());
    }
    /* the newest picture, then the frame woken (it takes the newest it finds) */
    InterlockedExchange64((volatile LONG64 *)&g_rm.sh->src[g_rm.slot].latest, (LONG64)((v << 2) | g_ps.idx));
    SetEvent(g_rm.ev);
    g_ps.shown = true;
    g_ps.shown_key = key;
    g_ov.presented++;
    g_ps.cur = (g_ps.cur + 1) % PS_FRAMES;
}
#endif

static bool g_smooth2d = true;

void hle_present_set_smooth2d(bool on)
{
    g_smooth2d = on;
}

void hle_present_end(float sx, float sy, bool fxaa, int upscale, bool average, int down, uint64_t key)
{
    g_ps.shown = false;
    /* the presets (hle_present_set_presets): the tube's scales the picture
     * into its place itself, from the console's lines (no FXAA, FSR,
     * downsampling or built-in CRT filter); the signal's alone goes on
     * through the window's pass as the frame would */
    sl_sync();
    HleSlang *const tube = g_ps.have ? g_sl.run[SL_TUBE] : NULL;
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
    const uint32_t ww = g_ps.wsize.width, wh = g_ps.wsize.height, iw = g_ps.ext.width, ih = g_ps.ext.height;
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
    if (f->ramp_stale) {
        memcpy(g_ps.ubo_map + (size_t)g_ps.cur * PS_RAMP, g_ps.ramp, 768);
        const float k[4] = {g_ps.sat, 0.0f, 0.0f, 0.0f};
        memcpy(g_ps.ubo_map + (size_t)g_ps.cur * PS_RAMP + 768, k, sizeof(k));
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
    /* The 2D smoothing (#582, k_fs_block's): the steps at the edges of the
     * frame's 2D console pixels spread as a bilinear mix, into the tiles of
     * an image of ours near them (k_fs_tiles'), which go on as the frame
     * there, before FXAA (whose edges would break the blocks up): FXAA reads
     * them, or without it Pick puts them in a picture of the whole frame.
     * With the picture scaled up bilinearly or by FSR at a
     * render scale; nearest and integer scaling keep the console's pixels
     * square, the presets and the CRT filter take the console's lines,
     * downsampling to 1x too. */
    bool smooth_done = false, fxaa_pick = false;
    const uint32_t rs = MAX(g_hle_rscale, 1u);
    if (g_ps.have && g_smooth2d && rs > 1 && (upscale == HLE_UPSCALE_BILINEAR || upscale == HLE_UPSCALE_FSR) && !presets && !crt &&
        down != 1 && g_ps.pipe[P_BLOCK] && g_ps.pipe[P_NEAR] && g_ps.pipe[P_RUN] && g_ps.pipe[P_SMOOTH] &&
        g_ps.pipe[P_TILES] && g_ps.pipe[P_TILES2] && g_ps.pipe[P_PICK]) {
        const uint32_t bw = (g_ps.f.w + rs - 1) / rs, bh = (g_ps.f.h + rs - 1) / rs;
        const uint32_t tw = (g_ps.f.w + PS_TILE - 1) / PS_TILE, th = (g_ps.f.h + PS_TILE - 1) / PS_TILE;
        static const char what[] = "2D smoothing";
        const VkFormat u8 = VK_FORMAT_R8G8B8A8_UNORM;
        const float tile[4] = { (float)PS_TILE, 0.0f, 0.0f, 0.0f };
        if (img_target(&g_ps.bk, bw, bh, u8, what) && img_target(&g_ps.bn, bw, bh, u8, what) &&
            img_target(&g_ps.bp, bw, bh, u8, what) && img_target(&g_ps.sh, g_ps.f.w, g_ps.f.h, u8, what) &&
            img_target(&g_ps.sm, g_ps.f.w, g_ps.f.h, u8, what) && img_target(&g_ps.tc, tw, th, u8, what) &&
            img_target(&g_ps.tm, tw, th, u8, what)) {
            if (g_ps.sm.serial != g_ps.serial) {
                const float across[4] = { (float)rs, 0.0f, 0.0f, 0.0f }, downw[4] = { (float)rs, 1.0f, 0.0f, 0.0f };
                const float tiles[4] = { (float)rs, (float)PS_TILE, 0.0f, 0.0f };
                static const float full[4] = { -1.0f, -1.0f, 1.0f, 1.0f };
                img_pass(cb, f, SET_BLOCK, &g_ps.bk, block_pipe(rs), g_ps.f.view, across);
                img_pass(cb, f, SET_NEAR, &g_ps.bn, g_ps.pipe[P_NEAR], g_ps.bk.view, across);
                img_pass(cb, f, SET_RUN, &g_ps.bp, g_ps.pipe[P_RUN], g_ps.bn.view, across);
                img_pass(cb, f, SET_TILES, &g_ps.tc, g_ps.pipe[P_TILES], g_ps.bp.view, tiles);
                /* read by Smooth's vertex shader too: a barrier over all later commands */
                img_pass_rect(cb, f, f->set[SET_TILES2], &g_ps.tm, g_ps.pipe[P_TILES2], g_ps.tc.view, full, tile);
                for (unsigned i = 0; i < 2; i++) {
                    set_img(f->set[i ? SET_SMOOTH_V : SET_SMOOTH], 2, g_ps.bp.view);
                    set_img(f->set[i ? SET_SMOOTH_V : SET_SMOOTH], 3, g_ps.tm.view);
                }
                img_pass_tiles(cb, f, SET_SMOOTH, &g_ps.sh, g_ps.pipe[P_SMOOTH], g_ps.f.view, 1.0f, across);
                img_pass_tiles(cb, f, SET_SMOOTH_V, &g_ps.sm, g_ps.pipe[P_SMOOTH], g_ps.sh.view, 1.0f, downw);
                g_ps.sm.serial = g_ps.serial;
                g_ps.sh.serial = 0;         /* Smooth's tiles across in it, not Pick's frame */
            }
            /* FXAA picks the pixels itself; without it Pick makes the whole
             * picture, into sh (done with) */
            fxaa_pick = fxaa && g_ps.pipe[P_FXAA] && g_ps.pipe[P_FXAA_PICK] &&
                        img_target(&g_ps.fx, g_ps.f.w, g_ps.f.h, VK_FORMAT_R8G8B8A8_UNORM, "FXAA");
            if (!fxaa_pick && g_ps.sh.serial != g_ps.serial) {
                set_img(f->set[SET_PICK], 2, g_ps.sm.view);
                set_img(f->set[SET_PICK], 3, g_ps.tm.view);
                img_pass(cb, f, SET_PICK, &g_ps.sh, g_ps.pipe[P_PICK], g_ps.f.view, tile);
                g_ps.sh.serial = g_ps.serial;
            }
            src = fxaa_pick ? g_ps.f.view : g_ps.sh.view;
            smooth_done = true;
        } else {
            g_ps.pipe[P_BLOCK] = VK_NULL_HANDLE;    /* no images for it: off */
        }
    }
    if (g_ps.have && fxaa && g_ps.pipe[P_FXAA]) {
        if (img_target(&g_ps.fx, g_ps.f.w, g_ps.f.h, VK_FORMAT_R8G8B8A8_UNORM, "FXAA")) {
            if (g_ps.fx.serial != g_ps.serial || g_ps.fx.smooth != smooth_done) {
                static const float none[4];
                if (fxaa_pick) {
                    const float tile[4] = { (float)PS_TILE, 0.0f, 0.0f, 0.0f };
                    set_img(f->set[SET_FXAA], 2, g_ps.sm.view);
                    set_img(f->set[SET_FXAA], 3, g_ps.tm.view);
                    img_pass(cb, f, SET_FXAA, &g_ps.fx, g_ps.pipe[P_FXAA_PICK], g_ps.f.view, tile);
                } else {
                    img_pass(cb, f, SET_FXAA, &g_ps.fx, g_ps.pipe[P_FXAA], src, none);
                }
                g_ps.fx.serial = g_ps.serial;
                g_ps.fx.smooth = smooth_done;
            }
            src = g_ps.fx.view;
            fxaa_done = true;
        } else {
            g_ps.pipe[P_FXAA] = VK_NULL_HANDLE;     /* no image for it: FXAA off */
        }
    }
    /* the presets' input: the part in sight at the console's lines (the
     * signal's preset over it), which goes on as the frame, at its place cut
     * to what's in sight */
    HleSlangImg sl_src = { 0 };
    bool sl = false;
    const float full_x = sx, full_y = sy;   /* the whole frame's place (hle_present_frame_rect) */
    if (presets) {
        const float vx = fminf(fminf(sx, g_clip_x), 1.0f), vy = fminf(fminf(sy, g_clip_y), 1.0f);
        sl = sl_input(cb, f, src, sx, sy, vx, vy, (uint32_t)(vx * (float)iw + 0.5f), &sl_src);
        if (sl) {
            src = sl_src.img == g_sl.mid.img ? g_sl.mid.view : g_sl.in.view;
            sx = vx;
            sy = vy;
        }
    }
    const float vis_x = sx, vis_y = sy;
    /* downsampling: a frame at a render scale above `down` averaged into
     * an image at the console's resolution times it, which goes on as the
     * frame (a new frame, FXAA's or not, or a new size: made again) */
    uint32_t fw = sl ? sl_src.w : g_ps.f.w, fh = sl ? sl_src.h : g_ps.f.h, dw = 0, dh = 0;
    const int scale = (int)g_hle_rscale;       /* the scale its slots were made at */
    if (g_ps.have && down > 0 && scale > down && g_ps.pipe[P_DOWN]) {
        dw = g_ps.f.w * (uint32_t)down / (uint32_t)scale;
        dh = g_ps.f.h * (uint32_t)down / (uint32_t)scale;
        if (!dw || !dh || dw >= g_ps.f.w || !img_target(&g_ps.dn, dw, dh, VK_FORMAT_R8G8B8A8_UNORM, "downsampling")) {
            dw = dh = 0;
        }
    }
    if (dw) {
        if (g_ps.dn.serial != g_ps.serial || g_ps.dn.fxaa != fxaa_done || g_ps.dn.smooth != smooth_done) {
            const float extra[4] = { (float)g_ps.f.w / (float)dw, (float)g_ps.f.h / (float)dh, 0.0f, 0.0f };
            img_pass(cb, f, SET_DOWN, &g_ps.dn, g_ps.pipe[P_DOWN], src, extra);
            g_ps.dn.serial = g_ps.serial;
            g_ps.dn.fxaa = fxaa_done;
            g_ps.dn.smooth = smooth_done;
        }
        src = g_ps.dn.view;
        fw = dw;
        fh = dh;
    }
    /* Integer scaling (#541): the frame at whole multiples of its pixels,
     * the largest whose part in sight fits the frame's place (one at least),
     * its width the multiple nearest to its shape's, on whole pixels of the
     * window's image, sampled as nearest neighbours: every pixel of it the
     * same size on the screen. The frame as rendered while it fits once,
     * else the console's pixels (the frame averaged down into them). Grown
     * by overscan or the crop, the clip is the multiple's part in sight. */
    float rect[4] = { -sx, -sy, sx, sy };
    const uint32_t cw = g_ps.f.w / (uint32_t)MAX(scale, 1), ch = g_ps.f.h / (uint32_t)MAX(scale, 1);
    if (g_ps.have && upscale == HLE_UPSCALE_INTEGER && cw && ch && iw && ih && sx > 0.0f && sy > 0.0f) {
        const float kx = g_grow_x, ky = g_grow_y;
        const float bw = sx / kx * (float)iw, bh = sy / ky * (float)ih;     /* the place's pixels */
        const float a = (sx * (float)iw) / (sy * (float)ih);              /* the whole frame's shape */
        float uw = (float)fw, uh = (float)fh;
        if (sl || uh / ky > bh + 0.5f || uw / kx > bw + 0.5f) {
            uw = (float)cw;
            uh = (float)ch;
        }
        const float k = fmaxf(floorf(bh * ky / uh + 0.0001f), 1.0f);
        const float nh = k * uh;
        float kw = fmaxf(roundf(nh * a / uw), 1.0f);
        kw = fmaxf(fminf(kw, floorf(bw * kx / uw + 0.0001f)), 1.0f);
        const float nw = kw * uw;
        const float x0 = floorf(((float)iw - nw) * 0.5f), y0 = floorf(((float)ih - nh) * 0.5f);
        rect[0] = 2.0f * x0 / (float)iw - 1.0f;
        rect[2] = rect[0] + 2.0f * nw / (float)iw;
        rect[1] = 2.0f * y0 / (float)ih - 1.0f;
        rect[3] = rect[1] + 2.0f * nh / (float)ih;
        sx = nw / (float)iw;
        sy = nh / (float)ih;
        if (kx > 1.0f) {
            g_clip_x = fminf(sx / kx, 1.0f);
        }
        if (ky > 1.0f) {
            g_clip_y = fminf(sy / ky, 1.0f);
        }
    }
    /* the frame's pixels per window pixel: over 1 (either axis) averaged
     * down, under 1 scaled up as chosen; FSR's EASU into its image first
     * (a new frame, or a new size), its RCAS on the way into the window */
    const float vw = sx * (float)ww, vh = sy * (float)wh;
    const float rx = g_ps.have ? (float)fw / vw : 1.0f, ry = g_ps.have ? (float)fh / vh : 1.0f;
    const bool area = (rx > 1.01f || ry > 1.01f) && average && g_ps.pipe[P_AREA];
    bool fsr = g_ps.have && !area && !crt && (rx < 0.99f || ry < 0.99f) && upscale == HLE_UPSCALE_FSR &&
               g_ps.pipe[P_EASU] && g_ps.pipe[P_RCAS];
    if (fsr && !img_target(&g_ps.up, (uint32_t)(vw + 0.5f), (uint32_t)(vh + 0.5f), VK_FORMAT_R8G8B8A8_UNORM, "FSR")) {
        g_ps.pipe[P_EASU] = VK_NULL_HANDLE;         /* no image for it: bilinear */
        fsr = false;
    }
    if (fsr && (g_ps.up.serial != g_ps.serial || g_ps.up.fxaa != fxaa_done || g_ps.up.down != (dw != 0) ||
                g_ps.up.smooth != smooth_done)) {
        const float extra[4] = { (float)fw, (float)fh, (float)g_ps.up.w, (float)g_ps.up.h };
        img_pass(cb, f, SET_EASU, &g_ps.up, g_ps.pipe[P_EASU], src, extra);
        g_ps.up.serial = g_ps.serial;
        g_ps.up.fxaa = fxaa_done;
        g_ps.up.down = dw != 0;
        g_ps.up.smooth = smooth_done;
    }
    /* where the whole frame went: the presets' pass shows the part in sight
     * alone, the rest past the window's edges */
    {
        const float gx = sl && vis_x > 0.0f ? full_x / vis_x : 1.0f, gy = sl && vis_y > 0.0f ? full_y / vis_y : 1.0f;
        g_frame_rect[0] = rect[0] * gx;
        g_frame_rect[1] = rect[1] * gy;
        g_frame_rect[2] = rect[2] * gx;
        g_frame_rect[3] = rect[3] * gy;
    }
    /* the picture's pass: p over the frame's place, from `from` */
    unsigned p = P_BILINEAR;
    float pc[8] = { rect[0], rect[1], rect[2], rect[3], 0.0f, 0.0f, 0.0f, 0.0f };
    VkImageView from = src;
    if (area) {
        p = P_AREA;
        pc[4] = rx;
        pc[5] = ry;
    } else if (fsr) {
        p = P_RCAS;
        pc[4] = 0.8705506f;                 /* sharpness 0.2 stops: 2^-0.2 (FsrRcasCon, AMD's sample's) */
        from = g_ps.up.view;
    }
    if (crt && g_ps.pipe[P_CRT]) {
        p = P_CRT;
        pc[4] = (float)crt;
        pc[5] = sl ? 1.0f : (float)(dw ? down : hle_host_render_scale());   /* the console's lines: the frame's over it */
        from = src;
    }
    /* the overlay: its textures first, the picture as one under a cover */
    const bool ov = g_ov.on && ov_init();
    g_ov_shown = ov;
    const bool cover = ov && (g_ov.flags & HLE_OV_COVER);
    bool scene_ok = false;
    if (ov || (g_ov.ok && g_ov.dirty)) {
        ov_textures(cb, f);
    }
    if (ov) {
        if (cover && (g_ov.scene || g_ov.blur)) {
            ov_scene(cb, f, p, pc, from, key);
            scene_ok = g_ov.comp.serial != 0;
        }
    }
    VkImage dst = g_ps.img[g_ps.idx];
#ifdef _WIN32
    if (g_rm.on) {
        /* the frame's image back from D3D12 (the external queue family) */
        VkImageMemoryBarrier2 acq = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
            .dstQueueFamilyIndex = g_hvk.qfam, .image = dst, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
        VkDependencyInfo adi = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                                 .pImageMemoryBarriers = &acq };
        T.vkCmdPipelineBarrier2(cb, &adi);
    } else
#endif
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
        const uint32_t x0 = (uint32_t)((1.0f - sx) * 0.5f * (float)iw + 0.5f);
        const uint32_t y0 = (uint32_t)((1.0f - sy) * 0.5f * (float)ih + 0.5f);
        tvp[0] = (float)x0;
        tvp[1] = (float)y0;
        tvp[2] = (float)(iw > 2 * x0 ? iw - 2 * x0 : 1);
        tvp[3] = (float)(ih > 2 * y0 ? ih - 2 * y0 : 1);
        const HleSlangImg out = { dst, g_ps.fmt, iw, ih };
        tube_drawn = hle_slang_frame(tube, cb, g_sl.frames, &sl_src, &out, tvp, g_sl.sub, g_sl.cur_nsub, 60.0f);
    }
    rendering_op(cb, g_ps.view[g_ps.idx], iw, ih, tube_drawn ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR);
    if (g_ps.have && !cover && !black) {
        if (!tube_drawn) {
            g_smp_near = p == P_BILINEAR && (upscale == HLE_UPSCALE_NEAREST || upscale == HLE_UPSCALE_INTEGER);
            quad_clipped(cb, f, SET_WINDOW, g_ps.pipe[p], from, pc, iw, ih);
            g_smp_near = false;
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
                tvp[0] = (1.0f - sx) * 0.5f * (float)iw;
                tvp[1] = (1.0f - sy) * 0.5f * (float)ih;
                tvp[2] = sx * (float)iw;
                tvp[3] = sy * (float)ih;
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
        ov_draw(cb, f, iw, ih, scene_ok);
    }
    T.vkCmdEndRendering(cb);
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
            g_ps.shot_rect = shot_rect(sx, sy, iw, ih);
            if (!shot_buf((VkDeviceSize)g_ps.shot_rect.extent.width * g_ps.shot_rect.extent.height * 4)) {
                shot_ended(false, "no memory for its copy");
                g_ps.shot_want = false;
            } else {
                shot = true;
            }
        }
    }
#ifdef _WIN32
    if (g_rm.on) {
        remote_end(cb, f, dst, shot, iw, ih, key);
        return;
    }
#endif
    if (shot) {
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
     * with nothing left to wait for, the wait ours and unlocked, not the
     * driver's inside the present. */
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
    VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = cpu_wait ? 0 : 1,
                            .pWaitSemaphores = &g_ps.drawn[g_ps.idx], .swapchainCount = 1,
                            .pSwapchains = &g_ps.sc, .pImageIndices = &g_ps.idx };
#ifdef __linux__
    const uint64_t pw = pw_id();
    VkPresentIdKHR pidi = { .sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .swapchainCount = 1, .pPresentIds = &pw };
    if (pw) {
        pi.pNext = &pidi;
    }
#endif
    hle_vk_queue_lock();
    const int64_t ts0 = hle_now_ns();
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
    }
    if (g_ps.using) {
        g_ps.using = false;
        hle_disp_use_end();
    }
    VkResult pr = r;
    if (r == VK_SUCCESS) {
        if (cpu_wait) {
            const int64_t tw0 = hle_now_ns();
            wait_value(value);          /* (timed out: presented all the same, or the image stays ours) */
            g_wait_ns += hle_now_ns() - tw0;
        }
        hle_vk_queue_lock();
        const int64_t tp0 = hle_now_ns();
        pr = T.vkQueuePresentKHR(g_hvk.queue, &pi);
        g_present_ns += hle_now_ns() - tp0;
        hle_vk_queue_unlock();
    }
    if (pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR) {
        g_ps.shown = true;
        g_ps.shown_key = key;
        g_ov.presented++;
#ifdef __linux__
        if (pw) {
            pw_presented(pw);
        }
#endif
    }
    if (pr == VK_ERROR_OUT_OF_DATE_KHR || (pr == VK_SUBOPTIMAL_KHR && g_ps.follows)) {
        g_ps.stale = true;
    } else if (pr == VK_ERROR_SURFACE_LOST_KHR) {
        lose_window();
    } else if (pr == VK_ERROR_DEVICE_LOST) {
        hle_vk_lose(pr, "vkQueuePresentKHR");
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
