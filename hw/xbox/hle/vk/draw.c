/*
 * xbased HLE GPU — back-end draws: bindless descriptors,
 * texture images uploaded from the arena, samplers from texture-stage
 * state, fixed-function pipelines (shader/ff_gen.c), vertex programs
 * (shader/vsh.c; constants in the arena, set 1 dynamic uniform buffer) and
 * draw recording. Render thread only.
 */
#include "hw/xbox/hle/base.h"
#include <math.h>
#include "native/core/core.h"
#include "native/core/devenv.h"
#include "native/core/props.h"

#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/prop.h"
#include "hw/xbox/hle/hitch.h"
#include "hw/xbox/hle/tex/xdk.h"
#include "hw/xbox/hle/pb/kvfmt.h"
#include "hw/xbox/hle/pb/pbdraw.h"
#include "hw/xbox/hle/tex/xdk_res.h"
#include "hw/xbox/hle/mem/guestmem.h"
#include "hw/xbox/hle/shader/ff.h"
#include "hw/xbox/hle/shader/ffhw.h"
#include "hw/xbox/hle/shader/glsl_compile.h"
#include "hw/xbox/hle/shader/psh.h"
#include "hw/xbox/hle/shader/uber.h"
#include "hw/xbox/hle/shader/vattr.h"
#include "hw/xbox/hle/shader/vsh.h"
#include "hw/xbox/hle/vk/back_int.h"
#include "hw/xbox/hle/vk/batch.h"
#include "hw/xbox/hle/vk/quirks.h"
#include "hw/xbox/hle/vk/retire.h"
#include "hw/xbox/hle/vk/guest_ram.h"
#include "hw/xbox/hle/vk/idhint.h"
#include "hw/xbox/hle/vk/gpl.h"
#include "hw/xbox/hle/vk/drvcrash.h"
#include "hw/xbox/hle/vk/devcap.h"
#ifdef XBASED_DEVCTL
static _Thread_local const char *t_devtexts;    /* pipeline_build: the texts there, nothing built */
static uint64_t g_dc_build_ns;          /* the render thread's pipeline builds since the last swap */
#endif
#include "hw/xbox/hle/vk/pcache.h"
#include "hw/xbox/hle/vk/swapchain.h"
#include "hw/xbox/hle/vk/pipeasync.h"
#include "hw/xbox/hle/vk/zcheck.h"
#include "native/core/debugopts.h"

#define T (g_hvk.t)
#define HLE_MAX_TEX      4096   /* the decoder's TEX_MAX (pb/pbdraw.c) and the ones made here */
#define HLE_MAX_PIPES    8192   /* kept for the session: Halo 2 makes ~600 in one level; the
                                   prebuild fills at most half (hle_draw_prebuild) */
#define HLE_CONST_BYTES  ((HLE_VSH_CONSTANTS + HLE_VSH_CUR_REGS) * 16)  /* c[], vcur[] */

/* 5659 render-state indices (D3DRENDERSTATETYPE) */
enum {
    RS_ZFUNC = 57, RS_ALPHAFUNC = 58, RS_ALPHABLENDENABLE = 59, RS_ALPHATESTENABLE = 60,
    RS_ALPHAREF = 61, RS_SRCBLEND = 62, RS_DESTBLEND = 63, RS_ZWRITEENABLE = 64,
    RS_DITHERENABLE = 65, RS_SHADEMODE = 66, RS_COLORWRITEENABLE = 67, RS_STENCILZFAIL = 68,
    RS_STENCILPASS = 69, RS_STENCILFUNC = 70, RS_STENCILREF = 71, RS_STENCILMASK = 72,
    RS_STENCILWRITEMASK = 73, RS_BLENDOP = 74, RS_BLENDCOLOR = 75,
    RS_FOGENABLE = 92, RS_FOGTABLEMODE = 93, RS_FOGSTART = 94, RS_FOGEND = 95,
    RS_FOGDENSITY = 96, RS_SPECULARENABLE = 103, RS_POINTSPRITEENABLE = 118,
    RS_TWOSIDEDLIGHTING = 141, RS_FOGCOLOR = 138, RS_ZENABLE = 143, RS_STENCILENABLE = 144,
    RS_STENCILFAIL = 145, RS_FRONTFACE = 146, RS_CULLMODE = 147,
    RS_SHADOWFUNC = 156,
    /* polygon offset (ZBias writes these: slope -0.25 * bias, offset -bias) */
    RS_ZSLOPESCALE = 77, RS_ZOFFSET = 78, RS_POINTOFFSETENABLE = 79,
    RS_WIREFRAMEOFFSETENABLE = 80, RS_SOLIDOFFSETENABLE = 81,
    /* the NV2A's SET_FRONT / BACK_POLYGON_MODE (GL_POINT 0x1B00, GL_LINE,
     * GL_FILL; 0 never set: fill) and SET_LINE_WIDTH (1/8 pixel, 6.3 bits),
     * as pb/kelvin.c pushes them */
    RS_NV_FRONTMODE = 160, RS_NV_BACKMODE = 161, RS_NV_LINEWIDTH = 162,
};
/* texture-stage state indices */
enum {
    TSS_ADDRESSU = 0, TSS_ADDRESSV, TSS_ADDRESSW, TSS_MAGFILTER, TSS_MINFILTER,
    TSS_MIPFILTER, TSS_MIPMAPLODBIAS, TSS_MAXMIPLEVEL, TSS_MAXANISOTROPY,
    TSS_COLORKEYOP, TSS_COLORSIGN, TSS_ALPHAKILL,
    TSS_BUMPENVMAT00 = 22,      /* 00, 01, 10, 11: SetTextureState_BumpEnv pushes types
                                   22..25 to BUMP_ENV_MAT 0..3 (Otogi 0xf5c50) */
    TSS_BUMPENVLSCALE = 26, TSS_BUMPENVLOFFSET,
    TSS_BORDERCOLOR = 29, TSS_COLORKEYCOLOR = 30,
    TSS_NV_CYLWRAP = 31,        /* bit 0 u, 1 v, 2 p, 3 q: cylinder wrap (pb/kelvin.c) */
};

/* Two floats (bits) as IEEE halves, a in the low 16 bits (GLSL
 * unpackHalf2x16): rounded to nearest, out of range to infinity. */
static uint32_t half1(uint32_t f)
{
    uint32_t s = (f >> 16) & 0x8000, e = (f >> 23) & 0xFF, m = f & 0x7FFFFF;
    int32_t he = (int32_t)e - 127 + 15;
    if (e == 0xFF) {
        return s | 0x7C00 | (m ? 0x200 : 0);
    }
    if (he >= 31) {
        return s | 0x7C00;
    }
    if (he <= 0) {                              /* a half denormal, or 0 */
        if (he < -10) {
            return s;
        }
        uint32_t shift = 14 - he;
        m |= 0x800000;
        return s | ((m >> shift) + ((m >> (shift - 1)) & 1));
    }
    return (s | ((uint32_t)he << 10) | (m >> 13)) + ((m >> 12) & 1);
}

static uint32_t half2(uint32_t a, uint32_t b)
{
    return half1(a) | half1(b) << 16;
}

typedef struct HleVkTex {
    uint32_t id;                /* front-end object id; 0 = free */
    uint32_t xfmt, w, h, d, levels, faces;
    bool vol;                   /* a volume: view is 3D (binding 3) */
    VkFormat fmt;
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkImageView cube_view;      /* cubes: the six faces as a cube (binding 2) */
    uint32_t slot;              /* sampled_images[] index */
    bool linear;                /* Xbox linear format: texel coordinates */
} HleVkTex;

/* A pipeline table entry's state: made (VK_NULL_HANDLE: it failed, not tried
 * again), being built by the workers (its draws skipped), or made by the
 * prebuild and not used yet this session (its first use is recorded); a
 * key the look-ahead's threads build while the interpreters draw it
 * (HlePipe.upipe), or one the interpreters always draw (XBASED_HLE_UBER=2). */
enum { PIPE_READY, PIPE_PENDING, PIPE_PREBUILT, PIPE_AHEAD, PIPE_UBER };

typedef struct HlePipe {
    uint64_t hash;
    VkPipeline pipe;
    uint8_t state;
    uint16_t uslot;             /* the interpreters' config for the key (its slot + 1), 0 none */
    uint8_t unot;               /* the key is not theirs (uber_join: not looked at again) */
    VkPipeline upipe[2];        /* and their pipelines for it (g_ub's: not the entry's; uber_pipes) */
} HlePipe;

/* A vertex program (HLE_OP_VSH): back, it writes oB0 / oB1 (hle_vsh_writes_back) */
typedef struct DrawProg {
    uint64_t hash;
    uint32_t nslots;
    uint32_t *tok;
    bool back;
} DrawProg;

/* The state commands a draw may record, counted for the per-second log: what
 * the GPU does between draws. */
/* why a draw is dropped (drop) */
enum { DROP_STATE, DROP_TARGET, DROP_SKIP, DROP_PIPE, DROP_PENDING, DROP_N };
enum { EM_PIPE, EM_SET1, EM_PC, EM_VI, EM_VB, EM_VP, EM_SC, EM_DYN, EM_FB, EM_N };
static const char *const k_em_names[EM_N] = { "pipe", "set1", "pc", "vi", "vb", "vp", "sc", "dyn", "fb" };

/* Without descriptor indexing (caps.bindless off): a slot as the bindless set
 * would hold it (write_slot_layout3): its 2D, cube and 3D views (the white
 * textures where it has none) and their layouts */
typedef struct FixedImg {
    VkImageView v[3];
    uint32_t layout[3];
} FixedImg;

/* A draw's own set (fixed_bind): its stages' slots, each by the id its last
 * write gave it (a view handle can come back for another image once the
 * first is destroyed, an id never does), and their samplers (never
 * destroyed). Words alone: hashed and compared as such. */
typedef struct FixedKey {
    uint64_t id[HLE_FF_STAGES];
    VkSampler smp[HLE_FF_STAGES];
} FixedKey;
_Static_assert(sizeof(FixedKey) % 8 == 0, "fx_hash takes words");

#ifdef XBASED_DOZEN
/* the Xbox's D3D12 driver finds a descriptor's heap by the 64 KB block it
 * sits in: a pool past 4095 descriptors of one kind (16 bytes each) gets
 * the wrong heap, SVC Chaos crashed on its 819th set's samplers */
#define FX_POOLS 64                     /* a generation's pools of draw sets */
#define FX_SETS  256                    /* sets a pool: 3072 images, 1280 samplers */
#else
#define FX_POOLS 16                     /* a generation's pools of draw sets */
#define FX_SETS  1024                   /* sets a pool */
#endif

static struct {
    bool ready;
    VkDescriptorSetLayout dsl;          /* caps.bindless off: the draws' own sets' */
    VkDescriptorPool pool;
    VkDescriptorSet set;
    /* caps.bindless off: the slots (write_slot_layout3), and the draws' sets */
    FixedImg *mirror;
    uint64_t *mirror_id, next_id;       /* each slot's last write's id (FixedKey) */
    /* the draws' sets, kept from one command buffer to the next: a
     * generation of pools until they are full, then a free one; the full one
     * is reset once every command buffer that may bind its sets has
     * completed (hle_draw_slot). As many as command buffers in flight: a
     * generation filled in each still finds a free one. */
    struct {
        VkDescriptorPool pool[FX_POOLS];
        unsigned npool, cur;
        GHashTable *sets;               /* FixedKey -> VkDescriptorSet */
        unsigned retire;                /* recordings to start till its reset (0: none) */
    } fx[HLE_FRAMES];
    unsigned fxgen;                     /* the one sets are made in */
    VkPipelineLayout layout;
    uint32_t next_slot;
    HleVkTex tex[HLE_MAX_TEX];
    HleVkTex white, white_cube, white_3d;
    /* the samplers made (sampler_index): used, hle_back_submits() + 1 as
     * last handed out; s VK_NULL_HANDLE once retired (its index back in
     * smp_free when the GPU is past it) */
    struct {
        uint64_t key, key2;
        VkSampler s;
        uint64_t used;
        int32_t lodb;                   /* caps.lod_bias off: its LOD bias, the shader's (1/16) */
    } smp[HLE_MAX_SAMPLERS];
    uint32_t nsmp;
    uint32_t smp_free[HLE_MAX_SAMPLERS], nsmp_free;
    struct { uint32_t id, ord; VkImageView view, cube; uint64_t gen; uint32_t slot; } sslot[256];
    uint32_t nsslot;
    HlePipe pipes[HLE_MAX_PIPES];
    uint32_t npipes;
    HleCmdState st;
    bool st_valid;
    /* vertex programs: set 1 = the constant file (dynamic uniform buffer) */
    VkDescriptorSetLayout cdsl;
    VkDescriptorSetLayout fbdsl;        /* set 2: the input attachment (push descriptor) */
    VkDescriptorPool cpool;
    VkDescriptorSet cset;
    /* Push constants smaller than the block (caps.push off): set 3,
     * the blocks in a host-visible ring of storage buffer windows, a part per
     * command buffer in flight (hle_draw_slot); set 2 empty without fbfetch */
    VkDescriptorSetLayout pdsl, edsl;
    VkDescriptorPool ppool;
    VkDescriptorSet pset;
    VkBuffer pbuf;
    VkDeviceMemory pmem;
    uint8_t *pmap;
    uint32_t pbase, ppos;               /* the current part's start, its next free byte */
    /* fbfetch without push descriptors (caps.push_desc off, or Mali's driver:
     * HLE_QUIRK_NO_PUSH_DESC): set 2 from a pool per command buffer in flight */
    bool fb_pooled;
    VkDescriptorPool fbpool[HLE_FRAMES];
    unsigned fbslot;
    struct { VkImageView rt, z; VkImageLayout rl, zl; VkDescriptorSet set; } fblast;
    /* the vertex programs, every one kept: the decoder sends each once (vsh_put), so one
     * let go is never drawn again. 1024 at most dropped Unreal Championship's draws a few
     * minutes into a match (#766). prog_ix: their indices + 1 by hash (open addressing,
     * 0 free, at most half full), prog_ixn slots, a power of 2 */
    DrawProg *prog;
    uint32_t nprog, prog_cap;
    uint32_t *prog_ix, prog_ixn;
    int8_t vfmt[256];                   /* vertex-buffer support: 0 unknown, 1 yes, -1 no */
    uint64_t draws, pipe_fail;
    uint64_t verts;                     /* vertices (indices) drawn */
    uint64_t idx_same, idx_contig;      /* indexed merge potential (hle_draw_ff_diag) */
    uint64_t emits[EM_N];               /* state commands recorded, by EM_* kind */
    uint64_t mergeable;                 /* draws that could have joined the previous one */
    uint64_t nomerge[5];                /* why not: strip/fan, indexed, state, other work, vertex gap */
    uint64_t drops[DROP_N];             /* draws dropped, by DROP_* reason */
    /* asynchronous builds (pipeasync.h): queued to the workers, built by them,
     * built in place (every build with async off; else for a target not
     * redrawn), made from the caches at once; prebuilt pipelines made and
     * first used */
    uint64_t async_queued, async_built, inplace, cache_hits, prebuilt, prebuilt_used;
    uint64_t async_waited, wait_us;     /* queued ones drawn after a wait (pipe_wait), its time */
    uint64_t ub_keys, ub_draws;         /* keys the interpreters drew, their draws */
    uint64_t dither_draws;              /* draws dithered into a 16-bit target (dither_mode) */
    uint64_t fogged;                    /* draws with fog */
} g_dr;

/* XBASED_HLE_PSLOG=1: log combiner programs and sampled pixel-shader draws. */
static bool pslog_on(void)
{
    HLE_RUN_STATIC(int, on, -1)
    if (on < 0) {
        on = nc_devenv("XBASED_HLE_PSLOG") != NULL;
    }
    return on;
}

/* ---- formats ------------------------------------------------------------------- */

typedef struct TexFmt {
    VkFormat fmt;
    VkComponentMapping sw;
} TexFmt;

#define SW(r, g, b, a) { VK_COMPONENT_SWIZZLE_##r, VK_COMPONENT_SWIZZLE_##g, \
                         VK_COMPONENT_SWIZZLE_##b, VK_COMPONENT_SWIZZLE_##a }

static bool tex_format(uint32_t x, TexFmt *o)
{
    static const VkComponentMapping id = SW(IDENTITY, IDENTITY, IDENTITY, IDENTITY);
    o->sw = id;
    switch (x) {
    case HLE_XFMT_A8R8G8B8: case HLE_XFMT_LIN_A8R8G8B8:
        o->fmt = VK_FORMAT_B8G8R8A8_UNORM; return true;
    case HLE_XFMT_X8R8G8B8: case HLE_XFMT_LIN_X8R8G8B8:
        o->fmt = VK_FORMAT_B8G8R8A8_UNORM; o->sw.a = VK_COMPONENT_SWIZZLE_ONE; return true;
    /* the other 8888 orders (names MSB first): A8B8G8R8 is bytes R G B A,
     * B8G8R8A8 bytes A R G B, R8G8B8A8 bytes A B G R (Conker's frontend) */
    case HLE_XFMT_A8B8G8R8: case HLE_XFMT_LIN_A8B8G8R8:
        o->fmt = VK_FORMAT_R8G8B8A8_UNORM; return true;
    case HLE_XFMT_B8G8R8A8: case HLE_XFMT_LIN_B8G8R8A8: {
        VkComponentMapping m = SW(G, B, A, R);
        o->fmt = VK_FORMAT_R8G8B8A8_UNORM; o->sw = m; return true;
    }
    case HLE_XFMT_R8G8B8A8: case HLE_XFMT_LIN_R8G8B8A8: {
        VkComponentMapping m = SW(A, B, G, R);
        o->fmt = VK_FORMAT_R8G8B8A8_UNORM; o->sw = m; return true;
    }
    case HLE_XFMT_R5G6B5: case HLE_XFMT_LIN_R5G6B5:
        o->fmt = VK_FORMAT_R5G6B5_UNORM_PACK16; return true;
    case HLE_XFMT_A1R5G5B5: case HLE_XFMT_LIN_A1R5G5B5:
        o->fmt = VK_FORMAT_A1R5G5B5_UNORM_PACK16; return true;
    case HLE_XFMT_X1R5G5B5: case HLE_XFMT_LIN_X1R5G5B5:
        o->fmt = VK_FORMAT_A1R5G5B5_UNORM_PACK16; o->sw.a = VK_COMPONENT_SWIZZLE_ONE;
        return true;
    case HLE_XFMT_A4R4G4B4: case HLE_XFMT_LIN_A4R4G4B4:
        /* else the front end sends them as A8R8G8B8 (pb/pbres.c) */
        o->fmt = VK_FORMAT_A4R4G4B4_UNORM_PACK16_EXT; return g_hvk.caps.x4444;
    case HLE_XFMT_L8: case HLE_XFMT_LIN_L8: {
        VkComponentMapping m = SW(R, R, R, ONE);
        o->fmt = VK_FORMAT_R8_UNORM; o->sw = m; return true;
    }
    case HLE_XFMT_AL8: case HLE_XFMT_LIN_AL8: {
        VkComponentMapping m = SW(R, R, R, R);
        o->fmt = VK_FORMAT_R8_UNORM; o->sw = m; return true;
    }
    case HLE_XFMT_A8: case HLE_XFMT_LIN_A8: {
        VkComponentMapping m = SW(ONE, ONE, ONE, R);   /* xemu: A8 -> (1, 1, 1, a) */
        o->fmt = VK_FORMAT_R8_UNORM; o->sw = m; return true;
    }
    case HLE_XFMT_A8L8: case HLE_XFMT_LIN_A8L8: {
        VkComponentMapping m = SW(R, R, R, G);
        o->fmt = VK_FORMAT_R8G8_UNORM; o->sw = m; return true;
    }
    /* Two 8-bit channels: G8B8 is D3D's V8U8 (bump maps: the low byte B = du,
     * the high byte G = dv), R8B8 the low byte B and the high byte R. The
     * other channel of each repeats as in xemu's map. */
    case HLE_XFMT_G8B8: case HLE_XFMT_LIN_G8B8: {
        VkComponentMapping m = SW(R, G, R, G);
        o->fmt = VK_FORMAT_R8G8_UNORM; o->sw = m; return true;
    }
    case HLE_XFMT_R8B8: case HLE_XFMT_LIN_R8B8: {
        VkComponentMapping m = SW(G, R, R, G);
        o->fmt = VK_FORMAT_R8G8_UNORM; o->sw = m; return true;
    }
    /* Y16 (D3D's L16): the NV2A gives its two bytes as green (the high one)
     * and blue, red and alpha 1 (xemu's test on a console) */
    case HLE_XFMT_L16: case HLE_XFMT_LIN_L16: {
        VkComponentMapping m = SW(ONE, G, R, ONE);
        o->fmt = VK_FORMAT_R8G8_UNORM; o->sw = m; return true;
    }
    case HLE_XFMT_DXT1: o->fmt = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; return true;
    case HLE_XFMT_DXT3: o->fmt = VK_FORMAT_BC2_UNORM_BLOCK; return true;
    case HLE_XFMT_DXT5: o->fmt = VK_FORMAT_BC3_UNORM_BLOCK; return true;
    default:
        return false;
    }
}

/* ---- descriptors ----------------------------------------------------------------- */

/* Slot of binding 0 (2D views), binding 2 (cube views) and binding 3 (3D
 * views): a texture shows the white texture of the other kinds there, so
 * every slot a shader can index is written. */
static void write_slot_layout3(uint32_t slot, VkImageView view, VkImageView cube,
                               VkImageView vol, VkImageLayout layout)
{
    const VkImageLayout ro = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkDescriptorImageInfo ii[3] = {
        { .imageView = view ? view : g_dr.white.view, .imageLayout = view ? layout : ro },
        { .imageView = cube ? cube : g_dr.white_cube.cube_view,
          .imageLayout = cube ? layout : ro },
        { .imageView = vol ? vol : g_dr.white_3d.view, .imageLayout = vol ? layout : ro },
    };
    if (!g_hvk.caps.bindless) {         /* the draws' sets take them from here (fixed_bind) */
        for (unsigned i = 0; i < 3 && slot < HLE_MAX_IMAGES; i++) {
            g_dr.mirror[slot].v[i] = ii[i].imageView;
            g_dr.mirror[slot].layout[i] = ii[i].imageLayout;
        }
        if (slot < HLE_MAX_IMAGES) {
            g_dr.mirror_id[slot] = ++g_dr.next_id;  /* the sets made from its last views: not again */
        }
        return;
    }
    static const uint32_t k_binding[3] = { 0, 2, 3 };
    VkWriteDescriptorSet w[3];
    for (unsigned i = 0; i < 3; i++) {
        w[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_dr.set,
            .dstBinding = k_binding[i], .dstArrayElement = slot, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii[i] };
    }
    T.vkUpdateDescriptorSets(g_hvk.dev, 3, w, 0, NULL);
}

static void write_slot_layout(uint32_t slot, VkImageView view, VkImageView cube,
                              VkImageLayout layout)
{
    write_slot_layout3(slot, view, cube, VK_NULL_HANDLE, layout);
}

static void write_slot(uint32_t slot, VkImageView view, VkImageView cube)
{
    write_slot_layout(slot, view, cube, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

static void write_tex_slot(const HleVkTex *t)
{
    if (t->vol) {
        write_slot_layout3(t->slot, VK_NULL_HANDLE, VK_NULL_HANDLE, t->view,
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } else {
        write_slot(t->slot, t->view, t->cube_view);
    }
}

static void write_image(uint32_t slot, VkImageView view)
{
    write_slot(slot, view, VK_NULL_HANDLE);
}

static bool make_image(HleVkTex *t, const TexFmt *tf, VkImageUsageFlags usage)
{
    bool cube = t->faces == 6;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = t->vol ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
        .flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
        .format = tf->fmt, .extent = { t->w, t->h, t->vol ? MAX(t->d, 1u) : 1 },
        .mipLevels = t->levels,
        .arrayLayers = t->faces, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (!hle_vk_check(T.vkCreateImage(g_hvk.dev, &ici, NULL, &t->img), "vkCreateImage (texture)")) {
        t->img = VK_NULL_HANDLE;
        return false;
    }
    if (!hle_vk_image_memory(t->img, &t->mem, "memory (texture)")) {
        T.vkDestroyImage(g_hvk.dev, t->img, NULL);
        t->img = VK_NULL_HANDLE;
        return false;
    }
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = t->img,
        .viewType = t->vol ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D,
        .format = tf->fmt, .components = tf->sw,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, t->levels, 0, 1 } };
    t->view = VK_NULL_HANDLE;
    t->cube_view = VK_NULL_HANDLE;
    const bool view = hle_vk_check(T.vkCreateImageView(g_hvk.dev, &vci, NULL, &t->view), "vkCreateImageView (texture)");
    bool ok = view;
    if (ok && cube) {
        vci.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
        vci.subresourceRange.layerCount = 6;
        ok = hle_vk_check(T.vkCreateImageView(g_hvk.dev, &vci, NULL, &t->cube_view), "vkCreateImageView (cube)");
    }
    if (!ok) {
        /* no image rather than one without views (a null view bound) */
        if (view) {
            T.vkDestroyImageView(g_hvk.dev, t->view, NULL);
        }
        t->view = VK_NULL_HANDLE;
        T.vkDestroyImage(g_hvk.dev, t->img, NULL);
        T.vkFreeMemory(g_hvk.dev, t->mem, NULL);
        t->img = VK_NULL_HANDLE;
        t->mem = VK_NULL_HANDLE;
        t->cube_view = VK_NULL_HANDLE;
    }
    return ok;
}

static void pipe_async_init(void);
static void uber_init(const VkDescriptorSetLayout *sets, uint32_t nsets, const VkPushConstantRange *pr,
                      uint32_t npr);

#define PUSH_PART_BYTES (4u << 20)      /* a command buffer's push blocks: 16384 */
#define FB_SETS         1024            /* a command buffer's pooled fbfetch sets */

/* caps.push off: the push blocks' set (3) and ring (push_block) */
static bool push_ring_init(void)
{
    VkDescriptorSetLayoutBinding b = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1,
                                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                       NULL };
    VkDescriptorSetLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &b };
    VkDescriptorSetLayoutCreateInfo eci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1 };
    VkDescriptorPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
        .poolSizeCount = 1, .pPoolSizes = &ps };
    if (T.vkCreateDescriptorSetLayout(g_hvk.dev, &lci, NULL, &g_dr.pdsl) != VK_SUCCESS ||
        T.vkCreateDescriptorSetLayout(g_hvk.dev, &eci, NULL, &g_dr.edsl) != VK_SUCCESS ||
        T.vkCreateDescriptorPool(g_hvk.dev, &pci, NULL, &g_dr.ppool) != VK_SUCCESS) {
        return false;
    }
    VkDescriptorSetAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = g_dr.ppool, .descriptorSetCount = 1, .pSetLayouts = &g_dr.pdsl };
    const VkDeviceSize size = (VkDeviceSize)HLE_FRAMES * PUSH_PART_BYTES;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    if (T.vkAllocateDescriptorSets(g_hvk.dev, &ai, &g_dr.pset) != VK_SUCCESS ||
        T.vkCreateBuffer(g_hvk.dev, &bci, NULL, &g_dr.pbuf) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements req;
    T.vkGetBufferMemoryRequirements(g_hvk.dev, g_dr.pbuf, &req);
    VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int mt = hle_vk_memtype(req.memoryTypeBits, hv | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (mt < 0) {
        mt = hle_vk_memtype(req.memoryTypeBits, hv, 0);
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size, .memoryTypeIndex = (uint32_t)mt };
    if (mt < 0 || T.vkAllocateMemory(g_hvk.dev, &mai, NULL, &g_dr.pmem) != VK_SUCCESS) {
        return false;
    }
    T.vkBindBufferMemory(g_hvk.dev, g_dr.pbuf, g_dr.pmem, 0);
    T.vkMapMemory(g_hvk.dev, g_dr.pmem, 0, size, 0, (void **)&g_dr.pmap);
    VkDescriptorBufferInfo bi = { g_dr.pbuf, 0, HLE_PUSH_BYTES };
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_dr.pset, .dstBinding = 0,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
        .pBufferInfo = &bi };
    T.vkUpdateDescriptorSets(g_hvk.dev, 1, &w, 0, NULL);
    hle_log("xbased-hle-back", "push constants %u bytes < %u: the draws' block in a storage "
            "buffer (%u KiB a command buffer)", g_hvk.props.limits.maxPushConstantsSize,
            HLE_PUSH_BYTES, PUSH_PART_BYTES >> 10);
    return g_dr.pmap != NULL;
}

/* A draw's push block in the ring, bound as set 3 (caps.push off). */
static void push_block(VkCommandBuffer cb, const HleFfPush *pc)
{
    if (g_dr.ppos + HLE_PUSH_BYTES > PUSH_PART_BYTES) {
        HLE_RUN_STATIC(bool, s_said, 0)
        if (!s_said) {
            s_said = true;
            hle_log("xbased-hle-back", "push blocks: a command buffer's %u KiB are used up: "
                    "its later draws keep the last block (logged once)", PUSH_PART_BYTES >> 10);
        }
        return;
    }
    uint32_t off = g_dr.pbase + g_dr.ppos;
    memcpy(g_dr.pmap + off, pc, sizeof(*pc));
    g_dr.ppos += HLE_PUSH_BYTES;
    T.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_dr.layout, 3, 1, &g_dr.pset,
                              1, &off);
}

static guint fx_hash(gconstpointer k)
{
    const uint64_t *w = k;
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (size_t i = 0; i < sizeof(FixedKey) / 8; i++) {
        h = (h ^ w[i]) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 29;
    }
    return (guint)(h ^ (h >> 32));
}

static gboolean fx_equal(gconstpointer a, gconstpointer b)
{
    const uint64_t *x = a, *y = b;
    uint64_t d = 0;
    for (size_t i = 0; i < sizeof(FixedKey) / 8; i++) {
        d |= x[i] ^ y[i];
    }
    return d == 0;
}

/* caps.bindless off: set 0 is a draw's own (fixed_bind): its stages' images
 * at bindings 0, 2 and 3 (2D, cube, 3D, as the bindless set's), binding 1 the
 * first sampler and the stages' */
static bool fixed_init(void)
{
    VkDescriptorSetLayoutBinding b[4] = {
        { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, HLE_FF_STAGES, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_SAMPLER, 1 + HLE_FF_STAGES, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, HLE_FF_STAGES, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, HLE_FF_STAGES, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
    };
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 4, .pBindings = b };
    if (T.vkCreateDescriptorSetLayout(g_hvk.dev, &dci, NULL, &g_dr.dsl) != VK_SUCCESS) {
        return false;
    }
    g_dr.mirror = g_new0(FixedImg, HLE_MAX_IMAGES);
    g_dr.mirror_id = g_new0(uint64_t, HLE_MAX_IMAGES);
    for (unsigned i = 0; i < ARRAY_SIZE(g_dr.fx); i++) {
        g_dr.fx[i].sets = g_hash_table_new_full(fx_hash, fx_equal, g_free, NULL);
    }
    hle_log("xbased-hle-back", "no descriptor indexing: each draw's textures in a set of its "
            "own, kept for later draws (%u a pool, up to %u pools a generation)", FX_SETS, FX_POOLS);
    return true;
}

/* A full generation of draw sets left (none made in it from now on), a free
 * one taken: false while all the others wait for their reset */
static bool fx_next_gen(void)
{
    for (unsigned i = 1; i < ARRAY_SIZE(g_dr.fx); i++) {
        const unsigned n = (g_dr.fxgen + i) % ARRAY_SIZE(g_dr.fx);
        if (!g_dr.fx[n].retire) {
            g_dr.fx[g_dr.fxgen].retire = HLE_FRAMES;
            g_dr.fxgen = n;
            return true;
        }
    }
    HLE_RUN_STATIC(bool, s_said, 0)
    if (!s_said) {
        s_said = true;
        hle_log("xbased-hle-back", "draw sets: %u made within %u command buffers: later draws "
                "keep the last textures till the older ones complete (logged once)",
                (unsigned)ARRAY_SIZE(g_dr.fx) * FX_POOLS * FX_SETS, HLE_FRAMES);
    }
    return false;
}

/* k's set (img: its slots' views), made the first time */
static VkDescriptorSet fixed_set(const FixedKey *k, const FixedImg *const *img)
{
    __typeof__(g_dr.fx[0]) *f = &g_dr.fx[g_dr.fxgen];
    VkDescriptorSet set = (VkDescriptorSet)g_hash_table_lookup(f->sets, k);
    if (set) {
        return set;
    }
    for (;;) {
        if (f->cur == f->npool) {
            VkDescriptorPoolSize ps[2] = {
                { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3 * HLE_FF_STAGES * FX_SETS },
                { VK_DESCRIPTOR_TYPE_SAMPLER, (1 + HLE_FF_STAGES) * FX_SETS },
            };
            VkDescriptorPoolCreateInfo pci = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = FX_SETS,
                .poolSizeCount = 2, .pPoolSizes = ps };
            if (f->npool == FX_POOLS ||
                T.vkCreateDescriptorPool(g_hvk.dev, &pci, NULL, &f->pool[f->npool]) != VK_SUCCESS) {
                if (!f->npool || !fx_next_gen()) {
                    return VK_NULL_HANDLE;
                }
                f = &g_dr.fx[g_dr.fxgen];
                continue;
            }
            f->npool++;
        }
        VkDescriptorSetAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = f->pool[f->cur], .descriptorSetCount = 1, .pSetLayouts = &g_dr.dsl };
        VkResult r = T.vkAllocateDescriptorSets(g_hvk.dev, &ai, &set);
        if (r == VK_SUCCESS) {
            break;
        }
        if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) {
            hle_vk_check(r, "vkAllocateDescriptorSets (draw set)");
            return VK_NULL_HANDLE;
        }
        f->cur++;                       /* this pool is full: the next */
    }
    VkDescriptorImageInfo ii[3][HLE_FF_STAGES], si[1 + HLE_FF_STAGES];
    for (unsigned s = 0; s < HLE_FF_STAGES; s++) {
        for (unsigned v = 0; v < 3; v++) {
            ii[v][s] = (VkDescriptorImageInfo){ .imageView = img[s]->v[v],
                                                .imageLayout = (VkImageLayout)img[s]->layout[v] };
        }
        si[1 + s] = (VkDescriptorImageInfo){ .sampler = k->smp[s] };
    }
    si[0] = (VkDescriptorImageInfo){ .sampler = g_dr.smp[0].s };
    static const uint32_t k_binding[3] = { 0, 2, 3 };
    VkWriteDescriptorSet w[4];
    for (unsigned v = 0; v < 3; v++) {
        w[v] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
            .dstBinding = k_binding[v], .descriptorCount = HLE_FF_STAGES,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii[v] };
    }
    w[3] = (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1,
        .descriptorCount = 1 + HLE_FF_STAGES, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
        .pImageInfo = si };
    T.vkUpdateDescriptorSets(g_hvk.dev, 4, w, 0, NULL);
    g_hash_table_insert(f->sets, g_memdup2(k, sizeof(*k)), set);
    return set;
}

void hle_draw_slot(unsigned slot)
{
    g_dr.pbase = (slot % HLE_FRAMES) * PUSH_PART_BYTES;
    g_dr.ppos = 0;
    g_dr.fbslot = slot % HLE_FRAMES;
    memset(&g_dr.fblast, 0, sizeof(g_dr.fblast));
    if (g_dr.fb_pooled && g_dr.fbpool[g_dr.fbslot]) {
        T.vkResetDescriptorPool(g_hvk.dev, g_dr.fbpool[g_dr.fbslot], 0);
    }
    /* a generation left HLE_FRAMES recordings ago: those have completed (each
     * slot's previous one has when it starts again), its sets are bound in
     * none still running */
    for (unsigned i = 0; !g_hvk.caps.bindless && i < ARRAY_SIZE(g_dr.fx); i++) {
        __typeof__(g_dr.fx[0]) *f = &g_dr.fx[i];
        if (f->retire && --f->retire == 0) {
            g_hash_table_remove_all(f->sets);
            for (unsigned p = 0; p < f->npool; p++) {
                T.vkResetDescriptorPool(g_hvk.dev, f->pool[p], 0);
            }
            f->cur = 0;
        }
    }
}

int hle_draw_init(void)
{
    VkDescriptorSetLayoutBinding b[4] = {
        { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, HLE_MAX_IMAGES, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_SAMPLER, HLE_MAX_SAMPLERS, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, HLE_MAX_IMAGES, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, HLE_MAX_IMAGES, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
    };
    VkDescriptorBindingFlags bf[4] = {
        VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT,
        VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT,
        VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT,
        VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT,
    };
    VkDescriptorSetLayoutBindingFlagsCreateInfo bfi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 4, .pBindingFlags = bf };
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pNext = &bfi,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = 4, .pBindings = b };
    VkDescriptorPoolSize ps[2] = {
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3 * HLE_MAX_IMAGES },
        { VK_DESCRIPTOR_TYPE_SAMPLER, HLE_MAX_SAMPLERS },
    };
    VkDescriptorPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, .maxSets = 1,
        .poolSizeCount = 2, .pPoolSizes = ps };
    if (!g_hvk.caps.bindless) {         /* each draw's textures a set of its own */
        if (!fixed_init()) {
            return -1;
        }
    } else {
        if (T.vkCreateDescriptorSetLayout(g_hvk.dev, &dci, NULL, &g_dr.dsl) != VK_SUCCESS) {
            return -1;
        }
        if (T.vkCreateDescriptorPool(g_hvk.dev, &pci, NULL, &g_dr.pool) != VK_SUCCESS) {
            return -1;
        }
        VkDescriptorSetAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = g_dr.pool, .descriptorSetCount = 1, .pSetLayouts = &g_dr.dsl };
        if (T.vkAllocateDescriptorSets(g_hvk.dev, &ai, &g_dr.set) != VK_SUCCESS) {
            return -1;
        }
    }
    /* set 1: vertex-program constants, a dynamic window on the arena */
    VkDescriptorSetLayoutBinding cb = { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1,
                                        VK_SHADER_STAGE_VERTEX_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo cci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &cb };
    VkDescriptorPoolSize cps = { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1 };
    VkDescriptorPoolCreateInfo cpi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
        .poolSizeCount = 1, .pPoolSizes = &cps };
    if (T.vkCreateDescriptorSetLayout(g_hvk.dev, &cci, NULL, &g_dr.cdsl) != VK_SUCCESS ||
        T.vkCreateDescriptorPool(g_hvk.dev, &cpi, NULL, &g_dr.cpool) != VK_SUCCESS) {
        return -1;
    }
    VkDescriptorSetAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = g_dr.cpool, .descriptorSetCount = 1, .pSetLayouts = &g_dr.cdsl };
    if (T.vkAllocateDescriptorSets(g_hvk.dev, &cai, &g_dr.cset) != VK_SUCCESS) {
        return -1;
    }
    VkDescriptorBufferInfo cbi = { g_harena.buf, 0, HLE_CONST_BYTES };
    VkWriteDescriptorSet cw = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_dr.cset, .dstBinding = 0,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
        .pBufferInfo = &cbi };
    T.vkUpdateDescriptorSets(g_hvk.dev, 1, &cw, 0, NULL);
    /* HLE_PUSH_GLSL's std430 offsets */
    HLE_BUILD_BUG_ON(offsetof(HleFfPush, bump3) != 72 || offsetof(HleFfPush, tex) != 80 ||
                      offsetof(HleFfPush, bumpl) != 100 || offsetof(HleFfPush, alpha_ref) != 112 ||
                      offsetof(HleFfPush, fog) != 128 || offsetof(HleFfPush, bump) != 240 ||
                      sizeof(HleFfPush) != 256);
    HLE_BUILD_BUG_ON(sizeof(HleFfPush) != HLE_PUSH_BYTES);
    g_hle_push_ssbo = !g_hvk.caps.push;     /* before any shader is made */
    g_hle_glsl_zw = hle_quirk(HLE_QUIRK_Z_EQ_W);
    g_hle_glsl_zclamp = !g_hvk.caps.depth_clamp;
    g_hle_glsl_zinv = g_hvk.caps.zinv;
    g_hle_glsl_fixed = !g_hvk.caps.bindless;
    g_hle_glsl_lodb = !g_hvk.caps.lod_bias;
    g_hle_glsl_fognan = hle_quirk(HLE_QUIRK_FOG_NAN);
    g_hle_glsl_mulz_min = hle_quirk(HLE_QUIRK_MULZ_MIN);
    if (g_hle_push_ssbo && !push_ring_init()) {
        hle_log("xbased-hle-back", "push blocks: no storage buffer ring");
        return -1;
    }
    VkPushConstantRange pr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof(HleFfPush) };
    /* set 2 (devices with fbfetch): the colour target and the depth buffer
     * as input attachments, pushed, or from a pool where push descriptors
     * can't be used (Arm's driver crashes in them: ARMSX2). Binding 1, the
     * depth buffer, is bound only for HLE_QUIRK_EQ_DEPTH_STEP's draws
     * (hle_draw_zeq). */
    g_dr.fb_pooled = !g_hvk.caps.push_desc || hle_quirk(HLE_QUIRK_NO_PUSH_DESC);
    if (g_hvk.caps.fbfetch) {
        VkDescriptorSetLayoutBinding fb[2] = {
            { 0, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
            { 1, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL } };
        VkDescriptorSetLayoutCreateInfo fci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .flags = g_dr.fb_pooled ? 0 : VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
            .bindingCount = 2, .pBindings = fb };
        if (T.vkCreateDescriptorSetLayout(g_hvk.dev, &fci, NULL, &g_dr.fbdsl) != VK_SUCCESS) {
            g_hvk.caps.fbfetch = false;
        }
        VkDescriptorPoolSize fps = { VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 2 * FB_SETS };
        VkDescriptorPoolCreateInfo fpi = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = FB_SETS,
            .poolSizeCount = 1, .pPoolSizes = &fps };
        for (unsigned i = 0; g_hvk.caps.fbfetch && g_dr.fb_pooled && i < HLE_FRAMES; i++) {
            if (T.vkCreateDescriptorPool(g_hvk.dev, &fpi, NULL, &g_dr.fbpool[i]) != VK_SUCCESS) {
                g_hvk.caps.fbfetch = false;
            }
        }
        if (g_hvk.caps.fbfetch && g_dr.fb_pooled) {
            hle_log("xbased-hle-back", "fbfetch: input attachments from pooled sets (%s)",
                    g_hvk.caps.push_desc ? "the driver's push descriptors are avoided" :
                    "no push descriptors");
        }
    }
    VkDescriptorSetLayout sets[4] = { g_dr.dsl, g_dr.cdsl,
                                      g_hvk.caps.fbfetch ? g_dr.fbdsl : g_dr.edsl, g_dr.pdsl };
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = g_hle_push_ssbo ? 4 : g_hvk.caps.fbfetch ? 3 : 2,
        .pSetLayouts = sets, .pushConstantRangeCount = g_hle_push_ssbo ? 0 : 1,
        .pPushConstantRanges = &pr };
    if (T.vkCreatePipelineLayout(g_hvk.dev, &lci, NULL, &g_dr.layout) != VK_SUCCESS) {
        return -1;
    }
    uber_init(sets, lci.setLayoutCount, &pr, lci.pushConstantRangeCount);
    /* slot 0: a 1x1 white texture; sampler 0: the default (point, wrap) */
    g_dr.white = (HleVkTex){ .w = 1, .h = 1, .levels = 1, .faces = 1 };
    TexFmt wf = { VK_FORMAT_B8G8R8A8_UNORM, SW(IDENTITY, IDENTITY, IDENTITY, IDENTITY) };
    if (!make_image(&g_dr.white, &wf, VK_IMAGE_USAGE_SAMPLED_BIT |
                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        return -1;
    }
    g_dr.white_cube = (HleVkTex){ .w = 1, .h = 1, .levels = 1, .faces = 6 };
    if (!make_image(&g_dr.white_cube, &wf, VK_IMAGE_USAGE_SAMPLED_BIT |
                                           VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        return -1;
    }
    g_dr.white_3d = (HleVkTex){ .w = 1, .h = 1, .d = 1, .levels = 1, .faces = 1, .vol = true };
    if (!make_image(&g_dr.white_3d, &wf, VK_IMAGE_USAGE_SAMPLED_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        return -1;
    }
    for (uint32_t i = 0; g_dr.mirror && i < HLE_MAX_IMAGES; i++) {
        /* every slot the white textures until written (all a set's must be) */
        g_dr.mirror[i] = (FixedImg){
            { g_dr.white.view, g_dr.white_cube.cube_view, g_dr.white_3d.view },
            { VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } };
    }
    {   /* DXT in 3D images (volumes are decoded on the CPU otherwise) */
        VkImageFormatProperties fp;
        VkResult r = vkGetPhysicalDeviceImageFormatProperties(
            g_hvk.phys, VK_FORMAT_BC3_UNORM_BLOCK, VK_IMAGE_TYPE_3D, VK_IMAGE_TILING_OPTIMAL,
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0, &fp);
        hle_log("xbased-hle-back", "BC3 3D images: %s (max %ux%ux%u)",
                r == VK_SUCCESS ? "supported" : "not supported", fp.maxExtent.width,
                fp.maxExtent.height, fp.maxExtent.depth);
    }
    g_dr.next_slot = 1;
    hle_glsl_init();
    pipe_async_init();                  /* before the caches: they read its nocache switch */
    hle_pcache_init();
    g_dr.ready = true;
    return 0;
}

/* The white texture's contents and layout, recorded once into the first
 * command buffer, before any pass (a clear and layout changes are not
 * allowed in one; at the first draw they were, the validation layer said). */
static void white_init(VkCommandBuffer cb)
{
    static bool done;                   /* (the white textures are the process's: kept on purpose) */
    if (done) {
        return;
    }
    done = true;
    VkClearColorValue c = { .float32 = { 1, 1, 1, 1 } };
    VkImage imgs[3] = { g_dr.white.img, g_dr.white_cube.img, g_dr.white_3d.img };
    for (unsigned i = 0; i < 3; i++) {
        VkImageMemoryBarrier2 b = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT,
            .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = imgs[i],
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, i == 1 ? 6 : 1 } };
        VkDependencyInfo di = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b };
        T.vkCmdPipelineBarrier2(cb, &di);
        T.vkCmdClearColorImage(cb, imgs[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1,
                               &b.subresourceRange);
        b.srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        b.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        T.vkCmdPipelineBarrier2(cb, &di);
    }
    write_image(0, g_dr.white.view);
}

/* ---- textures ------------------------------------------------------------------ */

/* Lookup by id (many per draw): a hint by id (vk/idhint.h), checked on use,
 * and misses remembered until a texture is created. */
static HleIdHint g_tex_hint = HLE_IDHINT_INIT;

/* The look-ahead's textures (hle_draw_ahead_tex): as the records it has gone
 * through define them, for its dry runs (g_dry) to find before they exist */
#define AHEAD_TEX 64
static struct {
    HleVkTex t[AHEAD_TEX];
    unsigned n, next;
} g_ah_tex;
static bool g_dry;                      /* hle_draw_cmd_draw: the key alone (hle_draw_dry) */

static HleVkTex *tex_find(uint32_t id)
{
    if (!id) {
        return NULL;
    }
    for (unsigned i = 0; g_dry && i < g_ah_tex.n; i++) {
        if (g_ah_tex.t[i].id == id) {
            return &g_ah_tex.t[i];
        }
    }
    const unsigned h = hle_idhint_get(&g_tex_hint, id);
    if (h && g_dr.tex[h - 1].id == id) {
        return &g_dr.tex[h - 1];
    }
    if (hle_idhint_missed(&g_tex_hint, id)) {
        return NULL;
    }
    for (unsigned i = 0; i < HLE_MAX_TEX; i++) {
        if (g_dr.tex[i].id == id) {
            hle_idhint_set(&g_tex_hint, id, i + 1);
            return &g_dr.tex[i];
        }
    }
    hle_idhint_miss(&g_tex_hint, id);
    return NULL;
}

/* Retired textures: the image, its views and memory are destroyed and the
 * bindless slot reused once the timeline passes the work that may sample
 * them (vk/retire.h: parked until the submission that closes the open
 * recording). h: the image, its view, its cube view, its memory. */
#define TEX_RETIRE_MAX 2048
_Static_assert(HLE_RETIRE_PARKED == HLE_SURF_PARKED, "one sentinel");
static HleRetireTab g_retire = { .max = TEX_RETIRE_MAX };
static uint32_t g_free_slot[HLE_MAX_IMAGES];
static unsigned g_nfree_slot;

#define H64(x) ((uint64_t)(uintptr_t)(x))

static void retired_destroy(const HleRetired *e)
{
    if (e->h[2]) {
        T.vkDestroyImageView(g_hvk.dev, (VkImageView)(uintptr_t)e->h[2], NULL);
    }
    T.vkDestroyImageView(g_hvk.dev, (VkImageView)(uintptr_t)e->h[1], NULL);
    T.vkDestroyImage(g_hvk.dev, (VkImage)(uintptr_t)e->h[0], NULL);
    T.vkFreeMemory(g_hvk.dev, (VkDeviceMemory)(uintptr_t)e->h[3], NULL);
    nc_core_end_beat++;
}

static void retired_gone(const HleRetired *e, void *ctx)
{
    (void)ctx;
    retired_destroy(e);
    if (e->slot && g_nfree_slot < ARRAY_SIZE(g_free_slot)) {
        g_free_slot[g_nfree_slot++] = e->slot;
    }
}

/* Retired pipelines (pipe_flush): destroyed the same way. h[0]: the pipeline. */
static HleRetireTab g_pipe_retire = { .max = HLE_MAX_PIPES };

static void pipe_gone(const HleRetired *e, void *ctx)
{
    (void)ctx;
    T.vkDestroyPipeline(g_hvk.dev, (VkPipeline)(uintptr_t)e->h[0], NULL);
}

/* Retired samplers (sampler_index, the table full): h[0] the sampler, slot
 * its index + 1, free again once destroyed. */
static HleRetireTab g_smp_retire = { .max = HLE_MAX_SAMPLERS };

static void smp_gone(const HleRetired *e, void *ctx)
{
    (void)ctx;
    T.vkDestroySampler(g_hvk.dev, (VkSampler)(uintptr_t)e->h[0], NULL);
    if (e->slot && g_dr.nsmp_free < HLE_MAX_SAMPLERS) {
        g_dr.smp_free[g_dr.nsmp_free++] = e->slot - 1;
    }
}

static void smp_retire_full(HleRetireTab *t, void *ctx)
{
    (void)t;
    (void)ctx;
    hle_tl_wait(hle_tl_submitted());
    hle_retire_reap(&g_smp_retire, hle_tl_completed(), smp_gone, NULL);
}

/* Retired textures go a few at a time (#588). Each is its own allocation,
 * and freeing one cost the driver 0.2 to 1 ms here (Windows): Forza's
 * texture table, full every ~10 s after a few races, let 352 go at once,
 * a stall of tens of ms on the render thread each time, felt as a hitch. A bucket of the render thread's time
 * (an eighth of the time passing, 2 ms at most at once) pays for them,
 * the cost of one measured as they go; a full table still frees all. */
static int64_t g_reap_tokens, g_reap_at, g_gone_ns = 200000;
static unsigned g_tex_due;              /* completed but not destroyed yet */

bool hle_draw_tex_due(void)
{
    return g_tex_due != 0;
}

void hle_draw_tex_reap(uint64_t completed)
{
    const int64_t now = hle_now_ns();
    g_reap_tokens += (now - g_reap_at) / 8;
    g_reap_at = now;
    if (g_reap_tokens > 2000000) {
        g_reap_tokens = 2000000;
    }
    const unsigned n0 = g_retire.n;
    const unsigned step = g_reap_tokens > 0 ? (unsigned)(g_reap_tokens / g_gone_ns) : 0;
    g_tex_due = hle_retire_reap_n(&g_retire, completed, step ? step : (g_reap_tokens > 0), retired_gone, NULL);
    const unsigned freed = n0 - g_retire.n;
    if (freed) {
        const int64_t spent = hle_now_ns() - now;
        g_reap_tokens -= spent;
        g_gone_ns = (3 * g_gone_ns + spent / freed) / 4;
        if (g_gone_ns < 1000) {
            g_gone_ns = 1000;
        }
    }
    hle_retire_reap(&g_pipe_retire, completed, pipe_gone, NULL);
    hle_retire_reap(&g_smp_retire, completed, smp_gone, NULL);
}

void hle_draw_tex_stamp(uint64_t value)
{
    hle_retire_stamp(&g_retire, value);
    hle_retire_stamp(&g_pipe_retire, value);
    hle_retire_stamp(&g_smp_retire, value);
}

static void retire_full(HleRetireTab *t, void *ctx)
{
    (void)t;
    (void)ctx;
    hle_tl_wait(hle_tl_submitted());            /* everything before is done */
    hle_retire_reap(&g_retire, hle_tl_completed(), retired_gone, NULL);   /* all of them, now */
    g_tex_due = 0;
    hle_retire_reap(&g_pipe_retire, hle_tl_completed(), pipe_gone, NULL);
}

/* An image (0: none) and a slot let go. The table full, everything submitted
 * is waited for; the ones retired since the last submission stay through
 * that, and when they alone fill the table it grows: a title that lets go of
 * more than TEX_RETIRE_MAX images and surface slots between two submissions
 * (everything at once, between levels) wrote past the table's end, over its
 * own count and the free slots' list. */
static void retire(VkImage img, VkImageView view, VkImageView cube_view, VkDeviceMemory mem,
                   uint32_t slot)
{
    const HleRetired r = { .h = { H64(img), H64(view), H64(cube_view), H64(mem) }, .slot = slot,
                           .after = HLE_RETIRE_PARKED };
    if (!hle_retire_put(&g_retire, &r, retire_full, NULL)) {
        HLE_RUN_STATIC(bool, s_logged, 0) /* (kept: not destroyed, its slot not reused) */
        if (!s_logged) {
            s_logged = true;
            hle_log("xbased-hle-back", "no memory for the retired textures' table: one kept");
        }
    }
}

static void tex_free(HleVkTex *t)
{
    if (t->img) {
        retire(t->img, t->view, t->cube_view, t->mem, t->slot);
    }
    memset(t, 0, sizeof(*t));
}

static uint32_t take_slot(void)
{
    if (g_nfree_slot) {
        return g_free_slot[--g_nfree_slot];
    }
    return g_dr.next_slot < HLE_MAX_IMAGES ? g_dr.next_slot++ : 0;
}

static uint32_t level_bytes(uint32_t xfmt, uint32_t w, uint32_t h, uint32_t *row)
{
    const HleFmtInfo *fi = hle_fmt_info(xfmt);
    if (fi->flags & HLE_FI_DXT) {
        *row = (w + 3) / 4 * fi->bpp * 2;
        return *row * ((h + 3) / 4);
    }
    *row = w * fi->bpp / 8;
    return *row * h;
}

void hle_draw_cmd_tex(const HleCmdTex *c, VkCommandBuffer cb)
{
    TexFmt tf;
    if (g_dr.ready && !tex_format(c->xfmt, &tf)) {
        HLE_RUN_ARRAY(uint64_t, s_logged, [4]) /* each format once (codes < 256) */
        if (c->xfmt < 256 && !(s_logged[c->xfmt >> 6] & (1ull << (c->xfmt & 63)))) {
            s_logged[c->xfmt >> 6] |= 1ull << (c->xfmt & 63);
            hle_log("xbased-hle-back", "texture %u: format 0x%x has no Vulkan format: not "
                    "drawn (%ux%u)", c->id, c->xfmt, c->w, c->h);
        }
        return;
    }
    if (!g_dr.ready || (c->faces != 1 && c->faces != 6)) {
        return;
    }
    HleVkTex *t = tex_find(c->id);
    uint32_t cd = c->faces == 1 && c->d > 1 ? c->d : 1;
    if (t && (t->xfmt != c->xfmt || t->w != c->w || t->h != c->h || t->levels != c->levels ||
              t->faces != c->faces || t->d != cd)) {
        tex_free(t);
        t = NULL;
    }
    if (!t) {
        for (unsigned i = 0; i < HLE_MAX_TEX && !t; i++) {
            if (!g_dr.tex[i].id) {
                t = &g_dr.tex[i];
            }
        }
        if (t && !g_nfree_slot && g_dr.next_slot >= HLE_MAX_IMAGES && g_tex_due) {
            /* the slots wait with the textures done with (hle_draw_tex_reap's
             * pace, #588): those the GPU is through with go now */
            hle_retire_reap(&g_retire, hle_tl_completed(), retired_gone, NULL);
            g_tex_due = 0;
        }
        if (!t || (!g_nfree_slot && g_dr.next_slot >= HLE_MAX_IMAGES)) {
            HLE_RUN_STATIC(unsigned, s_full, 0)
            if (s_full++ < 8) {
                hle_log("xbased-hle-back", "texture %u (%ux%u fmt 0x%x): not created, "
                        "%s full (sampled white)", c->id, c->w, c->h, c->xfmt,
                        t ? "bindless slots" : "texture table");
            }
            return;
        }
        *t = (HleVkTex){ .id = c->id, .xfmt = c->xfmt, .w = c->w, .h = c->h, .d = cd,
                         .levels = c->levels, .faces = c->faces, .fmt = tf.fmt,
                         .vol = cd > 1 };
        hle_idhint_made(&g_tex_hint);   /* remembered misses may now hit */
        if (!make_image(t, &tf, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
            HLE_RUN_STATIC(unsigned, s_fail, 0)
            if (s_fail++ < 8) {
                hle_log("xbased-hle-back", "texture %u (%ux%u fmt 0x%x): image not created "
                        "(sampled white)", c->id, c->w, c->h, c->xfmt);
            }
            t->id = 0;
            return;
        }
        t->slot = take_slot();
        t->linear = (hle_fmt_info(c->xfmt)->flags & HLE_FI_LIN) != 0;
        write_tex_slot(t);
    }
    VkImageMemoryBarrier2 b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
        .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = t->img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, t->levels, 0, t->faces } };
    VkDependencyInfo di = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                            .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b };
    T.vkCmdPipelineBarrier2(cb, &di);
#ifdef XBASED_DOZEN
    /* arena: face-major, then levels (front end, HleCmdTex); row_align:
     * each level at a 512-byte boundary, its rows row_align bytes apart
     * rounded up */
    VkBufferImageCopy r[6 * 16];
    const HleFmtInfo *fi = hle_fmt_info(c->xfmt);
    const uint32_t ra = c->row_align, bw = fi->flags & HLE_FI_DXT ? 4 : 1;
    const uint32_t bb = fi->flags & HLE_FI_DXT ? fi->bpp * 2 : fi->bpp / 8;
#else
    /* arena: face-major, then levels (front end, HleCmdTex) */
    VkBufferImageCopy r[6 * 16];
#endif
    uint32_t pos = c->arena_off, n = MIN(c->levels, 16u), nr = 0;
    for (uint32_t f = 0; f < t->faces; f++) {
        for (uint32_t l = 0; l < c->levels; l++) {
            uint32_t w = MAX(c->w >> l, 1u), h = MAX(c->h >> l, 1u), row;
            uint32_t dd = MAX(cd >> l, 1u), bytes = level_bytes(c->xfmt, w, h, &row) * dd;
#ifdef XBASED_DOZEN
            uint32_t len = 0;
            if (ra && row) {
                pos = c->arena_off + ROUND_UP(pos - c->arena_off, 512u);
                bytes = bytes / row * ROUND_UP(row, ra);
                len = ROUND_UP(row, ra) / bb * bw;
            }
            if (l < n) {
                r[nr++] = (VkBufferImageCopy){
                    .bufferOffset = pos,
                    .bufferRowLength = len,
#else
            if (l < n) {
                r[nr++] = (VkBufferImageCopy){
                    .bufferOffset = pos,
#endif
                    .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, f, 1 },
                    .imageExtent = { w, h, dd } };
            }
            pos += bytes;
        }
    }
    T.vkCmdCopyBufferToImage(cb, g_harena.buf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             nr, r);
    b.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    b.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    T.vkCmdPipelineBarrier2(cb, &di);
}

/* A render-target surface sampled as a texture: its own bindless slot,
 * rewritten when the surface's views were made again (by generation: a view
 * made after the old one was destroyed can get its handle, and the slot then
 * kept the dead image's descriptor; Conker's bloom read its back buffer black
 * every other frame once the device's frame buffers were redefined). A
 * texture whose levels or faces are rendered samples all of them (cube:
 * binding 2). ord: a 32-bit texture of another byte order samples the
 * target's texels reordered (hle_surf_order_view), through a slot of its own.
 * loop: the target the draw renders, sampled in its feedback loop's layout
 * (hle_draw_loop_begin), a slot of its own too. */
static uint32_t surf_slot(HleVkSurf *s, uint32_t ord, bool loop)
{
    VkImageView view = ord ? hle_surf_order_view(s, ord) : VK_NULL_HANDLE, cube = VK_NULL_HANDLE;
    uint64_t gen = s->oview_gen;
    VkImageLayout layout = loop ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT :
                           s->general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (!view) {
        ord = 0;
        view = s->view;
        if (s->general || !(s->aspect & VK_IMAGE_ASPECT_COLOR_BIT) ||
            s->fmt == VK_FORMAT_R8_UNORM || s->fmt == VK_FORMAT_R8G8_UNORM || hle_surf_x_alpha(s)) {
            /* depth: the depth aspect alone; B8: the luminance swizzle; L16 (1, g, b, 1); G8B8 (b, g, b, g);
             * X8R8G8B8 and X1R5G5B5: alpha 1 */
            hle_surf_sample_views(s, &view, &cube);
        }
        gen = s->view_gen;
    }
    const uint32_t okey = ord | (loop ? 0x100u : 0);    /* (the table's key) */
    for (uint32_t i = 0; i < g_dr.nsslot; i++) {
        if (g_dr.sslot[i].id == s->id && g_dr.sslot[i].ord == okey) {
            if (g_dr.sslot[i].view != view || g_dr.sslot[i].cube != cube ||
                g_dr.sslot[i].gen != gen) {
                /* Other views: a slot of their own. The bindless set is read
                 * as the GPU runs the draws (update after bind), so the old
                 * slot rewritten in place changed what draws recorded before
                 * sample, the ones still in the open recording or not yet run
                 * by the GPU: they read the new image (a target made again,
                 * its contents not yet drawn). The old slot goes once the
                 * recordings that may sample it complete. */
                uint32_t ns = take_slot();
                if (ns) {
                    retire(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE,
                           g_dr.sslot[i].slot);
                    g_dr.sslot[i].slot = ns;
                }
                g_dr.sslot[i].view = view;
                g_dr.sslot[i].cube = cube;
                g_dr.sslot[i].gen = gen;
                write_slot_layout(g_dr.sslot[i].slot, view, cube, layout);
            }
            return g_dr.sslot[i].slot;
        }
    }
    uint32_t slot = g_dr.nsslot < ARRAY_SIZE(g_dr.sslot) ? take_slot() : 0;
    if (!slot) {
        return 0;
    }
    uint32_t i = g_dr.nsslot++;
    g_dr.sslot[i].id = s->id;
    g_dr.sslot[i].ord = okey;
    g_dr.sslot[i].view = view;
    g_dr.sslot[i].cube = cube;
    g_dr.sslot[i].gen = gen;
    g_dr.sslot[i].slot = slot;
    write_slot_layout(slot, view, cube, layout);
    return slot;
}

/* A surface object goes: its slots (one per byte order it was sampled in)
 * are reused once recordings that may sample it complete. */
static void gc_forget(uint32_t id);

void hle_draw_forget_surf(uint32_t id)
{
    gc_forget(id);
    for (uint32_t i = 0; i < g_dr.nsslot;) {
        if (g_dr.sslot[i].id != id) {
            i++;
            continue;
        }
        retire(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, g_dr.sslot[i].slot);
        g_dr.sslot[i] = g_dr.sslot[--g_dr.nsslot];
    }
}

/* id == rt_id: a texture whose other levels are sampled while one renders
 * (mip chains); other surfaces never sample themselves. Depth surfaces are
 * shadow buffers. */
static HleVkSurf *tex_surface(uint32_t id, uint32_t rt_id)
{
    if (!id || tex_find(id)) {
        return NULL;
    }
    HleVkSurf *s = hle_surf_get(id);
    if (!s || !s->img || s->d.parent || (id == rt_id && !s->general)) {
        return NULL;
    }
    return s;
}

/* Shadow-buffer depth range of the stage's texture (HlePshKey.shadow_fmt):
 * 0 not a depth surface. */
static unsigned shadow_fmt(uint32_t id)
{
    HleVkSurf *s = id && !tex_find(id) ? hle_surf_get(id) : NULL;
    if (!s || !s->img || (s->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {
        return 0;
    }
    switch (s->d.xfmt) {
    case HLE_XFMT_D16: case HLE_XFMT_LIN_D16:   return 2;
    case HLE_XFMT_F24S8: case HLE_XFMT_LIN_F24S8:
    case HLE_XFMT_F16: case HLE_XFMT_LIN_F16:   return 3;
    default:                                    return 1;
    }
}

/* The draw blends with a signed equation the shader does (sblend): 1
 * ADDSIGNED, 2 REVSUBTRACTSIGNED, whatever the factors, as the console's
 * (nxdk_pgraph_tests' Blend_tests spot pictures: the target's byte plus or
 * minus the output's as a two's-complement one, from 0 to 255, the same with
 * every source and destination factor); 0 none. Both as signed bytes and the
 * result's bits stored, the target's bright texels read as negative and
 * came out as garbage: Dead or Alive 2 Ultimate's palace floor, whose step
 * edges it draws with REVSUBTRACTSIGNED ONE / ONE, white and blue specks. */
static unsigned signed_eq(const HleCmdState *s)
{
    uint32_t op = s->rs[RS_BLENDOP];
    if (!s->rs[RS_ALPHABLENDENABLE] || (op != 0xF005 && op != 0xF006)) {
        return 0;
    }
    return op == 0xF006 ? 1 : 2;
}

static unsigned signed_blend(const HleCmdState *s)
{
    return g_hvk.caps.fbfetch ? signed_eq(s) : 0;
}

static bool is_colour_rt(uint32_t rt_id)
{
    HleVkSurf *rt = hle_surf_get(rt_id);
    return rt && (rt->aspect & VK_IMAGE_ASPECT_COLOR_BIT);
}

static VkStencilOp stencil_op(uint32_t o);

/* A blend can be two passes of the same triangles: only a draw writing
 * neither depth nor stencil (each pass would test against the first's), with
 * no stage sampling the target and no visibility test open (it would count
 * the pixels twice). */
static bool passes_ok(const HleCmdDraw *c, const HleCmdState *s, uint32_t rt_id)
{
    if (s->rs[RS_ZENABLE] && s->rs[RS_ZWRITEENABLE]) {
        return false;
    }
    if (s->rs[RS_STENCILENABLE] && (s->rs[RS_STENCILWRITEMASK] & 0xFF) &&
        (stencil_op(s->rs[RS_STENCILFAIL]) | stencil_op(s->rs[RS_STENCILZFAIL]) |
         stencil_op(s->rs[RS_STENCILPASS])) != VK_STENCIL_OP_KEEP) {
        return false;
    }
    for (unsigned st = 0; st < HLE_TSS_STAGES; st++) {
        if (c->tex[st] == rt_id) {
            return false;
        }
    }
    /* (the second pass binds its pipeline between the same vertices: not
     * where a pipeline bind drops the vertex input, quirks.h) */
    return !hle_quirk(HLE_QUIRK_STATE_AFTER_PIPELINE | HLE_QUIRK_VI_AFTER_PIPELINE) &&
           !hle_back_vis_open();
}

/* A signed blend the GPU's own blending does in two passes of the same
 * triangles, ordered and whole for each pixel as the NV2A's: the output's
 * positive part added (sblend 3 or 4 with ADD), then its negative part
 * taken away (REVERSE_SUBTRACT), exact for 8-bit channels while the sum
 * stays from 0 to 255 between them. The shader's own blend (subpassLoad)
 * has no order between a draw's triangles over one pixel: Scaler counts its
 * shadow volume's front and back faces (+1 and -1 from 128) into the
 * stencil byte, the faces raced, and the counts came out +1 and -1 at
 * random in a box round the character instead of the footprint on the
 * ground (#682). */
static bool sblend_two_pass(const HleCmdDraw *c, const HleCmdState *s, uint32_t rt_id)
{
    const HleVkSurf *rt = rt_id ? hle_surf_get(rt_id) : NULL;
    if (!rt || !(rt->aspect & VK_IMAGE_ASPECT_COLOR_BIT) ||
        (rt->fmt != VK_FORMAT_B8G8R8A8_UNORM && rt->fmt != VK_FORMAT_R8G8B8A8_UNORM &&
         rt->fmt != VK_FORMAT_R8_UNORM && rt->fmt != VK_FORMAT_R8G8_UNORM)) {
        return false;
    }
    return passes_ok(c, s, rt_id);
}

/* A fade in a 16-bit target: its pixels by the blend constant, the output
 * added. The NV2A cuts the output to the target's bits and the sum again,
 * half a byte added before it (1/16 of a 5-bit step, 1/8 of a 6-bit one). A
 * GPU rounds the sum to the nearest step, and what a fade takes less than
 * half a step off never goes. Burnout 3 keeps the trail of its speed blur
 * so (R5G6B5, ONE / CONSTANT_ALPHA), the constant higher the faster the car
 * goes on its boost: the red's and the blue's last steps of 31 and the
 * green's of 63 stayed, purple streaks of what had gone by for seconds
 * (#637). Two passes of the same triangles do the console's sum on any GPU:
 * the target by the constant less what the cut takes (REVERSE_SUBTRACT),
 * then the output cut and added. A quad or a triangle at most: of triangles
 * over each other, each would fade the ones before it no more. 0: not one;
 * else the first pass's shader (sblend), the second's the next. */
static unsigned fade_two_pass(const HleCmdDraw *c, const HleCmdState *s, const HleVkSurf *rt, uint32_t rt_id)
{
    const uint32_t sf = s->rs[RS_SRCBLEND], df = s->rs[RS_DESTBLEND];
    if (!rt || s->rs[RS_BLENDOP] != 0x8006 || df < 0x8001 || df > 0x8004 ||
        (sf > 1 && (sf < 0x300 || sf > 0x303) && (sf < 0x8001 || sf > 0x8004)) || c->count > 6 ||
        (rt->fmt != VK_FORMAT_R5G6B5_UNORM_PACK16 && rt->fmt != VK_FORMAT_A1R5G5B5_UNORM_PACK16)) {
        return 0;
    }
    return !passes_ok(c, s, rt_id) ? 0 : rt->fmt == VK_FORMAT_R5G6B5_UNORM_PACK16 ? 5 : 7;
}

/* A colour target a copy before the draw can stand for (hle_draw_snap): its
 * own image, not another's view nor one sampled in place (general). */
static bool snap_ok(const HleVkSurf *rt)
{
    return rt && rt->img && !rt->general && !rt->d.parent && (rt->aspect & VK_IMAGE_ASPECT_COLOR_BIT);
}

/* A linear stage whose own size (its IMAGE_RECT) is less than the target's
 * on an axis: the target's top-left part, read at the stage's texel
 * coordinates, not at the fragment's own pixel, so not by fbfetch (the copy
 * before the draw serves it: hle_draw_snap_needed). Prince of Persia: The
 * Two Thrones shrinks its 640 x 480 frame in place for its glow, each pass
 * drawing a quarter of the last into the top-left corner of the same target
 * and reading it as a 320 x 240 texture there at twice its coordinates.
 * Read at their own pixels, the passes shrank nothing: the glow was the
 * frame itself, added over it again, and the menus washed out to white. */
static bool part_of_target(const HleCmdDraw *c, unsigned st, uint32_t rt_id)
{
    const HleVkSurf *rt = (c->tex_lin >> st & 1) ? hle_surf_get(rt_id) : NULL;
    const uint32_t w = (c->tex_rect[st] >> 16) & 0x1FFF, h = c->tex_rect[st] & 0x1FFF;
    return rt && w && h && (w < rt->d.w || h < rt->d.h);
}

/*
 * Stages whose texture is the colour target the draw renders read it where
 * their coordinates say, as the NV2A's texture unit reads the memory being
 * rendered: from a copy of it made just before the draw (hle_draw_snap).
 * Splinter Cell's Palm draws its persistence quad last, the front buffer as
 * its texture at a fixed address, which on every other frame is the back
 * buffer it draws into; refused as a texture, it sampled white, a white flash
 * fading with the effect's alpha after each move in the menus. Read at the
 * fragment's own pixel instead (fbfetch), as they were, a stage reading the
 * target shifted drew the picture over itself unchanged: Grand Theft Auto
 * III's raindrops on the lens, each the screen behind it seen through a
 * drop, were not to be seen (#389). fbfetch is left for a target no copy
 * stands for (another surface's view).
 */

/* Several times a draw: the target is looked up only when a stage samples it. */
unsigned hle_draw_fb_stages(const HleCmdDraw *c, uint32_t rt_id)
{
    if (!g_hvk.caps.fbfetch || !rt_id || !g_dr.st_valid) {
        return 0;
    }
    if (signed_blend(&g_dr.st) && !sblend_two_pass(c, &g_dr.st, rt_id)) {
        return is_colour_rt(rt_id) ? 0x10 : 0;
    }
    if (!g_dr.st.psh) {
        return 0;                       /* (no combiners yet: no stage samples) */
    }
    unsigned m = 0;
    for (unsigned st = 0; st < HLE_TSS_STAGES; st++) {
        unsigned mode = (g_dr.st.rs[HLE_PS_TEXMODES] >> (5 * st)) & 0x1F;
        if (c->tex[st] == rt_id && (mode == HLE_PST_PROJECT2D || mode == HLE_PST_PROJECT3D) &&
            !part_of_target(c, st, rt_id)) {
            m |= 1u << st;
        }
    }
    /* (the copy where one stands for the target) */
    return m && is_colour_rt(rt_id) && (tex_find(rt_id) || !snap_ok(hle_surf_get(rt_id))) ? m : 0;
}

bool g_hle_fbbar_off;
int g_hle_gpucut;

void hle_draw_counts(uint64_t *verts, uint64_t *pipes)
{
    *verts = g_dr.verts;
    *pipes = g_dr.emits[EM_PIPE];
}

void hle_draw_rs_brief(uint32_t out[9])
{
    const uint32_t *rs = g_dr.st.rs;
    out[0] = rs[RS_ALPHATESTENABLE];
    out[1] = rs[RS_ALPHAFUNC];
    out[2] = rs[RS_ALPHAREF];
    out[3] = rs[RS_ALPHABLENDENABLE];
    out[4] = rs[RS_SRCBLEND] << 16 | (rs[RS_DESTBLEND] & 0xFFFF);
    out[5] = rs[RS_ZENABLE] << 16 | rs[RS_ZWRITEENABLE];
    out[6] = rs[RS_ZFUNC];
    out[7] = rs[RS_COLORWRITEENABLE];
    out[8] = rs[RS_BLENDCOLOR];
}

/*
 * EQUAL passes that do not write, on a driver whose two programs give one
 * surface depths a step apart (HLE_QUIRK_EQ_DEPTH_STEP: Turnip): they test
 * LESSEQUAL a little toward the eye (eq_band in hle_draw_cmd_draw), which
 * alone passes every fragment in front of the stored depth too. Chaos Theory
 * draws its foliage's depth alpha-tested, then its colour over it EQUAL with
 * the alpha test off: with that one-sided test the whole cards passed over
 * the sky and terrain behind the leaves, grey quads (Halo's distant trees the
 * same, and over a W-buffer Shrek's plants, #919). So their shaders read the
 * stored depth (an input attachment) and discard what is further in front of
 * it than that. Programs and FF draws on D24 / D16 buffers without a polygon
 * offset, made to be read so (HleVkSurf.zin); -eq_depth_step
 * (debug.xbased.quirks) leaves EQUAL as it is.
 */
/* New at each hle_draw_psframe_poll that reads the properties (every 3
 * swaps): the draw path reads its own (skipvsh, vtok, psdbg) at its next draw */
static unsigned g_prop_gen;
unsigned g_hle_zeq;

unsigned hle_draw_zeq(const HleCmdDraw *c, uint32_t ds_id)
{
    const uint32_t *rs = g_dr.st.rs;
    if (!g_hvk.caps.fbfetch || !g_dr.st_valid || !hle_quirk(HLE_QUIRK_EQ_DEPTH_STEP) || !ds_id ||
        !rs[RS_ZENABLE] || rs[RS_ZWRITEENABLE] || rs[RS_ZFUNC] != 0x202 ||
        rs[RS_SOLIDOFFSETENABLE] || c->prim < VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST) {
        return 0;
    }
    HleVkSurf *ds = hle_surf_get(ds_id);
    if (!ds || ds->d.parent || !(ds->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || !ds->zin) {
        return 0;
    }
    switch (ds->fmt) {
    case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_X8_D24_UNORM_PACK32:
        return HLE_FB_ZEQ24;
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_D16_UNORM_S8_UINT:
        return HLE_FB_ZEQ16;
    default:
        return 0;
    }
}

/* fbfetch's set 2 without push descriptors: a set from the command buffer's
 * pool, the last one again while the attachments are the same */
static void fb_bind_pooled(VkCommandBuffer cb, HleVkSurf *rt, VkImageView zv,
                           const VkDescriptorImageInfo *ii, VkWriteDescriptorSet *w, unsigned nw)
{
    VkImageView rv = rt ? ii[0].imageView : VK_NULL_HANDLE;
    VkImageLayout rl = rt ? ii[0].imageLayout : VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout zl = zv ? ii[nw - 1].imageLayout : VK_IMAGE_LAYOUT_UNDEFINED;
    VkDescriptorSet set = g_dr.fblast.set;
    if (!set || g_dr.fblast.rt != rv || g_dr.fblast.z != zv || g_dr.fblast.rl != rl ||
        g_dr.fblast.zl != zl) {
        VkDescriptorSetAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = g_dr.fbpool[g_dr.fbslot], .descriptorSetCount = 1,
            .pSetLayouts = &g_dr.fbdsl };
        if (T.vkAllocateDescriptorSets(g_hvk.dev, &ai, &set) != VK_SUCCESS) {
            HLE_RUN_STATIC(bool, s_said, 0)
            if (!s_said) {
                s_said = true;
                hle_log("xbased-hle-back", "fbfetch: a command buffer's %u sets are used up: its "
                        "later draws keep the last (logged once)", FB_SETS);
            }
            return;
        }
        for (unsigned i = 0; i < nw; i++) {
            w[i].dstSet = set;
        }
        T.vkUpdateDescriptorSets(g_hvk.dev, nw, w, 0, NULL);
        g_dr.fblast.rt = rv;
        g_dr.fblast.z = zv;
        g_dr.fblast.rl = rl;
        g_dr.fblast.zl = zl;
        g_dr.fblast.set = set;
    }
    T.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_dr.layout, 2, 1, &set, 0, NULL);
}

void hle_draw_fb_bind(VkCommandBuffer cb, HleVkSurf *rt, HleVkSurf *ds, VkImageView zv,
                      bool zbar)
{
    /* by region: each fragment reads its own pixel, as the earlier draws
     * left it */
    VkMemoryBarrier2 mb[2];
    unsigned nb = 0;
    if (rt) {
        mb[nb++] = (VkMemoryBarrier2){
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT };
    }
    if (zv && zbar) {
        mb[nb++] = (VkMemoryBarrier2){
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            .srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT };
    }
    VkDependencyInfo di = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
        .memoryBarrierCount = nb, .pMemoryBarriers = mb };
    if (nb && !g_hle_fbbar_off) {
        T.vkCmdPipelineBarrier2(cb, &di);
    }
    VkDescriptorImageInfo ii[2];
    VkWriteDescriptorSet w[2];
    unsigned nw = 0;
    for (unsigned b = 0; b < 2; b++) {
        if (b ? !zv : !rt) {
            continue;
        }
        ii[nw] = b ? (VkDescriptorImageInfo){ .imageView = zv, .imageLayout = ds->layout }
                   : (VkDescriptorImageInfo){ .imageView = rt->view, .imageLayout = rt->layout };
        w[nw] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
            .pImageInfo = &ii[nw] };
        nw++;
    }
    if (g_dr.fb_pooled) {
        fb_bind_pooled(cb, rt, zv, ii, w, nw);
    } else {
        T.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_dr.layout, 2, nw, w);
    }
    g_dr.emits[EM_FB]++;
}

/* The swizzle a target's sampled view has (hle_surf_sample_views): 1 B8, 2
 * X8 (alpha one), 3 G8B8, 4 L16; 0 none. */
static uint32_t sample_swz(const HleVkSurf *s)
{
    return s->fmt == VK_FORMAT_R8_UNORM ? 1 : hle_surf_x_alpha(s) ? 2 : hle_surf_l16(s) ? 4 :
           s->fmt == VK_FORMAT_R8G8_UNORM ? 3 : 0;
}

/* ... as stage st of c samples it: an X8R8G8B8 stage over an A8R8G8B8
 * target reads its alpha as 1 (HLE_DRAW_ORD_XA). */
static uint32_t stage_swz(const HleCmdDraw *c, unsigned st, const HleVkSurf *s)
{
    const uint32_t swz = sample_swz(s);
    return !swz && (c->tex_ord & HLE_DRAW_ORD_XA(st)) && s->fmt == VK_FORMAT_B8G8R8A8_UNORM ? 2 : swz;
}

/* Stage st's order for surf_slot: HLE_DRAW_ORD_*, HLE_SURF_ORD_XA its alpha 1. */
static uint32_t stage_ord(const HleCmdDraw *c, unsigned st)
{
    return (c->tex_ord >> 2 * st & 3) | (c->tex_ord & HLE_DRAW_ORD_XA(st) ? HLE_SURF_ORD_XA : 0);
}

static VkComponentMapping swz_components(uint32_t swz)
{
    switch (swz) {
    case 1:  return (VkComponentMapping){ VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R,
                                          VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE };
    case 2:  return (VkComponentMapping){ .a = VK_COMPONENT_SWIZZLE_ONE };
    case 3:  return (VkComponentMapping){ VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                                          VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G };
    case 4:  return (VkComponentMapping){ VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_G,
                                          VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE };
    default: return (VkComponentMapping){ 0 };
    }
}

/*
 * Guest-resolution copies: a filter's taps (HleCmdDraw taps) reading a colour
 * target that stays at the resolution scale (the frame, pb/pbdraw.c
 * obj_native) into one at guest resolution. Scaled, each tap's bilinear read
 * takes the host texels at one spot of its guest texel's block, and the
 * kernel comes apart into copies of what it blurs. Splinter Cell Pandora
 * Tomorrow's night vision brings its 640 x 480 frame into a 512 x 512 target
 * with four taps, blurs that again, and lays it over the frame: at 4x the
 * vision showed the scene doubled, a ghost beside every edge, where 1x has a
 * soft glow (#500). Those stages read a copy of the target at guest
 * resolution, each texel the mean of the pixels the scaled image has for it
 * (zread.c hle_box_pass), made again when the target was written since
 * (wgen). The target they draw is at guest resolution: nothing finer than a
 * guest texel could be kept there. Or the target itself, at the scale, by a
 * pass that writes only its alpha: Delta Force: Black Hawk Down embosses its
 * menus' paper in the frame's alpha, the frame's light less its light 1.3
 * texels down and right, and the paper, a 1024 x 512 texture drawn over the
 * 640 x 480 frame as the console reads it (shader/ff.h flat2d), is one colour
 * over each guest pixel's block: from 4x on, each tap took one block whole
 * and the difference came in steps, a grid of white dashes over every lit
 * sheet where 1x has an even grain (#520). A pass that writes the colour it
 * taps (a blur of the frame, its distortion) keeps reading it at the scale,
 * the frame's detail its own.
 *
 * A pass's only tap of such a target too (HLE_DRAW_TAP1): a glow's first,
 * its frame brought into a small target in one step. It blends four of the
 * console's texels, scaled four host pixels, and a small light comes and
 * goes from the glow as the scene moves. Need for Speed: Most Wanted (#853,
 * by its log) takes an 80 x 60 target from its frame so: four texels of the
 * 64 each of its pixels stands for, at 4x four pixels of 1024. Prince of
 * Persia: The Sands of Time's half frame had 1.7 times the specks at 4x that
 * it has at 1x, from the copy 1.1 times.
 */
#define GCOPY_MAX 8
static struct {
    uint32_t src;                       /* the surface copied; 0 = none */
    uint64_t gen;                       /* its wgen copied (0: no copy) */
    uint64_t used;                      /* hle_back_submits() + 1 when last sampled */
    VkFormat fmt;
    uint32_t w, h, swz;
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view, sview;            /* rendered (identity), sampled (swz) */
    VkImageLayout layout;
    uint32_t slot;
} g_gc[GCOPY_MAX];
static unsigned g_gc_told;

static void gc_forget(uint32_t id)
{
    for (unsigned i = 0; i < GCOPY_MAX; i++) {
        if (g_gc[i].src == id) {
            g_gc[i].src = 0;
            g_gc[i].gen = 0;
        }
    }
}

/* Stage st is one of a filter's taps, or its pass's only one of the target it reads. */
static bool tapped(const HleCmdDraw *c, unsigned st)
{
    return ((c->taps >> st & 1) || (c->taps & HLE_DRAW_TAP1(st))) != 0;
}

/* Stage st's source when its taps read a guest-resolution copy (NULL: as it is). */
static HleVkSurf *tap_source(const HleCmdDraw *c, unsigned st, uint32_t rt_id)
{
    if (!tapped(c, st) || (c->tex_ord >> 2 * st & 3)) {
        return NULL;
    }
    HleVkSurf *rt = hle_surf_get(rt_id);
    /* (the target drawn: by a pass that writes only its alpha) */
    const bool own = c->tex[st] == rt_id && (c->taps >> st & 1) && rt && !tex_find(rt_id) && g_dr.st_valid &&
                     (g_dr.st.rs[RS_COLORWRITEENABLE] & 0x00FFFFFFu) == 0;
    HleVkSurf *ts = own ? rt : tex_surface(c->tex[st], rt_id);
    if (!ts || !ts->img || ts->scale <= 1 || ts->general || ts->nlevels > 1 || ts->d.parent ||
        !(ts->aspect & VK_IMAGE_ASPECT_COLOR_BIT) || ts->w < ts->scale || ts->h < ts->scale ||
        !rt || (rt->scale != 1 && !own)) {
        return NULL;
    }
    return ts;
}

static int gc_find(const HleVkSurf *ts, uint32_t swz)
{
    for (unsigned i = 0; i < GCOPY_MAX; i++) {
        if (g_gc[i].src == ts->id && g_gc[i].img && g_gc[i].fmt == ts->fmt &&
            g_gc[i].w == ts->w / ts->scale && g_gc[i].h == ts->h / ts->scale &&
            g_gc[i].swz == swz) {
            return (int)i;
        }
    }
    return -1;
}

/* The copy of stage st's source made for this draw (-1: none, the source sampled). */
static int gc_cur(const HleCmdDraw *c, unsigned st, uint32_t rt_id)
{
    HleVkSurf *ts = tap_source(c, st, rt_id);
    int i = ts ? gc_find(ts, stage_swz(c, st, ts)) : -1;
    return i >= 0 && g_gc[i].gen == ts->wgen ? i : -1;
}

/* An entry for ts sampled through swz: its own, an unused one of its kind, a
 * free one, else the one sampled longest ago (its image let go once the GPU
 * is past it). */
static int gc_entry(const HleVkSurf *ts, uint32_t swz)
{
    int i = gc_find(ts, swz);
    if (i >= 0) {
        return i;
    }
    const uint32_t w = ts->w / ts->scale, h = ts->h / ts->scale;
    int pick = -1;
    for (unsigned j = 0; j < GCOPY_MAX && pick < 0; j++) {
        if (!g_gc[j].src && g_gc[j].img && g_gc[j].fmt == ts->fmt && g_gc[j].w == w && g_gc[j].h == h &&
            g_gc[j].swz == swz) {
            pick = (int)j;
        }
    }
    for (unsigned j = 0; j < GCOPY_MAX && pick < 0; j++) {
        pick = g_gc[j].img ? -1 : (int)j;
    }
    if (pick < 0) {
        pick = 0;
        for (unsigned j = 1; j < GCOPY_MAX; j++) {
            pick = g_gc[j].used < g_gc[pick].used ? (int)j : pick;
        }
    }
    typeof(g_gc[0]) *g = &g_gc[pick];
    if (g->img && (g->fmt != ts->fmt || g->w != w || g->h != h || g->swz != swz)) {
        retire(g->img, g->view, g->sview != g->view ? g->sview : VK_NULL_HANDLE, g->mem, g->slot);
        memset(g, 0, sizeof(*g));
    }
    g->src = ts->id;
    g->gen = 0;
    if (g->img) {
        return pick;
    }
    uint32_t slot = take_slot();
    if (!slot) {
        g->src = 0;
        return -1;
    }
    *g = (typeof(g_gc[0])){ .src = ts->id, .fmt = ts->fmt, .w = w, .h = h, .swz = swz,
                            .layout = VK_IMAGE_LAYOUT_UNDEFINED, .slot = slot };
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = ts->fmt, .extent = { w, h, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (!hle_vk_check(T.vkCreateImage(g_hvk.dev, &ici, NULL, &g->img), "vkCreateImage (guest copy)")) {
        g->img = VK_NULL_HANDLE;
    }
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = ts->fmt,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    bool ok = g->img && hle_vk_image_memory(g->img, &g->mem, "memory (guest copy)") &&
              T.vkCreateImageView(g_hvk.dev, &vci, NULL, &g->view) == VK_SUCCESS;
    g->sview = g->view;
    if (ok && swz) {
        vci.components = swz_components(swz);
        ok = T.vkCreateImageView(g_hvk.dev, &vci, NULL, &g->sview) == VK_SUCCESS;
    }
    if (!ok) {
        hle_log("xbased-hle-back", "guest copy %ux%u fmt %d: no image", w, h, (int)ts->fmt);
        if (g->sview && g->sview != g->view) {
            T.vkDestroyImageView(g_hvk.dev, g->sview, NULL);
        }
        if (g->view) {
            T.vkDestroyImageView(g_hvk.dev, g->view, NULL);
        }
        if (g->mem) {
            T.vkFreeMemory(g_hvk.dev, g->mem, NULL);
        }
        if (g->img) {
            T.vkDestroyImage(g_hvk.dev, g->img, NULL);
        }
        memset(g, 0, sizeof(*g));
        g_free_slot[g_nfree_slot++] = slot;
        return -1;
    }
    write_image(slot, g->sview);
    return pick;
}

/* ts's copy made again where it was written since (outside a pass). */
static void gc_make(VkCommandBuffer cb, unsigned slot, HleVkSurf *ts, uint32_t swz)
{
    int i = gc_entry(ts, swz);
    if (i < 0 || g_gc[i].gen == ts->wgen) {
        return;
    }
    typeof(g_gc[0]) *g = &g_gc[i];
    hle_img_barrier(cb, g->img, VK_IMAGE_ASPECT_COLOR_BIT, g->layout,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    const char *why = hle_box_pass(cb, slot, ts, g->view, g->fmt, g->w, g->h);
    hle_img_barrier(cb, g->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    g->gen = why ? 0 : ts->wgen;
    if (g_gc_told < 16 && (why || g->used == 0)) {
        g_gc_told++;
        hle_log("xbased-hle-back", "guest copy %d of surface %u (%ux%u at %ux, fmt %d): %s", i, ts->id,
                g->w, g->h, ts->scale, (int)ts->fmt, why ? why : "a filter's taps read it");
    }
    g->used = hle_back_submits() + 1;
}

static uint32_t g_zsnap_ds;             /* the depth buffer whose copy the next draw samples (hle_draw_zsnap) */

bool hle_draw_tex_needs_prep(const HleCmdDraw *c, uint32_t rt_id)
{
    for (unsigned st = 0; st < HLE_TSS_STAGES; st++) {
        HleVkSurf *s = c->tex[st] == g_zsnap_ds ? NULL : tex_surface(c->tex[st], rt_id);
        if (s && (s->general ? hle_surf_read_pending(s, rt_id)
                             : s->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)) {
            return true;
        }
        if (tapped(c, st) && tap_source(c, st, rt_id) && gc_cur(c, st, rt_id) < 0) {
            return true;                /* its guest-resolution copy, made again */
        }
    }
    return false;
}

/* Outside a pass: sampled surfaces go to SHADER_READ_ONLY (open_pass turns
 * them back into attachments when they are rendered to again), and a
 * filter's taps get their guest-resolution copies. */
void hle_draw_tex_prep(const HleCmdDraw *c, uint32_t rt_id, VkCommandBuffer cb, unsigned slot)
{
    for (unsigned st = 0; st < HLE_TSS_STAGES; st++) {
        HleVkSurf *ts = tap_source(c, st, rt_id);
        if (ts && ts->layout != VK_IMAGE_LAYOUT_UNDEFINED) {
            gc_make(cb, slot, ts, stage_swz(c, st, ts));
        }
    }
    for (unsigned st = 0; st < HLE_TSS_STAGES; st++) {
        HleVkSurf *s = c->tex[st] == g_zsnap_ds ? NULL : tex_surface(c->tex[st], rt_id);
        if (s) {
            if (s->layout == VK_IMAGE_LAYOUT_UNDEFINED) {
                /* its texels are undefined: nothing rendered into it yet */
                HLE_RUN_STATIC(unsigned, s_logged, 0)
                if (s_logged++ < 16) {
                    hle_log("xbased-hle-back", "surface %u (fmt 0x%x %ux%u pa %08x) sampled before "
                            "anything rendered into it (stage %u, target %u; first 16 logged)",
                            s->id, s->d.xfmt, s->d.w, s->d.h, s->d.pa, st, rt_id);
                }
            }
            hle_surf_transition(cb, s, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }
}

/*
 * Combiner stages reading the colour target their draw renders at a
 * coordinate of their own (dependent reads: DOT_ST, the bump-env modes ...)
 * sample a copy of it made just before the draw, as the NV2A's texture unit
 * reads the memory the draw has not yet written (fbfetch serves only the
 * fragment's own pixel). Chaos Theory's night and thermal visions turn the
 * scene into luminance in the back buffer's alpha that way (stage 3 DOT_ST
 * on the back buffer); refused as a texture it sampled white, and every
 * vision mode washed out white. A copy per (format, size), reused.
 */
#define SNAP_MAX 8
static struct {
    VkFormat fmt;
    uint32_t w, h, swz;                 /* swz: hle_surf_sample_views' swizzle (1 B8, 2 X8, 3 G8B8) */
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkImageLayout layout;
    uint32_t slot;
    uint64_t gen;                       /* a depth buffer's: its wgen copied (hle_draw_zsnap) */
} g_snap[SNAP_MAX];
static unsigned g_nsnap;
static int g_snap_cur = -1;             /* the copy of target g_snap_rt the next draw samples */
static uint32_t g_snap_rt;
static int g_zsnap_cur = -1;            /* the copy of depth buffer g_zsnap_ds */
static uint32_t g_loop_rt;              /* the target the next draw samples itself (hle_draw_loop_begin) */

static bool samples(unsigned mode)
{
    return mode != HLE_PST_NONE && mode != HLE_PST_PASSTHRU && mode != HLE_PST_CLIPPLANE &&
           mode != HLE_PST_DOTPRODUCT;
}

/* Whether what the draw's stages read shows: in a colour it writes, in a
 * pixel left out (the alpha test, a stage's own: alpha kill, colour key) or in
 * its depth. Everything or Nothing draws its shadow map, depths alone, with
 * that map still set as a texture: copied for each of those draws, 117 in a
 * frame, it was 1.3 GB a frame at 3x for nothing. */
static bool reads_show(const HleCmdState *s)
{
    if (s->rs[RS_COLORWRITEENABLE] || s->rs[RS_ALPHATESTENABLE]) {
        return true;
    }
    for (unsigned st = 0; st < HLE_TSS_STAGES; st++) {
        if (s->tss[st][TSS_ALPHAKILL] || (s->tss[st][TSS_COLORKEYOP] & 3) ||
            ((s->rs[HLE_PS_TEXMODES] >> (5 * st)) & 0x1F) == HLE_PST_DOT_ZW) {
            return true;
        }
    }
    return false;
}

bool hle_draw_snap_needed(const HleCmdDraw *c, uint32_t rt_id)
{
    if (!rt_id || !g_dr.st_valid || !g_dr.st.psh || !reads_show(&g_dr.st)) {
        return false;
    }
    unsigned m = 0;
    for (unsigned st = 0; st < HLE_TSS_STAGES; st++) {
        unsigned mode = (g_dr.st.rs[HLE_PS_TEXMODES] >> (5 * st)) & 0x1F;
        /* (taps reading its guest-resolution copy: tap_source) */
        if (c->tex[st] == rt_id && samples(mode) && gc_cur(c, st, rt_id) < 0) {
            m |= 1u << st;
        }
    }
    HleVkSurf *rt = m && !tex_find(rt_id) ? hle_surf_get(rt_id) : NULL;
    if (!snap_ok(rt)) {
        return false;
    }
    return (m & ~hle_draw_fb_stages(c, rt_id)) != 0;
}

static int snap_get(const HleVkSurf *rt, uint32_t swz)
{
    for (unsigned i = 0; i < g_nsnap; i++) {
        if (g_snap[i].fmt == rt->fmt && g_snap[i].w == rt->w && g_snap[i].h == rt->h &&
            g_snap[i].swz == swz) {
            return (int)i;
        }
    }
    uint32_t slot = g_nsnap < SNAP_MAX ? take_slot() : 0;
    if (!slot) {
        return -1;
    }
    typeof(g_snap[0]) *s = &g_snap[g_nsnap];
    *s = (typeof(g_snap[0])){ .fmt = rt->fmt, .w = rt->w, .h = rt->h, .swz = swz,
                              .layout = VK_IMAGE_LAYOUT_UNDEFINED, .slot = slot };
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = rt->fmt, .extent = { rt->w, rt->h, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (!hle_vk_check(T.vkCreateImage(g_hvk.dev, &ici, NULL, &s->img), "vkCreateImage (target copy)")) {
        s->img = VK_NULL_HANDLE;
    }
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = s->img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = rt->fmt,
        .subresourceRange = { rt->aspect & VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_ASPECT_COLOR_BIT :
                              VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 } };
    vci.components = swz_components(swz);
    if (!s->img || !hle_vk_image_memory(s->img, &s->mem, "memory (target copy)") ||
        T.vkCreateImageView(g_hvk.dev, &vci, NULL, &s->view) != VK_SUCCESS) {
        hle_log("xbased-hle-back", "target copy %ux%u fmt %d: no image", rt->w, rt->h,
                (int)rt->fmt);
        if (s->mem) {
            T.vkFreeMemory(g_hvk.dev, s->mem, NULL);
        }
        if (s->img) {
            T.vkDestroyImage(g_hvk.dev, s->img, NULL);
        }
        g_free_slot[g_nfree_slot++] = slot;
        return -1;
    }
    write_image(slot, s->view);
    hle_log("xbased-hle-back", "target copy %u: %ux%u fmt %d (slot %u)", g_nsnap, rt->w, rt->h,
            (int)rt->fmt, slot);
    return (int)g_nsnap++;
}

void hle_draw_snap(VkCommandBuffer cb, HleVkSurf *rt, const HleCmdDraw *c)
{
    /* (read as its stages read it: an X8R8G8B8 one, alpha 1) */
    uint32_t swz = sample_swz(rt);
    for (unsigned st = 0; st < HLE_TSS_STAGES; st++) {
        swz = c->tex[st] == rt->id ? MAX(swz, stage_swz(c, st, rt)) : swz;
    }
    int i = snap_get(rt, swz);
    g_snap_cur = i;
    g_snap_rt = rt->id;
    if (i < 0) {
        return;
    }
    typeof(g_snap[0]) *s = &g_snap[i];
    hle_surf_transition(cb, rt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    hle_img_barrier(cb, s->img, VK_IMAGE_ASPECT_COLOR_BIT, s->layout,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy r = { .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                      .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                      .extent = { s->w, s->h, 1 } };
    T.vkCmdCopyImage(cb, rt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->img,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    hle_img_barrier(cb, s->img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    s->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

void hle_draw_snap_end(void)
{
    g_snap_cur = -1;
}

/*
 * The same for a stage sampling the depth buffer its draw is tested against:
 * the depths of the draws before it, as the NV2A's texture unit reads them in
 * memory. Bound as the attachment it can't be sampled, and the stage read
 * white, every compare passed: Far Cry Instincts' water, which looks up what
 * stands in it that way (#840).
 */
unsigned hle_draw_zsnap_needed(const HleCmdDraw *c, uint32_t ds_id)
{
    if (!ds_id || !g_dr.st_valid || !g_dr.st.psh || !reads_show(&g_dr.st)) {
        return 0;
    }
    unsigned m = 0;
    for (unsigned st = 0; st < HLE_TSS_STAGES; st++) {
        m |= c->tex[st] == ds_id && samples((g_dr.st.rs[HLE_PS_TEXMODES] >> (5 * st)) & 0x1F) ? 1u << st : 0;
    }
    const HleVkSurf *ds = m && !tex_find(ds_id) ? hle_surf_get(ds_id) : NULL;
    if (!ds || !ds->img || ds->general || ds->d.parent || (ds->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {
        return 0;
    }
    return g_zsnap_cur >= 0 && g_snap[g_zsnap_cur].gen == ds->wgen ? 1 : 2;
}

void hle_draw_zsnap(VkCommandBuffer cb, HleVkSurf *ds)
{
    const int i = !cb ? g_zsnap_cur : ds->layout != VK_IMAGE_LAYOUT_UNDEFINED ? snap_get(ds, 0) : -1;
    g_zsnap_cur = i;
    g_zsnap_ds = i >= 0 ? ds->id : 0;
    if (i < 0 || !cb) {
        return;
    }
    typeof(g_snap[0]) *s = &g_snap[i];
    hle_surf_transition(cb, ds, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    hle_img_barrier(cb, s->img, ds->aspect, s->layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy r = { .srcSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                      .dstSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                      .extent = { s->w, s->h, 1 } };
    T.vkCmdCopyImage(cb, ds->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->img,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    hle_img_barrier(cb, s->img, ds->aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    s->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    s->gen = ds->wgen;
}

void hle_draw_zsnap_end(void)
{
    g_zsnap_ds = 0;
}

/*
 * With feedback loops (caps.fbloop) a draw whose stages sample the target it
 * renders reads the target itself, not a copy of it: the pass it draws in
 * renders the target in its feedback loop layout, opened after the earlier
 * draws (vk/back.c HLE_OP_DRAW: their writes then seen wherever the stages
 * read), and the stages sample it through a slot in that layout. Riddick's
 * lighting has some 150 such draws a frame, each copying its 1280 x 960
 * target at 2x, about 1.4 GB a frame: at 6x on an RTX 4080, as at 2x on a
 * GTX 1050, the copies held it at 50 fps, the target read in place at 60
 * (#435). What a draw reads where it also writes is the difference: the copy
 * has it as it was before the draw, a feedback loop may have the draw's own
 * (the GPU's order, not the NV2A's in-order raster). A stage that reads the
 * target as a smaller texture (part_of_target: Prince of Persia: The Two
 * Thrones shrinking its frame in place) keeps the copy. Riddick's reads
 * differ only on the seams between a draw's triangles (some 400 of 3.7
 * million pixels at 2x). A filter's taps (two or more stages of one quad:
 * HleCmdDraw taps) read round each pixel what the same quad writes, and keep
 * the copy too. Superman Returns blurs its scene in place as it flies fast,
 * a 256 x 256 target read by four stages, each nearer its middle: some GPUs,
 * drawing in blocks, had read pixels of the blocks drawn before, and the
 * picture broke along straight lines at three quarters of its width and
 * height (#473). (The console, pixel by pixel, smears that corner's rows.)
 */
bool hle_draw_loop_ok(const HleCmdDraw *c, uint32_t rt_id)
{
    if (!g_hvk.caps.fbloop || !snap_ok(hle_surf_get(rt_id))) {
        return false;
    }
    for (unsigned st = 0; st < HLE_TSS_STAGES; st++) {
        if (c->tex[st] == rt_id && ((c->taps >> st & 1) || part_of_target(c, st, rt_id))) {
            return false;
        }
    }
    return true;
}

void hle_draw_loop_begin(uint32_t rt_id)
{
    g_loop_rt = rt_id;
}

void hle_draw_loop_end(void)
{
    g_loop_rt = 0;
}

/* A texture object that becomes a render-target surface: its texels now
 * live in the surface image, so the uploaded copy goes. */
void hle_draw_forget_tex(uint32_t id)
{
    HleVkTex *t = tex_find(id);
    if (t) {
        tex_free(t);
    }
}

/* ---- samplers ------------------------------------------------------------------ */

static VkSamplerAddressMode addr_mode(uint32_t a)
{
    switch (a) {
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 3:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;    /* D3DTADDRESS_CLAMP */
    case 4:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case 5:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;    /* CLAMPTOEDGE */
    default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

/* a stage's texture word's filter bits (shader/ff.h): HLE_TEX_NEAREST, its
 * sampler takes the nearest texel; HLE_TEX_CONV, a convolution filter's
 * kernel (MIN 7, pb/kelvin.c tss: 1 quincunx, 2 Gaussian, the Gaussian for
 * any other) */
static uint32_t tex_nearest(const uint32_t *tss)
{
    uint32_t conv = 0;
    if ((tss[TSS_MINFILTER] & 7) == 7) {
        uint32_t k = (tss[TSS_MINFILTER] >> 4) & 7;
        conv = (k == 1 ? 1u : 2u) << HLE_TEX_CONV_SHIFT;
    }
    return ((tss[TSS_MAGFILTER] & 7) < 2 || (tss[TSS_MINFILTER] & 7) < 2 ? HLE_TEX_NEAREST : 0) | conv;
}

#define SMP_KEY_ADDR 0x3803Full         /* key's U, V, W */

/* sampler_index's table full: the sampler handed out longest ago retired
 * (not one of the recording open, nor 0: the draws' sets' size queries take
 * it), a few at a time; its index is free again once the GPU is past the
 * frames that used it. Where the draws' sets name samplers by handle (no
 * descriptor indexing), a new generation of them first: no set made before
 * is taken again for a sampler made later with the same handle. */
static void sampler_retire_lru(uint64_t cur)
{
    if (g_smp_retire.n >= 4) {
        return;
    }
    /* rank 2: another sampler of its key stays (only the LOD bias is
     * nearer or farther), 1: another that wraps the same way, 0: the
     * last of its kind; the highest rank, then the oldest */
    uint32_t j = 0;
    int jr = -1;
    for (uint32_t i = 1; i < g_dr.nsmp; i++) {
        if (!g_dr.smp[i].s || g_dr.smp[i].used >= cur) {
            continue;
        }
        int r = 0;
        for (uint32_t k = 0; k < g_dr.nsmp && r < 2; k++) {
            if (k != i && g_dr.smp[k].s) {
                r = g_dr.smp[k].key == g_dr.smp[i].key ? 2 :
                    (g_dr.smp[k].key & SMP_KEY_ADDR) == (g_dr.smp[i].key & SMP_KEY_ADDR) ? MAX(r, 1) : r;
            }
        }
        if (r > jr || (r == jr && g_dr.smp[i].used < g_dr.smp[j].used)) {
            j = i;
            jr = r;
        }
    }
    if (!j || (!g_hvk.caps.bindless && !fx_next_gen())) {
        return;
    }
    const HleRetired r = { .h = { H64(g_dr.smp[j].s) }, .slot = j + 1, .after = HLE_RETIRE_PARKED };
    if (!hle_retire_put(&g_smp_retire, &r, smp_retire_full, NULL)) {
        return;
    }
    g_dr.smp[j].s = VK_NULL_HANDLE;
    g_dr.smp[j].key = g_dr.smp[j].key2 = UINT64_MAX;    /* (no state's key) */
}

/* ... and till an index is free, the sampler nearest the state asked for:
 * the same addressing, filters and border (key), the same scale step and
 * depth border (key2's bits 32-48), the same anisotropy, then the nearest LOD
 * bias; with none of the key, one that wraps, mirrors or clamps the same way
 * (U, V, W: a texture clamped where it repeats is stripes); 0 when none
 * does. */
static uint32_t sampler_nearest(uint64_t key, uint64_t key2)
{
    float want, b;
    uint32_t w = (uint32_t)key2, bb;
    memcpy(&want, &w, 4);
    uint32_t best = 0;
    int best_c = -1;
    float best_d = INFINITY;
    for (uint32_t i = 0; i < g_dr.nsmp; i++) {
        const uint64_t k2 = g_dr.smp[i].key2;
        if (!g_dr.smp[i].s || (g_dr.smp[i].key & SMP_KEY_ADDR) != (key & SMP_KEY_ADDR)) {
            continue;
        }
        const int c = (g_dr.smp[i].key == key ? 3 : 0) +
                      (((k2 >> 32) & 0x1FFFF) == ((key2 >> 32) & 0x1FFFF) ? 1 + ((k2 >> 49) == (key2 >> 49)) : 0);
        bb = (uint32_t)k2;
        memcpy(&b, &bb, 4);
        const float d = fabsf(b - want);
        if (c > best_c || (c == best_c && d < best_d)) {
            best = i;
            best_c = c;
            best_d = d;
        }
    }
    return best;
}

/* The stages (bits 0-3) whose texels a later stage reads as a vector, not a
 * colour: the input stage (PSInputTexture) of a dot-product, bump-env or
 * dependent-read mode. They keep the game's own filtering. The app's forced
 * anisotropy sharpened them at grazing angles, as it does a colour texture,
 * and their vectors steer a lookup elsewhere: Halo's lake takes the normals
 * of its ripples from a texture whose small levels it renders to blur them
 * with distance (pbdraw.c mips_of_targets), and at 16x the far water read
 * the 128-texel level's noise, its reflection of the sky a lilac grain. */
static uint32_t vector_stages(const uint32_t *rs)
{
    const uint32_t modes = rs[HLE_PS_TEXMODES], in = rs[HLE_PS_INPUTTEX];
    uint32_t vec = 0;
    for (unsigned s = 1; s < 4; s++) {
        const unsigned m = (modes >> (5 * s)) & 0x1F;
        if (m == HLE_PST_BUMPENVMAP || m == HLE_PST_BUMPENVMAP_LUM || m == HLE_PST_DOTPRODUCT ||
            (m >= HLE_PST_DOT_ST && m <= HLE_PST_DPNDNT_GB) || m == HLE_PST_DOT_RFLCT_SPEC_CONST) {
            vec |= 1u << (s == 3 ? (in >> 20) & 3 : s == 2 ? (in >> 16) & 1 : 0);
        }
    }
    return vec;
}

/* sampler_index's lod_down: how many levels finer the stage must sample (the
 * source surface's resolution scale over the target's, as log2 in 1/16ths);
 * d16: the stage's texture a D16 shadow buffer (shadow_fmt 2), whose border
 * is a depth word; vec: its texels are vectors a later stage reads
 * (vector_stages), which keep the game's own filtering. */
static uint32_t sampler_index_of(const uint32_t *tss, uint32_t lod_down, bool d16, bool vec)
{
    uint32_t base = MIN(tss[TSS_MAXMIPLEVEL], 15u);
    uint64_t key = (uint64_t)(tss[TSS_ADDRESSU] & 7) | (uint64_t)(tss[TSS_ADDRESSV] & 7) << 3 |
                   (uint64_t)(tss[TSS_MAGFILTER] & 7) << 6 |
                   (uint64_t)(tss[TSS_MINFILTER] & 7) << 9 |
                   (uint64_t)(tss[TSS_MIPFILTER] & 7) << 12 |
                   (uint64_t)(tss[TSS_ADDRESSW] & 7) << 15 | (uint64_t)base << 18 |
                   (uint64_t)tss[TSS_BORDERCOLOR] << 32;
    uint64_t key2 = tss[TSS_MIPMAPLODBIAS] | (uint64_t)lod_down << 32 | (uint64_t)d16 << 48;
    /* the anisotropy, the app's (changed in the in-game menu, #567) and the
     * game's own: samplers made at another level stay for the frames still
     * using them, these new beside them */
    const uint32_t own_aniso = (tss[TSS_MINFILTER] & 7) == 3 ? MIN(tss[TSS_MAXANISOTROPY], 31u) : 0;
    const int forced = vec ? 0 : hle_host_anisotropy();
    key2 |= (uint64_t)(forced & 31) << 49 | (uint64_t)own_aniso << 54;
    /* one per stage a draw: the index last found for the key's hash, before the
     * scan (a hint checked against the samplers, kept with them for the process) */
    static uint16_t hot[64];
    unsigned h = (unsigned)(((key ^ key2 * 0x9E3779B97F4A7C15ull) * 0xFF51AFD7ED558CCDull) >> 58);
    const uint64_t cur = hle_back_submits() + 1;
    uint32_t i = hot[h];
    if (i < g_dr.nsmp && g_dr.smp[i].key == key && g_dr.smp[i].key2 == key2) {
        g_dr.smp[i].used = cur;
        return i;
    }
    for (i = 0; i < g_dr.nsmp; i++) {
        if (g_dr.smp[i].key == key && g_dr.smp[i].key2 == key2) {
            hot[h] = (uint16_t)i;
            g_dr.smp[i].used = cur;
            return i;
        }
    }
    if (g_dr.nsmp >= HLE_MAX_SAMPLERS && !g_dr.nsmp_free) {
        /* Full: the one handed out longest ago goes, its index free once
         * the GPU is past the frames that used it, and till then the nearest
         * this draw can have. The Return of the King moves the LOD bias of
         * Helm's Deep's walls in steps of 1/256 (each a sampler of its own):
         * the table was full within minutes there, every state new after it
         * got sampler 0 whatever its addressing, and the walls' textures came
         * out clamped into stripes until a state load (a new process) emptied
         * the table (#619). */
        sampler_retire_lru(cur);
        i = sampler_nearest(key, key2);
        g_dr.smp[i].used = cur;
        return i;
    }
    uint32_t bc = tss[TSS_BORDERCOLOR];
    VkSamplerCustomBorderColorCreateInfoEXT cbc = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT,
        .customBorderColor.float32 = { ((bc >> 16) & 0xFF) / 255.0f, ((bc >> 8) & 0xFF) / 255.0f,
                                       (bc & 0xFF) / 255.0f, (bc >> 24) / 255.0f },
        .format = VK_FORMAT_UNDEFINED };
    if (d16) {
        /* A D16 shadow buffer's border is the depth its word's low 16 bits
         * give, not the colour's red: Cold Fear sets 0x0000FFFF (the far
         * depth, lit) on its D16 maps, and its receivers outside a light's
         * map were all in shadow (black blocks moving with the light). The
         * XDK's sample sets 0xFFFFFFFF, the same either way. D24S8 and the
         * float depths keep the colour until a title shows theirs. */
        const float dv = (float)(bc & 0xFFFFu) / 65535.0f;
        for (unsigned c = 0; c < 4; c++) {
            cbc.customBorderColor.float32[c] = dv;
        }
    }
    bool lin_mag = (tss[TSS_MAGFILTER] & 7) >= 2, lin_min = (tss[TSS_MINFILTER] & 7) >= 2;
    uint32_t mip = tss[TSS_MIPFILTER] & 7;
    /* MAXMIPLEVEL is the most detailed level used (the base level: mip
     * chains are built by sampling level n-1 into level n with mipmapping
     * off); the LOD bias is a float. */
    float bias;
    uint32_t bias_bits = (uint32_t)key2;
    memcpy(&bias, &bias_bits, 4);
    bias = isfinite(bias) ? MAX(MIN(bias, 15.0f), -15.0f) : 0.0f;
    bias -= lod_down / 16.0f;
    const float lim = g_hvk.caps.max_lod_bias;
    bias = MAX(MIN(bias, lim), -lim);
    int32_t lodb = 0;
    if (!g_hvk.caps.lod_bias) {
        lodb = MAX(MIN((int32_t)lrintf(bias * 16.0f), HLE_LODB_MAX), -HLE_LODB_MAX);
        bias = 0.0f;
    }
    /* Without format-less custom border colours for every sampler, or any:
     * the nearest of Vulkan's three */
    VkBorderColor border = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
    if (!g_hvk.caps.cbc_any) {
        const float *f = cbc.customBorderColor.float32;
        border = d16 ? (f[0] < 0.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE) :
                 f[3] < 0.5f ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK :
                 f[0] + f[1] + f[2] < 1.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK :
                                             VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    }
    /* anisotropic filtering: the game's own (an anisotropic min filter and
     * its MAXANISOTROPY) or the app's forced level, the higher; on filtered
     * mipmapped textures only (nearest ones keep their look) */
    float aniso = 0.0f;
    if (lin_min && mip && g_hvk.caps.aniso && g_hvk.caps.max_aniso >= 2.0f) {
        const float own = (tss[TSS_MINFILTER] & 7) == 3 ? (float)tss[TSS_MAXANISOTROPY] : 0.0f;
        aniso = MIN(MAX(own, (float)forced), g_hvk.caps.max_aniso);
    }
    {
        HLE_RUN_STATIC(unsigned, made, 0)
        HLE_RUN_STATIC(unsigned, with, 0)
        made++;
        with += aniso >= 2.0f;
        if (made == 4 || made == 16 || made == 64) {
            hle_log("xbased-hle-back", "samplers: %u of %u anisotropic (forced %dx, device max %.0f)", with, made,
                    hle_host_anisotropy(), g_hvk.caps.max_aniso);
        }
    }
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .pNext = g_hvk.caps.cbc_any ? &cbc : NULL,
        .anisotropyEnable = aniso >= 2.0f, .maxAnisotropy = aniso >= 2.0f ? aniso : 1.0f,
        .magFilter = lin_mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .minFilter = lin_min ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
        .mipmapMode = mip >= 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = addr_mode(tss[TSS_ADDRESSU]),
        .addressModeV = addr_mode(tss[TSS_ADDRESSV]),
        .addressModeW = addr_mode(tss[TSS_ADDRESSW]),
        .mipLodBias = bias, .minLod = (float)base,
        .maxLod = mip ? VK_LOD_CLAMP_NONE : base + 0.25f,
        .borderColor = border };
    VkSampler s;
    if (T.vkCreateSampler(g_hvk.dev, &sci, NULL, &s) != VK_SUCCESS) {
        return 0;
    }
    i = g_dr.nsmp_free ? g_dr.smp_free[--g_dr.nsmp_free] : g_dr.nsmp++;
    hot[h] = (uint16_t)i;
    g_dr.smp[i].key = key;
    g_dr.smp[i].key2 = key2;
    g_dr.smp[i].s = s;
    g_dr.smp[i].lodb = lodb;
    g_dr.smp[i].used = cur;
    if (g_hvk.caps.bindless) {          /* else the draws' sets take it from smp[] */
        VkDescriptorImageInfo ii = { .sampler = s };
        VkWriteDescriptorSet w = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_dr.set,
            .dstBinding = 1, .dstArrayElement = i, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &ii };
        T.vkUpdateDescriptorSets(g_hvk.dev, 1, &w, 0, NULL);
    }
    return i;
}

/* A stage's sampler, as pc.tex's top half has it: its index, and
 * HLE_SMP_BORDER_WHITE (bits 29-30 of pc.tex) where its border is a transparent white
 * the device can't make (no custom border colours, the Xbox Series' driver):
 * its sampler's transparent black border, and the shaders' bwhite (ff.h
 * HLE_BORDER_WHITE_GLSL) adds the white past the texture's edges, the alpha
 * kept. As opaque white instead (1.2.30.12) the alpha was 1 there too. */
#define HLE_SMP_BORDER_WHITE (HLE_TEX_BORDER_WHITE >> 16)   /* the convolution filters' field: not with one (MIN 7) */
static uint32_t sampler_index(const uint32_t *tss, uint32_t lod_down, bool d16, bool vec)
{
    const uint32_t i = sampler_index_of(tss, lod_down, d16, vec);
    const uint32_t bc = tss[TSS_BORDERCOLOR];
    const bool white = !g_hvk.caps.cbc_any && !d16 && (tss[TSS_MINFILTER] & 7) != 7 && (bc >> 24) < 0x80u && (bc & 0xFFFFFFu) == 0xFFFFFFu &&
                       (tss[TSS_ADDRESSU] & 7) == 4 && (tss[TSS_ADDRESSV] & 7) == 4;
    if (white) {
        static bool told;
        if (!told) {
            told = true;
            hle_log("xbased-hle-back", "samplers: a transparent white border, made in the shaders "
                    "(no custom border colours)");
        }
    }
    return i | (white ? HLE_SMP_BORDER_WHITE : 0);
}

/* ---- pipelines ----------------------------------------------------------------- */

static VkBlendFactor blend_factor(uint32_t f)
{
    switch (f) {
    case 0:      return VK_BLEND_FACTOR_ZERO;
    case 1:      return VK_BLEND_FACTOR_ONE;
    case 0x300:  return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x301:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302:  return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x303:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304:  return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x305:  return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306:  return VK_BLEND_FACTOR_DST_COLOR;
    case 0x307:  return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x308:  return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default:     return VK_BLEND_FACTOR_ONE;
    }
}

static VkBlendOp blend_op(uint32_t o)
{
    switch (o) {
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    default:     return VK_BLEND_OP_ADD;
    }
}

#if XBASED_DIAG
static _Thread_local bool t_uber;
/* XBASED_COLD=<text> (a build made to investigate): an OpSourceExtension of
 * its own in every shader, so the driver's cache holds none of them, and a log
 * line for each build, wait and skipped draw of the render thread with its
 * reason (cold_log): a first run's stalls, measured again and again. */
static const char *cold_text(void)
{
    static const char *v = (const char *)1;
    if (v == (const char *)1) {
        v = nc_devenv("XBASED_COLD");
    }
    /* (XBASED_COLD_UB=<text>: the interpreters' own, the same from run to run: they
     * warm, the title cold) */
    static const char *u = (const char *)1;
    if (u == (const char *)1) {
        u = nc_devenv("XBASED_COLD_UB");
    }
    return t_uber && u && *u ? u : v && *v ? v : NULL;
}

static uint32_t *cold_spv(uint32_t *spv, size_t *nw)
{
    const char *t = cold_text();
    if (!t || !spv) {
        return spv;
    }
    size_t at = 5;
    for (size_t i = 5; i < *nw;) {
        const uint32_t op = spv[i] & 0xFFFF, wc = spv[i] >> 16;
        if (!wc) {
            break;
        }
        at = i;
        if ((op >= 2 && op <= 7) || op == 330 || op == 71 || op == 72 || (op >= 19 && op <= 39)) {
            break;
        }
        i += wc;
    }
    char str[40] = { 0 };
    snprintf(str, sizeof(str), "xx%s", t);
    const size_t sw = strlen(str) / 4 + 1;
    uint32_t *n = g_new0(uint32_t, *nw + 1 + sw);
    memcpy(n, spv, at * 4);
    n[at] = (uint32_t)((1 + sw) << 16) | 4u;
    memcpy(&n[at + 1], str, strlen(str));
    memcpy(&n[at + 1 + sw], &spv[at], (*nw - at) * 4);
    g_free(spv);
    *nw += 1 + sw;
    return n;
}
#endif

/* src's shader module; cache_only: from the SPIR-V disk cache only (NULL
 * with *compile when glslang would compile it). Any thread. */
static VkShaderModule module(HleShaderStage stage, const char *src, bool cache_only,
                             bool *compile)
{
    size_t nw = 0;
    uint32_t *spv = cache_only ? hle_spirv_peek(stage, src, &nw) : hle_spirv_get(stage, src, &nw);
    if (!spv && cache_only) {
        *compile = true;
        return VK_NULL_HANDLE;
    }
    if (!spv) {
        hle_log("xbased-hle-pipe", "compile failed:\n%s", src);
        return VK_NULL_HANDLE;
    }
#if XBASED_DIAG
    spv = cold_spv(spv, &nw);
#endif
    VkShaderModule m = hle_vk_module(spv, nw);
    g_free(spv);
    return m;
}

/* ---- vertex programs -------------------------------------------------------------- */

static uint32_t prog_slot(uint64_t hash)
{
    return (uint32_t)(hash ^ hash >> 29 ^ hash >> 47) & (g_dr.prog_ixn - 1);
}

/* program hash, NULL when it wasn't sent */
static const DrawProg *prog_get(uint64_t hash)
{
    if (!g_dr.prog_ixn) {
        return NULL;
    }
    for (uint32_t i = prog_slot(hash); g_dr.prog_ix[i]; i = (i + 1) & (g_dr.prog_ixn - 1)) {
        const DrawProg *p = &g_dr.prog[g_dr.prog_ix[i] - 1];
        if (p->hash == hash) {
            return p;
        }
    }
    return NULL;
}

/* program k into the index */
static void prog_index(uint32_t k)
{
    uint32_t i = prog_slot(g_dr.prog[k].hash);
    while (g_dr.prog_ix[i]) {
        i = (i + 1) & (g_dr.prog_ixn - 1);
    }
    g_dr.prog_ix[i] = k + 1;
}

void hle_draw_cmd_vsh(const HleCmdVsh *c)
{
    if (prog_get(c->hash)) {
        return;
    }
    if (c->nslots > HLE_VSH_MAX_SLOTS) {
        hle_log("xbased-hle-pipe", "vertex program %016llx dropped (%u slots)", (unsigned long long)c->hash,
                c->nslots);
        return;
    }
    if (g_dr.nprog == g_dr.prog_cap) {
        g_dr.prog_cap = g_dr.prog_cap ? 2 * g_dr.prog_cap : 1024;
        g_dr.prog = g_renew(DrawProg, g_dr.prog, g_dr.prog_cap);
    }
    if (2 * (g_dr.nprog + 1) > g_dr.prog_ixn) {
        g_free(g_dr.prog_ix);
        g_dr.prog_ixn = g_dr.prog_ixn ? 2 * g_dr.prog_ixn : 2048;
        g_dr.prog_ix = g_new0(uint32_t, g_dr.prog_ixn);
        for (uint32_t k = 0; k < g_dr.nprog; k++) {
            prog_index(k);
        }
    }
    const uint32_t *tok = (const uint32_t *)(c + 1);
    DrawProg *p = &g_dr.prog[g_dr.nprog];
    p->hash = c->hash;
    p->nslots = c->nslots;
    p->back = !hle_ffhw_is(tok, c->nslots) && hle_vsh_writes_back(tok, c->nslots);
    p->tok = g_memdup2(c + 1, 16 * c->nslots);
    prog_index(g_dr.nprog++);
}

/* the program writes the faces' back colours (hle_vsh_writes_back) */
static bool prog_back(uint64_t hash)
{
    const DrawProg *p = prog_get(hash);
    return p && p->back;
}

static const uint32_t *prog_find(uint64_t hash, uint32_t *nslots)
{
    const DrawProg *p = prog_get(hash);
    if (!p) {
        return NULL;
    }
    *nslots = p->nslots;
    return p->tok;
}

/* Without VK_EXT_vertex_input_dynamic_state (caps.vids off): the draw's
 * vertex layout, built into its pipeline;
 * the strides stay dynamic (VERTEX_INPUT_BINDING_STRIDE) */
typedef struct ViKey {
    _Alignas(8) uint8_t nbind, nattr;
    uint8_t loc[HLE_DRAW_ATTRS], bind[HLE_DRAW_ATTRS];
    uint16_t off[HLE_DRAW_ATTRS];
    uint32_t fmt[HLE_DRAW_ATTRS];
} ViKey;

/* Without extended dynamic state (caps.eds1 / eds2 off: Vulkan 1.1 drivers):
 * the state the draws record elsewhere, built into their pipelines; a field
 * whose state is dynamic stays 0 */
typedef struct DsKey {
    /* eds1: */
    _Alignas(8) uint8_t topo, cull, ff, zt, zw, zop, stn;
    uint8_t sop[4];                     /* fail, pass, depth fail, compare */
    uint16_t stride[HLE_DRAW_MAX_BIND]; /* caps.vids off too */
    /* eds2: */
    uint8_t bias;
#ifdef XBASED_DOZEN
    /* Dozen: the stencil masks and depth offsets too. D3D12 keeps them in its
     * pipeline states, and with them dynamic Dozen made every state at the
     * draw that first used it, on the thread recording the frame: none of
     * them in the build threads or the start's prebuild, all of them again in
     * each run (Rayman 3 stopped for 100-500 ms at a time on the Series X,
     * its cache warm) */
    uint8_t smask, swmask;
    float zofs, zslope;
#endif
} DsKey;

/* PipeKey.wmask: past the colour write mask, the pipeline's draws sample their
 * own colour target (VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT) */
#define HLE_WMASK_LOOP 0x80000000u

typedef struct PipeKey {
    uint32_t was_vs[11];                /* 0 always: a vertex stage's key there was once, its
                                           place kept for the records made with it */
    HleFfPsKey ps;
    uint32_t blend_en, src, dst, op, wmask;     /* (op with the blending off: a logic operation, LOGIC_OP) */
    uint32_t cfmt, dfmt;
    uint32_t topo_class;                /* bits 0-7: points, lines, triangles; 8-9: a
                                           triangle's polygon mode (0 fill, 1 line, 2
                                           point); 16-24: a line's width in 1/8 pixel,
                                           a program's points' size (HleCmdDraw.psize) */
    uint64_t vsh;                       /* vertex program hash (a fixed-function draw's: its
                                           key's, shader/ffhw.h) */
    HleVshKey vk;
    uint32_t psh;                       /* 1 = register combiners (pk), else none pushed yet (ps) */
    HlePshKey pk;
    /* Last, 8-aligned: on a device with dynamic vertex input the key ends
     * before it (g_key_bytes), its bytes, hash and record as they were */
    ViKey vi;
    /* After it, 8-aligned: there only without extended dynamic state */
    DsKey ds;
} PipeKey;

/* The chip's logic operation in the blending's place (HLE_RS_NV_LOGICOP), GL's
 * number and so Vulkan's order: VK_LOGIC_OP_CLEAR 0x1500 .. VK_LOGIC_OP_SET */
#define LOGIC_OP(k) (!(k)->blend_en && ((k)->op & ~0xFu) == 0x1500u)

/* (topo_class) lines wider than a pixel made rectangles (line_quads) */
#define LINE_QUADS 0x400u

/* -1 for primitives drawn without points, else the points' size where a
 * program writes no oPts (1/8 pixels, 0 one pixel; vsh.h hle_vsh_glsl) */
static int pts(const PipeKey *k)
{
    return (k->topo_class & 0xFF) == 0 ? (int)(k->topo_class >> 16)
           : ((k->topo_class >> 8) & 3) == 2 ? 0 : -1;
}

/* The key's bytes hashed, compared and recorded: up to vi, up to ds (caps.vids
 * off), or all of it (caps.eds1 or eds2 off) */
static size_t g_key_bytes = offsetof(PipeKey, vi);

/* Pipeline key hash, a word at a time (the key is ~450 bytes, hashed on every
 * state change). */
static uint64_t key_hash(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint64_t h = 0xcbf29ce484222325ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, b + i, 8);
        h = (h ^ w) * 0x100000001b3ull;
        h ^= h >> 29;
    }
    for (; i < n; i++) {
        h = (h ^ b[i]) * 0x100000001b3ull;
    }
    return h;
}

/* Open-addressed index of g_dr.pipes by hash (entries: index + 1). */
#define PIPE_IDX 32768                  /* > HLE_MAX_PIPES, a power of two */
static uint16_t g_pipe_idx[PIPE_IDX];

static int pipe_lookup(uint64_t h)
{
    for (unsigned i = h & (PIPE_IDX - 1), n = 0; n < PIPE_IDX; i = (i + 1) & (PIPE_IDX - 1), n++) {
        unsigned e = g_pipe_idx[i];
        if (!e) {
            return -1;
        }
        if (g_dr.pipes[e - 1].hash == h) {
            return e - 1;
        }
    }
    return -1;
}

static void pipe_add(uint64_t h, VkPipeline p, uint8_t state)
{
    unsigned i = h & (PIPE_IDX - 1);
    while (g_pipe_idx[i]) {
        i = (i + 1) & (PIPE_IDX - 1);
    }
    g_dr.pipes[g_dr.npipes].hash = h;
    g_dr.pipes[g_dr.npipes].pipe = p;
    g_dr.pipes[g_dr.npipes].state = state;
    g_dr.pipes[g_dr.npipes].uslot = 0;
    g_dr.pipes[g_dr.npipes].unot = 0;
    g_pipe_idx[i] = (uint16_t)++g_dr.npipes;
}

static HlePbResult pipeline_build(const void *key, const uint32_t *tok, uint32_t nslots,
                                  bool cache_only, VkPipeline *out);

static bool g_pipe_last_ok;             /* pipeline(): the draw before's key and pipeline hold */

static void pipe_retire_full(HleRetireTab *t, void *ctx)
{
    (void)t;
    (void)ctx;
    hle_tl_wait(hle_tl_submitted());
    hle_retire_reap(&g_pipe_retire, hle_tl_completed(), pipe_gone, NULL);
}

/* The table full: every pipeline in it is let go (destroyed once the GPU is
 * past the work recorded with it), the ones the workers still build kept,
 * and the draws from here on have theirs made again as they come, out of the
 * driver's cache. A session kept every pipeline it made and dropped the
 * draws of the ones past the 8192nd for good: no game makes that many, but
 * a program that walks through the chip's states does (nxdk_pgraph_tests,
 * three quarters of the way through: every primitive after that missing). */
static void uber_slot_free(uint16_t us, uint64_t owner);

static void pipe_flush(void)
{
    unsigned keep = 0, let_go = 0;
    for (unsigned i = 0; i < g_dr.npipes; i++) {
        const HlePipe e = g_dr.pipes[i];
        if (e.state == PIPE_PENDING || e.state == PIPE_AHEAD || e.state == PIPE_UBER) {
            g_dr.pipes[keep++] = e;
            continue;
        }
        uber_slot_free(e.uslot, e.hash);
        if (e.pipe) {
            const HleRetired r = { .h = { H64(e.pipe) }, .after = HLE_RETIRE_PARKED };
            if (hle_retire_put(&g_pipe_retire, &r, pipe_retire_full, NULL)) {
                let_go++;
            }                           /* (no memory for its entry: kept, not destroyed) */
        }
    }
    memset(g_pipe_idx, 0, sizeof(g_pipe_idx));
    g_dr.npipes = 0;
    for (unsigned i = 0; i < keep; i++) {
        const HlePipe e = g_dr.pipes[i];
        pipe_add(e.hash, e.pipe, e.state);
        g_dr.pipes[g_dr.npipes - 1].uslot = e.uslot;
        memcpy(g_dr.pipes[g_dr.npipes - 1].upipe, e.upipe, sizeof(e.upipe));
    }
    g_pipe_last_ok = false;
    HLE_RUN_STATIC(unsigned, s_flushes, 0)
    if (s_flushes++ < 8) {
        hle_log("xbased-hle-pipe", "pipeline table full (%u): %u pipelines let go, %u being built "
                "kept (#%u; first 8 logged)", HLE_MAX_PIPES, let_go, keep, s_flushes);
    }
}

/* The workers' finished builds into their pending entries */
static void uber_slot_free(uint16_t us, uint64_t owner);

/* A worker's build into entry i (pending) */
static void pipe_done(int i, VkPipeline p, HlePbResult r)
{
    HlePipe *e = &g_dr.pipes[i];
    g_dr.async_built++;
    if (e->uslot) {                     /* (drawn by the interpreters meanwhile: uber_pending) */
        g_pipe_last_ok = false;
        if (r != HLE_PB_OK) {
            e->state = PIPE_UBER;       /* (its own failed: theirs it stays) */
            g_dr.pipe_fail++;
            if (p) {
                T.vkDestroyPipeline(g_hvk.dev, p, NULL);
            }
            return;
        }
        uber_slot_free(e->uslot, e->hash);
        e->uslot = 0;
    }
    e->pipe = r == HLE_PB_OK ? p : VK_NULL_HANDLE;
    e->state = PIPE_READY;
    if (r != HLE_PB_OK) {
        g_dr.pipe_fail++;
    }
}

/* Builds of keys the interpreters draw, held to the next frame: a frame draws
 * a key one way */
#define PIPE_HELD 64
static struct { uint64_t h; VkPipeline p; HlePbResult r; } g_held[PIPE_HELD];
static unsigned g_nheld;
static uint64_t g_held_swap;

static void pipe_collect(void)
{
    const uint64_t sw = hle_back_swap_count();
    if (g_nheld && sw != g_held_swap) {
        for (unsigned n = 0; n < g_nheld; n++) {
            const int i = pipe_lookup(g_held[n].h);
            if (i >= 0 && g_dr.pipes[i].state == PIPE_PENDING) {
                pipe_done(i, g_held[n].p, g_held[n].r);
            } else if (g_held[n].p) {
                T.vkDestroyPipeline(g_hvk.dev, g_held[n].p, NULL);
            }
        }
        g_nheld = 0;
    }
    uint64_t h;
    VkPipeline p;
    HlePbResult r;
    while (hle_pipe_take(&h, &p, &r)) {
        int i = pipe_lookup(h);
        if (i < 0 || g_dr.pipes[i].state != PIPE_PENDING) {
            if (p) {
                T.vkDestroyPipeline(g_hvk.dev, p, NULL);
            }
            continue;
        }
        if (g_dr.pipes[i].uslot && g_nheld < PIPE_HELD) {
            if (!g_nheld) {
                g_held_swap = sw;
            }
            g_held[g_nheld].h = h;
            g_held[g_nheld].p = p;
            g_held[g_nheld].r = r;
            g_nheld++;
            continue;
        }
        pipe_done(i, p, r);
    }
}

/* Hybrid with no interpreters (the Xbox's Dozen): the first draw of a new
 * pipeline has the look-ahead go through the draws published since
 * (ahead_maybe, dry_note), the frame's other new pipelines queued to the
 * workers beside it, and waits for them up to a frame of the game's in all
 * (hle_pbd_frame_us: 16.7 ms at 60 fps, 33.3 at 30; WAIT_MIN_US to
 * WAIT_MAX_US) before a draw is skipped as
 * asynchronous builds' are. On the Series X a build from nothing took 25 ms
 * at the median and 80 at the 75th percentile: sync waited for every one in
 * turn (3.6 s of a cold minute, many hitches), asynchronous builds skipped
 * them all (flickers), a fixed 10 ms drew a third of them. A draw a skip
 * would lose (its target not redrawn, or drawn first) waits whole. */
#define WAIT_MIN_US 8000
#define WAIT_MAX_US 34000

static struct {
    uint64_t frame;
    int64_t used;
} g_pw;

/* h's build (queued to the workers) waited for: within the frame's share,
 * or whole (must) */
static bool pipe_wait(uint64_t h, VkPipeline *p, bool must)
{
    if (!hle_pipe_wait_on()) {
        return false;
    }
    const int64_t t0 = g_get_monotonic_time();
    const uint64_t f = hle_back_swap_count();
    if (f != g_pw.frame) {
        g_pw.frame = f;
        g_pw.used = 0;
    }
    const int64_t share = MIN(MAX(hle_pbd_frame_us(), WAIT_MIN_US), WAIT_MAX_US);
    if (!must && g_pw.used >= share) {
        return false;
    }
    const uint32_t pa = hle_hitch_enter(HLE_ACT_COMPILE);
    const bool done = hle_pipe_wait(h, must ? INT64_MAX : t0 + share - g_pw.used);
    hle_hitch_leave(pa);
    const int64_t dt = g_get_monotonic_time() - t0;
    g_pw.used += dt;
    g_dr.wait_us += (uint64_t)dt;
    if (!done) {
        return false;
    }
    pipe_collect();
    const int i = pipe_lookup(h);
    if (i < 0 || g_dr.pipes[i].state != PIPE_READY) {
        return false;
    }
    g_dr.async_waited++;
    *p = g_dr.pipes[i].pipe;
    return true;
}

/* Asynchronous builds skip a draw only on a target drawn in the last
 * SKIP_FRAMES frames: a per-frame pass (the frame buffers, which alternate;
 * shadow and reflection passes) draws it again soon. On one drawn first, or
 * once (a texture baked at a level's load, Conker's lighting maps), a skip
 * would stay: its pipeline is built in place. */
#define SKIP_FRAMES 3

static void target_note(HleVkSurf *s)
{
    uint64_t f = hle_back_swap_count() + 1;     /* 0: never drawn */
    if (s && s->drawn_cur != f) {
        s->drawn_prev = s->drawn_cur;
        s->drawn_cur = f;
    }
}

static bool target_redrawn(const HleVkSurf *s)
{
    uint64_t f = hle_back_swap_count() + 1;
    return s && s->drawn_prev && f - s->drawn_prev <= SKIP_FRAMES;
}

static void ahead_maybe(void);
static int g_ah_work;                   /* jobs queued or being built (atomic) */
static int g_rt_build;                  /* the render thread builds in place (atomic) */

/* The interpreters (shader/uber.h, below): the draw's config slot when the
 * pipeline picked for it is theirs (-1 not), and whether the draw's vertex
 * input can be theirs (hle_draw_cmd_draw) */
static int g_ub_slot = -1;
static bool g_ub_draw_ok;
static bool g_ub_snap;                  /* theirs by the vertices' depths, not the pixels' (uber_use) */
static bool g_ub_whole;                 /* theirs built whole (g_ub.whole, with them on) */
static int uber_standin(const PipeKey *kf, uint64_t hf, const uint32_t *tok, uint32_t ns, bool force);
static VkPipeline uber_use(int i);
enum {                                  /* the meshes they draw (uber_mesh) */
    UB_MESH_BUILD = 1,                  /* a draw's own pipeline is being built: the next frame's passes too */
    UB_MESH_PIXEL = 2,                  /* its depths in the buffer are as its own shader gives them ... */
    UB_MESH_SNAP = 4,                   /* ... or by the vertices' cut (uber_pipes) */
    UB_MESH_FLAGS = 7,
};
static uint32_t uber_mesh(void);
static bool uber_join(int i, const PipeKey *kf, const uint32_t *tok, uint32_t ns);
static bool uber_pending(int i, const PipeKey *kf, const uint32_t *tok, uint32_t ns);

/* ---- the look-ahead -------------------------------------------------------------
 * A draw whose pipeline is new waits for it to be built (in place), and a
 * scene's first frame meets dozens:
 * Conker's 46 in one frame, 1.7 s of builds one after another. At each such
 * wait the records the front end has published since the last look are gone
 * through (back.c hle_back_ahead) with the state and target each draw will
 * have, the draws' keys taken in a dry run (hle_draw_cmd_draw stops before
 * its pipeline: g_dry), and the pipelines it would build in place built by
 * the threads below meanwhile, for their parts (gpl.c): the frame's builds
 * at once, the render thread linking parts that are there or waiting for one
 * being built rather than building it again. The front end goes on while the
 * render thread builds, so a burst's later draws come in during its first
 * builds (0.5 s for Conker's 46). A key guessed wrong (a texture not uploaded
 * yet, a target not made yet) only costs those threads' time. Without
 * libraries (no parts: the Xbox's Dozen) the threads build the pipelines
 * whole, and a draw waits for its own being built there rather than building
 * it again: on the Series X a new screen's first frame built them one after
 * another on the render thread, Rayman 3's nine new ones in 0.4 s. */
#define AHEAD_THREADS HLE_BUILD_THREADS_MAX
#define AHEAD_QUEUE   512
#define AHEAD_SEEN    16384             /* keys queued, a power of two */

/* A job: the pipeline's parts (gpl.c) for the draws to link; a key the
 * interpreters draw meanwhile, kept for its entry (h); one of the interpreters'
 * pipelines (h: g_ub's key) */
enum { AH_PARTS, AH_KEEP, AH_UBER, AH_FULL, AH_DROP };    /* AH_FULL: whole (no
                                                             * parts), AH_DROP:
                                                             * taken back */

typedef struct AheadJob {
    PipeKey key;
    uint32_t *tok;                      /* (a copy) */
    uint32_t nslots;
    uint8_t kind;
    uint64_t h;
    uint32_t run;                       /* g_ah.run[] as it was queued: another now, an orphan */
} AheadJob;

/* a kept build, for the render thread (ahead_collect); AH_KEEP's key and
 * program for the title's pipeline record (pipeasync.c), whose prebuild at the
 * next start had missed every shader the interpreters drew first (#537) */
typedef struct AheadDone {
    struct AheadDone *next;
    uint64_t h, vsh;
    VkPipeline p;
    uint8_t kind;
    PipeKey key;
    uint32_t *tok;                      /* (taken from the job) */
    uint32_t nslots;
} AheadDone;

static struct {
    bool started;
    HleMutex mu;
    HleCond cv;
    AheadJob q[AHEAD_QUEUE];
    unsigned qh, qn;
    uint64_t seen[AHEAD_SEEN];
    unsigned nseen;
    HleThread th[AHEAD_THREADS];
    uint64_t busy[AHEAD_THREADS];       /* AH_FULL: the key each thread builds (0 none) */
    HleCond cv_done;                    /* (one done: ahead_take) */
    AheadDone *done;
    int ndone;                          /* (atomic: the render thread's look) */
    /* the interpreters' warm-up (AH_UBER, built whole): taken only with the
     * queue above empty, by half the threads at most */
    AheadJob bq[AHEAD_QUEUE];
    unsigned bqh, bqn, bg_run, bg_max;
    unsigned nth;                       /* the threads (bg_max: all of them with no game drawing) */
    unsigned running;                   /* jobs being built */
    unsigned urunning;                  /* the interpreters' of those */
    uint32_t run[2];                    /* the runs ended: the draws' jobs', the interpreters' */
    bool hold;                          /* no job taken (the run's end) */
} g_ah;

/* (pipeasync.c, the workers) no new job while a frame waits for builds */
static bool ahead_yield(void)
{
    return __atomic_load_n(&g_ah_work, __ATOMIC_RELAXED) > 0 ||
           __atomic_load_n(&g_rt_build, __ATOMIC_RELAXED) > 0;
}
static _Thread_local bool t_ahead;      /* this thread builds ahead (for the log) */
/* pipeline_build: the interpreters' pipeline for the key's state (g_ub); t_have:
 * linked from their parts only where both are built (HLE_PB_COMPILE if not) */
static _Thread_local bool t_uber;
static _Thread_local bool t_have;
static bool ahead_push(const PipeKey *k, const uint32_t *tok, uint32_t ns, uint8_t kind, uint64_t h);

/* (g_ah.mu held) an interpreters' pipeline is queued */
static bool ahead_has_uber(void)
{
    for (unsigned i = 0; i < g_ah.qn; i++) {
        if (g_ah.q[(g_ah.qh + i) % AHEAD_QUEUE].kind == AH_UBER) {
            return true;
        }
    }
    return g_ah.bqn != 0;
}

static void *ahead_main(void *opaque)
{
    const unsigned me = (unsigned)(uintptr_t)opaque;
    t_ahead = true;
    /* below the emulation's threads, as the workers are: on a host of few
     * threads the look-ahead's builds took the CPU from the game (a 2-thread
     * Celeron, #309) */
    hle_pipe_lower_priority();
    hle_pipe_mark_worker();             /* (gpl.c: no side thread, the render thread's) */
    hle_mutex_lock(&g_ah.mu);
    for (;;) {
        while (g_ah.hold || (!g_ah.qn && !(g_ah.bqn && g_ah.bg_run < g_ah.bg_max))) {
            hle_cond_wait(&g_ah.cv, &g_ah.mu);
        }
        AheadJob *j = g_new(AheadJob, 1);
        const bool bg = !g_ah.qn;
        if (bg) {
            *j = g_ah.bq[g_ah.bqh];
            g_ah.bqh = (g_ah.bqh + 1) % AHEAD_QUEUE;
            g_ah.bqn--;
            if (j->kind == AH_DROP) {   /* (moved to the queue above: ahead_promote) */
                g_free(j);
                continue;
            }
            g_ah.bg_run++;
        } else {
            *j = g_ah.q[g_ah.qh];
            g_ah.qh = (g_ah.qh + 1) % AHEAD_QUEUE;
            g_ah.qn--;
        }
        if (j->kind == AH_DROP) {       /* (the render thread built it) */
            g_free(j->tok);
            g_free(j);
            __atomic_fetch_sub(&g_ah_work, 1, __ATOMIC_RELAXED);
            continue;
        }
        g_ah.busy[me] = j->kind == AH_FULL ? j->h : 0;
        const bool ub = j->kind == AH_UBER;
        g_ah.running++;
        g_ah.urunning += ub;
        hle_mutex_unlock(&g_ah.mu);
        VkPipeline p = VK_NULL_HANDLE;
        t_uber = j->kind == AH_UBER;
        if (pipeline_build(&j->key, j->tok, j->nslots, false, &p) != HLE_PB_OK) {
            p = VK_NULL_HANDLE;
        }
        t_uber = false;
        AheadDone *d = NULL;
        if (j->kind != AH_PARTS) {
            d = g_new0(AheadDone, 1);
            d->h = j->h;
            d->vsh = j->key.vsh;
            d->p = p;
            d->kind = j->kind;
            if ((j->kind == AH_KEEP || j->kind == AH_FULL) && p) {
                d->key = j->key;
                d->tok = j->tok;
                d->nslots = j->nslots;
                j->tok = NULL;
            }
        }
        hle_mutex_lock(&g_ah.mu);
        const bool orphan = j->run != g_ah.run[ub];
        if (d && !orphan) {
            d->next = g_ah.done;
            g_ah.done = d;
            __atomic_fetch_add(&g_ah.ndone, 1, __ATOMIC_RELEASE);
            d = NULL;
            p = VK_NULL_HANDLE;
        }
        g_ah.busy[me] = 0;
        g_ah.bg_run -= bg;
        g_ah.running--;
        g_ah.urunning -= ub;
        hle_cond_broadcast(&g_ah.cv_done);
        hle_mutex_unlock(&g_ah.mu);
        if (p) {                        /* (AH_PARTS: its parts stay, gpl.c; an orphan's) */
            T.vkDestroyPipeline(g_hvk.dev, p, NULL);
        }
        if (d) {
            g_free(d->tok);
            g_free(d);
        }
        if (orphan) {                   /* (its run is over: ahead_run_end) */
            hle_pcache_orphan_done();
        }
        g_free(j->tok);
        g_free(j);
        if (!bg) {
            __atomic_fetch_sub(&g_ah_work, 1, __ATOMIC_RELAXED);
        }
        hle_mutex_lock(&g_ah.mu);
        if (ub && !g_ah.urunning && !ahead_has_uber()) {
            /* the interpreters' last: their cache written for the next start */
            hle_mutex_unlock(&g_ah.mu);
            hle_pcache_own_save();
            hle_mutex_lock(&g_ah.mu);
        }
    }
    return NULL;
}

/* (render thread) h not queued before: marked */
static bool ahead_first(uint64_t h)
{
    const uint64_t v = h ? h : 1;
    for (unsigned i = (unsigned)(v ^ (v >> 31)) & (AHEAD_SEEN - 1), n = 0; n < AHEAD_SEEN;
         i = (i + 1) & (AHEAD_SEEN - 1), n++) {
        if (g_ah.seen[i] == v) {
            return false;
        }
        if (!g_ah.seen[i]) {
            if (g_ah.nseen >= AHEAD_SEEN * 3 / 4) {
                return false;           /* (full: no more ahead this session) */
            }
            g_ah.seen[i] = v;
            g_ah.nseen++;
            return true;
        }
    }
    return false;
}

/* (render thread, a dry run) the pipeline the draw of key k would build in
 * place, to the look-ahead's threads */
static void dry_note(const PipeKey *k)
{
    const PipeKey *want = k;
    const uint64_t h = key_hash(want, g_key_bytes);
    if (pipe_lookup(h) >= 0) {
        return;                         /* (made) */
    }
    uint32_t ns = 0;
    const uint32_t *tok = prog_find(want->vsh, &ns);
    if (!tok) {
        return;
    }
    if (hle_pipe_wait_on()) {
        /* (the workers build it beside the draw waiting: pipe_wait) */
        if (g_dr.npipes < HLE_MAX_PIPES && hle_pipe_queue(h, want, want->vsh, tok, ns)) {
            pipe_add(h, VK_NULL_HANDLE, PIPE_PENDING);
            g_dr.async_queued++;
        }
        return;
    }
    if (!ahead_first(h)) {
        return;
    }
    ahead_push(want, tok, ns, hle_gpl_on() ? AH_PARTS : AH_FULL, h);
}

/* (render thread) the pipeline of key h from the look-ahead's threads, waited
 * for while one builds it; false if none has it (a job still queued taken
 * back: the caller builds it) */
static bool ahead_take(uint64_t h, VkPipeline *p)
{
    if (!g_ah.started || hle_gpl_on()) {
        return false;
    }
    bool got = false;
    hle_mutex_lock(&g_ah.mu);
    for (;;) {
        for (AheadDone **pd = &g_ah.done; *pd; pd = &(*pd)->next) {
            AheadDone *d = *pd;
            if (d->kind == AH_FULL && d->h == h) {
                *pd = d->next;
                *p = d->p;
                g_free(d->tok);
                g_free(d);
                got = true;
                break;
            }
        }
        bool busy = false;
        for (unsigned i = 0; i < AHEAD_THREADS && !got; i++) {
            busy |= g_ah.busy[i] == h;
        }
        if (got || !busy) {
            break;
        }
        hle_cond_wait(&g_ah.cv_done, &g_ah.mu);
    }
    if (!got) {
        for (unsigned i = 0; i < g_ah.qn; i++) {
            AheadJob *j = &g_ah.q[(g_ah.qh + i) % AHEAD_QUEUE];
            if (j->h == h && j->kind == AH_FULL) {
                j->kind = AH_DROP;
            }
        }
    }
    hle_mutex_unlock(&g_ah.mu);
    return got;
}

static void ahead_start(void)
{
    if (g_ah.started) {
        return;
    }
    hle_mutex_init(&g_ah.mu);
    hle_cond_init(&g_ah.cv);
    hle_cond_init(&g_ah.cv_done);
    /* the builders' count while the game runs (pipeasync.c), one at least
     * (a 2-thread host's, #309) */
    const unsigned na = hle_pipe_build_threads(true, 1);
    /* (the Xbox's compiler takes one shader after another: six at once were done
     * together after 6 s, two have the first in 2; a phone's memory and heat) */
#ifdef XBASED_DOZEN
    g_ah.nth = MIN(na, 2u);
#elif defined(__ANDROID__)
    g_ah.nth = MAX(na / 2, 1u);
#else
    g_ah.nth = na;
#endif
    g_ah.bg_max = g_ah.nth;
#if XBASED_DIAG
    if (nc_devenv("XBASED_COLD_BG")) {     /* (the warm-up's threads) */
        g_ah.nth = g_ah.bg_max = (unsigned)MAX(atoi(nc_devenv("XBASED_COLD_BG")), 1);
    }
#endif
    hle_log("xbased-hle-pipe", "look-ahead: %u threads", na);
    for (unsigned i = 0; i < na; i++) {
        hle_thread_create(&g_ah.th[i], "hle.ahead", ahead_main, (void *)(uintptr_t)i, HLE_THREAD_DETACHED);
    }
    /* (the workers make way for the look-ahead's builds of a frame's parts;
     * with the interpreters built whole the workers build the draws' own) */
    if (!g_ub_whole) {
        hle_pipe_set_yield(ahead_yield);
    }
    g_ah.started = true;
}

/* The warm-up on every thread while no game draws, on half of them when one does */
static void ahead_game(bool on)
{
    if (!g_ah.started) {
        return;
    }
    hle_mutex_lock(&g_ah.mu);
    g_ah.bg_max = on ? MAX(g_ah.nth / 2, 1u) : g_ah.nth;
    hle_cond_broadcast(&g_ah.cv);
    hle_mutex_unlock(&g_ah.mu);
}

/* An interpreters' pipeline (AH_UBER) to the warm-up's queue */
static bool ahead_push_bg(const PipeKey *k, uint64_t h)
{
    ahead_start();
    bool ok = false;
    hle_mutex_lock(&g_ah.mu);
    if (g_ah.bqn < AHEAD_QUEUE) {
        AheadJob *j = &g_ah.bq[(g_ah.bqh + g_ah.bqn) % AHEAD_QUEUE];
        j->key = *k;
        j->tok = NULL;
        j->nslots = 0;
        j->kind = AH_UBER;
        j->h = h;
        j->run = g_ah.run[1];
        g_ah.bqn++;
        hle_cond_signal(&g_ah.cv);
        ok = true;
    }
    hle_mutex_unlock(&g_ah.mu);
    return ok;
}

/* (render thread) the warm-up's job for h, not started, moved ahead of the
 * warm-up: a draw wants it now */
static void ahead_promote(uint64_t h)
{
    hle_mutex_lock(&g_ah.mu);
    for (unsigned n = 0; n < g_ah.bqn; n++) {
        AheadJob *b = &g_ah.bq[(g_ah.bqh + n) % AHEAD_QUEUE];
        if (b->kind == AH_UBER && b->h == h && g_ah.qn < AHEAD_QUEUE) {
            g_ah.q[(g_ah.qh + g_ah.qn) % AHEAD_QUEUE] = *b;
            g_ah.qn++;
            b->kind = AH_DROP;
            __atomic_fetch_add(&g_ah_work, 1, __ATOMIC_RELAXED);
            hle_cond_signal(&g_ah.cv);
            break;
        }
    }
    hle_mutex_unlock(&g_ah.mu);
}

/* (render thread) a job to the look-ahead's threads (started at the first);
 * false when the queue is full */
static bool ahead_push(const PipeKey *k, const uint32_t *tok, uint32_t ns, uint8_t kind, uint64_t h)
{
    ahead_start();
    bool ok = false;
    hle_mutex_lock(&g_ah.mu);
    if (g_ah.qn < AHEAD_QUEUE) {
        AheadJob *j = &g_ah.q[(g_ah.qh + g_ah.qn) % AHEAD_QUEUE];
        j->key = *k;
        j->tok = tok ? g_memdup2(tok, 16 * ns) : NULL;
        j->nslots = ns;
        j->kind = kind;
        j->h = h;
        j->run = g_ah.run[kind == AH_UBER];
        g_ah.qn++;
        __atomic_fetch_add(&g_ah_work, 1, __ATOMIC_RELAXED);
        hle_cond_signal(&g_ah.cv);
        ok = true;
    }
    hle_mutex_unlock(&g_ah.mu);
    return ok;
}

static HleCmdState g_ah_st;             /* the render thread's state, kept across a look-ahead */
static HleCmdState g_ah_fut;            /* the state where the last one stopped (resumed there) */
static bool g_ah_st_valid, g_ah_fut_valid;

void hle_draw_ahead_begin(bool resume)
{
    g_ah_st = g_dr.st;
    g_ah_st_valid = g_dr.st_valid;
    if (resume) {
        g_dr.st = g_ah_fut;
        g_dr.st_valid = g_ah_fut_valid;
    } else {
        g_ah_tex.n = g_ah_tex.next = 0;
    }
}

void hle_draw_ahead_tex(const HleCmdTex *c)
{
    TexFmt tf;
    if (!g_dr.ready || !tex_format(c->xfmt, &tf) || (c->faces != 1 && c->faces != 6)) {
        return;
    }
    HleVkTex *t = NULL;
    for (unsigned i = 0; i < g_ah_tex.n && !t; i++) {
        if (g_ah_tex.t[i].id == c->id) {
            t = &g_ah_tex.t[i];
        }
    }
    if (!t) {
        if (g_ah_tex.n < AHEAD_TEX) {
            t = &g_ah_tex.t[g_ah_tex.n++];
        } else {
            t = &g_ah_tex.t[g_ah_tex.next];
            g_ah_tex.next = (g_ah_tex.next + 1) % AHEAD_TEX;
        }
    }
    /* (what hle_draw_cmd_tex makes of it, as a draw's key reads it) */
    const uint32_t cd = c->faces == 1 && c->d > 1 ? c->d : 1;
    *t = (HleVkTex){ .id = c->id, .xfmt = c->xfmt, .w = c->w, .h = c->h, .d = cd,
                     .levels = c->levels, .faces = c->faces, .fmt = tf.fmt, .vol = cd > 1 };
    t->linear = (hle_fmt_info(c->xfmt)->flags & HLE_FI_LIN) != 0;
}

void hle_draw_ahead_end(void)
{
    g_ah_fut = g_dr.st;
    g_ah_fut_valid = g_dr.st_valid;
    g_dr.st = g_ah_st;
    g_dr.st_valid = g_ah_st_valid;
}

void hle_draw_dry(const HleCmdDraw *c, uint32_t rt_id, uint32_t ds_id, const HleCmdViewport *vpc)
{
    g_dry = true;
    hle_draw_cmd_draw(c, VK_NULL_HANDLE, rt_id, ds_id, vpc);
    g_dry = false;
}

/* (render thread) a draw is about to wait for a pipeline built in place: the
 * records the front end has published since the last look (XBASED_HLE_AHEAD=0:
 * never). The front end goes on while the render thread builds: a burst's
 * later draws come in during its first builds. */
static void ahead_maybe(void)
{
    HLE_RUN_STATIC(int, on, -1)
    if (on < 0) {
        const char *e = nc_devenv("XBASED_HLE_AHEAD");
        on = !(e && *e && atoi(e) == 0);   /* (parts to build, gpl.c, or whole ones) */
    }
    if (on && !g_dry) {
        hle_back_ahead();
    }
}

/* ---- the interpreters (shader/uber.h) ---------------------------------------------
 * A key the vertex program interpreter and the combiner interpreter cover draws
 * by their pipeline while its own is built by the look-ahead's threads: the
 * frame does not wait for it (XBASED_HLE_UBER=1), and its own takes over once
 * it is there (ahead_collect). Their pipeline is one per raster,
 * blend and format state (g_ub.pipes), the key's own vertex program and pixel
 * stage in a config the two stages read (a slot of g_ub.buf, set g_ub.set,
 * after the draws' layout's: a layout of their own, compatible with the
 * draws' for every set before it). XBASED_HLE_UBER=2: every draw they cover
 * by them (their pictures and their cost, for the tests). */
#define UB_SLOTS 4096
#define UB_PIPES 512
enum { UB_FREE, UB_BUILDING, UB_READY, UB_FAILED };

typedef struct UbPipe {
    uint64_t key;
    VkPipeline p;
    uint8_t state;
    uint8_t bg;                         /* queued behind the look-ahead's own work (warm-up) */
    uint64_t stk;                       /* built whole: its stages' key (uber_key) */
} UbPipe;

/* Built whole (no pipeline libraries), an interpreters' pipeline costs its
 * stages' compiles the first time a stage is compiled, and next to nothing
 * after: on the Series X 1.7 s for the first, 0.2 to 0.4 ms for the same
 * stages in another depth, stencil, cull, topology, write mask or blend
 * factors; compiled again with blending on or off, another target or pixel
 * form (0.8 to 2 s), the same on a PC under Dozen (0.9 ms). The driver makes
 * the two stages together: a pixel stage compiled beside one vertex stage was
 * compiled again beside another, 1 to 2 s of a draw. The stages compiled are
 * kept by one key: a state whose stages are there is made at its draw, as
 * Dolphin's ubershaders are, the others by the look-ahead's threads. */
#define UB_STAGES 1024                  /* a power of two */

/* The formats of most draws' targets */
#define UB_CFMT ((uint32_t)VK_FORMAT_B8G8R8A8_UNORM)
#define UB_DFMT ((uint32_t)(g_hvk.caps.d24s8 ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT))
enum { UB_STAGE_NONE, UB_STAGE_BUILDING, UB_STAGE_WARM };

static struct {
    int mode;                           /* 0 off, 1 the hybrid, 2 every draw they can */
    bool on;
    uint32_t set;                       /* the config's set */
    VkDescriptorSetLayout dsl;
    VkDescriptorPool pool;
    VkDescriptorSet ds;
    VkPipelineLayout layout;
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *map;
    uint32_t stride;                    /* a slot's bytes */
    char *vsrc, *fsrc[HLE_UBER_DEPTHS][HLE_UBER_FORMS];     /* their texts */
    uint64_t sused[UB_SLOTS];           /* the swap a slot was last drawn in, + 1 (0 never) */
    uint64_t sown[UB_SLOTS];            /* the entry (hash) whose config it holds */
    uint8_t slive[UB_SLOTS];            /* held by an entry (PIPE_AHEAD, PIPE_UBER) */
    uint64_t swap;                      /* the frame the look-ahead's builds were last taken in */
    unsigned scur;
    UbPipe pipes[UB_PIPES];
    unsigned npipes;
    struct UbFmt { uint32_t c, d; bool two_d; } fmt[8]; /* the target formats built ahead (uber_forms), the
                                                 * 2D draws' form too */
    unsigned nfmt;
    bool whole;                         /* built whole: no pipeline libraries (uber_init) */
    bool pull;                          /* whole, the layout the pipeline's: their vertex stage
                                           reads the arrays itself (uber.h), one for every layout */
    VkBufferView arr;                   /* (the upload arena's words) */
    uint32_t unit;                      /* the bytes the arrays' places are counted in (uber.h) */
    bool dyn;                           /* whole, the draws' blending, write mask, depth clamp,
                                           polygon mode and line width set in the command buffer
                                           (HleCaps.eds3_ub): a dozen pipelines for every draw */
    bool sync_slow;                     /* a state made at its draw took long: none made there since */
    struct { uint64_t k, by; uint8_t st, bg; } stage[UB_STAGES];   /* stage keys compiled (built whole):
                                                                       by, the pipeline compiling it (bg:
                                                                       the warm-up's) */
    unsigned nstage;
} g_ub;

/* (built whole) stage key k's state, added (UB_STAGE_NONE) where add */
static int ub_stage_at(uint64_t k, bool add)
{
    const uint64_t v = k ? k : 1;
    for (unsigned i = (unsigned)(v ^ (v >> 31)) & (UB_STAGES - 1), n = 0; n < UB_STAGES;
         i = (i + 1) & (UB_STAGES - 1), n++) {
        if (g_ub.stage[i].k == v) {
            return (int)i;
        }
        if (!g_ub.stage[i].k) {
            if (!add || g_ub.nstage >= UB_STAGES * 3 / 4) {
                return -1;
            }
            g_ub.stage[i].k = v;
            g_ub.nstage++;
            return (int)i;
        }
    }
    return -1;
}

static uint8_t *ub_stage(uint64_t k, bool add)
{
    const int i = ub_stage_at(k, add);
    return i >= 0 ? &g_ub.stage[i].st : NULL;
}

/* stage k being compiled by pipeline h's build */
static void ub_stage_building(uint64_t k, uint64_t h, bool bg)
{
    const int i = ub_stage_at(k, true);
    if (i >= 0 && g_ub.stage[i].st == UB_STAGE_NONE) {
        g_ub.stage[i].st = UB_STAGE_BUILDING;
        g_ub.stage[i].by = h;
        g_ub.stage[i].bg = bg;
    }
}

static void ub_stage_set(uint64_t k, uint8_t st)
{
    uint8_t *p = ub_stage(k, true);
    if (p && *p < st) {
        *p = st;
    }
}

static bool ub_stage_warm(uint64_t k)
{
    const uint8_t *p = ub_stage(k, false);
    return p && *p == UB_STAGE_WARM;
}

/* (init, after the draws' layout) their set, buffer and layout, and their texts */
/* The draws' layout's sets and push constants (hle_draw_init), for the
 * interpreters' own layout: made at the first run that has them on */
static struct {
    VkDescriptorSetLayout sets[4];
    uint32_t nsets, npr;
    VkPushConstantRange pr;
    int made;                           /* uber_make's: -1 not tried yet */
} g_ub_base = { .made = -1 };

static void uber_init(const VkDescriptorSetLayout *sets, uint32_t nsets, const VkPushConstantRange *pr,
                      uint32_t npr)
{
    memcpy(g_ub_base.sets, sets, nsets * sizeof(sets[0]));
    g_ub_base.nsets = nsets;
    g_ub_base.npr = npr;
    if (npr) {
        g_ub_base.pr = *pr;
    }
}

/* Their device objects and texts, once a process (kept from run to run on
 * purpose: the device's, the same for every title): 0 the objects failed,
 * 1 the texts, 2 made. */
static int uber_make(void)
{
    const uint32_t nsets = g_ub_base.nsets;
    const VkDescriptorSetLayoutBinding b[2] = {
        { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
          NULL },
        { 1, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL } };
    VkDescriptorSetLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = g_ub.pull ? 2 : 1,
        .pBindings = b };
    const VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1 },
                                         { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1 } };
    VkDescriptorPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = g_ub.pull ? 2 : 1,
        .pPoolSizes = ps };
    if (T.vkCreateDescriptorSetLayout(g_hvk.dev, &lci, NULL, &g_ub.dsl) != VK_SUCCESS ||
        T.vkCreateDescriptorPool(g_hvk.dev, &pci, NULL, &g_ub.pool) != VK_SUCCESS) {
        return 0;
    }
    VkDescriptorSetLayout all[8];
    memcpy(all, g_ub_base.sets, nsets * sizeof(all[0]));
    all[nsets] = g_ub.dsl;
    VkPipelineLayoutCreateInfo pli = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = nsets + 1, .pSetLayouts = all,
        .pushConstantRangeCount = g_ub_base.npr, .pPushConstantRanges = &g_ub_base.pr };
    VkDescriptorSetAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = g_ub.pool, .descriptorSetCount = 1, .pSetLayouts = &g_ub.dsl };
    const uint32_t al = MAX((uint32_t)g_hvk.props.limits.minUniformBufferOffsetAlignment, 16u);
    g_ub.stride = (HLE_UBER_BYTES + al - 1) / al * al;
    const VkDeviceSize size = (VkDeviceSize)UB_SLOTS * g_ub.stride;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
        .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    if (T.vkCreatePipelineLayout(g_hvk.dev, &pli, NULL, &g_ub.layout) != VK_SUCCESS ||
        T.vkAllocateDescriptorSets(g_hvk.dev, &ai, &g_ub.ds) != VK_SUCCESS ||
        T.vkCreateBuffer(g_hvk.dev, &bci, NULL, &g_ub.buf) != VK_SUCCESS) {
        return 0;
    }
    VkMemoryRequirements req;
    T.vkGetBufferMemoryRequirements(g_hvk.dev, g_ub.buf, &req);
    VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int mt = hle_vk_memtype(req.memoryTypeBits, hv | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (mt < 0) {
        mt = hle_vk_memtype(req.memoryTypeBits, hv, 0);
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = (uint32_t)mt };
    if (mt < 0 || T.vkAllocateMemory(g_hvk.dev, &mai, NULL, &g_ub.mem) != VK_SUCCESS) {
        return 0;
    }
    T.vkBindBufferMemory(g_hvk.dev, g_ub.buf, g_ub.mem, 0);
    T.vkMapMemory(g_hvk.dev, g_ub.mem, 0, size, 0, (void **)&g_ub.map);
    VkDescriptorBufferInfo bi = { g_ub.buf, 0, HLE_UBER_BYTES };
    VkWriteDescriptorSet w = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_ub.ds, .dstBinding = 0,
        .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi };
    T.vkUpdateDescriptorSets(g_hvk.dev, 1, &w, 0, NULL);
    if (g_ub.pull) {
        const VkBufferViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = g_harena.buf, .format = VK_FORMAT_R32_UINT,
            .range = VK_WHOLE_SIZE };
        if (T.vkCreateBufferView(g_hvk.dev, &vci, NULL, &g_ub.arr) != VK_SUCCESS) {
            return 0;
        }
        const VkWriteDescriptorSet wa = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = g_ub.ds, .dstBinding = 1,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
            .pTexelBufferView = &g_ub.arr };
        T.vkUpdateDescriptorSets(g_hvk.dev, 1, &wa, 0, NULL);
    }
    enum { SRC = 65536 };
    g_ub.set = nsets;
    g_ub.vsrc = g_malloc(SRC);
    bool ok = g_ub.map && hle_uber_vs_glsl(g_ub.vsrc, SRC, g_ub.set, g_ub.pull ? g_ub.unit : 0);
    for (unsigned d = 0; d < HLE_UBER_DEPTHS; d++) {
        for (unsigned f = 0; f < HLE_UBER_FORMS; f++) {
            g_ub.fsrc[d][f] = g_malloc(SRC);
            ok = ok && hle_uber_fs_glsl(g_ub.fsrc[d][f], SRC, g_ub.set, d, f);
        }
    }
    return ok ? 2 : 1;
}

/* XBASED_HLE_UBER, else the ini's debug.interpreters (#794), over the setting:
 * 0 off, 1 the hybrid, 2 every draw they cover; -1 neither */
static int uber_debug(void)
{
    const char *e = nc_devenv("XBASED_HLE_UBER");
    if (!(e && *e)) {
        e = nc_debug_get("interpreters");
    }
    return e && *e ? atoi(e) : -1;
}

/* A driver that builds a pipeline after another (HLE_QUIRK_NO_INTERP), or a
 * phone's that would build the interpreters whole, one for each state the
 * draws have: seconds of its cores and heat for a shader that draws a few
 * frames. New shaders are left out until they're built instead
 * (g_ub.whole and g_ub.dyn set) */
static bool uber_phone_off(void)
{
#ifdef __ANDROID__
    const bool whole = g_ub.whole && !g_ub.dyn;
#else
    const bool whole = false;
#endif
    return uber_debug() < 0 && (whole || hle_quirk(HLE_QUIRK_NO_INTERP));
}

/* The interpreters' objects, texts and how theirs are built, once a process:
 * at the app's start (hle_draw_warm), else at the first run that has them
 * on. False where the host can't have them. */
static bool uber_setup(void)
{
    if (g_ub_base.made >= 0) {
        return g_ub_base.made == 2;
    }
    g_ub_base.made = 0;
    if (g_ub_base.nsets + 1 > g_hvk.props.limits.maxBoundDescriptorSets) {
        hle_log("xbased-hle-pipe", "interpreter pipelines: off (the device's sets: %u): new shaders built "
                "asynchronously", g_hvk.props.limits.maxBoundDescriptorSets);
        return false;
    }
    /* An Xbox app of Dev Home's App type may use 1 GB, not a Game's 5: the
     * interpreters built whole, a few at once on the look-ahead's threads, took
     * the console's shader compiler past it at a game's first frames, and it
     * crashed (#655: with 1 GB of the 5 left, Buffy at 1x went to the limit
     * and crashed in XBSC_XS.dll as the reporter's games did; without them it
     * stayed 150 MB under it, as 1.2.33 did). Off there: new shaders built
     * asynchronously. */
    const unsigned long long lim = hle_host_mem_limit();
    if (lim && lim < (2048ull << 20) && uber_debug() < 0) {
        hle_log("xbased-hle-pipe", "interpreter pipelines: off (the app may use %llu MiB): new shaders built "
                "asynchronously", lim >> 20);
        return false;
    }
    /* Without pipeline libraries (AMD's Windows driver, #307; the Xbox's Dozen)
     * theirs are built whole, a pipeline for each state the draws have where
     * that state is built into the pipeline (no dynamic vertex input: the
     * layout; no extended dynamic state: depth, stencil, culling, topology),
     * their textures in the draw set's fixed places without descriptor
     * indexing (hle_glsl_fixed_slots). The draws' own pipelines are then built
     * by the workers (hle_pipe_whole_interpreters). */
    g_ub.whole = !hle_gpl_on();
    /* The vertex layout built into the pipelines: theirs read the arrays, one
     * vertex stage for every layout a title has (uber.h) */
    const char *pe = nc_devenv("XBASED_HLE_UBPULL");
    g_ub.pull = g_ub.whole && !g_hvk.caps.vids && !(pe && *pe && atoi(pe) == 0) &&
                g_hvk.props.limits.maxTexelBufferElements >= g_harena.alloc.size / 4;
    g_ub.unit = g_harena.alloc.size <= 64u << 20 ? 2 : 4;
    /* With all of a draw's state dynamic theirs are a dozen for any title, by
     * their texts and the target's formats, built before its first draw
     * (uber_forms): on AMD's driver each new blend state compiled both
     * stages again, 100 to 300 ms the draws were skipped or waited for. */
    const char *dy = nc_devenv("XBASED_HLE_UBDYN");
    g_ub.dyn = g_ub.whole && g_hvk.caps.eds3_ub && (g_hvk.caps.vids || g_ub.pull) &&
               !(dy && *dy && atoi(dy) == 0);
    if (uber_phone_off()) {
        hle_log("xbased-hle-pipe", "interpreter pipelines: off (%s): new shaders built asynchronously",
                hle_quirk(HLE_QUIRK_NO_INTERP) ? "the driver builds one after another" : "they'd be built whole");
        return false;
    }
    g_ub_base.made = uber_make();
    if (g_ub_base.made != 2) {
        hle_log("xbased-hle-pipe", "interpreter pipelines: off (%s)", g_ub_base.made ? "texts" : "objects");
        return false;
    }
    uint64_t key = key_hash(g_ub.vsrc, strlen(g_ub.vsrc));
    for (unsigned d = 0; d < HLE_UBER_DEPTHS; d++) {
        for (unsigned f = 0; f < HLE_UBER_FORMS; f++) {
            key = key * 31 ^ key_hash(g_ub.fsrc[d][f], strlen(g_ub.fsrc[d][f]));
        }
    }
    hle_pcache_own_open(key);
    hle_log("xbased-hle-pipe", "interpreter pipelines: set %u, %u slots of %u bytes%s", g_ub.set, UB_SLOTS,
            g_ub.stride, g_ub.dyn ? ", built whole, every state dynamic" : g_ub.pull ? ", built whole, any vertex layout" :
            g_ub.whole ? ", built whole" : "");
    return true;
}

/* A run's start (hle_draw_title): the interpreters on or off for it, as the
 * settings and the debug switches say now */
static void uber_title(void)
{
    g_ub.on = false;
    g_ub_whole = false;
    const int dbg = uber_debug();
    g_ub.mode = dbg >= 0 ? dbg : hle_pipe_hybrid() && !hle_pipe_async() ? 1 : 0;
    if (!g_ub.mode) {
        return;
    }
    if (!uber_setup()) {
        hle_pipe_no_interpreters();
        if (uber_phone_off()) {
            hle_pipe_no_waits();
        }
        g_ub.mode = 0;
        return;
    }
    g_ub.on = true;
    if (g_ub.whole) {
        g_ub_whole = true;
        hle_pipe_whole_interpreters();
    }
    hle_log("xbased-hle-pipe", "interpreter pipelines: on (%s)",
            g_ub.mode == 2 ? "every draw they cover" : "while new shaders build");
}

static VkFormat vfmt(VkFormat f, VkFormat wide);

/* A format the interpreters' vertex stage reads as floats (its inputs are vec4):
 * the integer ones scaled; VK_FORMAT_UNDEFINED where the device has none */
static VkFormat uber_vfmt(VkFormat f)
{
    VkFormat r;
    switch (f) {
    case VK_FORMAT_R16_SINT: r = VK_FORMAT_R16_SSCALED; break;
    case VK_FORMAT_R16G16_SINT: r = VK_FORMAT_R16G16_SSCALED; break;
    case VK_FORMAT_R16G16B16_SINT: r = VK_FORMAT_R16G16B16_SSCALED; break;
    case VK_FORMAT_R16G16B16A16_SINT: r = VK_FORMAT_R16G16B16A16_SSCALED; break;
    case VK_FORMAT_R16G16_UINT: r = VK_FORMAT_R16G16_USCALED; break;
    default: return f;
    }
    return vfmt(r, VK_FORMAT_UNDEFINED);
}

/* An integer format the device can't scale (D3D12 has no scaled formats):
 * where the layout is the pipeline's (no dynamic vertex input) its location is
 * read as integers, the vertex stage's text typed for it (uber_typed_vin);
 * 1 signed, 2 unsigned, else 0 */
static unsigned uber_int_class(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16B16_SINT:
    case VK_FORMAT_R16G16B16A16_SINT:
        return 1;
    case VK_FORMAT_R16G16_UINT:
        return 2;
    default:
        return 0;
    }
}

/* uber_vfmt's, or the integer format itself where the layout is the
 * pipeline's and the device can't scale it */
static VkFormat uber_vfmt_typed(VkFormat f)
{
    const VkFormat r = uber_vfmt(f);
    return r == VK_FORMAT_UNDEFINED && !g_hvk.caps.vids && uber_int_class(f) ? f : r;
}

/* (g_ub.pull) an attribute's word for their vertex stage (uber.h); 0: a format it has not */
static uint32_t uber_layout(VkFormat f, uint32_t bind, uint32_t off)
{
    static const struct { VkFormat f; uint8_t ty, n; } k[] = {
        { VK_FORMAT_R32_SFLOAT, HLE_UBER_AT_F32, 1 }, { VK_FORMAT_R32G32_SFLOAT, HLE_UBER_AT_F32, 2 },
        { VK_FORMAT_R32G32B32_SFLOAT, HLE_UBER_AT_F32, 3 }, { VK_FORMAT_R32G32B32A32_SFLOAT, HLE_UBER_AT_F32, 4 },
        { VK_FORMAT_B8G8R8A8_UNORM, HLE_UBER_AT_BGRA8, 4 }, { VK_FORMAT_R8_UNORM, HLE_UBER_AT_UNORM8, 1 },
        { VK_FORMAT_R8G8_UNORM, HLE_UBER_AT_UNORM8, 2 }, { VK_FORMAT_R8G8B8_UNORM, HLE_UBER_AT_UNORM8, 3 },
        { VK_FORMAT_R8G8B8A8_UNORM, HLE_UBER_AT_UNORM8, 4 }, { VK_FORMAT_R16_SNORM, HLE_UBER_AT_SNORM16, 1 },
        { VK_FORMAT_R16G16_SNORM, HLE_UBER_AT_SNORM16, 2 }, { VK_FORMAT_R16G16B16_SNORM, HLE_UBER_AT_SNORM16, 3 },
        { VK_FORMAT_R16G16B16A16_SNORM, HLE_UBER_AT_SNORM16, 4 }, { VK_FORMAT_R16_SINT, HLE_UBER_AT_SINT16, 1 },
        { VK_FORMAT_R16G16_SINT, HLE_UBER_AT_SINT16, 2 }, { VK_FORMAT_R16G16B16_SINT, HLE_UBER_AT_SINT16, 3 },
        { VK_FORMAT_R16G16B16A16_SINT, HLE_UBER_AT_SINT16, 4 }, { VK_FORMAT_R16G16_UINT, HLE_UBER_AT_UINT16, 2 },
    };
    for (unsigned i = 0; i < ARRAY_SIZE(k); i++) {
        if (k[i].f == f) {
            return HLE_UBER_LAYOUT(k[i].ty, k[i].n, bind, off);
        }
    }
    return 0;
}

/* (the draw) its vertex input as theirs: every attribute's format, and a binding
 * to spare for the locations it leaves (uber_vi) */
static bool uber_vi_ok(const HleCmdDraw *c, const VkVertexInputAttributeDescription2EXT *ad, uint32_t na)
{
    if (g_ub.pull) {
        if (!c->nbind || c->nbind > (c->fog_carry_on ? HLE_UBER_PULL_BIND : HLE_UBER_PULL_MANY)) {
            return false;
        }
        const uint32_t u = g_ub.unit;
        for (uint32_t i = 0; i < c->nbind; i++) {
            if (c->bind_off[i] & (u - 1) || hle_uber_stride(c->bind_stride[i]) < 0 ||
                c->bind_off[i] / u >= 1u << 25) {
                return false;
            }
        }
        for (uint32_t i = 0; i < na; i++) {
            if (!uber_layout(ad[i].format, ad[i].binding, ad[i].offset)) {
                return false;
            }
        }
        return true;
    }
    if ((c->nbind ? c->nbind : 2u) >= HLE_DRAW_MAX_BIND) {
        return false;
    }
    for (uint32_t i = 0; c->nbind && i < na; i++) {
        if (uber_vfmt_typed(ad[i].format) == VK_FORMAT_UNDEFINED) {
            return false;
        }
    }
    return true;
}

#if XBASED_DIAG
static char g_vi_why[200] = "vertex input";   /* (the cold log's: what of the draw's input is not theirs) */

static void uber_vi_why(const HleCmdDraw *c, const VkVertexInputAttributeDescription2EXT *ad, uint32_t na, bool lop)
{
    int n = snprintf(g_vi_why, sizeof(g_vi_why), "vertex input:%s %u arrays (", lop ? " logic op," : "", c->nbind);
    for (uint32_t i = 0; i < c->nbind && n < (int)sizeof(g_vi_why) - 24; i++) {
        const bool bad = g_ub.pull && (c->bind_off[i] & (g_ub.unit - 1) || hle_uber_stride(c->bind_stride[i]) < 0);
        n += snprintf(g_vi_why + n, sizeof(g_vi_why) - n, "%s%u+%u", bad ? " !" : " ", c->bind_stride[i], c->bind_off[i] & 3);
    }
    for (uint32_t i = 0; i < na && n < (int)sizeof(g_vi_why) - 24; i++) {
        if (g_ub.pull && !uber_layout(ad[i].format, ad[i].binding, ad[i].offset)) {
            n += snprintf(g_vi_why + n, sizeof(g_vi_why) - n, " !v%u format %d", ad[i].location, (int)ad[i].format);
        }
    }
    snprintf(g_vi_why + n, sizeof(g_vi_why) - n, " )");
}
#endif

/* (the draw) the vertex input as theirs: the integer formats scaled, every
 * location the draw leaves from a binding of its own (16 bytes at the arena's
 * start, stride 0: the program reads vcur there, uber.c) */
static void uber_vi(uint32_t *nb, VkVertexInputBindingDescription2EXT *bd, VkBuffer *bufs, VkDeviceSize *offs,
                    uint32_t *strides, uint32_t *na, VkVertexInputAttributeDescription2EXT *ad)
{
    uint32_t have = 0;
    for (uint32_t i = 0; i < *na; i++) {
        ad[i].format = uber_vfmt_typed(ad[i].format);
        have |= 1u << ad[i].location;
    }
    if ((have & 0xFFFF) == 0xFFFF || *nb >= HLE_DRAW_MAX_BIND) {
        return;
    }
    const uint32_t b = (*nb)++;
    bd[b] = (VkVertexInputBindingDescription2EXT){
        .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
        .binding = b, .stride = 0, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX, .divisor = 1 };
    bufs[b] = g_harena.buf;
    offs[b] = 0;
    strides[b] = 0;
    for (uint32_t l = 0; l < 16 && *na < HLE_DRAW_ATTRS; l++) {
        if (!((have >> l) & 1)) {
            ad[(*na)++] = (VkVertexInputAttributeDescription2EXT){
                .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
                .location = l, .binding = b, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 0 };
        }
    }
}

/* The key is theirs to draw */
static bool uber_key_ok(const PipeKey *kf, const uint32_t *tok, uint32_t ns)
{
    return kf->psh && (kf->topo_class & 0xFF) != 3 &&
           (hle_uber_vs_ok(&kf->vk, tok, ns) || hle_uber_ff_ok(&kf->vk, tok, ns)) &&
           hle_uber_ps_ok(&kf->pk);
}

static VkPipeline uber_pipe_q(const PipeKey *kf, bool bg);

static VkPipeline uber_pipe(const PipeKey *kf)
{
    return uber_pipe_q(kf, false);
}

/* Their pipelines in the formats of draw key kf, every vertex stage, clamp and
 * depth variant, built ahead (at the app's start in the formats most draws
 * have, and at a draw in others where a pipeline is one format's: g_ub.dyn):
 * their shader parts are there for every later state by a game's first burst
 * of new keys (a part built at the first need left that burst's to be built in
 * place: Conker's, Two Thrones'). Built whole, they are the warm-up's: their
 * pixel stages compiled for the states that come. */
static void uber_forms(const PipeKey *kf, bool now)
{
    const bool un = g_ub.dyn && g_hvk.caps.unused_att;
    /* the basic pixel stage first, then a 2D draw's above 1x (a game's first
     * pictures; it stores no depth but by an ALWAYS test: none under W-buffering) */
    static const uint8_t k_form[] = { 0, HLE_UBER_2D, HLE_UBER_FULL, HLE_UBER_2D | HLE_UBER_FULL };
    const bool scaled = hle_host_render_scale() > 1;
    const struct UbFmt f = { un && !kf->cfmt ? UB_CFMT : kf->cfmt, un && !kf->dfmt ? UB_DFMT : kf->dfmt, scaled };
    struct UbFmt *had = NULL;
    for (unsigned i = 0; i < g_ub.nfmt; i++) {
        if (g_ub.fmt[i].c == f.c && g_ub.fmt[i].d == f.d) {
            had = &g_ub.fmt[i];
        }
    }
    now &= g_ub.whole && !g_ub.dyn;     /* (those the app's start queued too, moved ahead) */
    /* (built at 1x, the app's start's, and this game's scale is another: the 2D form alone) */
    const bool rest = had && !now && scaled && !had->two_d;
    if (had ? !now && !rest : g_ub.nfmt && (!g_ub.dyn || g_ub.nfmt >= ARRAY_SIZE(g_ub.fmt))) {
        return;                         /* (parts: no format's; with its state: at the draws) */
    }
    if (had) {
        had->two_d |= scaled;
    } else {
        g_ub.fmt[g_ub.nfmt++] = f;
    }
    if (g_ub.whole && !g_ub.dyn) {
        /* whole with its state (D3D12): each pixel stage with each kind of blending
         * (uber_blend_kind); another state of the same stages is made at its draw
         * (0.2 ms) */
        static const struct { uint16_t en, src, dst, op; } k_bl[3] = {
            { 0, 0, 0, 0 }, { 1, 0x302, 0x303, 0x8006 }, { 1, 1, 1, 0x8006 } };
        for (unsigned n = 0; n < 27; n++) {
            /* (d as below: 0 the rasterizer's depth, 1 W-buffering, 2 the D24 cut;
             * the 2D draws' as they come, or blended by an alpha) */
            const unsigned form = k_form[n / 9], d = (n / 3) % 3, bl = n % 3;
            if ((d == 1 && !f.d) || (d == 2 && (!f.d || g_hvk.caps.d24s8)) ||
                (form == HLE_UBER_2D ? !scaled || d || bl == 2 : rest)) {
                continue;
            }
            PipeKey v = *kf;
            v.topo_class = 2;
            v.ds.topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            v.pk.dot_map = form == HLE_UBER_FULL ? 1u << 16 : 0;    /* (a signed channel) */
            v.pk.point_sprite = 0;
            v.pk.two_d = form == HLE_UBER_2D;
            v.vk.zclamp = 0;
            v.vk.wbuf = v.pk.wbuf = d == 1;
            v.pk.vol = (uint8_t)((v.pk.vol & ~HLE_PSH_ZCUT) | (d == 2 ? HLE_PSH_ZCUT : 0));
            v.blend_en = k_bl[bl].en;
            v.src = k_bl[bl].src;
            v.dst = k_bl[bl].dst;
            v.op = k_bl[bl].op;
            uber_pipe_q(&v, true);
            if (now) {
                uber_pipe_q(&v, false);     /* (ahead of the rest: uber_warm_wait) */
            }
        }
#ifdef XBASED_DOZEN
        /* points and wide lines as quads, their geometry stage a compile of its own
         * (uber_key pq: 3 to 7 s in the middle of a game, its rain or sparks not
         * drawn meanwhile): sprites blended both ways, plain points, the lines */
        static const struct { uint8_t line, sprite, bl; } k_q[6] = {
            { 0, 1, 1 }, { 0, 1, 2 }, { 1, 0, 0 }, { 1, 0, 1 }, { 1, 0, 2 }, { 0, 0, 0 } };
        for (unsigned n = 0; n < ARRAY_SIZE(k_q) && !rest; n++) {
            const unsigned bl = k_q[n].bl;
            if (!(k_q[n].line ? g_hvk.caps.line_quads : g_hvk.caps.point_quads)) {
                continue;
            }
            PipeKey v = *kf;
            v.topo_class = k_q[n].line ? 1 | LINE_QUADS : 0;
            v.ds.topo = k_q[n].line ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
            v.pk.dot_map = 0;
            v.pk.point_sprite = k_q[n].sprite;
            v.pk.two_d = 0;
            v.vk.zclamp = 0;
            v.vk.wbuf = v.pk.wbuf = 0;
            v.pk.vol &= (uint8_t)~HLE_PSH_ZCUT;
            v.blend_en = k_bl[bl].en;
            v.src = k_bl[bl].src;
            v.dst = k_bl[bl].dst;
            v.op = k_bl[bl].op;
            uber_pipe_q(&v, true);
        }
#endif
        return;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(k_form); i++) {
        const unsigned form = k_form[i];
        for (unsigned cl = 0; cl < (g_hvk.caps.depth_clamp && !g_ub.dyn ? 2u : 1u); cl++) {
            for (unsigned dn = 0; dn < (f.d ? 3u : 1u); dn++) {
                /* (0: the rasterizer's depth, 1: W-buffering, 2: the D24 cut, the
                 * most draws' where there is one: first; no depth buffer: 0) */
                const unsigned d = g_hvk.caps.d24s8 || !f.d ? dn : (dn + 2) % 3;
                if ((d == 2 && g_hvk.caps.d24s8) || (form & HLE_UBER_2D ? !scaled || d == 1 : rest)) {
                    continue;
                }
                PipeKey v = *kf;
                v.topo_class = 2;
                v.pk.dot_map = form & HLE_UBER_FULL ? 1u << 16 : 0;     /* (a signed channel) */
                v.pk.point_sprite = 0;
                v.pk.two_d = !!(form & HLE_UBER_2D);
                v.vk.zclamp = (uint8_t)cl;
                v.vk.wbuf = d == 1;
                v.pk.wbuf = d == 1;
                v.pk.vol = (uint8_t)((v.pk.vol & ~HLE_PSH_ZCUT) | (d == 2 ? HLE_PSH_ZCUT : 0));
                uber_pipe_q(&v, g_ub.whole);
            }
        }
    }
    /* point sprites' pixel stage, a form of its own (point lists alone), for
     * the plain depth: a title's first rain or sparks drew in place while it
     * was built (not whole with its state: a whole pipeline takes Dozen seconds).
     * With every state dynamic, for the other depths too */
    for (unsigned d = 0; d < (g_ub.dyn && f.d ? 3u : 1u) && (!g_ub.whole || g_ub.dyn) && !rest; d++) {   /* (as above) */
        if (d == 2 && g_hvk.caps.d24s8) {
            continue;
        }
        PipeKey v = *kf;
        v.topo_class = 0;
        v.pk.point_sprite = 1;
        v.pk.two_d = 0;
        v.pk.dot_map = 0;
        v.vk.zclamp = 0;
        v.vk.wbuf = d == 1;
        v.pk.wbuf = d == 1;
        v.pk.vol = (uint8_t)((v.pk.vol & ~HLE_PSH_ZCUT) | (d == 2 ? HLE_PSH_ZCUT : 0));
        uber_pipe_q(&v, g_ub.whole);
    }
}

/* The app's start: the forms in most draws' formats, then, where a pipeline
 * is one format's, a 16-bit depth buffer's (shadow maps) and a 16-bit
 * target's */
static void uber_warm_forms(bool now)
{
    PipeKey k0;
    memset(&k0, 0, sizeof(k0));
    k0.vsh = k0.psh = 1;
    k0.topo_class = 2;
    k0.wmask = 0xF;
    k0.cfmt = UB_CFMT;
    k0.dfmt = UB_DFMT;
    uber_forms(&k0, now);
    if (g_ub.dyn && g_hvk.caps.unused_att) {
        k0.dfmt = VK_FORMAT_D16_UNORM;
        uber_forms(&k0, false);
        k0.cfmt = VK_FORMAT_R5G6B5_UNORM_PACK16;
        k0.dfmt = UB_DFMT;
        uber_forms(&k0, false);
    }
}

/* (no dynamic vertex input) their layout in key v: its formats theirs, the
 * locations the draw leaves from a binding of their own, as uber_vi gives the
 * draw; false where a format can't be theirs */
static bool uber_vi_key(PipeKey *v)
{
    if (g_hvk.caps.vids) {
        return true;
    }
    if (g_ub.pull) {                    /* (none: the config's) */
        memset(&v->vi, 0, sizeof(v->vi));
        memset(v->ds.stride, 0, sizeof(v->ds.stride));
        return true;
    }
    ViKey *vi = &v->vi;
    uint32_t have = 0;
    for (uint32_t i = 0; i < vi->nattr; i++) {
        const VkFormat f = uber_vfmt_typed((VkFormat)vi->fmt[i]);
        if (f == VK_FORMAT_UNDEFINED) {
            return false;
        }
        vi->fmt[i] = (uint32_t)f;
        have |= 1u << vi->loc[i];
    }
    if ((have & 0xFFFF) == 0xFFFF || vi->nbind >= HLE_DRAW_MAX_BIND) {
        return true;
    }
    const uint8_t b = vi->nbind++;
    v->ds.stride[b] = 0;
    for (uint32_t l = 0; l < 16 && vi->nattr < HLE_DRAW_ATTRS; l++) {
        if (!((have >> l) & 1)) {
            const uint32_t n = vi->nattr++;
            vi->loc[n] = (uint8_t)l;
            vi->bind[n] = b;
            vi->off[n] = 0;
            vi->fmt[n] = VK_FORMAT_R32G32B32A32_SFLOAT;
        }
    }
    return true;
}

/* What the Series X's driver compiles the stages again for (as measured, each
 * 1 to 2 s): blending off (0), on with factors of the source's alpha (1), on
 * without (2: added, multiplied, the least of the two) */
static uint32_t uber_blend_kind(const PipeKey *k)
{
    const bool alpha = k->src == 0x302 || k->src == 0x303 || k->src == 0x308 || k->dst == 0x302 || k->dst == 0x303;
    return !k->blend_en ? 0 : alpha ? 1 : 2;
}

/* Their pipeline for kf's state: its key (h), the key it is built from (v:
 * kf's, the layout theirs), its stages' key (built whole: what makes a
 * compile, g_ub.stage); false where they can't draw kf's layout */
static bool uber_key(const PipeKey *kf, PipeKey *v, uint64_t *h, uint64_t *stk)
{
    *v = *kf;
    if (!uber_vi_key(v)) {
        return false;
    }
    if (g_ub.dyn) {                     /* (what the command buffer sets: ub_dyn_state) */
        v->topo_class &= 0xFF | LINE_QUADS;
        if (v->topo_class == 1 && g_hvk.caps.any_topology) {
            v->topo_class = 2;          /* (lines by the triangles') */
        }
        v->vk.zclamp = 0;
        v->blend_en = 0;
        v->src = v->dst = v->op = 0;
        v->wmask = 0xF | HLE_WMASK_LOOP;    /* (a draw sampling its target or not: on AMD the
                                             * flag alone compiled both stages again) */
        if (g_hvk.caps.unused_att) {    /* (a pass without one: its draws write none) */
            v->cfmt = v->cfmt ? v->cfmt : UB_CFMT;
            v->dfmt = v->dfmt ? v->dfmt : UB_DFMT;
        }
    }
    struct { uint32_t topo, clamp, depth, blend_en, src, dst, op, wmask, cfmt, dfmt, full; } uk = {
        v->topo_class, v->vk.zclamp, hle_uber_fs_depth(&v->pk), v->blend_en, v->src, v->dst, v->op,
        v->wmask, v->cfmt, v->dfmt, hle_uber_fs_form(&v->pk) };
    uint64_t k = key_hash(&uk, sizeof(uk));
    /* (the layout and the states built into the pipelines, where they are) */
    const size_t vo = offsetof(PipeKey, vi);
    if (g_key_bytes > vo) {
        k ^= key_hash((const uint8_t *)v + vo, g_key_bytes - vo) * 0x9E3779B97F4A7C15ull;
    }
    *h = k | 1;
    /* the stages by the pixel one's text, the layout and the points' or lines'
     * geometry stage, the kind of blending and the formats (on the Series X another
     * target's or depth buffer's is a state, 0.5 ms; on AMD's Vulkan driver both
     * stages again, 80 to 230) */
#ifdef XBASED_DOZEN
    const uint32_t pq = v->topo_class & LINE_QUADS ? 2 : g_hvk.caps.point_quads && (v->topo_class & 0xFF) == 0,
                   cf = 0, df = 0;
#else
    const uint32_t pq = 0, cf = v->cfmt, df = v->dfmt;
#endif
    struct { uint32_t pq, topo, depth, full, blend, cf, df; } sk = { pq, g_ub.dyn ? v->topo_class : 0, uk.depth,
                                                                     uk.full, uber_blend_kind(v), cf, df };
    uint64_t a = key_hash(&sk, sizeof(sk));
    if (!g_hvk.caps.vids) {
        a ^= key_hash(&v->vi, sizeof(v->vi)) * 31;
    }
    *stk = a | 1;
    return true;
}

/* (render thread) some of their pipelines are being compiled */
static bool uber_building(void)
{
    for (unsigned i = 0; i < UB_PIPES; i++) {
        if (g_ub.pipes[i].key && g_ub.pipes[i].state == UB_BUILDING) {
            return true;
        }
    }
    return false;
}

/* A state made at its draw that took longer than this, three times: none made
 * there after (a driver whose state changes compile again). Not while the
 * look-ahead's threads compile: on the Series X a state then waits for one of
 * theirs (42 ms, else 0.2), and three at a game's start had every later state
 * of the session drawn a frame or two late, its things missing meanwhile */
#define UB_SYNC_SLOW_MS 20.0

/* (render thread; the boot thread before it) their pipeline for kf's state:
 * made, linked now from their parts where both are built, or VK_NULL_HANDLE
 * while the look-ahead's threads build it (or it failed). Built whole: made
 * now where its stages are compiled, else by the look-ahead's threads (bg:
 * the warm-up's, behind its own work). */
static VkPipeline uber_pipe_q(const PipeKey *kf, bool bg)
{
    PipeKey v;
    uint64_t h, stk;
    if (!uber_key(kf, &v, &h, &stk)) {
        return VK_NULL_HANDLE;
    }
    unsigned i = (unsigned)(h ^ (h >> 29)) & (UB_PIPES - 1);
    for (unsigned n = 0; n < UB_PIPES; n++, i = (i + 1) & (UB_PIPES - 1)) {
        UbPipe *u = &g_ub.pipes[i];
        if (u->key == h) {
            if (u->state == UB_BUILDING && u->bg && !bg) {
                u->bg = 0;
                ahead_promote(h);       /* (a draw wants it: ahead of the warm-up) */
            }
            return u->state == UB_READY ? u->p : VK_NULL_HANDLE;
        }
        if (u->key) {
            continue;
        }
        if (g_ub.npipes + 1 >= UB_PIPES * 3 / 4) {
            return VK_NULL_HANDLE;
        }
        if (g_ub.whole) {
            /* its stages being compiled:
             * made at a draw after it is (not compiled again beside it), its
             * build ahead of the warm-up's */
            const int a = ub_stage_at(stk, false);
            if (a >= 0 && (g_ub.stage[a].st == UB_STAGE_BUILDING || (bg && g_ub.stage[a].st == UB_STAGE_WARM))) {
                if (g_ub.stage[a].bg && !bg) {
                    g_ub.stage[a].bg = 0;
                    ahead_promote(g_ub.stage[a].by);
                }
                return VK_NULL_HANDLE;
            }
        }
        u->key = h;
        u->stk = stk;
        u->bg = 0;
        g_ub.npipes++;
        VkPipeline p = VK_NULL_HANDLE;
        HlePbResult r;
        t_uber = true;
        if (!g_ub.whole) {
            t_have = true;
            r = pipeline_build(&v, NULL, 0, false, &p);
            t_have = false;
        } else if (!bg && !g_ub.sync_slow && ub_stage_warm(stk)) {
            /* its stages compiled: made here */
            const int64_t t0 = g_get_monotonic_time();
            r = pipeline_build(&v, NULL, 0, false, &p);
            const double ms = (g_get_monotonic_time() - t0) / 1000.0;
#if XBASED_DIAG
            if (cold_text()) {
                hle_log("xbased-hle-cold", "their own at the draw %016llx frame %llu %.1f ms: topology %x formats %u %u "
                        "depth form %u pixel form %u blend %u (%x %x %x) mask %x clamp %u", (unsigned long long)h,
                        (unsigned long long)hle_back_swap_count(), ms, v.topo_class, v.cfmt, v.dfmt,
                        hle_uber_fs_depth(&v.pk), hle_uber_fs_form(&v.pk), v.blend_en, v.src, v.dst, v.op,
                        v.wmask, v.vk.zclamp);
            }
#endif
            HLE_RUN_STATIC(unsigned, s_slow, 0)
            if (ms > UB_SYNC_SLOW_MS && !uber_building() && ++s_slow >= 3) {
                g_ub.sync_slow = true;
                hle_log("xbased-hle-pipe", "interpreter pipelines: a state took %.1f ms at its draw: states "
                        "built by the look-ahead's threads from now on", ms);
            }
        } else {
            r = pipeline_build(&v, NULL, 0, true, &p);     /* (the pipeline cache's) */
        }
        t_uber = false;
        if (r == HLE_PB_OK) {
            u->p = p;
            u->state = UB_READY;
            if (g_ub.whole) {
                ub_stage_set(stk, UB_STAGE_WARM);
            }
            return p;
        }
        bool q = false;
        if (r == HLE_PB_COMPILE) {
            q = bg ? ahead_push_bg(&v, h) : ahead_push(&v, NULL, 0, AH_UBER, h);
        }
        u->state = q ? UB_BUILDING : UB_FAILED;
        u->bg = bg && q;
        if (q && g_ub.whole) {
            ub_stage_building(stk, h, bg);
        }
        if (!bg) {
            uber_forms(kf, false);
        }
        return VK_NULL_HANDLE;
    }
    return VK_NULL_HANDLE;
}

/* (render thread) a config slot for kf: its program's steps and its keys'
 * words; -1 when none is free (a slot comes free 4 frames after the last draw
 * of an entry that let it go: the GPU reads none of them any more) */
static int uber_slot_new(const PipeKey *kf, const uint32_t *tok, uint32_t ns, uint64_t owner, bool live)
{
    const uint64_t now = hle_back_swap_count() + 1;
    for (unsigned n = 0; n < UB_SLOTS; n++) {
        const unsigned s = (g_ub.scur + n) % UB_SLOTS;
        if (g_ub.slive[s] || (g_ub.sused[s] && g_ub.sused[s] + 4 > now)) {
            continue;
        }
        uint32_t *cfg = (uint32_t *)(g_ub.map + (size_t)s * g_ub.stride);
        const unsigned nst = hle_uber_ff(tok, ns, cfg) ? 0u : hle_uber_prog(tok, ns, cfg);
        if (!nst && !hle_ffhw_is(tok, ns)) {
            return -1;
        }
        hle_uber_keys(&kf->vk, &kf->pk, nst, cfg);
        cfg[3] = (uint32_t)MAX(pts(kf), 0);
        if (g_ub.pull) {
            uint32_t at[16] = { 0 };
            for (uint32_t i = 0; i < kf->vi.nattr; i++) {
                at[kf->vi.loc[i] & 15] = uber_layout((VkFormat)kf->vi.fmt[i], kf->vi.bind[i], kf->vi.off[i]);
            }
            memcpy(&cfg[HLE_UBER_LAYOUT_AT], at, sizeof(at));
            cfg[4] |= kf->vi.nbind > HLE_UBER_PULL_BIND ? HLE_UBER_V_MANY : 0u;
        }
        g_ub.slive[s] = live;
        g_ub.sown[s] = owner;
        g_ub.sused[s] = now;
        g_ub.scur = (s + 1) % UB_SLOTS;
        return (int)s;
    }
    HLE_RUN_STATIC(bool, s_said, 0)
    if (!s_said) {
        s_said = true;
        hle_log("xbased-hle-pipe", "interpreter pipelines: their %u config slots are all held (logged once)", UB_SLOTS);
    }
    return -1;
}

static void uber_slot_free(uint16_t us, uint64_t owner)
{
    if (us && g_ub.sown[us - 1] == owner) {
        g_ub.slive[us - 1] = 0;
    }
}

/* (render thread) entry i's pipeline is theirs for this draw. Over a D24 buffer
 * held as a float image, by the vertices' depths where the mesh's other passes
 * go by them too: the pixels hidden cost nothing then, and those seen can be
 * shaded two by two. Over depths of its own shaders', cut by pixel as those are */
static VkPipeline uber_use(int i)
{
    HlePipe *e = &g_dr.pipes[i];
    g_ub_slot = e->uslot - 1;
    g_ub.sused[g_ub_slot] = hle_back_swap_count() + 1;
    g_ub_snap = e->upipe[1] && (!e->upipe[0] || g_ub.mode == 2 || uber_mesh() == UB_MESH_SNAP);
    return e->upipe[g_ub_snap];
}

/* Theirs for kf's state: [0] with the depth its own has, [1] with the vertices'
 * cut to a D24 buffer's steps where its own cuts each pixel's (else none); false
 * without either */
static bool uber_pipes(const PipeKey *kf, VkPipeline up[2])
{
    up[1] = VK_NULL_HANDLE;
    if ((kf->pk.vol & HLE_PSH_ZCUT) && g_hvk.caps.eds2) {   /* (its offsets the rasterizer's: dynamic) */
        PipeKey v = *kf;
        v.pk.vol &= (uint8_t)~HLE_PSH_ZCUT;
        up[1] = uber_pipe(&v);
    }
    up[0] = uber_pipe(kf);
    return up[0] || up[1];
}

/* The meshes the interpreters draw, this frame's and the last one's: the other
 * passes over one go by them too, so that each tests the depths it finds there.
 * A mesh is where its positions lie in the console's memory; from one frame to
 * the next also its program and count (positions the game writes anew,
 * elsewhere, every frame). All of a program's draws went by them before: a new
 * shader in a title with one program for its scenery had the whole scene drawn
 * by them, five to six times the GPU's work on a Radeon 890M at 3x (Fable 43 ms
 * a frame for 7, Halo 2 69 for 18), and the game stuttered for as long as the
 * shader took. */
#define UB_MESH 8192                    /* a power of two */
static struct UbMesh {
    uint64_t swap;                      /* its frame, + 1 (0 none) */
    uint32_t n;
    uint32_t h[UB_MESH];                /* a mesh | UB_MESH_* */
} g_ub_mesh[2];
static struct {                         /* the draw's (hle_draw_cmd_draw) */
    uint32_t h[2];                      /* by its place (0: positions of its own) and by its program; 0, 0: no depth test */
    bool lays;                          /* it writes its depths; else (or by EQUAL) it only goes over them */
} g_ub_draw;

static void uber_mesh_of(const HleCmdDraw *c, bool tests, bool lays)
{
    const uint64_t v = (c->vsh ^ ((uint64_t)c->count << 8 | c->prim)) * 0x9E3779B97F4A7C15ull;
    g_ub_draw.h[0] = tests && c->mesh ? (c->mesh * 0x9E3779B1u & ~(uint32_t)UB_MESH_FLAGS) | 8 : 0;
    g_ub_draw.h[1] = tests ? ((uint32_t)(v >> 32) & ~(uint32_t)UB_MESH_FLAGS) | 8 : 0;
    g_ub_draw.lays = tests && lays;
}

/* mesh h's place in m, or the free one it would take */
static uint32_t *mesh_at(struct UbMesh *m, uint32_t h)
{
    unsigned i = (h >> 7) & (UB_MESH - 1);
    while (m->h[i] && (m->h[i] & ~(uint32_t)UB_MESH_FLAGS) != h) {
        i = (i + 1) & (UB_MESH - 1);
    }
    return &m->h[i];
}

/* (render thread) the draw's, with these UB_MESH_* */
static void uber_mesh_add(uint32_t how)
{
    const uint64_t sw = hle_back_swap_count() + 1;
    struct UbMesh *m = &g_ub_mesh[sw & 1];
    if (!how || !g_ub_draw.h[1]) {
        return;
    }
    if (m->swap != sw) {
        memset(m, 0, sizeof(*m));
        m->swap = sw;
    }
    for (unsigned k = 0; k < 2; k++) {
        uint32_t *e = g_ub_draw.h[k] && m->n < UB_MESH * 3 / 4 ? mesh_at(m, g_ub_draw.h[k]) : NULL;
        if (e) {
            m->n += !*e;
            *e = g_ub_draw.h[k] | (*e & UB_MESH_FLAGS) | how;
        }
    }
}

/* ... and how its depths are in the buffer: UB_MESH_SNAP or _PIXEL where the
 * interpreters drew it this frame, or draw it now for a pass the last frame
 * had by them (UB_MESH_SNAP: the first to lay them; more than fit: every
 * mesh); else 0, its own pipeline's where it has one. A pass that only goes
 * over a mesh's depths takes them as this frame has them: by its own shader
 * where a build of the last frame ended, a pass that tests EQUAL by the
 * vertices' cut would be left out there. */
static uint32_t uber_mesh(void)
{
    const uint64_t sw = hle_back_swap_count() + 1;
    struct UbMesh *m = &g_ub_mesh[sw & 1], *was = &g_ub_mesh[(sw - 1) & 1];
    if (!g_ub_draw.h[1]) {
        return 0;
    }
    if (m->swap == sw && m->n) {
        const uint32_t e = *mesh_at(m, g_ub_draw.h[0] ? g_ub_draw.h[0] : g_ub_draw.h[1]);
        if (e & (UB_MESH_PIXEL | UB_MESH_SNAP)) {
            return e & UB_MESH_PIXEL ? UB_MESH_PIXEL : UB_MESH_SNAP;
        }
    }
    if (!g_ub_draw.lays || was->swap != sw - 1 || !was->n) {
        return 0;
    }
    bool theirs = was->n >= UB_MESH * 3 / 4;
    for (unsigned k = 0; k < 2 && !theirs; k++) {
        theirs = g_ub_draw.h[k] && (*mesh_at(was, g_ub_draw.h[k]) & UB_MESH_BUILD);
    }
    return theirs ? UB_MESH_SNAP : 0;
}

/* (render thread) key kf to the look-ahead's threads, the interpreters drawing
 * it meanwhile: its new entry (PIPE_AHEAD; force: PIPE_UBER, not built), or -1
 * where they can't */
static int uber_standin(const PipeKey *kf, uint64_t hf, const uint32_t *tok, uint32_t ns, bool force)
{
    if (!g_ub.on || !g_ub_draw_ok || g_dr.npipes >= HLE_MAX_PIPES || !uber_key_ok(kf, tok, ns)) {
        return -1;
    }
    VkPipeline up[2];
    const int s = uber_pipes(kf, up) ? uber_slot_new(kf, tok, ns, hf, true) : -1;
    if (s < 0) {
        return -1;
    }
    if (!force && !ahead_push(kf, tok, ns, AH_KEEP, hf)) {
        uber_slot_free((uint16_t)(s + 1), hf);
        return -1;
    }
    pipe_add(hf, VK_NULL_HANDLE, force ? PIPE_UBER : PIPE_AHEAD);
    HlePipe *e = &g_dr.pipes[g_dr.npipes - 1];
    e->uslot = (uint16_t)(s + 1);
    memcpy(e->upipe, up, sizeof(up));
    g_dr.ub_keys++;
    return (int)g_dr.npipes - 1;
}

/* (render thread) a made entry i drawn by them as well (its config in a slot it
 * does not hold: taken again where another key took it since) */
static bool uber_join(int i, const PipeKey *kf, const uint32_t *tok, uint32_t ns)
{
    HlePipe *e = &g_dr.pipes[i];
    if (e->unot || !g_ub_draw_ok) {
        return false;
    }
    if (e->uslot && g_ub.sown[e->uslot - 1] == e->hash) {
        return true;
    }
    if (!uber_key_ok(kf, tok, ns)) {
        e->unot = 1;
        return false;
    }
    VkPipeline up[2];
    const int s = uber_pipes(kf, up) ? uber_slot_new(kf, tok, ns, e->hash, false) : -1;
    if (s < 0) {
        return false;
    }
    e = &g_dr.pipes[i];
    e->uslot = (uint16_t)(s + 1);
    memcpy(e->upipe, up, sizeof(up));
    return true;
}

/* (render thread, built whole) entry i, its own pipeline being built by the
 * workers, drawn by them meanwhile: their config in a slot it holds until its
 * own is there (pipe_done); false where they can't (their pipeline for its
 * state not built yet, or the key not theirs) */
static bool uber_pending(int i, const PipeKey *kf, const uint32_t *tok, uint32_t ns)
{
    HlePipe *e = &g_dr.pipes[i];
    if (!g_ub.on || e->unot || !g_ub_draw_ok) {
        return false;
    }
    if (e->uslot && g_ub.sown[e->uslot - 1] == e->hash) {
        return true;
    }
    if (!uber_key_ok(kf, tok, ns)) {
        e->unot = 1;
        return false;
    }
    VkPipeline up[2];
    const int s = uber_pipes(kf, up) ? uber_slot_new(kf, tok, ns, e->hash, true) : -1;
    if (s < 0) {
        return false;
    }
    e = &g_dr.pipes[i];
    e->uslot = (uint16_t)(s + 1);
    memcpy(e->upipe, up, sizeof(up));
    g_dr.ub_keys++;
    return true;
}

/* (render thread) entry i has no pipeline of its own and gets none (its build
 * failed, or crashed this driver in an earlier run, drvcrash.h): theirs for
 * good; VK_NULL_HANDLE until that is built, or where they can't draw it */
static VkPipeline uber_instead(int i, const PipeKey *kf, const uint32_t *tok, uint32_t ns)
{
    if (!uber_pending(i, kf, tok, ns)) {
        return VK_NULL_HANDLE;
    }
    g_dr.pipes[i].state = PIPE_UBER;
    return uber_use(i);
}

/* (render thread, XBASED_HLE_UBER=2) k by them if they cover it, else VK_NULL_HANDLE */
static VkPipeline uber_force(const PipeKey *k)
{
    const PipeKey kf = *k;
    const uint64_t hf = key_hash(k, g_key_bytes);
    uint32_t ns = 0;
    const uint32_t *tok = prog_find(k->vsh, &ns);
    const int i = pipe_lookup(hf);
    if (i < 0) {
        const int u = uber_standin(&kf, hf, tok, ns, true);
        return u >= 0 ? uber_use(u) : VK_NULL_HANDLE;
    }
    HlePipe *e = &g_dr.pipes[i];
    if (e->state == PIPE_AHEAD || e->state == PIPE_UBER) {
        return uber_use(i);
    }
    return uber_join(i, &kf, tok, ns) ? uber_use(i) : VK_NULL_HANDLE;
}

/* (render thread) the look-ahead's kept builds into their places: a key's into
 * its entry (the interpreters' config let go), their pipeline into theirs */
static void ahead_collect(void)
{
    if (!g_ah.started || !__atomic_load_n(&g_ah.ndone, __ATOMIC_ACQUIRE)) {
        return;
    }
    /* (at a frame's start: a frame draws a key one way) */
    const uint64_t sw = hle_back_swap_count();
    if (g_ub.on && sw == g_ub.swap) {
        return;
    }
    g_ub.swap = sw;
    hle_mutex_lock(&g_ah.mu);
    AheadDone *d = g_ah.done;
    g_ah.done = NULL;
    __atomic_store_n(&g_ah.ndone, 0, __ATOMIC_RELEASE);
    hle_mutex_unlock(&g_ah.mu);
    while (d) {
        AheadDone *next = d->next;
        if (d->kind == AH_FULL) {
            /* built ahead of its draw: there when it comes */
            if (d->p && pipe_lookup(d->h) < 0 && g_dr.npipes < HLE_MAX_PIPES) {
                pipe_add(d->h, d->p, PIPE_READY);
                hle_pipe_record(d->h, &d->key, d->vsh, d->tok, d->nslots);
            } else if (d->p) {
                T.vkDestroyPipeline(g_hvk.dev, d->p, NULL);
            }
        } else if (d->kind == AH_KEEP) {
            const int i = pipe_lookup(d->h);
            if (i >= 0 && g_dr.pipes[i].state == PIPE_AHEAD) {
                HlePipe *e = &g_dr.pipes[i];
                if (d->p) {
                    e->pipe = d->p;
                    e->state = PIPE_READY;
                    uber_slot_free(e->uslot, e->hash);
                    e->uslot = 0;
                    g_pipe_last_ok = false;
                    hle_pipe_record(d->h, &d->key, d->vsh, d->tok, d->nslots);
                } else {
                    e->state = PIPE_UBER;   /* (its own failed: theirs it stays) */
                    g_dr.pipe_fail++;
                }
            } else if (d->p) {
                T.vkDestroyPipeline(g_hvk.dev, d->p, NULL);
            }
        } else {
            for (unsigned i = (unsigned)(d->h ^ (d->h >> 29)) & (UB_PIPES - 1), n = 0; n < UB_PIPES;
                 i = (i + 1) & (UB_PIPES - 1), n++) {
                UbPipe *u = &g_ub.pipes[i];
                if (u->key == d->h) {
                    if (u->state == UB_READY && u->p) {
                        if (d->p) {
                            T.vkDestroyPipeline(g_hvk.dev, d->p, NULL);
                        }
                        break;
                    }
                    u->p = d->p;
                    u->state = d->p ? UB_READY : UB_FAILED;
                    u->bg = 0;
                    if (d->p && g_ub.whole) {   /* (its stages compiled: their other states made at the draw) */
                        ub_stage_set(u->stk, UB_STAGE_WARM);
                    } else if (g_ub.whole) {    /* (failed: its stages to another state's build) */
                        const int x = ub_stage_at(u->stk, false);
                        if (x >= 0 && g_ub.stage[x].st == UB_STAGE_BUILDING && g_ub.stage[x].by == u->key) {
                            g_ub.stage[x].st = UB_STAGE_NONE;
                        }
                    }
                    break;
                }
            }
        }
        g_free(d->tok);
        g_free(d);
        d = next;
    }
}


#if XBASED_DIAG
/* why the interpreters don't draw key k (uber_standin's and uber_pending's tests) */
static const char *cold_why(const PipeKey *k, const uint32_t *tok, uint32_t ns)
{
    if (!g_ub.on) {
        return "interpreters off";
    }
    if (!k->psh) {
        return "no pixel shader";
    }
    if (!g_ub_draw_ok) {
        return g_vi_why;
    }
    if ((k->topo_class & 0xFF) == 3) {
        return "topology";
    }
    if (!hle_uber_vs_ok(&k->vk, tok, ns) && !hle_uber_ff_ok(&k->vk, tok, ns)) {
        return "vertex stage";
    }
    const HlePshKey *p = &k->pk;
    if (!hle_uber_ps_ok(p)) {
        return p->fbfetch ? "fbfetch" : p->sblend ? "signed blend" : p->wbuf > 1 ? "wbuf" : p->debug ? "debug"
               : p->fog > 4 ? "fog" : p->alpha_test && p->alpha_func >= 8 ? "alpha func" : p->compare & ~0x1FFFFFFu ? "compare" : "texture mode";
    }
    if (g_dr.npipes >= HLE_MAX_PIPES) {
        return "table full";
    }
    return "their pipeline not built";
}

static void cold_log(const char *what, const PipeKey *k, const uint32_t *tok, uint32_t ns, uint64_t h, double ms)
{
    if (cold_text()) {
        hle_log("xbased-hle-cold", "%s %016llx frame %llu %.1f ms: %s", what, (unsigned long long)h,
                (unsigned long long)hle_back_swap_count(), ms, cold_why(k, tok, ns));
        hle_log("xbased-hle-cold", "  state: topology %x formats %u %u depth form %u pixel form %u %s blend %u "
                "mask %x clamp %u", k->topo_class, k->cfmt, k->dfmt, hle_uber_fs_depth(&k->pk),
                hle_uber_fs_form(&k->pk), hle_ffhw_is(tok, ns) ? "ff" : "program", k->blend_en, k->wmask,
                k->vk.zclamp);
    }
}
#define COLD_T0 const int64_t cold_t0 = g_get_monotonic_time();
#define COLD(what) cold_log(what, k, tok, nslots, h, (g_get_monotonic_time() - cold_t0) / 1000.0);
#else
#define COLD_T0
#define COLD(what)
#endif

/* A new key's pipeline: built here; with asynchronous builds on, from the
 * caches at once, or else by the workers while the draw is skipped
 * (*pending) when its target is redrawn. Hybrid looks in the caches first as
 * well: a shader built in an earlier run was drawn by the interpreters until
 * the look-ahead had built it again, on a small GPU (an Intel UHD's) a few
 * frames of the far heavier interpreters at each new area (#537). */
static VkPipeline pipeline_new(const PipeKey *k, uint64_t h, const HleVkSurf *target,
                               bool *pending)
{
    if (g_dr.npipes >= HLE_MAX_PIPES) {
        pipe_flush();
    }
    if (g_dr.npipes >= HLE_MAX_PIPES) {
        HLE_RUN_STATIC(bool, s_full, 0)
        if (!s_full) {
            s_full = true;
            hle_log("xbased-hle-pipe", "pipeline table full (%u) of pipelines being built: new "
                    "pipelines' draws are dropped", HLE_MAX_PIPES);
        }
        return VK_NULL_HANDLE;
    }
    COLD_T0
    uint32_t nslots = 0;
    const uint32_t *tok = prog_find(k->vsh, &nslots);
    VkPipeline p = VK_NULL_HANDLE;
    HlePbResult r = HLE_PB_COMPILE;
    if ((hle_pipe_async() || g_ub.on) && !hle_back_capture_armed()) {
        r = pipeline_build(k, tok, nslots, true, &p);       /* the caches only */
        if (r == HLE_PB_COMPILE && g_ub_whole && hle_pipe_queue(h, k, k->vsh, tok, nslots)) {
            /* the interpreters built whole: the workers build it, they draw it
             * meanwhile where theirs for its state is there, else it waits a
             * little for its own (or whole on a target a skip would lose) */
            pipe_add(h, VK_NULL_HANDLE, PIPE_PENDING);
            g_dr.async_queued++;
            ahead_maybe();                  /* (the frame's next new ones queued beside it) */
            const int i = pipe_lookup(h);
            if (i >= 0 && uber_pending(i, k, tok, nslots)) {
                return uber_use(i);
            }
            if (pipe_wait(h, &p, !target_redrawn(target))) {
                COLD("waited")
                return p;
            }
            COLD("skipped")
            *pending = true;
            return VK_NULL_HANDLE;
        }
        if (r == HLE_PB_COMPILE) {
            if (hle_pipe_async() && target_redrawn(target) && hle_pipe_queue(h, k, k->vsh, tok, nslots)) {
                pipe_add(h, VK_NULL_HANDLE, PIPE_PENDING);
                g_dr.async_queued++;
                if (hle_pipe_wait_on()) {
                    ahead_maybe();          /* (the frame's next new ones queued beside it) */
                }
                if (pipe_wait(h, &p, false)) {
                    COLD("waited")
                    return p;               /* (built in time: drawn now) */
                }
                COLD("skipped")
                *pending = true;
                return VK_NULL_HANDLE;
            }
        } else if (r == HLE_PB_OK) {
            g_dr.cache_hits++;
        }
    }
    if (r == HLE_PB_COMPILE) {
        /* the interpreters draw it while the look-ahead's threads build it */
        const int u = uber_standin(k, h, tok, nslots, false);
        if (u >= 0) {
            return uber_use(u);
        }
    }
    if (r == HLE_PB_COMPILE) {
        ahead_maybe();
        const int q = hle_pipe_wait_on() ? pipe_lookup(h) : -1;
        if (q >= 0 && g_dr.pipes[q].state == PIPE_PENDING) {
            const bool built = pipe_wait(h, &p, true);  /* (queued by that look: its build) */
            COLD("waited whole")
            return built ? p : VK_NULL_HANDLE;
        }
        g_dr.inplace++;
        uint32_t pa = hle_hitch_enter(HLE_ACT_COMPILE);
        __atomic_fetch_add(&g_rt_build, 1, __ATOMIC_RELAXED);
        if (ahead_take(h, &p)) {
            r = p ? HLE_PB_OK : HLE_PB_FAILED;  /* (the look-ahead's, whole) */
        } else {
            r = pipeline_build(k, tok, nslots, false, &p);
        }
        __atomic_fetch_sub(&g_rt_build, 1, __ATOMIC_RELAXED);
        hle_hitch_leave(pa);
        COLD("in place")
    }
    if (r == HLE_PB_OK) {
        hle_pipe_record(h, k, k->vsh, tok, nslots);
    } else {
        g_dr.pipe_fail++;
        p = VK_NULL_HANDLE;
    }
    pipe_add(h, p, PIPE_READY);             /* failures too: not tried every draw */
    return p ? p : uber_instead((int)g_dr.npipes - 1, k, tok, nslots);
}

/* The draw's pipeline: the previous draw's when the key is unchanged, else by
 * hash, else made (and remembered, failures included); VK_NULL_HANDLE with
 * *pending while the workers build it. */
static VkPipeline pipeline_pick(const PipeKey *k, HleVkSurf *target, bool *pending, bool *joined)
{
    HLE_RUN_STATIC(PipeKey, last, {0})
    HLE_RUN_STATIC(VkPipeline, last_p, {0})
    HLE_RUN_STATIC(int, last_u, -1)     /* (theirs: its entry) */
    *pending = false;
    g_ub_slot = -1;
    if (hle_pipe_async()) {
        pipe_collect();
        target_note(target);
    }
    ahead_collect();
    HLE_RUN_STATIC(bool, drawing, false)
    if (!drawing) {
        drawing = true;
        ahead_game(true);
    }
    if (g_pipe_last_ok && memcmp(k, &last, g_key_bytes) == 0 && (last_u >= 0 || !uber_mesh())) {
        return last_u >= 0 ? uber_use(last_u) : last_p;
    }
    if (g_ub.mode == 2 && g_ub.on && g_ub_draw_ok && k->psh) {
        const VkPipeline up = uber_force(k);
        if (up) {
            g_pipe_last_ok = false;     /* (not kept as the last: looked up again) */
            return up;
        }
        g_ub_slot = -1;
    }
    uint64_t h = key_hash(k, g_key_bytes);
    int i = pipe_lookup(h);
    VkPipeline p;
    if (i >= 0) {
        HlePipe *e = &g_dr.pipes[i];
        if (e->state == PIPE_PENDING && g_ub_whole) {
            /* (its own being built: the interpreters draw it meanwhile, uber_pending) */
            uint32_t ns = 0;
            const uint32_t *tok = prog_find(k->vsh, &ns);
            if (uber_pending(i, k, tok, ns)) {
                last = *k;
                last_u = i;
                g_pipe_last_ok = true;
                return uber_use(i);
            }
            e = &g_dr.pipes[i];
        }
#if XBASED_DIAG
        const int64_t wt0 = g_get_monotonic_time();
        const bool was = e->state == PIPE_PENDING;
#endif
        if (e->state == PIPE_PENDING && !pipe_wait(h, &p, !target_redrawn(target))) {
#if XBASED_DIAG
            uint32_t cns = 0;
            const uint32_t *ctok = prog_find(k->vsh, &cns);
            cold_log("skipped again", k, ctok, cns, h, 0.0);
#endif
            *pending = true;
            g_pipe_last_ok = false;
            return VK_NULL_HANDLE;
        }
#if XBASED_DIAG
        if (was && g_get_monotonic_time() - wt0 > 1000) {
            uint32_t cns = 0;
            const uint32_t *ctok = prog_find(k->vsh, &cns);
            cold_log("waited again", k, ctok, cns, h, (g_get_monotonic_time() - wt0) / 1000.0);
        }
#endif
        if (e->state == PIPE_AHEAD || e->state == PIPE_UBER) {
            last = *k;
            last_u = i;
            g_pipe_last_ok = true;
            return uber_use(i);
        }
        /* (a mesh the interpreters draw another pass of: this one too, uber_mesh) */
        if (e->pipe && uber_mesh()) {
            uint32_t ns = 0;
            const uint32_t *tok = prog_find(k->vsh, &ns);
            if (uber_join(i, k, tok, ns)) {
                g_pipe_last_ok = false;
                *joined = true;
                return uber_use(i);
            }
            uber_mesh_add(g_ub_draw.lays ? UB_MESH_PIXEL : 0);
            e = &g_dr.pipes[i];
        }
        if (e->state == PIPE_PREBUILT) {
            e->state = PIPE_READY;
            hle_pipe_touch(h);
            g_dr.prebuilt_used++;
        }
        p = e->pipe;
        if (!p) {
            uint32_t ns = 0;
            const uint32_t *tok = prog_find(k->vsh, &ns);
            p = uber_instead(i, k, tok, ns);
        }
    } else {
        p = pipeline_new(k, h, target, pending);
        if (*pending) {
            g_pipe_last_ok = false;
            return VK_NULL_HANDLE;
        }
    }
    i = i >= 0 ? i : pipe_lookup(h);
    last = *k;
    last_p = p;
    last_u = g_ub_slot >= 0 ? i : -1;
    g_pipe_last_ok = p && (i >= 0 || (g_ub_slot < 0 && g_dr.npipes >= HLE_MAX_PIPES));
    return p;
}

static VkPipeline pipeline(const PipeKey *k, HleVkSurf *target, bool *pending)
{
    bool joined = false;
    const VkPipeline p = pipeline_pick(k, target, pending, &joined);
    if (p && g_ub_slot >= 0) {
        uber_mesh_add((joined ? 0 : UB_MESH_BUILD) |
                      (!g_ub_draw.lays ? 0 : g_ub_snap ? UB_MESH_SNAP : UB_MESH_PIXEL));
    }
    return p;
}

/* d stays dynamic: extended dynamic state's only with it (else k->ds) */
static bool dyn_kept(VkDynamicState d)
{
    switch (d) {
    case VK_DYNAMIC_STATE_CULL_MODE:
    case VK_DYNAMIC_STATE_FRONT_FACE:
    case VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY:
    case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE:
    case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE:
    case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP:
    case VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE:
    case VK_DYNAMIC_STATE_STENCIL_OP:
    case VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE:
        return g_hvk.caps.eds1;
    case VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE:
    case VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE:
        return g_hvk.caps.eds2;
#ifdef XBASED_DOZEN
    case VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK:
    case VK_DYNAMIC_STATE_STENCIL_WRITE_MASK:
    case VK_DYNAMIC_STATE_DEPTH_BIAS:
        return false;                   /* (DsKey) */
#endif
    default:
        return true;
    }
}

/* pipeline_build's stage modules, made as gpl.c builds their parts (gpl.h
 * HleGplDesc.make) or for a whole pipeline: the vertex part's apart from
 * the pixel part's, which another thread may make at the same time */
typedef struct ModCtx {
#ifdef XBASED_DOZEN
    const char *vsrc, *fsrc, *gsrc;     /* (gsrc: the point quads' geometry stage, else NULL) */
    bool cache_only;
    bool compile[2], vbad;
    int64_t us[2];
    VkShaderModule vm, fm, gm;
#else
    const char *vsrc, *fsrc;
    bool cache_only;
    bool compile[2], vbad;
    int64_t us[2];
    VkShaderModule vm, fm;
#endif
} ModCtx;

static HlePbResult mods_make(void *ctx, unsigned which, VkPipelineShaderStageCreateInfo *st)
{
    ModCtx *m = ctx;
    const int64_t t0 = g_get_monotonic_time();
    bool ok;
    if (which == 0) {
        if (!m->vm) {
            m->vm = module(HLE_SHADER_VERTEX, m->vsrc, m->cache_only, &m->compile[0]);
            m->vbad = !m->vm && !m->compile[0];
        }
        st[0].module = m->vm;
        ok = m->vm != VK_NULL_HANDLE;
#ifdef XBASED_DOZEN
        if (ok && m->gsrc) {            /* (the vertex part's second stage) */
            if (!m->gm) {
                m->gm = module(HLE_SHADER_GEOMETRY, m->gsrc, m->cache_only, &m->compile[0]);
            }
            st[1].module = m->gm;
            ok = m->gm != VK_NULL_HANDLE;
        }
#endif
    } else {
        if (!m->fm) {
            m->fm = module(HLE_SHADER_FRAGMENT, m->fsrc, m->cache_only, &m->compile[1]);
        }
        st[0].module = m->fm;
        ok = m->fm != VK_NULL_HANDLE;
    }
    m->us[which] += g_get_monotonic_time() - t0;
    return ok ? HLE_PB_OK : m->compile[which] ? HLE_PB_COMPILE : HLE_PB_FAILED;
}

/* A pixel shader's text with the dither (psh.h HLE_DITHER_GLSL) on its
 * colour as main ends: the functions before main, the call before its last
 * brace (each generator's main is the text's last function) */
static bool dither_text(char *src, size_t cap, uint8_t mode)
{
    char *m = strstr(src, "void main()");
    char *e = strrchr(src, '}');
    const char *call = mode == 1 ? "  oColor.rgb = nvdither(oColor.rgb, vec3(1.0 / 31.0, 1.0 / 63.0, 1.0 / 31.0));\n"
                                 : "  oColor.rgb = nvdither(oColor.rgb, vec3(1.0 / 31.0));\n";
    const size_t fl = strlen(HLE_DITHER_GLSL), cl = strlen(call), n = strlen(src);
    if (!m || !e || e < m || n + fl + cl + 1 > cap) {
        return false;
    }
    const size_t mo = (size_t)(m - src), eo = (size_t)(e - src);
    memmove(src + eo + fl + cl, src + eo, n - eo + 1);      /* the last brace on */
    memmove(src + mo + fl, src + mo, eo - mo);              /* main after the function */
    memcpy(src + mo, HLE_DITHER_GLSL, fl);
    memcpy(src + eo + fl, call, cl);
    return true;
}

static bool insert_at(char *src, size_t cap, size_t at, const char *text)
{
    const size_t n = strlen(src), tl = strlen(text);
    if (n + tl + 1 > cap || at > n) {
        return false;
    }
    memmove(src + at + tl, src + at, n - at + 1);
    memcpy(src + at, text, tl);
    return true;
}
#ifdef XBASED_DOZEN

/* Points wider than a pixel on a device drawing every point one pixel wide
 * (HleCaps.point_quads: Dozen's D3D12, so the Xbox's): a geometry stage
 * makes each point of a list the square its vertex stage's gl_PointSize
 * asks for. The vertex stage's text gets that size's half in NDC (vPsz, at
 * location 28: the size over the target's scale and the points'
 * antialiasing one, console pixels on each axis, 2 x 1 antialiasing's
 * too, where gl_PointSize stays square), the geometry
 * stage the vertex stage's outputs (read from its declarations) for each
 * corner as they are, and the pixel stage's gl_PointCoord becomes the
 * corner's (vPointCoord, there too: 0, 0 at the top left, where the
 * flipped viewport puts NDC y 1). Culling is off for those draws, as for
 * points (hle_draw_cmd_draw). 1: the texts made so; 0: the vertex stage
 * writes no size (its points one pixel, as they are), nothing changed; -1: a
 * text had no room. */
static bool replace_all(char *src, size_t cap, const char *from, const char *to)
{
    const size_t fl = strlen(from), tl = strlen(to);
    for (char *p = strstr(src, from); p; p = strstr(p + tl, from)) {
        const size_t n = strlen(src);
        if (n - fl + tl + 1 > cap) {
            return false;
        }
        memmove(p + tl, p + fl, n - (size_t)(p - src) - fl + 1);
        memcpy(p, to, tl);
    }
    return true;
}

/* A geometry stage's inputs and outputs from the vertex stage's (vsrc: its
 * declarations), added to gsrc at n, and the text that gives a corner's
 * outputs (copy): a point's as they are; a line's (two) those at t along it,
 * the flat ones its last vertex's (vkdev.c's provoking vertex). gsrc's length
 * after them; 0: no room. */
static size_t quads_io(const char *vsrc, char *gsrc, size_t cap, size_t n, bool line, char *copy, size_t ccap)
{
    size_t cn = 0;
    copy[0] = 0;
    for (const char *l = vsrc; l && *l; l = strchr(l, '\n'), l = l ? l + 1 : NULL) {
        unsigned loc;
        int at = 0;
        if (sscanf(l, "layout(location = %u) %n", &loc, &at) != 1 || !at) {
            continue;
        }
        const char *q = l + at, *o = strstr(q, "out "), *e = strchr(q, ';'), *nl = strchr(q, '\n');
        if (!o || !e || (nl && (o > nl || e > nl)) || o < q) {
            continue;                   /* (an input, or not one declaration) */
        }
        char quals[32], type[32], name[64];
        const int ql = (int)(o - q);
        if (ql >= (int)sizeof(quals) || sscanf(o + 4, "%31s %63[A-Za-z0-9_]", type, name) != 2) {
            return 0;
        }
        memcpy(quals, q, (size_t)ql);
        quals[ql] = 0;
        n += (size_t)snprintf(gsrc + MIN(n, cap), n < cap ? cap - n : 0,
                              "layout(location = %u) in %s gIn%u[];\n"
                              "layout(location = %u) %sout %s %s;\n", loc, type, loc, loc, quals, type, name);
        cn += (size_t)snprintf(copy + MIN(cn, ccap), cn < ccap ? ccap - cn : 0,
                               !line ? "    %s = gIn%u[0];\n" : strstr(quals, "flat") ? "    %s = gIn%u[1];\n" :
                               "    %s = t == 0.0 ? gIn%u[0] : t == 1.0 ? gIn%u[1] : mix(gIn%u[0], gIn%u[1], t);\n",
                               name, loc, loc, loc, loc);
    }
    return n < cap && cn < ccap ? n : 0;
}

static int point_quads(char *vsrc, char *fsrc, char *gsrc, size_t cap)
{
    const char *ps = strstr(vsrc, "gl_PointSize = ");
    const char *semi = ps ? strchr(ps, ';') : NULL;
    const char *lay = strstr(vsrc, "\nlayout(");
    if (!semi || !lay || lay > ps) {
        return 0;
    }
    size_t n = (size_t)snprintf(gsrc, cap,
        "#version 450\n"
        "layout(points) in;\n"
        "layout(triangle_strip, max_vertices = 4) out;\n"
        "in gl_PerVertex { vec4 gl_Position; } gl_in[];\n"
        "out gl_PerVertex { vec4 gl_Position; };\n"
        "layout(location = 28) in vec2 gPsz[];\n"
        "layout(location = 28) out vec2 vPointCoord;\n");
    char copy[2048];
    n = quads_io(vsrc, gsrc, cap, n, false, copy, sizeof(copy));
    if (!n) {
        return -1;
    }
    n += (size_t)snprintf(gsrc + MIN(n, cap), n < cap ? cap - n : 0,
        "void main()\n"
        "{\n"
        "  vec4 p = gl_in[0].gl_Position;\n"
        "  vec2 h = gPsz[0] * p.w;\n"
        "  for (int i = 0; i < 4; i++) {\n"
        "    vec2 c = vec2(float(i & 1), float(i >> 1));\n"
        "    gl_Position = vec4(p.xy + (c * 2.0 - 1.0) * vec2(h.x, -h.y), p.zw);\n"
        "    vPointCoord = c;\n"
        "%s"
        "    EmitVertex();\n"
        "  }\n"
        "}\n", copy);
    if (n >= cap) {
        return -1;
    }
    /* the vertex stage's size, after its gl_PointSize, from a copy of it
     * (Dozen reads gl_PointSize as 1.0: D3D12 has no point size), the
     * declarations before its first, so ahead of every function */
    const size_t at_size = (size_t)(semi + 1 - vsrc), at_decl = (size_t)(lay + 1 - vsrc),
                 at_value = (size_t)(ps - vsrc) + strlen("gl_PointSize = ");
    if (!insert_at(vsrc, cap, at_size,
                   " vPsz = vec2(xbPsz) * abs(pc.vp) /\n"
                   "    (2.0 * float(max((pc.flags >> 16) & 255u, 1u)) * " HLE_POINT_AA_GLSL ");") ||
        !insert_at(vsrc, cap, at_value, "xbPsz = ") ||
        !insert_at(vsrc, cap, at_decl, "layout(location = 28) out vec2 vPsz;\nfloat xbPsz = 1.0;\n")) {
        return -1;
    }
    if (strstr(fsrc, "gl_PointCoord")) {
        const char *fl = strstr(fsrc, "\nlayout(");
        if (!fl || !replace_all(fsrc, cap, "gl_PointCoord", "vPointCoord") ||
            !insert_at(fsrc, cap, (size_t)(fl + 1 - fsrc), "layout(location = 28) in vec2 vPointCoord;\n")) {
            return -1;
        }
    }
    return 1;
}

/* Lines wider than a pixel on a device drawing every line one pixel wide
 * (HleCaps.line_quads: Dozen's D3D12, so the Xbox's; the key's LINE_QUADS):
 * a geometry stage makes each line the rectangle a host's wide lines are, as
 * long as the line and its width across. Ninja Gaiden Black's sparks, lines a
 * few pixels wide, were a third of their width at 3x and most of them missing
 * (#856). The vertex stage's text gets, after its own main (renamed, the same
 * length), the target's pixels to a unit of NDC and half the line's width in
 * them (vLin, at location 28; pc.mvp[1].z, hle_draw_cmd_draw). A line through
 * the eye's plane is cut in front of it, where its direction on the screen can
 * be told. Culling is off for those draws, as for lines. false: a text had no
 * room, or has no main. */
static bool line_quads(char *vsrc, char *gsrc, size_t cap)
{
    size_t n = (size_t)snprintf(gsrc, cap,
        "#version 450\n"
        "layout(lines) in;\n"
        "layout(triangle_strip, max_vertices = 4) out;\n"
        "in gl_PerVertex { vec4 gl_Position; } gl_in[];\n"
        "out gl_PerVertex { vec4 gl_Position; };\n"
        "layout(location = 28) in vec3 gLin[];\n");
    char copy[4096];
    n = quads_io(vsrc, gsrc, cap, n, true, copy, sizeof(copy));
    if (!n) {
        return false;
    }
    n += (size_t)snprintf(gsrc + n, cap - n,
        "void main()\n"
        "{\n"
        "  vec4 a = gl_in[0].gl_Position, b = gl_in[1].gl_Position;\n"
        "  float e = max(a.w, b.w) * 1e-4, ta = 0.0, tb = 1.0;\n"
        "  if (!(e > 0.0)) return;\n"
        "  if (a.w < e) ta = (e - a.w) / (b.w - a.w);\n"
        "  if (b.w < e) tb = (a.w - e) / (a.w - b.w);\n"
        "  vec4 p = ta == 0.0 ? a : mix(a, b, ta), q = tb == 1.0 ? b : mix(a, b, tb);\n"
        "  vec2 d = (q.xy / q.w - p.xy / p.w) * gLin[0].xy;\n"
        "  float l = length(d);\n"
        "  if (!(l > 0.0)) return;\n"
        "  vec2 h = vec2(-d.y, d.x) / l * gLin[0].z / gLin[0].xy;\n"
        "  for (int i = 0; i < 4; i++) {\n"
        "    float t = i < 2 ? ta : tb;\n"
        "    vec4 c = i < 2 ? p : q;\n"
        "    gl_Position = vec4(c.xy + ((i & 1) == 0 ? h : -h) * c.w, c.zw);\n"
        "%s"
        "    EmitVertex();\n"
        "  }\n"
        "}\n", copy);
    char *m = strstr(vsrc, "void main()");
    const char *lay = strstr(vsrc, "\nlayout(");
    if (n >= cap || !m || !lay || lay > m) {
        return false;
    }
    memcpy(m, "void xbln()", 11);
    /* (the interpreters' own vertex fetch has the block's mvp as words) */
    const char *w = strstr(vsrc, "uvec4 mvp[4];") ? "uintBitsToFloat(pc.mvp[1].z)" : "pc.mvp[1].z";
    const size_t vn = strlen(vsrc);
    if ((size_t)snprintf(vsrc + vn, cap - vn,
                         "layout(location = 28) out vec3 vLin;\n"
                         "void main() {\n"
                         "  xbln();\n"
                         "  vLin = vec3(vec2((pc.flags & %uu) != 0u ? 2.0 : 1.0, (pc.flags & %uu) != 0u ? 2.0 : 1.0) *\n"
                         "              float(max((pc.flags >> 16) & 255u, 1u)) / abs(pc.vp), %s);\n"
                         "}\n", HLE_AA_X2_FLAG, HLE_AA_Y2_FLAG, w) >= cap - vn) {
        return false;
    }
    return true;
}
#endif

/* Cylinder wrap (psh.h HLE_PSH_CYLWRAP): the vertex stage's coordinates of
 * the stages whose pixel stage wraps them, once more after its own main
 * (renamed, the same length) as vCyl0..3 (locations 24-27): wrapped into
 * 0..1 and half a unit on, which the rasterizer interpolates as it does
 * them (psh.c nvcyl picks one). Every vertex stage's text names its
 * coordinates vTex0..3 (vsh.c, ffhw.c). */
static bool cylwrap_text(char *vsrc, size_t cap, uint32_t input_tex)
{
    char *m = strstr(vsrc, "void main()");
    if (!m) {
        return false;
    }
    memcpy(m, "void xbmn()", 11);
    size_t n = strlen(vsrc);
    for (unsigned s = 0; s < 4; s++) {
        if ((input_tex >> (22 + 2 * s)) & 3u) {
            n += (size_t)snprintf(vsrc + MIN(n, cap), n < cap ? cap - n : 0,
                                  "layout(location = %u) out vec4 vCyl%u;\n", 24 + s, s);
        }
    }
    n += (size_t)snprintf(vsrc + MIN(n, cap), n < cap ? cap - n : 0, "void main() {\n  xbmn();\n");
    for (unsigned s = 0; s < 4; s++) {
        if ((input_tex >> (22 + 2 * s)) & 3u) {
            n += (size_t)snprintf(vsrc + MIN(n, cap), n < cap ? cap - n : 0,
                                  "  vCyl%u = vec4(fract(vTex%u.xy), fract(vTex%u.xy + 0.5));\n", s, s, s);
        }
    }
    n += (size_t)snprintf(vsrc + MIN(n, cap), n < cap ? cap - n : 0, "}\n");
    return n < cap;
}

/* key's pipeline: GLSL from the key (and the vertex program's tokens),
 * SPIR-V, the Vulkan pipeline. No render-thread state: the workers and the
 * prebuild run it too. cache_only: SPIR-V from the disk cache and the
 * pipeline from the driver's cache, HLE_PB_COMPILE when either would compile. */
static HlePbResult pipeline_build_now(const void *key, const uint32_t *tok, uint32_t nslots,
                                      bool cache_only, VkPipeline *out);

static HlePbResult pipeline_build(const void *key, const uint32_t *tok, uint32_t nslots,
                                  bool cache_only, VkPipeline *out)
{
    *out = VK_NULL_HANDLE;
    if (cache_only && !g_hvk.caps.cache_control) {
        return HLE_PB_COMPILE;
    }
#ifdef XBASED_DEVCTL
    const int64_t dc_t0 = hle_pipe_on_worker() ? 0 : hle_now_ns();
#endif
    if (t_uber) {
        hle_pcache_own(true);           /* (the interpreters': their own caches, every title's) */
    }
    const HlePbResult r = pipeline_build_now(key, tok, nslots, cache_only, out);
    if (t_uber) {
        hle_pcache_own(false);
    }
#ifdef XBASED_DEVCTL
    if (dc_t0) {
        g_dc_build_ns += (uint64_t)(hle_now_ns() - dc_t0);
    }
#endif
    hle_drvcrash_text_set(0);
    return r;
}

/* (no dynamic vertex input) the interpreters' vertex stage for layout vi: the
 * locations it reads as integers (uber_int_class) declared so, each made the
 * float vin[] the text reads as the scaled formats give it */
static bool uber_typed_vin(char *src, size_t cap, const ViKey *vi)
{
    unsigned cls[16] = { 0 };
    bool any = false;
    for (uint32_t i = 0; i < vi->nattr; i++) {
        const unsigned c = uber_int_class((VkFormat)vi->fmt[i]);
        cls[vi->loc[i] & 15] = c;
        any |= c != 0;
    }
    if (!any) {
        return true;
    }
    static const char k_decl[] = "layout(location = 0) in vec4 vin[16];\n", k_main[] = "void main() {\n";
    char *d = strstr(src, k_decl), *m = strstr(src, k_main);
    if (!d || !m || m < d) {
        return false;
    }
    char head[1024], init[512];
    size_t hl = 0, il = 0;
    for (unsigned l = 0; l < 16; l++) {
        static const char *const k_t[3] = { "vec4", "ivec4", "uvec4" };
        hl += (size_t)snprintf(head + hl, sizeof(head) - hl, "layout(location = %u) in %s vin%u;\n", l, k_t[cls[l]], l);
        il += (size_t)snprintf(init + il, sizeof(init) - il, "  vin[%u] = vec4(vin%u);\n", l, l);
    }
    snprintf(head + hl, sizeof(head) - hl, "vec4 vin[16];\n");
    const size_t at_main = (size_t)(m - src) + strlen(k_main), at_decl = (size_t)(d - src);
    if (!insert_at(src, cap, at_main, init)) {
        return false;
    }
    memmove(src + at_decl, src + at_decl + strlen(k_decl), strlen(src + at_decl + strlen(k_decl)) + 1);
    return insert_at(src, cap, at_decl, head);
}

static HlePbResult pipeline_build_now(const void *key, const uint32_t *tok, uint32_t nslots,
                                      bool cache_only, VkPipeline *out)
{
    const PipeKey *k = key;
    enum { SRC_MAX = 65536 };
    g_autofree char *vsrc = g_malloc(SRC_MAX), *fsrc = g_malloc(SRC_MAX);
    /* the interpreters' (t_uber): their texts, the key's state */
    const bool uber = t_uber, have = uber && t_have;
    if (uber) {
        snprintf(vsrc, SRC_MAX, "%s", g_ub.vsrc);
        snprintf(fsrc, SRC_MAX, "%s", g_ub.fsrc[hle_uber_fs_depth(&k->pk)][hle_uber_fs_form(&k->pk)]);
        if (!g_hvk.caps.vids && !g_ub.pull && !uber_typed_vin(vsrc, SRC_MAX, &k->vi)) {
            return HLE_PB_FAILED;
        }
    }
    /* a program's tokens, or a fixed-function draw's key (ffhw.h) */
    if (uber) {
    } else if (!tok || !(hle_ffhw_is(tok, nslots) ? hle_ffhw_glsl(tok, nslots, &k->vk, pts(k) >= 0, vsrc, SRC_MAX)
                                                  : hle_vsh_glsl(tok, nslots, &k->vk, pts(k), vsrc, SRC_MAX))) {
        hle_log("xbased-hle-pipe", "vertex shader %016llx: %s", (unsigned long long)k->vsh,
                tok ? "translation failed" : "program unknown");
        return HLE_PB_FAILED;
    }
    unsigned unsup = 0;
    if (uber) {
    } else if (k->psh ? !hle_psh_glsl(&k->pk, fsrc, SRC_MAX, &unsup)
               : !hle_ff_ps_glsl(&k->ps, fsrc, SRC_MAX)) {
        hle_log("xbased-hle-pipe", "pixel shader (%s, vsh=%016llx): translation failed",
                k->psh ? "combiners" : "stages", (unsigned long long)k->vsh);
        return HLE_PB_FAILED;
    }
    if (!uber && k->psh && (k->pk.input_tex & HLE_PSH_CYLWRAP) &&
        !cylwrap_text(vsrc, SRC_MAX, k->pk.input_tex)) {
        hle_log("xbased-hle-pipe", "vertex shader %016llx: no room for the cylinder wrap",
                (unsigned long long)k->vsh);
        return HLE_PB_FAILED;
    }
#ifdef XBASED_DOZEN
    /* a point list's points as squares where the device draws them a pixel
     * wide (point_quads) */
    g_autofree char *gsrc = NULL;
    if (g_hvk.caps.point_quads && (k->topo_class & 0xFF) == 0) {
        gsrc = g_malloc(SRC_MAX);
        const int pq = point_quads(vsrc, fsrc, gsrc, SRC_MAX);
        if (pq < 0) {
            hle_log("xbased-hle-pipe", "point quads: no room in the texts");
            return HLE_PB_FAILED;
        }
        if (!pq) {
            g_free(gsrc);
            gsrc = NULL;
        }
    } else if (k->topo_class & LINE_QUADS) {
        gsrc = g_malloc(SRC_MAX);
        if (!line_quads(vsrc, gsrc, SRC_MAX)) {
            hle_log("xbased-hle-pipe", "line quads: no room in the texts");
            return HLE_PB_FAILED;
        }
    }
#endif
    if (!uber && k->pk.dither && !dither_text(fsrc, SRC_MAX, k->pk.dither)) {
        hle_log("xbased-hle-pipe", "pixel shader: no room for the dither");
        return HLE_PB_FAILED;
    }
    if (g_hle_glsl_fixed && !hle_glsl_fixed_slots(fsrc, SRC_MAX)) {
        hle_log("xbased-hle-pipe", "pixel shader: too long for the draw set's places");
        return HLE_PB_FAILED;
    }
    if (g_hle_glsl_lodb && !hle_glsl_lod_bias(fsrc, SRC_MAX)) {
        hle_log("xbased-hle-pipe", "pixel shader: its LOD bias not written");
        return HLE_PB_FAILED;
    }
    /* A draw that writes no colour (shadow volumes counting in the stencil,
     * depth alone) needs none computed, unless its stage drops pixels or
     * gives their depth: every such draw's stage is one, with nothing in it.
     * On Intel's driver (UHD 730, 101.7095) the black a shadow volume's stage
     * gave seems to land in the picture here and there in spite of the write
     * mask: OutRun 2006's car leaves black specks at its volume's corners on
     * the road, coming and going (#831). The same picture elsewhere, and on
     * AMD the same time. */
    if (!uber && (!(k->wmask & 0xF) || !k->cfmt) && !strstr(fsrc, "discard") && !strstr(fsrc, "gl_FragDepth")) {
        snprintf(fsrc, SRC_MAX, "#version 450\nvoid main() {}\n");
    }
#ifdef XBASED_DEVCTL
    if (t_devtexts) {                   /* (dev control: the texts, nothing built) */
        char tp[640];
        snprintf(tp, sizeof(tp), "%s.vert", t_devtexts);
        FILE *tf = fopen(tp, "w");
        if (tf) {
            fputs(vsrc, tf);
            fclose(tf);
        }
        snprintf(tp, sizeof(tp), "%s.frag", t_devtexts);
        tf = fopen(tp, "w");
        if (tf) {
            fputs(fsrc, tf);
            fclose(tf);
        }
#ifdef XBASED_DOZEN
        if (gsrc) {
            snprintf(tp, sizeof(tp), "%s.geom", t_devtexts);
            tf = fopen(tp, "w");
            if (tf) {
                fputs(gsrc, tf);
                fclose(tf);
            }
        }
#endif
        return HLE_PB_FAILED;
    }
#endif
    /* one that crashed this GPU's driver in an earlier run is not given to it
     * (drvcrash.h): a stage's text, or the two and the state where they are
     * built as one; this thread's for the crash handler */
    const uint64_t vs_text = key_hash(vsrc, strlen(vsrc)), fs_text = key_hash(fsrc, strlen(fsrc)),
                   text = vs_text ^ (fs_text * 31) ^ (uber ? 0 : key_hash(k, g_key_bytes) * 0x9E3779B97F4A7C15ull);
    if (hle_drvcrash_text_blocked(vs_text) || hle_drvcrash_text_blocked(fs_text) || hle_drvcrash_text_blocked(text)) {
        HLE_RUN_STATIC(unsigned, told, 0)
        if (told++ < 8) {
            hle_log("xbased-hle-pipe", "pipeline %016llx not built%s: it crashed this driver in an earlier run",
                    (unsigned long long)key_hash(k, g_key_bytes), uber ? " (interpreters)" : "");
        }
        return HLE_PB_FAILED;
    }
    hle_drvcrash_text_set(text);
    if (unsup && !cache_only) {
        hle_log("xbased-hle-pipe", "pixel shader: texture modes %x sampled as PROJECT2D "
                "(modes 0x%05x)", unsup, k->pk.tex_modes);
    }
    if (pslog_on() && k->psh && !cache_only && !uber) {  /* XBASED_HLE_PSLOG=1: combiner programs */
        const HlePshKey *q = &k->pk;
        hle_log("xbased-hle-pipe", "psh count=%x tex=%05x in=%x dot=%x cmp=%x final=%08x/%08x "
                "fog=%u atest=%u/%u", q->count, q->tex_modes, q->input_tex, q->dot_map,
                q->compare, q->final_abcd, q->final_efg, q->fog, q->alpha_test, q->alpha_func);
        for (unsigned s = 0; s < (q->count & 0xFF) && s < 8; s++) {
            hle_log("xbased-hle-pipe", "  stage %u rgb %08x -> %05x  alpha %08x -> %05x", s,
                    q->rgb_in[s], q->rgb_out[s], q->alpha_in[s], q->alpha_out[s]);
        }
    }
    int64_t t0 = g_get_monotonic_time();
    /* The shader modules are made as the build needs them (ModCtx): none for a
     * part the libraries already hold (gpl.h), so a pipeline linked from parts it
     * has costs no SPIR-V (each stage's was a few milliseconds of glslang's at a
     * new pipeline's first draw, cold) */
#ifdef XBASED_DOZEN
    ModCtx mc = { .vsrc = vsrc, .fsrc = fsrc, .gsrc = gsrc, .cache_only = cache_only };
    /* (gpl.c: the vertex part's key, its geometry stage's) */
    const uint64_t gs_hash = gsrc ? key_hash(gsrc, strlen(gsrc)) : 0;
    VkPipeline p = VK_NULL_HANDLE;
    VkResult vr = VK_SUCCESS;
    double parts_ms = -1;               /* linked from libraries: the time building parts */
    {
        /* the vertex stage, the point quads' geometry stage, the pixel stage (fi) */
        VkPipelineShaderStageCreateInfo st[3] = {
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
              .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = VK_NULL_HANDLE, .pName = "main" },
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
              .stage = gsrc ? VK_SHADER_STAGE_GEOMETRY_BIT : VK_SHADER_STAGE_FRAGMENT_BIT,
              .module = VK_NULL_HANDLE, .pName = "main" },
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
              .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = VK_NULL_HANDLE, .pName = "main" },
        };
        const unsigned fi = gsrc ? 2 : 1;
#else
    ModCtx mc = { .vsrc = vsrc, .fsrc = fsrc, .cache_only = cache_only };
    const uint64_t gs_hash = 0;         /* (gpl.c: the vertex part's key; no geometry stage here) */
    VkPipeline p = VK_NULL_HANDLE;
    VkResult vr = VK_SUCCESS;
    double parts_ms = -1;               /* linked from libraries: the time building parts */
    {
        VkPipelineShaderStageCreateInfo st[2] = {
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
              .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = VK_NULL_HANDLE, .pName = "main" },
            { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
              .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = VK_NULL_HANDLE, .pName = "main" },
        };
#endif
        static const VkPrimitiveTopology k_class[3] = {
            VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
            VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
        VkPipelineInputAssemblyStateCreateInfo ia = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = k_class[k->topo_class & 0xFF] };
        VkPipelineViewportStateCreateInfo vp = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            .viewportCount = 1, .scissorCount = 1 };
        VkPipelineRasterizationStateCreateInfo rs = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            /* without depthClamp the vertex shader clamps (HLE_ZCLAMP_GLSL) */
            .depthClampEnable = k->vk.zclamp && g_hvk.caps.depth_clamp,
            .polygonMode = ((k->topo_class >> 8) & 3) == 1 ? VK_POLYGON_MODE_LINE :
                           ((k->topo_class >> 8) & 3) == 2 ? VK_POLYGON_MODE_POINT :
                           VK_POLYGON_MODE_FILL,
            .lineWidth = (k->topo_class & 0xFF) && (k->topo_class >> 16) ? (float)(k->topo_class >> 16) / 8.0f
                                                                         : 1.0f };
#ifdef XBASED_DOZEN
        if (gsrc) {
            rs.polygonMode = VK_POLYGON_MODE_FILL;  /* (the quads are points or lines: no fill mode) */
        }
#endif
        VkPipelineMultisampleStateCreateInfo ms = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
        VkPipelineDepthStencilStateCreateInfo ds = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
            /* all dynamic, but a driver may key on the static masks: with zero
             * write masks DOA3's colour-masked stencil pass (planar shadows:
             * INVERT, then EQUAL) left the stencil unchanged */
            .front = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                       VK_COMPARE_OP_ALWAYS, 0xFF, 0xFF, 0 },
            .back = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                      VK_COMPARE_OP_ALWAYS, 0xFF, 0xFF, 0 } };
        VkPipelineColorBlendAttachmentState ba = {
            .blendEnable = k->blend_en,
            .srcColorBlendFactor = blend_factor(k->src), .dstColorBlendFactor = blend_factor(k->dst),
            .colorBlendOp = blend_op(k->op),
            .srcAlphaBlendFactor = blend_factor(k->src), .dstAlphaBlendFactor = blend_factor(k->dst),
            .alphaBlendOp = blend_op(k->op), .colorWriteMask = k->wmask & 0xF };
        VkPipelineColorBlendStateCreateInfo cb = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .logicOpEnable = LOGIC_OP(k), .logicOp = LOGIC_OP(k) ? (VkLogicOp)(k->op & 0xF) : VK_LOGIC_OP_COPY,
            .attachmentCount = k->cfmt ? 1 : 0, .pAttachments = &ba };
        VkDynamicState dyn[] = {
            VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
            VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
            VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
            VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
            VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
            VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
            VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT,
            VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
            VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,  /* strip batches (batch.c) */
            /* the interpreters' with every state dynamic (g_ub.dyn): the last DYN_UB */
            VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT, VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT,
            VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT, VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT,
            VK_DYNAMIC_STATE_POLYGON_MODE_EXT, VK_DYNAMIC_STATE_LINE_WIDTH,
            VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR,     /* (the interpreters', where there is one) */
        };
        enum { DYN_UB = 6, DYN_OWN = ARRAY_SIZE(dyn) - DYN_UB - 1 };
        VkPipelineDynamicStateCreateInfo dy = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
            .dynamicStateCount = DYN_OWN + (uber && g_ub.dyn ? DYN_UB : 0), .pDynamicStates = dyn };
        if (uber && g_hvk.caps.coarse) {
            dyn[dy.dynamicStateCount++] = VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR;
        }
        /* no dynamic vertex input: the key's layout, the strides dynamic
         * (k->vi is only there then: the key ends before it, g_key_bytes) */
        VkVertexInputBindingDescription vb[HLE_DRAW_MAX_BIND];
        VkVertexInputAttributeDescription va[HLE_DRAW_ATTRS];
        VkPipelineVertexInputStateCreateInfo vis = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .pVertexBindingDescriptions = vb, .pVertexAttributeDescriptions = va };
        if (!g_hvk.caps.vids) {
            vis.vertexBindingDescriptionCount = MIN(k->vi.nbind, (uint32_t)HLE_DRAW_MAX_BIND);
            vis.vertexAttributeDescriptionCount = MIN(k->vi.nattr, (uint32_t)HLE_DRAW_ATTRS);
            for (uint32_t i = 0; i < vis.vertexBindingDescriptionCount; i++) {
                vb[i] = (VkVertexInputBindingDescription){ i, 0, VK_VERTEX_INPUT_RATE_VERTEX };
            }
            for (uint32_t i = 0; i < vis.vertexAttributeDescriptionCount; i++) {
                va[i] = (VkVertexInputAttributeDescription){
                    k->vi.loc[i], k->vi.bind[i], (VkFormat)k->vi.fmt[i], k->vi.off[i] };
            }
            for (size_t i = 0; i < ARRAY_SIZE(dyn); i++) {
                if (dyn[i] == VK_DYNAMIC_STATE_VERTEX_INPUT_EXT) {
                    dyn[i] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE;
                }
            }
        }
        /* no extended dynamic state: the key's (k->ds, there only then) */
        if (!g_hvk.caps.eds1 || !g_hvk.caps.eds2) {
            uint32_t n = 0;
            for (size_t i = 0; i < DYN_OWN; i++) {
                if (dyn_kept(dyn[i])) {
                    dyn[n++] = dyn[i];
                }
            }
            dy.dynamicStateCount = n;
        }
        if (!g_hvk.caps.eds1) {
            const DsKey *d = &k->ds;
            ia.topology = (VkPrimitiveTopology)d->topo;
            rs.cullMode = d->cull;
            rs.frontFace = (VkFrontFace)d->ff;
            ds.depthTestEnable = d->zt;
            ds.depthWriteEnable = d->zw;
            ds.depthCompareOp = (VkCompareOp)d->zop;
            ds.stencilTestEnable = d->stn;
            ds.front.failOp = ds.back.failOp = (VkStencilOp)d->sop[0];
            ds.front.passOp = ds.back.passOp = (VkStencilOp)d->sop[1];
            ds.front.depthFailOp = ds.back.depthFailOp = (VkStencilOp)d->sop[2];
            ds.front.compareOp = ds.back.compareOp = (VkCompareOp)d->sop[3];
            for (uint32_t i = 0; !g_hvk.caps.vids && i < vis.vertexBindingDescriptionCount; i++) {
                vb[i].stride = d->stride[i];
            }
        }
        if (!g_hvk.caps.eds2) {
            rs.depthBiasEnable = k->ds.bias;    /* primitive restart off: no strip batches */
        }
#ifdef XBASED_DOZEN
        ds.front.compareMask = ds.back.compareMask = k->ds.smask;
        ds.front.writeMask = ds.back.writeMask = k->ds.swmask;
        rs.depthBiasConstantFactor = k->ds.zofs;
        rs.depthBiasSlopeFactor = k->ds.zslope;
#endif
        VkFormat cf = (VkFormat)k->cfmt, df = (VkFormat)k->dfmt;
        bool stencil = df == VK_FORMAT_D24_UNORM_S8_UINT || df == VK_FORMAT_D32_SFLOAT_S8_UINT;
        VkPipelineRenderingCreateInfo ri = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
            .colorAttachmentCount = cf ? 1 : 0, .pColorAttachmentFormats = &cf,
            .depthAttachmentFormat = df,
            .stencilAttachmentFormat = stencil ? df : VK_FORMAT_UNDEFINED };
        VkGraphicsPipelineCreateInfo gci = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
#ifdef XBASED_DOZEN
            .stageCount = fi + 1, .pStages = st, .pInputAssemblyState = &ia,
#else
            .stageCount = 2, .pStages = st, .pInputAssemblyState = &ia,
#endif
            .pVertexInputState = g_hvk.caps.vids ? NULL : &vis,
            .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
            .pDepthStencilState = &ds, .pColorBlendState = &cb, .pDynamicState = &dy,
            .layout = uber ? g_ub.layout : g_dr.layout };
        if (cache_only) {
            gci.flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        }
        /* its draws sample their own target (a record from a device with feedback loops:
         * built as any other) */
        const VkPipelineCreateFlags loopf = (k->wmask & HLE_WMASK_LOOP) && g_hvk.caps.fbloop
                                                ? VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT : 0;
        gci.flags |= loopf;
        bool linked = false;
        if (hle_gpl_on()) {
            /* from its parts (gpl.h), each keyed by what it is made of: the
             * vertex part by the vertex (and geometry) stage's text and the
             * rasterizer's state, the pixel part by its text (the depth and
             * multisample state are the same for all), the output by the
             * blend and the formats */
            struct { uint32_t clamp, poly, cons, wm; float lw, consx; uint64_t gs; } rk;
            memset(&rk, 0, sizeof(rk));
            rk.clamp = rs.depthClampEnable;
            rk.poly = rs.polygonMode;
            rk.cons = rs.pNext != NULL;     /* (no conservative raster nor W-mode key here: 0) */
            rk.lw = rs.lineWidth;
            rk.gs = gs_hash;
            struct { VkPipelineColorBlendAttachmentState ba; uint32_t n, cf, df, lop; } ok;
            memset(&ok, 0, sizeof(ok));
            ok.ba = ba;
            ok.n = cb.attachmentCount;
            ok.cf = (uint32_t)cf;
            ok.df = (uint32_t)df;
            ok.lop = LOGIC_OP(k) ? k->op : 0;
            /* (the stages' modules made as their parts are: mods_make) */
#ifdef XBASED_DOZEN
            const VkPipelineShaderStageCreateInfo pre_st[2] = { st[0], st[1] };
#else
            const VkPipelineShaderStageCreateInfo pre_st[1] = { st[0] };
#endif
            /* (the interpreters' parts their own: their layout) */
            const HleGplDesc gd = {
                .vi_key = (uint64_t)ia.topology + 1 + (uber ? 0x100 : 0),
                .pre_key = vs_text ^ (key_hash(&rk, sizeof(rk)) * 31),
                .vs_text = vs_text, .fs_key = fs_text,
                .out_key = key_hash(&ok, sizeof(ok)) ^ (uber ? 0x9E3779B97F4A7C15ull : 0) ^
                           (loopf ? 0xC2B2AE3D27D4EB4Full : 0),
                .out_flags = loopf,
#ifdef XBASED_DOZEN
                .pre_stages = pre_st, .npre_stages = fi, .fs_stage = &st[fi],
#else
                .pre_stages = pre_st, .npre_stages = 1, .fs_stage = &st[1],
#endif
                .vis = &vis, .ia = &ia, .vp = &vp, .rs = &rs, .ms = &ms, .ds = &ds, .cb = &cb,
                .dy = &dy, .ri = &ri, .pre_next = ri.pNext, .layout = uber ? g_ub.layout : g_dr.layout,
                .make = mods_make, .make_ctx = &mc, .have_only = have, .own = uber != 0 };
            double pms = 0;
            const HlePbResult gr = hle_gpl_build(&gd, cache_only, !hle_pipe_on_worker(), &p, &pms);
            if (gr != HLE_PB_FAILED) {          /* (failed: built whole below) */
                linked = true;
                parts_ms = pms;
                vr = gr == HLE_PB_OK ? VK_SUCCESS : VK_PIPELINE_COMPILE_REQUIRED;
            }
        }
        if (!linked && have) {
            vr = VK_ERROR_INITIALIZATION_FAILED;    /* (no whole build at a draw) */
        } else if (!linked) {
            /* whole: every stage's module */
#ifdef XBASED_DOZEN
            const bool mv = mods_make(&mc, 0, &st[0]) == HLE_PB_OK, mf = mv && mods_make(&mc, 1, &st[fi]) == HLE_PB_OK;
#else
            const bool mv = mods_make(&mc, 0, &st[0]) == HLE_PB_OK, mf = mv && mods_make(&mc, 1, &st[1]) == HLE_PB_OK;
#endif
            hle_drvcrash_build_enter();
            vr = mv && mf ? T.vkCreateGraphicsPipelines(g_hvk.dev, hle_pcache_get(), 1, &gci, NULL, &p)
                          : VK_ERROR_INITIALIZATION_FAILED;
            hle_drvcrash_build_leave();
        }
        if (vr != VK_SUCCESS) {
            p = VK_NULL_HANDLE;
        } else if (!cache_only) {
            hle_pcache_compiled();      /* after a cache-only try failed (but async off) */
        }
    }
    VkShaderModule vm = mc.vm, fm = mc.fm;
    if (vm) {
        T.vkDestroyShaderModule(g_hvk.dev, vm, NULL);
    }
#ifdef XBASED_DOZEN
    if (mc.gm) {
        T.vkDestroyShaderModule(g_hvk.dev, mc.gm, NULL);
    }
#endif
    if (fm) {
        T.vkDestroyShaderModule(g_hvk.dev, fm, NULL);
    }
    const bool compile = mc.compile[0] || mc.compile[1];
    if ((cache_only || have) && (compile || vr == VK_PIPELINE_COMPILE_REQUIRED)) {
        return HLE_PB_COMPILE;          /* not logged: built now or by the workers */
    }
    hle_log("xbased-hle-pipe", "pipeline %016llx vsh=%016llx in=%x %s=%u %s in %.1f ms "
#ifdef XBASED_DOZEN
            "(spirv %.1f%s)%s%s%s",
#else
            "(spirv %.1f%s)%s%s",
#endif
            (unsigned long long)key_hash(k, g_key_bytes), (unsigned long long)k->vsh,
            k->vk.in_mask, k->psh ? "combiners" : "stages",
            k->psh ? k->pk.count & 0xFF : 0, p ? "ok" : "FAILED",
            (g_get_monotonic_time() - t0) / 1000.0, (mc.us[0] + mc.us[1]) / 1000.0,
            parts_ms < 0 ? "" : parts_ms < 0.05 ? ", linked" : ", parts built",
#ifdef XBASED_DOZEN
            cache_only ? " from the cache" : t_ahead ? " ahead" : "", uber ? ", interpreters" : "",
            gsrc ? ", points or lines as quads" : "");
#else
            cache_only ? " from the cache" : t_ahead ? " ahead" : "", uber ? ", interpreters" : "");
#endif
    if (!p) {
        if (tok && mc.vbad) {
            /* the program's tokens, for hle_vshgen (a broken translation) */
            hle_log("xbased-hle-pipe", "vtok %016llx slots=%u", (unsigned long long)k->vsh,
                    nslots);
            for (uint32_t i = 0; i < nslots; i++) {
                hle_log("xbased-hle-pipe", "  vtok %u: %08x %08x %08x %08x", i, tok[4 * i],
                        tok[4 * i + 1], tok[4 * i + 2], tok[4 * i + 3]);
            }
        }
        return HLE_PB_FAILED;
    }
    *out = p;
    return HLE_PB_OK;
}

static void pipe_async_init(void)
{
    /* the record's key size too, and its own record (a device's keys are
     * one kind, unless debug.xbased.caps changes it) */
    HLE_BUILD_BUG_ON(_Alignof(ViKey) != 8);
    HLE_BUILD_BUG_ON(_Alignof(DsKey) != 8);
    /* up to vi: the key as it was before vi (8-aligned for its uint64_t) */
    HLE_BUILD_BUG_ON(offsetof(PipeKey, vi) !=
                     ((offsetof(PipeKey, pk) + sizeof(HlePshKey) + 7) & ~(size_t)7));
    /* up to ds: the key as it was before ds */
    HLE_BUILD_BUG_ON(offsetof(PipeKey, ds) != offsetof(PipeKey, vi) + sizeof(ViKey));
    /* The record outlives the app's versions (its keys built again by each,
     * pipeasync.c): a key that changes (these sizes, or what its bytes mean)
     * takes REC_VERSION up there, and these with it. */
#ifdef XBASED_DOZEN
    HLE_BUILD_BUG_ON(sizeof(PipeKey) != 720);
    HLE_BUILD_BUG_ON(sizeof(DsKey) != 104);
#else
    HLE_BUILD_BUG_ON(sizeof(PipeKey) != 704);
    HLE_BUILD_BUG_ON(sizeof(DsKey) != 88);
#endif
    HLE_BUILD_BUG_ON(sizeof(HlePshKey) != 192);
    HLE_BUILD_BUG_ON(sizeof(ViKey) != 144);
    const HleCaps *c = &g_hvk.caps;
    g_key_bytes = !c->eds1 || !c->eds2 ? sizeof(PipeKey)
                  : c->vids ? offsetof(PipeKey, vi) : offsetof(PipeKey, ds);
#ifdef XBASED_DOZEN
    g_key_bytes = sizeof(PipeKey);      /* DsKey's masks and offsets always the pipeline's there */
#endif
    static char variant[16];            /* (the device's: the same each time) */
    snprintf(variant, sizeof(variant), "%s%s%s", c->vids ? "" : "-vi", c->eds1 ? "" : "-e1",
             c->eds2 ? "" : "-e2");
    hle_pipe_init(g_key_bytes, pipeline_build, variant);
}

/* A prebuilt pipeline into the table (the boot thread, before the run's
 * decoder: the render thread idle till its first record) */
static void prebuild_add(uint64_t h, VkPipeline p)
{
    if (pipe_lookup(h) >= 0 || g_dr.npipes >= HLE_MAX_PIPES) {
        T.vkDestroyPipeline(g_hvk.dev, p, NULL);
        return;
    }
    pipe_add(h, p, PIPE_PREBUILT);
    g_dr.prebuilt++;
}

/* The warm-up (built whole): the states of the title's recorded pipelines by
 * their stages, the pairs most used first, and for each pair with a stage not
 * compiled yet its pipeline, by the look-ahead's threads behind their own
 * work. Dolphin precompiles its ubershaders' pipelines so (for the states it
 * saw before, and a few to have the driver's shaders compiled): the states
 * after are made at their draws (uber_pipe_q). */
typedef struct UbWarm {
    PipeKey k;
    uint64_t stk;
    unsigned n;
} UbWarm;

typedef struct UbWarmSet {
    UbWarm *a;
    unsigned n, cap, keys;
} UbWarmSet;

static void ub_warm_one(const void *key, const uint32_t *tok, uint32_t ns, void *u)
{
    UbWarmSet *w = u;
    /* a recorded key holds g_key_bytes, the part before vi where the device
     * takes the vertex layout and the depth states at the draw: a whole key
     * copied from it (uber_key, the set's) read past its end, a crash at boot
     * when that end met the end of the heap's pages (Splinter Cell, #668) */
    PipeKey full;
    memset(&full, 0, sizeof(full));
    memcpy(&full, key, g_key_bytes);
    const PipeKey *kf = &full;
    if (!uber_key_ok(kf, tok, ns)) {
        return;
    }
    PipeKey v;
    uint64_t h, stk;
    if (!uber_key(kf, &v, &h, &stk)) {
        return;
    }
    w->keys++;
    for (unsigned i = 0; i < w->n; i++) {
        if (w->a[i].stk == stk) {
            w->a[i].n++;
            return;
        }
    }
    if (w->n == w->cap) {
        w->cap = w->cap ? 2 * w->cap : 64;
        w->a = g_renew(UbWarm, w->a, w->cap);
    }
    w->a[w->n++] = (UbWarm){ .k = *kf, .stk = stk, .n = 1 };
}

static int ub_warm_most(const void *a, const void *b)
{
    const UbWarm *x = a, *y = b;
    return x->n < y->n ? 1 : x->n > y->n ? -1 : 0;
}

static void uber_warm_record(void)
{
    UbWarmSet w = { 0 };
    hle_pipe_each(ub_warm_one, &w);
    qsort(w.a, w.n, sizeof(*w.a), ub_warm_most);
    unsigned q = 0;
    for (unsigned i = 0; i < w.n; i++) {
        const uint8_t *st = ub_stage(w.a[i].stk, false);
        if (st && *st == UB_STAGE_WARM) {
            continue;                   /* (compiled) */
        }
        if (!st || !*st) {
            uber_pipe_q(&w.a[i].k, true);
            q++;
        }
        uber_pipe_q(&w.a[i].k, false);  /* (ahead of the warm-up's rest: uber_warm_wait) */
    }
    hle_log("xbased-hle-pipe", "interpreter pipelines: warm-up of %u for the %u recorded keys they draw (%u pairs "
            "of stages)", q, w.keys, w.n);
    g_free(w.a);
}

/* (before a run's first draw) the interpreters its title's record has draws
 * for and the basic ones, waited for: a game started before they were
 * compiled had things missing in its first seconds. From the driver's cache
 * they are there at once; the Xbox's driver keeps none and compiles them at
 * every start of the app (0.7 s each, from its first screen on: hle_draw_warm),
 * so a game started right after it waits for those left. A bound, for a host
 * that takes far longer. */
#ifdef __ANDROID__
#define UB_WAIT_MS 10000
#else
#define UB_WAIT_MS 20000
#endif
static void uber_warm_wait(void)
{
    const int64_t t0 = g_get_monotonic_time();
    unsigned n = 0, left;
    for (;;) {
        g_ub.swap = ~0ull;              /* (no frame yet: collected at once) */
        ahead_collect();
        left = 0;
        for (unsigned i = 0; i < UB_PIPES; i++) {
            const UbPipe *u = &g_ub.pipes[i];
            if (u->key && u->state == UB_BUILDING) {
                const int a = g_ub.whole ? ub_stage_at(u->stk, false) : -1;
                left += !u->bg || (a >= 0 && !g_ub.stage[a].bg);
            }
        }
        n = MAX(n, left);
        if (!left || g_get_monotonic_time() - t0 > UB_WAIT_MS * 1000ll) {
            break;
        }
        g_usleep(2000);
    }
    if (n) {
        hle_log("xbased-hle-pipe", "interpreter pipelines: %u waited for before the first draw, %.0f ms%s", n,
                (g_get_monotonic_time() - t0) / 1000.0, left ? " (not all there)" : "");
    }
}

/* At the app's start, its first screen up (nc_hle_warm; any thread, no run):
 * the interpreters built before the first game, from their own cache in
 * later starts. A game started at once has them built beside it. */
void hle_draw_warm(void)
{
    const int dbg = uber_debug();
    if (dbg == 0 || !g_dr.ready || !uber_setup()) {
        return;
    }
    uber_warm_forms(false);
}

void hle_draw_prebuild(void)
{
    const HleXbeInfo *x = &g_hle.title.xbe;
    if (x->title_id) {
        hle_pipe_title(x->title_id, x->timedate);
        if (g_ub.on && g_ub.whole) {
            uber_warm_record();
        }
    }
    if (g_ub.on) {
        /* the interpreters' parts from before the game's first draw (their first build is
         * the driver's half a second), the app's start's (hle_draw_warm) if it had time */
        uber_warm_forms(true);          /* (after the title's own) */
    }
    if (x->title_id) {
        /* half the table at most: the session's new pipelines keep the rest */
        hle_pipe_prebuild(HLE_MAX_PIPES / 2, prebuild_add);
    }
    if (g_ub.on) {
        uber_warm_wait();               /* (compiled beside the prebuild's: what is left) */
    }
}

/* ---- draw ---------------------------------------------------------------------- */

void hle_draw_cmd_state(const HleCmdState *s)
{
    g_dr.st = *s;
    g_dr.st_valid = true;
}

void hle_draw_cmd_state_part(const HleCmdStatePart *p)
{
    if (g_dr.st_valid && p->off < sizeof(g_dr.st) && p->len <= sizeof(g_dr.st) - p->off) {
        memcpy((uint8_t *)&g_dr.st + p->off, p + 1, p->len);
    }
}

static VkStencilOp stencil_op(uint32_t o)
{
    switch (o) {
    case 0:      return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;
    }
}

/* A shadow volume's faces: nothing drawn, the stencil counts them where they
 * pass the depth test or where they fail it */
static bool volume_faces(const HleCmdState *s)
{
    if (!s->rs[RS_STENCILENABLE] || s->rs[RS_COLORWRITEENABLE]) {
        return false;
    }
    for (unsigned i = 0; i < 2; i++) {
        switch (stencil_op(s->rs[i ? RS_STENCILZFAIL : RS_STENCILPASS])) {
        case VK_STENCIL_OP_INCREMENT_AND_CLAMP:
        case VK_STENCIL_OP_DECREMENT_AND_CLAMP:
        case VK_STENCIL_OP_INCREMENT_AND_WRAP:
        case VK_STENCIL_OP_DECREMENT_AND_WRAP:
        case VK_STENCIL_OP_INVERT:
            return true;
        default:
            break;
        }
    }
    return false;
}

static VkCompareOp cmp_op(uint32_t f)
{
    return (f >= 0x200 && f <= 0x207) ? (VkCompareOp)(f - 0x200) : VK_COMPARE_OP_ALWAYS;
}

/* The next draw runs without the driver's LRZ (quirks.h HLE_QUIRK_LRZ_CLEAR):
 * no depth test, a test LRZ does not keep (EQUAL, ALWAYS, NEVER, NOT_EQUAL),
 * or a stencil write when the depth test fails. */
bool hle_draw_lrz_off(void)
{
    const uint32_t *rs = g_dr.st.rs;
    if (!g_dr.st_valid || !rs[RS_ZENABLE] ||
        (rs[RS_STENCILENABLE] && stencil_op(rs[RS_STENCILZFAIL]) != VK_STENCIL_OP_KEEP)) {
        return true;
    }
    switch (cmp_op(rs[RS_ZFUNC])) {
    case VK_COMPARE_OP_LESS: case VK_COMPARE_OP_LESS_OR_EQUAL:
    case VK_COMPARE_OP_GREATER: case VK_COMPARE_OP_GREATER_OR_EQUAL:
        return false;
    default:
        return true;
    }
}

/* A render-target surface sampled into a target of a lower resolution scale:
 * its texels are denser than the guest's by the ratio, so the GPU would pick
 * a level that much coarser than the NV2A does. The sampler takes it back
 * (log2 of the ratio, in 1/16ths; 0 otherwise). Fable's lock-on halo blurs a
 * silhouette from a 128 x 128 mipmapped target (scaled, its levels made from
 * an earlier pass) into a single-level 128 x 128 one (guest resolution): the
 * blur read level 1, still the earlier pass's noise, and the halo showed it. */
static uint32_t stage_lod_down(const HleCmdDraw *c, unsigned st, uint32_t rt_id)
{
    HleVkSurf *ts = tex_surface(c->tex[st], rt_id);
    HleVkSurf *rt = ts && ts->nlevels > 1 ? hle_surf_get(rt_id) : NULL;
    if (!rt || ts->scale <= rt->scale) {
        return 0;
    }
    return (uint32_t)lrintf(log2f((float)ts->scale / (float)rt->scale) * 16.0f);
}

/* Surfaces sampled as textures, each told once (the first 64 ids below 8192) */
static uint8_t g_rt_seen[8192 / 8];
static unsigned g_rt_told;

/* Image slot of the texture bound to stage st (0 = the white texture);
 * *flags gets the stage's linear (texel coordinate) bit. A target's image
 * is addressed as the stage's format says, as the NV2A does, not as the
 * target is laid out: a linear and a swizzled target over the same memory
 * share one object (object_view). Fable draws a lock-on's silhouette into
 * a swizzled 256 x 256 target through its linear view and blurs it from
 * there with a linear texture, by texel; addressed normalized, as the
 * swizzled object, every tap clamped to the corner and the halo was gone.
 * A linear surface's texel coordinates are divided by the surface's own
 * scale, so the bit that has the shaders divide (8 + st) is set for a
 * surface at the resolution scale only: a small target renders at 1x
 * (surf_scale), and divided by the device's scale its texel coordinates
 * were multiplied by it: at 2x the whole target came in a quarter of the
 * area it was drawn over, the rest read past its edges as the stage
 * addresses them (reported for Sega GT 2002's car skins, twelve 64 x 64
 * targets a frame, read by texel). Bit 4 + st: a target at the resolution
 * scale, whatever its layout (its detail is the image's, never read at the
 * console pixel's centre: shader/ff.h flat2d). */
static uint32_t stage_slot(const HleCmdDraw *c, unsigned st, uint32_t rt_id, uint32_t *flags)
{
    HleVkTex *tx = tex_find(c->tex[st]);
    HleVkSurf *ts = tx ? NULL : tex_surface(c->tex[st], rt_id);
    uint32_t slot = 0;
    HleVkSurf *rt;
    int g;
    if (tx) {
        slot = tx->slot;
        *flags |= tx->linear ? 1u << st : 0;
    } else if (c->tex[st] == rt_id && (c->taps >> st & 1) && (g = gc_cur(c, st, rt_id)) >= 0) {
        slot = g_gc[g].slot;            /* the target's copy at guest resolution (its taps: tap_source) */
        *flags |= (c->tex_lin >> st & 1) ? 1u << st : 0;
        g_gc[g].used = hle_back_submits() + 1;
    } else if (c->tex[st] == rt_id && g_snap_cur >= 0 && g_snap_rt == rt_id &&
               (rt = hle_surf_get(rt_id)) != NULL) {
        slot = g_snap[g_snap_cur].slot;  /* the target, copied before the draw */
        *flags |= (c->tex_lin >> st & 1) ? (1u << st) | (rt->scale > 1 ? 256u << st : 0) : 0;
        *flags |= rt->scale > 1 ? 16u << st : 0;
        return slot;
    } else if (g_zsnap_ds && c->tex[st] == g_zsnap_ds && (rt = hle_surf_get(g_zsnap_ds)) != NULL) {
        slot = g_snap[g_zsnap_cur].slot;  /* the depth buffer bound, copied before the draw */
        *flags |= (c->tex_lin >> st & 1) ? (1u << st) | (rt->scale > 1 ? 256u << st : 0) : 0;
        *flags |= rt->scale > 1 ? 16u << st : 0;
        return slot;
    } else if (c->tex[st] == rt_id && g_loop_rt == rt_id && (rt = hle_surf_get(rt_id)) != NULL) {
        slot = surf_slot(rt, stage_ord(c, st), true);  /* the target itself, its feedback loop */
        *flags |= (c->tex_lin >> st & 1) ? (1u << st) | (rt->scale > 1 ? 256u << st : 0) : 0;
        *flags |= rt->scale > 1 ? 16u << st : 0;
        return slot;
    } else if (ts && tapped(c, st) && (g = gc_cur(c, st, rt_id)) >= 0) {
        slot = g_gc[g].slot;            /* its copy at guest resolution (a filter's taps) */
        *flags |= (c->tex_lin >> st & 1) ? 1u << st : 0;
        g_gc[g].used = hle_back_submits() + 1;
    } else if (ts && (ts->general || ts->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)) {
        slot = surf_slot(ts, stage_ord(c, st), false);  /* RT as texture (identity) */
        /* linear format: texel coords, of an image at the resolution scale
         * (bit 8 + st) or at 1x (a small target, surf.c surf_scale: its
         * texels are its own, and the scale must not divide them) */
        *flags |= (c->tex_lin >> st & 1) ? (1u << st) | (ts->scale > 1 ? 256u << st : 0) : 0;
        *flags |= ts->scale > 1 ? 16u << st : 0;
    }
    uint32_t id = c->tex[st];
    if (id && !tx && id < 8192 && g_rt_told < 64 && !(g_rt_seen[id >> 3] >> (id & 7) & 1)) {
        g_rt_seen[id >> 3] |= 1u << (id & 7);
        g_rt_told++;
        HleVkSurf *any = hle_surf_get(id);
        hle_log("xbased-hle-drawlog", "rt-tex id=%u surf=%d img=%d layout=%d slot=%u "
                "fmt=%d %ux%u rt=%u", id, any != NULL,
                any && any->img, any ? (int)any->layout : -1, slot,
                any ? (int)any->fmt : -1, any ? any->d.w : 0, any ? any->d.h : 0,
                rt_id);
    }
    return slot;
}

/* The push block's fog.w for stage st when its linear texture (the draw's
 * tex_rect: per draw, as the state cache isn't rebuilt for a texture alone)
 * is a surface larger than the texture's own size on an axis (the top-left
 * part of a target): that size (an axis the surface matches at the surface's)
 * and the stage's address modes, its texel coordinates kept inside it (ff.h
 * HLE_NVRECT_GLSL); 0 when the rect covers the surface, isn't valid, or the
 * texture is no surface (a texture's image is its size). */
static uint32_t lin_rect(const HleCmdDraw *c, const HleCmdState *s, unsigned st)
{
    const HleVkSurf *sf = (c->tex_lin >> st & 1) && c->tex[st] && !tex_find(c->tex[st]) ?
                          hle_surf_get(c->tex[st]) : NULL;
    const uint32_t r = c->tex_rect[st];
    uint32_t w = (r >> 16) & 0x1FFF, h = r & 0x1FFF;
    if (!sf || !w || !h || !sf->d.w || !sf->d.h || (w >= sf->d.w && h >= sf->d.h)) {
        return 0;
    }
    w = MIN(w, sf->d.w);
    h = MIN(h, sf->d.h);
    if (w > 4096 || h > 4096) {
        return 0;
    }
    /* NV2A modes: 1 wrap, 2 mirror, 3 clamp to edge, 4 border, 5 clamp (as addr_mode) */
    static const uint8_t k_class[8] = { 2, 2, 3, 0, 1, 0, 2, 2 };
    return (w - 1) | (h - 1) << 12 | (uint32_t)k_class[s->tss[st][TSS_ADDRESSU] & 7] << 24 |
           (uint32_t)k_class[s->tss[st][TSS_ADDRESSV] & 7] << 26 | (st & 1u) << 28 | 1u << 29 |
           (st >> 1) << 31;
}

/* Vertex-buffer support of f, else of its four-component form (one more
 * element read past the attribute: a program's w is set to 1, HleVshKey
 * w1_mask), else UNDEFINED. */
static VkFormat vfmt(VkFormat f, VkFormat wide)
{
    VkFormat c[2] = { f, wide };
    for (unsigned i = 0; i < 2; i++) {
        if (c[i] == VK_FORMAT_UNDEFINED || (uint32_t)c[i] >= 256) {
            continue;
        }
        int8_t *s = &g_dr.vfmt[c[i]];
        if (!*s) {
            VkFormatProperties fp;
            vkGetPhysicalDeviceFormatProperties(g_hvk.phys, c[i], &fp);
            *s = (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? 1 : -1;
            if (!g_hvk.caps.vfmt3 && (c[i] == VK_FORMAT_R8G8B8_UNORM || c[i] == VK_FORMAT_R16G16B16_SNORM ||
                                      c[i] == VK_FORMAT_R16G16B16_SINT)) {
                *s = -1;                /* debug.xbased.caps=-v3: as AMD's drivers */
            }
        }
        if (*s > 0) {
            return c[i];
        }
    }
    return VK_FORMAT_UNDEFINED;
}

/* NV2A attribute format byte -> vertex input format. Programs fetch S32K as
 * integers (kind 1) and CMP as one packed dword (kind 2) and convert in the
 * shader. */
static VkFormat vat_format(uint8_t fmt, unsigned *kind, bool *w1)
{
#define F4(a, b, c, d) { VK_FORMAT_##a, VK_FORMAT_##b, VK_FORMAT_##c, VK_FORMAT_##d }
    static const VkFormat k_f[4] = F4(R32_SFLOAT, R32G32_SFLOAT, R32G32B32_SFLOAT,
                                      R32G32B32A32_SFLOAT);
    static const VkFormat k_ub[4] = F4(R8_UNORM, R8G8_UNORM, R8G8B8_UNORM, R8G8B8A8_UNORM);
    static const VkFormat k_s1[4] = F4(R16_SNORM, R16G16_SNORM, R16G16B16_SNORM,
                                       R16G16B16A16_SNORM);
    static const VkFormat k_si[4] = F4(R16_SINT, R16G16_SINT, R16G16B16_SINT, R16G16B16A16_SINT);
#undef F4
    unsigned n = hle_vat_count(fmt);
    *kind = 0;
    *w1 = false;
    VkFormat r;
    if (!n || n > 4) {
        return VK_FORMAT_UNDEFINED;
    }
    switch (hle_vat_type(fmt)) {
    case HLE_VAT_F:
        return vfmt(k_f[n - 1], VK_FORMAT_UNDEFINED);
    case HLE_VAT_UB_D3D:
        if (n == 4) {
            return vfmt(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_UNDEFINED);
        }
        /* fallthrough */
    case HLE_VAT_UB_OGL:
        r = vfmt(k_ub[n - 1], k_ub[3]);
        *w1 = n == 3 && r == k_ub[3];
        return r;
    case HLE_VAT_S1:
        r = vfmt(k_s1[n - 1], k_s1[3]);
        *w1 = n == 3 && r == k_s1[3];
        return r;
    case HLE_VAT_S32K:
        *kind = 1;
        r = vfmt(k_si[n - 1], k_si[3]);
        *w1 = n == 3 && r == k_si[3];
        return r;
    case HLE_VAT_CMP:                   /* 16-bit halves: often only 2-byte aligned */
        *kind = 2;
        return vfmt(VK_FORMAT_R16G16_UINT, VK_FORMAT_UNDEFINED);
    default:
        return VK_FORMAT_UNDEFINED;
    }
}

/* Declaration layout of a draw (HleCmdDraw.nbind > 0): attributes by
 * location; in, ints, cmps, w1s = the program key masks. The last one is
 * kept: draws mostly declare what the one before did (Blinx changes its
 * vertex input about once in 850), and building it for each was a tenth
 * of the render thread's instructions. */
static struct {
    bool valid;
    uint32_t nbind, attr[HLE_DRAW_ATTRS];
    VkVertexInputAttributeDescription2EXT a[HLE_DRAW_ATTRS];
    uint32_t na, in, ints, cmps, w1s;
} g_decl;

static void decl_build(const HleCmdDraw *c, VkVertexInputAttributeDescription2EXT *a,
                       uint32_t *na, uint32_t *in, uint32_t *ints, uint32_t *cmps, uint32_t *w1s)
{
    *na = *in = *ints = *cmps = *w1s = 0;
    for (uint32_t loc = 0; loc < HLE_DRAW_ATTRS; loc++) {
        uint32_t x = c->attr[loc];
        if (!hle_vat_count(x & 0xFF)) {
            continue;
        }
        unsigned kind;
        bool w1;
        VkFormat f = vat_format(x & 0xFF, &kind, &w1);
        if (f == VK_FORMAT_UNDEFINED || ((x >> 8) & 0xFF) >= c->nbind) {
            continue;                   /* the program reads the register default */
        }
        a[(*na)++] = (VkVertexInputAttributeDescription2EXT){
            .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
            .location = loc, .binding = (x >> 8) & 0xFF, .format = f, .offset = x >> 16 };
        *in |= 1u << loc;
        *ints |= (kind == 1 ? 1u : 0) << loc;
        *cmps |= (kind == 2 ? 1u : 0) << loc;
        *w1s |= (w1 ? 1u : 0) << loc;
    }
}

static void decl_attrs(const HleCmdDraw *c, VkVertexInputAttributeDescription2EXT *a,
                       uint32_t *na, uint32_t *in, uint32_t *ints, uint32_t *cmps, uint32_t *w1s)
{
    if (!g_decl.valid || g_decl.nbind != c->nbind ||
        memcmp(g_decl.attr, c->attr, sizeof(g_decl.attr))) {
        g_decl.valid = true;
        g_decl.nbind = c->nbind;
        memcpy(g_decl.attr, c->attr, sizeof(g_decl.attr));
        decl_build(c, g_decl.a, &g_decl.na, &g_decl.in, &g_decl.ints, &g_decl.cmps, &g_decl.w1s);
    }
    memcpy(a, g_decl.a, g_decl.na * sizeof(*a));
    *na = g_decl.na;
    *in = g_decl.in;
    *ints = g_decl.ints;
    *cmps = g_decl.cmps;
    *w1s = g_decl.w1s;
}

/* caps.vids off: the vertex layout the draw records (hle_draw_cmd_draw), into
 * its pipeline key (no array: one binding nothing reads) */
static void vi_key(ViKey *v, const HleCmdDraw *c, const VkVertexInputAttributeDescription2EXT *a, uint32_t na)
{
    na = MIN(na, (uint32_t)HLE_DRAW_ATTRS);
    v->nbind = (uint8_t)MIN(MAX(c->nbind, 1u), (uint32_t)HLE_DRAW_MAX_BIND);
    v->nattr = (uint8_t)na;
    for (uint32_t i = 0; i < na; i++) {
        v->loc[i] = (uint8_t)a[i].location;
        v->bind[i] = (uint8_t)a[i].binding;
        v->off[i] = (uint16_t)a[i].offset;
        v->fmt[i] = (uint32_t)a[i].format;
    }
}

/* Material dump: every distinct material (combiner program, stage textures,
 * constants) of one frame, with textures and samplers. XBASED_HLE_PSFRAME=
 * <swap> picks the frame; on demand, a new value of the debug switch
 * debug.xbased.psframe dumps the next frame (screenshot first, then set it),
 * debug.xbased.psmaxn=<n> keeps draws of at most n indices/vertices. */
static int64_t g_psf_frame = -2;
static uint32_t g_psf_maxn;
static uint64_t g_psf_seen[1024];
static unsigned g_psf_nseen;
/* debug (debug.xbased.norec, live): 1 records every draw's whole state (no
 * cache of the recorded state), 2 keeps the vertex offset in the binding
 * (firstVertex 0), 3 both */
static unsigned g_norec;

/* debug (debug.xbased.probe=<program hash>[,<hash>...], hex, up to 4, live;
 * 0 = off): an occlusion query around each draw of those programs, so a
 * frame's samples per draw can be compared without changing how it renders
 * (no barrier or pass split). Logged (xbased-hle-probe) 3 swaps later: per
 * draw its samples, a letter for its viewport registers c58/c59 (the
 * frame's distinct pairs: a, b, ...), its program's index in the list, '*'
 * when recorded into a later submission than the frame's first draw, then
 * ':' and 16-bit hashes of its indices, the vertices they fetch, its
 * constant file, its pipeline and its recorded state (lines stop near 1 KiB:
 * probe few programs). debug.xbased.probez=<VkCompareOp + 1> overrides the
 * probed draws' depth test; debug.xbased.probefocus=<n> logs draw n of each
 * program with its raw transform rows (c0..c3, c58, c59). */
#define PROBE_FRAMES 4
#define PROBE_N      128
#define PROBE_PROGS  4
static struct {
    uint64_t vsh[PROBE_PROGS];
    unsigned nvsh;
    uint32_t zop;           /* debug.xbased.probez: VkCompareOp + 1 for probed draws, 0 = theirs */
    int focus;              /* debug.xbased.probefocus: draw logged in full, -1 none */
    VkQueryPool pool;
    bool failed;
    struct {
        uint64_t swap;
        uint32_t n;
        struct {
            uint32_t ib_off, count, vfirst, consts, tex0, bind0, khash, ihash, vhash;
            uint32_t pipe, state;
            uint32_t xf[24];        /* c0..c3 and c58/c59 as recorded (focus log) */
            uint8_t prog;
            float vp[8];
            uint64_t submit;
        } d[PROBE_N];
    } fr[PROBE_FRAMES];
} g_probe;

static uint32_t probe_hash(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

static void probe_log(uint64_t swap)
{
    if (!g_probe.pool || swap < 3) {
        return;
    }
    typeof(g_probe.fr[0]) *f = &g_probe.fr[(swap - 3) % PROBE_FRAMES];
    if (f->swap != swap - 3 || !f->n) {
        return;
    }
    uint32_t base = (uint32_t)((swap - 3) % PROBE_FRAMES) * PROBE_N;
    uint64_t r[PROBE_N];
    VkResult vr = T.vkGetQueryPoolResults(g_hvk.dev, g_probe.pool, base, f->n,
                                          sizeof(r), r, sizeof(r[0]), VK_QUERY_RESULT_64_BIT);
    char line[4000];
    int m = snprintf(line, sizeof(line), "swap %llu n=%u%s sub0=%llu:",
                     (unsigned long long)f->swap, f->n, vr == VK_SUCCESS ? "" : " NOT READY",
                     (unsigned long long)f->d[0].submit);
    float vps[8][8];
    unsigned nvp = 0;
    uint64_t total = 0;
    for (uint32_t i = 0; i < f->n && m < (int)sizeof(line) - 300; i++) {
        unsigned j = 0;
        while (j < nvp && memcmp(vps[j], f->d[i].vp, sizeof(vps[0]))) {
            j++;
        }
        if (j == nvp && nvp < 8) {
            memcpy(vps[nvp++], f->d[i].vp, sizeof(vps[0]));
        }
        total += r[i];
        m += snprintf(line + m, sizeof(line) - m, " %llu%c%u%s:%04x%04x%04x%04x%04x",
                      (unsigned long long)(vr == VK_SUCCESS ? r[i] : 0),
                      j < 8 ? 'a' + (char)j : '?', f->d[i].prog,
                      f->d[i].submit != f->d[0].submit ? "*" : "",
                      f->d[i].ihash & 0xFFFF, f->d[i].vhash & 0xFFFF, f->d[i].khash & 0xFFFF,
                      f->d[i].pipe & 0xFFFF, f->d[i].state & 0xFFFF);
    }
    m += snprintf(line + m, sizeof(line) - m, " total=%llu vp:", (unsigned long long)total);
    for (unsigned j = 0; j < nvp && m < (int)sizeof(line) - 160; j++) {
        m += snprintf(line + m, sizeof(line) - m, " %c=%.9g,%.9g,%.9g,%.9g/%.9g,%.9g,%.9g,%.9g",
                      'a' + (char)j, vps[j][0], vps[j][1], vps[j][2], vps[j][3], vps[j][4],
                      vps[j][5], vps[j][6], vps[j][7]);
    }
    hle_log("xbased-hle-probe", "%s", line);
    if (g_probe.focus >= 0) {
        /* debug.xbased.probefocus=<n>: draw n of each probed program, its
         * samples and transform rows c0..c3, c58, c59 (raw bits) */
        uint32_t seen[PROBE_PROGS] = { 0 };
        for (uint32_t i = 0; i < f->n; i++) {
            unsigned p = f->d[i].prog;
            if (seen[p]++ != (uint32_t)g_probe.focus) {
                continue;
            }
            m = snprintf(line, sizeof(line), "focus swap %llu prog %u draw %d samples %llu "
                         "sub %llu xf", (unsigned long long)f->swap, p, g_probe.focus,
                         (unsigned long long)(vr == VK_SUCCESS ? r[i] : 0),
                         (unsigned long long)f->d[i].submit);
            for (unsigned w = 0; w < 24; w++) {
                m += snprintf(line + m, sizeof(line) - m, "%s%08x", w % 4 ? "" : " ",
                              f->d[i].xf[w]);
            }
            hle_log("xbased-hle-probe", "%s", line);
        }
    }
    /* the inputs, once in a while (they repeat while the scene does) */
    if (swap % 64 == 0) {
        m = snprintf(line, sizeof(line), "swap %llu inputs (ib/count/vfirst/consts/tex/bind):",
                     (unsigned long long)f->swap);
        for (uint32_t i = 0; i < f->n && m < (int)sizeof(line) - 64; i++) {
            m += snprintf(line + m, sizeof(line) - m, " %x/%u/%u/%x/%u/%x", f->d[i].ib_off,
                          f->d[i].count, f->d[i].vfirst, f->d[i].consts, f->d[i].tex0,
                          f->d[i].bind0);
        }
        hle_log("xbased-hle-probe", "%s", line);
    }
    T.vkResetQueryPool(g_hvk.dev, g_probe.pool, base, PROBE_N);
    f->n = 0;
}

static uint32_t rec_state_hash(void);

/* Before draw c: its query index, or -1 when it is not probed. The recorded
 * state is hashed only for a probed program's draws: hashed for every draw
 * while any probe was set, it took half the render thread. */
static int probe_begin(VkCommandBuffer cb, const HleCmdDraw *c, uint32_t vfirst, uint64_t pipe)
{
    unsigned prog = 0;
    while (prog < g_probe.nvsh && g_probe.vsh[prog] != c->vsh) {
        prog++;
    }
    if (prog == g_probe.nvsh || g_probe.failed ||
        hle_back_vis_query_open() || !g_hvk.caps.host_query_reset) {
        return -1;
    }
    if (!g_probe.pool) {
        VkQueryPoolCreateInfo qi = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                     .queryType = VK_QUERY_TYPE_OCCLUSION,
                                     .queryCount = PROBE_FRAMES * PROBE_N };
        if (T.vkCreateQueryPool(g_hvk.dev, &qi, NULL, &g_probe.pool) != VK_SUCCESS) {
            g_probe.failed = true;
            return -1;
        }
        T.vkResetQueryPool(g_hvk.dev, g_probe.pool, 0, PROBE_FRAMES * PROBE_N);
    }
    uint64_t swap = hle_back_swap_count();
    typeof(g_probe.fr[0]) *f = &g_probe.fr[swap % PROBE_FRAMES];
    if (f->swap != swap) {
        f->swap = swap;
        f->n = 0;
    }
    if (f->n >= PROBE_N) {
        return -1;
    }
    uint32_t i = f->n++;
    f->d[i].ib_off = c->ib_off;
    f->d[i].count = c->count;
    f->d[i].vfirst = vfirst;
    f->d[i].consts = c->consts_off;
    f->d[i].tex0 = c->tex[0];
    f->d[i].bind0 = c->bind_off[0];
    f->d[i].submit = hle_back_submits();
    f->d[i].prog = (uint8_t)prog;
    f->d[i].pipe = (uint32_t)(pipe ^ pipe >> 32);
    f->d[i].state = rec_state_hash();
    {   /* the constant file as recorded: c58/c59 and a hash of all 192 */
        const uint8_t *k = g_harena.map + c->consts_off;
        memcpy(f->d[i].vp, k + 58 * 16, sizeof(f->d[i].vp));
        f->d[i].khash = probe_hash(k, 192 * 16);
        memcpy(f->d[i].xf, k, 64);
        memcpy(f->d[i].xf + 16, k + 58 * 16, 32);
    }
    {   /* its indices (arena) and the binding-0 vertices they fetch, as now */
        f->d[i].ihash = f->d[i].vhash = 0;
        uint32_t stride = c->bind_stride[0];
        uint32_t off0 = c->bind_off[0];
        if (c->ib_off != UINT32_MAX && stride) {
            const uint16_t *ix = (const uint16_t *)(g_harena.map + c->ib_off);
            f->d[i].ihash = probe_hash((const uint8_t *)ix, 2u * c->count);
            uint32_t h = 2166136261u;
            for (uint32_t j = 0; j < c->count; j++) {
                uint32_t a = off0 + ix[j] * stride;
                h = (h ^ probe_hash(g_harena.map + a, stride)) * 16777619u;
            }
            f->d[i].vhash = h;
        }
    }
    int q = (int)((swap % PROBE_FRAMES) * PROBE_N + i);
    T.vkCmdBeginQuery(cb, g_probe.pool, (uint32_t)q,
                      g_hvk.caps.occl_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    return q;
}

void hle_draw_psframe_poll(uint64_t swap)
{
    if (g_psf_frame == -2) {
        const char *e = nc_devenv("XBASED_HLE_PSFRAME");
        g_psf_frame = e ? atoll(e) : -1;
    }
    probe_log(swap);
    hle_quirks_poll();
    HLE_RUN_STATIC(int64_t, next_poll, 0)
    if ((int64_t)swap < next_poll) {
        return;
    }
    next_poll = swap + 3;   /* every 3 swaps: odd, so re-arming reaches either frame parity */
    g_prop_gen++;           /* and the draws' own properties at their next draw */
    char v[NC_PROP_VALUE_MAX] = "";
    hle_prop_get("debug.xbased.norec", v);
    if ((unsigned)atoi(v) != g_norec) {
        g_norec = (unsigned)atoi(v);
        hle_log("xbased-hle-pipe", "norec=%u (1: no state cache, 2: no firstVertex)", g_norec);
    }
    v[0] = 0;
    hle_prop_get("debug.xbased.probe", v);
    {
        uint64_t pv[PROBE_PROGS] = { 0 };
        unsigned np = 0;
        for (const char *s = v; *s && np < PROBE_PROGS;) {
            char *end;
            uint64_t h = strtoull(s, &end, 16);
            if (end == s) {
                break;
            }
            if (h) {
                pv[np++] = h;
            }
            s = *end == ',' ? end + 1 : end;
        }
        if (np != g_probe.nvsh || memcmp(pv, g_probe.vsh, sizeof(pv))) {
            memcpy(g_probe.vsh, pv, sizeof(pv));
            g_probe.nvsh = np;
            hle_log("xbased-hle-probe", "probe programs: %u (%s)", np, v);
        }
    }
    v[0] = 0;
    hle_prop_get("debug.xbased.probefocus", v);
    g_probe.focus = v[0] ? atoi(v) : -1;
    v[0] = 0;
    hle_prop_get("debug.xbased.probez", v);
    if ((uint32_t)atoi(v) != g_probe.zop) {
        g_probe.zop = (uint32_t)atoi(v);
        hle_log("xbased-hle-probe", "probed draws' depth test: %s",
                g_probe.zop ? "overridden" : "theirs");
    }
    HLE_RUN_STATIC(HleProp, psf_prop, {0})
    if (hle_prop_new(&psf_prop, "debug.xbased.psframe", v)) {
        char n[NC_PROP_VALUE_MAX] = "";
        hle_prop_get("debug.xbased.psmaxn", n);
        g_psf_maxn = (uint32_t)atoi(n);
        g_psf_frame = swap + 1;
        g_psf_nseen = 0;
        hle_log("xbased-hle-pipe", "psframe armed for swap %llu (maxn %u)",
                (unsigned long long)g_psf_frame, g_psf_maxn);
    }
}

static void psframe_log(const HleCmdDraw *c, const HleCmdState *s, const HlePshKey *pk,
                        uint32_t rt_id, const uint32_t *psc)
{
    if (g_psf_frame < 0 || hle_back_swap_count() != (uint64_t)g_psf_frame ||
        (g_psf_maxn && c->count > g_psf_maxn)) {
        return;
    }
    uint64_t *seen = g_psf_seen;
    unsigned nseen = g_psf_nseen;
    uint64_t h = 1469598103934665603ull;
    const uint8_t *kb = (const uint8_t *)pk;
    for (size_t i = 0; i < sizeof(*pk); i++) {
        h = (h ^ kb[i]) * 1099511628211ull;
    }
    for (unsigned i = 0; i < 4; i++) {
        h = (h ^ c->tex[i]) * 1099511628211ull;
    }
    h = (h ^ (c->count <= 6 ? c->count : 0)) * 1099511628211ull;
    h = (h ^ rt_id) * 1099511628211ull;
    for (unsigned i = 0; i < 16; i++) {
        h = (h ^ psc[i]) * 1099511628211ull;
    }
    for (unsigned i = 0; i < nseen; i++) {
        if (seen[i] == h) {
            return;
        }
    }
    if (nseen >= ARRAY_SIZE(g_psf_seen)) {
        return;
    }
    seen[nseen++] = h;
    g_psf_nseen = nseen;
    HleVkSurf *rts = hle_surf_get(rt_id);
    hle_log("xbased-hle-pipe", "psf #%u n=%u rt=%u/%d tex=%u,%u,%u,%u modes=%05x count=%x "
            "final=%08x/%08x shadow=%x/%x dot=%x in=%x cmp=%x blend=%u %x/%x bc=%08x op=%x atest=%u/%x/%x "
            "z=%u/%u/%x cw=%x vsh=%016llx",
            nseen, c->count, rt_id, rts ? (int)rts->fmt : -1, c->tex[0], c->tex[1], c->tex[2],
            c->tex[3], pk->tex_modes,
            pk->count, pk->final_abcd, pk->final_efg, pk->shadow, pk->shadow_fmt, pk->dot_map,
            pk->input_tex, pk->compare, s->rs[RS_ALPHABLENDENABLE], s->rs[RS_SRCBLEND],
            s->rs[RS_DESTBLEND], s->rs[RS_BLENDCOLOR], s->rs[RS_BLENDOP], s->rs[RS_ALPHATESTENABLE],
            s->rs[RS_ALPHAFUNC], s->rs[RS_ALPHAREF], s->rs[RS_ZENABLE], s->rs[RS_ZWRITEENABLE], s->rs[RS_ZFUNC],
            s->rs[RS_COLORWRITEENABLE], (unsigned long long)c->vsh);
    for (unsigned z = 0; z < 4; z++) {          /* each texture: format, size, signed channels */
        HleVkTex *tx = c->tex[z] ? tex_find(c->tex[z]) : NULL;
        if (tx) {
            hle_log("xbased-hle-pipe", "  tex%u %u: fmt %x %ux%u levels %u signed %x", z, c->tex[z], tx->xfmt,
                    tx->w, tx->h, tx->levels, s->tss[z][TSS_COLORSIGN] >> 28);
        }
    }
    for (unsigned st = 1; st < 4; st++) {       /* each bump stage's matrix */
        unsigned m = (pk->tex_modes >> (5 * st)) & 0x1F;
        if (m == HLE_PST_BUMPENVMAP || m == HLE_PST_BUMPENVMAP_LUM) {
            float f[6];
            memcpy(f, &s->tss[st][TSS_BUMPENVMAT00], 16);
            memcpy(f + 4, &s->tss[st][TSS_BUMPENVLSCALE], 8);
            hle_log("xbased-hle-pipe", "  bump st%u: %g %g %g %g l %g %g", st, f[0], f[1],
                    f[2], f[3], f[4], f[5]);
        }
    }
    if (s->rs[RS_FOGENABLE]) {
        float fs, fe, fd;
        memcpy(&fs, &s->rs[RS_FOGSTART], 4);
        memcpy(&fe, &s->rs[RS_FOGEND], 4);
        memcpy(&fd, &s->rs[RS_FOGDENSITY], 4);
        hle_log("xbased-hle-pipe", "  fog: table mode %u start %g end %g density %g colour %08x "
                "(key %u)", s->rs[RS_FOGTABLEMODE], fs, fe, fd, s->rs[RS_FOGCOLOR], pk->fog);
    }
    if (c->vsh) {                               /* the program's input layout */
        hle_log("xbased-hle-pipe", "  a: %x %x %x %x %x %x stride=%u", c->attr[0], c->attr[1],
                c->attr[2], c->attr[3], c->attr[4], c->attr[5], c->bind_stride[0]);
        /* each binding's first two vertices (bytes) */
        for (unsigned b = 0; b < c->nbind && b < 6; b++) {
            uint32_t st = c->bind_stride[b], nb = MIN(st, 24u);
            const uint8_t *vb = g_harena.map + c->bind_off[b];
            if (!st || st > 4096) {
                continue;
            }
            char hex[2 * (2 * 24 + 2) + 1];
            int m = 0;
            for (unsigned v = 0; v < 2; v++) {
                for (unsigned k = 0; k < nb; k++) {
                    m += snprintf(hex + m, sizeof(hex) - m, "%02x", vb[v * st + k]);
                }
                m += snprintf(hex + m, sizeof(hex) - m, v ? "" : " | ");
            }
            hle_log("xbased-hle-pipe", "  bind%u %08x stride %u: %s", b, c->bind_off[b], st, hex);
        }
    }
    for (unsigned i = 0; ((pk->shadow & 15) || c->count <= 6) && i < (pk->count & 0xFF) &&
                         i < 8; i++) {
        hle_log("xbased-hle-pipe", "  comb%u rgb in=%08x out=%08x a in=%08x out=%08x fog=%u", i,
                pk->rgb_in[i], pk->rgb_out[i], pk->alpha_in[i], pk->alpha_out[i], pk->fog);
    }
    if (c->count <= 6 && c->nbind) {           /* small draws: layout and raw vertices */
        hle_log("xbased-hle-pipe", "  attr: %x %x %x %x %x %x | bind0 off=%u stride=%u",
                c->attr[0], c->attr[1], c->attr[2], c->attr[3], c->attr[4], c->attr[5],
                c->bind_off[0], c->bind_stride[0]);
        const uint8_t *vb = g_harena.map + c->bind_off[0];
        for (unsigned v = 0; v < 4 && c->bind_stride[0] && c->bind_stride[0] <= 256; v++) {
            char hex[400];
            int m = 0;
            for (unsigned b = 0; b < MIN(c->bind_stride[0], 176u) && m < (int)sizeof(hex) - 3; b++) {
                m += snprintf(hex + m, sizeof(hex) - m, "%02x", vb[v * c->bind_stride[0] + b]);
            }
            hle_log("xbased-hle-pipe", "  v%u: %s", v, hex);
        }
    }
    HLE_RUN_ARRAY(uint64_t, vdumped, [32])
    bool vseen = !c->vsh;
    for (unsigned i = 0; i < 32 && !vseen; i++) {
        vseen = vdumped[i] == c->vsh;
    }
    uint32_t ns = 0;
    const uint32_t *tok = vseen ? NULL : prog_find(c->vsh, &ns);
    if (tok) {
        for (unsigned i = 0; i < 32; i++) {
            if (!vdumped[i]) {
                vdumped[i] = c->vsh;
                break;
            }
        }
        hle_log("xbased-hle-pipe", "  vsh %016llx slots=%u attr: %x %x %x %x %x %x %x %x %x %x "
                "%x %x %x %x %x %x", (unsigned long long)c->vsh, ns, c->attr[0], c->attr[1],
                c->attr[2], c->attr[3], c->attr[4], c->attr[5], c->attr[6], c->attr[7],
                c->attr[8], c->attr[9], c->attr[10], c->attr[11], c->attr[12], c->attr[13],
                c->attr[14], c->attr[15]);
        for (uint32_t i = 0; i < ns; i++) {
            hle_log("xbased-hle-pipe", "  vtok %u: %08x %08x %08x %08x", i, tok[4 * i],
                    tok[4 * i + 1], tok[4 * i + 2], tok[4 * i + 3]);
        }
        const float (*cf)[4] = (const float (*)[4])(g_harena.map + c->consts_off);
        for (unsigned i = 0; i < 192; i += 4) {
            hle_log("xbased-hle-pipe", "  c%u: %g %g %g %g | %g %g %g %g | %g %g %g %g | "
                    "%g %g %g %g", i, cf[i][0], cf[i][1], cf[i][2], cf[i][3], cf[i + 1][0],
                    cf[i + 1][1], cf[i + 1][2], cf[i + 1][3], cf[i + 2][0], cf[i + 2][1],
                    cf[i + 2][2], cf[i + 2][3], cf[i + 3][0], cf[i + 3][1], cf[i + 3][2],
                    cf[i + 3][3]);
        }
    }
    for (unsigned i = 0; i < (pk->count & 0xFF) && i < 8; i++) {
        hle_log("xbased-hle-pipe", "  st%u rgb %08x>%05x a %08x>%05x c0=%08x c1=%08x", i,
                pk->rgb_in[i], pk->rgb_out[i], pk->alpha_in[i], pk->alpha_out[i], psc[i],
                psc[8 + i]);
    }
    for (unsigned st = 0; st < 4; st++) {
        const uint32_t *t = s->tss[st];
        HleVkTex *tx = tex_find(c->tex[st]);
        HleVkSurf *sf = tx || !c->tex[st] ? NULL : hle_surf_get(c->tex[st]);
        if (!tx && !sf) {
            continue;
        }
        hle_log("xbased-hle-pipe", "  t%u %s xfmt=0x%x %ux%ux%u%s lv=%u f=%u%s addr=%u,%u,%u "
                "filt=%u,%u,%u maxmip=%u bias=%08x", st, tx ? "tex" : "surf",
                tx ? tx->xfmt : sf->d.xfmt, tx ? tx->w : sf->d.w, tx ? tx->h : sf->d.h,
                tx ? tx->d : 1, tx && tx->vol ? " vol" : "",
                tx ? tx->levels : sf->nlevels, tx ? tx->faces : sf->nfaces,
                sf && sf->general ? " general" : "", t[TSS_ADDRESSU], t[TSS_ADDRESSV],
                t[TSS_ADDRESSW], t[TSS_MAGFILTER], t[TSS_MINFILTER], t[TSS_MIPFILTER],
                t[TSS_MAXMIPLEVEL], t[TSS_MIPMAPLODBIAS]);
    }
}

#ifdef XBASED_DEVCTL
/* ---- the dev control's frame capture (devcap.h) ---------------------------------
 * Render thread: the draws counted from each swap, recorded while a capture
 * is on (armed for the next whole frame), written at the swap after. */
#define DC_MAX 32768
enum { DC_OWN, DC_INTERP, DC_PENDING, DC_FAILED, DC_SKIPPED, DC_DROPPED };
static const char *const k_dc_status[] = { "drawn", "interpreters", "skipped_building", "pipeline_failed",
                                           "skipped_dev", "dropped" };

typedef struct DcDraw {
    uint32_t idx, prim, count, indexed, nbind, psh, status, why;
    uint64_t vsh, key;
    uint32_t rt, rt_xfmt, rt_w, rt_h, rt_scale, ds, ds_xfmt;
    uint32_t tex[4], tex_xfmt[4], tex_w[4], tex_h[4], tex_lv[4], tex_kind[4];
    uint32_t zen, zfunc, zwrite, aten, afunc, aref, ablend, src, dst, bop, cwrite, cull, sten, sfunc, fog;
    uint32_t wbuf, dither, zclamp;
    float zmin, zmax;
    float zofs[2];                          /* the title's polygon offset (its constant, its slope) */
} DcDraw;

static struct {
    /* the request (any thread: published by req_gen, then read here) */
    char req_path[512];
    int req_detail;
    FILE *geo;                  /* detail DC_GEOMETRY: every draw's vertices, open while the frame is recorded */
    uint32_t req_gen, seen_gen;
    char skip_spec[512];
    uint32_t skip_gen, skip_seen;
    /* this frame's */
    bool on;
    char path[512];
    int detail;                 /* the draw to detail; -2 - P: the frame's first of primitive P */
    bool detail_hit;
    unsigned stn_seen;          /* (detail -1000000 - N: the frame's stencil draw N) */
    DcDraw *d;
    unsigned n;
    unsigned idx;               /* draws so far since the swap */
    int last_rec;               /* the draw recorded last (one record a draw) */
    uint64_t frame;
    uint32_t lo[64], hi[64];
    uint32_t vs[8], nvs;        /* ("v<hex>": a program's draws, by its hash's low 24 bits) */
    unsigned nsk;
    bool only;
    /* the last frame's, for the stats */
    unsigned last_draws, last_interp, last_pending, last_dropped;
    unsigned cur_interp, cur_pending, cur_dropped;
} g_dc = { .last_rec = -1 };

void hle_devcap_arm(const char *path, int detail)
{
    snprintf(g_dc.req_path, sizeof(g_dc.req_path), "%s", path);
    g_dc.req_detail = detail;
    __atomic_add_fetch(&g_dc.req_gen, 1, __ATOMIC_RELEASE);
}

void hle_devcap_skip(const char *spec)
{
    snprintf(g_dc.skip_spec, sizeof(g_dc.skip_spec), "%s", spec ? spec : "");
    __atomic_add_fetch(&g_dc.skip_gen, 1, __ATOMIC_RELEASE);
}

size_t hle_devcap_stats(char *buf, size_t cap)
{
    return (size_t)snprintf(buf, cap,
        "\"pipelines\":%u,\"async_queued\":%llu,\"async_built\":%llu,\"built_in_place\":%llu,"
        "\"cache_hits\":%llu,\"prebuilt\":%llu,\"pipe_fail\":%llu,\"draws_total\":%llu,"
        "\"drops\":{\"no_state\":%llu,\"no_target\":%llu,\"skipped_debug\":%llu,\"no_pipeline\":%llu,"
        "\"building\":%llu},\"dither_draws\":%llu,"
        "\"last_frame\":{\"draws\":%u,\"interpreters\":%u,\"skipped_building\":%u,\"dropped\":%u}",
        g_dr.npipes, (unsigned long long)g_dr.async_queued, (unsigned long long)g_dr.async_built,
        (unsigned long long)g_dr.inplace, (unsigned long long)g_dr.cache_hits,
        (unsigned long long)g_dr.prebuilt, (unsigned long long)g_dr.pipe_fail,
        (unsigned long long)g_dr.draws, (unsigned long long)g_dr.drops[DROP_STATE],
        (unsigned long long)g_dr.drops[DROP_TARGET], (unsigned long long)g_dr.drops[DROP_SKIP],
        (unsigned long long)g_dr.drops[DROP_PIPE], (unsigned long long)g_dr.drops[DROP_PENDING],
        (unsigned long long)g_dr.dither_draws, g_dc.last_draws,
        g_dc.last_interp, g_dc.last_pending, g_dc.last_dropped);
}

static void dc_skip_parse(void)
{
    const uint32_t g = __atomic_load_n(&g_dc.skip_gen, __ATOMIC_ACQUIRE);
    if (g == g_dc.skip_seen) {
        return;
    }
    g_dc.skip_seen = g;
    const char *p = g_dc.skip_spec;
    g_dc.only = *p == '!';
    p += g_dc.only;
    g_dc.nsk = g_dc.nvs = 0;
    while (*p && g_dc.nsk < 64) {
        char *e;
        if (*p == 'v' && g_dc.nvs < ARRAY_SIZE(g_dc.vs)) {
            g_dc.vs[g_dc.nvs++] = (uint32_t)strtoul(p + 1, &e, 16) & 0xFFFFFFu;
            if (*e != ',') {
                break;
            }
            p = e + 1;
            continue;
        }
        const unsigned long a = strtoul(p, &e, 10);
        unsigned long b = a;
        if (e == p) {
            break;
        }
        if (*e == '-') {
            b = strtoul(e + 1, &e, 10);
        }
        g_dc.lo[g_dc.nsk] = (uint32_t)a;
        g_dc.hi[g_dc.nsk++] = (uint32_t)b;
        p = *e == ',' ? e + 1 : e;
        if (*e != ',') {
            break;
        }
    }
    if (!g_dc.nsk && !g_dc.nvs) {
        g_dc.only = false;
    }
    hle_log("xbased-hle-dev", "draw skips: %s", g_dc.skip_spec[0] ? g_dc.skip_spec : "none");
}

/* The draw (its index in the frame, its program) left out by the skips */
static bool dc_skipped(unsigned i, uint64_t vsh)
{
    bool in = false;
    for (unsigned k = 0; k < g_dc.nvs && !in; k++) {
        in = (vsh & 0xFFFFFFu) == g_dc.vs[k];
    }
    for (unsigned k = 0; k < g_dc.nsk && !in; k++) {
        in = i >= g_dc.lo[k] && i <= g_dc.hi[k];
    }
    return g_dc.only ? !in : in;
}

static void dc_rec(const HleCmdDraw *c, uint32_t rt_id, uint32_t ds_id, unsigned status, unsigned why,
                   const PipeKey *k)
{
    const int cur = (int)g_dc.idx - 1;
    g_dc.cur_interp += status == DC_INTERP;
    g_dc.cur_pending += status == DC_PENDING;
    g_dc.cur_dropped += status == DC_DROPPED || status == DC_FAILED;
    if (!g_dc.on || g_dc.last_rec == cur || g_dc.n >= DC_MAX) {
        return;
    }
    g_dc.last_rec = cur;
    DcDraw *d = &g_dc.d[g_dc.n++];
    memset(d, 0, sizeof(*d));
    const HleCmdState *s = &g_dr.st;
    d->idx = (uint32_t)cur;
    d->prim = c->prim;
    d->count = c->count;
    d->indexed = c->ib_off != 0xFFFFFFFFu;
    d->nbind = c->nbind;
    d->vsh = c->vsh;
    d->psh = g_dr.st_valid ? s->psh : 0;
    d->status = status;
    d->why = why;
    d->key = k ? key_hash(k, g_key_bytes) : 0;
    const HleVkSurf *rt = hle_surf_get(rt_id), *ds = hle_surf_get(ds_id);
    d->rt = rt_id;
    if (rt) {
        d->rt_xfmt = rt->d.xfmt;
        d->rt_w = rt->d.w;
        d->rt_h = rt->d.h;
        d->rt_scale = rt->scale;
    }
    d->ds = ds_id;
    d->ds_xfmt = ds ? ds->d.xfmt : 0;
    for (unsigned t = 0; t < 4; t++) {
        d->tex[t] = c->tex[t];
        if (!c->tex[t]) {
            continue;
        }
        const HleVkTex *x = tex_find(c->tex[t]);
        const HleVkSurf *sf = x ? NULL : hle_surf_get(c->tex[t]);
        d->tex_kind[t] = x ? 1 : sf ? 2 : 3;
        d->tex_xfmt[t] = x ? x->xfmt : sf ? sf->d.xfmt : 0;
        d->tex_w[t] = x ? x->w : sf ? sf->d.w : 0;
        d->tex_h[t] = x ? x->h : sf ? sf->d.h : 0;
        d->tex_lv[t] = x ? x->levels : sf ? sf->d.levels : 0;
    }
    if (g_dr.st_valid) {
        d->zen = s->rs[RS_ZENABLE];
        d->zfunc = s->rs[RS_ZFUNC];
        d->zwrite = s->rs[RS_ZWRITEENABLE];
        d->aten = s->rs[RS_ALPHATESTENABLE];
        d->afunc = s->rs[RS_ALPHAFUNC];
        d->aref = s->rs[RS_ALPHAREF];
        d->ablend = s->rs[RS_ALPHABLENDENABLE];
        d->src = s->rs[RS_SRCBLEND];
        d->dst = s->rs[RS_DESTBLEND];
        d->bop = s->rs[RS_BLENDOP];
        d->cwrite = s->rs[RS_COLORWRITEENABLE];
        d->cull = s->rs[RS_CULLMODE];
        d->sten = s->rs[RS_STENCILENABLE];
        d->sfunc = s->rs[RS_STENCILFUNC];
        d->fog = s->rs[RS_FOGENABLE];
        if (s->rs[RS_SOLIDOFFSETENABLE]) {
            memcpy(&d->zofs[0], &s->rs[RS_ZOFFSET], 4);
            memcpy(&d->zofs[1], &s->rs[RS_ZSLOPESCALE], 4);
        }
    }
    if (k) {
        d->wbuf = k->vk.wbuf;
        d->zclamp = s->zclamp;
        d->zmin = c->zmin;
        d->zmax = c->zmax;
        d->dither = k->pk.dither;
    }
}

/* The draw's whole state (the detail draw) beside the capture */
static void dc_detail(const HleCmdDraw *c, const PipeKey *k, const HleCmdViewport *vp)
{
    char p[600];
    snprintf(p, sizeof(p), "%s.draw%d.txt", g_dc.path, g_dc.detail);
    FILE *f = fopen(p, "w");
    if (!f) {
        return;
    }
    const HleCmdState *s = &g_dr.st;
    fprintf(f, "draw %d of frame %llu: prim %u count %u %s vsh %016llx psh %u key %016llx\n",
            (int)g_dc.idx - 1, (unsigned long long)g_dc.frame, c->prim, c->count,
            c->ib_off != 0xFFFFFFFFu ? "indexed" : "", (unsigned long long)c->vsh, s->psh,
            (unsigned long long)key_hash(k, g_key_bytes));
    fprintf(f, "viewport %u,%u %ux%u", vp->x, vp->y, vp->w, vp->h);
    if (vp->clip) {
        fprintf(f, " window clip %d,%d..%d,%d", vp->cx1, vp->cy1, vp->cx2, vp->cy2);
    }
    if (vp->xclip) {
        fprintf(f, " exclusive window clip, %u parts left", vp->xn);
    }
    fprintf(f, "\n\nrender states (D3DRS index = value, the set ones):\n");
    for (unsigned i = 0; i < HLE_RS_COUNT; i++) {
        if (s->rs[i]) {
            fprintf(f, "  rs[%u] = 0x%08x\n", i, s->rs[i]);
        }
    }
    for (unsigned t = 0; t < HLE_TSS_STAGES; t++) {
        fprintf(f, "\ntexture stage %u (tex %u):", t, c->tex[t]);
        for (unsigned i = 0; i < HLE_TSS_COUNT; i++) {
            if (s->tss[t][i]) {
                fprintf(f, " [%u]=0x%x", i, s->tss[t][i]);
            }
        }
        fprintf(f, "\n");
    }
    fprintf(f, "\nvertex layout: nbind %u\n", c->nbind);
    for (unsigned b = 0; b < c->nbind && b < HLE_DRAW_MAX_BIND; b++) {
        fprintf(f, "  binding %u: off 0x%x stride %u\n", b, c->bind_off[b], c->bind_stride[b]);
    }
    for (unsigned a = 0; a < HLE_DRAW_ATTRS; a++) {
        if (c->attr[a] & 0xF0) {
            fprintf(f, "  location %u: format 0x%02x binding %u offset %u\n", a, c->attr[a] & 0xFF,
                    (c->attr[a] >> 8) & 0xFF, c->attr[a] >> 16);
        }
    }
    /* the first vertices of each binding, as floats */
    for (unsigned b = 0; b < c->nbind && b < HLE_DRAW_MAX_BIND; b++) {
        const unsigned st = c->bind_stride[b];
        if (!st || st > 256 || (uint64_t)c->bind_off[b] + 8ull * st > g_harena.alloc.size) {
            continue;
        }
        fprintf(f, "  binding %u's first vertices:\n", b);
        for (unsigned v = 0; v < 8; v++) {
            const float *p = (const float *)(g_harena.map + c->bind_off[b] + v * st);
            fprintf(f, "   ");
            for (unsigned i = 0; i < st / 4; i++) {
                fprintf(f, " %g", p[i]);
            }
            fprintf(f, "\n");
        }
    }
    fprintf(f, "\nprogram constants (c0..c191):\n");
    const float *kc = (const float *)(g_harena.map + c->consts_off);
    for (unsigned i = 0; i < 192; i++) {
        fprintf(f, "  c%u = %g %g %g %g\n", i, kc[4 * i], kc[4 * i + 1], kc[4 * i + 2], kc[4 * i + 3]);
    }
    fclose(f);
    /* its shaders' texts as the build makes them */
    uint32_t ns = 0;
    const uint32_t *tok = prog_find(k->vsh, &ns);
    char base[600];
    snprintf(base, sizeof(base), "%s.draw%d", g_dc.path, g_dc.detail);
    VkPipeline none = VK_NULL_HANDLE;
    t_devtexts = base;
    pipeline_build(k, tok, ns, false, &none);
    t_devtexts = NULL;
}

/* Detail DC_GEOMETRY: every draw's constants and vertices as they are, one
 * after another in PATH.geo, for a script that works the positions and the
 * depths out itself (tools/dev/geometry.py) */
#define DC_GEOMETRY 1000000

static void dc_geometry(const HleCmdDraw *c)
{
    if (!g_dc.geo) {
        return;
    }
    const uint32_t *rs = g_dr.st.rs;
    uint32_t h[64] = { 0x4F454744u /* "DGEO" */, g_dc.idx - 1, c->prim, c->count, (uint32_t)(c->vsh >> 32),
                       (uint32_t)c->vsh, c->nbind, c->tex[0], rs[RS_ZENABLE], rs[RS_ZFUNC], rs[RS_ZWRITEENABLE],
                       rs[RS_ALPHATESTENABLE], rs[RS_ALPHAFUNC], rs[RS_ALPHAREF], rs[RS_ALPHABLENDENABLE],
                       rs[RS_CULLMODE] };
    for (unsigned a = 0; a < HLE_DRAW_ATTRS; a++) {
        h[16 + a] = c->attr[a];
    }
    for (unsigned b = 0; b < c->nbind && b < HLE_DRAW_MAX_BIND; b++) {
        h[32 + b] = c->bind_stride[b];
    }
    fwrite(h, sizeof(h), 1, g_dc.geo);
    fwrite(g_harena.map + c->consts_off, 16, 192, g_dc.geo);
    const uint16_t *ix = c->ib_off != UINT32_MAX ? (const uint16_t *)(g_harena.map + c->ib_off) : NULL;
    for (unsigned b = 0; b < c->nbind && b < HLE_DRAW_MAX_BIND; b++) {
        for (uint32_t i = 0; i < c->count; i++) {
            const uint64_t o = c->bind_off[b] + (uint64_t)(ix ? ix[i] : i) * c->bind_stride[b];
            static const uint8_t none[256];
            const bool in = o + c->bind_stride[b] <= g_harena.alloc.size && c->bind_stride[b] <= sizeof(none);
            fwrite(in ? (const uint8_t *)g_harena.map + o : none, 1, MIN(c->bind_stride[b], sizeof(none)), g_dc.geo);
        }
    }
}

/* (back.c, each swap) the frame captured written, the next armed, the
 * skips taken */
/* The per-frame record: a row a swap */
#define FR_RING 8192
static struct {
    uint64_t t_ns;
    uint32_t build_us, inplace, ub, skipped, newp, draws;
} g_fr[FR_RING];
static uint64_t g_fr_n;                 /* rows written (atomic for the reader) */
static uint64_t g_fr_prev[4];

size_t hle_devcap_frames(uint64_t since, char *buf, size_t cap, uint64_t *next)
{
    const uint64_t n = __atomic_load_n(&g_fr_n, __ATOMIC_ACQUIRE);
    uint64_t i = since + FR_RING < n ? n - FR_RING + 16 : since;
    size_t len = 0;
    for (; i < n && len + 96 < cap; i++) {
        const __typeof__(g_fr[0]) *f = &g_fr[i % FR_RING];
        len += (size_t)snprintf(buf + len, cap - len, "%s[%llu,%llu,%u,%u,%u,%u,%u,%u]", len ? "," : "",
                                (unsigned long long)i, (unsigned long long)(f->t_ns / 1000), f->build_us, f->inplace,
                                f->ub, f->skipped, f->newp, f->draws);
    }
    *next = i > n ? n : i;           /* (asked past the end: from now on) */
    return len;
}

void hle_draw_devcap_swap(uint64_t swap)
{
    {
        const uint64_t c[4] = { g_dr.inplace, g_dr.ub_draws, g_dr.drops[DROP_PENDING], g_dr.npipes };
        __typeof__(g_fr[0]) *f = &g_fr[g_fr_n % FR_RING];
        f->t_ns = (uint64_t)hle_now_ns();
        f->build_us = (uint32_t)(g_dc_build_ns / 1000);
        f->inplace = (uint32_t)(c[0] - g_fr_prev[0]);
        f->ub = (uint32_t)(c[1] - g_fr_prev[1]);
        f->skipped = (uint32_t)(c[2] - g_fr_prev[2]);
        f->newp = c[3] >= g_fr_prev[3] ? (uint32_t)(c[3] - g_fr_prev[3]) : 0;
        f->draws = g_dc.idx;
        memcpy(g_fr_prev, c, sizeof(c));
        g_dc_build_ns = 0;
        __atomic_add_fetch(&g_fr_n, 1, __ATOMIC_RELEASE);
    }
    dc_skip_parse();
    g_dc.last_draws = g_dc.idx;
    g_dc.last_interp = g_dc.cur_interp;
    g_dc.last_pending = g_dc.cur_pending;
    g_dc.last_dropped = g_dc.cur_dropped;
    g_dc.cur_interp = g_dc.cur_pending = g_dc.cur_dropped = 0;
    if (g_dc.on) {
        g_dc.on = false;
        if (g_dc.geo) {
            fclose(g_dc.geo);
            g_dc.geo = NULL;
        }
        char tmp[600];
        snprintf(tmp, sizeof(tmp), "%s.tmp", g_dc.path);
        FILE *f = fopen(tmp, "w");
        if (f) {
            fprintf(f, "{\"frame\":%llu,\"draws_in_frame\":%u,\"recorded\":%u,\"draws\":[\n",
                    (unsigned long long)g_dc.frame, g_dc.idx, g_dc.n);
            for (unsigned i = 0; i < g_dc.n; i++) {
                const DcDraw *d = &g_dc.d[i];
                fprintf(f, "%s{\"i\":%u,\"status\":\"%s\"", i ? ",\n" : "", d->idx, k_dc_status[d->status]);
                if (d->status == DC_DROPPED) {
                    static const char *const k_why[] = { "no_state", "no_target", "skipped_debug",
                                                         "no_pipeline", "building" };
                    fprintf(f, ",\"why\":\"%s\"", d->why < ARRAY_SIZE(k_why) ? k_why[d->why] : "?");
                }
                fprintf(f, ",\"prim\":%u,\"count\":%u,\"indexed\":%u,\"vsh\":\"%016llx\","
                        "\"nbind\":%u,\"psh\":%u,\"key\":\"%016llx\",\"rt\":[%u,\"0x%x\",%u,%u,%u],"
                        "\"ds\":[%u,\"0x%x\"],\"tex\":[",
                        d->prim, d->count, d->indexed, (unsigned long long)d->vsh, d->nbind, d->psh,
                        (unsigned long long)d->key, d->rt, d->rt_xfmt, d->rt_w, d->rt_h, d->rt_scale, d->ds,
                        d->ds_xfmt);
                for (unsigned t = 0, nt = 0; t < 4; t++) {
                    static const char *const k_kind[] = { "none", "texture", "surface", "missing" };
                    if (d->tex[t]) {
                        fprintf(f, "%s[%u,%u,\"%s\",\"0x%x\",%u,%u,%u]", nt++ ? "," : "", t, d->tex[t],
                                k_kind[d->tex_kind[t]], d->tex_xfmt[t], d->tex_w[t], d->tex_h[t], d->tex_lv[t]);
                    }
                }
                fprintf(f, "],\"z\":[%u,%u,%u],\"atest\":[%u,%u,%u],\"blend\":[%u,%u,%u,%u],\"cwrite\":\"0x%x\","
                        "\"cull\":%u,\"stencil\":[%u,%u],\"fog\":%u,\"wbuf\":%u,\"dither\":%u",
                        d->zen, d->zfunc, d->zwrite, d->aten, d->afunc, d->aref, d->ablend, d->src, d->dst,
                        d->bop, d->cwrite, d->cull, d->sten, d->sfunc, d->fog, d->wbuf, d->dither);
                if (isfinite(d->zofs[0]) && isfinite(d->zofs[1]) && (d->zofs[0] || d->zofs[1])) {
                    fprintf(f, ",\"offset\":[%g,%g]", d->zofs[0], d->zofs[1]);
                }
                if (isfinite(d->zmin) && isfinite(d->zmax)) {
                    fprintf(f, ",\"clip\":[%u,%g,%g]", d->zclamp, d->zmin, d->zmax);
                }
                fprintf(f, "}");
            }
            fprintf(f, "\n]}\n");
            fclose(f);
            remove(g_dc.path);
            rename(tmp, g_dc.path);
        }
        hle_log("xbased-hle-dev", "frame %llu captured: %u draws -> %s", (unsigned long long)g_dc.frame,
                g_dc.n, g_dc.path);
    }
    const uint32_t g = __atomic_load_n(&g_dc.req_gen, __ATOMIC_ACQUIRE);
    if (g != g_dc.seen_gen) {
        g_dc.seen_gen = g;
        if (!g_dc.d) {
            g_dc.d = g_new0(DcDraw, DC_MAX);
        }
        snprintf(g_dc.path, sizeof(g_dc.path), "%s", g_dc.req_path);
        g_dc.detail = g_dc.req_detail;
        g_dc.detail_hit = false;
        if (g_dc.detail == DC_GEOMETRY) {
            char p[600];
            snprintf(p, sizeof(p), "%s.geo", g_dc.path);
            g_dc.geo = fopen(p, "wb");
        }
        g_dc.stn_seen = 0;
        g_dc.on = true;
        g_dc.n = 0;
        g_dc.frame = swap + 1;
    }
    g_dc.idx = 0;
    g_dc.last_rec = -1;
}
#endif

/* A draw the back end drops: counted by reason (hle_draw_ff_diag), the
 * first of each reason logged with the draw. */
static void drop(int why, const HleCmdDraw *c, uint32_t rt_id, uint32_t ds_id)
{
    if (g_dry) {
        return;                         /* (a dry run's: hle_draw_dry) */
    }
    static const char *const k_why[] = { "no state", "no target", "skipped (debug)", "no pipeline",
                                         "pipeline being built" };
#ifdef XBASED_DEVCTL
    dc_rec(c, rt_id, ds_id, why == DROP_PENDING ? DC_PENDING : why == DROP_PIPE ? DC_FAILED : DC_DROPPED,
           (unsigned)why, NULL);
#endif
    if (g_dr.drops[why]++ == 0) {
        hle_log("xbased-hle-back", "draw dropped (%s): n=%u prim=%u vsh=%016llx "
                "nbind=%u tex=%u,%u,%u,%u rt=%u ds=%u", k_why[why], c->count, c->prim,
                (unsigned long long)c->vsh, c->nbind, c->tex[0], c->tex[1], c->tex[2],
                c->tex[3], rt_id, ds_id);
    }
}

/* What the interpreters' pipelines of g_ub.dyn leave to the command buffer */
typedef struct UbDyn {
    uint32_t blend_en, src, dst, op, wmask, clamp, poly, lw;
} UbDyn;

/* ---- state recorded into the command buffer ----------------------------------
 * Consecutive draws repeat most of their state (Blinx: 14,000 draws a frame
 * that differ in their vertices and now and then texture or cull mode), and
 * each command costs both the driver and the GPU. The state the draws last
 * recorded into the current command buffer is kept and only what changed is
 * recorded again. A new command buffer, or anything else that binds a
 * pipeline or sets dynamic state in it (masked clears, gamma), forgets it
 * (hle_draw_state_lost). Dynamic state and bindings outlive render pass
 * instances within a command buffer; all draw pipelines share g_dr.layout. */
static struct {
    bool valid;
    VkPipeline pipe;
    VkDescriptorSet set0;               /* caps.bindless off: the draw's own (fixed_bind) */
    uint32_t set1_off;
    uint32_t uoff;                      /* the interpreters' config's (their set) */
    UbDyn udyn;                         /* the state set for their pipelines (ub_dyn_state) */
    uint32_t coarse;                    /* their draws' pixels shaded this many by as many */
    VkViewport vp;
    VkRect2D sc;
    HleFfPush pc;
    uint32_t cull, ff, topo, zt, zw, zop, bias_en, stn, sop[4], smask, swmask, sref;
    uint32_t sraw[4];               /* the registers sop was translated from */
    float bias[2], bc[4];
    uint32_t nbd, nad;
    VkVertexInputBindingDescription2EXT bd[HLE_DRAW_MAX_BIND];
    VkVertexInputAttributeDescription2EXT ad[HLE_DRAW_ATTRS];
    VkBuffer vbuf[HLE_DRAW_MAX_BIND];
    VkDeviceSize voff[HLE_DRAW_MAX_BIND];
    VkBuffer ibuf;
    bool bc_lost;                   /* a pipeline without colour zeroed the driver's
                                       blend constants (HLE_QUIRK_BLEND_CONST_RESET) */
} g_rec;

static void ub_dyn_state(VkCommandBuffer cb, const UbDyn *d)
{
    const VkBool32 en = d->blend_en != 0;
    const VkColorBlendEquationEXT eq = {
        .srcColorBlendFactor = blend_factor(d->src), .dstColorBlendFactor = blend_factor(d->dst),
        .colorBlendOp = blend_op(d->op),
        .srcAlphaBlendFactor = blend_factor(d->src), .dstAlphaBlendFactor = blend_factor(d->dst),
        .alphaBlendOp = blend_op(d->op) };
    const VkColorComponentFlags wm = d->wmask;
    T.vkCmdSetColorBlendEnableEXT(cb, 0, 1, &en);
    T.vkCmdSetColorBlendEquationEXT(cb, 0, 1, &eq);
    T.vkCmdSetColorWriteMaskEXT(cb, 0, 1, &wm);
    T.vkCmdSetDepthClampEnableEXT(cb, d->clamp != 0);
    T.vkCmdSetPolygonModeEXT(cb, d->poly == 1 ? VK_POLYGON_MODE_LINE : d->poly == 2 ? VK_POLYGON_MODE_POINT
                                                                                    : VK_POLYGON_MODE_FILL);
    T.vkCmdSetLineWidth(cb, d->lw ? (float)d->lw / 8.0f : 1.0f);
}

/* debug probe: the recorded state a draw runs with, without its per-draw
 * offsets (constants, vertex and index buffers) */
static uint32_t rec_state_hash(void)
{
    uint32_t h = probe_hash((const uint8_t *)&g_rec.vp, sizeof(g_rec.vp));
    h ^= probe_hash((const uint8_t *)&g_rec.sc, sizeof(g_rec.sc)) * 3u;
    h ^= probe_hash((const uint8_t *)&g_rec.pc, sizeof(g_rec.pc)) * 5u;
    h ^= probe_hash((const uint8_t *)&g_rec.cull,
                    offsetof(typeof(g_rec), nbd) - offsetof(typeof(g_rec), cull)) * 7u;
    h ^= probe_hash((const uint8_t *)g_rec.bd, g_rec.nbd * sizeof(g_rec.bd[0])) * 11u;
    h ^= probe_hash((const uint8_t *)g_rec.ad, g_rec.nad * sizeof(g_rec.ad[0])) * 13u;
    return h;
}

void hle_draw_rec_begin(VkCommandBuffer cb)
{
    if (g_dr.ready) {
        white_init(cb);
    }
}

void hle_draw_state_lost(void)
{
    memset(&g_rec, 0, sizeof(g_rec));   /* also what a draw does not record */
    g_rec.bc_lost = hle_quirk(HLE_QUIRK_BLEND_CONST_RESET);    /* whatever was bound */
}

void hle_draw_depth_lost(void)
{
    g_rec.zt = g_rec.zw = g_rec.zop = g_rec.stn = UINT32_MAX;
}

/* A strip batch bound its own index buffer (batch.c). */
/* caps.bindless off: the draw's textures (pc's slots and samplers) bound as
 * set 0, a set of the draw's own: stage s's images at s, its sampler at 1 + s
 * (0: the first sampler, for the shaders' size queries). pc.tex then names
 * those places, the same for every draw (hle_glsl_fixed_slots). */
static void fixed_bind(VkCommandBuffer cb, HleFfPush *pc)
{
    FixedKey k;
    const FixedImg *img[HLE_FF_STAGES];
    for (unsigned s = 0; s < HLE_FF_STAGES; s++) {
        uint32_t slot = MIN(pc->tex[s] & 0xFFFFu, HLE_MAX_IMAGES - 1u), smp = (pc->tex[s] >> 16) & 0x0FFFu;
        img[s] = &g_dr.mirror[slot];
        k.id[s] = g_dr.mirror_id[slot];
        smp = smp < g_dr.nsmp ? smp : 0;
        k.smp[s] = g_dr.smp[smp].s;
        const uint32_t si = (1u + s) | ((uint32_t)g_dr.smp[smp].lodb << HLE_LODB_SHIFT & 0x0FFFu);
        pc->tex[s] = s | si << 16 | (pc->tex[s] & (HLE_TEX_NEAREST | HLE_TEX_CONV | HLE_TEX_SMOOTH2D));
    }
    VkDescriptorSet set = fixed_set(&k, img);
    if (set && (!g_rec.valid || g_rec.set0 != set)) {
        g_rec.set0 = set;
        T.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_dr.layout, 0, 1, &set,
                                  0, NULL);
    }
}

void hle_draw_ibuf_lost(void)
{
    g_rec.ibuf = VK_NULL_HANDLE;
}

void hle_draw_set0_lost(void)
{
    g_rec.set0 = VK_NULL_HANDLE;
}

/* new != the recorded value (always when nothing is recorded); records it */
#define REC_CHANGED(field, val) \
    ((!g_rec.valid || g_rec.field != (val)) ? (g_rec.field = (val), true) : false)

static bool rec_vertex_input(uint32_t nbd, const VkVertexInputBindingDescription2EXT *bd,
                             uint32_t nad, const VkVertexInputAttributeDescription2EXT *ad)
{
    bool same = g_rec.valid && g_rec.nbd == nbd && g_rec.nad == nad;
    for (uint32_t i = 0; same && i < nbd; i++) {
        same = g_rec.bd[i].binding == bd[i].binding && g_rec.bd[i].stride == bd[i].stride &&
               g_rec.bd[i].inputRate == bd[i].inputRate &&
               g_rec.bd[i].divisor == bd[i].divisor;
    }
    for (uint32_t i = 0; same && i < nad; i++) {
        same = g_rec.ad[i].location == ad[i].location && g_rec.ad[i].binding == ad[i].binding &&
               g_rec.ad[i].format == ad[i].format && g_rec.ad[i].offset == ad[i].offset;
    }
    if (same) {
        return false;
    }
    g_rec.nbd = nbd;
    g_rec.nad = nad;
    memcpy(g_rec.bd, bd, nbd * sizeof(bd[0]));
    memcpy(g_rec.ad, ad, nad * sizeof(ad[0]));
    return true;
}

static bool rec_vertex_buffers(uint32_t n, const VkBuffer *bufs, const VkDeviceSize *offs)
{
    bool same = g_rec.valid;
    for (uint32_t i = 0; same && i < n; i++) {
        same = g_rec.vbuf[i] == bufs[i] && g_rec.voff[i] == offs[i];
    }
    if (same) {
        return false;
    }
    memcpy(g_rec.vbuf, bufs, n * sizeof(bufs[0]));
    memcpy(g_rec.voff, offs, n * sizeof(offs[0]));
    return true;
}

/* The vertex index the draw starts at, with the bindings' offsets reduced by
 * it: draws walking one buffer then keep the same binding and differ only
 * in firstVertex. Bindings read per vertex must agree on it (stride-0
 * bindings ignore it); 0 when they do not. A stride 4 doesn't divide has it a
 * multiple of 4: the offsets stay as far from a word's edge (uber_places). */
static uint32_t first_vertex(uint32_t n, const uint32_t *stride, VkDeviceSize *offs)
{
    uint64_t q = UINT64_MAX;
    uint32_t odd = 0;
    for (uint32_t i = 0; i < n; i++) {
        odd |= stride[i] & 3;
        if (stride[i]) {
            uint64_t qi = offs[i] / stride[i];
            if (q != UINT64_MAX && qi != q) {
                return 0;
            }
            q = qi;
        }
    }
    if (q == UINT64_MAX || q > INT32_MAX) {
        return 0;
    }
    if (odd) {
        q &= ~(uint64_t)3;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (stride[i]) {
            offs[i] -= q * stride[i];
        }
    }
    return (uint32_t)q;
}

/* (g_ub.pull, a draw drawn by them) its arrays' places, in the words of the push
 * block they read (uber.h) */
static void uber_places(const HleCmdDraw *c, HleFfPush *pc)
{
    VkDeviceSize of[HLE_UBER_PULL_MANY];
    uint32_t st[HLE_UBER_PULL_MANY];
    const uint32_t nb = MIN(c->nbind, HLE_UBER_PULL_MANY);
    for (uint32_t i = 0; i < nb; i++) {
        st[i] = c->bind_stride[i];
        of[i] = c->bind_off[i];
    }
    if (!(g_norec & 2)) {
        first_vertex(nb, st, of);       /* (the draw's own, below) */
    }
    for (uint32_t i = 0; i < nb; i++) {
        const uint32_t w = (uint32_t)(of[i] / g_ub.unit) << 7 | (uint32_t)hle_uber_stride(st[i]);
        memcpy(&pc->mvp[hle_uber_place(i)], &w, 4);
    }
}

/* The dither a draw's colour has (psh.h HlePshKey.dither): SET_DITHER_ENABLE
 * into a 16-bit colour target, 1 for R5G6B5, 2 for the 5-5-5 ones; none
 * where the shader blends or a logic op writes (they take the byte as is) */
static uint8_t dither_mode(const HleCmdState *s, const HleVkSurf *rt)
{
    if (!rt || !s->rs[RS_DITHERENABLE] || !(rt->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {
        return 0;
    }
    switch (rt->fmt) {
    case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16:
        return 1;
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16: case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
    case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
        return 2;
    default:
        return 0;
    }
}

/* The draw's triangles recorded once more, as they are (its state bound) */
static void draw_again(VkCommandBuffer cb, const HleCmdDraw *c, uint32_t vfirst)
{
    if (c->ib_off != UINT32_MAX) {
        const bool restart = c->restart && g_hvk.caps.eds2;
        if (restart) {
            T.vkCmdSetPrimitiveRestartEnable(cb, VK_TRUE);
        }
        T.vkCmdDrawIndexed(cb, c->count, 1, c->ib_off / 2, (int32_t)vfirst, 0);
        if (restart) {
            T.vkCmdSetPrimitiveRestartEnable(cb, VK_FALSE);
        }
    } else {
        T.vkCmdDraw(cb, c->count, 1, vfirst, 0);
    }
}

void hle_draw_cmd_draw(const HleCmdDraw *c, VkCommandBuffer cb, uint32_t rt_id, uint32_t ds_id,
                       const HleCmdViewport *vpc)
{
#ifdef XBASED_DEVCTL
    if (!g_dry) {
        g_dc.idx++;
    }
#endif
    if (!g_dr.ready || !g_dr.st_valid) {
        drop(DROP_STATE, c, rt_id, ds_id);
        return;
    }
    const HleCmdState *s = &g_dr.st;
    HleVkSurf *rt = hle_surf_get(rt_id), *ds = hle_surf_get(ds_id);
    if (!rt && !ds) {
        drop(DROP_TARGET, c, rt_id, ds_id);
        return;
    }
#ifdef XBASED_DEVCTL
    if (!g_dry && (g_dc.nsk || g_dc.nvs) && dc_skipped(g_dc.idx - 1, c->vsh)) {
        dc_rec(c, rt_id, ds_id, DC_SKIPPED, 0, NULL);
        return;
    }
#endif
    {   /* debug: XBASED_HLE_SKIPVSH=<hash>[/<count>[/<alphatest>]][,...], those
         * programs' draws (with that index count, alpha test on/off) are dropped;
         * the property debug.xbased.skipvsh (same syntax, "0" = none) replaces
         * it live */
        HLE_RUN_ARRAY(uint64_t, skip, [8])
        HLE_RUN_ARRAY(int64_t, skip_n, [8])
        HLE_RUN_ARRAY(int64_t, skip_at, [8])
        HLE_RUN_STATIC(int, nskip, -1)
        HLE_RUN_STATIC(unsigned, polled, 0)
        HLE_RUN_ARRAY(char, last, [NC_PROP_VALUE_MAX])
        const char *e = NULL;
        char v[NC_PROP_VALUE_MAX];
        if (nskip < 0) {
            e = nc_devenv("XBASED_HLE_SKIPVSH");
        }
        if (polled != g_prop_gen) {
            polled = g_prop_gen;
            v[0] = 0;
            if (hle_prop_get("debug.xbased.skipvsh", v) > 0 && strcmp(v, last)) {
                snprintf(last, sizeof(last), "%s", v);
                e = v;
                hle_log("xbased-hle-pipe", "skipvsh: %s", v);
            }
        }
        if (e || nskip < 0) {
            nskip = 0;
            while (e && *e && nskip < 8) {
                char *end;
                skip_n[nskip] = skip_at[nskip] = -1;
                skip[nskip] = strtoull(e, &end, 16);
                if (*end == '/') {
                    skip_n[nskip] = strtoll(end + 1, &end, 10);
                }
                if (*end == '/') {
                    skip_at[nskip] = strtoll(end + 1, &end, 10);
                }
                /* "0" is none */
                nskip += skip[nskip] != 0;
                e = *end == ',' ? end + 1 : NULL;
            }
        }
        for (int i = 0; i < nskip; i++) {
            if (c->vsh == skip[i] && (skip_n[i] < 0 || c->count == (uint64_t)skip_n[i]) &&
                (skip_at[i] < 0 || (g_dr.st.rs[RS_ALPHATESTENABLE] != 0) == (skip_at[i] != 0))) {
                drop(DROP_SKIP, c, rt_id, ds_id);
                return;
            }
        }
    }
    {   /* debug: the property debug.xbased.vtok=<hash> logs that program's
         * tokens at its next draw */
        HLE_RUN_STATIC(uint64_t, want, 0)
        HLE_RUN_STATIC(unsigned, polled, 0)
        if (polled != g_prop_gen) {
            HLE_RUN_ARRAY(char, last, [NC_PROP_VALUE_MAX])
            polled = g_prop_gen;
            char v[NC_PROP_VALUE_MAX] = "";
            if (hle_prop_get("debug.xbased.vtok", v) > 0 && strcmp(v, last)) {
                snprintf(last, sizeof(last), "%s", v);
                want = strtoull(v, NULL, 16);
            }
        }
        uint32_t ns = 0;
        const uint32_t *tok = want && c->vsh == want ? prog_find(c->vsh, &ns) : NULL;
        if (tok) {
            want = 0;
            hle_log("xbased-hle-pipe", "vtok %016llx slots=%u", (unsigned long long)c->vsh, ns);
            for (uint32_t i = 0; i < ns; i++) {
                hle_log("xbased-hle-pipe", "  vtok %u: %08x %08x %08x %08x", i, tok[4 * i],
                        tok[4 * i + 1], tok[4 * i + 2], tok[4 * i + 3]);
            }
        }
    }
    PipeKey k;
    memset(&k, 0, sizeof(k));
    VkVertexInputAttributeDescription2EXT ad[HLE_DRAW_ATTRS];
    uint32_t na = 0, in = 0, ints = 0, cmps = 0, w1s = 0;
    if (c->nbind) {
        decl_attrs(c, ad, &na, &in, &ints, &cmps, &w1s);
    }
    HleFfPush pc;
    memset(&pc, 0, sizeof(pc));
    pc.fog_color = s->rs[RS_FOGCOLOR];
    memcpy(&pc.fog[0], &s->rs[RS_FOGSTART], 4);
    memcpy(&pc.fog[1], &s->rs[RS_FOGEND], 4);
    memcpy(&pc.fog[2], &s->rs[RS_FOGDENSITY], 4);
    if (s->psh) {
        /* register combiners: every stage samples its texture */
        const uint32_t vec = vector_stages(s->rs);
        for (unsigned st = 0; st < HLE_FF_STAGES; st++) {
            const uint32_t *tss = s->tss[st];
            uint32_t edge[HLE_TSS_COUNT];
            if (c->tex_edge >> st & 0x11u) {    /* clamped where it would wrap */
                memcpy(edge, tss, sizeof(edge));
                edge[TSS_ADDRESSU] = c->tex_edge >> st & 1 ? 3 : tss[TSS_ADDRESSU];
                edge[TSS_ADDRESSV] = c->tex_edge >> (4 + st) & 1 ? 3 : tss[TSS_ADDRESSV];
                tss = edge;
            }
            pc.tex[st] = stage_slot(c, st, rt_id, &pc.flags) |
                         sampler_index(tss, stage_lod_down(c, st, rt_id), shadow_fmt(c->tex[st]) == 2,
                                       (vec >> st) & 1) << 16 |
                         tex_nearest(s->tss[st]) |
                         (c->taps & HLE_DRAW_SOFT(st) ? 2u << HLE_TEX_CONV_SHIFT : 0);
        }
        k.psh = 1;
        hle_psh_key(s->rs, &k.pk);
        k.pk.fbfetch = hle_draw_fb_stages(c, rt_id);
        k.pk.alpha_test = s->rs[RS_ALPHATESTENABLE] != 0;
        k.pk.alpha_func = s->rs[RS_ALPHAFUNC] >= 0x200 ? (s->rs[RS_ALPHAFUNC] - 0x200) & 7 : 7;
        k.pk.flat = s->rs[RS_SHADEMODE] == 0x1D00;
        k.pk.fog = s->rs[RS_FOGENABLE] ? (s->rs[RS_FOGTABLEMODE] & 3) + 1 : 0;
        k.pk.fog_abs = (s->rs[RS_FOGTABLEMODE] >> 8) & 1;
        k.pk.specular = s->rs[RS_SPECULARENABLE] != 0;
        k.pk.point_sprite = c->prim == 0 && s->rs[RS_POINTSPRITEENABLE] != 0;
        /* Two-sided lighting (SET_LIGHT_TWO_SIDE_ENABLE): the faces turned
         * away take the program's oB0 / oB1 for their colours, as the console
         * draws them. Scaler counts its shadow volumes' faces into the frame
         * that way, +1 in front (oD0) and -1 behind (oB0) through ADDSIGNED:
         * with the front colour on both, every face added and the hero's
         * shadow came out a pale patch (#682). Triangles of programs that
         * write a back colour alone (points and lines face no way). */
        k.pk.two_side = s->rs[RS_TWOSIDEDLIGHTING] &&
                        (c->prim == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST ||
                         c->prim == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP ||
                         c->prim == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN) && prog_back(c->vsh);
        if (k.pk.two_side) {
            HLE_RUN_STATIC(unsigned, s_logged, 0)
            if (s_logged++ < 2) {
                hle_log("xbased-hle-back", "two-sided lighting: program %llx's back colours "
                        "on faces turned away", (unsigned long long)c->vsh);
            }
        }
        k.pk.out_bgra = rt && hle_surf_out_bgra(rt->fmt);
        for (unsigned st = 0; st < 4; st++) {
            k.pk.alpha_kill |= (c->tex[st] && s->tss[st][TSS_ALPHAKILL] != 0) << st;
        }
        HLE_RUN_STATIC(int, nosign, -1) /* debug: XBASED_HLE_TEXSIGN=0, textures unsigned (A/B) */
        if (nosign < 0) {
            const char *e = nc_devenv("XBASED_HLE_TEXSIGN");
            nosign = e && !strcmp(e, "0");
        }
        for (unsigned st = 0; st < 4 && !nosign; st++) {
            const unsigned sg = (s->tss[st][TSS_COLORSIGN] >> 28) & 15u;
            HleVkTex *tx = c->tex[st] && sg ? tex_find(c->tex[st]) : NULL;
            unsigned eff = 0;
            if (tx && hle_tex_sign_xor(tx->xfmt, sg, &eff)) {
                /* defined with its signed bytes flipped (pbdraw.c texture) */
                k.pk.dot_map |= eff << (16 + 4 * st);
                k.pk.input_tex |= 1u << st;
            } else if (c->tex[st]) {
                k.pk.dot_map |= sg << (16 + 4 * st);
            }
        }
        for (unsigned st = 0; st < 4; st++) {
            /* cylinder wrap of u, v (psh.h HLE_PSH_CYLWRAP) on a stage that looks its
             * texture up by its coordinates, where they wrap (address mode 1):
             * Yager's water (#726), u and v of its waves' stage */
            const unsigned m = (k.pk.tex_modes >> (5 * st)) & 0x1F, cw = s->tss[st][TSS_NV_CYLWRAP];
            if (m == HLE_PST_PROJECT2D || m == HLE_PST_PROJECT3D || m == HLE_PST_BUMPENVMAP ||
                m == HLE_PST_BUMPENVMAP_LUM) {
                k.pk.input_tex |= ((cw & 1u) && s->tss[st][TSS_ADDRESSU] == 1 ? 1u : 0u) << (22 + 2 * st);
                k.pk.input_tex |= ((cw & 2u) && s->tss[st][TSS_ADDRESSV] == 1 ? 1u : 0u) << (23 + 2 * st);
            }
        }
        for (unsigned st = 0; st < 4; st++) {   /* signed stages read point-sampled (HLE_PSH_TPOINT) */
            if (((HLE_PSH_TSIGN(&k.pk) >> (4 * st)) & 15) && s->tss[st][TSS_MAGFILTER] == 1) {
                k.pk.dot_map |= 1u << (12 + st);
            }
        }
        if (HLE_PSH_TSIGN(&k.pk)) {
            HLE_RUN_STATIC(unsigned, s_logged, 0)
            if (s_logged < 8) {
                s_logged++;
                hle_log("xbased-hle-pipe", "signed texture draw: channels %04x modes %05x "
                        "(first 8 logged)", HLE_PSH_TSIGN(&k.pk), k.pk.tex_modes);
            }
        }
        for (unsigned st = 0; st < 4; st++) {
            unsigned sf = shadow_fmt(c->tex[st]);
            if (!sf && c->tex[st] && (c->tex_zcol >> st & 1)) {
                sf = 1;                         /* D24S8 words in a colour target (#540) */
                k.pk.shadow_col |= 1u << st;
            }
            if (sf) {
                k.pk.shadow |= 1u << st;
                k.pk.shadow_fmt |= sf << (2 * st);
            }
        }
        for (unsigned st = 0; st < 4; st++) {
            /* the colour key (psh.c color_key): the stage's operation and
             * colour, its alpha left out for a texture without one */
            const unsigned op = s->tss[st][TSS_COLORKEYOP] & 3;
            if (op && c->tex[st]) {
                const HleVkTex *t = tex_find(c->tex[st]);
                const HleVkSurf *sf = t ? NULL : hle_surf_get(c->tex[st]);
                const uint32_t xf = t ? t->xfmt : sf ? sf->d.xfmt : 0;
                const bool noalpha = xf == HLE_XFMT_X8R8G8B8 || xf == HLE_XFMT_LIN_X8R8G8B8 ||
                                     xf == HLE_XFMT_X1R5G5B5 || xf == HLE_XFMT_LIN_X1R5G5B5;
                k.pk.tex_modes |= HLE_PSH_CKEY_BITS(st, op, noalpha);
                k.pk.ckey[st] = s->tss[st][TSS_COLORKEYCOLOR] & (noalpha ? 0x00FFFFFFu : 0xFFFFFFFFu);
            }
        }
        for (unsigned st = 0; st < 4; st++) {
            /* the bound texture's dimensionality picks the fetch, as on the
             * NV2A (and xemu): a volume under a 2D-coordinate mode is read in
             * 3D (Conker's menu: animated electricity, a 256 x 128 x 4 volume,
             * bump-env mapped), PROJECT3D on a 2D texture s/q, t/q */
            unsigned m = (k.pk.tex_modes >> (5 * st)) & 0x1F;
            HleVkTex *t = c->tex[st] ? tex_find(c->tex[st]) : NULL;
            const HleVkSurf *sf = c->tex[st] && !t ? hle_surf_get(c->tex[st]) : NULL;
            bool vol = t && t->vol, cube = (t && t->faces == 6) || (sf && sf->d.faces == 6);
            bool flat = c->tex[st] && !vol && !cube;
            if (vol) {
                k.pk.vol |= 1u << st;
            } else if (m == HLE_PST_PROJECT3D && flat && !((k.pk.shadow >> st) & 1)) {
                k.pk.tex_modes -= (HLE_PST_PROJECT3D - HLE_PST_PROJECT2D) << (5 * st);
            }
            /* ... and a 2D texture under a mode that fetches a cube or a
             * volume, a cube under PROJECT2D (psh.h HLE_PSH_TKIND): the
             * other kinds' views of its slot are the white texture's */
            const bool cube_mode = m == HLE_PST_CUBEMAP || m == HLE_PST_DOT_STR_CUBE ||
                                   m == HLE_PST_DOT_RFLCT_DIFF || m == HLE_PST_DOT_RFLCT_SPEC ||
                                   m == HLE_PST_DOT_RFLCT_SPEC_CONST;
            if (!((k.pk.fbfetch >> st) & 1) && !((k.pk.shadow >> st) & 1) &&
                ((flat && (cube_mode || m == HLE_PST_DOT_STR_3D)) || (cube && m == HLE_PST_PROJECT2D))) {
                k.pk.compare |= HLE_PSH_TKIND_BIT(st);
            }
        }
        /* the stages that sample a 2D image through samp() (as psh.c
         * generates it) whose linear texture is part of a larger surface:
         * their texel coordinates kept to the texture's own size. Vertex
         * program draws (pc.scr unused) have one in each of pc.scr's words
         * (HLE_PSH_RECT4); fixed function, the first stage's in fog.w.
         * Prince of Persia: The Sands of Time's glow adds four levels of a
         * blur in one draw, 10 x 7, 20 x 15 and 40 x 30 images in 16-, 32-
         * and 48-pixel targets (the pitch's 64-byte multiple): kept to the
         * first one's size alone, the others' filters read the columns never
         * drawn, and the glow put a band of their stale colours down the
         * right of the screen. A shadow buffer's stage (psh.c shadow_sample)
         * the same: Group S Challenge's race draws its cars' depth into the
         * top 128 rows of a 2048-pixel-wide buffer the menus had drawn 256
         * rows of, and compares against it as a 2048 x 128 texture with a
         * far-depth border. Read as the 256-row surface, the menus' old depth
         * below row 128 put the ground around the cars in shadow where the
         * border lights it: dark blocks beside and ahead of the cars (#720). */
        for (unsigned st = 0; st < 4; st++) {
            const unsigned m = (k.pk.tex_modes >> (5 * st)) & 0x1F;
            const bool v = (k.pk.vol >> st) & 1;
            const bool sh = (k.pk.shadow >> st) & 1;
            const bool samp2d = m == HLE_PST_DOT_ST || m == HLE_PST_BRDF || m == HLE_PST_DOT_ZW ||
                                (m == HLE_PST_DOT_STR_3D && HLE_PSH_TKIND(&k.pk, st)) ||
                                m > HLE_PST_DOT_RFLCT_SPEC_CONST ||
                                ((m == HLE_PST_PROJECT2D || m == HLE_PST_BUMPENVMAP ||
                                  m == HLE_PST_BUMPENVMAP_LUM) && !v) ||
                                ((m == HLE_PST_DPNDNT_AR || m == HLE_PST_DPNDNT_GB) && !st);
            const bool shadow2d = sh && !v && (m == HLE_PST_PROJECT2D || m == HLE_PST_PROJECT3D);
            if (((samp2d && !sh) || shadow2d) && !((k.pk.fbfetch >> st) & 1) &&
                (pc.tex[st] & 0xFFFFu)) {
                const uint32_t r = lin_rect(c, s, st);
                if (r) {
                    memcpy(&pc.scr[st], &r, 4);
                    k.pk.vol |= HLE_PSH_RECT4;
                }
            }
        }
        if (k.pk.shadow) {
            uint32_t f = s->rs[RS_SHADOWFUNC];
            HLE_RUN_STATIC(int, lit, -1) /* debug: XBASED_HLE_SHADOWLIT, always lit */
            if (lit < 0) {
                lit = nc_devenv("XBASED_HLE_SHADOWLIT") != NULL;
            }
            /* D3DCMP_* (0x200 + n), or SET_SHADOW_COMPARE_FUNC's word as
             * pushed: the NV2A keeps its low 3 bits */
            k.pk.shadow |= (lit ? 7 : f & 7) << 4;
            HLE_RUN_STATIC(unsigned, s_logged, 0)
            if (s_logged < 4) {
                s_logged++;
                hle_log("xbased-hle-pipe", "shadow draw: stages=%x fmt=%x func=%x modes=%05x "
                        "tex=%u,%u,%u,%u", k.pk.shadow & 15, k.pk.shadow_fmt, f,
                        k.pk.tex_modes, c->tex[0], c->tex[1], c->tex[2], c->tex[3]);
            }
        }
        HLE_RUN_STATIC(int, psdbg, -1)
        if (psdbg < 0) {
            const char *e = nc_devenv("XBASED_HLE_PSDBG");     /* debug: HlePshKey.debug */
            psdbg = e ? atoi(e) : 0;
        }
        {   /* on demand: debug.xbased.psdbg=<view> (0 = off) switches the combiner
             * debug view live. Polled by draws seen, not drawn: a view whose pipelines
             * cannot be made drops every draw, and must still be switched off. */
            HLE_RUN_STATIC(unsigned, polled, 0)
            if (polled != g_prop_gen) {
                char v[NC_PROP_VALUE_MAX] = "";
                polled = g_prop_gen;
                if (hle_prop_get("debug.xbased.psdbg", v) > 0) {
                    psdbg = atoi(v);
                }
            }
        }
        k.pk.debug = psdbg;
        for (unsigned i = 0; i < 8; i++) {
            pc.psc[i] = s->rs[HLE_PS_C0 + i];
            pc.psc[8 + i] = s->rs[HLE_PS_C1 + i];
        }
        pc.psc[16] = s->rs[HLE_PS_FINAL_C0];
        pc.psc[17] = s->rs[HLE_PS_FINAL_C1];
        for (unsigned st = 1; st < 4; st++) {   /* each bump stage's matrix */
            unsigned m = (k.pk.tex_modes >> (5 * st)) & 0x1F;
            if (m == HLE_PST_BUMPENVMAP || m == HLE_PST_BUMPENVMAP_LUM) {
                const uint32_t *t = s->tss[st];
                uint32_t *mt = st == 3 ? pc.bump3 : &pc.bump[2 * (st - 1)];
                mt[0] = half2(t[TSS_BUMPENVMAT00], t[TSS_BUMPENVMAT00 + 1]);
                mt[1] = half2(t[TSS_BUMPENVMAT00 + 2], t[TSS_BUMPENVMAT00 + 3]);
                pc.bumpl[st - 1] = half2(t[TSS_BUMPENVLSCALE], t[TSS_BUMPENVLSCALE + 1]);
            }
        }
        psframe_log(c, s, &k.pk, rt_id, pc.psc);
        HLE_RUN_STATIC(unsigned, s_logged, 0)
        HLE_RUN_STATIC(unsigned, s_cube, 0)
        HleVkTex *t3 = tex_find(c->tex[3]);
        bool cube_draw = t3 && t3->faces == 6 && s_cube < 12;
        s_cube += cube_draw;
        if (pslog_on() && (cube_draw || (s_logged < 40 && g_dr.draws % 97 == 0))) {
            if (cube_draw) {
                const HlePshKey *q = &k.pk;
                hle_log("xbased-hle-pipe", "cube draw: count=%x final=%08x/%08x c0=%08x %08x "
                        "%08x %08x c1=%08x %08x %08x %08x", q->count, q->final_abcd,
                        q->final_efg, pc.psc[0], pc.psc[1], pc.psc[2], pc.psc[3], pc.psc[8],
                        pc.psc[9], pc.psc[10], pc.psc[11]);
                for (unsigned i = 0; i < (q->count & 0xFF) && i < 8; i++) {
                    hle_log("xbased-hle-pipe", "  stage %u rgb %08x -> %05x  alpha %08x -> %05x",
                            i, q->rgb_in[i], q->rgb_out[i], q->alpha_in[i], q->alpha_out[i]);
                }
                /* the vertex program (once per program), for host-side study */
                HLE_RUN_ARRAY(uint64_t, s_dumped, [8])
                uint32_t ns = 0;
                const uint32_t *tok = c->vsh ? prog_find(c->vsh, &ns) : NULL;
                bool seen = false;
                for (unsigned i = 0; i < 8; i++) {
                    seen |= s_dumped[i] == c->vsh;
                }
                if (tok && !seen) {
                    for (unsigned i = 0; i < 8; i++) {
                        if (!s_dumped[i]) {
                            s_dumped[i] = c->vsh;
                            break;
                        }
                    }
                    hle_log("xbased-hle-pipe", "  vsh %016llx slots=%u in=%x attrs=%x %x %x %x %x",
                            (unsigned long long)c->vsh, ns, in, c->attr[0], c->attr[2],
                            c->attr[3], c->attr[4], c->attr[9]);
                    const float (*cf)[4] = (const float (*)[4])(g_harena.map + c->consts_off);
                    static const unsigned k_c[] = { 58, 59, 97, 126, 128, 147, 148, 149, 150,
                                                    152, 163 };
                    for (unsigned i = 0; i < ARRAY_SIZE(k_c); i++) {
                        hle_log("xbased-hle-pipe", "  c[%u] = %g %g %g %g", k_c[i],
                                cf[k_c[i]][0], cf[k_c[i]][1], cf[k_c[i]][2], cf[k_c[i]][3]);
                    }
                    for (uint32_t i = 0; i < ns; i += 2) {
                        const uint32_t *t = tok + 4 * i;
                        hle_log("xbased-hle-pipe", "  vtok %u: %08x %08x %08x %08x %08x %08x %08x "
                                "%08x", i, t[0], t[1], t[2], t[3], i + 1 < ns ? t[4] : 0,
                                i + 1 < ns ? t[5] : 0, i + 1 < ns ? t[6] : 0,
                                i + 1 < ns ? t[7] : 0);
                    }
                }
            }
            s_logged++;
            hle_log("xbased-hle-pipe", "psdraw tex=%05x c0=%08x %08x %08x c1=%08x %08x %08x "
                    "fc=%08x %08x fog=%08x %.3g %.3g %.3g en=%u mode=%u tex=%u,%u,%u,%u",
                    k.pk.tex_modes, pc.psc[0], pc.psc[1], pc.psc[2], pc.psc[8], pc.psc[9],
                    pc.psc[10], pc.psc[16], pc.psc[17], pc.fog_color, pc.fog[0], pc.fog[1],
                    pc.fog[2], s->rs[RS_FOGENABLE], s->rs[RS_FOGTABLEMODE], c->tex[0],
                    c->tex[1], c->tex[2], c->tex[3]);
            for (unsigned st = 0; st < 4; st++) {
                HleVkTex *tx = tex_find(c->tex[st]);
                if (tx) {
                    hle_log("xbased-hle-pipe", "  t%u id=%u xfmt=0x%x %ux%u levels=%u faces=%u "
                            "vkfmt=%d", st, tx->id, tx->xfmt, tx->w, tx->h, tx->levels,
                            tx->faces, (int)tx->fmt);
                }
            }
        }
    }
    k.vsh = c->vsh;
    k.vk.in_mask = in;
    for (uint32_t loc = 0; loc < HLE_DRAW_ATTRS && loc < 16; loc++) {
        if ((in >> loc) & 1 && ((uint8_t)c->attr[loc] >> 4) == 7) {
            k.vk.in_mask |= 1u << (16 + loc);   /* "3W": (x, y, 0, w) (vsh.h) */
        }
    }
    k.vk.int_mask = ints;
    k.vk.cmp_mask = cmps;
    k.vk.w1_mask = (uint16_t)w1s;
    k.vk.flat = s->rs[RS_SHADEMODE] == 0x1D00;
    k.vk.spec_off = !s->spec;
    k.vk.fog_table = s->rs[RS_FOGENABLE] && (s->rs[RS_FOGTABLEMODE] & 3) != 0;
    /* the fog a vertex of a program writing no oFog finds left (vsh.c tail:
     * by gl_VertexIndex mod 6, the draw's vertex i the first vertex + i):
     * its vertex i's at i mod 6 (pb/pbdraw.c g_fogc), in mvp[0 .. 5]; nothing
     * left, unfogged (factor 1, distance 0 under the table modes) */
    uint32_t vf = 0;
    if (c->fog_carry_on && c->nbind && !(g_norec & 2)) {
        uint32_t st[HLE_DRAW_MAX_BIND];
        VkDeviceSize of[HLE_DRAW_MAX_BIND];
        const uint32_t nb = MIN(c->nbind, (uint32_t)HLE_DRAW_MAX_BIND);
        for (uint32_t i = 0; i < nb; i++) {
            st[i] = c->bind_stride[i];
            of[i] = c->bind_off[i];
        }
        vf = first_vertex(nb, st, of);
    }
    for (unsigned m = 0; m < 6; m++) {
        const float f = c->fog_carry_on ? c->fog_carry[(m + 6 - vf % 6) % 6] : NAN;
        pc.mvp[m] = isnan(f) ? (k.vk.fog_table ? 0.0f : 1.0f) : f;
    }
    if (!s->psh) {                      /* (no combiners pushed yet: the vertices' colour) */
        k.ps.flat = s->rs[RS_SHADEMODE] == 0x1D00;
        k.ps.alpha_test = s->rs[RS_ALPHATESTENABLE] != 0;
        k.ps.alpha_func = s->rs[RS_ALPHAFUNC] >= 0x200 ? (s->rs[RS_ALPHAFUNC] - 0x200) & 7 : 7;
        k.ps.specular = s->rs[RS_SPECULARENABLE] != 0;
        k.ps.fog = s->rs[RS_FOGENABLE] ? (s->rs[RS_FOGTABLEMODE] & 3) + 1 : 0;
        k.ps.point_sprite = c->prim == 0 && s->rs[RS_POINTSPRITEENABLE] != 0;
        k.ps.out_bgra = rt && hle_surf_out_bgra(rt->fmt);
    }
    k.blend_en = s->rs[RS_ALPHABLENDENABLE] != 0 &&
                 !(s->psh && k.pk.debug == 17 && (k.pk.shadow & 15));  /* debug view 17 */
    k.src = s->rs[RS_SRCBLEND];
    k.dst = s->rs[RS_DESTBLEND];
    k.op = s->rs[RS_BLENDOP];
    const uint32_t lop = s->rs[HLE_RS_NV_LOGICOP];
    if (lop) {
        /* (a GPU without them writes the draw's colour. No title known asks for
         * another than COPY and NOOP: a log tells of one that does) */
        k.op = g_hvk.caps.logic_op ? lop : 0x8006;
        k.src = k.dst = 0;
        HLE_RUN_STATIC(uint32_t, s_told, 0)
        if (!(s_told >> (lop & 15) & 1)) {
            s_told |= 1u << (lop & 15);
            hle_log("xbased-hle-back", "logic operation %x%s", lop,
                    g_hvk.caps.logic_op ? "" : ": not this GPU's, the draw's colour written");
        }
    }
    /* A target whose format has no alpha of its own (X8R8G8B8, X1R5G5B5:
     * the bits are forced) blends as if its alpha were 1; its image has an
     * alpha channel here, holding whatever the draws put out. Dinosaur
     * Hunting composites its smoke by the destination's alpha into such a
     * target (black blots on the water). Bound so over an image that has one
     * (rt_xa), it is left out of the write too. */
    if (k.blend_en && rt && (c->rt_xa || rt->d.xfmt == HLE_XFMT_X8R8G8B8 || rt->d.xfmt == HLE_XFMT_LIN_X8R8G8B8 ||
                             rt->d.xfmt == HLE_XFMT_X1R5G5B5 || rt->d.xfmt == HLE_XFMT_LIN_X1R5G5B5)) {
        k.src = hle_kv_blend_factor_forced_alpha(k.src);
        k.dst = hle_kv_blend_factor_forced_alpha(k.dst);
    }
    /* The NV2A's signed equations, ADDSIGNED (0xF006) and REVSUBTRACTSIGNED
     * (0xF005), add and subtract the colours as two's-complement bytes,
     * saturating: Midnight Club 3 counts its headlight volumes' front and back
     * faces into the alpha of a cleared light mask, so the faces in front of
     * the road cancel to 0 (an unsigned subtract clamps at 0 and the add then
     * lights everything in front of the volume). The GPU's own blending does
     * it in two passes where it can (sblend_two_pass), else the shader does
     * the equation on the target's pixel (fbfetch) with the blend off. */
    unsigned two = 0;                   /* in two passes: the second's shader (sblend) */
    const uint32_t bf[2] = { k.src, k.dst };
    const unsigned fade = k.blend_en ? fade_two_pass(c, s, rt, rt_id) : 0;
    if (fade) {
        k.ps.sblend = k.pk.sblend = (uint8_t)fade;
        two = fade + 1;
        k.op = 0x800B;
        k.src = 1;
        HLE_RUN_STATIC(unsigned, s_told, 0)
        if (!s_told++) {
            hle_log("xbased-hle-back", "a fade in a 16-bit target (%x / %x, constant %08x): in two passes", bf[0], bf[1],
                    s->rs[RS_BLENDCOLOR]);
        }
    } else if (k.blend_en && (k.op == 0xF005 || k.op == 0xF006) && signed_eq(s) &&
        sblend_two_pass(c, s, rt_id)) {
        /* first the output's part that raises the target: ADDSIGNED's
         * positive, REVSUBTRACTSIGNED's negative */
        k.ps.sblend = k.pk.sblend = (uint8_t)(k.op == 0xF006 ? 3 : 4);
        two = k.op == 0xF006 ? 4 : 3;
        HLE_RUN_STATIC(unsigned, s_logged, 0)
        if (s_logged++ < 2) {
            hle_log("xbased-hle-back", "signed blend equation %x: blended in two passes", k.op);
        }
        k.op = 0x8006;
        k.src = k.dst = 1;              /* (ONE: any factors, as the console) */
    } else if (k.blend_en && (k.op == 0xF005 || k.op == 0xF006)) {
        unsigned sb = signed_blend(s);
        if (sb && rt && (rt->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) {
            k.blend_en = 0;
            k.op = 0x8006;
            k.ps.sblend = k.pk.sblend = (uint8_t)sb;
        } else {
            HLE_RUN_STATIC(unsigned, s_logged, 0)
            if (s_logged++ < 4) {
                hle_log("xbased-hle-back", "signed blend equation %x with factors %x / %x: "
                        "drawn unsigned", k.op, k.src, k.dst);
            }
            k.op = k.op == 0xF005 ? 0x800B : 0x8006;
        }
    }
    uint32_t cw = s->rs[RS_COLORWRITEENABLE];
    bool bgra = rt && hle_surf_out_bgra(rt->fmt);       /* red and blue swap places */
    k.wmask = ((cw >> 16) & 1 ? (bgra ? VK_COLOR_COMPONENT_B_BIT : VK_COLOR_COMPONENT_R_BIT) : 0) |
              ((cw >> 8) & 1 ? VK_COLOR_COMPONENT_G_BIT : 0) |
              (cw & 1 ? (bgra ? VK_COLOR_COMPONENT_R_BIT : VK_COLOR_COMPONENT_B_BIT) : 0) |
              ((cw >> 24) & 1 && !c->rt_xa ? VK_COLOR_COMPONENT_A_BIT : 0) |
              (g_loop_rt && g_loop_rt == rt_id ? HLE_WMASK_LOOP : 0);
    k.cfmt = rt ? rt->fmt : 0;
    k.dfmt = ds ? ds->fmt : 0;
    if (!k.pk.sblend && !k.ps.sblend) {
        k.pk.dither = dither_mode(s, rt);
        if (k.pk.dither && !g_dr.dither_draws++) {
            hle_log("xbased-hle-back", "dither: on, into a target of format %d", (int)rt->fmt);
        }
    }
    k.topo_class = c->prim == 0 ? 0 : c->prim <= 2 ? 1 : 2;
    if (k.topo_class == 2 && g_hvk.caps.fill_lines) {
        /* the faces drawn: the front one's mode unless fronts are culled
         * (Spider-Man 2's stars: a strip drawn as points) */
        const uint32_t m = s->rs[s->rs[RS_CULLMODE] && s->rs[RS_CULLMODE] == s->rs[RS_FRONTFACE] ?
                                 RS_NV_BACKMODE : RS_NV_FRONTMODE];
        k.topo_class |= (m == 0x1B01 ? 1u : m == 0x1B00 ? 2u : 0u) << 8;
    }
    if ((k.topo_class == 1 || ((k.topo_class >> 8) & 3) == 1) && g_hvk.caps.wide_lines) {
        /* wide lines: the width's 1/8 pixels within the device's range, as
         * many of the target's pixels as the NV2A's are (a point's size is
         * scaled so too, pc.flags): a line stayed one pixel at any
         * resolution, thinner each step up. Metal Gear Solid 2's codec
         * glasses, a hatch of lines 2 pixels apart inverting the stencil
         * the face is drawn through, turned from the console's
         * checkerboard into a lattice of thin lines at 3x. */
        const uint32_t lsc = rt ? rt->scale : ds ? ds->scale : 1;
        float lw = (float)(s->rs[RS_NV_LINEWIDTH] & 0x1FF) / 8.0f * (float)MAX(lsc, 1u);
        const float *lr = g_hvk.props.limits.lineWidthRange;
        lw = lw < lr[0] ? lr[0] : lw > lr[1] ? lr[1] : lw;
        const uint32_t l8 = (uint32_t)(lw * 8.0f + 0.5f);
        if (l8 != 8) {
            k.topo_class |= l8 << 16;
        }
    }
#ifdef XBASED_DOZEN
    float lineh = 0.0f;                 /* line_quads: half the width, in the target's pixels */
    if (k.topo_class == 1 && g_hvk.caps.line_quads) {
        const float lsc = (float)MAX(rt ? rt->scale : ds ? ds->scale : 1, 1u);
        const float lw = fmaxf((float)(s->rs[RS_NV_LINEWIDTH] & 0x1FF) / 8.0f * lsc, 1.0f);
        if (lw > 1.0f) {
            k.topo_class |= LINE_QUADS;
            lineh = lw * 0.5f;
        }
    }
#endif
    if (k.topo_class == 0) {
        k.topo_class |= MIN(c->psize, 0x1FFu) << 16;     /* (vsh.c, uber.c: the oPts it starts with) */
    }
    /* XBASED_HLE_DBGFLAGS (debug): 1 stencil test off, 2 depth test off on
     * stencil-tested draws, 4 polygon offset off, 8 W-buffering off, 16 fog
     * off, 32 culling off */
    HLE_RUN_STATIC(int, dbgf, -1)
    if (dbgf < 0) {
        const char *e = nc_devenv("XBASED_HLE_DBGFLAGS");
        dbgf = e ? (int)strtol(e, NULL, 0) : 0;
    }
    if (dbgf & 16) {
        k.pk.fog = 0;
        k.ps.fog = 0;
    }
    /* W-buffering (ZENABLE = D3DZB_USEW, NV2A z_perspective): the pixel stage
     * stores the perspective-correct w (pre-transformed vertices' too: PGR2's
     * menu quads over a car's leftover depth) */
    bool wbuf = ds && s->rs[RS_ZENABLE] == 2 && !(dbgf & 8) && !hle_quirk(HLE_QUIRK_NO_WBUF);
    /* NV2A ZCLAMP_EN CLAMP: depth past the near and far planes is clamped to
     * them instead of clipping the primitive (MechAssault 2's sky, drawn past
     * the far plane, was black): the rasterizer's depth clamp. Under
     * W-buffering nothing is clipped, clamp or not (ff.h HLE_WBUF_STORE_GLSL) */
    const bool zclamp = ds && s->rs[RS_ZENABLE] != 0 && !wbuf && s->zclamp;
    /* a program's single depth (c->zconst): the depth range's, its z clips
     * nothing. A depth offset on it goes into that depth on an integer
     * buffer (zcv, below): the polygon's slope is nothing with every vertex
     * at one depth, its offset whole steps of the buffer. Madden NFL 2002's
     * player shadows are such draws, depth tested LESS and written so that
     * their overlapping triangles darken the field once, some players' with
     * an offset of one step; through the clip space their triangles came out
     * a step apart from pixel to pixel, overlaps passed, and darker
     * triangles flickered inside the shadows (#716). A float buffer's steps
     * are the depth's own: those keep the clip-space depth and the offset. */
    const bool zcint = c->zscale == 0x1p-24f || c->zscale == 0x1p-16f;
    const bool zconst = ds && s->rs[RS_ZENABLE] != 0 && !wbuf && c->zconst >= 0.0f &&
                        (!s->rs[RS_SOLIDOFFSETENABLE] || zcint);
    float zcv = c->zconst;
    k.vk.wbuf = wbuf;
    k.vk.zfree = !ds || s->rs[RS_ZENABLE] == 0 || zconst;
    k.vk.zclamp = zclamp;
    if (s->psh) {
        k.pk.wbuf = wbuf;
    } else {
        k.ps.wbuf = wbuf;
    }
    /* A 2D draw at a resolution scale: positions without perspective on the
     * frame (HleCmdDraw flat2d), with no depth test that decides anything or
     * in front of the whole scene (a menu, a HUD, a font: a world's sprites
     * and particles stand at a depth and test it; Dynasty Warriors 3, NBA
     * 2Night 2002 and Rolling draw their letters and logos over the scene
     * with the test on, and until 1.4.7 those kept the console's steps), and a
     * texture of the console's resolution to read, or a scaled target by its
     * nearest texel (a pass over scaled targets keeps their detail). Its pixel
     * stage reads where the console reads (shader/ff.h); every other draw's
     * pipeline has none of that code and costs what it did before it (Midnight
     * Club 3 at 8x, uncapped: the GPU's time a frame the same with and without
     * it). Only the stages its program draws by count: Midtown Madness 3
     * copies its whole frame with a car's three textures left bound, which
     * made it a 2D draw four times over */
    const bool flat = (rt ? rt->scale : ds->scale) > 1 && c->flat2d != 0;
    const uint8_t used = flat && s->psh ? hle_psh_tex_used(&k.pk) : 0;
    bool console_tex = false;
    for (unsigned st = 0; st < HLE_TSS_STAGES && !console_tex; st++) {
        console_tex = ((used >> st) & 1) && c->tex[st] && !((c->tex_unset >> st) & 1) &&
                      (tex_find(c->tex[st]) || ((pc.tex[st] & HLE_TEX_NEAREST) && (pc.flags & (16u << st))));
    }
    /* Or a flat pass that reads the target it draws (in its feedback loop
     * or from the copy before it): its quad moved onto the image's pixels
     * (HLE_TEXEL_EDGE_GLSL), each pixel read the target 0.44 of a console
     * pixel on, unsnapped it reads its own. Midtown Madness 3's night
     * lighting reads its frame's colour and alpha so, depth tested; in the
     * loop the read fell on pixels the pass had already drawn wherever the
     * GPU's tiles got there first, and a grid of dark steps lay over the
     * whole frame above 1x (#561) */
    const bool own_read = rt && ((g_loop_rt && g_loop_rt == rt_id) || (g_snap_cur >= 0 && g_snap_rt == rt_id));
    const bool two_d = flat && ((console_tex && (!ds || s->rs[RS_ZENABLE] == 0 || s->rs[RS_ZFUNC] == 0x207 ||
                                                 c->flat2d == 1)) || own_read);
    if (s->psh && two_d) {
        k.pk.two_d = 1;
        for (unsigned st = 0; st < HLE_TSS_STAGES; st++) {
            k.pk.tex_modes &= (used >> st) & 1 ? ~0u : ~(0x1Fu << (5 * st));
        }
        if (k.blend_en && (k.wmask & 7) && (fade || !k.pk.sblend)) {
            k.pk.two_d |= hle_psh_2d_mix(bf[0], bf[1], fade ? 0x8006 : k.op);
        }
    }
    /* A 24-bit integer depth buffer on a device without D24S8 (AMD's: its
     * image D32_SFLOAT_S8, surf.c): the pixel stage cuts the depth to the
     * buffer's steps, as the integer buffer's own conversion does. A float
     * image keeps the fraction of a step that sets two surfaces at the same
     * depth apart, and the one drawn second over the other failed
     * LESSEQUAL: Dead to Rights II's menu text over its backdrop, an RX 550
     * (#311). */
    if (!g_hvk.caps.d24s8 && s->psh && ds && !wbuf && s->rs[RS_ZENABLE] == 1 &&
        (ds->d.xfmt == HLE_XFMT_D24S8 || ds->d.xfmt == HLE_XFMT_LIN_D24S8)) {
        k.pk.vol |= HLE_PSH_ZCUT;
    }
    /* Polygon offset (decals over coplanar surfaces): NV2A adds the offset in
     * depth-buffer units and the slope factor times the polygon's depth slope,
     * which are Vulkan's constant (one depth step) and slope factors; under
     * W-buffering the pixel stage adds them to w. Filled polygons only. */
    bool stn_req = s->rs[RS_STENCILENABLE] && s->rs[RS_STENCILFUNC] != 0x207;
    bool zt = ds && s->rs[RS_ZENABLE] != 0 && !((dbgf & 2) && stn_req);
    float zslope, zofs;
    memcpy(&zslope, &s->rs[RS_ZSLOPESCALE], 4);
    memcpy(&zofs, &s->rs[RS_ZOFFSET], 4);
    bool tri = c->prim >= VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    bool bias = zt && tri && !(dbgf & 4) && s->rs[RS_SOLIDOFFSETENABLE] && isfinite(zslope) &&
                isfinite(zofs) && (zslope != 0.0f || zofs != 0.0f);
    /* A float depth buffer's unit is its value's own, not a step of the
     * format: 2 is 2 of F16's 0 .. 511.9375. The rasterizer's constant is a
     * float's last bit, nothing at all there. Star Wars: Obi-Wan draws his
     * shadow map so (F16, offset 2): without the two units his cloak and hair
     * shadowed the cloth right under them, in teeth a texel wide (#49; on a
     * console's capture the shadows start as far off as with exactly 2). Here
     * it moves the viewport's depths (below). F24's go up to 1e30, where such
     * an offset is nothing on the console either. */
    float zmove = 0.0f;
    if (!zcint && c->zscale > 1e-6f && bias && !wbuf) {
        zmove = fminf(fmaxf(zofs * c->zscale, -1.0f), 1.0f);
        zofs = 0.0f;
        bias = zslope != 0.0f;
    }
    /* (zconst: the offset into the single depth, the slope nothing; the D24
     * cut's pixel stage adds it itself, its depth's derivatives nothing) */
    if (zconst && bias && !(s->psh && (k.pk.vol & HLE_PSH_ZCUT))) {
        const double st = c->zscale == 0x1p-24f ? 1.0 / 16777215.0 : 1.0 / 65535.0;
        zcv = (float)fmin(fmax((double)c->zconst + (double)zofs * st, 0.0), 1.0);
        zslope = zofs = 0.0f;
        bias = false;
    }
    /* Passes that test without writing (LESSEQUAL, GREATEREQUAL, EQUAL) redraw
     * surfaces already in the depth buffer. The NV2A gives the same program
     * math the same depth on every pass, and so do NVIDIA's, AMD's and the
     * Xbox Series X's GPUs: such a pass lands on exactly the pixels where its
     * surface is the one in front, and nothing is added to its depth. A step
     * or more toward the eye puts it on what lies that near in front of the
     * surface as well: Prince of Persia: The Sands of Time draws its walls
     * again for the shade on them, and the far windows, a few steps in front
     * of the wall, were shaded twice, with one step now and then as the camera
     * moved (#483), with sixteen always; Sonic Heroes' platforms had their
     * shine on the stars painted over them too.
     * Where two passes come out a step or more apart, the second fails in
     * hatched rows (Fable's terrain layers over its depth prepass, on phones),
     * and it gets the fewest steps of a 24-bit or float buffer that absorb it,
     * with a small part of the slope: HleCaps.zsteps, which every GPU is asked
     * for as xbased starts (vk/zcheck.h), 0 for most. One of a 16-bit buffer,
     * whose step is 256 of those. Not for a shadow volume's faces, which are
     * no redraw: Shenmue II's start a little behind the walls that cast them,
     * and sixteen steps laid them on those walls, in stripes that moved with
     * the camera (#562).
     * Over a W-buffer, whose depths the pixel stage makes, it is the same
     * with a question of its own (HleCaps.w_repeats). Where they come apart,
     * two steps, a part of the distance (a float's last bits, sixteen steps
     * at the far end) and a part of the slope (two places of the rasterizer's
     * grid). No more than that: sixteen steps, as up to 1.4.8, are
     * millimetres right before the eye, and reached the inside of Morpheus'
     * lips in The Matrix: Path of Neo, which draws its faces' normals over
     * their depth with EQUAL: a pale band and spots about his mouth (#924).
     * EQUAL then fails on both sides of the first pass's depth, and such a
     * GPU has it as LESSEQUAL with those steps. That lets through whatever is
     * in front of the depth stored, which a title may count on being left
     * out: Shrek draws its world's normals again with EQUAL and no alpha test
     * over a pass that had one, and the whole cards of the leaves came
     * through, rectangles on the ground beside each plant (#919); where the
     * depth can be read, the shader leaves that out (hle_draw_zeq). From 1.4.0
     * to 1.4.8 every GPU had it so, for the soldiers' shadows of Halo 2 that
     * flickered on AMD (#319), whose cause was the near plane (ff.h
     * HLE_WBUF_STORE_GLSL). Never over a Z-buffer: Halo's fog over the distant
     * trees' cards (EQUAL with no alpha test, over a base pass that
     * alpha-tested them) covered each whole card in fog colour.
     * HLE_QUIRK_EQ_DEPTH_STEP (Turnip: two programs with the same position
     * math a step apart in different command buffers, Halo's lighting
     * passes flashing unlit): an EQUAL pass whose depth buffer back.c bound
     * to be read (hle_draw_zeq; the look-ahead's dry run takes what it would
     * bind) tests one step toward the eye, as the quirk had it, and its
     * shader discards what is more than a few steps in front.
     * A W-buffer of a float format holds the distance itself, its steps a
     * part of it: there it is one, as that part (zrel). Sixteen units brought
     * Group S Challenge's harbour 25 metres nearer (F16, 512 the far plane):
     * the water covered Monaco's road, its barriers and the crossing on it,
     * and the tyres' smoke came through the cars (#462). */
    const unsigned zeq = g_dry ? hle_draw_zeq(c, ds_id) : g_hle_zeq;
    bool eq_band = false;
    const bool wfloat = wbuf && !zcint, wapart = wbuf && !g_hvk.caps.w_repeats;
    const bool f16 = wfloat && (ds->d.xfmt == HLE_XFMT_F16 || ds->d.xfmt == HLE_XFMT_LIN_F16);
    float zrel = 0.0f;
    const bool redraw = s->rs[RS_ZFUNC] == 0x202 ? wapart || zeq :
                        (s->rs[RS_ZFUNC] == 0x203 || s->rs[RS_ZFUNC] == 0x206) &&
                            (wbuf ? wapart : g_hvk.caps.zsteps && !volume_faces(s));
    if (zt && tri && !(dbgf & 4) && !s->rs[RS_ZWRITEENABLE] && redraw) {
        const bool d16 = ds->d.xfmt == HLE_XFMT_D16 || ds->d.xfmt == HLE_XFMT_LIN_D16;
        const float away = s->rs[RS_ZFUNC] == 0x206 ? 1.0f : -1.0f;     /* toward the eye */
        const float steps = d16 ? 1.0f : wbuf ? 2.0f : zeq && s->rs[RS_ZFUNC] == 0x202 ? 1.0f :
                            (float)g_hvk.caps.zsteps;
        eq_band = s->rs[RS_ZFUNC] == 0x202;
        zslope = bias ? zslope : 0.0f;
        zofs = bias ? zofs : 0.0f;
        if (wfloat) {
            zrel = away * (f16 ? 0x1p-12f : 0x1p-16f);
            HLE_RUN_STATIC(bool, said, 0)
            if (!said) {
                said = true;
                hle_log("xbased-hle-back", "w-buffer: a float format's (%x), the redraws' steps a part of the distance",
                        ds->d.xfmt);
            }
        } else {
            zofs += away * steps;
            if (wbuf) {
                zrel = away * 0x1p-20f;
            }
            if (wbuf || !eq_band) {
                zslope += away * hle_redraw_slope() / (float)(rt ? rt->scale : ds->scale);
            }
        }
        bias = true;
        if (eq_band && zeq) {
            if (s->psh) {
                k.pk.fbfetch |= (uint8_t)zeq;
            } else {
                k.ps.fbfetch |= (uint8_t)zeq;
            }
        }
    }
    /* the slope is per guest pixel; the target has scale pixels to one */
    zslope *= (float)(rt ? rt->scale : ds->scale);
    /* (W-buffering, and the D24 cut on a float image: the pixel stage adds the
     * offsets itself, in the buffer's steps and before the cut, as the
     * console does; the rasterizer's bias there is a fraction of a step) */
    const bool rbias = bias;            /* (theirs by the vertices' depths: the rasterizer's again) */
    if (wbuf || (s->psh && (k.pk.vol & HLE_PSH_ZCUT))) {
        memcpy(&pc.psc[18], bias ? &zofs : &(float){ 0.0f }, 4);
        memcpy(&pc.psc[19], bias ? &zslope : &(float){ 0.0f }, 4);
        bias = false;
    }
    if (bias && (k.dfmt == VK_FORMAT_D24_UNORM_S8_UINT || k.dfmt == VK_FORMAT_D16_UNORM)) {
        /* the driver's unit of it, one step on the NV2A: with NVIDIA's two,
         * every title's decals stood twice as far off as it asked */
        zofs /= k.dfmt == VK_FORMAT_D16_UNORM ? g_hvk.caps.bias_unit16 : g_hvk.caps.bias_unit;
    }
    if (!g_hvk.caps.vids) {
        vi_key(&k.vi, c, ad, na);
    }
    /* raster, depth and stencil state: recorded (extended dynamic state),
     * else the pipeline's (k.ds) */
    uint32_t cull = s->rs[RS_CULLMODE], ff = s->rs[RS_FRONTFACE];
    if (dbgf & 32) {
        cull = 0;                       /* debug: culling off */
    }
#ifdef XBASED_DOZEN
    if ((c->prim == VK_PRIMITIVE_TOPOLOGY_POINT_LIST && g_hvk.caps.point_quads) || (k.topo_class & LINE_QUADS)) {
        cull = 0;                       /* points as squares, lines as rectangles: none culled, as they are */
    }
#endif
    const uint32_t cullv = cull == 0 ? VK_CULL_MODE_NONE :
                           cull == ff ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT;
    const uint32_t ffv = ff == 0x901 ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    const uint32_t zwv = zt && s->rs[RS_ZWRITEENABLE];
    uint32_t zopv = eq_band ? VK_COMPARE_OP_LESS_OR_EQUAL : cmp_op(s->rs[RS_ZFUNC]);
    if (g_probe.zop && g_probe.nvsh) {  /* debug: the probed programs' depth test */
        for (unsigned i = 0; i < g_probe.nvsh; i++) {
            if (c->vsh == g_probe.vsh[i]) {
                zopv = g_probe.zop - 1;
            }
        }
    }
    const bool stn = ds && s->rs[RS_STENCILENABLE] && (ds->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) &&
                     !(dbgf & 1);
    const uint32_t sraw[4] = { s->rs[RS_STENCILFAIL], s->rs[RS_STENCILPASS],
                               s->rs[RS_STENCILZFAIL], s->rs[RS_STENCILFUNC] };
    if (!g_hvk.caps.eds1) {
        DsKey *d = &k.ds;
        d->topo = (uint8_t)c->prim;
        d->cull = (uint8_t)cullv;
        d->ff = (uint8_t)ffv;
        d->zt = zt;
        d->zw = (uint8_t)zwv;
        d->zop = (uint8_t)zopv;
        d->stn = stn;
        for (unsigned i = 0; i < 3; i++) {
            d->sop[i] = (uint8_t)stencil_op(sraw[i]);
        }
        d->sop[3] = (uint8_t)cmp_op(sraw[3]);
        if (!g_hvk.caps.vids) {         /* the strides recorded below */
            const uint32_t nb = MIN(c->nbind, (uint32_t)HLE_DRAW_MAX_BIND);
            for (uint32_t i = 0; i < nb; i++) {
                d->stride[i] = (uint16_t)MIN(c->bind_stride[i], 0xFFFFu);
            }
        }
    }
    if (!g_hvk.caps.eds2) {
        k.ds.bias = bias;
    }
#ifdef XBASED_DOZEN
    {
        /* (each only where it counts: a compare that always passes or never
         * does reads no mask, ops that all keep write nothing) */
        const bool reads = stn && sraw[3] != 0x200 && sraw[3] != 0x207;
        const bool writes = stn && (stencil_op(sraw[0]) | stencil_op(sraw[1]) | stencil_op(sraw[2]));
        k.ds.smask = reads ? (uint8_t)s->rs[RS_STENCILMASK] : 0xFF;
        k.ds.swmask = writes ? (uint8_t)s->rs[RS_STENCILWRITEMASK] : 0xFF;
        k.ds.zofs = bias ? zofs : 0.0f;
        k.ds.zslope = bias ? zslope : 0.0f;
    }
#endif
    PipeKey k2;                         /* the second pass (two) */
    if (two) {
        k2 = k;
        k2.ps.sblend = k2.pk.sblend = (uint8_t)two;
        k2.op = 0x800B;
        if (fade) {
            k2.op = 0x8006;
            k2.src = bf[0];
            k2.dst = 1;
            k2.pk.dither = dither_mode(s, rt);
            if (k2.pk.dither) {
                k2.ps.sblend = k2.pk.sblend = 0;    /* (the dither's own steps) */
            }
        }
    }
    if (g_dry) {
        dry_note(&k);                   /* (the look-ahead: the key alone) */
        if (two) {
            dry_note(&k2);
        }
        return;
    }
    bool pending;
    g_ub_draw_ok = g_ub.on && s->psh && !lop && uber_vi_ok(c, ad, na);
#if XBASED_DIAG
    if (g_ub.on && s->psh && !g_ub_draw_ok && cold_text()) {
        uber_vi_why(c, ad, na, lop);
    }
#endif
    uber_mesh_of(c, zt, zwv && s->rs[RS_ZFUNC] != 0x202);
    VkPipeline p = pipeline(&k, rt ? rt : ds, &pending);
    int us = g_ub_slot, us2 = -1;       /* (the interpreters': their config's slot) */
    VkPipeline p2 = VK_NULL_HANDLE;
    if (p && two) {
        p2 = pipeline(&k2, rt ? rt : ds, &pending);
        us2 = g_ub_slot;
        if (p2 && (us >= 0) != (us2 >= 0)) {
            /* one pass its own, the other theirs: both theirs (their vertices are
             * read another way) */
            const VkPipeline q = uber_force(us >= 0 ? &k2 : &k);
            g_pipe_last_ok = false;
            pending |= !q;
            if (us >= 0) {
                p2 = q;
                us2 = g_ub_slot;
            } else {
                p = q;
                us = g_ub_slot;
            }
        }
        if (!p2) {
            p = VK_NULL_HANDLE;         /* (both passes or none) */
        }
    }
    if (p && us >= 0 && g_ub_snap) {
        pc.psc[18] = HLE_UBER_ZSNAP;
        pc.psc[19] = 0;
        bias = rbias && !zconst;
        if (zconst) {
            zcv = (float)(fmin(fmax(floor((double)zcv * 16777215.0 + (rbias ? (double)zofs : 0.0)), 0.0), 16777215.0) /
                          16777215.0);
        }
    }
#ifdef XBASED_DEVCTL
    if (g_dc.on) {
        dc_rec(c, rt_id, ds_id, p ? (us >= 0 ? DC_INTERP : DC_OWN) : pending ? DC_PENDING : DC_FAILED,
               0, &k);
        /* detail -1000000 - N: the frame's draw N of those testing stencil */
        const bool by_stn = g_dc.detail <= -2000000
                                ? stn && sraw[3] == (uint32_t)(-2000000 - g_dc.detail)
                                : g_dc.detail <= -1000000 && stn &&
                                      g_dc.stn_seen++ == (unsigned)(-1000000 - g_dc.detail);
        /* detail -1000 - T: the first draw sampling texture or surface T */
        const bool by_tex = g_dc.detail <= -1000 && g_dc.detail > -1000000 &&
                            (c->tex[0] == (uint32_t)(-1000 - g_dc.detail) ||
                             c->tex[1] == (uint32_t)(-1000 - g_dc.detail) ||
                             c->tex[2] == (uint32_t)(-1000 - g_dc.detail) ||
                             c->tex[3] == (uint32_t)(-1000 - g_dc.detail));
        if (g_dc.detail >= 0 ? (int)g_dc.idx - 1 == g_dc.detail
                             : g_dc.detail <= -2 && !g_dc.detail_hit &&
                                   (g_dc.detail <= -1000000 ? by_stn
                                    : g_dc.detail <= -1000 ? by_tex : (int)c->prim == -2 - g_dc.detail)) {
            g_dc.detail_hit = true;
            dc_detail(c, &k, vpc);
        }
        dc_geometry(c);
    } else if (p && us >= 0) {
        g_dc.cur_interp++;
    }
#endif
    if (!p) {
        drop(pending ? DROP_PENDING : DROP_PIPE, c, rt_id, ds_id);
        return;
    }
    if (g_norec & 1) {
        hle_draw_state_lost();
    }
    const bool pipe_new = REC_CHANGED(pipe, p);
    if (pipe_new) {
        T.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        g_dr.emits[EM_PIPE]++;
        if (hle_quirk(HLE_QUIRK_STATE_AFTER_PIPELINE)) {
            hle_draw_state_lost();      /* the driver keeps only the pipeline (quirks.h) */
            g_rec.pipe = p;
        } else if (hle_quirk(HLE_QUIRK_VI_AFTER_PIPELINE)) {
            g_rec.nbd = UINT32_MAX;     /* the vertex input is recorded again (quirks.h) */
        }
        g_rec.bc_lost |= !k.cfmt && hle_quirk(HLE_QUIRK_BLEND_CONST_RESET);
    }
    if (!g_rec.valid) {                 /* the bindless set never changes */
        if (g_hvk.caps.bindless) {
            T.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_dr.layout, 0, 1,
                                      &g_dr.set, 0, NULL);
        }
        if (g_hvk.caps.eds2) {
            T.vkCmdSetPrimitiveRestartEnable(cb, VK_FALSE);  /* on only inside strip batches */
        }
    }
    if (us >= 0 && g_ub.dyn) {
        /* (a pipeline with that state of its own bound in between leaves these undefined) */
        const UbDyn d = { k.blend_en, k.src, k.dst, k.op, k.wmask & 0xF, k.vk.zclamp,
                          (k.topo_class >> 8) & 3, (k.topo_class & 0xFF) ? k.topo_class >> 16 : 0 };
        if (pipe_new || memcmp(&g_rec.udyn, &d, sizeof(d))) {
            g_rec.udyn = d;
            ub_dyn_state(cb, &d);
            g_dr.emits[EM_DYN]++;
        }
    }
    if (us >= 0) {
        /* the interpreters' config (their set, after the draws': theirs bound as they are) */
        const uint32_t off = (uint32_t)us * g_ub.stride;
        if (REC_CHANGED(uoff, off) || pipe_new) {
            T.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ub.layout, g_ub.set, 1, &g_ub.ds,
                                      1, &off);
            g_dr.emits[EM_SET1]++;
        }
        g_dr.ub_draws++;
        if (g_hvk.caps.coarse) {
            /* above 1x, two by two pixels shaded as one: the console's own
             * resolution still, for the little while theirs stand in. At 3x three
             * quarters of what they cost a Radeon 890M were pixels. The edges stay
             * every pixel's. Not a 2D draw's (text), nor where the shader gives
             * the depth (each pixel's then) */
            uint32_t n = (rt ? rt->scale : ds->scale) > 1 && !(hle_uber_fs_form(&k.pk) & HLE_UBER_2D) &&
                         (g_ub_snap || !hle_uber_fs_depth(&k.pk)) ? 2 : 1;
            if (REC_CHANGED(coarse, n) || pipe_new) {
                const VkFragmentShadingRateCombinerOpKHR keep[2] = { VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
                                                                     VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR };
                T.vkCmdSetFragmentShadingRateKHR(cb, &(VkExtent2D){ n, n }, keep);
            }
        }
    }
    if (REC_CHANGED(set1_off, c->consts_off)) {
        T.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_dr.layout, 1, 1,
                                  &g_dr.cset, 1, &c->consts_off);
        g_dr.emits[EM_SET1]++;
    }
    /* The shaders leave positions in D3D screen pixels (c[58]/c[59]) and map
     * them to the whole target, scaled by the NV2A's antialiasing factor when
     * it antialiases (D3D's are then logical pixels); y flipped (D3D/NV2A NDC
     * y up), the D3D viewport as scissor. */
    uint32_t tw = rt ? rt->d.w : ds->d.w, th = rt ? rt->d.h : ds->d.h;
    uint32_t sw = rt ? rt->w : ds->w, sh = rt ? rt->h : ds->h;
    uint32_t rs = rt ? rt->scale : ds->scale;
    bool full = !vpc->w || !vpc->h;
    VkRect2D sc = full ? (VkRect2D){ { 0, 0 }, { sw, sh } } :
                         (VkRect2D){ { (int32_t)(vpc->x * rs), (int32_t)(vpc->y * rs) },
                                     { vpc->w * rs, vpc->h * rs } };
    if (vpc->clip) {
        /* SetScissors' rectangle replaces the viewport as the clip */
        int32_t x1 = MAX(vpc->cx1, 0), y1 = MAX(vpc->cy1, 0);
        int32_t x2 = MIN(vpc->cx2, (int32_t)tw), y2 = MIN(vpc->cy2, (int32_t)th);
        sc = (VkRect2D){ { x1 * (int32_t)rs, y1 * (int32_t)rs },
                         { x2 > x1 ? (uint32_t)(x2 - x1) * rs : 0,
                           y2 > y1 ? (uint32_t)(y2 - y1) * rs : 0 } };
    }
    /* an exclusive window clip: the draw recorded once for each part of the
     * scissor outside its rectangles (none left: an empty scissor) */
    VkRect2D xs[HLE_XCLIP_MAX];
    unsigned nx = 0;
    if (vpc->xclip && !g_hle_gpucut) {
        const int32_t r = (int32_t)rs;
        for (unsigned i = 0; i < vpc->xn && i < HLE_XCLIP_MAX; i++) {
            const int32_t x1 = MAX(vpc->xr[i][0] * r, sc.offset.x), y1 = MAX(vpc->xr[i][1] * r, sc.offset.y);
            const int32_t x2 = MIN(vpc->xr[i][2] * r, sc.offset.x + (int32_t)sc.extent.width);
            const int32_t y2 = MIN(vpc->xr[i][3] * r, sc.offset.y + (int32_t)sc.extent.height);
            if (x2 > x1 && y2 > y1) {
                xs[nx++] = (VkRect2D){ { x1, y1 }, { (uint32_t)(x2 - x1), (uint32_t)(y2 - y1) } };
            }
        }
        sc = nx ? xs[0] : (VkRect2D){ { 0, 0 }, { 0, 0 } };
    }
    if (g_hle_gpucut == 1 || g_hle_gpucut == 4) {
        sc = (VkRect2D){ { 0, 0 }, { 1, 1 } };  /* debug: next to no fragments */
    }
    VkViewport v = { 0, (float)sh, (float)sw, -(float)sh, 0.0f, 1.0f };
    if (zconst) {
        v.minDepth = v.maxDepth = zcv;
    }
    /* a depth clip range of the draw's own (HLE_ZRANGE_GLSL): its ends are
     * the clip volume's, and the viewport puts the depths back */
    const bool zfit = !k.vk.wbuf && !k.vk.zfree && c->zmax > c->zmin;
    float zlo = zfit ? c->zmin : 0.0f, zhi = zfit ? c->zmax : 1.0f;
    if (zmove != 0.0f && zfit) {        /* a float buffer's offset: what stays within the depths */
        zlo = fmaxf(zlo, -zmove);
        zhi = fminf(zhi, 1.0f - zmove);
    }
    const bool zr = zfit && zhi > zlo && (zlo > 0.0f || zhi < 1.0f);
    pc.mvp[8] = zr ? zlo : 0.0f;
    pc.mvp[9] = zr ? 1.0f / (zhi - zlo) : 0.0f;
    if (zr) {
        v.minDepth = fminf(fmaxf(zlo + zmove, 0.0f), 1.0f);
        v.maxDepth = fminf(fmaxf(zhi + zmove, 0.0f), 1.0f);
    }
    /* under W-buffering the range's start alone, as the distance it is, less
     * what the pixel stage's own distances round by (a quad standing right
     * there stays), and the buffer's steps (ff.h HLE_WBUF_*_GLSL) */
    if (k.vk.wbuf) {
        if (!s->zclamp && c->zmin > 0.0f && c->zmax > c->zmin) {
            pc.mvp[8] = c->zmin / c->zscale * (1.0f - 0x1p-20f);
        }
        pc.mvp[9] = wfloat ? (f16 ? HLE_WCUT_F16 : HLE_WCUT_F24) :
                    ds->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT ? HLE_WCUT_INT : HLE_WCUT_NONE;
    }
    /* the depths upside down through the clip volume (shader/ff.h
     * HLE_ZCLIP_INV_GLSL): an integer buffer's, under a perspective (at one w
     * the plain way is exact, or as good) */
    pc.mvp[7] = g_hvk.caps.zinv && zcint && !k.vk.wbuf && !k.vk.zfree && !c->one_w;
    if (pc.mvp[7] != 0.0f) {
        const float n = v.minDepth;
        v.minDepth = v.maxDepth;
        v.maxDepth = n;
    }
#ifdef XBASED_DOZEN
    if (k.topo_class & LINE_QUADS) {
        pc.mvp[6] = lineh;
    }
#endif
    if (us >= 0 && g_ub.pull) {
        uber_places(c, &pc);
    }
    if (!g_rec.valid || memcmp(&g_rec.vp, &v, sizeof(v))) {
        g_rec.vp = v;
        T.vkCmdSetViewport(cb, 0, 1, &v);
        g_dr.emits[EM_VP]++;
    }
    if (!g_rec.valid || memcmp(&g_rec.sc, &sc, sizeof(sc))) {
        g_rec.sc = sc;
        T.vkCmdSetScissor(cb, 0, 1, &sc);
        g_dr.emits[EM_SC]++;
    }
    float msx = MAX(s->xs, 1u), msy = MAX(s->ys, 1u);
    float aax = s->aa ? msx : 1.0f, aay = s->aa ? msy : 1.0f;
    pc.vp[0] = 2.0f * aax / (float)tw;
    pc.vp[1] = -2.0f * aay / (float)th;
    pc.zscale = c->zscale * (1.0f + zrel);
    pc.alpha_ref = (s->rs[RS_ALPHAREF] & 0xFF) / 255.0f;
    /* the target's scale (point sizes, texel edges) and the scaled linear
     * surfaces' (stage_slot); antialiased: texel edges as they are, points
     * as wide as the console's pixels (ff.h); 2D points and lines where they
     * are too (only a primitive's edges move to the console's pixels') */
    const bool keep_place = aax > 1.0f || aay > 1.0f ||
                            (two_d && c->prim <= VK_PRIMITIVE_TOPOLOGY_LINE_STRIP);
    pc.flags |= MIN(rs, 255u) << 16 | MIN(g_hle_rscale, 255u) << 24 |
                (keep_place ? HLE_TEXEL_EDGE_FLAG : 0u) | (two_d ? HLE_FLAT2D_FLAG : 0u) |
                (aax > 1.0f ? HLE_AA_X2_FLAG : 0u) | (aay > 1.0f ? HLE_AA_Y2_FLAG : 0u);
    if (two_d && hle_present_smooth2d()) {
        for (unsigned st = 0; st < HLE_FF_STAGES; st++) {
            pc.tex[st] |= HLE_TEX_SMOOTH2D;
        }
    }
    if (!g_hvk.caps.bindless) {
        fixed_bind(cb, &pc);            /* the textures a set of the draw's own */
    }
    if (!g_rec.valid || memcmp(&g_rec.pc, &pc, sizeof(pc))) {
        g_rec.pc = pc;
        if (g_hle_push_ssbo) {
            push_block(cb, &pc);
        } else {
            T.vkCmdPushConstants(cb, g_dr.layout,
                                 VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                                 sizeof(pc), &pc);
        }
        g_dr.emits[EM_PC]++;
    }
    /* raster / depth / stencil (computed above; tracked without extended
     * dynamic state too: what the draw writes, below) */
    const bool eds1 = g_hvk.caps.eds1, eds2 = g_hvk.caps.eds2;
    if (REC_CHANGED(cull, cullv) && eds1) {
        T.vkCmdSetCullMode(cb, g_rec.cull);
        g_dr.emits[EM_DYN]++;
    }
    if (REC_CHANGED(ff, ffv) && eds1) {
        T.vkCmdSetFrontFace(cb, (VkFrontFace)g_rec.ff);
        g_dr.emits[EM_DYN]++;
    }
    if (REC_CHANGED(topo, c->prim) && eds1) {
        T.vkCmdSetPrimitiveTopology(cb, (VkPrimitiveTopology)c->prim);
        g_dr.emits[EM_DYN]++;
    }
    if (REC_CHANGED(zt, zt) && eds1) {
        T.vkCmdSetDepthTestEnable(cb, zt);
        g_dr.emits[EM_DYN]++;
    }
    if (REC_CHANGED(zw, zwv) && eds1) {
        T.vkCmdSetDepthWriteEnable(cb, g_rec.zw);
        g_dr.emits[EM_DYN]++;
    }
    if (REC_CHANGED(zop, zopv) && eds1) {
        T.vkCmdSetDepthCompareOp(cb, (VkCompareOp)g_rec.zop);
        g_dr.emits[EM_DYN]++;
    }
    if (REC_CHANGED(bias_en, bias) && eds2) {
        T.vkCmdSetDepthBiasEnable(cb, bias);
        g_dr.emits[EM_DYN]++;
    }
#ifndef XBASED_DOZEN                    /* (Dozen: the pipeline's, DsKey) */
    {
        float bv[2] = { bias ? zofs : 0.0f, bias ? zslope : 0.0f };
        if (!g_rec.valid || memcmp(g_rec.bias, bv, sizeof(bv))) {
            memcpy(g_rec.bias, bv, sizeof(bv));
            T.vkCmdSetDepthBias(cb, bv[0], 0.0f, bv[1]);
            g_dr.emits[EM_DYN]++;
        }
    }
#endif
    if (REC_CHANGED(stn, stn) && eds1) {
        T.vkCmdSetStencilTestEnable(cb, stn);
        g_dr.emits[EM_DYN]++;
    }
    if (!g_rec.valid || memcmp(g_rec.sraw, sraw, sizeof(sraw))) {
        memcpy(g_rec.sraw, sraw, sizeof(sraw));
        uint32_t so[4] = { stencil_op(sraw[0]), stencil_op(sraw[1]), stencil_op(sraw[2]),
                           cmp_op(sraw[3]) };
        if (!g_rec.valid || memcmp(g_rec.sop, so, sizeof(so))) {
            memcpy(g_rec.sop, so, sizeof(so));
            if (eds1) {
                T.vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, (VkStencilOp)so[0],
                                    (VkStencilOp)so[1], (VkStencilOp)so[2], (VkCompareOp)so[3]);
                g_dr.emits[EM_DYN]++;
            }
        }
    }
#ifndef XBASED_DOZEN                    /* (DsKey) */
    if (REC_CHANGED(smask, s->rs[RS_STENCILMASK] & 0xFF)) {
        T.vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, g_rec.smask);
        g_dr.emits[EM_DYN]++;
    }
    if (REC_CHANGED(swmask, s->rs[RS_STENCILWRITEMASK] & 0xFF)) {
        T.vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, g_rec.swmask);
        g_dr.emits[EM_DYN]++;
    }
#else
    g_rec.swmask = s->rs[RS_STENCILWRITEMASK] & 0xFF;   /* (hle_surf_written below) */
#endif
    if (REC_CHANGED(sref, s->rs[RS_STENCILREF] & 0xFF)) {
        T.vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, g_rec.sref);
        g_dr.emits[EM_DYN]++;
    }
    if (ds && (g_rec.zw || (stn && g_rec.swmask && (g_rec.sop[0] | g_rec.sop[1] | g_rec.sop[2])))) {
        hle_surf_written(ds);           /* HLE_OP_ZREAD / ZWRITE: which wrote the memory last */
    }
    uint32_t bc = s->rs[RS_BLENDCOLOR];
    if (rt && hle_surf_out_bgra(rt->fmt)) {             /* red and blue swap places */
        bc = (bc & 0xFF00FF00u) | ((bc >> 16) & 0xFF) | ((bc & 0xFF) << 16);
    }
    float bcf[4] = { ((bc >> 16) & 0xFF) / 255.0f, ((bc >> 8) & 0xFF) / 255.0f,
                     (bc & 0xFF) / 255.0f, (bc >> 24) / 255.0f };
    /* Constant alpha factors without the constant colour ones: the colour
     * takes the alpha too. Dozen, where D3D12 has no alpha factor (the Xbox),
     * blends CONSTANT_ALPHA by the whole constant: Project Zero's movies, one
     * quad blended by CONSTANT_ALPHA / ONE_MINUS_CONSTANT_ALPHA with
     * 0xFF000000, came out black. Elsewhere only the alpha is read. */
    if (k.blend_en && (bf[0] == 0x8003 || bf[0] == 0x8004 || bf[1] == 0x8003 || bf[1] == 0x8004) &&
        bf[0] != 0x8001 && bf[0] != 0x8002 && bf[1] != 0x8001 && bf[1] != 0x8002) {
        bcf[0] = bcf[1] = bcf[2] = bcf[3];
    }
    /* HLE_QUIRK_BLEND_CONST_RESET: the first colour draw after a pipeline
     * without colour sets other constants first, so its own are recorded */
    bool bc_reset = g_rec.bc_lost && k.cfmt;
    if (!g_rec.valid || memcmp(g_rec.bc, bcf, sizeof(bcf)) || bc_reset) {
        memcpy(g_rec.bc, bcf, sizeof(bcf));
        if (bc_reset) {
            const float other[4] = { bcf[0], bcf[1], bcf[2], bcf[3] == 0.0f ? 1.0f : 0.0f };
            T.vkCmdSetBlendConstants(cb, other);
            g_rec.bc_lost = false;
        }
        T.vkCmdSetBlendConstants(cb, bcf);
        g_dr.emits[EM_DYN]++;
    }
    /* vertex input: the vertex offset goes into firstVertex (vertexOffset),
     * so draws walking one buffer keep their binding */
    VkVertexInputBindingDescription2EXT bd[HLE_DRAW_MAX_BIND];
    VkBuffer bufs[HLE_DRAW_MAX_BIND];
    VkDeviceSize offs[HLE_DRAW_MAX_BIND];
    uint32_t strides[HLE_DRAW_MAX_BIND];
    /* (no array, every attribute its current value: one binding nothing reads) */
    uint32_t nb = MIN(MAX(c->nbind, 1u), (uint32_t)HLE_DRAW_MAX_BIND);
    for (uint32_t i = 0; i < nb; i++) {
        strides[i] = c->bind_stride[i];
        bufs[i] = g_harena.buf;
        offs[i] = c->bind_off[i];
    }
    for (uint32_t i = 0; i < nb; i++) {
        bd[i] = (VkVertexInputBindingDescription2EXT){
            .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
            .binding = i, .stride = strides[i],
            .inputRate = VK_VERTEX_INPUT_RATE_VERTEX, .divisor = 1 };
    }
    uint32_t vfirst = g_norec & 2 ? 0 : first_vertex(nb, strides, offs);
    if (us >= 0 && !g_ub.pull) {
        uber_vi(&nb, bd, bufs, offs, strides, &na, ad);
    }
    if (!g_hvk.caps.vids) {
        /* the layout is the pipeline's (k.vi): only the buffers and strides */
        bool vi = rec_vertex_input(nb, bd, na, ad);
        if (rec_vertex_buffers(nb, bufs, offs) || vi) {
            VkDeviceSize st[HLE_DRAW_MAX_BIND];
            for (uint32_t i = 0; i < nb; i++) {
                st[i] = strides[i];
            }
            if (eds1) {
                T.vkCmdBindVertexBuffers2(cb, 0, nb, bufs, offs, NULL, st);
            } else {                    /* the strides are the pipeline's too (k.ds) */
                T.vkCmdBindVertexBuffers(cb, 0, nb, bufs, offs);
            }
            g_dr.emits[EM_VB]++;
        }
    } else {
        if (rec_vertex_input(nb, bd, na, ad)) {
            T.vkCmdSetVertexInputEXT(cb, nb, bd, na, ad);
            g_dr.emits[EM_VI]++;
        }
        if (rec_vertex_buffers(nb, bufs, offs)) {
            T.vkCmdBindVertexBuffers(cb, 0, nb, bufs, offs);
            g_dr.emits[EM_VB]++;
        }
    }
    /* Merge potential (counted, not done yet): a non-indexed list draw that
     * recorded no state and nothing else since the previous one, and whose
     * vertices continue the previous one's with the same topology. */
    {
        extern uint64_t hle_back_breaks;
        typedef struct { bool valid; uint64_t emits, breaks; uint32_t prim, end; } MergeP;
        HLE_RUN_STATIC(MergeP, mp, {0})
        uint64_t em = 0;
        for (unsigned i = 0; i < EM_N; i++) {
            em += g_dr.emits[i];
        }
        bool list = c->prim == VK_PRIMITIVE_TOPOLOGY_POINT_LIST ||
                    c->prim == VK_PRIMITIVE_TOPOLOGY_LINE_LIST ||
                    c->prim == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        bool flat = c->ib_off == UINT32_MAX && list;
        if (!list) {
            g_dr.nomerge[0]++;
        } else if (c->ib_off != UINT32_MAX) {
            g_dr.nomerge[1]++;
        } else if (!mp.valid || em != mp.emits || mp.prim != c->prim) {
            g_dr.nomerge[2]++;
        } else if (hle_back_breaks != mp.breaks) {
            g_dr.nomerge[3]++;
        } else if (mp.end != vfirst) {
            g_dr.nomerge[4]++;
        } else {
            g_dr.mergeable++;
        }
        /* indexed: no state since the previous indexed draw (same topology),
         * and of those, the ones whose indices also follow its own at the
         * same vertex base (one draw as they are) */
        typedef struct { bool valid; uint64_t emits, breaks; uint32_t prim, iend, vbase; } MergeI;
        HLE_RUN_STATIC(MergeI, mi, {0})
        if (c->ib_off != UINT32_MAX) {
            if (mi.valid && em == mi.emits && hle_back_breaks == mi.breaks && mi.prim == c->prim) {
                g_dr.idx_same++;
                g_dr.idx_contig += mi.iend == c->ib_off / 2 && mi.vbase == vfirst;
            }
            mi.iend = c->ib_off / 2 + c->count;
            mi.vbase = vfirst;
        }
        mi.valid = c->ib_off != UINT32_MAX && list;
        mi.emits = em;
        mi.breaks = hle_back_breaks;
        mi.prim = c->prim;
        mp.valid = flat;
        mp.emits = em;
        mp.breaks = hle_back_breaks;
        mp.prim = c->prim;
        mp.end = vfirst + c->count;
    }
    if (c->ib_off != UINT32_MAX) {
        /* A strip run still held binds its index buffer as it is recorded,
         * which this draw's own recording would set off after the check
         * below: the draw then read the run's indices. Nightcaster's terrain
         * lost tiles so, its strips read in place sharing one binding (no
         * state recorded between them and the indexed draw after). */
        hle_batch_flush(cb);
        /* 16-bit indices from the arena, bound once: the offset is firstIndex */
        if (REC_CHANGED(ibuf, g_harena.buf)) {
            T.vkCmdBindIndexBuffer(cb, g_harena.buf, 0, VK_INDEX_TYPE_UINT16);
        }
        int q = g_probe.nvsh ? probe_begin(cb, c, vfirst, (uint64_t)(uintptr_t)g_rec.pipe)
                                : -1;
        const bool restart = c->restart && g_hvk.caps.eds2;
        if (restart) {
            T.vkCmdSetPrimitiveRestartEnable(cb, VK_TRUE);
        }
        if (g_hle_gpucut != 2) {
            T.vkCmdDrawIndexed(cb, g_hle_gpucut == 4 ? MIN(c->count, 3u) : c->count, 1,
                               c->ib_off / 2, (int32_t)vfirst, 0);
        }
        if (restart) {
            T.vkCmdSetPrimitiveRestartEnable(cb, VK_FALSE);  /* on only for these and the strip batches */
        }
        if (q >= 0) {
            T.vkCmdEndQuery(cb, g_probe.pool, (uint32_t)q);
        }
    } else {
        int q = g_probe.nvsh ? probe_begin(cb, c, vfirst, (uint64_t)(uintptr_t)g_rec.pipe)
                                : -1;
        if (g_hle_gpucut == 2) {
            /* debug: the state alone */
        } else if (g_hle_gpucut == 4) {
            T.vkCmdDraw(cb, MIN(c->count, 3u), 1, vfirst, 0);  /* debug: a draw's own cost */
        } else if (q < 0 && nx <= 1 && (c->prim == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP ||
                      c->prim == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN ||
                      c->prim == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP) &&
            hle_batch_draw(cb, (VkPrimitiveTopology)c->prim, vfirst, c->count)) {
            /* held: recorded with the strips that follow it (a probed draw never is) */
        } else {
            T.vkCmdDraw(cb, c->count, 1, vfirst, 0);
        }
        if (q >= 0) {
            T.vkCmdEndQuery(cb, g_probe.pool, (uint32_t)q);
        }
    }
    /* the exclusive window clip's other parts (each pixel in one of them) */
    for (unsigned i = 1; i < nx; i++) {
        T.vkCmdSetScissor(cb, 0, 1, &xs[i]);
        g_rec.sc = xs[i];
        g_dr.emits[EM_SC]++;
        draw_again(cb, c, vfirst);
    }
    if (p2 && !g_hle_gpucut) {
        /* the second pass (sblend_two_pass: the output's part that lowers
         * the target; fade_two_pass: the output): the same triangles */
        T.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p2);
        g_rec.pipe = p2;
        g_dr.emits[EM_PIPE]++;
        if (us2 >= 0) {
            const uint32_t off = (uint32_t)us2 * g_ub.stride;
            g_rec.uoff = off;
            T.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_ub.layout, g_ub.set, 1, &g_ub.ds,
                                      1, &off);
            if (g_ub.dyn) {
                g_rec.udyn.op = k2.op;
                g_rec.udyn.src = k2.src;
                g_rec.udyn.dst = k2.dst;
                ub_dyn_state(cb, &g_rec.udyn);
            }
        }
        draw_again(cb, c, vfirst);
        for (unsigned i = nx - (nx > 0); i-- > 0;) {
            T.vkCmdSetScissor(cb, 0, 1, &xs[i]);
            g_rec.sc = xs[i];
            g_dr.emits[EM_SC]++;
            draw_again(cb, c, vfirst);
        }
    }
    g_rec.valid = true;
    g_dr.draws++;
    g_dr.verts += c->count;
    g_dr.fogged += s->rs[RS_FOGENABLE] != 0;
    /* debug: the first point-list draws' state (point sprites) */
    HLE_RUN_STATIC(unsigned, s_pts, 0)
    if (c->prim == 0 && s_pts < 24 && pslog_on()) {
        s_pts++;
        const uint32_t *r = s->rs;
        hle_log("xbased-hle-pipe", "points: n=%u psh=%u sprite=%u size=%u/8 tex=%u,%u,%u,%u blend=%u %x/%x z=%u/%u",
                c->count, s->psh, r[RS_POINTSPRITEENABLE], c->psize, c->tex[0], c->tex[1], c->tex[2], c->tex[3],
                r[RS_ALPHABLENDENABLE], r[RS_SRCBLEND], r[RS_DESTBLEND], r[RS_ZENABLE], r[RS_ZWRITEENABLE]);
    }
}

void hle_draw_ff_diag(void)
{
    HLE_RUN_ARRAY(uint64_t, prev, [EM_N])
    HLE_RUN_STATIC(uint64_t, prev_draws, 0)
    HLE_RUN_STATIC(uint64_t, prev_merge, 0)
    HLE_RUN_ARRAY(uint64_t, prev_no, [5])
    HLE_RUN_STATIC(uint64_t, prev_verts, 0)
    char line[512];
    int n = snprintf(line, sizeof(line), "per s: draws=%llu verts=%llu mergeable=%llu (not: strip "
                     "%llu idx %llu state %llu work %llu gap %llu)",
                     (unsigned long long)(g_dr.draws - prev_draws),
                     (unsigned long long)(g_dr.verts - prev_verts),
                     (unsigned long long)(g_dr.mergeable - prev_merge),
                     (unsigned long long)(g_dr.nomerge[0] - prev_no[0]),
                     (unsigned long long)(g_dr.nomerge[1] - prev_no[1]),
                     (unsigned long long)(g_dr.nomerge[2] - prev_no[2]),
                     (unsigned long long)(g_dr.nomerge[3] - prev_no[3]),
                     (unsigned long long)(g_dr.nomerge[4] - prev_no[4]));
    prev_merge = g_dr.mergeable;
    memcpy(prev_no, g_dr.nomerge, sizeof(prev_no));
    HLE_RUN_STATIC(uint64_t, prev_batches, 0)
    HLE_RUN_STATIC(uint64_t, prev_merged, 0)
    uint64_t batches, merged;
    hle_batch_stats(&batches, &merged);
    n += snprintf(line + n, sizeof(line) - (size_t)n, " batches=%llu of %llu draws",
                  (unsigned long long)(batches - prev_batches), (unsigned long long)(merged - prev_merged));
    prev_batches = batches;
    prev_merged = merged;
    HLE_RUN_STATIC(uint64_t, prev_isame, 0)
    HLE_RUN_STATIC(uint64_t, prev_icontig, 0)
    n += snprintf(line + n, sizeof(line) - (size_t)n, " indexed: no state between %llu, "
                  "contiguous %llu", (unsigned long long)(g_dr.idx_same - prev_isame),
                  (unsigned long long)(g_dr.idx_contig - prev_icontig));
    prev_isame = g_dr.idx_same;
    prev_icontig = g_dr.idx_contig;
    for (unsigned i = 0; i < EM_N && n > 0 && (size_t)n < sizeof(line); i++) {
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %s=%llu", k_em_names[i],
                      (unsigned long long)(g_dr.emits[i] - prev[i]));
        prev[i] = g_dr.emits[i];
    }
    prev_draws = g_dr.draws;
    prev_verts = g_dr.verts;
    hle_log("xbased-hle-emit", "%s", line);
    hle_log("xbased-hle-back", "fogged=%llu dropped: state=%llu target=%llu skip=%llu pipeline=%llu",
            (unsigned long long)g_dr.fogged, (unsigned long long)g_dr.drops[DROP_STATE],
            (unsigned long long)g_dr.drops[DROP_TARGET], (unsigned long long)g_dr.drops[DROP_SKIP],
            (unsigned long long)g_dr.drops[DROP_PIPE]);
    {   /* new pipelines this second: from the caches at once, queued to the
         * workers and built by them, built in place; prebuilt ones first used;
         * draws skipped while theirs were being built */
        HLE_RUN_ARRAY(uint64_t, p, [10])
        uint64_t v[10] = { g_dr.cache_hits, g_dr.async_queued, g_dr.async_built, g_dr.inplace,
                           g_dr.prebuilt_used, g_dr.drops[DROP_PENDING], g_dr.ub_keys, g_dr.ub_draws,
                           g_dr.async_waited, g_dr.wait_us };
        uint32_t inflight = hle_pipe_inflight();
        if (memcmp(v, p, sizeof(v)) || inflight) {
            hle_log("xbased-hle-pipe", "per s: cache=%llu queued=%llu built=%llu inplace=%llu "
                    "inflight=%u prebuilt_used=%llu skipped_draws=%llu interpreters=%llu/%llu "
                    "waited=%llu in %.1f ms | pipelines %u (prebuilt %llu)",
                    (unsigned long long)(v[0] - p[0]), (unsigned long long)(v[1] - p[1]),
                    (unsigned long long)(v[2] - p[2]), (unsigned long long)(v[3] - p[3]),
                    inflight, (unsigned long long)(v[4] - p[4]), (unsigned long long)(v[5] - p[5]),
                    (unsigned long long)(v[6] - p[6]), (unsigned long long)(v[7] - p[7]),
                    (unsigned long long)(v[8] - p[8]), (v[9] - p[9]) / 1000.0,
                    g_dr.npipes, (unsigned long long)g_dr.prebuilt);
            memcpy(p, v, sizeof(p));
        }
    }
}


/* ---- runs (back.c hle_back_start, hle_back_run_end) ------------------------------ */

/* A run's title (its boot thread, before the decoder; the render thread idle
 * between runs): the interpreters and the pipeline options decided as the
 * settings say now, the title's caches opened. Its prebuild follows
 * (hle_draw_prebuild). */
void hle_draw_title(void)
{
    hle_pipe_title_reset();
    uber_title();
    hle_pipe_options();
    if (g_ah.started) {
        hle_pipe_set_yield(g_ub_whole ? NULL : ahead_yield);
    }
    hle_pcache_title();
}

/* The interpreters' pipelines outlive a run: the parts and links of
 * libraries, and the few with every state dynamic. Built whole with their
 * state (the Xbox's Dozen) a title makes its own, out of their cache. */
static bool uber_kept(void)
{
    return !g_ub.whole || g_ub.dyn;
}

/* The look-ahead's queues emptied, its builds left to end by themselves as the
 * workers' are (hle_pipe_abandon), what they made destroyed (its threads
 * stay: kept for the process, they wait), but for the interpreters', the
 * process's: the next title draws by them. Its threads take no job until
 * ahead_run_done. */
static void ahead_run_end(void)
{
    if (g_ah.started) {
        hle_mutex_lock(&g_ah.mu);
        g_ah.hold = true;
        const bool ub = uber_kept();
        unsigned keep = 0;
        for (unsigned i = 0; i < g_ah.qn; i++) {
            const AheadJob j = g_ah.q[(g_ah.qh + i) % AHEAD_QUEUE];
            if (j.kind == AH_UBER && ub) {
                g_ah.q[(g_ah.qh + keep++) % AHEAD_QUEUE] = j;
            } else {
                g_free(j.tok);
                __atomic_fetch_sub(&g_ah_work, 1, __ATOMIC_RELAXED);
            }
        }
        g_ah.qn = keep;
        if (!ub) {
            g_ah.bqn = g_ah.bqh = 0;
        }
        hle_pcache_orphans(g_ah.running - (ub ? g_ah.urunning : 0));
        g_ah.run[0]++;
        g_ah.run[1] += !ub;
        AheadDone *theirs = NULL;
        int n = 0;
        while (g_ah.done) {
            AheadDone *d = g_ah.done;
            g_ah.done = d->next;
            if (d->kind == AH_UBER && ub) {
                d->next = theirs;
                theirs = d;
                n++;
                continue;
            }
            if (d->p) {
                T.vkDestroyPipeline(g_hvk.dev, d->p, NULL);
            }
            g_free(d->tok);
            g_free(d);
        }
        g_ah.done = theirs;
        __atomic_store_n(&g_ah.ndone, n, __ATOMIC_RELEASE);
        hle_mutex_unlock(&g_ah.mu);
    }
    memset(g_ah.seen, 0, sizeof(g_ah.seen));
    g_ah.nseen = 0;
    __atomic_store_n(&g_rt_build, 0, __ATOMIC_RELAXED);
}

static void ahead_run_done(void)
{
    if (g_ah.started) {
        hle_mutex_lock(&g_ah.mu);
        g_ah.hold = false;
        hle_mutex_unlock(&g_ah.mu);
        ahead_game(false);
    }
}

/* The run's end (render thread, its work submitted and the device idle):
 * every pipeline, program, texture and copy of the run let go of, the
 * tables and counts as a new process has them, the title's record and
 * pipeline cache written and closed. Kept for the process: the layouts,
 * pools, push ring, white textures, the samplers (keyed by their state, made
 * again the same by any title), the interpreters' objects, texts and
 * pipelines. */
/* A run's textures destroyed behind its end, on a thread of their own: the
 * device is idle and nothing names them any more, but each is its own
 * allocation and letting go of one takes the driver 0.25 ms on a handheld's
 * AMD graphics (Windows). A game with its texture table full (2816) kept the
 * way back to the dashboard waiting most of a second for them. */
static struct {
    HleThread th;
    bool on;
    HleRetired *e;
    unsigned n;
} g_left;

static void *left_thread(void *arg)
{
    (void)arg;
    const int64_t t0 = hle_now_ns();
    for (unsigned i = 0; i < g_left.n; i++) {
        retired_destroy(&g_left.e[i]);
    }
    hle_log("xbased-hle-back", "the run's %u textures destroyed behind its end in %.0f ms", g_left.n,
            (double)(hle_now_ns() - t0) / 1e6);
    return NULL;
}

/* The next run's title (hle_back_start): the last one's all gone first, two
 * runs' textures never in memory at once. */
void hle_draw_left_wait(void)
{
    if (g_left.on) {
        hle_thread_join(&g_left.th);
        free(g_left.e);
        g_left.e = NULL;
        g_left.on = false;
    }
}

/* g_retire's entries to that thread (all of them completed: the device idle) */
static void left_start(void)
{
    hle_draw_left_wait();
    g_left.e = g_retire.e;
    g_left.n = g_retire.n;
    g_retire.e = NULL;
    g_retire.n = g_retire.cap = 0;
    if (g_left.n) {
        g_left.on = true;
        hle_thread_create(&g_left.th, "hle.left", left_thread, NULL, HLE_THREAD_JOINABLE);
    } else {
        free(g_left.e);
        g_left.e = NULL;
    }
}

void hle_draw_run_end(void)
{
    const int64_t t0 = hle_now_ns();
    const unsigned npipes = g_dr.npipes;
    nc_core_end_step = "the GPU's reset: the look-ahead's builds";
    if (g_ah.started && (g_ah.running || hle_pipe_inflight())) {
        hle_log("xbased-hle-pipe", "the run ends: %u builds of the look-ahead's going (%u the interpreters'), "
                "%u queued, %u more behind; the workers' %u", g_ah.running, g_ah.urunning, g_ah.qn, g_ah.bqn,
                hle_pipe_inflight());
    }
    ahead_run_end();
    nc_core_end_step = "the GPU's reset: the workers' builds";
    /* the workers: queued jobs dropped, those done taken */
    hle_pipe_drop_queued();
    hle_pipe_abandon();
    while (hle_pipe_inflight()) {
        uint64_t h;
        VkPipeline p;
        HlePbResult r;
        bool took = false;
        while (hle_pipe_take(&h, &p, &r)) {
            took = true;
            nc_core_end_beat++;
            if (p) {
                T.vkDestroyPipeline(g_hvk.dev, p, NULL);
            }
        }
        if (!took) {
            g_usleep(500);
        }
    }
    const int64_t t1 = hle_now_ns();
    nc_core_end_step = "the GPU's reset: its pipelines";
    for (unsigned n = 0; n < g_nheld; n++) {
        if (g_held[n].p) {
            T.vkDestroyPipeline(g_hvk.dev, g_held[n].p, NULL);
        }
    }
    g_nheld = 0;
    g_held_swap = 0;
    for (unsigned i = 0; i < g_dr.npipes; i++) {
        if (g_dr.pipes[i].pipe) {
            T.vkDestroyPipeline(g_hvk.dev, g_dr.pipes[i].pipe, NULL);
            nc_core_end_beat++;
        }
    }
    memset(g_dr.pipes, 0, sizeof(g_dr.pipes));
    memset(g_pipe_idx, 0, sizeof(g_pipe_idx));
    g_dr.npipes = 0;
    g_pipe_last_ok = false;
    if (!uber_kept()) {
        for (unsigned i = 0; i < UB_PIPES; i++) {
            if (g_ub.pipes[i].p) {
                T.vkDestroyPipeline(g_hvk.dev, g_ub.pipes[i].p, NULL);
            }
        }
        g_ub.npipes = 0;
        memset(g_ub.pipes, 0, sizeof(g_ub.pipes));
        memset(g_ub.stage, 0, sizeof(g_ub.stage));
        g_ub.nstage = 0;
        g_ub.nfmt = 0;
        g_ub.sync_slow = false;
    }
    memset(g_ub.sused, 0, sizeof(g_ub.sused));
    memset(g_ub.sown, 0, sizeof(g_ub.sown));
    memset(g_ub.slive, 0, sizeof(g_ub.slive));
    memset(g_ub_mesh, 0, sizeof(g_ub_mesh));
    g_ub.swap = 0;
    g_ub.scur = 0;
    g_ub_slot = -1;
    g_ub_draw_ok = false;
    hle_gpl_run_end();
    ahead_run_done();
    /* the textures and the target copies through their retirement, all of
     * it destroyed behind this end (left_start) */
    const int64_t t2 = hle_now_ns();
    nc_core_end_step = "the GPU's reset: its textures";
    unsigned ntex = 0;
    for (unsigned i = 0; i < HLE_MAX_TEX; i++) {
        ntex += g_dr.tex[i].img != VK_NULL_HANDLE;
    }
    for (unsigned i = 0; i < HLE_MAX_TEX; i++) {
        tex_free(&g_dr.tex[i]);
    }
    for (unsigned i = 0; i < GCOPY_MAX; i++) {
        if (g_gc[i].img) {
            retire(g_gc[i].img, g_gc[i].view, g_gc[i].sview != g_gc[i].view ? g_gc[i].sview : VK_NULL_HANDLE,
                   g_gc[i].mem, g_gc[i].slot);
        }
    }
    memset(g_gc, 0, sizeof(g_gc));
    g_gc_told = 0;
    for (unsigned i = 0; i < g_nsnap; i++) {
        if (g_snap[i].img) {
            retire(g_snap[i].img, g_snap[i].view, VK_NULL_HANDLE, g_snap[i].mem, g_snap[i].slot);
        }
    }
    memset(g_snap, 0, sizeof(g_snap));
    g_nsnap = 0;
    g_snap_cur = g_zsnap_cur = -1;
    g_snap_rt = g_zsnap_ds = 0;
    g_loop_rt = 0;
    const uint64_t done = hle_tl_completed();
    hle_retire_stamp(&g_pipe_retire, done);
    hle_retire_stamp(&g_smp_retire, done);
    left_start();
    hle_retire_reap(&g_pipe_retire, done, pipe_gone, NULL);
    hle_retire_reap(&g_smp_retire, done, smp_gone, NULL);
    g_tex_due = 0;
    g_reap_tokens = g_reap_at = 0;
    g_gone_ns = 200000;
    /* every image slot free again (the white texture's, 0, stays) */
    g_nfree_slot = 0;
    g_dr.next_slot = 1;
    memset(g_dr.sslot, 0, sizeof(g_dr.sslot));
    g_dr.nsslot = 0;
    static const HleIdHint k_hint0 = HLE_IDHINT_INIT;
    g_tex_hint = k_hint0;
    for (uint32_t i = 0; g_dr.mirror && i < HLE_MAX_IMAGES; i++) {
        g_dr.mirror[i] = (FixedImg){
            { g_dr.white.view, g_dr.white_cube.cube_view, g_dr.white_3d.view },
            { VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } };
        g_dr.mirror_id[i] = 0;
    }
    for (unsigned i = 0; !g_hvk.caps.bindless && i < ARRAY_SIZE(g_dr.fx); i++) {
        __typeof__(g_dr.fx[0]) *f = &g_dr.fx[i];
        g_hash_table_remove_all(f->sets);
        for (unsigned p = 0; p < f->npool; p++) {
            T.vkResetDescriptorPool(g_hvk.dev, f->pool[p], 0);
        }
        f->cur = 0;
        f->retire = 0;
    }
    g_dr.fxgen = 0;
    for (uint32_t i = 0; i < g_dr.nsmp; i++) {
        g_dr.smp[i].used = 0;           /* (the next run's submissions count from 0) */
    }
    for (uint32_t i = 0; i < g_dr.nprog; i++) {
        g_free(g_dr.prog[i].tok);
    }
    g_dr.nprog = 0;
    if (g_dr.prog_ix) {
        memset(g_dr.prog_ix, 0, sizeof(g_dr.prog_ix[0]) * g_dr.prog_ixn);
    }
    memset(&g_dr.st, 0, sizeof(g_dr.st));
    g_dr.st_valid = false;
    memset(&g_dr.fblast, 0, sizeof(g_dr.fblast));
    g_dr.draws = g_dr.pipe_fail = g_dr.fogged = 0;
    g_dr.verts = g_dr.idx_same = g_dr.idx_contig = g_dr.mergeable = 0;
    memset(g_dr.emits, 0, sizeof(g_dr.emits));
    memset(g_dr.nomerge, 0, sizeof(g_dr.nomerge));
    memset(g_dr.drops, 0, sizeof(g_dr.drops));
    g_dr.async_queued = g_dr.async_built = g_dr.inplace = g_dr.cache_hits = 0;
    g_dr.prebuilt = g_dr.prebuilt_used = g_dr.async_waited = g_dr.wait_us = 0;
    g_dr.ub_keys = g_dr.ub_draws = g_dr.dither_draws = 0;
    /* the draw path's own state */
    memset(&g_ah_tex, 0, sizeof(g_ah_tex));
    g_dry = false;
    memset(&g_ah_st, 0, sizeof(g_ah_st));
    memset(&g_ah_fut, 0, sizeof(g_ah_fut));
    g_ah_st_valid = g_ah_fut_valid = false;
    memset(&g_pw, 0, sizeof(g_pw));
    g_prop_gen = 0;
    memset(g_rt_seen, 0, sizeof(g_rt_seen));
    g_rt_told = 0;
    memset(&g_decl, 0, sizeof(g_decl));
    g_psf_frame = -2;
    g_psf_maxn = 0;
    memset(g_psf_seen, 0, sizeof(g_psf_seen));
    g_psf_nseen = 0;
    g_norec = 0;
    memset(g_probe.fr, 0, sizeof(g_probe.fr));
#ifdef XBASED_DEVCTL
    /* the dev capture's */
    g_dc_build_ns = 0;
    g_dc.on = false;
    g_dc.n = g_dc.idx = 0;
    g_dc.last_rec = -1;
    g_dc.frame = 0;
    g_dc.last_draws = g_dc.last_interp = g_dc.last_pending = g_dc.last_dropped = 0;
    g_dc.cur_interp = g_dc.cur_pending = g_dc.cur_dropped = 0;
    __atomic_store_n(&g_fr_n, 0, __ATOMIC_RELEASE);
    memset(g_fr_prev, 0, sizeof(g_fr_prev));
#endif
    /* the title's record and pipeline cache, written and closed */
    const int64_t t3 = hle_now_ns();
    nc_core_end_step = "the GPU's reset: the title's record and caches";
    hle_pipe_title_end();
    hle_pcache_title_end();
    hle_log("xbased-hle-pipe", "the run's end: builds waited for %.0f ms, %u pipelines let go of in %.0f ms, "
            "%u textures in %.0f ms, caches %.0f ms", (t1 - t0) / 1e6, npipes, (t2 - t1) / 1e6, ntex,
            (t3 - t2) / 1e6, (hle_now_ns() - t3) / 1e6);
}
