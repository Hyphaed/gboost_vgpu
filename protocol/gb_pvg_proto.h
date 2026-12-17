/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 *
 * GB-PVG - original host-side reimplementation of the register/opcode
 * contract macOS's built-in AppleParavirtGPU.kext expects from a
 * paravirtualized GPU device, so that in-box driver binds directly instead
 * of requiring a custom guest kext (contrast with protocol/gb_vgpu_proto.h,
 * which IS a from-scratch protocol with its own guest driver).
 *
 * This header is an independent, original implementation. The facts it
 * encodes - register offsets, opcode numbers, wire framing - were arrived
 * at the way any interoperability implementation derives a hardware/
 * protocol map: by observation of the real driver's behavior against a
 * device exposing these regions, not by copying another project's source.
 * See protocol/gb_pvg_proto.md for the provenance note in full.
 *
 * Status: register/opcode surface below is the *believed* shape going into
 * first real-kext testing (see gb_pvg_proto.md's open-items list) - some
 * fields WILL be wrong until validated against a real boot. Treat this
 * header as a hypothesis with a test plan, not a finished spec, until
 * Phase A's gate (AppleParavirtGPU matches and goes online) passes.
 *
 * Author  : Ferran Duarri
 * License : GPL v2 or later - see LICENSE
 */
#ifndef GB_PVG_PROTO_H
#define GB_PVG_PROTO_H

#ifdef __KERNEL__
# include <linux/types.h>
  typedef __u64 gpvg_u64;
  typedef __u32 gpvg_u32;
  typedef __u16 gpvg_u16;
  typedef __u8  gpvg_u8;
#else
# include <stdint.h>
  typedef uint64_t gpvg_u64;
  typedef uint32_t gpvg_u32;
  typedef uint16_t gpvg_u16;
  typedef uint8_t  gpvg_u8;
#endif

/* ---------------------------------------------------------------------
 * PCI identity - NOT ours to choose. The guest's AppleParavirtGPU.kext
 * matches on Apple's own PCI vendor/device pair for the x86 paravirtual
 * GPU function; presenting any other identity means the in-box driver
 * never binds and this whole approach doesn't get off the ground. This is
 * an interop requirement, the same way implementing e.g. a USB-HID mouse
 * means using the HID class code regardless of who else also uses it.
 * ------------------------------------------------------------------- */
#define GPVG_PCI_VENDOR_ID   0x106Bu   /* Apple, Inc.                    */
#define GPVG_PCI_DEVICE_ID   0xEEEEu   /* paravirtual GPU function        */
#define GPVG_PCI_CLASS_VGA   0x030000u /* PCI class: VGA-compatible ctrl  */

/* ---------------------------------------------------------------------
 * GFX window - MMIO register region. Root (device-wide) registers live at
 * a fixed base; per-channel register blocks follow at a fixed stride so a
 * channel index alone locates its block with no indirection.
 * ------------------------------------------------------------------- */
#define GPVG_GFX_ROOT_BASE            0x1000u

#define GPVG_REG_CONTROL_FIFO         (GPVG_GFX_ROOT_BASE + 0x00u) /* WO  u32 */
#define GPVG_REG_FIFO_LENGTH          (GPVG_GFX_ROOT_BASE + 0x04u) /* RW  u32 */
#define GPVG_REG_FIFO_WRITTEN         (GPVG_GFX_ROOT_BASE + 0x08u) /* RW  u32 */
#define GPVG_REG_FIFO_READ            (GPVG_GFX_ROOT_BASE + 0x0Cu) /* RW  u32 */
#define GPVG_REG_FIFO_START           (GPVG_GFX_ROOT_BASE + 0x10u) /* WO  u32 */
#define GPVG_REG_INTR_STATUS_DISP     (GPVG_GFX_ROOT_BASE + 0x14u) /* RW1C u32 */
#define GPVG_REG_INTR_STATUS_GPU      (GPVG_GFX_ROOT_BASE + 0x18u) /* RW1C u32 */
#define GPVG_REG_ROOT_PAGE            (GPVG_GFX_ROOT_BASE + 0x1Cu) /* WO  u32 - guest PFN of the root channel's ring */
#define GPVG_REG_CHILD_DOORBELL       (GPVG_GFX_ROOT_BASE + 0x20u) /* WO  u32 - low bits: channel index */
#define GPVG_REG_MAIN_KICK            (GPVG_GFX_ROOT_BASE + 0x24u) /* WO  u32 - rings the root channel */
#define GPVG_REG_CHILD_REPLAY_DOORBELL (GPVG_GFX_ROOT_BASE + 0x28u) /* WO  u32 */
#define GPVG_REG_INTR_FAULT           (GPVG_GFX_ROOT_BASE + 0x2Cu) /* RO  u32 */
#define GPVG_REG_FIFO_BASE_PAGE       (GPVG_GFX_ROOT_BASE + 0x30u) /* WO  u32 */
#define GPVG_REG_VERSION              (GPVG_GFX_ROOT_BASE + 0x34u) /* RO  u32 - GPVG_PROTO_VERSION */

#define GPVG_PROTO_VERSION 0u

/* EFI/GOP sub-block: the pre-driver linear framebuffer OVMF/OpenCore paint
 * into before XNU boots and the real kext takes over. Kept in the GFX
 * window rather than a separate BAR - firmware only ever needs mode
 * count/select plus a base/length/depth/stride, no ring/opcode machinery. */
#define GPVG_GFX_EFI_BASE             0x1200u
/* Register map aligned 2026-10-07 with the reference host (reims-vgpu
 * model/regs.rs GFX_REG_EFI_*). The older map here (count at +0x00 .. stride at
 * +0x14) left +0x34 reading 0, so the built-in display was never "connected". */
#define GPVG_REG_EFI_DISPLAY          (GPVG_GFX_EFI_BASE + 0x00u) /* RW  u32 - guest-owned scratch */
#define GPVG_REG_EFI_MODE_COUNT       (GPVG_GFX_EFI_BASE + 0x04u) /* RO  u32 */
#define GPVG_REG_EFI_MODE_SELECT      (GPVG_GFX_EFI_BASE + 0x08u) /* RW  u32 */
#define GPVG_REG_EFI_MODE_SIZE        (GPVG_GFX_EFI_BASE + 0x0Cu) /* RO  u32 - (width << 16) | height */
#define GPVG_REG_EFI_FB_START         (GPVG_GFX_EFI_BASE + 0x10u) /* RW  u32 - offset into the framebuffer BAR */
#define GPVG_REG_EFI_FB_LENGTH        (GPVG_GFX_EFI_BASE + 0x14u) /* RO  u32 */
#define GPVG_REG_EFI_FB_DEPTH         (GPVG_GFX_EFI_BASE + 0x18u) /* RO  u32 - bits per pixel */
#define GPVG_REG_EFI_FB_MODE          (GPVG_GFX_EFI_BASE + 0x1Cu) /* RW  u32 */
#define GPVG_REG_EFI_DISPLAY_IRQ      (GPVG_GFX_EFI_BASE + 0x20u) /* RW  u32 */
#define GPVG_REG_EFI_STRIDE_ALIGN     (GPVG_GFX_EFI_BASE + 0x24u) /* RO  u32 - bytes */
#define GPVG_REG_EFI_FB_STRIDE        (GPVG_GFX_EFI_BASE + 0x28u) /* RO  u32 - bytes per scanline */
#define GPVG_REG_EFI_DISPLAY_PORTS    (GPVG_GFX_EFI_BASE + 0x2Cu) /* RO  u32 - clamped by the guest to 1..8 */
#define GPVG_REG_EFI_BUILTIN_CONNECTED (GPVG_GFX_EFI_BASE + 0x34u) /* RO  u32 - 1 */
#define GPVG_GFX_EFI_END              0x1238u

/* Per-channel register blocks: one root/main channel (index 0, described by
 * GPVG_REG_ROOT_PAGE above) plus up to GPVG_MAX_CHILD_CHANNELS child
 * channels, indices 1..32. Each block is 0x14 bytes: {tail, head, control,
 * stamp_index, base_pfn}, all u32. */
#define GPVG_MAX_CHILD_CHANNELS       32u
#define GPVG_CHANNEL_BLOCK_BASE       0x400u
#define GPVG_CHANNEL_BLOCK_STRIDE     0x14u
#define GPVG_CHANNEL_BLOCK(ch1based) \
	(GPVG_CHANNEL_BLOCK_BASE + ((gpvg_u32)(ch1based) - 1u) * GPVG_CHANNEL_BLOCK_STRIDE)
#define GPVG_CHREG_TAIL          0x00u /* RW  u32 - guest-owned, ring producer offset */
#define GPVG_CHREG_HEAD          0x04u /* RW  u32 - device-owned, ring consumer offset */
#define GPVG_CHREG_CONTROL       0x08u /* RW  u32 - bit0: channel enabled */
#define GPVG_CHREG_STAMP_INDEX   0x0Cu /* RW  u32 - base index into the completion-stamp page */
#define GPVG_CHREG_BASE_PFN      0x10u /* WO  u32 - guest PFN backing this channel's ring */

/* Compile-time guard: the highest channel block must not spill past a
 * sane 16 KiB GFX window (leaves headroom above GPVG_GFX_EFI_END too). */
typedef char gpvg_gfx_window_fits_check[
	(GPVG_CHANNEL_BLOCK(GPVG_MAX_CHILD_CHANNELS) + GPVG_CHANNEL_BLOCK_STRIDE <= 0x4000u) ? 1 : -1];

/* ---------------------------------------------------------------------
 * IOSFC window - a separate MMIO region for IOSurface memory mapping.
 * Producer/consumer descriptor ring, independent of the GFX channels.
 * ------------------------------------------------------------------- */
#define GPVG_IOSFC_RING_BASE          0x1000u
#define GPVG_REG_IOSFC_CAPACITY       (GPVG_IOSFC_RING_BASE + 0x08u) /* RO  u32 - descriptor slot count */
#define GPVG_REG_IOSFC_DESC_TABLE     (GPVG_IOSFC_RING_BASE + 0x10u) /* WO  u32 - guest PFN of the descriptor table */
#define GPVG_REG_IOSFC_PRODUCER       (GPVG_IOSFC_RING_BASE + 0x18u) /* RW  u32 - guest-owned */
#define GPVG_REG_IOSFC_CONSUMER       (GPVG_IOSFC_RING_BASE + 0x20u) /* RW  u32 - device-owned */

#define GPVG_IOSFC_DESC_BYTES 16u

enum gpvg_iosfc_request {
	GPVG_IOSFC_REQ_MAP   = 1,
	GPVG_IOSFC_REQ_UNMAP = 2,
};

/* One IOSFC descriptor slot: request kind, a caller-chosen handle, and a
 * (guest_phys_offset, length) range describing what to map/unmap. */
struct gpvg_iosfc_desc {
	gpvg_u32 request;   /* enum gpvg_iosfc_request */
	gpvg_u32 handle;
	gpvg_u64 guest_phys_offset;
	/* NOTE: 16 bytes total per GPVG_IOSFC_DESC_BYTES above; `length` is
	 * carried in the low 32 bits of a second u64 slot in the real
	 * layout - left as an open item, see gb_pvg_proto.md. Do not treat
	 * this struct as final until Phase A.2 validates it against a real
	 * MAP/UNMAP round trip. */
};

/* ---------------------------------------------------------------------
 * Channel packet framing. Every command a channel ring carries starts with
 * this 12-byte header, followed by `stamp_count` 8-byte stamp entries and
 * then the opcode's own payload (payload layout is opcode-specific, see
 * gb_pvg_proto.md).
 * ------------------------------------------------------------------- */
struct gpvg_pkt_header {
	gpvg_u16 opcode;
	gpvg_u16 stamp_count;
	gpvg_u32 total_size;        /* bytes, header inclusive */
	gpvg_u32 completion_stamp;  /* index into the completion-stamp page */
};

/* ---------------------------------------------------------------------
 * Root channel opcodes (channel 0 only) - device/task lifecycle.
 * ------------------------------------------------------------------- */
enum gpvg_root_opcode {
	GPVG_ROOT_OP_WRAPPER               = 0x01,
	GPVG_ROOT_OP_DELETE_TASK           = 0x20,
	GPVG_ROOT_OP_DEVICE_INFO_MONTEREY  = 0x2D,
	GPVG_ROOT_OP_DEFINE_FIFO           = 0x30,
	GPVG_ROOT_OP_FREE_FIFO             = 0x31,
	GPVG_ROOT_OP_SET_OBJECT_LIST       = 0x33,
	GPVG_ROOT_OP_DEFINE_TASK2          = 0x38,
	GPVG_ROOT_OP_DEVICE_INFO_TAHOE     = 0x3A,
};

/* ---------------------------------------------------------------------
 * Child channel opcodes - per-task rendering/presentation traffic.
 * Render/compute encoder opcodes (Metal command-stream decode) are NOT
 * part of this enum - those live one layer up, inside whatever
 * GPVG_CHILD_OP_EXEC_INDIRECT2/GET_COMPUTE_INFO payloads carry, and are
 * explicitly out of scope for Phase A (see the plan's Phase B). Phase A
 * accepts those channel-level opcodes and declines their payload content.
 * ------------------------------------------------------------------- */
enum gpvg_child_opcode {
	GPVG_CHILD_OP_SETUP_SHARED_STATE = 0x01,
	GPVG_CHILD_OP_ONLINE_ACK = 0x02,
	GPVG_CHILD_OP_NOP = 0x1e, /* reference CHILD_OP_NOP, seen at guest shutdown */
	GPVG_CHILD_OP_CURSOR_GLYPH = 0x04,
	GPVG_CHILD_OP_CURSOR_SHOW = 0x05,
	GPVG_CHILD_OP_PRESENT_X86 = 0x06,
	GPVG_CHILD_OP_PRESENT_GAMMA_X86 = 0x07,
	GPVG_CHILD_OP_DISPLAY_SWAP = 0x08,
	GPVG_CHILD_OP_DELETE_TASK = 0x20,
	GPVG_CHILD_OP_UNMAP_MEMORY = 0x22,
	GPVG_CHILD_OP_DELETE_RESOURCE = 0x25,
	GPVG_CHILD_OP_DELETE_OBJECT = 0x28, /* was mislabeled PRESENT_FRAME until 2026-10-07 */
	GPVG_CHILD_OP_SET_OBJECT_LIST = 0x33,
	GPVG_CHILD_OP_INVALIDATE_RESOURCES = 0x34,
	GPVG_CHILD_OP_SYNCHRONIZE_RESOURCES = 0x35,
	GPVG_CHILD_OP_DELETE_IOSURFACE_BACKING2 = 0x36,
	GPVG_CHILD_OP_EXEC_INDIRECT2 = 0x37,
	GPVG_CHILD_OP_DEFINE_TASK2 = 0x38,
	GPVG_CHILD_OP_MAP_MEMORY2 = 0x39,
	GPVG_CHILD_OP_GET_COMPUTE_INFO = 0x3B,
	GPVG_CHILD_OP_REPLACE_PHYSICAL = 0x3C, /* open item, see .md - accept, don't guess */
};

/* ---------------------------------------------------------------------
 * DEVICE_INFO_CAPS - the capability table a DEVICE_INFO_* root request
 * expects back. Deliberately EMPTY here: the real key/value contents are
 * empirical facts specific to a real device+driver negotiation, not
 * something derivable from the framing/opcode facts above. Populate this
 * from OUR OWN observation once Phase A.2 can log what the guest actually
 * requests and what shape of reply keeps it from stalling - do not guess
 * plausible-looking values into a real interop table. See gb_pvg_proto.md.
 * ------------------------------------------------------------------- */
struct gpvg_device_info_entry {
	gpvg_u32 key;
	gpvg_u64 value;
};
#define GPVG_DEVICE_INFO_MAX_ENTRIES 48u /* headroom over the ~38 observed by prior art; not yet populated */

/* ---------------------------------------------------------------------
 * Shared-state page - one page the device writes and the guest polls
 * read-only after checking its own enable mask, mirroring the pattern
 * gb_vgpu_proto.h's fence page already uses in this repo for a different
 * protocol. Offsets are relative to the shared-state page's own base
 * (guest PFN supplied via a not-yet-finalized SETUP_SHARED_STATE payload
 * field - see gb_pvg_proto.md).
 * ------------------------------------------------------------------- */
#define GPVG_SHARED_STATE_PENDING_OFFSET  0x100u /* RW  u32, device-written, guest read-clears */
#define GPVG_SHARED_STATE_ENABLE_OFFSET   0x104u /* RO  u32, guest-written enable mask */

#define GPVG_PENDING_VBL              (1u << 0)
#define GPVG_PENDING_PRESENT_COMPLETE (1u << 1)
#define GPVG_PENDING_ONLINE           (1u << 2)

enum gpvg_error {
	GPVG_ERR_NONE             = 0,
	GPVG_ERR_BAD_OPCODE       = 1,
	GPVG_ERR_BAD_SIZE         = 2,
	GPVG_ERR_UNKNOWN_RESOURCE = 3,
	GPVG_ERR_DECLINED         = 4, /* recognized opcode, payload not decoded - see enum comment above */
	GPVG_ERR_BAD_STATE        = 5,
};

#endif /* GB_PVG_PROTO_H */
