"""Verify emotion and guide continuity over a deliberate BLE disconnection."""

import asyncio
import struct
from dataclasses import dataclass
from time import monotonic

if __package__:
    from .check_s3_guide import (CALIBRATE, GATT_TIMEOUT, GUIDE_FINITE_ACTIVE, IDLE, INHALE, PRESETS, TIMING_TOLERANCE,
                                 UUID_STEM, GuideCheckError, read_preset_report)
else:
    from check_s3_guide import (CALIBRATE, GATT_TIMEOUT, GUIDE_FINITE_ACTIVE, IDLE, INHALE, PRESETS, TIMING_TOLERANCE,
                                UUID_STEM, GuideCheckError, read_preset_report)


CANTEEN_SERVICE = "40667d54-ec17-448b-978d-f51edbf17bca"
CANTEEN_WRITE = "ce083299-e653-4ce9-8fd9-64e957dc4cef"
DISCONNECT_SECONDS = 13
COLOR_TIMEOUT = 5
GUIDE_START_TIMEOUT = 4
POLL_SECONDS = 0.15
UNTINTED_HALO = 30
MOCK_FLAG = 0x04
SQUEEZE_FLAG = 0x02
IDLE_BUSY_FLAGS = 0x3b
AUDIO_BUSY_FLAGS = 0x86
GUIDE_MODE = 1
START_GUIDE = b"\x01\x02"
STOP_GUIDE = b"\x01\x03"
STATE_PACKET = struct.Struct("<BBBI7BhhH")
MOOD_PACKET = struct.Struct("<BBBhHBBB")
OBSERVATION_PACKET = struct.Struct("<BB8sIh")
AUDIO_PACKET = struct.Struct("<BBHIII")
PROFILE_COMMAND = struct.Struct("<BBBBhHBBB")
DEFAULT_PRESET, _, DEFAULT_STAGES = PRESETS["default"]
CYCLE_SECONDS = sum(duration for _, duration in DEFAULT_STAGES)
GUIDE_STAGES = ((CALIBRATE, 2), *DEFAULT_STAGES)
MOOD_NAMES = ("焦虑", "开心", "平静", "疲惫")
MOOD_COLORS = ((90, 123, 166), (232, 160, 176), (169, 203, 176), (155, 138, 196))
MOOD_LEVELS = ((-600, 700), (700, 600), (300, 250), (-400, 200))


class EmotionLinkCheckError(Exception):
    pass


@dataclass(frozen=True)
class GuideState:
    at: float
    phase: int
    mood: int
    count: int
    halo: int
    rgb: tuple[int, int, int]
    flags: int
    remaining_ms: int


@dataclass(frozen=True)
class Mood:
    emotion: int
    mode: int
    valence: int
    arousal: int
    rgb: tuple[int, int, int]


@dataclass(frozen=True)
class Observation:
    boot: bytes
    sequence: int
    preset: int | None


def packet_values(packet, data, label):
    if len(data) != packet.size or data[0] != 1:
        raise EmotionLinkCheckError(f"{label}的协议版本或长度无效")
    return packet.unpack(data)


def read_state(at, data):
    _, phase, mood, count, _, brightness, halo, red, green, blue, flags, _, _, remaining = packet_values(
        STATE_PACKET, data, "0010 设备状态",
    )
    if phase > 6 or mood >= len(MOOD_COLORS) or brightness > 100 or halo > 100:
        raise EmotionLinkCheckError("0010 的阶段、情绪或亮度超出范围")
    if flags & MOCK_FLAG:
        raise EmotionLinkCheckError("本次验收要求真实外设配置")
    return GuideState(at, phase, mood, count, halo, (red, green, blue), flags, remaining)


def read_mood(data):
    _, emotion, mode, valence, arousal, *rgb = packet_values(MOOD_PACKET, data, "000F 情绪参数")
    if emotion >= len(MOOD_COLORS) or mode > 3 or abs(valence) > 1000 or arousal > 1000:
        raise EmotionLinkCheckError("000F 的情绪参数超出范围")
    return Mood(emotion, mode, valence, arousal, tuple(rgb))


def read_observation(data):
    _, flags, boot, sequence, _ = packet_values(OBSERVATION_PACKET, data, "000A 呼吸观测")
    preset = (flags >> 3) & 3
    if (flags & ~0x1f or bool(flags & 1) != bool(sequence) or (not sequence and flags)
            or (preset >= len(PRESETS) if flags & 4 else preset != 0)):
        raise EmotionLinkCheckError("000A 的呼吸序号或节拍标志无效")
    return Observation(boot, sequence, preset if flags & 4 else None)


def ungripped_rgb(rgb):
    # Firmware's ungripped tint blends the reported target base color 25% toward white.
    return tuple((channel * 75 + 255 * 25) // 100 for channel in rgb)


def target_mood(baseline, state):
    for emotion in (1, 0, 2, 3):
        rgb = MOOD_COLORS[emotion]
        if emotion != baseline.emotion and ungripped_rgb(rgb) not in (ungripped_rgb(baseline.rgb), state.rgb):
            return Mood(emotion, GUIDE_MODE, *MOOD_LEVELS[emotion], rgb)
    raise EmotionLinkCheckError("未能选择与当前灯光明显不同的情绪色")


def require_characteristic(service, uuid, label):
    characteristic = service.get_characteristic(uuid)
    if characteristic is None:
        raise EmotionLinkCheckError(f"设备缺少{label}")
    return characteristic


class Link:
    def __init__(self, client, service, clock):
        self.client, self.clock = client, clock
        self.state_char = require_characteristic(service, UUID_STEM + "0010", " 0010 扩展状态")
        self.control = require_characteristic(service, UUID_STEM + "0001", " 0001 引导控制")
        self.preset_char = require_characteristic(service, UUID_STEM + "000e", " 000E 引导节拍")
        self.observation_char = require_characteristic(service, UUID_STEM + "000a", " 000A 呼吸观测")
        self.service = service

    async def bounded(self, operation, label, deadline=None):
        timeout = GATT_TIMEOUT if deadline is None else min(GATT_TIMEOUT, deadline - self.clock())
        if timeout <= 0:
            raise EmotionLinkCheckError(f"{label}超时")
        try:
            value = await asyncio.wait_for(operation(), timeout)
        except TimeoutError as error:
            raise EmotionLinkCheckError(f"{label}超时") from error
        if deadline is not None and self.clock() > deadline:
            raise EmotionLinkCheckError(f"{label}超时")
        return value

    async def read(self, characteristic, label, deadline=None):
        return await self.bounded(lambda: self.client.read_gatt_char(characteristic, use_cached=False), label, deadline)

    async def state(self, deadline=None):
        data = await self.read(self.state_char, "读取 0010 设备状态", deadline)
        return read_state(self.clock(), data)

    async def preset(self, deadline=None):
        data = await self.read(self.preset_char, "读取 000E 引导节拍", deadline)
        try:
            return read_preset_report(data)
        except GuideCheckError as error:
            raise EmotionLinkCheckError(str(error)) from error

    async def mood(self, deadline=None):
        characteristic = require_characteristic(self.service, UUID_STEM + "000f", " 000F 情绪参数")
        return read_mood(await self.read(characteristic, "读取 000F 情绪参数", deadline))

    async def observation(self, deadline=None):
        return read_observation(await self.read(self.observation_char, "读取 000A 呼吸观测", deadline))

    async def write(self, characteristic, data, label, deadline=None):
        await self.bounded(lambda: self.client.write_gatt_char(characteristic, data, response=True), label, deadline)

    async def send(self, data, label, deadline=None):
        await self.write(self.control, data, label, deadline)

    def emotion_control(self):
        service = self.client.services.get_service(CANTEEN_SERVICE)
        if service is None:
            raise EmotionLinkCheckError("设备缺少看山食堂文本服务")
        return require_characteristic(service, CANTEEN_WRITE, "看山食堂情绪指令特征")


@dataclass
class GuideRun:
    boot: bytes
    issued: float
    acknowledged: float

    def matches(self, state):
        if state.flags & 0x20:
            return False
        offset = 0
        for phase, duration in GUIDE_STAGES:
            if state.phase == phase:
                if state.remaining_ms > duration * 1000 or (phase == CALIBRATE and state.count):
                    return False
                elapsed = offset + state.count * CYCLE_SECONDS + duration - state.remaining_ms / 1000
                started = state.at - elapsed
                return self.issued - TIMING_TOLERANCE <= started <= self.acknowledged + TIMING_TOLERANCE
            offset += duration
        return False


def is_default_continuous(preset):
    mask, active = preset
    return active == DEFAULT_PRESET and not mask & GUIDE_FINITE_ACTIVE


async def pause_until(clock, sleep, deadline):
    remaining = deadline - clock()
    if remaining > 0:
        await sleep(min(POLL_SECONDS, remaining))


async def preflight(link, clock):
    deadline = clock() + GATT_TIMEOUT
    emotion_control = link.emotion_control()
    audio_char = require_characteristic(link.service, UUID_STEM + "0005", " 0005 录音状态")
    observation = await link.observation(deadline)
    mood = await link.mood(deadline)
    mask, active_preset = await link.preset(deadline)
    state = await link.state(deadline)
    _, audio_flags, *_ = packet_values(AUDIO_PACKET, await link.read(audio_char, "读取 0005 录音状态", deadline),
                                      "0005 录音状态")
    if not mask & (1 << DEFAULT_PRESET):
        raise EmotionLinkCheckError("设备未回传支持默认 4–2–6 节拍")
    if (state.phase != IDLE or active_preset != 255 or state.flags & IDLE_BUSY_FLAGS or audio_flags & AUDIO_BUSY_FLAGS
            or mood.mode != 0 or state.mood != mood.emotion):
        raise EmotionLinkCheckError("请让设备处于待机，并结束录音、捏握、提醒或投喂后重试")
    if state.halo != UNTINTED_HALO or state.rgb != ungripped_rgb(mood.rgb):
        raise EmotionLinkCheckError("设备灯光仍在变化，请松手并等到情绪色稳定后重试")
    return emotion_control, observation, target_mood(mood, state)


async def wait_for_guide(link, run, clock, sleep, deadline):
    while clock() < deadline:
        state = await link.state(deadline)
        active = await link.preset(deadline)
        if run.matches(state) and is_default_continuous(active) and state.phase == INHALE and state.count == 0:
            return
        if state.phase != IDLE and not run.matches(state):
            raise EmotionLinkCheckError("0010 阶段、口数或剩余时间与本次持续引导不符")
        await pause_until(clock, sleep, deadline)
    raise EmotionLinkCheckError("未收到本次默认 4–2–6 持续引导的吸气状态")


async def change_emotion(link, control, target, run, clock, sleep):
    started = clock()
    deadline = started + COLOR_TIMEOUT
    await link.write(control, f"EMOTION:{target.emotion}".encode("ascii"), "写入手选情绪", deadline)
    profile = PROFILE_COMMAND.pack(1, 17, target.emotion, target.mode, target.valence, target.arousal, *target.rgb)
    await link.send(profile, "同步手选情绪参数", deadline)
    while clock() < deadline:
        mood = await link.mood(deadline)
        state = await link.state(deadline)
        if not run.matches(state):
            raise EmotionLinkCheckError("更改情绪后，设备未继续本次持续引导")
        if state.flags & SQUEEZE_FLAG:
            raise EmotionLinkCheckError("验收期间检测到捏握。请松开设备后重试")
        if (mood == target and state.mood == target.emotion and state.halo == UNTINTED_HALO
                and state.rgb == ungripped_rgb(target.rgb)):
            elapsed = clock() - started
            if not is_default_continuous(await link.preset()):
                raise EmotionLinkCheckError("更改情绪后，设备节拍已改变")
            return state, elapsed
        await pause_until(clock, sleep, deadline)
    raise EmotionLinkCheckError("5 秒内未同时读到 000F 目标情绪和 0010 灯光颜色")


def get_address(client):
    address = getattr(client, "address", None)
    if not isinstance(address, str) or not address:
        raise EmotionLinkCheckError("无法确认蓝牙设备地址")
    return address.casefold()


async def stop_owned_guide(link, run, report, sleep):
    try:
        if (await link.observation()).boot != run.boot:
            report("设备已经重启，跳过停止引导。")
            return False
        state = await link.state()
        if state.phase == IDLE:
            return True
        if not run.matches(state) or not is_default_continuous(await link.preset()):
            report("无法确认当前引导由本次验收启动，跳过停止引导。")
            return False
        deadline = link.clock() + GUIDE_START_TIMEOUT
        await link.send(STOP_GUIDE, "停止本次验收引导", deadline)
        # The ATT acknowledgement only means the app command was queued.
        while link.clock() < deadline:
            if (await link.state(deadline)).phase == IDLE and (await link.preset(deadline))[1] == 255:
                report("设备已确认本次引导结束并回到待机。")
                return True
            await pause_until(link.clock, sleep, deadline)
        report("已发送停止指令，暂未确认设备回到待机。")
    except Exception as error:
        report(f"未能结束本次验收引导。{error}")
    return False


async def verify_emotion_link(client, service, *, reconnect, report, clock=monotonic, sleep=asyncio.sleep):
    """Check the board's electronic reports while leaving the selected mood in place."""
    address = get_address(client)
    link = Link(client, service, clock)
    emotion_control, initial, target = await preflight(link, clock)
    started = clock()
    start_deadline = started + GUIDE_START_TIMEOUT
    run = GuideRun(initial.boot, started, start_deadline)
    tried_reconnect = False
    try:
        await link.send(START_GUIDE, "启动默认持续引导", start_deadline)
        run.acknowledged = clock()
        await wait_for_guide(link, run, clock, sleep, start_deadline)
        before, color_elapsed = await change_emotion(link, emotion_control, target, run, clock, sleep)
        before_observation = await link.observation()
        if before_observation.boot != run.boot:
            raise EmotionLinkCheckError("断线前设备已重启")
        report(f"设备在 {color_elapsed:.2f} 秒内回传目标情绪「{MOOD_NAMES[target.emotion]}」和灯光颜色。")

        await link.bounded(client.disconnect, "断开原蓝牙连接")
        if client.is_connected:
            raise EmotionLinkCheckError("原蓝牙连接仍未断开")
        disconnected_at = clock()
        await sleep(DISCONNECT_SECONDS)
        offline = clock() - disconnected_at
        if client.is_connected or offline <= CYCLE_SECONDS:
            raise EmotionLinkCheckError("连续断线时间未超过一个完整 4–2–6 呼吸周期")

        tried_reconnect = True
        async with reconnect() as (resumed_client, resumed_service):
            if not resumed_client.is_connected or get_address(resumed_client) != address:
                raise EmotionLinkCheckError("重连设备的地址与原设备不符")
            resumed = Link(resumed_client, resumed_service, clock)
            try:
                observation = await resumed.observation()
                if observation.boot != run.boot:
                    raise EmotionLinkCheckError("重连后的启动标识已改变")
                state = await resumed.state()
                if not run.matches(state) or not is_default_continuous(await resumed.preset()):
                    raise EmotionLinkCheckError("重连后未确认同一次默认 4–2–6 引导仍在运行")
                if (observation.sequence <= before_observation.sequence or observation.preset != DEFAULT_PRESET
                        or state.count <= before.count):
                    raise EmotionLinkCheckError("重连后未观察到同一引导的新呼吸序号和 32 位口数")
                if await resumed.mood() != target or state.mood != target.emotion:
                    raise EmotionLinkCheckError("重连后设备未保留验收时的情绪及目标颜色")
                if state.flags & SQUEEZE_FLAG or state.halo != UNTINTED_HALO or state.rgb != ungripped_rgb(target.rgb):
                    raise EmotionLinkCheckError("重连后 0010 未回传验收时的灯光颜色。请松开设备后重试")
                report(f"情绪断线验收通过。断开 {offline:.2f} 秒，呼吸序号 {before_observation.sequence} → "
                       f"{observation.sequence}，本轮口数 {before.count} → {state.count}。"
                       f"设备保留「{MOOD_NAMES[target.emotion]}」。")
            finally:
                await stop_owned_guide(resumed, run, report, sleep)
    finally:
        if client.is_connected:
            await stop_owned_guide(link, run, report, sleep)
        elif not tried_reconnect:
            await recover_for_cleanup(reconnect, address, run, report, clock, sleep)


async def recover_for_cleanup(reconnect, address, run, report, clock, sleep):
    try:
        async with reconnect() as (client, service):
            if client.is_connected and get_address(client) == address:
                await stop_owned_guide(Link(client, service, clock), run, report, sleep)
            else:
                report("未重连到原设备，跳过停止引导。")
    except Exception as error:
        report(f"未能重连并结束本次验收引导。{error}")
