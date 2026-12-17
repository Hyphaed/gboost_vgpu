#!/usr/bin/env python3
"""Idempotently wire the gb-pvg device into a QEMU source tree (Kconfig + meson.build). Replaces applying
qemu/0002-hw-display-add-gb-pvg.patch, whose meson.build hunk is stale against any tree where 0001 was applied
separately and whose Kconfig context drifts between QEMU releases. Usage: qemu-wire-pvg.py <qemu-src-dir>"""
import sys, pathlib

root = pathlib.Path(sys.argv[1])
kc = root / "hw/display/Kconfig"
mb = root / "hw/display/meson.build"

KCONFIG = """
config GB_PVG
    bool
    default y if PCI_DEVICES && PC_PCI
    depends on PCI && MSI_NONBROKEN
"""
MESON = """
# gb-pvg: real Vulkan rendering linked directly into the QEMU process. `required: true` so a missing Vulkan dev package
# fails at meson-configure time instead of producing a binary that silently lacks the device. Plain system_ss.add():
# this build has modules disabled.
gbpvg_vulkan = dependency('vulkan', required: true)
system_ss.add(when: 'CONFIG_GB_PVG', if_true: [files('gb-pvg.c'), gbpvg_vulkan])
"""

k = kc.read_text()
if "config GB_PVG" not in k:
    if "config GB_VGPU" not in k:
        sys.exit("Kconfig has no GB_VGPU block: apply 0001 first")
    kc.write_text(k.rstrip("\n") + "\n" + KCONFIG)
m = mb.read_text()
if "CONFIG_GB_PVG" not in m:
    anchor = "system_ss.add(when: 'CONFIG_GB_VGPU', if_true: files('gb-vgpu.c'))\n"
    if anchor not in m:
        sys.exit("meson.build has no GB_VGPU line: apply 0001 first")
    mb.write_text(m.replace(anchor, anchor + MESON, 1))
print("gb-pvg wired into", root)
