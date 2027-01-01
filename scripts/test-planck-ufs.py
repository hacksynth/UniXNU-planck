#!/usr/bin/env python3
"""Compile and run the host-side Planck UFS core checks."""
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "drivers/PlanckUfs"
CORE = DRIVER / "PlanckUfsCore.h"
TEST = ROOT / "scripts/test-planck-ufs-core.c"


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
    shim = (ROOT / "scripts/build-planck-shim.py").read_text(
        encoding="utf-8"
    )
    patch = (ROOT / "patches/xnu/zzz-planck-xhci-personality.patch").read_text(
        encoding="utf-8"
    )
    readme = (ROOT / "README.md").read_text(encoding="utf-8")
    core = CORE.read_text(encoding="utf-8")

    assert '"build-planck-shim.py"' in board
    assert "libPlanckShim.a" in defconfig
    assert "-force_load" in defconfig
    assert '#include "PlanckUfsCore.h"' in shim
    assert "class PlanckUfsBlock" in shim
    assert "planck_ufs_startup" in shim
    assert "planck_ufs_startup);" in shim
    assert "drivers/PlanckUfs" in shim
    assert "PLANCK_UFS_STREAM_ID" in core
    assert "0x0100U" in core
    assert "0x000fU" in core
    assert "PlanckUfsBlock" in patch
    assert "Internal UFS" in readme


def main():
    check_integration()
    command = compiler_command()
    with tempfile.TemporaryDirectory(prefix="planck-ufs-core-") as temp:
        executable = Path(temp) / (
            "test-planck-ufs-core.exe" if os.name == "nt" else "test-planck-ufs-core"
        )
        compile_command = [
            *command,
            "-std=c11",
            "-O2",
            "-UNDEBUG",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-I",
            str(DRIVER),
            str(TEST),
            "-o",
            str(executable),
        ]
        if os.name != "nt" and os.environ.get("PLANCK_NO_SANITIZERS") != "1":
            compile_command[1:1] = ["-fsanitize=address,undefined"]
        subprocess.run(compile_command, check=True)
        subprocess.run([str(executable)], check=True)
    print("planck UFS integration tests: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
