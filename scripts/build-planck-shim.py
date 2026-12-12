#!/usr/bin/env python3
"""Build the null platform-sleep hook used by this board's ArmCpu link."""
from pathlib import Path
import json
import subprocess

ROOT = Path(__file__).resolve().parents[1]
recipe = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
record = json.loads(recipe.read_text().strip().rstrip(','))
target = next(value for value in record['arguments'] if value.startswith('--target='))

output = ROOT / 'build/planck-shim'
output.mkdir(parents=True, exist_ok=True)
source = output / 'PlanckShim.c'
object_file = output / 'PlanckShim.o'
archive = output / 'libPlanckShim.a'
source.write_text('void (*arm64_platform_sleep_hook)(unsigned int);\n')

subprocess.run([
    record['arguments'][0], target, '-c', '-mkernel', '-O2', '-fno-builtin',
    '-fno-common', '-nostdlibinc', '-mgeneral-regs-only',
    str(source), '-o', str(object_file),
], check=True)
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, object_file], check=True)
print(f'planck shim: {archive}')
