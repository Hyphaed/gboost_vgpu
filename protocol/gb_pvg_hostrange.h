/* gb_pvg_hostrange.h - a guest buffer expressed as runs of host-virtual pages (for per-page dirty tracking).
 * Pure data structure, no OS dependency, unit-tested by tests/test_dirty.c. */
#ifndef GB_PVG_HOSTRANGE_H
#define GB_PVG_HOSTRANGE_H
#include <stdint.h>
#include <stdbool.h>

#define GBPVG_HOSTRANGE_MAX 64u

struct gbpvg_host_range {
    uint8_t *host;        /* page aligned host address of the first page of the run */
    uint64_t len;         /* multiple of 4096 */
    int64_t buf_off;      /* offset of `host` within the buffer; negative when the buffer starts mid-page */
};

struct gbpvg_host_ranges {
    uint32_t n;
    struct gbpvg_host_range r[GBPVG_HOSTRANGE_MAX];
};

/* Appends one page, merging with the previous run when both host and buffer offsets continue it.
 * Returns false when the buffer is too fragmented for GBPVG_HOSTRANGE_MAX runs. */
static inline bool gbpvg_hostranges_add_page(struct gbpvg_host_ranges *h, uint8_t *host, int64_t buf_off)
{
    if (h->n) {
        struct gbpvg_host_range *p = &h->r[h->n - 1];

        if (p->host + p->len == host && p->buf_off + (int64_t)p->len == buf_off) {
            p->len += 4096u;
            return true;
        }
    }
    if (h->n >= GBPVG_HOSTRANGE_MAX) {
        return false;
    }
    h->r[h->n].host = host;
    h->r[h->n].len = 4096u;
    h->r[h->n].buf_off = buf_off;
    h->n++;
    return true;
}

static inline bool gbpvg_hostranges_equal(const struct gbpvg_host_ranges *a, const struct gbpvg_host_ranges *b)
{
    uint32_t i;

    if (a->n != b->n) {
        return false;
    }
    for (i = 0; i < a->n; i++) {
        if (a->r[i].host != b->r[i].host || a->r[i].len != b->r[i].len || a->r[i].buf_off != b->r[i].buf_off) {
            return false;
        }
    }
    return true;
}

/* Maps a host region [rs, re) inside run `r` to the buffer byte range it covers, clipped to [0, size).
 * Returns false when nothing of the buffer is covered (the region is padding in the head/tail page). */
static inline bool gbpvg_hostrange_to_buf(const struct gbpvg_host_range *r, uint64_t rs, uint64_t re, uint64_t size,
                                          uint64_t *boff, uint64_t *blen)
{
    int64_t a = r->buf_off + (int64_t)(rs - (uint64_t)(uintptr_t)r->host);
    int64_t b = r->buf_off + (int64_t)(re - (uint64_t)(uintptr_t)r->host);

    if (a < 0) {
        a = 0;
    }
    if (b > (int64_t)size) {
        b = (int64_t)size;
    }
    if (b <= a) {
        return false;
    }
    *boff = (uint64_t)a;
    *blen = (uint64_t)(b - a);
    return true;
}
#endif
