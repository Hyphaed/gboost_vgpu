/* gb_pvg_dirty.h - per-page "written since last scan" tracking for host memory, GetWriteWatch()-style.
 *
 * Mechanism: userfaultfd write-protect in ASYNC mode (UFFD_FEATURE_WP_ASYNC): the kernel clears the protection on the first
 * write and sends no message, so vCPUs/threads never block. PAGEMAP_SCAN(PAGE_IS_WRITTEN | PM_SCAN_WP_MATCHING) then
 * returns the pages written since the previous scan and re-arms exactly those. Unprivileged (UFFD_USER_MODE_ONLY).
 * Needs Linux >= 6.7. Header only, no QEMU dependency, so tests/test_dirty.c exercises it on plain memory.
 *
 * Use: gbpvg_dirty *d = gbpvg_dirty_open();   (NULL: unsupported, caller keeps its full re-read)
 *      gbpvg_dirty_watch(d, p, len);          (idempotent; arms the pages, which count as CLEAN afterwards)
 *      n = gbpvg_dirty_scan(d, p, len, regs, max, 1);  (regions of written pages; rearm=1 resets them)
 * A page that was never populated is reported as written on first touch only (UFFD_FEATURE_WP_UNPOPULATED). */
#ifndef GB_PVG_DIRTY_H
#define GB_PVG_DIRTY_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <linux/userfaultfd.h>
#include <linux/fs.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>

#ifndef PAGE_IS_WRITTEN
#define PAGE_IS_WRITTEN 0x1
#endif

typedef struct gbpvg_dirty { int uffd, pagemap; } gbpvg_dirty;
typedef struct gbpvg_dirty_region { uint64_t start, end; } gbpvg_dirty_region;   /* host addresses, page aligned, [start,end) */

static inline gbpvg_dirty *gbpvg_dirty_open(void)
{
    int uf = (int)syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
    if (uf < 0) return NULL;
    struct uffdio_api api = { .api = UFFD_API,
        .features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED | UFFD_FEATURE_PAGEFAULT_FLAG_WP };
    int pm = -1;
    if (ioctl(uf, UFFDIO_API, &api) || !(api.features & UFFD_FEATURE_WP_ASYNC) ||
        (pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC)) < 0) { close(uf); return NULL; }
    gbpvg_dirty *d = (gbpvg_dirty *)calloc(1, sizeof *d);
    if (!d) { close(uf); close(pm); return NULL; }
    d->uffd = uf; d->pagemap = pm;
    return d;
}

static inline void gbpvg_dirty_close(gbpvg_dirty *d)
{
    if (!d) return;
    close(d->uffd); close(d->pagemap); free(d);
}

/* Registers and arms [addr, addr+len) (must be page aligned). Already-registered ranges (EBUSY) are fine: they are re-armed. */
static inline int gbpvg_dirty_watch(gbpvg_dirty *d, void *addr, size_t len)
{
    struct uffdio_register reg = { .range = { (uintptr_t)addr, len }, .mode = UFFDIO_REGISTER_MODE_WP };
    if (ioctl(d->uffd, UFFDIO_REGISTER, &reg) && errno != EBUSY) return -errno;
    struct uffdio_writeprotect wp = { .range = { (uintptr_t)addr, len }, .mode = UFFDIO_WRITEPROTECT_MODE_WP };
    return ioctl(d->uffd, UFFDIO_WRITEPROTECT, &wp) ? -errno : 0;
}

/* Fills up to max regions of pages written since the last re-arming scan. Returns the region count, or -errno.
 * If the output is full the remaining range is left unscanned and un-re-armed; the return is then max and *more = 1. */
static inline int gbpvg_dirty_scan(gbpvg_dirty *d, void *addr, size_t len, gbpvg_dirty_region *out, int max, int rearm, int *more)
{
    struct page_region vec[256];
    uint64_t cur = (uintptr_t)addr, end = (uintptr_t)addr + len;
    int n = 0;
    if (more) *more = 0;
    while (cur < end) {
        int room = max - n;
        if (room <= 0) { if (more) *more = 1; break; }
        if (room > 256) room = 256;
        struct pm_scan_arg arg = { .size = sizeof arg, .flags = (rearm ? PM_SCAN_WP_MATCHING : 0) | PM_SCAN_CHECK_WPASYNC,
            .start = cur, .end = end, .vec = (uintptr_t)vec, .vec_len = (uint64_t)room,
            .category_mask = PAGE_IS_WRITTEN, .return_mask = PAGE_IS_WRITTEN };
        int r = (int)ioctl(d->pagemap, PAGEMAP_SCAN, &arg);
        if (r < 0) return -errno;
        for (int i = 0; i < r; i++) {
            if (n && out[n - 1].end == vec[i].start) out[n - 1].end = vec[i].end;   /* merge across calls */
            else { out[n].start = vec[i].start; out[n].end = vec[i].end; n++; }
        }
        if (arg.walk_end <= cur) break;
        cur = arg.walk_end;
    }
    return n;
}
#endif
