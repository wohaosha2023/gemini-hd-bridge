# Gemini HD Bridge 交接记录 · 2026-12-24

重装后请先读 README.md、本文件和 docs/RECEIVER_PROTOCOL.md。工程位于 firmware，开发目标为 Android 与 iOS 使用同一固件、无需切换模式，游戏中尽量降低输入延迟、避免卡键和断连，异常自动恢复。

## 恢复开发

- 安装 Git、ESP-IDF v5.5.1（ESP32-S3 工具链、Python 环境）。执行 git clone https://github.com/wohaosha2023/gemini-hd-bridge.git，进入仓库。
- 在 ESP-IDF PowerShell 中进入 firmware，执行 idf.py -B build -D SDKCONFIG_DEFAULTS=sdkconfig.release -D IDF_TARGET=esp32s3 build。也可从根目录使用 README 所列脚本，按实际安装位置传入 -IdfPath 和 -ToolsPath。
- 根目录运行 python firmware/tests/run_host_tests.py --cc Zig可执行文件完整路径。USB 接收器和控制端点两组主机测试上次通过，实际无线故障恢复时间尚未测量。
- images 保存四套独立的完整烧录文件。按照 images/SHA256SUMS 核对。板为 ESP32-S3 16MB Flash / 8MB PSRAM。只有明确要求烧录时才操作。进入选定镜像目录，在 ESP-IDF 环境按实际端口替换 COM5：
  python -m esptool --chip esp32s3 -p COM5 -b 460800 write_flash --flash_mode dio --flash_freq 80m --flash_size 16MB 0x0 bootloader.bin 0x8000 partition-table.bin 0x10000 gemini_hd_bridge.bin

## 版本与现场

- unified 为当前源码 1.0.0-rc.1，名称 Gemini HD Bridge。构建通过，165 字节 HID 描述符与 Series 镜像一致。未烧入，双平台仍需验收。
- xbox-series 为板子最后已知运行版 ios-series-test-1，Gemini iOS Series。用户确认 iPhone 识别且可用。xbox-one-s 为 ios-hid-test-2，也曾验证。android 为历史安卓构建。历史镜像只用于回退，当前源码只构建统一版。
- 旧文档描述多个开发阶段，以 firmware 实际源码为准。切换版本可能需要忽略旧蓝牙配对。手柄经第三方接收器 → USB Host → ESP32-S3 → BLE HID。不要将本地发送成功视为手机收到。

## 下一步（优先）｜魔派双子星二代免接收器直连

先验证双板方案。原版 ESP32-WROOM-32E（建议 4 MB Flash）通过经典蓝牙接收左右手柄输入并合并，经 UART 发送给现有 ESP32-S3 N16R8，再由 S3 通过 BLE HID 向 Android 或 iOS 输出一个手柄。S3 本身不支持经典蓝牙。该方案尚未实机验证，现有 USB 接收器路径保留用于对照和回退。

### 首次上板与验收顺序

1. **先单独验证输入板。** 拔掉接收器，在原版 ESP32 上运行 [Bluepad32 示例](https://github.com/ricardoquesada/bluepad32)。不要覆盖 S3。左、右分别进入 Switch 配对模式，记录发现名称、可读到的 VID/PID、识别类型、连接与断开原因。逐侧验证按键按下与松开、摇杆全量程及回中。若无法发现或已连接却没有输入，保留日志，先定位配对、识别或报告解析问题。
2. **再验证双侧同时输入。** 分别以左先、右先两种顺序连接，确认能区分两侧、同时操作、单侧掉线后另一侧可用、重连不串键。按正常握持方向核对横握映射，合成一个逻辑手柄。单独记录电量、陀螺仪、加速度计与震动是否可用，暂不假定支持。
3. **输入稳定后接入 S3。** 先用 UART，必要时评估 SPI。建议帧中包含序号、左右在线标志、完整按键和摇杆状态及校验。单侧断开清空该侧状态，链路超时释放全部输入。复用 S3 的 BLE HID 输出，保留 USB 输入选项，避免两条路径同时注入。
4. **端到端对照。** 在 Android 和 iOS 上分别验证识别、按键、扳机、摇杆、持续操作、断线重连及连续故障。与 USB 接收器方案比较实际延迟分布和卡键情况。双板通过后再评估单颗原版 ESP32 同时接收经典蓝牙并输出 BLE 的稳定性。

### 证据与未决问题

- Windows 直接连接 Mobapad-M6-Joy-L / R 后可见 FF12 和 D7F010E0 开头的厂商服务。拔掉接收器后双侧 BLE 连接保持约 100 秒，订阅 FF14 与 D7F010E2 未收到按键通知。经典蓝牙扫描未确认手柄身份。尚不能确定魔派的游戏输入协议，也不能据此排除经典蓝牙。
- USB 实测同一接收器未连手柄时枚举为 1A34:F517（Receiver Update，厂商 HID，双向 64 字节），未捕获有效的原始输入。首侧连接时切换为 045E:028E，第二侧加入时再次枚举。两种连接顺序均观察到此现象。XInput 单接口，IN 81 每 1 ms、OUT 01 每 8 ms。静止、按键、晃动测试中 20 字节报告的字节 14–19 均为零。不能仅凭重新枚举判断哪侧加入。
- [Bluepad32 兼容表](https://github.com/ricardoquesada/bluepad32/blob/main/docs/supported_gamepads.md#nintendo-switch-joy-con)列出一代 Joy-Con 和兼容第三方手柄，左右独立上报。未确认魔派 M6 实机兼容。[esp32-joycon-union](https://github.com/htappen/esp32-joycon-union) 可参考合并和输出设计，其[实现进度](https://github.com/htappen/esp32-joycon-union/blob/main/docs/03-implementation-status.md)仍有实机验证项。

## 暂缓事项与原方案验收

1. 接收器截图键、单侧断开和电量测试留作对照。避免猜测发送厂商指令。
2. 评估 Android 伴侣应用。玩影 1.8.5 极客版静态分析提示 FF00 服务、FF01 状态、FF02 命令，Xbox 模式仅按键测试。Gemini 尚无该服务，兼容性未验证。第三方 APK 未纳入仓库。先确定接收器能力，再做按键配置、诊断等。
3. 验收统一固件两端按键、扳机、摇杆、断线重连和连续故障。记录实际 BLE 协商间隔及延迟分布。8 ms 发送节流和 7.5–15 ms 连接请求均非端到端实测。
