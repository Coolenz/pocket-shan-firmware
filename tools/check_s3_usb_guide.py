"""Verify USB PCM capture and deferred BLE breath history on the same board."""

import asyncio
import struct
from time import monotonic

if __package__:
    from .check_s3_archive import ARCHIVE_QUERY, OBSERVATION, observation_boot, parse_archive_page
    from .check_s3_emotion import (AUDIO_BUSY_FLAGS, AUDIO_PACKET, DEFAULT_PRESET, GATT_TIMEOUT, GUIDE_START_TIMEOUT,
                                   IDLE_BUSY_FLAGS,
                                   START_GUIDE, GuideRun, Link, is_default_continuous, packet_values, pause_until,
                                   require_characteristic, stop_owned_guide)
    from .check_s3_guide import EXHALE, IDLE, UUID_STEM
else:
    from check_s3_archive import ARCHIVE_QUERY, OBSERVATION, observation_boot, parse_archive_page
    from check_s3_emotion import (AUDIO_BUSY_FLAGS, AUDIO_PACKET, DEFAULT_PRESET, GATT_TIMEOUT, GUIDE_START_TIMEOUT,
                                  IDLE_BUSY_FLAGS,
                                  START_GUIDE, GuideRun, Link, is_default_continuous, packet_values, pause_until,
                                  require_characteristic, stop_owned_guide)
    from check_s3_guide import EXHALE, IDLE, UUID_STEM


USB_CAPTURE = 0x80
MIC_PACKET = struct.Struct("<BBBIII")
ARCHIVE_HEAD = 0xffffffff
PCM_BYTES = 480000 * 3


class UsbGuideCheckError(Exception):
    pass


async def verify_usb_guide(client, service, *, capture, report, clock=monotonic, sleep=asyncio.sleep):
    """Return a verified (rate, sample width, PCM) tuple without saving it."""
    link = Link(client, service, clock)
    status_char = require_characteristic(service, UUID_STEM + "0005", " 0005 录音状态")
    archive_char = require_characteristic(service, UUID_STEM + "0012", " 0012 板载呼吸记录")
    mic_char = require_characteristic(service, UUID_STEM + "000c", " 000C 麦克风采集故障")

    async def status(deadline=None):
        data = await link.read(status_char, "读取 0005 录音状态", deadline)
        return packet_values(AUDIO_PACKET, data, "0005 录音状态")[1]

    async def archive(after, deadline):
        await link.write(archive_char, ARCHIVE_QUERY.pack(1, after, 0), "查询 0012 板载呼吸记录", deadline)
        return parse_archive_page(await link.read(archive_char, "读取 0012 板载呼吸记录", deadline))

    async def mic():
        data = await link.read(mic_char, "读取 000C 麦克风采集故障")
        values = packet_values(MIC_PACKET, data, "000C 麦克风采集故障")
        if not values[1] & 1:
            raise UsbGuideCheckError("麦克风未就绪")
        return values[2], values[3:]

    async def observation(deadline=None):
        data = await link.read(link.observation_char, "读取 000A 呼吸观测", deadline)
        boot = observation_boot(data)
        _, flags, _, sequence, peak = OBSERVATION.unpack(data)
        return boot, sequence, peak, flags

    initial_boot, initial_sequence, _, _ = await observation()
    _, faults_before = await mic()
    await archive(ARCHIVE_HEAD, clock() + GATT_TIMEOUT)
    mask, active = await link.preset()
    state = await link.state()
    if not mask & (1 << DEFAULT_PRESET):
        raise UsbGuideCheckError("设备未报告支持默认 4–2–6 节拍")
    if active != 255 or state.phase != IDLE or state.flags & IDLE_BUSY_FLAGS or await status() & AUDIO_BUSY_FLAGS:
        raise UsbGuideCheckError("请先结束引导、录音、捏握、提醒或投喂，让设备回到待机")

    issued = clock()
    start_deadline = issued + GUIDE_START_TIMEOUT
    run = GuideRun(initial_boot, issued, start_deadline)
    job = None
    try:
        await link.send(START_GUIDE, "启动默认持续引导", start_deadline)
        run.acknowledged = clock()
        phase_deadline = run.acknowledged + 10
        while clock() < phase_deadline:
            state = await link.state(phase_deadline)
            if state.phase == EXHALE and state.count == 0 and run.matches(state):
                if state.remaining_ms < 4000 or not is_default_continuous(await link.preset(phase_deadline)):
                    raise UsbGuideCheckError("未赶上本次默认引导的首个完整呼气窗口")
                break
            if state.phase != IDLE and not run.matches(state):
                raise UsbGuideCheckError("设备当前阶段与本次引导不符")
            await pause_until(clock, sleep, phase_deadline)
        else:
            raise UsbGuideCheckError("等待本次引导的首个呼气阶段超时")

        breath_deadline = state.at + state.remaining_ms / 1000 + 1.5
        started = asyncio.Event()
        job = asyncio.create_task(capture(started.set))

        async def require_streaming(deadline):
            if job.done():
                await job  # Preserve a serial error if the worker ended before the overlap check.
                raise UsbGuideCheckError("USB 原声录音已提前结束，无法证明与呼吸重叠")
            if not started.is_set() or not await status(deadline) & USB_CAPTURE or job.done():
                raise UsbGuideCheckError("未能在 USB 原声录制期间确认同一台 BLE 设备正在采集")

        while clock() < breath_deadline:
            if job.done():
                await job
                raise UsbGuideCheckError("未等到 BLE 报告 USB 占用，串口录制已经结束")
            if started.is_set() and await status(breath_deadline) & USB_CAPTURE:
                break
            await pause_until(clock, sleep, breath_deadline)
        else:
            raise UsbGuideCheckError("对应 BLE 设备未报告 USB 录音占用，请核对串口和蓝牙地址")

        cursor, _ = await archive(ARCHIVE_HEAD, breath_deadline)
        boot, sequence, _, _ = await observation(breath_deadline)
        if boot != initial_boot or sequence != initial_sequence:
            raise UsbGuideCheckError("开始采集时启动标识变化，或首口呼吸已完成")
        report("USB 已接收原声数据头，BLE 已确认录音占用。")

        while clock() < breath_deadline:
            boot, sequence, peak, flags = await observation(breath_deadline)
            if boot != initial_boot:
                raise UsbGuideCheckError("录制期间设备启动标识已改变")
            if sequence > initial_sequence:
                state = await link.state(breath_deadline)
                if state.count == 1 and run.matches(state):
                    break
                if state.phase == IDLE or not run.matches(state):
                    raise UsbGuideCheckError("本次引导在录制期间中断")
            await pause_until(clock, sleep, breath_deadline)
        else:
            raise UsbGuideCheckError("录制期间未收到本次引导完成一口呼吸的观测")
        if sequence != initial_sequence + 1 or (flags & 0x1c) != (4 | DEFAULT_PRESET << 3):
            raise UsbGuideCheckError("录制期间回传的序号或节拍与本次引导不符")
        overlap_deadline = clock() + GATT_TIMEOUT
        await require_streaming(overlap_deadline)
        latest, records = await archive(cursor, overlap_deadline)
        await require_streaming(overlap_deadline)
        if latest != cursor or records:
            raise UsbGuideCheckError("USB 仍在录音时板载呼吸记录已经写入")
        report(f"录制期间已完成呼吸序号 {sequence}，板载历史游标保持 {cursor}。")

        recording = await asyncio.shield(job)
        rate, width, samples = recording
        if rate != 48000 or width != 3 or len(samples) != PCM_BYTES or not any(samples):
            raise UsbGuideCheckError("USB 原声应为 48 kHz、24 位单声道的 480,000 个样本，且应有非零采样")

        deadline = clock() + GATT_TIMEOUT
        while clock() < deadline:
            if not await status(deadline) & USB_CAPTURE:
                latest, records = await archive(cursor, deadline)
                if latest < cursor:
                    raise UsbGuideCheckError("录音结束后板载呼吸游标倒退")
                if latest > cursor:
                    matches = [record for record in records if record.identity == (initial_boot, sequence)]
                    if (len(matches) != 1 or matches[0].cursor != cursor + 1 or
                            matches[0].flags != flags or matches[0].peak_pa != peak):
                        raise UsbGuideCheckError("录制结束后写入的呼吸历史与实时观测不符")
                    break
            await pause_until(clock, sleep, deadline)
        else:
            raise UsbGuideCheckError("录音结束后未确认 USB 释放及呼吸历史自动保存")
        state = await link.state()
        final_boot, _, _, _ = await observation()
        if final_boot != initial_boot or state.count < 1 or not run.matches(state):
            raise UsbGuideCheckError("录制结束后未确认同一次引导继续运行")
        fault, counters = await mic()
        if fault or counters != faults_before:
            raise UsbGuideCheckError(f"录制期间麦克风出现采集故障 {fault}，计数 {faults_before} → {counters}")
    finally:
        if job is not None:
            # A worker thread keeps the port until its bounded serial operation finishes.
            await asyncio.shield(asyncio.gather(job, return_exceptions=True))
        stopped = await stop_owned_guide(link, run, report, sleep)
    if not stopped:
        raise UsbGuideCheckError("未确认本次验收引导已结束")
    report(f"USB 原声与 BLE 引导验收通过。呼吸序号 {sequence} 已在录音结束后保存，PCM 样本数 480,000。")
    return recording
