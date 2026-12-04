"""Record and verify a new board Opus file over one BLE connection."""

import asyncio
import io
from pathlib import Path
from secrets import randbits
import shutil
import struct
import subprocess
import wave


SAMPLE_RATE = 48_000
MAX_CLIP_BYTES = 6 * 1024 * 1024
GATT_TIMEOUT = 8
DECODE_TIMEOUT = 20
PCM_SAMPLE_BYTES = 2
WAV_OUTPUT_MARGIN = 64 * 1024
STATUS_AVAILABLE = 1
STATUS_BUSY = 2 | 4
WINDOW_BYTES = 4096
WINDOW_HEADER_BYTES = 4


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


async def wait_for_clip(read_status, latest_id, previous_error, seconds):
    loop = asyncio.get_running_loop()
    started_at = loop.time()
    captured = False
    while loop.time() - started_at < seconds + 12:
        flags, count, new_id, error = await read_status()
        if not flags & STATUS_AVAILABLE:
            raise RecordingCheckError("板载录音区不可用")
        if flags & STATUS_BUSY:
            captured = True
        elif new_id > latest_id:
            return count, new_id, flags
        elif captured or (error and error != previous_error) or loop.time() - started_at >= 4:
            detail = f"（错误 0x{error:x}）" if error else ""
            raise RecordingCheckError(f"设备未保存新的录音{detail}")
        await asyncio.sleep(0.25)
    raise RecordingCheckError("等待设备录音和保存超时")


async def find_clip_size(exchange, count, clip_id):
    skip = 0
    while skip < count:
        listing = await exchange(struct.pack("<BH", 1, skip))
        if not listing or len(listing) > 512 or len(listing) % 8:
            raise RecordingCheckError("录音目录长度异常")
        for entry, size in struct.iter_unpack("<II", listing):
            if entry == clip_id:
                if not 0 < size <= MAX_CLIP_BYTES:
                    raise RecordingCheckError("录音文件长度异常")
                return size
        skip += len(listing) // 8
    raise RecordingCheckError(f"录音目录找不到刚保存的编号 {clip_id}")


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

    async def read(self, clip_id, size):
        content = bytearray()
        while len(content) < size:
            if not self.client.is_connected:
                raise RecordingCheckError("蓝牙在 0007 录音传输期间断开")
            offset = len(content)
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
                content.extend(self.window)
            except (TimeoutError, asyncio.TimeoutError) as error:
                if not self.client.is_connected:
                    raise RecordingCheckError("蓝牙在 0007 录音传输期间断开") from error
                raise RecordingCheckError(f"等待 0007 窗口超时（文件偏移 {offset}）") from error
            finally:
                self.pending = None
                if not pending.done():
                    pending.cancel()
        return content

    async def close(self):
        self.active = False
        if self.client.is_connected:
            try:
                await gatt(self.client.stop_notify(self.characteristic), "取消订阅 0007 录音窗口")
            except Exception:
                # The caller closes the BLE connection after the acceptance run.
                pass


async def verify_recording(client, service, uuid_stem, seconds, output, *, ffmpeg=None, transfer_mode="block", report=print):
    if transfer_mode not in ("block", "window"):
        raise RecordingCheckError("未知的录音验收传输方式")
    control, state, status, transfer = (
        service.get_characteristic(f"{uuid_stem}{number:04x}") for number in (1, 2, 5, 6)
    )
    if any(characteristic is None for characteristic in (control, state, status, transfer)):
        raise RecordingCheckError("固件未提供板载录音验收所需的 GATT 特征")
    if output.exists():
        raise RecordingCheckError(f"输出文件已存在：{output}")
    windows = None
    if transfer_mode == "window":
        stream = service.get_characteristic(f"{uuid_stem}0007")
        if stream is None:
            raise RecordingCheckError("固件未提供 0007 录音窗口特征")
        windows = WindowReader(client, stream)

    async def read_status():
        data = await gatt(client.read_gatt_char(status, use_cached=False), "读取录音状态")
        if len(data) != 16 or data[0] != 1:
            raise RecordingCheckError("录音状态包版本或长度无效")
        _, flags, count, _, latest_id, error = struct.unpack("<BBHIII", data)
        return flags, count, latest_id, error

    async def exchange(request):
        await gatt(client.write_gatt_char(transfer, request, response=True), "请求录音数据")
        return await gatt(client.read_gatt_char(transfer, use_cached=False), "读取录音数据")

    current = await gatt(client.read_gatt_char(state, use_cached=False), "读取当前状态")
    if len(current) != 17 or current[0] != 1 or current[1] != 0 or current[10] & 0x30:
        raise RecordingCheckError("板载录音验收需要设备处于待机")
    flags, _, latest_id, error = await read_status()
    if not flags & STATUS_AVAILABLE or flags & STATUS_BUSY:
        raise RecordingCheckError("录音区未就绪或仍在录音和保存")

    try:
        if windows is not None:
            await windows.subscribe()
        report(f"开始录制 {seconds} 秒板载录音。")
        await gatt(client.write_gatt_char(control, struct.pack("<BBH", 1, 9, seconds), response=True), "开始录音")
        count, clip_id, flags = await wait_for_clip(read_status, latest_id, error, seconds)
        size = await find_clip_size(exchange, count, clip_id)
        metadata = await exchange(struct.pack("<BI", 6 if flags & 0x40 else 3, clip_id))
        if len(metadata) not in (9, 12):
            raise RecordingCheckError("缺少有效录音时长信息")
        samples, rate = struct.unpack_from("<II", metadata)
        if rate != SAMPLE_RATE or samples != seconds * SAMPLE_RATE:
            raise RecordingCheckError(f"录音样本数或采样率异常（{samples} 样本，{rate} Hz）")

        if windows is not None:
            report(f"通过 BLE 0007 窗口通知下载录音 {clip_id}，共 {size:,} 字节。")
            content = await windows.read(clip_id, size)
        else:
            report(f"通过 BLE 0006 分块读取下载录音 {clip_id}，共 {size:,} 字节。")
            content = bytearray()
            while len(content) < size:
                block = await exchange(struct.pack("<BII", 2, clip_id, len(content)))
                if not 0 < len(block) <= min(512, size - len(content)):
                    raise RecordingCheckError("录音数据块长度异常")
                content.extend(block)
    finally:
        if windows is not None:
            await windows.close()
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
    if ffmpeg is not None:
        report(f"已核对 Ogg CRC、结束页并经 FFmpeg 解码确认 {samples:,} 个实际样本。")
    else:
        report(f"已核对 Ogg CRC、结束页及容器声明的 {samples:,} 个样本。未找到可用 FFmpeg，仅验收传输与容器。")
    report(f"文件已保存到 {output.resolve()}。")
