# 阶段 A：BLE 已知故障加固（修正版）

日期：2026-08-16

本版修正 generation 关闭时序、关键 callback 非丢失机制、恢复超时处理、GATTS 注册关系和自动故障测试。未开始 USB Owner（阶段 B）或 Health Monitor/SAFE_MODE（阶段 C）。HID 描述符、VID/PID、映射、震动格式和正常 125 Hz 输入行为未改。

## 修改文件

- `main/ble_gamepad.c`：BLE Owner、关键状态快照、generation、恢复、属性表解析、故障注入及内部测试。
- `main/ble_gamepad.h`：统计与调试接口。
- `main/app_main.c`：仅调试构建启用的串口命令入口。
- `main/Kconfig.projbuild`：默认关闭 `CONFIG_GEMINI_DEBUG_FAULT_INJECTION`。
- `main/CMakeLists.txt`：调试串口依赖。
- `sdkconfig.stage_a_debug.defaults`：单独的调试构建默认配置。

## generation 完整时序

```mermaid
sequenceDiagram
    participant O as BLE Owner
    participant G as GATTS/HIDD
    O->>O: 第10次真实 notify 失败
    O->>O: recovering=true，保存 closing generation/conn_id
    O->>G: 请求断开（generation 尚不增加）
    G-->>O: closing connection 的 DISCONNECT
    O->>O: 清理 pending、CCCD、拥塞、连接及震动状态
    O->>O: generation++
    O->>G: 重新广播
```

- CONNECT：仅在 `!recovering` 且事件 generation 等于当前 generation 时接受；旧 CONNECT 丢弃。
- WRITE（含 Input CCCD）：仅接受当前活动连接、当前 generation 且 `!recovering`；旧连接 WRITE 丢弃。
- CONGEST：规则同 WRITE，只能改变当前活动连接的拥塞状态。
- DISCONNECT：正常时仅接受当前活动连接和 generation；恢复中额外允许与 `closing_connection_generation`、`closing_conn_id` 同时匹配的关闭事件。清理后才递增 generation，因此它不会被误判为 stale。

## callback 关键事件非丢失机制

CONNECT、DISCONNECT、Input CCCD、CONGEST、ATTR TABLE ready、HID START、STOP 和 RECOVERY request 写入带序号的锁保护状态快照，然后用 task notification 唤醒 Owner。通知允许合并，但 Owner 按每个字段的序号差读取最终状态，因此不依赖容量有限的普通零等待队列。

普通队列只承载可覆盖/可丢的 OUTPUT 数据；`callback_events_dropped` 只统计这些非关键事件。测试指标 `critical_event_lost` 必须恒为 0。

## Notify 与恢复

发送条件为：

`gap_connected && hid_ready && notify_enabled && !recovering && !congested`

仅有 pending report 且真实发送 API 失败才累计 streak。退避依次为 20 ms、50 ms（第 2～3 次）、100 ms（第 4～9 次）。第 10 次只触发一次恢复。成功发送立即清零 streak。无输入的空闲期不会恢复。

断开等待超过 2 秒时，Owner 记录原因并执行一次幂等 HIDD stop/start；3 秒 guard timer 负责在 stop/start 卡死时调用 `esp_restart()`。不会强删任务，也不会永久停留在 BLE_FATAL。

## GATTS 注册调用链

1. BLE Owner 在 HIDD 初始化前调用 `esp_ble_gatts_register_callback(gatts_event_callback)`。
2. 全局最终注册函数只有应用包装器 `gatts_event_callback`。
3. ESP-IDF 5.5.1 官方 HIDD 初始化只注册 GATT application/service，不覆盖全局 GATTS callback。
4. 包装器开头对每个 GATTS 事件调用且仅调用一次 `esp_hidd_gatts_event_handler()`。
5. 官方 handler 不回调包装器，不存在递归。
6. OUTPUT Report 仍由官方 HIDD handler 生成 HIDD OUTPUT 事件，再由原震动队列/引擎处理。
7. Input value/CCCD handle 不使用固定 report 下标：代码解析实际 HID Report Map，跟踪 Report ID 与 Input/Output/Feature 主项目，再将 Report ID 1 的 Input 项与 `ESP_GATTS_CREAT_ATTR_TAB_EVT` 返回的真实 handle 表对应，并检查表长度与非零 handle。

## 故障注入与自动测试

Release 默认 `CONFIG_GEMINI_DEBUG_FAULT_INJECTION=n`。只有调试配置开启时才编译串口解析和以下命令：

- `fault ble_notify 1`
- `fault ble_notify 3`
- `fault ble_notify 10`
- `fault ble_disconnect_timeout`
- `fault ble_callback_drop`
- `test ble_recovery`

`test ble_recovery` 是不依赖手柄操作的确定性内部状态机/策略测试；它不伪装成真实 Android GATT 链路压力测试。

真机结果：

| 项目 | 结果 | attempts | success | failed | recoveries | duplicate | critical lost | final |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| single failure x10 | PASS | 20 | 10 | 10 | 0 | 0 | 0 | RUNNING |
| three failures x10 | PASS | 40 | 10 | 30 | 0 | 0 | 0 | RUNNING |
| ten failures x10 | PASS | 110 | 10 | 100 | 10 | 0 | 0 | RUNNING |
| congestion toggle x10 | PASS | 10 | 10 | 0 | 0 | 0 | 0 | RUNNING |
| recovery reentry x10 | PASS | 10 | 1 | 0 | 1 | 0 | 0 | RUNNING |
| stale generation x10 | PASS | 10 | 10 | 0 | 0 | 0 | 0 | RUNNING |
| callback pressure | PASS | 100 | 100 | 0 | 0 | 0 | 0 | RUNNING |
| idle no recovery | PASS | 0 | 0 | 0 | 0 | 0 | 0 | RUNNING |

测试过程中曾发现 `pdMS_TO_TICKS(8)` 在 10 ms tick 配置下变成 0，导致 Owner 忙循环并触发 Task WDT。现已改为至少等待 1 tick，并由新输入 notification 立即唤醒 Owner；修复后的真机自动测试和后续观察未再出现该 WDT。

## 构建与烧录

- Debug 构建：成功，已烧录并完成上述自动测试。
- Release 构建：成功，`0xcf9b0` 字节，应用分区剩余 `0x30650`（19%）。Release 二进制静态检查无调试命令字符串。

烧录 Release：

```powershell
cd ./firmware
. C:\esp\v5.5.1\esp-idf\export.ps1
idf.py -p COM3 flash monitor
```

正常日志应依次看到 HIDD/属性表 ready、开始广播、连接、Input CCCD enabled；有输入时 `notify_success` 增长且 fail streak 为 0。断开后应清理一次、generation 增加一次并恢复广播。不得出现关键事件丢失、重复 recovery、BLE_FATAL 停机或 Task WDT。
