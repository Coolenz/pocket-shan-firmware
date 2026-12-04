import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class BspPowerNativeTests(unittest.TestCase):
    def test_standby_dfs_policy_and_default_noop(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for the BSP standby DFS test")

        tests = Path(__file__).resolve().parent
        fixture = tests / "bsp_power_native"
        bsp = tests.parent / "components" / "bsp"
        with tempfile.TemporaryDirectory() as output_dir:
            executable = Path(output_dir) / "test_bsp_power.exe"
            command = [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror"]
            for directory in (fixture / "stubs", tests / "sdp31_native" / "stubs", bsp):
                command.extend(("-I", str(directory)))
            command.extend((str(fixture / "test_bsp_power.c"), str(bsp / "bsp_power.c"), "-o", str(executable)))
            for enabled in (False, True):
                with self.subTest(enabled=enabled):
                    flags = ["-DCONFIG_TOY_BSP_STANDBY_DFS=1"] if enabled else []
                    subprocess.run([*command, *flags], check=True)
                    subprocess.run([str(executable)], check=True, timeout=10)
