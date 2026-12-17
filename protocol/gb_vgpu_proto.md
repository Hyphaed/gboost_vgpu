# GB-VGPU wire protocol — v0

Companion doc to `gb_vgpu_proto.h`. That header is the source of truth for
struct layout; this file is the source of truth for *why* and for the rules
that keep three independently-built consumers (guest kext, QEMU device
patch, `greenboost-vgpud`) compatible.

## Versioning rule

`GBV_PROTO_VERSION` is checked once, at attach, via `GBV_OP_DEVICE_CAPS` →
`gbv_caps_reply.proto_version`. A version mismatch is a hard attach failure,
never a soft downgrade — v0 has no compatibility story yet because there is
only one guest driver and one backend to keep in sync. Once the macOS kext
ships (Phase 2) and gets Apple-signed independently of the backend's release
cadence, this rule changes: new opcodes get added at the end of the enum and
old opcodes' struct layouts never change in place. That's future work, noted
here so Phase 0 doesn't paint itself into a corner.

## Why two rings

- **Command ring**: one-way, guest → backend. `DRAW`/`DISPATCH`/`UPLOAD`/etc.
  Fire-and-forget unless the caller sets a non-zero `fence` in the command
  header, in which case the backend advances `gbv_fence_page.completed_fence`
  past that value once the GPU work retires (not just once it's dequeued —
  the fence is a *GPU* completion signal, backed by a `VkFence`/timeline
  semaphore in the backend, not a queue-drain signal).
- **Control ring**: bidirectional, low-frequency (`DEVICE_CAPS`,
  `FENCE_WAIT`). Kept separate from the command ring so a full command ring
  under load never blocks a capability query or a blocking wait — those go
  through their own slot area with independent head/tail.

## Doorbell semantics

Writing `GBV_REG_DOORBELL_CMD` (or `_CTRL`) does **not** pass any data itself
— it is purely a wakeup. The actual command was already published into the
ring (guest wrote the slot, then advanced `ring_hdr.head`, *then* rang the
doorbell — that ordering matters, see barrier note in the header). QEMU
forwards the MMIO write as an eventfd `write()` to the backend; the backend
services *all* pending ring entries on each wakeup, not just one, so a burst
of doorbells while the backend is mid-batch collapses into one drain pass.

## Resource IDs

64-bit, allocated by the **backend**, returned synchronously by writing the
new ID into `gbv_cmd_header.resource_id` of the *same* slot before advancing
`tail` — i.e. the guest reads back its own submitted slot after seeing the
consumer catch up, rather than waiting on a separate reply. This avoids a
round-trip on the hot path (`CREATE_BUFFER` followed immediately by
`UPLOAD` is the common case). ID `0` is reserved (means "no resource" /
"default framebuffer" depending on opcode, documented per-opcode above).

## Format/usage enums

Deliberately **not** finalized in v0 beyond "VkFormat-compatible" and
"VkBufferUsageFlags-compatible" — Phase 0's triangle only needs
`VK_FORMAT_R8G8B8A8_UNORM` and vertex/uniform buffers. Do not build out the
full enum space speculatively; add values as `tools/gbvgpu-triangle.c` (and
later the DRM driver) actually need them. Each addition is additive to the
enum and does not bump `GBV_PROTO_VERSION` as long as it's a new value, not
a redefinition.

## Memory model

- BAR2 (rings + fence page) is backend-allocated shared memory, mapped by
  QEMU as a RAM region behind the BAR. Guest and backend both see it
  directly — no copy, no QEMU-mediated read/write per command.
- Bulk data (vertex buffers, texture uploads) does **not** go through BAR2.
  `UPLOAD`'s ranges reference offsets into the guest-RAM mem-table the
  backend received from QEMU at attach (the vhost-user-style
  `SET_MEM_TABLE` analog in the plan). This requires guest RAM to be
  memfd-backed (`-object memory-backend-memfd,...,share=on`) — see the top
  level plan's Protocol section for the `Run-macOS.sh` change this implies.
  Phase 0 doesn't have a VM at all yet, so its harness (`tools/`) fakes the
  mem-table with a single anonymous `mmap` region it controls on both ends.

## Untrusted input

Every field in `gbv_cmd_header` and every opcode payload is attacker-
controlled from the backend's perspective (compromised guest driver, or in
Phase 0, a fuzzer standing in for one). The backend must reject before
touching Vulkan:
- `opcode` outside `enum gbv_opcode`'s defined range → `GBV_ERR_BAD_OPCODE`.
- `size` inconsistent with the opcode's expected payload struct (accounting
  for variable-length tails like `UPLOAD`'s ranges or `CREATE_SHADER`'s
  SPIR-V blob) → `GBV_ERR_BAD_SIZE`.
- `resource_id` not present in the backend's live table → `GBV_ERR_UNKNOWN_RESOURCE`.
- Any `guest_phys_offset`/`length` in an `UPLOAD` range that falls outside
  the mem-table's mapped extent → `GBV_ERR_BAD_SIZE` (reused; no dedicated
  code yet, add one if this needs distinguishing in practice).

On rejection: write `last_error_fence`/`last_error_code` into the fence
page, drop the command, keep consuming the ring. A malformed command must
never crash the backend and must never silently succeed.

## Control ring — v0 status: reserved, not wired up

`gbv_ring.[ch]` is strictly single-producer/single-consumer: one side owns
`head`, the other owns `tail`, permanently. The control ring's documented
"backend replies in the following slot" convention needs the backend to
*also* produce into the same ring the guest produces into - two producers,
one buffer - which the current SPSC ring cannot do safely (both sides
advancing `head` races). Building that properly means either two one-way
rings (ctrl_req, ctrl_reply) or a real MPSC scheme; deferred past Phase 0
rather than shipping something with a broken concurrency model.

Practical effect on `backend/main.c` and `tools/gbvgpu-triangle.c`: only the
command ring is drained. `GBV_OP_DEVICE_CAPS` and `GBV_OP_FENCE_WAIT` are
reserved opcodes with defined reply structs, but v0 has no code path that
sends or answers them. Fence waiting instead uses exactly what the fence
page's own doc comment already says - "guest polls read-only" - the
triangle tool spins on `gbv_fence_page.completed_fence` directly over the
shared BAR2 mapping, no ring round-trip needed. Resolve this before Phase 1
if a real guest driver needs caps negotiation or blocking waits.

## PCI identity

Vendor ID `0x1B36` is QEMU's own allocated PCI vendor ID range for virtual
devices (shared with `virtio-*`, `pvpanic`, etc. — this is intentional,
signals "this is a QEMU paravirtual device" the same way those do). Device
ID `0x0001` in `gb_vgpu_proto.h` is a **placeholder** — before Phase 1 opens
a real QEMU device patch, either register a proper subsystem/device ID pair
or confirm with upstream QEMU convention for out-of-tree device IDs. The
`IOPCIPrimaryMatch` string the macOS kext binds on is built from this pair,
so once Phase 2 starts signing kexts, the ID must not change again.
