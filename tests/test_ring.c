/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 * Standalone sanity + wrap-boundary test for backend/ring.c. No Vulkan, no
 * sockets - just push/pop round trips against a heap-allocated ring, sized
 * deliberately small so wrap paths (including the sub-header sliver case)
 * get exercised on every run instead of only under multi-GB load.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "../backend/ring.h"

static struct gbv_ring_hdr *make_ring(size_t total_bytes)
{
	void *mem = malloc(total_bytes);
	assert(mem);
	int rc = gbv_ring_init((struct gbv_ring_hdr *)mem, total_bytes);
	assert(rc == GBV_RING_OK);
	return (struct gbv_ring_hdr *)mem;
}

static void test_basic_roundtrip(void)
{
	struct gbv_ring_hdr *r = make_ring(sizeof(struct gbv_ring_hdr) + GBV_RING_MIN_BYTES + 1024);
	const char *msg = "hello-gbvgpu";
	int rc = gbv_ring_push(r, 42, 7, 100, msg, (gbv_u32)strlen(msg) + 1, NULL);
	assert(rc == GBV_RING_OK);

	struct gbv_cmd_header *ch;
	const void *payload;
	rc = gbv_ring_pop_peek(r, &ch, &payload);
	assert(rc == GBV_RING_OK);
	assert(ch->opcode == 42);
	assert(ch->resource_id == 7);
	assert(ch->fence == 100);
	assert(strcmp((const char *)payload, msg) == 0);
	ch->resource_id = 999; /* exercise the in-place resource-ID writeback */
	gbv_ring_pop_commit(r, ch);

	rc = gbv_ring_pop_peek(r, &ch, &payload);
	assert(rc == GBV_RING_ERR_EMPTY);

	free(r);
	printf("test_basic_roundtrip: OK\n");
}

/* Force many wraps with variable-size payloads and confirm every command
 * that comes out matches, in order, what was pushed. */
static void test_wrap_stress(void)
{
	size_t ring_bytes = GBV_RING_MIN_BYTES + 64; /* small: wraps constantly */
	struct gbv_ring_hdr *r = make_ring(sizeof(struct gbv_ring_hdr) + ring_bytes);
	enum { N = 5000 };
	gbv_u32 expect_opcode[N];
	gbv_u32 expect_len[N];
	unsigned char payload_buf[200];
	int produced = 0, consumed = 0;

	for (int i = 0; i < N; i++) {
		gbv_u32 len = (gbv_u32)(i % 61); /* 0..60 bytes, varies wrap alignment */
		for (gbv_u32 b = 0; b < len; b++)
			payload_buf[b] = (unsigned char)(i + b);
		int rc = gbv_ring_push(r, 1 + (gbv_u32)(i % 14), i, i, payload_buf, len, NULL);
		if (rc == GBV_RING_ERR_FULL) {
			/* Drain one and retry - simulates a real producer/consumer
			 * interleaving instead of requiring the whole stream to
			 * fit in the ring at once. */
			struct gbv_cmd_header *ch;
			const void *payload;
			int prc = gbv_ring_pop_peek(r, &ch, &payload);
			assert(prc == GBV_RING_OK);
			assert((int)ch->resource_id == consumed);
			assert(ch->opcode == expect_opcode[consumed]);
			assert(ch->size == expect_len[consumed]);
			for (gbv_u32 b = 0; b < ch->size; b++)
				assert(((const unsigned char *)payload)[b] == (unsigned char)(consumed + b));
			gbv_ring_pop_commit(r, ch);
			consumed++;
			i--; /* retry this push */
			continue;
		}
		assert(rc == GBV_RING_OK);
		expect_opcode[produced] = 1 + (gbv_u32)(i % 14);
		expect_len[produced] = len;
		produced++;
	}

	while (consumed < produced) {
		struct gbv_cmd_header *ch;
		const void *payload;
		int rc = gbv_ring_pop_peek(r, &ch, &payload);
		assert(rc == GBV_RING_OK);
		assert((int)ch->resource_id == consumed);
		assert(ch->opcode == expect_opcode[consumed]);
		assert(ch->size == expect_len[consumed]);
		for (gbv_u32 b = 0; b < ch->size; b++)
			assert(((const unsigned char *)payload)[b] == (unsigned char)(consumed + b));
		gbv_ring_pop_commit(r, ch);
		consumed++;
	}
	{
		struct gbv_cmd_header *ch;
		const void *payload;
		assert(gbv_ring_pop_peek(r, &ch, &payload) == GBV_RING_ERR_EMPTY);
	}

	free(r);
	printf("test_wrap_stress: OK (%d commands through a %zu-byte ring)\n", produced, ring_bytes);
}

static void test_oversized_rejected(void)
{
	struct gbv_ring_hdr *r = make_ring(sizeof(struct gbv_ring_hdr) + GBV_RING_MIN_BYTES + 512);
	static unsigned char big[GBV_RING_MIN_BYTES * 2]; /* well past this ring's slot capacity */
	int rc = gbv_ring_push(r, 1, 0, 0, big, sizeof(big), NULL);
	assert(rc == GBV_RING_ERR_TOO_BIG || rc == GBV_RING_ERR_FULL);
	free(r);
	printf("test_oversized_rejected: OK\n");
}

int main(void)
{
	test_basic_roundtrip();
	test_wrap_stress();
	test_oversized_rejected();
	printf("all ring tests passed\n");
	return 0;
}
