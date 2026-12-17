/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 *
 * Unit tests for protocol/gb_pvg_icb.h. Fixtures are built here from the byte
 * layouts documented in reims-vgpu (paths relative to sources/reims-vgpu/crates/):
 *   create record + flags   reims-vgpu-wire/src/ops/icb.rs:1-175
 *   layout builders         reims-vgpu/src/runtime/decode/resource/mod.rs:5111-5300
 *   slot packing            reims-vgpu/src/runtime/icb/mod.rs:475-790
 *   execute records         reims-vgpu-wire/src/ops/render.rs:1389-1435
 * They are synthetic: no capture from a real gb-pvg boot exists yet.
 * Built with ASan+UBSan by `make check`.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "../protocol/gb_pvg_icb.h"

static int failures;
#define CHECK(c, what) do { \
    if (!(c)) { printf("FAIL: %s (%s:%d)\n", what, __FILE__, __LINE__); failures++; } \
    else printf("PASS: %s\n", what); } while (0)

static void p16(uint8_t *b, uint16_t v) { memcpy(b, &v, 2); }
static void p32(uint8_t *b, uint32_t v) { memcpy(b, &v, 4); }
static void p64(uint8_t *b, uint64_t v) { memcpy(b, &v, 8); }

/* ---- fixture: create record ------------------------------------------- */
static void put_layout(uint8_t *b, const struct gbpvg_icb_layout *l)
{
    p16(b + 0, l->command_type_off); p16(b + 2, l->barrier_off);
    p16(b + 4, l->kernel_dispatch_args_off); p16(b + 6, l->tess_factor_off);
    p32(b + 0x08, l->pipeline_state_off); p32(b + 0x0c, l->vertex_bind_off);
    p32(b + 0x10, l->fragment_bind_off); p32(b + 0x14, l->object_bind_off);
    p32(b + 0x18, l->mesh_bind_off); p32(b + 0x1c, l->kernel_bind_off);
    p32(b + 0x20, l->attr_stride_off); p32(b + 0x24, l->object_tg_off);
    p32(b + 0x28, l->kernel_tg_off); p32(b + 0x2c, l->command_args_off);
    p32(b + 0x30, l->command_size);
}

/* Mirror of reims render_icb_layout (resource/mod.rs:5124-5190). */
static struct gbpvg_icb_layout render_layout(unsigned maxv, unsigned maxf, unsigned types)
{
    struct gbpvg_icb_layout l = {0};
    uint32_t vb = 0x64, fb = vb + maxv * 0x14, after = fb + maxf * 0x14;
    uint32_t stride = after, otg = stride + maxv * 8;
    uint32_t args = 0x24;
    if (types & GBPVG_ICB_CMD_DRAW_INDEXED) args = args > 0x38 ? args : 0x38;
    if (types & GBPVG_ICB_CMD_DRAW_PATCHES) args = args > 0x38 ? args : 0x38;
    l.command_type_off = 0; l.barrier_off = 4; l.kernel_dispatch_args_off = 8;
    l.tess_factor_off = 0x40;
    l.pipeline_state_off = 0x60; l.vertex_bind_off = vb; l.fragment_bind_off = fb;
    l.object_bind_off = l.mesh_bind_off = l.kernel_bind_off = after;
    l.attr_stride_off = stride; l.object_tg_off = otg; l.kernel_tg_off = otg;
    l.command_args_off = otg; l.command_size = otg + args;
    return l;
}

/* Mirror of reims compute_icb_layout (resource/mod.rs:5270-5300). */
static struct gbpvg_icb_layout compute_layout(unsigned maxk, unsigned maxtg)
{
    struct gbpvg_icb_layout l = {0};
    uint32_t kb = 0x64, after = kb + maxk * 0x14, stride = after;
    uint32_t tg = stride + maxk * 8, args = tg + maxtg * 8;
    l.command_type_off = 0; l.barrier_off = 4; l.kernel_dispatch_args_off = 8;
    l.tess_factor_off = 0x40; l.pipeline_state_off = 0x60;
    l.vertex_bind_off = l.fragment_bind_off = l.object_bind_off = l.mesh_bind_off = kb;
    l.kernel_bind_off = kb; l.attr_stride_off = stride;
    l.object_tg_off = args; l.kernel_tg_off = tg; l.command_args_off = args;
    l.command_size = args + 0x30;
    return l;
}

static void make_create(uint8_t rec[88], uint32_t types, unsigned maxv, unsigned maxf,
                        unsigned maxk, const struct gbpvg_icb_layout *l, uint32_t count,
                        uint16_t flags)
{
    memset(rec, 0, 88);
    p32(rec, 0x36); p32(rec + 4, 88);
    uint8_t *p = rec + 8;
    p32(p, types); p[4] = maxv; p[5] = maxf; p[6] = maxk;
    p[9] = 31; p[11] = 1; p[12] = 1;
    p16(p + 14, flags);
    put_layout(p + 20, l);
    p32(p + 72, count); p16(p + 76, 32);
}

static int make_desc(struct gbpvg_icb_desc *d, uint32_t types, unsigned maxv, unsigned maxf,
                     unsigned maxk, struct gbpvg_icb_layout l, uint32_t count)
{
    uint8_t rec[88];
    make_create(rec, types, maxv, maxf, maxk, &l, count, 0x7ff0);
    return gbpvg_icb_decode_create(rec, 88, d);
}

/* ---- tests -------------------------------------------------------------- */
static void test_create(void)
{
    struct gbpvg_icb_layout l = render_layout(2, 1, 0x3);
    uint8_t rec[88];
    make_create(rec, 0x3, 2, 1, 0, &l, 16, 0x7ff0 | GBPVG_ICB_F_NEVER_WRITTEN);
    struct gbpvg_icb_desc d;
    CHECK(gbpvg_icb_decode_create(rec, 88, &d) == 0, "create decodes");
    CHECK(d.command_types == 3 && d.max_vertex_binds == 2 && d.max_fragment_binds == 1, "create counts");
    CHECK(d.max_command_count == 16 && d.options == 32, "create count/options");
    CHECK(d.flags == 0x7ff0, "flag bit 15 (never written) masked");
    CHECK(d.layout.command_size == l.command_size && d.layout.command_args_off == l.command_args_off &&
          d.layout.pipeline_state_off == 0x60 && d.layout.tess_factor_off == 0x40, "layout fields in order");
    CHECK((d.flags & GBPVG_ICB_F_INHERIT_CULL_MODE) && !(d.flags & GBPVG_ICB_F_INHERIT_PIPELINE), "flag helpers");

    /* bytes the serializer never writes (+0x0d payload, +0x4e/0x4f, u32 at +16) must not matter */
    struct gbpvg_icb_desc a, b;
    uint8_t r1[88], r2[88];
    memcpy(r1, rec, 88); memcpy(r2, rec, 88);
    memset(r1 + 8 + 13, 0x00, 1); memset(r1 + 8 + 78, 0x00, 2);
    memset(r2 + 8 + 13, 0xff, 1); memset(r2 + 8 + 78, 0xff, 2);
    CHECK(gbpvg_icb_decode_create(r1, 88, &a) == 0 && gbpvg_icb_decode_create(r2, 88, &b) == 0 &&
          memcmp(&a, &b, sizeof a) == 0, "never-written bytes are not read");

    /* traps: declared length != held bytes */
    CHECK(gbpvg_icb_decode_create(rec, 87, &d) == GBPVG_ICB_E_SHORT, "buffer shorter than declared 88");
    p32(r1, 0x37);
    CHECK(gbpvg_icb_decode_create(r1, 88, &d) == GBPVG_ICB_E_TAG, "wrong tag");
    memcpy(r1, rec, 88); p32(r1 + 4, 96);
    CHECK(gbpvg_icb_decode_create(r1, 96, &d) == GBPVG_ICB_E_LENGTH, "length field must be 88");
    memcpy(r1, rec, 88); r1[8 + 4] = 32;
    CHECK(gbpvg_icb_decode_create(r1, 88, &d) == GBPVG_ICB_E_BINDS, "bind count above 31");
    memcpy(r1, rec, 88); p32(r1 + 8 + 20 + 0x30, 0);
    CHECK(gbpvg_icb_decode_create(r1, 88, &d) == GBPVG_ICB_E_LAYOUT, "command_size 0");
    memcpy(r1, rec, 88); p32(r1 + 8 + 20 + 0x30, 0xffffffffu);
    CHECK(gbpvg_icb_decode_create(r1, 88, &d) == GBPVG_ICB_E_LAYOUT, "command_size huge");
    memcpy(r1, rec, 88); p32(r1 + 8 + 72, 0xffffffffu);
    CHECK(gbpvg_icb_decode_create(r1, 88, &d) == GBPVG_ICB_E_COUNT, "max_command_count absurd");
    memcpy(r1, rec, 88); p32(r1 + 8 + 20 + 0x2c, l.command_size + 1);
    CHECK(gbpvg_icb_decode_create(r1, 88, &d) == GBPVG_ICB_E_LAYOUT, "args offset past command_size");
}

static void bind(uint8_t *slot, uint32_t off, uint32_t ref, uint64_t va, uint64_t gpuva)
{
    p32(slot + off, ref); p64(slot + off + 4, va); p64(slot + off + 12, gpuva);
}

static void test_render(void)
{
    struct gbpvg_icb_layout l = render_layout(2, 1, 0x3);
    struct gbpvg_icb_desc d;
    CHECK(make_desc(&d, 0x3, 2, 1, 0, l, 4) == 0, "render desc");
    uint32_t sz = l.command_size;
    uint8_t *span = calloc(4, sz);
    struct gbpvg_icb_render_cmd c;

    CHECK(gbpvg_icb_decode_render_slot(&d, span, 4 * sz, 0, &c) == GBPVG_ICB_EMPTY, "all-zero slot is empty");

    /* slot 1: DRAW  (icb/mod.rs:742-757) */
    uint8_t *s = span + sz;
    p32(s + l.command_type_off, 1);
    p32(s + l.pipeline_state_off, 77);
    bind(s, l.vertex_bind_off, 11, 0x10000100, 0xAAAA0100);
    bind(s, l.vertex_bind_off + 0x14, 0, 0, 0);            /* unset: skipped */
    bind(s, l.fragment_bind_off, 12, 0x20000000, 0xBBBB0000);
    p64(s + l.attr_stride_off, 48);                         /* attr stride for vertex index 0 */
    uint8_t *a = s + l.command_args_off;
    p16(a, 3); p64(a + 2, 5); p64(a + 0xa, 36); p64(a + 0x12, 2); p64(a + 0x1a, 9);
    int r = gbpvg_icb_decode_render_slot(&d, span, 4 * sz, 1, &c);
    CHECK(r == 0 && c.type == 1 && c.has_pipeline && c.pipeline_ref == 77, "draw type/pipeline");
    CHECK(c.primitive == 3 && c.vertex_start == 5 && c.vertex_count == 36 &&
          c.instance_count == 2 && c.base_instance == 9, "draw args");
    CHECK(c.vertex.n == 1 && c.vertex.b[0].index == 0 && c.vertex.b[0].ref == 11 &&
          c.vertex.b[0].va == 0x10000100 && c.vertex.b[0].gpuva == 0xAAAA0100 &&
          c.vertex.b[0].has_attr_stride && c.vertex.b[0].attr_stride == 48, "vertex bind + stride");
    CHECK(c.fragment.n == 1 && c.fragment.b[0].ref == 12 && !c.fragment.b[0].has_attr_stride, "fragment bind");
    uint64_t off;
    CHECK(gbpvg_icb_bind_offset(c.vertex.b[0].va, 0x10000000, 0x1000, &off) && off == 0x100, "bind offset from va");
    CHECK(!gbpvg_icb_bind_offset(c.vertex.b[0].va, 0x10001000, 0x1000, &off), "va below buffer rejected");

    /* slot 2: DRAW_INDEXED, negative base vertex (icb/mod.rs:759-785) */
    s = span + 2 * sz;
    p32(s + l.command_type_off, 2);
    p32(s + l.pipeline_state_off, 78);
    a = s + l.command_args_off;
    p16(a, 3); p16(a + 2, 1); p32(a + 4, 55); p64(a + 8, 300); p64(a + 0x10, 0x30000040);
    p64(a + 0x18, 0xCCCC0040); p64(a + 0x20, 4); p64(a + 0x28, (uint64_t)(int64_t)-7); p64(a + 0x30, 2);
    r = gbpvg_icb_decode_render_slot(&d, span, 4 * sz, 2, &c);
    CHECK(r == 0 && c.index_type == 1 && c.index_buffer_ref == 55 && c.index_count == 300 &&
          c.index_va == 0x30000040 && c.index_gpuva == 0xCCCC0040 && c.instance_count == 4 &&
          c.base_vertex == -7 && c.base_instance == 2, "drawIndexed args");
    p32(a + 4, 0);
    CHECK(gbpvg_icb_decode_render_slot(&d, span, 4 * sz, 2, &c) == GBPVG_ICB_E_ARGS, "indexed with ref 0");
    p32(a + 4, 55);

    /* inherit pipeline: pipeline word 0 is accepted, has_pipeline false */
    p32(s + l.pipeline_state_off, 0);
    r = gbpvg_icb_decode_render_slot(&d, span, 4 * sz, 2, &c);
    CHECK(r == 0 && !c.has_pipeline, "zero pipeline ref = inherit, not an error");

    /* type the ICB was never created for (stale ring bytes) */
    p32(span + 3 * sz + l.command_type_off, 4);
    CHECK(gbpvg_icb_decode_render_slot(&d, span, 4 * sz, 3, &c) == GBPVG_ICB_E_TYPE, "type not in command_types");
    p32(span + 3 * sz + l.command_type_off, 0x55);
    CHECK(gbpvg_icb_decode_render_slot(&d, span, 4 * sz, 3, &c) == GBPVG_ICB_E_TYPE, "unknown type");
    p32(span + 3 * sz + l.command_type_off, 0x20);
    CHECK(gbpvg_icb_decode_render_slot(&d, span, 4 * sz, 3, &c) == GBPVG_ICB_E_TYPE, "dispatch type in render slot");

    /* TRAP: declared extent vs written extent */
    CHECK(gbpvg_icb_decode_render_slot(&d, span, 3 * sz + sz / 2, 3, &c) == GBPVG_ICB_E_SPAN,
          "span ends mid-slot: refuse");
    CHECK(gbpvg_icb_decode_render_slot(&d, span, 4 * sz, 4, &c) == GBPVG_ICB_E_INDEX, "index == max_command_count");
    CHECK(gbpvg_icb_decode_render_slot(&d, span, 4 * sz, 0xffffffffu, &c) == GBPVG_ICB_E_INDEX, "index huge");
    CHECK(gbpvg_icb_decode_render_slot(&d, span, 0, 0, &c) == GBPVG_ICB_E_SPAN, "empty span");
    CHECK(gbpvg_icb_decode_render_slot(&d, NULL, 0, 0, &c) == GBPVG_ICB_E_LAYOUT, "null span");

    /* TRAP: descriptor says 31 vertex binds but the slot only holds 2: table is cut, not overread */
    struct gbpvg_icb_desc d2 = d;
    d2.max_vertex_binds = 31;
    p32(span + sz + l.command_type_off, 1);
    r = gbpvg_icb_decode_render_slot(&d2, span, 4 * sz, 1, &c);
    CHECK(r == 0 && c.vertex.cut, "declared bind count past slot end: cut, no overread");

    /* TRAP: arg block past command_size (inconsistent layout) */
    struct gbpvg_icb_desc d3 = d;
    d3.layout.command_args_off = d3.layout.command_size - 0x10;
    CHECK(gbpvg_icb_decode_render_slot(&d3, span, 4 * sz, 1, &c) == GBPVG_ICB_E_ARGS, "args extend past slot");

    /* neighbours never leak into a slot: poison slot 2 and 0, slot 1 decodes the same */
    struct gbpvg_icb_render_cmd c1, c1b;
    gbpvg_icb_decode_render_slot(&d, span, 4 * sz, 1, &c1);
    memset(span, 0xa5, sz); memset(span + 2 * sz, 0xa5, sz);
    gbpvg_icb_decode_render_slot(&d, span, 4 * sz, 1, &c1b);
    CHECK(memcmp(&c1, &c1b, sizeof c1) == 0, "slot decode independent of neighbours");

    /* patches + tessellation factor; indexed patches / mesh unsupported */
    struct gbpvg_icb_layout lp = render_layout(1, 0, GBPVG_ICB_CMD_DRAW_PATCHES);
    struct gbpvg_icb_desc dp;
    CHECK(make_desc(&dp, 0x4 | 0x8 | 0x80, 1, 0, 0, lp, 1) == 0, "patch desc");
    uint8_t *ps = calloc(1, lp.command_size);
    p32(ps + lp.command_type_off, 4);
    p32(ps + lp.pipeline_state_off, 9);
    uint8_t *pa = ps + lp.command_args_off;
    p16(pa, 3); p64(pa + 2, 1); p64(pa + 0xa, 8); p32(pa + 0x12, 66); p64(pa + 0x16, 0x1000);
    p64(pa + 0x1e, 0x2000); p64(pa + 0x26, 3); p64(pa + 0x2e, 4);
    p32(ps + lp.tess_factor_off, 88); p64(ps + lp.tess_factor_off + 4, 0x4000);
    p64(ps + lp.tess_factor_off + 0x14, 16);
    r = gbpvg_icb_decode_render_slot(&dp, ps, lp.command_size, 0, &c);
    CHECK(r == 0 && c.primitive == 3 && c.patch_count == 8 && c.patch_index_ref == 66 &&
          c.instance_count == 3 && c.base_instance == 4 && c.tess.ref == 88 &&
          c.tess.va == 0x4000 && c.tess.instance_stride == 16, "drawPatches + tess factor");
    p32(ps + lp.command_type_off, 8);
    CHECK(gbpvg_icb_decode_render_slot(&dp, ps, lp.command_size, 0, &c) == GBPVG_ICB_E_UNSUPPORTED, "indexedPatches unsupported");
    p32(ps + lp.command_type_off, 0x100);
    CHECK(gbpvg_icb_decode_render_slot(&dp, ps, lp.command_size, 0, &c) == GBPVG_ICB_E_TYPE, "mesh not created: type error");
    free(ps);
    free(span);
}

static void test_compute(void)
{
    struct gbpvg_icb_layout l = compute_layout(2, 1);
    struct gbpvg_icb_desc d;
    CHECK(make_desc(&d, 0x20 | 0x40, 0, 0, 2, l, 3) == 0, "compute desc");
    uint32_t sz = l.command_size;
    uint8_t *span = calloc(3, sz);
    struct gbpvg_icb_compute_cmd c;
    CHECK(gbpvg_icb_decode_compute_slot(&d, span, 3 * sz, 0, &c) == GBPVG_ICB_EMPTY, "compute empty");

    uint8_t *s = span + sz;  /* concurrentDispatchThreads (icb/mod.rs:497-511) */
    p32(s + l.command_type_off, 0x40);
    p32(s + l.pipeline_state_off, 31);
    bind(s, l.kernel_bind_off, 5, 0x5000, 0x9000);
    bind(s, l.kernel_bind_off + 0x14, 6, 0x6000, 0x9100);
    p64(s + l.attr_stride_off + 8, 16);
    p32(s + l.barrier_off, 1);
    p64(s + l.kernel_tg_off, 2048);
    uint8_t *a = s + l.command_args_off;
    p64(a, 1000); p64(a + 8, 2); p64(a + 16, 1); p64(a + 24, 64); p64(a + 32, 1); p64(a + 40, 1);
    int r = gbpvg_icb_decode_compute_slot(&d, span, 3 * sz, 1, &c);
    CHECK(r == 0 && c.type == 0x40 && c.pipeline_ref == 31 && c.has_pipeline, "compute type/pipeline");
    CHECK(c.grid[0] == 1000 && c.grid[1] == 2 && c.tptg[0] == 64 && c.tptg[2] == 1, "dispatch args");
    CHECK(c.kernel.n == 2 && c.kernel.b[1].ref == 6 && c.kernel.b[1].has_attr_stride &&
          c.kernel.b[1].attr_stride == 16 && !c.kernel.b[0].has_attr_stride, "kernel binds");
    CHECK(c.barrier && c.n_tg == 1 && c.tg[0].index == 0 && c.tg[0].length == 2048, "barrier + threadgroup memory");

    p32(s + l.command_type_off, 0x20);
    CHECK(gbpvg_icb_decode_compute_slot(&d, span, 3 * sz, 1, &c) == 0 && c.type == 0x20, "threadgroups form");
    p32(s + l.command_type_off, 1);
    CHECK(gbpvg_icb_decode_compute_slot(&d, span, 3 * sz, 1, &c) == GBPVG_ICB_E_TYPE, "draw type in compute slot");
    CHECK(gbpvg_icb_decode_compute_slot(&d, span, 2 * sz + 5, 2, &c) == GBPVG_ICB_E_SPAN, "compute span short");
    free(span);
}

static void test_exec(void)
{
    uint8_t r[28] = {0};
    struct gbpvg_icb_exec e;
    p32(r, 0x15); p32(r + 4, 28); p32(r + 8, 7171); p64(r + 12, 0x1100); p64(r + 20, 0x2200);
    CHECK(gbpvg_icb_decode_exec(r, 28, &e) == 0 && e.kind == GBPVG_ICB_EXEC_RANGE &&
          e.icb_ref == 7171 && e.range_location == 0x1100 && e.range_length == 0x2200, "render range 0x15");
    p32(r, 0xe4);
    CHECK(gbpvg_icb_decode_exec(r, 28, &e) == 0 && e.kind == GBPVG_ICB_EXEC_RANGE, "compute range 0xe4");
    p32(r, 0x138);
    CHECK(gbpvg_icb_decode_exec(r, 28, &e) == 0 && e.kind == GBPVG_ICB_EXEC_OPTIMIZE, "optimize 0x138");
    p32(r, 0x139);
    CHECK(gbpvg_icb_decode_exec(r, 28, &e) == 0 && e.kind == GBPVG_ICB_EXEC_RESET, "reset 0x139");

    uint8_t i[24] = {0};
    p32(i, 0x14); p32(i + 4, 24); p32(i + 8, 7171); p32(i + 12, 5151); p64(i + 16, 0x1111);
    CHECK(gbpvg_icb_decode_exec(i, 24, &e) == 0 && e.kind == GBPVG_ICB_EXEC_INDIRECT &&
          e.icb_ref == 7171 && e.indirect_buffer_ref == 5151 && e.indirect_buffer_offset == 0x1111,
          "render indirect 0x14");
    p32(i, 0xe5);
    CHECK(gbpvg_icb_decode_exec(i, 24, &e) == 0 && e.kind == GBPVG_ICB_EXEC_INDIRECT, "compute indirect 0xe5");

    /* TRAPS: declared length vs held bytes vs shape */
    CHECK(gbpvg_icb_decode_exec(r, 20, &e) == GBPVG_ICB_E_LENGTH || gbpvg_icb_decode_exec(r, 20, &e) == GBPVG_ICB_E_SHORT,
          "range record cut short");
    p32(r, 0x15);
    CHECK(gbpvg_icb_decode_exec(r, 27, &e) == GBPVG_ICB_E_SHORT, "27 bytes held, 28 declared");
    p32(r + 4, 24);
    CHECK(gbpvg_icb_decode_exec(r, 28, &e) == GBPVG_ICB_E_LENGTH, "range with indirect length");
    CHECK(gbpvg_icb_decode_exec(r, 4, &e) == GBPVG_ICB_E_SHORT, "no header");
    p32(r, 0x16);
    CHECK(gbpvg_icb_decode_exec(r, 28, &e) == GBPVG_ICB_E_TAG, "not an ICB opcode");

    struct gbpvg_icb_desc d;
    make_desc(&d, 1, 1, 0, 0, render_layout(1, 0, 1), 10);
    uint32_t first = 99;
    CHECK(gbpvg_icb_clamp_range(&d, 8, 100, &first) == 2 && first == 8, "range clamped to max_command_count");
    CHECK(gbpvg_icb_clamp_range(&d, 10, 1, &first) == 0, "range past end is empty");
    CHECK(gbpvg_icb_clamp_range(&d, UINT64_MAX, UINT64_MAX, &first) == 0, "huge range start");
    CHECK(gbpvg_icb_clamp_range(&d, 0, UINT64_MAX, &first) == 10, "huge length clamped");
}

/* xorshift */
static uint64_t rs = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 16); }

static void test_fuzz(void)
{
    uint8_t buf[512];
    unsigned ok = 0, iters = 200000;
    for (unsigned it = 0; it < iters; it++) {
        size_t n = rnd() % sizeof buf;
        for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)rnd();
        struct gbpvg_icb_desc d; struct gbpvg_icb_exec e;
        struct gbpvg_icb_render_cmd rc; struct gbpvg_icb_compute_cmd cc;
        if (n >= 8 && (rnd() & 1)) { p32(buf, 0x36); p32(buf + 4, 88); }
        if (gbpvg_icb_decode_create(buf, n, &d) == 0) {
            ok++;
            /* the descriptor is valid: decode random slot bytes with it */
            uint8_t span[1024];
            uint64_t sl = rnd() % (sizeof span + 1);
            for (uint64_t i = 0; i < sl; i++) span[i] = (uint8_t)rnd();
            uint32_t idx = rnd() % (d.max_command_count + 2);
            /* heap copy of exactly sl bytes so ASan sees any overread */
            uint8_t *h = malloc(sl ? sl : 1);
            memcpy(h, span, sl);
            gbpvg_icb_decode_render_slot(&d, h, sl, idx, &rc);
            gbpvg_icb_decode_compute_slot(&d, h, sl, idx, &cc);
            free(h);
        }
        if (n >= 8 && (rnd() & 1)) { static const uint32_t ops[] = {0x14,0x15,0xe4,0xe5,0x138,0x139};
            p32(buf, ops[rnd() % 6]); p32(buf + 4, (rnd() & 1) ? 28 : 24); }
        uint8_t *he = malloc(n ? n : 1); memcpy(he, buf, n);
        gbpvg_icb_decode_exec(he, n, &e);
        free(he);
    }
    /* mutate a valid create record: flip a few bytes, then decode slots with whatever survives */
    for (unsigned it = 0; it < 50000; it++) {
        uint8_t rec[88];
        struct gbpvg_icb_layout l = render_layout(2, 1, 3);
        make_create(rec, 3, 2, 1, 0, &l, 8, 0x7ff0);
        for (unsigned k = rnd() % 4; k; k--) rec[rnd() % 88] = (uint8_t)rnd();
        struct gbpvg_icb_desc d;
        if (gbpvg_icb_decode_create(rec, 88, &d) == 0) {
            ok++;
            uint64_t total = (uint64_t)d.max_command_count * d.layout.command_size;
            uint8_t *h = malloc(total ? total : 1);
            for (uint64_t i = 0; i < total; i++) h[i] = (uint8_t)rnd();
            for (uint32_t k = 0; k < d.max_command_count; k++) {
                struct gbpvg_icb_render_cmd rc; struct gbpvg_icb_compute_cmd cc;
                gbpvg_icb_decode_render_slot(&d, h, total, k, &rc);
                gbpvg_icb_decode_compute_slot(&d, h, total, k, &cc);
            }
            free(h);
        }
    }
    /* structured: valid layout + random command bytes, slot sized exactly */
    for (unsigned it = 0; it < 20000; it++) {
        struct gbpvg_icb_desc d;
        struct gbpvg_icb_layout l = (rnd() & 1) ? render_layout(rnd() % 32, rnd() % 32, rnd() & 0xf)
                                                : compute_layout(rnd() % 32, rnd() % 32);
        if (make_desc(&d, rnd() & 0x1ff, 31, 31, 31, l, 1 + rnd() % 4) != 0)
            continue;
        d.layout.command_size = l.command_size;
        uint64_t total = (uint64_t)d.max_command_count * l.command_size;
        uint8_t *h = malloc(total);
        for (uint64_t i = 0; i < total; i++) h[i] = (uint8_t)rnd();
        /* make the type word plausible half of the time */
        static const uint32_t ty[] = {1, 2, 4, 8, 0x20, 0x40};
        for (uint32_t k = 0; k < d.max_command_count; k++)
            if (rnd() & 1) p32(h + (uint64_t)k * l.command_size + l.command_type_off, ty[rnd() % 6]);
        for (uint32_t k = 0; k < d.max_command_count; k++) {
            struct gbpvg_icb_render_cmd rc; struct gbpvg_icb_compute_cmd cc;
            gbpvg_icb_decode_render_slot(&d, h, total, k, &rc);
            gbpvg_icb_decode_compute_slot(&d, h, total, k, &cc);
        }
        free(h);
    }
    printf("fuzz: %u iterations, %u descriptors passed create\n", iters, ok);
    CHECK(1, "fuzz: random bytes never crash (ASan/UBSan)");
}

int main(void)
{
    test_create();
    test_render();
    test_compute();
    test_exec();
    test_fuzz();
    printf("%s (%d failures)\n", failures ? "FAILED" : "ALL PASSED", failures);
    return failures ? 1 : 0;
}
