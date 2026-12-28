/*
 * xbased HLE GPU — front-end -> back-end commands.
 * Every record is { HleCmdHdr, payload } padded to 8 bytes.
 */
#ifndef HW_XBOX_HLE_FRONT_CMD_H
#define HW_XBOX_HLE_FRONT_CMD_H

#include "hw/xbox/hle/hle_pure.h"

enum HleOp {
    HLE_OP_PAD = 0,             /* ring wrap filler, never returned by peek */
    HLE_OP_DEVICE_CREATE = 1,   /* HleCmdDevice */
    HLE_OP_DEVICE_RESET = 2,    /* HleCmdDevice */
    HLE_OP_OBJ_CREATE = 4,      /* HleCmdObj (render-target capable surfaces) */
    HLE_OP_OBJ_DESTROY = 5,     /* HleCmdObjDestroy */
    HLE_OP_SET_RT = 6,          /* HleCmdSetRt */
    HLE_OP_VIEWPORT = 7,        /* HleCmdViewport */
    HLE_OP_CLEAR = 8,           /* HleCmdClear */
    HLE_OP_SWAP = 9,            /* HleCmdSwap   (submit boundary) */
    HLE_OP_KICK = 11,           /* HleCmdFence  (submit boundary) */
    HLE_OP_READBACK = 12,       /* HleCmdReadback (submit boundary) */
    HLE_OP_STATE = 13,          /* HleCmdState: draw state, sent when it changed */
    HLE_OP_TEX = 14,            /* HleCmdTex: texture definition + texels in the arena */
    HLE_OP_DRAW = 15,           /* HleCmdDraw */
    HLE_OP_VSH = 16,            /* HleCmdVsh: a vertex program, before its first draw */
    HLE_OP_VIS_BEGIN = 17,      /* no payload: a visibility test starts */
    HLE_OP_VIS_END = 18,        /* HleCmdVis: it ends, its pixel count goes to index */
    HLE_OP_STATE_PART = 19,     /* HleCmdStatePart: bytes of the draw state that changed */
    HLE_OP_GAMMA = 20,          /* HleCmdGamma: the display's gamma ramp */
    HLE_OP_OVERLAY = 21,        /* HleCmdOverlay: the video overlay, from the next swap */
    HLE_OP_COPY = 22,           /* HleCmdCopy: CopyRects between two surfaces */
    HLE_OP_ZREAD = 23,          /* HleCmdZRead: a depth-stencil surface read as colour */
    HLE_OP_UPLOAD = 25,         /* HleCmdUpload: guest-memory texels into a surface */
    HLE_OP_ZWRITE = 26,         /* HleCmdZWrite: a colour surface's words as depth */
    HLE_OP_RUN_END = 27,        /* HleCmdRunEnd: the run's end (vk/back.c hle_back_run_stop / _end) */
};

/* Colour surface dst gets depth-stencil surface src (same size) as the
 * NV2A's memory holds it, one 32-bit word per pixel (D24S8: depth << 8 |
 * stencil): channel c (r, g, b, a) of dst is byte map[c] of the word, or 1
 * for map[c] = 4. A texture over a depth buffer's memory samples dst.
 * map[0] = HLE_ZREAD_HALVES: dst is twice src's width in 16-bit texels, one
 * a half word (the even texel the low half), as 16-bit luminance. */
#define HLE_ZREAD_HALVES 5
typedef struct HleCmdZRead {
    uint32_t dst, src;          /* object ids */
    uint8_t map[4];
} HleCmdZRead;

/* The reverse: depth-stencil surface dst is bound over the memory of 32-bit
 * colour surface src (same size), which a pass wrote after dst's last
 * write. Each word a << 24 | r << 16 | g << 8 | b there is D24S8 depth << 8 |
 * stencil to the NV2A: dst's depth becomes the word's top 24 bits (the back
 * end skips it when dst is newer). stencil: the low byte alone, as the
 * stencil, the depth as it is (pbdraw.c zalias). */
typedef struct HleCmdZWrite {
    uint32_t dst, src;          /* object ids */
    uint32_t stencil;
} HleCmdZWrite;

/* The video overlay (UpdateOverlay / EnableOverlay): on = 0 turns it off;
 * else w x h B8G8R8A8 texels at arena_off become the overlay image, its src
 * rectangle drawn over each presented frame at dst, in back-buffer pixels
 * of a fb_w x fb_h frame. ckey: only over the frame's pixels of the colour
 * key, each channel within tol of key (0 to 1, the frame's own precision). */
typedef struct HleCmdOverlay {
    uint32_t on, arena_off, w, h;
    int32_t src[4], dst[4];     /* left, top, right, bottom */
    uint32_t fb_w, fb_h;
    uint32_t ckey;
    float key[3], tol[3];       /* r, g, b */
} HleCmdOverlay;

/* SetGammaRamp: D3DGAMMARAMP (red, green, blue [256] bytes), applied at once. */
typedef struct HleCmdGamma {
    uint8_t rgb[3][256];
} HleCmdGamma;

/* A changed run of HleCmdState: len bytes at byte offset off follow. */
typedef struct HleCmdStatePart {
    uint32_t off, len;
} HleCmdStatePart;

/* D3D visibility test indices: native's report table is 64 pages of 256
 * (5659 0x1c4280; the teardown at 0x1ca01f frees 0x40 pages). */
#define HLE_VIS_INDICES 16384
/* A test known only by its report (push-buffer mode's GET_REPORT): its
 * count goes to the report, not to an index. */
#define HLE_VIS_NO_INDEX 0xFFFFFFFFu

/* The time stamp HLE reports for a finished test (the constant the native
 * call returned under xemu). */
#define HLE_VIS_TIMESTAMP 0x0011223344556677ull

typedef struct HleCmdVis {
    uint32_t index;             /* D3D visibility test index */
    uint32_t report;            /* guest PA of the device's report for it, 0 none */
    uint32_t pad;
    uint64_t expect;            /* the value GetVisibilityTestResult waits for */
} HleCmdVis;

typedef struct HleCmdHdr {
    uint16_t op;
    uint16_t rsvd;
    uint32_t len;               /* payload bytes */
} HleCmdHdr;

static inline const void *hle_cmd_payload(const HleCmdHdr *h)
{
    return (const uint8_t *)h + sizeof(HleCmdHdr);
}

#define HLE_CMD_MAX_RECTS 8

typedef struct HleSurfDesc {
    uint32_t id;                /* front-end object id */
    uint32_t xfmt;              /* X_D3DFORMAT */
    uint32_t w, h;              /* pixels (multisample-scaled) */
    uint32_t pa;                /* guest data PA */
    uint32_t pitch;             /* bytes (0 = swizzled) */
    /* A texture with more than one level or face that is rendered to owns one
     * image for all of them (levels, faces: 0 = 1); its level and face
     * surfaces are views into it (parent: the owner's id). */
    uint32_t parent;
    uint16_t levels, faces;
    uint16_t level, face;
    /* 1: at guest resolution whatever the scale (a filter's taps read it,
     * pb/pbdraw.c obj_native) */
    uint16_t native, pad;
} HleSurfDesc;

typedef struct HleCmdDevice {
    uint32_t disp_w, disp_h;    /* display (front buffer) size */
    uint32_t present_id;        /* surface SWAP presents */
} HleCmdDevice;

typedef struct HleCmdObj {
    HleSurfDesc s;
} HleCmdObj;

typedef struct HleCmdObjDestroy {
    uint64_t after;             /* destroy once this timeline value completes */
    uint32_t id, pad;
} HleCmdObjDestroy;

typedef struct HleCmdSetRt {
    uint32_t rt, ds;            /* object ids, 0 = none */
} HleCmdSetRt;

#define HLE_XCLIP_MAX 8

typedef struct HleCmdViewport {
    uint32_t x, y, w, h;        /* render-target pixels */
    /* SetScissors' rectangle, render-target pixels: rendering is clipped to it
     * instead of the viewport (the NV2A surface clip); clip 0 = the viewport */
    uint32_t clip;
    int32_t cx1, cy1, cx2, cy2;
    /* An exclusive one (drawn outside its rectangles): what the viewport
     * keeps outside them, xn rectangles [x1, y1, x2, y2) in render-target
     * pixels; xclip with xn 0: nothing */
    uint32_t xclip, xn;
    int32_t xr[HLE_XCLIP_MAX][4];
} HleCmdViewport;

typedef struct HleRect {
    int32_t x1, y1, x2, y2;
} HleRect;

typedef struct HleCmdClear {
    uint32_t flags;             /* D3DCLEAR_* */
    uint32_t color;             /* D3DCOLOR 0xAARRGGBB */
    float z;
    uint32_t stencil;
    uint32_t nrects;            /* 0 = the whole render target */
    HleRect rect[HLE_CMD_MAX_RECTS];
} HleCmdClear;

/* HleCmdCopy.mix, a 2D blit's BLEND_AND: beta (1-255) of the source and the
 * rest of the destination; HLE_MIX_ALPHA: beta times the source pixel's alpha */
#define HLE_MIX_BETA  0xFFu
#define HLE_MIX_ALPHA 0x100u

/* CopyRects: rectangle i of surface src (pixels, clipped to both surfaces)
 * goes to dst with its top-left at (x[i], y[i]). */
typedef struct HleCmdCopy {
    uint32_t src, dst;          /* object ids */
    uint32_t bytes;             /* 1: the source's bytes into the destination's, whole,
                                   whatever their formats, no rects (byte views at guest
                                   resolution: pb/pbdraw.c byte_twin) */
    uint32_t dst_level;         /* the destination's level, where it has levels of its
                                   own (pb/pbdraw.c mips_of_targets) */
    uint32_t mix;               /* 0: copied; else HLE_MIX_*: colours mixed with the
                                   destination's */
    uint32_t nrects;
    HleRect rect[HLE_CMD_MAX_RECTS];
    int32_t x[HLE_CMD_MAX_RECTS], y[HLE_CMD_MAX_RECTS];
} HleCmdCopy;

/* Texels the CPU wrote (linear rows of pitch bytes at guest PA pa, the
 * destination's format): rectangle i goes to object dst's image with its
 * top-left at (x[i], y[i]), in guest pixels. With guest RAM the GPU can't
 * read in place (not imported: the native core's), the rectangles' rows
 * from guest PA lo on are copied into the arena at arena - 1. */
typedef struct HleCmdUpload {
    uint32_t dst;               /* object id */
    uint32_t pa, pitch;
    uint32_t lo, arena;         /* arena: 0 = the rows are read in guest RAM */
    uint32_t nrects;
    HleRect rect[HLE_CMD_MAX_RECTS];
    int32_t x[HLE_CMD_MAX_RECTS], y[HLE_CMD_MAX_RECTS];
} HleCmdUpload;

typedef struct HleCmdSwap {
    uint64_t value;
    uint32_t swap_id;
    uint32_t surf;              /* object id presented */
    uint32_t pa;                /* its memory, as a frame waiting for its flip (0: none known) */
    uint32_t src_w, src_h;      /* the part of surf shown, from its top left (guest
                                   pixels, the antialiasing's included); 0: all */
    uint32_t black;             /* the TV encoder's output blanked: the display black */
    uint32_t movie;             /* a movie's frame (pb/pbdraw.c movie_frame) */
} HleCmdSwap;

typedef struct HleCmdFence {
    uint64_t value;
} HleCmdFence;

/* The run's end, sent by the app's thread once the decoder is gone: stage 0
 * (nc_hle_stop) submits what is recorded with value and waits for the GPU
 * and its landings; stage 1 (nc_hle_end) lets go of the run's objects. The
 * render thread posts done when it is through. */
typedef struct HleCmdRunEnd {
    uint64_t value;
    uint32_t stage;
    uint32_t pad;
} HleCmdRunEnd;

typedef struct HleCmdReadback {
    uint64_t value;                 /* 0: no submission of its own */
    uint32_t surf, pa, pitch;
    /* arena_off != HLE_RB_DIRECT: the subresource (level, face of a texture
     * image; a level / face surface names its own) is copied tightly packed
     * into the arena at arena_off, w x h texels; the front end swizzles it
     * into guest memory. Else linear rows go straight to guest RAM at pa,
     * the image filtered down to w x h first when those are set; with guest
     * RAM the GPU can't write (not imported: the native core's), to the
     * arena at fb - 1 instead (fb_len bytes), landed at pa when the GPU
     * reaches the value (hle_tl_land). */
    uint32_t arena_off, level, face, w, h;
    uint32_t fb, fb_len;            /* fb 0: none */
    /* HLE_RB_DIRECT: the rows from the top that go to memory, the ones the
     * GPU drew (0: all of them); the landing (fb_len) holds those */
    uint32_t rows;
    /* HLE_RB_DIRECT: the rows of a swizzled surface's image, its memory
     * written through a linear view of it (pbdraw.c coh_land) */
    uint32_t view;
    uint32_t exact;                 /* for the guest's CPU: each texel of a scaled image one of
                                     * its pixels (hle_surf_down) */
} HleCmdReadback;
#define HLE_RB_DIRECT 0xFFFFFFFFu
/* arena_off: the subresource packed as above into the landing buffer (the
 * arena without one) at fb - 1, swizzled into guest memory at the value
 * (hle_tl_land_swz) */
#define HLE_RB_PACKED 0xFFFFFFFEu

/* ---- draws ------------------------------------------------------------------ */

#define HLE_RS_COUNT   166      /* 5659 D3DRS_MAX */
#define HLE_TSS_STAGES 4
#define HLE_TSS_COUNT  32       /* per stage */

typedef struct HleCmdState {
    uint32_t rs[HLE_RS_COUNT];
    uint32_t tss[HLE_TSS_STAGES][HLE_TSS_COUNT];
    uint32_t xs, ys;            /* render target multisample scale (XYZRHW mapping) */
    uint32_t psh;               /* a pixel shader is set: rs[0..56] is its program */
    uint32_t spec;              /* vertex programs: oD1 / oB1 reach the pixel stage
                                   (NV2A SPECULAR_ENABLE: SPECULARENABLE or device
                                   flag 0x40, 5659 0x1c7390), else (0, 0, 0, 1) */
    uint32_t aa;                /* 1: the NV2A antialiases the target (device flags
                                   rt_ms_bit, the multisample types): it scales screen
                                   positions by xs/ys and D3D's are logical pixels;
                                   0: D3D scales by xs/ys itself (supersampling) */
    uint32_t zclamp;            /* NV2A ZMIN_MAX_CONTROL ZCLAMP_EN: depth past the near
                                   and far planes is clamped to them, not clipped */
} HleCmdState;                  /* (8-byte words: hle_fe_state) */

/* Texels are tightly packed in the arena: for each face (6 for cubes), each
 * level, rows of width * bytes per texel (DXT: block rows). */
typedef struct HleCmdTex {
    uint32_t id;                /* front-end object id */
    uint32_t xfmt;              /* X_D3DFORMAT code */
    uint32_t w, h, d, levels, faces;
    uint32_t arena_off;
#ifdef XBASED_DOZEN
    /* 0: each level's rows one after another; 256: each level at a
     * 512-byte boundary, its rows 256 bytes apart rounded up
     * (HLE_QUIRK_COPY_ALIGN) */
    uint32_t row_align;
#endif
} HleCmdTex;

#define HLE_DRAW_MAX_BIND 16
#define HLE_DRAW_ATTRS    16

typedef struct HleCmdDraw {
    uint32_t prim;              /* Vulkan topology after conversion (VkPrimitiveTopology) */
    uint32_t count;             /* indices when ib_off != ~0, else vertices */
    uint32_t ib_off;            /* arena, 16-bit indices; ~0 = none */
    uint32_t tex[HLE_TSS_STAGES];   /* object ids, 0 = none */
    uint32_t tex_unset;         /* bit s: no texture set (D3D's Textures[s] NULL), as
                                   against one HLE could not prepare */
    uint32_t tex_lin;           /* bit s: the stage's format is linear, sampled by texel
                                   coordinates (whatever the layout of a target there) */
    uint32_t tex_zcol;          /* bit s: a linear D24S8 stage over a 32-bit colour
                                   target's memory: the target's image, its texels the
                                   depth words' bytes (as A8R8G8B8: the depth A, R, G
                                   from high to low, the stencil B) */
    uint32_t tex_ord;           /* bits 2s..2s+1: the stage's 32-bit byte order where it
                                   samples an A8R8G8B8 target of another, or its 8-bit
                                   format over an 8-bit target (HLE_DRAW_ORD_*); bit
                                   8 + s: an X8R8G8B8 stage over an A8R8G8B8 target, its
                                   alpha read as 1 (HLE_DRAW_ORD_XA) */
    uint32_t tex_rect[HLE_TSS_STAGES];  /* a linear stage's own size, its IMAGE_RECT
                                           (width 28:16, height 12:0); 0 for the others */
    uint64_t vsh;               /* program hash (HLE_OP_VSH; a fixed-function draw's: its
                                   key's, shader/ffhw.h), never 0 */
    uint32_t consts_off;        /* arena, 192 vec4 constants */
    float zscale;               /* 1 / depth-buffer maximum (programs, W-buffering);
                                   2^-n for the integer formats (HLE_ZNORM_GLSL) */
    float zconst;               /* programs: every vertex's depth (0..1), a viewport of
                                   MinZ = MaxZ (vsh.h zvp), the draw's depth range; < 0
                                   none */
    float zmin, zmax;           /* programs: the depth clip range (0..1, as zconst), what
                                   lies outside culled; 0 and 1 the whole depth */
    uint32_t nbind;             /* the arrays' bindings (0: every attribute its current value) */
    uint32_t bind_off[HLE_DRAW_MAX_BIND];       /* arena */
    uint32_t bind_stride[HLE_DRAW_MAX_BIND];
    uint32_t attr[HLE_DRAW_ATTRS];  /* by location: NV2A format byte | binding << 8 |
                                       offset << 16; format count 0 = unbound */
    uint32_t restart;           /* 1: strips joined in the indices, 0xFFFF between them
                                   (drawn with primitive restart; pb/pbdraw.c joins
                                   draws back to back) */
    uint32_t fog_carry_on;      /* a program draw: fog_carry holds what its vertices find */
    float fog_carry[6];         /* the fog (oFog.x) the draw's vertex i finds left for it, at
                                   i mod 6 (the vertex 6 before it, pb/pbdraw.c g_fogc), for
                                   a program writing no oFog; NaN: nothing left yet */
    uint32_t flat2d;            /* positions without perspective (w the same for every vertex:
                                   pb/pbdraw.c flat2d): 1 flat on the screen in front of the
                                   scene, a 2D draw, 2 at a depth, one only without a depth
                                   test. Its stages read where the console reads at a
                                   resolution scale (ff.h) */
    uint32_t one_w;             /* 1: one w for all its vertices, no perspective: their
                                   depths reach the buffer as they are (shader/ff.h
                                   HLE_ZCLIP_INV_GLSL) */
    uint32_t taps;              /* bit s: the stage is one of a filter's taps, two or more
                                   stages of one quad reading one colour target
                                   (pb/pbdraw.c obj_native; vk/draw.c guest copies);
                                   HLE_DRAW_TAP1(s): the only one reading it;
                                   HLE_DRAW_SOFT(s): one of a comb's, read with the
                                   Gaussian filter (pb/pbdraw.c comb_taps) */
    uint32_t tex_edge;          /* bit s: the stage's texture wraps along x and the console
                                   reads none of its other side, a picture drawn pixel by
                                   pixel (pb/pbdraw.c edge_stages): clamped at its edges;
                                   bit 4 + s: along y */
    uint32_t psize;             /* a program's point list without point parameters: the
                                   size register (1/8 pixels) its points take where the
                                   program writes no oPts; 0: one pixel (pb/pbdraw.c) */
    uint32_t rt_xa;             /* 1: the colour target is bound as X8R8G8B8 over an A8R8G8B8
                                   one's image (pb/pbdraw.c object): its alpha blended as 1
                                   and left as it is */
    uint32_t mesh;              /* where its positions lie in the console's memory (0: in the
                                   draw itself): the passes over a mesh share it */
} HleCmdDraw;

#define HLE_DRAW_TAP1(s) (16u << (s))       /* taps: stage s's, a quad's only one of its target */
#define HLE_DRAW_SOFT(s) (256u << (s))      /* taps: stage s's, read with the Gaussian filter */

/* tex_ord: 32-bit texel byte orders other than A8R8G8B8's (names MSB first) */
#define HLE_DRAW_ORD_ABGR 1u        /* A8B8G8R8: bytes R G B A */
#define HLE_DRAW_ORD_BGRA 2u        /* B8G8R8A8: bytes A R G B */
#define HLE_DRAW_ORD_RGBA 3u        /* R8G8B8A8: bytes A B G R */
/* (an 8-bit target's: its byte as the texture's channels) */
#define HLE_DRAW_ORD_A8   1u        /* A8: (1, 1, 1, byte) */
#define HLE_DRAW_ORD_AL8  2u        /* AL8: the byte in all four */
/* (stage s's format has no alpha, the target's has: the texel's alpha is 1) */
#define HLE_DRAW_ORD_XA(s) (1u << (8 + (s)))

/* Vertex program microcode: nslots 4-dword instructions follow. */
typedef struct HleCmdVsh {
    uint64_t hash;
    uint32_t nslots;
    uint32_t pad;
} HleCmdVsh;

#endif
