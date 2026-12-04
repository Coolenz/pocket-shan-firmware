import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class UsbOtaBootNativeTests(unittest.TestCase):
    def test_pending_image_recovery_policy(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for OTA startup tests")

        tests = Path(__file__).resolve().parent
        fixture = tests / "usb_ota_boot_native"
        component = tests.parent / "components" / "usb_ota"
        with tempfile.TemporaryDirectory() as output_dir:
            executable = Path(output_dir) / "test_ota_boot.exe"
            command = [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror"]
            for directory in (fixture / "stubs", tests / "boot_native" / "stubs", component / "include", component):
                command.extend(("-I", str(directory)))
            command.extend((str(fixture / "test_ota_boot.c"), str(component / "startup.c"), "-o", str(executable)))
            subprocess.run(command, check=True)
            subprocess.run([str(executable)], check=True, timeout=10)
