/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 *
 * EXEC_INDIRECT2 front end: packet header, command-buffer fetch through the
 * task page table, segment and record framing, per-opcode statistics.
 *
 * Wire format per protocol/gb_pvg_proto.md, "Command-buffer wire format, from
 * upstream reims-vgpu HEAD" (2026-10-07). Included from gb_pvg_decode.h after
 * struct gbpvg_decode_state and gbpvg_decode_task_translate are defined.
 *
 *   payload:  u32 task | u32 resource_count | u32 cmdbuf_count
 *             resource_count x 24-byte records  (+0 object_ref, +4 validity quad)
 *             cmdbuf_count   x 16-byte {u64 gva, u64 length}
 *   stream:   back-to-back segments {u32 length, u8 type, u8 cont_prev,
 *             u8 cont_next, u8 pad}; type 5 is a 16-byte protection envelope
 *   segment:  records {u32 opcode, u32 length (whole record, >= 8)}
 */
#ifndef GB_PVG_EXEC_H
#define GB_PVG_EXEC_H

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gb_pvg_pass.h"
#include "gb_pvg_hostrange.h"

enum gbpvg_seg_type {
    GBPVG_SEG_RENDER = 0,
    GBPVG_SEG_COMPUTE = 1,
    GBPVG_SEG_BLIT = 2,
    GBPVG_SEG_EVENT = 3,
    GBPVG_SEG_INFO = 4,
    GBPVG_SEG_PROTECTION = 5,
    GBPVG_SEG_TYPE_COUNT = 6,
};

#define GBPVG_EXEC_MAX_CMDBUFS        8u
#define GBPVG_EXEC_MAX_RESOURCES      1024u
#define GBPVG_EXEC_MAX_STREAM_BYTES   (64u * 1024u * 1024u)
#define GBPVG_EXEC_OPCODE_SPACE       512u   /* highest known opcode is 0x143 */
#define GBPVG_EXEC_SUMMARY_EVERY      2000u
#define GBPVG_EXEC_SEEN_SLOTS         8192u
#define GBPVG_EXEC_CENSOR_DESC_MAX    4096u

/* Per-encoder opcode name table. NULL = not known to the reference decoder. */
static inline const char *gbpvg_exec_opcode_name(uint32_t seg_type, uint32_t op)
{
    switch (seg_type) {
    case GBPVG_SEG_RENDER:
        switch (op) {
        case 0x00: return "draw_wide";
        case 0x01: return "draw";
        case 0x02: return "draw_instanced_wide";
        case 0x03: return "draw_instanced";
        case 0x04: return "draw_instanced_base_wide";
        case 0x05: return "draw_instanced_base";
        case 0x06: return "draw_indexed_wide";
        case 0x07: return "draw_indexed";
        case 0x08: return "draw_indexed_instanced_wide";
        case 0x09: return "draw_indexed_instanced";
        case 0x0a: return "draw_indexed_instanced_base_wide";
        case 0x0b: return "draw_indexed_instanced_base";
        case 0x0c: case 0x0d: case 0x0f: case 0x12: case 0x13: return "draw_patch";
        case 0x10: return "draw_indirect";
        case 0x11: return "draw_indexed_indirect";
        case 0x14: case 0x15: return "execute_icb";
        case 0x16: return "barrier_resources";
        case 0x17: return "barrier_scope";
        case 0x18: return "fence_update";
        case 0x19: return "fence_wait";
        case 0x1a: return "pass_descriptor";
        case 0x1b: return "use_heap";
        case 0x1d: return "draw_indexed_instanced_base";
        case 0x1e: return "default_sample_count";
        case 0x1f: return "unknown_1f";
        case 0x20: return "sample_positions";
        case 0x21: return "rate_map";
        case 0x22: return "imageblock_sample_length";
        case 0x23: return "threadgroup_memory_length";
        case 0x24: return "tile_size";
        case 0x65: return "blend_color";
        case 0x66: return "color_store_action";
        case 0x67: case 0x6a: case 0x79: return "store_action_options";
        case 0x68: return "depth_stencil_state";
        case 0x69: return "depth_store_action";
        case 0x6b: return "cull_mode";
        case 0x6c: return "depth_bias";
        case 0x6d: return "depth_clip";
        case 0x6e: return "frag_buffer";
        case 0x6f: return "frag_buffer_offset";
        case 0x70: return "frag_sampler";
        case 0x71: return "frag_sampler_lod";
        case 0x72: return "frag_texture";
        case 0x73: return "winding";
        case 0x74: return "pipeline_state";
        case 0x75: return "scissor";
        case 0x76: return "scissor_array";
        case 0x77: return "stencil_ref";
        case 0x78: return "stencil_store_action";
        case 0x7a: case 0x7b: return "tess_state";
        case 0x7c: return "fill_mode";
        case 0x7d: return "vert_buffer";
        case 0x7e: return "vert_buffer_offset";
        case 0x7f: return "vert_sampler";
        case 0x80: return "vert_sampler_lod";
        case 0x81: return "vert_texture";
        case 0x82: return "viewport";
        case 0x83: return "viewport_array";
        case 0x84: return "visibility_mode";
        case 0x85: return "texture_barrier";
        case 0x86: case 0x87: return "use_resources_unqualified";
        case 0x88: return "line_width";
        case 0x89: return "use_resource";
        case 0x99: case 0x9a: return "vertex_amplification";
        case 0x9b: case 0x9c: case 0x9d: case 0x9e: case 0x9f:
        case 0xa0: case 0xa1: case 0xa2: case 0xa3: case 0xa4: return "tile_shader";
        case 0xa5: return "vert_buffer_stride";
        case 0xa6: return "buffer_offset_stride";
        default: return NULL;
        }
    case GBPVG_SEG_COMPUTE:
        if (op >= 0xc8 && op <= 0xe6) {
            switch (op) {
            case 0xc8: return "dispatch_threadgroups";
            case 0xc9: return "dispatch_threadgroups_indirect";
            case 0xca: return "dispatch_threads";
            case 0xcb: return "buffer";
            case 0xcc: return "sampler";
            case 0xcd: return "sampler_lod";
            case 0xce: return "texture";
            case 0xcf: return "buffer_offset";
            case 0xd0: return "pipeline_state";
            case 0xd3: return "threadgroup_memory_length";
            case 0xe6: return "dispatch_threads_indirect";
            default: return "compute_misc";
            }
        }
        return NULL;
    case GBPVG_SEG_BLIT:
        switch (op) {
        case 0x12c: return "copy_buffer_to_texture";
        case 0x12d: return "copy_buffer_to_buffer";
        case 0x12e: return "copy_texture_to_buffer";
        case 0x12f: case 0x130: return "copy_texture_to_texture";
        case 0x131: case 0x138: case 0x139: return "icb_op";
        case 0x132: return "fill_buffer";
        case 0x133: return "generate_mipmaps";
        case 0x134: case 0x135: case 0x136: case 0x137: return "optimize";
        case 0x13a: case 0x13b: return "synchronize";
        case 0x13c: case 0x13d: return "fence";
        case 0x13e: return "copy_slices";
        case 0x13f: return "fill_buffer_pattern";
        case 0x140: case 0x141: return "fill_texture";
        case 0x142: case 0x143: return "invalidate_compressed";
        default: return NULL;
        }
    case GBPVG_SEG_EVENT:
        switch (op) {
        case 0x190: return "event_wait";
        case 0x191: return "event_signal";
        case 0x192: return "event_wait_timeout";
        default: return NULL;
        }
    case GBPVG_SEG_INFO:
        return (op >= 0x1c2 && op <= 0x1d5) ? "info_query" : NULL;
    default:
        return NULL;
    }
}

struct gbpvg_exec_stats {
    uint64_t packets, cmdbufs, bytes, segments, records;
    uint64_t seg_by_type[GBPVG_SEG_TYPE_COUNT];
    uint64_t by_op[GBPVG_SEG_TYPE_COUNT][GBPVG_EXEC_OPCODE_SPACE];
    uint64_t malformed_segments, malformed_records, fetch_failures, unknown_records;
    uint8_t  unknown_reported[GBPVG_SEG_TYPE_COUNT][GBPVG_EXEC_OPCODE_SPACE / 8];
    uint64_t seen[GBPVG_EXEC_SEEN_SLOTS];   /* census dedupe, FNV-1a of (task,ref,bytes) */
    uint64_t census_new, census_unresolved;
    struct gbpvg_pass_state pass;
    struct gbpvg_pass_counters pc;
};

/* Read len bytes at a task-virtual address, page by page (guest pages behind
 * one GVA range are not physically contiguous). */
struct gbpvg_io_fail {
    uint64_t done;        /* bytes transferred before the failure */
    uint64_t gva;         /* first failing task-virtual address */
    int why;              /* enum gbpvg_xlate_why */
};

/* Transfer len bytes at a task-virtual address, page by page (guest pages behind one GVA range are
 * not physically contiguous). On failure *f says how far it got and why. */
static inline bool gbpvg_exec_task_io(struct gbpvg_decode_state *s, uint32_t task_id, uint64_t gva,
                                        void *buf, uint64_t len, bool write, struct gbpvg_io_fail *f)
{
    uint8_t *p = buf;
    uint64_t total = len;
    uint32_t leaf[1024];                 /* leaf page table of the pages being walked (large transfers only) */
    uint64_t leaf_base = UINT64_MAX;     /* first page index it covers */

    while (len > 0) {
        uint64_t gpa;
        uint64_t in_page = 0x1000u - (gva & 0xfffu);
        uint64_t chunk = len < in_page ? len : in_page;
        int why = GBPVG_XL_OK;
        bool xl;

        if (total > 0x2000u) {
            uint64_t pg = gva >> 12;

            if ((pg & ~0x3ffull) != leaf_base) {
                leaf_base = gbpvg_decode_task_leaf(s, task_id, gva, leaf) ? (pg & ~0x3ffull) : UINT64_MAX;
            }
            if (leaf_base != UINT64_MAX && leaf[pg & 0x3ff] != 0u) {
                gpa = (((uint64_t)(leaf[pg & 0x3ff] & 0x7fffffffu)) << 12) | (gva & 0xfffu);
                xl = true;
            } else {
                xl = gbpvg_decode_task_translate_ex(s, task_id, gva, &gpa, &why);
            }
        } else {
            xl = gbpvg_decode_task_translate_ex(s, task_id, gva, &gpa, &why);
        }
        if (!xl ||
            !(write ? s->ops->mem_write(s->ctx, gpa, p, (uint32_t)chunk)
                    : s->ops->mem_read(s->ctx, gpa, p, (uint32_t)chunk))) {
            if (f) {
                f->done = total - len;
                f->gva = gva;
                f->why = why != GBPVG_XL_OK ? why : GBPVG_XL_GUEST_MEM;
            }
            return false;
        }
        p += chunk;
        gva += chunk;
        len -= chunk;
    }
    return true;
}

/* Describes [gva, gva+len) of a task as runs of host pages for dirty tracking. Whole pages: the first/last page may extend past
 * the buffer (buf_off < 0 / run ends beyond len). False if the device has no host_ptr, a page does not translate or is not
 * plain RAM, or the buffer is too fragmented; callers then use the full read. */
static inline bool gbpvg_exec_task_host_ranges(struct gbpvg_decode_state *s, uint32_t task_id, uint64_t gva, uint64_t len,
                                                 struct gbpvg_host_ranges *out)
{
    uint64_t first = gva & ~0xfffull, end = (gva + len + 0xfffu) & ~0xfffull, pg;
    int why = 0;

    out->n = 0;
    if (!s->ops->host_ptr || len == 0) {
        return false;
    }
    for (pg = first; pg < end; pg += 0x1000u) {
        uint64_t gpa;
        uint8_t *hp;

        if (!gbpvg_decode_task_translate_ex(s, task_id, pg, &gpa, &why)) {
            return false;
        }
        hp = s->ops->host_ptr(s->ctx, gpa & ~0xfffull, 0x1000u);
        if (!hp || ((uintptr_t)hp & 0xfffu) ||
            !gbpvg_hostranges_add_page(out, hp, (int64_t)pg - (int64_t)gva)) {
            return false;
        }
    }
    return true;
}

/* Read len bytes at a task-virtual address. */
static inline bool gbpvg_exec_task_read(struct gbpvg_decode_state *s, uint32_t task_id,
                                          uint64_t gva, void *dst, uint64_t len)
{
    return gbpvg_exec_task_io(s, task_id, gva, dst, len, false, NULL);
}

/* One structured line for a failed guest access, plus the task's recent address-space events the
 * first time. `what` names the caller ("cmdbuf 2", "blit dst", ...). */
static inline void gbpvg_exec_report_io_fail(struct gbpvg_decode_state *s, uint64_t seq, uint32_t task,
                                               const char *what, bool write, uint64_t gva, uint64_t len,
                                               const struct gbpvg_io_fail *f)
{
    const struct gbpvg_task_diag *d = task < 128u ? &s->diag[task] : NULL;
    uint32_t ta, i;
    uint64_t ma = 0, ml = 0;
    bool hit = false;

    for (ta = 0; ta < GBPVG_MAX_TASKS && !hit; ta++) {
        const struct gbpvg_task_mappings *tm = &s->tasks[ta];

        for (i = 0; i < tm->mapping_count; i++) {
            if (f->gva >= tm->mappings[i].addr && f->gva < tm->mappings[i].addr + tm->mappings[i].length) {
                ma = tm->mappings[i].addr;
                ml = tm->mappings[i].length;
                hit = true;
                break;
            }
        }
    }
    gbpvg_decode_logf(s, true,
                       "gb-pvg: exec io FAIL seq=%"PRIu64" %s %s task=%u gen=%u state=%s gva=0x%"PRIx64" len=%"PRIu64
                       " reached=+%"PRIu64" first-bad=0x%"PRIx64" why=%s mapping=%s",
                       seq, what, write ? "write" : "read", task, d ? d->gen : 0,
                       d ? gbpvg_diag_state_name(d->state) : "?", gva, len, f->done, f->gva,
                       gbpvg_xlate_why_name(f->why), hit ? "hit" : "NONE");
    if (hit) {
        gbpvg_decode_logf(s, true, "gb-pvg:   mapping covering first-bad: addr=0x%"PRIx64" len=0x%"PRIx64, ma, ml);
    }
    if (d && d->last_unmap.seq) {
        gbpvg_decode_logf(s, true, "gb-pvg:   last UNMAP of task %u: #%"PRIu64" addr=0x%"PRIx64" len=0x%"PRIx64,
                           task, d->last_unmap.seq, d->last_unmap.addr, d->last_unmap.len);
    }
    gbpvg_diag_dump(s, task);
}

/* Write len bytes at a task-virtual address (blit results land in the texture/buffer's guest pages). */
static inline bool gbpvg_exec_task_write(struct gbpvg_decode_state *s, uint32_t task_id,
                                           uint64_t gva, const void *src, uint64_t len)
{
    return gbpvg_exec_task_io(s, task_id, gva, (void *)(uintptr_t)src, len, true, NULL);
}

static inline void gbpvg_exec_note_record(struct gbpvg_decode_state *s, uint32_t seg_type,
                                            uint32_t op, uint32_t rec_len)
{
    struct gbpvg_exec_stats *st = s->exec_stats;
    const char *name = gbpvg_exec_opcode_name(seg_type, op);

    st->records++;
    if (op < GBPVG_EXEC_OPCODE_SPACE) {
        st->by_op[seg_type][op]++;
    }
    if (!name) {
        st->unknown_records++;
        if (op < GBPVG_EXEC_OPCODE_SPACE &&
            !(st->unknown_reported[seg_type][op / 8] & (1u << (op % 8)))) {
            st->unknown_reported[seg_type][op / 8] |= (uint8_t)(1u << (op % 8));
            gbpvg_decode_logf(s, true,
                               "gb-pvg: exec UNKNOWN record seg_type=%u opcode=0x%x len=%u "
                               "(first sighting)", seg_type, op, rec_len);
        }
    }
}


/* ---- resource census (observation only) --------------------------------- */

static inline uint64_t gbpvg_exec_fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;

    while (n--) {
        h ^= *b++;
        h *= 1099511628211ull;
    }
    return h;
}

/* True the first time this value is seen (open addressing, never evicts). */
static inline bool gbpvg_exec_first_sighting(struct gbpvg_exec_stats *st, uint64_t h)
{
    uint32_t i = (uint32_t)(h % GBPVG_EXEC_SEEN_SLOTS), n;

    if (h == 0) {
        h = 1;
    }
    for (n = 0; n < GBPVG_EXEC_SEEN_SLOTS; n++, i = (i + 1) % GBPVG_EXEC_SEEN_SLOTS) {
        if (st->seen[i] == h) {
            return false;
        }
        if (st->seen[i] == 0) {
            st->seen[i] = h;
            return true;
        }
    }
    return false; /* table full: stop logging rather than loop */
}

static inline const char *gbpvg_exec_object_type_name(uint32_t t)
{
    switch (t) {
    case 1: return "buffer";
    case 2: return "texture";
    case 3: return "texture_genmips";
    case 4: return "backing";
    case 5: return "ref_texture";
    case 6: return "function";
    case 7: return "serializer_object";
    case 8: return "texture_view";
    default: return "other";
    }
}

/* Resolve an object-list ref and read its descriptor bytes (up to `cap`).
 * Returns the number of bytes read (0 on any failure); *out_entry gets the
 * entry (type, declared length, descriptor gva). */
static inline uint32_t gbpvg_exec_fetch_desc(struct gbpvg_decode_state *s, uint32_t task,
                                               uint32_t ref, uint8_t *dst, uint32_t cap,
                                               struct gbpvg_decode_object_entry *out_entry)
{
    struct gbpvg_decode_object_entry e;
    uint32_t dl;

    if (ref == 0 || !gbpvg_decode_resolve_object_entry(s, task, ref, &e)) {
        return 0;
    }
    dl = e.descriptor_length < cap ? e.descriptor_length : cap;
    if (dl == 0 || !gbpvg_exec_task_read(s, task, e.descriptor_gva, dst, dl)) {
        return 0;
    }
    if (out_entry) {
        *out_entry = e;
    }
    return dl;
}

/* Resolve a ref, read its descriptor, log it once per distinct content, and for
 * function objects dump the shader library to $GBPVG_SHADER_DUMP if set. */
static inline void gbpvg_exec_census_ref(struct gbpvg_decode_state *s, uint32_t task,
                                           uint32_t ref, const char *why)
{
    struct gbpvg_exec_stats *st = s->exec_stats;
    struct gbpvg_decode_object_entry e;
    uint8_t desc[GBPVG_EXEC_CENSOR_DESC_MAX];
    uint32_t dl;
    uint64_t h;
    char hex[3 * 384 + 1];
    uint32_t i, n;

    if (ref == 0 || !gbpvg_decode_resolve_object_entry(s, task, ref, &e)) {
        st->census_unresolved++;
        return;
    }
    dl = e.descriptor_length < sizeof(desc) ? e.descriptor_length : (uint32_t)sizeof(desc);
    if (dl == 0 || !gbpvg_exec_task_read(s, task, e.descriptor_gva, desc, dl)) {
        st->census_unresolved++;
        return;
    }
    h = gbpvg_exec_fnv(1469598103934665603ull, &task, sizeof(task));
    h = gbpvg_exec_fnv(h, &ref, sizeof(ref));
    h = gbpvg_exec_fnv(h, desc, dl);
    if (!gbpvg_exec_first_sighting(st, h)) {
        return;
    }
    st->census_new++;
    n = dl < 384 ? dl : 384;
    for (i = 0; i < n; i++) {
        snprintf(hex + i * 3, 4, "%02x ", desc[i]);
    }
    hex[n * 3] = '\0';
    gbpvg_decode_logf(s, false,
                       "gb-pvg: CENSUS task=%u ref=%u via=%s type=%u(%s) desc_len=%u gva=0x%"PRIx64": %s",
                       task, ref, why, e.object_type, gbpvg_exec_object_type_name(e.object_type),
                       e.descriptor_length, e.descriptor_gva, hex);

    /* Render pipeline (serializer object kind 0x0e): follow its function refs. */
    {
        const char *ddir = getenv("GBPVG_DESC_DUMP");

        if (ddir) {
            char path[512];
            FILE *f;

            snprintf(path, sizeof(path), "%s/desc_ty%u_t%u_r%u_len%u_%08x.bin", ddir,
                     e.object_type, task, ref, dl, (unsigned)(h & 0xffffffffu));
            f = fopen(path, "wb");
            if (f) {
                fwrite(desc, 1, dl, f);
                fclose(f);
            }
        }
    }
    if (e.object_type == 7 && dl >= 18 && e.descriptor_length <= dl) {
        uint32_t kind;

        memcpy(&kind, desc, 4);
        if (kind == 0x0e || kind == 0x0b) {
            uint32_t nf = desc[16], p = 17, f;

            for (f = 0; f < nf && p + 2 <= dl; f++) {
                uint8_t tag = desc[p], flen = desc[p + 1];
                uint32_t v;

                if (p + 2u + flen > dl) {
                    break;
                }
                if (flen >= 4) {
                    memcpy(&v, desc + p + 2, 4);
                    if (kind == 0x0e && tag == 0x01) {
                        gbpvg_exec_census_ref(s, task, v, "vertex_function");
                    } else if (kind == 0x0e && tag == 0x02) {
                        gbpvg_exec_census_ref(s, task, v, "fragment_function");
                    } else if (kind == 0x0b && tag == 0x00) {
                        gbpvg_exec_census_ref(s, task, v, "kernel_function");
                    }
                }
                p += 2u + flen;
            }
        }
    }

    if (e.object_type == 6 && dl >= 0x18) {
        uint64_t blob_gva;
        uint32_t blob_size, fid;
        const char *dir = getenv("GBPVG_SHADER_DUMP");

        memcpy(&blob_gva, desc, 8);
        memcpy(&blob_size, desc + 8, 4);
        memcpy(&fid, desc + 0x14, 4);
        gbpvg_decode_logf(s, false,
                           "gb-pvg: CENSUS function task=%u ref=%u blob_gva=0x%"PRIx64
                           " blob_size=%u function_id=%u", task, ref, blob_gva, blob_size, fid);
        if (dir && blob_size > 0 && blob_size <= (32u << 20)) {
            uint8_t *blob = malloc(blob_size);

            if (blob && gbpvg_exec_task_read(s, task, blob_gva, blob, blob_size)) {
                char path[512];
                FILE *f;
                uint64_t bh = gbpvg_exec_fnv(1469598103934665603ull, blob, blob_size);

                snprintf(path, sizeof(path), "%s/fn_t%u_r%u_%08x.mtlb", dir, task, ref,
                         (unsigned)(bh & 0xffffffffu));
                f = fopen(path, "wb");
                if (f) {
                    fwrite(blob, 1, blob_size, f);
                    fclose(f);
                }
            }
            free(blob);
        }
    }
}

static inline void gbpvg_exec_census_list(struct gbpvg_decode_state *s, uint32_t task,
                                            const uint8_t *rec, uint32_t rlen, uint32_t entry_len,
                                            const char *why)
{
    uint32_t first, count, i;

    if (rlen < 16) {
        return;
    }
    memcpy(&first, rec + 8, 4);
    memcpy(&count, rec + 12, 4);
    (void)first;
    for (i = 0; i < count && 16u + (i + 1) * entry_len <= rlen && i < 64; i++) {
        uint32_t ref;

        memcpy(&ref, rec + 16 + i * entry_len, 4);
        gbpvg_exec_census_ref(s, task, ref, why);
    }
}

static inline void gbpvg_exec_census_record(struct gbpvg_decode_state *s, uint32_t task,
                                              uint32_t seg_type, uint32_t op,
                                              const uint8_t *rec, uint32_t rlen)
{
    uint32_t ref;

    if (seg_type != GBPVG_SEG_RENDER) {
        return;
    }
    switch (op) {
    case 0x74: case 0x68:
        if (rlen >= 12) {
            memcpy(&ref, rec + 8, 4);
            gbpvg_exec_census_ref(s, task, ref, op == 0x74 ? "pipeline" : "depth_stencil");
        }
        break;
    case 0x72: case 0x81: gbpvg_exec_census_list(s, task, rec, rlen, 4, "texture"); break;
    case 0x70: case 0x7f: gbpvg_exec_census_list(s, task, rec, rlen, 4, "sampler"); break;
    case 0x71: case 0x80: gbpvg_exec_census_list(s, task, rec, rlen, 12, "sampler_lod"); break;
    case 0x6e: case 0x7d: gbpvg_exec_census_list(s, task, rec, rlen, 12, "buffer"); break;
    case 0x07: case 0x06:
        if (rlen >= 16) {
            memcpy(&ref, rec + 8 + 4, 4);
            gbpvg_exec_census_ref(s, task, ref, "index_buffer");
        }
        break;
    case 0x1a:
        if (rlen >= 8 + 0x4c + 60) {
            uint32_t k;

            memcpy(&ref, rec + 8, 4);
            gbpvg_exec_census_ref(s, task, ref, "depth_attachment");
            for (k = 0; k < 8; k++) {
                memcpy(&ref, rec + 8 + 0x4c + k * 60, 4);
                if (ref) {
                    gbpvg_exec_census_ref(s, task, ref, "color_attachment");
                }
            }
        }
        break;
    default:
        break;
    }
}

/* Walk one stream. Returns the number of records seen; malformed framing is
 * counted and stops the walk of this buffer (an unknown segment type cannot be
 * skipped safely). */
static inline uint32_t gbpvg_exec_walk_stream(struct gbpvg_decode_state *s, uint32_t task_id,
                                                const uint8_t *buf, uint64_t len)
{
    struct gbpvg_exec_stats *st = s->exec_stats;
    uint64_t pos = 0;
    uint32_t nrec = 0;

    while (pos + 8 <= len) {
        uint32_t seg_len;
        uint8_t seg_type;
        uint64_t seg_end, rpos;

        memcpy(&seg_len, buf + pos, 4);
        seg_type = buf[pos + 4];
        if (seg_len < 8 || seg_len > len - pos || seg_type >= GBPVG_SEG_TYPE_COUNT) {
            st->malformed_segments++;
            gbpvg_decode_logf(s, true,
                               "gb-pvg: exec malformed segment at +%"PRIu64" len=%u type=%u "
                               "(stream %"PRIu64" bytes)", pos, seg_len, seg_type, len);
            return nrec;
        }
        st->segments++;
        st->seg_by_type[seg_type]++;
        seg_end = pos + seg_len;
        if (seg_type == GBPVG_SEG_PROTECTION) {
            if (seg_len != 16) {
                st->malformed_segments++;
            }
            pos = seg_end;
            continue;
        }
        rpos = pos + 8;
        if (seg_type != GBPVG_SEG_RENDER) {
            gbpvg_pass_finish(s->ctx, s->xops, task_id, &st->pass);
        }
        if (seg_type == GBPVG_SEG_COMPUTE && s->xops && s->xops->compute) {
            s->xops->compute(s->ctx, task_id, 0xffffu, NULL, 0);          /* new compute encoder */
        }
        while (rpos + 8 <= seg_end) {
            uint32_t op, rlen;

            memcpy(&op, buf + rpos, 4);
            memcpy(&rlen, buf + rpos + 4, 4);
            if (rlen < 8 || rlen > seg_end - rpos) {
                st->malformed_records++;
                gbpvg_decode_logf(s, true,
                                   "gb-pvg: exec malformed record seg_type=%u opcode=0x%x "
                                   "len=%u at segment+%"PRIu64" (segment %u bytes)",
                                   seg_type, op, rlen, rpos - pos, seg_len);
                break;
            }
            gbpvg_exec_note_record(s, seg_type, op, rlen);
            gbpvg_exec_census_record(s, task_id, seg_type, op, buf + rpos, rlen);
            if (seg_type == GBPVG_SEG_BLIT && s->xops && s->xops->blit) {
                s->xops->blit(s->ctx, task_id, op, buf + rpos, rlen);
            }
            if (seg_type == GBPVG_SEG_COMPUTE && s->xops && s->xops->compute) {
                s->xops->compute(s->ctx, task_id, op, buf + rpos, rlen);
            }
            if (seg_type == GBPVG_SEG_RENDER) {
                gbpvg_pass_record(s->ctx, s->xops, task_id, &st->pass, &st->pc, op, buf + rpos, rlen);
            }
            nrec++;
            rpos += rlen;
        }
        pos = seg_end;
    }
    gbpvg_pass_finish(s->ctx, s->xops, task_id, &st->pass);
    if (s->xops && s->xops->cmdbuf_done) {
        s->xops->cmdbuf_done(s->ctx, task_id);
    }
    return nrec;
}

static inline void gbpvg_exec_log_summary(struct gbpvg_decode_state *s)
{
    struct gbpvg_exec_stats *st = s->exec_stats;
    static const char *const tn[GBPVG_SEG_TYPE_COUNT] = {
        "render", "compute", "blit", "event", "info", "protect" };
    uint32_t t, op, best_op = 0, best_t = 0;
    uint64_t best = 0;

    gbpvg_decode_logf(s, false,
                       "gb-pvg: EXEC SUMMARY packets=%"PRIu64" cmdbufs=%"PRIu64" bytes=%"PRIu64
                       " segs=%"PRIu64" (render=%"PRIu64" compute=%"PRIu64" blit=%"PRIu64
                       " event=%"PRIu64" info=%"PRIu64" protect=%"PRIu64") records=%"PRIu64
                       " unknown=%"PRIu64" malformed_seg=%"PRIu64" malformed_rec=%"PRIu64
                       " fetch_fail=%"PRIu64" passes=%"PRIu64" draws=%"PRIu64" (indexed=%"PRIu64") bad_pass_rec=%"PRIu64,
                       st->packets, st->cmdbufs, st->bytes, st->segments,
                       st->seg_by_type[0], st->seg_by_type[1], st->seg_by_type[2],
                       st->seg_by_type[3], st->seg_by_type[4], st->seg_by_type[5],
                       st->records, st->unknown_records, st->malformed_segments,
                       st->malformed_records, st->fetch_failures, st->pc.passes, st->pc.draws,
                       st->pc.indexed_draws, st->pc.bad_records);
    for (t = 0; t < GBPVG_SEG_TYPE_COUNT; t++) {
        for (op = 0; op < GBPVG_EXEC_OPCODE_SPACE; op++) {
            uint64_t n = st->by_op[t][op];

            if (n > 0) {
                const char *nm = gbpvg_exec_opcode_name(t, op);

                gbpvg_decode_logf(s, false, "gb-pvg: EXEC OP %s 0x%03x %-30s %"PRIu64,
                                   tn[t], op, nm ? nm : "UNKNOWN", n);
                if (n > best) {
                    best = n; best_op = op; best_t = t;
                }
            }
        }
    }
    (void)best_op; (void)best_t;
}

/* Entry point, called with the ring offset of an EXEC_INDIRECT2 payload.
 * Returns true if the packet was structurally valid. */
static inline bool gbpvg_exec_handle_packet(struct gbpvg_decode_state *s, uint32_t chan,
                                              uint64_t base, uint32_t payload_off,
                                              uint32_t payload_len)
{
    struct gbpvg_exec_stats *st = s->exec_stats;
    uint32_t hdr[3] = {0}, i;
    uint32_t task, nres, ncb;
    uint64_t need;

    if (!st) {
        st = calloc(1, sizeof(*st));
        if (!st) {
            return false;
        }
        s->exec_stats = st;
    }
    st->packets++;

    if (payload_len < 12) {
        return false;
    }
    for (i = 0; i < 3; i++) {
        gbpvg_ring_read(s, base, payload_off + i * 4, &hdr[i], 4);
    }
    task = hdr[0]; nres = hdr[1]; ncb = hdr[2];
    need = 12u + (uint64_t)nres * 24u + (uint64_t)ncb * 16u;
    if (nres > GBPVG_EXEC_MAX_RESOURCES || ncb == 0 || ncb > GBPVG_EXEC_MAX_CMDBUFS ||
        payload_len < need) {
        gbpvg_decode_logf(s, true,
                           "gb-pvg: exec ch=%u bad EXEC_INDIRECT2 header task=%u res=%u cb=%u "
                           "payload_len=%u need=%"PRIu64, chan, task, nres, ncb, payload_len, need);
        return false;
    }

    /* The resource table is applied before any record runs (reference semantics). */
    if (s->xops && s->xops->resource_validity) {
        for (i = 0; i < nres; i++) {
            uint32_t ref = 0, quad = 0;

            gbpvg_ring_read(s, base, payload_off + 12 + i * 24u, &ref, 4);
            gbpvg_ring_read(s, base, payload_off + 12 + i * 24u + 4, &quad, 4);
            s->xops->resource_validity(s->ctx, task, ref, quad);
        }
    }

    for (i = 0; i < ncb; i++) {
        uint64_t desc[2] = {0, 0};
        uint8_t *buf;
        struct gbpvg_io_fail fl = { 0, 0, 0 };

        gbpvg_ring_read(s, base, payload_off + 12 + nres * 24u + i * 16u, &desc[0], 8);
        gbpvg_ring_read(s, base, payload_off + 12 + nres * 24u + i * 16u + 8, &desc[1], 8);
        if (desc[1] == 0 || desc[1] > GBPVG_EXEC_MAX_STREAM_BYTES) {
            st->fetch_failures++;
            continue;
        }
        buf = malloc((size_t)desc[1]);
        if (!buf) {
            st->fetch_failures++;
            continue;
        }
        if (!gbpvg_exec_task_io(s, task, desc[0], buf, desc[1], false, &fl)) {
            if (st->fetch_failures++ < 8) {
                char what[32];

                snprintf(what, sizeof(what), "cmdbuf %u/%u", i, ncb);
                gbpvg_exec_report_io_fail(s, st->packets, task, what, false, desc[0], desc[1], &fl);
            }
        } else {
            st->cmdbufs++;
            st->bytes += desc[1];
            gbpvg_exec_walk_stream(s, task, buf, desc[1]);
        }
        free(buf);
    }

    if (st->packets == 200 ||
        (st->packets % GBPVG_EXEC_SUMMARY_EVERY == 1 && st->packets > 1)) {
        gbpvg_exec_log_summary(s);
    }
    return true;
}

static inline void gbpvg_exec_free(struct gbpvg_decode_state *s)
{
    uint32_t t;

    free(s->exec_stats);
    s->exec_stats = NULL;
    for (t = 0; t < GBPVG_MAX_TASKS; t++) {
        free(s->tasks[t].mappings);
        s->tasks[t].mappings = NULL;
        s->tasks[t].mapping_count = 0;
    }
}

#endif /* GB_PVG_EXEC_H */
