/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 *
 * gbpvg-replay - standalone regression test for protocol/gb_pvg_decode.h,
 * the same opcode decode/dispatch core the real gb-pvg QEMU device runs.
 * No VM boot required: guest memory is a flat host buffer, backing the
 * decode core's mem_read/mem_write callbacks directly.
 *
 * Two kinds of fixtures, in order:
 *
 * 1. A compact, purpose-built reconstruction of the initial bring-up
 *    traffic captured on 2026-07-31 (see protocol/gb_pvg_proto.md's
 *    BREAKTHROUGH section and protocol/traces/gb-pvg-golden-init-2026-07-31*.log)
 *    - not a byte-for-byte replay of that noisy real session, but a clean
 *    scenario exercising every one of that session's seven bring-up fixes:
 *    root ring draining, completion stamps (root and child), the child-
 *    channel FIFORingDescriptor + PFN-array indirection, SETUP_SHARED_STATE
 *    parsing, and the shared-state blob's load-bearing +0x104=0xC field.
 *
 * 2. Real-captured-byte fixtures for every Phase B opcode decoded since
 *    (MAP_MEMORY2/UNMAP_MEMORY and the address-space map table, DELETE_*,
 *    SET_OBJECT_LIST, SYNCHRONIZE_RESOURCES, DEFINE_TASK2/DEFINE_FIFO,
 *    DEVICE_INFO_TAHOE, EXEC_INDIRECT2 including its variable record_count
 *    framing and cmd_buf_addr/length trailer, PRESENT_FRAME/DISPLAY_SWAP,
 *    and the write_ptr-overshoot ring-desync fix) - payload bytes are
 *    verbatim from real Tahoe guest traffic wherever possible, not
 *    synthetic, so a parser regression against real protocol shapes shows
 *    up here before a VM boot.
 *
 * If a future change to gb_pvg_decode.h breaks any of these, this catches
 * it in milliseconds instead of a multi-minute real VM boot.
 */
#include <stdio.h>
#include "../protocol/gb_pvg_spvfix.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#include "../protocol/gb_pvg_decode.h"
#include "../protocol/gb_pvg_res.h"

/* 19 -> 25 (2026-08-01): the new BREAKTHROUGH-sample segment-header/double-
 * scanner fixture needs 5 fresh PFNs (task root header, task leaf PTE page,
 * real data page, ring PFN-array, ring data page) beyond every PFN already
 * spoken for by earlier fixtures (0-18).
 * 25 -> 27 (2026-08-01, same window): the record_ids-overflow regression
 * fixture needs 2 more fresh PFNs (ring PFN-array, ring data page).
 * 27 -> 29 (2026-08-01, same window): the ONLINE_ACK milestone-coverage
 * fixture needs 2 more fresh PFNs (ring PFN-array, ring data page) -
 * ONLINE_ACK itself, it turns out, had never been exercised by any
 * fixture in this file before now, a real coverage gap surfaced while
 * adding the milestone tracking. */
#define ARENA_PAGES 34u
#define ARENA_BYTES (ARENA_PAGES * 4096u)

static uint8_t g_arena[ARENA_BYTES];
static int g_checks = 0;
static int g_failures = 0;

#define GPA(pfn, off) (((uint64_t)(pfn) << 12) + (uint64_t)(off))

static bool sim_mem_read(void *ctx, uint64_t gpa, void *buf, uint32_t len)
{
    (void)ctx;
    if (gpa + len > ARENA_BYTES) {
        fprintf(stderr, "sim_mem_read: out of arena bounds gpa=0x%"PRIx64" len=%u\n", gpa, len);
        return false;
    }
    memcpy(buf, g_arena + gpa, len);
    return true;
}

static bool sim_mem_write(void *ctx, uint64_t gpa, const void *buf, uint32_t len)
{
    (void)ctx;
    if (gpa + len > ARENA_BYTES) {
        fprintf(stderr, "sim_mem_write: out of arena bounds gpa=0x%"PRIx64" len=%u\n", gpa, len);
        return false;
    }
    memcpy(g_arena + gpa, buf, len);
    return true;
}

static void sim_raise_gpu_irq(void *ctx, uint32_t bits) { (void)ctx; (void)bits; }
static void sim_on_online_ack(void *ctx) { (void)ctx; }

static int g_present_frame_calls = 0;
static void sim_present_frame(void *ctx) { (void)ctx; g_present_frame_calls++; }

static void sim_log(void *ctx, const char *line)
{
    (void)ctx;
    printf("  log: %s\n", line);
}

static const struct gbpvg_decode_ops sim_ops = {
    .mem_read = sim_mem_read,
    .mem_write = sim_mem_write,
    .raise_gpu_irq = sim_raise_gpu_irq,
    .on_online_ack = sim_on_online_ack,
    .present_frame = sim_present_frame,
    .log_unimp = sim_log,
    .log_guest_error = sim_log,
};

static void write_pkt_header(uint64_t gpa, uint16_t opcode, uint16_t stamp_count,
                              uint32_t total_size, uint32_t completion_stamp)
{
    struct gpvg_pkt_header hdr;

    hdr.opcode = opcode;
    hdr.stamp_count = stamp_count;
    hdr.total_size = total_size;
    hdr.completion_stamp = completion_stamp;
    memcpy(g_arena + gpa, &hdr, sizeof(hdr));
}

/* Writes a real captured payload (verbatim bytes from
 * protocol/traces/gb-pvg-first-frame-window-2026-07-31.log) right after a
 * packet header at gpa. */
static void write_payload(uint64_t gpa, const uint8_t *payload, size_t len)
{
    memcpy(g_arena + gpa + sizeof(struct gpvg_pkt_header), payload, len);
}

static void check(bool cond, const char *what)
{
    g_checks++;
    if (cond) {
        printf("PASS: %s\n", what);
    } else {
        printf("FAIL: %s\n", what);
        g_failures++;
    }
}

int main(void)
{
    struct gbpvg_decode_state s;
    uint32_t v32;
    char bgra[4];

    memset(&s, 0, sizeof(s));
    s.ops = &sim_ops;
    s.ctx = NULL;
    memset(g_arena, 0, sizeof(g_arena));

    /* === Root ring: FIFO_BASE_PAGE=PFN1, FIFO_START=0x1000 (one page) ===
     * matches the real observed relationship (Fix 3) - ring data actually
     * starts at PFN2, not at FIFO_BASE_PAGE's own offset 0. Stamp cells
     * (Fix 5) live at FIFO_BASE_PAGE<<12 + slot*4, i.e. inside PFN1. */
    printf("--- root ring (Fix 3, Fix 5) ---\n");
    s.fifo_base_page = 1;
    s.fifo_start = 0x1000;

    write_pkt_header(GPA(1, 0x1000), GPVG_ROOT_OP_DEFINE_TASK2, 0, 28, 1);
    s.fifo_written = 28;
    gbpvg_decode_kick_root(&s);

    check(s.fifo_read == 28, "root ring: consumer offset advances past DEFINE_TASK2's 28 bytes");
    sim_mem_read(NULL, GPA(1, 0), &v32, 4);
    check(v32 == 1, "root ring: stamp cell (slot 0) advances to completion_stamp=1");

    /* === Child channel 5: FIFORingDescriptor in ROOT_PAGE (Fix 6) ===
     * desc.ring_pfn (PFN4) is a PFN-ARRAY page, not ring data directly -
     * entry[0] there points at PFN5, the real ring data page (Fix 6's
     * second half). The one packet on that ring is a real
     * SETUP_SHARED_STATE (Fix 7): payload [display_index][shared_state_pfn]. */
    printf("\n--- child ch=5: descriptor + PFN-array indirection (Fix 6) ---\n");
    s.root_page = 3;

    const uint32_t chan = 5;
    const uint64_t desc_gpa = GPA(3, GPVG_CHANNEL_BLOCK_BASE
                                       + (uint64_t)(chan - 1) * GPVG_CHANNEL_BLOCK_STRIDE);

    write_pkt_header(GPA(5, 0), GPVG_CHILD_OP_SETUP_SHARED_STATE, 0, 20, 1);
    v32 = 0; /* display_index */
    memcpy(g_arena + GPA(5, 12), &v32, 4);
    v32 = 6; /* shared_state_pfn */
    memcpy(g_arena + GPA(5, 16), &v32, 4);

    v32 = 20; memcpy(g_arena + desc_gpa + 0x00, &v32, 4); /* write_ptr */
    v32 = 0;  memcpy(g_arena + desc_gpa + 0x04, &v32, 4); /* read_ptr */
    v32 = 4;  memcpy(g_arena + desc_gpa + 0x10, &v32, 4); /* ring_pfn -> PFN-array page */
    v32 = 5;  memcpy(g_arena + GPA(4, 0), &v32, 4);       /* PFN-array entry[0] -> real ring data */

    gbpvg_decode_kick_child(&s, chan);

    sim_mem_read(NULL, desc_gpa + 0x04, &v32, 4);
    check(v32 == 20, "child ch=5: descriptor read_ptr published back to +0x04 after drain");

    sim_mem_read(NULL, GPA(1, (uint64_t)chan * 4), &v32, 4);
    check(v32 == 1, "child ch=5: stamp cell (slot 5) advances to completion_stamp=1");

    /* === SETUP_SHARED_STATE side effects (Fix 7) === */
    printf("\n--- SETUP_SHARED_STATE: shared-state blob (Fix 7) ---\n");
    check(s.shared_state_known, "shared_state_known latched");
    check(s.shared_state_gpa == GPA(6, 0), "shared_state_gpa == shared_state_pfn<<12");

    /* Corrected 2026-10-07 against reims-vgpu's reference host: +0x100/+0x104 belong
     * to the guest (pending / event-enable) and must be left alone; sizes are in
     * millimetres, cursor features 3, modes are {u16 w, u16 h, u32 hz<<16} x 0x10. */
    sim_mem_read(NULL, GPA(6, 0x100), &v32, 4);
    check(v32 == 0, "display page +0x100 pending word is not pre-set by the host");
    sim_mem_read(NULL, GPA(6, 0x104), &v32, 4);
    check(v32 == 0, "display page +0x104 enable mask is guest-owned and untouched");
    {
        uint16_t w_mm = 0, h_mm = 0, count = 0, mw = 0, mh = 0;
        uint32_t cursor = 0, hz = 0;

        sim_mem_read(NULL, GPA(6, 0x14), &w_mm, 2);
        sim_mem_read(NULL, GPA(6, 0x16), &h_mm, 2);
        check(w_mm == 480 && h_mm == 270, "display page physical size is 480x270 mm");
        sim_mem_read(NULL, GPA(6, 0x20), &cursor, 4);
        check(cursor == 3, "display page cursor features == SHOW|MOVE");
        sim_mem_read(NULL, GPA(6, 0x208), &count, 2);
        check(count == 4, "display page advertises 4 timing entries");
        sim_mem_read(NULL, GPA(6, 0x210), &mw, 2);
        sim_mem_read(NULL, GPA(6, 0x212), &mh, 2);
        sim_mem_read(NULL, GPA(6, 0x214), &hz, 4);
        check(mw == 1920 && mh == 1080 && hz == (120u << 16),
              "display page timing[0] is 1920x1080 at 120.0 Hz (16.16)");
    }
    (void)bgra;

    /* === Phase B, offline decode pass 1 (2026-07-31): structured per-opcode
     * parsing against real captured bytes. See gb_pvg_proto.md's "Phase B,
     * offline decode pass 1" section for provenance of every payload below -
     * these are the exact bytes a real Tahoe guest sent, not synthetic ones.
     * Child ch=2 gets its own FIFORingDescriptor + PFN-array (PFN9/PFN10),
     * separate from ch=5's above, purely to avoid ring collisions in this
     * test - it's not evidence about the real device's channel numbering. */
    printf("\n--- child ch=2: MAP_MEMORY2/UNMAP_MEMORY real-byte map table (Phase B) ---\n");
    {
        static const uint8_t map_118000_20000[20] = { /* real: line 3563 */
            0x01, 0, 0, 0,  0x00, 0x80, 0x11, 0, 0, 0, 0, 0,  0x00, 0x00, 0x02, 0, 0, 0, 0, 0
        };
        static const uint8_t map_105000_1000[20] = { /* real: line 7490 */
            0x02, 0, 0, 0,  0x00, 0x50, 0x10, 0, 0, 0, 0, 0,  0x00, 0x10, 0, 0, 0, 0, 0, 0
        };
        static const uint8_t unmap_105000_1000[20] = { /* real: line 7529, matches map above */
            0x02, 0, 0, 0,  0x00, 0x50, 0x10, 0, 0, 0, 0, 0,  0x00, 0x10, 0, 0, 0, 0, 0, 0
        };
        static const uint8_t unmap_104000_1000[20] = { /* real: line 7524, never mapped in this test */
            0x02, 0, 0, 0,  0x00, 0x40, 0x10, 0, 0, 0, 0, 0,  0x00, 0x10, 0, 0, 0, 0, 0, 0
        };
        const uint32_t chan2 = 2;
        const uint64_t desc2_gpa = GPA(3, GPVG_CHANNEL_BLOCK_BASE
                                            + (uint64_t)(chan2 - 1) * GPVG_CHANNEL_BLOCK_STRIDE);
        uint32_t off = 0, write_ptr;

        v32 = 9; memcpy(g_arena + desc2_gpa + 0x10, &v32, 4);   /* ring_pfn -> PFN9 (PFN-array) */
        v32 = 10; memcpy(g_arena + GPA(9, 0), &v32, 4);          /* PFN-array entry[0] -> PFN10 */

        /* real MAP_MEMORY2 addr=0x118000 len=0x20000 */
        write_pkt_header(GPA(10, off), GPVG_CHILD_OP_MAP_MEMORY2, 0, 32, 1);
        write_payload(GPA(10, off), map_118000_20000, sizeof(map_118000_20000));
        off += 32;
        /* same real packet resubmitted verbatim - tests overlap rejection */
        write_pkt_header(GPA(10, off), GPVG_CHILD_OP_MAP_MEMORY2, 0, 32, 2);
        write_payload(GPA(10, off), map_118000_20000, sizeof(map_118000_20000));
        off += 32;
        /* real UNMAP_MEMORY for an address never mapped in this test */
        write_pkt_header(GPA(10, off), GPVG_CHILD_OP_UNMAP_MEMORY, 0, 32, 3);
        write_payload(GPA(10, off), unmap_104000_1000, sizeof(unmap_104000_1000));
        off += 32;
        /* real MAP_MEMORY2 addr=0x105000 len=0x1000 */
        write_pkt_header(GPA(10, off), GPVG_CHILD_OP_MAP_MEMORY2, 0, 32, 4);
        write_payload(GPA(10, off), map_105000_1000, sizeof(map_105000_1000));
        off += 32;
        /* real UNMAP_MEMORY for that same addr/length - exact matching pair */
        write_pkt_header(GPA(10, off), GPVG_CHILD_OP_UNMAP_MEMORY, 0, 32, 5);
        write_payload(GPA(10, off), unmap_105000_1000, sizeof(unmap_105000_1000));
        off += 32;
        write_ptr = off;

        memcpy(g_arena + desc2_gpa + 0x00, &write_ptr, 4);
        v32 = 0; memcpy(g_arena + desc2_gpa + 0x04, &v32, 4);

        gbpvg_decode_kick_child(&s, chan2);

        /* map_118000_20000 carries assoc_id=1 (first payload byte); the
         * other three packets in this test carry assoc_id=2, so this
         * surviving mapping lives in bucket 1, not the flat table this
         * check used before task-scoped bucketing. */
        check(s.tasks[1].mapping_count == 1,
              "map table: exactly one live mapping in assoc_id=1 bucket after both cycles");
        check(s.tasks[1].mapping_count == 1 && s.tasks[1].mappings[0].addr == 0x118000 &&
              s.tasks[1].mappings[0].length == 0x20000,
              "map table: surviving mapping in assoc_id=1 bucket is the real addr=0x118000 len=0x20000 range");
        check(s.tasks[2].mapping_count == 0,
              "map table: assoc_id=2 bucket empty (its one mapping was matched and unmapped)");

        sim_mem_read(NULL, desc2_gpa + 0x04, &v32, 4);
        check(v32 == write_ptr, "child ch=2: descriptor read_ptr fully drains all 5 packets");
    }

    /* === Task-scoped containment lookup (2026-08-01): gbpvg_decode_find_
     * mapping_containing() searches every task bucket for a mapping whose
     * [addr, addr+length) range contains a given address - the operation
     * EXEC_INDIRECT2's trailer now uses as a diagnostic before its direct
     * read, added after reading QEMU's real apple-gfx.m (the only known
     * working implementation of this device) confirmed the real protocol
     * resolves addresses this way, not via a global/flat table. Reuses the
     * state left behind by the MAP_MEMORY2 test above: bucket 1 holds one
     * live mapping, addr=0x118000 length=0x20000; bucket 2 is empty. */
    printf("\n--- task-scoped containment lookup (Phase B) ---\n");
    {
        uint32_t found_assoc_id;
        uint64_t found_addr, found_length;
        bool hit;

        hit = gbpvg_decode_find_mapping_containing(&s, 0x118000, &found_assoc_id,
                                                    &found_addr, &found_length);
        check(hit && found_assoc_id == 1 && found_addr == 0x118000 && found_length == 0x20000,
              "containment: exact range start (0x118000) found in assoc_id=1");

        hit = gbpvg_decode_find_mapping_containing(&s, 0x137fff, &found_assoc_id,
                                                    &found_addr, &found_length);
        check(hit && found_assoc_id == 1 && found_addr == 0x118000,
              "containment: last byte of range (0x137fff) found in assoc_id=1");

        hit = gbpvg_decode_find_mapping_containing(&s, 0x138000, &found_assoc_id,
                                                    &found_addr, &found_length);
        check(!hit, "containment: one past the end (0x138000) is an exclusive upper bound, no hit");

        hit = gbpvg_decode_find_mapping_containing(&s, 0x105000, &found_assoc_id,
                                                    &found_addr, &found_length);
        check(!hit, "containment: address unmapped in every bucket (0x105000) has no hit");
    }

    /* === Task page-table translation (2026-08-01, Phase B) ===
     * gbpvg_decode_task_translate() mirrors libapplegfx-vulkan's
     * lagfx_task_translate() - a 3-level radix tree rooted at a task's
     * root_page_pfn (learned from DEFINE_TASK2). Real captured
     * DEFINE_TASK2 dereferences don't give us real leaf-PTE content (no
     * live VM in this offline harness), so this builds a minimal,
     * correctly-formatted single-level tree (levels=1, the simplest
     * real case) by hand and self-verifies the expected output address
     * before asserting - the same discipline used for every other
     * hand-built fixture in this file after two prior hand-transcription
     * bugs. PFNs 16/17 are otherwise unused in this arena. */
    printf("\n--- task page-table translation (Phase B) ---\n");
    {
        const uint32_t task_id = 5;
        const uint32_t root_pfn = 16;   /* header page: [u32 l1_pfn][u32 levels] */
        const uint32_t leaf_pfn = 17;   /* levels=1: root_pfn's l1_pfn IS the leaf page */
        const uint32_t data_pfn = 200;  /* arbitrary - never dereferenced, only the
                                          * computed GPA is checked */
        const uint64_t dev_addr = 0x500;              /* page_idx=0, in-page offset=0x500 */
        const uint64_t expect_gpa = ((uint64_t)data_pfn << 12) | (dev_addr & 0xfff);
        uint64_t got_gpa = 0;
        bool ok;

        v32 = leaf_pfn; memcpy(g_arena + GPA(root_pfn, 0), &v32, 4);  /* l1_pfn */
        v32 = 1;         memcpy(g_arena + GPA(root_pfn, 4), &v32, 4); /* levels */
        v32 = data_pfn;  memcpy(g_arena + GPA(leaf_pfn, 0), &v32, 4); /* leaf PTE, idx 0 */

        gbpvg_decode_learn_task_root(&s, true, 0, task_id, root_pfn);

        ok = gbpvg_decode_task_translate(&s, task_id, dev_addr, &got_gpa);
        check(ok && got_gpa == expect_gpa,
              "task_translate: single-level tree resolves dev_addr to the expected GPA");

        ok = gbpvg_decode_task_translate(&s, task_id + 1, dev_addr, &got_gpa);
        check(!ok, "task_translate: unknown task_id fails closed, not a guess");

        gbpvg_decode_learn_task_root(&s, true, 0, task_id + 2, 0);
        ok = gbpvg_decode_task_translate(&s, task_id + 2, dev_addr, &got_gpa);
        check(!ok, "task_translate: root_page_pfn=0 (legitimately uninitialized) fails closed");

        v32 = leaf_pfn; memcpy(g_arena + GPA(root_pfn, 0), &v32, 4);
        v32 = 5;        memcpy(g_arena + GPA(root_pfn, 4), &v32, 4); /* levels=5, invalid */
        ok = gbpvg_decode_task_translate(&s, task_id, dev_addr, &got_gpa);
        check(!ok, "task_translate: levels=5 (outside the valid 1-4 range) fails closed");
    }

    /* === DEVICE_INFO_TAHOE TLV reply (2026-08-01, Phase B; table corrected
     * later the same session against reims-vgpu's real, working values -
     * see gbpvg_decode_write_device_info_tlv()'s own comment) ===
     * The real-byte fixture below (real captured fields=[0x2d,0x200,0x16d33])
     * exercises the full opcode dispatch but its resp_pfn falls outside this
     * harness's small arena, so it correctly fails the DMA write and stops
     * there - this block tests the writer directly with an in-bounds
     * resp_pfn and checks actual written content, not just "didn't crash".
     * PFN 18 is otherwise unused in this arena.
     *
     * Keys are sparse now (real keys 20, 22, 38, 39 are absent; 42, 44
     * exist) - pair index is position in the table, not key-1. 39 real
     * pairs + 1 sentinel = 40 total; key 37 is the 35th real pair (index
     * 34, 0-based) by direct count of the table in
     * gbpvg_decode_write_device_info_tlv(). */
    printf("\n--- DEVICE_INFO_TAHOE TLV reply (Phase B, corrected against reims-vgpu) ---\n");
    {
        const uint32_t resp_pfn = 18;
        const uint64_t resp_gpa = GPA(resp_pfn, 0);
        uint32_t key, value;

        gbpvg_decode_write_device_info_tlv(&s, resp_gpa, 0x200);

        memcpy(&key,   g_arena + resp_gpa + 0, 4);
        memcpy(&value, g_arena + resp_gpa + 4, 4);
        check(key == 1 && value == 8,
              "device_info_tlv: first pair is key=1 value=8 (reims-vgpu real value)");

        memcpy(&key,   g_arena + resp_gpa + 34 * 8, 4);
        memcpy(&value, g_arena + resp_gpa + 34 * 8 + 4, 4);
        check(key == 37 && value == 1009,
              "device_info_tlv: pair index 34 is key=37 value=1009 (reims-vgpu real value, "
              "was 0x10005 under the old libapplegfx-vulkan-sourced table)");

        /* 39 real pairs + sentinel = 40 pairs; sentinel is pair index 39. */
        memcpy(&key,   g_arena + resp_gpa + 39 * 8, 4);
        memcpy(&value, g_arena + resp_gpa + 39 * 8 + 4, 4);
        check(key == 0x00 && value == 0x00,
              "device_info_tlv: pair 39 is the end-of-stream sentinel");
    }

    /* === Log-only opcodes: real bytes exercise the generic u32-fields and
     * EXEC_INDIRECT2 handlers without crashing, and the ring fully drains -
     * no field-level oracle beyond that without exposing decoder internals
     * these opcodes don't otherwise touch. === */
    printf("\n--- child ch=4: DELETE_OBJECT/DELETE_IOSURFACE_BACKING2/SYNCHRONIZE_RESOURCES/"
           "EXEC_INDIRECT2 real bytes (Phase B) ---\n");
    {
        static const uint8_t delete_object[8] = { 0x01, 0, 0, 0,  0x08, 0, 0, 0 }; /* real: ch=2, stamp=1 */
        static const uint8_t delete_iosurface[8] = { 0x01, 0, 0, 0,  0, 0, 0, 0 }; /* real: ch=2, stamp=6 */
        static const uint8_t sync_resources[12] = { 0, 0, 0, 0,  0x01, 0, 0, 0,  0x07, 0, 0, 0 }; /* real: ch=4 */
        /* real: ch=1, first 64 of 124 payload bytes (header field1=4 is the real
         * record_count for this payload, confirmed 2026-07-31 - see decode.h's
         * EXEC_INDIRECT2 comment). Records 0/1/2's ids (3/4/5) are real; record 3
         * and the 16-byte trailer fall past the 64-byte dump cap and are zero-padded
         * here, not real data - record_ids=[3,4,5,0] in the check output reflects that. */
        static const uint8_t exec_indirect2[124] = {
            0x01, 0, 0, 0,  0x04, 0, 0, 0,  0x01, 0, 0, 0,  0x03, 0, 0, 0,
            0x00, 0x01, 0, 0,  0, 0, 0, 0,  0, 0, 0, 0,  0, 0, 0, 0, /* record0: id=3, +0x100 */
            0, 0, 0, 0,  0x04, 0, 0, 0,  0x00, 0x01, 0, 0,  0, 0, 0, 0, /* record1: id=4, +0x100 */
            0, 0, 0, 0,  0, 0, 0, 0,  0, 0, 0, 0,  0x05, 0, 0, 0 /* record2's id=5 - last 4
                                        * bytes visible before the 64-byte dump cap */
        };
        /* real: ch=1, a fully-captured-within-cap 76-byte payload (record_count=2,
         * both records' id+field1 genuinely real, only the 16-byte trailer past
         * offset 60 is zero-padded/unconfirmed) - see gb_pvg_proto.md's "Phase B,
         * EXEC_INDIRECT2 framing resolved" section. */
        static const uint8_t exec_indirect2_short[76] = {
            /* header: [1,2,1] */
            0x01, 0, 0, 0, 0x02, 0, 0, 0, 0x01, 0, 0, 0,
            /* record0 (offset 12-35): id=15, field1=0x100, 16-byte zero tail */
            0x0f, 0, 0, 0, 0, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            /* record1 (offset 36-59): id=10, field1=0x100, 16-byte zero tail */
            0x0a, 0, 0, 0, 0, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            /* trailer (offset 60-75), unconfirmed, zero-padded */
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
        };
        /* real: ch=1, record_count=4, ids=[3,4,5,6] - real trailer this time too:
         * cmd_buf_addr=0x118000 (a real, independently-confirmed MAP_MEMORY2
         * address from the same boot), cmd_buf_length=736 - see gb_pvg_proto.md's
         * "EXEC_INDIRECT2 trailer decoded" section. Records' field1=0x100 and
         * zero-tails follow the same confirmed pattern as the other real samples;
         * ids are real, from the archived trace. */
        static const uint8_t exec_indirect2_trailer[124] = {
            0x01, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
            0x03, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x04, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x05, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x06, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x80, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0xe0, 0x02, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00,
        };
        const uint32_t chan4 = 4;
        const uint64_t desc4_gpa = GPA(3, GPVG_CHANNEL_BLOCK_BASE
                                            + (uint64_t)(chan4 - 1) * GPVG_CHANNEL_BLOCK_STRIDE);
        uint32_t off = 0, write_ptr;

        v32 = 11; memcpy(g_arena + desc4_gpa + 0x10, &v32, 4);  /* ring_pfn -> PFN11 (PFN-array) */
        v32 = 12; memcpy(g_arena + GPA(11, 0), &v32, 4);         /* PFN-array entry[0] -> PFN12 */

        write_pkt_header(GPA(12, off), GPVG_CHILD_OP_DELETE_OBJECT, 0, 20, 1);
        write_payload(GPA(12, off), delete_object, sizeof(delete_object));
        off += 20;
        write_pkt_header(GPA(12, off), GPVG_CHILD_OP_DELETE_IOSURFACE_BACKING2, 0, 20, 2);
        write_payload(GPA(12, off), delete_iosurface, sizeof(delete_iosurface));
        off += 20;
        write_pkt_header(GPA(12, off), GPVG_CHILD_OP_SYNCHRONIZE_RESOURCES, 0, 24, 3);
        write_payload(GPA(12, off), sync_resources, sizeof(sync_resources));
        off += 24;
        write_pkt_header(GPA(12, off), GPVG_CHILD_OP_EXEC_INDIRECT2, 0, 136, 4);
        write_payload(GPA(12, off), exec_indirect2, sizeof(exec_indirect2));
        off += 136;
        write_pkt_header(GPA(12, off), GPVG_CHILD_OP_EXEC_INDIRECT2, 0, 88, 5);
        write_payload(GPA(12, off), exec_indirect2_short, sizeof(exec_indirect2_short));
        off += 88;
        write_pkt_header(GPA(12, off), GPVG_CHILD_OP_EXEC_INDIRECT2, 0, 136, 6);
        write_payload(GPA(12, off), exec_indirect2_trailer, sizeof(exec_indirect2_trailer));
        off += 136;
        write_ptr = off;

        memcpy(g_arena + desc4_gpa + 0x00, &write_ptr, 4);
        v32 = 0; memcpy(g_arena + desc4_gpa + 0x04, &v32, 4);

        gbpvg_decode_kick_child(&s, chan4);

        sim_mem_read(NULL, desc4_gpa + 0x04, &v32, 4);
        check(v32 == write_ptr,
              "child ch=4: ring fully drains across DELETE_OBJECT/DELETE_IOSURFACE_BACKING2/"
              "SYNCHRONIZE_RESOURCES/EXEC_INDIRECT2 real bytes, no desync");
    }

    /* === Root ring: SET_OBJECT_LIST/DELETE_TASK real bytes, appended after
     * the existing DEFINE_TASK2 packet on the same ring. === */
    printf("\n--- root ch=0: SET_OBJECT_LIST/DELETE_TASK/DEFINE_FIFO/DEVICE_INFO_TAHOE real bytes (Phase B) ---\n");
    {
        static const uint8_t set_object_list[12] = { /* real: ch=0, stamp=17 */
            0x01, 0, 0, 0,  0x01, 0, 0, 0,  0x00, 0x00, 0x10, 0
        };
        static const uint8_t delete_task[4] = { 0x01, 0, 0, 0 }; /* real: ch=0, stamp=18 */
        static const uint8_t define_fifo[4] = { 0x01, 0, 0, 0 }; /* real: golden-init, fifo_id=1 */
        static const uint8_t device_info_tahoe[12] = { /* real: golden-init, stamp=7 */
            0x2d, 0, 0, 0,  0x00, 0x02, 0, 0,  0x33, 0x6d, 0x01, 0x00
        };
        uint32_t off = s.fifo_read; /* continue right after the earlier DEFINE_TASK2 packet */

        write_pkt_header(GPA(2, off), GPVG_ROOT_OP_SET_OBJECT_LIST, 0, 24, 2);
        write_payload(GPA(2, off), set_object_list, sizeof(set_object_list));
        off += 24;
        write_pkt_header(GPA(2, off), GPVG_ROOT_OP_DELETE_TASK, 0, 16, 3);
        write_payload(GPA(2, off), delete_task, sizeof(delete_task));
        off += 16;
        write_pkt_header(GPA(2, off), GPVG_ROOT_OP_DEFINE_FIFO, 0, 16, 4);
        write_payload(GPA(2, off), define_fifo, sizeof(define_fifo));
        off += 16;
        write_pkt_header(GPA(2, off), GPVG_ROOT_OP_DEVICE_INFO_TAHOE, 0, 24, 5);
        write_payload(GPA(2, off), device_info_tahoe, sizeof(device_info_tahoe));
        off += 24;
        s.fifo_written = off;

        gbpvg_decode_kick_root(&s);

        check(s.fifo_read == off, "root ring: consumer offset advances past all four new packets");
    }

    /* === PRESENT_FRAME/DISPLAY_SWAP: real single-sample bytes (Phase B) ===
     * Both fields are logged (fields=[...]) purely for visibility - one
     * sample each can't distinguish constant from varying, so this is a
     * no-crash/no-desync smoke test, not a field-value assertion. */
    printf("\n--- child ch=3: PRESENT_FRAME/DISPLAY_SWAP real bytes (Phase B) ---\n");
    {
        static const uint8_t present_frame[16] = { /* real: ch=2, first-ever PRESENT_FRAME sample */
            0x01, 0, 0, 0,  0xeb, 0x03, 0, 0,  0x0c, 0, 0, 0,  0x0a, 0, 0, 0
        };
        static const uint8_t display_swap[25] = { /* real: ch=2, the boot's only DISPLAY_SWAP */
            0x02, 0, 0, 0,  0x01, 0, 0, 0,  0x09, 0, 0, 0,  0x25, 0, 0, 0,
            0x14, 0, 0, 0,  0x03, 0, 0, 0,  0x01
        };
        const uint32_t chan3 = 3;
        const uint64_t desc3_gpa = GPA(3, GPVG_CHANNEL_BLOCK_BASE
                                            + (uint64_t)(chan3 - 1) * GPVG_CHANNEL_BLOCK_STRIDE);
        uint32_t off = 0, write_ptr;

        v32 = 13; memcpy(g_arena + desc3_gpa + 0x10, &v32, 4);  /* ring_pfn -> PFN13 (PFN-array) */
        v32 = 14; memcpy(g_arena + GPA(13, 0), &v32, 4);         /* PFN-array entry[0] -> PFN14 */

        write_pkt_header(GPA(14, off), GPVG_CHILD_OP_DISPLAY_SWAP, 0, 28, 1);
        write_payload(GPA(14, off), present_frame, sizeof(present_frame));
        off += 28;
        write_pkt_header(GPA(14, off), GPVG_CHILD_OP_DISPLAY_SWAP, 0, 37, 2);
        write_payload(GPA(14, off), display_swap, sizeof(display_swap));
        off += 37;
        write_ptr = off;

        memcpy(g_arena + desc3_gpa + 0x00, &write_ptr, 4);
        v32 = 0; memcpy(g_arena + desc3_gpa + 0x04, &v32, 4);

        gbpvg_decode_kick_child(&s, chan3);

        sim_mem_read(NULL, desc3_gpa + 0x04, &v32, 4);
        check(v32 == write_ptr,
              "child ch=3: ring fully drains across PRESENT_FRAME/DISPLAY_SWAP real bytes, no desync");
        check(g_present_frame_calls == 2,
              "present_frame callback fires once per PRESENT_FRAME/DISPLAY_SWAP event (rendering "
              "backend Stage 1 hook)");
    }

    /* === write_ptr overshoot regression (2026-07-31) ===
     * Reproduces the real boot's ring-desync signature: write_ptr read
     * raw from the descriptor as GBPVG_RING_PAGE_BYTES+4 (a real observed
     * value), consumer already sitting at the equivalent wrapped position
     * (4). Before the fix, gbpvg_decode_kick_child() passed write_ptr to
     * process_ring() unwrapped, so 0x4 != 0x1004 never resolved and the
     * loop tried to read a nonexistent packet, hitting the "implausible
     * total_size" bounds check on garbage. After the fix (write_ptr %
     * GBPVG_RING_PAGE_BYTES at the read site), the loop correctly sees
     * "nothing to drain" and read_ptr stays untouched. */
    printf("\n--- child ch=6: write_ptr overshoot (Phase B, ring-desync fix) ---\n");
    {
        const uint32_t chan6 = 6;
        const uint64_t desc6_gpa = GPA(3, GPVG_CHANNEL_BLOCK_BASE
                                            + (uint64_t)(chan6 - 1) * GPVG_CHANNEL_BLOCK_STRIDE);
        uint32_t write_ptr_raw = GBPVG_RING_PAGE_BYTES + 4; /* real observed value: 0x1004 */
        uint32_t read_ptr = 4;

        v32 = 15; memcpy(g_arena + desc6_gpa + 0x10, &v32, 4);  /* ring_pfn -> PFN15 (PFN-array) */
        v32 = 3;  memcpy(g_arena + GPA(15, 0), &v32, 4);         /* PFN-array entry[0] -> PFN3 (any mapped page) */
        memcpy(g_arena + desc6_gpa + 0x00, &write_ptr_raw, 4);
        memcpy(g_arena + desc6_gpa + 0x04, &read_ptr, 4);

        gbpvg_decode_kick_child(&s, chan6);

        sim_mem_read(NULL, desc6_gpa + 0x04, &v32, 4);
        check(v32 == read_ptr,
              "child ch=6: write_ptr=0x1004 (raw) correctly wraps to match read_ptr=0x4 - "
              "zero packets drained, no garbage misread");
    }

    /* === write_ptr overshoot, positive case: real data actually drains
     * correctly across a wrap boundary, not just the "nothing new" case
     * above. Same channel/descriptor, a fresh data page (PFN7, unused
     * elsewhere in this file) with one real 16-byte DELETE_TASK packet at
     * the wrapped offset. write_ptr_raw is one full page + 20 (past the
     * packet's end); read_ptr starts at 4 (the packet's start). === */
    printf("\n--- child ch=6: write_ptr overshoot, real packet drains correctly ---\n");
    {
        static const uint8_t delete_task2[4] = { 0x02, 0, 0, 0 };
        const uint32_t chan6 = 6;
        const uint64_t desc6_gpa = GPA(3, GPVG_CHANNEL_BLOCK_BASE
                                            + (uint64_t)(chan6 - 1) * GPVG_CHANNEL_BLOCK_STRIDE);
        uint32_t write_ptr_raw = GBPVG_RING_PAGE_BYTES + 20; /* one lap + 20 */
        uint32_t read_ptr = 4;

        v32 = 7; memcpy(g_arena + GPA(15, 0), &v32, 4); /* PFN-array entry[0] -> PFN7 (fresh data page) */
        write_pkt_header(GPA(7, 4), GPVG_CHILD_OP_DELETE_TASK, 0, 16, 9);
        write_payload(GPA(7, 4), delete_task2, sizeof(delete_task2));
        memcpy(g_arena + desc6_gpa + 0x00, &write_ptr_raw, 4);
        memcpy(g_arena + desc6_gpa + 0x04, &read_ptr, 4);

        gbpvg_decode_kick_child(&s, chan6);

        sim_mem_read(NULL, desc6_gpa + 0x04, &v32, 4);
        check(v32 == 20,
              "child ch=6: real packet across the wrap boundary drains correctly "
              "(read_ptr advances 4 -> 20, not stuck or misread)");
    }

    /* === Segment header parser + double-field scanner, real bytes
     * (2026-08-01, no-boot development window) ===
     * Verbatim transcription of the BREAKTHROUGH section's own real
     * captured cmd_buf_bytes (gb_pvg_proto.md) - the only real, non-zero
     * EXEC_INDIRECT2 command-buffer content this project has ever
     * captured. Two levels: (1) a direct unit test of the new parser/
     * scanner against the raw bytes; (2) a full pipeline test - a real
     * single-level task page-table translates a task-virtual address into
     * a GPA holding these same bytes, via a real EXEC_INDIRECT2 packet,
     * confirming s->last_real_segment_header gets populated end-to-end,
     * not just by the unit-level call. */
    printf("\n--- segment header parser + double scanner, real BREAKTHROUGH bytes ---\n");
    {
        static const uint8_t real_bytes[60] = {
            0xe0, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x1a, 0x00, 0x00, 0x00, 0x50, 0x02, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0xf0, 0x3f, 0x00, 0x00, 0x00, 0x00,
            0x10, 0x00, 0x00, 0x00,
        };
        struct gbpvg_decode_segment_header seg;
        struct gbpvg_double_candidate doubles[8];
        uint32_t n_doubles;
        bool found_one;
        uint32_t di;

        /* --- unit test: parser + scanner directly on the real bytes --- */
        gbpvg_decode_parse_segment_header(real_bytes, sizeof(real_bytes), &seg);
        check(seg.valid && seg.segment_size == 0x2e0 && seg.encoder_type == 0 &&
              seg.reuse_flag == 0 && seg.keep_flag == 0 && seg.inner_opcode == 0x1a &&
              seg.inner_total_length == 0x250,
              "segment_header: real BREAKTHROUGH bytes parse to segment_size=0x2e0 "
              "encoder_type=0 inner_opcode=0x1a (RenderDescribeRenderPass) "
              "inner_total_length=0x250 - exact match to gb_pvg_proto.md's own decode");

        n_doubles = gbpvg_decode_scan_double_candidates(real_bytes, sizeof(real_bytes),
                                                          doubles,
                                                          sizeof(doubles) / sizeof(doubles[0]));
        found_one = false;
        for (di = 0; di < n_doubles; di++) {
            if (doubles[di].offset == 0x2c && fabs(doubles[di].value - 1.0) < 1e-9) {
                found_one = true;
            }
        }
        check(found_one,
              "double_scanner: finds the real double==1.0 at offset 0x2c in the "
              "BREAKTHROUGH bytes (gb_pvg_proto.md's own prose says '+0x2d' - direct "
              "byte arithmetic here says 0x2c; the scanner is now the source of truth "
              "for this offset, not manual transcription)");

        /* float32 scan on the same bytes: offset 0x30 is the double's own
         * high 4 bytes (0x2c+4) reinterpreted as float32 - 0x3ff00000 as
         * float32 bits is 1.875, a real, correct computation, but expected
         * overlap with the double already found above, not independent
         * new evidence. Asserting it anyway locks in the scanner's own
         * correctness (right offset, right value) even though this
         * specific real sample doesn't yet demonstrate an independent
         * float32-only field. */
        {
            struct gbpvg_float_candidate flts[8];
            uint32_t n_flts, fi;
            bool found_f32 = false;

            n_flts = gbpvg_decode_scan_float32_candidates(real_bytes, sizeof(real_bytes),
                                                             flts, sizeof(flts) / sizeof(flts[0]));
            for (fi = 0; fi < n_flts; fi++) {
                if (flts[fi].offset == 0x30 && fabsf(flts[fi].value - 1.875f) < 1e-6f) {
                    found_f32 = true;
                }
            }
            check(found_f32,
                  "float32_scanner: finds 1.875 at offset 0x30 (the double's own high "
                  "4 bytes reread as float32 - a correctness check of the scanner "
                  "itself, not a claim of independent new field content)");
        }

        /* Third scanner: unlike the double/float32 hits above, offset 0x24
         * is NOT overlap with any already-found candidate - a genuinely
         * new, independent isolated-small-value hit on this real sample
         * (value=2, zero-padded both sides), plausibly the same class of
         * field libapplegfx-vulkan's own comment names (view_count/
         * color_fmt-style small enums/counts next to the misread double). */
        {
            struct gbpvg_small_int_candidate ints[8];
            uint32_t n_ints, ii;
            bool found_0x24 = false;

            n_ints = gbpvg_decode_scan_small_int_candidates(real_bytes, sizeof(real_bytes),
                                                                ints, sizeof(ints) / sizeof(ints[0]));
            for (ii = 0; ii < n_ints; ii++) {
                if (ints[ii].offset == 0x24 && ints[ii].value == 2) {
                    found_0x24 = true;
                }
            }
            check(found_0x24,
                  "small_int_scanner: finds an isolated value=2 at offset 0x24 - a "
                  "genuinely new candidate, not overlap with the double/float32 hits "
                  "above (offsets 0x2c/0x30), plausibly a view_count/color_fmt-style "
                  "field per libapplegfx-vulkan's own comment on this opcode");
        }

        /* Render-pass depth-attachment HYPOTHESIS (2026-08-01) - see struct
         * gbpvg_decode_render_pass_depth_hypothesis's own comment for the
         * full reasoning. Confirms the parser extracts exactly the values
         * this doc's own byte-level analysis found: texture_ref=0,
         * resolve_texture_ref=0 (no depth texture bound yet - consistent,
         * not noise), load_action=2 (MTLLoadActionClear, a real meaningful
         * enum), store_action=0, and clear_depth=1.0 (the SAME double the
         * scanner already found at offset 0x2c, now with a specific,
         * internally-consistent field identity - load_action=Clear
         * immediately followed by clear_depth=1.0 is exactly the shape a
         * real "clear the depth buffer to far plane" setup takes). */
        {
            struct gbpvg_decode_render_pass_depth_hypothesis rp;

            gbpvg_decode_parse_render_pass_depth_hypothesis(real_bytes, sizeof(real_bytes), &rp);
            check(rp.valid && rp.texture_ref == 0 && rp.resolve_texture_ref == 0 &&
                  rp.load_action == 2 && rp.store_action == 0 &&
                  fabs(rp.clear_depth - 1.0) < 1e-9,
                  "render_pass_depth_hypothesis: real BREAKTHROUGH bytes parse to "
                  "texture_ref=0 resolve_texture_ref=0 load_action=2 (Clear) "
                  "store_action=0 clear_depth=1.0 - internally consistent with a real "
                  "MTLRenderPassDepthAttachmentDescriptor clear setup, per libapplegfx-"
                  "vulkan's own disassembly-derived field layout at segment offset +0x10");
        }

        /* Structure-only fixture for color attachment 0 (2026-08-01) - NOT
         * real bytes, this project has none reaching this far yet (the
         * real BREAKTHROUGH sample is 60 bytes; this parser needs 152).
         * Synthetic bytes, computed and self-verified with a Python
         * script before transcribing (same discipline as every other
         * hand-built fixture in this file), asserting the parser's own
         * offset arithmetic is correct - not a claim about real guest
         * content, which doesn't exist for this opcode yet. */
        {
            static const uint8_t color0_synthetic[0x98] = {
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2a, 0x00, 0x00, 0x00,
                0x63, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf0, 0x3f, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0xe0, 0x3f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xd0, 0x3f,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf0, 0x3f,
            };
            struct gbpvg_decode_render_pass_color0_hypothesis c0;

            gbpvg_decode_parse_render_pass_color0_hypothesis(color0_synthetic,
                                                                 sizeof(color0_synthetic), &c0);
            check(c0.valid && c0.texture_ref == 42 && c0.resolve_texture_ref == 99 &&
                  c0.load_action == 2 && c0.store_action == 1 &&
                  fabs(c0.clear_color[0] - 1.0) < 1e-9 && fabs(c0.clear_color[1] - 0.5) < 1e-9 &&
                  fabs(c0.clear_color[2] - 0.25) < 1e-9 && fabs(c0.clear_color[3] - 1.0) < 1e-9,
                  "render_pass_color0_hypothesis: synthetic bytes (NOT real - this project "
                  "has no real capture reaching this far yet) parse correctly per "
                  "libapplegfx-vulkan's own documented color-attachment-0 byte layout - "
                  "confirms the parser's offset arithmetic, not any real guest content");

            gbpvg_decode_parse_render_pass_color0_hypothesis(real_bytes, sizeof(real_bytes), &c0);
            check(!c0.valid,
                  "render_pass_color0_hypothesis: the real 60-byte BREAKTHROUGH sample "
                  "correctly fails closed (too short to reach color attachment 0), not "
                  "misread as if it were");
        }

        /* --- full pipeline test: real task-translate -> real EXEC_INDIRECT2
         * -> s->last_real_segment_header populated end-to-end --- */
        {
            const uint32_t task_id = 9;         /* unused by any earlier fixture */
            const uint32_t root_pfn = 19;       /* header page: [u32 l1_pfn][u32 levels] */
            const uint32_t leaf_pfn = 20;       /* levels=1: root's l1_pfn IS the leaf page */
            const uint32_t data_pfn = 21;       /* real data page, holds real_bytes verbatim */
            const uint32_t ring_pfnarr_pfn = 22;
            const uint32_t ring_data_pfn = 23;
            const uint64_t dev_addr = 0x0;      /* page_idx=0, in-page offset=0 */
            const uint32_t chan1 = 1;           /* unused by any earlier fixture */
            const uint64_t desc1_gpa = GPA(3, GPVG_CHANNEL_BLOCK_BASE
                                                + (uint64_t)(chan1 - 1) * GPVG_CHANNEL_BLOCK_STRIDE);
            uint8_t payload[28];
            uint32_t f0 = task_id, f1 = 0, f2 = 1;
            uint64_t cmd_buf_addr = dev_addr, cmd_buf_length = sizeof(real_bytes);
            uint32_t total_size;

            v32 = leaf_pfn; memcpy(g_arena + GPA(root_pfn, 0), &v32, 4);
            v32 = 1;         memcpy(g_arena + GPA(root_pfn, 4), &v32, 4);
            v32 = data_pfn;  memcpy(g_arena + GPA(leaf_pfn, 0), &v32, 4);
            memcpy(g_arena + GPA(data_pfn, 0), real_bytes, sizeof(real_bytes));
            gbpvg_decode_learn_task_root(&s, false, chan1, task_id, root_pfn);

            memcpy(payload + 0, &f0, 4);
            memcpy(payload + 4, &f1, 4);
            memcpy(payload + 8, &f2, 4);
            memcpy(payload + 12, &cmd_buf_addr, 8);
            memcpy(payload + 20, &cmd_buf_length, 8);

            v32 = ring_pfnarr_pfn; memcpy(g_arena + desc1_gpa + 0x10, &v32, 4);
            v32 = ring_data_pfn;   memcpy(g_arena + GPA(ring_pfnarr_pfn, 0), &v32, 4);

            total_size = (uint32_t)(sizeof(struct gpvg_pkt_header) + sizeof(payload));
            write_pkt_header(GPA(ring_data_pfn, 0), GPVG_CHILD_OP_EXEC_INDIRECT2, 0,
                              total_size, 1);
            write_payload(GPA(ring_data_pfn, 0), payload, sizeof(payload));

            memcpy(g_arena + desc1_gpa + 0x00, &total_size, 4);
            v32 = 0; memcpy(g_arena + desc1_gpa + 0x04, &v32, 4);

            gbpvg_decode_kick_child(&s, chan1);

            check(s.last_real_cmdbuf_valid && s.last_real_segment_header.valid &&
                  s.last_real_segment_header.inner_opcode == 0x1a,
                  "pipeline: real task-translate -> EXEC_INDIRECT2 -> "
                  "last_real_segment_header populated end-to-end, inner_opcode=0x1a");

            check(s.last_real_double_candidate_valid &&
                  fabs(s.last_real_double_candidate_value - 1.0) < 1e-9,
                  "pipeline: last_real_double_candidate also populated end-to-end, "
                  "value=1.0 (the same real double found by the unit test above)");
        }
    }

    /* === Segment header parser: length-boundary fixed cases (2026-08-01) ===
     * Synthetic (not real-captured) bytes, hand-computed and self-checked
     * below before asserting - same discipline as this file's own
     * task_translate fixture for boundary/failure-mode coverage that a
     * real capture won't reliably exercise on its own. Confirms the 12/16
     * byte length gates (struct gbpvg_decode_segment_header's own comment)
     * fail closed exactly at the boundary, not off by one either way. */
    printf("\n--- segment header parser: length-boundary cases ---\n");
    {
        /* segment_size=0x12345678 encoder_type=5 reuse=1 keep=1 pad=0
         * inner_opcode=0x41 inner_total_length=0xaabbccdd */
        static const uint8_t full[16] = {
            0x78, 0x56, 0x34, 0x12, 0x05, 0x01, 0x01, 0x00,
            0x41, 0x00, 0x00, 0x00, 0xdd, 0xcc, 0xbb, 0xaa,
        };
        struct gbpvg_decode_segment_header seg;

        gbpvg_decode_parse_segment_header(full, 0, &seg);
        check(!seg.valid, "segment_header: len=0 fails closed");

        gbpvg_decode_parse_segment_header(full, 11, &seg);
        check(!seg.valid, "segment_header: len=11 (one short of the 12-byte minimum) fails closed");

        gbpvg_decode_parse_segment_header(full, 12, &seg);
        check(seg.valid && seg.segment_size == 0x12345678 && seg.encoder_type == 5 &&
              seg.reuse_flag == 1 && seg.keep_flag == 1 && seg.inner_opcode == 0x41 &&
              seg.inner_total_length == 0,
              "segment_header: len=12 parses the outer header but leaves "
              "inner_total_length at 0 (that field needs bytes 12-15, not present yet)");

        gbpvg_decode_parse_segment_header(full, 16, &seg);
        check(seg.valid && seg.segment_size == 0x12345678 && seg.encoder_type == 5 &&
              seg.reuse_flag == 1 && seg.keep_flag == 1 && seg.inner_opcode == 0x41 &&
              seg.inner_total_length == 0xaabbccdd,
              "segment_header: len=16 parses every field, including inner_total_length");
    }

    /* === Inner-opcode name lookup by encoder_type (2026-08-01) ===
     * Unit test of gbpvg_decode_lookup_inner_opcode_name()'s dispatch-by-
     * encoder_type logic (the three gbpvg_decode_inner_opcode_names_*
     * tables above) - locks in which table each encoder_type range hits
     * before any boot exercises encoder_type values 1/2/other-than-0 for
     * the first time (this project has only ever directly observed 0). */
    printf("\n--- inner-opcode name lookup by encoder_type ---\n");
    {
        const char *name;

        name = gbpvg_decode_lookup_inner_opcode_name(0, 0x1a);
        check(strcmp(name, "RenderDescribeRenderPass") == 0,
              "inner_opcode_name: encoder_type=0 (Compute, this project's only "
              "real observation), opcode 0x1a -> RenderDescribeRenderPass");

        name = gbpvg_decode_lookup_inner_opcode_name(1, 0x1a);
        check(strcmp(name, "RenderDescribeRenderPass") == 0,
              "inner_opcode_name: encoder_type=1 shares the Compute table with 0 "
              "(the reference's own '0/1 = Compute' range)");

        name = gbpvg_decode_lookup_inner_opcode_name(2, 0x82);
        check(strcmp(name, "SetViewport") == 0,
              "inner_opcode_name: encoder_type=2 (Render, not yet observed by this "
              "project) uses the separate, larger render table");

        name = gbpvg_decode_lookup_inner_opcode_name(4, 0x141);
        check(strcmp(name, "FillTextureWithColor") == 0,
              "inner_opcode_name: any other encoder_type falls through to the blit "
              "table (this project has no confirmed encoder_type<->blit mapping yet, "
              "only that it's a distinct namespace from compute/render)");

        name = gbpvg_decode_lookup_inner_opcode_name(0, 0xdead);
        check(strcmp(name, "UNKNOWN") == 0,
              "inner_opcode_name: an unrecognized opcode returns UNKNOWN, not a guess");
    }

    /* === Inner-opcode table self-consistency (2026-08-01) ===
     * The three name tables above were hand-transcribed (~120 entries
     * total) from libapplegfx-vulkan's own compute_inner_op_table/render
     * g_table/blit g_table - a real, realistic place for a fat-fingered
     * opcode number or a duplicate to slip in unnoticed, unlike the
     * handful of spot-checks in the block above. Loop every entry in each
     * table and confirm looking its own opcode back up returns its own
     * name - catches a wrong/duplicate opcode value (two entries mapping
     * to the same opcode, so a lookup returns the wrong one) or a typo'd
     * name systematically, not by sampling. One check per table, not per
     * entry, to keep the summary count meaningful - a single mismatch
     * anywhere fails the whole table's check and prints which table. */
    printf("\n--- inner-opcode table self-consistency (all ~120 entries) ---\n");
    {
        size_t i;
        bool ok;

        ok = true;
        for (i = 0; i < sizeof(gbpvg_decode_inner_opcode_names_compute)
                         / sizeof(gbpvg_decode_inner_opcode_names_compute[0]); i++) {
            const struct gbpvg_opcode_name_entry *e = &gbpvg_decode_inner_opcode_names_compute[i];
            if (strcmp(gbpvg_decode_lookup_inner_opcode_name(0, e->opcode), e->name) != 0) {
                printf("  MISMATCH: compute[%zu] opcode=0x%x expected '%s' got '%s'\n",
                       i, e->opcode, e->name, gbpvg_decode_lookup_inner_opcode_name(0, e->opcode));
                ok = false;
            }
        }
        check(ok, "inner_opcode_table: every compute-table entry round-trips through lookup correctly");

        ok = true;
        for (i = 0; i < sizeof(gbpvg_decode_inner_opcode_names_render)
                         / sizeof(gbpvg_decode_inner_opcode_names_render[0]); i++) {
            const struct gbpvg_opcode_name_entry *e = &gbpvg_decode_inner_opcode_names_render[i];
            if (strcmp(gbpvg_decode_lookup_inner_opcode_name(2, e->opcode), e->name) != 0) {
                printf("  MISMATCH: render[%zu] opcode=0x%x expected '%s' got '%s'\n",
                       i, e->opcode, e->name, gbpvg_decode_lookup_inner_opcode_name(2, e->opcode));
                ok = false;
            }
        }
        check(ok, "inner_opcode_table: every render-table entry round-trips through lookup correctly");

        ok = true;
        for (i = 0; i < sizeof(gbpvg_decode_inner_opcode_names_blit)
                         / sizeof(gbpvg_decode_inner_opcode_names_blit[0]); i++) {
            const struct gbpvg_opcode_name_entry *e = &gbpvg_decode_inner_opcode_names_blit[i];
            if (strcmp(gbpvg_decode_lookup_inner_opcode_name(4, e->opcode), e->name) != 0) {
                printf("  MISMATCH: blit[%zu] opcode=0x%x expected '%s' got '%s'\n",
                       i, e->opcode, e->name, gbpvg_decode_lookup_inner_opcode_name(4, e->opcode));
                ok = false;
            }
        }
        check(ok, "inner_opcode_table: every blit-table entry round-trips through lookup correctly");
    }

    /* === Regression: EXEC_INDIRECT2 record_ids buffer overflow, found by
     * this session's own code review, fixed before any real boot ever hit
     * it (2026-08-01) ===
     * The record_ids accumulation loop (`buf[192]` in
     * gbpvg_decode_handle_child_exec_indirect2()) originally had no bound
     * on its running `pos` offset - once enough guest-controlled record_id
     * values pushed `pos` past sizeof(buf), the next snprintf's
     * `sizeof(buf) - pos` (both size_t) underflowed to a huge value and
     * `buf + pos` formed a pointer past the array: a real stack buffer
     * overflow reachable from fully guest-controlled input (record_count
     * up to GBPVG_EXEC_INDIRECT2_MAX_RECORDS=32, each record_id an
     * arbitrary u32 up to 10 digits - 32 records can need up to 352 bytes
     * of formatted output against a 192-byte buffer). This fixture builds
     * the exact worst-case shape (32 records, every record_id=0xffffffff,
     * the longest possible decimal representation) and simply checks the
     * process survives and drains the ring correctly - under the original
     * bug this would corrupt the stack; under the fix it safely truncates
     * the record_ids= log field partway through. Not a check of exact
     * truncated content (that's an implementation detail of where
     * snprintf happens to cut off), just "doesn't overflow, ring still
     * drains cleanly." */
    printf("\n--- regression: EXEC_INDIRECT2 record_ids buffer overflow (found by review, no boot) ---\n");
    {
        const uint32_t chan7 = 7;
        const uint32_t record_count = 32;
        const uint32_t ring_pfnarr_pfn = 25;
        const uint32_t ring_data_pfn = 26;
        const uint64_t desc7_gpa = GPA(3, GPVG_CHANNEL_BLOCK_BASE
                                            + (uint64_t)(chan7 - 1) * GPVG_CHANNEL_BLOCK_STRIDE);
        uint8_t payload[12 + 32 * 24 + 16];
        uint32_t f0 = 15, f1 = record_count, f2 = 1;
        uint32_t rec_id = 0xffffffffu, rec_f1 = 0x100;
        uint64_t cmd_buf_addr = 0, cmd_buf_length = 0;
        uint32_t total_size;
        uint32_t ri;

        memcpy(payload + 0, &f0, 4);
        memcpy(payload + 4, &f1, 4);
        memcpy(payload + 8, &f2, 4);
        for (ri = 0; ri < record_count; ri++) {
            uint8_t *rec = payload + 12 + ri * 24;

            memcpy(rec + 0, &rec_id, 4);
            memcpy(rec + 4, &rec_f1, 4);
            memset(rec + 8, 0, 16);
        }
        memcpy(payload + 12 + record_count * 24, &cmd_buf_addr, 8);
        memcpy(payload + 12 + record_count * 24 + 8, &cmd_buf_length, 8);

        v32 = ring_pfnarr_pfn; memcpy(g_arena + desc7_gpa + 0x10, &v32, 4);
        v32 = ring_data_pfn;   memcpy(g_arena + GPA(ring_pfnarr_pfn, 0), &v32, 4);

        total_size = (uint32_t)(sizeof(struct gpvg_pkt_header) + sizeof(payload));
        write_pkt_header(GPA(ring_data_pfn, 0), GPVG_CHILD_OP_EXEC_INDIRECT2, 0, total_size, 1);
        write_payload(GPA(ring_data_pfn, 0), payload, sizeof(payload));

        memcpy(g_arena + desc7_gpa + 0x00, &total_size, 4);
        v32 = 0; memcpy(g_arena + desc7_gpa + 0x04, &v32, 4);

        gbpvg_decode_kick_child(&s, chan7);

        sim_mem_read(NULL, desc7_gpa + 0x04, &v32, 4);
        check(v32 == total_size,
              "record_ids_overflow: worst-case 32-record payload (every id=0xffffffff, "
              "352 bytes of formatted output against a 192-byte buffer) processes without "
              "corrupting the ring state - read_ptr advances the full packet length, "
              "process survives (would have corrupted the stack under the original bug)");
    }

    /* === ONLINE_ACK coverage + milestone tracking (2026-08-01) ===
     * Real coverage gap, found while adding the boot-milestone tracking
     * below: no fixture in this entire file had ever exercised
     * ONLINE_ACK, despite it being one of the earliest, most fundamental
     * opcodes in the whole protocol (Fix 5/7 in the BREAKTHROUGH section
     * are built around it). Fires GBPVG_ONLINE_ACK_OBSERVED_BASELINE (8)
     * real ONLINE_ACK packets on a fresh channel and checks: the existing
     * s->online_acked latch, the new s->online_ack_count counter, and
     * both new milestone flags (first-seen, baseline-reached) - each at
     * the right moment, not just "eventually true". */
    printf("\n--- ONLINE_ACK coverage + milestone tracking (prep for the 15:08 test boot) ---\n");
    {
        const uint32_t chan8 = 8;
        const uint32_t ring_pfnarr_pfn = 27;
        const uint32_t ring_data_pfn = 28;
        const uint64_t desc8_gpa = GPA(3, GPVG_CHANNEL_BLOCK_BASE
                                            + (uint64_t)(chan8 - 1) * GPVG_CHANNEL_BLOCK_STRIDE);
        uint32_t off = 0, write_ptr;
        uint32_t k;

        v32 = ring_pfnarr_pfn; memcpy(g_arena + desc8_gpa + 0x10, &v32, 4);
        v32 = ring_data_pfn;   memcpy(g_arena + GPA(ring_pfnarr_pfn, 0), &v32, 4);

        for (k = 0; k < GBPVG_ONLINE_ACK_OBSERVED_BASELINE - 1; k++) {
            write_pkt_header(GPA(ring_data_pfn, off), GPVG_CHILD_OP_ONLINE_ACK, 0, 12, k + 1);
            off += 12;
        }
        write_ptr = off;
        memcpy(g_arena + desc8_gpa + 0x00, &write_ptr, 4);
        v32 = 0; memcpy(g_arena + desc8_gpa + 0x04, &v32, 4);
        gbpvg_decode_kick_child(&s, chan8);

        check(s.online_acked && s.online_ack_count == GBPVG_ONLINE_ACK_OBSERVED_BASELINE - 1 &&
              s.milestone_online_ack_seen && !s.milestone_online_ack_baseline_seen,
              "online_ack: after baseline-1 real ONLINE_ACK packets, first-seen milestone "
              "fired but baseline-reached milestone correctly has not yet");

        write_pkt_header(GPA(ring_data_pfn, off), GPVG_CHILD_OP_ONLINE_ACK, 0, 12,
                          GBPVG_ONLINE_ACK_OBSERVED_BASELINE);
        off += 12;
        write_ptr = off;
        memcpy(g_arena + desc8_gpa + 0x00, &write_ptr, 4);
        gbpvg_decode_kick_child(&s, chan8);

        check(s.online_ack_count == GBPVG_ONLINE_ACK_OBSERVED_BASELINE &&
              s.milestone_online_ack_baseline_seen,
              "online_ack: the one packet that crosses the baseline correctly flips the "
              "baseline-reached milestone exactly then, not before or after");
    }

    printf("\n--- task submission summary (2026-08-01, automates the manual log archaeology "
           "behind gb_pvg_proto.md's \"3 of 4 registered tasks never submit anything\" finding) ---\n");
    {
        uint32_t silent_task = GBPVG_MAX_EXEC_TASKS - 1;
        uint32_t active_task = GBPVG_MAX_EXEC_TASKS - 2;

        /* Earlier tests in this file (e.g. the record_ids_overflow regression)
         * already drove real EXEC_INDIRECT2 traffic through task_id=15 on this
         * same shared `s` - reset both slots explicitly rather than assume a
         * pristine table, so this check is robust to test ordering. */
        memset(&s.exec_task_roots[silent_task], 0, sizeof(s.exec_task_roots[silent_task]));
        memset(&s.exec_task_roots[active_task], 0, sizeof(s.exec_task_roots[active_task]));

        gbpvg_decode_learn_task_root(&s, true, 0, silent_task, 0x999);
        gbpvg_decode_learn_task_root(&s, true, 0, active_task, 0x888);
        s.exec_task_roots[active_task].ever_submitted = true;

        check(s.exec_task_roots[silent_task].known && !s.exec_task_roots[silent_task].ever_submitted,
              "task_submission_summary: registered-but-silent task correctly flagged "
              "known && !ever_submitted");
        check(s.exec_task_roots[active_task].known && s.exec_task_roots[active_task].ever_submitted,
              "task_submission_summary: registered-and-submitted task correctly flagged "
              "known && ever_submitted");

        gbpvg_decode_log_task_submission_summary(&s);

        s.exec_task_roots[silent_task].ever_submitted = true;
        gbpvg_decode_log_task_submission_summary(&s);
        check(true,
              "task_submission_summary: fully-submitted table takes the silent (no-op) "
              "path without crashing");
    }

    /* The periodic gate itself (present_frame_count%60==1) got zero coverage from
     * fuzz_gbpvg.c - traced directly (2026-08-01): PRESENT_FRAME/DISPLAY_SWAP dispatch
     * is rare enough (~1.2% per iteration even after adding them to that fuzzer's
     * known_opcodes[] weighted list) that the fuzzer's own periodic full-state reset
     * (every 97 iterations, deliberate - see its own comment) wipes present_frame_count
     * long before it could ever climb to 61 by chance. Real coverage needs a
     * deterministic driver instead, same as ONLINE_ACK's baseline test above. */
    printf("\n--- task submission summary: periodic gate itself (2026-08-01) ---\n");
    {
        const uint32_t chan9 = 9;
        const uint32_t ring_pfnarr_pfn = 29;
        const uint32_t ring_data_pfn = 30;
        const uint64_t desc9_gpa = GPA(3, GPVG_CHANNEL_BLOCK_BASE
                                            + (uint64_t)(chan9 - 1) * GPVG_CHANNEL_BLOCK_STRIDE);
        uint32_t off = 0, write_ptr;
        uint32_t k;

        /* An earlier fixture in this file already dispatched a real PRESENT_FRAME
         * (GPA(14, ...) above), so present_frame_count isn't 0 here - reset it
         * explicitly rather than assume, same discipline as the task_id=15
         * collision fixed just above. */
        s.present_frame_count = 0;

        v32 = ring_pfnarr_pfn; memcpy(g_arena + desc9_gpa + 0x10, &v32, 4);
        v32 = ring_data_pfn;   memcpy(g_arena + GPA(ring_pfnarr_pfn, 0), &v32, 4);

        for (k = 0; k < 60; k++) {
            write_pkt_header(GPA(ring_data_pfn, off), GPVG_CHILD_OP_DISPLAY_SWAP, 0, 12, k + 1);
            off += 12;
        }
        write_ptr = off;
        memcpy(g_arena + desc9_gpa + 0x00, &write_ptr, 4);
        v32 = 0; memcpy(g_arena + desc9_gpa + 0x04, &v32, 4);
        gbpvg_decode_kick_child(&s, chan9);

        check(s.present_frame_count == 60,
              "task_submission_summary_gate: 60 real PRESENT_FRAME dispatches leave the "
              "counter at exactly 60, gate not yet due");

        write_pkt_header(GPA(ring_data_pfn, off), GPVG_CHILD_OP_DISPLAY_SWAP, 0, 12, 61);
        off += 12;
        write_ptr = off;
        memcpy(g_arena + desc9_gpa + 0x00, &write_ptr, 4);
        gbpvg_decode_kick_child(&s, chan9);

        check(s.present_frame_count == 61,
              "task_submission_summary_gate: the 61st real dispatch fires the periodic "
              "summary (present_frame_count%60==1) without crashing, counter correct");
    }

    /* === Object-list entry resolution (2026-08-01) ===
     * gbpvg_decode_resolve_object_entry() mirrors reims-vgpu's real, working
     * decode_list_object_entry()/lookup_list_entry(): a 12-byte entry
     * [type:u8|desc_len:u24][desc_gva:u64] at a *task-virtual* address
     * (object_list_pfn << 12) + ref*12, itself translated through the same
     * task's own radix tree used by EXEC_INDIRECT2's cmd_buf_addr. Builds a
     * correctly-formatted single-level tree by hand (same discipline as the
     * task_translate fixture above) and, unlike that fixture, actually
     * dereferences the final GPA - resolve_object_entry performs a real
     * mem_read there, so (unlike task_translate's own fixture) the data
     * page must be a real, in-bounds arena page. PFNs 31/32/33 are fresh -
     * outside every earlier fixture's PFN range in this file. */
    printf("\n--- object-list entry resolution (2026-08-01) ---\n");
    {
        const uint32_t task_id = 10;
        const uint32_t root_pfn = 31;  /* header page: [u32 l1_pfn][u32 levels] */
        const uint32_t leaf_pfn = 32;  /* levels=1: root_pfn's l1_pfn IS the leaf page */
        const uint32_t data_pfn = 33;  /* real, in-bounds - this IS dereferenced */
        const uint32_t object_list_pfn = 5;  /* task-virtual; page_idx=5, in-page offset=0 */
        struct gbpvg_decode_object_entry entry;
        bool ok;

        /* Isolate from any earlier fixture that may have touched these slots. */
        memset(&s.exec_task_roots[task_id], 0, sizeof(s.exec_task_roots[task_id]));

        v32 = leaf_pfn; memcpy(g_arena + GPA(root_pfn, 0), &v32, 4);  /* l1_pfn */
        v32 = 1;         memcpy(g_arena + GPA(root_pfn, 4), &v32, 4); /* levels */
        v32 = data_pfn;  memcpy(g_arena + GPA(leaf_pfn, 5 * 4), &v32, 4); /* leaf PTE, idx 5 */

        gbpvg_decode_learn_task_root(&s, true, 0, task_id, root_pfn);
        s.exec_task_roots[task_id].object_list_pfn = object_list_pfn;
        s.exec_task_roots[task_id].object_list_count = 0x100000; /* real capture's own constant */

        {
            uint32_t packed = 2u | (0x100u << 8); /* type=2 (TEXTURE), desc_len=0x100 */
            uint64_t desc_gva = 0xdeadbeef12345678ULL;
            memcpy(g_arena + GPA(data_pfn, 0), &packed, 4);
            memcpy(g_arena + GPA(data_pfn, 4), &desc_gva, 8);
        }

        ok = gbpvg_decode_resolve_object_entry(&s, task_id, 0, &entry);
        check(ok && entry.object_type == 2 && entry.descriptor_length == 0x100 &&
              entry.descriptor_gva == 0xdeadbeef12345678ULL,
              "resolve_object_entry: real entry (type/desc_len/desc_gva) decodes correctly "
              "through a task-virtual address and real radix-tree translation");

        /* ref=1 is NOT a useful "unmapped" probe: 12-byte entries pack many-
         * per-page, so ref=1's entry_gva (object_list_pfn<<12 + 12) still
         * falls on page_idx=5, the same leaf PTE ref=0 used - translation
         * correctly succeeds there too. The leaf table's page_idx=5 slot is
         * the only one populated; page_idx changes to 6 only once ref*12
         * crosses the 4096-byte page boundary, at ref=342
         * (5*4096 + 342*12 = 0x6008, page_idx=6) - that PTE is zero
         * (untouched arena), so this is the real "no PTE mapped" case. */
        ok = gbpvg_decode_resolve_object_entry(&s, task_id, 342, &entry);
        check(!ok, "resolve_object_entry: ref=342 (crosses into an unmapped leaf PTE) fails closed, not a guess");

        ok = gbpvg_decode_resolve_object_entry(&s, task_id, GBPVG_OBJECT_LIST_MAX_SAFE_REF, &entry);
        check(!ok,
              "resolve_object_entry: ref at the defensive cap is refused regardless of the "
              "guest-supplied object_list_count (object_list_pfn is still validly set here)");

        s.exec_task_roots[task_id].object_list_pfn = 0;
        ok = gbpvg_decode_resolve_object_entry(&s, task_id, 0, &entry);
        check(!ok, "resolve_object_entry: object_list_pfn=0 (no SET_OBJECT_LIST yet) fails closed");
    }

    /* === stamp waits (2026-10-07, reims-vgpu drain/mod.rs:1540-1650) === */
    printf("\n--- stamp waits: a packet holds until the awaited slot reaches its value ---\n");
    {
        struct gbpvg_decode_state *w = calloc(1, sizeof(*w));
        uint32_t rec[2] = { 7, 5 }, cell = 3, cons = 0;
        uint32_t n;

        w->ops = &sim_ops;
        w->fifo_base_page = 1;
        memset(g_arena + GPA(20, 0), 0, 64);
        write_pkt_header(GPA(20, 0), GPVG_CHILD_OP_NOP, 1, 20, 9);
        memcpy(g_arena + GPA(20, 12), rec, 8);
        memcpy(g_arena + GPA(1, 7 * 4), &cell, 4);

        n = gbpvg_decode_process_ring(w, GPA(20, 0), 20, &cons, false, 3);
        check(n == 0 && cons == 0, "stamp wait unmet (slot 7 = 3 < 5): packet not consumed");
        check((w->deferred_mask & (1ull << 3)) != 0, "stamp wait unmet: channel 3 recorded as deferred");

        cell = 5;
        memcpy(g_arena + GPA(1, 7 * 4), &cell, 4);
        n = gbpvg_decode_process_ring(w, GPA(20, 0), 20, &cons, false, 3);
        check(n == 1 && cons == 20, "stamp wait met (slot 7 = 5): packet consumed after the retry");

        cell = 0xfffffffeu;      /* wrapping compare: 0xfffffffe is 'before' 2 ... */
        rec[0] = 7; rec[1] = 2;
        memcpy(g_arena + GPA(20, 12), rec, 8);
        memcpy(g_arena + GPA(1, 7 * 4), &cell, 4);
        cons = 0;
        n = gbpvg_decode_process_ring(w, GPA(20, 0), 20, &cons, false, 3);
        check(n == 0, "stamp wait uses a signed wrapping compare (0xfffffffe < 2 holds)");
        gbpvg_exec_free(w);
        free(w);
    }
    /* === sampler state word (reims wire docs + real descriptors) === */
    printf("\n--- sampler state decode ---\n");
    {
        uint8_t d[28] = { 3, 0, 0, 0 };
        struct gbpvg_res_sampler sd;
        uint32_t st = 0xa2000005u;       /* real descriptor: normalized, linear/linear, linear mip, aniso 8 */

        memcpy(d + 12, &st, 4);
        check(gbpvg_res_decode_sampler(d, sizeof(d), &sd) && sd.normalized && sd.min_filter && sd.mag_filter &&
              sd.mip_filter == 2 && sd.aniso == 8, "sampler 0xa2000005: normalized, linear, mip linear, aniso 8");
        st = 0x04000000u;                /* normalizedCoordinates = NO (coord::pixel) */
        memcpy(d + 12, &st, 4);
        check(gbpvg_res_decode_sampler(d, sizeof(d), &sd) && !sd.normalized && sd.aniso == 1 && sd.mip_filter == 0,
              "sampler 0x04000000: unnormalized (pixel) coordinates");
        st = 0x84255500u;
        memcpy(d + 12, &st, 4);
        check(gbpvg_res_decode_sampler(d, sizeof(d), &sd) && sd.border == 2 && sd.addr_r == 5 && sd.addr_s == 5,
              "sampler 0x84255500: opaque-white border, clamp-to-border on r/s");
    }

    /* === 16-bit Input/Output widening (real translated shaders) === */
    printf("\n--- SPIR-V io16 widening ---\n");
    {
        static const char *const files[] = { "tests/data-local/spv/1a32a7a4d18a6dca.spv", "tests/data-local/spv/2036691eba252b8e.spv" };
        size_t k;

        for (k = 0; k < 2; k++) {
            FILE *f = fopen(files[k], "rb");
            uint32_t *in;
            long n;
            size_t ow = 0, ow2 = 0;
            uint32_t *out, *out2;

            if (!f) {
                printf("SKIP (local fixture absent): %s\n", files[k]);
                continue;
            }
            fseek(f, 0, SEEK_END);
            n = ftell(f);
            fseek(f, 0, SEEK_SET);
            in = malloc((size_t)n);
            if (fread(in, 1, (size_t)n, f) != (size_t)n) {
                n = 0;
            }
            fclose(f);
            out = gbpvg_spv_widen_io16(in, (size_t)n / 4, &ow);
            check(out && ow > (size_t)n / 4 && ow != SIZE_MAX, "io16 widening rewrites a shader with half I/O");
            out2 = out ? gbpvg_spv_widen_io16(out, ow, &ow2) : NULL;
            check(out && !out2 && ow2 == 0, "io16 widening is idempotent (second pass: nothing to do)");
            free(out);
            free(in);
        }
    }
    gbpvg_exec_free(&s);
    printf("\ngbpvg-replay: %d check(s), %d failure(s)\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
