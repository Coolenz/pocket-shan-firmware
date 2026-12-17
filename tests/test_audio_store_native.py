import hashlib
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
        idf_roots = [Path(r"D:\Espressif\frameworks\esp-idf-v5.5.4"), Path.home() / "esp" / "esp-idf"]
        if os.environ.get("IDF_PATH"):
            idf_roots.insert(0, Path(os.environ["IDF_PATH"]))
        mbedtls = next((library for root in idf_roots
                        if (library := root / "components" / "mbedtls" / "mbedtls" / "library" / "sha256.c").is_file()), None)
        if mbedtls is None:
            self.skipTest("Set IDF_PATH to ESP-IDF with its Mbed TLS sources to run the audio store test")
        mbed_include = mbedtls.parent.parent / "include"
        with tempfile.TemporaryDirectory() as output_dir:
            output = Path(output_dir)
            (output / "audio_hash_config.h").write_text("#define MBEDTLS_SHA256_C\n#define MBEDTLS_PLATFORM_C\n", encoding="ascii")
            mbed_flags = ["-I", str(mbed_include), "-I", str(output), '-DMBEDTLS_CONFIG_FILE="audio_hash_config.h"']
            mbed_objects = []
            for source in (mbedtls, mbedtls.with_name("platform_util.c")):
                obj = output / (source.stem + ".o")
                # Modern MinGW requires _WIN32 in its headers and supplies SecureZeroMemory.
                args = [compiler, "-std=c11", *mbed_flags, "-c", str(source), "-o", str(obj)]
                if os.name == "nt" and source.stem == "platform_util":
                    # Some older headers let an undeclared SecureZeroMemory compile
                    # with a warning and fail only when the fixture is linked.
                    probe = [*args, "-Werror=implicit-function-declaration"]
                    if subprocess.run(probe, capture_output=True).returncode == 0:
                        mbed_objects.append(str(obj))
                        continue
                    # Older MinGW may need Mbed TLS's portable zeroization path.
                    args.insert(1, "-U_WIN32")
                subprocess.run(args, check=True)
                mbed_objects.append(str(obj))
            (output / "audio").mkdir()
            executable = output / "test_audio_store.exe"
            subprocess.run(
                [compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                 "-Wno-sign-compare", *mbed_flags, "-I", str(fixture / "stubs"),
                 "-I", str(store / "include"), "-I", str(bsp / "include"),
                 "-include", str(fixture / "host_files.h"),
                 str(fixture / "test_audio_store.c"), str(store / "audio_store.c"), *mbed_objects,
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

            def check_fingerprint(directory, clip_id, *, fault=""):
                env = {**os.environ, "TOY_TEST_AUDIO_FAULT": fault}
                result = subprocess.run([str(executable), f"fingerprint-read-{clip_id}"], cwd=directory, env=env,
                                        capture_output=True, text=True, check=True, timeout=10)
                data = (directory / "audio" / f"{clip_id:08x}.opus").read_bytes()
                self.assertEqual(result.stdout.split(), [str(len(data)), hashlib.sha256(data).hexdigest()])

            prefix = output / "capture-prefix"
            (prefix / "audio").mkdir(parents=True)
            run(prefix, "capture-prefix")
            run(prefix, "reopen-prefix")
            final_capture_fault = output / "capture-final-fault"
            (final_capture_fault / "audio").mkdir(parents=True)
            run(final_capture_fault, "capture-fault-at-stop")

            for failure in ("color", "marker", "persistent", "collision", "damaged-stage"):
                with self.subTest(live_retry=failure):
                    scenario = f"live-retry-{failure}"
                    directory = output / scenario
                    (directory / "audio").mkdir(parents=True)
                    run(directory, scenario)

            for image in ("blank", "prefix", "torn-magic", "torn-count", "foreign-data",
                          "bad-magic", "non-prefix", "read-error", "moved", "mounted"):
                with self.subTest(flash_image=image):
                    scenario = f"format-{image}"
                    directory = output / scenario
                    (directory / "audio").mkdir(parents=True)
                    run(directory, scenario)

            def stage(case, phase, *, seed="seed"):
                directory = seeded_store(case, seed)
                run(directory, "stage", fault=phase, crashed=phase not in {"fail-color", "fail-marker-write"})
                return directory

            def seeded_store(case, seed="seed"):
                directory = output / case
                (directory / "audio").mkdir(parents=True)
                run(directory, seed)
                return directory

            protected = seeded_store("sequence-protected")
            run(protected, "sequence-protected", fault="sequence-unavailable")
            exhausted = seeded_store("sequence-exhausted")
            (exhausted / "deleted-id").write_bytes(b"\xff" * 4)
            run(exhausted, "sequence-exhausted")

            directory = seeded_store("fingerprint")
            audio = directory / "audio"
            clip = audio / "00000001.opus"
            fingerprint = audio / "00000001.sha"
            original = clip.read_bytes()
            sidecar = fingerprint.read_bytes()
            # An I/O error on a large read must have no effect on a fingerprint lookup.
            check_fingerprint(directory, 1, fault="fingerprint-read-io")
            fingerprint.write_bytes(sidecar[:-1] + bytes([sidecar[-1] ^ 1]))
            run(directory, "fingerprint-missing")
            fingerprint.write_bytes(sidecar)
            for damaged in (original[:-1], original[:14] + bytes([original[14] ^ 1]) + original[15:],
                            original[:-1] + bytes([original[-1] ^ 1])):
                clip.write_bytes(damaged)
                run(directory, "fingerprint-missing")
            clip.write_bytes(original)
            orphan = audio / "0000000f.sha"
            orphan.write_bytes(sidecar)
            unused = audio / "digest.tmp"
            unused.write_bytes(sidecar)
            check_fingerprint(directory, 1)
            self.assertFalse(orphan.exists())
            self.assertFalse(unused.exists())
            run(directory, "fingerprint-delete")
            self.assertFalse(fingerprint.exists())
            for fault in ("fingerprint-space", "fingerprint-write-io"):
                with self.subTest(fingerprint_fault=fault):
                    directory = seeded_store(fault)
                    run(directory, "fingerprint-failure", fault=fault)
                    audio = directory / "audio"
                    self.assertFalse((audio / "00000002.sha").exists())
                    capture = (audio / "00000002.opus").read_bytes()
                    run(directory, "recovered")
                    self.assertEqual((audio / "00000002.opus").read_bytes(), capture)
                    check_fingerprint(directory, 2)

            directory = seeded_store("fingerprint-retried")
            run(directory, "fingerprint-retried", fault="fingerprint-write-once")
            check_fingerprint(directory, 2)

            directory = seeded_store("fingerprint-overlap")
            run(directory, "fingerprint-failure", fault="fingerprint-space")
            audio = directory / "audio"
            old_marker = (audio / "commit.tmp").read_bytes()
            old_audio = (audio / "00000002.opus").read_bytes()
            run(directory, "fingerprint-next-stage", fault="fingerprint-space-before-intent", crashed=True)
            self.assertEqual((audio / "commit.tmp").read_bytes(), old_marker)
            self.assertEqual((audio / "capture.intent").read_bytes()[6:10], (3).to_bytes(4, "little"))
            new_audio = (audio / "capture.tmp").read_bytes()
            run(directory, "fingerprint-after-overlap")
            self.assertEqual((audio / "00000002.opus").read_bytes(), old_audio)
            self.assertEqual((audio / "00000003.opus").read_bytes(), new_audio)
            check_fingerprint(directory, 3)

            def use_legacy_staging(directory):
                audio = directory / "audio"
                (audio / "capture.tmp").rename(audio / "recording.tmp")
                (audio / "capture.intent").unlink()

            low_space = seeded_store("low-space", "seed-low-space")
            audio = low_space / "audio"
            budget = 6 * 1024 * 1024 * 3 // 4 - 65536
            used = sum(file.stat().st_size for file in audio.iterdir())
            with (audio / "filler.bin").open("wb") as filler:
                filler.truncate(budget - used - 17599)
            run(low_space, "low-space")

            no_space = output / "no-space"
            (no_space / "audio").mkdir(parents=True)
            with (no_space / "audio" / "filler.bin").open("wb") as filler:
                filler.truncate(budget - 4399)
            run(no_space, "no-space")

            def check_preserved(directory, scenario, *, fault=""):
                audio = directory / "audio"
                capture = audio / "capture.tmp"
                intent = audio / "capture.intent"
                before = (capture.read_bytes(), intent.read_bytes())
                run(directory, scenario, fault=fault)
                self.assertEqual((capture.read_bytes(), intent.read_bytes()), before)

            for fault in ("space-marker", "space-metadata", "space-color", "space-repeated"):
                with self.subTest(storage_fault=fault):
                    directory = seeded_store(f"live-{fault}", "record")
                    run(directory, "space-live", fault=fault)
                    audio = directory / "audio"
                    self.assertFalse((audio / "00000001.opus").exists())
                    self.assertTrue((audio / "00000003.opus").is_file())
                    self.assertTrue((audio / "00000004.opus").is_file())

            for fault in ("space-marker", "space-metadata", "space-color"):
                with self.subTest(restarted_storage_fault=fault):
                    directory = seeded_store(f"resume-{fault}", "record")
                    run(directory, "space-stage", fault=fault)
                    audio = directory / "audio"
                    capture = (audio / "capture.tmp").read_bytes()
                    retained = {path: path.read_bytes() for path in audio.glob("00000002.*")}
                    run(directory, "space-resume", fault=fault)
                    self.assertEqual((audio / "00000003.opus").read_bytes(), capture)
                    self.assertEqual({path: path.read_bytes() for path in retained}, retained)

            for fault in ("fail-marker-write", "space-mixed", "space-rename"):
                with self.subTest(ambiguous_storage_fault=fault):
                    directory = seeded_store(f"protected-{fault}", "record")
                    run(directory, "space-read-only", fault=fault)
                    self.assertTrue((directory / "audio" / "00000001.opus").is_file())

            directory = seeded_store("space-no-prior-receipts", "seed-without-receipts")
            audio = directory / "audio"
            self.assertFalse(tuple(audio.glob("*.sync")))
            run(directory, "space-ack-stage", fault="space-marker")
            captured = (audio / "capture.tmp").read_bytes()
            retained = {path: path.read_bytes() for path in audio.glob("00000002.*")}
            self.assertTrue((audio / "00000001.sync").is_file())
            run(directory, "space-resume", fault="space-marker")
            self.assertFalse((audio / "00000001.opus").exists())
            self.assertEqual((audio / "00000003.opus").read_bytes(), captured)
            self.assertEqual({path: path.read_bytes() for path in retained}, retained)

            directory = seeded_store("space-then-io", "record")
            run(directory, "space-stage", fault="space-retry-io")
            check_preserved(directory, "space-resume", fault="space-retry-io")
            audio = directory / "audio"
            self.assertFalse((audio / "00000001.opus").exists())
            self.assertTrue((audio / "00000002.opus").is_file())

            directory = seeded_store("catalog-retry", "record")
            audio = directory / "audio"
            retained = {path: path.read_bytes() for path in audio.iterdir()
                        if path.name.startswith(("00000001.", "00000002."))}
            run(directory, "catalog-transfer-error")
            run(directory, "catalog-scan-retried", fault="catalog-eio-once")
            self.assertTrue((audio / "00000003.opus").is_file())
            self.assertEqual({path: path.read_bytes() for path in retained}, retained)

            directory = output / "catalog-cursor"
            audio = directory / "audio"
            audio.mkdir(parents=True)
            for clip_id, size in ((1, 3), (2, 4), (3, 5), (4, 6), (0xFFFFFFFF, 7)):
                (audio / f"{clip_id:08x}.opus").write_bytes(bytes(size))
            run(directory, "catalog-cursor")

            directory = output / "catalog-during-capture"
            (directory / "audio").mkdir(parents=True)
            run(directory, "catalog-during-capture")

            directory = seeded_store("catalog-unavailable", "record")
            run(directory, "catalog-stage", fault="fail-marker-write")
            audio = directory / "audio"
            orphan = audio / "00000004.rgb"
            orphan.write_bytes(b"unused sidecar")
            snapshot = {path.name: path.read_bytes() for path in audio.iterdir()}
            run(directory, "catalog-unavailable", fault="catalog-eio")
            self.assertEqual({path.name: path.read_bytes() for path in audio.iterdir()}, snapshot)
            run(directory, "catalog-recovered")
            self.assertFalse(orphan.exists())
            self.assertEqual((audio / "00000003.opus").read_bytes(), snapshot["capture.tmp"])
            for name, data in snapshot.items():
                if name.startswith(("00000001.", "00000002.")):
                    self.assertEqual((audio / name).read_bytes(), data)

            directory = seeded_store("metadata-io")
            run(directory, "retry")
            for fault in ("rgb-open-io", "rgb-read-io", "rgb-close-io", "footer-seek-io"):
                with self.subTest(metadata_fault=fault):
                    run(directory, "metadata-io", fault=fault)
            clip = directory / "audio" / "00000002.opus"
            clip.write_bytes(clip.read_bytes()[:10])
            run(directory, "metadata-truncated")

            for phase in ("before-intent", "after-intent", "after-metadata", "after-color", "after-audio", "after-fingerprint"):
                with self.subTest(phase=phase):
                    directory = stage(phase, phase)
                    run(directory, "recovered")
                    check_fingerprint(directory, 2)

            directory = stage("digest-already-committed", "after-fingerprint")
            audio = directory / "audio"
            digest = (audio / "00000002.sha").read_bytes()
            check_fingerprint(directory, 2, fault="fingerprint-space")
            self.assertEqual((audio / "00000002.sha").read_bytes(), digest)
            self.assertFalse((audio / "commit.tmp").exists())

            directory = stage("digest-bound-content-conflict", "after-fingerprint")
            run(directory, "fingerprint-conflict")

            for filename, offset in (("commit.tmp", 3), ("capture.intent", 3), ("00000002.meta", 1),
                                     ("00000002.rgb", 8), ("00000002.opus", 37)):
                with self.subTest(published_recovery_mismatch=filename):
                    directory = stage(f"published-mismatch-{filename}", "after-audio")
                    damaged = directory / "audio" / filename
                    content = bytearray(damaged.read_bytes())
                    content[offset] ^= 0x40
                    damaged.write_bytes(content)
                    run(directory, "published-no-fingerprint")
                    if filename.startswith("00000002."):
                        self.assertEqual(damaged.read_bytes(), content)

            directory = stage("published-id-tombstoned", "after-audio")
            run(directory, "published-no-fingerprint", fault="tombstoned")

            directory = stage("published-sequence-unavailable", "after-audio")
            run(directory, "published-sequence-protected", fault="sequence-unavailable")
            check_fingerprint(directory, 2)

            directory = seeded_store("fingerprint-both-names")
            run(directory, "fingerprint-both-names", fault="fingerprint-both-names")
            audio = directory / "audio"
            temporary_digest = (audio / "digest.tmp").read_bytes()
            published_digest = (audio / "00000002.sha").read_bytes()
            run(directory, "fingerprint-both-on-boot")
            self.assertEqual((audio / "digest.tmp").read_bytes(), temporary_digest)
            self.assertEqual((audio / "00000002.sha").read_bytes(), published_digest)

            directory = stage("repeated-interruptions", "after-intent")
            for phase in ("after-metadata", "after-color", "after-audio"):
                run(directory, "recovered", fault=phase, crashed=True)
            run(directory, "recovered")

            directory = stage("failed-color-write", "fail-color")
            check_preserved(directory, "read-only", fault="fail-color")
            run(directory, "recovered")

            directory = stage("failed-final-marker-write", "fail-marker-write")
            self.assertFalse((directory / "audio" / "commit.tmp").exists())
            check_preserved(directory, "read-only", fault="fail-marker-write")
            run(directory, "recovered")

            for fault in ("fail-metadata-once", "fail-color-once", "fail-audio-once",
                          "error-after-audio", "fail-marker-once", "fail-marker-write-once",
                          "marker-close-error-after-write", "fail-capture-intent-once"):
                with self.subTest(fault=fault):
                    run(seeded_store(fault), "retry", fault=fault)

            directory = stage("retry-during-boot", "after-intent")
            run(directory, "recovered", fault="fail-color-once")

            run(seeded_store("failed-initial-intent"), "no-capture", fault="fail-capture-intent")
            for point in ("before-capture", "during-capture"):
                with self.subTest(point=point):
                    run(stage(f"incomplete-{point}", point), "discarded")

            directory = seeded_store("persistent-marker-fault")
            run(directory, "retry", fault="fail-marker")
            self.assertTrue((directory / "audio" / "commit.tmp").is_file())
            self.assertFalse((directory / "audio" / "recording.tmp").exists())
            run(directory, "recovered")

            directory = seeded_store("both-names-after-rename-error")
            run(directory, "retry", fault="audio-both-names")
            audio = directory / "audio"
            self.assertTrue((audio / "commit.tmp").is_file())
            self.assertEqual((audio / "capture.tmp").read_bytes(), (audio / "00000002.opus").read_bytes())
            check_preserved(directory, "read-only-collision")

            directory = stage("legacy-marker", "after-intent")
            use_legacy_staging(directory)
            run(directory, "recovered")
            check_fingerprint(directory, 2)

            directory = stage("legacy-no-marker", "before-intent")
            use_legacy_staging(directory)
            run(directory, "discarded")

            for file_name in ("commit.tmp", "recording.tmp"):
                with self.subTest(corrupted_file=file_name):
                    directory = stage(f"corrupt-{file_name}", "after-color")
                    use_legacy_staging(directory)
                    damaged = directory / "audio" / file_name
                    data = bytearray(damaged.read_bytes())
                    data[-1] ^= 0x80
                    damaged.write_bytes(data)
                    run(directory, "discarded")

            directory = stage("truncated-staging", "after-color")
            damaged = directory / "audio" / "capture.tmp"
            damaged.write_bytes(damaged.read_bytes()[:-1])
            run(directory, "discarded")

            directory = stage("obsolete-marker", "after-intent")
            use_legacy_staging(directory)
            audio = directory / "audio"
            for extension in ("opus", "meta"):
                shutil.copyfile(audio / f"00000001.{extension}", audio / f"00000002.{extension}")
            run(directory, "keep-target")
            for extension in ("opus", "meta"):
                self.assertEqual((audio / f"00000001.{extension}").read_bytes(),
                                 (audio / f"00000002.{extension}").read_bytes())

            directory = stage("both-names-visible", "after-color")
            use_legacy_staging(directory)
            audio = directory / "audio"
            staged = (audio / "recording.tmp").read_bytes()
            (audio / "00000002.opus").write_bytes(staged)
            run(directory, "legacy-read-only")
            self.assertEqual((audio / "recording.tmp").read_bytes(), staged)
            self.assertEqual((audio / "00000002.opus").read_bytes(), staged)

            for fault in ("tombstoned", "sequence-unavailable"):
                with self.subTest(fault=fault):
                    directory = stage(fault, "before-intent")
                    check_preserved(directory, "read-only", fault=fault)
                    audio = directory / "audio"
                    self.assertFalse((audio / "00000002.opus").exists())

            for clip_id, scenario in [(2, "read-only-collision"), (3, "read-only-newer")]:
                with self.subTest(clip_id=clip_id):
                    directory = stage(f"newer-catalog-{clip_id}", "after-intent", seed="seed-acknowledged")
                    audio = directory / "audio"
                    occupied = audio / f"{clip_id:08x}.opus"
                    original = (audio / "00000001.opus").read_bytes()
                    occupied.write_bytes(original)
                    check_preserved(directory, scenario)
                    self.assertEqual(occupied.read_bytes(), original)

            directory = stage("corrupt-earlier-page", "before-intent")
            audio = directory / "audio" / "capture.tmp"
            data = bytearray(audio.read_bytes())
            data[37] ^= 0x40
            audio.write_bytes(data)
            run(directory, "discarded")

            directory = stage("invalid-capture-identity", "before-intent")
            intent = directory / "audio" / "capture.intent"
            data = bytearray(intent.read_bytes())
            data[3] ^= 0x20
            intent.write_bytes(data)
            check_preserved(directory, "read-only")


if __name__ == "__main__":
    unittest.main()
