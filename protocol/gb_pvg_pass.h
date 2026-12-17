/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 *
 * Render-encoder state machine. Interprets the render records of one segment
 * (opcodes per protocol/gb_pvg_proto.md) into a normalized binding/pipeline
 * state and tells a backend, through struct gbpvg_exec_ops, when a pass begins,
 * when a draw happens and when the pass ends. Pure C, no Vulkan, no guest
 * memory access: unit-testable on captured streams.
 *
 * All counts, refs and offsets are as on the wire. Refs are per-task
 * object-list slots (see gb_pvg_exec.h).
 */
#ifndef GB_PVG_PASS_H
#define GB_PVG_PASS_H

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define GBPVG_PASS_MAX_BUF   31u
#define GBPVG_PASS_MAX_TEX   128u
#define GBPVG_PASS_MAX_SMP   16u
#define GBPVG_PASS_MAX_COLOR 8u

enum gbpvg_load_action { GBPVG_LOAD_DONTCARE = 0, GBPVG_LOAD_LOAD = 1, GBPVG_LOAD_CLEAR = 2 };
enum gbpvg_store_action { GBPVG_STORE_DONTCARE = 0, GBPVG_STORE_STORE = 1,
                          GBPVG_STORE_RESOLVE = 2, GBPVG_STORE_STORE_RESOLVE = 3 };

struct gbpvg_attachment {
    uint32_t tex_ref, resolve_ref;
    uint16_t level, slice, depth_plane;
    uint16_t load, store;
    double clear[4];            /* colour rgba; depth uses clear[0]; stencil clear[0] */
};

struct gbpvg_buf_bind { uint32_t ref; uint64_t offset; };

struct gbpvg_pass_state {
    /* from the 0x1a pass descriptor */
    struct gbpvg_attachment color[GBPVG_PASS_MAX_COLOR];
    struct gbpvg_attachment depth, stencil;
    uint64_t rt_layers, rt_width, rt_height;
    bool in_pass;

    /* current encoder state */
    uint32_t pipeline_ref, depth_stencil_ref;
    struct gbpvg_buf_bind vbuf[GBPVG_PASS_MAX_BUF], fbuf[GBPVG_PASS_MAX_BUF];
    uint32_t vtex[GBPVG_PASS_MAX_TEX], ftex[GBPVG_PASS_MAX_TEX];
    uint32_t vsmp[GBPVG_PASS_MAX_SMP], fsmp[GBPVG_PASS_MAX_SMP];
    bool has_viewport, has_scissor;
    double viewport[6];         /* originX, originY, width, height, znear, zfar */
    uint64_t scissor[4];        /* x, y, w, h */
    uint64_t cull_mode, winding, depth_clip, fill_mode;
    float depth_bias[3];        /* bias, slope scale, clamp */
    uint32_t stencil_ref[2];
    float blend_color[4];
    uint64_t visibility_offset, visibility_mode;
    uint32_t visibility_buf;    /* visibilityResultBuffer ref from the 0x1a descriptor (0 = none) */
};

enum gbpvg_prim { GBPVG_PRIM_POINT = 0, GBPVG_PRIM_LINE = 1, GBPVG_PRIM_LINE_STRIP = 2,
                  GBPVG_PRIM_TRIANGLE = 3, GBPVG_PRIM_TRIANGLE_STRIP = 4 };

struct gbpvg_draw {
    bool indexed;
    uint32_t prim;
    uint32_t index_type;        /* 0 = u16, 1 = u32 */
    uint32_t index_buf_ref;
    uint64_t first;             /* first vertex, or first index */
    uint64_t count;
    uint64_t instances;
    int64_t base_vertex;
    uint64_t base_instance;
    uint32_t indirect_ref;      /* draw arguments come from this buffer (0 = direct) */
    uint64_t indirect_off;
};

struct gbpvg_exec_ops {
    void (*begin_pass)(void *ctx, uint32_t task, const struct gbpvg_pass_state *st);
    void (*draw)(void *ctx, uint32_t task, const struct gbpvg_pass_state *st,
                 const struct gbpvg_draw *d);
    void (*end_pass)(void *ctx, uint32_t task, const struct gbpvg_pass_state *st);
    /* Resource coherence. `quad` is the 4-byte validity word of an EXEC_INDIRECT2
     * resource record (bytes: clear_host_valid, set_host_valid, clear_guest_valid,
     * set_guest_valid; 0x01000001 = the guest CPU wrote the resource). `retire`
     * fires for DELETE_RESOURCE/OBJECT, REPLACE_PHYSICAL and IOSURFACE backing
     * deletion: host copies of (task, ref) must be dropped. Both optional. */
    void (*resource_validity)(void *ctx, uint32_t task, uint32_t ref, uint32_t quad);
    void (*resource_retire)(void *ctx, uint32_t task, uint32_t ref);
    /* One blit-segment record (opcode, whole record incl. its 8-byte header). Optional. */
    void (*blit)(void *ctx, uint32_t task, uint32_t op, const uint8_t *rec, uint32_t rlen);
    /* One compute-segment record; op 0xffff marks the start of a new compute segment (encoder). Optional. */
    void (*compute)(void *ctx, uint32_t task, uint32_t op, const uint8_t *rec, uint32_t rlen);
    /* One command buffer (EXEC_INDIRECT2 packet) was fully executed. Optional. */
    void (*cmdbuf_done)(void *ctx, uint32_t task);
};

struct gbpvg_pass_counters {
    uint64_t passes, draws, indexed_draws, bad_records;
};

static inline uint16_t gbpvg_pass_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t gbpvg_pass_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t gbpvg_pass_u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline double gbpvg_pass_f64(const uint8_t *p) { double v; memcpy(&v, p, 8); return v; }
static inline float gbpvg_pass_f32(const uint8_t *p) { float v; memcpy(&v, p, 4); return v; }

static inline void gbpvg_pass_parse_attachment(const uint8_t *a, struct gbpvg_attachment *o)
{
    o->tex_ref = gbpvg_pass_u32(a);
    o->resolve_ref = gbpvg_pass_u32(a + 4);
    o->level = gbpvg_pass_u16(a + 8);
    o->slice = gbpvg_pass_u16(a + 10);
    o->depth_plane = gbpvg_pass_u16(a + 12);
    o->load = gbpvg_pass_u16(a + 20);
    o->store = gbpvg_pass_u16(a + 22);
}

/* Opcode 0x1a. `p` is the record payload (after the 8-byte record header). */
static inline bool gbpvg_pass_parse_descriptor(const uint8_t *p, uint32_t plen,
                                                 struct gbpvg_pass_state *st)
{
    uint32_t i;

    if (plen < 0x240 + 8) {
        return false;
    }
    gbpvg_pass_parse_attachment(p, &st->depth);
    st->depth.clear[0] = gbpvg_pass_f64(p + 0x1c);
    gbpvg_pass_parse_attachment(p + 0x28, &st->stencil);
    st->stencil.clear[0] = gbpvg_pass_u32(p + 0x1c + 0x28);
    for (i = 0; i < GBPVG_PASS_MAX_COLOR; i++) {
        const uint8_t *a = p + 0x4c + i * 60;
        uint32_t k;

        gbpvg_pass_parse_attachment(a, &st->color[i]);
        for (k = 0; k < 4; k++) {
            st->color[i].clear[k] = gbpvg_pass_f64(a + 0x1c + k * 8);
        }
    }
    st->visibility_buf = gbpvg_pass_u32(p + 0x22c);
    st->rt_layers = gbpvg_pass_u64(p + 0x230);
    st->rt_width = gbpvg_pass_u64(p + 0x238);
    st->rt_height = gbpvg_pass_u64(p + 0x240);
    return true;
}

static inline void gbpvg_pass_bind_buffers(struct gbpvg_buf_bind *tab, const uint8_t *p,
                                             uint32_t plen)
{
    uint32_t first, count, i;

    if (plen < 8) {
        return;
    }
    first = gbpvg_pass_u32(p);
    count = gbpvg_pass_u32(p + 4);
    for (i = 0; i < count && 8u + (i + 1) * 12u <= plen; i++) {
        if (first + i < GBPVG_PASS_MAX_BUF) {
            tab[first + i].ref = gbpvg_pass_u32(p + 8 + i * 12);
            tab[first + i].offset = gbpvg_pass_u64(p + 12 + i * 12);
        }
    }
}

static inline void gbpvg_pass_bind_refs(uint32_t *tab, uint32_t max, const uint8_t *p,
                                          uint32_t plen, uint32_t entry_len)
{
    uint32_t first, count, i;

    if (plen < 8) {
        return;
    }
    first = gbpvg_pass_u32(p);
    count = gbpvg_pass_u32(p + 4);
    for (i = 0; i < count && 8u + (i + 1) * entry_len <= plen; i++) {
        if (first + i < max) {
            tab[first + i] = gbpvg_pass_u32(p + 8 + i * entry_len);
        }
    }
}

static inline void gbpvg_pass_buffer_offset(struct gbpvg_buf_bind *tab, const uint8_t *p,
                                              uint32_t plen)
{
    uint32_t idx;

    if (plen < 12) {
        return;
    }
    idx = gbpvg_pass_u32(p);
    if (idx < GBPVG_PASS_MAX_BUF) {
        tab[idx].offset = gbpvg_pass_u64(p + 4);
    }
}

/* Decode a draw record. Returns false if `op` is not a drawable opcode we
 * understand (patch/indirect draws are decoded elsewhere or dropped). */
static inline bool gbpvg_pass_decode_draw(uint32_t op, const uint8_t *p, uint32_t plen,
                                            struct gbpvg_draw *d)
{
    memset(d, 0, sizeof(*d));
    d->instances = 1;
    switch (op) {
    case 0x01:
        if (plen < 8) return false;
        d->prim = gbpvg_pass_u32(p);
        d->first = gbpvg_pass_u16(p + 4);
        d->count = gbpvg_pass_u16(p + 6);
        return true;
    case 0x00:
        if (plen < 20) return false;
        d->prim = gbpvg_pass_u32(p);
        d->first = gbpvg_pass_u64(p + 4);
        d->count = gbpvg_pass_u64(p + 12);
        return true;
    case 0x03:
        if (plen < 8) return false;
        d->first = gbpvg_pass_u16(p);
        d->count = gbpvg_pass_u16(p + 2);
        d->instances = gbpvg_pass_u16(p + 4);
        d->prim = gbpvg_pass_u16(p + 6);
        return true;
    case 0x02:
        if (plen < 26) return false;
        d->first = gbpvg_pass_u64(p);
        d->count = gbpvg_pass_u64(p + 8);
        d->instances = gbpvg_pass_u64(p + 16);
        d->prim = gbpvg_pass_u16(p + 24);
        return true;
    case 0x05:
        if (plen < 10) return false;
        d->first = gbpvg_pass_u16(p);
        d->count = gbpvg_pass_u16(p + 2);
        d->instances = gbpvg_pass_u16(p + 4);
        d->base_instance = gbpvg_pass_u16(p + 6);
        d->prim = gbpvg_pass_u16(p + 8);
        return true;
    case 0x04:
        if (plen < 34) return false;
        d->first = gbpvg_pass_u64(p);
        d->count = gbpvg_pass_u64(p + 8);
        d->instances = gbpvg_pass_u64(p + 16);
        d->base_instance = gbpvg_pass_u64(p + 24);
        d->prim = gbpvg_pass_u16(p + 32);
        return true;
    case 0x07: case 0x09: case 0x0b: case 0x1d:      /* 0x1d: the same compact layout as 0x0b, emitted by newer drivers */
        if (plen < 12) return false;
        d->indexed = true;
        d->prim = gbpvg_pass_u16(p);
        d->index_type = gbpvg_pass_u16(p + 2);
        d->index_buf_ref = gbpvg_pass_u32(p + 4);
        if (op == 0x07) {
            d->count = gbpvg_pass_u16(p + 8);
            d->first = gbpvg_pass_u16(p + 10);
        } else if (op == 0x09) {
            if (plen < 14) return false;
            d->count = gbpvg_pass_u16(p + 8);
            d->first = gbpvg_pass_u16(p + 10);
            d->instances = gbpvg_pass_u16(p + 12);
        } else {
            if (plen < 20) return false;
            d->first = gbpvg_pass_u16(p + 8);        /* offset precedes count here */
            d->count = gbpvg_pass_u16(p + 10);
            d->instances = gbpvg_pass_u16(p + 12);
            d->base_vertex = (int16_t)gbpvg_pass_u16(p + 14);
            d->base_instance = gbpvg_pass_u16(p + 16);
        }
        return true;
    case 0x10:                                  /* drawPrimitives(indirectBuffer:) {offset u64, buffer u32, prim u16} */
        if (plen < 14) return false;
        d->indirect_off = gbpvg_pass_u64(p);
        d->indirect_ref = gbpvg_pass_u32(p + 8);
        d->prim = gbpvg_pass_u16(p + 12);
        return d->indirect_ref != 0;
    case 0x11:                                  /* drawIndexedPrimitives(indirectBuffer:) */
        if (plen < 28) return false;
        d->indexed = true;
        d->prim = gbpvg_pass_u16(p);
        d->index_type = gbpvg_pass_u16(p + 2);
        d->index_buf_ref = gbpvg_pass_u32(p + 4);
        d->indirect_ref = gbpvg_pass_u32(p + 8);
        d->first = gbpvg_pass_u64(p + 12);      /* index buffer offset, as for the direct indexed draws */
        d->indirect_off = gbpvg_pass_u64(p + 20);
        return d->indirect_ref != 0;
    case 0x06: case 0x08: case 0x0a:
        if (plen < 24) return false;
        d->indexed = true;
        d->prim = gbpvg_pass_u16(p);
        d->index_type = gbpvg_pass_u16(p + 2);
        d->index_buf_ref = gbpvg_pass_u32(p + 4);
        if (op == 0x06) {
            d->count = gbpvg_pass_u64(p + 8);
            d->first = gbpvg_pass_u64(p + 16);
        } else if (op == 0x08) {
            if (plen < 32) return false;
            d->count = gbpvg_pass_u64(p + 8);
            d->first = gbpvg_pass_u64(p + 16);
            d->instances = gbpvg_pass_u64(p + 24);
        } else {
            if (plen < 48) return false;
            d->first = gbpvg_pass_u64(p + 8);
            d->count = gbpvg_pass_u64(p + 16);
            d->instances = gbpvg_pass_u64(p + 24);
            d->base_vertex = (int64_t)gbpvg_pass_u64(p + 32);
            d->base_instance = gbpvg_pass_u64(p + 40);
        }
        return true;
    default:
        return false;
    }
}

/* Feed one render-encoder record. `rec` points at the record header (opcode,
 * length); returns true if it was consumed as part of the state machine. */
static inline bool gbpvg_pass_record(void *ctx, const struct gbpvg_exec_ops *ops, uint32_t task,
                                       struct gbpvg_pass_state *st, struct gbpvg_pass_counters *ct,
                                       uint32_t op, const uint8_t *rec, uint32_t rlen)
{
    const uint8_t *p = rec + 8;
    uint32_t plen = rlen - 8;
    struct gbpvg_draw d;

    switch (op) {
    case 0x1a:
        if (st->in_pass && ops && ops->end_pass) {
            ops->end_pass(ctx, task, st);
        }
        memset(st, 0, sizeof(*st));
        if (!gbpvg_pass_parse_descriptor(p, plen, st)) {
            ct->bad_records++;
            return true;
        }
        st->in_pass = true;
        ct->passes++;
        if (ops && ops->begin_pass) {
            ops->begin_pass(ctx, task, st);
        }
        return true;
    case 0x74: if (plen >= 4) st->pipeline_ref = gbpvg_pass_u32(p); return true;
    case 0x68: if (plen >= 4) st->depth_stencil_ref = gbpvg_pass_u32(p); return true;
    case 0x7d: gbpvg_pass_bind_buffers(st->vbuf, p, plen); return true;
    case 0x6e: gbpvg_pass_bind_buffers(st->fbuf, p, plen); return true;
    case 0x7e: gbpvg_pass_buffer_offset(st->vbuf, p, plen); return true;
    case 0x6f: gbpvg_pass_buffer_offset(st->fbuf, p, plen); return true;
    case 0x81: gbpvg_pass_bind_refs(st->vtex, GBPVG_PASS_MAX_TEX, p, plen, 4); return true;
    case 0x72: gbpvg_pass_bind_refs(st->ftex, GBPVG_PASS_MAX_TEX, p, plen, 4); return true;
    case 0x7f: gbpvg_pass_bind_refs(st->vsmp, GBPVG_PASS_MAX_SMP, p, plen, 4); return true;
    case 0x70: gbpvg_pass_bind_refs(st->fsmp, GBPVG_PASS_MAX_SMP, p, plen, 4); return true;
    case 0x80: gbpvg_pass_bind_refs(st->vsmp, GBPVG_PASS_MAX_SMP, p, plen, 12); return true;
    case 0x71: gbpvg_pass_bind_refs(st->fsmp, GBPVG_PASS_MAX_SMP, p, plen, 12); return true;
    case 0x82:
        if (plen >= 48) {
            uint32_t i;

            for (i = 0; i < 6; i++) st->viewport[i] = gbpvg_pass_f64(p + i * 8);
            st->has_viewport = true;
        }
        return true;
    case 0x75:
        if (plen >= 32) {
            uint32_t i;

            for (i = 0; i < 4; i++) st->scissor[i] = gbpvg_pass_u64(p + i * 8);
            st->has_scissor = true;
        }
        return true;
    case 0x6b: if (plen >= 8) st->cull_mode = gbpvg_pass_u64(p); return true;
    case 0x73: if (plen >= 8) st->winding = gbpvg_pass_u64(p); return true;
    case 0x6d: if (plen >= 8) st->depth_clip = gbpvg_pass_u64(p); return true;
    case 0x7c: if (plen >= 8) st->fill_mode = gbpvg_pass_u64(p); return true;
    case 0x77:
        if (plen >= 8) {
            st->stencil_ref[0] = gbpvg_pass_u32(p);
            st->stencil_ref[1] = gbpvg_pass_u32(p + 4);
        }
        return true;
    case 0x6c:
        if (plen >= 12) {
            st->depth_bias[0] = gbpvg_pass_f32(p);
            st->depth_bias[1] = gbpvg_pass_f32(p + 4);
            st->depth_bias[2] = gbpvg_pass_f32(p + 8);
        }
        return true;
    case 0x65:
        if (plen >= 16) {
            uint32_t i;

            for (i = 0; i < 4; i++) st->blend_color[i] = gbpvg_pass_f32(p + i * 4);
        }
        return true;
    case 0x84:
        if (plen >= 16) {
            st->visibility_offset = gbpvg_pass_u64(p);
            st->visibility_mode = gbpvg_pass_u64(p + 8);
        }
        return true;
    default:
        break;
    }
    if (gbpvg_pass_decode_draw(op, p, plen, &d)) {
        ct->draws++;
        ct->indexed_draws += d.indexed ? 1 : 0;
        if (st->in_pass && ops && ops->draw) {
            ops->draw(ctx, task, st, &d);
        }
        return true;
    }
    return false;
}

static inline void gbpvg_pass_finish(void *ctx, const struct gbpvg_exec_ops *ops, uint32_t task,
                                       struct gbpvg_pass_state *st)
{
    if (st->in_pass && ops && ops->end_pass) {
        ops->end_pass(ctx, task, st);
    }
    st->in_pass = false;
}

#endif /* GB_PVG_PASS_H */
