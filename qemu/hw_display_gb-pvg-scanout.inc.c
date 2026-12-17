/*
 * gb-pvg-scanout.inc.c - opt-in zero-copy scanout (GBPVG_SCANOUT=dmabuf), included by gb-pvg-vk.inc.c before
 * gbpvg_xvk_present(). Design and risks: workflow/decisions/ADR-009 in the OSX-KVM repo.
 *
 * A small ring of exportable B8G8R8A8 images (DRM-format-modifier tiling) is blitted into with the presented surface
 * (vkCmdBlitImage converts the format and keeps it all on the GPU); each ring image is handed to the UI as a dma-buf
 * (dpy_gl_scanout_dmabuf + dpy_gl_update), so no pixel crosses the CPU. Requires a GL console: launch with
 * `-display gtk,gl=on` (PVG_GL=1 in the launcher). Any failure turns it off and the readback path continues.
 * The ring images are imported by the UI once (the texture is cached on the QemuDmaBuf) and are released on resize/exit.
 *
 * NOT YET RUN IN A GUEST: the Vulkan-export + EGL-import half is proven by tools/dmabuf_probe.c on this host.
 */

#define XVK_SCAN_SLOTS 4u
#define XVK_FOURCC_XRGB8888 0x34325258u     /* DRM_FORMAT_XRGB8888: alpha ignored */

/* struct XvkScan is declared in gb-pvg-vk.inc.c (it lives inside struct gbpvg_xvk) */

static void xvk_scan_free(GBPvgState *s)
{
    struct gbpvg_xvk *x = s->xvk;
    uint32_t i;

    qatomic_set(&s->scan_ui_busy, 0);            /* the slots (and the dmabufs the UI waits on) are going away */
    s->scan_shown_slot = -1;
    if (x->scan_w && x->scan_shown) {
        dpy_gl_scanout_disable(s->con);              /* the UI must drop its import before the images go away */
        x->scan_shown = false;
    }
    vkDeviceWaitIdle(x->dev);
    for (i = 0; i < x->scan_n; i++) {
        XvkScan *c = &x->scan[i];

        if (c->dmabuf) {
            dpy_gl_release_dmabuf(s->con, c->dmabuf);
            qemu_dmabuf_free(c->dmabuf);
        }
        if (c->fd >= 0) {
            close(c->fd);
        }
        if (c->img) {
            vkDestroyImage(x->dev, c->img, NULL);
        }
        if (c->mem) {
            vkFreeMemory(x->dev, c->mem, NULL);
        }
        memset(c, 0, sizeof(*c));
        c->fd = -1;
    }
    x->scan_n = 0;
    x->scan_w = x->scan_h = 0;
}

/* NVIDIA's EGL imports DRM_FORMAT_MOD_LINEAR only as an external texture (QEMU imports into GL_TEXTURE_2D) and ignores
 * its stride (forums.developer.nvidia.com t/364360, driver 615.71), so keep only modifiers EGL can import as 2D and drop
 * LINEAR whenever another one remains. Best effort: without an EGL display the list is only de-linearised. */
static uint32_t xvk_scan_filter_modifiers(uint64_t *mods, uint32_t n)
{
    typedef EGLBoolean (*PFN_q)(EGLDisplay, EGLint, EGLint, EGLuint64KHR *, EGLBoolean *, EGLint *);
    PFN_q q = (PFN_q)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
    EGLuint64KHR em[64];
    EGLBoolean ext_only[64];
    EGLint ne = 0;
    uint32_t i, j, k = 0;
    uint64_t keep[64];

    if (q && qemu_egl_display != EGL_NO_DISPLAY && q(qemu_egl_display, XVK_FOURCC_XRGB8888, 64, em, ext_only, &ne)) {
        for (i = 0; i < n; i++) {
            for (j = 0; j < (uint32_t)ne; j++) {
                if (em[j] == mods[i] && !ext_only[j]) {
                    keep[k++] = mods[i];
                    break;
                }
            }
        }
        gbpvg_logf(GBC_VK, GBL_INFO, "scanout: %u of %u Vulkan modifiers are importable by EGL as 2D (EGL lists %d)", k, n, (int)ne);
    } else {
        gbpvg_logf(GBC_VK, GBL_INFO, "scanout: EGL modifier query unavailable, using the Vulkan list");
    }
    if (!k) {
        memcpy(keep, mods, n * sizeof(*mods));
        k = n;
    }
    for (i = j = 0; i < k; i++) {                     /* de-linearise */
        if (keep[i] != 0) {
            mods[j++] = keep[i];
        }
    }
    if (!j) {
        memcpy(mods, keep, k * sizeof(*mods));
        return k;
    }
    return j;
}

static bool xvk_scan_create_slot(GBPvgState *s, XvkScan *c, uint32_t w, uint32_t h)
{
    struct gbpvg_xvk *x = s->xvk;
    VkDrmFormatModifierPropertiesEXT mods[64];
    VkDrmFormatModifierPropertiesListEXT ml = { VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT };
    VkFormatProperties2 fp = { VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2 };
    uint64_t usable[64];
    uint32_t i, nu = 0, mt = ~0u;
    VkImageDrmFormatModifierListCreateInfoEXT mlc = { VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT };
    VkExternalMemoryImageCreateInfo emi = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO };
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkMemoryRequirements mr;
    VkExportMemoryAllocateInfo exp = { VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO };
    VkMemoryDedicatedAllocateInfo ded = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkImageDrmFormatModifierPropertiesEXT chosen = { VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT };
    VkImageSubresource sub = { VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0 };
    VkSubresourceLayout lay;
    VkMemoryGetFdInfoKHR gfi = { VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR };
    uint32_t offset, stride;

    ml.drmFormatModifierCount = 64;
    ml.pDrmFormatModifierProperties = mods;
    fp.pNext = &ml;
    vkGetPhysicalDeviceFormatProperties2(x->phys, VK_FORMAT_B8G8R8A8_UNORM, &fp);
    for (i = 0; i < ml.drmFormatModifierCount; i++) {
        VkFormatFeatureFlags f = mods[i].drmFormatModifierTilingFeatures;

        if (mods[i].drmFormatModifierPlaneCount == 1 && (f & VK_FORMAT_FEATURE_TRANSFER_DST_BIT) &&
            (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
            usable[nu++] = mods[i].drmFormatModifier;
        }
    }
    nu = xvk_scan_filter_modifiers(usable, nu);
    if (!nu) {
        return false;
    }
    mlc.drmFormatModifierCount = nu;
    mlc.pDrmFormatModifiers = usable;
    emi.pNext = &mlc;
    emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    ici.pNext = &emi;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_B8G8R8A8_UNORM;
    ici.extent.width = w;
    ici.extent.height = h;
    ici.extent.depth = 1;
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(x->dev, &ici, NULL, &c->img) != VK_SUCCESS) {
        return false;
    }
    vkGetImageMemoryRequirements(x->dev, c->img, &mr);
    mt = xvk_mem_type(x, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == ~0u) {
        return false;
    }
    exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    ded.pNext = &exp;
    ded.image = c->img;
    mai.pNext = &ded;
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mt;
    if (vkAllocateMemory(x->dev, &mai, NULL, &c->mem) != VK_SUCCESS || vkBindImageMemory(x->dev, c->img, c->mem, 0) != VK_SUCCESS) {
        return false;
    }
    if (x->pfn_dmod(x->dev, c->img, &chosen) != VK_SUCCESS) {
        return false;
    }
    vkGetImageSubresourceLayout(x->dev, c->img, &sub, &lay);
    gfi.memory = c->mem;
    gfi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    if (x->pfn_memfd(x->dev, &gfi, &c->fd) != VK_SUCCESS || c->fd < 0) {
        c->fd = -1;
        return false;
    }
    offset = (uint32_t)lay.offset;
    stride = (uint32_t)lay.rowPitch;
    c->dmabuf = qemu_dmabuf_new(w, h, &offset, &stride, 0, 0, w, h, XVK_FOURCC_XRGB8888, chosen.drmFormatModifier,
                                &c->fd, 1, true, true);
    gbpvg_logf(GBC_VK, GBL_INFO, "scanout slot %ux%u: modifier 0x%"PRIx64" pitch %u offset %u size %"PRIu64, w, h,
               (uint64_t)chosen.drmFormatModifier, stride, offset, (uint64_t)mr.size);
    return c->dmabuf != NULL;
}

static bool xvk_scan_ensure(GBPvgState *s, uint32_t w, uint32_t h)
{
    struct gbpvg_xvk *x = s->xvk;
    uint32_t i;

    if (x->scan_n && x->scan_w == w && x->scan_h == h) {
        return true;
    }
    xvk_scan_free(s);
    for (i = 0; i < XVK_SCAN_SLOTS; i++) {
        x->scan[i].fd = -1;
    }
    for (i = 0; i < XVK_SCAN_SLOTS; i++) {
        if (!xvk_scan_create_slot(s, &x->scan[i], w, h)) {
            x->scan_n = i + 1;               /* so xvk_scan_free releases what was made */
            xvk_scan_free(s);
            return false;
        }
    }
    x->scan_n = XVK_SCAN_SLOTS;
    x->scan_w = w;
    x->scan_h = h;
    return true;
}

/* Blit the presented image into the next ring slot and show it. False means "use the readback path for this frame". */
static bool xvk_scan_present(GBPvgState *s, XvkImage *im)
{
    struct gbpvg_xvk *x = s->xvk;
    VkFormatProperties fp;
    VkImageBlit blit;
    VkImageMemoryBarrier2 b[2];
    VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
    XvkScan *c;
    int64_t t0 = g_get_monotonic_time();

    if (!x->scan_want || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT || im->samples > 1 || im->dim != 0 || im->layers > 1 ||
        im->w < 64 || im->h < 64 || im->w > 8192 || im->h > 8192) {
        return false;
    }
    vkGetPhysicalDeviceFormatProperties(x->phys, im->fmt, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
        return false;
    }
    if (!xvk_scan_ensure(s, im->w, im->h)) {
        if (++x->scan_fail >= 3) {
            x->scan_want = false;
            gbpvg_logf(GBC_VK, GBL_WARN, "scanout: ring creation failed %u times, falling back to readback for good", x->scan_fail);
        }
        return false;
    }
    /* Fence handshake. With allow_fences=true (qemu_dmabuf_new, ui/dmabuf.c:58) gtk-egl.c:93-113 / gtk-gl-area.c:88-136 take
     * gl_block(true) before drawing the scanout dmabuf and hold it until the draw's fence fd signals (ui/gtk.c:600-613).
     * While blocked the UI may still sample the slot last given to dpy_gl_scanout_dmabuf, and gd_hw_gl_flushed() finds the fence
     * through guest_fb.dmabuf (gtk-egl.c:291-294), so neither writing that slot nor switching the scanout is safe: drop this
     * frame (the next present repaints; never block the vCPU/device thread, console.c:204-206 would only warn after 1 s).
     * If the UI never calls gl_block, scan_ui_busy stays 0 and this path is the old behaviour. */
    if (x->scan_shown && qatomic_read(&s->scan_ui_busy)) {
        s->scan_skipped++;
        if (s->scan_skipped == 1 || (s->scan_skipped % 256) == 0) {
            gbpvg_logf(GBC_VK, GBL_INFO, "scanout: UI still sampling slot %d, frame skipped (%"PRIu64" skipped so far)",
                       s->scan_shown_slot, s->scan_skipped);
        }
        return true;
    }
    {
        /* Never write the slot the UI last scanned out (it may be redrawn on expose), whatever the round-robin says. */
        uint32_t k, idx = x->scan_next % x->scan_n;

        for (k = 0; k < x->scan_n; k++) {
            idx = (x->scan_next + k) % x->scan_n;
            if (!x->scan_shown || (int)idx != s->scan_shown_slot) {
                break;
            }
        }
        x->scan_next = idx + 1;
        c = &x->scan[idx];
        s->scan_shown_slot = (int)idx;           /* becomes the shown slot once handed over below */
    }
    xvk_cmd_begin(x);
    xvk_barrier(x, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(b, 0, sizeof(b));
    b[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    b[0].srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b[0].dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    b[0].dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    b[0].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;               /* the blit rewrites every pixel */
    b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[0].srcQueueFamilyIndex = b[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b[0].image = c->img;
    b[0].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b[0].subresourceRange.levelCount = 1;
    b[0].subresourceRange.layerCount = 1;
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b[0];
    vkCmdPipelineBarrier2(x->cb, &dep);
    memset(&blit, 0, sizeof(blit));
    blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    blit.srcSubresource.layerCount = 1;
    blit.dstSubresource = blit.srcSubresource;
    blit.srcOffsets[1].x = blit.dstOffsets[1].x = (int32_t)im->w;
    blit.srcOffsets[1].y = blit.dstOffsets[1].y = (int32_t)im->h;
    blit.srcOffsets[1].z = blit.dstOffsets[1].z = 1;
    vkCmdBlitImage(x->cb, im->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                   VK_FILTER_NEAREST);
    b[1] = b[0];                                              /* release to the importer (EGL) */
    b[1].srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    b[1].srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    b[1].dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b[1].dstAccessMask = 0;
    b[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b[1].srcQueueFamilyIndex = x->qf;
    b[1].dstQueueFamilyIndex = x->scan_foreign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
    dep.pImageMemoryBarriers = &b[1];
    vkCmdPipelineBarrier2(x->cb, &dep);
    xvk_flush(x);                                             /* v1: wait for the GPU, then hand the image to the UI */
    dpy_gl_scanout_dmabuf(s->con, c->dmabuf);
    qatomic_set(&s->scan_self_update, 1);        /* qemu_console_gl_update() brackets itself with gl_block (console.c:1062,1071) */
    dpy_gl_update(s->con, 0, 0, im->w, im->h);
    qatomic_set(&s->scan_self_update, 0);
    x->scan_shown = true;
    x->scan_frames++;
    x->scan_us += g_get_monotonic_time() - t0;
    return true;
}
