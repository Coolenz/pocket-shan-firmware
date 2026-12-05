import asyncio
from pathlib import Path
import struct
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from test_check_s3_audio import Toy, recording
from tools.check_s3 import UUID_STEM
from tools.check_s3_audio import RecordingCheckError, SAMPLE_RATE, verify_recording


SECONDS = 15
STANDBY_SECONDS = 60
START = (1, struct.pack("<BBH", 1, 9, SECONDS))


class StandbyRecordingToy(Toy):
    def __init__(self, fault=None):
        super().__init__(recording(end_samples=SECONDS * SAMPLE_RATE))
        self.sample_count = SECONDS * SAMPLE_RATE
        self.has_mic_faults = True
        self.fault = fault
        self.clock = 100.0
        self.capture_starts = None
        self.first_capturing_report = None
        self.idle_since = None
        self.diagnostic_reads = []
        self.delayed_save = False

    async def sleep(self, delay):
        assert delay >= 0
        self.clock += delay
        assert self.clock < 100 + SECONDS + STANDBY_SECONDS + 15, "standby acceptance did not settle in bounded time"

    async def write_gatt_char(self, characteristic, packet, *, response):
        await super().write_gatt_char(characteristic, packet, response=response)
        if characteristic == 1:
            assert (characteristic, packet) == START
            assert self.capture_starts is None
            self.capture_starts = self.clock + 0.75
            self.idle_since = self.capture_starts + SECONDS + 0.5

    async def read_gatt_char(self, characteristic, *, use_cached):
        assert not use_cached
        started = self.capture_starts is not None
        capturing = started and self.capture_starts <= self.clock < self.capture_starts + SECONDS
        saved = started and self.clock >= self.idle_since
        busy = started and not saved
        elapsed = max(0, self.clock - self.capture_starts) if started else 0
        standby_delay = 10 if self.fault == "early after save" else STANDBY_SECONDS
        asleep = not started or (saved and self.clock >= self.idle_since + standby_delay and self.fault != "never asleep")
        asleep |= self.fault == "early standby" and capturing and elapsed >= 6
        if characteristic == 0x02:
            data = bytearray(17)
            data[0] = 1
            data[5] = 20
            data[6:10] = bytes((30, 169, 203, 176))
            data[10] = (0x20 if busy else 0) | (0x80 if asleep else 0) | (4 if self.fault == "mock" else 0)
            if capturing:
                if self.first_capturing_report is None:
                    self.first_capturing_report = self.clock
                data[6:10] = bytes((100, 169, 203, 176))
            return data
        if characteristic == 0x04:
            # The monitor freezes just before 10 seconds, without changing the recording or standby flags.
            span = elapsed
            if self.fault == "early freeze":
                span = min(elapsed, 9.75)
            elif self.fault != "sampling during standby":
                span = min(elapsed, SECONDS + STANDBY_SECONDS + 0.5)
            # Place the wrap between the two late sampling checks.
            samples = ((1 << 32) - 11 * SAMPLE_RATE + round(span * SAMPLE_RATE)) & 0xFFFFFFFF
            self.diagnostic_reads.append((self.clock, capturing, asleep, samples))
            return struct.pack("<BBIIHHH", 1, 3, samples, samples, 100, 0, 0)
        if characteristic == 0x05:
            stopping = busy and elapsed >= SECONDS
            flags = 1 | (2 if busy else 0) | (4 if stopping else 0)
            directory = (2, 50_000, 42, 0) if saved else (1, 50_000, 41, 0)
            if saved and self.fault == "multiple clips":
                directory = (3, 50_000, 43, 0)
            if saved and self.fault == "delayed save reply" and not self.delayed_save:
                self.delayed_save = True
                self.clock += 2
            return struct.pack("<BBHIII", 1, flags | 0x78, *directory)
        if characteristic == 0x0A:
            nonce = b"new-boot" if self.fault == "reboot" and saved else b"old-boot"
            return bytes((1, 0)) + nonce + bytes(6)
        if characteristic == 0x0C:
            if self.fault == "invalid capture packet":
                return b"\x01"
            return bytes((1, 7 if capturing else 3)) + bytes(13)
        return await super().read_gatt_char(characteristic, use_cached=use_cached)


class RecordingStandbyTests(unittest.IsolatedAsyncioTestCase):
    async def verify(self, toy, output, seconds=SECONDS):
        messages = []
        with (
            patch("tools.check_s3_audio.monotonic", lambda: toy.clock),
            patch.object(asyncio, "sleep", toy.sleep),
        ):
            await verify_recording(
                toy, toy, UUID_STEM, seconds, output, record_standby_test=True,
                require_fingerprint=True, report=messages.append,
            )
        return messages

    def assert_single_start(self, toy):
        self.assertEqual([write for write in toy.writes if write[0] == 1], [START])

    def verify_late_sample_pair(self, toy):
        late_reads = [(at, count) for (at, capturing, _, count) in toy.diagnostic_reads
                      if capturing and at >= toy.first_capturing_report + 10]
        self.assertGreaterEqual(len(late_reads), 2)
        start, end = late_reads[0], late_reads[-1]
        self.assertGreaterEqual(end[0] - start[0], 1 - 1e-6)
        return start[1], end[1]

    async def test_records_and_settles_back_into_mic_standby_after_one_minute(self):
        toy = StandbyRecordingToy()
        with TemporaryDirectory() as directory:
            output = Path(directory) / "verified.opus"
            messages = await self.verify(toy, output)
            self.assertEqual(output.read_bytes(), toy.content)
        self.assert_single_start(toy)
        self.assertIn((6, struct.pack("<BI", 7, 42)), toy.writes)
        self.assertIn("采样", "\n".join(messages))
        self.assertIn("待机", "\n".join(messages))
        first_samples, last_samples = self.verify_late_sample_pair(toy)
        self.assertLess(last_samples, first_samples)
        self.assertGreater((last_samples - first_samples) & 0xFFFFFFFF, 0)
        before = [(at, count) for (at, _, asleep, count) in toy.diagnostic_reads
                  if asleep and at < toy.capture_starts]
        after = [(at, count) for (at, _, asleep, count) in toy.diagnostic_reads
                 if asleep and at >= toy.idle_since + STANDBY_SECONDS]
        for samples in (before, after):
            self.assertGreaterEqual(len(samples), 2)
            self.assertGreaterEqual(samples[-1][0] - samples[0][0], 2 - 1e-6)
            self.assertEqual(samples[-1][1], samples[0][1])

    async def test_rejects_frozen_sampling_even_if_recording_remains_active(self):
        toy = StandbyRecordingToy("early freeze")
        with TemporaryDirectory() as directory:
            output = Path(directory) / "rejected.opus"
            with self.assertRaises(RecordingCheckError):
                await self.verify(toy, output)
            self.assertFalse(output.exists())
        self.assert_single_start(toy)
        first_samples, last_samples = self.verify_late_sample_pair(toy)
        self.assertEqual(first_samples, last_samples)

    async def test_rejects_mic_standby_during_an_active_recording(self):
        toy = StandbyRecordingToy("early standby")
        with TemporaryDirectory() as directory:
            output = Path(directory) / "rejected.opus"
            with self.assertRaisesRegex(RecordingCheckError, "提前进入待机"):
                await self.verify(toy, output)
            self.assertFalse(output.exists())
        self.assert_single_start(toy)
        self.assertGreaterEqual(toy.clock - toy.capture_starts, 6)
        self.assertLess(toy.clock - toy.capture_starts, 10)

    async def test_does_not_export_a_saved_clip_without_stable_standby(self):
        with TemporaryDirectory() as directory:
            output = Path(directory) / "rejected.opus"
            for fault in ("never asleep", "sampling during standby"):
                with self.subTest(fault=fault):
                    toy = StandbyRecordingToy(fault)
                    with self.assertRaises(RecordingCheckError):
                        await self.verify(toy, output)
                    self.assertFalse(output.exists())
                    self.assert_single_start(toy)
                    self.assertGreaterEqual(toy.clock - toy.idle_since, STANDBY_SECONDS)
                    self.verify_late_sample_pair(toy)

    async def test_distinguishes_early_standby_from_an_ambiguous_ble_timing_window(self):
        with TemporaryDirectory() as directory:
            output = Path(directory) / "rejected.opus"
            for fault, reason in (("early after save", "过早进入"), ("delayed save reply", "时间证据不足")):
                with self.subTest(fault=fault):
                    toy = StandbyRecordingToy(fault)
                    with self.assertRaisesRegex(RecordingCheckError, reason):
                        await self.verify(toy, output)
                    self.assertFalse(output.exists())
                    self.assert_single_start(toy)

    async def test_rejects_mock_or_a_too_short_capture_without_starting(self):
        with TemporaryDirectory() as directory:
            output = Path(directory) / "rejected.opus"
            for fault, seconds in (("mock", SECONDS), ("invalid capture packet", SECONDS), (None, 14)):
                with self.subTest(fault=fault, seconds=seconds):
                    toy = StandbyRecordingToy(fault)
                    with self.assertRaises(RecordingCheckError):
                        await self.verify(toy, output, seconds)
                    self.assertEqual(toy.writes, [])
                    self.assertFalse(output.exists())

    async def test_rejects_a_reboot_or_multiple_new_recordings(self):
        with TemporaryDirectory() as directory:
            output = Path(directory) / "rejected.opus"
            for fault in ("reboot", "multiple clips"):
                with self.subTest(fault=fault):
                    toy = StandbyRecordingToy(fault)
                    with self.assertRaises(RecordingCheckError):
                        await self.verify(toy, output)
                    self.assertFalse(output.exists())
                    self.assert_single_start(toy)
                    self.assertGreaterEqual(toy.clock, toy.idle_since)
