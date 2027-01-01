# USB-C SSD boot on planck

This document describes the open-source UEFI loaders and the disk-image
packaging path for booting the planck iPadOS 17.7.11 port from a USB-C SSD.
It does not distribute Apple kernels, system volumes, trust caches, or
firmware.

The same kernel also publishes internal UFS LUN 0 through `PlanckUfsBlock`.
When UEFI has initialized `ufshc@1d84000` and internal storage contains the
required APFS volumes, the USB-C SSD is not required. The driver adopts the
running controller and does not implement UFS power, clock, PHY, or reset
bring-up.

`PlanckUfsBlock` runs before the early xHCI bring-up. When internal UFS is
ready, the early xHCI scan is skipped, so a USB-C hub with non-storage
devices attached cannot stall the boot; `PlanckXhciBlock` is only brought up
as a fallback when UFS is unavailable.

## Loader identity

| ESP path | Source | Pinned revision | Build entry |
| --- | --- | --- | --- |
| `EFI/BOOT/BOOTAA64.EFI` | `UniXNU/UniXNU` | `7b1237932be1c66c85b39ddb702e1473deb1cc3b` | `package/build.sh` |
| `EFI/UniXNU/Drivers/DarwinBoot.efi` | `UniXNU/DarwinBoot` | `59fcf5d493a579d1a8a81b758a06686ff23f3910` | `scripts/build-darwinboot.sh` |

`BOOTAA64.EFI` is the pinned UniXNU build's `UniXNU.efi`, renamed to the
removable-media default path. It is not GRUB, `systemd-boot`, or
`systemd-bootaa64.efi`. It is a UEFI application, not a Linux kernel image, so
a systemd-boot `linux` line cannot load it. systemd-boot's `efi` directive can
in principle chainload another EFI application, but that extra layer is not
part of this supported/tested path. UniXNU is itself the boot manager:
firmware loads `BOOTAA64.EFI` directly, UniXNU reads
`EFI/UniXNU/unixnu.toml`, and the selected XNU entry loads DarwinBoot before
handing off to the kernel.

The fixed UniXNU revision internally pins DarwinBoot at
`59fcf5d493a579d1a8a81b758a06686ff23f3910`. The EFI build also uses
`microsoft/mu_basecore` at `cfb93724a06ff86ff5ba971413368a7809ee42a5`.
DarwinBoot is built from `DarwinBootPkg/DarwinBoot.dsc` for `AARCH64` with
the EDK II `CLANGPDB` toolchain; the workflow uses the `DEBUG` target.

## Build the public loaders

GitHub Actions builds a downloadable loader tree with the pinned revisions:

1. Run the **macOS EFI loaders** workflow (`.github/workflows/macos-efi.yml`).
2. Download the `unixnu-planck-efi.zip` file from the
   `unixnu-planck-efi` artifact.
3. Extract it. Use the extracted directory as `--loader-dir`. It contains:

```text
unixnu-planck-efi/
EFI/
  BOOT/
    BOOTAA64.EFI
  UniXNU/
    Drivers/
      DarwinBoot.efi
scripts/
  make-planck-adt.py
  make-planck-esp.py
  make-usb-root-image.sh
  flash-planck-usb.sh
configs/planck_defconfig
board.toml
BUILD-INFO.txt
EFI-SHA256SUMS
USB-SSD.md
```

The archive deliberately contains no Adreno/WCN3990 firmware, kernel, trust
cache, GPU addon, or Apple system image. Prepare those locally.

To build the same tree locally on macOS or Linux:

```sh
git clone https://github.com/UniXNU/UniXNU.git unixnu
git -C unixnu checkout --detach 7b1237932be1c66c85b39ddb702e1473deb1cc3b
git -C unixnu submodule update --init --depth 1 drivers/DarwinBoot

git clone https://github.com/microsoft/mu_basecore.git mu_basecore
git -C mu_basecore checkout --detach cfb93724a06ff86ff5ba971413368a7809ee42a5
git -C mu_basecore submodule update --init --depth 1 \
  MdePkg/Library/BaseFdtLib/libfdt \
  MdePkg/Library/MipiSysTLib/mipisyst \
  BaseTools/Source/C/BrotliCompress/brotli

bash scripts/build-planck-efi.sh \
  --unixnu-src unixnu \
  --edk2 mu_basecore \
  --out out/efi \
  --target DEBUG
```

The script verifies all three source revisions before building. It stages
`UniXNU.efi` as `EFI/BOOT/BOOTAA64.EFI` and runs the DarwinBoot build with
the same Mu_Basecore tree. On macOS it requires `brew install llvm lld` and
assembles a combined `CLANG_BIN` directory automatically; on Linux those four
LLVM tools must be available on `PATH`, or `CLANG_BIN` must be set explicitly.

## Stage a complete ESP

Run the following from the extracted `unixnu-planck-efi` directory.
`scripts/make-planck-esp.py` combines the loaders with locally obtained files
and reads the board defaults from `board.toml`:

```sh
python3 scripts/make-planck-esp.py \
  --loader-dir . \
  --kernel out/planck/kernel/kernel.macho \
  --trustcache path/to/21H461.trustcache \
  --gpu-addon path/to/kernel.macho.gpuaddon \
  --wcn3990-firmware-dir path/to/wcn3990 \
  --physical-data \
  --out runtime2/esp
```

This command creates the ADT with the root-volume match UUID, all
`board.toml` kernel arguments, and the configured display text fixups. It
also adds the GPU-addon handoff placeholder when `--gpu-addon` is supplied.
`--wcn3990-firmware-dir` is optional and copies the user-supplied
`qcdsp1v2850.mbn` and `qcdsp2850.mbn` files without embedding them in the
repository or release archive. If present, it also copies `board-2.bin` or
`bdwlan.bin`, `firmware-5.bin`, `modemst1`, `modemst2`, `fsc`, and `fsg`.
The resulting tree is:

```text
runtime2/esp/
  EFI/
    BOOT/
      BOOTAA64.EFI
    UniXNU/
      unixnu.toml
      Drivers/
        DarwinBoot.efi
      Payloads/
        kernel.macho
        kernel.macho.adt
        kernel.macho.trustcache
        kernel.macho.gpuaddon       # when supplied
      firmware/
        wcn3990/
          qcdsp1v2850.mbn           # user-supplied, optional
          qcdsp2850.mbn             # user-supplied, optional
          board-2.bin               # user-supplied, optional
          bdwlan.bin                # user-supplied, optional
          firmware-5.bin            # user-supplied, optional
          modemst1                  # user-supplied, optional
          modemst2                  # user-supplied, optional
          fsc                       # user-supplied, optional
          fsg                       # user-supplied, optional
```

The full desktop configuration requests `gpu-addon=1`; omitting the matching
addon is suitable only for bring-up. Use `--physical-data` when the Data
volume is a partition rather than a Data ramdisk seed.

## WCN3990 bring-up

The current Wi-Fi implementation is a control-plane bring-up, not a working
network driver. Supplying firmware alone does not create `en0` or join a
network.

The opt-in worker is controlled with two kernel arguments:

- `planck-wifi=1` parses the SMEM layout, SMP2P state, and the MBA/MPSS ELF
  metadata from the USB ESP without starting the modem.
- `planck-wifi=2` additionally programs the modem RPMh resources, loads MBA
  and MPSS firmware, performs the SCM ownership transitions, resets the MSS,
  and waits for the SMP2P ready/handover state.
- `planck-wifi=3` additionally starts GLINK and QRTR, serves RMTFS requests,
  runs the WLFW handshake, downloads the selected BDF, applies WLAN
  configuration, and enters WLAN mission mode.
- `planck-wifi=4` additionally programs the WLAN SMMU, CE rings, HTC services,
  WMI-TLV pdev/vdev setup, and HTT receive resources, then runs a diagnostic
  passive scan. The log reports channel, beacon, band, SNR, and noise/activity
  evidence. It does not associate or bring up `en0`.

For example, append `--kernel-arg planck-wifi=4` to `make-planck-esp.py` and
place the required user-supplied files at:

```text
EFI/UniXNU/firmware/wcn3990/qcdsp1v2850.mbn
EFI/UniXNU/firmware/wcn3990/qcdsp2850.mbn
```

Optional files in the same directory are `board-2.bin` (with calibration
variant `Huawei_Planck`) or `bdwlan.bin`, `firmware-5.bin`, `modemst1`,
`modemst2`, `fsc`, and `fsg`. The modem EFS images are read on demand through
RMTFS; writes from the modem stay in RAM and are not written back to the USB
ESP.

The worker runs in a background kernel thread and prints `PlanckWifi:` log
lines, so a firmware or ownership failure does not block the rest of boot.
Mode 4 stops after the diagnostic scan. The IONetworking interface layer and
the station management, association, encryption, DHCP, and packet-I/O paths
needed to create and use `en0` are not implemented. Hardware validation of the
SMMU/CE scan path is also still required before Wi-Fi can be used normally.

## APFS volume requirements

The complete desktop kernel expects three APFS volumes. The current
`configs/planck_defconfig` pins these UUIDs:

| GPT partition | Kernel role | Required volume UUID |
| --- | --- | --- |
| `OS` | owner root / System | `04769D26-2CA0-4825-B443-E2E5F88300F2` |
| `SystemOS` | owner cache / SystemCryptex union | `8846FE78-2910-4297-AF97-D59BB6F8FC16` |
| `Data` | persistent owner Data | `39D4B77E-F0FE-4EED-892B-689A8044C777` |

The APFS inputs passed to the image builder must be raw partition images, not
DMGs, sparsebundles, or whole-disk images containing their own GPT. If an
iPadOS restore image has a container or whole disk, pass only the relevant
APFS partition range instead.

Having an iPad7,1 `OS` and `SystemOS` copy is not by itself sufficient. The
OS UUID is written into the generated ADT, while the current prelinked
kernel also carries the SystemOS and Data UUID expectations from
`planck_defconfig`. Volumes with different UUIDs require rebuilding the
kernel/ADT after changing the configuration; renaming GPT partitions does not
change APFS volume UUIDs.

The separate `data-seed-21h461.yml` workflow produces a gzip-compressed raw
APFS image plus `data-seed.json`. After decompressing `data-seed.img.gz`, the
`.img` can be passed as `--data-image` only when the `volume_uuid` recorded in
that JSON equals the UUID required by the kernel. The workflow lets
`hdiutil create` generate a fresh volume UUID, so do not assume it already
matches `39D4B77E-F0FE-4EED-892B-689A8044C777`. It is not a `.dbr` archive.

## Assemble the USB image

For the full desktop layout:

```sh
bash scripts/make-usb-root-image.sh \
  --loader-dir . \
  --kernel out/planck/kernel/kernel.macho \
  --trustcache path/to/21H461.trustcache \
  --gpu-addon path/to/kernel.macho.gpuaddon \
  --root-image path/to/os.apfs.img \
  --systemos-image path/to/systemos.apfs.img \
  --data-image path/to/data.apfs.img \
  --out planck-usb.img
```

The resulting GPT is:

| Order | Name | Type | Contents |
| --- | --- | --- | --- |
| 1 | `EFI` | EFI System Partition | 510 MiB FAT32 ESP |
| 2 | `OS` | Apple APFS | owner root image |
| 3 | `SystemOS` | Apple APFS | owner cache/SystemOS image |
| 4 | `Data` | Apple APFS | persistent owner Data image |

Each APFS partition starts on a 1 MiB boundary, and the disk grows to fit the
three source images. To create a single-root bring-up image, omit both
`--systemos-image` and `--data-image`; the script then writes EFI plus `OS`.
SystemOS and Data are accepted only as a pair.

The tooling requires `sfdisk`, `mkfs.fat`, `fsck.fat`, `mcopy`, `mdir`,
`truncate`, and Python 3.11 or newer. The script creates a regular image file
and refuses block-device output paths.

On Linux or macOS, the included flashing script writes a completed image to
one explicitly selected whole disk:

```sh
bash scripts/flash-planck-usb.sh \
  --image planck-usb.img \
  --device /dev/sdX       # Linux; macOS uses /dev/diskX
```

The script rejects partitions, mounted targets, the running root disk, and
internal macOS disks. It prints the selected device and requires typing
`FLASH`; every byte on that disk is then replaced. It never auto-selects a
disk. The image builder itself writes only a regular file and has no access
path to an internal Windows installation.

The legacy positional form
`make-usb-root-image.sh KERNEL OUT APFS_ROOT_IMG ROOT_UUID TRUSTCACHE LOADER_DIR`
creates a root-only image. Its sixth `LOADER_DIR` argument is now explicit;
the obsolete hard-coded `runtime2/esp` lookup remains only as a fallback.

## Firmware boundary

The EFI builder needs only open-source EDK II sources. The Adreno 630 firmware
files (`a630_gmu.bin`, `a630_sqe.fw`, `qcdxkmsuc850.mbn`) and WCN3990
firmware are kernel/device inputs and are not part of the EFI artifact.
Obtain them separately and supply them when building the kernel or runtime
payloads.
