import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class UsbOtaTransportNativeTests(unittest.TestCase):
    def test_recording_guard_and_read_only_layout_on_production_usb_commands(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for the USB OTA transport test")

        tests = Path(__file__).resolve().parent
        fixture = tests / "usb_ota_transport_native"
        ota = tests.parent / "components" / "usb_ota"
        with tempfile.TemporaryDirectory() as output_dir:
            executable = Path(output_dir) / "test_usb_ota_transport.exe"
            command = [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-sign-compare"]
            for directory in (fixture / "stubs", ota, ota / "include"):
                command.extend(("-I", str(directory)))
            command.extend((str(fixture / "test_usb_ota_transport.c"), str(ota / "usb_ota.c"), "-o", str(executable)))
            subprocess.run(command, check=True)
            subprocess.run([str(executable)], check=True, timeout=10)
