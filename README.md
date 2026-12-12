# UniXNU-planck

HUAWEI MateBook E 2019 (`planck`, SDM850) UniXNU device repository.

Phase 2 bring-up uses a native XNU built from source and prelinked against the
unchanged iPad7,1 iPadOS 17.7.11 (21H461) kernelcache, with a minimal planck
ADT. The first hardware target is XNU's video console and its genuine
missing-driver stop, not a userland boot.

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
