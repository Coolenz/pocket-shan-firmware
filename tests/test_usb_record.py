"""Exercise USB recording over an in-memory serial transport."""

from contextlib import nullcontext, redirect_stderr, redirect_stdout
from io import BytesIO, StringIO
from pathlib import Path
import struct
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import wave


TOOLS = Path(__file__).resolve().parents[1] / "tools"
with patch.object(sys, "path", [str(TOOLS), *sys.path]):
    import usb_ota
    import usb_record


PORT = "mock-serial"
AUDIO_HEADER = b"UOTA AUDIO 48000 480000 3\n"
AUDIO_END = b"\x00\x00UOTA AUDIO END\n"


class RecordingSerial:
    def __init__(self, response):
        self.response = response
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
        self.assertEqual(connection.writes, [b"\nUOTA RECORD\n"])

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
        self.assertEqual(connection.writes, [b"\nUOTA RECORD\n"])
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

    def test_microphone_busy_and_legacy_errors_explain_the_next_action(self):
        for code, message in (
            (b"MIC_BUSY", "请等待当前录音结束后重试"),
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
