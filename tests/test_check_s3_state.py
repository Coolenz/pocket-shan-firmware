from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
from pathlib import Path
import struct
import sys
from tempfile import TemporaryDirectory
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import AsyncMock, patch

from tools.check_s3 import (CheckError, DEVICE_NAME, SERVICE_UUID, audio_text, breath_text, check_ble, diagnostics_text, feed_status_text,
                            guide_timing_text, main, open_s3_link, read_audio_state, read_device_state,
                            retained_breath_history_text, state_text)


def state_packet(count, *, extended=False, version=1):
    count_bytes = count.to_bytes(4 if extended else 1, "little")
    return bytes((version, 4, 3)) + count_bytes + struct.pack(
        "<BBBBBBBhhH", 77, 65, 30, 10, 20, 30, 0xc1, -12, 46, 1240,
    )


class BackendError(Exception):
    pass


class Device:
    def __init__(self, results):
        self.results = results
        self.reads = []

    async def read_gatt_char(self, characteristic, *, use_cached):
        if use_cached:
            raise AssertionError("Device state should be read from the active link")
        self.reads.append(characteristic)
        result = self.results[characteristic]
        if isinstance(result, Exception):
            raise result
        return result


class StateTests(unittest.IsolatedAsyncioTestCase):
    def test_guide_clock_follows_active_cycle_and_countdown(self):
        self.assertEqual(guide_timing_text(bytes([1]) + bytes(7)), "未运行")
        self.assertIn("1:30", guide_timing_text(bytes([1, 1, 4, 2, 6, 0, 90, 0])))
        self.assertIn("持续引导，2–0–3 秒", guide_timing_text(bytes([1, 2, 2, 0, 3, 0, 0, 0])))
        self.assertIn("三轮练习，4–4–4–4 秒", guide_timing_text(bytes([1, 3, 4, 4, 4, 4, 0, 0])))
        for mode, left in [(1, 0), (1, 91), (2, 1), (3, 1), (4, 0), (0, 0)]:
            with self.assertRaises(CheckError):
                guide_timing_text(bytes([1, mode, 4, 2, 6, 0, left, 0]))

    async def test_initial_gatt_failure_retries_same_board_without_replaying_commands(self):
        board = SimpleNamespace(address="AA:BB")
        scanner = SimpleNamespace(find_device_by_address=AsyncMock(return_value=board))
        links = []
        service = object()

        def create_client(device):
            self.assertIs(device, board)
            failure = None if links else BackendError("Could not get GATT services: Unreachable")
            services = SimpleNamespace(get_service={SERVICE_UUID: service}.get)
            client = SimpleNamespace(is_connected=True, connect=AsyncMock(side_effect=failure),
                                     services=services, disconnect=AsyncMock())
            links.append(client)
            return client

        with redirect_stdout(StringIO()), self.assertRaisesRegex(BackendError, "after write"):
            async with open_s3_link(board.address, scanner, create_client, BackendError,
                                    first_device=board) as (client, found):
                self.assertIs(client, links[1])
                self.assertIs(found, service)
                raise BackendError("after write")
        self.assertEqual(len(links), 2)
        self.assertEqual(scanner.find_device_by_address.await_args.args, (board.address,))
        scanner.find_device_by_address.assert_awaited_once()
        for link in links:
            link.disconnect.assert_awaited_once()

    async def test_link_rejects_other_addresses_even_when_name_matches(self):
        other = SimpleNamespace(name=DEVICE_NAME, address="AA:CC")
        scanner = SimpleNamespace(find_device_by_address=AsyncMock(return_value=other))
        with redirect_stdout(StringIO()), self.assertRaisesRegex(CheckError, "未发现原设备"):
            async with open_s3_link("AA:BB", scanner, lambda _: self.fail("wrong board"), BackendError):
                self.fail("unexpected connection")

    def test_shared_diagnostics_do_not_assume_development_board_pins(self):
        v12 = diagnostics_text(struct.pack("<BBIIHHH", 1, 0x47, 48000, 45000, 0, 3, 0))
        self.assertIn("鼻键 释放", v12)
        self.assertIn("数字气流 未启用", v12)
        self.assertNotIn("GPIO", v12)
        wired = diagnostics_text(struct.pack("<BBIIHHH", 1, 0xff, 48000, 45000, 0, 3, 5))
        self.assertIn("鼻键 按下", wired)
        self.assertIn("数字气流 有气流", wired)

    async def test_extended_audio_state_reports_reclamation_and_legacy_fallback(self):
        legacy = struct.pack("<BBHIII", 1, 0x79, 3, 3600, 70, 0x101)
        reclaim = struct.pack("<BBHIIII", 1, 0x31, 3, 3600, 70, 0x101, 72)
        mode_unknown = struct.pack("<BBHIIII", 1, 0x79, 3, 3600, 70, 0x101, 0)
        device = Device({"legacy": legacy, "extended": reclaim})
        self.assertIn("仅可回收编号小于 72 的已确认录音",
                      await read_audio_state(device, "legacy", "extended"))
        self.assertEqual(device.reads, ["extended"])
        with self.assertRaises(CheckError):
            audio_text(mode_unknown, extended=True)
        device = Device({"legacy": legacy, "extended": mode_unknown})
        self.assertIn("固件未报告录音区写入权限", await read_audio_state(device, "legacy", "extended"))
        self.assertEqual(device.reads, ["extended", "legacy"])

    async def test_extended_state_uses_unsigned_count_and_the_shifted_fields(self):
        count = 2**31 + 42
        device = Device({"long": state_packet(count, extended=True), "short": state_packet(255)})
        observed = await read_device_state(device, "short", "long")

        self.assertEqual(device.reads, ["long"])
        self.assertIn(f"呼气 1.24 秒，呼吸 {count} 口，疲惫", observed)
        self.assertIn("电量 77%，亮度 65% / 光晕 30%", observed)
        self.assertIn("压差 -12 Pa，峰值 46 Pa，马达指令 开启，麦克风待机", observed)
        self.assertIn("呼吸 255 口", state_text(state_packet(255, extended=True), extended=True))

    async def test_invalid_or_failed_extended_read_falls_back_to_legacy(self):
        for bad_result in (state_packet(17), state_packet(256, extended=True, version=2),
                           BackendError("read failed")):
            with self.subTest(bad_result=bad_result):
                device = Device({"long": bad_result, "short": state_packet(255)})
                observed = await read_device_state(device, "short", "long", (BackendError,))
                self.assertIn("呼吸 ≥255 口", observed)
                self.assertEqual(device.reads, ["long", "short"])

    async def test_legacy_only_state_remains_strict(self):
        device = Device({"short": state_packet(42)})
        self.assertIn("呼吸 42 口", await read_device_state(device, "short"))
        self.assertEqual(device.reads, ["short"])
        with self.assertRaises(CheckError):
            state_text(state_packet(256, extended=True))

    def test_capped_legacy_breath_report_marks_its_lower_bound(self):
        report = struct.pack("<BBBhBBH", 1, 255, 1, 35, 77, 4, 400)
        self.assertIn("序号 400，第 ≥255 口，有效", breath_text(report))

    def test_feed_status_validates_token_and_packet(self):
        self.assertEqual(feed_status_text(struct.pack("<BBI", 1, 0, 0)), "暂无投喂")
        self.assertEqual(feed_status_text(bytes.fromhex("01 03 78 56 34 12")), "已结束，编号 0x12345678")
        for version, status, token in ((1, 0, 4), (1, 2, 0), (1, 5, 4), (2, 1, 4)):
            with self.subTest(version=version, status=status, token=token), self.assertRaises(CheckError):
                feed_status_text(struct.pack("<BBI", version, status, token))

    def test_retained_breath_reply_counts_boots_and_undated_rows_without_reusing_legacy_sequence(self):
        header = struct.pack("<BBI", 1, 2, 262)
        old = struct.pack("<I8sIBhI", 260, b"old boot", 1, 3, 20, 0)
        new = struct.pack("<I8sIBhI", 261, b"new boot", 1, 5, -32768, 1796328000)
        self.assertEqual(retained_breath_history_text(struct.pack("<BBI", 1, 0, 0)), "暂无持久记录")
        self.assertIn("首批 2 口（游标 260 到 261），来自 2 次启动，1 口完成时间未知",
                      retained_breath_history_text(header + old + new))
        for bad_data in (header + new + old, header + old, header + old + old,
                         struct.pack("<BBI", 1, 2, 260) + old + new):
            with self.subTest(bad_data=bad_data), self.assertRaises(CheckError):
                retained_breath_history_text(bad_data)


class EmotionCliTests(unittest.TestCase):
    def test_specialized_mode_dispatches_with_usb_preflight_and_selected_address(self):
        with patch("tools.check_s3.check_usb") as usb, patch("tools.check_s3.check_ble") as ble:
            self.assertEqual(main(["--emotion-link-test", "--port", "COM9", "--address", "AA:BB:CC:DD:EE:FF"]), 0)
            usb.assert_called_once_with("COM9")
            self.assertTrue(ble.await_args.kwargs["emotion_link_test"])
            self.assertEqual(ble.await_args.kwargs["address"], "AA:BB:CC:DD:EE:FF")

        with redirect_stderr(StringIO()), patch("tools.check_s3.check_ble") as ble, \
                patch("tools.check_s3.check_usb", side_effect=CheckError("USB 未就绪")):
            self.assertEqual(main(["--emotion-link-test", "--port", "COM9"]), 1)
            ble.assert_not_called()

    def test_specialized_mode_rejects_monitor_usb_only_and_other_modes(self):
        cases = (["--monitor", "5"], ["--usb-only", "--port", "COM9"], ["--guide-test", "default"])
        with redirect_stderr(StringIO()), patch("tools.check_s3.check_ble") as ble:
            for options in cases:
                with self.subTest(options=options), self.assertRaises(SystemExit) as failure:
                    main(["--emotion-link-test", *options])
                self.assertEqual(failure.exception.code, 2)
            ble.assert_not_called()


class EmotionLinkDispatchTests(unittest.IsolatedAsyncioTestCase):
    async def test_reconnect_stays_on_original_ble_address_and_closes_both_links(self):
        board = SimpleNamespace(address="AA:BB:CC:DD:EE:FF", name=DEVICE_NAME)
        other = SimpleNamespace(address="00:00:00:00:00:01", name=DEVICE_NAME)
        advert = SimpleNamespace(local_name=DEVICE_NAME)
        service = object()
        connections = []

        class Client:
            def __init__(self, device, *, timeout, winrt):
                self.device = device
                self.is_connected = False
                self.services = SimpleNamespace(get_service=self.get_service)
                connections.append(self)
                assert not winrt["use_cached_services"]

            def get_service(self, uuid):
                assert uuid == SERVICE_UUID
                return service

            async def connect(self):
                self.is_connected = True

            async def disconnect(self):
                self.is_connected = False

        scanner = SimpleNamespace(discover=AsyncMock(return_value={board.address: (board, advert)}),
                                  find_device_by_address=AsyncMock(side_effect=[other, board]))
        bleak = ModuleType("bleak")
        bleak.BleakClient = Client
        bleak.BleakScanner = scanner
        bleak_error = ModuleType("bleak.exc")
        bleak_error.BleakError = BackendError

        async def verify(client, initial_service, *, reconnect, report):
            self.assertTrue(client.is_connected)
            self.assertIs(initial_service, service)
            await client.disconnect()
            async with reconnect() as (reopened, reopened_service):
                self.assertIsNot(reopened, client)
                self.assertIs(reopened.device, board)
                self.assertIs(reopened_service, service)
                self.assertTrue(reopened.is_connected)
            self.assertFalse(reopened.is_connected)

        with patch.dict(sys.modules, {"bleak": bleak, "bleak.exc": bleak_error}), redirect_stdout(StringIO()), \
                patch("tools.check_s3.verify_emotion_link", side_effect=verify) as verify_mode:
            await check_ble(0, emotion_link_test=True)
        verify_mode.assert_awaited_once()
        self.assertEqual([conn.device for conn in connections], [board, board])
        self.assertFalse(any(conn.is_connected for conn in connections))
        self.assertEqual([entry.args for entry in scanner.find_device_by_address.await_args_list],
                         [(board.address,), (board.address,)])


class UsbGuideCliTests(unittest.TestCase):
    def test_uses_pinned_usb_probe_result_and_selected_ble_address(self):
        info = object()
        locator = object()
        with TemporaryDirectory() as directory, patch("tools.check_s3.check_usb", return_value=(locator, info)) as usb, \
                patch("tools.check_s3.check_ble") as ble:
            output = Path(directory) / "guide.wav"
            self.assertEqual(main(["--usb-guide-test", "--port", "COM9", "--address", "AA:BB:CC:DD:EE:FF",
                                   "--output", str(output)]), 0)
            usb.assert_called_once_with("COM9", require_usb_identity=True)
            self.assertEqual(ble.await_args.kwargs["usb_capture"].args, (locator, info))
            self.assertEqual(ble.await_args.kwargs["output"], output)
            self.assertEqual(ble.await_args.kwargs["address"], "AA:BB:CC:DD:EE:FF")

    def test_missing_inputs_and_failed_usb_probe_do_not_start_ble(self):
        with TemporaryDirectory() as directory, redirect_stderr(StringIO()), \
                patch("tools.check_s3.check_ble") as ble, \
                patch("tools.check_s3.check_usb", side_effect=CheckError("无法确认 USB 设备")) as usb:
            output = str(Path(directory) / "guide.wav")
            for options in (["--output", output], ["--port", "COM9"]):
                with self.subTest(options=options), self.assertRaises(SystemExit) as failure:
                    main(["--usb-guide-test", *options])
                self.assertEqual(failure.exception.code, 2)
            usb.assert_not_called()
            self.assertEqual(main(["--usb-guide-test", "--port", "COM9", "--output", output]), 1)
            usb.assert_called_once_with("COM9", require_usb_identity=True)
            ble.assert_not_called()
