"""Record ten seconds of PCM from the ESP32-S3 microphone over USB."""

import argparse
from io import BytesIO
from pathlib import Path
import re
import time
import wave

if __package__:
    from .usb_ota import OtaError, OtaPort, _open_selected, expect, open_port, read_reply, write_payload
else:
    from usb_ota import OtaError, OtaPort, _open_selected, expect, open_port, read_reply, write_payload


SECONDS = 10
BLOCK_SAMPLES = 960
READY_TIMEOUTS = (SECONDS + 2, 4)
NO_OTA_TARGET = b"UOTA ERROR ESP_ERR_NOT_FOUND"
READY_REPLY = re.compile(rb"UOTA INFO 1 [a-zA-Z0-9_-]{1,16} [0-9]{1,10} [a-fA-F0-9]{64}"
                         rb"(?: (?P<recovery>RECOVERY_(?:BSP|APP|VERIFY)))?\r?\n|" + NO_OTA_TARGET + rb"\r?\n")
RECORD_ERRORS = {
    "UOTA ERROR MIC_BUSY": "麦克风正在录音。请等待当前录音结束后重试。",
    "UOTA ERROR ESP_ERR_INVALID_STATE": "麦克风暂不可用。如正在录音，请等待结束后重试。",
    "UOTA ERROR ESP_ERR_NOT_SUPPORTED": "设备当前不支持 USB 原声录音。请确认设备已正常启动。",
}


def recording_format(reply):
    fields = reply.split()
    if len(fields) not in (4, 5) or fields[:2] != [b"UOTA", b"AUDIO"] or not all(
        field.isdigit() for field in fields[2:]
    ):
        raise OtaError(f"设备返回了意外的录音格式：{reply!r}")
    rate, count = map(int, fields[2:4])
    # Older firmware sent 16-bit PCM without a sample-width field.
    width = int(fields[4]) if len(fields) == 5 else 2
    if not 8000 <= rate <= 48000 or count != SECONDS * rate or width not in (2, 3):
        raise OtaError(f"设备返回了不支持的录音参数：{reply!r}")
    return rate, count, width


def read_exact(connection, size, deadline):
    data = bytearray()
    while len(data) < size and time.monotonic() < deadline:
        data.extend(connection.read(size - len(data)))
    if len(data) != size:
        raise TimeoutError("录音数据接收超时")
    return data


def wait_until_ready(connection):
    connection.reset_input_buffer()
    tail = b""
    for timeout in READY_TIMEOUTS:
        write_payload(connection, b"\nUOTA INFO\n")
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            # A previous reader may have closed while the device is still sending PCM.
            data = tail + connection.read(4096)
            if reply := READY_REPLY.search(data):
                if reply.group("recovery"):
                    raise OtaError(RECORD_ERRORS["UOTA ERROR ESP_ERR_NOT_SUPPORTED"])
                return
            tail = data[-128:]
    raise TimeoutError("USB 串口未就绪。请等待上一项操作结束后重试。")


def wait_for_recording_header(connection):
    deadline = time.monotonic() + 5
    while (remaining := deadline - time.monotonic()) > 0:
        try:
            reply = read_reply(connection, remaining)
        except OtaError as error:
            # A retried INFO may have another response before the AUDIO header.
            if str(error) == NO_OTA_TARGET.decode("ascii"):
                continue
            if message := RECORD_ERRORS.get(str(error)):
                raise OtaError(message) from error
            raise
        if not READY_REPLY.fullmatch(reply + b"\n"):
            return recording_format(reply)
    raise TimeoutError("等待设备开始录音超时")


def capture(connection, on_started=None):
    samples = bytearray()
    wait_until_ready(connection)
    connection.reset_input_buffer()
    write_payload(connection, b"\nUOTA RECORD\n")
    rate, sample_count, width = wait_for_recording_header(connection)
    expected_bytes = sample_count * width
    if on_started is not None:
        on_started()
    deadline = time.monotonic() + 25
    while True:
        count = int.from_bytes(read_exact(connection, 2, deadline), "little")
        if not count:
            break
        size = count * width
        if count > BLOCK_SAMPLES or len(samples) + size > expected_bytes:
            raise OtaError("设备返回的 PCM 数据长度无效")
        samples.extend(read_exact(connection, size, deadline))
    expect(connection, b"UOTA AUDIO END", 2)

    if len(samples) != expected_bytes:
        raise OtaError(f"录音不完整，仅收到 {len(samples) // width} 个样本")
    return rate, width, samples


def record(port):
    with open_port(port) as connection:
        return capture(connection, lambda: print(f"正在从 {port} 录制 {SECONDS} 秒音频", flush=True))


def write_wav(output, recording):
    rate, width, samples = recording
    with wave.open(output, "wb") as wav:
        wav.setparams((1, width, rate, 0, "NONE", "not compressed"))
        wav.writeframes(samples)


def record_wav(port):
    locator = OtaPort(port)
    if not locator.has_usb_serial:
        raise OtaError(f"无法确认 {port} 的 USB 设备序列号")
    with _open_selected(locator) as (_, connection):
        recording = capture(connection)
    output = BytesIO()
    write_wav(output, recording)
    return output.getvalue()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        if args.output.exists():
            raise FileExistsError(f"录音文件已存在：{args.output}")
        recording = record(args.port)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        with args.output.open("xb") as file:
            write_wav(file, recording)
        print(f"录音已保存：{args.output.resolve()}")
    except (OtaError, OSError) as error:
        parser.exit(1, f"录音失败：{error}\n")


if __name__ == "__main__":
    main()
