# 阶段 A 最终验收（2026-08-16）

结论：阶段 A 的 BLE 已知故障修复通过最终验收。阶段 B（USB Owner、严重竞态和 UAF）尚未实施。

## Tick 全工程检查

- `CONFIG_FREERTOS_HZ=100`，一个系统 Tick 为 10 ms。
- 所有需要实际等待的毫秒转换统一使用 `ms_to_ticks_min1()`，不会得到 0 Tick。
- `xQueueReceive(..., 0)` 仅用于 Owner 唤醒后清空队列/读取最新值，属于有意的非阻塞轮询。
- `portMAX_DELAY` 仅用于事件驱动任务等待。
- 原 `input_mapper` 的 `pdMS_TO_TICKS(8)` 已删除；不能再把 10 ms 系统等待描述为 8 ms/125 Hz。

输入路径现在是：USB 报告覆盖长度 1 队列；高精度 `esp_timer` 每 8000 us 唤醒 mapper；mapper 取最新报告并投递 BLE Owner；BLE Owner 事件驱动发送。因此 125 Hz 来源是高精度定时器，不是 FreeRTOS Tick。

## 60 秒真实速率

真实 Y700 恢复后的连续窗口：

| 项目 | 结果 |
|---|---:|
| USB reports | 165091（该计数为本次启动累计） |
| USB average | 948.89 Hz |
| USB min / max | 0.241 / 124.116 ms |
| USB p95 / p99 | 1 / 2 ms |
| BLE attempts / success | 7555 / 7545（含注入的 10 次失败） |
| BLE success average | 124.97 Hz |
| BLE min / max | 6.195 / 24.162 ms |
| BLE p95 / p99 | 8 / 9 ms |

24.162 ms 是孤立调度抖动，没有伴随 Notify 失败或重复恢复。

## Input value/CCCD handle 定位

当前实现明确依赖 ESP-IDF 5.5.1 官方 HIDD 属性表构造方式，不宣称完全动态：

1. 解析 Report Map，定位 Report ID 1 的 Input 项以及其在 Report 项中的顺序。
2. 用该顺序映射 `CREATE_ATTR_TAB_EVT` 返回的真实 handle 数组，并检查边界及非零值。
3. 读取实际 Report Reference Descriptor（0x2908）的值，强制验证为 `[1, 1]`（Report ID 1、Input）。
4. ESP-IDF 当前 GATTS 服务端 API 不能按 handle 查询每个属性的 UUID，因此 CCCD/Report Reference 的位置仍依赖 5.5.1 官方 HIDD 表结构。
5. 任一边界、handle 或 Report Reference 校验失败均拒绝置 `attr_ready`，并拒绝广播，不会向可疑 handle 继续发送。

真实启动确认日志：

```text
Input handles confirmed: report_id=1 value=0x0040 cccd=0x0041 report_ref=0x0042
```

## 真实 Y700 恢复测试

Debug 固件在 Y700 已连接、Input CCCD 已开启并处于 RUNNING 时自动执行 `fault ble_notify 10`：

1. 真实 pending report 连续产生 10 次模拟 Notify 失败。
2. 仅一次 `RUNNING -> RECOVERING`，`recovery #1`。
3. 主动断开 generation 2；允许 closing connection 的 DISCONNECT 完成清理。
4. 清理后 generation 只递增一次至 3，并重新广播。
5. Y700 重连，Input CCCD 重新开启，回到 RUNNING。
6. generation 3 的中性报告只发送一次。
7. 最终 `duplicate_recovery=0`、`critical_event_lost=0`、`recoveries=1`、`neutral=1`。
8. 未出现 Task WDT；未停留在 BLE_FATAL。
9. 恢复后收到 8 个 Output Report，原震动处理路径保持可用。

Android 在前一次固件重启后曾受旧 CCCD/配对缓存影响，需要删除旧配对并重新配对；最终恢复测试中的断开、再广播、重连和重新订阅均有串口日志确认。

测试后段观察到 USB 接收器发生重新枚举。这属于阶段 B 的 USB 生命周期问题；期间 BLE 状态未重复恢复，USB 恢复后 BLE Input/Output 继续工作。

完整日志：`logs/gemini_stage_a_y700_live_recovery_final.log`。

## 构建结果

- Debug：成功，故障注入开启，BIN 870992 bytes。
- Release：成功，故障注入关闭，BIN 854480 bytes，应用分区剩余 19%。
- Release ELF 中不存在 `fault ble_notify`、`test ble_recovery` 或 Debug 故障注入提示字符串。
- 开发板当前保留 Debug 固件，便于继续验证；量产/日常使用应烧录 Release。

