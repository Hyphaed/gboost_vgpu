/* uffd async write-protect + PAGEMAP_SCAN probe: tracks which pages of an anonymous (THP) mapping were written, exactly like
 * a GetWriteWatch(). Unprivileged (UFFD_USER_MODE_ONLY). Build: cc -O2 -o uffd_async_wp_probe tools/uffd_async_wp_probe.c
 * Result on the owner host (kernel 7.2): 5 written pages reported as 5 regions, second scan 0, one more write 1. */
#define _GNU_SOURCE
#include <linux/userfaultfd.h>
#include <linux/fs.h>
#include <sys/syscall.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#ifndef PAGE_IS_WRITTEN
#define PAGE_IS_WRITTEN 0x1
#endif

int main(void)
{
    size_t len = 64 << 20, i;
    uint8_t *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    madvise(m, len, MADV_HUGEPAGE);
    memset(m, 1, len);                                   /* populate (THP) */
    int uf = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
    if (uf < 0) { perror("userfaultfd"); return 1; }
    struct uffdio_api api = { .api = UFFD_API, .features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED | UFFD_FEATURE_PAGEFAULT_FLAG_WP };
    if (ioctl(uf, UFFDIO_API, &api)) { perror("UFFDIO_API"); return 1; }
    struct uffdio_register reg = { .range = { (uintptr_t)m, len }, .mode = UFFDIO_REGISTER_MODE_WP };
    if (ioctl(uf, UFFDIO_REGISTER, &reg)) { perror("REGISTER"); return 1; }
    struct uffdio_writeprotect wp = { .range = { (uintptr_t)m, len }, .mode = UFFDIO_WRITEPROTECT_MODE_WP };
    if (ioctl(uf, UFFDIO_WRITEPROTECT, &wp)) { perror("WRITEPROTECT"); return 1; }
    for (i = 0; i < 5; i++) m[(i * 7919 % 16000) * 4096] = 9;      /* write to 5 pages */
    int pm = open("/proc/self/pagemap", O_RDONLY);
    struct page_region regs[64];
    struct pm_scan_arg arg = { .size = sizeof(arg), .flags = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC, .start = (uintptr_t)m, .end = (uintptr_t)m + len,
        .vec = (uintptr_t)regs, .vec_len = 64, .category_mask = PAGE_IS_WRITTEN, .return_mask = PAGE_IS_WRITTEN };
    int n = ioctl(pm, PAGEMAP_SCAN, &arg);
    if (n < 0) { perror("PAGEMAP_SCAN"); return 1; }
    printf("regions written: %d (expected 5 separate pages)\n", n);
    for (i = 0; i < (size_t)n; i++) printf("  %lx +%lu pages\n", (unsigned long)((regs[i].start - (uintptr_t)m) / 4096), (unsigned long)((regs[i].end - regs[i].start) / 4096));
    n = ioctl(pm, PAGEMAP_SCAN, &arg);
    printf("second scan (nothing written since): %d regions\n", n);
    m[100 * 4096] = 1; n = ioctl(pm, PAGEMAP_SCAN, &arg);
    printf("after one more write: %d region(s)\n", n);
    return 0;
}
