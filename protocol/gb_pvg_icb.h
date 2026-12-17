/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 *
 * Decoders for Metal indirect command buffers (ICB), as the guest's
 * PGSerializer writes them. Pure functions over byte spans: no guest memory
 * access, no Vulkan, no QEMU. Header-only, C11, little-endian host.
 *
 * Source of every layout below: reims-vgpu (references only, ADR-003), paths
 * relative to sources/reims-vgpu/crates/:
 *   create record 0x36 ........ reims-vgpu-wire/src/ops/icb.rs:1-175
 *   layout field order ........ reims-vgpu/src/runtime/decode/resource/mod.rs:5063-5084
 *   command type values ....... resource/mod.rs:~296-332 (ICB_CMD_TYPE_*)
 *   slot decode (render) ...... reims-vgpu/src/runtime/icb/mod.rs:617-790
 *   slot decode (compute) ..... reims-vgpu/src/runtime/icb/mod.rs:475-595
 *   attribute stride/tess ..... icb/mod.rs:878-892, 1624-1642
 *   execute records ........... reims-vgpu-wire/src/ops/render.rs:1389-1435 (0x14/0x15),
 *                               ops/compute.rs:560-585 (0xe4/0xe5), ops/blit.rs:167-201
 *
 * None of it has been measured on a gb-pvg boot yet: how an ICB is tied to
 * its backing guest buffer is open (workflow/ICB-EXECUTOR-DESIGN.md). The
 * span the slot decoders take is therefore supplied by the caller.
 *
 * Hardening rules (a guest controls every byte):
 *  - every read is bounds-checked against the slot (command_size), not
 *    against the span, so one slot can never read its neighbour;
 *  - a slot is only decoded if the span really holds all command_size bytes
 *    of it: the DECLARED size (layout) is not the WRITTEN extent (span);
 *  - bind tables are cut at the slot end rather than trusted from the
 *    descriptor's counts; the cut is reported in `bind_cut`;
 *  - all size arithmetic is done in u64 with overflow checks.
 */
#ifndef GB_PVG_ICB_H
#define GB_PVG_ICB_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* ---- status codes ------------------------------------------------------- */
#define GBPVG_ICB_OK        0   /* decoded */
#define GBPVG_ICB_EMPTY     1   /* slot present, command type 0 (reset/never written) */
#define GBPVG_ICB_E_SHORT  (-1) /* buffer shorter than the record / slot needs */
#define GBPVG_ICB_E_TAG    (-2) /* wrong opcode / tag */
#define GBPVG_ICB_E_LENGTH (-3) /* header length field disagrees with the record */
#define GBPVG_ICB_E_LAYOUT (-4) /* command_size / offsets unusable */
#define GBPVG_ICB_E_BINDS  (-5) /* bind count above the Metal limit */
#define GBPVG_ICB_E_INDEX  (-6) /* command index >= max_command_count */
#define GBPVG_ICB_E_SPAN   (-7) /* span does not contain the whole slot */
#define GBPVG_ICB_E_TYPE   (-8) /* unknown / not created / wrong-rail command type */
#define GBPVG_ICB_E_ARGS   (-9) /* argument block extends past the slot */
#define GBPVG_ICB_E_UNSUPPORTED (-10) /* well formed, not implemented (indexed patches, mesh) */
#define GBPVG_ICB_E_COUNT  (-11) /* max_command_count absurd */

/* ---- constants ---------------------------------------------------------- */
#define GBPVG_ICB_CREATE_OPCODE   0x36u
#define GBPVG_ICB_CREATE_LEN      88u
#define GBPVG_ICB_LAYOUT_LEN      52u
#define GBPVG_ICB_BIND_STRIDE     0x14u  /* u32 ref@0, u64 va@4, u64 gpuva@0xc */
#define GBPVG_ICB_TG_STRIDE       8u
#define GBPVG_ICB_ATTR_STRIDE     8u
#define GBPVG_ICB_TESS_LEN        0x1cu
#define GBPVG_ICB_MAX_BINDS       31u    /* Metal argument table size */
#define GBPVG_ICB_MAX_TG          31u
#define GBPVG_ICB_MAX_CMD_SIZE    0x10000u
#define GBPVG_ICB_MAX_COMMANDS    (1u << 20)

/* Wire command types = MTLIndirectCommandType bit values (reims resource/mod.rs). */
#define GBPVG_ICB_CMD_DRAW                 0x1u
#define GBPVG_ICB_CMD_DRAW_INDEXED         0x2u
#define GBPVG_ICB_CMD_DRAW_PATCHES         0x4u
#define GBPVG_ICB_CMD_DRAW_INDEXED_PATCHES 0x8u
#define GBPVG_ICB_CMD_DISPATCH_THREADGROUPS 0x20u
#define GBPVG_ICB_CMD_DISPATCH_THREADS     0x40u
#define GBPVG_ICB_CMD_MESH_THREADGROUPS    0x80u
#define GBPVG_ICB_CMD_MESH_THREADS         0x100u

/* Descriptor flag word (create payload +14), reims ops/icb.rs `flag`. */
#define GBPVG_ICB_F_INHERIT_PIPELINE      (1u << 0)
#define GBPVG_ICB_F_INHERIT_BUFFERS       (1u << 1)
#define GBPVG_ICB_F_RAY_TRACING           (1u << 2)
#define GBPVG_ICB_F_DYN_ATTR_STRIDE       (1u << 3)
#define GBPVG_ICB_F_INHERIT_DEPTH_STENCIL (1u << 4)
#define GBPVG_ICB_F_INHERIT_DEPTH_BIAS    (1u << 5)
#define GBPVG_ICB_F_INHERIT_DEPTH_CLIP    (1u << 7)
#define GBPVG_ICB_F_INHERIT_CULL_MODE     (1u << 8)
#define GBPVG_ICB_F_INHERIT_WINDING       (1u << 9)
#define GBPVG_ICB_F_INHERIT_FILL_MODE     (1u << 10)
#define GBPVG_ICB_F_NEVER_WRITTEN         (1u << 15) /* stale ring bits: masked off */

/* Execute / maintenance record opcodes. */
#define GBPVG_ICB_OP_RENDER_EXEC_INDIRECT 0x14u  /* 24 B */
#define GBPVG_ICB_OP_RENDER_EXEC_RANGE    0x15u  /* 28 B */
#define GBPVG_ICB_OP_COMPUTE_EXEC_RANGE   0xe4u  /* 28 B */
#define GBPVG_ICB_OP_COMPUTE_EXEC_INDIRECT 0xe5u /* 24 B */
#define GBPVG_ICB_OP_BLIT_OPTIMIZE        0x138u /* 28 B, same shape as range */
#define GBPVG_ICB_OP_BLIT_RESET           0x139u /* 28 B */

/* ---- little-endian readers --------------------------------------------- */
static inline uint16_t gbpvg_icb_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t gbpvg_icb_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t gbpvg_icb_u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* ---- create record 0x36 ------------------------------------------------- */

/* 52-byte layout copied verbatim at record +0x1c: four u16 then eleven u32. */
struct gbpvg_icb_layout {
    uint16_t command_type_off;
    uint16_t barrier_off;
    uint16_t kernel_dispatch_args_off;   /* decoded, unused by reims (it reads command_args_off) */
    uint16_t tess_factor_off;
    uint32_t pipeline_state_off;
    uint32_t vertex_bind_off;
    uint32_t fragment_bind_off;
    uint32_t object_bind_off;
    uint32_t mesh_bind_off;
    uint32_t kernel_bind_off;
    uint32_t attr_stride_off;
    uint32_t object_tg_off;
    uint32_t kernel_tg_off;
    uint32_t command_args_off;
    uint32_t command_size;
};

struct gbpvg_icb_desc {
    uint32_t command_types;          /* MTLIndirectCommandType bits, guest data */
    uint8_t  max_vertex_binds, max_fragment_binds, max_kernel_binds;
    uint8_t  max_object_binds, max_mesh_binds;
    uint8_t  max_kernel_tg_binds, max_object_tg_binds;
    uint16_t flags;                  /* bit 15 masked off */
    struct gbpvg_icb_layout layout;
    uint32_t max_command_count;
    uint16_t options;                /* MTLResourceOptions, u16 on the wire */
};

/* The record starts with opcode u32, length u32 (whole record). The payload
 * bytes the serializer never writes (+0x0d, +0x4e..) are not read. The
 * record carries NO ref for the new object (reims ops/icb.rs "does not carry
 * the new object's ref"). */
static inline int gbpvg_icb_decode_layout(const uint8_t *b, struct gbpvg_icb_layout *l)
{
    l->command_type_off          = gbpvg_icb_u16(b + 0x00);
    l->barrier_off               = gbpvg_icb_u16(b + 0x02);
    l->kernel_dispatch_args_off  = gbpvg_icb_u16(b + 0x04);
    l->tess_factor_off           = gbpvg_icb_u16(b + 0x06);
    l->pipeline_state_off        = gbpvg_icb_u32(b + 0x08);
    l->vertex_bind_off           = gbpvg_icb_u32(b + 0x0c);
    l->fragment_bind_off         = gbpvg_icb_u32(b + 0x10);
    l->object_bind_off           = gbpvg_icb_u32(b + 0x14);
    l->mesh_bind_off             = gbpvg_icb_u32(b + 0x18);
    l->kernel_bind_off           = gbpvg_icb_u32(b + 0x1c);
    l->attr_stride_off           = gbpvg_icb_u32(b + 0x20);
    l->object_tg_off             = gbpvg_icb_u32(b + 0x24);
    l->kernel_tg_off             = gbpvg_icb_u32(b + 0x28);
    l->command_args_off          = gbpvg_icb_u32(b + 0x2c);
    l->command_size              = gbpvg_icb_u32(b + 0x30);
    if (l->command_size < 8 || l->command_size > GBPVG_ICB_MAX_CMD_SIZE)
        return GBPVG_ICB_E_LAYOUT;
    if ((uint64_t)l->command_type_off + 4 > l->command_size)
        return GBPVG_ICB_E_LAYOUT;
    if (l->command_args_off > l->command_size)
        return GBPVG_ICB_E_LAYOUT;
    return GBPVG_ICB_OK;
}

static inline int gbpvg_icb_decode_create(const uint8_t *rec, size_t len,
                                          struct gbpvg_icb_desc *out)
{
    if (len < 8)
        return GBPVG_ICB_E_SHORT;
    if (gbpvg_icb_u32(rec) != GBPVG_ICB_CREATE_OPCODE)
        return GBPVG_ICB_E_TAG;
    if (gbpvg_icb_u32(rec + 4) != GBPVG_ICB_CREATE_LEN)
        return GBPVG_ICB_E_LENGTH;
    if (len < GBPVG_ICB_CREATE_LEN)   /* declared length is not the buffer we hold */
        return GBPVG_ICB_E_SHORT;
    memset(out, 0, sizeof(*out));
    const uint8_t *p = rec + 8;       /* payload */
    out->command_types       = gbpvg_icb_u32(p + 0);
    out->max_vertex_binds    = p[4];
    out->max_fragment_binds  = p[5];
    out->max_kernel_binds    = p[6];
    out->max_object_binds    = p[7];
    out->max_mesh_binds      = p[8];
    out->max_kernel_tg_binds = p[9];
    out->max_object_tg_binds = p[10];
    out->flags = (uint16_t)(gbpvg_icb_u16(p + 14) & ~GBPVG_ICB_F_NEVER_WRITTEN);
    int r = gbpvg_icb_decode_layout(p + 20, &out->layout);
    if (r)
        return r;
    out->max_command_count = gbpvg_icb_u32(p + 72);
    out->options           = gbpvg_icb_u16(p + 76);
    if (out->max_command_count > GBPVG_ICB_MAX_COMMANDS)
        return GBPVG_ICB_E_COUNT;
    if (out->max_vertex_binds > GBPVG_ICB_MAX_BINDS || out->max_fragment_binds > GBPVG_ICB_MAX_BINDS ||
        out->max_kernel_binds > GBPVG_ICB_MAX_BINDS || out->max_object_binds > GBPVG_ICB_MAX_BINDS ||
        out->max_mesh_binds > GBPVG_ICB_MAX_BINDS)
        return GBPVG_ICB_E_BINDS;
    return GBPVG_ICB_OK;
}

/* ---- slots -------------------------------------------------------------- */

/* One buffer bind: u32 ref@0, u64 va@4 (base+offset as the guest wrote it),
 * u64 gpuva@0xc (reims icb/mod.rs:540-545, 689-697). ref 0 means unset and is
 * not emitted. The byte offset into the buffer is NOT a field: resolve it with
 * gbpvg_icb_bind_offset() against the buffer's guest VA. */
struct gbpvg_icb_bind {
    uint32_t index;
    uint32_t ref;
    uint64_t va;
    uint64_t gpuva;
    uint64_t attr_stride;     /* 0 = plain bind */
    bool     has_attr_stride;
};

/* va - buffer_va, only if inside [buffer_va, buffer_va+size]. */
static inline bool gbpvg_icb_bind_offset(uint64_t va, uint64_t buffer_va,
                                         uint64_t size, uint64_t *off)
{
    if (va < buffer_va)
        return false;
    uint64_t o = va - buffer_va;
    if (o > size)
        return false;
    *off = o;
    return true;
}

struct gbpvg_icb_binds {
    struct gbpvg_icb_bind b[GBPVG_ICB_MAX_BINDS];
    uint32_t n;
    bool     cut;             /* table ran past the end of the slot */
};

struct gbpvg_icb_tess {
    uint32_t ref;
    uint64_t va, instance_stride;
};

struct gbpvg_icb_render_cmd {
    uint32_t type;                    /* GBPVG_ICB_CMD_DRAW / _INDEXED / _PATCHES */
    uint32_t pipeline_ref;            /* 0 with has_pipeline=false: inherit from encoder */
    bool     has_pipeline;
    struct gbpvg_icb_binds vertex, fragment;
    uint16_t primitive;               /* MTLPrimitiveType; control-point count for patches */
    /* DRAW */
    uint64_t vertex_start, vertex_count;
    /* DRAW_INDEXED */
    uint16_t index_type;              /* 0 = UInt16, 1 = UInt32 */
    uint32_t index_buffer_ref;
    uint64_t index_count, index_va, index_gpuva;
    int64_t  base_vertex;
    /* shared */
    uint64_t instance_count, base_instance;
    /* DRAW_PATCHES */
    uint64_t patch_start, patch_count;
    uint32_t patch_index_ref;
    uint64_t patch_index_va, patch_index_gpuva;
    struct gbpvg_icb_tess tess;
};

struct gbpvg_icb_tg_mem { uint32_t index; uint64_t length; };

struct gbpvg_icb_compute_cmd {
    uint32_t type;                    /* _DISPATCH_THREADGROUPS or _DISPATCH_THREADS */
    uint32_t pipeline_ref;
    bool     has_pipeline;
    struct gbpvg_icb_binds kernel;
    struct gbpvg_icb_tg_mem tg[GBPVG_ICB_MAX_TG];
    uint32_t n_tg;
    bool     barrier;
    uint64_t grid[3];                 /* threadgroups per grid, or threads per grid by `type` */
    uint64_t tptg[3];                 /* threadsPerThreadgroup */
};

/* Locate slot `index` in `span`. Fails when the index is outside the ICB or the
 * span does not hold the whole slot (declared size != written extent). */
static inline int gbpvg_icb_slot(const struct gbpvg_icb_desc *d, const uint8_t *span,
                                 uint64_t span_len, uint32_t index, const uint8_t **slot)
{
    if (!span || d->layout.command_size == 0)
        return GBPVG_ICB_E_LAYOUT;
    if (index >= d->max_command_count)
        return GBPVG_ICB_E_INDEX;
    uint64_t sz = d->layout.command_size;
    uint64_t end = ((uint64_t)index + 1) * sz;   /* < 2^20 * 2^16: cannot overflow u64 */
    if (end > span_len)
        return GBPVG_ICB_E_SPAN;
    *slot = span + (uint64_t)index * sz;
    return GBPVG_ICB_OK;
}

static inline bool gbpvg_icb_fits(const struct gbpvg_icb_layout *l, uint64_t off, uint64_t n)
{
    return off + n <= l->command_size;
}

static inline uint32_t gbpvg_icb_table_len(uint32_t start, uint32_t end, uint32_t stride)
{
    return end <= start ? 0 : (end - start) / stride;
}

static inline uint32_t gbpvg_icb_attr_slots(const struct gbpvg_icb_layout *l)
{
    uint32_t s = l->attr_stride_off;
    if (!s)
        return 0;
    uint32_t e = s;
    uint32_t c[3] = { l->object_tg_off, l->kernel_tg_off, l->command_args_off };
    bool have = false;
    for (int i = 0; i < 3; i++)
        if (c[i] > s && (!have || c[i] < e)) { e = c[i]; have = true; }
    return gbpvg_icb_table_len(s, have ? e : s, GBPVG_ICB_ATTR_STRIDE);
}

static inline void gbpvg_icb_read_binds(const struct gbpvg_icb_layout *l, const uint8_t *slot,
                                        uint32_t base, uint32_t count, bool with_stride,
                                        struct gbpvg_icb_binds *out)
{
    out->n = 0;
    out->cut = false;
    if (!base || !count)
        return;
    if (count > GBPVG_ICB_MAX_BINDS)
        count = GBPVG_ICB_MAX_BINDS;
    uint32_t aslots = with_stride ? gbpvg_icb_attr_slots(l) : 0;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t off = (uint64_t)base + (uint64_t)i * GBPVG_ICB_BIND_STRIDE;
        if (!gbpvg_icb_fits(l, off, GBPVG_ICB_BIND_STRIDE)) {
            out->cut = true;
            break;
        }
        uint32_t ref = gbpvg_icb_u32(slot + off);
        if (!ref)
            continue;
        struct gbpvg_icb_bind *b = &out->b[out->n++];
        b->index = i;
        b->ref = ref;
        b->va = gbpvg_icb_u64(slot + off + 4);
        b->gpuva = gbpvg_icb_u64(slot + off + 0xc);
        b->attr_stride = 0;
        b->has_attr_stride = false;
        if (i < aslots) {
            uint64_t so = (uint64_t)l->attr_stride_off + (uint64_t)i * GBPVG_ICB_ATTR_STRIDE;
            if (gbpvg_icb_fits(l, so, 8)) {
                uint64_t s = gbpvg_icb_u64(slot + so);
                if (s) { b->attr_stride = s; b->has_attr_stride = true; }
            }
        }
    }
}

static inline int gbpvg_icb_read_pipeline(const struct gbpvg_icb_layout *l, const uint8_t *slot,
                                          uint32_t *ref, bool *has)
{
    *ref = 0;
    *has = false;
    if (!l->pipeline_state_off)
        return GBPVG_ICB_OK;
    if (!gbpvg_icb_fits(l, l->pipeline_state_off, 4))
        return GBPVG_ICB_E_LAYOUT;
    *ref = gbpvg_icb_u32(slot + l->pipeline_state_off);
    *has = *ref != 0;
    return GBPVG_ICB_OK;
}

/* Render slot: Draw, DrawIndexed, DrawPatches. IndexedPatches and mesh draws
 * return E_UNSUPPORTED (well formed, not implemented). A zero pipeline ref is
 * NOT an error here (reims refuses it): with inheritPipelineState the PSO is
 * the encoder's, the caller checks has_pipeline against desc->flags. */
static inline int gbpvg_icb_decode_render_slot(const struct gbpvg_icb_desc *d,
                                               const uint8_t *span, uint64_t span_len,
                                               uint32_t index, struct gbpvg_icb_render_cmd *out)
{
    const uint8_t *s;
    int r = gbpvg_icb_slot(d, span, span_len, index, &s);
    if (r)
        return r;
    const struct gbpvg_icb_layout *l = &d->layout;
    memset(out, 0, sizeof(*out));
    uint32_t type = gbpvg_icb_u32(s + l->command_type_off);
    if (type == 0)
        return GBPVG_ICB_EMPTY;
    out->type = type;
    uint32_t need;
    switch (type) {
    case GBPVG_ICB_CMD_DRAW:         need = 0x22; break;
    case GBPVG_ICB_CMD_DRAW_INDEXED: need = 0x38; break;
    case GBPVG_ICB_CMD_DRAW_PATCHES: need = 0x38; break;
    case GBPVG_ICB_CMD_DRAW_INDEXED_PATCHES:
    case GBPVG_ICB_CMD_MESH_THREADGROUPS:
    case GBPVG_ICB_CMD_MESH_THREADS:
        return (d->command_types & type) ? GBPVG_ICB_E_UNSUPPORTED : GBPVG_ICB_E_TYPE;
    default:
        return GBPVG_ICB_E_TYPE;
    }
    if (!(d->command_types & type))   /* a stale/garbage type the ICB was never created for */
        return GBPVG_ICB_E_TYPE;
    r = gbpvg_icb_read_pipeline(l, s, &out->pipeline_ref, &out->has_pipeline);
    if (r)
        return r;
    gbpvg_icb_read_binds(l, s, l->vertex_bind_off, d->max_vertex_binds, true, &out->vertex);
    gbpvg_icb_read_binds(l, s, l->fragment_bind_off, d->max_fragment_binds, false, &out->fragment);
    uint64_t a = l->command_args_off;
    if (!gbpvg_icb_fits(l, a, need))
        return GBPVG_ICB_E_ARGS;
    const uint8_t *p = s + a;
    out->primitive = gbpvg_icb_u16(p);
    if (type == GBPVG_ICB_CMD_DRAW) {
        /* u16 prim@0 u64 start@2 u64 count@0xa u64 instances@0x12 u64 baseInstance@0x1a */
        out->vertex_start   = gbpvg_icb_u64(p + 2);
        out->vertex_count   = gbpvg_icb_u64(p + 0xa);
        out->instance_count = gbpvg_icb_u64(p + 0x12);
        out->base_instance  = gbpvg_icb_u64(p + 0x1a);
    } else if (type == GBPVG_ICB_CMD_DRAW_INDEXED) {
        /* u16 prim@0 u16 indexType@2 u32 indexRef@4 u64 count@8 u64 va@0x10
         * u64 gpuva@0x18 u64 instances@0x20 u64 baseVertex@0x28 u64 baseInstance@0x30 */
        out->index_type       = gbpvg_icb_u16(p + 2);
        out->index_buffer_ref = gbpvg_icb_u32(p + 4);
        if (!out->index_buffer_ref)
            return GBPVG_ICB_E_ARGS;
        out->index_count      = gbpvg_icb_u64(p + 8);
        out->index_va         = gbpvg_icb_u64(p + 0x10);
        out->index_gpuva      = gbpvg_icb_u64(p + 0x18);
        out->instance_count   = gbpvg_icb_u64(p + 0x20);
        out->base_vertex      = (int64_t)gbpvg_icb_u64(p + 0x28);
        out->base_instance    = gbpvg_icb_u64(p + 0x30);
    } else { /* DRAW_PATCHES: u16 cps@0 u64 start@2 u64 count@0xa u32 idxRef@0x12
              * u64 va@0x16 u64 gpuva@0x1e u64 instances@0x26 u64 baseInstance@0x2e */
        out->patch_start      = gbpvg_icb_u64(p + 2);
        out->patch_count      = gbpvg_icb_u64(p + 0xa);
        out->patch_index_ref  = gbpvg_icb_u32(p + 0x12);
        out->patch_index_va   = gbpvg_icb_u64(p + 0x16);
        out->patch_index_gpuva = gbpvg_icb_u64(p + 0x1e);
        out->instance_count   = gbpvg_icb_u64(p + 0x26);
        out->base_instance    = gbpvg_icb_u64(p + 0x2e);
        if (l->tess_factor_off && gbpvg_icb_fits(l, l->tess_factor_off, GBPVG_ICB_TESS_LEN)) {
            const uint8_t *t = s + l->tess_factor_off;
            out->tess.ref = gbpvg_icb_u32(t);
            out->tess.va = gbpvg_icb_u64(t + 4);
            out->tess.instance_stride = gbpvg_icb_u64(t + 0x14);
        }
    }
    return GBPVG_ICB_OK;
}

/* Compute slot: concurrentDispatchThreadgroups (0x20) / ...Threads (0x40);
 * both write 3xu64 grid then 3xu64 threadsPerThreadgroup at command_args_off. */
static inline int gbpvg_icb_decode_compute_slot(const struct gbpvg_icb_desc *d,
                                                const uint8_t *span, uint64_t span_len,
                                                uint32_t index, struct gbpvg_icb_compute_cmd *out)
{
    const uint8_t *s;
    int r = gbpvg_icb_slot(d, span, span_len, index, &s);
    if (r)
        return r;
    const struct gbpvg_icb_layout *l = &d->layout;
    memset(out, 0, sizeof(*out));
    uint32_t type = gbpvg_icb_u32(s + l->command_type_off);
    if (type == 0)
        return GBPVG_ICB_EMPTY;
    if (type != GBPVG_ICB_CMD_DISPATCH_THREADGROUPS && type != GBPVG_ICB_CMD_DISPATCH_THREADS)
        return GBPVG_ICB_E_TYPE;
    if (!(d->command_types & type))
        return GBPVG_ICB_E_TYPE;
    out->type = type;
    uint64_t a = l->command_args_off;
    if (!gbpvg_icb_fits(l, a, 0x30))
        return GBPVG_ICB_E_ARGS;
    for (int i = 0; i < 3; i++) {
        out->grid[i] = gbpvg_icb_u64(s + a + 8u * i);
        out->tptg[i] = gbpvg_icb_u64(s + a + 24u + 8u * i);
    }
    r = gbpvg_icb_read_pipeline(l, s, &out->pipeline_ref, &out->has_pipeline);
    if (r)
        return r;
    gbpvg_icb_read_binds(l, s, l->kernel_bind_off, d->max_kernel_binds, true, &out->kernel);
    if (l->barrier_off && gbpvg_icb_fits(l, l->barrier_off, 4))
        out->barrier = gbpvg_icb_u32(s + l->barrier_off) != 0;
    uint32_t slots = gbpvg_icb_table_len(l->kernel_tg_off, l->command_args_off, GBPVG_ICB_TG_STRIDE);
    if (slots > GBPVG_ICB_MAX_TG)
        slots = GBPVG_ICB_MAX_TG;
    if (slots && l->kernel_tg_off) {
        for (uint32_t i = 0; i < slots; i++) {
            uint64_t off = (uint64_t)l->kernel_tg_off + (uint64_t)i * GBPVG_ICB_TG_STRIDE;
            if (!gbpvg_icb_fits(l, off, 8))
                break;
            uint64_t len = gbpvg_icb_u64(s + off);
            if (len) {
                out->tg[out->n_tg].index = i;
                out->tg[out->n_tg].length = len;
                out->n_tg++;
            }
        }
    }
    return GBPVG_ICB_OK;
}

/* ---- execute / maintenance records ------------------------------------- */

enum gbpvg_icb_exec_kind {
    GBPVG_ICB_EXEC_RANGE = 1,      /* executeCommandsInBuffer:withRange: */
    GBPVG_ICB_EXEC_INDIRECT,       /* executeCommandsInBuffer:indirectBuffer:offset: */
    GBPVG_ICB_EXEC_OPTIMIZE,       /* blit optimizeIndirectCommandBuffer (hint) */
    GBPVG_ICB_EXEC_RESET,          /* blit resetCommandsInBuffer */
};

struct gbpvg_icb_exec {
    enum gbpvg_icb_exec_kind kind;
    uint32_t opcode;
    uint32_t icb_ref;
    uint64_t range_location, range_length;     /* in COMMANDS, not bytes */
    uint32_t indirect_buffer_ref;              /* INDIRECT only */
    uint64_t indirect_buffer_offset;
};

/* `rec` is the whole record: opcode u32, length u32, payload. Range shape:
 * u32 icb@8, u64 location@12, u64 length@20 (28 B). Indirect shape: u32 icb@8,
 * u32 buffer@12, u64 offset@16 (24 B). */
static inline int gbpvg_icb_decode_exec(const uint8_t *rec, size_t len, struct gbpvg_icb_exec *out)
{
    if (len < 8)
        return GBPVG_ICB_E_SHORT;
    uint32_t op = gbpvg_icb_u32(rec), tl = gbpvg_icb_u32(rec + 4);
    uint32_t want;
    memset(out, 0, sizeof(*out));
    out->opcode = op;
    switch (op) {
    case GBPVG_ICB_OP_RENDER_EXEC_RANGE:
    case GBPVG_ICB_OP_COMPUTE_EXEC_RANGE:  out->kind = GBPVG_ICB_EXEC_RANGE; want = 28; break;
    case GBPVG_ICB_OP_RENDER_EXEC_INDIRECT:
    case GBPVG_ICB_OP_COMPUTE_EXEC_INDIRECT: out->kind = GBPVG_ICB_EXEC_INDIRECT; want = 24; break;
    case GBPVG_ICB_OP_BLIT_OPTIMIZE:       out->kind = GBPVG_ICB_EXEC_OPTIMIZE; want = 28; break;
    case GBPVG_ICB_OP_BLIT_RESET:          out->kind = GBPVG_ICB_EXEC_RESET; want = 28; break;
    default: return GBPVG_ICB_E_TAG;
    }
    if (tl != want)
        return GBPVG_ICB_E_LENGTH;
    if (len < want)
        return GBPVG_ICB_E_SHORT;
    out->icb_ref = gbpvg_icb_u32(rec + 8);
    if (out->kind == GBPVG_ICB_EXEC_INDIRECT) {
        out->indirect_buffer_ref = gbpvg_icb_u32(rec + 12);
        out->indirect_buffer_offset = gbpvg_icb_u64(rec + 16);
    } else {
        out->range_location = gbpvg_icb_u64(rec + 12);
        out->range_length = gbpvg_icb_u64(rec + 20);
    }
    return GBPVG_ICB_OK;
}

/* Clamp a command range to the ICB. Returns the number of commands to run
 * (0 when the range starts past the end); *first is the first index. */
static inline uint32_t gbpvg_icb_clamp_range(const struct gbpvg_icb_desc *d, uint64_t loc,
                                             uint64_t len, uint32_t *first)
{
    if (loc >= d->max_command_count)
        return 0;
    uint64_t left = d->max_command_count - loc;
    *first = (uint32_t)loc;
    return (uint32_t)(len < left ? len : left);
}

#endif /* GB_PVG_ICB_H */
