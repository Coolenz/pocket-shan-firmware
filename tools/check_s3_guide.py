"""Verify the timing reported by BLE for command- or nose-button-started guides."""

import asyncio
from dataclasses import dataclass
import sys
from time import monotonic


UUID_STEM = "a0f11ea0-4c10-47b9-93b3-5f44ad01"
GATT_TIMEOUT = 8
START_TIMEOUT = 3
NOSE_ACTION_TIMEOUT = 20
NOSE_GUIDE_SECONDS = 90
NOSE_GUIDE_CYCLES = 5  # Default 4–2–6 rhythm leaves 30 s to demonstrate a manual stop.
NOSE_STOP_HOLD_SECONDS = 2
NOSE_STOP_TOLERANCE = 0.5
TIMING_TOLERANCE = 0.85
MIC_STANDBY_FLAG = 0x80
IDLE_ACTIVITY_FLAGS = 0x3A
MOCK_PROFILE_FLAG = 0x04
NOSE_READY_FLAG = 0x04
NOSE_DOWN_FLAG = 0x80
EXPECTED_STANDBY_SECONDS = 60
STANDBY_WAIT_SECONDS = EXPECTED_STANDBY_SECONDS + 3
HAPTIC_PULSE_MS = 100
HAPTIC_GAP_MS = 80
# The app polls at 20 ms (10 ms in acoustic phases) and publishes motor changes.
HAPTIC_START_TOLERANCE_MS = 60
HAPTIC_INTERVAL_TOLERANCE_MS = 40
IDLE, CALIBRATE, INHALE, HOLD, EXHALE, COMPLETE, REST = range(7)
GUIDE_THREE_ROUNDS = 3
GUIDE_COMPLETE_SECONDS = 3
GUIDE_FINITE_SUPPORTED = 0x80
GUIDE_FINITE_ACTIVE = 0x40
DIM_LEVEL, FULL_LEVEL = 0, 100
PHASE_NAMES = {IDLE: "待机", CALIBRATE: "校准", INHALE: "吸气", HOLD: "屏息",
               EXHALE: "呼气", COMPLETE: "完成", REST: "呼气后停顿"}
PRESETS = {
    "default": (0, "默认 4–2–6", ((INHALE, 4), (HOLD, 2), (EXHALE, 6))),
    "rectangle": (1, "矩形 4–6", ((INHALE, 4), (EXHALE, 6))),
    "box": (2, "箱式 4–4–4–4", ((INHALE, 4), (HOLD, 4), (EXHALE, 4), (REST, 4))),
}
GUIDE_TEST_PRESETS = (*PRESETS, "all")


class GuideCheckError(Exception):
    pass


@dataclass(frozen=True)
class State:
    at: float
    phase: int
    count: int
    remaining_ms: int
    flags: int
    brightness: int

    @property
    def motor(self):
        return bool(self.flags & 1)

    @property
    def recording(self):
        return bool(self.flags & 0x20)


def read_state(at, data):
    if len(data) != 17 or data[0] != 1:
        raise GuideCheckError("设备状态包版本或长度无效")
    if data[5] > FULL_LEVEL:
        raise GuideCheckError("设备回传的亮度超过 100%")
    return State(at, data[1], data[3], int.from_bytes(data[15:17], "little"), data[10], data[5])


def read_preset_report(data):
    if len(data) != 3 or data[0] != 1:
        raise GuideCheckError("引导节拍状态无效")
    _, mask, active = data
    if (not mask or (active != 255 and (active >= len(PRESETS) or not mask & (1 << active))) or
            (mask & GUIDE_FINITE_ACTIVE and (not mask & GUIDE_FINITE_SUPPORTED or active == 255))):
        raise GuideCheckError("运行节拍与支持列表不符")
    return mask, active


async def gatt(awaitable, label):
    try:
        return await asyncio.wait_for(awaitable, GATT_TIMEOUT)
    except TimeoutError as error:
        raise GuideCheckError(f"{label}超时") from error


class GuideLink:
    def __init__(self, client, service, *, observe_only=False):
        self.client = client
        self.state = service.get_characteristic(f"{UUID_STEM}0002")
        self.command = None if observe_only else service.get_characteristic(f"{UUID_STEM}0001")
        self.preset = service.get_characteristic(f"{UUID_STEM}000e")
        if self.state is None:
            raise GuideCheckError("设备缺少引导验收所需的 0002 状态特征")
        if not observe_only and self.command is None:
            raise GuideCheckError("设备缺少引导验收所需的 0001 控制特征")
        self.loop = asyncio.get_running_loop()
        self.queue = asyncio.Queue()

    def capture(self, _characteristic, data):
        self.loop.call_soon_threadsafe(self.queue.put_nowait, (monotonic(), bytes(data)))

    async def read_state(self):
        data = await gatt(self.client.read_gatt_char(self.state, use_cached=False), "读取设备状态")
        return read_state(monotonic(), data)

    async def read_preset(self):
        data = await gatt(self.client.read_gatt_char(self.preset, use_cached=False), "读取引导节拍")
        return read_preset_report(data)

    async def send(self, command):
        if self.command is None:
            raise GuideCheckError("只读引导验收不能发送控制命令")
        await gatt(self.client.write_gatt_char(self.command, command, response=True), "写入引导命令")

    async def next_state(self, deadline, label, since=0):
        while True:
            remaining = deadline - self.loop.time()
            if remaining <= 0:
                raise GuideCheckError(f"等待{label}通知超时")
            try:
                at, data = await asyncio.wait_for(self.queue.get(), remaining)
            except TimeoutError as error:
                raise GuideCheckError(f"等待{label}通知超时") from error
            if at >= since:
                return read_state(at, data)

    async def ensure_idle(self, required_presets, *, three_rounds=False):
        state = await self.read_state()
        # Check both the read and any notifications delivered during the preflight.
        if self.preset is None:
            if three_rounds:
                raise GuideCheckError("当前固件未报告支持三轮练习")
            if required_presets != 1:
                raise GuideCheckError("当前固件只支持默认 4–2–6，请升级后再验收其他节拍")
        else:
            mask, active = await self.read_preset()
            if mask & required_presets != required_presets:
                raise GuideCheckError("设备未报告支持所选节拍")
            if three_rounds and not mask & GUIDE_FINITE_SUPPORTED:
                raise GuideCheckError("当前固件未报告支持三轮练习")
            if active != 255:
                raise GuideCheckError("设备正在进行一轮引导")

        await asyncio.sleep(0)
        states = (state, *self.pending_states())
        for sample in states:
            if sample.phase != IDLE or sample.recording or sample.flags & 0x08:
                raise GuideCheckError("设备应处于待机且没有录音或提醒，验收才会开始")
        return max(states, key=lambda sample: sample.at)

    def pending_states(self):
        while not self.queue.empty():
            yield read_state(*self.queue.get_nowait())

    async def active_preset(self, preset_id, *, three_rounds=False):
        if self.preset is None:
            return preset_id == 0 and not three_rounds
        mask, active = await self.read_preset()
        return active == preset_id and bool(mask & GUIDE_FINITE_ACTIVE) == three_rounds

    async def start_state(self, since, timeout=None):
        deadline = self.loop.time() + (START_TIMEOUT if timeout is None else timeout)
        while True:
            state = await self.next_state(deadline, "校准", since)
            if state.phase != IDLE or state.recording:
                return state

    async def stop_state(self, since):
        deadline = self.loop.time() + START_TIMEOUT
        while True:
            state = await self.next_state(deadline, "停止后的待机", since)
            if state.phase == IDLE:
                return state


def check_state(state, phase, count, duration=None):
    label = PHASE_NAMES[phase]
    if state.phase != phase:
        actual = PHASE_NAMES.get(state.phase, str(state.phase))
        raise GuideCheckError(f"阶段顺序异常，预期{label}，实际{actual}")
    if state.recording:
        raise GuideCheckError(f"{label}时设备开始了录音")
    if state.count != count:
        raise GuideCheckError(f"{label}回传状态异常，预期第 {count} 口，实际第 {state.count} 口")
    if duration is not None and state.remaining_ms > duration * 1000:
        raise GuideCheckError(f"{label}回传的剩余时长超出设定时长")


def check_brightness(state, duration=None, held_level=None):
    expected = held_level
    if state.phase in (INHALE, EXHALE) and duration is not None:
        # Firmware computes both fields from the same device tick and rounds down to an integer percentage.
        total_ms = duration * 1000
        remaining_ms = state.remaining_ms
        start_level, end_level = (DIM_LEVEL, FULL_LEVEL) if state.phase == INHALE else (FULL_LEVEL, DIM_LEVEL)
        expected = (start_level * remaining_ms + end_level * (total_ms - remaining_ms)) // total_ms
    elif state.phase == HOLD:
        expected = FULL_LEVEL
    elif state.phase == REST:
        expected = DIM_LEVEL
    if expected is not None and state.brightness != expected:
        raise GuideCheckError(f"{PHASE_NAMES[state.phase]}亮度指令为 {state.brightness}%，预期 {expected}%")


def check_haptic_interval(label, name, observed, minimum_possible, maximum_possible, expected):
    shortest = expected - HAPTIC_INTERVAL_TOLERANCE_MS
    longest = expected + HAPTIC_INTERVAL_TOLERANCE_MS
    if shortest <= observed <= longest:
        return
    if minimum_possible > longest or maximum_possible < shortest:
        raise GuideCheckError(f"{label}马达{name}不符，预期 {expected} ms，允差 ±{HAPTIC_INTERVAL_TOLERANCE_MS} ms")
    raise GuideCheckError(f"{label}缺少可确认马达{name}的边沿通知")


def check_phase_haptic_timing(samples, duration):
    label = PHASE_NAMES[samples[0].phase]
    total_ms = duration * 1000
    runs = []
    for state in samples:
        elapsed = total_ms - state.remaining_ms
        if runs and elapsed < runs[-1][2]:
            raise GuideCheckError(f"{label}回传的剩余时长增加，引导可能已经重启")
        if runs and state.motor == runs[-1][0]:
            runs[-1] = (state.motor, runs[-1][1], elapsed)
        else:
            runs.append((state.motor, elapsed, elapsed))

    first_pulse = True
    for index, (motor, rise, last_on) in enumerate(runs):
        if not motor:
            continue
        previous_off = runs[index - 1][2] if index else 0
        if first_pulse and rise > HAPTIC_START_TOLERANCE_MS:
            latest_possible_on = HAPTIC_START_TOLERANCE_MS + HAPTIC_PULSE_MS + HAPTIC_INTERVAL_TOLERANCE_MS
            if previous_off > HAPTIC_START_TOLERANCE_MS or rise > latest_possible_on:
                raise GuideCheckError(f"{label}首次马达指令未在阶段开始后 {HAPTIC_START_TOLERANCE_MS} ms 内开启")
            raise GuideCheckError(f"{label}缺少可确认首次开启时刻的马达边沿通知")
        first_pulse = False
        if index + 1 == len(runs):
            raise GuideCheckError(f"{label}缺少马达关闭沿通知")
        _, fall, last_off = runs[index + 1]
        # Consecutive samples with the same state bound the interval even if an edge notification was lost.
        check_haptic_interval(label, "脉冲时长", fall - rise, last_on - rise, fall - previous_off, HAPTIC_PULSE_MS)
        if index + 2 < len(runs):
            _, next_rise, _ = runs[index + 2]
            check_haptic_interval(label, "脉冲间隔", next_rise - fall, last_off - fall, next_rise - last_on, HAPTIC_GAP_MS)


async def verify_phase(link, first, phase, duration, count, expected_pulses, held_level=None):
    check_state(first, phase, count, duration)
    label = PHASE_NAMES[phase]
    total_ms = duration * 1000
    if first.remaining_ms < total_ms - TIMING_TOLERANCE * 1000:
        raise GuideCheckError(f"缺少{label}开始时的通知")
    deadline = link.loop.time() + duration + TIMING_TOLERANCE
    state = first
    motor = False
    remaining_ms = first.remaining_ms
    pulses = 0
    middle_sample = late_sample = False
    samples = []
    while True:
        check_state(state, phase, count, duration)
        check_brightness(state, duration, held_level)
        if state.remaining_ms > remaining_ms:
            raise GuideCheckError(f"{label}回传的剩余时长增加，引导可能已经重启")
        remaining_ms = state.remaining_ms
        # Require evidence from the middle half and, for ramps, the final quarter of the actual phase.
        middle_sample |= total_ms <= 4 * remaining_ms <= 3 * total_ms
        late_sample |= 4 * remaining_ms < total_ms
        pulses += state.motor and not motor
        motor = state.motor
        samples.append(state)
        state = await link.next_state(deadline, f"{label}结束")
        if state.phase != phase:
            break
    measured = state.at - first.at
    if abs(measured - duration) > TIMING_TOLERANCE:
        raise GuideCheckError(f"{label}通知间隔 {measured:.2f} 秒，预期 {duration:g} 秒")
    if pulses > expected_pulses:
        raise GuideCheckError(f"{label}阶段收到多余的马达脉冲，预期 {expected_pulses} 个，收到 {pulses} 个开启沿")
    if pulses < expected_pulses or motor:
        raise GuideCheckError(f"{label}阶段缺少马达脉冲的完整边沿通知，预期 {expected_pulses} 次，收到 {pulses} 个开启沿")
    if expected_pulses:
        check_phase_haptic_timing(samples, duration)
    if not middle_sample:
        raise GuideCheckError(f"{label}缺少中段亮度采样")
    if phase in (INHALE, EXHALE) and not late_sample:
        raise GuideCheckError(f"{label}缺少末段亮度采样")
    return state, abs(measured - duration)


async def verify_pulses(link, state, phase, count, expected, *, duration=None, held_level=None):
    deadline = link.loop.time() + START_TIMEOUT
    motor = state.motor
    pulses = int(motor)
    check_state(state, phase, count, duration)
    check_brightness(state, duration, held_level)
    samples = [state]
    while pulses < expected or motor:
        state = await link.next_state(deadline, f"{PHASE_NAMES[phase]}马达脉冲")
        check_state(state, phase, count, duration)
        check_brightness(state, duration, held_level)
        pulses += state.motor and not motor
        motor = state.motor
        samples.append(state)
    for state in link.pending_states():
        check_state(state, phase, count, duration)
        check_brightness(state, duration, held_level)
        if state.motor:
            raise GuideCheckError(f"{PHASE_NAMES[phase]}收到多余的马达脉冲")
    if duration is not None:
        check_phase_haptic_timing(samples, duration)


def matches_start_time(state, issued, pattern):
    elapsed = state.at - issued
    cycle_duration = sum(duration for _, duration in pattern)
    offset = 0
    for phase, duration in ((CALIBRATE, 2), *pattern):
        if phase == state.phase:
            cycles = state.count - (phase == REST)
            if cycles < 0 or (phase == CALIBRATE and cycles) or state.remaining_ms > duration * 1000:
                return False
            expected = offset + cycles * cycle_duration + duration - state.remaining_ms / 1000
            return abs(elapsed - expected) <= TIMING_TOLERANCE
        offset += duration
    return False


async def stop_if_owned(link, preset_id, issued, pattern, started, minimum_count, *, three_rounds=False):
    try:
        state = await link.read_state()
        if state.phase == IDLE or (three_rounds and state.phase == COMPLETE):
            return
        continuous_run = started and state.phase != CALIBRATE and state.count >= minimum_count
        if (not state.recording and await link.active_preset(preset_id, three_rounds=three_rounds)
                and (continuous_run or matches_start_time(state, issued, pattern))):
            await link.send(bytes((1, 3)))
            return
        print("无法确认当前引导由验收启动，未发送停止命令。", file=sys.stderr, flush=True)
    except Exception as error:
        print(f"未能发送验收引导的停止命令。{error}", file=sys.stderr, flush=True)


async def verify_completion(link, state, pulses):
    check_state(state, COMPLETE, GUIDE_THREE_ROUNDS, GUIDE_COMPLETE_SECONDS)
    _, active = await link.read_preset()
    if active != 255:
        raise GuideCheckError("完成阶段仍报告引导节拍在运行")
    idle, error = await verify_phase(link, state, COMPLETE, GUIDE_COMPLETE_SECONDS, GUIDE_THREE_ROUNDS, pulses,
                                     held_level=DIM_LEVEL)
    check_state(idle, IDLE, GUIDE_THREE_ROUNDS, 0)
    check_brightness(idle, held_level=DIM_LEVEL)
    if idle.motor:
        raise GuideCheckError("三轮练习回到待机时重复开启了马达")
    _, active = await link.read_preset()
    if active != 255:
        raise GuideCheckError("三轮练习回到待机后仍报告引导节拍在运行")
    return error


async def verify_one(link, preset_id, name, pattern, cycles, required_presets, *, three_rounds=False):
    idle = await link.ensure_idle(required_presets, three_rounds=three_rounds)
    started = False
    ended = False
    minimum_count = 0
    issued = monotonic()
    try:
        if three_rounds:
            await link.send(bytes((1, 21, preset_id)))
        else:
            await link.send(bytes((1, 16, preset_id)) if preset_id else bytes((1, 2)))
        state = await link.start_state(issued)
        started = state.phase == CALIBRATE and not state.recording and matches_start_time(state, issued, pattern)
        # A feed animation can change between the preflight read and the start command.
        calibration_level = state.brightness if idle.flags & 0x10 else idle.brightness
        state, max_error = await verify_phase(link, state, CALIBRATE, 2, 0, 0, calibration_level)
        if not await link.active_preset(preset_id, three_rounds=three_rounds):
            if three_rounds:
                raise GuideCheckError("设备没有回传选定节拍的三轮练习状态")
            raise GuideCheckError("设备没有回传选定的引导节拍")
        # Exhale completion and the next phase are published from the same device tick.
        no_rest = pattern[-1][0] == EXHALE
        for cycle in range(cycles):
            for phase, duration in pattern:
                count = cycle + (phase == REST)
                pulses = 2 if phase == INHALE and cycle and no_rest else 1
                state, error = await verify_phase(link, state, phase, duration, count, pulses)
                minimum_count = count
                max_error = max(max_error, error)

        if three_rounds:
            error = await verify_completion(link, state, int(no_rest))
            ended = True
            print(f"三轮练习验收  {name}，完成阶段 3 秒后由设备自动回到待机，阶段通知最大时间偏差 "
                  f"{max(max_error, error):.2f} 秒，已核对亮度和阶段马达指令。", flush=True)
            return

        await verify_pulses(link, state, INHALE, cycles, 2 if no_rest else 1, duration=pattern[0][1])
        stop_issued = monotonic()
        await link.send(bytes((1, 3)))
        ended = True
        state = await link.stop_state(stop_issued)
        await verify_pulses(link, state, IDLE, cycles, 2, held_level=0)
        print(f"引导验收  {name}，{cycles} 口，阶段通知最大时间偏差 {max_error:.2f} 秒，已核对阶段马达指令时序和停止提示次数。",
              flush=True)
        print("阶段亮度与停止后的待机亮度指令符合预期。灯环出光和马达震动由实物确认。", flush=True)
    finally:
        if not ended and link.client.is_connected:
            await stop_if_owned(link, preset_id, issued, pattern, started, minimum_count, three_rounds=three_rounds)


async def verify_guide(client, service, preset_name, cycles, *, three_rounds=False):
    if preset_name not in GUIDE_TEST_PRESETS or type(cycles) is not int or not 1 <= cycles <= 10:
        raise GuideCheckError("请选择有效的节拍和 1–10 口验收次数")
    if three_rounds and cycles != GUIDE_THREE_ROUNDS:
        raise GuideCheckError("三轮练习必须验收 3 口")
    link = GuideLink(client, service)
    await gatt(client.start_notify(link.state, link.capture), "订阅引导状态")
    check_failed = False
    try:
        presets = PRESETS.values() if preset_name == "all" else (PRESETS[preset_name],)
        required_presets = sum(1 << preset for preset, _, _ in presets)
        for preset, name, pattern in presets:
            await verify_one(link, preset, name, pattern, cycles, required_presets, three_rounds=three_rounds)
    except BaseException:
        check_failed = True
        raise
    finally:
        if client.is_connected:
            try:
                await gatt(client.stop_notify(link.state), "取消订阅引导状态")
            except Exception as error:
                if not check_failed:
                    raise
                print(f"未能取消订阅引导状态。{error}", file=sys.stderr, flush=True)


@dataclass(frozen=True)
class NoseSample:
    at: float
    presses: int
    down: bool


def read_nose_sample(at, data):
    if len(data) != 16 or data[0] != 1 or not data[1] & NOSE_READY_FLAG:
        raise GuideCheckError("0004 未回传就绪的 GPIO2 鼻键诊断")
    return NoseSample(at, int.from_bytes(data[12:14], "little"), bool(data[1] & NOSE_DOWN_FLAG))


async def read_nose(link, characteristic):
    data = await gatt(link.client.read_gatt_char(characteristic, use_cached=False), "读取鼻键诊断")
    return read_nose_sample(monotonic(), data)


def nose_press_count(sample, baseline):
    return (sample.presses - baseline.presses) & 0xFFFF


async def wait_for_nose_press(link, samples, before, timeout):
    deadline = link.loop.time() + timeout
    while True:
        try:
            at, data = await asyncio.wait_for(samples.get(), max(0, deadline - link.loop.time()))
        except asyncio.TimeoutError as error:
            raise GuideCheckError("等待第二次 GPIO2 鼻键按压超时") from error
        if at < before.at:
            continue
        current = read_nose_sample(at, data)
        presses = nose_press_count(current, before)
        if presses > 1:
            raise GuideCheckError("停止引导时应只按一次鼻键")
        if presses == 1:
            return before, current
        before = current


async def verify_nose_guide(client, service, *, report):
    link = GuideLink(client, service, observe_only=True)
    diagnostic = service.get_characteristic(f"{UUID_STEM}0004")
    if diagnostic is None:
        raise GuideCheckError("固件缺少 0004 鼻键诊断特征")

    nose_samples = asyncio.Queue()

    def capture_nose(_characteristic, data):
        link.loop.call_soon_threadsafe(nose_samples.put_nowait, (monotonic(), bytes(data)))

    subscribed = []
    awaiting_user = finished = False
    preset_id, name, pattern = PRESETS["default"]
    try:
        await gatt(client.start_notify(link.state, link.capture), "订阅引导状态")
        subscribed.append(link.state)
        idle = await link.ensure_idle(1)
        check_quiet_idle(idle)
        if idle.flags & MOCK_PROFILE_FLAG:
            raise GuideCheckError("当前设备使用模拟外设，无法验收实际鼻键")
        baseline = await read_nose(link, diagnostic)
        if baseline.down:
            raise GuideCheckError("开始前请松开鼻键")
        ready_at = monotonic()
        awaiting_user = True
        report(f"请在 {NOSE_ACTION_TIMEOUT} 秒内短按鼻键并松开。校准后连续运行 {NOSE_GUIDE_CYCLES} 口，等提示再提前结束。")
        state = await link.start_state(ready_at, NOSE_ACTION_TIMEOUT)
        state, max_error = await verify_phase(link, state, CALIBRATE, 2, 0, 0, idle.brightness)
        # The firmware counts 90 seconds from the first inhale, excluding calibration.
        first_inhale = state.at - (pattern[0][1] - state.remaining_ms / 1000)
        auto_end = first_inhale + NOSE_GUIDE_SECONDS
        if not await link.active_preset(preset_id):
            raise GuideCheckError("鼻键没有启动默认 4–2–6 引导")
        if nose_press_count(await read_nose(link, diagnostic), baseline) != 1:
            raise GuideCheckError("开始引导时未观察到恰好一次 GPIO2 鼻键按压")

        for cycle in range(NOSE_GUIDE_CYCLES):
            for phase, duration in pattern:
                pulses = 2 if phase == INHALE and cycle else 1
                state, error = await verify_phase(link, state, phase, duration, cycle, pulses)
                max_error = max(max_error, error)
        await verify_pulses(link, state, INHALE, NOSE_GUIDE_CYCLES, 2, duration=pattern[0][1])

        timing = service.get_characteristic(f"{UUID_STEM}001a")
        if timing is not None:
            clock = await gatt(client.read_gatt_char(timing, use_cached=False), "读取鼻键倒计时")
            if (len(clock) != 8 or clock[:6] != bytes((1, 1, 4, 2, 6, 0))
                    or not 0 < int.from_bytes(clock[6:], "little") <= NOSE_GUIDE_SECONDS):
                raise GuideCheckError("001A 未报告鼻键启动的默认 4–2–6 倒计时")
        await gatt(client.start_notify(diagnostic, capture_nose), "订阅鼻键诊断")
        subscribed.append(diagnostic)
        before_stop = await read_nose(link, diagnostic)
        if before_stop.down or nose_press_count(before_stop, baseline) != 1:
            raise GuideCheckError("引导期间应松开鼻键并且没有新的按压")
        stop_at = monotonic()
        timeout = min(NOSE_ACTION_TIMEOUT, int(auto_end - stop_at - NOSE_STOP_HOLD_SECONDS - TIMING_TOLERANCE))
        if timeout <= 0:
            raise GuideCheckError("距 90 秒自动结束时间不足，无法确认人工提前退出")
        report(f"已进入第 {NOSE_GUIDE_CYCLES + 1} 口。请在 {timeout} 秒内长按鼻键 {NOSE_STOP_HOLD_SECONDS} 秒并松开，结束引导。")
        before_press, after_press = await wait_for_nose_press(link, nose_samples, before_stop, timeout)
        idle = await link.stop_state(stop_at)
        if idle.at >= auto_end - TIMING_TOLERANCE:
            raise GuideCheckError("接近 90 秒自动结束时间，无法确认人工提前退出")
        # The button press occurred between the two diagnostics packets.
        earliest_stop = idle.at - after_press.at
        latest_stop = idle.at - before_press.at
        if latest_stop < NOSE_STOP_HOLD_SECONDS - NOSE_STOP_TOLERANCE:
            raise GuideCheckError("鼻键按压后过早回到待机，未观察到约 2 秒长按")
        if earliest_stop > NOSE_STOP_HOLD_SECONDS + NOSE_STOP_TOLERANCE:
            raise GuideCheckError("鼻键按压后回到待机过晚，未观察到约 2 秒长按")
        if latest_stop > NOSE_STOP_HOLD_SECONDS + NOSE_STOP_TOLERANCE:
            raise GuideCheckError("鼻键与待机通知的时间分辨率不足，无法确认约 2 秒长按结束")
        if idle.count < NOSE_GUIDE_CYCLES:
            raise GuideCheckError(f"停止时累计呼吸口数少于 {NOSE_GUIDE_CYCLES} 口")
        await verify_pulses(link, idle, IDLE, idle.count, 2, held_level=0)
        if nose_press_count(await read_nose(link, diagnostic), baseline) != 2:
            raise GuideCheckError("验收应只观察到启动和停止两次鼻键按压")
        finished = True
        report(f"实物鼻键验收通过。{name} 连续运行至少 {NOSE_GUIDE_CYCLES} 口，鼻键与待机通知符合长按 2 秒提前结束的要求。"
               f"阶段通知最大时间偏差 {max_error:.2f} 秒，已核对亮度和马达指令。")
    finally:
        if awaiting_user and not finished:
            report("如设备仍在引导，请长按鼻键 2 秒结束。")
        if client.is_connected:
            for characteristic in reversed(subscribed):
                try:
                    await gatt(client.stop_notify(characteristic), "取消订阅鼻键引导验收")
                except Exception as error:
                    print(f"未能取消订阅鼻键引导验收。{error}", file=sys.stderr, flush=True)


def check_quiet_idle(state):
    if state.phase != IDLE or state.flags & IDLE_ACTIVITY_FLAGS:
        raise GuideCheckError("设备处于呼吸、录音或其他交互中，请结束操作后再验收待机。")


async def wait_for_standby(link, state, *, stopped=False):
    started = state.at
    deadline = link.loop.time() + STANDBY_WAIT_SECONDS
    while True:
        check_quiet_idle(state)
        if state.flags & MIC_STANDBY_FLAG:
            elapsed = state.at - started
            if stopped and elapsed < EXPECTED_STANDBY_SECONDS - TIMING_TOLERANCE:
                raise GuideCheckError(f"停止引导后 {elapsed:.2f} 秒就进入待机，早于预期的 {EXPECTED_STANDBY_SECONDS} 秒。")
            if elapsed > STANDBY_WAIT_SECONDS:
                raise GuideCheckError(f"等待麦克风待机超时，耗时 {elapsed:.2f} 秒。")
            return state
        state = await link.next_state(deadline, "麦克风待机")


async def microphone_samples(link, characteristic):
    raw = await gatt(link.client.read_gatt_char(characteristic, use_cached=False), "读取麦克风采样计数")
    if len(raw) != 16 or raw[0] != 1 or not raw[1] & 1:
        raise GuideCheckError("麦克风诊断尚未就绪，或 0004 数据格式无效。")
    return int.from_bytes(raw[2:6], "little")


async def wait_for_sleep_sample(link, after):
    deadline = link.loop.time() + 5
    while True:
        state = await link.next_state(deadline, "稳定待机采样")
        check_quiet_idle(state)
        if not state.flags & MIC_STANDBY_FLAG:
            raise GuideCheckError("麦克风在待机采样期间自行唤醒。")
        if state.at >= after:
            return


async def check_sleep_samples(link, characteristic, state):
    # Allow the cache to settle, then wait two seconds from the completion of the first read.
    await wait_for_sleep_sample(link, state.at + 0.5)
    initial = await microphone_samples(link, characteristic)
    await wait_for_sleep_sample(link, monotonic() + 2.0)
    if await microphone_samples(link, characteristic) != initial:
        raise GuideCheckError("麦克风回传待机，但采样计数仍在递增。")


async def verify_standby(client, service, *, report):
    link = GuideLink(client, service)
    diagnostic = service.get_characteristic(f"{UUID_STEM}0004")
    if diagnostic is None:
        raise GuideCheckError("固件缺少 0004 麦克风诊断特征。")
    await gatt(client.start_notify(link.state, link.capture), "订阅待机状态")
    issued = None
    started = stopped = False
    minimum_count = 0
    pattern = PRESETS["default"][2]
    try:
        initial = await link.ensure_idle(1)
        check_quiet_idle(initial)
        report("保持玩具空闲，等待麦克风进入待机。")
        await wait_for_standby(link, initial)
        before = await microphone_samples(link, diagnostic)

        issued = monotonic()
        await link.send(bytes((1, 2)))
        state = await link.start_state(issued)
        started = state.phase == CALIBRATE and not state.recording and matches_start_time(state, issued, pattern)
        if not started or not await link.active_preset(0):
            raise GuideCheckError("未确认本次命令启动了默认呼吸引导。")
        wake_deadline = link.loop.time() + START_TIMEOUT
        while state.flags & MIC_STANDBY_FLAG:
            if state.phase == IDLE or state.recording:
                raise GuideCheckError("设备未保持本次呼吸引导。")
            state = await link.next_state(wake_deadline, "引导唤醒麦克风")

        report(f"已从待机唤醒，等待引导超过 {EXPECTED_STANDBY_SECONDS} 秒再核对采样计数。")
        active_deadline = link.loop.time() + STANDBY_WAIT_SECONDS + GATT_TIMEOUT
        next_sample_at = issued + EXPECTED_STANDBY_SECONDS + TIMING_TOLERANCE
        active_samples = None
        while True:
            if state.phase == IDLE or state.recording or not matches_start_time(state, issued, pattern):
                raise GuideCheckError("设备未保持本次呼吸引导。")
            if state.flags & MIC_STANDBY_FLAG:
                raise GuideCheckError("呼吸引导仍在运行时，麦克风提前进入待机。")
            minimum_count = state.count
            if state.at >= next_sample_at:
                if active_samples is not None:
                    break
                active_samples = await microphone_samples(link, diagnostic)
                next_sample_at = monotonic() + 1
            state = await link.next_state(active_deadline, "持续呼吸引导")
        final_samples = await microphone_samples(link, diagnostic)
        if final_samples == before or final_samples == active_samples:
            raise GuideCheckError("引导末段没有观察到麦克风采样继续增加。")

        stop_at = monotonic()
        await link.send(bytes((1, 3)))
        idle = await link.stop_state(stop_at)
        stopped = True
        report(f"已停止引导，核对约 {EXPECTED_STANDBY_SECONDS} 秒后的待机和采样暂停。")
        asleep = await wait_for_standby(link, idle, stopped=True)
        await check_sleep_samples(link, diagnostic, asleep)
        report(f"待机验收通过。停止后 {asleep.at - idle.at:.2f} 秒进入麦克风待机，采样计数保持稳定。")
    finally:
        if issued is not None and not stopped and client.is_connected:
            await stop_if_owned(link, 0, issued, pattern, started, minimum_count)
        if client.is_connected:
            try:
                await gatt(client.stop_notify(link.state), "取消订阅待机状态")
            except Exception as error:
                print(f"未能取消订阅待机状态。{error}", file=sys.stderr, flush=True)
