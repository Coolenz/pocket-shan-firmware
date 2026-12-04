import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class BleStreamNativeTests(unittest.TestCase):
    def test_latest_request_and_connection_safety(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for BLE stream tests")

        tests = Path(__file__).resolve().parent
        fixture = tests / "ble_stream_native"
        connectivity = tests.parent / "components" / "connectivity"
        with tempfile.TemporaryDirectory() as output_dir:
            executable = Path(output_dir) / "test_ble_stream.exe"
            command = [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter"]
            for directory in (fixture / "stubs", connectivity, connectivity / "include"):
                command.extend(("-I", str(directory)))
            command.extend((str(fixture / "test_ble_stream.c"), str(connectivity / "canteen_ble.c"),
                            "-o", str(executable)))
            subprocess.run(command, check=True)
            subprocess.run([str(executable)], check=True, timeout=10)
