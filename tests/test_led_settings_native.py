import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class LedSettingsNativeTests(unittest.TestCase):
    def test_storage_and_rendering(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for the LED settings test")

        tests = Path(__file__).resolve().parent
        components = tests.parent / "components"
        app = components / "app"
        with tempfile.TemporaryDirectory() as output:
            executable = Path(output) / "led_settings_test.exe"
            subprocess.run(
                [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror",
                 "-I", str(app), "-I", str(components / "bsp" / "include"),
                 "-I", str(tests / "breath_archive_native" / "stubs"),
                 "-I", str(tests / "audio_store_native" / "stubs"),
                 "-I", str(tests / "app_control_native" / "stubs"),
                 str(tests / "led_settings_native_test.c"), str(app / "led_settings.c"),
                 str(app / "preferences.c"), str(app / "toy.c"),
                 "-o", str(executable)],
                check=True,
            )
            subprocess.run([str(executable)], check=True, timeout=10)
