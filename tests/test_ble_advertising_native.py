import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class BleAdvertisingNativeTests(unittest.TestCase):
    def test_production_advertising_profiles(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for the BLE advertising test")

        project = Path(__file__).resolve().parents[1]
        fixture = project / "tests" / "ble_advertising_native"
        connectivity = project / "components" / "connectivity"
        profiles = {"fixed": [], "adaptive": ["-DTEST_ADAPTIVE_ADVERTISING=1"],
                    "v12": ["-DTEST_ADAPTIVE_ADVERTISING=1", "-DCONFIG_TOY_BLE_FAST_RECONNECT=1"]}

        with tempfile.TemporaryDirectory() as output_dir:
            for profile, flags in profiles.items():
                with self.subTest(profile=profile):
                    executable = Path(output_dir) / f"test_ble_advertising_{profile}.exe"
                    subprocess.run(
                        [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", *flags,
                         "-I", str(fixture / "stubs"), "-I", str(connectivity), "-I", str(connectivity / "include"),
                         "-I", str(project / "tests/drv2605l_native/stubs"),
                         str(fixture / "test_ble_advertising.c"), str(connectivity / "ble_advertising.c"),
                         "-o", str(executable)],
                        check=True,
                    )
                    subprocess.run([str(executable)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
