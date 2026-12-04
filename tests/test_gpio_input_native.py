import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class GpioInputNativeTests(unittest.TestCase):
    def test_gpio_debounce_with_default_pins_and_either_polarity(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for GPIO tests")

        tests = Path(__file__).resolve().parent
        fixture = tests / "gpio_input_native"
        driver = tests.parent / "components" / "drivers" / "toy_gpio_input"
        with tempfile.TemporaryDirectory() as output_dir:
            executable = Path(output_dir) / "test_gpio_input.exe"
            command = [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror"]
            for directory in (fixture / "stubs", tests / "mock_mic_native" / "stubs", driver / "include"):
                command.extend(("-I", str(directory)))
            command.extend((str(fixture / "test_gpio_input.c"), str(driver / "toy_gpio_input.c"), "-o", str(executable)))
            subprocess.run(command, check=True)
            subprocess.run([str(executable)], check=True, timeout=10)
