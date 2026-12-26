# UniXNU-planck

HUAWEI MateBook E 2019 (`planck`, SDM850) UniXNU device repository.

Full iPadOS 17.7.11 (21H461, iPad7,1) desktop port using a native XNU built from
source and prelinked against the unchanged 21H461 kernelcache, with 8-core SMP,
USB-C xHCI APFS storage, Adreno 630 kernel GPU driver + Metal/Turnip handoff,
NativeLegacyDisplay (2160x1440 GOP), I2C-HID touch, SPMI buttons, and EC battery.
Set `PLANCK_FW_DIR` to point `scripts/build-planck-adreno630.py` at local Adreno 630
firmware (`a630_gmu.bin`, `a630_sqe.fw`, `qcdxkmsuc850.mbn`) if not placed under `firmware/`.

Boot and installation status: [BOOTING.md](BOOTING.md). An experimental
iPadOS-only USB image packager and a workflow for building the generic EFI
loader are available; neither is yet a complete, device-validated boot image.
There is no validated macOS image or internal-UFS flashing procedure. Use
external media for initial tests.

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

GitHub Actions runs the same iPadOS-targeted build on a `macos-26` host with
Xcode 26.6; the runner OS does not make this a macOS kernel build. The workflow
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
