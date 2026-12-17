// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Ferran Duarri. GPL v2 or later - see LICENSE for the full text.
// gb-pvg-probe - Lilu plugin entry point. PRODUCT_NAME is provided by the
// build system (-DPRODUCT_NAME=GbPvgProbe, see the Makefile), which is
// what Headers/plugin_start.hpp's ADDPR()/PRODUCT_NAME-class boilerplate
// expands against - see that header for exactly what it generates.

#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>

#include "GbPvgProbe.hpp"

// Purely observational: no boot-arg gating needed while diagnosing (see
// GbPvgProbe.hpp). Add disable/debug boot-args here once this moves past
// the first observational run, matching Lilu convention
// (e.g. "-gbpvgprobeoff" / "-gbpvgprobedbg").
static const char *bootargOff[] {};
static const char *bootargDebug[] { "-gbpvgprobedbg" };
static const char *bootargBeta[] {};

PluginConfiguration ADDPR(config) {
	xStringify(PRODUCT_NAME),
	parseModuleVersion("1.0.0"),
	LiluAPI::AllowNormal,
	bootargOff,
	0,  // arrsize() can't take a zero-length array (invalid template deduction)
	bootargDebug,
	arrsize(bootargDebug),
	bootargBeta,
	0,  // same as bootargOff
	BigSur,                     // conservative floor; AppleParavirtGPU predates this project's Tahoe target
	Tahoe,                      // KernelVersion is a plain enum (not enum class) - bare names, not
	                            // KernelVersion::Tahoe. Confirmed present in this Lilu checkout
	                            // (Headers/kern_util.hpp) as of this project's target macOS 26.
	[]() {
		gbPvgProbe.init();
	}
};
