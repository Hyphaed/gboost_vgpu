/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * GB-VGPU - shared client-side connect/handshake for Phase 0 guest-role
 * tools (gbvgpu-triangle.c, gbvgpu-replay.c). Phase 0 tooling only, like
 * ipc_handshake.h - a real guest driver (Phase 1's DRM driver, Phase 2's
 * kext) has no socket to connect to, it just gets handed a PCI BAR.
 */
#ifndef GBV_CLIENT_H
#define GBV_CLIENT_H

#include "ring.h"

struct gbv_client {
	int sock_fd;
	int doorbell_fd;
	void *bar2;
	void *ram;
	size_t ram_bytes;
	struct gbv_ring_hdr *cmd_ring;
	volatile struct gbv_fence_page *fence_page;
};

/* Connects, performs the handshake, mmaps BAR2 + the ram mem-table stand-in,
 * and attaches to the command ring. Returns 0 on success (client is ready
 * to gbv_ring_push into client->cmd_ring) or -1 with a message already
 * printed to stderr. */
int gbv_client_connect(const char *socket_path, struct gbv_client *client);

/* Push one command and spin-wait (bounded) for its fence to retire, per
 * gb_vgpu_proto.md's "guest polls read-only" fence-page convention. Every
 * caller hands a strictly increasing fence value, so this also confirms
 * every earlier command in the stream retired. Returns 0 on success, -1 on
 * push failure, backend rejection, or timeout (all logged to stderr). */
int gbv_client_push_and_wait(struct gbv_client *client, gbv_u64 fence,
			      gbv_u32 opcode, gbv_u64 resource_id,
			      const void *payload, gbv_u32 len,
			      struct gbv_cmd_header **out_slot, double timeout_s);

#endif /* GBV_CLIENT_H */
