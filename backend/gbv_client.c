/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * GB-VGPU - shared client-side connect/handshake. See gbv_client.h.
 */
#define _GNU_SOURCE
#include "gbv_client.h"
#include "ipc_handshake.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int gbv_client_connect(const char *socket_path, struct gbv_client *client)
{
	memset(client, 0, sizeof(*client));

	client->sock_fd = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un addr = {0};
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
	if (connect(client->sock_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
		perror("connect");
		return -1;
	}

	struct gbv_handshake hs;
	char cmsgbuf[CMSG_SPACE(3 * sizeof(int))];
	struct iovec iov = {&hs, sizeof(hs)};
	struct msghdr msg = {0};
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cmsgbuf;
	msg.msg_controllen = sizeof(cmsgbuf);
	if (recvmsg(client->sock_fd, &msg, 0) <= 0) {
		perror("recvmsg handshake");
		return -1;
	}
	if (hs.magic != GBV_HANDSHAKE_MAGIC || hs.proto_version != GBV_PROTO_VERSION) {
		fprintf(stderr, "gbv_client: handshake mismatch (magic/version)\n");
		return -1;
	}
	struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
	if (!cmsg || cmsg->cmsg_len != CMSG_LEN(3 * sizeof(int))) {
		fprintf(stderr, "gbv_client: expected 3 fds in handshake, got none/wrong count\n");
		return -1;
	}
	int *fds = (int *)CMSG_DATA(cmsg);
	int bar2_fd = fds[0], ram_fd = fds[1];
	client->doorbell_fd = fds[2];

	client->bar2 = mmap(NULL, hs.bar2_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, bar2_fd, 0);
	client->ram = mmap(NULL, hs.ram_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, ram_fd, 0);
	client->ram_bytes = hs.ram_bytes;
	if (client->bar2 == MAP_FAILED || client->ram == MAP_FAILED) {
		perror("mmap");
		return -1;
	}

	client->cmd_ring = (struct gbv_ring_hdr *)((char *)client->bar2 + GBV_BAR2_CMD_RING_OFFSET);
	if (gbv_ring_attach(client->cmd_ring, GBV_BAR2_CMD_RING_BYTES) != GBV_RING_OK) {
		fprintf(stderr, "gbv_client: command ring attach failed (corrupt handshake?)\n");
		return -1;
	}
	client->fence_page = (volatile struct gbv_fence_page *)((char *)client->bar2 + GBV_BAR2_FENCE_PAGE_OFFSET);

	/* bar2_fd/ram_fd themselves are no longer needed once mmap'd - the
	 * mapping keeps the underlying memory alive independent of the fd. */
	close(bar2_fd);
	close(ram_fd);
	return 0;
}

int gbv_client_push_and_wait(struct gbv_client *client, gbv_u64 fence,
			      gbv_u32 opcode, gbv_u64 resource_id,
			      const void *payload, gbv_u32 len,
			      struct gbv_cmd_header **out_slot, double timeout_s)
{
	int rc = gbv_ring_push(client->cmd_ring, opcode, resource_id, fence, payload, len, out_slot);
	if (rc != GBV_RING_OK) {
		fprintf(stderr, "gbv_client: push opcode=%u failed rc=%d\n", opcode, rc);
		return -1;
	}
	uint64_t one = 1;
	if (write(client->doorbell_fd, &one, sizeof(one)) != sizeof(one)) {
		perror("write doorbell");
		return -1;
	}
	double t0 = now_s();
	while (client->fence_page->completed_fence < fence) {
		if (now_s() - t0 > timeout_s) {
			fprintf(stderr, "gbv_client: timeout waiting for fence %llu (opcode=%u), "
					 "last_error_fence=%llu last_error_code=%u\n",
				(unsigned long long)fence, opcode,
				(unsigned long long)client->fence_page->last_error_fence,
				client->fence_page->last_error_code);
			return -1;
		}
	}
	if (client->fence_page->last_error_fence == fence && client->fence_page->last_error_code != GBV_ERR_NONE) {
		fprintf(stderr, "gbv_client: opcode=%u rejected, error_code=%u\n",
			opcode, client->fence_page->last_error_code);
		return -1;
	}
	return 0;
}
