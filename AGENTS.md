# 项目协作说明

本项目使用 ESP-IDF 5.5.4 开发 ESP32-S3 固件。当前开发板带 16 MB 闪存，原生 USB Serial/JTAG 当前枚举为 `COM9`。

## 分层与依赖

- `main/` 负责组装和启动。依次初始化 BSP、启动应用并完成首次采样及回传，再带着启动检查结果启动 USB OTA。检查失败时由 USB OTA 处理回滚或有线恢复。
- `components/app/` 放业务逻辑、设备行为和应用配置。通过 BSP 或服务的公共接口使用硬件和无线功能。
- `components/bsp/` 放板级资源和初始化，包括引脚分配、总线实例、电源时序以及外设驱动的实例化。
- `components/drivers/` 下每个外设模块单独作为一个 ESP-IDF 组件。驱动通过配置参数接收总线、地址、引脚等资源，依赖 ESP-IDF 和所需的底层组件。BSP 负责传入具体板级配置。
- `components/connectivity/` 放 BLE 和未来的 Wi‑Fi 协议栈适配。服务使用 ESP-IDF 自带的 `bt`、`esp_wifi`、`esp_event`、`esp_netif` 组件，应用通过项目自己的公共接口调用。当前只在运行时启动 NimBLE 和 BLE 广播。
- `components/usb_ota/` 维护有线升级协议和双分区切换。它的公共接口只由启动入口调用，升级协议占用原生 USB 串口，应用日志走 UART0。

在各组件的 `CMakeLists.txt` 声明真实依赖。实现内部使用的依赖写入 `PRIV_REQUIRES`，公共头文件依赖写入 `REQUIRES`。把可复现的 Kconfig 设置写入 `sdkconfig.defaults`。

## 构建与升级

在已激活的 ESP-IDF 终端，从项目根目录构建。日常应用升级沿用 USB OTA，端口号变化时使用实际端口。

```powershell
idf.py build
python .\tools\usb_ota.py --port COM9
python .\tools\usb_ota.py --port COM9 --info
```

保留现有 USB OTA 入口和分区布局，包括 `0xa00000` 起始的 6 MiB 板载录音区。OTA 应用镜像必须能放入较小的 2 MiB 槽。修改启动链路后，确认新镜像能启动并继续响应 USB OTA。引导程序或分区表的维护步骤见 `README.md`。

修改交互、状态机、BSP 接口或 BLE 包时，同步更新 `docs/功能框图.md`。当前默认使用已接线的 ESP32-S3 板级配置，`CONFIG_TOY_BSP_USE_MOCK` 可切换到 `toy_hw_mock`。网页测试台在 `web/`，通过项目 BLE 协议驱动固件并显示输入诊断。

INMP441 录音沿用已实测确认的配置。Philips I²S 左声道，WS 48 kHz，SCK 3.072 MHz，每帧两个 32 位槽。USB 录音保存麦克风输出的 24 位单声道 PCM 原声。调整其他功能时保留采样率、位深和声道，原声录音保留原始电平。需要处理的音频另行导出。
