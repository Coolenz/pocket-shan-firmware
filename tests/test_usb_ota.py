"""Exercise USB OTA over an in-memory serial transport."""

from contextlib import redirect_stderr, redirect_stdout
import hashlib
from io import StringIO
from pathlib import Path
import struct
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from zlib import crc32


TOOLS = Path(__file__).resolve().parents[1] / "tools"
with patch.object(sys, "path", [str(TOOLS), *sys.path]):
    import check_s3
    import usb_ota
    from usb_ota_port import NATIVE_USB_SERIAL_JTAG, OtaPort, list_ports


ORIGINAL = "11" * 32
EXPECTED = "29" * 32
UNEXPECTED = "43" * 32
PORT = "COM9"
REOPENED_PORT = "COM12"
CAPACITY = 2 * 1024 * 1024


def app_image(*, append_digest=True):
    header = bytearray(24)
    header[0] = 0xE9
    header[1] = 1
    header[12:14] = b"\x09\x00"
    header[23] = int(append_digest)
    segment = bytearray(i // 256 for i in range(2 * usb_ota.CHUNK_SIZE + 256))
    segment[:4] = b"\x32\x54\xcd\xab"
    segment[144:176] = bytes.fromhex(EXPECTED)
    checksum = 0xEF
    for value in segment:
        checksum ^= value
    image = bytes(header) + struct.pack("<II", 0x3C000020, len(segment)) + segment
    image += bytes(15 - len(image) % 16) + bytes([checksum])
    return image + hashlib.sha256(image).digest() if append_digest else image


class Clock:
    def __init__(self):
        self.now = 0.0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        self.now += seconds


class Link:
    def __init__(self, device, port):
        self.device = device
        self.port = port
        self.reads = []
        self.read_failure = None

    def __enter__(self):
        return self

    def __exit__(self, *_):
        return False

    def reset_input_buffer(self):
        self.reads.clear()

    def reply(self, line):
        self.reads.append(line + b"\n")

    def write(self, data):
        written = self.device.write(self, data)
        return len(data) if written is None else written

    def read_until(self, expected=b"\n", size=None):
        if self.read_failure is not None:
            failure, self.read_failure = self.read_failure, None
            raise failure
        if self.reads:
            return self.reads.pop(0)
        self.device.clock.sleep(0.25)
        return b""


class Device:
    def __init__(self, testcase, image, clock):
        self.testcase = testcase
        self.image = image
        self.clock = clock
        self.port = PORT
        self.slot = "ota_0"
        self.elf = ORIGINAL
        self.capacity = CAPACITY
        self.layout = None
        self.ble_reply = None
        self.layout_after_upload = None
        self.recovery = None
        self.recovery_after_upload = None
        self.interrupt_chunk = None
        self.timeout_on_interrupt = False
        self.disconnect_on_last = False
        self.short_final_write = False
        self.hide_done = False
        self.recording = False
        self.reject_commit = None
        self.rollback = False
        self.wrong_after = False
        self.change_on_probe = None
        self.change_before_retry = False
        self.renumber = False
        self.receiver_idle_at = 0.0
        self.interrupted_at = None
        self.info_times = []
        self.begin_ports = []
        self.transfers = []
        self.info_count_at_commit = None

    def open_port(self, port):
        if port != self.port:
            raise usb_ota.serial.SerialException(f"{port} is gone")
        return Link(self, port)

    def write(self, link, data):
        if data == b"\nUOTA BLE\n":
            if self.ble_reply:
                link.reply(self.ble_reply)
            return
        if data.strip() == b"UOTA LAYOUT":
            layout = self.layout_after_upload if self.elf == EXPECTED and self.layout_after_upload else self.layout
            if isinstance(layout, tuple):
                digits = " ".join(map(str, layout))
                link.reply(f"UOTA LAYOUT 1 {digits}".encode("ascii"))
            elif layout:
                link.reply(layout)
            return
        if data.strip() == b"UOTA INFO":
            self.info_times.append(self.clock.now)
            if self.clock.now < self.receiver_idle_at:
                # Bytes are still treated as raw image data after the previous uploader exited.
                self.receiver_idle_at = self.clock.now + 5
                return
            if len(self.info_times) == self.change_on_probe:
                self.elf = UNEXPECTED
            if self.interrupted_at is not None:
                self.testcase.assertGreaterEqual(
                    self.clock.now - self.interrupted_at, 5,
                    "probing during a partial image can feed command bytes to its receiver",
                )
            info = f"UOTA INFO 1 {self.slot} {self.capacity} {self.elf}"
            if self.recovery:
                info += f" {self.recovery}"
            link.reply(info.encode("ascii"))
            return
        if data.startswith(b"UOTA BEGIN "):
            image_digest = hashlib.sha256(self.image).hexdigest()
            expected = f"UOTA BEGIN {len(self.image)} {image_digest}".encode("ascii")
            self.testcase.assertEqual(data.strip(), expected)
            self.begin_ports.append(link.port)
            if self.recording:
                link.reply(b"UOTA ERROR RECORDING")
                return
            self.transfers.append(bytearray())
            link.reply(b"UOTA READY")
            return

        self.testcase.assertTrue(self.transfers, "wrote image bytes before sending BEGIN")
        payload = self.transfers[-1]
        self.testcase.assertEqual(data, self.image[len(payload):len(payload) + usb_ota.CHUNK_SIZE])
        if self.short_final_write and len(payload) + len(data) == len(self.image):
            written = len(data) // 2
            payload.extend(data[:written])
            self.interrupted_at = self.clock.now
            return written
        payload.extend(data)
        if len(payload) < len(self.image):
            if len(self.transfers) == 1 and len(payload) == self.interrupt_chunk:
                self.interrupted_at = self.clock.now
                if self.change_before_retry:
                    self.elf = UNEXPECTED
                if self.renumber:
                    self.port = REOPENED_PORT
                if not self.timeout_on_interrupt:
                    link.read_failure = usb_ota.serial.SerialException("lost USB during upload")
            else:
                link.reply(b"UOTA NEXT")
            return

        if self.reject_commit:
            link.reply(self.reject_commit)
            return
        self.info_count_at_commit = len(self.info_times)
        if not self.rollback:
            self.slot = "ota_1" if self.slot == "ota_0" else "ota_0"
            self.elf = UNEXPECTED if self.wrong_after else EXPECTED
            self.recovery = self.recovery_after_upload
        if self.renumber:
            self.port = REOPENED_PORT
        if self.disconnect_on_last:
            raise usb_ota.serial.SerialException("lost USB during final write")
        if not self.hide_done:
            link.reply(b"UOTA DONE")


class UsbOtaTest(unittest.TestCase):
    def setUp(self):
        temp_dir = Path(self.enterContext(TemporaryDirectory()))
        self.image = app_image()
        self.path = temp_dir / "firmware.bin"
        self.path.write_bytes(self.image)
        self.clock = Clock()
        self.device = Device(self, self.image, self.clock)
        self.enterContext(redirect_stdout(StringIO()))
        self.enterContext(patch.object(usb_ota, "time", self.clock))
        self.enterContext(patch.object(usb_ota, "open_port", self.device.open_port))
        self.locator = self.enterContext(patch.object(usb_ota, "OtaPort")).return_value
        self.locator.original_port = PORT
        self.locator.resolve.side_effect = lambda: self.device.port
        self.locator.has_usb_identity = True

    def test_same_running_elf_skips_writes(self):
        self.device.elf = EXPECTED
        usb_ota.install(PORT, self.path)
        self.assertEqual(self.device.transfers, [])

    def test_host_rejects_broken_images_before_using_usb_even_with_same_elf(self):
        self.device.elf = EXPECTED
        broken_size = bytearray(self.image)
        struct.pack_into("<I", broken_size, 28, len(self.image) * 2)
        damaged_data = self.image[:340] + bytes([self.image[340] ^ 1]) + self.image[341:]
        damaged_hash = self.image[:-1] + bytes([self.image[-1] ^ 1])
        for label, image in (
            ("truncated", self.image[:360]), ("segment length", bytes(broken_size)),
            ("checksum", damaged_data), ("digest", damaged_hash), ("trailer", self.image + b"unexpected"),
        ):
            with self.subTest(label=label), self.assertRaises(usb_ota.OtaError):
                usb_ota.install_image(self.locator, None, image, "damaged.bin")
        self.assertEqual(self.device.info_times, [])
        self.assertEqual(self.device.begin_ports, [])

    def test_project_image_accepts_digestless_padding_and_secure_boot_v2_structural_trailer(self):
        unsigned = app_image(append_digest=False)
        self.assertEqual(usb_ota.image_elf_sha(unsigned + b"\xff" * 44), EXPECTED)
        block = b"\xe7\x02" + bytes(1194)
        block += struct.pack("<I", crc32(block)) + bytes(16)
        prefix = self.image + b"\xff" * (-len(self.image) % 4096)
        signed_shape = prefix + block + b"\xff" * (4096 - len(block))
        self.assertEqual(usb_ota.image_elf_sha(signed_shape), EXPECTED)
        broken_sig_block = prefix + block[:4] + b"x" + block[5:] + b"\xff" * (4096 - len(block))
        with self.assertRaisesRegex(usb_ota.OtaError, "末尾"):
            usb_ota.image_elf_sha(broken_sig_block)

    def test_old_firmware_can_be_updated_but_legacy_partition_layout_is_reported(self):
        for starting_slot in ("ota_0", "ota_1"):
            with self.subTest(starting_slot=starting_slot):
                self.device.slot = starting_slot
                self.device.elf = ORIGINAL
                self.device.capacity = 0x7f0000
                self.device.layout_after_upload = usb_ota.LEGACY_LAYOUT
                port, layout, skipped = usb_ota.install(PORT, self.path)
                self.assertEqual(port, PORT)
                self.assertNotEqual(layout.slot, starting_slot)
                self.assertEqual(layout.layout_state, "legacy")
                self.assertFalse(skipped)
        self.assertEqual(self.device.transfers, [self.image, self.image])

    def test_layout_probe_reports_recording_area_and_handles_missing_or_malformed_replies(self):
        for reply, expected in ((usb_ota.RECORDING_LAYOUT, "ready"),
                                ((0x10000, 0x7f0000, 0x800000, 0x200000, 0, 0), "different"),
                                (b"UOTA LAYOUT 1 1 2 3 4 5 4294967296", "unknown"),
                                (b"UOTA LAYOUT 1 1 2 3 4 0 6291456", "unknown"),
                                (None, "unknown")):
            with self.subTest(reply=reply):
                self.device.layout = reply
                self.assertEqual(usb_ota.probe(PORT)[2].layout_state, expected)
        self.assertEqual(self.device.transfers, [])

    def test_standalone_layout_query_does_not_require_info(self):
        self.device.layout = usb_ota.LEGACY_LAYOUT
        output = StringIO()
        with redirect_stdout(output):
            usb_ota.layout_only(PORT)
        self.assertIn("旧分区表", output.getvalue())
        self.assertIn("audio 分区缺失", output.getvalue())
        self.assertEqual(self.device.info_times, [])
        self.assertEqual(self.device.transfers, [])

    def test_ble_query_only_reads_status(self):
        self.device.ble_reply = b"UOTA BLE 1 AA:BB:CC:0D:EE:FF 1 1 0 100 4294967295 -7"
        output = StringIO()
        with patch.object(sys, "argv", ["usb_ota.py", "--port", PORT, "--ble"]), redirect_stdout(output):
            usb_ota.main()
        for text in ("AA:BB:CC:0D:EE:FF", "已同步", "正在广播", "未连接", "100 ms", "4294967295 次", "-7"):
            self.assertIn(text, output.getvalue())
        self.device.ble_reply = b"UOTA BLE 1 aa:bb:cc:0d:ee:ff 1 0 1 0 2 0"
        self.assertEqual(usb_ota.get_ble_status(self.device.open_port(PORT)),
                         usb_ota.BleStatus("AA:BB:CC:0D:EE:FF", True, False, True, 0, 2, 0))
        self.assertFalse(self.device.info_times or self.device.begin_ports)

    def test_ble_query_rejects_bad_replies_and_times_out_on_legacy_without_uploading(self):
        prefix = b"UOTA BLE 1 AA:BB:CC:DD:EE:FF "
        for reply in (None, b"UOTA ERROR ESP_ERR_NOT_SUPPORTED", b"UOTA BLE 1 broken 1 1 0 100 1 0",
                      prefix + b"1 2 0 100 1 0", prefix + b"1 1 0 65536 1 0",
                      prefix + b"1 1 0 100 4294967296 0", prefix + b"1 1 0 100 1 -2147483649"):
            self.device.ble_reply = reply
            args = ["usb_ota.py", "--port", PORT, "--ble", "--force", str(self.path)]
            with self.subTest(reply=reply), patch.object(sys, "argv", args), redirect_stderr(StringIO()) as errors:
                with self.assertRaises(SystemExit) as stopped:
                    usb_ota.main()
                self.assertEqual(stopped.exception.code, 1)
                self.assertIn("超时" if reply is None else "蓝牙状态", errors.getvalue())
        self.assertLess(self.clock.now, 3)
        self.assertFalse(self.device.info_times or self.device.begin_ports)

    def test_usb_acceptance_reports_the_pinned_boards_renumbered_port(self):
        vid, pid = NATIVE_USB_SERIAL_JTAG
        old_port = SimpleNamespace(device=PORT, vid=vid, pid=pid, serial_number="board-a", location="1-2")
        active = SimpleNamespace(device=REOPENED_PORT, vid=vid, pid=pid, serial_number="board-a", location="1-2")
        self.device.port = REOPENED_PORT
        self.device.layout = usb_ota.RECORDING_LAYOUT
        output = StringIO()
        with (patch.object(usb_ota, "OtaPort", OtaPort),
              patch.object(list_ports, "comports", side_effect=[[old_port], [active], [active]]), redirect_stdout(output)):
            self.assertEqual(check_s3.main(["--port", PORT, "--usb-only"]), 0)
        self.assertIn(f"USB OTA  {REOPENED_PORT}", output.getvalue())
        self.assertNotIn(PORT, output.getvalue())
        self.assertEqual(len(self.device.info_times), 1)
        self.assertEqual(self.device.transfers, [])

    def test_usb_acceptance_distinguishes_missing_backup_slot_from_no_reply(self):
        for reply, message in ((b"UOTA ERROR ESP_ERR_NOT_FOUND", "没有可用的备用 OTA 分区"),
                               (None, "USB OTA 服务没有响应")):
            with self.subTest(reply=reply):
                def respond(link, request):
                    self.assertEqual(request.strip(), b"UOTA INFO")
                    if reply is not None:
                        link.reply(reply)

                stderr = StringIO()
                with patch.object(self.device, "write", side_effect=respond) as write, redirect_stderr(stderr):
                    self.assertEqual(check_s3.main(["--port", PORT, "--usb-only"]), 1)
                self.assertIn(message, stderr.getvalue())
                if reply is not None:
                    self.assertIn("--layout", stderr.getvalue())
                    write.assert_called_once()
        self.assertEqual(self.device.transfers, [])

    def test_failed_usb_preflight_skips_each_dedicated_ble_check(self):
        self.device.recovery = "RECOVERY_BSP"
        output = str(self.path.with_name("capture.opus"))
        modes = (["--guide-test", "default"], ["--standby-test"], ["--input-test"],
                 ["--record-test", "1", "--output", output], ["--nose-record-test", "--output", output])
        for mode in modes:
            stderr = StringIO()
            with (self.subTest(mode=mode), redirect_stderr(stderr),
                  patch.object(check_s3, "find_ffmpeg", return_value=None),
                  patch.object(check_s3, "check_ble") as ble):
                self.assertEqual(check_s3.main(["--port", PORT, *mode]), 1)
                self.assertIn("USB 恢复模式", stderr.getvalue())
                ble.assert_not_called()
        self.assertEqual(self.device.transfers, [])
        self.assertFalse(Path(output).exists())

    def test_combined_monitor_still_reads_ble_after_usb_preflight_failure(self):
        self.device.layout = usb_ota.LEGACY_LAYOUT
        stderr = StringIO()
        with redirect_stderr(stderr), patch.object(check_s3, "check_ble") as ble:
            self.assertEqual(check_s3.main(["--port", PORT, "--monitor", "1"]), 1)
            self.assertIn("旧分区表", stderr.getvalue())
            ble.assert_awaited_once()
            self.assertEqual(ble.await_args.args, (1,))

    def test_dedicated_ble_check_accepts_successful_preflight_or_ble_only(self):
        self.device.layout = usb_ota.RECORDING_LAYOUT
        with patch.object(check_s3, "check_ble") as ble:
            for args in ([], ["--port", PORT]):
                with self.subTest(args=args):
                    ble.reset_mock()
                    self.assertEqual(check_s3.main([*args, "--guide-test", "default"]), 0)
                    ble.assert_awaited_once()
                    self.assertEqual(ble.await_args.kwargs["guide_test"], "default")
        self.assertEqual(len(self.device.info_times), 1)

    def test_cli_reports_layout_exit_code_without_repeating_a_successful_app_upload(self):
        self.device.capacity = 0x7f0000
        self.device.layout_after_upload = usb_ota.LEGACY_LAYOUT
        args = ["usb_ota.py", "--port", PORT, str(self.path)]
        with patch.object(sys, "argv", args), self.assertRaises(SystemExit) as stopped:
            usb_ota.main()
        self.assertEqual(stopped.exception.code, 2)
        self.assertEqual(self.device.elf, EXPECTED)
        self.assertEqual(self.device.transfers, [self.image])

    def test_info_recognizes_recovery_causes_and_rejects_unknown_state(self):
        for wire_state, error in (("RECOVERY_BSP", "bsp"), ("RECOVERY_APP", "app"), ("RECOVERY_VERIFY", "verify")):
            with self.subTest(wire_state=wire_state):
                self.device.recovery = wire_state
                self.assertEqual(usb_ota.probe(PORT)[2], usb_ota.DeviceInfo("ota_0", CAPACITY, ORIGINAL, error))
        self.device.recovery = "RECOVERY_UNKNOWN"
        with self.assertRaisesRegex(usb_ota.OtaError, "未知的 USB OTA 启动状态"):
            usb_ota.install(PORT, self.path)
        self.assertEqual(self.device.transfers, [])

    def test_matching_image_is_uploaded_to_repair_a_recovery_boot(self):
        self.device.elf = EXPECTED
        self.device.recovery = "RECOVERY_BSP"
        locator, _, before = usb_ota.probe(PORT)
        progress = []
        result = usb_ota.install_image(locator, before, self.image, "repair.bin", report=progress.append)
        self.assertEqual(result, (PORT, usb_ota.DeviceInfo("ota_1", CAPACITY, EXPECTED), False))
        self.assertEqual(self.device.transfers, [self.image])
        self.assertIn("板级初始化失败", progress[0])

    def test_expected_slot_and_hash_in_recovery_fail_without_rewrite(self):
        self.device.recovery_after_upload = "RECOVERY_APP"
        self.device.renumber = True
        self.device.hide_done = True
        progress = []
        with self.assertRaisesRegex(usb_ota.RecoveryBootError, "应用启动失败") as caught:
            usb_ota.install_image(self.locator, None, self.image, "release.bin", report=progress.append)
        self.assertEqual(caught.exception.port, REOPENED_PORT)
        self.assertEqual(caught.exception.info, usb_ota.DeviceInfo("ota_1", CAPACITY, EXPECTED, "app"))
        self.assertEqual(self.device.transfers, [self.image])
        self.assertFalse(any("升级成功" in message for message in progress))

    def test_programmatic_install_returns_confirmed_port_info_and_progress(self):
        self.device.renumber = True
        locator, port, before = usb_ota.probe(PORT)
        self.assertEqual(port, PORT)
        self.assertEqual(before, usb_ota.DeviceInfo("ota_0", CAPACITY, ORIGINAL))
        progress = []
        result = usb_ota.install_image(locator, before, self.image, "release.bin", report=progress.append)
        self.assertEqual(result, (REOPENED_PORT, usb_ota.DeviceInfo("ota_1", CAPACITY, EXPECTED), False))
        self.assertEqual(self.device.transfers, [self.image])
        self.assertIn("release.bin", progress[0])
        self.assertIn("确认重启", progress[1])
        self.assertIn(REOPENED_PORT, progress[2])

    def test_programmatic_skip_rechecks_the_original_snapshot(self):
        self.device.elf = EXPECTED
        locator, _, before = usb_ota.probe(PORT)
        progress = []
        result = usb_ota.install_image(locator, before, self.image, "release.bin", report=progress.append)
        self.assertEqual(result, (PORT, before, True))
        self.assertIn("已在 ota_0", progress[0])
        self.device.elf = UNEXPECTED
        with self.assertRaisesRegex(usb_ota.OtaError, "查询后检测到"):
            usb_ota.install_image(locator, before, self.image, "release.bin", report=progress.append)
        self.assertEqual(self.device.transfers, [])

    def test_serial_pinning_requires_readable_unique_board_serial_before_open(self):
        vid, pid = NATIVE_USB_SERIAL_JTAG
        listed = SimpleNamespace(device=PORT, vid=vid, pid=pid, serial_number="7&11B51&0&0000", location="1-2")
        with patch.object(usb_ota, "OtaPort", OtaPort), patch.object(list_ports, "comports", return_value=[listed]):
            with self.assertRaisesRegex(usb_ota.OtaError, "USB 设备序列号"):
                usb_ota.probe(PORT, require_usb_identity=True)
        self.assertEqual(self.device.info_times, [])

    def test_programmatic_install_does_not_write_to_a_board_on_reused_port(self):
        vid, pid = NATIVE_USB_SERIAL_JTAG
        listed = SimpleNamespace(device=PORT, vid=vid, pid=pid, serial_number="board-a", location="1-2")
        with patch.object(usb_ota, "OtaPort", OtaPort), patch.object(list_ports, "comports", return_value=[listed]):
            locator, _, before = usb_ota.probe(PORT, require_usb_identity=True)
            listed.serial_number = "board-b"
            with self.assertRaisesRegex(usb_ota.OtaError, "设备标识"):
                usb_ota.install_image(locator, before, self.image, "release.bin", retries=0)
        self.assertEqual(self.device.transfers, [])
        self.assertEqual(len(self.device.info_times), 1)

    def test_programmatic_install_rechecks_usb_identity_after_opening(self):
        vid, pid = NATIVE_USB_SERIAL_JTAG
        listed = SimpleNamespace(device=PORT, vid=vid, pid=pid, serial_number="board-a", location="1-2")

        def open_after_port_reassignment(port):
            listed.serial_number = "board-b"
            return self.device.open_port(port)

        with patch.object(usb_ota, "OtaPort", OtaPort), patch.object(list_ports, "comports", return_value=[listed]):
            locator, _, before = usb_ota.probe(PORT, require_usb_identity=True)
            with patch.object(usb_ota, "open_port", side_effect=open_after_port_reassignment):
                with self.assertRaisesRegex(usb_ota.OtaError, "设备标识"):
                    usb_ota.install_image(locator, before, self.image, "release.bin", retries=0)
        self.assertEqual(self.device.transfers, [])
        self.assertEqual(len(self.device.info_times), 1)

    def test_fragmented_reply_and_overlong_line_with_protocol_suffix(self):
        connection = Link(self.device, PORT)
        connection.reads.extend([b"x" * 128, b"UOTA DONE\n", b"UOTA ", b"NEXT\n"])
        self.assertEqual(usb_ota.read_reply(connection, 1), b"UOTA NEXT")

    def test_info_probes_allow_previous_receiver_to_leave_binary_mode(self):
        self.device.receiver_idle_at = 5
        usb_ota.install(PORT, self.path)
        self.assertEqual(self.device.transfers, [self.image])
        first, second = self.device.info_times[:2]
        self.assertGreaterEqual(second - first, 5)

    def test_force_reinstalls_same_elf_and_verifies_other_slot(self):
        self.device.elf = EXPECTED
        usb_ota.install(PORT, self.path, force=True)
        self.assertEqual(self.device.transfers, [self.image])
        self.assertEqual(self.device.slot, "ota_1")

    def test_image_larger_than_target_never_sends_begin(self):
        self.device.capacity = len(self.image) - 1
        with self.assertRaises(usb_ota.OtaError):
            usb_ota.install(PORT, self.path)
        self.assertEqual(self.device.transfers, [])

    def test_interrupted_transfer_waits_and_restarts_from_begin_on_same_device(self):
        self.device.interrupt_chunk = usb_ota.CHUNK_SIZE
        self.device.renumber = True

        def enumerated():
            vid, pid = NATIVE_USB_SERIAL_JTAG
            original = SimpleNamespace(
                device=self.device.port, vid=vid, pid=pid, serial_number="selected-board", location="1-2",
            )
            if self.device.port == PORT:
                return [original]
            replacement = SimpleNamespace(
                device=PORT, vid=vid, pid=pid, serial_number="other-board", location="1-3",
            )
            return [replacement, original]

        with patch.object(usb_ota, "OtaPort", OtaPort), patch.object(list_ports, "comports", side_effect=enumerated):
            usb_ota.install(PORT, self.path, retries=1)
        self.assertEqual(self.device.begin_ports, [PORT, REOPENED_PORT])
        self.assertEqual(self.device.transfers, [self.image[:usb_ota.CHUNK_SIZE], self.image])

    def test_missing_next_retries_from_begin(self):
        self.device.interrupt_chunk = usb_ota.CHUNK_SIZE
        self.device.timeout_on_interrupt = True
        usb_ota.install(PORT, self.path, retries=1)
        self.assertEqual(self.device.transfers, [self.image[:usb_ota.CHUNK_SIZE], self.image])

    def test_unidentified_port_is_not_automatically_rewritten(self):
        self.locator.has_usb_identity = False
        self.device.interrupt_chunk = usb_ota.CHUNK_SIZE
        with self.assertRaises(usb_ota.OtaError):
            usb_ota.install(PORT, self.path, retries=2)
        self.assertEqual(self.device.transfers, [self.image[:usb_ota.CHUNK_SIZE]])

    def test_changed_running_image_prevents_retry(self):
        self.device.interrupt_chunk = usb_ota.CHUNK_SIZE
        self.device.change_before_retry = True
        with self.assertRaises(usb_ota.OtaError):
            usb_ota.install(PORT, self.path, retries=2)
        self.assertEqual(self.device.transfers, [self.image[:usb_ota.CHUNK_SIZE]])

    def test_changed_image_between_probes_never_sends_begin(self):
        self.device.change_on_probe = 2
        with self.assertRaises(usb_ota.OtaError):
            usb_ota.install(PORT, self.path)
        self.assertEqual(self.device.transfers, [])

    def test_explicit_device_error_never_retries(self):
        self.device.reject_commit = b"UOTA ERROR ESP_ERR_INVALID_CRC"
        with self.assertRaisesRegex(usb_ota.OtaError, "ESP_ERR_INVALID_CRC"):
            usb_ota.install(PORT, self.path, retries=2)
        self.assertEqual(self.device.transfers, [self.image])

    def test_recording_refuses_upload_until_manual_retry(self):
        self.device.recording = True
        with self.assertRaisesRegex(usb_ota.OtaError, "正在录音或处理板载录音文件"):
            usb_ota.install(PORT, self.path, retries=2)
        self.assertEqual(self.device.begin_ports, [PORT])
        self.assertEqual(self.device.transfers, [])
        self.assertEqual(self.device.slot, "ota_0")
        self.assertEqual(usb_ota.wait_for_info(PORT).elf_sha, ORIGINAL)

        self.device.recording = False
        usb_ota.install(PORT, self.path)
        self.assertEqual(self.device.begin_ports, [PORT, PORT])
        self.assertEqual(self.device.transfers, [self.image])
        self.assertEqual(self.device.slot, "ota_1")

    def test_last_write_disconnect_checks_switched_slot_without_rewrite(self):
        self.device.disconnect_on_last = True
        self.device.renumber = True
        usb_ota.install(PORT, self.path, retries=2)
        self.assertEqual(self.device.transfers, [self.image])
        self.assertEqual(self.device.port, REOPENED_PORT)
        self.assertGreater(len(self.device.info_times), self.device.info_count_at_commit)

    def test_missing_done_checks_switched_slot_without_rewrite(self):
        self.device.hide_done = True
        usb_ota.install(PORT, self.path, retries=2)
        self.assertEqual(self.device.transfers, [self.image])
        self.assertGreater(len(self.device.info_times), self.device.info_count_at_commit)

    def test_short_final_write_only_checks_boot_result(self):
        self.device.short_final_write = True
        with self.assertRaises(usb_ota.OtaError):
            usb_ota.install(PORT, self.path, retries=2)
        final_offset = (len(self.image) - 1) // usb_ota.CHUNK_SIZE * usb_ota.CHUNK_SIZE
        transferred = final_offset + (len(self.image) - final_offset) // 2
        self.assertEqual(self.device.transfers, [self.image[:transferred]])
        self.assertIsNone(self.device.info_count_at_commit)

    def test_done_without_running_target_fails_without_rewrite(self):
        self.device.rollback = True
        with self.assertRaises(usb_ota.OtaError):
            usb_ota.install(PORT, self.path, retries=2)
        self.assertEqual(self.device.transfers, [self.image])
        self.assertEqual(self.device.slot, "ota_0")

    def test_forced_reinstall_requires_other_slot_even_with_matching_elf(self):
        self.device.elf = EXPECTED
        self.device.rollback = True
        with self.assertRaises(usb_ota.OtaError):
            usb_ota.install(PORT, self.path, force=True)
        self.assertEqual(self.device.transfers, [self.image])

    def test_other_slot_with_unexpected_elf_is_not_success(self):
        self.device.wrong_after = True
        with self.assertRaises(usb_ota.OtaError):
            usb_ota.install(PORT, self.path, retries=2)
        self.assertEqual(self.device.transfers, [self.image])
        self.assertEqual(self.device.slot, "ota_1")


if __name__ == "__main__":
    unittest.main()
