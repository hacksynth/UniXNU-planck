# Planck boot media and recovery

This is a USB-first, non-destructive boot plan for the HUAWEI MateBook E 2019
(PAK-AL09). It does not flash or replace the tablet's XBL/UEFI firmware.

## Current status

The device repository currently builds an iPadOS 17.7.11 kernel and its ADT.
It includes an experimental iPadOS USB-image packager and a workflow that
builds the generic UniXNU and DarwinBoot EFI executables. The image packager
requires a matching kernel, APFS root image, root volume UUID, trust cache,
packed Data seed, and EFI tree. It packages the Data seed but does not include
the separate `Cryptex1,SystemOS` image, so it is not a complete iPadOS system.
A Mach-O kernel is not a UEFI application and cannot be copied to an EFI
System Partition as a bootable image. Do not use internal-disk flashing
instructions until a complete, device-tested iPadOS package and matching
recovery procedure exist.

The current APFS-root workflows create blank or minimal test volumes, not an
IPSW-derived 21H461 system volume. The Data-seed workflow also creates a
Data volume whose UUID is now pinned to
`CONFIG_XNU_OWNER_DATA_VOLUME_UUID` in `configs/planck_defconfig`; the seed
workflow also emits a DarwinBoot-compatible packed form. The USB packager
validates and passes this seed as an initrd. These changes still do not supply
the `Cryptex1,SystemOS` volume or make the blank/minimal APFS root workflows
into a usable OS/Data pair. The packager rejects root images whose UUID does
not match the planck kernel configuration.

## macOS feasibility gate

The current upstream UniXNU documentation lists iPadOS 27
(`ipados-27.0.1-24A446`) and macOS 27.3 (`macos-27.3-26C5035r`) as
`arm64e` profiles, not legacy `arm64` profiles. The documented `arm64` target
is iPadOS 17; upstream states iOS/iPadOS 18 is the last release supporting
arm64. Both 27 profiles therefore require FEAT_PAuth on every enabled CPU,
usable key registers at EL1, and working PAC instructions at EL1 and EL0.

The Planck configuration in this repository selects iPadOS 17.7.11. The
GitHub Actions workflows that run on macOS hosts do not change that target.

Planck's SDM850/Kryo 385 CPU cluster is described here as Cortex-A75/A55-class,
but these cores predate ARMv8.3 pointer authentication and this repository has
no on-device PAC capability measurements. iPadOS/macOS 27 is therefore not a
realistic target unless the actual silicon reports FEAT_PAuth and passes the
upstream checks on every core. Before attempting either 27 profile, measure
the required feature registers and PAC behavior on the device. If the silicon
does not expose FEAT_PAuth, the documented UniXNU 27 paths are blocked;
changing the product identity, boot arguments, or iPadOS kernel settings
cannot supply the missing CPU feature.

Even if the hardware passes that gate, a macOS port still needs a separate
macOS OS profile, kernel configuration and patches, APFS OS/SystemOS/App
volumes, persistent Data seed, and macOS-specific driver adaptation. The
iPadOS USB image below is not a shortcut for those requirements. To use the
existing arm64 route, continue with the repository's iPadOS 17.7.11 target.
See the
upstream [arm64e requirements](https://github.com/UniXNU/UniXNU/blob/main/docs/porting/arm64e.md)
and [macOS porting guide](https://github.com/UniXNU/UniXNU/blob/main/docs/porting/macos.md).

## Intended boot path

The PAK-AL09 is a Windows-on-ARM device. Its boot chain is Qualcomm XBL and
the factory AArch64 UEFI firmware, not Android ABL/fastboot. The planned first
test is to use the existing UEFI to start an AArch64 EFI loader from a
removable FAT32 USB device. The Android/Linux porting notes report that the
firmware can launch an unsigned AArch64 UEFI image when Secure Boot is
disabled; verify this on the target unit before relying on it.

The standard removable-media path is:

```text
EFI/BOOT/BOOTAA64.EFI
```

The final package may require additional payload files or a different loader
configuration. Follow the layout shipped with that package; do not invent
paths or substitute `kernel.macho` for the EFI loader.

## Build the generic EFI loader

`.github/workflows/uefi-loader.yml` builds `UniXNU.efi` and the pinned
`DarwinBoot.efi`, checks that both are AArch64 EFI images, and publishes an
`EFI/` tree artifact. This uses UniXNU's generic EFI application/driver, not a
replacement for Huawei's firmware. The artifact alone cannot boot iPadOS: it
does not contain the board's kernel, ADT, trust cache, or APFS system/Data
volumes. The workflow must complete successfully before using its output as
the `EFI_ROOT` input to the USB image packager.

## Build a disposable iPadOS test image

`scripts/make-usb-root-image.sh` currently packages the iPadOS 17.7.11 test
configuration only. It combines a matching kernel, APFS root image, root
volume UUID, trust cache, packed Data seed, and an EFI tree that contains
`BOOTAA64.EFI` and `DarwinBoot.efi`. It creates a regular image file; it does
not write to a physical disk. It refuses to overwrite an existing output
file. It does not package the separate SystemOS Cryptex, so its output is an
incomplete boot experiment, not an installable iPadOS system.

The corresponding artifacts are built by `macos-kernel.yml`,
`uefi-loader.yml`, `trust-cache-21h461.yml`, and
`data-seed-21h461.yml`. They must all come from the same branch/build before
combining them; the current APFS-root workflows are only blank/minimal test
roots.

```bash
bash scripts/make-usb-root-image.sh \
  /path/to/kernel.macho \
  ./out/planck-ipados17-usb.img \
  /path/to/apfs-root.img \
  AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE \
  /path/to/kernel.macho.trustcache \
  /path/to/efi-root \
  /path/to/data-seed.dbr
```

Optionally add `/path/to/kernel.macho.gpuaddon` as the eighth argument when
using the matching GPU addon artifact. Without it, the packager omits
`gpu-addon=1` from the board boot arguments. Use artifacts from the same
iPadOS build. The current script sets an iPad identity and uses the kernel
arguments in `board.toml` plus USB bring-up flags; **this image is not a macOS
installer or macOS boot image**. Its bring-up arguments also relax AMFI/code
signing checks, so it is for isolated testing only, not a secure daily system.
Use `data-seed.dbr` from the matching seed workflow, not the compressed raw
image artifact or a seed from another build.

To write that image to a USB drive from Linux, identify the external whole-disk
device by model and size first. The command below destroys the selected USB
drive; never substitute an internal UFS device or a partition:

```bash
lsblk -o NAME,MODEL,SIZE,TRAN,MOUNTPOINTS
# Replace this with the verified USB whole-disk path, for example a /dev/disk/by-id/usb-... entry.
sudo dd if=./out/planck-ipados17-usb.img of=/dev/disk/by-id/usb-VERIFIED_DEVICE \
  bs=4M status=progress conv=fsync
sync
```

## Before testing

1. Confirm the label is **PAK-AL09**; do not use instructions for MateBook E
   Go or another Huawei model.
2. Back up Windows, the recovery environment, the original ESP, and the GPT
   layout. Save the BitLocker recovery key somewhere offline; do not post it
   in logs or issues.
3. In firmware setup, disable Secure Boot only if needed to launch the
   unsigned test loader. Record the original setting so it can be restored.
4. Prepare a separate USB drive. Keep the internal UFS and its partitions
   unchanged.
5. Verify the package checksum and that the EFI executable is AArch64/AA64
   before copying it to the USB device.

## First boot

1. Write the verified image to the USB drive, or copy the release package to
   the USB device using its documented directory layout.
2. Connect the USB drive while the tablet is powered off.
3. Open the firmware boot menu (the device porting notes use **F12**) and
   select the USB's UEFI entry.
4. Confirm each milestone from the release notes: EFI loader/menu, DarwinBoot
   handoff, XNU console, and only then the OS root. A successful kernel build
   alone does not mean the OS can boot.
5. If the loader is rejected, the screen stays blank, or the machine resets,
   power off and remove the USB device. Do not try to repair this by writing
   XBL, UEFI, modem, or other firmware partitions.
6. To return to Windows, remove the USB device and select Windows Boot
   Manager from the firmware menu.

## Internal installation

Internal UFS installation is intentionally not documented yet. The device
exposes multiple UFS LUNs; only LUN 0 is the user-data disk, while other LUNs
may contain non-recoverable boot firmware and modem calibration data. A future
installation guide must be based on a validated macOS package, a verified
partition map for the exact PAK-AL09 unit, a tested external recovery path,
and successful repeated USB boots. Never use `dd`, `sgdisk`, or a partition
script against an unidentified `/dev/sdX`.

Related device-specific boot-chain notes:
[MateBook E 2019 porting notes](https://github.com/hacksynth/planck-android/blob/main/docs/PORTING.md).
