import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class AudioStoreNativeTests(unittest.TestCase):
    def test_record_and_reopen(self):
        compiler = next(
            (path for name in (os.getenv("CC"), "gcc", "clang", "cc")
             if name and (path := shutil.which(name))),
            None,
        )
        if compiler is None:
            self.skipTest("A host C compiler is required for the audio store test")

        project = Path(__file__).resolve().parents[1]
        fixture = project / "tests" / "audio_store_native"
        store = project / "components" / "audio_store"
        bsp = project / "components" / "bsp"
        with tempfile.TemporaryDirectory() as output_dir:
            output = Path(output_dir)
            (output / "audio").mkdir()
            executable = output / "test_audio_store.exe"
            subprocess.run(
                [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                 "-Wno-sign-compare", "-I", str(fixture / "stubs"),
                 "-I", str(store / "include"), "-I", str(bsp / "include"),
                 "-include", str(fixture / "host_files.h"),
                 str(fixture / "test_audio_store.c"), str(store / "audio_store.c"),
                 "-o", str(executable)],
                check=True,
            )
            for scenario in ("record", "reopen"):
                subprocess.run([str(executable), scenario], cwd=output, check=True, timeout=10)
            historical = output / "historical"
            (historical / "audio").mkdir(parents=True)
            subprocess.run([str(executable), "historical"], cwd=historical, check=True, timeout=10)
            startup = output / "startup"
            (startup / "audio").mkdir(parents=True)
            subprocess.run([str(executable), "start"], cwd=startup, check=True, timeout=10)
            ota_mutations = output / "ota-mutations"
            (ota_mutations / "audio").mkdir(parents=True)
            subprocess.run([str(executable), "ota-mutations"], cwd=ota_mutations, check=True, timeout=10)

            def run(directory, scenario, *, fault="", crashed=False):
                env = {**os.environ, "TOY_TEST_AUDIO_FAULT": fault}
                result = subprocess.run([str(executable), scenario], cwd=directory, env=env, timeout=10)
                self.assertEqual(result.returncode, 86 if crashed else 0)

            prefix = output / "capture-prefix"
            (prefix / "audio").mkdir(parents=True)
            run(prefix, "capture-prefix")
            run(prefix, "reopen-prefix")
            final_capture_fault = output / "capture-final-fault"
            (final_capture_fault / "audio").mkdir(parents=True)
            run(final_capture_fault, "capture-fault-at-stop")

            for image in ("blank", "prefix", "torn-magic", "torn-count", "foreign-data",
                          "bad-magic", "non-prefix", "read-error", "moved", "mounted"):
                with self.subTest(flash_image=image):
                    scenario = f"format-{image}"
                    directory = output / scenario
                    (directory / "audio").mkdir(parents=True)
                    run(directory, scenario)

            def stage(case, phase):
                directory = seeded_store(case)
                run(directory, "stage", fault=phase, crashed=phase != "fail-color")
                return directory

            def seeded_store(case):
                directory = output / case
                (directory / "audio").mkdir(parents=True)
                run(directory, "seed")
                return directory

            for phase in ("after-intent", "after-metadata", "after-color", "after-audio"):
                with self.subTest(phase=phase):
                    directory = stage(phase, phase)
                    run(directory, "recovered")

            directory = stage("repeated-interruptions", "after-intent")
            for phase in ("after-metadata", "after-color", "after-audio"):
                run(directory, "recovered", fault=phase, crashed=True)
            run(directory, "recovered")

            directory = stage("failed-color-write", "fail-color")
            run(directory, "unavailable", fault="fail-color")
            run(directory, "recovered")

            for fault in ("fail-metadata-once", "fail-color-once", "fail-audio-once",
                          "error-after-audio", "fail-marker-once"):
                with self.subTest(fault=fault):
                    run(seeded_store(fault), "retry", fault=fault)

            directory = stage("retry-during-boot", "after-intent")
            run(directory, "recovered", fault="fail-color-once")

            directory = seeded_store("persistent-marker-fault")
            run(directory, "retry", fault="fail-marker")
            self.assertTrue((directory / "audio" / "commit.tmp").is_file())
            self.assertFalse((directory / "audio" / "recording.tmp").exists())
            run(directory, "recovered")

            directory = seeded_store("both-names-after-rename-error")
            run(directory, "retry", fault="audio-both-names")
            audio = directory / "audio"
            self.assertTrue((audio / "commit.tmp").is_file())
            self.assertEqual((audio / "recording.tmp").read_bytes(), (audio / "00000002.opus").read_bytes())
            run(directory, "unavailable")

            directory = stage("no-marker", "before-intent")
            run(directory, "discarded")

            for file_name in ("commit.tmp", "recording.tmp"):
                with self.subTest(corrupted_file=file_name):
                    directory = stage(f"corrupt-{file_name}", "after-color")
                    damaged = directory / "audio" / file_name
                    data = bytearray(damaged.read_bytes())
                    data[-1] ^= 0x80
                    damaged.write_bytes(data)
                    run(directory, "discarded")

            directory = stage("truncated-staging", "after-color")
            damaged = directory / "audio" / "recording.tmp"
            damaged.write_bytes(damaged.read_bytes()[:-1])
            run(directory, "discarded")

            directory = stage("obsolete-marker", "after-intent")
            audio = directory / "audio"
            for extension in ("opus", "meta"):
                shutil.copyfile(audio / f"00000001.{extension}", audio / f"00000002.{extension}")
            run(directory, "keep-target")
            for extension in ("opus", "meta"):
                self.assertEqual((audio / f"00000001.{extension}").read_bytes(),
                                 (audio / f"00000002.{extension}").read_bytes())

            directory = stage("both-names-visible", "after-color")
            audio = directory / "audio"
            staged = (audio / "recording.tmp").read_bytes()
            (audio / "00000002.opus").write_bytes(staged)
            run(directory, "unavailable")
            self.assertEqual((audio / "recording.tmp").read_bytes(), staged)
            self.assertEqual((audio / "00000002.opus").read_bytes(), staged)


if __name__ == "__main__":
    unittest.main()
