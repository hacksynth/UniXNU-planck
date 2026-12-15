#!/usr/bin/env python3
"""Extract exact prelinked IOBlockStorageDevice bindings from the planck 21H461 kernel."""
import json
from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path('/home/hacksynth/unixnu-kernel/out/planck/tree')
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
import native_prelink as np

source = ROOT / 'refer/IOStorageFamily'
out = ROOT / 'build/planck-shim'
out.mkdir(parents=True, exist_ok=True)
record = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))

obj_path = out / 'IOBlockStorageDevice-ref.o'
arguments = record['arguments']
cmd, idx = [], 0
while idx < len(arguments):
    v = arguments[idx]
    if v == record['file']:
        cmd.append(str(source / 'IOBlockStorageDevice.cpp'))
    elif v == '-o':
        cmd += ['-o', str(obj_path)]
        idx += 1
    elif v in ('-MF', '-MJ'):
        idx += 1
    elif v == '-Xclang' and idx + 1 < len(arguments) and arguments[idx + 1].startswith('-W'):
        idx += 1
    elif not v.startswith('-W') and v not in ('-MD', '-MP'):
        cmd.append(v)
    idx += 1
cmd += ['-I', str(ROOT / 'build/storage-abi/include'), '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-Wno-deprecated-declarations', '-Wno-c99-designator', '-Wno-reorder-init-list',
        '-Wno-unnecessary-virtual-specifier', '-Wno-deprecated-enum-enum-conversion']
subprocess.run(cmd, cwd=record['directory'], check=True)

obj = obj_path.read_bytes()
om = np.macho(obj)
sycmd = next(at for c, at, sz in om['commands'] if c == 2)
symoff, count, stroff, _ = struct.unpack_from('<4I', obj, sycmd + 8)
symbols = []
for i in range(count):
    ix, kind, _, _, value = struct.unpack_from('<IBBHQ', obj, symoff + i * 16)
    symbols.append((obj[stroff + ix:obj.index(b'\0', stroff + ix)].decode(), value, kind))
vtable = next(val for name, val, _ in symbols if name == '__ZTV20IOBlockStorageDevice')
end = min(val for name, val, kind in symbols if not kind & 0xe0 and kind & 0xe == 0xe and val > vtable)
relocs = {}
for seg in om['segments']:
    for sec in seg['sections']:
        if sec['va'] <= vtable < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<II', obj, sec['command_offset'] + 56)
            for i in range(rc):
                addr, word = struct.unpack_from('<II', obj, ro + i * 8)
                if word >> 27 & 1 and word >> 28 == 0 and word >> 25 & 3 == 3:
                    relocs[sec['va'] + addr] = symbols[word & 0xffffff][0]
methods = []
for at in range(vtable + 16, end, 8):
    if at not in relocs:
        break
    methods.append(relocs[at])
print(f'Reference methods: {len(methods)}, pure: {methods.count("___cxa_pure_virtual")}')

# Inspect the prelinked kernel.macho directly!
kernel_path = Path('/home/hacksynth/unixnu-kernel/out/planck/kernel/kernel.macho')
kernel = kernel_path.read_bytes()
native = np.macho(kernel)
exports = np.exports(kernel, native)
by_name = {name: va for va, names in exports.items() for name in names}

def read(va, length):
    at = np.backed_offset(native['segments'], va, length, len(kernel))
    return kernel[at:at + length]

# Find IOStorageFamily extents in prelinked kernel by scanning __PRELINK_DATA_CONST / __DATA_CONST
const_segs = [s for s in native['segments'] if 'DATA_CONST' in s['name'] or 'PRELINK' in s['name']]
# Actually scan all segments with va < 0xfffffff007000000 (prelinked kext region!)
found = []
for seg in native['segments']:
    for sec in seg['sections']:
        if sec['va'] >= 0xfffffff007000000 or sec['size'] < (len(methods) + 2) * 8:
            continue
        if 'const' not in sec['name'] and 'data' not in sec['name']:
            continue
        blob = read(sec['va'], sec['size'])
        for at in range(0, len(blob) - (len(methods) + 2) * 8 + 1, 8):
            if blob[at:at + 16] != bytes(16):
                continue
            ptrs = struct.unpack_from('<' + 'Q' * len(methods), blob, at + 16)
            if all(ptrs[i] == by_name[name] for i, name in enumerate(methods) if name in by_name):
                found.append((sec['va'] + at, ptrs))

print(f'Found vtables: {len(found)}')
assert len(found) == 1, f'Expected 1 vtable, got {len(found)}'
table, ptrs = found[0]
print(f'__ZTV20IOBlockStorageDevice = {table:#x}')

# Find constructor C2 in prelinked text (va < 0xfffffff007000000)
def rel_branch(addr, insn):
    imm = insn & 0x3ffffff
    if imm & 0x2000000:
        imm -= 0x4000000
    return addr + imm * 4

def adrp_add(addr, a, add):
    imm = ((a >> 5 & 0x7ffff) << 2) | (a >> 29 & 3)
    if imm & 0x100000:
        imm -= 0x200000
    return (addr & ~4095) + imm * 4096 + (add >> 10 & 4095)

# MetaClass getter is slot 7
fn7 = ptrs[7]
a, add, ret = struct.unpack('<3I', read(fn7, 12))
meta = adrp_add(fn7, a, add)
print(f'__ZN20IOBlockStorageDevice10gMetaClassE = {meta:#x}')

# Base destructor D2 is ptrs[0] - 4
d2 = ptrs[0] - 4
print(f'__ZN20IOBlockStorageDeviceD2Ev = {d2:#x}')

# Protected constructor C2
ctors = []
for seg in native['segments']:
    for sec in seg['sections']:
        if sec['va'] >= 0xfffffff007000000 or sec['name'] != '__text':
            continue
        tblob = read(sec['va'], sec['size'])
        for off in range(0, len(tblob) - 32, 4):
            words = struct.unpack_from('<8I', tblob, off)
            if (words[:2] != (0xa9bf7bfd, 0x910003fd) or words[2] & 0xfc000000 != 0x94000000 or
                words[3] & 0x9f00001f != 0x90000008 or words[4] & 0xffc003ff != 0x91000108 or
                words[5:] != (0xf9000008, 0xa8c17bfd, 0xd65f03c0)):
                continue
            addr = sec['va'] + off
            stored = adrp_add(addr + 12, words[3], words[4])
            if stored == table + 16:
                ctors.append(addr)

assert len(ctors) == 1, f'Expected 1 ctor, got {ctors}'
c2 = ctors[0]
print(f'__ZN20IOBlockStorageDeviceC2EPK11OSMetaClass = {c2:#x}')

bindings = {
    '__ZTV20IOBlockStorageDevice': table,
    '__ZN20IOBlockStorageDevice10gMetaClassE': meta,
    '__ZN20IOBlockStorageDeviceC2EPK11OSMetaClass': c2,
    '__ZN20IOBlockStorageDeviceD2Ev': d2,
}
for name, target in zip(methods, ptrs):
    if name not in by_name and name != '___cxa_pure_virtual':
        bindings[name] = target

print(f'Total IOBlockStorageDevice bindings: {len(bindings)}')
for k, v in sorted(bindings.items()):
    print(f'  {k}: {v:#x}')
