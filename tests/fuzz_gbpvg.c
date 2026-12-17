/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 *
 * gb-pvg - fuzzer for protocol/gb_pvg_decode.h, gb-pvg's own decode/dispatch
 * core (the sibling gb-vgpu project has tests/fuzz_dispatch.c for its own
 * protocol; gb-pvg had no equivalent until this file, despite being the
 * more actively-developed, more recently-hardened one - see gb_pvg_proto.md's
 * "Code review pass" section for the real, guest-triggerable stack overflow
 * this project's own manual review already found and fixed once, which
 * argues directly for exactly this kind of standing coverage).
 *
 * Per this project's own "Untrusted-input rule" (gb_pvg_proto.md), every
 * byte the ring carries is driver-controlled from this device's
 * perspective. Four modes, each targeting a different real guest-facing
 * surface - the split exists because getting real coverage of the
 * interesting code turned out to need several corrections, documented in
 * gb_pvg_proto.md's own dated sections as they were found (verify, don't
 * assume - a raw random header has a ~9.5e-7 chance of even passing
 * process_ring's own total_size gate, and passing that gate still doesn't
 * mean an opcode's own internal payload_len check, or task-translate's
 * own prerequisite state, is satisfied):
 *
 *   1. gbpvg_decode_process_ring() with a fully random/boundary-biased
 *      header and payload - mostly exercises the early-reject paths
 *      (implausible total_size, opcode payload_len mismatches), which is
 *      real coverage too, just not the deepest code.
 *   2. gbpvg_decode_kick_root()/kick_child() - random channel-descriptor
 *      and FIFORingDescriptor/PFN-array field values, exercising the
 *      ring-geometry indirection layer itself.
 *   3. A single structured packet - a real, valid 12-byte header (correct
 *      total_size, opcode weighted toward the ones with the most parsing
 *      logic) so opcode dispatch itself actually happens, payload still
 *      random/boundary-biased.
 *   4. Deep-structural payloads for the three highest-value opcodes
 *      (EXEC_INDIRECT2, MAP_MEMORY2, DEVICE_INFO_TAHOE) plus a dedicated
 *      guaranteed-task-translate-success variant of EXEC_INDIRECT2 (calls
 *      gbpvg_decode_learn_task_root() directly to install a real task
 *      root, the same technique gbpvg-replay.c's own task_translate
 *      fixture uses, rather than hoping a synthesized DEFINE_TASK2 packet
 *      happens to parse into one) - this is what actually gets the
 *      record_ids loop, the task-translate radix walk, the segment-
 *      header parser, and all three candidate scanners exercised on real
 *      (if boundary-biased/random-valued) data, confirmed empirically:
 *      translated_gpa=/segment_header= lines went from 0 to hundreds per
 *      5000 iterations once this mode existed.
 *
 * The only acceptable outcome, matching fuzz_dispatch.c's own philosophy:
 * the process is still alive to keep going (no crash, no ASan/UBSan
 * report) - decode functions here are void (no error-code contract to
 * check), so "didn't crash" is the entire assertion. Run under
 * -fsanitize=address for this to mean anything (see the Makefile's
 * FUZZ_GBPVG_BIN target) - a plain optimized build wouldn't have caught
 * the record_ids overflow either.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <inttypes.h>

#include "../protocol/gb_pvg_decode.h"

/* 16 MiB - enough headroom that random PFN-shaped values (this codebase's
 * own fields are all 32-bit PFNs, pfn<<12, so up to ~4 GiB in principle)
 * mostly land out-of-bounds and get rejected cleanly by sim_mem_read/write
 * below, exactly like a real guest physical address space would reject an
 * access past the end of RAM - the interesting fuzzing surface is what
 * happens with the fraction that *do* land in-bounds on plausible-looking
 * garbage, not exhaustively covering the full 32-bit PFN space. */
#define ARENA_BYTES (16u * 1024u * 1024u)
static uint8_t g_arena[ARENA_BYTES];

static unsigned g_seed;
static uint32_t rnd(void) { g_seed = g_seed * 1103515245u + 12345u; return g_seed; }
static uint32_t rnd_range(uint32_t lo, uint32_t hi) { return lo + (hi > lo ? rnd() % (hi - lo) : 0); }

/* Overflow-safe on purpose (2026-08-01): EXEC_INDIRECT2's cmd_buf_addr is a
 * full guest-controlled u64 read directly from guest memory (the untranslated
 * fallback path), so gpa can be any 64-bit value, including near UINT64_MAX.
 * The naive `gpa + len > ARENA_BYTES` bounds check gbpvg-replay.c's own
 * sim_mem_read/write use is safe there only because every gpa in that
 * harness's own fixtures happens to derive from a bounded pfn<<12 - a
 * fuzzer doesn't get that guarantee, so this checks gpa's range first,
 * without ever computing gpa+len (which could wrap in unsigned 64-bit
 * arithmetic and defeat the check entirely). */
static bool sim_mem_read(void *ctx, uint64_t gpa, void *buf, uint32_t len)
{
    (void)ctx;
    if (gpa >= ARENA_BYTES || len > ARENA_BYTES - gpa) {
        return false;
    }
    memcpy(buf, g_arena + gpa, len);
    return true;
}

static bool sim_mem_write(void *ctx, uint64_t gpa, const void *buf, uint32_t len)
{
    (void)ctx;
    if (gpa >= ARENA_BYTES || len > ARENA_BYTES - gpa) {
        return false;
    }
    memcpy(g_arena + gpa, buf, len);
    return true;
}

static void sim_raise_gpu_irq(void *ctx, uint32_t bits) { (void)ctx; (void)bits; }
static void sim_on_online_ack(void *ctx) { (void)ctx; }
static void sim_present_frame(void *ctx) { (void)ctx; }
/* Silent on purpose - thousands of fuzz iterations would otherwise drown
 * stdout; unlike gbpvg-replay.c's fixtures, nothing here inspects log text,
 * only "did it crash". */
static void sim_log(void *ctx, const char *line) { (void)ctx; (void)line; }

static const struct gbpvg_decode_ops g_ops = {
    .mem_read = sim_mem_read,
    .mem_write = sim_mem_write,
    .raise_gpu_irq = sim_raise_gpu_irq,
    .on_online_ack = sim_on_online_ack,
    .present_frame = sim_present_frame,
    .log_unimp = sim_log,
    .log_guest_error = sim_log,
};

static void randomize_arena(void)
{
    uint32_t i;
    for (i = 0; i < ARENA_BYTES; i++) {
        g_arena[i] = (uint8_t)rnd();
    }
}

/* Boundary-value-biased fill (2026-08-01): the one real bug this fuzzer's
 * own no-boot session already found by hand (the record_ids overflow)
 * needed a specific extreme shape - record_count at its max (32) and every
 * record_id near UINT32_MAX - that pure uniform-random bytes are very
 * unlikely to produce by chance (a real u32 field landing within, say,
 * 0x100 of UINT32_MAX has roughly a 1-in-16-million shot per field under
 * uniform random). Biasing each byte toward 0x00/0xff (with a little
 * 0x7f/0x80 mixed in for signed-boundary cases) makes multi-byte fields
 * far more likely to land on exactly the kind of integer-boundary values
 * that tend to break bounds checks - a standard, well-established fuzzing
 * technique, not unique to this file. */
static void randomize_arena_boundary_biased(void)
{
    static const uint8_t interesting[] = { 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0x7f, 0x80 };
    uint32_t i;

    for (i = 0; i < ARENA_BYTES; i++) {
        g_arena[i] = interesting[rnd() % (sizeof(interesting) / sizeof(interesting[0]))];
    }
}

/* CORRECTED (2026-08-01, caught by reasoning about this fuzzer's own real
 * coverage before trusting its "200000 iterations, no crash" headline -
 * the same "verify, don't assume" discipline this whole session's other
 * findings came from): a raw random/boundary-biased 12-byte header has
 * essentially no chance of passing gbpvg_decode_process_ring()'s own
 * total_size sanity gate (total_size must land in [12,4096], a ~9.5e-7
 * fraction of the full 32-bit range) - meaning Layer 1's "direct ring
 * processing" mode as originally written was overwhelmingly exercising
 * only the early-reject path, essentially never reaching real opcode
 * dispatch or payload parsing. Writes a real, valid 12-byte header
 * (random opcode - spanning known and unknown values - random small
 * stamp_count, a total_size guaranteed in-range) directly into the
 * arena, leaving whatever random/boundary-biased content already sits
 * past it as the payload - this is what actually gets EXEC_INDIRECT2/
 * MAP_MEMORY2/DEVICE_INFO_TAHOE/etc.'s real parsing code exercised on
 * (near) every call, not just their length-mismatch decline paths. */
static uint32_t write_structured_header(uint64_t base, uint32_t off, uint16_t opcode)
{
    uint16_t stamp_count = (uint16_t)(rnd() % 5);
    uint32_t max_total = GBPVG_RING_PAGE_BYTES - off;
    uint32_t total_size = 12u + (max_total > 12u ? rnd() % (max_total - 12u) : 0u);
    uint32_t completion_stamp = rnd();
    uint64_t gpa = base + off;

    if (gpa + 12u > ARENA_BYTES) {
        return 12u;
    }
    memcpy(g_arena + gpa + 0, &opcode, 2);
    memcpy(g_arena + gpa + 2, &stamp_count, 2);
    memcpy(g_arena + gpa + 4, &total_size, 4);
    memcpy(g_arena + gpa + 8, &completion_stamp, 4);
    return total_size;
}

/* CORRECTED again, same reasoning one layer deeper (2026-08-01): getting
 * past process_ring's own total_size gate (write_structured_header above)
 * is not enough - EXEC_INDIRECT2/MAP_MEMORY2/DEVICE_INFO_TAHOE each have
 * their OWN internal payload_len structural check (EXEC_INDIRECT2's
 * `payload_len == 12 + record_count*24 + 16`, MAP_MEMORY2's exact 20,
 * DEVICE_INFO_TAHOE's exact 12), just as unlikely to satisfy by chance as
 * the outer gate was. Confirmed empirically before writing this fix, the
 * same way the outer-gate problem was confirmed: a verbose-logging run
 * showed 1114 "declining structured decode" lines and zero successful
 * record_ids=/segment_header parses in 5000 iterations even with Layer 3
 * already in place. These three builders write a real header AND a
 * structurally-valid payload (random/boundary-biased *values* within
 * that valid structure, not random structure), so the record_ids loop,
 * the task-translate radix walk, the segment-header parser, and all
 * three candidate scanners actually run on (near) every call for these
 * highest-value opcodes - not just their length-mismatch decline paths. */
static uint32_t write_exec_indirect2_packet(uint64_t base, uint32_t off, uint32_t task_id)
{
    uint16_t stamp_count = 0;
    uint32_t record_count = rnd() % 3 == 0 ? GBPVG_EXEC_INDIRECT2_MAX_RECORDS : rnd() % 9;
    uint32_t payload_len = 12u + record_count * 24u + 16u;
    uint32_t total_size = 12u + payload_len;
    uint32_t completion_stamp = rnd();
    uint64_t gpa = base + off;
    uint32_t header[3];
    uint64_t cmd_buf_addr, cmd_buf_length;

    if (gpa + total_size > ARENA_BYTES || off + total_size > GBPVG_RING_PAGE_BYTES) {
        return write_structured_header(base, off, GPVG_CHILD_OP_EXEC_INDIRECT2);
    }

    memcpy(g_arena + gpa + 0, &(uint16_t){ GPVG_CHILD_OP_EXEC_INDIRECT2 }, 2);
    memcpy(g_arena + gpa + 2, &stamp_count, 2);
    memcpy(g_arena + gpa + 4, &total_size, 4);
    memcpy(g_arena + gpa + 8, &completion_stamp, 4);

    header[0] = task_id;
    header[1] = record_count;
    header[2] = 1;
    memcpy(g_arena + gpa + 12, header, sizeof(header));

    /* Every record's 24 bytes (id + 20 more) left as whatever's already
     * in the arena (random/boundary-biased) - the id field is what the
     * record_ids fixture found the overflow in, so leaving it fuzzer-
     * controlled matters more than constructing it explicitly here. */

    /* Trailer: cmd_buf_addr/cmd_buf_length. Bias toward small, page-
     * aligned-looking values sometimes (so task_translate's page_idx
     * arithmetic gets exercised on plausible-shaped input, not just
     * astronomically large addresses that always miss), fully random the
     * rest of the time. */
    if (rnd() % 2 == 0) {
        cmd_buf_addr = (uint64_t)(rnd() % 4096u) << 12;
    } else {
        cmd_buf_addr = ((uint64_t)rnd() << 32) | rnd();
    }
    cmd_buf_length = rnd() % 1024u;
    memcpy(g_arena + gpa + 12 + 12 + (uint64_t)record_count * 24u, &cmd_buf_addr, 8);
    memcpy(g_arena + gpa + 12 + 20 + (uint64_t)record_count * 24u, &cmd_buf_length, 8);

    return total_size;
}

/* One more layer deeper still, found by checking (2026-08-01, same
 * verify-don't-assume pass): even with write_exec_indirect2_packet above,
 * translated_gpa=/segment_header= never once appeared in 5000 iterations.
 * Reaching gbpvg_decode_task_translate()'s success path needs a real,
 * separately-issued DEFINE_TASK2 to have landed *first*, in an *earlier*
 * iteration, with a task_id this iteration's EXEC_INDIRECT2 happens to
 * reuse, AND a real, correctly-formatted 2-page radix tree at the pfn it
 * names - coordinating that across independent random iterations by
 * chance is astronomically unlikely, the same class of problem as every
 * earlier layer, just compounded across two separate calls instead of
 * one. Sidesteps it the same way gbpvg-replay.c's own task_translate
 * fixture does: call gbpvg_decode_learn_task_root() directly to install a
 * real, valid single-level task root (not by hoping a synthesized
 * DEFINE_TASK2 packet happens to parse into one), then issue a real
 * EXEC_INDIRECT2 whose cmd_buf_addr is guaranteed to resolve through it -
 * this is specifically fuzzing what happens *after* translation succeeds
 * (the segment-header parser and all three candidate scanners against
 * real/boundary-biased bytes at the resolved GPA), not the translate
 * mechanism's own already-fixture-tested correctness. */
static uint32_t write_exec_indirect2_with_valid_translate(struct gbpvg_decode_state *s,
                                                             uint64_t base, uint32_t off)
{
    uint32_t task_id = rnd() % GBPVG_MAX_EXEC_TASKS;
    uint32_t root_pfn = (ARENA_BYTES / 4096u) - 3u;
    uint32_t leaf_pfn = (ARENA_BYTES / 4096u) - 2u;
    uint32_t data_pfn = (ARENA_BYTES / 4096u) - 1u;
    uint32_t header[2] = { leaf_pfn, 1u };
    uint32_t in_page_offset = rnd() % 4096u;
    uint64_t cmd_buf_addr = in_page_offset; /* page_idx=0, matching leaf_idx 0 below */
    uint64_t cmd_buf_length;
    uint32_t record_count = rnd() % 3 == 0 ? GBPVG_EXEC_INDIRECT2_MAX_RECORDS : rnd() % 9;
    uint32_t payload_len = 12u + record_count * 24u + 16u;
    uint32_t total_size = 12u + payload_len;
    uint32_t completion_stamp = rnd();
    uint64_t gpa = base + off;
    uint32_t pkt_header[3];

    memcpy(g_arena + ((uint64_t)root_pfn << 12), header, sizeof(header));
    memcpy(g_arena + ((uint64_t)leaf_pfn << 12), &data_pfn, sizeof(data_pfn));
    gbpvg_decode_learn_task_root(s, false, 0, task_id, root_pfn);

    if (gpa + total_size > ARENA_BYTES || off + total_size > GBPVG_RING_PAGE_BYTES) {
        return write_structured_header(base, off, GPVG_CHILD_OP_EXEC_INDIRECT2);
    }

    memcpy(g_arena + gpa + 0, &(uint16_t){ GPVG_CHILD_OP_EXEC_INDIRECT2 }, 2);
    memcpy(g_arena + gpa + 2, &(uint16_t){ 0 }, 2);
    memcpy(g_arena + gpa + 4, &total_size, 4);
    memcpy(g_arena + gpa + 8, &completion_stamp, 4);

    pkt_header[0] = task_id;
    pkt_header[1] = record_count;
    pkt_header[2] = 1;
    memcpy(g_arena + gpa + 12, pkt_header, sizeof(pkt_header));

    /* CORRECTED (2026-08-01, same verify-don't-assume pass that already
     * fixed three earlier coverage illusions in this file): confirmed
     * empirically that inner_opcode==0x1a - the gate for the segment-
     * header's own render_pass_depth_HYPOTHESIS/render_pass_color0_
     * STRUCTURE logging this session added - never fired once in 20000
     * iterations even with this "guaranteed translate" builder already
     * in place. The translated GPA's own content was always whatever the
     * periodic random/boundary-biased arena fill happened to produce,
     * which spells out the specific 4 bytes "1a 00 00 00" at the right
     * relative offset with the same vanishingly small probability as
     * every earlier gate this chain has already fixed. One third of the
     * time, deliberately write a real 12-byte segment header (inner_
     * opcode forced to 0x1a, every other field random/boundary-biased)
     * at the translated location - forces cmd_buf_length large enough
     * (200 bytes) to sometimes reach both the depth hypothesis (needs
     * >=0x34) and the color0 structure parser (needs >=0x98), so this
     * new logging code actually runs under fuzzing instead of only ever
     * hitting cmdbuf_dump_len==0 or a non-0x1a opcode. */
    /* CAUGHT BY ASAN (2026-08-01, before this fix ever reached a commit):
     * the bound below was originally `in_page_offset + 12u <= 4096u`, but
     * the actual writes below extend through relative offset 0x0c+4=0x10
     * (16 bytes total: segment_size u32, 3 flag bytes, inner_opcode u32,
     * inner_total_length u32) - a real off-by-4 that let in_page_offset
     * reach up to 4084, and the last write (`g_arena + seg_gpa + 0x0c`,
     * 4 bytes) then land 4 bytes past the end of the entire 16 MiB
     * g_arena (data_pfn is deliberately this arena's own last page).
     * AddressSanitizer caught it immediately on 3 of the first 8 seeds
     * tried - a real out-of-bounds write in this fuzzer's own harness
     * code, not gb_pvg_decode.h, but the exact same class of off-by-N
     * bounds bug this whole session has been finding and fixing in the
     * real protocol code. Fixed to the correct 16-byte bound. */
    if (rnd() % 3 == 0 && in_page_offset + 16u <= 4096u) {
        uint64_t seg_gpa = ((uint64_t)data_pfn << 12) + in_page_offset;
        uint32_t seg_size = rnd();
        uint8_t enc = (uint8_t)rnd();
        uint8_t reuse = (uint8_t)rnd();
        uint8_t keep = (uint8_t)rnd();
        uint32_t inner_opcode = 0x1au;
        uint32_t inner_total_len = rnd();

        memcpy(g_arena + seg_gpa + 0x00, &seg_size, 4);
        g_arena[seg_gpa + 0x04] = enc;
        g_arena[seg_gpa + 0x05] = reuse;
        g_arena[seg_gpa + 0x06] = keep;
        memcpy(g_arena + seg_gpa + 0x08, &inner_opcode, 4);
        memcpy(g_arena + seg_gpa + 0x0c, &inner_total_len, 4);
        cmd_buf_length = 200u;
    } else {
        cmd_buf_length = rnd() % 512u;
    }
    memcpy(g_arena + gpa + 12 + 12 + (uint64_t)record_count * 24u, &cmd_buf_addr, 8);
    memcpy(g_arena + gpa + 12 + 20 + (uint64_t)record_count * 24u, &cmd_buf_length, 8);

    return total_size;
}

static uint32_t write_map_memory2_packet(uint64_t base, uint32_t off, bool is_map)
{
    uint16_t opcode = is_map ? GPVG_CHILD_OP_MAP_MEMORY2 : GPVG_CHILD_OP_UNMAP_MEMORY;
    uint16_t stamp_count = 0;
    uint32_t payload_len = 20u;
    uint32_t total_size = 12u + payload_len;
    uint32_t completion_stamp = rnd();
    uint64_t gpa = base + off;
    uint32_t assoc_id;
    uint64_t addr, length;

    if (gpa + total_size > ARENA_BYTES || off + total_size > GBPVG_RING_PAGE_BYTES) {
        return write_structured_header(base, off, opcode);
    }

    memcpy(g_arena + gpa + 0, &opcode, 2);
    memcpy(g_arena + gpa + 2, &stamp_count, 2);
    memcpy(g_arena + gpa + 4, &total_size, 4);
    memcpy(g_arena + gpa + 8, &completion_stamp, 4);

    assoc_id = rnd() % 6u; /* real range observed is 0-3; a bit past it on purpose */
    addr = (rnd() % 2 == 0) ? (uint64_t)(rnd() % 4096u) << 12 : (((uint64_t)rnd() << 32) | rnd());
    length = rnd() % (1u << 20);
    memcpy(g_arena + gpa + 12 + 0, &assoc_id, 4);
    memcpy(g_arena + gpa + 12 + 4, &addr, 8);
    memcpy(g_arena + gpa + 12 + 12, &length, 8);

    return total_size;
}

static uint32_t write_device_info_tahoe_packet(uint64_t base, uint32_t off)
{
    uint16_t stamp_count = 0;
    uint32_t payload_len = 12u;
    uint32_t total_size = 12u + payload_len;
    uint32_t completion_stamp = rnd();
    uint64_t gpa = base + off;
    uint32_t kind, resp_qwords, resp_pfn;

    if (gpa + total_size > ARENA_BYTES || off + total_size > GBPVG_RING_PAGE_BYTES) {
        return write_structured_header(base, off, GPVG_ROOT_OP_DEVICE_INFO_TAHOE);
    }

    memcpy(g_arena + gpa + 0, &(uint16_t){ GPVG_ROOT_OP_DEVICE_INFO_TAHOE }, 2);
    memcpy(g_arena + gpa + 2, &stamp_count, 2);
    memcpy(g_arena + gpa + 4, &total_size, 4);
    memcpy(g_arena + gpa + 8, &completion_stamp, 4);

    kind = rnd();
    resp_qwords = rnd() % 64u;
    /* resp_pfn biased toward small, in-arena values so the TLV write path
     * (a real guest-memory write, not just a read) actually gets
     * exercised sometimes, not just always failing the DMA write. */
    resp_pfn = (rnd() % 2 == 0) ? rnd() % (ARENA_BYTES / 4096u) : rnd();
    memcpy(g_arena + gpa + 12 + 0, &kind, 4);
    memcpy(g_arena + gpa + 12 + 4, &resp_qwords, 4);
    memcpy(g_arena + gpa + 12 + 8, &resp_pfn, 4);

    return total_size;
}

/* Same exact-payload_len problem as EXEC_INDIRECT2/MAP_MEMORY2/
 * DEVICE_INFO_TAHOE above, checked and confirmed for DEFINE_TASK2 too
 * (2026-08-01) before assuming it needed the same fix: a verbose-logging
 * run showed DEFINE_TASK2 dispatched 126 times via Layer 3, every single
 * one declined with "unexpected payload_len" - gbpvg_decode_handle_
 * define_task2() needs exactly 16 bytes (4 u32s), just as unlikely to
 * land on by chance as the others. (SETUP_SHARED_STATE, checked the same
 * way, did NOT need this treatment - its own check is `payload_len >= 8`,
 * not an exact match, so Layer 3's random total_size already satisfies it
 * most of the time: 40/40 real shared-state blob writes observed in the
 * same 5000-iteration check, no fix needed there.) */
static uint32_t write_define_task2_packet(uint64_t base, uint32_t off, bool is_root, uint32_t task_id)
{
    uint16_t opcode = is_root ? GPVG_ROOT_OP_DEFINE_TASK2 : GPVG_CHILD_OP_DEFINE_TASK2;
    uint16_t stamp_count = 0;
    uint32_t payload_len = 16u;
    uint32_t total_size = 12u + payload_len;
    uint32_t completion_stamp = rnd();
    uint64_t gpa = base + off;
    uint32_t fields[4];

    if (gpa + total_size > ARENA_BYTES || off + total_size > GBPVG_RING_PAGE_BYTES) {
        return write_structured_header(base, off, opcode);
    }

    memcpy(g_arena + gpa + 0, &opcode, 2);
    memcpy(g_arena + gpa + 2, &stamp_count, 2);
    memcpy(g_arena + gpa + 4, &total_size, 4);
    memcpy(g_arena + gpa + 8, &completion_stamp, 4);

    fields[0] = task_id;
    fields[1] = rnd();
    fields[2] = rnd();
    /* fields[3] (root_pfn) biased toward small in-arena values sometimes,
     * so a later EXEC_INDIRECT2 iteration reusing the same task_id range
     * has a real (if not guaranteed - that's what
     * write_exec_indirect2_with_valid_translate is for) chance of finding
     * a root that at least reads as *something* rather than immediately
     * failing the root_page_pfn==0 guard. */
    fields[3] = (rnd() % 2 == 0) ? rnd() % (ARENA_BYTES / 4096u) : rnd();
    memcpy(g_arena + gpa + 12, fields, sizeof(fields));

    return total_size;
}

int main(int argc, char **argv)
{
    struct gbpvg_decode_state s;
    int iterations = (argc > 2) ? atoi(argv[2]) : 20000;
    int i;

    g_seed = (argc > 1) ? (unsigned)strtoul(argv[1], NULL, 0) : 0xC0FFEEu;
    printf("fuzz_gbpvg: seed=%u, iterations=%d\n", g_seed, iterations);

    randomize_arena();

    memset(&s, 0, sizeof(s));
    s.ops = &g_ops;
    s.ctx = NULL;

    for (i = 0; i < iterations; i++) {
        uint32_t mode = rnd() % 5;

        /* Full state reset periodically (paired with the arena re-
         * randomization below), not every iteration - letting task-root/
         * mapping state accumulate across several iterations is what lets
         * a later EXEC_INDIRECT2 iteration actually reach its task-
         * translate success path, which a state reset every single
         * iteration would make effectively unreachable (that path needs a
         * real DEFINE_TASK2 to have landed first). Mixed with periodic
         * fresh-start iterations so both "long-running boot" and "fresh
         * device" code paths get real coverage. */
        if (i % 97 == 0) {
            gbpvg_exec_free(&s);
            memset(&s, 0, sizeof(s));
            s.ops = &g_ops;
            s.ctx = NULL;
        }

        if (mode == 0) {
            /* Layer 1: direct ring processing - random base/producer_off
             * against the random arena, exercising header validation and
             * every opcode handler's payload parsing. consumer_off starts
             * at a random page-relative offset too, not always 0. */
            uint64_t base = (uint64_t)rnd_range(0, ARENA_BYTES / 4096u) * 4096u;
            uint32_t producer_off = rnd() % GBPVG_RING_PAGE_BYTES;
            uint32_t consumer_off = rnd() % GBPVG_RING_PAGE_BYTES;
            bool is_root = (rnd() % 2) == 0;
            uint32_t chan_num = rnd() % (GPVG_MAX_CHILD_CHANNELS + 2);

            gbpvg_decode_process_ring(&s, base, producer_off, &consumer_off, is_root, chan_num);
        } else if (mode == 1) {
            /* Layer 2a: kick_root - random fifo_base_page/fifo_start/
             * fifo_written against the random arena, exercising the root
             * ring's own base-address computation and drain loop. */
            s.fifo_base_page = rnd_range(0, ARENA_BYTES / 4096u);
            s.fifo_start = rnd() % GBPVG_RING_PAGE_BYTES;
            s.fifo_written = rnd() % GBPVG_RING_PAGE_BYTES;
            s.fifo_read = rnd() % GBPVG_RING_PAGE_BYTES;

            gbpvg_decode_kick_root(&s);
        } else if (mode == 2) {
            /* Layer 3: structured single packet - a real, valid header
             * (see write_structured_header's own comment for why this
             * mode exists at all) with a random opcode, so opcode-
             * specific parsing actually runs on (near) every call instead
             * of almost always hitting the total_size early-reject path.
             * opcode is a mix: explicit known opcodes most of the time
             * (weighted toward the ones with the most real parsing logic
             * - EXEC_INDIRECT2/MAP_MEMORY2/DEVICE_INFO_TAHOE/DEFINE_TASK2
             * - to make sure their specific code gets real iteration
             * budget, not just an equal 1/65536 share), pure random the
             * rest of the time for unknown-opcode-path coverage too. */
            static const uint16_t known_opcodes[] = {
                GPVG_CHILD_OP_SETUP_SHARED_STATE, GPVG_CHILD_OP_ONLINE_ACK,
                GPVG_CHILD_OP_UNMAP_MEMORY, GPVG_CHILD_OP_EXEC_INDIRECT2,
                GPVG_CHILD_OP_DEFINE_TASK2, GPVG_CHILD_OP_MAP_MEMORY2,
                GPVG_ROOT_OP_SET_OBJECT_LIST, GPVG_ROOT_OP_DEFINE_TASK2,
                GPVG_ROOT_OP_DEVICE_INFO_TAHOE,
                /* Added 2026-08-01: PRESENT_FRAME/DISPLAY_SWAP dispatch (and
                 * therefore the periodic task-submission-summary gate at
                 * present_frame_count%60, added this same session) had zero
                 * real coverage - unlike EXEC_INDIRECT2 etc. it has no strict
                 * payload_len gate, so unlike those it needs no dedicated
                 * write_*_packet() builder, just a seat in this weighted
                 * list to stop relying on a 1-in-3-times-1-in-32768 pure
                 * random hit that 20000 iterations essentially never rolls. */
                GPVG_CHILD_OP_PRESENT_X86, GPVG_CHILD_OP_DISPLAY_SWAP,
            };
            uint64_t base = (uint64_t)rnd_range(0, ARENA_BYTES / 4096u) * 4096u;
            uint32_t off = rnd() % (GBPVG_RING_PAGE_BYTES - 12u);
            uint32_t consumer_off = off;
            bool is_root = (rnd() % 2) == 0;
            uint32_t chan_num = rnd() % (GPVG_MAX_CHILD_CHANNELS + 2);
            uint16_t opcode = (rnd() % 3 != 0)
                ? known_opcodes[rnd() % (sizeof(known_opcodes) / sizeof(known_opcodes[0]))]
                : (uint16_t)rnd();

            {
                uint32_t total_size = write_structured_header(base, off, opcode);
                uint32_t producer_off = (consumer_off + total_size) % GBPVG_RING_PAGE_BYTES;

                gbpvg_decode_process_ring(&s, base, producer_off, &consumer_off, is_root, chan_num);
            }
        } else if (mode == 3) {
            /* Layer 2b: kick_child - random root_page (so desc_gpa lands
             * somewhere in-bounds most of the time) and a random doorbell
             * value (channel number, including out-of-range ones), against
             * the random arena for the FIFORingDescriptor/PFN-array
             * indirection layer itself. */
            uint32_t doorbell;

            s.root_page = rnd_range(0, ARENA_BYTES / 4096u);
            doorbell = rnd() % (GPVG_MAX_CHILD_CHANNELS + 4);

            gbpvg_decode_kick_child(&s, doorbell);
        } else {
            /* Layer 4: deep-structural payload for the three highest-
             * value opcodes (see write_exec_indirect2_packet/
             * write_map_memory2_packet/write_device_info_tahoe_packet's
             * own comment for why Layer 3 alone still wasn't enough for
             * these specifically) - a real header AND a real, internally-
             * valid payload structure, so the record_ids loop, task-
             * translate, segment-header parser, and all three candidate
             * scanners actually run, not just their own length-mismatch
             * decline paths. task_id sometimes deliberately reuses a
             * small range so a prior iteration's DEFINE_TASK2-shaped
             * garbage (mode 2 sometimes produces one) has a real chance
             * of making a later EXEC_INDIRECT2's task-translate succeed. */
            uint64_t base = (uint64_t)rnd_range(0, ARENA_BYTES / 4096u) * 4096u;
            uint32_t off = rnd() % (GBPVG_RING_PAGE_BYTES / 2u);
            uint32_t consumer_off = off;
            bool is_root = (rnd() % 2) == 0;
            uint32_t chan_num = rnd() % (GPVG_MAX_CHILD_CHANNELS + 2);
            uint32_t which = rnd() % 5;
            uint32_t total_size;

            if (which == 0) {
                uint32_t task_id = rnd() % 16u;
                total_size = write_exec_indirect2_packet(base, off, task_id);
            } else if (which == 1) {
                total_size = write_map_memory2_packet(base, off, (rnd() % 2) == 0);
            } else if (which == 2) {
                total_size = write_device_info_tahoe_packet(base, off);
            } else if (which == 3) {
                uint32_t task_id = rnd() % 16u;
                total_size = write_define_task2_packet(base, off, is_root, task_id);
            } else {
                /* Guaranteed-translate-success variant - see
                 * write_exec_indirect2_with_valid_translate's own comment.
                 * Uses the last 3 arena pages as its dedicated task-root/
                 * leaf/data pages; base is capped below that range for
                 * this specific case so this mode's own packet write can
                 * never clobber them. */
                base = (uint64_t)rnd_range(0, ARENA_BYTES / 4096u - 4u) * 4096u;
                total_size = write_exec_indirect2_with_valid_translate(&s, base, off);
            }

            {
                uint32_t producer_off = (consumer_off + total_size) % GBPVG_RING_PAGE_BYTES;

                gbpvg_decode_process_ring(&s, base, producer_off, &consumer_off, is_root, chan_num);
            }
        }

        /* Re-randomize periodically rather than every iteration (this
         * arena is 16 MiB - re-filling it every single iteration would
         * make this fuzzer far slower for no real benefit) so successive
         * iterations against the same content can build up task-root/
         * mapping state in `s` the way a real multi-packet boot would,
         * occasionally reaching deeper opcode-specific code paths (e.g.
         * EXEC_INDIRECT2's task-translate) that a single fresh-arena shot
         * mostly can't. */
        if (i % 64 == 0) {
            if ((i / 64) % 3 == 0) {
                randomize_arena_boundary_biased();
            } else {
                randomize_arena();
            }
        }

        if (i % 5000 == 0) {
            printf("  %d/%d\n", i, iterations);
        }
    }

    printf("fuzz_gbpvg: %d iterations, no crash\n", iterations);
    printf("fuzz_gbpvg: present_frame_count at exit: %u (this fuzzer's periodic full-state "
           "reset every 97 iterations means this rarely climbs high enough to exercise the "
           "task-submission-summary gate at %%60 by chance - see gbpvg-replay.c's dedicated, "
           "deterministic fixture for that specific path instead)\n",
           s.present_frame_count);
    return 0;
}
