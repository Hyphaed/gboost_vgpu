/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
 * GB-VGPU - SPSC byte-ring implementation. See ring.h / gb_vgpu_proto.md.
 */
#include "ring.h"
#include <string.h>

/* Internal padding opcode. Not part of the public enum gbv_opcode (which
 * starts at 1) - a real command can never carry this value, so pop_peek()
 * uses it to recognize "skip to start of slot area" markers transparently. */
#define GBV_OP_NOOP 0u

/* Every slot (header + payload) is padded up to a multiple of this many
 * bytes. struct gbv_cmd_header has u64 members, so exposing a pointer
 * directly into the ring (gbv_ring_pop_peek's zero-copy header/payload
 * pointers) is only well-defined if every header lands 8-byte aligned -
 * without this, an odd-length payload leaves the NEXT header at an
 * unaligned offset (caught by UBSan: "member access within misaligned
 * address"). head/tail start at 0 (aligned) and only ever move by this
 * rounded `need` or jump to exactly 0 on wrap, so the invariant holds by
 * construction - see gbv_ring_push/pop_commit. */
#define GBV_RING_ALIGN 8u

static gbv_u32 align_up(gbv_u32 x, gbv_u32 align)
{
	return (x + align - 1) & ~(align - 1);
}

static gbv_u32 ring_head(const struct gbv_ring_hdr *hdr)
{
	return __atomic_load_n(&hdr->head, __ATOMIC_ACQUIRE);
}

static gbv_u32 ring_tail(const struct gbv_ring_hdr *hdr)
{
	return __atomic_load_n(&hdr->tail, __ATOMIC_ACQUIRE);
}

static void ring_set_head(struct gbv_ring_hdr *hdr, gbv_u32 v)
{
	__atomic_store_n(&hdr->head, v, __ATOMIC_RELEASE);
}

static void ring_set_tail(struct gbv_ring_hdr *hdr, gbv_u32 v)
{
	__atomic_store_n(&hdr->tail, v, __ATOMIC_RELEASE);
}

static gbv_u8 *slot_area(struct gbv_ring_hdr *hdr)
{
	return (gbv_u8 *)hdr + sizeof(*hdr);
}

/* Bytes currently occupied between tail and head, accounting for wrap.
 * head == tail means empty (by convention - the ring never lets head catch
 * all the way up to tail from behind, see gbv_ring_push's fullness check). */
static gbv_u32 used_bytes(const struct gbv_ring_hdr *hdr, gbv_u32 head, gbv_u32 tail)
{
	if (head >= tail)
		return head - tail;
	return hdr->ring_bytes - tail + head;
}

int gbv_ring_init(struct gbv_ring_hdr *hdr, size_t total_bytes)
{
	if (total_bytes <= sizeof(*hdr) + GBV_RING_MIN_BYTES)
		return GBV_RING_ERR_TOO_BIG; /* reused code: "ring too small to be usable" */

	memset(hdr, 0, sizeof(*hdr));
	hdr->magic = GBV_RING_MAGIC;
	hdr->ring_bytes = (gbv_u32)(total_bytes - sizeof(*hdr));
	hdr->head = 0;
	hdr->tail = 0;
	hdr->dropped = 0;
	return GBV_RING_OK;
}

int gbv_ring_attach(const struct gbv_ring_hdr *hdr, size_t total_bytes)
{
	if (hdr->magic != GBV_RING_MAGIC)
		return GBV_RING_ERR_CORRUPT;
	if ((size_t)hdr->ring_bytes + sizeof(*hdr) != total_bytes)
		return GBV_RING_ERR_CORRUPT;
	if (hdr->head >= hdr->ring_bytes || hdr->tail >= hdr->ring_bytes)
		return GBV_RING_ERR_CORRUPT;
	return GBV_RING_OK;
}

int gbv_ring_push(struct gbv_ring_hdr *hdr, gbv_u32 opcode, gbv_u64 resource_id,
		   gbv_u64 fence, const void *payload, gbv_u32 payload_len,
		   struct gbv_cmd_header **out_slot)
{
	gbv_u32 need = align_up((gbv_u32)sizeof(struct gbv_cmd_header) + payload_len, GBV_RING_ALIGN);
	gbv_u32 head = ring_head(hdr);
	gbv_u32 tail = ring_tail(hdr);
	gbv_u32 free_bytes = hdr->ring_bytes - used_bytes(hdr, head, tail) - 1; /* -1: never let head==tail on a full ring */
	gbv_u32 remaining = hdr->ring_bytes - head;
	gbv_u8 *area = slot_area(hdr);
	struct gbv_cmd_header ch;

	if (need > hdr->ring_bytes)
		return GBV_RING_ERR_TOO_BIG;

	/* Does this command fit before the physical end of the slot area? If
	 * not, either pad-and-wrap or, in the rare sub-header sliver case,
	 * wrap without writing anything - see gb_vgpu_proto.md wrap rules. */
	if (need > remaining) {
		gbv_u32 pad_and_real = remaining + need; /* what a wrap costs in total free space */
		if (pad_and_real > free_bytes) {
			__atomic_fetch_add(&hdr->dropped, 1, __ATOMIC_RELAXED);
			return GBV_RING_ERR_FULL;
		}
		if (remaining >= sizeof(struct gbv_cmd_header)) {
			struct gbv_cmd_header pad;
			memset(&pad, 0, sizeof(pad));
			pad.opcode = GBV_OP_NOOP;
			pad.size = remaining - (gbv_u32)sizeof(pad);
			memcpy(area + head, &pad, sizeof(pad));
		}
		/* else: remaining < sizeof(header) - too small even for a pad
		 * marker. Both producer and consumer derive the same "not
		 * enough room, wrap" decision from ring_bytes/head/tail alone,
		 * so no marker needs to be written for this sliver. */
		head = 0;
		free_bytes -= remaining; /* the pad (or sliver) is now "used" until wrap catches up */
	}

	if (need > free_bytes)
		return GBV_RING_ERR_FULL; /* second check: the sliver/pad case can eat the last free bytes */

	memset(&ch, 0, sizeof(ch));
	ch.opcode = opcode;
	ch.size = payload_len;
	ch.resource_id = resource_id;
	ch.fence = fence;
	memcpy(area + head, &ch, sizeof(ch));
	if (payload_len)
		memcpy(area + head + sizeof(ch), payload, payload_len);

	if (out_slot)
		*out_slot = (struct gbv_cmd_header *)(area + head);
	ring_set_head(hdr, head + need); /* need <= remaining here, so no wrap mid-command */
	return GBV_RING_OK;
}

int gbv_ring_pop_peek(struct gbv_ring_hdr *hdr, struct gbv_cmd_header **out_hdr,
		      const void **out_payload)
{
	gbv_u32 head = ring_head(hdr);
	gbv_u32 tail = ring_tail(hdr);
	gbv_u32 remaining;
	gbv_u8 *area = slot_area(hdr);
	struct gbv_cmd_header *slot;

	if (tail == head)
		return GBV_RING_ERR_EMPTY;

	remaining = hdr->ring_bytes - tail;
	if (remaining < sizeof(struct gbv_cmd_header)) {
		/* Matches the producer's sub-header sliver skip - wrap tail
		 * to 0 and re-derive emptiness from there. */
		tail = 0;
		ring_set_tail(hdr, tail);
		if (tail == head)
			return GBV_RING_ERR_EMPTY;
		remaining = hdr->ring_bytes - tail;
	}

	slot = (struct gbv_cmd_header *)(area + tail);
	if (slot->opcode == GBV_OP_NOOP) {
		/* Pad slot: skip it and retry from offset 0. */
		ring_set_tail(hdr, 0);
		return gbv_ring_pop_peek(hdr, out_hdr, out_payload);
	}

	*out_hdr = slot;
	*out_payload = area + tail + sizeof(*slot);
	return GBV_RING_OK;
}

void gbv_ring_pop_commit(struct gbv_ring_hdr *hdr, const struct gbv_cmd_header *hdr_read)
{
	gbv_u32 tail = ring_tail(hdr);
	gbv_u32 need = align_up((gbv_u32)sizeof(*hdr_read) + hdr_read->size, GBV_RING_ALIGN);
	ring_set_tail(hdr, tail + need);
}
