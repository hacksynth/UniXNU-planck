#!/usr/bin/env python3
import struct, sys
from pathlib import Path
ROOT = Path('/home/hacksynth/unixnu-kernel/out/planck/tree')
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
import native_prelink as np

def get_vtable(path, sym_name):
    obj = Path(path).read_bytes()
    om = np.macho(obj)
    sy = next(at for c, at, sz in om['commands'] if c == 2)
    symoff, count, stroff, _ = struct.unpack_from('<4I', obj, sy + 8)
    syms = []
    for i in range(count):
        ix, kind, _, _, val = struct.unpack_from('<IBBHQ', obj, symoff + i * 16)
        syms.append((obj[stroff + ix:obj.index(b'\0', stroff + ix)].decode(), val, kind))
    vt = next(v for n, v, _ in syms if n == sym_name)
    relocs = {}
    for seg in om['segments']:
        for sec in seg['sections']:
            if sec['va'] <= vt < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<II', obj, sec['command_offset'] + 56)
                for i in range(rc):
                    addr, word = struct.unpack_from('<II', obj, ro + i * 8)
                    if word >> 27 & 1 and word >> 28 == 0 and word >> 25 & 3 == 3:
                        relocs[sec['va'] + addr] = syms[word & 0xffffff][0]
    slots = []
    for i in range(210):
        name = relocs.get(vt + 16 + i * 8)
        if not name:
            break
        slots.append(name)
    return slots

ref = get_vtable(ROOT / 'build/planck-shim/IOBlockStorageDevice-ref.o', '__ZTV20IOBlockStorageDevice')
mine = get_vtable(ROOT / 'build/planck-shim/PlanckShim.o', '__ZTV15PlanckXhciBlock')
print(f'ref slots={len(ref)} mine slots={len(mine)}')
for i in range(max(len(ref), len(mine))):
    r = ref[i] if i < len(ref) else '<END>'
    m = mine[i] if i < len(mine) else '<END>'
    if r != m:
        print(f'  slot {i:3d}: ref={r}  mine={m}')
