/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * GB-VGPU - Phase 0 IPC handshake. NOT part of the wire protocol
 * (gb_vgpu_proto.h) - this is purely the "no QEMU yet" stand-in for BAR0/
 * BAR2 attach, shared only between backend/main.c and
 * tools/gbvgpu-triangle.c. Phase 1 replaces this whole file with real PCI
 * BAR mapping; nothing here should leak into the guest-facing protocol.
 *
 * Transport: a UNIX SOCK_STREAM socket. The backend listens, accepts one
 * client, and sends exactly one SCM_RIGHTS message containing:
 *   - struct gbv_handshake as the regular (non-ancillary) message data
 *   - three fds, in this order: BAR2 memfd, "guest RAM" memfd, doorbell eventfd
 *
 * One eventfd covers both rings (unlike the real BAR0's separate
 * GBV_REG_DOORBELL_CMD/_CTRL registers) because Phase 0 only drains the
 * command ring at all (see gb_vgpu_proto.md's control-ring note) - a second
 * doorbell would have nothing to wake up yet.
 */
#ifndef GBV_IPC_HANDSHAKE_H
#define GBV_IPC_HANDSHAKE_H

#include "../protocol/gb_vgpu_proto.h"

#define GBV_HANDSHAKE_MAGIC 0x48534247u /* "GBSH" little-endian */

struct gbv_handshake {
	gbv_u32 magic;         /* GBV_HANDSHAKE_MAGIC */
	gbv_u32 proto_version; /* GBV_PROTO_VERSION - client must check before using the rings */
	gbv_u64 bar2_bytes;    /* == GBV_BAR2_TOTAL_BYTES, sent rather than assumed so a client
				* built against a mismatched header fails loudly at attach  */
	gbv_u64 ram_bytes;     /* size of the "guest RAM" mem-table region                    */
};

#endif /* GBV_IPC_HANDSHAKE_H */
