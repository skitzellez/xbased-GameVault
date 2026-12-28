/*
 * xbased HLE GPU — what the GPU makes of depths (see zcheck.h).
 */
#include "hw/xbox/hle/base.h"
#include "hw/xbox/hle/vk/zcheck.h"

#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/shader/ff.h"
#include "hw/xbox/hle/shader/glsl_compile.h"
#include "hw/xbox/hle/util/thread.h"
#include "hw/xbox/hle/vk/quirks.h"
#include "native/core/devenv.h"

#define T (g_hvk.t)

/* The mesh: a ground from the eye to the horizon, uneven, all over a target
 * of 640x480 at twice its size (a phone's GPU draws that in several tiles).
 * No triangle of it covers another. */
#define NX 24
#define NY 18
#define W 1280u
#define H 960u
#define FLAT_W 64u                      /* the offsets' target */
#define MAX_STEPS 16u
#define STR_(x) #x
#define STR(x) STR_(x)

#define PUSH_GLSL \
    "layout(push_constant) uniform P { vec4 mvp[3]; vec2 vp; float zscale; float z; float slope; } pc;\n"
typedef struct Push {
    float mvp[12];                      /* [0].x: as under W-buffering, [0].y: what the distances are
                                         * multiplied by, [1].w: the depths upside down (ff.h
                                         * HLE_ZCLIP_INV_GLSL) */
    float vp[2], zscale;
    float z;                            /* a flat quad's depth, or the pixel stage's offset in steps */
    float slope;                        /* and the part of the surface's slope that goes with it */
} Push;

/* A corner's place on the screen, depth and distance, and from there to clip
 * space as a game's vertex program does it (shader/vsh.c tail) */
#define CORNER_GLSL \
    "  uint a = uint(g.x * 64 + g.y) * 0x9E3779B1u;\n" \
    "  a ^= a >> 15; a *= 0x85EBCA77u; a ^= a >> 13;\n" \
    "  precise vec4 oPos;\n" \
    "  oPos.w = float(1u << uint((" STR(NY) " - g.y) * 11 / " STR(NY) ")) * (1.0 + float(a & 0xFFFu) / 4096.0);\n" \
    "  oPos.xy = (vec2(g) + (vec2(a >> 12 & 0xFFu, a >> 20 & 0xFFu) / 255.0 - 0.5) * 0.4) *\n" \
    "            vec2(640.0 / " STR(NX) ".0, 480.0 / " STR(NY) ".0);\n" \
    "  oPos.z = (1.0002 - 1.0002 / oPos.w) * 16777215.0;\n" \
    "  float w = oPos.w * pc.mvp[0].y;\n" \
    "  vec2 ndc = oPos.xy * pc.vp + vec2(-1.0, 1.0);\n" \
    HLE_ZNORM_GLSL("oPos.z", "zN")
#define PLACE_GLSL "  gl_Position = vec4(ndc * w, pc.mvp[0].x != 0.0 ? 0.0 : zC, w);\n  vW = w;\n}\n"  /* (zC: ff.h's, setup) */

/* The first pass: its depth alone, a strip a row */
static const char k_vs_first[] =
    "#version 450\n" PUSH_GLSL
    "invariant gl_Position;\n"
    "layout(location = 9) out float vW;\n"
    "void main() {\n"
    "  int n = gl_VertexIndex, l = 2 * " STR(NX) " + 2;\n"
    "  ivec2 g = ivec2((n % l) >> 1, n / l + (n & 1));\n"
    CORNER_GLSL;

/* The second: another program, with more to give than a place, over a list of
 * the same triangles, each begun at another corner. Under W-buffering over the
 * first's strips: there the depth is a value the pixel stage is given like any
 * other, and those may well depend on which corner is the first (a Radeon
 * 890M's do), which a game leaves as it was. */
static const char k_vs_again[] =
    "#version 450\n" PUSH_GLSL
    "invariant gl_Position;\n"
    "layout(location = 0) out vec4 vColor;\n"
    "layout(location = 1) out vec4 vTex;\n"
    "layout(location = 9) out float vW;\n"
    "const ivec2 k_at[6] = ivec2[](ivec2(1, 0), ivec2(0, 0), ivec2(0, 1), ivec2(1, 0), ivec2(0, 1), ivec2(1, 1));\n"
    "void main() {\n"
    "  int n = gl_VertexIndex, c = n / 6, l = 2 * " STR(NX) " + 2;\n"
    "  ivec2 g = pc.mvp[0].x != 0.0 ? ivec2((n % l) >> 1, n / l + (n & 1)) :\n"
    "            ivec2(c % " STR(NX) ", c / " STR(NX) ") + k_at[n % 6];\n"
    "  vec3 d = normalize(vec3(g.x + 1, 2.0, g.y + 3));\n"
    "  vColor = vec4(max(dot(d, vec3(0.6, 0.64, 0.48)), 0.0)) + vec4(0.1, 0.2, 0.3, 0.0);\n"
    CORNER_GLSL
    "  vTex = vec4(oPos.xy * 0.01, oPos.w * 0.001, 1.0);\n";

static const char k_vs_flat[] =
    "#version 450\n" PUSH_GLSL
    "void main() {\n"
    "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, pc.z, 1.0);\n"
    "}\n";

/* On a GPU without 24-bit depth the pixel stage makes the buffer's steps of a
 * float one's (shader/psh.c HLE_PSH_ZCUT), a game's offset with them */
#define CUT_GLSL \
    "  { float zo = pc.z + pc.slope * max(abs(dFdx(gl_FragCoord.z)), abs(dFdy(gl_FragCoord.z))) * 16777215.0;\n" \
    "    float zd = clamp(floor(gl_FragCoord.z * 16777215.0 + zo), 0.0, 16777215.0);\n" \
    HLE_D24_STEP_GLSL("zd", "gl_FragDepth") "  }\n"

/* Under W-buffering it makes the depth of the distance (ff.h HLE_WBUF_CALC_GLSL) */
#define W_GLSL \
    "  float wRaw = vW;\n" HLE_ZNORM_GLSL("wRaw", "wN") "  gl_FragDepth = clamp(wN, 0.0, 1.0);\n"
#define W_SCALE 4095.0f                 /* the mesh's far end at a 24-bit buffer's */

static const char k_fs_none[] = "#version 450\nvoid main() {}\n";
static const char k_fs_first[] = "#version 450\n" PUSH_GLSL HLE_WBUF_IN_GLSL "void main() {\n";
static const char k_fs_again[] =
    "#version 450\n" PUSH_GLSL HLE_WBUF_IN_GLSL
    "layout(location = 0) in vec4 vColor;\n"
    "layout(location = 1) in vec4 vTex;\n"
    "layout(location = 0) out vec4 oColor;\n"
    "void main() {\n"
    "  oColor = clamp(vColor * (fract(vTex) + 0.5), 0.0, 1.0);\n";

typedef struct Img {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkFormat fmt;
    uint32_t w, h;
} Img;

#define MAX_QUERIES 8
#define MAX_PIPES 20

/* A check's objects, all gone at its end */
typedef struct Check {
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    VkQueryPool queries;
    VkPipelineLayout layout;
    VkShaderModule vs_first, vs_again, vs_flat, fs_first, fs_again, fs_first_w, fs_again_w, fs_none;
    VkPipeline pipe[MAX_PIPES];
    unsigned npipe;
    Img color, depth, flat[2];
    bool busy;                          /* the GPU still at it: nothing to be freed */
    const char *why;                    /* what didn't go, for the log */
} Check;

static struct {
    HleThread th;
    bool on;
    unsigned steps;                     /* HleCaps.zsteps */
    bool w_repeats;                     /* HleCaps.w_repeats */
    float unit[2];                      /* HleCaps.bias_unit, _unit16 */
} g_zc = { .steps = 1, .unit = { 1.0f, 1.0f } };

static bool has_stencil(VkFormat f)
{
    return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

static VkImageAspectFlags aspect(VkFormat f)
{
    return f == VK_FORMAT_B8G8R8A8_UNORM ? VK_IMAGE_ASPECT_COLOR_BIT :
           VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(f) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
}

static bool image(Check *c, Img *m, VkFormat f, uint32_t w, uint32_t h)
{
    const bool color = f == VK_FORMAT_B8G8R8A8_UNORM;
    const VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
        .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = (color ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) |
                 VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT };       /* (as a game's: vk/surf.c) */
    m->fmt = f;
    m->w = w;
    m->h = h;
    c->why = "no image";
    if (T.vkCreateImage(g_hvk.dev, &ici, NULL, &m->img) != VK_SUCCESS) {
        m->img = VK_NULL_HANDLE;
        return false;
    }
    const VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = m->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = f, .subresourceRange = { aspect(f), 0, 1, 0, 1 } };
    if (!hle_vk_image_memory(m->img, &m->mem, "memory (depth check)") ||
        T.vkCreateImageView(g_hvk.dev, &vci, NULL, &m->view) != VK_SUCCESS) {
        m->view = VK_NULL_HANDLE;
        return false;
    }
    c->why = NULL;
    return true;
}

static void image_free(Img *m)
{
    if (m->view) {
        T.vkDestroyImageView(g_hvk.dev, m->view, NULL);
    }
    if (m->img) {
        T.vkDestroyImage(g_hvk.dev, m->img, NULL);
    }
    if (m->mem) {
        T.vkFreeMemory(g_hvk.dev, m->mem, NULL);
    }
}

static VkShaderModule module(HleShaderStage st, const char *text, const char *part, const char *end)
{
    g_autofree char *src = g_strdup_printf("%s%s%s", text, part, end);
    size_t n = 0;
    uint32_t *spv = hle_glsl_compile(st, src, &n);
    VkShaderModule m = hle_vk_module(spv, n);
    g_free(spv);
    return m;
}

/* A pipeline over depth (and colour, unless that is NULL): with FIRST it
 * leaves its own, with another comparison it counts the pixels that pass
 * against what the depth buffer has, with an offset, and writes no depth */
#define FIRST  VK_COMPARE_OP_LESS_OR_EQUAL
#define BEHIND VK_COMPARE_OP_GREATER
#define UNLIKE VK_COMPARE_OP_NOT_EQUAL
static VkPipeline pipe_new(Check *c, VkShaderModule vs, VkShaderModule fs, VkPrimitiveTopology topo,
                           const Img *color, const Img *depth, VkCompareOp op, float bias, float slope)
{
    const bool again = op != FIRST;
    const VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" },
    };
    const VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    const VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = topo };
    const VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 };
    const VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f,
        .depthBiasEnable = bias != 0.0f, .depthBiasConstantFactor = bias, .depthBiasSlopeFactor = slope };
    const VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    const VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = VK_TRUE,
        .depthWriteEnable = !again, .depthCompareOp = op };
    const VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = again ? 0xF : 0 };
    const VkPipelineColorBlendStateCreateInfo bl = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = color != NULL, .pAttachments = &cba };
    const VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    const VkPipelineDynamicStateCreateInfo dy = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = ARRAY_SIZE(dyn), .pDynamicStates = dyn };
    const VkPipelineRenderingCreateInfo ri = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = color != NULL, .pColorAttachmentFormats = color ? &color->fmt : NULL,
        .depthAttachmentFormat = depth->fmt,
        .stencilAttachmentFormat = has_stencil(depth->fmt) ? depth->fmt : VK_FORMAT_UNDEFINED };
    const VkGraphicsPipelineCreateInfo gci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
        .stageCount = 2, .pStages = st, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pDepthStencilState = &ds, .pColorBlendState = &bl, .pDynamicState = &dy, .layout = c->layout };
    VkPipeline p = VK_NULL_HANDLE;
    if (c->npipe == MAX_PIPES || !vs || !fs ||
        T.vkCreateGraphicsPipelines(g_hvk.dev, VK_NULL_HANDLE, 1, &gci, NULL, &p) != VK_SUCCESS) {
        c->why = "no pipeline";
        return VK_NULL_HANDLE;
    }
    return c->pipe[c->npipe++] = p;
}

/* ---- a command buffer's worth */

static bool begin(Check *c)
{
    const VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                          .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (T.vkBeginCommandBuffer(c->cb, &bi) != VK_SUCCESS) {
        return false;
    }
    T.vkCmdResetQueryPool(c->cb, c->queries, 0, MAX_QUERIES);
    return true;
}

/* The pass over color (or none) and depth, their pictures cleared or kept */
static void pass(Check *c, const Img *color, const Img *depth, bool clear, bool zinv)
{
    const VkPipelineStageFlags zst = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                     VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    VkImageMemoryBarrier b[2];
    const Img *im[2] = { depth, color };
    for (unsigned i = 0; i < 2 && im[i]; i++) {
        const VkImageLayout l = i ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL :
                                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        const VkAccessFlags wr = i ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT :
                                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        const VkAccessFlags rd = i ? VK_ACCESS_COLOR_ATTACHMENT_READ_BIT :
                                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        b[i] = (VkImageMemoryBarrier){
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = clear ? 0 : wr, .dstAccessMask = rd | wr,
            .oldLayout = clear ? VK_IMAGE_LAYOUT_UNDEFINED : l, .newLayout = l,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = im[i]->img, .subresourceRange = { aspect(im[i]->fmt), 0, 1, 0, 1 } };
    }
    const VkPipelineStageFlags at = zst | (color ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : 0);
    T.vkCmdPipelineBarrier(c->cb, at, at, 0, 0, NULL, 0, NULL, color ? 2 : 1, b);
    const VkAttachmentLoadOp load = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    const VkRenderingAttachmentInfo ca = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = color ? color->view : VK_NULL_HANDLE,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = load,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE };
    const VkRenderingAttachmentInfo za = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = depth->view,
        .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, .loadOp = load,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = { .depthStencil = { 1.0f, 0 } } };
    const VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { depth->w, depth->h } },
        .layerCount = 1, .colorAttachmentCount = color != NULL, .pColorAttachments = color ? &ca : NULL,
        .pDepthAttachment = &za, .pStencilAttachment = has_stencil(depth->fmt) ? &za : NULL };
    T.vkCmdBeginRendering(c->cb, &ri);
    /* (as a game's draws: vk/draw.c) */
    const VkViewport v = { 0, (float)depth->h, (float)depth->w, -(float)depth->h, zinv ? 1.0f : 0.0f,
                           zinv ? 0.0f : 1.0f };
    const VkRect2D sc = { { 0, 0 }, { depth->w, depth->h } };
    T.vkCmdSetViewport(c->cb, 0, 1, &v);
    T.vkCmdSetScissor(c->cb, 0, 1, &sc);
}

/* query < 0: none */
static void draw(Check *c, VkPipeline p, const Push *pc, uint32_t first, uint32_t n, uint32_t times, int query)
{
    T.vkCmdBindPipeline(c->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    T.vkCmdPushConstants(c->cb, c->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                         sizeof(*pc), pc);
    if (query >= 0) {
        /* (precise where there is that, as a game's: the Xbox Series X's
         * others say 1 for a draw with every pixel behind) */
        T.vkCmdBeginQuery(c->cb, c->queries, (uint32_t)query,
                          g_hvk.caps.occl_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    }
    for (uint32_t i = 0; i < times; i++) {
        T.vkCmdDraw(c->cb, n, 1, first + i * n, 0);
    }
    if (query >= 0) {
        T.vkCmdEndQuery(c->cb, c->queries, (uint32_t)query);
    }
}

/* What was recorded done, and its n queries' counts (why: for the caller to
 * take back if they make sense) */
static bool finish(Check *c, uint64_t *count, unsigned n)
{
    T.vkCmdEndRendering(c->cb);
    c->why = "not run";
    if (T.vkEndCommandBuffer(c->cb) != VK_SUCCESS || T.vkResetFences(g_hvk.dev, 1, &c->fence) != VK_SUCCESS) {
        return false;
    }
    const VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                              .pCommandBuffers = &c->cb };
    hle_vk_queue_lock();
    const VkResult r = T.vkQueueSubmit(g_hvk.queue, 1, &si, c->fence);
    hle_vk_queue_unlock();
    if (r != VK_SUCCESS) {
        return false;
    }
    c->busy = true;
    if (T.vkWaitForFences(g_hvk.dev, 1, &c->fence, VK_TRUE, 3000000000ull) != VK_SUCCESS) {
        return false;
    }
    c->busy = false;
    c->why = "no count";
    /* (waited for: they may be there a moment after the fence, vk/back.c
     * vis_count(), on the Xbox Series X too) */
    if (T.vkGetQueryPoolResults(g_hvk.dev, c->queries, 0, n, n * sizeof(*count), count, sizeof(*count),
                                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS) {
        return false;
    }
    c->why = "a count that can't be";
    return true;
}

static bool setup(Check *c, bool cut)
{
    const VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                          .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                          .queueFamilyIndex = g_hvk.qfam };
    const VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    const VkQueryPoolCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                        .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = MAX_QUERIES };
    const VkPushConstantRange pr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push) };
    const VkPipelineLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                             .pushConstantRangeCount = 1, .pPushConstantRanges = &pr };
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    if (T.vkCreateCommandPool(g_hvk.dev, &pci, NULL, &c->pool) != VK_SUCCESS ||
        (cai.commandPool = c->pool, T.vkAllocateCommandBuffers(g_hvk.dev, &cai, &c->cb)) != VK_SUCCESS ||
        T.vkCreateFence(g_hvk.dev, &fci, NULL, &c->fence) != VK_SUCCESS ||
        T.vkCreateQueryPool(g_hvk.dev, &qci, NULL, &c->queries) != VK_SUCCESS ||
        T.vkCreatePipelineLayout(g_hvk.dev, &lci, NULL, &c->layout) != VK_SUCCESS) {
        return false;
    }
    const char *clip = g_hvk.caps.zinv ? HLE_ZCLIP_INV_GLSL("zN", "w", "zC") : HLE_ZCLIP_GLSL("zN", "w", "zC");
    const char *step = cut ? CUT_GLSL : "";
    c->vs_first = module(HLE_SHADER_VERTEX, k_vs_first, clip, PLACE_GLSL);
    c->vs_again = module(HLE_SHADER_VERTEX, k_vs_again, clip, PLACE_GLSL);
    c->vs_flat = module(HLE_SHADER_VERTEX, k_vs_flat, "", "");
    c->fs_first = module(HLE_SHADER_FRAGMENT, k_fs_first, step, "}\n");
    c->fs_again = module(HLE_SHADER_FRAGMENT, k_fs_again, step, "}\n");
    c->fs_first_w = module(HLE_SHADER_FRAGMENT, k_fs_first, W_GLSL, "}\n");
    c->fs_again_w = module(HLE_SHADER_FRAGMENT, k_fs_again, W_GLSL, "}\n");
    c->fs_none = module(HLE_SHADER_FRAGMENT, k_fs_none, "", "");
    return c->vs_first && c->vs_again && c->vs_flat && c->fs_first && c->fs_again && c->fs_first_w &&
           c->fs_again_w && c->fs_none;
}

static void cleanup(Check *c)
{
    if (c->busy) {
        return;                         /* (its GPU work never came back: left) */
    }
    for (unsigned i = 0; i < c->npipe; i++) {
        T.vkDestroyPipeline(g_hvk.dev, c->pipe[i], NULL);
    }
    const VkShaderModule m[] = { c->vs_first, c->vs_again, c->vs_flat, c->fs_first, c->fs_again, c->fs_first_w,
                                 c->fs_again_w, c->fs_none };
    for (unsigned i = 0; i < ARRAY_SIZE(m); i++) {
        if (m[i]) {
            T.vkDestroyShaderModule(g_hvk.dev, m[i], NULL);
        }
    }
    image_free(&c->color);
    image_free(&c->depth);
    image_free(&c->flat[0]);
    image_free(&c->flat[1]);
    if (c->layout) {
        T.vkDestroyPipelineLayout(g_hvk.dev, c->layout, NULL);
    }
    if (c->queries) {
        T.vkDestroyQueryPool(g_hvk.dev, c->queries, NULL);
    }
    if (c->fence) {
        T.vkDestroyFence(g_hvk.dev, c->fence, NULL);
    }
    if (c->pool) {
        T.vkDestroyCommandPool(g_hvk.dev, c->pool, NULL);
    }
}

/* The steps of an integer depth buffer that a polygon offset's constant of -1
 * brings a quad nearer: one is drawn, then others behind it by one step more
 * each time, with that offset, until one is left behind. 0: not known */
static unsigned offset_unit(Check *c, Img *im, VkFormat f)
{
    const float step = f == VK_FORMAT_D16_UNORM ? 1.0f / 65535.0f : 0x1p-24f, base = f == VK_FORMAT_D16_UNORM ?
                       50000.0f : 12000000.0f;
    if (!image(c, im, f, FLAT_W, FLAT_W) || !begin(c)) {
        return 0;
    }
    const VkPrimitiveTopology tri = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipeline first = pipe_new(c, c->vs_flat, c->fs_none, tri, NULL, im, FIRST, 0.0f, 0.0f);
    VkPipeline again = pipe_new(c, c->vs_flat, c->fs_none, tri, NULL, im, BEHIND, -1.0f, 0.0f);
    if (!first || !again) {
        return 0;
    }
    Push pc = { .z = base * step };
    pass(c, NULL, im, true, false);
    draw(c, first, &pc, 0, 3, 1, -1);
    uint64_t n[MAX_QUERIES] = { 0 };
    for (unsigned k = 0; k < MAX_QUERIES; k++) {
        pc.z = (base + (float)k) * step;
        draw(c, again, &pc, 0, 3, 1, (int)k);
    }
    if (!finish(c, n, MAX_QUERIES) || n[0]) {
        return 0;
    }
    unsigned u = 0;
    while (u + 1 < MAX_QUERIES && !n[u + 1]) {
        u++;
    }
    if (u == MAX_QUERIES - 1) {
        return 0;
    }
    c->why = NULL;
    return u;
}

/* The fewest steps toward the eye (with hle_redraw_slope) that leave none of
 * the second pass behind the first; *behind: its pixels that are with none.
 * -1: not known (a mesh not drawn, or a second one pushed well behind and not
 * told from the first) */
static int redraw_steps(Check *c, bool cut, float unit, uint64_t *behind)
{
    const VkFormat f = cut ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_D24_UNORM_S8_UINT;
    const VkPrimitiveTopology strip = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, list = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    if (!image(c, &c->color, VK_FORMAT_B8G8R8A8_UNORM, W, H) || !image(c, &c->depth, f, W, H)) {
        return -1;
    }
    const bool zinv = g_hvk.caps.zinv;
    Push pc = { .vp = { 2.0f / 640.0f, -2.0f / 480.0f }, .zscale = 0x1p-24f };
    pc.mvp[1] = 1.0f;
    pc.mvp[7] = zinv;
    VkPipeline first = pipe_new(c, c->vs_first, c->fs_first, strip, &c->color, &c->depth, FIRST, 0.0f, 0.0f);
    if (!first || !begin(c)) {
        return -1;
    }
    uint64_t n[MAX_QUERIES] = { 0 };
    pass(c, &c->color, &c->depth, true, zinv);
    draw(c, first, &pc, 0, 2 * NX + 2, NY, 0);
    if (!finish(c, n, 1) || !n[0]) {
        return -1;
    }
    /* the second in a command buffer of its own: with none, then, if pixels
     * were behind, with more and more */
    static const int8_t k_steps[2][MAX_QUERIES] = { { 0, -64 }, { 1, 2, 3, 4, 6, 8, 12, MAX_STEPS } };
    for (unsigned r = 0; r < 2; r++) {
        const unsigned nq = r ? MAX_QUERIES : 2;
        const float slope = r ? -hle_redraw_slope() : 0.0f;
        VkPipeline p[MAX_QUERIES];
        for (unsigned i = 0; i < nq; i++) {
            p[i] = cut && i ? p[0] : pipe_new(c, c->vs_again, c->fs_again, list, &c->color, &c->depth, BEHIND,
                                              cut ? 0.0f : -(float)k_steps[r][i] / unit, cut ? 0.0f : slope);
            if (!p[i]) {
                return -1;
            }
        }
        if (!begin(c)) {
            return -1;
        }
        pass(c, &c->color, &c->depth, false, zinv);
        for (unsigned i = 0; i < nq; i++) {
            pc.z = -(float)k_steps[r][i];
            pc.slope = slope;
            draw(c, p[i], &pc, 0, 6 * NX * NY, 1, (int)i);
        }
        if (!finish(c, n, nq) || (!r && !n[1])) {
            return -1;
        }
        if (!r) {
            *behind = n[0];
        }
        c->why = NULL;
        for (unsigned i = 0; i < (r ? nq : 1); i++) {
            if (!n[i]) {
                return k_steps[r][i];
            }
        }
    }
    return MAX_STEPS;
}

/* Whether every pixel of the second pass has the depth of the first under
 * W-buffering, over redraw_steps' pictures (a third pass, farther by a part in
 * a thousand, has to be told from the first). */
static bool w_repeats(Check *c)
{
    const VkPrimitiveTopology strip = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    Push pc = { .mvp = { 1.0f, W_SCALE }, .vp = { 2.0f / 640.0f, -2.0f / 480.0f }, .zscale = 0x1p-24f };
    VkPipeline first = pipe_new(c, c->vs_first, c->fs_first_w, strip, &c->color, &c->depth, FIRST, 0.0f, 0.0f);
    VkPipeline again = pipe_new(c, c->vs_again, c->fs_again_w, strip, &c->color, &c->depth, UNLIKE, 0.0f, 0.0f);
    uint64_t n[2] = { 0, 0 };
    if (!first || !again || !begin(c)) {
        return false;
    }
    pass(c, &c->color, &c->depth, true, false);
    draw(c, first, &pc, 0, 2 * NX + 2, NY, 0);
    if (!finish(c, n, 1) || !n[0] || !begin(c)) {
        return false;
    }
    pass(c, &c->color, &c->depth, false, false);
    draw(c, again, &pc, 0, 2 * NX + 2, NY, 0);
    pc.mvp[1] *= 1.001f;
    draw(c, again, &pc, 0, 2 * NX + 2, NY, 1);
    if (!finish(c, n, 2) || !n[1]) {
        return false;
    }
    c->why = NULL;
    return !n[0];
}

static void *check_thread(void *arg)
{
    (void)arg;
    const int64_t t0 = hle_now_ns();
    const bool d24 = g_hvk.caps.d24s8;
    Check c = { 0 };
    unsigned unit[2] = { 0, 0 };
    uint64_t behind = 0;
    int steps = -1;
    bool wsame = false;
    if (setup(&c, !d24)) {
        unit[1] = offset_unit(&c, &c.flat[1], VK_FORMAT_D16_UNORM);
        unit[0] = d24 && !c.busy ? offset_unit(&c, &c.flat[0], VK_FORMAT_D24_UNORM_S8_UINT) : 0;
        if (unit[!d24] && !c.busy) {
            steps = redraw_steps(&c, !d24, d24 ? (float)unit[0] : 1.0f, &behind);
            wsame = steps >= 0 && w_repeats(&c);
        }
    }
    cleanup(&c);
    for (unsigned i = 0; i < 2; i++) {
        g_zc.unit[i] = unit[i] ? (float)unit[i] : 1.0f;
    }
    g_zc.steps = steps < 0 ? 1 : (unsigned)steps;
    g_zc.w_repeats = wsame;
    char u[64];
    snprintf(u, sizeof(u), d24 ? "%u of 16 bits, %u of 24" : "%u of 16 bits", unit[1], unit[0]);
    hle_log("xbased-hle-back", "depths: %s, over a W-buffer %s; the steps in an offset's unit: %s (%.0f ms%s%s)",
            steps < 0 ? "not found out whether a surface drawn again has those of the first time, a step for it" :
            !steps ? "a surface drawn again has those of the first time" : "a surface drawn again is behind itself",
            wsame ? "it has them" : "they are others or not found out", u, (double)(hle_now_ns() - t0) / 1e6, c.why ? ", " : "", c.why ? c.why : "");
    if (steps > 0) {
        hle_log("xbased-hle-back", "depths: %llu of %u pixels behind, %d step(s) toward the eye for such a pass%s",
                (unsigned long long)behind, W * H, steps, steps == MAX_STEPS ? ", or more" : "");
    }
    return NULL;
}

void hle_zcheck_start(void)
{
    g_zc.on = true;
    hle_thread_create(&g_zc.th, "hle.zcheck", check_thread, NULL, HLE_THREAD_JOINABLE);
}

void hle_zcheck_take(void)
{
    if (!g_zc.on) {
        return;
    }
    hle_thread_join(&g_zc.th);
    g_zc.on = false;
    /* (Turnip, from one command buffer to another, whatever the check said:
     * quirks.h) */
    g_hvk.caps.zsteps = MAX(g_zc.steps, hle_quirk(HLE_QUIRK_EQ_DEPTH_STEP) ? 1u : 0u);
    g_hvk.caps.w_repeats = g_zc.w_repeats && !hle_quirk(HLE_QUIRK_EQ_DEPTH_STEP);
    g_hvk.caps.bias_unit = g_zc.unit[0];
    g_hvk.caps.bias_unit16 = g_zc.unit[1];
    const char *e = nc_devenv("XBASED_HLE_ZSTEPS");     /* debug: that many (0: as on a GPU that repeats them) */
    if (e) {
        g_hvk.caps.zsteps = (uint32_t)atoi(e);
        g_hvk.caps.w_repeats = !g_hvk.caps.zsteps;
    }
}
