#!/usr/bin/env python3
"""Build the planck WCN3990 bring-up archive (build/planck-wifi/libPlanckWifi.a).

The archive contains only repository source. Firmware is read at runtime from
the USB ESP and is never embedded in the kernel or build artifacts.
"""
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/planck-wifi'
OUT.mkdir(parents=True, exist_ok=True)

RECIPE_PATH = (
    ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/'
    'bsd_init.o.json'
)
try:
    recipe = json.loads(RECIPE_PATH.read_text().strip().rstrip(','))
except OSError as error:
    sys.exit(f'Missing XNU compile recipe {RECIPE_PATH}: {error}')

driver_dir = ROOT / 'drivers/PlanckWifi'
sources = [
    driver_dir / 'PlanckWifiCore.c',
    driver_dir / 'PlanckWifiW4Core.c',
    driver_dir / 'PlanckWifi.c',
]
for source in sources:
    if not source.is_file():
        sys.exit(f'Missing planck Wi-Fi source: {source}')


def find_tool(name, compiler_path):
    for candidate in (
        Path(compiler_path).parent / name,
        Path('/opt/homebrew/opt/llvm/bin') / name,
        Path('/usr/local/opt/llvm/bin') / name,
        Path('/opt/unixnu-linux/llvm/bin') / name,
    ):
        if candidate.is_file():
            return str(candidate)
    found = shutil.which(name)
    if found:
        return found
    sys.exit(f'missing tool: {name}')


objects = []
for source in sources:
    obj = OUT / f'{source.stem}.o'
    command = []
    index = 0
    arguments = recipe['arguments']
    while index < len(arguments):
        value = arguments[index]
        if value == recipe['file']:
            command.append(str(source))
        elif value == '-o':
            command.extend(['-o', str(obj)])
            index += 1
        elif value in ('-MF', '-MJ', '-MT'):
            index += 1
        elif value == '-Xclang' and index + 1 < len(arguments) and \
                arguments[index + 1].startswith('-W'):
            index += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP'):
            command.append(value)
        index += 1
    command.extend([
        '-I', str(driver_dir),
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-I', str(ROOT / '.cache/xnu-work/iokit'),
        '-I', str(ROOT / '.cache/xnu-work/bsd'),
        '-I', str(ROOT / '.cache/xnu-work/libkern'),
        '-I', str(ROOT / '.cache/xnu-work/pexpert'),
        '-Wall', '-Wextra', '-Wno-unused-parameter',
        '-Wno-incompatible-sysroot', '-Wno-missing-field-initializers',
        '-Wno-c99-designator',
        '-mgeneral-regs-only',
    ])
    result = subprocess.run(
        command, cwd=recipe['directory'], capture_output=True, text=True
    )
    if result.returncode:
        sys.exit(f'{source}:\n{result.stderr[-5000:]}')
    objects.append(obj)

archive = OUT / 'libPlanckWifi.a'
archive.unlink(missing_ok=True)
compiler = recipe['arguments'][0]
ar = (['xcrun', 'ar'] if shutil.which('xcrun')
      else [find_tool('llvm-ar', compiler)])
subprocess.run([*ar, 'rcs', str(archive), *map(str, objects)], check=True)

print(f'planck wifi: {archive} ({len(objects)} objects, firmware external)')
