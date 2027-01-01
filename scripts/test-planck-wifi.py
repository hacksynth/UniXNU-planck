#!/usr/bin/env python3
"""Compile and run the host-side Planck Wi-Fi core regressions."""
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "drivers/PlanckWifi"
CORE = DRIVER / "PlanckWifiCore.c"
W4_CORE = DRIVER / "PlanckWifiW4Core.c"
TEST = ROOT / "scripts/test-planck-wifi-core.c"


def compiler_command():
    override = os.environ.get("CC")
    if override:
        return shlex.split(override)
    try:
        import ziglang

        executable = Path(ziglang.__file__).parent / (
            "zig.exe" if os.name == "nt" else "zig"
        )
        if executable.is_file():
            return [str(executable), "cc"]
    except ImportError:
        pass
    for name in ("clang", "gcc", "cc"):
        found = shutil.which(name)
        if found:
            return [found]
    zig = shutil.which("zig")
    if zig:
        return [zig, "cc"]
    raise SystemExit("no C compiler found (set CC or install clang/gcc/zig)")


def check_integration():
    board = (ROOT / "board.toml").read_text(encoding="utf-8")
    defconfig = (ROOT / "configs/planck_defconfig").read_text(
        encoding="utf-8"
    )
    patch = (ROOT / "patches/xnu/zzz-planck-wifi.patch").read_text(
        encoding="utf-8"
    )
    workflow = (
        ROOT / ".github/workflows/macos-kernel.yml"
    ).read_text(encoding="utf-8")
    esp = (ROOT / "scripts/make-planck-esp.py").read_text(encoding="utf-8")

    assert '"build-planck-wifi.py"' in board
    assert "libPlanckShim.a" in defconfig
    assert "-force_load" in defconfig
    assert "libPlanckWifi.a" in defconfig
    assert "weak_import" in patch
    assert "planck_wifi_boot();" in patch
    assert "zzz-planck-xhci-personality.patch" in workflow
    assert "zzz-planck-wifi.patch" in workflow
    late_patch = next(
        line for line in workflow.splitlines()
        if line.lstrip().startswith("new = ")
        and "zzz-planck-wifi.patch" in line
    )
    assert late_patch.index("zzz-planck-xhci-personality.patch") < \
        late_patch.index("zzz-planck-wifi.patch") < \
        late_patch.index("zzz-boot-progress.patch")
    assert "--wcn3990-firmware-dir" in esp
    assert "qcdsp1v2850.mbn" in esp
    assert "qcdsp2850.mbn" in esp
    for name in (
        "board-2.bin",
        "bdwlan.bin",
        "firmware-5.bin",
        "modemst" + "1",
        "modemst" + "2",
        "fsc",
        "fsg",
    ):
        assert name in esp
    assert "EFI/UniXNU/firmware/wcn3990" in esp


def check_adapter(command):
    adapter = DRIVER / "PlanckWifi.c"
    stubs = ROOT / "scripts/planck-wifi-stubs"
    with tempfile.TemporaryDirectory(prefix="planck-wifi-adapter-") as temp:
        obj = Path(temp) / (
            "PlanckWifi.obj" if os.name == "nt" else "PlanckWifi.o"
        )
        subprocess.run(
            [
                *command,
                "-std=c11",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(DRIVER),
                "-I",
                str(stubs),
                "-c",
                str(adapter),
                "-o",
                str(obj),
            ],
            check=True,
        )
    print("planck Wi-Fi adapter compile: ok")


def main():
    check_integration()
    command = compiler_command()
    with tempfile.TemporaryDirectory(prefix="planck-wifi-core-") as temp:
        executable = Path(temp) / (
            "test-planck-wifi-core.exe"
            if os.name == "nt"
            else "test-planck-wifi-core"
        )
        compile_command = [
            *command,
            "-std=c11",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(DRIVER),
            str(CORE),
            str(W4_CORE),
            str(TEST),
            "-o",
            str(executable),
        ]
        if os.name != "nt" and os.environ.get("PLANCK_NO_SANITIZERS") != "1":
            compile_command[1:1] = ["-fsanitize=address,undefined"]
        subprocess.run(compile_command, check=True)
        subprocess.run([str(executable)], check=True)
    check_adapter(command)
    print("planck Wi-Fi integration tests: ok")


if __name__ == "__main__":
    raise SystemExit(main())
