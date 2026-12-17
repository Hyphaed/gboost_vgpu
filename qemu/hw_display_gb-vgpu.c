/*
 * GB-VGPU - GreenBoost Virtual GPU PCI device (Phase 1)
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
 * Phase 1 "QEMU device + Linux-guest validation"):
 *
 * BAR0 exposes exactly the registers protocol/gb_vgpu_proto.h documents
 * (device id, protocol version, BAR2 size, two doorbells, IRQ
 * enable/status). With `socket=<path>` set, realize() connects to a
 * running greenboost-vgpud and performs Phase 0's existing handshake
 * (backend/ipc_handshake.h, unchanged - the backend doesn't care whether
 * its client is tools/gbvgpu-triangle.c or this device): BAR2 becomes the
 * backend's real memfd via memory_region_init_ram_from_fd() instead of
 * QEMU-owned RAM, and doorbell register writes forward to the backend's
 * doorbell eventfd instead of raising the IRQ locally.
 *
 * Two things deliberately NOT done here, both noted at their point of
 * use below: the "ram_fd" the handshake also hands over (Phase 0's
 * guest-RAM-mem-table stand-in) is received and closed, unused - UPLOAD
 * will correctly reject with GBV_ERR_UNKNOWN_RESOURCE/BAD_SIZE in
 * QEMU-attached mode until real guest-RAM-as-memfd wiring lands (see
 * gb_vgpu_proto.md's Protocol section on memory_backend-memfd). And
 * backend->guest completion is NOT yet interrupt-driven - the guest
 * polls the fence page in BAR2 directly, same as
 * tools/gbvgpu-triangle.c does; GBV_REG_IRQ_ENABLE/STATUS stay live for
 * the no-backend (standalone/monitor-probe) fallback path only.
 *
 * Uses plain blocking POSIX socket()/connect()/recvmsg() rather than
 * QEMU's chardev+QIOChannel abstraction (the pattern hw/misc/ivshmem-pci.c
 * uses for an almost identical shared-memory-over-socket setup) because
 * chardev connections are async - the handshake's fds wouldn't be
 * available until after realize() returns, and PCI BAR registration
 * needs to happen during realize(). A blocking connect is fine here: the
 * backend is expected to already be running and listening before QEMU
 * starts (see qemu/README.md's test recipe).
 *
 * Register offsets/BAR2 layout constants and the handshake struct come from
 * protocol/gb_vgpu_proto.h and backend/ipc_handshake.h in the greenboost_vgpu
 * repo, installed into this tree's include/hw/display/ by the same patch
 * that adds this file (see qemu/README.md) - no hand-duplicated copies here.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "hw/pci/pci.h"
#include "hw/pci/msi.h"
#if QEMU_VERSION_MAJOR >= 11
#include "hw/core/qdev-properties.h"
#else
#include "hw/qdev-properties.h"
#endif
#include "qom/object.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/display/gb_vgpu_proto.h"
#include "hw/display/gbv_ipc_handshake.h"
#include <sys/socket.h>
#include <sys/un.h>

#define TYPE_GB_VGPU "gb-vgpu"
typedef struct GBVgpuState GBVgpuState;
DECLARE_INSTANCE_CHECKER(GBVgpuState, GB_VGPU, TYPE_GB_VGPU)

struct GBVgpuState {
    PCIDevice pdev;
    MemoryRegion bar0;
    MemoryRegion bar2;

    uint32_t irq_enable;
    uint32_t irq_status;

    char *socket_path;   /* QOM property; NULL = standalone fallback, no backend */
    int backend_sock_fd;     /* -1 if not connected; kept open for the device's
                              * lifetime - see gbv_connect_backend()'s comment
                              * on why closing it early is wrong, not just
                              * unnecessary */
    int backend_doorbell_fd; /* -1 if not connected */
};

static bool gbv_msi_enabled(GBVgpuState *s)
{
    return msi_enabled(&s->pdev);
}

static void gbv_update_irq(GBVgpuState *s)
{
    bool level = (s->irq_enable & s->irq_status) != 0;

    if (gbv_msi_enabled(s)) {
        if (level) {
            msi_notify(&s->pdev, 0);
        }
    } else {
        pci_set_irq(&s->pdev, level);
    }
}

/*
 * With a backend attached, forward the doorbell exactly like
 * tools/gbvgpu-triangle.c does (a plain eventfd write) and let the guest
 * poll BAR2's fence page for completion - no IRQ involved yet, see file
 * header. Without one (standalone/monitor-probe fallback), fall back to
 * the original stub: just set GBV_IRQ_STATUS_FENCE so the register/IRQ
 * contract is still exercisable without a running backend.
 */
static void gbv_doorbell_write(GBVgpuState *s)
{
    if (s->backend_doorbell_fd >= 0) {
        uint64_t one = 1;
        if (write(s->backend_doorbell_fd, &one, sizeof(one)) != (ssize_t)sizeof(one)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "gb-vgpu: doorbell forward to backend failed: %s\n",
                          strerror(errno));
        }
        return;
    }
    s->irq_status |= GBV_IRQ_STATUS_FENCE;
    gbv_update_irq(s);
}

static uint64_t gbv_bar0_read(void *opaque, hwaddr addr, unsigned size)
{
    GBVgpuState *s = opaque;

    if (size != 4) {
        return 0;
    }

    switch (addr) {
    case GBV_REG_DEVICE_ID:
        return GBV_PCI_DEVICE_ID;
    case GBV_REG_PROTO_VERSION:
        return GBV_PROTO_VERSION;
    case GBV_REG_BAR2_SIZE:
        return GBV_BAR2_TOTAL_BYTES;
    case GBV_REG_IRQ_ENABLE:
        return s->irq_enable;
    case GBV_REG_IRQ_STATUS:
        return s->irq_status;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gb-vgpu: BAR0 read from unknown offset 0x%"PRIx64"\n", addr);
        return 0;
    }
}

static void gbv_bar0_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    GBVgpuState *s = opaque;

    if (size != 4) {
        return;
    }

    switch (addr) {
    case GBV_REG_DOORBELL_CMD:
    case GBV_REG_DOORBELL_CTRL:
        gbv_doorbell_write(s);
        break;
    case GBV_REG_IRQ_ENABLE:
        s->irq_enable = val;
        gbv_update_irq(s);
        break;
    case GBV_REG_IRQ_STATUS:
        /* RW1C: writing 1 to a bit clears it. */
        s->irq_status &= ~val;
        gbv_update_irq(s);
        break;
    case GBV_REG_DEVICE_ID:
    case GBV_REG_PROTO_VERSION:
    case GBV_REG_BAR2_SIZE:
        /* read-only */
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "gb-vgpu: BAR0 write to unknown offset 0x%"PRIx64"\n", addr);
        break;
    }
}

static const MemoryRegionOps gbv_bar0_ops = {
    .read = gbv_bar0_read,
    .write = gbv_bar0_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};

/*
 * Connects to a running greenboost-vgpud and performs Phase 0's existing
 * handshake unchanged: recv one struct gbv_handshake plus 3 fds
 * (bar2_fd, ram_fd, doorbell_fd) via SCM_RIGHTS. On success, fills in
 * *sock_fd_out/bar2_fd_out/doorbell_fd_out and returns true; ram_fd is
 * closed here (unused - see file header). *sock_fd_out must be kept open
 * for the device's lifetime, NOT closed once the fds are extracted: the
 * backend's own accept loop (backend/main.c) treats this socket closing
 * as "client disconnected" and exits its serve loop right then, the same
 * way it already does when tools/gbvgpu-triangle.c's process exits at the
 * end of a conformance run. An earlier version of this function closed
 * the socket right after the handshake (nothing else is exchanged over
 * it, so it looked safe) and that made the backend exit within
 * milliseconds of every attach, before the device ever got to use the
 * bar2/doorbell fds it had just received - found by checking the
 * backend's own log after a real end-to-end test, not by inspection.
 */
static bool gbv_connect_backend(const char *path, int *sock_fd_out, int *bar2_fd_out,
                                 int *doorbell_fd_out, Error **errp)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        error_setg_errno(errp, errno, "gb-vgpu: socket() failed");
        return false;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        error_setg_errno(errp, errno, "gb-vgpu: connect(%s) failed - is "
                          "greenboost-vgpud running and listening there?", path);
        close(fd);
        return false;
    }

    struct gbv_handshake hs;
    char cmsgbuf[CMSG_SPACE(3 * sizeof(int))];
    struct iovec iov = { &hs, sizeof(hs) };
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsgbuf;
    msg.msg_controllen = sizeof(cmsgbuf);

    if (recvmsg(fd, &msg, 0) <= 0) {
        error_setg_errno(errp, errno, "gb-vgpu: handshake recvmsg failed");
        close(fd);
        return false;
    }
    if (hs.magic != GBV_HANDSHAKE_MAGIC || hs.proto_version != GBV_PROTO_VERSION) {
        error_setg(errp, "gb-vgpu: handshake magic/version mismatch "
                   "(got magic=0x%x version=%u)", hs.magic, hs.proto_version);
        close(fd);
        return false;
    }
    if (hs.bar2_bytes != GBV_BAR2_TOTAL_BYTES) {
        error_setg(errp, "gb-vgpu: backend's BAR2 size (%"PRIu64") doesn't "
                   "match this device's (%u) - rebuild both from the same "
                   "protocol/gb_vgpu_proto.h", hs.bar2_bytes, GBV_BAR2_TOTAL_BYTES);
        close(fd);
        return false;
    }
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    if (!cmsg || cmsg->cmsg_len != CMSG_LEN(3 * sizeof(int))) {
        error_setg(errp, "gb-vgpu: expected 3 fds from backend handshake");
        close(fd);
        return false;
    }
    int *fds = (int *)CMSG_DATA(cmsg);
    *bar2_fd_out = fds[0];
    close(fds[1]); /* ram_fd - unused, see file header */
    *doorbell_fd_out = fds[2];
    *sock_fd_out = fd; /* kept open - see this function's comment */
    return true;
}

static void pci_gbv_realize(PCIDevice *pdev, Error **errp)
{
    GBVgpuState *s = GB_VGPU(pdev);
    uint8_t *pci_conf = pdev->config;
    int bar2_fd = -1;

    s->backend_sock_fd = -1;
    s->backend_doorbell_fd = -1;

    pci_config_set_interrupt_pin(pci_conf, 1);

    if (msi_init(pdev, 0, 1, true, false, errp)) {
        return;
    }

    memory_region_init_io(&s->bar0, OBJECT(s), &gbv_bar0_ops, s,
                           "gbv-bar0", GBV_BAR0_SIZE);
    pci_register_bar(pdev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &s->bar0);

    if (s->socket_path) {
        if (!gbv_connect_backend(s->socket_path, &s->backend_sock_fd, &bar2_fd,
                                  &s->backend_doorbell_fd, errp)) {
            return;
        }
        /* memory_region_init_ram_from_fd() takes ownership of bar2_fd - do
         * not close it (matches hw/misc/ivshmem-pci.c's process_msg_shmem,
         * the closest existing precedent for this exact shape of device). */
        if (!memory_region_init_ram_from_fd(&s->bar2, OBJECT(s), "gbv-bar2",
                                             GBV_BAR2_TOTAL_BYTES, RAM_SHARED,
                                             bar2_fd, 0, errp)) {
            return;
        }
    } else {
        /*
         * Standalone fallback (no socket= given): plain QEMU-owned RAM, so
         * `-device gb-vgpu` with no backend still probes correctly for
         * quick monitor-only checks (see qemu/README.md's `info pci`
         * milestone) without requiring greenboost-vgpud to be running.
         */
        memory_region_init_ram(&s->bar2, OBJECT(s), "gbv-bar2",
                                GBV_BAR2_TOTAL_BYTES, errp);
        if (*errp) {
            return;
        }
    }
    pci_register_bar(pdev, 2,
                      PCI_BASE_ADDRESS_SPACE_MEMORY |
                      PCI_BASE_ADDRESS_MEM_TYPE_64 |
                      PCI_BASE_ADDRESS_MEM_PREFETCH,
                      &s->bar2);
}

static void pci_gbv_uninit(PCIDevice *pdev)
{
    GBVgpuState *s = GB_VGPU(pdev);

    if (s->backend_doorbell_fd >= 0) {
        close(s->backend_doorbell_fd);
    }
    if (s->backend_sock_fd >= 0) {
        close(s->backend_sock_fd);
    }
    msi_uninit(pdev);
}

static const Property gbv_properties[] = {
    DEFINE_PROP_STRING("socket", GBVgpuState, socket_path),
};

static void gbv_class_init(ObjectClass *class, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(class);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(class);

    k->realize = pci_gbv_realize;
    k->exit = pci_gbv_uninit;
    k->vendor_id = GBV_PCI_VENDOR_ID;
    k->device_id = GBV_PCI_DEVICE_ID;
    k->revision = 0x00;
    k->class_id = PCI_CLASS_DISPLAY_OTHER;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    dc->desc = "GreenBoost Virtual GPU";
    device_class_set_props(dc, gbv_properties);
}

static const TypeInfo gbv_types[] = {
    {
        .name          = TYPE_GB_VGPU,
        .parent        = TYPE_PCI_DEVICE,
        .instance_size = sizeof(GBVgpuState),
        .class_init    = gbv_class_init,
        .interfaces    = (const InterfaceInfo[]) {
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            { },
        },
    }
};

DEFINE_TYPES(gbv_types)
