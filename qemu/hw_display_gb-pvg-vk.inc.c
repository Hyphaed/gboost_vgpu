/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 *
 * gb-pvg execution backend. Included from gb-pvg.c (no meson change needed).
 *
 * Consumes the render-pass events produced by protocol/gb_pvg_pass.h and
 * executes them on host Vulkan 1.3 (dynamic rendering). Host images are created
 * from the guest's own resource descriptors (protocol/gb_pvg_res.h) and live
 * here, keyed by (task, ref) for ordinary textures and by surface id for
 * display render targets (type-5 ref textures).
 *
 * V1 scope: context, images, pass begin/end with exact load/clear/store, and
 * presenting a display surface to the console. Draws, buffers, samplers and
 * shaders follow (see workflow/state/PROGRESS.md).
 */

#define XVK_MAX_IMAGES   1024u
#define XVK_NO_TASK      0xffffffffu

static inline uint16_t xvk_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t xvk_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t xvk_u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* A Metal texture view (records 7/8/0x1b): the base is the host image, everything else is a VkImageView. */
typedef struct XvkViewKey {
    bool valid;                    /* false: the ref names a plain texture */
    uint16_t fmt, type;            /* MTLPixelFormat, MTLTextureType (type 0 = same as the base) */
    uint32_t level_base, level_count, slice_base, slice_count;
    uint8_t swz[4];                /* MTLTextureSwizzle ordinals Zero..Alpha; 2,3,4,5 = identity */
    bool has_range, has_swz;
    bool storage;                  /* a storage/render view: the texture's own swizzle must not be applied */
} XvkViewKey;

typedef struct XvkViewEnt {
    XvkViewKey k;
    bool arrayed;
    VkImageView v;
} XvkViewEnt;

typedef struct XvkImage {
    bool used;
    bool by_surface;
    uint32_t task, ref, surface_id;
    uint64_t sig;
    uint32_t mtl_fmt, w, h, levels, bpp;
    uint8_t storage;         /* MTLStorageMode of the guest texture: shared/managed ones must be visible to the guest CPU */
    bool gpu_dirty;          /* the host wrote it since it was last written back to guest memory */
    uint32_t block;          /* texel block edge (4 for BC formats: bpp is then bytes per block) */
    VkFormat fmt;
    VkImageAspectFlags aspect;
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkImageLayout layout;
    bool is_int;             /* UINT/SINT format: clear values are integers */
    /* texture content source (types 2/3): where the guest keeps the pixels */
    uint64_t gva;
    uint32_t nlv;
    struct { uint64_t off, stride; uint32_t w, h, d; } lv[GBPVG_RES_MAX_MIPS];
    bool stale;              /* guest memory is newer than the host image */
    bool host_written;       /* a pass rendered into it; the host copy is authoritative */
    uint8_t tswz[4];         /* the texture descriptor's swizzle (Zero0 One1 R2 G3 B4 A5); valid when has_tswz */
    bool has_tswz;           /* non-identity descriptor swizzle: applied to sampled views only */
    bool storage_bgra;       /* BGRA8 image written by compute through an RGBA8 storage view (shader swaps R/B) */
    int64_t last_wb_us;      /* IOSurface-backed: when its pixels were last written back to the guest pages */
    uint8_t dim;             /* 0 2D, 1 1D (width = w*h), 2 3D */
    uint32_t depth;
    uint64_t slice_stride;   /* bytes between array slices in guest memory */
    bool storage_ok;         /* created with STORAGE usage (writable in compute) */
    uint32_t samples;        /* 0/1 single sample, else MSAA sample count */
    uint32_t layers;         /* array layers (1D/2D arrays, from the descriptor's allocation size) */
    uint32_t exec_task;      /* by_surface: the task whose object list named it */
    VkImageView sview[2];    /* sampling views: [0] plain, [1] arrayed */
    VkImageView aview[6];    /* attachment views for (level, slice, layers) other than the base: see xvk_att_view */
    uint16_t alevel[6], aslice[6], alayers[6];
    uint8_t naview;
    XvkViewEnt vcache[6];    /* views of this image made for texture-view objects (formats, ranges, swizzles) */
    uint8_t nvcache;
    uint64_t prep_epoch;
    uint64_t gen;            /* creation generation: identifies this object across slot reuse */
    uint64_t last_use;       /* submit serial of the last pass that sampled or rendered into it */
    uint64_t wseq;           /* last pass that rendered into it */
} XvkImage;

#define XVK_TRUST_BYTES  (512u << 10)   /* buffers at least this large are copied again only when the guest wrote them */
#define XVK_MAX_BUFS     4096u
#define XVK_MAX_PIPES    1024u
#define XVK_FS_BINDING_SHIFT 672u
#define XVK_MAX_SAMPLERS 192u
#define XVK_MAX_PASS_DRAWS 8192u
#define XVK_MAX_BUF_BYTES (256ull << 20)

typedef struct XvkScan {               /* one exportable scanout image (gb-pvg-scanout.inc.c) */
    VkImage img;
    VkDeviceMemory mem;
    int fd;
    QemuDmaBuf *dmabuf;
} XvkScan;

typedef struct XvkBuf {
    bool used, stale;
    uint32_t task, ref;
    uint64_t sig, size, gva;
    VkBuffer buf;
    VkDeviceMemory mem;
    uint8_t *map;
    uint64_t prep_epoch;
    VkBufferView bv[4];                 /* texel-buffer views (texture_buffer bindings) */
    uint64_t bvoff[4], bvrange[4];
    VkFormat bvfmt[4];
    uint8_t nbv;
    uint64_t sync_cb;                   /* cb_epoch + 1 when last copied from guest memory */
    bool gpu_dirty;                     /* the GPU wrote it; guest memory is behind until the command buffer ends */
    bool synced_once;
    struct gbpvg_host_ranges *trk;      /* host pages backing it while per-page dirty tracking is armed (GBPVG_DIRTY) */
    uint64_t trk_gen;                   /* dirty generation this buffer is current with */
    bool trk_failed;                    /* not trackable (no host pointer, too fragmented, kernel refused): full re-read */
} XvkBuf;

typedef struct XvkSampler {
    bool used;
    uint32_t task, ref;
    uint64_t sig;
    VkSampler smp;
} XvkSampler;

typedef struct XvkDraw {
    struct gbpvg_pass_state st;      /* bindings as they were at this draw */
    struct gbpvg_draw d;
    bool prepared;                   /* resources were uploaded/transitioned for this draw */
    uint32_t fmask, vmask;           /* sampler slots bound as pixel-coordinate (fragment / vertex stage) */
} XvkDraw;

struct gbpvg_xvk {
    bool ok;
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    uint32_t qf;
    VkQueue q;
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    bool recording;
    VkPhysicalDeviceMemoryProperties mem;
    XvkImage img[XVK_MAX_IMAGES];

    VkBuffer rb;
    VkDeviceMemory rb_mem;
    void *rb_map;
    VkDeviceSize rb_size;

    /* current pass: recorded by begin/draw, executed by end_pass */
    bool pass_open;
    XvkImage *cur_color[GBPVG_PASS_MAX_COLOR];
    XvkImage *cur_depth;
    struct gbpvg_pass_state pass0;
    uint32_t pass_task;
    XvkDraw *rec;
    uint32_t ndraws, draw_cap;
    uint64_t epoch;
    uint32_t last_pipe_ref;
    uint32_t max_push, min_ssbo_align, min_texel_align;
    bool vtx_divisor;              /* VK_KHR_vertex_attribute_divisor with zero divisors */
    PFN_vkCmdSetDepthClampEnableEXT pfn_clamp;     /* VK_EXT_extended_dynamic_state3 */
    PFN_vkCmdSetPolygonModeEXT pfn_polymode;
    float max_aniso;
    PFN_vkCmdPushDescriptorSetKHR pfn_push;
    VkDescriptorPool dpools[8];        /* pipelines with more bindings than maxPushDescriptors use ordinary sets, reset at every flush */
    uint32_t ndpools, dpool_cur;
    XvkBuf align_ring;                 /* copies of misaligned storage-buffer bindings (Metal needs 4 B, Vulkan here 16 B), reset per flush */
    VkDeviceSize align_pos;
    int64_t t_upload, t_bufsync, t_wait, t_present, t_imgcreate, t_prep, t_rec, t_getpipe, t_getres, t_bufcreate;
    uint32_t n_bufcreate;
    uint64_t shw_start_us;
    uint32_t n_imgcreate;
    bool surf_wb;                      /* write GPU-rendered IOSurfaces back to guest memory (screenshots, simctl, CPU readers); GBPVG_SURFACE_WB=0 disables */
    bool surf_wb_pending;
    QEMUTimer *wb_timer;
    uint64_t surf_writebacks;   /* microseconds spent in each phase since the pass began (slow-pass diagnostics) */

    XvkBuf bufs[XVK_MAX_BUFS];
    struct XvkPipe *pipes;           /* XVK_MAX_PIPES entries, allocated at init */
    XvkBuf dummy_buf;
    XvkImage dummy_img;
    XvkImage dummy_img_u, dummy_img_s;     /* uint / sint 1x1 images for shaders that declare integer textures */
    XvkImage snap_img[GBPVG_PASS_MAX_COLOR];   /* copies of targets a draw also samples (backdrop reads) */
    XvkImage *snap_src[GBPVG_PASS_MAX_COLOR];  /* the image snap_img[k] stands in for during one draw */
    VkSampler dummy_smp;
    char dump_dir[256];
    uint64_t upload_dumps, big_dumped;
    uint32_t dump_start, dump_count;
    uint64_t dump_draws, snapshots, wseq, img_evictions, io_fail_seq;
    uint64_t layout_fixes;           /* draws whose sampled image had to be transitioned/uploaded late (xvk_draw_fix_layouts) */
    uint64_t pipe_us, pipe_max_us, pipe_evictions;
    uint64_t pipe_hist[6];           /* graphics pipeline creation time: <5, <20, <50, <100, <250, >=250 ms */
    struct {
        uint32_t pipe_ref;
        struct { uint32_t ref; uint64_t off; } buf[31];
        uint32_t tex[128];
        uint32_t smp[16];
    } cs;                     /* the open compute encoder's bindings */
    uint64_t dispatches, dispatches_skipped, dispatch_regions;
    uint32_t cur_samples;     /* sample count of the open pass's attachments (pipeline key) */
    uint64_t resolves;
    uint64_t submit_serial, completed_serial, garbage_freed, obj_gen;
    struct XvkGarbage *garbage;
    uint32_t ngarbage, garbage_cap;
    bool rb_cached;
    VkPipelineCache pcache;
    bool pcache_failed;
    uint64_t pass_us, pass_max_us, pass_slow;   /* wall time spent executing passes (stats line) */
    uint32_t dump_skip, dump_target;
    uint32_t blit_logs;
    bool dump_all;            /* per-draw dumps inside the armed window (touch /tmp/gbpvg-dump-now) */
    uint32_t dump_pipe;       /* GBPVG_DUMP_PIPE: dump the target after every draw of this pipeline */
    uint64_t pass_seq;
    uint64_t draws_exec, draws_skip_pipe, draws_skip_res, pipes_created, pipes_failed, misaligned_bufs, aligned_copies;
    XvkSampler smps[XVK_MAX_SAMPLERS];
    VkBuffer stg;                    /* texture upload staging */
    VkDeviceMemory stg_mem;
    uint8_t *stg_map;
    VkDeviceSize stg_size;
    uint64_t surf_uploads, surf_backing_missing;
    uint64_t buf_uploads, buf_bytes, tex_uploads, tex_bytes, bufs_created, samplers_created;
    uint64_t draws_recorded, draws_dropped, res_unresolved, class_mismatch, pipe_retired, cpu_writebacks;
    uint64_t cb_epoch;             /* command buffers executed so far */
    uint64_t buf_skipped_sync, buf_writebacks;
    /* zero-copy scanout (GBPVG_SCANOUT=dmabuf), see gb-pvg-scanout.inc.c */
    bool scan_want, scan_shown, scan_foreign;   /* scan_foreign: VK_EXT_queue_family_foreign enabled */
    uint32_t scan_n, scan_next, scan_w, scan_h, scan_fail;
    XvkScan scan[4];
    PFN_vkGetMemoryFdKHR pfn_memfd;
    PFN_vkGetImageDrmFormatModifierPropertiesEXT pfn_dmod;
    uint64_t scan_frames, scan_us;
    gbpvg_dirty *dirty;            /* NULL unless GBPVG_DIRTY=1/selftest and the kernel supports async uffd-wp */
    uint64_t dirty_min;            /* smaller buffers are cheaper to re-read than to scan */
    GHashTable *dirty_gen;         /* host page -> generation of its last reported write (shared by all buffers covering it) */
    GHashTable *dirty_watched;     /* host pages already registered and armed */
    uint64_t dirty_gen_ctr;
    bool dirty_selftest, dirty_verify;   /* selftest runs once on the first tracked sync (bus mastering is off at realize); verify compares every skipped re-read with the real bytes */
    uint64_t dirty_mismatch, dirty_verified;
    uint64_t dirty_arms, dirty_scans, dirty_pages, dirty_clean, dirty_fallbacks, dirty_bytes_saved;
    VkQueryPool qpool;             /* occlusion queries for setVisibilityResultMode */
    VkBufferView dummy_bv;
    uint64_t vis_results, vis_dropped;

    uint64_t passes, passes_skipped, draws, presents, present_missing, images_created;
    bool warned_missing_surface, warned_fmt;
};

#include "gb-pvg-shader.inc.c"

static void xvk_dump_image(struct gbpvg_xvk *x, XvkImage *im, const char *dir, const char *name);
static void xvk_set_tswz(struct gbpvg_xvk *x, XvkImage *im, const struct gbpvg_res_texture *t);
static const uint8_t *xvk_read_image(struct gbpvg_xvk *x, XvkImage *im);
static bool xvk_ensure_readback(struct gbpvg_xvk *x, VkDeviceSize need);

static bool gbpvg_xvk_active(GBPvgState *s)
{
    return s->xvk && s->xvk->ok;
}

static uint32_t xvk_mem_type(struct gbpvg_xvk *x, uint32_t bits, VkMemoryPropertyFlags want)
{
    uint32_t i;

    for (i = 0; i < x->mem.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (x->mem.memoryTypes[i].propertyFlags & want) == want) {
            return i;
        }
    }
    return UINT32_MAX;
}

/* Texel block edge: 4 for the BC formats (bpp is then the bytes of one block), else 1. */
static uint32_t xvk_block_dim(uint32_t mtl)
{
    return (mtl >= 130 && mtl <= 153 && (mtl <= 135 || (mtl >= 140 && mtl <= 143) || mtl >= 150)) ? 4 : 1;
}

/* MTLPixelFormat ordinal -> Vulkan format. depth/stencil formats set *aspect. */
static bool xvk_map_format(uint32_t mtl, VkFormat *f, uint32_t *bpp, VkImageAspectFlags *aspect,
                           bool *is_int)
{
    *aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    *is_int = false;
    switch (mtl) {
    case 1:  *f = VK_FORMAT_R8_UNORM;            *bpp = 1; return true;
    case 10: *f = VK_FORMAT_R8_UNORM;            *bpp = 1; return true;
    case 11: *f = VK_FORMAT_R8_SRGB;             *bpp = 1; return true;
    case 12: *f = VK_FORMAT_R8_SNORM;            *bpp = 1; return true;
    case 13: *f = VK_FORMAT_R8_UINT;             *bpp = 1; *is_int = true; return true;
    case 14: *f = VK_FORMAT_R8_SINT;             *bpp = 1; *is_int = true; return true;
    case 20: *f = VK_FORMAT_R16_UNORM;           *bpp = 2; return true;
    case 22: *f = VK_FORMAT_R16_SNORM;           *bpp = 2; return true;
    case 23: *f = VK_FORMAT_R16_UINT;            *bpp = 2; *is_int = true; return true;
    case 24: *f = VK_FORMAT_R16_SINT;            *bpp = 2; *is_int = true; return true;
    case 25: *f = VK_FORMAT_R16_SFLOAT;          *bpp = 2; return true;
    case 30: *f = VK_FORMAT_R8G8_UNORM;          *bpp = 2; return true;
    case 31: *f = VK_FORMAT_R8G8_SRGB;           *bpp = 2; return true;
    case 32: *f = VK_FORMAT_R8G8_SNORM;          *bpp = 2; return true;
    case 33: *f = VK_FORMAT_R8G8_UINT;           *bpp = 2; *is_int = true; return true;
    case 34: *f = VK_FORMAT_R8G8_SINT;           *bpp = 2; *is_int = true; return true;
    case 53: *f = VK_FORMAT_R32_UINT;            *bpp = 4; *is_int = true; return true;
    case 54: *f = VK_FORMAT_R32_SINT;            *bpp = 4; *is_int = true; return true;
    case 55: *f = VK_FORMAT_R32_SFLOAT;          *bpp = 4; return true;
    case 60: *f = VK_FORMAT_R16G16_UNORM;        *bpp = 4; return true;
    case 62: *f = VK_FORMAT_R16G16_SNORM;        *bpp = 4; return true;
    case 63: *f = VK_FORMAT_R16G16_UINT;         *bpp = 4; *is_int = true; return true;
    case 64: *f = VK_FORMAT_R16G16_SINT;         *bpp = 4; *is_int = true; return true;
    case 65: *f = VK_FORMAT_R16G16_SFLOAT;       *bpp = 4; return true;
    case 70: *f = VK_FORMAT_R8G8B8A8_UNORM;      *bpp = 4; return true;
    case 71: *f = VK_FORMAT_R8G8B8A8_SRGB;       *bpp = 4; return true;
    case 72: *f = VK_FORMAT_R8G8B8A8_SNORM;      *bpp = 4; return true;
    case 73: *f = VK_FORMAT_R8G8B8A8_UINT;       *bpp = 4; *is_int = true; return true;
    case 74: *f = VK_FORMAT_R8G8B8A8_SINT;       *bpp = 4; *is_int = true; return true;
    case 80: *f = VK_FORMAT_B8G8R8A8_UNORM;      *bpp = 4; return true;
    case 81: *f = VK_FORMAT_B8G8R8A8_SRGB;       *bpp = 4; return true;
    case 90: *f = VK_FORMAT_A2B10G10R10_UNORM_PACK32; *bpp = 4; return true;
    case 91: *f = VK_FORMAT_A2B10G10R10_UINT_PACK32;  *bpp = 4; *is_int = true; return true;
    case 92: *f = VK_FORMAT_B10G11R11_UFLOAT_PACK32;  *bpp = 4; return true;
    case 93: *f = VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;   *bpp = 4; return true;
    case 94: *f = VK_FORMAT_A2R10G10B10_UNORM_PACK32; *bpp = 4; return true;
    case 103: *f = VK_FORMAT_R32G32_UINT;        *bpp = 8; *is_int = true; return true;
    case 104: *f = VK_FORMAT_R32G32_SINT;        *bpp = 8; *is_int = true; return true;
    case 105: *f = VK_FORMAT_R32G32_SFLOAT;      *bpp = 8; return true;
    case 110: *f = VK_FORMAT_R16G16B16A16_UNORM; *bpp = 8; return true;
    case 112: *f = VK_FORMAT_R16G16B16A16_SNORM; *bpp = 8; return true;
    case 113: *f = VK_FORMAT_R16G16B16A16_UINT;  *bpp = 8; *is_int = true; return true;
    case 114: *f = VK_FORMAT_R16G16B16A16_SINT;  *bpp = 8; *is_int = true; return true;
    case 115: *f = VK_FORMAT_R16G16B16A16_SFLOAT; *bpp = 8; return true;
    case 123: *f = VK_FORMAT_R32G32B32A32_UINT;  *bpp = 16; *is_int = true; return true;
    case 124: *f = VK_FORMAT_R32G32B32A32_SINT;  *bpp = 16; *is_int = true; return true;
    case 125: *f = VK_FORMAT_R32G32B32A32_SFLOAT; *bpp = 16; return true;
    case 130: *f = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;  *bpp = 8;  return true;
    case 131: *f = VK_FORMAT_BC1_RGBA_SRGB_BLOCK;   *bpp = 8;  return true;
    case 132: *f = VK_FORMAT_BC2_UNORM_BLOCK;       *bpp = 16; return true;
    case 133: *f = VK_FORMAT_BC2_SRGB_BLOCK;        *bpp = 16; return true;
    case 134: *f = VK_FORMAT_BC3_UNORM_BLOCK;       *bpp = 16; return true;
    case 135: *f = VK_FORMAT_BC3_SRGB_BLOCK;        *bpp = 16; return true;
    case 140: *f = VK_FORMAT_BC4_UNORM_BLOCK;       *bpp = 8;  return true;
    case 141: *f = VK_FORMAT_BC4_SNORM_BLOCK;       *bpp = 8;  return true;
    case 142: *f = VK_FORMAT_BC5_UNORM_BLOCK;       *bpp = 16; return true;
    case 143: *f = VK_FORMAT_BC5_SNORM_BLOCK;       *bpp = 16; return true;
    case 150: *f = VK_FORMAT_BC6H_SFLOAT_BLOCK;     *bpp = 16; return true;
    case 151: *f = VK_FORMAT_BC6H_UFLOAT_BLOCK;     *bpp = 16; return true;
    case 152: *f = VK_FORMAT_BC7_UNORM_BLOCK;       *bpp = 16; return true;
    case 153: *f = VK_FORMAT_BC7_SRGB_BLOCK;        *bpp = 16; return true;
    case 250: *f = VK_FORMAT_D16_UNORM;          *bpp = 2; *aspect = VK_IMAGE_ASPECT_DEPTH_BIT; return true;
    case 252: *f = VK_FORMAT_D32_SFLOAT;         *bpp = 4; *aspect = VK_IMAGE_ASPECT_DEPTH_BIT; return true;
    case 253: *f = VK_FORMAT_S8_UINT;            *bpp = 1; *aspect = VK_IMAGE_ASPECT_STENCIL_BIT; return true;
    case 255: /* Depth24Unorm_Stencil8: not universally available, use D32S8 */
    case 260: *f = VK_FORMAT_D32_SFLOAT_S8_UINT; *bpp = 8;
              *aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT; return true;
    default: return false;
    }
}

/* ---- deferred destruction -------------------------------------------------------------------
 * A Vulkan object may be destroyed only when no submitted or recordable work can still reference it.
 * Every retire pushes the handles with the serial of the last submission that could use them
 * (`submit_serial`, +1 while a command buffer is still being recorded); `xvk_garbage_collect` destroys an
 * entry once `completed_serial` has reached it. Execution is synchronous today, so completed == submitted
 * after every flush; the same code is what the worker thread will use, with a timeline value instead.
 * GBPVG_DELAY_DESTROY=N keeps entries N extra serials alive to flush out use-after-free in the suite. */
struct XvkGarbage {
    uint64_t serial;
    VkImageView views[3];
    VkImageView cviews[6];
    VkImageView aviews[6];
    VkBufferView bviews[4];
    VkImage img;
    VkDeviceMemory mem;
    VkBuffer buf;
    bool unmap;
    VkPipeline pipe;
    VkPipelineLayout layout;
    VkDescriptorSetLayout dsl;
    VkSampler smp[4];
};

static uint64_t xvk_serial_needed(const struct gbpvg_xvk *x)
{
    return x->submit_serial + (x->recording ? 1 : 0);
}

static struct XvkGarbage *xvk_garbage_new(struct gbpvg_xvk *x)
{
    if (x->ngarbage == x->garbage_cap) {
        uint32_t nc = x->garbage_cap ? x->garbage_cap * 2 : 256;
        struct XvkGarbage *g = g_realloc(x->garbage, (size_t)nc * sizeof(*g));

        x->garbage = g;
        x->garbage_cap = nc;
    }
    memset(&x->garbage[x->ngarbage], 0, sizeof(x->garbage[0]));
    x->garbage[x->ngarbage].serial = xvk_serial_needed(x);
    return &x->garbage[x->ngarbage++];
}

static void xvk_garbage_free_entry(struct gbpvg_xvk *x, struct XvkGarbage *g)
{
    uint32_t i;

    for (i = 0; i < 3; i++) {
        if (g->views[i]) {
            if (getenv("GBPVG_GC_TRACE")) {
                fprintf(stderr, "GCTRACE destroy view %p serial=%"PRIu64" completed=%"PRIu64"\n", (void *)g->views[i], g->serial, x->completed_serial);
            }
            vkDestroyImageView(x->dev, g->views[i], NULL);
        }
    }
    for (i = 0; i < 6; i++) {
        if (g->cviews[i]) vkDestroyImageView(x->dev, g->cviews[i], NULL);
        if (g->aviews[i]) vkDestroyImageView(x->dev, g->aviews[i], NULL);
    }
    for (i = 0; i < 4; i++) {
        if (g->bviews[i]) vkDestroyBufferView(x->dev, g->bviews[i], NULL);
    }
    if (g->img) vkDestroyImage(x->dev, g->img, NULL);
    if (g->unmap && g->mem) vkUnmapMemory(x->dev, g->mem);
    if (g->buf) vkDestroyBuffer(x->dev, g->buf, NULL);
    if (g->mem) vkFreeMemory(x->dev, g->mem, NULL);
    if (g->pipe) vkDestroyPipeline(x->dev, g->pipe, NULL);
    if (g->layout) vkDestroyPipelineLayout(x->dev, g->layout, NULL);
    if (g->dsl) vkDestroyDescriptorSetLayout(x->dev, g->dsl, NULL);
    for (i = 0; i < 4; i++) {
        if (g->smp[i]) vkDestroySampler(x->dev, g->smp[i], NULL);
    }
}

static void xvk_garbage_collect(struct gbpvg_xvk *x, bool everything)
{
    uint32_t i, keep = 0;
    static int delay = -1;

    if (delay < 0) {
        const char *e = getenv("GBPVG_DELAY_DESTROY");

        delay = e ? atoi(e) : 0;
    }
    for (i = 0; i < x->ngarbage; i++) {
        struct XvkGarbage *g = &x->garbage[i];

        if (everything || g->serial + (uint64_t)delay <= x->completed_serial) {
            xvk_garbage_free_entry(x, g);
            x->garbage_freed++;
        } else {
            x->garbage[keep++] = *g;
        }
    }
    x->ngarbage = keep;
}

static void xvk_flush(struct gbpvg_xvk *x)
{
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };

    if (!x->recording) {
        return;
    }
    vkEndCommandBuffer(x->cb);
    si.commandBufferCount = 1;
    si.pCommandBuffers = &x->cb;
    x->submit_serial++;
    if (vkQueueSubmit(x->q, 1, &si, x->fence) == VK_SUCCESS) {
        int64_t w0 = g_get_monotonic_time();

        vkWaitForFences(x->dev, 1, &x->fence, VK_TRUE, UINT64_MAX);
        x->t_wait += g_get_monotonic_time() - w0;
    }
    vkResetFences(x->dev, 1, &x->fence);
    vkResetCommandBuffer(x->cb, 0);
    {
        uint32_t dp;

        for (dp = 0; dp < x->ndpools; dp++) {
            vkResetDescriptorPool(x->dev, x->dpools[dp], 0);
        }
        x->dpool_cur = 0;
        x->align_pos = 0;
    }
    x->recording = false;
    x->completed_serial = x->submit_serial;      /* synchronous: the fence wait above is the completion */
    xvk_garbage_collect(x, false);
}

/* A storage-buffer binding whose offset is not a multiple of minStorageBufferOffsetAlignment: bind a copy of the range
 * (the shader indexes from the start of the binding) taken from the host mirror. Returns false when it cannot (huge range,
 * ring full): the caller then binds the unaligned offset as before. */
static bool xvk_align_copy(struct gbpvg_xvk *x, const XvkBuf *buf, uint64_t off, VkDescriptorBufferInfo *bi)
{
    const VkDeviceSize ring = 128ull << 20, maxcopy = 8ull << 20;
    VkDeviceSize len = buf->size > off ? buf->size - off : 0, al = x->min_ssbo_align ? x->min_ssbo_align : 16;

    if (!len || !buf->map) {
        return false;
    }
    if (len > maxcopy) {
        len = maxcopy;
    }
    if (!x->align_ring.buf) {
        VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        VkMemoryRequirements req;
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        XvkBuf *r = &x->align_ring;

        bci.size = ring;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(x->dev, &bci, NULL, &r->buf) != VK_SUCCESS) {
            r->buf = VK_NULL_HANDLE;
            return false;
        }
        vkGetBufferMemoryRequirements(x->dev, r->buf, &req);
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = xvk_mem_type(x, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(x->dev, &mai, NULL, &r->mem) != VK_SUCCESS ||
            vkBindBufferMemory(x->dev, r->buf, r->mem, 0) != VK_SUCCESS ||
            vkMapMemory(x->dev, r->mem, 0, VK_WHOLE_SIZE, 0, (void **)&r->map) != VK_SUCCESS) {
            if (r->mem) vkFreeMemory(x->dev, r->mem, NULL);
            vkDestroyBuffer(x->dev, r->buf, NULL);
            memset(r, 0, sizeof(*r));
            return false;
        }
        r->size = ring;
    }
    x->align_pos = (x->align_pos + al - 1) & ~(al - 1);
    if (x->align_pos + len > x->align_ring.size) {
        return false;
    }
    memcpy(x->align_ring.map + x->align_pos, buf->map + off, (size_t)len);
    bi->buffer = x->align_ring.buf;
    bi->offset = x->align_pos;
    bi->range = (len + 3) & ~3ull;
    x->align_pos += len;
    return true;
}

static void xvk_cmd_begin(struct gbpvg_xvk *x)
{
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };

    if (x->recording) {
        return;
    }
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(x->cb, &bi);
    x->recording = true;
}

/* Access mask that matches an image layout (source side: the writes to make visible). */
static VkAccessFlags2 xvk_layout_access(VkImageLayout l, bool src)
{
    switch (l) {
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        return VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
               (src ? 0 : VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        return VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
               (src ? 0 : VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        return VK_ACCESS_2_TRANSFER_WRITE_BIT;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        return src ? 0 : VK_ACCESS_2_TRANSFER_READ_BIT;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        return src ? 0 : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    default:
        return 0;
    }
}

static void xvk_barrier(struct gbpvg_xvk *x, XvkImage *im, VkImageLayout to)
{
    VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
    VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    if (im->layout == to) {
        return;
    }
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = xvk_layout_access(im->layout, true);
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = xvk_layout_access(to, false);
    b.oldLayout = im->layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im->img;
    b.subresourceRange.aspectMask = im->aspect;
    b.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    b.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(x->cb, &dep);
    im->layout = to;
}

static void xvk_destroy_image_at(struct gbpvg_xvk *x, XvkImage *im, const char *fn, int line)
{
    struct XvkGarbage *g;

    if (!im->used) {
        return;
    }
    if (getenv("GBPVG_GC_TRACE")) {
        fprintf(stderr, "GCTRACE retire image %p gen %"PRIu64" ref=%u task=%u (%s:%d) sview0=%p\n", (void *)im, im->gen, im->ref, im->task, fn, line, (void *)im->sview[0]);
    }
    g = xvk_garbage_new(x);                       /* retire: destroyed once its last submission completed */
    g->views[0] = im->view;
    g->views[1] = im->sview[0];
    g->views[2] = im->sview[1];
    for (uint32_t vi = 0; vi < im->nvcache && vi < 6; vi++) {
        g->cviews[vi] = im->vcache[vi].v;
    }
    for (uint32_t vi = 0; vi < im->naview && vi < 6; vi++) {
        g->aviews[vi] = im->aview[vi];
    }
    g->img = im->img;
    g->mem = im->mem;
    memset(im, 0, sizeof(*im));
}
#define xvk_destroy_image(x, im) xvk_destroy_image_at((x), (im), __func__, __LINE__)

static bool xvk_create_image_impl(struct gbpvg_xvk *x, XvkImage *im, uint32_t mtl_fmt,
                             uint32_t w, uint32_t h, uint32_t levels, uint32_t dim, uint32_t depth)
{
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkImageFormatListCreateInfo fmtlist = { VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO };
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkMemoryRequirements req;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    bool depthfmt;

    if (!xvk_map_format(mtl_fmt, &im->fmt, &im->bpp, &im->aspect, &im->is_int) || w == 0 ||
        h == 0 || w > 16384 || h > 16384 || (dim == 2 && (depth == 0 || depth > 2048))) {
        return false;
    }
    depthfmt = (im->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
    im->gen = ++x->obj_gen;
    im->mtl_fmt = mtl_fmt;
    im->block = xvk_block_dim(mtl_fmt);
    im->w = w;
    im->h = h;
    im->dim = (uint8_t)dim;
    im->depth = dim == 2 ? depth : 1;
    im->levels = ((dim == 0 || dim == 3) && levels) ? levels : 1;     /* mips only for 2D and cube */
    ici.imageType = dim == 1 ? VK_IMAGE_TYPE_1D : dim == 2 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ici.format = im->fmt;
    ici.extent.width = w;
    ici.extent.height = dim == 1 ? 1 : h;
    ici.extent.depth = im->depth;
    ici.mipLevels = im->levels;
    ici.arrayLayers = (dim != 2 && im->layers > 1) ? im->layers : 1;
    if (dim == 2) {
        ici.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;       /* a plane of a 3D texture can be a render target */
    }
    if (dim == 3) {
        if (im->layers < 6 || im->layers % 6 || w != h) {
            return false;
        }
        ici.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    }
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    if (!depthfmt && dim == 0 && im->block == 1) {
        ici.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;   /* texture views may reinterpret the format */
    }
    if (im->samples > 1) {
        ici.samples = (VkSampleCountFlagBits)im->samples;    /* VK_SAMPLE_COUNT_n_BIT == n */
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
    }
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((dim == 0 || dim == 2 || dim == 3) && im->block == 1) {
        VkFormatProperties afp;

        vkGetPhysicalDeviceFormatProperties(x->phys, ici.format, &afp);
        if (depthfmt ? (afp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
                     : (afp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
            ici.usage |= depthfmt ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                  : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        }
    }
    if (!depthfmt && im->samples <= 1 && im->block == 1) {  /* compute may write it as a storage image */
        VkFormatProperties fpr;

        vkGetPhysicalDeviceFormatProperties(x->phys, ici.format, &fpr);
        if (fpr.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) {
            ici.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
            im->storage_ok = true;
        } else if (ici.format == VK_FORMAT_B8G8R8A8_UNORM && dim == 0 && (ici.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
            VkFormatProperties rg;

            vkGetPhysicalDeviceFormatProperties(x->phys, VK_FORMAT_R8G8B8A8_UNORM, &rg);
            if (rg.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) {
                /* no storage usage for BGRA8: let an RGBA8 view of the same memory be the storage view */
                static const VkFormat views[2] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM };

                fmtlist.viewFormatCount = 2;
                fmtlist.pViewFormats = views;
                fmtlist.pNext = ici.pNext;
                ici.pNext = &fmtlist;
                ici.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
                ici.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
                im->storage_ok = true;
                im->storage_bgra = true;
            }
        }
    }
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (im->samples > 1) {                         /* is this sample count usable for this format and usage? */
        VkImageFormatProperties fp;

        if (vkGetPhysicalDeviceImageFormatProperties(x->phys, ici.format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                                                     ici.usage, 0, &fp) != VK_SUCCESS ||
            !(fp.sampleCounts & im->samples)) {
            gbpvg_logf(GBC_VK, GBL_WARN, "%ux MSAA not supported for format %u (vk %d), usage 0x%x", im->samples,
                       mtl_fmt, (int)ici.format, (unsigned)ici.usage);
            return false;
        }
    }
    if (vkCreateImage(x->dev, &ici, NULL, &im->img) != VK_SUCCESS) {
        im->img = VK_NULL_HANDLE;
        return false;
    }
    vkGetImageMemoryRequirements(x->dev, im->img, &req);
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = xvk_mem_type(x, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(x->dev, &mai, NULL, &im->mem) != VK_SUCCESS) {
        vkDestroyImage(x->dev, im->img, NULL);
        im->img = VK_NULL_HANDLE;
        im->mem = VK_NULL_HANDLE;
        return false;
    }
    vkBindImageMemory(x->dev, im->img, im->mem, 0);
    if (dim == 0) {                       /* attachment view: single level, plain 2D */
        vci.image = im->img;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = im->fmt;
        vci.subresourceRange.aspectMask = im->aspect;
        vci.subresourceRange.levelCount = 1;
        vci.subresourceRange.layerCount = 1;
        if (vkCreateImageView(x->dev, &vci, NULL, &im->view) != VK_SUCCESS) {
            vkDestroyImage(x->dev, im->img, NULL);
            vkFreeMemory(x->dev, im->mem, NULL);
            im->img = VK_NULL_HANDLE;
            im->mem = VK_NULL_HANDLE;
            return false;
        }
    }
    im->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    im->used = true;
    x->images_created++;
    return true;
}

/* Host GPU memory is shared with other processes (2026-10-09: 11.8 of 12.2 GiB used by a llama-server and a training job):
 * when an image cannot be created, hand back the least recently prepared ones (not in use by the current pass, not a
 * presented surface) so the retry has room instead of dropping every draw that samples the texture. */
static uint32_t xvk_evict_lru_images(struct gbpvg_xvk *x, const XvkImage *keep, uint32_t n)
{
    uint32_t done = 0, i, c;

    xvk_flush(x);                                  /* nothing in flight may still reference what is destroyed */
    while (done < n) {
        uint32_t best = XVK_MAX_IMAGES;
        uint64_t best_epoch = UINT64_MAX;

        for (i = 0; i < XVK_MAX_IMAGES; i++) {
            XvkImage *im = &x->img[i];
            bool busy = im == keep || im == x->cur_depth || im->prep_epoch == x->epoch;

            for (c = 0; c < GBPVG_PASS_MAX_COLOR; c++) {
                busy |= im == x->cur_color[c];
            }
            if (im->used && !busy && (!im->by_surface || im->surface_id == 0xffffffffu) && im->prep_epoch < best_epoch) {
                best = i;
                best_epoch = im->prep_epoch;
            }
        }
        if (best == XVK_MAX_IMAGES) {
            break;
        }
        xvk_destroy_image(x, &x->img[best]);
        x->img_evictions++;
        done++;
    }
    if (done) {
        xvk_garbage_collect(x, false);             /* flush returns early when nothing was recording: free the memory now */
    }
    return done;
}

static bool xvk_create_image(struct gbpvg_xvk *x, XvkImage *im, uint32_t mtl_fmt, uint32_t w, uint32_t h, uint32_t levels, uint32_t dim, uint32_t depth)
{
    int64_t t0 = g_get_monotonic_time();
    bool ok = xvk_create_image_impl(x, im, mtl_fmt, w, h, levels, dim, depth);

    if (!ok) {
        uint32_t ev = xvk_evict_lru_images(x, im, 64);

        if (ev) {
            ok = xvk_create_image_impl(x, im, mtl_fmt, w, h, levels, dim, depth);
            gbpvg_logf(GBC_VK, GBL_WARN, "image creation failed (host GPU memory?): evicted %u least-recently-used images, retry %s", ev,
                       ok ? "ok" : "failed too");
        }
    }

    x->t_imgcreate += g_get_monotonic_time() - t0;
    x->n_imgcreate++;
    return ok;
}

/* Find or create the host image for a guest texture / render-target ref. `dim` is the
 * shape the shader binding declares (0 2D, 1 1D, 2 3D); the guest descriptor carries no
 * texture type, so the same guest texture can have one host variant per shape. */
/* A free image slot; when all are live, evict the least recently prepared one that no pass is using. */
static XvkImage *xvk_alloc_image_slot(struct gbpvg_xvk *x)
{
    uint32_t i, best = XVK_MAX_IMAGES;
    uint64_t best_epoch = UINT64_MAX;

    for (i = 0; i < XVK_MAX_IMAGES; i++) {
        if (!x->img[i].used) {
            return &x->img[i];
        }
    }
    for (i = 0; i < XVK_MAX_IMAGES; i++) {
        XvkImage *im = &x->img[i];
        uint32_t c;
        bool busy = im == x->cur_depth;

        for (c = 0; c < GBPVG_PASS_MAX_COLOR; c++) {
            busy |= im == x->cur_color[c];
        }
        if (!busy && (!im->by_surface || im->surface_id == 0xffffffffu) && im->prep_epoch < best_epoch) {
            best = i;
            best_epoch = im->prep_epoch;
        }
    }
    if (best == XVK_MAX_IMAGES) {
        return NULL;
    }
    gbpvg_logf(GBC_VK, GBL_INFO, "image table full: evicting task=%u ref=%u (last used epoch %"PRIu64")",
               x->img[best].task, x->img[best].ref, best_epoch);
    xvk_destroy_image(x, &x->img[best]);
    x->img_evictions++;
    return &x->img[best];
}

static XvkImage *xvk_get_image_impl(GBPvgState *s, uint32_t task, uint32_t ref, uint32_t dim);

/* GBPVG_SURFACE_REFRESH=1 (diagnostic): re-read IOSurface-backed textures the GPU never wrote from guest memory on every use; the guest CPU
 * stores into them without any validity record, so a texture first read while the CPU was still filling it would stay stale. */
/* An IOSurface can have several planes (video frames: luma + chroma). Each plane is sampled through its own texture
 * (own pixel format, own size) but all name the same surface id, so a plane is picked by matching width and height. */
static bool xvk_surface_backing(GBPvgState *s, uint32_t task, uint32_t surface_id, struct gbpvg_res_backing *bk)
{
    uint32_t cand[2] = { 0, task }, c, dl;
    struct gbpvg_decode_object_entry e;
    uint8_t d[256];

    for (c = 0; c < 2; c++) {
        dl = gbpvg_exec_fetch_desc(&s->decode, cand[c], surface_id, d, sizeof(d), &e);
        if (dl && e.object_type == GBPVG_OBJ_BACKING && gbpvg_res_decode_backing(d, dl, bk)) {
            return true;
        }
    }
    return false;
}

static uint32_t xvk_plane_for(const struct gbpvg_res_backing *bk, uint32_t w, uint32_t h)
{
    uint32_t i;

    for (i = 0; i < bk->nplanes && i < GBPVG_RES_MAX_PLANES; i++) {
        if (bk->plane[i].w == w && bk->plane[i].h == h) {
            return i;
        }
    }
    return 0;
}

static XvkImage *xvk_get_image(GBPvgState *s, uint32_t task, uint32_t ref, uint32_t dim)
{
    static int refresh = -1;
    XvkImage *im = xvk_get_image_impl(s, task, ref, dim);

    if (refresh < 0) {
        refresh = getenv("GBPVG_SURFACE_REFRESH") ? 1 : 0;
    }
    if (refresh && im && im->by_surface && !im->host_written && (uint64_t)im->w * im->h <= (1u << 20)) {
        im->stale = true;
    }
    return im;
}

static XvkImage *xvk_get_image_impl(GBPvgState *s, uint32_t task, uint32_t ref, uint32_t dim)
{
    struct gbpvg_xvk *x = s->xvk;
    uint8_t d[1024];
    struct gbpvg_decode_object_entry e;
    uint32_t dl, i;
    XvkImage *slot = NULL;
    uint64_t tex_gva = 0;
    uint32_t tex_nlv = 0, tex_layers = 1;
    struct { uint64_t off, stride; uint32_t w, h, d; } tex_lv[GBPVG_RES_MAX_MIPS];
    struct gbpvg_res_texture bt;
    bool have_bt = false;

    dl = gbpvg_exec_fetch_desc(&s->decode, task, ref, d, sizeof(d), &e);
    if (!dl) {
        return NULL;
    }
    if (e.object_type == GBPVG_OBJ_TEXTURE_VIEW && dl >= 64 && xvk_u32(d) == 9u) {
        /* opcode 9: a texture whose pixels are a window of a buffer (-newTextureWithBuffer:...), not a view. */
        uint32_t bref;
        uint64_t boff;
        uint8_t bd[64];
        struct gbpvg_decode_object_entry be;
        struct gbpvg_res_buffer brb;
        uint32_t bdl;

        if (dl >= 64 && (xvk_u32(d + 32) & 0xf) == 9u) {
            return NULL;                            /* a texture buffer is bound as a texel buffer view, never as an image */
        }
        if (!gbpvg_res_decode_buftex(d, dl, &bt, &bref, &boff) ||
            !(bdl = gbpvg_exec_fetch_desc(&s->decode, task, bref, bd, sizeof(bd), &be)) ||
            be.object_type != GBPVG_OBJ_BUFFER || !gbpvg_res_decode_buffer(bd, bdl, &brb)) {
            gbpvg_logf(GBC_VK, GBL_WARN, "buffer-backed texture task=%u ref=%u: descriptor or buffer not usable (desc_len=%u type=%u fmt=%u %ux%u bpr=%"PRIu64" buf=%u)",
                       task, ref, dl, xvk_u32(d + 32) & 0xf, xvk_u32(d + 32) >> 16, xvk_u32(d + 36), xvk_u32(d + 40),
                       xvk_u64(d + 24), xvk_u32(d + 12));
            return NULL;
        }
        bt.gva = brb.gva + boff;
        have_bt = true;
    }
    if (!have_bt && e.object_type == GBPVG_OBJ_TEXTURE_VIEW && dl >= 16) {
        /* A view record {opcode 7/8/0x1b, len, object_ref, base_texture_ref, pixel_format, ...}.
         * v1: sample/target the base texture itself; format reinterpretation, level/slice ranges and
         * swizzles are ignored (counted below) until real VkImageViews are built from them. */
        static unsigned depth, noted;
        uint32_t vop = xvk_u32(d), base = xvk_u32(d + 12);
        XvkImage *bim = NULL;

        if (depth < 8 && base && (vop == 7 || vop == 8 || vop == 0x1b)) {
            depth++;
            bim = xvk_get_image(s, task, base, dim);
            depth--;
        }
        if (bim && noted++ < 6) {
            gbpvg_logf(GBC_VK, GBL_INFO, "texture view ref=%u op=0x%x -> base ref=%u (format/range/swizzle ignored)",
                       ref, vop, base);
        }
        return bim;
    }
    if (e.object_type == GBPVG_OBJ_REF_TEXTURE) {
        struct gbpvg_res_reftex r;
        uint64_t sig;
        int multi = -1;                          /* -1 unknown, 0 single plane, 1 several planes */

        if (dim != 0 || !gbpvg_res_decode_reftex(d, dl, &r)) {
            return NULL;
        }
        sig = ((uint64_t)r.pixel_format << 48) ^ ((uint64_t)r.w << 24) ^ r.h;
        for (i = 0; i < XVK_MAX_IMAGES; i++) {
            if (x->img[i].used && x->img[i].by_surface && x->img[i].surface_id == r.surface_id) {
                if (x->img[i].sig == sig) {
                    x->img[i].exec_task = task;
                    x->img[i].ref = ref;
                    return &x->img[i];
                }
                if ((x->img[i].w != r.w || x->img[i].h != r.h) && multi == -1) {
                    struct gbpvg_res_backing mb;

                    multi = xvk_surface_backing(s, task, r.surface_id, &mb) && mb.nplanes > 1;
                }
                if (multi == 1 && (x->img[i].w != r.w || x->img[i].h != r.h)) {
                    continue;                  /* another plane of the same multi-plane IOSurface: keep its image */
                }
                {
                    /* The same IOSurface named with another pixel format (a typed alias of the same memory, e.g.
                     * R32Uint over BGRA8): keep ONE host image and let the binding code make a format-reinterpreting
                     * view. Only a size or texel-size change replaces the image. */
                    VkFormat af;
                    uint32_t abpp;
                    VkImageAspectFlags aasp;
                    bool aint;

                    if (x->img[i].w == r.w && x->img[i].h == r.h &&
                        xvk_map_format(r.pixel_format, &af, &abpp, &aasp, &aint) && abpp == x->img[i].bpp &&
                        aasp == VK_IMAGE_ASPECT_COLOR_BIT) {
                        x->img[i].exec_task = task;
                        x->img[i].ref = ref;
                        return &x->img[i];
                    }
                }
                gbpvg_logf(GBC_VK, GBL_INFO, "surface %u re-created: %ux%u fmt %u (%u B/px) -> %ux%u fmt %u", r.surface_id,
                           x->img[i].w, x->img[i].h, x->img[i].mtl_fmt, x->img[i].bpp, r.w, r.h, r.pixel_format);
                /* A recycled surface id: the old image may still be bound by work of this very operation, so it is
                 * orphaned (unreachable by surface id, evictable) rather than destroyed under its users. */
                x->img[i].surface_id = 0xffffffffu;
                break;
            }
        }
        slot = xvk_alloc_image_slot(x);
        if (!slot || !xvk_create_image(x, slot, r.pixel_format, r.w, r.h, 1, 0, 1)) {
            if (!x->warned_fmt) {
                x->warned_fmt = true;
                qemu_log_mask(LOG_UNIMP, "gb-pvg: xvk cannot create target surface=%u fmt=%u %ux%u\n",
                              r.surface_id, r.pixel_format, r.w, r.h);
            }
            return NULL;
        }
        slot->by_surface = true;
        slot->surface_id = r.surface_id;
        slot->task = XVK_NO_TASK;
        slot->exec_task = task;
        slot->ref = ref;
        slot->sig = sig;
        slot->stale = true;          /* first sampled/loaded use reads the guest's pages */
        return slot;
    }
    if (have_bt || e.object_type == GBPVG_OBJ_TEXTURE || e.object_type == GBPVG_OBJ_TEXTURE_GENMIPS) {
        struct gbpvg_res_texture t;
        uint64_t sig;
        uint32_t cw, ch, cd = 1;

        if (have_bt) {
            t = bt;
        }
        if (!have_bt && !gbpvg_res_decode_texture(d, dl, &t)) {
            gbpvg_logf(GBC_VK, GBL_WARN, "texture task=%u ref=%u not usable: descriptor decode failed (desc_len=%u)", task, ref, dl);
            return NULL;
        }
        if (!have_bt && t.tex_type <= 7) {
            /* the descriptor names the texture's real shape; the shader's declaration only picks the view */
            dim = t.tex_type <= 1 ? 1 : t.tex_type == 7 ? 2 : (t.tex_type == 5 || t.tex_type == 6) ? 3 : 0;
        }
        if ((t.samples > 1 && dim != 0) || dim > 3 ||
            (t.samples > 1 && !(t.samples == 2 || t.samples == 4 || t.samples == 8))) {
            gbpvg_logf(GBC_VK, GBL_WARN, "texture task=%u ref=%u not usable: %s (desc_len=%u dim=%u samples=%u)", task, ref,
                       dim > 3 ? "dimension (buffer) unsupported" : "descriptor decode failed or multisampled",
                       dl, dim, dim > 3 ? 0 : t.samples);
            return NULL;
        }
        cw = t.level[0].w;
        ch = t.level[0].h;
        if (dim == 1) {                       /* a 1D texture reports its size in either axis */
            cw = t.level[0].w * t.level[0].h;
            ch = 1;
        } else if (dim == 2) {
            cd = t.level[0].d ? t.level[0].d : 1;
        }
        {
            uint64_t stot = 0;
            uint32_t k;

            for (k = 0; k < t.levels && k < GBPVG_RES_MAX_MIPS; k++) {
                stot += t.level[k].size;
            }
            tex_layers = 1;
            if (!have_bt && dim != 2) {
                /* the layer count is declared by the descriptor: arrays carry arrayLength, a cube is six faces */
                if (t.tex_type == 1 || t.tex_type == 3) {
                    tex_layers = t.array_len > 1 ? t.array_len : 1;
                } else if (t.tex_type == 5) {
                    tex_layers = 6;
                } else if (t.tex_type == 6) {
                    tex_layers = 6 * (t.array_len > 1 ? t.array_len : 1);
                }
                if (tex_layers > 2048) {
                    tex_layers = 1;
                }
            }
        }
        sig = ((uint64_t)t.pixel_format << 48) ^ ((uint64_t)cw << 24) ^ ch ^
              ((uint64_t)t.levels << 40) ^ ((uint64_t)dim << 60) ^ ((uint64_t)cd << 32) ^ ((uint64_t)tex_layers << 52) ^ ((uint64_t)(t.samples > 1 ? t.samples : 1) << 56);
        tex_gva = t.gva;
        tex_nlv = t.levels;
        for (i = 0; i < t.levels && i < GBPVG_RES_MAX_MIPS; i++) {
            tex_lv[i].off = t.level[i].offset;
            tex_lv[i].stride = t.level[i].row_stride;
            tex_lv[i].w = t.level[i].w;
            tex_lv[i].h = t.level[i].h;
            tex_lv[i].d = t.level[i].d ? t.level[i].d : 1;
        }
        for (i = 0; i < XVK_MAX_IMAGES; i++) {
            if (x->img[i].used && !x->img[i].by_surface && x->img[i].task == task &&
                x->img[i].ref == ref && x->img[i].dim == dim) {
                if (x->img[i].sig == sig) {
                    if (x->img[i].gva != tex_gva) {          /* storage moved: re-read */
                        x->img[i].stale = true;
                    }
                    x->img[i].gva = tex_gva;
                    x->img[i].nlv = tex_nlv;
                    memcpy(x->img[i].lv, tex_lv, sizeof(tex_lv));
                    xvk_set_tswz(x, &x->img[i], &t);
                    return &x->img[i];
                }
                xvk_destroy_image(x, &x->img[i]);
                slot = &x->img[i];
                break;
            }
        }
        if (!slot) {
            slot = xvk_alloc_image_slot(x);
        }
        if (slot) {
            slot->layers = tex_layers;
            slot->samples = t.samples > 1 ? t.samples : 1;
        }
        if (dim == 3 || tex_layers > 1) {
            char hx[3 * 128 + 1];
            uint32_t q;

            for (q = 0; q < dl && q < 128; q++) {
                snprintf(hx + 3 * q, 4, "%02x ", d[q]);
            }
            gbpvg_logf(GBC_VK, GBL_INFO, "layered texture ref=%u dim=%u layers=%u alloc=%"PRIu64" desc: %s", ref, dim, tex_layers, t.alloc_size, hx);
        }
        if (!slot || !xvk_create_image(x, slot, t.pixel_format, cw, ch, t.levels, dim, cd)) {
            gbpvg_logf(GBC_VK, GBL_WARN, "cannot create texture task=%u ref=%u fmt=%u %ux%u dim=%u levels=%u layers=%u alloc=%"PRIu64" lv0size=%"PRIu64" (format unsupported or size)",
                       task, ref, t.pixel_format, cw, ch, dim, t.levels, tex_layers, t.alloc_size, t.level[0].size);
            return NULL;
        }
        slot->by_surface = false;
        slot->task = task;
        slot->ref = ref;
        slot->sig = sig;
        slot->gva = tex_gva;
        slot->nlv = tex_nlv;
        memcpy(slot->lv, tex_lv, sizeof(tex_lv));
        {
            /* slices are packed back to back: one slice is as long as its mip chain ends (cubes measured: 6 faces of
             * 64 B at +0/+64/..., while the allocation is rounded to a page) */
            uint64_t fp = 0;
            uint32_t k;

            for (k = 0; k < t.levels && k < GBPVG_RES_MAX_MIPS; k++) {
                if (t.level[k].offset + t.level[k].size > fp) {
                    fp = t.level[k].offset + t.level[k].size;
                }
            }
            slot->slice_stride = (tex_layers > 1 && fp) ? fp : t.alloc_size;
        }
        xvk_set_tswz(x, slot, &t);
        slot->storage = (uint8_t)(have_bt ? 0 : t.storage);
        slot->stale = slot->samples <= 1;          /* multisampled contents only ever come from rendering */
        return slot;
    }
    return NULL;
}

static VkClearValue xvk_clear_value(const XvkImage *im, const double *c, bool depth)
{
    VkClearValue v;

    memset(&v, 0, sizeof(v));
    if (depth) {
        v.depthStencil.depth = (float)c[0];
        v.depthStencil.stencil = 0;
    } else if (im->is_int) {
        v.color.uint32[0] = (uint32_t)c[0];
        v.color.uint32[1] = (uint32_t)c[1];
        v.color.uint32[2] = (uint32_t)c[2];
        v.color.uint32[3] = (uint32_t)c[3];
    } else {
        v.color.float32[0] = (float)c[0];
        v.color.float32[1] = (float)c[1];
        v.color.float32[2] = (float)c[2];
        v.color.float32[3] = (float)c[3];
    }
    return v;
}

/* ---- host buffers: mirrors of guest memory, refreshed when the guest wrote ---- */

static void xvk_destroy_buf(struct gbpvg_xvk *x, XvkBuf *b)
{
    struct XvkGarbage *g;

    if (!b->used) {
        return;
    }
    g = xvk_garbage_new(x);
    g->buf = b->buf;
    g->mem = b->mem;
    g->unmap = b->map != NULL;
    for (uint32_t bvi = 0; bvi < b->nbv && bvi < 4; bvi++) {
        g->bviews[bvi] = b->bv[bvi];
    }
    g_free(b->trk);
    memset(b, 0, sizeof(*b));
}

static XvkBuf *xvk_get_buffer_impl(GBPvgState *s, uint32_t task, uint32_t ref)
{
    struct gbpvg_xvk *x = s->xvk;
    uint8_t d[64];
    struct gbpvg_decode_object_entry e;
    struct gbpvg_res_buffer rb;
    uint32_t dl, i;
    XvkBuf *slot = NULL;
    uint64_t sig;

    dl = gbpvg_exec_fetch_desc(&s->decode, task, ref, d, sizeof(d), &e);
    if (!dl || e.object_type != GBPVG_OBJ_BUFFER || !gbpvg_res_decode_buffer(d, dl, &rb) ||
        rb.size == 0 || rb.size > XVK_MAX_BUF_BYTES) {
        return NULL;
    }
    sig = rb.size ^ (rb.gva * 0x9e3779b97f4a7c15ull);
    for (i = 0; i < XVK_MAX_BUFS; i++) {
        if (x->bufs[i].used && x->bufs[i].task == task && x->bufs[i].ref == ref) {
            if (x->bufs[i].sig == sig) {
                return &x->bufs[i];
            }
            xvk_destroy_buf(x, &x->bufs[i]);
            slot = &x->bufs[i];
            break;
        }
    }
    for (i = 0; !slot && i < XVK_MAX_BUFS; i++) {
        if (!x->bufs[i].used) {
            slot = &x->bufs[i];
        }
    }
    if (!slot) {
        gbpvg_logf(GBC_VK, GBL_WARN, "buffer table full (%u buffers): task=%u ref=%u size=%"PRIu64" cannot be mapped", XVK_MAX_BUFS,
                   task, ref, (uint64_t)rb.size);
    }
    if (slot) {
        VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        VkMemoryRequirements req;
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };

        bci.size = (rb.size + 15) & ~15ull;
        bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                    VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                    VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
                    VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(x->dev, &bci, NULL, &slot->buf) != VK_SUCCESS) {
            slot->buf = VK_NULL_HANDLE;
            return NULL;
        }
        vkGetBufferMemoryRequirements(x->dev, slot->buf, &req);
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = xvk_mem_type(x, req.memoryTypeBits,
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mai.memoryTypeIndex == UINT32_MAX ||
            vkAllocateMemory(x->dev, &mai, NULL, &slot->mem) != VK_SUCCESS ||
            vkBindBufferMemory(x->dev, slot->buf, slot->mem, 0) != VK_SUCCESS ||
            vkMapMemory(x->dev, slot->mem, 0, VK_WHOLE_SIZE, 0, (void **)&slot->map) != VK_SUCCESS) {
            if (slot->mem) vkFreeMemory(x->dev, slot->mem, NULL);
            vkDestroyBuffer(x->dev, slot->buf, NULL);
            memset(slot, 0, sizeof(*slot));
            return NULL;
        }
        memset(slot->map, 0, (size_t)bci.size);
        slot->used = true;
        slot->stale = true;
        slot->task = task;
        slot->ref = ref;
        slot->sig = sig;
        slot->size = rb.size;
        slot->gva = rb.gva;
        x->bufs_created++;
    }
    return slot;
}

static XvkBuf *xvk_get_buffer(GBPvgState *s, uint32_t task, uint32_t ref)
{
    struct gbpvg_xvk *x = s->xvk;
    uint64_t before = x->bufs_created;
    int64_t t0 = g_get_monotonic_time();
    XvkBuf *b = xvk_get_buffer_impl(s, task, ref);

    if (x->bufs_created != before) {
        x->t_bufcreate += g_get_monotonic_time() - t0;
        x->n_bufcreate += x->bufs_created - before;
    }
    return b;
}

static void xvk_buf_sync(GBPvgState *s, XvkBuf *b);
static void xvk_writeback_dirty_bufs(GBPvgState *s);

/* A texture_buffer binding: the guest names a buffer-backed texture (type 8, opcode 9, texture type 9 = TextureBuffer);
 * the shader reads/writes it as a texel buffer over that window of the buffer. */
static VkBufferView xvk_texel_view(GBPvgState *s, uint32_t task, uint32_t ref, bool storage, XvkBuf **buf_out)
{
    struct gbpvg_xvk *x = s->xvk;
    uint8_t d[96], bd[64];
    struct gbpvg_decode_object_entry e, be;
    struct gbpvg_res_buffer rb;
    XvkBuf *b;
    VkFormat vf;
    VkImageAspectFlags asp;
    uint32_t dl, bdl, bpp, mtl, i;
    bool is_int;
    uint64_t off, width, range;
    VkBufferViewCreateInfo bvi = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO };

    (void)storage;
    dl = gbpvg_exec_fetch_desc(&s->decode, task, ref, d, sizeof(d), &e);
    if (!dl || e.object_type != GBPVG_OBJ_TEXTURE_VIEW || dl < 64 || xvk_u32(d) != 9u) {
        return VK_NULL_HANDLE;
    }
    mtl = xvk_u32(d + 32) >> 16;
    width = xvk_u32(d + 36);
    off = xvk_u64(d + 16);
    b = xvk_get_buffer(s, task, xvk_u32(d + 12));
    bdl = gbpvg_exec_fetch_desc(&s->decode, task, xvk_u32(d + 12), bd, sizeof(bd), &be);
    if (!b || !bdl || !gbpvg_res_decode_buffer(bd, bdl, &rb) || !xvk_map_format(mtl, &vf, &bpp, &asp, &is_int) || !width) {
        return VK_NULL_HANDLE;
    }
    if (off >= b->size) {
        return VK_NULL_HANDLE;
    }
    range = width * bpp;
    if (off + range > b->size) {
        range = b->size - off;
    }
    if (b->prep_epoch != x->epoch) {
        b->prep_epoch = x->epoch;
        xvk_buf_sync(s, b);
    }
    *buf_out = b;
    for (i = 0; i < b->nbv; i++) {
        if (b->bvoff[i] == off && b->bvrange[i] == range && b->bvfmt[i] == vf) {
            return b->bv[i];
        }
    }
    if (b->nbv >= 4) {
        return VK_NULL_HANDLE;
    }
    bvi.buffer = b->buf;
    bvi.format = vf;
    if (x->min_texel_align && (off % x->min_texel_align)) {
        return VK_NULL_HANDLE;
    }
    bvi.offset = off;
    bvi.range = range;
    if (vkCreateBufferView(x->dev, &bvi, NULL, &b->bv[b->nbv]) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    b->bvoff[b->nbv] = off;
    b->bvrange[b->nbv] = range;
    b->bvfmt[b->nbv] = vf;
    return b->bv[b->nbv++];
}

static void gbpvg_dirty_selftest(GBPvgState *s);

/* Per-page dirty tracking (GBPVG_DIRTY): returns true when the buffer is now up to date without a full re-read.
 * Re-derives the host pages on every call (the guest owns the page tables, so a cached translation could be stale); when
 * they changed, or on the first call, the pages are armed BEFORE the caller's full read so a write racing it is reported
 * by the next scan instead of lost. */
static bool xvk_buf_sync_dirty(GBPvgState *s, XvkBuf *b)
{
    struct gbpvg_xvk *x = s->xvk;
    struct gbpvg_host_ranges cur;
    uint32_t i;
    uint64_t pages = 0, bytes = 0;

    if (x->dirty_selftest) {
        x->dirty_selftest = false;
        gbpvg_dirty_selftest(s);
    }
    if (!gbpvg_exec_task_host_ranges(&s->decode, b->task, b->gva, b->size, &cur)) {
        goto fail;
    }
    if (!x->dirty_gen) {
        x->dirty_gen = g_hash_table_new(g_direct_hash, g_direct_equal);
        x->dirty_watched = g_hash_table_new(g_direct_hash, g_direct_equal);
    }
    if (!b->trk || !b->synced_once || !gbpvg_hostranges_equal(&cur, b->trk)) {
        /* (Re)arm: only pages nobody watches yet. Re-arming a page another buffer shares would swallow its pending
         * write flag. The caller's full read follows, so writes racing it are reported by the next scan. */
        for (i = 0; i < cur.n; i++) {
            uint64_t pg, np = cur.r[i].len >> 12, run_start = 0, run_len = 0;

            for (pg = 0; pg <= np; pg++) {
                gpointer key = pg < np ? GUINT_TO_POINTER(0) : NULL;
                bool fresh = false;

                if (pg < np) {
                    uint64_t idx = ((uintptr_t)cur.r[i].host >> 12) + pg;

                    key = (gpointer)(uintptr_t)(idx + 1);
                    fresh = !g_hash_table_contains(x->dirty_watched, key);
                    if (fresh) {
                        g_hash_table_add(x->dirty_watched, key);
                    }
                }
                if (fresh) {
                    if (!run_len) {
                        run_start = pg;
                    }
                    run_len++;
                } else if (run_len) {
                    if (gbpvg_dirty_watch(x->dirty, cur.r[i].host + (run_start << 12), run_len << 12) < 0) {
                        goto fail;
                    }
                    run_len = 0;
                }
            }
        }
        if (!b->trk) {
            b->trk = g_new0(struct gbpvg_host_ranges, 1);
        }
        *b->trk = cur;
        b->trk_gen = x->dirty_gen_ctr;
        x->dirty_arms++;
        return false;
    }
    {
        uint64_t gen_new = x->dirty_gen_ctr + 1;
        bool any = false;

        for (i = 0; i < cur.n; i++) {
            gbpvg_dirty_region regs[256];
            int more = 0, n = gbpvg_dirty_scan(x->dirty, cur.r[i].host, cur.r[i].len, regs, 256, 1, &more);
            int k;

            x->dirty_scans++;
            if (n < 0 || more) {
                if (any) {
                    x->dirty_gen_ctr = gen_new;
                }
                return false;                  /* the full read covers every page; flags already consumed stay recorded */
            }
            for (k = 0; k < n; k++) {
                uint64_t pg;

                for (pg = regs[k].start >> 12; pg < (regs[k].end >> 12); pg++) {
                    g_hash_table_insert(x->dirty_gen, (gpointer)(uintptr_t)(pg + 1), (gpointer)(uintptr_t)gen_new);
                }
                any = true;
            }
        }
        if (any) {
            x->dirty_gen_ctr = gen_new;
        }
    }
    /* Copy every page of this buffer written after its own last sync: the flags are shared with the other buffers
     * that cover the same guest pages, so the decision uses the per-page generation, not the scan result. */
    if (x->dirty_gen_ctr != b->trk_gen) {
        for (i = 0; i < cur.n; i++) {
            uint64_t pg, np = cur.r[i].len >> 12;

            for (pg = 0; pg < np; pg++) {
                uint64_t idx = ((uintptr_t)cur.r[i].host >> 12) + pg;
                gpointer v = g_hash_table_lookup(x->dirty_gen, (gpointer)(uintptr_t)(idx + 1));
                uint64_t boff, blen, ps = (uint64_t)(uintptr_t)(cur.r[i].host + (pg << 12));

                if ((uint64_t)(uintptr_t)v > b->trk_gen) {
                    if (gbpvg_hostrange_to_buf(&cur.r[i], ps, ps + 4096u, b->size, &boff, &blen)) {
                        memcpy(b->map + boff, (uint8_t *)(uintptr_t)ps + (boff - (uint64_t)(cur.r[i].buf_off + (int64_t)(pg << 12))), blen);
                        bytes += blen;
                    }
                    pages++;
                }
            }
        }
    }
    b->trk_gen = x->dirty_gen_ctr;
    if (x->dirty_verify) {
        uint8_t *chk = g_malloc(b->size);

        if (gbpvg_exec_task_read(&s->decode, b->task, b->gva, chk, b->size)) {
            uint64_t first = UINT64_MAX, ndiff = 0, o;

            for (o = 0; o < b->size; o++) {
                if (chk[o] != b->map[o]) {
                    if (first == UINT64_MAX) {
                        first = o;
                    }
                    ndiff++;
                }
            }
            x->dirty_verified++;
            if (ndiff) {
                x->dirty_mismatch++;
                gbpvg_logf(GBC_VK, GBL_ERROR, "dirty VERIFY MISMATCH: task=%u ref=%u gva=0x%"PRIx64" size=%"PRIu64": %"PRIu64
                           " bytes differ, first at +%"PRIu64" (the tracker missed a guest write); using the real bytes",
                           b->task, b->ref, b->gva, b->size, ndiff, first);
                memcpy(b->map, chk, b->size);
            }
        }
        g_free(chk);
    }
    x->dirty_pages += pages;
    x->dirty_bytes_saved += b->size - bytes;
    if (!pages) {
        x->dirty_clean++;
    }
    b->stale = false;
    b->sync_cb = x->cb_epoch + 1;
    return true;
fail:
    b->trk_failed = true;
    g_free(b->trk);
    b->trk = NULL;
    x->dirty_fallbacks++;
    return false;
}

static void xvk_buf_sync_impl(GBPvgState *s, XvkBuf *b)
{
    struct gbpvg_xvk *x = s->xvk;
    uint64_t off = 0;

    static int force = -1, trust = -1;

    if (force < 0) {
        force = getenv("GBPVG_LAZY_BUF_SYNC") ? 0 : 1;   /* validity records miss suballocated uniform rewrites */
    }
    if (trust < 0) {
        trust = getenv("GBPVG_BUF_TRUST") ? 1 : 0;
    }
    if (b->gpu_dirty || b->sync_cb == x->cb_epoch + 1) {
        x->buf_skipped_sync++;                  /* the GPU owns the newer bytes / already copied in this command buffer */
        return;
    }
    if (trust && !b->stale && b->synced_once && b->size >= XVK_TRUST_BYTES) {
        /* opt-in (GBPVG_BUF_TRUST=1): the guest's validity records do NOT report CPU stores into shared buffers
         * (test 47_buffer_rewrite), so by default every command buffer re-reads the buffers it uses */
        x->buf_skipped_sync++;
        b->sync_cb = x->cb_epoch + 1;
        return;
    }
    if (!b->stale && !force) {
        return;
    }
    if (x->dirty && !b->trk_failed && b->size >= x->dirty_min && xvk_buf_sync_dirty(s, b)) {
        return;
    }
    if (!gbpvg_exec_task_read(&s->decode, b->task, b->gva, b->map, b->size)) {
        while (off < b->size) {            /* some page is unmapped: read what is there, the rest reads as zero */
            uint64_t chunk = 0x1000u - ((b->gva + off) & 0xfffu);

            if (chunk > b->size - off) {
                chunk = b->size - off;
            }
            if (!gbpvg_exec_task_read(&s->decode, b->task, b->gva + off, b->map + off, chunk)) {
                memset(b->map + off, 0, (size_t)chunk);
            }
            off += chunk;
        }
    }
    b->stale = false;
    b->synced_once = true;
    b->sync_cb = x->cb_epoch + 1;
    x->buf_uploads++;
    x->buf_bytes += b->size;
}

static void xvk_buf_sync(GBPvgState *s, XvkBuf *b)
{
    int64_t t0 = g_get_monotonic_time();

    xvk_buf_sync_impl(s, b);
    s->xvk->t_bufsync += g_get_monotonic_time() - t0;
}

/* ---- sampled textures ---------------------------------------------------------- */

static bool xvk_ensure_staging(struct gbpvg_xvk *x, VkDeviceSize need)
{
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryRequirements req;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };

    if (x->stg && x->stg_size >= need) {
        return true;
    }
    if (x->stg) {
        xvk_flush(x);
        vkDeviceWaitIdle(x->dev);
        vkUnmapMemory(x->dev, x->stg_mem);
        vkDestroyBuffer(x->dev, x->stg, NULL);
        vkFreeMemory(x->dev, x->stg_mem, NULL);
        x->stg = VK_NULL_HANDLE;
    }
    need = need < (8u << 20) ? (8u << 20) : need;
    bci.size = need;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(x->dev, &bci, NULL, &x->stg) != VK_SUCCESS) {
        x->stg = VK_NULL_HANDLE;
        return false;
    }
    vkGetBufferMemoryRequirements(x->dev, x->stg, &req);
    mai.allocationSize = req.size;
    /* Prefer CACHED memory: reading write-combined/uncached host memory runs at tens of MB/s, which made a
     * 1080p readback cost ~500 ms and stalled the guest on every present. Cached needs an explicit invalidate. */
    mai.memoryTypeIndex = xvk_mem_type(x, req.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    x->rb_cached = mai.memoryTypeIndex != UINT32_MAX;
    if (!x->rb_cached) {
        mai.memoryTypeIndex = xvk_mem_type(x, req.memoryTypeBits,
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    }
    if (mai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(x->dev, &mai, NULL, &x->stg_mem) != VK_SUCCESS ||
        vkBindBufferMemory(x->dev, x->stg, x->stg_mem, 0) != VK_SUCCESS ||
        vkMapMemory(x->dev, x->stg_mem, 0, VK_WHOLE_SIZE, 0, (void **)&x->stg_map) != VK_SUCCESS) {
        return false;
    }
    x->stg_size = need;
    return true;
}

/* Copy the guest's pixels for every mip level into the host image. */
static bool xvk_upload_texture(GBPvgState *s, XvkImage *im, uint32_t task)
{
    struct gbpvg_xvk *x = s->xvk;
    VkBufferImageCopy regions[GBPVG_RES_MAX_MIPS * 64];
    VkDeviceSize total = 0, pos = 0;
    uint32_t l, row, sl, nreg, la, nla, nr = 0;

    if (im->bpp == 0 || (im->aspect != VK_IMAGE_ASPECT_COLOR_BIT) || im->nlv == 0) {
        return false;
    }
    /* 2D: every mip level. 1D/3D variants carry level 0 only. Array textures: every layer. */
    nreg = (im->dim == 0 || im->dim == 3) ? (im->nlv < im->levels ? im->nlv : im->levels) : 1;
    nla = (im->dim != 2 && im->layers > 1 && im->layers <= 64) ? im->layers : 1;
    for (l = 0; l < nreg; l++) {
        uint32_t w = im->dim == 1 ? im->w : im->lv[l].w;
        uint32_t h = im->dim == 1 ? 1 : im->lv[l].h;
        uint32_t d = im->dim == 2 ? im->depth : 1;

        total += (VkDeviceSize)((w + im->block - 1) / im->block) * im->bpp * ((h + im->block - 1) / im->block) * d * nla;
    }
    if (total == 0 || total > (512ull << 20) || !xvk_ensure_staging(x, total)) {
        return false;
    }
    memset(regions, 0, sizeof(regions));
    for (la = 0; la < nla; la++) {
    for (l = 0; l < nreg; l++) {
        uint32_t w = im->dim == 1 ? im->w : im->lv[l].w;
        uint32_t h = im->dim == 1 ? 1 : im->lv[l].h;
        uint32_t d = im->dim == 2 ? im->depth : 1;
        uint32_t src_rows = im->dim == 1 ? im->lv[0].h : (h + im->block - 1) / im->block;   /* a 1D texture may be stored as rows */
        uint32_t src_w = im->dim == 1 ? im->lv[0].w : w;
        uint64_t rowbytes = (uint64_t)((src_w + im->block - 1) / im->block) * im->bpp;
        uint64_t slice_pitch = im->lv[l].stride * (uint64_t)src_rows;
        uint64_t start = pos;

        for (sl = 0; sl < d; sl++) {
            for (row = 0; row < src_rows; row++) {
                uint8_t *dst = x->stg_map + pos;

                if (!gbpvg_exec_task_read(&s->decode, task,
                                          im->gva + la * im->slice_stride + im->lv[l].off + sl * slice_pitch +
                                          (uint64_t)row * im->lv[l].stride, dst, rowbytes)) {
                    memset(dst, 0, (size_t)rowbytes);
                }
                pos += rowbytes;
            }
        }
        regions[nr].bufferOffset = start;
        regions[nr].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        regions[nr].imageSubresource.mipLevel = l;
        regions[nr].imageSubresource.baseArrayLayer = la;
        regions[nr].imageSubresource.layerCount = 1;
        regions[nr].imageExtent.width = w;
        regions[nr].imageExtent.height = h;
        regions[nr].imageExtent.depth = d;
        nr++;
    }
    }
    xvk_cmd_begin(x);
    xvk_barrier(x, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(x->cb, x->stg, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, nr, regions);
    xvk_flush(x);                           /* the staging buffer is reused by the next upload */
    im->stale = false;
    x->tex_uploads++;
    x->tex_bytes += total;
    if (im->w >= 512 || im->h >= 512) {
        gbpvg_logf(GBC_VK, GBL_INFO, "texture upload task=%u ref=%u %ux%u layers=%u fmt=%u bytes=%"PRIu64,
                   im->task, im->ref, im->w, im->h, nla, im->mtl_fmt, (uint64_t)total);
    }
    return true;
}

/* IOSurface-backed targets/textures (type-5 refs): the pixels live in guest pages named by
 * the type-4 backing object at object-list slot `surface_id`. */
static bool xvk_upload_surface(GBPvgState *s, XvkImage *im)
{
    struct gbpvg_xvk *x = s->xvk;
    uint8_t d[256];
    struct gbpvg_decode_object_entry e;
    struct gbpvg_res_backing bk;
    uint32_t cand[2] = { 0, im->exec_task }, c, dl, row, pl;
    uint64_t rowbytes, base, bpr;
    VkBufferImageCopy reg;
    uint32_t found_task = 0;
    bool found = false;

    if (im->bpp == 0 || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
        return false;
    }
    for (c = 0; c < 2 && !found; c++) {
        dl = gbpvg_exec_fetch_desc(&s->decode, cand[c], im->surface_id, d, sizeof(d), &e);
        if (dl && e.object_type == GBPVG_OBJ_BACKING && gbpvg_res_decode_backing(d, dl, &bk)) {
            found = true;
            found_task = cand[c];
        }
    }
    if (!found) {
        x->surf_backing_missing++;
        im->stale = false;                   /* nothing to read: do not retry every draw */
        return false;
    }
    rowbytes = (uint64_t)im->w * im->bpp;
    pl = xvk_plane_for(&bk, im->w, im->h);
    bpr = bk.plane[pl].bytes_per_row ? bk.plane[pl].bytes_per_row : rowbytes;
    base = ((uint64_t)bk.pfn << 12) + bk.plane[pl].offset;
    if (!xvk_ensure_staging(x, rowbytes * im->h)) {
        return false;
    }
    for (row = 0; row < im->h; row++) {
        uint8_t *dst = x->stg_map + (uint64_t)row * rowbytes;

        if (!gbpvg_exec_task_read(&s->decode, found_task, base + (uint64_t)row * bpr, dst, rowbytes)) {
            memset(dst, 0, (size_t)rowbytes);
        }
    }
    memset(&reg, 0, sizeof(reg));
    reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    reg.imageSubresource.layerCount = 1;
    reg.imageExtent.width = im->w;
    reg.imageExtent.height = im->h;
    reg.imageExtent.depth = 1;
    xvk_cmd_begin(x);
    xvk_barrier(x, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(x->cb, x->stg, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    xvk_flush(x);
    im->stale = false;
    x->surf_uploads++;
    x->tex_bytes += rowbytes * im->h;
    return true;
}

static bool xvk_upload_any(GBPvgState *s, XvkImage *im, uint32_t task)
{
    struct gbpvg_xvk *x = s->xvk;
    int64_t u0 = g_get_monotonic_time();
    bool ok = im->by_surface ? xvk_upload_surface(s, im) : xvk_upload_texture(s, im, task);

    x->t_upload += g_get_monotonic_time() - u0;

    if (ok && x->dump_dir[0] && x->upload_dumps < 80 && im->dim == 0 && im->aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
        char nm[128];

        snprintf(nm, sizeof(nm), "upload%03"PRIu64"_%s_t%u_r%u_%ux%u_fmt%u", x->upload_dumps++,
                 im->by_surface ? "surface" : "tex", task, im->ref, im->w, im->h, im->mtl_fmt);
        xvk_dump_image(x, im, x->dump_dir, nm);
    }
    return ok;
}

/* Texture swizzle (wide descriptor, MTLTextureSwizzle). A non-identity swizzle on the guest texture is carried on the
 * XvkImage and becomes the VkComponentMapping of every SAMPLED view; storage/attachment views stay identity. A texture-view
 * record's own swizzle composes on top of it (Metal applies the view's swizzle to the base texture's swizzled channels)
 * and the A8Unorm default (0,0,0,a) is the innermost mapping. */
static VkComponentSwizzle xvk_swz(uint8_t m);

static bool xvk_tswz_nonid(bool has, const uint8_t *s)
{
    return has && !(s[0] == 2 && s[1] == 3 && s[2] == 4 && s[3] == 5) && s[0] <= 5 && s[1] <= 5 && s[2] <= 5 && s[3] <= 5;
}

/* Record the descriptor's swizzle on the image; a change retires the cached sampled views (re-made on next use). */
static void xvk_set_tswz(struct gbpvg_xvk *x, XvkImage *im, const struct gbpvg_res_texture *t)
{
    bool nid = xvk_tswz_nonid(t->has_swizzle, t->swizzle);
    uint8_t ns[4] = { 2, 3, 4, 5 };

    if (nid) {
        memcpy(ns, t->swizzle, 4);
    }
    if (nid == im->has_tswz && (!nid || !memcmp(ns, im->tswz, 4))) {
        return;
    }
    if (im->sview[0] || im->sview[1] || im->nvcache) {
        struct XvkGarbage *g = xvk_garbage_new(x);

        g->views[1] = im->sview[0];
        g->views[2] = im->sview[1];
        for (uint32_t vi = 0; vi < im->nvcache && vi < 6; vi++) {
            g->cviews[vi] = im->vcache[vi].v;
        }
        im->sview[0] = im->sview[1] = VK_NULL_HANDLE;
        memset(im->vcache, 0, sizeof(im->vcache));
        im->nvcache = 0;
    }
    im->has_tswz = nid;
    memcpy(im->tswz, ns, 4);
    gbpvg_logf(GBC_VK, GBL_INFO, "texture swizzle ref=%u fmt=%u: %u%u%u%u (%s)", im->ref, im->mtl_fmt, ns[0], ns[1], ns[2], ns[3],
               nid ? "applied to sampled views" : "identity");
}

/* Mapping for a sampled view. `a8`: the base is an A8Unorm sample (0,0,0,a). `vs`: the view record's swizzle or NULL. */
static void xvk_view_components(const XvkImage *im, bool storage, bool a8, const uint8_t *vs, VkComponentMapping *out)
{
    VkComponentSwizzle eff[4] = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A };
    VkComponentSwizzle res[4];
    uint32_t c;
    bool any = false;

    if (a8) {
        eff[0] = eff[1] = eff[2] = VK_COMPONENT_SWIZZLE_ZERO;
        eff[3] = VK_COMPONENT_SWIZZLE_R;
        any = true;
    }
    if (!storage && im->has_tswz) {
        VkComponentSwizzle base[4];

        memcpy(base, eff, sizeof(base));
        for (c = 0; c < 4; c++) {
            eff[c] = im->tswz[c] <= 1 ? xvk_swz(im->tswz[c]) : base[im->tswz[c] - 2];
        }
        any = true;
    }
    if (vs) {
        for (c = 0; c < 4; c++) {
            res[c] = vs[c] <= 1 ? xvk_swz(vs[c]) : eff[(vs[c] > 5 ? 5 : vs[c]) - 2];
        }
        memcpy(eff, res, sizeof(eff));
        any = true;
    }
    if (any) {
        out->r = eff[0]; out->g = eff[1]; out->b = eff[2]; out->a = eff[3];
    }
}

/* View for sampling: the type follows the image's shape and whether the shader arrays it. */
static VkImageView xvk_sampled_view(struct gbpvg_xvk *x, XvkImage *im, bool arrayed)
{
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    int k = arrayed ? 1 : 0;

    if (im->sview[k]) {
        return im->sview[k];
    }
    vci.image = im->img;
    vci.viewType = im->dim == 1 ? (arrayed ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                 : im->dim == 2 ? VK_IMAGE_VIEW_TYPE_3D
                 : im->dim == 3 ? (arrayed ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE)
                 : (arrayed ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
    vci.format = im->fmt;
    vci.subresourceRange.aspectMask = (im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                                                : im->aspect;
    vci.subresourceRange.levelCount = im->levels;
    vci.subresourceRange.layerCount = im->dim == 3 ? (arrayed ? im->layers : 6) : ((arrayed && im->dim != 2 && im->layers > 1) ? im->layers : 1);
    xvk_view_components(im, false, im->mtl_fmt == 1 /* Metal A8Unorm samples as (0, 0, 0, a) */, NULL, &vci.components);
    if (vkCreateImageView(x->dev, &vci, NULL, &im->sview[k]) != VK_SUCCESS) {
        im->sview[k] = VK_NULL_HANDLE;
    }
    if (getenv("GBPVG_GC_TRACE")) {
        fprintf(stderr, "GCTRACE create sview %p image %p gen %"PRIu64"\n", (void *)im->sview[k], (void *)im, im->gen);
    }
    return im->sview[k];
}

/* The view parameters of a texture-view object (or valid=false for a plain texture). Wire layout, header
 * included: +8 object_ref, +12 base_texture_ref, +16 u16 format, [+18 u16 type, +20/+28 u64 level base/count,
 * +36/+44 u64 slice base/count, +52 swizzle r,g,b,a]. */
/* An IOSurface-backed ref texture whose declared pixel format differs from the host image's: bind it through a
 * format-reinterpreting view. */
static bool xvk_surface_alias_key(GBPvgState *s, uint32_t task, uint32_t ref, const XvkImage *im, XvkViewKey *k)
{
    uint8_t d[96];
    struct gbpvg_decode_object_entry e;
    struct gbpvg_res_reftex r;
    uint32_t dl = gbpvg_exec_fetch_desc(&s->decode, task, ref, d, sizeof(d), &e);

    memset(k, 0, sizeof(*k));
    if (!im || !im->by_surface || !dl || e.object_type != GBPVG_OBJ_REF_TEXTURE || !gbpvg_res_decode_reftex(d, dl, &r) ||
        r.pixel_format == im->mtl_fmt) {
        return false;
    }
    k->valid = true;
    k->fmt = (uint16_t)r.pixel_format;
    k->swz[0] = 2; k->swz[1] = 3; k->swz[2] = 4; k->swz[3] = 5;
    return true;
}

static bool xvk_view_key(GBPvgState *s, uint32_t task, uint32_t ref, XvkViewKey *k, uint32_t *base_ref)
{
    uint8_t d[96];
    struct gbpvg_decode_object_entry e;
    uint32_t dl = gbpvg_exec_fetch_desc(&s->decode, task, ref, d, sizeof(d), &e);
    uint32_t op;

    memset(k, 0, sizeof(*k));
    if (!dl || e.object_type != GBPVG_OBJ_TEXTURE_VIEW || dl < 18) {
        return false;
    }
    op = xvk_u32(d);
    if (op != 7 && op != 8 && op != 0x1b) {
        return false;
    }
    *base_ref = xvk_u32(d + 12);
    {
        static unsigned seen;

        if (seen++ < 6) {
            gbpvg_logf(GBC_VK, GBL_INFO, "view record op=0x%x len=%u desc_len=%u tail=%02x%02x%02x%02x %02x%02x%02x%02x", op,
                       xvk_u32(d + 4), dl, d[dl > 56 ? 52 : 44], d[dl > 56 ? 53 : 45], d[dl > 56 ? 54 : 46], d[dl > 56 ? 55 : 47],
                       dl > 52 ? d[52] : 0, dl > 53 ? d[53] : 0, dl > 54 ? d[54] : 0, dl > 55 ? d[55] : 0);
        }
    }
    k->valid = true;
    k->fmt = xvk_u16(d + 16);
    k->swz[0] = 2; k->swz[1] = 3; k->swz[2] = 4; k->swz[3] = 5;
    if ((op == 8 || op == 0x1b) && dl >= 52) {
        k->type = xvk_u16(d + 18);
        k->level_base = (uint32_t)xvk_u64(d + 20);
        k->level_count = (uint32_t)xvk_u64(d + 28);
        k->slice_base = (uint32_t)xvk_u64(d + 36);
        k->slice_count = (uint32_t)xvk_u64(d + 44);
        k->has_range = true;
    }
    if (op == 0x1b && dl >= 56) {
        memcpy(k->swz, d + 52, 4);
        k->has_swz = k->swz[0] != 2 || k->swz[1] != 3 || k->swz[2] != 4 || k->swz[3] != 5;
    }
    return true;
}

static VkComponentSwizzle xvk_swz(uint8_t m)
{
    switch (m) {
    case 0: return VK_COMPONENT_SWIZZLE_ZERO;
    case 1: return VK_COMPONENT_SWIZZLE_ONE;
    case 2: return VK_COMPONENT_SWIZZLE_R;
    case 3: return VK_COMPONENT_SWIZZLE_G;
    case 4: return VK_COMPONENT_SWIZZLE_B;
    default: return VK_COMPONENT_SWIZZLE_A;
    }
}

/* How many layers of `im` a layered pass of `layers` layers can address. */
static uint32_t xvk_att_layers(const XvkImage *im, uint32_t layers)
{
    if (im->dim == 2 || im->samples > 1 || im->layers <= 1 || layers <= 1) {
        return 1;
    }
    return layers > im->layers ? im->layers : layers;
}

/* A single-level 2D (or 2D array) view of one mip level / array slice / 3D plane, for use as a render attachment. */
static VkImageView xvk_att_view(struct gbpvg_xvk *x, XvkImage *im, uint32_t level, uint32_t slice, uint32_t layers)
{
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    uint32_t i;

    if (level >= im->levels) {
        level = 0;
    }
    if (layers < 1) {
        layers = 1;
    }
    layers = xvk_att_layers(im, layers);
    if (im->dim != 2 && (im->layers <= 1 || slice + layers > im->layers)) {
        slice = im->layers <= 1 ? 0 : (slice < im->layers ? slice : 0);
        if (slice + layers > im->layers) {
            slice = 0;
        }
    }
    if (level == 0 && slice == 0 && layers == 1 && im->dim != 2 && im->dim != 3 && im->layers <= 1) {
        return im->view;
    }
    for (i = 0; i < im->naview; i++) {
        if (im->alevel[i] == level && im->aslice[i] == slice && im->alayers[i] == layers) {
            return im->aview[i];
        }
    }
    if (im->naview >= 6) {
        return im->view;
    }
    vci.image = im->img;
    vci.viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    vci.format = im->fmt;
    vci.subresourceRange.aspectMask = im->aspect;
    vci.subresourceRange.baseMipLevel = level;
    vci.subresourceRange.levelCount = 1;
    vci.subresourceRange.baseArrayLayer = slice;
    vci.subresourceRange.layerCount = layers;
    if (vkCreateImageView(x->dev, &vci, NULL, &im->aview[im->naview]) != VK_SUCCESS) {
        return im->view;
    }
    im->alevel[im->naview] = (uint16_t)level;
    im->aslice[im->naview] = (uint16_t)slice;
    im->alayers[im->naview] = (uint16_t)layers;
    return im->aview[im->naview++];
}

/* A cached VkImageView of `im` for a texture-view object. The view type follows what the shader declares
 * (`arrayed`), the format, mip/slice ranges and swizzle follow the guest's view record. */
static VkImageView xvk_view_for(struct gbpvg_xvk *x, XvkImage *im, bool arrayed, const XvkViewKey *k)
{
    VkImageViewCreateInfo vci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkFormat vf;
    uint32_t bpp, lv, ll, sl, sc, i;
    VkImageAspectFlags asp;
    bool is_int;

    for (i = 0; i < im->nvcache; i++) {
        if (im->vcache[i].arrayed == arrayed && !memcmp(&im->vcache[i].k, k, sizeof(*k))) {
            return im->vcache[i].v;
        }
    }
    if (im->nvcache >= 6) {
        return xvk_sampled_view(x, im, arrayed);          /* cache full: fall back to the base view */
    }
    if (k->fmt == 0xffff || !xvk_map_format(k->fmt, &vf, &bpp, &asp, &is_int) || (asp & ~VK_IMAGE_ASPECT_COLOR_BIT)) {
        vf = im->fmt;
    }
    lv = k->has_range ? k->level_base : 0;
    ll = k->has_range ? k->level_count : im->levels;
    sl = k->has_range ? k->slice_base : 0;
    sc = k->has_range ? k->slice_count : (im->layers > 1 ? im->layers : 1);
    if (lv >= im->levels) { lv = 0; }
    if (ll == 0 || lv + ll > im->levels) { ll = im->levels - lv; }
    if (im->layers > 1) {
        if (sl >= im->layers) { sl = 0; }
        if (sc == 0 || sl + sc > im->layers) { sc = im->layers - sl; }
    } else {
        sl = 0; sc = 1;
    }
    vci.image = im->img;
    vci.viewType = im->dim == 1 ? (arrayed ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D)
                 : im->dim == 2 ? VK_IMAGE_VIEW_TYPE_3D
                 : im->dim == 3 ? (arrayed ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE)
                 : (arrayed ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
    vci.format = vf;
    vci.subresourceRange.aspectMask = im->aspect;
    vci.subresourceRange.baseMipLevel = lv;
    vci.subresourceRange.levelCount = ll;
    vci.subresourceRange.baseArrayLayer = sl;
    vci.subresourceRange.layerCount = im->dim == 3 ? (arrayed ? sc : 6) : ((arrayed && im->dim != 2) ? sc : 1);
    xvk_view_components(im, k->storage, !k->has_swz && k->fmt == 1 /* A8Unorm samples as (0, 0, 0, a) */,
                        k->has_swz ? k->swz : NULL, &vci.components);
    gbpvg_logf(GBC_VK, GBL_INFO, "texture view created: fmt %u->vk %d type %u levels %u+%u slices %u+%u swz %u%u%u%u (has_swz=%d) arrayed=%d",
               k->fmt, (int)vf, k->type, lv, ll, sl, sc, k->swz[0], k->swz[1], k->swz[2], k->swz[3], k->has_swz, arrayed);
    im->vcache[im->nvcache].k = *k;
    im->vcache[im->nvcache].arrayed = arrayed;
    if (vkCreateImageView(x->dev, &vci, NULL, &im->vcache[im->nvcache].v) != VK_SUCCESS) {
        im->vcache[im->nvcache].v = VK_NULL_HANDLE;
        gbpvg_logf(GBC_VK, GBL_WARN, "texture view (fmt %u -> vk %d, levels %u+%u, slices %u+%u) rejected by Vulkan",
                   k->fmt, (int)vf, lv, ll, sl, sc);
        return xvk_sampled_view(x, im, arrayed);
    }
    return im->vcache[im->nvcache++].v;
}


/* ---- samplers ------------------------------------------------------------------- */

static VkSamplerAddressMode xvk_addr(uint32_t m)
{
    switch (m) {
    case 1: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    case 2: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 3: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4: case 5: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}


/* Vulkan: maxLod 0 forces magFilter even when minifying; 0.25 lets minFilter apply (VkSamplerCreateInfo spec note).
 * GBPVG_NO_MINLOD_FIX=1 restores the old behaviour (suite test 64 must then fail). */
static float xvk_nomip_maxlod(void)
{
    static int off = -1;
    if (off < 0) {
        off = getenv("GBPVG_NO_MINLOD_FIX") != NULL;
    }
    return off ? 0.0f : 0.25f;
}

static VkSampler xvk_get_sampler(GBPvgState *s, uint32_t task, uint32_t ref)
{
    struct gbpvg_xvk *x = s->xvk;
    uint8_t d[64];
    struct gbpvg_decode_object_entry e;
    struct gbpvg_res_sampler sd;
    uint32_t dl, i;
    XvkSampler *slot = NULL;
    uint64_t sig;
    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };

    dl = gbpvg_exec_fetch_desc(&s->decode, task, ref, d, sizeof(d), &e);
    if (!dl || e.object_type != GBPVG_OBJ_SERIALIZER || !gbpvg_res_decode_sampler(d, dl, &sd)) {
        return VK_NULL_HANDLE;
    }
    sig = ((uint64_t)sd.state << 8) ^ 0x5a;
    for (i = 0; i < XVK_MAX_SAMPLERS; i++) {
        if (x->smps[i].used && x->smps[i].task == task && x->smps[i].ref == ref &&
            x->smps[i].sig == sig) {
            return x->smps[i].smp;
        }
        if (!slot && !x->smps[i].used) {
            slot = &x->smps[i];
        }
    }
    if (!slot) {
        return VK_NULL_HANDLE;
    }
    if (x->samplers_created < 40) {
        gbpvg_logf(GBC_VK, GBL_INFO, "sampler task=%u ref=%u state=0x%08x raw=%08x %08x %08x %08x %08x %08x %08x lod=%g..%g",
                   task, ref, sd.state, xvk_u32(d), xvk_u32(d + 4), xvk_u32(d + 8), xvk_u32(d + 12), xvk_u32(d + 16),
                   xvk_u32(d + 20), xvk_u32(d + 24), sd.lod_min, sd.lod_max);
    }
    if (getenv("GBPVG_SAMPLER_LOG")) {          /* every sampler, unthrottled, to launcher.log: pixel coords? address modes? */
        fprintf(stderr, "SAMPLER task=%u ref=%u state=0x%08x pixel=%d min=%u mag=%u mip=%u addr=%u,%u,%u border=%u aniso=%u cmp=%u lod=%g..%g\n",
                task, ref, sd.state, !sd.normalized, sd.min_filter, sd.mag_filter, sd.mip_filter, sd.addr_s, sd.addr_t, sd.addr_r,
                sd.border, sd.aniso, sd.compare, sd.lod_min, sd.lod_max);
    }
    sci.minFilter = sd.min_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci.magFilter = sd.mag_filter ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sci.mipmapMode = sd.mip_filter == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = xvk_addr(sd.addr_s);
    sci.addressModeV = xvk_addr(sd.addr_t);
    sci.addressModeW = xvk_addr(sd.addr_r);
    sci.minLod = sd.mip_filter ? sd.lod_min : 0.0f;
    sci.maxLod = sd.mip_filter ? (sd.lod_max > 1000.0f ? VK_LOD_CLAMP_NONE : sd.lod_max) : xvk_nomip_maxlod();
    if (!sd.normalized) {              /* Metal coord::pixel: texel units, 0..width */
        sci.unnormalizedCoordinates = VK_TRUE;
        sci.magFilter = sci.minFilter;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.minLod = sci.maxLod = 0.0f;
        if (sci.addressModeU != VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) {
            sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        }
        if (sci.addressModeV != VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) {
            sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        }
        sd.compare = 0;
    } else if (sd.aniso > 1 && x->max_aniso > 1.0f) {
        sci.anisotropyEnable = VK_TRUE;
        sci.maxAnisotropy = (float)sd.aniso < x->max_aniso ? (float)sd.aniso : x->max_aniso;
    }
    sci.borderColor = sd.border == 2 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE :
                      sd.border == 1 ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (sd.compare) {
        static const VkCompareOp ops[8] = {
            VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_LESS_OR_EQUAL,
            VK_COMPARE_OP_GREATER, VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL,
            VK_COMPARE_OP_ALWAYS };
        sci.compareEnable = VK_TRUE;
        sci.compareOp = ops[sd.compare & 7];
    }
    if (vkCreateSampler(x->dev, &sci, NULL, &slot->smp) != VK_SUCCESS) {
        slot->smp = VK_NULL_HANDLE;
        return VK_NULL_HANDLE;
    }
    slot->used = true;
    slot->task = task;
    slot->ref = ref;
    slot->sig = sig;
    x->samplers_created++;
    return slot->smp;
}

/* ---- coherence hooks ------------------------------------------------------------- */

static void gbpvg_xvk_resource_validity(void *ctx, uint32_t task, uint32_t ref, uint32_t quad)
{
    GBPvgState *s = ctx;
    struct gbpvg_xvk *x = s->xvk;
    uint32_t i;

    /* byte 0 clear_host_valid, byte 3 set_guest_valid: the guest CPU wrote it */
    if (!(quad & 0x000000ffu) && !(quad & 0xff000000u)) {
        return;
    }
    for (i = 0; i < XVK_MAX_BUFS; i++) {
        if (x->bufs[i].used && x->bufs[i].task == task && x->bufs[i].ref == ref) {
            x->bufs[i].stale = true;
        }
    }
    for (i = 0; i < XVK_MAX_IMAGES; i++) {
        if (x->img[i].used && x->img[i].ref == ref &&
            (x->img[i].by_surface ? x->img[i].exec_task == task : x->img[i].task == task) &&
            !x->img[i].host_written) {     /* host copy is authoritative; guest pages were never written */
            x->img[i].stale = true;
        }
    }
}

/* Ask for both shaders of a pipeline as soon as a draw names it, so translation
 * overlaps with everything else the guest is doing. */
static void xvk_pipeline_prefetch(GBPvgState *s, uint32_t task, uint32_t pipe_ref)
{
    uint8_t d[4096];
    struct gbpvg_decode_object_entry e;
    struct gbpvg_res_pipeline pd;
    uint32_t dl;

    dl = gbpvg_exec_fetch_desc(&s->decode, task, pipe_ref, d, sizeof(d), &e);
    if (!dl || e.object_type != GBPVG_OBJ_SERIALIZER || !gbpvg_res_decode_render_pipeline(d, dl, &pd)) {
        return;
    }
    if (pd.vertex_fn) {
        xsh_request(s, task, pd.vertex_fn);
    }
    if (pd.fragment_fn) {
        xsh_request(s, task, pd.fragment_fn);
    }
}

/* ---- passes: recorded, then executed at end_pass ------------------------------------ */

static void gbpvg_xvk_begin_pass(void *ctx, uint32_t task, const struct gbpvg_pass_state *st)
{
    GBPvgState *s = ctx;
    struct gbpvg_xvk *x = s->xvk;

    x->pass0 = *st;
    x->pass_task = task;
    x->ndraws = 0;
    x->pass_open = true;
    x->passes++;
}

static void gbpvg_xvk_draw(void *ctx, uint32_t task, const struct gbpvg_pass_state *st,
                           const struct gbpvg_draw *d)
{
    GBPvgState *s = ctx;
    struct gbpvg_xvk *x = s->xvk;

    if (!x->pass_open) {
        return;
    }
    if (st->pipeline_ref && st->pipeline_ref != x->last_pipe_ref) {
        xvk_pipeline_prefetch(s, task, st->pipeline_ref);
        x->last_pipe_ref = st->pipeline_ref;
    }
    if (x->ndraws >= XVK_MAX_PASS_DRAWS) {
        x->draws_dropped++;
        return;
    }
    if (x->ndraws == x->draw_cap) {
        x->draw_cap = x->draw_cap ? x->draw_cap * 2 : 256;
        x->rec = g_realloc(x->rec, (size_t)x->draw_cap * sizeof(XvkDraw));
    }
    x->rec[x->ndraws].st = *st;
    x->rec[x->ndraws].d = *d;
    x->ndraws++;
    x->draws_recorded++;
}

/* Count and describe a reference that could not be resolved to a host resource. */
static void xvk_note_unresolved(GBPvgState *s, uint32_t task, uint32_t ref, const char *what)
{
    uint8_t d[64];
    struct gbpvg_decode_object_entry e;
    uint32_t dl = gbpvg_exec_fetch_desc(&s->decode, task, ref, d, sizeof(d), &e);

    s->xvk->res_unresolved++;
    if (!dl) {
        const struct gbpvg_task_root *tr = task < GBPVG_MAX_EXEC_TASKS ? &s->decode.exec_task_roots[task] : NULL;
        uint64_t entry_gva = tr ? ((uint64_t)tr->object_list_pfn << 12) + (uint64_t)ref * 12u : 0, gpa = 0;
        bool xl = tr && tr->object_list_pfn && gbpvg_decode_task_translate(&s->decode, task, entry_gva, &gpa);
        struct gbpvg_decode_object_entry oe;
        bool entry_ok = gbpvg_decode_resolve_object_entry(&s->decode, task, ref, &oe);

        gbpvg_logf(GBC_VK, GBL_WARN, "unresolved %s: task=%u ref=%u not readable (object_list_pfn=0x%x "
                   "count=%u entry_translates=%d entry_ok=%d type=%u desc_len=%u desc_gva=0x%"PRIx64")",
                   what, task, ref, tr ? tr->object_list_pfn : 0, tr ? tr->object_list_count : 0, xl,
                   entry_ok, entry_ok ? oe.object_type : 0, entry_ok ? oe.descriptor_length : 0,
                   entry_ok ? oe.descriptor_gva : 0);
    } else {
        struct gbpvg_res_buffer rb;
        bool isbuf = e.object_type == GBPVG_OBJ_BUFFER && gbpvg_res_decode_buffer(d, dl, &rb);

        gbpvg_logf(GBC_VK, GBL_WARN, "unresolved %s: object type %u (%s), desc_len %u size=%"PRIu64" gva=0x%"PRIx64, what,
                   e.object_type, gbpvg_exec_object_type_name(e.object_type), e.descriptor_length,
                   isbuf ? (uint64_t)rb.size : 0, isbuf ? (uint64_t)rb.gva : 0);
    }
}

/* ---- graphics pipelines ---------------------------------------------------------------- */

typedef struct XvkPipeBind {
    uint8_t storage;         /* writable texture: STORAGE_IMAGE descriptor */
    VkSampler static_smp;    /* for StaticSampler bindings */
    uint8_t fragment;        /* 0: vertex stage, 1: fragment stage */
    uint8_t kind;            /* enum xsh_bkind */
    uint32_t metal_index;
    uint32_t binding;        /* binding number in the combined layout */
    uint8_t dim;             /* texture bindings: 0 2D, 1 1D, 2 3D */
    uint8_t arrayed;
    uint8_t comp;            /* shader's sampled component class (XshBinding.tcomp) */
    uint8_t bwrite;          /* buffer bindings: the shader may write it */
} XvkPipeBind;

typedef struct XvkPipe {
    bool used, failed;
    bool use_sets;           /* more bindings than maxPushDescriptors: descriptor sets instead of push */
    uint32_t task, ref;
    uint64_t sig;
    uint64_t last_epoch;     /* pass epoch of the last lookup (LRU eviction) */
    VkPipeline pipe;
    VkPipelineLayout layout;
    VkDescriptorSetLayout dsl;
    XvkShader *vs, *fs;
    uint32_t nominal[3];          /* compute: the translator's nominal local size */
    uint32_t nb;
    XvkPipeBind b[2 * XSH_MAX_BINDINGS];
    uint32_t nvb;                 /* distinct vertex buffer slots the stage-in reads */
    uint32_t vb_index[GBPVG_PASS_MAX_BUF];
} XvkPipe;

/* Bind the descriptors of a pipeline: push when it fits maxPushDescriptors, otherwise a set from the per-flush pools. */
static bool xvk_bind_descriptors(struct gbpvg_xvk *x, const XvkPipe *p, VkPipelineBindPoint bp, VkWriteDescriptorSet *wr)
{
    VkDescriptorSet set = VK_NULL_HANDLE;
    uint32_t i;

    if (!p->use_sets) {
        x->pfn_push(x->cb, bp, p->layout, 0, p->nb, wr);
        return true;
    }
    for (;;) {
        VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };

        if (x->dpool_cur >= x->ndpools) {
            static const VkDescriptorType types[] = {
                VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
            };
            VkDescriptorPoolSize sz[ARRAY_SIZE(types)];
            VkDescriptorPoolCreateInfo ci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };

            if (x->ndpools >= ARRAY_SIZE(x->dpools)) {
                return false;
            }
            for (i = 0; i < ARRAY_SIZE(types); i++) {
                sz[i].type = types[i];
                sz[i].descriptorCount = 16384;
            }
            ci.maxSets = 1024;
            ci.poolSizeCount = ARRAY_SIZE(types);
            ci.pPoolSizes = sz;
            if (vkCreateDescriptorPool(x->dev, &ci, NULL, &x->dpools[x->ndpools]) != VK_SUCCESS) {
                return false;
            }
            x->ndpools++;
        }
        ai.descriptorPool = x->dpools[x->dpool_cur];
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &p->dsl;
        if (vkAllocateDescriptorSets(x->dev, &ai, &set) == VK_SUCCESS) {
            break;
        }
        x->dpool_cur++;                      /* this pool is full: next one (created on demand) */
    }
    for (i = 0; i < p->nb; i++) {
        wr[i].dstSet = set;
    }
    vkUpdateDescriptorSets(x->dev, p->nb, wr, 0, NULL);
    vkCmdBindDescriptorSets(x->cb, bp, p->layout, 0, 1, &set, 0, NULL);
    return true;
}


/* MTLVertexFormat ordinal -> Vulkan format (0 / unknown -> UNDEFINED). */
static VkFormat xvk_vertex_format(uint32_t f)
{
    static const VkFormat m[56] = {
        [1] = VK_FORMAT_R8G8_UINT, [2] = VK_FORMAT_R8G8B8_UINT, [3] = VK_FORMAT_R8G8B8A8_UINT,
        [4] = VK_FORMAT_R8G8_SINT, [5] = VK_FORMAT_R8G8B8_SINT, [6] = VK_FORMAT_R8G8B8A8_SINT,
        [7] = VK_FORMAT_R8G8_UNORM, [8] = VK_FORMAT_R8G8B8_UNORM, [9] = VK_FORMAT_R8G8B8A8_UNORM,
        [10] = VK_FORMAT_R8G8_SNORM, [11] = VK_FORMAT_R8G8B8_SNORM, [12] = VK_FORMAT_R8G8B8A8_SNORM,
        [13] = VK_FORMAT_R16G16_UINT, [14] = VK_FORMAT_R16G16B16_UINT, [15] = VK_FORMAT_R16G16B16A16_UINT,
        [16] = VK_FORMAT_R16G16_SINT, [17] = VK_FORMAT_R16G16B16_SINT, [18] = VK_FORMAT_R16G16B16A16_SINT,
        [19] = VK_FORMAT_R16G16_UNORM, [20] = VK_FORMAT_R16G16B16_UNORM, [21] = VK_FORMAT_R16G16B16A16_UNORM,
        [22] = VK_FORMAT_R16G16_SNORM, [23] = VK_FORMAT_R16G16B16_SNORM, [24] = VK_FORMAT_R16G16B16A16_SNORM,
        [25] = VK_FORMAT_R16G16_SFLOAT, [26] = VK_FORMAT_R16G16B16_SFLOAT, [27] = VK_FORMAT_R16G16B16A16_SFLOAT,
        [28] = VK_FORMAT_R32_SFLOAT, [29] = VK_FORMAT_R32G32_SFLOAT, [30] = VK_FORMAT_R32G32B32_SFLOAT,
        [31] = VK_FORMAT_R32G32B32A32_SFLOAT,
        [32] = VK_FORMAT_R32_SINT, [33] = VK_FORMAT_R32G32_SINT, [34] = VK_FORMAT_R32G32B32_SINT,
        [35] = VK_FORMAT_R32G32B32A32_SINT,
        [36] = VK_FORMAT_R32_UINT, [37] = VK_FORMAT_R32G32_UINT, [38] = VK_FORMAT_R32G32B32_UINT,
        [39] = VK_FORMAT_R32G32B32A32_UINT,
        [40] = VK_FORMAT_A2B10G10R10_SNORM_PACK32, [41] = VK_FORMAT_A2B10G10R10_UNORM_PACK32,
        [42] = VK_FORMAT_B8G8R8A8_UNORM,
        [45] = VK_FORMAT_R8_UINT, [46] = VK_FORMAT_R8_SINT, [47] = VK_FORMAT_R8_UNORM, [48] = VK_FORMAT_R8_SNORM,
        [49] = VK_FORMAT_R16_UINT, [50] = VK_FORMAT_R16_SINT, [51] = VK_FORMAT_R16_UNORM,
        [52] = VK_FORMAT_R16_SNORM, [53] = VK_FORMAT_R16_SFLOAT,
        [54] = VK_FORMAT_B10G11R11_UFLOAT_PACK32, [55] = VK_FORMAT_E5B9G9R9_UFLOAT_PACK32,
    };

    return f < 56 ? m[f] : VK_FORMAT_UNDEFINED;
}

/* Rewrite every descriptor Binding decoration in a SPIR-V module by `add`. */
static void xvk_spv_shift_bindings(uint32_t *w, size_t nwords, uint32_t add)
{
    size_t i = 5;

    while (i < nwords) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;

        if (wc == 0 || i + wc > nwords) {
            return;
        }
        if (op == 71 /* OpDecorate */ && wc >= 4 && w[i + 2] == 33 /* Binding */) {
            w[i + 3] += add;
        }
        i += wc;
    }
}

/* Descriptor bindings of the samplers that must sample at an explicit LOD 0: the shader's own static
 * pixel-coordinate samplers plus the dynamic sampler slots (metal index bits in `dyn`) bound as pixel-coordinate. */
static uint32_t xvk_pixel_sampler_bindings(const XvkShader *sh, uint32_t dyn, uint32_t *out, uint32_t cap)
{
    uint32_t i, n = 0;

    for (i = 0; i < sh->nb && n < cap; i++) {
        const XshBinding *b = &sh->b[i];

        if (!b->has_descriptor) {
            continue;
        }
        if ((b->kind == XB_STATIC_SAMPLER && b->ss.pixel_coords) ||
            (b->kind == XB_SAMPLER && b->metal_index < 32 && (dyn & (1u << b->metal_index)))) {
            out[n++] = b->binding;
        }
    }
    return n;
}

static VkShaderModule xvk_shader_module(struct gbpvg_xvk *x, XvkShader *sh, bool fragment, uint32_t dyn)
{
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    int slot = fragment ? 1 : 0;
    uint32_t *copy, binds[16], nbind;
    VkShaderModule *dst = &sh->mod[slot];
    uint32_t *lod = NULL;
    size_t lod_words = 0;

    nbind = xvk_pixel_sampler_bindings(sh, dyn & 0xffffu, binds, 16);
    if (dyn) {                                    /* a variant: reuse an earlier one with the same mask */
        uint8_t k;

        for (k = 0; k < sh->nvar[slot]; k++) {
            if (sh->varmask[slot][k] == dyn) {
                return (VkShaderModule)sh->varmod[slot][k];
            }
        }
        if (sh->nvar[slot] < 4) {
            dst = (VkShaderModule *)&sh->varmod[slot][sh->nvar[slot]];
        } else {
            return sh->mod[slot] ? sh->mod[slot] : VK_NULL_HANDLE;
        }
    } else if (sh->mod[slot]) {
        return sh->mod[slot];
    }
    copy = g_memdup2(sh->spv, sh->spv_bytes);
    if (nbind) {
        lod = gbpvg_spv_explicit_lod(copy, sh->spv_bytes / 4, binds, nbind, &lod_words);
        if (lod) {
            g_free(copy);
            copy = g_memdup2(lod, lod_words * 4);
            free(lod);
        }
    }
    if (dyn >> 16) {
        /* BGRA8 textures written by compute go through an RGBA8 storage view: swap R and B in the shader */
        uint32_t bb[16], nb = 0, bi;
        size_t sw = 0;
        uint32_t *sp;

        for (bi = 0; bi < sh->nb && nb < 16; bi++) {
            const XshBinding *b = &sh->b[bi];

            if (b->has_descriptor && b->kind == XB_TEXTURE && b->twrite && b->metal_index < 16 &&
                (dyn & (1u << (16 + b->metal_index)))) {
                bb[nb++] = b->binding;
            }
        }
        sp = nb ? gbpvg_spv_storage_bgra_swap(copy, lod_words ? lod_words : sh->spv_bytes / 4, bb, nb, &sw) : NULL;
        if (sp) {
            g_free(copy);
            copy = g_memdup2(sp, sw * 4);
            free(sp);
            lod_words = sw;
        }
    }
    {
        /* storage images take the pixel format of whatever texture is bound (Metal converts on write) */
        size_t ow = 0;
        uint32_t *st = gbpvg_spv_storage_format_unknown(copy, lod_words ? lod_words : sh->spv_bytes / 4, &ow);

        if (st) {
            g_free(copy);
            copy = g_memdup2(st, ow * 4);
            free(st);
            lod_words = ow;
        }
    }
    if (fragment) {
        xvk_spv_shift_bindings(copy, (lod_words ? lod_words : sh->spv_bytes / 4), XVK_FS_BINDING_SHIFT);
    }
    ci.codeSize = lod_words ? lod_words * 4 : sh->spv_bytes;
    ci.pCode = copy;
    if (vkCreateShaderModule(x->dev, &ci, NULL, dst) != VK_SUCCESS) {
        *dst = VK_NULL_HANDLE;
    }
    g_free(copy);
    if (dyn) {
        sh->varmask[slot][sh->nvar[slot]++] = dyn;
    }
    return *dst;
}

static VkBlendFactor xvk_blend_factor(uint32_t f)
{
    static const VkBlendFactor m[19] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_DST_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
        VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
        VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
        VK_BLEND_FACTOR_SRC1_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA };

    return f < 19 ? m[f] : VK_BLEND_FACTOR_ONE;
}

static VkBlendOp xvk_blend_op(uint32_t o)
{
    switch (o) {
    case 1: return VK_BLEND_OP_SUBTRACT;
    case 2: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 3: return VK_BLEND_OP_MIN;
    case 4: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkColorComponentFlags xvk_write_mask(uint32_t m)
{
    /* Metal: R=8 G=4 B=2 A=1; Vulkan: R=1 G=2 B=4 A=8 */
    return ((m & 8) ? VK_COLOR_COMPONENT_R_BIT : 0) | ((m & 4) ? VK_COLOR_COMPONENT_G_BIT : 0) |
           ((m & 2) ? VK_COLOR_COMPONENT_B_BIT : 0) | ((m & 1) ? VK_COLOR_COMPONENT_A_BIT : 0);
}

static void xvk_destroy_pipe(struct gbpvg_xvk *x, XvkPipe *p)
{
    struct XvkGarbage *g;
    uint32_t i, n = 0;

    if (!p->used) {
        return;
    }
    g = xvk_garbage_new(x);
    for (i = 0; i < p->nb && n < 4; i++) {
        if (p->b[i].static_smp) {
            g->smp[n++] = p->b[i].static_smp;
        }
    }
    for (; i < p->nb; i++) {                      /* more static samplers than the entry holds: rare, free now */
        if (p->b[i].static_smp) {
            xvk_flush(x);
            vkDeviceWaitIdle(x->dev);
            vkDestroySampler(x->dev, p->b[i].static_smp, NULL);
        }
    }
    g->pipe = p->pipe;
    g->layout = p->layout;
    g->dsl = p->dsl;
    memset(p, 0, sizeof(*p));
}

static void gbpvg_xvk_resource_retire(void *ctx, uint32_t task, uint32_t ref)
{
    GBPvgState *s = ctx;
    struct gbpvg_xvk *x = s->xvk;
    uint32_t i;

    for (i = 0; i < XVK_MAX_BUFS; i++) {
        if (x->bufs[i].used && x->bufs[i].task == task && x->bufs[i].ref == ref) {
            xvk_destroy_buf(x, &x->bufs[i]);
        }
    }
    for (i = 0; i < XVK_MAX_IMAGES; i++) {
        if (x->img[i].used && !x->img[i].by_surface && x->img[i].task == task &&
            x->img[i].ref == ref) {
            xvk_destroy_image(x, &x->img[i]);
        }
    }
    /* A ref is reused by the guest after its object is deleted: pipelines, samplers and function memos
     * built for the old object must not answer for the new one. */
    for (i = 0; i < XVK_MAX_PIPES; i++) {
        if (x->pipes[i].used && x->pipes[i].task == task && x->pipes[i].ref == ref) {
            xvk_destroy_pipe(x, &x->pipes[i]);
            x->pipe_retired++;
        }
    }
    for (i = 0; i < XVK_MAX_SAMPLERS; i++) {
        if (x->smps[i].used && x->smps[i].task == task && x->smps[i].ref == ref) {
            struct XvkGarbage *g = xvk_garbage_new(x);

            g->smp[0] = x->smps[i].smp;
            memset(&x->smps[i], 0, sizeof(x->smps[i]));
        }
    }
    xsh_forget(task, ref);
}


/* Persistent VkPipelineCache: the NVIDIA driver compiles every pipeline on first use (50-400 ms on the
 * QEMU thread, which is a stall the guest waits on); the on-disk cache makes later runs cheap. */
static void xvk_pcache_path(char *out, size_t n)
{
    const char *h = getenv("HOME");

    snprintf(out, n, "%s/.cache/gbpvg-shaders/vk-pipeline.cache", h ? h : "/tmp");
}

static void xvk_pcache_init(struct gbpvg_xvk *x)
{
    VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    char path[512];
    gchar *data = NULL;
    gsize len = 0;

    if (x->pcache || x->pcache_failed) {
        return;
    }
    xvk_pcache_path(path, sizeof(path));
    if (g_file_get_contents(path, &data, &len, NULL)) {
        ci.initialDataSize = len;
        ci.pInitialData = data;
    }
    if (vkCreatePipelineCache(x->dev, &ci, NULL, &x->pcache) != VK_SUCCESS) {
        x->pcache = VK_NULL_HANDLE;
        x->pcache_failed = true;
    }
    g_free(data);
}

static void xvk_pcache_save(struct gbpvg_xvk *x)
{
    size_t len = 0;
    void *data;
    char path[512];

    if (!x->pcache || vkGetPipelineCacheData(x->dev, x->pcache, &len, NULL) != VK_SUCCESS || !len) {
        return;
    }
    data = g_malloc(len);
    if (vkGetPipelineCacheData(x->dev, x->pcache, &len, data) == VK_SUCCESS) {
        xvk_pcache_path(path, sizeof(path));
        g_file_set_contents(path, data, (gssize)len, NULL);
    }
    g_free(data);
}

/* Descriptor-set bindings (and static samplers) of one shader stage, appended to the pipeline's layout. `k` is 1
 * for the fragment stage (its bindings are shifted), `stage` the Vulkan stage flag. */
static bool xvk_build_bindings(struct gbpvg_xvk *x, XvkPipe *slot, XvkShader *sh, uint32_t k,
                               VkShaderStageFlags stage, VkDescriptorSetLayoutBinding *lb, uint32_t *nlb,
                               uint32_t task, uint32_t pref)
{
    uint32_t i;

        for (i = 0; sh && i < sh->nb; i++) {
            const XshBinding *b = &sh->b[i];
            VkDescriptorType ty;

            if (!b->has_descriptor) {
                continue;
            }
            switch (b->kind) {
            case XB_BUFFER:        ty = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; break;
            case XB_TEXTURE:
            case XB_NULL_TEXTURE:  ty = (b->kind == XB_TEXTURE && b->tdim == 4)
                                         ? (b->twrite ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER)
                                         : (b->kind == XB_TEXTURE && b->twrite) ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                                                              : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; break;
            case XB_SAMPLER:
            case XB_STATIC_SAMPLER:
            case XB_DEFAULT_SAMPLER: ty = VK_DESCRIPTOR_TYPE_SAMPLER; break;
            default:
                gbpvg_logf(GBC_VK, GBL_WARN, "pipeline task=%u ref=%u: unsupported binding kind in %s "
                           "shader (metal index %u)", task, pref, k ? "fragment" : "vertex", b->metal_index);
                return false;
            }
            if (b->count != 1 || *nlb >= 2 * XSH_MAX_BINDINGS) {
                gbpvg_logf(GBC_VK, GBL_WARN, "pipeline task=%u ref=%u: binding array (count %u) "
                           "unsupported", task, pref, b->count);
                return false;
            }
            lb[*nlb].binding = b->binding + (k ? XVK_FS_BINDING_SHIFT : 0);
            lb[*nlb].descriptorType = ty;
            lb[*nlb].descriptorCount = 1;
            lb[*nlb].stageFlags = stage;
            lb[*nlb].pImmutableSamplers = NULL;
            slot->b[slot->nb].fragment = (uint8_t)k;
            slot->b[slot->nb].kind = (uint8_t)b->kind;
            slot->b[slot->nb].static_smp = VK_NULL_HANDLE;
            if (b->kind == XB_STATIC_SAMPLER && b->ss.valid) {
                const XshStaticSampler *q = &b->ss;
                VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
                static const VkSamplerAddressMode am[5] = {
                    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_REPEAT,
                    VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
                    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER };
                static const VkCompareOp cmp[8] = {
                    VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_LESS_OR_EQUAL,
                    VK_COMPARE_OP_GREATER, VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL,
                    VK_COMPARE_OP_ALWAYS };

                sci.minFilter = q->min_f ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                sci.magFilter = q->mag_f ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                sci.mipmapMode = q->mip_f == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
                sci.addressModeU = am[q->addr[0] % 5];
                sci.addressModeV = am[q->addr[1] % 5];
                sci.addressModeW = am[q->addr[2] % 5];
                sci.minLod = q->mip_f ? q->lod_min : 0.0f;
                sci.maxLod = q->mip_f ? (q->lod_max > 1000.0f ? VK_LOD_CLAMP_NONE : q->lod_max) : xvk_nomip_maxlod();
                sci.unnormalizedCoordinates = q->pixel_coords ? VK_TRUE : VK_FALSE;
                if (q->pixel_coords) {
                    sci.minLod = sci.maxLod = 0.0f;
                    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
                } else if (q->aniso > 1 && x->max_aniso > 1.0f) {
                    sci.anisotropyEnable = VK_TRUE;
                    sci.maxAnisotropy = (float)q->aniso < x->max_aniso ? (float)q->aniso : x->max_aniso;
                }
                if (q->cmp) {
                    sci.compareEnable = VK_TRUE;
                    sci.compareOp = cmp[q->cmp & 7];
                }
                sci.borderColor = (q->addr[0] == 4 || q->addr[1] == 4 || q->addr[2] == 4 || q->border == 0)
                    ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                    : (q->border == 2 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK);
                if (vkCreateSampler(x->dev, &sci, NULL, &slot->b[slot->nb].static_smp) != VK_SUCCESS) {
                    slot->b[slot->nb].static_smp = VK_NULL_HANDLE;
                }
            }
            slot->b[slot->nb].storage = b->kind == XB_TEXTURE && b->twrite;
            slot->b[slot->nb].metal_index = b->metal_index;
            slot->b[slot->nb].dim = b->tdim <= 4 ? b->tdim : 0;
            slot->b[slot->nb].arrayed = b->tarr;
            slot->b[slot->nb].comp = b->tcomp;
            slot->b[slot->nb].bwrite = b->kind == XB_BUFFER ? b->bwrite : 0;
            slot->b[slot->nb].binding = lb[*nlb].binding;
            slot->nb++;
            (*nlb)++;
        }
    return true;
}

/* Metal primitive type -> pipeline topology class: 0 point, 1 line, 2 triangle. */
static uint32_t xvk_topo_class(uint32_t prim)
{
    return prim == 0 ? 0u : (prim == 1 || prim == 2) ? 1u : 2u;
}

static XvkPipe *xvk_get_pipeline(GBPvgState *s, uint32_t task, uint32_t pref,
                                 const VkFormat *cfmt, uint32_t ncolor, VkFormat dfmt,
                                 VkFormat sfmt, uint32_t prim, uint32_t fmask, uint32_t vmask, int wait_ms,
                                 bool *shader_pending)
{
    struct gbpvg_xvk *x = s->xvk;
    uint8_t d[4096];
    struct gbpvg_decode_object_entry e;
    struct gbpvg_res_pipeline pd;
    uint32_t dl, i, k;
    uint64_t sig;
    int64_t pc_t0, pc_dt;
    VkResult pc_res;
    XvkPipe *slot = NULL;
    XvkShader *vs, *fs = NULL;
    VkDescriptorSetLayoutBinding lb[2 * XSH_MAX_BINDINGS];
    uint32_t nlb = 0;
    VkPipelineShaderStageCreateInfo stages[2];
    VkPipelineColorBlendAttachmentState cba[GBPVG_PASS_MAX_COLOR];
    VkGraphicsPipelineCreateInfo gp = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkPipelineRenderingCreateInfo ric = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dyn = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkVertexInputBindingDescription vbd[GBPVG_PASS_MAX_BUF];
    VkVertexInputBindingDivisorDescriptionKHR vdiv[GBPVG_PASS_MAX_BUF];
    VkPipelineVertexInputDivisorStateCreateInfoKHR vdi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_KHR };
    uint32_t ndiv = 0;
    VkVertexInputAttributeDescription vad[GBPVG_RES_MAX_VTX_ATTRS];
    uint32_t nvbd = 0;
    VkDescriptorSetLayoutCreateInfo dslci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    static const VkDynamicState dyn_states[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE };      /* Metal restarts strips at the all-ones index; Vulkan needs it switched on per draw */
    VkDynamicState dyn_all[24];
    uint32_t ndyn = ARRAY_SIZE(dyn_states);

    *shader_pending = false;
    dl = gbpvg_exec_fetch_desc(&s->decode, task, pref, d, sizeof(d), &e);
    if (!dl || e.object_type != GBPVG_OBJ_SERIALIZER || !gbpvg_res_decode_render_pipeline(d, dl, &pd)) {
        static uint32_t seen[64];
        static uint32_t nseen;
        uint32_t q, key = (task << 16) ^ pref;
        bool dup = false;

        for (q = 0; q < nseen; q++) {
            dup |= seen[q] == key;
        }
        if (!dup && nseen < 64) {
            char hx[3 * 400 + 1];

            seen[nseen++] = key;
            for (q = 0; q < dl && q < 400; q++) {
                snprintf(hx + 3 * q, 4, "%02x ", d[q]);
            }
            fprintf(stderr, "PIPEDBG undecodable pipeline task=%u ref=%u len=%u type=%u: %s\n", task, pref, dl,
                    dl ? e.object_type : 0, dl ? hx : "(no descriptor)");
        }
        return NULL;
    }
    sig = xsh_fnv(d, dl);
    for (i = 0; i < ncolor; i++) {
        sig = sig * 1099511628211ull ^ (uint64_t)cfmt[i];
    }
    sig = sig * 1099511628211ull ^ ((uint64_t)dfmt << 8) ^ sfmt;
    /* topology class (point/line/triangle) is baked into the pipeline: switching class with dynamic state
     * needs dynamicPrimitiveTopologyUnrestricted (VUID-vkCmdDraw-dynamicPrimitiveTopologyUnrestricted-07500) */
    sig = sig * 1099511628211ull ^ (0x70u + xvk_topo_class(prim));
    sig = sig * 1099511628211ull ^ (0xa000u + (x->cur_samples > 1 ? x->cur_samples : 1));   /* rasterizationSamples is baked in */
    /* samplers bound as pixel-coordinate need a module with explicit-LOD sampling (VUID-vkCmdDraw-None-08610) */
    sig = sig * 1099511628211ull ^ ((uint64_t)fmask << 20) ^ ((uint64_t)vmask << 40) ^ 0x5eedu;
    /* Exact (task, ref, sig) match first: one pipeline ref legitimately has several live variants (attachment
     * formats, topology class, sample count, pixel-coordinate samplers). */
    for (i = 0; i < XVK_MAX_PIPES; i++) {
        if (x->pipes[i].used && x->pipes[i].task == task && x->pipes[i].ref == pref && x->pipes[i].sig == sig) {
            x->pipes[i].last_epoch = x->epoch;
            return x->pipes[i].failed ? NULL : &x->pipes[i];
        }
    }
    for (i = 0; !slot && i < XVK_MAX_PIPES; i++) {
        if (!x->pipes[i].used) {
            slot = &x->pipes[i];
        }
    }
    if (!slot) {                                       /* table full: evict the least recently used variant */
        uint32_t best = XVK_MAX_PIPES;
        uint64_t be = UINT64_MAX;

        for (i = 0; i < XVK_MAX_PIPES; i++) {
            if (x->pipes[i].last_epoch < be) {
                be = x->pipes[i].last_epoch;
                best = i;
            }
        }
        if (best == XVK_MAX_PIPES) {
            return NULL;
        }
        xvk_destroy_pipe(x, &x->pipes[best]);
        slot = &x->pipes[best];
        x->pipe_evictions++;
    }
    vs = xsh_request(s, task, pd.vertex_fn);
    if (pd.fragment_fn) {
        fs = xsh_request(s, task, pd.fragment_fn);
    }
    if (!vs || (pd.fragment_fn && !fs)) {
        return NULL;
    }
    if (!xsh_ready(vs, wait_ms) || (fs && !xsh_ready(fs, wait_ms))) {
        *shader_pending = vs->state == XSH_PENDING || (fs && fs->state == XSH_PENDING);
        if (vs->state == XSH_FAILED || (fs && fs->state == XSH_FAILED)) {
            slot->used = true;
            slot->failed = true;
            slot->last_epoch = x->epoch;
            slot->task = task;
            slot->ref = pref;
            slot->sig = sig;
            x->pipes_failed++;
        }
        return NULL;
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = true;
    slot->last_epoch = x->epoch;
    slot->task = task;
    slot->ref = pref;
    slot->sig = sig;
    slot->vs = vs;
    slot->fs = fs;
    if (!xvk_build_bindings(x, slot, vs, 0, VK_SHADER_STAGE_VERTEX_BIT, lb, &nlb, task, pref) ||
        (fs && !xvk_build_bindings(x, slot, fs, 1, VK_SHADER_STAGE_FRAGMENT_BIT, lb, &nlb, task, pref))) {
        do { fprintf(stderr, "PIPEFAIL task=%u ref=%u line=%d\n", task, pref, __LINE__); goto fail; } while (0);
    }
    slot->use_sets = nlb > x->max_push;
    dslci.flags = slot->use_sets ? 0 : VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    dslci.bindingCount = nlb;
    dslci.pBindings = lb;
    plci.setLayoutCount = 1;
    if (vkCreateDescriptorSetLayout(x->dev, &dslci, NULL, &slot->dsl) != VK_SUCCESS) {
        slot->dsl = VK_NULL_HANDLE;
        do { fprintf(stderr, "PIPEFAIL task=%u ref=%u line=%d\n", task, pref, __LINE__); goto fail; } while (0);
    }
    plci.pSetLayouts = &slot->dsl;
    if (vkCreatePipelineLayout(x->dev, &plci, NULL, &slot->layout) != VK_SUCCESS) {
        slot->layout = VK_NULL_HANDLE;
        do { fprintf(stderr, "PIPEFAIL task=%u ref=%u line=%d\n", task, pref, __LINE__); goto fail; } while (0);
    }

    memset(stages, 0, sizeof(stages));
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = xvk_shader_module(x, vs, false, vmask);
    stages[0].pName = "main";
    gp.stageCount = 1;
    if (fs) {
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = xvk_shader_module(x, fs, true, fmask);
        stages[1].pName = "main";
        gp.stageCount = 2;
        if (!stages[1].module) {
            do { fprintf(stderr, "PIPEFAIL task=%u ref=%u line=%d\n", task, pref, __LINE__); goto fail; } while (0);
        }
    }
    if (!stages[0].module) {
        do { fprintf(stderr, "PIPEFAIL task=%u ref=%u line=%d\n", task, pref, __LINE__); goto fail; } while (0);
    }

    /* Stage-in: one Vulkan binding per Metal vertex-buffer slot the attributes name. */
    for (i = 0; i < pd.n_attrs; i++) {
        const struct gbpvg_res_vtx_attr *a = &pd.attr[i];
        VkFormat vf = xvk_vertex_format(a->format);
        bool seen = false;

        if (vf == VK_FORMAT_UNDEFINED || a->buffer_index >= GBPVG_PASS_MAX_BUF) {
            gbpvg_logf(GBC_VK, GBL_WARN, "pipeline task=%u ref=%u: vertex format %u (buffer %u) "
                       "unsupported", task, pref, a->format, a->buffer_index);
            do { fprintf(stderr, "PIPEFAIL task=%u ref=%u line=%d\n", task, pref, __LINE__); goto fail; } while (0);
        }
        for (k = 0; k < nvbd; k++) {
            seen |= vbd[k].binding == a->buffer_index;
        }
        if (!seen) {
            vbd[nvbd].binding = a->buffer_index;
            vbd[nvbd].stride = a->stride;
            vbd[nvbd].inputRate = (a->step_function == 2 || a->step_function == 0) ? VK_VERTEX_INPUT_RATE_INSTANCE
                                                                                    : VK_VERTEX_INPUT_RATE_VERTEX;
            if ((a->step_function == 0 || (a->step_function == 2 && a->step_rate != 1)) && x->vtx_divisor && ndiv < GBPVG_PASS_MAX_BUF) {
                /* constant: the same element for every vertex and instance (divisor 0); perInstance with a step rate */
                vdiv[ndiv].binding = a->buffer_index;
                vdiv[ndiv].divisor = a->step_function == 0 ? 0 : (a->step_rate ? a->step_rate : 1);
                ndiv++;
            }
            slot->vb_index[slot->nvb++] = a->buffer_index;
            nvbd++;
        }
        vad[i].location = a->location;
        vad[i].binding = a->buffer_index;
        vad[i].format = vf;
        vad[i].offset = a->offset;
    }
    if (ndiv) {
        vdi.vertexBindingDivisorCount = ndiv;
        vdi.pVertexBindingDivisors = vdiv;
        vi.pNext = &vdi;
    }
    vi.vertexBindingDescriptionCount = nvbd;
    vi.pVertexBindingDescriptions = vbd;
    vi.vertexAttributeDescriptionCount = pd.n_attrs;
    vi.pVertexAttributeDescriptions = vad;
    ia.topology = xvk_topo_class(prim) == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST :
                  xvk_topo_class(prim) == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.depthBiasEnable = VK_TRUE;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = x->cur_samples > 1 ? (VkSampleCountFlagBits)x->cur_samples : VK_SAMPLE_COUNT_1_BIT;
    ds.depthTestEnable = VK_FALSE;
    ds.depthWriteEnable = VK_FALSE;
    ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    memset(cba, 0, sizeof(cba));
    for (i = 0; i < ncolor; i++) {
        cba[i].colorWriteMask = 0;
        for (k = 0; k < pd.n_colors; k++) {
            const struct gbpvg_res_color *c = &pd.color[k];

            if (c->slot != i) {
                continue;
            }
            cba[i].colorWriteMask = xvk_write_mask(c->write_mask);
            gbpvg_logf(GBC_VK, GBL_INFO, "pipeline color[%u] ref=%u raw_mask=0x%x blend=%u rgb=%u/%u/%u a=%u/%u/%u",
                       i, pref, c->write_mask, c->blend, c->src_rgb, c->dst_rgb, c->op_rgb, c->src_alpha,
                       c->dst_alpha, c->op_alpha);
            cba[i].blendEnable = c->blend ? VK_TRUE : VK_FALSE;
            cba[i].srcColorBlendFactor = xvk_blend_factor(c->src_rgb);
            cba[i].dstColorBlendFactor = xvk_blend_factor(c->dst_rgb);
            cba[i].colorBlendOp = xvk_blend_op(c->op_rgb);
            cba[i].srcAlphaBlendFactor = xvk_blend_factor(c->src_alpha);
            cba[i].dstAlphaBlendFactor = xvk_blend_factor(c->dst_alpha);
            cba[i].alphaBlendOp = xvk_blend_op(c->op_alpha);
        }
    }
    cb.attachmentCount = ncolor;
    cb.pAttachments = cba;
    memcpy(dyn_all, dyn_states, sizeof(dyn_states));
    if (x->pfn_clamp && x->pfn_polymode) {
        dyn_all[ndyn++] = VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT;
        dyn_all[ndyn++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
    }
    dyn.dynamicStateCount = ndyn;
    dyn.pDynamicStates = dyn_all;
    ric.colorAttachmentCount = ncolor;
    ric.pColorAttachmentFormats = cfmt;
    ric.depthAttachmentFormat = dfmt;
    ric.stencilAttachmentFormat = sfmt;
    gp.pNext = &ric;
    gp.pStages = stages;
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &ds;
    gp.pColorBlendState = &cb;
    gp.pDynamicState = &dyn;
    gp.layout = slot->layout;
    xvk_pcache_init(x);
    pc_t0 = g_get_monotonic_time();
    pc_res = vkCreateGraphicsPipelines(x->dev, x->pcache, 1, &gp, NULL, &slot->pipe);
    pc_dt = g_get_monotonic_time() - pc_t0;
    x->pipe_us += (uint64_t)pc_dt;
    if ((uint64_t)pc_dt > x->pipe_max_us) {
        x->pipe_max_us = (uint64_t)pc_dt;
    }
    x->pipe_hist[pc_dt < 5000 ? 0 : pc_dt < 20000 ? 1 : pc_dt < 50000 ? 2 : pc_dt < 100000 ? 3 : pc_dt < 250000 ? 4 : 5]++;
    if (pc_dt > 50000) {
        gbpvg_logf(GBC_VK, GBL_WARN, "slow pipeline creation: %"PRId64" ms (task=%u ref=%u)", pc_dt / 1000, task, pref);
    }
    if (pc_res != VK_SUCCESS) {
        slot->pipe = VK_NULL_HANDLE;
        gbpvg_logf(GBC_VK, GBL_WARN, "vkCreateGraphicsPipelines failed for task=%u ref=%u", task, pref);
        do { fprintf(stderr, "PIPEFAIL task=%u ref=%u line=%d\n", task, pref, __LINE__); goto fail; } while (0);
    }
    x->pipes_created++;
    if (x->pipes_created % 16 == 0) {
        gbpvg_logf(GBC_VK, GBL_INFO, "pipeline creation ms histogram (<5/<20/<50/<100/<250/>=250): %"PRIu64"/%"PRIu64"/%"PRIu64"/%"PRIu64"/%"PRIu64"/%"PRIu64
                   " total %"PRIu64" ms max %"PRIu64" ms", x->pipe_hist[0], x->pipe_hist[1], x->pipe_hist[2], x->pipe_hist[3],
                   x->pipe_hist[4], x->pipe_hist[5], x->pipe_us / 1000, x->pipe_max_us / 1000);
        xvk_pcache_save(x);
    }
    return slot;
fail:
    if (slot->pipe) vkDestroyPipeline(x->dev, slot->pipe, NULL);
    if (slot->layout) vkDestroyPipelineLayout(x->dev, slot->layout, NULL);
    if (slot->dsl) vkDestroyDescriptorSetLayout(x->dev, slot->dsl, NULL);
    slot->pipe = VK_NULL_HANDLE;
    slot->layout = VK_NULL_HANDLE;
    slot->dsl = VK_NULL_HANDLE;
    slot->used = true;
    slot->failed = true;
    slot->task = task;
    slot->ref = pref;
    slot->sig = sig;
    x->pipes_failed++;
    return NULL;
}

/* ---- placeholders for bindings the guest did not bind ------------------------------- */

/* The stand-in view for an unresolved texture binding: its numeric class must match what the shader declares
 * (VUID-vkCmdDraw-format-07753): comp 0 = float, 1 = uint, 2 = sint, 0xff = unknown (float). */
static VkImageView xvk_dummy_view(struct gbpvg_xvk *x, uint8_t comp)
{
    XvkImage *im = comp == 1 ? &x->dummy_img_u : comp == 2 ? &x->dummy_img_s : &x->dummy_img;

    return im->sview[0] ? im->sview[0] : x->dummy_img.sview[0];
}

static void xvk_make_dummies(struct gbpvg_xvk *x)
{
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryRequirements req;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    XvkBuf *b = &x->dummy_buf;

    bci.size = 65536;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(x->dev, &bci, NULL, &b->buf) == VK_SUCCESS) {
        vkGetBufferMemoryRequirements(x->dev, b->buf, &req);
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = xvk_mem_type(x, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mai.memoryTypeIndex != UINT32_MAX &&
            vkAllocateMemory(x->dev, &mai, NULL, &b->mem) == VK_SUCCESS &&
            vkBindBufferMemory(x->dev, b->buf, b->mem, 0) == VK_SUCCESS &&
            vkMapMemory(x->dev, b->mem, 0, VK_WHOLE_SIZE, 0, (void **)&b->map) == VK_SUCCESS) {
            memset(b->map, 0, 65536);
            b->used = true;
            b->size = 65536;
        }
    }
    {
        XvkImage *dm[3] = { &x->dummy_img, &x->dummy_img_u, &x->dummy_img_s };
        static const uint32_t dfmt[3] = { 70 /* RGBA8Unorm */, 73 /* RGBA8Uint */, 74 /* RGBA8Sint */ };
        uint32_t k;

        for (k = 0; k < 3; k++) {
            if (xvk_create_image(x, dm[k], dfmt[k], 1, 1, 1, 0, 1)) {
                VkClearColorValue black = {{ 0, 0, 0, 0 }};
                VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

                xvk_cmd_begin(x);
                xvk_barrier(x, dm[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                vkCmdClearColorImage(x->cb, dm[k]->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &r);
                xvk_barrier(x, dm[k], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                xvk_flush(x);
                xvk_sampled_view(x, dm[k], false);
            }
        }
    }
    sci.minFilter = sci.magFilter = VK_FILTER_LINEAR;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = VK_LOD_CLAMP_NONE;
    if (vkCreateSampler(x->dev, &sci, NULL, &x->dummy_smp) != VK_SUCCESS) {
        x->dummy_smp = VK_NULL_HANDLE;
    }
}

static void xvk_dynamic_state(struct gbpvg_xvk *x, const struct gbpvg_pass_state *st, const struct gbpvg_draw *d,
                              uint32_t w, uint32_t h, bool has_depth, bool has_stencil,
                              const struct gbpvg_res_depth_stencil *dss)
{
    VkViewport vp;
    VkRect2D sc;
    static const VkPrimitiveTopology topo[5] = {
        VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
        VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP };

    if (st->has_viewport) {
        /* Metal's clip space is y-up: a negative-height viewport flips it for Vulkan. */
        vp.x = (float)st->viewport[0];
        vp.y = (float)(st->viewport[1] + st->viewport[3]);
        vp.width = (float)st->viewport[2];
        vp.height = -(float)st->viewport[3];
        vp.minDepth = (float)st->viewport[4];
        vp.maxDepth = (float)st->viewport[5];
    } else {
        vp.x = 0; vp.y = (float)h; vp.width = (float)w; vp.height = -(float)h;
        vp.minDepth = 0.0f; vp.maxDepth = 1.0f;
    }
    if (st->has_scissor) {
        sc.offset.x = (int32_t)st->scissor[0];
        sc.offset.y = (int32_t)st->scissor[1];
        sc.extent.width = (uint32_t)st->scissor[2];
        sc.extent.height = (uint32_t)st->scissor[3];
    } else {
        sc.offset.x = sc.offset.y = 0;
        sc.extent.width = w;
        sc.extent.height = h;
    }
    vkCmdSetViewport(x->cb, 0, 1, &vp);
    vkCmdSetScissor(x->cb, 0, 1, &sc);
    vkCmdSetBlendConstants(x->cb, st->blend_color);
    vkCmdSetCullMode(x->cb, st->cull_mode == 1 ? VK_CULL_MODE_FRONT_BIT :
                            st->cull_mode == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE);
    vkCmdSetFrontFace(x->cb, st->winding ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
    vkCmdSetPrimitiveTopology(x->cb, topo[d->prim > 4 ? 3 : d->prim]);
    /* Metal: indexed strip draws always restart at 0xFFFF / 0xFFFFFFFF (the lock-screen clock draws its glyphs as instanced strips, and
     * without the restart the "cut" indices connect to vertex 65535 and smear long slivers across the glyph). */
    {
        static int no_restart = -1;

        if (no_restart < 0) {
            no_restart = getenv("GBPVG_NO_PRIM_RESTART") ? 1 : 0;      /* diagnostic: reproduces the pre-fix behaviour (suite test 63 must then fail) */
        }
        vkCmdSetPrimitiveRestartEnable(x->cb, !no_restart && d->indexed && (d->prim == 2 || d->prim == 4) ? VK_TRUE : VK_FALSE);
    }
    vkCmdSetDepthBias(x->cb, st->depth_bias[0], st->depth_bias[2], st->depth_bias[1]);
    if (x->pfn_clamp) {
        x->pfn_clamp(x->cb, st->depth_clip == 1 ? VK_TRUE : VK_FALSE);          /* MTLDepthClipMode clamp */
    }
    if (x->pfn_polymode) {
        x->pfn_polymode(x->cb, st->fill_mode == 1 ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL);
    }
    if (has_depth && dss) {
        vkCmdSetDepthTestEnable(x->cb, (dss->depth_compare != 7 || dss->depth_write) ? VK_TRUE : VK_FALSE);
        vkCmdSetDepthWriteEnable(x->cb, dss->depth_write ? VK_TRUE : VK_FALSE);
        vkCmdSetDepthCompareOp(x->cb, (VkCompareOp)dss->depth_compare);
    } else {
        vkCmdSetDepthTestEnable(x->cb, VK_FALSE);
        vkCmdSetDepthWriteEnable(x->cb, VK_FALSE);
        vkCmdSetDepthCompareOp(x->cb, VK_COMPARE_OP_ALWAYS);
    }
    if (has_stencil && dss) {
        const struct gbpvg_res_stencil_face *fr = &dss->front, *bk = &dss->back;

        vkCmdSetStencilTestEnable(x->cb, VK_TRUE);
        vkCmdSetStencilOp(x->cb, VK_STENCIL_FACE_FRONT_BIT, (VkStencilOp)fr->fail, (VkStencilOp)fr->pass,
                          (VkStencilOp)fr->depth_fail, (VkCompareOp)fr->compare);
        vkCmdSetStencilOp(x->cb, VK_STENCIL_FACE_BACK_BIT, (VkStencilOp)bk->fail, (VkStencilOp)bk->pass,
                          (VkStencilOp)bk->depth_fail, (VkCompareOp)bk->compare);
        vkCmdSetStencilCompareMask(x->cb, VK_STENCIL_FACE_FRONT_BIT, fr->read_mask);
        vkCmdSetStencilCompareMask(x->cb, VK_STENCIL_FACE_BACK_BIT, bk->read_mask);
        vkCmdSetStencilWriteMask(x->cb, VK_STENCIL_FACE_FRONT_BIT, fr->write_mask);
        vkCmdSetStencilWriteMask(x->cb, VK_STENCIL_FACE_BACK_BIT, bk->write_mask);
        vkCmdSetStencilReference(x->cb, VK_STENCIL_FACE_FRONT_BIT, st->stencil_ref[0]);
        vkCmdSetStencilReference(x->cb, VK_STENCIL_FACE_BACK_BIT, st->stencil_ref[1]);
    } else {
        vkCmdSetStencilTestEnable(x->cb, VK_FALSE);
    }
}

/* Make everything a draw's pipeline reads ready, before rendering starts (layouts cannot
 * change inside a rendering instance): sync buffers, upload stale textures/surfaces in the
 * shape the shader declares, transition them for sampling, create samplers. */
/* Which bound sampler slots are pixel-coordinate samplers (state bit 31 clear). */
static bool xvk_sampler_is_pixel(GBPvgState *s, uint32_t task, uint32_t ref)
{
    uint8_t d[64];
    struct gbpvg_decode_object_entry e;
    struct gbpvg_res_sampler sd;
    uint32_t dl = gbpvg_exec_fetch_desc(&s->decode, task, ref, d, sizeof(d), &e);

    return dl && e.object_type == GBPVG_OBJ_SERIALIZER && gbpvg_res_decode_sampler(d, dl, &sd) && !sd.normalized;
}

static void xvk_sampler_masks(GBPvgState *s, uint32_t task, const struct gbpvg_pass_state *st,
                              uint32_t *fmask, uint32_t *vmask)
{
    uint32_t k;

    *fmask = *vmask = 0;
    for (k = 0; k < GBPVG_PASS_MAX_SMP && k < 32; k++) {
        if (st->fsmp[k] && xvk_sampler_is_pixel(s, task, st->fsmp[k])) {
            *fmask |= 1u << k;
        }
        if (st->vsmp[k] && xvk_sampler_is_pixel(s, task, st->vsmp[k])) {
            *vmask |= 1u << k;
        }
    }
}

/* How long a draw may wait for its shaders to finish translating before it is dropped. A dropped draw is
 * lost for good (the frame is wrong), so wait generously; first-use shaders (anything the guest compiles
 * at run time) take 0.1 to 30 s. The async executor replaces this wait with command-buffer deferral. */
static int xvk_shader_wait_ms(void)
{
    static int ms = -1;

    if (ms < 0) {
        const char *e = getenv("GBPVG_SHADER_WAIT_MS");

        ms = e ? atoi(e) : 20000;
    }
    return ms;
}

static void xvk_prepare_draw(GBPvgState *s, uint32_t task, XvkDraw *dr, const VkFormat *cfmt,
                             uint32_t ncolor, VkFormat dfmt, VkFormat sfmt)
{
    struct gbpvg_xvk *x = s->xvk;
    const struct gbpvg_pass_state *st = &dr->st;
    XvkPipe *p;
    bool pending;
    uint32_t i;

    int64_t tg0 = g_get_monotonic_time();

    xvk_sampler_masks(s, task, st, &dr->fmask, &dr->vmask);
    p = xvk_get_pipeline(s, task, st->pipeline_ref, cfmt, ncolor, dfmt, sfmt, dr->d.prim, dr->fmask, dr->vmask, xvk_shader_wait_ms(), &pending);
    x->t_getpipe += g_get_monotonic_time() - tg0;
    dr->prepared = p != NULL;
    if (!p) {
        gbpvg_logf(GBC_VK, GBL_WARN, "draw dropped: pipeline task=%u ref=%u not available (shader %s, fmask=0x%x vmask=0x%x)",
                   task, st->pipeline_ref, pending ? "still translating after the wait" : "failed or undecodable",
                   dr->fmask, dr->vmask);
        return;
    }
    for (i = 0; i < p->nb; i++) {
        const XvkPipeBind *b = &p->b[i];

        if (b->kind == XB_BUFFER) {
            const struct gbpvg_buf_bind *bb = b->fragment ? &st->fbuf[b->metal_index & 31]
                                                           : &st->vbuf[b->metal_index & 31];
            XvkBuf *buf = bb->ref ? xvk_get_buffer(s, task, bb->ref) : NULL;

            if (!buf) {
                if (bb->ref) {
                    xvk_note_unresolved(s, task, bb->ref, "buffer binding");
                }
            } else if (buf->prep_epoch != x->epoch) {
                buf->prep_epoch = x->epoch;
                xvk_buf_sync(s, buf);
            }
        } else if (b->kind == XB_TEXTURE && b->dim != 4) {
            uint32_t ref = b->fragment ? st->ftex[b->metal_index & 127] : st->vtex[b->metal_index & 127];
            XvkImage *im = ref ? xvk_get_image(s, task, ref, b->dim) : NULL;

            if (!im) {
                if (ref) {
                    xvk_note_unresolved(s, task, ref, "texture binding");
                }
            } else {
                if (im->prep_epoch != x->epoch) {
                    im->prep_epoch = x->epoch;
                    if (im->stale) {
                        xvk_upload_any(s, im, task);
                    }
                }
                xvk_cmd_begin(x);
                xvk_barrier(x, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
        } else if (b->kind == XB_SAMPLER) {
            uint32_t ref = b->fragment ? st->fsmp[b->metal_index & 15] : st->vsmp[b->metal_index & 15];

            if (ref) {
                (void)xvk_get_sampler(s, task, ref);
            }
        }
    }
    for (i = 0; i < p->nvb; i++) {
        const struct gbpvg_buf_bind *vb = &st->vbuf[p->vb_index[i]];
        XvkBuf *buf = vb->ref ? xvk_get_buffer(s, task, vb->ref) : NULL;

        if (buf && buf->prep_epoch != x->epoch) {
            buf->prep_epoch = x->epoch;
            xvk_buf_sync(s, buf);
        }
    }
    if (dr->d.indexed) {
        XvkBuf *ib = xvk_get_buffer(s, task, dr->d.index_buf_ref);

        if (ib && ib->prep_epoch != x->epoch) {
            ib->prep_epoch = x->epoch;
            xvk_buf_sync(s, ib);
        }
    }
}

/* Record one draw. Returns true if it was submitted to the command buffer. */
/* A same-size format of another numeric class, so a shader that declares float over an integer texture (or integer over a
 * float/normalized one) still reads the stored bits instead of a zero stand-in. Metal pixel format codes in and out; 0 = none. */
static uint16_t xvk_class_alias(uint16_t f, uint8_t comp)
{
    static const struct { uint16_t flt, u, sn; } t[] = {
        { 10, 13, 14 }, { 30, 33, 34 }, { 70, 73, 74 }, { 20, 23, 24 }, { 60, 63, 64 }, { 110, 113, 114 },
        { 55, 53, 54 }, { 105, 103, 104 }, { 125, 123, 124 }, { 25, 23, 24 }, { 65, 63, 64 }, { 115, 113, 114 },
    };
    uint32_t i;

    for (i = 0; i < ARRAY_SIZE(t); i++) {
        if (comp == 0 && (f == t[i].u || f == t[i].sn)) {
            return t[i].flt;
        }
        if (comp == 1 && (f == t[i].flt || f == t[i].sn)) {
            return t[i].u;
        }
        if (comp == 2 && (f == t[i].flt || f == t[i].u)) {
            return t[i].sn;
        }
    }
    return 0;
}

/* The view a shader binding should use for guest texture `ref`: a texture-view object's format/range/swizzle, or the
 * format-reinterpreting alias of an IOSurface; storage descriptors additionally need a single mip level. */
static VkImageView xvk_binding_view(GBPvgState *s, uint32_t task, uint32_t ref, XvkImage *im, bool arrayed, bool storage,
                                    uint8_t comp)
{
    struct gbpvg_xvk *x = s->xvk;
    XvkViewKey vk;
    uint32_t vbase;
    bool has = false;

    if (ref && im->samples <= 1) {
        has = (xvk_view_key(s, task, ref, &vk, &vbase) && (vk.fmt || vk.has_range || vk.has_swz)) ||
              xvk_surface_alias_key(s, task, ref, im, &vk);
    }
    if (!storage && comp != 0xff) {
        /* VUID-vkCmdDraw/Dispatch-format-07753: the view's numeric class must match what the shader declares. */
        VkFormat cf;
        uint32_t cbpp;
        VkImageAspectFlags casp;
        bool cint = im->is_int;

        if (has && vk.fmt != 0xffff && xvk_map_format(vk.fmt, &cf, &cbpp, &casp, &cint) && (casp & ~VK_IMAGE_ASPECT_COLOR_BIT)) {
            cint = im->is_int;
        }
        if ((comp != 0) != cint) {
            gbpvg_logf(GBC_VK, GBL_WARN, "binding class mismatch: ref=%u image fmt=%u (%s) view fmt=%u, shader declares %s",
                       ref, im->mtl_fmt, im->is_int ? "int" : "float", has ? vk.fmt : 0xffffu,
                       comp == 0 ? "float" : comp == 1 ? "uint" : "sint");
            x->class_mismatch++;
            if (im->dim == 0 && im->block == 1 && im->samples <= 1) {
                uint16_t af = xvk_class_alias((has && vk.fmt != 0xffff) ? vk.fmt : im->mtl_fmt, comp);

                if (af) {
                    XvkViewKey ak;

                    if (has) {
                        ak = vk;
                    } else {
                        memset(&ak, 0, sizeof(ak));
                        ak.valid = true;
                        ak.swz[0] = 2; ak.swz[1] = 3; ak.swz[2] = 4; ak.swz[3] = 5;
                    }
                    ak.fmt = af;
                    return xvk_view_for(x, im, arrayed, &ak);
                }
            }
            return VK_NULL_HANDLE;
        }
    }
    if (storage) {
        if (!has) {
            memset(&vk, 0, sizeof(vk));
            vk.valid = true;
            vk.fmt = im->storage_bgra ? 70 : 0xffff;     /* BGRA8: RGBA8 storage view, the shader swaps R/B */
            vk.swz[0] = 2; vk.swz[1] = 3; vk.swz[2] = 4; vk.swz[3] = 5;
        } else if (im->storage_bgra) {
            vk.fmt = 70;
        }
        vk.storage = true;
        vk.has_range = true;
        vk.level_base = 0;
        vk.level_count = 1;
        vk.slice_base = 0;
        vk.slice_count = (arrayed && im->layers > 1) ? im->layers : 1;
        return xvk_view_for(x, im, arrayed, &vk);
    }
    return has ? xvk_view_for(x, im, arrayed, &vk) : xvk_sampled_view(x, im, arrayed);
}

static bool xvk_replay_draw(GBPvgState *s, uint32_t task, const XvkDraw *dr, XvkPipe **bound,
                            uint32_t w, uint32_t h, const VkFormat *cfmt, uint32_t ncolor,
                            VkFormat dfmt, VkFormat sfmt)
{
    struct gbpvg_xvk *x = s->xvk;
    const struct gbpvg_pass_state *st = &dr->st;
    const struct gbpvg_draw *d = &dr->d;
    XvkPipe *p;
    bool pending;
    VkWriteDescriptorSet wr[2 * XSH_MAX_BINDINGS];
    VkDescriptorBufferInfo bi[2 * XSH_MAX_BINDINGS];
    VkDescriptorImageInfo ii[2 * XSH_MAX_BINDINGS];
    VkBufferView bvs[2 * XSH_MAX_BINDINGS];
    struct gbpvg_res_depth_stencil dss;
    bool have_dss = false;
    uint32_t i;

    p = dr->prepared ? xvk_get_pipeline(s, task, st->pipeline_ref, cfmt, ncolor, dfmt, sfmt, d->prim, dr->fmask, dr->vmask, 0, &pending) : NULL;
    if (!p) {
        x->draws_skip_pipe++;
        return false;
    }
    if (*bound != p) {
        vkCmdBindPipeline(x->cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipe);
        *bound = p;
    }
    if (st->depth_stencil_ref && (dfmt != VK_FORMAT_UNDEFINED || sfmt != VK_FORMAT_UNDEFINED)) {
        uint8_t dd[64];
        struct gbpvg_decode_object_entry e;
        uint32_t dl = gbpvg_exec_fetch_desc(&s->decode, task, st->depth_stencil_ref, dd, sizeof(dd), &e);

        have_dss = dl && e.object_type == GBPVG_OBJ_SERIALIZER && gbpvg_res_decode_depth_stencil(dd, dl, &dss);
    }
    xvk_dynamic_state(x, st, d, w, h, dfmt != VK_FORMAT_UNDEFINED, sfmt != VK_FORMAT_UNDEFINED, have_dss ? &dss : NULL);

    memset(wr, 0, sizeof(wr));
    for (i = 0; i < p->nb; i++) {
        const XvkPipeBind *b = &p->b[i];
        VkWriteDescriptorSet *wd = &wr[i];

        wd->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wd->dstBinding = b->binding;
        wd->descriptorCount = 1;
        switch (b->kind) {
        case XB_BUFFER: {
            const struct gbpvg_buf_bind *bb = b->fragment ? &st->fbuf[b->metal_index & 31]
                                                           : &st->vbuf[b->metal_index & 31];
            XvkBuf *buf = bb->ref ? xvk_get_buffer(s, task, bb->ref) : NULL;

            wd->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            wd->pBufferInfo = &bi[i];
            if (buf && bb->offset < buf->size) {
                bi[i].buffer = buf->buf;
                bi[i].offset = bb->offset;
                bi[i].range = VK_WHOLE_SIZE;
                if (b->bwrite) {
                    buf->gpu_dirty = true;
                }
                if (x->min_ssbo_align && (bb->offset % x->min_ssbo_align)) {
                    x->misaligned_bufs++;
                    if (!b->bwrite && xvk_align_copy(x, buf, bb->offset, &bi[i])) {
                        x->aligned_copies++;
                    }
                }
            } else {
                bi[i].buffer = x->dummy_buf.buf;
                bi[i].offset = 0;
                bi[i].range = VK_WHOLE_SIZE;
                x->res_unresolved++;
            }
            break;
        }
        case XB_TEXTURE:
        case XB_NULL_TEXTURE: {
            uint32_t ref = b->fragment ? st->ftex[b->metal_index & 127] : st->vtex[b->metal_index & 127];
            XvkImage *im;

            if (b->kind == XB_TEXTURE && b->dim == 4) {
                XvkBuf *tb = NULL;

                wd->descriptorType = b->storage ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
                bvs[i] = ref ? xvk_texel_view(s, task, ref, b->storage, &tb) : VK_NULL_HANDLE;
                if (!bvs[i]) {
                    x->res_unresolved++;
                    if (!x->dummy_bv) {
                        VkBufferViewCreateInfo dv = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO };

                        dv.buffer = x->dummy_buf.buf;
                        dv.format = VK_FORMAT_R8G8B8A8_UNORM;
                        dv.range = 16;
                        if (vkCreateBufferView(x->dev, &dv, NULL, &x->dummy_bv) != VK_SUCCESS) {
                            x->dummy_bv = VK_NULL_HANDLE;
                        }
                    }
                    bvs[i] = x->dummy_bv;
                }
                wd->pTexelBufferView = &bvs[i];
                break;
            }
            im = (b->kind == XB_TEXTURE && ref) ? xvk_get_image(s, task, ref, b->dim) : NULL;
            VkImageView v;
            bool is_snap = false;

            if (im) {
                uint32_t sk;

                for (sk = 0; sk < GBPVG_PASS_MAX_COLOR; sk++) {
                    if (im == x->snap_src[sk]) {
                        im = &x->snap_img[sk];
                        is_snap = true;
                        break;
                    }
                }
            }
            if (im && ref && !is_snap) {
                v = xvk_binding_view(s, task, ref, im, b->arrayed, false, b->comp);
            } else {
                v = im ? xvk_sampled_view(x, im, b->arrayed) : VK_NULL_HANDLE;
            }

            wd->descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            wd->pImageInfo = &ii[i];
            ii[i].sampler = VK_NULL_HANDLE;
            if (v && im->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                ii[i].imageView = v;
                ii[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            } else {
                ii[i].imageView = xvk_dummy_view(x, b->kind == XB_TEXTURE ? b->comp : 0xff);
                ii[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                if (b->kind == XB_TEXTURE) {
                    x->res_unresolved++;
                    if (ref) {
                        gbpvg_logf(GBC_VK, GBL_WARN, "texture fallback to dummy: pipe=%u %s slot=%u ref=%u want dim=%u arrayed=%u: %s"
                                   " (image %s%s layout=%d is_target=%d surf=%d hw=%d snap_src_set=%d)", st->pipeline_ref, b->fragment ? "frag" : "vert",
                                   b->metal_index, ref, b->dim, b->arrayed,
                                   !im ? "no host image" : !v ? "no sampled view" : "layout not SHADER_READ",
                                   im ? "dim=" : "-", im ? (im->dim ? "1/3d" : "2d") : "", im ? (int)im->layout : -1,
                                   im && (im == x->cur_color[0] || im == x->cur_color[1] || im == x->cur_color[2] || im == x->cur_color[3]),
                                   im ? im->by_surface : -1, im ? im->host_written : -1, x->snap_src[0] != NULL);
                    }
                }
            }
            break;
        }
        default: {                   /* samplers */
            uint32_t ref = b->fragment ? st->fsmp[b->metal_index & 15] : st->vsmp[b->metal_index & 15];
            VkSampler sm = (b->kind == XB_SAMPLER && ref) ? xvk_get_sampler(s, task, ref) : VK_NULL_HANDLE;

            wd->descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            wd->pImageInfo = &ii[i];
            ii[i].sampler = (b->kind == XB_STATIC_SAMPLER && b->static_smp) ? b->static_smp :
                            (sm ? sm : x->dummy_smp);
            ii[i].imageView = VK_NULL_HANDLE;
            ii[i].imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            break;
        }
        }
    }
    if (p->nb) {
        xvk_bind_descriptors(x, p, VK_PIPELINE_BIND_POINT_GRAPHICS, wr);
    }
    for (i = 0; i < p->nvb; i++) {
        uint32_t slotn = p->vb_index[i];
        const struct gbpvg_buf_bind *vb = &st->vbuf[slotn];
        XvkBuf *buf = vb->ref ? xvk_get_buffer(s, task, vb->ref) : NULL;
        VkBuffer handle = x->dummy_buf.buf;
        VkDeviceSize off = 0;

        if (buf && vb->offset < buf->size) {
            handle = buf->buf;
            off = vb->offset;
        } else {
            x->res_unresolved++;
        }
        vkCmdBindVertexBuffers(x->cb, slotn, 1, &handle, &off);
    }
    {
        uint64_t count = d->count, inst = d->instances, first_v = d->first, base_i = d->base_instance;
        uint32_t first_i = 0;
        int32_t base_v = (int32_t)d->base_vertex;

        if (d->indirect_ref) {
            /* indirect draw: the counts live in a guest buffer; read them when the pass is replayed */
            XvkBuf *ab = xvk_get_buffer(s, task, d->indirect_ref);
            uint32_t a[5] = { 0 }, need = d->indexed ? 20 : 16;

            if (!ab || !ab->map || d->indirect_off + need > ab->size) {
                x->draws_skip_res++;
                return false;
            }
            xvk_buf_sync(s, ab);
            memcpy(a, ab->map + d->indirect_off, need);
            count = a[0];
            inst = a[1];
            if (d->indexed) {
                first_i = a[2];
                base_v = (int32_t)a[3];
                base_i = a[4];
            } else {
                first_v = a[2];
                base_i = a[3];
            }
        }
        if (d->indexed) {
            XvkBuf *ib = xvk_get_buffer(s, task, d->index_buf_ref);

            if (!ib || d->first >= ib->size) {
                x->draws_skip_res++;
                return false;
            }
            vkCmdBindIndexBuffer(x->cb, ib->buf, d->first,
                                 d->index_type ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
            vkCmdDrawIndexed(x->cb, (uint32_t)count, (uint32_t)inst, first_i, base_v, (uint32_t)base_i);
        } else {
            vkCmdDraw(x->cb, (uint32_t)count, (uint32_t)inst, (uint32_t)first_v, (uint32_t)base_i);
        }
    }
    x->draws_exec++;
    return true;
}

/* Bitmask of colour attachments that the draw also samples (by image identity). */
static uint32_t xvk_draw_reads_target(GBPvgState *s, uint32_t task, const struct gbpvg_pass_state *st)
{
    struct gbpvg_xvk *x = s->xvk;
    uint32_t k, c, mask = 0;

    for (k = 0; k < GBPVG_PASS_MAX_TEX; k++) {
        uint32_t refs[2] = { st->ftex[k], st->vtex[k] };
        uint32_t j;

        for (j = 0; j < 2; j++) {
            XvkImage *im;

            if (!refs[j]) {
                continue;
            }
            im = xvk_get_image(s, task, refs[j], 0);
            if (im && im->samples > 1) {
                continue;                         /* a multisampled target cannot be snapshotted for sampling */
            }
            for (c = 0; im && c < GBPVG_PASS_MAX_COLOR; c++) {
                if (im == x->cur_color[c]) {
                    mask |= 1u << c;
                }
            }
        }
    }
    return mask;
}

/* A draw's sampled images must be in SHADER_READ_ONLY when the draw is recorded, and layouts cannot change inside a rendering
 * instance. The prepare phase transitions them, but by the time a draw replays an image can be in another layout (a copy left
 * it in TRANSFER_SRC/DST) or can be new (first seen at replay: UNDEFINED, no content yet); the draw then sampled the dummy
 * texture (missing text, blank tiles, flat backdrop blur). Returns whether any sampled image of the draw needs fixing; with
 * `apply` it uploads never-written images from guest memory and transitions them. `apply` is only valid outside a rendering
 * instance. Images that are attachments of this pass belong to the backdrop-read path and are skipped here. */
static bool xvk_draw_fix_layouts(GBPvgState *s, uint32_t task, const XvkDraw *dr, const VkFormat *cfmt, uint32_t ncolor,
                                 VkFormat dfmt, VkFormat sfmt, bool apply)
{
    struct gbpvg_xvk *x = s->xvk;
    const struct gbpvg_pass_state *st = &dr->st;
    XvkPipe *p;
    bool pending, need = false;
    uint32_t i, k;

    p = dr->prepared ? xvk_get_pipeline(s, task, st->pipeline_ref, cfmt, ncolor, dfmt, sfmt, dr->d.prim, dr->fmask, dr->vmask, 0, &pending) : NULL;
    if (!p) {
        return false;
    }
    for (i = 0; i < p->nb; i++) {
        const XvkPipeBind *b = &p->b[i];
        bool attachment = false;
        XvkImage *im;
        uint32_t ref;

        if (b->kind != XB_TEXTURE || b->dim == 4) {
            continue;
        }
        ref = b->fragment ? st->ftex[b->metal_index & 127] : st->vtex[b->metal_index & 127];
        im = ref ? xvk_get_image(s, task, ref, b->dim) : NULL;
        if (!im || !im->img || im->samples > 1 || im->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            continue;
        }
        for (k = 0; k < GBPVG_PASS_MAX_COLOR; k++) {
            attachment |= im == x->cur_color[k];
        }
        if (attachment || im == x->cur_depth) {
            continue;
        }
        need = true;
        if (apply) {
            if (im->layout == VK_IMAGE_LAYOUT_UNDEFINED && !im->host_written) {
                (void)xvk_upload_any(s, im, task);
            }
            xvk_cmd_begin(x);
            xvk_barrier(x, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            x->layout_fixes++;
            if (x->layout_fixes <= 5) {
                gbpvg_logf(GBC_VK, GBL_INFO, "late layout fix #%"PRIu64": draw sampled ref=%u pipe=%u not in SHADER_READ at replay, transitioned"
                           " (it was neither prepared nor left ready; before this fix the draw used a dummy texture)",
                           x->layout_fixes, ref, st->pipeline_ref);
            }
        }
    }
    return need;
}

static bool xvk_in_dump_window(const struct gbpvg_xvk *x)
{
    return x->dump_count && x->pass_seq + 1 >= x->dump_start && x->pass_seq <= (uint64_t)x->dump_start + x->dump_count;
}

static void xvk_end_pass_body(void *ctx, uint32_t task, const struct gbpvg_pass_state *st);

static void gbpvg_xvk_end_pass(void *ctx, uint32_t task, const struct gbpvg_pass_state *st)
{
    GBPvgState *gs = ctx;
    struct gbpvg_xvk *gx = gs->xvk;
    int64_t t0 = g_get_monotonic_time(), dt;

    gx->t_upload = gx->t_bufsync = gx->t_wait = gx->t_imgcreate = gx->t_prep = gx->t_rec = gx->t_getpipe = gx->t_getres = gx->t_bufcreate = 0;
    gx->n_bufcreate = 0;
    gx->shw_start_us = xsh.wait_us;
    gx->n_imgcreate = 0;
    xvk_end_pass_body(ctx, task, st);
    dt = g_get_monotonic_time() - t0;
    gx->t_rec = gx->t_rec ? (t0 + dt) - gx->t_rec : 0;
    gx->pass_us += (uint64_t)dt;
    if ((uint64_t)dt > gx->pass_max_us) {
        gx->pass_max_us = (uint64_t)dt;
    }
    if (dt > 100000) {
        gx->pass_slow++;
        gbpvg_logf(GBC_VK, GBL_WARN, "slow pass: %"PRId64" ms (task %u, %u draws; texture upload %"PRId64" ms, buffer sync %"PRId64" ms, GPU wait %"PRId64" ms, %u image creations %"PRId64" ms; prepare %"PRId64" ms of which get_pipeline %"PRId64" ms, shader wait %"PRIu64" ms; prepare+record %"PRId64" ms; %u buffer creations %"PRId64" ms)",
                   dt / 1000, task, gx->ndraws, gx->t_upload / 1000, gx->t_bufsync / 1000, gx->t_wait / 1000, gx->n_imgcreate, gx->t_imgcreate / 1000,
                   gx->t_prep / 1000, gx->t_getpipe / 1000, (xsh.wait_us - gx->shw_start_us) / 1000, gx->t_rec / 1000, gx->n_bufcreate, gx->t_bufcreate / 1000);
    }
}

static void xvk_end_pass_body(void *ctx, uint32_t task, const struct gbpvg_pass_state *st)
{
    GBPvgState *s = ctx;
    struct gbpvg_xvk *x = s->xvk;
    const struct gbpvg_pass_state *p = &x->pass0;
    VkRenderingAttachmentInfo ca[GBPVG_PASS_MAX_COLOR];
    uint32_t nq = 0, qi = 0;
    uint64_t vq_off[512];
    uint8_t vq_mode[512];
    VkRenderingAttachmentInfo da = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingAttachmentInfo sa = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    uint32_t i, k, n = 0, w = 0, h = 0;
    bool any = false;
    VkFormat cfmt[GBPVG_PASS_MAX_COLOR], dfmt = VK_FORMAT_UNDEFINED, sfmt = VK_FORMAT_UNDEFINED;
    XvkPipe *bound = NULL;

    (void)st;
    if (!x->pass_open) {
        return;
    }
    x->pass_open = false;
    task = x->pass_task;
    x->epoch++;
    x->cur_depth = NULL;
    memset(x->cur_color, 0, sizeof(x->cur_color));

    for (i = 0; i < GBPVG_PASS_MAX_COLOR; i++) {
        if (p->color[i].tex_ref) {
            x->cur_color[i] = xvk_get_image(s, task, p->color[i].tex_ref, 0);
            any |= x->cur_color[i] != NULL;
        }
    }
    if (p->depth.tex_ref) {
        x->cur_depth = xvk_get_image(s, task, p->depth.tex_ref, 0);
        any |= x->cur_depth != NULL;
    } else if (p->stencil.tex_ref) {
        x->cur_depth = xvk_get_image(s, task, p->stencil.tex_ref, 0);        /* a stencil-only pass */
        any |= x->cur_depth != NULL;
    }
    if (!any) {
        x->passes_skipped++;
        return;
    }

    for (i = 0; i < GBPVG_PASS_MAX_COLOR; i++) {
        cfmt[i] = x->cur_color[i] ? x->cur_color[i]->fmt : VK_FORMAT_UNDEFINED;
        if (x->cur_color[i]) {
            n = i + 1;
        }
    }
    if (x->cur_depth) {
        if (x->cur_depth->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) dfmt = x->cur_depth->fmt;
        if (x->cur_depth->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) sfmt = x->cur_depth->fmt;
    }
    x->cur_samples = 1;
    for (i = 0; i < GBPVG_PASS_MAX_COLOR; i++) {
        if (x->cur_color[i] && x->cur_color[i]->samples > 1) {
            x->cur_samples = x->cur_color[i]->samples;
            break;
        }
    }
    if (x->cur_samples == 1 && x->cur_depth && x->cur_depth->samples > 1) {
        x->cur_samples = x->cur_depth->samples;
    }
    /* A LOADed attachment whose guest pages changed is refreshed from them first. */
    for (i = 0; i < GBPVG_PASS_MAX_COLOR; i++) {
        XvkImage *im = x->cur_color[i];

        if (im && im->stale && !im->host_written && p->color[i].load != GBPVG_LOAD_CLEAR) {
            xvk_upload_any(s, im, task);
        }
        if (im) {
            im->stale = false;
        }
    }
    /* Everything the draws sample is uploaded and transitioned first: layouts cannot
     * change inside a rendering instance. */
    {
        int64_t tp0 = g_get_monotonic_time();

        for (i = 0; i < x->ndraws; i++) {
            xvk_prepare_draw(s, task, &x->rec[i], cfmt, n, dfmt, sfmt);
        }
        x->t_prep = g_get_monotonic_time() - tp0;
        x->t_rec = tp0;                          /* start of the recording phase, turned into a duration at the end */
    }
    n = 0;
    dfmt = sfmt = VK_FORMAT_UNDEFINED;

    xvk_cmd_begin(x);
    memset(ca, 0, sizeof(ca));
    /* Attachment position == fragment output location, so slots stay where the
     * guest put them; an unused slot below the highest one gets a null view. */
    for (i = 0; i < GBPVG_PASS_MAX_COLOR; i++) {
        if (x->cur_color[i]) {
            n = i + 1;
        }
        cfmt[i] = x->cur_color[i] ? x->cur_color[i]->fmt : VK_FORMAT_UNDEFINED;
    }
    for (i = 0; i < n; i++) {
        XvkImage *im = x->cur_color[i];

        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        if (!im) {
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            ca[i].storeOp = VK_ATTACHMENT_STORE_OP_NONE;
            continue;
        }
        xvk_barrier(x, im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        ca[i].imageView = im->samples > 1 ? im->view
                         : xvk_att_view(x, im, p->color[i].level, im->dim == 2 ? p->color[i].depth_plane : p->color[i].slice,
                                        p->rt_layers > 1 ? (uint32_t)p->rt_layers : 1);
        ca[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca[i].loadOp = p->color[i].load == GBPVG_LOAD_CLEAR ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                                             : VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (im->samples > 1 && p->color[i].resolve_ref && (p->color[i].store & 2u)) {
            XvkImage *rim = xvk_get_image(s, task, p->color[i].resolve_ref, 0);

            if (rim && rim->samples <= 1 && rim->fmt == im->fmt && rim->w == im->w && rim->h == im->h) {
                xvk_barrier(x, rim, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                ca[i].resolveMode = im->is_int ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_AVERAGE_BIT;
                ca[i].resolveImageView = rim->view;
                ca[i].resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                rim->host_written = true;
                rim->gpu_dirty = true;
                rim->wseq = x->pass_seq + 1;
                rim->stale = false;
                x->resolves++;
                if (!(p->color[i].store & 1u)) {
                    ca[i].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;    /* resolve only */
                }
            } else {
                gbpvg_logf(GBC_VK, GBL_WARN, "MSAA resolve target ref=%u unusable (image %d)", p->color[i].resolve_ref,
                           rim != NULL);
            }
        }
        ca[i].clearValue = xvk_clear_value(im, p->color[i].clear, false);
        im->host_written = true;
        im->gpu_dirty = true;
        im->wseq = x->pass_seq + 1;   /* same numbering as passNNNNN dumps */
        im->stale = false;
        {
            uint32_t lv = p->color[i].level < im->levels ? p->color[i].level : 0;
            uint32_t lw = im->w >> lv ? im->w >> lv : 1, lh = im->h >> lv ? im->h >> lv : 1;

            if (!w || lw < w) w = lw;
            if (!h || lh < h) h = lh;
        }
    }
    if (x->cur_depth) {
        XvkImage *im = x->cur_depth;

        xvk_barrier(x, im, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        da.imageView = im->samples > 1 ? im->view
                      : xvk_att_view(x, im, p->depth.tex_ref ? p->depth.level : p->stencil.level,
                                     im->dim == 2 ? p->depth.depth_plane : (p->depth.tex_ref ? p->depth.slice : p->stencil.slice),
                                     p->rt_layers > 1 ? (uint32_t)p->rt_layers : 1);
        da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        da.loadOp = p->depth.load == GBPVG_LOAD_CLEAR ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                                       : VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (im->samples > 1 && p->depth.resolve_ref && (p->depth.store & 2u)) {
            XvkImage *rim = xvk_get_image(s, task, p->depth.resolve_ref, 0);

            if (rim && rim->samples <= 1 && rim->fmt == im->fmt && rim->w == im->w && rim->h == im->h) {
                xvk_barrier(x, rim, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
                da.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
                da.resolveImageView = rim->view;
                da.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                rim->host_written = true;
                rim->gpu_dirty = true;
                rim->stale = false;
                if (!(p->depth.store & 1u)) {
                    da.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                }
            }
        }
        da.clearValue = xvk_clear_value(im, p->depth.clear, true);
        sa = da;                                   /* the stencil aspect has its own load/store/clear */
        sa.loadOp = p->stencil.load == GBPVG_LOAD_CLEAR ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        sa.storeOp = (p->stencil.store & 1u) || !p->stencil.tex_ref ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        sa.resolveMode = VK_RESOLVE_MODE_NONE;
        sa.resolveImageView = VK_NULL_HANDLE;
        sa.clearValue.depthStencil.depth = 0.0f;
        sa.clearValue.depthStencil.stencil = (uint32_t)p->stencil.clear[0];
        if (!p->stencil.tex_ref) {
            sa.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        }
        im->host_written = true;
        im->gpu_dirty = true;
        im->stale = false;
        {
            uint32_t lv = (p->depth.tex_ref ? p->depth.level : p->stencil.level) < im->levels ? (p->depth.tex_ref ? p->depth.level : p->stencil.level) : 0;
            uint32_t lw = im->w >> lv ? im->w >> lv : 1, lh = im->h >> lv ? im->h >> lv : 1;

            if (!w || lw < w) w = lw;
            if (!h || lh < h) h = lh;
        }
    }
    if (p->rt_width && p->rt_width < w) w = (uint32_t)p->rt_width;
    if (p->rt_height && p->rt_height < h) h = (uint32_t)p->rt_height;

    ri.renderArea.extent.width = w;
    ri.renderArea.extent.height = h;
    ri.colorAttachmentCount = n;
    ri.pColorAttachments = ca;
    if (x->cur_depth && (x->cur_depth->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        ri.pDepthAttachment = &da;
    }
    if (x->cur_depth && (x->cur_depth->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) {
        ri.pStencilAttachment = &sa;
    }
    ri.layerCount = 1;
    if (p->rt_layers > 1) {
        uint32_t lc = (uint32_t)p->rt_layers;

        for (i = 0; i < GBPVG_PASS_MAX_COLOR; i++) {
            if (x->cur_color[i] && xvk_att_layers(x->cur_color[i], lc) < lc) {
                lc = xvk_att_layers(x->cur_color[i], lc);
            }
        }
        if (x->cur_depth && xvk_att_layers(x->cur_depth, lc) < lc) {
            lc = xvk_att_layers(x->cur_depth, lc);
        }
        ri.layerCount = lc;
    }
    if (x->cur_depth) {
        if (x->cur_depth->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) dfmt = x->cur_depth->fmt;
        if (x->cur_depth->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) sfmt = x->cur_depth->fmt;
    }
    {
        uint32_t vi;

        for (vi = 0; vi < x->ndraws && nq < 512; vi++) {
            nq += x->rec[vi].st.visibility_mode ? 1 : 0;
        }
        if (nq && x->qpool) {
            vkCmdResetQueryPool(x->cb, x->qpool, 0, nq);
        } else {
            nq = 0;
        }
    }
    vkCmdBeginRendering(x->cb, &ri);
    for (i = 0; i < x->ndraws; i++) {
        uint32_t amask = xvk_draw_reads_target(s, task, &x->rec[i].st);
        bool relayout = xvk_draw_fix_layouts(s, task, &x->rec[i], cfmt, n, dfmt, sfmt, false);

        if (amask || relayout) {
            /* Metal lets a draw sample the attachments it renders into (backdrop reads); Vulkan does
             * not inside a rendering instance. Snapshot those targets, then continue with LOAD.
             * The same split also repairs a sampled image that is not in SHADER_READ at replay (see
             * xvk_draw_fix_layouts). */
            vkCmdEndRendering(x->cb);
            xvk_cmd_begin(x);
            if (relayout) {
                (void)xvk_draw_fix_layouts(s, task, &x->rec[i], cfmt, n, dfmt, sfmt, true);
                xvk_cmd_begin(x);
            }
            for (k = 0; k < GBPVG_PASS_MAX_COLOR; k++) {
                XvkImage *alias = (amask & (1u << k)) ? x->cur_color[k] : NULL;
                VkImageCopy rg = { 0 };

                if (!alias || alias->dim != 0 || alias->aspect != VK_IMAGE_ASPECT_COLOR_BIT) {
                    continue;
                }
                if (!x->snap_img[k].img || x->snap_img[k].w != alias->w || x->snap_img[k].h != alias->h ||
                    x->snap_img[k].mtl_fmt != alias->mtl_fmt) {
                    xvk_destroy_image(x, &x->snap_img[k]);
                    x->snap_img[k].used = xvk_create_image(x, &x->snap_img[k], alias->mtl_fmt, alias->w, alias->h, 1, 0, 1);
                    x->snap_img[k].layout = VK_IMAGE_LAYOUT_UNDEFINED;
                    xvk_cmd_begin(x);
                }
                if (!x->snap_img[k].img) {
                    continue;
                }
                xvk_barrier(x, alias, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                xvk_barrier(x, &x->snap_img[k], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                rg.srcSubresource.aspectMask = rg.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                rg.srcSubresource.layerCount = rg.dstSubresource.layerCount = 1;
                rg.extent.width = alias->w;
                rg.extent.height = alias->h;
                rg.extent.depth = 1;
                vkCmdCopyImage(x->cb, alias->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, x->snap_img[k].img,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
                xvk_barrier(x, &x->snap_img[k], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                x->snap_src[k] = alias;
                x->snapshots++;
            }
            for (k = 0; k < n; k++) {
                ca[k].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                if (x->cur_color[k]) {
                    xvk_barrier(x, x->cur_color[k], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                }
            }
            da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            sa.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            vkCmdBeginRendering(x->cb, &ri);
            bound = NULL;
        }
        if (x->rec[i].st.visibility_mode && qi < nq) {
            vkCmdBeginQuery(x->cb, x->qpool, qi, x->rec[i].st.visibility_mode == 2 ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
            xvk_replay_draw(s, task, &x->rec[i], &bound, w, h, cfmt, n, dfmt, sfmt);
            vkCmdEndQuery(x->cb, x->qpool, qi);
            vq_off[qi] = x->rec[i].st.visibility_offset;
            vq_mode[qi] = (uint8_t)x->rec[i].st.visibility_mode;
            qi++;
        } else {
            xvk_replay_draw(s, task, &x->rec[i], &bound, w, h, cfmt, n, dfmt, sfmt);
        }
        memset(x->snap_src, 0, sizeof(x->snap_src));
        /* debug: after each draw of a pass that samples a screen-sized texture, dump the target */
        bool dmatch = x->dump_pipe && x->cur_color[0] &&
                      (x->dump_target ? x->cur_color[0]->ref == x->dump_target : x->rec[i].st.pipeline_ref == x->dump_pipe);

        if (x->dump_dir[0] && dmatch && x->dump_skip) {
            x->dump_skip--;
        } else if (x->dump_dir[0] && x->dump_draws < 40 && x->cur_color[0] && x->cur_color[0]->w >= 1900 &&
            (dmatch || (!x->dump_pipe && (x->rec[i].st.ftex[3] || ((x->dump_all || xvk_in_dump_window(x)) && x->ndraws >= 4)))) && !x->cur_color[0]->dim) {
            XvkImage *big = xvk_get_image(s, task, x->rec[i].st.ftex[3], 0);

            if (x->dump_pipe || (big && big->w >= 1900) || ((x->dump_all || xvk_in_dump_window(x)) && x->ndraws >= 4)) {
                char dn[96];

                for (k = 0; k < GBPVG_PASS_MAX_TEX; k++) {
                    uint32_t tr = x->rec[i].st.ftex[k];
                    XvkImage *ti = tr ? xvk_get_image(s, task, tr, 0) : NULL;

                    if (ti) {
                        gbpvg_logf(GBC_VK, GBL_INFO, "dumpdraw pass=%"PRIu64" d=%u pipe=%u t%u ref=%u %ux%u fmt=%u "
                                   "surf=%d host_written=%d stale=%d layout=%d target_ref=%u same=%d", x->pass_seq + 1, i,
                                   x->rec[i].st.pipeline_ref, k, tr, ti->w, ti->h, ti->mtl_fmt, ti->by_surface,
                                   ti->host_written, ti->stale, (int)ti->layout, x->cur_color[0]->ref, ti == x->cur_color[0]);
                    }
                }
                vkCmdEndRendering(x->cb);
                xvk_flush(x);
                snprintf(dn, sizeof(dn), "draw%03"PRIu64"_pass%"PRIu64"_d%u_tex%u", x->dump_draws++,
                         x->pass_seq + 1, i, x->rec[i].st.ftex[3]);
                xvk_dump_image(x, x->cur_color[0], x->dump_dir, dn);
                if (x->dump_pipe && x->dump_draws < 6) {
                    const struct gbpvg_pass_state *q = &x->rec[i].st;
                    uint32_t bi;
                    bool pend;
                    XvkPipe *dp = xvk_get_pipeline(s, task, q->pipeline_ref, cfmt, n, dfmt, sfmt, x->rec[i].d.prim, x->rec[i].fmask, x->rec[i].vmask, 0, &pend);

                    for (bi = 0; dp && bi < dp->nb; bi++) {
                        const XvkPipeBind *pb = &dp->b[bi];
                        uint32_t rr = pb->kind == XB_TEXTURE ? (pb->fragment ? q->ftex[pb->metal_index & 127] : q->vtex[pb->metal_index & 127])
                                    : pb->kind == XB_BUFFER ? (pb->fragment ? q->fbuf[pb->metal_index & 31].ref : q->vbuf[pb->metal_index & 31].ref)
                                    : pb->kind == XB_SAMPLER ? (pb->fragment ? q->fsmp[pb->metal_index & 15] : q->vsmp[pb->metal_index & 15]) : 0;

                        gbpvg_logf(GBC_VK, GBL_INFO, "dumppipe pipe=%u bind#%u kind=%d stage=%s metal_index=%u binding=%u ref=%u dim=%u arr=%u static_smp=%d",
                                   q->pipeline_ref, bi, (int)pb->kind, pb->fragment ? "frag" : "vert", pb->metal_index,
                                   pb->binding, rr, pb->dim, pb->arrayed, pb->static_smp != VK_NULL_HANDLE);
                    }

                    for (bi = 0; bi < 8; bi++) {
                        const struct gbpvg_buf_bind *bb = bi < 4 ? &q->vbuf[bi] : &q->fbuf[bi - 4 + 0];
                        XvkBuf *bf = bb->ref ? xvk_get_buffer(s, task, bb->ref) : NULL;

                        if (bf && bf->map && bb->offset + 64 <= bf->size) {
                            const float *fl = (const float *)(bf->map + bb->offset);

                            gbpvg_logf(GBC_VK, GBL_INFO, "dumppipe draw%u %s%u ref=%u off=%"PRIu64" f[0..15]=%g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g",
                                       (unsigned)x->dump_draws, bi < 4 ? "v" : "f", bi < 4 ? bi : bi - 4, bb->ref, bb->offset,
                                       fl[0], fl[1], fl[2], fl[3], fl[4], fl[5], fl[6], fl[7], fl[8], fl[9], fl[10], fl[11],
                                       fl[12], fl[13], fl[14], fl[15]);
                        }
                    }
                }
                if (x->dump_pipe && x->dump_draws < 6 && x->rec[i].st.ftex[1]) {
                    XvkImage *li = xvk_get_image(s, task, x->rec[i].st.ftex[1], 1);

                    if (li && li->dim == 1 && li->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
                        li->bpp == 4 && xvk_read_image(x, li)) {
                        const float *lf = (const float *)x->rb_map;
                        uint32_t nz = 0, kk, nlut = li->w < 16384 ? li->w : 16384;

                        for (kk = 0; kk < nlut; kk++) {
                            nz += lf[kk] != 0.0f;
                        }
                        gbpvg_logf(GBC_VK, GBL_INFO, "dumppipe LUT ref=%u w=%u fmt=%u nonzero=%u first=%g %g %g %g mid=%g last=%g",
                                   li->ref, li->w, li->mtl_fmt, nz, lf[0], lf[1], lf[2], lf[3], lf[nlut / 2], lf[nlut - 1]);
                        xvk_barrier(x, li, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    }
                }
                if (x->dump_pipe && x->rec[i].st.ftex[0]) {
                    XvkImage *si = xvk_get_image(s, task, x->rec[i].st.ftex[0], 0);

                    if (si && si != x->cur_color[0] && si->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                        snprintf(dn, sizeof(dn), "draw%03"PRIu64"_src_t0_ref%u", x->dump_draws, x->rec[i].st.ftex[0]);
                        xvk_dump_image(x, si, x->dump_dir, dn);
                    }
                }
                xvk_cmd_begin(x);
                for (k = 0; k < n; k++) {
                    ca[k].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                    if (x->cur_color[k]) {
                        xvk_barrier(x, x->cur_color[k], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                    }
                }
                vkCmdBeginRendering(x->cb, &ri);
                bound = NULL;
            }
        }
    }
    vkCmdEndRendering(x->cb);
    xvk_flush(x);
    if (qi && p->visibility_buf) {
        /* occlusion results: every draw ran in its own query; draws that share an offset accumulate */
        uint64_t res[512], val[512];
        uint32_t k2, j2;
        XvkBuf *vb = xvk_get_buffer(s, task, p->visibility_buf);

        if (vb && vkGetQueryPoolResults(x->dev, x->qpool, 0, qi, sizeof(res), res, 8,
                                        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
            for (k2 = 0; k2 < qi; k2++) {
                bool seen = false;

                for (j2 = 0; j2 < k2; j2++) {
                    if (vq_off[j2] == vq_off[k2]) {
                        seen = true;
                        break;
                    }
                }
                if (seen) {
                    continue;
                }
                val[k2] = 0;
                for (j2 = k2; j2 < qi; j2++) {
                    if (vq_off[j2] == vq_off[k2]) {
                        val[k2] += res[j2];
                    }
                }
                if (vq_mode[k2] == 1 && val[k2]) {
                    val[k2] = 1;
                }
                if (vq_off[k2] + 8 <= vb->size) {
                    struct gbpvg_io_fail fl = { 0, 0, 0 };

                    if (gbpvg_exec_task_io(&s->decode, vb->task, vb->gva + vq_off[k2], &val[k2], 8, true, &fl)) {
                        x->vis_results++;
                    } else {
                        x->vis_dropped++;
                    }
                }
            }
            vb->stale = true;
        } else {
            x->vis_dropped += qi;
        }
    }

    x->pass_seq++;
    if (x->dump_all && x->pass_seq >= x->dump_start + x->dump_count) {
        x->dump_all = false;
    }
    if (x->dump_dir[0] && (x->pass_seq & 15) == 0 && access("/tmp/gbpvg-dump-now", F_OK) == 0) {
        /* touch /tmp/gbpvg-dump-now right before a UI action: the next GBPVG_PASS_DUMP_COUNT passes (default 24) are dumped */
        x->dump_start = (uint32_t)x->pass_seq + 1;
        x->dump_draws = 0;
        x->dump_all = true;                          /* per-draw dumps of every big (>= 8 draws) screen pass in the window */
        x->upload_dumps = 0;                         /* texture uploads are dumped again too */
        unlink("/tmp/gbpvg-dump-now");
        gbpvg_logf(GBC_VK, GBL_INFO, "pass dump armed from pass %"PRIu64" (%u passes)", x->pass_seq + 1, x->dump_count);
    }
    if (x->dump_dir[0] &&
        ((x->pass_seq >= x->dump_start && x->pass_seq < x->dump_start + x->dump_count) ||
         (x->cur_color[0] && x->cur_color[0]->by_surface && x->ndraws >= 4 && x->big_dumped < 40 && ++x->big_dumped))) {
        char nm[sizeof(x->dump_dir) + 32];
        FILE *f;

        for (i = 0; i < GBPVG_PASS_MAX_COLOR; i++) {
            if (x->cur_color[i] && x->cur_color[i]->aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
                snprintf(nm, sizeof(nm), "pass%05"PRIu64"_c%u_%ux%u_fmt%u%s", x->pass_seq, i,
                         x->cur_color[i]->w, x->cur_color[i]->h, x->cur_color[i]->mtl_fmt,
                         x->cur_color[i]->by_surface ? "_surface" : "");
                xvk_dump_image(x, x->cur_color[i], x->dump_dir, nm);
            }
        }
        snprintf(nm, sizeof(nm), "%s/pass%05"PRIu64".txt", x->dump_dir, x->pass_seq);
        f = fopen(nm, "w");
        if (f) {
            fprintf(f, "pass %"PRIu64" target_ref=%u task=%u draws=%u rt=%"PRIu64"x%"PRIu64" load0=%u store0=%u clear0=(%g %g %g %g)\n",
                    x->pass_seq, x->cur_color[0] ? x->cur_color[0]->ref : 0, task, x->ndraws, p->rt_width, p->rt_height, p->color[0].load,
                    p->color[0].store, p->color[0].clear[0], p->color[0].clear[1], p->color[0].clear[2],
                    p->color[0].clear[3]);
            for (i = 0; i < x->ndraws; i++) {
                const struct gbpvg_draw *d = &x->rec[i].d;
                const struct gbpvg_pass_state *q = &x->rec[i].st;

                {
                    unsigned kt, nt = 0;
                    char tl[96] = "";
                    for (kt = 0; kt < GBPVG_PASS_MAX_TEX && nt < 8; kt++) {
                        if (q->ftex[kt]) {
                            snprintf(tl + strlen(tl), sizeof(tl) - strlen(tl), " t%u=%u", kt, q->ftex[kt]);
                            nt++;
                        }
                    }
                    fprintf(f, "  tex:%s\n", tl);
                    {
                        char sl[512] = "";
                        unsigned sk;

                        for (sk = 0; sk < 16; sk++) {
                            uint32_t sr = q->fsmp[sk];
                            uint8_t sdb[64];
                            struct gbpvg_decode_object_entry se;
                            struct gbpvg_res_sampler ss;
                            uint32_t sdl;

                            if (!sr) {
                                continue;
                            }
                            sdl = gbpvg_exec_fetch_desc(&s->decode, task, sr, sdb, sizeof(sdb), &se);
                            if (sdl && gbpvg_res_decode_sampler(sdb, sdl, &ss)) {
                                snprintf(sl + strlen(sl), sizeof(sl) - strlen(sl), " s%u=ref%u[%s min%u mag%u mip%u addr%u,%u aniso%u lod%g..%g]", sk, sr,
                                         ss.normalized ? "norm" : "PIXEL", ss.min_filter, ss.mag_filter, ss.mip_filter, ss.addr_s, ss.addr_t, ss.aniso, ss.lod_min, ss.lod_max);
                            }
                        }
                        fprintf(f, "  smp:%s\n", sl);
                    }
                    fprintf(f, "  bufs: ib=%u", d->index_buf_ref);
                    for (kt = 0; kt < GBPVG_PASS_MAX_BUF; kt++) {
                        if (q->vbuf[kt].ref) {
                            fprintf(f, " v%u=%u/%"PRIu64, kt, q->vbuf[kt].ref, q->vbuf[kt].offset);
                        }
                    }
                    for (kt = 0; kt < GBPVG_PASS_MAX_BUF; kt++) {
                        if (q->fbuf[kt].ref) {
                            fprintf(f, " f%u=%u/%"PRIu64, kt, q->fbuf[kt].ref, q->fbuf[kt].offset);
                        }
                    }
                    fprintf(f, "\n");
                }
                {
                    uint8_t dd2[64];
                    struct gbpvg_decode_object_entry de;
                    struct gbpvg_res_depth_stencil dsx = { 0 };
                    uint32_t dl2 = q->depth_stencil_ref ? gbpvg_exec_fetch_desc(&s->decode, task, q->depth_stencil_ref, dd2, sizeof(dd2), &de) : 0;
                    bool okd = dl2 && gbpvg_res_decode_depth_stencil(dd2, dl2, &dsx);

                    fprintf(f, "  raster: depth_ref=%u compare=%d write=%d cull=%"PRIu64" winding=%"PRIu64" clip=%"PRIu64" fill=%"PRIu64
                            " bias=(%g %g %g) depthatt=%u(load %u store %u clear %g)\n", q->depth_stencil_ref, okd ? (int)dsx.depth_compare : -1,
                            okd ? (int)dsx.depth_write : -1, q->cull_mode, q->winding, q->depth_clip, q->fill_mode, q->depth_bias[0],
                            q->depth_bias[1], q->depth_bias[2], p->depth.tex_ref, p->depth.load, p->depth.store, p->depth.clear[0]);
                }
                fprintf(f, "  draw %u pipe=%u prim=%u %s count=%"PRIu64" inst=%"PRIu64" first=%"PRIu64
                        " vp=%s(%g,%g,%g,%g) sc=%s ftex0=%u fsmp0=%u fbuf0=%u/%"PRIu64" vbuf0=%u/%"PRIu64"\n",
                        i, q->pipeline_ref, d->prim, d->indexed ? "indexed" : "plain", d->count, d->instances,
                        d->first, q->has_viewport ? "y" : "n", q->viewport[0], q->viewport[1],
                        q->viewport[2], q->viewport[3], q->has_scissor ? "y" : "n", q->ftex[0], q->fsmp[0],
                        q->fbuf[0].ref, q->fbuf[0].offset, q->vbuf[0].ref, q->vbuf[0].offset);
            }
            fclose(f);
            f = NULL;
            {   /* every small texture the draws of this pass sample (once per pass and ref): what the shaders actually read */
                uint32_t seen[16], ns = 0, di, tk, sk;

                for (di = 0; di < x->ndraws && ns < 16; di++) {
                    for (tk = 0; tk < GBPVG_PASS_MAX_TEX && ns < 16; tk++) {
                        uint32_t tr = x->rec[di].st.ftex[tk];
                        XvkImage *ti;
                        bool dup = false;

                        for (sk = 0; sk < ns; sk++) {
                            dup |= seen[sk] == tr;
                        }
                        if (!tr || dup) {
                            continue;
                        }
                        seen[ns++] = tr;
                        ti = xvk_get_image(s, task, tr, 0);
                        if (ti && ti != x->cur_color[0] && (uint64_t)ti->w * ti->h <= (1u << 21) && !ti->dim &&
                            ti->samples <= 1 && ti->aspect == VK_IMAGE_ASPECT_COLOR_BIT && ti->w > 1) {
                            snprintf(nm, sizeof(nm), "src_pass%05"PRIu64"_t%u_ref%u_%ux%u_fmt%u", x->pass_seq, tk, tr, ti->w, ti->h, ti->mtl_fmt);
                            xvk_dump_image(x, ti, x->dump_dir, nm);
                        }
                    }
                }
            }
        }
    }
}

/* ---- blit segment ---------------------------------------------------------------- */


/* Blits are applied to the guest pages that back the destination: the host images are then
 * refreshed from those pages the usual way (stale flag), whatever shape the shader later asks for. */
/* ---- blit helpers: levels, slices, 3D planes, depth/stencil aspects ------------------------------- */

static void xvk_level_dims(const XvkImage *im, uint32_t level, uint32_t *w, uint32_t *h, uint32_t *d)
{
    *w = im->w >> level ? im->w >> level : 1;
    *h = im->dim == 1 ? 1 : (im->h >> level ? im->h >> level : 1);
    *d = im->dim == 2 ? (im->depth >> level ? im->depth >> level : 1) : 1;
}

/* Aspect and bytes per texel that a buffer copy of `im` moves. options: MTLBlitOption (1 depth, 2 stencil). */
static bool xvk_copy_aspect(const XvkImage *im, uint32_t options, VkImageAspectFlags *asp, uint32_t *bpp)
{
    if (im->aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
        *asp = im->aspect;
        *bpp = im->bpp;
    } else if (im->aspect == VK_IMAGE_ASPECT_DEPTH_BIT) {
        *asp = im->aspect;
        *bpp = im->bpp;
    } else if (im->aspect == VK_IMAGE_ASPECT_STENCIL_BIT) {
        *asp = im->aspect;
        *bpp = 1;
    } else if (options & 2u) {
        *asp = VK_IMAGE_ASPECT_STENCIL_BIT;
        *bpp = 1;
    } else {
        *asp = VK_IMAGE_ASPECT_DEPTH_BIT;
        *bpp = 4;
    }
    return *bpp != 0;
}

/* The host image of a guest texture, wherever it was first created (the descriptor fixes its shape). */
static XvkImage *xvk_blit_image(GBPvgState *s, uint32_t task, uint32_t ref)
{
    return xvk_get_image(s, task, ref, 0);
}

/* texture region -> guest buffer memory. */
static bool xvk_blit_tex_to_buf(GBPvgState *s, uint32_t task, const uint8_t *rec)
{
    struct gbpvg_xvk *x = s->xvk;
    uint32_t src = xvk_u32(rec + 8), dst = xvk_u32(rec + 12);
    uint64_t ox = xvk_u64(rec + 16), oy = xvk_u64(rec + 24), oz = xvk_u64(rec + 32);
    uint64_t w = xvk_u64(rec + 40), h = xvk_u64(rec + 48), d = xvk_u64(rec + 56);
    uint64_t dst_off = xvk_u64(rec + 64), bpr = xvk_u64(rec + 72), bpi = xvk_u64(rec + 80);
    uint32_t slice = xvk_u16(rec + 88), level = xvk_u16(rec + 90), options = xvk_u16(rec + 92);
    XvkImage *im = xvk_blit_image(s, task, src);
    XvkBuf *db = xvk_get_buffer(s, task, dst);
    VkImageAspectFlags asp;
    VkBufferImageCopy bic;
    uint32_t bpp, lw, lh, ld;
    uint64_t y, z, row_bytes, total;
    const uint8_t *px;

    if (!d) {
        d = 1;
    }
    if (!im || !db || im->samples > 1 || level >= im->levels || !w || !h || !xvk_copy_aspect(im, options, &asp, &bpp)) {
        goto skip;
    }
    xvk_level_dims(im, level, &lw, &lh, &ld);
    if (ox + w > lw || oy + h > lh || (im->dim == 2 ? oz + d > ld : (d != 1 || oz != 0)) ||
        (im->dim != 2 && slice >= (im->layers > 1 ? im->layers : 1))) {
        goto skip;
    }
    row_bytes = w * bpp;
    total = row_bytes * h * d;
    if (total > (256ull << 20) || !xvk_ensure_readback(x, total)) {
        goto skip;
    }
    if (im->stale && !im->host_written) {
        xvk_upload_any(s, im, task);
    }
    xvk_cmd_begin(x);
    xvk_barrier(x, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&bic, 0, sizeof(bic));
    bic.bufferRowLength = (uint32_t)w;
    bic.bufferImageHeight = (uint32_t)h;
    bic.imageSubresource.aspectMask = asp;
    bic.imageSubresource.mipLevel = level;
    bic.imageSubresource.baseArrayLayer = im->dim == 2 ? 0 : slice;
    bic.imageSubresource.layerCount = 1;
    bic.imageOffset.x = (int32_t)ox;
    bic.imageOffset.y = (int32_t)oy;
    bic.imageOffset.z = im->dim == 2 ? (int32_t)oz : 0;
    bic.imageExtent.width = (uint32_t)w;
    bic.imageExtent.height = (uint32_t)h;
    bic.imageExtent.depth = (uint32_t)d;
    vkCmdCopyImageToBuffer(x->cb, im->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, x->rb, 1, &bic);
    xvk_flush(x);
    if (x->rb_cached) {
        VkMappedMemoryRange mr = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };

        mr.memory = x->rb_mem;
        mr.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(x->dev, 1, &mr);
    }
    px = x->rb_map;
    if (!bpr) {
        bpr = row_bytes;
    }
    if (!bpi) {
        bpi = bpr * h;
    }
    for (z = 0; z < d; z++) {
        for (y = 0; y < h; y++) {
            struct gbpvg_io_fail fl = { 0, 0, 0 };
            uint64_t da = db->gva + dst_off + z * bpi + y * bpr;

            if (!gbpvg_exec_task_io(&s->decode, db->task, da, (void *)(px + (z * h + y) * row_bytes), row_bytes, true, &fl)) {
                gbpvg_exec_report_io_fail(&s->decode, ++x->io_fail_seq, db->task, "blit 0x12e dst", true, da, row_bytes, &fl);
                return false;
            }
        }
    }
    db->stale = true;
    return true;
skip:
    gbpvg_logf(GBC_VK, GBL_WARN, "blit 0x12e (texture->buffer) skipped: src=%u image=%d dst=%u buffer=%d level=%u slice=%u "
               "region %"PRIu64"+%"PRIu64" x %"PRIu64"+%"PRIu64" x %"PRIu64"+%"PRIu64,
               src, im != NULL, dst, db != NULL, level, slice, ox, w, oy, h, oz, d);
    return false;
}

/* texture region -> texture region (0x12f/0x130 one subresource, 0x13e whole slice/level runs). */
static bool xvk_blit_copy_tex(GBPvgState *s, uint32_t task, uint32_t src, uint32_t dst, uint64_t sx, uint64_t sy,
                              uint64_t sz, uint64_t w, uint64_t h, uint64_t d, uint64_t dx, uint64_t dy, uint64_t dz,
                              uint32_t sslice, uint32_t slevel, uint32_t dslice, uint32_t dlevel, uint32_t nslices,
                              uint32_t nlevels, bool whole)
{
    struct gbpvg_xvk *x = s->xvk;
    XvkImage *si = xvk_blit_image(s, task, src), *di = xvk_blit_image(s, task, dst);
    VkImageCopy rg[GBPVG_RES_MAX_MIPS];
    uint32_t l, nr = 0;
    bool same;
    char why[160] = "";

    if (!si || !di || si->aspect != di->aspect || (si->samples > 1 ? si->samples : 1) != (di->samples > 1 ? di->samples : 1) || si->bpp != di->bpp || nlevels > GBPVG_RES_MAX_MIPS ||
        slevel + nlevels > si->levels || dlevel + nlevels > di->levels) {
        if (si && di) {
            snprintf(why, sizeof(why), "aspect %u/%u samples %u/%u bpp %u/%u levels %u/%u", si->aspect, di->aspect, si->samples,
                     di->samples, si->bpp, di->bpp, si->levels, di->levels);
        }
        goto skip;
    }
    memset(rg, 0, sizeof(rg));
    for (l = 0; l < nlevels; l++) {
        uint32_t slw, slh, sld, dlw, dlh, dld;

        xvk_level_dims(si, slevel + l, &slw, &slh, &sld);
        xvk_level_dims(di, dlevel + l, &dlw, &dlh, &dld);
        rg[l].srcSubresource.aspectMask = rg[l].dstSubresource.aspectMask = si->aspect;
        rg[l].srcSubresource.mipLevel = slevel + l;
        rg[l].dstSubresource.mipLevel = dlevel + l;
        rg[l].srcSubresource.baseArrayLayer = si->dim == 2 ? 0 : sslice;
        rg[l].dstSubresource.baseArrayLayer = di->dim == 2 ? 0 : dslice;
        rg[l].srcSubresource.layerCount = rg[l].dstSubresource.layerCount = si->dim == 2 ? 1 : (nslices ? nslices : 1);
        if (whole) {
            rg[l].extent.width = slw < dlw ? slw : dlw;
            rg[l].extent.height = slh < dlh ? slh : dlh;
            rg[l].extent.depth = sld < dld ? sld : dld;
        } else {
            if (sx + w > slw || sy + h > slh || dx + w > dlw || dy + h > dlh ||
                (si->dim == 2 ? sz + d > sld : 0) || (di->dim == 2 ? dz + d > dld : 0)) {
                snprintf(why, sizeof(why), "bounds src(%"PRIu64",%"PRIu64")+%"PRIu64"x%"PRIu64" of %ux%u dst(%"PRIu64",%"PRIu64") of %ux%u",
                         sx, sy, w, h, slw, slh, dx, dy, dlw, dlh);
                goto skip;
            }
            rg[l].srcOffset.x = (int32_t)sx; rg[l].srcOffset.y = (int32_t)sy;
            rg[l].srcOffset.z = si->dim == 2 ? (int32_t)sz : 0;
            rg[l].dstOffset.x = (int32_t)dx; rg[l].dstOffset.y = (int32_t)dy;
            rg[l].dstOffset.z = di->dim == 2 ? (int32_t)dz : 0;
            rg[l].extent.width = (uint32_t)w; rg[l].extent.height = (uint32_t)h;
            rg[l].extent.depth = (si->dim == 2 || di->dim == 2) ? (uint32_t)(d ? d : 1) : 1;
        }
        nr++;
    }
    if (!nr) {
        goto skip;
    }
    same = si == di;
    if (same) {
        /* VUID-vkCmdCopyImage-pRegions-00124: source and destination regions of one image must not overlap. A copy onto
         * itself is a no-op; a shifted overlapping copy would need a staging round trip (not seen yet): skip it. */
        uint32_t k, kept = 0;

        for (k = 0; k < nr; k++) {
            bool ident = rg[k].srcOffset.x == rg[k].dstOffset.x && rg[k].srcOffset.y == rg[k].dstOffset.y &&
                         rg[k].srcOffset.z == rg[k].dstOffset.z &&
                         rg[k].srcSubresource.mipLevel == rg[k].dstSubresource.mipLevel &&
                         rg[k].srcSubresource.baseArrayLayer == rg[k].dstSubresource.baseArrayLayer;
            bool ovl = rg[k].srcSubresource.mipLevel == rg[k].dstSubresource.mipLevel &&
                       rg[k].srcSubresource.baseArrayLayer < rg[k].dstSubresource.baseArrayLayer + rg[k].dstSubresource.layerCount &&
                       rg[k].dstSubresource.baseArrayLayer < rg[k].srcSubresource.baseArrayLayer + rg[k].srcSubresource.layerCount &&
                       rg[k].srcOffset.x < rg[k].dstOffset.x + (int32_t)rg[k].extent.width &&
                       rg[k].dstOffset.x < rg[k].srcOffset.x + (int32_t)rg[k].extent.width &&
                       rg[k].srcOffset.y < rg[k].dstOffset.y + (int32_t)rg[k].extent.height &&
                       rg[k].dstOffset.y < rg[k].srcOffset.y + (int32_t)rg[k].extent.height &&
                       rg[k].srcOffset.z < rg[k].dstOffset.z + (int32_t)rg[k].extent.depth &&
                       rg[k].dstOffset.z < rg[k].srcOffset.z + (int32_t)rg[k].extent.depth;

            if (ident) {
                continue;
            }
            if (ovl) {
                goto skip;
            }
            rg[kept++] = rg[k];
        }
        nr = kept;
        if (!nr) {
            return true;
        }
    }
    if (si->stale && !si->host_written) {
        xvk_upload_any(s, si, task);
    }
    if (di->stale && !di->host_written && !whole && (dx || dy || w != di->w || h != di->h)) {
        xvk_upload_any(s, di, task);           /* partial overwrite keeps the rest of the destination */
    }
    xvk_cmd_begin(x);
    if (same) {
        xvk_barrier(x, si, VK_IMAGE_LAYOUT_GENERAL);
    } else {
        xvk_barrier(x, si, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        xvk_barrier(x, di, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    }
    vkCmdCopyImage(x->cb, si->img, same ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, di->img,
                   same ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, nr, rg);
    xvk_flush(x);
    if (x->blit_logs++ < 400) {
        gbpvg_logf(GBC_VK, GBL_INFO, "blit texture->texture src=%u(%ux%u fmt%u by_surface=%d) dst=%u(%ux%u fmt%u by_surface=%d) regions=%u "
                   "r0 src(%d,%d) dst(%d,%d) %ux%u", src, si->w, si->h, si->mtl_fmt, si->by_surface, dst, di->w, di->h, di->mtl_fmt,
                   di->by_surface, nr, rg[0].srcOffset.x, rg[0].srcOffset.y, rg[0].dstOffset.x, rg[0].dstOffset.y,
                   rg[0].extent.width, rg[0].extent.height);
    }
    di->host_written = true;
    di->gpu_dirty = true;
    di->stale = false;
    return true;
skip:
    gbpvg_logf(GBC_VK, GBL_WARN, "blit texture->texture skipped: src=%u dst=%u (image %d/%d) levels %u/%u+%u slices %u/%u+%u %s", src, dst,
               si != NULL, di != NULL, slevel, dlevel, nlevels, sslice, dslice, nslices, why);
    return false;
}

/* generateMipmapsForTexture: a linear blit chain level by level, all layers. */
static bool xvk_blit_generate_mips(GBPvgState *s, uint32_t task, uint32_t ref)
{
    struct gbpvg_xvk *x = s->xvk;
    XvkImage *im = xvk_blit_image(s, task, ref);
    VkFormatProperties fp;
    VkFilter filt;
    uint32_t l, nla;

    if (!im || im->levels < 2 || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT || im->samples > 1) {
        gbpvg_logf(GBC_VK, GBL_WARN, "generateMipmaps skipped: ref=%u image=%d", ref, im != NULL);
        return false;
    }
    if (im->stale && !im->host_written) {
        xvk_upload_any(s, im, task);
    }
    vkGetPhysicalDeviceFormatProperties(x->phys, im->fmt, &fp);
    filt = (!im->is_int && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) &&
            (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    nla = im->dim != 2 && im->layers > 1 ? im->layers : 1;
    xvk_cmd_begin(x);
    xvk_barrier(x, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    for (l = 1; l < im->levels; l++) {
        VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
        VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        VkImageBlit bl;
        uint32_t aw, ah, ad, bw, bh, bd;

        b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = im->img;
        b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.subresourceRange.baseMipLevel = l - 1;
        b.subresourceRange.levelCount = 1;
        b.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(x->cb, &dep);
        xvk_level_dims(im, l - 1, &aw, &ah, &ad);
        xvk_level_dims(im, l, &bw, &bh, &bd);
        memset(&bl, 0, sizeof(bl));
        bl.srcSubresource.aspectMask = bl.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bl.srcSubresource.mipLevel = l - 1;
        bl.dstSubresource.mipLevel = l;
        bl.srcSubresource.layerCount = bl.dstSubresource.layerCount = nla;
        bl.srcOffsets[1].x = (int32_t)aw; bl.srcOffsets[1].y = (int32_t)ah; bl.srcOffsets[1].z = (int32_t)ad;
        bl.dstOffsets[1].x = (int32_t)bw; bl.dstOffsets[1].y = (int32_t)bh; bl.dstOffsets[1].z = (int32_t)bd;
        vkCmdBlitImage(x->cb, im->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, filt);
    }
    {
        VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
        VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

        b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = im->img;
        b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.subresourceRange.baseMipLevel = 0;
        b.subresourceRange.levelCount = im->levels - 1;
        b.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(x->cb, &dep);
    }
    xvk_flush(x);
    im->host_written = true;
    im->gpu_dirty = true;
    im->stale = false;
    return true;
}

/* synchronize(resource/texture): make the GPU's copy of a managed texture visible to the guest CPU by writing the
 * host image back into the texture's guest pages (level/slice == UINT32_MAX: everything). */
static bool xvk_writeback_texture(GBPvgState *s, uint32_t task, XvkImage *im, uint32_t level, uint32_t slice)
{
    struct gbpvg_xvk *x = s->xvk;
    uint32_t l, la, nla, l0 = 0, l1, la0 = 0;
    bool ok = true;

    if (!im || im->by_surface || im->samples > 1 || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !im->bpp || !im->gva ||
        !im->nlv || !im->host_written) {
        return false;
    }
    l1 = (im->dim == 0 || im->dim == 3) ? (im->nlv < im->levels ? im->nlv : im->levels) : 1;
    nla = im->dim != 2 && im->layers > 1 ? im->layers : 1;
    if (level != UINT32_MAX && level < l1) {
        l0 = level;
        l1 = level + 1;
    }
    if (slice != UINT32_MAX && slice < nla) {
        la0 = slice;
        nla = slice + 1;
    }
    for (la = la0; la < nla && ok; la++) {
        for (l = l0; l < l1 && ok; l++) {
            uint32_t lw = im->dim == 1 ? im->w : im->lv[l].w, lh = im->dim == 1 ? 1 : im->lv[l].h;
            uint32_t ld = im->dim == 2 ? im->depth : 1, z, y;
            uint64_t rowbytes = (uint64_t)lw * im->bpp, total = rowbytes * lh * ld;
            uint64_t plane_pitch = im->lv[l].stride * (uint64_t)im->lv[l].h;
            VkBufferImageCopy bic;
            const uint8_t *px;

            if (!xvk_ensure_readback(x, total)) {
                return false;
            }
            xvk_cmd_begin(x);
            xvk_barrier(x, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            memset(&bic, 0, sizeof(bic));
            bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            bic.imageSubresource.mipLevel = l;
            bic.imageSubresource.baseArrayLayer = la;
            bic.imageSubresource.layerCount = 1;
            bic.imageExtent.width = lw;
            bic.imageExtent.height = lh;
            bic.imageExtent.depth = ld;
            vkCmdCopyImageToBuffer(x->cb, im->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, x->rb, 1, &bic);
            xvk_flush(x);
            if (x->rb_cached) {
                VkMappedMemoryRange mr = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };

                mr.memory = x->rb_mem;
                mr.size = VK_WHOLE_SIZE;
                vkInvalidateMappedMemoryRanges(x->dev, 1, &mr);
            }
            px = x->rb_map;
            for (z = 0; z < ld && ok; z++) {
                for (y = 0; y < lh; y++) {
                    struct gbpvg_io_fail fl = { 0, 0, 0 };
                    uint64_t da = im->gva + la * im->slice_stride + im->lv[l].off + z * plane_pitch + (uint64_t)y * im->lv[l].stride;

                    if (!gbpvg_exec_task_io(&s->decode, task, da, (void *)(px + ((uint64_t)z * lh + y) * rowbytes), rowbytes, true, &fl)) {
                        ok = false;
                        break;
                    }
                }
            }
        }
    }
    return ok;
}

static void gbpvg_xvk_blit(void *ctx, uint32_t task, uint32_t op, const uint8_t *rec, uint32_t rlen)
{
    GBPvgState *s = ctx;
    struct gbpvg_xvk *x = s->xvk;
    static uint64_t nblit, nskip;

    if (!x || !x->ok) {
        return;
    }
    xvk_writeback_dirty_bufs(s);          /* blits read and write buffers through guest memory */
    if (op == 0x12c && rlen >= 96) {
        uint32_t src = xvk_u32(rec + 8), dst = xvk_u32(rec + 12);
        uint64_t src_off = xvk_u64(rec + 16), bpr = xvk_u64(rec + 24), bpi = xvk_u64(rec + 32);
        uint64_t w = xvk_u64(rec + 40), h = xvk_u64(rec + 48), dd = xvk_u64(rec + 56);
        uint64_t ox = xvk_u64(rec + 64), oy = xvk_u64(rec + 72), oz = xvk_u64(rec + 80);
        uint32_t level = xvk_u16(rec + 90);
        uint8_t d[1024];
        struct gbpvg_decode_object_entry e;
        struct gbpvg_res_texture t;
        XvkBuf *sb = xvk_get_buffer(s, task, src);
        uint32_t dl = gbpvg_exec_fetch_desc(&s->decode, task, dst, d, sizeof(d), &e);
        uint64_t y, z, row_bytes, base;
        uint8_t *row;
        uint32_t i;

        if (!sb || !dl || (e.object_type != GBPVG_OBJ_TEXTURE && e.object_type != GBPVG_OBJ_TEXTURE_GENMIPS) ||
            !gbpvg_res_decode_texture(d, dl, &t) || level >= t.levels || !t.bytes_per_element ||
            w == 0 || h == 0 || w > 16384 || h > 16384 || dd > 2048) {
            uint8_t sd[64];
            struct gbpvg_decode_object_entry se;
            uint32_t sl = sb ? 0 : gbpvg_exec_fetch_desc(&s->decode, task, src, sd, sizeof(sd), &se);

            struct gbpvg_res_buffer srb;
            bool sdec = sl && se.object_type == GBPVG_OBJ_BUFFER && gbpvg_res_decode_buffer(sd, sl, &srb);

            nskip++;
            gbpvg_logf(GBC_VK, GBL_WARN, "blit 0x12c skipped: src=%u dst=%u buf=%d desc_len=%u type=%u level=%u src_desc_len=%u src_type=%u src_size=%"PRIu64" w=%"PRIu64" h=%"PRIu64,
                       src, dst, sb != NULL, dl, dl ? e.object_type : 0, level, sl, sl ? se.object_type : 0, sdec ? (uint64_t)srb.size : 0, w, h);
            return;
        }
        if (!dd) {
            dd = 1;
        }
        row_bytes = w * t.bytes_per_element;
        {
            uint64_t stot = 0, k2, slice = xvk_u16(rec + 88);

            for (k2 = 0; k2 < t.levels && k2 < GBPVG_RES_MAX_MIPS; k2++) {
                stot += t.level[k2].size;
            }
            base = t.gva + (stot ? slice * (t.alloc_size >= 2 * stot && !(t.alloc_size % stot) ? stot : 0) : 0) +
                   t.level[level].offset + oy * t.level[level].row_stride + ox * t.bytes_per_element;
        }
        if (!bpr) {
            bpr = row_bytes;
        }
        row = g_malloc(row_bytes);
        for (z = 0; z < dd; z++) {
            for (y = 0; y < h; y++) {
                uint64_t sa = sb->gva + src_off + z * bpi + y * bpr;
                uint64_t da = base + (oz + z) * (t.level[level].size && t.level[level].h ? t.level[level].size / (t.level[level].d ? t.level[level].d : 1) : 0) +
                              y * t.level[level].row_stride;

                struct gbpvg_io_fail fl = { 0, 0, 0 };
                bool rd = gbpvg_exec_task_io(&s->decode, sb->task, sa, row, row_bytes, false, &fl);

                if (!rd || !gbpvg_exec_task_io(&s->decode, task, da, row, row_bytes, true, &fl)) {
                    nskip++;
                    gbpvg_exec_report_io_fail(&s->decode, ++x->io_fail_seq, rd ? task : sb->task,
                                              rd ? "blit 0x12c dst" : "blit 0x12c src", rd, rd ? da : sa,
                                              row_bytes, &fl);
                    g_free(row);
                    return;
                }
            }
        }
        g_free(row);
        for (i = 0; i < XVK_MAX_IMAGES; i++) {
            if (x->img[i].used && !x->img[i].by_surface && x->img[i].task == task && x->img[i].ref == dst) {
                x->img[i].stale = true;
                x->img[i].host_written = false;
            }
        }
        if (nblit++ < 6) {
            gbpvg_logf(GBC_VK, GBL_INFO, "blit buffer->texture src=%u(+%"PRIu64") dst=%u level=%u %"PRIu64"x%"PRIu64"x%"PRIu64
                       " bpe=%u bytes_per_row=%"PRIu64" slice=%u alloc=%"PRIu64" lvl0 size=%"PRIu64" off=%"PRIu64" stride=%"PRIu64" lvl0 %ux%ux%u levels=%u", src, src_off, dst, level, w, h, dd, t.bytes_per_element, bpr, xvk_u16(rec + 88), t.alloc_size, t.level[0].size, t.level[0].offset, t.level[0].row_stride, t.level[0].w, t.level[0].h, t.level[0].d, t.levels);
        }
    } else if (op == 0x12e && rlen >= 96) {
        if (!xvk_blit_tex_to_buf(s, task, rec)) {
            nskip++;
        } else if (nblit++ < 12) {
            gbpvg_logf(GBC_VK, GBL_INFO, "blit texture->buffer src=%u dst=%u %"PRIu64"x%"PRIu64" level=%u slice=%u",
                       xvk_u32(rec + 8), xvk_u32(rec + 12), xvk_u64(rec + 40), xvk_u64(rec + 48), xvk_u16(rec + 90), xvk_u16(rec + 88));
        }
    } else if (op == 0x12d && rlen >= 40) {
        /* buffer -> buffer (guest memory copy: buffer contents live in guest pages) */
        uint32_t src = xvk_u32(rec + 8), dst = xvk_u32(rec + 12);
        uint64_t so = xvk_u64(rec + 16), dofs = xvk_u64(rec + 24), n = xvk_u64(rec + 32);
        XvkBuf *sb = xvk_get_buffer(s, task, src), *db = xvk_get_buffer(s, task, dst);
        uint8_t *tmp;
        struct gbpvg_io_fail fl = { 0, 0, 0 };

        if (!sb || !db || !n || n > (64u << 20)) {
            nskip++;
            return;
        }
        tmp = g_malloc(n);
        if (!gbpvg_exec_task_io(&s->decode, sb->task, sb->gva + so, tmp, n, false, &fl)) {
            gbpvg_exec_report_io_fail(&s->decode, ++x->io_fail_seq, sb->task, "blit 0x12d src", false, sb->gva + so, n, &fl);
        } else if (!gbpvg_exec_task_io(&s->decode, db->task, db->gva + dofs, tmp, n, true, &fl)) {
            gbpvg_exec_report_io_fail(&s->decode, ++x->io_fail_seq, db->task, "blit 0x12d dst", true, db->gva + dofs, n, &fl);
        } else {
            db->stale = true;
        }
        g_free(tmp);
    } else if (op == 0x132 && rlen >= 29) {
        /* fillBuffer: u32 ref, u64 offset, u64 length, u8 value */
        uint32_t ref = xvk_u32(rec + 8);
        uint64_t off = xvk_u64(rec + 12), n = xvk_u64(rec + 20);
        XvkBuf *b = xvk_get_buffer(s, task, ref);
        uint8_t *tmp;
        struct gbpvg_io_fail fl = { 0, 0, 0 };

        if (!b || !n || n > (64u << 20)) {
            nskip++;
            return;
        }
        tmp = g_malloc(n);
        memset(tmp, rec[28], n);
        if (!gbpvg_exec_task_io(&s->decode, b->task, b->gva + off, tmp, n, true, &fl)) {
            gbpvg_exec_report_io_fail(&s->decode, ++x->io_fail_seq, b->task, "blit 0x132 fill", true, b->gva + off, n, &fl);
        } else {
            b->stale = true;
        }
        g_free(tmp);
    } else if ((op == 0x12f || op == 0x130) && rlen >= 96) {
        if (!xvk_blit_copy_tex(s, task, xvk_u32(rec + 8), xvk_u32(rec + 12), xvk_u64(rec + 16), xvk_u64(rec + 24),
                               xvk_u64(rec + 32), xvk_u64(rec + 40), xvk_u64(rec + 48), xvk_u64(rec + 56), xvk_u64(rec + 64),
                               xvk_u64(rec + 72), xvk_u64(rec + 80), xvk_u16(rec + 88), xvk_u16(rec + 90), xvk_u16(rec + 92),
                               xvk_u16(rec + 94), 1, 1, false)) {
            nskip++;
        }
    } else if (op == 0x13e && rlen >= 28) {
        if (!xvk_blit_copy_tex(s, task, xvk_u32(rec + 8), xvk_u32(rec + 12), 0, 0, 0, 0, 0, 0, 0, 0, 0, xvk_u16(rec + 16),
                               xvk_u16(rec + 18), xvk_u16(rec + 20), xvk_u16(rec + 22), xvk_u16(rec + 24), xvk_u16(rec + 26), true)) {
            nskip++;
        }
    } else if (op == 0x133 && rlen >= 12) {
        if (!xvk_blit_generate_mips(s, task, xvk_u32(rec + 8))) {
            nskip++;
        }
    } else if ((op == 0x13a || op == 0x13b) && rlen >= 12) {
        /* synchronizeResource / synchronizeTexture: the guest CPU is about to read what the GPU wrote */
        uint32_t ref = xvk_u32(rec + 8);
        XvkImage *si = NULL;
        uint32_t i;

        for (i = 0; i < XVK_MAX_IMAGES; i++) {
            if (x->img[i].used && !x->img[i].by_surface && x->img[i].task == task && x->img[i].ref == ref) {
                si = &x->img[i];
                break;
            }
        }
        {
            static unsigned nsync;
            bool wb = si && xvk_writeback_texture(s, task, si, op == 0x13b && rlen >= 16 ? xvk_u16(rec + 14) : UINT32_MAX,
                                                  op == 0x13b && rlen >= 16 ? xvk_u16(rec + 12) : UINT32_MAX);

            if (nsync++ < 8) {
                gbpvg_logf(GBC_VK, GBL_INFO, "synchronize op=0x%x ref=%u: %s (host_written=%d gva=0x%"PRIx64" nlv=%u)", op, ref,
                           !si ? "no host image" : wb ? "written back" : "write-back failed", si ? si->host_written : -1,
                           si ? si->gva : 0, si ? si->nlv : 0);
            }
        }
    } else if (op == 0x13f && rlen >= 28) {
        /* fillBuffer:range:pattern4: */
        uint32_t ref = xvk_u32(rec + 8), pat = xvk_u32(rec + 24);
        uint64_t off = xvk_u64(rec + 12), n = xvk_u64(rec + 20), k;
        XvkBuf *b = xvk_get_buffer(s, task, ref);
        uint32_t *tmp;
        struct gbpvg_io_fail fl = { 0, 0, 0 };

        if (!b || !n || n > (64u << 20) || (n & 3u)) {
            nskip++;
            return;
        }
        tmp = g_malloc(n);
        for (k = 0; k < n / 4; k++) {
            tmp[k] = pat;
        }
        if (gbpvg_exec_task_io(&s->decode, b->task, b->gva + off, tmp, n, true, &fl)) {
            b->stale = true;
        }
        g_free(tmp);
    } else if (op != 0x134 && op != 0x135 && op != 0x136 && op != 0x137 && op != 0x142 && op != 0x143 && op != 0x13c && op != 0x13d && nskip++ < 20) {
        gbpvg_logf(GBC_VK, GBL_WARN, "blit op 0x%x not implemented (len %u)", op, rlen);
    }
}

/* ---- compute segment ---------------------------------------------------------------------------
 * A compute segment is a sequence of binds followed by dispatches. Execution is synchronous: each dispatch is
 * submitted and waited for, then every bound buffer is written back to guest memory (the guest reads results
 * through its own mapping once the command buffer completes). */

/* Bit k set: the compute stage's sampler slot k holds a pixel-coordinate (unnormalized) sampler. */
static uint32_t xvk_compute_sampler_mask(GBPvgState *s, uint32_t task)
{
    struct gbpvg_xvk *x = s->xvk;
    uint32_t k, m = 0;

    for (k = 0; k < 16; k++) {
        if (x->cs.smp[k] && xvk_sampler_is_pixel(s, task, x->cs.smp[k])) {
            m |= 1u << k;
        }
    }
    return m;
}

/* Bit k (shifted to 16..31): the compute stage's texture slot k holds a BGRA8 image that is written through an RGBA8 storage view. */
static uint32_t xvk_compute_bgra_mask(GBPvgState *s, uint32_t task)
{
    struct gbpvg_xvk *x = s->xvk;
    uint32_t k, i, m = 0;

    for (k = 0; k < 16; k++) {
        uint32_t ref = x->cs.tex[k];

        if (!ref) {
            continue;
        }
        for (i = 0; i < XVK_MAX_IMAGES; i++) {
            if (x->img[i].used && !x->img[i].by_surface && x->img[i].task == task && x->img[i].ref == ref &&
                x->img[i].storage_bgra) {
                m |= 1u << (16 + k);
                break;
            }
        }
    }
    return m;
}

static XvkPipe *xvk_get_compute_pipeline(GBPvgState *s, uint32_t task, uint32_t pref, const uint32_t *lsize_in,
                                         int wait_ms, uint32_t *nominal_out)
{
    uint32_t smask = xvk_compute_sampler_mask(s, task) | xvk_compute_bgra_mask(s, task);
    uint32_t lsize[3] = { 0, 0, 0 };
    struct gbpvg_xvk *x = s->xvk;
    uint8_t d[4096];
    struct gbpvg_decode_object_entry e;
    uint32_t dl, kfn = 0, i, nlb = 0;
    uint64_t sig;
    XvkPipe *slot = NULL;
    XvkShader *ks;
    VkDescriptorSetLayoutBinding lb[2 * XSH_MAX_BINDINGS];
    VkDescriptorSetLayoutCreateInfo dslci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };

    dl = gbpvg_exec_fetch_desc(&s->decode, task, pref, d, sizeof(d), &e);
    if (!dl || e.object_type != GBPVG_OBJ_SERIALIZER || !gbpvg_res_decode_compute_pipeline(d, dl, &kfn)) {
        return NULL;
    }
    sig = (xsh_fnv(d, dl) ^ 0xc0dec0de5eedull) * 1099511628211ull ^ smask;      /* sampler + BGRA-storage variants */
    if (lsize_in) {
        sig = sig * 1099511628211ull ^ lsize_in[0] ^ ((uint64_t)lsize_in[1] << 16) ^ ((uint64_t)lsize_in[2] << 32);
    }
    if (nominal_out) {
        nominal_out[0] = nominal_out[1] = nominal_out[2] = 0;
    }
    for (i = 0; i < XVK_MAX_PIPES; i++) {
        if (x->pipes[i].used && x->pipes[i].task == task && x->pipes[i].ref == pref && x->pipes[i].sig == sig) {
            XvkShader *cur = x->pipes[i].failed ? NULL : xsh_request(s, task, kfn);

            if (cur && x->pipes[i].vs && x->pipes[i].vs->key != cur->key) {
                /* the guest recycled this pipeline ref for another function: the cached pipeline is stale */
                xvk_destroy_pipe(x, &x->pipes[i]);
                x->pipe_retired++;
                continue;
            }
            x->pipes[i].last_epoch = x->epoch;
            if (nominal_out && !x->pipes[i].failed) {
                memcpy(nominal_out, x->pipes[i].nominal, sizeof(x->pipes[i].nominal));
            }
            return x->pipes[i].failed ? NULL : &x->pipes[i];
        }
    }
    for (i = 0; !slot && i < XVK_MAX_PIPES; i++) {
        if (!x->pipes[i].used) {
            slot = &x->pipes[i];
        }
    }
    if (!slot) {
        uint32_t best = XVK_MAX_PIPES;
        uint64_t be = UINT64_MAX;

        for (i = 0; i < XVK_MAX_PIPES; i++) {
            if (x->pipes[i].last_epoch < be) {
                be = x->pipes[i].last_epoch;
                best = i;
            }
        }
        if (best == XVK_MAX_PIPES) {
            return NULL;
        }
        xvk_destroy_pipe(x, &x->pipes[best]);
        slot = &x->pipes[best];
        x->pipe_evictions++;
    }
    ks = xsh_request(s, task, kfn);
    if (!ks) {
        return NULL;
    }
    if (!xsh_ready(ks, wait_ms)) {
        if (ks->state == XSH_FAILED) {
            goto fail_mark;
        }
        return NULL;
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = true;
    slot->last_epoch = x->epoch;
    slot->task = task;
    slot->ref = pref;
    slot->sig = sig;
    slot->vs = ks;
    slot->nominal[0] = ks->lsize[0] ? ks->lsize[0] : 64;
    slot->nominal[1] = ks->lsize[1] ? ks->lsize[1] : 1;
    slot->nominal[2] = ks->lsize[2] ? ks->lsize[2] : 1;
    if (nominal_out) {
        nominal_out[0] = ks->lsize[0] ? ks->lsize[0] : 64;
        nominal_out[1] = ks->lsize[1] ? ks->lsize[1] : 1;
        nominal_out[2] = ks->lsize[2] ? ks->lsize[2] : 1;
    }
    lsize[0] = lsize_in && lsize_in[0] ? lsize_in[0] : (ks->lsize[0] ? ks->lsize[0] : 64);
    lsize[1] = lsize_in && lsize_in[1] ? lsize_in[1] : (ks->lsize[1] ? ks->lsize[1] : 1);
    lsize[2] = lsize_in && lsize_in[2] ? lsize_in[2] : (ks->lsize[2] ? ks->lsize[2] : 1);
    if (!ks->is_compute) {
        gbpvg_logf(GBC_VK, GBL_WARN, "compute pipeline task=%u ref=%u: kernel fn %u translated as a non-compute stage", task, pref, kfn);
        goto fail;
    }
    if (!xvk_build_bindings(x, slot, ks, 0, VK_SHADER_STAGE_COMPUTE_BIT, lb, &nlb, task, pref)) {
        goto fail;
    }
    slot->use_sets = nlb > x->max_push;
    dslci.flags = slot->use_sets ? 0 : VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    dslci.bindingCount = nlb;
    dslci.pBindings = lb;
    if (vkCreateDescriptorSetLayout(x->dev, &dslci, NULL, &slot->dsl) != VK_SUCCESS) {
        slot->dsl = VK_NULL_HANDLE;
        goto fail;
    }
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &slot->dsl;
    {
        VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 48 };   /* KERNEL_DISPATCH_PUSH_CONSTANT_SIZE */

        plci.pushConstantRangeCount = 1;
        plci.pPushConstantRanges = &pcr;
        if (vkCreatePipelineLayout(x->dev, &plci, NULL, &slot->layout) != VK_SUCCESS) {
            slot->layout = VK_NULL_HANDLE;
            goto fail;
        }
    }
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = xvk_shader_module(x, ks, false, smask);
    ci.stage.pName = "main";
    ci.layout = slot->layout;
    {
        static VkSpecializationMapEntry sme[3] = { { 0, 0, 4 }, { 1, 4, 4 }, { 2, 8, 4 } };   /* KERNEL_LOCAL_SIZE_SPEC_IDS */
        VkSpecializationInfo spi = { 3, sme, sizeof(lsize), lsize };

        ci.stage.pSpecializationInfo = &spi;
        if (!ci.stage.module) {
            goto fail;
        }
        xvk_pcache_init(x);
        if (vkCreateComputePipelines(x->dev, x->pcache, 1, &ci, NULL, &slot->pipe) != VK_SUCCESS) {
            slot->pipe = VK_NULL_HANDLE;
            gbpvg_logf(GBC_VK, GBL_WARN, "vkCreateComputePipelines failed for task=%u ref=%u", task, pref);
            goto fail;
        }
    }
    x->pipes_created++;
    gbpvg_logf(GBC_VK, GBL_INFO, "compute pipeline task=%u ref=%u kernel=%u local_size=%s bindings=%u", task, pref, kfn,
               ks->lsize_json[0] ? ks->lsize_json : "?", slot->nb);
    return slot;
fail:
    if (slot->pipe) vkDestroyPipeline(x->dev, slot->pipe, NULL);
    if (slot->layout) vkDestroyPipelineLayout(x->dev, slot->layout, NULL);
    if (slot->dsl) vkDestroyDescriptorSetLayout(x->dev, slot->dsl, NULL);
    slot->pipe = VK_NULL_HANDLE;
    slot->layout = VK_NULL_HANDLE;
    slot->dsl = VK_NULL_HANDLE;
fail_mark:
    slot->used = true;
    slot->failed = true;
    slot->task = task;
    slot->ref = pref;
    slot->sig = sig;
    x->pipes_failed++;
    return NULL;
}

/* Write every guest page whose content differs from the host mirror back to guest memory. */
static void xvk_buf_writeback(GBPvgState *s, XvkBuf *b)
{
    struct gbpvg_io_fail fl = { 0, 0, 0 };

    if (!gbpvg_exec_task_io(&s->decode, b->task, b->gva, b->map, b->size, true, &fl)) {
        gbpvg_exec_report_io_fail(&s->decode, ++s->xvk->io_fail_seq, b->task, "compute write-back", true, b->gva, b->size, &fl);
    }
}

/* Copy back every buffer the GPU wrote and the guest has not seen yet. */
static void xvk_writeback_dirty_bufs(GBPvgState *s)
{
    struct gbpvg_xvk *x = s->xvk;
    uint32_t i;
    bool any = false;

    for (i = 0; i < XVK_MAX_BUFS; i++) {
        any |= x->bufs[i].used && x->bufs[i].gpu_dirty;
    }
    if (any) {
        xvk_flush(x);                      /* the kernels that write them must have finished */
    }

    for (i = 0; i < XVK_MAX_BUFS; i++) {
        XvkBuf *b = &x->bufs[i];

        if (b->used && b->gpu_dirty) {
            xvk_buf_writeback(s, b);
            b->gpu_dirty = false;
            x->buf_writebacks++;
        }
    }
}

static void xvk_do_dispatch(GBPvgState *s, uint32_t task, uint32_t op, const uint8_t *rec, uint32_t rlen)
{
    struct gbpvg_xvk *x = s->xvk;
    uint64_t g[3], t[3], tpg[3];
    uint32_t nominal[3];
    XvkPipe *p;
    VkWriteDescriptorSet wr[2 * XSH_MAX_BINDINGS];
    VkDescriptorBufferInfo bi[2 * XSH_MAX_BINDINGS];
    VkDescriptorImageInfo ii[2 * XSH_MAX_BINDINGS];
    VkBufferView bvs[2 * XSH_MAX_BINDINGS];
    XvkBuf *bound[2 * XSH_MAX_BINDINGS];
    uint32_t i, nbound = 0, j;
    VkMemoryBarrier2 mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
    VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    if (rlen < 56) {
        return;
    }
    for (i = 0; i < 3; i++) {
        g[i] = xvk_u64(rec + 8 + 8 * i);
        t[i] = xvk_u64(rec + 32 + 8 * i);
        if (!t[i]) t[i] = 1;
    }
    x->epoch++;                                   /* eviction candidates are judged against this dispatch */
    p = xvk_get_compute_pipeline(s, task, x->cs.pipe_ref, NULL, xvk_shader_wait_ms(), nominal);
    if (!p) {
        x->dispatches_skipped++;
        gbpvg_logf(GBC_VK, GBL_WARN, "compute dispatch dropped: pipeline task=%u ref=%u unavailable", task, x->cs.pipe_ref);
        return;
    }
    /* metal2vulkan's kernel_dispatch contract (ThreadsDynamic): the grid is expressed in threads and decomposed
     * into at most 8 rectangular regions, each with its own local size (specialisation constants 0..2) and a
     * 48-byte push-constant block {threads per grid, thread base, threadgroup base, threadgroups per grid}. */
    for (i = 0; i < 3; i++) {
        tpg[i] = op == 0xca ? g[i] : g[i] * t[i];
        if (!tpg[i] || tpg[i] > 0xffffffffull) {
            x->dispatches_skipped++;
            return;
        }
    }
    memset(wr, 0, sizeof(wr));
    for (i = 0; i < p->nb; i++) {
        const XvkPipeBind *b = &p->b[i];
        VkWriteDescriptorSet *wd = &wr[i];

        wd->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wd->dstBinding = b->binding;
        wd->descriptorCount = 1;
        switch (b->kind) {
        case XB_BUFFER: {
            uint32_t ix = b->metal_index & 31;
            XvkBuf *buf = ix < 31 && x->cs.buf[ix].ref ? xvk_get_buffer(s, task, x->cs.buf[ix].ref) : NULL;
            uint64_t off = ix < 31 ? x->cs.buf[ix].off : 0;

            wd->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            wd->pBufferInfo = &bi[i];
            if (buf && off < buf->size) {
                if (buf->prep_epoch != x->epoch) {
                    buf->prep_epoch = x->epoch;
                    xvk_buf_sync(s, buf);
                }
                bi[i].buffer = buf->buf;
                bi[i].offset = off;
                bi[i].range = VK_WHOLE_SIZE;
                if (b->bwrite) {
                    buf->gpu_dirty = true;
                }
                for (j = 0; j < nbound && bound[j] != buf; j++) {
                }
                if (j == nbound) {
                    bound[nbound++] = buf;
                }
            } else {
                bi[i].buffer = x->dummy_buf.buf;
                bi[i].offset = 0;
                bi[i].range = VK_WHOLE_SIZE;
                x->res_unresolved++;
            }
            break;
        }
        case XB_TEXTURE:
        case XB_NULL_TEXTURE: {
            uint32_t ref = b->kind == XB_TEXTURE ? x->cs.tex[b->metal_index & 127] : 0;
            XvkImage *im;
            VkImageView v = VK_NULL_HANDLE;

            if (b->kind == XB_TEXTURE && b->dim == 4) {
                XvkBuf *tb = NULL;

                wd->descriptorType = b->storage ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
                bvs[i] = ref ? xvk_texel_view(s, task, ref, b->storage, &tb) : VK_NULL_HANDLE;
                if (!bvs[i]) {
                    x->dispatches_skipped++;
                    gbpvg_logf(GBC_VK, GBL_WARN, "compute: texel buffer ref=%u unusable", ref);
                    return;
                }
                if (tb && b->storage) {
                    tb->gpu_dirty = true;
                    for (j = 0; j < nbound && bound[j] != tb; j++) {
                    }
                    if (j == nbound) {
                        bound[nbound++] = tb;
                    }
                }
                wd->pTexelBufferView = &bvs[i];
                break;
            }
            im = ref ? xvk_get_image(s, task, ref, b->dim) : NULL;

            if (im) {
                im->prep_epoch = x->epoch;           /* in use by this dispatch: never evict it for a later binding */
            }
            if (b->storage) {
                /* writable texture: STORAGE_IMAGE descriptor, image kept in GENERAL */
                wd->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                wd->pImageInfo = &ii[i];
                ii[i].sampler = VK_NULL_HANDLE;
                if (im && im->storage_ok && im->samples <= 1) {
                    if (im->stale && !im->host_written) {
                        xvk_upload_any(s, im, task);
                    }
                    xvk_cmd_begin(x);
                    xvk_barrier(x, im, VK_IMAGE_LAYOUT_GENERAL);
                    im->host_written = true;
                    im->gpu_dirty = true;
                    ii[i].imageView = xvk_binding_view(s, task, ref, im, b->arrayed, true, 0xff);
                    ii[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                } else {
                    gbpvg_logf(GBC_VK, GBL_WARN, "compute: writable texture ref=%u unusable (image %d storage %d)", ref,
                               im != NULL, im ? im->storage_ok : 0);
                    x->dispatches_skipped++;
                    return;
                }
                break;
            }
            wd->descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            wd->pImageInfo = &ii[i];
            ii[i].sampler = VK_NULL_HANDLE;
            if (im && im->samples <= 1) {
                if (im->stale && !im->host_written) {
                    xvk_upload_any(s, im, task);
                }
                xvk_cmd_begin(x);
                xvk_barrier(x, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                v = xvk_binding_view(s, task, ref, im, b->arrayed, false, b->comp);
            }
            ii[i].imageView = v ? v : xvk_dummy_view(x, b->comp);
            ii[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            if (getenv("GBPVG_GC_TRACE")) {
                fprintf(stderr, "GCTRACE dispatch binding %u uses view %p (image %p gen %"PRIu64" layout %d)\n", b->binding,
                        (void *)ii[i].imageView, (void *)im, im ? im->gen : 0, im ? (int)im->layout : -1);
            }
            break;
        }
        default: {
            uint32_t ref = x->cs.smp[b->metal_index & 15];
            VkSampler sm = (b->kind == XB_SAMPLER && ref) ? xvk_get_sampler(s, task, ref) : VK_NULL_HANDLE;

            wd->descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            wd->pImageInfo = &ii[i];
            ii[i].sampler = (b->kind == XB_STATIC_SAMPLER && b->static_smp) ? b->static_smp : (sm ? sm : x->dummy_smp);
            break;
        }
        }
    }
    xvk_cmd_begin(x);
    {
        uint32_t tg[3], mask, nregions = 0;

        for (i = 0; i < 3; i++) {
            tg[i] = (uint32_t)((tpg[i] + nominal[i] - 1) / nominal[i]);
        }
        for (mask = 0; mask < 8; mask++) {
            uint32_t ls[3], gc[3], tb[3], gb[3], pc[12];
            bool nonempty = true;
            XvkPipe *pr;

            for (i = 0; i < 3; i++) {
                uint32_t full = (uint32_t)(tpg[i] / nominal[i]), tail = (uint32_t)(tpg[i] % nominal[i]);

                ls[i] = nominal[i];
                gc[i] = tb[i] = gb[i] = 0;
                if (!(mask & (1u << i))) {
                    gc[i] = full;
                } else if (!tail) {
                    nonempty = false;
                } else {
                    ls[i] = tail;
                    gc[i] = 1;
                    tb[i] = full * nominal[i];
                    gb[i] = full;
                }
                nonempty = nonempty && gc[i] != 0;
            }
            if (!nonempty) {
                continue;
            }
            pr = xvk_get_compute_pipeline(s, task, x->cs.pipe_ref, ls, xvk_shader_wait_ms(), NULL);
            if (!pr) {
                x->dispatches_skipped++;
                continue;
            }
            for (i = 0; i < 3; i++) {
                pc[i] = (uint32_t)tpg[i];
                pc[3 + i] = tb[i];
                pc[6 + i] = gb[i];
                pc[9 + i] = tg[i];
            }
            if (pr->nb != p->nb) {
                gbpvg_logf(GBC_VK, GBL_ERROR, "compute region pipeline has %u bindings, nominal has %u (task=%u ref=%u ls=%u,%u,%u shader %016"PRIx64" vs %016"PRIx64")",
                           pr->nb, p->nb, task, x->cs.pipe_ref, ls[0], ls[1], ls[2], pr->vs ? pr->vs->key : 0, p->vs ? p->vs->key : 0);
                x->dispatches_skipped++;
                continue;
            }
            vkCmdBindPipeline(x->cb, VK_PIPELINE_BIND_POINT_COMPUTE, pr->pipe);
            if (pr->nb) {
                xvk_bind_descriptors(x, pr, VK_PIPELINE_BIND_POINT_COMPUTE, wr);
            }
            vkCmdPushConstants(x->cb, pr->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
            vkCmdDispatch(x->cb, gc[0], gc[1], gc[2]);
            nregions++;
        }
        x->dispatch_regions += nregions;
    }
    mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    mb.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(x->cb, &dep);
    x->dispatches++;                       /* submitted with the rest of the command buffer: see cmdbuf_done / writeback */
    (void)nbound;                          /* buffers the kernel may have written are copied back when the command buffer ends */
    if (x->dispatches <= 8) {
        gbpvg_logf(GBC_VK, GBL_INFO, "compute dispatch #%"PRIu64" op=0x%x pipe=%u grid %"PRIu64"x%"PRIu64"x%"PRIu64
                   " tg %"PRIu64"x%"PRIu64"x%"PRIu64" -> threads %"PRIu64"x%"PRIu64"x%"PRIu64" nominal %ux%ux%u buffers=%u",
                   x->dispatches, op, x->cs.pipe_ref, g[0], g[1], g[2], t[0], t[1], t[2], tpg[0], tpg[1], tpg[2],
                   nominal[0], nominal[1], nominal[2], nbound);
    }
}

static void gbpvg_xvk_compute(void *ctx, uint32_t task, uint32_t op, const uint8_t *rec, uint32_t rlen)
{
    GBPvgState *s = ctx;
    struct gbpvg_xvk *x = s->xvk;

    if (!x || !x->ok) {
        return;
    }
    if (op == 0xffffu) {
        memset(&x->cs, 0, sizeof(x->cs));
        x->epoch++;
        return;
    }
    switch (op) {
    case 0xd0:
        if (rlen >= 12) {
            x->cs.pipe_ref = xvk_u32(rec + 8);
        }
        break;
    case 0xcb:                                    /* buffers: [first][count] then {ref u32, offset u64} */
    case 0xcc:                                    /* samplers */
    case 0xce: {                                  /* textures */
        uint32_t first, count, k, stride = op == 0xcb ? 12 : 4;

        if (rlen < 16) {
            break;
        }
        first = xvk_u32(rec + 8);
        count = xvk_u32(rec + 12);
        for (k = 0; k < count && 16 + (k + 1) * stride <= rlen; k++) {
            const uint8_t *e = rec + 16 + k * stride;
            uint32_t ix = first + k;

            if (op == 0xcb && ix < 31) {
                x->cs.buf[ix].ref = xvk_u32(e);
                x->cs.buf[ix].off = xvk_u64(e + 4);
            } else if (op == 0xcc && ix < 16) {
                x->cs.smp[ix] = xvk_u32(e);
            } else if (op == 0xce && ix < 128) {
                x->cs.tex[ix] = xvk_u32(e);
            }
        }
        break;
    }
    case 0xcf:                                    /* rebind a buffer's offset: {index u32, offset u64} */
        if (rlen >= 20 && xvk_u32(rec + 8) < 31) {
            x->cs.buf[xvk_u32(rec + 8)].off = xvk_u64(rec + 12);
        }
        break;
    case 0xc8:
    case 0xca:
        xvk_do_dispatch(s, task, op, rec, rlen);
        break;
    case 0xc9:                                    /* dispatchThreadgroups(indirectBuffer:): {tpt x3 u64, offset u64, ref u32} */
    case 0xe6: {                                  /* dispatchThreads(indirectBuffer:): {offset u64, ref u32} */
        uint8_t fake[56];
        uint64_t off = op == 0xc9 ? xvk_u64(rec + 32) : xvk_u64(rec + 8);
        uint32_t bref = op == 0xc9 ? xvk_u32(rec + 40) : xvk_u32(rec + 16), k;
        XvkBuf *ib;

        if (rlen < (op == 0xc9 ? 44u : 20u) || !bref || !(ib = xvk_get_buffer(s, task, bref)) || off + 12 > ib->size) {
            x->dispatches_skipped++;
            gbpvg_logf(GBC_VK, GBL_WARN, "indirect dispatch 0x%x dropped: args buffer ref=%u off=%"PRIu64" unavailable", op, bref, off);
            break;
        }
        if (ib->prep_epoch != x->epoch) {
            ib->prep_epoch = x->epoch;
            xvk_buf_sync(s, ib);
        }
        memset(fake, 0, sizeof(fake));
        for (k = 0; k < 3; k++) {
            uint64_t gv = xvk_u32(ib->map + off + 4 * k), tv = op == 0xc9 ? xvk_u64(rec + 8 + 8 * k) : 1;

            memcpy(fake + 8 + 8 * k, &gv, 8);
            memcpy(fake + 32 + 8 * k, &tv, 8);
        }
        xvk_do_dispatch(s, task, op == 0xc9 ? 0xc8 : 0xca, fake, sizeof(fake));
        break;
    }
    case 0xd3: case 0xd6: case 0xd7: case 0xcd: case 0xd9: case 0xda: case 0xd4: case 0xd5:
        break;                                    /* threadgroup memory (shader-declared), barriers, fences: later stages */
    case 0x86: case 0x87:
        break;                                    /* useHeaps / useResources: residency hints, the host keeps every object resident */
    default: {
        static unsigned nunk;

        if (nunk++ < 16) {
            gbpvg_logf(GBC_VK, GBL_WARN, "compute op 0x%x not implemented (len %u)", op, rlen);
        }
        break;
    }
    }
}

/* IOSurface-backed images are rendered by the GPU but the guest CPU can read the same pages (screenshots, simctl, WebKit
 * snapshots). Write the host image back into the backing's guest pages (the inverse of xvk_upload_surface). */
static bool xvk_writeback_surface(GBPvgState *s, XvkImage *im)
{
    struct gbpvg_xvk *x = s->xvk;
    uint8_t d[256];
    struct gbpvg_decode_object_entry e;
    struct gbpvg_res_backing bk;
    uint32_t cand[2] = { 0, im->exec_task }, c, dl, row, found_task = 0, pl;
    uint64_t rowbytes, base, bpr;
    VkBufferImageCopy bic;
    const uint8_t *px;
    bool found = false;

    if (!im->by_surface || !im->bpp || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT || im->samples > 1 || !im->host_written) {
        return false;
    }
    for (c = 0; c < 2 && !found; c++) {
        dl = gbpvg_exec_fetch_desc(&s->decode, cand[c], im->surface_id, d, sizeof(d), &e);
        if (dl && e.object_type == GBPVG_OBJ_BACKING && gbpvg_res_decode_backing(d, dl, &bk)) {
            found = true;
            found_task = cand[c];
        }
    }
    if (!found) {
        return false;
    }
    rowbytes = (uint64_t)im->w * im->bpp;
    pl = xvk_plane_for(&bk, im->w, im->h);
    bpr = bk.plane[pl].bytes_per_row ? bk.plane[pl].bytes_per_row : rowbytes;
    base = ((uint64_t)bk.pfn << 12) + bk.plane[pl].offset;
    if (!xvk_ensure_readback(x, rowbytes * im->h)) {
        return false;
    }
    xvk_cmd_begin(x);
    xvk_barrier(x, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&bic, 0, sizeof(bic));
    bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bic.imageSubresource.layerCount = 1;
    bic.imageExtent.width = im->w;
    bic.imageExtent.height = im->h;
    bic.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(x->cb, im->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, x->rb, 1, &bic);
    xvk_flush(x);
    if (x->rb_cached) {
        VkMappedMemoryRange mr = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };

        mr.memory = x->rb_mem;
        mr.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(x->dev, 1, &mr);
    }
    px = x->rb_map;
    for (row = 0; row < im->h; row++) {
        struct gbpvg_io_fail fl = { 0, 0, 0 };

        if (!gbpvg_exec_task_io(&s->decode, found_task, base + (uint64_t)row * bpr, (void *)(px + (uint64_t)row * rowbytes),
                                rowbytes, true, &fl)) {
            return false;
        }
    }
    return true;
}

/* Write back every GPU-dirty IOSurface image whose last write-back is at least min_age_us old. Returns true if some stay dirty. */
static bool xvk_flush_surfaces(GBPvgState *s, int64_t min_age_us)
{
    struct gbpvg_xvk *x = s->xvk;
    int64_t now = g_get_monotonic_time();
    bool pending = false;
    uint32_t i;

    for (i = 0; i < XVK_MAX_IMAGES; i++) {
        XvkImage *im = &x->img[i];

        if (!im->used || !im->by_surface || !im->gpu_dirty || !im->host_written) {
            continue;
        }
        if (now - im->last_wb_us < min_age_us) {
            pending = true;
            continue;
        }
        if (xvk_writeback_surface(s, im)) {
            x->surf_writebacks++;
        }
        im->gpu_dirty = false;
        im->last_wb_us = now;
    }
    return pending;
}

static void xvk_wb_timer_cb(void *opaque)
{
    GBPvgState *s = opaque;
    struct gbpvg_xvk *x = s->xvk;

    if (x && x->ok && xvk_flush_surfaces(s, 0)) {
        timer_mod(x->wb_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 100);
    }
}

/* A command buffer finished executing: textures the guest CPU may read (shared / managed storage) get the GPU's
 * result written back into their guest pages before the completion stamp reaches the guest. */
static void gbpvg_xvk_cmdbuf_done(void *ctx, uint32_t task)
{
    GBPvgState *s = ctx;
    struct gbpvg_xvk *x = s->xvk;
    uint32_t i;

    if (!x || !x->ok) {
        return;
    }
    xvk_flush(x);                          /* compute dispatches are batched until here */
    xvk_writeback_dirty_bufs(s);
    x->cb_epoch++;
    for (i = 0; i < XVK_MAX_IMAGES; i++) {
        XvkImage *im = &x->img[i];

        if (im->used && im->gpu_dirty && !im->by_surface && im->storage != 2 && im->storage != 3 && im->task == task &&
            im->aspect == VK_IMAGE_ASPECT_COLOR_BIT && im->samples <= 1) {
            if (xvk_writeback_texture(s, task, im, UINT32_MAX, UINT32_MAX)) {
                x->cpu_writebacks++;
            }
            im->gpu_dirty = false;
        }
    }
    if (x->surf_wb) {
        /* at most one write-back per surface every 100 ms; what is left over is flushed by a timer once things go quiet */
        if (xvk_flush_surfaces(s, 100000) && x->wb_timer) {
            timer_mod(x->wb_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 120);
        }
    }
}

static const struct gbpvg_exec_ops gbpvg_xvk_exec_ops = {
    .begin_pass = gbpvg_xvk_begin_pass,
    .draw = gbpvg_xvk_draw,
    .end_pass = gbpvg_xvk_end_pass,
    .blit = gbpvg_xvk_blit,
    .compute = gbpvg_xvk_compute,
    .resource_validity = gbpvg_xvk_resource_validity,
    .resource_retire = gbpvg_xvk_resource_retire,
    .cmdbuf_done = gbpvg_xvk_cmdbuf_done,
};

/* ---- present --------------------------------------------------------------- */

static float xvk_half_to_float(uint16_t h)
{
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1f;
    uint32_t man = h & 0x3ff;
    uint32_t f;

    if (exp == 0) {
        if (man == 0) {
            f = sign;
        } else {                       /* subnormal */
            exp = 113;
            while (!(man & 0x400)) { man <<= 1; exp--; }
            man &= 0x3ff;
            f = sign | (exp << 23) | (man << 13);
        }
    } else if (exp == 31) {
        f = sign | 0x7f800000u | (man << 13);
    } else {
        f = sign | ((exp + 112) << 23) | (man << 13);
    }
    {
        float out;

        memcpy(&out, &f, 4);
        return out;
    }
}

static uint8_t xvk_to_u8(float v)
{
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    return (uint8_t)(v * 255.0f + 0.5f);
}

static bool xvk_ensure_readback(struct gbpvg_xvk *x, VkDeviceSize need)
{
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryRequirements req;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };

    if (x->rb && x->rb_size >= need) {
        return true;
    }
    if (x->rb) {
        vkUnmapMemory(x->dev, x->rb_mem);
        vkDestroyBuffer(x->dev, x->rb, NULL);
        vkFreeMemory(x->dev, x->rb_mem, NULL);
        x->rb = VK_NULL_HANDLE;
    }
    bci.size = need;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(x->dev, &bci, NULL, &x->rb) != VK_SUCCESS) {
        x->rb = VK_NULL_HANDLE;
        return false;
    }
    vkGetBufferMemoryRequirements(x->dev, x->rb, &req);
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = xvk_mem_type(x, req.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(x->dev, &mai, NULL, &x->rb_mem) != VK_SUCCESS ||
        vkBindBufferMemory(x->dev, x->rb, x->rb_mem, 0) != VK_SUCCESS ||
        vkMapMemory(x->dev, x->rb_mem, 0, VK_WHOLE_SIZE, 0, &x->rb_map) != VK_SUCCESS) {
        return false;
    }
    x->rb_size = need;
    return true;
}

/* Convert a tightly packed readback of `im` (w x h) into BGRA8 rows. */
static void xvk_convert_to_bgra(const XvkImage *im, const uint8_t *base, uint32_t w, uint32_t h,
                                uint8_t *dst, int dstride)
{
    uint32_t row, col;

    /* Fast paths: the console surface is 32-bit BGRX, so BGRA8 is a row copy and RGBA8 a byte swap. The
     * generic loop below switches per pixel and took ~420 ms per 1080p frame, which the guest waited for
     * on every present. */
    if (im->mtl_fmt == 80 || im->mtl_fmt == 81) {
        for (row = 0; row < h; row++) {
            memcpy(dst + (size_t)row * dstride, base + (size_t)row * im->w * 4, (size_t)w * 4);
        }
        return;
    }
    if (im->mtl_fmt == 70 || im->mtl_fmt == 71) {
        for (row = 0; row < h; row++) {
            const uint32_t *sp = (const uint32_t *)(base + (size_t)row * im->w * 4);
            uint32_t *dp = (uint32_t *)(dst + (size_t)row * dstride);

            for (col = 0; col < w; col++) {
                uint32_t v = sp[col];

                dp[col] = (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu);
            }
        }
        return;
    }
    for (row = 0; row < h; row++) {
        const uint8_t *src = base + (size_t)row * im->w * im->bpp;
        uint8_t *d = dst + (size_t)row * dstride;

        for (col = 0; col < w; col++) {
            uint8_t b, g, r;

            switch (im->mtl_fmt) {
            case 80: case 81:               /* BGRA8 */
                b = src[col * 4 + 0]; g = src[col * 4 + 1]; r = src[col * 4 + 2];
                break;
            case 70: case 71:               /* RGBA8 */
                r = src[col * 4 + 0]; g = src[col * 4 + 1]; b = src[col * 4 + 2];
                break;
            case 94: {                      /* BGR10A2: A2R10G10B10 pack */
                uint32_t v;

                memcpy(&v, src + col * 4, 4);
                b = (uint8_t)((v & 0x3ff) >> 2);
                g = (uint8_t)(((v >> 10) & 0x3ff) >> 2);
                r = (uint8_t)(((v >> 20) & 0x3ff) >> 2);
                break;
            }
            case 90: {                      /* RGB10A2: A2B10G10R10 pack */
                uint32_t v;

                memcpy(&v, src + col * 4, 4);
                r = (uint8_t)((v & 0x3ff) >> 2);
                g = (uint8_t)(((v >> 10) & 0x3ff) >> 2);
                b = (uint8_t)(((v >> 20) & 0x3ff) >> 2);
                break;
            }
            case 115: {                     /* RGBA16F */
                uint16_t hv[4];

                memcpy(hv, src + col * 8, 8);
                r = xvk_to_u8(xvk_half_to_float(hv[0]));
                g = xvk_to_u8(xvk_half_to_float(hv[1]));
                b = xvk_to_u8(xvk_half_to_float(hv[2]));
                break;
            }
            case 65: {                      /* RG16F: show as red/green */
                uint16_t hv[2];

                memcpy(hv, src + col * 4, 4);
                r = xvk_to_u8(xvk_half_to_float(hv[0]));
                g = xvk_to_u8(xvk_half_to_float(hv[1]));
                b = 0;
                break;
            }
            case 25: {                      /* R16F */
                uint16_t hv;

                memcpy(&hv, src + col * 2, 2);
                r = g = b = xvk_to_u8(xvk_half_to_float(hv));
                break;
            }
            case 10: case 1:                /* R8 / A8 */
                r = g = b = src[col];
                break;
            default:
                r = 255; g = 0; b = 255;    /* unsupported format: magenta */
                break;
            }
            d[col * 4 + 0] = b;
            d[col * 4 + 1] = g;
            d[col * 4 + 2] = r;
            d[col * 4 + 3] = 0xff;
        }
    }
}

/* Copy an image to the host readback buffer; returns the mapped pointer. */
static uint32_t xvk_read_layer;                    /* array layer xvk_read_image copies (the dump walks all layers of a layered target) */

static const uint8_t *xvk_read_image(struct gbpvg_xvk *x, XvkImage *im)
{
    VkBufferImageCopy bic;

    if (im->aspect != VK_IMAGE_ASPECT_COLOR_BIT || !im->bpp || im->samples > 1 ||
        !xvk_ensure_readback(x, (VkDeviceSize)im->w * im->h * im->bpp)) {
        return NULL;
    }
    xvk_cmd_begin(x);
    xvk_barrier(x, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&bic, 0, sizeof(bic));
    bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bic.imageSubresource.baseArrayLayer = xvk_read_layer < im->layers ? xvk_read_layer : 0;
    bic.imageSubresource.layerCount = 1;
    bic.imageExtent.width = im->w;
    bic.imageExtent.height = im->h;
    bic.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(x->cb, im->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, x->rb, 1, &bic);
    xvk_flush(x);
    if (x->rb_cached) {
        VkMappedMemoryRange mr = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };

        mr.memory = x->rb_mem;
        mr.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(x->dev, 1, &mr);
    }
    return x->rb_map;
}

/* Write an image to <dir>/<name>.ppm (debugging aid for GBPVG_PASS_DUMP). */
static void xvk_dump_image_layer(struct gbpvg_xvk *x, XvkImage *im, const char *dir, const char *name)
{
    const uint8_t *px = xvk_read_image(x, im);
    uint8_t *bgra, *rgb;
    char path[600];
    FILE *f;
    uint32_t i, n = im->w * im->h;

    if (!px) {
        return;
    }
    bgra = g_malloc((size_t)n * 4);
    xvk_convert_to_bgra(im, px, im->w, im->h, bgra, (int)(im->w * 4));
    rgb = g_malloc((size_t)n * 3);
    for (i = 0; i < n; i++) {
        rgb[i * 3 + 0] = bgra[i * 4 + 2];
        rgb[i * 3 + 1] = bgra[i * 4 + 1];
        rgb[i * 3 + 2] = bgra[i * 4 + 0];
    }
    snprintf(path, sizeof(path), "%s/%s.ppm", dir, name);
    f = fopen(path, "wb");
    if (f) {
        fprintf(f, "P6\n%u %u\n255\n", im->w, im->h);
        fwrite(rgb, 1, (size_t)n * 3, f);
        fclose(f);
    }
    g_free(bgra);
    g_free(rgb);
}

/* A layered target (cube, array) is dumped layer by layer: name_L0.ppm ... (at most 8 layers). */
static void xvk_dump_image(struct gbpvg_xvk *x, XvkImage *im, const char *dir, const char *name)
{
    uint32_t l, n = im->layers > 1 ? (im->layers < 8 ? im->layers : 8) : 1;
    char nm[300];

    for (l = 0; l < n; l++) {
        xvk_read_layer = l;
        snprintf(nm, sizeof(nm), n > 1 ? "%s_L%u" : "%s", name, l);
        xvk_dump_image_layer(x, im, dir, nm);
    }
    xvk_read_layer = 0;
}

#include "gb-pvg-scanout.inc.c"

/* Copy a rendered surface into the console, converting to BGRA8. */
static void gbpvg_xvk_present(void *ctx, uint32_t pipe, uint32_t surface_id)
{
    GBPvgState *s = ctx;
    struct gbpvg_xvk *x = s->xvk;
    XvkImage *im = NULL;
    DisplaySurface *surface;
    int64_t ph0, ph1, ph2;
    uint32_t i, w, h, nmatch = 0;

    (void)pipe;
    if (!gbpvg_xvk_active(s)) {
        return;
    }
    for (i = 0; i < XVK_MAX_IMAGES; i++) {
        if (x->img[i].used && x->img[i].by_surface && x->img[i].surface_id == surface_id) {
            nmatch++;
            if (!im || x->img[i].wseq > im->wseq) {     /* several (task, ref) views can alias one surface */
                im = &x->img[i];
            }
        }
    }
    if (im && x->presents < 40) {
        gbpvg_logf(GBC_VK, GBL_INFO, "present#%"PRIu64" surface=%u -> image ref=%u task=%u %ux%u host_written=%d "
                   "wseq=%"PRIu64" (latest pass wseq=%"PRIu64") candidates=%u", x->presents, surface_id, im->ref,
                   im->task, im->w, im->h, im->host_written, im->wseq, x->wseq, nmatch);
    }
    if (nmatch > 1 && x->presents < 8) {
        gbpvg_logf(GBC_VK, GBL_INFO, "present surface=%u: %u host images alias it; using ref=%u task=%u wseq=%"PRIu64,
                   surface_id, nmatch, im->ref, im->task, im->wseq);
    }
    if (!im) {
        x->present_missing++;
        if (!x->warned_missing_surface) {
            x->warned_missing_surface = true;
            qemu_log_mask(LOG_UNIMP, "gb-pvg: xvk present of surface %u: no host image yet\n",
                          surface_id);
        }
        return;
    }
    if (x->scan_want && qemu_console_has_gl(s->con) && xvk_scan_present(s, im)) {
        x->presents++;
        if (x->presents <= 3) {
            gbpvg_logf(GBC_VK, GBL_INFO, "present#%"PRIu64": zero-copy scanout %ux%u (%"PRIu64" us)", x->presents, im->w, im->h,
                       x->scan_us / x->scan_frames);
        }
        return;
    }
    surface = qemu_console_surface(s->con);
    if (!surface) {
        return;
    }
    ph0 = g_get_monotonic_time();
    if (!xvk_read_image(x, im)) {
        return;
    }
    ph1 = g_get_monotonic_time();
    if (im->w >= 64 && im->h >= 64 && im->w <= 8192 && im->h <= 8192 &&
        (im->w != (uint32_t)surface_width(surface) || im->h != (uint32_t)surface_height(surface))) {
        /* the guest switched display mode: the console follows the size of what is presented */
        DisplaySurface *ns = qemu_create_displaysurface((int)im->w, (int)im->h);

        if (ns) {
            gbpvg_logf(GBC_VK, GBL_INFO, "console resized %dx%d -> %ux%u", surface_width(surface), surface_height(surface),
                       im->w, im->h);
            dpy_gfx_replace_surface(s->con, ns);
            surface = ns;
        }
    }

    w = im->w < (uint32_t)surface_width(surface) ? im->w : (uint32_t)surface_width(surface);
    h = im->h < (uint32_t)surface_height(surface) ? im->h : (uint32_t)surface_height(surface);
    xvk_convert_to_bgra(im, x->rb_map, w, h, surface_data(surface), surface_stride(surface));
    ph2 = g_get_monotonic_time();
    if (ph2 - ph0 > 100000) {
        gbpvg_logf(GBC_VK, GBL_WARN, "slow present: readback %"PRId64" ms, convert %"PRId64" ms (fmt %u %ux%u)",
                   (ph1 - ph0) / 1000, (ph2 - ph1) / 1000, im->mtl_fmt, im->w, im->h);
    }
    x->presents++;
    {
        int64_t pu0 = g_get_monotonic_time();

        dpy_gfx_update_full(s->con);
        if (x->presents <= 3 || g_get_monotonic_time() - pu0 > 50000) {
            gbpvg_logf(GBC_VK, GBL_INFO, "present#%"PRIu64": console update %"PRId64" us (readback memory %s)",
                       x->presents, g_get_monotonic_time() - pu0, x->rb_cached ? "cached" : "coherent");
        }
    }
    if (x->dump_dir[0] && (x->presents < 120 || x->presents % 150 == 0)) {
        char nm[96];

        snprintf(nm, sizeof(nm), "present%04"PRIu64"_surface%u_wseq%"PRIu64, x->presents, surface_id, im->wseq);
        xvk_dump_image(x, im, x->dump_dir, nm);
    }
    if (x->presents == 1 || x->presents % 300 == 0) {
        qemu_log_mask(LOG_UNIMP,
                      "gb-pvg: xvk present #%"PRIu64" surface=%u %ux%u fmt=%u (passes=%"PRIu64
                      " skipped=%"PRIu64" draws=%"PRIu64" images=%"PRIu64")\n",
                      x->presents, surface_id, im->w, im->h, im->mtl_fmt, x->passes,
                      x->passes_skipped, x->draws, x->images_created);
    }
}

/* ---- init / teardown --------------------------------------------------------- */

/* GBPVG_DIRTY=selftest: proves on the real guest-RAM mapping that a write is reported, and a repeated scan is empty.
 * Uses an atomic OR of zero (a real write access that cannot change or lose data) on 3 pages at guest address 16 MiB. */
static void gbpvg_dirty_selftest(GBPvgState *s)
{
    struct gbpvg_xvk *x = s->xvk;
    uint8_t *hp = gbpvg_qemu_host_ptr(s, 16u << 20, 3u * 4096u);
    gbpvg_dirty_region r[4];
    int more = 0, n0, n1, n2;

    if (!hp || ((uintptr_t)hp & 0xfffu)) {
        gbpvg_logf(GBC_VK, GBL_WARN, "dirty selftest: no host pointer for guest RAM at 16 MiB (RAM not directly mapped?)");
        return;
    }
    if (gbpvg_dirty_watch(x->dirty, hp, 3u * 4096u) < 0) {
        gbpvg_logf(GBC_VK, GBL_WARN, "dirty selftest: watch failed (%s)", strerror(errno));
        return;
    }
    n0 = gbpvg_dirty_scan(x->dirty, hp, 3u * 4096u, r, 4, 1, &more);
    (void)__atomic_fetch_or(hp + 4096u, 0, __ATOMIC_SEQ_CST);
    n1 = gbpvg_dirty_scan(x->dirty, hp, 3u * 4096u, r, 4, 1, &more);
    gbpvg_logf(GBC_VK, (n0 == 0 && n1 == 1 && r[0].start == (uint64_t)(uintptr_t)hp + 4096u) ? GBL_INFO : GBL_WARN,
               "dirty selftest (host write on guest RAM mapping): clean=%d after-write=%d page-ok=%d -> %s", n0, n1,
               n1 == 1 && r[0].start == (uint64_t)(uintptr_t)hp + 4096u,
               (n0 == 0 && n1 == 1) ? "PASS (vCPU-originated writes still need the in-guest check)" : "FAIL");
    n2 = gbpvg_dirty_scan(x->dirty, hp, 3u * 4096u, r, 4, 1, &more);
    gbpvg_logf(GBC_VK, n2 == 0 ? GBL_INFO : GBL_WARN, "dirty selftest rescan=%d (expect 0)", n2);
}

static bool gbpvg_xvk_init(GBPvgState *s)
{
    struct gbpvg_xvk *x;
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceVulkan11Features f11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    VkPhysicalDevicePushDescriptorPropertiesKHR pdp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR };
    VkPhysicalDeviceProperties2 pp2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
    VkPhysicalDeviceShaderFloatControls2FeaturesKHR fc2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT_CONTROLS_2_FEATURES_KHR };
    VkPhysicalDeviceMaintenance5FeaturesKHR m5 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR };
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT };
    VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR vad_f = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR };
    bool eds3_on = false;
    const char *dev_exts[10] = { VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME };
    uint32_t n_ext = 1;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkPhysicalDevice devs[8];
    uint32_t n = 8, i, qn = 0;
    VkQueueFamilyProperties qfs[16];
    float prio = 1.0f;
    const char *env = getenv("GBPVG_EXEC");

    if (env && env[0] == '0') {
        return false;
    }
    x = g_new0(struct gbpvg_xvk, 1);
    s->xvk = x;
    {
        const char *dd = getenv("GBPVG_PASS_DUMP");
        const char *ds = getenv("GBPVG_PASS_DUMP_START");
        const char *dc = getenv("GBPVG_PASS_DUMP_COUNT");

        if (dd && dd[0]) {
            snprintf(x->dump_dir, sizeof(x->dump_dir), "%s", dd);
            g_mkdir_with_parents(dd, 0755);
        }
        x->dump_pipe = getenv("GBPVG_DUMP_PIPE") ? (uint32_t)strtoul(getenv("GBPVG_DUMP_PIPE"), NULL, 0) : 0;
        x->dump_target = getenv("GBPVG_DUMP_TARGET") ? (uint32_t)strtoul(getenv("GBPVG_DUMP_TARGET"), NULL, 0) : 0;
        x->dump_skip = getenv("GBPVG_DUMP_PIPE_SKIP") ? (uint32_t)strtoul(getenv("GBPVG_DUMP_PIPE_SKIP"), NULL, 0) : 0;
        x->dump_start = ds ? (uint32_t)strtoul(ds, NULL, 0) : 300;
        x->dump_count = dc ? (uint32_t)strtoul(dc, NULL, 0) : 24;
    }
    app.apiVersion = VK_API_VERSION_1_3;
    ici.pApplicationInfo = &app;
    if (vkCreateInstance(&ici, NULL, &x->inst) != VK_SUCCESS) {
        goto fail;
    }
    if (vkEnumeratePhysicalDevices(x->inst, &n, devs) != VK_SUCCESS || n == 0) {
        goto fail;
    }
    x->phys = devs[0];
    for (i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;

        vkGetPhysicalDeviceProperties(devs[i], &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU && p.apiVersion >= VK_API_VERSION_1_3) {
            x->phys = devs[i];
            break;
        }
    }
    vkGetPhysicalDeviceMemoryProperties(x->phys, &x->mem);
    vkGetPhysicalDeviceQueueFamilyProperties(x->phys, &qn, NULL);
    if (qn > 16) {
        qn = 16;
    }
    vkGetPhysicalDeviceQueueFamilyProperties(x->phys, &qn, qfs);
    x->qf = UINT32_MAX;
    for (i = 0; i < qn; i++) {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            x->qf = i;
            break;
        }
    }
    if (x->qf == UINT32_MAX) {
        goto fail;
    }
    /* Enable everything the GPU supports: the translated shaders declare many
     * SPIR-V capabilities (Int8/16/64, Float16, clip distance, ...). */
    f11.pNext = NULL;
    f12.pNext = &f11;
    f13.pNext = &f12;
    fc2.pNext = &f13;
    m5.pNext = &fc2;
    eds3.pNext = &m5;
    vad_f.pNext = &eds3;
    f2.pNext = &vad_f;
    vkGetPhysicalDeviceFeatures2(x->phys, &f2);
    {
        /* the creation chain keeps only the feature structs whose extension is enabled */
        void *tail = &fc2;

        if (eds3.extendedDynamicState3DepthClampEnable && eds3.extendedDynamicState3PolygonMode) {
            dev_exts[n_ext++] = VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME;
            eds3.pNext = tail;
            tail = &eds3;
            eds3_on = true;
        }
        if (m5.maintenance5) {             /* a vertex shader that writes no PointSize draws points of size 1 (Metal) */
            dev_exts[n_ext++] = VK_KHR_MAINTENANCE_5_EXTENSION_NAME;
            m5.pNext = tail;
            tail = &m5;
        }
        if (vad_f.vertexAttributeInstanceRateDivisor && vad_f.vertexAttributeInstanceRateZeroDivisor) {
            dev_exts[n_ext++] = VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
            x->vtx_divisor = true;
            vad_f.pNext = tail;
            tail = &vad_f;
        }
        f2.pNext = tail;
    }
    if (fc2.shaderFloatControls2) {
        dev_exts[n_ext++] = VK_KHR_SHADER_FLOAT_CONTROLS_2_EXTENSION_NAME;
    }
    if (!f13.dynamicRendering || !f13.synchronization2) {
        goto fail;
    }
    if (getenv("GBPVG_SCANOUT") && !strcmp(getenv("GBPVG_SCANOUT"), "dmabuf")) {
        static const char *want[] = { "VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_image_drm_format_modifier" };
        uint32_t ne = 0, k, e, found = 0;
        VkExtensionProperties *ep, *ep2;
        uint32_t ne2 = 0;

        vkEnumerateDeviceExtensionProperties(x->phys, NULL, &ne, NULL);
        ep = g_new0(VkExtensionProperties, ne ? ne : 1);
        vkEnumerateDeviceExtensionProperties(x->phys, NULL, &ne, ep);
        for (k = 0; k < 3; k++) {
            for (e = 0; e < ne; e++) {
                if (!strcmp(ep[e].extensionName, want[k])) {
                    found++;
                    break;
                }
            }
        }
        ep2 = ep;
        ne2 = ne;
        if (found == 3) {                     /* the GL context of the UI does not exist yet at realize: checked at the first present */
            for (k = 0; k < 3; k++) {
                dev_exts[n_ext++] = want[k];
            }
            for (e = 0; e < ne2; e++) {          /* optional: the spec's release target for an image a GL importer reads */
                if (!strcmp(ep2[e].extensionName, "VK_EXT_queue_family_foreign")) {
                    dev_exts[n_ext++] = "VK_EXT_queue_family_foreign";
                    x->scan_foreign = true;
                    break;
                }
            }
            x->scan_want = true;
        } else {
            gbpvg_logf(GBC_VK, GBL_WARN, "GBPVG_SCANOUT=dmabuf ignored: %s", found == 3 ? "?" : "the Vulkan driver lacks the dma-buf export extensions");
        }
        g_free(ep);
    }
    pp2.pNext = &pdp;
    vkGetPhysicalDeviceProperties2(x->phys, &pp2);
    x->max_push = pdp.maxPushDescriptors;
    x->min_ssbo_align = (uint32_t)pp2.properties.limits.minStorageBufferOffsetAlignment;
    x->min_texel_align = (uint32_t)pp2.properties.limits.minTexelBufferOffsetAlignment;
    x->max_aniso = pp2.properties.limits.maxSamplerAnisotropy;
    qci.queueFamilyIndex = x->qf;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    dci.pNext = &f2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = n_ext;
    dci.ppEnabledExtensionNames = dev_exts;
    if (vkCreateDevice(x->phys, &dci, NULL, &x->dev) != VK_SUCCESS) {
        goto fail;
    }
    vkGetDeviceQueue(x->dev, x->qf, 0, &x->q);
    if (x->scan_want) {
        x->pfn_memfd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(x->dev, "vkGetMemoryFdKHR");
        x->pfn_dmod = (PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkGetDeviceProcAddr(x->dev, "vkGetImageDrmFormatModifierPropertiesEXT");
        if (!x->pfn_memfd || !x->pfn_dmod) {
            x->scan_want = false;
        } else {
            gbpvg_logf(GBC_VK, GBL_INFO, "zero-copy scanout enabled (dma-buf ring of %u images)", XVK_SCAN_SLOTS);
        }
    }
    {
        VkQueryPoolCreateInfo qpi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };

        qpi.queryType = VK_QUERY_TYPE_OCCLUSION;
        qpi.queryCount = 512;
        if (vkCreateQueryPool(x->dev, &qpi, NULL, &x->qpool) != VK_SUCCESS) {
            x->qpool = VK_NULL_HANDLE;
        }
    }
    x->pfn_push = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(x->dev, "vkCmdPushDescriptorSetKHR");
    if (eds3_on) {
        x->pfn_clamp = (PFN_vkCmdSetDepthClampEnableEXT)vkGetDeviceProcAddr(x->dev, "vkCmdSetDepthClampEnableEXT");
        x->pfn_polymode = (PFN_vkCmdSetPolygonModeEXT)vkGetDeviceProcAddr(x->dev, "vkCmdSetPolygonModeEXT");
    }
    if (!x->pfn_push) {
        goto fail;
    }
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = x->qf;
    if (vkCreateCommandPool(x->dev, &pci, NULL, &x->pool) != VK_SUCCESS) {
        goto fail;
    }
    cbai.commandPool = x->pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(x->dev, &cbai, &x->cb) != VK_SUCCESS ||
        vkCreateFence(x->dev, &fci, NULL, &x->fence) != VK_SUCCESS) {
        goto fail;
    }
    x->pipes = g_new0(XvkPipe, XVK_MAX_PIPES);
    xvk_make_dummies(x);
    x->ok = true;
    x->surf_wb = !getenv("GBPVG_SURFACE_WB") || atoi(getenv("GBPVG_SURFACE_WB")) != 0;
    x->wb_timer = timer_new_ms(QEMU_CLOCK_REALTIME, xvk_wb_timer_cb, s);
    {
        VkPhysicalDeviceProperties p;

        vkGetPhysicalDeviceProperties(x->phys, &p);
        qemu_log_mask(LOG_UNIMP, "gb-pvg: xvk executor ready on '%s' (Vulkan 1.3, dynamic rendering)\n",
                      p.deviceName);
    }
    {
        const char *dv = getenv("GBPVG_DIRTY");

        x->dirty_min = getenv("GBPVG_DIRTY_MIN") ? strtoull(getenv("GBPVG_DIRTY_MIN"), NULL, 0) : 16384;
        if (dv && *dv && strcmp(dv, "0") != 0) {
            x->dirty = gbpvg_dirty_open();
            gbpvg_logf(GBC_VK, x->dirty ? GBL_INFO : GBL_WARN, "dirty tracking %s (min buffer %"PRIu64" bytes)",
                       x->dirty ? "enabled" : "UNAVAILABLE (needs Linux >= 6.7 with userfaultfd WP_ASYNC); full re-read stays", x->dirty_min);
            x->dirty_selftest = x->dirty && strcmp(dv, "selftest") == 0;
            x->dirty_verify = x->dirty && strcmp(dv, "verify") == 0;
            if (x->dirty_verify) {
                gbpvg_logf(GBC_VK, GBL_INFO, "dirty VERIFY mode: every skipped re-read is compared with the real bytes");
            }
        }
    }
    s->decode.xops = &gbpvg_xvk_exec_ops;
    return true;
fail:
    qemu_log_mask(LOG_UNIMP, "gb-pvg: xvk executor unavailable, rendering stays disabled\n");
    return false;
}

static void gbpvg_xvk_finalize(GBPvgState *s)
{
    struct gbpvg_xvk *x = s->xvk;
    uint32_t i;

    if (!x) {
        return;
    }
    if (x->dev) {
        vkDeviceWaitIdle(x->dev);
        for (i = 0; i < XVK_MAX_IMAGES; i++) {
            xvk_destroy_image(x, &x->img[i]);
        }
        for (i = 0; i < XVK_MAX_PIPES && x->pipes; i++) {
            xvk_destroy_pipe(x, &x->pipes[i]);
        }
        for (i = 0; i < XSH_MAX_SHADERS; i++) {
            if (xsh.sh[i].mod[0]) vkDestroyShaderModule(x->dev, xsh.sh[i].mod[0], NULL);
            if (xsh.sh[i].mod[1]) vkDestroyShaderModule(x->dev, xsh.sh[i].mod[1], NULL);
            for (uint32_t vi = 0; vi < 8; vi++) {
                VkShaderModule vm = (VkShaderModule)xsh.sh[i].varmod[vi / 4][vi % 4];

                if (vm) vkDestroyShaderModule(x->dev, vm, NULL);
            }
        }
        xvk_destroy_image(x, &x->dummy_img);
        xvk_destroy_image(x, &x->dummy_img_u);
        xvk_destroy_image(x, &x->dummy_img_s);
        xvk_destroy_buf(x, &x->dummy_buf);
        if (x->dummy_smp) vkDestroySampler(x->dev, x->dummy_smp, NULL);
        for (i = 0; i < XVK_MAX_BUFS; i++) {
            xvk_destroy_buf(x, &x->bufs[i]);
        }
        xvk_garbage_collect(x, true);
        g_free(x->garbage);
        x->garbage = NULL;
        for (i = 0; i < XVK_MAX_SAMPLERS; i++) {
            if (x->smps[i].used) {
                vkDestroySampler(x->dev, x->smps[i].smp, NULL);
            }
        }
        if (x->stg) {
            vkUnmapMemory(x->dev, x->stg_mem);
            vkDestroyBuffer(x->dev, x->stg, NULL);
            vkFreeMemory(x->dev, x->stg_mem, NULL);
        }
        if (x->rb) {
            vkUnmapMemory(x->dev, x->rb_mem);
            vkDestroyBuffer(x->dev, x->rb, NULL);
            vkFreeMemory(x->dev, x->rb_mem, NULL);
        }
        if (x->fence) vkDestroyFence(x->dev, x->fence, NULL);
        while (x->ndpools) {
            vkDestroyDescriptorPool(x->dev, x->dpools[--x->ndpools], NULL);
        }
        if (x->pool) vkDestroyCommandPool(x->dev, x->pool, NULL);
        xvk_pcache_save(x);
        if (x->pcache) {
            vkDestroyPipelineCache(x->dev, x->pcache, NULL);
        }
        vkDestroyDevice(x->dev, NULL);
    }
    if (x->inst) {
        vkDestroyInstance(x->inst, NULL);
    }
    xsh_finalize();
    g_free(x->pipes);
    g_free(x->rec);
    g_free(x);
    s->xvk = NULL;
}
