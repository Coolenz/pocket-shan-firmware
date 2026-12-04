import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class FsrNativeTests(unittest.TestCase):
    def test_real_sampling_policy_and_driver_recover_from_adc_faults(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for the FSR test")

        tests = Path(__file__).resolve().parent
        fixture = tests / "fsr_native"
        components = tests.parent / "components"
        bsp = components / "bsp"
        driver = components / "drivers" / "toy_fsr"
        with tempfile.TemporaryDirectory() as output_dir:
            executable = Path(output_dir) / "test_bsp_fsr.exe"
            command = [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror"]
            for directory in (fixture / "stubs", bsp, bsp / "include", driver / "include"):
                command.extend(("-I", str(directory)))
            command.extend((str(fixture / "test_bsp_fsr.c"), str(bsp / "bsp_fsr.c"),
                            str(driver / "toy_fsr.c"), "-o", str(executable)))
            subprocess.run(command, check=True)
            subprocess.run([str(executable)], check=True, timeout=10)
