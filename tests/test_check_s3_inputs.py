import contextlib
import io
import struct
import unittest
from unittest.mock import AsyncMock, patch

from tools import check_s3
from tools import check_s3_inputs as inputs


UUID_STEM = check_s3.UUID_STEM
START_SAMPLES = 0xfffffff0
START_NONZERO = 0xfffffff8


def state(phase=0, count=0, flags=0):
    packet = bytearray(17)
    packet[0:2] = bytes((1, phase))
    packet[3] = count
    packet[10] = flags
    return packet


def hardware(flags=inputs.READY_INPUTS, *, samples=START_SAMPLES, nonzero=START_NONZERO, presses=0xffff,
             edges=0xffff):
    return struct.pack("<BBIIHHH", 1, flags, samples, nonzero, 42, presses, edges)


def breath(count, valid, sequence, peak=inputs.PRESSURE_UNAVAILABLE):
    return struct.pack("<BBBhBBH", 1, count, valid, peak, 255, 2, sequence)


class FakeService:
    def __init__(self, peripheral=True):
        self.peripheral = peripheral

    def get_characteristic(self, value):
        channel = int(value[-4:], 16)
        assert value.startswith(UUID_STEM)
        return None if channel == inputs.PERIPHERALS and not self.peripheral else channel


class FakeLink:
    is_connected = True

    def __init__(self, fault=None, idle_levels=inputs.AIRFLOW_RAW):
        self.fault = fault
        self.idle_levels = idle_levels
        self.callbacks = {}
        self.stopped = []
        self.reports = []

    async def start_notify(self, characteristic, callback):
        if self.fault == 'subscribe' and characteristic == inputs.BREATH:
            raise RuntimeError('not available')
        self.callbacks[characteristic] = callback

    async def stop_notify(self, characteristic):
        self.stopped.append(characteristic)
        self.callbacks.pop(characteristic)

    async def read_gatt_char(self, characteristic, *, use_cached):
        assert not use_cached
        if characteristic == inputs.STATE:
            return state(flags=inputs.MOCK_PROFILE if self.fault == 'mock' else 0)
        if characteristic == inputs.HARDWARE:
            ready = 0x05 if self.fault == 'missing_gpio' else inputs.READY_INPUTS
            return hardware(flags=ready | self.idle_levels)
        if characteristic == inputs.BREATH:
            return breath(4, 1, 0xffff)
        assert characteristic == inputs.PERIPHERALS
        return bytes((1, 0x20 if self.fault == 'sdp31' else 0, 0, 0, 0, 0, 0, 0, 0))

    async def write_gatt_char(self, *_args, **_kwargs):
        raise AssertionError('Physical input acceptance must not send BLE commands')

    def emit(self, channel, packet):
        self.callbacks[channel](channel, packet)

    def report(self, message):
        self.reports.append(message)
        if message.startswith('按一下鼻键') and self.fault != 'no_press':
            self.emit(inputs.HARDWARE, hardware(presses=1 if self.fault == 'double_press' else 0))
            self.emit(inputs.STATE, state(inputs.CALIBRATION))
        elif message.startswith('第一口'):
            self.emit(inputs.STATE, state(inputs.EXHALE))
            self.emit(inputs.BREATH, breath(1, int(self.fault == 'quiet_valid'), 0))
            self.emit(inputs.STATE, state(inputs.EXHALE, 1))
        elif message.startswith('现在朝气流传感器'):
            if self.fault != 'no_gpio_activity':
                raw = self.idle_levels ^ inputs.AIRFLOW_RAW
                self.emit(inputs.HARDWARE, hardware(inputs.READY_INPUTS | inputs.AIRFLOW_ACTIVE | raw,
                                                   samples=20, nonzero=START_NONZERO, presses=0, edges=0))
            self.emit(inputs.BREATH, breath(2, int(self.fault != 'invalid_breath'), 1,
                                           peak=55 if self.fault == 'pressure' else inputs.PRESSURE_UNAVAILABLE))
        elif message.startswith('长按鼻键 2 秒'):
            idle = self.idle_levels ^ inputs.NOSE_RAW if self.fault == 'unstable_idle' else self.idle_levels
            nonzero = START_NONZERO if self.fault == 'silent_mic' else 0x55
            self.emit(inputs.HARDWARE, hardware(inputs.READY_INPUTS | idle, samples=0x80,
                                               nonzero=nonzero, presses=1, edges=1))
            self.emit(inputs.STATE, state(count=2))


class HoldLink(FakeLink):
    def sample(self, edges, *, active=False, presses=0):
        level = (self.idle_levels ^ inputs.AIRFLOW_RAW) if active else self.idle_levels
        flags = inputs.READY_INPUTS | level | (inputs.AIRFLOW_ACTIVE if active else 0)
        self.emit(inputs.HARDWARE, hardware(flags, samples=0x80, nonzero=0x55, presses=presses, edges=edges))

    def report(self, message):
        if message.startswith("现在启动可控"):
            self.reports.append(message)
            self.sample(0, active=True)
            self.emit(inputs.BREATH, breath(2, 1, 1))
            self.sample(0, active=True)
            self.emit(inputs.STATE, state(inputs.EXHALE, 2))
            if self.fault == "edge_changed":
                self.sample(1)
                self.sample(2, active=True)
            self.emit(inputs.BREATH, breath(3, int(self.fault == "duplicate_breath"),
                                           4 if self.fault == "sequence_gap" else 2))
            if self.fault != "stale_hardware":
                self.sample(2 if self.fault == "edge_changed" else 0, active=True)
        elif message.startswith("请关闭外部气流源"):
            self.reports.append(message)
            self.sample(1)
            self.emit(inputs.STATE, state(inputs.EXHALE, 3))
        elif message.startswith("现在再次启动外部气流"):
            self.reports.append(message)
            self.sample(2, active=True)
            self.emit(inputs.BREATH, breath(4, int(self.fault != "not_rearmed"), 3))
            self.sample(3)
        elif message.startswith("长按鼻键 2 秒"):
            self.reports.append(message)
            self.sample(3, presses=1)
            self.emit(inputs.STATE, state(count=4))
        else:
            super().report(message)


class InputCheckTests(unittest.IsolatedAsyncioTestCase):
    async def verify(self, client, *, peripheral=True, hold_test=False):
        with patch.object(inputs, 'HUMAN_TIMEOUT', 0.08), patch.object(inputs, 'HARDWARE_REPORT_TIMEOUT', 0.08):
            await inputs.verify_inputs(client, FakeService(peripheral), UUID_STEM, report=client.report, hold_test=hold_test)

    async def test_real_sequence_with_counter_wrap_and_no_gatt_writes(self):
        for peripheral in (False, True):
            with self.subTest(peripheral=peripheral):
                client = FakeLink()
                await self.verify(client, peripheral=peripheral)
                self.assertTrue(client.reports[-1].startswith('接线验收通过'))
                self.assertIn('144 个样本，其中 93 个非零', client.reports[-1])
                self.assertEqual(client.stopped, [inputs.BREATH, inputs.HARDWARE, inputs.STATE])

    async def test_reports_raw_idle_levels_only_when_start_and_end_match(self):
        for levels, expected in ((inputs.AIRFLOW_RAW, 'GPIO2=0，GPIO42=1'),
                                 (inputs.NOSE_RAW, 'GPIO2=1，GPIO42=0')):
            with self.subTest(levels=levels):
                client = FakeLink(idle_levels=levels)
                await self.verify(client)
                self.assertIn(expected, client.reports[-2])
        unstable = FakeLink('unstable_idle')
        await self.verify(unstable)
        self.assertIn('起止静止电平不一致', unstable.reports[-2])

    async def test_rejects_unverified_hardware_and_busy_steps(self):
        cases = (
            ('mock', '模拟外设'), ('sdp31', '配置了 SDP31'), ('missing_gpio', '必须均已初始化'),
            ('no_press', '按下计数增加并进入校准'), ('double_press', '只按一次'), ('quiet_valid', '第一口'),
            ('no_gpio_activity', 'GPIO42 有效电平跳变'), ('invalid_breath', '一口有效吹气'),
            ('pressure', '第二口回报'), ('silent_mic', '非零采样增长'),
        )
        for fault, expected in cases:
            with self.subTest(fault=fault):
                client = FakeLink(fault)
                with self.assertRaisesRegex(inputs.InputCheckError, expected):
                    await self.verify(client)
                self.assertFalse(any('接线验收通过' in report for report in client.reports))
                self.assertFalse(client.callbacks)

    async def test_failed_subscribe_cleans_up_existing_subscriptions(self):
        client = FakeLink('subscribe')
        with self.assertRaisesRegex(RuntimeError, 'not available'):
            await self.verify(client)
        self.assertEqual(client.stopped, [inputs.HARDWARE, inputs.STATE])

    async def test_sustained_gpio_input_counts_once_and_rearms_after_release(self):
        client = HoldLink()
        await self.verify(client, hold_test=True)
        self.assertIn("持续气流跨两口仅一次有效，释放后再次触发有效", client.reports[-1])
        self.assertEqual(client.stopped, [inputs.BREATH, inputs.HARDWARE, inputs.STATE])

    async def test_sustained_gpio_input_needs_fresh_continuous_hardware_and_each_breath(self):
        cases = (("edge_changed", "中间没有释放"), ("duplicate_breath", "重复判为有效"),
                 ("sequence_gap", "第三口回报"), ("stale_hardware", "第三口结束后新的 GPIO42 诊断"),
                 ("not_rearmed", "未计入第四口有效呼吸"))
        for fault, expected in cases:
            with self.subTest(fault=fault):
                client = HoldLink(fault)
                with self.assertRaisesRegex(inputs.InputCheckError, expected):
                    await self.verify(client, hold_test=True)
                self.assertFalse(client.callbacks)
                self.assertFalse(any("接线验收通过" in message for message in client.reports))


class InputCheckCliTests(unittest.TestCase):
    def test_cannot_mix_passive_input_flow_with_other_checks(self):
        for extra in (['--guide-test', 'default'], ['--record-test', '1'], ['--monitor', '1'], ['--usb-only', '--port', 'COM9']):
            with self.subTest(extra=extra), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as error:
                check_s3.main(['--input-test', *extra])
            self.assertEqual(error.exception.code, 2)

    def test_hold_modifier_requires_input_test_and_passes_through_to_ble(self):
        with contextlib.redirect_stderr(io.StringIO()) as stderr, self.assertRaises(SystemExit) as error:
            check_s3.main(['--input-hold-test'])
        self.assertEqual(error.exception.code, 2)
        self.assertIn('--input-hold-test 需要 --input-test', stderr.getvalue())

        with patch.object(check_s3, 'check_ble', new_callable=AsyncMock) as ble:
            self.assertEqual(check_s3.main(['--input-test', '--input-hold-test']), 0)
        self.assertTrue(ble.await_args.kwargs['input_test'])
        self.assertTrue(ble.await_args.kwargs['input_hold_test'])
