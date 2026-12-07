import asyncio
from contextlib import asynccontextmanager, redirect_stderr
from hashlib import sha256
import io
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, patch
import wave

from tools.check_s3 import CheckError, DEVICE_NAME, UUID_STEM, check_ble, main
from tools.check_s3_audio import (MIN_OFFLINE_RECORDING_SECONDS, OFFLINE_SAVE_GRACE, RecordingCheckError, find_ffmpeg,
                                  verify_decoded_audio, verify_ogg, verify_recording)
from tools.check_s3_inputs import NOSE_DOWN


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


def windowed_recording(frames=50, *, vendor_byte=b"x"):
    vendor = vendor_byte * 8500
    tags = b"OpusTags" + struct.pack("<I", len(vendor)) + vendor + bytes(4)
    segments, last = divmod(len(tags), 255)
    return (opus_head() + page(1, 0, tags, lacing=[255] * segments + [last]) +
            page(2, 4, b"\xf8\xff\xfe" * frames, 960 * frames, [3] * frames))


class Toy:
    def __init__(self, content):
        self.content = content
        self.writes = []
        self.phase = 0
        self.sample_count = 48_000
        self.block_size = 73
        self.fingerprint_reply = struct.pack("<BII", 1, 42, len(content)) + sha256(content).digest()
        self.directory_marker = None
        self.directory_reads = 0
        self.has_mic_faults = False
        self.cursor_reply = struct.pack("<II", 42, len(content))
        self.statuses = iter(((0x71, 1, 41, 0), (0x73, 1, 41, 0), (0x71, 2, 42, 0)))

    def get_characteristic(self, uuid):
        assert uuid.startswith(UUID_STEM)
        characteristic = int(uuid[-4:], 16)
        if characteristic == 0x0C and not self.has_mic_faults:
            return None
        return None if characteristic == 0x14 and self.directory_marker is None else characteristic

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
        if characteristic == 0x14:
            self.directory_reads += 1
            if isinstance(self.directory_marker, Exception):
                raise self.directory_marker
            return self.directory_marker
        assert characteristic == 6
        _, request = self.writes[-1]
        if request[0] == 1:
            skip, = struct.unpack_from("<H", request, 1)
            return struct.pack("<II", 41 + skip, len(self.content))
        if request[0] == 8:
            assert request == struct.pack("<BI", 8, 41)
            if isinstance(self.cursor_reply, Exception):
                raise self.cursor_reply
            return self.cursor_reply
        assert struct.unpack_from("<I", request, 1)[0] == 42
        if request[0] == 6:
            return struct.pack("<IIB3B", self.sample_count, 48_000, 2, 1, 2, 3)
        if request[0] == 7:
            assert request == struct.pack("<BI", 7, 42)
            return self.fingerprint_reply
        assert request[0] == 2
        offset, = struct.unpack_from("<I", request, 5)
        return self.content[offset:offset + self.block_size]


class WindowToy(Toy):
    def __init__(self, content, *, fault=None, fault_offset=0):
        super().__init__(content)
        self.fault = fault
        self.fault_offset = fault_offset
        self.tokens = []
        self.actions = []
        self.is_connected = True
        self.statuses = iter(((0x71, 1, 41, 0), (0x71, 2, 42, 0)))

    def get_characteristic(self, uuid):
        characteristic = super().get_characteristic(uuid)
        if characteristic == 7 and self.fault == "missing characteristic":
            return None
        return characteristic

    async def start_notify(self, characteristic, callback):
        assert characteristic == 7
        self.actions.append("subscribe")
        self.callback = callback
        if self.fault == "subscribe":
            raise TimeoutError

    async def stop_notify(self, characteristic):
        assert characteristic == 7
        self.actions.append("unsubscribe")
        if self.fault == "cleanup":
            raise OSError("backend already invalidated the subscription")

    async def write_gatt_char(self, characteristic, packet, *, response):
        await super().write_gatt_char(characteristic, packet, response=response)
        if characteristic != 7:
            return
        op, clip_id, offset, token = struct.unpack("<BIIH", packet)
        assert op == 2 and clip_id == 42
        stale_token = self.tokens[-1] if self.tokens else (token - 1) & 0xFFFF
        self.tokens.append(token)
        self.callback(7, struct.pack("<HH", stale_token, 0xFFFF))
        if self.fault and offset == self.fault_offset:
            if self.fault == "disconnect":
                self.is_connected = False
            if self.fault in ("timeout", "disconnect"):
                self.callback(7, struct.pack("<HH", token, 0) + self.content[offset:offset + 157])
                return
            if self.fault == "write timeout":
                await asyncio.Future()
            if self.fault != "cleanup":
                malformed = {"offset": struct.pack("<HHB", token, 1, 1),
                             "header": struct.pack("<H", token),
                             "empty": struct.pack("<HH", token, 0),
                             "overflow": struct.pack("<HH", token, 0) + self.content[offset:] + b"\x00",
                             "error offset": struct.pack("<HH", token, 0xFFFF)}
                self.callback(7, malformed[self.fault])
                return
        window = self.content[offset:offset + 4096]
        for position in range(0, len(window), 157):
            self.callback(7, struct.pack("<HH", token, position) + window[position:position + 157])


class NoseToy(WindowToy):
    def __init__(self, content, fault=None):
        super().__init__(content)
        self.nose_fault = fault
        self.telemetry = {}
        self.unsubscribed = []
        self.messages = []
        self.last_hardware = self.hardware_packet(0, ready=self.nose_fault != "no nose")

    def get_characteristic(self, uuid):
        characteristic = super().get_characteristic(uuid)
        return None if characteristic == 1 else characteristic

    async def start_notify(self, characteristic, callback):
        if characteristic == 7:
            await super().start_notify(characteristic, callback)
        else:
            self.telemetry[characteristic] = callback

    async def stop_notify(self, characteristic):
        self.unsubscribed.append(characteristic)
        if characteristic == 7:
            await super().stop_notify(characteristic)
        else:
            del self.telemetry[characteristic]

    async def write_gatt_char(self, characteristic, packet, *, response):
        assert characteristic in (6, 7) and packet[0] in (1, 2, 3, 6, 7, 8), "no control, receipt, or delete writes"
        await super().write_gatt_char(characteristic, packet, response=response)

    async def read_gatt_char(self, characteristic, *, use_cached):
        assert not use_cached
        if characteristic == 2:
            return self.state_packet(flags=4 if self.nose_fault == "mock" else 0)
        if characteristic == 4:
            return self.last_hardware
        if characteristic == 5:
            return self.status_packet(flags=0xF1 if self.nose_fault == "USB busy" else 0x71)
        return await super().read_gatt_char(characteristic, use_cached=use_cached)

    @staticmethod
    def state_packet(*, phase=0, flags=0):
        return bytes((1, phase)) + bytes(8) + bytes((flags,)) + bytes(6)

    @staticmethod
    def hardware_packet(presses, *, down=False, ready=True):
        flags = (0x05 if ready else 0x01) | (NOSE_DOWN if down else 0)
        return struct.pack("<BBIIHHH", 1, flags, 48_000, 48_000, 42, (0xFFFF + presses) & 0xFFFF, 0)

    @staticmethod
    def status_packet(*, flags=0x71, clip_id=41, count=1, error=0):
        return struct.pack("<BBHIII", 1, flags, count, 50_000, clip_id, error)

    def emit(self, channel, data):
        if channel == 4:
            self.last_hardware = data
        self.telemetry[channel](channel, data)

    def saved(self, error=0):
        # The 0005 terminal notification can arrive before the GPIO1 release diagnostic.
        self.emit(5, self.status_packet(clip_id=42, count=2, error=error))
        self.emit(2, self.state_packet())

    def report(self, message):
        self.messages.append(message)
        if message.startswith("请在 20 秒内长按鼻键 1 秒"):
            if self.nose_fault == "guide":
                self.emit(4, self.hardware_packet(1))
                self.emit(2, self.state_packet(phase=1))
            elif self.nose_fault != "missing presses":
                self.emit(5, self.status_packet(flags=0x73))
                self.emit(2, self.state_packet(flags=0x20))
                if self.nose_fault != "web start":
                    self.emit(4, self.hardware_packet(1, down=True))
                    self.emit(4, self.hardware_packet(1))
        elif message.startswith("已确认开始录音") and self.nose_fault == "premature":
            self.saved()
        elif message.startswith("现在请长按鼻键 2 秒"):
            self.saved(error=0x107 if self.nose_fault == "capture fault" else 0)
            if self.nose_fault != "web stop":
                self.emit(4, self.hardware_packet(3 if self.nose_fault == "extra stop press" else 2))


class AutomaticNoseToy(NoseToy):
    def report(self, message):
        super().report(message)
        if not message.startswith("已确认开始录音") or self.nose_fault in ("premature", "no save"):
            return
        if self.nose_fault == "extra stop press":
            self.emit(4, self.hardware_packet(2, down=True))
            return

        def finish_recording():
            if self.nose_fault == "delayed counter":
                self.last_hardware = self.hardware_packet(2)
            self.emit(5, self.status_packet(flags=0x75))
            self.saved(error=0x107 if self.nose_fault == "capture fault" else 0)

        delay = 0.29 if self.nose_fault == "late report" else 0.16
        asyncio.get_running_loop().call_later(delay, finish_recording)


def transfer_offsets(toy, channel):
    return [struct.unpack_from("<I", packet, 5)[0] for characteristic, packet in toy.writes
            if characteristic == channel and packet[0] == 2]


def recording_reconnect(first, second, output, actions):
    second.statuses = iter(((0x71, 2, 42, 0),))

    @asynccontextmanager
    async def connect_again():
        assert not output.exists(), "a checkpoint cannot publish a partial recording"
        assert first.is_connected, "the reconnect context owns the link transition"
        if "subscribe" in first.actions:
            assert first.actions == ["subscribe", "unsubscribe"], "release the old window before disconnecting"
        actions.append("disconnect")
        first.is_connected = False
        actions.append("connect")
        try:
            yield second, second
        finally:
            second.is_connected = False
            actions.append("close")

    return connect_again


class RecordingCheckTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.output = Path(self.enterContext(TemporaryDirectory())) / "new" / "capture.opus"

    async def capture(self, toy, ffmpeg=None, *, transfer_mode="block", reconnect=None, require_fingerprint=False):
        messages = []
        await verify_recording(toy, toy, UUID_STEM, 1, self.output, ffmpeg=ffmpeg,
                               transfer_mode=transfer_mode, report=messages.append, reconnect=reconnect,
                               require_fingerprint=require_fingerprint)
        return messages

    def assert_only_window_data(self, toy):
        self.assertFalse(any(characteristic == 6 and packet[0] == 2 for characteristic, packet in toy.writes))

    async def test_records_the_new_clip_and_downloads_over_multiple_reads(self):
        toy = Toy(recording())
        messages = await self.capture(toy)
        self.assertEqual(self.output.read_bytes(), toy.content)
        self.assertTrue(any("仅验收传输与容器" in message for message in messages))
        self.assertTrue(any("0006 分块读取" in message for message in messages))
        self.assertEqual(toy.writes, [
            (1, b"\x01\x09\x01\x00"),
            (6, struct.pack("<BH", 1, 0)), (6, struct.pack("<BH", 1, 1)),
            (6, struct.pack("<BI", 6, 42)),
            (6, struct.pack("<BII", 2, 42, 0)), (6, struct.pack("<BII", 2, 42, 73)),
        ])

    async def test_cursor_directory_uses_one_exact_lookup_on_each_link(self):
        content = recording()
        first, second = WindowToy(content), WindowToy(content)
        first.directory_marker = second.directory_marker = bytearray(b"\x01")
        actions = []
        await self.capture(first, reconnect=recording_reconnect(first, second, self.output, actions))
        for toy in (first, second):
            self.assertEqual(toy.directory_reads, 1)
            queries = [packet for channel, packet in toy.writes if channel == 6 and packet[0] in (1, 8)]
            self.assertEqual(queries, [struct.pack("<BI", 8, 41)])
        self.assertEqual(actions, ["disconnect", "connect", "close"])
        self.assertEqual(self.output.read_bytes(), content)

    async def test_invalid_cursor_pages_fail_before_metadata_without_legacy_fallback(self):
        content = recording()
        valid = struct.pack("<II", 42, len(content))
        for reply, message in (
            (b"", "找不到录音编号 42"),
            (struct.pack("<II", 43, len(content)), "找不到录音编号 42"),
            (valid[:-1], "目录长度异常"),
            (bytes(520), "目录长度异常"),
            (struct.pack("<II", 41, len(content)) + valid, "超出游标范围"),
            (valid + valid, "未严格递增"),
            (valid + struct.pack("<IIII", 44, 1, 43, 1), "未严格递增"),
            (valid + struct.pack("<II", 43, 0), "文件长度异常"),
            (valid + struct.pack("<II", 43, 0xFFFFFFFF), "文件长度异常"),
            (OSError("Protocol Error 0x13"), "按编号读取录音目录失败.*Protocol Error"),
        ):
            with self.subTest(message=message, reply=repr(reply)[:80]):
                toy = Toy(content)
                toy.directory_marker = b"\x01"
                toy.cursor_reply = reply
                with self.assertRaisesRegex(RecordingCheckError, message):
                    await self.capture(toy)
                self.assertEqual([packet for channel, packet in toy.writes if channel == 6],
                                 [struct.pack("<BI", 8, 41)])
                self.assertFalse(self.output.exists())

    async def test_present_but_unreadable_or_unknown_directory_marker_does_not_fall_back(self):
        for marker, message in ((b"", "0014 版本或长度无效"), (b"\x02", "0014 版本或长度无效"),
                                (OSError("read failed"), "0014 失败.*read failed")):
            with self.subTest(marker=marker):
                toy = Toy(recording())
                toy.directory_marker = marker
                with self.assertRaisesRegex(RecordingCheckError, message):
                    await self.capture(toy)
                self.assertEqual(toy.directory_reads, 1)
                self.assertFalse(any(channel == 6 for channel, _ in toy.writes))
                self.assertFalse(self.output.exists())

    async def test_required_fingerprint_is_checked_in_both_transfer_modes_before_download(self):
        query = (6, struct.pack("<BI", 7, 42))
        for mode, channel in (("block", 6), ("window", 7)):
            with self.subTest(mode=mode):
                toy = WindowToy(recording())
                messages = await self.capture(toy, transfer_mode=mode, require_fingerprint=True)
                first_read = next(i for i, (ch, packet) in enumerate(toy.writes) if ch == channel and packet[0] == 2)
                self.assertLess(toy.writes.index(query), first_read)
                self.assertEqual(toy.writes.count(query), 1)
                self.assertIn("已核对录音 42 的完整文件 SHA-256 指纹。", messages)
                self.assertEqual(self.output.read_bytes(), toy.content)
                self.output.unlink()

    async def test_required_fingerprint_rejects_missing_or_malformed_frames_before_audio_reads(self):
        content = recording()
        good = struct.pack("<BII", 1, 42, len(content)) + sha256(content).digest()
        wrong_id = struct.pack("<BII", 1, 43, len(content)) + good[9:]
        wrong_size = struct.pack("<BII", 1, 42, len(content) + 1) + good[9:]
        for packet, message in ((b"", "旧版固件"), (good[:-1], "预期 41 字节"), (good + b"\x00", "预期 41 字节"),
                                (b"\x02" + good[1:], "指纹版本无效"), (wrong_id, "编号或大小与目录不符"),
                                (wrong_size, "编号或大小与目录不符")):
            with self.subTest(message=message, reply=packet[:9]):
                toy = WindowToy(content)
                toy.fingerprint_reply = packet
                with self.assertRaisesRegex(RecordingCheckError, message):
                    await self.capture(toy, transfer_mode="window", require_fingerprint=True)
                self.assertEqual(transfer_offsets(toy, 6), [])
                self.assertEqual(transfer_offsets(toy, 7), [])
                self.assertEqual(toy.actions, ["subscribe", "unsubscribe"])
                self.assertFalse(self.output.exists())

    async def test_legacy_gatt_rejection_identifies_that_the_fingerprint_cannot_be_verified(self):
        toy = Toy(recording())
        write = toy.write_gatt_char

        async def reject_fingerprint(characteristic, packet, *, response):
            await write(characteristic, packet, response=response)
            if characteristic == 6 and packet[0] == 7:
                raise OSError("Protocol Error 0x13")

        with patch.object(toy, "write_gatt_char", side_effect=reject_fingerprint):
            with self.assertRaisesRegex(RecordingCheckError, "SHA-256 指纹失败，旧版固件.*Protocol Error 0x13"):
                await self.capture(toy, require_fingerprint=True)
        self.assertEqual(transfer_offsets(toy, 6), [])
        self.assertFalse(self.output.exists())

    async def test_valid_ogg_with_a_different_full_digest_never_decodes_or_exports(self):
        known = windowed_recording(vendor_byte=b"y")
        toy = WindowToy(windowed_recording())
        self.assertEqual(len(known), len(toy.content))
        verify_ogg(toy.content, toy.sample_count)
        toy.fingerprint_reply = toy.fingerprint_reply[:9] + sha256(known).digest()
        with (patch("tools.check_s3_audio.verify_ogg", wraps=verify_ogg) as container_check,
              patch("tools.check_s3_audio.verify_decoded_audio") as decoder):
            with self.assertRaisesRegex(RecordingCheckError, "完整文件与设备返回的 SHA-256 指纹不符"):
                await self.capture(toy, ffmpeg="unused", transfer_mode="window", require_fingerprint=True)
        container_check.assert_not_called()
        decoder.assert_not_called()
        self.assertFalse(self.output.exists())

    async def test_reconnect_block_mode_checks_prefix_and_reads_suffix_on_the_new_link(self):
        content = recording()
        first, second = WindowToy(content), WindowToy(content)
        actions = []
        await self.capture(first, reconnect=recording_reconnect(first, second, self.output, actions))
        self.assertEqual(transfer_offsets(first, 6), [0])
        self.assertEqual(transfer_offsets(second, 6), [0, first.block_size])
        self.assertEqual(first.actions + second.actions, [])
        self.assertTrue(all(channel == 6 and packet[0] in (1, 2, 3, 6) for channel, packet in second.writes))
        self.assertEqual(actions, ["disconnect", "connect", "close"])
        self.assertEqual(self.output.read_bytes(), content)

    async def test_reconnect_window_mode_verifies_all_checkpoint_bytes_then_continues_at_4096(self):
        content = windowed_recording()
        first, second = WindowToy(content), WindowToy(content)
        actions = []
        await self.capture(first, transfer_mode="window",
                           reconnect=recording_reconnect(first, second, self.output, actions))
        self.assertEqual(transfer_offsets(first, 7), [0])
        self.assert_only_window_data(first)
        self.assertEqual(transfer_offsets(second, 6), list(range(0, 4096, second.block_size)))
        self.assertEqual(transfer_offsets(second, 7), [4096, 8192])
        self.assertEqual(second.actions, ["subscribe", "unsubscribe"])
        self.assertEqual(actions, ["disconnect", "connect", "close"])
        self.assertEqual(self.output.read_bytes(), content)

    async def test_required_fingerprint_reconnect_checks_both_links_without_rereading_prefix(self):
        for mode, channel, content in (("block", 6, recording()), ("window", 7, windowed_recording())):
            with self.subTest(mode=mode):
                first, second = WindowToy(content), WindowToy(content)
                actions = []
                messages = await self.capture(first, transfer_mode=mode, require_fingerprint=True,
                                              reconnect=recording_reconnect(first, second, self.output, actions))
                query = (6, struct.pack("<BI", 7, 42))
                self.assertEqual(first.writes.count(query), 1)
                self.assertEqual(second.writes.count(query), 1)
                offset = first.block_size if mode == "block" else 4096
                first_read = next(i for i, (ch, packet) in enumerate(second.writes) if ch == channel and packet[0] == 2)
                self.assertLess(second.writes.index(query), first_read)
                self.assertEqual(transfer_offsets(first, channel), [0])
                self.assertEqual(transfer_offsets(second, channel), [offset] if mode == "block" else [4096, 8192])
                if mode == "window":
                    self.assert_only_window_data(second)
                self.assertEqual(actions, ["disconnect", "connect", "close"])
                self.assertTrue(any("元数据和 SHA-256 指纹" in message for message in messages))
                self.assertEqual(self.output.read_bytes(), content)
                self.output.unlink()

    async def test_missing_or_changed_fingerprint_after_reconnect_blocks_tail_requests(self):
        for unavailable in (False, True):
            with self.subTest(unavailable=unavailable):
                first = WindowToy(windowed_recording())
                second = WindowToy(windowed_recording(vendor_byte=b"y"))
                self.assertEqual(len(first.content), len(second.content))
                if unavailable:
                    second.fingerprint_reply = b""
                actions = []
                message = "设备未提供.*SHA-256" if unavailable else "重连后录音 42 的 SHA-256 指纹有变化"
                with self.assertRaisesRegex(RecordingCheckError, message):
                    await self.capture(first, transfer_mode="window", require_fingerprint=True,
                                       reconnect=recording_reconnect(first, second, self.output, actions))
                self.assertIn((6, struct.pack("<BI", 7, 42)), second.writes)
                self.assertEqual(transfer_offsets(second, 6), [])
                self.assertEqual(transfer_offsets(second, 7), [])
                self.assertEqual(second.actions, [])
                self.assertEqual(actions, ["disconnect", "connect", "close"])
                self.assertFalse(self.output.exists())

    async def test_matching_fingerprints_on_each_link_do_not_replace_the_final_sha256_check(self):
        content = windowed_recording()
        other_tail = page(2, 4, b"\xf8\xff\xfe" * 49 + b"\xf8\xff\xfd", 48_000, [3] * 50)
        altered = content[:content.rindex(b"OggS")] + other_tail
        self.assertEqual(len(content), len(altered))
        verify_ogg(altered, 48_000)
        first, second = WindowToy(content), WindowToy(altered)
        second.fingerprint_reply = first.fingerprint_reply
        actions = []
        with self.assertRaisesRegex(RecordingCheckError, "完整文件与设备返回的 SHA-256 指纹不符"):
            await self.capture(first, transfer_mode="window", require_fingerprint=True,
                               reconnect=recording_reconnect(first, second, self.output, actions))
        self.assertEqual(transfer_offsets(second, 7), [4096, 8192])
        self.assertEqual(actions, ["disconnect", "connect", "close"])
        self.assertFalse(self.output.exists())

    async def test_reconnect_rejects_same_clip_id_size_and_duration_when_its_prefix_changed(self):
        first = WindowToy(windowed_recording())
        second = WindowToy(windowed_recording(vendor_byte=b"y"))
        self.assertEqual(len(first.content), len(second.content))
        verify_ogg(second.content, second.sample_count)
        actions = []
        with self.assertRaisesRegex(RecordingCheckError, "录音 42 的已接收内容有变化"):
            await self.capture(first, transfer_mode="window",
                               reconnect=recording_reconnect(first, second, self.output, actions))
        self.assertEqual(transfer_offsets(first, 7), [0])
        self.assertEqual(transfer_offsets(second, 6), list(range(0, 4096, second.block_size)))
        self.assertEqual(transfer_offsets(second, 7), [])
        self.assertEqual(actions, ["disconnect", "connect", "close"])
        self.assertFalse(self.output.exists())

    async def test_reconnect_rechecks_full_ogg_crc_before_export(self):
        content = windowed_recording()
        content[-1] ^= 1
        first, second = WindowToy(content), WindowToy(content)
        actions = []
        with self.assertRaisesRegex(RecordingCheckError, "CRC"):
            await self.capture(first, transfer_mode="window",
                               reconnect=recording_reconnect(first, second, self.output, actions))
        self.assertEqual(transfer_offsets(second, 7), [4096, 8192])
        self.assertEqual(actions, ["disconnect", "connect", "close"])
        self.assertFalse(self.output.exists())

    async def test_reconnect_rejects_a_clip_that_fits_in_one_transfer_unit(self):
        for mode, channel in (("block", 6), ("window", 7)):
            with self.subTest(mode=mode):
                first = WindowToy(recording())
                first.block_size = 512
                reconnect = Mock()
                with self.assertRaisesRegex(RecordingCheckError, "已在首次读取中收齐"):
                    await self.capture(first, transfer_mode=mode, reconnect=reconnect)
                reconnect.assert_not_called()
                self.assertEqual(transfer_offsets(first, channel), [0])
                self.assertFalse(self.output.exists())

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

    async def test_short_recording_with_capture_error_reports_the_new_saved_clip(self):
        toy = WindowToy(windowed_recording(frames=9))
        toy.sample_count = 9 * 960
        toy.statuses = iter(((0x71, 1, 41, 0x107), (0x73, 1, 41, 0), (0x71, 2, 42, 0x107)))
        verify_ogg(toy.content, toy.sample_count)
        with self.assertRaisesRegex(RecordingCheckError, "0x107.*录音编号 42.*上位机导出"):
            await self.capture(toy, transfer_mode="window")
        self.assertEqual(toy.writes, [(1, b"\x01\x09\x01\x00")])
        self.assertEqual(toy.actions, ["subscribe", "unsubscribe"])
        self.assertFalse(self.output.exists())

    async def test_complete_decodable_recording_still_fails_on_terminal_device_error(self):
        ffmpeg = await asyncio.to_thread(find_ffmpeg)
        if ffmpeg is None:
            self.skipTest("FFmpeg needs to be on PATH for an actual decode")
        toy = Toy(windowed_recording())
        toy.statuses = iter(((0x71, 1, 41, 0), (0x73, 1, 41, 0), (0x71, 2, 42, 0x108)))
        await asyncio.to_thread(verify_decoded_audio, ffmpeg, toy.content, 48_000)
        with self.assertRaisesRegex(RecordingCheckError, "0x108.*录音编号 42.*上位机导出"):
            await self.capture(toy, ffmpeg)
        self.assertEqual(toy.writes, [(1, b"\x01\x09\x01\x00")])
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

    async def test_window_transfer_validates_three_windows_and_ignores_old_tokens(self):
        toy = WindowToy(windowed_recording())
        with patch("tools.check_s3_audio.randbits", return_value=0xFFFE):
            messages = await self.capture(toy, transfer_mode="window")
        expected = [struct.pack("<BIIH", 2, 42, offset, token)
                    for offset, token in zip((0, 4096, 8192), (0xFFFF, 0, 1))]
        self.assertEqual([packet for characteristic, packet in toy.writes if characteristic == 7], expected)
        self.assert_only_window_data(toy)
        self.assertEqual(toy.actions, ["subscribe", "unsubscribe"])
        self.assertTrue(any("0007 窗口通知" in message for message in messages))
        self.assertEqual(self.output.read_bytes(), toy.content)

    async def test_window_transfer_without_asyncio_timeout_context_manager(self):
        if hasattr(asyncio, "timeout"):
            self.addCleanup(setattr, asyncio, "timeout", asyncio.timeout)
            del asyncio.timeout
        toy = WindowToy(recording())
        await self.capture(toy, transfer_mode="window")
        self.assertEqual(self.output.read_bytes(), toy.content)

    async def test_window_reports_python_310_asyncio_timeout(self):
        class LegacyAsyncioTimeout(Exception):
            pass

        toy = WindowToy(recording())
        original_write = toy.write_gatt_char

        async def write(characteristic, packet, *, response):
            if characteristic == 7:
                raise LegacyAsyncioTimeout
            await original_write(characteristic, packet, response=response)

        toy.write_gatt_char = write
        with patch.object(asyncio, "TimeoutError", LegacyAsyncioTimeout):
            with self.assertRaisesRegex(RecordingCheckError, "等待 0007 窗口超时.*文件偏移 0"):
                await self.capture(toy, transfer_mode="window")
        self.assertEqual(toy.actions, ["subscribe", "unsubscribe"])
        self.assertFalse(self.output.exists())

    async def test_window_mode_missing_or_unsubscribable_characteristic_blocks_capture(self):
        for fault, message, actions in (("missing characteristic", "未提供 0007", []),
                                        ("subscribe", "订阅 0007.*超时", ["subscribe", "unsubscribe"])):
            with self.subTest(fault=fault):
                toy = WindowToy(recording(), fault=fault)
                with self.assertRaisesRegex(RecordingCheckError, message):
                    await self.capture(toy, transfer_mode="window")
                self.assertEqual(toy.actions, actions)
                self.assertEqual(toy.writes, [])
                self.assertFalse(self.output.exists())

    async def test_window_faults_on_second_request_never_downgrade_or_export(self):
        first = 4096
        for fault, message in (("header", "通知头不完整"), ("offset", "偏移或数据长度不符"),
                               ("empty", "偏移或数据长度不符"), ("overflow", "偏移或数据长度不符"),
                               ("error offset", "设备报告.*读取失败"), ("timeout", "等待 0007 窗口超时"),
                               ("write timeout", "等待 0007 窗口超时")):
            with self.subTest(fault=fault):
                toy = WindowToy(windowed_recording(), fault=fault, fault_offset=first)
                with patch("tools.check_s3_audio.GATT_TIMEOUT", 0.3):
                    with self.assertRaisesRegex(RecordingCheckError, f"{message}.*文件偏移 {first}"):
                        await self.capture(toy, transfer_mode="window")
                self.assertEqual(len(toy.tokens), 2)
                self.assert_only_window_data(toy)
                self.assertEqual(toy.actions, ["subscribe", "unsubscribe"])
                self.assertFalse(self.output.exists())

    async def test_window_disconnection_and_late_notifications_cannot_export(self):
        toy = WindowToy(windowed_recording(), fault="disconnect", fault_offset=4096)
        with patch("tools.check_s3_audio.GATT_TIMEOUT", 0.3):
            with self.assertRaisesRegex(RecordingCheckError, "蓝牙在 0007.*断开"):
                await self.capture(toy, transfer_mode="window")
        toy.is_connected = True
        toy.callback(7, struct.pack("<HH", toy.tokens[-1], 0) + toy.content[4096:8192])
        await asyncio.sleep(0)
        self.assertEqual(len(toy.tokens), 2)
        self.assert_only_window_data(toy)
        self.assertEqual(toy.actions, ["subscribe"])
        self.assertFalse(self.output.exists())

    async def test_window_crc_failure_keeps_recording_unpublished_and_disconnects(self):
        content = windowed_recording()
        content[-1] ^= 1
        toy = WindowToy(content, fault="cleanup")
        toy.connect = AsyncMock()
        toy.disconnect = AsyncMock()
        toy.services = SimpleNamespace(get_service=lambda uuid: toy)
        board = SimpleNamespace(name=DEVICE_NAME, address="test-board")
        advert = SimpleNamespace(local_name=DEVICE_NAME)
        bleak = ModuleType("bleak")
        bleak.BleakClient = Mock(return_value=toy)
        bleak.BleakScanner = SimpleNamespace(discover=AsyncMock(return_value={board.address: (board, advert)}))
        bleak_errors = ModuleType("bleak.exc")
        bleak_errors.BleakError = type("BleakError", (Exception,), {})
        with patch.dict(sys.modules, {"bleak": bleak, "bleak.exc": bleak_errors}), patch("sys.stdout", io.StringIO()):
            with self.assertRaisesRegex(CheckError, "CRC"):
                await check_ble(0, record_test=1, output=self.output, transfer_mode="window")
        toy.connect.assert_awaited_once()
        toy.disconnect.assert_awaited_once()
        self.assertEqual(toy.actions, ["subscribe", "unsubscribe"])
        self.assertFalse(self.output.exists())

    async def test_window_transfer_decodes_audio_before_export_with_ffmpeg(self):
        ffmpeg = await asyncio.to_thread(find_ffmpeg)
        if ffmpeg is None:
            self.skipTest("FFmpeg needs to be on PATH for an actual decode")
        with self.assertRaisesRegex(RecordingCheckError, "实际解码样本数不符"):
            await self.capture(WindowToy(recording()), ffmpeg, transfer_mode="window")
        self.assertFalse(self.output.exists())
        toy = WindowToy(windowed_recording())
        messages = await self.capture(toy, ffmpeg, transfer_mode="window")
        self.assertEqual(self.output.read_bytes(), toy.content)
        self.assertTrue(any("经 FFmpeg 解码确认 48,000 个实际样本" in message for message in messages))


class NoseRecordingCheckTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.output = Path(self.enterContext(TemporaryDirectory())) / "capture.opus"

    async def verify(self, toy, *, mode="block", ffmpeg=None, reconnect=None, require_fingerprint=False,
                     auto_stop=False):
        with patch.multiple("tools.check_s3_audio", NOSE_START_TIMEOUT=0.25, NOSE_REPORT_DELAY=0.2,
                            NOSE_MIN_RECORDING_TIME=0.06, NOSE_STOP_TIMEOUT=0.25):
            await verify_recording(toy, toy, UUID_STEM, None, self.output, ffmpeg=ffmpeg,
                                   transfer_mode=mode, report=toy.report, reconnect=reconnect,
                                   require_fingerprint=require_fingerprint, nose_auto_stop=auto_stop)

    async def test_automatic_stop_saves_exact_limit_and_verifies_board_fingerprint(self):
        toy = AutomaticNoseToy(windowed_recording(frames=8))
        toy.sample_count = 8 * 960
        with patch.multiple("tools.check_s3_audio", NOSE_RECORDING_LIMIT=0.16, NOSE_DURATION_MARGIN=0.07,
                            NOSE_AUTO_SAVE_MARGIN=0.2):
            await self.verify(toy, mode="window", require_fingerprint=True, auto_stop=True)
        self.assertIn("长按开始并自动停录", "\n".join(toy.messages))
        self.assertNotIn("现在请长按鼻键 2 秒", "\n".join(toy.messages))
        self.assertIn("SHA-256 指纹", "\n".join(toy.messages))
        self.assertEqual(toy.unsubscribed, [5, 4, 2, 7])
        self.assertEqual(self.output.read_bytes(), toy.content)

    async def test_automatic_stop_rejects_early_stop_extra_press_error_timeout_and_short_audio(self):
        failures = (("premature", "提前停止录音"), ("extra stop press", "额外鼻键按压"),
                    ("delayed counter", "额外鼻键按压"), ("capture fault", "0x107.*录音编号 42"),
                    ("no save", "未观察到设备自动停录"), ("late report", "无法确认设备按时停录"),
                    ("short duration", "自动停录保存了 0.14 秒"))
        with patch.multiple("tools.check_s3_audio", NOSE_RECORDING_LIMIT=0.16, NOSE_DURATION_MARGIN=0.07,
                            NOSE_AUTO_SAVE_MARGIN=0.2):
            for fault, message in failures:
                with self.subTest(fault=fault):
                    toy = AutomaticNoseToy(windowed_recording(frames=7), fault)
                    toy.sample_count = 7 * 960
                    with self.assertRaisesRegex(RecordingCheckError, message):
                        await self.verify(toy, mode="window", auto_stop=True)
                    self.assertFalse(self.output.exists())
                    self.assertEqual(transfer_offsets(toy, 7), [])

    async def test_physical_early_stop_downloads_in_either_mode_without_control_writes(self):
        for mode in ("block", "window"):
            with self.subTest(mode=mode):
                toy = NoseToy(windowed_recording())
                await self.verify(toy, mode=mode)
                self.assertIn("长按开始、长按提前停录", "\n".join(toy.messages))
                self.assertEqual(toy.unsubscribed, [5, 4, 2] + ([7] if mode == "window" else []))
                self.assertEqual(self.output.read_bytes(), toy.content)
                self.output.unlink()

    async def test_physical_nose_recording_reconnects_only_for_transfer(self):
        content = windowed_recording()
        first, second = NoseToy(content), WindowToy(content)
        actions = []
        await self.verify(first, mode="window", require_fingerprint=True,
                          reconnect=recording_reconnect(first, second, self.output, actions))
        self.assertIn("长按开始、长按提前停录", "\n".join(first.messages))
        self.assertEqual(first.unsubscribed, [5, 4, 2, 7])
        self.assertFalse(first.telemetry)
        self.assertEqual(transfer_offsets(first, 7), [0])
        self.assertEqual(transfer_offsets(second, 7), [4096, 8192])
        self.assertEqual(transfer_offsets(second, 6), [])
        fingerprint_query = (6, struct.pack("<BI", 7, 42))
        self.assertIn(fingerprint_query, first.writes)
        self.assertIn(fingerprint_query, second.writes)
        self.assertTrue(all(channel in (6, 7) for channel, _ in second.writes))
        self.assertEqual(actions, ["disconnect", "connect", "close"])
        self.assertEqual(self.output.read_bytes(), content)

    async def test_nose_recording_rejects_missing_physical_or_recording_evidence(self):
        for fault, message in (("mock", "需要实物外设"), ("no nose", "必须均已初始化"),
                               ("USB busy", "原声录音占用"), ("guide", "进入了引导"),
                               ("missing presses", "未观察到长按"), ("web start", "未观察到长按"),
                               ("premature", "在提示停录前"), ("extra stop press", "只按一次"),
                               ("web stop", "未观察到.*停录"), ("capture fault", "0x107.*录音编号 42")):
            with self.subTest(fault=fault):
                toy = NoseToy(recording(), fault)
                with self.assertRaisesRegex(RecordingCheckError, message):
                    await self.verify(toy, mode="window")
                self.assertEqual(toy.writes, [])
                self.assertFalse(toy.telemetry)
                self.assertEqual(toy.unsubscribed, [5, 4, 2, 7])
                self.assertFalse(self.output.exists())

    async def test_nose_recording_rejects_mismatched_duration_and_corruption_before_publish(self):
        wrong_duration = NoseToy(recording())
        wrong_duration.sample_count = 60 * 48_000
        with self.assertRaisesRegex(RecordingCheckError, "与长按提前停录的观测不符"):
            await self.verify(wrong_duration)
        self.assertFalse(self.output.exists())

        damaged = recording()
        damaged[-1] ^= 1
        with self.assertRaisesRegex(RecordingCheckError, "CRC"):
            await self.verify(NoseToy(damaged))
        self.assertFalse(self.output.exists())

    async def test_nose_window_recording_uses_ffmpeg_before_publish(self):
        ffmpeg = await asyncio.to_thread(find_ffmpeg)
        if ffmpeg is None:
            self.skipTest("FFmpeg needs to be on PATH for an actual decode")
        with self.assertRaisesRegex(RecordingCheckError, "实际解码样本数不符"):
            await self.verify(NoseToy(recording()), mode="window", ffmpeg=ffmpeg)
        self.assertFalse(self.output.exists())
        toy = NoseToy(windowed_recording())
        await self.verify(toy, mode="window", ffmpeg=ffmpeg, require_fingerprint=True)
        self.assertIn("SHA-256 指纹", "\n".join(toy.messages))
        self.assertIn("经 FFmpeg 解码确认 48,000 个实际样本", "\n".join(toy.messages))
        self.assertEqual(self.output.read_bytes(), toy.content)


class OfflineRecordingTests(unittest.IsolatedAsyncioTestCase):
    async def verify_offline(self, output, *, fault=None, transfer_mode="block", diagnostics="missing"):
        seconds = MIN_OFFLINE_RECORDING_SECONDS
        content = windowed_recording(frames=seconds * 50)
        original, reconnected = (WindowToy(content) for _ in range(2))
        original.address = "00:11:22:33:44:55"
        original.has_mic_faults = diagnostics != "missing"
        reconnected.address = original.address if fault != "address" else "55:44:33:22:11:00"
        reconnected.directory_marker = b"\x01"
        reconnected.sample_count = seconds * 48_000
        original.statuses = iter(((0x71, 1, 41, 0), (0x75 if fault == "saving" else 0x73, 1, 41, 0)))
        reconnected.statuses = iter(((0x71, 1 if fault == "missing clip" else 2, 42, 0x103 if fault == "saved error" else 0),))
        if fault == "digest":
            reconnected.fingerprint_reply = reconnected.fingerprint_reply[:9] + bytes(32)
        boot = b"thisboot"
        events = self.events = []
        self.clients = original, reconnected
        clock = 100.0
        original_read, reconnected_read = original.read_gatt_char, reconnected.read_gatt_char

        async def read_original(characteristic, *, use_cached):
            nonlocal clock
            self.assertTrue(original.is_connected and not use_cached)
            if characteristic == 0xA:
                events.append("original boot")
                return b"\x01\x00" + boot + bytes(6)
            if characteristic == 0x0C:
                if fault == "invalid capture packet" and original.writes:
                    return b"\x01\x04" + bytes(13)
                if fault == "capture capability lost" and original.writes:
                    return b"\x01\x01" + bytes(13)
                flags = 1
                if diagnostics == "capture flag":
                    flags |= 2
                    if original.writes and fault != "awaiting first packet":
                        flags |= 4
                return bytes((1, flags)) + bytes(13)
            if characteristic == 5 and original.writes and fault == "awaiting first packet":
                return struct.pack("<BBHIII", 1, 0x73, 1, 50_000, 41, 0)
            if characteristic == 2 and original.writes:
                events.append("capturing")
                clock += 0.25
                state = bytearray(17)
                state[0] = 1
                if diagnostics == "capture flag" and fault is None:
                    state[6:10] = bytes((100, 169, 203, 176))
                else:
                    state[6:10] = bytes((100, 255, 255, 255))
                state[10] = 0x20
                return state
            return await original_read(characteristic, use_cached=use_cached)

        async def disconnect():
            nonlocal clock
            events.append("disconnect")
            clock += seconds if fault == "late disconnect" else 0.25
            original.is_connected = fault == "no disconnect"

        async def wait_offline(deadline):
            nonlocal clock
            self.assertFalse(original.is_connected)
            self.assertEqual(deadline, 100.25 + seconds + OFFLINE_SAVE_GRACE)
            events.append("wait offline")
            clock = deadline
            if fault == "early reconnect":
                original.is_connected = True

        async def read_reconnected(characteristic, *, use_cached):
            self.assertGreaterEqual(clock, 100.25 + seconds + OFFLINE_SAVE_GRACE)
            if characteristic == 0xA:
                self.assertFalse(use_cached)
                events.append("reconnected boot")
                return b"\x01\x00" + (b"nextboot" if fault == "boot" else boot) + bytes(6)
            return await reconnected_read(characteristic, use_cached=use_cached)

        @asynccontextmanager
        async def reconnect():
            self.assertFalse(original.is_connected)
            self.assertGreaterEqual(clock, 100.25 + seconds + OFFLINE_SAVE_GRACE)
            events.append("reconnect")
            try:
                yield reconnected, reconnected
            finally:
                events.append("reconnect closed")

        original.read_gatt_char = read_original
        original.disconnect = disconnect
        reconnected.read_gatt_char = read_reconnected
        messages = []
        with patch("tools.check_s3_audio.monotonic", side_effect=lambda: clock), \
             patch("tools.check_s3_audio.wait_offline_until", side_effect=wait_offline):
            await verify_recording(original, original, UUID_STEM, seconds, output, report=messages.append,
                                   offline_reconnect=reconnect, transfer_mode=transfer_mode)
        return messages

    async def test_disconnect_during_capture_then_reconnect_and_verify_all_bytes(self):
        with TemporaryDirectory() as temporary:
            for mode in ("block", "window"):
                with self.subTest(mode=mode):
                    output = Path(temporary) / f"{mode}.opus"
                    messages = await self.verify_offline(output, transfer_mode=mode)
                    original, reconnected = self.clients
                    self.assertEqual(self.events, ["original boot", "capturing", "disconnect", "wait offline",
                                                   "reconnect", "reconnected boot", "reconnect closed"])
                    self.assertEqual(original.writes, [(1, struct.pack("<BBH", 1, 9, MIN_OFFLINE_RECORDING_SECONDS))])
                    self.assertEqual(original.actions, [])
                    self.assertTrue(all(characteristic != 1 for characteristic, _ in reconnected.writes))
                    self.assertIn((6, struct.pack("<BI", 7, 42)), reconnected.writes)
                    self.assertEqual(reconnected.actions, ["subscribe", "unsubscribe"] if mode == "window" else [])
                    self.assertEqual(output.read_bytes(), reconnected.content)
                    self.assertTrue(any("离线后新增录音 42" in message for message in messages))

    async def test_rejects_wrong_identity_or_unverified_capture_without_export(self):
        with TemporaryDirectory() as temporary:
            output = Path(temporary) / "unverified.opus"
            for fault, error in (("saving", "断开前未能确认"), ("late disconnect", "至少 1 秒"),
                                 ("no disconnect", "至少 1 秒"), ("early reconnect", "计划重连前已恢复"), ("address", "原地址"),
                                 ("boot", "期间重启"), ("missing clip", "唯一新增"),
                                 ("saved error", "已保留录音编号 42"), ("digest", "SHA-256 指纹不符")):
                with self.subTest(fault=fault), self.assertRaisesRegex(RecordingCheckError, error):
                    try:
                        await self.verify_offline(output, fault=fault)
                    finally:
                        self.assertFalse(output.exists())
                        self.assertTrue(all(characteristic != 1 for characteristic, _ in self.clients[1].writes))
            self.assertEqual(self.events[-1], "reconnect closed")

    async def test_capture_status_accepts_colored_light_and_valid_legacy_diagnostics(self):
        with TemporaryDirectory() as temporary:
            for diagnostics in ("capture flag", "legacy"):
                with self.subTest(diagnostics=diagnostics):
                    output = Path(temporary) / f"{diagnostics}.opus"
                    await self.verify_offline(output, diagnostics=diagnostics)
                    self.assertIn("disconnect", self.events)
                    self.assertEqual(output.read_bytes(), self.clients[1].content)

    async def test_capture_status_prevents_legacy_light_fallback_when_present(self):
        with TemporaryDirectory() as temporary:
            output = Path(temporary) / "unverified.opus"
            for fault, error in (("awaiting first packet", "时限内观察到采集"),
                                 ("invalid capture packet", "000C 采集状态缺少对应能力位"),
                                 ("capture capability lost", "000C 采集能力在同一连接中发生变化")):
                with self.subTest(fault=fault), self.assertRaisesRegex(RecordingCheckError, error):
                    await self.verify_offline(output, diagnostics="capture flag", fault=fault)
                self.assertNotIn("disconnect", self.events)
                self.assertFalse(output.exists())


class DecoderUnitTests(unittest.TestCase):
    def test_cli_exposes_nose_mode_and_its_recording_options(self):
        with TemporaryDirectory() as temporary:
            output = Path(temporary) / "recording.opus"
            args = ["--nose-record-test", "--nose-auto-stop", "--output", str(output), "--transfer", "window",
                    "--reconnect-test", "--ffmpeg", "ffmpeg.exe", "--require-fingerprint"]
            with patch("tools.check_s3.find_ffmpeg", return_value=Path("ffmpeg.exe")) as decoder, \
                 patch("tools.check_s3.check_ble") as ble:
                self.assertEqual(main(args), 0)
                decoder.assert_called_once_with(Path("ffmpeg.exe"))
                ble.assert_awaited_once()
                self.assertTrue(ble.await_args.kwargs["nose_record_test"])
                self.assertTrue(ble.await_args.kwargs["nose_auto_stop"])
                self.assertIsNone(ble.await_args.kwargs["record_test"])
                self.assertEqual(ble.await_args.kwargs["transfer_mode"], "window")
                self.assertTrue(ble.await_args.kwargs["reconnect_test"])
                self.assertTrue(ble.await_args.kwargs["require_fingerprint"])
            with redirect_stderr(io.StringIO()), patch("tools.check_s3.check_ble") as ble:
                for invalid in (["--nose-record-test"], args + ["--record-test", "1"], args + ["--monitor", "1"]):
                    with self.subTest(invalid=invalid), self.assertRaises(SystemExit) as error:
                        main(invalid)
                    self.assertEqual(error.exception.code, 2)
                ble.assert_not_called()

    def test_auto_stop_requires_the_physical_nose_check(self):
        with patch("tools.check_s3.check_ble") as ble, redirect_stderr(io.StringIO()) as stderr:
            with self.assertRaises(SystemExit) as failure:
                main(["--nose-auto-stop", "--record-test", "60", "--output", "unused.opus"])
            self.assertEqual(failure.exception.code, 2)
            self.assertIn("--nose-auto-stop 需要 --nose-record-test", stderr.getvalue())
            ble.assert_not_called()

    def test_cli_offline_capture_requires_sufficient_automatic_recording_and_own_reconnect_mode(self):
        with TemporaryDirectory() as temporary, patch("tools.check_s3.find_ffmpeg", return_value=None):
            output = str(Path(temporary) / "offline.opus")
            automatic = ["--record-test", str(MIN_OFFLINE_RECORDING_SECONDS), "--output", output]
            with patch("tools.check_s3.check_ble") as ble:
                self.assertEqual(main([*automatic, "--record-offline-test"]), 0)
                self.assertTrue(ble.await_args.kwargs["record_offline_test"])
                self.assertFalse(ble.await_args.kwargs["reconnect_test"])
            with patch("tools.check_s3.check_ble") as ble, redirect_stderr(io.StringIO()):
                for command in ([], ["--nose-record-test", "--output", output],
                                ["--record-test", "4", "--output", output], [*automatic, "--reconnect-test"]):
                    with self.subTest(command=command), self.assertRaises(SystemExit) as error:
                        main([*command, "--record-offline-test"])
                    self.assertEqual(error.exception.code, 2)
                ble.assert_not_called()

    def test_cli_passes_explicit_or_default_transfer_mode(self):
        with TemporaryDirectory() as temporary:
            output = Path(temporary) / "recording.opus"
            arguments = ["--record-test", "1", "--output", str(output)]
            for flags, mode, reconnect, fingerprint in (([], "block", False, False),
                                                        (["--transfer", "block"], "block", False, False),
                                                        (["--transfer", "window"], "window", False, False),
                                                        (["--reconnect-test"], "block", True, False),
                                                        (["--require-fingerprint"], "block", False, True)):
                with self.subTest(mode=mode, reconnect=reconnect), patch("tools.check_s3.find_ffmpeg", return_value=None), \
                     patch("tools.check_s3.check_ble") as ble:
                    self.assertEqual(main(arguments + flags), 0)
                    ble.assert_awaited_once()
                    self.assertEqual(ble.await_args.kwargs["transfer_mode"], mode)
                    self.assertIs(ble.await_args.kwargs["reconnect_test"], reconnect)
                    self.assertIs(ble.await_args.kwargs["require_fingerprint"], fingerprint)
        with redirect_stderr(io.StringIO()), patch("tools.check_s3.check_ble") as ble:
            with self.assertRaises(SystemExit) as failure:
                main(["--transfer", "window"])
            self.assertEqual(failure.exception.code, 2)
            ble.assert_not_called()

    def test_reconnect_and_required_fingerprint_each_require_an_audio_check(self):
        with redirect_stderr(io.StringIO()), patch("tools.check_s3.check_ble") as ble:
            for option in ("--reconnect-test", "--require-fingerprint"):
                for flags in ([], ["--guide-test", "default"], ["--input-test"]):
                    with self.subTest(option=option, flags=flags), self.assertRaises(SystemExit) as failure:
                        main([option, *flags])
                    self.assertEqual(failure.exception.code, 2)
            ble.assert_not_called()

    def test_reconnect_opens_a_new_link_for_only_the_original_address(self):
        for rediscover in (False, True):
            with self.subTest(rediscover=rediscover):
                events = []
                initial_board = SimpleNamespace(name=DEVICE_NAME, address="AB:CD")
                returned_board = SimpleNamespace(name=None, address="ab:cd")
                other_board = SimpleNamespace(name=DEVICE_NAME, address="11:22")
                advert = SimpleNamespace(local_name=DEVICE_NAME)

                def make_link(label):
                    service = object()
                    client = SimpleNamespace(is_connected=False, services=SimpleNamespace(get_service=lambda _: service))

                    async def connect():
                        events.append(f"{label} connected")
                        client.is_connected = True

                    async def disconnect():
                        self.assertTrue(client.is_connected)
                        events.append(f"{label} disconnected")
                        client.is_connected = False

                    client.connect = AsyncMock(side_effect=connect)
                    client.disconnect = AsyncMock(side_effect=disconnect)
                    return client, service

                first, first_service = make_link("first")
                replacement, replacement_service = make_link("new")
                scan_results = iter((None, other_board, returned_board if rediscover else None))

                async def find_device(address, *, timeout):
                    self.assertEqual(address, "AB:CD")
                    self.assertFalse(first.is_connected)
                    events.append("targeted scan")
                    return next(scan_results)

                async def verify_recording(client, service, *_args, reconnect, **_kwargs):
                    self.assertIs(client, first)
                    self.assertIs(service, first_service)
                    self.assertEqual(events, ["first connected"])
                    async with reconnect() as (new_client, new_service):
                        self.assertIs(new_client, replacement)
                        self.assertIs(new_service, replacement_service)
                        self.assertTrue(new_client.is_connected)
                        events.append("resume transfer")

                bleak = ModuleType("bleak")
                bleak.BleakClient = Mock(side_effect=(first, replacement))
                bleak.BleakScanner = SimpleNamespace(
                    discover=AsyncMock(return_value={initial_board.address: (initial_board, advert)}),
                    find_device_by_address=find_device,
                )
                bleak_errors = ModuleType("bleak.exc")
                bleak_errors.BleakError = type("BleakError", (Exception,), {})
                with (patch.dict(sys.modules, {"bleak": bleak, "bleak.exc": bleak_errors}),
                      patch("tools.check_s3.verify_recording", side_effect=verify_recording),
                      patch("sys.stdout", io.StringIO())):
                    if rediscover:
                        asyncio.run(check_ble(0, record_test=1, reconnect_test=True))
                    else:
                        with self.assertRaisesRegex(CheckError, "尝试 3 次后仍无法重连原录音设备"):
                            asyncio.run(check_ble(0, record_test=1, reconnect_test=True))

                expected_events = ["first connected", "first disconnected"] + ["targeted scan"] * 3
                if rediscover:
                    expected_events += ["new connected", "resume transfer", "new disconnected"]
                self.assertEqual(events, expected_events)
                clients = [call.args[0] for call in bleak.BleakClient.call_args_list]
                self.assertEqual(clients, [initial_board, returned_board] if rediscover else [initial_board])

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
