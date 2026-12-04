"""Passively verify the default board wiring from BLE notifications."""

import asyncio
import struct
from dataclasses import dataclass
from time import monotonic


IDLE, CALIBRATION, EXHALE = 0, 1, 4
STATE, BREATH, HARDWARE, PERIPHERALS = 2, 3, 4, 8
PRESSURE_UNAVAILABLE = -32768
GATT_TIMEOUT = 8
HUMAN_TIMEOUT = 20
READY_INPUTS = 0x0d
MOCK_PROFILE = 0x04
BUSY_FLAGS = 0x38
NOSE_DOWN = 0x80
NOSE_RAW = 0x40
AIRFLOW_ACTIVE = 0x20
AIRFLOW_RAW = 0x10
RAW_INPUT_LEVELS = NOSE_RAW | AIRFLOW_RAW


class InputCheckError(Exception):
    pass


@dataclass(frozen=True)
class State:
    phase: int
    count: int
    flags: int


@dataclass(frozen=True)
class Hardware:
    flags: int
    samples: int
    nonzero: int
    peak: int
    presses: int
    airflow_edges: int


@dataclass(frozen=True)
class Breath:
    count: int
    valid: bool
    peak_pa: int
    sequence: int


def change(current, previous, bits):
    return (current - previous) % (1 << bits)


def packet_size(data, label, *sizes):
    if len(data) not in sizes or data[0] != 1:
        raise InputCheckError(f"{label}的数据格式无效")


def parse_state(data):
    packet_size(data, "设备状态", 17)
    return State(data[1], data[3], data[10])


def parse_hardware(data):
    packet_size(data, "硬件诊断", 16)
    return Hardware(*struct.unpack_from("<BIIHHH", data, 1))


def parse_breath(data):
    if not data:
        return None
    packet_size(data, "呼吸结果", 9)
    count, valid, peak, _, _, sequence = struct.unpack_from("<BBhBBH", data, 1)
    if valid not in (0, 1):
        raise InputCheckError("呼吸结果的有效标志不正确")
    return Breath(count, bool(valid), peak, sequence)


class InputObserver:
    def __init__(self, client, service, uuid_stem):
        self.client = client
        self.loop = asyncio.get_running_loop()
        self.events = asyncio.Queue()
        self.channels = {channel: service.get_characteristic(f"{uuid_stem}{channel:04x}")
                         for channel in (STATE, HARDWARE, BREATH, PERIPHERALS)}
        if any(self.channels[channel] is None for channel in (STATE, HARDWARE, BREATH)):
            raise InputCheckError("固件缺少 0002 状态、0003 呼吸或 0004 硬件诊断特征")
        self.subscribed = []
        self.before_actions = 0
        self.state = self.hardware = self.breath = None
        self.breath_reports = {}
        self.calibration_seen = False
        self.blow_edges = None
        self.blow_seen = False
        self.peak = 0

    def callback(self, channel):
        def received(_characteristic, data):
            self.loop.call_soon_threadsafe(self.events.put_nowait, (monotonic(), channel, bytes(data)))
        return received

    async def call(self, operation, label):
        try:
            return await asyncio.wait_for(operation, GATT_TIMEOUT)
        except TimeoutError as error:
            raise InputCheckError(f"{label}超时") from error

    async def read(self, channel):
        return await self.call(self.client.read_gatt_char(self.channels[channel], use_cached=False), "读取 BLE 诊断")

    async def initialize(self):
        for channel in (STATE, HARDWARE, BREATH):
            characteristic = self.channels[channel]
            await self.call(self.client.start_notify(characteristic, self.callback(channel)), "订阅 BLE 诊断")
            self.subscribed.append(characteristic)

        if self.channels[PERIPHERALS] is not None:
            data = await self.read(PERIPHERALS)
            packet_size(data, "可选外设", 5, 7, 9)
            if data[1] & 0x20:
                raise InputCheckError("此测试用于 GPIO9 默认接线，当前固件同时配置了 SDP31")
        self.state = parse_state(await self.read(STATE))
        self.hardware = parse_hardware(await self.read(HARDWARE))
        self.breath = parse_breath(await self.read(BREATH))
        self.validate_inputs()
        if self.state.phase != IDLE or self.hardware.flags & (NOSE_DOWN | AIRFLOW_ACTIVE):
            raise InputCheckError("开始前需让设备回到待机，松开鼻键并保持气流传感器静止")

    def validate_inputs(self):
        if self.state.flags & MOCK_PROFILE:
            raise InputCheckError("当前设备使用模拟外设，无法验收实际接线")
        if self.state.flags & BUSY_FLAGS:
            raise InputCheckError("设备正在录音、提醒或等待投喂")
        if self.hardware.flags & READY_INPUTS != READY_INPUTS:
            raise InputCheckError("GPIO13 鼻键、GPIO9 气流和麦克风必须均已初始化")

    def observe(self, channel, data):
        if channel == STATE:
            self.state = parse_state(data)
            self.calibration_seen |= self.state.phase == CALIBRATION
        elif channel == HARDWARE:
            self.hardware = parse_hardware(data)
            self.peak = max(self.peak, self.hardware.peak)
            if (self.blow_edges is not None and self.state.phase == EXHALE and self.state.count == 1
                    and self.hardware.flags & AIRFLOW_ACTIVE
                    and change(self.hardware.airflow_edges, self.blow_edges, 16)):
                self.blow_seen = True
        else:
            self.breath = parse_breath(data)
            if self.breath is not None:
                self.breath_reports[self.breath.count] = self.breath
        self.validate_inputs()

    async def until(self, predicate, timeout, label):
        deadline = monotonic() + timeout
        while not predicate():
            remaining = deadline - monotonic()
            if remaining <= 0:
                raise InputCheckError(f"未在规定时间内观察到{label}")
            try:
                at, channel, data = await asyncio.wait_for(self.events.get(), remaining)
            except TimeoutError as error:
                raise InputCheckError(f"未在规定时间内观察到{label}") from error
            if at >= self.before_actions:
                self.observe(channel, data)

    async def close(self):
        if not self.client.is_connected:
            return
        for characteristic in reversed(self.subscribed):
            try:
                await self.call(self.client.stop_notify(characteristic), "取消订阅 BLE 诊断")
            except Exception:
                # A failed unsubscribe must not mask the result. The caller disconnects next.
                continue


async def verify_inputs(client, service, uuid_stem, *, report):
    observer = InputObserver(client, service, uuid_stem)
    try:
        await observer.initialize()
        baseline = observer.hardware
        prior_breath = observer.breath
        observer.before_actions = monotonic()
        report("按一下鼻键并松开，保持气流传感器静止。请在 20 秒内操作。")
        await observer.until(lambda: observer.calibration_seen and change(observer.hardware.presses, baseline.presses, 16),
                             HUMAN_TIMEOUT, "GPIO13 按下计数增加并进入校准")
        if change(observer.hardware.presses, baseline.presses, 16) != 1:
            raise InputCheckError("第一次操作应只按一次鼻键")

        report("第一口作为静止对照。请在下一条提示前保持气流传感器静止。")
        await observer.until(lambda: 1 in observer.breath_reports, 18, "静止对照的第一口呼吸")
        quiet = observer.breath_reports[1]
        if quiet.valid or quiet.peak_pa != PRESSURE_UNAVAILABLE:
            raise InputCheckError("第一口应回报无有效气流、无压差读数")
        if prior_breath is not None and change(quiet.sequence, prior_breath.sequence, 16) != 1:
            raise InputCheckError("静止对照并非开始引导后的第一口新回报")

        await observer.until(lambda: observer.state.phase == EXHALE and observer.state.count == 1,
                             10, "第二口进入呼气")
        if observer.hardware.flags & AIRFLOW_ACTIVE:
            raise InputCheckError("吹气前 GPIO9 应已释放到静止电平")
        observer.blow_edges = observer.hardware.airflow_edges
        report("现在朝气流传感器持续吹气至少一秒，再停止吹气。")
        await observer.until(lambda: 2 in observer.breath_reports, 9, "吹气后的第二口呼吸回报")
        blown = observer.breath_reports[2]
        if change(blown.sequence, quiet.sequence, 16) != 1 or blown.peak_pa != PRESSURE_UNAVAILABLE:
            raise InputCheckError("第二口回报与本次 GPIO9 验收不符")
        if not observer.blow_seen or not blown.valid:
            raise InputCheckError("本口未同时观察到 GPIO9 有效电平跳变和一口有效吹气")

        report("再按一次鼻键并松开，结束引导。")
        await observer.until(lambda: observer.state.phase == IDLE and not observer.hardware.flags & (NOSE_DOWN | AIRFLOW_ACTIVE)
                             and change(observer.hardware.presses, baseline.presses, 16) >= 2
                             and change(observer.hardware.airflow_edges, observer.blow_edges, 16) >= 2,
                             HUMAN_TIMEOUT, "鼻键停止引导以及 GPIO9 恢复静止")
        if change(observer.hardware.presses, baseline.presses, 16) != 2:
            raise InputCheckError("测试期间应只收到启动和停止两次鼻键操作")
        samples = change(observer.hardware.samples, baseline.samples, 32)
        nonzero = change(observer.hardware.nonzero, baseline.nonzero, 32)
        if not 0 < nonzero <= samples:
            raise InputCheckError("未观察到 INMP441 非零采样增长，请核对 SD、WS、SCK 和 L/R 接线")
        idle_levels = baseline.flags & RAW_INPUT_LEVELS
        if idle_levels == (observer.hardware.flags & RAW_INPUT_LEVELS):
            nose = int(bool(idle_levels & NOSE_RAW))
            airflow = int(bool(idle_levels & AIRFLOW_RAW))
            report(f"起止静止电平一致。GPIO13={nose}，GPIO9={airflow}。")
        else:
            report("起止静止电平不一致，请保持鼻键松开和气流静止后重测极性。")
        report(f"接线验收通过。GPIO13 启停 2 次，GPIO9 静止无效且吹气有效，"
               f"INMP441 新增 {samples:,} 个样本，其中 {nonzero:,} 个非零，区间峰值 {observer.peak}。")
    except (InputCheckError, asyncio.CancelledError):
        if observer.state is not None and observer.state.phase != IDLE and observer.calibration_seen:
            report("如设备仍在引导，请在设备上单击鼻键结束。")
        raise
    finally:
        await observer.close()
