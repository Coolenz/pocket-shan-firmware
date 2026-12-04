import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest


class BreathArchiveNativeTests(unittest.TestCase):
    def test_rotating_journal_and_recovery(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for the breath archive test")

        project = Path(__file__).resolve().parents[1]
        fixture = project / "tests" / "breath_archive_native"
        common_stubs = project / "tests" / "audio_store_native" / "stubs"
        app = project / "components" / "app"
        with tempfile.TemporaryDirectory() as output:
            output = Path(output)
            executable = output / "test_breath_archive.exe"
            subprocess.run(
                [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror",
                 "-I", str(fixture / "stubs"), "-I", str(common_stubs), "-I", str(app),
                 str(fixture / "test_breath_archive.c"), str(app / "breath_archive.c"),
                 "-o", str(executable)],
                check=True,
            )

            def directory(name):
                path = output / name
                path.mkdir()
                return path

            def run(path, scenario, cut="", expected=0, boot=0):
                env = {**os.environ, "TOY_ARCHIVE_CUT": cut, "TOY_ARCHIVE_BOOT": str(boot)}
                result = subprocess.run([str(executable), scenario], cwd=path, env=env, timeout=10)
                self.assertEqual(result.returncode, expected)

            path = directory("timing")
            run(path, "timing")
            run(path, "reopen-timing")
            run(directory("queue"), "queue")
            run(directory("anchor-queue"), "anchor-queue")
            path = directory("usb-capture")
            run(path, "usb-capture")
            run(path, "reopen-timing")
            run(directory("usb-capture-during-write"), "usb-capture-during-write")
            path = directory("ring")
            run(path, "fill")
            self.assertEqual(len(list(path.glob("g*"))), 33)
            self.assertLessEqual(max(file.stat().st_size for file in path.glob("g*")), 158)
            run(path, "reopen-ring")

            for cut, code, recovery in (("before-value", 86, "reopen-old"), ("after-value", 87, "reopen-new")):
                with self.subTest(cut=cut):
                    path = directory(cut)
                    run(path, "seed")
                    run(path, "interrupted", cut, code)
                    run(path, recovery)
            for fault, recovery in (("fail-write", "reopen-old"), ("fail-remove", "reopen-new")):
                path = directory(fault)
                run(path, "seed")
                run(path, fault)
                run(path, recovery)

            for cut, code, recovery in (("before-anchor", 86, "anchor-cut-before"),
                                        ("after-anchor", 87, "anchor-cut-after")):
                with self.subTest(cut=cut):
                    path = directory(cut)
                    run(path, "anchor-cut", cut, code)
                    run(path, recovery)
            for fault, recovery in (("anchor-transient", "anchor-reopen-saved"),
                                    ("anchor-retry", "anchor-reopen-saved"),
                                    ("anchor-retry-flush", "anchor-cut-after"),
                                    ("anchor-permanent", "anchor-reopen-failed"),
                                    ("anchor-corrupt-store", "anchor-reopen-failed")):
                path = directory(fault)
                if fault == "anchor-corrupt-store":
                    (path / "clock_v1").write_bytes(b"unknown")
                run(path, fault)
                run(path, recovery)
                if fault == "anchor-corrupt-store":
                    self.assertEqual((path / "clock_v1").read_bytes(), b"unknown")

            path = directory("anchor-unsigned-overflow")
            run(path, "anchor-cut", "before-anchor", 86)
            (path / "clock_v1").write_bytes(struct.pack("<II", 1, 0xffffffff) + bytes(56))
            run(path, "anchor-cut-before")

            path = directory("anchor-registry")
            for boot in range(1, 9):
                run(path, "anchor-boot", boot=boot)
            registry = path / "clock_v1"
            original = registry.read_bytes()
            self.assertEqual(len(original), 64)
            run(path, "anchor-boot", boot=9)
            self.assertEqual(registry.read_bytes(), original)
            run(path, "anchor-check-full")
            run(path, "anchor-age")
            run(path, "anchor-boot", boot=10)
            self.assertEqual(registry.read_bytes()[8:], original[8:])
            run(path, "anchor-rolloff")

            path = directory("corrupt")
            run(path, "seed")
            unrecognized = struct.pack("<BBI", 2, 1, 9) + bytes(19)
            (path / "g01").write_bytes(unrecognized)
            run(path, "corrupt")
            self.assertEqual((path / "g01").read_bytes(), unrecognized)

            path = directory("cursor-limit")
            highest = 0xffffffff
            first = highest - 6
            rows = b"".join(struct.pack("<8sIIhB", bytes(range(1, 9)), seq, 0, 0, 1) for seq in range(1, 8))
            (path / f"g{((first - 1) // 8) % 33:02d}").write_bytes(struct.pack("<BBI", 1, 7, first) + rows)
            run(path, "cursor-limit")


if __name__ == "__main__":
    unittest.main()
