/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * GB-VGPU v0 - shared wire protocol (QEMU device / host backend / guest driver)
 *
 * This header has THREE independent consumers that are never rebuilt
 * together: the guest kext (Apple-signed, x86 Tahoe), the QEMU device patch
 * (C, hw/display), and greenboost-vgpud (C, host userspace). It must stay
 * plain C89-ish struct/enum definitions with explicit fixed-width types and
 * explicit padding - no compiler-dependent layout, no pointers in on-wire
 * structs (offsets only). GBV_PROTO_VERSION bumps on any layout change;
 * never change a shipped opcode's struct in place - add a new opcode.
 *
 * Author  : Ferran Duarri
 * License : GPL v2 or later - see LICENSE
 */
#ifndef GB_VGPU_PROTO_H
#define GB_VGPU_PROTO_H

#ifdef __KERNEL__
# include <linux/types.h>
  typedef __u64 gbv_u64;
  typedef __u32 gbv_u32;
  typedef __u16 gbv_u16;
  typedef __u8  gbv_u8;
#else
# include <stdint.h>
  typedef uint64_t gbv_u64;
  typedef uint32_t gbv_u32;
  typedef uint16_t gbv_u16;
  typedef uint8_t  gbv_u8;
#endif

#define GBV_PROTO_VERSION 0u

/* ---------------------------------------------------------------------
 * PCI identity (see protocol/gb_vgpu_proto.md for the rationale)
 * ------------------------------------------------------------------- */
#define GBV_PCI_VENDOR_ID   0x1B36u   /* Red Hat / QEMU virtual devices pool */
#define GBV_PCI_DEVICE_ID   0x0001u   /* placeholder - allocate a real id before Phase 1 */
#define GBV_PCI_SUBSYS_NAME "GreenBoost Virtual GPU"

/* BAR0: MMIO register window (doorbell + config), 4 KiB.
 * BAR2: shared memory window (rings + fence page), backend-sized, memfd-backed. */
#define GBV_BAR0_SIZE            0x1000u
#define GBV_REG_DEVICE_ID        0x00u  /* RO  u32 - GBV_PCI_DEVICE_ID          */
#define GBV_REG_PROTO_VERSION    0x04u  /* RO  u32 - GBV_PROTO_VERSION          */
#define GBV_REG_BAR2_SIZE        0x08u  /* RO  u32 - bytes, valid after attach  */
#define GBV_REG_DOORBELL_CMD     0x10u  /* WO  u32 - write triggers command ring */
#define GBV_REG_DOORBELL_CTRL    0x14u  /* WO  u32 - write triggers control ring */
#define GBV_REG_IRQ_ENABLE       0x20u  /* RW  u32 - bit0: fence MSI-X armed    */
#define GBV_REG_IRQ_STATUS       0x24u  /* RW1C u32 - bit0: fence advanced      */
#define GBV_IRQ_STATUS_FENCE     0x1u   /* bit0 of GBV_REG_IRQ_{ENABLE,STATUS}  */

/* ---------------------------------------------------------------------
 * Shared memory layout (BAR2)
 *
 *   offset 0                         : struct gbv_ring_hdr  (command ring)
 *   offset ring_hdr.ring_bytes        : command ring slots (gbv_cmd[])
 *   offset ...                        : struct gbv_ring_hdr  (control ring)
 *   offset ...                        : control ring slots (gbv_cmd[])
 *   offset ...  (page aligned)        : struct gbv_fence_page
 *
 * Sizes below are v0 fixed constants, not negotiated at attach - both the
 * command and control ring total size (header + slot area) are baked in
 * here so the backend and the (Phase 0 stand-in for a) guest agree on
 * offsets without a discovery handshake. A real BAR0/BAR2 device would
 * expose these via GBV_REG_BAR2_SIZE instead; revisit before Phase 1.
 * ------------------------------------------------------------------- */
#define GBV_BAR2_CMD_RING_BYTES   (1u * 1024u * 1024u)  /* 1 MiB, incl. gbv_ring_hdr */
#define GBV_BAR2_CTRL_RING_BYTES  (64u * 1024u)         /* 64 KiB, incl. gbv_ring_hdr */
#define GBV_BAR2_CMD_RING_OFFSET  0u
#define GBV_BAR2_CTRL_RING_OFFSET (GBV_BAR2_CMD_RING_OFFSET + GBV_BAR2_CMD_RING_BYTES)
/* Fence page sits right after the control ring, rounded up to a 4K page so
 * it never shares a page with ring memory the producer is actively writing. */
#define GBV_BAR2_FENCE_PAGE_OFFSET \
	(((GBV_BAR2_CTRL_RING_OFFSET + GBV_BAR2_CTRL_RING_BYTES) + 0xFFFu) & ~0xFFFu)
/* PCI BARs must be power-of-2 sized (hardware address decoding is a simple
 * mask, not a comparator) - QEMU's pci_register_bar() asserts this. Rings +
 * fence page only add up to ~1.07 MiB; round the BAR itself up to a clean
 * 2 MiB window rather than computing "next power of 2" at the preprocessor
 * level. The ~1 MiB gap between GBV_BAR2_FENCE_PAGE_OFFSET+4K and here is
 * unmapped-but-reserved headroom for growing ring sizes later without
 * another BAR-size change (and thus another guest-driver compatibility
 * bump) - found the hard way when qemu/hw/display/gb-vgpu.c's first real
 * boot test hit `Assertion is_power_of_2(size) failed`. */
#define GBV_BAR2_TOTAL_BYTES (2u * 1024u * 1024u)

/* Compile-time guards, portable pre-C11: a negative array size is a hard
 * compile error everywhere this header is used (kernel, userspace, QEMU). */
typedef char gbv_bar2_fits_check[(GBV_BAR2_FENCE_PAGE_OFFSET + 0x1000u <= GBV_BAR2_TOTAL_BYTES) ? 1 : -1];
typedef char gbv_bar2_pow2_check[((GBV_BAR2_TOTAL_BYTES & (GBV_BAR2_TOTAL_BYTES - 1)) == 0) ? 1 : -1];

#define GBV_RING_MAGIC 0x31475642u /* "BVG1" little-endian */

/* Single-producer (guest) / single-consumer (backend) ring header.
 * head/tail are byte offsets into the slot area, wrapping at ring_bytes.
 * Guest writes head after publishing a command; backend writes tail after
 * consuming it. Both fields are written with a release store and read with
 * an acquire load on the guest side (kext) - x86 total-store-order makes
 * this a plain volatile access; still call it out so a future ARM guest
 * port doesn't skip the barrier. */
struct gbv_ring_hdr {
	gbv_u32 magic;       /* GBV_RING_MAGIC, checked by backend on attach */
	gbv_u32 ring_bytes;  /* size of the slot area following this header  */
	gbv_u32 head;        /* producer-owned: next write offset            */
	gbv_u32 tail;        /* consumer-owned: next read offset             */
	gbv_u32 dropped;     /* backend increments on ring-full drop (debug) */
	gbv_u32 _pad[3];
};

/* ---------------------------------------------------------------------
 * Command opcodes (v0). Keep this list closed until Phase 2 ships -
 * every addition is a protocol version bump.
 * ------------------------------------------------------------------- */
enum gbv_opcode {
	GBV_OP_DEVICE_CAPS   = 1,  /* -> gbv_cmd_device_caps   (control ring) */
	GBV_OP_CREATE_BUFFER = 2,  /* -> gbv_cmd_create_buffer                */
	GBV_OP_CREATE_IMAGE  = 3,  /* -> gbv_cmd_create_image                 */
	GBV_OP_UPLOAD        = 4,  /* -> gbv_cmd_upload                       */
	GBV_OP_DESTROY       = 5,  /* -> gbv_cmd_destroy                      */
	GBV_OP_CREATE_SHADER = 6,  /* -> gbv_cmd_create_shader (SPIR-V blob)  */
	GBV_OP_CREATE_PIPELINE = 7,/* -> gbv_cmd_create_pipeline              */
	GBV_OP_BEGIN_PASS    = 8,  /* -> gbv_cmd_begin_pass                   */
	GBV_OP_END_PASS      = 9,  /* (no payload)                            */
	GBV_OP_DRAW          = 10, /* -> gbv_cmd_draw                         */
	GBV_OP_DISPATCH      = 11, /* -> gbv_cmd_dispatch                     */
	GBV_OP_BLIT          = 12, /* -> gbv_cmd_blit                         */
	GBV_OP_PRESENT       = 13, /* -> gbv_cmd_present                      */
	GBV_OP_FENCE_WAIT    = 14, /* -> gbv_cmd_fence_wait (control ring)    */
};

/* Fixed-size envelope for every ring slot. `payload` is a flexible tail
 * within the slot area, `size` bytes long, laid out as the opcode's
 * gbv_cmd_* struct. Slots are packed back-to-back in the ring; a command
 * that would cross the ring wrap boundary is padded with a GBV_OP_* == 0
 * (no-op) slot first, so the backend never has to split a read. */
struct gbv_cmd_header {
	gbv_u32 opcode;      /* enum gbv_opcode                       */
	gbv_u32 size;        /* bytes of payload following this header */
	gbv_u64 resource_id; /* target/created resource handle          */
	gbv_u64 fence;       /* value written to the fence page on completion,
			      * 0 = fire-and-forget (no fence signal)   */
};

struct gbv_cmd_create_buffer {
	gbv_u64 size_bytes;
	gbv_u32 usage_flags; /* vertex/index/uniform/storage, see .md      */
	gbv_u32 _pad;
};

struct gbv_cmd_create_image {
	gbv_u32 width, height, depth;
	gbv_u32 format;      /* VkFormat-compatible enum, see .md          */
	gbv_u32 usage_flags;
	gbv_u32 mip_levels;
};

/* UPLOAD payload is a list of (guest_phys_offset, dst_offset, length)
 * ranges immediately following this struct; guest_phys_offset indexes into
 * the mem-table the backend received at attach (zero-copy from guest RAM). */
struct gbv_cmd_upload {
	gbv_u32 range_count;
	gbv_u32 _pad;
};

struct gbv_cmd_upload_range {
	gbv_u64 guest_phys_offset;
	gbv_u64 dst_offset;
	gbv_u64 length;
};

struct gbv_cmd_destroy {
	gbv_u8 _reserved; /* resource_id in the common header suffices */
};

/* Payload is the raw SPIR-V module, `spirv_bytes` long, following this hdr. */
struct gbv_cmd_create_shader {
	gbv_u32 spirv_bytes;
	gbv_u32 stage; /* VkShaderStageFlagBits-compatible bit */
};

struct gbv_cmd_create_pipeline {
	gbv_u64 vertex_shader_id;
	gbv_u64 fragment_shader_id; /* 0 for compute pipelines */
	gbv_u64 compute_shader_id;  /* 0 for graphics pipelines */
	/* vertex layout / blend / depth-stencil state: fixed small struct,
	 * defined in the .md once Phase 0's triangle needs more than the
	 * hardcoded default state. */
};

struct gbv_cmd_begin_pass {
	gbv_u64 color_target_id;
	gbv_u64 depth_target_id; /* 0 = no depth attachment */
	float   clear_color[4];
};

struct gbv_cmd_draw {
	gbv_u64 pipeline_id;
	gbv_u32 vertex_count;
	gbv_u32 instance_count;
	gbv_u32 first_vertex;
	gbv_u32 first_instance;
};

struct gbv_cmd_dispatch {
	gbv_u64 pipeline_id;
	gbv_u32 group_count_x, group_count_y, group_count_z;
	gbv_u32 _pad;
};

struct gbv_cmd_blit {
	gbv_u64 src_id, dst_id;
	gbv_u32 src_rect[4]; /* x, y, w, h */
	gbv_u32 dst_rect[4];
};

struct gbv_cmd_present {
	gbv_u64 image_id;
	gbv_u32 dirty_rect_count; /* 0 = whole image; followed by that many
				   * gbv_rect entries for partial present   */
};

struct gbv_rect { gbv_u32 x, y, w, h; };

struct gbv_cmd_device_caps {
	gbv_u8 _reserved;
};

/* Response for GBV_OP_DEVICE_CAPS, written by the backend into the control
 * ring's *next* slot (control ring is bidirectional in v0: guest requests,
 * backend replies in the following slot - see .md ordering rule). */
struct gbv_caps_reply {
	gbv_u32 proto_version;
	gbv_u32 max_texture_dim;
	gbv_u64 vram_budget_bytes;
	gbv_u32 supports_dma_buf_scanout;
	gbv_u32 _pad;
};

struct gbv_cmd_fence_wait {
	gbv_u64 fence_value;
	gbv_u32 timeout_ms; /* 0 = poll, no block */
	gbv_u32 _pad;
};

/* Reply to GBV_OP_FENCE_WAIT, written into the control ring's next slot
 * (same convention as gbv_caps_reply). v0's backend executes each
 * BEGIN_PASS..PRESENT batch synchronously (see vk_backend.c), so by the
 * time this reply is generated there is nothing left in flight to actually
 * block on - `satisfied` is 0 only when the requested fence value hasn't
 * been submitted at all yet, and the backend does not block waiting for
 * it (that would stall the other ring's drain in this single-threaded v0
 * daemon). A real async backend would honor `timeout_ms` here instead. */
struct gbv_fence_wait_reply {
	gbv_u64 completed_fence;
	gbv_u32 satisfied;
	gbv_u32 _pad;
};

/* ---------------------------------------------------------------------
 * Fence page: one cache line, backend-owned, guest polls read-only.
 * ------------------------------------------------------------------- */
struct gbv_fence_page {
	gbv_u64 completed_fence; /* monotonic, backend-incremented            */
	gbv_u64 last_error_fence;/* fence value of the last failed command, or
				  * 0; paired with last_error_code below     */
	gbv_u32 last_error_code; /* enum gbv_error, 0 = none                  */
	gbv_u32 _pad[9];         /* pad to 64 bytes                           */
};

enum gbv_error {
	GBV_ERR_NONE            = 0,
	GBV_ERR_BAD_OPCODE      = 1,
	GBV_ERR_BAD_SIZE        = 2,
	GBV_ERR_UNKNOWN_RESOURCE= 3,
	GBV_ERR_OOM             = 4,
	GBV_ERR_BACKEND_FAULT   = 5, /* Vulkan call failed; resource undefined */
	GBV_ERR_NOT_IMPLEMENTED = 6, /* valid opcode, this backend build doesn't
				      * handle it yet (v0: DISPATCH, BLIT) -
				      * distinct from BACKEND_FAULT so a fuzzer
				      * or client doesn't mistake "unbuilt path"
				      * for "crash-class bug"                   */
	GBV_ERR_BAD_STATE       = 7, /* opcode valid, but pass/batch state is
				      * wrong for it (DRAW with no open pass,
				      * PRESENT while a pass is still open,
				      * PRESENT-ing an image never rendered) */
};

/* Minimal format/usage vocabulary - deliberately not a full VkFormat/
 * VkBufferUsageFlags mirror (see gb_vgpu_proto.md). Extend additively as
 * real callers need more; each addition is a new value, not a redefinition,
 * so it never bumps GBV_PROTO_VERSION. */
enum gbv_format {
	GBV_FORMAT_RGBA8_UNORM = 1, /* the only format v0's backend supports */
};

enum gbv_image_usage {
	GBV_IMAGE_USAGE_COLOR_TARGET = 1u << 0, /* usable as a BEGIN_PASS color target */
};

#endif /* GB_VGPU_PROTO_H */
