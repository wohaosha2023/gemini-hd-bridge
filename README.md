# Gemini HD Bridge

ESP32-S3 固件。通过 USB Host 读取 Gemini 接收器，将手柄输入转发为 BLE HID 游戏手柄。

源码位于 [固件项目目录](Gemini_HD_Bridge_Portable_2026-09-19)。使用 ESP-IDF v5.5.1，在该目录下运行 `./tools/build.ps1 -Variant release` 构建。测试运行方法见 [主机测试脚本](Gemini_HD_Bridge_Portable_2026-09-19/tests/run_host_tests.py)。
