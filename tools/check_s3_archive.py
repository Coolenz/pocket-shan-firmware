"""Check the retained breath log through read-only BLE queries."""

import asyncio
import json
import struct
from dataclasses import dataclass
from datetime import UTC, datetime


ARCHIVE_CAPACITY = 256
PAGE_CAPACITY = 8
MAX_PAGES = ARCHIVE_CAPACITY // PAGE_CAPACITY
EARLIEST_UTC = 1577836800
MAX_BASELINE_BYTES = 64 * 1024
PAGE_HEADER = struct.Struct("<BBI")
ARCHIVE_ROW = struct.Struct("<I8sIBhI")
OBSERVATION = struct.Struct("<BB8sIh")
ARCHIVE_QUERY = struct.Struct("<BII")


class ArchiveCheckError(Exception):
    pass


@dataclass(frozen=True)
class Breath:
    cursor: int
    boot: bytes
    sequence: int
    flags: int
    peak_pa: int
    epoch: int

    @property
    def identity(self):
        return self.boot, self.sequence


@dataclass(frozen=True)
class Snapshot:
    address: str
    boot: bytes
    records: tuple[Breath, ...]


def valid_flags(flags):
    preset_present = bool(flags & 4)
    preset = (flags >> 3) & 3
    return bool(flags & 1 and not flags & ~0x1f and (preset < 3 if preset_present else preset == 0))


def parse_archive_page(data):
    if len(data) < PAGE_HEADER.size:
        raise ArchiveCheckError("板载呼吸记录响应头不完整")
    version, count, latest = PAGE_HEADER.unpack_from(data)
    if version != 1 or count > PAGE_CAPACITY or len(data) != PAGE_HEADER.size + count * ARCHIVE_ROW.size:
        raise ArchiveCheckError("板载呼吸记录版本、条数或长度不符")
    records = tuple(Breath(*fields) for fields in ARCHIVE_ROW.iter_unpack(data[PAGE_HEADER.size:]))
    previous = 0
    for record in records:
        if (not previous < record.cursor <= latest or not record.sequence or not valid_flags(record.flags)
                or 0 < record.epoch < EARLIEST_UTC):
            raise ArchiveCheckError(f"板载呼吸记录条目有误（游标 {record.cursor}）")
        previous = record.cursor
    return latest, records


def observation_boot(data):
    if len(data) != OBSERVATION.size:
        raise ArchiveCheckError("当前呼吸观测长度不符")
    version, flags, boot, sequence, _ = OBSERVATION.unpack(data)
    if version != 1 or (not valid_flags(flags) if sequence else flags != 0):
        raise ArchiveCheckError("当前呼吸观测版本、标志或序号有误")
    return boot


def validate_sequences(records):
    sequences = {}
    for record in records:
        previous = sequences.get(record.boot, 0)
        if record.sequence <= previous:
            raise ArchiveCheckError(f"同次启动的呼吸序号重复或倒退（游标 {record.cursor}）")
        sequences[record.boot] = record.sequence


async def read_snapshot(client, service, uuid_stem, address, timeout):
    archive = service.get_characteristic(f"{uuid_stem}0012")
    observation = service.get_characteristic(f"{uuid_stem}000a")
    if archive is None or observation is None:
        raise ArchiveCheckError("固件未提供板载呼吸记录 0012 或当前启动标识 000A")

    async def read(characteristic):
        return await asyncio.wait_for(client.read_gatt_char(characteristic, use_cached=False), timeout)

    boot = observation_boot(await read(observation))
    records = []
    snapshot_latest = None
    previous_latest = 0
    cursor = 0
    for _ in range(MAX_PAGES):
        # Leave the Unix time at zero so the query does not set the device clock.
        request = ARCHIVE_QUERY.pack(1, cursor, 0)
        await asyncio.wait_for(client.write_gatt_char(archive, request, response=True), timeout)
        latest, page = parse_archive_page(await read(archive))
        if latest < previous_latest:
            raise ArchiveCheckError("读取期间板载呼吸记录最新游标倒退")
        previous_latest = latest
        if snapshot_latest is None:
            snapshot_latest = latest
            cursor = max(0, snapshot_latest - ARCHIVE_CAPACITY)
        for record in page:
            if record.cursor != cursor + 1:
                raise ArchiveCheckError(f"板载呼吸记录缺少游标 {cursor + 1}，实际收到 {record.cursor}")
            records.append(record)
            cursor = record.cursor
            if cursor == snapshot_latest:
                break
        if cursor == snapshot_latest:
            break
        if not page:
            raise ArchiveCheckError(f"板载呼吸记录缺少游标 {cursor + 1}")
    if cursor != snapshot_latest:
        raise ArchiveCheckError(f"在 {MAX_PAGES} 页内未收齐板载呼吸记录")
    if observation_boot(await read(observation)) != boot:
        raise ArchiveCheckError("读取期间设备启动标识改变，请重新验收")
    if not records:
        raise ArchiveCheckError("板载呼吸记录为空，请先完成至少一口引导呼吸并等待保存")
    validate_sequences(records)
    return Snapshot(address, boot, tuple(records))


def save_baseline(path, snapshot):
    if not any(record.boot == snapshot.boot for record in snapshot.records):
        raise ArchiveCheckError("本次启动尚无已保存的呼吸，不能建立重启前基线")
    data = {
        "version": 1,
        "address": snapshot.address,
        "boot": snapshot.boot.hex(),
        "records": [[row.cursor, row.boot.hex(), row.sequence, row.flags, row.peak_pa, row.epoch]
                    for row in snapshot.records],
    }
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        output = path.open("x", encoding="utf-8")
        try:
            with output:
                json.dump(data, output, ensure_ascii=False, indent=2)
                output.write("\n")
        except OSError:
            path.unlink(missing_ok=True)
            raise
    except OSError as error:
        raise ArchiveCheckError(f"无法保存板载呼吸基线 {path}：{error}") from error


def load_baseline(path):
    try:
        with path.open("rb") as source:
            data = source.read(MAX_BASELINE_BYTES + 1)
        if len(data) > MAX_BASELINE_BYTES:
            raise ValueError("基线文件过大")
        data = json.loads(data)
        if type(data["version"]) is not int or data["version"] != 1:
            raise ValueError("基线版本不受支持")
        address = data["address"]
        boot = bytes.fromhex(data["boot"])
        rows = data["records"]
        if not isinstance(address, str) or not address or len(boot) != 8 or not 1 <= len(rows) <= ARCHIVE_CAPACITY:
            raise ValueError("缺少设备地址、启动标识或记录")
        records = []
        for cursor, row_boot, sequence, flags, peak_pa, epoch in rows:
            row_boot = bytes.fromhex(row_boot)
            if len(row_boot) != 8 or any(type(value) is not int for value in (cursor, sequence, flags, peak_pa, epoch)):
                raise ValueError("基线记录字段类型有误")
            packed = ARCHIVE_ROW.pack(cursor, row_boot, sequence, flags, peak_pa, epoch)
            _, (record,) = parse_archive_page(PAGE_HEADER.pack(1, 1, cursor) + packed)
            records.append(record)
        if len(records) != min(records[-1].cursor, ARCHIVE_CAPACITY) or any(
            current.cursor != previous.cursor + 1 for previous, current in zip(records, records[1:])
        ):
            raise ValueError("基线记录游标不连续")
        validate_sequences(records)
        if not any(record.boot == boot for record in records):
            raise ValueError("基线没有该次启动完成的已保存呼吸")
        return Snapshot(address, boot, tuple(records))
    except (ArchiveCheckError, OSError, ValueError, TypeError, KeyError, struct.error) as error:
        raise ArchiveCheckError(f"无法读取板载呼吸基线 {path}：{error}") from error


def compare_baseline(baseline, current):
    if baseline.address.casefold() != current.address.casefold():
        raise ArchiveCheckError(f"基线设备为 {baseline.address}，当前设备为 {current.address}")
    if baseline.boot == current.boot:
        raise ArchiveCheckError("设备启动标识与基线相同，尚未验证跨重启保存")
    if current.records[-1].cursor < baseline.records[-1].cursor:
        raise ArchiveCheckError("重启后板载呼吸记录最新游标倒退")
    retained = {record.cursor: record for record in current.records}
    matched = expired = resolved = 0
    matched_baseline_boot = False
    for original in baseline.records:
        if original.cursor < current.records[0].cursor:
            expired += 1
            continue
        record = retained[original.cursor]
        if (record.identity != original.identity or record.flags != original.flags or record.peak_pa != original.peak_pa
                or (original.epoch and original.epoch != record.epoch)):
            raise ArchiveCheckError(f"重启后板载呼吸记录与基线不符（游标 {original.cursor}）")
        matched += 1
        resolved += original.epoch == 0 and record.epoch != 0
        matched_baseline_boot |= original.boot == baseline.boot
    if not matched_baseline_boot:
        raise ArchiveCheckError("当前保留范围没有基线启动完成的呼吸，无法证明跨重启保存")
    return matched, expired, resolved


def snapshot_text(snapshot):
    records = snapshot.records
    undated = sum(record.epoch == 0 for record in records)
    boots = len({record.boot for record in records})
    completed = [record.epoch for record in records if record.epoch]
    text = (f"核对 {len(records)} 口（游标 {records[0].cursor} 到 {records[-1].cursor}），"
            f"来自 {boots} 次启动，{undated} 口完成时间未知；本次启动标识 {snapshot.boot.hex()}")
    if completed:
        first = datetime.fromtimestamp(min(completed), UTC).strftime("%Y-%m-%d %H:%M:%S")
        last = datetime.fromtimestamp(max(completed), UTC).strftime("%Y-%m-%d %H:%M:%S")
        text += f"；已知完成时间 {first} 至 {last} UTC"
    return text
