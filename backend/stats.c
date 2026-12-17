/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * GB-VGPU - dataflux telemetry emission. See stats.h.
 */
#include "stats.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

static char g_log_path[1024];
static int g_ready;

static void ensure_parent_dir(const char *path)
{
	char dir[1024];
	snprintf(dir, sizeof(dir), "%s", path);
	char *slash = strrchr(dir, '/');
	if (!slash)
		return;
	*slash = '\0';
	/* Best-effort recursive mkdir - this path is at most a few components
	 * deep (~/.local/share/greenboost), a full mkdir -p reimplementation
	 * would be gold-plating for that. */
	for (char *p = dir + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(dir, 0755);
			*p = '/';
		}
	}
	mkdir(dir, 0755);
}

void gbv_stats_init(void)
{
	const char *override = getenv("GREENBOOST_DATAFLUX_LOG");
	if (override && *override) {
		snprintf(g_log_path, sizeof(g_log_path), "%s", override);
	} else {
		const char *home = getenv("HOME");
		if (!home || !*home) {
			g_ready = 0;
			return;
		}
		snprintf(g_log_path, sizeof(g_log_path), "%s/.local/share/greenboost/dataflux.jsonl", home);
	}
	ensure_parent_dir(g_log_path);
	g_ready = 1;
}

/* Minimal JSON string escaping - quotes, backslashes, and control chars
 * only. Callers pass short, backend-generated strings (error detail text),
 * never raw guest input, so this does not need to be exhaustive. */
static void json_escape(char *out, size_t out_sz, const char *in)
{
	size_t o = 0;
	for (const unsigned char *p = (const unsigned char *)in; *p && o + 2 < out_sz; p++) {
		if (*p == '"' || *p == '\\') {
			out[o++] = '\\';
			out[o++] = (char)*p;
		} else if (*p >= 0x20 && *p < 0x7f) {
			out[o++] = (char)*p;
		} else {
			out[o++] = '?';
		}
	}
	out[o] = '\0';
}

static void emit_line(const char *json_body_no_braces)
{
	if (!g_ready)
		return;
	FILE *f = fopen(g_log_path, "a");
	if (!f)
		return;
	/* No flock, matching gb_dataflux.py's emit() - concurrent-writer races
	 * are an accepted, documented property of that log, not something
	 * this emitter needs to fix unilaterally. */
	fprintf(f, "{%s, \"ts\": %.7f, \"pid\": %d}\n", json_body_no_braces,
		(double)time(NULL), (int)getpid());
	fclose(f);
}

void gbv_stats_emit_submit(gbv_u32 opcode, gbv_u64 resource_id, int error_code)
{
	char body[256];
	snprintf(body, sizeof(body),
		 "\"node\": \"host\", \"label\": \"greenboost_vgpu\", \"kind\": \"vgpu_submit\", "
		 "\"status\": \"%s\", \"opcode\": %u, \"resource_id\": %llu, \"error_code\": %d",
		 error_code == 0 ? "ok" : "error", opcode,
		 (unsigned long long)resource_id, error_code);
	emit_line(body);
}

void gbv_stats_emit_frame(gbv_u32 frame_index, double duration_s, gbv_u32 w, gbv_u32 h)
{
	char body[256];
	snprintf(body, sizeof(body),
		 "\"node\": \"host\", \"label\": \"greenboost_vgpu\", \"kind\": \"vgpu_frame\", "
		 "\"status\": \"ok\", \"frame_index\": %u, \"duration_s\": %.6f, \"width\": %u, \"height\": %u",
		 frame_index, duration_s, w, h);
	emit_line(body);
}

void gbv_stats_emit_fault(gbv_u32 opcode, int error_code, const char *detail)
{
	char escaped[300];
	json_escape(escaped, sizeof(escaped), detail ? detail : "");
	char body[512];
	snprintf(body, sizeof(body),
		 "\"node\": \"host\", \"label\": \"greenboost_vgpu\", \"kind\": \"vgpu_fault\", "
		 "\"status\": \"error\", \"opcode\": %u, \"error_code\": %d, \"detail\": \"%s\"",
		 opcode, error_code, escaped);
	emit_line(body);
}
