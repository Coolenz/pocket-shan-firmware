import contextlib
import io
import struct
import unittest
from unittest.mock import patch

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
        elif message.startswith('再按一次鼻键'):
            idle = self.idle_levels ^ inputs.NOSE_RAW if self.fault == 'unstable_idle' else self.idle_levels
            nonzero = START_NONZERO if self.fault == 'silent_mic' else 0x55
            self.emit(inputs.HARDWARE, hardware(inputs.READY_INPUTS | idle, samples=0x80,
                                               nonzero=nonzero, presses=1, edges=1))
            self.emit(inputs.STATE, state(count=2))


class InputCheckTests(unittest.IsolatedAsyncioTestCase):
    async def verify(self, client, *, peripheral=True):
        with patch.object(inputs, 'HUMAN_TIMEOUT', 0.08):
            await inputs.verify_inputs(client, FakeService(peripheral), UUID_STEM, report=client.report)

    async def test_real_sequence_with_counter_wrap_and_no_gatt_writes(self):
        for peripheral in (False, True):
            with self.subTest(peripheral=peripheral):
                client = FakeLink()
                await self.verify(client, peripheral=peripheral)
                self.assertTrue(client.reports[-1].startswith('接线验收通过'))
                self.assertIn('144 个样本，其中 93 个非零', client.reports[-1])
                self.assertEqual(client.stopped, [inputs.BREATH, inputs.HARDWARE, inputs.STATE])

    async def test_reports_raw_idle_levels_only_when_start_and_end_match(self):
        for levels, expected in ((inputs.AIRFLOW_RAW, 'GPIO13=0，GPIO9=1'),
                                 (inputs.NOSE_RAW, 'GPIO13=1，GPIO9=0')):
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
            ('no_gpio_activity', 'GPIO9 有效电平跳变'), ('invalid_breath', '一口有效吹气'),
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


class InputCheckCliTests(unittest.TestCase):
    def test_cannot_mix_passive_input_flow_with_other_checks(self):
        for extra in (['--guide-test', 'default'], ['--record-test', '1'], ['--monitor', '1'], ['--usb-only', '--port', 'COM9']):
            with self.subTest(extra=extra), contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as error:
                check_s3.main(['--input-test', *extra])
            self.assertEqual(error.exception.code, 2)
