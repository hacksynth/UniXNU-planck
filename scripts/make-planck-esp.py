#!/usr/bin/env python3
"""Stage a complete planck ESP directory.

The loader tree can come from the public EFI build workflow or from a local
build.  Board defaults, including the payload arguments and text fixups, are
read from board.toml so the generated configuration stays in sync with the
kernel build.
"""
from __future__ import annotations

import argparse
import json
import re
import shutil
import subprocess
import sys
import tomllib
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WCN3990_REQUIRED_FIRMWARE = ("qcdsp1v2850.mbn", "qcdsp2850.mbn")
WCN3990_OPTIONAL_FIRMWARE = (
    "board-2.bin",
    "bdwlan.bin",
    "firmware-5.bin",
    "modemst1",
    "modemst2",
    "fsc",
    "fsg",
)


def toml_string(value: str) -> str:
    return json.dumps(value, ensure_ascii=False)


def require_file(path: Path, label: str) -> Path:
    if not path.is_file():
        raise SystemExit(f"error: {label} not found: {path}")
    return path


def default_root_uuid() -> str:
    path = ROOT / "configs/planck_defconfig"
    match = re.search(
        r'^CONFIG_XNU_OWNER_ROOT_VOLUME_UUID="([0-9A-Fa-f-]+)"$',
        path.read_text(encoding="utf-8"),
        re.MULTILINE,
    )
    if not match:
        raise SystemExit(f"error: root volume UUID not found in {path}")
    return match.group(1)


def canonical_uuid(value: str) -> str:
    try:
        return str(uuid.UUID(value)).upper()
    except ValueError as exc:
        raise SystemExit(f"error: invalid volume UUID: {value}") from exc


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True, help="ESP directory to create (must be empty)")
    parser.add_argument("--loader-dir", type=Path,
                        help="tree containing EFI/BOOT/BOOTAA64.EFI and EFI/UniXNU/Drivers/DarwinBoot.efi")
    parser.add_argument("--bootaa64", type=Path, help="UniXNU BOOTAA64.EFI when --loader-dir is not used")
    parser.add_argument("--darwinboot", type=Path, help="DarwinBoot.efi when --loader-dir is not used")
    parser.add_argument("--kernel", type=Path, required=True, help="prelinked kernel.macho")
    parser.add_argument("--trustcache", type=Path, required=True, help="21H461 trust-cache bundle")
    parser.add_argument("--gpu-addon", type=Path, help="optional kernel.macho.gpuaddon")
    parser.add_argument(
        "--wcn3990-firmware-dir",
        type=Path,
        help=(
            "optional user-supplied directory containing qcdsp1v2850.mbn and "
            "qcdsp2850.mbn, plus optional board/BDF and modem EFS files"
        ),
    )
    parser.add_argument("--root-uuid", help="UUID of the APFS OS volume (default: planck_defconfig)")
    parser.add_argument("--physical-data", action="store_true",
                        help="expect a persistent APFS Data partition instead of a Data ramdisk")
    parser.add_argument("--kernel-arg", action="append", default=[], metavar="ARG",
                        help="append a kernel argument after the board.toml arguments")
    args = parser.parse_args()

    if args.loader_dir:
        if args.bootaa64 or args.darwinboot:
            parser.error("--loader-dir cannot be combined with --bootaa64 or --darwinboot")
        args.bootaa64 = args.loader_dir / "EFI/BOOT/BOOTAA64.EFI"
        args.darwinboot = args.loader_dir / "EFI/UniXNU/Drivers/DarwinBoot.efi"
    elif not (args.bootaa64 and args.darwinboot):
        parser.error("provide --loader-dir, or both --bootaa64 and --darwinboot")

    return args


def main() -> int:
    args = parse_args()
    with (ROOT / "board.toml").open("rb") as stream:
        board = tomllib.load(stream)

    payload = board["payload"]
    adt = payload["adt"]
    output = args.out.absolute()
    if output.exists() and (not output.is_dir() or any(output.iterdir())):
        raise SystemExit(f"error: output directory must be absent or empty: {output}")

    bootaa64 = require_file(args.bootaa64, "UniXNU BOOTAA64.EFI")
    darwinboot = require_file(args.darwinboot, "DarwinBoot")
    kernel = require_file(args.kernel, "kernel")
    trustcache = require_file(args.trustcache, "trust cache")
    gpu_addon = require_file(args.gpu_addon, "GPU addon") if args.gpu_addon else None
    wcn3990_firmware = {}
    if args.wcn3990_firmware_dir:
        for name in WCN3990_REQUIRED_FIRMWARE:
            wcn3990_firmware[name] = require_file(
                args.wcn3990_firmware_dir / name,
                f"WCN3990 firmware {name}",
            )
        for name in WCN3990_OPTIONAL_FIRMWARE:
            path = args.wcn3990_firmware_dir / name
            if path.is_file():
                wcn3990_firmware[name] = path

    root_uuid = canonical_uuid(args.root_uuid or default_root_uuid())
    boot_args = [str(value) for value in payload.get("kernel_args", [])]
    boot_args.extend(args.kernel_arg)
    if "gpu-addon=1" in boot_args and gpu_addon is None:
        print("warning: board arguments request gpu-addon=1 but --gpu-addon was not supplied",
              file=sys.stderr)

    boot = output / "EFI/BOOT"
    drivers = output / "EFI/UniXNU/Drivers"
    payloads = output / "EFI/UniXNU/Payloads"
    for directory in (boot, drivers, payloads):
        directory.mkdir(parents=True, exist_ok=True)

    shutil.copy2(bootaa64, boot / "BOOTAA64.EFI")
    shutil.copy2(darwinboot, drivers / "DarwinBoot.efi")
    shutil.copy2(kernel, payloads / "kernel.macho")
    shutil.copy2(trustcache, payloads / "kernel.macho.trustcache")
    if gpu_addon:
        shutil.copy2(gpu_addon, payloads / "kernel.macho.gpuaddon")
    if wcn3990_firmware:
        wifi_firmware = output / "EFI/UniXNU/firmware/wcn3990"
        wifi_firmware.mkdir(parents=True, exist_ok=True)
        for name, path in wcn3990_firmware.items():
            shutil.copy2(path, wifi_firmware / name)

    adt_command = [
        sys.executable,
        str(ROOT / "scripts/make-planck-adt.py"),
        "--dram-size", str(payload["dram_size"]),
        "--cpu-regs", str(adt["cpu_regs"]),
        "--psci-method", str(adt.get("psci_method", "smc")),
        "--root-match-volume-uuid", root_uuid,
        "--no-amfi-platform-only",
        "--trust-cache",
        "--output", str(payloads / "kernel.macho.adt"),
    ]
    if adt.get("ipad_identity"):
        adt_command.append("--ipad-identity")
    if adt.get("owned_memory_size") is not None:
        adt_command.extend(["--owned-memory-size", str(adt["owned_memory_size"])])
    if gpu_addon:
        adt_command.append("--gpu-addon")
    if args.physical_data:
        adt_command.append("--persistent-data")
    for fixup in payload.get("text_fixups", []):
        adt_command.extend(["--text-fixup", str(fixup)])
    subprocess.run(adt_command, check=True)

    config = "\n".join([
        "version = 1",
        "",
        "[boot]",
        "timeout = 5",
        'default = "xnu"',
        "connect_all = true",
        "",
        "[ui]",
        'title = "UniXNU planck USB-C SSD"',
        "logo = false",
        'layout = "auto"',
        'theme = "default"',
        "",
        "[[driver]]",
        'path = "Drivers/DarwinBoot.efi"',
        "connect = true",
        "enabled = true",
        "",
        "[[entry]]",
        'id = "xnu"',
        'title = "planck XNU (USB-C SSD)"',
        'type = "xnu"',
        'path = "Payloads/kernel.macho"',
        f"args = {toml_string(' '.join(boot_args))}",
        "",
        "[[entry]]",
        'id = "reboot"',
        'title = "Restart"',
        'type = "action"',
        'action = "reset"',
        "",
        "[[entry]]",
        'id = "shutdown"',
        'title = "Power off"',
        'type = "action"',
        'action = "shutdown"',
        "",
    ])
    (output / "EFI/UniXNU/unixnu.toml").write_text(config, encoding="utf-8")

    print(f"ESP staged at {output}")
    print(f"  root volume UUID: {root_uuid}")
    print(f"  kernel arguments: {' '.join(boot_args)}")
    print(f"  GPU addon: {'yes' if gpu_addon else 'no'}")
    print(f"  WCN3990 firmware: {'yes' if wcn3990_firmware else 'no'}")
    print(f"  persistent Data: {'yes' if args.physical_data else 'no'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
