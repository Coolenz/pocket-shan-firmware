import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class Sdp31NativeTests(unittest.TestCase):
    def test_production_worker_and_application_snapshot(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for the SDP31 worker test")

        tests = Path(__file__).resolve().parent
        fixture = tests / "sdp31_native"
        components = tests.parent / "components"
        bsp = components / "bsp"
        sdp31 = components / "drivers" / "toy_sdp31"
        with tempfile.TemporaryDirectory() as output_dir:
            executable = Path(output_dir) / "test_bsp_sdp31.exe"
            command = [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror"]
            for directory in (fixture / "stubs", tests / "mock_mic_native" / "stubs", bsp, sdp31 / "include"):
                command.extend(("-I", str(directory)))
            command.extend((str(fixture / "test_bsp_sdp31.c"), str(bsp / "bsp_sdp31.c"), "-o", str(executable)))
            subprocess.run(command, check=True)
            subprocess.run([str(executable)], check=True, timeout=10)
