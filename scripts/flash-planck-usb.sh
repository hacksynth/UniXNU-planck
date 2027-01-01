#!/usr/bin/env bash
# Write a completed planck USB image to an explicitly selected whole-disk
# device.  This is intentionally not an auto-discovery or partition-writing
# tool: every byte on the selected disk is replaced.
set -euo pipefail

usage() {
  cat >&2 <<'EOF'
Usage: flash-planck-usb.sh --image FILE --device WHOLE_DISK

Examples:
  Linux:  --device /dev/sdX
  macOS:  --device /dev/diskX

The image must already be assembled by make-usb-root-image.sh.  This package
does not contain Apple system images, trust caches, kernels, or firmware.
All data on the selected USB disk will be destroyed.
EOF
  exit "${1:-2}"
}

die() {
  echo "error: $*" >&2
  exit 1
}

IMAGE=
DEVICE=
while [ "$#" -gt 0 ]; do
  case "$1" in
    --image) [ "$#" -ge 2 ] || usage; IMAGE=$2; shift 2 ;;
    --device) [ "$#" -ge 2 ] || usage; DEVICE=$2; shift 2 ;;
    -h|--help) usage 0 ;;
    *) die "unknown argument: $1" ;;
  esac
done

[ -n "$IMAGE" ] || usage
[ -n "$DEVICE" ] || usage
[ -f "$IMAGE" ] || die "image not found: $IMAGE"
[ -b "$DEVICE" ] || die "not a block device: $DEVICE"
[ -t 0 ] || die "an interactive terminal is required for confirmation"

image_size=$(wc -c < "$IMAGE" | tr -d ' ')
os_name=$(uname -s)

case "$os_name" in
  Linux)
    command -v lsblk >/dev/null 2>&1 || die "lsblk not found"
    dev_type=$(lsblk -dn -o TYPE "$DEVICE" | tr -d ' ')
    [ "$dev_type" = "disk" ] || die "select the whole disk, not a partition: $DEVICE"
    mounted=$(lsblk -nr -o MOUNTPOINT "$DEVICE" | sed '/^[[:space:]]*$/d')
    [ -z "$mounted" ] || die "target has mounted filesystems; unmount them first: $DEVICE"

    root_source=$(findmnt -n -o SOURCE / | head -n 1 | sed 's/\[.*$//')
    root_source=$(readlink -f "$root_source")
    root_name=$(lsblk -no PKNAME "$root_source" 2>/dev/null | head -n 1 || true)
    root_disk=${root_name:+/dev/$root_name}
    target_real=$(readlink -f "$DEVICE")
    [ "$root_source" != "$target_real" ] || die "refusing to overwrite the running root disk"
    [ -z "$root_disk" ] || [ "$root_disk" != "$target_real" ] ||
      die "refusing to overwrite the running root disk"

    disk_size=$(lsblk -bdn -o SIZE "$DEVICE" | tr -d ' ')
    [ "$image_size" -le "$disk_size" ] ||
      die "image is larger than the target disk ($image_size > $disk_size bytes)"

    lsblk -o NAME,SIZE,TYPE,TRAN,MODEL,MOUNTPOINTS "$DEVICE" 2>/dev/null || true
    ;;
  Darwin)
    case "$DEVICE" in
      /dev/disk[0-9]*) ;;
      *) die "macOS expects a whole disk such as /dev/disk4" ;;
    esac
    case "$DEVICE" in
      /dev/disk*s*) die "select the whole disk, not a partition: $DEVICE" ;;
    esac
    diskutil info "$DEVICE" >/dev/null 2>&1 || die "diskutil does not know $DEVICE"
    whole=$(diskutil info "$DEVICE" | awk -F: '/Whole:/ {gsub(/^[ \t]+/, "", $2); print $2; exit}')
    internal=$(diskutil info "$DEVICE" | awk -F: '/Internal:/ {gsub(/^[ \t]+/, "", $2); print $2; exit}')
    [ "$whole" = "Yes" ] || die "select the whole disk: $DEVICE"
    [ "$internal" = "Yes" ] && die "refusing to overwrite an internal disk: $DEVICE"

    disk_size=$(diskutil info "$DEVICE" | awk -F'[()]' '/Disk Size:/ {print $2; exit}')
    disk_size=${disk_size//[!0-9]/}
    [ -n "$disk_size" ] || die "could not determine the size of $DEVICE"
    [ "$image_size" -le "$disk_size" ] ||
      die "image is larger than the target disk ($image_size > $disk_size bytes)"
    diskutil info "$DEVICE"
    ;;
  *)
    die "unsupported host OS: $os_name"
    ;;
esac

cat >&2 <<EOF

Target: $DEVICE
Image:  $IMAGE ($image_size bytes)

EVERYTHING ON THE TARGET DISK WILL BE ERASED.
EOF
printf 'Type FLASH to continue: ' >&2
read -r answer
[ "$answer" = "FLASH" ] || die "cancelled"

case "$os_name" in
  Linux)
    dd if="$IMAGE" of="$DEVICE" bs=4M conv=fsync status=progress
    sync
    ;;
  Darwin)
    diskutil unmountDisk "$DEVICE" >/dev/null
    raw_device="/dev/r${DEVICE#/dev/}"
    dd if="$IMAGE" of="$raw_device" bs=4m
    sync
    ;;
esac

echo "flash completed: $DEVICE"
