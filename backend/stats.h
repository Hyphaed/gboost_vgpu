/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * GB-VGPU - dataflux telemetry emission.
 *
 * greenboost's gb_dataflux.py `emit()` appends one JSON object per line to
 * ~/.local/share/greenboost/dataflux.jsonl (override: GREENBOOST_DATAFLUX_LOG),
 * no locking, `ts`/`pid` auto-stamped if absent - this replicates that exact
 * wire format in C so greenboost-vgpud shows up in `dataflux_summary` /
 * `dataflux_critic` alongside GreenBoost's own Python-side events, without
 * shelling out to Python on a hot path.
 *
 * v0 gap, noted rather than silently skipped: gb_dataflux.py rotates the
 * log past GB_DATAFLUX_MAX_BYTES (default 69 MiB) to a gzip'd .1; this
 * emitter does not rotate. Fine for Phase 0's run lengths, revisit if
 * greenboost-vgpud ever runs for days unattended.
 */
#ifndef GBV_STATS_H
#define GBV_STATS_H

#include "../protocol/gb_vgpu_proto.h"

/* One-time setup: resolves the log path (env override or default) and
 * verifies the parent directory exists (creating it if not). Safe to skip -
 * every gbv_stats_emit_* call is best-effort and never affects the caller's
 * control flow, matching gb_dataflux.py's own "emit() must never raise". */
void gbv_stats_init(void);

void gbv_stats_emit_submit(gbv_u32 opcode, gbv_u64 resource_id, int error_code);
void gbv_stats_emit_frame(gbv_u32 frame_index, double duration_s, gbv_u32 w, gbv_u32 h);
void gbv_stats_emit_fault(gbv_u32 opcode, int error_code, const char *detail);

#endif /* GBV_STATS_H */
