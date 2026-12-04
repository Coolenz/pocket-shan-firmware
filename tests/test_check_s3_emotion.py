from contextlib import asynccontextmanager
import struct
import unittest

from tools.check_s3_emotion import EmotionLinkCheckError, verify_emotion_link


COMMAND = 0x01
AUDIO_STATUS = 0x05
OBSERVATION = 0x0A
GUIDE = 0x0E
MOOD = 0x0F
STATE = 0x10
TEXT_WRITE = "ce083299-e653-4ce9-8fd9-64e957dc4cef"
TEXT_SERVICE = "40667d54-ec17-448b-978d-f51edbf17bca"
STEM = "a0f11ea0-4c10-47b9-93b3-5f44ad01"
CALM = (2, 300, 250, (169, 203, 176))
HAPPY = (1, 700, 600, (232, 160, 176))
ANXIOUS = (0, -600, 700, (90, 123, 166))
START = b"\x01\x02"
STOP = b"\x01\x03"


class Service:
    def get_characteristic(self, uuid):
        assert uuid.startswith(STEM)
        number = int(uuid[-4:], 16)
        return number if number in (COMMAND, AUDIO_STATUS, OBSERVATION, GUIDE, MOOD, STATE) else None


class TextService:
    def get_characteristic(self, uuid):
        return TEXT_WRITE if uuid == TEXT_WRITE else None


class ServiceCollection:
    def get_service(self, uuid):
        return TextService() if uuid == TEXT_SERVICE else None


class Board:
    def __init__(self, *, mood=CALM, text_delay_ms=0, stop_delay_ms=0):
        self.now_ms = 100_000
        self.started_at = None
        self.stop_at = None
        self.mood = mood
        self.runtime_rgb = mood[-1]
        self.fade_ends_at = None
        self.boot = b"sameboot"
        self.text_delay_ms = text_delay_ms
        self.stop_delay_ms = stop_delay_ms
        self.keep_old_rgb = False
        self.freeze_offline = False
        self.paused_ms = 0
        self.disconnect_at = None
        self.reconnect_at = None
        self.service = Service()
        self.preflight_overrides = {}
        self.reconnect_overrides = {}
        self.events = []
        self.messages = []
        self.first = Device(self, "initial")
        self.next = Device(self, "reconnected", connected=False)

    def clock(self):
        return self.now_ms / 1000

    async def sleep(self, seconds):
        duration_ms = round(seconds * 1000)
        if not self.first.is_connected and not self.next.is_connected:
            assert self.disconnect_at is not None
            if self.freeze_offline:
                self.paused_ms += duration_ms
        self.now_ms += duration_ms

    def phase(self):
        if self.started_at is None or (self.stop_at is not None and self.now_ms >= self.stop_at):
            return 0, 0, 0, 20
        elapsed = self.now_ms - self.started_at - self.paused_ms
        if elapsed < 2000:
            return 1, 0, 2000 - elapsed, 20
        count, position = divmod(elapsed - 2000, 12_000)
        if position < 4000:
            return 2, count, 4000 - position, 20 + (80 * position) // 4000
        if position < 6000:
            return 3, count, 6000 - position, 100
        return 4, count, 12_000 - position, 20 + (80 * (12_000 - position)) // 6000

    def read(self, characteristic):
        phase, count, remaining, brightness = self.phase()
        emotion, valence, arousal, target = self.mood
        if characteristic == STATE:
            rgb = target if self.fade_ends_at is not None and self.now_ms >= self.fade_ends_at else self.runtime_rgb
            runtime = tuple((channel * 75 + 255 * 25) // 100 for channel in rgb)
            return struct.pack("<BBBI7BhhH", 1, phase, emotion, count, 90, brightness, 30, *runtime, 0x40,
                               -32768, -32768, remaining)
        if characteristic == GUIDE:
            return bytes((1, 0x87, 0 if phase else 255))
        if characteristic == MOOD:
            return struct.pack("<BBBhHBBB", 1, emotion, int(bool(phase)), valence, arousal, *target)
        if characteristic == OBSERVATION:
            return struct.pack("<BB8sIh", 1, 5, self.boot, 7 + count, -32768)
        if characteristic == AUDIO_STATUS:
            return struct.pack("<BBHIII", 1, 0x79, 0, 6 * 1024 * 1024, 0, 0)
        raise AssertionError(f"Unexpected characteristic {characteristic}")

    @asynccontextmanager
    async def reconnect(self):
        assert not self.first.is_connected, "the old link must be offline before scanning"
        self.reconnect_at = self.clock()
        self.events.append(("reconnect", "reconnected", None, None, self.reconnect_at))
        self.next.is_connected = True
        try:
            yield self.next, self.service
        finally:
            self.next.is_connected = False
            self.events.append(("close", "reconnected", None, None, self.clock()))

    async def verify(self):
        await verify_emotion_link(self.first, self.service, reconnect=self.reconnect, report=self.messages.append,
                                  clock=self.clock, sleep=self.sleep)

    def writes(self):
        return [(link, characteristic, data) for event, link, characteristic, data, _ in self.events
                if event == "write"]


class Device:
    address = "00:11:22:AA:BB:CC"

    def __init__(self, board, link, *, connected=True):
        self.board = board
        self.link = link
        self.is_connected = connected
        self.services = ServiceCollection()

    async def read_gatt_char(self, characteristic, *, use_cached):
        assert self.is_connected and use_cached is False
        board = self.board
        data = board.read(characteristic)
        override = (board.reconnect_overrides if self.link == "reconnected" else board.preflight_overrides)
        if characteristic in override:
            data = override[characteristic](data)
        board.events.append(("read", self.link, characteristic, data, board.clock()))
        return data

    async def write_gatt_char(self, characteristic, data, *, response):
        assert self.is_connected and response
        data = bytes(data)
        board = self.board
        board.events.append(("write", self.link, characteristic, data, board.clock()))
        if characteristic == COMMAND and data == START:
            board.started_at = board.now_ms
            board.stop_at = None
        elif characteristic == COMMAND and data == STOP:
            board.stop_at = board.now_ms + board.stop_delay_ms
        elif characteristic == TEXT_WRITE:
            mood = {b"EMOTION:1": HAPPY, b"EMOTION:0": ANXIOUS}[data]
            board.now_ms += board.text_delay_ms
            if not board.keep_old_rgb:
                board.fade_ends_at = board.now_ms + 1000
            board.mood = mood
        elif characteristic == COMMAND and data[:2] == b"\x01\x11":
            _, _, emotion, mode, valence, arousal, *rgb = struct.unpack("<BBBBhHBBB", data)
            assert mode == 1
            board.mood = (emotion, valence, arousal, tuple(rgb))
        else:
            raise AssertionError(f"Unexpected {self.link} write {characteristic}: {data!r}")

    async def disconnect(self):
        assert self.is_connected and self.link == "initial"
        self.is_connected = False
        self.board.disconnect_at = self.board.clock()
        self.board.events.append(("disconnect", self.link, None, None, self.board.disconnect_at))


def sync_frame(mood):
    emotion, valence, arousal, rgb = mood
    return struct.pack("<BBBBhHBBB", 1, 17, emotion, 1, valence, arousal, *rgb)


class EmotionLinkTests(unittest.IsolatedAsyncioTestCase):
    async def test_timing_and_offline_continuity_use_the_real_wire_fields(self):
        for baseline, selected in ((CALM, HAPPY), (HAPPY, ANXIOUS)):
            with self.subTest(baseline=baseline[0]):
                board = Board(mood=baseline, text_delay_ms=750)
                board.next.address = board.first.address.lower()
                await board.verify()

                self.assertEqual(board.writes(), [
                    ("initial", COMMAND, START), ("initial", TEXT_WRITE, f"EMOTION:{selected[0]}".encode()),
                    ("initial", COMMAND, sync_frame(selected)), ("reconnected", COMMAND, STOP),
                ])
                self.assertGreaterEqual(board.reconnect_at - board.disconnect_at, 12.999)
                first_write = next(at for event, _, char, _, at in board.events if event == "write" and char == TEXT_WRITE)
                self.assertGreaterEqual(board.disconnect_at - first_write, 1.749)
                reads_before_unplug = [(char, data) for event, link, char, data, at in board.events
                                       if event == "read" and link == "initial" and first_write <= at <= board.disconnect_at]
                expected_runtime = bytes((channel * 75 + 255 * 25) // 100 for channel in selected[-1])
                expected_target = b"\x01" + sync_frame(selected)[2:]
                self.assertTrue(any(char == STATE and data[1] in (2, 3, 4) and data[2] == selected[0]
                                    and data[10:13] == expected_runtime for char, data in reads_before_unplug))
                self.assertTrue(any(char == MOOD and data == expected_target for char, data in reads_before_unplug))
                observed = {link: [struct.unpack("<BB8sIh", data)[2:4]
                                   for event, source, char, data, _ in board.events
                                   if event == "read" and source == link and char == OBSERVATION]
                            for link in ("initial", "reconnected")}
                self.assertGreater(observed["reconnected"][0][1], observed["initial"][-1][1])
                self.assertEqual(observed["reconnected"][0][0], observed["initial"][-1][0])

    async def test_write_delay_alone_can_exceed_the_five_second_deadline(self):
        board = Board(text_delay_ms=5100)
        with self.assertRaisesRegex(EmotionLinkCheckError, "写入手选情绪超时"):
            await board.verify()
        self.assertIsNone(board.disconnect_at)
        self.assertEqual(board.writes(), [
            ("initial", COMMAND, START), ("initial", TEXT_WRITE, b"EMOTION:1"), ("initial", COMMAND, STOP),
        ])

    async def test_mood_profile_and_runtime_color_are_both_needed_before_disconnect(self):
        for changed_field in ("runtime", "target"):
            with self.subTest(changed_field=changed_field):
                board = Board()
                if changed_field == "runtime":
                    board.keep_old_rgb = True
                else:
                    board.preflight_overrides[MOOD] = lambda data: data[:7] + bytes(CALM[-1])
                with self.assertRaises(EmotionLinkCheckError):
                    await board.verify()
                self.assertIsNone(board.disconnect_at)
                self.assertEqual(board.writes()[-1], ("initial", COMMAND, STOP))

    async def test_same_boot_without_offline_movement_fails_acceptance(self):
        board = Board()
        board.freeze_offline = True
        with self.assertRaises(EmotionLinkCheckError):
            await board.verify()
        self.assertIsNotNone(board.reconnect_at)
        self.assertEqual([data for link, _, data in board.writes() if link == "reconnected"], [])

    async def test_reconnected_run_still_needs_a_new_observation_and_retained_mood(self):
        stale_reports = (
            (OBSERVATION, lambda data: data[:10] + struct.pack("<I", 7) + data[14:], "新呼吸序号"),
            (MOOD, lambda data: data[:7] + bytes(CALM[-1]), "未保留"),
        )
        for characteristic, stale, reason in stale_reports:
            with self.subTest(characteristic=characteristic):
                board = Board()
                board.reconnect_overrides[characteristic] = stale
                with self.assertRaisesRegex(EmotionLinkCheckError, reason):
                    await board.verify()
                self.assertEqual([data for link, _, data in board.writes() if link == "reconnected"], [STOP])

    async def test_cleanup_waits_for_the_board_to_process_stop_before_closing_the_link(self):
        board = Board(stop_delay_ms=200)
        await board.verify()
        stop_index = next(index for index, event in enumerate(board.events)
                          if event[:4] == ("write", "reconnected", COMMAND, STOP))
        after_stop = board.events[stop_index + 1:]
        self.assertEqual(after_stop[-1][:2], ("close", "reconnected"))
        self.assertGreaterEqual(after_stop[-1][-1] * 1000 + 0.01, board.stop_at)
        self.assertTrue(any(event == "read" and char == STATE and data[1] != 0
                            for event, _, char, data, _ in after_stop))
        self.assertTrue(any(event == "read" and char == STATE and data[1] == 0
                            for event, _, char, data, _ in after_stop))
        self.assertTrue(any(event == "read" and char == GUIDE and data[2] == 255
                            for event, _, char, data, _ in after_stop))

    async def test_wrong_board_reboot_and_different_guide_are_never_stopped(self):
        for change in ("address", "boot", "finite"):
            with self.subTest(change=change):
                board = Board()
                if change == "address":
                    board.next.address = "00:11:22:AA:BB:DD"
                elif change == "boot":
                    board.reconnect_overrides[OBSERVATION] = lambda data: data[:2] + b"new-boot" + data[10:]
                else:
                    board.reconnect_overrides[GUIDE] = lambda data: bytes((data[0], data[1] | 0x40, data[2]))
                with self.assertRaises(EmotionLinkCheckError):
                    await board.verify()
                self.assertIsNotNone(board.reconnect_at)
                self.assertEqual([data for link, _, data in board.writes() if link == "reconnected"], [])

    async def test_preflight_rejects_malformed_frames_and_an_occupied_board(self):
        invalid_reports = (
            (STATE, lambda data: bytes((2,)) + data[1:]),
            (STATE, lambda data: data[:8] + bytes((101,)) + data[9:]),
            (GUIDE, lambda data: bytes((1, 0x86, 0))),
            (MOOD, lambda data: data[:3] + struct.pack("<h", -1001) + data[5:]),
            (MOOD, lambda data: data[:5] + struct.pack("<H", 1001) + data[7:]),
            (OBSERVATION, lambda data: data[:-1]),
            (AUDIO_STATUS, lambda data: bytes((data[0], data[1] | 0x80)) + data[2:]),
        )
        for characteristic, corrupt in invalid_reports:
            with self.subTest(characteristic=characteristic, corrupt=corrupt):
                board = Board()
                board.preflight_overrides[characteristic] = corrupt
                with self.assertRaises(EmotionLinkCheckError):
                    await board.verify()
                self.assertEqual(board.writes(), [])
                self.assertIsNone(board.disconnect_at)
