import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class MockMicNativeTests(unittest.TestCase):
    def test_production_mock_mic(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for the mock microphone test")

        project_dir = Path(__file__).resolve().parents[1]
        fixture_dir = project_dir / "tests" / "mock_mic_native"
        driver_dir = project_dir / "components" / "drivers" / "toy_mock_mic"

        with tempfile.TemporaryDirectory() as output_dir:
            executable = Path(output_dir) / "test_mock_mic.exe"
            subprocess.run(
                [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror",
                 "-I", str(fixture_dir / "stubs"), "-I", str(driver_dir / "include"),
                 str(fixture_dir / "test_mock_mic.c"), str(driver_dir / "toy_mock_mic.c"),
                 "-o", str(executable)],
                check=True,
            )
            subprocess.run([str(executable)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
