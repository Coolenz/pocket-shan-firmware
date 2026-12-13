"""Verify board Opus capture, standby, and BLE transfer."""

import asyncio
from contextlib import AsyncExitStack
from hashlib import sha256
import io
from pathlib import Path
from secrets import randbits
import shutil
import struct
import subprocess
from time import monotonic
import wave

if __package__:
    from .check_s3_guide import (EXPECTED_STANDBY_SECONDS, IDLE_ACTIVITY_FLAGS, MIC_STANDBY_FLAG,
                                 STANDBY_WAIT_SECONDS, TIMING_TOLERANCE)
    from .check_s3_inputs import InputCheckError, MOCK_PROFILE, NOSE_DOWN, change, parse_hardware, parse_state
else:
    from check_s3_guide import (EXPECTED_STANDBY_SECONDS, IDLE_ACTIVITY_FLAGS, MIC_STANDBY_FLAG,
                                STANDBY_WAIT_SECONDS, TIMING_TOLERANCE)
    from check_s3_inputs import InputCheckError, MOCK_PROFILE, NOSE_DOWN, change, parse_hardware, parse_state


SAMPLE_RATE = 48_000
OPUS_FRAME_SAMPLES = SAMPLE_RATE * 20 // 1000
MAX_CLIP_BYTES = 6 * 1024 * 1024
GATT_TIMEOUT = 8
DECODE_TIMEOUT = 20
PCM_SAMPLE_BYTES = 2
WAV_OUTPUT_MARGIN = 64 * 1024
STATUS_AVAILABLE = 1
STATUS_RECORDING = 2
STATUS_STOPPING = 4
STATUS_BUSY = STATUS_RECORDING | STATUS_STOPPING
STATUS_USB_CAPTURE = 0x80
STATE_RECORDING = 0x20
MIC_BOARD_CAPTURE_SUPPORTED = 0x02
MIC_BOARD_CAPTURING = 0x04
WINDOW_BYTES = 4096
WINDOW_HEADER_BYTES = 4
DIRECTORY_ENTRY = struct.Struct("<II")
DIRECTORY_MAX_BYTES = 512
FINGERPRINT_HEADER = struct.Struct("<BII")
FINGERPRINT_BYTES = FINGERPRINT_HEADER.size + 32
NOSE_START_TIMEOUT = 20
NOSE_MIN_RECORDING_TIME = 2
NOSE_STOP_TIMEOUT = 10
NOSE_REPORT_DELAY = 1
NOSE_DURATION_MARGIN = 2
NOSE_RECORDING_LIMIT = 60
NOSE_AUTO_SAVE_MARGIN = 12
MIN_OFFLINE_RECORDING_SECONDS = 5
OFFLINE_CAPTURE_MARGIN = 1
OFFLINE_SAVE_GRACE = 2
MIN_STANDBY_RECORDING_SECONDS = 15
RECORDING_START_TIMEOUT = 5
RECORDING_SAMPLE_AT_SECONDS = 10
STANDBY_POLL_SECONDS = 0.25
DIAGNOSTIC_SETTLE_SECONDS = 0.5


class RecordingCheckError(Exception):
    pass


def ogg_crc_table():
    table = []
    for value in range(256):
        crc = value << 24
        for _ in range(8):
            crc = ((crc << 1) ^ (0x04C11DB7 if crc & 0x80000000 else 0)) & 0xFFFFFFFF
        table.append(crc)
    return tuple(table)


OGG_CRC_TABLE = ogg_crc_table()


def verify_ogg(content, samples):
    page = offset = 0
    stream = final_granule = None
    pre_skip = 0
    while offset < len(content):
        if len(content) - offset < 27 or content[offset:offset + 5] != b"OggS\x00":
            raise RecordingCheckError("Ogg 页头不完整或格式有误")
        flags, granule, serial, sequence, expected_crc, segments = struct.unpack_from("<BQIIIB", content, offset + 5)
        payload = offset + 27 + segments
        end = payload + sum(content[offset + 27:payload])
        if end > len(content):
            raise RecordingCheckError("Ogg 分段表或页数据不完整")
        if page == 0:
            stream = serial
            if end - payload < 19 or content[payload:payload + 8] != b"OpusHead" or content[payload + 9] != 1:
                raise RecordingCheckError("缺少单声道 Opus 标头")
            pre_skip, = struct.unpack_from("<H", content, payload + 10)
        if sequence != page or serial != stream or bool(flags & 2) != (page == 0):
            raise RecordingCheckError("Ogg 页序号或流标识有误")
        if flags & 4:
            if end != len(content):
                raise RecordingCheckError("Ogg 结束页之后仍有数据")
            final_granule = granule
        crc = 0
        for index in range(offset, end):
            byte = 0 if offset + 22 <= index < offset + 26 else content[index]
            crc = ((crc << 8) & 0xFFFFFFFF) ^ OGG_CRC_TABLE[(crc >> 24) ^ byte]
        if crc != expected_crc:
            raise RecordingCheckError(f"Ogg 第 {page + 1} 页 CRC 不匹配")
        offset = end
        page += 1
    if page < 3 or final_granule != samples + pre_skip:
        raise RecordingCheckError("Ogg 缺少完整结束页或末页样本数与录音时长不符")


def find_ffmpeg(override=None):
    executable = shutil.which(str(override) if override is not None else "ffmpeg")
    if executable:
        executable = Path(executable).resolve()
        try:
            identification = subprocess.run([str(executable), "-version"], stdin=subprocess.DEVNULL,
                                            capture_output=True, check=True, timeout=3)
            if identification.stdout.startswith(b"ffmpeg version "):
                return executable
        except (OSError, subprocess.SubprocessError):
            pass
    if override is not None:
        raise RecordingCheckError(f"指定的 FFmpeg 无法运行：{override}")
    return None


def verify_decoded_audio(ffmpeg, content, samples):
    output_limit = samples * PCM_SAMPLE_BYTES + WAV_OUTPUT_MARGIN
    # A WAV output header exposes the original decoded rate and channel count.
    command = [str(ffmpeg), "-nostdin", "-hide_banner", "-loglevel", "error", "-xerror", "-f", "ogg",
               "-i", "pipe:0", "-map", "0:a:0", "-c:a", "pcm_s16le", "-f", "wav", "-fs", str(output_limit), "pipe:1"]
    try:
        result = subprocess.run(command, input=content, capture_output=True, check=True, timeout=DECODE_TIMEOUT)
    except subprocess.TimeoutExpired as error:
        raise RecordingCheckError("FFmpeg 解码超时") from error
    except (OSError, subprocess.CalledProcessError) as error:
        raise RecordingCheckError("FFmpeg 无法解码板载 Opus 录音") from error
    if len(result.stdout) >= output_limit:
        raise RecordingCheckError("FFmpeg 解码输出超过验收上限")
    try:
        with wave.open(io.BytesIO(result.stdout), "rb") as decoded:
            if (decoded.getnchannels(), decoded.getframerate(), decoded.getsampwidth()) != (1, SAMPLE_RATE, PCM_SAMPLE_BYTES):
                raise RecordingCheckError("解码后的音频不是 48 kHz 单声道 16 位 PCM")
            byte_count = len(decoded.readframes(len(result.stdout) // PCM_SAMPLE_BYTES))
    except (wave.Error, EOFError) as error:
        raise RecordingCheckError("FFmpeg 返回的 PCM 数据无效") from error
    if byte_count != samples * PCM_SAMPLE_BYTES:
        raise RecordingCheckError(f"实际解码样本数不符（{byte_count // PCM_SAMPLE_BYTES:,}，预期 {samples:,}）")


async def gatt(awaitable, label):
    try:
        return await asyncio.wait_for(awaitable, GATT_TIMEOUT)
    except (TimeoutError, asyncio.TimeoutError) as error:
        raise RecordingCheckError(f"{label}超时") from error


def audio_status(data):
    if len(data) != 16 or data[0] != 1:
        raise RecordingCheckError("录音状态包版本或长度无效")
    _, flags, count, _, latest_id, error = struct.unpack("<BBHIII", data)
    return flags, count, latest_id, error


def saved_recording_error(clip_id, error):
    return RecordingCheckError(f"设备报告录音错误 0x{error:x}。板上已保留录音编号 {clip_id}，可通过上位机导出。")


async def wait_for_clip(read_status, latest_id, previous_error, seconds):
    loop = asyncio.get_running_loop()
    started_at = loop.time()
    last_busy_at = None
    while loop.time() - started_at < seconds + 12:
        read_at = monotonic()
        flags, count, new_id, error = await read_status()
        if not flags & STATUS_AVAILABLE:
            raise RecordingCheckError("板载录音区不可用")
        if flags & STATUS_BUSY:
            last_busy_at = read_at
        elif new_id > latest_id:
            if error:
                raise saved_recording_error(new_id, error)
            return count, new_id, flags, last_busy_at
        elif last_busy_at is not None or (error and error != previous_error) or loop.time() - started_at >= 4:
            detail = f"（错误 0x{error:x}）" if error else ""
            raise RecordingCheckError(f"设备未保存新的录音{detail}")
        await asyncio.sleep(0.25)
    raise RecordingCheckError("等待设备录音和保存超时")


async def find_legacy_clip_size(exchange, count, clip_id):
    skip = 0
    while skip < count:
        listing = await exchange(struct.pack("<BH", 1, skip))
        if not listing or len(listing) > DIRECTORY_MAX_BYTES or len(listing) % DIRECTORY_ENTRY.size:
            raise RecordingCheckError("录音目录长度异常")
        for entry, size in DIRECTORY_ENTRY.iter_unpack(listing):
            if entry == clip_id:
                if not 0 < size <= MAX_CLIP_BYTES:
                    raise RecordingCheckError("录音文件长度异常")
                return size
        skip += len(listing) // DIRECTORY_ENTRY.size
    raise RecordingCheckError(f"录音目录找不到刚保存的编号 {clip_id}")


class NoseRecorder:
    def __init__(self, client, state, hardware, status):
        self.client = client
        self.characteristics = (state, hardware, status)
        self.loop = asyncio.get_running_loop()
        self.events = asyncio.Queue()
        self.subscriptions = []
        self.listening = False
        self.started_at = self.stopped_at = self.release_at = self.saved_at = None

    def notification(self, field):
        def callback(_characteristic, data):
            if self.listening:
                self.loop.call_soon_threadsafe(self.events.put_nowait, (self.loop.time(), field, bytes(data)))
        return callback

    async def __aenter__(self):
        self.listening = True
        try:
            for field, characteristic in zip(("state", "hardware", "status"), self.characteristics):
                self.subscriptions.append(characteristic)
                await gatt(self.client.start_notify(characteristic, self.notification(field)), "订阅鼻键录音诊断")
            raw_state, raw_hardware, raw_status = [await gatt(self.client.read_gatt_char(channel, use_cached=False),
                                                           "读取鼻键录音诊断") for channel in self.characteristics]
            self.state = parse_state(raw_state)
            self.hardware = parse_hardware(raw_hardware)
            self.status = audio_status(raw_status)
            self.validate()
            if self.state.flags & STATE_RECORDING or self.hardware.flags & NOSE_DOWN or self.status[0] & STATUS_BUSY:
                raise RecordingCheckError("开始前请结束录音并松开鼻键")
            self.base_presses = self.hardware.presses
            _, self.count, self.clip_id, self.initial_error = self.status
            self.armed_at = self.loop.time()
            return self
        except InputCheckError as error:
            await self.close()
            raise RecordingCheckError(str(error)) from error
        except BaseException:
            await self.close()
            raise

    async def __aexit__(self, *_exception):
        await self.close()

    async def close(self):
        self.listening = False
        for characteristic in reversed(self.subscriptions):
            if not self.client.is_connected:
                break
            try:
                await gatt(self.client.stop_notify(characteristic), "取消订阅鼻键录音诊断")
            except Exception:
                # check_ble disconnects the client when the check finishes.
                continue

    def validate(self):
        if self.state.flags & MOCK_PROFILE:
            raise RecordingCheckError("鼻键录音验收需要实物外设")
        if self.state.phase != 0 or self.state.flags & 0x18:
            raise RecordingCheckError("鼻键录音验收期间进入了引导、提醒或投喂状态")
        if self.hardware.flags & 0x05 != 0x05:
            raise RecordingCheckError("实体鼻键和 INMP441 必须均已初始化")
        if not self.status[0] & STATUS_AVAILABLE or self.status[0] & STATUS_USB_CAPTURE:
            raise RecordingCheckError("录音区未就绪或麦克风已被 USB 原声录音占用")

    @property
    def presses(self):
        return change(self.hardware.presses, self.base_presses, 16)

    async def receive(self, deadline):
        while (remaining := deadline - self.loop.time()) > 0:
            try:
                at, field, data = await asyncio.wait_for(self.events.get(), remaining)
            except (TimeoutError, asyncio.TimeoutError):
                break
            if at < self.armed_at:
                continue
            try:
                if field == "hardware":
                    self.hardware = parse_hardware(data)
                    if self.presses == 1 and not self.hardware.flags & NOSE_DOWN and self.release_at is None:
                        self.release_at = at
                elif field == "state":
                    self.state = parse_state(data)
                else:
                    self.status = audio_status(data)
                    flags, _, clip_id, _ = self.status
                    if flags & STATUS_RECORDING and self.started_at is None:
                        self.started_at = at
                    if (self.started_at is not None and self.stopped_at is None and
                            (flags & STATUS_STOPPING or not flags & STATUS_RECORDING)):
                        self.stopped_at = at
                    if not flags & STATUS_BUSY and clip_id > self.clip_id and self.saved_at is None:
                        self.saved_at = at
            except InputCheckError as error:
                raise RecordingCheckError(str(error)) from error
            self.validate()
            return True
        if not self.client.is_connected:
            raise RecordingCheckError("鼻键录音验收期间蓝牙断开")
        return False

    def require_recording(self):
        flags, _, latest_id, error = self.status
        if error or not flags & STATUS_RECORDING or flags & STATUS_STOPPING or latest_id != self.clip_id:
            raise RecordingCheckError("在提示停录前，板载录音已结束、开始保存或报告错误")

    async def capture(self, report, *, auto_stop=False):
        report("请在 20 秒内长按鼻键 1 秒开始录音，保持按住，等待提示。")
        deadline = self.armed_at + NOSE_START_TIMEOUT
        while await self.receive(deadline):
            _, _, latest_id, error = self.status
            if self.presses > 1 or latest_id != self.clip_id:
                raise RecordingCheckError("开始录音应由一次鼻键长按触发")
            if self.presses and error and error != self.initial_error:
                raise RecordingCheckError(f"板载录音报告错误 0x{error:x}")
            if self.started_at is not None:
                self.require_recording()
                deadline = min(deadline, self.started_at + NOSE_REPORT_DELAY)
                if self.presses == 1 and self.hardware.flags & NOSE_DOWN and self.state.flags & STATE_RECORDING:
                    break
        else:
            raise RecordingCheckError("未观察到长按鼻键并进入板载录音")

        if auto_stop:
            return await self.capture_to_limit(report)

        report("已确认开始录音。请对麦克风说话，等待停录提示。")
        hold_until = self.loop.time() + NOSE_MIN_RECORDING_TIME
        while await self.receive(hold_until):
            self.require_recording()
            if self.presses != 1 or not self.hardware.flags & NOSE_DOWN:
                raise RecordingCheckError("在停录提示前松开或再次按下了鼻键")

        stop_prompt_at = self.loop.time()
        report("现在请松开鼻键，在 10 秒内停止录音并保存。")
        while await self.receive(stop_prompt_at + NOSE_STOP_TIMEOUT):
            flags, count, clip_id, error = self.status
            if self.presses != 1 or (self.release_at is not None and self.release_at < stop_prompt_at):
                raise RecordingCheckError("应只按一次鼻键并在提示后松开")
            if error:
                if clip_id > self.clip_id and not flags & STATUS_BUSY:
                    raise saved_recording_error(clip_id, error)
                raise RecordingCheckError(f"板载录音报告错误 0x{error:x}")
            if self.saved_at is not None and self.release_at is None:
                if self.loop.time() - self.saved_at > NOSE_REPORT_DELAY:
                    raise RecordingCheckError("录音已保存，但未观察到松手停录")
                continue
            if (self.release_at is not None and clip_id > self.clip_id and not flags & STATUS_BUSY
                    and not self.hardware.flags & NOSE_DOWN and not self.state.flags & STATE_RECORDING):
                if count != self.count + 1 or self.release_at - self.saved_at > NOSE_REPORT_DELAY:
                    raise RecordingCheckError("未观察到与松手停录对应的新录音")
                return count, clip_id, flags, self.stopped_at - self.started_at
        raise RecordingCheckError("未观察到松手停录并保存新录音")

    async def capture_to_limit(self, report):
        report(f"已确认开始录音。请保持按住鼻键，等待 {NOSE_RECORDING_LIMIT:g} 秒自动停止并保存。")
        deadline = self.started_at + NOSE_RECORDING_LIMIT + NOSE_AUTO_SAVE_MARGIN
        while await self.receive(deadline):
            flags, count, clip_id, error = self.status
            if self.presses != 1 or not self.hardware.flags & NOSE_DOWN:
                raise RecordingCheckError("等待自动停录期间松手或收到了额外鼻键按压")
            if error:
                if clip_id > self.clip_id and not flags & STATUS_BUSY:
                    raise saved_recording_error(clip_id, error)
                raise RecordingCheckError(f"板载录音报告错误 0x{error:x}")
            if self.stopped_at is None:
                continue
            elapsed = self.stopped_at - self.started_at
            if elapsed < NOSE_RECORDING_LIMIT - NOSE_DURATION_MARGIN:
                raise RecordingCheckError(f"设备在 {elapsed:.2f} 秒时提前停止录音，请检查剩余录音空间")
            if elapsed > NOSE_RECORDING_LIMIT + NOSE_DURATION_MARGIN:
                raise RecordingCheckError(f"{elapsed:.2f} 秒后才收到自动停录状态，无法确认设备按时停录")
            if clip_id > self.clip_id and not flags & STATUS_BUSY and not self.state.flags & STATE_RECORDING:
                if count != self.count + 1:
                    raise RecordingCheckError("自动停录后新增的录音数量异常")
                # Verify the physical counter even if its final notification has not arrived yet.
                try:
                    packet = await gatt(self.client.read_gatt_char(self.characteristics[1], use_cached=False),
                                        "核对自动停录后的鼻键计数")
                    self.hardware = parse_hardware(packet)
                except InputCheckError as exc:
                    raise RecordingCheckError(str(exc)) from exc
                self.validate()
                if self.presses != 1 or not self.hardware.flags & NOSE_DOWN:
                    raise RecordingCheckError("等待自动停录期间松手或收到了额外鼻键按压")
                return count, clip_id, flags, elapsed
        raise RecordingCheckError("未观察到设备自动停录并保存新录音")


class WindowReader:
    def __init__(self, client, characteristic):
        self.client = client
        self.characteristic = characteristic
        self.loop = asyncio.get_running_loop()
        self.token = randbits(16)
        self.active = True
        self.pending = None

    async def subscribe(self):
        await gatt(self.client.start_notify(self.characteristic, self.notify), "订阅 0007 录音窗口")

    def notify(self, _characteristic, data):
        if self.active:
            self.loop.call_soon_threadsafe(self.receive, bytes(data))

    def receive(self, data):
        pending = self.pending
        if not self.active or not self.client.is_connected or pending is None or pending.done() or len(data) < 2:
            return
        token, = struct.unpack_from("<H", data)
        if token != self.token:
            return
        if len(data) < WINDOW_HEADER_BYTES:
            pending.set_result("0007 窗口通知头不完整")
            return
        offset, = struct.unpack_from("<H", data, 2)
        chunk = data[WINDOW_HEADER_BYTES:]
        if offset == 0xFFFF:
            pending.set_result("设备报告 0007 窗口读取失败")
        elif offset != len(self.window) or not 0 < len(chunk) <= self.length - len(self.window):
            pending.set_result("0007 窗口通知的偏移或数据长度不符")
        else:
            self.window.extend(chunk)
            if len(self.window) == self.length:
                pending.set_result(None)

    async def write_and_wait(self, request, pending):
        await self.client.write_gatt_char(self.characteristic, request, response=True)
        return await pending

    async def read_window(self, clip_id, size, offset):
        if not self.client.is_connected:
            raise RecordingCheckError("蓝牙在 0007 录音传输期间断开")
        self.token = (self.token + 1) & 0xFFFF
        self.length = min(WINDOW_BYTES, size - offset)
        self.window = bytearray()
        # A notification can reach the client before the GATT write response.
        pending = self.pending = self.loop.create_future()
        request = struct.pack("<BIIH", 2, clip_id, offset, self.token)
        try:
            error = await asyncio.wait_for(self.write_and_wait(request, pending), GATT_TIMEOUT)
            if error is not None:
                raise RecordingCheckError(f"{error}（文件偏移 {offset}）")
            if not self.client.is_connected:
                raise RecordingCheckError("蓝牙在 0007 录音传输期间断开")
            return self.window
        except (TimeoutError, asyncio.TimeoutError) as error:
            if not self.client.is_connected:
                raise RecordingCheckError("蓝牙在 0007 录音传输期间断开") from error
            raise RecordingCheckError(f"等待 0007 窗口超时（文件偏移 {offset}）") from error
        finally:
            self.pending = None
            if not pending.done():
                pending.cancel()

    async def close(self):
        self.active = False
        if self.client.is_connected:
            try:
                await gatt(self.client.stop_notify(self.characteristic), "取消订阅 0007 录音窗口")
            except Exception:
                # The caller closes the BLE connection after the acceptance run.
                pass


class RecordingTransfer:
    def __init__(self, client, service, uuid_stem, transfer_mode):
        self.client = client
        self.status = service.get_characteristic(f"{uuid_stem}0005")
        self.transfer = service.get_characteristic(f"{uuid_stem}0006")
        self.directory_version = service.get_characteristic(f"{uuid_stem}0014")
        self.mic_faults = service.get_characteristic(f"{uuid_stem}000c")
        self.mic_capture_supported = None
        if self.status is None or self.transfer is None:
            raise RecordingCheckError("固件未提供板载录音验收所需的 GATT 特征")
        self.windows = None
        self.read_chunk = self.read_block
        if transfer_mode == "window":
            stream = service.get_characteristic(f"{uuid_stem}0007")
            if stream is None:
                raise RecordingCheckError("固件未提供 0007 录音窗口特征")
            self.windows = WindowReader(client, stream)
            self.read_chunk = self.windows.read_window

    async def read_status(self):
        data = await gatt(self.client.read_gatt_char(self.status, use_cached=False), "读取录音状态")
        return audio_status(data)

    async def read_capturing(self, state):
        if self.mic_faults is not None:
            data = await gatt(self.client.read_gatt_char(self.mic_faults, use_cached=False), "读取 000C 采集状态")
            if len(data) != 15 or data[0] != 1 or data[1] & ~0x07:
                raise RecordingCheckError("000C 采集状态格式无效")
            supported = bool(data[1] & MIC_BOARD_CAPTURE_SUPPORTED)
            capturing = bool(data[1] & MIC_BOARD_CAPTURING)
            if capturing and not supported:
                raise RecordingCheckError("000C 采集状态缺少对应能力位")
            if self.mic_capture_supported is not None and supported != self.mic_capture_supported:
                raise RecordingCheckError("000C 采集能力在同一连接中发生变化")
            self.mic_capture_supported = supported
            if supported:
                return capturing
        return legacy_capturing_output(state)

    async def exchange(self, request):
        await gatt(self.client.write_gatt_char(self.transfer, request, response=True), "请求录音数据")
        return await gatt(self.client.read_gatt_char(self.transfer, use_cached=False), "读取录音数据")

    async def read_clip_size(self, count, clip_id):
        if not 0 < clip_id <= 0xFFFFFFFF:
            raise RecordingCheckError("待查录音编号超出范围")
        if self.directory_version is None:
            return await find_legacy_clip_size(self.exchange, count, clip_id)
        try:
            version = await gatt(self.client.read_gatt_char(self.directory_version, use_cached=False),
                                 "读取录音目录能力 0014")
        except Exception as error:
            raise RecordingCheckError(f"读取录音目录能力 0014 失败。{error}") from error
        if version != b"\x01":
            raise RecordingCheckError("录音目录能力 0014 版本或长度无效（预期 v1）")

        after_id = clip_id - 1
        try:
            listing = await self.exchange(struct.pack("<BI", 8, after_id))
        except Exception as error:
            raise RecordingCheckError(f"按编号读取录音目录失败（录音 {clip_id}）。{error}") from error
        if len(listing) > DIRECTORY_MAX_BYTES or len(listing) % DIRECTORY_ENTRY.size:
            raise RecordingCheckError("按编号读取的录音目录长度异常")
        entries = tuple(DIRECTORY_ENTRY.iter_unpack(listing))
        previous_id = after_id
        for entry_id, size in entries:
            if entry_id <= previous_id:
                raise RecordingCheckError("录音目录编号超出游标范围或未严格递增")
            if not 0 < size <= MAX_CLIP_BYTES:
                raise RecordingCheckError("录音目录文件长度异常")
            previous_id = entry_id
        if not entries or entries[0][0] != clip_id:
            raise RecordingCheckError(f"录音目录找不到录音编号 {clip_id}")
        return entries[0][1]

    async def read_block(self, clip_id, size, offset):
        block = await self.exchange(struct.pack("<BII", 2, clip_id, offset))
        if not 0 < len(block) <= min(512, size - offset):
            raise RecordingCheckError("录音数据块长度异常")
        return block

    async def read_metadata(self, clip_id, flags):
        metadata = await self.exchange(struct.pack("<BI", 6 if flags & 0x40 else 3, clip_id))
        if len(metadata) not in (9, 12):
            raise RecordingCheckError("缺少有效录音时长信息")
        return bytes(metadata)

    async def read_fingerprint(self, clip_id, size):
        try:
            data = await self.exchange(struct.pack("<BI", 7, clip_id))
        except Exception as error:
            # Older firmware may reject the GATT request instead of returning an empty result.
            raise RecordingCheckError(f"读取录音 {clip_id} 的 SHA-256 指纹失败，旧版固件可能不支持该查询。{error}") from error
        if not data:
            raise RecordingCheckError(f"设备未提供录音 {clip_id} 的 SHA-256 指纹。旧版固件可能不支持，或该段指纹未保存。")
        if len(data) != FINGERPRINT_BYTES:
            raise RecordingCheckError(f"录音 {clip_id} 的 SHA-256 指纹响应长度异常（预期 {FINGERPRINT_BYTES} 字节）")
        version, returned_id, returned_size = FINGERPRINT_HEADER.unpack_from(data)
        if version != 1:
            raise RecordingCheckError(f"录音 {clip_id} 的 SHA-256 指纹版本无效（预期 v1）")
        if returned_id != clip_id or returned_size != size:
            raise RecordingCheckError(f"录音 {clip_id} 的 SHA-256 指纹对应的编号或大小与目录不符")
        return bytes(data[FINGERPRINT_HEADER.size:])


async def read_audio(read_chunk, clip_id, size, *, offset=0, until=None):
    end = size if until is None else until
    content = bytearray()
    while offset < end:
        chunk = await read_chunk(clip_id, size, offset)
        part = chunk[:end - offset]
        content.extend(part)
        offset += len(part)
    return content


async def resume_recording(reconnect, uuid_stem, transfer_mode, clip_id, size, metadata, content, *, fingerprint, report):
    offset = len(content)
    report(f"已接收 {offset:,} 字节，断开蓝牙后重连同一设备。")
    async with reconnect() as (client, service):
        source = RecordingTransfer(client, service, uuid_stem, transfer_mode)
        flags, count, _, _ = await source.read_status()
        if not flags & STATUS_AVAILABLE or flags & STATUS_BUSY:
            raise RecordingCheckError("重连后录音区未就绪或仍在录音和保存")
        listed_size = await source.read_clip_size(count, clip_id)
        if listed_size != size or await source.read_metadata(clip_id, flags) != metadata:
            raise RecordingCheckError(f"重连后录音 {clip_id} 的大小或元数据有变化")
        verified_identity = "和已接收内容"
        if fingerprint is not None:
            if await source.read_fingerprint(clip_id, size) != fingerprint:
                raise RecordingCheckError(f"重连后录音 {clip_id} 的 SHA-256 指纹有变化")
            verified_identity = "和 SHA-256 指纹"
        elif await read_audio(source.read_block, clip_id, size, until=offset) != content:
            raise RecordingCheckError(f"重连后录音 {clip_id} 的已接收内容有变化")
        report(f"已核对录音 {clip_id} 的目录、元数据{verified_identity}，从字节偏移 {offset:,} 继续下载。")
        try:
            if source.windows is not None:
                await source.windows.subscribe()
            content.extend(await read_audio(source.read_chunk, clip_id, size, offset=offset))
        finally:
            if source.windows is not None:
                await source.windows.close()


def legacy_capturing_output(state):
    # Older apps signal the first captured packet by switching to full white halo.
    return state[6:10] == bytes((100, 255, 255, 255))


async def recording_boot(client, service, uuid_stem):
    observation = service.get_characteristic(f"{uuid_stem}000a")
    if observation is None:
        raise RecordingCheckError("录音验收需要 000A 启动标识")
    packet = await gatt(client.read_gatt_char(observation, use_cached=False), "读取 000A 启动标识")
    if len(packet) != 16 or packet[0] != 1:
        raise RecordingCheckError("000A 启动标识格式无效")
    return bytes(packet[2:10])


class RecordingStandbyCheck:
    def __init__(self, source, state, service, uuid_stem):
        self.source = source
        self.state = state
        self.diagnostic = service.get_characteristic(f"{uuid_stem}0004")
        if self.diagnostic is None:
            raise RecordingCheckError("录音待机验收需要 0004 麦克风诊断")

    async def read_state(self):
        raw = await gatt(self.source.client.read_gatt_char(self.state, use_cached=False), "读取 0002 录音状态")
        try:
            state = parse_state(raw)
        except InputCheckError as error:
            raise RecordingCheckError(str(error)) from error
        if state.flags & MOCK_PROFILE:
            raise RecordingCheckError("录音待机验收需要真实设备")
        return state, raw

    async def read_samples(self):
        packet = await gatt(self.source.client.read_gatt_char(self.diagnostic, use_cached=False), "读取 0004 采样计数")
        try:
            hardware = parse_hardware(packet)
        except InputCheckError as error:
            raise RecordingCheckError(str(error)) from error
        if not hardware.flags & 1:
            raise RecordingCheckError("0004 麦克风诊断未就绪")
        return hardware.samples

    async def check_quiet(self, *, settling_after_save=False):
        state, _ = await self.read_state()
        activity = IDLE_ACTIVITY_FLAGS & ~STATE_RECORDING if settling_after_save else IDLE_ACTIVITY_FLAGS
        if state.phase != 0 or state.flags & activity:
            raise RecordingCheckError("录音待机验收需要保持设备空闲，请停止其他交互")
        return state.flags

    async def observe_standby_through(self, until):
        while True:
            flags = await self.check_quiet()
            if not flags & MIC_STANDBY_FLAG:
                raise RecordingCheckError("核对待机采样时，麦克风已唤醒")
            remaining = until - monotonic()
            if remaining <= 0:
                return
            await asyncio.sleep(min(STANDBY_POLL_SECONDS, remaining))

    async def stable_standby(self, *, saved_between=None):
        if saved_between is None:
            earliest = latest = monotonic()
        else:
            earliest, latest = saved_between
        last_awake_at = None
        minimum = EXPECTED_STANDBY_SECONDS - TIMING_TOLERANCE
        while True:
            read_at = monotonic()
            settling = saved_between is not None and read_at - latest < 1
            flags = await self.check_quiet(settling_after_save=settling)
            asleep_at = monotonic()
            if asleep_at - earliest > STANDBY_WAIT_SECONDS:
                raise RecordingCheckError(f"未能确认麦克风在 {STANDBY_WAIT_SECONDS} 秒内进入待机")
            if flags & MIC_STANDBY_FLAG:
                if saved_between is not None:
                    if asleep_at - earliest < minimum:
                        raise RecordingCheckError("保存后过早进入麦克风待机")
                    # A slow GATT read can straddle the expected transition. Use a confirmed awake
                    # read after the lower bound, not just the receipt time of the first asleep read.
                    if last_awake_at is None or last_awake_at - latest < minimum:
                        raise RecordingCheckError(
                            f"BLE 回报的时间证据不足，无法确认保存后约 {EXPECTED_STANDBY_SECONDS} 秒进入待机")
                break
            last_awake_at = read_at
            await asyncio.sleep(STANDBY_POLL_SECONDS)
        await self.observe_standby_through(asleep_at + DIAGNOSTIC_SETTLE_SECONDS)
        first = await self.read_samples()
        await self.observe_standby_through(monotonic() + 2)
        if await self.read_samples() != first:
            raise RecordingCheckError("设备回报麦克风待机，但采样计数仍在增加")
        await self.observe_standby_through(monotonic())
        return asleep_at - latest

    async def capture_is_active(self, initial_count, latest_id, initial_error):
        state, raw = await self.read_state()
        flags, count, clip_id, error = await self.source.read_status()
        if (not flags & STATUS_AVAILABLE or flags & (STATUS_STOPPING | STATUS_USB_CAPTURE) or
                (count, clip_id) != (initial_count, latest_id) or (error and error != initial_error) or
                state.phase != 0 or state.flags & (IDLE_ACTIVITY_FLAGS & ~STATE_RECORDING)):
            raise RecordingCheckError("未能持续确认本次板载录音")
        active = bool(flags & STATUS_RECORDING and state.flags & STATE_RECORDING) and await self.source.read_capturing(raw)
        if active and state.flags & MIC_STANDBY_FLAG:
            raise RecordingCheckError("录音仍在采集时，麦克风提前进入待机")
        return active

    async def observe_capture(self, initial_count, latest_id, initial_error, report):
        deadline = monotonic() + RECORDING_START_TIMEOUT
        while True:
            active = await self.capture_is_active(initial_count, latest_id, initial_error)
            captured_at = monotonic()
            if captured_at > deadline:
                raise RecordingCheckError("未能在时限内观察到实际录音采集")
            if active:
                break
            await asyncio.sleep(STANDBY_POLL_SECONDS)

        report("麦克风已唤醒并开始采集，稍后核对录音期间的采样计数。")
        # Leave time for both reads before automatic stop and for the diagnostic cache to update.
        next_sample = captured_at + RECORDING_SAMPLE_AT_SECONDS + DIAGNOSTIC_SETTLE_SECONDS
        samples = []
        while len(samples) < 2:
            await asyncio.sleep(STANDBY_POLL_SECONDS)
            if not await self.capture_is_active(initial_count, latest_id, initial_error):
                raise RecordingCheckError("录音在取得两次晚段采样前退出采集")
            if monotonic() >= next_sample:
                samples.append(await self.read_samples())
                next_sample = monotonic() + 1
        if not await self.capture_is_active(initial_count, latest_id, initial_error):
            raise RecordingCheckError("读取晚段采样时，录音已经结束")
        if samples[0] == samples[1]:
            raise RecordingCheckError("麦克风采样计数在录音期间未继续增加")
        return captured_at


async def wait_offline_until(deadline):
    await asyncio.sleep(max(0, deadline - monotonic()))


async def record_offline(source, state, control, seconds, latest_id, initial_error, report):
    client = source.client
    started_at = monotonic()
    await gatt(client.write_gatt_char(control, struct.pack("<BBH", 1, 9, seconds), response=True), "开始录音")
    disconnect_deadline = started_at + seconds - OFFLINE_CAPTURE_MARGIN
    observe_until = min(disconnect_deadline, monotonic() + 5)
    while monotonic() < observe_until:
        live = await gatt(client.read_gatt_char(state, use_cached=False), "读取采集反馈")
        if len(live) != 17 or live[0] != 1 or live[10] & MOCK_PROFILE:
            raise RecordingCheckError("离线录音验收需要有效的 0002 实物状态")
        flags, _, observed_id, error = await source.read_status()
        if (not flags & STATUS_AVAILABLE or flags & (STATUS_STOPPING | STATUS_USB_CAPTURE) or observed_id != latest_id
                or (error and error != initial_error)):
            raise RecordingCheckError("断开前未能确认本次录音正在采集")
        if (flags & STATUS_RECORDING and live[1] == 0 and live[10] & STATE_RECORDING and
                await source.read_capturing(live)):
            captured_at = monotonic()
            if captured_at < disconnect_deadline:
                break
        await asyncio.sleep(0.1)
    else:
        raise RecordingCheckError("断开前未能在录音时限内观察到采集状态")

    report("已确认设备正在采集，断开 BLE，让录音在离线状态下自行结束和保存。")
    if not client.is_connected:
        raise RecordingCheckError("采集确认后连接已提前断开，无法验证断开时机")
    await gatt(client.disconnect(), "断开采集中的 BLE 连接")
    if client.is_connected or monotonic() >= disconnect_deadline:
        raise RecordingCheckError("未能确认在仍有至少 1 秒录音时断开 BLE")
    await wait_offline_until(captured_at + seconds + OFFLINE_SAVE_GRACE)
    if client.is_connected:
        raise RecordingCheckError("原 BLE 连接在计划重连前已恢复，无法确认离线录制")


async def verify_recording(client, service, uuid_stem, seconds, output, *, ffmpeg=None, transfer_mode="block",
                           report=print, reconnect=None, offline_reconnect=None, require_fingerprint=False,
                           nose_auto_stop=False, record_standby_test=False):
    if transfer_mode not in ("block", "window"):
        raise RecordingCheckError("未知的录音验收传输方式")
    state = service.get_characteristic(f"{uuid_stem}0002")
    nose_mode = seconds is None
    if nose_auto_stop and not nose_mode:
        raise RecordingCheckError("自动停录验收需要从实体鼻键开始")
    if offline_reconnect is not None and (nose_mode or seconds < MIN_OFFLINE_RECORDING_SECONDS or reconnect is not None):
        raise RecordingCheckError(f"离线录音验收需要至少 {MIN_OFFLINE_RECORDING_SECONDS} 秒的自动录音，且不能同时测试下载续传")
    if record_standby_test and (nose_mode or seconds < MIN_STANDBY_RECORDING_SECONDS or offline_reconnect is not None):
        raise RecordingCheckError(f"录音待机验收需要至少 {MIN_STANDBY_RECORDING_SECONDS} 秒的在线自动录音")
    command_or_diagnostics = service.get_characteristic(f"{uuid_stem}{'0004' if nose_mode else '0001'}")
    if state is None or command_or_diagnostics is None:
        raise RecordingCheckError("固件未提供板载录音验收所需的 GATT 特征")
    if output.exists():
        raise RecordingCheckError(f"输出文件已存在：{output}")
    source = RecordingTransfer(client, service, uuid_stem, transfer_mode)

    if not nose_mode:
        current = await gatt(client.read_gatt_char(state, use_cached=False), "读取当前状态")
        if len(current) != 17 or current[0] != 1 or current[1] != 0 or current[10] & 0x30:
            raise RecordingCheckError("板载录音验收需要设备处于待机")
        flags, initial_count, latest_id, error = await source.read_status()
        if not flags & STATUS_AVAILABLE or flags & (STATUS_BUSY | STATUS_USB_CAPTURE):
            raise RecordingCheckError("录音区未就绪或仍在录音和保存")

    async with AsyncExitStack() as links:
        if offline_reconnect is not None:
            if current[10] & MOCK_PROFILE or await source.read_capturing(current):
                raise RecordingCheckError("离线录音验收需要空闲的真实设备，请松开玩具")
            address = client.address.casefold()
            boot = await recording_boot(client, service, uuid_stem)
            await record_offline(source, state, command_or_diagnostics, seconds, latest_id, error, report)
            new_client, new_service = await links.enter_async_context(offline_reconnect())
            if new_client is client or new_client.address.casefold() != address:
                raise RecordingCheckError("离线录音验收未重新连接原地址的设备")
            if await recording_boot(new_client, new_service, uuid_stem) != boot:
                raise RecordingCheckError("原设备在离线录音期间重启，无法确认连续录制")
            source = RecordingTransfer(new_client, new_service, uuid_stem, transfer_mode)
            flags, count, clip_id, error = await source.read_status()
            if not flags & STATUS_AVAILABLE or flags & (STATUS_BUSY | STATUS_USB_CAPTURE):
                raise RecordingCheckError("重连后录音区未就绪或录音尚未离线保存")
            if count != initial_count + 1 or clip_id <= latest_id:
                raise RecordingCheckError("重连后未找到唯一新增的板载录音")
            if error:
                raise saved_recording_error(clip_id, error)
            report(f"已确认同一设备及启动标识，离线后新增录音 {clip_id}。")
        try:
            if source.windows is not None:
                await source.windows.subscribe()
            if nose_mode:
                async with NoseRecorder(client, state, command_or_diagnostics, source.status) as recorder:
                    try:
                        count, clip_id, flags, elapsed = await recorder.capture(report, auto_stop=nose_auto_stop)
                    except (RecordingCheckError, asyncio.CancelledError):
                        if recorder.started_at is not None and recorder.status[0] & STATUS_RECORDING:
                            report("如果设备仍在录音，请松开鼻键结束。")
                        raise
            elif offline_reconnect is None:
                standby = RecordingStandbyCheck(source, state, service, uuid_stem) if record_standby_test else None
                if standby is not None:
                    if await source.read_capturing(current):
                        raise RecordingCheckError("录音待机验收开始前，设备仍在采集")
                    boot = await recording_boot(client, service, uuid_stem)
                    report("保持设备空闲，等麦克风进入待机并核对采样计数。")
                    await standby.stable_standby()
                    current_status = await source.read_status()
                    if current_status != (flags, initial_count, latest_id, error):
                        raise RecordingCheckError("等待麦克风待机期间，设备录音状态发生变化")
                report(f"开始录制 {seconds} 秒板载录音。")
                await gatt(client.write_gatt_char(command_or_diagnostics, struct.pack("<BBH", 1, 9, seconds), response=True),
                           "开始录音")
                remaining_seconds = seconds
                if standby is not None:
                    captured_at = await standby.observe_capture(initial_count, latest_id, error, report)
                    remaining_seconds = max(0, seconds - (monotonic() - captured_at))
                count, clip_id, flags, last_busy_at = await wait_for_clip(source.read_status, latest_id, error,
                                                                         remaining_seconds)
                if standby is not None:
                    saved_at = monotonic()
                    if count != initial_count + 1 or flags & STATUS_USB_CAPTURE:
                        raise RecordingCheckError("录音待机验收未找到唯一新增的板载录音")
                    if last_busy_at is None:
                        raise RecordingCheckError("缺少保存前的录音回报，无法确认待机时机")
                    report("已确认录音期间持续采样，录音已保存，等待恢复待机。")
                    elapsed = await standby.stable_standby(saved_between=(last_busy_at, saved_at))
                    if await recording_boot(client, service, uuid_stem) != boot:
                        raise RecordingCheckError("录音待机验收期间设备重启")
                    if await source.read_status() != (flags, count, clip_id, 0):
                        raise RecordingCheckError("保存后等待麦克风待机期间，设备录音状态发生变化")
                    report(f"保存后 {elapsed:.2f} 秒进入麦克风待机，采样计数保持稳定。")
            size = await source.read_clip_size(count, clip_id)
            metadata = await source.read_metadata(clip_id, flags)
            samples, rate = struct.unpack_from("<II", metadata)
            if rate != SAMPLE_RATE or (not nose_mode and samples != seconds * SAMPLE_RATE):
                raise RecordingCheckError(f"录音样本数或采样率异常（{samples} 样本，{rate} Hz）")
            if nose_mode:
                duration = samples / SAMPLE_RATE
                if nose_auto_stop:
                    if samples != NOSE_RECORDING_LIMIT * SAMPLE_RATE:
                        raise RecordingCheckError(f"自动停录保存了 {duration:.2f} 秒，预期 {NOSE_RECORDING_LIMIT:g} 秒")
                    report(f"观察到长按开始并自动停录，现在可以松开鼻键。设备已保存 {duration:g} 秒录音。")
                elif (samples % OPUS_FRAME_SAMPLES or not 1 <= duration < NOSE_RECORDING_LIMIT
                      or abs(duration - elapsed) > NOSE_DURATION_MARGIN):
                    raise RecordingCheckError(f"录音时长 {duration:.2f} 秒与松手停录的观测不符")
                else:
                    report(f"观察到长按开始、松手停录，板载录音时长 {duration:.2f} 秒。")

            fingerprint = (await source.read_fingerprint(clip_id, size)
                           if require_fingerprint or offline_reconnect is not None else None)
            method = "0007 窗口通知" if source.windows is not None else "0006 分块读取"
            report(f"通过 BLE {method}下载录音 {clip_id}，共 {size:,} 字节。")
            if reconnect is None:
                content = await read_audio(source.read_chunk, clip_id, size)
            else:
                content = bytearray(await source.read_chunk(clip_id, size, 0))
                if len(content) == size:
                    raise RecordingCheckError(f"录音 {clip_id} 已在首次读取中收齐。请录制较长一段后重新验收续传。")
        finally:
            if source.windows is not None:
                await source.windows.close()
    if reconnect is not None:
        await resume_recording(reconnect, uuid_stem, transfer_mode, clip_id, size, metadata, content,
                               fingerprint=fingerprint, report=report)
    if fingerprint is not None and sha256(content).digest() != fingerprint:
        raise RecordingCheckError(f"下载录音 {clip_id} 的完整文件与设备返回的 SHA-256 指纹不符")
    verify_ogg(content, samples)
    if ffmpeg is not None:
        await asyncio.to_thread(verify_decoded_audio, ffmpeg, content, samples)
    output.parent.mkdir(parents=True, exist_ok=True)
    file = output.open("xb")
    try:
        with file:
            file.write(content)
    except OSError:
        output.unlink(missing_ok=True)
        raise
    if fingerprint is not None:
        report(f"已核对录音 {clip_id} 的完整文件 SHA-256 指纹。")
    if ffmpeg is not None:
        report(f"已核对 Ogg CRC、结束页并经 FFmpeg 解码确认 {samples:,} 个实际样本。")
    else:
        report(f"已核对 Ogg CRC、结束页及容器声明的 {samples:,} 个样本。未找到可用 FFmpeg，仅验收传输与容器。")
    report(f"文件已保存到 {output.resolve()}。")
