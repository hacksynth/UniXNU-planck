#!/usr/bin/env bash
# Build a GPT USB-C boot image for planck.
#
# The ESP is always 510 MiB.  OS is required; pass SystemOS and Data together
# to produce the full three-volume layout.  APFS inputs must be raw APFS
# partition images, not DMGs, sparsebundles, or whole-disk images.
set -euo pipefail

DEVICE_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)

usage() {
  cat >&2 <<'EOF'
Usage:
  make-usb-root-image.sh --kernel FILE --out IMAGE --loader-dir DIR \
    --trustcache FILE --root-image FILE \
    [--systemos-image FILE --data-image FILE] [--gpu-addon FILE] \
    [--wcn3990-firmware-dir DIR] \
    [--root-uuid UUID]

  make-usb-root-image.sh KERNEL OUT APFS_ROOT_IMG ROOT_UUID TRUSTCACHE [LOADER_DIR]

The loader directory contains:
  EFI/BOOT/BOOTAA64.EFI
  EFI/UniXNU/Drivers/DarwinBoot.efi

With --systemos-image and --data-image, the APFS partitions are named OS,
SystemOS, and Data.  Their volume UUIDs must match the kernel configuration
in configs/planck_defconfig.  This script writes a regular image file only;
it never writes directly to a block device.
EOF
  exit "${1:-2}"
}

die() {
  echo "error: $*" >&2
  exit 1
}

KERNEL=
OUT=
LOADER_DIR=
TRUSTCACHE=
ROOT_IMAGE=
SYSTEMOS_IMAGE=
DATA_IMAGE=
GPU_ADDON=
WCN3990_FIRMWARE_DIR=
ROOT_UUID=

if [ "$#" -gt 0 ] && [[ "$1" != -* ]]; then
  [ "$#" -eq 5 ] || [ "$#" -eq 6 ] || usage
  KERNEL=$1
  OUT=$2
  ROOT_IMAGE=$3
  ROOT_UUID=$4
  TRUSTCACHE=$5
  LOADER_DIR=${6:-}
  if [ -z "$LOADER_DIR" ] && [ -d "${HOME:-}/runtime2/esp" ]; then
    LOADER_DIR="${HOME}/runtime2/esp"
    echo "warning: using legacy loader path $LOADER_DIR" >&2
  fi
else
  while [ "$#" -gt 0 ]; do
    case "$1" in
      --kernel) [ "$#" -ge 2 ] || usage; KERNEL=$2; shift 2 ;;
      --out) [ "$#" -ge 2 ] || usage; OUT=$2; shift 2 ;;
      --loader-dir) [ "$#" -ge 2 ] || usage; LOADER_DIR=$2; shift 2 ;;
      --trustcache) [ "$#" -ge 2 ] || usage; TRUSTCACHE=$2; shift 2 ;;
      --root-image) [ "$#" -ge 2 ] || usage; ROOT_IMAGE=$2; shift 2 ;;
      --systemos-image) [ "$#" -ge 2 ] || usage; SYSTEMOS_IMAGE=$2; shift 2 ;;
      --data-image) [ "$#" -ge 2 ] || usage; DATA_IMAGE=$2; shift 2 ;;
      --gpu-addon) [ "$#" -ge 2 ] || usage; GPU_ADDON=$2; shift 2 ;;
      --wcn3990-firmware-dir) [ "$#" -ge 2 ] || usage; WCN3990_FIRMWARE_DIR=$2; shift 2 ;;
      --root-uuid) [ "$#" -ge 2 ] || usage; ROOT_UUID=$2; shift 2 ;;
      -h|--help) usage 0 ;;
      *) die "unknown argument: $1" ;;
    esac
  done
fi

[ -n "$KERNEL" ] || usage
[ -n "$OUT" ] || usage
[ -n "$LOADER_DIR" ] || die "missing --loader-dir (or LOADER_DIR as the sixth positional argument)"
[ -n "$TRUSTCACHE" ] || usage
[ -n "$ROOT_IMAGE" ] || usage

if [ -n "$SYSTEMOS_IMAGE" ] || [ -n "$DATA_IMAGE" ]; then
  [ -n "$SYSTEMOS_IMAGE" ] && [ -n "$DATA_IMAGE" ] ||
    die "--systemos-image and --data-image must be supplied together"
fi

for input in "$KERNEL" "$TRUSTCACHE" "$ROOT_IMAGE" "$SYSTEMOS_IMAGE" "$DATA_IMAGE" "$GPU_ADDON"; do
  [ -z "$input" ] || [ -f "$input" ] || die "input not found: $input"
done
if [ -n "$WCN3990_FIRMWARE_DIR" ]; then
  [ -d "$WCN3990_FIRMWARE_DIR" ] ||
    die "WCN3990 firmware directory not found: $WCN3990_FIRMWARE_DIR"
  for name in qcdsp1v2850.mbn qcdsp2850.mbn; do
    [ -f "$WCN3990_FIRMWARE_DIR/$name" ] ||
      die "missing user-supplied WCN3990 firmware: $WCN3990_FIRMWARE_DIR/$name"
  done
fi
[ -f "$LOADER_DIR/EFI/BOOT/BOOTAA64.EFI" ] ||
  die "missing loader: $LOADER_DIR/EFI/BOOT/BOOTAA64.EFI"
[ -f "$LOADER_DIR/EFI/UniXNU/Drivers/DarwinBoot.efi" ] ||
  die "missing loader: $LOADER_DIR/EFI/UniXNU/Drivers/DarwinBoot.efi"

if [[ -n "$ROOT_UUID" && ! "$ROOT_UUID" =~ ^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$ ]]; then
  die "invalid --root-uuid: $ROOT_UUID"
fi

if [ -L "$OUT" ] || { [ -e "$OUT" ] && [ ! -f "$OUT" ]; }; then
  die "output must be a regular file path, never a block device: $OUT"
fi
for input in "$KERNEL" "$TRUSTCACHE" "$ROOT_IMAGE" "$SYSTEMOS_IMAGE" "$DATA_IMAGE" "$GPU_ADDON"; do
  if [ -n "$input" ] && [ -e "$OUT" ] && [ "$OUT" -ef "$input" ]; then
    die "output is also an input: $OUT"
  fi
done

PYTHON=${PYTHON:-python3}
for tool in "$PYTHON" mcopy mdir mkfs.fat sfdisk truncate dd fsck.fat; do
  command -v "$tool" >/dev/null 2>&1 || die "required tool not found: $tool"
done

work=$(mktemp -d "${TMPDIR:-/tmp}/planck-usb.XXXXXX")
out_tmp="${OUT}.partial.$$"
cleanup() {
  rm -rf "$work"
  rm -f "$out_tmp"
}
trap cleanup EXIT

tree="$work/esp"
esp_image="$work/esp.img"
mkdir -p "$(dirname "$OUT")"

esp_args=(
  --out "$tree"
  --loader-dir "$LOADER_DIR"
  --kernel "$KERNEL"
  --trustcache "$TRUSTCACHE"
)
[ -z "$ROOT_UUID" ] || esp_args+=(--root-uuid "$ROOT_UUID")
[ -z "$GPU_ADDON" ] || esp_args+=(--gpu-addon "$GPU_ADDON")
[ -z "$WCN3990_FIRMWARE_DIR" ] ||
  esp_args+=(--wcn3990-firmware-dir "$WCN3990_FIRMWARE_DIR")
[ -z "$DATA_IMAGE" ] || esp_args+=(--physical-data)
"$PYTHON" "$DEVICE_ROOT/scripts/make-planck-esp.py" "${esp_args[@]}"

truncate -s 510M "$esp_image"
mkfs.fat -F 32 -n UNIXNU "$esp_image" >/dev/null
mcopy -s -i "$esp_image" "$tree/EFI" ::/

file_size() {
  if stat -c %s "$1" >/dev/null 2>&1; then
    stat -c %s "$1"
  else
    stat -f %z "$1"
  fi
}

sector_size=512
sectors_per_mib=2048
esp_start=2048
esp_sectors=1044480
cursor=$((esp_start + esp_sectors))

apfs_starts=()
apfs_sizes=()
apfs_names=()
apfs_images=()

add_apfs() {
  local image=$1 name=$2 bytes mib sectors
  bytes=$(file_size "$image")
  [ "$bytes" -gt 0 ] || die "empty APFS image: $image"
  mib=$(((bytes + 1048575) / 1048576))
  sectors=$((mib * sectors_per_mib))
  cursor=$(((cursor + 2047) / 2048 * 2048))
  apfs_starts+=("$cursor")
  apfs_sizes+=("$sectors")
  apfs_names+=("$name")
  apfs_images+=("$image")
  cursor=$((cursor + sectors))
}

add_apfs "$ROOT_IMAGE" OS
if [ -n "$SYSTEMOS_IMAGE" ]; then
  add_apfs "$SYSTEMOS_IMAGE" SystemOS
  add_apfs "$DATA_IMAGE" Data
fi

disk_sectors=$((cursor + sectors_per_mib))
truncate -s $((disk_sectors * sector_size)) "$out_tmp"

{
  echo "label: gpt"
  echo "unit: sectors"
  printf 'start=%d, size=%d, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, name="EFI"\n' \
    "$esp_start" "$esp_sectors"
  for index in "${!apfs_starts[@]}"; do
    printf 'start=%d, size=%d, type=7C3457EF-0000-11AA-AA11-00306543ECAC, name="%s"\n' \
      "${apfs_starts[$index]}" "${apfs_sizes[$index]}" "${apfs_names[$index]}"
  done
} | sfdisk --quiet "$out_tmp"

write_partition() {
  local image=$1 start_sector=$2
  dd if="$image" of="$out_tmp" bs=1M seek=$((start_sector / sectors_per_mib)) \
    conv=notrunc status=none
}

write_partition "$esp_image" "$esp_start"
for index in "${!apfs_images[@]}"; do
  write_partition "${apfs_images[$index]}" "${apfs_starts[$index]}"
done

sync
fsck.fat -n "$esp_image" | tail -1
mdir -i "$esp_image" ::/EFI/UniXNU/Payloads
mv -f "$out_tmp" "$OUT"
sfdisk -l "$OUT"
printf 'created %s (%d MiB)\n' "$OUT" "$((disk_sectors / sectors_per_mib))"
