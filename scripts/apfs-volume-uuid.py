#!/usr/bin/env python3
"""Read or replace the UUID in every valid APFS volume superblock of a raw image."""

import argparse
import os
from pathlib import Path
import struct
import uuid

CHUNK_SIZE = 4 << 20
MAX_BLOCK_SIZE = 65536


def fletcher64(data):
    lo = hi = 0
    for (word,) in struct.iter_unpack("<I", data):
        lo = (lo + word) % 0xFFFFFFFF
        hi = (hi + lo) % 0xFFFFFFFF
    c0 = 0xFFFFFFFF - ((lo + hi) % 0xFFFFFFFF)
    c1 = 0xFFFFFFFF - ((lo + c0) % 0xFFFFFFFF)
    return struct.pack("<II", c0, c1)


def volume_superblocks(path):
    with path.open("rb") as stream:
        header = stream.read(40)
        if len(header) < 40 or header[32:36] != b"NXSB":
            raise ValueError(f"{path}: missing APFS container superblock")
        block_size = struct.unpack_from("<I", header, 36)[0]
        if (block_size < 4096 or block_size > MAX_BLOCK_SIZE or
                block_size & (block_size - 1) or path.stat().st_size % block_size):
            raise ValueError(f"{path}: invalid APFS block size {block_size}")
        stream.seek(0)
        header = stream.read(block_size)
        if fletcher64(memoryview(header)[8:]) != header[:8]:
            raise ValueError(f"{path}: invalid APFS container superblock checksum")

        block_offset = block_size
        while True:
            chunk = stream.read(CHUNK_SIZE)
            if not chunk:
                break
            if len(chunk) % block_size:
                raise ValueError(f"{path}: truncated APFS block at offset {block_offset}")
            for relative in range(0, len(chunk), block_size):
                block = memoryview(chunk)[relative:relative + block_size]
                if block[32:36] != b"APSB":
                    continue
                if fletcher64(block[8:]) != block[:8]:
                    continue
                identity = uuid.UUID(bytes=bytes(block[240:256]))
                yield block_offset + relative, identity
            block_offset += len(chunk)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--set", dest="new_uuid", type=lambda value: uuid.UUID(value),
                        help="replace the volume UUID in a generated raw APFS image")
    args = parser.parse_args()
    if not args.image.is_file():
        parser.error(f"not a regular file: {args.image}")

    try:
        copies = list(volume_superblocks(args.image))
    except ValueError as error:
        parser.error(str(error))
    identities = {identity for _, identity in copies}
    if len(identities) != 1:
        reason = "no valid APFS volume superblocks" if not copies else f"found {len(identities)} APFS volume UUIDs"
        parser.error(f"{args.image}: expected one APFS volume UUID, {reason}")
    old_uuid = identities.pop()

    if args.new_uuid and args.new_uuid != old_uuid:
        with args.image.open("rb") as stream:
            stream.seek(36)
            block_size = struct.unpack("<I", stream.read(4))[0]
        with args.image.open("r+b") as stream:
            for offset, identity in copies:
                if identity != old_uuid:
                    parser.error(f"{args.image}: inconsistent APFS volume UUID copies")
                stream.seek(offset)
                block = bytearray(stream.read(block_size))
                if (len(block) != block_size or block[32:36] != b"APSB" or
                        fletcher64(memoryview(block)[8:]) != block[:8] or
                        uuid.UUID(bytes=bytes(block[240:256])) != old_uuid):
                    parser.error(f"{args.image}: APFS superblock changed during update")
                block[240:256] = args.new_uuid.bytes
                block[:8] = fletcher64(memoryview(block)[8:])
                stream.seek(offset)
                stream.write(block)
            stream.flush()
            os.fsync(stream.fileno())
        try:
            copies = list(volume_superblocks(args.image))
        except ValueError as error:
            parser.error(str(error))
        if {identity for _, identity in copies} != {args.new_uuid}:
            parser.error(f"{args.image}: APFS UUID update did not verify")
        old_uuid = args.new_uuid

    print(str(old_uuid).upper())


if __name__ == "__main__":
    main()
