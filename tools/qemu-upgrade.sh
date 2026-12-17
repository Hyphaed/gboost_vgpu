#!/usr/bin/env bash
# Side-by-side QEMU upgrade for the gb-pvg device build. Never touches the system QEMU (the system QEMU keeps being used
# at /usr/bin/qemu-system-x86_64) and never switches the test VM: the new build lands in qemu-src/qemu-<ver>/build and is
# selected per run with PVG_QEMU_BIN=... until you decide it replaces the old one.
#
#   tools/qemu-upgrade.sh [VERSION] [STAGE...]      default VERSION 11.1.2; stages: fetch verify patch build smoke (default: all)
#   JOBS=6 tools/qemu-upgrade.sh 11.1.2 build       limit parallel compile jobs (default 6)
#   ALLOW_UNVERIFIED=1 ...                          continue when the tarball signature cannot be checked (key not imported)
#
# Verification: download.qemu.org publishes <tarball>.sig. Import the release signing key once, after checking its
# fingerprint on https://www.qemu.org/download/ (or the QEMU release announcement), e.g.:  gpg --keyserver hkps://keys.openpgp.org --recv-keys CEACC9E15534EBABB82D3FA03353C9CEF108B584  (Michael Roth, fingerprint printed on qemu.org/download)
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VER="${1:-11.1.2}"; shift || true
STAGES=("$@"); [[ ${#STAGES[@]} -eq 0 ]] && STAGES=(fetch verify patch build smoke)
JOBS="${JOBS:-6}"
DL="$HERE/qemu-src/downloads"
TARBALL="qemu-$VER.tar.xz"
SRC="$HERE/qemu-src/qemu-$VER"
BIN="$SRC/build/qemu-system-x86_64"

say() { printf '\n[qemu-upgrade] %s\n' "$*"; }
want() { local s; for s in "${STAGES[@]}"; do [[ "$s" == "$1" ]] && return 0; done; return 1; }

if pgrep -f '^[^ ]*qemu-system-x86_64 -(L|name macOS)' >/dev/null; then
  echo "A macOS QEMU is running. Building is safe for it, but wait: the build competes for RAM/CPU with the guest." >&2
  [[ "${FORCE:-}" == 1 ]] || exit 1
fi

if want fetch; then
  say "fetch $TARBALL"
  mkdir -p "$DL"
  for f in "$TARBALL" "$TARBALL.sig"; do
    [[ -s "$DL/$f" ]] || curl -fL --retry 3 -o "$DL/$f" "https://download.qemu.org/$f"
  done
  sha256sum "$DL/$TARBALL"
  if [[ ! -d "$SRC" ]]; then
    say "extract -> $SRC"
    tar -C "$HERE/qemu-src" -xf "$DL/$TARBALL"
  fi
fi

if want verify; then
  say "verify signature"
  if gpg --verify "$DL/$TARBALL.sig" "$DL/$TARBALL" 2>&1 | tee /tmp/qemu-upgrade-gpg.txt | grep -q "Good signature"; then
    echo "signature OK"
  else
    cat /tmp/qemu-upgrade-gpg.txt >&2
    echo "Signature NOT verified (usually: the release key is not in your keyring)." >&2
    [[ "${ALLOW_UNVERIFIED:-}" == 1 ]] || { echo "Import the key (see the header of this script) or re-run with ALLOW_UNVERIFIED=1." >&2; exit 1; }
    echo "continuing unverified (ALLOW_UNVERIFIED=1)"
  fi
fi

if want patch; then
  say "apply the device patches to $VER (0001 then 0002: 0002's context needs 0001 applied first)"
  if ! make -C "$HERE" QEMU_VER="$VER" qemu-patch; then
    echo "A patch hunk failed against $VER (Kconfig/meson.build context moved). The tree is disposable:" >&2
    echo "  rm -rf $SRC && tools/qemu-upgrade.sh $VER fetch   then port qemu/000*.patch by hand." >&2
    exit 1
  fi
fi

if want build; then
  say "configure + build with $JOBS jobs (nice 10); ~20-40 min cold"
  make -C "$HERE" QEMU_VER="$VER" QEMU_JOBS="$JOBS" qemu-build
fi

if want smoke; then
  say "smoke test $BIN"
  [[ -x "$BIN" ]] || { echo "no binary at $BIN" >&2; exit 1; }
  export LD_LIBRARY_PATH="$HOME/.miniforge3/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"   # libtinfow.so.6, same as Run-macOS-pvg.sh
  "$BIN" --version | head -1
  "$BIN" -device help 2>&1 | grep -q 'name "gb-pvg"' && echo "gb-pvg device present" || { echo "gb-pvg missing from -device help" >&2; exit 1; }
  "$BIN" -device gb-pvg,help 2>&1 | head -12
  cat <<MSG

Next: nothing is switched yet. To try the new build for one disposable run (the system QEMU is unaffected):
  PVG_QEMU_BIN=$BIN ALLOCATED_RAM=10240 ./Run_macOS_vgpu.sh
Compare with the old build using the same command without PVG_QEMU_BIN. The old build stays at
qemu-src/qemu-10.2.1+ds. After the Metal suite (./pvg-run.sh --login --metal --validate) passes on the new one, make it
the default by editing QEMU_BIN's default in Run-macOS-pvg.sh.
MSG
fi
