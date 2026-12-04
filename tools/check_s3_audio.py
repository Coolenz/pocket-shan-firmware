"""Record and verify a new board Opus file over one BLE connection."""

import asyncio
import struct


SAMPLE_RATE = 48_000
MAX_CLIP_BYTES = 6 * 1024 * 1024
GATT_TIMEOUT = 8
STATUS_AVAILABLE = 1
STATUS_BUSY = 2 | 4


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
    stream = final_samples = None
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
        if sequence != page or serial != stream or bool(flags & 2) != (page == 0):
            raise RecordingCheckError("Ogg 页序号或流标识有误")
        if flags & 4:
            if end != len(content):
                raise RecordingCheckError("Ogg 结束页之后仍有数据")
            final_samples = granule
        crc = 0
        for index in range(offset, end):
            byte = 0 if offset + 22 <= index < offset + 26 else content[index]
            crc = ((crc << 8) & 0xFFFFFFFF) ^ OGG_CRC_TABLE[(crc >> 24) ^ byte]
        if crc != expected_crc:
            raise RecordingCheckError(f"Ogg 第 {page + 1} 页 CRC 不匹配")
        offset = end
        page += 1
    if page < 3 or final_samples != samples:
        raise RecordingCheckError("Ogg 缺少完整结束页或末页样本数与录音时长不符")


async def gatt(awaitable, label):
    try:
        return await asyncio.wait_for(awaitable, GATT_TIMEOUT)
    except TimeoutError as error:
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


async def verify_recording(client, service, uuid_stem, seconds, output, *, report=print):
    control, state, status, transfer = (
        service.get_characteristic(f"{uuid_stem}{number:04x}") for number in (1, 2, 5, 6)
    )
    if any(characteristic is None for characteristic in (control, state, status, transfer)):
        raise RecordingCheckError("固件未提供板载录音验收所需的 GATT 特征")
    if output.exists():
        raise RecordingCheckError(f"输出文件已存在：{output}")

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

    report(f"通过 BLE 下载录音 {clip_id}，共 {size:,} 字节。")
    content = bytearray()
    while len(content) < size:
        block = await exchange(struct.pack("<BII", 2, clip_id, len(content)))
        if not 0 < len(block) <= min(512, size - len(content)):
            raise RecordingCheckError("录音数据块长度异常")
        content.extend(block)
    verify_ogg(content, samples)
    output.parent.mkdir(parents=True, exist_ok=True)
    file = output.open("xb")
    try:
        with file:
            file.write(content)
    except OSError:
        output.unlink(missing_ok=True)
        raise
    report(f"已核对 Ogg CRC、结束页及 {samples:,} 个样本，文件已保存到 {output.resolve()}。")
