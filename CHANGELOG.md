# Changelog

All notable changes to this project are listed here. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [0.1.0] - 2026-12-17

First stable release. Author: Ferran Duarri. Built by reverse engineering the interface the stock `AppleParavirtGPU.kext` expects. Tested on an Intel i9-14900KF with an NVIDIA RTX 5070 12 GB, QEMU 11.1.2, macOS 26.5.2 guest.

### Added

- `gb-pvg` QEMU device that the stock macOS paravirtual GPU driver binds to.
- Vulkan executor for render, compute and blit work, with disk caches for shaders and pipelines.
- Shader path from Apple AIR to SPIR-V through metal2vulkan, with SPIR-V rewrite passes.
- Scanout path (copy and dma-buf) and opt-in dirty-page tracking.
- `GbPvgMetalFix` Lilu plugin source for the guest.
- Setup wizard for plain QEMU and quickemu (`tools/gbpvg-wizard.sh`).
- Unit tests, fuzzers, a replay harness and a descriptor decoder.

### Fixed

Problems solved during development, before this first release:

- WindowServer deadlock caused by an unanswered `GET_COMPUTE_INFO` request.
- Lock-screen clock artifacts: indexed strips were drawn without primitive restart.
- Integer textures bound to integer shaders fell back to a dummy texture.
- A missing or broken shader translator no longer marks shaders as permanently failed: they are retried with a growing delay.

### Known issues

- Metal heaps, indirect command buffers and tier-2 argument buffers do not work.
- The shader translator patches used for the published results are not included.
- About half of guest shutdowns end in a guest kernel panic or hang.
- The newest scanout hand-off changes have not been re-validated.
- The launch files written by the wizard have not been booted as generated.

[0.1.0]: https://github.com/Hyphaed/gboost_vgpu/releases/tag/v0.1.0
