/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 *
 * userfaultfd write-protect probe , contribution material for KytyPS5.
 *
 * WHAT THIS IS FOR
 * ----------------
 * KytyPS5 tracks CPU writes to GPU-visible memory with page protection plus
 * a SIGSEGV/SIGBUS handler (src/common/hostException.cpp:254-266, routed via
 * src/loader/runtimeLinker.cpp:800 into the page manager). The fault-service
 * path is NOT async-signal-safe:
 *
 *   src/graphics/host_gpu/pageManager.cpp:231  std::lock_guard on std::mutex
 *   src/graphics/host_gpu/pageManager.cpp:253  spins on an atomic_flag
 *   GetOrCreateRegion()                        std::make_unique  => malloc
 *
 * If the interrupted thread held that mutex, the handler blocks on a lock
 * only that thread can release. If it held the spinlock, the handler spins
 * for a release that cannot come on the same core. malloc interrupting
 * malloc is the classic allocator re-entrancy hang. In a multithreaded
 * emulator this is a rare, unreproducible hang.
 *
 * userfaultfd delivers faults to a DEDICATED THREAD over a file descriptor
 * instead of as a signal on the faulting thread, so locks and allocation in
 * the handler become ordinary legal operations. This probe demonstrates
 * exactly that, and deliberately DOES take a mutex and DOES allocate inside
 * its handler , that is the property being shown, not an oversight.
 *
 * It also demonstrates the fallback that any real patch must carry: where
 * userfaultfd is unavailable or administratively denied, report an
 * unsupported configuration and let the caller keep its existing path.
 *
 * Build: cc -O2 -pthread -o uffd_wp_probe tools/uffd_wp_probe.c
 * Run:   ./uffd_wp_probe [pages] [writers]
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#if !defined(__linux__)
int main(void) { fprintf(stderr, "uffd_wp_probe: Linux only\n"); return 77; }
#else
#include <linux/userfaultfd.h>

#ifndef UFFD_FEATURE_PAGEFAULT_FLAG_WP
/* Older headers: the kernel may still support it, but we cannot express the
 * request. Treat as unsupported rather than guessing at ABI constants. */
int main(void)
{
	fprintf(stderr, "uffd_wp_probe: kernel headers predate write-protect userfaultfd , "
			 "cannot build the WP path. Not a runtime failure; rebuild against "
			 "linux/userfaultfd.h from kernel 5.7 or newer.\n");
	return 77;
}
#else

#define EXIT_UNSUPPORTED 77   /* automake convention for "skipped", not "failed" */

static long uffd_syscall(int flags) { return syscall(SYS_userfaultfd, flags); }

struct tracker {
	int          uffd;
	uint8_t     *base;
	size_t       page_size;
	size_t       page_count;

	/* Deliberately a real mutex and a real heap allocation, touched from
	 * inside the fault handler. Under a signal handler both would be
	 * undefined behaviour; on the uffd handler thread they are just code. */
	pthread_mutex_t lock;
	uint8_t        *dirty;        /* one byte per page, heap-allocated */
	size_t          dirty_count;

	volatile int    stop;
};

static void *handler_thread(void *arg)
{
	struct tracker *t = arg;
	for (;;) {
		struct pollfd pfd = { .fd = t->uffd, .events = POLLIN };
		int pr = poll(&pfd, 1, 100);
		if (pr < 0) {
			if (errno == EINTR) continue;
			break;
		}
		if (pr == 0) { if (t->stop) break; continue; }

		struct uffd_msg msg;
		ssize_t n = read(t->uffd, &msg, sizeof(msg));
		if (n != (ssize_t)sizeof(msg)) {
			if (n < 0 && errno == EAGAIN) continue;
			break;
		}
		if (msg.event != UFFD_EVENT_PAGEFAULT) continue;

		uint64_t addr = msg.arg.pagefault.address & ~(uint64_t)(t->page_size - 1);
		size_t   idx  = (size_t)((addr - (uint64_t)(uintptr_t)t->base) / t->page_size);

		/* ── the whole point: lock + heap use on the handler thread ── */
		pthread_mutex_lock(&t->lock);
		if (idx < t->page_count && !t->dirty[idx]) {
			t->dirty[idx] = 1;
			t->dirty_count++;
			/* An allocation here too, to make the claim unambiguous. */
			void *scratch = malloc(32);
			if (scratch) { memset(scratch, 0, 32); free(scratch); }
		}
		pthread_mutex_unlock(&t->lock);

		/* Un-write-protect the page so the writer can proceed. */
		struct uffdio_writeprotect wp = {
			.range = { .start = addr, .len = t->page_size },
			.mode  = 0,
		};
		if (ioctl(t->uffd, UFFDIO_WRITEPROTECT, &wp) < 0)
			break;
	}
	return NULL;
}

struct writer_arg { struct tracker *t; size_t stride; size_t offset; };

static void *writer_thread(void *arg)
{
	struct writer_arg *w = arg;
	for (size_t p = w->offset; p < w->t->page_count; p += w->stride)
		w->t->base[p * w->t->page_size] = (uint8_t)(p & 0xff);
	return NULL;
}

int main(int argc, char **argv)
{
	size_t pages   = argc > 1 ? (size_t)strtoul(argv[1], NULL, 0) : 64;
	size_t writers = argc > 2 ? (size_t)strtoul(argv[2], NULL, 0) : 4;
	if (pages == 0)   pages = 1;
	if (writers == 0) writers = 1;

	long ps = sysconf(_SC_PAGESIZE);
	if (ps <= 0) { perror("sysconf"); return 1; }

	long fd = uffd_syscall(O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) {
		/* THE FALLBACK CASE. On this development box
		 * vm.unprivileged_userfaultfd = 0, so this is the branch that
		 * actually runs here , which is why it is written as a real
		 * result rather than an afterthought. */
		int e = errno;
		fprintf(stderr,
			"uffd_wp_probe: userfaultfd unavailable (%s).\n"
			"  This is a supported outcome, not a crash: a caller detects it\n"
			"  here and keeps whatever tracking path it already had.\n",
			strerror(e));
		if (e == EPERM) {
			fprintf(stderr,
				"  Cause on this system: unprivileged userfaultfd is disabled.\n"
				"  Check with:  cat /proc/sys/vm/unprivileged_userfaultfd\n"
				"  Test as root, or set vm.unprivileged_userfaultfd=1 (which has\n"
				"  its own security tradeoff , do not flip it casually on a\n"
				"  shared machine).\n");
		}
		return EXIT_UNSUPPORTED;
	}

	struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_PAGEFAULT_FLAG_WP };
	if (ioctl((int)fd, UFFDIO_API, &api) < 0) {
		fprintf(stderr, "uffd_wp_probe: UFFDIO_API failed (%s) , kernel too old for WP mode?\n",
			strerror(errno));
		close((int)fd);
		return EXIT_UNSUPPORTED;
	}
	if (!(api.features & UFFD_FEATURE_PAGEFAULT_FLAG_WP)) {
		fprintf(stderr, "uffd_wp_probe: kernel lacks UFFD_FEATURE_PAGEFAULT_FLAG_WP (needs >= 5.7)\n");
		close((int)fd);
		return EXIT_UNSUPPORTED;
	}

	size_t len = pages * (size_t)ps;
	uint8_t *base = mmap(NULL, len, PROT_READ | PROT_WRITE,
			      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (base == MAP_FAILED) { perror("mmap"); close((int)fd); return 1; }

	struct uffdio_register reg = {
		.range = { .start = (uint64_t)(uintptr_t)base, .len = len },
		.mode  = UFFDIO_REGISTER_MODE_WP,
	};
	if (ioctl((int)fd, UFFDIO_REGISTER, &reg) < 0) {
		fprintf(stderr, "uffd_wp_probe: UFFDIO_REGISTER(WP) failed (%s)\n", strerror(errno));
		munmap(base, len); close((int)fd);
		return EXIT_UNSUPPORTED;
	}

	/* Touch every page first: WP mode reports writes to PRESENT pages, so
	 * a never-faulted page would otherwise produce a MISSING fault we did
	 * not register for. */
	for (size_t p = 0; p < pages; p++) base[p * (size_t)ps] = 0;

	struct tracker t = {
		.uffd = (int)fd, .base = base, .page_size = (size_t)ps,
		.page_count = pages, .dirty = calloc(pages, 1),
	};
	pthread_mutex_init(&t.lock, NULL);
	if (!t.dirty) { fprintf(stderr, "oom\n"); return 1; }

	struct uffdio_writeprotect wp = {
		.range = { .start = (uint64_t)(uintptr_t)base, .len = len },
		.mode  = UFFDIO_WRITEPROTECT_MODE_WP,
	};
	if (ioctl((int)fd, UFFDIO_WRITEPROTECT, &wp) < 0) {
		fprintf(stderr, "uffd_wp_probe: UFFDIO_WRITEPROTECT failed (%s)\n", strerror(errno));
		return EXIT_UNSUPPORTED;
	}

	pthread_t handler;
	pthread_create(&handler, NULL, handler_thread, &t);

	/* Write to every SECOND page from several threads, so the expected
	 * dirty set is known exactly and concurrency is real. */
	pthread_t *ws = calloc(writers, sizeof *ws);
	struct writer_arg *wa = calloc(writers, sizeof *wa);
	size_t expected = 0;
	for (size_t p = 0; p < pages; p += 2) expected++;
	for (size_t i = 0; i < writers; i++) {
		wa[i] = (struct writer_arg){ &t, writers * 2, i * 2 };
		pthread_create(&ws[i], NULL, writer_thread, &wa[i]);
	}
	for (size_t i = 0; i < writers; i++) pthread_join(ws[i], NULL);

	/* Let the handler drain, then stop it. */
	usleep(200 * 1000);
	t.stop = 1;
	pthread_join(handler, NULL);

	int ok = 1;
	for (size_t p = 0; p < pages; p++) {
		int should = (p % 2 == 0);
		if (!!t.dirty[p] != should) {
			fprintf(stderr, "  page %zu: dirty=%d expected=%d\n", p, t.dirty[p], should);
			ok = 0;
		}
	}

	printf("uffd_wp_probe: %zu pages, %zu writer thread(s)\n", pages, writers);
	printf("  dirty pages recorded : %zu\n", t.dirty_count);
	printf("  expected             : %zu\n", expected);
	printf("  handler took a mutex and malloc'd per fault: yes (illegal under a signal handler)\n");
	printf("%s\n", ok ? "PASS: dirty set matches exactly" : "FAIL: dirty set mismatch");

	free(ws); free(wa); free(t.dirty);
	munmap(base, len);
	close((int)fd);
	return ok ? 0 : 1;
}
#endif /* UFFD_FEATURE_PAGEFAULT_FLAG_WP */
#endif /* __linux__ */
