/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * GB-VGPU - SPSC byte-ring producer/consumer helpers.
 *
 * Shared between the guest-side producer (tools/gbvgpu-triangle.c today,
 * GBDisplay.kext in Phase 2) and the backend consumer (backend/main.c).
 * Layout and wrap/pad rules are documented in protocol/gb_vgpu_proto.md.
 */
#ifndef GBV_RING_H
#define GBV_RING_H

#include <stddef.h>
#include "../protocol/gb_vgpu_proto.h"

/* Minimum slot-area size for which the pad-insertion scheme in ring.c is
 * guaranteed to always have room for at least one gbv_cmd_header before a
 * wrap. Ring creation rejects anything smaller. */
#define GBV_RING_MIN_BYTES (16u * 1024u)

enum gbv_ring_status {
	GBV_RING_OK           = 0,
	GBV_RING_ERR_FULL     = 1, /* not enough free space for this command */
	GBV_RING_ERR_TOO_BIG  = 2, /* command payload exceeds the whole ring   */
	GBV_RING_ERR_EMPTY    = 3, /* pop() called with nothing to read        */
	GBV_RING_ERR_CORRUPT  = 4, /* magic/ring_bytes mismatch on attach      */
};

/* Initialize a freshly-allocated ring: writes the header and clears
 * head/tail. `hdr` and the slot area immediately following it must total
 * `total_bytes`; slot area size is derived as total_bytes - sizeof(*hdr). */
int gbv_ring_init(struct gbv_ring_hdr *hdr, size_t total_bytes);

/* Validate an existing ring header written by the peer (magic + size
 * sanity). Call after mmap'ing a ring you did not initialize yourself. */
int gbv_ring_attach(const struct gbv_ring_hdr *hdr, size_t total_bytes);

/* Producer: enqueue one command. `payload`/`payload_len` may be NULL/0 for
 * opcodes with no variable body. Returns GBV_RING_OK or an error - callers
 * must check the return value; a full ring is a normal, expected condition
 * under load, not a bug.
 *
 * `out_slot` (nullable) receives a pointer directly into the ring at the
 * just-written header - valid for the producer to keep reading (e.g. to
 * poll resource_id for the backend's in-place handback, see
 * gb_vgpu_proto.md) until a future push wraps around and overwrites this
 * same physical offset. Safe only because the producer itself owns this
 * pointer's lifetime judgment; the consumer side has no equivalent because
 * gbv_ring_pop_commit() frees the slot for reuse immediately. */
int gbv_ring_push(struct gbv_ring_hdr *hdr, gbv_u32 opcode, gbv_u64 resource_id,
		   gbv_u64 fence, const void *payload, gbv_u32 payload_len,
		   struct gbv_cmd_header **out_slot);

/* Consumer: look at the next command without removing it. `*out_hdr` and
 * `*out_payload` point directly into the ring's slot area (zero-copy) -
 * valid only until the matching gbv_ring_pop_commit(). Returns
 * GBV_RING_ERR_EMPTY if the ring is caught up to the producer's head.
 *
 * `*out_hdr` is intentionally mutable: gb_vgpu_proto.md's resource-ID
 * handback convention has the backend write a freshly-allocated ID into
 * resource_id of the SAME slot before committing it, so the guest can read
 * its own submitted command back rather than round-tripping through a
 * reply. The backend must only ever touch resource_id this way - opcode/
 * size/fence are guest-owned and pop_commit() trusts size to compute the
 * next tail position. */
int gbv_ring_pop_peek(struct gbv_ring_hdr *hdr, struct gbv_cmd_header **out_hdr,
		      const void **out_payload);

/* Consumer: release the slot returned by the most recent pop_peek(),
 * advancing tail. Split from peek() so the backend can validate/execute
 * (and write back resource_id) with the payload still in place before
 * freeing it for the producer to overwrite. */
void gbv_ring_pop_commit(struct gbv_ring_hdr *hdr, const struct gbv_cmd_header *hdr_read);

#endif /* GBV_RING_H */
