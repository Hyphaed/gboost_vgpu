/*
 * GB-PVG - original QEMU device presenting the register/opcode surface
 * macOS's built-in AppleParavirtGPU.kext expects, so that in-box driver
 * binds directly (no custom guest kext, no signing, no SIP change for this
 * device to load).
 *
 * Copyright (c) 2026 Ferran Duarri
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 *
 * ---------------------------------------------------------------------
 * Scope of this file (see protocol/gb_pvg_proto.md,
 * Phase A "Apple PVG protocol core"):
 *
 * BAR0 (GFX window) and BAR1 (IOSFC window) expose exactly the registers
 * protocol/gb_pvg_proto.h documents; BAR2 (framebuffer aperture) is added
 * by Phase A.4 below. This 3-BAR layout is itself an open item (see
 * gb_pvg_proto.md) until a real kext boot confirms whether the guest
 * driver cares about BAR layout at all or only about the register
 * contents IOKit hands it after mapping.
 *
 * Ring walking (Phase A.2): MAIN_KICK/CHILD_DOORBELL now actually read the
 * guest's ring page via pci_dma_read() and dispatch each packet's opcode
 * by NAME, logging every accept/decline (see the *_opcode_name tables
 * below) - there is no source to read when this goes wrong against a real
 * closed-source driver, so every decision this device makes has to be
 * reconstructable from the log alone. Per gb_pvg_proto.md's untrusted-
 * input rule, only GPVG_CHILD_OP_ONLINE_ACK gets real handling right now;
 * every other recognized opcode is accepted (ring position advances
 * correctly) but its payload is declined, not guessed. Ring size is
 * assumed to be exactly one guest page (4 KiB) per channel, matching
 * base_pfn's "page number" (singular) naming - an open item like
 * everything else pending real-boot validation.
 *
 * PCI identity is NOT a free choice here (contrast gb-vgpu.c, which
 * invents its own): vendor/device must match what AppleParavirtGPU.kext's
 * IOPCIPrimaryMatch probes for on x86, see gb_pvg_proto.h.
 *
 * Phase A.4 adds BAR2 (framebuffer aperture, RAM-backed, one fixed
 * 1920x1080x32bpp mode) and IOSFC descriptor ring processing. Neither
 * PRESENT_FRAME/DISPLAY_SWAP nor IOSFC MAP/UNMAP get real semantic
 * handling yet - same open-item category as SETUP_SHARED_STATE was
 * before Phase A.3, so they get the same treatment: payload capture via
 * gbpvg_dump_payload(), not a guessed implementation. The framebuffer
 * aperture itself is real and usable independent of that - it's exposed
 * via EFI_FB_* today regardless of whether any opcode ever writes pixels
 * into it.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "qemu/timer.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"
#include "qom/object.h"
#include "qemu/module.h"
#include "ui/console.h"
#include "ui/egl-helpers.h"

/* QEMU 11 renamed the console API and made GraphicHwOps.gfx_update return bool; these keep one source for 10.x and 11.x. */
#if QEMU_VERSION_MAJOR >= 11
#define dpy_gfx_update_full(con)          qemu_console_update_full(con)
#define dpy_gfx_replace_surface(con, s)   qemu_console_set_surface(con, s)
#define dpy_cursor_define(con, c)         qemu_console_set_cursor(con, c)
#define graphic_console_init(d, h, o, p)  qemu_graphic_console_create(d, h, o, p)
#define dpy_gl_scanout_dmabuf(con, b)     qemu_console_gl_scanout_dmabuf(con, b)
#define dpy_gl_scanout_disable(con)       qemu_console_gl_scanout_disable(con)
#define dpy_gl_release_dmabuf(con, b)     qemu_console_gl_release_dmabuf(con, b)
#define dpy_gl_update(con, x, y, w, h)    qemu_console_gl_update(con, x, y, w, h)
typedef bool gbpvg_gfx_update_ret;
#define GBPVG_GFX_UPDATE_DONE true
#else
#define qemu_console_has_gl(con)          console_has_gl(con)
typedef void gbpvg_gfx_update_ret;
#define GBPVG_GFX_UPDATE_DONE
#endif
#include <vulkan/vulkan.h>
#include <glib/gstdio.h>
#include "qemu/thread.h"
#include "qemu/rcu.h"
#include "qapi/error.h"
#include "qobject/qjson.h"
#include "qobject/qdict.h"
#include "qobject/qlist.h"
#include "qobject/qstring.h"
#include "qobject/qnum.h"
#include "hw/display/gb_pvg_proto.h"
#include "hw/display/gb_pvg_decode.h"
#include "hw/display/gb_pvg_res.h"
#include "hw/display/gb_pvg_hostrange.h"
#include "hw/display/gb_pvg_dirty.h"
#include "hw/display/gb_pvg_spvfix.h"
#include "gb-pvg-log.inc.c"

/* Used by GPVG_IOSFC_CAPACITY_SLOTS below - the ring-walking constants
 * (max packets per kick, payload dump cap) that used to live here moved to
 * protocol/gb_pvg_decode.h's GBPVG_-prefixed equivalents along with the
 * ring-walking logic itself. */
#define GPVG_RING_PAGE_BYTES 4096u

/* ONLINE/VBL timing - informed by observed liveness behavior against the
 * real driver (retry at a steady interval, ~120 Hz VBL once online), not
 * yet confirmed against OUR device. Treat as a starting point to tune once
 * Phase A.4 can observe whether the guest actually latches on this
 * cadence. GPVG_ONLINE_RETRY_LOUD_MAX is a logging threshold, not a give-
 * up point - retries continue past it, just quieter, since a wrong retry-
 * budget guess must never be the reason ONLINE never lands. */
#define GPVG_ONLINE_RETRY_INTERVAL_MS 200u
#define GPVG_ONLINE_RETRY_LOUD_MAX    150u
#define GPVG_VBL_INTERVAL_MS          8u

#define TYPE_GB_PVG "gb-pvg"
typedef /* Highest protocol version this device implements (the guest's feature rung). macOS 26.5 asks for 6 (reims-vgpu notes 4 for earlier builds); macOS 27 asks for 252. */
#define GBPVG_PROTOCOL_IMPLEMENTED 6u

struct GBPvgState GBPvgState;
DECLARE_INSTANCE_CHECKER(GBPvgState, GB_PVG, TYPE_GB_PVG)

/* BAR sizes: headroom over the register surface each window actually uses
 * today (GPVG_GFX_EFI_END / IOSFC's own registers), matching gb-vgpu.c's
 * convention of rounding up to a clean, PCI-BAR-friendly power of 2. */
#define GPVG_GFX_BAR_SIZE   0x4000u  /* 16 KiB - covers channel 32's block, see gb_pvg_proto.h's fits guard */
/* 8 KiB: registers are based at GPVG_IOSFC_RING_BASE (0x1000), so the BAR
 * needs room past that offset too, not just for the registers themselves -
 * a real bug caught by gdbstub testing (see Phase A.4's commit): the
 * previous 0x1000 size left every IOSFC register permanently unreachable. */
#define GPVG_IOSFC_BAR_SIZE 0x2000u

/* Fixed default mode until real mode-set handling exists - matches this
 * project's established default resolution (see OSX-KVM's own 1920x1080
 * OVMF_VARS convention). 64 MiB gives headroom for double-buffering at
 * this resolution and some room to grow before a real mode list exists. */
#define GPVG_FB_DEFAULT_WIDTH   1920u
#define GPVG_FB_DEFAULT_HEIGHT  1080u
#define GPVG_FB_DEFAULT_BPP     32u
#define GPVG_FB_BAR_SIZE        (64u * MiB)

#define GPVG_IOSFC_MAX_DESCS_PER_KICK 64u

struct GBPvgChannel {
	uint32_t tail;
	uint32_t head;
	uint32_t control;
	uint32_t stamp_index;
	uint32_t base_pfn;
};

struct GBPvgState {
	PCIDevice pdev;
	MemoryRegion gfx_bar;
	MemoryRegion iosfc_bar;
	MemoryRegion fb_bar;

	/* Stage 0 (2026-08-01): this device previously registered fb_bar as
	 * real RAM but never attached a QEMU graphics console to it at all -
	 * confirmed by grepping this file for graphic_console_init before
	 * adding it. con is the console; fb_test_pattern_written tracks
	 * whether the one-time static test pattern has been drawn yet. No
	 * real rendering happens here - this only proves the BAR/console/
	 * display-surface plumbing chain works end-to-end, independent of
	 * any guest command decode. See gb_pvg_proto.md's rendering-backend
	 * scoping plan, Stage 0. */
	QemuConsole *con;
	/* Scanout fence handshake (gb-pvg-scanout.inc.c). scan_ui_busy: the UI holds a gl_block and may still sample
	 * scan_shown_slot; scan_self_update: our own dpy_gl_update is on the stack (it brackets itself with gl_block). */
	int scan_ui_busy;
	int scan_self_update;
	int scan_shown_slot;
	uint64_t scan_skipped, scan_busy_events;
	QEMUCursor *cursor;          /* the guest's last pointer image */
	bool cursor_hidden;          /* CURSOR_SHOW 0 */
	bool fb_test_pattern_written;

	/* Stage 1 (2026-08-01): cycles gbpvg_present_palette on each real
	 * PRESENT_FRAME/DISPLAY_SWAP event. See gbpvg_qemu_present_frame(). */
	uint32_t present_color_index;

	/* Stage 2 (2026-08-01): a real Vulkan context, linked directly into
	 * this QEMU process (see meson.build's gbpvg_vulkan dependency and
	 * its own comment on why that's a deliberately different, simpler
	 * architecture than gb-vgpu's separate greenboost-vgpud daemon).
	 * One shared render-target image sized to the display - not a
	 * per-guest-resource table yet (gb-pvg has no CREATE_IMAGE-equivalent
	 * opcode from the guest to key one off of); that's real Stage 3+
	 * work once real command translation exists. For now this exists
	 * purely to prove the actual GPU pipeline (instance/device/queue/
	 * clear/submit/readback) works end-to-end, decoupled from the much
	 * harder "translate real Metal commands" problem - see
	 * gb_pvg_proto.md's Stage 2 section. vk_ready is false whenever
	 * initialization fails for any reason (no Vulkan-capable device,
	 * driver issue, etc.) - gbpvg_qemu_present_frame() falls back to
	 * Stage 1's raw CPU color-cycling in that case rather than taking
	 * the whole device down over an optional feature. */
	bool vk_ready;
	VkInstance vk_instance;
	VkPhysicalDevice vk_phys;
	VkDevice vk_dev;
	uint32_t vk_queue_family;
	VkQueue vk_queue;
	VkCommandPool vk_pool;
	VkCommandBuffer vk_cmd;
	VkFence vk_fence;
	VkImage vk_image;
	VkDeviceMemory vk_image_mem;

	/* Stage 5 (2026-08-01): a real depth image, D32_SFLOAT, same extent
	 * as vk_image - the first piece of actual *command execution* this
	 * device performs, as opposed to every earlier stage's "derive a
	 * color from bytes" approach. When a real EXEC_INDIRECT2 segment
	 * decodes as RenderDescribeRenderPass (inner_opcode 0x1a) with the
	 * depth-attachment hypothesis populated (gb_pvg_proto.md's "Real
	 * semantic progress" section - clear_depth/load_action extracted
	 * from real guest bytes, not guessed), gbpvg_vk_execute_render_pass_
	 * depth_clear() below performs a genuine vkCmdClearDepthStencilImage
	 * using that real, guest-supplied clear_depth value, then reads the
	 * actual result back - real GPU execution of a real decoded command,
	 * not a palette lookup. Still narrow (depth-clear only, no draw
	 * calls, no shaders) - the architecture this proves (decode -> real
	 * Vulkan operation with real parameters -> real readback) is the
	 * point, not a claim of general Metal execution. */
	VkImage vk_depth_image;
	VkDeviceMemory vk_depth_image_mem;

	/* GFX window: root registers + channel array. Channel 0 conceptually
	 * maps to GPVG_REG_ROOT_PAGE (stored inside `decode` below); channels
	 * 1..GPVG_MAX_CHILD_CHANNELS use the array, matching gb_pvg_proto.h's
	 * 1-based GPVG_CHANNEL_BLOCK() indexing. This channel-block MMIO
	 * register array is confirmed dead (see gbpvg_decode_kick_child()'s
	 * comment - the guest never writes here) but kept for harmlessness
	 * rather than removed, to keep the decode-core extraction scoped to
	 * the actual bug. */
	uint32_t fifo_length;
	uint32_t intr_status_disp, intr_status_gpu, intr_fault;
	struct GBPvgChannel channels[GPVG_MAX_CHILD_CHANNELS];

	uint32_t efi_mode_select;

	/* RESOLVED (2026-07-31, via the new GFX TRACE read/write instrumentation
	 * on a real boot): GPVG_REG_VERSION is not a fixed constant readback -
	 * the guest does WRITE 0x1034<-6 then READ 0x1034, a propose/confirm
	 * version handshake. It had been hardwired to the placeholder
	 * GPVG_PROTO_VERSION (0u), so the guest's proposed version 6 was
	 * silently dropped and read back as 0 - a version mismatch that's the
	 * most likely explanation for the stall past this point. Track and
	 * echo back whatever the guest proposes; there is no other supported
	 * version to negotiate against yet. */
	uint32_t version;

	/* IOSFC window */
	uint32_t iosfc_desc_table;
	uint32_t iosfc_producer;
	uint32_t iosfc_consumer;

	/* RESOLVED (2026-07-31): the actual opcode decode/dispatch logic - ring
	 * walking, kick_root/kick_child, completion stamps, SETUP_SHARED_STATE
	 * handling - moved to protocol/gb_pvg_decode.h so the identical code can
	 * also run standalone in tools/gbpvg-replay.c against a recorded packet
	 * stream, with no VM boot required. This embedded struct carries every
	 * field that logic touches (fifo_written/read, root_page,
	 * fifo_base_page/start, shared_state_known/gpa, online_acked); .ops/.ctx
	 * are wired to the QEMU-backed callbacks below in pci_gbpvg_realize(). */
	struct gbpvg_decode_state decode;

	uint32_t efi_scratch[4];   /* guest-writable EFI/display registers */
	struct gbpvg_xvk *xvk;     /* execution backend (gb-pvg-vk.inc.c) */
	QEMUTimer *stats_timer;
	uint64_t n_irq_disp, n_irq_gpu, n_vbl, n_present_complete, n_present_events;
	uint64_t kick_n, kick_sum_us, kick_max_us, kick_over10, kick_over100;
	uint64_t resume_mask;
	QEMUBH *resume_bh;
	int64_t stats_last_ms;
	unsigned online_retry_count;
	QEMUTimer *online_retry_timer;
	QEMUTimer *vbl_timer;

	/* EXPERIMENT (2026-07-31): fire an unprompted "device present" MSI the
	 * first retry tick where MSI is actually enabled by the guest (not
	 * simply the first tick overall - MSI enablement happens later, once
	 * the guest OS's own PCI/interrupt subsystem configures it, well after
	 * device realize). See gbpvg_online_retry_tick(). */
	bool msi_ping_sent;
};

/* RESOLVED (2026-07-31): the opcode name tables and the actual ring/opcode
 * decode logic (process_ring, kick_root, kick_child, stamp cells,
 * SETUP_SHARED_STATE/ONLINE_ACK/PRESENT_FRAME handling, payload dumping)
 * moved to protocol/gb_pvg_decode.h - see struct GBPvgState's `decode`
 * member and the gbpvg_qemu_* ops implementations below this point. Only
 * genuinely QEMU-specific glue (MMIO register state, PCI/MSI/timer
 * plumbing) stays in this file. */

static bool gbpvg_msi_enabled(GBPvgState *s)
{
    return msi_enabled(&s->pdev);
}

/* Signals a display-side event: sets the polling-visible status bit and,
 * if the guest has MSI enabled, raises it. No enable-mask gating yet -
 * this device's register model (see gb_pvg_proto.h) doesn't have a
 * confirmed IRQ_ENABLE-equivalent the way gb-vgpu.c's own protocol does;
 * open item, revisit if a real boot shows the guest wants one respected. */
#define GPVG_INTR_DISP_EVENT (1u << 0)

static void gbpvg_raise_disp_irq(GBPvgState *s)
{
    /* INTR_STATUS_DISP carries one bit per display pipe (1 << display index). */
    s->n_irq_disp++;
    s->intr_status_disp |= 1u << (s->decode.display_index & 31u);
    if (gbpvg_msi_enabled(s)) {
        msi_notify(&s->pdev, 0);
    } else {
        /* EXPERIMENT (2026-07-31): MSI never becomes enabled in any observed
         * boot (gbpvg_msi_enabled() has never once returned true), so every
         * prior interrupt this device fired was silently dropped. The INTx
         * pin was declared in config space (pci_config_set_interrupt_pin())
         * but never actually driven. Legacy INTx needs no guest-side enable
         * step, unlike MSI - assert it as a level signal mirroring
         * intr_status_disp, matched by the deassert in gbpvg_gfx_write()'s
         * INTR_STATUS_DISP clear (RW1C) path. */
        pci_set_irq(&s->pdev, 1);
    }
}

#define GPVG_INTR_GPU_QUEUE_DRAINED (1u << 0)

/* QEMU-backed implementations of struct gbpvg_decode_ops (see
 * protocol/gb_pvg_decode.h) - the only boundary between the portable
 * opcode-decode core and this real device. mem_read/mem_write wrap
 * pci_dma_read/write; raise_gpu_irq mirrors gbpvg_raise_disp_irq's
 * MSI/INTx-fallback logic but flags intr_status_gpu instead; on_online_ack
 * carries the timer side effects gbpvg_decode_handle_child_online_ack()
 * can't own itself (QEMUTimer is not portable). */
static bool gbpvg_qemu_mem_read(void *ctx, uint64_t gpa, void *buf, uint32_t len)
{
    GBPvgState *s = ctx;
    return pci_dma_read(&s->pdev, gpa, buf, len) == MEMTX_OK;
}

/* Stable host address of directly mapped guest RAM (per-page dirty tracking only); NULL for anything else. */
static uint8_t *gbpvg_qemu_host_ptr(void *ctx, uint64_t gpa, uint32_t len)
{
    GBPvgState *s = ctx;
    hwaddr xlat = 0, xlen = len;
    MemoryRegion *mr;
    uint8_t *p = NULL;

    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(pci_get_address_space(&s->pdev), gpa, &xlat, &xlen, false, MEMTXATTRS_UNSPECIFIED);
    if (mr && xlen >= len && memory_region_is_ram(mr) && !memory_region_is_rom(mr) && !memory_region_is_ram_device(mr)) {
        p = (uint8_t *)memory_region_get_ram_ptr(mr) + xlat;
    }
    return p;
}

static bool gbpvg_qemu_mem_write(void *ctx, uint64_t gpa, const void *buf, uint32_t len)
{
    GBPvgState *s = ctx;
    return pci_dma_write(&s->pdev, gpa, buf, len) == MEMTX_OK;
}

static void gbpvg_qemu_raise_gpu_irq(void *ctx, uint32_t status_bits)
{
    GBPvgState *s = ctx;

    s->n_irq_gpu++;
    s->intr_status_gpu |= status_bits;
    if (gbpvg_msi_enabled(s)) {
        msi_notify(&s->pdev, 0);
    } else {
        pci_set_irq(&s->pdev, 1);
    }
}

static void gbpvg_qemu_on_display_setup(void *ctx);
static void gbpvg_qemu_display_present_complete(void *ctx);
static void gbpvg_qemu_display_present(void *ctx, uint32_t pipe, uint32_t surface_id);
static void gbpvg_qemu_cursor_glyph(void *ctx, uint32_t task, uint64_t voff, uint64_t mapped_len, uint64_t stride,
                                    uint32_t w, uint32_t h, uint32_t hot_x, uint32_t hot_y);
static void gbpvg_qemu_cursor_show(void *ctx, bool show);

static void gbpvg_qemu_on_online_ack(void *ctx)
{
    GBPvgState *s = ctx;

    if (s->online_retry_timer) {
        timer_del(s->online_retry_timer);
    }
    if (s->vbl_timer) {
        timer_mod(s->vbl_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + GPVG_VBL_INTERVAL_MS);
    }
}

/* Stage 1 (2026-08-01, see gb_pvg_proto.md's "Rendering backend" section /
 * deep-munching-toast.md's plan): still no real Metal execution - this
 * cycles a small fixed palette on each real, guest-triggered PRESENT_FRAME/
 * DISPLAY_SWAP event (gbpvg_decode_handle_child_present()'s present_frame
 * callback), proving the guest-event -> visible-screen-change chain works
 * end-to-end. Colors are chosen distinct from both Stage 0's test pattern
 * (0xff2060c0) and any real macOS boot output, so which stage produced a
 * given frame stays unambiguous during verification. Writes directly into
 * fb_bar's real RAM (the same buffer Stage 0's surface is backed by, no
 * copy) - only valid once Stage 0 has created the surface at least once;
 * a present before that point is a no-op rather than touching memory no
 * surface points at yet. */
static const uint32_t gbpvg_present_palette[] = {
    0xffc02060u, /* magenta-ish, distinct from Stage 0's blue */
    0xff60c020u, /* green-ish */
    0xffc0a020u, /* amber-ish */
};

/* Stage 2 (2026-08-01) - real Vulkan, linked directly into this process.
 * Architecture and init sequence (instance -> physical device -> queue
 * family -> device -> command pool/buffer -> fence) modeled directly on
 * this project's own backend/vk_backend.c (gbv_vk_init(), the proven,
 * already-building-in-this-toolchain reference for THIS exact pattern) -
 * not linked or called into (that file is compiled into a *separate*
 * daemon process, greenboost-vgpud, for the unrelated gb-vgpu device; see
 * its own gbv_connect_backend()/socket_path handling - a different,
 * deliberately more complex architecture than gb-pvg's, which embeds
 * Vulkan directly in the QEMU process instead). Written fresh, adapted:
 * one shared VK_FORMAT_B8G8R8A8_UNORM image (that exact byte order,
 * B-G-R-A in memory, is what Stage 0/1 already proved QEMU's own
 * qemu_default_pixman_format(32, true) expects - confirmed empirically,
 * not assumed, from Stage 0/1's own pixel-exact screendump verification -
 * so no format conversion is needed on readback). No render pass/
 * framebuffer - vkCmdClearColorImage direct to the image is sufficient
 * for "prove the pipeline," matching Stage 2's own scope (real GPU
 * clear+submit+readback works end-to-end; real Metal command
 * translation is explicitly NOT this step, see gb_pvg_proto.md). */

static uint32_t gbpvg_vk_find_memory_type(GBPvgState *s, uint32_t type_bits,
                                            VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mp;
    uint32_t i;

    vkGetPhysicalDeviceMemoryProperties(s->vk_phys, &mp);
    for (i = 0; i < mp.memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) &&
            (mp.memoryTypes[i].propertyFlags & want) == want) {
            return i;
        }
    }
    return UINT32_MAX;
}

static bool gbpvg_vk_init(GBPvgState *s)
{
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    uint32_t dev_count = 0, qf_count = 0, i, mt;
    VkPhysicalDevice *devs;
    VkQueueFamilyProperties *qfs;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkImageCreateInfo imgci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkMemoryRequirements req;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    float prio = 1.0f;

    app.pApplicationName = "gb-pvg";
    app.apiVersion = VK_API_VERSION_1_2;
    ici.pApplicationInfo = &app;
    if (vkCreateInstance(&ici, NULL, &s->vk_instance) != VK_SUCCESS) {
        qemu_log_mask(LOG_UNIMP, "gb-pvg: Stage 2 vkCreateInstance failed, "
                      "falling back to Stage 1 CPU cycling\n");
        return false;
    }

    vkEnumeratePhysicalDevices(s->vk_instance, &dev_count, NULL);
    if (dev_count == 0) {
        qemu_log_mask(LOG_UNIMP, "gb-pvg: Stage 2 no Vulkan physical devices\n");
        goto fail_instance;
    }
    devs = g_new0(VkPhysicalDevice, dev_count);
    vkEnumeratePhysicalDevices(s->vk_instance, &dev_count, devs);
    s->vk_phys = devs[0];
    for (i = 0; i < dev_count; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devs[i], &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            s->vk_phys = devs[i];
            break;
        }
    }
    g_free(devs);

    vkGetPhysicalDeviceQueueFamilyProperties(s->vk_phys, &qf_count, NULL);
    qfs = g_new0(VkQueueFamilyProperties, qf_count);
    vkGetPhysicalDeviceQueueFamilyProperties(s->vk_phys, &qf_count, qfs);
    s->vk_queue_family = UINT32_MAX;
    for (i = 0; i < qf_count; i++) {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            s->vk_queue_family = i;
            break;
        }
    }
    g_free(qfs);
    if (s->vk_queue_family == UINT32_MAX) {
        qemu_log_mask(LOG_UNIMP, "gb-pvg: Stage 2 no graphics-capable "
                      "Vulkan queue family\n");
        goto fail_instance;
    }

    qci.queueFamilyIndex = s->vk_queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    if (vkCreateDevice(s->vk_phys, &dci, NULL, &s->vk_dev) != VK_SUCCESS) {
        qemu_log_mask(LOG_UNIMP, "gb-pvg: Stage 2 vkCreateDevice failed\n");
        goto fail_instance;
    }
    vkGetDeviceQueue(s->vk_dev, s->vk_queue_family, 0, &s->vk_queue);

    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = s->vk_queue_family;
    if (vkCreateCommandPool(s->vk_dev, &pci, NULL, &s->vk_pool) != VK_SUCCESS) {
        goto fail_device;
    }
    cbai.commandPool = s->vk_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(s->vk_dev, &cbai, &s->vk_cmd) != VK_SUCCESS) {
        goto fail_pool;
    }
    if (vkCreateFence(s->vk_dev, &fci, NULL, &s->vk_fence) != VK_SUCCESS) {
        goto fail_pool;
    }

    imgci.imageType = VK_IMAGE_TYPE_2D;
    imgci.format = VK_FORMAT_B8G8R8A8_UNORM;
    imgci.extent = (VkExtent3D){ GPVG_FB_DEFAULT_WIDTH, GPVG_FB_DEFAULT_HEIGHT, 1 };
    imgci.mipLevels = 1;
    imgci.arrayLayers = 1;
    imgci.samples = VK_SAMPLE_COUNT_1_BIT;
    imgci.tiling = VK_IMAGE_TILING_OPTIMAL;
    imgci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    imgci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imgci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(s->vk_dev, &imgci, NULL, &s->vk_image) != VK_SUCCESS) {
        goto fail_pool;
    }
    vkGetImageMemoryRequirements(s->vk_dev, s->vk_image, &req);
    mt = gbpvg_vk_find_memory_type(s, req.memoryTypeBits,
                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) {
        goto fail_image;
    }
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (vkAllocateMemory(s->vk_dev, &mai, NULL, &s->vk_image_mem) != VK_SUCCESS) {
        goto fail_image;
    }
    vkBindImageMemory(s->vk_dev, s->vk_image, s->vk_image_mem, 0);

    /* Stage 5's real depth image - see struct GBPvgState's own comment on
     * vk_depth_image for why this exists. D32_SFLOAT is the standard
     * depth-only format; no VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
     * needed for a clear+readback operation, only TRANSFER_DST/SRC (a
     * real render pass with actual draw calls would need that bit too -
     * out of scope for this narrow first step). Best-effort: if depth
     * image creation fails for any reason, vk_ready still becomes true
     * (the color-only path from Stage 2 keeps working) - the depth-clear
     * execution path itself checks vk_depth_image != VK_NULL_HANDLE
     * before ever using it. */
    imgci.format = VK_FORMAT_D32_SFLOAT;
    imgci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateImage(s->vk_dev, &imgci, NULL, &s->vk_depth_image) == VK_SUCCESS) {
        vkGetImageMemoryRequirements(s->vk_dev, s->vk_depth_image, &req);
        mt = gbpvg_vk_find_memory_type(s, req.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt != UINT32_MAX) {
            mai.allocationSize = req.size;
            mai.memoryTypeIndex = mt;
            if (vkAllocateMemory(s->vk_dev, &mai, NULL, &s->vk_depth_image_mem) == VK_SUCCESS) {
                vkBindImageMemory(s->vk_dev, s->vk_depth_image, s->vk_depth_image_mem, 0);
            } else {
                vkDestroyImage(s->vk_dev, s->vk_depth_image, NULL);
                s->vk_depth_image = VK_NULL_HANDLE;
            }
        } else {
            vkDestroyImage(s->vk_dev, s->vk_depth_image, NULL);
            s->vk_depth_image = VK_NULL_HANDLE;
        }
    } else {
        s->vk_depth_image = VK_NULL_HANDLE;
    }

    {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(s->vk_phys, &p);
        qemu_log_mask(LOG_UNIMP, "gb-pvg: Stage 2 Vulkan ready on device "
                      "'%s' (depth image %s)\n", p.deviceName,
                      s->vk_depth_image != VK_NULL_HANDLE ? "ready" : "unavailable");
    }
    s->vk_ready = true;
    return true;

fail_image:
    vkDestroyImage(s->vk_dev, s->vk_image, NULL);
    s->vk_image = VK_NULL_HANDLE;
fail_pool:
    vkDestroyCommandPool(s->vk_dev, s->vk_pool, NULL);
fail_device:
    vkDestroyDevice(s->vk_dev, NULL);
    s->vk_dev = VK_NULL_HANDLE;
fail_instance:
    vkDestroyInstance(s->vk_instance, NULL);
    s->vk_instance = VK_NULL_HANDLE;
    qemu_log_mask(LOG_UNIMP,
                  "gb-pvg: Stage 2 Vulkan init failed, falling back to "
                  "Stage 1 CPU cycling\n");
    return false;
}

static void gbpvg_vk_shutdown(GBPvgState *s)
{
    if (!s->vk_ready) {
        return;
    }
    vkDeviceWaitIdle(s->vk_dev);
    if (s->vk_depth_image_mem) {
        vkFreeMemory(s->vk_dev, s->vk_depth_image_mem, NULL);
    }
    if (s->vk_depth_image) {
        vkDestroyImage(s->vk_dev, s->vk_depth_image, NULL);
    }
    if (s->vk_image_mem) {
        vkFreeMemory(s->vk_dev, s->vk_image_mem, NULL);
    }
    if (s->vk_image) {
        vkDestroyImage(s->vk_dev, s->vk_image, NULL);
    }
    vkDestroyFence(s->vk_dev, s->vk_fence, NULL);
    vkDestroyCommandPool(s->vk_dev, s->vk_pool, NULL);
    vkDestroyDevice(s->vk_dev, NULL);
    vkDestroyInstance(s->vk_instance, NULL);
    s->vk_ready = false;
}

/* Real clear+submit+readback for one frame - the actual "prove the GPU
 * pipeline works" step. Returns false (caller falls back to the CPU path)
 * on any Vulkan failure; a transient GPU error should degrade gracefully,
 * never take the device down. */
static bool gbpvg_vk_render_frame(GBPvgState *s, uint32_t argb, uint8_t *dst_rgba_bgra)
{
    VkCommandBufferBeginInfo cbbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    VkClearColorValue clear;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory staging_mem = VK_NULL_HANDLE;
    VkMemoryRequirements req;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkBufferImageCopy region = {0};
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkDeviceSize buf_bytes = (VkDeviceSize)GPVG_FB_DEFAULT_WIDTH * GPVG_FB_DEFAULT_HEIGHT * 4;
    uint32_t mt;
    bool ok = false;
    void *mapped;

    /* Same in-memory byte order Stage 0/1 already confirmed empirically:
     * argb is 0xAARRGGBB as a value; VK_FORMAT_B8G8R8A8_UNORM stores
     * bytes B,G,R,A - matching what QEMU's pixman surface expects with
     * no conversion, same as Stage 0/1's direct writes. */
    clear.float32[0] = ((argb >> 16) & 0xff) / 255.0f; /* R */
    clear.float32[1] = ((argb >> 8) & 0xff) / 255.0f;  /* G */
    clear.float32[2] = (argb & 0xff) / 255.0f;          /* B */
    clear.float32[3] = ((argb >> 24) & 0xff) / 255.0f;  /* A */

    vkResetCommandBuffer(s->vk_cmd, 0);
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(s->vk_cmd, &cbbi) != VK_SUCCESS) {
        return false;
    }

    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = s->vk_image;
    barrier.subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(s->vk_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);

    vkCmdClearColorImage(s->vk_cmd, s->vk_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          &clear, 1, &barrier.subresourceRange);

    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(s->vk_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);

    bci.size = buf_bytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(s->vk_dev, &bci, NULL, &staging) != VK_SUCCESS) {
        return false;
    }
    vkGetBufferMemoryRequirements(s->vk_dev, staging, &req);
    mt = gbpvg_vk_find_memory_type(s, req.memoryTypeBits,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == UINT32_MAX) {
        vkDestroyBuffer(s->vk_dev, staging, NULL);
        return false;
    }
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (vkAllocateMemory(s->vk_dev, &mai, NULL, &staging_mem) != VK_SUCCESS) {
        vkDestroyBuffer(s->vk_dev, staging, NULL);
        return false;
    }
    vkBindBufferMemory(s->vk_dev, staging, staging_mem, 0);

    region.imageSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageExtent = (VkExtent3D){ GPVG_FB_DEFAULT_WIDTH, GPVG_FB_DEFAULT_HEIGHT, 1 };
    vkCmdCopyImageToBuffer(s->vk_cmd, s->vk_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            staging, 1, &region);
    vkEndCommandBuffer(s->vk_cmd);

    vkResetFences(s->vk_dev, 1, &s->vk_fence);
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s->vk_cmd;
    if (vkQueueSubmit(s->vk_queue, 1, &si, s->vk_fence) != VK_SUCCESS) {
        goto out;
    }
    vkWaitForFences(s->vk_dev, 1, &s->vk_fence, VK_TRUE, UINT64_MAX);

    if (vkMapMemory(s->vk_dev, staging_mem, 0, buf_bytes, 0, &mapped) == VK_SUCCESS) {
        memcpy(dst_rgba_bgra, mapped, buf_bytes);
        vkUnmapMemory(s->vk_dev, staging_mem);
        ok = true;
    }

out:
    vkDestroyBuffer(s->vk_dev, staging, NULL);
    vkFreeMemory(s->vk_dev, staging_mem, NULL);
    return ok;
}

/* Stage 5 (2026-08-01): the first real *command execution* this device
 * performs - see struct GBPvgState's own comment on vk_depth_image for
 * the full reasoning. Clears the real depth image to clear_depth (a
 * genuine, guest-supplied value decoded from a real EXEC_INDIRECT2
 * RenderDescribeRenderPass segment - see gb_pvg_proto.md's "Real semantic
 * progress" section for how that value was confirmed, not guessed), then
 * reads the actual cleared value back from GPU memory into *out_readback
 * - a real, verifiable round-trip, not just "we issued the command so it
 * must have worked." Returns false (caller degrades gracefully) on any
 * Vulkan failure or if the depth image wasn't successfully created at
 * init time. Deliberately narrow: one depth-clear operation, no render
 * pass object, no draw calls, no shaders - proving the decode-to-real-
 * execution architecture works end-to-end for the one real, confirmed
 * semantic this project has, not a claim of general Metal execution. */
static bool gbpvg_vk_execute_render_pass_depth_clear(GBPvgState *s, double clear_depth,
                                                        float *out_readback)
{
    VkCommandBufferBeginInfo cbbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    VkClearDepthStencilValue clear = {0};
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory staging_mem = VK_NULL_HANDLE;
    VkMemoryRequirements req;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkBufferImageCopy region = {0};
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkDeviceSize buf_bytes = (VkDeviceSize)GPVG_FB_DEFAULT_WIDTH * GPVG_FB_DEFAULT_HEIGHT * 4;
    uint32_t mt;
    bool ok = false;
    void *mapped;

    if (s->vk_depth_image == VK_NULL_HANDLE) {
        return false;
    }

    /* D32_SFLOAT's own real, defined range is [0.0, 1.0] - a guest value
     * outside that (this project's own untrusted-input discipline: this
     * is still driver-controlled data, even when the specific bytes have
     * been confirmed to make sense once) is clamped, not passed through
     * raw to a Vulkan call whose behavior outside that range is
     * undefined. */
    clear.depth = (float)(clear_depth < 0.0 ? 0.0 : (clear_depth > 1.0 ? 1.0 : clear_depth));

    vkResetCommandBuffer(s->vk_cmd, 0);
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(s->vk_cmd, &cbbi) != VK_SUCCESS) {
        return false;
    }

    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = s->vk_depth_image;
    barrier.subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(s->vk_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);

    vkCmdClearDepthStencilImage(s->vk_cmd, s->vk_depth_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 &clear, 1, &barrier.subresourceRange);

    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(s->vk_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);

    /* Only read back one texel - this is a verification readback (did
     * the real clear value round-trip through real GPU memory), not a
     * depth-buffer visualization pipeline. buf_bytes/region below use
     * the single-texel size, deliberately not the full-frame size
     * gbpvg_vk_render_frame's own staging buffer uses. */
    buf_bytes = 4; /* one D32_SFLOAT texel */
    bci.size = buf_bytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(s->vk_dev, &bci, NULL, &staging) != VK_SUCCESS) {
        return false;
    }
    vkGetBufferMemoryRequirements(s->vk_dev, staging, &req);
    mt = gbpvg_vk_find_memory_type(s, req.memoryTypeBits,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == UINT32_MAX) {
        vkDestroyBuffer(s->vk_dev, staging, NULL);
        return false;
    }
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (vkAllocateMemory(s->vk_dev, &mai, NULL, &staging_mem) != VK_SUCCESS) {
        vkDestroyBuffer(s->vk_dev, staging, NULL);
        return false;
    }
    vkBindBufferMemory(s->vk_dev, staging, staging_mem, 0);

    region.imageSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
    region.imageExtent = (VkExtent3D){ 1, 1, 1 }; /* one texel */
    vkCmdCopyImageToBuffer(s->vk_cmd, s->vk_depth_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            staging, 1, &region);
    vkEndCommandBuffer(s->vk_cmd);

    vkResetFences(s->vk_dev, 1, &s->vk_fence);
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s->vk_cmd;
    if (vkQueueSubmit(s->vk_queue, 1, &si, s->vk_fence) != VK_SUCCESS) {
        goto out;
    }
    vkWaitForFences(s->vk_dev, 1, &s->vk_fence, VK_TRUE, UINT64_MAX);

    if (vkMapMemory(s->vk_dev, staging_mem, 0, buf_bytes, 0, &mapped) == VK_SUCCESS) {
        memcpy(out_readback, mapped, sizeof(*out_readback));
        vkUnmapMemory(s->vk_dev, staging_mem);
        ok = true;
    }

out:
    vkDestroyBuffer(s->vk_dev, staging, NULL);
    vkFreeMemory(s->vk_dev, staging_mem, NULL);
    return ok;
}

static bool gbpvg_xvk_active(GBPvgState *s);

static void gbpvg_qemu_present_frame(void *ctx)
{
    GBPvgState *s = ctx;

    /* The real executor presents surfaces itself (gbpvg_xvk_present); the old
     * hypothesis-driven color stages only run when it is unavailable. */
    if (gbpvg_xvk_active(s)) {
        return;
    }
    DisplaySurface *surface;
    uint32_t color;
    bool from_real_data = false;
    const char *color_source = "fixed palette";

    if (!s->con) {
        return;
    }
    surface = qemu_console_surface(s->con);
    if (!surface || surface_width(surface) != GPVG_FB_DEFAULT_WIDTH ||
        surface_height(surface) != GPVG_FB_DEFAULT_HEIGHT) {
        return; /* Stage 0 hasn't created the real surface yet - no-op */
    }

    /* Stage 4 hook (2026-08-01, no-boot development window): when the
     * decode core has parsed a real segment header (see gbpvg_decode_
     * state's last_real_segment_header, populated by
     * gbpvg_decode_parse_segment_header() in the EXEC_INDIRECT2 handler),
     * derive the color from its structurally-confirmed fields
     * (segment_size/encoder_type/inner_opcode - see struct
     * gbpvg_decode_segment_header's own comment for exactly what's
     * confirmed vs. not) instead of raw, position-arbitrary first-3-bytes.
     * This is a strict improvement over Stage 3's approach, not a new
     * claim: these three fields are independently confirmed real
     * (segment_size/encoder_type byte-for-byte matched against
     * gb_pvg_proto.md's own hand-decoded BREAKTHROUGH sample, inner_opcode
     * cross-validated against libapplegfx-vulkan's own kext-disassembly-
     * sourced opcode table), unlike an arbitrary byte offset that happens
     * to fall inside whatever the inner opcode's own still-unresolved
     * field layout is. Falls back to Stage 3's raw-bytes approach when a
     * segment header wasn't parsed (short buffer), then to the cycling
     * palette when no real content has been seen yet this boot - the same
     * layered-fallback discipline every earlier stage here already uses. */
    /* Stage 5 (2026-08-01): real command execution, tried first, ahead of
     * every earlier stage's "derive a color from bytes" approach - see
     * struct GBPvgState's own comment on vk_depth_image and gbpvg_vk_
     * execute_render_pass_depth_clear()'s own comment for the full
     * reasoning. When the same real EXEC_INDIRECT2 decoded a confirmed
     * RenderDescribeRenderPass depth-attachment hypothesis, actually
     * clear the real depth image to that real, guest-supplied value and
     * read the result back - genuine GPU execution of a genuine decoded
     * command, not a palette lookup. Falls through to Stage 4 (and below)
     * on any failure - depth image unavailable, Vulkan transient error,
     * or (the common case per this project's own real content is rare
     * finding) no valid hypothesis this frame at all.
     *
     * CORRECTED (2026-08-01, caught before this ever reached a boot):
     * the original gate only checked `.valid` (the struct successfully
     * parsed - i.e. enough bytes were captured), not whether the guest
     * actually *requested* a clear. `.valid` says nothing about
     * load_action's real value - a future real sample with
     * load_action==0 (MTLLoadActionDontCare) or 1 (MTLLoadActionLoad)
     * would have had this code clear the depth buffer anyway, executing
     * an operation the guest never asked for. MTLLoadActionClear==2 is
     * public Apple API, not reverse-engineered - checking it explicitly
     * is what makes this "execute the command the guest issued" rather
     * than "execute a clear whenever we happen to have a clear_depth
     * value lying around". */
    if (s->decode.last_real_render_pass_depth_hypothesis.valid &&
        s->decode.last_real_render_pass_depth_hypothesis.load_action == 2u &&
        s->vk_ready) {
        float readback = 0.0f;

        if (gbpvg_vk_execute_render_pass_depth_clear(
                s, s->decode.last_real_render_pass_depth_hypothesis.clear_depth, &readback)) {
            uint8_t gray = (uint8_t)(readback * 255.0f);

            dpy_gfx_update_full(s->con);
            qemu_log_mask(LOG_UNIMP,
                          "gb-pvg: Stage 5 present_frame - REAL command execution: "
                          "vkCmdClearDepthStencilImage(depth=%g) executed and read back "
                          "as %g (guest-supplied value from a real decoded "
                          "RenderDescribeRenderPass segment, grayscale=0x%02x)\n",
                          s->decode.last_real_render_pass_depth_hypothesis.clear_depth,
                          (double)readback, gray);
            /* Also drive the real, visible display surface with the
             * genuine readback value (grayscale: depth 1.0 = white,
             * 0.0 = black) via the existing Stage 2 color pipeline, so
             * the executed operation's real result is what's on screen,
             * not a separate, disconnected side-channel log line. */
            color = 0xff000000u | ((uint32_t)gray << 16) | ((uint32_t)gray << 8) | gray;
            if (gbpvg_vk_render_frame(s, color, (uint8_t *)surface_data(surface))) {
                return;
            }
        }
    }

    if (s->decode.last_real_segment_header.valid) {
        const struct gbpvg_decode_segment_header *seg = &s->decode.last_real_segment_header;
        /* Secondary, explicitly heuristic debug perturbation (2026-08-01):
         * when gbpvg_decode_scan_double_candidates() found a plausible
         * double on this same sample, fold a coarse quantization of it
         * into the green channel's low bits - never the primary signal
         * (that's always the segment header's own confirmed fields
         * above), just a visual "a heuristic double candidate exists this
         * frame" indicator for boot-test diagnosis. Deliberately coarse
         * (mod 8) so it perturbs, not dominates, the encoder_type-derived
         * green base value. */
        uint8_t double_perturb = 0;

        if (s->decode.last_real_double_candidate_valid) {
            double v = s->decode.last_real_double_candidate_value;
            double_perturb = (uint8_t)(((int64_t)(v * 8.0)) & 0x7);
        }

        color = 0xff000000u
              | ((uint32_t)(seg->inner_opcode & 0xffu) << 16)
              | ((uint32_t)((seg->encoder_type * 37u) ^ double_perturb) << 8)
              | (uint8_t)(seg->segment_size >> 4);
        from_real_data = true;
        color_source = s->decode.last_real_double_candidate_valid
            ? "parsed segment header + double candidate (Stage 4)"
            : "parsed segment header (Stage 4)";
    } else if (s->decode.last_real_cmdbuf_valid && s->decode.last_real_cmdbuf_len >= 3) {
        const uint8_t *b = s->decode.last_real_cmdbuf;
        color = 0xff000000u | ((uint32_t)b[0] << 16) | ((uint32_t)b[1] << 8) | b[2];
        from_real_data = true;
        color_source = "raw EXEC_INDIRECT2 bytes (Stage 3)";
    } else {
        color = gbpvg_present_palette[s->present_color_index %
                                       ARRAY_SIZE(gbpvg_present_palette)];
        s->present_color_index++;
    }

    if (s->vk_ready &&
        gbpvg_vk_render_frame(s, color, (uint8_t *)surface_data(surface))) {
        dpy_gfx_update_full(s->con);
        qemu_log_mask(LOG_UNIMP,
                      "gb-pvg: Stage 2 present_frame - real Vulkan clear+"
                      "readback to 0x%08x (%s, guest-triggered, no real "
                      "command execution)\n", color, color_source);
        return;
    }

    /* Stage 1 fallback: Vulkan unavailable or a transient failure this
     * frame - raw CPU write, so a present still visibly happens either
     * way rather than silently dropping the guest event. */
    {
        uint32_t *px = (uint32_t *)surface_data(surface);
        uint32_t count = GPVG_FB_DEFAULT_WIDTH * GPVG_FB_DEFAULT_HEIGHT;
        uint32_t i;

        for (i = 0; i < count; i++) {
            px[i] = color;
        }
    }
    dpy_gfx_update_full(s->con);
    qemu_log_mask(LOG_UNIMP,
                  "gb-pvg: Stage 1 present_frame (CPU fallback) - %s "
                  "display to 0x%08x (guest-triggered, no real command "
                  "execution)\n",
                  from_real_data ? "set from real EXEC_INDIRECT2 bytes" : "cycled",
                  color);
}

/* Ring-kick-to-stamp latency: the executor is synchronous, so the time a doorbell write takes to
 * return is the time the guest waits for its stamp. A kick over 100 ms is logged (this is the number
 * the async worker must beat) and everything lands in the STATS line. */
static void gbpvg_kick_latency(GBPvgState *s, int64_t us, const char *which)
{
    s->kick_n++;
    s->kick_sum_us += (uint64_t)us;
    if ((uint64_t)us > s->kick_max_us) {
        s->kick_max_us = (uint64_t)us;
    }
    if (us >= 10000) {
        s->kick_over10++;
    }
    if (us >= 100000) {
        s->kick_over100++;
        qemu_log_mask(LOG_UNIMP, "gb-pvg: slow %s kick: %"PRId64" ms between doorbell and stamp\n", which, us / 1000);
    }
}

static int64_t gbpvg_qemu_now_us(void *ctx)
{
    (void)ctx;
    return g_get_monotonic_time();
}

static void gbpvg_qemu_resume_channel(void *ctx, uint32_t chan1based)
{
    GBPvgState *s = ctx;

    if (chan1based >= 1 && chan1based <= 64) {
        s->resume_mask |= 1ull << (chan1based - 1);
        qemu_bh_schedule(s->resume_bh);
    }
}

static void gbpvg_resume_bh(void *opaque)
{
    GBPvgState *s = opaque;
    uint64_t mask = s->resume_mask;
    uint32_t ch;

    s->resume_mask = 0;
    for (ch = 1; ch <= 64 && mask; ch++, mask >>= 1) {
        if (mask & 1u) {
            int64_t t0 = g_get_monotonic_time();

            gbpvg_decode_kick_child(&s->decode, ch);
            gbpvg_kick_latency(s, g_get_monotonic_time() - t0, "resumed");
        }
    }
}

static void gbpvg_qemu_log_unimp(void *ctx, const char *line)
{
    (void)ctx;
    qemu_log_mask(LOG_UNIMP, "%s\n", line);
}

static void gbpvg_qemu_log_warn(void *ctx, const char *line)
{
    (void)ctx;
    gbpvg_logf(GBC_DISPLAY, GBL_WARN, "%s", line);
}

static void gbpvg_qemu_log_guest_error(void *ctx, const char *line)
{
    (void)ctx;
    qemu_log_mask(LOG_GUEST_ERROR, "%s\n", line);
}

#include "gb-pvg-vk.inc.c"

static const struct gbpvg_decode_ops gbpvg_decode_ops_impl = {
    .mem_read = gbpvg_qemu_mem_read,
    .mem_write = gbpvg_qemu_mem_write,
    .host_ptr = gbpvg_qemu_host_ptr,
    .raise_gpu_irq = gbpvg_qemu_raise_gpu_irq,
    .on_online_ack = gbpvg_qemu_on_online_ack,
    .on_display_setup = gbpvg_qemu_on_display_setup,
    .display_present_complete = gbpvg_qemu_display_present_complete,
    .display_present = gbpvg_qemu_display_present,
    .cursor_glyph = gbpvg_qemu_cursor_glyph,
    .cursor_show = gbpvg_qemu_cursor_show,
    .present_frame = gbpvg_qemu_present_frame,
    .now_us = gbpvg_qemu_now_us,
    .resume_channel = gbpvg_qemu_resume_channel,
    .log_unimp = gbpvg_qemu_log_unimp,
    .log_guest_error = gbpvg_qemu_log_guest_error,
    .log_warn = gbpvg_qemu_log_warn,
};

/* The display page's event words (see gb_pvg_proto.h): +0x100 is the pending
 * word the host sets and the guest read-clears; +0x104 is the enable mask the
 * guest owns. The host may only raise a class the guest has enabled, or the bit
 * is never cleared. */
static uint32_t gbpvg_page_read32(GBPvgState *s, uint32_t off)
{
    uint32_t v = 0;

    if (pci_dma_read(&s->pdev, s->decode.shared_state_gpa + off, &v, sizeof(v)) != MEMTX_OK) {
        return 0;
    }
    return v;
}

static void gbpvg_page_write32(GBPvgState *s, uint32_t off, uint32_t v)
{
    if (pci_dma_write(&s->pdev, s->decode.shared_state_gpa + off, &v, sizeof(v)) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "gb-pvg: display page write at +0x%x failed\n", off);
    }
}

#define GPVG_PAGE_PENDING_OFF 0x100u
#define GPVG_PAGE_ENABLE_OFF  0x104u

static uint32_t gbpvg_display_ports(void)
{
    const char *e = getenv("GBPVG_DISPLAY_PORTS");
    long v = e ? strtol(e, NULL, 0) : 1;

    return (v >= 0 && v <= 64) ? (uint32_t)v : 1u;
}

static void gbpvg_qemu_on_display_setup(void *ctx)
{
    GBPvgState *s = ctx;

    /* A (re)latched page restarts the ONLINE handshake. */
    s->online_retry_count = 0;
    if (s->online_retry_timer) {
        timer_mod(s->online_retry_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
    }
}

static void gbpvg_qemu_display_present_complete(void *ctx)
{
    GBPvgState *s = ctx;

    if (!s->decode.shared_state_known || !s->decode.online_acked) {
        return;
    }
    if (gbpvg_page_read32(s, GPVG_PAGE_ENABLE_OFF) & GPVG_PENDING_PRESENT_COMPLETE) {
        uint32_t pending = gbpvg_page_read32(s, GPVG_PAGE_PENDING_OFF);

        gbpvg_page_write32(s, GPVG_PAGE_PENDING_OFF,
                           (pending & ~GPVG_PENDING_ONLINE) | GPVG_PENDING_PRESENT_COMPLETE);
        s->n_present_complete++;
        gbpvg_raise_disp_irq(s);
    }
}

/* The guest's pointer image: handed to the console so the UI draws it as the host pointer over the display
 * (CURSOR_GLYPH carries BGRA rows in a task mapping; QEMUCursor wants the same bytes as 0xAARRGGBB words). */
static void gbpvg_qemu_cursor_glyph(void *ctx, uint32_t task, uint64_t voff, uint64_t mapped_len, uint64_t stride,
                                    uint32_t w, uint32_t h, uint32_t hot_x, uint32_t hot_y)
{
    GBPvgState *s = ctx;
    QEMUCursor *c;
    uint32_t y;

    if (!w || !h || w > 512 || h > 512 || stride < (uint64_t)w * 4 || hot_x >= w || hot_y >= h ||
        mapped_len < (uint64_t)(h - 1) * stride + (uint64_t)w * 4) {
        gbpvg_logf(GBC_DISPLAY, GBL_WARN, "cursor glyph rejected: %ux%u stride=%"PRIu64" hot=(%u,%u) mapped=%"PRIu64, w, h, stride,
                   hot_x, hot_y, mapped_len);
        return;
    }
    c = cursor_alloc((int)w, (int)h);
    for (y = 0; y < h; y++) {
        if (!gbpvg_exec_task_read(&s->decode, task, voff + (uint64_t)y * stride, (uint8_t *)(c->data + (size_t)y * w),
                                  (uint64_t)w * 4u)) {
            gbpvg_logf(GBC_DISPLAY, GBL_WARN, "cursor glyph row %u unreadable (task=%u voff=0x%"PRIx64")", y, task, voff);
            cursor_unref(c);
            return;
        }
    }
    c->hot_x = (int)hot_x;
    c->hot_y = (int)hot_y;
    if (s->cursor) {
        cursor_unref(s->cursor);
    }
    s->cursor = c;
    cursor_ref(c);
    {
        uint32_t n_opaque = 0, n_any = 0, i;

        for (i = 0; i < w * h; i++) {
            uint32_t a = c->data[i] >> 24;

            n_any += a != 0;
            n_opaque += a == 0xff;
        }
        gbpvg_logf(GBC_DISPLAY, GBL_INFO, "cursor glyph %ux%u hot=(%u,%u) shown=%d visible_px=%u opaque_px=%u first_px=0x%08x",
                   w, h, hot_x, hot_y, !s->cursor_hidden, n_any, n_opaque, c->data[0]);
    }
    if (!s->cursor_hidden) {
        dpy_cursor_define(s->con, c);
    }
    cursor_unref(c);
}

static void gbpvg_qemu_cursor_show(void *ctx, bool show)
{
    GBPvgState *s = ctx;

    s->cursor_hidden = !show;
    if (show && s->cursor) {
        dpy_cursor_define(s->con, s->cursor);
    } else if (!show) {
        QEMUCursor *blank = cursor_alloc(1, 1);

        dpy_cursor_define(s->con, blank);          /* fully transparent 1x1 */
        cursor_unref(blank);
    }
    gbpvg_logf(GBC_DISPLAY, GBL_INFO, "cursor show=%d", show);
}

static void gbpvg_qemu_display_present(void *ctx, uint32_t pipe, uint32_t surface_id)
{
    GBPvgState *s = ctx;

    s->n_present_events++;
    gbpvg_xvk_present(ctx, pipe, surface_id);
}

/* One snapshot line every 5 s: the numbers that tell, at a glance, whether the
 * guest is alive, what it armed, and how far execution got. */
static void gbpvg_stats_tick(void *opaque)
{
    GBPvgState *s = opaque;
    int64_t now = gbpvg_now_ms();
    double dt = (double)(now - s->stats_last_ms) / 1000.0;
    uint32_t pending = 0, enable = 0;
    const struct gbpvg_exec_stats *st = s->decode.exec_stats;
    const struct gbpvg_xvk *x = s->xvk;

    s->stats_last_ms = now;
    if (s->decode.shared_state_known) {
        pending = gbpvg_page_read32(s, GPVG_PAGE_PENDING_OFF);
        enable = gbpvg_page_read32(s, GPVG_PAGE_ENABLE_OFF);
    }
    gbpvg_logf(GBC_STATS, GBL_INFO,
               "dt=%.1f display{known=%d acked=%d idx=%u pending=0x%x enable=0x%x} "
               "irq{disp=%"PRIu64" gpu=%"PRIu64" vbl=%"PRIu64" present_complete=%"PRIu64"} "
               "present{events=%"PRIu64" shown=%"PRIu64" missing=%"PRIu64"} "
               "exec{packets=%"PRIu64" cmdbufs=%"PRIu64" records=%"PRIu64" unknown=%"PRIu64
               " malformed=%"PRIu64" fetch_fail=%"PRIu64" passes=%"PRIu64" draws=%"PRIu64"} "
               "vk{ok=%d passes=%"PRIu64" skipped=%"PRIu64" images=%"PRIu64" bufs=%"PRIu64
               " buf_up=%"PRIu64" tex_up=%"PRIu64" smp=%"PRIu64" draws_rec=%"PRIu64
               " unresolved=%"PRIu64" surf_up=%"PRIu64" backing_missing=%"PRIu64" pass_ms=%"PRIu64" max_pass_ms=%"PRIu64" slow=%"PRIu64" pipe_ms=%"PRIu64" max_pipe_ms=%"PRIu64"} "
               "draw{exec=%"PRIu64" skip_pipe=%"PRIu64" skip_res=%"PRIu64" pipes=%"PRIu64" pipes_failed=%"PRIu64
               " misaligned=%"PRIu64"} "
               "shader{queued=%"PRIu64" ready=%"PRIu64" failed=%"PRIu64" cache_hits=%"PRIu64
               " wait_timeouts=%"PRIu64" xlate_ms=%"PRIu64"} "
               "kick{n=%"PRIu64" avg_us=%"PRIu64" max_ms=%"PRIu64" over10ms=%"PRIu64" over100ms=%"PRIu64" resumed=%u} "
               "log{lines=%"PRIu64" dropped=%"PRIu64" err=%"PRIu64" warn=%"PRIu64"} "
               "dirty{on=%d arms=%"PRIu64" scans=%"PRIu64" pages=%"PRIu64" clean=%"PRIu64" fallbacks=%"PRIu64" saved_mb=%"PRIu64" verified=%"PRIu64" mismatches=%"PRIu64"} "
               "scanout{on=%d frames=%"PRIu64" avg_us=%"PRIu64"}",
               dt, s->decode.shared_state_known, s->decode.online_acked, s->decode.display_index,
               pending, enable, s->n_irq_disp, s->n_irq_gpu, s->n_vbl, s->n_present_complete,
               s->n_present_events, x ? x->presents : 0, x ? x->present_missing : 0,
               st ? st->packets : 0, st ? st->cmdbufs : 0, st ? st->records : 0,
               st ? st->unknown_records : 0,
               st ? st->malformed_segments + st->malformed_records : 0,
               st ? st->fetch_failures : 0, st ? st->pc.passes : 0, st ? st->pc.draws : 0,
               x ? x->ok : 0, x ? x->passes : 0, x ? x->passes_skipped : 0,
               x ? x->images_created : 0, x ? x->bufs_created : 0, x ? x->buf_uploads : 0,
               x ? x->tex_uploads : 0, x ? x->samplers_created : 0, x ? x->draws_recorded : 0,
               x ? x->res_unresolved : 0, x ? x->surf_uploads : 0, x ? x->surf_backing_missing : 0, x ? x->pass_us / 1000 : 0, x ? x->pass_max_us / 1000 : 0, x ? x->pass_slow : 0, x ? x->pipe_us / 1000 : 0, x ? x->pipe_max_us / 1000 : 0,
               x ? x->draws_exec : 0, x ? x->draws_skip_pipe : 0,
               x ? x->draws_skip_res : 0, x ? x->pipes_created : 0, x ? x->pipes_failed : 0,
               x ? x->misaligned_bufs : 0, xsh.queued, xsh.ready, xsh.failed, xsh.cache_hits,
               xsh.wait_timeouts, xsh.translate_ms,
               s->kick_n, s->kick_n ? s->kick_sum_us / s->kick_n : 0, s->kick_max_us / 1000, s->kick_over10,
               s->kick_over100, s->decode.resumed_kicks, gbpvg_L.lines, gbpvg_L.dropped,
               gbpvg_L.by_level[GBL_ERROR], gbpvg_L.by_level[GBL_WARN],
               x && x->dirty ? 1 : 0, x ? x->dirty_arms : 0, x ? x->dirty_scans : 0, x ? x->dirty_pages : 0,
               x ? x->dirty_clean : 0, x ? x->dirty_fallbacks : 0, x ? x->dirty_bytes_saved >> 20 : 0, x ? x->dirty_verified : 0, x ? x->dirty_mismatch : 0,
               x && x->scan_want ? 1 : 0, x ? x->scan_frames : 0, x && x->scan_frames ? x->scan_us / x->scan_frames : 0);
    gbpvg_log_dump_hist();
    timer_mod(s->stats_timer, now + 5000);
}

/*
 * Fires every GPVG_ONLINE_RETRY_INTERVAL_MS until online_acked. Writes the
 * ONLINE pending bit into the shared-state page (once its address is
 * known - see gbpvg_handle_child_setup_shared_state()) and raises an
 * interrupt, mirroring the observed "assert repeatedly until the guest
 * latches" liveness pattern. Logs distinctly, once, if it's still going
 * past the point real hardware would normally have succeeded by - a
 * signal worth seeing in the log without flooding it every 200ms forever.
 */
static void gbpvg_online_retry_tick(void *opaque)
{
    GBPvgState *s = opaque;

    if (s->decode.online_acked) {
        return;
    }

    if (!s->decode.shared_state_known) {
        if (s->online_retry_count % 150 == 0) {
            qemu_log_mask(LOG_UNIMP,
                          "gb-pvg: ONLINE poll - waiting for the guest's SETUP_SHARED_STATE\n");
        }
        s->online_retry_count++;
    } else if (gbpvg_page_read32(s, GPVG_PAGE_ENABLE_OFF) & GPVG_PENDING_ONLINE) {
        /* The guest has armed the ONLINE class: signal it (overwrite, as the
         * reference host does) and interrupt. Repeats until it ACKs. */
        s->online_retry_count++;
        gbpvg_page_write32(s, GPVG_PAGE_PENDING_OFF, GPVG_PENDING_ONLINE);
        gbpvg_raise_disp_irq(s);
        if (s->online_retry_count == 1) {
            qemu_log_mask(LOG_UNIMP, "gb-pvg: display[%u] ONLINE signalled (enable mask armed)\n",
                          s->decode.display_index);
        } else if (s->online_retry_count == GPVG_ONLINE_RETRY_LOUD_MAX) {
            qemu_log_mask(LOG_UNIMP,
                          "gb-pvg: ONLINE not acked after %u signals (~%u ms), still retrying\n",
                          s->online_retry_count,
                          s->online_retry_count * GPVG_ONLINE_RETRY_INTERVAL_MS);
        }
    }

    timer_mod(s->online_retry_timer,
              qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + GPVG_ONLINE_RETRY_INTERVAL_MS);
}

/* Steady VBL pulse once online - only started after ONLINE_ACK, see
 * gbpvg_handle_child_online_ack(). Same pending-bit/IRQ mechanism as the
 * retry tick, different bit. */
static void gbpvg_vbl_tick(void *opaque)
{
    GBPvgState *s = opaque;

    if (s->decode.shared_state_known && s->decode.online_acked) {
        uint32_t mask = gbpvg_page_read32(s, GPVG_PAGE_ENABLE_OFF);

        /* Only classes the guest armed: bit0 VBL, bit1 transaction/present. A
         * stale ONLINE bit is dropped once the display is acked. */
        if (mask & (GPVG_PENDING_VBL | GPVG_PENDING_PRESENT_COMPLETE)) {
            uint32_t pending = gbpvg_page_read32(s, GPVG_PAGE_PENDING_OFF);

            pending &= ~GPVG_PENDING_ONLINE;
            pending |= mask & (GPVG_PENDING_VBL | GPVG_PENDING_PRESENT_COMPLETE);
            gbpvg_page_write32(s, GPVG_PAGE_PENDING_OFF, pending);
            s->n_vbl++;
            gbpvg_raise_disp_irq(s);
        }
    }

    timer_mod(s->vbl_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + GPVG_VBL_INTERVAL_MS);
}

static uint64_t gbpvg_gfx_read_value(void *opaque, hwaddr addr, unsigned size)
{
    GBPvgState *s = opaque;

    if (size != 4) {
        return 0;
    }

    if (addr >= GPVG_CHANNEL_BLOCK(1) &&
        addr < GPVG_CHANNEL_BLOCK(GPVG_MAX_CHILD_CHANNELS) + GPVG_CHANNEL_BLOCK_STRIDE) {
        uint32_t rel = addr - GPVG_CHANNEL_BLOCK(1);
        uint32_t ch = rel / GPVG_CHANNEL_BLOCK_STRIDE;      /* 0-based index into s->channels[] */
        uint32_t reg = rel % GPVG_CHANNEL_BLOCK_STRIDE;
        struct GBPvgChannel *c = &s->channels[ch];

        switch (reg) {
        case GPVG_CHREG_TAIL:        return c->tail;
        case GPVG_CHREG_HEAD:        return c->head;
        case GPVG_CHREG_CONTROL:     return c->control;
        case GPVG_CHREG_STAMP_INDEX: return c->stamp_index;
        case GPVG_CHREG_BASE_PFN:    return c->base_pfn;
        default:
            qemu_log_mask(LOG_GUEST_ERROR,
                          "gb-pvg: GFX read from unknown channel sub-offset 0x%x (ch=%u)\n", reg, ch + 1);
            return 0;
        }
    }

    switch (addr) {
    case GPVG_REG_FIFO_LENGTH:      return s->fifo_length;
    case GPVG_REG_FIFO_WRITTEN:     return s->decode.fifo_written;
    case GPVG_REG_FIFO_READ:        return s->decode.fifo_read;
    /* RESOLVED (2026-07-31, cross-checked against libapplegfx-vulkan's
     * doorbell_handle_read() offsets 0x1014/0x1018): clear-on-read, not
     * RW1C-on-write as this device originally modeled it - the guest's
     * read itself consumes the pending bits. Deassert INTx here (not on
     * a write that no longer happens) once both status words are
     * clear. */
    case GPVG_REG_INTR_STATUS_DISP: {
        uint32_t v = s->intr_status_disp;
        s->intr_status_disp = 0;
        if (s->intr_status_gpu == 0 && !gbpvg_msi_enabled(s)) {
            pci_set_irq(&s->pdev, 0);
        }
        return v;
    }
    case GPVG_REG_INTR_STATUS_GPU: {
        uint32_t v = s->intr_status_gpu;
        s->intr_status_gpu = 0;
        if (s->intr_status_disp == 0 && !gbpvg_msi_enabled(s)) {
            pci_set_irq(&s->pdev, 0);
        }
        return v;
    }
    case GPVG_REG_INTR_FAULT:       return s->intr_fault;
    case GPVG_REG_VERSION: {
        /* GBPVG_PROTOCOL=N: land the guest on rung N instead of echoing its proposal (the guest's feature struct
         * is switched on what it reads back: heaps, buffer-from-IOSurface, object tables, FIFO depth, ...). */
        static int ov = -2;

        if (ov == -2) {
            const char *e = getenv("GBPVG_PROTOCOL");

            ov = e ? (int)strtol(e, NULL, 0) : -1;
        }
        return ov >= 0 ? (uint32_t)ov : s->version;
    }
    case GPVG_REG_EFI_DISPLAY:      return s->efi_scratch[0];
    case GPVG_REG_EFI_MODE_COUNT:   return 1; /* one fixed mode, see GPVG_FB_DEFAULT_* */
    case GPVG_REG_EFI_MODE_SELECT:  return s->efi_mode_select;
    case GPVG_REG_EFI_MODE_SIZE:    return (GPVG_FB_DEFAULT_WIDTH << 16) | GPVG_FB_DEFAULT_HEIGHT;
    case GPVG_REG_EFI_FB_START:     return s->efi_scratch[1]; /* BAR2 offset, 0 by default */
    case GPVG_REG_EFI_FB_LENGTH:
        return GPVG_FB_DEFAULT_WIDTH * GPVG_FB_DEFAULT_HEIGHT * (GPVG_FB_DEFAULT_BPP / 8);
    case GPVG_REG_EFI_FB_DEPTH:     return GPVG_FB_DEFAULT_BPP;
    case GPVG_REG_EFI_FB_MODE:      return s->efi_scratch[2];
    case GPVG_REG_EFI_DISPLAY_IRQ:  return s->efi_scratch[3];
    case GPVG_REG_EFI_STRIDE_ALIGN: return 64;
    case GPVG_REG_EFI_FB_STRIDE:    return GPVG_FB_DEFAULT_WIDTH * (GPVG_FB_DEFAULT_BPP / 8);
    /* Display port count. Was a fixed 9 (from libapplegfx-vulkan), which the
     * guest clamps to its maximum of 8 and answers by building 8 display
     * pipes; the reference host reports 1. Override: GBPVG_DISPLAY_PORTS. */
    case GPVG_REG_EFI_DISPLAY_PORTS:
        return gbpvg_display_ports();
    case GPVG_REG_EFI_BUILTIN_CONNECTED:
        return 1;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gb-pvg: GFX read from unknown offset 0x%"PRIx64"\n", addr);
        return 0;
    }
}

/* TRACE (2026-07-31): full read-side MMIO trace, on by request while the
 * AppleParavirtGPUControl start() stall is under active investigation - the
 * one thing known for certain (from a prior vm_stop debug-trap capture) is
 * that the guest reads GFX+0x2C exactly once; whether it ever reads
 * anything else, and in what order relative to the new INTx ping, was
 * previously invisible since gbpvg_gfx_read_value() itself never logged.
 * LOG_UNIMP so `-d unimp` (already part of this project's standard boot
 * invocation) surfaces it with no extra flag needed. */
static uint64_t gbpvg_gfx_read(void *opaque, hwaddr addr, unsigned size)
{
    uint64_t val = gbpvg_gfx_read_value(opaque, addr, size);

    qemu_log_mask(LOG_UNIMP, "gb-pvg: GFX TRACE read  addr=0x%"PRIx64" -> 0x%"PRIx64"\n",
                  addr, val);
    return val;
}

static void gbpvg_gfx_write_impl(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GBPvgState *s = opaque;

    if (size != 4) {
        return;
    }

    if (addr >= GPVG_CHANNEL_BLOCK(1) &&
        addr < GPVG_CHANNEL_BLOCK(GPVG_MAX_CHILD_CHANNELS) + GPVG_CHANNEL_BLOCK_STRIDE) {
        uint32_t rel = addr - GPVG_CHANNEL_BLOCK(1);
        uint32_t ch = rel / GPVG_CHANNEL_BLOCK_STRIDE;
        uint32_t reg = rel % GPVG_CHANNEL_BLOCK_STRIDE;
        struct GBPvgChannel *c = &s->channels[ch];

        switch (reg) {
        case GPVG_CHREG_TAIL:        c->tail = val; break;
        case GPVG_CHREG_HEAD:        c->head = val; break;
        case GPVG_CHREG_CONTROL:     c->control = val; break;
        case GPVG_CHREG_STAMP_INDEX: c->stamp_index = val; break;
        case GPVG_CHREG_BASE_PFN:    c->base_pfn = val; break;
        default:
            qemu_log_mask(LOG_GUEST_ERROR,
                          "gb-pvg: GFX write to unknown channel sub-offset 0x%x (ch=%u)\n", reg, ch + 1);
        }
        return;
    }

    switch (addr) {
    /* RESOLVED (2026-07-31, cross-checked against libapplegfx-vulkan's
     * src/doorbell.c, offsets 0x1024/0x1028): these are "per-device 0-arg
     * ObjC trampoline (value discarded)" calls in the real protocol - NOT
     * ring/channel doorbells. Treating 0x1028 as a CHILD_DOORBELL alias
     * (this device's original guess) meant any value the guest happened
     * to write there got misinterpreted as a channel-kick request. Both
     * are genuine no-ops; only GPVG_REG_CHILD_DOORBELL (0x1020) actually
     * selects/kicks a channel. */
    case GPVG_REG_MAIN_KICK:
    case GPVG_REG_CHILD_REPLAY_DOORBELL:
        break;
    case GPVG_REG_CHILD_DOORBELL:
        {
            int64_t kt0 = g_get_monotonic_time();

            gbpvg_decode_kick_child(&s->decode, val);
            gbpvg_kick_latency(s, g_get_monotonic_time() - kt0, "child");
        }
        break;
    case GPVG_REG_CONTROL_FIFO:
        /* No confirmed role yet distinct from MAIN_KICK/CHILD_DOORBELL -
         * accepted, no-op, see gb_pvg_proto.md's open items. */
        break;
    /* RESOLVED (2026-07-31): FIFO_START and FIFO_BASE_PAGE together locate
     * the real root ring base - see gbpvg_kick_root()'s comment. */
    case GPVG_REG_FIFO_START:      s->decode.fifo_start = val; break;
    case GPVG_REG_FIFO_BASE_PAGE:  s->decode.fifo_base_page = val; break;
    case GPVG_REG_FIFO_LENGTH:  s->fifo_length = val; s->decode.fifo_length = val; break;
    case GPVG_REG_FIFO_WRITTEN:
        /* RESOLVED (2026-07-31, GFX TRACE on a real boot after the VERSION
         * fix): the guest never writes GPVG_REG_MAIN_KICK at all - its real
         * pattern is write FIFO_WRITTEN, then immediately poll FIFO_READ/
         * INTR_STATUS_* waiting for the device to react, repeated per
         * packet enqueued. MAIN_KICK stays supported as an explicit
         * doorbell (used elsewhere/possibly by other opcodes), but the
         * primary trigger this driver actually relies on is the
         * FIFO_WRITTEN write itself - drain synchronously here too. */
        s->decode.fifo_written = val;
        {
            int64_t kt0 = g_get_monotonic_time();

            gbpvg_decode_kick_root(&s->decode);
            gbpvg_kick_latency(s, g_get_monotonic_time() - kt0, "root");
        }
        break;
    case GPVG_REG_FIFO_READ:    s->decode.fifo_read = val; break;
    /* RESOLVED (2026-07-31, cross-checked against libapplegfx-vulkan's
     * doorbell_handle_read()): these are clear-ON-READ (atomic
     * xchg-with-0 there), not RW1C-on-write as this device originally
     * modeled them - see the read-side handlers. The guest is never
     * observed writing here; accepted as a no-op if it ever does. */
    case GPVG_REG_INTR_STATUS_DISP:
    case GPVG_REG_INTR_STATUS_GPU:
        break;
    case GPVG_REG_ROOT_PAGE:    s->decode.root_page = val; break;
    case GPVG_REG_EFI_MODE_SELECT: s->efi_mode_select = val; break;
    case GPVG_REG_EFI_DISPLAY:     s->efi_scratch[0] = val; break;
    case GPVG_REG_EFI_FB_START:    s->efi_scratch[1] = val; break;
    case GPVG_REG_EFI_FB_MODE:     s->efi_scratch[2] = val; break;
    case GPVG_REG_EFI_DISPLAY_IRQ: s->efi_scratch[3] = val; break;
    case GPVG_REG_VERSION: {
        /* The guest proposes a protocol version and switches its feature set on what it reads back. Echo what it
         * asks for up to the highest rung this device implements; a newer guest (macOS 27 asks for 252) lands on
         * that rung instead of falling into the guest's "everything off" default arm. */
        uint32_t limit = getenv("GBPVG_PROTOCOL_MAX") ? (uint32_t)strtoul(getenv("GBPVG_PROTOCOL_MAX"), NULL, 0)
                                                      : GBPVG_PROTOCOL_IMPLEMENTED;

        s->version = val > limit ? limit : val;
        {
            /* Once per distinct proposed value: macOS 27 proposes 252 (reims-vgpu #118), 26.x proposes 6. */
            static uint32_t seen[16];
            static unsigned nseen;
            unsigned i;

            for (i = 0; i < nseen; i++) {
                if (seen[i] == val) {
                    break;
                }
            }
            if (i == nseen) {
                if (nseen < 16) {
                    seen[nseen++] = val;
                }
                gbpvg_logf(GBC_MISC, val > limit ? GBL_WARN : GBL_INFO,
                           "guest proposes protocol version %" PRIu64 ", answering %u (highest implemented rung %u%s)", val, s->version,
                           limit, val > limit ? "; guest asks above it, clamped" : "");
            }
        }
        break;
    }
    case GPVG_REG_INTR_FAULT:
    case GPVG_REG_EFI_MODE_COUNT:
    case GPVG_REG_EFI_MODE_SIZE:
    case GPVG_REG_EFI_FB_LENGTH:
    case GPVG_REG_EFI_FB_DEPTH:
    case GPVG_REG_EFI_STRIDE_ALIGN:
    case GPVG_REG_EFI_FB_STRIDE:
    case GPVG_REG_EFI_DISPLAY_PORTS:
    case GPVG_REG_EFI_BUILTIN_CONNECTED:
        /* read-only */
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gb-pvg: GFX write to unknown offset 0x%"PRIx64"\n", addr);
    }
}

/* TRACE (2026-07-31): write-side counterpart to gbpvg_gfx_read()'s trace -
 * see that function's comment. */
static void gbpvg_gfx_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "gb-pvg: GFX TRACE write addr=0x%"PRIx64" <- 0x%"PRIx64"\n",
                  addr, val);
    gbpvg_gfx_write_impl(opaque, addr, val, size);
}

static const MemoryRegionOps gbpvg_gfx_ops = {
    .read = gbpvg_gfx_read,
    .write = gbpvg_gfx_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

/* Single-page descriptor table, same assumption as the GFX channel rings
 * (base_pfn is a single guest PFN, see gb_pvg_proto.h) - open item like
 * everything else here pending real-boot validation. */
#define GPVG_IOSFC_CAPACITY_SLOTS (GPVG_RING_PAGE_BYTES / GPVG_IOSFC_DESC_BYTES)

/*
 * Walks descriptor slots from iosfc_consumer to iosfc_producer over the
 * table at iosfc_desc_table, hex-dumping each 16-byte entry. Per
 * gb_pvg_proto.md's open item #1, struct gpvg_iosfc_desc's exact field
 * layout (particularly `length`) isn't placed yet, so this observes
 * rather than acts on MAP/UNMAP requests - the concrete unblocking action
 * for that open item, same pattern as SETUP_SHARED_STATE's payload
 * capture.
 */
static void gbpvg_iosfc_process(GBPvgState *s)
{
    uint64_t table_base = (uint64_t)s->iosfc_desc_table << 12;
    uint32_t iterations = 0;

    while (s->iosfc_consumer != s->iosfc_producer &&
           iterations < GPVG_IOSFC_MAX_DESCS_PER_KICK) {
        uint32_t slot = s->iosfc_consumer % GPVG_IOSFC_CAPACITY_SLOTS;
        uint8_t desc[GPVG_IOSFC_DESC_BYTES];
        GString *hex;
        uint32_t i;

        if (pci_dma_read(&s->pdev, table_base + (uint64_t)slot * GPVG_IOSFC_DESC_BYTES,
                          desc, sizeof(desc)) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "gb-pvg: IOSFC descriptor DMA read failed at slot=%u, stopping drain\n", slot);
            return;
        }

        hex = g_string_new(NULL);
        for (i = 0; i < sizeof(desc); i++) {
            g_string_append_printf(hex, "%02x ", desc[i]);
        }
        qemu_log_mask(LOG_UNIMP, "gb-pvg: IOSFC descriptor slot=%u: %s\n", slot, hex->str);
        g_string_free(hex, TRUE);

        s->iosfc_consumer++;
        iterations++;
    }

    if (iterations == GPVG_IOSFC_MAX_DESCS_PER_KICK) {
        qemu_log_mask(LOG_GUEST_ERROR, "gb-pvg: IOSFC hit the per-kick descriptor bound\n");
    }
}

static uint64_t gbpvg_iosfc_read(void *opaque, hwaddr addr, unsigned size)
{
    GBPvgState *s = opaque;

    if (size != 4) {
        return 0;
    }

    switch (addr) {
    case GPVG_REG_IOSFC_CAPACITY:   return GPVG_IOSFC_CAPACITY_SLOTS;
    case GPVG_REG_IOSFC_DESC_TABLE: return s->iosfc_desc_table;
    case GPVG_REG_IOSFC_PRODUCER:   return s->iosfc_producer;
    case GPVG_REG_IOSFC_CONSUMER:   return s->iosfc_consumer;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gb-pvg: IOSFC read from unknown offset 0x%"PRIx64"\n", addr);
        return 0;
    }
}

static void gbpvg_iosfc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GBPvgState *s = opaque;

    if (size != 4) {
        return;
    }

    switch (addr) {
    case GPVG_REG_IOSFC_DESC_TABLE: s->iosfc_desc_table = val; break;
    case GPVG_REG_IOSFC_PRODUCER:
        s->iosfc_producer = val;
        gbpvg_iosfc_process(s);
        break;
    case GPVG_REG_IOSFC_CONSUMER:   s->iosfc_consumer = val; break;
    case GPVG_REG_IOSFC_CAPACITY:
        /* read-only */
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gb-pvg: IOSFC write to unknown offset 0x%"PRIx64"\n", addr);
    }
}

static const MemoryRegionOps gbpvg_iosfc_ops = {
    .read = gbpvg_iosfc_read,
    .write = gbpvg_iosfc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

/* Stage 0 display plumbing (2026-08-01) - see the struct field comment
 * above and gb_pvg_proto.md's rendering-backend scoping plan. Modeled on
 * this exact QEMU checkout's own hw/display/vmware_vga.c
 * (vmsvga_check_size/vmsvga_update_display): a DisplaySurface backed
 * directly by fb_bar's real RAM pointer (memory_region_get_ram_ptr), no
 * copy. gfx_update draws a fixed solid-color test pattern exactly once
 * (a color no real macOS boot output would produce, so it's
 * unambiguous whether this plumbing or real guest content is what's on
 * screen) and never touches it again - there is no real rendering
 * here, deliberately, per Stage 0's own scope. */
#define GPVG_TEST_PATTERN_ARGB 0xff2060c0u  /* opaque, distinct mid-blue */

static void gbpvg_gfx_invalidate_display(void *opaque)
{
    GBPvgState *s = opaque;

    if (s->xvk && s->xvk->presents > 0) {
        return;                    /* real frames are on the console: never fall back to the test pattern */
    }
    s->fb_test_pattern_written = false;
}

static gbpvg_gfx_update_ret gbpvg_gfx_update_display(void *opaque)
{
    GBPvgState *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);

    if (s->fb_test_pattern_written) {
        return GBPVG_GFX_UPDATE_DONE;
    }

    if (!surface || surface_width(surface) != GPVG_FB_DEFAULT_WIDTH ||
        surface_height(surface) != GPVG_FB_DEFAULT_HEIGHT) {
        uint8_t *fb_ptr = memory_region_get_ram_ptr(&s->fb_bar);
        int stride = (GPVG_FB_DEFAULT_BPP / 8) * GPVG_FB_DEFAULT_WIDTH;

        surface = qemu_create_displaysurface_from(
            GPVG_FB_DEFAULT_WIDTH, GPVG_FB_DEFAULT_HEIGHT,
            qemu_default_pixman_format(GPVG_FB_DEFAULT_BPP, true),
            stride, fb_ptr);
        dpy_gfx_replace_surface(s->con, surface);
    }

    {
        uint32_t *px = (uint32_t *)surface_data(surface);
        uint32_t count = GPVG_FB_DEFAULT_WIDTH * GPVG_FB_DEFAULT_HEIGHT;
        uint32_t i;

        for (i = 0; i < count; i++) {
            px[i] = GPVG_TEST_PATTERN_ARGB;
        }
    }

    dpy_gfx_update_full(s->con);
    s->fb_test_pattern_written = true;
    qemu_log_mask(LOG_UNIMP,
                  "gb-pvg: Stage 0 test pattern drawn to display surface "
                  "(%ux%u, no real command execution)\n",
                  GPVG_FB_DEFAULT_WIDTH, GPVG_FB_DEFAULT_HEIGHT);
    return GBPVG_GFX_UPDATE_DONE;
}

/* GBPVG_SCANOUT=dmabuf makes the console require a GL display with dma-buf import; QEMU refuses to start on a display without it
 * ("The console requires a GL context"), so the launcher only sets it together with -display gtk,gl=on (PVG_GL=1). */
static int gbpvg_gfx_get_flags(void *opaque)
{
    const char *v = getenv("GBPVG_SCANOUT");

    (void)opaque;
    return v && !strcmp(v, "dmabuf") ? (GRAPHIC_FLAGS_GL | GRAPHIC_FLAGS_DMABUF) : GRAPHIC_FLAGS_NONE;
}

/* GraphicHwOps.gl_block: qemu_console_hw_gl_block() (ui/console.c:184-201) calls it only on the 0->1 and 1->0 transitions of
 * con->gl_block. gtk-egl.c:94 / gtk-gl-area.c:89 raise it before drawing the scanout dmabuf and drop it from
 * gd_hw_gl_flushed (ui/gtk.c:600-613) once the fence fd signals, i.e. while true the UI may still sample the dmabuf last
 * passed to dpy_gl_scanout_dmabuf. qemu_console_gl_update() (console.c:1062,1071) brackets our own dpy_gl_update with the same
 * pair; scan_self_update filters that out. Everything here runs under the BQL, atomics only document intent. */
static void gbpvg_gfx_gl_block(void *opaque, bool block)
{
    GBPvgState *s = opaque;

    if (qatomic_read(&s->scan_self_update)) {
        return;
    }
    qatomic_set(&s->scan_ui_busy, block);
    if (block) {
        s->scan_busy_events++;
    }
}

static const GraphicHwOps gbpvg_gfx_hw_ops = {
    .gl_block = gbpvg_gfx_gl_block,
    .get_flags = gbpvg_gfx_get_flags,
    .invalidate = gbpvg_gfx_invalidate_display,
    .gfx_update = gbpvg_gfx_update_display,
};

static void pci_gbpvg_realize(PCIDevice *pdev, Error **errp)
{
    GBPvgState *s = GB_PVG(pdev);
    uint8_t *pci_conf = pdev->config;

    s->decode.ops = &gbpvg_decode_ops_impl;
    s->decode.ctx = s;

    pci_config_set_interrupt_pin(pci_conf, 1);

    if (msi_init(pdev, 0, 1, true, false, errp)) {
        return;
    }

    memory_region_init_io(&s->gfx_bar, OBJECT(s), &gbpvg_gfx_ops, s,
                           "gbpvg-gfx", GPVG_GFX_BAR_SIZE);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->gfx_bar);

    memory_region_init_io(&s->iosfc_bar, OBJECT(s), &gbpvg_iosfc_ops, s,
                           "gbpvg-iosfc", GPVG_IOSFC_BAR_SIZE);
    pci_register_bar(pdev, 1, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->iosfc_bar);

    if (!memory_region_init_ram(&s->fb_bar, OBJECT(s), "gbpvg-fb", GPVG_FB_BAR_SIZE, errp)) {
        return;
    }
    pci_register_bar(pdev, 2,
                      PCI_BASE_ADDRESS_SPACE_MEMORY | PCI_BASE_ADDRESS_MEM_PREFETCH,
                      &s->fb_bar);

    /* Stage 0 (2026-08-01): attach a real QEMU graphics console to fb_bar -
     * see gbpvg_gfx_hw_ops's comment. Nothing before this line in this
     * device's history ever did this; BAR2 was real RAM but had no console
     * to show it through.
     *
     * A GBPVG_DIAG_NO_CONSOLE-gated diagnostic build tested and ruled out
     * the hypothesis that this line caused the traffic-ceiling/WindowServer
     * stuck-state finding documented in gb_pvg_proto.md - disabling the
     * console reproduced the identical stuck pattern, so this is not the
     * cause. Restored unconditionally; the diagnostic toggle itself has
     * served its purpose and is removed rather than left as dead
     * conditional logic. */
    s->con = graphic_console_init(DEVICE(pdev), 0, &gbpvg_gfx_hw_ops, s);

    /* Stage 2 (2026-08-01): real Vulkan context - see gbpvg_vk_init()'s
     * own comment. Best-effort: a host with no usable Vulkan device still
     * boots this device fine, just falling back to Stage 1's CPU path on
     * every present. */
    gbpvg_vk_init(s);
    gbpvg_xvk_init(s);
    s->stats_last_ms = gbpvg_now_ms();
    s->resume_bh = qemu_bh_new(gbpvg_resume_bh, s);
    s->stats_timer = timer_new_ms(QEMU_CLOCK_REALTIME, gbpvg_stats_tick, s);
    timer_mod(s->stats_timer, s->stats_last_ms + 5000);

    /* Starts asserting ONLINE immediately - the guest driver is waiting to
     * see it, not the other way around, per the observed liveness pattern
     * (see GPVG_ONLINE_RETRY_INTERVAL_MS's comment). vbl_timer is created
     * now but only armed once ONLINE_ACK arrives. */
    s->online_retry_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, gbpvg_online_retry_tick, s);
    s->vbl_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, gbpvg_vbl_tick, s);
    timer_mod(s->online_retry_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
}

static void pci_gbpvg_uninit(PCIDevice *pdev)
{
    GBPvgState *s = GB_PVG(pdev);

    gbpvg_vk_shutdown(s);
    timer_free(s->stats_timer);
    gbpvg_xvk_finalize(s);
    timer_free(s->online_retry_timer);
    timer_free(s->vbl_timer);
    msi_uninit(pdev);
}

/* This device never had a reset handler at all until now (2026-08-01,
 * confirmed by grepping this file - realize/exit were wired, reset never
 * was) - a guest-triggered restart (not a fresh qemu process launch) left
 * every field below untouched, with two real, confirmed consequences:
 *
 * 1. gbpvg_qemu_on_online_ack() permanently timer_del()s online_retry_timer
 *    the moment ONLINE_ACK first arrives, and nothing else in this file
 *    ever re-arms it. Once any guest boot completes that handshake, no
 *    later guest boot within the same QEMU process lifetime gets an ONLINE
 *    retry prompt at all - s->decode.online_acked stays true forever, so
 *    gbpvg_online_retry_tick() (even if somehow still scheduled) returns
 *    at its very first line without rescheduling itself either.
 * 2. vbl_timer, once armed, reschedules itself unconditionally forever
 *    (gbpvg_vbl_tick() has no guard) - it keeps DMA-writing the VBL
 *    pending bit to the *previous* boot's shared_state_gpa, a physical
 *    address with no relationship to whatever the fresh guest now has
 *    mapped there. A real, active stray write into fresh guest memory
 *    every GPVG_VBL_INTERVAL_MS, not just a stalled retry.
 *
 * Reset returns every protocol-level field to its realize()-time default
 * and re-arms online_retry_timer, stops vbl_timer (only a fresh
 * SETUP_SHARED_STATE should ever re-arm it), and deasserts any stale INTx
 * line - mirroring real PCI device reset semantics a fresh guest driver is
 * entitled to assume. decode.ops/decode.ctx are pure C wiring, not guest-
 * visible protocol state, and are preserved rather than re-derived. */
static void gbpvg_reset(DeviceState *dev)
{
    GBPvgState *s = GB_PVG(dev);
    const struct gbpvg_decode_ops *ops = s->decode.ops;
    void *ctx = s->decode.ctx;

    gbpvg_exec_free(&s->decode);
    memset(&s->decode, 0, sizeof(s->decode));
    s->decode.ops = ops;
    s->decode.ctx = ctx;
    if (gbpvg_xvk_active(s)) {
        s->decode.xops = &gbpvg_xvk_exec_ops;
    }

    s->intr_status_disp = 0;
    s->intr_status_gpu = 0;
    s->intr_fault = 0;
    s->fifo_length = 0;
    s->efi_mode_select = 0;
    memset(s->efi_scratch, 0, sizeof(s->efi_scratch));
    memset(s->channels, 0, sizeof(s->channels));
    s->present_color_index = 0;
    s->fb_test_pattern_written = false;

    s->online_retry_count = 0;
    s->msi_ping_sent = false;

    if (s->vbl_timer) {
        timer_del(s->vbl_timer);
    }
    if (s->online_retry_timer) {
        timer_mod(s->online_retry_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL));
    }

    if (!gbpvg_msi_enabled(s)) {
        pci_set_irq(&s->pdev, 0);
    }
}

static void gbpvg_class_init(ObjectClass *class, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(class);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(class);

    k->realize = pci_gbpvg_realize;
    k->exit = pci_gbpvg_uninit;
    k->vendor_id = GPVG_PCI_VENDOR_ID;
    k->device_id = GPVG_PCI_DEVICE_ID;
    k->revision = 0x00;
    k->class_id = PCI_CLASS_DISPLAY_VGA;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    dc->desc = "GB-PVG paravirtual GPU (Apple PVG protocol, original implementation)";
    device_class_set_legacy_reset(dc, gbpvg_reset);
}

static const TypeInfo gbpvg_types[] = {
    {
        .name          = TYPE_GB_PVG,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(GBPvgState),
        .class_init    = gbpvg_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    }
};

DEFINE_TYPES(gbpvg_types)
