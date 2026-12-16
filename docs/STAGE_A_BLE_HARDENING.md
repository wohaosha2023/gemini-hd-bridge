# 阶段 A：BLE 已知故障加固

日期：2026-08-16  
范围：审计项 B1、B2、B3、B4、B5、B6、B7、L1。  
未实施：USB Owner、Health Monitor、Task WDT、SAFE_MODE、故障注入代码和长时间压力测试。

## 修改文件

- `main/ble_gamepad.c`
  - 新增 BLE Owner 状态机和单一发送所有者。
  - 新增长度 1 输入 overwrite queue 的统计与背压。
  - 从真实 GATTS 属性表和事件获得 Input CCCD、连接和拥塞状态。
  - callback 只复制必要数据并零等待投递 owner event。
  - 增加 generation 过滤、协作式 stop、主动断开恢复。
  - 避免 `esp_hidd_dev_input_set()` 内部 `portMAX_DELAY`，由 owner 直接发送相同 GATT Input notification。
- `docs/STAGE_A_BLE_HARDENING.md`
  - 本交付说明。

没有修改 `input_mapper.c`、HID report map、VID/PID、设备名称/版本、按键/摇杆映射、震动格式或 USB 代码。正常输入产生节奏仍由 `input_mapper.c` 的 8 ms 周期控制，目标约 125 Hz。

## ESP-IDF 5.5.1 实际可用事件

检查的组件源码：`C:/esp/v5.5.1/esp-idf/components/esp_hid/src/ble_hidd.c`。

- 公开 `ESP_HIDD_*` 回调提供 START、CONNECT、DISCONNECT、OUTPUT 等事件。
- 公开 HIDD 回调**不提供** Input CCCD/notify-enabled 状态。
- 公开 HIDD 回调**不提供** GATT congestion 状态。
- 底层 Bluedroid GATTS 回调真实提供：
  - `ESP_GATTS_CREAT_ATTR_TAB_EVT`：实际 Input value/CCCD handle；
  - `ESP_GATTS_WRITE_EVT`：Android 对实际 Input CCCD 的写入值；
  - `ESP_GATTS_CONGEST_EVT`：连接的真实拥塞状态；
  - CONNECT/DISCONNECT：真实 `conn_id` 和远端地址。

应用注册 GATTS 包装回调，首先把每个事件原样转发给官方 `esp_hidd_gatts_event_handler()`，随后只复制 owner 所需的小型事件。`notify_enabled` 仅在实际 Input CCCD 写入值包含 `0x0001`（Notify enabled）时成立，不由 `connected` 推测。

HID ready 来自官方 HIDD START；gap connected 来自底层 HID GATT interface 的 CONNECT。拥塞来自 `ESP_GATTS_CONGEST_EVT`。这些状态没有互相替代。

## 状态转换图

```mermaid
stateDiagram-v2
    [*] --> STOPPED
    STOPPED --> ADVERTISING: HIDD START / start advertising
    ADVERTISING --> HID_READY: GATTS CONNECT + HID ready
    ADVERTISING --> CONNECTED: GATTS CONNECT before HID ready
    CONNECTED --> HID_READY: HIDD START
    HID_READY --> NOTIFY_READY: Input CCCD = 0x0001
    NOTIFY_READY --> RUNNING: pending report notify succeeds
    RUNNING --> RUNNING: next notify succeeds / fail streak = 0
    RUNNING --> CONGESTED: GATTS congested = true
    NOTIFY_READY --> CONGESTED: GATTS congested = true
    CONGESTED --> NOTIFY_READY: congested = false and CCCD enabled
    RUNNING --> RECOVERING: real pending notify fails 10 times
    NOTIFY_READY --> RECOVERING: real pending notify fails 10 times
    RECOVERING --> ADVERTISING: disconnect event / restart advertising
    RECOVERING --> FATAL: active disconnect has no completion in 2 s
    HID_READY --> ADVERTISING: disconnect
    RUNNING --> ADVERTISING: disconnect
    ADVERTISING --> STOPPED: cooperative STOP
    RUNNING --> STOPPED: cooperative STOP
```

`congested` 为 true 时不发通知，也不增加 fail streak；它不是一次真实发送失败。空闲、没有 pending report 时不做发送尝试，不检查 last success，不触发恢复。

## Notify 失败恢复流程

输入报告始终只保留最新状态：

1. mapper 把报告写入长度 1 overwrite queue。
2. BLE owner 取最新状态；只有 `gap_connected && hid_ready && notify_enabled && !recovering && !congested` 才发送。
3. 第 1 次真实 API 失败：保留最新 pending，退避 20 ms。
4. 第 2～3 次：退避 50 ms；新状态覆盖旧状态。
5. 第 4～9 次：退避 100 ms；不会回到 8 ms 高速重试。
6. 第 10 次：generation++，进入 RECOVERING，停止发送，清空输入和震动旧状态，主动断开。
7. 收到旧连接的 DISCONNECT 后重新广播。
8. 新连接重新写入 Input CCCD 后，先发送一次中性报告，再恢复最新真实状态。
9. 任意发送成功：fail streak 立即清零，更新 last success，进入 RUNNING。

只有 `have_pending && can_send` 后实际调用 API 且 API 返回失败，才增加 `notify_fail_streak`。因此正常空闲不会误恢复。

## 统计

每 60 秒 INFO 汇总：

- `reports_received`
- `reports_sent`
- `reports_overwritten`
- `notify_attempts`
- `notify_success`
- `notify_failed`
- `notify_fail_streak`
- `recovery_count`
- `max_send_interval_ms`
- `callback_events_dropped`（额外保护指标）

逐报告输入日志仍然关闭。失败只在 streak 1 和 4 打印；第 10 次打印一次恢复摘要。官方 HIDD send wrapper 不再处于输入热路径，因此不会由它逐次打印 `Send Input Indicate Failed`。

## 为什么不继续调用 esp_hidd_dev_input_set

ESP-IDF 5.5.1 的 BLE HIDD 实现在通知成功提交后执行 `WAIT_CB(dev)`，宏展开为 `xSemaphoreTake(..., portMAX_DELAY)`。如果内部回调丢失，调用它的 owner 将永久阻塞，无法执行退避或恢复。

owner 已经从真实 HID 属性表获得 Input value handle、HID `gatts_if` 和 `conn_id`，因此调用 `esp_ble_gatts_send_indicate(..., need_confirm=false)` 发送同一个 Input characteristic notification。数据、Report ID、HID 描述符和 Android 所见协议均不改变，调用本身不做无限等待。

## 编译结果

- ESP-IDF：v5.5.1
- 目标：ESP32-S3
- 结果：成功
- 固件：`build/gemini_hd_bridge.bin`
- 大小：848416 bytes（`0xcf220`）
- app 分区剩余：`0x30de0` bytes（19%）
- 构建日志：`../logs/gemini_stage_a_build.log`

## 烧录步骤

本阶段尚未自动烧录。确认后执行：

```powershell
cd ./firmware
. C:\Espressif\tools\Microsoft.v5.5.1.PowerShell_profile.ps1
idf.py -p COM3 flash
```

设备身份和版本未改变，通常不需要删除 Android 已有配对。烧录会使板卡复位，随后应自动重新广播/连接。

## 正常日志示例

```text
I (...) ble_gamepad: state STOPPED -> ADVERTISING gen=1
I (...) ble_gamepad: state ADVERTISING -> HID_READY gen=1
I (...) ble_gamepad: connected gen=1 conn_id=0
I (...) ble_gamepad: state HID_READY -> NOTIFY_READY gen=1
I (...) ble_gamepad: input CCCD enabled gen=1
I (...) ble_gamepad: state NOTIFY_READY -> RUNNING gen=1
I (...) ble_gamepad: stats rx=... sent=... overwritten=... attempts=... ok=... failed=0 streak=0 recoveries=0 max_interval_ms=... callback_drop=0
```

空闲时没有 pending report，不会因长时间没有 `notify_success` 而打印恢复日志。

## 模拟连续 Notify 失败

阶段 A 按阶段约束不加入 fault-injection 固件代码；正式编译开关注入器留到阶段 D。阶段 A 可用 GDB 非持久方式验证，不修改 Release 行为：

1. 在 `esp_ble_gatts_send_indicate()` 调用后的 `if (err == ESP_OK)` 行设置断点。
2. 给该断点设置自动命令：每次命中把局部变量 `err` 改为 `ESP_FAIL`，然后继续运行。
3. 持续操作手柄，观察 20/50/100 ms 退避以及第 10 次恢复。
4. 删除断点后重新运行；固件二进制没有故障注入逻辑。

也可以在阶段 D 启用编译开关后使用 `fault ble_notify_fail` 做自动化 100 次测试；当前 Release 不包含该命令。

## PASS / FAIL 标准

### 正常路径 PASS

- Android 连接后真实 Input CCCD 日志出现，随后才进入 RUNNING。
- 按键、摇杆、扳机和震动行为与 EXP9 一致。
- 正常持续操作时约 125 Hz 上游行为保留。
- 空闲 10 分钟不发生 BLE recovery。
- `callback_drop=0`，正常情况下 `notify_failed=0`。

### 连续失败 PASS

- 只有存在 pending report 时 failure streak 增加。
- 退避依次为 20 ms、50 ms、100 ms 档位。
- 第 10 次进入 RECOVERING，`recovery_count` 增加一次，不重入。
- 主动断开后重新广播；重连、CCCD enabled 后先发中性报告。
- 恢复后一次成功把 streak 清零，并重新进入 RUNNING。
- 没有 8 ms 失败风暴、队列增长、卡键或持续震动。

### FAIL

- connected 未订阅 CCCD 时仍发送；
- 无 pending report 时发生恢复；
- congestion 事件本身增加 failure streak；
- 第 10 次后仍持续发送；
- 恢复重复进入、generation 旧事件改变新连接；
- callback queue 丢事件；
- 重连后无法恢复输入或出现卡键/持续震动。

## 当前阶段边界

- BLE 主动断开超过 2 秒会进入 BLE_FATAL 并停止继续破坏状态；最终 `esp_restart()` 策略属于阶段 C，当前不会局部强删 owner。
- Task WDT、软件 heartbeat/progress、RTC SAFE_MODE 尚未加入。
- 故障注入结果和长时间压力结果尚未产生，不能提前宣称阶段 D 通过。
