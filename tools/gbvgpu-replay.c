/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * gbvgpu-replay - plays back a command log captured by
 * `gbvgpu-triangle --record` against a (normally fresh) daemon instance.
 *
 * Unlike gbvgpu-triangle.c, this tool has no idea what the commands MEAN -
 * it doesn't know CREATE_IMAGE from PRESENT, it just pushes whatever
 * (opcode, resource_id, fence, payload) the log recorded, in order, and
 * waits on each fence the same way. That's the point: replay fidelity is
 * about the transport reproducing the exact byte stream, not about this
 * tool understanding the protocol.
 *
 * See backend/replay_log.h for why replaying the same stream against a
 * fresh daemon reproduces the same resource IDs (and so the same frames)
 * even though those IDs were backend-assigned, not chosen by the original
 * recorder.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../backend/gbv_client.h"
#include "../backend/replay_log.h"

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
	const char *socket_path = NULL;
	const char *log_path = NULL;
	double timeout_s = 5.0;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--socket") && i + 1 < argc) socket_path = argv[++i];
		else if (!strcmp(argv[i], "--log") && i + 1 < argc) log_path = argv[++i];
		else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) timeout_s = atof(argv[++i]);
		else { fprintf(stderr, "usage: %s --socket PATH --log path.gbvlog [--timeout seconds]\n", argv[0]); return 2; }
	}
	if (!socket_path || !log_path) {
		fprintf(stderr, "--socket PATH and --log PATH are both required\n");
		return 2;
	}

	FILE *log = gbv_replay_read_open(log_path);
	if (!log) {
		fprintf(stderr, "gbvgpu-replay: cannot open %s (missing or bad magic)\n", log_path);
		return 1;
	}

	struct gbv_client client;
	if (gbv_client_connect(socket_path, &client) != 0)
		return 1;

	int replayed = 0, presents = 0;
	double t_start = now_s();
	for (;;) {
		gbv_u32 opcode, payload_len;
		gbv_u64 resource_id, fence;
		void *payload = NULL;
		int rc = gbv_replay_read_record(log, &opcode, &resource_id, &fence, &payload, &payload_len);
		if (rc == 0)
			break; /* clean EOF */
		if (rc < 0) {
			fprintf(stderr, "gbvgpu-replay: truncated/corrupt record after %d replayed\n", replayed);
			return 1;
		}

		if (gbv_client_push_and_wait(&client, fence, opcode, resource_id, payload, payload_len, NULL, timeout_s) != 0) {
			fprintf(stderr, "gbvgpu-replay: mismatch at record %d (opcode=%u) - the backend "
					 "rejected or hung on a command the original run accepted\n", replayed, opcode);
			free(payload);
			return 1;
		}
		if (opcode == GBV_OP_PRESENT)
			presents++;
		free(payload);
		replayed++;
	}
	double total_s = now_s() - t_start;

	fprintf(stderr, "gbvgpu-replay: replayed %d commands (%d presents) from %s in %.3fs, all fences retired cleanly\n",
		replayed, presents, log_path, total_s);
	return 0;
}
