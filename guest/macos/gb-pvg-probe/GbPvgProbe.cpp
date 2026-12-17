// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
// gb-pvg-probe - see GbPvgProbe.hpp for scope and the open items this file
// depends on (unverified mangled symbol, in particular).

#include "GbPvgProbe.hpp"

#include <Headers/kern_api.hpp>
#include <IOKit/pci/IOPCIDevice.h>

GbPvgProbeLogic gbPvgProbe;
mach_vm_address_t GbPvgProbeLogic::orgProbeCandidates;

// gb-pvg's PCI identity (see protocol/gb_vgpu_proto.h... actually
// protocol/gb_pvg_proto.h: GPVG_PCI_VENDOR_ID/GPVG_PCI_DEVICE_ID). Not
// #included directly - that header is written for the QEMU device side
// (qemu/osdep.h-based types), not a kext build environment. The values
// themselves (0x106b Apple, 0xeeee) are the same interop fact either way,
// restated here rather than shared via a common header across two
// completely different build environments (host QEMU C vs guest kext C++).
static constexpr UInt16 kGbPvgVendorID = 0x106Bu;
static constexpr UInt16 kGbPvgDeviceID = 0xEEEEu;

// Bundle ID Lilu watches for. AppleParavirtGPUControl's own IOPCIMatch
// personality (captured via ioreg against a real boot, see
// gb_pvg_proto.md) shows CFBundleIdentifier =
// "com.apple.driver.AppleParavirtGPU" - that's the kext bundle, not the
// IOKit class name (AppleParavirtGPUControl is a class *within* it).
static const char *kTargetKextPath[] = {
	"/System/Library/Extensions/AppleParavirtGPU.kext/Contents/MacOS/AppleParavirtGPU"
};

static KernelPatcher::KextInfo kTargetKextInfo {
	"com.apple.driver.AppleParavirtGPU",
	kTargetKextPath,
	1,
	{true, false}, // Loaded=true, do not require it be unloadable/reloadable
	{},
	KernelPatcher::KextInfo::Unloaded
};

void GbPvgProbeLogic::init()
{
	LiluAPI::Error err = lilu.onKextLoad(&kTargetKextInfo, 1,
		[](void *user, KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
			static_cast<GbPvgProbeLogic *>(user)->processKext(user, patcher, index, address, size);
		}, this);

	if (err != LiluAPI::Error::NoError) {
		SYSLOG("gbpvgprobe", "onKextLoad failed, error %d", err);
	}
}

void GbPvgProbeLogic::processKext(void *user, KernelPatcher &patcher, size_t index,
                              mach_vm_address_t address, size_t size)
{
	if (index != kTargetKextInfo.loadIndex) {
		return;
	}

	DBGLOG("gbpvgprobe", "AppleParavirtGPU loaded at 0x%llx size 0x%zx - hooking probeCandidates", address, size);

	// OPEN ITEM: this exact mangled string is a hand-computed hypothesis,
	// not yet confirmed against a live symbol table - see GbPvgProbe.hpp's
	// file comment. solveSymbol() logs and returns 0 if it's wrong; it
	// does not hook a wrong address silently.
	mach_vm_address_t probeCandidatesAddr = patcher.solveSymbol(
		KernelPatcher::KernelID, "_ZN9IOService15probeCandidatesEP12OSOrderedSet");

	if (patcher.getError() != KernelPatcher::Error::NoError) {
		SYSLOG("gbpvgprobe", "solveSymbol(IOService::probeCandidates) failed - mangled name hypothesis is wrong, "
		                      "confirm via nm/jtool2 against a live kernel and fix GbPvgProbe.cpp");
		patcher.clearError();
		return;
	}

	orgProbeCandidates = patcher.routeFunction(
		probeCandidatesAddr, reinterpret_cast<mach_vm_address_t>(wrapProbeCandidates), true);

	if (patcher.getError() != KernelPatcher::Error::NoError || !orgProbeCandidates) {
		SYSLOG("gbpvgprobe", "routeFunction(IOService::probeCandidates) failed");
		patcher.clearError();
		return;
	}

	DBGLOG("gbpvgprobe", "IOService::probeCandidates hooked at 0x%llx, orig saved at 0x%llx",
	       probeCandidatesAddr, orgProbeCandidates);
}

void GbPvgProbeLogic::wrapProbeCandidates(IOService *that, void *matches)
{
	// Filter: only log for the provider that is genuinely gb-pvg's own
	// PCI nub. probeCandidates() is called for every device match attempt
	// system-wide - without this filter the log would be unusable noise.
	// A plain, non-crashing dynamic cast: if `that` isn't an IOPCIDevice
	// at all, OSDynamicCast returns NULL and we skip straight to the
	// original call.
	auto *pciDevice = OSDynamicCast(IOPCIDevice, that);
	bool isOurDevice = false;

	if (pciDevice) {
		UInt32 vendorDevice = pciDevice->configRead32(kIOPCIConfigVendorID);
		UInt16 vendor = vendorDevice & 0xFFFFu;
		UInt16 device = (vendorDevice >> 16) & 0xFFFFu;
		isOurDevice = (vendor == kGbPvgVendorID && device == kGbPvgDeviceID);
	}

	if (isOurDevice) {
		DBGLOG("gbpvgprobe", "probeCandidates() ENTER for gb-pvg's nub (this=%p)", that);
	}

	FunctionCast(wrapProbeCandidates, GbPvgProbeLogic::orgProbeCandidates)(that, matches);

	if (isOurDevice) {
		// Reaching this line at all is the actual finding: it means
		// probeCandidates() RETURNED for our nub, i.e. every candidate
		// driver's probe()/start() attempt (including
		// AppleParavirtGPUControl's) completed one way or another rather
		// than hanging inside the polymorphic dispatch. If this log line
		// never appears, the hang is confirmed to be inside probe()/
		// start() itself, consistent with the debug-trap evidence
		// already gathered (gb_pvg_proto.md).
		DBGLOG("gbpvgprobe", "probeCandidates() RETURNED for gb-pvg's nub (this=%p)", that);
	}
}
