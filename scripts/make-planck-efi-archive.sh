#!/usr/bin/env bash
# Package the open-source planck EFI loaders and the user-side staging/flashing
# scripts into one distributable zip.  Apple files and firmware are never
# included.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)

usage() {
  cat >&2 <<'EOF'
Usage: make-planck-efi-archive.sh --efi-tree DIR --out ZIP

DIR must contain EFI/BOOT/BOOTAA64.EFI and
EFI/UniXNU/Drivers/DarwinBoot.efi from build-planck-efi.sh or the macOS EFI
loaders workflow.
EOF
  exit "${1:-2}"
}

EFI_TREE=
OUT=
while [ "$#" -gt 0 ]; do
  case "$1" in
    --efi-tree) [ "$#" -ge 2 ] || usage; EFI_TREE=$2; shift 2 ;;
    --out) [ "$#" -ge 2 ] || usage; OUT=$2; shift 2 ;;
    -h|--help) usage 0 ;;
    *) echo "error: unknown argument: $1" >&2; usage ;;
  esac
done

[ -n "$EFI_TREE" ] || usage
[ -n "$OUT" ] || usage
[ -f "$EFI_TREE/EFI/BOOT/BOOTAA64.EFI" ] ||
  { echo "error: missing $EFI_TREE/EFI/BOOT/BOOTAA64.EFI" >&2; exit 1; }
[ -f "$EFI_TREE/EFI/UniXNU/Drivers/DarwinBoot.efi" ] ||
  { echo "error: missing $EFI_TREE/EFI/UniXNU/Drivers/DarwinBoot.efi" >&2; exit 1; }
command -v zip >/dev/null 2>&1 || { echo "error: zip not found" >&2; exit 1; }

work=$(mktemp -d "${TMPDIR:-/tmp}/planck-efi-archive.XXXXXX")
trap 'rm -rf "$work"' EXIT

stage="$work/unixnu-planck-efi"
mkdir -p "$stage/scripts" "$stage/configs"
cp -R "$EFI_TREE/EFI" "$stage/EFI"
cp "$ROOT/board.toml" "$stage/board.toml"
cp "$ROOT/configs/planck_defconfig" "$stage/configs/planck_defconfig"
cp "$ROOT/docs/planck-usb-ssd.md" "$stage/USB-SSD.md"

for script in \
  make-planck-adt.py \
  make-planck-esp.py \
  make-usb-root-image.sh \
  flash-planck-usb.sh; do
  cp "$ROOT/scripts/$script" "$stage/scripts/$script"
  chmod +x "$stage/scripts/$script"
done

if [ -f "$EFI_TREE/BUILD-INFO.txt" ]; then
  cp "$EFI_TREE/BUILD-INFO.txt" "$stage/BUILD-INFO.txt"
fi
if [ -f "$EFI_TREE/SHA256SUMS" ]; then
  cp "$EFI_TREE/SHA256SUMS" "$stage/EFI-SHA256SUMS"
fi

mkdir -p "$(dirname "$OUT")"
out_abs=$(cd "$(dirname "$OUT")" && pwd)/$(basename "$OUT")
rm -f "$out_abs"
(
  cd "$work"
  zip -qr "$out_abs" "$(basename "$stage")"
)

if command -v shasum >/dev/null 2>&1; then
  shasum -a 256 "$out_abs" > "$out_abs.sha256"
else
  sha256sum "$out_abs" > "$out_abs.sha256"
fi

echo "created $out_abs"
cat "$out_abs.sha256"
