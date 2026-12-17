# 口袋山固件

口袋山是基于 ESP32-S3 的手持设备。鼻键可以启动情绪呼吸引导或板载录音。看山食堂与网页联调台通过 BLE 控制设备、接收记录和下载录音。

**送印板 V12-0603** 在 ESP-IDF 5.5.4 终端运行 `python .\tools\build_v12.py`。61 件降本版和 63 件原版使用同一套 GPIO。SW4 鼻键接 GPIO41，五灯接 GPIO10。**请勿刷入开发板的 `build\zhihu.bin`，该镜像会将鼻键脚配置为灯带输出。** [V12 构建与升级](#送印板-v12-0603) · [接线与验收](docs/功能框图.md#pocket-shan-v12)

V12 鼻键单击启动 90 秒呼吸，再按一次提前结束。长按 1 秒等短振后保持按住录音，松开保存，最长 60 秒。未连接时按下鼻键即可让设备进入快速广播。白色呼吸灯表示正在录音。下文的 GPIO41 九灯和音量灯效用于默认开发板。

[Android 1.1.1 测试安装包](https://github.com/Coolenz/pocket-shan-firmware/releases/download/v1.1.1/PocketShan-v1.1.1.apk) · [连接和使用](android/README.md) · [设置界面](android/dist/screenshots/settings-1.1.0.png)。在 App 中选择 `Zhihu-S3`，可调整情绪灯色、日常及待机亮度、呼吸亮度上下限与各阶段时长。前台保持连接时，手机随录音接收压缩数据，结束后补缺并校验。

[V12 功能核对](docs/V12功能核对.md) · [鼻翼按键装配与定位](cad/v12_nose/装配说明.md) · [Android 安装和使用](android/README.md)

原生 USB Serial/JTAG 支持原声录音和双分区 OTA。升级时设备校验镜像、写入备用应用分区并重启，电脑端确认新应用实际启动后报告成功。

## 口袋山联调

固件通过 NimBLE 以 `Zhihu-S3` 发送可连接广播。看山食堂可选择默认 4–2–6、矩形 4–6 或箱式 4–4–4–4，并运行持续引导或三轮练习。三轮完成 3 秒后自动回待机。联调页显示鼻键、数字气流和 I²S 麦克风的采样状态及呼吸回报。[功能框图](docs/功能框图.md)

在项目目录启动本地测试台。

```powershell
python -m http.server 8765 --bind 127.0.0.1 --directory web
```

在支持 Web Bluetooth 的 Chrome 或 Edge 打开 `http://localhost:8765/`，点击连接 `Zhihu-S3`。

「呼吸与情绪记录」用浏览器本地存储按设备保存呼吸和情绪变化，刷新后可查看或导出最近 3,000 条明细。`000B` 缓存本次启动的最近 64 口，供重连和实时序号跳跃时补读。新版实物固件还通过 `0012` 持久化最近 256 口，重启后可继续补传。浏览器按设备、启动标识和序号去重。仅支持 `000A` 的旧版固件仍可回传最后一口并去重。

「每日呼吸」可查看和导出此浏览器保存的每日呼吸次数和有效次数。按日统计单独保存，早期明细移出保留范围后仍可导出对应日期的汇总。

待机时单击鼻键，静止校准 2 秒，按设定节拍引导 90 秒后自动结束，默认 4–2–6 节拍完成 7 整轮。待机时长按鼻键 1 秒，开始最长 60 秒的板载录音。单击可结束呼吸。鼻键录音时请保持按住，松开即请求保存，完成后进入待机。一次长按只触发一次，松手后可开始下一次操作。连接看山食堂网页后，可在网页点击「开始投喂」。

空间可录不足 60 秒时，鼻键长按 1 秒会使用当前可容纳的整秒时长。网页指定时长的录音按所选时长申请空间。

网页根据设备回报显示当前最多可录多少秒。所填时长超过容量时，可缩短时长，或先下载并确认旧录音已备份，再清理板上副本。

支持 `000F` 的固件可回传情绪、效价、唤醒度、目标颜色和实际模式。看山食堂在状态变化时立即同步，并每 5 秒发送一次。S3 联调页的「模拟手机」可填写参数并查看设备回传。新版同步与呼吸、录音启停使用独立命令。

已更新分区表的设备也可在「板载录音」设置 1–60 秒并开始录音。联调页默认自动接收新录音和重连后待补传的录音。校验完整并写入浏览器的「本地录音」后，网页才向设备回执。关闭「自动接收录音」可改为手动下载。断线重连、刷新或重新打开同一网页后，下载会核对设备录音并从最近保存的进度继续。存入本地的录音断开设备后仍可试听和下载，使用同一浏览器配置文件和同一网页地址即可查看。保存的 `.opus` 可用 `ffmpeg -i recording.opus recording.wav` 解码。

可以在「本地录音」选中一段后点击「删除本地录音」并确认，以释放浏览器空间。删除前可点击「保存到电脑」导出音频。已保存的纪要可从「本机纪要库」继续打开。浏览器会跳过自动存档同一段已删除的录音。板载副本仍在时，可在「板载录音」手动下载恢复。

新版 ESP32-S3 固件在录音保存时生成 SHA-256。遇到可能已删除的本机录音，网页可先核对板载摘要，匹配后跳过音频传输。下载时只要取得板载摘要，网页会在开放试听、导出和设备确认前核对整段音频。续传校验不符时从头重读一次。旧固件和缺少摘要的录音沿用 Ogg 校验。

网页可以在本次连接中下载并核验录音，也可以点击「核对本机备份」匹配现有存档与设备的 SHA-256。设备已确认收件、网页已核验本机副本时，待机状态可点「删除板上录音」。在提示后的 15 秒内按住鼻键至少 2 秒并松手。清理完成后网页会刷新录音列表和可用空间。

如果录音已经采集完成并写入恢复标记，只在存档发布时断电，固件会在下次启动时尝试恢复录音和对应情绪色。

运行看山食堂仓库的 `host/memo/serve.py --diagnostics D:\zhihu\web` 后，打开 [带离线纪要的 S3 联调页](http://localhost:8767/s3/)。收到录音后可点击「生成离线纪要」，也可断开设备后从本地录音选择既有文件。转写使用电脑上的本地模型。纪要保留录音开始时的实际目标色，旧录音按已有情绪编号使用默认色。再次选择同一段录音，会打开已经保存的纪要，可继续编辑并下载 Markdown。

麦克风由独立的 I²S 任务接收 DMA 数据，USB 原声录音使用 48 kHz、24 位单声道 PCM。设备空闲满 60 秒后暂停麦克风时钟，开始交互、USB 原声录音或板载录音会恢复采样。USB OTA 和鼻键扫描在待机期间保持工作。

真实板在确认启动前会检查麦克风 DMA 是否持续交付新帧。启动自检失败时可用 BLE 查看硬件诊断，并按 USB OTA 恢复流程处理。有意在麦克风不可用的板子上调试时，可在 `Zhihu board` 菜单关闭 `TOY_BSP_REQUIRE_MIC_ON_STARTUP`。[麦克风启动自检](docs/功能框图.md#麦克风启动自检)

可使用 `sdkconfig.standby-dfs.defaults` 单独构建待机动态调频版本。构建命令、蓝牙联调和整机电流测量步骤见[功能框图](docs/功能框图.md#待机动态调频)。

S3 联调页和 `tools/check_s3.py` 可查看麦克风的 DMA 丢块、录音缓冲区溢出、I²S 读取错误和本次采集故障。闪存写入期间的录音对照测试可使用[独立 I²S IRAM 构建](docs/功能框图.md#闪存写入与录音诊断)。

开发板鼻键 OUT 接 GPIO2，VCC 接 GPIO1，GND 接地。固件启动时将 GPIO1 拉高，运行期间保持供电。气流传感器 DO 接 GPIO42。INMP441 的 SD 接 GPIO4，WS 接 GPIO6，SCK 接 GPIO5，L/R 接地。[接线与输入自测](docs/功能框图.md#当前接线与输入自测)

真实板默认使用 9 颗 WS2812B，DIN 接 GPIO41，灯板与开发板共地。引导时腹灯使用当前情绪色，开机默认的平静灯色为绿 `#42D879`。每口吸气从 0% 渐亮至 100%，屏息保持，呼气渐暗至 0%。长按鼻键 2 秒结束引导时熄灯。空闲时腹灯熄灭，切换情绪时播放一次新情绪色的明暗变化。录音和呼吸引导使用同一套灯色计算，录音固定使用开录时的出光色，亮度随实际录入的声音同步变化。实际灯数和布局可在 `idf.py menuconfig` 的 `Zhihu board` 中调整，马达和 FSR 接线后也在此启用。[板级配置和验收步骤](docs/功能框图.md#灯环马达与捏握)

在电脑的 S3 联调页或看山食堂连接设备后，打开「灯效设置」。可选择全灯同步、单圈扩亮或九宫格，并调整总亮度、最小光晕和单圈起点。点「试调」即时预览，点「保存到设备」写入板载 NVS。未保存的试调在断线后自动撤销，已保存的配置在重启后自动加载。[灯效设置协议](docs/功能框图.md#灯效设置)

SDP31 也可在同一菜单填写 SDA、SCL、I²C 地址和安装方向。网页会显示原始压差。呼吸判定在完成校准后使用有效压差，缺少有效压差时用 GPIO42。[SDP31 配置与校准](docs/功能框图.md#sdp31-数字压差)

可另行构建「麦克风备用气流」联调版，在只有麦克风可用时检查声学吹气判定。该版用已有 INMP441 采样计算相对幅度，网页显示校准状态和使用的输入源。[备用气流构建与验收](docs/功能框图.md#麦克风备用气流)

电池电压可经分压后接入空闲的 ADC1 引脚。在同一菜单设置采样 GPIO、实际分压比及电量估算端点。网页显示电池端电压和估算百分比。该输入默认关闭。[电池电压配置与验收](docs/功能框图.md#电池电压与电量)

应用代码位于 `components/app/`，板级配置位于 `components/bsp/`，新增外设驱动放在 `components/drivers/`，BLE 和 Wi‑Fi 适配放在 `components/connectivity/`。组件之间的依赖规则见 [AGENTS.md](AGENTS.md)。

**蓝牙连接**　V12-0603 在开机、断连或待机未连接时按下鼻键后以 100 ms 间隔广播 `Zhihu-S3`，30 秒后转为 250 ms。设备同时接受一个客户端，已连接时会暂停广播。手机或网页找不到设备时，可在 ESP-IDF 终端运行 `python .\tools\usb_ota.py --port COM12 --ble`，端口按实际填写。该命令通过 USB 读取板端蓝牙地址、广播间隔和连接状态。若显示已连接，请先断开原客户端。默认开发板保留 1000 ms 的待机和断连广播间隔。[构建和验证步骤](docs/功能框图.md#低功耗蓝牙广播)

## 构建和升级

### 送印板 V12-0603

**省电与唤醒**　空闲 10 秒后调到待机亮度，停止麦克风时钟。5 分钟无操作后熄灯，关闭马达和蓝牙，电池供电时芯片进入轻睡眠。单按 SW4 唤醒并恢复广播，松开后再单击开始 90 秒呼吸，或长按 1 秒录音。连接电脑时保留 USB 升级通道，拔掉数据线后自动进入轻睡眠。设备已经休眠时，先按 SW4 唤醒再接电脑。[低功耗和验证方法](docs/功能框图.md#v12-低功耗与-sw4-唤醒)

在 ESP-IDF 5.5.4 终端从仓库根目录运行 `python .\tools\build_v12.py`。脚本在 `build\v12-0603\` 独立构建，核对生效的板型、闪存、外设、分区和应用镜像。它只生成文件，不连接设备。J2 沿用 3 V ERM 配置，马达型号未确定时先断开 J2。

| 使用场景 | 该目录下的文件 | 操作 |
| --- | --- | --- |
| 全新空白板首次烧录 | `Pocket-shan-V12-0603-FirstFlash.zip` | 按包内 `README.txt` 的四个地址写入。该包会初始化 OTA 记录，仅用于空白板 |
| 已运行本项目 USB OTA 的 V12 | `Pocket-shan-V12-0603-OTA.bin` | 使用下面的命令，明确指定镜像路径。应用镜像不可写到地址 0 |

将 `COMx` 换为 V12 实际端口，先用前两条命令确认启动状态和双 OTA 槽、6 MiB 录音区。升级后核对 `--info` 返回的 ELF SHA-256 与构建输出一致。

```powershell
python .\tools\usb_ota.py --port COMx --info
python .\tools\usb_ota.py --port COMx --layout
python .\tools\usb_ota.py --port COMx .\build\v12-0603\Pocket-shan-V12-0603-OTA.bin
python .\tools\usb_ota.py --port COMx --info
```

### 已接线开发板

用 ESP-IDF 5.5.4 的终端，在项目目录运行。开发板上次使用 `COM9`，在命令中填写设备当前的原生 USB 串口。

```powershell
idf.py build
python .\tools\usb_ota.py --port COM9
```

默认上传 `build\zhihu.bin`。可以追加其他 ESP32-S3 应用镜像的路径，也可以执行 `python .\tools\usb_ota.py --port COM9 --info` 查询当前分区、镜像标识和恢复状态。运行前关闭占用串口的监视器。裸 PowerShell 也可以用本机 ESP-IDF 的 Python 运行上传脚本。

上传工具先核对应用镜像的段长度、校验字节和附带的 SHA-256，再打开串口准备写入。设备会在切换启动分区前执行最终校验。

新版固件支持 `python .\tools\usb_ota.py --port COM9 --layout` 读取实际的两个 OTA 槽和 6 MiB 录音区。若应用已启动但设备仍使用旧布局，升级命令会报告录音区待迁移并返回状态码 `2`。按[后续开发](#后续开发)的一次性步骤迁移分区表，再用 `--layout` 核对。

也可通过看山食堂本机页面的「USB 固件升级」操作。启动上位机的 `host/memo/serve.py --diagnostics D:\zhihu\web` 后，选择原生 USB 串口并查询当前固件，再选择生成的应用 `.bin`。本机服务和命令行复用同一上传与重启验证逻辑。[打开看山食堂](http://localhost:8767/)

板载录音区正在初始化、录音或处理文件时，设备会拒绝本次升级。上位机会提示等操作完成后再升级。

设备正常运行同一 ELF 镜像时会跳过上传，需要重写时可加 `--force`。最后一块之前发生传输中断，脚本会在同一 USB 设备上核对原镜像和分区，再从头重传，默认最多重试两次，可用 `--retries` 调整。Windows 在升级中变更 COM 号时，脚本按已识别的 USB 标识跟踪设备。最后一块开始传输后，脚本查询重启后的运行分区、ELF SHA-256 和启动状态来确认结果。若设备报告 USB 恢复模式，可以用同一入口选择修复镜像。

```powershell
& 'D:\Espressif\python_env\idf5.5_py3.11_env\Scripts\python.exe' .\tools\usb_ota.py --port COM9
```

连接开发板后，可用 `python .\tools\check_s3.py --port COM9 --monitor 10` 只读检查 USB OTA、BLE 状态、录音区和已配置外设。USB 检查使用 `pyserial`，BLE 检查使用 `bleak`。只检查 USB 时添加 `--usb-only`。

开发板重新枚举时，USB 检查会显示实际响应的 COM 端口。若设备回复缺少备用 OTA 槽，可用 `usb_ota.py --layout` 只读核对当前分区表。

引导、情绪同步、待机、录音、实物输入或板载记录专项验收如果同时指定 `--port`，工具先完成该串口的 USB OTA 检查。USB 检查失败时结束本轮专项验收。普通诊断可同时查看 USB 和 BLE 的独立结果。

从待机自动验收呼吸引导，可运行 `python .\tools\check_s3.py --guide-test all`，分别验证三种节拍的一口完整呼吸。要核对默认节拍连续十口，运行 `python .\tools\check_s3.py --guide-test default --guide-cycles 10`。工具订阅 BLE 状态通知，检查阶段顺序、时长、计数和马达指令。阶段内按设备剩余时间核对 100 ms 脉冲及连续脉冲间的 80 ms 间隔。测试结束时发出停止指令，核对待机状态和两次停止提示。实物震动、出光和传感器读数仍需直接观察。多个同名设备同时广播时用 `--address` 选择。

验收默认开发板实体鼻键时，设备空闲并断开网页连接后运行 `python .\tools\check_s3.py --nose-guide-test`。按终端提示短按鼻键，等默认 4–2–6 节拍完成五口并进入第六口后长按鼻键 2 秒。工具通过 GPIO2 按压回报和 BLE 状态核对校准、阶段、亮度、马达指令及长按约 2 秒后回待机，仅订阅和读取设备。

验收三轮练习时，运行 `python .\tools\check_s3.py --guide-test all --guide-three-rounds`。工具检查各节拍的三轮顺序、3 秒完成阶段和设备自动回待机。成功完成时由设备自行结束练习。

设备空闲满 60 秒会让麦克风进入待机，鼻键和 BLE 仍可唤醒引导或录音。运行 `python .\tools\check_s3.py --standby-test` 可自动验收麦克风待机、默认引导唤醒、引导期间持续采样，以及停止后约 60 秒重新待机和采样计数稳定。开始前让玩具空闲，并断开网页的 BLE 连接。

验收情绪回报与断线持续引导时，断开网页蓝牙，让设备待机并保持松手，再运行 `python .\tools\check_s3.py --emotion-link-test`。工具从写入情绪命令前计时，要求 5 秒内收到目标情绪和输出色值。随后断开蓝牙 13 秒，重连同一设备核对启动标识、情绪、节拍和呼吸计数。工具会尝试停止本次引导，设备保留验收时选的新情绪。手机点击到实际灯环换色的时间按实物流程测量。

从待机验收录音和蓝牙传输，可运行 `python .\tools\check_s3.py --record-test 5 --output .\recordings\ble-5s.opus`。工具经 BLE 完整下载录音，核对 Ogg 页 CRC、结束页和容器样本数。有可用 FFmpeg 时，还会解码并核对 48 kHz 单声道的实际样本数。FFmpeg 默认从 `PATH` 查找，也可用 `--ffmpeg` 指定可执行文件路径。系统找不到 FFmpeg 时，输出会标明只完成传输和容器校验。通过本次检查后才保存到指定的新文件。板上录音保留，可继续用网页管理。运行前断开网页蓝牙连接。

用 `python .\tools\check_s3.py --record-test 15 --record-standby-test --output .\recordings\ble-standby.opus` 验收待机唤醒和录音期间持续采样。工具先确认麦克风处于待机，在录音期间读取两次采样计数。自动保存后，再核对约 60 秒进入待机且采样计数稳定。检查通过后才下载和导出。录制至少 15 秒，保持玩具空闲并断开网页的 BLE 连接。

默认录音验收走 `0006` 分块读取。要单独验收网页使用的 `0007` 窗口通知，可运行 `python .\tools\check_s3.py --record-test 5 --transfer window --output .\recordings\ble-window-5s.opus`。窗口验收要求每个窗口都按连续偏移收齐。在单连接验收中，超时、断线或响应数据有误都会使本次验收失败。

要验收断线续传，可运行 `python .\tools\check_s3.py --record-test 10 --transfer window --reconnect-test --output .\recordings\ble-resumed.opus`。工具收完第一个窗口后主动断开，重连同一 BLE 地址，核对录音的编号、大小、元数据。默认会复读已接收的字节，再从原偏移下载剩余部分。该选项也适用于分块模式和 `--nose-record-test`。使用窗口模式时录音需要超过一个 4 KiB 窗口，太短时可延长录制并对麦克风说话。验收只在校验成功后导出文件，板上的录音可继续由网页接收。

要验收录制中断开蓝牙后仍能保存，可运行 `python .\tools\check_s3.py --record-test 10 --record-offline-test --output .\recordings\ble-offline.opus`。工具等到实际采集开始便断开蓝牙，设备离线完成录音后再重连。它会核对同一设备和启动标识、新录音的样本数和整段 SHA-256，通过后才导出。录制时长至少 5 秒，可使用 `--transfer window` 验收窗口下载。录制中断线和下载续传分别运行。

验收新版固件的 SHA-256 时，在录音验收命令中加入 `--require-fingerprint`。工具要求设备返回对应录音的摘要并校验完整文件。配合 `--reconnect-test` 使用时，工具要求两次连接返回相同摘要，再从原偏移下载剩余部分，最后核对整段文件。

设备报告录音错误时，即使已保存新文件，本次验收仍记为失败。工具会显示已保存的板载编号，便于在上位机按编号找到并导出这段录音。

要验收鼻键录音手势，断开网页蓝牙，在设备待机时运行 `python .\tools\check_s3.py --nose-record-test --transfer window --output .\recordings\nose-record.opus`。按提示长按鼻键 1 秒开始，继续按住并说话，按提示松手保存。命令根据设备的按键和录音状态回报核对本次操作，收齐并校验音频后才写入文件。也可省略 `--transfer window`，使用默认分块下载。

要验收 PRD 的 60 秒自动停录，加入 `--nose-auto-stop` 并选择新的输出文件。长按 1 秒开始后持续按住鼻键直到自动停录。工具核对一次鼻键按压、设备自行停录以及保存的 2,880,000 个样本，再按所选方式下载并校验音频。请确保板载空间能容纳一段 60 秒录音。

运行 `python .\tools\check_s3.py --breath-archive-check` 可检查设备保存的全部呼吸记录。用 `--save-breath-baseline` 保存 JSON 基线，重启并完成至少一口新呼吸后，用 `--compare-breath-baseline` 核对同一台设备的重启前记录。[跨重启验收步骤](docs/功能框图.md#跨重启记录验收)

在同一块开发板上联合验收 USB 原声和 BLE 引导，可运行 `python .\tools\check_s3.py --usb-guide-test --port COM9 --output .\recordings\usb-guide.wav`。先断开网页蓝牙连接并让开发板待机；发现多个同名设备时，增加 `--address` 指定与 USB 串口对应的设备。工具在首个呼气阶段启动 10 秒原声录音，检查呼吸历史在录音结束后补写，再核对 USB OTA 仍可查询。通过后才输出 WAV。

验收已接线的 GPIO2 鼻键、GPIO42 气流 DO 和 INMP441 时，运行 `python .\tools\check_s3.py --input-test`，按终端提示按鼻键开始、先完成一口安静呼吸、再在呼气阶段持续吹气，最后按鼻键结束。工具只读取和订阅蓝牙回传，核对按键边沿、呼吸判定和麦克风非零采样。验收前后的静止电平一致时，输出两个 GPIO 的原始电平。

加上 `--input-hold-test` 可实物验收持续气流。按提示用小风扇等可控气流源跨两次呼气保持气流，检查 GPIO42 只记一口。停气等待释放，随后在下一口重新触发，工具检查能再次计入。

可以用 `python -m unittest discover -s tests -p 'test_usb_ota*.py' -v` 运行模拟串口回归测试。

### 构建模拟外设版本

模拟版本提供按键、气流和捏握输入，并以 1 kHz 测试音驱动 USB 原声和板载录音。使用独立构建目录，日常 USB OTA 仍使用 `build/zhihu.bin`。

```powershell
idf.py -B build/mock -D SDKCONFIG=build/mock/sdkconfig -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.mock.defaults" build
python -m unittest discover -s tests -v
```

电脑端测试覆盖 USB 录音、OTA 串口协议和呼吸验收逻辑。安装 GCC 或 Clang 后，同一命令也会编译并测试应用状态机、录音删除确认和模拟麦克风驱动。录音存储测试编译 ESP-IDF 自带的 Mbed TLS SHA-256 实现，使用自定义安装路径时，可通过 `IDF_PATH` 指定。

## 后续开发

- 在新固件中保留 `usb_ota` 组件，将 BSP 和应用启动检查结果传给 `usb_ota_start(status)`。服务启动后根据检查结果确认新应用、回滚或进入有线恢复。[启动恢复规则](docs/功能框图.md#usb-ota-恢复)
- 原生 USB Serial/JTAG 串口用于 OTA 协议。应用日志走 UART0。保持原生 USB 管脚和控制器可用。
- 当前分区表适用于 16 MiB 闪存，并分配了 6 MiB 录音区。首次安装运行 `idf.py -p COM9 flash`。已刷过本项目旧分区表的板子，迁移时可单独更新 `0x8000` 的分区表，再用 USB OTA 安装应用。此方式保留两个应用的起始地址和 OTA 数据。日常应用升级使用上面的 `usb_ota.py`。

```powershell
idf.py build
python -m esptool --chip esp32s3 --port COM9 --after watchdog_reset write_flash 0x8000 build/partition_table/partition-table.bin
python .\tools\usb_ota.py --port COM9
```

如果首次烧录后芯片停在 ROM 下载模式，用 USB 触发一次看门狗复位。复位时 COM 口可能短暂消失，重新出现后运行第二条命令确认服务已经启动。

```powershell
python -m esptool --chip esp32s3 --port COM9 --after watchdog_reset flash_id
python .\tools\usb_ota.py --port COM9 --info
```
