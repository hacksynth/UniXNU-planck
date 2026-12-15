#!/usr/bin/env bash
# Build a 2-partition GPT USB-C boot image:
#   Part 1 (1..511 MiB):   FAT32 ESP with UniXNU, DarwinBoot, kernel.macho, ADT, TrustCache (NO initrd!)
#   Part 2 (512..640 MiB): Apple_APFS partition holding the signed APFS root image
# Usage: make-usb-root-image.sh KERNEL OUT_IMG APFS_ROOT_IMG ROOT_UUID TRUSTCACHE
set -euo pipefail

KERNEL=$1
OUT=$2
APFS_IMG=$3
ROOT_UUID=$4
TRUSTCACHE=$5

ROOT=${HOME}
TREE=${ROOT}/xnu-usb-esp
ESP=${ROOT}/xnu-usb-esp.img
DEVICE=${ROOT}/UniXNU-planck

rm -rf "${TREE}" "${ESP}" "${OUT}"
mkdir -p "${TREE}/EFI/BOOT" "${TREE}/EFI/UniXNU/Drivers" "${TREE}/EFI/UniXNU/Payloads"

cp "${ROOT}/runtime2/esp/EFI/BOOT/BOOTAA64.EFI" "${TREE}/EFI/BOOT/BOOTAA64.EFI"
cp "${ROOT}/runtime2/esp/EFI/UniXNU/Drivers/DarwinBoot.efi" "${TREE}/EFI/UniXNU/Drivers/DarwinBoot.efi"
cp "${KERNEL}" "${TREE}/EFI/UniXNU/Payloads/kernel.macho"
cp "${TRUSTCACHE}" "${TREE}/EFI/UniXNU/Payloads/kernel.macho.trustcache"

BOOT_ARGS="debug=0x14e kt_fixed_zones=120 armcpu-timer-intid=19 cpus=8 pcpu=0xf0 -no_slto_panic -v rd=md0-usb offline-apfs-load=1 amfi_get_out_of_my_way=1 cs_enforcement_disable=1 amfi_allow_any_signature=1"

python3 "${DEVICE}/scripts/make-planck-adt.py" \
  --dram-size 0x200000000 \
  --owned-memory-size 0x17c800000 \
  --cpu-regs 0,0x100,0x200,0x300,0x400,0x500,0x600,0x700 \
  --ipad-identity --psci-method smc \
  --root-match-volume-uuid "${ROOT_UUID}" \
  --no-amfi-platform-only \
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

APFS_BYTES=$(stat -c %s "${APFS_IMG}")
APFS_MIB=$(( (APFS_BYTES + 1048575) / 1048576 ))
APFS_SECTORS=$(( APFS_MIB * 2048 ))
TOTAL_MIB=$(( 512 + APFS_MIB + 2 ))

truncate -s "${TOTAL_MIB}M" "${OUT}"
sfdisk --quiet "${OUT}" <<EOF
label: gpt
unit: sectors
start=2048, size=1044480, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, name="EFI"
start=1048576, size=${APFS_SECTORS}, type=7C3457EF-0000-11AA-AA11-00306543ECAC, name="APFS_ROOT"
EOF

dd if="${ESP}" of="${OUT}" bs=1M seek=1 conv=notrunc status=none
dd if="${APFS_IMG}" of="${OUT}" bs=1M seek=512 conv=notrunc status=none
sync

fsck.fat -n "${ESP}" | tail -1
sfdisk -l "${OUT}"
mdir -i "${ESP}" ::/EFI/UniXNU/Payloads
sha256sum "${OUT}"
