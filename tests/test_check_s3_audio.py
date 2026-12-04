from pathlib import Path
import struct
from tempfile import TemporaryDirectory
import unittest

from tools.check_s3 import UUID_STEM
from tools.check_s3_audio import RecordingCheckError, verify_recording


def page(sequence, flags, payload, samples=0):
    header = bytearray(b"OggS\x00" + struct.pack("<BQIIIBB", flags, samples, 0x4321, sequence, 0, 1, len(payload)))
    result = header + payload
    crc = 0
    for value in result:
        crc ^= value << 24
        for _ in range(8):
            crc = ((crc << 1) ^ (0x04C11DB7 if crc >> 31 else 0)) & 0xFFFFFFFF
    struct.pack_into("<I", result, 22, crc)
    return result


def recording(*, end_flags=4, end_samples=48_000):
    return (page(0, 2, b"OpusHead" + struct.pack("<BBHIhB", 1, 1, 0, 48_000, 0, 0)) +
            page(1, 0, b"OpusTags" + bytes(8)) + page(2, end_flags, b"\xf8\xff\xfe", end_samples))


class Toy:
    def __init__(self, content):
        self.content = content
        self.writes = []
        self.phase = 0
        self.sample_count = 48_000
        self.statuses = iter(((0x71, 1, 41, 0), (0x73, 1, 41, 0), (0x71, 2, 42, 0)))

    def get_characteristic(self, uuid):
        assert uuid.startswith(UUID_STEM)
        return int(uuid[-4:], 16)

    async def write_gatt_char(self, characteristic, packet, *, response):
        assert response
        self.writes.append((characteristic, packet))

    async def read_gatt_char(self, characteristic, *, use_cached):
        assert not use_cached
        if characteristic == 2:
            return bytes((1, self.phase)) + bytes(15)
        if characteristic == 5:
            flags, count, latest_id, error = next(self.statuses)
            return struct.pack("<BBHIII", 1, flags, count, 50_000, latest_id, error)
        assert characteristic == 6
        _, request = self.writes[-1]
        if request[0] == 1:
            skip, = struct.unpack_from("<H", request, 1)
            return struct.pack("<II", 41 + skip, len(self.content))
        assert struct.unpack_from("<I", request, 1)[0] == 42
        if request[0] == 6:
            return struct.pack("<IIB3B", self.sample_count, 48_000, 2, 1, 2, 3)
        assert request[0] == 2
        offset, = struct.unpack_from("<I", request, 5)
        return self.content[offset:offset + 73]


class RecordingCheckTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.output = Path(self.enterContext(TemporaryDirectory())) / "new" / "capture.opus"

    async def capture(self, toy):
        await verify_recording(toy, toy, UUID_STEM, 1, self.output, report=lambda _: None)

    async def test_records_the_new_clip_and_downloads_over_multiple_reads(self):
        toy = Toy(recording())
        await self.capture(toy)
        self.assertEqual(self.output.read_bytes(), toy.content)
        self.assertEqual(toy.writes, [
            (1, b"\x01\x09\x01\x00"),
            (6, struct.pack("<BH", 1, 0)), (6, struct.pack("<BH", 1, 1)),
            (6, struct.pack("<BI", 6, 42)),
            (6, struct.pack("<BII", 2, 42, 0)), (6, struct.pack("<BII", 2, 42, 73)),
        ])

    async def test_crc_and_incomplete_end_page_never_publish_output(self):
        damaged = recording()
        damaged[-1] ^= 1
        for content, reason in ((damaged, "CRC"), (recording(end_flags=0), "结束页"),
                                (recording(end_samples=47_040), "样本数")):
            with self.subTest(reason=reason):
                with self.assertRaisesRegex(RecordingCheckError, reason):
                    await self.capture(Toy(content))
                self.assertFalse(self.output.exists())

    async def test_requires_idle_and_never_replaces_existing_output(self):
        toy = Toy(recording())
        toy.phase = 2
        with self.assertRaisesRegex(RecordingCheckError, "待机"):
            await self.capture(toy)
        self.assertEqual(toy.writes, [])
        self.output.parent.mkdir()
        self.output.write_bytes(b"keep")
        with self.assertRaisesRegex(RecordingCheckError, "已存在"):
            await self.capture(toy)
        self.assertEqual(self.output.read_bytes(), b"keep")

    async def test_wrong_duration_stops_before_download(self):
        toy = Toy(recording())
        toy.sample_count -= 960
        with self.assertRaisesRegex(RecordingCheckError, "样本数"):
            await self.capture(toy)
        self.assertEqual(toy.writes[-1], (6, struct.pack("<BI", 6, 42)))
        self.assertFalse(self.output.exists())


if __name__ == "__main__":
    unittest.main()
