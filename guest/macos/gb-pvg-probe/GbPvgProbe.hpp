// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
//
// gb-pvg-probe - an OBSERVATIONAL Lilu plugin. It does not patch anything.
// Its only job is to hook IOService::probeCandidates() and log, for the one
// PCI nub matching gb-pvg's vendor:device pair (106b:eeee, see
// protocol/gb_pvg_proto.h), whether that call ever returns.
//
// Why probeCandidates() and not AppleParavirtGPUControl's own probe()/
// start(): those are virtual overrides with no guaranteed exported/
// resolvable symbol in a closed-source, kernelcache-baked kext.
// IOService::probeCandidates() is the base IOKit dispatcher that calls them
// polymorphically (xnu/iokit/Kernel/IOService.cpp:3853)
// - a real, exported, Apple-published symbol we can resolve regardless of
// what AppleParavirtGPU itself exports. See gb_pvg_proto.md's "First
// real-boot findings" for the debug-trap evidence this plugin exists to
// follow up on: a captured RIP that turned out to be generic XNU lock
// bookkeeping (hw_lock_byte_lock), not the actual comparison logic, plus
// three candidate stack return addresses this plugin's log timing might
// help correlate against.
//
// OPEN ITEM, unverified until run against a real boot: the exact Itanium-
// mangled symbol for IOService::probeCandidates(OSOrderedSet*) is computed
// by hand below (`_ZN9IOService15probeCandidatesEP12OSOrderedSet`) per
// standard Itanium C++ ABI mangling rules (same convention Clang/macOS
// uses). This has NOT been confirmed against a live kernel symbol table
// (`nm`/`jtool2` against a booted guest) - do that first, before trusting
// solveSymbol() to find it. If it's wrong, solveSymbol() fails loudly
// (logged), it does not silently hook the wrong address.

#pragma once

#include <Headers/kern_patcher.hpp>
#include <IOKit/IOService.h>

// Named GbPvgProbeLogic, not GbPvgProbe: Lilu's Headers/plugin_start.hpp
// auto-generates `class EXPORT PRODUCT_NAME : public IOService { ... }` from
// the PRODUCT_NAME macro (GbPvgProbe, set via -DPRODUCT_NAME on the command
// line) - that name is reserved by Lilu's own boilerplate. Discovered as a
// real redefinition error the first time this was actually compiled.
class GbPvgProbeLogic {
public:
	void init();

private:
	// Fires once com.apple.driver.AppleParavirtGPU is loaded/available -
	// the earliest point IOService::probeCandidates' symbol is guaranteed
	// resolvable in this kext's own namespace, matching Lilu's own
	// convention (see kern_api.hpp's onKextLoad callback signature).
	static void processKext(void *user, KernelPatcher &patcher, size_t index,
	                         mach_vm_address_t address, size_t size);

	// Trampoline target: wraps the real IOService::probeCandidates()
	// (void IOService::probeCandidates(OSOrderedSet*), confirmed against
	// xnu/iokit/Kernel/IOService.cpp:3852-3853 - NOT bool, an easy mistake
	// since so many IOKit methods return a status), filters to only log
	// for a provider whose PCI vendor:device matches gb-pvg's
	// (0x106b:0xeeee), then calls through to the original.
	static void wrapProbeCandidates(IOService *that, void *matches);

	static mach_vm_address_t orgProbeCandidates;
};

extern GbPvgProbeLogic gbPvgProbe;
