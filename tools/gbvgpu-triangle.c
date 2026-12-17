/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * gbvgpu-triangle - Phase 0 conformance app. Connects to greenboost-vgpud
 * (see backend/gbv_client.h for the handshake), then plays a real GB-VGPU
 * command stream: create an image, load two shaders, build a pipeline,
 * then draw+present a triangle N times through the command ring - no VM,
 * no QEMU, exactly what Phase 0 of the plan calls for.
 *
 * --record logs every pushed command to a file tools/gbvgpu-replay.c can
 * play back against a fresh daemon instance later, to verify the pipeline
 * reproduces the same frames from the same command stream.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

#include "../backend/gbv_client.h"
#include "../backend/replay_log.h"

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void *read_file(const char *path, size_t *out_len)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "gbvgpu-triangle: cannot open %s: %s\n", path, strerror(errno));
		exit(1);
	}
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	void *buf = malloc((size_t)sz);
	if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
		fprintf(stderr, "gbvgpu-triangle: short read on %s\n", path);
		exit(1);
	}
	fclose(f);
	*out_len = (size_t)sz;
	return buf;
}

/* Wraps gbv_client_push_and_wait to also record, when --record is active,
 * from the exact same (opcode, resource_id, fence, payload, len) about to
 * go on the wire - recorded BEFORE the push, so a later replay of this log
 * is equivalent to re-running this exact call, not an approximation of it. */
static int push_and_wait(struct gbv_client *client, FILE *record_log, gbv_u64 fence,
			  gbv_u32 opcode, gbv_u64 resource_id, const void *payload, gbv_u32 len,
			  struct gbv_cmd_header **out_slot, double timeout_s)
{
	if (record_log && gbv_replay_write_record(record_log, opcode, resource_id, fence, payload, len) != 0) {
		fprintf(stderr, "gbvgpu-triangle: failed to write record log\n");
		return -1;
	}
	return gbv_client_push_and_wait(client, fence, opcode, resource_id, payload, len, out_slot, timeout_s);
}

int main(int argc, char **argv)
{
	const char *socket_path = NULL;
	int frames = 600;
	const char *vs_path = "tools/shaders/triangle.vert.spv";
	const char *fs_path = "tools/shaders/triangle.frag.spv";
	const char *record_path = NULL;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--socket") && i + 1 < argc) socket_path = argv[++i];
		else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--vs") && i + 1 < argc) vs_path = argv[++i];
		else if (!strcmp(argv[i], "--fs") && i + 1 < argc) fs_path = argv[++i];
		else if (!strcmp(argv[i], "--record") && i + 1 < argc) record_path = argv[++i];
		else { fprintf(stderr, "usage: %s --socket PATH [--frames N] [--vs path.spv] [--fs path.spv] [--record path.gbvlog]\n", argv[0]); return 2; }
	}
	if (!socket_path) { fprintf(stderr, "--socket PATH is required\n"); return 2; }

	FILE *record_log = NULL;
	if (record_path) {
		record_log = gbv_replay_write_open(record_path);
		if (!record_log) {
			fprintf(stderr, "gbvgpu-triangle: cannot open %s for recording: %s\n", record_path, strerror(errno));
			return 1;
		}
	}

	struct gbv_client client;
	if (gbv_client_connect(socket_path, &client) != 0)
		return 1;

	gbv_u64 fence = 0;
	gbv_u64 image_id = 0, vs_id = 0, fs_id = 0, pipeline_id = 0;
	struct gbv_cmd_header *slot;

	struct gbv_cmd_create_image img_cmd = {256, 256, 1, GBV_FORMAT_RGBA8_UNORM, GBV_IMAGE_USAGE_COLOR_TARGET, 1};
	fence++;
	if (push_and_wait(&client, record_log, fence, GBV_OP_CREATE_IMAGE, 0,
			   &img_cmd, sizeof(img_cmd), &slot, 5.0) != 0) return 1;
	image_id = slot->resource_id;

	size_t vs_len, fs_len;
	void *vs_spirv = read_file(vs_path, &vs_len);
	void *fs_spirv = read_file(fs_path, &fs_len);

	struct gbv_cmd_create_shader vs_hdr = {(gbv_u32)vs_len, 1u /* VK_SHADER_STAGE_VERTEX_BIT */};
	void *vs_payload = malloc(sizeof(vs_hdr) + vs_len);
	memcpy(vs_payload, &vs_hdr, sizeof(vs_hdr));
	memcpy((char *)vs_payload + sizeof(vs_hdr), vs_spirv, vs_len);
	fence++;
	if (push_and_wait(&client, record_log, fence, GBV_OP_CREATE_SHADER, 0,
			   vs_payload, (gbv_u32)(sizeof(vs_hdr) + vs_len), &slot, 5.0) != 0) return 1;
	vs_id = slot->resource_id;

	struct gbv_cmd_create_shader fs_hdr = {(gbv_u32)fs_len, 16u /* VK_SHADER_STAGE_FRAGMENT_BIT */};
	void *fs_payload = malloc(sizeof(fs_hdr) + fs_len);
	memcpy(fs_payload, &fs_hdr, sizeof(fs_hdr));
	memcpy((char *)fs_payload + sizeof(fs_hdr), fs_spirv, fs_len);
	fence++;
	if (push_and_wait(&client, record_log, fence, GBV_OP_CREATE_SHADER, 0,
			   fs_payload, (gbv_u32)(sizeof(fs_hdr) + fs_len), &slot, 5.0) != 0) return 1;
	fs_id = slot->resource_id;

	struct gbv_cmd_create_pipeline pl_cmd = {vs_id, fs_id, 0};
	fence++;
	if (push_and_wait(&client, record_log, fence, GBV_OP_CREATE_PIPELINE, 0,
			   &pl_cmd, sizeof(pl_cmd), &slot, 5.0) != 0) return 1;
	pipeline_id = slot->resource_id;

	fprintf(stderr, "gbvgpu-triangle: resources ready (image=%llu vs=%llu fs=%llu pipeline=%llu), rendering %d frames\n",
		(unsigned long long)image_id, (unsigned long long)vs_id,
		(unsigned long long)fs_id, (unsigned long long)pipeline_id, frames);

	double t_start = now_s();
	double max_frame_latency_s = 0.0;
	for (int f = 0; f < frames; f++) {
		struct gbv_cmd_begin_pass bp = {image_id, 0, {0.05f, 0.05f, 0.08f, 1.0f}};
		fence++;
		if (push_and_wait(&client, record_log, fence, GBV_OP_BEGIN_PASS, 0, &bp, sizeof(bp), NULL, 5.0) != 0) return 1;

		struct gbv_cmd_draw dr = {pipeline_id, 3, 1, 0, 0};
		fence++;
		if (push_and_wait(&client, record_log, fence, GBV_OP_DRAW, 0, &dr, sizeof(dr), NULL, 5.0) != 0) return 1;

		fence++;
		if (push_and_wait(&client, record_log, fence, GBV_OP_END_PASS, 0, NULL, 0, NULL, 5.0) != 0) return 1;

		double t0 = now_s();
		struct gbv_cmd_present pr = {image_id, 0};
		fence++;
		if (push_and_wait(&client, record_log, fence, GBV_OP_PRESENT, 0, &pr, sizeof(pr), NULL, 5.0) != 0) return 1;
		double dt = now_s() - t0;
		if (dt > max_frame_latency_s) max_frame_latency_s = dt;
	}
	double total_s = now_s() - t_start;

	fprintf(stderr, "gbvgpu-triangle: %d frames in %.3fs (%.1f fps), worst single PRESENT submit-to-fence: %.3fms\n",
		frames, total_s, frames / total_s, max_frame_latency_s * 1000.0);
	if (record_log) {
		fclose(record_log);
		fprintf(stderr, "gbvgpu-triangle: recorded command stream to %s\n", record_path);
	}
	return 0;
}
