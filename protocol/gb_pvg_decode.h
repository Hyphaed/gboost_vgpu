/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 *
 * GB-PVG protocol decode/dispatch core - extracted from qemu/hw_display_gb-pvg.c
 * so the same logic that runs inside the real QEMU device can also run
 * standalone against a recorded packet stream (tools/gbpvg-replay.c), with
 * no VM boot required for regression testing.
 *
 * This is a header-only, static-linkage core deliberately: the project's
 * build only copies a single .c/.h pair into the out-of-tree QEMU source
 * checkout (see ../Makefile's qemu-patch target), so adding a second
 * translation unit there would mean hand-editing the meson.build
 * integration patch. Including this header from two independent .c files
 * (the real device and the replay tool) avoids that risk entirely - each
 * gets its own copy of these `static` functions, which is exactly what
 * "no shared state between them" wants anyway.
 *
 * The only QEMU dependency boundary is `struct gbpvg_decode_ops`: guest
 * memory access, GPU-completion IRQ raising, ONLINE_ACK side effects (timer
 * management lives in the QEMU device, not here), and logging are all
 * callbacks. The real device backs them with pci_dma_read/write,
 * msi_notify/pci_set_irq, real QEMUTimers, and qemu_log_mask. The replay
 * tool backs them with a flat host memory buffer and stdio.
 *
 * Every function here is a byte-for-byte port of the logic that was
 * verified against a real macOS Tahoe boot on 2026-07-31 (see
 * gb_pvg_proto.md's "BREAKTHROUGH" section for the full reasoning chain
 * and provenance behind each decision encoded below) - this is an
 * extraction, not a reimplementation. If behavior here ever needs to
 * diverge from what's documented there, update that section too.
 */
#ifndef GB_PVG_DECODE_H
#define GB_PVG_DECODE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include <stdlib.h>
#include <math.h>

#include "gb_pvg_proto.h"

#define GBPVG_RING_PAGE_BYTES 4096u
/* Bound on packets drained per doorbell - a real ring never gets close to
 * this; it exists purely so a garbage/adversarial tail value can't spin
 * the device forever inside one kick. */
#define GBPVG_RING_MAX_PACKETS_PER_KICK 256u
#define GBPVG_KICK_BUDGET_US 3000
#define GBPVG_STAMP_WAIT_MAX_TRIES 2000u   /* ~2 s of 1 ms retries */
/* Cap on how much of a payload gets hex-dumped - plenty for a handful of
 * fields, without risking a garbage total_size producing an unreasonably
 * large log line (total_size is already bounds-checked against
 * GBPVG_RING_PAGE_BYTES by the time this constant applies).
 *
 * Raised 64->256 (2026-07-31): the original 64 was too small to fully
 * capture real EXEC_INDIRECT2 payloads (up to 148 bytes observed, and its
 * trailing 16-byte trailer is still unconfirmed for every real sample
 * collected so far precisely because of this cap) - see gb_pvg_proto.md's
 * "EXEC_INDIRECT2 framing resolved" section. 256 covers a record_count up
 * to 9 (12 + 9*24 + 16 = 244) with room to spare, without dumping
 * unreasonably large lines for a garbage/adversarial total_size. */
#define GBPVG_PAYLOAD_DUMP_MAX_BYTES 256u

#define GBPVG_FB_DEFAULT_WIDTH  1920u
#define GBPVG_FB_DEFAULT_HEIGHT 1080u
#define GBPVG_FB_DEFAULT_BPP    32u

/* Bound on live MAP_MEMORY2 mappings tracked at once, per task bucket below -
 * a real boot's observed peak is 44 (see gb_pvg_proto.md's "Phase B, offline
 * decode pass 1" section); plenty of headroom without unbounded growth from a
 * misbehaving/adversarial guest. */
#define GBPVG_MAX_MAPPINGS 4096u   /* a logged-in desktop session overflows 256 (seen 2026-10-07) */

/* MAP_MEMORY2's assoc_id field has only ever been observed taking values
 * 0-3 (195/563/316/64 occurrences respectively across every capture this
 * project has taken as of 2026-08-01) - four buckets, not a flat global
 * list. What assoc_id actually represents is NOT confirmed (a "read_only"
 * boolean hypothesis was tested and falsified - see gb_pvg_proto.md's
 * "two translation candidates tested and ruled out" section); bucketing
 * mappings by it is a real architectural improvement either way, matching
 * the per-task mapped-region design QEMU's own apple-gfx.m uses for the
 * real device (PGTask_t.mapped_regions, hw/display/apple-gfx.m), rather
 * than a single list with no scoping at all. */
#define GBPVG_MAX_TASKS 128u   /* assoc_id tracks DEFINE_TASK2 ids (seen up to 8 on 2026-10-07), not just 0-3 */
#define GBPVG_MAX_RING_PAGES 1024u

/* DEFINE_TASK2's own task-id field (first of its 4 u32 fields) has been
 * observed taking values {1,2,4,6,8} across every capture - a different,
 * wider id-space than MAP_MEMORY2's assoc_id (0-3), tracked separately
 * rather than conflated with it. Generous headroom above the observed max. */
#define GBPVG_MAX_EXEC_TASKS 128u

/* Host-provided callbacks - the sole boundary between this portable core
 * and whatever backs it (real QEMU device or replay harness). mem_read/
 * mem_write return true on success, mirroring pci_dma_read/write's
 * MEMTX_OK check at every call site that originally checked it (and
 * mirroring the call sites that originally didn't). */
struct gbpvg_decode_ops {
    /* Optional cooperative time budget for one doorbell: now_us() is a monotonic clock; a kick stops
     * after GBPVG_KICK_BUDGET_US and asks resume_channel() to continue it from a bottom half, so a
     * burst of passes never holds the vCPU in the MMIO write (the guest waited up to 2 s before). */
    int64_t (*now_us)(void *ctx);
    void (*resume_channel)(void *ctx, uint32_t chan1based);
    bool (*mem_read)(void *ctx, uint64_t gpa, void *buf, uint32_t len);
    bool (*mem_write)(void *ctx, uint64_t gpa, const void *buf, uint32_t len);
    /* Optional: stable host-virtual address of guest RAM at gpa when [gpa, gpa+len) lies in ONE directly mapped RAM
     * block, else NULL. Used only for per-page dirty tracking (GBPVG_DIRTY); NULL ops or NULL results mean "not
     * trackable" and callers fall back to mem_read. */
    uint8_t *(*host_ptr)(void *ctx, uint64_t gpa, uint32_t len);
    /* Called after gbpvg_decode_kick_root()/kick_child() actually drain
     * at least one packet - real device: msi_notify or pci_set_irq
     * fallback, setting intr_status_gpu. */
    void (*raise_gpu_irq)(void *ctx, uint32_t status_bits);
    /* Called when a real ONLINE_ACK is decoded - real device: stops the
     * ONLINE retry timer, arms the VBL timer. Timer objects are QEMU-
     * specific, so this stays a callback rather than exposed state. */
    void (*on_online_ack)(void *ctx);
    /* Called after SETUP_SHARED_STATE (re)latched a display page: the device
     * restarts its ONLINE poll. NULL is valid. */
    void (*on_display_setup)(void *ctx);
    /* Called when a display transaction / swap was decoded: the device ORs the
     * present-complete bit into the page's pending word if the guest armed it. */
    void (*display_present_complete)(void *ctx);
    /* A display transaction named a surface to put on screen: pipe index and the
     * surface id (object-list slot of a type-4 backing / type-5 view). NULL is valid. */
    void (*display_present)(void *ctx, uint32_t pipe, uint32_t surface_id);
    /* CURSOR_GLYPH (child 0x04): BGRA pixels at virtual_offset in a guest task mapping (payload +0x04 task, +0x08 voff,
     * +0x10 mapped_len, +0x18 stride, +0x20/+0x22 w/h, +0x24/+0x26 hotspot); CURSOR_SHOW (0x05): flag at payload +4. */
    void (*cursor_glyph)(void *ctx, uint32_t task, uint64_t voff, uint64_t mapped_len, uint64_t stride,
                         uint32_t w, uint32_t h, uint32_t hot_x, uint32_t hot_y);
    void (*cursor_show)(void *ctx, bool show);
    /* A packet is waiting on a completion stamp that has not been reached: the
     * device should call gbpvg_decode_retry_deferred() again shortly. NULL is valid. */
    void (*schedule_retry)(void *ctx);
    /* Called when a real PRESENT_FRAME/DISPLAY_SWAP is decoded (see
     * gbpvg_decode_handle_child_present()) - rendering-backend Stage 1
     * hook (gb_pvg_proto.md's "Rendering backend, Stage 0" section /
     * deep-munching-toast.md's plan): the real device cycles a visible
     * test color on the display surface, proving the guest-event ->
     * screen-change chain end-to-end with no real Metal execution yet.
     * NULL is valid (no-op) - a replay tool has no display to update. */
    void (*present_frame)(void *ctx);
    /* One already-formatted line each, no trailing newline required -
     * caller adds it if needed. NULL is valid (no-op, e.g. a replay tool
     * that only cares about return codes, not log text). */
    void (*log_unimp)(void *ctx, const char *line);
    void (*log_guest_error)(void *ctx, const char *line);
    void (*log_warn)(void *ctx, const char *line);     /* optional: WARN-level sink; falls back to log_guest_error */
};

/* One live MAP_MEMORY2 range, tracked until a matching UNMAP_MEMORY. See
 * gbpvg_decode_handle_child_map_unmap() - bookkeeping/validation only, not
 * yet backed by real host GPU memory residency (Phase B's next go/no-go). */
struct gbpvg_mapping {
    uint64_t addr;
    uint64_t length;
};

/* One task's live mappings, bucketed by MAP_MEMORY2's assoc_id (see
 * GBPVG_MAX_TASKS above). */
struct gbpvg_task_mappings {
    struct gbpvg_mapping *mappings;       /* allocated on the first MAP_MEMORY2 of this task */
    uint32_t mapping_count;
};

/* One task's page-table root, learned from DEFINE_TASK2's own fields
 * (task_id, root_page_pfn). See gbpvg_decode_task_translate(). */
struct gbpvg_task_root {
    bool known;
    uint32_t root_page_pfn;
    /* Set the first time this task_id appears in any EXEC_INDIRECT2, whether
     * or not it was ever DEFINE_TASK2'd or successfully translated. Lets a
     * periodic summary answer "which registered tasks never submitted
     * anything" without manual log archaeology - see gb_pvg_proto.md's
     * "3 of 4 registered tasks never submit anything" finding, 2026-08-01. */
    bool ever_submitted;
    /* Object list (SET_OBJECT_LIST), added 2026-08-01 against reims-vgpu's
     * real, working model (src/model/state.rs's set_object_list(),
     * src/runtime/objects.rs's lookup_list_entry()). object_list_pfn is a
     * *task-virtual* PFN, not a physical one - real entry resolution is
     * (object_list_pfn << 12) + ref*12, itself translated through this same
     * task's own radix tree via gbpvg_decode_task_translate(), exactly like
     * EXEC_INDIRECT2's cmd_buf_addr. object_list_count's real semantics are
     * unconfirmed (every real capture this project has ever taken shows the
     * same constant 0x100000 regardless of task - a capacity reservation,
     * plausibly, not a literal populated-entry count) - never trusted as a
     * hard bound on its own, see GBPVG_OBJECT_LIST_MAX_SAFE_REF. Reset to 0
     * on every DEFINE_TASK2 (task define/redefine) - reims-vgpu's own
     * "task_5_has_no_object_list_resolves_nothing_not_its_neighbours_list"
     * test exists because *not* doing this once let one task's resolver
     * silently answer with a neighbour's list. */
    uint32_t object_list_pfn;
    uint32_t object_list_count;
};

/* The 12-byte outer segment header found at the start of a real, translated
 * EXEC_INDIRECT2 command buffer - confirmed structurally live (2026-08-01,
 * BREAKTHROUGH section of gb_pvg_proto.md, cross-validated against
 * libapplegfx-vulkan's own kext-disassembly-sourced RE independently
 * hitting the identical anomaly in the same inner opcode). The *meaning* of
 * every byte past this header (the inner PGCmdHeader's own field layout) is
 * still genuinely open even in the best available reference - this struct
 * only carries what's actually confirmed:
 *   +0x00  u32  segment_size        whole-segment byte count
 *   +0x04  u8   encoder_type        0/1 = Compute range (this project's own
 *                                   only real sample so far: 0)
 *   +0x05  u8   reuse_flag
 *   +0x06  u8   keep_flag
 *   +0x07  u8   pad
 *   +0x08  u32  inner_opcode        inner PGCmdHeader opcode (e.g. 0x1a =
 *                                   RenderDescribeRenderPass)
 *   +0x0c  u32  inner_total_length  inner PGCmdHeader's own totalLengthBytes
 */
struct gbpvg_decode_segment_header {
    bool valid;
    uint32_t segment_size;
    uint8_t encoder_type;
    uint8_t reuse_flag;
    uint8_t keep_flag;
    uint32_t inner_opcode;
    uint32_t inner_total_length;
};

/* RESOLVED (2026-08-01, no-boot window, verified by script not manual
 * arithmetic): the real captured sample's inner_total_length=0x250 (592)
 * vs libapplegfx-vulkan's own documented LAGFX_RENDER_PASS_WIRE_SIZE=0x248
 * (584) for this same opcode looked like an unexplained 8-byte gap when
 * the BREAKTHROUGH section first noted it. It isn't one:
 * inner_total_length is self-inclusive, counted from the start of the
 * inner_opcode field itself (+0x08) rather than from the payload that
 * follows it (+0x10) - `8 (inner_opcode + inner_total_length fields) +
 * 584 (reference's own payload size) == 592`, exact. This also pins down
 * where the payload itself starts: +0x10, not +0x0c - a real, load-
 * bearing fact the struct gbpvg_decode_render_pass_depth_hypothesis
 * comment below depends on and independently confirms via 5 zero-valued
 * fields, one real non-trivial enum, and the already-confirmed double all
 * landing exactly where the reference's own disassembly-derived layout
 * says they should, once this +0x10 offset is applied. */

/* HYPOTHESIS, not confirmed (2026-08-01, no-boot window) - matches this
 * project's own established discipline for single-sample findings (the
 * same "logged, not acted on" treatment DISPLAY_SWAP/PRESENT_FRAME's own
 * fields got). Maps the real BREAKTHROUGH sample's bytes at segment
 * offset +0x10 onward against libapplegfx-vulkan's own disassembly-
 * derived depth-attachment layout (src/protocol/render_pass.h,
 * "Depth attachment: +0x00..+0x27" - offsets below are relative to that
 * section, i.e. absolute segment offset = 0x10 + this offset):
 *   +0x00  u32  texture_ref            real sample: 0
 *   +0x04  u32  resolve_texture_ref    real sample: 0
 *   +0x08  u16  level                  real sample: 0
 *   +0x0a  u16  slice                  real sample: 0
 *   +0x0c  u16  depth_plane            real sample: 0
 *   +0x0e  u16  resolve_level          real sample: 0
 *   +0x10  u16  resolve_slice          real sample: 0
 *   +0x12  u16  resolve_depth_plane    real sample: 0
 *   +0x14  u16  load_action            real sample: 2 (MTLLoadActionClear)
 *   +0x16  u16  store_action           real sample: 0 (MTLStoreActionDontCare)
 *   +0x18  u16  store_action_options   real sample: 0
 *   +0x1c  f64  clear_depth            real sample: 1.0 (the already-
 *                                      confirmed double from the
 *                                      BREAKTHROUGH section - this is the
 *                                      SAME finding, now with a specific,
 *                                      plausible field identity attached)
 * Why this is more than a coincidence, even on a single sample: eight
 * consecutive fields land on exact zero (a real, structurally-sensible
 * "no depth texture bound yet" default state, not noise), immediately
 * followed by one specific, meaningful, non-zero enum value
 * (load_action=2=Clear) directly adjacent to the one field this project
 * had already independently confirmed as real via the double-scanner
 * (clear_depth=1.0) - a load_action=Clear next to a clear_depth of
 * exactly 1.0 is exactly the shape a real "clear the depth buffer to far
 * plane" render pass setup would take. Still genuinely unconfirmed
 * (one real sample, one boot, no independent reproduction) - the
 * struct/parser below exist to make checking this fast against whatever
 * real samples a future boot captures, not to claim it's settled. */
struct gbpvg_decode_render_pass_depth_hypothesis {
    bool valid;
    uint32_t texture_ref;
    uint32_t resolve_texture_ref;
    uint16_t load_action;
    uint16_t store_action;
    double clear_depth;
};

/* STRUCTURE ONLY, not yet validated against any real capture (2026-08-01)
 * - color attachment 0's field layout per libapplegfx-vulkan's own
 * disassembly-derived render_pass.h ("Color attachment array (8 entries,
 * each 0x3c=60 bytes): +0x4c..+0x22b", relative to the render-pass
 * payload, i.e. segment-absolute = payload_start(0x10) + 0x4c = 0x5c for
 * entry 0's own start). Deliberately NOT wired into any execution path
 * yet: this project's one real captured sample only covers 60 bytes
 * (segment-absolute up to 0x3c) - color attachment 0's own fields start
 * at 0x5c and its clear_color[0] at 0x78, both well past what's actually
 * in hand. Parsing code exists and is fixture-tested against synthetic
 * (self-computed, NOT real) bytes matching this exact byte layout, ready
 * for the moment a real capture actually reaches this far - building the
 * parser ahead of the data, never guessing the data itself. */
struct gbpvg_decode_render_pass_color0_hypothesis {
    bool valid;
    uint32_t texture_ref;
    uint32_t resolve_texture_ref;
    uint16_t load_action;
    uint16_t store_action;
    double clear_color[4];
};

/* One heuristic candidate from gbpvg_decode_scan_double_candidates() - a
 * byte offset where the 8 bytes there, read as a little-endian IEEE-754
 * double, land in a plausible small-magnitude range. This is the same
 * class of technique libapplegfx-vulkan's own comment documents using to
 * identify RenderDescribeRenderPass's fields (recognizing 0x3FF0000000000000
 * = 1.0 sitting at an unaligned offset) - a heuristic aid for a human or a
 * future pass to look at, never treated as a confirmed field on its own. */
struct gbpvg_double_candidate {
    uint32_t offset;
    double value;
};

/* Sibling of gbpvg_double_candidate, one for gbpvg_decode_scan_float32_
 * candidates() - a 4-byte little-endian IEEE-754 float32 candidate rather
 * than an 8-byte double. Metal's viewport/clear-color-adjacent structures
 * are not guaranteed to store every real field as a double just because
 * one confirmed instance (gb_pvg_proto.md's BREAKTHROUGH sample) did -
 * plain float32 fields are at least as likely elsewhere in the same
 * segment, and this uses the identical bit-pattern-plausibility technique
 * at the narrower width. */
struct gbpvg_float_candidate {
    uint32_t offset;
    float value;
};

/* Third heuristic candidate type, for gbpvg_decode_scan_small_int_
 * candidates() - a plain little-endian u32 that looks like a small enum
 * or count field (libapplegfx-vulkan's own comment on RenderDescribeRender
 * Pass names exactly this class of field: "view_count=0, color_fmt=0"
 * alongside the misread double). Unlike the double/float scanners, a
 * "small u32" test has no strong structural signature on its own - most
 * offsets in a buffer with long zero runs would trivially pass a bare
 * range check, empirically confirmed against the real BREAKTHROUGH bytes
 * before this was implemented (6 of 57 offsets matched a bare 1-64 range
 * check). The scanner below adds a real discriminator instead of a wider
 * range or a smaller cap: require the value's immediate neighbor bytes
 * (one before, one after) to both be zero - the shape of a real, padded
 * small-integer field, not an arbitrary window that happens to overlap a
 * zero run. That cut the same real sample's matches from 6 to 2, one of
 * which (the very last 4 bytes of the buffer) is a boundary artifact, not
 * a confirmed isolation - see the scanner's own comment. */
struct gbpvg_small_int_candidate {
    uint32_t offset;
    uint32_t value;
};

struct gbpvg_exec_stats;
struct gbpvg_exec_ops;

/* ---- permanent diagnostics: task state, generations, recent address-space events ----
 * Cheap and always on; dumped when a guest read or write against a task fails, so an asynchronous
 * executor can tell a lifetime/mapping bug from a plain bad address. */
enum gbpvg_ev_kind { GBPVG_EV_DEFINE = 1, GBPVG_EV_MAP, GBPVG_EV_UNMAP, GBPVG_EV_UNMAP_MISS, GBPVG_EV_DELETE,
                     GBPVG_EV_SETLIST };
enum gbpvg_task_state { GBPVG_TS_UNDEFINED = 0, GBPVG_TS_DEFINED, GBPVG_TS_LISTED, GBPVG_TS_DELETED };
#define GBPVG_DIAG_RING 16u

struct gbpvg_diag_ev { uint64_t seq, addr, len; uint8_t kind; };

struct gbpvg_task_diag {
    uint32_t gen;                 /* bumped on every DEFINE_TASK2 and DELETE_TASK of this id */
    uint8_t state;                /* enum gbpvg_task_state */
    uint8_t head;
    uint8_t dumped;               /* the ring was already dumped for a failure of this task */
    struct gbpvg_diag_ev ev[GBPVG_DIAG_RING];
    struct gbpvg_diag_ev last_unmap;
};

/* why a task-virtual address did not translate */
enum gbpvg_xlate_why { GBPVG_XL_OK = 0, GBPVG_XL_TASK_RANGE, GBPVG_XL_ROOT_UNKNOWN, GBPVG_XL_HEADER_READ,
                       GBPVG_XL_HEADER_BAD, GBPVG_XL_PTE_READ, GBPVG_XL_PTE_ZERO, GBPVG_XL_LEAF_ZERO,
                       GBPVG_XL_GUEST_MEM };

static inline const char *gbpvg_xlate_why_name(int why)
{
    static const char *const n[] = { "ok", "task-id-out-of-range", "task-root-unknown", "root-header-unreadable",
                                     "root-header-invalid", "pte-unreadable", "interior-pte-zero",
                                     "leaf-pte-zero", "guest-memory-unreadable" };
    return why >= 0 && why <= GBPVG_XL_GUEST_MEM ? n[why] : "?";
}

struct gbpvg_decode_state {
    const struct gbpvg_decode_ops *ops;
    struct gbpvg_exec_stats *exec_stats; /* gb_pvg_exec.h; allocated on first use */
    struct gbpvg_task_diag diag[128]; /* GBPVG_MAX_EXEC_TASKS entries */
    uint64_t diag_seq;
    uint16_t big_seen[96];                /* distinct opcodes >= 256 already reported (side in bit 15) */
    uint32_t nbig_seen;
    uint32_t long_seen[32];               /* (opcode<<20 | payload_len) already reported as longer than decoded */
    uint32_t nlong_seen;
    uint8_t op_seen[64];                  /* opcode census bitmap (root bits 256..511) */
    uint32_t op_count[512];
    uint32_t resumed_kicks;               /* doorbells continued from a bottom half */
    uint32_t compute_info_replies;        /* GET_COMPUTE_INFO answers sent */
    const struct gbpvg_exec_ops *xops;   /* optional execution backend (gb_pvg_pass.h) */
    void *ctx;

    uint32_t fifo_written, fifo_read;
    uint32_t fifo_length;

    /* Ring currently being drained, when it is a multi-page child ring: the
     * guest-physical address of each page and the total length in bytes.
     * ring_len == 0 means "flat": offsets are relative to a single
     * contiguous base (the root ring). Pointers into either kind of ring are
     * free-running u32 counters, reduced modulo the length only when
     * addressing memory. */
    uint64_t ring_pages[GBPVG_MAX_RING_PAGES];
    uint32_t ring_len;
    uint32_t cur_stamp_slot;
    uint32_t root_page, fifo_base_page, fifo_start;

    bool shared_state_known;
    uint32_t display_index;   /* display pipe the latched page belongs to */
    uint64_t deferred_mask;   /* channels holding a packet whose stamp waits are unmet (bit 0 = root) */
    uint32_t defer_tries[64];
    uint64_t stamp_waits_deferred, stamp_waits_forced;
    uint64_t shared_state_gpa;
    bool online_acked;

    struct gbpvg_task_mappings tasks[GBPVG_MAX_TASKS];
    struct gbpvg_task_root exec_task_roots[GBPVG_MAX_EXEC_TASKS];

    /* Rendering backend Stage 3 hook (2026-08-01, see gb_pvg_proto.md):
     * the most recent *non-all-zero* EXEC_INDIRECT2 command-buffer bytes
     * successfully read (real content is rare - most samples still read
     * zero, see the BREAKTHROUGH section's per-page timing finding - this
     * is just the latest one, not a queue). Lets the QEMU-side render
     * path (Stage 2's gbpvg_qemu_present_frame()) derive a real,
     * guest-data-influenced color instead of a fixed test palette when
     * real content happens to be available - a bounded first connection
     * between actually-decoded bytes and the render path, not real
     * command translation (the segment/inner-opcode structure's exact
     * field semantics are still genuinely unresolved, see the
     * cross-validation section). */
    uint8_t last_real_cmdbuf[16];
    uint32_t last_real_cmdbuf_len;
    bool last_real_cmdbuf_valid;

    /* Rendering backend Stage 4 groundwork (2026-08-01): the parsed segment
     * header (see struct gbpvg_decode_segment_header above) from the same
     * real EXEC_INDIRECT2 that populated last_real_cmdbuf, if its first 12
     * bytes were available. Only the structurally-confirmed outer fields -
     * never the inner opcode's own unconfirmed field semantics - so this is
     * safe for the render path to consume as real, not heuristic, data. */
    struct gbpvg_decode_segment_header last_real_segment_header;

    /* First heuristic double candidate (see gbpvg_decode_scan_double_
     * candidates()) found on the same real EXEC_INDIRECT2, if any -
     * unlike last_real_segment_header, this is explicitly heuristic, not
     * structurally confirmed. The render path (Stage 4) may use it as a
     * secondary, clearly-labeled debug perturbation on top of the segment
     * header's own confirmed-field color, never as a replacement for it. */
    bool last_real_double_candidate_valid;
    double last_real_double_candidate_value;

    /* Stage 5 (2026-08-01): the render-pass depth-attachment hypothesis
     * (see struct gbpvg_decode_render_pass_depth_hypothesis's own comment
     * for the field map and confidence reasoning), cached the same way
     * last_real_segment_header is - populated when the same real
     * EXEC_INDIRECT2's segment decodes with inner_opcode==0x1a and enough
     * bytes were available. The QEMU-side render path (gbpvg_qemu_
     * present_frame) uses rp.valid as the gate for actually issuing a
     * real vkCmdClearDepthStencilImage with rp.clear_depth - the first
     * point in this project where a decoded value drives a real GPU
     * *operation* rather than just a display color. */
    struct gbpvg_decode_render_pass_depth_hypothesis last_real_render_pass_depth_hypothesis;

    /* Boot-milestone tracking (2026-08-01, no-boot development window,
     * prep for the scheduled 15:08 real test boot): each flag latches
     * true the first time its event fires and stays true - not
     * protocol-meaningful state, purely a diagnostic aid so a real boot's
     * log immediately shows a clear "MILESTONE:" timeline (first
     * ONLINE_ACK, first SETUP_SHARED_STATE, first EXEC_INDIRECT2, first
     * successful task-translate, first real non-trivial content, first
     * present_frame) instead of requiring manual grep/line-number
     * archaeology across a multi-thousand-line log, the exact kind of
     * work this project's own doc has repeatedly needed to do by hand. */
    uint32_t online_ack_count;
    bool milestone_online_ack_seen;
    bool milestone_online_ack_baseline_seen;
    bool milestone_setup_shared_state_seen;
    bool milestone_exec_indirect2_seen;
    bool milestone_translated_gpa_seen;
    bool milestone_real_content_seen;
    bool milestone_present_frame_seen;
    /* Counts PRESENT_FRAME calls, gates the periodic task-submission summary
     * below - not a protocol field, purely this device's own bookkeeping. */
    uint32_t present_frame_count;
};

/* Empirically-observed baseline (2026-08-01, this project's own real
 * boots, see gb_pvg_proto.md) - not a protocol constant, just this
 * device's own steady-state ONLINE_ACK count once a boot settles. Used
 * only for the MILESTONE log line above; never affects real behavior. */
#define GBPVG_ONLINE_ACK_OBSERVED_BASELINE 8u

static inline void gbpvg_decode_logf(struct gbpvg_decode_state *s, bool is_error,
                                      const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static inline void gbpvg_decode_logf(struct gbpvg_decode_state *s, bool is_error,
                                      const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    void (*sink)(void *, const char *) = is_error ? s->ops->log_guest_error
                                                    : s->ops->log_unimp;

    if (!sink) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    sink(s->ctx, buf);
}

static inline void gbpvg_diag_note(struct gbpvg_decode_state *s, uint32_t task, uint8_t kind,
                                    uint64_t addr, uint64_t len)
{
    struct gbpvg_task_diag *d;
    struct gbpvg_diag_ev *e;

    if (task >= 128u) {
        return;
    }
    d = &s->diag[task];
    e = &d->ev[d->head++ % GBPVG_DIAG_RING];
    e->seq = ++s->diag_seq;
    e->kind = kind;
    e->addr = addr;
    e->len = len;
    if (kind == GBPVG_EV_UNMAP) {
        d->last_unmap = *e;
    }
    if (kind == GBPVG_EV_DEFINE) {
        d->gen++;
        d->state = GBPVG_TS_DEFINED;
        d->dumped = 0;
    } else if (kind == GBPVG_EV_DELETE) {
        d->gen++;
        d->state = GBPVG_TS_DELETED;
    } else if (kind == GBPVG_EV_SETLIST && d->state == GBPVG_TS_DEFINED) {
        d->state = GBPVG_TS_LISTED;
    }
}

static inline const char *gbpvg_diag_state_name(uint8_t st)
{
    static const char *const n[] = { "undefined", "defined", "object-list-set", "deleted" };

    return st < 4 ? n[st] : "?";
}

/* Dump the recent address-space events of a task (once per task definition). */
static inline void gbpvg_diag_dump(struct gbpvg_decode_state *s, uint32_t task)
{
    struct gbpvg_task_diag *d;
    static const char *const kn[] = { "?", "DEFINE", "MAP", "UNMAP", "UNMAP-MISS", "DELETE", "SETLIST" };
    uint32_t i;

    if (task >= 128u || s->diag[task].dumped) {
        return;
    }
    d = &s->diag[task];
    d->dumped = 1;
    gbpvg_decode_logf(s, true, "gb-pvg: task %u gen=%u state=%s: last events (oldest first)", task, d->gen,
                       gbpvg_diag_state_name(d->state));
    for (i = 0; i < GBPVG_DIAG_RING; i++) {
        const struct gbpvg_diag_ev *e = &d->ev[(d->head + i) % GBPVG_DIAG_RING];

        if (e->seq) {
            gbpvg_decode_logf(s, true, "gb-pvg:   #%"PRIu64" %-10s addr=0x%"PRIx64" len=0x%"PRIx64,
                               e->seq, kn[e->kind < 7 ? e->kind : 0], e->addr, e->len);
        }
    }
}

struct gbpvg_opcode_name_entry {
    uint32_t opcode;
    const char *name;
};

static const struct gbpvg_opcode_name_entry gbpvg_decode_root_opcode_names[] = {
    { GPVG_ROOT_OP_WRAPPER,              "WRAPPER" },
    { GPVG_ROOT_OP_DELETE_TASK,          "DELETE_TASK" },
    { GPVG_ROOT_OP_DEVICE_INFO_MONTEREY, "DEVICE_INFO_MONTEREY" },
    { GPVG_ROOT_OP_DEFINE_FIFO,          "DEFINE_FIFO" },
    { GPVG_ROOT_OP_FREE_FIFO,            "FREE_FIFO" },
    { GPVG_ROOT_OP_SET_OBJECT_LIST,      "SET_OBJECT_LIST" },
    { GPVG_ROOT_OP_DEFINE_TASK2,         "DEFINE_TASK2" },
    { GPVG_ROOT_OP_DEVICE_INFO_TAHOE,    "DEVICE_INFO_TAHOE" },
};

static const struct gbpvg_opcode_name_entry gbpvg_decode_child_opcode_names[] = {
    { GPVG_CHILD_OP_SETUP_SHARED_STATE,      "SETUP_SHARED_STATE" },
    { GPVG_CHILD_OP_ONLINE_ACK,               "ONLINE_ACK" },
    { GPVG_CHILD_OP_NOP,                       "NOP" },
    { GPVG_CHILD_OP_CURSOR_GLYPH,              "CURSOR_GLYPH" },
    { GPVG_CHILD_OP_CURSOR_SHOW,                "CURSOR_SHOW" },
    { GPVG_CHILD_OP_PRESENT_X86,                 "PRESENT_X86" },
    { GPVG_CHILD_OP_PRESENT_GAMMA_X86,             "PRESENT_GAMMA_X86" },
    { GPVG_CHILD_OP_DISPLAY_SWAP,                   "DISPLAY_SWAP" },
    { GPVG_CHILD_OP_DELETE_TASK,                     "DELETE_TASK" },
    { GPVG_CHILD_OP_UNMAP_MEMORY,                     "UNMAP_MEMORY" },
    { GPVG_CHILD_OP_DELETE_RESOURCE,                   "DELETE_RESOURCE" },
    { GPVG_CHILD_OP_DELETE_OBJECT,                      "DELETE_OBJECT" },
    { GPVG_CHILD_OP_SET_OBJECT_LIST,                     "SET_OBJECT_LIST" },
    { GPVG_CHILD_OP_INVALIDATE_RESOURCES,                 "INVALIDATE_RESOURCES" },
    { GPVG_CHILD_OP_SYNCHRONIZE_RESOURCES,                 "SYNCHRONIZE_RESOURCES" },
    { GPVG_CHILD_OP_DELETE_IOSURFACE_BACKING2,              "DELETE_IOSURFACE_BACKING2" },
    { GPVG_CHILD_OP_EXEC_INDIRECT2,                          "EXEC_INDIRECT2" },
    { GPVG_CHILD_OP_DEFINE_TASK2,                             "DEFINE_TASK2" },
    { GPVG_CHILD_OP_MAP_MEMORY2,                               "MAP_MEMORY2" },
    { GPVG_CHILD_OP_GET_COMPUTE_INFO,                           "GET_COMPUTE_INFO" },
    { GPVG_CHILD_OP_REPLACE_PHYSICAL,                            "REPLACE_PHYSICAL" },
};

/* Inner PGCmdHeader opcode names, one namespace per segment encoder_type
 * (see struct gbpvg_decode_segment_header above) - a completely different,
 * separate space from the outer root/child ring opcodes tabulated above.
 * Same provenance/IP posture as this file's own outer-opcode cross-
 * reference (gb_pvg_proto.md's "Opcode/header cross-reference" section):
 * derived from libapplegfx-vulkan's own kext-disassembly-sourced RE, the
 * same class of fact any independent interoperability effort against this
 * closed driver would land on - names and sizes only, no code/text reused.
 * This project has only ever directly observed encoder_type=0 (Compute)
 * traffic; the Render/Blit tables are carried for when that traffic is
 * seen, not yet independently confirmed against a real gb-pvg capture. */
static const struct gbpvg_opcode_name_entry gbpvg_decode_inner_opcode_names_compute[] = {
    { 0x00, "DrawPrimitives64" },
    { 0x01, "DrawPrimitives16" },
    { 0x03, "DrawInstancedPrimitives16" },
    { 0x06, "DrawIndexedPrimitives64" },
    { 0x07, "DrawIndexedPrimitives16" },
    { 0x17, "RenderBarrierScope" },
    { 0x1a, "RenderDescribeRenderPass" },
    { 0x6e, "SetFragmentBuffers" },
    { 0x6f, "SetFragmentBufferOffset" },
    { 0x70, "SetFragmentSamplerStates" },
    { 0x72, "SetFragmentTextures" },
    { 0x74, "SetRenderPipelineState" },
    { 0x75, "SetScissorRect" },
    { 0x7d, "SetVertexBuffers" },
    { 0x7e, "SetVertexBufferOffset" },
    { 0x82, "SetViewport" },
};

static const struct gbpvg_opcode_name_entry gbpvg_decode_inner_opcode_names_render[] = {
    { 0x00, "DrawPrimitives64" },
    { 0x01, "DrawPrimitives16" },
    { 0x02, "DrawInstancedPrimitives64" },
    { 0x03, "DrawInstancedPrimitives16" },
    { 0x04, "DrawInstancedBasePrimitives64" },
    { 0x05, "DrawInstancedBasePrimitives16" },
    { 0x06, "DrawIndexedPrimitives64" },
    { 0x07, "DrawIndexedPrimitives16" },
    { 0x08, "DrawIndexedInstancedPrimitives64" },
    { 0x09, "DrawIndexedInstancedPrimitives16" },
    { 0x0a, "DrawIndexedInstancedBasePrimitives64" },
    { 0x0b, "DrawIndexedInstancedBasePrimitives16" },
    { 0x0c, "DrawPatches64" },
    { 0x0d, "DrawPatches16" },
    { 0x0e, "DrawIndexedPatches64" },
    { 0x0f, "DrawIndexedPatches16" },
    { 0x10, "DrawPrimitivesIndirect" },
    { 0x11, "DrawIndexedPrimitivesIndirect" },
    { 0x12, "DrawPatchesIndirect" },
    { 0x13, "DrawIndexedPatchesIndirect" },
    { 0x14, "ExecuteCommandsInBuffer" },
    { 0x15, "ExecuteCommandsInBufferRanged" },
    { 0x16, "RenderBarrierResources" },
    { 0x17, "RenderBarrierScope" },
    { 0x18, "RenderUpdateFence" },
    { 0x19, "RenderWaitForFence" },
    { 0x1a, "RenderDescribeRenderPass" },
    { 0x1b, "UseHeapsWithStages" },
    { 0x1c, "DrawIndexedInstancedBasePrimitives64_2" },
    { 0x1d, "DrawIndexedInstancedBasePrimitives16_2" },
    { 0x2c, "Unknown(0x2c)" },
    { 0x3c, "command-buffer-inner" },
    { 0x65, "SetBlendColor" },
    { 0x66, "SetColorStoreAction" },
    { 0x67, "SetColorStoreActionOptions" },
    { 0x68, "SetDepthStencilState" },
    { 0x69, "SetDepthStoreAction" },
    { 0x6a, "SetDepthStoreActionOptions" },
    { 0x6b, "SetCullMode" },
    { 0x6c, "SetDepthBias" },
    { 0x6d, "SetDepthClipMode" },
    { 0x6e, "SetFragmentBuffers" },
    { 0x6f, "SetFragmentBufferOffset" },
    { 0x70, "SetFragmentSamplerStates" },
    { 0x71, "SetFragmentSamplerStatesLODClamp" },
    { 0x72, "SetFragmentTextures" },
    { 0x73, "SetFrontFacingWinding" },
    { 0x74, "SetRenderPipelineState" },
    { 0x75, "SetScissorRect" },
    { 0x76, "SetScissorRects" },
    { 0x77, "SetStencilRef" },
    { 0x78, "SetStencilStoreAction" },
    { 0x79, "SetStencilStoreActionOptions" },
    { 0x7a, "SetTesselationFactorBuffer" },
    { 0x7b, "SetTesselationFactorScale" },
    { 0x7c, "SetTriangleFillMode" },
    { 0x7d, "SetVertexBuffers" },
    { 0x7e, "SetVertexBufferOffset" },
    { 0x7f, "SetVertexSamplerStates" },
    { 0x80, "SetVertexSamplerStatesLODClamp" },
    { 0x81, "SetVertexTextures" },
    { 0x82, "SetViewport" },
    { 0x83, "SetViewports" },
    { 0x84, "SetVisibilityResultMode" },
    { 0x85, "TextureBarrier" },
    { 0x86, "UseHeaps" },
    { 0x87, "UseResources" },
    { 0x88, "SetLineWidth" },
    { 0x89, "UseResourcesWithStages" },
    { 0x8a, "SetAlphaTestReferenceValue" },
    { 0x8b, "SetPointSize" },
    { 0x8c, "SetClipPlane" },
    { 0x8d, "SetVertexSamplerState" },
    { 0x8e, "SetFragmentSamplerState" },
    { 0x8f, "SetViewportTransformEnabled" },
    { 0x90, "SetProvokingVertexMode" },
    { 0x91, "SetPrimitiveRestartIndexEnabled" },
    { 0x92, "SetTriangleFillModeFrontBack" },
    { 0x93, "SetTransformFeedbackState" },
    { 0x94, "SetDepthCleared" },
    { 0x95, "SetStencilCleared" },
    { 0x96, "SetColorResolveTexture" },
    { 0x97, "SetDepthResolveTexture" },
    { 0x98, "SetStencilResolveTexture" },
    { 0x99, "SetVertexAmplificationMode" },
    { 0x9a, "SetVertexAmplificationCount" },
    { 0x9b, "DispatchThreadsPerTile" },
    { 0x9c, "SetRenderThreadgroupMemoryLength" },
    { 0x9d, "SetTileBuffers" },
    { 0x9e, "SetTileBufferOffset" },
    { 0x9f, "SetTileSamplerStates" },
    { 0xa0, "SetTileSamplerStatesLODClamp" },
    { 0xa1, "SetTileTextures" },
    { 0xa2, "DispatchThreadsPerTileInRegion" },
    { 0xa3, "DispatchThreadsPerTileInRegionWithIndex" },
    { 0xa4, "GetTileDimensions" },
    { 0xa5, "SetVertexBuffersWithStride" },
    { 0xa6, "SetVertexBufferOffsetWithStride" },
};

static const struct gbpvg_opcode_name_entry gbpvg_decode_inner_opcode_names_blit[] = {
    { 0x12c, "CopyFromBufferToTexture" },
    { 0x12d, "CopyFromBufferToBuffer" },
    { 0x12e, "CopyFromTextureToBuffer" },
    { 0x12f, "CopyFromTextureToTexture" },
    { 0x130, "CopyFromTextureToTextureWithOptions" },
    { 0x131, "CopyIndirectCommandBuffer" },
    { 0x132, "FillBuffer" },
    { 0x133, "GenerateMipmaps" },
    { 0x134, "OptimizeForCPUAccess" },
    { 0x135, "OptimizeForGPUAccess" },
    { 0x136, "OptimizeImageForCPUAccess" },
    { 0x137, "OptimizeImageForGPUAccess" },
    { 0x138, "OptimizeIndirectCommandBuffer" },
    { 0x139, "ResetCommandsInCommandBuffer" },
    { 0x13a, "SynchronizeResource" },
    { 0x13b, "SynchronizeTextureImage" },
    { 0x13c, "BlitUpdateFence" },
    { 0x13d, "BlitWaitForFence" },
    { 0x13e, "CopyFromTextureToTextureWithNumSliceLevel" },
    { 0x13f, "FillBufferWithPattern" },
    { 0x140, "FillTextureWithBytes" },
    { 0x141, "FillTextureWithColor" },
    { 0x142, "InvalidateCompressedTexture" },
    { 0x143, "InvalidateCompressedTextureImage" },
};

static inline const char *gbpvg_decode_opcode_name(const struct gbpvg_opcode_name_entry *table,
                                                     size_t table_len, uint32_t opcode)
{
    size_t i;

    for (i = 0; i < table_len; i++) {
        if (table[i].opcode == opcode) {
            return table[i].name;
        }
    }
    return "UNKNOWN";
}

/* Reads and hex-dumps an opcode's payload (the bytes after the header and
 * `stamp_count` 8-byte stamp entries, per gb_pvg_proto.h's framing), up to
 * GBPVG_PAYLOAD_DUMP_MAX_BYTES, into caller-provided `out_hex` (must be at
 * least GBPVG_PAYLOAD_DUMP_MAX_BYTES*3+1 bytes). Returns the real payload
 * length (which may exceed what got dumped). */
#define GBPVG_HEX_BUF_BYTES (GBPVG_PAYLOAD_DUMP_MAX_BYTES * 3u + 1u)

/* Read len bytes at free-running ring offset off. A flat ring reads
 * base+off; a multi-page ring maps (off mod length) through ring_pages[] and
 * may span pages and wrap at the end of the ring. */
static inline bool gbpvg_ring_read(struct gbpvg_decode_state *s, uint64_t base, uint32_t off,
                                    void *dst, uint32_t len)
{
    uint8_t *out = dst;

    if (s->ring_len == 0) {
        return s->ops->mem_read(s->ctx, base + off, dst, len);
    }
    while (len > 0) {
        uint32_t pos = off % s->ring_len;
        uint32_t in_page = GBPVG_RING_PAGE_BYTES - (pos % GBPVG_RING_PAGE_BYTES);
        uint32_t chunk = len < in_page ? len : in_page;

        if (!s->ops->mem_read(s->ctx, s->ring_pages[pos / GBPVG_RING_PAGE_BYTES]
                                          + pos % GBPVG_RING_PAGE_BYTES, out, chunk)) {
            return false;
        }
        out += chunk;
        off += chunk;
        len -= chunk;
    }
    return true;
}

static inline uint32_t gbpvg_decode_dump_payload(struct gbpvg_decode_state *s, uint64_t base,
                                                   uint32_t off, const struct gpvg_pkt_header *hdr,
                                                   char *out_hex, size_t out_hex_cap)
{
    uint32_t stamps_bytes = (uint32_t)hdr->stamp_count * 8u;
    uint32_t payload_off = off + (uint32_t)sizeof(*hdr) + stamps_bytes;
    uint32_t payload_len = hdr->total_size > sizeof(*hdr) + stamps_bytes
        ? hdr->total_size - sizeof(*hdr) - stamps_bytes : 0;
    uint8_t buf[GBPVG_PAYLOAD_DUMP_MAX_BYTES];
    uint32_t dump_len = payload_len < sizeof(buf) ? payload_len : sizeof(buf);
    size_t pos = 0;
    uint32_t i;

    out_hex[0] = '\0';

    if (dump_len > 0 && gbpvg_ring_read(s, base, payload_off, buf, dump_len)) {
        for (i = 0; i < dump_len && pos + 3 < out_hex_cap; i++) {
            int n = snprintf(out_hex + pos, out_hex_cap - pos, "%02x ", buf[i]);
            if (n < 0) {
                break;
            }
            pos += (size_t)n;
        }
    } else if (dump_len > 0) {
        snprintf(out_hex, out_hex_cap, "<payload DMA read failed>");
    }

    return payload_len;
}

/* Parses the 12-byte outer segment header (see struct
 * gbpvg_decode_segment_header's own comment for the field layout and its
 * provenance). Fails closed - out->valid stays false - if buf is too short,
 * matching this file's untrusted-input rule: this is a structurally
 * confirmed layout, but a short/garbage buffer is still not something to
 * guess past. */
static inline void gbpvg_decode_parse_segment_header(const uint8_t *buf, uint32_t len,
                                                        struct gbpvg_decode_segment_header *out)
{
    memset(out, 0, sizeof(*out));
    if (len < 12) {
        return;
    }
    memcpy(&out->segment_size, buf + 0x00, 4);
    out->encoder_type = buf[0x04];
    out->reuse_flag   = buf[0x05];
    out->keep_flag    = buf[0x06];
    /* buf[0x07] is pad, not carried */
    memcpy(&out->inner_opcode, buf + 0x08, 4);
    if (len >= 16) {
        memcpy(&out->inner_total_length, buf + 0x0c, 4);
    }
    out->valid = true;
}

/* Parses the render-pass depth-attachment hypothesis (see struct
 * gbpvg_decode_render_pass_depth_hypothesis's own comment for the full
 * field map and why this specific interpretation is well-motivated, not
 * just one of many equally-plausible readings). Only called when the
 * caller already knows inner_opcode==0x1a (RenderDescribeRenderPass) -
 * this function doesn't check that itself, matching gbpvg_decode_parse_
 * segment_header's own convention of trusting the caller for context it
 * already has. Fails closed (out->valid stays false) if buf is too short
 * to reach clear_depth (payload offset 0x1c, i.e. buf offset 0x2c) -
 * the field this hypothesis is actually anchored on. */
static inline void gbpvg_decode_parse_render_pass_depth_hypothesis(
    const uint8_t *buf, uint32_t len,
    struct gbpvg_decode_render_pass_depth_hypothesis *out)
{
    memset(out, 0, sizeof(*out));
    if (len < 0x2c + 8u) {
        return;
    }
    memcpy(&out->texture_ref, buf + 0x10, 4);
    memcpy(&out->resolve_texture_ref, buf + 0x14, 4);
    memcpy(&out->load_action, buf + 0x24, 2);
    memcpy(&out->store_action, buf + 0x26, 2);
    memcpy(&out->clear_depth, buf + 0x2c, 8);
    out->valid = true;
}

/* Structure-only parser for color attachment 0 - see struct
 * gbpvg_decode_render_pass_color0_hypothesis's own comment for why this
 * is not yet wired into any execution path. Fails closed if buf is too
 * short to reach clear_color[3] (the last field, ending at segment-
 * absolute 0x98) - the same real captured sample that satisfies the
 * depth hypothesis (60 bytes) is nowhere near long enough for this one. */
static inline void gbpvg_decode_parse_render_pass_color0_hypothesis(
    const uint8_t *buf, uint32_t len,
    struct gbpvg_decode_render_pass_color0_hypothesis *out)
{
    memset(out, 0, sizeof(*out));
    if (len < 0x98u) {
        return;
    }
    memcpy(&out->texture_ref, buf + 0x5c, 4);
    memcpy(&out->resolve_texture_ref, buf + 0x60, 4);
    memcpy(&out->load_action, buf + 0x70, 2);
    memcpy(&out->store_action, buf + 0x72, 2);
    memcpy(&out->clear_color[0], buf + 0x78, 8);
    memcpy(&out->clear_color[1], buf + 0x80, 8);
    memcpy(&out->clear_color[2], buf + 0x88, 8);
    memcpy(&out->clear_color[3], buf + 0x90, 8);
    out->valid = true;
}

/* Looks up an inner PGCmdHeader opcode's name in the table matching a given
 * segment encoder_type (see the three gbpvg_decode_inner_opcode_names_*
 * tables above) - a separate namespace per encoder type, not one shared
 * table. Returns "UNKNOWN" for an unrecognized (opcode, encoder_type) pair,
 * same fail-open-for-logging-only convention as gbpvg_decode_opcode_name. */
static inline const char *gbpvg_decode_lookup_inner_opcode_name(uint8_t encoder_type,
                                                                    uint32_t inner_opcode)
{
    switch (encoder_type) {
    case 0:
    case 1:
        return gbpvg_decode_opcode_name(gbpvg_decode_inner_opcode_names_compute,
                                          sizeof(gbpvg_decode_inner_opcode_names_compute)
                                              / sizeof(gbpvg_decode_inner_opcode_names_compute[0]),
                                          inner_opcode);
    case 2:
        return gbpvg_decode_opcode_name(gbpvg_decode_inner_opcode_names_render,
                                          sizeof(gbpvg_decode_inner_opcode_names_render)
                                              / sizeof(gbpvg_decode_inner_opcode_names_render[0]),
                                          inner_opcode);
    default:
        return gbpvg_decode_opcode_name(gbpvg_decode_inner_opcode_names_blit,
                                          sizeof(gbpvg_decode_inner_opcode_names_blit)
                                              / sizeof(gbpvg_decode_inner_opcode_names_blit[0]),
                                          inner_opcode);
    }
}

/* Heuristic aid, not a decoder: scans every byte offset in buf for an
 * 8-byte little-endian IEEE-754 double whose value looks like a plausible
 * real GPU parameter (a scale, a clear-color component, a small integer
 * count) rather than noise. Same technique libapplegfx-vulkan's own comment
 * documents using to spot RenderDescribeRenderPass's misread-as-u32 double
 * fields (recognizing 1.0's bit pattern at an unaligned offset) - this
 * generalizes it into a reusable scan instead of one hand-found instance,
 * so a future real capture can be checked automatically.
 *
 * CORRECTED (2026-08-01, caught by this file's own new replay fixture
 * before it ever ran against a real boot): an earlier version only
 * excluded NaN/Inf and capped magnitude at 1e6, which is nowhere near
 * strict enough - most arbitrary byte patterns read as a double land on an
 * IEEE-754 *subnormal* (biased exponent field == 0, magnitude anywhere
 * from 0 up to ~2.2e-308), which is "not NaN/Inf" and "small" but is still
 * just noise, not a real parameter; on the one real captured sample this
 * scanner has ever run against, subnormal noise hits filled the entire
 * candidate quota before the scan ever reached the one real, confirmed
 * double (1.0 at offset 0x2c) later in the buffer - a second, related
 * pass of that same bug also had to be caught: a long run of literal zero
 * bytes (already visible as such in the plain hex dump) produces a long
 * run of "0.0 is a legitimate value" matches that has the identical
 * quota-exhaustion effect. Fixed by requiring a *normal* double (biased
 * exponent in 1..2046, IEEE-754's own "not subnormal, not Inf/NaN, not
 * zero" range) and a tighter, still-generous magnitude band (real GPU
 * parameters in this space - viewport extents, clear colors, scale
 * factors - are never subnormal-small or DBL_MAX-huge); exact 0.0 is
 * deliberately left excluded now, not special-cased back in - its bit
 * pattern shares the same all-zero exponent field as subnormal noise, and
 * it needs no "candidate" callout since it's already trivially visible in
 * the hex dump this scan runs alongside. Returns the number of candidates
 * written to out (bounded by max_out); overlapping candidates (every
 * offset checked, not just 8-aligned ones) are intentional - the one real
 * confirmed instance so far sits at an unaligned offset. */
static inline uint32_t gbpvg_decode_scan_double_candidates(const uint8_t *buf, uint32_t len,
                                                              struct gbpvg_double_candidate *out,
                                                              uint32_t max_out)
{
    uint32_t found = 0;
    uint32_t off;

    if (len < 8) {
        return 0;
    }
    for (off = 0; off + 8 <= len && found < max_out; off++) {
        double v;
        uint64_t bits;
        uint32_t biased_exp;

        memcpy(&v, buf + off, 8);
        if (isnan(v) || isinf(v)) {
            continue;
        }
        memcpy(&bits, &v, 8);
        biased_exp = (uint32_t)((bits >> 52) & 0x7ffu);
        if (biased_exp == 0) {
            /* subnormal (includes exact 0.0, whose bit pattern has the
             * same all-zero exponent field) - the overwhelming majority
             * of garbage-byte "candidates" this scanner used to wrongly
             * accept, and 0.0 itself is already trivially visible in the
             * raw hex dump this scan runs alongside, so it doesn't need a
             * "candidate" callout of its own. */
            continue;
        }
        if (fabs(v) < 1.0e-4 || fabs(v) > 1.0e6) {
            continue;
        }
        out[found].offset = off;
        out[found].value = v;
        found++;
    }
    return found;
}

/* Sibling of gbpvg_decode_scan_double_candidates() at 4-byte width - see
 * struct gbpvg_float_candidate's own comment for why this isn't redundant
 * with the double scanner. Same normal/non-subnormal, bounded-magnitude
 * discipline, adapted for float32's narrower 8-bit exponent field (biased
 * exponent 0 = subnormal-or-zero, 0xff = Inf/NaN, so the "normal" range is
 * 1..254 here, not the double scanner's 1..2046). */
static inline uint32_t gbpvg_decode_scan_float32_candidates(const uint8_t *buf, uint32_t len,
                                                                struct gbpvg_float_candidate *out,
                                                                uint32_t max_out)
{
    uint32_t found = 0;
    uint32_t off;

    if (len < 4) {
        return 0;
    }
    for (off = 0; off + 4 <= len && found < max_out; off++) {
        float v;
        uint32_t bits;
        uint32_t biased_exp;

        memcpy(&v, buf + off, 4);
        if (isnan(v) || isinf(v)) {
            continue;
        }
        memcpy(&bits, &v, 4);
        biased_exp = (bits >> 23) & 0xffu;
        if (biased_exp == 0) {
            /* subnormal (includes exact 0.0f) - same reasoning as the
             * double scanner's identical exclusion. */
            continue;
        }
        if (fabsf(v) < 1.0e-4f || fabsf(v) > 1.0e6f) {
            continue;
        }
        out[found].offset = off;
        out[found].value = v;
        found++;
    }
    return found;
}

/* Third heuristic scanner - see struct gbpvg_small_int_candidate's own
 * comment for why the "zero on both sides" discriminator exists and what
 * it costs/buys versus a bare range check. Every offset checked (not just
 * 4-aligned), same rationale as the double/float32 scanners: the one
 * confirmed real field so far sits at an unaligned offset. */
static inline uint32_t gbpvg_decode_scan_small_int_candidates(const uint8_t *buf, uint32_t len,
                                                                  struct gbpvg_small_int_candidate *out,
                                                                  uint32_t max_out)
{
    uint32_t found = 0;
    uint32_t off;

    if (len < 4) {
        return 0;
    }
    for (off = 0; off + 4 <= len && found < max_out; off++) {
        uint32_t v;
        bool prev_zero, next_zero;

        memcpy(&v, buf + off, 4);
        if (v == 0 || v > 64) {
            continue;
        }
        prev_zero = (off == 0) || (buf[off - 1] == 0);
        next_zero = (off + 4 >= len) || (buf[off + 4] == 0);
        if (!prev_zero || !next_zero) {
            continue;
        }
        out[found].offset = off;
        out[found].value = v;
        found++;
    }
    return found;
}

/* RESOLVED (2026-07-31, real boot): payload is [u32 display_index][u32
 * shared_state_pfn]. See gb_pvg_proto.md's BREAKTHROUGH section, Fix 7,
 * for the full real-byte-layout provenance (sourced from
 * libapplegfx-vulkan's annotated kext disassembly, including the
 * load-bearing +0x104=0xC field). */
static inline void gbpvg_decode_dsw32(struct gbpvg_decode_state *s, uint64_t base,
                                        uint32_t off, uint32_t v)
{
    s->ops->mem_write(s->ctx, base + off, &v, 4);
}

static inline void gbpvg_decode_dsw16(struct gbpvg_decode_state *s, uint64_t base,
                                        uint32_t off, uint16_t v)
{
    s->ops->mem_write(s->ctx, base + off, &v, 2);
}

/* Publishes the display descriptor, field by field, exactly as the reference
 * host does (reims-vgpu fill_display_descriptor). The page is shared: the guest
 * owns +0x104 (event enable mask), +0xe00/+0xe04 (cursor) and the chromaticity
 * block, and reads +0x100 (pending) read-clear, so none of those are touched
 * here. Corrected 2026-10-07: earlier code wrote pixels where the guest reads
 * millimetres, put fb_len in the cursor-features word, laid the timing entry
 * out as two u32, and pre-set +0x100/+0x104. */
#define GBPVG_DISPLAY_WIDTH_MM  480u
#define GBPVG_DISPLAY_HEIGHT_MM 270u
#define GBPVG_DISPLAY_REFRESH_HZ 120u

static inline void gbpvg_decode_write_display_shared_state_blob(struct gbpvg_decode_state *s,
                                                                  uint64_t ss_gpa,
                                                                  uint32_t display_index)
{
    static const struct { uint16_t w, h; } modes[] = {
        { GBPVG_FB_DEFAULT_WIDTH, GBPVG_FB_DEFAULT_HEIGHT },
        { 1440, 1080 }, { 1280, 1024 }, { 3840, 2160 },
    };
    uint32_t i;
    float wf = (float)GBPVG_DISPLAY_WIDTH_MM, hf = (float)GBPVG_DISPLAY_HEIGHT_MM;
    uint32_t wbits, hbits;

    memcpy(&wbits, &wf, 4);
    memcpy(&hbits, &hf, 4);
    gbpvg_decode_dsw32(s, ss_gpa, 0x000, 1u);                              /* serial */
    s->ops->mem_write(s->ctx, ss_gpa + 0x004, "QEMU display", 13);          /* product name */
    gbpvg_decode_dsw16(s, ss_gpa, 0x012, (uint16_t)display_index);
    gbpvg_decode_dsw16(s, ss_gpa, 0x014, (uint16_t)GBPVG_DISPLAY_WIDTH_MM);  /* mm */
    gbpvg_decode_dsw16(s, ss_gpa, 0x016, (uint16_t)GBPVG_DISPLAY_HEIGHT_MM);
    gbpvg_decode_dsw32(s, ss_gpa, 0x018, 512u | (512u << 16));              /* cursor max w|h */
    gbpvg_decode_dsw32(s, ss_gpa, 0x01c, 0u);                               /* features */
    {
        /* cursor features: 3 = hardware cursor (SHOW|MOVE), 0 = none, the guest then draws the pointer itself.
         * GBPVG_CURSOR_FEATURES overrides. */
        const char *cf = getenv("GBPVG_CURSOR_FEATURES");

        gbpvg_decode_dsw32(s, ss_gpa, 0x020, cf ? (uint32_t)strtoul(cf, NULL, 0) : 3u);
    }
    gbpvg_decode_dsw32(s, ss_gpa, 0x024, wbits);
    gbpvg_decode_dsw32(s, ss_gpa, 0x028, hbits);
    gbpvg_decode_dsw16(s, ss_gpa, 0x208, (uint16_t)(sizeof(modes) / sizeof(modes[0])));
    for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        uint8_t e[16] = {0};
        uint32_t refresh = GBPVG_DISPLAY_REFRESH_HZ << 16;

        memcpy(e + 0, &modes[i].w, 2);
        memcpy(e + 2, &modes[i].h, 2);
        memcpy(e + 4, &refresh, 4);
        s->ops->mem_write(s->ctx, ss_gpa + 0x210 + i * 0x10, e, sizeof(e));
    }
    gbpvg_decode_logf(s, false,
                       "gb-pvg: display[%u] published descriptor at 0x%"PRIx64
                       " (%ux%u mm, %zu modes, %u Hz); +0x100/+0x104 left to the guest",
                       display_index, ss_gpa, GBPVG_DISPLAY_WIDTH_MM, GBPVG_DISPLAY_HEIGHT_MM,
                       sizeof(modes) / sizeof(modes[0]), GBPVG_DISPLAY_REFRESH_HZ);
}

static inline void gbpvg_decode_handle_child_setup_shared_state(struct gbpvg_decode_state *s,
                                                                  uint32_t chan1based, uint64_t base,
                                                                  uint32_t off,
                                                                  const struct gpvg_pkt_header *hdr)
{
    char hex[GBPVG_HEX_BUF_BYTES];
    uint32_t payload_len = gbpvg_decode_dump_payload(s, base, off, hdr, hex, sizeof(hex));

    gbpvg_decode_logf(s, false,
                       "gb-pvg: child ch=%u SETUP_SHARED_STATE received, stamp_count=%u "
                       "payload_len=%u: %s",
                       chan1based, hdr->stamp_count, payload_len, hex);

    if (!s->milestone_setup_shared_state_seen) {
        s->milestone_setup_shared_state_seen = true;
        gbpvg_decode_logf(s, false, "gb-pvg: MILESTONE first SETUP_SHARED_STATE (ch=%u)",
                           chan1based);
    }

    if (payload_len >= 8) {
        uint32_t stamps_bytes = (uint32_t)hdr->stamp_count * 8u;
        uint32_t payload_off = off + (uint32_t)sizeof(*hdr) + stamps_bytes;
        uint32_t display_index = 0, pfn = 0;

        gbpvg_ring_read(s, base, payload_off + 0, &display_index, sizeof(display_index));
        gbpvg_ring_read(s, base, payload_off + 4, &pfn, sizeof(pfn));

        if (pfn != 0) {
            uint64_t ss_gpa = (uint64_t)pfn << 12;

            gbpvg_decode_write_display_shared_state_blob(s, ss_gpa, display_index);

            /* The first display latches; a re-SETUP of the same pipe replaces the
             * page and restarts the ONLINE handshake (reims logs this as reinit). */
            if (!s->shared_state_known || display_index == s->display_index) {
                s->shared_state_gpa = ss_gpa;
                s->display_index = display_index;
                s->shared_state_known = true;
                s->online_acked = false;
                if (s->ops->on_display_setup) {
                    s->ops->on_display_setup(s->ctx);
                }
            }
        }
    }
}

/* PARTIALLY RESOLVED (2026-07-31, single real sample each - see
 * gb_pvg_proto.md's "Phase B, offline decode pass 1"/"live boot
 * regression" sections): PRESENT_FRAME's one observed payload is 16
 * bytes/4 u32 fields; DISPLAY_SWAP's is 25 bytes/6 u32 fields + 1 trailing
 * byte. Both are logged as named fields below when the length matches
 * that single sample, purely for visibility - one instance each isn't
 * enough to say which fields are constant vs varying, so nothing here is
 * acted on and the raw hex dump is kept alongside. Any other length falls
 * back to hex-dump-only, same as before. */
/* Logs which DEFINE_TASK2-registered tasks have never appeared in a single
 * EXEC_INDIRECT2 - the automated version of the manual log archaeology
 * behind gb_pvg_proto.md's "3 of 4 registered tasks never submit anything"
 * finding (2026-08-01). Silent (no log line at all) when every known task
 * has submitted at least once, so a healthy boot doesn't get noisier. */
static inline void gbpvg_decode_log_task_submission_summary(struct gbpvg_decode_state *s)
{
    char buf[192];
    size_t pos = 0;
    uint32_t task_id;
    bool any_silent = false;

    buf[0] = '\0';
    for (task_id = 0; task_id < GBPVG_MAX_EXEC_TASKS; task_id++) {
        if (s->exec_task_roots[task_id].known && !s->exec_task_roots[task_id].ever_submitted) {
            int n = snprintf(buf + pos, sizeof(buf) - pos, "%s%u", any_silent ? "," : "", task_id);
            if (n < 0 || (size_t)n >= sizeof(buf) - pos) {
                break;
            }
            pos += (size_t)n;
            any_silent = true;
        }
    }

    if (any_silent) {
        gbpvg_decode_logf(s, false,
                           "gb-pvg: task submission summary - registered but never submitted: [%s]",
                           buf);
    }
}

/* Newer guests (macOS 27: display op 0x8 with a 40-byte payload, reims-vgpu issue #118 "undecoded=28") send packets longer
 * than the decoder knows. The known prefix stays valid, so processing continues; the unknown tail is reported once per
 * (opcode, length) at WARN with a hex dump so it can be decoded offline. Returns true when the payload is longer than known. */
static inline bool gbpvg_decode_note_long_payload(struct gbpvg_decode_state *s, bool is_root, uint32_t chan_num,
                                                    const char *opcode_name, uint32_t opcode, uint64_t base,
                                                    uint32_t payload_off, uint32_t payload_len, uint32_t known_len)
{
    uint32_t key = (opcode << 20) | (payload_len & 0xfffffu) | (is_root ? 0x80000000u : 0u);
    uint8_t tail[128];
    char hex[sizeof(tail) * 3 + 1];
    uint32_t n = payload_len - known_len < sizeof(tail) ? payload_len - known_len : (uint32_t)sizeof(tail);
    uint32_t i, pos = 0;
    void (*sink)(void *, const char *);
    char line[sizeof(hex) + 160];

    if (payload_len <= known_len) {
        return false;
    }
    for (i = 0; i < s->nlong_seen && i < 32; i++) {
        if (s->long_seen[i] == key) {
            return true;
        }
    }
    if (s->nlong_seen < 32) {
        s->long_seen[s->nlong_seen++] = key;
    }
    hex[0] = '\0';
    if (gbpvg_ring_read(s, base, payload_off + known_len, tail, n)) {
        for (i = 0; i < n; i++) {
            pos += (uint32_t)snprintf(hex + pos, sizeof(hex) - pos, "%02x ", tail[i]);
        }
    } else {
        snprintf(hex, sizeof(hex), "<tail DMA read failed>");
    }
    snprintf(line, sizeof(line), "gb-pvg: %s ch=%u %s payload_len=%u, decoder knows %u: undecoded=%u tail (first %u bytes, "
             "known prefix still processed): %s", is_root ? "root" : "child", chan_num, opcode_name, payload_len, known_len,
             payload_len - known_len, n, hex);
    sink = s->ops->log_warn ? s->ops->log_warn : s->ops->log_guest_error;
    if (sink) {
        sink(s->ctx, line);
    }
    return true;
}

static inline void gbpvg_decode_handle_child_present(struct gbpvg_decode_state *s,
                                                       uint32_t chan1based, uint64_t base,
                                                       uint32_t off, const char *opcode_name,
                                                       const struct gpvg_pkt_header *hdr)
{
    char hex[GBPVG_HEX_BUF_BYTES];
    uint32_t payload_len = gbpvg_decode_dump_payload(s, base, off, hdr, hex, sizeof(hex));
    uint32_t stamps_bytes = (uint32_t)hdr->stamp_count * 8u;
    uint32_t payload_off = off + (uint32_t)sizeof(*hdr) + stamps_bytes;

    gbpvg_decode_logf(s, false, "gb-pvg: child ch=%u %s received, payload_len=%u: %s",
                       chan1based, opcode_name, payload_len, hex);
    gbpvg_decode_note_long_payload(s, false, chan1based, opcode_name, hdr->opcode, base, payload_off, payload_len,
                                   hdr->opcode == GPVG_CHILD_OP_DISPLAY_SWAP ? 25u : 16u);

    if (payload_len == 16) {
        uint32_t f[4] = {0};
        uint32_t i;

        for (i = 0; i < 4; i++) {
            gbpvg_ring_read(s, base, payload_off + i * 4, &f[i], sizeof(f[i]));
        }
        gbpvg_decode_logf(s, false,
                           "gb-pvg: child ch=%u %s fields=[0x%x,0x%x,0x%x,0x%x] (single sample, "
                           "constant vs varying unconfirmed)",
                           chan1based, opcode_name, f[0], f[1], f[2], f[3]);
    } else if (payload_len == 25) {
        uint32_t f[6] = {0};
        uint8_t tail = 0;
        uint32_t i;

        for (i = 0; i < 6; i++) {
            gbpvg_ring_read(s, base, payload_off + i * 4, &f[i], sizeof(f[i]));
        }
        gbpvg_ring_read(s, base, payload_off + 24, &tail, sizeof(tail));
        gbpvg_decode_logf(s, false,
                           "gb-pvg: child ch=%u %s fields=[0x%x,0x%x,0x%x,0x%x,0x%x,0x%x] tail=0x%x "
                           "(single sample, constant vs varying unconfirmed)",
                           chan1based, opcode_name, f[0], f[1], f[2], f[3], f[4], f[5], tail);
    }

    if (!s->milestone_present_frame_seen) {
        s->milestone_present_frame_seen = true;
        gbpvg_decode_logf(s, false, "gb-pvg: MILESTONE first %s (ch=%u)", opcode_name, chan1based);
    }

    s->present_frame_count++;
    if (s->present_frame_count % 60u == 1u) {
        gbpvg_decode_log_task_submission_summary(s);
    }

    if (s->ops->present_frame) {
        s->ops->present_frame(s->ctx);
    }
    if (s->ops->display_present && payload_len >= 12) {
        uint32_t stamps_bytes = (uint32_t)hdr->stamp_count * 8u;
        uint32_t po = off + (uint32_t)sizeof(*hdr) + stamps_bytes;
        uint32_t w[3] = {0, 0, 0};

        gbpvg_ring_read(s, base, po + 0, &w[0], 4);
        gbpvg_ring_read(s, base, po + 4, &w[1], 4);
        gbpvg_ring_read(s, base, po + 8, &w[2], 4);
        if (hdr->opcode == GPVG_CHILD_OP_PRESENT_X86) {
            s->ops->display_present(s->ctx, w[0], w[1]);          /* [pipe, surface, task] */
        } else if (hdr->opcode == GPVG_CHILD_OP_PRESENT_GAMMA_X86) {
            s->ops->display_present(s->ctx, w[0], w[2]);          /* [pipe, task, surface, ...] */
        }
    }
    if (s->ops->display_present_complete) {
        s->ops->display_present_complete(s->ctx);
    }
}

static inline void gbpvg_decode_handle_child_online_ack(struct gbpvg_decode_state *s,
                                                          uint32_t chan1based,
                                                          const struct gpvg_pkt_header *hdr)
{
    gbpvg_decode_logf(s, false,
                       "gb-pvg: child ch=%u ONLINE_ACK received (size=%u), shared_state_known=%d",
                       chan1based, hdr->total_size, s->shared_state_known);

    s->online_ack_count++;
    if (!s->milestone_online_ack_seen) {
        s->milestone_online_ack_seen = true;
        gbpvg_decode_logf(s, false, "gb-pvg: MILESTONE first ONLINE_ACK (ch=%u)", chan1based);
    }
    if (!s->milestone_online_ack_baseline_seen &&
        s->online_ack_count >= GBPVG_ONLINE_ACK_OBSERVED_BASELINE) {
        s->milestone_online_ack_baseline_seen = true;
        gbpvg_decode_logf(s, false,
                           "gb-pvg: MILESTONE ONLINE_ACK count reached the observed baseline "
                           "(%u)", GBPVG_ONLINE_ACK_OBSERVED_BASELINE);
    }

    s->online_acked = true;
    if (s->ops->on_online_ack) {
        s->ops->on_online_ack(s->ctx);
    }
}

/* RESOLVED (2026-07-31, offline decode pass over the post-ONLINE_ACK burst -
 * see gb_pvg_proto.md's "Phase B, offline decode pass 1" section for the
 * full byte-level evidence): MAP_MEMORY2 inserts, UNMAP_MEMORY removes.
 * Every field here is driver-controlled (see gb_pvg_proto.md's
 * "Untrusted-input rule"), so rejections are logged guest errors, never
 * assertions. GBPVG_RING_PAGE_BYTES (4096) doubles as the page-alignment
 * unit - the real page size on this platform. */
static inline void gbpvg_decode_map_insert(struct gbpvg_decode_state *s, bool is_root,
                                             uint32_t chan_num, uint32_t assoc_id,
                                             uint64_t addr, uint64_t length)
{
    struct gbpvg_task_mappings *task;
    uint32_t i;

    if (length == 0 || addr % GBPVG_RING_PAGE_BYTES != 0 || length % GBPVG_RING_PAGE_BYTES != 0) {
        gbpvg_decode_logf(s, true,
                           "gb-pvg: %s ch=%u MAP_MEMORY2 rejected: addr=0x%"PRIx64
                           " length=0x%"PRIx64" not page-aligned/non-zero",
                           is_root ? "root" : "child", chan_num, addr, length);
        return;
    }

    if (assoc_id >= GBPVG_MAX_TASKS) {
        gbpvg_decode_logf(s, true,
                           "gb-pvg: %s ch=%u MAP_MEMORY2 rejected: assoc_id=%u out of the "
                           "observed 0-%u range, declining rather than guessing a bucket",
                           is_root ? "root" : "child", chan_num, assoc_id, GBPVG_MAX_TASKS - 1);
        return;
    }
    task = &s->tasks[assoc_id];
    if (!task->mappings) {
        task->mappings = calloc(GBPVG_MAX_MAPPINGS, sizeof(*task->mappings));
        if (!task->mappings) {
            return;
        }
    }

    for (i = 0; i < task->mapping_count; i++) {
        uint64_t a = task->mappings[i].addr, l = task->mappings[i].length;

        if (addr < a + l && a < addr + length) {
            gbpvg_decode_logf(s, true,
                               "gb-pvg: %s ch=%u MAP_MEMORY2 rejected: addr=0x%"PRIx64
                               " length=0x%"PRIx64" overlaps existing mapping addr=0x%"PRIx64
                               " length=0x%"PRIx64" in assoc_id=%u",
                               is_root ? "root" : "child", chan_num, addr, length, a, l,
                               assoc_id);
            return;
        }
    }

    if (task->mapping_count >= GBPVG_MAX_MAPPINGS) {
        gbpvg_decode_logf(s, true,
                           "gb-pvg: %s ch=%u MAP_MEMORY2 rejected: mapping table full (%u "
                           "entries) for assoc_id=%u, addr=0x%"PRIx64" length=0x%"PRIx64,
                           is_root ? "root" : "child", chan_num, GBPVG_MAX_MAPPINGS, assoc_id,
                           addr, length);
        return;
    }

    task->mappings[task->mapping_count].addr = addr;
    task->mappings[task->mapping_count].length = length;
    task->mapping_count++;
    gbpvg_diag_note(s, assoc_id, GBPVG_EV_MAP, addr, length);

    gbpvg_decode_logf(s, false,
                       "gb-pvg: %s ch=%u MAP_MEMORY2 addr=0x%"PRIx64" length=0x%"PRIx64
                       " assoc_id=%u (%u live mappings in this bucket)",
                       is_root ? "root" : "child", chan_num, addr, length, assoc_id,
                       task->mapping_count);
}

static inline void gbpvg_decode_map_remove(struct gbpvg_decode_state *s, bool is_root,
                                             uint32_t chan_num, uint32_t assoc_id,
                                             uint64_t addr, uint64_t length)
{
    struct gbpvg_task_mappings *task;
    uint32_t i;

    if (assoc_id >= GBPVG_MAX_TASKS) {
        gbpvg_decode_logf(s, true,
                           "gb-pvg: %s ch=%u UNMAP_MEMORY rejected: assoc_id=%u out of the "
                           "observed 0-%u range, declining rather than guessing a bucket",
                           is_root ? "root" : "child", chan_num, assoc_id, GBPVG_MAX_TASKS - 1);
        return;
    }
    task = &s->tasks[assoc_id];

    for (i = 0; i < task->mapping_count; i++) {
        if (task->mappings[i].addr == addr && task->mappings[i].length == length) {
            task->mappings[i] = task->mappings[task->mapping_count - 1];
            task->mapping_count--;
            gbpvg_diag_note(s, assoc_id, GBPVG_EV_UNMAP, addr, length);
            gbpvg_decode_logf(s, false,
                               "gb-pvg: %s ch=%u UNMAP_MEMORY addr=0x%"PRIx64" length=0x%"PRIx64
                               " assoc_id=%u (%u live mappings in this bucket)",
                               is_root ? "root" : "child", chan_num, addr, length, assoc_id,
                               task->mapping_count);
            return;
        }
    }

    gbpvg_diag_note(s, assoc_id, GBPVG_EV_UNMAP_MISS, addr, length);
    gbpvg_decode_logf(s, true,
                       "gb-pvg: %s ch=%u UNMAP_MEMORY addr=0x%"PRIx64" length=0x%"PRIx64
                       " assoc_id=%u matched no live mapping in this bucket",
                       is_root ? "root" : "child", chan_num, addr, length, assoc_id);
}

/* Search every task bucket's live mappings for one containing `addr` -
 * EXEC_INDIRECT2's trailer carries no assoc_id/task-identifying field of
 * its own (confirmed: its only fields are the constant [1, record_count, 1]
 * header, record_count records, and [cmd_buf_addr][cmd_buf_length] - no
 * room for one), so which bucket a given cmd_buf_addr belongs to can't be
 * narrowed down yet. Searching all buckets is honest about that limit while
 * still being real, structured diagnostic value over no lookup at all.
 * Returns true and fills *out_assoc_id, *out_mapping_addr, *out_mapping_length
 * on a hit. */
static inline bool gbpvg_decode_find_mapping_containing(struct gbpvg_decode_state *s,
                                                          uint64_t addr,
                                                          uint32_t *out_assoc_id,
                                                          uint64_t *out_mapping_addr,
                                                          uint64_t *out_mapping_length)
{
    uint32_t t, i;

    for (t = 0; t < GBPVG_MAX_TASKS; t++) {
        struct gbpvg_task_mappings *task = &s->tasks[t];

        for (i = 0; i < task->mapping_count; i++) {
            uint64_t a = task->mappings[i].addr, l = task->mappings[i].length;

            if (addr >= a && addr < a + l) {
                *out_assoc_id = t;
                *out_mapping_addr = a;
                *out_mapping_length = l;
                return true;
            }
        }
    }
    return false;
}

/* Learn a task's page-table root from a real DEFINE_TASK2 packet -
 * field[0] is the task id, field[3] the root page's pfn (see
 * gb_pvg_proto.md's "DEFINE_TASK2's pfn dereferenced" sections; the
 * <<12 interpretation was cross-checked against libapplegfx-vulkan's
 * lagfx_task_translate() radix-tree root format and holds up). Declines
 * (does not overwrite) task ids outside GBPVG_MAX_EXEC_TASKS rather than
 * guessing a slot - same discipline as the assoc_id bucketing above. */
static inline void gbpvg_decode_learn_task_root(struct gbpvg_decode_state *s, bool is_root,
                                                  uint32_t chan_num, uint32_t task_id,
                                                  uint32_t root_pfn)
{
    if (task_id >= GBPVG_MAX_EXEC_TASKS) {
        gbpvg_decode_logf(s, true,
                           "gb-pvg: %s ch=%u DEFINE_TASK2 task_id=%u out of the observed "
                           "0-%u range, declining to track its page-table root",
                           is_root ? "root" : "child", chan_num, task_id,
                           GBPVG_MAX_EXEC_TASKS - 1);
        return;
    }
    s->exec_task_roots[task_id].known = true;
    s->exec_task_roots[task_id].root_page_pfn = root_pfn;
    gbpvg_diag_note(s, task_id, GBPVG_EV_DEFINE, root_pfn, 0);
    /* A (re)defined task has no object list until its own SET_OBJECT_LIST
     * says so - reset explicitly rather than leave a slot's previous
     * occupant's list in place. Matches reims-vgpu's own real, tested
     * contract (see struct gbpvg_task_root's comment); the failure mode
     * this avoids is a lookup for the new task silently resolving the old
     * task's list because nothing ever cleared the slot. */
    s->exec_task_roots[task_id].object_list_pfn = 0;
    s->exec_task_roots[task_id].object_list_count = 0;
}

/* Translate a task-virtual address to a real GPA via the 3-level radix
 * page table rooted at that task's root_page_pfn - mirrors
 * libapplegfx-vulkan's lagfx_task_translate() (src/handlers/compute/
 * exec_cmdbuf.c) exactly, including its guards: an unknown task, an
 * unpopulated root (root_page_pfn == 0, a legitimate "not yet
 * initialized" state, not corruption - matches this project's own
 * observed all-zero DEFINE_TASK2 dereferences), or levels outside 1-4
 * all fail closed (return false) rather than misreading garbage as a
 * real address. PTE format: bits 0-30 = next-PFN (interior) or data-PFN
 * (leaf); bit 31 is ignored. Corrected 2026-10-07 against reims-vgpu-wire. */
static inline bool gbpvg_decode_task_translate_ex(struct gbpvg_decode_state *s, uint32_t task_id,
                                                    uint64_t dev_addr, uint64_t *out_gpa, int *why)
{
    struct gbpvg_task_root *task;
    uint64_t header_gpa;
    uint32_t header[2] = {0};
    uint64_t page_idx;
    uint32_t node_pfn;
    int shift;

    *why = GBPVG_XL_OK;
    if (task_id >= GBPVG_MAX_EXEC_TASKS) {
        *why = GBPVG_XL_TASK_RANGE;
        return false;
    }
    task = &s->exec_task_roots[task_id];
    if (!task->known || task->root_page_pfn == 0u) {
        *why = GBPVG_XL_ROOT_UNKNOWN;
        return false;
    }

    header_gpa = (uint64_t)task->root_page_pfn << 12;
    if (!s->ops->mem_read(s->ctx, header_gpa, header, sizeof(header))) {
        *why = GBPVG_XL_HEADER_READ;
        return false;
    }
    if (header[0] == 0u || header[1] == 0u || header[1] > 4u) {
        *why = GBPVG_XL_HEADER_BAD;
        return false;
    }

    page_idx = dev_addr >> 12;
    node_pfn = header[0];
    shift = (int)(header[1] - 1u) * 10;

    while (shift > 0) {
        uint64_t idx = (page_idx >> shift) & 0x3ffu;
        uint64_t pte_gpa = ((uint64_t)node_pfn << 12) + idx * 4u;
        uint32_t pte = 0;

        if (!s->ops->mem_read(s->ctx, pte_gpa, &pte, sizeof(pte))) {
            *why = GBPVG_XL_PTE_READ;
            return false;
        }
        if (pte == 0u) {
            *why = GBPVG_XL_PTE_ZERO;
            return false;
        }
        /* Bit 31 is not a leaf flag: the walk always descends exactly `depth`
         * levels and masks it off (reims-vgpu-wire page_table.rs walk). */
        if ((pte & 0x7fffffffu) == 0u) {
            *why = GBPVG_XL_PTE_ZERO;
            return false;
        }
        node_pfn = pte & 0x7fffffffu;
        shift -= 10;
    }

    {
        uint64_t leaf_idx = page_idx & 0x3ffu;
        uint64_t leaf_pte_gpa = ((uint64_t)node_pfn << 12) + leaf_idx * 4u;
        uint32_t leaf_pte = 0;

        if (!s->ops->mem_read(s->ctx, leaf_pte_gpa, &leaf_pte, sizeof(leaf_pte))) {
            *why = GBPVG_XL_PTE_READ;
            return false;
        }
        if (leaf_pte == 0u) {
            *why = GBPVG_XL_LEAF_ZERO;
            return false;
        }
        *out_gpa = (((uint64_t)(leaf_pte & 0x7fffffffu)) << 12) | (dev_addr & 0xfffu);
        return true;
    }
}

/* Read the whole leaf page table (1024 PTEs, 4 MiB of task address space) that maps `dev_addr`, so a transfer
 * that spans many pages translates each of them with an array lookup instead of a fresh page-table walk. */
static inline bool gbpvg_decode_task_leaf(struct gbpvg_decode_state *s, uint32_t task_id, uint64_t dev_addr,
                                            uint32_t *ptes)
{
    struct gbpvg_task_root *task;
    uint32_t header[2] = {0};
    uint64_t page_idx = dev_addr >> 12;
    uint32_t node_pfn;
    int shift;

    if (task_id >= GBPVG_MAX_EXEC_TASKS) {
        return false;
    }
    task = &s->exec_task_roots[task_id];
    if (!task->known || task->root_page_pfn == 0u ||
        !s->ops->mem_read(s->ctx, (uint64_t)task->root_page_pfn << 12, header, sizeof(header)) ||
        header[0] == 0u || header[1] == 0u || header[1] > 4u) {
        return false;
    }
    node_pfn = header[0];
    for (shift = (int)(header[1] - 1u) * 10; shift > 0; shift -= 10) {
        uint32_t pte = 0;

        if (!s->ops->mem_read(s->ctx, ((uint64_t)node_pfn << 12) + ((page_idx >> shift) & 0x3ffu) * 4u, &pte, sizeof(pte)) ||
            (pte & 0x7fffffffu) == 0u) {
            return false;
        }
        node_pfn = pte & 0x7fffffffu;
    }
    return s->ops->mem_read(s->ctx, (uint64_t)node_pfn << 12, ptes, 4096);
}

static inline bool gbpvg_decode_task_translate(struct gbpvg_decode_state *s, uint32_t task_id,
                                                 uint64_t dev_addr, uint64_t *out_gpa)
{
    int why;

    return gbpvg_decode_task_translate_ex(s, task_id, dev_addr, out_gpa, &why);
}

struct gbpvg_decode_object_entry {
    uint8_t object_type;
    uint32_t descriptor_length; /* 24 bits on the wire */
    uint64_t descriptor_gva;    /* task-virtual, not translated by this function */
};

/* Defensive cap on object_ref lookups, independent of the guest-supplied
 * object_list_count (see struct gbpvg_task_root's own comment on why that
 * field is never trusted as a hard bound by itself - every real capture
 * shows the same constant 0x100000 regardless of task). Real macOS
 * command streams reference at most a few hundred distinct resources per
 * submission; 4096 is a generous, still-bounded ceiling. */
#define GBPVG_OBJECT_LIST_MAX_SAFE_REF 4096u

/* Resolve one 12-byte object-list entry: [type:u8 | desc_len:u24] packed
 * as a little-endian u32, then an 8-byte task-virtual desc_gva - exact
 * wire format cross-checked against reims-vgpu's real, working
 * decode_list_object_entry() (src/runtime/decode/resource.rs) and
 * lookup_list_entry() (src/runtime/objects.rs, "entry_gva =
 * (object_list_pfn << page_shift) + ref*12 in the task GVA space").
 * Read is a single 12-byte DMA read after translation - like this file's
 * other post-translation reads (e.g. the EXEC_INDIRECT2 cmd_buf_bytes
 * dump). An entry that straddles two guest pages (every 341st ref) is
 * read in two page-sized pieces. */
static inline bool gbpvg_decode_resolve_object_entry(struct gbpvg_decode_state *s,
                                                        uint32_t task_id, uint32_t object_ref,
                                                        struct gbpvg_decode_object_entry *out)
{
    struct gbpvg_task_root *task;
    uint64_t entry_gva, entry_gpa;
    uint32_t packed = 0;
    uint64_t desc_gva = 0;

    if (task_id >= GBPVG_MAX_EXEC_TASKS || object_ref >= GBPVG_OBJECT_LIST_MAX_SAFE_REF) {
        return false;
    }
    task = &s->exec_task_roots[task_id];
    if (task->object_list_pfn == 0u) {
        return false;
    }

    entry_gva = ((uint64_t)task->object_list_pfn << 12) + (uint64_t)object_ref * 12u;
    {
        /* 4096 is not a multiple of 12: every 341st entry (ref 341, 682, ...) straddles two guest pages,
         * which may be backed differently, so each page-sized piece is translated on its own. */
        uint8_t raw[12];
        uint32_t done = 0;

        while (done < sizeof(raw)) {
            uint32_t chunk = 4096u - (uint32_t)((entry_gva + done) & 0xfffu);

            if (chunk > sizeof(raw) - done) {
                chunk = (uint32_t)sizeof(raw) - done;
            }
            if (!gbpvg_decode_task_translate(s, task_id, entry_gva + done, &entry_gpa) ||
                !s->ops->mem_read(s->ctx, entry_gpa, raw + done, chunk)) {
                return false;
            }
            done += chunk;
        }
        memcpy(&packed, raw, sizeof(packed));
        memcpy(&desc_gva, raw + 4, sizeof(desc_gva));
    }
    out->object_type = (uint8_t)(packed & 0xffu);
    out->descriptor_length = packed >> 8;
    out->descriptor_gva = desc_gva;
    return true;
}

#include "gb_pvg_exec.h"

/* NOT what an earlier pass of this analysis assumed: +0x00 does NOT
 * discriminate MAP_MEMORY2 from UNMAP_MEMORY (both opcodes carry the
 * identical {0,1,2} value set at that offset, including instances on the
 * *same* address+length pair across a map/unmap cycle) - the opcode
 * (already known by the caller, that's how it got dispatched here) is the
 * only reliable discriminator. See gb_pvg_proto.md's "Phase B, offline
 * decode pass 1" section for the full re-derivation and evidence this
 * correction is based on. +0x00's real meaning is still unconfirmed - it's
 * logged as `assoc_id` (a guess: same small-int range as SET_OBJECT_LIST's
 * list id) but not acted on. */
static inline void gbpvg_decode_handle_map_unmap(struct gbpvg_decode_state *s, bool is_root,
                                                   uint32_t chan_num, uint64_t base, uint32_t off,
                                                   const char *opcode_name, bool is_map,
                                                   const struct gpvg_pkt_header *hdr)
{
    char hex[GBPVG_HEX_BUF_BYTES];
    uint32_t payload_len = gbpvg_decode_dump_payload(s, base, off, hdr, hex, sizeof(hex));
    uint32_t stamps_bytes, payload_off, assoc_id = 0;
    uint64_t addr = 0, length = 0;

    if (payload_len != 20) {
        gbpvg_decode_logf(s, true,
                           "gb-pvg: %s ch=%u %s has unexpected payload_len=%u (want 20), "
                           "declining structured decode: %s",
                           is_root ? "root" : "child", chan_num, opcode_name, payload_len, hex);
        return;
    }

    stamps_bytes = (uint32_t)hdr->stamp_count * 8u;
    payload_off = off + (uint32_t)sizeof(*hdr) + stamps_bytes;

    gbpvg_ring_read(s, base, payload_off + 0, &assoc_id, sizeof(assoc_id));
    gbpvg_ring_read(s, base, payload_off + 4, &addr, sizeof(addr));
    gbpvg_ring_read(s, base, payload_off + 12, &length, sizeof(length));

    gbpvg_decode_logf(s, false,
                       "gb-pvg: %s ch=%u %s assoc_id=%u addr=0x%"PRIx64" length=0x%"PRIx64,
                       is_root ? "root" : "child", chan_num, opcode_name, assoc_id, addr, length);

    if (is_map) {
        gbpvg_decode_map_insert(s, is_root, chan_num, assoc_id, addr, length);
    } else {
        gbpvg_decode_map_remove(s, is_root, chan_num, assoc_id, addr, length);
    }
}

/* RESOLVED (2026-07-31, live boot with real non-124-byte samples captured
 * via the hex-dump-on-mismatch added earlier this session): the payload is
 * [u32 1][u32 record_count][u32 1] (12-byte header - the middle field is
 * NOT a constant "4", it's the real record count, mislabeled in an earlier
 * pass that only ever saw one 124-byte sample), followed by `record_count`
 * 24-byte records ([u32 object_id][u32 0x100][16 bytes zero]), followed by
 * a fixed 16-byte trailer (content unconfirmed - every real sample so far
 * is short enough that it falls outside the 64-byte hex-dump cap).
 * payload_len = 12 + record_count*24 + 16 fits every real sample exactly:
 * record_count=2->76, 3->100 (x2), 4->124, 5->148 - see gb_pvg_proto.md's
 * "Phase B, EXEC_INDIRECT2 framing resolved" section for the full
 * verification. object_id is a small integer from the same handle
 * namespace as SET_OBJECT_LIST/DELETE_OBJECT's ids, not a memory address.
 * record_count is bounded defensively (GBPVG_EXEC_INDIRECT2_MAX_RECORDS)
 * since it's a guest-controlled field driving a read loop - untrusted
 * input, per gb_pvg_proto.md's rule. */
#define GBPVG_EXEC_INDIRECT2_MAX_RECORDS 32u

static inline void gbpvg_decode_handle_child_exec_indirect2(struct gbpvg_decode_state *s,
                                                               uint32_t chan1based, uint64_t base,
                                                               uint32_t off,
                                                               const struct gpvg_pkt_header *hdr)
{
    char hex[GBPVG_HEX_BUF_BYTES];
    uint32_t payload_len = gbpvg_decode_dump_payload(s, base, off, hdr, hex, sizeof(hex));
    uint32_t stamps_bytes = (uint32_t)hdr->stamp_count * 8u;
    uint32_t payload_off = off + (uint32_t)sizeof(*hdr) + stamps_bytes;
    uint32_t header[3] = {0};
    uint32_t record_count;
    char buf[192];
    size_t pos = 0;
    uint32_t i;

    if (!s->milestone_exec_indirect2_seen) {
        s->milestone_exec_indirect2_seen = true;
        gbpvg_decode_logf(s, false, "gb-pvg: MILESTONE first EXEC_INDIRECT2 (ch=%u)", chan1based);
    }

    gbpvg_exec_handle_packet(s, chan1based, base, payload_off, payload_len);

    if (payload_len < 12) {
        gbpvg_decode_logf(s, true,
                           "gb-pvg: child ch=%u EXEC_INDIRECT2 has payload_len=%u, too short "
                           "for even the 12-byte header, declining: %s",
                           chan1based, payload_len, hex);
        return;
    }

    for (i = 0; i < 3; i++) {
        gbpvg_ring_read(s, base, payload_off + i * 4, &header[i], sizeof(header[i]));
    }
    record_count = header[1];

    if (record_count > GBPVG_EXEC_INDIRECT2_MAX_RECORDS ||
        payload_len != 12u + record_count * 24u + 16u) {
        gbpvg_decode_logf(s, false,
                           "gb-pvg: child ch=%u EXEC_INDIRECT2 header=[%u,%u,%u] doesn't match "
                           "payload_len=%u (want 12+%u*24+16=%u), declining structured decode: %s",
                           chan1based, header[0], header[1], header[2], payload_len, record_count,
                           12u + record_count * 24u + 16u, hex);
        return;
    }

    /* SECURITY FIX (2026-08-01, found by this session's own no-boot code
     * review, before any real boot ever hit it): record_count is guest-
     * controlled (bounded to GBPVG_EXEC_INDIRECT2_MAX_RECORDS=32 above,
     * but that alone isn't enough) and each record_id is a full guest-
     * controlled u32 (up to 10 digits). 32 records at up to 11 bytes each
     * ("," + up to 10 digits) can need up to 352 bytes, well past this
     * 192-byte buf. The original loop had no bound on `pos`: once pos
     * exceeded sizeof(buf), the next iteration's `sizeof(buf) - pos`
     * (both size_t, unsigned) underflowed to a huge value, and `buf + pos`
     * formed a pointer past the array - a real, guest-triggerable stack
     * buffer overflow via snprintf, not a theoretical one. Fixed with the
     * same safe truncate-and-stop pattern already used by this file's own
     * newer double/float32/small_int candidate accumulation loops: bail
     * out before the write would overflow, rather than trusting the
     * accumulated offset to stay in bounds. */
    for (i = 0; i < record_count; i++) {
        uint32_t record_id = 0;
        int n;

        gbpvg_ring_read(s, base, payload_off + 12 + i * 24, &record_id, sizeof(record_id));
        n = snprintf(buf + pos, sizeof(buf) - pos, "%s%u", i == 0 ? "" : ",", record_id);
        if (n < 0 || (size_t)n >= sizeof(buf) - pos) {
            break;
        }
        pos += (size_t)n;
    }

    /* Diagnostic (2026-08-01): each record is a full 24-byte (6 x u32) slot -
     * the loop above has only ever read the first 4 bytes as "record_id",
     * silently discarding the other 20. Real Objective-C type-encoding
     * strings pulled from AppleParavirtGPUMetal.bundle this same session
     * name a real, compiled struct `AppleParavirtExecChunk = {u32 u32}` used
     * during real command-buffer construction (see gb_pvg_proto.md) - close
     * enough to this record layout to be worth capturing in full rather than
     * continuing to look at only the first field. Logging only (no behavior
     * change, no execution-path risk) - the point is to have the complete
     * bytes in hand the next time a real capture happens, instead of having
     * to add this after the fact again. */
    {
        char fullbuf[2560];
        size_t fpos = 0;

        for (i = 0; i < record_count; i++) {
            uint32_t fields[6] = {0};
            uint32_t j;
            int n;

            for (j = 0; j < 6; j++) {
                gbpvg_ring_read(s, base, payload_off + 12 + i * 24 + j * 4,
                                  &fields[j], sizeof(fields[j]));
            }
            n = snprintf(fullbuf + fpos, sizeof(fullbuf) - fpos,
                         "%s[%u,%u,%u,%u,%u,%u]", i == 0 ? "" : ",",
                         fields[0], fields[1], fields[2], fields[3], fields[4], fields[5]);
            if (n < 0 || (size_t)n >= sizeof(fullbuf) - fpos) {
                break;
            }
            fpos += (size_t)n;
        }
        gbpvg_decode_logf(s, false, "gb-pvg: child ch=%u EXEC_INDIRECT2 full record fields "
                           "(6 x u32 each, offsets +0/+4/+8/+12/+16/+20 within each 24-byte "
                           "record): %s", chan1based, fullbuf);
    }

    /* Diagnostic (2026-08-01): test, with real data, whether a record's
     * field[0] is an object-list ref - i.e. whether the "256"-tagged
     * records this project found earlier (see gb_pvg_proto.md) really are
     * resource references resolvable via the SET_OBJECT_LIST infrastructure
     * added this same session. Logging only - a resolve failure here is
     * completely expected and not logged as an error, since most records
     * are very unlikely to be valid object refs under this hypothesis; a
     * *success* is the interesting, rare signal worth surfacing. */
    {
        char resolvebuf[1024];
        size_t rpos = 0;
        bool any_resolved = false;

        for (i = 0; i < record_count; i++) {
            uint32_t record_id = 0;
            struct gbpvg_decode_object_entry entry;
            int n;

            gbpvg_ring_read(s, base, payload_off + 12 + i * 24, &record_id, sizeof(record_id));
            if (!gbpvg_decode_resolve_object_entry(s, header[0], record_id, &entry)) {
                continue;
            }
            n = snprintf(resolvebuf + rpos, sizeof(resolvebuf) - rpos,
                         "%s{ref=%u type=%u desc_len=%u desc_gva=0x%"PRIx64"}",
                         any_resolved ? "," : "", record_id, entry.object_type,
                         entry.descriptor_length, entry.descriptor_gva);
            if (n < 0 || (size_t)n >= sizeof(resolvebuf) - rpos) {
                break;
            }
            rpos += (size_t)n;
            any_resolved = true;
        }
        if (any_resolved) {
            gbpvg_decode_logf(s, false,
                               "gb-pvg: child ch=%u EXEC_INDIRECT2 record(s) resolved as real "
                               "object-list entries (unvalidated hypothesis test, see "
                               "gb_pvg_proto.md): %s", chan1based, resolvebuf);
        }
    }

    /* RESOLVED (2026-07-31, next boot after the dump cap was raised): the
     * trailer is [u64 cmd_buf_addr][u64 cmd_buf_length], confirmed (not
     * just hypothesized) by cross-referencing every trailer addr against
     * every real MAP_MEMORY2 address seen earlier in the same trace - 11
     * of 15 matched exactly (the remaining 4 shared one address never
     * mapped within that trace's capture window, most likely mapped
     * earlier in the same boot before the window started). addr is always
     * page-aligned; length is always a small, plausible byte count
     * (600-820 observed). See gb_pvg_proto.md's "EXEC_INDIRECT2 trailer
     * decoded" section for the full cross-reference evidence. Not used
     * for anything yet (map-table lookup, resource validation) - logged
     * only, matching this session's confirm-before-building discipline. */
    {
        uint64_t cmd_buf_addr = 0, cmd_buf_length = 0;
        /* Read the actual command-buffer bytes synchronously, right here,
         * before returning control to the guest. An earlier attempt to
         * dereference cmd_buf_addr from an external QEMU-monitor `xp`
         * command (seconds later, after this packet's completion stamp had
         * already fired) found nothing but zeros at every sample - this
         * device's completion stamps fire unconditionally/immediately
         * (Phase A behavior), so the guest very likely reuses/frees the
         * buffer the instant it sees completion. Reading inline, in the
         * same device-callback invocation that decoded the packet (which
         * runs under the BQL with the triggering vCPU halted), is the only
         * way to see real content before it's gone. */
        char cmdbuf_hex[GBPVG_HEX_BUF_BYTES];
        uint8_t cmdbuf_raw[GBPVG_PAYLOAD_DUMP_MAX_BYTES];
        uint32_t cmdbuf_dump_len;
        char map_info[96];
        uint32_t found_assoc_id = 0;
        uint64_t found_map_addr = 0, found_map_length = 0;
        /* header[0], long logged only as a constant "1", is this call's
         * task_id per libapplegfx-vulkan's CmdExecIndirect2 (src/handlers/
         * compute/exec_cmdbuf.c) - every real capture so far only ever had
         * one active task, which is why it always looked constant. */
        uint32_t task_id = header[0];
        uint64_t translated_gpa = 0;
        bool translated;
        uint64_t read_addr;

        if (task_id < GBPVG_MAX_EXEC_TASKS) {
            s->exec_task_roots[task_id].ever_submitted = true;
        }

        gbpvg_ring_read(s, base, payload_off + 12 + (uint64_t)record_count * 24,
                          &cmd_buf_addr, sizeof(cmd_buf_addr));
        gbpvg_ring_read(s, base, payload_off + 20 + (uint64_t)record_count * 24,
                          &cmd_buf_length, sizeof(cmd_buf_length));

        /* Diagnostic: does this device believe cmd_buf_addr falls inside a
         * currently-live MAP_MEMORY2 mapping. Searches every assoc_id
         * bucket since MAP_MEMORY2's assoc_id and this task_id are
         * different, not-yet-reconciled id spaces (assoc_id observed
         * 0-3, task_id observed 1-8) - kept separate rather than
         * conflated, see GBPVG_MAX_EXEC_TASKS's own comment. */
        if (gbpvg_decode_find_mapping_containing(s, cmd_buf_addr, &found_assoc_id,
                                                  &found_map_addr, &found_map_length)) {
            snprintf(map_info, sizeof(map_info),
                     "in live mapping assoc_id=%u addr=0x%"PRIx64" length=0x%"PRIx64,
                     found_assoc_id, found_map_addr, found_map_length);
        } else {
            snprintf(map_info, sizeof(map_info), "NOT in any live mapping");
        }

        /* RESOLVED (2026-08-01, cross-checked against libapplegfx-vulkan's
         * lagfx_task_translate()): cmd_buf_addr is a task-virtual address,
         * not a GPA - every direct read at it has read as zero because it
         * was never the right address space. Translate via this task's
         * page-table root (learned from DEFINE_TASK2, see
         * gbpvg_decode_task_translate()) before reading. Falls back to the
         * old direct-address read if translation isn't available yet (task
         * unknown, or its root page not yet populated - both legitimate,
         * not errors) so this stays a strict improvement, never a
         * regression, while the translation path is still new. */
        translated = gbpvg_decode_task_translate(s, task_id, cmd_buf_addr, &translated_gpa);
        read_addr = translated ? translated_gpa : cmd_buf_addr;
        if (translated && !s->milestone_translated_gpa_seen) {
            s->milestone_translated_gpa_seen = true;
            gbpvg_decode_logf(s, false,
                               "gb-pvg: MILESTONE first successful task_translate "
                               "(task_id=%u translated_gpa=0x%"PRIx64")", task_id, translated_gpa);
        }

        cmdbuf_dump_len = cmd_buf_length < sizeof(cmdbuf_raw) ? (uint32_t)cmd_buf_length : (uint32_t)sizeof(cmdbuf_raw);
        cmdbuf_hex[0] = '\0';
        if (cmdbuf_dump_len > 0 && s->ops->mem_read(s->ctx, read_addr, cmdbuf_raw, cmdbuf_dump_len)) {
            size_t hex_pos = 0;
            uint32_t hex_i;
            bool any_nonzero = false;

            for (hex_i = 0; hex_i < cmdbuf_dump_len && hex_pos + 3 < sizeof(cmdbuf_hex); hex_i++) {
                int n = snprintf(cmdbuf_hex + hex_pos, sizeof(cmdbuf_hex) - hex_pos, "%02x ", cmdbuf_raw[hex_i]);
                if (n < 0) {
                    break;
                }
                hex_pos += (size_t)n;
            }
            for (hex_i = 0; hex_i < cmdbuf_dump_len; hex_i++) {
                if (cmdbuf_raw[hex_i] != 0) {
                    any_nonzero = true;
                    break;
                }
            }
            /* CORRECTED (2026-08-01, caught live on the very first real
             * boot this ran against): "not all-zero" alone is not "real
             * content." When translated is false, read_addr is the raw,
             * untranslated task-virtual address used directly as a GPA -
             * reading unmapped guest-physical memory conventionally
             * returns all-0xFF, which is just as much a non-signal as
             * all-zero (the exact same category of mistake this whole
             * project's own BREAKTHROUGH section describes: reading the
             * wrong address space and misreading the result as data).
             * Live evidence: task_id=1's untranslated cmd_buf_addr=
             * 0x1222000 produced cmd_buf_bytes=ff ff ff... on every one
             * of 15 samples in one boot - translated=no on all of them.
             * Require translated=true (a real, resolved GPA was actually
             * read) and exclude the all-0xFF pattern explicitly as a
             * second guard, in case a translated read ever lands in an
             * unmapped sub-region too. */
            if (translated && any_nonzero) {
                bool all_0xff = true;

                for (hex_i = 0; hex_i < cmdbuf_dump_len; hex_i++) {
                    if (cmdbuf_raw[hex_i] != 0xffu) {
                        all_0xff = false;
                        break;
                    }
                }
                if (!all_0xff) {
                    uint32_t cache_len = cmdbuf_dump_len < sizeof(s->last_real_cmdbuf)
                                          ? cmdbuf_dump_len : (uint32_t)sizeof(s->last_real_cmdbuf);
                    memcpy(s->last_real_cmdbuf, cmdbuf_raw, cache_len);
                    s->last_real_cmdbuf_len = cache_len;
                    s->last_real_cmdbuf_valid = true;
                    if (!s->milestone_real_content_seen) {
                        s->milestone_real_content_seen = true;
                        gbpvg_decode_logf(s, false,
                                           "gb-pvg: MILESTONE first real non-trivial "
                                           "EXEC_INDIRECT2 content (task_id=%u)", task_id);
                    }

                    /* Segment/inner-opcode parse pass (2026-08-01, no-boot
                     * development window): run on the full local
                     * cmdbuf_raw (up to GBPVG_PAYLOAD_DUMP_MAX_BYTES=256
                     * bytes), not just the smaller cross-call cache, since
                     * more bytes means a better chance of a double
                     * candidate landing inside the scanned window. Parsed,
                     * not Semantic, per this file's own coverage-matrix
                     * discipline (gb_pvg_proto.md) - the outer 12-byte
                     * segment header is structurally confirmed, the inner
                     * opcode's own field layout is not. */
                    {
                        struct gbpvg_decode_segment_header seg;
                        struct gbpvg_double_candidate doubles[8];
                        struct gbpvg_float_candidate floats[8];
                        struct gbpvg_small_int_candidate small_ints[8];
                        uint32_t n_doubles, n_floats, n_small_ints;
                        char doubles_buf[192];
                        char floats_buf[192];
                        char small_ints_buf[192];
                        size_t dpos = 0, fpos = 0, sipos = 0;
                        uint32_t di;

                        gbpvg_decode_parse_segment_header(cmdbuf_raw, cmdbuf_dump_len, &seg);
                        s->last_real_segment_header = seg;

                        n_doubles = gbpvg_decode_scan_double_candidates(
                            cmdbuf_raw, cmdbuf_dump_len, doubles,
                            sizeof(doubles) / sizeof(doubles[0]));
                        if (n_doubles > 0) {
                            s->last_real_double_candidate_valid = true;
                            s->last_real_double_candidate_value = doubles[0].value;
                        }
                        doubles_buf[0] = '\0';
                        for (di = 0; di < n_doubles; di++) {
                            int n = snprintf(doubles_buf + dpos, sizeof(doubles_buf) - dpos,
                                              "%s+0x%02x=%g", di == 0 ? "" : " ",
                                              doubles[di].offset, doubles[di].value);
                            if (n < 0 || (size_t)n >= sizeof(doubles_buf) - dpos) {
                                break;
                            }
                            dpos += (size_t)n;
                        }

                        n_floats = gbpvg_decode_scan_float32_candidates(
                            cmdbuf_raw, cmdbuf_dump_len, floats,
                            sizeof(floats) / sizeof(floats[0]));
                        floats_buf[0] = '\0';
                        for (di = 0; di < n_floats; di++) {
                            int n = snprintf(floats_buf + fpos, sizeof(floats_buf) - fpos,
                                              "%s+0x%02x=%g", di == 0 ? "" : " ",
                                              floats[di].offset, (double)floats[di].value);
                            if (n < 0 || (size_t)n >= sizeof(floats_buf) - fpos) {
                                break;
                            }
                            fpos += (size_t)n;
                        }

                        n_small_ints = gbpvg_decode_scan_small_int_candidates(
                            cmdbuf_raw, cmdbuf_dump_len, small_ints,
                            sizeof(small_ints) / sizeof(small_ints[0]));
                        small_ints_buf[0] = '\0';
                        for (di = 0; di < n_small_ints; di++) {
                            int n = snprintf(small_ints_buf + sipos, sizeof(small_ints_buf) - sipos,
                                              "%s+0x%02x=%u", di == 0 ? "" : " ",
                                              small_ints[di].offset, small_ints[di].value);
                            if (n < 0 || (size_t)n >= sizeof(small_ints_buf) - sipos) {
                                break;
                            }
                            sipos += (size_t)n;
                        }

                        if (seg.valid) {
                            gbpvg_decode_logf(s, false,
                                "gb-pvg: child ch=%u EXEC_INDIRECT2 segment_header "
                                "segment_size=0x%x encoder_type=%u reuse_flag=%u keep_flag=%u "
                                "inner_opcode=0x%x (%s) inner_total_length=0x%x "
                                "double_candidates=[%s] float32_candidates=[%s] "
                                "small_int_candidates=[%s]",
                                chan1based, seg.segment_size, seg.encoder_type, seg.reuse_flag,
                                seg.keep_flag, seg.inner_opcode,
                                gbpvg_decode_lookup_inner_opcode_name(seg.encoder_type,
                                                                        seg.inner_opcode),
                                seg.inner_total_length, doubles_buf, floats_buf, small_ints_buf);

                            /* HYPOTHESIS logging (2026-08-01) - see struct
                             * gbpvg_decode_render_pass_depth_hypothesis's
                             * own comment for the full field map and
                             * confidence reasoning. Only attempted for
                             * inner_opcode 0x1a (RenderDescribeRenderPass),
                             * the only opcode this hypothesis was derived
                             * against; logged clearly labeled as a
                             * hypothesis, not folded into cmd_buf_bytes'
                             * existing confirmed-fields log line above. */
                            if (seg.inner_opcode == 0x1au) {
                                struct gbpvg_decode_render_pass_depth_hypothesis rp;

                                gbpvg_decode_parse_render_pass_depth_hypothesis(
                                    cmdbuf_raw, cmdbuf_dump_len, &rp);
                                s->last_real_render_pass_depth_hypothesis = rp;
                                if (rp.valid) {
                                    gbpvg_decode_logf(s, false,
                                        "gb-pvg: child ch=%u EXEC_INDIRECT2 "
                                        "render_pass_depth_HYPOTHESIS (unconfirmed, single-"
                                        "sample-derived, see gb_pvg_proto.md) "
                                        "texture_ref=%u resolve_texture_ref=%u "
                                        "load_action=%u store_action=%u clear_depth=%g",
                                        chan1based, rp.texture_ref, rp.resolve_texture_ref,
                                        rp.load_action, rp.store_action, rp.clear_depth);
                                }

                                /* Structure-only, logged when it reaches
                                 * real data for the first time - see
                                 * struct gbpvg_decode_render_pass_color0_
                                 * hypothesis's own comment. Not cached
                                 * into decode state, not wired into any
                                 * execution path - this project has no
                                 * real color-attachment bytes yet to
                                 * decide whether this parse is even
                                 * meaningful, only whether it *reaches*
                                 * real data at all (cmdbuf_dump_len >=
                                 * 0x98, i.e. a future capture longer than
                                 * every one this project has seen so
                                 * far). */
                                {
                                    struct gbpvg_decode_render_pass_color0_hypothesis c0;

                                    gbpvg_decode_parse_render_pass_color0_hypothesis(
                                        cmdbuf_raw, cmdbuf_dump_len, &c0);
                                    if (c0.valid) {
                                        gbpvg_decode_logf(s, false,
                                            "gb-pvg: child ch=%u EXEC_INDIRECT2 "
                                            "render_pass_color0_STRUCTURE (unvalidated - first "
                                            "real capture ever long enough to reach this) "
                                            "texture_ref=%u resolve_texture_ref=%u "
                                            "load_action=%u store_action=%u "
                                            "clear_color=[%g,%g,%g,%g]",
                                            chan1based, c0.texture_ref, c0.resolve_texture_ref,
                                            c0.load_action, c0.store_action,
                                            c0.clear_color[0], c0.clear_color[1],
                                            c0.clear_color[2], c0.clear_color[3]);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        } else if (cmdbuf_dump_len > 0) {
            snprintf(cmdbuf_hex, sizeof(cmdbuf_hex), "<cmd_buf DMA read failed>");
        }

        {
            char translate_info[64];

            if (translated) {
                snprintf(translate_info, sizeof(translate_info),
                         "translated_gpa=0x%"PRIx64, translated_gpa);
            } else {
                snprintf(translate_info, sizeof(translate_info), "translated=no");
            }

            gbpvg_decode_logf(s, false,
                               "gb-pvg: child ch=%u EXEC_INDIRECT2 task_id=%u stamp_count=%u "
                               "record_count=%u record_ids=[%s] cmd_buf_addr=0x%"PRIx64
                               " cmd_buf_length=0x%"PRIx64" (%s) %s cmd_buf_bytes=%s",
                               chan1based, task_id, hdr->stamp_count, record_count, buf,
                               cmd_buf_addr, cmd_buf_length, map_info, translate_info, cmdbuf_hex);
        }
    }
}

/* RESOLVED (2026-07-31, offline decode pass): DELETE_OBJECT (2 fields),
 * DELETE_TASK (1), DELETE_IOSURFACE_BACKING2 (2), SET_OBJECT_LIST (3),
 * SYNCHRONIZE_RESOURCES (3), DEFINE_TASK2 (4), DEFINE_FIFO (1),
 * DEVICE_INFO_TAHOE (3) are all a fixed, small run of consecutive u32
 * fields with no observed indirection - only the field count differs per
 * opcode. Exact layouts documented in gb_pvg_proto.md's "Phase B, offline
 * decode pass 1" section; shared here since the parsing itself is
 * identical. Used for both root-channel opcodes (DELETE_TASK,
 * SET_OBJECT_LIST, DEFINE_TASK2, DEFINE_FIFO, DEVICE_INFO_TAHOE - all
 * observed on ch=0/root) and child-channel ones, hence the explicit
 * is_root for correct log labeling.
 *
 * DEFINE_FIFO's single field is a clean sequential fifo_id (1 through 12,
 * zero deviation across every instance in the golden-init trace) -
 * highest-confidence single-field opcode decoded so far. DEVICE_INFO_TAHOE's
 * first two fields (0x2d, 0x20000) are constant across the only two real
 * samples available (one per boot); the third varies between boots
 * (0x16d33 vs 0x2253d) - plausibly a tick/uptime counter at query time,
 * unconfirmed with two samples. */
static inline void gbpvg_decode_handle_u32_fields(struct gbpvg_decode_state *s, bool is_root,
                                                    uint32_t chan_num, uint64_t base, uint32_t off,
                                                    const char *opcode_name,
                                                    const struct gpvg_pkt_header *hdr,
                                                    uint32_t field_count)
{
    char hex[GBPVG_HEX_BUF_BYTES];
    uint32_t payload_len = gbpvg_decode_dump_payload(s, base, off, hdr, hex, sizeof(hex));
    uint32_t stamps_bytes = (uint32_t)hdr->stamp_count * 8u;
    uint32_t payload_off = off + (uint32_t)sizeof(*hdr) + stamps_bytes;
    uint32_t fields[4] = {0};
    char buf[96];
    size_t pos = 0;
    uint32_t i;

    if (field_count <= 4 && payload_len > field_count * 4u) {
        /* longer than known: keep the valid prefix, report the tail once */
        gbpvg_decode_note_long_payload(s, is_root, chan_num, opcode_name, hdr->opcode, base, payload_off, payload_len,
                                       field_count * 4u);
    } else if (field_count > 4 || payload_len != field_count * 4u) {
        gbpvg_decode_logf(s, true,
                           "gb-pvg: %s ch=%u %s has unexpected payload_len=%u (want %u), "
                           "declining structured decode: %s",
                           is_root ? "root" : "child", chan_num, opcode_name, payload_len,
                           field_count * 4u, hex);
        return;
    }

    /* DEFENSIVE HARDENING (2026-08-01, same pass that found and fixed the
     * EXEC_INDIRECT2 record_ids overflow): identical accumulation pattern,
     * not currently exploitable (field_count is capped at 4 above, worst
     * case ~44 bytes into a 96-byte buf), but the record_ids bug was in
     * code that looked equally safe until record_count's real cap (32) and
     * the field width (up to 10 decimal digits) were multiplied out.
     * Applying the same safe truncate-and-stop guard here now, before any
     * future change to field_count's cap silently reintroduces the same
     * class of bug. */
    for (i = 0; i < field_count; i++) {
        int n;

        gbpvg_ring_read(s, base, payload_off + i * 4, &fields[i], sizeof(fields[i]));
        n = snprintf(buf + pos, sizeof(buf) - pos, "%s0x%x", i == 0 ? "" : ",", fields[i]);
        if (n < 0 || (size_t)n >= sizeof(buf) - pos) {
            break;
        }
        pos += (size_t)n;
    }

    gbpvg_decode_logf(s, false, "gb-pvg: %s ch=%u %s fields=[%s]",
                       is_root ? "root" : "child", chan_num, opcode_name, buf);
}

/* DEFINE_TASK2 thin wrapper: same 4-field decode/logging as
 * gbpvg_decode_handle_u32_fields() above, plus learning this task's
 * page-table root (field[0]=raw task word, field[3]=root_page_pfn) for
 * gbpvg_decode_task_translate() to use later. A separate small function
 * rather than changing the shared generic handler's signature, which
 * seven other opcodes also call.
 *
 * SLOT-SHIFT FIX (2026-08-01, found via reims-vgpu's task_slot.rs, a
 * working reference project's own census-verified, unit-tested resolver):
 * DEFINE_TASK2's wire task word is NOT the slot id directly - it registers
 * a task under `raw >> 1` (DEFINE_TASK_ID_SHIFT=1). EXEC_INDIRECT2 (and
 * every other opcode carrying a task word) reads its own word UNSHIFTED,
 * as a direct slot id. This project's own real captures match reims-
 * vgpu's documented wire space exactly: DEFINE_TASK2 raw values were
 * always 0x1, 0x2, 0x4, 0x6 (one odd, then strictly even) across every
 * boot tonight, and EXEC_INDIRECT2's task_id was always a small constant
 * (1, rarely 3) - the same shape reims-vgpu's own census found and
 * proved the fallback-free `raw >> 1` rule against. Before this fix,
 * gb-pvg stored DEFINE_TASK2's root under the *raw* value (key 1, 2, 4,
 * 6) - meaning EXEC_INDIRECT2's task_id=1 (which names slot 1, the task
 * registered via raw=2) was silently resolving against whatever task
 * raw=1 (really slot 0) had registered instead. Every real
 * `task_translate` success this project has ever logged was against the
 * *wrong* task's page tables - which plausibly explains why real command-
 * buffer content has only ever resolved to zero/unmapped pages: the
 * lookup was correct-shaped but consistently one slot off. Storing under
 * `raw >> 1` here (translate side already reads its own word unshifted,
 * unchanged) is the complete fix - not a guess, cross-checked against a
 * working peer implementation's own tested resolver. */
static inline void gbpvg_decode_handle_define_task2(struct gbpvg_decode_state *s, bool is_root,
                                                       uint32_t chan_num, uint64_t base,
                                                       uint32_t off, const char *opcode_name,
                                                       const struct gpvg_pkt_header *hdr)
{
    char hex[GBPVG_HEX_BUF_BYTES];
    uint32_t payload_len = gbpvg_decode_dump_payload(s, base, off, hdr, hex, sizeof(hex));
    uint32_t stamps_bytes = (uint32_t)hdr->stamp_count * 8u;
    uint32_t payload_off = off + (uint32_t)sizeof(*hdr) + stamps_bytes;
    uint32_t raw_task_word = 0, root_pfn = 0;

    gbpvg_decode_handle_u32_fields(s, is_root, chan_num, base, off, opcode_name, hdr, 4);

    if (payload_len != 16) {
        return; /* generic handler above already logged the decline */
    }

    gbpvg_ring_read(s, base, payload_off + 0, &raw_task_word, sizeof(raw_task_word));
    gbpvg_ring_read(s, base, payload_off + 12, &root_pfn, sizeof(root_pfn));
    gbpvg_decode_learn_task_root(s, is_root, chan_num, raw_task_word >> 1, root_pfn);
}

/* GET_COMPUTE_INFO (child, 0x3B): a query the guest BLOCKS on. Payload (24 B, from the reims-vgpu
 * host contract): [task word @0][pipeline_ref @4][key_table_len @8, exclusive][pair count @12]
 * [reply gva u64 @16]. The host writes (key,value) u32 pairs at the task-virtual reply address,
 * then one zero pair if the guest asked for more pairs than were answered, before the stamp
 * retires. Left unanswered the guest reads zeros: MPS (WindowServer's desktop blur) then divides
 * by a zero threadExecutionWidth and WindowServer dies with SIGFPE shortly after login.
 * Keys: 1 maxTotalThreadsPerThreadgroup, 3 threadExecutionWidth, 4 staticThreadgroupMemoryLength. */
#define GBPVG_COMPUTE_INFO_MAX_THREADS   1024u
#define GBPVG_COMPUTE_INFO_EXEC_WIDTH    32u

static inline void gbpvg_decode_handle_get_compute_info(struct gbpvg_decode_state *s, uint32_t chan_num,
                                                          uint64_t base, uint32_t off,
                                                          const struct gpvg_pkt_header *hdr)
{
    char hex[GBPVG_HEX_BUF_BYTES];
    uint32_t payload_len = gbpvg_decode_dump_payload(s, base, off, hdr, hex, sizeof(hex));
    uint32_t payload_off = off + (uint32_t)sizeof(*hdr) + (uint32_t)hdr->stamp_count * 8u;
    uint32_t w[4] = { 0 }, i, n = 0, task, tries;
    uint64_t gva = 0;
    uint32_t pairs[8];
    static const uint32_t answers[3][2] = {
        { 1, GBPVG_COMPUTE_INFO_MAX_THREADS }, { 3, GBPVG_COMPUTE_INFO_EXEC_WIDTH }, { 4, 0 } };

    if (payload_len < 24) {
        gbpvg_decode_logf(s, true, "gb-pvg: child ch=%u GET_COMPUTE_INFO payload %u B (<24), declined: %s",
                           chan_num, payload_len, hex);
        return;
    }
    gbpvg_ring_read(s, base, payload_off, w, sizeof(w));
    gbpvg_ring_read(s, base, payload_off + 16, &gva, sizeof(gva));
    if (!gva || !w[3]) {
        gbpvg_decode_logf(s, true, "gb-pvg: child ch=%u GET_COMPUTE_INFO empty request gva=0x%"PRIx64" count=%u",
                           chan_num, gva, w[3]);
        return;
    }
    for (i = 0; i < 3 && n < w[3]; i++) {
        if (answers[i][0] < w[2]) {                    /* key_table_len is exclusive */
            pairs[2 * n] = answers[i][0];
            pairs[2 * n + 1] = answers[i][1];
            n++;
        }
    }
    if (n < w[3] && n < 4) {                           /* zero pair terminates the guest's walker */
        pairs[2 * n] = pairs[2 * n + 1] = 0;
        n++;
    }
    /* reims resolves the word as the task slot itself ("the word, or nothing"); the halved form is
     * DEFINE_TASK2's and only a fallback here, since it usually names some other live task */
    for (tries = 0, task = w[0]; tries < 2; tries++, task = w[0] >> 1) {
        if (task < GBPVG_MAX_EXEC_TASKS &&
            gbpvg_exec_task_write(s, task, gva, pairs, (uint64_t)n * 8u)) {
            s->compute_info_replies++;
            gbpvg_decode_logf(s, false, "gb-pvg: child ch=%u GET_COMPUTE_INFO task=%u pipe=%u keys<%u count=%u: "
                               "wrote %u pair(s) at 0x%"PRIx64, chan_num, task, w[1], w[2], w[3], n, gva);
            return;
        }
    }
    gbpvg_decode_logf(s, true, "gb-pvg: child ch=%u GET_COMPUTE_INFO task word 0x%x: reply write to 0x%"PRIx64
                       " failed", chan_num, w[0], gva);
}

/* SET_OBJECT_LIST (root, 0x33) - RESOLVED against reims-vgpu's real,
 * working model (2026-08-01): field[0] is the task id, unshifted/direct
 * (confirmed - real captures show 0,1,2,3 in exact lockstep with
 * DEFINE_TASK2 registration order, matching the now-fixed slot space, not
 * the raw DEFINE_TASK2 wire value). field[1] is object_list_pfn - a
 * *task-virtual* PFN needing translation through this task's own radix
 * tree, not a literal physical page. field[2] is object_list_count -
 * real semantics unconfirmed (every real capture is the same constant
 * 0x100000 regardless of task), never trusted as a hard bound on its own.
 * Previously handled by the generic 3-field logger only (no state kept);
 * this is a dedicated handler, same pattern as
 * gbpvg_decode_handle_define_task2(). */
static inline void gbpvg_decode_handle_set_object_list(struct gbpvg_decode_state *s, bool is_root,
                                                          uint32_t chan_num, uint64_t base,
                                                          uint32_t off, const char *opcode_name,
                                                          const struct gpvg_pkt_header *hdr)
{
    char hex[GBPVG_HEX_BUF_BYTES];
    uint32_t payload_len = gbpvg_decode_dump_payload(s, base, off, hdr, hex, sizeof(hex));
    uint32_t stamps_bytes = (uint32_t)hdr->stamp_count * 8u;
    uint32_t payload_off = off + (uint32_t)sizeof(*hdr) + stamps_bytes;
    uint32_t task_id = 0, pfn = 0, count = 0;

    gbpvg_decode_handle_u32_fields(s, is_root, chan_num, base, off, opcode_name, hdr, 3);

    if (payload_len != 12) {
        return; /* generic handler above already logged the decline */
    }

    gbpvg_ring_read(s, base, payload_off + 0, &task_id, sizeof(task_id));
    gbpvg_ring_read(s, base, payload_off + 4, &pfn, sizeof(pfn));
    gbpvg_ring_read(s, base, payload_off + 8, &count, sizeof(count));

    if (task_id >= GBPVG_MAX_EXEC_TASKS) {
        gbpvg_decode_logf(s, true,
                           "gb-pvg: %s ch=%u SET_OBJECT_LIST task_id=%u out of the observed "
                           "0-%u range, declining to track its object list",
                           is_root ? "root" : "child", chan_num, task_id,
                           GBPVG_MAX_EXEC_TASKS - 1);
        return;
    }
    s->exec_task_roots[task_id].object_list_pfn = pfn;
    gbpvg_diag_note(s, task_id, GBPVG_EV_SETLIST, pfn, 0);
    s->exec_task_roots[task_id].object_list_count = count;
}

/* DEVICE_INFO_TAHOE (root, 0x3A) - RESOLVED as libapplegfx-vulkan's
 * CmdGetDeviceInfo2 (src/protocol/ops_misc.c), cross-checked 2026-08-01.
 * Field[1] (previously logged opaque, always observed 0x200 in this
 * project's own captures) is resp_qwords - response buffer capacity in
 * 8-byte units, exact match. Field[2] (previously "plausibly a tick/
 * uptime counter, unconfirmed") is resp_pfn - a real GPA this device is
 * expected to write a TLV reply into, not a counter at all.
 *
 * The reference's own investigation documents this as the M3 gate for
 * Metal initialization: with no reply (every TLV field reads zero to the
 * guest), supportsRasterSampleCount:1 fails (MSAASamples=0) and SkyLight
 * aborts before any render-path (encType=2) command stream is ever built
 * - leaving only encType=0 compute-setup EXEC_INDIRECT2 traffic. That is
 * exactly what every real capture this project has taken shows (the
 * BREAKTHROUGH section's own decoded sample was encType=0).
 *
 * REVISED (2026-08-01, later same session): the table below was previously
 * libapplegfx-vulkan's own values, verbatim. Cross-checked against a
 * *different*, independent, real reference project found this same
 * session (`reims-vgpu`,
 * screenshots of a real working x86_64 macOS desktop on Linux/KVM in its
 * own README) - its `DEVICE_INFO_CAPS` table (`src/model/regs.rs`), used
 * for this exact reply, only agrees with libapplegfx-vulkan's on 12 of 41
 * keys (a precise, script-verified diff, not eyeballed). Notably: key 37
 * (libapplegfx-vulkan/this file previously: 0x10005 "HostGPUFamily:
 * Apple5", commented "load-bearing") is 1009 in reims-vgpu; key 10
 * (previously 0x20008 "DeserializerVersion", "load-bearing") is 8. Given
 * reims-vgpu has directly demonstrated reaching a real desktop and
 * libapplegfx-vulkan's own M4 runbook (checked this same session) has not
 * yet reached even "first pixel", reims-vgpu's values are taken as the
 * more likely correct ones here. Reply *format* is unchanged and was
 * already confirmed identical between the two projects (same `kind`/
 * `resp_qwords`(count)/`resp_pfn` header layout at the same offsets) -
 * only the capability *content* changes. Also sparser than before: real
 * keys 20, 22, 38, 39 are absent, keys 42 and 44 are present and weren't
 * in the old table at all - the key space is not assumed dense anymore. */
static inline void gbpvg_decode_write_device_info_tlv(struct gbpvg_decode_state *s,
                                                         uint64_t resp_gpa,
                                                         uint32_t resp_qwords)
{
    struct { uint32_t key; uint32_t value; } pairs[] = {
        { 1,  8     }, { 2,  1     }, { 3,  1024  }, { 4,  1024  },
        { 5,  64    }, { 6,  32768 }, { 7,  1     }, { 8,  1     },
        { 9,  1     }, { 10, 8     }, { 11, 1023  }, { 12, 1     },
        { 13, 256   }, { 14, 1     }, { 15, 32    }, { 16, 1     },
        { 17, 1     }, { 18, 131079}, { 19, 1     }, { 21, 1     },
        { 23, 1     }, { 24, 1     }, { 25, 1     }, { 26, 1     },
        { 27, 1     }, { 28, 7     }, { 29, 1024  }, { 30, 32768 },
        { 31, 32768 }, { 32, 16    }, { 33, 4095  }, { 34, 8     },
        { 35, 2048  }, { 36, 16    }, { 37, 1009  }, { 40, 256   },
        { 41, 7     }, { 42, 2     }, { 44, 127   },
        { 0,  0     }, /* end-of-stream sentinel */
    };
    struct { uint32_t key; uint32_t value; } all[64];
    size_t n_pairs = sizeof(pairs) / sizeof(pairs[0]);
    size_t emit_pairs;

    memcpy(all, pairs, sizeof(pairs));
    {
        /* GBPVG_DEVINFO="key=value,key=value": experiment with the capability words the guest reads (a key that is
         * not in the table is added before the sentinel). */
        const char *ov = getenv("GBPVG_DEVINFO");

        while (ov && *ov) {
            char *end;
            unsigned long k = strtoul(ov, &end, 0), v;
            size_t i;

            if (end == ov || *end != '=') {
                break;
            }
            v = strtoul(end + 1, &end, 0);
            for (i = 0; i + 1 < n_pairs; i++) {
                if (all[i].key == k) {
                    all[i].value = (uint32_t)v;
                    break;
                }
            }
            if (i + 1 == n_pairs && n_pairs < 62) {
                all[n_pairs] = all[n_pairs - 1];                /* move the sentinel up */
                all[n_pairs - 1].key = (uint32_t)k;
                all[n_pairs - 1].value = (uint32_t)v;
                n_pairs++;
            }
            ov = *end == ',' ? end + 1 : end;
        }
    }
    emit_pairs = (n_pairs <= resp_qwords) ? n_pairs : (size_t)resp_qwords;
    if (!s->ops->mem_write(s->ctx, resp_gpa, all, (uint32_t)(emit_pairs * sizeof(all[0])))) {
        gbpvg_decode_logf(s, true,
                           "gb-pvg: root ch=0 DEVICE_INFO_TAHOE TLV writeback failed at 0x%"PRIx64,
                           resp_gpa);
        return;
    }
    gbpvg_decode_logf(s, false,
                       "gb-pvg: root ch=0 DEVICE_INFO_TAHOE wrote %zu TLV pairs to 0x%"PRIx64
                       " (reims-vgpu-sourced table, key1=8 key37=1009)",
                       emit_pairs, resp_gpa);
}

static inline void gbpvg_decode_handle_device_info_tahoe(struct gbpvg_decode_state *s, bool is_root,
                                                            uint32_t chan_num, uint64_t base,
                                                            uint32_t off, const char *opcode_name,
                                                            const struct gpvg_pkt_header *hdr)
{
    char hex[GBPVG_HEX_BUF_BYTES];
    uint32_t payload_len = gbpvg_decode_dump_payload(s, base, off, hdr, hex, sizeof(hex));
    uint32_t stamps_bytes = (uint32_t)hdr->stamp_count * 8u;
    uint32_t payload_off = off + (uint32_t)sizeof(*hdr) + stamps_bytes;
    uint32_t kind = 0, resp_qwords = 0, resp_pfn = 0;

    gbpvg_decode_handle_u32_fields(s, is_root, chan_num, base, off, opcode_name, hdr, 3);

    if (payload_len != 12) {
        return; /* generic handler above already logged the decline */
    }

    gbpvg_ring_read(s, base, payload_off + 0, &kind, sizeof(kind));
    gbpvg_ring_read(s, base, payload_off + 4, &resp_qwords, sizeof(resp_qwords));
    gbpvg_ring_read(s, base, payload_off + 8, &resp_pfn, sizeof(resp_pfn));

    if (resp_pfn == 0u) {
        gbpvg_decode_logf(s, true,
                           "gb-pvg: root ch=0 DEVICE_INFO_TAHOE kind=0x%x resp_qwords=0x%x "
                           "resp_pfn=0, declining TLV write", kind, resp_qwords);
        return;
    }
    gbpvg_decode_write_device_info_tlv(s, (uint64_t)resp_pfn << 12, resp_qwords);
}

/* RESOLVED (2026-07-31, cross-checked against libapplegfx-vulkan's
 * src/protocol/stamp.c): every channel's completion stamp cell lives at a
 * single fixed location, (FIFO_BASE_PAGE << 12) + slot*4, where slot=0 is
 * the root channel and a child's slot is the STAMP_INDEX in its channel
 * register block (2026-10-07: was assumed equal to the channel id). See gb_pvg_proto.md's
 * BREAKTHROUGH section, Fix 5, for the full provenance. */
static inline void gbpvg_decode_advance_stamp_cell(struct gbpvg_decode_state *s, uint32_t slot,
                                                     uint32_t target)
{
    uint64_t stamp_cell = ((uint64_t)s->fifo_base_page << 12) + (uint64_t)slot * 4;

    /* The completion word is the packet's own completion_stamp, written
     * exactly: the guest compares it against the value it asked for. */
    s->ops->mem_write(s->ctx, stamp_cell, &target, sizeof(target));
}

/* Walks one ring from *consumer_off (device-owned) up to producer_off
 * (guest-owned), dispatching each packet by opcode name and advancing
 * *consumer_off past it. Returns the number of packets drained. */
static inline uint32_t gbpvg_decode_process_ring(struct gbpvg_decode_state *s, uint64_t base,
                                                   uint32_t producer_off, uint32_t *consumer_off,
                                                   bool is_root, uint32_t chan_num)
{
    uint32_t iterations = 0;
    int64_t t_start = s->ops->now_us ? s->ops->now_us(s->ctx) : 0;

    while (*consumer_off != producer_off && iterations < GBPVG_RING_MAX_PACKETS_PER_KICK) {
        if (!is_root && s->ops->now_us && s->ops->resume_channel && iterations > 0 &&
            s->ops->now_us(s->ctx) - t_start > GBPVG_KICK_BUDGET_US) {
            break;                           /* budget spent: the caller schedules the rest */
        }
        struct gpvg_pkt_header hdr;

        if (!gbpvg_ring_read(s, base, *consumer_off, &hdr, sizeof(hdr))) {
            gbpvg_decode_logf(s, true,
                               "gb-pvg: %s ch=%u header DMA read failed at base=0x%"PRIx64
                               " off=0x%x, stopping drain",
                               is_root ? "root" : "child", chan_num, base, *consumer_off);
            return iterations;
        }

        if (hdr.total_size < sizeof(hdr) || hdr.total_size > (s->ring_len ? s->ring_len : GBPVG_RING_PAGE_BYTES)) {
            /* producer_off included deliberately (2026-07-31): this exact bounds check has
             * fired identically on two independent boots (same off=0x35, same garbage
             * total_size=0x25000000), always right after DISPLAY_SWAP - see
             * gb_pvg_proto.md's "Phase B, live boot regression" section. If producer_off
             * is meaningfully ahead of *consumer_off + the last real packet's total_size,
             * that's the guest's write_ptr overshooting what it actually wrote; if
             * producer_off == *consumer_off (a stale/malformed read landing exactly here
             * despite no unread bytes being declared), that points elsewhere. This field
             * is what settles which. */
            gbpvg_decode_logf(s, true,
                               "gb-pvg: %s ch=%u packet at off=0x%x has implausible "
                               "total_size=%u, producer_off=0x%x, stopping drain",
                               is_root ? "root" : "child", chan_num, *consumer_off, hdr.total_size,
                               producer_off);
            return iterations;
        }

        /* Stamp waits: each of the packet's stamp_count {slot, value} records means
         * "do not run this packet until completion-stamp slot `slot` has reached
         * `value`" (signed wrapping compare). The awaited stamp is usually published
         * by another channel's drain, so a packet that cannot run yet holds its own
         * channel and is retried; blocking here would deadlock. After a bounded
         * number of retries it runs anyway, so a wait we mis-model cannot hang the
         * guest. (Reference: reims-vgpu runtime/drain/mod.rs:1540-1650.) */
        if (hdr.stamp_count) {
            uint32_t k, ch = is_root ? 0u : chan_num;
            bool unmet = false;

            for (k = 0; k < hdr.stamp_count && k < 64 && !unmet; k++) {
                uint32_t w[2] = {0, 0}, cur = 0;

                gbpvg_ring_read(s, base, *consumer_off + (uint32_t)sizeof(hdr) + k * 8u, w, 8);
                if (w[0] < 1024u) {
                    s->ops->mem_read(s->ctx, ((uint64_t)s->fifo_base_page << 12) + (uint64_t)w[0] * 4u,
                                      &cur, sizeof(cur));
                    unmet = (int32_t)(cur - w[1]) < 0;
                }
            }
            if (unmet && ch < 64u) {
                if (++s->defer_tries[ch] <= GBPVG_STAMP_WAIT_MAX_TRIES) {
                    s->deferred_mask |= 1ull << ch;
                    s->stamp_waits_deferred++;
                    if (s->ops->schedule_retry) {
                        s->ops->schedule_retry(s->ctx);
                    }
                    return iterations;
                }
                s->stamp_waits_forced++;
                gbpvg_decode_logf(s, true,
                                   "gb-pvg: %s ch=%u opcode 0x%x stamp wait still unmet after %u "
                                   "retries, running it anyway", is_root ? "root" : "child", chan_num,
                                   hdr.opcode, GBPVG_STAMP_WAIT_MAX_TRIES);
            }
            if (ch < 64u) {
                s->defer_tries[ch] = 0;
            }
        }

        /* Resource retirement, applied at packet arrival (reference semantics): the
         * host drops its copies of (task, ref). Payloads: DELETE_RESOURCE 0x25 and
         * REPLACE_PHYSICAL 0x3c {task, object}; DELETE_OBJECT 0x28 {task, record
         * {opcode, len, ref}}; DELETE_IOSURFACE_BACKING2 0x36 {object, task}. */
        if (!is_root && s->xops && s->xops->resource_retire) {
            uint32_t po = *consumer_off + (uint32_t)sizeof(hdr) + (uint32_t)hdr.stamp_count * 8u;
            uint32_t w[4] = {0, 0, 0, 0};

            switch (hdr.opcode) {
            case GPVG_CHILD_OP_DELETE_RESOURCE:
            case GPVG_CHILD_OP_REPLACE_PHYSICAL:
                gbpvg_ring_read(s, base, po, w, 8);
                s->xops->resource_retire(s->ctx, w[0], w[1]);
                break;
            case GPVG_CHILD_OP_DELETE_OBJECT:
                gbpvg_ring_read(s, base, po, w, 16);
                s->xops->resource_retire(s->ctx, w[0], w[3]);
                break;
            case GPVG_CHILD_OP_DELETE_IOSURFACE_BACKING2:
                gbpvg_ring_read(s, base, po, w, 8);
                s->xops->resource_retire(s->ctx, w[1], w[0]);
                break;
            default:
                break;
            }
        }

        const char *name = is_root
            ? gbpvg_decode_opcode_name(gbpvg_decode_root_opcode_names,
                  sizeof(gbpvg_decode_root_opcode_names) / sizeof(gbpvg_decode_root_opcode_names[0]),
                  hdr.opcode)
            : gbpvg_decode_opcode_name(gbpvg_decode_child_opcode_names,
                  sizeof(gbpvg_decode_child_opcode_names) / sizeof(gbpvg_decode_child_opcode_names[0]),
                  hdr.opcode);

        int64_t pkt_t0 = s->ops->now_us ? s->ops->now_us(s->ctx) : 0;

        if (hdr.opcode >= 256u && hdr.opcode < 0x8000u) {      /* wide opcodes: same report, small list */
            uint16_t key = (uint16_t)(hdr.opcode | (is_root ? 0x8000u : 0u));
            uint32_t bi;
            bool known = false;

            for (bi = 0; bi < s->nbig_seen; bi++) {
                known |= s->big_seen[bi] == key;
            }
            if (!known && s->nbig_seen < sizeof(s->big_seen) / sizeof(s->big_seen[0])) {
                s->big_seen[s->nbig_seen++] = key;
                gbpvg_decode_logf(s, false, "gb-pvg: first %s opcode 0x%03x %s (size=%u, stamps=%u) on ch=%u",
                                   is_root ? "root" : "child", hdr.opcode, name, hdr.total_size, hdr.stamp_count, chan_num);
            }
        }
        if (hdr.opcode < 256u) {            /* opcode census: every distinct (side, opcode) is reported once */
            uint32_t bit = (is_root ? 256u : 0u) + hdr.opcode;

            s->op_count[bit]++;
            if (!(s->op_seen[bit / 8u] & (1u << (bit % 8u)))) {
                s->op_seen[bit / 8u] |= (uint8_t)(1u << (bit % 8u));
                gbpvg_decode_logf(s, false, "gb-pvg: first %s opcode 0x%02x %s (size=%u, stamps=%u) on ch=%u",
                                   is_root ? "root" : "child", hdr.opcode, name, hdr.total_size, hdr.stamp_count,
                                   chan_num);
            }
        }
        if (!is_root && hdr.opcode == GPVG_CHILD_OP_ONLINE_ACK) {
            gbpvg_decode_handle_child_online_ack(s, chan_num, &hdr);
        } else if (!is_root && hdr.opcode == GPVG_CHILD_OP_SETUP_SHARED_STATE) {
            gbpvg_decode_handle_child_setup_shared_state(s, chan_num, base, *consumer_off, &hdr);
        } else if (!is_root && (hdr.opcode == GPVG_CHILD_OP_PRESENT_X86 ||
                                 hdr.opcode == GPVG_CHILD_OP_PRESENT_GAMMA_X86 ||
                                 hdr.opcode == GPVG_CHILD_OP_DISPLAY_SWAP)) {
            gbpvg_decode_handle_child_present(s, chan_num, base, *consumer_off, name, &hdr);
        } else if (!is_root && hdr.opcode == GPVG_CHILD_OP_CURSOR_GLYPH) {
            uint8_t cg[0x2c] = {0};
            uint32_t po = *consumer_off + (uint32_t)sizeof(hdr) + (uint32_t)hdr.stamp_count * 8u;

            if (hdr.total_size >= sizeof(hdr) + (uint32_t)hdr.stamp_count * 8u + sizeof(cg) &&
                gbpvg_ring_read(s, base, po, cg, sizeof(cg)) && s->ops->cursor_glyph) {
                uint32_t task, w, h, hx, hy;
                uint64_t voff, mlen, stride;
                uint16_t w16, h16, hx16, hy16;

                memcpy(&task, cg + 0x04, 4);
                memcpy(&voff, cg + 0x08, 8);
                memcpy(&mlen, cg + 0x10, 8);
                memcpy(&stride, cg + 0x18, 8);
                memcpy(&w16, cg + 0x20, 2);
                memcpy(&h16, cg + 0x22, 2);
                memcpy(&hx16, cg + 0x24, 2);
                memcpy(&hy16, cg + 0x26, 2);
                w = w16; h = h16; hx = hx16; hy = hy16;
                s->ops->cursor_glyph(s->ctx, task, voff, mlen, stride, w, h, hx, hy);
            }
        } else if (!is_root && hdr.opcode == GPVG_CHILD_OP_CURSOR_SHOW) {
            uint32_t flag = 0;

            if (gbpvg_ring_read(s, base, *consumer_off + (uint32_t)sizeof(hdr) + (uint32_t)hdr.stamp_count * 8u + 4u, &flag, 4) &&
                s->ops->cursor_show) {
                s->ops->cursor_show(s->ctx, flag != 0);
            }
        } else if (!is_root && (hdr.opcode == GPVG_CHILD_OP_MAP_MEMORY2 ||
                                 hdr.opcode == GPVG_CHILD_OP_UNMAP_MEMORY)) {
            gbpvg_decode_handle_map_unmap(s, is_root, chan_num, base, *consumer_off, name,
                                           hdr.opcode == GPVG_CHILD_OP_MAP_MEMORY2, &hdr);
        } else if (!is_root && hdr.opcode == GPVG_CHILD_OP_EXEC_INDIRECT2) {
            gbpvg_decode_handle_child_exec_indirect2(s, chan_num, base, *consumer_off, &hdr);
        } else if (!is_root && hdr.opcode == GPVG_CHILD_OP_GET_COMPUTE_INFO) {
            gbpvg_decode_handle_get_compute_info(s, chan_num, base, *consumer_off, &hdr);
        } else if (strcmp(name, "DELETE_OBJECT") == 0) {
            gbpvg_decode_handle_u32_fields(s, is_root, chan_num, base, *consumer_off, name, &hdr, 4);
        } else if (strcmp(name, "DELETE_RESOURCE") == 0) {
            gbpvg_decode_handle_u32_fields(s, is_root, chan_num, base, *consumer_off, name, &hdr, 2);
        } else if (strcmp(name, "DELETE_TASK") == 0) {
            gbpvg_decode_handle_u32_fields(s, is_root, chan_num, base, *consumer_off, name, &hdr, 1);
            {
                uint32_t dt = 0;

                gbpvg_ring_read(s, base, *consumer_off + (uint32_t)sizeof(hdr) + (uint32_t)hdr.stamp_count * 8u, &dt, 4);
                gbpvg_diag_note(s, dt, GBPVG_EV_DELETE, 0, 0);
            }
        } else if (strcmp(name, "DELETE_IOSURFACE_BACKING2") == 0) {
            gbpvg_decode_handle_u32_fields(s, is_root, chan_num, base, *consumer_off, name, &hdr, 2);
        } else if (strcmp(name, "SET_OBJECT_LIST") == 0) {
            gbpvg_decode_handle_set_object_list(s, is_root, chan_num, base, *consumer_off, name, &hdr);
        } else if (strcmp(name, "SYNCHRONIZE_RESOURCES") == 0) {
            gbpvg_decode_handle_u32_fields(s, is_root, chan_num, base, *consumer_off, name, &hdr, 3);
        } else if (strcmp(name, "DEFINE_TASK2") == 0) {
            gbpvg_decode_handle_define_task2(s, is_root, chan_num, base, *consumer_off, name, &hdr);
        } else if (strcmp(name, "DEFINE_FIFO") == 0) {
            gbpvg_decode_handle_u32_fields(s, is_root, chan_num, base, *consumer_off, name, &hdr, 1);
        } else if (strcmp(name, "DEVICE_INFO_TAHOE") == 0) {
            gbpvg_decode_handle_device_info_tahoe(s, is_root, chan_num, base, *consumer_off, name, &hdr);
        } else if (strcmp(name, "UNKNOWN") == 0) {
            gbpvg_decode_logf(s, true, "gb-pvg: %s ch=%u unknown opcode 0x%x (size=%u), declined",
                               is_root ? "root" : "child", chan_num, hdr.opcode, hdr.total_size);
        } else {
            char hex[GBPVG_HEX_BUF_BYTES];
            uint32_t payload_len = gbpvg_decode_dump_payload(s, base, *consumer_off, &hdr,
                                                               hex, sizeof(hex));
            gbpvg_decode_logf(s, false,
                               "gb-pvg: %s ch=%u opcode %s (0x%x, size=%u) recognized, payload "
                               "declined, stamp_count=%u completion_stamp=%u payload_len=%u: %s",
                               is_root ? "root" : "child", chan_num, name, hdr.opcode,
                               hdr.total_size, hdr.stamp_count, hdr.completion_stamp,
                               payload_len, hex);
        }

        if (s->ops->now_us) {
            int64_t pdt = s->ops->now_us(s->ctx) - pkt_t0;

            if (pdt >= 50000) {
                gbpvg_decode_logf(s, false, "gb-pvg: slow packet: %s ch=%u opcode 0x%x took %"PRId64" ms (size=%u)",
                                   name, chan_num, hdr.opcode, pdt / 1000, hdr.total_size);
            }
        }

        /* Every command unconditionally signals its stamp on completion,
         * regardless of which branch above handled (or declined) it. */
        gbpvg_decode_advance_stamp_cell(s, is_root ? 0 : s->cur_stamp_slot, hdr.completion_stamp);

        *consumer_off += hdr.total_size;
        iterations++;
    }

    if (iterations == GBPVG_RING_MAX_PACKETS_PER_KICK) {
        gbpvg_decode_logf(s, true, "gb-pvg: %s ch=%u hit the per-kick packet bound, ring may be malformed",
                           is_root ? "root" : "child", chan_num);
    }

    return iterations;
}

/* RESOLVED (2026-07-31, real boot): the root ring lives at
 * (FIFO_BASE_PAGE<<12) + FIFO_START, not ROOT_PAGE. See gb_pvg_proto.md's
 * BREAKTHROUGH section, Fix 3. */
static inline void gbpvg_decode_kick_root(struct gbpvg_decode_state *s)
{
    uint64_t base = ((uint64_t)s->fifo_base_page << 12) + s->fifo_start;
    uint32_t npages = s->fifo_length / GBPVG_RING_PAGE_BYTES;
    uint32_t i;

    /* The root ring is physically contiguous. Without a FIFO_LENGTH, one page. */
    if (npages == 0 || npages > GBPVG_MAX_RING_PAGES) {
        npages = 1;
    }
    for (i = 0; i < npages; i++) {
        s->ring_pages[i] = base + (uint64_t)i * GBPVG_RING_PAGE_BYTES;
    }
    s->ring_len = npages * GBPVG_RING_PAGE_BYTES;
    s->cur_stamp_slot = 0;

    if (gbpvg_decode_process_ring(s, base, s->fifo_written, &s->fifo_read, true, 0) > 0) {
        s->ops->raise_gpu_irq(s->ctx, 1u << 0);
    }
}

/* RESOLVED (2026-07-31, real boot): each child/display channel's ring
 * geometry is a 20-byte FIFORingDescriptor in GUEST MEMORY at
 * (ROOT_PAGE<<12) + 0x400 + (chan-1)*20, whose ring_pfn field is itself a
 * PFN-array page (one further indirection) rather than the ring's data
 * page directly. See gb_pvg_proto.md's BREAKTHROUGH section, Fix 6, for
 * the full provenance and the descriptor's exact field layout. */
static inline void gbpvg_decode_kick_child(struct gbpvg_decode_state *s, uint32_t doorbell_val)
{
    uint32_t chan1based = doorbell_val & 0xffu;

    if (chan1based < 1 || chan1based > GPVG_MAX_CHILD_CHANNELS) {
        gbpvg_decode_logf(s, true, "gb-pvg: CHILD_DOORBELL with out-of-range channel %u",
                           chan1based);
        return;
    }

    if (s->root_page == 0) {
        gbpvg_decode_logf(s, false,
                           "gb-pvg: CHILD_DOORBELL ch=%u dropped - ROOT_PAGE not published yet",
                           chan1based);
        return;
    }

    uint64_t desc_gpa = ((uint64_t)s->root_page << 12)
                       + GPVG_CHANNEL_BLOCK_BASE
                       + (uint64_t)(chan1based - 1) * GPVG_CHANNEL_BLOCK_STRIDE;
    uint32_t write_ptr = 0, read_ptr = 0, ring_pfn = 0;

    s->ops->mem_read(s->ctx, desc_gpa + 0x00, &write_ptr, sizeof(write_ptr));
    s->ops->mem_read(s->ctx, desc_gpa + 0x04, &read_ptr, sizeof(read_ptr));
    s->ops->mem_read(s->ctx, desc_gpa + 0x10, &ring_pfn, sizeof(ring_pfn));

    if (ring_pfn == 0) {
        gbpvg_decode_logf(s, false,
                           "gb-pvg: CHILD_DOORBELL ch=%u dropped - descriptor ring_pfn=0 at "
                           "0x%"PRIx64", not yet initialized", chan1based, desc_gpa);
        return;
    }

    /* ring_pfn is a page of u32 PFNs; the ring is the run of leading non-zero
     * entries, so it may be several pages long and need not be contiguous. */
    uint32_t npages = 0, stamp_index = 0;
    uint32_t pfn;

    while (npages < GBPVG_MAX_RING_PAGES &&
           s->ops->mem_read(s->ctx, ((uint64_t)ring_pfn << 12) + npages * 4u, &pfn, sizeof(pfn)) &&
           pfn != 0) {
        s->ring_pages[npages++] = (uint64_t)pfn << 12;
    }
    if (npages == 0) {
        gbpvg_decode_logf(s, false,
                           "gb-pvg: CHILD_DOORBELL ch=%u dropped - PFN-array entry[0]=0 at "
                           "ring_pfn=0x%x, ring page not mapped yet", chan1based, ring_pfn);
        return;
    }
    s->ring_len = npages * GBPVG_RING_PAGE_BYTES;

    /* STAMP_INDEX (desc+0x0c) names this queue's completion cell. */
    s->ops->mem_read(s->ctx, desc_gpa + 0x0c, &stamp_index, sizeof(stamp_index));
    s->cur_stamp_slot = stamp_index & 0xffffu;
    if (s->cur_stamp_slot == 0) {
        s->cur_stamp_slot = chan1based; /* slot 0 is the root's; unset index */
    } else if (s->cur_stamp_slot != chan1based) {
        gbpvg_decode_logf(s, false, "gb-pvg: child ch=%u STAMP_INDEX=%u differs from channel id",
                           chan1based, s->cur_stamp_slot);
    }

    /* write_ptr and read_ptr are free-running counters: both are compared
     * unwrapped, and reduced modulo the ring length only when addressing. */
    uint32_t consumer_off = read_ptr;
    uint32_t iterations = gbpvg_decode_process_ring(s, 0, write_ptr, &consumer_off, false,
                                                      chan1based);

    if (iterations > 0) {
        s->ops->mem_write(s->ctx, desc_gpa + 0x04, &consumer_off, sizeof(consumer_off));
        s->ops->raise_gpu_irq(s->ctx, 1u << (s->cur_stamp_slot & 31u));
    }
    if (iterations > 0 && consumer_off != write_ptr && s->ops->resume_channel && s->ops->now_us &&
        iterations < GBPVG_RING_MAX_PACKETS_PER_KICK) {
        s->resumed_kicks++;
        s->ops->resume_channel(s->ctx, chan1based);      /* more work is queued: continue from a BH */
    }
}

/* Re-run every channel that was holding a packet on an unmet stamp wait. */
static inline void gbpvg_decode_retry_deferred(struct gbpvg_decode_state *s)
{
    uint64_t mask = s->deferred_mask;
    uint32_t ch;

    s->deferred_mask = 0;
    if (mask & 1ull) {
        gbpvg_decode_kick_root(s);
    }
    for (ch = 1; ch < 64u; ch++) {
        if (mask & (1ull << ch)) {
            gbpvg_decode_kick_child(s, ch);
        }
    }
}

#endif /* GB_PVG_DECODE_H */
