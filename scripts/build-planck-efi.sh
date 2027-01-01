#!/usr/bin/env bash
# Build the two open-source UEFI loaders used by the planck USB-C SSD image:
#   EFI/BOOT/BOOTAA64.EFI             <- UniXNU.efi
#   EFI/UniXNU/Drivers/DarwinBoot.efi
#
# The source trees are checked out by the caller (or by macos-efi.yml) at the
# commits below.  This avoids silently building a moving upstream branch.
set -euo pipefail

UNIXNU_COMMIT=7b1237932be1c66c85b39ddb702e1473deb1cc3b
DARWINBOOT_COMMIT=59fcf5d493a579d1a8a81b758a06686ff23f3910
EDK2_COMMIT=cfb93724a06ff86ff5ba971413368a7809ee42a5

usage() {
  cat >&2 <<'EOF'
Usage: build-planck-efi.sh --unixnu-src DIR --edk2 DIR --out DIR [--target DEBUG|RELEASE]

The UniXNU tree must also contain drivers/DarwinBoot at the pinned DarwinBoot
commit.  CLANG_BIN may point at a directory containing clang, lld-link,
llvm-lib and llvm-rc.  Otherwise the script assembles that directory from
Homebrew (macOS) or PATH (Linux).  JOBS defaults to the host CPU count.
EOF
  exit "${1:-2}"
}

UNIXNU_SRC=
EDK2=
OUT=
TARGET=DEBUG
while [ "$#" -gt 0 ]; do
  case "$1" in
    --unixnu-src) UNIXNU_SRC=${2:-}; shift 2 ;;
    --edk2) EDK2=${2:-}; shift 2 ;;
    --out) OUT=${2:-}; shift 2 ;;
    --target) TARGET=${2:-}; shift 2 ;;
    -h|--help) usage 0 ;;
    *) echo "error: unknown argument: $1" >&2; usage ;;
  esac
done

[ -n "$UNIXNU_SRC" ] || usage
[ -n "$EDK2" ] || usage
[ -n "$OUT" ] || usage
case "$TARGET" in DEBUG|RELEASE) ;; *) echo "error: --target must be DEBUG or RELEASE" >&2; exit 2 ;; esac

UNIXNU_SRC=$(cd "$UNIXNU_SRC" && pwd)
EDK2=$(cd "$EDK2" && pwd)
DARWINBOOT_SRC="$UNIXNU_SRC/drivers/DarwinBoot"

check_commit() {
  local directory=$1 expected=$2 label=$3 actual
  actual=$(git -C "$directory" rev-parse HEAD 2>/dev/null) || {
    echo "error: $label is not a git checkout: $directory" >&2
    exit 1
  }
  if [ "$actual" != "$expected" ]; then
    echo "error: $label commit is $actual, expected $expected" >&2
    exit 1
  fi
}

check_commit "$UNIXNU_SRC" "$UNIXNU_COMMIT" "UniXNU"
check_commit "$DARWINBOOT_SRC" "$DARWINBOOT_COMMIT" "DarwinBoot"
check_commit "$EDK2" "$EDK2_COMMIT" "Mu_Basecore"

for required in \
  "$EDK2/MdePkg/Library/BaseFdtLib/libfdt/libfdt/fdt.c" \
  "$EDK2/MdePkg/Library/MipiSysTLib/mipisyst/library/include" \
  "$EDK2/BaseTools/Source/C/BrotliCompress/brotli"; do
  [ -e "$required" ] || {
    echo "error: Mu_Basecore submodule is missing: $required" >&2
    exit 1
  }
done

if [ -n "${JOBS:-}" ]; then
  jobs=$JOBS
elif command -v getconf >/dev/null 2>&1; then
  jobs=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
else
  jobs=$(sysctl -n hw.ncpu 2>/dev/null || echo 2)
fi

if [ -e "$OUT" ] && [ -n "$(ls -A "$OUT" 2>/dev/null)" ]; then
  echo "error: output directory must be absent or empty: $OUT" >&2
  exit 1
fi

work=$(mktemp -d "${TMPDIR:-/tmp}/planck-efi.XXXXXX")
trap 'rm -rf "$work"' EXIT

if [ -z "${CLANG_BIN:-}" ]; then
  toolchain="$work/toolchain"
  mkdir -p "$toolchain"
  if [ "$(uname -s)" = Darwin ] && command -v brew >/dev/null 2>&1; then
    llvm_prefix=$(brew --prefix llvm 2>/dev/null) || {
      echo "error: Homebrew llvm is required: brew install llvm lld" >&2
      exit 1
    }
    lld_prefix=$(brew --prefix lld 2>/dev/null) || {
      echo "error: Homebrew lld is required: brew install llvm lld" >&2
      exit 1
    }
    for tool in clang llvm-lib llvm-rc; do
      source_tool="$llvm_prefix/bin/$tool"
      [ -x "$source_tool" ] || {
        echo "error: $source_tool not found; reinstall Homebrew llvm" >&2
        exit 1
      }
      ln -s "$source_tool" "$toolchain/$tool"
    done
    source_tool="$lld_prefix/bin/lld-link"
    [ -x "$source_tool" ] || {
      echo "error: $source_tool not found; reinstall Homebrew lld" >&2
      exit 1
    }
    ln -s "$source_tool" "$toolchain/lld-link"
  else
    for tool in clang lld-link llvm-lib llvm-rc; do
      source_tool=$(command -v "$tool" || true)
      [ -n "$source_tool" ] || {
        echo "error: $tool not found; set CLANG_BIN or install the LLVM tools" >&2
        exit 1
      }
      ln -s "$source_tool" "$toolchain/$tool"
    done
  fi
  CLANG_BIN="$toolchain/"
fi
CLANG_BIN=${CLANG_BIN%/}/
for tool in clang lld-link llvm-lib llvm-rc; do
  [ -x "$CLANG_BIN$tool" ] || {
    echo "error: $tool not found in CLANG_BIN=$CLANG_BIN" >&2
    exit 1
  }
done

env \
  UNIXNU_EDK2="$EDK2" \
  UNIXNU_BUILD_DIR="$work/package" \
  CLANG_BIN="$CLANG_BIN" \
  JOBS="$jobs" \
  bash "$UNIXNU_SRC/package/build.sh" -b "$TARGET" -t CLANGPDB

env \
  UNIXNU_EDK2="$EDK2" \
  CONF_PATH="$work/package/Build/Conf" \
  CLANG_BIN="$CLANG_BIN" \
  TARGET="$TARGET" \
  JOBS="$jobs" \
  bash "$UNIXNU_SRC/scripts/build-darwinboot.sh"

unixnu_efi="$work/package/Build/Out/AARCH64-$TARGET/UniXNU.efi"
[ -f "$unixnu_efi" ] || { echo "error: UniXNU.efi was not produced" >&2; exit 1; }

darwinboot_efi=
for build_root in "$UNIXNU_SRC/Build/DarwinBoot" "$UNIXNU_SRC/build/DarwinBoot"; do
  darwinboot_efi=$(find "$build_root" \
    -path "*/${TARGET}_CLANGPDB/AARCH64/DarwinBoot.efi" -type f -print -quit 2>/dev/null || true)
  [ -z "$darwinboot_efi" ] || break
done
[ -n "$darwinboot_efi" ] || {
  echo "error: DarwinBoot.efi was not produced under $UNIXNU_SRC/Build or build" >&2
  exit 1
}

mkdir -p "$OUT/EFI/BOOT" "$OUT/EFI/UniXNU/Drivers"
cp "$unixnu_efi" "$OUT/EFI/BOOT/BOOTAA64.EFI"
cp "$darwinboot_efi" "$OUT/EFI/UniXNU/Drivers/DarwinBoot.efi"

sha256() {
  if command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "$1" | awk '{print $1}'
  else
    sha256sum "$1" | awk '{print $1}'
  fi
}

cat > "$OUT/BUILD-INFO.txt" <<EOF
Planck USB-C EFI loaders

UniXNU:
  repository: https://github.com/UniXNU/UniXNU.git
  commit:     $UNIXNU_COMMIT
  input:      package/build.sh (-b $TARGET -t CLANGPDB)
  output:     EFI/BOOT/BOOTAA64.EFI (renamed from UniXNU.efi)

DarwinBoot:
  repository: https://github.com/UniXNU/DarwinBoot.git
  commit:     $DARWINBOOT_COMMIT
  input:      DarwinBootPkg/DarwinBoot.dsc (AARCH64, $TARGET/CLANGPDB)
  output:     EFI/UniXNU/Drivers/DarwinBoot.efi

Mu_Basecore:
  repository: https://github.com/microsoft/mu_basecore.git
  commit:     $EDK2_COMMIT

This tree contains only open-source UEFI loaders.  It contains no Apple
kernel, operating-system volume, firmware, or trust-cache contents.
EOF

{
  printf '%s  %s\n' "$(sha256 "$OUT/EFI/BOOT/BOOTAA64.EFI")" "EFI/BOOT/BOOTAA64.EFI"
  printf '%s  %s\n' "$(sha256 "$OUT/EFI/UniXNU/Drivers/DarwinBoot.efi")" "EFI/UniXNU/Drivers/DarwinBoot.efi"
} > "$OUT/SHA256SUMS"

echo "EFI loaders staged at $OUT:"
cat "$OUT/SHA256SUMS"
