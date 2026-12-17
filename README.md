# gb-pvg

A QEMU device that lets a **macOS guest use the host's GPU on Linux/KVM**, with no driver installed in the guest.

macOS ships a driver for Apple's own paravirtual GPU, `AppleParavirtGPU.kext`. gb-pvg presents the PCI device and register interface that this stock kext expects. The kext binds to it, and Metal work from the guest is decoded on the host and executed through **Vulkan**. Shaders are translated from Apple's AIR to SPIR-V on the way.

> **Status: working.** First stable release, `v0.1.0`. It boots macOS 26 (Tahoe) to a working desktop and runs real Metal software. What it does not do yet is listed under [Known limits](#known-limits).
>
> **Sorry for not sharing screenshots or videos yet.** My workstation is busy with other work right now, so I can't run the QEMU guest to capture them. They will follow. The numbers below come from my own validation runs.

**Author:** Ferran Duarri.

**How it was made:** by reverse engineering the interface that Apple's stock `AppleParavirtGPU.kext` expects: watching what the driver writes to the device's registers and rings in a running guest, dumping the descriptors and shaders it sends, and testing each hypothesis against the driver's behaviour. QEMU's `apple-gfx` device and [reims-vgpu](https://github.com/steelbrain/reims-vgpu) were public reading references. No Apple code is included in this repository.

**Tested on:** Intel Core i9-14900KF, NVIDIA GeForce RTX 5070 12 GB, Linux/KVM host, QEMU 11.1.2, macOS 26.5.2 guest. Other hardware has not been tested.

## Contents

- [What works](#what-works)
- [Known limits](#known-limits)
- [How it is different](#how-it-is-different)
- [How it works](#how-it-works)
- [Quick start](#quick-start)
- [Guest plugin](#guest-plugin)
- [Repository layout](#repository-layout)
- [Building](#building)
- [Running](#running)
- [Debugging knobs](#debugging-knobs)
- [Credits and legal](#credits-and-legal)

## What works

These results are from the test machine listed above, taken from the project's own progress log. They were measured with a **locally patched shader translator** that is not part of this release (see [Known limits](#known-limits)).

- **The stock `AppleParavirtGPU.kext` binds** and goes online. Nothing is installed in the guest for the device itself.
- **The desktop renders**: login screen, WindowServer, Safari with WebGL, Maps, the iOS Simulator, and the Godot 4.7.2 editor (through MoltenVK).
- **Metal test suite**: 66 of 66 pass on the persistent guest. A separate validation set scored 82 of 84 with a cold shader cache and 81 of 84 warm.
- **The long-standing WindowServer deadlock is solved.** The cause was an unanswered `GET_COMPUTE_INFO` request, which led to a SIGFPE inside the guest.
- **Shader path**: guest AIR goes through [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (run as a separate process) to SPIR-V. A set of rewrite passes then fixes what Vulkan cannot take as-is (16-bit I/O widening, BGRA8 storage images, constant-offset folding). Translated shaders are cached on disk, and Vulkan pipelines are cached too.
- **Vulkan executor** covering render, compute and blit work:
  - primitive restart, array and cube textures, BC1 to BC7, stencil, occlusion queries
  - indirect draws, more than 32 bindings through descriptor sets
  - multi-plane IOSurfaces and write-back to guest memory
  - LRU eviction when the host GPU runs out of memory
- **Scanout**: the present path is verified. A dma-buf path delivers frames to the display.
- **Dirty-page tracking** for guest memory is opt-in. A verification boot gave 23,451 skipped copies and 0 mismatches.
- **Measured cost**: about 7.5 µs per draw call, and 1,000 compute dispatches in 54 ms.

## Known limits

- **Metal heaps**: `makeHeap` returns nil. Fixing it needs a patch in the guest-side Lilu plugin.
- **Indirect command buffers**: the decoder and its unit test exist, but nothing executes them yet.
- **Tier-2 argument buffers**: guest IDs are pointers, which this does not handle yet.
- **The shader translator patches are not included.** My results used a modified metal2vulkan, and I no longer have that copy. With upstream metal2vulkan, expect some things to fail or look wrong that worked for me. The changes were: strip `!dbg` debug-location suffixes (Debug-built app shaders), ignore empty inline-asm barriers (ANGLE), lower `llvm.copysign` and private byte-struct allocas, and treat `[[instance_id]]` as including `baseInstance`. Upstream may have changed since; I have not tested it.
- **Translator gaps** even with those changes: `llvm.bitreverse` and some MPSGraph kernels.
- **Cold-start stalls** while shaders are translated for the first time.
- **About half of guest shutdowns** end in a guest kernel panic. An A/B test showed the device is not the cause, but I have not found what is.
- **Host VRAM pressure** can blank the guest screen.
- **The latest scanout hand-off changes** (`allow_fences` / `gl_block`) have not been re-validated since an interrupted build.
- **macOS 27** is the target but has not been verified. Only 26.5.2 is.
- **A guest-side Lilu plugin is required** (see [Guest plugin](#guest-plugin)). Its byte patterns are tied to macOS 26.5.2 (build 25F84); another build may need new patterns.
- **x86_64 macOS guests on Linux/KVM only.** No Apple Silicon host or arm64 guest path.

## How it is different

### Compared with reims-vgpu

[reims-vgpu](https://github.com/steelbrain/reims-vgpu) is the closest relative. It is also a QEMU device that emulates Apple's PVG so the stock kext binds. It covers more host and guest combinations than this project does (Linux/KVM x86_64 guests, plus Apple Silicon hosts with QEMU `vmapple` and either Metal or MoltenVK).

The differences:

| | gb-pvg | reims-vgpu |
|---|---|---|
| Implementation | C, compiled into QEMU as a device | Rust crates plus a thin C shim in a patched QEMU |
| Host and guest | Linux/KVM, x86_64 macOS guest | Linux/KVM x86_64, and Apple Silicon (HVF) arm64 |
| Host GPU API | Vulkan 1.3 | Vulkan, or Metal on Apple Silicon |
| Recommended guest | macOS 26 (Tahoe) | macOS 13 (Ventura) |
| Shader translation | external `metal2vulkan` process | metal2vulkan as a dependency |
| License | GPL-2.0-or-later | LGPL-3.0-or-later |

I started gb-pvg because I needed a device that worked on the current macOS, and reims did not boot Tahoe for me at the time. That may no longer be true, and I have not re-tested the latest reims. I also found the Rust codebase too large to take on and debug myself, so I wrote a smaller C device I could keep in my head.

gb-pvg does not copy reims. I used it as a reference for protocol facts and cross-checked my own findings against it. Where that taught me something, it is credited in [`protocol/gb_pvg_proto.md`](protocol/gb_pvg_proto.md): the `DEVICE_INFO` capability values, the task-slot addressing rule, the object-list handling, and the cause of the `GET_COMPUTE_INFO` deadlock. If reims fits your setup (especially on Apple Silicon or Ventura), use reims.

### Compared with nvidia-macos-driver

[nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver) solves a different problem, so the two are not alternatives. Per its README, it is a native driver for a **real NVIDIA card on bare-metal macOS** (Intel Macs and OpenCore PCs, macOS 15 Sequoia, Turing and newer cards). It loads NVIDIA's open GPU kernel modules as kexts, ships a Metal plugin, and translates shaders through NVK. It needs SIP and AMFI relaxed and kexts installed in macOS. By its own account, only one card (an RTX 5060) has been physically tested. Its source is under mixed terms, and parts are non-commercial only.

gb-pvg runs macOS **in a VM** and gives it a paravirtual GPU backed by the Linux host's Vulkan driver, so any GPU with a good Vulkan driver can be used. The guest's security settings stay as they are, apart from the guest-side plugin noted above. The two projects share one idea: translating Apple's AIR shaders to Vulkan. The nvidia-macos-driver README describes its translator as based on metal2vulkan, and gb-pvg calls metal2vulkan too. That is the only overlap I know of, and I have not read its source.

## How it works

```
 macOS guest                                 Linux host (QEMU process)
 ┌────────────────────┐  PCI BARs, rings   ┌──────────────────────────────────────┐
 │ Metal apps         │                    │ gb-pvg device                        │
 │ AppleParavirtGPU   │ ─────────────────► │  protocol/  header-only decoders     │
 │  (stock kext)      │   command stream   │  pass/exec  render-pass events       │
 └────────────────────┘                    │  Vulkan executor (host GPU)          │
                                           │  shader path ─► metal2vulkan (proc)  │
        framebuffer  ◄───────────────────  │  scanout (dma-buf / copy)            │
                                           └──────────────────────────────────────┘
```

1. The guest kext writes commands into rings the device exposes through two BARs (a GFX window and an IOSurface window).
2. `protocol/gb_pvg_decode.h` and `gb_pvg_res.h` decode the wire format and the resource descriptors. `gb_pvg_pass.h` groups commands into render-pass events.
3. `gb_pvg_exec.h` and the Vulkan executor replay those events on the host GPU. Guest memory is mapped or copied as needed, with optional dirty tracking.
4. Shaders arrive as AIR. They are translated by metal2vulkan, patched by `gb_pvg_spvfix.h`, validated, cached and turned into Vulkan pipelines.
5. Finished frames are handed to QEMU's display through the scanout path.

The wire format and everything learned about it is written up in [`protocol/gb_pvg_proto.md`](protocol/gb_pvg_proto.md). It is a long research log, so use its table of contents rather than reading it top to bottom.

## Quick start

You need a macOS guest that already boots on QEMU/KVM ([OSX-KVM](https://github.com/kholia/OSX-KVM) or [quickemu](https://github.com/quickemu-project/quickemu) create one). The wizard checks your host, builds QEMU with gb-pvg and the shader translator, and writes new launch files. It does not modify your existing VM files.

```bash
tools/gbpvg-wizard.sh --check       # only check the host
tools/gbpvg-wizard.sh               # interactive: build, then choose plain QEMU or quickemu
tools/gbpvg-wizard.sh --dry-run --yes --mode quickemu --conf ~/vms/macos-tahoe.conf   # preview the files
```

- **Plain QEMU** writes `run-macos-gbpvg.sh`. You give it your disk, OpenCore image and OVMF files. It reads the AppleSMC key from the `OSK` environment variable, because this repo does not ship it.
- **quickemu** writes `<name>-gbpvg.conf` next to your `.conf`, plus a `qemu-system-x86_64` wrapper in `~/.local/share/gbpvg/bin` so quickemu uses the patched QEMU. Start it with `quickemu --vm <name>-gbpvg.conf`.

The generated launch files are checked by `tests/wizard_test.sh`, but **neither has been booted as generated**. My own guest runs with the OSX-KVM based scripts they are modelled on. Please report what breaks.

The macOS screen is a second display next to the VGA one. In a GTK window, switch to the `gbpvg0` screen.

## Guest plugin

`guest/GbPvgMetalFix` is a [Lilu](https://github.com/acidanthera/Lilu) plugin. It makes the guest report the Mac2/Common3 GPU family and works around a few Metal behaviours. Build it inside the macOS guest, which needs Xcode:

```bash
cd GbPvgMetalFix                                   # a copy of guest/GbPvgMetalFix in the guest
git clone --depth 1 https://github.com/acidanthera/MacKernelSDK.git
git clone --depth 1 https://github.com/acidanthera/Lilu.git
cp -R MacKernelSDK Lilu/MacKernelSDK
(cd Lilu && xcodebuild -configuration Debug -project Lilu.xcodeproj -scheme Lilu SYMROOT="$PWD/build" CODE_SIGNING_ALLOWED=NO)
cp -R Lilu/build/Debug/Lilu.kext .
xcodebuild -configuration Release -project GbPvgMetalFix.xcodeproj SYMROOT="$PWD/build" CODE_SIGNING_ALLOWED=NO
```

Then, in your OpenCore image, with the guest powered off:

1. Copy `Lilu.kext` and `build/Release/GbPvgMetalFix.kext` into `EFI/OC/Kexts`.
2. Add both under `Kernel` → `Add` in `config.plist`, Lilu first.
3. Add `gbmfprofile=10001 gbmfnilenc=1 gbmfswizzleview=1` to `boot-args`.

Keep a copy of the OpenCore image before editing it: a bad kext can stop the guest from booting.

## Repository layout

| Path | What it holds |
|---|---|
| `protocol/` | The source of truth. Header-only wire-protocol decoders and helpers (`gb_pvg_*.h`), plus the protocol notes. The unit tests include these directly. |
| `qemu/` | The QEMU device (`hw_display_gb-pvg.c` and its `-vk`, `-shader`, `-scanout`, `-log` includes), copies of the protocol headers, and the build notes. |
| `tests/` | Unit tests and fuzzers for the decoders, handle tables, dirty tracking, pipeline cache and SPIR-V fix-ups. |
| `tools/` | A replay harness (`gbpvg-replay`), a descriptor decoder (`gbpvg-descdump`), the SPIR-V fix-up tool, host probes, and the scripts that wire the device into a QEMU tree. |
| `backend/` | `greenboost-vgpud`, the out-of-process Vulkan daemon used by the earlier **gb-vgpu** device, a simpler non-Apple paravirtual GPU that predates gb-pvg. |
| `guest/` | `GbPvgMetalFix`, the macOS Lilu plugin the guest needs, plus earlier probe code (a macOS probe and a Linux DRM experiment). |

After editing a header in `protocol/`, copy it over its `qemu/include_hw_display_*.h` twin. `make qemu-patch` installs everything into the QEMU tree.

## Building

**You need:** a Linux host with KVM, a GPU with a Vulkan 1.3 driver (the device picks a discrete GPU) that supports `VK_KHR_push_descriptor`, a C toolchain, Vulkan headers and loader (`pkg-config vulkan`), `python3`, `meson` and `ninja`, plus ASan/UBSan for the tests. For shader translation you also need a built [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (`cargo build --release --features serde`), `llvm-dis` (LLVM 21) and `spirv-val`.

```bash
make check                          # unit tests, fuzzers, ASan replay
tools/qemu-upgrade.sh 11.1.2        # fetch, verify, patch and build QEMU 11.1.2 beside any system QEMU
# or, against a source tree you already unpacked under qemu-src/:
make QEMU_VER=11.1.2 qemu-build
```

`make check` skips the steps that need local-only fixtures (see below) and says so.

**Compile flags.** Build with `-O3 -march=native -mtune=native`. **Never** use `-ffast-math` for QEMU: its softfloat and TCG code must stay bit-exact with the guest's IEEE-754 behaviour, and fast-math would silently corrupt emulated floating point. If a VM is running on the same host, restrict the build to cores the guest does not use (for example `taskset -c 16-31 make ...`) so it does not disturb the guest's vCPU threads.

**QEMU versions.** The Makefile defaults to Ubuntu's QEMU 10.2.1. I use 11.1.2 day to day, pinned to machine type `pc-q35-10.2`. The older `gb-vgpu` device still builds from the same tree. See [`qemu/README.md`](qemu/README.md) for the original recipe and workarounds.

**Local-only fixtures.** Some of my regression data is not published: raw descriptor captures from a guest, shaders translated from Apple's compiler output, and ~38 MB of guest MMIO traces. They live in `tests/data-local/` and `protocol/traces-local/`, which are gitignored. Without them, `make check` still runs everything that does not need them.

## Running

You need a macOS guest set up for QEMU/KVM first. [OSX-KVM](https://github.com/kholia/OSX-KVM) is the usual starting point. This repo ships no OpenCore configuration, disk images or Apple software.

If you prefer to set things up by hand instead of using the wizard:

1. Build QEMU with gb-pvg as above and add `-device gb-pvg` to the guest's command line. In my setup it has to come after the guest's NICs; I found that out empirically and have not root-caused it.
2. Boot with a GPU-capable setup: the guest's Lilu plugin is what makes the stock kext and Metal accept the device.
3. Read the device's log in `$GBPVG_LOG_DIR/gbpvg.log` (default `/tmp/gbpvg-runs/latest`).

This part is the least documented and the most setup-specific. If you get stuck, open an issue with your QEMU command line and the log.

## Debugging knobs

Everything is controlled by environment variables read by the QEMU process:

| Variable | Effect |
|---|---|
| `GBPVG_LOG` | Log filter, for example `display=debug,...`. Per-packet lines are TRACE level. |
| `GBPVG_LOG_DIR` | Where the log is written. |
| `GBPVG_EXEC=0` | Turn the Vulkan executor off (decode only). |
| `GBPVG_DESC_DUMP`, `GBPVG_SHADER_DUMP`, `GBPVG_PASS_DUMP` | Dump descriptors, shaders or render passes to a directory. |
| `GBPVG_DIRTY` | Dirty-page tracking mode (`verify` cross-checks it against full copies). |
| `GBPVG_M2V`, `GBPVG_LLVM_DIS`, `GBPVG_SPIRV_VAL` | Paths to metal2vulkan, `llvm-dis` and `spirv-val`. Defaults are looked up on `PATH`. |
| `GBPVG_CACHE` | Shader and pipeline cache directory. |

There are more (`grep -rh 'getenv("GBPVG_' qemu/`). To replay a captured session without a VM, use `tools/gbpvg-replay.c`.

## Credits and legal

- [reims-vgpu](https://github.com/steelbrain/reims-vgpu) and [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (steelbrain): another implementation of the same device idea, and the shader translator this project calls.
- [OSX-KVM](https://github.com/kholia/OSX-KVM): the macOS-on-KVM setup this was developed against.
- [quickemu](https://github.com/quickemu-project/quickemu): the second setup the wizard supports.
- [Lilu](https://github.com/acidanthera/Lilu) (acidanthera): the guest-side patching framework.
- QEMU's `apple-gfx` device, and the `libapplegfx-vulkan` project, both read as references while working out the protocol.

**License:** GPL-2.0-or-later for the project (see [`LICENSE`](LICENSE) for the GPL-2.0 text). The two original QEMU device files (`qemu/hw_display_gb-pvg.c` and `qemu/hw_display_gb-vgpu.c`) carry an MIT-style header, as is common for QEMU devices. It is compatible with the GPL, so the combined work is GPL-2.0-or-later. metal2vulkan is LGPL-3.0 and is run as a separate process, not linked.

`guest/GbPvgMetalFix` is based on the Lilu plugin template and keeps its BSD-3-Clause notice (`LICENSE.txt`, vit9696).

**No Apple software is included.** The repo contains no Apple binaries, firmware, disk images or serial numbers. The plugin holds a few short byte patterns it searches for in the guest's Metal code. It does contain reverse-engineering notes about a driver's behaviour, written for interoperability. macOS is Apple's software and is covered by its own license terms, including where it may be run. You are responsible for complying with them.

"Apple", "macOS" and "Metal" are trademarks of Apple Inc. This project is not affiliated with or endorsed by Apple.
