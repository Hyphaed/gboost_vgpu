/* dmabuf_probe: can THIS host's Vulkan driver export a rendered image as a dma-buf that THIS host's EGL imports, with a
 * correct pixel on the other side? This is the prerequisite for zero-copy scanout in gb-pvg (QEMU dpy_gl_scanout_dmabuf).
 * Headless: Vulkan clears a B8G8R8A8 image (DRM format modifier tiling), exports it, EGL (EXT_platform_device) imports it
 * through EGL_EXT_image_dma_buf_import_modifiers and reads one pixel back through a GLES2 FBO.
 * DMABUF_XRGB=1 imports it as XRGB8888 (what the scanout path uses, alpha ignored) instead of ARGB8888.
 * Build: cc -O2 -o dmabuf_probe tools/dmabuf_probe.c -lvulkan -lEGL -lGLESv2
 * Exit 0 = pixel matches; 1 = failure (the message says which step); 77 = missing extension. */
#define _GNU_SOURCE
#define VK_NO_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <vulkan/vulkan.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <dlfcn.h>

#define W 256
#define H 128
#define FOURCC_ARGB8888 0x34325241u   /* DRM_FORMAT_ARGB8888 = VK_FORMAT_B8G8R8A8 on little endian */
#define DIE(...) do { fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)
#define SKIP(...) do { fprintf(stderr, "SKIP: " __VA_ARGS__); fputc('\n', stderr); exit(77); } while (0)
#define VK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) DIE("%s = %d", #x, r_); } while (0)

#define VKFN(dev_or_inst, name) PFN_##name name = (PFN_##name)gipa_or_gdpa(dev_or_inst, #name)
static PFN_vkGetInstanceProcAddr gipa;
static void *gipa_or_gdpa(void *h, const char *n) { return (void *)gipa((VkInstance)h, n); }

int main(void)
{
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!lib) SKIP("no libvulkan");
    gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance ci = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
    VkInstance inst;
    VK(ci(&(VkInstanceCreateInfo){ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app }, NULL, &inst));
    VKFN(inst, vkEnumeratePhysicalDevices); VKFN(inst, vkGetPhysicalDeviceProperties); VKFN(inst, vkCreateDevice);
    VKFN(inst, vkGetPhysicalDeviceMemoryProperties); VKFN(inst, vkGetPhysicalDeviceFormatProperties2);
    VKFN(inst, vkGetPhysicalDeviceQueueFamilyProperties); VKFN(inst, vkEnumerateDeviceExtensionProperties);
    VKFN(inst, vkGetDeviceProcAddr);

    uint32_t n = 8; VkPhysicalDevice pds[8];
    VK(vkEnumeratePhysicalDevices(inst, &n, pds));
    VkPhysicalDevice pd = NULL;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p; vkGetPhysicalDeviceProperties(pds[i], &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) { pd = pds[i]; printf("vulkan device: %s\n", p.deviceName); break; }
    }
    if (!pd) SKIP("no discrete GPU");

    const char *need[] = { "VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf", "VK_EXT_image_drm_format_modifier" };
    uint32_t ne = 0; vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne, sizeof *ep); vkEnumerateDeviceExtensionProperties(pd, NULL, &ne, ep);
    for (int k = 0; k < 3; k++) { int ok = 0; for (uint32_t i = 0; i < ne; i++) ok |= !strcmp(ep[i].extensionName, need[k]); if (!ok) SKIP("missing %s", need[k]); }

    uint32_t nq = 0; vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq, sizeof *qp); vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    uint32_t qf = 0; for (uint32_t i = 0; i < nq; i++) if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qf = i; break; }
    float prio = 1;
    VkDeviceQueueCreateInfo dq = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qf, .queueCount = 1, .pQueuePriorities = &prio };
    VkDevice dev;
    VK(vkCreateDevice(pd, &(VkDeviceCreateInfo){ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &dq,
        .enabledExtensionCount = 3, .ppEnabledExtensionNames = need }, NULL, &dev));
#define DFN(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(dev, #name)
    DFN(vkGetDeviceQueue); DFN(vkCreateImage); DFN(vkGetImageMemoryRequirements); DFN(vkAllocateMemory); DFN(vkBindImageMemory);
    DFN(vkGetMemoryFdKHR); DFN(vkGetImageDrmFormatModifierPropertiesEXT); DFN(vkGetImageSubresourceLayout);
    DFN(vkCreateCommandPool); DFN(vkAllocateCommandBuffers); DFN(vkBeginCommandBuffer); DFN(vkEndCommandBuffer);
    DFN(vkCmdPipelineBarrier); DFN(vkCmdClearColorImage); DFN(vkQueueSubmit); DFN(vkQueueWaitIdle);

    /* modifiers the driver offers for B8G8R8A8 colour+transfer-dst */
    VkDrmFormatModifierPropertiesEXT mods[64];
    VkDrmFormatModifierPropertiesListEXT ml = { VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT, .drmFormatModifierCount = 64, .pDrmFormatModifierProperties = mods };
    VkFormatProperties2 fp = { VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &ml };
    vkGetPhysicalDeviceFormatProperties2(pd, VK_FORMAT_B8G8R8A8_UNORM, &fp);
    uint64_t usable[64]; uint32_t nu = 0;
    for (uint32_t i = 0; i < ml.drmFormatModifierCount; i++) {
        VkFormatFeatureFlags f = mods[i].drmFormatModifierTilingFeatures;
        printf("  modifier 0x%016llx planes=%u features=0x%x\n", (unsigned long long)mods[i].drmFormatModifier, mods[i].drmFormatModifierPlaneCount, f);
        if (mods[i].drmFormatModifierPlaneCount == 1 && (f & VK_FORMAT_FEATURE_TRANSFER_DST_BIT) && (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
            usable[nu++] = mods[i].drmFormatModifier;
    }
    if (!nu) DIE("no single-plane modifier with transfer-dst + sampled");

    VkImageDrmFormatModifierListCreateInfoEXT ml2 = { VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, .drmFormatModifierCount = nu, .pDrmFormatModifiers = usable };
    VkExternalMemoryImageCreateInfo emi = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .pNext = &ml2, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &emi, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM,
        .extent = { W, H, 1 }, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkImage img; VK(vkCreateImage(dev, &ici, NULL, &img));
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, img, &mr);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t mt = ~0u;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { mt = i; break; }
    if (mt == ~0u) DIE("no device-local memory type for the image");
    VkExportMemoryAllocateInfo exp = { VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
    VkMemoryDedicatedAllocateInfo ded = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .pNext = &exp, .image = img };
    VkDeviceMemory mem; VK(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &ded, .allocationSize = mr.size, .memoryTypeIndex = mt }, NULL, &mem));
    VK(vkBindImageMemory(dev, img, mem, 0));

    VkImageDrmFormatModifierPropertiesEXT chosen = { VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT };
    VK(vkGetImageDrmFormatModifierPropertiesEXT(dev, img, &chosen));
    VkImageSubresource sub = { VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0 };
    VkSubresourceLayout lay; vkGetImageSubresourceLayout(dev, img, &sub, &lay);
    int fd = -1; VK(vkGetMemoryFdKHR(dev, &(VkMemoryGetFdInfoKHR){ VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = mem, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT }, &fd));
    printf("exported: fd=%d modifier=0x%llx offset=%llu pitch=%llu size=%llu\n", fd, (unsigned long long)chosen.drmFormatModifier,
        (unsigned long long)lay.offset, (unsigned long long)lay.rowPitch, (unsigned long long)mr.size);

    /* clear to a known colour: BGRA float (r,g,b,a) = (0.2, 0.4, 0.8, 1.0) -> bytes R=51 G=102 B=204 */
    VkQueue q; vkGetDeviceQueue(dev, qf, 0, &q);
    VkCommandPool pool; VK(vkCreateCommandPool(dev, &(VkCommandPoolCreateInfo){ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = qf }, NULL, &pool));
    VkCommandBuffer cb; VK(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 }, &cb));
    VK(vkBeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }));
    VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageMemoryBarrier b1 = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img, .subresourceRange = rng };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
    VkClearColorValue cc = { .float32 = { 0.2f, 0.4f, 0.8f, 1.0f } };
    vkCmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cc, 1, &rng);
    VkImageMemoryBarrier b2 = b1; b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b2.dstAccessMask = 0; b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b2.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b2.srcQueueFamilyIndex = qf; b2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b2);
    VK(vkEndCommandBuffer(cb));
    VK(vkQueueSubmit(q, 1, &(VkSubmitInfo){ VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb }, VK_NULL_HANDLE));
    VK(vkQueueWaitIdle(q));

    /* ---- EGL side: headless device platform ---- */
    PFNEGLQUERYDEVICESEXTPROC qdev = (PFNEGLQUERYDEVICESEXTPROC)eglGetProcAddress("eglQueryDevicesEXT");
    PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    if (!qdev || !gpd) SKIP("EGL_EXT_device_enumeration/platform_base missing");
    EGLDeviceEXT devs[8]; EGLint nd = 0;
    if (!qdev(8, devs, &nd) || nd < 1) SKIP("no EGL devices");
    EGLDisplay dpy = EGL_NO_DISPLAY;
    for (int i = 0; i < nd && dpy == EGL_NO_DISPLAY; i++) { dpy = gpd(EGL_PLATFORM_DEVICE_EXT, devs[i], NULL); if (dpy != EGL_NO_DISPLAY && !eglInitialize(dpy, NULL, NULL)) dpy = EGL_NO_DISPLAY; }
    if (dpy == EGL_NO_DISPLAY) DIE("eglInitialize on every device failed");
    const char *ex = eglQueryString(dpy, EGL_EXTENSIONS);
    printf("EGL: %s\n", eglQueryString(dpy, EGL_VENDOR));
    if (!strstr(ex, "EGL_EXT_image_dma_buf_import")) SKIP("EGL_EXT_image_dma_buf_import missing");
    int have_mod = strstr(ex, "EGL_EXT_image_dma_buf_import_modifiers") != NULL;
    printf("dma_buf_import_modifiers: %s\n", have_mod ? "yes" : "NO");
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLConfig cfg; EGLint ncfg = 0, ca[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE };
    if (!eglChooseConfig(dpy, ca, &cfg, 1, &ncfg) || !ncfg) { EGLint sa[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE }; if (!eglChooseConfig(dpy, sa, &cfg, 1, &ncfg) || !ncfg) DIE("no EGL config"); }
    EGLint cx[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, cx);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) DIE("EGL context (0x%x)", eglGetError());

    EGLint at[32]; int k = 0;
    at[k++] = EGL_WIDTH; at[k++] = W; at[k++] = EGL_HEIGHT; at[k++] = H;
    at[k++] = EGL_LINUX_DRM_FOURCC_EXT; at[k++] = getenv("DMABUF_XRGB") ? 0x34325258u /* XR24 */ : FOURCC_ARGB8888;
    at[k++] = EGL_DMA_BUF_PLANE0_FD_EXT; at[k++] = fd;
    at[k++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT; at[k++] = (EGLint)lay.offset;
    at[k++] = EGL_DMA_BUF_PLANE0_PITCH_EXT; at[k++] = (EGLint)lay.rowPitch;
    if (have_mod) {
        at[k++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT; at[k++] = (EGLint)(chosen.drmFormatModifier & 0xffffffffu);
        at[k++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT; at[k++] = (EGLint)(chosen.drmFormatModifier >> 32);
    }
    at[k++] = EGL_NONE;
    PFNEGLCREATEIMAGEKHRPROC cimg = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC tgt = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    EGLImageKHR eimg = cimg(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, at);
    if (eimg == EGL_NO_IMAGE_KHR) DIE("eglCreateImageKHR(dma-buf) failed, EGL error 0x%x", eglGetError());
    GLuint tex, fbo; glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex); tgt(GL_TEXTURE_2D, eimg);
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) DIE("imported texture is not renderable/readable (fbo 0x%x)", glCheckFramebufferStatus(GL_FRAMEBUFFER));
    uint8_t px[4] = { 0 };
    glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    printf("pixel read through EGL: R=%u G=%u B=%u A=%u (expected 51 102 204 255)\n", px[0], px[1], px[2], px[3]);
    int ok = abs(px[0] - 51) <= 1 && abs(px[1] - 102) <= 1 && abs(px[2] - 204) <= 1 && px[3] == 255;
    puts(ok ? "dmabuf_probe OK: Vulkan -> dma-buf -> EGL works on this host" : "dmabuf_probe MISMATCH");
    return ok ? 0 : 1;
}
