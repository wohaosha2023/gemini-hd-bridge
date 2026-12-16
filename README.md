# Gemini HD Bridge

ESP32-S3 USB Host → Bluetooth LE HID 手柄桥接固件。Android 和 iOS 共用同一份固件及 Xbox Series 风格的 16 字节输入报告。蓝牙名称为 **Gemini HD Bridge**。

## 连接

将 Gemini 接收器接到开发板的 USB Host 口，给板子供电，在手机的蓝牙设置中配对。切换手机前，先断开原手机的连接。如果系统缓存了旧版手柄映射，忽略旧配对后重新连接。

## 构建

使用 ESP-IDF v5.5.1，在仓库根目录执行以下 PowerShell 命令。脚本支持通过 `-IdfPath` 和 `-ToolsPath` 指定安装目录。

```powershell
./firmware/tools/build.ps1 -Variant release
```

输出目录为 `%USERPROFILE%/esp/builds/gemini-hd-bridge-release/`，应用镜像为 `gemini_hd_bridge.bin`，完整烧录布局见同目录的 `flash_args`。调试构建使用 `-Variant debug`。

## 验证

前代 Series 固件已在 iPhone 上确认识别及基本输入。统一版仍需 Android 和 iOS 真机验收。检查双摇杆方向、扳机独立行程、View/Menu、方向键和断线重连。接收器未提供独立 Share 输入。

Windows 主机回归测试需要 Python 和 Zig，运行 `python firmware/tests/run_host_tests.py --cc C:/path/to/zig.exe`。

## 项目结构

- [firmware/main](firmware/main) 包含 USB、输入映射、蓝牙和恢复逻辑。
- [firmware/tests](firmware/tests) 包含 USB 主机回归测试。
- [firmware/tools](firmware/tools) 包含构建脚本。
- [docs](docs) 包含硬件、接收器协议和历史设计资料。legacy 文档仅记录旧版行为。

重装后从 [开发交接与下一步](HANDOFF.md) 继续。
