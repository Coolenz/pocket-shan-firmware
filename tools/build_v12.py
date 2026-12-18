"""Build and check Pocket-shan V12-0603 without using the development board's sdkconfig."""

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
from zipfile import ZipFile, ZIP_DEFLATED


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build" / "v12-0603"
BOARD = "Pocket-shan-V12-0603"


def check_board(config):
    # Check the resolved Kconfig. An existing sdkconfig takes precedence over defaults.
    expected = {
        "IDF_TARGET": "esp32s3", "ESPTOOLPY_FLASHSIZE": "16MB",
        "ESPTOOLPY_FLASHMODE": "dio", "ESPTOOLPY_FLASHFREQ": "80m",
        "BOOTLOADER_APP_ROLLBACK_ENABLE": True, "ESP_CONSOLE_UART_DEFAULT": True,
        "ESP_CONSOLE_SECONDARY_NONE": True, "TOY_BSP_USE_MOCK": False,
        "TOY_CANTEEN": True, "TOY_BSP_POCKET_SHAN_V12": True, "TOY_BSP_LED_GPIO": 10, "TOY_BSP_LED_COUNT": 5,
        "TOY_BSP_REQUIRE_MIC_ON_STARTUP": True, "TOY_BSP_MIC_AIRFLOW": True,
        "TOY_BSP_DISABLE_AIRFLOW_DO": True, "TOY_BSP_VIBRATION_GPIO": -1,
        "TOY_BSP_FSR_GPIO": -1, "TOY_BSP_BATTERY_GPIO": -1,
        "TOY_BSP_SDP31_SDA": -1, "TOY_BSP_SDP31_SCL": -1,
    }
    errors = [f"CONFIG_{key}={config.get(key)!r} (expected {value!r})"
              for key, value in expected.items() if config.get(key) != value]
    drive = config.get("TOY_BSP_V12_ERM_MV")
    if drive is None or not (drive == 0 or 22 <= drive <= 3000):
        errors.append(f"CONFIG_TOY_BSP_V12_ERM_MV={drive!r} (expected 0 or 22..3000)")
    if errors:
        raise ValueError("V12-0603 配置不匹配，请检查 build/v12-0603/sdkconfig\n" + "\n".join(errors))


def check_layout(table, app_size, expected):
    layout = tuple(value for name in ("ota_0", "ota_1", "audio")
                   for value in (table[name].offset, table[name].size))
    if layout != expected:
        raise ValueError("双 OTA 槽或录音区与 USB OTA 协议不匹配")
    if app_size > min(table["ota_0"].size, table["ota_1"].size):
        raise ValueError("应用镜像超过较小的 OTA 槽")


def package(idf, config):
    sys.path.insert(0, str(idf / "components" / "partition_table"))
    from gen_esp32part import PartitionTable
    from usb_ota import RECORDING_LAYOUT, image_elf_sha

    flash = json.loads((BUILD / "flasher_args.json").read_text(encoding="utf-8"))
    files = {int(addr, 16): BUILD / path for addr, path in flash["flash_files"].items()}
    if set(files) != {0, 0x8000, 0xd000, 0x10000}:
        raise ValueError("首烧文件地址与 V12-0603 不匹配")
    table = PartitionTable.from_binary(files[0x8000].read_bytes())
    table.verify()
    image = files[0x10000].read_bytes()
    check_layout(table, len(image), RECORDING_LAYOUT)
    elf_sha = image_elf_sha(image)
    if elf_sha != hashlib.sha256((BUILD / "zhihu.elf").read_bytes()).hexdigest():
        raise ValueError("应用镜像与本次构建的 ELF 不匹配")

    ota = BUILD / f"{BOARD}-OTA.bin"
    first = BUILD / f"{BOARD}-FirstFlash.zip"
    info = [
        "口袋山 V12-0603 空白板首烧。已有固件的板请使用 USB OTA 升级。",
        "ESP32-S3，16 MB Flash，DIO，80 MHz。按下表地址分别写入四个文件。",
        "按住 SW2，按下再松开 SW1，松开 SW2 进入下载模式。写入完成后点按 SW1。",
        f"J2 ERM 驱动 {config['TOY_BSP_V12_ERM_MV']} mV（0 表示禁用）",
        f"USB OTA 查询的 ELF SHA-256 为 {elf_sha}", "",
        "地址       文件                        SHA-256",
    ]
    with ZipFile(first, "w", ZIP_DEFLATED) as archive:
        for address, path in sorted(files.items()):
            data = path.read_bytes()
            archive.writestr(path.name, data)
            info.append(f"{address:#08x}   {path.name:26}  {hashlib.sha256(data).hexdigest()}")
        archive.writestr("README.txt", "\n".join(info) + "\n")
    ota.write_bytes(image)
    print(f"{first}\n{ota} ({len(image):,} bytes)\nELF SHA-256 {elf_sha}")


def main():
    if not os.environ.get("IDF_PATH"):
        raise SystemExit("请在已激活的 ESP-IDF 5.5.4 终端内运行。")
    idf = Path(os.environ["IDF_PATH"])
    command = [
        sys.executable, str(idf / "tools/idf.py"), "-B", str(BUILD),
        "-D", f"SDKCONFIG={BUILD.as_posix()}/sdkconfig",
        "-D", "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.v12.defaults",
        "-D", "IDF_TARGET=esp32s3",
    ]
    subprocess.run([*command, "reconfigure"], cwd=ROOT, check=True)
    config = json.loads((BUILD / "config/sdkconfig.json").read_text(encoding="utf-8"))
    check_board(config)
    subprocess.run([*command, "build"], cwd=ROOT, check=True)
    package(idf, config)


if __name__ == "__main__":
    main()
