import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class I2sMicNativeTests(unittest.TestCase):
    def test_production_i2s_worker(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for the I2S worker test")

        project = Path(__file__).resolve().parents[1]
        fixture = project / "tests" / "i2s_mic_native"
        driver = project / "components" / "drivers" / "toy_i2s_mic"
        with tempfile.TemporaryDirectory() as output_dir:
            executable = Path(output_dir) / "test_i2s_mic.exe"
            subprocess.run(
                [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                 "-I", str(fixture / "stubs"), "-I", str(driver / "include"),
                 str(fixture / "test_i2s_mic.c"), str(driver / "toy_i2s_mic.c"), "-o", str(executable)],
                check=True,
            )
            for arguments in ([], ["enable"], ["callback"], ["task"], ["clock-retry"], ["pdm"]):
                with self.subTest(arguments=arguments):
                    subprocess.run([str(executable), *arguments], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
