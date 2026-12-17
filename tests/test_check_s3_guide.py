import contextlib
import io
import unittest
from unittest.mock import patch

from tools import check_s3, check_s3_guide as guide


PATTERNS = (
    ((2, 4), (3, 2), (4, 6)),
    ((2, 4), (4, 6)),
    ((2, 4), (3, 4), (4, 4), (6, 4)),
)


def packet(phase=0, count=0, remaining=0, flags=0, brightness=0):
    return bytes((1, phase, 0, count, 0, brightness, 0, 0, 0, 0, flags, 0, 0, 0, 0)) + remaining.to_bytes(2, "little")


class FakeService:
    def __init__(self, presets=True):
        self.presets = presets

    def get_characteristic(self, uuid):
        number = int(uuid[-4:], 16)
        return number if number in (1, 2) or (number == 14 and self.presets) else None


class FakeClient:
    is_connected = True

    def __init__(self, cycles, fault=None, *, finite_supported=False):
        self.cycles = cycles
        self.fault = fault
        self.clock = 100.0
        self.state = packet(flags=0x20 if fault == "recording" else 0)
        if fault == "constant_dark":
            self.state = packet(brightness=0)
        elif fault == "changing_feed_light":
            self.state = packet(flags=0x10, brightness=15)
        self.mask = 0b111 | (guide.GUIDE_FINITE_SUPPORTED if finite_supported else 0)
        self.active = 255
        self.finish_at = None
        self.commands = []
        self.notifier = None

    async def start_notify(self, characteristic, callback):
        assert characteristic == 2
        self.notifier = callback
        if self.fault == "notification_conflict":
            callback(2, packet(2, remaining=1000))

    async def stop_notify(self, characteristic):
        assert characteristic == 2
        self.notifier = None
        if self.fault == "notify_cleanup":
            raise RuntimeError("取消订阅失败")

    async def read_gatt_char(self, characteristic, *, use_cached):
        assert use_cached is False
        if characteristic == 2:
            return self.state
        if self.finish_at is not None and self.clock >= self.finish_at:
            return bytes((1, self.mask & ~guide.GUIDE_FINITE_ACTIVE, 255))
        return bytes((1, self.mask, self.active))

    def emit(self, at, phase, count, remaining=0, motor=False, brightness=0):
        self.clock = at
        self.state = packet(phase, count, remaining, int(motor), brightness)
        self.notifier(2, self.state)

    def pulse_phase(self, at, phase, count, duration, pulses):
        duration_ms = duration * 1000
        calibration_level = self.state[5]

        def sample(elapsed, motor=False, received_ms=None):
            remaining_ms = max(0, duration_ms - elapsed)
            if self.fault == "constant_dark":
                brightness = 0
            elif phase == 2:
                brightness = 100 * elapsed // duration_ms
            elif phase == 3:
                brightness = 99 if self.fault == "dim_hold" else 100
            elif phase == 4:
                brightness = 100 if self.fault == "fixed_exhale" else 100 * remaining_ms // duration_ms
            elif phase in (guide.REST, guide.COMPLETE):
                brightness = 40 if self.fault == "bright_rest" else 0
            elif phase == 1 and self.fault == "calibration_drift" and elapsed:
                brightness = 21
            elif phase == 1 and self.fault == "changing_feed_light":
                brightness = 17
            elif phase == guide.CALIBRATE:
                brightness = calibration_level
            elif phase == guide.IDLE:
                brightness = 20 if self.fault == "wrong_idle_after_stop" else 0
            else:
                brightness = 20
            received_ms = elapsed if received_ms is None else received_ms
            self.emit(at + received_ms / 1000, phase, count, remaining_ms, motor, brightness)

        for pulse in range(pulses):
            rise_ms = 180 * pulse
            width_ms = 100
            if phase == guide.HOLD:
                if self.fault == "late_hold_pulse":
                    sample(0)
                    rise_ms = 500
                elif self.fault == "missing_rising_edge":
                    rise_ms = 100
                elif self.fault in ("overlong_hold_pulse", "missing_falling_edge"):
                    width_ms = 800
            if phase == guide.INHALE and pulse == 1 and self.fault == "wide_transition_gap":
                sample(300)
                rise_ms = 500
            if phase != guide.IDLE and self.fault == "valid_haptic_jitter":
                rise_ms += 20 if pulse == 0 else 40
                width_ms = 120 if pulse == 0 else 80
                # Windows can deliver both edges to the host together after queueing their reports.
                arrival_ms = rise_ms + width_ms + 20
                sample(rise_ms, True, received_ms=arrival_ms)
                sample(rise_ms + width_ms, received_ms=arrival_ms)
                continue
            sample(rise_ms, True)
            if phase == guide.HOLD and self.fault == "overlong_hold_pulse":
                sample(rise_ms + 200, True)
            sample(rise_ms + width_ms)
        if not pulses:
            sample(0)
        if duration:
            if self.fault != "missing_middle" or phase != 2:
                sample(duration_ms // 2)
            if self.fault != "missing_late" or phase != 4:
                sample(duration_ms - 200)

    async def write_gatt_char(self, characteristic, command, *, response):
        assert characteristic == 1 and response and self.notifier
        self.commands.append(command)
        if command == bytes((1, 3)):
            count = self.state[3]
            self.active = 255
            self.mask &= ~guide.GUIDE_FINITE_ACTIVE
            pulses = {"stop_pulse": 1, "extra_stop_pulse": 3}.get(self.fault, 2)
            self.pulse_phase(self.clock + 0.02, 0, count, 0, pulses)
            return

        assert command[0] == 1 and command[1] in (2, 16, 21)
        preset = command[2] if command[1] != 2 else 0
        finite = command[1] == 21 and self.fault != "finite_as_continuous"
        self.finish_at = None
        if finite:
            self.mask |= guide.GUIDE_FINITE_ACTIVE
        self.active = 2 if self.fault == "different_preset" else preset
        if self.fault in ("lost_start", "start_ack", "notify_cleanup", "unrelated_start"):
            self.clock += 0.05
            self.state = packet(1, remaining=500 if self.fault == "unrelated_start" else 1970)
            if self.fault == "start_ack":
                raise TimeoutError()
            return

        self.emit_guide(preset, finite)

    def emit_guide(self, preset, finite):
        calibration_start = self.clock + 0.02
        self.pulse_phase(calibration_start, 1, 0, 2, 0)
        at = calibration_start + (3 if self.fault == "bad_timing" else 2)
        for cycle in range(self.cycles):
            for phase, duration in PATTERNS[preset]:
                if phase == guide.REST and cycle == 2 and self.fault == "finite_skips_final_rest":
                    break
                count = cycle + (phase == 6)
                if self.fault == "bad_count" and phase == 6:
                    count -= 1
                if self.fault == "wrong_phase" and phase == 3:
                    phase = 6
                pulses = 2 if phase == 2 and preset != 2 and cycle else 1
                if self.fault == "no_motor" and phase == 3:
                    pulses = 0
                self.pulse_phase(at, phase, count, duration, pulses)
                at += duration
            if self.fault == "legacy_ends" and cycle == 2:
                self.emit(at, 5, 3, 2000, True)
                return
        if finite:
            self.finish_at = at
            if self.fault == "finite_short_complete":
                self.emit(at, guide.COMPLETE, self.cycles, 3000, preset != 2, brightness=0)
                self.emit(at + 0.10, guide.COMPLETE, self.cycles, 2900, brightness=0)
                self.emit(at + 1.40, guide.COMPLETE, self.cycles, 1600, brightness=0)
                self.emit(at + 1.95, guide.IDLE, self.cycles)
            else:
                pulses = int(preset != 2)
                self.pulse_phase(at, guide.COMPLETE, self.cycles, 3, pulses)
                self.emit(at + (4 if self.fault == "finite_long_complete" else 3), guide.IDLE, self.cycles,
                          motor=self.fault == "finite_extra_motor")
            return
        self.pulse_phase(at, 2, self.cycles, 4, 1 if preset == 2 else 2)


class NoseGuideService(FakeService):
    def __init__(self, *, timing=True):
        super().__init__()
        self.timing = timing

    def get_characteristic(self, uuid):
        number = int(uuid[-4:], 16)
        assert number != 1, "physical nose acceptance must not acquire the control characteristic"
        if number == 0x1a:
            return number if self.timing else None
        return 4 if number == 4 else super().get_characteristic(uuid)


class NoseGuideClient(FakeClient):
    def __init__(self, fault=None):
        super().__init__(guide.NOSE_GUIDE_CYCLES, fault)
        self.presses = 0xFFFF
        self.nose_notifier = None
        if fault == "mock":
            self.state = packet(flags=guide.MOCK_PROFILE_FLAG)

    def nose_diagnostics(self):
        flags = guide.NOSE_READY_FLAG if self.fault != "unready" else 0
        return bytes([1, flags]) + bytes(10) + self.presses.to_bytes(2, "little") + bytes(2)

    async def start_notify(self, characteristic, callback):
        if characteristic == 4:
            self.nose_notifier = callback
        else:
            await super().start_notify(characteristic, callback)

    async def stop_notify(self, characteristic):
        if characteristic == 4:
            self.nose_notifier = None
        else:
            await super().stop_notify(characteristic)

    async def read_gatt_char(self, characteristic, *, use_cached):
        if characteristic == 0x1a:
            assert not use_cached
            if self.fault == "slow_preflight":
                self.clock = self.auto_end - 2.2
            mode = 2 if self.fault == "app_clock" else 1
            seconds = 0 if self.fault == "no_countdown" else int(self.auto_end - self.clock + 0.999)
            return bytes((1, mode, 4, 2, 6, 0, seconds, 0))
        if characteristic == 4:
            assert not use_cached
            return self.nose_diagnostics()
        return await super().read_gatt_char(characteristic, use_cached=use_cached)

    async def write_gatt_char(self, characteristic, command, *, response):
        raise AssertionError(f"unexpected BLE control write: {command!r}")

    def start_from_nose(self):
        if self.fault != "unrelated_start":
            self.presses = (self.presses + 1) & 0xFFFF
        self.active = 0
        self.auto_end = self.clock + 0.02 + 2 + 90
        self.emit_guide(0, False)

    def stop_from_nose(self):
        if self.fault == "auto_end":
            self.clock = self.auto_end - 2.15
        if self.fault != "unrelated_stop":
            self.clock += 0.1
            self.nose_notifier(4, self.nose_diagnostics())
            self.clock += 0.1
            self.presses += 2 if self.fault == "double_stop" else 1
            self.nose_notifier(4, self.nose_diagnostics())
        self.active = 255
        delay = {"early_stop": 0.95, "late_stop": 2.7, "stop_uncertain": 2.45}.get(self.fault, 1.95)
        count = self.state[3]
        self.pulse_phase(self.clock + delay, guide.IDLE, count, 0, 2)


class NoseGuideAcceptanceTest(unittest.IsolatedAsyncioTestCase):
    async def verify(self, client):
        output = []

        def report(message):
            output.append(message)
            if message.startswith("请在"):
                client.start_from_nose()
            elif message.startswith("已进入第 6 口"):
                client.stop_from_nose()

        try:
            with (patch.object(guide, "monotonic", lambda: client.clock),
                  patch.object(guide, "NOSE_ACTION_TIMEOUT", 0.05)):
                await guide.verify_nose_guide(client, NoseGuideService(timing=client.fault != "old_firmware"),
                                              report=report)
        finally:
            self.assertEqual(client.commands, [])
            self.assertIsNone(client.notifier)
            self.assertIsNone(client.nose_notifier)
        return output

    async def test_requires_physical_stop_after_five_cycles_before_auto_end(self):
        for version in (None, "old_firmware"):
            client = NoseGuideClient(version)
            output = await self.verify(client)
            self.assertIn("已进入第 6 口", output[1])
            self.assertIn("实物鼻键验收通过", output[-1])
            self.assertEqual(client.presses, 1)
            self.assertEqual(client.state[3], 5)
            self.assertLess(client.clock, client.auto_end)

    async def test_rejects_unproven_or_incorrect_physical_acceptance_with_no_control_write(self):
        cases = (("unrelated_start", "恰好一次 GPIO2"), ("legacy_ends", "阶段顺序异常"),
                 ("unrelated_stop", "第二次 GPIO2 鼻键按压超时"), ("early_stop", "过早回到待机"),
                 ("late_stop", "回到待机过晚"),
                 ("stop_uncertain", "时间分辨率不足"),
                 ("auto_end", "无法确认人工提前退出"), ("slow_preflight", "自动结束时间不足"),
                 ("app_clock", "001A"), ("no_countdown", "001A"),
                 ("double_stop", "应只按一次鼻键"), ("mock", "使用模拟外设"), ("unready", "鼻键诊断"))
        for fault, message in cases:
            with self.subTest(fault=fault), self.assertRaisesRegex(guide.GuideCheckError, message):
                await self.verify(NoseGuideClient(fault))


class GuideAcceptanceTest(unittest.IsolatedAsyncioTestCase):
    async def verify(self, client, preset, cycles, service=None, *, three_rounds=False):
        link_class = TimedGuideLink if three_rounds else guide.GuideLink
        with (patch.object(guide, "monotonic", lambda: client.clock),
              patch.object(guide, "GuideLink", link_class),
              patch.object(guide, "START_TIMEOUT", 0.05),
              contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO())):
            await guide.verify_guide(client, service or FakeService(), preset, cycles, three_rounds=three_rounds)

    async def test_all_preset_sequences_and_ten_continuous_cycles(self):
        client = FakeClient(10)
        await self.verify(client, "all", 10)
        self.assertEqual(client.commands, [b"\x01\x02", b"\x01\x03", b"\x01\x10\x01", b"\x01\x03",
                                           b"\x01\x10\x02", b"\x01\x03"])
        self.assertIsNone(client.notifier)

    async def test_default_wire_fallback_and_legacy_autostop(self):
        client = FakeClient(1)
        await self.verify(client, "default", 1, FakeService(presets=False))
        self.assertEqual(client.commands, [b"\x01\x02", b"\x01\x03"])

        legacy = FakeClient(10, "legacy_ends")
        with self.assertRaisesRegex(guide.GuideCheckError, "阶段顺序异常"):
            await self.verify(legacy, "default", 10, FakeService(presets=False))
        self.assertIsNone(legacy.notifier)

    async def test_three_rounds_all_presets_complete_and_return_idle_without_stop(self):
        client = FakeClient(3, finite_supported=True)
        await self.verify(client, "all", 3, three_rounds=True)
        self.assertEqual(client.commands, [bytes((1, 21, preset)) for preset in range(3)])
        self.assertIsNone(client.notifier)

    async def test_three_rounds_require_explicit_support_and_confirm_requested_mode(self):
        for service in (FakeService(), FakeService(presets=False)):
            client = FakeClient(3)
            with self.assertRaisesRegex(guide.GuideCheckError, "未报告支持三轮练习"):
                await self.verify(client, "default", 3, service, three_rounds=True)
            self.assertEqual(client.commands, [])
            self.assertIsNone(client.notifier)

        client = FakeClient(3, "finite_as_continuous", finite_supported=True)
        with self.assertRaisesRegex(guide.GuideCheckError, "没有回传.*三轮练习状态"):
            await self.verify(client, "rectangle", 3, three_rounds=True)
        self.assertEqual(client.commands, [bytes((1, 21, 1))])
        self.assertIsNone(client.notifier)

    async def test_three_rounds_reject_skipped_rest_incorrect_completion_time_and_extra_idle_pulse(self):
        for fault, preset, expected in (
            ("finite_skips_final_rest", "box", "预期呼气后停顿"),
            ("finite_short_complete", "default", "完成通知间隔"),
            ("finite_long_complete", "rectangle", "完成通知间隔"),
            ("finite_extra_motor", "box", "待机时重复开启了马达"),
        ):
            with self.subTest(fault=fault):
                client = FakeClient(3, fault, finite_supported=True)
                with self.assertRaisesRegex(guide.GuideCheckError, expected):
                    await self.verify(client, preset, 3, three_rounds=True)
                self.assertEqual(len(client.commands), 1)
                self.assertIsNone(client.notifier)

    async def test_three_rounds_stop_only_a_confirmed_run_on_start_timeout(self):
        client = FakeClient(3, "lost_start", finite_supported=True)
        with self.assertRaisesRegex(guide.GuideCheckError, "等待校准通知超时"):
            await self.verify(client, "box", 3, three_rounds=True)
        self.assertEqual(client.commands, [bytes((1, 21, 2)), bytes((1, 3))])
        self.assertIsNone(client.notifier)

    async def test_preflight_rejects_recording_conflicting_state_and_missing_presets(self):
        cases = (("recording", "default", FakeService()), ("notification_conflict", "default", FakeService()),
                 (None, "rectangle", FakeService(presets=False)), (None, "all", FakeService(presets=False)))
        for fault, preset, service in cases:
            with self.subTest(fault=fault, preset=preset):
                client = FakeClient(1, fault)
                with self.assertRaises(guide.GuideCheckError):
                    await self.verify(client, preset, 1, service)
                self.assertEqual(client.commands, [])
                self.assertIsNone(client.notifier)

    async def test_phase_faults_fail_and_stop_own_guide(self):
        for fault, preset, message in (("bad_timing", "default", "通知间隔"),
                                       ("wrong_phase", "default", "阶段顺序异常"),
                                       ("bad_count", "box", "预期第 1 口"),
                                       ("no_motor", "default", "马达脉冲")):
            with self.subTest(fault=fault):
                client = FakeClient(1, fault)
                with self.assertRaisesRegex(guide.GuideCheckError, message):
                    await self.verify(client, preset, 1)
                self.assertEqual(client.commands[-1], b"\x01\x03")
                self.assertIsNone(client.notifier)

    async def test_command_width_start_and_transition_gap_use_device_phase_time(self):
        cases = (("overlong_hold_pulse", 1, "屏息马达脉冲时长不符"),
                 ("late_hold_pulse", 1, "屏息首次马达指令未在阶段开始"),
                 ("wide_transition_gap", 1, "吸气马达脉冲间隔不符"),
                 ("wide_transition_gap", 2, "吸气马达脉冲间隔不符"))
        for fault, cycles, reason in cases:
            with self.subTest(fault=fault, cycles=cycles):
                client = FakeClient(cycles, fault)
                with self.assertRaisesRegex(guide.GuideCheckError, reason):
                    await self.verify(client, "default", cycles)
                self.assertEqual(client.commands, [b"\x01\x02", b"\x01\x03"])
                self.assertIsNone(client.notifier)

    async def test_missing_motor_edges_are_distinguished_from_observed_bad_timing(self):
        cases = (("missing_rising_edge", "屏息缺少可确认首次开启时刻的马达边沿通知"),
                 ("missing_falling_edge", "屏息缺少可确认马达脉冲时长的边沿通知"))
        for fault, reason in cases:
            with self.subTest(fault=fault):
                client = FakeClient(1, fault)
                with self.assertRaisesRegex(guide.GuideCheckError, reason):
                    await self.verify(client, "default", 1)
                self.assertEqual(client.commands, [b"\x01\x02", b"\x01\x03"])
                self.assertIsNone(client.notifier)

    async def test_all_presets_allow_polling_jitter_and_paired_notification_arrivals(self):
        client = FakeClient(10, "valid_haptic_jitter")
        await self.verify(client, "all", 10)
        self.assertEqual(len(client.commands), 6)
        self.assertIsNone(client.notifier)

    async def test_light_ignores_preflight_feed_animation_drift_but_not_calibration_drift(self):
        await self.verify(FakeClient(1, "changing_feed_light"), "default", 1)
        with self.assertRaisesRegex(guide.GuideCheckError, "校准亮度指令"):
            await self.verify(FakeClient(1, "calibration_drift"), "default", 1)

    async def test_light_rejects_wrong_curves_and_missing_samples(self):
        cases = (("constant_dark", "default", "吸气亮度指令"),
                 ("dim_hold", "default", "屏息亮度指令"),
                 ("fixed_exhale", "rectangle", "呼气亮度指令"),
                 ("bright_rest", "box", "呼气后停顿亮度指令"),
                 ("wrong_idle_after_stop", "box", "待机亮度指令"),
                 ("missing_middle", "default", "吸气缺少中段亮度采样"),
                 ("missing_late", "default", "呼气缺少末段亮度采样"))
        for fault, preset, message in cases:
            with self.subTest(fault=fault, preset=preset):
                client = FakeClient(1, fault)
                with self.assertRaisesRegex(guide.GuideCheckError, message):
                    await self.verify(client, preset, 1)
                self.assertEqual(client.commands[-1], b"\x01\x03")
                self.assertIsNone(client.notifier)

    async def test_ambiguous_start_recovers_and_preserves_initial_failure(self):
        for fault, message in (("lost_start", "等待校准通知超时"), ("start_ack", "写入引导命令超时"),
                               ("notify_cleanup", "等待校准通知超时")):
            with self.subTest(fault=fault):
                client = FakeClient(1, fault)
                with self.assertRaisesRegex(guide.GuideCheckError, message):
                    await self.verify(client, "rectangle", 1)
                self.assertEqual(client.commands, [b"\x01\x10\x01", b"\x01\x03"])
                self.assertIsNone(client.notifier)

    async def test_wrong_active_preset_does_not_send_stop(self):
        client = FakeClient(1, "different_preset")
        with self.assertRaisesRegex(guide.GuideCheckError, "没有回传选定的引导节拍"):
            await self.verify(client, "rectangle", 1)
        self.assertEqual(client.commands, [b"\x01\x10\x01"])
        self.assertIsNone(client.notifier)

    async def test_start_timeout_does_not_stop_already_running_guide(self):
        client = FakeClient(1, "unrelated_start")
        with self.assertRaisesRegex(guide.GuideCheckError, "等待校准通知超时"):
            await self.verify(client, "default", 1)
        self.assertEqual(client.commands, [b"\x01\x02"])
        self.assertIsNone(client.notifier)

    async def test_missing_or_extra_stop_pulse_is_a_failure(self):
        for fault, message in (("stop_pulse", "等待待机马达脉冲通知超时"),
                               ("extra_stop_pulse", "待机收到多余的马达脉冲")):
            with self.subTest(fault=fault):
                client = FakeClient(1, fault)
                with self.assertRaisesRegex(guide.GuideCheckError, message):
                    await self.verify(client, "default", 1)
                self.assertEqual(client.commands, [b"\x01\x02", b"\x01\x03"])
                self.assertIsNone(client.notifier)


class StandbyService(FakeService):
    def get_characteristic(self, uuid):
        return 4 if uuid.endswith("0004") else super().get_characteristic(uuid)


class StandbyClient(FakeClient):
    def __init__(self, fault=None):
        super().__init__(1, fault)
        self.state = packet(flags=guide.MIC_STANDBY_FLAG)
        samples = [0xFFFF_F000, 192000, 288000, 844000, 844000]
        if self.fault == "no_late_samples":
            samples[2] = samples[1]
        elif self.fault == "sampling_while_asleep":
            samples[4] += 48000
        self.diagnostic_reads = iter(samples)
        self.diagnostic_times = []
        self.diagnostic_number = 0

    async def read_gatt_char(self, characteristic, *, use_cached):
        if characteristic != 4:
            return await super().read_gatt_char(characteristic, use_cached=use_cached)
        assert use_cached is False
        self.diagnostic_number += 1
        self.diagnostic_times.append(self.clock)
        samples = next(self.diagnostic_reads)
        if self.fault == "slow_read_masks_sampling":
            if self.diagnostic_number == 4:
                self.clock += 1.5
            elif self.diagnostic_number == 5 and self.clock >= self.sleep_at + 4:
                samples += 48000
        return b"\x01\x01" + samples.to_bytes(4, "little") + bytes(10)

    def update(self, at, phase=guide.IDLE, remaining=0, flags=0, *, count=0):
        self.clock = at
        self.state = packet(phase=phase, count=count, remaining=remaining, flags=flags)
        self.notifier(2, self.state)

    async def write_gatt_char(self, characteristic, command, *, response):
        assert characteristic == 1 and response and self.notifier
        self.commands.append(command)
        at = self.clock + 0.02
        if command == bytes((1, 2)):
            self.active = 0
            self.guide_started_at = at
            self.update(at, guide.CALIBRATE, 2000, guide.MIC_STANDBY_FLAG)
            self.update(at + 0.2, guide.CALIBRATE, 1800)
            self.update(at + 3.0, guide.INHALE, 3000)
            self.update(at + 7.0, guide.HOLD, 1000)
            self.update(at + 59.4, guide.EXHALE, 2600, count=4)
            self.update(at + 60.94, guide.EXHALE, 1060,
                        guide.MIC_STANDBY_FLAG if self.fault == "sleep_during_guide" else 0, count=4)
            self.update(at + 61.2, guide.EXHALE, 800, count=4)
            self.update(at + 62.4, guide.INHALE, 3600, count=5)
            return

        assert command == bytes((1, 3))
        self.active = 255
        self.update(at, flags=1)
        self.update(at + 0.40)
        delay = 10 if self.fault == "early_standby" else 60.46
        self.sleep_at = at + delay
        for period in (0, 0.94, 1.95, 2.97, 4.02, 5.1):
            flags = guide.MIC_STANDBY_FLAG
            if self.fault == "unexpected_wakeup" and period == 1.95:
                flags = 0
            self.update(at + delay + period, flags=flags)


class TimedGuideLink(guide.GuideLink):
    async def next_state(self, deadline, label, since=0):
        state = await super().next_state(deadline, label, since)
        self.client.clock = state.at
        return state


class StandbyAcceptanceTest(unittest.IsolatedAsyncioTestCase):
    async def verify(self, client):
        log = []
        with (patch.object(guide, "monotonic", lambda: client.clock),
              patch.object(guide, "GuideLink", TimedGuideLink)):
            await guide.verify_standby(client, StandbyService(), report=log.append)
        return log

    async def test_wakes_and_keeps_sampling_then_reenters_standby_after_stop_feedback(self):
        client = StandbyClient()
        report = await self.verify(client)
        self.assertIn("60.46 秒进入麦克风待机", report[-1])
        first, second = client.diagnostic_times[1:3]
        self.assertGreaterEqual(first, client.guide_started_at + 60)
        self.assertGreaterEqual(second - first, 1)
        self.assertEqual(client.commands, [b"\x01\x02", b"\x01\x03"])
        self.assertIsNone(client.notifier)

    async def test_rejects_early_standby_missing_activity_and_false_sleep_flag(self):
        cases = (
            ("sleep_during_guide", "提前进入待机"),
            ("no_late_samples", "引导末段"),
            ("early_standby", "早于预期"),
            ("sampling_while_asleep", "采样计数仍在递增"),
            ("slow_read_masks_sampling", "采样计数仍在递增"),
            ("unexpected_wakeup", "自行唤醒"),
        )
        for fault, reason in cases:
            with self.subTest(fault=fault):
                client = StandbyClient(fault)
                with self.assertRaisesRegex(guide.GuideCheckError, reason):
                    await self.verify(client)
                self.assertEqual(client.commands, [b"\x01\x02", b"\x01\x03"])
                self.assertIsNone(client.notifier)


class GuideCliTest(unittest.TestCase):
    def test_nose_guide_routes_only_to_read_only_mode(self):
        with patch.object(check_s3, "check_ble") as check_ble:
            self.assertEqual(check_s3.main(["--nose-guide-test"]), 0)
        check_ble.assert_awaited_once()
        self.assertIs(check_ble.await_args.kwargs["nose_guide_test"], True)
        self.assertIsNone(check_ble.await_args.kwargs["guide_test"])

    def test_nose_guide_requires_ble_and_cannot_use_command_guide_options(self):
        cases = (["--port", "COM9", "--usb-only"], ["--monitor", "1"],
                 ["--guide-test", "default"], ["--guide-cycles", "10"], ["--guide-three-rounds"])
        for args in cases:
            with (self.subTest(args=args), contextlib.redirect_stderr(io.StringIO()),
                  patch.object(check_s3, "check_ble") as check_ble, self.assertRaises(SystemExit) as error):
                check_s3.main(["--nose-guide-test", *args])
            self.assertEqual(error.exception.code, 2)
            check_ble.assert_not_called()

    def test_selected_usb_preflight_failure_blocks_nose_guide(self):
        with (patch.object(check_s3, "check_usb", side_effect=check_s3.CheckError("unavailable")) as check_usb,
              patch.object(check_s3, "check_ble") as check_ble, contextlib.redirect_stderr(io.StringIO())):
            self.assertEqual(check_s3.main(["--nose-guide-test", "--port", "COM9"]), 1)
        check_usb.assert_called_once_with("COM9")
        check_ble.assert_not_called()

    def test_three_round_flag_routes_three_cycles_to_ble(self):
        with patch.object(check_s3, "check_ble") as check_ble:
            self.assertEqual(check_s3.main(["--guide-test", "all", "--guide-three-rounds"]), 0)
        check_ble.assert_awaited_once()
        self.assertEqual(check_ble.await_args.kwargs["guide_test"], "all")
        self.assertEqual(check_ble.await_args.kwargs["guide_cycles"], 3)
        self.assertIs(check_ble.await_args.kwargs["guide_three_rounds"], True)

    def test_three_round_flag_requires_guide_test_and_cannot_override_cycle_count(self):
        cases = (["--guide-three-rounds"], ["--guide-test", "box", "--guide-cycles", "3", "--guide-three-rounds"])
        for args in cases:
            with (self.subTest(args=args), contextlib.redirect_stderr(io.StringIO()),
                  patch.object(check_s3, "check_ble") as check_ble, self.assertRaises(SystemExit) as error):
                check_s3.main(args)
            self.assertEqual(error.exception.code, 2)
            check_ble.assert_not_called()
