# 真实游戏可靠性开发范围

日期：2026-08-16

## 结论

后续不再以 B4/B5 通用架构为开发目标，只处理真实使用中导致输入或震动不可用的问题。内部模型测试只能用于辅助检查，不能作为实际验收结果。

本文件是实施前范围基线；尚未完成的实际测试不得标记为 PASS。

## 1. 保留功能

### 必须保留

- USB IN 单一 Owner、单 transfer、在途对象不释放；
- USB OUT 单一 Owner、单个预分配 transfer、最多一个 in-flight；
- latest rumble overwrite；
- STOP 优先、duration 到期 STOP、旧 timer sequence 隔离；
- BLE Owner、关键事件保留、generation 清理；
- Input CCCD 的真实 write 回调和 `notify_enabled`；
- 长度 1 的输入 overwrite 队列；
- `esp_timer` 驱动的约 125 Hz BLE 输入节流；
- 中性输入发布接口；
- HID 描述符、VID/PID、映射和震动协议；
- USB 接收器真实枚举、IN/OUT endpoint 和已验证报告长度。

### 最小运行状态

- `HANDLER_STARTING`
- `HANDLER_RUNNING`
- `HANDLER_BLE_RECOVERING`
- `HANDLER_RESTARTING`

以及以下事实字段：

- USB IN/OUT 是否 PENDING；
- BLE 是否连接；
- Input CCCD 是否开启；
- Notify 连续失败次数；
- 最后 IN callback、有效输入、BLE 成功发送时间；
- 当前输入是否中性；
- 当前震动是否为零。

## 2. 暂停扩展或移出正常路径

以下代码暂不继续扩展；实施简化时从正常运行路径、Release 日志和公共接口中移除无关部分：

- Descriptor dump CLI；
- 通用 Control 请求接口和调试命令；
- RTC 详细故障快照；
- restart-loop Safe Mode、`USB_DISABLED`；
- 大型故障注入命令集合；
- 数百轮状态机模型测试；
- 通用 Health Monitor 原因分类；
- Debug USB Serial/JTAG；
- 与输入、震动、恢复无关的统计；
- B5 泛化压力框架。

Control transfer 已有的安全 Owner 生命周期基础可保留，不能释放仍在途对象，但不再建设通用请求平台。

## 3. 简化代码修改范围

计划只修改下列文件：

| 文件 | 最小职责 |
| --- | --- |
| `main/usb_host_service.c/.h` | 四态 Handler、500 ms IN 无进展判定、一次性重启锁存、10 秒单行日志 |
| `main/gemini_receiver.c/.h` | 提供 IN PENDING、是否收过有效报告、最后 callback 时间；后续仅在有原始证据时增加 controller link 字段 |
| `main/ble_gamepad.c/.h` | CCCD 3 秒 deadline、最多三次受控重连、Notify 10 次真实失败恢复、有限协作断开命令/确认 |
| `main/input_mapper.c/.h` | 中性缓存、每次故障只发布一次、禁止重连后先发送旧按键 |
| `main/rumble_engine.c/.h` 与 `main/usb_out_owner.c/.h` | 保留既有单 transfer/STOP/sequence；只接入恢复清零和 500 ms 事实字段 |
| `main/app_main.c` | 启动最小 Handler；不增加 Debug 平台 |

不修改 HID 描述符、VID/PID、按键/摇杆映射、震动格式和正常节流周期。

## 4. CCCD 3 秒恢复流程

1. 收到当前 generation 的 BLE CONNECT；
2. 等待 security/auth complete 且 HIDD/属性表 ready；
3. 设置当前连接的 3 秒 CCCD deadline；
4. 收到正确 Input CCCD handle 的 `0x0001`：取消 deadline，进入 `HANDLER_RUNNING`；
5. 3 秒到期仍未开启：锁存一次 `HANDLER_BLE_RECOVERING`，清除板内旧输入并尝试发布一次中性状态，清零板内震动；
6. BLE Owner 主动断开当前 peer；
7. 允许 closing generation 的 DISCONNECT，完成旧连接清理后才 generation++ 和重新广播；
8. 每次必须等待旧连接清理，禁止快速重复断开；
9. 最多连续三次 3 秒失败；
10. 三次后保持广播，并将下一次可接受连接时间限制为每 5 秒一次；不重启 ESP32，仅增加简短 `ble_recovery_count`。

CONNECT、CCCD 和 DISCONNECT 仍通过现有关键事件保留机制交给 BLE Owner，不在 callback 内执行恢复。

## 5. USB 500 ms 无进展恢复流程

唯一触发条件必须全部满足：

- USB device 已打开；
- interface 已 claim；
- IN transfer 当前为 PENDING；
- 当前 USB generation 已收到过有效 20 字节报告；
- Handler 当前是 RUNNING；
- 连续 500 ms 没有 IN callback。

触发后：

1. 原子地只锁存一次 `HANDLER_RESTARTING`；
2. 清除板内最后按键并发布一次中性输入；
3. 清零板内震动并锁存 STOP；
4. 向 BLE Owner 投递一次主动断开请求；
5. 最多等待 200 ms 的 Owner 确认；
6. 不 halt/free/release 仍在途的 IN、OUT 或 Control transfer；
7. 无论 BLE 是否确认，唯一一次调用 `esp_restart()`；
8. 不尝试 USB 局部重建。

同一故障的中性报告、BLE 请求和 restart 均只能执行一次。

## 6. BLE Notify 失败

仅当新有效 USB 报告已经映射、BLE 当前连接且 CCCD 开启，并且实际 Notify API 返回失败时才累计。

- 成功一次：立即清零 streak；
- 连续 10 次失败：一次中性状态、清旧缓存、清震动、BLE Owner 主动断开并按 generation 正常清理后广播；
- 空闲、无 pending、未连接或 CCCD 未开启：不累计。

## 7. 实体手柄连接字段对比

### 当前已有证据

- 已确认输入报告长度为 20 bytes，正常以 `00 14` 开头；
- byte 2/3 是按键，byte 4/5 是扳机，byte 6–13 是摇杆轴；
- 历史正常在线原始样本中 byte 6/8 等低位会高频变化，不能作为在线位或报告序号；
- byte 14–19 在当前可见正常样本中多为零，但没有关机/重连对照，不能认定其含义。

### 缺失证据

现有日志没有三组带明确边界的完整原始样本：

1. 正常连接稳定 3–5 秒；
2. 实体手柄关机后接收器仍在线 3–5 秒；
3. 实体手柄重新开机并重新连接后 3–5 秒。

因此当前结论是：**尚未找到可靠的无线在线位、链路位、报告序号或电量字段。** 暂不实现实体手柄断链判断，也不使用“500 ms 报告内容不变化”判断断链。

后续只需一次最小原始采样，每阶段保留首帧、变化帧集合和每个 byte 的唯一值/变化频率；确认明确字段后才接入中性/震动 STOP。

## 8. 最小日志

Release 每 10 秒仅一行：

`usb_rate last_in_age ble_connected cccd notify_success notify_failed notify_fail_streak usb_restart_count ble_recovery_count controller_link out_in_flight`

异常只输出一次：原因、IN/OUT PENDING、BLE/CCCD、是否已中性、是否已清震动。不输出逐报告日志。

## 9. 构建基线

当前正常 Release 已重新构建并刷入：

- ESP-IDF 5.5.1；
- 配置文件：`sdkconfig.release`；
- Debug BLE/USB fault injection 均关闭；
- 二进制大小：858304 bytes；
- SHA-256：`D579360DCBED2BC9F690FF302FCC50375FE0ABD64F48BD01B82A34EB24BE7208`；
- 启动实机验证：USB STARTING → ENUMERATING → CLAIMING → RUNNING；IN/OUT/Control 启动成功；BLE 广播、连接、认证成功。

这只是修改前 Release 基线，不代表上述简化恢复逻辑已经实现。

## 10. 实际使用测试现状

| 测试 | 当前结果 |
| --- | --- |
| 正常玩游戏 2 小时 | 未执行，不得判定 |
| 静置 10 分钟后继续操作 | 未形成新方向下的完整记录 |
| 实体手柄关机再开机 | 缺少三阶段原始报告，未验收 |
| Y700 关闭再开启蓝牙 | 历史上可重连，但未按新固件重新验收 |
| Y700 断开后重新连接 | 阶段 A 曾成功；直接 ESP 重启曾出现连接但无 CCCD |
| 快速按键和摇杆 30 分钟 | 未按新固件执行 |
| 左/右/双侧震动及 STOP | 历史实机均感受到，STOP 路径已验证 |
| 震动过程中手柄关机 | 未执行 |
| 自然 USB 无进展后自动重启 | 历史自然故障被捕获并重启，最终 BLE CCCD 未自动恢复，因此整体 FAIL |
| 重启后自动恢复 CCCD 和输入 | 当前 FAIL/未解决；曾连接、认证成功但 120 秒无 CCCD write |

历史压力数据只能作为性能参考：已有约 30.9 分钟日志中，重启前 USB/BLE 约 1 kHz/124.47 Hz，重启后 USB 自动恢复约 990.52 Hz；但 BLE CCCD 未恢复，所以不能作为最终 PASS。

## 11. 实施顺序

1. 先实现 CCCD 3 秒受控重连和最小四态 Handler；
2. 再把 USB 判定收敛为唯一 500 ms IN callback 超时并执行整机重启；
3. 合并一次性中性缓存和震动清零；
4. 删除 Release 中无关统计与通用诊断路径；
5. 采集实体手柄在线/关机/重连三组原始报告；
6. 构建并刷入；
7. 只执行十项真实使用测试。

