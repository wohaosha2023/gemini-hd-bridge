# 阶段 B4 暂停与回退报告（2026-08-16）

## 结论

阶段 B4 暂不关闭，停止故障注入、跨重启和压力测试。本轮尚未验收的实验代码已回退，板卡已刷入正常 Release 固件。

Release 固件：

- 配置：`sdkconfig.release`
- `CONFIG_GEMINI_DEBUG_FAULT_INJECTION=n`
- `CONFIG_GEMINI_USB_FAULT_INJECTION=n`
- 文件大小：858304 bytes（0xD18C0）
- SHA-256：`D579360DCBED2BC9F690FF302FCC50375FE0ABD64F48BD01B82A34EB24BE7208`
- 烧录：成功，Flash hash verified
- 启动：成功，USB Owner 进入 RUNNING

## 已回退的实验改动

以下内容没有通过真实端到端验收，已从正常固件移除：

1. L4 重启前的 BLE Owner 协作断开请求与 500 ms 等待；
2. 跨重启后锁存一次中性 BLE 报告；
3. `fault ble_cooperative_disconnect` Debug 命令；
4. Debug 控制台直接安装并读取 USB Serial/JTAG 驱动；
5. 为上述实验增加的 BLE API、状态序号和构建依赖。

## 保留内容

此前已经验收的 B1、B2、B3 功能和协议保持不变。没有修改：

- HID Report Descriptor；
- VID/PID；
- 按键、摇杆映射；
- 震动 Output Report 格式；
- 正常输入与震动路径。

B4 原有 USB 无进展监测及安全保护代码保留，但本轮新增实验恢复路径未保留，B4 状态仍为“未关闭”。

## 本轮观察到的问题

### 1. L4 后 BLE CCCD 不自动恢复

直接重启的完整 120 秒日志表明：

- 重启后约 4.7 秒 Y700 自动建立 BLE 连接；
- bond 数量为 1；
- security/auth 成功；
- `gap_connected=1`、`hid_ready=1`；
- 120 秒内没有 Input CCCD write；
- `notify_enabled=0`；
- BLE Owner 停在 `HID_READY`；
- Notify attempts/success/failure 均为 0。

分类结论为 **B：已连接，但 Android 没有重新写 Input CCCD**。不是 CCCD 识别错误，也不是 RUNNING 状态机或发送路径错误。

### 2. 阶段 A 与直接重启行为不同

阶段 A 的正常 Owner 恢复日志曾显示：

- 本地主动断开请求 reason 0x13；
- 收到断开回调 reason 0x16；
- 旧 generation 清理后递增；
- Y700 后续重新连接、认证并写入 CCCD；
- 输入恢复。

B4 直接 `esp_restart()` 后则出现“连接和认证成功但没有 CCCD”。这证明两条路径在 Android 端的 HID 订阅恢复行为不同，但本轮协作断开实验没有完成最终端到端验证。

### 3. Debug 测试固件出现 USB 枚举异常

加入 USB Serial/JTAG Debug 输入驱动的测试固件曾出现：

- `USBH: Dev 0 EP 0 Error`；
- `ENUM: Bad transfer status 1: CHECK_SHORT_DEV_DESC`；
- USB Owner 长时间停在 STARTING；
- USB reports=0。

回退该 Debug 控制台改动并刷入 Release 后，同一接收器启动日志立即显示：

- STARTING → ENUMERATING；
- profile `intf=0 in=0x81 mps=64 out=0x01`；
- CLAIMING → RUNNING；
- IN、OUT、Control Owner 均成功启动；
- Device Descriptor 校验成功。

因此 Debug USB Serial/JTAG 驱动改动与枚举回退高度相关，至少在没有进一步隔离验证前不得重新加入正常构建。不能仅凭本次相关性断言它是唯一硬件层根因。

### 4. 构建目录混用

测试期间发现原 `build` 目录实际绑定 `sdkconfig.release`，所以最初发送的故障命令没有编入固件。随后建立独立 `build-debug` 并确认使用 `sdkconfig.debug`。后续必须固定：

- `build` / Release 只使用 `sdkconfig.release`；
- `build-debug` 只使用 `sdkconfig.debug`；
- 烧录前在日志中打印并核对配置来源；
- 不再根据文件夹名称推断构建类型。

## 未完成的验收项

以下项目没有 PASS 证据：

1. L4 后 Y700 自动重连并自动重新开启 CCCD；
2. L4 后输入和震动全自动恢复；
3. 包含一次真实 L4 的完整 30 分钟端到端压力；
4. 连续三次真实重启的 RTC 循环保护；
5. `usb recovery clear` 后重启及稳定 10 分钟自动清零的完整闭环。

因此不得声明 B4 完成。

## 后续建议

恢复 B4 时先使用不占用或重配置 USB Serial/JTAG 外设的故障控制通道，例如独立物理 UART，或由固件在 Debug 构建中按一次性 RTC 测试计划自动执行。先单独证明测试控制通道不会改变 USB Host 枚举，再重新验证 BLE 协作断开方案。

## 相关日志

- `logs/gemini_stage_b4_direct_restart_ble_120s.log`
- `logs/gemini_stage_b4_ble_layer_120s.log`
- `logs/gemini_stage_b4_e2e_real_debug.log`
- `logs/gemini_stage_b4_e2e_after_ready.log`
- `logs/gemini_stage_b4_wait_receiver_and_l4.log`
- `logs/gemini_release_after_b4_rollback_smoke.log`

