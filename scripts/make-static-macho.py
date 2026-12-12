#!/usr/bin/env python3
"""Turn an ld64-produced arm64 executable into a static LC_UNIXTHREAD image.

XNU only treats an MH_EXECUTE without MH_DYLDLINK as a static executable, and
only LC_UNIXTHREAD gives it an entry point without dyld. ld64 always emits
MH_DYLDLINK, LC_LOAD_DYLINKER and LC_MAIN, so this rewrites the load-command
table in place: the segments and their file offsets stay, the dyld commands go,
and an arm64 thread state with sp = 0 (XNU allocates the default user stack)
enters the original LC_MAIN entry point.

    make-static-macho.py IN OUT [ENTRY_FILE_OFFSET]
"""
import struct
import sys

MH_MAGIC_64 = 0xFEEDFACF
LC_UNIXTHREAD = 0x5
LC_SEGMENT_64 = 0x19
LC_LOAD_DYLINKER = 0xE
LC_MAIN = 0x80000028
ARM_THREAD_STATE64 = 6
ARM_THREAD_STATE64_COUNT = 68
MH_NOUNDEFS = 0x1

DYLD_COMMANDS = {
    LC_LOAD_DYLINKER,
    LC_MAIN,
    0x80000034,  # LC_DYLD_CHAINED_FIXUPS
    0x80000033,  # LC_DYLD_EXPORTS_TRIE
    0xC, 0xD, 0x18 | 0x80000000, 0x1F | 0x80000000, 0x23 | 0x80000000,
    0x80000022,  # LC_DYLD_INFO_ONLY
}


def load_commands(data):
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, _ = struct.unpack_from('<IiiIIIII', data, 0)
    if magic != MH_MAGIC_64:
        raise SystemExit('not a 64-bit Mach-O')
    commands = []
    offset = 32
    for _ in range(ncmds):
        command, size = struct.unpack_from('<II', data, offset)
        if size < 8 or offset + size > len(data):
            raise SystemExit('bad load command size')
        commands.append((command, data[offset:offset + size]))
        offset += size
    if offset != 32 + sizeofcmds:
        raise SystemExit('sizeofcmds does not match the load commands')
    return cputype, cpusubtype, filetype, flags, commands


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    data = bytearray(open(sys.argv[1], 'rb').read())
    cputype, cpusubtype, filetype, flags, commands = load_commands(data)
    if filetype != 2:
        raise SystemExit('expected MH_EXECUTE')

    text_vmaddr = text_fileoff = None
    entry_off = None
    first_data = len(data)
    kept = []
    for command, raw in commands:
        if command == LC_SEGMENT_64:
            segname = raw[8:24].split(b'\0', 1)[0]
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<QQQQ', raw, 24)
            nsects = struct.unpack_from('<I', raw, 64)[0]
            if segname == b'__TEXT':
                text_vmaddr, text_fileoff = vmaddr, fileoff
            for index in range(nsects):
                section = 72 + index * 80
                if struct.unpack_from('<I', raw, section + 48)[0]:
                    first_data = min(first_data, struct.unpack_from('<I', raw, section + 48)[0])
        if command == LC_MAIN:
            entry_off = struct.unpack_from('<Q', raw, 8)[0]
        if command not in DYLD_COMMANDS:
            kept.append(raw)
    has_unixthread = any(command == LC_UNIXTHREAD for command, _ in commands)
    if text_vmaddr is None or (entry_off is None and not has_unixthread):
        raise SystemExit('missing __TEXT, LC_MAIN or LC_UNIXTHREAD')
    entry = text_vmaddr + entry_off - text_fileoff if entry_off is not None else None

    if has_unixthread:
        table = b''.join(kept)
    else:
        state = struct.pack('<34Q', *([0] * 29), 0, 0, 0, entry, 0)
        unixthread = struct.pack('<IIII', LC_UNIXTHREAD, 8 + 8 + len(state),
                                 ARM_THREAD_STATE64, ARM_THREAD_STATE64_COUNT) + state
        table = b''.join(kept) + unixthread
    new_end = 32 + len(table)
    if new_end > first_data:
        raise SystemExit(f'load commands ({new_end:#x}) would overlap the first section ({first_data:#x})')

    total = len(kept) + (0 if has_unixthread else 1)
    struct.pack_into('<IiiIIIII', data, 0, MH_MAGIC_64, cputype, cpusubtype, 2,
                     total, len(table), MH_NOUNDEFS, 0)
    data[32:32 + len(table)] = table
    data[32 + len(table):first_data] = bytes(first_data - 32 - len(table))
    open(sys.argv[2], 'wb').write(data)
    where = f'entry {entry:#x}' if entry is not None else 'existing LC_UNIXTHREAD'
    print(f'{sys.argv[2]}: {where}, {total} load commands, {len(data)} bytes')


if __name__ == '__main__':
    main()
