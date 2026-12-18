import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class AppLogicNativeTests(unittest.TestCase):
    def setUp(self):
        self.compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if self.compiler is None:
            self.skipTest("A host C compiler is required for the app logic tests")
        self.tests = Path(__file__).resolve().parent
        self.components = self.tests.parent / "components"
        self.app = self.components / "app"

    def run_fixture(self, filename, sources, includes=(), options=(), stdout=None):
        fixture = self.tests / filename
        with tempfile.TemporaryDirectory() as output_dir:
            executable = Path(output_dir) / f"{fixture.stem}.exe"
            command = [self.compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", *options]
            for directory in (self.app, *includes):
                command.extend(("-I", str(directory)))
            command.extend((str(fixture), *(str(self.app / name) for name in sources), "-o", str(executable)))
            subprocess.run(command, check=True)
            return subprocess.run([str(executable)], check=True, timeout=10, stdout=stdout).stdout

    def test_toy_and_nose_logic(self):
        bsp = self.components / "bsp"
        self.run_fixture(
            "toy_logic_test.c",
            ("toy.c", "nose.c", bsp / "bsp_light.c"),
            includes=(bsp, bsp / "include", self.components / "drivers" / "toy_ws2812" / "include",
                      self.tests / "mock_mic_native" / "stubs", self.tests / "light_native" / "stubs",
                      self.tests / "app_control_native" / "stubs"),
        )

    def test_recording_delete_confirmation(self):
        self.run_fixture("clip_delete_test.c", ("clip_delete.c",))

    def test_v12_nose_lights_and_timing(self):
        self.run_fixture(
            "v12_interaction_test.c", ("toy.c", "nose.c"),
            includes=(self.components / "bsp" / "include", self.tests / "app_control_native" / "stubs",
                      self.tests / "i2s_mic_native" / "stubs"),
            options=("-DCONFIG_TOY_BSP_POCKET_SHAN_V12=1",),
        )

    def test_canteen_v12(self):
        self.run_fixture(
            "canteen_v12.c", ("toy.c", "nose.c"),
            includes=(self.components / "bsp" / "include", self.tests / "app_control_native" / "stubs",
                      self.tests / "i2s_mic_native" / "stubs"),
            options=("-DCONFIG_TOY_BSP_POCKET_SHAN_V12=1", "-DCONFIG_TOY_CANTEEN=1"),
        )

    def test_canteen_wire(self):
        self.run_app_control(("-DCONFIG_TOY_BSP_POCKET_SHAN_V12=1", "-DCONFIG_TOY_CANTEEN=1"))

    def run_app_control(self, options, stdout=None):
        return self.run_fixture(
            "app_control_native_test.c", ("toy.c", "canteen.c", "nose.c", "breath_history.c", "clip_delete.c"),
            includes=(self.app / "include", self.components / "bsp" / "include",
                      self.components / "audio_store" / "include", self.components / "connectivity" / "include",
                      self.tests / "app_control_native" / "stubs", self.tests / "ble_stream_native" / "stubs",
                      self.tests / "i2s_mic_native" / "stubs"),
            options=("-Wno-unused-parameter", *options), stdout=stdout,
        )

    @unittest.skipUnless(shutil.which("javac") and shutil.which("java"), "V12 Android replay requires JDK 17+")
    def test_v12_firmware_to_android(self):
        trace = self.run_app_control(("-DCONFIG_TOY_BSP_REQUIRE_MIC_ON_STARTUP=1",
                                      "-DCONFIG_TOY_BSP_POCKET_SHAN_V12=1", "-DV12_CONTROL_TRACE"),
                                     stdout=subprocess.PIPE)
        src = self.tests.parent / "android" / "app" / "src" / "main" / "java" / "cn" / "pocket" / "shan"
        with tempfile.TemporaryDirectory() as output:
            subprocess.run(["javac", "-encoding", "UTF-8", "-d", output, src / "Protocol.java",
                            src / "Controls.java", src / "DeviceSettings.java",
                            self.tests / "v12_replay" / "FirmwareReplayTest.java"],
                           check=True, timeout=30)
            subprocess.run(["java", "-cp", output, "cn.pocket.shan.FirmwareReplayTest"],
                           input=trace, check=True, timeout=15)

    def test_app_control_and_startup(self):
        require_microphone = "-DCONFIG_TOY_BSP_REQUIRE_MIC_ON_STARTUP=1"
        profiles = {
            "required": (require_microphone,),
            "opt_out": (),
            "mock": (require_microphone, "-DCONFIG_TOY_BSP_USE_MOCK=1"),
            "pocket_v12": (require_microphone, "-DCONFIG_TOY_BSP_POCKET_SHAN_V12=1"),
        }
        for name, options in profiles.items():
            with self.subTest(profile=name):
                self.run_app_control(options)


if __name__ == "__main__":
    unittest.main()
