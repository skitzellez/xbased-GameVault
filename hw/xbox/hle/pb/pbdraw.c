/*
 * xbased HLE GPU — push-buffer mode's drawing (pbdraw.h).
 */
#include "hw/xbox/hle/base.h"
#include "hw/xbox/hle/hle.h"
#include "hw/xbox/hle/pb/kelvin.h"
#include "hw/xbox/hle/front/cmd.h"
#include "hw/xbox/hle/front/fe.h"
#include "hw/xbox/hle/pb/pbdraw.h"
#include "hw/xbox/hle/pb/flipq.h"
#include "hw/xbox/hle/pb/rowruns.h"
#include "hw/xbox/hle/hitch.h"
#include "hw/xbox/hle/pb/pbmode.h"
#include "hw/xbox/hle/pb/pbstate.h"
#include "hw/xbox/hle/pb/strips.h"
#include "hw/xbox/hle/vk/back.h"
#include "hw/xbox/hle/vk/display.h"
#include "hw/xbox/hle/vk/guest_ram.h"
#include "hw/xbox/hle/vk/quirks.h"
#include "hw/xbox/hle/pb/pbres.h"
#include "hw/xbox/hle/pb/vimm.h"
#include "hw/xbox/hle/pb/kvfmt.h"
#include "hw/xbox/hle/tex/xdk.h"
#include "hw/xbox/hle/tex/xdk_res.h"
#include "hw/xbox/hle/tex/xg_swizzle.h"
#include "hw/xbox/hle/mem/barrier.h"
#include "hw/xbox/hle/prop.h"
#include "hw/xbox/hle/front/arena.h"
#include "hw/xbox/hle/mem/guestmem.h"
#include "hw/xbox/hle/shader/ff.h"
#include "hw/xbox/hle/shader/ffhw.h"
#include "hw/xbox/hle/shader/vsh.h"

#include "native/core/devenv.h"
#include "subprojects/nv2a_vsh_cpu/src/nv2a_vsh_emulator.h"

#define XXH_INLINE_ALL
#include "xxhash.h"                     /* span_hash */

/* Kelvin methods read here */
#define NV097_SET_SURFACE_CLIP_HORIZONTAL 0x0200u   /* x 15:0, width 31:16 */
#define NV097_SET_SURFACE_CLIP_VERTICAL   0x0204u
#define NV097_SET_SURFACE_FORMAT          0x0208u   /* colour 3:0, zeta 7:4, type 11:8, log2 w/h */
#define NV097_SET_SURFACE_PITCH           0x020Cu   /* colour 15:0, zeta 31:16 */
#define NV097_SET_SURFACE_COLOR_OFFSET    0x0210u
#define NV097_SET_SURFACE_ZETA_OFFSET     0x0214u
#define NV097_SET_CONTROL0                0x0290u   /* bit 12: float depth */
#define NV097_SET_WINDOW_CLIP_TYPE        0x02B4u   /* 0 inclusive, 1 exclusive */
#define NV097_SET_WINDOW_CLIP_HORIZONTAL  0x02C0u   /* 8 of them: x min 11:0, max 27:16 */
#define NV097_SET_WINDOW_CLIP_VERTICAL    0x02E0u   /* 8 of them: y min 11:0, max 27:16 */
#define NV097_FLIP_INCREMENT_WRITE        0x012Cu
#define NV_PCRTC_START                    0x00600800u  /* the display's start address (a register) */
#define NV097_SET_ZPASS_PIXEL_COUNT_ENABLE 0x17CCu  /* 1: a visibility test counts */
#define NV097_SET_ZSTENCIL_CLEAR_VALUE    0x1D8Cu
#define NV097_SET_COLOR_CLEAR_VALUE       0x1D90u
#define NV097_CLEAR_SURFACE               0x1D94u   /* D3DCLEAR flags */
#define NV097_SET_CLEAR_RECT_HORIZONTAL   0x1D98u   /* x1 15:0, x2 31:16 (inclusive) */
#define NV097_SET_CLEAR_RECT_VERTICAL     0x1D9Cu
#define NV097_SET_VIEWPORT_OFFSET         0x0A20u   /* .. 0x0A2C: constant 59 */
#define NV097_SET_VIEWPORT_SCALE          0x0AF0u   /* .. 0x0AFC: constant 58 */
#define NV097_SET_TRANSFORM_PROGRAM       0x0B00u   /* .. 0x0B7C */
#define NV097_SET_TRANSFORM_CONSTANT      0x0B80u   /* .. 0x0BFC */
#define NV097_SET_VERTEX_DATA_ARRAY_OFFSET 0x1720u  /* 16 of them */
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT 0x1760u  /* type 3:0, size 7:4, stride 31:8 */
#define NV097_SET_BEGIN_END               0x17FCu
#define NV097_ARRAY_ELEMENT16             0x1800u
#define NV097_ARRAY_ELEMENT32             0x1808u
#define NV097_DRAW_ARRAYS                 0x1810u   /* start 23:0, count - 1 31:24 */
#define NV097_INLINE_ARRAY                0x1818u
#define NV097_SET_TRANSFORM_DATA          0x1E80u   /* .. 0x1E8C: a state program's v0 */
#define NV097_LAUNCH_TRANSFORM_PROGRAM    0x1E90u   /* runs the state program at the slot */
#define NV097_SET_TRANSFORM_EXECUTION_MODE 0x1E94u  /* mode 1:0: 0 fixed, 2 program */
#define NV097_SET_TRANSFORM_PROGRAM_LOAD  0x1E9Cu
#define NV097_SET_TRANSFORM_PROGRAM_START 0x1EA0u
#define NV097_SET_TRANSFORM_CONSTANT_LOAD 0x1EA4u
#define NV097_SET_TEXTURE_OFFSET          0x1B00u   /* stage s at + 64 s */
#define NV097_SET_TEXTURE_FORMAT          0x1B04u   /* a D3D header's Format */
#define NV097_SET_TEXTURE_CONTROL0        0x1B0Cu   /* bit 30: enable */
#define NV097_SET_TEXTURE_CONTROL1        0x1B10u   /* linear pitch 31:16 */
#define NV097_SET_TEXTURE_IMAGE_RECT      0x1B1Cu   /* linear width 31:16, height 15:0 */
#define NV097_SET_TEXTURE_PALETTE         0x1B20u   /* offset 31:6 | length 3:2 (256 >> n) */

#define NV097_SET_VERTEX3F                0x1500u   /* x y z: the third word emits */
#define NV097_SET_VERTEX4F                0x1518u   /* x y z w: the fourth word emits */
#define NV097_SET_NORMAL3F                0x1530u   /* the named attributes' forms, to ... */
#define NV097_SET_WEIGHT4F                0x16C0u   /* ... this one's four words (vimm.c) */
#define NV097_SET_VERTEX_DATA2F_M         0x1880u   /* attribute a at + 8 a */
#define NV097_SET_VERTEX_DATA2S           0x1900u   /* ... + 4 a: two shorts */
#define NV097_SET_VERTEX_DATA4UB          0x1940u   /* ... + 4 a: four bytes, unit range */
#define NV097_SET_VERTEX_DATA4S_M         0x1980u   /* ... + 8 a: four shorts */
#define NV097_SET_VERTEX_DATA4F_M         0x1A00u   /* ... + 16 a */

/* SET_BEGIN_END's primitives Vulkan has no topology for (converted to
 * indices: hle_draw_prim_indices) */
#define NV2A_PRIM_LINE_LOOP 3u
#define NV2A_PRIM_QUADS     8u
#define NV2A_PRIM_TRIANGLE_STRIP 6u
#define JOIN_SEP HLE_STRIP_SEP  /* between joined strips in idx (0xFFFF in the indices: restart) */

#define VPSCL 58                            /* the viewport's constant slots */
#define VPOFF 59
#define MAX_INDICES (1u << 20)
#define ATTRS HLE_VIMM_ATTRS
#define MAX_IMM 65535u                      /* immediate vertices a draw (16-bit indices) */
#define MAX_INLINE (1u << 20)               /* inline-array words a draw */
#define MAX_SENT 4096
#define SENT_SLOTS (2 * MAX_SENT)

/* The objects: MAX_OBJS targets of their own, MAX_SMALL_OBJS more for the
 * small ones (small_target), and on top of them up to MAX_TREE_OBJS for the
 * cubes' and mipmaps' own objects and their views, which never go to make
 * room (evict_slot). Counted with the targets, a scene of many cubes left
 * the targets a few slots, and they took each other's every frame: Virtual
 * Pool gives the balls reflection cubes of
 * their own, six faces drawn in two formats, and an 8-ball rack's eleven
 * cubes and their views were 139 objects. Its depth buffer found no slot,
 * the frame's draws had no pass, and the match began on a black screen and
 * then without its table (#691).
 *
 * The small ones have room of their own: they take little of the GPU's
 * memory, and a title may keep many. Top Spin draws its stands' people into
 * 64 x 128 targets, each cleared through a linear view and drawn swizzled,
 * two objects apiece and more in all than the table held: each one drawn
 * took the slot of another, whose image went to its memory first and was
 * waited for, some 85 waits a frame. 14 fps on an RTX 4080 with a tenth of
 * its time taken. */
#define MAX_OBJS 128
#define MAX_SMALL_OBJS 384
#define SMALL_PIXELS (128u * 128u)
#define MAX_TREE_OBJS 256
#define MAX_ALL_OBJS (MAX_OBJS + MAX_SMALL_OBJS + MAX_TREE_OBJS)
#define MAX_ZREADS 16
#define SCAN_IDLE_NS 100000000              /* nothing presented this long: the title isn't flipping */
#define SCAN_NOFLIP_NS 8000000              /* ... one that hasn't flipped for NOFLIP_NS: each vblank */
#define NOFLIP_NS 500000000
/* The texture table (open addressing), this full: the least recently used
 * go (tex_evict). GTA Vice City driving fast through the city keeps more
 * than 1536 in use within seconds: full every ~20 s, a quarter of it dropped
 * at once, most of them drawn again within frames, each made and uploaded
 * again in one go, the render thread 50 to 68 ms late with it (a dropped
 * frame at 60 fps). Under the back end's images (vk/draw.c HLE_MAX_TEX) and
 * its bindless slots (HLE_MAX_IMAGES, the targets' too). */
#define TEX_SLOTS 4096u
#define TEX_MAX 2816u

/* A target's memory as it was when its image and it last matched: the
 * writes reported to its pages (mem/barrier.c hle_mem_wseq_sum), its first
 * and last page's, and its own bytes on those two pages when it shares them
 * (a neighbour's writes there don't make its memory newer) */
typedef struct CohSnap {
    uint64_t sum, h0, hl;
    uint64_t bsum;                      /* by blocks (hle_mem_wseq_blocks): a coarse first look */
    uint32_t w0, wl;
    bool valid;
} CohSnap;

/* A snapshot's pages' counts one by one (coh_take_rows), beside it: kept for
 * the process, a buffer each object's slot, one each landing's, one to look
 * with (coh_snap_take makes them larger as it needs) */
typedef struct CohPages {
    uint32_t *n;
    uint32_t cap;
} CohPages;

/* A picture the CPU writes, a texture's or a target's, as a movie's frames
 * are (movie_frame): */
typedef struct PbPic {
    uint32_t run;                       /* the movie it was last written in (g_mov.run), 0 none, */
    uint32_t frame;                     /* ... and the frame (g_mov.frame) */
    bool again;                         /* written before in that movie too */
} PbPic;

typedef struct PbObj {
    uint32_t id;
    HleSurfDesc d;
    PbPic pic;                          /* the CPU's writes into it (rt_cpu_upload), */
    uint32_t pic_rows;                  /* ... how many rows the last ones reached */
    uint64_t bound;                     /* when last bound as a target (g_pd.binds) */
    uint64_t used;                      /* g_pd.swaps when last bound as a target, or sampled as an
                                           owner (owners_release) */
    bool owner;                         /* a texture's image of its faces' or levels' targets: views
                                           into it (cube_of_targets) or copies (mips_of_targets) */
    uint32_t lvl_id[16];                /* mips_of_targets: each level's target as last copied, */
    uint64_t lvl_w[16];                 /* ... and its written then */
    uint64_t written;                   /* g_pd.wseq at its last draw, clear or copy */
    uint64_t part_last;                 /* written by its last write over less than half (obj_part) */
    uint64_t whole_last;                /* ... and its last write before those (frame_after) */
    uint64_t wb_written;                /* written when its last writeback was queued (writeback) */
    uint64_t edge_hash[2];              /* its bytes on its first and last page (rt_cpu_sync) */
    bool cpu_used;                      /* the CPU wrote its memory lately (writeback,
                                           cpu_used_expire) */
    uint64_t cpu_frame;                 /* ... the frame it last did (pd_frames) */
    uint64_t mem_rows;                  /* written when its memory's rows last went into its image
                                           (rt_upload_rows) */
    bool inner;                         /* its inner pages marked (hle_mem_inner) */
    uint64_t mem_whole;                 /* written when its memory last had all of its image that the
                                           GPU made (landed, or written by the CPU itself) */
    uint64_t gpu_drawn;                 /* g_pd.wseq at its last draw (not a clear) */
    uint64_t rows_w;                    /* written by its last draw (draw_rows) */
    uint64_t rows_base;                 /* ... written before the draws in a row since one over all
                                           its rows, */
    uint32_t rows_y0, rows_y1;          /* ... and the rows their clips reached (rows_age) */
    uint64_t cpu_mid;                   /* g_pd.wseq when the CPU's writes over rows drawn in the
                                           frame went into it */
    bool cpu_between;                   /* ... and the GPU drew again in that frame (seen once): its
                                           image lands at each pass's end while cpu_used */
    bool with_ds;                       /* bound with a depth buffer (never at guest resolution alone,
                                           obj_native) */
    uint64_t mem_seq;                   /* g_pd.wseq when a texture took its memory as the
                                           title's data: superseded while written <= it */
    /* its memory against its image (coh_*, colour targets) */
    uint64_t synced;                    /* written when the two last matched */
    CohSnap snap;                       /* its memory's write counts then (g_obj_pages: each page's) */
    uint32_t rows_len;                  /* a linear texture over its first rows only: their bytes, */
    uint64_t rows_sum;                  /* ... and their pages' write counts when last found matched
                                           (tex_mem_newer) */
    uint64_t land_v, land_w;            /* its image's landing asked for: value, written then */
    uint32_t gpu_rows;                  /* rows from its start the GPU drew, cleared or copied into (land_rows);
                                           0: none that way */
    uint32_t frees_head;                /* hle_barrier_frees over its first page when last named (obj_owns) */
    bool rows_anew;                     /* that page freed since: a new block's, gpu_rows counted from its
                                           next GPU write, and no landing of the image before it */
    uint64_t land_last;                 /* its latest landing's value (in flight till completed) */
    uint64_t shown_seq;                 /* g_coh.shows when it or a frame over it was last shown */
    uint64_t absorb_swap;               /* when a neighbour's writes on its edge pages were last
                                           taken in (coh_mem_newer: once a frame) */
    uint32_t vw0, vwl;                  /* ... its edge pages' counts its own bytes there were
                                           last found unchanged at */
    uint64_t mem_pend;                  /* a copy queued into its memory lands at this value */
    uint64_t rows_mem;                  /* written when a copy in memory last put its rows into the image
                                         * too, from its corner (rows_mem_w x _h): memory has those */
    uint32_t rows_mem_w, rows_mem_h;
    uint64_t copied_w;                  /* written when a copy last went into its memory: the
                                           newer while it stays that (coh_mem_newer) */
    uint64_t absorb_v;                  /* an older image's landing over its memory (its value):
                                           taken into its counts once landed (coh_adopt) */
    uint32_t armed_drops;               /* hle_barrier_guard_drops() when guarded (0: not) */
    uint32_t mn_epoch;                  /* coh_mem_newer's answer (mn) as of this write epoch */
    bool mn;
    uint32_t rows_no;                   /* too many rows for coh_take_rows as of this one */
    bool learned;                       /* the guest reads it: landed at fences (coh_fence) */
    bool want;                          /* ... drawn into since its last landing */
    uint8_t unread;                     /* its landings in a row the guest didn't take */
    bool display;                       /* shown: the front-buffer path keeps its memory */
    uint32_t frees;                     /* hle_barrier_frees over its memory when it was made
                                           or last named as the colour target (obj_freed) */
    uint32_t mem_pitch;                 /* a swizzled target's memory as its last draw or clear
                                           left it: written through a linear view of it (object_view),
                                           that view's rows of this pitch; 0 its own order */
    /* a depth buffer whose memory vertex arrays read (vb_land_depth) */
    bool z_vread;
    uint64_t z_landed;                  /* the written its words landed for, or found older than the
                                           memory at (0: none) */
    uint64_t z_sum;                     /* its inner pages' writes reported at its last bind, the
                                           pages cleaned then (z_sum_ok): more since, the CPU wrote
                                           there after it */
    bool z_sum_ok;
    bool zw_due;                        /* bound over a colour target's memory: its words not
                                           looked at yet (zwrite_due) */
} PbObj;

/* A texture the stage registers described: the back end's image of it,
 * defined again when its memory was written (checked once a frame) or its
 * palette changed. */
typedef struct PbTex {
    uint32_t key[5];                    /* offset, format, size, palette (a linear one: its row
                                           pitch), signed bytes (hle_tex_sign_xor); id 0: free */
    uint32_t id;
    uint32_t pa, bytes;                 /* the memory its texels came from */
    uint32_t pal_hash;
    uint64_t checked;                   /* the epoch it was last checked at */
    uint64_t edge_hash[2];              /* its bytes on its first and last pages, at definition */
    uint64_t wmid;                      /* writes reported to its inner pages, at definition */
    uint32_t w0, wl;                    /* ... to its first and last pages, when last found
                                           unchanged there */
    bool ok;                            /* defined (else it can't be: not again) */
    PbPic pic;                          /* its texels written (movie_draw) */
} PbTex;

static struct {
    bool on, device;
    uint32_t disp_w, disp_h;            /* the device's display (guest pixels) */
    uint32_t r[0x2000 / 4];             /* the methods read here, as last written */
    bool rt_dirty;
    bool rt_named;                      /* SET_SURFACE_COLOR_OFFSET since the last look: the
                                           title named its colour target (obj_owns) */
    uint32_t rt, ds;                    /* the bound targets' object ids */
    bool clip_empty;                    /* the surface clip has no width or no height: nothing is
                                           drawn or cleared (sync_rt) */
    bool rt_xa;                         /* the colour one bound without alpha, its object with
                                           (HleCmdDraw.rt_xa) */
    uint32_t za_rt, za_ds;              /* a colour target holding depth buffer za_ds's words
                                           for draws into its stencil (zalias), 0 none */
    uint32_t rt_w, rt_h;                /* the targets' physical size */
    uint32_t aa_x, aa_y;                /* their antialiasing scale (1, 2) */
    uint32_t frame_rt, frame_aa_x, frame_aa_y;  /* the last colour target bound that
                                                   covers the display, its antialiasing
                                                   (swap) */
    uint32_t shown_ax, shown_ay;        /* the antialiasing of the frame shown (shown_id) */
    PbObj objs[MAX_ALL_OBJS];
    unsigned nobjs;
    uint32_t made;                      /* the object last made (evict_slot) */
    uint64_t binds;                     /* targets bound (PbObj.bound's clock) */
    /* colour textures over a depth buffer's memory: their images, converted
     * from the depth image (HLE_OP_ZREAD) at each use, or the CPU's bytes
     * when it wrote the memory since (zread) */
    struct {
        uint32_t id, src, pa, w, h, pitch, xfmt;
        uint64_t edge_hash[2];          /* the memory's bytes on its first and last page */
        uint64_t used;                  /* zr_clock at its last read */
    } zr[MAX_ZREADS];
    uint64_t zr_clock;
    uint64_t zr_uploads;                /* CPU-written zread memory uploaded (debug) */
    unsigned nzr;
    uint32_t next_id;
    uint64_t clears, swaps;             /* swaps: FLIP_INCREMENT_WRITE's */
    int64_t swap_ns;                    /* ... the last one's time (atomic: hle_pbd_scan_due) */
    int64_t start_ns;                   /* the decoder's start (a run's, a savestate's) */
    uint64_t swap_value;                /* the last frame shown's submission (frame_behind) */
    uint32_t swap_ids;                  /* every swap's id (those and PCRTC_START's) */
    uint64_t swaps_seen;                /* swaps at the last PCRTC_START */
    uint64_t pcrtc_presents;
    bool blank;                         /* the TV encoder's output blanked (hle_pbd_blank) */
    uint64_t epoch;                     /* a frame or 4 ms of draws: textures are checked
                                           for CPU writes once an epoch */
    uint64_t rt_uploads;                /* render targets the CPU wrote (rt_cpu_sync) */
    uint64_t writebacks;                /* small targets copied back to memory */
    uint32_t shown_id;                  /* the object last presented */
    int64_t shown_ns;                   /* ... when (atomic: hle_pbd_scan_due) */
    uint64_t scan_presents;             /* frames on screen the CPU changed, shown again */
    uint64_t copy_presents;             /* whole-frame blits into the frame on screen, shown */
    uint64_t shown_written;             /* ... its written then */
    uint64_t wseq;                      /* draws, clears and copies into objects */
    PbObj *rt_obj;                      /* the bound colour target's */
    uint32_t rt_view_pitch;             /* ... bound through a linear view of it (its swizzled twin,
                                           object_view): that view's pitch; 0 as itself */
    bool rt_fresh;                      /* no clear or draw into it since its bind, the last
                                           swap or the last pass (rt_first_write) */
    PbObj *ds_obj;                      /* the bound depth target's (ds_written) */
    uint64_t display_repeats;           /* PCRTC_START writes of an unchanged shown object */
    bool overlay_on;
    uint64_t overlays;
    int64_t kick_ns;                    /* the last submit boundary */
    unsigned kick_draws;
    bool vis_open;                      /* a visibility test counts (ZPASS enabled) */
    bool vis_unsent;                    /* reports ended since the last submit boundary */
    uint64_t vis_tests, vis_kicks;
    HleFlipq fq;                        /* frames swapped, waiting for their flip (flipq.h) */
    /* a flip outside a trap to the target being drawn, no frame waiting: its
     * own is on its way here, shown as it is swapped (flip_owed). When it
     * came (atomic, 0: none), where to, and when it is due on screen */
    int64_t owed_ns;
    uint32_t owed_pa;
    uint64_t owed_due;
    int64_t early_ns;                   /* the last flip a trap's handler did before its frame's swap */
    uint64_t left_out;                  /* frames swapped before one shown, never flipped */
    /* D3D's immediate flip (its trap's handler, before the frame's
     * FLIP_INCREMENT_WRITE): ahead_pa, the bound target's memory while it
     * has a frame drawn since the last swap (set at each trap, atomic);
     * flipped_pa, a flip there: the swap that comes is one flipped */
    uint32_t ahead_pa, flipped_pa;
    uint64_t swap_wseq;                 /* wseq at the last swap */
    uint64_t show_wseq;                 /* ... at the last frame shown (coh_shown: a swap, a display start) */
    uint64_t flipped_presents;
    uint64_t shown;
    int64_t flipped_ns;                 /* the last flip (hle_now_ns) */
    /* the transform unit: program memory and constants, their load points */
    uint32_t pmem[HLE_VSH_MAX_SLOTS][4];
    uint32_t pload, cload;
    uint32_t consts[HLE_VSH_CONSTANTS][4];
    uint32_t xdata[4];                  /* SET_TRANSFORM_DATA: the next state program's v0 */
    /* the last program draw's constant block (constants and current
     * attributes), reused while neither changed and the submission it was
     * tagged for is still the one being gathered */
    uint64_t cgen;                      /* bumped as consts change */
    uint64_t curgen;                    /* ... and as cur does (a block without them stays good) */
    uint64_t ffgen;                     /* bumped as a register ff_consts reads changes */
    uint64_t blk_gen, blk_curgen, blk_ffgen, blk_value;
    uint32_t blk_off;
    bool blk_ok, blk_ff;
    uint8_t blk_lo, blk_hi;             /* a program's block: the constants copied (none: lo > hi) */
    bool blk_cur;                       /* ... and the current values */
    HleVshUse vuse;                     /* what the last program() reads (hle_vsh_uses) */
    bool vuse_ok;
    uint64_t blk_reused;
    uint64_t vb_copied;                 /* vertex ranges copied */
    uint64_t seq_draws;                 /* DRAW_ARRAYS of one run in order, drawn without indices */
    uint64_t bnd_kicks;                 /* submissions closed for a barrier's waiter */
    uint64_t sent[SENT_SLOTS];              /* program hashes the back end has (a set; 0 free) */
    unsigned nsent;
    uint32_t pgen;                          /* bumped by program memory writes */
    /* the draw being gathered: indices, immediate vertices (each the 16
     * attributes' current values as its position's last word came), or an
     * inline array's words */
    bool in_draw;
    uint32_t prim;
    uint32_t dm[12];                    /* debug: the draw's first methods (method << 16 | value) */
    unsigned ndm;
    float cur[ATTRS][4];
    float *imm;
    uint32_t nimm;
    uint32_t *inl;
    uint32_t ninl;
    uint32_t *idx;
    uint32_t nidx, cap;
    /* Draws back to back joined into one (join_*), as strips: the ones
     * ended in idx[0, join_end), JOIN_SEP after each, the one being
     * gathered from join_start; join_pending: one ended and the method
     * after it is the next one's SET_BEGIN_END of join_next; join_mix: not
     * strips alone, idx[0, join_seen) looked at (mix_take) */
    bool join_pending, join_mix;
    uint32_t join_n, join_end, join_start, join_lo, join_hi, join_next, join_seen;
    uint16_t *idx16;
    HleCmdState st;
    bool st_sent;
    uint32_t st_gen;                    /* hle_kelvin_state_gen of st */
    uint32_t vp_key[2];
    uint32_t wc_key[17];                /* the window clip the viewport was sent with */
    uint64_t draws, ff, skipped;
    PbTex *tex;                         /* TEX_SLOTS */
    unsigned ntex;
    uint64_t tex_defs;
} g_pd;

/* a movie's frames (movie_frame) */
#define MOVIE_GAP_NS 250000000ll
#define MOVIE_HOLD_NS 500000000ll           /* a picture in a texture of its own, after the last */
#define MOVIE_VERTS 1024u                   /* vertices run for it a frame, at most */
static bool g_movies;                       /* looked for (atomic) */
static struct {
    bool now;                               /* the frame last shown is a movie's, */
    bool round;                             /* ... whose pictures are written over earlier ones */
    uint32_t run, frame;                    /* the movie's number (the next one's between them), the frame's */
    uint32_t n;                             /* its pictures so far, */
    int64_t last_ns;                        /* ... the last one's arrival */
    PbPic *tex[4];                          /* the draw's textures, by stage (texture) */
    /* the frame so far */
    bool deep, again, yuv;                  /* 3D on it; a picture written over an earlier one; in YUV */
    uint32_t verts;
    struct {
        float area, lo[2], hi[2];
    } part[2];                              /* covered by the movie's pictures, by this frame's */
    bool overlay;                           /* the overlay covers the frame */
    bool overlay_keyed;
} g_mov;

#define R(m) (g_pd.r[(m) >> 2])
static bool coh_managed(const PbObj *o, uint32_t *len);
static void coh_synced(PbObj *o, uint32_t len);
static void coh_forget(const PbObj *o);
static void coh_reset(void);
static uint64_t coh_fill(uint32_t pa, uint32_t len, bool read);
static void coh_adopt(void);
static bool coh_mem_newer(PbObj *o);
static bool coh_take_mem(PbObj *o);
static bool coh_take_rows(PbObj *o, uint32_t max);
static void coh_pages_moved(const PbObj *from, const PbObj *to);
static void coh_take(PbObj *o, uint32_t len);
static void coh_pend_wait(uint32_t pa, uint32_t len);
static void coh_pend_wait_inplace(uint32_t pa, uint32_t len);
static void coh_wait(uint64_t v);
static void frame_behind(uint64_t value);
static uint64_t coh_land(PbObj *o);
static void obj_owns(PbObj *o);
static void coh_serve(void);
static void coh_shown(PbObj *o);
static bool coh_display_over(uint32_t pa, uint32_t len);
static bool coh_len(const PbObj *o, uint32_t *len);
static void vb_drawn_mark(uint32_t pa, uint32_t len);
static void vb_land(uint32_t pa, uint32_t len);
static void movie_pic(PbPic *p);
/* Presents (coh_shown: a swap, a display start), and how many ago a frame
 * buffer still counts as one (a flip chain's take turns) */
static uint64_t g_coh_shows;
#define COH_SHOWN_RECENT 32
/* The linear target a blit's rows go into as they are copied, image and
 * memory both (hle_pbd_copy_begin notes it, hle_pbd_blit uploads them), and
 * which of the two was the newer then */
static struct {
    uint32_t id;
    bool mem_newer, img_newer;
} g_coh_rows;

/* debug.xbased.pbdraws: draws still to log (drawlog), clears with them */
static int g_dlog_left;

/* The decode thread's waits, for the log line (hle_pbd_phase) */
static volatile int g_phase;            /* 0 none, 1 arena space, 2 ring space */

static uint32_t arena(uint32_t len, uint8_t **ptr)
{
    g_phase = 1;
    uint32_t off = hle_draw_arena_alloc(len, ptr);
    g_phase = 0;
    return off;
}

/* A draw's 16-bit indices: the index buffer is bound at the arena's start
 * (firstIndex), so 16 bytes apart will do where 256 wasted ~120 bytes a
 * draw, and back-to-back draws' indices end up contiguous more often (the
 * back end's strip batching). Vertex copies stay 256 apart: their binding
 * offsets then match from draw to draw, which that batching needs. */
static uint32_t arena_idx(uint32_t len, uint8_t **ptr)
{
    g_phase = 1;
    uint32_t off = hle_draw_arena_alloc16(len, ptr);
    g_phase = 0;
    return off;
}

static void *begin(uint16_t op, uint32_t len)
{
    g_phase = 2;
    void *p = hle_fe_begin(op, len);
    g_phase = 0;
    return p;
}

const char *hle_pbd_phase(void)
{
    return g_phase == 1 ? "arena" : g_phase == 2 ? "ring" : NULL;
}

static void vsh_forget(void);

/* The method words ff_consts reads, a bit each (method >> 2): a change to
 * one bumps ffgen, and a fixed-function draw reuses the last block while
 * none moved (emit). */
static uint64_t g_ff_regs[0x2000 / 4 / 64];

static void ff_regs_init(void)
{
    static const uint32_t ranges[][2] = {   /* [first, end) */
        { 0x03A8, 0x03B8 },     /* emission, scene ambient's alpha */
        { 0x043C, 0x0440 },     /* point size */
        { 0x0480, 0x07C0 },     /* modelview, inverse, composite, texture matrices */
        { 0x0840, 0x0940 },     /* texgen planes */
        { 0x09D0, 0x0A60 },     /* fog plane, specular, ambient, viewport offset, point, eye */
        { 0x1000, 0x1400 },     /* lights */
        { 0x1E28, 0x1E40 },     /* back specular */
    };
    memset(g_ff_regs, 0, sizeof(g_ff_regs));
    for (unsigned i = 0; i < ARRAY_SIZE(ranges); i++) {
        for (uint32_t m = ranges[i][0]; m < ranges[i][1]; m += 4) {
            g_ff_regs[m >> 8] |= 1ull << ((m >> 2) & 63);
        }
    }
}

bool hle_pbd_start(void)
{
    /* The draw buffers (indices, immediate vertices, inline words, the
     * texture slots: ~28 MiB) are big fixed ones, made once and kept for the
     * process on purpose; every run starts with them as made (the slots
     * zeroed, the others written before they are read). */
    uint32_t *idx = g_pd.idx, *inl = g_pd.inl;
    uint16_t *idx16 = g_pd.idx16;
    PbTex *tex = g_pd.tex;
    float *imm = g_pd.imm;
    memset(&g_pd, 0, sizeof(g_pd));
    memset(&g_mov, 0, sizeof(g_mov));
    g_mov.run = 1;
    g_pd.start_ns = hle_now_ns();
    ff_regs_init();
    vsh_forget();                           /* program memory starts empty */
    g_pd.next_id = 1;
    g_pd.idx = idx ? idx : g_new(uint32_t, MAX_INDICES);
    g_pd.idx16 = idx16 ? idx16 : g_new(uint16_t, MAX_INDICES * 3 / 2 + 8);
    g_pd.cap = MAX_INDICES;
    g_pd.tex = tex ? tex : g_new0(PbTex, TEX_SLOTS);
    memset(g_pd.tex, 0, sizeof(PbTex) * TEX_SLOTS);
    g_pd.imm = imm ? imm : g_new(float, (size_t)MAX_IMM * ATTRS * 4);
    g_pd.inl = inl ? inl : g_new(uint32_t, MAX_INLINE);
    for (unsigned a = 0; a < ATTRS; a++) {
        g_pd.cur[a][3] = 1.0f;
    }
    if (hle_back_start() != 0) {            /* (the device once a process, the title's part once a run) */
        hle_log("xbased-hle-pb", "no back end: push-buffer mode draws nothing");
        return false;
    }
    hle_disp_present_late(true);
    coh_reset();
    hle_barrier_set_guard_fill(coh_fill);
    g_pd.on = true;
    return true;
}

void hle_pbd_stop(void)
{
    hle_disp_present_late(false);
    hle_barrier_set_guard_fill(NULL);
    hle_barrier_set_stale(0, 0, NULL);
    g_pd.on = false;
}

uint64_t hle_pbd_overlays(void)
{
    return g_pd.overlays;
}

uint64_t hle_pbd_display_repeats(void)
{
    return g_pd.display_repeats;
}

uint64_t hle_pbd_const_reuses(void)
{
    return g_pd.blk_reused;
}

uint64_t hle_pbd_writebacks(void)
{
    return g_pd.writebacks;
}

void hle_pbd_vb_counts(uint64_t *copied, uint64_t *bnd_kicks, uint64_t *unindexed)
{
    *copied = g_pd.vb_copied;
    *bnd_kicks = g_pd.bnd_kicks;
    *unindexed = g_pd.seq_draws;
}

void hle_pbd_counts(uint64_t *clears, uint64_t *swaps, unsigned *objects,
                    uint64_t *rt_uploads)
{
    *rt_uploads = g_pd.rt_uploads;
    *clears = g_pd.clears;
    *swaps = g_pd.swaps + g_pd.pcrtc_presents;
    *objects = g_pd.nobjs;
}

void hle_pbd_draw_counts(uint64_t *draws, uint64_t *ff, uint64_t *skipped, uint64_t *tex_defs)
{
    *draws = g_pd.draws;
    *ff = g_pd.ff;
    *skipped = g_pd.skipped;
    *tex_defs = g_pd.tex_defs;
}

static uint32_t tile_pitch(uint32_t bytes);

/* The display AvSetDisplayMode set (hle_pb_display_mode): as wide as its
 * frame buffer's rows (exactly, or in their tile pitch), and as tall as the
 * modes of that width are (640 / 720: 480 lines, 576 at 50 Hz; 1280: 720;
 * 1920: 1080). False when none was set or the pitch fits no such width;
 * *seq: the modes set so far. */
/* An SD mode's frame buffer is 480 or 576 lines, which its mode word doesn't
 * tell: bit 30 (50 Hz) marks PAL modes whose buffer is 480 lines as well,
 * the encoder scaling it (Dead or Alive 3's 0x58040415, 720 x 480). The
 * height the title draws at (cur), when it is one of them; half of it when
 * that is (a back buffer supersampled 2x down, Hunter's 640 x 960); by the
 * refresh only else. Taken as 576, DOA3's 480-line targets were made 576
 * lines (linear_size), their write-backs ran 96 lines past them into its
 * push buffer, and the FMV hung on its faults. */
static uint32_t sd_height(uint32_t cur, unsigned hz)
{
    if (cur == 480 || cur == 576) {
        return cur;
    }
    if (cur == 960 || cur == 1152) {
        return cur / 2;
    }
    return hz == 50 ? 576 : 480;
}

/* The display scans out the frame's top half, each of its lines twice: an
 * SD mode set with half the frame's pitch. Kung Fu Chaos draws its fights
 * at 640 x 240 in the top of its 640 x 480 back buffers and sets that pitch
 * (1280 bytes for 32-bit pixels); the whole buffer shown, the fight was
 * squeezed into the screen's top half above the menus' leftovers (#331). */
static bool g_disp_half;

/* The display the video mode shows: its width by the frame buffer's pitch,
 * its height the HD modes' or (SD) sd_height of cur, the height the title
 * draws at now. */
static bool mode_size(uint32_t cur, uint32_t *w, uint32_t *h, uint32_t *seq)
{
    static const uint32_t k_w[] = { 640, 720, 1280, 1920 };
    uint32_t pitch, xfmt, mw;
    unsigned hz;
    *seq = hle_pb_display_mode_get(&pitch, &xfmt, &hz, &mw);
    const HleFmtInfo *fi = pitch ? hle_fmt_info(xfmt) : NULL;
    const uint32_t bytes = fi && !(fi->flags & (HLE_FI_DEPTH | HLE_FI_DXT)) ? fi->bpp / 8 : 0;
    g_disp_half = bytes && (mw == 640 || mw == 720) && pitch * 2 == mw * bytes;
    if (g_disp_half) {
        *w = mw;
        *h = sd_height(cur, hz);
        return true;
    }
    /* the mode's own width (its timing's) when its rows hold it: a frame
     * buffer may be wider than the picture. Max Payne's USA disc shows its
     * graphic novel and loading screens in the 640 x 480 480p mode from a
     * 16-bit buffer 768 pixels wide (1536 bytes, 720's tile pitch): by the
     * pitch the display was 720 wide, the 80 columns the picture leaves
     * black on the right (#423) */
    if (bytes && (mw == 640 || mw == 720) && pitch >= mw * bytes) {
        *w = mw;
        *h = sd_height(cur, hz);
        return true;
    }
    for (unsigned i = 0; bytes && i < ARRAY_SIZE(k_w); i++) {
        if (k_w[i] * bytes == pitch || tile_pitch(k_w[i] * bytes) == pitch) {
            *w = k_w[i];
            *h = k_w[i] == 1920 ? 1080 : k_w[i] == 1280 ? 720 : sd_height(cur, hz);
            return true;
        }
    }
    return false;
}

static uint32_t g_mode_seen;            /* the video modes set the display followed */
static bool g_disp_moded;               /* the display is the video mode's size (not a guess) */
/* A savestate's display (hle_pbd_state_set), for the device of the run that
 * loads it: a load starts the core again, and the title doesn't set its
 * video mode again. */
static struct {
    uint32_t w, h;
    bool moded;
} g_saved_disp;
static bool g_restored_display;         /* a savestate loaded: the display set at its first swap */
/* The display is a boot's first target, the video mode not set yet: CreateDevice binds its back
 * buffer before AvSetDisplayMode, and that buffer needn't be the frame's size (linear_size) */
static bool g_disp_guess;

/* The device, at the first render target: the display is that target's
 * size, or the video mode's (mode_sync). */
static void device(uint32_t w, uint32_t h)
{
    if (g_pd.device) {
        return;
    }
    uint32_t mw, mh;
    /* a mode set since a load: its lines as the state's display had them,
     * not guessed from a target bound midway (sd_height) */
    g_disp_moded = mode_size(g_saved_disp.h ? g_saved_disp.h : h, &mw, &mh, &g_mode_seen);
    if (g_disp_moded) {
        w = mw;
        h = mh;
    } else if (g_saved_disp.w && g_saved_disp.h) {
        w = g_saved_disp.w;
        h = g_saved_disp.h;
        g_disp_moded = g_saved_disp.moded;
    }
    if (g_saved_disp.w && g_saved_disp.h) {
        g_restored_display = false;         /* sized by the mode or the state, not a guess */
    }
    g_disp_guess = !g_disp_moded && !(g_saved_disp.w && g_saved_disp.h);
    g_saved_disp.w = g_saved_disp.h = 0;
    HleCmdDevice *c = begin(HLE_OP_DEVICE_CREATE, sizeof(*c));
    c->disp_w = w;
    c->disp_h = h;
    c->present_id = 0;
    hle_fe_commit();
    g_pd.device = true;
    g_pd.disp_w = w;
    g_pd.disp_h = h;
    hle_log("xbased-hle-pb", "device %ux%u", w, h);
}

/* A linear target's size (w x h in, physical): the surface clip bounds only
 * what the passes draw, and titles move it pass by pass (Riddick scissors
 * each light with it). The surface is as wide as its pitch, and a surface
 * as wide as the display (scaled by the antialiasing) as tall as it. Sized
 * by the clip, each clip made another object over the same memory: every
 * one began empty, and Riddick's gameplay drew black, at a few frames a
 * second, one draw per pass. */
/* The NV2A's tile pitches: D3D gives a linear target the smallest that
 * holds its rows (a 720-wide A8R8G8B8 frame buffer, 2880 bytes a row, gets
 * 3072) */
static uint32_t tile_pitch(uint32_t bytes)
{
    static const uint16_t k[] = {
        0x0200, 0x0300, 0x0400, 0x0500, 0x0600, 0x0700, 0x0800, 0x0A00, 0x0C00, 0x0E00,
        0x1000, 0x1400, 0x1800, 0x1C00, 0x2000, 0x2800, 0x3000, 0x3800, 0x4000,
    };
    for (unsigned i = 0; i < ARRAY_SIZE(k); i++) {
        if (k[i] >= bytes) {
            return k[i];
        }
    }
    return 0;
}

static void linear_size(uint32_t pitch, uint32_t xfmt, uint32_t sx, uint32_t sy, uint32_t *w,
                        uint32_t *h)
{
    const HleFmtInfo *fi = hle_fmt_info(xfmt);
    const uint32_t bytes = fi ? fi->bpp / 8 : 0;
    if (!bytes || !pitch) {
        return;
    }
    const uint32_t pw = MIN(pitch / bytes, 4096u);
    if (pw < *w) {
        return;
    }
    /* a display-wide surface in a padded tile pitch: as wide as the
     * display, not the pitch. Sized by its 768-pixel pitch, Midnight Club
     * 3's 720 x 480 frame buffer showed 48 never drawn columns, a black
     * strip at the right (DOA3, NGB too), and its minimap pass (the clip a
     * 128 x 128 window low in it) made a 768 x 451 object of its own, drawn
     * and never shown */
    HLE_RUN_STATIC(int, tilew, -1) /* debug: XBASED_HLE_PB_TILEW=0, the pitch's width (A/B) */
    if (tilew < 0) {
        const char *e = nc_devenv("XBASED_HLE_PB_TILEW");
        tilew = !e || strcmp(e, "0");
    }
    /* As tall as the display only once it's the video mode's (or a savestate's): a guess from the
     * first target bound is a boot's back buffer, and Hunter: The Reckoning - Redeemer's is its
     * 640 x 960 supersampled one. Its two 640 x 480 front buffers, cleared before the mode was set,
     * were taken for 640 x 960, and their first write-back ran 480 rows past each, over the
     * DirectSound voices the title keeps behind them: a NULL pointer at the copyright screen. */
    const uint32_t dh = g_disp_guess ? 0 : g_pd.disp_h;
    const uint32_t dw = g_pd.disp_w * sx;
    if (tilew && dw && sy == 1 && *w <= dw && pw > dw && pitch == tile_pitch(dw * bytes)) {
        *w = dw;
        *h = MAX(*h, dh);
        return;
    }
    /* the same in a 2x2 view: as wide as the display's samples. GTA Vice
     * City in 480p widescreen draws its trails over its 1440 x 480 back
     * buffer (2x, a 1536-pixel pitch) through a 720 x 240 2x2 view of it.
     * Sized by the pitch, the view was a 1536 x 480 object of its own that
     * the scene never reached, and at night the sky came out a solid colour
     * (in PAL, 640 x 480, the pitch has no padding and both are one object) */
    if (tilew && dw && sy > 1 && *w <= dw && pw > dw && pitch == tile_pitch(dw * bytes)) {
        *w = dw;
        *h = MAX(*h, dh);
        return;
    }
    /* an antialiased view whose samples are the display's pixels: the same
     * rows, as wide as the display. Dead or Alive 2 draws its glow sources
     * at 360 x 240 2x2 over the 720 x 480 frame it has just drawn, in the
     * same memory and depth, then blurs that. Sized by the pitch, the view
     * was an object of its own that nothing cleared or filled, and the glow
     * of earlier frames stayed behind the fighters. */
    if (tilew && g_pd.disp_w && sx > 1 && *w <= g_pd.disp_w && pw > g_pd.disp_w &&
        pitch == tile_pitch(g_pd.disp_w * bytes)) {
        *w = g_pd.disp_w;
        *h = MAX(*h, dh);
        return;
    }
    /* not with vertical antialiasing: a 2x2 view of a display-wide surface
     * covers its rows in half the lines (Forza draws 640 x 240 2x2 into its
     * 1280 x 480 scene target, which a texture then samples) */
    if (g_pd.disp_w && pw == g_pd.disp_w * sx && sy == 1) {
        *h = MAX(*h, dh);
    }
    *w = pw;
}

static void obj_edges_set(PbObj *o);

/* After a savestate's load (hle_pbd_restored): a linear colour target made
 * before this many swaps takes its pixels from guest memory, where the save
 * wrote what the GPU had drawn (hle_pbd_park); made later, it is new. */
static uint64_t g_restored_until;
static int64_t g_restored_ns;           /* when it was loaded */

static void restored_pixels(PbObj *o)
{
    const HleFmtInfo *fi = hle_fmt_info(o->d.xfmt);
    if (g_pd.swaps >= g_restored_until || !fi || (fi->flags & (HLE_FI_DEPTH | HLE_FI_DXT))) {
        return;
    }
    const HleRect r = { 0, 0, (int32_t)o->d.w, (int32_t)o->d.h };
    const int32_t pt[1][2] = { { 0, 0 } };
    hle_res_upload(o->id, o->d.pa, o->d.pitch, 1, &r, pt);
    o->written = ++g_pd.wseq;
    uint32_t len;
    if (coh_managed(o, &len)) {
        coh_synced(o, len);
    }
}

/* A target of few pixels: room of its own in the table (MAX_SMALL_OBJS) */
static bool small_target(const HleSurfDesc *d)
{
    return (uint64_t)d->w * d->h <= SMALL_PIXELS;
}

/* The slot a new object takes once all of its kind are used (small ones, or
 * the rest; any's if its kind has none to give): the one bound longest ago
 * (never bound first), and never one still in use: the bound targets, the
 * one shown, a cube or its faces (views into it), a z-read's source, the
 * one just made (a bind makes its colour target, then its depth one), one
 * over [keep_lo, keep_hi) (a cube's or mipmaps' targets, about to make one).
 * NULL if every one is. */
static PbObj *evict_slot(uint32_t keep_lo, uint32_t keep_hi, bool small)
{
    PbObj *best = NULL;
    bool best_kind = false;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *o = &g_pd.objs[i];
        bool busy = o->id == g_pd.rt || o->id == g_pd.ds || o->id == g_pd.shown_id ||
                    o->id == g_pd.made || o->owner || o->d.parent || (o->d.pa >= keep_lo && o->d.pa < keep_hi);
        for (unsigned j = 0; j < g_pd.nzr && !busy; j++) {
            busy = g_pd.zr[j].src == o->id;
        }
        const bool kind = small_target(&o->d) == small;
        if (!busy && (!best || kind > best_kind || (kind == best_kind && o->bound < best->bound))) {
            best = o;
            best_kind = kind;
        }
    }
    return best;
}

/* o's slot goes to another target: what its image alone has goes to its
 * memory first (Thrillville's thumbnails fill the table, and a block its
 * heap had moved as an image lost its bytes with the slot, #651) */
static void slot_give(PbObj *o)
{
    const uint64_t v = coh_land(o);
    if (v) {
        coh_wait(v);
        coh_adopt();
        HLE_RUN_STATIC(unsigned, s_logged, 0)
        if (s_logged++ < 8) {
            hle_log("xbased-hle-pb", "surface %u (%08x %ux%u): its image into memory, its slot goes to another "
                    "target (first 8 logged)", o->id, o->d.pa, o->d.w, o->d.h);
        }
    }
    coh_forget(o);
}

/* Whether a new object takes a free slot: the targets of their own of its
 * kind (small or not; not a cube's or mipmaps' own objects, nor their views)
 * under their limit, and the table not full. Else one goes (evict_slot). */
static bool obj_room(bool small)
{
    if (g_pd.nobjs < MAX_OBJS) {
        return true;
    }
    if (g_pd.nobjs >= MAX_ALL_OBJS) {
        return false;
    }
    unsigned n = 0;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        const PbObj *o = &g_pd.objs[i];
        n += !o->owner && !o->d.parent && small_target(&o->d) == small;
    }
    return n < (small ? MAX_SMALL_OBJS : MAX_OBJS);
}

/* The colour targets a filter's taps read (obj_native): at guest resolution
 * when made again (evicted, a savestate's load), not scaled for a frame
 * first. */
#define NATIVE_KEYS 64
static struct {
    uint32_t pa, xfmt, pitch, w, h;
} g_native[NATIVE_KEYS];
static unsigned g_nnative;

static bool native_key(const HleSurfDesc *d)
{
    for (unsigned i = 0; i < g_nnative; i++) {
        if (g_native[i].pa == d->pa && g_native[i].xfmt == d->xfmt && g_native[i].pitch == d->pitch &&
            g_native[i].w == d->w && g_native[i].h == d->h) {
            return true;
        }
    }
    return false;
}

static void native_key_add(const HleSurfDesc *d)
{
    if (g_nnative < NATIVE_KEYS && !native_key(d)) {
        g_native[g_nnative].pa = d->pa;
        g_native[g_nnative].xfmt = d->xfmt;
        g_native[g_nnative].pitch = d->pitch;
        g_native[g_nnative].w = d->w;
        g_native[g_nnative].h = d->h;
        g_nnative++;
    }
}

/* A linear colour target that is another one's bytes read in another format:
 * the same memory, rows and row length, a texel of another size. Its image
 * gets the other's only through the memory, at guest resolution, each texel
 * copied over its whole block when scaled, and filtered there the blocks
 * stayed: Group S Challenge renders its track's shadow map through a 256 x
 * 512 R5G6B5 target and samples the same bytes as a 512 x 512 L8 texture,
 * and its trees' shadows lay on the road as squares a texel wide, where the
 * console's filtering blends them (#462). Such a view is at guest
 * resolution from its start, as the console has it, and when made again
 * (g_native). */
static const PbObj *byte_twin(const PbObj *o)
{
    const HleFmtInfo *fi = o->d.pitch && !o->owner && !o->d.parent ? hle_fmt_info(o->d.xfmt) : NULL;
    if (!fi || (fi->flags & (HLE_FI_DEPTH | HLE_FI_DXT)) || !fi->bpp) {
        return NULL;
    }
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        const PbObj *t = &g_pd.objs[i];
        const HleFmtInfo *ti = t != o && !t->owner && !t->d.parent && t->d.pa == o->d.pa &&
                               t->d.pitch == o->d.pitch && t->d.h == o->d.h ? hle_fmt_info(t->d.xfmt) : NULL;
        if (ti && !(ti->flags & (HLE_FI_DEPTH | HLE_FI_DXT)) && ti->bpp && ti->bpp != fi->bpp &&
            (uint64_t)t->d.w * ti->bpp == (uint64_t)o->d.w * fi->bpp) {
            return t;
        }
    }
    return NULL;
}

static void obj_rescale(PbObj *o, bool native);

/* A target the size of the display or a multiple of it on both axes (a back
 * buffer, a supersampled one): never made a view at guest resolution. A
 * shadow map as large (Group S Challenge's trees', 1024 x 1024) is not one. */
static bool frame_shaped(const PbObj *o)
{
    return g_pd.disp_w && g_pd.disp_h && o->d.w % g_pd.disp_w == 0 && o->d.h % g_pd.disp_h == 0;
}

/* A target made over the memory of a cube's face after the cube (its own
 * layout: cube_of_targets made views of the targets there then) is one more
 * view of that face, as they are: what it renders is what the cube samples.
 * Need for Speed Underground and Project Gotham Racing clear their cars'
 * reflection cube each frame through linear targets and draw its faces
 * swizzled, in the races only: made in the menus, where the faces are
 * cleared and never drawn, the cube had linear views alone, and the race
 * drew its faces into swizzled targets of their own, the cube black and the
 * cars without reflections (#388, #166; started in a race, or in PGR's
 * attract demo, the same cars reflected the street). */
static const HleSurfDesc *object_desc(uint32_t id);

static void cube_face_join(PbObj *o)
{
    const HleFmtInfo *fi = hle_fmt_info(o->d.xfmt);
    if (!fi || (fi->flags & (HLE_FI_DEPTH | HLE_FI_DXT)) || o->d.w != o->d.h) {
        return;
    }
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        const PbObj *v = &g_pd.objs[i];
        const HleFmtInfo *vi = v != o && v->d.parent && v->d.pa == o->d.pa && v->d.w == o->d.w &&
                               v->d.h == o->d.h ? hle_fmt_info(v->d.xfmt) : NULL;
        const HleSurfDesc *c = vi && vi->bpp == fi->bpp ? object_desc(v->d.parent) : NULL;
        if (c && c->faces == 6) {
            o->d.parent = v->d.parent;
            o->d.face = v->d.face;
            HLE_RUN_STATIC(unsigned, s_logged, 0)
            if (s_logged++ < 16) {
                hle_log("xbased-hle-pb", "surface %u (%08x format %02x): a view of face %u of cube %u (first 16 "
                        "logged)", o->id, o->d.pa, o->d.xfmt, o->d.face, o->d.parent);
            }
            return;
        }
    }
}

static bool rt_cpu_upload(uint32_t id, bool used);

/* A new target's memory takes its pages' dirty bits (the CPU's writes from
 * then on, object()): the bound colour target over some of that memory
 * takes the CPU's writes there into its image first. The decoder meets the
 * new target before the bound one's unbind, whose writeback looks for those
 * writes by the same bits (rt_cpu_upload): finding none, it put its older
 * image over them. Tony Hawk's American Wasteland draws a graffiti tag into
 * a 64 x 64 target from its own heap, frees it and draws the next tag into
 * one allocated over the same memory: the first tag's writeback landed over
 * the new block's header, and the free took a pixel for its offset (an
 * access violation on the first loading screen, #504). */
static void rt_mem_taken(uint32_t pa, uint32_t len)
{
    const PbObj *b = g_pd.rt_obj;
    if (b && b->d.pitch && b->d.pa == pa && b->d.pitch * b->d.h == len) {
        return;                             /* (the same memory: the bound one again) */
    }
    if (b && b->d.pitch && b->d.pa < pa + len && pa < b->d.pa + b->d.pitch * b->d.h) {
        rt_cpu_upload(b->id, false);
    }
}

/* o bound with alpha for the first time, an X8R8G8B8 target till now: an
 * A8R8G8B8 one from here on, its image the same (vk/surf.c hle_surf_define) */
static uint32_t object_as(PbObj *o, uint32_t xfmt)
{
    if (o->d.xfmt != xfmt && xfmt == hle_xfmt_alpha(xfmt)) {
        o->d.xfmt = xfmt;
        HleCmdObj *c = begin(HLE_OP_OBJ_CREATE, sizeof(*c));
        c->s = o->d;
        hle_fe_commit();
    }
    return o->id;
}

/* The object for a surface (memory, format, pitch, size), made the first
 * time; 0 if none can be. A linear surface's height is only what its clip
 * reaches (the NV2A has none): a view of the top rows of one already made,
 * same memory, format, pitch and width, is that one, the tallest (its
 * pixels are the same bytes). DOA2 Ultimate draws its character select's
 * model into a 606 x 232 window of its back buffer: an object 311 rows high
 * of its own, drawn and never shown, the model missing. The width stays
 * part of the identity: it comes from the pitch or the display (linear_size),
 * and DOA2's supersampled 1440-wide fight buffer in the same 1536-pixel
 * pitch, shown as the wider one, had 96 never drawn columns. One bound with
 * alpha and without is one object too (hle_xfmt_alpha): Legacy of Kain:
 * Defiance draws its scene into its A8R8G8B8 back buffer and, while a weapon
 * swings, its blood, its snow and the air the blade bends through an
 * X8R8G8B8 view of it. In an image of its own, that view never got the
 * scene: the effects of every frame piled up on an old one (#832). */
static uint32_t object(uint32_t pa, uint32_t xfmt, uint32_t pitch, uint32_t w, uint32_t h)
{
    PbObj *best = NULL;
    uint64_t best_area = 0;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        const HleSurfDesc *d = &g_pd.objs[i].d;
        if (d->pa != pa || hle_xfmt_alpha(d->xfmt) != hle_xfmt_alpha(xfmt) || d->pitch != pitch ||
            g_pd.objs[i].owner) {
            continue;
        }
        if (d->w == w && d->h == h && !pitch) {
            return object_as(&g_pd.objs[i], xfmt);
        }
        const uint64_t area = (uint64_t)d->w * d->h;
        if (pitch && d->w == w && d->h >= h && area > best_area) {
            best = &g_pd.objs[i];
            best_area = area;
        }
    }
    if (best) {
        return object_as(best, xfmt);
    }
    PbObj *o;
    const bool small = small_target(&(HleSurfDesc){ .w = w, .h = h });
    if (obj_room(small)) {
        o = &g_pd.objs[g_pd.nobjs++];
    } else {
        o = evict_slot(0, 0, small);
        if (!o) {
            HLE_RUN_STATIC(unsigned, s_full, 0)
            if (s_full++ < 8) {
                hle_log("xbased-hle-pb", "surface %08x: all %u objects in use (first 8 logged)", pa, g_pd.nobjs);
            }
            return 0;
        }
        slot_give(o);
        HleCmdObjDestroy *x = begin(HLE_OP_OBJ_DESTROY, sizeof(*x));
        x->after = 0;
        x->id = o->id;
        hle_fe_commit();
    }
    memset(o, 0, sizeof(*o));
    o->id = g_pd.next_id++;
    g_pd.made = o->id;
    o->d.id = o->id;
    o->d.xfmt = xfmt;
    o->d.w = w;
    o->d.h = h;
    o->d.pa = pa;
    o->d.pitch = pitch;
    o->d.levels = 1;
    o->d.faces = 1;
    cube_face_join(o);
    o->d.native = native_key(&o->d);
    obj_owns(o);
    uint32_t olen;
    o->display = coh_len(o, &olen) && coh_display_over(pa, olen);  /* a frame buffer's memory */
    o->shown_seq = o->display ? g_coh_shows : 0;
    PbObj *twin = !o->display && !frame_shaped(o) ? (PbObj *)byte_twin(o) : NULL;
    if (twin && !twin->display && !frame_shaped(twin)) {
        /* both at guest resolution: their bytes go from one image to the
         * other as they are (rt_first_write) */
        if (!o->d.native) {
            o->d.native = true;
            native_key_add(&o->d);
            HLE_RUN_STATIC(unsigned, s_twins, 0)
            if (s_twins++ < 8) {
                hle_log("xbased-hle-pb", "surface %u (%08x %ux%u fmt %02x): surface %u's bytes (%ux%u fmt %02x), "
                        "at guest resolution", o->id, pa, w, h, xfmt, twin->id, twin->d.w, twin->d.h, twin->d.xfmt);
            }
        }
        if (!twin->d.native && twin != g_pd.rt_obj) {
            obj_rescale(twin, true);
            native_key_add(&twin->d);
        }
    }
    HleCmdObj *c = begin(HLE_OP_OBJ_CREATE, sizeof(*c));
    c->s = o->d;
    hle_fe_commit();
    if (pitch) {
        rt_mem_taken(pa, pitch * h);
        hle_mem_written(pa, pitch * h);     /* CPU writes from now on (rt_cpu_sync) */
        obj_edges_set(o);
        restored_pixels(o);
    }
    HLE_RUN_STATIC(unsigned, s_logged, 0)
    if (s_logged++ < 96) {
        hle_log("xbased-hle-pb", "surface %u: %08x format %02x %ux%u pitch %u", o->id, pa, xfmt, w, h,
                pitch);
    }
    return o->id;
}

/* object() for a linear target whose swizzled twin (alt: that format) may
 * already have an object over the same memory and size: that one. D3D
 * clears a swizzled target through a linear view of its memory (a fill is
 * the same in either order): Conker's 256 x 256 bloom target was never
 * cleared, and the pixels its bright pass alpha-tests away kept every
 * earlier frame's glow. Only that way round. A texture over the object
 * addresses it as its own format says, linear by texel and swizzled
 * normalized, not as the object is laid out (vk/draw.c stage_slot): Fable
 * blurs a silhouette drawn through the linear view with a linear texture,
 * and Conker's character shadows are swizzled textures (by texel, they
 * read one white corner). */
static uint32_t object_view(uint32_t pa, uint32_t xfmt, uint32_t alt, uint32_t pitch, uint32_t w,
                            uint32_t h)
{
    for (unsigned i = 0; alt && i < g_pd.nobjs; i++) {
        const HleSurfDesc *d = &g_pd.objs[i].d;
        if (d->pa == pa && d->xfmt == alt && d->w == w && d->h == h) {
            return g_pd.objs[i].id;
        }
    }
    return object(pa, xfmt, pitch, w, h);
}

static const HleSurfDesc *object_desc(uint32_t id);

static PbObj *obj_of(uint32_t id)
{
    for (unsigned i = 0; id && i < g_pd.nobjs; i++) {
        if (g_pd.objs[i].id == id) {
            return &g_pd.objs[i];
        }
    }
    return NULL;
}

static uint64_t span_hash(uint32_t pa, uint32_t len);

/* The bound depth target was (or may have been) written: its written, as a
 * colour target's at its draws (zread: the memory's last writer). */
static void ds_written(void)
{
    if (!g_pd.ds) {
        return;
    }
    if (!g_pd.ds_obj || g_pd.ds_obj->id != g_pd.ds) {
        g_pd.ds_obj = obj_of(g_pd.ds);  /* its slot was reused */
    }
    if (g_pd.ds_obj) {
        g_pd.ds_obj->written = ++g_pd.wseq;
        vb_drawn_mark(g_pd.ds_obj->d.pa, g_pd.ds_obj->d.w * 4 * g_pd.ds_obj->d.h);
    }
}
static bool edge_dirty(uint32_t page);

/* A linear target's memory rarely starts and ends on a page: its first and
 * last page hold other data too. Judged by those pages' dirty bits alone, a
 * CPU write to that data counted as a write to the target, and its rows
 * were uploaded from memory, which holds no pixels the GPU drew (the NV2A's
 * targets live in images here): Midnight Club 3's 384 x 240 glow target
 * shares its pages with data the CPU writes every frame, and when such a
 * write fell between the glow passes and the pass that adds the glow over
 * the scene, the scene was replaced by the memory's stale white for a frame
 * (sporadic white flashes, the HUD drawn over them). As textures do
 * (tex_written): the pages wholly inside the target count by their dirty
 * bits, the first and last by the target's own bytes on them against their
 * hashes at the last sync. */
static void span_edges_set(uint32_t lo, uint32_t len, uint64_t h[2])
{
    const uint32_t hi = lo + len, p0 = lo & ~4095u, pl = (hi - 1) & ~4095u;
    h[0] = span_hash(lo, MIN(hi, p0 + 4096) - lo);
    h[1] = pl != p0 ? span_hash(pl, hi - pl) : 0;
}

static bool span_written(uint32_t lo, uint32_t len, const uint64_t h[2])
{
    const uint32_t hi = lo + len, p0 = lo & ~4095u, pl = (hi - 1) & ~4095u;
    HLE_RUN_STATIC(int, whole, -1) /* debug: XBASED_HLE_PB_RTEDGE=0, every page by its bit (A/B) */
    if (whole < 0) {
        const char *e = nc_devenv("XBASED_HLE_PB_RTEDGE");
        whole = e && !strcmp(e, "0");
    }
    if (whole) {
        return hle_mem_written(lo, len);
    }
    const bool mid = pl > p0 + 4096 && hle_mem_written(p0 + 4096, pl - p0 - 4096);
    const bool first = edge_dirty(p0) && span_hash(lo, MIN(hi, p0 + 4096) - lo) != h[0];
    const bool last = pl != p0 && edge_dirty(pl) && span_hash(pl, hi - pl) != h[1];
    return mid || first || last;
}

static void obj_edges_set(PbObj *o)
{
    span_edges_set(o->d.pa, o->d.pitch * o->d.h, o->edge_hash);
}

/* A texture was defined from [pa, pa + len): the memory holds the title's
 * data there, newer than the images of the colour targets over it drawn
 * before (memory D3D reused). Those images are superseded until drawn
 * again: no writeback (savestate, kept memory, front buffer) puts them over
 * the data. The memory's dirty bits can't tell: the definition consumes
 * them. Conker
 * draws a 640 x 480 target at boot and later loads its menu's textures into
 * that memory; a savestate wrote the old image back over them, and after a
 * load the save screen's frame and pages sampled it as DXT1 (rainbow). */
static void mem_supersedes(uint32_t pa, uint32_t len)
{
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *o = &g_pd.objs[i];
        const HleFmtInfo *fi = o->id && !o->owner ? hle_fmt_info(o->d.xfmt) : NULL;
        if (!fi || (fi->flags & HLE_FI_DEPTH) || o->written <= o->mem_seq) {
            continue;
        }
        const uint32_t olen = o->d.pitch ? o->d.pitch * o->d.h : o->d.w * o->d.h * (fi->bpp / 8);
        if (o->d.pa < pa + len && o->d.pa + olen > pa) {
            o->mem_seq = g_pd.wseq;
        }
    }
}

static bool obj_superseded(const PbObj *o)
{
    return o->mem_seq && o->written <= o->mem_seq;
}

/* The bytes of o's memory */
static uint32_t obj_bytes(const PbObj *o)
{
    const HleFmtInfo *fi = hle_fmt_info(o->d.xfmt);
    return o->d.pitch ? o->d.pitch * o->d.h : fi ? o->d.w * o->d.h * (fi->bpp / 8) : 0;
}

/* o's memory is its own as of now (made, or named as the colour target or a
 * copy's destination).
 * The start of its memory freed since, the memory is a new block's, which
 * may be shorter: the rows the GPU draws are counted again from its next
 * draw, clear or copy (obj_gpu_rows), and its image from before lands
 * nowhere till then. Top Spin draws 480 rows into a display-wide target and
 * later, at the same address, 240 into a block of 240 rows with its heap
 * right after them; counted as 480, the image's other 240 rows landed over
 * the heap (#486). Frees of other blocks inside the object (Tomb Raider:
 * Legend's heap after its 448 rows) leave it as it is. */
static void obj_owns(PbObj *o)
{
    const uint32_t head = hle_barrier_frees(o->d.pa, 1);
    if (head != o->frees_head && o->gpu_rows) {
        HLE_RUN_STATIC(unsigned, s_logged, 0)
        if (s_logged++ < 4) {
            hle_log("xbased-hle-pb", "target %u (%08x %ux%u): named again over a freed block: its rows drawn "
                    "counted from its next draw", o->id, o->d.pa, o->d.w, o->d.h);
        }
        o->rows_anew = true;
        o->cpu_between = false;
        o->cpu_mid = 0;
    }
    o->frees_head = head;
    const uint32_t frees = hle_barrier_frees(o->d.pa, obj_bytes(o));
    o->inner = o->inner && frees == o->frees;   /* (a free takes the marks) */
    o->frees = frees;
}

/* The title freed o's memory since: it is another owner's, and nothing of
 * o's image goes into it. The decoder runs behind the title, which may let
 * a target go before the decoder reaches its unbind (D3D's release waits
 * for the target's last draw, not for what follows it in the push buffer):
 * Top Spin draws a player's name into a 112 x 23 target, saves it and frees
 * it as a career starts; the writeback at the unbind put the name over the
 * heap's new pages. */
static bool obj_freed(const PbObj *o)
{
    if (hle_barrier_frees(o->d.pa, obj_bytes(o)) == o->frees) {
        return false;
    }
    HLE_RUN_STATIC(unsigned, s_logged, 0)
    if (s_logged < 8) {
        s_logged++;
        hle_log("xbased-hle-pb", "surface %u (%08x %ux%u): its memory was freed since it was bound, its "
                "image stays out of it (first 8 logged)", o->id, o->d.pa, o->d.w, o->d.h);
    }
    return true;
}

/* A depth buffer's inner pages' writes reported (its first and last may be
 * shared with other data; 0 for two pages or less) */
static uint64_t z_inner_sum(const PbObj *o)
{
    const uint32_t len = obj_bytes(o);
    if (!len || (o->d.pa >> 12) + 2 > (o->d.pa + len - 1) >> 12) {
        return 0;
    }
    uint32_t w0, wl;
    const uint64_t sum = hle_mem_wseq_sum(o->d.pa, len, &w0, &wl, NULL);
    return sum - w0 - wl;
}

/* A depth buffer vertex arrays read is bound: its pages cleaned (a CPU write
 * to them is reported from now) and their count taken (vb_land_depth) */
static void z_snap(PbObj *o)
{
    const uint32_t len = obj_bytes(o);
    if (len) {
        (void)hle_mem_written(o->d.pa, len);
    }
    o->z_sum = z_inner_sum(o);
    o->z_sum_ok = true;
}

/* A landing of o's image was queued: freed meanwhile (the count is read
 * after the queueing, the free counts before it drops the queued ones, so
 * one of the two sees the other), it is dropped. */
static void obj_landing_queued(const PbObj *o)
{
    if (obj_freed(o)) {
        hle_tl_land_freed(o->d.pa, obj_bytes(o));
    }
}

/* The GPU wrote o's rows up to end (from its start): a draw or clear within
 * the surface clip, a copy's rectangle. */
static void obj_gpu_rows(PbObj *o, uint64_t end)
{
    const uint32_t r = (uint32_t)MIN(end, (uint64_t)o->d.h);
    o->gpu_rows = o->rows_anew ? r : MAX(o->gpu_rows, r);
    o->rows_anew = false;
}

/* The bound colour target's rows a draw or clear can reach: the surface
 * clip's (the NV2A writes nothing past it) from where the view starts in
 * the object, which a display-wide surface makes as tall as the display
 * (linear_size) */
static void rt_gpu_rows(PbObj *o)
{
    if (!o->d.pitch) {
        o->gpu_rows = o->d.h;           /* (swizzled: the whole, its block's size fixed: lands again) */
        o->rows_anew = false;
        return;
    }
    const uint32_t cpa = R(NV097_SET_SURFACE_COLOR_OFFSET) & 0x0FFFFFFFu, v = R(NV097_SET_SURFACE_CLIP_VERTICAL);
    const uint64_t at = cpa >= o->d.pa ? (cpa - o->d.pa) / o->d.pitch : 0;
    obj_gpu_rows(o, at + ((uint64_t)(v & 0xFFFF) + (v >> 16)) * g_pd.aa_y);
}

/* The bytes of o's image a writeback lands: the rows the GPU wrote, not
 * the rows the object has. Tomb Raider: Legend's front buffer is 640 x 448
 * (its surface clip and clears), a 640 x 480 object as wide as the display,
 * its heap right after the 448 rows: the image's 32 rows past them, never
 * drawn, landed over the heap at the CPU's first write to the front buffer,
 * a free block's links zeroed, and its allocator followed a NULL link (on
 * the boot that formats its cache partition, #376). None known (written
 * only by uploads of its memory): all of them, as before. */
static uint32_t land_rows(const PbObj *o)
{
    return o->gpu_rows ? MIN(o->gpu_rows, o->d.h) : o->d.h;
}

/* debug: XBASED_HLE_PB_RTLOG=1 logs the CPU's writes into targets, with the
 * swaps and display starts around them */
static bool rtlog_on(void)
{
    HLE_RUN_STATIC(int, on, -1)
    if (on < 0) {
        on = nc_devenv("XBASED_HLE_PB_RTLOG") != NULL;
    }
    return on || g_dlog_left > 0;       /* and among the draw log's draws (debug.xbased.pbdraws) */
}

/* The frames so far: swaps, and display starts for a title that flips
 * without one */
static uint64_t pd_frames(void)
{
    return g_pd.swaps + g_pd.pcrtc_presents;
}

#define CPU_USED_FRAMES 60                  /* frames without the CPU's writes: cpu_used_expire */

/* Rows [y0, y1) of target id's memory into its image; used: as
 * rt_cpu_upload's. */
static void rt_upload_rows(PbObj *o, uint32_t id, bool used, uint32_t y0, uint32_t y1)
{
    obj_edges_set(o);
    const HleRect r = { 0, (int32_t)y0, (int32_t)o->d.w, (int32_t)y1 };
    const int32_t pt[1][2] = { { 0, (int32_t)y0 } };
    hle_res_upload(id, o->d.pa, o->d.pitch, 1, &r, pt);
    const bool whole = o->mem_whole == o->written || (!y0 && y1 >= land_rows(o));
    o->written = o->mem_rows = ++g_pd.wseq;
    if (whole) {
        o->mem_whole = o->written;
    }
    if (used) {
        o->cpu_used = true;
        o->cpu_frame = pd_frames();
    }
    g_pd.rt_uploads++;
    if (rtlog_on()) {
        hle_log("xbased-hle-pb", "rt upload %u: %08x %ux%u pitch %u fmt %02x rows %u-%u swap %llu", id,
                o->d.pa, o->d.w, o->d.h, o->d.pitch, o->d.xfmt, y0, y1, (unsigned long long)g_pd.swaps);
    }
}

/* Target id's memory into its image, whatever was written */
static void rt_upload(PbObj *o, uint32_t id, bool used)
{
    rt_upload_rows(o, id, used, 0, o->d.h);
}

/* The rows of target o's memory the CPU wrote since its image last took it,
 * by span_written's rules (the pages wholly inside it by their dirty bits,
 * its first and last by its own bytes there); false: none. take: those
 * pages' dirty bits go with them, each page's only where it was seen
 * written. Taken from all of it after the look, the bit of a page the CPU
 * wrote between the two went unseen, its rows not in the image; the only
 * one, all of the memory went into it, older than what the GPU had drawn.
 * Tomb Raider: Legend writes data of its own below a back buffer's picture
 * all the time: every few seconds one of its writes fell there, and the
 * picture of three frames before was on screen for one, the new one's glow
 * over it (white flashes). */
static bool obj_cpu_rows(const PbObj *o, HleRowRuns *r, bool take)
{
    const uint32_t lo = o->d.pa, hi = lo + o->d.pitch * o->d.h, p0 = lo & ~4095u, pl = (hi - 1) & ~4095u;
    uint32_t seen = 0;                          /* the bytes of the inner pages seen written up to p */
    *r = (HleRowRuns){ .pitch = o->d.pitch, .h = o->d.h };
    for (uint32_t p = p0;; p += 4096) {
        const uint32_t s0 = MAX(lo, p), s1 = MIN(hi, p + 4096);
        const bool edge = p == p0 || p == pl;
        const bool d = edge_dirty(p) && (!edge || span_hash(s0, s1 - s0) != o->edge_hash[p != p0]);
        if (d && !edge) {
            seen += 4096;
        } else if (seen) {
            if (take) {
                (void)hle_mem_written(p - seen, seen);
            }
            seen = 0;
        }
        if (d) {
            hle_row_runs_add(r, s0 - lo, s1 - lo);
        }
        if (p == pl) {
            break;
        }
    }
    return r->n != 0;
}

/* The CPU wrote render target id's memory since it was last looked at (a
 * movie frame copied into the frame buffer: Riddick's Bink): its rows go
 * into the image before the GPU draws on it or shows it. True if they did.
 * used: the target counts as one the CPU uses (writeback at each unbind).
 * Not a target the coherence keeps (coh_managed: its memory newer, by its
 * pages' write counts, is uploaded at its next draw, coh_first_write); a
 * copy queued into its memory lands first. */
static bool rt_cpu_upload(uint32_t id, bool used)
{
    PbObj *o = obj_of(id);
    uint32_t len;
    if (!o || !o->d.pitch || coh_managed(o, &len)) {
        return false;
    }
    coh_pend_wait(o->d.pa, o->d.pitch * o->d.h);
    /* only the rows the CPU wrote: the rest of the memory is older than the
     * image (the GPU draws in the image; a writeback lands later, or not at
     * all past the rows it drew). Tomb Raider: Legend keeps data of its own
     * in the rows below the 448 it draws of each 640 x 480 back buffer and
     * writes there every frame; the whole memory uploaded over the frame
     * just drawn showed an old one for a frame (flashes while playing) */
    HleRowRuns r;
    if (!obj_cpu_rows(o, &r, true)) {
        return false;
    }
    /* rows the GPU drew in this frame, written over memory without them
     * (a pass between the GPU's: emit) */
    if (used && o->gpu_drawn > g_pd.show_wseq && r.run[0].y0 < land_rows(o)) {
        o->cpu_mid = g_pd.wseq;
    }
    for (unsigned i = 0; i < r.n; i++) {
        rt_upload_rows(o, id, used, r.run[i].y0, r.run[i].y1);
    }
    movie_pic(&o->pic);
    o->pic_rows = r.run[r.n - 1].y1 - r.run[0].y0;
    return true;
}

static bool rt_cpu_sync(uint32_t id)
{
    return rt_cpu_upload(id, true);
}

#define WRITEBACK_MAX 16384u                /* bytes: a small target goes back to memory */

/* A writeback of the old paths' (writeback, writeback_range) counts as a
 * write to its memory when it lands (the GPU writes guest RAM in place, no
 * host write reports it): a target the coherence keeps over the same memory
 * (a twin) has its memory newer then */
#define WB_NOTES 256                        /* (the timeline holds no more) */
static struct {
    uint32_t pa, len;
    uint64_t v;
} g_wbn[WB_NOTES];
static uint32_t g_wbn_next;

static void wb_landed(uint32_t token, bool landed)
{
    if (landed) {
        hle_mem_host_wrote(g_wbn[token % WB_NOTES].pa, g_wbn[token % WB_NOTES].len);
    }
}

static void wb_note(uint32_t pa, uint32_t len, uint64_t v)
{
    const uint32_t k = g_wbn_next++ % WB_NOTES;
    g_wbn[k].pa = pa;
    g_wbn[k].len = len;
    g_wbn[k].v = v;
    hle_tl_land_note(v, wb_landed, k);
}

/* The decoder about to read [pa, pa + len) on the CPU: the writebacks queued
 * into it land first */
static void wb_wait(uint32_t pa, uint32_t len)
{
    uint64_t v = 0;
    for (unsigned k = 0; k < WB_NOTES; k++) {
        if (g_wbn[k].pa < pa + len && g_wbn[k].pa + g_wbn[k].len > pa) {
            v = MAX(v, g_wbn[k].v);
        }
    }
    if (v > hle_tl_completed()) {
        coh_wait(v);
    }
}

/* A small linear colour target the frame moves off goes back into guest
 * memory with the next submission (the NV2A renders into memory, and a
 * title may read a target's texels without a lock once its fence passes):
 * Forza averages its scene into an 80 x 30 L8 target and reads it on the
 * CPU for its exposure; reading what was there, it drew its races far too
 * bright. A CPU access to the memory waits for the copy (the barrier).
 *
 * A target the CPU wrote goes back too, whatever its size: a title that
 * uses a target's memory from the CPU may read it as well. Splinter Cell
 * Chaos Theory reads its loading picture's TGA pixels into a frame buffer
 * and, leaving the loading screen, copies its front buffer into the texture
 * it fades the menu in from; the memory still held the TGA's bytes, and four
 * small upside-down copies of the picture faded in across the top of the
 * screen. XBASED_HLE_PB_CPUWB=0: small targets only (A/B). */
static void writeback_reads(uint32_t id, bool reads);

static void writeback(uint32_t id)
{
    writeback_reads(id, false);
}

/* reads: the guest's reads wait for the landing too (hle_pbd_fence), not
 * only its stores (the barrier) */
static void writeback_reads(uint32_t id, bool reads)
{
    HLE_RUN_STATIC(int, cpu_wb, -1)
    if (cpu_wb < 0) {
        const char *e = nc_devenv("XBASED_HLE_PB_CPUWB");
        cpu_wb = !(e && !strcmp(e, "0"));
    }
    const HleSurfDesc *d = id ? object_desc(id) : NULL;
    const HleFmtInfo *fi = d ? hle_fmt_info(d->xfmt) : NULL;
    PbObj *o = d ? obj_of(id) : NULL;
    if (!fi || !d->pitch || (fi->flags & (HLE_FI_DEPTH | HLE_FI_DXT)) ||
        ((uint64_t)d->pitch * d->h > WRITEBACK_MAX && !(cpu_wb && o && o->cpu_used))) {
        return;
    }
    if (o && obj_freed(o)) {
        return;
    }
    /* the CPU's writes since the image last took them go into it first. The
     * decoder runs behind the CPU: it met this unbind after the title had
     * written its next frame there, and the writeback landed the older image
     * over it, its pages' dirty bits taken with it, so no draw uploaded the
     * frame either (Haunted Mansion copies each Bink frame into a frame
     * buffer and draws it from there: its cutscenes were black) */
    rt_cpu_upload(id, false);
    const uint32_t len = d->pitch * (o ? land_rows(o) : d->h);
    const uint32_t fb = hle_res_rb_fb(len);
    if (!fb) {
        coh_pend_wait_inplace(d->pa, len);
    }
    HleCmdReadback *rb = begin(HLE_OP_READBACK, sizeof(*rb));
    memset(rb, 0, sizeof(*rb));
    rb->value = 0;
    rb->surf = id;
    rb->pa = d->pa;
    rb->pitch = d->pitch;
    rb->arena_off = HLE_RB_DIRECT;
    rb->rows = len / d->pitch;
    const uint64_t lv = hle_fe_last_value() + 1;                /* the next submission */
    hle_res_rb_land(rb, fb, len, lv, false, 0, 0);
    hle_barrier_arm(d->pa, len, lv);
    if (reads) {
        hle_barrier_guard(d->pa, len);
        hle_barrier_guard_landing(d->pa, len, lv);
    }
    hle_fe_commit();
    wb_note(d->pa, len, hle_fe_last_value() + 1);
    if (o) {
        o->wb_written = o->mem_whole = o->written;
        obj_landing_queued(o);
    }
    g_pd.writebacks++;
}

/* Depth buffers over the same memory, with its pitch and format, one over
 * the top-left corner of the other (a smaller colour target drawn with a
 * bigger one's depth buffer: the NV2A addresses that buffer at the smaller
 * size) are one memory: the one bound takes, over that corner, what the
 * others wrote since its own last write, oldest first. Taking it isn't a
 * write of its own (no copy back unless it is written). TOCA Race Driver
 * draws its cars' shadow silhouettes into a 256 x 256 target, depth-tested
 * against the corner of the main depth buffer as the frame's first draws
 * leave it; the corner kept what a pass drawn once as the race loaded had
 * written there, and each car lost its shadow's middle where that pass had
 * been nearer (#719).
 *
 * Written there since some other way (another pitch or format, a texture's
 * faces, a view), the one bound is left as before, unless one of these that
 * covers its whole corner wrote after that: what was written before it is
 * in it. Midtown Madness 3 at night draws small swizzled targets with depth
 * buffers at that memory before the scene, then its 48 x 30 brightness
 * sample with the scene's depth buffer: the 48 x 30 one never took the
 * scene's corner, and the scene's took it back stale after the sample, a
 * black square in the picture's corner wherever the depth was read (#789). */
static void ds_shared_corner(void)
{
    PbObj *x = g_pd.ds_obj;
    if (!x || x->id != g_pd.ds || !x->d.pitch || x->owner || x->d.parent) {
        return;
    }
    /* the newest of these covering the whole corner: what is older is in it */
    uint64_t base = 0;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        const PbObj *o = &g_pd.objs[i];
        if (o != x && o->d.pa == x->d.pa && o->written > MAX(x->written, base) && !o->owner && !o->d.parent &&
            o->d.pitch == x->d.pitch && o->d.xfmt == x->d.xfmt && o->d.w >= x->d.w && o->d.h >= x->d.h) {
            base = o->written;
        }
    }
    const PbObj *newer[8];
    unsigned n = 0;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        const PbObj *o = &g_pd.objs[i];
        if (o == x || o->d.pa != x->d.pa || o->written <= MAX(x->written, base ? base - 1 : 0)) {
            continue;
        }
        if (o->owner || o->d.parent || o->d.pitch != x->d.pitch || o->d.xfmt != x->d.xfmt || n == 8) {
            return;                         /* written since some other way: as before */
        }
        unsigned k = n++;
        for (; k && newer[k - 1]->written > o->written; k--) {
            newer[k] = newer[k - 1];
        }
        newer[k] = o;
    }
    for (unsigned i = 0; i < n; i++) {
        HleCmdCopy *c = begin(HLE_OP_COPY, sizeof(*c));
        memset(c, 0, sizeof(*c));
        c->src = newer[i]->id;
        c->dst = x->id;
        c->nrects = 1;
        c->rect[0] = (HleRect){ 0, 0, (int32_t)MIN(newer[i]->d.w, x->d.w), (int32_t)MIN(newer[i]->d.h, x->d.h) };
        hle_fe_commit();
        x->written = newer[i]->written;
    }
}

/* A D24S8 depth target bound over the memory of a 32-bit colour target, of
 * its size or with its pitch: the colour pass's words are the depth buffer's
 * to the NV2A. Mercenaries copies its scene depth out as colour into a target
 * and then depth-tests its sky dome against that memory as a depth buffer
 * (and fades the dome by it through a texture); with the two images apart the
 * dome failed against an empty depth buffer, the sky stayed black and
 * geometry smeared over it. Psychonauts' copy is a 640 x 640 target, its
 * depth buffer the first 640 x 576 of it (PAL): not taken for its size, the
 * sky it blurs into its glow was never hidden by the scene and lay over
 * everything as pale smudges that moved with the camera (#758). The back end
 * converts what the two share of the one written last into the depth image
 * (HLE_OP_ZWRITE) when that one was written later. */
static void zwrite_from_colour(uint32_t ds)
{
    const HleSurfDesc *d = object_desc(ds);
    if (!d || !d->pitch || (d->xfmt != HLE_XFMT_LIN_D24S8 && d->xfmt != HLE_XFMT_D24S8)) {
        return;
    }
    const PbObj *c = NULL;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        const PbObj *o = &g_pd.objs[i];
        const HleFmtInfo *oi = o->d.pa == d->pa && o->id != ds && !o->owner ? hle_fmt_info(o->d.xfmt) : NULL;
        if (oi && !(oi->flags & HLE_FI_DEPTH) && oi->bpp == 32 &&
            ((o->d.w == d->w && o->d.h == d->h) || o->d.pitch == d->pitch) && (!c || o->written > c->written)) {
            c = o;
        }
    }
    if (c) {
        HleCmdZWrite *z = begin(HLE_OP_ZWRITE, sizeof(*z));
        z->dst = ds;
        z->src = c->id;
        z->stencil = 0;
        hle_fe_commit();
    }
}

/* ... once something takes the depth buffer's contents (o; NULL: none): a
 * draw that tests depth or stencil, a clear of either, a texture. Bound, it
 * may be no more than what D3D left there: 007 From Russia With Love asks
 * for each of its lights' halos how much of the light is in sight by some
 * points drawn into a colour target, no test on, the depth buffer bound the
 * same memory. Converted at each bind, 9 passes over the whole target at the
 * render scale, some 30 halos a frame took a Radeon 890M to 12 fps (#874). */
static void zwrite_due(PbObj *o)
{
    if (o && o->zw_due) {
        o->zw_due = false;
        zwrite_from_colour(o->id);
    }
}

/* The stencil drawn through a colour target over the depth buffer's own
 * memory: a 32-bit colour target at the bound D24S8 buffer's address, blue
 * alone written, is the words' low byte, the stencil, to the NV2A. Scaler
 * counts its shadow volumes so, +1 on the faces toward the camera and -1 on
 * those turned away (two-sided lighting) through ADDSIGNED, then darkens
 * where the stencil went above its clear; the colour image apart from the
 * depth one, the counts never reached the stencil and the hero cast no
 * shadow (#682). The colour image takes the depth buffer's words before the
 * first such draw (HLE_OP_ZREAD), and its blue goes back as the stencil
 * before the next draw or clear that isn't one (HLE_OP_ZWRITE, the stencil
 * alone: the depth stays as it is). */
static void zalias_store(void)
{
    if (!g_pd.za_rt) {
        return;
    }
    HleCmdZWrite *z = begin(HLE_OP_ZWRITE, sizeof(*z));
    z->dst = g_pd.za_ds;
    z->src = g_pd.za_rt;
    z->stencil = 1;
    hle_fe_commit();
    g_pd.za_rt = g_pd.za_ds = 0;
}

static void zalias(void)
{
    const PbObj *ro = g_pd.rt_obj, *zo = g_pd.ds_obj;
    const HleFmtInfo *ri = ro && zo && ro->d.pa == zo->d.pa && R(0x0358) == 0x00000001u &&
                           (zo->d.xfmt == HLE_XFMT_D24S8 || zo->d.xfmt == HLE_XFMT_LIN_D24S8) &&
                           ro->d.w == zo->d.w && ro->d.h == zo->d.h ? hle_fmt_info(ro->d.xfmt) : NULL;
    uint8_t map[4];
    if (!ri || (ri->flags & HLE_FI_DEPTH) || ri->bpp != 32 || !hle_res_zread_map(ro->d.xfmt, map)) {
        zalias_store();
        return;
    }
    if (g_pd.za_rt == ro->id && g_pd.za_ds == zo->id) {
        return;
    }
    zwrite_due(g_pd.ds_obj);
    zalias_store();
    HleCmdZRead *z = begin(HLE_OP_ZREAD, sizeof(*z));
    z->dst = ro->id;
    z->src = zo->id;
    memcpy(z->map, map, 4);
    hle_fe_commit();
    g_pd.za_rt = ro->id;
    g_pd.za_ds = zo->id;
    HLE_RUN_STATIC(unsigned, s_logged, 0)
    if (s_logged++ < 4) {
        hle_log("xbased-hle-pb", "colour target %u over depth buffer %u (%08x %ux%u): its blue is the "
                "stencil", ro->id, zo->id, zo->d.pa, zo->d.w, zo->d.h);
    }
}

/* The window clip (Dead or Alive 3's SetScissors: its character select
 * draws the fighter clipped to the portrait's frame): 8 rectangles, corners
 * in logical pixels, both included; inclusive (draw inside them) or
 * exclusive (outside). Unused ones: D3D sets the first over the whole
 * surface (w x h) when it clips nothing, and leaves the rest at 0, one pixel
 * at the origin. The used ones' box, [x1, y1, x2, y2), clips an inclusive
 * set (their union when they're apart); an exclusive one is
 * window_clip_out's. False: no clip (or an exclusive one). */
static bool window_clip(uint32_t w, uint32_t h, int32_t r[4])
{
    int32_t b[4] = { INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN };
    for (unsigned i = 0; i < 8; i++) {
        const uint32_t x = R(NV097_SET_WINDOW_CLIP_HORIZONTAL + 4 * i), y = R(NV097_SET_WINDOW_CLIP_VERTICAL + 4 * i);
        const int32_t x1 = x & 0xFFF, x2 = ((x >> 16) & 0xFFF) + 1, y1 = y & 0xFFF, y2 = ((y >> 16) & 0xFFF) + 1;
        if ((!x && !y) || (x1 == 0 && y1 == 0 && x2 >= (int32_t)w && y2 >= (int32_t)h)) {
            continue;
        }
        b[0] = MIN(b[0], x1);
        b[1] = MIN(b[1], y1);
        b[2] = MAX(b[2], x2);
        b[3] = MAX(b[3], y2);
    }
    if (b[0] == INT32_MAX || (R(NV097_SET_WINDOW_CLIP_TYPE) & 1)) {
        return false;
    }
    memcpy(r, b, sizeof(b));
    return true;
}

/* An exclusive window clip: its used rectangles (as window_clip reads them),
 * logical pixels [x1, y1, x2, y2). Group S Challenge's bumper view draws the
 * scene round its rear-view box so (D3D's SetScissors, Exclusive), then the
 * rear view inside it, inclusive: drawn over the box, the scene's depth
 * there hid the rear view (#702). The count; 0: inclusive, or none. */
static unsigned window_clip_out(uint32_t w, uint32_t h, int32_t r[8][4])
{
    unsigned n = 0;
    if (!(R(NV097_SET_WINDOW_CLIP_TYPE) & 1)) {
        return 0;
    }
    for (unsigned i = 0; i < 8; i++) {
        const uint32_t x = R(NV097_SET_WINDOW_CLIP_HORIZONTAL + 4 * i), y = R(NV097_SET_WINDOW_CLIP_VERTICAL + 4 * i);
        const int32_t x1 = x & 0xFFF, x2 = ((x >> 16) & 0xFFF) + 1, y1 = y & 0xFFF, y2 = ((y >> 16) & 0xFFF) + 1;
        if ((!x && !y) || (x1 == 0 && y1 == 0 && x2 >= (int32_t)w && y2 >= (int32_t)h)) {
            continue;
        }
        r[n][0] = x1;
        r[n][1] = y1;
        r[n][2] = x2;
        r[n][3] = y2;
        n++;
    }
    return n;
}

/* What of b [x1, y1, x2, y2) lies outside the n rectangles ex: disjoint
 * rectangles in out (bands between their edges, each band's free spans, a
 * span grown down while the band below has it too). The count; over max:
 * more than out holds. */
static unsigned rect_outside(const int32_t b[4], int32_t ex[][4], unsigned n, int32_t out[][4], unsigned max)
{
    int32_t ys[2 + 2 * 8];
    unsigned ny = 0, k = 0;
    ys[ny++] = b[1];
    ys[ny++] = b[3];
    for (unsigned i = 0; i < n; i++) {
        ys[ny++] = MIN(MAX(ex[i][1], b[1]), b[3]);
        ys[ny++] = MIN(MAX(ex[i][3], b[1]), b[3]);
    }
    for (unsigned i = 1; i < ny; i++) {
        for (unsigned j = i; j > 0 && ys[j - 1] > ys[j]; j--) {
            const int32_t t = ys[j];
            ys[j] = ys[j - 1];
            ys[j - 1] = t;
        }
    }
    for (unsigned j = 0; j + 1 < ny; j++) {
        const int32_t top = ys[j], bot = ys[j + 1];
        if (top >= bot) {
            continue;
        }
        /* the band's excluded spans, by their left edge */
        int32_t sp[8][2];
        unsigned ns = 0;
        for (unsigned i = 0; i < n; i++) {
            if (ex[i][1] <= top && ex[i][3] >= bot && ex[i][0] < ex[i][2]) {
                unsigned at = ns++;
                for (; at > 0 && sp[at - 1][0] > ex[i][0]; at--) {
                    sp[at][0] = sp[at - 1][0];
                    sp[at][1] = sp[at - 1][1];
                }
                sp[at][0] = ex[i][0];
                sp[at][1] = ex[i][2];
            }
        }
        int32_t x = b[0];
        for (unsigned s = 0; s <= ns; s++) {
            const int32_t end = s < ns ? MIN(sp[s][0], b[2]) : b[2];
            if (end > x) {
                unsigned m = 0;
                while (m < k && !(out[m][0] == x && out[m][2] == end && out[m][3] == top)) {
                    m++;
                }
                if (m < k) {
                    out[m][3] = bot;
                } else if (k == max) {
                    return max + 1;
                } else {
                    out[k][0] = x;
                    out[k][1] = top;
                    out[k][2] = end;
                    out[k][3] = bot;
                    k++;
                }
            }
            if (s < ns) {
                x = MAX(x, sp[s][1]);
            }
        }
    }
    return k;
}

/* A video mode set since the display last followed one: the display is its
 * size. CreateDevice binds its back buffer before it sets the mode, and the
 * back buffer needn't be the frame shown: Hunter: The Reckoning - Redeemer
 * supersamples, a 640 x 960 back buffer D3D's Present filters into the
 * 640 x 480 frame it shows. Sized by the back buffer, the display (and every
 * surface as wide as it, the frame's own) was 640 x 960, the frames in its
 * top half. Before the targets that follow are sized (linear_size). */
static void mode_sync(void)
{
    uint32_t w, h, seq;
    const bool ok = mode_size(g_pd.disp_h, &w, &h, &seq);
    if (seq == g_mode_seen || !g_pd.device) {
        return;
    }
    g_mode_seen = seq;
    g_disp_moded = ok;
    g_disp_guess = g_disp_guess && !ok;
    if (!ok || (w == g_pd.disp_w && h == g_pd.disp_h)) {
        return;
    }
    HleCmdDevice *c = begin(HLE_OP_DEVICE_RESET, sizeof(*c));
    memset(c, 0, sizeof(*c));
    c->disp_w = w;
    c->disp_h = h;
    hle_fe_commit();
    hle_log("xbased-hle-pb", "display %ux%u: the video mode's (was %ux%u, the first target bound)", w, h,
            g_pd.disp_w, g_pd.disp_h);
    g_pd.disp_w = w;
    g_pd.disp_h = h;
}

static void coh_drawn(PbObj *o);
static void coh_first_write(PbObj *o, bool full);
static bool coh_managed(const PbObj *o, uint32_t *len);
static void coh_land_over(const PbObj *o, uint32_t len);

/* A write into [x0, x1) x [y0, y1) of o (its pixels) over less than half of
 * it (of the display, when o is larger): its run of those keeps the write
 * before them (frame_after). prev: o's written before this write's. */
static void obj_part(PbObj *o, uint64_t prev, int64_t x0, int64_t y0, int64_t x1, int64_t y1)
{
    int64_t w = o->d.w, h = o->d.h;
    if (g_disp_moded && g_pd.disp_w && g_pd.disp_h) {
        w = MIN(w, (int64_t)g_pd.disp_w);
        h = MIN(h, (int64_t)g_pd.disp_h);
    }
    const int64_t cw = MIN(x1, w) - MAX(x0, 0), ch = MIN(y1, h) - MAX(y0, 0);
    if (cw > 0 && ch > 0 && cw * ch * 2 >= w * h) {
        return;
    }
    if (o->part_last != prev) {
        o->whole_last = prev;
    }
    o->part_last = o->written;
}

/* A draw into rows [y0, y1) of o (its clip), o->written its write now and
 * prev the one before: the rows the draws since the last one over all its
 * rows reached, and its written before them (rows_age). Another write
 * between (a clear, a copy into it) starts them again. */
static void draw_rows(PbObj *o, uint64_t prev, int64_t y0, int64_t y1)
{
    const uint32_t r0 = (uint32_t)MIN(MAX(y0, 0), (int64_t)o->d.h), r1 = (uint32_t)MIN(MAX(y1, 0), (int64_t)o->d.h);
    if (r0 == 0 && r1 >= o->d.h) {
        o->rows_base = o->written;          /* all of it */
        o->rows_y0 = o->rows_y1 = 0;
    } else if (prev != o->rows_w || o->rows_y0 >= o->rows_y1) {
        o->rows_base = prev;                /* (after one over all of it, that one's) */
        o->rows_y0 = r0;
        o->rows_y1 = r1;
    } else {
        o->rows_y0 = MIN(o->rows_y0, r0);
        o->rows_y1 = MAX(o->rows_y1, r1);
    }
    o->rows_w = o->written;
}

/* o's age as rows [y0, y1) of it have it: its written, or the one before
 * its latest draws when their clips left those rows out. Fatal Frame II
 * keeps its two 320 x 240 glow buffers stacked in one block and draws into
 * the upper one through a 320 x 480 object (made by a downsample bound with
 * a 480-row clip when a ghost appears, its quad on the upper rows), and the
 * lower one is an object of its own. Judged by the tall one's last write, a
 * texture of the lower buffer took the tall one's lower rows, drawn never
 * since that scene, at each use: after the first ghost the glow kept an old
 * picture blurred over the screen (#144). */
static uint64_t rows_age(const PbObj *o, uint32_t y0, uint32_t y1)
{
    if (o->rows_w != o->written || o->rows_y0 >= o->rows_y1 || (y0 < o->rows_y1 && o->rows_y0 < y1)) {
        return o->written;
    }
    return o->rows_base;
}

/* A colour target that covers the display (its video mode known): one that
 * can be D3D's back buffer, a frame the display shows (swap). Linear, as
 * back buffers are: a swizzled reflection or glow target as large isn't. */
static bool covers_display(const PbObj *o)
{
    return o && o->d.pitch && g_disp_moded && g_pd.disp_w && o->d.w >= g_pd.disp_w &&
           o->d.h >= g_pd.disp_h;
}

/* o's image made again at guest resolution (native) or at the scale: its
 * pixels go (the back end parks the old image), a filter's target is drawn
 * again each frame */
static void obj_rescale(PbObj *o, bool native)
{
    o->d.native = native;
    HleCmdObj *c = begin(HLE_OP_OBJ_CREATE, sizeof(*c));
    c->s = o->d;
    hle_fe_commit();
    o->written = 0;
    o->synced = 0;
    o->gpu_rows = 0;
}

/* A colour target two or more stages of one draw read: a filter's taps (a
 * blur, a box downsample) at offsets of a guest texel. Scaled, each tap reads
 * one host texel of that texel's block and the kernel came apart into copies
 * of what it blurs: Splinter Cell Pandora Tomorrow's glow, its frame brought
 * down into a 512 x 512 target, then 256, 128, 64, 32, each from the last with
 * four taps, a grid of sharp green dots round Sam's goggles at 6x where 1x
 * has a soft halo (#412, #421). At guest resolution from then on, as the
 * small targets and the half-frame linear ones are (vk/surf.c surf_scale),
 * and when made again (g_native). Not the frame (a target as large as the
 * display: its bright pass taps it too), a frame buffer, a texture's levels
 * or faces, nor one drawn with a depth buffer (the NV2A pairs the two by
 * size: both at one scale). */
static void obj_native(uint32_t id)
{
    PbObj *o = obj_of(id);
    const HleFmtInfo *fi = o && !o->d.native && !o->owner && !o->d.parent && !o->display && !o->with_ds &&
                           !covers_display(o) && o != g_pd.rt_obj ? hle_fmt_info(o->d.xfmt) : NULL;
    if (!fi || (fi->flags & (HLE_FI_DEPTH | HLE_FI_DXT))) {
        return;
    }
    /* (at guest resolution already: a small swizzled one, a half frame's linear one, surf_scale's) */
    if ((!o->d.pitch && MAX(o->d.w, o->d.h) <= 128) || (o->d.pitch && o->d.w <= 360 && o->d.h <= 288)) {
        return;
    }
    obj_rescale(o, true);
    if (g_nnative < NATIVE_KEYS) {
        g_native[g_nnative].pa = o->d.pa;
        g_native[g_nnative].xfmt = o->d.xfmt;
        g_native[g_nnative].pitch = o->d.pitch;
        g_native[g_nnative].w = o->d.w;
        g_native[g_nnative].h = o->d.h;
        g_nnative++;
    }
    HLE_RUN_STATIC(unsigned, s_logged, 0)
    if (s_logged++ < 16) {
        hle_log("xbased-hle-pb", "surface %u (%08x %ux%u fmt %02x): a filter's taps read it, at guest resolution",
                o->id, o->d.pa, o->d.w, o->d.h, o->d.xfmt);
    }
}

/* The targets the surface methods describe, bound when they changed. */
static void sync_rt(void)
{
    mode_sync();
    if (!g_pd.rt_dirty) {
        return;
    }
    g_pd.rt_dirty = false;
    uint32_t fmt = R(NV097_SET_SURFACE_FORMAT), cf = fmt & 0xF, zf = (fmt >> 4) & 0xF;
    bool swz = ((fmt >> 8) & 0xF) == 2, zfloat = R(NV097_SET_CONTROL0) & 0x1000u;
    uint32_t cw = R(NV097_SET_SURFACE_CLIP_HORIZONTAL) >> 16, cx = R(NV097_SET_SURFACE_CLIP_HORIZONTAL) & 0xFFFF;
    uint32_t ch = R(NV097_SET_SURFACE_CLIP_VERTICAL) >> 16, cy = R(NV097_SET_SURFACE_CLIP_VERTICAL) & 0xFFFF;
    uint32_t w = cx + cw, h = cy + ch;
    /* A clip of no width or no height has no pixel in it (its end is x + width,
     * not the last pixel's). Psychonauts fades a tree in by drawing it into a
     * target of its own through a viewport as large as the tree on screen,
     * filled with nothing first: 0 wide where the tree just left the left
     * edge. There is no size to bind that target with (w is 0), and the fill
     * went to the target and the viewport of the draw before: the whole scene
     * black for a frame, or a black square over the last tree drawn. */
    g_pd.clip_empty = !cw || !ch;
    /* antialiasing (SET_SURFACE_FORMAT 15:12: 1 center-corner 2x horizontal, 2
     * square-offset 2x2): the clip is in logical pixels, the surface (pitch,
     * image) twice as wide / high; positions scale by it on the NV2A */
    const uint32_t aa = (fmt >> 12) & 0xF, sx = aa ? 2 : 1, sy = aa == 2 ? 2 : 1;
    if (swz) {
        w = 1u << ((fmt >> 16) & 0xF);
        h = 1u << ((fmt >> 24) & 0xF);
    }
    if (!w || !h || w > 4096 || h > 4096) {
        return;
    }
    device(w, h);
    if (!swz) {
        w *= sx;
        h *= sy;
    }
    g_pd.aa_x = swz ? 1 : sx;
    g_pd.aa_y = swz ? 1 : sy;
    uint32_t cpitch = R(NV097_SET_SURFACE_PITCH) & 0xFFFF, zpitch = R(NV097_SET_SURFACE_PITCH) >> 16;
    uint32_t cpa = R(NV097_SET_SURFACE_COLOR_OFFSET) & 0x0FFFFFFFu;
    uint32_t zpa = R(NV097_SET_SURFACE_ZETA_OFFSET) & 0x0FFFFFFFu;
    uint32_t cx_fmt = hle_kelvin_color_xfmt(cf, swz);
    uint32_t zx_fmt = (zf == 1 || zf == 2) ? hle_kelvin_depth_xfmt(zf == 2, zfloat, swz) : 0;
    /* no surface where D3D left none: offset 0, or (linear) a pitch short of
     * the width (its "no depth buffer" is offset 0, pitch 64: Riddick's
     * image of that lost the device) */
    const uint32_t cbpp = cf == 9 ? 1 : cf <= 3 || cf == 10 ? 2 : 4, zbpp = zf == 1 ? 2 : 4;
    if (!cpa || (!swz && cpitch < w * cbpp)) {
        cx_fmt = 0;
    }
    if (!zpa || (!swz && zpitch < w * zbpp)) {
        zx_fmt = 0;
    }
    if (!swz) {                         /* the surfaces' size, not the clip's */
        if (cx_fmt) {
            linear_size(cpitch, cx_fmt, sx, sy, &w, &h);
        } else if (zx_fmt) {
            linear_size(zpitch, zx_fmt, sx, sy, &w, &h);
        }
    }
    uint32_t rt = cx_fmt ? object_view(cpa, cx_fmt, swz ? 0 : hle_kelvin_color_xfmt(cf, true),
                                       swz ? 0 : cpitch, w, h) : 0;
    uint32_t ds = zx_fmt ? object_view(zpa, zx_fmt,
                                       swz ? 0 : hle_kelvin_depth_xfmt(zf == 2, zfloat, true),
                                       swz ? 0 : zpitch, w, h) : 0;
    g_pd.binds++;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        if (g_pd.objs[i].id == rt || g_pd.objs[i].id == ds) {
            g_pd.objs[i].bound = g_pd.binds;
            g_pd.objs[i].used = g_pd.swaps;
            if (g_pd.objs[i].id == ds && g_pd.objs[i].z_vread) {
                z_snap(&g_pd.objs[i]);
            }
            g_pd.objs[i].zw_due |= g_pd.objs[i].id == ds && ds != g_pd.ds;
        }
    }
    PbObj *ro = rt && ds ? obj_of(rt) : NULL;
    if (ro) {
        /* drawn with a depth buffer: at its scale (obj_native), back to it if a
         * filter's taps had made it native */
        ro->with_ds = true;
        if (ro->d.native) {
            obj_rescale(ro, false);
            for (unsigned i = 0; i < g_nnative; i++) {
                if (g_native[i].pa == ro->d.pa && g_native[i].xfmt == ro->d.xfmt && g_native[i].w == ro->d.w &&
                    g_native[i].h == ro->d.h) {
                    g_native[i] = g_native[--g_nnative];
                    break;
                }
            }
        }
    }
    {
        /* the twin of a byte view at guest resolution: at it too, made again
         * before it is bound (object() can't while it is) */
        PbObj *bo = rt && !ds ? obj_of(rt) : NULL;
        const PbObj *bt = bo && !bo->d.native && bo != g_pd.rt_obj && !bo->display && !frame_shaped(bo) ?
                          byte_twin(bo) : NULL;
        if (bt && bt->d.native) {
            obj_rescale(bo, true);
            native_key_add(&bo->d);
        }
    }
    {
        const PbObj *vo = rt && !swz ? obj_of(rt) : NULL;
        g_pd.rt_view_pitch = vo && !vo->d.pitch ? cpitch : 0;
        const PbObj *xo = rt ? obj_of(rt) : NULL;
        g_pd.rt_xa = xo && xo->d.xfmt != cx_fmt && xo->d.xfmt == hle_xfmt_alpha(cx_fmt);
    }
    if (rt != g_pd.rt || ds != g_pd.ds) {
        if (rt != g_pd.rt) {
            writeback(g_pd.rt);
        }
        g_pd.rt = rt;
        g_pd.rt_obj = obj_of(rt);
        g_pd.ds_obj = obj_of(ds);
        g_pd.ds = ds;
        /* the objects' size: a view of a part of one is the whole (object()) */
        const PbObj *so = g_pd.rt_obj ? g_pd.rt_obj : g_pd.ds_obj;
        g_pd.rt_w = so ? so->d.w : w;
        g_pd.rt_h = so ? so->d.h : h;
        HleCmdSetRt *s = begin(HLE_OP_SET_RT, sizeof(*s));
        s->rt = rt;
        s->ds = ds;
        hle_fe_commit();
        ds_shared_corner();
        rt_cpu_sync(rt);
        g_pd.rt_fresh = true;
        g_pd.vp_key[0] = g_pd.vp_key[1] = ~0u;
    }
    /* The title named its colour target: the memory is that target's as of
     * now. Each time it does, not only when the target changes: one freed
     * and made again where it was (a device reset's frame buffers) is the
     * same object here, bound as before, and its memory was freed since. */
    if (g_pd.rt_named) {
        g_pd.rt_named = false;
        if (g_pd.rt_obj) {
            obj_owns(g_pd.rt_obj);
        }
    }
    if (rt && covers_display(g_pd.rt_obj)) {
        g_pd.frame_rt = rt;
        g_pd.frame_aa_x = g_pd.aa_x;
        g_pd.frame_aa_y = g_pd.aa_y;
    }
    /* the surface clip: the draws' viewport rect and scissor; the window
     * clip narrows the scissor */
    uint32_t wc[17];
    wc[0] = R(NV097_SET_WINDOW_CLIP_TYPE);
    for (unsigned i = 0; i < 16; i++) {
        wc[1 + i] = R(NV097_SET_WINDOW_CLIP_HORIZONTAL + 4 * i);
    }
    if (g_pd.vp_key[0] != R(NV097_SET_SURFACE_CLIP_HORIZONTAL) ||
        g_pd.vp_key[1] != R(NV097_SET_SURFACE_CLIP_VERTICAL) || memcmp(g_pd.wc_key, wc, sizeof(wc))) {
        g_pd.vp_key[0] = R(NV097_SET_SURFACE_CLIP_HORIZONTAL);
        g_pd.vp_key[1] = R(NV097_SET_SURFACE_CLIP_VERTICAL);
        memcpy(g_pd.wc_key, wc, sizeof(wc));
        HleCmdViewport *v = begin(HLE_OP_VIEWPORT, sizeof(*v));
        v->x = swz ? 0 : cx * sx;           /* target (physical) pixels */
        v->y = swz ? 0 : cy * sy;
        v->w = swz ? w : cw * sx;
        v->h = swz ? h : ch * sy;
        if (swz && cw && ch && cx < w && cy < h) {
            /* a swizzled target's clip bounds its draws too: Sonic Heroes
             * draws each character's shadow map inside a 2-pixel border it
             * keeps clear, the edge its clamped projection repeats over the
             * ground. Drawn to the edge, Big's tail there ran as a dark
             * streak across the grass (#747). A clip left from a larger
             * target ends at the surface's edge. */
            v->x = cx;
            v->y = cy;
            v->w = MIN(cw, w - cx);
            v->h = MIN(ch, h - cy);
        }
        int32_t r[4], ex[8][4];
        unsigned nex;
        if (window_clip(swz ? w : cx + cw, swz ? h : cy + ch, r)) {
            v->clip = 1;
            v->cx1 = MAX(r[0] * (int32_t)g_pd.aa_x, (int32_t)v->x);
            v->cy1 = MAX(r[1] * (int32_t)g_pd.aa_y, (int32_t)v->y);
            v->cx2 = MIN(r[2] * (int32_t)g_pd.aa_x, (int32_t)(v->x + v->w));
            v->cy2 = MIN(r[3] * (int32_t)g_pd.aa_y, (int32_t)(v->y + v->h));
        } else if (v->w && v->h && (nex = window_clip_out(swz ? w : cx + cw, swz ? h : cy + ch, ex))) {
            /* drawn outside its rectangles: the parts of the viewport left */
            const int32_t b[4] = { (int32_t)v->x, (int32_t)v->y, (int32_t)(v->x + v->w), (int32_t)(v->y + v->h) };
            for (unsigned i = 0; i < nex; i++) {
                ex[i][0] *= (int32_t)g_pd.aa_x;
                ex[i][1] *= (int32_t)g_pd.aa_y;
                ex[i][2] *= (int32_t)g_pd.aa_x;
                ex[i][3] *= (int32_t)g_pd.aa_y;
            }
            const unsigned k = rect_outside(b, ex, nex, v->xr, HLE_XCLIP_MAX);
            if (k <= HLE_XCLIP_MAX) {
                v->xclip = 1;
                v->xn = k;
            } else {
                HLE_RUN_STATIC(unsigned, s_logged, 0)
                if (s_logged++ < 4) {
                    hle_log("xbased-hle-pb", "window clip: %u exclusive rectangles leave more than %u parts, "
                            "not clipped", nex, HLE_XCLIP_MAX);
                }
            }
        }
        hle_fe_commit();
    }
}

/* Before the first clear or draw into the target since its bind, a swap or
 * the end of a pass (the decoder caught up with PUT; what the guest does
 * before its next kick comes before the commands it kicks): what the CPU
 * wrote there goes in first, so that the GPU's writes land over it, as the
 * NV2A's do in memory. Checked at the swap and the display start only, the
 * writes went over the draws before them: Splinter Cell Chaos Theory reads
 * its logo's 8-bit TGA pixels into the back buffer between two kicks of a
 * frame (the second one draws over them, and its flip is a trap whose
 * handler starts the display there), and the bytes covered the top quarter
 * of the frame as four small upside-down copies. Once a pass that draws,
 * not a draw (rt_cpu_sync hashes the target's dirty edge pages). A target
 * whose memory is newer than its image another way (a copy into it, a twin's
 * landing, a device: coh_mem_newer) gets that memory too; full: the write is
 * a clear of all of it, which needs none of it. */
static void rt_first_write(bool full)
{
    if (g_pd.rt_fresh) {
        g_pd.rt_fresh = false;
        PbObj *o = obj_of(g_pd.rt);
        if (o) {
            coh_first_write(o, full);
        }
        /* A byte view whose twin was written since (byte_twin, both at guest
         * resolution) takes the twin's bytes first, on the GPU, as the
         * memory they share has them: Group S Challenge clears its tree
         * shadow maps each frame through their R5G6B5 views and draws the
         * casters through the L8 ones, and without the clear the shadows of
         * every frame piled up, the road dark wherever the map reached and
         * light only past its edges, round the car (#462). */
        PbObj *t = o && !full && o->d.native ? (PbObj *)byte_twin(o) : NULL;
        if (t && t->d.native && t->written > o->written) {
            HleCmdCopy *c = begin(HLE_OP_COPY, sizeof(*c));
            memset(c, 0, sizeof(*c));
            c->src = t->id;
            c->dst = o->id;
            c->bytes = 1;
            hle_fe_commit();
            o->written = ++g_pd.wseq;
            coh_drawn(o);
        }
    }
}

/* Before the first write ever into the bound target, a draw or a clear of
 * part of it (its memory about to be uploaded into its image: never drawn,
 * the memory is all there is): what newer the other images over that
 * memory hold lands there first (coh_land_over). At the draw's start and the
 * clear's, not in rt_first_write: a draw's comes after its arena blocks,
 * and a landing kicks and waits; with the GPU idle the arena starts again
 * at 0, over them. Once an object: never drawn into, its memory newer. */
static void rt_first_land(bool full)
{
    PbObj *o = g_pd.rt_fresh && !full ? obj_of(g_pd.rt) : NULL;
    uint32_t len;
    if (o && !o->written && coh_managed(o, &len)) {
        coh_land_over(o, len);
    }
}

/* A float depth buffer (CONTROL0 bit 12) holds the depth itself: D3D's range
 * is 0 .. 1e30 for F24S8 and 0 .. 511.9375 (the format's maximum) for F16,
 * its far plane what it sets as CLIP_MAX. The image (D32_SFLOAT) holds it
 * over that maximum, as the shadow-buffer compares read it (psh.c k_max):
 * the largest scale whose product with the maximum stays within 1.0, so a
 * vertex on the far plane does not clip. Unscaled, Touge R's scene (F24S8,
 * the far plane at 1e30) clipped or clamped to 1.0 against its clear at 0.0
 * and failed its LESSEQUAL test: the screen black under the HUD. */
static float zfloat_scale(bool z24)
{
    static float s[2];
    if (!s[z24]) {
        const float m = z24 ? 1.0e30f : 511.9375f;
        float v = 1.0f / m;
        while (m * v > 1.0f) {
            v = nextafterf(v, 0.0f);
        }
        s[z24] = v;
    }
    return s[z24];
}

/* A depth as the shaders have it (HLE_ZNORM_GLSL), 0 .. 1 */
static inline float znorm(float z, float zs)
{
    return z * zs + z * (zs == 0x1p-24f || zs == 0x1p-16f ? zs * zs : 0.0f);
}

/* The draw's depth clip range (SET_CLIP_MIN, SET_CLIP_MAX) over the buffer's
 * depths. The NV2A compares each sample's own depth, the edges in the range:
 * here the clip volume cuts the primitives, so the range takes a step more at
 * each end (half a step where a float holds it), for a vertex right on its
 * edge. Empty or backwards (not set yet, a reset's zeros): the whole depth. */
static void zrange(HleCmdDraw *d)
{
    float lo, hi;
    const uint32_t l = R(0x0394), h = R(0x0398);
    memcpy(&lo, &l, 4);
    memcpy(&hi, &h, 4);
    d->zmin = 0.0f;
    d->zmax = 1.0f;
    if (!(hi > lo)) {
        return;
    }
    const float zs = d->zscale, pad = zs == 0x1p-24f ? 1.0f : zs == 0x1p-16f ? 0.5f : 0.0f;
    const float a = znorm(lo - pad, zs), b = znorm(hi + pad, zs);
    d->zmin = a > 0.0f ? MIN(a, 1.0f) : 0.0f;
    d->zmax = b < 0x1.fffffcp-1f ? MAX(b, 0.0f) : 1.0f;     /* (a float format's far plane: zfloat_scale) */
    HLE_RUN_STATIC(bool, said, 0)
    if (!said && (d->zmin > 0.0f || d->zmax < 1.0f)) {
        said = true;
        hle_log("xbased-hle-pb", "zrange: a draw's own depth clip range (%.9g to %.9g)", (double)d->zmin,
                (double)d->zmax);
    }
}

/* A float depth buffer's clear value (F24: 8-bit exponent, 16-bit mantissa;
 * F16: 4-bit exponent biased 7, 12-bit mantissa) as the top of the depths
 * it stands for: the NV2A tests at the format's precision, and a far-plane
 * vertex lands on D3D's far clear, short of 1e30 by the mantissa it drops. */
static float zfloat_clear(uint32_t v, bool z24)
{
    if (!v) {
        return 0.0f;
    }
    uint32_t b = z24 ? (v << 7) | 0x7Fu : ((v << 11) + 0x3C000000u) | 0x7FFu;
    float f;
    memcpy(&f, &b, 4);
    return isfinite(f) ? MIN(f * zfloat_scale(z24), 1.0f) : 1.0f;
}

static void clear(uint32_t flags)
{
    sync_rt();
    if (g_pd.clip_empty) {
        return;
    }
    if (flags & 3) {
        zwrite_due(g_pd.ds_obj);
    }
    zalias_store();
    uint32_t hr = R(NV097_SET_CLEAR_RECT_HORIZONTAL), vr = R(NV097_SET_CLEAR_RECT_VERTICAL);
    /* the rect in logical pixels, the surface's scaled by its antialiasing */
    const int32_t ax = (int32_t)MAX(g_pd.aa_x, 1u), ay = (int32_t)MAX(g_pd.aa_y, 1u);
    HleRect r = { (int32_t)(hr & 0xFFFF) * ax, (int32_t)(vr & 0xFFFF) * ay,
                  (int32_t)((hr >> 16) + 1) * ax, (int32_t)((vr >> 16) + 1) * ay };
    const bool full = (flags & 0xF0) == 0xF0 && R(0x0358) == 0x01010101u && r.x1 <= 0 && r.y1 <= 0 &&
                      (uint32_t)r.x2 >= g_pd.rt_w && (uint32_t)r.y2 >= g_pd.rt_h;
    rt_first_land(full);
    rt_first_write(full);
    if (!g_pd.rt && !g_pd.ds) {
        return;
    }
    uint32_t zs = R(NV097_SET_ZSTENCIL_CLEAR_VALUE), zf = (R(NV097_SET_SURFACE_FORMAT) >> 4) & 0xF;
    bool zfloat = R(NV097_SET_CONTROL0) & 0x1000u;
    HleCmdClear *c = begin(HLE_OP_CLEAR, sizeof(*c));
    c->flags = flags & 0xF3;
    /* the value is in the target's format (a 16-bit one's: R5G6B5, X1R5G5B5) */
    c->color = hle_kv_clear_color(R(NV097_SET_SURFACE_FORMAT) & 0xF, R(NV097_SET_COLOR_CLEAR_VALUE));
    if (zf == 2) {
        c->z = zfloat ? zfloat_clear(zs >> 8, true) : (zs >> 8) / 16777215.0f;
        c->stencil = zs & 0xFF;
    } else {
        c->z = zfloat ? zfloat_clear(zs & 0xFFFF, false) : (zs & 0xFFFF) / 65535.0f;
    }
    if (r.x1 > 0 || r.y1 > 0 || (uint32_t)r.x2 < g_pd.rt_w || (uint32_t)r.y2 < g_pd.rt_h) {
        c->nrects = 1;
        c->rect[0] = r;
    }
    if (g_dlog_left > 0) {
        hle_log("xbased-hle-pb", "clear %02x rt %u ds %u colour %08x z %g s %u rect %d,%d-%d,%d of %ux%u",
                c->flags, g_pd.rt, g_pd.ds, c->color, c->z, c->stencil, r.x1, r.y1, r.x2, r.y2,
                g_pd.rt_w, g_pd.rt_h);
    }
    hle_fe_commit();
    if (g_pd.rt_obj && (c->flags & HLE_CLEAR_TARGET)) {
        const uint64_t prev = g_pd.rt_obj->written;
        g_pd.rt_obj->written = ++g_pd.wseq;
        obj_part(g_pd.rt_obj, prev, r.x1, r.y1, r.x2, r.y2);
        g_pd.rt_obj->mem_pitch = g_pd.rt_view_pitch;
        rt_gpu_rows(g_pd.rt_obj);
        coh_drawn(g_pd.rt_obj);
    }
    if (c->flags & (HLE_CLEAR_ZBUFFER | HLE_CLEAR_STENCIL)) {
        ds_written();
    }
    g_pd.clears++;
}

static void front_fill(uint32_t pa, uint32_t len);

/* After a savestate's load the device's display is the first target bound
 * (device()), which a frame resumed midway names: Burnout 3's was a 64 x 32
 * one, and every frame went to a 64 x 32 display stretched to the screen. A
 * boot binds the back buffer first (CreateDevice). The first frame swapped
 * after the load is the display's: its logical size (the antialiasing scale
 * off) resizes the display, once. Only for a state without its display
 * (v1), and not a display the video mode sized: the target bound at a swap
 * needn't be the frame (swap), and Double-S.T.E.A.L 2's, 32 x 16, made a
 * 32 x 16 display after a load, every frame black again. */
static void restored_display(void)
{
    g_restored_display = false;
    if (g_disp_moded) {
        return;
    }
    const PbObj *o = g_pd.rt_obj;
    const uint32_t w = o ? o->d.w / MAX(g_pd.aa_x, 1u) : 0, h = o ? o->d.h / MAX(g_pd.aa_y, 1u) : 0;
    if (!g_pd.device || !w || !h || (w == g_pd.disp_w && h == g_pd.disp_h)) {
        return;
    }
    HleCmdDevice *c = begin(HLE_OP_DEVICE_RESET, sizeof(*c));
    memset(c, 0, sizeof(*c));
    c->disp_w = w;
    c->disp_h = h;
    hle_fe_commit();
    hle_log("xbased-hle-pb", "savestate: display %ux%u from the first frame swapped (was %ux%u, the first "
            "target bound)", w, h, g_pd.disp_w, g_pd.disp_h);
    g_pd.disp_w = w;
    g_pd.disp_h = h;
}

/* After a swap the frame on screen is the GPU's image, and its memory is
 * older. The NV2A draws into memory and scans it out: a title that draws
 * into its front buffer on the CPU (Midtown Madness 3's loading prompt,
 * GetBackBuffer(-1) and LockRect, in a corner of the faded menu) writes over
 * the frame there, and one may read it (Forza copies the background behind
 * its loading spinner out of it, after BlockUntilIdle, and blends the turbo
 * over the copy: from memory the GPU never wrote, a black square). The
 * memory has no guest access meanwhile: the first read or write has the
 * frame copied into it first (front_fill), and so does the first one after
 * it left the screen, with what the GPU drew there since. Advent Rising has
 * the GPU draw its movie into the back buffer and writes the subtitle's rows
 * over it with the CPU: over memory without the movie, they came up on a
 * strip of older frames, their subtitles in it (#620). Titles that leave
 * their frame buffers alone pay nothing once those are protected
 * (mem/barrier.c keeps them so until they are touched). */
static void front_stale(const PbObj *o)
{
    const HleFmtInfo *fi = o && o->d.pitch && !o->owner ? hle_fmt_info(o->d.xfmt) : NULL;
    const bool colour = fi && !(fi->flags & (HLE_FI_DEPTH | HLE_FI_DXT));
    hle_barrier_set_stale(colour ? o->d.pa : 0, colour ? o->d.pitch * o->d.h : 0, front_fill);
}

static void shown_part(const PbObj *o, uint32_t ax, uint32_t ay, uint32_t *w, uint32_t *h);

/* FLIP_INCREMENT_WRITE: the frame in the colour target is done; it goes to
 * the display (D3D's vblank handler shows it there too). The display scans
 * out D3D's back buffer, whatever is bound: a target smaller than the
 * display both ways can't be the frame, and the last one bound that covers
 * it, drawn since the swap before, is shown instead. Double-S.T.E.A.L 2
 * binds a 32 x 16 target after its frame, before its Present, and that went
 * on screen, black, for every frame. */
/* The display's last start addresses (hle_pb_flipped): the frame buffers
 * the scanout reads */
static uint32_t g_disp_starts[4];

static bool display_start(uint32_t pa)
{
    for (unsigned i = 0; i < ARRAY_SIZE(g_disp_starts); i++) {
        if (pa && __atomic_load_n(&g_disp_starts[i], __ATOMIC_ACQUIRE) == pa) {
            return true;
        }
    }
    return false;
}

/* The frame buffer at pa as the scanout reads it: the video mode's format
 * and pitch, the display's size. A title's D3D Present moves the colour
 * offset to its next back buffer and leaves the format bound before it:
 * Aquaman: Battle for Atlantis draws into a 256 x 256 swizzled texture,
 * then copies its Bink movies' frames into the back buffers on the CPU and
 * presents them with no draw, and the 256 x 256 view of each back buffer
 * went to the display, black. Only at an address the display started at;
 * that layout's object when one is there or the CPU wrote the memory (its
 * writes kept for rt_cpu_sync), else 0. */
static uint32_t scanout_object(uint32_t pa)
{
    uint32_t pitch, xfmt;
    unsigned hz;
    hle_pb_display_mode_get(&pitch, &xfmt, &hz, NULL);
    const HleFmtInfo *fi = pitch ? hle_fmt_info(xfmt) : NULL;
    const uint32_t w = g_pd.disp_w, h = g_pd.disp_h;
    if (!fi || (fi->flags & (HLE_FI_DEPTH | HLE_FI_DXT)) || pitch < w * (fi->bpp / 8) || !h ||
        !display_start(pa)) {
        return 0;
    }
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        const HleSurfDesc *d = &g_pd.objs[i].d;
        if (d->pa == pa && hle_xfmt_alpha(d->xfmt) == hle_xfmt_alpha(xfmt) && d->pitch == pitch && d->w == w &&
            d->h >= h && !g_pd.objs[i].owner) {
            return g_pd.objs[i].id;
        }
    }
    if (!hle_mem_written(pa, pitch * h)) {
        return 0;
    }
    const uint32_t id = object(pa, xfmt, pitch, w, h);
    hle_mem_mark_written(pa, pitch * h);
    return id;
}

/* A frame buffer's layout: the video mode's, or with the mode unknown (a
 * state loaded: the title set it before) any colour layout that isn't
 * swizzled */
static bool fb_layout(const PbObj *o, uint32_t pitch, uint32_t xfmt)
{
    if (pitch) {
        return hle_xfmt_alpha(o->d.xfmt) == hle_xfmt_alpha(xfmt) && o->d.pitch == pitch;
    }
    const HleFmtInfo *fi = o->d.pitch ? hle_fmt_info(o->d.xfmt) : NULL;
    return fi && !(fi->flags & (HLE_FI_DEPTH | HLE_FI_DXT));
}

/* The frame buffer finished after the target bound at a swap: one the
 * display starts at, drawn since the swap before and after the bound
 * target's last draw (the newest such), when the bound one is no frame
 * buffer. D3D's Present flips its back buffer, whatever is bound: Area 51
 * copies its scene into the frame buffer, draws its HUD and menus over it
 * there, then binds its scene target again for the next frame before the
 * Present, and the scene went on screen without them (#471). Draws over a
 * part of the bound target after the frame buffer's don't count: with a
 * monitor in sight Area 51 then draws the monitor's picture into a 256 x 128
 * corner of its scene target and copies it to the monitor's texture, and the
 * scene went on screen with that picture in its corner, without the HUD
 * (#765). NULL: the bound target is the frame. */
static PbObj *frame_after(const PbObj *bound)
{
    uint32_t pitch, xfmt;
    unsigned hz;
    hle_pb_display_mode_get(&pitch, &xfmt, &hz, NULL);
    if (!bound || display_start(bound->d.pa)) {
        return NULL;
    }
    const uint64_t bw = bound->part_last == bound->written ? bound->whole_last : bound->written;
    PbObj *best = NULL;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *o = &g_pd.objs[i];
        if (o != bound && !o->owner && o->written > g_pd.swap_wseq && o->written > bw &&
            fb_layout(o, pitch, xfmt) && covers_display(o) && display_start(o->d.pa) &&
            (!best || o->written > best->written)) {
            best = o;
        }
    }
    return best;
}

/* ---- a movie on screen ----
 * Under a widescreen patch a frame is shown 16:9, and the title's movies,
 * 4:3 pictures over the whole frame that no patch touches, came out wide
 * (#898): the presenter shows a movie's frames in the shape they have
 * without the patch (app/present.c place). A movie's frame shows nothing
 * but 2D draws (flat2d), a picture whose pixels the CPU wrote covering it (a
 * texture's, a target's or the overlay), and more of them there, each within
 * MOVIE_GAP of the one before: from the third one on (from the first when it
 * is in YUV, as no still is), to the first frame without it or with something
 * 3D on it. A still is written once, or once for each of two buffers (XIII's
 * at its start, 12 ms apart); the last picture of a movie stays its as long as
 * it is shown, one in YUV or written over an earlier one, and the title screen
 * after it, in a texture of its own, is none of its from its first frame.
 * Looked for only under such a patch (hle_pbd_movies). */
void hle_pbd_movies(bool on)
{
    __atomic_store_n(&g_movies, on, __ATOMIC_RELAXED);
}

/* the CPU wrote picture p, taken now */
static void movie_pic(PbPic *p)
{
    p->again = p->run == g_mov.run;
    p->run = g_mov.run;
    p->frame = g_mov.frame;
}

static void movie_cover(unsigned i, float area, const float lo[2], const float hi[2])
{
    const bool first = g_mov.part[i].area <= 0.0f;
    for (unsigned a = 0; a < 2; a++) {
        g_mov.part[i].lo[a] = first ? lo[a] : MIN(g_mov.part[i].lo[a], lo[a]);
        g_mov.part[i].hi[a] = first ? hi[a] : MAX(g_mov.part[i].hi[a], hi[a]);
    }
    g_mov.part[i].area += area;
}

/* part i of a w x h frame: most of its width or height, and of its pixels */
static bool movie_covers(unsigned i, float w, float h)
{
    return g_mov.part[i].area >= 0.4f * w * h && (g_mov.part[i].hi[0] - g_mov.part[i].lo[0] >= 0.9f * w ||
                                                  g_mov.part[i].hi[1] - g_mov.part[i].lo[1] >= 0.9f * h);
}

/* Whether the frame about to be shown, o, is a movie's; the next one starts. */
static bool movie_frame(const PbObj *o)
{
    if (!__atomic_load_n(&g_movies, __ATOMIC_RELAXED) || !o) {
        return false;
    }
    const float w = (float)o->d.w, h = (float)(g_pd.disp_h ? MIN(o->d.h, g_pd.disp_h * MAX(g_pd.shown_ay, 1u)) : o->d.h);
    if (o->pic.run == g_mov.run) {          /* the CPU writes the frame itself */
        const float lo[2] = { 0.0f, 0.0f }, hi[2] = { w, (float)o->pic_rows };
        movie_cover(0, w * hi[1], lo, hi);
        if (o->pic.frame == g_mov.frame) {
            movie_cover(1, w * hi[1], lo, hi);
        }
        g_mov.again |= o->pic.again;
    }
    const int64_t now = hle_now_ns();
    const bool was = g_mov.now, over = g_mov.overlay && !(g_mov.overlay_keyed && g_mov.deep);
    if (over || (!g_mov.deep && movie_covers(0, w, h))) {
        if (g_mov.round && !over && !g_mov.again && !g_mov.yuv) {
            g_mov.now = g_mov.round = false;    /* a picture of no movie's, or the next one's first */
            g_mov.n = 0;
            g_mov.run++;
        }
        if (over || movie_covers(1, w, h)) {
            g_mov.n = now - g_mov.last_ns <= MOVIE_GAP_NS ? g_mov.n + 1 : 1;
            g_mov.last_ns = now;
            g_mov.now |= over || g_mov.yuv || g_mov.n > 2;
        } else if (!g_mov.again && !g_mov.yuv && now - g_mov.last_ns > MOVIE_HOLD_NS) {
            g_mov.now = false;
        }
        g_mov.round |= g_mov.now && g_mov.again;
    } else {
        g_mov.now = g_mov.round = false;
        g_mov.n = 0;
        g_mov.run++;
    }
    if (g_mov.now != was) {
        HLE_RUN_STATIC(unsigned, s_told, 0)
        if (s_told++ < 16) {
            hle_log("xbased-hle-pb", "movie: %s (first 16 logged)", g_mov.now ? "the frame shown is one's, in its own "
                    "shape from here" : "over, the widescreen patch's shape again");
        }
    }
    g_mov.frame++;
    g_mov.deep = g_mov.again = g_mov.yuv = false;
    g_mov.verts = 0;
    memset(g_mov.part, 0, sizeof(g_mov.part));
    return g_mov.now;
}

static void owners_release(void);
static void fps_log(void);

/* The frame just swapped at pa, its flip come a moment before it with none
 * waiting: its trap's handler done, the title's vblank handler flipped it
 * while the decoder was on its way from the trap to its swap. Shown now, as
 * that flip's (hle_pb_flipped left it for here). Lost, the frame before
 * stayed on screen, and every one after was shown a flip late (Project 8 and
 * other titles that flip at their vblanks). */
#define OWED_NS 3000000ll               /* no older: another frame's */

static void flip_owed(uint32_t pa)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);        /* (the frame in, then the flip looked for: hle_pb_flipped) */
    if (!__atomic_load_n(&g_pd.owed_ns, __ATOMIC_RELAXED)) {
        return;
    }
    const int64_t owed = __atomic_exchange_n(&g_pd.owed_ns, 0, __ATOMIC_ACQ_REL), now = hle_now_ns();
    const uint64_t due = g_pd.owed_due;
    HleFlipqFrame f;
    if (!owed || now - owed > OWED_NS || g_pd.owed_pa != pa || !hle_flipq_take(&g_pd.fq, pa, false, false, &f)) {
        return;
    }
    __atomic_store_n(&g_pd.flipped_ns, now, __ATOMIC_RELAXED);
    hle_pb_frame_flipped();
    hle_hitch_frame(f.id, HLE_FR_FLIP);
    hle_disp_present_at(f.id, due);
    fps_log();
    g_pd.shown++;
}

static void swap(void)
{
    sync_rt();
    if (!g_pd.rt) {
        return;
    }
    if (g_restored_display) {
        restored_display();
    }
    uint32_t id = g_pd.rt, ax = g_pd.aa_x, ay = g_pd.aa_y;
    PbObj *fo = g_pd.rt_obj;
    if (fo && g_disp_moded && g_pd.disp_w && g_pd.disp_h && fo->d.w < g_pd.disp_w &&
        fo->d.h < g_pd.disp_h) {
        PbObj *f = obj_of(g_pd.frame_rt);
        const uint32_t so = f && f->written > g_pd.swap_wseq ? 0 : scanout_object(fo->d.pa);
        if (so) {
            HLE_RUN_STATIC(bool, s_logged, 0)
            if (!s_logged) {
                s_logged = true;
                hle_log("xbased-hle-pb", "swap: frame buffer %08x shown as the video mode lays it out "
                        "(bound as %ux%u)", fo->d.pa, fo->d.w, fo->d.h);
            }
            id = so;
            fo = obj_of(so);
            ax = ay = 1;
        } else if (f && f->written > g_pd.swap_wseq) {
            id = g_pd.frame_rt;
            fo = f;
            ax = g_pd.frame_aa_x;
            ay = g_pd.frame_aa_y;
        }
    }
    /* an antialiased target bound is shown as it is (D3D filters it into the
     * frame buffer itself) */
    PbObj *fb = ax == 1 && ay == 1 ? frame_after(fo) : NULL;
    if (fb) {
        HLE_RUN_STATIC(bool, s_logged, 0)
        if (!s_logged) {
            s_logged = true;
            hle_log("xbased-hle-pb", "swap: frame buffer %08x drawn after the target bound (%08x %ux%u): "
                    "shown", fb->d.pa, fo->d.pa, fo->d.w, fo->d.h);
        }
        id = fb->id;
        fo = fb;
    }
    coh_shown(fo);                          /* the front buffer's path keeps its memory */
    rt_cpu_sync(id);
    front_stale(fo);
    g_pd.rt_fresh = true;
    if (rtlog_on()) {
        hle_log("xbased-hle-pb", "swap %llu: shows %u, %u bound (clears %llu draws %llu)",
                (unsigned long long)g_pd.swaps + 1, id, g_pd.rt, (unsigned long long)g_pd.clears,
                (unsigned long long)g_pd.draws);
    }
    g_pd.shown_id = id;
    g_pd.shown_ax = ax;
    g_pd.shown_ay = ay;
    __atomic_store_n(&g_pd.shown_ns, hle_now_ns(), __ATOMIC_RELAXED);
    g_pd.shown_written = fo ? fo->written : 0;
    HleCmdSwap *c = begin(HLE_OP_SWAP, sizeof(*c));
    c->value = hle_fe_next_value();
    const uint64_t frame_value = c->value;
    c->swap_id = ++g_pd.swap_ids;
    shown_part(fo, ax, ay, &c->src_w, &c->src_h);
    g_pd.swaps++;
    g_pd.epoch++;
    g_pd.kick_ns = hle_now_ns();
    __atomic_store_n(&g_pd.swap_ns, g_pd.kick_ns, __ATOMIC_RELAXED);
    g_pd.vis_unsent = false;                /* a swap submits */
    const uint32_t pa = fo ? fo->d.pa : 0;
    c->surf = id;
    c->pa = pa;
    c->black = g_pd.blank;
    c->movie = movie_frame(fo);
    hle_hitch_pb_swap(c->swap_id);          /* before the back end stamps its stages */
    hle_fe_commit();
    const uint32_t flipped = __atomic_exchange_n(&g_pd.flipped_pa, 0, __ATOMIC_ACQ_REL);
    hle_flipq_put(&g_pd.fq, c->swap_id, pa, hle_now_ns(), pa && flipped == pa);
    flip_owed(pa);
    g_pd.swap_wseq = g_pd.wseq;
    __atomic_store_n(&g_pd.ahead_pa, 0, __ATOMIC_RELEASE);
    frame_behind(frame_value);
    owners_release();
}

void hle_pbd_trap(void)
{
    const PbObj *o = g_pd.on ? g_pd.rt_obj : NULL;
    __atomic_store_n(&g_pd.ahead_pa, o && o->written > g_pd.swap_wseq ? o->d.pa : 0, __ATOMIC_RELEASE);
}

static uint32_t object_at(uint32_t pa);

static int64_t g_frame_us = 33333;      /* the game's frame time, smoothed (atomic) */

int64_t hle_pbd_frame_us(void)
{
    return __atomic_load_n(&g_frame_us, __ATOMIC_RELAXED);
}

/* A frame presented: the frame rate in the log every 5 s (perf A/B from the
 * log: xbased-hle-fps), and the game's frame time (a pause or a load's gap
 * left out). */
static void fps_log(void)
{
    HLE_RUN_STATIC(int64_t, s_t0, 0)
    HLE_RUN_STATIC(int64_t, s_last, 0)
    HLE_RUN_STATIC(unsigned, s_n, 0)
    HLE_RUN_STATIC(unsigned, s_n0, 0)
    const int64_t now = g_get_monotonic_time();
    if (s_last && now - s_last < 200000) {
        const int64_t f = __atomic_load_n(&g_frame_us, __ATOMIC_RELAXED);
        __atomic_store_n(&g_frame_us, f + (now - s_last - f) / 8, __ATOMIC_RELAXED);
    }
    s_last = now;
    s_n++;
    if (!s_t0) {
        s_t0 = now;
        s_n0 = s_n;
    } else if (now - s_t0 >= 5000000) {
        hle_log("xbased-hle-fps", "%.1f fps (%u frames in %.2f s)",
                (s_n - s_n0) * 1e6 / (double)(now - s_t0), s_n - s_n0, (now - s_t0) / 1e6);
        s_t0 = now;
        s_n0 = s_n;
    }
}

/* The part of object o the display shows: as many of its pixels from its top
 * left as the display has (ax x ay samples each: an antialiased target's),
 * as the NV2A's scanout reads them; it scales nothing. A frame buffer made
 * taller than the frame (a surface as wide as the display is as tall as it,
 * and Hunter: The Reckoning - Redeemer's display was its 640 x 960 back
 * buffer until it set its video mode) shows its frame, not all of itself
 * squeezed into the display. Whole when it is no bigger, or while the
 * display's size is a guess (no video mode known: the first target bound). */
static void shown_part(const PbObj *o, uint32_t ax, uint32_t ay, uint32_t *w, uint32_t *h)
{
    const bool crop = o && g_disp_moded && g_pd.disp_w && g_pd.disp_h;
    *w = crop ? MIN(g_pd.disp_w * MAX(ax, 1u), o->d.w) : 0;
    *h = crop ? MIN(g_pd.disp_h * MAX(ay, 1u) / (g_disp_half ? 2 : 1), o->d.h) : 0;
}

/* A state loaded into a title that draws nothing: a still screen that waits
 * for a button, a loader with its picture up. No target was bound since, so
 * there is neither a device nor a frame buffer, but the display goes on
 * scanning out the one it pointed at, its picture in memory (hle_pbd_park).
 * It stayed black (or on the picture of the run before) until the title drew
 * again. Not for a state that doesn't know the video mode (before v3), nor
 * for a frame of half its pitch (g_disp_half). */
static void restored_frame(void)
{
    const uint32_t pa = hle_host_gpu_reg(NV_PCRTC_START) & 0x0FFFFFFFu;
    uint32_t pitch, xfmt, w, h, seq;
    unsigned hz;
    if (g_pd.swaps >= g_restored_until || hle_now_ns() - g_restored_ns < SCAN_IDLE_NS || !pa ||
        !mode_size(g_saved_disp.h, &w, &h, &seq)) {
        return;
    }
    hle_pb_display_mode_get(&pitch, &xfmt, &hz, NULL);
    const HleFmtInfo *fi = hle_fmt_info(xfmt);
    if (!fi || pitch < w * (fi->bpp / 8) || pa + (uint64_t)pitch * h > hle_ram_size()) {
        return;
    }
    device(w, h);
    object(pa, xfmt, pitch, g_pd.disp_w, g_pd.disp_h);
}

/* The frame on screen: the object last presented, or, none yet, the target
 * at the display's start (taken as shown, nothing of it presented): a
 * savestate loaded into a title that doesn't flip, its display set before
 * it was saved, presented nothing again (Delta Force: Black Hawk Down's
 * menus and briefings, #520). */
static uint32_t on_screen(void)
{
    if (!g_pd.shown_id && !g_pd.device && !g_pd.blank) {
        restored_frame();
    }
    if (!g_pd.shown_id && g_pd.device) {
        const uint32_t id = object_at(hle_host_gpu_reg(NV_PCRTC_START) & 0x0FFFFFFFu);
        const PbObj *o = obj_of(id);
        if (o && o->d.pitch) {
            g_pd.shown_id = id;
            g_pd.shown_ax = g_pd.shown_ay = 1;
            g_pd.shown_written = 0;
            hle_log("xbased-hle-pb", "frame on screen: %u (%08x %ux%u), the display's start, nothing presented yet",
                    id, o->d.pa, o->d.w, o->d.h);
        }
    }
    return g_pd.shown_id;
}

/* id goes on screen as it is now, with no flip: the display scans out the
 * memory it points at (due_ns: the vblank it is on screen from, 0 as it
 * comes) */
static void present_at(uint32_t id, uint64_t due_ns)
{
    const PbObj *o = obj_of(id);
    /* the frame shown again keeps its antialiasing (a swap's frame needn't be
     * the target bound) */
    const uint32_t ax = id == g_pd.shown_id ? g_pd.shown_ax : id == g_pd.rt ? g_pd.aa_x : 1;
    const uint32_t ay = id == g_pd.shown_id ? g_pd.shown_ay : id == g_pd.rt ? g_pd.aa_y : 1;
    g_pd.shown_id = id;
    g_pd.shown_ax = ax;
    g_pd.shown_ay = ay;
    __atomic_store_n(&g_pd.shown_ns, hle_now_ns(), __ATOMIC_RELAXED);
    g_pd.shown_written = o ? o->written : 0;
    HleCmdSwap *c = begin(HLE_OP_SWAP, sizeof(*c));
    c->value = hle_fe_next_value();
    const uint64_t frame_value = c->value;
    c->swap_id = ++g_pd.swap_ids;
    const uint32_t swap_id = c->swap_id;
    c->surf = id;
    c->pa = 0;
    c->black = g_pd.blank;
    /* (shown again as the next frame is drawn: the last one's answer, unless
     * the CPU just wrote it) */
    c->movie = o && o->pic.run == g_mov.run && o->pic.frame == g_mov.frame ? movie_frame(o) : g_mov.now;
    shown_part(o, ax, ay, &c->src_w, &c->src_h);
    hle_hitch_pb_swap(c->swap_id);
    hle_hitch_frame(c->swap_id, HLE_FR_FLIP);   /* shown as it is set */
    hle_fe_commit();
    g_pd.kick_ns = hle_now_ns();
    g_pd.vis_unsent = false;
    hle_disp_present_at(swap_id, due_ns);   /* applies once the back end writes it */
    fps_log();
    g_pd.epoch++;
    frame_behind(frame_value);
}

static void present_now(uint32_t id)
{
    present_at(id, 0);
}

bool hle_pbd_flip_due(void)
{
    if (!g_pd.on || hle_flipq_empty(&g_pd.fq)) {
        return false;
    }
    const int64_t t = __atomic_load_n(&g_pd.flipped_ns, __ATOMIC_RELAXED);
    return t && hle_now_ns() - t < 1000000000;
}

void hle_pbd_display(uint32_t pa, bool flip)
{
    if (!g_pd.on) {
        return;
    }
    if (flip || g_pd.swaps != g_pd.swaps_seen) {
        /* D3D's flip: its vblank handler presents. A swap waited for it when
         * the start was written (flip), or one came since the last start.
         * The decoder a frame ahead (the next swap in before this start)
         * made the second test miss the start of the frame after: that
         * presented the render target again, half drawn, as a frame of its
         * own (PGR2's menus every few seconds: a front the UI never shows). */
        g_pd.swaps_seen = g_pd.swaps;
        return;
    }
    uint32_t id = object_at(pa & 0x0FFFFFFFu);
    if (!id) {
        HLE_RUN_STATIC(unsigned, s_logged, 0)
        if (s_logged++ < 4) {
            hle_log("xbased-hle-pb", "display start %08x: no render target there (not shown)", pa);
        }
        return;
    }
    /* the object shown, nothing new in it: the display already shows that
     * memory (a write of PCRTC_START's value again changes nothing). D3D
     * 3925's vblank handler writes it after a flip, and PGR1 once more:
     * each frame was presented twice. */
    PbObj *o = obj_of(id);
    coh_shown(o);
    if (!rt_cpu_sync(id) && id == g_pd.shown_id && o && o->written == g_pd.shown_written) {
        g_pd.display_repeats++;
        return;
    }
    if (rtlog_on()) {
        hle_log("xbased-hle-pb", "display %08x: shows %u after swap %llu (was %u)", pa, id,
                (unsigned long long)g_pd.swaps, g_pd.shown_id);
    }
    present_now(id);
    g_pd.pcrtc_presents++;
}

/* A swap whose flip came before it (hle_pb_flipped) and no flip since, the
 * title idle: the frame the console shows, presented (the newest such; the
 * ones before it go). Heroes draws its tutorial prompts once over the scene
 * and waits on a button: no flip came to present them. */
static bool present_flipped(void)
{
    uint32_t id;
    if (!hle_flipq_take_flipped(&g_pd.fq, &id)) {
        return false;
    }
    __atomic_store_n(&g_pd.shown_ns, hle_now_ns(), __ATOMIC_RELAXED);
    hle_pb_frame_flipped();
    hle_hitch_frame(id, HLE_FR_FLIP);
    hle_disp_present_at(id, hle_host_flip_vblank_ns());  /* this vblank's scanout shows it: due then, as a flip's */
    fps_log();
    if (g_pd.flipped_presents++ < 4) {
        hle_log("xbased-hle-pb", "scanout: swap %u, flipped before it came, had no flip since: shown "
                "(first 4 logged)", id);
    }
    return true;
}

uint32_t hle_pbd_frames_taken(void)
{
    return hle_flipq_tail(&g_pd.fq);
}

uint32_t hle_pbd_frames_swapped(void)
{
    return hle_flipq_head(&g_pd.fq);
}

/* The scanout's look at the frame on screen (hle_pbd_scanout), at a vblank:
 * after 100 ms with nothing presented, or at each vblank once the title
 * hasn't flipped for half a second. A title drawing into the frame on screen
 * between its vblank waits shows each picture at the vblank after it then:
 * Delta Force: Black Hawk Down's mission briefing, drawn by a thread of its
 * own, its text typed out a letter a frame, ran at 9 fps (#520). Counted from
 * the decoder's start when nothing was presented yet. */
bool hle_pbd_scan_due(void)
{
    const int64_t s = __atomic_load_n(&g_pd.shown_ns, __ATOMIC_RELAXED), now = hle_now_ns();
    const int64_t t = s ? s : g_pd.start_ns;
    const int64_t idle = now - __atomic_load_n(&g_pd.swap_ns, __ATOMIC_RELAXED) > NOFLIP_NS ? SCAN_NOFLIP_NS :
                                                                                         SCAN_IDLE_NS;
    return g_pd.on && t && now - t > idle;
}

void hle_pbd_scanout(void)
{
    if (rtlog_on() && g_pd.on) {
        HLE_RUN_STATIC(int64_t, s_logged_for, 0) /* once an idle period */
        const PbObj *o = obj_of(g_pd.shown_id);
        if (s_logged_for != g_pd.shown_ns) {
            s_logged_for = g_pd.shown_ns;
            hle_log("xbased-hle-pb", "scanout check: shown %u (%08x %ux%u) idle %lld ms, flips pending %u",
                    g_pd.shown_id, o ? o->d.pa : 0, o ? o->d.w : 0, o ? o->d.h : 0,
                    (long long)((hle_now_ns() - g_pd.shown_ns) / 1000000),
                    hle_flipq_head(&g_pd.fq) - hle_flipq_tail(&g_pd.fq));
        }
    }
    if (!g_pd.on || !hle_pbd_scan_due() || !on_screen()) {
        return;
    }
    if (present_flipped() || g_pd.blank) {
        return;                             /* (blanked: nothing of it on screen) */
    }
    /* What the CPU wrote there (not a target the CPU uses from now on: its
     * unbinds aren't written back), or what the GPU drew there since it was
     * shown: front-buffer rendering, Conker's "Loading..." screen while its
     * level loads, drawn into the frame on screen with no flip). A frame
     * buffer the coherence keeps (every colour target's, for a title that
     * drives the chip itself) takes the CPU's writes from its memory:
     * rt_cpu_upload passes over those, and Insignia's Setup Assistant, its
     * screens drawn with the CPU into the frame buffer it set the mode with,
     * showed its first frame (black) for good. */
    const bool cpu = rt_cpu_upload(g_pd.shown_id, false) || coh_take_mem(obj_of(g_pd.shown_id));
    const PbObj *so = obj_of(g_pd.shown_id);
    const bool gpu = !cpu && so && so->written != g_pd.shown_written;
    if (!cpu && !gpu) {
        return;
    }
    /* swaps still waiting for their flip this long get none: D3D shows the
     * frame of a display mode change itself (AvSetDisplayMode with it, no
     * vblank flip), as Midtown Madness 3's last one before its loading
     * prompt. This present supersedes them; a late flip of one would bring
     * the older frame back. */
    hle_flipq_drop(&g_pd.fq);
    if (g_pd.scan_presents++ < 4) {
        hle_log("xbased-hle-pb", "scanout: the %s wrote the frame on screen (%u) and the title doesn't "
                "flip: shown again (first 4 logged)", cpu ? "CPU" : "GPU", g_pd.shown_id);
    }
    present_now(g_pd.shown_id);
}

/* AV_OPTION_BLANK_SCREEN: the console's output black from then on, until the
 * title turns it on again, whatever its display scans out. D3D blanks it
 * before it frees its frame buffers to make them again (Reset, a new device)
 * and turns it on with the new display mode: Max Payne frees its first front
 * buffer that way as it starts its intro movie, the memory went to its
 * loader's buffers while it was still the display's, and their data came up
 * as stripes over the screen for a moment, black on the console. */
void hle_pbd_blank(bool on)
{
    if (!g_pd.on || on == g_pd.blank) {
        return;
    }
    g_pd.blank = on;
    HLE_RUN_STATIC(unsigned, s_logged, 0)
    if (s_logged++ < 8) {
        hle_log("xbased-hle-pb", "display %s by the title (first 8 logged)", on ? "blanked" : "on again");
    }
    /* black now; on again, the frame on screen back unless the title freed
     * its memory meanwhile (the next frame presented shows then) */
    const uint32_t id = on_screen();
    const PbObj *o = obj_of(id);
    if (o && (on || !obj_freed(o))) {
        present_now(id);
    }
}

bool hle_pbd_blanked(void)
{
    return g_pd.blank;
}

void hle_pbd_cpu_display(uint32_t pa)
{
    uint32_t pitch, xfmt, w, h, seq;
    unsigned hz;
    if (!g_pd.on) {
        return;
    }
    if (g_pd.device) {
        /* D3D's own frames are flipped. A mode set that points the display
         * at another of its targets, once a frame was shown, is what the
         * console scans out from then on: D3DDevice_PersistDisplay's copy of
         * the front buffer, drawn by the GPU into memory the title keeps
         * (MmPersistContiguousMemory), shown while the device is released
         * and the title loads. Republic Commando's legal screen (#398): the
         * front buffer stayed on screen, and the loader's code and data,
         * written over its memory, came up as the picture. */
        const uint32_t id = object_at(pa & 0x0FFFFFFFu);
        PbObj *o = obj_of(id);
        const PbObj *so = obj_of(g_pd.shown_id);
        if (o && so && id != g_pd.shown_id && so->d.pa != o->d.pa) {
            coh_shown(o);
            present_now(id);
            hle_log("xbased-hle-pb", "display mode with frame buffer %08x: shows %u (%ux%u), a target of its own",
                    pa, id, o->d.w, o->d.h);
        }
        return;
    }
    hle_pb_display_mode_get(&pitch, &xfmt, &hz, NULL);
    if (!mode_size(0, &w, &h, &seq)) {
        hle_log("xbased-hle-pb", "frame buffer %08x: no video mode it fits (pitch %u format %02x): not shown", pa,
                pitch, xfmt);
        return;
    }
    device(w, h);
    const uint32_t id = object(pa & 0x0FFFFFFFu, xfmt, pitch, w, h);
    PbObj *o = obj_of(id);
    if (!o) {
        return;
    }
    /* the front buffer's path, as a swap's (coh_shown): kept by the
     * coherence instead, the frame buffer's memory was never newer than its
     * image to the scanout (rt_cpu_upload), and Insignia's Setup Assistant
     * showed its first frame for good */
    coh_shown(o);
    uint32_t len;
    if (coh_managed(o, &len)) {
        coh_take(o, len);       /* (what the CPU writes there from now on: newer, coh_take_mem) */
    } else {
        rt_upload(o, id, false);
    }
    present_now(id);
    hle_log("xbased-hle-pb", "frame buffer %08x %ux%u format %02x: the title draws it with the CPU (no GPU device), "
            "shown as written", pa, w, h, xfmt);
}

void hle_pbd_gamma(const uint8_t rgb[3][256])
{
    if (!g_pd.on) {
        return;
    }
    HleCmdGamma *c = begin(HLE_OP_GAMMA, sizeof(*c));
    memcpy(c->rgb, rgb, sizeof(c->rgb));
    hle_fe_commit();
    HLE_RUN_STATIC(unsigned, s_logged, 0)
    if (s_logged++ < 4) {
        hle_log("xbased-hle-pb", "gamma ramp r=%u,%u,%u,%u g=%u,%u b=%u,%u", rgb[0][0], rgb[0][64],
                rgb[0][128], rgb[0][255], rgb[1][128], rgb[1][255], rgb[2][128], rgb[2][255]);
    }
}

/* The overlay's colour key (NV_PVIDEO_FORMAT_DISPLAY, bit 20): the CRTC
 * shows the overlay only where the frame buffer's pixel is NV_PVIDEO_COLOR_KEY,
 * a value in the frame's own format (its alpha left out, as xemu does: the
 * pixels have none to match). SeaBlade plays its menus' background as an
 * overlay movie under the menu, keyed on black: drawn over the whole frame,
 * the movie hid the menu's text (#456). */
static void overlay_key(HleCmdOverlay *c, const HleSurfDesc *sd)
{
    const uint32_t fmt = hle_host_gpu_reg(0x008958), k = hle_host_gpu_reg(0x008B00);
    c->ckey = (fmt >> 20) & 1;
    if (!c->ckey) {
        return;
    }
    const HleFmtInfo *fi = sd ? hle_fmt_info(sd->xfmt) : NULL;
    unsigned bits[3] = { 8, 8, 8 }, shift[3] = { 16, 8, 0 };
    if (fi && fi->bpp == 16) {
        const bool r565 = sd->xfmt == 0x05 || sd->xfmt == 0x11;
        bits[0] = 5, bits[1] = r565 ? 6 : 5, bits[2] = 5;
        shift[0] = r565 ? 11 : 10, shift[1] = 5, shift[2] = 0;
    }
    for (unsigned i = 0; i < 3; i++) {
        const float top = (float)((1u << bits[i]) - 1);
        c->key[i] = (float)((k >> shift[i]) & ((1u << bits[i]) - 1)) / top;
        c->tol[i] = 0.5f / top;
    }
    HLE_RUN_STATIC(uint32_t, s_logged, UINT32_MAX)
    if (s_logged != k) {
        s_logged = k;
        hle_log("xbased-hle-pb", "overlay: colour key %08x (%u bits a pixel): shown only over the frame's "
                "pixels of it", k, fi ? fi->bpp : 32);
    }
}

void hle_pbd_overlay(bool show)
{
    if (!g_pd.on || !g_pd.device) {
        return;
    }
    const uint32_t size_in = hle_host_gpu_reg(0x008928);
    const bool on = show && size_in != 0xFFFFFFFFu;
    uint32_t w = 0, h = 0, off = HLE_ARENA_FULL;
    int32_t src[4], dst[4];
    if (on) {
        const uint32_t base = hle_host_gpu_reg(0x008900), offset = hle_host_gpu_reg(0x008920);
        const uint32_t fmt = hle_host_gpu_reg(0x008958), pitch = fmt & 0x1FFF;
        const uint32_t pout = hle_host_gpu_reg(0x008948), sout = hle_host_gpu_reg(0x008950);
        const uint32_t ow = sout & 0xFFF, oh = (sout >> 16) & 0xFFF;
        uint32_t iw = size_in & 0x7FF, ih = (size_in >> 16) & 0x7FF;
        /* The source's texels an output pixel steps over (DS_DX, DT_DY: 12.20,
         * 1 << 20 unity) and where it starts (POINT_IN: s in sixteenths, t in
         * eighths): UpdateOverlay's source rectangle scaled into its
         * destination, as xemu measured on a console (pvideo_calculate_scale:
         * the last output pixel's source rounded, plus one, over the output).
         * Larger than the output, SIZE_IN is capped to what the scale reaches
         * (0xFFFFFFFF there at a teardown). A source larger than its output
         * was cropped here, not scaled down. */
        const uint32_t dsdx = hle_host_gpu_reg(0x008938), dtdy = hle_host_gpu_reg(0x008940);
        const uint32_t pin = hle_host_gpu_reg(0x008930);
        const float scx = dsdx == 0x100000u || !ow ? 1.0f :
                          (floorf((float)dsdx * (float)(ow - 1) / 1048576.0f + 0.5f) + 1.0f) / (float)ow;
        const float scy = dtdy == 0x100000u || !oh ? 1.0f :
                          (floorf((float)dtdy * (float)(oh - 1) / 1048576.0f + 0.5f) + 1.0f) / (float)oh;
        if (ow && iw > ow) {
            iw = (uint32_t)floorf((float)ow * scx + 0.5f);
        }
        if (oh && ih > oh) {
            ih = (uint32_t)floorf((float)oh * scy + 0.5f);
        }
        iw = MIN(iw, 0x7FFu);
        ih = MIN(ih, 0x7FFu);
        const float s0 = (float)(pin & 0x7FFF) / 16.0f, t0 = (float)((pin >> 17) & 0x7FFF) / 8.0f;
        /* a linear YUY2 (CR8YB8CB8YA8) or UYVY surface's header words */
        const uint32_t code = ((fmt >> 16) & 3) == 1 ? HLE_XFMT_YUY2 : HLE_XFMT_UYVY;
        const uint32_t hdr[6] = { HLE_COMMON_TYPE_SURFACE | 1, (base + offset) & 0x0FFFFFFFu, 0,
                                 0x00010029u | code << 8,
                                 (MAX(iw, 1u) - 1) | (MAX(ih, 1u) - 1) << HLE_SIZE_HEIGHT_SHIFT |
                                     (MAX(pitch, 64u) / 64 - 1) << HLE_SIZE_PITCH_SHIFT, MAX(pitch, 64u) };
        coh_pend_wait((base + offset) & 0x0FFFFFFFu, MAX(pitch, 64u) * ih);   /* a copy queued into it lands first */
        off = iw && ih ? hle_draw_overlay_upload(hdr, &w, &h) : HLE_ARENA_FULL;
        src[0] = (int32_t)s0;
        src[1] = (int32_t)t0;
        src[2] = ow ? (int32_t)lroundf(s0 + (float)ow * scx) : (int32_t)w;
        src[3] = oh ? (int32_t)lroundf(t0 + (float)oh * scy) : (int32_t)h;
        dst[0] = (int32_t)(pout & 0xFFF);
        dst[1] = (int32_t)((pout >> 16) & 0xFFF);
        dst[2] = dst[0] + (int32_t)ow;
        dst[3] = dst[1] + (int32_t)oh;
    }
    if (!on && !g_pd.overlay_on) {
        return;
    }
    if (on && off == HLE_ARENA_FULL) {
        return;                             /* not shown this time (logged by the upload) */
    }
    HleCmdOverlay *c = begin(HLE_OP_OVERLAY, sizeof(*c));
    memset(c, 0, sizeof(*c));
    c->on = on;
    if (on) {
        c->arena_off = off;
        c->w = w;
        c->h = h;
        memcpy(c->src, src, sizeof(src));
        memcpy(c->dst, dst, sizeof(dst));
    }
    const HleSurfDesc *sd = g_pd.shown_id ? object_desc(g_pd.shown_id) : NULL;
    c->fb_w = sd ? sd->w : 640;
    c->fb_h = sd ? sd->h : 480;
    if (on) {
        overlay_key(c, sd);
    }
    hle_fe_commit();
    g_pd.overlay_on = on;
    g_pd.overlays++;
    g_mov.overlay = on && ((uint32_t)(dst[2] - dst[0]) * 10 >= c->fb_w * 9 ||
                           (uint32_t)(dst[3] - dst[1]) * 10 >= c->fb_h * 9);
    g_mov.overlay_keyed = c->ckey;
    /* the overlay is scanned out with the frame on screen: a title that
     * plays a movie through it without flipping still shows it (as D3D
     * mode's UpdateOverlay does) */
    if (on && g_pd.shown_id && hle_now_ns() - g_pd.shown_ns > 50000000) {
        HleCmdSwap *s = begin(HLE_OP_SWAP, sizeof(*s));
        s->value = hle_fe_next_value();
        s->swap_id = ++g_pd.swap_ids;
        s->surf = g_pd.shown_id;
        s->pa = 0;
        s->black = g_pd.blank;
        s->movie = movie_frame(obj_of(g_pd.shown_id));
        shown_part(obj_of(g_pd.shown_id), g_pd.shown_ax, g_pd.shown_ay, &s->src_w, &s->src_h);
        hle_hitch_pb_swap(s->swap_id);      /* a frame to the monitor, not a gap */
        hle_hitch_frame(s->swap_id, HLE_FR_FLIP);
        hle_fe_commit();
        hle_disp_present(s->swap_id);
        fps_log();
        g_pd.epoch++;
    }
    HLE_RUN_STATIC(unsigned, s_logged, 0)
    if (s_logged++ < 4 || g_dlog_left > 0) {
        hle_log("xbased-hle-pb", "overlay %s: %ux%u -> %d,%d-%d,%d", on ? "on" : "off", w, h,
                on ? dst[0] : 0, on ? dst[1] : 0, on ? dst[2] : 0, on ? dst[3] : 0);
    }
}

/* A title's flips in its traps' handlers, before their frames' swaps: every
 * flip shows the frame before (flipq.h) until this long after the last. Each
 * change back costs a frame not shown, and the next such flip one shown
 * twice. */
#define LEAD_NS 30000000000ll

void hle_pb_flipped(uint32_t start)
{
    if (!g_pd.on) {
        return;
    }
    /* The display at the target being drawn: D3D's immediate flip, done by
     * its trap's handler before the frame's FLIP_INCREMENT_WRITE (Dungeons
     * & Dragons Heroes, Project Gotham Racing 2, Blinx). It still presents
     * the frame before, as below: the GPU here finishes a frame well after
     * the guest flips it, and that frame's lead keeps the cadence (shown at
     * their swaps, Blinx's 30 fps frames went on screen as each was written,
     * 9-14 ms on, and juddered). The swap that comes is marked flipped, for
     * when no flip follows it (hle_pbd_scanout). */
    const uint32_t pa = start & 0x0FFFFFFFu;
    HLE_RUN_STATIC(unsigned, s_next, 0)
    if (pa && !display_start(pa)) {
        __atomic_store_n(&g_disp_starts[s_next++ % ARRAY_SIZE(g_disp_starts)], pa, __ATOMIC_RELEASE);
    }
    const bool own = pa && __atomic_load_n(&g_pd.ahead_pa, __ATOMIC_ACQUIRE) == pa;
    const int64_t now = hle_now_ns();
    if (own) {
        __atomic_store_n(&g_pd.flipped_pa, pa, __ATOMIC_RELEASE);
    }
    const bool trap = hle_pb_in_trap();
    if (trap && (own || hle_pb_flip_ahead())) {
        g_pd.early_ns = now;
    }
    /* (hle_pbd_scanout may take frames out meanwhile) */
    const bool lead = g_pd.early_ns && now - g_pd.early_ns < LEAD_NS;
    HleFlipqFrame f;
    if (!hle_flipq_take(&g_pd.fq, pa, own, lead, &f)) {
        if (trap || !own) {
            return;                                 /* the frame before: none yet; or nothing we drew */
        }
        /* its frame is on its way: left for its swap (flip_owed), unless that
         * came in between */
        g_pd.owed_due = hle_host_flip_vblank_ns();
        g_pd.owed_pa = pa;
        __atomic_store_n(&g_pd.owed_ns, now, __ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (hle_flipq_empty(&g_pd.fq) || !__atomic_exchange_n(&g_pd.owed_ns, 0, __ATOMIC_ACQ_REL) ||
            !hle_flipq_take(&g_pd.fq, pa, false, lead, &f)) {
            return;
        }
    }
    if (f.left_out) {
        HLE_RUN_STATIC(uint64_t, s_next, 1)         /* the first, then as many again */
        g_pd.left_out += f.left_out;
        if (g_pd.left_out >= s_next) {
            s_next = g_pd.left_out * 2;
            hle_log("xbased-hle-pb", "flip to %08x: %u swapped before the frame there and never flipped, left out "
                    "(%llu so far)", start, f.left_out, (unsigned long long)g_pd.left_out);
        }
    }
    __atomic_store_n(&g_pd.flipped_ns, now, __ATOMIC_RELAXED);     /* once a frame */
    hle_pb_frame_shown(f.at + 1u, f.ns);
    hle_pb_frame_flipped();
    hle_hitch_frame(f.id, HLE_FR_FLIP);
    /* due at the vblank this flip came in: the console's display changes
     * there, whenever the handler got to run */
    hle_disp_present_at(f.id, hle_host_flip_vblank_ns());
    fps_log();
    g_pd.shown++;
}

static uint64_t fnv64(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ b[i]) * 0x100000001b3ull;
    }
    return h;
}

/* The last slots hashed, per source (a program, the fixed-function key):
 * a draw's program is the same as the last one's almost always, and a
 * memcmp of its slots is cheaper than hashing them (Crimson Sea hashed
 * ~2300 programs a frame, ~4% of the decoder, with fnv64). */
typedef struct VshHash {
    uint32_t n;
    bool ok;
    uint64_t h;
    uint32_t pgen, start;               /* a program's: the memory and start it was read at */
    uint8_t slots[16 * HLE_VSH_MAX_SLOTS];
} VshHash;
static VshHash g_vh_prog, g_vh_ff;

/* Whether the back end has program h; if not, it is counted as sent. A
 * set: the list searched every draw was ~4000 long after a while. Full,
 * it starts over (the back end keeps them all: a few are sent again). */
static bool vsh_sent(uint64_t h)
{
    if (!h) {
        return false;                   /* the free mark: sent each time */
    }
    unsigned i = (unsigned)(h ^ h >> 29) & (SENT_SLOTS - 1);
    for (; g_pd.sent[i]; i = (i + 1) & (SENT_SLOTS - 1)) {
        if (g_pd.sent[i] == h) {
            return true;
        }
    }
    if (g_pd.nsent >= MAX_SENT) {
        memset(g_pd.sent, 0, sizeof(g_pd.sent));
        g_pd.nsent = 0;
        i = (unsigned)(h ^ h >> 29) & (SENT_SLOTS - 1);
    }
    g_pd.sent[i] = h;
    g_pd.nsent++;
    return false;
}

/* Program h (n slots) to the back end, once. */
static uint64_t vsh_put(uint64_t h, const void *slots, uint32_t n)
{
    if (vsh_sent(h)) {
        return h;
    }
    HleCmdVsh *c = begin(HLE_OP_VSH, sizeof(HleCmdVsh) + 16 * n);
    c->hash = h;
    c->nslots = n;
    memcpy(c + 1, slots, 16 * n);
    hle_fe_commit();
    return h;
}

/* n program slots (a program, or a fixed-function key) to the back end,
 * once: their hash (vc: the source's last, reused when the slots match). */
static uint64_t send_vsh(const void *slots, uint32_t n, VshHash *vc)
{
    uint64_t h;
    if (vc->ok && vc->n == n && !memcmp(vc->slots, slots, 16 * n)) {
        h = vc->h;
    } else {
        h = XXH3_64bits(slots, 16 * n);     /* fnv64's byte chain: ~2% of the decoder in Halo 2 */
        vc->ok = n <= HLE_VSH_MAX_SLOTS;
        if (vc->ok) {
            vc->n = n;
            vc->h = h;
            memcpy(vc->slots, slots, 16 * n);
        }
    }
    return vsh_put(h, slots, n);
}

static void vsh_forget(void)
{
    g_vh_prog.ok = g_vh_ff.ok = false;
}

/* What each program reads of the constant block (hle_vsh_uses), by its
 * hash: worked out once, the last one's in g_pd.vuse. */
static struct {
    uint64_t h;
    HleVshUse u;
    bool have, ok;
} g_vuse[512];

static void program_use(uint64_t h, const void *slots, uint32_t n)
{
    const unsigned i = (unsigned)(h ^ (h >> 29)) & 511u;
    if (!g_vuse[i].have || g_vuse[i].h != h) {
        g_vuse[i].h = h;
        g_vuse[i].have = true;
        g_vuse[i].ok = hle_vsh_uses((const uint32_t *)slots, n, &g_vuse[i].u);
    }
    g_pd.vuse = g_vuse[i].u;
    g_pd.vuse_ok = g_vuse[i].ok;
}

/* The program from PROGRAM_START to its final instruction. */
static uint64_t program(void)
{
    uint32_t start = R(NV097_SET_TRANSFORM_PROGRAM_START);
    g_pd.vuse_ok = false;
    if (start >= HLE_VSH_MAX_SLOTS) {
        return 0;
    }
    /* no program memory written and the same start as the last draw's:
     * its program, its slots not compared again (up to 2 KB a draw) */
    VshHash *vc = &g_vh_prog;
    if (vc->ok && vc->pgen == g_pd.pgen && vc->start == start) {
        program_use(vc->h, vc->slots, vc->n);
        return vsh_put(vc->h, vc->slots, vc->n);
    }
    uint32_t n = 0;
    while (start + n < HLE_VSH_MAX_SLOTS) {
        n++;
        if (g_pd.pmem[start + n - 1][3] & 1) {      /* the final flag */
            break;
        }
    }
    const uint64_t h = send_vsh(g_pd.pmem[start], n, vc);
    vc->pgen = g_pd.pgen;
    vc->start = start;
    program_use(h, g_pd.pmem[start], n);
    return h;
}

/* ---- the fixed-function vertex stage (shader/ffhw.h) ---- */

/* n method words from m on, as floats */
static void regs_f(float *out, uint32_t m, unsigned n)
{
    memcpy(out, &g_pd.r[m >> 2], 4 * n);
}

static uint8_t texgen_mode(uint32_t v)
{
    switch (v) {
    case 0x2400: return HLE_FFHW_TG_EYE;
    case 0x2401: return HLE_FFHW_TG_OBJECT;
    case 0x2402: return HLE_FFHW_TG_SPHERE;
    case 0x8512: return HLE_FFHW_TG_REFLECTION;
    case 0x8511: return HLE_FFHW_TG_NORMAL;
    default: return HLE_FFHW_TG_OFF;
    }
}

/* The fixed-function state as the methods left it: its key, sent as a
 * program's slots. */
static uint64_t ff_program(void)
{
    HleFfhwKey k;
    memset(&k, 0, sizeof(k));
    k.magic = HLE_FFHW_MAGIC;
    k.skin = R(0x0328) & 7;
    k.lighting = R(0x0314) & 1;
    k.normalize = R(0x03A4) & 1;
    uint32_t lc = R(0x0294);
    k.separate_spec = lc & 1;
    k.local_eye = (lc >> 16) & 1;
    k.alpha_mat_spec = (lc >> 17) & 1;
    k.specular = R(0x03B8) & 1;
    k.fog = R(0x02A4) ? (uint8_t)((R(0x02A0) & 7) + 1) : 0;
    uint32_t cm = R(0x0298);
    for (unsigned i = 0; i < 4; i++) {
        k.src[i] = (cm >> (2 * i)) & 3;
    }
    uint32_t le = R(0x03BC);
    for (unsigned i = 0; i < 8; i++) {
        k.light[i] = (le >> (2 * i)) & 3;
    }
    for (unsigned s = 0; s < 4; s++) {
        for (unsigned j = 0; j < 4; j++) {
            k.texgen[s][j] = texgen_mode(R(0x03C0 + 16 * s + 4 * j));
        }
        k.texmat |= (uint8_t)((R(0x0420 + 4 * s) & 1) << s);
    }
    k.points = R(0x0318) & 1;
    return send_vsh(&k, HLE_FFHW_SLOTS, &g_vh_ff);
}

/* Its constants (ffhw.h's layout) from the transform and lighting methods. */
static void ff_consts(float (*c)[4])
{
    memset(c, 0, HLE_VSH_CONSTANTS * 16);
    regs_f(c[HLE_FFHW_C_COMPOSITE], 0x0680, 16);
    regs_f(c[HLE_FFHW_C_MODELVIEW], 0x0480, 64);
    regs_f(c[HLE_FFHW_C_INVMODELVIEW], 0x0580, 64);
    regs_f(c[HLE_FFHW_C_TEXMAT], 0x06C0, 64);
    regs_f(c[HLE_FFHW_C_TEXGEN], 0x0840, 64);
    regs_f(c[HLE_FFHW_C_VPOFF], NV097_SET_VIEWPORT_OFFSET, 4);
    regs_f(c[HLE_FFHW_C_FOGPLANE], 0x09D0, 4);
    regs_f(c[HLE_FFHW_C_EYE], 0x0A50, 4);
    regs_f(c[HLE_FFHW_C_AMBIENT], 0x0A10, 3);
    regs_f(&c[HLE_FFHW_C_AMBIENT][3], 0x03B4, 1);
    regs_f(c[HLE_FFHW_C_EMISSION], 0x03A8, 3);
    float sp[6], spb[6];
    regs_f(sp, 0x09E0, 6);
    regs_f(spb, 0x1E28, 6);
    c[HLE_FFHW_C_PARAMS][0] = hle_ffhw_specular_power(sp);
    c[HLE_FFHW_C_PARAMS][1] = hle_ffhw_specular_power(spb);
    c[HLE_FFHW_C_PARAMS][2] = (R(0x043C) & 0x1FF) / 8.0f;
    regs_f(c[HLE_FFHW_C_POINT], 0x0A30, 8);
    for (unsigned i = 0; i < 8; i++) {
        float (*l)[4] = &c[HLE_FFHW_C_LIGHTS + HLE_FFHW_LIGHT_VEC4 * i];
        uint32_t b = 0x1000 + 128 * i;
        regs_f(l[HLE_FFHW_L_AMBIENT], b + 0x00, 3);
        regs_f(l[HLE_FFHW_L_DIFFUSE], b + 0x0C, 3);
        regs_f(l[HLE_FFHW_L_SPECULAR], b + 0x18, 3);
        regs_f(l[HLE_FFHW_L_RANGE], b + 0x24, 1);
        regs_f(l[HLE_FFHW_L_HALF], b + 0x28, 3);
        regs_f(l[HLE_FFHW_L_DIRECTION], b + 0x34, 3);
        regs_f(l[HLE_FFHW_L_FALLOFF], b + 0x40, 3);
        regs_f(l[HLE_FFHW_L_SPOT], b + 0x4C, 4);
        regs_f(l[HLE_FFHW_L_POSITION], b + 0x5C, 3);
        regs_f(l[HLE_FFHW_L_ATTENUATION], b + 0x68, 3);
    }
}

/* Bytes of one element of an NV2A vertex array format (type 3:0, size 7:4) */
static uint32_t attr_bytes(uint32_t fmt)
{
    uint32_t type = fmt & 0xF, size = (fmt >> 4) & 0xF;
    switch (type) {
    case 0: case 4: return size;            /* UB_D3D, UB_OGL */
    case 1: case 5: return 2 * size;        /* S1, S32K */
    case 2: return 4 * size;                /* F */
    case 6: return 4 * size;                /* CMP: three in a word */
    default: return 4 * size;
    }
}

/* ---- 2D blits ---- */

/* The colour object whose memory starts at pa (the one bound last), else 0 */
static uint32_t object_at(uint32_t pa)
{
    const PbObj *best = NULL;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        const PbObj *o = &g_pd.objs[i];
        const HleFmtInfo *oi = o->d.pa == pa && !o->owner ? hle_fmt_info(o->d.xfmt) : NULL;
        if (oi && !(oi->flags & HLE_FI_DEPTH) && (!best || o->bound > best->bound)) {
            best = o;
        }
    }
    return best ? best->id : 0;
}

/* The linear colour target at pa whose rows hold a w x h access at pitch
 * (its pitch, at least that size), the one written last; NULL if none.
 * Memory a title reuses holds targets of several layouts at one address:
 * Tomb Raider Legend's 640 x 448 frame copy, its glow's 320 x 224 target
 * and a 128 x 128 swizzled one, all at 0x69C880. The one bound last there
 * needn't be the one an access's rows are (its 640 x 448 texture read as
 * the 320 x 224 image, or its 160 x 112 one as the 320 x 224 beside it);
 * the NV2A reads the rows last written. */
static PbObj *rows_at(uint32_t pa, uint32_t pitch, uint32_t w, uint32_t h)
{
    PbObj *best = NULL;
    for (unsigned i = 0; pitch && i < g_pd.nobjs; i++) {
        PbObj *o = &g_pd.objs[i];
        const HleFmtInfo *oi = o->d.pa == pa && !o->owner && !o->d.parent && o->d.pitch == pitch &&
                               o->d.w >= w && o->d.h >= h ? hle_fmt_info(o->d.xfmt) : NULL;
        if (oi && !(oi->flags & HLE_FI_DEPTH) && (!best || o->written > best->written)) {
            best = o;
        }
    }
    return best;
}

uint32_t hle_pbd_target_rows(uint32_t pa, uint32_t pitch)
{
    const PbObj *o = g_pd.on && g_pd.device ? obj_of(object_at(pa)) : NULL;
    return o && pitch && o->d.pitch == pitch && !o->d.parent ? o->d.h : 0;
}

/* A colour target whose memory is exactly face f of a cube (w x w texels
 * of bytes each at pa + f * stride): swizzled, or linear rows of w. */
static bool face_target(const PbObj *o, uint32_t pa, uint32_t w, uint32_t bytes)
{
    const HleFmtInfo *oi = !o->owner && !o->d.parent && o->d.pa == pa && o->d.w == w && o->d.h == w ?
                           hle_fmt_info(o->d.xfmt) : NULL;
    return oi && !(oi->flags & (HLE_FI_DEPTH | HLE_FI_DXT)) && oi->bpp / 8 == bytes &&
           (!o->d.pitch || o->d.pitch == w * bytes);
}

/* A cube texture (format code, w x w) over the memory of six face targets
 * (pa + face * stride): an image of its own whose faces those targets
 * become, views into it, so what the
 * faces render is what the cube samples. Every target over a face's memory
 * becomes its view, whatever its layout, as a 2D texture over a target's
 * memory samples its image (texture). Made once; 0 when a face has no
 * target. Forza renders its cars' reflection cube this way; sampled as
 * face 0's 2D image, the cars' glass and roofs came out white. Sega GT
 * 2002's sun cube for its cars' highlights is cleared black each frame
 * through linear targets (five faces) and its sun drawn into the sixth
 * swizzled: with swizzled faces only, no cube, and the cars were white. */
/* A slot for a cube's or mipmaps' own object: a free one, else the one
 * evict_slot gives up (as a target's bind takes), never one of its own
 * targets' (over [lo, hi)). NULL if none can go. */
static PbObj *owner_slot(uint32_t lo, uint32_t hi)
{
    if (obj_room(false)) {
        return &g_pd.objs[g_pd.nobjs++];
    }
    PbObj *o = evict_slot(lo, hi, false);
    if (o) {
        slot_give(o);
        HleCmdObjDestroy *x = begin(HLE_OP_OBJ_DESTROY, sizeof(*x));
        x->after = 0;
        x->id = o->id;
        hle_fe_commit();
    }
    return o;
}

static uint32_t cube_of_targets(uint32_t pa, uint32_t code, uint32_t w, uint32_t stride)
{
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        if (g_pd.objs[i].owner && g_pd.objs[i].d.faces == 6 && g_pd.objs[i].d.pa == pa && g_pd.objs[i].d.w == w) {
            g_pd.objs[i].used = g_pd.swaps;
            return g_pd.objs[i].id;
        }
    }
    const HleFmtInfo *fi = hle_fmt_info(code);
    const uint32_t bytes = fi ? fi->bpp / 8 : 0;
    uint32_t xfmt = 0;  /* a target's: one the GPU renders (the texture's may not be, A4R4G4B4) */
    for (unsigned f = 0; f < 6; f++) {
        bool found = false;
        for (unsigned i = 0; i < g_pd.nobjs && !found; i++) {
            found = face_target(&g_pd.objs[i], pa + f * stride, w, bytes);
            if (found && !f) {
                xfmt = g_pd.objs[i].d.xfmt;
            }
        }
        if (!found) {
            return 0;
        }
    }
    PbObj *c = owner_slot(pa, pa + 6 * stride);
    if (!c) {
        return 0;
    }
    memset(c, 0, sizeof(*c));
    c->id = g_pd.next_id++;
    c->owner = true;
    c->used = g_pd.swaps;
    c->d = (HleSurfDesc){ .id = c->id, .xfmt = xfmt, .w = w, .h = w, .pa = pa, .levels = 1, .faces = 6 };
    HleCmdObj *oc = begin(HLE_OP_OBJ_CREATE, sizeof(*oc));
    oc->s = c->d;
    hle_fe_commit();
    for (unsigned f = 0; f < 6; f++) {
        /* the face's targets become views; what the one drawn last holds goes
         * into the face first (the cube is made at its first sampling, and a
         * title may draw its faces once before it: Voodoo Vince renders its
         * crystal ball's and its windows' reflection cubes as a scene starts,
         * and with the faces' own images dropped the glass sampled a face
         * never drawn and came out white, #408), then their own images go */
        uint32_t old[8], nold = 0, newest_old = 0, newest_view = 0;
        uint64_t newest = 0;
        for (unsigned i = 0; i < g_pd.nobjs; i++) {
            PbObj *o = &g_pd.objs[i];
            if (!face_target(o, pa + f * stride, w, bytes)) {
                continue;
            }
            if (g_pd.rt == o->id) {
                g_pd.rt = 0;                /* bound again at the next draw */
                g_pd.rt_dirty = true;
            }
            const uint32_t was = o->id;
            if (nold < ARRAY_SIZE(old)) {
                old[nold++] = was;
            }
            o->id = g_pd.next_id++;
            o->d.id = o->id;
            o->d.parent = c->id;
            o->d.face = (uint16_t)f;
            o->d.levels = 1;
            o->d.faces = 1;
            HleCmdObj *v = begin(HLE_OP_OBJ_CREATE, sizeof(*v));
            v->s = o->d;
            hle_fe_commit();
            if (o->written > newest) {
                newest = o->written;
                newest_old = was;
                newest_view = o->id;
            }
        }
        if (newest_old) {
            HleCmdCopy *cp = begin(HLE_OP_COPY, sizeof(*cp));
            memset(cp, 0, sizeof(*cp));
            cp->src = newest_old;
            cp->dst = newest_view;
            cp->nrects = 1;
            cp->rect[0] = (HleRect){ 0, 0, (int32_t)w, (int32_t)w };
            hle_fe_commit();
        }
        for (uint32_t k = 0; k < nold; k++) {
            HleCmdObjDestroy *x = begin(HLE_OP_OBJ_DESTROY, sizeof(*x));
            x->after = 0;
            x->id = old[k];
            hle_fe_commit();
        }
    }
    hle_log("xbased-hle-pb", "cube %u: %ux%u at %08x (face stride %x) from its face targets", c->id,
            w, w, pa, stride);
    return c->id;
}

/* A swizzled colour target whose memory is exactly a level of a 2D texture
 * (w x h texels of bytes each at pa). */
static bool level_target(const PbObj *o, uint32_t pa, uint32_t w, uint32_t h, uint32_t bytes)
{
    const HleFmtInfo *oi = !o->owner && !o->d.parent && !o->d.pitch && o->d.pa == pa && o->d.w == w &&
                           o->d.h == h ? hle_fmt_info(o->d.xfmt) : NULL;
    return oi && !(oi->flags & (HLE_FI_DEPTH | HLE_FI_DXT)) && oi->bpp / 8 == bytes;
}

/* The colour target over a level of a mipmapped 2D texture's memory (its
 * size and bytes, l at off), the one bound last there: what that memory
 * holds now (several can lie at the same place: memory D3D reuses) */
static PbObj *level_target_at(uint32_t pa, uint32_t w, uint32_t h, uint32_t bytes)
{
    PbObj *best = NULL;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *o = &g_pd.objs[i];
        if (level_target(o, pa, w, h, bytes) && (!best || o->bound > best->bound)) {
            best = o;
        }
    }
    return best;
}

/* A mipmapped 2D texture (format code, w x h, levels) over the memory of a
 * target for each of its first levels (two at least): an image of its own
 * with those levels, each the copy of its level's target as that target
 * was last drawn (copied again when it has been drawn since, at the
 * texture's next binding), so what the levels render is what the texture
 * samples, each level at its own distance. The levels past the last such
 * target are left out (the image's sampled levels: those rendered). Halo
 * renders its water's ripples each frame into the 128, 64, 32 and 16 texel
 * levels of a texture its water then reads as the normal map of its
 * reflection (stage 0, DOT_RFLCT_SPEC); sampled as the 128 x 128 target
 * alone, at every distance the normals were one texel's, the reflection a
 * noise of the cube's colours where the sky and the ring should be.
 *
 * The targets stay images of their own: made views into the texture's
 * image (as cube_of_targets' faces), a draw into one that read another of
 * the texture's levels read and wrote the same image, which the copy made
 * for a target its own draw samples (hle_draw_snap_needed) never covers.
 * Fable fills a 128, 64 and 32 texel noise texture's levels each frame,
 * each from the one before, then draws its villager's glow over the 128
 * texel level's memory: the boy's hair came out bald at the crown, a hard
 * white outline round whoever he could talk to and the light washed out
 * (#338).
 *
 * A level whose target the draw renders into is copied as it is before
 * that draw (what the memory holds when the draw reads it) and again at the
 * next binding, with what the draw left there. A title that fills the
 * levels from the one above binds the texture for each of those draws: its
 * level's copy, taken as the target's draw stamp already counted the draw,
 * held the level as it was before, and nothing copied it again until that
 * target was drawn once more. NBA Inside Drive 2004 renders its crowd's
 * people into 128 x 1024 and 64 x 512 textures, a few each frame, and
 * fills their 64 x 512, 32 x 256 and 16 x 128 levels that way: the people
 * far from the camera, drawn from those levels, were the ones of the
 * texture's update before, and a texture used again after a while showed
 * people sitting where the crowd stood, for a few frames (#712).
 *
 * A level whose target comes after the image was made (the title fills
 * them in turn, from the first sampling on) makes the image again with it:
 * NBA's textures had their 128 or 64 texel levels alone, the next ones'
 * targets drawn after the first sampling. */
static uint32_t levels_drawn(uint32_t pa, uint32_t w, uint32_t h, uint32_t bytes, uint32_t levels,
                             uint32_t *xfmt, uint32_t *end)
{
    uint32_t n = 0, off = 0;
    for (; n < levels && n < 16; n++) {
        const uint32_t lw = MAX(w >> n, 1u), lh = MAX(h >> n, 1u);
        const PbObj *t = level_target_at(pa + off, lw, lh, bytes);
        if (!t) {
            break;
        }
        *xfmt = n ? *xfmt : t->d.xfmt;
        off += lw * lh * bytes;
    }
    *end = pa + off;
    return n;
}

static uint32_t mips_of_targets(uint32_t pa, uint32_t code, uint32_t w, uint32_t h, uint32_t levels)
{
    const HleFmtInfo *fi = hle_fmt_info(code);
    const uint32_t bytes = fi ? fi->bpp / 8 : 0;
    PbObj *c = NULL;
    for (unsigned i = 0; i < g_pd.nobjs && !c; i++) {
        PbObj *o = &g_pd.objs[i];
        if (o->owner && o->d.faces <= 1 && o->d.pa == pa && o->d.w == w && o->d.h == h) {
            c = o;
        }
    }
    uint32_t n = c ? c->d.levels : 0, xfmt = 0, end = 0;
    if (c && n < MIN(levels, 16u)) {
        const uint32_t more = levels_drawn(pa, w, h, bytes, levels, &xfmt, &end);
        if (more > n) {
            HleCmdObjDestroy *x = begin(HLE_OP_OBJ_DESTROY, sizeof(*x));
            x->after = 0;
            x->id = c->id;
            hle_fe_commit();
            hle_log("xbased-hle-pb", "mipmaps %u: %u levels now, made again as %u", c->id, more, g_pd.next_id);
            c->id = g_pd.next_id++;
            c->d.id = c->id;
            c->d.levels = (uint16_t)more;
            memset(c->lvl_id, 0, sizeof(c->lvl_id));
            memset(c->lvl_w, 0, sizeof(c->lvl_w));
            HleCmdObj *oc = begin(HLE_OP_OBJ_CREATE, sizeof(*oc));
            oc->s = c->d;
            hle_fe_commit();
            n = more;
        }
    }
    if (!c) {
        n = levels_drawn(pa, w, h, bytes, levels, &xfmt, &end);
        if (n < 2 || !(c = owner_slot(pa, end))) {
            return 0;
        }
        memset(c, 0, sizeof(*c));
        c->id = g_pd.next_id++;
        c->owner = true;
        c->d = (HleSurfDesc){ .id = c->id, .xfmt = xfmt, .w = w, .h = h, .pa = pa, .levels = (uint16_t)n,
                              .faces = 1 };
        HleCmdObj *oc = begin(HLE_OP_OBJ_CREATE, sizeof(*oc));
        oc->s = c->d;
        hle_fe_commit();
        hle_log("xbased-hle-pb", "mipmaps %u: %ux%u at %08x, %u levels from their targets", c->id, w, h, pa, n);
    }
    /* each level's target drawn since its copy: copied into its level again */
    uint32_t off = 0;
    for (uint32_t l = 0; l < n && l < 16; l++) {
        const uint32_t lw = MAX(w >> l, 1u), lh = MAX(h >> l, 1u);
        const PbObj *t = level_target_at(pa + off, lw, lh, bytes);
        off += lw * lh * bytes;
        if (!t) {
            continue;
        }
        const bool open = t == g_pd.rt_obj;     /* the draw that samples it renders into it */
        if (!open && c->lvl_id[l] == t->id && c->lvl_w[l] == t->written) {
            continue;
        }
        c->lvl_id[l] = t->id;
        c->lvl_w[l] = open ? 0 : t->written;
        HleCmdCopy *cp = begin(HLE_OP_COPY, sizeof(*cp));
        memset(cp, 0, sizeof(*cp));
        cp->src = t->id;
        cp->dst = c->id;
        cp->dst_level = l;
        cp->nrects = 1;
        cp->rect[0] = (HleRect){ 0, 0, (int32_t)lw, (int32_t)lh };
        hle_fe_commit();
    }
    c->used = g_pd.swaps;
    return c->id;
}

/* A cube's or mipmaps' own object stays until it goes here, and a cube's
 * faces' targets, its views, never go (evict_slot): Sega GT 2002 makes two
 * cubes for the cars of each race and of its menus, at memory of their own
 * every time, and after a few races its cubes and their faces held almost
 * every slot; the next race's had none, their sampler got face 0's 2D
 * image and the cars came out white (#91). So with few slots left, one
 * neither sampled nor drawn into for a second (OWNER_IDLE swaps) goes, its
 * faces' targets images of their own again, what they hold copied out of
 * it: sampled again later, it is made again as it was, from them. At a
 * swap, the objects moved for its slot not held elsewhere but as the bound
 * targets' (rt_obj, ds_obj). */
#define OWNER_IDLE 60
#define OWNER_ROOM 16
static void owners_release(void)
{
    for (unsigned n = 0; n < 2 && g_pd.nobjs + OWNER_ROOM > MAX_OBJS; n++) {
        PbObj *c = NULL;
        uint64_t c_used = 0;
        for (unsigned i = 0; i < g_pd.nobjs; i++) {
            PbObj *o = &g_pd.objs[i];
            if (!o->owner || o->id == g_pd.shown_id) {
                continue;
            }
            uint64_t used = o->used;
            bool busy = false;
            for (unsigned j = 0; j < g_pd.nobjs && !busy; j++) {
                const PbObj *v = &g_pd.objs[j];
                if (v->d.parent == o->id) {
                    used = MAX(used, v->used);
                    busy = v->id == g_pd.rt || v->id == g_pd.ds || v->id == g_pd.shown_id;
                    for (unsigned k = 0; k < g_pd.nzr && !busy; k++) {
                        busy = g_pd.zr[k].src == v->id;
                    }
                }
            }
            if (!busy && g_pd.swaps - used >= OWNER_IDLE && (!c || used < c_used)) {
                c = o;
                c_used = used;
            }
        }
        if (!c) {
            return;
        }
        unsigned faces = 0;
        for (unsigned j = 0; j < g_pd.nobjs; j++) {
            PbObj *v = &g_pd.objs[j];
            if (v->d.parent != c->id) {
                continue;
            }
            const uint32_t was = v->id;
            v->id = g_pd.next_id++;
            v->d.id = v->id;
            v->d.parent = 0;
            v->d.face = 0;
            HleCmdObj *oc = begin(HLE_OP_OBJ_CREATE, sizeof(*oc));
            oc->s = v->d;
            hle_fe_commit();
            HleCmdCopy *cp = begin(HLE_OP_COPY, sizeof(*cp));
            memset(cp, 0, sizeof(*cp));
            cp->src = was;
            cp->dst = v->id;
            cp->nrects = 1;
            cp->rect[0] = (HleRect){ 0, 0, (int32_t)v->d.w, (int32_t)v->d.h };
            hle_fe_commit();
            HleCmdObjDestroy *x = begin(HLE_OP_OBJ_DESTROY, sizeof(*x));
            x->after = 0;
            x->id = was;
            hle_fe_commit();
            faces++;
        }
        HleCmdObjDestroy *x = begin(HLE_OP_OBJ_DESTROY, sizeof(*x));
        x->after = 0;
        x->id = c->id;
        hle_fe_commit();
        hle_log("xbased-hle-pb", "%s %u at %08x: unused %llu swaps, %u targets its own again (%u objects)",
                c->d.faces == 6 ? "cube" : "mipmaps", c->id, c->d.pa, (unsigned long long)(g_pd.swaps - c_used),
                faces, g_pd.nobjs - 1);
        PbObj *last = &g_pd.objs[--g_pd.nobjs];
        if (c != last) {
            *c = *last;
            coh_pages_moved(last, c);
            g_pd.rt_obj = g_pd.rt_obj == last ? c : g_pd.rt_obj;
            g_pd.ds_obj = g_pd.ds_obj == last ? c : g_pd.ds_obj;
        }
    }
}

static const HleSurfDesc *object_desc(uint32_t id)
{
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        if (g_pd.objs[i].id == id) {
            return &g_pd.objs[i].d;
        }
    }
    return NULL;
}

/* A blit from a linear render target into another, or into memory with none
 * (one made there with the source's format, which a texture over that
 * memory then samples): the GPU's copy of the images, at their scale, the
 * memory left as it is. Its rows there would be the source's memory's, older
 * than its image: Otogi 2 blits its blur target back over the blur's source
 * between passes, and copies its frame for the colour passes; from the
 * memory's rows, its glow drew black. A destination whose image is newer
 * than its memory is guarded (coh_drawn). Each image takes its memory's
 * newer bytes first (the CPU's, a copy's: coh_first_write; the
 * destination's, unless the copy covers all of it).
 *
 * False: the copy is memory's (hle_pbd_copy_begin), the CPU's writes into
 * the targets there gone into their images first (rt_cpu_sync). A swizzled
 * target's memory is a block of bytes to the 2D engine, its pixels not where
 * the blit's rows say, read or written. D3D's CopyRects on swizzled surfaces
 * does that: Morrowind copies its inventory's character out of its target
 * (cleared red) and back, keying the red out on the CPU in between; as image
 * copies, the character came back on red, a black band over its head (the
 * copy's 4096 x 64 rows into the 256 x 256 target). */
bool hle_pbd_blit_images(uint32_t sbase, uint32_t sp, uint32_t dbase, uint32_t dp, uint32_t bpp,
                         uint32_t ix, uint32_t iy, uint32_t ox, uint32_t oy, uint32_t w, uint32_t h,
                         uint32_t mix)
{
    if (!g_pd.on || !g_pd.device) {
        return false;
    }
    uint32_t src = object_at(sbase), dst = object_at(dbase);
    /* the destination: the linear target the blit's rows are (rows_at), or
     * one made for them below; a swizzled one bound there last keeps the
     * copy in memory when the rows are its bytes (CopyRects of a swizzled
     * surface: Morrowind's inventory). Rows reaching past it are a linear
     * copy over its memory: Tomb Raider Legend blits its 640 x 448 frame
     * there each frame over a 128 x 128 swizzled target it renders first;
     * copied in memory, its back buffers' (never landed) held frames of
     * long ago, and its water showed one of them every third frame, stuck
     * (the PDA's white, Lara's head) */
    const PbObj *last = obj_of(dst);
    const HleFmtInfo *li = last && !last->d.pitch ? hle_fmt_info(last->d.xfmt) : NULL;
    const bool swz_rows = li && (uint64_t)dp * (oy + h) <= (uint64_t)last->d.w * last->d.h * (li->bpp / 8);
    if (!swz_rows) {
        const PbObj *fit = bpp ? rows_at(dbase, dp, ox + w, oy + h) : NULL;
        dst = fit ? fit->id : 0;
    }
    PbObj *so = obj_of(src), *dd = obj_of(dst);
    /* Mixed with a target's image, which its memory may not have (a frame
     * buffer's never lands): the GPU's always, a source that is no target's
     * pixels made one of its memory first. */
    const HleFmtInfo *di = mix && dd && dd->d.pitch ? hle_fmt_info(dd->d.xfmt) : NULL;
    const bool on_image = di && di->bpp == bpp * 8 && dst != src && sp && ix + w <= sp / bpp && iy + h <= 4096 &&
                          (uint64_t)sbase + (uint64_t)sp * (iy + h) <= hle_ram_size();
    if (on_image && (!so || so->d.pitch != sp || hle_fmt_info(so->d.xfmt)->bpp != bpp * 8 ||
                     ix + w > so->d.w || iy + h > so->d.h)) {
        src = object(sbase, dd->d.xfmt, sp, sp / bpp, iy + h);
        so = obj_of(src);
        dd = obj_of(dst);                   /* (a slot may have gone to it) */
    }
    if (on_image && so) {
        rt_cpu_sync(src);                   /* its memory's pixels, where they are the newer */
    }
    /* The blit's pixels the source's own, or the copy is a block of bytes
     * to the 2D engine (Y8 rows over a 32-bit target), memory's below.
     * Morrowind copies each 64 x 64 tile of its world map (16 KiB) as
     * 4096 x 4 bytes into a block of its own: made a 4096-pixel object in
     * that 4096-byte pitch, its rows ran four times past their memory, and
     * the GPU stopped responding once the map was built (#415). */
    const HleFmtInfo *si = so ? hle_fmt_info(so->d.xfmt) : NULL;
    /* ... and its rows the source's own, in its pitch: rows of another pitch
     * from its memory are bytes its image doesn't hold where they say.
     * Wallace & Gromit moves its level's vertices with blits of 128 or 256
     * byte rows over the memory its 160 x 120 targets (640 byte rows) had
     * a frame before; from the images' corners, the vertices were pixels */
    const bool units = si && si->bpp == bpp * 8 && so->d.pitch == sp;
    if (g_dlog_left > 0) {
        hle_log("xbased-hle-pb", "blit %08x/%u -> %08x/%u bpp %u %ux%u from %u,%u to %u,%u objects %u -> %u mix %x",
                sbase, sp, dbase, dp, bpp, w, h, ix, iy, ox, oy, src, dst, mix);
    }
    /* A swizzled target's whole block of bytes, as they are, into memory of
     * the same size: the same image there (its bytes in their order), into
     * a target of its format and size made there, or the one there already.
     * The boot animation of Cerbios copies its 1024 x 1024 logo target so
     * into a texture and frees the target at once (#819): in memory, the
     * copy waited behind the target's landing, which the free dropped, and
     * the logo it held for two seconds was black. */
    const uint32_t slen = si && so && !so->d.pitch ? so->d.w * so->d.h * (si->bpp / 8) : 0;
    if (slen && !mix && bpp && !ix && !iy && !ox && !oy && (uint64_t)w * bpp * h == slen &&
        (h == 1 || (sp == w * bpp && dp == w * bpp)) && sbase == so->d.pa &&
        (uint64_t)dbase + slen <= hle_ram_size() &&
        (!dd || (!dd->d.pitch && dd->d.xfmt == so->d.xfmt && dd->d.w == so->d.w && dd->d.h == so->d.h))) {
        uint32_t sid = src, did = dd ? dst : object(dbase, so->d.xfmt, 0, so->d.w, so->d.h);
        so = obj_of(sid);                   /* (a slot may have gone to it) */
        PbObj *to = obj_of(did);
        if (so && to && did != sid) {
            if (g_dlog_left > 0) {
                hle_log("xbased-hle-pb", "blit: swizzled target %u's bytes whole into target %u", sid, did);
            }
            /* the title's as of now, freed since the last such copy or not:
             * Morrowind keys the red out in a surface it makes anew each
             * time, where the last one was. The image stayed out of what
             * counted as freed, the CPU keyed the zeros there, and the
             * character was a black box from the second time on (#774) */
            obj_owns(to);
            coh_first_write(so, false);
            coh_first_write(to, true);
            HleCmdCopy *c = begin(HLE_OP_COPY, sizeof(*c));
            memset(c, 0, sizeof(*c));
            c->src = sid;
            c->dst = did;
            c->nrects = 1;
            c->rect[0] = (HleRect){ 0, 0, (int32_t)so->d.w, (int32_t)so->d.h };
            hle_fe_commit();
            to->written = ++g_pd.wseq;
            to->mem_pitch = 0;
            obj_gpu_rows(to, to->d.h);
            coh_drawn(to);
            return true;
        }
        so = obj_of(src);
        dd = obj_of(dst);
    }
    /* A source whose bytes the memory has: written there after its last draw
     * (the CPU, a copy), or put into its image from there. The copy is
     * memory's: an image's copy would leave the destination's memory
     * without them. Thrillville keeps its textures and vertices in blocks
     * its heap moves about with blits, over memory its thumbnails were
     * rendered in before; a track piece's vertices went from image to image
     * so, none of it in memory, until one of the images gave its slot to
     * another target: the next move read old texture there, and the ride
     * builder drew the track as spikes across the park, or nothing (#651,
     * #217). */
    uint32_t mlen;
    if (units && !on_image && so->d.pitch && dst != src &&
        ((coh_managed(so, &mlen) && coh_mem_newer(so)) ||
         (so->rows_mem && so->rows_mem == so->written && ix + w <= so->rows_mem_w && iy + h <= so->rows_mem_h))) {
        rt_cpu_sync(src);
        rt_cpu_sync(dst);
        return false;
    }
    /* a target made for the destination is its rows in memory, of a size a surface has (the
     * blit's place and size are the title's, 16 bits each) */
    /* ... and as wide as its pitch (rows wider than it spill under the next: memory's copy) */
    const uint32_t nw = bpp && ox + w <= dp / bpp ? dp / bpp : 0, nh = oy + h;
    if (units && !mix && so->d.pitch && !dd && dp && nw && nw <= 8192 && nh <= 8192 &&
        (uint64_t)dbase + (uint64_t)dp * nh <= hle_ram_size()) {
        dst = object(dbase, so->d.xfmt, dp, nw, nh);
        so = obj_of(src);                   /* (a slot may have gone to it) */
        dd = obj_of(dst);
    }
    if (!units || !so || !so->d.pitch || !dd || !dd->d.pitch || dst == src) {
        rt_cpu_sync(src);
        rt_cpu_sync(dst);
        return false;
    }
    obj_owns(dd);                           /* (as above) */
    coh_first_write(so, false);
    coh_first_write(dd, !mix && !ox && !oy && ox + w >= dd->d.w && oy + h >= dd->d.h);
    HleCmdCopy *c = begin(HLE_OP_COPY, sizeof(*c));
    c->src = src;
    c->dst = dst;
    c->mix = mix;
    c->nrects = 1;
    c->rect[0] = (HleRect){ (int32_t)ix, (int32_t)iy, (int32_t)(ix + w), (int32_t)(iy + h) };
    c->x[0] = (int32_t)ox;
    c->y[0] = (int32_t)oy;
    hle_fe_commit();
    dd->written = ++g_pd.wseq;
    dd->mem_pitch = 0;                      /* copied into: its own order */
    obj_gpu_rows(dd, (uint64_t)oy + h);
    coh_drawn(dd);
    /* The frame on screen copied over whole by a title that doesn't flip
     * (none for half a second, none waiting): the display scans that memory
     * out, the new frame from this vblank on (due then, as a flip's: two
     * copies in one vblank, the second is what the scan shows). Delta Force:
     * Black Hawk Down presents so, its back buffer copied into the front
     * buffer (CopyRects) after each vblank wait: shown only when the scanout
     * found the title idle, its menus and movies ran at 9 fps (#520). */
    if (dst == on_screen() && !ox && !oy && hle_now_ns() - g_pd.swap_ns > NOFLIP_NS && hle_flipq_empty(&g_pd.fq)) {
        uint32_t sw, sh;
        shown_part(dd, g_pd.shown_ax, g_pd.shown_ay, &sw, &sh);
        if (w >= (sw ? sw : dd->d.w) && h >= (sh ? sh : dd->d.h)) {
            if (g_pd.copy_presents++ < 4) {
                hle_log("xbased-hle-pb", "blit %ux%u into the frame on screen (%u), no flip: shown (first 4 logged)",
                        w, h, dst);
            }
            present_at(dst, hle_host_flip_vblank_ns());
        }
    }
    return true;
}

/* After a blit's copy in memory (hle_pbd_copy_begin, _done; queued: dep):
 * the linear render target at dbase takes its rows into its image as well,
 * when they are its pixels (its pitch, its pixels' size; else bytes of
 * another use, its memory the newer: #768, hle_pbd_blit_images). One the
 * coherence keeps, only when the copy was made at once over memory no newer
 * than its image (its memory and image both have them then, its image still
 * the newer elsewhere if it was, and guarded again); else its memory is the
 * newer, uploaded at its next draw. One the old paths keep waits for a
 * queued copy first. */
void hle_pbd_blit(uint32_t dbase, uint32_t dp, uint32_t bpp, uint32_t ox, uint32_t oy, uint32_t w, uint32_t h,
                  uint64_t dep)
{
    const uint32_t rows_id = g_coh_rows.id;
    g_coh_rows.id = 0;
    if (!g_pd.on || !g_pd.device) {
        return;
    }
    const uint32_t dst = object_at(dbase);
    PbObj *dd = obj_of(dst);
    if (!dd || !dd->d.pitch) {
        return;                             /* a swizzled target: its memory is the newer */
    }
    const HleFmtInfo *di = hle_fmt_info(dd->d.xfmt);
    if (dd->d.pitch != dp || !di || di->bpp != bpp * 8) {
        return;                             /* not its pixels: its memory is the newer */
    }
    uint32_t len;
    const bool kept = coh_managed(dd, &len);
    if (kept && (dep || rows_id != dst || g_coh_rows.mem_newer)) {
        return;
    }
    if (!kept && dep) {
        coh_wait(dep);
    }
    const HleRect r = { (int32_t)ox, (int32_t)oy, (int32_t)(ox + w), (int32_t)(oy + h) };
    const int32_t pt[1][2] = { { (int32_t)ox, (int32_t)oy } };
    hle_res_upload(dst, dbase, dp, 1, &r, pt);
    dd->written = ++g_pd.wseq;
    dd->mem_pitch = 0;
    if (!ox && !oy) {
        dd->rows_mem = dd->written;
        dd->rows_mem_w = w;
        dd->rows_mem_h = h;
    }
    if (kept) {
        const uint64_t was = dd->synced;
        coh_synced(dd, len);                /* the copy's bytes are the image's too */
        if (g_coh_rows.img_newer) {
            dd->synced = was;               /* the rest of its image is still the newer */
            coh_drawn(dd);
        }
    }
}

/* ---- textures ---- */

static uint32_t hash32(const void *p, size_t n)
{
    return (uint32_t)XXH3_64bits(p, n);
}

/* skipped draws by reason (debug: the log line) */
enum {
    SK_EMIT_ARENA,
    SK_EMIT_NO_PROGRAM,
    SK_EMIT_CLIP_EMPTY,
    SK_DRAW_IMM_ARENA,
    SK_DRAW_INLINE_ARENA,
    SK_DRAW_ARRAYS_SPAN,
    SK_DRAW_ARRAYS_ARENA,
    SK_DRAW_ARRAYS_ARENA2,
    SK_DRAW_EMPTY,
    SK_DRAW_NO_TARGET,
    SK_N
};
static const char *const k_skip_name[SK_N] = {
    "emit_arena",
    "emit_no_program",
    "emit_clip_empty",
    "draw_imm_arena",
    "draw_inline_arena",
    "draw_arrays_span",
    "draw_arrays_arena",
    "draw_arrays_arena2",
    "draw_empty",
    "draw_no_target",
};
static uint64_t g_skips[SK_N];

static void skip(unsigned why)
{
    g_pd.skipped++;
    g_skips[why]++;
}

void hle_pbd_skip_reasons(char *buf, size_t len)
{
    size_t o = 0;
    buf[0] = 0;
    for (unsigned i = 0; i < SK_N && o < len; i++) {
        if (g_skips[i]) {
            o += (size_t)snprintf(buf + o, len - o, " %s=%llu", k_skip_name[i],
                                  (unsigned long long)g_skips[i]);
        }
    }
}

/* Every texture forgotten (the table full): their images go. */
static void tex_flush(void)
{
    for (unsigned i = 0; i < TEX_SLOTS; i++) {
        if (g_pd.tex[i].id) {
            HleCmdObjDestroy *x = begin(HLE_OP_OBJ_DESTROY, sizeof(*x));
            x->after = 0;
            x->id = g_pd.tex[i].id;
            hle_fe_commit();
        }
    }
    memset(g_pd.tex, 0, TEX_SLOTS * sizeof(PbTex));
    g_pd.ntex = 0;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* The table full: the eighth of its textures checked longest ago go, their
 * images with them, and the rest are placed again (open addressing has no
 * deletion). Keys of memory a title has reused piled up until every texture
 * went at once, and the working set was defined again over the next frames;
 * a quarter at a time still took ones drawn a few frames before (Vice City:
 * TEX_SLOTS). None checked this epoch goes: the draw being built may hold
 * its id. */
static void tex_evict(void)
{
    HLE_RUN_ARRAY(uint64_t, when, [TEX_SLOTS])
    HLE_RUN_ARRAY(PbTex, keep, [TEX_SLOTS])
    unsigned n = 0, nkeep = 0;
    for (unsigned i = 0; i < TEX_SLOTS; i++) {
        if (g_pd.tex[i].id) {
            when[n++] = g_pd.tex[i].checked;
        }
    }
    qsort(when, n, sizeof(when[0]), cmp_u64);
    /* an eighth: all checked before the cut, and as many checked at it as
     * that leaves room for (a scene's textures all checked at one epoch) */
    const uint64_t cut = when[n / 8];
    unsigned ties = n / 8;
    for (unsigned i = 0; when[i] < cut; i++) {
        ties--;
    }
    for (unsigned i = 0; i < TEX_SLOTS; i++) {
        PbTex *t = &g_pd.tex[i];
        if (!t->id) {
            continue;
        }
        bool go = t->checked != g_pd.epoch && (t->checked < cut || (t->checked == cut && ties));
        ties -= go && t->checked == cut;
        if (!go) {
            keep[nkeep++] = *t;
            continue;
        }
        HleCmdObjDestroy *x = begin(HLE_OP_OBJ_DESTROY, sizeof(*x));
        x->after = 0;
        x->id = t->id;
        hle_fe_commit();
    }
    if (nkeep == n) {
        tex_flush();                    /* all of them checked this epoch */
        return;
    }
    memset(g_pd.tex, 0, TEX_SLOTS * sizeof(PbTex));
    for (unsigned i = 0; i < nkeep; i++) {
        uint32_t h = hash32(keep[i].key, sizeof(keep[i].key)) % TEX_SLOTS;
        while (g_pd.tex[h].id) {
            h = (h + 1) % TEX_SLOTS;
        }
        g_pd.tex[h] = keep[i];
    }
    g_pd.ntex = nkeep;
    hle_log("xbased-hle-pb", "textures: table full, the %u checked longest ago dropped (%u kept; the newest "
            "of them last used %llu frames ago)", n - nkeep, nkeep, (unsigned long long)(g_pd.epoch - cut));
}

/* A 32-bit linear colour texture (w x h at pa, channels from the depth
 * word's bytes as map says) over a D24S8 target's memory reads the target's
 * depth words, as the NV2A's memory holds them (Conker's glow mask: its
 * depth buffer as R8G8B8A8, stencil in alpha). Its own image, converted from
 * the depth image before each draw that samples it (the back end skips an
 * unchanged one); 0 when no such target is there. xfmt: the texture's
 * format, 32-bit, or LIN_L16 twice the target's width (map[0] =
 * HLE_ZREAD_HALVES): Midtown Madness 3 reads its depth buffer as 1280 x 480
 * L16, the words' upper halves its depth's top 16 bits, into the alpha its
 * sky dome blends in by (DST_ALPHA); read from memory the GPU never wrote,
 * the alpha stayed 0 and the sky was the clear colour. pitch: the
 * texture's rows in memory (0: w's bytes). Max Payne 2 in its 480p mode
 * decodes its movies on the CPU into its 1440 x 480 depth buffer's memory,
 * rows 6144 bytes apart as the buffer's, and draws them from there as a
 * texture: read as rows of 5760, each row 96 texels on from the one above,
 * the movie was slanted lines. */
static uint32_t zread(uint32_t pa, uint32_t w, uint32_t h, uint32_t pitch, const uint8_t map[4], uint32_t xfmt)
{
    const bool halves = map[0] == HLE_ZREAD_HALVES;
    const uint32_t bpp = halves ? 2 : 4;
    if (pitch < w * bpp) {
        pitch = w * bpp;
    }
    PbObj *src = NULL;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *o = &g_pd.objs[i];
        /* (its first h rows: Tomb Raider Legend's water reads its 640 x 480
         * depth buffer as a 640 x 448 texture, which came from memory the
         * GPU never wrote. Or a texture taller than the buffer, its rows past
         * it the memory's: Wreckless reads its 512 x 384 depth buffer as a
         * 512 x 512 texture, reduced into the depth buffer its dust and smoke
         * are drawn against and into its depth of field; read from memory
         * the GPU never wrote, the reduced depth was nearer than the scene
         * and the dust and smoke behind the cars were never drawn, #744) */
        if (o->d.pa == pa && o->d.w * (halves ? 2 : 1) == w &&
            (o->d.xfmt == HLE_XFMT_D24S8 || o->d.xfmt == HLE_XFMT_LIN_D24S8) &&
            (!src || o->bound > src->bound)) {
            src = o;
        }
    }
    if (!src) {
        return 0;
    }
    /* the memory's last writer: a colour target bound there after the depth
     * buffer holds the texels the texture reads. Oddworld copies its scene
     * into a 640 x 480 colour target and binds the same memory as a depth
     * buffer for a later pass; its composite then sampled that pass's depth
     * (cleared: 0xFFFFFF00, yellow as A8R8G8B8) instead of the scene, and the
     * frame went yellow behind the level's loading hint. Or one written
     * there since the depth buffer last was (a draw, clear or blit): Splinter
     * Cell Chaos Theory's thermal vision blits its frame over its depth
     * buffer and shimmers it from there; the depth's bytes came out as
     * green / yellow / red contour bands. That target's texels are read in
     * the texture's byte order (tex_order: Mercenaries' sky) */
    for (unsigned k = 0; k < g_pd.nobjs; k++) {
        const PbObj *o = &g_pd.objs[k];
        const HleFmtInfo *oi = o->d.pa == pa && !o->owner &&
                               (o->bound > src->bound || o->written > src->written) ?
                               hle_fmt_info(o->d.xfmt) : NULL;
        if (oi && !(oi->flags & HLE_FI_DEPTH)) {
            return 0;
        }
    }
    unsigned i = 0;
    while (i < g_pd.nzr && !(g_pd.zr[i].pa == pa && g_pd.zr[i].w == w && g_pd.zr[i].h == h &&
                             g_pd.zr[i].pitch == pitch && g_pd.zr[i].xfmt == xfmt)) {
        i++;
    }
    const bool fresh = i == g_pd.nzr;
    if (fresh) {
        if (g_pd.nzr == MAX_ZREADS) {
            /* the one read longest ago replaced. Forza Motorsport's later
             * build reads 14 of its depth buffers this way over a career;
             * replaced in turn as targets were bound, the two each frame
             * reads were made anew at each read (3400 times in a session):
             * converted or uploaded again each time */
            i = 0;
            for (unsigned k = 1; k < g_pd.nzr; k++) {
                if (g_pd.zr[k].used < g_pd.zr[i].used) {
                    i = k;
                }
            }
            HleCmdObjDestroy *x = begin(HLE_OP_OBJ_DESTROY, sizeof(*x));
            x->after = 0;
            x->id = g_pd.zr[i].id;
            hle_fe_commit();
        } else {
            g_pd.nzr++;
        }
        g_pd.zr[i].id = g_pd.next_id++;
        g_pd.zr[i].pa = pa;
        g_pd.zr[i].w = w;
        g_pd.zr[i].h = h;
        g_pd.zr[i].pitch = pitch;
        g_pd.zr[i].xfmt = xfmt;
        HleCmdObj *c = begin(HLE_OP_OBJ_CREATE, sizeof(*c));
        memset(c, 0, sizeof(*c));
        c->s = (HleSurfDesc){ .id = g_pd.zr[i].id, .xfmt = halves ? xfmt : HLE_XFMT_LIN_A8R8G8B8,
                              .w = w, .h = h, .pa = pa, .pitch = pitch, .levels = 1, .faces = 1 };
        hle_fe_commit();
        hle_log("xbased-hle-pb", "texture %08x (%ux%u, rows %u bytes apart) reads depth target %u", pa, w, h, pitch,
                src->id);
        if (h > src->d.h) {
            /* its rows past the depth buffer, as the memory holds them */
            const HleRect r = { 0, (int32_t)src->d.h, (int32_t)w, (int32_t)h };
            const int32_t pt[1][2] = { { 0, (int32_t)src->d.h } };
            hle_res_upload(g_pd.zr[i].id, pa, pitch, 1, &r, pt);
        }
    }
    /* What the CPU wrote into the memory since is the memory's now: its rows
     * go into the texture's image, and the back end converts the depth image
     * again only once the depth buffer is written after them (cmd_zread).
     * Splinter Cell Chaos Theory draws its boot and loading pictures from its
     * depth buffer's memory, written on the CPU: converted from the cleared
     * depth image instead, they were 0xFFFFFF00, a yellow screen) */
    {
        const uint32_t len = h ? pitch * (h - 1) + w * bpp : 0;
        if (fresh ? hle_mem_written(pa, len) : span_written(pa, len, g_pd.zr[i].edge_hash)) {
            const HleRect r = { 0, 0, (int32_t)w, (int32_t)h };
            const int32_t pt[1][2] = { { 0, 0 } };
            hle_res_upload(g_pd.zr[i].id, pa, pitch, 1, &r, pt);
            if (g_pd.zr_uploads++ < 8) {
                hle_log("xbased-hle-pb", "texture %08x over depth target %u: the CPU's writes (%ux%u, "
                        "first 8 logged)", pa, src->id, w, h);
            }
            span_edges_set(pa, len, g_pd.zr[i].edge_hash);
        } else if (fresh) {
            span_edges_set(pa, len, g_pd.zr[i].edge_hash);
        }
    }
    zwrite_due(src);
    g_pd.zr[i].src = src->id;
    g_pd.zr[i].used = ++g_pd.zr_clock;
    HleCmdZRead *z = begin(HLE_OP_ZREAD, sizeof(*z));
    z->dst = g_pd.zr[i].id;
    z->src = src->id;
    memcpy(z->map, map, 4);
    hle_fe_commit();
    return g_pd.zr[i].id;
}

/* A texture's span starts and ends inside pages it may share with other
 * data the CPU rewrites (dynamic vertices, other resources). Checked by the
 * pages' dirty bits alone, at every use, such a page was write-protected
 * again by each draw and written by the CPU before the next: a host fault a
 * page a draw and the texture defined (uploaded) again each time; Burnout 3
 * redefined ~90 textures a frame and took ~14k faults a second. Instead the
 * pages wholly inside the span count by their dirty bits; the first and last
 * by the span's bytes on them against their hashes at definition. A dirty
 * edge page is left writable (no fault per write), and its bytes compared at
 * each use: XXH3 (SIMD), as a serial multiply chain they were ~22% of the
 * decoder in a Burnout 3 race. */
static uint64_t span_hash(uint32_t pa, uint32_t len)
{
    const uint8_t *m = hle_pa_ptr(pa, len);
    return m ? XXH3_64bits(m, len) : 0;
}

/* The writes reported to a texture's pages (mem/barrier.c hle_mem_wseq_sum):
 * its inner pages' sum, its first and last pages' counts. The dirty bits are
 * not the texture's alone: any other user of its memory (another texture
 * over it, a target's copy, a barrier's arm) takes them in and protects the
 * pages again, and a write it took was lost to the texture. Return of the
 * King's walls kept the stale texels of the memory's earlier texture, a
 * smear of another level's stone, until a reload defined them again. The
 * counts only grow. */
static uint64_t tex_wseq(const PbTex *t, uint32_t *w0, uint32_t *wl)
{
    const uint32_t lo = t->pa, hi = lo + t->bytes, p0 = lo & ~4095u, pl = (hi - 1) & ~4095u;
    const uint64_t sum = hle_mem_wseq_sum(lo, t->bytes, w0, wl, NULL);
    return sum - *w0 - (pl != p0 ? *wl : 0);
}

static void tex_edges_set(PbTex *t)
{
    const uint32_t lo = t->pa, hi = lo + t->bytes, p0 = lo & ~4095u, pl = (hi - 1) & ~4095u;
    t->edge_hash[0] = span_hash(lo, MIN(hi, p0 + 4096) - lo);
    t->edge_hash[1] = pl != p0 ? span_hash(pl, hi - pl) : 0;
    t->wmid = tex_wseq(t, &t->w0, &t->wl);
}

static bool edge_dirty(uint32_t page)
{
    return hle_host_mem_dirty((uint32_t)(hle_ram_addr_base() + page));
}

static bool tex_written(PbTex *t)
{
    if (!t->bytes) {
        return false;
    }
    const uint32_t lo = t->pa, hi = lo + t->bytes, p0 = lo & ~4095u, pl = (hi - 1) & ~4095u;
    uint32_t w0, wl;
    const uint64_t wmid = tex_wseq(t, &w0, &wl);
    /* the dirty bits taken in as well: they keep the inner pages protected,
     * so a write from now on faults and counts */
    const bool dirty = pl > p0 + 4096 && hle_mem_written(p0 + 4096, pl - p0 - 4096);
    if (dirty || wmid != t->wmid) {
        return true;
    }
    /* an edge page a neighbour shares: its bytes there, if written since */
    if ((w0 != t->w0 || edge_dirty(p0)) && span_hash(lo, MIN(hi, p0 + 4096) - lo) != t->edge_hash[0]) {
        return true;
    }
    if (pl != p0 && (wl != t->wl || edge_dirty(pl)) && span_hash(pl, hi - pl) != t->edge_hash[1]) {
        return true;
    }
    t->w0 = w0;
    t->wl = wl;
    return false;
}

/* Palettes hashed, by address (direct-mapped), their bytes kept for the
 * compare: equal bytes, equal hash. A palette was hashed for each draw of
 * each paletted stage (128 rounds of multiplies; Crimson Sea ~4% of the
 * decoder); one entry per stage missed, its stages switching palettes
 * from draw to draw. */
#define PAL_HASHES 64u
typedef struct PalHash {
    bool ok;
    uint32_t pa, n, hash;
    uint8_t bytes[4 * 256];
} PalHash;
static PalHash g_pal_hash[PAL_HASHES];

/* A linear texture over memory a colour target with its pitch and texel size
 * covers from an earlier address (a part of it, past its first row or texel):
 * that part of the target, copied by the GPU into the texture's image (the
 * object there, dst, else a new one) when the target was drawn after the
 * image was last written, before the draw that samples it (the NV2A reads
 * the memory before the draw writes it). Breakdown draws its 640 x 448 scene
 * at row 16 of a 640 x 480 frame buffer, into a target of its own there or
 * the frame buffer clipped to it, and samples it from row 16 for its post
 * pass: from memory, which holds nothing the GPU drew, or the target there
 * not drawn this frame, the pass painted the scene black under its HUD. 0:
 * no such target. */
static uint32_t target_part(uint32_t pa, uint32_t code, const HleFmtInfo *fi, uint32_t pitch,
                            uint32_t w, uint32_t h, PbObj *dst)
{
    PbObj *src = NULL;
    uint64_t sw = 0;                        /* its age over the part's rows (rows_age) */
    if (!pitch) {
        return dst ? dst->id : 0;           /* a stage's pitch not set: no rows to find it by */
    }
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *o = &g_pd.objs[i];
        const HleFmtInfo *oi = !o->owner && o->d.pitch == pitch && !o->d.parent ? hle_fmt_info(o->d.xfmt) : NULL;
        if (oi && !(oi->flags & HLE_FI_DEPTH) && oi->bpp == fi->bpp && o->d.pa < pa &&
            pa - o->d.pa < pitch * o->d.h) {
            const uint32_t oy = (pa - o->d.pa) / pitch;
            const uint64_t ow = rows_age(o, oy, oy + h);
            if (!src || ow > sw) {
                src = o;
                sw = ow;
            }
        }
    }
    const uint32_t bytes = fi->bpp / 8, rel = src ? pa - src->d.pa : 0;
    const uint32_t x = bytes ? rel % pitch / bytes : 0, y = src ? rel / pitch : 0;
    /* The CPU wrote the target's memory since its image was taken in (its
     * memory the newer, or the old paths' dirty rows): the part is copied
     * again, the image getting the memory first (coh_first_write below),
     * whatever the texture's image's age. Alter Echo's intro movie, Bink
     * frames the CPU writes into a 640 x 480 texture inside the memory of a
     * 640 x 576 back buffer it drew before: the part was copied once, and
     * the movie stayed on its first frame while it played (#197). */
    HleRowRuns cr;
    const bool cpu = src && (coh_mem_newer(src) || obj_cpu_rows(src, &cr, false));
    /* The texture's own target there drawn after the source, all of the
     * part in it and its memory not the newer (the coherence's counts): its
     * image is what the memory holds, whatever moved under the older one
     * since. Wallace & Gromit takes its blur targets from a heap that moves
     * on each frame or so, new ones a few rows past the last frame's; the
     * images landed there under the old ones counted as their memory's
     * writes, and a part of an old target, the memory uploaded into it,
     * went over the blur just drawn: the frame washed out with an old view
     * and rows of noise over it, for a frame (#768). */
    uint32_t dl;
    if (src && dst && dst->written > sw && dst->d.pitch == pitch && dst->d.w >= w && dst->d.h >= h &&
        coh_managed(dst, &dl) && !coh_mem_newer(dst)) {
        return dst->id;
    }
    /* A part may run past the target's last row: those rows are the
     * memory's (Evil Dead: A Fistful of Boomstick draws each item's picture
     * into a 256 x 256 target and samples it from row 4, 256 rows: from
     * memory alone the inventory showed the item chosen before, its pickup
     * box an empty black frame, #449). Most of it within the target. */
    const uint32_t ch = src && y < src->d.h ? MIN(h, src->d.h - y) : 0;
    if (!src || !bytes || rel % pitch % bytes || x + w > src->d.w || 2 * ch < h || !sw ||
        (dst && sw <= dst->written && !cpu)) {
        return dst ? dst->id : 0;           /* the image there is the newer */
    }
    /* The part goes into an image of its own size. Copied into a larger one
     * there, that image was marked written whole: the newest over rows the
     * copy didn't refresh, and the next part below came from those rows.
     * Prince of Persia: Warrior Within draws its glow's levels into one
     * 640 x 480 target (80 x 60 at row 360, 40 x 30 at 420, 20 x 15 at 450,
     * 10 x 7 at 465) and adds them up from four textures; the first, 80 x 60
     * at row 360, took the 640 x 480 target based there, and the other three
     * were copied from its stale rows below: after a white flash the screen
     * stayed white. A larger image kept (none of the part's size to be had)
     * keeps its own age. */
    if (!dst || dst->d.w > w || dst->d.h > h) {
        PbObj *own = obj_of(object(pa, code, pitch, w, h));
        if (own && own != src && (!dst || (own->d.w == w && own->d.h == h))) {
            if (own->written >= sw && !cpu) {
                return own->id;             /* copied since the source's last draw */
            }
            dst = own;
        }
        if (!dst || dst == src) {
            return 0;
        }
    }
    const bool whole = w >= dst->d.w && h >= dst->d.h;
    if (ch < h) {
        HLE_RUN_STATIC(unsigned, s_told, 0)
        if (s_told++ < 4) {
            hle_log("xbased-hle-pb", "texture %08x %ux%u: rows %u.. of target %u (%ux%u), %u of them past its end "
                    "(first 4 logged)", pa, w, h, y, src->id, src->d.w, src->d.h, h - ch);
        }
    }
    /* each image with its memory's newer bytes first (coh_first_write: the
     * CPU's, a copy's; the part's, unless the copy covers all of it: rows
     * past the target's end stay the memory's) */
    coh_first_write(src, false);
    coh_first_write(dst, whole && ch == h);
    HleCmdCopy *c = begin(HLE_OP_COPY, sizeof(*c));
    memset(c, 0, sizeof(*c));
    c->src = src->id;
    c->dst = dst->id;
    c->nrects = 1;
    c->rect[0] = (HleRect){ (int32_t)x, (int32_t)y, (int32_t)(x + w), (int32_t)(y + ch) };
    hle_fe_commit();
    hle_mem_written(pa, pitch * ch);        /* the image holds the copy, not the memory */
    if (whole) {
        dst->written = ++g_pd.wseq;
        dst->mem_pitch = 0;
    }
    obj_gpu_rows(dst, (uint64_t)y + ch);
    coh_drawn(dst);
    return dst->id;
}

/* The texture stage s samples: the object id, 0 if it can't be drawn;
 * *unset when the stage has none (CONTROL0 disabled), *lin when its format
 * is linear (sampled by texel coordinates). */
/* A linear texture taller than the colour target over its memory (the same
 * pitch, no wider): the surface it reads is that tall, and the target a view
 * of its top rows, as object() makes the tallest one the binds there take. A
 * linear target is only as tall as the clips that bound it reach, and after
 * a savestate's load the first bind sizes it by the clip the state was saved
 * with: SoulCalibur II's 640 x 960 back buffer came back 640 x 825 (its
 * frames' viewport, never the whole surface again), and D3D's Present,
 * which filters all of it into the 640 x 480 front buffer, read the memory
 * each frame instead, the image landed there first: the picture at the
 * console's resolution, and a landing a frame (#418). Made the texture's
 * height: the target's image in its top rows, the memory below them. Only a
 * target the coherence keeps (its memory's writes tracked), not the one
 * being drawn into, and up to twice its height (Hunter: The Reckoning -
 * Redeemer's supersampled back buffer is twice its frame's); its landings
 * stay the rows the GPU drew. NULL: none. */
static PbObj *grow_target(PbObj *o, uint32_t th)
{
    uint32_t len;
    if (o == g_pd.rt_obj || o->owner || o->d.parent || !o->d.pitch || !coh_managed(o, &len) || th <= o->d.h ||
        th > 2u * o->d.h || th > 4096 || (uint64_t)o->d.pa + (uint64_t)o->d.pitch * th > hle_ram_size()) {
        return NULL;
    }
    const uint32_t oid = o->id, ow = o->d.w, oh = o->d.h, rows = land_rows(o);
    const bool cpu_used = o->cpu_used;
    const uint64_t cpu_frame = o->cpu_frame;
    rt_cpu_sync(oid);
    const uint32_t id = object(o->d.pa, o->d.xfmt, o->d.pitch, ow, th);
    PbObj *t = obj_of(id);
    o = obj_of(oid);                        /* (a slot may have gone to it) */
    if (!t || t == o) {
        return NULL;
    }
    if (!t->written) {
        rt_upload(t, id, false);            /* the memory (restored_pixels took it after a load) */
    }
    uint32_t tl;
    if (coh_managed(t, &tl)) {
        coh_synced(t, tl);
    }
    if (o) {
        HleCmdCopy *c = begin(HLE_OP_COPY, sizeof(*c));
        memset(c, 0, sizeof(*c));
        c->src = oid;
        c->dst = id;
        c->nrects = 1;
        c->rect[0] = (HleRect){ 0, 0, (int32_t)ow, (int32_t)oh };
        hle_fe_commit();
        t->written = ++g_pd.wseq;
        t->mem_pitch = 0;
        t->gpu_rows = rows;
        t->cpu_used = cpu_used;
        t->cpu_frame = cpu_frame;
        coh_drawn(t);
    }
    t->bound = ++g_pd.binds;                /* the one bound last there (object_at) */
    HLE_RUN_STATIC(unsigned, s_logged, 0)
    if (s_logged++ < 8) {
        hle_log("xbased-hle-pb", "surface %u (%08x %ux%u): sampled as %u rows, made that tall (%u)", oid,
                t->d.pa, ow, oh, th, id);
    }
    return t;
}

/* Whether what a linear texture reads of colour target o, its first h
 * rows at its pitch (fewer than o has), is newer in memory than in o's
 * image: the CPU's writes past those rows don't touch it. Their pages'
 * write counts as of the last time the whole target matched, every page
 * then tracked (a store faults and counts): unmoved, the image's rows
 * stand. Otogi 2 copies each frame into the top 240 rows of a 640 x 480
 * target and blends that back as a 640 x 240 texture for its afterimage,
 * and every second or so its CPU writes the memory below. Judged newer as
 * a whole, the texture came from memory the image never landed in, black,
 * and two frames of a cutscene went dark at a time (#728). */
static bool tex_mem_newer(PbObj *o, uint32_t pitch, uint32_t h)
{
    if (!pitch || pitch != o->d.pitch || !h || h >= o->d.h || o->d.parent) {
        return coh_mem_newer(o);
    }
    const uint32_t len = pitch * h;
    uint32_t w0, wl;
    const uint64_t sum = hle_mem_wseq_sum(o->d.pa, len, &w0, &wl, NULL);
    bool armed = true;
    for (uint32_t p = o->d.pa & ~4095u; armed && p < o->d.pa + len; p += 4096) {
        armed = !hle_host_mem_open(p);
    }
    if (!coh_mem_newer(o)) {
        o->rows_len = armed ? len : 0;
        o->rows_sum = sum;
        return false;
    }
    if (o->mem_pend || !o->written) {
        return true;                        /* a copy lands there, or no image: not the CPU's writes */
    }
    return !armed || o->rows_len != len || o->rows_sum != sum;
}

/* A linear target the old paths keep (small, a frame buffer, one the CPU
 * uses: coh_managed) whose image has what its memory has, as rows: the
 * CPU's writes went into it last (rt_cpu_sync), or a texture was defined
 * from there since it was drawn, or nothing was. A texture that isn't those
 * rows, swizzled or of another pitch, reads the memory: in the image its
 * texels lie elsewhere. Morrowind clears a 64 x 64 target for each
 * character's shadow (D3D's clear of a swizzled surface names it linear),
 * frees it when the character is gone and loads its menus' pictures into
 * that memory: "Save" came out as the first half of its bytes in rows of 64,
 * gold dashes across the screen, until the next place it loaded (#441,
 * #774). */
static bool rows_of_mem(PbObj *o)
{
    uint32_t len;
    if (!o->d.pitch || coh_managed(o, &len)) {
        return false;                       /* (a kept one: coh_mem_newer) */
    }
    rt_cpu_sync(o->id);
    return !o->written || o->mem_rows == o->written || obj_superseded(o);
}

static uint32_t texture(unsigned s, bool *unset, bool *lin, bool *zcol)
{
    uint32_t b = 64 * s;
    *unset = false;
    *lin = false;
    *zcol = false;
    g_mov.tex[s] = NULL;
    if (!(R(NV097_SET_TEXTURE_CONTROL0 + b) & 0x40000000u)) {
        *unset = true;
        return 0;
    }
    uint32_t off = R(NV097_SET_TEXTURE_OFFSET + b), fmt = R(NV097_SET_TEXTURE_FORMAT + b);
    uint32_t code = HLE_FMT_CODE(fmt), size = 0, pa = off & 0x0FFFFFFFu;
    const HleFmtInfo *fi = hle_fmt_info(code);
    *lin = fi && (fi->flags & HLE_FI_LIN);
    if (*lin) {
        uint32_t rect = R(NV097_SET_TEXTURE_IMAGE_RECT + b), pitch = R(NV097_SET_TEXTURE_CONTROL1 + b) >> 16;
        size = (MAX(rect >> 16, 1u) - 1) | (MAX(rect & 0xFFFF, 1u) - 1) << HLE_SIZE_HEIGHT_SHIFT |
               (MAX(pitch, 64u) / 64 - 1) << HLE_SIZE_PITCH_SHIFT;
        static const uint8_t k_halves[4] = { HLE_ZREAD_HALVES, 0, 0, 0 };
        uint8_t map[4];
        uint32_t zid = hle_res_zread_map(code, map) ? zread(pa, rect >> 16, rect & 0xFFFF, pitch, map, code) :
                       code == HLE_XFMT_LIN_L16 ? zread(pa, rect >> 16, rect & 0xFFFF, pitch, k_halves, code) : 0;
        if (zid) {
            return zid;
        }
    }
    /* a render target's memory: its image (with what the CPU wrote there).
     * Only a target of the texture's kind, colour or depth, and of those
     * the one bound last: memory D3D reuses holds several (Fable's glow
     * textures sampled a stale depth target there, compared as a shadow
     * map, and washed the frame out). */
    const bool want_depth = fi && (fi->flags & HLE_FI_DEPTH);
    if ((fmt & 4) && fi && (fi->flags & HLE_FI_SWZ) && fi->bpp >= 8) {
        /* a cube: its faces' targets, if that is what its memory is */
        const uint32_t cw = 1u << ((fmt >> 20) & 0xF), levels = MAX((fmt >> 16) & 0xF, 1u);
        uint32_t stride = 0;
        for (uint32_t l = 0; l < levels; l++) {
            const uint32_t lw = MAX(cw >> l, 1u);
            stride += lw * lw * (fi->bpp / 8);
        }
        stride = (stride + 127) & ~127u;    /* faces 128-byte aligned (XGSetCubeTextureHeader) */
        const uint32_t cube = cube_of_targets(pa, code, cw, stride);
        if (cube) {
            return cube;
        }
    } else if (fi && (fi->flags & HLE_FI_SWZ) && fi->bpp >= 8 && ((fmt >> 4) & 0xF) == 2 &&
               ((fmt >> 16) & 0xF) > 1) {
        /* a mipmapped 2D texture: its levels' targets, if that is what its memory is */
        const uint32_t mips = mips_of_targets(pa, code, 1u << ((fmt >> 20) & 0xF), 1u << ((fmt >> 24) & 0xF),
                                              (fmt >> 16) & 0xF);
        if (mips) {
            return mips;
        }
    }
    /* A compressed texture is never a target's image (the NV2A renders into
     * no DXT format): over a target's memory it is the title's data, loaded
     * there since. Forza's loading screen before each track is a 1024 x 512
     * DXT5 picture in the memory its menus' depth buffer and a 1280 x 240
     * colour pass used; sampled as that target, the CPU's DXT bytes uploaded
     * into it as colour, the picture was the clear colour (teal). */
    const bool dxt = fi && (fi->flags & HLE_FI_DXT);
    PbObj *best = NULL;
    /* nor a colour target whose memory is newer than its image
     * (coh_mem_newer: a copy into it, its twin's image landed there, the
     * title's writes): the memory is what the NV2A samples */
    coh_adopt();
    /* (a linear texture's rows: tex_mem_newer) */
    const bool lin_rows = fi && (fi->flags & HLE_FI_LIN);
    const uint32_t lin_pitch = lin_rows ? R(NV097_SET_TEXTURE_CONTROL1 + b) >> 16 : 0;
    const uint32_t lin_h = lin_rows ? R(NV097_SET_TEXTURE_IMAGE_RECT + b) & 0xFFFF : 0;
    /* nor a cube's face or a texture level's view (its owner's image, which
     * the coherence doesn't keep: the title's writes there go unseen)
     * smaller than a swizzled texture: that memory holds the title's data
     * since, read as a texture of its own. The Matrix: Path of Neo decodes
     * its movies into two 512 x 256 textures, one of them over a face of a
     * 64 x 64 cube drawn before; each frame from that one sampled the face,
     * and the movie flashed white (#573) */
    const uint32_t sw = fi && !(fi->flags & HLE_FI_LIN) ? 1u << ((fmt >> 20) & 0xF) : 0;
    const uint32_t sh = sw ? 1u << ((fmt >> 24) & 0xF) : 0;
    bool passed = false;                    /* a target whose memory the texture reads instead (rows_of_mem) */
    for (unsigned i = 0; !dxt && i < g_pd.nobjs; i++) {
        PbObj *o = &g_pd.objs[i];
        const HleFmtInfo *oi = o->d.pa == pa && !o->owner &&
                               !(o->d.parent && (sw > o->d.w || sh > o->d.h)) ? hle_fmt_info(o->d.xfmt) : NULL;
        if (!oi || !!(oi->flags & HLE_FI_DEPTH) != want_depth || (best && o->bound <= best->bound) ||
            (!want_depth && tex_mem_newer(o, lin_pitch, lin_h))) {
            continue;
        }
        if (!want_depth && (!lin_rows || o->d.pitch != lin_pitch) && rows_of_mem(o)) {
            passed = true;
            continue;
        }
        best = o;
    }
    /* A linear texture: the target its rows are (rows_at: its pitch, at
     * least its size, the one written last), unless that one's memory is
     * the newer in more than half of its rows (fewer, its image takes those:
     * coh_take_rows). With none, over one laid out otherwise (swizzled, or
     * smaller than the texture) it reads the memory, as the NV2A does, that
     * target's image landed there first if it is the newer; one as large of
     * another pitch keeps its image. Not the target the draw renders into
     * (its draw is open). */
    if (fi && (fi->flags & HLE_FI_LIN) && !want_depth && !dxt) {
        const uint32_t tp = R(NV097_SET_TEXTURE_CONTROL1 + b) >> 16, tr = R(NV097_SET_TEXTURE_IMAGE_RECT + b);
        PbObj *fit = rows_at(pa, tp, tr >> 16, tr & 0xFFFF);
        const HleFmtInfo *bi = best && !fit ? hle_fmt_info(best->d.xfmt) : NULL;
        if (bi && best->d.pitch == tp && (tr >> 16) <= best->d.w && (tr & 0xFFFF) > best->d.h &&
            bi->bpp == fi->bpp) {
            fit = grow_target(best, tr & 0xFFFF);
        }
        if (fit && (!tex_mem_newer(fit, tp, tr & 0xFFFF) ||
                    (hle_fmt_info(fit->d.xfmt)->bpp == fi->bpp && coh_take_rows(fit, fit->d.h / 2)))) {
            best = fit;
        } else if (best && best != g_pd.rt_obj &&
                   (!best->d.pitch || (tr >> 16) > best->d.w || (tr & 0xFFFF) > best->d.h)) {
            const uint64_t lv = coh_land(best);
            if (lv) {
                coh_wait(lv);
            }
            best = NULL;
        }
    }
    /* A linear D24S8 texture over a 32-bit colour target's memory, no depth
     * buffer there: the depth words a draw wrote as colour, compared as a
     * shadow buffer (vk/draw.c, psh.c shadow_sample). Splinter Cell Pandora
     * Tomorrow copies pieces of its passing train's 1024 x 512 shadow buffer,
     * read as A8R8G8B8, into 128 x 128 colour targets, and its light shafts
     * compare their depth with those; with no texture the stage was white,
     * every compare passed and the shafts shone through the tunnel's walls
     * instead of its windows (#540) */
    if (want_depth && !best && code == HLE_XFMT_LIN_D24S8) {
        const uint32_t tp = R(NV097_SET_TEXTURE_CONTROL1 + b) >> 16, tr = R(NV097_SET_TEXTURE_IMAGE_RECT + b);
        PbObj *col = NULL;
        for (unsigned i = 0; i < g_pd.nobjs; i++) {
            PbObj *o = &g_pd.objs[i];
            const HleFmtInfo *oi = o->d.pa == pa && !o->owner ? hle_fmt_info(o->d.xfmt) : NULL;
            if (oi && !(oi->flags & HLE_FI_DEPTH) && oi->bpp == 32 && o->d.pitch == tp &&
                o->d.w >= (tr >> 16) && o->d.h >= (tr & 0xFFFF) && (!col || o->written > col->written)) {
                col = o;
            }
        }
        if (col && !coh_mem_newer(col)) {
            rt_cpu_sync(col->id);
            *zcol = true;
            return col->id;
        }
    }
    if (best) {
        zwrite_due(best);
        rt_cpu_sync(best->id);
    }
    if (fi && (fi->flags & HLE_FI_LIN) && !want_depth && !dxt && (!best || best->d.pitch)) {
        const uint32_t rect = R(NV097_SET_TEXTURE_IMAGE_RECT + b);
        const uint32_t part = target_part(pa, code, fi, R(NV097_SET_TEXTURE_CONTROL1 + b) >> 16,
                                          rect >> 16, rect & 0xFFFF, best);
        if (part) {
            return part;
        }
    }
    if (best) {
        return best->id;
    }
    uint32_t pal_reg = code == HLE_XFMT_P8 ? R(NV097_SET_TEXTURE_PALETTE + b) : 0;
    /* signed channels (SET_TEXTURE_FILTER 31:28) in a format of 8-bit ones:
     * a texture of its own, its bytes flipped where defined (hle_tex_sign_xor),
     * so the host's filtering and mipmaps blend them as signed values */
    HLE_RUN_STATIC(int, nosign, -1) /* debug: XBASED_HLE_TEXSIGN=0 (vk/draw.c), as defined */
    if (nosign < 0) {
        const char *e = nc_devenv("XBASED_HLE_TEXSIGN");
        nosign = e && !strcmp(e, "0");
    }
    unsigned eff;
    const uint32_t sx = nosign ? 0 : hle_tex_sign_xor(code, (R(NV097_SET_TEXTURE_OFFSET + b + 0x14) >> 28) & 15,
                                                      &eff);
    const uint32_t row = lin_rows ? MAX(lin_pitch, 64u) : 0;    /* (size holds it in units of 64) */
    uint32_t key[5] = { off, fmt, size, lin_rows ? row : pal_reg, sx };
    uint32_t h = hash32(key, sizeof(key)) % TEX_SLOTS;
    PbTex *t = &g_pd.tex[h];
    while (t->id && memcmp(t->key, key, sizeof(key))) {
        h = (h + 1) % TEX_SLOTS;
        t = &g_pd.tex[h];
    }
    bool redefine = false;
    if (!t->id) {
        if (g_pd.ntex >= TEX_MAX) {
            tex_evict();
            return texture(s, unset, lin, zcol);
        }
        memcpy(t->key, key, sizeof(key));
        t->id = g_pd.next_id++;
        t->checked = g_pd.epoch;
        g_pd.ntex++;
        redefine = true;
        movie_pic(&t->pic);
    } else if (t->ok) {
        /* texels written since, checked at every use: the decoder copies a
         * texture's texels when it decodes the draw, before any later fence
         * lets the CPU write them again (Crimson Skies writes each label's
         * string into one texture between its draws) */
        t->checked = g_pd.epoch;
        coh_pend_wait(t->pa, t->bytes);             /* a copy queued into it lands first */
        redefine = tex_written(t);
        if (redefine) {
            movie_pic(&t->pic);
        }
    }
    g_mov.tex[s] = &t->pic;
    static uint32_t pal[256];
    uint32_t npal = 0, pal_hash = 0;
    const uint8_t *pal_mem = NULL;
    if (pal_reg) {
        /* hashed by words where it is (byte by byte, 4 stages a draw, it was
         * a sixth of the decoder's time); copied only to define */
        npal = 256u >> ((pal_reg >> 2) & 3);
        coh_pend_wait(pal_reg & 0x0FFFFFC0u, 4 * npal);    /* a copy queued into it lands first */
        pal_mem = hle_pa_ptr(pal_reg & 0x0FFFFFC0u, 4 * npal);
        if (pal_mem) {
            const uint32_t ppa = pal_reg & 0x0FFFFFC0u;
            PalHash *ph = &g_pal_hash[(ppa >> 6) % PAL_HASHES];
            if (ph->ok && ph->pa == ppa && ph->n == npal && !memcmp(ph->bytes, pal_mem, 4 * npal)) {
                pal_hash = ph->hash;
            } else {
                uint64_t h = 0x9E3779B97F4A7C15ull;
                for (uint32_t i = 0; i < 4 * npal; i += 8) {
                    uint64_t w;
                    memcpy(&w, pal_mem + i, 8);
                    h = (h ^ w) * 0x100000001B3ull;
                    h ^= h >> 29;
                }
                pal_hash = (uint32_t)(h ^ (h >> 32));
                ph->ok = true;
                ph->pa = ppa;
                ph->n = npal;
                ph->hash = pal_hash;
                memcpy(ph->bytes, pal_mem, 4 * npal);
            }
        } else {
            npal = 0;
        }
        redefine |= t->ok && pal_hash != t->pal_hash;
    }
    if (redefine && pal_mem) {
        memcpy(pal, pal_mem, 4 * npal);
    }
    if (redefine) {
        const uint32_t hdr[6] = { HLE_COMMON_TYPE_TEXTURE | 1, off, sx, fmt, size, row };
        uint32_t bytes = 0;
        const uint32_t want = hle_draw_tex_bytes(hdr);
        coh_pend_wait(pa, want);                    /* a copy queued into its texels lands first */
        if (passed) {
            wb_wait(pa, want);                      /* ... and that target's image, on its way there */
        }
        /* its writes' count and edges taken, then its pages cleaned, then
         * its texels copied: a store of the guest's CPU, which runs beside
         * the decoder, lands either before the clean (the copy has it) or
         * faults after it and counts, and the next use defines the texture
         * again. Copied first, cleaned and counted after, a store between the
         * copy and the count went in neither and stayed out for good: Halo 2
         * draws its menus' letters into one texture as they load from its
         * cache drive, and with the console's drive timing a letter now and
         * then never showed ("CAMPAI N OPTIONS", #663) */
        t->pa = pa;
        t->bytes = want;
        if (want) {
            tex_edges_set(t);
            hle_mem_written(pa, want);
        }
        t->ok = hle_draw_tex_define(t->id, hdr, pal, npal, &bytes) != 0;
        t->bytes = bytes;
        t->pal_hash = pal_hash;
        if (t->ok) {
            if (bytes != want) {                    /* (a size of its own: counted and cleaned after) */
                tex_edges_set(t);
                hle_mem_written(pa, bytes);
            }
            mem_supersedes(pa, bytes);
            g_pd.tex_defs++;
        }
    }
    return t->ok ? t->id : 0;
}

/* Stage s's 32-bit byte order where the object it samples (id) is a colour
 * target, A8R8G8B8 or X8R8G8B8 as the NV2A renders, and the texture's format
 * another 8888 order: HLE_DRAW_ORD_*, the back end reading the target's
 * texels in the texture's order (vk/surf.c hle_surf_order_view). 0: the
 * target's own order, or no target (a texture, a z-read: their own bytes).
 * An 8-bit target (B8) read as A8 or AL8: its byte as their channels. Group
 * S Challenge draws its trees' shadow map (an L8 view of a 16-bit target)
 * over its car's shadow buffer as A8, alpha-tested, depth 0 where a tree
 * shades the car; read as luminance, alpha 1 passed everywhere and the car
 * lost its whole light, paint dark and no highlights. */
static uint32_t tex_order(unsigned s, uint32_t id)
{
    uint32_t ord;
    switch (HLE_FMT_CODE(R(NV097_SET_TEXTURE_FORMAT + 64 * s))) {
    case HLE_XFMT_A8: case HLE_XFMT_LIN_A8:
    case HLE_XFMT_AL8: case HLE_XFMT_LIN_AL8: {
        /* an 8-bit target's byte as A8's alpha (white) or AL8's four */
        const PbObj *o = obj_of(id);
        const uint32_t f = HLE_FMT_CODE(R(NV097_SET_TEXTURE_FORMAT + 64 * s));
        return o && !o->owner && (o->d.xfmt == HLE_XFMT_L8 || o->d.xfmt == HLE_XFMT_LIN_L8) ?
               (f == HLE_XFMT_A8 || f == HLE_XFMT_LIN_A8 ? HLE_DRAW_ORD_A8 : HLE_DRAW_ORD_AL8) : 0;
    }
    case HLE_XFMT_A8B8G8R8: case HLE_XFMT_LIN_A8B8G8R8:
        ord = HLE_DRAW_ORD_ABGR;
        break;
    case HLE_XFMT_B8G8R8A8: case HLE_XFMT_LIN_B8G8R8A8:
        ord = HLE_DRAW_ORD_BGRA;
        break;
    case HLE_XFMT_R8G8B8A8: case HLE_XFMT_LIN_R8G8B8A8:
        ord = HLE_DRAW_ORD_RGBA;
        break;
    default:
        return 0;
    }
    const PbObj *o = obj_of(id);
    if (!o || o->owner) {
        return 0;
    }
    switch (o->d.xfmt) {
    case HLE_XFMT_A8R8G8B8: case HLE_XFMT_X8R8G8B8:
    case HLE_XFMT_LIN_A8R8G8B8: case HLE_XFMT_LIN_X8R8G8B8:
        return ord;
    default:
        return 0;
    }
}

/* Stage s samples an A8R8G8B8 colour target (id) as X8R8G8B8: the NV2A's
 * texture unit reads its alpha as 1 whatever the target's bytes hold. The
 * Third Age clears its frame to alpha 0, draws the scene without touching
 * alpha and builds its glow from the frame read as X8R8G8B8, each tap
 * weighted by that alpha: read as the target's own A8R8G8B8 the glow was
 * nothing, and the intro's green haze was gone (#624). */
static bool tex_x_alpha(unsigned s, uint32_t id)
{
    switch (HLE_FMT_CODE(R(NV097_SET_TEXTURE_FORMAT + 64 * s))) {
    case HLE_XFMT_X8R8G8B8: case HLE_XFMT_LIN_X8R8G8B8:
        break;
    default:
        return false;
    }
    const PbObj *o = obj_of(id);
    return o && !o->owner && (o->d.xfmt == HLE_XFMT_A8R8G8B8 || o->d.xfmt == HLE_XFMT_LIN_A8R8G8B8);
}

static void state(void)
{
    /* nothing it is built from changed since the last draw's (most change
     * only their textures, arrays, transforms and constants): that state.
     * hle_kelvin_state alone was ~7% of Blinx's decoder, every draw. */
    const uint32_t gen = hle_kelvin_state_gen();
    if (g_pd.st_sent && gen == g_pd.st_gen && g_pd.st.xs == MAX(g_pd.aa_x, 1u) &&
        g_pd.st.ys == MAX(g_pd.aa_y, 1u)) {
        return;
    }
    HleCmdState st;
    memset(&st, 0, sizeof(st));
    st.xs = MAX(g_pd.aa_x, 1u);
    st.ys = MAX(g_pd.aa_y, 1u);
    st.aa = st.xs > 1 || st.ys > 1;         /* the NV2A scales screen positions */
    hle_kelvin_state(&st);
    g_pd.st_gen = gen;
    /* what changed only: Blinx flips its cull face ~3500 times a frame,
     * and the whole state went each time (1.3 KB, ~5 MB a frame) */
    g_phase = 2;
    hle_fe_state(&st, &g_pd.st, &g_pd.st_sent);
    g_phase = 0;
}

/* debug: a new value of debug.xbased.pbdraws=<n> logs the next n draws: the
 * target, each stage's texture registers and object, the vertex source, the
 * skinning mode and the first two attributes' formats (position, weights) */
static void drawlog(const HleCmdDraw *d, bool ff)
{
    HLE_RUN_STATIC(HleProp, prop, {0})
    HLE_RUN_STATIC(uint64_t, polled_epoch, UINT64_MAX)
    char v[NC_PROP_VALUE_MAX];
    /* looked at once a frame (or 4 ms of draws: a title that never flips
     * too): every 256 draws, the environment's lookup it comes to was 1% of
     * the decoder at 25000 draws a frame (#429) */
    if (polled_epoch != g_pd.epoch) {
        polled_epoch = g_pd.epoch;
        if (hle_prop_new(&prop, "debug.xbased.pbdraws", v)) {
            g_dlog_left = atoi(v);
        }
    }
    if (g_dlog_left <= 0) {
        return;
    }
    g_dlog_left--;
    char tx[768];
    int o = 0;
    for (unsigned s = 0; s < 4; s++) {
        uint32_t b = 64 * s;
        if (!R(NV097_SET_TEXTURE_OFFSET + b) && !R(NV097_SET_TEXTURE_FORMAT + b)) {
            continue;
        }
        o += snprintf(tx + o, sizeof(tx) - (size_t)o, " t%u=%u%s[%08x f%08x c0 %08x c1 %08x r %08x"
                      " a %08x b %08x]", s,
                      d->tex[s], (d->tex_unset >> s) & 1 ? "(off)" : "", R(NV097_SET_TEXTURE_OFFSET + b),
                      R(NV097_SET_TEXTURE_FORMAT + b), R(NV097_SET_TEXTURE_CONTROL0 + b),
                      R(NV097_SET_TEXTURE_CONTROL1 + b), R(NV097_SET_TEXTURE_IMAGE_RECT + b),
                      R(0x1B08 + b), R(0x1B24 + b));
    }
    hle_log("xbased-hle-pb", "draw %llu: %s prim %u count %u rt %u ds %u nbind %u stride %u surf "
            "[f%08x c%08x z%08x p%08x clip %08x %08x mask %08x] f0 %08x %08x %08x %08x n %08x at %x/%x/%x bl %x/%08x "
            "z %x/%x/%x po %x %08x %08x skin %x va01 %08x %08x at %08x zclip %08x %08x zmm %x%s",
            (unsigned long long)g_pd.draws, ff ? "ff" : "prog", d->prim, d->count, g_pd.rt, g_pd.ds,
            d->nbind, d->bind_stride[0], R(NV097_SET_SURFACE_FORMAT), R(NV097_SET_SURFACE_COLOR_OFFSET),
            R(NV097_SET_SURFACE_ZETA_OFFSET), R(NV097_SET_SURFACE_PITCH),
            R(NV097_SET_SURFACE_CLIP_HORIZONTAL), R(NV097_SET_SURFACE_CLIP_VERTICAL), R(0x0358),
            R(0x0A60), R(0x0A64), R(0x0A68), R(0x0A6C), R(0x1E60), R(0x0300), R(0x033C), R(0x0340),
            R(0x0304), R(0x034C), R(0x030C), R(0x035C), R(0x0354), R(0x0338), R(0x0384), R(0x0388), R(0x0328),
            R(NV097_SET_VERTEX_DATA_ARRAY_FORMAT), R(NV097_SET_VERTEX_DATA_ARRAY_FORMAT + 4),
            R(NV097_SET_VERTEX_DATA_ARRAY_OFFSET),
            R(0x0394), R(0x0398), R(0x1D78), tx);
}

/* A submit boundary: what was recorded goes to the GPU. */
static void kick(void)
{
    g_pd.epoch++;
    g_pd.vis_unsent = false;
    HleCmdFence *f = begin(HLE_OP_KICK, sizeof(*f));
    f->value = hle_fe_next_value();
    hle_fe_commit();
}

/* ---- visibility tests ----
 * D3D's Begin pushes SET_ZPASS_PIXEL_COUNT_ENABLE 1, its End 0 and then
 * GET_REPORT: the back end counts the draws between in occlusion queries
 * and writes the report (time stamp, pixels, status 0) once the GPU has
 * run them. A report written at once with no pixels hid every object
 * Fable tests for occlusion. */
/* debug (A/B of the GPU's cost): XBASED_HLE_PB_NOVIS=1, no occlusion queries:
 * every visibility test reports all its pixels passed (pbmode.c) */
bool hle_pbd_novis(void)
{
    HLE_RUN_STATIC(int, off, -1)
    if (off < 0) {
        const char *e = nc_devenv("XBASED_HLE_PB_NOVIS");
        off = e && !strcmp(e, "1");
    }
    return off;
}

/* debug: XBASED_HLE_PB_KICK_MS, the periodic submit boundary's interval
 * (default 4; 0: none, a frame's swap submits) */
static int64_t kick_interval_ns(void)
{
    HLE_RUN_STATIC(int64_t, ns, -1)
    if (ns < 0) {
        const char *e = nc_devenv("XBASED_HLE_PB_KICK_MS");
        ns = e ? (int64_t)atoi(e) * 1000000 : 4000000;
    }
    return ns;
}

static void vis_begin(void)
{
    if (!g_pd.device || g_pd.vis_open || hle_pbd_novis()) {
        return;
    }
    sync_rt();
    g_pd.vis_open = true;
    begin(HLE_OP_VIS_BEGIN, 0);
    hle_fe_commit();
}

bool hle_pbd_vis_report(uint32_t pa)
{
    if (!g_pd.on || !g_pd.device || hle_pbd_novis()) {
        return false;
    }
    g_pd.vis_open = false;
    HleCmdVis *c = begin(HLE_OP_VIS_END, sizeof(*c));
    c->index = HLE_VIS_NO_INDEX;
    c->report = pa;
    c->pad = 0;
    c->expect = hle_fe_last_value() + 1;
    hle_fe_commit();
    g_pd.vis_unsent = true;
    g_pd.vis_tests++;
    return true;
}

/* ---- memory kept across a quick reboot ----
 * D3D's PersistDisplay copies the frame on screen into a contiguous surface
 * (CopyRects: a blit, into an image of that memory here) and persists it for
 * the next title, which the core boots afresh with the persisted memory
 * restored (native/kernel/mm.c). Before that the images over the memory go
 * back into it, the last writer last: Splinter Cell Chaos Theory draws its
 * mission's loading screen over the menu's last frame; restored from memory
 * the GPU never wrote, it was black around the loading video. Requests come
 * from the guest's thread, the decode thread serves them when it is idle. */
#define KEEP_MAX 8
static struct {
    uint32_t pa[KEEP_MAX], len[KEEP_MAX];
    uint32_t req, done;                 /* requests made, served (atomics) */
    uint64_t value;                     /* the submission the served readbacks complete with */
} g_keep;

void hle_pbd_keep(uint32_t pa, uint32_t len)
{
    const uint32_t r = __atomic_load_n(&g_keep.req, __ATOMIC_RELAXED);
    g_keep.pa[r % KEEP_MAX] = pa;
    g_keep.len[r % KEEP_MAX] = len;
    __atomic_store_n(&g_keep.req, r + 1, __ATOMIC_RELEASE);
}

/* The colour images over [pa, end) a draw, clear or copy wrote, back into
 * guest memory, in the order they were written: a target the coherence
 * keeps by its landing (coh_land, none when its memory is the newer), the
 * other linear ones' rows with the submission that goes next (*lv: the
 * latest value, a kick sends them). gpu_newer (a savestate's, over all of RAM): only
 * those whose memory the CPU hasn't written since the GPU did; the decoder
 * keeps objects after a title stops drawing into their memory, and one
 * written back over the data the title keeps there now corrupted it (PGR2
 * read a NULL pointer right after a save). Returns how many. */
static unsigned writeback_range(uint32_t pa, uint32_t end, bool gpu_newer, const char *what, uint64_t *lv)
{
    unsigned n = 0, kept = 0;
    uint64_t after = 0;
    for (;;) {
        PbObj *next = NULL;
        uint32_t len = 0;
        for (unsigned i = 0; i < g_pd.nobjs; i++) {
            PbObj *o = &g_pd.objs[i];
            const HleFmtInfo *fi = hle_fmt_info(o->d.xfmt);
            uint32_t ol;
            if (!coh_managed(o, &ol)) {
                ol = !o->owner && fi && !(fi->flags & (HLE_FI_DEPTH | HLE_FI_DXT)) ? o->d.pitch * o->d.h : 0;
            }
            if (ol && o->written > after && (!next || o->written < next->written) && o->d.pa < end &&
                o->d.pa + ol > pa) {
                next = o;
                len = ol;
            }
        }
        if (!next) {
            break;
        }
        after = next->written;
        if (obj_superseded(next)) {
            /* the title's data is there now (a texture defined from it), over
             * a target the coherence keeps too: its image would be landed */
            if (gpu_newer) {
                hle_log("xbased-hle-pb", "%s: surface %u (%08x %ux%u) kept: textures took its memory since "
                        "its last draw", what, next->id, next->d.pa, next->d.w, next->d.h);
            }
            kept++;
            continue;
        }
        if (obj_freed(next)) {
            kept++;                         /* the title's memory no longer */
            continue;
        }
        if (coh_managed(next, &len)) {
            const uint64_t l = coh_land(next);
            *lv = MAX(*lv, l);
            n += l != 0;
            continue;
        }
        HleRowRuns cr;
        if (gpu_newer && obj_cpu_rows(next, &cr, false)) {
            /* memory is newer: it stays (rt_cpu_sync uploads those rows
             * before the GPU next uses the image) */
            kept++;
            continue;
        }
        len = next->d.pitch * land_rows(next);   /* (the rows the GPU wrote) */
        const uint32_t fb = hle_res_rb_fb(len);
        if (!fb) {
            coh_pend_wait_inplace(next->d.pa, len);
        }
        HleCmdReadback *rb = begin(HLE_OP_READBACK, sizeof(*rb));
        memset(rb, 0, sizeof(*rb));
        const uint64_t v = hle_fe_last_value() + 1;     /* the submission it goes with */
        rb->surf = next->id;
        rb->pa = next->d.pa;
        rb->pitch = next->d.pitch;
        rb->arena_off = HLE_RB_DIRECT;
        rb->rows = len / next->d.pitch;
        hle_res_rb_land(rb, fb, len, v, false, 0, 0);
        hle_barrier_arm(next->d.pa, len, v);
        hle_fe_commit();
        wb_note(next->d.pa, len, v);
        next->mem_whole = next->written;
        obj_landing_queued(next);
        *lv = MAX(*lv, v);
        if (!gpu_newer) {
            hle_log("xbased-hle-pb", "%s %08x+%u: surface %u (%08x %ux%u) written back", what, pa, end - pa,
                    next->id, next->d.pa, next->d.w, next->d.h);
        }
        n++;
    }
    if (gpu_newer) {
        /* (Tomb Raider: Legend writes its front buffer every frame: the first
         * few, then one in 1024, not 20 lines a second) */
        HLE_RUN_STATIC(unsigned, s_calls, 0)
        if (s_calls < 8 || s_calls % 1024 == 0) {
            hle_log("xbased-hle-pb", "%s: %u surfaces written back, %u whose memory is newer kept (%u so far)",
                    what, n, kept, s_calls + 1);
        }
        s_calls++;
    }
    return n;
}

static void keep_serve(void)
{
    const uint32_t r = __atomic_load_n(&g_keep.req, __ATOMIC_ACQUIRE);
    if (r == g_keep.done) {
        return;
    }
    unsigned n = 0;
    uint64_t lv = 0;                                /* what they land with (the kick below sends it) */
    for (uint32_t q = g_keep.done; g_pd.on && g_pd.device && q != r; q++) {
        const uint32_t pa = g_keep.pa[q % KEEP_MAX], end = pa + g_keep.len[q % KEEP_MAX];
        n += writeback_range(pa, end, false, "kept memory", &lv);
    }
    if (n) {
        kick();
    }
    g_keep.value = lv;
    __atomic_store_n(&g_keep.done, r, __ATOMIC_RELEASE);
}

void hle_pbd_keep_stalled(void)
{
    keep_serve();
}

bool hle_pbd_keep_wait(uint64_t timeout_ns)
{
    const uint32_t r = __atomic_load_n(&g_keep.req, __ATOMIC_ACQUIRE);
    const int64_t t0 = hle_now_ns();
    while (__atomic_load_n(&g_keep.done, __ATOMIC_ACQUIRE) != r) {
        if ((uint64_t)(hle_now_ns() - t0) > timeout_ns) {
            hle_log("xbased-hle-pb", "kept memory: the decoder did not get to it in %llu ms",
                    (unsigned long long)(timeout_ns / 1000000));
            return false;
        }
        hle_pb_kick();                  /* the decoder serves it when it is idle */
        g_usleep(1000);
    }
    if (g_keep.value) {
        hle_tl_wait(g_keep.value);
    }
    return true;
}

/* front_stale's copy: the guest's thread asks at its first access, the
 * decode thread copies the images over the range into it at its next pass,
 * wherever it is in the push buffer (stalled on a flip, it waits for the
 * guest); the write waits for the copy (hle_mem_first_write) */
static struct {
    uint32_t pa, len;
    uint32_t req, done;                 /* requests made, served (atomics) */
} g_front;
static __thread bool t_decoder;         /* the decode thread (hle_pbd_front_serve) */

/* The guest's thread while the decoder does what it asked for at t0 (*word,
 * still seen, changes then): most often a few microseconds' work, so watched
 * for a while before it naps, a nap's shortest being half a millisecond on
 * Windows; kicked again at each nap, in case the decoder had gone to wait. */
#define DECODER_WATCH_NS 200000
static void decoder_wait(const uint32_t *word, uint32_t seen, int64_t t0)
{
    if (hle_now_ns() - t0 < DECODER_WATCH_NS) {
        hle_wait_line(word, seen);
    } else {
        hle_pb_kick();
        g_usleep(100);
    }
}

static void front_fill(uint32_t pa, uint32_t len)
{
    if (t_decoder) {
        return;                         /* it can't wait for itself */
    }
    g_front.pa = pa;
    g_front.len = len;
    const uint32_t r = __atomic_add_fetch(&g_front.req, 1, __ATOMIC_ACQ_REL);
    const int64_t t0 = hle_now_ns();
    hle_pb_kick();
    for (uint32_t d; (d = __atomic_load_n(&g_front.done, __ATOMIC_ACQUIRE)) != r;) {
        if (hle_now_ns() - t0 > 100000000) {
            hle_log("xbased-hle-pb", "front buffer %08x: the decoder did not copy the frame in 100 ms "
                    "(the CPU writes over older memory)", pa);
            return;
        }
        decoder_wait(&g_front.done, d, t0);
    }
}

/* Whether [pa, pa + len) has all the GPU made of the target written there
 * last (its image landed, or its pixels the CPU's: a movie's frames), so
 * that nothing is to be copied into it */
static bool front_whole(uint32_t pa, uint32_t len)
{
    const PbObj *last = NULL;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        const PbObj *o = &g_pd.objs[i];
        if (!o->owner && o->d.pa < pa + len && o->d.pa + obj_bytes(o) > pa && (!last || o->written > last->written)) {
            last = o;
        }
    }
    return last && last->mem_whole == last->written && last->d.pa <= pa && last->d.pa + obj_bytes(last) >= pa + len;
}

void hle_pbd_front_serve(void)
{
    t_decoder = true;
    coh_serve();
    const uint32_t r = __atomic_load_n(&g_front.req, __ATOMIC_ACQUIRE);
    if (r == g_front.done) {
        return;
    }
    if (rtlog_on()) {
        hle_log("xbased-hle-pb", "front buffer %08x+%u: the CPU's first write, shown %u", g_front.pa,
                g_front.len, g_pd.shown_id);
    }
    if (g_pd.on && g_pd.device) {
        /* not over memory the CPU wrote since (the range reused for data) */
        uint64_t lv = 0;                                /* (the guest's write waits for these) */
        if (!front_whole(g_front.pa, g_front.len) &&
            writeback_range(g_front.pa, g_front.pa + g_front.len, true, "front buffer", &lv)) {
            kick();
        }
    }
    __atomic_store_n(&g_front.done, r, __ATOMIC_RELEASE);
}

void hle_pbd_idle(void)
{
    hle_pbd_join_flush();                   /* a pass ended: nothing joined waits */
    /* reports ended with nothing after them would wait for the next frame's
     * submission: a title that waits on one (its fence passed) waits as long */
    if (g_pd.on && g_pd.vis_unsent) {
        g_pd.vis_kicks++;
        kick();
    }
    /* A target the CPU writes between the GPU's passes (cpu_between) gets
     * the passes' image in its memory before the CPU's next access, as the
     * NV2A draws in memory. Advent Rising's cutscene menu draws the movie,
     * its bar and each option's icon, and writes each option's name into the
     * back buffer with the CPU between those passes: written over memory the
     * GPU never drew, the names' rows went into the image over the bar and
     * the icons, and the menu showed the names over the movie alone (#536).
     * Only a linear target with its pages to itself (hle_pbd_fence_target). */
    PbObj *bo = g_pd.on ? g_pd.rt_obj : NULL;
    if (bo && bo->cpu_between && bo->cpu_used && bo->written > bo->wb_written && bo->d.pitch &&
        !(bo->d.pa & 4095u) && !(((uint64_t)bo->d.pitch * bo->d.h) & 4095u)) {
        writeback_reads(g_pd.rt, true);
    }
    g_pd.rt_fresh = true;                   /* the CPU may write the target now (rt_first_write) */
    hle_pbd_fence();                        /* the guest may read the targets now */
    keep_serve();
}

void hle_pbd_vis_counts(uint64_t *tests, uint64_t *kicks)
{
    *tests = g_pd.vis_tests;
    *kicks = g_pd.vis_kicks;
}

/* What a draw's last vertex left in the attributes it took from arrays: on
 * the NV2A that is each one's current value from then on (the registers the
 * vertex went through keep it), and an attribute without an array in a
 * later draw takes it. Jet Set Radio Future draws a panel of its map without
 * a colour array after a draw with one, and the panel has that draw's last
 * colour (xemu's pull request 623, from its tests on a console).
 *
 * Kept as the element's bytes and format, and made the current value only
 * when something reads it (a draw without that array, an immediate method,
 * a savestate): most draws follow one with the same arrays, and a current
 * value changed after every draw would give every draw a constants block of
 * its own (emit). */
static struct {
    uint32_t pending;                   /* attributes (bits) whose element waits */
    uint8_t fmt[ATTRS];
    uint8_t raw[ATTRS][16];
} g_carry;

static void carry_apply(uint32_t attrs)
{
    attrs &= g_carry.pending;
    if (!attrs) {
        return;
    }
    for (unsigned a = 0; a < ATTRS; a++) {
        if ((attrs >> a) & 1) {
            hle_vimm_element(g_carry.fmt[a], g_carry.raw[a], g_pd.cur[a]);
        }
    }
    g_carry.pending &= ~attrs;
    g_pd.curgen++;
}

/* The arrays' elements of vertex `last` (inl: of an inline draw's, the vertex at that word of
 * the inline data), kept */
static void carry_latch(uint32_t last, const uint32_t *inl)
{
    uint32_t off = 0;
    for (unsigned a = 0; a < ATTRS; a++) {
        const uint32_t fmt = R(NV097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * a);
        const uint32_t n = hle_vimm_element_bytes(fmt & 0xFF);
        if (!((fmt >> 4) & 0xF)) {
            continue;
        }
        const uint8_t *p;
        if (inl) {
            p = (const uint8_t *)inl + off;
            off += (attr_bytes(fmt) + 3) & ~3u;
        } else {
            const uint64_t pa = (uint64_t)(R(NV097_SET_VERTEX_DATA_ARRAY_OFFSET + 4 * a) & 0x7FFFFFFFu) +
                                (uint64_t)(fmt >> 8) * last;
            p = n && pa < hle_ram_size() ? hle_pa_ptr((uint32_t)pa, n) : NULL;
        }
        if (n && p) {
            memcpy(g_carry.raw[a], p, n);
            g_carry.fmt[a] = (uint8_t)fmt;
            g_carry.pending |= 1u << a;
        }
    }
}

/* The rest of a draw whose vertices and indices d holds: the stages'
 * textures, the constants (a program's, or the fixed-function stage's from
 * its methods) and the attributes' current values after them, the state
 * and the vertex shader; emitted. */
/*
 * The fog a program's vertices leave. The NV2A keeps the outputs of its last
 * 6 vertices, a place each in turn across draws, and a vertex of a program
 * that writes no oFog finds the fog the one 6 before it left
 * (nxdk_pgraph_tests' Fog_carryover, on the console: CarryoverVertexSlots'
 * 6th and 12th points fogged whatever came before them; the fixed-function
 * stage's vertices are not counted, and once the GPU has gone idle the next
 * vertex takes the first place: CarryoverNopDraw). Blade II draws its
 * characters' shadows through a program writing no oFog with fog on: given
 * the fog of no distance, its haze turned them its fog colour, pale pink
 * streaks over the street, where the console gives them the fog the
 * characters' own vertices left (xemu's issues name Hunter: The Reckoning
 * Redeemer's shadows and FIFA's menus too). Kept from the first draw that
 * needs it (a program writing no oFog, fog on). A place keeps its vertex, what
 * the steps the fog comes from read (fogc_slice), and those steps run on the
 * CPU once a draw needs the places: most vertices are gone by then, another
 * in their place. Every vertex of the draws of fewer than 6 run whole, as
 * it was at first, took the decoder half of a frame of 12000 draws: Dynasty
 * Warriors 3 went from 50 pictures a second to 25 once its demo for two had
 * shown, and Crimson Sea slowed down among many enemies (#384, #701).
 * Programs are parsed once, by their hash: parsed at each change, 007
 * Everything or Nothing's (hundreds a frame) cost it 3 % uncapped.
 */
#define FOGC_PROGS 256
static struct {
    bool on;
    struct {
        float fog;                      /* the place's oFog.x (NaN: nothing left yet) */
        int prog;                       /* its vertex still to run: its program (p); -1: fog holds it */
        unsigned snap;                  /* ... its constants (snap) */
        float in[ATTRS][4];             /* ... its inputs */
    } place[6];
    uint32_t next;                      /* the place the next program vertex takes */
    uint64_t cur;                       /* the program of the draw being decoded (emit) */
    struct {
        uint64_t h;                     /* its hash (program()), 0: none */
        bool ok, writes;                /* writes: it writes oFog */
        Nv2aVshProgram prog;
        Nv2aVshProgram fog;             /* the steps its fog comes from, alone (fogc_slice) */
        uint8_t comp;                   /* the component of oFog it is left in */
        bool plain;                     /* they read the constants in nc and c, by no A0, and write none */
        uint8_t nc, c[HLE_VSH_MAX_SLOTS];
        uint32_t in;                    /* the attributes they read */
    } p[FOGC_PROGS];
    uint32_t snap[7][HLE_VSH_CONSTANTS][4];     /* the constants of the places' draws, and the next one's */
} g_fogc;
static bool g_fogc_idle;                /* hle_pbd_idle_seen since the last program draw */

void hle_pbd_idle_seen(void)
{
    if (!__atomic_load_n(&g_fogc_idle, __ATOMIC_RELAXED)) {
        __atomic_store_n(&g_fogc_idle, true, __ATOMIC_RELEASE);
    }
}

/* A 2D draw: on the frame, its positions' w the same at every vertex (no
 * perspective: menus, HUDs, fonts, whatever matrix or program places them):
 * a constant's dot with the position whose x, y and z are 0, the constants
 * alone, or the vertices sharing it. The program's w through hle_vsh_uses
 * (wpos, wdep), the fixed function's through the composite matrix's last row
 * (shader/ffhw.c: w = its dot with the position, eye space when skinning).
 * 1: flat on the screen itself (flat_near: and in front of the scene); 2: at
 * a depth (text or a sprite facing the camera).
 * Decided here once a draw (with vk/draw.c two_d's depth test and texture):
 * only a 2D draw's pixel stage reads where the console reads at a resolution
 * scale (shader/ff.h), every other's has none of that code. */
#define FLAT2D_MAX 4096u        /* vertices a draw's w is compared over (a HUD's, a menu's) */

/* The draw's positions as the title wrote them (attribute 0) */
typedef struct {
    uint32_t n, fmt, nb;            /* vertices, the array's format, the bytes of one */
    uint32_t vsize;                 /* an inline array's vertex, the position first */
    uint64_t base;
} FlatPos;

static bool flat_pos(FlatPos *f)
{
    f->fmt = R(NV097_SET_VERTEX_DATA_ARRAY_FORMAT);
    f->nb = hle_vimm_element_bytes(f->fmt & 0xFF);
    f->base = (uint64_t)(R(NV097_SET_VERTEX_DATA_ARRAY_OFFSET) & 0x7FFFFFFFu);
    f->vsize = 0;                           /* (fogc_inputs) */
    for (unsigned a = 0; g_pd.ninl && a < ATTRS; a++) {
        const uint32_t b = R(NV097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * a);
        f->vsize += (b >> 4) & 0xF ? (attr_bytes(b) + 3) & ~3u : 0;
    }
    f->n = g_pd.nimm ? g_pd.nimm : g_pd.ninl ? (f->vsize ? g_pd.ninl * 4 / f->vsize : 0) : g_pd.nidx;
    return f->n && f->n <= FLAT2D_MAX && (g_pd.nimm || (((f->fmt >> 4) & 0xF) && f->nb));
}

/* Vertex p's; false: outside the memory */
static bool flat_at(const FlatPos *f, uint32_t p, float v[4])
{
    v[0] = v[1] = v[2] = 0.0f;
    v[3] = 1.0f;
    if (g_pd.nimm) {
        memcpy(v, g_pd.imm + (size_t)p * ATTRS * 4, 4 * sizeof(float));
        return true;
    }
    if (g_pd.ninl) {
        hle_vimm_element(f->fmt & 0xFF, (const uint8_t *)g_pd.inl + (size_t)p * f->vsize, v);
        return true;
    }
    const uint64_t pa = f->base + (uint64_t)(f->fmt >> 8) * g_pd.idx[p];
    const uint8_t *src = pa < hle_ram_size() ? hle_pa_ptr((uint32_t)pa, f->nb) : NULL;
    if (src) {
        hle_vimm_element(f->fmt & 0xFF, src, v);
    }
    return src != NULL;
}

static bool flat_sep(uint32_t p)            /* between joined strips */
{
    return !g_pd.nimm && !g_pd.ninl && g_pd.idx[p] == JOIN_SEP;
}

/* Where a vertex's w comes from (the fixed function's composite matrix, or
 * the program: hle_vsh_uses) */
enum {
    W_OWN,                                      /* not known: each vertex's own */
    W_CONST,                                    /* the constants alone */
    W_ROW,                                      /* row . the position (v0w: the position's own w) */
};

/* dph: the position's w taken as 1 (a DPH) */
static int w_from(bool ff, float row[4], bool *v0w, bool *dph)
{
    row[0] = row[1] = row[2] = 0.0f;
    row[3] = 1.0f;
    *v0w = *dph = false;
    if (ff) {
        memcpy(row, &g_pd.r[0x06B0 >> 2], 4 * sizeof(float));     /* SET_COMPOSITE_MATRIX row 3 */
        return W_ROW;
    }
    if (!g_pd.vuse_ok) {
        return W_OWN;
    }
    if (g_pd.vuse.wpos >= 0 && g_pd.vuse.wpos < HLE_VSH_CONSTANTS) {
        memcpy(row, g_pd.consts[g_pd.vuse.wpos], 4 * sizeof(float));
        *dph = g_pd.vuse.wdph;
        return W_ROW;
    }
    if (g_pd.vuse.wdep == 0) {
        return W_CONST;
    }
    *v0w = g_pd.vuse.wdep == HLE_VSH_WDEP_V0W;  /* the position's w's (D3D's pre-transformed: 1 / rhw) */
    return *v0w ? W_ROW : W_OWN;
}

static float w_at(const float row[4], bool dph, const float v[4])
{
    return v[0] * row[0] + v[1] * row[1] + v[2] * row[2] + (dph ? 1.0f : v[3]) * row[3];
}

static bool w_apart(float a, float b)
{
    return fabsf(a - b) > fabsf(b) * 1e-5f;
}

/* one_w: no vertex has a w of its own, whatever the target (HleCmdDraw) */
static uint32_t flat2d(bool ff, uint32_t *one_w)
{
    /* drawn on the frame (a target the display's size): menus, HUDs and
     * fonts are; a small target's 2D draws are effects (Midnight Club 3's
     * 256 x 256 passes: at 8x their reading at the console's pixels was the
     * whole of the 2D work's cost, 13% of the GPU's time a frame) */
    const PbObj *t = g_pd.rt_obj;
    const bool small = g_pd.disp_w && g_pd.disp_h &&
                       (!t || t->d.w < g_pd.disp_w || t->d.h < g_pd.disp_h);
    float row[4];
    bool v0w, dph;
    *one_w = 0;
    const int from = w_from(ff, row, &v0w, &dph);
    if (from == W_CONST) {
        *one_w = 1;
        return small ? 0 : 1;
    }
    if (from == W_OWN) {
        return 0;
    }
    if (!v0w && row[0] == 0.0f && row[1] == 0.0f && row[2] == 0.0f) {
        *one_w = 1;
        return row[3] != 0.0f && !small;    /* no perspective in the matrix */
    }
    if (small) {
        return 0;
    }
    /* A perspective matrix (or pre-transformed vertices) over vertices that
     * share their w (text and panels on a plane facing the camera: Prince of
     * Persia: The Sands of Time's menus, at the depth they stand in; Area
     * 51's, its rhw 1): each vertex's w, the first two apart ending it (a 3D
     * mesh's, at once). The fixed function's when it doesn't skin (skinned,
     * its w is the blended position's). */
    if (ff && (R(0x0328) & 7)) {
        return 0;
    }
    FlatPos f;
    if (!flat_pos(&f)) {
        return 0;
    }
    float w0 = 0.0f, v[4];
    bool have = false;
    for (uint32_t p = 0; p < f.n; p++) {
        if (flat_sep(p)) {
            continue;
        }
        if (!flat_at(&f, p, v)) {
            return 0;
        }
        const float wv = w_at(row, dph, v);
        if (!have) {
            w0 = wv;
            have = true;
        } else if (w_apart(wv, w0)) {
            return 0;
        }
    }
    if (!have || (!v0w && w0 == 0.0f)) {
        return 0;
    }
    if (v0w && w0 == 1.0f) {
        *one_w = 1;
        return 1;                           /* on the screen itself */
    }
    return 2;                               /* at a depth */
}

/* vertex p's inputs, those in mask: the arrays' (the inline array's, vsize
 * bytes a vertex, or the immediate vertices'), the rest the current values */
static void fogc_inputs(uint32_t p, uint32_t vsize, uint32_t mask, float in[ATTRS][4])
{
    if (g_pd.nimm) {
        memcpy(in, g_pd.imm + (size_t)p * ATTRS * 4, sizeof(g_pd.cur));
        return;
    }
    uint32_t off = 0;
    for (uint32_t m = g_pd.ninl ? (1u << ATTRS) - 1 : mask; m; m &= m - 1) {
        const unsigned a = (unsigned)__builtin_ctz(m);
        const uint32_t fmt = R(NV097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * a);
        if (mask >> a & 1) {
            memcpy(in[a], g_pd.cur[a], sizeof(in[a]));
        }
        if (!((fmt >> 4) & 0xF)) {
            continue;
        }
        const uint32_t nb = mask >> a & 1 ? hle_vimm_element_bytes(fmt & 0xFF) : 0;
        const uint8_t *src = NULL;
        if (g_pd.ninl) {
            src = (const uint8_t *)g_pd.inl + (size_t)p * vsize + off;
            off += (attr_bytes(fmt) + 3) & ~3u;
        } else {
            const uint64_t pa = (uint64_t)(R(NV097_SET_VERTEX_DATA_ARRAY_OFFSET + 4 * a) & 0x7FFFFFFFu) +
                                (uint64_t)(fmt >> 8) * g_pd.idx[p];
            src = nb && pa < hle_ram_size() ? hle_pa_ptr((uint32_t)pa, nb) : NULL;
        }
        if (nb && src) {
            hle_vimm_element(fmt & 0xFF, src, in[a]);
        }
    }
}

/* Programs run on the CPU (nv2a_vsh_cpu): state programs, and a vertex's
 * outputs for the fog carry-over. Its parser leaves ARL's output, A0, with
 * an empty write mask, so A0 stayed 0 and every c[A0 + n] read c[n]: NBA
 * Jam's shadow program picks its light's projection by A0 (c[A0 + 96..99],
 * c30..c33 for the first light) and took a bone's rows instead, each
 * player's shadow a long wedge across the court (#292, #753). Parsed here,
 * ARL writes A0, and a relative read is held to the constants as the GPU's
 * programs are (vsh.c): the constants run with VSH_PAD rows of room before
 * and after them, copies of c0 and c191 once an ARL runs, and A0 kept
 * within them. */
#define VSH_PAD HLE_VSH_CONSTANTS

static bool vsh_cpu_parse(Nv2aVshProgram *prog, const uint32_t *tokens, uint32_t n)
{
    if (nv2a_vsh_parse_program(prog, tokens, n) != NV2AVPR_SUCCESS) {
        return false;
    }
    for (uint32_t s = 0; s < n; s++) {
        if (prog->steps[s].mac.opcode == NV2AOP_ARL) {
            prog->steps[s].mac.outputs[0].writemask = NV2AWM_X;
        }
    }
    prog->steps[n - 1].is_final = true;     /* (a run never goes past the slots it was given) */
    return true;
}

/* one run of prog, st's constants with VSH_PAD rows of room on each side;
 * the constants it writes marked in wrote, when given */
static void vsh_cpu_run(Nv2aVshExecutionState *st, const Nv2aVshProgram *prog, bool *wrote)
{
    float *const c = st->context_regs;
    bool padded = false;
    for (const Nv2aVshStep *s = prog->steps;; s++) {
        nv2a_vsh_emu_apply(st, s);
        bool edge = false;
        const Nv2aVshOutput *outs[4] = { &s->mac.outputs[0], &s->mac.outputs[1], &s->ilu.outputs[0],
                                         &s->ilu.outputs[1] };
        for (unsigned o = 0; o < 4; o++) {
            if (outs[o]->type == NV2ART_CONTEXT && outs[o]->index < HLE_VSH_CONSTANTS) {
                if (wrote) {
                    wrote[outs[o]->index] = true;
                }
                edge |= outs[o]->index == 0 || outs[o]->index == HLE_VSH_CONSTANTS - 1;
            }
        }
        if (s->mac.opcode == NV2AOP_ARL) {
            st->address_reg[0] = fminf(fmaxf(st->address_reg[0], -(float)VSH_PAD), (float)VSH_PAD);
            edge |= !padded;
            padded = true;
        }
        if (padded && edge) {
            for (unsigned r = 1; r <= VSH_PAD; r++) {
                memcpy(c - 4 * r, c, 16);
                memcpy(c + 4 * (HLE_VSH_CONSTANTS - 1 + r), c + 4 * (HLE_VSH_CONSTANTS - 1), 16);
            }
        }
        if (s->is_final) {
            break;
        }
    }
}

/* The steps the fog of program i (p, n slots) comes from, alone in its fog:
 * from the last one back, a step's half (MAC, ILU) stays when what it writes
 * is read later on, component by component, and is emptied otherwise. The fog
 * is the last component of oFog's mask (shader/vsh.c). False: it writes none. */
static bool fogc_slice(unsigned i, uint32_t n)
{
    const Nv2aVshStep *all = g_fogc.p[i].prog.steps;
    Nv2aVshStep kept[HLE_VSH_MAX_SLOTS];
    uint32_t k = HLE_VSH_MAX_SLOTS, in = 0;
    unsigned live[13] = { 0 };                  /* R0-R11, oPos as R12: a writemask's bits (x 8, w 1) */
    bool fog = true, a0 = false, consts = false, plain = true, wrote = false;
    bool row[HLE_VSH_CONSTANTS] = { false };
    for (uint32_t s = n; s-- > 0;) {
        Nv2aVshStep st = all[s];
        Nv2aVshOperation *const op[2] = { &st.ilu, &st.mac };  /* (the ILU's half lands last) */
        bool need[2] = { false, false };
        for (unsigned h = 0; h < 2; h++) {
            for (unsigned w = 0; w < 2 && op[h]->opcode != NV2AOP_NOP; w++) {
                const Nv2aVshOutput *o = &op[h]->outputs[w];
                const unsigned m = o->writemask;
                if (o->type == NV2ART_OUTPUT && o->index == NV2AOR_FOG_COORD && m && fog) {
                    g_fogc.p[i].comp = m & NV2AWM_W ? 3 : m & NV2AWM_Z ? 2 : m & NV2AWM_Y ? 1 : 0;
                    fog = false;
                    need[h] = true;
                } else if ((o->type == NV2ART_TEMPORARY && o->index < 12) ||
                           (o->type == NV2ART_OUTPUT && o->index == NV2AOR_POS)) {
                    unsigned *l = &live[o->type == NV2ART_OUTPUT ? 12 : o->index];
                    need[h] |= (*l & m) != 0;
                    *l &= ~m;
                } else if (o->type == NV2ART_ADDRESS && m) {
                    need[h] |= a0;
                    a0 = false;
                } else if (o->type == NV2ART_CONTEXT && m && consts) {
                    need[h] = true;             /* (whichever it is) */
                    wrote = true;
                }
            }
        }
        for (unsigned h = 0; h < 2; h++) {
            if (!need[h]) {
                op[h]->opcode = NV2AOP_NOP;
                continue;
            }
            for (unsigned r = 0; r < (h ? 3u : 1u) && op[h]->inputs[r].type != NV2ART_NONE; r++) {
                const Nv2aVshInput *v = &op[h]->inputs[r];
                if (v->type == NV2ART_TEMPORARY && v->index < 13) {
                    for (unsigned c = 0; c < 4; c++) {
                        live[v->index] |= 8u >> (v->swizzle[c] & 3);
                    }
                } else if (v->type == NV2ART_INPUT) {
                    in |= 1u << (v->index & 15);
                } else if (v->type == NV2ART_CONTEXT) {
                    consts = true;
                    a0 |= v->is_relative;
                    plain &= !v->is_relative && v->index < HLE_VSH_CONSTANTS;
                    row[v->index % HLE_VSH_CONSTANTS] = true;
                }
            }
        }
        if (need[0] || need[1]) {
            st.is_final = false;
            kept[--k] = st;
        }
    }
    if (fog) {
        return false;
    }
    kept[HLE_VSH_MAX_SLOTS - 1].is_final = true;
    const size_t len = (HLE_VSH_MAX_SLOTS - k) * sizeof(kept[0]);
    g_fogc.p[i].fog.steps = malloc(len);
    memcpy(g_fogc.p[i].fog.steps, &kept[k], len);
    g_fogc.p[i].plain = plain && !wrote;
    g_fogc.p[i].in = in;
    g_fogc.p[i].nc = 0;
    for (unsigned c = 0; c < HLE_VSH_CONSTANTS && g_fogc.p[i].plain; c++) {
        if (row[c]) {                           /* (a slot reads one constant at most) */
            g_fogc.p[i].c[g_fogc.p[i].nc++] = (uint8_t)c;
        }
    }
    return true;
}

/* place l's vertex run, if it still has to: the fog it leaves */
static void fogc_run(unsigned l)
{
    HLE_RUN_STATIC(Nv2aVshCPUFullExecutionState, es, {0})
    HLE_RUN_ARRAY(float, k, [(HLE_VSH_CONSTANTS + 2 * VSH_PAD) * 4])
    if (g_fogc.place[l].prog < 0) {
        return;
    }
    const unsigned i = (unsigned)g_fogc.place[l].prog;
    float *const c = (float *)g_fogc.snap[g_fogc.place[l].snap];
    Nv2aVshExecutionState st = { g_fogc.place[l].in[0], es.output_regs, es.temp_regs, c, es.address_reg, NULL };
    memset(es.temp_regs, 0, sizeof(es.temp_regs));
    es.address_reg[0] = 0.0f;
    es.output_regs[0] = es.output_regs[1] = es.output_regs[2] = 0.0f;   /* oPos, read as R12 */
    es.output_regs[3] = 1.0f;
    if (g_fogc.p[i].plain) {
        for (const Nv2aVshStep *s = g_fogc.p[i].fog.steps;; s++) {
            nv2a_vsh_emu_apply(&st, s);
            if (s->is_final) {
                break;
            }
        }
    } else {
        st.context_regs = k + 4 * VSH_PAD;
        memcpy(st.context_regs, c, sizeof(g_fogc.snap[0]));
        vsh_cpu_run(&st, &g_fogc.p[i].fog, NULL);
    }
    g_fogc.place[l].fog = es.output_regs[4 * NV2AOR_FOG_COORD + g_fogc.p[i].comp];
    g_fogc.place[l].prog = -1;
}

/* program h (the one at SET_TRANSFORM_PROGRAM_START) parsed, once: its slot */
static unsigned fogc_prog(uint64_t h)
{
    const unsigned i = (unsigned)((h ^ (h >> 29)) % FOGC_PROGS);
    if (h && g_fogc.p[i].h == h) {
        return i;
    }
    for (unsigned l = 0; g_fogc.on && l < 6; l++) {
        if (g_fogc.place[l].prog == (int)i) {
            fogc_run(l);                        /* (its steps go) */
        }
    }
    if (g_fogc.p[i].ok) {
        nv2a_vsh_program_destroy(&g_fogc.p[i].prog);
        nv2a_vsh_program_destroy(&g_fogc.p[i].fog);
    }
    const uint32_t start = R(NV097_SET_TRANSFORM_PROGRAM_START);
    uint32_t ns = 0;
    while (start + ns < HLE_VSH_MAX_SLOTS && !(g_pd.pmem[start + ns++][3] & 1)) {
    }
    bool ok = start < HLE_VSH_MAX_SLOTS &&
              vsh_cpu_parse(&g_fogc.p[i].prog, g_pd.pmem[start], ns);
    g_fogc.p[i].ok = ok;
    g_fogc.p[i].writes = ok && fogc_slice(i, ns);
    g_fogc.p[i].h = h;
    return i;
}

/* prog (the one at SET_TRANSFORM_PROGRAM_START) writes no oFog. */
static bool fogc_left(uint64_t prog)
{
    const unsigned i = fogc_prog(prog);
    return g_fogc.p[i].ok && !g_fogc.p[i].writes;
}

/* The draw being decoded is of a program that takes the fog left (fogc_emit) */
static bool fogc_takes(void)
{
    return g_fogc.on && R(0x02A4) && (R(NV097_SET_TRANSFORM_EXECUTION_MODE) & 3) == 2 && fogc_left(program());
}

/* A program draw's (emit, d->vsh its program): what its vertices find left,
 * once a draw needs it (a program writing no oFog, fog on), the places from
 * the vertex it starts at */
static void fogc_emit(HleCmdDraw *d)
{
    g_fogc.cur = d->vsh;
    if (__atomic_exchange_n(&g_fogc_idle, false, __ATOMIC_ACQ_REL)) {
        g_fogc.next = 0;
    }
    if (!g_fogc.on) {
        if (!R(0x02A4)) {                       /* SET_FOG_ENABLE */
            return;
        }
        const unsigned i = fogc_prog(d->vsh);
        if (!g_fogc.p[i].ok || g_fogc.p[i].writes) {
            return;
        }
        g_fogc.on = true;
        for (unsigned l = 0; l < 6; l++) {
            g_fogc.place[l].fog = __builtin_nanf("");
            g_fogc.place[l].prog = -1;
        }
        hle_log("xbased-hle-pb", "fog carry-over kept from now on: a program writing no oFog draws with fog on");
    }
    if (!R(0x02A4)) {
        return;                                 /* fog off: nothing it finds is read */
    }
    const unsigned i = fogc_prog(d->vsh);
    if (g_fogc.p[i].ok && !g_fogc.p[i].writes) {
        d->fog_carry_on = 1;
        for (unsigned j = 0; j < 6; j++) {
            const unsigned l = (g_fogc.next + j) % 6;
            fogc_run(l);
            d->fog_carry[j] = g_fogc.place[l].fog;
        }
    }
}

/* The vertices of the inline draw being emitted: their copy in the arena,
 * what the draw reads (draw_inline) */
static struct {
    uint8_t *dst;
    uint32_t n, vsize;
} g_inl;

/* The vertices of the array draw being emitted: each binding's copy in the
 * arena, from the vertex at index lo on (draw_arrays; NULL: not copied
 * whole) */
static struct {
    bool on;
    uint8_t *dst[HLE_DRAW_MAX_BIND];
    uint32_t lo;
} g_arr;

/* The draw being emitted: its vertex count where its vertices were copied to
 * the arena (inline or arrays, 0: neither), and vertex v's attribute a there
 * (NULL: not there) */
static uint32_t copy_nv(void)
{
    return g_inl.dst ? g_inl.n : g_arr.on ? g_pd.nidx : 0;
}

static uint8_t *copy_attr(const HleCmdDraw *d, uint32_t v, unsigned a)
{
    if (g_inl.dst) {
        return g_inl.dst + (size_t)v * g_inl.vsize + (d->attr[a] >> 16);
    }
    const unsigned b = (d->attr[a] >> 8) & 0xFF;
    if (!g_arr.on || !(d->attr[a] & 0xFF) || b >= d->nbind || !g_arr.dst[b] || g_pd.idx[v] == JOIN_SEP ||
        g_pd.idx[v] < g_arr.lo) {
        return NULL;
    }
    return g_arr.dst[b] + (size_t)(g_pd.idx[v] - g_arr.lo) * d->bind_stride[b] + (d->attr[a] >> 16);
}

/* program pr run for one vertex's inputs: its outputs (NV2AOR_*) */
static void vtx_run(const Nv2aVshProgram *pr, float in[ATTRS][4], float out[13][4])
{
    HLE_RUN_STATIC(Nv2aVshCPUFullExecutionState, es, {0})
    HLE_RUN_ARRAY(float, k, [(HLE_VSH_CONSTANTS + 2 * VSH_PAD) * 4])
    Nv2aVshExecutionState st = nv2a_vsh_emu_initialize_full_execution_state(&es);
    st.context_regs = k + 4 * VSH_PAD;
    memcpy(es.input_regs, in, sizeof(es.input_regs));
    memcpy(st.context_regs, g_pd.consts, sizeof(g_pd.consts));
    for (unsigned o = 0; o < 13; o++) {
        es.output_regs[4 * o + 0] = es.output_regs[4 * o + 1] = es.output_regs[4 * o + 2] = 0.0f;
        es.output_regs[4 * o + 3] = 1.0f;
    }
    vsh_cpu_run(&st, pr, NULL);
    memcpy(out, es.output_regs, 13 * 4 * sizeof(float));
}

/* A draw flat on the screen (flat2d 1) that tests its depth: in front of the
 * scene, as one that doesn't test it is? A HUD's and a menu's vertices share
 * one z, nearer the eye than anything of a world: 0 in most titles, the
 * middle of the range in others (a perspective's depths are past the middle
 * from twice the near plane's distance on). Deeper is a thing of the scene
 * drawn as a flat picture, 2 to flat2d: the haze down Black's streets, the
 * halos of From Russia with Love's lamps, Fable's far trees move by fractions
 * of a console pixel, and held to those pixels they would jump along. zs:
 * the depths' scale (HleCmdDraw zscale). */
static bool flat_near(bool ff, uint64_t prog, float zs)
{
    const uint32_t fn = R(0x0354);              /* SET_DEPTH_FUNC */
    if (!R(0x030C) || fn == 0x207 || hle_host_render_scale() <= 1) {    /* SET_DEPTH_TEST_ENABLE */
        return true;
    }
    FlatPos f;
    if ((R(NV097_SET_CONTROL0) & 0x10000u) || !flat_pos(&f) || (ff && (R(0x0328) & 7))) {
        return false;                           /* a w-buffer's test; skinned (flat2d) */
    }
    float v[4] = { 0 }, q[4];
    uint32_t at = UINT32_MAX;                   /* its first vertex, v */
    for (uint32_t i = 0; i < f.n; i++) {
        if (flat_sep(i)) {
            continue;
        }
        if (!flat_at(&f, i, q) || (at != UINT32_MAX && q[2] != v[2])) {
            return false;
        }
        if (at == UINT32_MAX) {
            memcpy(v, q, sizeof(v));
            at = i;
        }
    }
    if (at == UINT32_MAX) {
        return false;
    }
    float z;
    if (ff) {
        float m[2][4], off[4];                  /* SET_COMPOSITE_MATRIX rows 2 and 3 */
        regs_f(m[0], 0x06A0, 8);
        regs_f(off, NV097_SET_VIEWPORT_OFFSET, 4);
        const float w = m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2] + m[1][3] * v[3];
        z = (m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2] + m[0][3] * v[3]) / (w != 0.0f ? w : 1.0f) + off[2];
    } else {
        const unsigned pi = fogc_prog(prog);
        float in[ATTRS][4], out[13][4];
        if (!g_fogc.p[pi].ok) {
            return false;
        }
        fogc_inputs(at, f.vsize, (1u << ATTRS) - 1, in);
        vtx_run(&g_fogc.p[pi].prog, in, out);
        z = out[NV2AOR_POS][2];
    }
    z = znorm(z, zs);
    return fn == 0x204 || fn == 0x206 ? z >= 0.4999f : z <= 0.5001f;    /* GREATER, GEQUAL: near is 1 */
}

/* where the vertex shaders draw a vertex along an axis (its outputs) */
static float pos_at(const float out[13][4], unsigned a)
{
    return hle_scr_place(out[NV2AOR_POS][a], out[NV2AOR_POS][3]);
}

/* A filter's pass of one quad over the whole target (size; NULL: a quad
 * anywhere), its taps (the stages in taps) each moving a texel (unit, in its
 * coordinates) a pixel: at[s], where the target's first pixel reads along x
 * and y (in texels, from the first texel's centre); in and out the corners'
 * inputs and outputs, the program run on the CPU. False when the draw isn't
 * such a pass. */
static bool taps_quad(uint64_t prog, unsigned taps, const float *size, const float unit[2], float at[4][2],
                      float in[4][ATTRS][4], float out[4][13][4])
{
    const bool strip = g_pd.prim == NV2A_PRIM_TRIANGLE_STRIP || g_pd.prim == 9u;    /* or a quad, a fan (7) */
    if (copy_nv() != 4 || (g_pd.prim != NV2A_PRIM_QUADS && g_pd.prim != 7u && !strip)) {
        return false;
    }
    const unsigned pi = fogc_prog(prog);
    if (!g_fogc.p[pi].ok) {
        return false;
    }
    for (unsigned v = 0; v < 4; v++) {
        fogc_inputs(v, g_inl.vsize, (1u << ATTRS) - 1, in[v]);
        vtx_run(&g_fogc.p[pi].prog, in[v], out[v]);
    }
    /* the corners where they are drawn, one w, a rectangle over the whole
     * target */
    float lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f };
    for (unsigned v = 0; v < 4; v++) {
        if (out[v][NV2AOR_POS][3] != out[0][NV2AOR_POS][3]) {
            return false;
        }
        for (unsigned a = 0; a < 2; a++) {
            lo[a] = MIN(lo[a], pos_at(out[v], a));
            hi[a] = MAX(hi[a], pos_at(out[v], a));
        }
    }
    for (unsigned a = 0; a < 2; a++) {
        if (size && (fabsf(lo[a]) > 0.0625f || fabsf(hi[a] - size[a]) > 0.0625f)) {
            return false;
        }
        for (unsigned v = 0; v < 4; v++) {
            const float p = pos_at(out[v], a);
            if (p != lo[a] && p != hi[a]) {
                return false;
            }
        }
    }
    unsigned corners = 0;
    for (unsigned v = 0; v < 4; v++) {
        const unsigned cx = pos_at(out[v], 0) == hi[0];
        const unsigned cy = pos_at(out[v], 1) == hi[1];
        corners |= 1u << (cx | cy << 1);
    }
    const unsigned far = strip ? 3u : 2u;   /* the corner across from the first: the quad covered */
    if (corners != 0xFu || out[0][NV2AOR_POS][0] == out[far][NV2AOR_POS][0] ||
        out[0][NV2AOR_POS][1] == out[far][NV2AOR_POS][1]) {
        return false;
    }
    /* each tap along each axis: a texel a pixel, the same along the other
     * axis, and where the first pixel's centre reads (from the first
     * texel's centre, in texels) */
    for (unsigned s = 0; s < 4; s++) {
        for (unsigned a = 0; a < 2 && (taps >> s & 1); a++) {
            float c_lo = NAN, c_hi = NAN;
            for (unsigned v = 0; v < 4; v++) {
                const float c = out[v][NV2AOR_TEX0 + s][a] * unit[a];
                float *side = pos_at(out[v], a) == lo[a] ? &c_lo : &c_hi;
                if (!isnan(*side) && *side != c) {
                    return false;
                }
                *side = c;
            }
            const float rate = (c_hi - c_lo) / (hi[a] - lo[a]);
            if (fabsf(rate - 1.0f) > 1e-4f) {
                return false;
            }
            at[s][a] = c_lo + (0.5f - lo[a]) * rate - 0.5f;
        }
    }
    return true;
}

/* A blur's pass over a target of its source's size whose taps (the stages
 * reading the one texture, d->taps) meet the pixels' centres at texel
 * centres two texels apart along one axis: each tap reads one texel and
 * every other one is left out, a comb. Its taps are read with the NV2A's own
 * Gaussian filter (HLE_DRAW_SOFT), each texel with the ones about it, and
 * leave none out. Splinter Cell Pandora Tomorrow blurs its bloom down to
 * 32x32, each level first from the one twice its size, taps at half texels (a
 * box), then across itself at 1 and 3 texels, which the pixel centres D3D's
 * 0.53125 offset gives put on texel centres: the glow round Sam's goggles
 * came out in stripes a texel apart, where the console and the Series X show
 * one soft glow. Up to 1.4.8 the taps moved half a texel to the right, each
 * then blending two: as smooth, but every level moved its glow to the left of
 * the lamps, on top of the level before it: 1.25 of the frame's pixels the
 * first, 19 the last. Against a capture of the console (four stretches of it,
 * the frames averaged) that was the farthest from its picture of all the ways
 * tried, and this one as near as the title's own taps. */
static void comb_taps(HleCmdDraw *d, uint64_t prog)
{
    const PbObj *rt = g_pd.rt_obj;
    const unsigned taps = d->taps & 0xFu;
    const bool strip = g_pd.prim == NV2A_PRIM_TRIANGLE_STRIP;   /* or a quad, a fan (7) */
    if (!g_inl.dst || g_inl.n != 4 || (g_pd.prim != NV2A_PRIM_QUADS && g_pd.prim != 7u && !strip) || !rt ||
        __builtin_popcount(taps) < 2) {
        return;
    }
    const unsigned s0 = (unsigned)__builtin_ctz(taps);
    const PbObj *src = obj_of(d->tex[s0]);
    if (!src || !src->d.w || !src->d.h || src->d.w != rt->d.w || src->d.h != rt->d.h) {
        return;
    }
    for (unsigned s = 0; s < 4; s++) {
        if ((taps >> s & 1) && (d->tex[s] != d->tex[s0] || ((R(0x1B14 + 64 * s) >> 24) & 0xF) != 2)) {
            return;                         /* one texture, bilinear (SET_TEXTURE_FILTER's MAG) */
        }
    }
    const float size[2] = { (float)rt->d.w, (float)rt->d.h };
    const float unit[2] = { d->tex_lin >> s0 & 1 ? 1.0f : size[0], d->tex_lin >> s0 & 1 ? 1.0f : size[1] };
    float in[4][ATTRS][4], out[4][13][4], at[4][2] = { { 0 } };
    if (!taps_quad(prog, taps, size, unit, at, in, out)) {
        return;
    }
    /* the axis whose taps are at texel centres two texels apart, the other
     * axis the same for all of them */
    int axis = -1;
    for (unsigned a = 0; a < 2 && axis < 0; a++) {
        int k[4], nk = 0;
        bool comb = true;
        for (unsigned s = 0; s < 4 && comb; s++) {
            if (!(taps >> s & 1)) {
                continue;
            }
            const float r = roundf(at[s][a]);
            comb = fabsf(at[s][a] - r) < 1e-3f && fabsf(at[s][a ^ 1] - at[s0][a ^ 1]) < 1e-3f;
            k[nk++] = (int)r;
        }
        for (int i = 1; i < nk && comb; i++) {          /* in order, 2 apart */
            for (int j = i; j > 0 && k[j] < k[j - 1]; j--) {
                const int t = k[j];
                k[j] = k[j - 1];
                k[j - 1] = t;
            }
        }
        for (int i = 1; i < nk && comb; i++) {
            comb = k[i] - k[i - 1] == 2;
        }
        axis = comb ? (int)a : -1;
    }
    if (axis < 0) {
        return;
    }
    for (unsigned s = 0; s < 4; s++) {
        d->taps |= taps >> s & 1 ? HLE_DRAW_SOFT(s) : 0;
    }
    HLE_RUN_STATIC(unsigned, s_told, 0)
    if (s_told++ < 4) {
        hle_log("xbased-hle-pb", "blur pass into surface %u (%ux%u): its taps of surface %u two texels apart %s "
                "at texel centres, read with the Gaussian filter (first 4 logged)", rt->id, rt->d.w, rt->d.h,
                src->id, axis ? "down" : "across");
    }
}

/* The stages whose texture wraps under a picture drawn pixel by pixel
 * (HleCmdDraw tex_edge): one quad on the screen under a program, each of the
 * console's pixels on the centre of a texel, none past the texture's edges.
 * At a resolution scale the image's pixels lie between those centres, and
 * the ones along the quad's sides took part of the texture's other side:
 * Dynasty Warriors 3's title is 20 strips of 32 x 448, a texture each, a
 * dark line down the picture between one and the next (#384), and Rainbow
 * Six: Lockdown's visor has thin ones between its pieces. Only the draws
 * at a depth that test it (flat2d 2): the others are read at the console's
 * pixels (vk/draw.c two_d). */
static uint32_t edge_stages(const HleCmdDraw *d, uint64_t prog)
{
    if (d->flat2d != 2 || !R(0x030C) || R(0x0354) == 0x207 || copy_nv() != 4 || /* SET_DEPTH_TEST_ENABLE, _FUNC */
        hle_host_render_scale() <= 1) {
        return 0;
    }
    uint32_t edge = 0;
    for (unsigned s = 0; s < 4; s++) {
        const uint32_t f = R(NV097_SET_TEXTURE_FORMAT + 64 * s), ad = R(0x1B08 + 64 * s);   /* SET_TEXTURE_ADDRESS */
        const uint32_t wrap = ((ad & 7) == 1 ? 1u : 0u) | ((ad >> 8 & 7) == 1 ? 2u : 0u);
        if (!wrap || !d->tex[s] || ((d->tex_unset | d->tex_lin) >> s & 1) || (R(0x1E70) >> (5 * s) & 0x1F) != 1 ||
            (f & 0xF4) != 0x20 || obj_of(d->tex[s])) {
            continue;                       /* a 2D texture of the title's own, under PROJECT2D */
        }
        const float unit[2] = { (float)(1u << (f >> 20 & 0xF)), (float)(1u << (f >> 24 & 0xF)) };
        float in[4][ATTRS][4], out[4][13][4], at[4][2];
        if (!taps_quad(prog, 1u << s, NULL, unit, at, in, out)) {
            continue;
        }
        for (unsigned a = 0; a < 2; a++) {
            float lo = 1e30f, hi = -1e30f;
            bool q1 = true;
            for (unsigned v = 0; v < 4; v++) {
                lo = MIN(lo, pos_at(out[v], a));
                hi = MAX(hi, pos_at(out[v], a));
                q1 &= out[v][NV2AOR_TEX0 + s][3] == 1.0f;
            }
            /* the texels under the quad's first and last pixels */
            const float first = at[s][a] + ceilf(lo - 0.5f), last = at[s][a] + ceilf(hi - 0.5f) - 1.0f;
            if ((wrap >> a & 1) && q1 && fabsf(first - roundf(first)) <= 0.0625f && first > -0.5f &&
                last < unit[a] - 0.5f) {
                edge |= 1u << (s + 4 * a);
            }
        }
    }
    return edge;
}

/* d's image at the resolution scale (vk/surf.c surf_scale): not a small
 * swizzled one, a linear one of half a frame or less, nor one at guest
 * resolution (obj_native) */
static bool at_scale(const HleSurfDesc *d)
{
    const bool small = !d->pitch && !d->parent && d->faces <= 1 && MAX(d->w, d->h) <= 128;
    const bool half = d->pitch && !d->parent && d->w <= 360 && d->h <= 288;
    return !d->native && !small && !half && MAX(d->w, d->h) <= 2048;
}

/* A pass copying a target into another of its size, both at the resolution
 * scale, whose taps (the stages reading the one texture, d->taps) read it
 * point sampled a whole number of texels apart: each pixel a blend of guest
 * pixels side by side. Blinx: The Time Sweeper softens its frame as it copies
 * it to the frame buffer, each pixel half itself and half the one to its
 * left: at 1x a slight blur, scaled two sharp copies of the scene a guest
 * pixel apart, a second outline beside Blinx and everything round him
 * (#799), where the Xbox One X shows the scene clean. Scaled, the taps come
 * closer by the scale round their middle, a host pixel apart where the
 * console's are a guest pixel apart. Quads whose texture coordinates the
 * program passes on, their vertices copied to the arena (inline or arrays). */
static void point_taps(HleCmdDraw *d, uint64_t prog)
{
    const PbObj *rt = g_pd.rt_obj;
    const unsigned taps = d->taps & 0xFu;
    const int scale = MIN(hle_host_render_scale(), 8);
    if (scale <= 1 || !rt || __builtin_popcount(taps) < 2 || !copy_nv()) {
        return;
    }
    const unsigned s0 = (unsigned)__builtin_ctz(taps);
    const PbObj *src = obj_of(d->tex[s0]);
    if (!src || src->d.w != rt->d.w || src->d.h != rt->d.h || !at_scale(&src->d) || !at_scale(&rt->d)) {
        return;
    }
    for (unsigned s = 0; s < 4; s++) {
        const uint32_t f = R(0x1B14 + 64 * s);
        if ((taps >> s & 1) && (d->tex[s] != d->tex[s0] || ((f >> 24) & 0xF) != 1 || !((f >> 16) & 1))) {
            return;                         /* one texture, point sampled (SET_TEXTURE_FILTER's MAG 1, MIN a box) */
        }
    }
    const float size[2] = { (float)rt->d.w, (float)rt->d.h };
    const float unit[2] = { d->tex_lin >> s0 & 1 ? 1.0f : size[0], d->tex_lin >> s0 & 1 ? 1.0f : size[1] };
    float in[4][ATTRS][4], out[4][13][4], at[4][2] = { { 0 } };
    if (!taps_quad(prog, taps, size, unit, at, in, out)) {
        return;
    }
    /* whole texels apart, not all on one */
    bool apart = false;
    for (unsigned s = 0; s < 4; s++) {
        for (unsigned a = 0; a < 2 && (taps >> s & 1); a++) {
            const float o = at[s][a] - at[s0][a];
            if (fabsf(o - roundf(o)) > 1e-3f) {
                return;
            }
            apart |= fabsf(o) > 0.5f;
        }
    }
    if (!apart) {
        return;
    }
    /* the program passes each tap's coordinates on from a float attribute
     * (v9 + stage, else the first that has them), each vertex's own bytes in
     * the arena */
    uint8_t *at_v[4][4] = { { NULL } };
    for (unsigned s = 0; s < 4; s++) {
        if (!(taps >> s & 1)) {
            continue;
        }
        unsigned ai = ATTRS;
        for (unsigned j = 0; j < ATTRS && ai == ATTRS; j++) {
            const unsigned a = (9 + s + j) % ATTRS;
            const uint32_t fmt = R(NV097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * a);
            bool same = a && (fmt & 0xF) == 2 && ((fmt >> 4) & 0xF) >= 2;
            for (unsigned v = 0; v < 4 && same; v++) {
                same = out[v][NV2AOR_TEX0 + s][0] == in[v][a][0] && out[v][NV2AOR_TEX0 + s][1] == in[v][a][1];
            }
            ai = same ? a : ATTRS;
        }
        if (ai == ATTRS) {
            return;
        }
        for (unsigned v = 0; v < 4; v++) {
            if (!(at_v[v][s] = copy_attr(d, v, ai))) {
                return;
            }
            for (unsigned w = 0; w <= v; w++) {
                for (unsigned t2 = 0; t2 < 4; t2++) {
                    const uint8_t *q = at_v[w][t2];
                    if (q && (w != v || t2 != s) && q < at_v[v][s] + 8 && at_v[v][s] < q + 8) {
                        return;             /* (bytes another tap or vertex has too) */
                    }
                }
            }
        }
    }
    const float k = 1.0f / (float)scale;
    for (unsigned v = 0; v < 4; v++) {
        float c[4][2], mid[2] = { 0.0f, 0.0f };
        const float nt = (float)__builtin_popcount(taps);
        for (unsigned s = 0; s < 4; s++) {
            if (taps >> s & 1) {
                memcpy(c[s], at_v[v][s], 8);
                mid[0] += c[s][0] / nt;
                mid[1] += c[s][1] / nt;
            }
        }
        for (unsigned s = 0; s < 4; s++) {
            if (taps >> s & 1) {
                for (unsigned a = 0; a < 2; a++) {
                    c[s][a] = mid[a] + (c[s][a] - mid[a]) * k;
                }
                memcpy(at_v[v][s], c[s], 8);
            }
        }
    }
    HLE_RUN_STATIC(unsigned, s_told, 0)
    if (s_told++ < 4) {
        hle_log("xbased-hle-pb", "copy into surface %u (%ux%u): its %d point taps of surface %u a guest pixel "
                "apart or more, brought %dx closer (first 4 logged)", rt->id, rt->d.w, rt->d.h,
                __builtin_popcount(taps), src->id, scale);
    }
}

/* A program's draw done (draw_prim): its vertices (the joins' separators
 * not), the places its last 6 take; vsize: an inline array's vertex bytes */
static uint32_t fogc_last(uint32_t n, uint32_t pos[6], uint32_t *np)
{
    uint32_t nv = 0;
    *np = 0;
    for (uint32_t i = n; i-- > 0;) {
        if (!g_pd.nimm && !g_pd.ninl && g_pd.idx[i] == JOIN_SEP) {
            continue;
        }
        if (*np < 6) {
            pos[(*np)++] = i;                   /* the last first */
        }
        nv++;
    }
    return nv;
}

static void fogc_after(uint32_t n, uint32_t vsize)
{
    uint32_t pos[6], np;
    const uint32_t nv = fogc_last(n, pos, &np);
    const unsigned i = g_fogc.on && np ? fogc_prog(g_fogc.cur) : 0;
    if (g_fogc.on && np && g_fogc.p[i].ok && g_fogc.p[i].writes) {
        unsigned used = 0, s = 0;               /* its constants where no place's are */
        for (unsigned l = 0; l < 6; l++) {
            used |= g_fogc.place[l].prog >= 0 ? 1u << g_fogc.place[l].snap : 0;
        }
        while (used >> s & 1) {
            s++;
        }
        for (unsigned c = 0; c < g_fogc.p[i].nc; c++) {
            memcpy(g_fogc.snap[s][g_fogc.p[i].c[c]], g_pd.consts[g_fogc.p[i].c[c]], sizeof(g_pd.consts[0]));
        }
        if (!g_fogc.p[i].plain) {
            memcpy(g_fogc.snap[s], g_pd.consts, sizeof(g_pd.consts));
        }
        for (unsigned v = 0; v < np; v++) {
            const unsigned l = (g_fogc.next + nv - np + v) % 6;
            g_fogc.place[l].prog = (int)i;
            g_fogc.place[l].snap = s;
            fogc_inputs(pos[np - 1 - v], vsize, g_fogc.p[i].in, g_fogc.place[l].in);
        }
    }
    g_fogc.next = (g_fogc.next + nv) % 6;
}

/* A fixed-function vertex's fog coordinate, as shader/ffhw.c's: by
 * SET_FOG_GEN_MODE (mode) from the eye-space point, the model views weighted
 * by SET_SKIN_MODE (skin) */
static float fogc_ff(const float in[ATTRS][4], unsigned mode, unsigned skin)
{
    if (mode == 0) {
        return in[4][3] < 0.0f ? 0.0f : in[4][3] > 1.0f ? 1.0f : in[4][3];
    }
    if (mode > 3) {
        return in[5][0];
    }
    static const uint8_t k_n[7] = { 0, 2, 2, 3, 3, 4, 4 }, k_mix[7] = { 0, 1, 0, 1, 0, 1, 0 };
    const unsigned n = skin < 7 ? k_n[skin] : 0, mix = skin < 7 ? k_mix[skin] : 0;
    float t[4] = { 0.0f, 0.0f, 0.0f, 0.0f }, wn = 1.0f;
    for (unsigned i = 0; i < (n ? n : 1); i++) {
        float wi = 1.0f, m[16];
        if (n && mix && i == n - 1) {
            wi = wn;
        } else if (n) {
            wi = in[1][i];
            wn -= mix ? wi : 0.0f;
        }
        regs_f(m, 0x0480 + 64 * i, 16);         /* SET_MODEL_VIEW_MATRIX i */
        for (unsigned r = 0; r < 4; r++) {
            t[r] += (in[0][0] * m[4 * r] + in[0][1] * m[4 * r + 1] + in[0][2] * m[4 * r + 2] +
                     in[0][3] * m[4 * r + 3]) * wi;
        }
    }
    const float d = t[3] != 0.0f && t[3] != 1.0f ? t[3] : 1.0f;
    const float e[3] = { t[0] / d, t[1] / d, t[2] / d };
    if (mode == 1) {
        return sqrtf(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
    }
    float pl[4];
    regs_f(pl, 0x09D0, 4);                      /* SET_FOG_PLANE */
    const float f = pl[0] * e[0] + pl[1] * e[1] + pl[2] * e[2] + pl[3];
    return mode == 3 ? fabsf(f) : f;
}

/* A fixed-function draw done with fog on: its vertices take places as a
 * program's do, each leaving its fog coordinate. The transform engine runs
 * the fixed function's microcode through the same 6 output buffers
 * (envytools xf/intro: a copy for each vertex in flight), so a program
 * writing no oFog after it finds that fog. V-Rally 3 draws its cars' shadow
 * mask through such a program right after the shadow map's fixed-function
 * depth pass: given the fog an earlier program had left 700 away instead,
 * the mask came out the fog's colour and a pale blue patch followed the car
 * (#687). With fog off nothing changes (what the engine leaves then is
 * unknown). */
static void fogc_after_ff(uint32_t n, uint32_t vsize)
{
    if (__atomic_exchange_n(&g_fogc_idle, false, __ATOMIC_ACQ_REL)) {
        g_fogc.next = 0;
    }
    uint32_t pos[6], np;
    const uint32_t nv = fogc_last(n, pos, &np);
    const unsigned mode = R(0x02A0) & 7, skin = R(0x0328) & 7;
    for (unsigned v = 0; v < np; v++) {
        const unsigned l = (g_fogc.next + nv - np + v) % 6;
        float in[ATTRS][4];
        fogc_inputs(pos[np - 1 - v], vsize, 0x33, in);          /* position, weights, specular, fog (fogc_ff) */
        g_fogc.place[l].fog = fogc_ff((const float (*)[4])in, mode, skin);
        g_fogc.place[l].prog = -1;
    }
    g_fogc.next = (g_fogc.next + nv) % 6;
}

/* something 3D on the frame: what the pictures so far cover doesn't count */
static void movie_deep(void)
{
    g_mov.deep = true;
    memset(g_mov.part, 0, sizeof(g_mov.part));
}

/* Draw d looked at for a movie's picture (movie_frame): on the frame, 2D, its
 * place found by running its program on the CPU for its few vertices. What is
 * 3D under one that covers the frame, unblended, isn't seen (Splinter Cell:
 * Pandora Tomorrow plays its films over the empty room its engine starts in). */
static void movie_draw(const HleCmdDraw *d, bool ff, uint64_t prog)
{
    const PbObj *rt = g_pd.rt_obj;
    const bool flat = d->flat2d != 0, hides = flat && !R(0x0304);     /* SET_BLEND_ENABLE */
    if ((g_mov.deep && !hides) || !rt || !g_pd.disp_w || rt->d.w < g_pd.disp_w || rt->d.h < g_pd.disp_h) {
        return;                             /* 3D on the frame already, or not drawn on it */
    }
    bool ours = false, fresh = false, again = false, yuv = false;
    for (unsigned s = 0; s < 4; s++) {
        const PbObj *o = obj_of(d->tex[s]);
        const PbPic *p = !d->tex[s] ? NULL : o ? &o->pic : g_mov.tex[s];
        if (p && p->run == g_mov.run) {
            const uint32_t code = HLE_FMT_CODE(R(NV097_SET_TEXTURE_FORMAT + 64 * s));
            ours = true;
            fresh |= p->frame == g_mov.frame;
            again |= p->again;
            yuv |= code == HLE_XFMT_YUY2 || code == HLE_XFMT_UYVY;
        }
    }
    if (flat && !ours) {
        return;
    }
    const uint32_t n = g_pd.nimm ? g_pd.nimm : g_pd.ninl ? g_inl.n : g_pd.nidx;
    const unsigned pi = ff ? 0 : fogc_prog(prog);
    if ((!flat && ff) || (g_mov.verts += n) > MOVIE_VERTS || (!ff && !g_fogc.p[pi].ok)) {
        if (!flat) {
            movie_deep();
        }
        return;
    }
    const float size[2] = { (float)rt->d.w, (float)rt->d.h };
    float v[3][2] = { { 0 } }, lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f }, area = 0.0f, w0 = 0.0f;
    uint32_t from = 0;                      /* the strip's first vertex */
    for (uint32_t i = 0; i < n; i++) {
        float in[ATTRS][4], out[13][4], at[2];
        if (!g_pd.nimm && !g_pd.ninl && g_pd.idx[i] == JOIN_SEP) {
            from = i + 1;
            continue;
        }
        fogc_inputs(i, g_inl.vsize, (1u << ATTRS) - 1, in);
        if (ff) {
            float m[4][4], off[4], w = 0.0f;
            regs_f(m[0], 0x0680, 16);
            regs_f(off, NV097_SET_VIEWPORT_OFFSET, 4);
            for (unsigned c = 0; c < 4; c++) {
                w += m[3][c] * in[0][c];
            }
            for (unsigned a = 0; a < 2; a++) {
                at[a] = (m[a][0] * in[0][0] + m[a][1] * in[0][1] + m[a][2] * in[0][2] + m[a][3] * in[0][3]) /
                        (w != 0.0f ? w : 1.0f) + off[a];
            }
        } else {
            vtx_run(&g_fogc.p[pi].prog, in, out);
            memcpy(at, out[NV2AOR_POS], sizeof(at));
            const float w = out[NV2AOR_POS][3];
            w0 = i ? w0 : w;
            if (!flat && !(fabsf(w - w0) <= fabsf(w0) * 1e-5f)) {
                movie_deep();
                return;
            }
        }
        for (unsigned a = 0; a < 2; a++) {
            at[a] = MIN(MAX(at[a], 0.0f), size[a]);    /* (what falls on the frame) */
            lo[a] = MIN(lo[a], at[a]);
            hi[a] = MAX(hi[a], at[a]);
        }
        /* its triangles' areas: a list's, a quad's two, a strip's, a fan's */
        const uint32_t p = g_pd.prim, nth = i - from,
                       k = p == NV2A_PRIM_QUADS ? nth & 3 : p == 5u ? nth % 3 : MIN(nth, 3u);
        const bool strip = p == NV2A_PRIM_TRIANGLE_STRIP || p == 9u;
        if (k < 2) {
            memcpy(v[k], at, sizeof(at));
        } else {
            if (k > 2) {
                memcpy(v[strip ? 0 : 1], v[strip ? 1 : 2], sizeof(at));
                if (strip) {
                    memcpy(v[1], v[2], sizeof(at));
                }
            }
            memcpy(v[2], at, sizeof(at));
            area += 0.5f * fabsf((v[1][0] - v[0][0]) * (v[2][1] - v[0][1]) - (v[2][0] - v[0][0]) * (v[1][1] - v[0][1]));
        }
    }
    if (!ours || !(area > 0.0f)) {
        return;
    }
    movie_cover(0, area, lo, hi);
    if (fresh) {
        movie_cover(1, area, lo, hi);
    }
    if (g_mov.deep && hides && movie_covers(0, size[0], (float)MIN(rt->d.h, g_pd.disp_h * MAX(g_pd.aa_y, 1u)))) {
        g_mov.deep = false;
    }
    g_mov.again |= again;
    g_mov.yuv |= yuv;
}

static void emit(HleCmdDraw *d)
{
    const bool ff = (R(NV097_SET_TRANSFORM_EXECUTION_MODE) & 3) != 2;
    uint8_t *cb;
    uint32_t c_off;
    uint32_t arrays = 0;
    for (unsigned a = 0; a < ATTRS; a++) {
        arrays |= (d->attr[a] & 0xFF ? 1u : 0u) << a;
    }
    if (g_carry.pending) {
        /* the attributes this draw has no array for take their current
         * values: what an earlier draw's last vertex left, first */
        carry_apply(~arrays);
    }
    /* A program's block holds only what it reads: the constants it names
     * (all of them through A0) and the current values when an input it
     * reads has no array (vcur); the rest of the block isn't written, and
     * without the current values not even taken from the arena (the binding's
     * range runs on into what follows: unread). 007 Everything or Nothing's
     * courtyard copied 26000 whole blocks a frame, 3.3 KB each: 82 MiB, the
     * arena round 3 times a frame and the decoder waiting on the GPU there
     * (#429). */
    uint64_t prog = 0;
    uint32_t lo = 0, hi = HLE_VSH_CONSTANTS - 1;
    bool cur = true;
    if (!ff) {
        prog = program();
        if (!prog) {                    /* (its start past the program memory: nothing to run) */
            skip(SK_EMIT_NO_PROGRAM);
            return;
        }
        if (g_pd.vuse_ok) {
            cur = (g_pd.vuse.inputs & ~arrays & 0xFFFFu) != 0;
            if (!g_pd.vuse.rel) {
                lo = g_pd.vuse.lo;
                hi = g_pd.vuse.hi;
            }
        }
    }
    if (g_pd.clip_empty) {
        if (!ff) {                      /* (the fog its vertices leave: fogc_after) */
            d->vsh = prog;
            fogc_emit(d);
        }
        skip(SK_EMIT_CLIP_EMPTY);
        return;
    }
    const bool covered = ff || ((g_pd.blk_cur || !cur) &&
                                (lo > hi || (g_pd.blk_lo <= g_pd.blk_hi && g_pd.blk_lo <= lo && g_pd.blk_hi >= hi)));
    /* a draw whose constants and current attributes are the last one's, in
     * the same submission (its block lives until that completes): that
     * block. Crimson Sea's 2300 draws a frame copied 3.3 KB each; a
     * fixed-function draw's block (ff_consts) holds while none of the
     * registers it is made of changed (ffgen). */
    if (g_pd.blk_ok && g_pd.blk_ff == ff && g_pd.blk_gen == g_pd.cgen && covered &&
        (!(ff || cur) || g_pd.blk_curgen == g_pd.curgen) &&
        (!ff || g_pd.blk_ffgen == g_pd.ffgen) && g_pd.blk_value == hle_fe_last_value()) {
        c_off = g_pd.blk_off;
        g_pd.blk_reused++;
    } else {
        const uint32_t len = ff || cur ? sizeof(g_pd.consts) + sizeof(g_pd.cur) : lo > hi ? 16u : 16u * (hi + 1);
        c_off = arena(len, &cb);
        if (c_off == HLE_ARENA_FULL) {
            skip(SK_EMIT_ARENA);
            return;
        }
        if (ff) {
            ff_consts((float (*)[4])cb);
            memcpy(cb + sizeof(g_pd.consts), g_pd.cur, sizeof(g_pd.cur));
            g_pd.blk_lo = 0;
            g_pd.blk_hi = HLE_VSH_CONSTANTS - 1;
            g_pd.blk_cur = true;
        } else {
            if (lo <= hi) {
                memcpy(cb + 16 * lo, g_pd.consts[lo], 16 * (hi - lo + 1));
            }
            if (cur) {
                memcpy(cb + sizeof(g_pd.consts), g_pd.cur, sizeof(g_pd.cur));
            }
            g_pd.blk_lo = (uint8_t)lo;
            g_pd.blk_hi = (uint8_t)hi;
            g_pd.blk_cur = cur;
        }
        g_pd.blk_ok = true;
        g_pd.blk_ff = ff;
        g_pd.blk_ffgen = g_pd.ffgen;
        g_pd.blk_off = c_off;
        g_pd.blk_gen = g_pd.cgen;
        g_pd.blk_curgen = g_pd.curgen;
        g_pd.blk_value = hle_fe_last_value();   /* after arena(): it may have kicked */
    }
    if (R(0x030C) || R(0x032C)) {       /* the depth test, the stencil's */
        zwrite_due(g_pd.ds_obj);
    }
    zalias();
    rt_first_write(false);
    if (g_pd.rt_obj) {
        PbObj *ro = g_pd.rt_obj;
        /* a draw after the CPU wrote over rows drawn in the frame: the CPU
         * writes between the GPU's passes (hle_pbd_idle) */
        if (!ro->cpu_between && ro->cpu_mid > g_pd.show_wseq) {
            ro->cpu_between = true;
            HLE_RUN_STATIC(unsigned, s_logged, 0)
            if (s_logged++ < 4) {
                hle_log("xbased-hle-pb", "target %u (%08x %ux%u): the CPU writes rows the GPU drew between its passes: "
                        "its image lands at each pass's end", ro->id, ro->d.pa, ro->d.w, ro->d.h);
            }
        }
        const uint64_t prev = ro->written;
        ro->written = ro->gpu_drawn = ++g_pd.wseq;
        const uint32_t ch = R(NV097_SET_SURFACE_CLIP_HORIZONTAL), cv = R(NV097_SET_SURFACE_CLIP_VERTICAL);
        const int64_t ax = MAX(g_pd.aa_x, 1u), ay = MAX(g_pd.aa_y, 1u);
        obj_part(ro, prev, (int64_t)(ch & 0xFFFF) * ax, (int64_t)(cv & 0xFFFF) * ay,
                 (int64_t)((ch & 0xFFFF) + (ch >> 16)) * ax, (int64_t)((cv & 0xFFFF) + (cv >> 16)) * ay);
        draw_rows(ro, prev, (int64_t)(cv & 0xFFFF) * ay, (int64_t)((cv & 0xFFFF) + (cv >> 16)) * ay);
        g_pd.rt_obj->mem_pitch = g_pd.rt_view_pitch;
        rt_gpu_rows(g_pd.rt_obj);
        coh_drawn(g_pd.rt_obj);
    }
    if (g_pd.ds && ((R(0x030C) && R(0x035C)) || (R(0x032C) && (R(0x0360) & 0xFF)))) {
        ds_written();                   /* depth test and writes, or stencil writes */
    }
    for (unsigned s = 0; s < 4; s++) {
        bool unset, lin, zcol;
        d->tex[s] = texture(s, &unset, &lin, &zcol);
        d->tex_unset |= (uint32_t)unset << s;
        d->tex_lin |= (uint32_t)lin << s;
        d->tex_zcol |= (uint32_t)zcol << s;
        /* per draw: the state cache isn't rebuilt when only a texture changes */
        d->tex_rect[s] = lin ? R(NV097_SET_TEXTURE_IMAGE_RECT + 64 * s) : 0;
        d->tex_ord |= tex_order(s, d->tex[s]) << 2 * s;
        d->tex_ord |= tex_x_alpha(s, d->tex[s]) ? HLE_DRAW_ORD_XA(s) : 0;
    }
    /* a filter's pass: one quad into a target no larger than what it taps,
     * or all four stages on the one texture (The Matrix: Path of Neo blurs
     * its glow from 256 x 256 back into 512 x 256: scaled, each tap laid a
     * faint sharp copy of the scene beside its edges, #521). A source that
     * stays at the scale (the frame) is read by its taps from a copy at
     * guest resolution where the target is at it (vk/draw.c), and by its
     * only tap where the title has the texels round it blended (no depth
     * read as a colour) */
    d->taps = 0;
    for (unsigned s = 0; s < 4 && d->count <= 6 && g_pd.rt_obj; s++) {
        const PbObj *src = obj_of(d->tex[s]);
        if (!src || (d->taps >> s & 1)) {
            continue;
        }
        uint32_t m = 1u << s;
        for (unsigned t = s + 1; t < 4; t++) {
            m |= d->tex[t] == d->tex[s] ? 1u << t : 0;
        }
        if (m != 0xFu && (uint64_t)g_pd.rt_obj->d.w * g_pd.rt_obj->d.h > (uint64_t)src->d.w * src->d.h) {
            continue;
        }
        const uint32_t mn = R(0x1B14 + 64 * s) >> 16 & 0xFF;    /* SET_TEXTURE_FILTER's MIN: 1, 3, 5 a box */
        if (m != 1u << s) {
            obj_native(d->tex[s]);          /* its taps (#412) */
            d->taps |= m;
        } else if (!(d->tex_zcol >> s & 1) && (!(mn & 1) || mn == 7)) {
            d->taps |= HLE_DRAW_TAP1(s);
        }
    }
    if (!ff && (d->taps & 0xFu)) {
        comb_taps(d, prog);
        point_taps(d, prog);
    }
    state();
    uint32_t zf = (R(NV097_SET_SURFACE_FORMAT) >> 4) & 0xF;
    d->vsh = ff ? ff_program() : prog;
    /* A program's points are SET_POINT_SIZE wide unless point parameters
     * are on (as xemu reads the NV2A); a program writing oPts keeps its
     * own. Juiced tests the sun's visibility with a 16 pixel point from a
     * program writing none: drawn one pixel wide, it counted under one
     * pixel at any scale and the sun never glared (#547). */
    d->psize = !ff && d->prim == 0 && !(R(0x0318) & 1) && (R(0x043C) & 0x1FFu) > 8 ? R(0x043C) & 0x1FFu : 0;
    d->rt_xa = g_pd.rt_xa;
    /* the integer formats' 2^-n, the shaders adding the rest (HLE_ZNORM_GLSL);
     * a float format's own (zfloat_scale) */
    d->zscale = (R(NV097_SET_CONTROL0) & 0x1000u) ? zfloat_scale(zf == 2) : zf == 1 ? 1.0f / 65536.0f
                                                                           : 1.0f / 16777216.0f;
    d->flat2d = flat2d(ff, &d->one_w);
    if (d->flat2d == 1 && !flat_near(ff, prog, d->zscale)) {
        d->flat2d = 2;
    }
    d->tex_edge = ff ? 0 : edge_stages(d, prog);
    if (__atomic_load_n(&g_movies, __ATOMIC_RELAXED)) {
        movie_draw(d, ff, prog);
    }
    d->fog_carry_on = 0;
    if (!ff) {
        fogc_emit(d);
    }
    d->consts_off = c_off;
    zrange(d);
    /* A viewport of MinZ = MaxZ (its z scale c[58].z 0, a program whose z
     * is the viewport transform's): every vertex has the depth c[59].z, one
     * value to the NV2A's depth test. Shenmue II draws its sky in three
     * layers so, the first writing depth and the next two testing LESSEQUAL;
     * that depth through the clip space (z = depth * w, divided by w again,
     * clipped where the domes cross w = 0) came out a last bit apart from
     * triangle to triangle, and the later layers lost whole triangles to
     * the first: bare wedges and stepped streaks in the sky (#438, #57). As
     * the draw's depth range it is that one value at every pixel. A program
     * that moves a constant to oPos.z is the same: Crash Twinsanity draws its
     * sky dome at the depth maximum, every vertex on the far plane (z = w
     * through the clip space), and where the dome crossed w = 0 the clipper
     * took whole triangles off it, the frames before showing through in
     * blocks that came and went with the camera (#597). */
    d->zconst = -1.0f;
    const bool zvp = g_pd.vuse_ok && g_pd.vuse.zvp && !(g_pd.consts[VPSCL][2] & 0x7FFFFFFFu);    /* (+-0) */
    if (!ff && (zvp || (g_pd.vuse_ok && g_pd.vuse.zc >= 0))) {
        const int zc = zvp ? (VPSCL + 1) * 4 + 2 : g_pd.vuse.zc;
        float z;
        memcpy(&z, &g_pd.consts[zc >> 2][zc & 3], sizeof(z));
        const float zn = znorm(z, d->zscale);
        d->zconst = zn >= 0.0f && zn <= 1.0f ? zn : -1.0f;  /* (past the planes: culled, as before) */
        HLE_RUN_STATIC(bool, said, 0)
        if (!said && d->zconst >= 0.0f) {
            said = true;
            hle_log("xbased-hle-pb", "zconst: a program's draws at one depth (viewport MinZ = MaxZ, %g): that depth "
                    "as their depth range", (double)d->zconst);
        }
    }
    drawlog(d, ff);
    HleCmdDraw *c = begin(HLE_OP_DRAW, sizeof(*c));
    *c = *d;
    hle_fe_commit();
    g_pd.draws++;
    g_pd.ff += ff;
    /* a submit boundary every 4 ms of draws (checked every 256): a title
     * that flips rarely, or not through FLIP_INCREMENT_WRITE, would grow one
     * submission without end (Riddick's lost the device). A visibility test
     * ended since the last one goes at the next check: its report sooner,
     * the title that reads it a frame later waits less for it (the report
     * gate, mem/barrier.h hle_barrier_report_pushed; Blinx) */
    if (++g_pd.kick_draws >= 256) {
        g_pd.kick_draws = 0;
        int64_t now = hle_now_ns();
        const int64_t every = kick_interval_ns();
        if (every && (now - g_pd.kick_ns >= every || g_pd.vis_unsent)) {
            g_pd.kick_ns = now;
            kick();
        }
    }
}

/* Indices 0 .. n - 1 converted for the primitive into the arena (d's
 * count and index buffer); false without room. */
static bool sequential(HleCmdDraw *d, uint32_t n)
{
    uint32_t cnt = hle_draw_prim_count(g_pd.prim, n);
    uint8_t *ib;
    uint32_t ib_off = cnt ? arena_idx(2 * cnt + 4, &ib) : HLE_ARENA_FULL;
    if (ib_off == HLE_ARENA_FULL) {
        return false;
    }
    hle_draw_prim_indices(g_pd.prim, NULL, n, 0, (uint16_t *)ib);
    d->prim = hle_draw_prim_topology(g_pd.prim);
    d->count = cnt;
    d->ib_off = ib_off;
    return true;
}

/* Immediate vertices: one binding, the 16 attributes as float4s. */
static void draw_imm(void)
{
    HleCmdDraw d;
    memset(&d, 0, sizeof(d));
    uint32_t n = g_pd.nimm, len = n * ATTRS * 16;
    uint8_t *dst;
    uint32_t off = arena(len, &dst);
    if (off == HLE_ARENA_FULL || !sequential(&d, n)) {
        skip(SK_DRAW_IMM_ARENA);
        return;
    }
    memcpy(dst, g_pd.imm, len);
    d.nbind = 1;
    d.bind_off[0] = off;
    d.bind_stride[0] = ATTRS * 16;
    for (unsigned a = 0; a < ATTRS; a++) {
        d.attr[a] = (4u << 4 | 2u) | (16u * a) << 16;       /* F, 4 components */
    }
    emit(&d);
}

/* An inline array: vertices of the enabled attributes' formats, packed in
 * attribute order (the arrays' offsets and strides aside). */
static void draw_inline(void)
{
    HleCmdDraw d;
    memset(&d, 0, sizeof(d));
    uint32_t vsize = 0;
    for (unsigned a = 0; a < ATTRS; a++) {
        uint32_t fmt = R(NV097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * a);
        if ((fmt >> 4) & 0xF) {
            d.attr[a] = (fmt & 0xFF) | vsize << 16;
            vsize += (attr_bytes(fmt) + 3) & ~3u;
        }
    }
    uint32_t len = g_pd.ninl * 4, n = vsize ? len / vsize : 0;
    uint8_t *dst;
    uint32_t off = n && n <= MAX_IMM ? arena(n * vsize, &dst) : HLE_ARENA_FULL;
    if (off == HLE_ARENA_FULL || !sequential(&d, n)) {
        skip(SK_DRAW_INLINE_ARENA);
        return;
    }
    memcpy(dst, g_pd.inl, n * vsize);
    d.nbind = 1;
    d.bind_off[0] = off;
    d.bind_stride[0] = vsize;
    g_inl.dst = dst;                        /* (comb_taps) */
    g_inl.n = n;
    g_inl.vsize = vsize;
    emit(&d);
    g_inl.dst = NULL;
    for (uint32_t v = 0; g_dlog_left > 0 && v < n && v < 4; v++) {  /* debug: its corners */
        char t[256];
        int k = 0;
        for (uint32_t w = 0; w < vsize / 4 && w < 12; w++) {
            float f;
            memcpy(&f, dst + v * vsize + w * 4, 4);
            k += snprintf(t + k, sizeof(t) - (size_t)k, " %.6g", (double)f);
        }
        hle_log("xbased-hle-pb", "  vertex %u:%s", v, t);
    }
}

/* The decode thread, between methods: a guest store waits for `value` (the
 * barrier): the submission still open is closed and goes out at once. */
void hle_pbd_boundary(uint64_t value)
{
    t_decoder = true;
    hle_pbd_join_flush();                   /* what was decoded before it is in it */
    coh_serve();                            /* a guest thread waits for a landing */
    if (g_pd.on && hle_fe_last_value() < value) {
        g_pd.bnd_kicks++;
        kick();
    }
    hle_back_urgent();
}

/* debug: XBASED_HLE_PB_VBRACE=1, a vertex range copied
 * again in the same frame with other bytes than its last copy is logged
 * (xbased-hle-pb vbrace): the CPU rewrote vertices between two draws. posoff
 * is the position's offset in a vertex (-1: none), hashed apart: a changed
 * position moves the draw's depth. */
static void vbrace(uint32_t from, uint32_t len, uint32_t stride, int posoff, const uint8_t *copy)
{
    HLE_RUN_STATIC(int, on, -1)
    if (on < 0) {
        const char *e = nc_devenv("XBASED_HLE_PB_VBRACE");
        on = e && atoi(e) > 0;
    }
    if (!on) {
        return;
    }
    typedef struct {
        uint32_t from, len;
        uint64_t swap, draw, h, hp;
        int64_t ns;
        uint32_t get, put;
    } Seen;
    HLE_RUN_ARRAY(Seen, t, [256])
    HLE_RUN_STATIC(unsigned, logged, 0)
    const int64_t now = hle_now_ns();
    uint32_t get, put;
    hle_pb_debug_pos(&get, &put);
    uint64_t h = fnv64(copy, len), hp = 0;
    for (uint32_t o = (uint32_t)posoff; posoff >= 0 && stride && o + 12 <= len; o += stride) {
        hp = (hp ^ fnv64(copy + o, 12)) * 0x100000001b3ull;
    }
    unsigned i = (from ^ (from >> 12) ^ len * 31u) & 255u;
    if (t[i].from == from && t[i].len == len && t[i].swap == g_pd.swaps && t[i].h != h &&
        (++logged <= 16 || (logged & 255) == 0)) {
        hle_log("xbased-hle-pb", "vbrace: %08x+%u stride %u copied for draw %llu with other %s "
                "than for draw %llu, %.3f ms before (swap %llu; GET/PUT then %08x/%08x, now %08x/%08x)",
                from, len, stride,
                (unsigned long long)g_pd.draws, t[i].hp != hp ? "positions" : "bytes (positions same)",
                (unsigned long long)t[i].draw, (double)(now - t[i].ns) / 1e6,
                (unsigned long long)g_pd.swaps, t[i].get, t[i].put, get, put);
    }
    t[i].ns = now;
    t[i].get = get;
    t[i].put = put;
    t[i].from = from;
    t[i].len = len;
    t[i].swap = g_pd.swaps;
    t[i].draw = g_pd.draws;
    t[i].h = h;
    t[i].hp = hp;
}

/* Vertex ranges copied again in one frame: a second pass over the same
 * vertices, which the guest may rewrite for its next frame before the
 * decoder reaches the second. From then on each copy of them arms the
 * catch-up first (barrier.h hle_barrier_arm_copied): a store after it waits
 * until the decoder has read the draws pushed before the store. Those that
 * changed between two draws of one frame are counted (a few of their bytes
 * looked at): a title that writes over what it has just drawn, for its next
 * draw (pbmode.c push_sync). */
static uint32_t g_rewritten;            /* (atomic) */

uint32_t hle_pbd_rewritten(void)
{
    return __atomic_load_n(&g_rewritten, __ATOMIC_RELAXED);
}

static uint64_t some_bytes(const uint8_t *src, uint32_t len)
{
    uint64_t h = 0;
    for (unsigned k = 0; k < 8 && len >= 8; k++) {
        uint64_t w;
        memcpy(&w, src + (uint64_t)(len - 8) * k / 7, 8);
        h = (h ^ w) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 29;
    }
    return h;
}

static bool recopied(uint32_t from, uint32_t len, const uint8_t *src)
{
    typedef struct {
        uint32_t from, len;
        uint64_t swap, was;             /* was: some_bytes at the last copy, once copied again */
        bool again;
    } Copied;
    HLE_RUN_ARRAY(Copied, t, [1024])
    Copied *c = &t[(from ^ (from >> 12) ^ len * 31u) & 1023u];
    const bool same = c->from == from && c->len == len, frame = same && c->swap == g_pd.swaps;
    c->from = from;
    c->len = len;
    c->swap = g_pd.swaps;
    c->again = (same && c->again) || frame;
    if (c->again) {
        const uint64_t now = some_bytes(src, len);
        if (frame && c->was && c->was != now) {
            __atomic_store_n(&g_rewritten, g_rewritten + 1, __ATOMIC_RELAXED);
        }
        c->was = now;
    } else {
        c->was = 0;
    }
    return c->again;
}

#ifdef XBASED_DOZEN
/* The bytes of an attribute's component as the back end fetches it, which
 * its address must be a multiple of (vk/draw.c vat_format: CMP as 16-bit
 * halves); 4 for any with HLE_QUIRK_VB_ALIGN4. */
static uint32_t attr_comp(uint32_t fmt)
{
    if (hle_quirk(HLE_QUIRK_VB_ALIGN4)) {
        return 4;
    }
#else
/* The bytes of an attribute's component as the back end fetches it, which
 * its address must be a multiple of (vk/draw.c vat_format: CMP as 16-bit
 * halves). */
static uint32_t attr_comp(uint32_t fmt)
{
#endif
    switch (fmt & 0xF) {
    case 0: case 4: return 1;               /* UB_D3D, UB_OGL */
    case 1: case 5: case 6: return 2;       /* S1, S32K, CMP */
    default: return 4;                      /* F */
    }
}

/* HLE_QUIRK_VB_ALIGN(4): an attribute of binding b (its vertex 0 at base)
 * whose address its components don't divide, at some vertex. */
static bool vb_misaligned(const HleCmdDraw *d, unsigned b, uint32_t base)
{
    for (unsigned a = 0; a < HLE_DRAW_ATTRS; a++) {
        const uint32_t x = d->attr[a], c = attr_comp(x & 0xFF);
        if (((x >> 4) & 0xF) && ((x >> 8) & 0xFF) == b &&
            ((base + (x >> 16)) % c || d->bind_stride[b] % c)) {
            return true;
        }
    }
    return false;
}

/* HLE_QUIRK_VB_ALIGN(4): binding b's n vertices (src, len bytes from from)
 * copied to the arena with each attribute at an offset its components
 * divide, in the order they had, and a stride 4 divides; the draw's
 * attributes and binding say where. False: no room. */
static bool vb_realign(HleCmdDraw *d, unsigned b, const uint8_t *src, uint32_t from, uint32_t len,
                       uint32_t n)
{
    struct { unsigned a; uint32_t off, size, to; } at[HLE_DRAW_ATTRS];
    unsigned na = 0;
    for (unsigned a = 0; a < HLE_DRAW_ATTRS; a++) {
        const uint32_t x = d->attr[a];
        if (((x >> 4) & 0xF) && ((x >> 8) & 0xFF) == b) {
            unsigned k = na++;
            while (k && at[k - 1].off > (x >> 16)) {
                at[k] = at[k - 1];
                k--;
            }
            at[k].a = a;
            at[k].off = x >> 16;
            at[k].size = attr_bytes(x & 0xFF);
        }
    }
    uint32_t end = 0;
    for (unsigned i = 0; i < na; i++) {
        at[i].to = ROUND_UP(end, attr_comp(d->attr[at[i].a] & 0xFF));
        end = at[i].to + at[i].size;
    }
    const uint32_t st = d->bind_stride[b], ns = st ? ROUND_UP(end, 4u) : 0;
    uint8_t *dst;
    const uint32_t off = arena(st ? n * ns : end, &dst);
    if (off == HLE_ARENA_FULL) {
        return false;
    }
    if (recopied(from, len, src)) {
        hle_barrier_arm_copied(from, len);
    }
    for (uint32_t v = 0; v < (st ? n : 1); v++) {
        for (unsigned i = 0; i < na; i++) {
            memcpy(dst + v * ns + at[i].to, src + v * st + at[i].off, at[i].size);
        }
    }
    HLE_RUN_STATIC(bool, said, 0)
    if (!said) {
        said = true;
        hle_log("xbased-hle-pb", "vb_align: a binding of stride %u at %08x copied with its attributes aligned "
                "(stride %u)", st, from, ns);
    }
    for (unsigned i = 0; i < na; i++) {
        d->attr[at[i].a] = (d->attr[at[i].a] & 0xFFFFu) | at[i].to << 16;
    }
    d->bind_stride[b] = ns;
    d->bind_off[b] = off;
    g_pd.vb_copied++;
    return true;
}

/* A draw's vertices gathered (draw_arrays): vertex v - lo named this draw
 * (stamp == the generation), its place among them, and the places' vertices */
static uint32_t g_gat_gen, g_gat_stamp[0x10000], g_gat_vert[0x10000];
static uint16_t g_gat_place[0x10000];

/* The vertices the n indices name (lo their lowest), in the order first
 * named: g_gat_vert, each one's place in g_gat_place. Their count. */
static uint32_t gather_named(uint32_t n, uint32_t lo)
{
    if (++g_gat_gen == 0) {
        memset(g_gat_stamp, 0, sizeof(g_gat_stamp));
        g_gat_gen = 1;
    }
    uint32_t nu = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t v = g_pd.idx[i] - lo;
        if (g_gat_stamp[v] != g_gat_gen) {
            g_gat_stamp[v] = g_gat_gen;
            g_gat_place[v] = (uint16_t)nu;
            g_gat_vert[nu++] = v;
        }
    }
    return nu;
}

/* The vertex arrays the indices reach, read in place or copied to the
 * arena, the indices converted for the primitive and rebased. */
static void draw_arrays(void)
{
    uint32_t n = g_pd.nidx;
    uint32_t lo = UINT32_MAX, hi = 0;
    bool joined = false;                    /* strips joined, JOIN_SEP between them (one that waited in vain: none) */
    for (uint32_t i = 0; i < n; i++) {
        if (g_pd.idx[i] == JOIN_SEP) {
            joined = g_pd.join_n > 0;
        } else {
            lo = MIN(lo, g_pd.idx[i]);
            hi = MAX(hi, g_pd.idx[i]);
        }
    }
    /* The indices rebased fit 16 bits, 0xFFFF included: the GPU draws with
     * primitive restart only for strips joined, where 0xFFFF is the break
     * between them. Showdown: Legends of Wrestling starts its ring mat's
     * strip with index 65535 (65535 3 3 0 ...: the first triangle has no
     * area); the span of 65536 vertices was refused, no mat was drawn and
     * the wrestlers stood on air (#15). */
    if (hi - lo > (joined ? 0xFFFEu : 0xFFFFu)) {
        skip(SK_DRAW_ARRAYS_SPAN);
        return;
    }
    HleCmdDraw d;
    memset(&d, 0, sizeof(d));
    /* bindings: attributes of one stride whose data lie within one stride
     * of a binding's start share it (interleaved vertices) */
    uint32_t base[HLE_DRAW_MAX_BIND], end[HLE_DRAW_MAX_BIND];
    uint32_t order[HLE_DRAW_ATTRS], nord = 0;
    for (unsigned a = 0; a < HLE_DRAW_ATTRS; a++) {
        if ((R(NV097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * a) >> 4) & 0xF) {
            uint32_t pa = R(NV097_SET_VERTEX_DATA_ARRAY_OFFSET + 4 * a) & 0x7FFFFFFFu;
            unsigned k = nord++;
            while (k && (R(NV097_SET_VERTEX_DATA_ARRAY_OFFSET + 4 * order[k - 1]) & 0x7FFFFFFFu) > pa) {
                order[k] = order[k - 1];
                k--;
            }
            order[k] = a;
        }
    }
    for (unsigned j = 0; j < nord; j++) {
        unsigned a = order[j];
        uint32_t fmt = R(NV097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * a), stride = fmt >> 8;
        uint32_t pa = R(NV097_SET_VERTEX_DATA_ARRAY_OFFSET + 4 * a) & 0x7FFFFFFFu;
        unsigned b = 0;
        while (b < d.nbind && !(stride && d.bind_stride[b] == stride && pa - base[b] < stride)) {
            b++;
        }
        if (b == d.nbind) {
            if (d.nbind == HLE_DRAW_MAX_BIND) {
                continue;
            }
            d.nbind++;
            base[b] = pa;
            end[b] = 0;
            d.bind_stride[b] = stride;
        }
        end[b] = MAX(end[b], pa - base[b] + attr_bytes(fmt));
        d.attr[a] = (fmt & 0xFF) | b << 8 | (pa - base[b]) << 16;
        d.mesh = a ? d.mesh : pa;
    }
    /* Few indices over a long run of vertices: the vertices they name
     * gathered, not the run. World Racing draws its scenery as triangle
     * lists of a few dozen indices over 20000 and more vertices of one
     * buffer: ~650 KB copied for each, 16 GB a second, and the decoder held
     * the frame rate (20 to 45 fps on the reporters' PCs, #703). Each vertex
     * whole (a binding's attributes within its stride), none moved for
     * alignment (vb_realign), no strips joined, and not under the fog a
     * program finds left (vk/draw.c reads it by the vertex's place in the
     * run). */
    bool gat = !joined && hi - lo + 1 > 4 * n + 256 && !fogc_takes();
    for (unsigned b = 0; b < d.nbind && gat; b++) {
#ifdef XBASED_DOZEN
        const bool realign = hle_quirk(HLE_QUIRK_VB_ALIGN | HLE_QUIRK_VB_ALIGN4) && vb_misaligned(&d, b, base[b]);
#else
        const bool realign = hle_quirk(HLE_QUIRK_VB_ALIGN) && vb_misaligned(&d, b, base[b]);
#endif
        gat = !realign && end[b] <= d.bind_stride[b];
    }
    const uint32_t nu = gat ? gather_named(n, lo) : 0;
    memset(g_arr.dst, 0, sizeof(g_arr.dst));
    g_arr.lo = lo;
    for (unsigned b = 0; b < d.nbind; b++) {
        uint32_t st = d.bind_stride[b], from, len;
        if (!hle_vimm_span(base[b], st, lo, hi, end[b], hle_ram_size(), &from, &len)) {
            skip(SK_DRAW_ARRAYS_SPAN);      /* not memory, or a stride no host draws with */
            return;
        }
        vb_land(from, len);                 /* a target's newer image there lands first */
        coh_pend_wait(from, len);           /* a copy queued into it lands first */
        const uint8_t *src = hle_pa_ptr(from, len);
#ifdef XBASED_DOZEN
        if (src && hle_quirk(HLE_QUIRK_VB_ALIGN | HLE_QUIRK_VB_ALIGN4) && vb_misaligned(&d, b, base[b])) {
#else
        if (src && hle_quirk(HLE_QUIRK_VB_ALIGN) && vb_misaligned(&d, b, base[b])) {
#endif
            if (!vb_realign(&d, b, src, from, len, st ? hi - lo + 1 : 1)) {
                skip(SK_DRAW_ARRAYS_ARENA);
                return;
            }
            continue;
        }
        uint8_t *dst;
        uint32_t off = src ? arena(gat && st ? nu * st : len, &dst) : HLE_ARENA_FULL;
        if (off == HLE_ARENA_FULL) {
            skip(SK_DRAW_ARRAYS_ARENA);
            return;
        }
        if (recopied(from, len, src)) {
            hle_barrier_arm_copied(from, len);
        }
        if (gat && st) {
            for (uint32_t u = 0; u < nu; u++) {
                const uint32_t o = g_gat_vert[u] * st;
                memcpy(dst + (size_t)u * st, src + o, MIN(st, len - o));
            }
        } else {
            memcpy(dst, src, len);
            g_arr.dst[b] = dst;             /* (point_taps) */
        }
        d.bind_off[b] = off;
        g_pd.vb_copied++;
        bool pos = ((R(NV097_SET_VERTEX_DATA_ARRAY_FORMAT) >> 4) & 0xF) && ((d.attr[0] >> 8) & 0xFF) == b;
        if (!gat || !st) {
            vbrace(from, len, st, pos ? (int)(d.attr[0] >> 16) : -1, dst);
        }
    }
    uint32_t pt = g_pd.prim;
    /* One run of vertices in order, of a primitive Vulkan draws as it is
     * (quads, line loops and fans as lists are converted): a draw without
     * indices. The back end joins such strips into one draw (vk/batch.c):
     * Blinx draws its snowy town as ~17k short strips a frame, which as
     * indexed draws went to the GPU one by one at ~1.7 us each, and the
     * frame took the GPU 30 ms at 2x (26 fps). */
    if (!joined && hi - lo + 1 == n && !hle_draw_prim_converted(pt)) {
        bool seq = true;
        for (uint32_t i = 0; i < n && seq; i++) {
            seq = g_pd.idx[i] == lo + i;
        }
        if (seq) {
            d.prim = hle_draw_prim_topology(pt);
            d.count = n;
            d.ib_off = UINT32_MAX;
            g_pd.seq_draws++;
            g_arr.on = true;
            emit(&d);
            g_arr.on = false;
            return;
        }
    }
    /* indices, rebased (and quads, line loops and fans as lists converted) */
    uint32_t cnt = hle_draw_prim_count(pt, n);
    uint8_t *ib;
    uint32_t ib_off = cnt ? arena_idx(2 * cnt + 4, &ib) : HLE_ARENA_FULL;
    if (ib_off == HLE_ARENA_FULL) {
        skip(SK_DRAW_ARRAYS_ARENA2);
        return;
    }
    if (hle_draw_prim_converted(pt)) {
        for (uint32_t i = 0; i < n; i++) {
            g_pd.idx16[i] = gat ? g_gat_place[g_pd.idx[i] - lo] : (uint16_t)(g_pd.idx[i] - lo);
        }
        hle_draw_prim_indices(pt, g_pd.idx16, n, 0, (uint16_t *)ib);
    } else if (joined) {
        uint16_t *o = (uint16_t *)ib;
        for (uint32_t i = 0; i < n; i++) {
            o[i] = g_pd.idx[i] == JOIN_SEP ? 0xFFFFu : (uint16_t)(g_pd.idx[i] - lo);
        }
        d.restart = 1;
    } else if (gat) {
        uint16_t *o = (uint16_t *)ib;
        for (uint32_t i = 0; i < n; i++) {
            o[i] = g_gat_place[g_pd.idx[i] - lo];
        }
    } else {
        uint16_t *o = (uint16_t *)ib;
        for (uint32_t i = 0; i < n; i++) {
            o[i] = (uint16_t)(g_pd.idx[i] - lo);
        }
    }
    d.prim = hle_draw_prim_topology(pt);
    d.count = cnt;
    d.ib_off = ib_off;
    g_arr.on = true;
    emit(&d);
    g_arr.on = false;
}

static void draw_prim(void);
static void draw(void);

/* Strips drawn back to back (SET_BEGIN_END's end, then the next one's begin
 * with nothing between) join one draw: their indices one after another,
 * 0xFFFF between them, drawn with primitive restart (HleCmdDraw.restart),
 * the triangles each would have given. 007 Everything or Nothing draws its
 * courtyard as ~27000 strips of ~5 vertices a frame, 95% of them back to
 * back: one draw each, decoded, copied and recorded alone, it ran at 46 fps
 * uncapped on a fast PC and 14 to 21 on the reporter's laptop (#429). A
 * strip waits for the next only when the method after its end, in the push
 * buffer the guest gave already, is that begin (hle_pb_next_begin); anything
 * else draws what was joined first (hle_pbd_join_check, hle_pbd_join_flush:
 * the methods, a pass's end, a boundary, a savestate's park).
 * Lists, quads, fans and strips of quads join as well, in any order, as
 * strips of a triangle each (pb/strips.h, mix_take), and so do draws with
 * nothing between them but state sent again as it is (hle_pbd_same).
 * Dynasty Warriors 3 sends its soldiers as strips and lists by turns, 11900
 * draws a frame in a battle, 3500 joined, and fell to 30 fps on a Xeon of
 * 2.6 GHz (#384); Tomb Raider: Legend's 4000 are 1270 so. Conker: Live &
 * Reloaded has a NO_OPERATION that does nothing before a third of its. */
bool g_pbd_join_on;
uint32_t g_pbd_join_to;         /* pbdraw.h */

/* What the draws being gathered have in common, looked at once while no
 * method but theirs comes (join_reset) */
static struct {
    bool known, ok;                     /* they may join others than strips */
    bool own;                           /* no draw of theirs is flat (W_OWN) */
    bool v0w, dph;
    bool target;                        /* a stage reads what may be a target's image */
    float row[4];
    FlatPos at;
} g_mix;

static void join_reset(void)
{
    g_pd.join_pending = g_pd.join_mix = false;
    g_pd.join_n = g_pd.join_end = g_pd.join_start = g_pd.join_next = g_pd.join_seen = 0;
    g_pbd_join_on = false;
    g_pbd_join_to = 0;
    g_mix.known = false;
}

/* What was gathered, drawn: the joined ones as strips */
static void join_draw(void)
{
    const uint32_t pt = g_pd.prim;
    if (g_pd.join_mix) {
        g_pd.prim = NV2A_PRIM_TRIANGLE_STRIP;
    }
    draw();
    g_pd.prim = pt;
}

/* The draws ended so far drawn now; one being gathered goes on alone (at
 * the front of idx). */
static void join_flush_done(void)
{
    if (!g_pd.join_n) {
        return;
    }
    const uint32_t n = g_pd.nidx, start = g_pd.join_start;
    const bool keep = !g_pd.join_pending && n > start;  /* one after them: gathering, or just ended */
    g_pd.nidx = g_pd.join_end;
    join_draw();
    if (keep) {
        memmove(g_pd.idx, g_pd.idx + start, (size_t)(n - start) * sizeof(uint32_t));
        g_pd.nidx = n - start;
    } else {
        g_pd.nidx = 0;
    }
    join_reset();
}

void hle_pbd_join_flush(void)
{
    if (g_pbd_join_on) {
        join_flush_done();
    }
}

/* Method m (v) is about to be taken (pbmode.c, before its own handling):
 * unless it continues the join, what was joined is drawn first. */
void hle_pbd_join_check(uint32_t m, uint32_t v, bool kelvin)
{
    if (kelvin) {
        if (g_pd.join_pending && m == NV097_SET_BEGIN_END && v == g_pd.join_next) {
            return;                             /* the next one */
        }
        if (g_pd.in_draw && !g_pd.join_pending &&
            (m == NV097_SET_BEGIN_END || m == NV097_ARRAY_ELEMENT16 || m == NV097_ARRAY_ELEMENT32 ||
             m == NV097_DRAW_ARRAYS)) {
            return;                             /* its indices, its end */
        }
    }
    join_flush_done();
}

/* Whether the draws of the state as it is may join others than strips: not
 * where what one is, or its few corners, decide how it is drawn (points or
 * lines instead of its triangles, a corner's colour for each, a program that
 * finds the fog left, a movie's quads, a fade by the blend constant or a
 * signed blend: vk/draw.c fade_two_pass, sblend_two_pass), nor flat pictures
 * (flat2d), nor where a draw reads what the one before it drew (a stage on
 * the target). */
static bool mix_state(void)
{
    if (g_mix.known) {
        return g_mix.ok;
    }
    g_mix.known = true;
    g_mix.ok = g_mix.target = false;
    if (g_fogc.on || __atomic_load_n(&g_movies, __ATOMIC_RELAXED) ||
        R(0x038C) - 0x1B00u < 2 || R(0x0390) - 0x1B00u < 2 ||   /* SET_FRONT / BACK_POLYGON_MODE */
        R(0x037C) == 0x1D00 ||                                  /* SET_SHADE_MODE */
        R(0x0348) - 0x8001u < 4 || R(0x0350) - 0xF005u < 2) {   /* SET_BLEND_FUNC_DFACTOR, _EQUATION */
        return false;
    }
    sync_rt();
    for (unsigned s = 0; s < 4; s++) {
        const HleFmtInfo *fi = hle_fmt_info(HLE_FMT_CODE(R(NV097_SET_TEXTURE_FORMAT + 64 * s)));
        const uint32_t pa = R(NV097_SET_TEXTURE_OFFSET + 64 * s) & 0x0FFFFFFFu;
        if (!(R(NV097_SET_TEXTURE_CONTROL0 + 64 * s) & 0x40000000u) || (fi && (fi->flags & HLE_FI_DXT))) {
            continue;
        }
        for (unsigned i = 0; i < g_pd.nobjs; i++) {
            const PbObj *o = &g_pd.objs[i];
            if (pa - o->d.pa < obj_bytes(o)) {
                g_mix.target = true;
                if (o->id == g_pd.rt || o->id == g_pd.ds) {
                    return false;
                }
            }
        }
    }
    const bool ff = (R(NV097_SET_TRANSFORM_EXECUTION_MODE) & 3) != 2;
    const uint64_t prog = ff ? 0 : program();
    if (!ff && (!prog || (R(0x02A4) && fogc_left(prog)))) {     /* SET_FOG_ENABLE */
        return false;
    }
    const int from = w_from(ff, g_mix.row, &g_mix.v0w, &g_mix.dph);
    if (from == W_CONST || (from == W_ROW && !g_mix.v0w && g_mix.row[0] == 0.0f && g_mix.row[1] == 0.0f &&
                            g_mix.row[2] == 0.0f)) {
        return false;
    }
    g_mix.own = from == W_OWN || (ff && (R(0x0328) & 7));       /* (skinned: flat2d) */
    g_mix.at.fmt = R(NV097_SET_VERTEX_DATA_ARRAY_FORMAT);
    g_mix.at.nb = hle_vimm_element_bytes(g_mix.at.fmt & 0xFF);
    g_mix.at.base = (uint64_t)(R(NV097_SET_VERTEX_DATA_ARRAY_OFFSET) & 0x7FFFFFFFu);
    g_mix.ok = g_mix.own || (((g_mix.at.fmt >> 4) & 0xF) && g_mix.at.nb);
    return g_mix.ok;
}

/* The draw in idx[a, b) is a piece of a solid thing: two of its vertices
 * have each a w of its own. A flat one, a letter or a sprite facing the
 * camera, stays a draw alone, as what is made of it is decided by its own
 * corners (flat2d, vk/draw.c two_d); so does a quad or less reading a
 * target (HleCmdDraw.taps). */
static bool mix_solid(uint32_t a, uint32_t b, uint32_t prim)
{
    if (g_mix.target && hle_draw_prim_count(prim, b - a) <= 6) {
        return false;
    }
    float w0 = 0.0f, v[4];
    for (uint32_t p = a; p < b && !g_mix.own; p++) {
        if (!flat_at(&g_mix.at, p, v)) {
            return false;
        }
        const float w = w_at(g_mix.row, g_mix.dph, v);
        if (p == a) {
            w0 = w;
        } else if (w_apart(w, w0)) {
            return true;
        }
    }
    return g_mix.own;
}

#define MIX_MAX 384u        /* indices: a longer one is worth a draw of its own */

/* The draw just ended (idx from start) goes with others than strips: its
 * triangles made strips. False, and nothing done: it can't, or a strip
 * joined before it can't. */
static bool mix_take(uint32_t start)
{
    const uint32_t n = g_pd.nidx - start, room = hle_strips_room(g_pd.prim, n);
    if (!room || start + room + 2 >= g_pd.cap || (g_pd.prim != NV2A_PRIM_TRIANGLE_STRIP && n > MIX_MAX) ||
        !mix_state()) {
        return false;
    }
    for (uint32_t a = g_pd.join_seen, b; a < start; a = b + 1) {
        b = a;
        while (b < start && g_pd.idx[b] != JOIN_SEP) {
            b++;
        }
        if (b > a && !mix_solid(a, b, NV2A_PRIM_TRIANGLE_STRIP)) {
            return false;
        }
    }
    if (!mix_solid(start, g_pd.nidx, g_pd.prim)) {
        return false;
    }
    g_pd.nidx = start + hle_strips_make(g_pd.prim, g_pd.idx + start, n);
    g_pd.join_seen = g_pd.nidx;
    g_pd.join_mix = true;
    return true;
}

/* The draw gathered since its begin ended: joined to wait for the next, or
 * drawn (with the ones joined before it). nb: another begin of its primitive
 * comes next (1), none (0), or to be looked for (-1). */
static void join_end_strip(int nb)
{
    const uint32_t start = g_pd.join_start, n = g_pd.nidx, pt = g_pd.prim;
    bool can = hle_strips_kind(pt) && !g_pd.nimm && !g_pd.ninl && n > start && n + 2 < g_pd.cap &&
               (pt == NV2A_PRIM_TRIANGLE_STRIP || n - start <= MIX_MAX) && hle_back_restart_ok();
    uint32_t to = 0;
    uint32_t next = !can || !nb ? 0 : nb > 0 ? pt : hle_pb_next_begin(pt, g_pd.cload, &to);
    next = hle_strips_kind(next) ? next : 0;
    can = can && (next || g_pd.join_n);         /* (alone: drawn as it is) */
    uint32_t lo = UINT32_MAX, hi = 0;
    for (uint32_t i = start; can && i < n; i++) {
        lo = MIN(lo, g_pd.idx[i]);
        hi = MAX(hi, g_pd.idx[i]);
    }
    /* one range of vertices copied for them all: not much more than their
     * own (few of a long run: draw_arrays gathers them), and short indices.
     * A strip of few of them waits for the next all the same: those of 007
     * Everything or Nothing's courtyard share their run (5300 draws a frame
     * so, 6200 with them alone). */
    can = can && hi - lo < 0xFF00u && (pt == NV2A_PRIM_TRIANGLE_STRIP || hi - lo <= 4 * (n - start) + 256);
    if (can && g_pd.join_n) {
        lo = MIN(lo, g_pd.join_lo);
        hi = MAX(hi, g_pd.join_hi);
        can = hi - lo < 0xFF00u && hi - lo <= 4 * n + 256;
    }
    next = can ? next : 0;
    if (can && (g_pd.join_mix || pt != NV2A_PRIM_TRIANGLE_STRIP || (next && (next != pt || to))) &&
        !mix_take(start)) {
        can = pt == NV2A_PRIM_TRIANGLE_STRIP && !g_pd.join_mix;     /* strips alone: without the next */
        next = 0;
    }
    if (!can && g_pd.join_n) {
        join_flush_done();                      /* the others drawn: this one starts anew */
        if (g_pd.nidx) {
            join_end_strip(nb);
        }
        return;
    }
    if (next) {
        g_pd.join_n++;
        g_pd.join_end = g_pd.nidx;
        g_pd.join_lo = lo;
        g_pd.join_hi = hi;
        g_pd.join_next = next;
        g_pd.join_pending = true;
        g_pbd_join_on = true;
        g_pbd_join_to = to;
        return;
    }
    join_draw();
    join_reset();
}

/* The draw gathered since SET_BEGIN_END. Under SET_FRONT_POLYGON_MODE
 * GL_LINE a quad list's, strip's or polygon's outline (its sides as lines:
 * the triangles they are drawn as would show their diagonals; nxdk_pgraph_tests'
 * Line_width) */
static void draw(void)
{
    const uint32_t pt = g_pd.prim;
    if (R(0x038C) == 0x1B01u && pt >= NV2A_PRIM_QUADS && pt <= 10u) {
        g_pd.prim = pt == NV2A_PRIM_QUADS ? HLE_PT_QUADLIST_EDGES :
                    pt == 9u ? HLE_PT_QUADSTRIP_EDGES : NV2A_PRIM_LINE_LOOP;
        draw_prim();
        g_pd.prim = pt;
        return;
    }
    draw_prim();
}

static void draw_prim(void)
{
    sync_rt();
    if (!g_pd.rt && !g_pd.ds) {
        skip(SK_DRAW_NO_TARGET);
        if (g_dlog_left > 0) {
            hle_log("xbased-hle-pb", "skipped draw: no target (surface format %08x colour %08x zeta "
                    "%08x pitch %08x clip %08x %08x)", R(NV097_SET_SURFACE_FORMAT),
                    R(NV097_SET_SURFACE_COLOR_OFFSET), R(NV097_SET_SURFACE_ZETA_OFFSET),
                    R(NV097_SET_SURFACE_PITCH), R(NV097_SET_SURFACE_CLIP_HORIZONTAL),
                    R(NV097_SET_SURFACE_CLIP_VERTICAL));
        }
        return;
    }
    if (!g_pd.nidx && !g_pd.nimm && !g_pd.ninl) {
        skip(SK_DRAW_EMPTY);
        if (g_dlog_left > 0) {
            char t[160];
            int o = 0;
            for (unsigned i = 0; i < g_pd.ndm && o < (int)sizeof(t) - 12; i++) {
                o += snprintf(t + o, sizeof(t) - (size_t)o, " %04x:%04x", g_pd.dm[i] >> 16,
                              g_pd.dm[i] & 0xFFFF);
            }
            hle_log("xbased-hle-pb", "skipped draw: no vertices (prim %u, methods%s)", g_pd.prim, t);
        }
        return;
    }
    if (!g_pd.clip_empty) {
        rt_first_land(false);
    }
    hle_draw_arena_hold(true);
    uint32_t n = 0, vsize = 0;
    if (g_pd.nimm) {
        draw_imm();                         /* (its vertices were the current values) */
        n = g_pd.nimm;
    } else if (g_pd.ninl) {
        draw_inline();
        for (unsigned a = 0; a < ATTRS; a++) {
            const uint32_t fmt = R(NV097_SET_VERTEX_DATA_ARRAY_FORMAT + 4 * a);
            vsize += (fmt >> 4) & 0xF ? (attr_bytes(fmt) + 3) & ~3u : 0;
        }
        n = vsize ? g_pd.ninl * 4 / vsize : 0;
        if (n) {
            carry_latch(0, g_pd.inl + (size_t)(n - 1) * vsize / 4);
        }
    } else {
        draw_arrays();
        carry_latch(g_pd.idx[g_pd.nidx - 1], NULL);
        n = g_pd.nidx;
    }
    if ((R(NV097_SET_TRANSFORM_EXECUTION_MODE) & 3) == 2) {
        fogc_after(n, vsize);
    } else if (g_fogc.on && R(0x02A4)) {        /* SET_FOG_ENABLE */
        fogc_after_ff(n, vsize);
    }
    hle_draw_arena_hold(false);
}

/* SET_VERTEX3F / 4F, the named attributes' methods and SET_VERTEX_DATA* (vimm.c): an attribute's
 * current value; the position's last word emits a vertex in a draw. True if m was one. */
static bool vertex_data(uint32_t m, uint32_t v)
{
    bool vertex;
    carry_apply(~0u);                       /* what a draw left is the value a word changes */
    if (hle_vimm_method(m, v, g_pd.cur, &vertex) < 0) {
        return false;
    }
    g_pd.curgen++;
    if (vertex && g_pd.in_draw && g_pd.nimm < MAX_IMM) {
        memcpy(g_pd.imm + (size_t)g_pd.nimm * ATTRS * 4, g_pd.cur, sizeof(g_pd.cur));
        g_pd.nimm++;
    }
    return true;
}

static void push_index(uint32_t i)
{
    if (g_pd.in_draw && g_pd.nidx < g_pd.cap) {
        g_pd.idx[g_pd.nidx++] = i;
    }
}

/* hle_pbd_method's first part: the register, the fixed-function stage's
 * generation */
static inline void strip_reg(uint32_t m, uint32_t v)
{
#if XBASED_DIAG
    if (g_pd.in_draw && g_pd.ndm < 12) {
        g_pd.dm[g_pd.ndm++] = m << 16 | (v & 0xFFFF);
    }
#endif
    if (g_pd.r[m >> 2] != v && (g_ff_regs[m >> 8] >> ((m >> 2) & 63) & 1)) {
        g_pd.ffgen++;
    }
    g_pd.r[m >> 2] = v;
}

/* A strip begun (in a draw, nothing joined waiting): its indices (k words
 * of ARRAY_ELEMENT16, an odd last one of ARRAY_ELEMENT32), its end, whose
 * next method begins another strip of prim, and that begin; as the join's
 * check, the register shadows and hle_pbd_run / hle_pbd_method take them
 * one by one (pb/pbmode.c do_strip), without their dispatch (007
 * Everything or Nothing's courtyard: 28k strips a frame, #429). False: not
 * begun so, taken one by one. */
bool hle_pbd_strip(uint32_t prim, const uint32_t *w, uint32_t k, bool odd, uint32_t oddv)
{
    if (!g_pd.on || !g_pd.in_draw || g_pd.join_pending || !k) {
        return false;
    }
    /* the indices (their join check: a strip's own) */
    {
        const uint32_t kk = MIN(k, (g_pd.cap - g_pd.nidx) / 2);
        uint32_t *d = g_pd.idx + g_pd.nidx;
        for (uint32_t i = 0; i < kk; i++) {
            d[2 * i] = w[i] & 0xFFFF;
            d[2 * i + 1] = w[i] >> 16;
        }
        g_pd.nidx += 2 * kk;
        if (kk < k && g_pd.nidx < g_pd.cap) {
            g_pd.idx[g_pd.nidx++] = w[kk] & 0xFFFF;
        }
        g_pd.r[NV097_ARRAY_ELEMENT16 >> 2] = w[k - 1];
    }
    if (odd) {
        hle_kelvin_method(NV097_ARRAY_ELEMENT32, oddv);
        strip_reg(NV097_ARRAY_ELEMENT32, oddv);
        carry_apply(~0u);
        push_index(oddv);
    }
    /* the end */
    hle_kelvin_method(NV097_SET_BEGIN_END, 0);
    strip_reg(NV097_SET_BEGIN_END, 0);
    carry_apply(~0u);
    g_pd.in_draw = false;
    join_end_strip(1);
    /* the begin: the next of the join, or (drawn) a strip anew */
    if (g_pbd_join_on && !(g_pd.join_pending && prim == g_pd.join_next)) {
        join_flush_done();
    }
    hle_kelvin_method(NV097_SET_BEGIN_END, prim);
    strip_reg(NV097_SET_BEGIN_END, prim);
    carry_apply(~0u);
    if (prim && g_pd.join_pending && prim == g_pd.join_next) {
        g_pbd_join_to = 0;
        g_pd.idx[g_pd.nidx++] = JOIN_SEP;
        g_pd.join_start = g_pd.nidx;
        g_pd.join_pending = false;
        g_pd.in_draw = true;
        g_pd.ndm = 0;
    } else if (prim) {
        hle_pbd_join_flush();
        g_pd.in_draw = true;
        g_pd.prim = prim;
        g_pd.nidx = g_pd.nimm = g_pd.ninl = 0;
        g_pd.ndm = 0;
        join_reset();
    }
    return true;
}

void hle_pbd_run(uint32_t m, bool noninc, const uint32_t *w, uint32_t n)
{
    if (!g_pd.on) {
        return;
    }
    if (noninc && m == NV097_ARRAY_ELEMENT16) {
        /* as push_index word by word, the bounds checked once for the run
         * (one call and two tests an index were ~4% of the decoder) */
        if (g_pd.in_draw) {
            const uint32_t k = MIN(n, (g_pd.cap - g_pd.nidx) / 2);
            uint32_t *d = g_pd.idx + g_pd.nidx;
            for (uint32_t i = 0; i < k; i++) {
                d[2 * i] = w[i] & 0xFFFF;
                d[2 * i + 1] = w[i] >> 16;
            }
            g_pd.nidx += 2 * k;
            if (k < n && g_pd.nidx < g_pd.cap) {
                g_pd.idx[g_pd.nidx++] = w[k] & 0xFFFF;  /* the one that still fits */
            }
        }
        g_pd.r[m >> 2] = w[n - 1];
        return;
    }
    if (noninc && m == NV097_INLINE_ARRAY) {
        if (g_pd.in_draw) {
            uint32_t k = MIN(n, MAX_INLINE - g_pd.ninl);
            memcpy(g_pd.inl + g_pd.ninl, w, 4 * k);
            g_pd.ninl += k;
        }
        return;
    }
    /* Runs of program words and of constants (D3D's SetVertexShader and
     * SetVertexShaderConstant: 23000 and 94000 words a frame in 007
     * Everything or Nothing's courtyard, #429) taken in one pass, as
     * hle_pbd_method would word by word: the registers, the load positions,
     * the generations (bumped once for the run, only on a change) */
    if (g_pd.on && !noninc && ((m >= NV097_SET_TRANSFORM_PROGRAM && m + 4 * n <= NV097_SET_TRANSFORM_PROGRAM + 0x80) ||
                               (m >= NV097_SET_TRANSFORM_CONSTANT && m + 4 * n <= NV097_SET_TRANSFORM_CONSTANT + 0x80))) {
        const bool prog = m < NV097_SET_TRANSFORM_CONSTANT;
        bool changed = false;
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t mm = m + 4 * i, v = w[i];
            const unsigned comp = (mm >> 2) & 3;
            if (g_pd.r[mm >> 2] != v && (g_ff_regs[mm >> 8] >> ((mm >> 2) & 63) & 1)) {
                g_pd.ffgen++;
            }
            g_pd.r[mm >> 2] = v;
            if (prog) {
                if (g_pd.pload < HLE_VSH_MAX_SLOTS) {
                    g_pd.pmem[g_pd.pload][comp] = v;
                    changed = true;
                }
                g_pd.pload += comp == 3;
            } else {
                if (g_pd.cload < HLE_VSH_CONSTANTS && g_pd.consts[g_pd.cload][comp] != v) {
                    g_pd.consts[g_pd.cload][comp] = v;
                    changed = true;
                }
                g_pd.cload += comp == 3;
            }
        }
        if (changed && prog) {
            g_pd.pgen++;
        } else if (changed) {
            g_pd.cgen++;
        }
        return;
    }
    for (uint32_t i = 0; i < n; i++) {
        hle_pbd_method(noninc ? m : m + 4 * i, w[i]);
    }
}

/* The fixed-function transform state the NV2A keeps in the programs' constant
 * memory (xemu's NV_IGRAPH_XF_XFCTX rows): composite matrix 0-3, projection
 * 4-7, model-view n 8 + 8n, its inverse 12 + 8n, texgen planes 0x40 + 8t,
 * texture matrix 0x44 + 8t, eye position 0x38, fog plane 0x39. A program
 * reads them there: Wreckless's world draws take their transform from the
 * model-view slots its SetTransform loads, and with them zero (only the
 * fixed-function state had them) the world was not drawn. The constant slot
 * of method m, or -1. */
static int xf_slot(uint32_t m, unsigned *comp)
{
    uint32_t base, row0;
    if (m >= 0x0440 && m < 0x0480) {            /* SET_PROJECTION_MATRIX */
        base = 0x0440, row0 = 0x04;
    } else if (m >= 0x0480 && m < 0x0680) {     /* SET_(INVERSE_)MODEL_VIEW_MATRIX */
        const uint32_t i = (m - 0x0480) >> 2, mat = (i >> 4) & 3, inv = i >> 6;
        *comp = i & 3;
        return (int)(0x08 + 4 * inv + 8 * mat + ((i >> 2) & 3));
    } else if (m >= 0x0680 && m < 0x06C0) {     /* SET_COMPOSITE_MATRIX */
        base = 0x0680, row0 = 0x00;
    } else if (m >= 0x06C0 && m < 0x07C0) {     /* SET_TEXTURE_MATRIX */
        const uint32_t i = (m - 0x06C0) >> 2;
        *comp = i & 3;
        return (int)(0x44 + 8 * (i >> 4) + ((i >> 2) & 3));
    } else if (m >= 0x0840 && m < 0x0940) {     /* SET_TEXGEN_PLANE_S/T/R/Q */
        const uint32_t i = (m - 0x0840) >> 2;
        *comp = i & 3;
        return (int)(0x40 + 8 * (i >> 4) + ((i >> 2) & 3));
    } else if (m >= 0x09D0 && m < 0x09E0) {     /* SET_FOG_PLANE */
        base = 0x09D0, row0 = 0x39;
    } else if (m >= 0x0A50 && m < 0x0A60) {     /* SET_EYE_POSITION */
        base = 0x0A50, row0 = 0x38;
    } else {
        return -1;
    }
    const uint32_t i = (m - base) >> 2;
    *comp = i & 3;
    return (int)(row0 + (i >> 2));
}

/* LAUNCH_TRANSFORM_PROGRAM: one run of the program at slot start, v0 the
 * last SET_TRANSFORM_DATA, its writes going to the constants (D3D's vertex
 * state shaders, RunVertexStateShader), on the CPU as xemu does. Wreckless
 * builds each object's transform so; ignored, its world drew nothing. */
static void launch_state_program(uint32_t start)
{
    /* (kept from run to run on purpose: an entry is found by its words'
     * hash, so one an earlier run parsed is the same program) */
    static struct {
        Nv2aVshProgram prog;
        uint64_t hash;                  /* its slots' (the program memory changes as the title
                                           switches programs, the state programs stay) */
        bool parsed, ok;
    } cache[HLE_VSH_MAX_SLOTS];
    if (start >= HLE_VSH_MAX_SLOTS) {
        return;
    }
    uint32_t n = 0;
    while (start + n < HLE_VSH_MAX_SLOTS && !(g_pd.pmem[start + n++][3] & 1)) {
    }
    const uint64_t h = XXH3_64bits(g_pd.pmem[start], 16 * n);
    typeof(cache[0]) *c = &cache[start];
    if (!c->parsed || c->hash != h) {
        if (c->ok) {
            nv2a_vsh_program_destroy(&c->prog);
        }
        c->ok = vsh_cpu_parse(&c->prog, g_pd.pmem[start], n);
        c->parsed = true;
        c->hash = h;
        if (!c->ok) {
            HLE_RUN_STATIC(unsigned, logged, 0)
            if (logged++ < 4) {
                hle_log("xbased-hle-pb", "state program at %u: not a program it can run", start);
            }
            return;
        }
    }
    HLE_RUN_ARRAY(float, kp, [(HLE_VSH_CONSTANTS + 2 * VSH_PAD) * 4])
    float *const k = kp + 4 * VSH_PAD;
    memcpy(k, g_pd.consts, sizeof(g_pd.consts));
    /* the library's state for these has room for r0..r10, r11 falling past
     * them onto A0: NBA Jam's shadow program keeps its camera's last row in
     * r11, and the ARL after it wrote over half of it. The full state, r0..r11. */
    HLE_RUN_STATIC(Nv2aVshCPUFullExecutionState, es, {0})
    Nv2aVshExecutionState st = nv2a_vsh_emu_initialize_full_execution_state(&es);
    st.context_regs = k;
    memcpy(es.input_regs, g_pd.xdata, sizeof(g_pd.xdata));
    bool wrote[HLE_VSH_CONSTANTS] = { false };
    vsh_cpu_run(&st, &c->prog, wrote);
    for (unsigned i = 0; i < HLE_VSH_CONSTANTS; i++) {
        if (wrote[i] && memcmp(g_pd.consts[i], &k[4 * i], 16)) {
            memcpy(g_pd.consts[i], &k[4 * i], 16);
            g_pd.cgen++;
        }
    }
}

/* The methods hle_pbd_method does more for than keep (by method / 4): vertex
 * data, program and constants and their load points, the viewport, the
 * fixed-function transform state (xf_slot), state programs, the draws, the
 * targets and clears, the swap. The rest (most of a frame's state) is stored and done
 * with, past none of the ranges and switches below. */
static const bool k_pbd_acts[2048] = {
    [0x0440 / 4 ... 0x07BC / 4] = true,         /* xf_slot's matrices */
    [0x0840 / 4 ... 0x093C / 4] = true,
    [0x09D0 / 4 ... 0x09DC / 4] = true,
    [0x0A50 / 4 ... 0x0A5C / 4] = true,
    [NV097_SET_VERTEX3F / 4 ... (NV097_SET_VERTEX4F + 12) / 4] = true,
    [NV097_SET_NORMAL3F / 4 ... (NV097_SET_WEIGHT4F + 12) / 4] = true,
    [NV097_SET_VERTEX_DATA2F_M / 4 ... (NV097_SET_VERTEX_DATA4F_M + 16 * ATTRS - 4) / 4] = true,
    [NV097_SET_TRANSFORM_PROGRAM / 4 ... (NV097_SET_TRANSFORM_PROGRAM + 0x7C) / 4] = true,
    [NV097_SET_TRANSFORM_CONSTANT / 4 ... (NV097_SET_TRANSFORM_CONSTANT + 0x7C) / 4] = true,
    [NV097_SET_VIEWPORT_OFFSET / 4 ... (NV097_SET_VIEWPORT_OFFSET + 12) / 4] = true,
    [NV097_SET_VIEWPORT_SCALE / 4 ... (NV097_SET_VIEWPORT_SCALE + 12) / 4] = true,
    [NV097_SET_TRANSFORM_PROGRAM_LOAD / 4] = true,
    [NV097_SET_TRANSFORM_CONSTANT_LOAD / 4] = true,
    [NV097_SET_TRANSFORM_DATA / 4 ... NV097_LAUNCH_TRANSFORM_PROGRAM / 4] = true,
    [NV097_SET_ZPASS_PIXEL_COUNT_ENABLE / 4] = true,
    [NV097_SET_BEGIN_END / 4] = true,
    [NV097_ARRAY_ELEMENT16 / 4] = true,
    [NV097_ARRAY_ELEMENT32 / 4] = true,
    [NV097_DRAW_ARRAYS / 4] = true,
    [NV097_INLINE_ARRAY / 4] = true,
    [NV097_SET_WINDOW_CLIP_HORIZONTAL / 4 ... (NV097_SET_WINDOW_CLIP_HORIZONTAL + 0x3C) / 4] = true,
    [NV097_SET_SURFACE_CLIP_HORIZONTAL / 4 ... NV097_SET_SURFACE_ZETA_OFFSET / 4] = true,
    [NV097_SET_CONTROL0 / 4] = true,
    [NV097_SET_WINDOW_CLIP_TYPE / 4] = true,
    [NV097_CLEAR_SURFACE / 4] = true,
    [NV097_FLIP_INCREMENT_WRITE / 4] = true,
};

bool hle_pbd_same(uint32_t m, uint32_t v, uint32_t *cload)
{
    const uint32_t i = (m & 0x1FFC) >> 2;
    unsigned comp = i & 3;
    int slot;
    if (!k_pbd_acts[i]) {
        return g_pd.r[i] == v;
    }
    if (m == NV097_SET_TRANSFORM_CONSTANT_LOAD) {
        *cload = v;                             /* (no draw reads it) */
        return true;
    }
    if (m - NV097_SET_TRANSFORM_CONSTANT < 0x80) {
        slot = *cload < HLE_VSH_CONSTANTS ? (int)*cload : -1;
        *cload += comp == 3;
        return slot >= 0 && g_pd.consts[slot][comp] == v;
    }
    slot = m - NV097_SET_VIEWPORT_OFFSET < 16 ? VPOFF : m - NV097_SET_VIEWPORT_SCALE < 16 ? VPSCL : xf_slot(m, &comp);
    return slot >= 0 && g_pd.consts[slot][comp] == v && g_pd.r[i] == v;
}

void hle_pbd_method(uint32_t m, uint32_t v)
{
    if (!g_pd.on || m >= 0x2000) {
        return;
    }
#if XBASED_DIAG
    if (g_pd.in_draw && g_pd.ndm < 12) {     /* debug: what an empty draw held */
        g_pd.dm[g_pd.ndm++] = m << 16 | (v & 0xFFFF);
    }
#endif
    if (g_pd.r[m >> 2] != v && (g_ff_regs[m >> 8] >> ((m >> 2) & 63) & 1)) {
        g_pd.ffgen++;                       /* (D3D sends matrices again unchanged) */
    }
    g_pd.r[m >> 2] = v;
    if (!k_pbd_acts[m >> 2]) {
        return;
    }
    if (vertex_data(m, v)) {
        return;
    }
    if (m >= NV097_SET_TRANSFORM_PROGRAM && m < NV097_SET_TRANSFORM_PROGRAM + 0x80) {
        unsigned comp = (m >> 2) & 3;
        if (g_pd.pload < HLE_VSH_MAX_SLOTS) {
            g_pd.pmem[g_pd.pload][comp] = v;
            g_pd.pgen++;
        }
        g_pd.pload += comp == 3;
        return;
    }
    if (m >= NV097_SET_TRANSFORM_CONSTANT && m < NV097_SET_TRANSFORM_CONSTANT + 0x80) {
        unsigned comp = (m >> 2) & 3;
        if (g_pd.cload < HLE_VSH_CONSTANTS && g_pd.consts[g_pd.cload][comp] != v) {
            /* (only a change: D3D sends them again unchanged, and the
             * draw's block could serve the next one too) */
            g_pd.consts[g_pd.cload][comp] = v;
            g_pd.cgen++;
        }
        g_pd.cload += comp == 3;
        return;
    }
    if (m >= NV097_SET_VIEWPORT_OFFSET && m < NV097_SET_VIEWPORT_OFFSET + 16) {
        if (g_pd.consts[VPOFF][(m >> 2) & 3] != v) {
            g_pd.consts[VPOFF][(m >> 2) & 3] = v;
            g_pd.cgen++;
        }
        return;
    }
    if (m < 0x0A60) {
        unsigned comp;
        const int slot = xf_slot(m, &comp);
        if (slot >= 0) {
            if (g_pd.consts[slot][comp] != v) {
                g_pd.consts[slot][comp] = v;
                g_pd.cgen++;
            }
            return;
        }
    }
    if (m >= NV097_SET_VIEWPORT_SCALE && m < NV097_SET_VIEWPORT_SCALE + 16) {
        if (g_pd.consts[VPSCL][(m >> 2) & 3] != v) {
            g_pd.consts[VPSCL][(m >> 2) & 3] = v;
            g_pd.cgen++;
        }
        return;
    }
    switch (m) {
    case NV097_SET_TRANSFORM_PROGRAM_LOAD:
        g_pd.pload = v;
        break;
    case NV097_SET_TRANSFORM_CONSTANT_LOAD:
        g_pd.cload = v;
        break;
    case NV097_SET_TRANSFORM_DATA:
    case NV097_SET_TRANSFORM_DATA + 4:
    case NV097_SET_TRANSFORM_DATA + 8:
    case NV097_SET_TRANSFORM_DATA + 12:
        g_pd.xdata[(m >> 2) & 3] = v;
        break;
    case NV097_LAUNCH_TRANSFORM_PROGRAM:
        launch_state_program(v);
        break;
    case NV097_SET_ZPASS_PIXEL_COUNT_ENABLE:
        if (v & 1) {
            vis_begin();
        }
        break;
    case NV097_SET_BEGIN_END:
        if (v && g_pd.join_pending && v == g_pd.join_next) {
            /* the next one of a join: after the ones ended */
            g_pbd_join_to = 0;
            g_pd.prim = v;
            g_pd.idx[g_pd.nidx++] = JOIN_SEP;
            g_pd.join_start = g_pd.nidx;
            g_pd.join_pending = false;
            g_pd.in_draw = true;
            g_pd.ndm = 0;
        } else if (v && g_pd.in_draw && v == g_pd.prim) {
            /* A begin of the primitive begun, with no end since: the
             * primitive goes on, its next vertices completing the triangle
             * the last ones began. Push buffers send a long mesh so, a begin
             * before each packet of indices and one end after the last:
             * Evil Dead: A Fistful of Boomstick's precompiled ones a begin
             * every 2047 words (#449), Jedi Knight: Jedi Academy's 511
             * words (1022 indices). Drawn as meshes of their own, a list's
             * second part started mid-triangle: its triangles joined the
             * wrong vertices, shards across the characters' clothes and
             * faces (#822). */
        } else if (v) {
            /* A begin of another primitive with no end since the last one:
             * what was begun is drawn first, as its end would. */
            if (g_pd.in_draw && (g_pd.nidx || g_pd.nimm || g_pd.ninl)) {
                HLE_RUN_STATIC(unsigned, s_told, 0)
                if (s_told++ < 4) {
                    hle_log("xbased-hle-pb", "a begin with no end before it: the %u indices begun drawn first "
                            "(first 4 logged)", g_pd.nidx);
                }
                g_pd.in_draw = false;
                join_end_strip(0);
            }
            hle_pbd_join_flush();
            g_pd.in_draw = true;
            g_pd.prim = v;
            g_pd.nidx = g_pd.nimm = g_pd.ninl = 0;
            g_pd.ndm = 0;
            join_reset();
        } else if (g_pd.in_draw) {
            g_pd.in_draw = false;
            join_end_strip(-1);
        }
        break;
    case NV097_ARRAY_ELEMENT16:
        push_index(v & 0xFFFF);
        push_index(v >> 16);
        break;
    case NV097_ARRAY_ELEMENT32:
        push_index(v);
        break;
    case NV097_DRAW_ARRAYS: {
        uint32_t first = v & 0x00FFFFFFu, count = (v >> 24) + 1;
        for (uint32_t i = 0; i < count; i++) {
            push_index(first + i);
        }
        break;
    }
    case NV097_INLINE_ARRAY:
        if (g_pd.in_draw && g_pd.ninl < MAX_INLINE) {
            g_pd.inl[g_pd.ninl++] = v;
        }
        break;
    default:
        break;
    }
    if (m - NV097_SET_WINDOW_CLIP_HORIZONTAL < 0x40) {
        g_pd.rt_dirty = true;               /* the window clip's rectangles */
    }
    switch (m) {
    case NV097_SET_SURFACE_COLOR_OFFSET:
        g_pd.rt_named = true;
        g_pd.rt_dirty = true;
        break;
    case NV097_SET_SURFACE_CLIP_HORIZONTAL:
    case NV097_SET_SURFACE_CLIP_VERTICAL:
    case NV097_SET_SURFACE_FORMAT:
    case NV097_SET_SURFACE_PITCH:
    case NV097_SET_SURFACE_ZETA_OFFSET:
    case NV097_SET_CONTROL0:
        g_pd.rt_dirty = true;
        break;
    case NV097_SET_WINDOW_CLIP_TYPE:
        g_pd.rt_dirty = true;
        break;
    case NV097_CLEAR_SURFACE:
        clear(v);
        break;
    case NV097_FLIP_INCREMENT_WRITE:
        swap();
        break;
    default:
        break;
    }
}

/* ---- render targets' memory against their images (coh_*) ----
 * The NV2A draws into memory; here a colour target's draws land in its
 * image, and its memory keeps what it held. A target knows when the two
 * last matched (synced, a written value) and how its memory was then
 * (CohSnap: the writes reported to its pages, mem/barrier.c). Every writer
 * of guest memory reports its writes (the guest's first-write faults, the
 * host's and the devices', the decoder's copies, the landings below), so
 * its memory is newer than its image once those counts moved (on a page it
 * shares, its own bytes there changed: coh_mem_newer), and its image newer
 * once it was drawn into since (written > synced).
 *
 * Image newer: the target's memory is guarded (mem/barrier.c
 * hle_barrier_guard): a swizzled target's, a linear one's that the front
 * buffer's path and the writeback at its unbind (small, or the CPU's) don't
 * keep. The guest's first access to its bytes has its image land there
 * first: asked for on the guest's thread (coh_fill), at the decoder's next
 * method or pass (coh_serve), a readback whose texels the timeline swizzles
 * (a linear target's rows: copies) into memory when the GPU reaches its
 * value (coh_land, vk/timeline.c), the guest waiting for that value alone
 * and the decoder for nothing. The guest's own bytes on a page a target
 * shares are reached for it through the host's view (native/hle/dirty.c),
 * the page kept closed. A target the guest reads (learned) lands at each
 * fence once drawn into (hle_pbd_fence: the data is there before the guest
 * looks), till COH_UNREAD of its landings in a row go untaken. Fable draws
 * its hero's head and skin into a 256 x 256 R5G6B5 target as the hero
 * loads, a dozen layered composites in a row without leaving it, and
 * compresses that memory into the DXT1 textures the model wears after
 * each: from memory the GPU never wrote, the face and arms were black after
 * a boot, or the noise of an older image there.
 *
 * Memory newer: textures over it read the memory (texture()), a draw into
 * the target has it uploaded first (coh_first_write). The 2D engine's copies
 * are memory's (hle_pbd_copy_begin): one that reads a target whose image is
 * newer waits on the timeline behind that target's landing, its destination
 * closed to the guest till it lands; the decoder goes on. Morrowind copies
 * its inventory's character out of its target (cleared red) as bytes, keys
 * the red out on the CPU and copies it back: from the stale memory, the
 * character was on red with a black band over its head. */
#define COH_SLOTS 64
#define COH_PENDS 32
#define COH_UNREAD 4

typedef struct CohLand {
    int state;                          /* 0 free, 1 asked for, 2 landed or dropped (atomic) */
    uint32_t gen;                       /* g_coh.gen when asked for: a restore's leftovers ignored */
    uint32_t id, pa, len;
    uint64_t v;                         /* its value */
    uint64_t written;
    bool linear, landed;
    CohSnap snap;                       /* the memory as it landed (g_land_pages: each page's count) */
} CohLand;
static CohPages g_obj_pages[MAX_ALL_OBJS], g_land_pages[COH_SLOTS], g_look_pages;
static struct {
    CohLand l[COH_SLOTS];
    uint32_t gen;
    unsigned done;                      /* slots landed, not taken in (atomic) */
    struct { uint32_t lo, hi, slo, shi; uint64_t v; } pend[COH_PENDS]; /* copies queued: into, from */
    unsigned npend;
    unsigned wants;                     /* learned targets drawn into since their landing */
    uint64_t lands, copies, waits;      /* landings asked for, copies queued, decoder waits */
    bool store_ask;                     /* coh_land for the guest's store into the target's
                                           memory (coh_serve): its bytes on hot edge pages
                                           stay (vk/timeline.c land_edges) */
    uint32_t over_pa, over_len;         /* coh_land for a new target over it (coh_land_over):
                                           those but the new one's stay too */
    bool exact;                         /* coh_land for the guest's CPU: the image's pixels as
                                           they are (hle_surf_down) */
} g_coh;

/* A colour target the coherence keeps: its bytes in memory */
static bool coh_len(const PbObj *o, uint32_t *len)
{
    const HleFmtInfo *fi = o->id && !o->owner && !o->d.parent ? hle_fmt_info(o->d.xfmt) : NULL;
    if (!fi || (fi->flags & (HLE_FI_DEPTH | HLE_FI_DXT)) || fi->bpp < 8) {
        return false;
    }
    *len = o->d.pitch ? o->d.pitch * o->d.h : o->d.w * o->d.h * (fi->bpp / 8);
    return *len != 0;
}

/* ... and one it keeps, guarded while its image is newer: a swizzled one, a
 * linear one but a frame buffer (the front buffer's path), a small one or
 * one the CPU used before it was kept (written back at each unbind, the CPU's
 * writes uploaded by rt_cpu_sync) */
static bool coh_display(const PbObj *o)
{
    return o->display && g_coh_shows - o->shown_seq <= COH_SHOWN_RECENT;
}

static bool coh_managed(const PbObj *o, uint32_t *len)
{
    return coh_len(o, len) && !coh_display(o) && (!o->d.pitch || (*len > WRITEBACK_MAX && !o->cpu_used));
}

/* Any thread: [pa, pa + len) as it is now (CohSnap, its pages' counts in p) */
static void coh_snap_take(uint32_t pa, uint32_t len, CohSnap *s, CohPages *p)
{
    const uint32_t end = pa + len, p0 = pa & ~4095u, pl = (end - 1) & ~4095u, n = ((pl - p0) >> 12) + 1;
    if (p->cap < n) {
        p->n = g_renew(uint32_t, p->n, n);
        p->cap = n;
    }
    s->sum = hle_mem_wseq_sum(pa, len, &s->w0, &s->wl, p->n);
    s->bsum = hle_mem_wseq_blocks(pa, len);
    s->h0 = (pa & 4095) || (p0 == pl && (end & 4095)) ? span_hash(pa, MIN(end, p0 + 4096) - pa) : 0;
    s->hl = pl != p0 && (end & 4095) ? span_hash(pl, end - pl) : 0;
    s->valid = true;
}

/* A target's snapshot (coh_snap_take): its memory as it is now */
static void coh_snap(PbObj *o, uint32_t len)
{
    coh_snap_take(o->d.pa, len, &o->snap, &g_obj_pages[o - g_pd.objs]);
    o->mn_epoch = 0;
}

static void coh_pages_swap(CohPages *a, CohPages *b)
{
    const CohPages t = *a;
    *a = *b;
    *b = t;
}

/* An object moved to another slot (owners_release): its snapshot's pages'
 * counts go with it. Left behind, the snapshot, still valid, was compared
 * with those of the object that had the slot before: other memory's, of
 * another length, or none at all when that was a cube's or mipmaps' own
 * image, which never has any. Project Gotham Racing 2 fills the table and
 * ended with an access violation as a race loaded (#908). */
static void coh_pages_moved(const PbObj *from, const PbObj *to)
{
    coh_pages_swap(&g_obj_pages[from - g_pd.objs], &g_obj_pages[to - g_pd.objs]);
}

/* The landings done (coh_landed), taken in: their targets' memory matched
 * their images as of the written they landed */
static void coh_adopt(void)
{
    if (!__atomic_load_n(&g_coh.done, __ATOMIC_ACQUIRE)) {
        return;
    }
    for (unsigned i = 0; i < COH_SLOTS; i++) {
        CohLand *l = &g_coh.l[i];
        if (__atomic_load_n(&l->state, __ATOMIC_ACQUIRE) != 2) {
            continue;
        }
        PbObj *o = obj_of(l->id);
        if (o && l->landed && o->d.pa == l->pa && l->written > o->synced) {
            o->synced = l->written;
            o->snap = l->snap;
            coh_pages_swap(&g_obj_pages[o - g_pd.objs], &g_land_pages[i]);
            o->mn_epoch = 0;
        }
        for (unsigned j = 0; j < g_pd.nobjs; j++) {
            PbObj *y = &g_pd.objs[j];
            uint32_t yl;
            if (y->absorb_v && y->absorb_v == l->v) {
                y->absorb_v = 0;
                if (l->landed && coh_managed(y, &yl)) {
                    coh_snap(y, yl);
                }
            }
        }
        __atomic_sub_fetch(&g_coh.done, 1, __ATOMIC_ACQ_REL);
        __atomic_store_n(&l->state, 0, __ATOMIC_RELEASE);
    }
}

/* Whether o's memory is newer than its image (the memory is what the NV2A
 * holds), as of the write counts' epoch it was last judged in. Only a target
 * the coherence keeps; never drawn into, its memory is all there is; its
 * landing in flight, the memory is its image's (that landing's counts are
 * taken in with it, coh_adopt). Its blocks' counts unmoved, nothing of it
 * was written. Its edge pages' counts move with a neighbour's writes too:
 * then its own bytes there tell, against their hashes when it synced (once
 * a count); the neighbour's are taken in once a frame, those pages tracked
 * again (a written page tracks no stores till then, its own bytes' among
 * them). */
static bool coh_mem_newer(PbObj *o)
{
    uint32_t len;
    if (!coh_managed(o, &len)) {
        return false;                       /* the old paths' (rt_cpu_sync, writeback) */
    }
    /* (completed first: a landing done after it is in flight below, one
     * done before it is taken in here) */
    const uint64_t done = hle_tl_completed();
    coh_adopt();
    if (o->mem_pend) {
        if (o->mem_pend > done) {
            return true;                    /* a copy into it lands later */
        }
        o->mem_pend = 0;                    /* landed */
    }
    /* A copy into its memory after its last draw: the memory is the newer
     * however the counts read. Its bytes outside the copy landed before it
     * (hle_pbd_copy_begin). The counts alone let it go: an older image
     * landing over the same memory had its counts taken in with the copy's
     * (coh_adopt), and the image landed over the copy. Wallace & Gromit
     * moves its lawn's vertices with copies over the memory where its 160 x
     * 120 target had been drawn the frame before: that image landed when the
     * vertices were read, and the lawn was a white sheet (#768). */
    if (o->copied_w && o->copied_w == o->written) {
        return true;
    }
    if (!o->written) {
        return true;
    }
    if (!o->snap.valid || o->land_last > done || o->absorb_v) {
        return false;                       /* (absorb_v: an older image's landing in flight over it) */
    }
    const uint32_t ep = hle_mem_write_epoch() + 1;      /* (0: not judged) */
    if (o->mn_epoch == ep) {
        return o->mn;
    }
    o->mn_epoch = ep;
    const uint64_t bsum = hle_mem_wseq_blocks(o->d.pa, len);
    if (bsum == o->snap.bsum) {
        o->mn = false;
        return false;
    }
    uint32_t w0, wl;
    const uint64_t sum = hle_mem_wseq_sum(o->d.pa, len, &w0, &wl, NULL);
    const uint32_t end = o->d.pa + len, p0 = o->d.pa & ~4095u, pl = (end - 1) & ~4095u;
    const bool e0 = (o->d.pa & 4095) || (p0 == pl && (end & 4095)), el = pl != p0 && (end & 4095);
    const bool m0 = e0 && w0 != o->snap.w0, ml = el && wl != o->snap.wl;
    /* its own bytes hashed at a new count, while the page is written open
     * (its stores there not counted), and before the counts are taken in */
    const bool due = o->absorb_swap != g_pd.swaps;
    const bool h0 = m0 && (w0 != o->vw0 || due || hle_host_mem_open(p0));
    const bool hl = ml && (wl != o->vwl || due || hle_host_mem_open(pl));
    const uint64_t in = sum - (e0 ? w0 : 0) - (el ? wl : 0);
    const uint64_t was = o->snap.sum - (e0 ? o->snap.w0 : 0) - (el ? o->snap.wl : 0);
    const bool newer = in != was ||
                       (h0 && span_hash(o->d.pa, MIN(end, p0 + 4096) - o->d.pa) != o->snap.h0) ||
                       (hl && span_hash(pl, end - pl) != o->snap.hl);
    if (!newer) {
        o->vw0 = h0 ? w0 : o->vw0;
        o->vwl = hl ? wl : o->vwl;
        const bool absorb = (m0 || ml) && due;
        if (absorb) {
            o->absorb_swap = g_pd.swaps;
            o->snap.sum = sum;
            o->snap.w0 = w0;
            o->snap.wl = wl;
            if (m0) {
                hle_host_mem_rearm(p0, 4096);
            }
            if (ml) {
                hle_host_mem_rearm(pl, 4096);
            }
        }
        if (!(m0 || ml) || absorb) {
            o->snap.bsum = bsum;            /* (the next look, coarse again) */
        }
    }
    o->mn = newer;
    return newer;
}

/* Timeline (the thread that lands it, vk/timeline.c): landing token done */
static void coh_landed(uint32_t token, bool landed)
{
    CohLand *l = &g_coh.l[token % COH_SLOTS];
    if (l->gen != token / COH_SLOTS || __atomic_load_n(&l->state, __ATOMIC_ACQUIRE) != 1) {
        return;
    }
    if (landed && l->linear) {
        hle_mem_mark_landed(l->pa, l->len);     /* the rows it wrote, counted */
    }
    if (landed) {
        coh_snap_take(l->pa, l->len, &l->snap, &g_land_pages[token % COH_SLOTS]);
        hle_host_mem_rearm(l->pa, l->len);      /* the guest's stores from now on are seen */
    }
    l->landed = landed;
    __atomic_add_fetch(&g_coh.done, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&l->state, 2, __ATOMIC_RELEASE);
}

/* The decoder waits for v (a landing, a queued copy, a writeback): the
 * open submission sent first if v is its */
static void coh_wait(uint64_t v)
{
    if (!v) {
        return;
    }
    if (v > hle_fe_last_value()) {
        kick();
    }
    g_coh.waits++;
    hle_tl_wait(v);
}

/*
 * A frame shown (its swap, or a display start for a title that flips without
 * one) and its submission sent: the GPU's work for the frame before is
 * waited for, the decoder (so the push buffer's GET, and the guest) at most
 * a frame ahead of what the GPU has drawn. On the console the push buffer
 * holds two swaps at most and a third waits until the GPU has handled one
 * (the XDK's Swap: BlockOnFence): the CPU never more than a few frames ahead
 * of the pictures drawn. The decoder takes a frame at once, and the GPU of
 * the PC fell behind it by as many frames as the upload arena held, more
 * since a frame takes less of it (#429): Riddick keeps the visibility tests
 * it waits on in a table, and on a GTX 1050 at 2x or an RX 580 at 1x more
 * were waiting than it holds a few seconds into a new game, the next test's
 * index read past it and the title stopped on its write (#435; at 8x here
 * every run of nine, with the arena at 32 MiB one of two, none of three
 * since). A GPU keeping up has the frame before long done: no wait.
 */
static void frame_behind(uint64_t value)
{
    const uint64_t prev = g_pd.swap_value;
    g_pd.swap_value = value;
    if (prev && prev <= hle_fe_last_value() && hle_tl_completed() < prev) {
        hle_tl_wait(prev);
    }
}

/* A free landing slot, the oldest landing in flight waited for if none
 * (-1: none came free) */
static int coh_slot(void)
{
    for (int tries = 0; tries < 2; tries++) {
        coh_adopt();
        uint64_t oldest = UINT64_MAX;
        for (unsigned i = 0; i < COH_SLOTS; i++) {
            const int s = __atomic_load_n(&g_coh.l[i].state, __ATOMIC_ACQUIRE);
            if (!s) {
                return (int)i;
            }
            if (s == 1) {
                oldest = MIN(oldest, g_coh.l[i].v);
            }
        }
        if (oldest == UINT64_MAX) {
            break;
        }
        g_coh.waits++;
        hle_tl_wait(oldest);
    }
    return -1;
}

/* o's image into its memory when the GPU reaches the value returned (0:
 * nothing newer to land, or it can't be): its readback, the landing queued
 * on the timeline, its guard and the first write to its pages (an
 * overlapped read into them too) waiting for it. With the landings' room
 * full (slots, the timeline's queue, the landing buffer), the older ones
 * land first. */
static uint64_t coh_land(PbObj *o)
{
    uint32_t len;
    if (!g_pd.device || !coh_managed(o, &len) || o->written <= o->synced) {
        return 0;
    }
    if (o->land_v && o->land_w == o->written) {
        return o->land_v;                   /* asked for already */
    }
    if (coh_mem_newer(o)) {
        return 0;                           /* its memory is the newer */
    }
    if (obj_freed(o) || o->rows_anew) {
        return 0;                           /* its memory is the title's no longer, or a new block's */
    }
    for (int tries = 0; !hle_tl_land_room(2) && tries < 4; tries++) {
        const uint64_t ov = tries < 3 ? hle_tl_land_oldest() : 0;
        coh_wait(ov ? ov : hle_fe_last_value() + 1);
    }
    const int k = coh_slot();
    const HleFmtInfo *fi = hle_fmt_info(o->d.xfmt);
    /* the rows its memory has: a linear target's own; a swizzled one's last
     * drawn or cleared through a linear view of it (object_view) as that
     * view's, one that fills the pitch (the same bytes), as the NV2A writes
     * a surface by the format it is bound with. Fable draws each piece of
     * the hero's look (hair, skin) into a 256 x 256 linear target, reads it
     * back and compresses it into its cache; the swizzled target of that
     * size an effect had left at that memory took the draws, landed in its
     * order, and the hair the cache gave close up was streaks (#380). */
    const uint32_t lpitch = o->d.pitch ? o->d.pitch :
                            o->mem_pitch && fi && o->mem_pitch == o->d.w * (fi->bpp / 8) &&
                            o->mem_pitch * o->d.h == len ? o->mem_pitch : 0;
    uint32_t fb = k < 0 ? 0 : lpitch ? hle_res_rb_fb(len) : hle_res_land_alloc(len);
    for (int tries = 0; k >= 0 && !fb && tries < 2; tries++) {
        /* the landing buffer full: the oldest landing's space first, else all */
        const uint64_t ov = tries ? 0 : hle_tl_land_oldest();
        coh_wait(ov ? ov : hle_fe_last_value() + 1);
        fb = lpitch ? hle_res_rb_fb(len) : hle_res_land_alloc(len);
    }
    if (k < 0 || !fb) {
        HLE_RUN_STATIC(unsigned, s_logged, 0)
        if (s_logged++ < 8) {
            hle_log("xbased-hle-pb", "target %u (%08x): no room to land its image (%s)", o->id, o->d.pa,
                    k < 0 ? "landings" : "landing buffer");
        }
        return 0;
    }
    CohLand *l = &g_coh.l[k];
    const uint32_t token = g_coh.gen * COH_SLOTS + (uint32_t)k;
    l->gen = g_coh.gen;
    l->id = o->id;
    l->pa = o->d.pa;
    l->len = len;
    l->written = o->written;
    l->linear = lpitch != 0;
    l->landed = false;
    __atomic_store_n(&l->state, 1, __ATOMIC_RELEASE);
    HleCmdReadback *rb = begin(HLE_OP_READBACK, sizeof(*rb));
    memset(rb, 0, sizeof(*rb));
    const uint64_t v = rb->value = hle_fe_next_value();     /* a submission of its own */
    l->v = v;
    rb->surf = o->id;
    rb->exact = g_coh.exact;
    bool queued;
    if (!lpitch) {
        rb->arena_off = HLE_RB_PACKED;
        rb->fb = fb;
        rb->w = o->d.w;
        rb->h = o->d.h;
        hle_barrier_arm_keep(o->d.pa, len, v);
        hle_fe_commit();
        queued = hle_tl_land_swz(v, fb - 1, o->d.pa, o->d.w, o->d.h, fi->bpp / 8, coh_landed, token,
                                 g_coh.store_ask || g_coh.over_len, g_coh.over_pa, g_coh.over_len);
    } else {
        rb->pa = o->d.pa;
        rb->pitch = lpitch;
        rb->view = !o->d.pitch;             /* a swizzled target's image as rows */
        rb->arena_off = HLE_RB_DIRECT;      /* rows: guest RAM, or landed from fb */
        /* of a linear target the rows the GPU drew (land_rows), as its
         * writebacks land: Top Spin's heap right after its 240 (#486) */
        const uint32_t clen = o->d.pitch ? MIN(len, o->d.pitch * land_rows(o)) : len;
        HLE_RUN_STATIC(bool, said, 0)
        if (!said && clen < len) {
            said = true;
            hle_log("xbased-hle-pb", "target %u (%08x %ux%u): its landings land the %u rows the GPU drew", o->id,
                    o->d.pa, o->d.w, o->d.h, clen / lpitch);
        }
        rb->rows = clen / lpitch;
        hle_res_rb_land(rb, fb, clen, v, g_coh.store_ask || g_coh.over_len, g_coh.over_pa, g_coh.over_len);
        hle_barrier_arm_keep(o->d.pa, len, v);
        hle_fe_commit();
        queued = hle_tl_land_note(v, coh_landed, token);
    }
    o->land_last = v;                       /* (the readback runs anyway) */
    if (!queued) {
        __atomic_store_n(&l->state, 0, __ATOMIC_RELEASE);
        return 0;
    }
    /* A target drawn after o over part of its memory, its image newer than
     * that memory: o's older bytes landing there are not newer than its image
     * (the NV2A drew it over them), and its counts take them in once landed.
     * Counted as newer, Hitman: Blood Money's 640 x 480 A1R5G5B5 target, drawn
     * each frame over the memory of its 640 x 480 R5G6B5 shadow buffer 12 KiB
     * on, took the shadow buffer's pixels as its own whenever that one landed,
     * and the glow drawn from it put a blotch of light over the pier. One
     * synced with its memory (its own landing done) lands again when that
     * memory is needed. */
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *y = &g_pd.objs[i];
        uint32_t yl;
        if (y != o && y->written > o->written && coh_managed(y, &yl) && y->d.pa < o->d.pa + len &&
            y->d.pa + yl > o->d.pa && y->snap.valid && !coh_mem_newer(y)) {
            y->absorb_v = v;
            if (y->synced >= y->written) {
                y->synced = o->written;
            }
        }
    }
    o->land_v = v;
    o->land_w = o->written;
    o->want = false;
    hle_barrier_guard_landing(o->d.pa, len, v);
    obj_landing_queued(o);
    g_coh.lands++;
    return v;
}

/* The latest copy queued into [lo, hi) not landed yet (src: or from it; 0:
 * none); the landed ones go */
static uint64_t coh_pend_any(uint32_t lo, uint32_t hi, bool src)
{
    const uint64_t done = hle_tl_completed();
    uint64_t v = 0;
    unsigned k = 0;
    for (unsigned i = 0; i < g_coh.npend; i++) {
        if (g_coh.pend[i].v <= done) {
            continue;
        }
        if ((g_coh.pend[i].lo < hi && lo < g_coh.pend[i].hi) ||
            (src && g_coh.pend[i].slo < hi && lo < g_coh.pend[i].shi)) {
            v = MAX(v, g_coh.pend[i].v);
        }
        g_coh.pend[k++] = g_coh.pend[i];
    }
    g_coh.npend = k;
    return v;
}

static uint64_t coh_pend_over(uint32_t lo, uint32_t hi)
{
    return coh_pend_any(lo, hi, false);
}

/* The decoder about to read [pa, pa + len) on the CPU: copies queued into it
 * land first (the GPU's own order: the copy came before) */
static void coh_pend_wait(uint32_t pa, uint32_t len)
{
    if (!g_coh.npend || !len) {
        return;
    }
    coh_wait(coh_pend_over(pa, pa + len));
}

/* A readback the GPU writes into [pa, pa + len) in place about to be
 * recorded: the copies queued into it or from it land first (the GPU runs
 * on past their value before the timeline lands them) */
static void coh_pend_wait_inplace(uint32_t pa, uint32_t len)
{
    if (!g_coh.npend || !len) {
        return;
    }
    coh_wait(coh_pend_any(pa, pa + len, true));
}

/* Whether a copy's rows (row bytes from dlo, dp apart; over [d0, d1)) hold
 * every byte of target o's (len): dense, or a linear target of their pitch
 * each of whose rows lies in one of theirs */
static bool copy_covers(const PbObj *o, uint32_t len, uint32_t dlo, uint32_t dp, uint32_t row, uint32_t rows,
                        uint32_t d0, uint32_t d1)
{
    if (dp == row) {
        return d0 <= o->d.pa && d1 >= o->d.pa + len;
    }
    if (!o->d.pitch || dp != o->d.pitch || dlo > o->d.pa) {
        return false;
    }
    const HleFmtInfo *fi = hle_fmt_info(o->d.xfmt);
    const uint32_t q = (o->d.pa - dlo) / dp, c = (o->d.pa - dlo) % dp;
    return c + o->d.w * (fi->bpp / 8) <= row && q + o->d.h <= rows;
}

/* The targets the coherence keeps whose images are newer than their memory
 * land first: over the source; over the destination, where the copy leaves
 * some of their bytes. A blit's linear destination target (at dbase) doesn't
 * when the copy is made at once: its image takes the rows too (hle_pbd_blit,
 * as noted in g_coh_rows), at its scale. The copy comes after the landings
 * in flight over either range, the copies queued into either, and those
 * queued from its destination (they read it as they land); queued, the
 * guest's first write to its source waits for it too. mix: the destination
 * is read as well, whole, and the copy never queued. */
uint64_t hle_pbd_copy_begin(uint32_t slo, uint32_t sp, uint32_t dlo, uint32_t dp, uint32_t row,
                            uint32_t rows, uint32_t dbase, bool mix)
{
    g_coh_rows.id = 0;
    if (!g_pd.on || !rows || !row) {
        return 0;
    }
    /* the spans (an M2MF's pitches may be negative: its rows run backwards) */
    const int64_t sl = (int64_t)(int32_t)sp * (rows - 1), dl = (int64_t)(int32_t)dp * (rows - 1);
    const uint32_t s0 = (uint32_t)MIN((int64_t)slo, (int64_t)slo + sl), s1 = (uint32_t)MAX((int64_t)slo, (int64_t)slo + sl) + row;
    const uint32_t d0 = (uint32_t)MIN((int64_t)dlo, (int64_t)dlo + dl), d1 = (uint32_t)MAX((int64_t)dlo, (int64_t)dlo + dl) + row;
    coh_adopt();
    uint32_t len;
    PbObj *rd = dbase && g_pd.device ? obj_of(object_at(dbase)) : NULL;
    if (rd && (!rd->d.pitch || rd->d.pitch != dp || !coh_managed(rd, &len))) {
        rd = NULL;
    }
    const uint64_t done = hle_tl_completed();
    uint64_t v = MAX(coh_pend_any(s0, s1, false), coh_pend_any(d0, d1, true));
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        const PbObj *o = &g_pd.objs[i];
        if (o->land_last > done && coh_len(o, &len) &&
            ((o->d.pa < s1 && o->d.pa + len > s0) || (o->d.pa < d1 && o->d.pa + len > d0))) {
            v = MAX(v, o->land_last);
        }
    }
    for (unsigned i = 0; i < WB_NOTES; i++) {           /* the old paths' writebacks in flight */
        const uint32_t wa = g_wbn[i].pa, we = wa + g_wbn[i].len;
        if (g_wbn[i].v > done && ((wa < s1 && s0 < we) || (wa < d1 && d0 < we))) {
            v = MAX(v, g_wbn[i].v);
        }
    }
    /* (again for rd's own, when the copy is queued after all) */
    for (int pass = 0; pass < 2 && (!pass || (v && rd)); pass++) {
        for (unsigned i = 0; i < g_pd.nobjs; i++) {
            PbObj *o = &g_pd.objs[i];
            if (!coh_managed(o, &len) || o->written <= o->synced || (pass && o != rd)) {
                continue;
            }
            const bool src = o->d.pa < s1 && o->d.pa + len > s0;
            const bool dst = o->d.pa < d1 && o->d.pa + len > d0 &&
                             (mix || !copy_covers(o, len, dlo, dp, row, rows, d0, d1));
            if (src || (dst && (mix || pass || o != rd))) {
                v = MAX(v, coh_land(o));
            }
        }
    }
    if (v && g_coh.npend == COH_PENDS) {
        coh_pend_over(0, 0);                /* (the landed ones go) */
        if (g_coh.npend == COH_PENDS) {
            coh_wait(g_coh.pend[0].v);      /* the oldest */
            coh_pend_over(0, 0);
        }
    }
    if (v > hle_fe_last_value()) {
        kick();                             /* (a writeback in the open submission: sent, so a
                                               wait for the copy never waits on the decoder) */
    }
    if (v && (mix || !hle_tl_land_copy(v, slo, sp, dlo, dp, row, rows, NULL, 0))) {
        coh_wait(v);                        /* mixed, or no room in the queue: made now, after its landings */
        coh_adopt();
        v = 0;
    }
    if (v) {
        g_coh.pend[g_coh.npend].lo = d0;
        g_coh.pend[g_coh.npend].hi = d1;
        g_coh.pend[g_coh.npend].slo = s0;
        g_coh.pend[g_coh.npend].shi = s1;
        g_coh.pend[g_coh.npend++].v = v;
        hle_barrier_arm_src(s0, s1 - s0, v);
    }
    if (!v && rd) {
        g_coh_rows.id = rd->id;
        g_coh_rows.mem_newer = coh_mem_newer(rd);
        g_coh_rows.img_newer = rd->written > rd->synced;
    }
    g_coh.copies += v != 0;
    return v;
}

void hle_pbd_copy_done(uint32_t dlo, uint32_t dp, uint32_t row, uint32_t rows, uint64_t dep)
{
    if (!g_pd.on || !rows || !row) {
        return;
    }
    const int64_t dl = (int64_t)(int32_t)dp * (rows - 1);
    const uint32_t d0 = (uint32_t)MIN((int64_t)dlo, (int64_t)dlo + dl), d1 = (uint32_t)MAX((int64_t)dlo, (int64_t)dlo + dl) + row;
    if (dep) {
        /* the guest's access waits for it (its landing drops the guard) */
        hle_barrier_guard(d0, d1 - d0);
        hle_barrier_guard_landing(d0, d1 - d0, dep);
    }
    /* the targets kept over it: their memory the newer (but rd's, which
     * takes the rows into its image too) */
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *o = &g_pd.objs[i];
        uint32_t len;
        if (coh_managed(o, &len) && o->d.pa < d1 && o->d.pa + len > d0 && (dep || o->id != g_coh_rows.id)) {
            o->mem_pend = MAX(o->mem_pend, dep);
            o->copied_w = o->written;
            o->mn_epoch = 0;
        }
    }
}

/* Guest thread, at its first access to a guarded target's bytes
 * (mem/barrier.c): the landing asked for of the newest image over [pa, pa +
 * len), at the decoder's next method or pass (coh_serve); its value, 0 if
 * none. Withdrawn if the decoder hasn't taken it in 250 ms (it waits on this
 * thread: the access goes ahead on older memory); taken, waited for. */
enum { FILL_IDLE, FILL_ASKED, FILL_TAKEN, FILL_DONE, FILL_GONE };
static struct {
    uint32_t pa, len;
    bool read;
    uint64_t v;
    uint32_t state;                         /* FILL_* (atomic) */
    int busy;                               /* a guest thread's request in flight */
} g_fill;

static uint64_t coh_fill(uint32_t pa, uint32_t len, bool read)
{
    if (t_decoder) {
        return 0;                           /* it can't wait for itself */
    }
    while (__atomic_exchange_n(&g_fill.busy, 1, __ATOMIC_ACQUIRE)) {
        g_usleep(100);
    }
    g_fill.pa = pa;
    g_fill.len = len;
    g_fill.read = read;
    g_fill.v = 0;
    __atomic_store_n(&g_fill.state, FILL_ASKED, __ATOMIC_RELEASE);
    hle_pb_boundary_request(1);
    const int64_t t0 = hle_now_ns();
    uint64_t v = 0;
    hle_pb_kick();
    for (;;) {
        uint32_t s = __atomic_load_n(&g_fill.state, __ATOMIC_ACQUIRE);
        if (s == FILL_DONE) {
            v = g_fill.v;
            break;
        }
        if (s == FILL_ASKED && hle_now_ns() - t0 > 250000000 &&
            __atomic_compare_exchange_n(&g_fill.state, &s, FILL_GONE, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            hle_log("xbased-hle-pb", "target %08x: the decoder did not take its landing in 250 ms "
                    "(the guest reads older memory)", pa);
            break;
        }
        decoder_wait(&g_fill.state, s, t0);
    }
    __atomic_store_n(&g_fill.state, FILL_IDLE, __ATOMIC_RELEASE);
    __atomic_store_n(&g_fill.busy, 0, __ATOMIC_RELEASE);
    return v;
}

static void coh_serve(void)
{
    uint32_t s = FILL_ASKED;
    if (__atomic_load_n(&g_fill.state, __ATOMIC_ACQUIRE) != FILL_ASKED ||
        !__atomic_compare_exchange_n(&g_fill.state, &s, FILL_TAKEN, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        return;
    }
    const uint32_t pa = g_fill.pa, end = pa + g_fill.len;
    coh_adopt();
    PbObj *best = NULL;                     /* the memory's last writer */
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *o = &g_pd.objs[i];
        uint32_t len;
        if (coh_managed(o, &len) && o->d.pa < end && o->d.pa + len > pa && o->written > o->synced &&
            (!best || o->written > best->written)) {
            best = o;
        }
    }
    uint64_t v = 0;
    if (best) {
        uint32_t len;
        if (coh_len(best, &len) && best->d.pa == pa && len == g_fill.len) {
            /* the guest uses it (reads it, or writes it, which needs the
             * rest of it there): landed at fences from now on */
            best->learned = true;
        }
        g_coh.store_ask = !g_fill.read;
        g_coh.exact = true;
        v = coh_land(best);
        g_coh.store_ask = g_coh.exact = false;
    }
    g_fill.v = v;
    __atomic_store_n(&g_fill.state, FILL_DONE, __ATOMIC_RELEASE);
}

static void coh_drawn(PbObj *o)
{
    uint32_t len;
    const bool kept = coh_managed(o, &len);
    if (o->d.pitch && o->inner == kept) {   /* the old paths', guarded by none */
        hle_mem_inner(o->d.pa, obj_bytes(o), !kept);
        o->inner = !kept;
    }
    if (!kept) {
        return;
    }
    vb_drawn_mark(o->d.pa, len);
    if (o->land_v) {                        /* its last landing: did the guest take it? */
        uint64_t v;
        const bool untaken = hle_barrier_guard_state(o->d.pa, len, &v) == HLE_GUARD_LANDING &&
                             v == o->land_v;
        o->unread = untaken ? o->unread + 1 : 0;
        if (o->unread >= COH_UNREAD) {
            o->learned = false;
            o->unread = 0;
        }
        o->land_v = 0;
        o->armed_drops = 0;                 /* armed again: its guard held the landing */
    }
    const uint32_t drops = hle_barrier_guard_drops();
    if (o->armed_drops != drops) {
        hle_barrier_guard(o->d.pa, len);
        o->armed_drops = drops;
    }
    if (o->learned && !o->want) {
        o->want = true;
        g_coh.wants++;
    }
}

/* At a fence the guest will see (the back end's semaphore release), before
 * it sees it: the bound target, a small one the old paths write back at its
 * unbind, drawn since its last writeback, goes back now too, the guest's
 * reads of it waiting for that landing (the barrier holds its stores only).
 * A title that read the target once the fence passed met memory the GPU
 * never wrote: the unbind came later, or its landing after the read. TOCA
 * Race Driver 3 draws each car's number into a 64 x 64 target, compresses
 * it into the car's DXT1 livery with D3DX and frees it: the panels came out
 * transparent, holes in the cars where the numbers go (#524, #349). Only a
 * target that has its pages to itself: a guard over a smaller one would
 * hold the guest's own bytes beside it too. */
void hle_pbd_fence_target(void)
{
    PbObj *b = g_pd.on && g_pd.device ? g_pd.rt_obj : NULL;
    uint32_t blen;
    if (!b || !b->d.pitch || b->written <= b->wb_written || coh_managed(b, &blen)) {
        return;
    }
    const uint64_t len = (uint64_t)b->d.pitch * b->d.h;
    if (len <= WRITEBACK_MAX && !(b->d.pa & 4095u) && !(len & 4095u)) {
        writeback_reads(g_pd.rt, true);
    }
}

void hle_pbd_fence(void)
{
    if (!g_coh.wants || !g_pd.on || !g_pd.device) {
        return;
    }
    g_coh.wants = 0;
    g_coh.exact = true;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *o = &g_pd.objs[i];
        if (o->want) {
            o->want = false;
            if (o->learned) {
                coh_land(o);
            }
        }
    }
    g_coh.exact = false;
}

/* o's memory, a swizzled target's, unswizzled into the arena and uploaded
 * into its image */
static void coh_upload_swz(PbObj *o, uint32_t len)
{
    const HleFmtInfo *fi = hle_fmt_info(o->d.xfmt);
    const uint8_t *src = hle_pa_ptr(o->d.pa, len);
    uint8_t *dst = NULL;
    const uint32_t off = src ? hle_draw_arena_alloc(len, &dst) : HLE_ARENA_FULL;
    if (off == HLE_ARENA_FULL) {
        return;
    }
    const uint32_t bpp = fi->bpp / 8;
    const HleXgRect r = { 0, 0, o->d.w, o->d.h };
    hle_xg_unswizzle_rect(src, o->d.w, o->d.h, &r, dst, o->d.w * bpp, 0, 0, bpp);
    HleCmdUpload *c = begin(HLE_OP_UPLOAD, sizeof(*c));
    memset(c, 0, sizeof(*c));
    c->dst = o->id;
    c->pitch = o->d.w * bpp;
    c->arena = off + 1;
    c->nrects = 1;
    c->rect[0] = (HleRect){ 0, 0, (int32_t)o->d.w, (int32_t)o->d.h };
    hle_fe_commit();
    o->written = ++g_pd.wseq;
    g_pd.rt_uploads++;
}

/* What newer the others over o's memory (len) hold lands there first,
 * waited for: o's image is about to take that memory (rt_first_land). D3D
 * clears a swizzled target through a linear view of its memory
 * (object_view), and before the swizzled one has an object, the clear goes
 * to the view's: Morrowind's inventory character, drawn for the first time
 * after a load, went over its target's older memory instead of red, and the
 * keying left the edges it had bled into that red opaque around it. As
 * coh_serve: the image of the newest writer among the targets the coherence
 * keeps; the old paths' writebacks in flight there (a small view's, one the
 * CPU used) land before it. Of the older image, the bytes past o's memory on
 * hot edge pages (unguarded, the guest's stores there unseen) stay as they
 * are: o needs none of them, and that memory may be the guest's own again.
 * Conker: Live and Reloaded gives its 32 x 32 targets back to a heap of its
 * own and takes new ones from it; a new one's first draw landed an old
 * target's image whole, over the heap header the game had just written
 * between two new targets, and the next allocation there crashed into the
 * title's handlers, which reboot it in the middle of a match (#653). */
static void coh_land_over(const PbObj *o, uint32_t len)
{
    PbObj *best = NULL;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *x = &g_pd.objs[i];
        uint32_t xl;
        if (x != o && coh_managed(x, &xl) && x->d.pa < o->d.pa + len && x->d.pa + xl > o->d.pa &&
            x->written > x->synced && (!best || x->written > best->written)) {
            best = x;
        }
    }
    g_coh.over_pa = o->d.pa;
    g_coh.over_len = len;
    uint64_t v = best ? coh_land(best) : 0;
    g_coh.over_len = 0;
    const uint64_t done = hle_tl_completed();
    for (unsigned i = 0; i < WB_NOTES; i++) {
        if (g_wbn[i].v > done && g_wbn[i].pa < o->d.pa + len && o->d.pa < g_wbn[i].pa + g_wbn[i].len) {
            v = MAX(v, g_wbn[i].v);
        }
    }
    if (v) {
        coh_wait(v);
        coh_adopt();
    }
}

/* The 64 KiB blocks of memory a target the coherence keeps was drawn into
 * (coh_drawn), never cleared: vb_land looks further only there. 256 MiB
 * covered (a debug kit's 128 and the hidden memory). */
#define VB_BLOCKS 4096u
static uint8_t g_vb_drawn[VB_BLOCKS / 8];

static void vb_drawn_mark(uint32_t pa, uint32_t len)
{
    for (uint32_t b = pa >> 16; b <= (pa + len - 1) >> 16 && b < VB_BLOCKS; b++) {
        g_vb_drawn[b >> 3] |= (uint8_t)(1u << (b & 7));
    }
}

/* A D24S8 depth target's words, as the NV2A's memory holds them, landed
 * into its memory for vertex arrays read there: its image converted to
 * them (zread, a 32-bit linear colour image over the same memory) and that
 * read back, once per write of the depth buffer; the landing's value (0:
 * none needed or possible). Only while the depth buffer is the memory's
 * last writer: bound in this frame or the one before, and the CPU hasn't
 * written its pages since its last bind (z_snap). Forza Motorsport's later
 * build reads vertex arrays where 14 of its depth buffers were over a
 * career; with the landed ones kept in a table of 8, a buffer that fell out
 * of it had its old words landed again over what the title wrote there
 * since. */
static uint64_t vb_land_depth(PbObj *x)
{
    if ((x->d.xfmt != HLE_XFMT_D24S8 && x->d.xfmt != HLE_XFMT_LIN_D24S8) || x == g_pd.ds_obj) {
        return 0;
    }
    if (x->z_landed == x->written) {
        return 0;                           /* this write landed already, or the memory was newer */
    }
    /* A freed one is taken as landed for this write: obj_freed counts every
     * page of the buffer, vb_land asks each depth buffer over the memory at
     * each vertex array read there, and Project Gotham Racing reads its
     * vertices from memory where buffers it freed were, a quarter of the
     * decoder's time in that count once a race had started (#627). Its
     * frees are counted again only as it's made or named a colour target
     * (obj_owns), and its image lands nowhere till its next write then. */
    if (obj_freed(x)) {
        x->z_landed = x->written;
        return 0;
    }
    x->z_vread = true;
    if (g_pd.swaps - x->used > 1 || (x->z_sum_ok && z_inner_sum(x) != x->z_sum)) {
        x->z_landed = x->written;           /* the memory is the title's since */
        return 0;
    }
    uint8_t map[4];
    if (!hle_res_zread_map(HLE_XFMT_LIN_A8R8G8B8, map)) {
        return 0;
    }
    const uint32_t zid = zread(x->d.pa, x->d.w, x->d.h, x->d.pitch, map, HLE_XFMT_LIN_A8R8G8B8);
    if (!zid) {
        return 0;                           /* a colour target there is the memory's last writer */
    }
    const uint32_t pitch = x->d.w * 4, len = pitch * x->d.h;
    const uint32_t fb = hle_res_rb_fb(len);
    if (!fb) {
        coh_pend_wait_inplace(x->d.pa, len);
    }
    const uint64_t v = hle_fe_last_value() + 1;  /* the next submission */
    HleCmdReadback *rb = begin(HLE_OP_READBACK, sizeof(*rb));
    memset(rb, 0, sizeof(*rb));
    rb->surf = zid;
    rb->pa = x->d.pa;
    rb->pitch = pitch;
    rb->arena_off = HLE_RB_DIRECT;
    rb->rows = x->d.h;
    hle_res_rb_land(rb, fb, len, v, false, 0, 0);
    hle_barrier_arm(x->d.pa, len, v);
    hle_fe_commit();
    wb_note(x->d.pa, len, v);
    x->z_landed = x->written;
    return v;
}

/* Vertex arrays read from [pa, pa + len): the newer image of a target over
 * that memory lands there first, waited for, as the NV2A fetches vertices
 * from the memory its draws wrote: a colour target the coherence keeps
 * (coh_land), a depth buffer as its words (vb_land_depth). Splashdown
 * renders its water's grid into 96 x 512 targets each frame, each point's
 * distance into the depth buffer of those passes and its height, normal and
 * alpha into two colour targets, and draws the water with those bytes as
 * three of its attributes: read from memory that never got the images,
 * every vertex of it fell on one point and there was no water (#460). The
 * targets the draw renders into are left out (its draw is open). */
static void vb_land(uint32_t pa, uint32_t len)
{
    bool any = false;
    for (uint32_t b = pa >> 16; b <= (pa + len - 1) >> 16 && b < VB_BLOCKS && !any; b++) {
        any = (g_vb_drawn[b >> 3] >> (b & 7)) & 1;
    }
    if (!any) {
        return;
    }
    uint64_t v = 0;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *x = &g_pd.objs[i];
        uint32_t xl;
        if (x != g_pd.rt_obj && coh_managed(x, &xl) && x->d.pa < pa + len && x->d.pa + xl > pa &&
            x->written > x->synced) {
            v = MAX(v, coh_land(x));
        } else if (!coh_len(x, &xl) && x->d.pa < pa + len && x->d.pa + x->d.w * 4 * x->d.h > pa) {
            v = MAX(v, vb_land_depth(x));
        }
    }
    if (v) {
        coh_wait(v);
        coh_adopt();
    }
}

/* Other images' landings still in flight over o's memory as the GPU starts
 * drawing into o: bytes the NV2A had there before these draws, so taken
 * into o's counts once landed (absorb_v), not newer than its image. Counted
 * as newer, Wallace & Gromit's post pass, whose 640 x 480 scene target the
 * game places a little further on each frame over the 160 x 120 blur
 * targets of frames before, read the memory whenever one of those landed
 * after the scene was drawn: an old frame, shifted and with rows of noise
 * over it, for one frame (#768). Only a slow GPU lands that late (an RX 580
 * at 3x, often; a GeForce, once in minutes). */
static void coh_absorb_flying(PbObj *o, uint32_t len)
{
    const uint64_t done = hle_tl_completed();
    for (unsigned i = 0; i < COH_SLOTS; i++) {
        const CohLand *l = &g_coh.l[i];
        if (__atomic_load_n(&l->state, __ATOMIC_ACQUIRE) == 1 && l->id != o->id && l->v > done &&
            l->v > o->absorb_v && l->pa < o->d.pa + len && o->d.pa < l->pa + l->len) {
            o->absorb_v = l->v;
        }
    }
}

/* The rows of a linear target's memory the CPU wrote since its image matched
 * it, into the image, nothing drawn there since: the rest stays as the GPU
 * drew it, at its own scale. False, nothing done: more than max rows, or its
 * memory is the newer another way (a copy into it, never drawn into). Sega
 * Soccer Slam lays each picture, 640 x 960, over the last ones for its motion
 * blur, has the CPU write the five bottom rows of that and halves it into its
 * back buffer. For those five rows the whole came from memory, twice a frame:
 * at 8x the game looked as at 1x (#497). The rows past the ones the GPU
 * wrote are memory's own (land_rows). */
static bool coh_take_rows(PbObj *o, uint32_t max)
{
    uint32_t len;
    if (!coh_managed(o, &len) || !o->d.pitch || !o->written || o->written != o->synced || !o->snap.valid ||
        o->mem_pend || o->copied_w == o->written) {
        return false;
    }
    const uint32_t ep = hle_mem_write_epoch() + 1;      /* (before its counts are read) */
    if (max < o->d.h && o->rows_no == ep) {
        return false;                       /* nothing written since they were too many */
    }
    CohPages *const was = &g_obj_pages[o - g_pd.objs];
    const uint32_t pa = o->d.pa, end = pa + len, p0 = pa & ~4095u, pl = (end - 1) & ~4095u, drawn = land_rows(o);
    const bool e0 = (pa & 4095) || (p0 == pl && (end & 4095)), el = pl != p0 && (end & 4095);
    CohSnap now;
    coh_snap_take(pa, len, &now, &g_look_pages);
    HleRowRuns r = { .pitch = o->d.pitch, .h = o->d.h };
    for (uint32_t p = p0, i = 0;; p += 4096, i++) {
        /* (a page it shares: its own bytes there, coh_mem_newer) */
        if (p == p0 && e0 ? now.h0 != o->snap.h0 :
            p == pl && el ? now.hl != o->snap.hl : g_look_pages.n[i] != was->n[i] || hle_host_mem_open(p)) {
            hle_row_runs_add(&r, MAX(p, pa) - pa, MIN(p + 4096, end) - pa);
        }
        if (p == pl) {
            break;
        }
    }
    if (drawn < o->d.h) {
        hle_row_runs_add(&r, drawn * o->d.pitch, len);
    }
    if (hle_row_runs_total(&r) > max) {
        o->rows_no = ep;
        return false;
    }
    /* (its pages tracked again before they are read: coh_take) */
    hle_host_mem_rearm(pa, len);
    for (unsigned i = 0; i < r.n; i++) {
        rt_upload_rows(o, o->id, false, r.run[i].y0, r.run[i].y1);
    }
    coh_pages_swap(was, &g_look_pages);
    o->snap = now;
    o->synced = o->written;
    o->copied_w = 0;
    o->mn_epoch = 0;
    HLE_RUN_STATIC(unsigned, s_told, 0)
    if (r.n && s_told < 4) {
        s_told++;
        hle_log("xbased-hle-pb", "target %u (%08x %ux%u): the CPU wrote %u of its rows from %u on: those into its "
                "image, the rest stays (first 4 logged)", o->id, pa, o->d.w, o->d.h, hle_row_runs_total(&r), r.run[0].y0);
    }
    return true;
}

static void coh_first_write(PbObj *o, bool full)
{
    uint32_t len;
    if (!coh_mem_newer(o)) {
        if (coh_managed(o, &len)) {
            coh_absorb_flying(o, len);
        }
        rt_cpu_sync(o->id);                 /* the CPU's rows (a target the old paths keep) */
        return;
    }
    /* the image gets the memory before the GPU draws over it (a clear of all
     * of it needs none of it) */
    coh_managed(o, &len);
    coh_pend_wait(o->d.pa, len);
    if (full || !coh_take_rows(o, UINT32_MAX)) {
        if (!full) {
            if (o->d.pitch) {
                rt_upload(o, o->id, false);
            } else {
                coh_upload_swz(o, len);
            }
        }
        coh_synced(o, len);
    }
    coh_absorb_flying(o, len);
}

/* o's memory into its image, the coherence's (o kept by it, len its
 * guard): its counts noted and its pages tracked again first, so a store the
 * CPU makes while the image takes the memory counts as newer (one more
 * upload) instead of going unseen. */
static void coh_take(PbObj *o, uint32_t len)
{
    coh_pend_wait(o->d.pa, len);
    coh_synced(o, len);
    if (o->d.pitch) {
        rt_upload(o, o->id, false);
    } else {
        coh_upload_swz(o, len);
    }
    o->synced = o->written;
}

/* A target the coherence keeps whose memory is newer than its image (the
 * CPU's writes there): its memory into its image (coh_take). False: none. */
static bool coh_take_mem(PbObj *o)
{
    uint32_t len;
    if (!o || !coh_managed(o, &len) || !coh_mem_newer(o)) {
        return false;
    }
    coh_take(o, len);
    return true;
}

/* o's image has its memory now (uploaded into it, or about to be drawn over
 * by what covers it all): synced, the memory's counts noted, its pages
 * tracked again */
static void coh_synced(PbObj *o, uint32_t len)
{
    o->synced = o->written;
    if (o->mem_pend && o->mem_pend <= hle_tl_completed()) {
        o->mem_pend = 0;
    }
    if (!o->mem_pend) {
        o->copied_w = 0;                    /* (the copy's bytes in its image now) */
    }
    coh_snap(o, len);
    hle_host_mem_rearm(o->d.pa, len);       /* the guest's stores from now on are seen */
}

/* x's memory is a frame buffer's: the front buffer's path keeps it,
 * rt_cpu_sync the CPU's writes there, unguarded (guarded again from its
 * next draw once no frame over it was shown lately, coh_display); clear:
 * its pages' dirty bits go (its landings', which would have its memory
 * uploaded over the image) */
static void coh_to_display(PbObj *x, bool clear)
{
    uint32_t len;
    x->display = true;
    x->shown_seq = g_coh_shows;
    x->learned = x->want = false;
    x->armed_drops = 0;
    if (coh_len(x, &len)) {
        hle_barrier_unguard(x->d.pa, len);
        if (clear && x->d.pitch) {
            hle_mem_written(x->d.pa, len);
            obj_edges_set(x);
        }
    }
}

/* A target the CPU wrote (cpu_used) goes back to memory at each unbind,
 * whatever its size, and the coherence leaves it alone; once the CPU has
 * let it be for CPU_USED_FRAMES frames it is a target like the others
 * again, kept from its memory as it is now (as a frame buffer that leaves
 * the display, coh_shown). Kept for good, Crazy Taxi 3's two frame buffers,
 * written by its CPU in the menus, went back to memory whole (1.2 MB) at
 * each of the ~150 target changes of a Glitter Oasis frame, 5000 a second:
 * the decoder waited for room to land them, each frame missed its vblank,
 * and the level played at 30 fps for minutes (#407; from a savestate there,
 * the flag not set, at 60). */
static void cpu_used_expire(void)
{
    const uint64_t f = pd_frames();
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *x = &g_pd.objs[i];
        uint32_t xl;
        if (!x->cpu_used || f - x->cpu_frame <= CPU_USED_FRAMES) {
            continue;
        }
        const bool uploaded = rt_cpu_upload(x->id, false);     /* its last rows, the old path's */
        x->cpu_used = false;
        x->cpu_between = false;             /* (seen again before it lands at pass ends again) */
        x->cpu_mid = 0;
        if (!coh_managed(x, &xl)) {
            continue;                       /* a frame buffer shown lately, a small target */
        }
        if (uploaded || obj_superseded(x)) {
            coh_synced(x, xl);
        } else {
            coh_snap(x, xl);
            hle_host_mem_rearm(x->d.pa, xl);
        }
    }
}

/* o is shown (a frame buffer): it and the targets over its memory (a view
 * of part of it: Breakdown's scene rows, target_part) to the front buffer's
 * path, one made over it while it is shown too (coh_display_over), each
 * present again counting them shown. The landings in flight over it come
 * in first (they dirty its pages); its dirty bits go unless its memory was
 * the newer before them. */
static void coh_shown(PbObj *o)
{
    uint32_t len, xl;
    if (!o) {
        return;
    }
    g_pd.show_wseq = g_pd.wseq;
    cpu_used_expire();
    /* a frame buffer no longer shown lately leaves the front buffer's path:
     * kept again from its memory as it is now (its image the newer for what
     * the GPU drew since it synced: guarded from its next draw). The CPU's
     * writes there go into its image first, while it is still shown lately
     * (rt_cpu_upload passes over the targets the coherence keeps): taken
     * into the snapshot without, they were the image's, and a landing (a
     * savestate's) put the old frame over them, textures loaded into a
     * frame buffer's memory a Reset freed. Not as a target the CPU uses: a
     * writeback at each unbind, were it drawn into again. Uploaded, its
     * image is its memory; a texture defined from that memory since its
     * last draw (whose check took the CPU's writes there: none to upload),
     * the title's data is there: synced either way, no old frame lands. */
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *x = &g_pd.objs[i];
        if (x->display && g_coh_shows + 1 - x->shown_seq > COH_SHOWN_RECENT) {
            const bool uploaded = rt_cpu_upload(x->id, false);
            x->display = false;
            x->armed_drops = 0;
            if (coh_len(x, &xl) && (uploaded || obj_superseded(x))) {
                coh_synced(x, xl);
            } else if (coh_len(x, &xl)) {
                coh_snap(x, xl);
                hle_host_mem_rearm(x->d.pa, xl);
            }
        }
    }
    g_coh_shows++;
    if (!coh_len(o, &len)) {
        coh_to_display(o, false);
        return;
    }
    const bool was = coh_display(o);
    if (!was) {
        const bool newer = coh_mem_newer(o);
        uint64_t lv = 0;
        for (unsigned i = 0; i < g_pd.nobjs; i++) {
            const PbObj *x = &g_pd.objs[i];
            if (coh_len(x, &xl) && x->d.pa < o->d.pa + len && o->d.pa < x->d.pa + xl) {
                lv = MAX(lv, x->land_last);
            }
        }
        if (lv > hle_tl_completed()) {
            coh_wait(lv);
            coh_adopt();
        }
        coh_to_display(o, !newer);
    }
    o->shown_seq = g_coh_shows;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        PbObj *x = &g_pd.objs[i];
        if (x != o && coh_len(x, &xl) && x->d.pa < o->d.pa + len && o->d.pa < x->d.pa + xl) {
            if (coh_display(x)) {
                x->shown_seq = g_coh_shows;
            } else {
                coh_to_display(x, false);
            }
        }
    }
}

/* Whether the memory of a frame buffer shown lately overlaps [pa, pa + len)
 * (one long not shown, its memory reused since, doesn't) */
static bool coh_display_over(uint32_t pa, uint32_t len)
{
    uint32_t xl;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        const PbObj *x = &g_pd.objs[i];
        if (coh_display(x) && coh_len(x, &xl) && x->d.pa < pa + len && pa < x->d.pa + xl) {
            return true;
        }
    }
    return false;
}

/* o's slot goes to another target: its guard too, unless one that stays
 * shares it */
static void coh_forget(const PbObj *o)
{
    uint32_t len, xl;
    if (!coh_len(o, &len)) {
        return;
    }
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        const PbObj *x = &g_pd.objs[i];
        if (x != o && x->d.pa == o->d.pa && coh_len(x, &xl) && xl == len) {
            return;
        }
    }
    hle_barrier_unguard(o->d.pa, len);
}

static void coh_reset(void)
{
    g_coh.gen++;
    for (unsigned i = 0; i < COH_SLOTS; i++) {
        __atomic_store_n(&g_coh.l[i].state, 0, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_coh.done, 0, __ATOMIC_RELEASE);
    g_coh.npend = 0;
    g_coh.wants = 0;
    for (unsigned i = 0; i < g_pd.nobjs; i++) {
        g_pd.objs[i].absorb_v = 0;          /* (their landings gone with the slots) */
        g_pd.objs[i].copied_w = 0;
    }
}

void hle_pbd_coh_counts(uint64_t *lands, uint64_t *copies, uint64_t *waits)
{
    *lands = g_coh.lands;
    *copies = g_coh.copies;
    *waits = g_coh.waits;
}

/* ---- savestates (pbstate.h) ---- */

void hle_pbd_park(void)
{
    if (!g_pd.on) {
        return;
    }
    hle_pbd_join_flush();
    uint64_t lv = 0;
    if (g_pd.device) {
        /* the colour targets the GPU drew since the CPU last wrote their
         * memory: linear rows, swizzled texels (coh_land: Conker renders its
         * save screen's 32 x 32 lighting map once, as the screen opens, and
         * after a load the frame and pages sampled what the memory held
         * before, rainbow) */
        writeback_range(0, (uint32_t)hle_ram_size(), true, "savestate", &lv);
    }
    kick();                                 /* with everything else gathered */
    hle_tl_wait(MAX(hle_fe_last_value(), lv));
    coh_adopt();
}

void hle_pbd_restored(void)
{
    g_restored_until = g_pd.swaps + 120;
    g_restored_ns = hle_now_ns();
    g_restored_display = true;
    /* the loaded memory is newer than any image: no landing over it (the
     * frame on screen is guarded again at its swap, a target at its next
     * draw) */
    hle_barrier_set_stale(0, 0, NULL);
    coh_reset();
    g_pd.za_rt = g_pd.za_ds = 0;            /* (zalias: the loaded state's stencil is the depth image's) */
}

_Static_assert(sizeof(((HlePbdState *)0)->pmem) == sizeof(g_pd.pmem), "pmem");
_Static_assert(sizeof(((HlePbdState *)0)->consts) == sizeof(g_pd.consts), "consts");
_Static_assert(sizeof(((HlePbdState *)0)->cur) == sizeof(g_pd.cur), "cur");
_Static_assert(sizeof(((HlePbdState *)0)->r) == sizeof(g_pd.r), "r");

void hle_pbd_state_get(HlePbdState *s, const float **imm, const uint32_t **inl, const uint32_t **idx)
{
    memset(s, 0, sizeof(*s));
    memcpy(s->r, g_pd.r, sizeof(s->r));
    memcpy(s->pmem, g_pd.pmem, sizeof(s->pmem));
    s->pload = g_pd.pload;
    s->cload = g_pd.cload;
    memcpy(s->consts, g_pd.consts, sizeof(s->consts));
    carry_apply(~0u);                       /* (what the last draw left, into them) */
    memcpy(s->cur, g_pd.cur, sizeof(s->cur));
    s->in_draw = g_pd.in_draw;
    s->prim = g_pd.prim;
    s->nimm = g_pd.nimm;
    s->ninl = g_pd.ninl;
    s->nidx = g_pd.nidx;
    s->vis_open = g_pd.vis_open;
    s->clears = g_pd.clears;
    s->swaps = g_pd.swaps;
    s->draws = g_pd.draws;
    /* the display once settled: not while a load's first swap is still to
     * size it (0, as a v1 state), and a loaded one no device took yet */
    const bool settled = g_pd.device && !g_restored_display;
    s->disp_w = settled ? g_pd.disp_w : g_pd.device ? 0 : g_saved_disp.w;
    s->disp_h = settled ? g_pd.disp_h : g_pd.device ? 0 : g_saved_disp.h;
    s->disp_moded = settled ? g_disp_moded : !g_pd.device && g_saved_disp.moded;
    *imm = g_pd.imm;
    *inl = g_pd.inl;
    *idx = g_pd.idx;
}

bool hle_pbd_state_set(const HlePbdState *s, const float *imm, const uint32_t *inl, const uint32_t *idx)
{
    if (s->nimm > MAX_IMM || s->ninl > MAX_INLINE || s->nidx > g_pd.cap) {
        return false;
    }
    memcpy(g_pd.r, s->r, sizeof(g_pd.r));
    memcpy(g_pd.pmem, s->pmem, sizeof(g_pd.pmem));
    g_pd.pgen++;
    g_pd.pload = s->pload;
    g_pd.cload = s->cload;
    memcpy(g_pd.consts, s->consts, sizeof(g_pd.consts));
    memcpy(g_pd.cur, s->cur, sizeof(g_pd.cur));
    g_carry.pending = 0;
    g_pd.in_draw = s->in_draw;
    g_pd.prim = s->prim;
    g_pd.nimm = s->nimm;
    g_pd.ninl = s->ninl;
    g_pd.nidx = s->nidx;
    memcpy(g_pd.imm, imm, (size_t)s->nimm * ATTRS * 4 * sizeof(float));
    memcpy(g_pd.inl, inl, (size_t)s->ninl * sizeof(uint32_t));
    memcpy(g_pd.idx, idx, (size_t)s->nidx * sizeof(uint32_t));
    g_pd.clears = s->clears;
    g_pd.swaps = s->swaps;
    g_pd.draws = s->draws;
    if (s->vis_open) {
        /* the test's draws so far were counted by the run that saved */
        hle_log("xbased-hle-pb", "savestate: a visibility test was open; it counts from here");
        vis_begin();
    }
    g_pd.rt_dirty = true;                   /* the targets bound again from the methods */
    g_pd.cgen++;
    g_pd.curgen++;
    g_pd.ffgen++;
    g_pd.st_sent = false;
    hle_pbd_restored();
    /* the display the state's device had (v2): the device made at the next
     * bind takes it, or the first swap (restored_display), not the target
     * bound then */
    const bool ok = s->disp_w && s->disp_h && s->disp_w <= 4096 && s->disp_h <= 4096;  /* as sync_rt */
    g_saved_disp.w = ok ? s->disp_w : 0;
    g_saved_disp.h = ok ? s->disp_h : 0;
    g_saved_disp.moded = ok && s->disp_moded;
    return true;
}

/* The run's end (nc_hle_end: the decoder joined, the GPU done with the run's
 * work): every static here as a fresh process had it, but the draw buffers
 * (kept for the process: hle_pbd_start). */
void hle_pbd_end(void)
{
    uint32_t *idx = g_pd.idx, *inl = g_pd.inl;
    uint16_t *idx16 = g_pd.idx16;
    PbTex *tex = g_pd.tex;
    float *imm = g_pd.imm;
    memset(&g_pd, 0, sizeof(g_pd));
    g_pd.idx = idx;
    g_pd.idx16 = idx16;
    g_pd.tex = tex;
    g_pd.imm = imm;
    g_pd.inl = inl;
    g_coh_shows = 0;
    memset(&g_coh_rows, 0, sizeof(g_coh_rows));
    g_dlog_left = 0;
    g_phase = 0;
    memset(g_ff_regs, 0, sizeof(g_ff_regs));
    g_disp_half = false;
    g_mode_seen = 0;
    g_disp_moded = false;
    memset(&g_saved_disp, 0, sizeof(g_saved_disp));
    g_restored_display = false;
    g_disp_guess = false;
    g_restored_until = 0;
    g_restored_ns = 0;
    memset(g_native, 0, sizeof(g_native));
    g_nnative = 0;
    memset(g_wbn, 0, sizeof(g_wbn));
    g_wbn_next = 0;
    memset(g_disp_starts, 0, sizeof(g_disp_starts));
    g_frame_us = 33333;
    memset(&g_vh_prog, 0, sizeof(g_vh_prog));
    memset(&g_vh_ff, 0, sizeof(g_vh_ff));
    memset(g_vuse, 0, sizeof(g_vuse));
    memset(g_skips, 0, sizeof(g_skips));
    memset(g_pal_hash, 0, sizeof(g_pal_hash));
    memset(&g_keep, 0, sizeof(g_keep));
    memset(&g_front, 0, sizeof(g_front));
    memset(&g_carry, 0, sizeof(g_carry));
    for (unsigned i = 0; i < FOGC_PROGS; i++) {
        if (g_fogc.p[i].ok) {
            nv2a_vsh_program_destroy(&g_fogc.p[i].prog);
            nv2a_vsh_program_destroy(&g_fogc.p[i].fog);
        }
    }
    memset(&g_fogc, 0, sizeof(g_fogc));
    memset(&g_mov, 0, sizeof(g_mov));
    g_fogc_idle = false;
    memset(&g_inl, 0, sizeof(g_inl));
    memset(&g_arr, 0, sizeof(g_arr));
    g_gat_gen = 0;
    memset(g_gat_stamp, 0, sizeof(g_gat_stamp));
    memset(g_gat_vert, 0, sizeof(g_gat_vert));
    memset(g_gat_place, 0, sizeof(g_gat_place));
    g_pbd_join_on = false;
    memset(&g_coh, 0, sizeof(g_coh));
    memset(&g_fill, 0, sizeof(g_fill));
    memset(g_vb_drawn, 0, sizeof(g_vb_drawn));
}
