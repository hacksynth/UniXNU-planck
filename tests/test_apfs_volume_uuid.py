import importlib.util
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid


SCRIPT = Path(__file__).resolve().parents[1] / "scripts/apfs-volume-uuid.py"
SPEC = importlib.util.spec_from_file_location("apfs_volume_uuid", SCRIPT)
APFS_UUID = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(APFS_UUID)


def make_apfs(identity, other_identity=None):
    block_size = 4096
    image = bytearray(block_size * 4)
    container = memoryview(image)[:block_size]
    container[32:36] = b"NXSB"
    struct.pack_into("<I", container, 36, block_size)
    container[:8] = APFS_UUID.fletcher64(container[8:])
    for index, volume_uuid in zip((1, 3), (identity, other_identity or identity)):
        block = memoryview(image)[index * block_size:(index + 1) * block_size]
        block[32:36] = b"APSB"
        block[240:256] = volume_uuid.bytes
        block[:8] = APFS_UUID.fletcher64(block[8:])
    return image


class ApfsVolumeUuidTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.directory = Path(self.temp.name)

    def tearDown(self):
        self.temp.cleanup()

    def test_reads_and_rewrites_every_volume_superblock(self):
        image = self.directory / "root.img"
        original = uuid.UUID("11111111-2222-3333-4444-555555555555")
        replacement = "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE"
        image.write_bytes(make_apfs(original))

        read = subprocess.run(
            [sys.executable, str(SCRIPT), str(image)],
            check=True, capture_output=True, text=True,
        )
        self.assertEqual(read.stdout.strip(), str(original).upper())
        changed = subprocess.run(
            [sys.executable, str(SCRIPT), "--set", replacement, str(image)],
            check=True, capture_output=True, text=True,
        )
        self.assertEqual(changed.stdout.strip(), replacement)
        self.assertEqual(
            {identity for _, identity in APFS_UUID.volume_superblocks(image)},
            {uuid.UUID(replacement)},
        )

    def test_reads_uuid_from_packed_data_seed(self):
        identity = uuid.UUID("39D4B77E-F0FE-4EED-892B-689A8044C777")
        image = make_apfs(identity)
        first_extent = image[:2 * 4096]
        packed = self.directory / "data.dbr"
        packed.write_bytes(
            struct.pack("<8sIIQQ", b"DBRDISK1", 1, 4096, len(image), 1)
            + struct.pack("<QQ", 0, len(first_extent))
            + first_extent
        )

        self.assertEqual(APFS_UUID.packed_volume_uuids(packed), {identity})

    def test_rejects_multiple_volume_uuids(self):
        image = self.directory / "ambiguous.img"
        image.write_bytes(make_apfs(
            uuid.UUID("11111111-2222-3333-4444-555555555555"),
            uuid.UUID("AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE"),
        ))

        result = subprocess.run(
            [sys.executable, str(SCRIPT), str(image)],
            capture_output=True, text=True,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("expected one APFS volume UUID", result.stderr)


if __name__ == "__main__":
    unittest.main()
