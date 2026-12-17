/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * GB-VGPU - record/replay log format. See replay_log.h.
 */
#include "replay_log.h"
#include <stdlib.h>
#include <string.h>

/* One u32 magic at the very start of the file, nothing else in a "file
 * header" - version skew here would just be "wrong magic", and there's
 * only one producer (gbvgpu-triangle.c) and one consumer
 * (gbvgpu-replay.c) of this format, both in this same repo, always built
 * together - no separate version field needed the way gb_vgpu_proto.h's
 * cross-consumer ABI needs one. */

FILE *gbv_replay_write_open(const char *path)
{
	FILE *f = fopen(path, "wb");
	if (!f)
		return NULL;
	gbv_u32 magic = GBV_REPLAY_MAGIC;
	if (fwrite(&magic, sizeof(magic), 1, f) != 1) {
		fclose(f);
		return NULL;
	}
	return f;
}

int gbv_replay_write_record(FILE *f, gbv_u32 opcode, gbv_u64 resource_id,
			     gbv_u64 fence, const void *payload, gbv_u32 payload_len)
{
	struct gbv_replay_record rec;
	rec.opcode = opcode;
	rec.payload_len = payload_len;
	rec.resource_id = resource_id;
	rec.fence = fence;
	if (fwrite(&rec, sizeof(rec), 1, f) != 1)
		return -1;
	if (payload_len && fwrite(payload, 1, payload_len, f) != payload_len)
		return -1;
	return 0;
}

FILE *gbv_replay_read_open(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	gbv_u32 magic;
	if (fread(&magic, sizeof(magic), 1, f) != 1 || magic != GBV_REPLAY_MAGIC) {
		fclose(f);
		return NULL;
	}
	return f;
}

int gbv_replay_read_record(FILE *f, gbv_u32 *opcode, gbv_u64 *resource_id,
			    gbv_u64 *fence, void **payload_buf, gbv_u32 *payload_len)
{
	struct gbv_replay_record rec;
	size_t got = fread(&rec, sizeof(rec), 1, f);
	if (got == 0) {
		if (feof(f))
			return 0;
		return -1;
	}
	*opcode = rec.opcode;
	*resource_id = rec.resource_id;
	*fence = rec.fence;
	*payload_len = rec.payload_len;
	*payload_buf = NULL;
	if (rec.payload_len) {
		/* This is our own trusted recorder's output, not guest input -
		 * unlike gb_vgpu_proto.md's untrusted-input rules for the
		 * dispatcher, a bound here would just be an arbitrary limit on
		 * a file we wrote ourselves. */
		*payload_buf = malloc(rec.payload_len);
		if (!*payload_buf)
			return -1;
		if (fread(*payload_buf, 1, rec.payload_len, f) != rec.payload_len) {
			free(*payload_buf);
			*payload_buf = NULL;
			return -1;
		}
	}
	return 1;
}
