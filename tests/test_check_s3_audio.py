import asyncio
from contextlib import redirect_stderr
import io
from pathlib import Path
import struct
import subprocess
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch
import wave

from tools.check_s3 import UUID_STEM, main
from tools.check_s3_audio import RecordingCheckError, find_ffmpeg, verify_decoded_audio, verify_ogg, verify_recording


def page(sequence, flags, payload, samples=0, lacing=None):
    lacing = bytes((len(payload),)) if lacing is None else bytes(lacing)
    header = b"OggS\x00" + struct.pack("<BQIIIB", flags, samples, 0x4321, sequence, 0, len(lacing))
    result = bytearray(header + lacing + payload)
    crc = 0
    for value in result:
        crc ^= value << 24
        for _ in range(8):
            crc = ((crc << 1) ^ (0x04C11DB7 if crc >> 31 else 0)) & 0xFFFFFFFF
    struct.pack_into("<I", result, 22, crc)
    return result


def opus_head(pre_skip=0):
    return page(0, 2, b"OpusHead" + struct.pack("<BBHIhB", 1, 1, pre_skip, 48_000, 0, 0))


def recording(*, end_flags=4, end_samples=48_000, pre_skip=0):
    return (opus_head(pre_skip) +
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

    async def capture(self, toy, ffmpeg=None):
        messages = []
        await verify_recording(toy, toy, UUID_STEM, 1, self.output, ffmpeg=ffmpeg, report=messages.append)
        return messages

    async def test_records_the_new_clip_and_downloads_over_multiple_reads(self):
        toy = Toy(recording())
        messages = await self.capture(toy)
        self.assertEqual(self.output.read_bytes(), toy.content)
        self.assertTrue(any("仅验收传输与容器" in message for message in messages))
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

    async def test_ffmpeg_rejects_short_or_undecodable_streams_that_claim_one_second(self):
        ffmpeg = await asyncio.to_thread(find_ffmpeg)
        if ffmpeg is None:
            self.skipTest("FFmpeg needs to be on PATH for an actual decode")
        corrupt = opus_head() + page(1, 0, b"Invalid!") + page(2, 4, b"garbage codec payload", 48_000)
        for encoded, reason in ((recording(), "960，预期 48,000"), (corrupt, "无法解码")):
            with self.subTest(reason=reason):
                verify_ogg(encoded, 48_000)
                with self.assertRaisesRegex(RecordingCheckError, reason):
                    await self.capture(Toy(encoded), ffmpeg)
                self.assertFalse(self.output.exists())

    async def test_ffmpeg_accepts_a_continued_packet_with_preskip_and_end_trim(self):
        ffmpeg = await asyncio.to_thread(find_ffmpeg)
        if ffmpeg is None:
            self.skipTest("FFmpeg needs to be on PATH for an actual decode")
        # One 20 ms Opus frame padded so its packet needs a continued Ogg page.
        split_packet = b"\xfb\x41\xff\x01\xff\xfe" + bytes(255)
        silence = b"\xf8\xff\xfe" * 50
        content = (opus_head(312) + page(1, 0, b"OpusTags" + bytes(8)) +
                   page(2, 0, split_packet[:255], (1 << 64) - 1, (255,)) +
                   page(3, 5, split_packet[255:] + silence, 48_312, (len(split_packet) - 255, *([3] * 50))))
        messages = await self.capture(Toy(content), ffmpeg)
        self.assertEqual(self.output.read_bytes(), content)
        self.assertTrue(any("经 FFmpeg 解码确认 48,000 个实际样本" in message for message in messages))


class DecoderUnitTests(unittest.TestCase):
    def test_ffmpeg_override_is_validated_before_bluetooth(self):
        with TemporaryDirectory() as temporary:
            output = Path(temporary) / "recording.opus"
            missing = Path(temporary) / "missing.exe"
            stderr = io.StringIO()
            with redirect_stderr(stderr), patch("tools.check_s3.check_ble") as ble:
                with self.assertRaises(SystemExit) as failure:
                    main(["--record-test", "1", "--output", str(output), "--ffmpeg", str(missing)])
                self.assertEqual(failure.exception.code, 2)
                ble.assert_not_called()
            self.assertIn("指定的 FFmpeg 无法运行", stderr.getvalue())
            self.assertFalse(output.exists())

    def test_wave_samples_and_format_are_checked_without_downmix_or_resampling(self):
        for channels, rate, frames, expected_error in ((1, 48_000, 3, None), (1, 48_000, 2, "样本数不符"),
                                                       (2, 48_000, 3, "单声道"), (1, 24_000, 3, "48 kHz")):
            with self.subTest(channels=channels, rate=rate, frames=frames):
                pcm = io.BytesIO()
                with wave.open(pcm, "wb") as wav:
                    wav.setparams((channels, 2, rate, 0, "NONE", "not compressed"))
                    wav.writeframes(bytes(channels * 2 * frames))
                reply = subprocess.CompletedProcess([], 0, stdout=pcm.getvalue(), stderr=b"")
                with patch("tools.check_s3_audio.subprocess.run", return_value=reply) as invoke:
                    if expected_error:
                        with self.assertRaisesRegex(RecordingCheckError, expected_error):
                            verify_decoded_audio("ffmpeg", b"data", 3)
                    else:
                        verify_decoded_audio("ffmpeg", b"data", 3)
                    command, = invoke.call_args.args
                    self.assertNotIn("-ac", command)
                    self.assertNotIn("-ar", command)
                    self.assertIn("-xerror", command)
                    self.assertIn("-fs", command)
                    self.assertEqual(invoke.call_args.kwargs["timeout"], 20)

    def test_granule_counts_pre_skip_without_forgetting_eos(self):
        verify_ogg(recording(pre_skip=312, end_samples=48_312), 48_000)
        with self.assertRaisesRegex(RecordingCheckError, "样本数"):
            verify_ogg(recording(pre_skip=312), 48_000)


if __name__ == "__main__":
    unittest.main()
