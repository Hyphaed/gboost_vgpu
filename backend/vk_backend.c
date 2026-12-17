/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * GB-VGPU - host Vulkan backend. See vk_backend.h for the v0 scope note
 * (single render-pass format, synchronous per-batch submission).
 */
#include "vk_backend.h"
#include <vulkan/vulkan.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum gbv_res_type { RES_FREE = 0, RES_IMAGE, RES_SHADER, RES_PIPELINE, RES_BUFFER };

struct gbv_res_image {
	VkImage image;
	VkDeviceMemory memory;
	VkImageView view;
	VkFramebuffer fb;      /* lazily created on first BEGIN_PASS targeting this image */
	gbv_u32 w, h;
	int ever_rendered;     /* set once an END_PASS on this image has completed */
};

struct gbv_res_shader {
	VkShaderModule module;
	VkShaderStageFlagBits stage;
};

struct gbv_res_pipeline {
	VkPipeline pipeline;
	VkPipelineLayout layout;
};

struct gbv_res_buffer {
	VkBuffer buffer;
	VkDeviceMemory memory;
	VkDeviceSize size;
	void *mapped; /* persistently mapped, host-visible+coherent (v0: always) */
};

struct gbv_resource {
	gbv_u64 id;
	/* Bumped on FREE, never on alloc, so a handle naming this slot stops
	 * resolving the moment the resource behind it is destroyed. See
	 * res_make_handle() for the encoding. */
	gbv_u32 generation;
	enum gbv_res_type type;
	union {
		struct gbv_res_image image;
		struct gbv_res_shader shader;
		struct gbv_res_pipeline pipeline;
		struct gbv_res_buffer buffer;
	} u;
};

struct gbv_vk_ctx {
	VkInstance instance;
	VkPhysicalDevice phys;
	VkPhysicalDeviceMemoryProperties mem_props;
	VkPhysicalDeviceProperties phys_props;
	VkDevice dev;
	gbv_u32 queue_family;
	VkQueue queue;
	VkCommandPool pool;
	VkCommandBuffer cmd;
	VkFence fence;
	VkRenderPass render_pass; /* v0: single format, see header */

	/* Pipeline cache. Before this existed every CREATE_PIPELINE was a full
	 * shader compile - vkCreateGraphicsPipelines was called with
	 * VK_NULL_HANDLE here. The guest workload this backend exists for (a
	 * macOS WindowServer redrawing) recreates similar pipelines constantly,
	 * so both the in-run dedupe and the across-run warm start matter. */
	VkPipelineCache pipeline_cache;
	char pipeline_cache_path[512];   /* empty => persistence disabled */
	gbv_u32 pipelines_created;       /* counts CREATE_PIPELINE that reached the driver */
	size_t pipeline_cache_load_size; /* bytes accepted at init, for the shutdown report */

	struct gbv_resource res[GBV_MAX_RESOURCES];
	gbv_u64 next_id; /* allocation counter only , handles come from res_make_handle() */

	int in_pass;
	gbv_u64 pass_target_id;
	gbv_u32 pass_w, pass_h;

	gbv_u32 frame_counter;
};

/* ---------------------------------------------------------------------
 * Resource table - generation-tagged slot handles, O(1) lookup.
 *
 * Was a linear scan over all GBV_MAX_RESOURCES (4096) entries on every
 * lookup, and every dispatched command does at least one. The old scheme
 * handed out `++next_id`, which was monotonic and therefore already safe
 * against stale handles (a freed id simply stopped matching) - that safety
 * is the property this must not lose while making lookup a direct index.
 *
 * Handle layout:  (generation << 32) | (slot_index + 1)
 *
 * The +1 keeps handle 0 permanently invalid, which callers already rely on
 * (res_find special-cases it and every CREATE_* out-param is zeroed on
 * failure). Generation starts at 1 and skips 0 on wrap, so no live handle
 * can ever be all-zero in both halves.
 * ------------------------------------------------------------------- */

#define GBV_HANDLE_INDEX_MASK 0xFFFFFFFFull

static gbv_u64 res_make_handle(gbv_u32 slot_index, gbv_u32 generation)
{
	return ((gbv_u64)generation << 32) | (gbv_u64)(slot_index + 1u);
}

/* Returns the slot this handle names, or NULL when the handle is malformed,
 * out of range, stale (generation mismatch), or names a free slot. */
static struct gbv_resource *res_slot_from_handle(struct gbv_vk_ctx *ctx, gbv_u64 id)
{
	gbv_u64 raw_index = id & GBV_HANDLE_INDEX_MASK;
	if (raw_index == 0)
		return NULL; /* handle 0, or a handle with a zeroed index half */
	gbv_u64 index = raw_index - 1u;
	if (index >= (gbv_u64)GBV_MAX_RESOURCES)
		return NULL;

	struct gbv_resource *r = &ctx->res[index];
	if (r->type == RES_FREE)
		return NULL;
	if (r->generation != (gbv_u32)(id >> 32))
		return NULL; /* stale: this slot has been reused since */
	return r;
}

static struct gbv_resource *res_alloc(struct gbv_vk_ctx *ctx, enum gbv_res_type type, gbv_u64 *out_id)
{
	for (int i = 0; i < GBV_MAX_RESOURCES; i++) {
		if (ctx->res[i].type == RES_FREE) {
			gbv_u32 gen = ctx->res[i].generation;
			if (gen == 0)
				gen = 1; /* first use of this slot */
			memset(&ctx->res[i], 0, sizeof(ctx->res[i]));
			ctx->res[i].generation = gen;
			ctx->res[i].id = res_make_handle((gbv_u32)i, gen);
			ctx->res[i].type = type;
			ctx->next_id++; /* retained purely as an allocation counter */
			*out_id = ctx->res[i].id;
			return &ctx->res[i];
		}
	}
	return NULL; /* table full - caller reports GBV_ERR_OOM */
}

static struct gbv_resource *res_find(struct gbv_vk_ctx *ctx, gbv_u64 id, enum gbv_res_type type)
{
	struct gbv_resource *r = res_slot_from_handle(ctx, id);
	if (!r)
		return NULL;
	if (type != RES_FREE && r->type != type)
		return NULL; /* right handle, wrong kind of resource */
	return r;
}

/* ---------------------------------------------------------------------
 * Device init
 * ------------------------------------------------------------------- */

static gbv_u32 find_memory_type(const struct gbv_vk_ctx *ctx, gbv_u32 type_bits, VkMemoryPropertyFlags want)
{
	for (gbv_u32 i = 0; i < ctx->mem_props.memoryTypeCount; i++) {
		if ((type_bits & (1u << i)) &&
		    (ctx->mem_props.memoryTypes[i].propertyFlags & want) == want)
			return i;
	}
	return UINT32_MAX;
}

/* ---------------------------------------------------------------------
 * Pipeline cache
 *
 * Two wins, and they are separate: passing a non-NULL VkPipelineCache to
 * vkCreateGraphicsPipelines lets the driver dedupe identical pipelines
 * within a run, and persisting the blob gives the next run a warm start.
 *
 * The blob is UNTRUSTED input on load. It is a file on disk that may have
 * been written by a different driver, a different GPU, or a half-finished
 * previous shutdown. Vulkan puts a header on it precisely so this can be
 * checked (VkPipelineCacheHeaderVersionOne): validate vendor/device ID and
 * the pipeline-cache UUID against the device we actually bound to before
 * handing anything to the driver. A mismatch is normal (new driver), not an
 * error, and must never be fatal.
 * ------------------------------------------------------------------- */

/* Vulkan 1.0 pipeline cache header, little-endian on every platform Vulkan
 * targets. Declared here rather than using the VkPipelineCacheHeaderVersionOne
 * struct so the field offsets are explicit at the point of validation. */
#define GBV_PC_HEADER_BYTES 32u
#define GBV_PC_HEADER_VERSION_ONE 1u

static gbv_u32 gbv_rd32(const gbv_u8 *p)
{
	return (gbv_u32)p[0] | ((gbv_u32)p[1] << 8) | ((gbv_u32)p[2] << 16) | ((gbv_u32)p[3] << 24);
}

/* Where the blob lives. $GB_VGPU_PIPELINE_CACHE wins; otherwise
 * $XDG_CACHE_HOME (or $HOME/.cache) - never a hardcoded absolute path. Sets
 * ctx->pipeline_cache_path to "" when no location can be derived, which
 * disables persistence without disabling the in-run cache. */
static void pipeline_cache_resolve_path(struct gbv_vk_ctx *ctx)
{
	ctx->pipeline_cache_path[0] = 0;

	const char *explicit_path = getenv("GB_VGPU_PIPELINE_CACHE");
	if (explicit_path && *explicit_path) {
		snprintf(ctx->pipeline_cache_path, sizeof(ctx->pipeline_cache_path),
			 "%s", explicit_path);
		return;
	}

	const char *xdg = getenv("XDG_CACHE_HOME");
	const char *home = getenv("HOME");
	char dir[400];
	if (xdg && *xdg)
		snprintf(dir, sizeof(dir), "%s/greenboost-vgpu", xdg);
	else if (home && *home)
		snprintf(dir, sizeof(dir), "%s/.cache/greenboost-vgpu", home);
	else
		return; /* no writable location we can name - stay in-memory only */

	/* Best-effort: if the directory cannot be created, persistence is simply
	 * off. mkdir failing is not a reason to refuse to render. */
	if (mkdir(dir, 0755) != 0 && errno != EEXIST)
		return;

	snprintf(ctx->pipeline_cache_path, sizeof(ctx->pipeline_cache_path),
		 "%s/pipeline_cache.bin", dir);
}

/* Reads the blob and returns it only if its header matches this device.
 * *out_size is set to the accepted size; caller frees. NULL => start cold. */
static void *pipeline_cache_load_blob(struct gbv_vk_ctx *ctx, size_t *out_size)
{
	*out_size = 0;
	if (!ctx->pipeline_cache_path[0])
		return NULL;

	FILE *f = fopen(ctx->pipeline_cache_path, "rb");
	if (!f)
		return NULL; /* first run - normal */

	if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
	long len = ftell(f);
	if (len < (long)GBV_PC_HEADER_BYTES) {
		/* Truncated or empty: a previous shutdown died mid-write. Not an
		 * error worth shouting about, but do not hand it to the driver. */
		fprintf(stderr, "gb-vgpu: pipeline cache too small (%ld bytes), ignoring\n", len);
		fclose(f);
		return NULL;
	}
	if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }

	void *buf = malloc((size_t)len);
	if (!buf) { fclose(f); return NULL; }
	size_t got = fread(buf, 1, (size_t)len, f);
	fclose(f);
	if (got != (size_t)len) {
		free(buf);
		return NULL;
	}

	const gbv_u8 *h = (const gbv_u8 *)buf;
	gbv_u32 header_size = gbv_rd32(h + 0);
	gbv_u32 header_ver  = gbv_rd32(h + 4);
	gbv_u32 vendor_id   = gbv_rd32(h + 8);
	gbv_u32 device_id   = gbv_rd32(h + 12);

	int ok = header_size >= GBV_PC_HEADER_BYTES
	      && header_size <= (gbv_u32)len
	      && header_ver == GBV_PC_HEADER_VERSION_ONE
	      && vendor_id == ctx->phys_props.vendorID
	      && device_id == ctx->phys_props.deviceID
	      && memcmp(h + 16, ctx->phys_props.pipelineCacheUUID, VK_UUID_SIZE) == 0;

	if (!ok) {
		/* Different GPU or a driver update. Expected, not a failure. */
		fprintf(stderr, "gb-vgpu: pipeline cache does not match this device/driver, starting cold\n");
		free(buf);
		return NULL;
	}

	*out_size = (size_t)len;
	return buf;
}

static void pipeline_cache_init(struct gbv_vk_ctx *ctx)
{
	pipeline_cache_resolve_path(ctx);

	size_t blob_size = 0;
	void *blob = pipeline_cache_load_blob(ctx, &blob_size);

	VkPipelineCacheCreateInfo pcci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
	pcci.initialDataSize = blob_size;
	pcci.pInitialData = blob;

	if (vkCreatePipelineCache(ctx->dev, &pcci, NULL, &ctx->pipeline_cache) != VK_SUCCESS) {
		/* Retry cold before giving up: a driver that rejects the blob despite
		 * a matching header should still get us an empty cache. */
		ctx->pipeline_cache = VK_NULL_HANDLE;
		pcci.initialDataSize = 0;
		pcci.pInitialData = NULL;
		if (vkCreatePipelineCache(ctx->dev, &pcci, NULL, &ctx->pipeline_cache) != VK_SUCCESS)
			ctx->pipeline_cache = VK_NULL_HANDLE; /* run without one */
		blob_size = 0;
	}
	ctx->pipeline_cache_load_size = blob_size;
	free(blob);
}

/* Write the blob back via a temp file + rename, so an interrupted shutdown
 * cannot leave a half-written cache that the next run has to detect. */
static void pipeline_cache_save(struct gbv_vk_ctx *ctx)
{
	if (ctx->pipeline_cache == VK_NULL_HANDLE || !ctx->pipeline_cache_path[0])
		return;

	size_t size = 0;
	if (vkGetPipelineCacheData(ctx->dev, ctx->pipeline_cache, &size, NULL) != VK_SUCCESS || size == 0)
		return;

	void *buf = malloc(size);
	if (!buf)
		return;
	if (vkGetPipelineCacheData(ctx->dev, ctx->pipeline_cache, &size, buf) != VK_SUCCESS) {
		free(buf);
		return;
	}

	char tmp[sizeof(ctx->pipeline_cache_path) + 8];
	snprintf(tmp, sizeof(tmp), "%s.tmp", ctx->pipeline_cache_path);
	FILE *f = fopen(tmp, "wb");
	if (!f) { free(buf); return; }
	size_t wrote = fwrite(buf, 1, size, f);
	int flushed = (fflush(f) == 0);
	fclose(f);
	free(buf);

	if (wrote != size || !flushed) {
		remove(tmp);
		return;
	}
	if (rename(tmp, ctx->pipeline_cache_path) != 0)
		remove(tmp);

	fprintf(stderr, "gb-vgpu: pipeline cache %zu bytes (loaded %zu, %u pipeline(s) created this run)\n",
		size, ctx->pipeline_cache_load_size, ctx->pipelines_created);
}

static int create_render_pass(struct gbv_vk_ctx *ctx)
{
	VkAttachmentDescription color = {0};
	color.format = VK_FORMAT_R8G8B8A8_UNORM;
	color.samples = VK_SAMPLE_COUNT_1_BIT;
	color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	color.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

	VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
	VkSubpassDescription subpass = {0};
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = 1;
	subpass.pColorAttachments = &ref;

	VkSubpassDependency dep = {0};
	dep.srcSubpass = VK_SUBPASS_EXTERNAL;
	dep.dstSubpass = 0;
	dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	dep.srcAccessMask = 0;
	dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

	VkRenderPassCreateInfo rpi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
	rpi.attachmentCount = 1;
	rpi.pAttachments = &color;
	rpi.subpassCount = 1;
	rpi.pSubpasses = &subpass;
	rpi.dependencyCount = 1;
	rpi.pDependencies = &dep;

	return vkCreateRenderPass(ctx->dev, &rpi, NULL, &ctx->render_pass) == VK_SUCCESS ? 0 : -1;
}

struct gbv_vk_ctx *gbv_vk_init(void)
{
	struct gbv_vk_ctx *ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return NULL;
	ctx->next_id = 0;

	VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
	app.pApplicationName = "greenboost-vgpud";
	app.apiVersion = VK_API_VERSION_1_2;

	VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	ici.pApplicationInfo = &app;
	if (vkCreateInstance(&ici, NULL, &ctx->instance) != VK_SUCCESS) {
		fprintf(stderr, "gbv_vk_init: vkCreateInstance failed\n");
		free(ctx);
		return NULL;
	}

	gbv_u32 dev_count = 0;
	vkEnumeratePhysicalDevices(ctx->instance, &dev_count, NULL);
	if (dev_count == 0) {
		fprintf(stderr, "gbv_vk_init: no Vulkan physical devices\n");
		goto fail_instance;
	}
	VkPhysicalDevice *devs = calloc(dev_count, sizeof(*devs));
	vkEnumeratePhysicalDevices(ctx->instance, &dev_count, devs);

	ctx->phys = devs[0];
	for (gbv_u32 i = 0; i < dev_count; i++) {
		VkPhysicalDeviceProperties p;
		vkGetPhysicalDeviceProperties(devs[i], &p);
		if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
			ctx->phys = devs[i];
			break;
		}
	}
	free(devs);
	vkGetPhysicalDeviceProperties(ctx->phys, &ctx->phys_props);
	vkGetPhysicalDeviceMemoryProperties(ctx->phys, &ctx->mem_props);

	gbv_u32 qf_count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(ctx->phys, &qf_count, NULL);
	VkQueueFamilyProperties *qfs = calloc(qf_count, sizeof(*qfs));
	vkGetPhysicalDeviceQueueFamilyProperties(ctx->phys, &qf_count, qfs);
	ctx->queue_family = UINT32_MAX;
	for (gbv_u32 i = 0; i < qf_count; i++) {
		if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
			ctx->queue_family = i;
			break;
		}
	}
	free(qfs);
	if (ctx->queue_family == UINT32_MAX) {
		fprintf(stderr, "gbv_vk_init: no graphics-capable queue family\n");
		goto fail_instance;
	}

	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
	qci.queueFamilyIndex = ctx->queue_family;
	qci.queueCount = 1;
	qci.pQueuePriorities = &prio;

	VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &qci;
	if (vkCreateDevice(ctx->phys, &dci, NULL, &ctx->dev) != VK_SUCCESS) {
		fprintf(stderr, "gbv_vk_init: vkCreateDevice failed\n");
		goto fail_instance;
	}
	vkGetDeviceQueue(ctx->dev, ctx->queue_family, 0, &ctx->queue);

	VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
	pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	pci.queueFamilyIndex = ctx->queue_family;
	if (vkCreateCommandPool(ctx->dev, &pci, NULL, &ctx->pool) != VK_SUCCESS)
		goto fail_device;

	VkCommandBufferAllocateInfo cbai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
	cbai.commandPool = ctx->pool;
	cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	cbai.commandBufferCount = 1;
	if (vkAllocateCommandBuffers(ctx->dev, &cbai, &ctx->cmd) != VK_SUCCESS)
		goto fail_pool;

	VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	if (vkCreateFence(ctx->dev, &fci, NULL, &ctx->fence) != VK_SUCCESS)
		goto fail_pool;

	if (create_render_pass(ctx) != 0)
		goto fail_pool;

	/* After the device exists and phys_props is populated - the loader
	 * validates the on-disk blob against both. Never fails init: a backend
	 * that cannot cache still renders correctly, just slower. */
	pipeline_cache_init(ctx);

	return ctx;

fail_pool:
	vkDestroyCommandPool(ctx->dev, ctx->pool, NULL);
fail_device:
	vkDestroyDevice(ctx->dev, NULL);
fail_instance:
	vkDestroyInstance(ctx->instance, NULL);
	free(ctx);
	return NULL;
}

const char *gbv_vk_device_name(const struct gbv_vk_ctx *ctx)
{
	return ctx->phys_props.deviceName;
}

static void destroy_resource(struct gbv_vk_ctx *ctx, struct gbv_resource *r)
{
	switch (r->type) {
	case RES_IMAGE:
		if (r->u.image.fb) vkDestroyFramebuffer(ctx->dev, r->u.image.fb, NULL);
		if (r->u.image.view) vkDestroyImageView(ctx->dev, r->u.image.view, NULL);
		if (r->u.image.image) vkDestroyImage(ctx->dev, r->u.image.image, NULL);
		if (r->u.image.memory) vkFreeMemory(ctx->dev, r->u.image.memory, NULL);
		break;
	case RES_SHADER:
		if (r->u.shader.module) vkDestroyShaderModule(ctx->dev, r->u.shader.module, NULL);
		break;
	case RES_PIPELINE:
		if (r->u.pipeline.pipeline) vkDestroyPipeline(ctx->dev, r->u.pipeline.pipeline, NULL);
		if (r->u.pipeline.layout) vkDestroyPipelineLayout(ctx->dev, r->u.pipeline.layout, NULL);
		break;
	case RES_BUFFER:
		if (r->u.buffer.mapped) vkUnmapMemory(ctx->dev, r->u.buffer.memory);
		if (r->u.buffer.buffer) vkDestroyBuffer(ctx->dev, r->u.buffer.buffer, NULL);
		if (r->u.buffer.memory) vkFreeMemory(ctx->dev, r->u.buffer.memory, NULL);
		break;
	case RES_FREE:
		break;
	}
	r->type = RES_FREE;
	/* Retire every handle that named this slot. Bumping on FREE (not on
	 * alloc) is what makes a stale handle detectable: the slot may be
	 * reused immediately afterwards, and the next occupant must not answer
	 * to the previous one's id. Skip 0 on wrap so a live slot's generation
	 * half is never all-zero - see res_make_handle(). At 2^32 frees per
	 * slot this is unreachable in practice, but "unreachable in practice"
	 * is exactly how the fake-pointer wrap bug in greenboost_netc.c got
	 * there, so it is handled rather than asserted away. */
	if (++r->generation == 0)
		r->generation = 1;
}

void gbv_vk_shutdown(struct gbv_vk_ctx *ctx)
{
	if (!ctx)
		return;
	vkDeviceWaitIdle(ctx->dev);
	pipeline_cache_save(ctx);
	if (ctx->pipeline_cache != VK_NULL_HANDLE)
		vkDestroyPipelineCache(ctx->dev, ctx->pipeline_cache, NULL);
	for (int i = 0; i < GBV_MAX_RESOURCES; i++)
		if (ctx->res[i].type != RES_FREE)
			destroy_resource(ctx, &ctx->res[i]);
	vkDestroyRenderPass(ctx->dev, ctx->render_pass, NULL);
	vkDestroyFence(ctx->dev, ctx->fence, NULL);
	vkDestroyCommandPool(ctx->dev, ctx->pool, NULL);
	vkDestroyDevice(ctx->dev, NULL);
	vkDestroyInstance(ctx->instance, NULL);
	free(ctx);
}

/* ---------------------------------------------------------------------
 * Opcode handlers
 * ------------------------------------------------------------------- */

static int op_create_image(struct gbv_vk_ctx *ctx, const void *payload, gbv_u32 size, gbv_u64 *out_id)
{
	const struct gbv_cmd_create_image *p = payload;
	if (size != sizeof(*p))
		return GBV_ERR_BAD_SIZE;
	if (p->format != GBV_FORMAT_RGBA8_UNORM || p->depth != 1 || p->mip_levels != 1)
		return GBV_ERR_BAD_SIZE; /* v0: exactly one 2D, single-mip format supported */
	if (p->width == 0 || p->height == 0 || p->width > GBV_MAX_TEXTURE_DIM || p->height > GBV_MAX_TEXTURE_DIM)
		return GBV_ERR_BAD_SIZE;

	struct gbv_resource *r = res_alloc(ctx, RES_IMAGE, out_id);
	if (!r)
		return GBV_ERR_OOM;

	VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = VK_FORMAT_R8G8B8A8_UNORM;
	ici.extent = (VkExtent3D){p->width, p->height, 1};
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	if (vkCreateImage(ctx->dev, &ici, NULL, &r->u.image.image) != VK_SUCCESS) {
		destroy_resource(ctx, r);
		return GBV_ERR_BACKEND_FAULT;
	}
	VkMemoryRequirements req;
	vkGetImageMemoryRequirements(ctx->dev, r->u.image.image, &req);
	gbv_u32 mt = find_memory_type(ctx, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (mt == UINT32_MAX) {
		destroy_resource(ctx, r);
		return GBV_ERR_OOM;
	}
	VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	mai.allocationSize = req.size;
	mai.memoryTypeIndex = mt;
	if (vkAllocateMemory(ctx->dev, &mai, NULL, &r->u.image.memory) != VK_SUCCESS) {
		destroy_resource(ctx, r);
		return GBV_ERR_OOM;
	}
	vkBindImageMemory(ctx->dev, r->u.image.image, r->u.image.memory, 0);

	VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	vci.image = r->u.image.image;
	vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vci.format = VK_FORMAT_R8G8B8A8_UNORM;
	vci.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	if (vkCreateImageView(ctx->dev, &vci, NULL, &r->u.image.view) != VK_SUCCESS) {
		destroy_resource(ctx, r);
		return GBV_ERR_BACKEND_FAULT;
	}

	r->u.image.w = p->width;
	r->u.image.h = p->height;
	return GBV_ERR_NONE;
}

static int op_create_shader(struct gbv_vk_ctx *ctx, const void *payload, gbv_u32 size, gbv_u64 *out_id)
{
	const struct gbv_cmd_create_shader *p = payload;
	if (size < sizeof(*p))
		return GBV_ERR_BAD_SIZE;
	gbv_u32 code_bytes = size - (gbv_u32)sizeof(*p);
	if (p->spirv_bytes != code_bytes || (code_bytes % 4) != 0 || code_bytes == 0)
		return GBV_ERR_BAD_SIZE;

	struct gbv_resource *r = res_alloc(ctx, RES_SHADER, out_id);
	if (!r)
		return GBV_ERR_OOM;

	VkShaderModuleCreateInfo smci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	smci.codeSize = code_bytes;
	smci.pCode = (const gbv_u32 *)((const gbv_u8 *)payload + sizeof(*p));
	if (vkCreateShaderModule(ctx->dev, &smci, NULL, &r->u.shader.module) != VK_SUCCESS) {
		destroy_resource(ctx, r);
		return GBV_ERR_BACKEND_FAULT;
	}
	r->u.shader.stage = (VkShaderStageFlagBits)p->stage;
	return GBV_ERR_NONE;
}

static int op_create_pipeline(struct gbv_vk_ctx *ctx, const void *payload, gbv_u32 size, gbv_u64 *out_id)
{
	const struct gbv_cmd_create_pipeline *p = payload;
	if (size != sizeof(*p))
		return GBV_ERR_BAD_SIZE;
	if (p->compute_shader_id != 0)
		return GBV_ERR_NOT_IMPLEMENTED; /* compute pipelines: Phase 1+ */

	struct gbv_resource *vs = res_find(ctx, p->vertex_shader_id, RES_SHADER);
	struct gbv_resource *fs = res_find(ctx, p->fragment_shader_id, RES_SHADER);
	if (!vs || !fs)
		return GBV_ERR_UNKNOWN_RESOURCE;
	if (vs->u.shader.stage != VK_SHADER_STAGE_VERTEX_BIT ||
	    fs->u.shader.stage != VK_SHADER_STAGE_FRAGMENT_BIT)
		return GBV_ERR_BAD_SIZE; /* wrong stage for the slot it was passed in */

	struct gbv_resource *r = res_alloc(ctx, RES_PIPELINE, out_id);
	if (!r)
		return GBV_ERR_OOM;

	VkPipelineLayoutCreateInfo plci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	if (vkCreatePipelineLayout(ctx->dev, &plci, NULL, &r->u.pipeline.layout) != VK_SUCCESS) {
		destroy_resource(ctx, r);
		return GBV_ERR_BACKEND_FAULT;
	}

	VkPipelineShaderStageCreateInfo stages[2] = {
		{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
		 VK_SHADER_STAGE_VERTEX_BIT, vs->u.shader.module, "main", NULL},
		{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
		 VK_SHADER_STAGE_FRAGMENT_BIT, fs->u.shader.module, "main", NULL},
	};
	VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	vp.viewportCount = 1;
	vp.scissorCount = 1;
	VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	rs.polygonMode = VK_POLYGON_MODE_FILL;
	rs.cullMode = VK_CULL_MODE_NONE;
	rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	rs.lineWidth = 1.0f;
	VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkPipelineColorBlendAttachmentState cba = {0};
	cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
			     VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	cb.attachmentCount = 1;
	cb.pAttachments = &cba;
	VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
	VkPipelineDynamicStateCreateInfo dyn = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	dyn.dynamicStateCount = 2;
	dyn.pDynamicStates = dyn_states;

	VkGraphicsPipelineCreateInfo gpci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	gpci.stageCount = 2;
	gpci.pStages = stages;
	gpci.pVertexInputState = &vi;
	gpci.pInputAssemblyState = &ia;
	gpci.pViewportState = &vp;
	gpci.pRasterizationState = &rs;
	gpci.pMultisampleState = &ms;
	gpci.pColorBlendState = &cb;
	gpci.pDynamicState = &dyn;
	gpci.layout = r->u.pipeline.layout;
	gpci.renderPass = ctx->render_pass;
	gpci.subpass = 0;

	ctx->pipelines_created++;
	if (vkCreateGraphicsPipelines(ctx->dev, ctx->pipeline_cache, 1, &gpci, NULL,
				       &r->u.pipeline.pipeline) != VK_SUCCESS) {
		destroy_resource(ctx, r);
		return GBV_ERR_BACKEND_FAULT;
	}
	return GBV_ERR_NONE;
}

static int op_create_buffer(struct gbv_vk_ctx *ctx, const void *payload, gbv_u32 size, gbv_u64 *out_id)
{
	const struct gbv_cmd_create_buffer *p = payload;
	if (size != sizeof(*p))
		return GBV_ERR_BAD_SIZE;
	if (p->size_bytes == 0 || p->size_bytes > (256u * 1024u * 1024u))
		return GBV_ERR_BAD_SIZE;

	struct gbv_resource *r = res_alloc(ctx, RES_BUFFER, out_id);
	if (!r)
		return GBV_ERR_OOM;

	/* v0: every buffer is host-visible+coherent and usable as vertex,
	 * uniform, or transfer src/dst. Not perf-tuned (no dedicated VRAM-only
	 * buffers) - the requested usage_flags are accepted but not yet used
	 * to narrow this; revisit once a real workload needs device-local
	 * buffers. */
	VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = p->size_bytes;
	bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
		    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (vkCreateBuffer(ctx->dev, &bci, NULL, &r->u.buffer.buffer) != VK_SUCCESS) {
		destroy_resource(ctx, r);
		return GBV_ERR_BACKEND_FAULT;
	}
	VkMemoryRequirements req;
	vkGetBufferMemoryRequirements(ctx->dev, r->u.buffer.buffer, &req);
	gbv_u32 mt = find_memory_type(ctx, req.memoryTypeBits,
				       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	if (mt == UINT32_MAX) {
		destroy_resource(ctx, r);
		return GBV_ERR_OOM;
	}
	VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	mai.allocationSize = req.size;
	mai.memoryTypeIndex = mt;
	if (vkAllocateMemory(ctx->dev, &mai, NULL, &r->u.buffer.memory) != VK_SUCCESS) {
		destroy_resource(ctx, r);
		return GBV_ERR_OOM;
	}
	vkBindBufferMemory(ctx->dev, r->u.buffer.buffer, r->u.buffer.memory, 0);
	if (vkMapMemory(ctx->dev, r->u.buffer.memory, 0, VK_WHOLE_SIZE, 0, &r->u.buffer.mapped) != VK_SUCCESS) {
		destroy_resource(ctx, r);
		return GBV_ERR_BACKEND_FAULT;
	}
	r->u.buffer.size = req.size;
	return GBV_ERR_NONE;
}

static int op_upload(struct gbv_vk_ctx *ctx, const struct gbv_mem_table *mem,
		      const struct gbv_cmd_header *hdr, const void *payload, gbv_u32 size)
{
	const struct gbv_cmd_upload *p = payload;
	if (size < sizeof(*p))
		return GBV_ERR_BAD_SIZE;
	gbv_u32 want = (gbv_u32)sizeof(*p) + p->range_count * (gbv_u32)sizeof(struct gbv_cmd_upload_range);
	if (want != size)
		return GBV_ERR_BAD_SIZE;

	struct gbv_resource *r = res_find(ctx, hdr->resource_id, RES_BUFFER);
	if (!r)
		return GBV_ERR_UNKNOWN_RESOURCE;

	const struct gbv_cmd_upload_range *ranges =
		(const struct gbv_cmd_upload_range *)((const gbv_u8 *)payload + sizeof(*p));
	for (gbv_u32 i = 0; i < p->range_count; i++) {
		const struct gbv_cmd_upload_range *rg = &ranges[i];
		/* Bounds-check against BOTH the "guest RAM" mem-table and the
		 * destination buffer - this is attacker-controlled input from
		 * the backend's point of view (see gb_vgpu_proto.md). */
		if (rg->guest_phys_offset > mem->len || rg->length > mem->len - rg->guest_phys_offset)
			return GBV_ERR_BAD_SIZE;
		if (rg->dst_offset > r->u.buffer.size || rg->length > r->u.buffer.size - rg->dst_offset)
			return GBV_ERR_BAD_SIZE;
		memcpy((gbv_u8 *)r->u.buffer.mapped + rg->dst_offset,
		       (const gbv_u8 *)mem->base + rg->guest_phys_offset, rg->length);
	}
	return GBV_ERR_NONE;
}

static int op_destroy(struct gbv_vk_ctx *ctx, const struct gbv_cmd_header *hdr)
{
	struct gbv_resource *r = res_find(ctx, hdr->resource_id, RES_FREE);
	if (!r)
		return GBV_ERR_UNKNOWN_RESOURCE;
	if (ctx->in_pass && ctx->pass_target_id == hdr->resource_id)
		return GBV_ERR_BAD_STATE; /* can't destroy the image an open pass targets */
	vkDeviceWaitIdle(ctx->dev); /* v0: simplest-correct; avoids freeing a resource still in flight */
	destroy_resource(ctx, r);
	return GBV_ERR_NONE;
}

static int op_begin_pass(struct gbv_vk_ctx *ctx, const void *payload, gbv_u32 size)
{
	const struct gbv_cmd_begin_pass *p = payload;
	if (size != sizeof(*p))
		return GBV_ERR_BAD_SIZE;
	if (ctx->in_pass)
		return GBV_ERR_BAD_STATE;
	if (p->depth_target_id != 0)
		return GBV_ERR_NOT_IMPLEMENTED; /* depth attachments: Phase 1+ */

	struct gbv_resource *r = res_find(ctx, p->color_target_id, RES_IMAGE);
	if (!r)
		return GBV_ERR_UNKNOWN_RESOURCE;

	if (!r->u.image.fb) {
		VkFramebufferCreateInfo fci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
		fci.renderPass = ctx->render_pass;
		fci.attachmentCount = 1;
		fci.pAttachments = &r->u.image.view;
		fci.width = r->u.image.w;
		fci.height = r->u.image.h;
		fci.layers = 1;
		if (vkCreateFramebuffer(ctx->dev, &fci, NULL, &r->u.image.fb) != VK_SUCCESS)
			return GBV_ERR_BACKEND_FAULT;
	}

	vkResetCommandBuffer(ctx->cmd, 0);
	VkCommandBufferBeginInfo cbbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (vkBeginCommandBuffer(ctx->cmd, &cbbi) != VK_SUCCESS)
		return GBV_ERR_BACKEND_FAULT;

	VkClearValue clear;
	memcpy(clear.color.float32, p->clear_color, sizeof(clear.color.float32));
	VkRenderPassBeginInfo rpbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
	rpbi.renderPass = ctx->render_pass;
	rpbi.framebuffer = r->u.image.fb;
	rpbi.renderArea.extent = (VkExtent2D){r->u.image.w, r->u.image.h};
	rpbi.clearValueCount = 1;
	rpbi.pClearValues = &clear;
	vkCmdBeginRenderPass(ctx->cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

	VkViewport vpp = {0.0f, 0.0f, (float)r->u.image.w, (float)r->u.image.h, 0.0f, 1.0f};
	VkRect2D scissor = {{0, 0}, {r->u.image.w, r->u.image.h}};
	vkCmdSetViewport(ctx->cmd, 0, 1, &vpp);
	vkCmdSetScissor(ctx->cmd, 0, 1, &scissor);

	ctx->in_pass = 1;
	ctx->pass_target_id = p->color_target_id;
	ctx->pass_w = r->u.image.w;
	ctx->pass_h = r->u.image.h;
	return GBV_ERR_NONE;
}

static int op_draw(struct gbv_vk_ctx *ctx, const void *payload, gbv_u32 size)
{
	const struct gbv_cmd_draw *p = payload;
	if (size != sizeof(*p))
		return GBV_ERR_BAD_SIZE;
	if (!ctx->in_pass)
		return GBV_ERR_BAD_STATE;
	struct gbv_resource *pl = res_find(ctx, p->pipeline_id, RES_PIPELINE);
	if (!pl)
		return GBV_ERR_UNKNOWN_RESOURCE;
	vkCmdBindPipeline(ctx->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl->u.pipeline.pipeline);
	vkCmdDraw(ctx->cmd, p->vertex_count, p->instance_count, p->first_vertex, p->first_instance);
	return GBV_ERR_NONE;
}

static int op_end_pass(struct gbv_vk_ctx *ctx, gbv_u32 size)
{
	if (size != 0)
		return GBV_ERR_BAD_SIZE;
	if (!ctx->in_pass)
		return GBV_ERR_BAD_STATE;
	vkCmdEndRenderPass(ctx->cmd);
	ctx->in_pass = 0;
	struct gbv_resource *r = res_find(ctx, ctx->pass_target_id, RES_IMAGE);
	if (r)
		r->u.image.ever_rendered = 1;
	return GBV_ERR_NONE;
}

static int op_present(struct gbv_vk_ctx *ctx, const struct gbv_present_sink *sink,
		       const void *payload, gbv_u32 size)
{
	const struct gbv_cmd_present *p = payload;
	if (size < sizeof(*p))
		return GBV_ERR_BAD_SIZE;
	if (ctx->in_pass)
		return GBV_ERR_BAD_STATE; /* END_PASS must precede PRESENT */
	/* v0 ignores any trailing dirty-rect list and always reads back the
	 * whole image - partial present is Phase 2 (GBDisplay.kext) work. */

	struct gbv_resource *r = res_find(ctx, p->image_id, RES_IMAGE);
	if (!r)
		return GBV_ERR_UNKNOWN_RESOURCE;
	if (!r->u.image.ever_rendered)
		return GBV_ERR_BAD_STATE;

	VkDeviceSize buf_bytes = (VkDeviceSize)r->u.image.w * r->u.image.h * 4;
	VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = buf_bytes;
	bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VkBuffer staging;
	if (vkCreateBuffer(ctx->dev, &bci, NULL, &staging) != VK_SUCCESS)
		return GBV_ERR_BACKEND_FAULT;
	VkMemoryRequirements req;
	vkGetBufferMemoryRequirements(ctx->dev, staging, &req);
	gbv_u32 mt = find_memory_type(ctx, req.memoryTypeBits,
				       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	mai.allocationSize = req.size;
	mai.memoryTypeIndex = mt;
	VkDeviceMemory staging_mem;
	if (mt == UINT32_MAX || vkAllocateMemory(ctx->dev, &mai, NULL, &staging_mem) != VK_SUCCESS) {
		vkDestroyBuffer(ctx->dev, staging, NULL);
		return GBV_ERR_OOM;
	}
	vkBindBufferMemory(ctx->dev, staging, staging_mem, 0);

	VkBufferImageCopy region = {0};
	region.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.imageExtent = (VkExtent3D){r->u.image.w, r->u.image.h, 1};
	vkCmdCopyImageToBuffer(ctx->cmd, r->u.image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				staging, 1, &region);
	vkEndCommandBuffer(ctx->cmd);

	vkResetFences(ctx->dev, 1, &ctx->fence);
	VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
	si.commandBufferCount = 1;
	si.pCommandBuffers = &ctx->cmd;
	if (vkQueueSubmit(ctx->queue, 1, &si, ctx->fence) != VK_SUCCESS) {
		vkDestroyBuffer(ctx->dev, staging, NULL);
		vkFreeMemory(ctx->dev, staging_mem, NULL);
		return GBV_ERR_BACKEND_FAULT;
	}
	vkWaitForFences(ctx->dev, 1, &ctx->fence, VK_TRUE, UINT64_MAX);

	if (sink && sink->out_dir) {
		void *mapped;
		vkMapMemory(ctx->dev, staging_mem, 0, buf_bytes, 0, &mapped);
		char path[512];
		snprintf(path, sizeof(path), "%s/frame_%06u.ppm", sink->out_dir, ctx->frame_counter);
		FILE *f = fopen(path, "wb");
		if (f) {
			fprintf(f, "P6\n%u %u\n255\n", r->u.image.w, r->u.image.h);
			const gbv_u8 *px = mapped;
			for (gbv_u32 i = 0; i < r->u.image.w * r->u.image.h; i++)
				fwrite(&px[i * 4], 1, 3, f); /* RGBA -> RGB, drop alpha */
			fclose(f);
		}
		vkUnmapMemory(ctx->dev, staging_mem);
	}
	vkDestroyBuffer(ctx->dev, staging, NULL);
	vkFreeMemory(ctx->dev, staging_mem, NULL);

	ctx->frame_counter++;
	return GBV_ERR_NONE;
}

int gbv_vk_dispatch(struct gbv_vk_ctx *ctx, const struct gbv_mem_table *mem,
		     const struct gbv_present_sink *sink,
		     const struct gbv_cmd_header *hdr, const void *payload,
		     gbv_u64 *new_resource_id)
{
	/* new_resource_id is always written, even for opcodes that create
	 * nothing - a caller that doesn't care must still not pass NULL
	 * (found by tests/fuzz_dispatch.c: a NULL "don't care" pointer is a
	 * natural caller mistake, and this function sits on the untrusted-
	 * input boundary the fuzzer exists to harden, so tolerate it here
	 * rather than trust every call site to remember). */
	gbv_u64 scratch_id = 0;
	if (!new_resource_id) new_resource_id = &scratch_id;
	*new_resource_id = 0;

	switch (hdr->opcode) {
	case GBV_OP_CREATE_IMAGE:
		return op_create_image(ctx, payload, hdr->size, new_resource_id);
	case GBV_OP_CREATE_SHADER:
		return op_create_shader(ctx, payload, hdr->size, new_resource_id);
	case GBV_OP_CREATE_PIPELINE:
		return op_create_pipeline(ctx, payload, hdr->size, new_resource_id);
	case GBV_OP_CREATE_BUFFER:
		return op_create_buffer(ctx, payload, hdr->size, new_resource_id);
	case GBV_OP_UPLOAD:
		return op_upload(ctx, mem, hdr, payload, hdr->size);
	case GBV_OP_DESTROY:
		return op_destroy(ctx, hdr);
	case GBV_OP_BEGIN_PASS:
		return op_begin_pass(ctx, payload, hdr->size);
	case GBV_OP_DRAW:
		return op_draw(ctx, payload, hdr->size);
	case GBV_OP_END_PASS:
		return op_end_pass(ctx, hdr->size);
	case GBV_OP_PRESENT:
		return op_present(ctx, sink, payload, hdr->size);
	case GBV_OP_DISPATCH:
	case GBV_OP_BLIT:
		return GBV_ERR_NOT_IMPLEMENTED;
	default:
		return GBV_ERR_BAD_OPCODE;
	}
}
