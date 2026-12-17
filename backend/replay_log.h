/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * GB-VGPU - record/replay log format. Phase 0 tooling only (like
 * ipc_handshake.h, not part of the wire protocol) - a flat sequence of
 * (header fields + payload bytes) records, one per command a producer
 * pushed to the command ring, in submission order.
 *
 * Why this proves anything: gbvgpu-triangle.c's resource IDs are assigned
 * by the backend, not chosen by the client - but allocation is
 * deterministic (see backend/vk_backend.c's res_alloc: a monotonic counter,
 * first-fit over a fresh table). Replaying the exact same opcode/payload
 * sequence against a FRESH daemon instance therefore reproduces the exact
 * same IDs, and so the exact same rendered frames - this is what
 * "gbvgpu-replay reproduces a captured stream bit-identically" (Phase 0's
 * done-when list) actually means in practice, and what
 * tools/gbvgpu-replay.c's frame-hash comparison verifies.
 */
#ifndef GBV_REPLAY_LOG_H
#define GBV_REPLAY_LOG_H

#include <stdio.h>
#include "../protocol/gb_vgpu_proto.h"

#define GBV_REPLAY_MAGIC 0x504c4247u /* "GBLP" little-endian */

/* On-disk record: fixed header immediately followed by `payload_len` raw
 * payload bytes (the exact bytes gbv_ring_push received - no ring framing,
 * no alignment padding, this is the logical command, not its wire form). */
struct gbv_replay_record {
	gbv_u32 opcode;
	gbv_u32 payload_len;
	gbv_u64 resource_id;
	gbv_u64 fence;
};

/* Returns NULL on failure (errno set), like fopen. */
FILE *gbv_replay_write_open(const char *path);
int gbv_replay_write_record(FILE *f, gbv_u32 opcode, gbv_u64 resource_id,
			     gbv_u64 fence, const void *payload, gbv_u32 payload_len);

FILE *gbv_replay_read_open(const char *path);
/* Reads one record. *payload_buf is malloc'd by this call and owned by the
 * caller (free() it) - the log has no fixed max payload size to bound a
 * caller-supplied buffer against. Returns 1 on a record read, 0 on clean
 * EOF, -1 on a truncated/corrupt record (also errno-reported to stderr). */
int gbv_replay_read_record(FILE *f, gbv_u32 *opcode, gbv_u64 *resource_id,
			    gbv_u64 *fence, void **payload_buf, gbv_u32 *payload_len);

#endif /* GBV_REPLAY_LOG_H */
