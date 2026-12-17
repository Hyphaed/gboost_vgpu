/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 *
 * Decoders for the guest's resource descriptors (the bytes an object-list entry
 * points at). Pure functions over a byte buffer: no guest memory access, no
 * Vulkan, so they are unit-tested against descriptors captured from a real
 * macOS 26.5.2 guest (tests/data-local/, tools/gbpvg-descdump.c).
 *
 * Layouts: protocol/gb_pvg_proto.md, "Command-buffer wire format ... reims".
 * Everything is bounds-checked against `len`; a decoder returns false rather
 * than guess.
 */
#ifndef GB_PVG_RES_H
#define GB_PVG_RES_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

enum gbpvg_obj_type {
    GBPVG_OBJ_BUFFER = 1,
    GBPVG_OBJ_TEXTURE = 2,
    GBPVG_OBJ_TEXTURE_GENMIPS = 3,
    GBPVG_OBJ_BACKING = 4,
    GBPVG_OBJ_REF_TEXTURE = 5,
    GBPVG_OBJ_FUNCTION = 6,
    GBPVG_OBJ_SERIALIZER = 7,
    GBPVG_OBJ_TEXTURE_VIEW = 8,
};

enum gbpvg_ser_kind {          /* first dword of a serializer object */
    GBPVG_SER_SAMPLER = 3,
    GBPVG_SER_DEPTH_STENCIL = 4,
    GBPVG_SER_COMPUTE_PIPELINE = 0x0b,
    GBPVG_SER_FENCE = 0x0d,
    GBPVG_SER_RENDER_PIPELINE = 0x0e,
};

#define GBPVG_RES_MAX_MIPS        16u
#define GBPVG_RES_MAX_VTX_ATTRS   31u
#define GBPVG_RES_MAX_VTX_LAYOUTS 31u
#define GBPVG_RES_MAX_COLORS      8u
#define GBPVG_TEX_BASE_LEN        116u
#define GBPVG_TEX_LEVEL_LEN       36u

static inline uint16_t gbpvg_res_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t gbpvg_res_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t gbpvg_res_u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* ---- buffer (type 1): u64 size @0, u64 handle @8 ------------------------- */
struct gbpvg_res_buffer {
    uint64_t size;
    uint64_t gva;          /* handle << 12, a task-virtual address */
};

static inline bool gbpvg_res_decode_buffer(const uint8_t *d, uint32_t len,
                                             struct gbpvg_res_buffer *out)
{
    if (len < 16) {
        return false;
    }
    out->size = gbpvg_res_u64(d);
    out->gva = gbpvg_res_u64(d + 8) << 12;
    return true;
}

/* ---- texture (types 2, 3) ------------------------------------------------
 * 72-byte prefix, (levels-1) x 36-byte level records, then a 44-byte tail:
 *   prefix +0 u64 alloc size, +8 u32 handle, +12 u8 mip levels, +16 u32 data
 *          offset, +35 u8 bytes per element; level 0 record at +36
 *          {u64 offset, u64 size, u64 row_stride, u32 w, h, d};
 *   tail   +14 u16 MTLPixelFormat, +30 u16 sample count.
 * Total length is 116 + 36 * (levels - 1).                                    */
struct gbpvg_res_level {
    uint64_t offset, size, row_stride;
    uint32_t w, h, d;
};

struct gbpvg_res_texture {
    uint64_t alloc_size;
    uint64_t gva;            /* handle << 12 */
    uint32_t levels;
    uint32_t data_offset;
    uint32_t bytes_per_element;
    uint32_t pixel_format;   /* MTLPixelFormat ordinal */
    uint32_t samples;
    uint32_t object_id;      /* the tail's own id field (+0 of the tail) */
    uint32_t tex_type;       /* MTLTextureType ordinal (tail +12 [3:0]): 0 1D, 1 1DArray, 2 2D, 3 2DArray, 4 2DMS, 5 Cube, 6 CubeArray, 7 3D */
    uint32_t array_len;      /* MTLTextureDescriptor.arrayLength (tail +32) */
    uint32_t storage;        /* MTLStorageMode (tail +34 bits 7:4): 0 shared, 1 managed, 2 private, 3 memoryless */
    uint8_t swizzle[4];      /* MTLTextureSwizzle per channel (Zero0 One1 R2 G3 B4 A5), only meaningful when has_swizzle */
    bool has_swizzle;        /* the wide descriptor form was received */
    struct gbpvg_res_level level[GBPVG_RES_MAX_MIPS];
};

static inline bool gbpvg_res_decode_texture(const uint8_t *d, uint32_t len,
                                              struct gbpvg_res_texture *out)
{
    uint32_t levels, i, tail;

    if (len < GBPVG_TEX_BASE_LEN) {
        return false;
    }
    levels = d[12];
    if (levels == 0 || levels > GBPVG_RES_MAX_MIPS ||
        len < GBPVG_TEX_BASE_LEN + (levels - 1) * GBPVG_TEX_LEVEL_LEN) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->alloc_size = gbpvg_res_u64(d);
    out->data_offset = gbpvg_res_u32(d + 16);
    /* the pixels start data_offset bytes into the mapping (sub-allocated textures: label bitmaps have 256, which with a
     * 192-byte row stride shifted the image by 64 px; refs sharing one allocation have 4096 and 7864320) */
    out->gva = ((uint64_t)gbpvg_res_u32(d + 8) << 12) + out->data_offset;
    out->levels = levels;
    out->bytes_per_element = d[35];
    for (i = 0; i < levels; i++) {
        const uint8_t *r = d + 36 + i * GBPVG_TEX_LEVEL_LEN;

        out->level[i].offset = gbpvg_res_u64(r);
        out->level[i].size = gbpvg_res_u64(r + 8);
        out->level[i].row_stride = gbpvg_res_u64(r + 16);
        out->level[i].w = gbpvg_res_u32(r + 24);
        out->level[i].h = gbpvg_res_u32(r + 28);
        out->level[i].d = gbpvg_res_u32(r + 32);
    }
    tail = 72 + (levels - 1) * GBPVG_TEX_LEVEL_LEN;
    out->object_id = gbpvg_res_u32(d + tail + 8);
    if (len == tail + 52) {
        /* WIDE form (guest serializer with supportsSwizzledTextures on; reims-vgpu wire/ops/texture.rs WideTextureDescriptorBody):
         * the 40-byte body is unaligned: +12 u8 type[3:0]+flags, +13 u16 pixel format, +15 u32 usage, +19/+23/+27 w,h,d,
         * +31 u16 mips, +33 u16 samples, +35 u16 array length, +37 u16 resource options, +39 u64, +47 swizzle r,g,b,a. */
        out->pixel_format = gbpvg_res_u16(d + tail + 13);
        out->samples = gbpvg_res_u16(d + tail + 33);
        out->tex_type = d[tail + 12] & 0xfu;
        out->array_len = gbpvg_res_u16(d + tail + 35);
        out->storage = (gbpvg_res_u16(d + tail + 37) >> 4) & 0xfu;
        memcpy(out->swizzle, d + tail + 47, 4);
        out->has_swizzle = true;
        return true;
    }
    out->pixel_format = gbpvg_res_u16(d + tail + 14);
    out->samples = gbpvg_res_u16(d + tail + 30);
    out->tex_type = gbpvg_res_u32(d + tail + 12) & 0xfu;
    out->array_len = gbpvg_res_u16(d + tail + 32);
    out->storage = (gbpvg_res_u16(d + tail + 34) >> 4) & 0xfu;
    return true;
}

/* ---- buffer-backed texture (object type 8, opcode 9, 64 bytes; NOT a view) ----
 *   +8 u32 own ref, +12 u32 buffer ref (type 1), +16 u64 byte offset, +24 u64 bytes per row,
 *   +32 texture descriptor body {u32 packed (type[3:0] usage[15:8] pixel format[31:16]), w, h, d,
 *   u16 mips, samples, array_len, resource_options, u64 0}. Returns the buffer ref; the caller
 *   resolves it and adds the buffer's gva to t->gva. */
static inline bool gbpvg_res_decode_buftex(const uint8_t *d, uint32_t len, struct gbpvg_res_texture *out,
                                             uint32_t *buffer_ref, uint64_t *offset)
{
    uint32_t packed, w, h, dp, mips;
    uint64_t bpr;

    if (len < 64 || gbpvg_res_u32(d) != 9u) {
        return false;
    }
    packed = gbpvg_res_u32(d + 32);
    w = gbpvg_res_u32(d + 36);
    h = gbpvg_res_u32(d + 40);
    dp = gbpvg_res_u32(d + 44);
    mips = gbpvg_res_u16(d + 48);
    bpr = gbpvg_res_u64(d + 24);
    if ((packed & 0xf) != 2u || !w || !h || !bpr) {          /* 2D only */
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->levels = 1;
    out->pixel_format = packed >> 16;
    out->samples = gbpvg_res_u16(d + 50) ? gbpvg_res_u16(d + 50) : 1;
    out->level[0].offset = 0;
    out->level[0].row_stride = bpr;
    out->level[0].size = bpr * h;
    out->level[0].w = w;
    out->level[0].h = h;
    out->level[0].d = dp ? dp : 1;
    out->alloc_size = out->level[0].size;
    out->object_id = gbpvg_res_u32(d + 8);
    (void)mips;
    *buffer_ref = gbpvg_res_u32(d + 12);
    *offset = gbpvg_res_u64(d + 16);
    return true;
}

/* ---- ref texture (type 5): a view onto a type-4 backing (render targets) ---
 *   +0 u32 surface_id, +4 u32 owner task, +8 u32 kind (0x2f), +12 u32 blob len,
 *   +16 u32 own ref, +20 u8 tag (0x42 plane view / 0x62 colour view), +21 u8,
 *   +22 u16 MTLPixelFormat, +24 u32 w, +28 u32 h, +32 u32 d.                 */
struct gbpvg_res_reftex {
    uint32_t surface_id, owner_task, own_ref;
    uint8_t tag;
    uint32_t pixel_format, w, h, d;
};

static inline bool gbpvg_res_decode_reftex(const uint8_t *d, uint32_t len,
                                             struct gbpvg_res_reftex *out)
{
    if (len < 36) {
        return false;
    }
    out->surface_id = gbpvg_res_u32(d);
    out->owner_task = gbpvg_res_u32(d + 4);
    out->own_ref = gbpvg_res_u32(d + 16);
    out->tag = d[20];
    out->pixel_format = gbpvg_res_u16(d + 22);
    out->w = gbpvg_res_u32(d + 24);
    out->h = gbpvg_res_u32(d + 28);
    out->d = gbpvg_res_u32(d + 32);
    return true;
}

/* ---- serializer object header: u32 kind, u32 declared len, u32 object id,
 *      u32 unpadded payload len; the body starts at +16 ---------------------- */
struct gbpvg_res_ser_header {
    uint32_t kind, declared_len, object_id, payload_len;
};

static inline bool gbpvg_res_decode_ser_header(const uint8_t *d, uint32_t len,
                                                 struct gbpvg_res_ser_header *out)
{
    if (len < 16) {
        return false;
    }
    out->kind = gbpvg_res_u32(d);
    out->declared_len = gbpvg_res_u32(d + 4);
    out->object_id = gbpvg_res_u32(d + 8);
    out->payload_len = gbpvg_res_u32(d + 12);
    return out->declared_len <= len;
}

/* ---- sampler (kind 3, 36 bytes) --------------------------------------------
 *   +8 u32 ref, +12 u32 packed state, +16 u8 flags, +20 f32 lod min,
 *   +24 f32 lod max.  State bits (reims): min filter b0, mag filter b2,
 *   compare b5-7, s-address b8-10, t-address b12-14. Further bits (r-address,
 *   anisotropy, border) are not decoded yet.                                   */
struct gbpvg_res_sampler {
    uint32_t state, min_filter, mag_filter, compare, addr_s, addr_t;
    uint32_t addr_r, border, mip_filter, aniso;   /* mip: 0 none, 1 nearest, 2 linear */
    bool normalized;                              /* state[31]; false = Metal coord::pixel */
    float lod_min, lod_max;
};

static inline bool gbpvg_res_decode_sampler(const uint8_t *d, uint32_t len,
                                              struct gbpvg_res_sampler *out)
{
    uint32_t st;

    if (len < 28 || gbpvg_res_u32(d) != GBPVG_SER_SAMPLER) {
        return false;
    }
    st = gbpvg_res_u32(d + 12);
    out->state = st;
    out->min_filter = st & 1u;
    out->mag_filter = (st >> 2) & 1u;
    out->compare = (st >> 5) & 7u;
    out->addr_s = (st >> 8) & 7u;
    out->addr_t = (st >> 12) & 7u;
    out->addr_r = (st >> 16) & 7u;
    out->border = (st >> 20) & 3u;
    out->mip_filter = (st >> 24) & 3u;
    out->aniso = (st >> 26) & 0x1fu;
    out->normalized = (st & 0x80000000u) != 0;
    memcpy(&out->lod_min, d + 20, 4);
    memcpy(&out->lod_max, d + 24, 4);
    return true;
}

/* ---- depth-stencil state (kind 4, 40 bytes) --------------------------------
 *   +8 u32 ref, +12 u8 depth state (compare b0-2), front face at +16
 *   {u32 ops, u32 read mask, u32 write mask}, back face at +28. ops packs
 *   compare[2:0], fail[5:3], depthFail[8:6], pass[11:9]. The depth-write bit
 *   of byte +12 is not yet confirmed; bit 3 is assumed.                       */
struct gbpvg_res_stencil_face {
    uint32_t compare, fail, depth_fail, pass, read_mask, write_mask;
};

struct gbpvg_res_depth_stencil {
    uint32_t depth_compare;
    bool depth_write;
    struct gbpvg_res_stencil_face front, back;
};

static inline void gbpvg_res_face(const uint8_t *p, struct gbpvg_res_stencil_face *f)
{
    uint32_t ops = gbpvg_res_u32(p);

    f->compare = ops & 7u;
    f->fail = (ops >> 3) & 7u;
    f->depth_fail = (ops >> 6) & 7u;
    f->pass = (ops >> 9) & 7u;
    f->read_mask = gbpvg_res_u32(p + 4);
    f->write_mask = gbpvg_res_u32(p + 8);
}

static inline bool gbpvg_res_decode_depth_stencil(const uint8_t *d, uint32_t len,
                                                    struct gbpvg_res_depth_stencil *out)
{
    if (len < 40 || gbpvg_res_u32(d) != GBPVG_SER_DEPTH_STENCIL) {
        return false;
    }
    out->depth_compare = d[12] & 7u;
    out->depth_write = (d[12] >> 3) & 1u;
    gbpvg_res_face(d + 16, &out->front);
    gbpvg_res_face(d + 28, &out->back);
    return true;
}

/* ---- render pipeline (kind 0x0e) -------------------------------------------
 * Header(16) then a compact TLV block: u8 field count, then [tag u8][len u8]
 * [value] entries. Tags: 01 vertex fn ref, 02 fragment fn ref, 03 vertex
 * descriptor offset, 04 raster sample count, 08 colour attachment offset,
 * 09 depth format, 0a stencil format, 0b input topology class. Offsets count
 * from the end of the header (+16).                                          */
struct gbpvg_res_vtx_attr {
    uint32_t location, format, offset, buffer_index, stride;
    uint32_t step_function, step_rate;
};

struct gbpvg_res_color {
    uint32_t slot, pixel_format;
    bool blend;
    uint32_t src_rgb, dst_rgb, op_rgb, src_alpha, dst_alpha, op_alpha, write_mask;
};

struct gbpvg_res_pipeline {
    uint32_t object_id;
    uint32_t vertex_fn, fragment_fn;
    uint32_t sample_count, depth_format, stencil_format, topology;
    bool has_vertex_desc, has_color;
    uint32_t n_attrs, n_colors;
    struct gbpvg_res_vtx_attr attr[GBPVG_RES_MAX_VTX_ATTRS];
    struct gbpvg_res_color color[GBPVG_RES_MAX_COLORS];
};

/* Entry TLV lookup: entry = u8 count, then [tag][len][value]. */
static inline bool gbpvg_res_entry_u32(const uint8_t *d, uint32_t len, uint32_t entry,
                                         uint8_t tag, uint32_t *out)
{
    uint32_t n, p, i;

    if (entry >= len) {
        return false;
    }
    n = d[entry];
    p = entry + 1;
    for (i = 0; i < n; i++) {
        uint8_t t, fl;

        if (p + 2 > len) {
            return false;
        }
        t = d[p];
        fl = d[p + 1];
        if (p + 2u + fl > len) {
            return false;
        }
        if (t == tag && fl >= 4) {
            *out = gbpvg_res_u32(d + p + 2);
            return true;
        }
        p += 2u + fl;
    }
    return false;
}

static inline uint32_t gbpvg_res_entry_or(const uint8_t *d, uint32_t len, uint32_t entry,
                                            uint8_t tag, uint32_t dflt)
{
    uint32_t v;

    return gbpvg_res_entry_u32(d, len, entry, tag, &v) ? v : dflt;
}

/* Skip an optional ASCII label (>= 0x20) and the zero padding after it. */
static inline uint32_t gbpvg_res_skip_label(const uint8_t *d, uint32_t len, uint32_t off)
{
    if (off < len && d[off] >= 0x20) {
        while (off < len && d[off] != 0) {
            off++;
        }
    }
    while (off < len && d[off] == 0) {
        off++;
    }
    return off;
}

static inline bool gbpvg_res_parse_vertex_block(const uint8_t *d, uint32_t block_start,
                                                  uint32_t block_end,
                                                  struct gbpvg_res_pipeline *out)
{
    uint32_t bo, attr_off, layout_off, i;
    uint32_t stride[GBPVG_RES_MAX_VTX_LAYOUTS] = {0};
    uint32_t sfn[GBPVG_RES_MAX_VTX_LAYOUTS], srate[GBPVG_RES_MAX_VTX_LAYOUTS];   /* defaults: perVertex, rate 1 */
    uint32_t nlayout, nattr, sec;

    for (i = 0; i < GBPVG_RES_MAX_VTX_LAYOUTS; i++) {
        sfn[i] = 1;
        srate[i] = 1;
    }

    if (block_start >= block_end) {
        return true;
    }
    bo = gbpvg_res_skip_label(d, block_end, block_start);
    if (bo >= block_end) {
        return true;
    }
    if (!gbpvg_res_entry_u32(d, block_end, bo, 0x00, &attr_off) ||
        !gbpvg_res_entry_u32(d, block_end, bo, 0x01, &layout_off)) {
        return true;
    }
    sec = bo + layout_off;
    if (sec + 4 > block_end) {
        return false;
    }
    nlayout = gbpvg_res_u32(d + sec);
    for (i = 0; i < nlayout; i++) {
        uint32_t entry, bi, off;

        if (sec + 4 + i * 4 + 4 > block_end) {
            return false;
        }
        off = gbpvg_res_u32(d + sec + 4 + i * 4);
        entry = sec + off;
        if (entry >= block_end) {
            return false;
        }
        bi = gbpvg_res_entry_or(d, block_end, entry, 0x00, 0);
        if (bi >= GBPVG_RES_MAX_VTX_LAYOUTS) {
            return false;
        }
        stride[bi] = gbpvg_res_entry_or(d, block_end, entry, 0x03, 0);
        sfn[bi] = gbpvg_res_entry_or(d, block_end, entry, 0x01, 1);    /* MTLVertexStepFunction: 0 constant, 1 vertex, 2 instance */
        srate[bi] = gbpvg_res_entry_or(d, block_end, entry, 0x02, 1);
    }
    sec = bo + attr_off;
    if (sec + 4 > block_end) {
        return false;
    }
    nattr = gbpvg_res_u32(d + sec);
    if (nattr > GBPVG_RES_MAX_VTX_ATTRS) {
        return false;
    }
    for (i = 0; i < nattr; i++) {
        uint32_t entry, off, bi;
        struct gbpvg_res_vtx_attr *a = &out->attr[out->n_attrs];

        if (sec + 4 + i * 4 + 4 > block_end) {
            return false;
        }
        off = gbpvg_res_u32(d + sec + 4 + i * 4);
        entry = sec + off;
        if (entry >= block_end) {
            return false;
        }
        a->location = gbpvg_res_entry_or(d, block_end, entry, 0x00, i);
        a->format = gbpvg_res_entry_or(d, block_end, entry, 0x01, 0);
        a->offset = gbpvg_res_entry_or(d, block_end, entry, 0x02, 0);
        bi = gbpvg_res_entry_or(d, block_end, entry, 0x03, 0);
        a->buffer_index = bi;
        a->stride = bi < GBPVG_RES_MAX_VTX_LAYOUTS ? stride[bi] : 0;
        a->step_function = bi < GBPVG_RES_MAX_VTX_LAYOUTS ? sfn[bi] : 0;
        a->step_rate = bi < GBPVG_RES_MAX_VTX_LAYOUTS ? srate[bi] : 0;
        out->n_attrs++;
    }
    return true;
}

static inline bool gbpvg_res_parse_colors(const uint8_t *d, uint32_t len, uint32_t sec,
                                            struct gbpvg_res_pipeline *out)
{
    uint32_t n, i;

    if (sec + 8 > len) {
        return false;
    }
    n = gbpvg_res_u32(d + sec);
    if (n > GBPVG_RES_MAX_COLORS) {
        return false;
    }
    for (i = 0; i < n; i++) {
        uint32_t entry, off;
        struct gbpvg_res_color *c = &out->color[out->n_colors];

        if (sec + 4 + i * 4 + 4 > len) {
            return false;
        }
        off = gbpvg_res_u32(d + sec + 4 + i * 4);
        entry = sec + off;
        if (entry >= len) {
            return false;
        }
        c->slot = gbpvg_res_entry_or(d, len, entry, 0x00, i);
        c->pixel_format = gbpvg_res_entry_or(d, len, entry, 0x01, 0);
        c->blend = gbpvg_res_entry_or(d, len, entry, 0x02, 0) != 0;
        c->src_rgb = gbpvg_res_entry_or(d, len, entry, 0x03, 1);   /* ONE */
        c->dst_rgb = gbpvg_res_entry_or(d, len, entry, 0x04, 0);   /* ZERO */
        c->op_rgb = gbpvg_res_entry_or(d, len, entry, 0x05, 0);    /* ADD */
        c->src_alpha = gbpvg_res_entry_or(d, len, entry, 0x06, 1);
        c->dst_alpha = gbpvg_res_entry_or(d, len, entry, 0x07, 0);
        c->op_alpha = gbpvg_res_entry_or(d, len, entry, 0x08, 0);
        c->write_mask = gbpvg_res_entry_or(d, len, entry, 0x09, 0xf);
        out->n_colors++;
    }
    return true;
}

static inline bool gbpvg_res_decode_render_pipeline(const uint8_t *d, uint32_t len,
                                                      struct gbpvg_res_pipeline *out)
{
    struct gbpvg_res_ser_header h;
    uint32_t nf, p, f, vtx_off = 0, col_off = 0;

    memset(out, 0, sizeof(*out));
    if (!gbpvg_res_decode_ser_header(d, len, &h) || h.kind != GBPVG_SER_RENDER_PIPELINE ||
        len < 17) {
        return false;
    }
    out->object_id = h.object_id;
    nf = d[16];
    p = 17;
    for (f = 0; f < nf; f++) {
        uint8_t tag, fl;
        uint32_t v;

        if (p + 2 > len) {
            return false;
        }
        tag = d[p];
        fl = d[p + 1];
        if (p + 2u + fl > len) {
            return false;
        }
        v = fl >= 4 ? gbpvg_res_u32(d + p + 2) : 0;
        switch (tag) {
        case 0x01: out->vertex_fn = v; break;
        case 0x02: out->fragment_fn = v; break;
        case 0x03: vtx_off = v; out->has_vertex_desc = true; break;
        case 0x04: out->sample_count = v; break;
        case 0x08: col_off = v; out->has_color = true; break;
        case 0x09: out->depth_format = v; break;
        case 0x0a: out->stencil_format = v; break;
        case 0x0b: out->topology = v; break;
        default: break;
        }
        p += 2u + fl;
    }
    if (out->has_color) {
        uint32_t color_abs = 16 + col_off;
        uint32_t vstart = out->has_vertex_desc ? 16 + vtx_off : p;

        if (color_abs > h.declared_len) {
            return false;
        }
        if (vstart < color_abs && !gbpvg_res_parse_vertex_block(d, vstart, color_abs, out)) {
            return false;
        }
        if (color_abs < h.declared_len &&
            !gbpvg_res_parse_colors(d, h.declared_len, color_abs, out)) {
            return false;
        }
    }
    return true;
}

/* ---- backing (type 4): the guest pages behind an IOSurface ------------------------
 *   +0 u64 length, +8 u32 backing pfn (a GVA page in the owner task), +0xc u32 pixel
 *   format (an MTL ordinal when <= 0xffff, else an OSType fourcc), +0x10 u8 plane
 *   count, planes at +0x14, 16 bytes each: u32 offset, u32 w, u32 h, u32 packed
 *   (bytes per row in the low 24 bits, bytes per element in the high 8).            */
#define GBPVG_RES_MAX_PLANES 8u

struct gbpvg_res_plane {
    uint32_t offset, w, h, bytes_per_row, bytes_per_element;
};

struct gbpvg_res_backing {
    uint64_t length;
    uint32_t pfn, pixel_format, nplanes;
    struct gbpvg_res_plane plane[GBPVG_RES_MAX_PLANES];
};

static inline bool gbpvg_res_decode_backing(const uint8_t *d, uint32_t len,
                                              struct gbpvg_res_backing *out)
{
    uint32_t i;

    if (len < 0x14) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->length = gbpvg_res_u64(d);
    out->pfn = gbpvg_res_u32(d + 8);
    out->pixel_format = gbpvg_res_u32(d + 0xc);
    out->nplanes = d[0x10];
    if (out->nplanes == 0 || out->nplanes > GBPVG_RES_MAX_PLANES || len < 0x14 + 16u * out->nplanes) {
        return false;
    }
    for (i = 0; i < out->nplanes; i++) {
        const uint8_t *p = d + 0x14 + 16u * i;
        uint32_t packed = gbpvg_res_u32(p + 12);

        out->plane[i].offset = gbpvg_res_u32(p);
        out->plane[i].w = gbpvg_res_u32(p + 4);
        out->plane[i].h = gbpvg_res_u32(p + 8);
        out->plane[i].bytes_per_row = packed & 0xffffffu;
        out->plane[i].bytes_per_element = packed >> 24;
    }
    return true;
}

/* Function object (type 6): u64 blob gva @0, u32 blob size @8, u32 id @0x14. */
struct gbpvg_res_function {
    uint64_t blob_gva;
    uint32_t blob_size, function_id;
};

static inline bool gbpvg_res_decode_function(const uint8_t *d, uint32_t len,
                                               struct gbpvg_res_function *out)
{
    if (len < 0x18) {
        return false;
    }
    out->blob_gva = gbpvg_res_u64(d);
    out->blob_size = gbpvg_res_u32(d + 8);
    out->function_id = gbpvg_res_u32(d + 0x14);
    return true;
}


/* ---- compute pipeline (serializer kind 0x0b): the kernel function ref is TLV tag 0 ------------------------ */
static inline bool gbpvg_res_decode_compute_pipeline(const uint8_t *d, uint32_t len, uint32_t *kernel_fn)
{
    struct gbpvg_res_ser_header h;
    uint32_t nf, p, f;

    *kernel_fn = 0;
    if (!gbpvg_res_decode_ser_header(d, len, &h) || h.kind != GBPVG_SER_COMPUTE_PIPELINE || len < 17) {
        return false;
    }
    nf = d[16];
    p = 17;
    for (f = 0; f < nf; f++) {
        uint8_t tag, fl;

        if (p + 2 > len) {
            return false;
        }
        tag = d[p];
        fl = d[p + 1];
        if (p + 2u + fl > len) {
            return false;
        }
        if (tag == 0x00 && fl >= 4) {
            *kernel_fn = gbpvg_res_u32(d + p + 2);
        }
        p += 2u + fl;
    }
    return *kernel_fn != 0;
}

#endif /* GB_PVG_RES_H */
