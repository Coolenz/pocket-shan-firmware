# 手持呼吸刘看山

这个 ESP-IDF 项目通过 ESP32-S3 原生 USB Serial/JTAG 升级应用。设备端校验镜像、写入备用应用分区并自动重启。电脑端确认新应用实际启动后才报告成功。

固件启动后使用 ESP-IDF 内置的 NimBLE，以 `Zhihu-S3` 发送可连接的 BLE 广播。Wi‑Fi 组件已配置，当前启动流程只启用 BLE。

## 手持刘看山联调

固件包含 4-2-6 呼吸引导和情绪、提醒、捏握、投喂逻辑。当前接入 I²S 麦克风、数字气流 DO 和鼻子按键。网页通过 BLE 显示原始电平、麦克风采样统计和呼吸回报。引脚、状态机和协议见 [功能框图](docs/功能框图.md)。

在项目目录启动本地测试台。

```powershell
python -m http.server 8765 --bind 127.0.0.1 --directory web
```

在支持 Web Bluetooth 的 Chrome 或 Edge 打开 `http://localhost:8765/`，点击连接 `Zhihu-S3`。

应用代码位于 `components/app/`，板级配置位于 `components/bsp/`，新增外设驱动放在 `components/drivers/`，BLE 和 Wi‑Fi 适配放在 `components/connectivity/`。组件之间的依赖规则见 [AGENTS.md](AGENTS.md)。

## 构建和升级

用 ESP-IDF 5.5 的终端，在项目目录运行。当前板子连接在 `COM9`，如果系统重新分配了端口，替换命令中的端口名。

```powershell
idf.py build
python .\tools\usb_ota.py --port COM9
```

默认上传 `build\zhihu.bin`。可以追加其他 ESP32-S3 应用镜像的路径，也可以执行 `python .\tools\usb_ota.py --port COM9 --info` 查询当前分区及镜像标识。运行前关闭占用串口的监视器。裸 PowerShell 也可以用本机 ESP-IDF 的 Python 运行上传脚本。

```powershell
& 'D:\Espressif\python_env\idf5.5_py3.11_env\Scripts\python.exe' .\tools\usb_ota.py --port COM9
```

## 后续开发

- 在新固件中保留 `usb_ota` 组件，在应用启动自检通过后调用 `usb_ota_start()`。服务启动时确认新应用，确认前的重启由引导程序回滚。
- 原生 USB Serial/JTAG 串口用于 OTA 协议。应用日志走 UART0。保持原生 USB 管脚和控制器可用。
- 当前分区表适用于 16 MB 闪存。首次安装或需要改引导程序、分区表时，在 ESP-IDF 终端运行 `idf.py -p COM9 flash`。日常应用升级使用上面的 `usb_ota.py`。

如果首次烧录后芯片停在 ROM 下载模式，用 USB 触发一次看门狗复位。复位时 COM 口可能短暂消失，重新出现后运行第二条命令确认服务已经启动。

```powershell
python -m esptool --chip esp32s3 --port COM9 --after watchdog_reset flash_id
python .\tools\usb_ota.py --port COM9 --info
```
