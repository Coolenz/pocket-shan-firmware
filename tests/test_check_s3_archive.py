import io
import struct
import sys
import unittest
from contextlib import redirect_stderr, redirect_stdout
from dataclasses import replace
from pathlib import Path
from tempfile import TemporaryDirectory
from types import ModuleType, SimpleNamespace
from unittest.mock import patch

from tools.check_s3 import CheckError, DEVICE_NAME, SERVICE_UUID, UUID_STEM, check_ble, main
from tools.check_s3_archive import (ArchiveCheckError, Breath, Snapshot, compare_baseline, load_baseline,
                                    parse_archive_page, read_snapshot, save_baseline, snapshot_text)


BOOT_A = b"old boot"
BOOT_B = b"new boot"
ADDRESS = "AB:CD:EF:12:34:56"
UTC_SECOND = 1796328000


def breath(cursor, *, boot=BOOT_A, sequence=None, flags=5, peak_pa=27, epoch=UTC_SECOND):
    return Breath(cursor, boot, cursor if sequence is None else sequence, flags, peak_pa, epoch)


def archive_page(latest, rows, *, version=1):
    return struct.pack("<BBI", version, len(rows), latest) + b"".join(
        struct.pack("<I8sIBhI", row.cursor, row.boot, row.sequence, row.flags, row.peak_pa, row.epoch)
        for row in rows
    )


class Link:
    def __init__(self, pages, *, boots=(BOOT_B, BOOT_B), missing=None):
        self.pages = iter(pages)
        self.boots = iter(boots)
        self.missing = missing
        self.queries = []

    def get_characteristic(self, uuid):
        characteristic = int(uuid.removeprefix(UUID_STEM), 16)
        if characteristic != self.missing:
            return characteristic

    async def write_gatt_char(self, characteristic, packet, *, response):
        assert characteristic == 0x12 and response
        version, cursor, clock = struct.unpack("<BII", packet)
        assert version == 1 and clock == 0
        self.queries.append(cursor)

    async def read_gatt_char(self, characteristic, *, use_cached):
        assert not use_cached
        if characteristic == 0x0a:
            return struct.pack("<BB8sIh", 1, 0, next(self.boots), 0, -32768)
        assert characteristic == 0x12
        return next(self.pages)


class ArchiveReadTests(unittest.IsolatedAsyncioTestCase):
    async def read(self, link):
        return await read_snapshot(link, link, UUID_STEM, ADDRESS, 1)

    async def test_pages_preserve_boot_and_preset_and_stop_at_first_snapshot_head(self):
        rows = [breath(cursor) for cursor in range(1, 9)]
        current = [breath(9, boot=BOOT_B, sequence=1, flags=0x15, epoch=0), breath(10, boot=BOOT_B, sequence=2)]
        link = Link([archive_page(9, rows), archive_page(10, current)])
        snapshot = await self.read(link)
        self.assertEqual(link.queries, [0, 8])
        self.assertEqual(snapshot, Snapshot(ADDRESS, BOOT_B, tuple(rows + current[:1])))
        self.assertIn("来自 2 次启动，1 口完成时间未知", snapshot_text(snapshot))
        self.assertIn("UTC", snapshot_text(snapshot))

    async def test_reads_a_full_rotated_archive_in_32_requests(self):
        floor = 89
        head = floor + 255
        pages = [archive_page(head, [breath(cursor) for cursor in range(first, first + 8)])
                 for first in range(floor, head + 1, 8)]
        link = Link(pages)
        snapshot = await self.read(link)
        self.assertEqual(len(snapshot.records), 256)
        self.assertEqual(snapshot.records[0].cursor, floor)
        self.assertEqual(link.queries, [0] + list(range(floor + 7, head, 8)))

    async def test_rejects_missing_records_stale_pages_empty_archive_and_mid_read_reboot(self):
        first = archive_page(9, [breath(cursor) for cursor in range(1, 9)])
        cases = (
            (Link([], missing=0x12), "未提供"),
            (Link([archive_page(0, [])]), "记录为空"),
            (Link([archive_page(2, [breath(2)])]), "缺少游标 1"),
            (Link([first, archive_page(9, [])]), "缺少游标 9"),
            (Link([first, first]), "缺少游标 9"),
            (Link([first, archive_page(8, [])]), "游标倒退"),
            (Link([first, archive_page(9, [breath(9, sequence=1)])]), "呼吸序号重复或倒退"),
            (Link([archive_page(1, [breath(1)])], boots=(BOOT_A, BOOT_B)), "启动标识改变"),
        )
        for link, message in cases:
            with self.subTest(message=message), self.assertRaisesRegex(ArchiveCheckError, message):
                await self.read(link)

    def test_rejects_unsupported_flags_version_or_epoch(self):
        packets = (
            archive_page(1, [breath(1)], version=2),
            archive_page(1, [breath(1)])[:-1],
            archive_page(1, [breath(1, flags=0x21)]),
            archive_page(1, [breath(1, flags=0x1d)]),
            archive_page(1, [breath(1, epoch=123)]),
        )
        for packet in packets:
            with self.subTest(packet=packet), self.assertRaises(ArchiveCheckError):
                parse_archive_page(packet)

    async def test_acceptance_ble_dispatch_saves_baseline_and_closes_connection(self):
        link = Link([archive_page(1, [breath(1, boot=BOOT_B, epoch=0)])])
        link.is_connected = False
        device = SimpleNamespace(name=DEVICE_NAME, address=ADDRESS)
        advert = SimpleNamespace(local_name=DEVICE_NAME)

        async def discover(*, timeout, return_adv):
            assert return_adv
            return {ADDRESS: (device, advert)}

        class Client:
            def __new__(cls, selected, *, timeout, winrt):
                assert selected is device
                assert not winrt["use_cached_services"]
                return link

        async def connect():
            link.is_connected = True

        async def disconnect():
            link.is_connected = False

        def service(uuid):
            assert uuid == SERVICE_UUID
            return link

        link.connect = connect
        link.disconnect = disconnect
        link.services = SimpleNamespace(get_service=service)
        bleak = ModuleType("bleak")
        bleak.BleakClient = Client
        bleak.BleakScanner = SimpleNamespace(discover=discover)
        bleak_error = ModuleType("bleak.exc")
        bleak_error.BleakError = type("BleakError", (Exception,), {})
        with TemporaryDirectory() as directory, patch.dict(sys.modules, {"bleak": bleak, "bleak.exc": bleak_error}):
            path = Path(directory) / "board.json"
            output = io.StringIO()
            with redirect_stdout(output):
                await check_ble(0, breath_archive_check=True, save_breath_baseline=path)
            self.assertEqual(load_baseline(path).boot, BOOT_B)
            self.assertIn("1 口完成时间未知", output.getvalue())
        self.assertFalse(link.is_connected)
        self.assertEqual(link.queries, [0])


class BaselineTests(unittest.TestCase):
    def setUp(self):
        self.baseline = Snapshot(ADDRESS, BOOT_A, (breath(1), breath(2, epoch=0)))

    def test_round_trip_exclusive_output_and_malformed_input(self):
        with TemporaryDirectory() as directory:
            path = Path(directory) / "recordings" / "board.json"
            save_baseline(path, self.baseline)
            self.assertEqual(load_baseline(path), self.baseline)
            with self.assertRaisesRegex(ArchiveCheckError, "无法保存"):
                save_baseline(path, self.baseline)
            self.assertEqual(load_baseline(path), self.baseline)
            path.write_bytes(b"{}")
            with self.assertRaisesRegex(ArchiveCheckError, "无法读取"):
                load_baseline(path)

    def test_save_requires_current_boot_sample(self):
        with TemporaryDirectory() as directory:
            path = Path(directory) / "board.json"
            with self.assertRaisesRegex(ArchiveCheckError, "本次启动尚无"):
                save_baseline(path, replace(self.baseline, boot=BOOT_B))
            self.assertFalse(path.exists())

    def test_comparison_confirms_reboot_and_accepts_normal_rotation_or_resolved_time(self):
        current = Snapshot(ADDRESS.lower(), BOOT_B, self.baseline.records)
        self.assertEqual(compare_baseline(self.baseline, current), (2, 0, 0))
        resolved = replace(self.baseline.records[1], epoch=UTC_SECOND + 12)
        newer = tuple(breath(cursor, boot=BOOT_B, sequence=cursor - 2) for cursor in range(3, 258))
        rotated = replace(current, records=(resolved, *newer))
        self.assertEqual(compare_baseline(self.baseline, rotated), (1, 1, 1))

    def test_comparison_rejects_wrong_device_stale_boot_rollback_missing_evidence_and_mutation(self):
        records = self.baseline.records
        current = Snapshot(ADDRESS, BOOT_B, records)
        cases = (
            (replace(current, address="Different"), "基线设备"),
            (replace(current, boot=BOOT_A), "启动标识与基线相同"),
            (replace(current, records=records[:1]), "游标倒退"),
            (replace(current, records=(breath(257, boot=BOOT_B),)), "无法证明跨重启"),
            (replace(current, records=(replace(records[0], epoch=0), records[1])), "与基线不符"),
            (replace(current, records=(records[0], replace(records[1], flags=7))), "与基线不符"),
            (replace(current, records=(records[0], replace(records[1], peak_pa=30))), "与基线不符"),
            (replace(current, records=(records[0], replace(records[1], sequence=4))), "与基线不符"),
        )
        for after, message in cases:
            with self.subTest(message=message), self.assertRaisesRegex(ArchiveCheckError, message):
                compare_baseline(self.baseline, after)


class ArchiveCliTests(unittest.TestCase):
    def test_comparing_uses_baseline_address_and_checks_usb_first(self):
        with TemporaryDirectory() as directory, patch("tools.check_s3.check_ble") as ble, patch("tools.check_s3.check_usb") as usb:
            path = Path(directory) / "board.json"
            baseline = Snapshot(ADDRESS, BOOT_A, (breath(1),))
            save_baseline(path, baseline)
            args = ["--port", "COM9", "--breath-archive-check", "--compare-breath-baseline", str(path)]
            self.assertEqual(main(args), 0)
            usb.assert_called_once_with("COM9")
            self.assertEqual(ble.await_args.kwargs["address"], ADDRESS)
            self.assertEqual(ble.await_args.kwargs["compare_breath_baseline"], baseline)
            ble.reset_mock()
            usb.side_effect = CheckError("USB disconnected")
            with redirect_stderr(io.StringIO()):
                self.assertEqual(main(args), 1)
            ble.assert_not_called()

    def test_cli_rejects_incompatible_options_and_never_overwrites_a_baseline(self):
        with TemporaryDirectory() as directory, patch("tools.check_s3.check_ble") as ble:
            path = Path(directory) / "board.json"
            save_baseline(path, Snapshot(ADDRESS, BOOT_A, (breath(1),)))
            for options in (
                ["--save-breath-baseline", str(path)],
                ["--breath-archive-check", "--monitor", "2"],
                ["--breath-archive-check", "--save-breath-baseline", str(path)],
                ["--breath-archive-check", "--compare-breath-baseline", str(path), "--address", "Different"],
            ):
                with self.subTest(options=options), redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as error:
                    main(options)
                self.assertEqual(error.exception.code, 2)
            ble.assert_not_called()
