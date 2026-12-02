"""Install an ESP32-S3 application image through the project's USB OTA service."""

import argparse
from dataclasses import dataclass
import hashlib
from pathlib import Path
import time

import serial


CHUNK_SIZE = 4096
DEFAULT_IMAGE = Path(__file__).resolve().parents[1] / "build" / "zhihu.bin"


class OtaError(Exception):
    pass


@dataclass(frozen=True)
class DeviceInfo:
    slot: str
    capacity: int
    elf_sha: str


def open_port(port):
    connection = serial.Serial(baudrate=115200, timeout=0.25, write_timeout=5)
    connection.port = port
    connection.dtr = False
    connection.rts = False
    connection.open()
    return connection


def read_reply(connection, timeout, *, info_only=False):
    deadline = time.monotonic() + timeout
    line = bytearray()
    while time.monotonic() < deadline:
        line.extend(connection.read_until(size=128))
        if not line.endswith(b"\n"):
            if len(line) >= 128:
                line.clear()
            continue
        reply = line.strip()
        line.clear()
        if info_only:
            if reply.startswith(b"UOTA INFO "):
                return reply
        elif reply.startswith(b"UOTA ERROR "):
            raise OtaError(reply.decode("ascii", errors="replace"))
        elif reply.startswith(b"UOTA "):
            return reply
    raise TimeoutError("等待设备回复超时")


def get_info(connection):
    connection.reset_input_buffer()
    connection.write(b"\nUOTA INFO\n")
    fields = read_reply(connection, 1.5, info_only=True).split()
    if len(fields) != 6 or fields[2] != b"1":
        raise OtaError("设备的 USB OTA 协议版本不受支持")
    _, _, _, slot, capacity, elf_sha = fields
    return DeviceInfo(slot.decode("ascii"), int(capacity), elf_sha.decode("ascii"))


def wait_for_info(port, timeout=15):
    deadline = time.monotonic() + timeout
    while True:
        try:
            with open_port(port) as connection:
                return get_info(connection)
        except (TimeoutError, serial.SerialException) as error:
            if time.monotonic() >= deadline:
                raise OtaError(f"{port} 上的 USB OTA 服务没有响应：{error}") from error
            time.sleep(0.25)


def expect(connection, expected, timeout):
    reply = read_reply(connection, timeout)
    if reply != expected:
        raise OtaError(f"设备返回了意外的回复：{reply!r}")


def image_elf_sha(image):
    # ESP image header (24 bytes), segment header (8), then esp_app_desc_t.
    descriptor_offset = 32
    elf_sha_offset = descriptor_offset + 144
    if (len(image) < descriptor_offset + 256 or image[0] != 0xE9
            or image[12:14] != b"\x09\x00"
            or image[descriptor_offset:descriptor_offset + 4] != b"\x32\x54\xcd\xab"):
        raise OtaError("请选择 ESP32-S3 的应用 .bin 文件")
    return image[elf_sha_offset:elf_sha_offset + 32].hex()


def install(port, path):
    image = path.read_bytes()
    expected_elf_sha = image_elf_sha(image)
    digest = hashlib.sha256(image).hexdigest()
    wait_for_info(port)

    with open_port(port) as connection:
        before = get_info(connection)
        if len(image) > before.capacity:
            raise OtaError(f"镜像大小为 {len(image)} 字节，超出 OTA 分区的 {before.capacity} 字节")
        print(f"正在通过 {port} 上传 {path.name}（{len(image):,} 字节）", flush=True)
        connection.write(f"UOTA BEGIN {len(image)} {digest}\n".encode("ascii"))
        expect(connection, b"UOTA READY", 10)
        report_at = 256 * 1024
        for offset in range(0, len(image), CHUNK_SIZE):
            chunk = image[offset:offset + CHUNK_SIZE]
            connection.write(chunk)
            transferred = offset + len(chunk)
            if transferred == len(image):
                try:
                    expect(connection, b"UOTA DONE", 30)
                except (TimeoutError, serial.SerialException):
                    # A USB disconnect during restart can hide the final reply.
                    pass
                break
            expect(connection, b"UOTA NEXT", 10)
            if transferred >= report_at:
                print(f"已传输 {transferred:,} / {len(image):,} 字节", flush=True)
                report_at += 256 * 1024

    print("正在确认重启后的应用镜像", flush=True)
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        after = wait_for_info(port, timeout=max(0, deadline - time.monotonic()))
        if after.slot != before.slot and after.elf_sha == expected_elf_sha:
            print(f"升级成功，设备已自动重启：{before.slot} → {after.slot}，ELF SHA-256 {after.elf_sha}")
            return
        time.sleep(0.25)
    raise OtaError("重启后未检测到目标镜像在另一 OTA 分区运行")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", nargs="?", type=Path, default=DEFAULT_IMAGE)
    parser.add_argument("--port", required=True, help="USB Serial/JTAG 串口，例如 COM9")
    parser.add_argument("--info", action="store_true", help="查询当前运行的 OTA 分区和镜像标识")
    args = parser.parse_args()
    try:
        if args.info:
            info = wait_for_info(args.port)
            print(f"{args.port} {info.slot}，OTA 容量 {info.capacity:,} 字节，ELF SHA-256 {info.elf_sha}")
        else:
            install(args.port, args.image)
    except (OtaError, OSError, ValueError) as error:
        parser.exit(1, f"USB OTA 失败：{error}\n")


if __name__ == "__main__":
    main()
