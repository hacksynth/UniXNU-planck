#!/usr/bin/env python3
"""Build the Adreno 630 kernel GPU driver archive (build/adreno740/libAdreno740.a) for planck (SDM850, iPadOS 17.7.11 / 21H461).

Compiles:
  - Upstream kits: ArmSmmu4K, AdrenoPM4, AdrenoFirmware
  - Generic A6xx NativeAdreno objects (drivers/Adreno630)
  - Planck Adreno 630 board driver (drivers/PlanckGpuProbe.cpp) + optional embedded firmware
  - Staged AGXAccelerator (IOAcceleratorES bound to scripts/data/ioaccelerator-base-abi.json)
"""
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/adreno740'
OUT.mkdir(parents=True, exist_ok=True)

_gh_ws = Path(os.environ['GITHUB_WORKSPACE']) if os.environ.get('GITHUB_WORKSPACE') else None


def find_file(rel_cands, extra=()):
    cands = []
    if _gh_ws is not None:
        for rel in rel_cands:
            cands.append(_gh_ws / 'device' / rel)
    for rel in rel_cands:
        cands.append(Path.home() / 'UniXNU-planck' / rel)
        cands.append(ROOT / rel)
        cands.append(ROOT.parent / 'UniXNU-planck' / rel)
    cands.extend(Path(p) for p in extra)
    return next((p for p in cands if p.is_file()), None)


def find_dir(rel_cands):
    cands = []
    if _gh_ws is not None:
        for rel in rel_cands:
            cands.append(_gh_ws / 'device' / rel)
    for rel in rel_cands:
        cands.append(Path.home() / 'UniXNU-planck' / rel)
        cands.append(ROOT / rel)
        cands.append(ROOT.parent / 'UniXNU-planck' / rel)
    return next((p for p in cands if p.is_dir()), None)


def find_tool(name, compiler_path):
    for cand in (
        Path(compiler_path).parent / name,
        Path('/opt/unixnu-linux/llvm/bin') / name,
        Path('/opt/homebrew/opt/llvm/bin') / name,
        Path('/usr/local/opt/llvm/bin') / name,
    ):
        if cand.is_file():
            return str(cand)
    found = shutil.which(name)
    if found:
        return found
    sys.exit(f'missing tool: {name}')


def emit_fw_array(macro, varname, path, expected_exact=None):
    if path is None:
        return [
            f'#define {macro} 0',
            f'static const uint8_t {varname}[4] = {{0, 0, 0, 0}};',
        ]
    data = path.read_bytes()
    if expected_exact is not None and len(data) != expected_exact:
        sys.exit(f'{path}: expected {expected_exact} bytes, got {len(data)}')
    lines = [
        f'#define {macro} 1',
        f'static const uint8_t {varname}[{len(data)}] = {{',
    ]
    for off in range(0, len(data), 16):
        lines.append('    ' + ', '.join(f'0x{b:02x}' for b in data[off:off + 16]) + ',')
    lines.append('};')
    return lines


# 1. Generate PlanckA630Fw.h (embeds a630_gmu.bin, a630_sqe.fw, qcdxkmsuc850.mbn when present; stubs on CI)
_fw_env = Path(os.environ['PLANCK_FW_DIR']) if os.environ.get('PLANCK_FW_DIR') else None
fw_gmu = find_file(
    ['firmware/a630_gmu.bin'],
    ([str(_fw_env / 'a630_gmu.bin')] if _fw_env else []) +
    ['/home/hacksynth/Projects/planck-android/device/huawei/planck/firmware/qcom/a630_gmu.bin'],
)
fw_sqe = find_file(
    ['firmware/a630_sqe.fw'],
    ([str(_fw_env / 'a630_sqe.fw')] if _fw_env else []) +
    ['/home/hacksynth/Projects/planck-android/device/huawei/planck/firmware/qcom/a630_sqe.fw'],
)
fw_zap = find_file(
    ['firmware/qcdxkmsuc850.mbn'],
    ([str(_fw_env / 'qcdxkmsuc850.mbn'), str(_fw_env / 'sdm850/HUAWEI/AL09/qcdxkmsuc850.mbn')] if _fw_env else []) +
    ['/home/hacksynth/Projects/planck-android/device/huawei/planck/firmware/qcom/sdm850/HUAWEI/AL09/qcdxkmsuc850.mbn'],
)
fw_header = ['#pragma once', '#include <stdint.h>']
fw_header += emit_fw_array('PLANCK_HAVE_A630_GMU_FW', 'kPlanckA630GmuFw', fw_gmu, expected_exact=32768)
fw_header += emit_fw_array('PLANCK_HAVE_A630_SQE_FW', 'kPlanckA630SqeFw', fw_sqe)
fw_header += emit_fw_array('PLANCK_HAVE_A630_ZAP_FW', 'kPlanckA630ZapFw', fw_zap)
(OUT / 'PlanckA630Fw.h').write_text('\n'.join(fw_header) + '\n')

# 2. Locate driver sources & XNU compile recipes
driver_dir = find_dir(['drivers/Adreno630'])
if driver_dir is None:
    sys.exit('Missing drivers/Adreno630 directory')
probe_cpp = find_file(['drivers/PlanckGpuProbe.cpp'])
if probe_cpp is None:
    sys.exit('Missing drivers/PlanckGpuProbe.cpp')

kits_dir = Path(os.environ.get('ADRENO630_KITS', str(ROOT / 'kits')))
if not (kits_dir / 'ArmSmmu4K').is_dir():
    kits_dir = Path.home() / 'unixnu-kernel/kits'

c_recipe = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json').read_text().strip().rstrip(','))
cxx_recipe = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))

sources = [p for p in sorted((kits_dir / 'ArmSmmu4K').glob('ArmSmmu4K*.c')) if p.name != 'ArmSmmu4KStreams.c']
sources.append(driver_dir / 'ArmSmmu4KStreams.c')
sources += [kits_dir / 'AdrenoPM4' / 'AdrenoPM4.c']
sources += [kits_dir / 'AdrenoFirmware' / f'{n}.c' for n in ('AdrenoFirmware', 'AdrenoHfi', 'AdrenoHfiStartup', 'AdrenoHfiVotes')]
sources += [driver_dir / f'{n}.cpp' for n in (
    'NativeAdrenoGpuContext', 'NativeAdrenoSmmuContext', 'NativeAdrenoSmmuMemory',
    'NativeAdrenoMemory', 'NativeAdrenoCpu', 'NativeAdrenoVm', 'NativeAdrenoRing',
    'NativeAdrenoSubmit', 'NativeAdrenoTimer', 'NativeAdrenoUserClient', 'NativeAdrenoPublish',
    'NativeAdrenoCpInit', 'NativeAdrenoIrq', 'NativeAdrenoGmuContext', 'NativeAdrenoGmuMemory',
    'NativeAdrenoPreempt',
)]
sources.append(probe_cpp)

objects = []
for source in sources:
    recipe = c_recipe if source.suffix == '.c' else cxx_recipe
    obj = OUT / (source.stem + ('.kit.o' if source.suffix == '.c' else '.o'))
    cmd, i, args = [], 0, recipe['arguments']
    while i < len(args):
        v = args[i]
        if v == recipe['file']:
            cmd.append(str(source))
        elif v == '-o':
            cmd += ['-o', str(obj)]
            i += 1
        elif v in ('-MF', '-MJ', '-MT'):
            i += 1
        elif v == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif not v.startswith('-W') and v not in ('-MD', '-MP'):
            cmd.append(v)
        i += 1
    cmd += [
        '-I', str(OUT),
        '-I', str(kits_dir / 'AdrenoPM4'),
        '-I', str(kits_dir / 'ArmSmmu4K'),
        '-I', str(kits_dir / 'AdrenoFirmware'),
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-I', str(driver_dir),
        '-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-incompatible-sysroot',
        '-Wno-c99-designator', '-Wno-missing-field-initializers',
        '-Wno-missing-designated-field-initializers', '-Wno-reorder-init-list',
        '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier',
        '-mgeneral-regs-only',
    ]
    res = subprocess.run(cmd, cwd=recipe['directory'], capture_output=True, text=True)
    if res.returncode:
        sys.exit(f'{source}:\n{res.stderr[-3000:]}')
    objects.append(obj)

# 3. Compile staged AGXAccelerator (IOAcceleratorES bound to 21H461 prelinked IOGPUFamily)
plan_path = ROOT / 'scripts/data/ioaccelerator-base-abi.json'
if not plan_path.is_file():
    plan_path = Path.home() / 'unixnu-kernel/scripts/data/ioaccelerator-base-abi.json'
plan = json.loads(plan_path.read_text())
bindings = {
    '__ZN15IOAcceleratorESC2EPK11OSMetaClass': int(plan['protected_compatible_constructor_aliases'][0], 16),
    '__ZN15IOAcceleratorESD2Ev': int(plan['nondeleting_destructor'], 16),
    '__ZN15IOAcceleratorES10gMetaClassE': int(plan['metaclass'], 16),
}

compiler = cxx_recipe['arguments'][0]
accel_obj = OUT / 'NativeAdrenoAccelerator.o'
cmd, i, args = [], 0, cxx_recipe['arguments']
while i < len(args):
    v = args[i]
    if v == cxx_recipe['file']:
        cmd.append(str(driver_dir / 'NativeAdrenoAccelerator.cpp'))
    elif v == '-o':
        cmd += ['-o', str(accel_obj)]
        i += 1
    elif v in ('-MF', '-MJ', '-MT'):
        i += 1
    elif v == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
        i += 1
    elif not v.startswith('-W') and v not in ('-MD', '-MP'):
        cmd.append(v)
    i += 1
cmd += [
    '-I', str(ROOT / '.cache/xnu-work/osfmk'),
    '-I', str(ROOT / 'drivers'),
    '-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
    '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
    '-Wno-overloaded-virtual', '-Wno-missing-designated-field-initializers',
    '-mgeneral-regs-only',
]
res = subprocess.run(cmd, cwd=cxx_recipe['directory'], capture_output=True, text=True)
if res.returncode:
    sys.exit(f'NativeAdrenoAccelerator.cpp:\n{res.stderr[-3000:]}')

asm = OUT / 'original-bindings.S'
asm.write_text(''.join(f'.globl {name}\n.set {name}, {addr:#x}\n' for name, addr in sorted(bindings.items())))
bind_obj = OUT / 'original-bindings.o'
target = next((v for v in cxx_recipe['arguments'] if v.startswith('--target=')), '--target=arm64-apple-ios17.0')
subprocess.run([compiler, '-c', target, '-o', str(bind_obj), str(asm)], check=True)

late_obj = OUT / 'NativeAdrenoAccelerator.late.o'
subprocess.run([
    find_tool('llvm-objcopy', compiler),
    '--remove-section=__DATA,__mod_init_func',
    '--globalize-symbol=__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp',
    str(accel_obj), str(late_obj),
], check=True)

archive = OUT / 'libAdreno740.a'
archive.unlink(missing_ok=True)
ar_cmd = ['xcrun', 'ar'] if shutil.which('xcrun') else [find_tool('llvm-ar', compiler)]
nm_cmd = ['xcrun', 'nm'] if shutil.which('xcrun') else [find_tool('llvm-nm', compiler)]
subprocess.run([*ar_cmd, 'rcs', str(archive), *[str(o) for o in objects], str(late_obj), str(bind_obj)], check=True)

# 4. Verify internal symbol closure
nm_out = subprocess.check_output([*nm_cmd, '-gP', str(archive)], text=True).splitlines()
defined = {f.split()[0] for f in nm_out if len(f.split()) > 1 and f.split()[1] in 'TSDBC'}
undefined = {f.split()[0] for f in nm_out if len(f.split()) > 1 and f.split()[1] == 'U'}
missing = sorted(s for s in undefined - defined if re.search(r'NativeAdreno|native_adreno|ArmSmmu4K|AdrenoPM4|AdrenoHfi|AdrenoFirmware', s))
if missing:
    sys.exit('Unresolved Adreno/kit symbols: ' + ', '.join(missing))
required = (
    '_planck_gpu_probe_boot',
    '_NativeAdrenoGpuContextBringupRoutes',
    '_NativeAdrenoGpuContextBuffers',
    '_NativeAdrenoGpuContextVm',
    '_native_adreno_publish',
    '_native_adreno_accelerator_allocate',
    '__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp',
)
absent = [s for s in required if s not in defined]
if absent:
    sys.exit('Required definitions absent: ' + ', '.join(absent))
print(f'planck adreno630: {archive} ({len(objects) + 2} objects, fw gmu={int(fw_gmu is not None)} sqe={int(fw_sqe is not None)} zap={int(fw_zap is not None)})')
