/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * GB-VGPU - host Vulkan backend. Consolidates what the plan called
 * vk_device/vk_resource/vk_pipeline/vk_submit/vk_present into one
 * translation unit for Phase 0 - split it up once a second opcode family
 * (compute, blit) earns its own file; premature separation just adds
 * header churn right now.
 *
 * v0 simplification, called out here because it shapes every function
 * below: exactly one render-pass format is supported
 * (VK_FORMAT_R8G8B8A8_UNORM), created once at init and reused for every
 * CREATE_IMAGE target. See gb_vgpu_proto.md's format-enum note.
 */
#ifndef GBV_VK_BACKEND_H
#define GBV_VK_BACKEND_H

#include <stddef.h>
#include "../protocol/gb_vgpu_proto.h"

#define GBV_MAX_RESOURCES 4096
#define GBV_MAX_TEXTURE_DIM 8192u /* enforced in op_create_image; mirrored in gbv_caps_reply */

struct gbv_vk_ctx;

/* mem_table: the Phase 0 stand-in for guest RAM. `base`/`len` describe one
 * mmap'd region; UPLOAD's guest_phys_offset indexes into it directly. Real
 * QEMU attach will replace this with a list of regions (vhost-user-style
 * SET_MEM_TABLE) - kept as a single region here because Phase 0 has a
 * single producer process, not a VM with discontiguous RAM. */
struct gbv_mem_table {
	const void *base;
	size_t len;
};

/* Where PRESENT dumps frames. Phase 0 has no display surface, so "present"
 * means "copy the color target to a host-visible buffer and write it out
 * as a PPM" - enough to mechanically verify a frame was rendered. */
struct gbv_present_sink {
	const char *out_dir; /* NULL disables file output (still bumps the fence) */
};

struct gbv_vk_ctx *gbv_vk_init(void);
void gbv_vk_shutdown(struct gbv_vk_ctx *ctx);

/* Returns the physical device name the backend bound to (for logging /
 * matching against `nvidia-smi` in the Phase 0 done-when check). */
const char *gbv_vk_device_name(const struct gbv_vk_ctx *ctx);

/* Dispatch one already-validated ring command. `hdr` is the common header
 * (already range-checked by the caller against the ring's remaining bytes);
 * `payload` points at the opcode-specific struct. Returns an enum
 * gbv_error - GBV_ERR_NONE on success. Never longjmps/aborts on bad input;
 * every failure mode is a return value (see gb_vgpu_proto.md's untrusted-
 * input section - this is the function that section is about).
 *
 * `new_resource_id` is written for CREATE_* opcodes (0 for everything
 * else); NULL is accepted if the caller doesn't need it.
 *
 * There is no separate "completed_fence" out-param: v0 has no async GPU
 * work in flight across calls - every opcode, including PRESENT's
 * vkWaitForFences, fully retires before this function returns. So the
 * caller's fence page can always be advanced to hdr->fence the instant
 * dispatch() returns, for ANY opcode, not just PRESENT - main.c does
 * exactly that. (An earlier version tried to accumulate a "batch" fence
 * and report it only at PRESENT; that's wrong the moment a client waits on
 * a CREATE_* command's own fence, which it does - see gbvgpu-triangle.c.)
 */
int gbv_vk_dispatch(struct gbv_vk_ctx *ctx, const struct gbv_mem_table *mem,
		     const struct gbv_present_sink *sink,
		     const struct gbv_cmd_header *hdr, const void *payload,
		     gbv_u64 *new_resource_id);

#endif /* GBV_VK_BACKEND_H */
