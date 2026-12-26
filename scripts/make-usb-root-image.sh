#!/usr/bin/env bash
# Build a 2-partition GPT USB-C boot image:
#   Part 1 (1..511 MiB):   FAT32 ESP with UniXNU, DarwinBoot, kernel, ADT, trust cache and packed Data seed
#   Part 2 (starts at 512 MiB): Apple_APFS partition holding the supplied APFS root image
# Usage: make-usb-root-image.sh KERNEL OUT_IMG APFS_ROOT_IMG ROOT_UUID TRUSTCACHE EFI_ROOT DATA_DBR [GPU_ADDON]
set -euo pipefail

usage() {
    echo "Usage: $0 KERNEL OUT_IMG APFS_ROOT_IMG ROOT_VOLUME_UUID TRUSTCACHE EFI_ROOT DATA_DBR [GPU_ADDON]" >&2
    echo "EFI_ROOT must contain EFI/BOOT/BOOTAA64.EFI and EFI/UniXNU/Drivers/DarwinBoot.efi." >&2
}

if [[ $# -lt 7 || $# -gt 8 ]]; then
    usage
    exit 2
fi

KERNEL=$(realpath -e -- "$1")
OUT_INPUT=$2
APFS_IMG=$(realpath -e -- "$3")
ROOT_UUID=${4^^}
TRUSTCACHE=$(realpath -e -- "$5")
EFI_ROOT=$(realpath -e -- "$6")
DATA_RAMDISK=$(realpath -e -- "$7")
GPU_ADDON=""
if [[ $# -eq 8 ]]; then
    GPU_ADDON=$(realpath -e -- "$8")
fi
SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
DEVICE=$(cd -- "${SCRIPT_DIR}/.." && pwd)

[[ -f "$KERNEL" ]] || { echo "Kernel is not a regular file: $KERNEL" >&2; exit 2; }
[[ -f "$APFS_IMG" ]] || { echo "APFS root image is not a regular file: $APFS_IMG" >&2; exit 2; }
[[ -f "$TRUSTCACHE" ]] || { echo "Trust cache is not a regular file: $TRUSTCACHE" >&2; exit 2; }
[[ -f "$DATA_RAMDISK" ]] || { echo "Packed Data seed is not a regular file: $DATA_RAMDISK" >&2; exit 2; }
if [[ -n "$GPU_ADDON" && ! -f "$GPU_ADDON" ]]; then
    echo "GPU addon is not a regular file: $GPU_ADDON" >&2
    exit 2
fi
[[ -f "$EFI_ROOT/EFI/BOOT/BOOTAA64.EFI" ]] || {
    echo "Missing EFI_ROOT/EFI/BOOT/BOOTAA64.EFI" >&2
    exit 2
}
[[ -f "$EFI_ROOT/EFI/UniXNU/Drivers/DarwinBoot.efi" ]] || {
    echo "Missing EFI_ROOT/EFI/UniXNU/Drivers/DarwinBoot.efi" >&2
    exit 2
}
[[ "$ROOT_UUID" =~ ^[0-9A-F]{8}(-[0-9A-F]{4}){3}-[0-9A-F]{12}$ ]] || {
    echo "ROOT_VOLUME_UUID must be a UUID" >&2
    exit 2
}
CONFIG_ROOT_UUID=$(sed -n 's/^CONFIG_XNU_OWNER_ROOT_VOLUME_UUID="\([^"]*\)"/\1/p' \
    "$DEVICE/configs/planck_defconfig")
if [[ -z "$CONFIG_ROOT_UUID" ]]; then
    echo "Could not read CONFIG_XNU_OWNER_ROOT_VOLUME_UUID from planck_defconfig" >&2
    exit 2
fi
CONFIG_ROOT_UUID=${CONFIG_ROOT_UUID^^}
if [[ "$ROOT_UUID" != "$CONFIG_ROOT_UUID" ]]; then
    echo "ROOT_VOLUME_UUID does not match planck_defconfig: expected $CONFIG_ROOT_UUID" >&2
    exit 2
fi
CONFIG_DATA_UUID=$(sed -n 's/^CONFIG_XNU_OWNER_DATA_VOLUME_UUID="\([^"]*\)"/\1/p' \
    "$DEVICE/configs/planck_defconfig")
if [[ -z "$CONFIG_DATA_UUID" ]]; then
    echo "Could not read CONFIG_XNU_OWNER_DATA_VOLUME_UUID from planck_defconfig" >&2
    exit 2
fi
CONFIG_DATA_UUID=${CONFIG_DATA_UUID^^}
IMAGE_DATA_UUID=$(python3 "$SCRIPT_DIR/apfs-volume-uuid.py" --packed "$DATA_RAMDISK")
if [[ "$IMAGE_DATA_UUID" != "$CONFIG_DATA_UUID" ]]; then
    echo "Packed Data seed UUID mismatch: expected $CONFIG_DATA_UUID, found $IMAGE_DATA_UUID" >&2
    exit 2
fi
IMAGE_ROOT_UUID=$(python3 "$SCRIPT_DIR/apfs-volume-uuid.py" "$APFS_IMG")
if [[ "$ROOT_UUID" != "$IMAGE_ROOT_UUID" ]]; then
    echo "APFS root image UUID mismatch: expected $ROOT_UUID, found $IMAGE_ROOT_UUID" >&2
    exit 2
fi
APFS_BYTES=$(stat -c %s -- "$APFS_IMG")
(( APFS_BYTES > 0 )) || { echo "APFS root image is empty" >&2; exit 2; }

for tool in realpath stat mktemp mkfs.fat mcopy sfdisk dd truncate fsck.fat mdir \
    sha256sum python3 cp mkdir dirname basename ln rm sync; do
    command -v "$tool" >/dev/null || { echo "Missing required tool: $tool" >&2; exit 2; }
done

OUT_DIR=$(dirname -- "$OUT_INPUT")
mkdir -p -- "$OUT_DIR"
OUT_DIR=$(cd -- "$OUT_DIR" && pwd)
OUT="${OUT_DIR}/$(basename -- "$OUT_INPUT")"
if [[ -e "$OUT" || -L "$OUT" ]]; then
    echo "Refusing to overwrite existing output: $OUT" >&2
    exit 2
fi

WORKDIR=$(mktemp -d "${OUT_DIR}/.planck-usb-root.XXXXXXXX")
trap 'rm -rf -- "$WORKDIR"' EXIT
TREE="${WORKDIR}/tree"
ESP="${WORKDIR}/esp.img"
TMP_OUT="${WORKDIR}/$(basename -- "$OUT")"

mkdir -p "${TREE}/EFI/BOOT" "${TREE}/EFI/UniXNU/Drivers" "${TREE}/EFI/UniXNU/Payloads"

cp "${EFI_ROOT}/EFI/BOOT/BOOTAA64.EFI" "${TREE}/EFI/BOOT/BOOTAA64.EFI"
cp "${EFI_ROOT}/EFI/UniXNU/Drivers/DarwinBoot.efi" "${TREE}/EFI/UniXNU/Drivers/DarwinBoot.efi"
cp "${KERNEL}" "${TREE}/EFI/UniXNU/Payloads/kernel.macho"
cp "${TRUSTCACHE}" "${TREE}/EFI/UniXNU/Payloads/kernel.macho.trustcache"
cp "${DATA_RAMDISK}" "${TREE}/EFI/UniXNU/Payloads/scratch-data.img"
if [[ -n "$GPU_ADDON" ]]; then
    cp "$GPU_ADDON" "${TREE}/EFI/UniXNU/Payloads/kernel.macho.gpuaddon"
    GPU_ADDON_FLAG=1
    GPU_ADT_ARGS=(--gpu-addon)
else
    GPU_ADDON_FLAG=0
    GPU_ADT_ARGS=()
fi

BOOT_ARGS=$(python3 - "$DEVICE/board.toml" "$GPU_ADDON_FLAG" <<'PY'
import re
import sys
import tomllib
from pathlib import Path

board = tomllib.loads(Path(sys.argv[1]).read_text())
args = board.get("payload", {}).get("kernel_args")
if not isinstance(args, list) or not args:
    raise SystemExit("board.toml must define a non-empty [payload].kernel_args array")

# Keep board-specific settings (display, input, GPU, SMP) in sync with the kernel
# profile. These extra flags are specific to this disposable USB/APFS test image.
args = [*args, "rd=md0-usb", "amfi_get_out_of_my_way=1",
        "cs_enforcement_disable=1", "amfi_allow_any_signature=1"]
if sys.argv[2] != "1":
    args = [arg for arg in args if arg != "gpu-addon=1"]
for arg in args:
    if not isinstance(arg, str) or not re.fullmatch(r"[-A-Za-z0-9_.,=+]+", arg):
        raise SystemExit(f"unsupported boot argument for USB config: {arg!r}")
print(" ".join(args))
PY
)

python3 "${DEVICE}/scripts/make-planck-adt.py" \
  --dram-size 0x200000000 \
  --owned-memory-size 0x17c800000 \
  --cpu-regs 0,0x100,0x200,0x300,0x400,0x500,0x600,0x700 \
  --ipad-identity --psci-method smc \
  --root-match-volume-uuid "${ROOT_UUID}" \
  --no-amfi-platform-only \
  --packed-data-ramdisk \
  "${GPU_ADT_ARGS[@]}" \
  --trust-cache \
  --output "${TREE}/EFI/UniXNU/Payloads/kernel.macho.adt"

cat > "${TREE}/EFI/UniXNU/unixnu.toml" <<EOF
version = 1

[boot]
timeout = 5
default = "xnu"
connect_all = true

[ui]
title = "UniXNU planck USB-C Root"
logo = false
layout = "auto"
theme = "default"

[[driver]]
path = "Drivers/DarwinBoot.efi"
connect = true
enabled = true

[[entry]]
id = "xnu"
title = "planck XNU (USB-C APFS root)"
type = "xnu"
path = "Payloads/kernel.macho"
initrd = "Payloads/scratch-data.img"
args = "${BOOT_ARGS}"

[[entry]]
id = "reboot"
title = "Restart"
type = "action"
action = "reset"

[[entry]]
id = "shutdown"
title = "Power off"
type = "action"
action = "shutdown"
EOF

truncate -s 510M "${ESP}"
mkfs.fat -F 32 -n UNIXNU "${ESP}" >/dev/null
mcopy -s -i "${ESP}" "${TREE}/EFI" ::/

APFS_MIB=$(( (APFS_BYTES + 1048575) / 1048576 ))
APFS_SECTORS=$(( APFS_MIB * 2048 ))
TOTAL_MIB=$(( 512 + APFS_MIB + 2 ))

truncate -s "${TOTAL_MIB}M" "${TMP_OUT}"
sfdisk --quiet "${TMP_OUT}" <<EOF
label: gpt
unit: sectors
start=2048, size=1044480, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, name="EFI"
start=1048576, size=${APFS_SECTORS}, type=7C3457EF-0000-11AA-AA11-00306543ECAC, name="APFS_ROOT"
EOF

dd if="${ESP}" of="${TMP_OUT}" bs=1M seek=1 conv=notrunc status=none
dd if="${APFS_IMG}" of="${TMP_OUT}" bs=1M seek=512 conv=notrunc status=none
sync

fsck.fat -n "${ESP}" | tail -1
sfdisk -l "${TMP_OUT}"
mdir -i "${ESP}" ::/EFI/UniXNU/Payloads
ln -- "${TMP_OUT}" "${OUT}"
sha256sum "${OUT}"
