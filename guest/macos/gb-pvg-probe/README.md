# gb-pvg-probe — observational Lilu plugin

Original source for a Lilu plugin that hooks `IOService::probeCandidates()`, filtered to gb-pvg's own
PCI nub (vendor:device `0x106b:0xeeee`), to determine whether `AppleParavirtGPUControl`'s probe/start
sequence ever returns. See `GbPvgProbe.hpp`'s file comment for the full rationale and the debug-trap
evidence (`gb_pvg_proto.md`'s "First real-boot findings") this exists to follow up on.

**Status: source written and reviewed against real Apple/Lilu headers, NOT YET BUILT OR RUN.** This
needs a live guest boot to build and test — see Open items below before trusting any of it.

## Files

- `GbPvgProbe.hpp`/`.cpp` — the plugin logic (kext-load hook, `probeCandidates` wrap, PCI-identity filter)
- `Plugin.cpp` — Lilu's required `PluginConfiguration` entry point
- `Info.plist` — kext bundle manifest, `OSBundleLibraries` schema matches Lilu's own documented
  convention (cross-checked against NootRX's `Info.plist`, a real working plugin)

## Open items — confirm before trusting the build

1. **The mangled symbol is a hand-computed hypothesis.** `_ZN9IOService15probeCandidatesEP12OSOrderedSet`
   for `void IOService::probeCandidates(OSOrderedSet*)` follows standard Itanium C++ ABI mangling, but
   has not been confirmed against a live kernel symbol table. Once booted:
   ```
   nm /System/Library/Kernels/kernel | grep probeCandidates
   ```
   (or the equivalent kernelcache path if `/System/Library/Kernels/kernel` isn't present standalone on
   this system - check `/System/Library/KernelCollections/` per the paths seen during a real boot:
   `SystemKernelExtensions.kc`, `AuxiliaryKernelExtensions.kc`). If the demangled symbol doesn't match,
   fix the string literal in `GbPvgProbe.cpp` — `solveSymbol()` fails loudly (logged) rather than
   silently hooking the wrong address, so a wrong guess here is safe, just useless until corrected.
2. **RESOLVED 2026-07-31**: `as.vit9696.Lilu` version confirmed as `1.7.3` (real built Lilu.kext's
   `CFBundleVersion`, via `xcodebuild -project Lilu.xcodeproj -target Lilu -configuration Release`
   against the real `Lilu.xcodeproj` this repo ships — no hand-authored project file needed for Lilu
   itself). `Info.plist` updated.
3. **No Xcode project file exists yet.** Unlike the QEMU-side work in this repo (plain Makefiles), a
   Lilu plugin's kext-specific build settings (`KERNEL_EXTENSION_HEADER_SEARCH_PATHS`,
   `KERNEL_FRAMEWORK_HEADERS`, `-mkernel -fapple-kext` and friends) are Xcode build-system internals
   that are risky to hand-roll in a plain Makefile without a live system to verify against - a subtly
   wrong flag set fails at link time in ways that are hard to diagnose blind. **Recommended path**:
   in-guest, duplicate a copy of a real working Lilu-plugin `.xcodeproj` (e.g.
   NootRX's `.xcodeproj` structure, or Lilu's own example if one exists) and swap in
   these source files, rather than authoring a `.pbxproj` from scratch. Required settings, confirmed
   against a real working plugin project (`NootRX.xcodeproj`), to carry over:
   - `HEADER_SEARCH_PATHS`: `$(PROJECT_DIR)/Lilu/Lilu` and `$(PROJECT_DIR)/MacKernelSDK/Headers`
   - `KERNEL_EXTENSION_HEADER_SEARCH_PATHS` / `KERNEL_FRAMEWORK_HEADERS`: `$(PROJECT_DIR)/MacKernelSDK/Headers`
   - `LIBRARY_SEARCH_PATHS`: `$(PROJECT_DIR)/MacKernelSDK/Library/x86_64`
   - `OTHER_LDFLAGS = -static`
   - Preprocessor: `PRODUCT_NAME=GbPvgProbe` (bare token, not a string — `plugin_start.hpp`'s macros
     concatenate it)
   - `INFOPLIST_FILE`: this directory's `Info.plist`
   - `PRODUCT_BUNDLE_IDENTIFIER`: `com.greenboost.gb-pvg-probe`
4. **RESOLVED 2026-07-31**: confirmed via SSH into a live `Run-macOS-pvg.sh` boot (uses the same
   guest OS content as the main guest image, just under `snapshot=on`) —
   `xcode-select -p` returns `/Applications/Xcode.app/Contents/Developer` (full Xcode, not bare CLT),
   `xcodebuild -version` reports `Xcode 26.6, Build version 17F113`. Real, full Xcode is present and
   correctly selected; item 3's in-guest `.xcodeproj` work is unblocked whenever it's picked up.

## Build/inject/test loop, once the above is resolved

1. Build the plugin `.kext` (and `Lilu.kext` itself, from a checkout of acidanthera/Lilu,
   if not already built).
2. Inject both via OpenCore `Kernel > Add`: an EFI-partition injection step (as in an OSX-KVM
   setup) works for this; a kext goes into `OpenCore.qcow2`'s `EFI/OC/Kexts/` alongside a `config.plist` entry, not just `EFI/OC/`.
3. Boot `Run-macOS-pvg.sh`, watch for `gbpvgprobe`-tagged log lines (Lilu plugins log via
   `DBGLOG`/`SYSLOG`, visible through the same `-d guest_errors,unimp -D` QEMU log this project's
   `gb-pvg` device already uses, PLUS the guest's own unified log / `-v` verbose boot console output —
   check both).
4. **The actual result to look for**: does `"probeCandidates() RETURNED for gb-pvg's nub"` ever appear?
   If yes, the hang is downstream of `probeCandidates()` (a different, currently unknown location). If
   no, it confirms the hang is inside the polymorphic `probe()`/`start()` dispatch itself, exactly where
   the debug-trap evidence already points.
