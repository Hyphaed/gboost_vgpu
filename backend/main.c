/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * greenboost-vgpud - Phase 0 daemon. Owns BAR2 (rings + fence page) and the
 * "guest RAM" mem-table, hands both to one client over a UNIX socket (see
 * ipc_handshake.h), then drains the command ring into gbv_vk_dispatch()
 * until the client disconnects. Only the command ring is drained - see
 * gb_vgpu_proto.md's control-ring note for why DEVICE_CAPS/FENCE_WAIT are
 * unimplemented in v0.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/eventfd.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "ring.h"
#include "vk_backend.h"
#include "stats.h"
#include "ipc_handshake.h"

static volatile sig_atomic_t g_stop;
static void on_sigint(int sig) { (void)sig; g_stop = 1; }

static int make_memfd(const char *name, size_t bytes)
{
	int fd = memfd_create(name, 0);
	if (fd < 0) {
		perror("memfd_create");
		return -1;
	}
	if (ftruncate(fd, (off_t)bytes) != 0) {
		perror("ftruncate");
		close(fd);
		return -1;
	}
	return fd;
}

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
	const char *socket_path = NULL;
	const char *present_dir = "./gbvgpu-frames";
	size_t ram_bytes = 64u * 1024u * 1024u;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--socket") && i + 1 < argc) {
			socket_path = argv[++i];
		} else if (!strcmp(argv[i], "--present-dir") && i + 1 < argc) {
			present_dir = argv[++i];
		} else if (!strcmp(argv[i], "--ram-bytes") && i + 1 < argc) {
			ram_bytes = (size_t)strtoull(argv[++i], NULL, 10);
		} else {
			fprintf(stderr, "usage: %s --socket PATH [--present-dir DIR] [--ram-bytes N]\n", argv[0]);
			return 2;
		}
	}
	if (!socket_path) {
		fprintf(stderr, "--socket PATH is required\n");
		return 2;
	}

	signal(SIGINT, on_sigint);
	signal(SIGTERM, on_sigint);

	gbv_stats_init();

	struct gbv_vk_ctx *vk = gbv_vk_init();
	if (!vk) {
		fprintf(stderr, "greenboost-vgpud: Vulkan init failed\n");
		return 1;
	}
	fprintf(stderr, "greenboost-vgpud: bound to %s\n", gbv_vk_device_name(vk));

	if (mkdir(present_dir, 0755) != 0 && errno != EEXIST) {
		perror("mkdir present_dir");
		return 1;
	}

	int bar2_fd = make_memfd("gbvgpu-bar2", GBV_BAR2_TOTAL_BYTES);
	int ram_fd = make_memfd("gbvgpu-ram", ram_bytes);
	if (bar2_fd < 0 || ram_fd < 0)
		return 1;

	void *bar2 = mmap(NULL, GBV_BAR2_TOTAL_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, bar2_fd, 0);
	void *ram = mmap(NULL, ram_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, ram_fd, 0);
	if (bar2 == MAP_FAILED || ram == MAP_FAILED) {
		perror("mmap");
		return 1;
	}

	struct gbv_ring_hdr *cmd_ring = (struct gbv_ring_hdr *)((char *)bar2 + GBV_BAR2_CMD_RING_OFFSET);
	struct gbv_ring_hdr *ctrl_ring = (struct gbv_ring_hdr *)((char *)bar2 + GBV_BAR2_CTRL_RING_OFFSET);
	struct gbv_fence_page *fence_page = (struct gbv_fence_page *)((char *)bar2 + GBV_BAR2_FENCE_PAGE_OFFSET);

	if (gbv_ring_init(cmd_ring, GBV_BAR2_CMD_RING_BYTES) != GBV_RING_OK ||
	    gbv_ring_init(ctrl_ring, GBV_BAR2_CTRL_RING_BYTES) != GBV_RING_OK) {
		fprintf(stderr, "greenboost-vgpud: ring init failed (check GBV_BAR2_* sizing)\n");
		return 1;
	}
	memset(fence_page, 0, sizeof(*fence_page));

	int doorbell_fd = eventfd(0, EFD_NONBLOCK);
	if (doorbell_fd < 0) {
		perror("eventfd");
		return 1;
	}

	int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (lfd < 0) {
		perror("socket");
		return 1;
	}
	struct sockaddr_un addr = {0};
	addr.sun_family = AF_UNIX;
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
	unlink(socket_path);
	if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(lfd, 1) != 0) {
		perror("bind/listen");
		return 1;
	}
	fprintf(stderr, "greenboost-vgpud: listening on %s\n", socket_path);

	int cfd = accept(lfd, NULL, NULL);
	if (cfd < 0) {
		perror("accept");
		return 1;
	}
	fprintf(stderr, "greenboost-vgpud: client attached\n");

	struct gbv_handshake hs = {GBV_HANDSHAKE_MAGIC, GBV_PROTO_VERSION, GBV_BAR2_TOTAL_BYTES, ram_bytes};
	char cmsgbuf[CMSG_SPACE(3 * sizeof(int))];
	struct iovec iov = {&hs, sizeof(hs)};
	struct msghdr msg = {0};
	msg.msg_iov = &iov;
	msg.msg_iovlen = 1;
	msg.msg_control = cmsgbuf;
	msg.msg_controllen = sizeof(cmsgbuf);
	struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN(3 * sizeof(int));
	int *fds = (int *)CMSG_DATA(cmsg);
	fds[0] = bar2_fd;
	fds[1] = ram_fd;
	fds[2] = doorbell_fd;
	if (sendmsg(cfd, &msg, 0) < 0) {
		perror("sendmsg handshake");
		return 1;
	}

	int epfd = epoll_create1(0);
	struct epoll_event ev = {0};
	ev.events = EPOLLIN;
	ev.data.fd = doorbell_fd;
	epoll_ctl(epfd, EPOLL_CTL_ADD, doorbell_fd, &ev);
	ev.events = EPOLLIN | EPOLLRDHUP;
	ev.data.fd = cfd;
	epoll_ctl(epfd, EPOLL_CTL_ADD, cfd, &ev);

	struct gbv_mem_table mem = {ram, ram_bytes};
	struct gbv_present_sink sink = {present_dir};
	gbv_u32 frame_counter = 0;

	struct epoll_event events[4];
	while (!g_stop) {
		int n = epoll_wait(epfd, events, 4, 1000);
		if (n < 0) {
			if (errno == EINTR) continue;
			perror("epoll_wait");
			break;
		}
		int client_gone = 0;
		for (int i = 0; i < n; i++) {
			if (events[i].data.fd == cfd &&
			    (events[i].events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR))) {
				client_gone = 1;
			}
			if (events[i].data.fd == doorbell_fd) {
				uint64_t val;
				while (read(doorbell_fd, &val, sizeof(val)) > 0) {} /* drain counter, non-blocking */
			}
		}

		/* Drain unconditionally on every wakeup (doorbell OR just noticing
		 * the client hung up mid-batch) rather than only when the doorbell
		 * fired - simpler than tracking "did we fully drain last time". */
		for (;;) {
			struct gbv_cmd_header *hdr;
			const void *payload;
			int rc = gbv_ring_pop_peek(cmd_ring, &hdr, &payload);
			if (rc == GBV_RING_ERR_EMPTY)
				break;
			if (rc != GBV_RING_OK) {
				fprintf(stderr, "greenboost-vgpud: command ring corrupt (rc=%d), stopping drain\n", rc);
				break;
			}

			double t0 = now_s();
			gbv_u64 new_id = 0;
			int err = gbv_vk_dispatch(vk, &mem, &sink, hdr, payload, &new_id);
			double dt = now_s() - t0;

			if (new_id)
				hdr->resource_id = new_id; /* in-place handback, see gb_vgpu_proto.md */
			/* v0 dispatch is fully synchronous per command (see
			 * vk_backend.h) - by the time it returns, hdr->fence has
			 * retired regardless of opcode, success or defined error.
			 * A client can wait on ANY command's fence, not just
			 * PRESENT's (gbvgpu-triangle.c does exactly that). */
			if (hdr->fence > fence_page->completed_fence)
				fence_page->completed_fence = hdr->fence;
			if (err != GBV_ERR_NONE) {
				fence_page->last_error_fence = hdr->fence;
				fence_page->last_error_code = (gbv_u32)err;
				gbv_stats_emit_fault(hdr->opcode, err, "dispatch rejected command");
			}
			gbv_stats_emit_submit(hdr->opcode, hdr->resource_id, err);
			if (hdr->opcode == GBV_OP_PRESENT && err == GBV_ERR_NONE) {
				gbv_stats_emit_frame(frame_counter++, dt, 0, 0); /* w/h: v0 doesn't thread them back here */
			}

			gbv_ring_pop_commit(cmd_ring, hdr);
		}

		if (client_gone) {
			fprintf(stderr, "greenboost-vgpud: client disconnected, %u frames presented\n", frame_counter);
			break;
		}
	}

	close(cfd);
	close(lfd);
	close(doorbell_fd);
	munmap(bar2, GBV_BAR2_TOTAL_BYTES);
	munmap(ram, ram_bytes);
	close(bar2_fd);
	close(ram_fd);
	unlink(socket_path);
	gbv_vk_shutdown(vk);
	return 0;
}
