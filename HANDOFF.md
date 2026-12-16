# Gemini HD Bridge 交接记录 · 2026-12-17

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

## 下一步

1. 优先研究接收器。Windows 直插实测 045E:028E，XInput 单接口，IN 81 每 1 ms、OUT 01 每 8 ms。观察到 20 字节报告，标准接口电量表现为有线。历史 1A34:F517 曾出现于同端口，尚未证明同一设备或 Switch 模式。
2. 经用户同意进行原始 USB 抓包，比较静止、按键、晃动、截图、单侧断开时字节 14–19、其他报告和时间间隔。确认能否获得电量、体感及连接状态。避免猜测发送厂商指令。
3. 评估 Android 伴侣应用。玩影 1.8.5 极客版静态分析提示 FF00 服务、FF01 状态、FF02 命令，Xbox 模式仅按键测试。Gemini 尚无该服务，兼容性未验证。第三方 APK 未纳入仓库。先确定接收器能力，再做按键配置、诊断等。
4. 验收统一固件两端按键、扳机、摇杆、断线重连和连续故障。记录实际 BLE 协商间隔及延迟分布。8 ms 发送节流和 7.5–15 ms 连接请求均非端到端实测。
