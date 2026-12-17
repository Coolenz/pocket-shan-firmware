"""Install an ESP32-S3 application image through the project's USB OTA service."""

import argparse
from contextlib import contextmanager
from dataclasses import dataclass, field
from functools import reduce
import hashlib
from operator import xor
from pathlib import Path
import re
import struct
import time
from zlib import crc32

import serial

if __package__:
    from .usb_ota_port import OtaPort, PortLocationError, list_native_ports
else:
    from usb_ota_port import OtaPort, PortLocationError, list_native_ports


CHUNK_SIZE = 4096
DEFAULT_IMAGE = Path(__file__).resolve().parents[1] / "build" / "zhihu.bin"
MAX_RETRIES = 3
RECEIVER_QUIET_SECONDS = 6
CONFIRM_SECONDS = 20
LAYOUT_TIMEOUT = 0.6
RECORDING_LAYOUT = (0x10000, 0x7f0000, 0x800000, 0x200000, 0xa00000, 0x600000)
LEGACY_LAYOUT = (0x10000, 0x7f0000, 0x800000, 0x7f0000, 0, 0)
RECOVERY_STATES = {b"RECOVERY_BSP": "bsp", b"RECOVERY_APP": "app", b"RECOVERY_VERIFY": "verify"}
RECOVERY_LABELS = {"bsp": "板级初始化失败", "app": "应用启动失败", "verify": "OTA 启动校验失败"}
LAYOUT_LABELS = {
    "ready": "已核对双 OTA 槽和 6 MiB 板载录音区。",
    "legacy": "检测到旧分区表。按项目 README 执行一次分区表迁移后，才能使用板载录音。",
    "different": "分区表与项目要求不同。请对照 README 核对实际布局并处理。",
    "unknown": "固件未提供可核验的分区布局，板载录音区待确认。",
}


def classify_layout(layout):
    if layout is None:
        return "unknown"
    if layout == RECORDING_LAYOUT:
        return "ready"
    if layout == LEGACY_LAYOUT:
        return "legacy"
    return "different"


class OtaError(Exception):
    pass


class TransferInterrupted(OSError):
    def __init__(self, error, transfer_started, final_write_started):
        super().__init__(str(error))
        self.transfer_started = transfer_started
        self.final_write_started = final_write_started


@dataclass(frozen=True)
class DeviceInfo:
    slot: str
    capacity: int
    elf_sha: str
    startup_error: str | None = None
    # Optional diagnostics are separate from the image/slot identity used during retries.
    layout: tuple[int, ...] | None = field(default=None, compare=False)

    @property
    def layout_state(self):
        return classify_layout(self.layout)


@dataclass(frozen=True)
class BleStatus:
    address: str
    synced: bool
    advertising: bool
    connected: bool
    interval_ms: int
    starts: int
    last_error: int


class RecoveryBootError(OtaError):
    def __init__(self, port, info):
        super().__init__(f"目标镜像在 {port} 的 {info.slot} 进入 USB 恢复模式（{RECOVERY_LABELS[info.startup_error]}）")
        self.port = port
        self.info = info


def open_port(port):
    connection = serial.Serial(baudrate=115200, timeout=0.25, write_timeout=5)
    connection.port = port
    connection.dtr = False
    connection.rts = False
    connection.open()
    return connection


@contextmanager
def _open_selected(locator):
    port = locator.resolve()
    with open_port(port) as connection:
        # A COM name can be reassigned between enumeration and opening the handle.
        if locator.has_usb_identity and locator.resolve() != port:
            raise PortLocationError(f"打开串口时 {port} 对应的 USB 设备已变化")
        yield port, connection


def read_reply(connection, timeout, *, info_only=False):
    deadline = time.monotonic() + timeout
    line = bytearray()
    discard = False
    while time.monotonic() < deadline:
        part = connection.read_until(size=128)
        complete = part.endswith(b"\n")
        if discard or len(line) + len(part) > 128 or (len(line) + len(part) == 128 and not complete):
            line.clear()
            discard = not complete
            continue
        line.extend(part)
        if not complete:
            continue
        reply = line.strip()
        line.clear()
        if info_only:
            if reply.startswith(b"UOTA INFO "):
                return reply
            if reply == b"UOTA ERROR ESP_ERR_NOT_FOUND":
                raise OtaError("设备已响应，但没有可用的备用 OTA 分区。可用 tools/usb_ota.py 的 --layout 查询实际分区表。")
        elif reply == b"UOTA ERROR RECORDING":
            raise OtaError("设备正在录音或处理板载录音文件，请等待完成后重新开始升级。")
        elif reply.startswith(b"UOTA ERROR "):
            raise OtaError(reply.decode("ascii", errors="replace"))
        elif reply.startswith(b"UOTA "):
            return reply
    raise TimeoutError("等待设备回复超时")


def get_layout(connection):
    write_payload(connection, b"\nUOTA LAYOUT\n")
    try:
        fields = read_reply(connection, LAYOUT_TIMEOUT).split()
    except (TimeoutError, OtaError):
        # Earlier versions only reply to INFO, BEGIN and RECORD.
        return None
    if len(fields) != 9 or fields[:3] != [b"UOTA", b"LAYOUT", b"1"]:
        return None
    if not all(value.isdigit() and len(value) <= 10 for value in fields[3:]):
        return None
    layout = tuple(map(int, fields[3:]))
    if any(address > 0xffffffff or size > 0xffffffff or bool(address) != bool(size)
           for address, size in zip(layout[::2], layout[1::2])):
        return None
    return layout


def get_ble_status(connection):
    connection.reset_input_buffer()
    write_payload(connection, b"\nUOTA BLE\n")
    try:
        reply = read_reply(connection, 1.5)
    except TimeoutError as error:
        raise OtaError("蓝牙状态查询超时，旧固件可能不支持此命令。") from error
    except OtaError as error:
        if str(error) == "UOTA ERROR ESP_ERR_NOT_SUPPORTED":
            raise OtaError("当前固件未提供蓝牙状态，或设备尚未正常启动。") from error
        raise
    match = re.fullmatch(
        rb"UOTA BLE 1 ((?:[0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}) ([01]) ([01]) ([01]) "
        rb"([0-9]{1,5}) ([0-9]{1,10}) (-?[0-9]{1,10})", reply)
    if not match:
        raise OtaError("设备返回的蓝牙状态格式无效。")
    address, synced, advertising, connected, interval, starts, last_error = match.groups()
    status = BleStatus(address.decode("ascii").upper(), synced == b"1", advertising == b"1",
                       connected == b"1", int(interval), int(starts), int(last_error))
    if status.interval_ms > 65535 or status.starts > 0xffffffff or not -(2**31) <= status.last_error < 2**31:
        raise OtaError("设备返回的蓝牙状态数值越界。")
    return status


def get_info(connection, *, include_layout=False):
    connection.reset_input_buffer()
    write_payload(connection, b"\nUOTA INFO\n")
    fields = read_reply(connection, 1.5, info_only=True).split()
    if len(fields) not in (6, 7) or fields[2] != b"1":
        raise OtaError("设备的 USB OTA 协议版本不受支持")
    _, _, _, slot, capacity, elf_sha = fields[:6]
    if (not re.fullmatch(rb"[a-zA-Z0-9_-]{1,16}", slot) or not capacity.isdigit()
            or int(capacity) == 0 or not re.fullmatch(rb"[0-9a-fA-F]{64}", elf_sha)):
        raise OtaError("设备返回了无效的 OTA 分区、容量或 ELF 标识")
    startup_error = RECOVERY_STATES.get(bytes(fields[6])) if len(fields) == 7 else None
    if len(fields) == 7 and startup_error is None:
        raise OtaError("设备返回了未知的 USB OTA 启动状态")
    layout = get_layout(connection) if include_layout else None
    return DeviceInfo(slot.decode("ascii"), int(capacity), elf_sha.decode("ascii").lower(), startup_error, layout)


def wait_for_device(locator, port, timeout=15, *, include_layout=False):
    deadline = time.monotonic() + timeout
    while True:
        try:
            with _open_selected(locator) as (active_port, connection):
                return active_port, get_info(connection, include_layout=include_layout)
        except OSError as error:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise OtaError(f"{port} 上的 USB OTA 服务没有响应：{error}") from error
            # A previous process may have left the legacy firmware waiting for binary data.
            pause = RECEIVER_QUIET_SECONDS if isinstance(error, (TimeoutError, serial.SerialTimeoutException)) else 0.25
            time.sleep(min(pause, remaining))


def probe(port: str, timeout=15, *, require_usb_identity=False) -> tuple[OtaPort, str, DeviceInfo]:
    """Read device info and retain the endpoint to use for a later install."""
    locator = OtaPort(port)
    if require_usb_identity and not locator.has_usb_serial:
        raise OtaError(f"无法确认 {port} 的 USB 设备序列号")
    active_port, info = wait_for_device(locator, port, timeout, include_layout=True)
    return locator, active_port, info


def wait_for_info(port, timeout=15):
    return probe(port, timeout)[2]


def layout_only(port):
    with _open_selected(OtaPort(port)) as (active_port, connection):
        connection.reset_input_buffer()
        layout = get_layout(connection)
    print(f"{active_port} {LAYOUT_LABELS[classify_layout(layout)]}")
    if layout is not None:
        for name, address, size in zip(("ota_0", "ota_1", "audio"), layout[::2], layout[1::2]):
            print(f"{name} 偏移 {address:#08x}，容量 {size:,} 字节" if size else f"{name} 分区缺失")


def ble_only(port):
    with _open_selected(OtaPort(port)) as (active_port, connection):
        status = get_ble_status(connection)
    print(f"{active_port} 蓝牙地址 {status.address}，协议栈{'已同步' if status.synced else '未同步'}，"
          f"{'正在广播' if status.advertising else '未广播'}，{'已连接' if status.connected else '未连接'}")
    print(f"广播间隔 {status.interval_ms} ms，累计启动广播 {status.starts} 次，最近错误码 {status.last_error}")


def write_payload(connection, data):
    written = connection.write(data)
    if written != len(data):
        raise TimeoutError(f"USB 串口仅写入了 {written} / {len(data)} 字节")


def expect(connection, expected, timeout):
    reply = read_reply(connection, timeout)
    if reply != expected:
        raise OtaError(f"设备返回了意外的回复：{reply!r}")


def image_elf_sha(image):
    # ESP image header (24 bytes), first segment header (8), then esp_app_desc_t.
    descriptor_offset = 32
    elf_sha_offset = descriptor_offset + 144
    if (len(image) < descriptor_offset + 256 or image[0] != 0xE9
            or image[12:14] != b"\x09\x00"
            or image[descriptor_offset:descriptor_offset + 4] != b"\x32\x54\xcd\xab"):
        raise OtaError("请选择 ESP32-S3 的应用 .bin 文件")
    segment_count, hash_appended = image[1], image[23]
    if not 1 <= segment_count <= 16 or hash_appended not in (0, 1):
        raise OtaError("应用镜像头的段数或 SHA-256 标记无效")

    offset = 24
    checksum = 0xEF
    content = memoryview(image)
    for index in range(segment_count):
        if offset + 8 > len(image):
            raise OtaError("应用镜像不完整，缺少段头")
        size = struct.unpack_from("<I", image, offset + 4)[0]
        offset += 8
        if size % 4 or size > len(image) - offset or (index == 0 and size < 256):
            raise OtaError("应用镜像的段长度无效或数据不完整")
        checksum = reduce(xor, content[offset:offset + size], checksum)
        offset += size

    # ESP stores the checksum in the last byte of the next 16-byte boundary.
    end = (offset + 16) & ~15
    if end > len(image) or image[end - 1] != checksum:
        raise OtaError("应用镜像的校验字节缺失或不匹配")
    if hash_appended:
        digest_end = end + 32
        if digest_end > len(image) or image[end:digest_end] != hashlib.sha256(content[:end]).digest():
            raise OtaError("应用镜像的 SHA-256 缺失或不匹配")
        end = digest_end
    check_image_trailer(image, end)
    return image[elf_sha_offset:elf_sha_offset + 32].hex()


def check_image_trailer(image, end):
    tail = image[end:]
    if not tail or tail == bytes(len(tail)) or tail == b"\xff" * len(tail):
        return
    # Espressif Secure Boot v2 app images may end with a padded 4 KiB signature sector.
    # Check its structure and CRC here. Signature trust stays with the device.
    sector_bytes, block_bytes = 4096, 1216
    signature_at = (end + sector_bytes - 1) & ~(sector_bytes - 1)
    if len(image) == signature_at + sector_bytes and image[end:signature_at] == b"\xff" * (signature_at - end):
        count = 0
        for index in range(3):
            start = signature_at + index * block_bytes
            if image[start:start + 2] not in (b"\xe7\x02", b"\xe7\x03"):
                break
            crc_at = start + block_bytes - 20
            if struct.unpack_from("<I", image, crc_at)[0] != crc32(image[start:crc_at]):
                break
            count += 1
        padding_at = signature_at + count * block_bytes
        if count and image[padding_at:] == b"\xff" * (len(image) - padding_at):
            return
    raise OtaError("应用镜像末尾包含无法识别的数据")


def _console_report(message):
    print(message, flush=True)


def send_image(locator, before, image, image_name, digest, *, report=_console_report):
    transfer_started = False
    final_write_started = False
    try:
        with _open_selected(locator) as (port, connection):
            if get_info(connection) != before:
                raise OtaError("写入前检测到运行分区、镜像、OTA 容量或启动状态变化")
            transfer_started = True
            write_payload(connection, f"UOTA BEGIN {len(image)} {digest}\n".encode("ascii"))
            expect(connection, b"UOTA READY", 10)
            report(f"正在通过 {port} 上传 {image_name}（{len(image):,} 字节）")
            report_at = 256 * 1024
            for offset in range(0, len(image), CHUNK_SIZE):
                chunk = image[offset:offset + CHUNK_SIZE]
                transferred = offset + len(chunk)
                final_write_started = transferred == len(image)
                write_payload(connection, chunk)
                if final_write_started:
                    expect(connection, b"UOTA DONE", 30)
                    break
                expect(connection, b"UOTA NEXT", 10)
                if transferred >= report_at:
                    report(f"已传输 {transferred:,} / {len(image):,} 字节")
                    report_at += 256 * 1024
    except OSError as error:
        raise TransferInterrupted(error, transfer_started, final_write_started) from error


def confirm_image(locator, port, before, expected_elf_sha, *, report=_console_report):
    report("正在确认重启后的应用镜像")
    deadline = time.monotonic() + CONFIRM_SECONDS
    while time.monotonic() < deadline:
        try:
            active_port, after = wait_for_device(locator, port, deadline - time.monotonic(), include_layout=True)
        except OtaError as error:
            raise OtaError(f"未能确认重启后的目标镜像：{error}") from error
        if after.slot != before.slot and after.elf_sha == expected_elf_sha:
            if after.startup_error is not None:
                raise RecoveryBootError(active_port, after)
            report(f"目标应用已在 {active_port} 启动，{before.slot} → {after.slot}，ELF SHA-256 {after.elf_sha}")
            report(LAYOUT_LABELS[after.layout_state])
            return active_port, after
        if after.slot != before.slot or after.elf_sha != before.elf_sha:
            raise OtaError(f"重启后发现意外的镜像，运行分区 {after.slot}，ELF SHA-256 {after.elf_sha}")
        time.sleep(min(0.25, max(0, deadline - time.monotonic())))
    raise OtaError(f"确认超时，设备仍报告原镜像运行在 {before.slot}")


def _check_retries(retries):
    if not 0 <= retries <= MAX_RETRIES:
        raise OtaError(f"重试次数必须为 0 至 {MAX_RETRIES}")


def install_image(locator: OtaPort, before: DeviceInfo | None, image: bytes, image_name: str, *,
                  retries=2, force=False, report=_console_report) -> tuple[str, DeviceInfo, bool]:
    """Return the port, verified info and skip status for a byte image.

    Pass the snapshot from probe() when the user selected a device earlier.
    The command line passes None to query the endpoint immediately.
    """
    _check_retries(retries)
    expected_elf_sha = image_elf_sha(image)
    port = locator.original_port
    active_port = None
    if before is None:
        active_port, before = wait_for_device(locator, port, include_layout=True)
    identified = locator.has_usb_identity
    if not force and before.elf_sha == expected_elf_sha and before.startup_error is None:
        if active_port is None:
            active_port, current = wait_for_device(locator, port, include_layout=True)
            if current != before:
                raise OtaError("查询后检测到运行分区、镜像、OTA 容量或启动状态变化")
            before = current
        report(f"{active_port} 已在 {before.slot} 运行目标镜像，ELF SHA-256 {before.elf_sha}")
        report(LAYOUT_LABELS[before.layout_state])
        return active_port, before, True
    if len(image) > before.capacity:
        raise OtaError(f"镜像大小为 {len(image)} 字节，超出 OTA 分区的 {before.capacity} 字节")
    if before.startup_error is not None:
        report(f"设备处于 USB 恢复模式（{RECOVERY_LABELS[before.startup_error]}），正在准备修复")
    if before.layout_state in ("legacy", "different"):
        report(LAYOUT_LABELS[before.layout_state])
    digest = hashlib.sha256(image).hexdigest()

    for attempt in range(retries + 1):
        try:
            send_image(locator, before, image, image_name, digest, report=report)
            break
        except TransferInterrupted as error:
            if error.final_write_started:
                report("最后一块的传输或确认中断，正在核对启动结果")
                time.sleep(RECEIVER_QUIET_SECONDS)
                break
            can_retry = attempt < retries and identified
            if error.transfer_started:
                report("传输中断，正在等待设备退出本次写入")
                time.sleep(RECEIVER_QUIET_SECONDS)
            if not can_retry:
                raise OtaError(f"固件传输中断：{error}") from error
            report(f"正在重新检查设备后重试（{attempt + 1}/{retries}）")
            _, current = wait_for_device(locator, port)
            if current != before:
                raise OtaError("重试前检测到运行分区、镜像、OTA 容量或启动状态变化") from error

    active_port, after = confirm_image(locator, port, before, expected_elf_sha, report=report)
    return active_port, after, False


def install(port, path, *, retries=2, force=False):
    _check_retries(retries)
    image = path.read_bytes()
    return install_image(OtaPort(port), None, image, path.name, retries=retries, force=force)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", nargs="?", type=Path, default=DEFAULT_IMAGE)
    parser.add_argument("--port", required=True, help="USB Serial/JTAG 串口，例如 COM9")
    query_mode = parser.add_mutually_exclusive_group()
    query_mode.add_argument("--info", action="store_true", help="查询当前运行的 OTA 分区、镜像标识、分区布局和启动状态")
    query_mode.add_argument("--layout", action="store_true", help="单独读取分区布局，即使 USB 恢复模式缺少备用槽")
    query_mode.add_argument("--ble", action="store_true", help="仅通过 USB 查询蓝牙地址、广播和连接状态")
    parser.add_argument("--retries", type=int, choices=range(MAX_RETRIES + 1), default=2, help="最后一块之前的传输重试次数，默认 2")
    parser.add_argument("--force", action="store_true", help="即使设备已运行目标镜像也执行上传")
    args = parser.parse_args()
    try:
        if args.ble:
            ble_only(args.port)
        elif args.layout:
            layout_only(args.port)
        elif args.info:
            _, active_port, info = probe(args.port)
            print(f"{active_port} {info.slot}，OTA 容量 {info.capacity:,} 字节，ELF SHA-256 {info.elf_sha}")
            if info.startup_error is not None:
                print(f"USB 恢复模式（{RECOVERY_LABELS[info.startup_error]}）")
            print(LAYOUT_LABELS[info.layout_state])
        else:
            _, info, _ = install(args.port, args.image, retries=args.retries, force=args.force)
            if info.layout_state in ("legacy", "different"):
                parser.exit(2)
    except (OtaError, OSError, ValueError) as error:
        parser.exit(1, f"USB OTA 失败：{error}\n")


if __name__ == "__main__":
    main()
