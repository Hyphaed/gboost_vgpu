/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 *
 * GB-VGPU - covers the generation-tagged resource handles introduced
 * 2026-08-20, which replaced a linear scan over all GBV_MAX_RESOURCES
 * (4096) entries on every lookup with a direct index.
 *
 * The property that must not regress is the one the OLD scheme got right by
 * accident: it handed out `++next_id`, so ids were never reused and a stale
 * handle simply stopped matching. A naive slot-index scheme would have
 * traded that away for speed. These tests assert we kept both.
 *
 * Drives gbv_vk_dispatch() directly - no socket, no daemon.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../backend/vk_backend.h"

static int failures = 0;
static void check(int cond, const char *what)
{
	printf("%s: %s\n", cond ? "PASS" : "FAIL", what);
	if (!cond) failures++;
}

static int dispatch(struct gbv_vk_ctx *ctx, gbv_u32 op, gbv_u64 resource_id,
		     const void *payload, gbv_u32 size, gbv_u64 *out_id)
{
	struct gbv_cmd_header hdr = {0};
	hdr.opcode = op;
	hdr.size = size;
	hdr.resource_id = resource_id;
	hdr.fence = 0;
	struct gbv_mem_table mem = {NULL, 0};
	return gbv_vk_dispatch(ctx, &mem, NULL, &hdr, payload, out_id);
}

static gbv_u64 make_image(struct gbv_vk_ctx *ctx)
{
	struct gbv_cmd_create_image c = {64, 64, 1, GBV_FORMAT_RGBA8_UNORM,
					  GBV_IMAGE_USAGE_COLOR_TARGET, 1};
	gbv_u64 id = 0;
	if (dispatch(ctx, GBV_OP_CREATE_IMAGE, 0, &c, sizeof(c), &id) != GBV_ERR_NONE)
		return 0;
	return id;
}

int main(void)
{
	struct gbv_vk_ctx *ctx = gbv_vk_init();
	if (!ctx) {
		fprintf(stderr, "test_res_handles: gbv_vk_init failed (no Vulkan device?) - skipping\n");
		return 0;
	}

	/* ── the core stale-handle property ─────────────────────────────── */
	gbv_u64 a = make_image(ctx);
	check(a != 0, "create: handle is non-zero");

	check(dispatch(ctx, GBV_OP_DESTROY, a, NULL, 0, NULL) == GBV_ERR_NONE,
	       "destroy: the live handle resolves");

	check(dispatch(ctx, GBV_OP_DESTROY, a, NULL, 0, NULL) == GBV_ERR_UNKNOWN_RESOURCE,
	       "destroy again: the SAME handle is now stale, not silently accepted");

	/* The freed slot is the first free one, so this re-alloc lands in it.
	 * The handle must differ, or the old one would resolve to the new
	 * resource - the exact aliasing this design prevents. */
	gbv_u64 b = make_image(ctx);
	check(b != 0, "re-create: succeeds");
	check(b != a, "re-create: reusing the slot yields a DIFFERENT handle");
	check((b & 0xFFFFFFFFu) == (a & 0xFFFFFFFFu),
	       "re-create: same slot index (so the generation half is what changed)");
	check((b >> 32) != (a >> 32), "re-create: generation half advanced");

	check(dispatch(ctx, GBV_OP_DESTROY, a, NULL, 0, NULL) == GBV_ERR_UNKNOWN_RESOURCE,
	       "the old handle STILL does not resolve to the slot's new occupant");

	/* ── malformed handles must fail closed, not index out of bounds ── */
	check(dispatch(ctx, GBV_OP_DESTROY, 0, NULL, 0, NULL) == GBV_ERR_UNKNOWN_RESOURCE,
	       "handle 0 is invalid");
	check(dispatch(ctx, GBV_OP_DESTROY, 0xFFFFFFFFull, NULL, 0, NULL) == GBV_ERR_UNKNOWN_RESOURCE,
	       "index half far past the table is refused, not read out of bounds");
	check(dispatch(ctx, GBV_OP_DESTROY, ((gbv_u64)1 << 32), NULL, 0, NULL) == GBV_ERR_UNKNOWN_RESOURCE,
	       "generation set but index half zero is refused");
	check(dispatch(ctx, GBV_OP_DESTROY, 0xDEADBEEFDEADBEEFull, NULL, 0, NULL) == GBV_ERR_UNKNOWN_RESOURCE,
	       "arbitrary garbage handle is refused");

	/* ── wrong-kind lookup still distinguished from unknown ─────────── */
	gbv_u64 img = make_image(ctx);
	struct gbv_cmd_draw dr = {img /* an IMAGE handle where a PIPELINE is wanted */, 3, 1, 0, 0};
	int rc = dispatch(ctx, GBV_OP_DRAW, 0, &dr, sizeof(dr), NULL);
	check(rc == GBV_ERR_UNKNOWN_RESOURCE || rc == GBV_ERR_BAD_STATE,
	       "a valid handle of the wrong resource kind is rejected with a real error code");

	gbv_vk_shutdown(ctx);
	printf("\ntest_res_handles: %d failure(s)\n", failures);
	return failures ? 1 : 0;
}
