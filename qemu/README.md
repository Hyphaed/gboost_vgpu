# GB-VGPU — QEMU device (Phase 1)

> Historical notes for the original `gb-vgpu` device. For gb-pvg, the current device, start with the [root README](../README.md).

`hw_display_gb-vgpu.c` + `0001-hw-display-add-gb-vgpu.patch` are the
out-of-tree QEMU device from the plan's Phase 1. The patch applies clean
(dry-run verified) against a fresh `qemu_10.2.1+ds-1ubuntu3.1` source tree —
that's the exact version this host's installed `qemu-system-x86_64` is
(`apt-cache policy qemu`), so a custom build stays behaviorally identical
to the system QEMU everywhere except this one device.

## Reproducing the build

```bash
mkdir -p qemu-src && cd qemu-src
apt-get source qemu               # needs deb-src enabled; unpacks qemu-10.2.1+ds/

cp ../hw_display_gb-vgpu.c qemu-10.2.1+ds/hw/display/gb-vgpu.c
cd qemu-10.2.1+ds
patch -p1 < ../../0001-hw-display-add-gb-vgpu.patch   # only the Kconfig/meson.build hunks apply here -
                                                        # the gb-vgpu.c hunk is a no-op since you just copied it above

# meson/ninja aren't apt-installed on this host - pip --user avoids needing sudo:
pip install --user meson ninja
export PATH="$HOME/.local/bin:$PATH"

./configure --target-list=x86_64-softmmu --disable-werror --enable-kvm -Dinstall_blobs=false \
  --extra-cflags="-O3 -march=native -mtune=native" \
  --extra-cxxflags="-O3 -march=native -mtune=native"
ninja -C build -j"$(nproc)" qemu-system-x86_64
```

The `-O3 -march=native -mtune=native` pair is this project's standing
build policy (see the root `README.md`) - harness whatever CPU features the build
machine actually has rather than a generic baseline. Regression-verified
against the `info pci` milestone below after rebuilding with these flags -
identical output, so the flags didn't change behavior, just target the
host CPU. **Not** using `-ffast-math` here even though the common
convention for kernel modules includes it - QEMU's softfloat/TCG code needs bit-exact IEEE-754 guest FP
emulation, which `-ffast-math` would silently break.

### Option ROMs (`kvmvapic.bin`, `linuxboot.bin`, `linuxboot_dma.bin`, `multiboot*.bin`, `pvh.bin`)

These build from real source in `pc-bios/optionrom/` (plain `gcc -m16
-march=i486`, no special cross-toolchain needed) - `./configure` already
generates `build/pc-bios/optionrom/config.mak` correctly, but **meson
never invokes that Makefile at all** (there's no `meson.build` in that
directory, and nothing in the top-level `meson.build` runs it - not
gated by `install_blobs`, just never wired up for this legacy subproject).
Build them explicitly, once, after `./configure`:

```bash
make -C build/pc-bios/optionrom
```

The main SeaBIOS/VGA BIOS (`bios-256k.bin`, `vgabios-*.bin`) genuinely
can't be built from this tree - `roms/` only has SeaBIOS *config* files,
the actual submodule source was stripped from the `+ds` tarball. Borrowing
the system's `/usr/share/seabios/*.bin` (below) remains the right call.

`-Dinstall_blobs=false` is required on this host: the `+ds` (Debian-source,
blob-stripped) tarball is missing `ast27x0_bootrom.bin` (ASPEED BMC
firmware, irrelevant to x86_64-softmmu), and meson's `install_data()` check
for the whole `blobs` list fails hard on any one missing file regardless of
target list.

## One remaining runtime issue, not part of the patch

**`libtinfow.so.6` not found.** The build's ncurses detection picked up
a wide-char curses lib from a conda/miniforge environment on `PATH`
during configure, not a system package (no system package here actually
ships `libtinfow.so.6`, only `libtinfo.so.6`). Workaround:
`export LD_LIBRARY_PATH="$HOME/.miniforge3/lib:$LD_LIBRARY_PATH"` before
running the built binary. Worth root-causing before Phase 2 (pin
`PATH`/`PKG_CONFIG_PATH` during configure instead), not urgent now.

A full firmware set (SeaBIOS from the system package + option ROMs built
per above) is still needed for anything beyond `info pci` - assemble it
once into a scratch dir and pass `-L` at run time:

```bash
mkdir -p /tmp/gbvgpu-firmware
cp /usr/share/seabios/bios-256k.bin /usr/share/seabios/vgabios-stdvga.bin \
   build/pc-bios/optionrom/*.bin /tmp/gbvgpu-firmware/
```

## Verified milestone (2026-07-30)

No guest boot needed to prove device registration — PCI devices realize at
QEMU machine-init time, independent of CPU execution state, so a monitor
query with the CPU held at `-S` (never started) is sufficient and avoids
the firmware issues above entirely:

```bash
printf 'info pci\nquit\n' | \
  ./build/qemu-system-x86_64 -L /usr/share/seabios \
  -M q35 -nodefaults -device gb-vgpu -monitor stdio -display none -S
```

```
Bus  0, device   1, function 0:
    Display controller: PCI device 1b36:0001
      IRQ 0, pin A
      BAR0: 32 bit memory (not mapped)
      BAR2: 64 bit prefetchable memory (not mapped)
```

Matches `protocol/gb_vgpu_proto.h`'s `GBV_PCI_VENDOR_ID`/`GBV_PCI_DEVICE_ID`
exactly, correctly classed as a display controller, both BARs present with
the right type/size. "(not mapped)" is expected — no firmware/OS has run to
assign real addresses yet.

**Confirmed again, this time via a real Linux kernel's own PCI probe**
(gparted-live's `vmlinuz`/`initrd.img` booted directly with the assembled
firmware set above - no install, no root filesystem needed, PCI
enumeration happens in the kernel's first half-second regardless of
whether init ever finds a root fs):

```
pci 0000:00:02.0: [1b36:0001] type 00 class 0x038000 conventional PCI endpoint
pci 0000:00:02.0: BAR 0 [mem 0xfebf1000-0xfebf1fff]
pci 0000:00:02.0: BAR 2 [mem 0xfe000000-0xfe1fffff 64bit pref]
```

Real assigned addresses this time (firmware allocated actual PCI space),
stronger confirmation than the monitor-only check above.

## Next (not yet done)

- Wire `gbv_doorbell_write()` to the vhost-user-style socket into a running
  `greenboost-vgpud`, replacing the current "just raise the IRQ" stub.
- BAR2 becomes the memfd a running backend hands off, not QEMU-owned RAM.
- Start `guest/linux/gb_vgpu_drm/` (the plan's next Phase 1 deliverable) -
  the device now enumerates cleanly under a real kernel, so a DRM/KMS
  driver has something real to bind against.
