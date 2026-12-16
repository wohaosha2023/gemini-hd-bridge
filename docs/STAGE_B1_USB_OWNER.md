# 阶段 B1：USB Owner 与 IN transfer 生命周期

日期：2026-08-16。结论：B1 通过；B2（OUT/震动所有权）尚未实施。

## Callback 实际执行上下文

ESP-IDF 5.5.1 `components/usb/include/usb/usb_host.h` 明确规定：

- Device event callback 在调用该 client 的 `usb_host_client_handle_events()` 的任务上下文执行（第 92 行）。
- 非 Control transfer 完成 callback 在同一上下文执行（第 622 行），所以 IN 和 OUT callback 均属于 USB Client task。
- Control transfer 完成 callback 同样在该上下文执行（第 641 行）。
- 本项目只有 `usb_owner` 任务调用 `usb_host_client_handle_events()`，因此它是唯一 Client/IN Owner；IN callback 可直接复制最新报告并立即重提同一个预分配 transfer，无需增加约 1 kHz 的跨任务事件队列。

## 原竞态路径

原实现有两个并发提交者：

1. `input_transfer_callback()` 完成后立即 `usb_host_transfer_submit()`；
2. `input_recovery_task` 每 250 ms 观察普通布尔状态后也会提交同一 transfer。

API 返回与 `transfer_pending` 更新不在同一原子 Owner 上下文，两个路径可同时认为 transfer 未 pending。停止路径还会在 endpoint flush 后只等待一秒，无论 callback 是否确认退出都继续 free，存在在途释放/UAF。B1 已删除 recovery task 和这些共享布尔变量。

## 修改文件

- `main/usb_host_service.c`：USB Client task 升级为 Owner；设备生命周期回调直接在 Owner 执行；删除可满的设备事件队列和 descriptor worker；加入 Owner 状态机、generation 和 60 秒统计。
- `main/gemini_receiver.c/.h`：IN transfer 状态机、单 Owner 提交、长期复用、安全取消、generation 和统计。
- `main/input_mapper.c/.h`：保持长度 1 overwrite，仅让提交函数返回是否覆盖，用于统计；映射和 125 Hz 定时路径未改变。
- `tools/b1_usb_monitor.py`：无复位串口采样与日志保存。

没有修改 `ble_gamepad.c/.h`、HID 描述符、VID/PID、按键/摇杆映射、震动报告格式或阶段 A 的 BLE Owner/125 Hz 路径。

## USB Owner 状态机

`STOPPED -> STARTING -> ENUMERATING -> CLAIMING -> RUNNING`

设备离开时：`RUNNING -> CANCELLING -> REINITIALIZING -> STARTING`。

提交失败进入 `RETRYING` 的 IN 子状态有限退避；不可安全关闭进入 `FATAL` 后调用 `esp_restart()`，不会永久停机。全部状态转换只由 Owner 执行。DEV_NEW/DEV_GONE 直接在 Owner callback 中处理，不经过可丢队列。

## IN transfer 生命周期

`FREE -> SUBMITTING -> PENDING -> COMPLETED -> SUBMITTING` 为正常循环。

- submit 失败：`SUBMITTING -> ERROR`，20 ms 后由同一 Owner 重试。
- 停止：`PENDING -> CANCELLING`，halt/flush 后仍保留对象；明确收到 `CANCELED`/`NO_DEVICE` callback 才进入 `CANCELLED` 并释放。
- PENDING/SUBMITTING/CANCELLING 的重复提交被拒绝并计数。
- transfer 预分配并长期复用；callback 热路径无逐报告日志、无动态分配。

## Generation

每个成功打开并建立的新 USB device 生命周期递增一次 generation。transfer 保存提交时 generation。callback 必须同时满足对象指针和 submitted generation 匹配；旧 callback 只增加 `stale_callbacks`，不重提、不释放、不改变新对象。新 generation 不会在旧 IN transfer 明确退出前启动。

## 构建与内部检查

- ESP-IDF 5.5.1 Release 构建通过。
- BIN：846832 bytes（0xCEBF0），应用分区剩余 19%。
- `input_recovery_task`、旧 `transfer_pending/retry_allowed` 及强删恢复任务均已不存在。
- 实机 212121 个 callback 中：submit failures=0、duplicate submit=0、stale callback=0。
- 未出现 Task WDT、崩溃、USB_FATAL 或 BLE 恢复。

B4 的可控 submit/stale/cancel 故障注入尚未提前实现；本项内部检查覆盖正常状态循环、Owner 唯一提交路径和实机长序列不变量。

## 实测速率（连续窗口）

| 指标 | 阶段 A | B1 |
|---|---:|---:|
| USB callback/valid | 约 948.89 Hz | 212121 / 212121 |
| USB average | 948.89 Hz | 914.72 Hz |
| USB min/max | 0.241/124.116 ms | 0.106/118.889 ms |
| USB p95/p99 | 1/2 ms | 2/2 ms |
| submit attempts/failures | 未分项 | 212122/0 |
| duplicate/stale | 未分项 | 0/0 |
| reports overwritten | 未分项 | 183192 |
| BLE attempts/success | 7555/7545（含注入失败） | 20604/20604 |
| BLE average | 124.97 Hz | 124.96 Hz |
| BLE min/max | 6.195/24.162 ms | 5.338/31.152 ms |
| BLE p95/p99 | 8/9 ms | 9/9 ms |

USB 平均速率较阶段 A 样本低约 3.6%，仍保持约 1 kHz 能力；p99 未退化。BLE 速率基本不变。Owner callback 墙钟最大值为 32.35 ms；该值包含任务被抢占时间，是单次离群值，后续 B5 压测需继续跟踪。

日志：`logs/gemini_stage_b1_usb_ble_final_180s.log`、`logs/gemini_stage_b1_continuous_70s.log`。

## B1/B2 边界

OUT/震动代码仍是阶段 A 实现；B1 仅由 Owner 发起 attach，没有重构 OUT 提交。`rumble_engine` 的 alloc/submit/free 和 timer 竞态明确留给 B2，不能把当前结果解释为完整 USB 唯一所有权已经覆盖 OUT。Control transfer 文件目前不在正常启动路径运行，其 Owner 化、有限超时和关键命令属于 B3。
