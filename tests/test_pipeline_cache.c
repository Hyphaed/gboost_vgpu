/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 *
 * GB-VGPU - acceptance test for the VkPipelineCache added 2026-08-20.
 *
 * Before that change vkCreateGraphicsPipelines was called with
 * VK_NULL_HANDLE as its cache argument and no VkPipelineCache existed
 * anywhere in the tree, so every CREATE_PIPELINE was a full shader compile
 * with no reuse in-run or across runs.
 *
 * Uses the REAL SPIR-V from tools/shaders/, not the fuzzer's magic-number-
 * plus-garbage stand-in: a pipeline that fails to compile never reaches the
 * cache, so a test built on fake shaders would pass while proving nothing.
 *
 * Drives gbv_vk_dispatch() directly - no socket, no daemon.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "../backend/vk_backend.h"

static int failures = 0;
static void check(int cond, const char *what)
{
	printf("%s: %s\n", cond ? "PASS" : "FAIL", what);
	if (!cond) failures++;
}

static void *read_file(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
	if (n <= 0) { fclose(f); return NULL; }
	void *b = malloc((size_t)n);
	if (fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
	fclose(f); *len = (size_t)n; return b;
}

static int dispatch(struct gbv_vk_ctx *ctx, gbv_u32 op, const void *payload,
		     gbv_u32 size, gbv_u64 *out_id)
{
	struct gbv_cmd_header hdr = {0};
	hdr.opcode = op;
	hdr.size = size;
	hdr.resource_id = 0;
	hdr.fence = 0;
	struct gbv_mem_table mem = {NULL, 0};
	return gbv_vk_dispatch(ctx, &mem, NULL, &hdr, payload, out_id);
}

/* Builds image -> vs -> fs -> pipeline with real shaders. Returns 0 on
 * success and writes the pipeline id. */
static int build_real_pipeline(struct gbv_vk_ctx *ctx, const char *vs_path,
				const char *fs_path, gbv_u64 *pipeline_id)
{
	gbv_u64 img = 0, vs = 0, fs = 0;

	struct gbv_cmd_create_image img_cmd = {256, 256, 1, GBV_FORMAT_RGBA8_UNORM,
					        GBV_IMAGE_USAGE_COLOR_TARGET, 1};
	if (dispatch(ctx, GBV_OP_CREATE_IMAGE, &img_cmd, sizeof(img_cmd), &img) != GBV_ERR_NONE)
		return -1;

	size_t vs_len = 0, fs_len = 0;
	void *vs_spirv = read_file(vs_path, &vs_len);
	void *fs_spirv = read_file(fs_path, &fs_len);
	if (!vs_spirv || !fs_spirv) { free(vs_spirv); free(fs_spirv); return -2; }

	struct gbv_cmd_create_shader vh = {(gbv_u32)vs_len, 1u};
	void *vp = malloc(sizeof(vh) + vs_len);
	memcpy(vp, &vh, sizeof(vh));
	memcpy((char *)vp + sizeof(vh), vs_spirv, vs_len);
	int rc = dispatch(ctx, GBV_OP_CREATE_SHADER, vp, (gbv_u32)(sizeof(vh) + vs_len), &vs);
	free(vp); free(vs_spirv);
	if (rc != GBV_ERR_NONE) { free(fs_spirv); return -3; }

	struct gbv_cmd_create_shader fh = {(gbv_u32)fs_len, 16u};
	void *fp = malloc(sizeof(fh) + fs_len);
	memcpy(fp, &fh, sizeof(fh));
	memcpy((char *)fp + sizeof(fh), fs_spirv, fs_len);
	rc = dispatch(ctx, GBV_OP_CREATE_SHADER, fp, (gbv_u32)(sizeof(fh) + fs_len), &fs);
	free(fp); free(fs_spirv);
	if (rc != GBV_ERR_NONE) return -4;

	struct gbv_cmd_create_pipeline pl = {vs, fs, 0};
	if (dispatch(ctx, GBV_OP_CREATE_PIPELINE, &pl, sizeof(pl), pipeline_id) != GBV_ERR_NONE)
		return -5;
	return 0;
}

static long file_size(const char *p)
{
	struct stat st;
	return stat(p, &st) == 0 ? (long)st.st_size : -1;
}

int main(int argc, char **argv)
{
	const char *vs = argc > 1 ? argv[1] : "tools/shaders/triangle.vert.spv";
	const char *fs = argc > 2 ? argv[2] : "tools/shaders/triangle.frag.spv";
	const char *cache = getenv("GB_VGPU_PIPELINE_CACHE");
	if (!cache) {
		fprintf(stderr, "test_pipeline_cache: set GB_VGPU_PIPELINE_CACHE to a writable path\n");
		return 2;
	}
	remove(cache);

	/* ── run 1: cold ────────────────────────────────────────────────── */
	struct gbv_vk_ctx *ctx = gbv_vk_init();
	if (!ctx) {
		fprintf(stderr, "test_pipeline_cache: gbv_vk_init failed (no Vulkan device?) - skipping\n");
		return 0;
	}
	gbv_u64 p1 = 0, p2 = 0;
	int rc = build_real_pipeline(ctx, vs, fs, &p1);
	if (rc != 0) {
		fprintf(stderr, "test_pipeline_cache: could not build a real pipeline (rc=%d) - "
				 "run from the repo root so tools/shaders/*.spv resolve\n", rc);
		gbv_vk_shutdown(ctx);
		return 2;
	}
	check(p1 != 0, "run 1: real pipeline created from tools/shaders SPIR-V");

	/* Same pipeline again in the SAME run: the driver should satisfy this
	 * from the in-memory cache rather than recompiling. We cannot observe
	 * the driver's internal hit counter portably, so this asserts the
	 * weaker but still meaningful property: it succeeds and is a distinct
	 * resource. */
	check(build_real_pipeline(ctx, vs, fs, &p2) == 0 && p2 != 0 && p2 != p1,
	       "run 1: identical pipeline built a second time, distinct resource id");

	gbv_vk_shutdown(ctx);

	long cold_size = file_size(cache);
	check(cold_size > 32, "run 1: cache written and larger than a bare 32-byte header");

	/* ── run 2: warm ────────────────────────────────────────────────── */
	ctx = gbv_vk_init();
	check(ctx != NULL, "run 2: init with an existing cache on disk");
	if (ctx) {
		gbv_u64 p3 = 0;
		check(build_real_pipeline(ctx, vs, fs, &p3) == 0 && p3 != 0,
		       "run 2: pipeline builds against the warm cache");
		gbv_vk_shutdown(ctx);
	}
	check(file_size(cache) >= cold_size, "run 2: cache preserved, not truncated");

	/* ── corrupt input must never be fatal ──────────────────────────── */
	FILE *f = fopen(cache, "wb");
	if (f) { fputs("junk", f); fclose(f); }
	ctx = gbv_vk_init();
	check(ctx != NULL, "truncated cache: init still succeeds");
	if (ctx) gbv_vk_shutdown(ctx);

	f = fopen(cache, "wb");
	if (f) {
		unsigned char garbage[64];
		for (int i = 0; i < 64; i++) garbage[i] = (unsigned char)(i * 7 + 13);
		fwrite(garbage, 1, sizeof(garbage), f);
		fclose(f);
	}
	ctx = gbv_vk_init();
	check(ctx != NULL, "wrong-device cache header: init still succeeds, starts cold");
	if (ctx) gbv_vk_shutdown(ctx);

	printf("\ntest_pipeline_cache: %d failure(s)\n", failures);
	return failures ? 1 : 0;
}
