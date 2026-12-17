"""检查 Zhihu-S3 的 USB OTA 和 BLE，或验收呼吸引导、情绪同步、板载记录、录音和默认接线。"""

import argparse
import asyncio
import re
import struct
import sys
from contextlib import asynccontextmanager
from datetime import datetime
from functools import partial
from pathlib import Path

if __package__:
    from .check_s3_archive import (ArchiveCheckError, compare_baseline, load_baseline, parse_archive_page,
                                   read_snapshot, save_baseline, snapshot_text)
    from .check_s3_audio import (MIN_OFFLINE_RECORDING_SECONDS, MIN_STANDBY_RECORDING_SECONDS, RecordingCheckError,
                                 find_ffmpeg, verify_recording)
    from .check_s3_emotion import EmotionLinkCheckError, verify_emotion_link
    from .check_s3_guide import (EXPECTED_STANDBY_SECONDS, GUIDE_FINITE_ACTIVE, GUIDE_FINITE_SUPPORTED,
                                 GUIDE_TEST_PRESETS, GUIDE_THREE_ROUNDS, GuideCheckError, read_preset_report,
                                 verify_guide, verify_nose_guide, verify_standby)
    from .check_s3_inputs import InputCheckError, verify_inputs
    from .check_s3_usb_guide import UsbGuideCheckError, verify_usb_guide
else:
    from check_s3_archive import (ArchiveCheckError, compare_baseline, load_baseline, parse_archive_page,
                                  read_snapshot, save_baseline, snapshot_text)
    from check_s3_audio import (MIN_OFFLINE_RECORDING_SECONDS, MIN_STANDBY_RECORDING_SECONDS, RecordingCheckError,
                                find_ffmpeg, verify_recording)
    from check_s3_emotion import EmotionLinkCheckError, verify_emotion_link
    from check_s3_guide import (EXPECTED_STANDBY_SECONDS, GUIDE_FINITE_ACTIVE, GUIDE_FINITE_SUPPORTED,
                                GUIDE_TEST_PRESETS, GUIDE_THREE_ROUNDS, GuideCheckError, read_preset_report,
                                verify_guide, verify_nose_guide, verify_standby)
    from check_s3_inputs import InputCheckError, verify_inputs
    from check_s3_usb_guide import UsbGuideCheckError, verify_usb_guide


DEVICE_NAME = "Zhihu-S3"
UUID_STEM = "a0f11ea0-4c10-47b9-93b3-5f44ad01"
SERVICE_UUID = UUID_STEM + "0000"
BLE_TIMEOUT = 8
ARCHIVE_TIMEOUT = 45
BLE_RECONNECT_ATTEMPTS = 3
USB_TIMEOUT = 3
PRESSURE_UNAVAILABLE = -32768
U16_UNAVAILABLE = 0xFFFF
PHASES = ("待机", "校准", "吸气", "屏息", "呼气", "完成", "呼气后停顿")
GUIDE_PRESETS = ("4–2–6", "矩形 4–6", "箱式 4–4–4–4")
EMOTIONS = ("焦虑", "开心", "平静", "疲惫")


class CheckError(Exception):
    pass


def check_packet(data, label, *sizes):
    if len(data) not in sizes:
        allowed = " 或 ".join(map(str, sizes))
        raise CheckError(f"{label}长度 {len(data)} 字节，预期 {allowed} 字节")
    if data[0] != 1:
        raise CheckError(f"{label}协议版本 {data[0]} 不受支持")


def pressure_text(value):
    return "无读数" if value == PRESSURE_UNAVAILABLE else f"{value} Pa"


def battery_text(value):
    if value == 255:
        return "无读数"
    if value > 100:
        raise CheckError(f"电量百分比超出协议范围（{value}）")
    return f"{value}%"


def choice_text(value, choices):
    return choices[value] if value < len(choices) else f"未知（{value}）"


def state_text(data, *, extended=False):
    check_packet(data, "设备状态", 20 if extended else 17)
    offset = 3 if extended else 0
    phase, mood = data[1:3]
    breaths = struct.unpack_from("<I", data, 3)[0] if extended else data[3]
    count = "≥255" if not extended and breaths == 255 else str(breaths)
    battery, brightness, halo = data[4 + offset:7 + offset]
    flags = data[10 + offset]
    current, peak, remaining = struct.unpack_from("<hhH", data, 11 + offset)
    profile = "模拟外设" if flags & 4 else "真实外设"
    active = [label for bit, label in ((5, "录音中"), (4, "等待投喂"), (3, "提醒中"), (7, "麦克风待机"))
              if flags & (1 << bit)]
    guide = f"{choice_text(phase, PHASES)} {remaining / 1000:.2f} 秒" if remaining else choice_text(phase, PHASES)
    return (f"{profile}，{guide}，呼吸 {count} 口，{choice_text(mood, EMOTIONS)}，"
            f"电量 {battery_text(battery)}，亮度 {brightness}% / 光晕 {halo}%\n"
            f"  压差 {pressure_text(current)}，峰值 {pressure_text(peak)}，马达指令 {'开启' if flags & 1 else '关闭'}"
            + ("，" + "、".join(active) if active else ""))


def breath_text(data):
    if not data:
        return "暂无呼吸回报"
    check_packet(data, "呼吸回报", 9)
    _, count, valid, peak, battery, _, sequence = struct.unpack("<BBBhBBH", data)
    count_label = "≥255" if count == 255 else str(count)
    return (f"序号 {sequence}，第 {count_label} 口，{'有效' if valid else '未达阈值'}，"
            f"峰值 {pressure_text(peak)}，电量 {battery_text(battery)}")


def guide_text(data):
    try:
        mask, active = read_preset_report(data)
    except GuideCheckError as error:
        raise CheckError(str(error)) from error
    supported = "、".join(label for preset, label in enumerate(GUIDE_PRESETS) if mask & (1 << preset)) or "未知"
    current = "无正在使用的预设" if active == 0xFF else choice_text(active, GUIDE_PRESETS)
    if mask & GUIDE_FINITE_ACTIVE:
        current += "（三轮练习）"
    finite = "，支持三轮练习" if mask & GUIDE_FINITE_SUPPORTED else ""
    return f"当前 {current}，支持 {supported}{finite}"


def guide_timing_text(data):
    check_packet(data, "本次引导", 8)
    _, mode, inhale, hold, exhale, rest, left = struct.unpack("<6BH", data)
    if mode == 0 and not any(data[2:]):
        return "未运行"
    if (mode not in (1, 2, 3) or not 1 <= inhale <= 30 or hold > 30
            or not 1 <= exhale <= 30 or rest > 30 or not (1 <= left <= 90 if mode == 1 else left == 0)):
        raise CheckError("本次引导参数超出范围")
    kind = ("", "鼻键定时", "持续引导", "三轮练习")[mode]
    rhythm = f"{inhale}–{hold}–{exhale}" + (f"–{rest}" if rest else "")
    remaining = f"，剩余 {left // 60}:{left % 60:02d}" if mode == 1 else ""
    return f"{kind}，{rhythm} 秒{remaining}"


def emotion_profile_text(data):
    check_packet(data, "情绪参数", 10)
    _, emotion, mode, valence, arousal, red, green, blue = struct.unpack("<BBBhHBBB", data)
    modes = ("待机", "呼吸", "投喂", "录音")
    if emotion >= len(EMOTIONS) or mode >= len(modes) or not -1000 <= valence <= 1000 or arousal > 1000:
        raise CheckError("情绪参数超出协议范围")
    return f"{EMOTIONS[emotion]}，{modes[mode]}，效价 {valence / 1000:g}，唤醒度 {arousal / 1000:g}，#{red:02X}{green:02X}{blue:02X}"


def feed_status_text(data):
    check_packet(data, "投喂状态", 6)
    _, status, token = struct.unpack("<BBI", data)
    statuses = ("暂无投喂", "等待结果", "已应用", "已结束", "设备忙")
    if status >= len(statuses) or (status == 0) != (token == 0):
        raise CheckError("投喂状态与编号不符")
    return f"{statuses[status]}，编号 {token:#010x}" if token else statuses[status]


def breath_preset_text(flags):
    preset = (flags >> 3) & 3
    return GUIDE_PRESETS[preset] if flags & 4 and preset < len(GUIDE_PRESETS) else "未记录"


def breath_observation_text(data):
    check_packet(data, "呼吸观测", 16)
    _, flags, _, sequence, peak = struct.unpack("<BB8sIh", data)
    if not flags & 1:
        return "本次启动后暂无完整呼吸"
    result = "有效" if flags & 2 else "未达阈值"
    return f"序号 {sequence}，{result}，峰值 {pressure_text(peak)}，节拍 {breath_preset_text(flags)}"


def breath_history_text(data):
    header_size, entry_size = 14, 11
    check_packet(data, "呼吸历史", *(header_size + entry_size * count for count in range(9)))
    _, count, _, latest = struct.unpack_from("<BB8sI", data)
    if len(data) != header_size + count * entry_size:
        raise CheckError("呼吸历史条数和长度不符")
    sequences = []
    presets = set()
    for offset in range(header_size, len(data), entry_size):
        sequence, flags, _, _ = struct.unpack_from("<IBhI", data, offset)
        if not flags & 1 or not 0 < sequence <= latest or (sequences and sequence <= sequences[-1]):
            raise CheckError("呼吸历史条目有误")
        sequences.append(sequence)
        presets.add(breath_preset_text(flags))
    if not sequences:
        return "本次启动后暂无可补传的呼吸"
    return (f"本次启动最新序号 {latest}，首批 {count} 口（序号 {sequences[0]} 到 {sequences[-1]}），"
            f"节拍 {'、'.join(sorted(presets))}")


def retained_breath_history_text(data):
    try:
        latest, records = parse_archive_page(data)
    except ArchiveCheckError as error:
        raise CheckError(str(error)) from error
    if bool(records) != bool(latest):
        raise CheckError("板载呼吸记录条数与最新游标不符")
    if not records:
        return "暂无持久记录"
    boots = {record.boot for record in records}
    undated = sum(record.epoch == 0 for record in records)
    return (f"最新游标 {latest}，首批 {len(records)} 口（游标 {records[0].cursor} 到 {records[-1].cursor}），"
            f"来自 {len(boots)} 次启动，{undated} 口完成时间未知")


def diagnostics_text(data):
    check_packet(data, "硬件诊断", 16)
    _, flags, samples, nonzero, peak, presses, edges = struct.unpack("<BBIIHHH", data)
    mic = f"采样 {samples:,}，非零 {nonzero:,}，区间峰值 {peak}" if flags & 1 else "未就绪"
    button = (f"{'按下' if flags & 128 else '释放'}（原始 {int(bool(flags & 64))}），累计按下 {presses}"
              if flags & 4 else "未就绪")
    airflow = (f"{'有气流' if flags & 32 else '静止'}（原始 {int(bool(flags & 16))}），累计跳变 {edges}"
               if flags & 8 else "未启用")
    # The diagnostics packet carries levels, not board pin assignments.
    return f"麦克风 {mic}\n  鼻键 {button}\n  数字气流 {airflow}"


def mic_faults_text(data):
    check_packet(data, "麦克风采集故障", 15)
    _, flags, fault, dma, fifo, reads = struct.unpack("<BBBIII", data)
    if not flags & 1:
        return "未就绪"
    causes = ("无", "DMA 队列溢出", "录音缓冲区溢出", "I²S 读取错误")
    return (f"DMA 丢块 {dma:,}，缓冲溢出 {fifo:,}，I²S 错误 {reads:,}，"
            f"最近采集故障 {choice_text(fault, causes)}")


def mic_airflow_text(data):
    sources = ("无", "SDP31 压差", "GPIO DO", "麦克风")
    if len(data) != 10:
        return None
    version, flags, source, reserved, low, total, threshold = struct.unpack("<BBBBHHH", data)
    if version != 1 or not flags & 1 or source >= len(sources) or reserved:
        return None

    ready = bool(flags & 2)
    calibrated = bool(flags & 4)
    sampling = "采样有效" if ready else "等待有效采样"
    calibration = "已校准" if calibrated else "等待校准"
    candidate = "，麦克风判为候选" if ready and calibrated and flags & 8 else ""
    return (f"当前气流来源 {sources[source]}，{sampling}，{calibration}{candidate}，"
            f"相对声学幅值（低频 / 总量 / 阈值） "
            f"{low if ready else '—'} / {total if ready else '—'} / {threshold if calibrated else '—'}")


def audio_text(data, *, extended=False):
    check_packet(data, "录音状态", 20 if extended else 16)
    _, flags, count, free, latest, error = struct.unpack_from("<BBHIII", data)
    status = "未就绪"
    if flags & 1:
        status = "正在保存" if flags & 4 else "正在录音" if flags & 2 else "就绪"
    if flags & 128:
        status = "正在录制 USB 原声"
    access = "固件未报告录音区写入权限"
    if extended:
        mode = ((flags >> 3) & 3) | ((flags >> 4) & 4)
        reclaim_before = struct.unpack_from("<I", data, 16)[0]
        if mode == 7 or (bool(reclaim_before) != (mode == 2)):
            raise CheckError("0013 的录音区模式或回收编号无效")
        modes = ("允许写入", "只读保护，等待恢复", f"仅可回收编号小于 {reclaim_before} 的已确认录音",
                 "正在恢复暂存录音", "编号保护，暂停录音与清理", "录音编号已用完，暂停新录音",
                 "USB 升级占用，暂停写入")
        access = modes[mode] if flags & 1 else "录音目录未就绪"
    return (f"{status}，{access}，已保存 {count} 段，估算可用 {free:,} 字节，最新录音 {latest or '无'}"
            + (f"，最近错误 0x{error:x}" if error else ""))


def clip_delete_text(data):
    check_packet(data, "录音清理", 14)
    _, state, clip, _, error = struct.unpack("<BBIII", data)
    if state == 0:
        return "暂无清理请求"
    steps = ("", "等待设备确认", "已清理", "已取消", "已超时", "失败")
    return f"录音 {clip}，{choice_text(state, steps)}" + (f"，错误 0x{error:x}" if error else "")


def peripherals_text(data):
    check_packet(data, "可选外设", 5, 7, 9)
    flags = data[1]
    raw, squeeze = struct.unpack_from("<HB", data, 2)
    ring = "已启用" if flags & 1 else "未启用"
    motor = ("驱动开启" if flags & 16 else "驱动关闭") if flags & 2 else "未启用"
    fsr = "未启用"
    if flags & 4:
        fsr = f"{squeeze}%（ADC {raw}）" if flags & 8 and raw != U16_UNAVAILABLE else "无读数"
    readings = [f"灯环 {ring}，马达 {motor}，FSR {fsr}"]
    if len(data) >= 7:
        (pressure,) = struct.unpack_from("<h", data, 5)
        sdp31 = pressure_text(pressure if flags & 64 else PRESSURE_UNAVAILABLE) if flags & 32 else "未配置"
        readings.append(f"SDP31 原始压差 {sdp31}")
    if len(data) == 9:
        (mv,) = struct.unpack_from("<H", data, 7)
        battery = (f"{mv} mV" if mv != U16_UNAVAILABLE else "无读数") if flags & 128 else "未配置"
        readings.append(f"电池电压 {battery}")
    return "\n  ".join(readings)


def check_usb(port, *, require_usb_identity=False):
    try:
        if __package__:
            from .usb_ota import LAYOUT_LABELS, OtaError, RECOVERY_LABELS, probe
        else:
            from usb_ota import LAYOUT_LABELS, OtaError, RECOVERY_LABELS, probe
    except ImportError as error:
        raise CheckError("USB 检查需要 pyserial（python -m pip install pyserial）") from error

    try:
        locator, active_port, info = probe(port, timeout=USB_TIMEOUT, require_usb_identity=require_usb_identity)
    except (OtaError, OSError, ValueError) as error:
        raise CheckError(str(error)) from error
    if not re.fullmatch(r"[0-9a-fA-F]{64}", info.elf_sha) or info.capacity <= 0:
        raise CheckError("USB OTA 返回了无效的镜像标识或分区容量")
    print(f"USB OTA  {active_port}，运行分区 {info.slot}，备用槽 {info.capacity:,} 字节，ELF SHA-256 {info.elf_sha}",
          flush=True)
    if info.startup_error is not None:
        raise CheckError(f"设备处于 USB 恢复模式（{RECOVERY_LABELS[info.startup_error]}）")
    if info.layout_state in ("legacy", "different"):
        raise CheckError(LAYOUT_LABELS[info.layout_state])
    print(f"  {LAYOUT_LABELS[info.layout_state]}", flush=True)
    return locator, info


async def capture_usb_guide(locator, before, on_started):
    if __package__:
        from .usb_ota import OtaError, _open_selected, get_info
        from .usb_record import capture
    else:
        from usb_ota import OtaError, _open_selected, get_info
        from usb_record import capture

    loop = asyncio.get_running_loop()

    def record():
        with _open_selected(locator) as (_, connection):
            recording = capture(connection, lambda: loop.call_soon_threadsafe(on_started))
            if get_info(connection) != before:
                raise UsbGuideCheckError("原声录制后的 USB OTA 镜像或运行分区与开始前不符")
            return recording

    try:
        return await asyncio.to_thread(record)
    except (OtaError, OSError) as error:
        raise UsbGuideCheckError(f"USB 原声录制或录制后的 OTA 查询失败。{error}") from error


async def read_value(client, characteristic, label):
    try:
        return await asyncio.wait_for(client.read_gatt_char(characteristic, use_cached=False), BLE_TIMEOUT)
    except TimeoutError as error:
        raise CheckError(f"读取{label}超时") from error


async def read_device_state(client, legacy, extended=None, backend_errors=()):
    if extended is not None:
        fallback_errors = (CheckError, OSError, ValueError, RuntimeError) + backend_errors
        try:
            data = await read_value(client, extended, "扩展设备状态")
            return state_text(data, extended=True)
        except fallback_errors:
            pass
    if legacy is None:
        raise CheckError("设备缺少可用的状态特征 0x0002 或 0x0010")
    return state_text(await read_value(client, legacy, "设备状态"))


async def read_audio_state(client, legacy, extended=None, backend_errors=()):
    if extended is not None:
        fallback_errors = (CheckError, OSError, ValueError, RuntimeError) + backend_errors
        try:
            return audio_text(await read_value(client, extended, "扩展录音状态"), extended=True)
        except fallback_errors:
            pass
    if legacy is None:
        raise CheckError("设备缺少可用的录音状态特征 0x0005 或 0x0013")
    return audio_text(await read_value(client, legacy, "录音状态"))


async def read_telemetry(client, characteristics):
    values = {}
    for label, characteristic, decode in characteristics:
        if characteristic is None:
            values[label] = "固件未提供"
            continue
        data = await read_value(client, characteristic, label)
        value = decode(data)
        if value is not None:
            values[label] = value
    return values


@asynccontextmanager
async def reconnect_s3(original, address, scanner, create_client, bleak_error, *, purpose="录音"):
    if original.is_connected:
        try:
            await asyncio.wait_for(original.disconnect(), BLE_TIMEOUT)
        except (TimeoutError, asyncio.TimeoutError) as error:
            raise CheckError(f"断开原{purpose}连接超时") from error
    if original.is_connected:
        raise CheckError(f"原{purpose}连接仍未断开")

    async with open_s3_link(address, scanner, create_client, bleak_error, purpose=purpose) as link:
        yield link


@asynccontextmanager
async def open_s3_link(address, scanner, create_client, bleak_error, *, first_device=None, purpose=None):
    """Retry only connection and service discovery, always on the selected address."""
    last_error = None
    for attempt in range(BLE_RECONNECT_ATTEMPTS):
        client = None
        try:
            try:
                device = first_device if attempt == 0 else None
                if device is None:
                    device = await asyncio.wait_for(
                        scanner.find_device_by_address(address, timeout=BLE_TIMEOUT), BLE_TIMEOUT + 2,
                    )
                if device is None or device.address.casefold() != address.casefold():
                    raise CheckError("未发现原设备的广播")
                client = create_client(device)
                await asyncio.wait_for(client.connect(), BLE_TIMEOUT)
                service = client.services.get_service(SERVICE_UUID)
                if service is None:
                    raise CheckError("设备未提供 S3 联调 GATT 服务")
            except (bleak_error, OSError, TimeoutError, asyncio.TimeoutError, CheckError) as error:
                last_error = error
                if attempt + 1 < BLE_RECONNECT_ATTEMPTS:
                    print(f"BLE  准备重试连接 {address}（{error}）", flush=True)
                continue

            action = "已重新连接" if purpose else "已连接"
            print(f"BLE  {action} {DEVICE_NAME}（{address}）", flush=True)
            # Never repeat a command or transfer after handing the link to the caller.
            yield client, service
            return
        finally:
            if client is not None and client.is_connected:
                await asyncio.wait_for(client.disconnect(), BLE_TIMEOUT)

    reason = str(last_error) or type(last_error).__name__
    action = f"重连原{purpose}设备" if purpose else "连接设备"
    raise CheckError(f"尝试 {BLE_RECONNECT_ATTEMPTS} 次后仍无法{action}（{address}）。{reason}") from last_error


async def check_ble(monitor, *, guide_test=None, guide_cycles=1, guide_three_rounds=False,
                    nose_guide_test=False, address=None, record_test=None, output=None,
                    input_test=False, input_hold_test=False, standby_test=False, nose_record_test=False, ffmpeg=None,
                    transfer_mode="block", reconnect_test=False, record_offline_test=False, record_standby_test=False,
                    require_fingerprint=False, nose_auto_stop=False, breath_archive_check=False,
                    save_breath_baseline=None, compare_breath_baseline=None, emotion_link_test=False,
                    usb_capture=None):
    try:
        from bleak import BleakClient, BleakScanner
        from bleak.exc import BleakError
    except ImportError as error:
        raise CheckError("BLE 检查需要 Bleak（python -m pip install bleak）") from error

    try:
        def is_board(device, advert):
            return ((advert.local_name or device.name) == DEVICE_NAME
                    and (not address or device.address.casefold() == address.casefold()))

        if (guide_test or nose_guide_test or record_test or nose_record_test or input_test or standby_test
                or breath_archive_check or emotion_link_test or usb_capture) and not address:
            discovered = await asyncio.wait_for(BleakScanner.discover(timeout=BLE_TIMEOUT, return_adv=True), BLE_TIMEOUT + 2)
            candidates = [device for device, advert in discovered.values() if is_board(device, advert)]
            if len(candidates) > 1:
                addresses = "、".join(device.address for device in candidates)
                raise CheckError(f"发现多个 {DEVICE_NAME}，请用 --address 指定要验收的设备（{addresses}）。")
            board = candidates[0] if candidates else None
        else:
            board = await asyncio.wait_for(BleakScanner.find_device_by_filter(is_board, timeout=BLE_TIMEOUT), BLE_TIMEOUT + 2)
        if board is None:
            name = f"{DEVICE_NAME}（{address}）" if address else DEVICE_NAME
            raise CheckError(f"未发现 {name} 广播。若网页已连接，请先断开该连接。")
        def create_client(device):
            return BleakClient(device, timeout=BLE_TIMEOUT, winrt={"use_cached_services": False})

        async with open_s3_link(board.address, BleakScanner, create_client, BleakError,
                                first_device=board) as (client, service):
            if usb_capture is not None:
                if __package__:
                    from .usb_ota import OtaError
                    from .usb_record import save_wav
                else:
                    from usb_ota import OtaError
                    from usb_record import save_wav

                try:
                    recording = await verify_usb_guide(client, service, capture=usb_capture,
                                                       report=lambda message: print(message, flush=True))
                    output.parent.mkdir(parents=True, exist_ok=True)
                    save_wav(output, recording)
                except (UsbGuideCheckError, ArchiveCheckError, EmotionLinkCheckError, OtaError, OSError) as error:
                    raise CheckError(str(error)) from error
                print(f"USB 原声 WAV 已保存：{output.resolve()}", flush=True)
                return
            if emotion_link_test:
                def reconnect_guide():
                    return reconnect_s3(client, board.address, BleakScanner, create_client, BleakError, purpose="引导")

                try:
                    await verify_emotion_link(client, service, reconnect=reconnect_guide,
                                              report=lambda message: print(message, flush=True))
                except EmotionLinkCheckError as error:
                    raise CheckError(str(error)) from error
                return
            if breath_archive_check:
                try:
                    snapshot = await asyncio.wait_for(
                        read_snapshot(client, service, UUID_STEM, board.address, BLE_TIMEOUT), ARCHIVE_TIMEOUT)
                    if compare_breath_baseline is not None:
                        matched, expired, resolved = compare_baseline(compare_breath_baseline, snapshot)
                        print(f"跨重启保存  已核对 {matched} 口；{expired} 口已滚动移出，{resolved} 口已补齐完成时间",
                              flush=True)
                    if save_breath_baseline is not None:
                        save_baseline(save_breath_baseline, snapshot)
                        print(f"板载呼吸基线  已保存至 {save_breath_baseline}", flush=True)
                except ArchiveCheckError as error:
                    raise CheckError(str(error)) from error
                except TimeoutError as error:
                    raise CheckError("读取板载呼吸记录超时") from error
                print(f"板载呼吸记录  {snapshot_text(snapshot)}", flush=True)
                return
            if guide_test:
                try:
                    await verify_guide(client, service, guide_test, guide_cycles, three_rounds=guide_three_rounds)
                except GuideCheckError as error:
                    raise CheckError(str(error)) from error
                return
            if nose_guide_test:
                try:
                    await verify_nose_guide(client, service, report=lambda message: print(message, flush=True))
                except GuideCheckError as error:
                    raise CheckError(str(error)) from error
                return
            if record_test or nose_record_test:
                def reconnect():
                    return reconnect_s3(client, board.address, BleakScanner, create_client, BleakError)

                try:
                    await verify_recording(client, service, UUID_STEM, record_test, output, ffmpeg=ffmpeg,
                                           transfer_mode=transfer_mode, reconnect=reconnect if reconnect_test else None,
                                           offline_reconnect=reconnect if record_offline_test else None,
                                           record_standby_test=record_standby_test,
                                           require_fingerprint=require_fingerprint, nose_auto_stop=nose_auto_stop,
                                           report=lambda message: print(message, flush=True))
                except RecordingCheckError as error:
                    raise CheckError(str(error)) from error
                return
            if input_test:
                try:
                    await verify_inputs(client, service, UUID_STEM, hold_test=input_hold_test,
                                        report=lambda message: print(message, flush=True))
                except InputCheckError as error:
                    raise CheckError(str(error)) from error
                return
            if standby_test:
                try:
                    await verify_standby(client, service, report=lambda message: print(message, flush=True))
                except GuideCheckError as error:
                    raise CheckError(str(error)) from error
                return

            extended_state = service.get_characteristic(f"{UUID_STEM}0010")
            legacy_state = service.get_characteristic(f"{UUID_STEM}0002")
            extended_audio = service.get_characteristic(f"{UUID_STEM}0013")
            legacy_audio = service.get_characteristic(f"{UUID_STEM}0005")
            characteristics = []
            for number, label, decode in ((4, "硬件诊断", diagnostics_text),
                                          (3, "最近呼吸回报", breath_text),
                                          (8, "可选外设", peripherals_text), (9, "录音清理", clip_delete_text),
                                          (10, "呼吸观测", breath_observation_text), (12, "麦克风采集故障", mic_faults_text)):
                characteristic = service.get_characteristic(f"{UUID_STEM}{number:04x}")
                if characteristic is None and number not in (3, 8, 9, 10, 12):
                    raise CheckError(f"设备缺少{label}特征 0x{number:04x}")
                characteristics.append((label, characteristic, decode))
            mic_airflow = service.get_characteristic(f"{UUID_STEM}000d")
            if mic_airflow is not None:
                characteristics.append(("麦克风备用气流", mic_airflow, mic_airflow_text))
            guide = service.get_characteristic(f"{UUID_STEM}000e")
            if guide is not None:
                characteristics.append(("引导节拍", guide, guide_text))
            timing = service.get_characteristic(f"{UUID_STEM}001a")
            if timing is not None:
                characteristics.append(("本次引导", timing, guide_timing_text))
            emotion_profile = service.get_characteristic(f"{UUID_STEM}000f")
            if emotion_profile is not None:
                characteristics.append(("情绪参数", emotion_profile, emotion_profile_text))
            feed_status = service.get_characteristic(f"{UUID_STEM}0011")
            if feed_status is not None:
                characteristics.append(("投喂状态", feed_status, feed_status_text))

            history = service.get_characteristic(f"{UUID_STEM}000b")
            if history is not None:
                await asyncio.wait_for(client.write_gatt_char(history, b"\x01\x00\x00\x00\x00", response=True), BLE_TIMEOUT)
                page = await asyncio.wait_for(client.read_gatt_char(history, use_cached=False), BLE_TIMEOUT)
                print(f"呼吸历史  {breath_history_text(page)}", flush=True)
            retained = service.get_characteristic(f"{UUID_STEM}0012")
            if retained is not None:
                try:
                    # A zero clock field inspects the archive without setting a device time anchor.
                    await asyncio.wait_for(client.write_gatt_char(retained, b"\x01" + bytes(8), response=True), BLE_TIMEOUT)
                    page = await asyncio.wait_for(client.read_gatt_char(retained, use_cached=False), BLE_TIMEOUT)
                    print(f"板载呼吸记录  {retained_breath_history_text(page)}", flush=True)
                except (BleakError, TimeoutError, CheckError) as error:
                    print(f"板载呼吸记录  暂不可读。{error}", flush=True)
            previous = {}
            loop = asyncio.get_running_loop()
            end = loop.time() + monitor
            while True:
                values = {
                    "设备状态": await read_device_state(client, legacy_state, extended_state, (BleakError,)),
                    "录音状态": await read_audio_state(client, legacy_audio, extended_audio, (BleakError,)),
                    **await read_telemetry(client, characteristics),
                }
                for label, value in values.items():
                    if value != previous.get(label):
                        stamp = f"[{datetime.now():%H:%M:%S}] " if monitor else ""
                        print(f"{stamp}{label}  {value}", flush=True)
                previous = values
                if loop.time() + 1 > end:
                    break
                await asyncio.sleep(1)
    except ImportError as error:
        raise CheckError(f"BLE 后端缺少依赖，请在当前 Python 环境重新安装 bleak（{error}）") from error
    except (TimeoutError, asyncio.TimeoutError) as error:
        raise CheckError("扫描、连接或断开 BLE 超时") from error
    except (BleakError, OSError, ValueError, RuntimeError) as error:
        raise CheckError(str(error) or type(error).__name__) from error


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", help="同时通过 USB Serial/JTAG 查询 OTA 信息，例如 COM9")
    parser.add_argument("--usb-only", action="store_true", help="只查询 USB OTA，需要 --port")
    parser.add_argument("--monitor", type=int, default=0, metavar="秒", help="每秒读取 BLE 回传，最多 300 秒")
    parser.add_argument("--address", help="选择指定的 BLE 设备地址")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--guide-test", choices=GUIDE_TEST_PRESETS,
                      help="从待机启动引导，通过 BLE 通知验收阶段时序和震动指令")
    mode.add_argument("--nose-guide-test", action="store_true",
                      help="开发板短按鼻键开始引导，五口后按提示提前退出，BLE 只读")
    mode.add_argument("--record-test", type=int, choices=range(1, 61), metavar="秒",
                      help="从待机发起 1–60 秒板载录音，通过 BLE 下载并校验 Ogg Opus")
    mode.add_argument("--nose-record-test", action="store_true",
                      help="长按鼻键 1 秒开始录音，按提示松开保存，通过 BLE 下载并校验 Ogg Opus")
    mode.add_argument("--input-test", action="store_true",
                      help="按提示操作实物，验收 GPIO2 鼻键、GPIO42 气流和 INMP441 采样")
    mode.add_argument("--standby-test", action="store_true",
                      help=f"验收麦克风待机、呼吸唤醒、引导期间采样和停后 {EXPECTED_STANDBY_SECONDS} 秒待机")
    mode.add_argument("--breath-archive-check", action="store_true",
                      help="逐页验收保留的板载呼吸记录，检查时间和启动来源")
    mode.add_argument("--emotion-link-test", action="store_true",
                      help="验收情绪在 5 秒内回报、断开蓝牙后持续引导以及重连保留情绪")
    mode.add_argument("--usb-guide-test", action="store_true",
                      help="验收 USB 原声、同时完成的 BLE 呼吸和录制结束后的历史保存")
    parser.add_argument("--output", type=Path, metavar="文件", help="板载录音验收输出 Opus，USB 联合验收输出 WAV")
    parser.add_argument("--ffmpeg", type=Path, metavar="路径", help="指定录音解码验收的 FFmpeg，默认从 PATH 查找")
    parser.add_argument("--transfer", choices=("block", "window"),
                        help="录音验收传输方式。block 使用 0006 分块读取（默认），window 使用 0007 窗口通知")
    parser.add_argument("--reconnect-test", action="store_true",
                        help="录音下载期间断开 BLE，重连同一设备并验收续传")
    parser.add_argument("--record-offline-test", action="store_true",
                        help="录制期间断开 BLE，验收设备离线保存后重连导出")
    parser.add_argument("--record-standby-test", action="store_true",
                        help=f"配合 --record-test（至少 {MIN_STANDBY_RECORDING_SECONDS} 秒），验收录音唤醒、持续采样和结束后待机")
    parser.add_argument("--require-fingerprint", action="store_true",
                        help="验收设备返回的录音 SHA-256，并与完整下载文件核对")
    parser.add_argument("--nose-auto-stop", action="store_true",
                        help="配合 --nose-record-test 等待鼻键录音自动停止")
    parser.add_argument("--input-hold-test", action="store_true",
                        help="配合 --input-test，用可控持续气流验收 GPIO42 只计一次及释放后再次触发")
    baseline = parser.add_mutually_exclusive_group()
    baseline.add_argument("--save-breath-baseline", type=Path, metavar="文件.json",
                          help="配合 --breath-archive-check 保存重启前的板载记录")
    baseline.add_argument("--compare-breath-baseline", type=Path, metavar="文件.json",
                          help="配合 --breath-archive-check 对比同一设备重启前的板载记录")
    guide_run = parser.add_mutually_exclusive_group()
    guide_run.add_argument("--guide-cycles", type=int, choices=range(1, 11), metavar="1–10",
                           help="持续引导每种节拍验收的完整呼吸轮数，默认 1")
    guide_run.add_argument("--guide-three-rounds", action="store_true",
                           help="验收三轮练习完成后自动待机，需要 --guide-test")
    args = parser.parse_args(argv)
    if args.usb_only and not args.port:
        parser.error("--usb-only 需要同时提供 --port")
    if not 0 <= args.monitor <= 300 or (args.monitor and args.usb_only):
        parser.error("--monitor 需要 BLE，时长为 0–300 秒")
    if args.guide_test and (args.usb_only or args.monitor):
        parser.error("--guide-test 不能和 --usb-only 或 --monitor 同时使用")
    if args.nose_guide_test and (args.usb_only or args.monitor):
        parser.error("--nose-guide-test 不能和 --usb-only 或 --monitor 同时使用")
    if args.guide_cycles is not None and not args.guide_test:
        parser.error("--guide-cycles 需要 --guide-test")
    if args.guide_three_rounds and not args.guide_test:
        parser.error("--guide-three-rounds 需要 --guide-test")
    audio_check = args.record_test is not None or args.nose_record_test
    if audio_check and (args.usb_only or args.monitor):
        parser.error("录音验收不能和 --usb-only 或 --monitor 同时使用")
    if args.input_test and (args.usb_only or args.monitor):
        parser.error("--input-test 不能和 --usb-only 或 --monitor 同时使用")
    if args.input_hold_test and not args.input_test:
        parser.error("--input-hold-test 需要 --input-test")
    if args.standby_test and (args.usb_only or args.monitor):
        parser.error("--standby-test 不能和 --usb-only 或 --monitor 同时使用")
    if args.breath_archive_check and (args.usb_only or args.monitor):
        parser.error("--breath-archive-check 不能和 --usb-only 或 --monitor 同时使用")
    if args.emotion_link_test and (args.usb_only or args.monitor):
        parser.error("--emotion-link-test 不能和 --usb-only 或 --monitor 同时使用")
    if args.usb_guide_test and (not args.port or args.usb_only or args.monitor):
        parser.error("--usb-guide-test 需要 --port，并且不能和 --usb-only 或 --monitor 同时使用")
    if (args.save_breath_baseline is not None or args.compare_breath_baseline is not None) and not args.breath_archive_check:
        parser.error("板载呼吸基线选项需要 --breath-archive-check")
    if args.nose_auto_stop and not args.nose_record_test:
        parser.error("--nose-auto-stop 需要 --nose-record-test")
    if (audio_check or args.usb_guide_test) != (args.output is not None):
        parser.error("--output 需要与 --record-test、--nose-record-test 或 --usb-guide-test 同时提供")
    if args.ffmpeg is not None and not audio_check:
        parser.error("--ffmpeg 需要 --record-test 或 --nose-record-test")
    if args.transfer is not None and not audio_check:
        parser.error("--transfer 需要 --record-test 或 --nose-record-test")
    if args.reconnect_test and not audio_check:
        parser.error("--reconnect-test 需要 --record-test 或 --nose-record-test")
    if args.record_offline_test and (args.record_test is None or args.record_test < MIN_OFFLINE_RECORDING_SECONDS):
        parser.error(f"--record-offline-test 需要 --record-test，录制至少 {MIN_OFFLINE_RECORDING_SECONDS} 秒")
    if args.record_offline_test and args.reconnect_test:
        parser.error("--record-offline-test 与 --reconnect-test 请分别运行")
    if args.record_standby_test:
        if args.record_test is None or args.record_test < MIN_STANDBY_RECORDING_SECONDS:
            parser.error(f"--record-standby-test 需要 --record-test，录制至少 {MIN_STANDBY_RECORDING_SECONDS} 秒")
        if args.record_offline_test:
            parser.error("--record-standby-test 与 --record-offline-test 请分别运行")
    if args.require_fingerprint and not audio_check:
        parser.error("--require-fingerprint 需要 --record-test 或 --nose-record-test")
    if args.output is not None and args.output.exists():
        parser.error(f"输出文件已存在：{args.output}")
    if args.save_breath_baseline is not None and args.save_breath_baseline.exists():
        parser.error(f"基线文件已存在：{args.save_breath_baseline}")
    try:
        ffmpeg = find_ffmpeg(args.ffmpeg) if audio_check else None
        previous_breaths = load_baseline(args.compare_breath_baseline) if args.compare_breath_baseline else None
    except (ArchiveCheckError, RecordingCheckError) as error:
        parser.error(str(error))
    if previous_breaths and args.address and previous_breaths.address.casefold() != args.address.casefold():
        parser.error(f"指定设备地址与板载呼吸基线不符（{previous_breaths.address}）")

    failed = False
    usb_capture = None
    if args.port:
        try:
            if args.usb_guide_test:
                locator, info = check_usb(args.port, require_usb_identity=True)
                usb_capture = partial(capture_usb_guide, locator, info)
            else:
                check_usb(args.port)
        except CheckError as error:
            print(f"USB OTA 检查失败。{error}", file=sys.stderr, flush=True)
            if (args.guide_test or args.nose_guide_test or audio_check or args.input_test or args.standby_test
                    or args.breath_archive_check or args.emotion_link_test or args.usb_guide_test):
                return 1
            failed = True
    if not args.usb_only:
        try:
            guide_cycles = GUIDE_THREE_ROUNDS if args.guide_three_rounds else (args.guide_cycles or 1)
            asyncio.run(check_ble(args.monitor, guide_test=args.guide_test, guide_cycles=guide_cycles,
                                  guide_three_rounds=args.guide_three_rounds, nose_guide_test=args.nose_guide_test,
                                  address=args.address or (previous_breaths.address if previous_breaths else None),
                                  record_test=args.record_test, output=args.output,
                                  input_test=args.input_test, input_hold_test=args.input_hold_test,
                                  standby_test=args.standby_test,
                                  nose_record_test=args.nose_record_test, ffmpeg=ffmpeg,
                                  transfer_mode=args.transfer or "block", reconnect_test=args.reconnect_test,
                                  record_offline_test=args.record_offline_test,
                                  record_standby_test=args.record_standby_test,
                                  require_fingerprint=args.require_fingerprint, nose_auto_stop=args.nose_auto_stop,
                                  breath_archive_check=args.breath_archive_check,
                                  save_breath_baseline=args.save_breath_baseline, compare_breath_baseline=previous_breaths,
                                  emotion_link_test=args.emotion_link_test, usb_capture=usb_capture))
        except CheckError as error:
            print(f"BLE 检查失败。{error}", file=sys.stderr, flush=True)
            failed = True
        except KeyboardInterrupt:
            return 130
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
