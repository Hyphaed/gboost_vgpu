/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * GB-VGPU - Phase 0/1 IPC handshake. NOT part of the wire protocol
 * (gb_vgpu_proto.h) - this is the "no real PCI attach yet" stand-in used
 * both by tools/gbvgpu-triangle.c (Phase 0, connects directly to
 * greenboost-vgpud) and by this QEMU device (Phase 1, connects to
 * greenboost-vgpud on the device's behalf and hands the received fds to the
 * guest via BAR2). Canonical source is backend/ipc_handshake.h in the
 * greenboost_vgpu repo; this is that same file with its #include path
 * adjusted for QEMU's include layout (see qemu/README.md).
 *
 * Transport: a UNIX SOCK_STREAM socket. The backend listens, accepts one
 * client, and sends exactly one SCM_RIGHTS message containing:
 *   - struct gbv_handshake as the regular (non-ancillary) message data
 *   - three fds, in this order: BAR2 memfd, "guest RAM" memfd, doorbell eventfd
 */
#ifndef GBV_IPC_HANDSHAKE_H
#define GBV_IPC_HANDSHAKE_H

#include "hw/display/gb_vgpu_proto.h"

#define GBV_HANDSHAKE_MAGIC 0x48534247u /* "GBSH" little-endian */

struct gbv_handshake {
	gbv_u32 magic;
	gbv_u32 proto_version;
	gbv_u64 bar2_bytes;
	gbv_u64 ram_bytes;
};

#endif /* GBV_IPC_HANDSHAKE_H */
