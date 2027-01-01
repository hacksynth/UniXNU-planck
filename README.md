# UniXNU-planck

HUAWEI MateBook E 2019 (`planck`, SDM850) UniXNU device repository.

iPadOS 17.7.11 (21H461, iPad7,1) desktop bring-up using a native XNU built from
source, with unchanged 21H461 kernelcache components prelinked in. The current
bring-up boots from internal UFS or a USB-C SSD. Hardware coverage is
incremental rather than a complete device-support claim; the implemented paths
and known gaps are listed below.

## Hardware support

"Implemented" below means that a board-specific path exists in this repository
and is wired into the build. It does not imply that all platform features,
power-management paths, or GPU workloads are stable.

| Subsystem | Status | Current implementation / boundary |
| --- | --- | --- |
| CPU / SMP | Implemented / bring-up | SDM850 with 8 CPUs, GICv3, architected timer, and PSCI SMC secondary-CPU bring-up. |
| Display | Implemented / bring-up | 2160x1440 UEFI GOP output through `NativeLegacyDisplay` and `NativeGOPPresenter`, including the required BGRA8/sRGB display workarounds. This is a framebuffer path, not a native panel, backlight, or brightness driver. |
| GPU | Implemented / bring-up | Adreno 630 kernel driver with GMU, CP, SMMU, ring, IOGPU publication, and the Metal/Turnip addon path. It requires externally supplied A630 firmware and does not claim complete Metal conformance or stability. |
| Internal UFS / APFS | Implemented / bring-up | `PlanckUfsBlock` adopts the UEFI-configured SDM845 UFSHCI, configures the Apps SMMU stream `0x100/0xf` bypass, and publishes LUN 0 through SCSI READ/WRITE(10). It can boot and mount the APFS `OS`, `SystemOS`, and `Data` volumes from internal storage. The driver relies on UEFI leaving UFS powered and initialized; controller reset, PHY training, and clock bring-up are not implemented. |
| USB-C storage / APFS | Implemented / fallback | Custom DWC3 xHCI bulk-only mass-storage path and `PlanckXhciBlock`; boots and mounts the APFS `OS`, `SystemOS`, and `Data` volumes from a USB-C SSD. This is not a general USB stack and remains the fallback when internal UFS is unavailable. |
| Touch / buttons | Implemented / bring-up | QUPv3 I2C-HID touchscreen published as a 10-finger virtual HID digitizer, plus SPMI PMIC buttons for power, volume up, and volume down. |
| Battery | Status reporting / bring-up | The planck EC on QUPv3 I2C7 publishes presence, AC, charging state, percentage, voltage, current, and cycle count through `IOPMPowerSource`. Charge control and fuel-gauge calibration are not implemented. |
| Power management | Partial | Minimal ApplePMGR/ApplePMGRNub compatibility publication, plus shutdown/restart through PS_HOLD and PSCI. Suspend/resume is disabled; clocks, regulators, thermal management, and complete power management are not implemented. |
| External keyboard / trackpad / USB HID | Not implemented | `PlanckHidInput` is a virtual HID device for the touchscreen and buttons. There is no physical keyboard, trackpad, or general USB-HID device driver. |
| Wi-Fi | Bring-up foundation / not usable | An opt-in WCN3990/MPSS path can read user-supplied firmware from the USB ESP, boot WLFW, program the WLAN SMMU, and exercise the CE/HTC/WMI-TLV/HTT scan path. Mode 4 can scan and report 2.4/5 GHz beacon activity, but station association, the `en0` interface, DHCP, WPA, and packet I/O are not implemented. |
| Bluetooth | Not implemented | No WCN3990 Bluetooth transport, firmware loader, HCI, or host stack integration is present. |
| Audio | Not implemented | No speaker, headphone, microphone, or audio-codec driver is present. Prelinked Apple audio modules and runtime fixups do not make planck audio hardware usable. |
| Camera / sensors | Not implemented | No camera, accelerometer, ambient-light, or other sensor driver is present. |
| USB-C video / power delivery | Not implemented | DisplayPort Alt Mode, USB Power Delivery, and USB-C charging are not supported. |

### External firmware and host files

The EFI archive and provisioning scripts contain only open-source loaders and
packaging/flashing scripts. Firmware and Apple-provided files must be prepared
separately:

- Adreno 630 firmware: `a630_gmu.bin`, `a630_sqe.fw`, and
  `qcdxkmsuc850.mbn`. These are not distributed here. Place them under
  `firmware/`, or set `PLANCK_FW_DIR` to their directory when running
  `scripts/build-planck-adreno630.py`.
- Apple inputs: the 21H461 kernelcache/trust cache and the APFS `OS`,
  `SystemOS`, and `Data` volume contents.
- WCN3990 firmware is also not distributed. The opt-in Wi-Fi bring-up path
  expects user-supplied `qcdsp1v2850.mbn` and `qcdsp2850.mbn` under
  `EFI/UniXNU/firmware/wcn3990/` on the boot ESP. It can also use optional
  `board-2.bin` or `bdwlan.bin`, `firmware-5.bin`, `modemst1`, `modemst2`,
  `fsc`, and `fsg` from the same directory. Pass
  `--wcn3990-firmware-dir DIR` to `scripts/make-planck-esp.py` or
  `scripts/make-usb-root-image.sh` to copy them into a locally assembled ESP.
  The EFI release archive never includes firmware. Mode 3 reaches the WLFW
  control plane. Mode 4 additionally runs WLAN SMMU/CE/HTC/WMI/HTT setup and a
  diagnostic scan, but neither mode creates a working Wi-Fi interface.

## USB-C SSD boot

See [`docs/planck-usb-ssd.md`](docs/planck-usb-ssd.md) for the pinned
`BOOTAA64.EFI` and `DarwinBoot.efi` sources, the public
`unixnu-planck-efi.zip` build, complete ESP staging, the USB flashing script,
and the OS/SystemOS/Data partition layout. The public archive and provisioning
scripts do not include firmware or Apple-provided files.

## Internal UFS boot

When UEFI starts from the internal ESP, `PlanckUfsBlock` takes over the running
`ufshc@1d84000` controller without resetting it. It stops the firmware request
list only after confirming that no request is outstanding, installs a
single-slot UTRL/UTMR list, and uses the reserved Apps SMMU bypass context for
stream `0x100` with mask `0xf`. LUN 0 is exposed as a normal read/write
`IOBlockStorageDevice`, so APFS can discover the internal GPT and the
configured `OS`, `SystemOS`, and `Data` volumes.

The internal disk must contain the same APFS volume UUIDs expected by the
kernel and ADT. The UFS path is independent of the USB boot log and does not
require a USB-C SSD. Because internal UFS is brought up before the early
xHCI scan, a ready UFS device makes the kernel skip the xHCI bring-up
entirely; `PlanckXhciBlock` only runs as the fallback when UFS is unavailable.

## Kernel build

From a UniXNU checkout:

```sh
./unixnu defconfig planck_defconfig -D ../UniXNU-planck
./unixnu fetch -D ../UniXNU-planck
./unixnu build kernel -D ../UniXNU-planck
```

The output is `out/planck/kernel/kernel.macho` plus its prelink record.
`--skip-prelink` stages the native kernel for a quick compile check. Linux
uses the toolchain installed by `scripts/linux/setup-toolchain.py`; macOS uses
Xcode. `scripts/build-planck-shim.py` supplies the null platform-sleep hook
that the static XNU link requires because planck does not patch `ml_arm_sleep`.

GitHub Actions runs the same build on `macos-26` with Xcode 26.6. The workflow
publishes only text logs, the kernel SHA-256 and its Mach-O header record; it
does not upload the Apple-derived kernel image.

## ADT

```sh
python3 scripts/make-planck-adt.py --dram-size 0x200000000 \
  --owned-memory-size 0x17c800000 --cpu-regs 0,0x100,0x200,0x300,0x400,0x500,0x600,0x700 \
  --ipad-identity --psci-method smc --output out/kernel.macho.adt
```

The `0x17c800000` window and the GIC/timer values are the ones measured on
hardware by the Phase 2 EL1 runtime and the UEFI memmap survey.
