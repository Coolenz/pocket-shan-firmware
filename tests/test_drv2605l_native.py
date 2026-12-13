import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class Drv2605lNativeTests(unittest.TestCase):
    def test_erm_registers_faults_and_cutoff(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for DRV2605L tests")
        tests = Path(__file__).resolve().parent
        fixture = tests / "drv2605l_native"
        driver = tests.parent / "components" / "drivers" / "toy_drv2605l"
        with tempfile.TemporaryDirectory() as output_dir:
            executable = Path(output_dir) / "test_drv2605l.exe"
            command = [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror"]
            for directory in (fixture / "stubs", driver / "include"):
                command.extend(("-I", str(directory)))
            command.extend((str(fixture / "test_drv2605l.c"), str(driver / "toy_drv2605l.c"),
                            "-o", str(executable)))
            subprocess.run(command, check=True)
            subprocess.run([str(executable)], check=True, timeout=10)
