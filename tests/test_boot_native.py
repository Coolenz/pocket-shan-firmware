import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class BootNativeTests(unittest.TestCase):
    def test_firmware_startup_and_recovery(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for the firmware startup test")

        project = Path(__file__).resolve().parents[1]
        fixture = project / "tests" / "boot_native"
        with tempfile.TemporaryDirectory() as output_dir:
            executable = Path(output_dir) / "test_boot.exe"
            command = [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(fixture / "stubs")]
            for component in ("app", "bsp", "connectivity", "usb_ota"):
                command.extend(("-I", str(project / "components" / component / "include")))
            command.extend((str(fixture / "test_boot.c"), str(project / "main" / "main.c"), "-o", str(executable)))
            subprocess.run(command, check=True)
            subprocess.run([str(executable)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
