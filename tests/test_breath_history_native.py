import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class BreathHistoryNativeTests(unittest.TestCase):
    def test_production_breath_history(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for the breath replay test")

        project = Path(__file__).resolve().parents[1]
        tests = project / "tests"
        fixture = tests / "breath_history_native" / "test_breath_history.c"
        app = project / "components" / "app"
        stubs = tests / "mock_mic_native" / "stubs"
        with tempfile.TemporaryDirectory() as output_dir:
            executable = Path(output_dir) / "test_breath_history.exe"
            subprocess.run(
                [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(stubs), "-I", str(app),
                 str(fixture), str(app / "breath_history.c"), "-o", str(executable)],
                check=True,
            )
            subprocess.run([str(executable)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
