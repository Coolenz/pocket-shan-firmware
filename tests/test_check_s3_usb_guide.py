import asyncio
import struct
import unittest

from tools.check_s3_usb_guide import UsbGuideCheckError, verify_usb_guide


UUID_STEM = "a0f11ea0-4c10-47b9-93b3-5f44ad01"
COMMAND, AUDIO_STATUS, OBSERVATION, MIC_FAULTS, GUIDE, MOOD, STATE, ARCHIVE = (1, 5, 10, 12, 14, 15, 16, 18)
BOOT = b"sameboot"
START, STOP = b"\x01\x02", b"\x01\x03"
PCM = b"\x01\x00\x00\xff\xff\xff" * 240_000
RECORDING = (48_000, 3, PCM)


class Board:
    address = "00:11:22:AA:BB:CC"
    is_connected = True

    def __init__(self, *, fault=None, prior_archive=False, recording=RECORDING):
        self.fault = fault
        self.recording = recording
        self.boot = BOOT
        self.now_ms = 100_000
        self.guide_started_at = None
        self.usb_started_at = None
        self.usb_finished = asyncio.Event()
        self.usb_returned = False
        self.completed = 0
        self.commands = []
        self.audio_statuses = []
        self.archive_reads = []
        self.reports = []
        self.archive_cursor = 0
        self.prior = [(1, b"old-boot", 14, 5, -32768, 0)] if prior_archive else []

    def clock(self):
        return self.now_ms / 1000

    async def sleep(self, seconds):
        if seconds > 0:
            self.now_ms += max(1, round(seconds * 1000))
        if (self.usb_started_at is not None and self.fault in ("missing USB bit", "stale live")
                and self.guide_started_at is not None and self.now_ms >= self.guide_started_at + 15_500):
            self.usb_finished.set()
        await asyncio.sleep(0)

    async def capture(self, on_started):
        assert self.usb_started_at is None
        self.usb_started_at = self.now_ms
        on_started()
        await self.usb_finished.wait()
        if self.fault == "early archive":
            # Let the second busy-status read return before the independent serial task ends.
            for _ in range(12):
                await asyncio.sleep(0)
        if self.fault != "changed boot":
            self.now_ms = max(self.now_ms, self.usb_started_at + 9950)
        self.usb_returned = True
        return self.recording

    def report(self, message):
        self.reports.append(message)
        if any(busy and live > 0 for _, busy, _, live in self.archive_reads):
            self.usb_finished.set()

    @property
    def usb_active(self):
        return self.usb_started_at is not None and self.now_ms < self.usb_started_at + 10_000

    def phase(self):
        if self.guide_started_at is None:
            return 0, 0, 0, 20
        elapsed = self.now_ms - self.guide_started_at
        if elapsed < 2000:
            return 1, 0, 2000 - elapsed, 20
        count, offset = divmod(elapsed - 2000, 12_000)
        if offset < 4000:
            return 2, count, 4000 - offset, 20 + (80 * offset) // 4000
        if offset < 6000:
            return 3, count, 6000 - offset, 100
        return 4, count, 12_000 - offset, 20 + (80 * (12_000 - offset)) // 6000

    def get_characteristic(self, uuid):
        assert uuid.startswith(UUID_STEM)
        number = int(uuid[len(UUID_STEM):], 16)
        return number if number in (COMMAND, AUDIO_STATUS, OBSERVATION, MIC_FAULTS, GUIDE, MOOD, STATE, ARCHIVE) else None

    async def write_gatt_char(self, characteristic, packet, *, response):
        assert response
        if characteristic == ARCHIVE:
            version, cursor, epoch = struct.unpack("<BII", packet)
            assert version == 1 and epoch == 0, "archive checks must not set the firmware clock"
            self.archive_cursor = cursor
            return
        assert characteristic == COMMAND
        packet = bytes(packet)
        self.commands.append(packet)
        if packet == START:
            self.guide_started_at = self.now_ms - (2500 if self.fault == "different run" else 0)
        else:
            assert packet == STOP
            self.guide_started_at = None

    async def read_gatt_char(self, characteristic, *, use_cached):
        assert use_cached is False
        phase, count, remaining, brightness = self.phase()
        self.completed = max(self.completed, count)
        if characteristic == STATE:
            return struct.pack("<BBBI7BhhH", 1, phase, 2, count, 88, brightness, 30, 190, 216, 195, 0x40,
                               -32768, -32768, remaining)
        if characteristic == GUIDE:
            return bytes((1, 0x87, 0 if phase else 255))
        if characteristic == MOOD:
            return struct.pack("<BBBhHBBB", 1, 2, int(bool(phase)), 300, 250, 169, 203, 176)
        if characteristic == AUDIO_STATUS:
            reported_busy = self.usb_active and self.fault != "missing USB bit"
            self.audio_statuses.append((self.now_ms, reported_busy, self.usb_returned))
            return struct.pack("<BBHIII", 1, 0x79 | (0x80 if reported_busy else 0), 0, 6 * 1024 * 1024, 0, 0)
        if characteristic == OBSERVATION:
            if self.fault == "changed boot" and self.usb_started_at is not None:
                self.boot = b"new-boot"
                self.usb_finished.set()
            observed = 0 if self.fault == "stale live" else self.completed
            flags = 7 if observed else 0
            return struct.pack("<BB8sIh", 1, flags, self.boot, observed, 27 if observed else -32768)
        if characteristic == MIC_FAULTS:
            fault = int(self.fault == "microphone fault" and self.usb_returned)
            overrun = int(self.fault == "microphone counter" and self.usb_returned)
            return struct.pack("<BBBIII", 1, 1, fault, overrun, 0, 0)
        assert characteristic == ARCHIVE
        rows = self.prior.copy()
        early = self.usb_active and self.fault == "early archive" and self.completed > 0
        if self.completed and (early or not self.usb_active) and self.fault != "archive timeout":
            for sequence in range(1, self.completed + 1):
                rows.append((len(rows) + 1, self.boot, sequence, 7, 32 if self.fault == "archive changed" else 27, 0))
        latest = rows[-1][0] if rows else 0
        self.archive_reads.append((self.archive_cursor, self.usb_active, latest, count))
        if early:
            self.usb_finished.set()
        page = [row for row in rows if row[0] > self.archive_cursor][:8]
        return struct.pack("<BBI", 1, len(page), latest) + b"".join(struct.pack("<I8sIBhI", *row) for row in page)

    async def verify(self):
        check = asyncio.create_task(verify_usb_guide(
            self, self, capture=self.capture, report=self.report, clock=self.clock, sleep=self.sleep,
        ))
        try:
            done, _ = await asyncio.wait((check,), timeout=2)
            if check not in done:
                raise AssertionError("USB guide verification did not finish in the test")
            return check.result()
        finally:
            self.usb_finished.set()
            if not check.done():
                check.cancel()
                await asyncio.gather(check, return_exceptions=True)


class UsbGuideTests(unittest.IsolatedAsyncioTestCase):
    async def test_raw_capture_crosses_one_completed_breath_and_archive_drains_after_release(self):
        for prior in (False, True):
            with self.subTest(prior_archive=prior):
                board = Board(prior_archive=prior)
                self.assertEqual(await board.verify(), RECORDING)
                self.assertEqual(board.commands, [START, STOP])
                self.assertEqual(board.phase()[0], 0)
                self.assertGreaterEqual(board.usb_started_at, 108_000)
                self.assertLess(board.usb_started_at, 110_500)
                self.assertTrue(any(busy and not returned for _, busy, returned in board.audio_statuses))
                self.assertTrue(any(busy and returned for _, busy, returned in board.audio_statuses),
                                "the serial END can precede the BLE USB release")
                self.assertFalse(board.audio_statuses[-1][1])
                base = int(prior)
                self.assertTrue(any(cursor == 0xffffffff and head == base for cursor, _, head, _ in board.archive_reads))
                self.assertTrue(any(busy and head == base and live == 1 for _, busy, head, live in board.archive_reads))
                self.assertTrue(any(cursor == base and not busy and head == base + 1
                                    for cursor, busy, head, _ in board.archive_reads))

    async def test_live_and_archive_evidence_are_independently_required(self):
        cases = (("missing USB bit", "未报告 USB 录音占用"), ("stale live", "未收到本次引导完成一口呼吸"),
                 ("early archive", "呼吸记录已经写入"), ("archive timeout", "未确认 USB 释放及呼吸历史自动保存"),
                 ("archive changed", "呼吸历史与实时观测不符"))
        for fault, reason in cases:
            with self.subTest(fault=fault):
                board = Board(fault=fault)
                with self.assertRaisesRegex(UsbGuideCheckError, reason):
                    await board.verify()
                self.assertIsNotNone(board.usb_started_at)
                self.assertEqual(board.commands, [START, STOP])
                if fault == "early archive":
                    self.assertTrue(any(busy and head > 0 for _, busy, head, _ in board.archive_reads))

    async def test_requires_full_nonzero_48_khz_24_bit_pcm_and_clean_microphone(self):
        bad_pcm = ((48_000, 2, PCM), (44_100, 3, PCM), (48_000, 3, PCM[:-1]), (48_000, 3, bytes(len(PCM))))
        cases = [(recording, None, "480,000 个样本") for recording in bad_pcm]
        cases.extend((RECORDING, fault, "麦克风出现采集故障") for fault in ("microphone fault", "microphone counter"))
        for recording, fault, reason in cases:
            with self.subTest(rate=recording[0], width=recording[1], bytes=len(recording[2]), fault=fault):
                board = Board(recording=recording, fault=fault)
                with self.assertRaisesRegex(UsbGuideCheckError, reason):
                    await board.verify()
                self.assertTrue(board.usb_returned)
                self.assertEqual(board.commands, [START, STOP])

    async def test_never_stops_a_different_run_or_a_new_boot(self):
        for fault, reason in (("different run", "设备当前阶段与本次引导不符"), ("changed boot", "启动标识")):
            with self.subTest(fault=fault):
                board = Board(fault=fault)
                with self.assertRaisesRegex(UsbGuideCheckError, reason):
                    await board.verify()
                self.assertEqual(board.commands, [START])
