#!/usr/bin/env python3
"""Append an owner trust module (CDHashes from trust.json) to a 21H461 trustcache bundle.

Usage:
  python3 scripts/trust-append-module.py IN_BUNDLE OUT_BUNDLE TRUST_JSON
  python3 scripts/trust-append-module.py IN_BUNDLE OUT_BUNDLE CDHASH [CDHASH ...]

The original Apple trust modules stay byte-for-byte intact; one version-2 module
with the sorted 20-byte SHA-1 CDHashes is appended for AMFI runtime loading.
"""
import json
import struct
import sys
import uuid
from pathlib import Path


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    in_path = Path(sys.argv[1])
    out_path = Path(sys.argv[2])
    raw_args = sys.argv[3:]
    if len(raw_args) == 1 and Path(raw_args[0]).is_file():
        trust = json.loads(Path(raw_args[0]).read_text())
        hex_hashes = [trust[k] for k in ('cdhash', 'daemon_cdhash', 'turnip_cdhash') if trust.get(k)]
    else:
        hex_hashes = raw_args
    hashes = sorted({bytes.fromhex(h) for h in hex_hashes})
    if not hashes or not all(len(h) == 20 for h in hashes):
        sys.exit('Expected one or more 40-hex-character (20-byte) CDHashes')

    data = in_path.read_bytes()
    count = struct.unpack_from('<I', data)[0]
    starts = list(struct.unpack_from(f'<{count}I', data, 4)) + [len(data)]
    modules = [data[starts[i]:starts[i + 1]] for i in range(count)]

    ident = uuid.uuid5(uuid.NAMESPACE_URL, 'org.unixnu.owner:' + ''.join(h.hex() for h in hashes)).bytes
    modules.append(struct.pack('<I16sI', 2, ident, len(hashes)) + b''.join(h + bytes([2, 0, 0, 0]) for h in hashes))

    cursor, offsets = 4 + 4 * len(modules), []
    for mod in modules:
        offsets.append(cursor)
        cursor += len(mod)
    out_path.write_bytes(struct.pack(f'<{len(modules) + 1}I', len(modules), *offsets) + b''.join(modules))
    print(f'{out_path}: {count} -> {len(modules)} modules, appended {len(hashes)} CDHashes')


if __name__ == '__main__':
    main()
