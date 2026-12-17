import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class BspV12NativeTests(unittest.TestCase):
    def test_v12_board_startup_and_inputs(self):
        compiler = next((path for name in (os.getenv("CC"), "gcc", "clang", "cc")
                         if name and (path := shutil.which(name))), None)
        if compiler is None:
            self.skipTest("A host C compiler is required for the V12 board test")

        tests = Path(__file__).resolve().parent
        fixture = tests / "bsp_v12_native"
        bsp = tests.parent / "components" / "bsp"
        drivers = bsp.parent / "drivers"
        stubs = ("bsp_v12", "gpio_input", "audio_store", "sdp31", "fsr", "light", "mock_mic")
        command = [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter"]
        for directory in (bsp, bsp / "include", *drivers.glob("toy_*/include"),
                          *(tests / f"{name}_native" / "stubs" for name in stubs)):
            command.extend(("-I", str(directory)))
        with tempfile.TemporaryDirectory() as output:
            exe = Path(output) / "test_bsp_v12.exe"
            for mv in (3000, 0):
                with self.subTest(erm_mv=mv):
                    subprocess.run([*command, f"-DCONFIG_TOY_BSP_V12_ERM_MV={mv}",
                                    fixture / "test_bsp_v12.c", bsp / "bsp_light.c",
                                    drivers / "toy_gpio_input/toy_gpio_input.c",
                                    "-o", exe], check=True)
                    subprocess.run([exe], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
