#!/usr/bin/env bash
# shellcheck disable=SC2016  # single quotes are deliberate: the text goes verbatim into generated scripts
# gbpvg-wizard: check the host, build what gb-pvg needs, and set up a macOS VM that uses it,
# either with plain QEMU or with quickemu. It never edits an existing VM file: it writes new ones.
#
#   tools/gbpvg-wizard.sh                      interactive
#   tools/gbpvg-wizard.sh --check              host checks only
#   tools/gbpvg-wizard.sh --mode qemu     --disk mac.qcow2 --opencore OpenCore.qcow2 \
#       --ovmf-code OVMF_CODE_4M.fd --ovmf-vars OVMF_VARS.fd [--ram 12288] [--cores 8] [--out DIR]
#   tools/gbpvg-wizard.sh --mode quickemu --conf ~/vms/macos-tahoe.conf
#
# Other options: --skip-build, --dry-run (print the files it would write, change nothing), --yes.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
QEMU_VER="${QEMU_VER:-11.1.2}"
QEMU_BIN="${QEMU_BIN:-$REPO/qemu-src/qemu-$QEMU_VER/build/qemu-system-x86_64}"
DATA="${XDG_DATA_HOME:-$HOME/.local/share}/gbpvg"
M2V_DIR="${M2V_DIR:-$DATA/metal2vulkan}"
M2V="${GBPVG_M2V:-$M2V_DIR/target/release/metal2vulkan}"
DEVICE="gb-pvg,id=gbpvg0"

MODE="" DISK="" OPENCORE="" OVMF_CODE="" OVMF_VARS="" CONF="" OUT="$PWD" RAM=12288 CORES=8
CHECK=0 SKIP_BUILD=0 DRY=0 YES=0

say()  { printf '\n==> %s\n' "$*"; }
warn() { printf 'WARNING: %s\n' "$*" >&2; }
die()  { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
usage() { sed -n '2,13p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; }

while (( $# )); do
  case "$1" in
    --mode|--disk|--opencore|--ovmf-code|--ovmf-vars|--conf|--out|--ram|--cores)
      [[ $# -ge 2 ]] || die "$1 needs a value"
      var="${1#--}"; var="${var^^}"; printf -v "${var//-/_}" '%s' "$2"; shift 2 ;;
    --check) CHECK=1; shift ;;
    --skip-build) SKIP_BUILD=1; shift ;;
    --dry-run) DRY=1; SKIP_BUILD=1; shift ;;
    --yes) YES=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown option $1 (see --help)" ;;
  esac
done

confirm() {
  (( YES )) && return 0
  local a; read -rp "$1 [y/N] " a; [[ "$a" == [yY]* ]]
}
ask() { # VARNAME prompt
  [[ -n "${!1}" ]] && return 0
  (( YES || DRY )) && die "missing option for $1"
  local a; read -erp "$2: " a
  printf -v "$1" '%s' "${a/#\~/$HOME}"
}

preflight() {
  local missing=() c p
  say "Host checks"
  [[ "$(uname -m)" == x86_64 ]] || die "only x86_64 Linux hosts are supported"
  [[ -r /dev/kvm && -w /dev/kvm ]] || warn "/dev/kvm is not usable by this user (add yourself to the 'kvm' group)"
  for c in gcc make git python3 meson ninja pkg-config cargo curl gpg spirv-val; do
    command -v "$c" >/dev/null || missing+=("$c")
  done
  [[ -x "${GBPVG_LLVM_DIS:-/usr/lib/llvm-21/bin/llvm-dis}" ]] || missing+=("llvm-dis-21")
  if command -v pkg-config >/dev/null; then
    for p in glib-2.0 pixman-1 vulkan gtk+-3.0 slirp; do
      pkg-config --exists "$p" || missing+=("$p")
    done
  fi
  if command -v vulkaninfo >/dev/null; then
    vulkaninfo --summary 2>/dev/null | grep -E 'deviceName|driverName|apiVersion' || warn "no Vulkan device found"
  else
    warn "vulkaninfo not installed: the GPU could not be checked"
  fi
  echo "RAM available: $(( $(awk '/MemAvailable/{print $2}' /proc/meminfo) / 1048576 )) GiB"
  if (( ${#missing[@]} )); then
    warn "missing: ${missing[*]}"
    echo "Debian/Ubuntu: sudo apt install build-essential git python3 meson ninja-build pkg-config cargo curl gpg" \
         "spirv-tools llvm-21 libglib2.0-dev libpixman-1-dev libvulkan-dev libgtk-3-dev libslirp-dev vulkan-tools"
    return 1
  fi
  echo "All build dependencies found."
}

build() {
  say "QEMU $QEMU_VER with the gb-pvg device"
  if [[ -x "$QEMU_BIN" ]]; then
    echo "already built: $QEMU_BIN"
  elif confirm "Download and build QEMU $QEMU_VER now (20 to 40 minutes)?"; then
    "$REPO/tools/qemu-upgrade.sh" "$QEMU_VER"
  else
    die "QEMU is required"
  fi
  "$QEMU_BIN" --version >/dev/null || die "the QEMU binary does not start; if a library is missing, a conda or other private \
toolchain may have been on PATH when it was built (see 'ldd $QEMU_BIN')"
  say "Shader translator (metal2vulkan, LGPL-3.0, built separately)"
  if [[ -x "$M2V" ]]; then
    echo "already built: $M2V"
  elif confirm "Clone and build metal2vulkan into $M2V_DIR?"; then
    [[ -d "$M2V_DIR/.git" ]] || git clone https://github.com/steelbrain/metal2vulkan "$M2V_DIR"
    (cd "$M2V_DIR" && RUSTFLAGS="-C target-cpu=native" cargo build --release --features serde)
  else
    die "the translator is required: without it shaders fail and the guest screen is missing content"
  fi
}

emit() { # path, content on stdin
  if (( DRY )); then
    printf -- '----- %s -----\n' "$1"; cat
  else
    [[ -e "$1" ]] && ! confirm "$1 exists, overwrite?" && die "kept $1"
    mkdir -p "$(dirname "$1")"; cat > "$1"; chmod +x "$1"; echo "wrote $1"
  fi
}

gen_qemu() {
  ask DISK "macOS disk image (qcow2)"
  ask OPENCORE "OpenCore boot image (qcow2)"
  ask OVMF_CODE "OVMF code file"
  ask OVMF_VARS "OVMF variables file (this VM writes to it)"
  local f
  for f in DISK OPENCORE OVMF_CODE OVMF_VARS; do
    (( DRY )) || [[ -f "${!f}" ]] || die "$f: no such file: ${!f}"
    printf -v "$f" '%s' "$(realpath -m "${!f}")"
  done
  [[ "$RAM" =~ ^[0-9]+$ && "$CORES" =~ ^[0-9]+$ ]] || die "--ram (MiB) and --cores must be numbers"
  local build_dir; build_dir="$(dirname "$QEMU_BIN")"
  {
    echo '#!/usr/bin/env bash'
    echo '# Generated by gbpvg-wizard. Boots macOS with the gb-pvg virtual GPU.'
    echo 'set -euo pipefail'
    # shellcheck disable=SC2016
    echo ': "${OSK:?set OSK to the 64-character AppleSMC key (the OSX-KVM project documents it)}"'
    printf 'export GBPVG_M2V=%q\n' "$M2V"
    # shellcheck disable=SC2016
    echo 'export GBPVG_LOG="${GBPVG_LOG:-*=info}"'
    printf 'QEMU=%q\n' "$QEMU_BIN"
    printf 'exec "$QEMU" -L /usr/share/qemu -L /usr/share/seabios -L %q \\\n' "$build_dir/pc-bios/optionrom"
    cat <<'EOF'
  -name macOS-gbpvg -enable-kvm \
  -machine pc-q35-10.2,hpet=off \
  -cpu Skylake-Client,-hle,-rtm,kvm=off,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,+ssse3,+sse4.2,+popcnt,+avx,+avx2,+aes,+xsave,+xsaveopt \
EOF
    printf '  -m %s -smp %s,sockets=1,cores=%s,threads=1 \\\n' "$RAM" "$CORES" "$CORES"
    printf '  -drive if=pflash,format=raw,readonly=on,file=%q \\\n' "$OVMF_CODE"
    printf '  -drive if=pflash,format=raw,file=%q \\\n' "$OVMF_VARS"
    # shellcheck disable=SC2016
    cat <<'EOF'
  -device isa-applesmc,osk="$OSK" -smbios type=2 \
  -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 -device usb-tablet,bus=xhci.0 \
  -device ich9-ahci,id=sata \
EOF
    printf '  -drive id=OpenCoreBoot,if=none,format=qcow2,file=%q -device ide-hd,bus=sata.2,drive=OpenCoreBoot \\\n' "$OPENCORE"
    printf '  -drive id=MacHDD,if=none,format=qcow2,file=%q -device virtio-blk-pci,drive=MacHDD \\\n' "$DISK"
    cat <<EOF
  -netdev user,id=net0,hostfwd=tcp:127.0.0.1:2222-:22 -device vmxnet3,netdev=net0,id=nic0 \\
  -device vmware-svga,vgamem_mb=128 \\
  -device $DEVICE \\
  -display gtk,show-tabs=on,show-cursor=on
EOF
  } | emit "$OUT/run-macos-gbpvg.sh"
  echo "Run it with: OSK=... $OUT/run-macos-gbpvg.sh   (the macOS screen is the window tab named gbpvg0)"
}

gen_quickemu() {
  command -v quickemu >/dev/null || warn "quickemu is not on PATH (https://github.com/quickemu-project/quickemu)"
  ask CONF "quickemu macOS .conf (create one with: quickget macos tahoe)"
  [[ -f "$CONF" ]] || die "no such file: $CONF"
  grep -qE '^[[:space:]]*guest_os="?macos' "$CONF" || die "$CONF is not a macOS VM"
  CONF="$(realpath "$CONF")"
  local new="${CONF%.conf}-gbpvg.conf" bin="$DATA/bin"
  {
    echo '#!/usr/bin/env bash'
    printf '# Generated by gbpvg-wizard. exec so that quickemu sees the real exit status.\n'
    printf 'exec %q -L /usr/share/qemu -L /usr/share/seabios -L %q "$@"\n' \
           "$QEMU_BIN" "$(dirname "$QEMU_BIN")/pc-bios/optionrom"
  } | emit "$bin/qemu-system-x86_64"
  {
    cat "$CONF"
    printf '\n# --- gb-pvg (added by gbpvg-wizard) ---\n'
    # quickemu sources this file before it looks up qemu-system-x86_64 on PATH.
    printf 'PATH=%q:"$PATH"\n' "$bin"
    printf 'export GBPVG_M2V=%q\n' "$M2V"
    printf 'display="gtk"\n'
    printf 'extra_args="${extra_args:-} -device %s"\n' "$DEVICE"
  } | emit "$new"
  echo "Run it with: quickemu --vm $new   (in the window's View menu pick the gbpvg0 screen)"
}

if ! preflight; then
  (( CHECK )) && exit 1
  (( DRY )) || confirm "Continue anyway?" || exit 1
fi
(( CHECK )) && exit 0
(( SKIP_BUILD )) || build

if [[ -z "$MODE" ]]; then
  (( YES || DRY )) && die "--mode qemu|quickemu is required"
  read -rp "Set up for (1) plain QEMU or (2) quickemu? [1/2] " a
  [[ "$a" == 2 ]] && MODE=quickemu || MODE=qemu
fi
case "$MODE" in
  qemu) gen_qemu ;;
  quickemu) gen_quickemu ;;
  *) die "--mode must be qemu or quickemu" ;;
esac

say "Guest step"
echo "macOS also needs the Lilu plugin in guest/GbPvgMetalFix (see README, 'Guest plugin')."
