#!/usr/bin/env python3
"""Read or replace the UUID in every valid APFS volume superblock of a raw image."""

import argparse
import os
from pathlib import Path
import struct
import uuid

CHUNK_SIZE = 4 << 20
MAX_BLOCK_SIZE = 65536
DBR_HEADER = struct.Struct("<8sIIQQ")
DBR_EXTENT = struct.Struct("<QQ")
DBR_MAX_INPUT = 256 * 1024**2
DBR_MAX_LOGICAL = 1024**4
PAGE_SIZE = 4096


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


def packed_volume_uuids(path):
    blob = path.read_bytes()
    if not DBR_HEADER.size <= len(blob) <= DBR_MAX_INPUT:
        raise ValueError(f"{path}: packed Data seed exceeds the 256 MiB format limit")
    magic, version, page_size, logical_size, count = DBR_HEADER.unpack_from(blob)
    if (magic != b"DBRDISK1" or version != 1 or page_size != PAGE_SIZE or
            not 0 < logical_size <= DBR_MAX_LOGICAL or logical_size % PAGE_SIZE or
            count > 65536 or count > (len(blob) - DBR_HEADER.size) // DBR_EXTENT.size):
        raise ValueError(f"{path}: invalid DBRDISK1 header")

    cursor = DBR_HEADER.size + DBR_EXTENT.size * count
    previous_end = 0
    extents = []
    for index in range(count):
        offset, length = DBR_EXTENT.unpack_from(blob, DBR_HEADER.size + DBR_EXTENT.size * index)
        if (not length or (offset | length) % PAGE_SIZE or offset < previous_end or
                offset > logical_size or length > logical_size - offset or length > len(blob) - cursor):
            raise ValueError(f"{path}: invalid DBRDISK1 extent {index}")
        extents.append((offset, memoryview(blob)[cursor:cursor + length]))
        previous_end = offset + length
        cursor += length
    if cursor != len(blob):
        raise ValueError(f"{path}: trailing DBRDISK1 bytes")

    first = next((data for offset, data in extents if offset == 0), None)
    if first is None or len(first) < PAGE_SIZE or first[32:36] != b"NXSB":
        raise ValueError(f"{path}: packed seed does not start with an APFS container")
    block_size = struct.unpack_from("<I", first, 36)[0]
    if block_size != PAGE_SIZE or fletcher64(first[8:PAGE_SIZE]) != first[:8]:
        raise ValueError(f"{path}: invalid packed APFS container superblock")

    identities = set()
    for _, data in extents:
        for relative in range(0, len(data), block_size):
            block = data[relative:relative + block_size]
            if len(block) == block_size and block[32:36] == b"APSB" and fletcher64(block[8:]) == block[:8]:
                identities.add(uuid.UUID(bytes=bytes(block[240:256])))
    if len(identities) != 1:
        raise ValueError(f"{path}: expected one APFS volume UUID in packed extents, found {len(identities)}")
    return identities


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--set", dest="new_uuid", type=lambda value: uuid.UUID(value),
                        help="replace the volume UUID in a generated raw APFS image")
    parser.add_argument("--packed", action="store_true",
                        help="read a DBRDISK1 packed Data seed")
    args = parser.parse_args()
    if not args.image.is_file():
        parser.error(f"not a regular file: {args.image}")

    if args.packed:
        if args.new_uuid:
            parser.error("--set applies only to a raw APFS image")
        try:
            identities = packed_volume_uuids(args.image)
        except ValueError as error:
            parser.error(str(error))
        print(str(next(iter(identities))).upper())
        return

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
