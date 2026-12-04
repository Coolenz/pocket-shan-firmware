import struct
import unittest

from tools.check_s3 import CheckError, breath_text, feed_status_text, read_device_state, retained_breath_history_text, state_text


def state_packet(count, *, extended=False, version=1):
    count_bytes = count.to_bytes(4 if extended else 1, "little")
    return bytes((version, 4, 3)) + count_bytes + struct.pack(
        "<BBBBBBBhhH", 77, 65, 30, 10, 20, 30, 0xc1, -12, 46, 1240,
    )


class BackendError(Exception):
    pass


class Device:
    def __init__(self, results):
        self.results = results
        self.reads = []

    async def read_gatt_char(self, characteristic, *, use_cached):
        if use_cached:
            raise AssertionError("Device state should be read from the active link")
        self.reads.append(characteristic)
        result = self.results[characteristic]
        if isinstance(result, Exception):
            raise result
        return result


class StateTests(unittest.IsolatedAsyncioTestCase):
    async def test_extended_state_uses_unsigned_count_and_the_shifted_fields(self):
        count = 2**31 + 42
        device = Device({"long": state_packet(count, extended=True), "short": state_packet(255)})
        observed = await read_device_state(device, "short", "long")

        self.assertEqual(device.reads, ["long"])
        self.assertIn(f"呼气 1.24 秒，呼吸 {count} 口，疲惫", observed)
        self.assertIn("电量 77%，亮度 65% / 光晕 30%", observed)
        self.assertIn("压差 -12 Pa，峰值 46 Pa，马达指令 开启，麦克风待机", observed)
        self.assertIn("呼吸 255 口", state_text(state_packet(255, extended=True), extended=True))

    async def test_invalid_or_failed_extended_read_falls_back_to_legacy(self):
        for bad_result in (state_packet(17), state_packet(256, extended=True, version=2),
                           BackendError("read failed")):
            with self.subTest(bad_result=bad_result):
                device = Device({"long": bad_result, "short": state_packet(255)})
                observed = await read_device_state(device, "short", "long", (BackendError,))
                self.assertIn("呼吸 ≥255 口", observed)
                self.assertEqual(device.reads, ["long", "short"])

    async def test_legacy_only_state_remains_strict(self):
        device = Device({"short": state_packet(42)})
        self.assertIn("呼吸 42 口", await read_device_state(device, "short"))
        self.assertEqual(device.reads, ["short"])
        with self.assertRaises(CheckError):
            state_text(state_packet(256, extended=True))

    def test_capped_legacy_breath_report_marks_its_lower_bound(self):
        report = struct.pack("<BBBhBBH", 1, 255, 1, 35, 77, 4, 400)
        self.assertIn("序号 400，第 ≥255 口，有效", breath_text(report))

    def test_feed_status_validates_token_and_packet(self):
        self.assertEqual(feed_status_text(struct.pack("<BBI", 1, 0, 0)), "暂无投喂")
        self.assertEqual(feed_status_text(bytes.fromhex("01 03 78 56 34 12")), "已结束，编号 0x12345678")
        for version, status, token in ((1, 0, 4), (1, 2, 0), (1, 5, 4), (2, 1, 4)):
            with self.subTest(version=version, status=status, token=token), self.assertRaises(CheckError):
                feed_status_text(struct.pack("<BBI", version, status, token))

    def test_retained_breath_reply_counts_boots_and_undated_rows_without_reusing_legacy_sequence(self):
        header = struct.pack("<BBI", 1, 2, 262)
        old = struct.pack("<I8sIBhI", 260, b"old boot", 1, 3, 20, 0)
        new = struct.pack("<I8sIBhI", 261, b"new boot", 1, 5, -32768, 1796328000)
        self.assertEqual(retained_breath_history_text(struct.pack("<BBI", 1, 0, 0)), "暂无持久记录")
        self.assertIn("首批 2 口（游标 260 到 261），来自 2 次启动，1 口完成时间未知",
                      retained_breath_history_text(header + old + new))
        for bad_data in (header + new + old, header + old, header + old + old,
                         struct.pack("<BBI", 1, 2, 260) + old + new):
            with self.subTest(bad_data=bad_data), self.assertRaises(CheckError):
                retained_breath_history_text(bad_data)
