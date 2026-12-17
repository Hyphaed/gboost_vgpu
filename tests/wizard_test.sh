#!/usr/bin/env bash
# shellcheck disable=SC2016  # single quotes are deliberate: the text goes verbatim into generated scripts
# Dry-run both wizard modes and check that the generated files parse and attach gb-pvg. Builds and writes nothing.
set -euo pipefail
W="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/tools/gbpvg-wizard.sh"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT

bash -n "$W"
"$W" --dry-run --yes --mode qemu --disk d.qcow2 --opencore o.qcow2 --ovmf-code c.fd --ovmf-vars v.fd \
     --out "$T" > "$T/qemu.txt" 2>/dev/null
sed -n '/^----- /,/^Run it with/p' "$T/qemu.txt" | sed '1d;$d' | bash -n
grep -q -- '-device gb-pvg,id=gbpvg0' "$T/qemu.txt"

printf 'guest_os="macos"\ndisk_img="macos/disk.qcow2"\n' > "$T/vm.conf"
"$W" --dry-run --yes --mode quickemu --conf "$T/vm.conf" > "$T/qe.txt" 2>/dev/null
grep -q -- 'extra_args="${extra_args:-} -device gb-pvg,id=gbpvg0"' "$T/qe.txt"
test ! -e "$T/vm-gbpvg.conf"
echo "wizard test: OK"
