"""Exercise USB recording over an in-memory serial transport."""

from contextlib import nullcontext, redirect_stderr, redirect_stdout
import errno
from io import BytesIO, StringIO
from pathlib import Path
import struct
import sys
from tempfile import NamedTemporaryFile, TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import wave


TOOLS = Path(__file__).resolve().parents[1] / "tools"
with patch.object(sys, "path", [str(TOOLS), *sys.path]):
    import usb_ota
    import usb_record


PORT = "mock-serial"
INFO_REQUEST = b"\nUOTA INFO\n"
RECORD_REQUEST = b"\nUOTA RECORD\n"
INFO_REPLY = b"UOTA INFO 1 ota_0 2097152 " + b"a" * 64 + b"\n"
MISSING_SLOT = b"UOTA ERROR ESP_ERR_NOT_FOUND\n"
AUDIO_HEADER = b"UOTA AUDIO 48000 480000 3\n"
AUDIO_END = b"\x00\x00UOTA AUDIO END\n"


class RecordingSerial:
    def __init__(self, response, *, info_reply=INFO_REPLY):
        self.response = response
        self.info_reply = info_reply
        self.pending = BytesIO()
        self.writes = []
        self.now = 0.0

    def __enter__(self):
        return self

    def __exit__(self, *_):
        return False

    def reset_input_buffer(self):
        self.pending = BytesIO()

    def write(self, data):
        self.writes.append(data)
        if data == INFO_REQUEST:
            self.pending = BytesIO(self.info_reply)
        else:
            assert data == RECORD_REQUEST
            self.pending = BytesIO(self.response)
        return len(data)

    def monotonic(self):
        return self.now

    def read(self, size):
        chunk = self.pending.read(min(size, 1 if size <= 2 else 137))
        if not chunk:
            self.now += 0.25
        return chunk

    def read_until(self, *, size):
        chunk = self.pending.readline(min(size, 7))
        if not chunk:
            self.now += 0.25
        return chunk


class RecoveringSerial(RecordingSerial):
    def __init__(self, response, *, busy_until=0.0, drop_first_probe=False, late_reply=b"", info_reply=INFO_REPLY):
        super().__init__(response, info_reply=info_reply)
        self.busy_until = busy_until
        self.drop_first_probe = drop_first_probe
        self.late_reply = late_reply
        self.command_times = []
        self.queued = []
        self.capture_times = []

    def write(self, data):
        assert data in (INFO_REQUEST, RECORD_REQUEST)
        self.command_times.append(self.now)
        self.writes.append(data)
        if not (self.drop_first_probe and len(self.writes) == 1 and data == INFO_REQUEST):
            self.queued.append(data)
        self.dispatch()
        return len(data)

    def dispatch(self):
        if self.now < self.busy_until or not self.queued:
            return
        parts = [self.pending.read()]
        for command in self.queued:
            if command == INFO_REQUEST:
                parts.append(b"\x00\x83\x00" + self.info_reply)
            else:
                self.capture_times.append(self.now)
                parts.extend((self.late_reply, self.response))
        self.pending = BytesIO(b"".join(parts))
        self.queued.clear()

    def read(self, size):
        self.dispatch()
        if self.now < self.busy_until:
            self.now += 0.25
            # Old PCM may resemble a partial protocol line. It must not arm a new capture.
            return (b"\x00\xf0\x00UOTA INFO 1 partial\n" * 20)[:size]
        return super().read(min(size, 43))

    def read_until(self, *, size):
        self.dispatch()
        if self.now < self.busy_until:
            self.now += 0.25
            return b"\x00" * size
        return super().read_until(size=size)


def pcm_frames(pcm, width, samples_per_block):
    block_size = width * samples_per_block
    frames = bytearray()
    for offset in range(0, len(pcm), block_size):
        block = pcm[offset:offset + block_size]
        frames.extend(struct.pack("<H", len(block) // width))
        frames.extend(block)
    return bytes(frames)


class UsbRecordTest(unittest.TestCase):
    def setUp(self):
        directory = TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.output = Path(directory.name) / "capture" / "recording.wav"
        self.stderr = StringIO()

    def run_record(self, response):
        connection = RecordingSerial(response)
        argv = ["usb_record.py", "--port", PORT, str(self.output)]
        with (
            patch.object(usb_record, "open_port", return_value=connection) as open_port,
            patch.object(usb_record, "time", connection),
            patch.object(usb_ota, "time", connection),
            patch.object(sys, "argv", argv),
            redirect_stdout(StringIO()),
            redirect_stderr(self.stderr),
        ):
            usb_record.main()
        open_port.assert_called_once_with(PORT)
        self.assertEqual(connection.writes, [INFO_REQUEST, RECORD_REQUEST])

    def test_writes_exact_48_khz_24_bit_wav(self):
        levels = list(range(-12, 13)) + list(range(11, -12, -1))
        period = b"".join((level * 174763).to_bytes(3, "little", signed=True) for level in levels)
        pcm = period * 10000
        self.run_record(AUDIO_HEADER + pcm_frames(pcm, 3, 960) + AUDIO_END)

        expected_header = struct.pack(
            "<4sI4s4sIHHIIHH4sI", b"RIFF", 1440036, b"WAVE", b"fmt ", 16, 1, 1,
            48000, 144000, 3, 24, b"data", 1440000,
        )
        with self.output.open("rb") as wav_file:
            self.assertEqual(wav_file.read(len(expected_header)), expected_header)
            self.assertEqual(wav_file.read(), pcm)

    def test_accepts_legacy_header_with_implicit_16_bit_width(self):
        pcm = b"\x00\x80\xff\x7f" * 40000
        self.run_record(b"UOTA AUDIO 8000 80000\n" + pcm_frames(pcm, 2, 960) + AUDIO_END)

        with wave.open(str(self.output), "rb") as wav_file:
            self.assertEqual(wav_file.getparams()[:5], (1, 2, 8000, 80000, "NONE"))
            self.assertEqual(wav_file.readframes(80000), pcm)

    def test_browser_recording_pins_the_usb_endpoint_and_wraps_original_pcm(self):
        pcm = b"\x40\x00\x80\xff\xfe\x7f" * 240000
        connection = RecordingSerial(AUDIO_HEADER + pcm_frames(pcm, 3, 960) + AUDIO_END)
        locator = SimpleNamespace(has_usb_serial=True)
        with (
            patch.object(usb_record, "OtaPort", return_value=locator) as pin,
            patch.object(usb_record, "_open_selected", return_value=nullcontext(("COM12", connection))) as open_selected,
            patch.object(usb_record, "time", connection),
            patch.object(usb_ota, "time", connection),
        ):
            result = usb_record.record_wav("COM9")
        pin.assert_called_once_with("COM9")
        open_selected.assert_called_once_with(locator)
        self.assertEqual(connection.writes, [INFO_REQUEST, RECORD_REQUEST])
        with wave.open(BytesIO(result), "rb") as audio:
            self.assertEqual(audio.getparams()[:5], (1, 3, 48000, 480000, "NONE"))
            self.assertEqual(audio.readframes(480000), pcm)

    def test_browser_recording_requires_a_native_usb_serial(self):
        with (
            patch.object(usb_record, "OtaPort", return_value=SimpleNamespace(has_usb_serial=False)),
            patch.object(usb_record, "_open_selected") as open_selected,
        ):
            with self.assertRaisesRegex(usb_ota.OtaError, "USB 设备序列号"):
                usb_record.record_wav("COM9")
        open_selected.assert_not_called()

    def test_prepared_recording_follows_the_original_usb_serial_after_renumbering(self):
        pcm = b"\x40\x00\x80\xff\xfe\x7f" * 240000
        connection = RecordingSerial(AUDIO_HEADER + pcm_frames(pcm, 3, 960) + AUDIO_END)
        selected = SimpleNamespace(device="COM9", vid=0x303a, pid=0x1001, serial_number="selected", location=None)
        replacement = SimpleNamespace(device="COM9", vid=0x303a, pid=0x1001, serial_number="replacement", location=None)
        ports = [selected]
        with (
            patch("usb_ota_port.list_ports.comports", side_effect=lambda: ports[:]),
            patch.object(usb_ota, "open_port", return_value=connection) as open_port,
            patch.object(usb_record, "time", connection),
            patch.object(usb_ota, "time", connection),
        ):
            capture = usb_record.prepare_record_wav("COM9")
            open_port.assert_not_called()
            selected.device = "COM12"
            ports[:] = [replacement, selected]
            result = capture()
        open_port.assert_called_once_with("COM12")
        self.assertEqual(connection.writes, [INFO_REQUEST, RECORD_REQUEST])
        with wave.open(BytesIO(result), "rb") as audio:
            self.assertEqual(audio.getparams()[:5], (1, 3, 48000, 480000, "NONE"))
            self.assertEqual(audio.readframes(480000), pcm)

    def test_prepared_recording_sends_no_commands_if_the_port_is_reused_while_opening(self):
        connection = RecordingSerial(b"")
        selected = SimpleNamespace(device="COM9", vid=0x303a, pid=0x1001, serial_number="selected", location=None)
        replacement = SimpleNamespace(device="COM9", vid=0x303a, pid=0x1001, serial_number="replacement", location=None)
        ports = [selected]

        def open_replacement(_):
            ports[:] = [replacement]
            return connection

        with (
            patch("usb_ota_port.list_ports.comports", side_effect=lambda: ports[:]),
            patch.object(usb_ota, "open_port", side_effect=open_replacement) as open_port,
        ):
            capture = usb_record.prepare_record_wav("COM9")
            with self.assertRaises(usb_ota.PortLocationError):
                capture()
        open_port.assert_called_once_with("COM9")
        self.assertEqual(connection.writes, [])

    def capture(self, connection):
        with patch.object(usb_record, "time", connection), patch.object(usb_ota, "time", connection):
            return usb_record.capture(connection)

    def test_retries_while_previous_capture_is_streaming_without_queuing_a_new_capture(self):
        pcm = b"\x12\x00\x80" * 480_000
        connection = RecoveringSerial(AUDIO_HEADER + pcm_frames(pcm, 3, 960) + AUDIO_END, busy_until=8)
        self.assertEqual(self.capture(connection), (48_000, 3, pcm))
        self.assertEqual(connection.writes, [INFO_REQUEST, RECORD_REQUEST])
        self.assertEqual(connection.command_times, [0, 8])
        self.assertEqual(connection.capture_times, [8])
        self.assertFalse(connection.queued)

    def test_capture_retries_a_swallowed_probe_and_ignores_delayed_diagnostics(self):
        pcm = b"\x00\x80" * 80_000
        response = b"UOTA AUDIO 8000 80000\n" + pcm_frames(pcm, 2, 960) + AUDIO_END
        connection = RecoveringSerial(response, drop_first_probe=True, late_reply=INFO_REPLY + MISSING_SLOT)
        self.assertEqual(self.capture(connection), (8000, 2, pcm))
        self.assertEqual(connection.writes, [INFO_REQUEST, INFO_REQUEST, RECORD_REQUEST])
        self.assertEqual(connection.command_times, [0, 12, 12])
        self.assertEqual(connection.capture_times, [12])

    def test_recording_remains_available_without_an_ota_backup_slot(self):
        pcm = b"\xaa\xbb\xcc" * 480_000
        connection = RecordingSerial(AUDIO_HEADER + pcm_frames(pcm, 3, 960) + AUDIO_END, info_reply=MISSING_SLOT)
        self.assertEqual(self.capture(connection), (48_000, 3, pcm))
        self.assertEqual(connection.writes, [INFO_REQUEST, RECORD_REQUEST])

    def test_no_record_command_is_queued_when_the_device_never_becomes_ready(self):
        connection = RecoveringSerial(b"", busy_until=25)
        with self.assertRaisesRegex(TimeoutError, "USB 串口未就绪"):
            self.capture(connection)
        self.assertEqual(connection.now, 16)
        self.assertEqual(connection.writes, [INFO_REQUEST, INFO_REQUEST])
        connection.now = 25
        connection.dispatch()
        self.assertFalse(connection.capture_times)

    def test_recovery_boot_is_reported_before_sending_the_record_command(self):
        connection = RecordingSerial(b"", info_reply=INFO_REPLY.rstrip() + b" RECOVERY_APP\n")
        with self.assertRaisesRegex(usb_ota.OtaError, "当前不支持 USB 原声录音"):
            self.capture(connection)
        self.assertEqual(connection.writes, [INFO_REQUEST])

    def test_a_late_probe_reply_without_an_audio_header_never_retries_recording(self):
        connection = RecoveringSerial(b"", late_reply=INFO_REPLY)
        with self.assertRaises(TimeoutError):
            self.capture(connection)
        self.assertEqual(connection.writes, [INFO_REQUEST, RECORD_REQUEST])
        self.assertEqual(connection.capture_times, [0])

    def test_does_not_save_incomplete_recording(self):
        responses = {
            "body interrupted": (AUDIO_HEADER + b"\x01\x00\x00\x00", "录音数据接收超时"),
            "terminator arrived early": (AUDIO_HEADER + AUDIO_END, "录音不完整"),
            "oversized block": (AUDIO_HEADER + struct.pack("<H", 961), "PCM 数据长度无效"),
        }
        for case, (response, error) in responses.items():
            with self.subTest(case=case):
                self.assert_record_fails(response, error)

    def test_does_not_save_when_device_reports_error(self):
        for response in (b"", AUDIO_HEADER + b"\x00\x00"):
            with self.subTest(response=response):
                self.assert_record_fails(response + b"UOTA ERROR ESP_ERR_TIMEOUT\n", "ESP_ERR_TIMEOUT")

    def test_cli_removes_partial_wav_after_write_failure(self):
        def broken_write(file, recording):
            file.write(b"RIFF partial")
            self.assertFalse(self.output.exists())
            raise OSError("disk write failed")

        with patch.object(usb_record, "write_wav", side_effect=broken_write):
            self.assert_save_fails(error="disk write failed")
        self.assertFalse(self.output.exists())
        self.assertEqual(list(self.output.parent.iterdir()), [])

    def test_cli_removes_partial_wav_after_close_failure(self):
        with patch.object(usb_record, "NamedTemporaryFile", self.staged_wav(close_error=True)):
            self.assert_save_fails(error="disk close failed")
        self.assertFalse(self.output.exists())
        self.assertEqual(list(self.output.parent.iterdir()), [])

    def test_cli_preserves_existing_and_newly_claimed_destinations(self):
        self.output.parent.mkdir()
        self.output.write_bytes(b"existing WAV")
        record = self.assert_save_fails(error="录音文件已存在")
        record.assert_not_called()
        self.assertEqual(self.output.read_bytes(), b"existing WAV")

        self.output.unlink()

        def competing_capture(port):
            self.output.write_bytes(b"concurrent WAV")
            return 48000, 3, b"\x40\x00\x80"

        record = self.assert_save_fails(error=f"录音文件已存在：{self.output}", during_record=competing_capture)
        record.assert_called_once_with(PORT)
        self.assertEqual(self.output.read_bytes(), b"concurrent WAV")

    def test_cli_preserves_a_destination_created_between_close_and_publication(self):
        def competing_write():
            self.output.write_bytes(b"independent WAV")

        for close_error in (False, True):
            with self.subTest(close_error=close_error):
                self.output.unlink(missing_ok=True)
                error = "disk close failed" if close_error else f"录音文件已存在：{self.output}"
                with patch.object(usb_record, "NamedTemporaryFile", self.staged_wav(competing_write, close_error)):
                    self.assert_save_fails(error=error)
                self.assertEqual(self.output.read_bytes(), b"independent WAV")
                self.assertEqual(list(self.output.parent.iterdir()), [self.output])

    def test_posix_fallback_for_unsupported_links_saves_and_preserves_existing_wav(self):
        self.output.parent.mkdir()
        staged = self.output.parent / "stage.tmp"
        staged.touch()
        recording = (48000, 3, b"\x40\x00\x80")
        with patch.object(Path, "hardlink_to", side_effect=OSError(errno.EOPNOTSUPP, "link unsupported")):
            usb_record.publish_posix_wav(staged, self.output, recording)
            with self.assertRaises(FileExistsError):
                usb_record.publish_posix_wav(staged, self.output, (48000, 3, b"replacement"))
        with wave.open(str(self.output), "rb") as wav:
            self.assertEqual(wav.getparams()[:5], (1, 3, 48000, 1, "NONE"))
            self.assertEqual(wav.readframes(1), recording[2])

    def test_cli_reports_when_the_staged_wav_cannot_be_removed(self):
        with (patch.object(usb_record, "NamedTemporaryFile", self.staged_wav(close_error=True)),
              patch.object(Path, "unlink", side_effect=PermissionError("access denied"))):
            self.assert_save_fails(error="disk close failed。清理暂存文件")
        self.assertIn("access denied", self.stderr.getvalue())
        self.assertFalse(self.output.exists())
        self.assertEqual(len(list(self.output.parent.glob(".usb-record-*.tmp"))), 1)

    def staged_wav(self, after_close=None, close_error=False):
        class Staged:
            def __init__(self, file):
                self.file = file

            def __enter__(self):
                return self.file

            def __exit__(self, *_):
                self.file.close()
                if after_close is not None:
                    after_close()
                if close_error:
                    raise OSError("disk close failed")

        def open_file(**kwargs):
            return Staged(NamedTemporaryFile(**kwargs))

        return open_file

    def assert_save_fails(self, *, error, during_record=None):
        self.stderr = StringIO()
        recording = (48000, 3, b"\x40\x00\x80")
        with (patch.object(usb_record, "record", return_value=recording, side_effect=during_record) as record,
              patch.object(sys, "argv", ["usb_record.py", "--port", PORT, str(self.output)]),
              redirect_stderr(self.stderr), self.assertRaises(SystemExit) as exit_error):
            usb_record.main()
        self.assertEqual(exit_error.exception.code, 1)
        self.assertIn(error, self.stderr.getvalue())
        return record

    def test_microphone_busy_and_legacy_errors_explain_the_next_action(self):
        for code, message in (
            (b"MIC_BUSY", "请等待设备空闲后重试"),
            (b"ESP_ERR_INVALID_STATE", "如正在录音，请等待结束后重试"),
            (b"ESP_ERR_NOT_SUPPORTED", "请确认设备已正常启动"),
        ):
            with self.subTest(code=code):
                self.assert_record_fails(b"UOTA ERROR " + code + b"\n", message)

    def assert_record_fails(self, response, error):
        self.stderr = StringIO()
        with self.assertRaises(SystemExit) as exit_error:
            self.run_record(response)
        self.assertEqual(exit_error.exception.code, 1)
        self.assertIn(error, self.stderr.getvalue())
        self.assertFalse(self.output.exists())
