/* Unit test for protocol/gb_pvg_dirty.h on plain anonymous memory (no QEMU, no guest). Exit 77 = unsupported kernel (skipped). */
#include "../protocol/gb_pvg_dirty.h"
#include "../protocol/gb_pvg_hostrange.h"
#include <sys/mman.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>

#define PG 4096
#define NPG 4096
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint8_t *base;
static void *writer(void *a) { (void)a; for (int i = 0; i < NPG; i += 2) base[(size_t)i * PG] = 7; return NULL; }

static void test_hostranges(void)
{
    static uint8_t pool[64 * 4096];
    struct gbpvg_host_ranges h = { 0 };
    uint64_t bo = 0, bl = 0;

    /* buffer starting 100 bytes into its first page: pages 0,1,2 contiguous in host, page 3 elsewhere */
    CHECK(gbpvg_hostranges_add_page(&h, pool + 0 * 4096, -100), "add0");
    CHECK(gbpvg_hostranges_add_page(&h, pool + 1 * 4096, -100 + 4096), "add1");
    CHECK(gbpvg_hostranges_add_page(&h, pool + 2 * 4096, -100 + 8192), "add2");
    CHECK(gbpvg_hostranges_add_page(&h, pool + 9 * 4096, -100 + 12288), "add3");
    CHECK(h.n == 2 && h.r[0].len == 3 * 4096 && h.r[1].len == 4096, "merge: n=%u", h.n);
    /* host-contiguous but buffer-discontiguous must not merge */
    CHECK(gbpvg_hostranges_add_page(&h, pool + 10 * 4096, 999999), "add4");
    CHECK(h.n == 3, "no merge across buffer gap: n=%u", h.n);

    uint64_t size = 3 * 4096 + 50;                        /* tail page holds 50 bytes of the buffer + 100 head offset */
    CHECK(gbpvg_hostrange_to_buf(&h.r[0], (uint64_t)(uintptr_t)pool, (uint64_t)(uintptr_t)pool + 4096, size, &bo, &bl) && bo == 0 && bl == 4096 - 100,
          "head page clipped (bo=%llu bl=%llu)", (unsigned long long)bo, (unsigned long long)bl);
    CHECK(gbpvg_hostrange_to_buf(&h.r[1], (uint64_t)(uintptr_t)(pool + 9 * 4096), (uint64_t)(uintptr_t)(pool + 10 * 4096), size, &bo, &bl) && bo == 3 * 4096 - 100 && bl == 150,
          "tail page clipped (bo=%llu bl=%llu)", (unsigned long long)bo, (unsigned long long)bl);
    CHECK(!gbpvg_hostrange_to_buf(&h.r[2], (uint64_t)(uintptr_t)(pool + 10 * 4096), (uint64_t)(uintptr_t)(pool + 11 * 4096), size, &bo, &bl), "page past the end");

    struct gbpvg_host_ranges a = { 0 }, b = { 0 };
    gbpvg_hostranges_add_page(&a, pool, 0); gbpvg_hostranges_add_page(&b, pool, 0);
    CHECK(gbpvg_hostranges_equal(&a, &b), "equal");
    gbpvg_hostranges_add_page(&b, pool + 5 * 4096, 4096);
    CHECK(!gbpvg_hostranges_equal(&a, &b), "unequal");

    struct gbpvg_host_ranges f = { 0 };                   /* fragmentation limit */
    int ok = 1;
    for (uint32_t i = 0; i < GBPVG_HOSTRANGE_MAX + 1; i++) ok &= gbpvg_hostranges_add_page(&f, pool + (i % 2 ? 40 : 0) * 4096 + (i / 2) * 4096, (int64_t)i * 4096 * 7);
    CHECK(!ok && f.n == GBPVG_HOSTRANGE_MAX, "fragmentation capped (n=%u)", f.n);
}

/* Two buffers covering the SAME pages (suballocation): the kernel's written flag is consumed by the first scan, so the
 * per-page generation table (as in xvk_buf_sync_dirty) must let the second buffer still see the write. */
static void test_shared_pages(gbpvg_dirty *d)
{
    enum { NP = 8 };
    uint8_t *m = mmap(NULL, NP * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint64_t gen[NP] = { 0 }, ctr = 0, trk[2] = { 0, 0 };
    gbpvg_dirty_region r[8];
    int more, b, p, changed[2];

    memset(m, 1, NP * PG);
    gbpvg_dirty_watch(d, m, NP * PG);
    m[3 * PG + 10] = 9;                                      /* the guest writes page 3 */
    for (b = 0; b < 2; b++) {                                /* both buffers sync, A first */
        uint64_t gnew = ctr + 1;
        int n = gbpvg_dirty_scan(d, m, NP * PG, r, 8, 1, &more), k, any = 0;

        for (k = 0; k < n; k++) {
            for (uint64_t q = (r[k].start - (uintptr_t)m) / PG; q < (r[k].end - (uintptr_t)m) / PG; q++) gen[q] = gnew;
            any = 1;
        }
        if (any) ctr = gnew;
        changed[b] = 0;
        for (p = 0; p < NP; p++) changed[b] += gen[p] > trk[b];
        trk[b] = ctr;
    }
    CHECK(changed[0] == 1 && changed[1] == 1, "both buffers see the shared write (A=%d B=%d)", changed[0], changed[1]);
}

int main(void)
{
    test_hostranges();
    gbpvg_dirty *d = gbpvg_dirty_open();
    if (!d) { puts("skip: async uffd-wp unsupported (hostrange tests ran)"); return fails ? 1 : 77; }
    base = mmap(NULL, (size_t)NPG * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(base, 1, (size_t)NPG * PG);
    static gbpvg_dirty_region r[4096]; int more;

    CHECK(gbpvg_dirty_watch(d, base, (size_t)NPG * PG) == 0, "watch");
    CHECK(gbpvg_dirty_scan(d, base, (size_t)NPG * PG, r, 8, 1, &more) == 0, "clean after arming");

    base[10 * PG] = 2; base[11 * PG + 5] = 2; base[500 * PG] = 2;
    int n = gbpvg_dirty_scan(d, base, (size_t)NPG * PG, r, 8, 1, &more);
    CHECK(n == 2 && !more, "adjacent pages merge: got %d", n);
    CHECK(n == 2 && r[0].start == (uintptr_t)base + 10 * PG && r[0].end == (uintptr_t)base + 12 * PG, "region 0");
    CHECK(n == 2 && r[1].start == (uintptr_t)base + 500 * PG && r[1].end == r[1].start + PG, "region 1");
    CHECK(gbpvg_dirty_scan(d, base, (size_t)NPG * PG, r, 8, 1, &more) == 0, "rescan is empty");

    /* a sub-range scan only re-arms its own range */
    base[20 * PG] = 3; base[3000 * PG] = 3;
    n = gbpvg_dirty_scan(d, base, 100 * PG, r, 8, 1, &more);
    CHECK(n == 1 && r[0].start == (uintptr_t)base + 20 * PG, "sub-range sees only its page (%d)", n);
    n = gbpvg_dirty_scan(d, base + 2000 * PG, 2000 * PG, r, 8, 0, &more);
    CHECK(n == 1 && r[0].start == (uintptr_t)base + 3000 * PG, "peek sees the other page (%d)", n);
    n = gbpvg_dirty_scan(d, base + 2000 * PG, 2000 * PG, r, 8, 1, &more);
    CHECK(n == 1, "peek did not re-arm (%d)", n);

    /* truncated output reports more=1; draining in a loop finds every page */
    gbpvg_dirty_scan(d, base, (size_t)NPG * PG, r, 8, 1, &more);
    for (int i = 0; i < NPG; i += 2) base[(size_t)i * PG] = 4;          /* 2048 separate pages */
    int total = 0;
    n = gbpvg_dirty_scan(d, base, (size_t)NPG * PG, r, 8, 1, &more);
    CHECK(n == 8 && more, "truncation flagged (n=%d more=%d)", n, more);
    total += n;
    CHECK(gbpvg_dirty_scan(d, base, (size_t)NPG * PG, r, 4096, 1, &more) >= 0, "drain call");
    /* every page is either reported, or was still armed: after the loop a final scan must be empty */
    CHECK(gbpvg_dirty_scan(d, base, (size_t)NPG * PG, r, 4096, 1, &more) == 0, "empty after drain");
    (void)total;

    /* concurrent writer thread: nothing blocks, every written page is seen */
    pthread_t t; pthread_create(&t, NULL, writer, NULL); pthread_join(t, NULL);
    n = gbpvg_dirty_scan(d, base, (size_t)NPG * PG, r, 4096, 1, &more);
    CHECK(n == NPG / 2 && !more, "writer thread pages (%d)", n);

    test_shared_pages(d);

    /* watch is idempotent */
    CHECK(gbpvg_dirty_watch(d, base, (size_t)NPG * PG) == 0, "re-watch");
    gbpvg_dirty_close(d);
    printf(fails ? "FAILED (%d)\n" : "test_dirty OK\n", fails);
    return fails != 0;
}
