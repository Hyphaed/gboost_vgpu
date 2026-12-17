/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 * GB-VGPU - fuzzer for gbv_vk_dispatch(). Per gb_vgpu_proto.md's untrusted-
 * input section, every field the ring carries is attacker-controlled from
 * the backend's point of view; this throws malformed opcodes/sizes/
 * resource_ids and out-of-bounds UPLOAD ranges directly at the dispatcher
 * (no ring framing involved - that's exercised separately by
 * tests/test_ring.c) and asserts the ONLY acceptable outcomes are:
 *   1. dispatch returns a value that is a real enum gbv_error, and
 *   2. the process is still alive to check that (no crash, no ASan/UBSan
 *      report) - this is what a fuzzer catches that a happy-path test can't.
 *
 * A run interleaves pure-garbage iterations with "valid-looking setup, then
 * one corrupted follow-up command" iterations, because a state-machine bug
 * (DRAW before BEGIN_PASS, PRESENT-ing an unrendered image, DESTROY of the
 * pass's own target) needs real resources on the table to be reachable at
 * all - garbage-from-a-blank-slate mostly just exercises BAD_OPCODE/BAD_SIZE.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "../backend/vk_backend.h"

static unsigned g_seed;
static gbv_u32 rnd(void) { g_seed = g_seed * 1103515245u + 12345u; return g_seed; }
static gbv_u32 rnd_range(gbv_u32 lo, gbv_u32 hi) { return lo + (hi > lo ? rnd() % (hi - lo) : 0); }

static int is_valid_error_code(int e)
{
	return e >= GBV_ERR_NONE && e <= GBV_ERR_BAD_STATE;
}

/* Fires one command at the dispatcher with a fully attacker-shaped header +
 * payload buffer (payload bytes are random garbage unless the caller
 * pre-filled them with a real struct before calling). */
static void fire(struct gbv_vk_ctx *ctx, const struct gbv_mem_table *mem,
		  gbv_u32 opcode, gbv_u64 resource_id, gbv_u64 fence,
		  const void *payload, gbv_u32 size, gbv_u64 *out_id)
{
	struct gbv_cmd_header hdr;
	hdr.opcode = opcode;
	hdr.size = size;
	hdr.resource_id = resource_id;
	hdr.fence = fence;
	/* out_id NULL is intentionally exercised here - a caller not wanting
	 * dispatch's out-param is the common case for most opcodes, and
	 * gbv_vk_dispatch documents NULL as accepted for exactly this reason
	 * (this is what fuzz_dispatch found missing before vk_backend.c added
	 * the NULL guard). */
	int rc = gbv_vk_dispatch(ctx, mem, NULL /* no file output while fuzzing */,
				  &hdr, payload, out_id);
	assert(is_valid_error_code(rc));
}

/* One "valid-looking" chain: image -> vs/fs shaders -> pipeline -> begin ->
 * draw -> end -> present. Mirrors tools/gbvgpu-triangle.c's happy path so
 * the fuzzer can reach BEGIN_PASS/DRAW/PRESENT's state checks, then hands
 * back the ids so the caller can corrupt the NEXT step. Best-effort: any
 * step can legitimately fail (e.g. resource table full from a prior
 * iteration) - that's fine, we only assert on validity of the return code,
 * same as fire(). */
struct chain_ids { gbv_u64 image, vs, fs, pipeline; };

static struct chain_ids build_valid_chain(struct gbv_vk_ctx *ctx, const struct gbv_mem_table *mem)
{
	struct chain_ids ids = {0, 0, 0, 0};
	struct gbv_cmd_create_image img = {8, 8, 1, GBV_FORMAT_RGBA8_UNORM, GBV_IMAGE_USAGE_COLOR_TARGET, 1};
	fire(ctx, mem, GBV_OP_CREATE_IMAGE, 0, 0, &img, sizeof(img), &ids.image);

	/* Minimal valid SPIR-V-shaped garbage: op_create_shader only checks
	 * size/4==0 and nonzero length before handing bytes to
	 * vkCreateShaderModule, which will itself reject non-SPIR-V - that
	 * rejection (GBV_ERR_BACKEND_FAULT) is a perfectly valid fuzz outcome,
	 * we don't need a real compiled shader to exercise this path's
	 * bounds-checking. */
	unsigned char fake_spirv[64];
	for (int i = 0; i < 64; i++) fake_spirv[i] = (unsigned char)rnd();
	*(gbv_u32 *)fake_spirv = 0x07230203u; /* SPIR-V magic, so it at least looks right */
	struct gbv_cmd_create_shader vs_hdr = {64, 1u /* VK_SHADER_STAGE_VERTEX_BIT */};
	unsigned char vs_payload[sizeof(vs_hdr) + 64];
	memcpy(vs_payload, &vs_hdr, sizeof(vs_hdr));
	memcpy(vs_payload + sizeof(vs_hdr), fake_spirv, 64);
	fire(ctx, mem, GBV_OP_CREATE_SHADER, 0, 0, vs_payload, sizeof(vs_payload), &ids.vs);

	struct gbv_cmd_create_shader fs_hdr = {64, 16u /* VK_SHADER_STAGE_FRAGMENT_BIT */};
	unsigned char fs_payload[sizeof(fs_hdr) + 64];
	memcpy(fs_payload, &fs_hdr, sizeof(fs_hdr));
	memcpy(fs_payload + sizeof(fs_hdr), fake_spirv, 64);
	fire(ctx, mem, GBV_OP_CREATE_SHADER, 0, 0, fs_payload, sizeof(fs_payload), &ids.fs);

	struct gbv_cmd_create_pipeline pl = {ids.vs, ids.fs, 0};
	fire(ctx, mem, GBV_OP_CREATE_PIPELINE, 0, 0, &pl, sizeof(pl), &ids.pipeline);

	struct gbv_cmd_begin_pass bp = {ids.image, 0, {0.f, 0.f, 0.f, 1.f}};
	fire(ctx, mem, GBV_OP_BEGIN_PASS, 0, 0, &bp, sizeof(bp), NULL);

	struct gbv_cmd_draw dr = {ids.pipeline, 3, 1, 0, 0};
	fire(ctx, mem, GBV_OP_DRAW, 0, 0, &dr, sizeof(dr), NULL);

	fire(ctx, mem, GBV_OP_END_PASS, 0, 0, NULL, 0, NULL);

	struct gbv_cmd_present pr = {ids.image, 0};
	fire(ctx, mem, GBV_OP_PRESENT, 0, 42, &pr, sizeof(pr), NULL);
	return ids;
}

int main(int argc, char **argv)
{
	g_seed = (argc > 1) ? (unsigned)strtoul(argv[1], NULL, 10) : 0xC0FFEEu;
	int iterations = (argc > 2) ? atoi(argv[2]) : 20000;

	struct gbv_vk_ctx *ctx = gbv_vk_init();
	if (!ctx) {
		fprintf(stderr, "fuzz_dispatch: gbv_vk_init failed (no Vulkan device?) - skipping\n");
		return 0; /* not a fuzz failure - environment has no GPU */
	}
	printf("fuzz_dispatch: bound to %s, seed=%u, iterations=%d\n",
	       gbv_vk_device_name(ctx), g_seed, iterations);

	unsigned char ram[65536];
	for (size_t i = 0; i < sizeof(ram); i++) ram[i] = (unsigned char)rnd();
	struct gbv_mem_table mem = {ram, sizeof(ram)};

	unsigned char garbage[512];
	gbv_u64 unused_id;

	int chains_built = 0;
	for (int i = 0; i < iterations; i++) {
		if (rnd() % 5 == 0) {
			/* Build a real chain, then corrupt the very next command against
			 * live resource ids - this is what exercises the state checks. */
			struct chain_ids ids = build_valid_chain(ctx, &mem);
			chains_built++;
			gbv_u32 corrupt_size = rnd_range(0, sizeof(garbage));
			for (gbv_u32 b = 0; b < corrupt_size; b++) garbage[b] = (unsigned char)rnd();
			gbv_u32 opcode = rnd() % 20; /* spans valid + invalid opcode range */
			gbv_u64 target_id = (rnd() % 2) ? ids.image : (gbv_u64)rnd();
			fire(ctx, &mem, opcode, target_id, rnd(), garbage, corrupt_size, &unused_id);
		} else {
			/* Pure garbage from a blank slate. */
			gbv_u32 opcode = rnd() % 4096;          /* mostly BAD_OPCODE */
			gbv_u64 resource_id = rnd();
			gbv_u64 fence = rnd();
			gbv_u32 size = rnd_range(0, sizeof(garbage));
			for (gbv_u32 b = 0; b < size; b++) garbage[b] = (unsigned char)rnd();
			fire(ctx, &mem, opcode, resource_id, fence, garbage, size, &unused_id);
		}
		if (i % 5000 == 0)
			printf("  %d/%d (chains_built=%d)\n", i, iterations, chains_built);
	}

	gbv_vk_shutdown(ctx);
	printf("fuzz_dispatch: %d iterations, %d chains, no crash, all return codes valid\n",
	       iterations, chains_built);
	return 0;
}
