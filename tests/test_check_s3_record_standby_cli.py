from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import AsyncMock, Mock, patch

from tools.check_s3 import DEVICE_NAME, SERVICE_UUID, UUID_STEM, main


class RecordStandbyCliTests(unittest.TestCase):
    def test_routes_the_opt_in_with_window_reconnect_and_preserves_short_ordinary_recording(self):
        board = SimpleNamespace(name=DEVICE_NAME, address="AA:BB:CC:DD:EE:FF")
        adv = SimpleNamespace(local_name=DEVICE_NAME)
        service = object()
        cases = (
            (15, ["--record-standby-test", "--transfer", "window", "--reconnect-test", "--require-fingerprint"], True),
            (1, [], False),
        )
        for seconds, options, standby in cases:
            with self.subTest(standby=standby), TemporaryDirectory() as temporary:
                client = SimpleNamespace(is_connected=True, connect=AsyncMock(), disconnect=AsyncMock(),
                                         services=SimpleNamespace(get_service=Mock(return_value=service)))
                bleak = SimpleNamespace(BleakClient=Mock(return_value=client),
                                        BleakScanner=SimpleNamespace(discover=AsyncMock(
                                            return_value={board.address: (board, adv)})))
                modules = {"bleak": bleak, "bleak.exc": SimpleNamespace(BleakError=OSError)}
                output = Path(temporary) / "capture.opus"
                with (patch.dict(sys.modules, modules), redirect_stdout(StringIO()),
                      patch("tools.check_s3.find_ffmpeg", return_value=None),
                      patch("tools.check_s3.verify_recording") as verify):
                    self.assertEqual(main(["--record-test", str(seconds), "--output", str(output), *options]), 0)
                client.services.get_service.assert_called_once_with(SERVICE_UUID)
                client.disconnect.assert_awaited_once()
                verify.assert_awaited_once()
                self.assertEqual(verify.await_args.args, (client, service, UUID_STEM, seconds, output))
                kwargs = verify.await_args.kwargs
                self.assertIs(kwargs["record_standby_test"], standby)
                self.assertEqual(kwargs["transfer_mode"], "window" if standby else "block")
                self.assertIs(kwargs["require_fingerprint"], standby)
                self.assertIsNone(kwargs["offline_reconnect"])
                self.assertEqual(callable(kwargs["reconnect"]), standby)

    def test_rejects_standalone_physical_short_and_offline_modes_before_ble(self):
        with TemporaryDirectory() as temporary, patch("tools.check_s3.check_ble") as ble:
            output = ["--output", str(Path(temporary) / "capture.opus")]
            cases = (
                ([], "录制至少 15 秒"),
                (["--nose-record-test", *output], "录制至少 15 秒"),
                (["--record-test", "14", *output], "录制至少 15 秒"),
                (["--record-test", "15", *output, "--record-offline-test"], "--record-offline-test 请分别运行"),
            )
            for args, message in cases:
                with self.subTest(args=args), redirect_stderr(StringIO()) as stderr:
                    with self.assertRaises(SystemExit) as failure:
                        main(["--record-standby-test", *args])
                    self.assertEqual(failure.exception.code, 2)
                    self.assertIn(message, stderr.getvalue())
            ble.assert_not_called()


if __name__ == "__main__":
    unittest.main()
