# ESP32-S3 双子星二代 HD USB→BLE HID 桥接器当前完整设计

> 文档状态：与当前工作区代码同步  
> 目标芯片：ESP32-S3  
> SDK：ESP-IDF v5.5.1  
> 项目：`gemini_hd_bridge`  
> 文档性质：当前实现说明，不是未来方案草案

---

## 1. 项目目标

本固件把“双子星二代 HD”USB 接收器连接到 ESP32-S3，由 ESP32-S3 完成以下工作：

1. 作为 USB Host 枚举接收器；
2. 持续接收接收器的 USB Interrupt IN 手柄报告；
3. 把原始报告转换为当前 Xbox 风格 BLE HID 报告；
4. 通过 BLE HID 向 Android 平板发送按键、摇杆、扳机和方向键状态；
5. 接收 Android 侧 BLE HID Output Report，并通过 USB Interrupt OUT 转发震动；
6. 监控 USB 输入、USB 输出和控制传输的活性；
7. 输入链路异常时先向 Android 发布 Neutral，再执行分级自动恢复；
8. BLE 连接异常后尽量保留既有绑定，避免要求用户反复删除设备并重新配对。

设计重点不是保证底层 USB 永远不出错，而是保证：

- 故障能够被发现；
- Android 不会永久保持最后一个动作；
- 恢复操作不会在 USB callback 中执行；
- 旧 transfer、旧 device handle 和旧 client handle 不会跨生命周期继续使用；
- 恢复过程不会并发重入或形成毫秒级恢复风暴；
- 正常情况下用户不需要重新启动板子或重新配对蓝牙。

本设计不包含 VBUS、5V、MOSFET、USB 接收器硬断电等硬件恢复手段。

---

## 2. 系统边界

### 2.1 输入与输出

输入：

- 双子星二代 HD 接收器的 USB Interrupt IN 报告；
- Android 通过 BLE HID 写入的 Output Report；
- USB Host 的设备接入、移除和 transfer 完成事件。

输出：

- Android BLE HID Input Report；
- 接收器 USB Interrupt OUT 震动命令；
- UART0 运行、统计和恢复日志。

### 2.2 明确不做的事情

- 不修改当前按键映射语义；
- 不修改当前 BLE HID Report Descriptor；
- 不删除震动链路；
- 不通过 GPIO 控制接收器供电；
- 不在 USB callback 中卸载或重建 USB Host；
- 不用无界队列保存历史手柄帧；
- 不把普通 `ESP_ERR_TIMEOUT` 当成 USB Host library 故障。

---

## 3. 总体架构

```text
┌──────────────────────┐
│ 双子星二代 HD 手柄    │
└──────────┬───────────┘
           │ 2.4G/私有无线链路
┌──────────▼───────────┐
│ 双子星二代 HD 接收器  │
└──────────┬───────────┘
           │ USB HID Interrupt IN / OUT
┌──────────▼─────────────────────────────────────────────┐
│ ESP32-S3                                               │
│                                                        │
│  usb_host_lib task ── USB Host install/uninstall       │
│          │                                             │
│  usb_owner task ───── 枚举、handle ownership、恢复      │
│     ├── gemini_receiver ─ Interrupt IN transfer        │
│     ├── usb_out_owner ── Interrupt OUT transfer        │
│     └── usb_control_owner ─ Control transfer           │
│          │                                             │
│  input_mapper task ── 最新原始状态→BLE完整状态          │
│          │                                             │
│  ble_owner task ───── 约10ms周期发送最新状态            │
│          │                                             │
│  usb_health task ──── Supervisor/健康检测/恢复请求       │
│                                                        │
│  ble_rumble task ──── BLE Output→逻辑震动命令           │
└──────────┬─────────────────────────────────────────────┘
           │ BLE HID
┌──────────▼───────────┐
│ Android 平板/游戏     │
└──────────────────────┘
```

架构约束：

- USB callback 只更新状态、计数和最新输入，不执行长时间等待；
- BLE 发送不在 USB callback 中完成；
- USB Host 的 device/client/interface/transfer 生命周期由 USB Owner 串行管理；
- Supervisor 只提出恢复请求，资源释放和重建由对应 owner 执行；
- BLE 和 USB 使用各自独立的 owner、状态机和 generation；
- 业务只关心最新完整状态，而不是历史输入队列。

---

## 4. 源码模块

| 模块 | 职责 |
|---|---|
| `app_main.c` | NVS、BLE、输入映射和 USB Host 的启动顺序 |
| `usb_host_service.c` | USB Host library、client、device、恢复状态机和 Supervisor |
| `gemini_receiver.c` | Interrupt IN transfer 的唯一 owner |
| `input_mapper.c` | 原始 20 字节报告的最新状态缓存与映射 |
| `ble_gamepad.c` | BLE HID、连接、CCCD、最新报告发送和 BLE 恢复 |
| `rumble_engine.c` | 震动逻辑状态、合并、定时停止和 generation 隔离 |
| `usb_out_owner.c` | Interrupt OUT transfer 的唯一 owner |
| `usb_control_owner.c` | USB Control transfer、描述符校验和超时处理 |
| `rate_stats.h` | 输入/输出时间间隔统计和直方图 |
| `time_utils.h` | 毫秒到 FreeRTOS tick 的安全转换 |

项目直接复用 ESP-IDF `esp_hid_device` 示例中的 `esp_hid_gap.c`，并依赖：

- `esp_hid`
- `nvs_flash`
- `bt`
- `usb`
- `esp_driver_uart`

当前 USB 接收器路径使用 ESP-IDF 原生低层 `usb_host` API，不依赖外部 `usb_host_hid` managed component。

---

## 5. 启动顺序

`app_main()` 的启动顺序具有安全意义：

1. 调用 `rumble_stop_all()`，保证启动时震动为零；
2. 初始化 NVS；
3. 如果 NVS 版本不兼容或无空闲页，则擦除并重新初始化 NVS；
4. 启动 BLE HID；
5. 启动输入映射器；
6. 启动 USB Host service；
7. 调试故障注入开关启用时，才创建 UART 调试命令任务。

正常构建不会主动清除已有 BLE bond。

---

## 6. FreeRTOS 任务与定时器

| 名称 | 栈 | 优先级 | Core | 主要职责 |
|---|---:|---:|---:|---|
| `usb_host_lib` | 4096 | 2 | 0 | Host library events、Host install/uninstall |
| `usb_owner` | 8192 | 4 | 0 | client/device/interface/transfer 生命周期 |
| `usb_health` | 4096 | 3 | 0 | 50ms 周期健康检查和恢复请求 |
| `input_mapper` | 4096 | 4 | 未固定 | 最新原始报告映射 |
| `ble_owner` | 6144 | 4 | 未固定 | BLE HID 状态机及周期发送 |
| `ble_rumble` | 3072 | 4 | 未固定 | BLE Output Report 转震动逻辑 |
| `fault_console` | 4096 | 2 | 未固定 | 仅调试构建存在 |

定时器：

- `input_125hz`：每 8000µs 唤醒输入映射任务；
- rumble logic timer：5ms 周期处理震动停止时序；
- BLE restart guard：BLE HIDD 重建时使用 3 秒一次性保护定时器。

任务间没有使用 `portMAX_DELAY` 把 USB callback 与 BLE/恢复串联起来。

---

## 7. USB 枚举与描述符解析

USB Owner 收到 `USB_HOST_CLIENT_EVENT_NEW_DEV` 后执行：

1. 拒绝在旧设备生命周期尚未结束时打开新地址；
2. `usb_host_device_open()`；
3. 读取 active configuration descriptor；
4. 遍历 interface、HID descriptor 和 endpoint descriptor；
5. 识别 Interrupt IN endpoint；
6. 可选识别 Interrupt OUT endpoint；
7. 记录 HID report descriptor 长度和所属 interface；
8. 启动 IN owner；
9. 启动 OUT owner；
10. 启动 Control owner；
11. 发起一次 Device Descriptor 请求并校验；
12. 状态进入 `USB_RUNNING`。

解析约束：

- endpoint transfer type 必须为 Interrupt；
- IN endpoint 必须存在；
- max packet size 必须非零；
- IN max packet 不能超过 64 字节；
- HID report descriptor 长度必须在 1～1024 字节之间；
- 当前合法输入报告长度固定为 20 字节。

---

## 8. USB Owner 状态机

当前状态：

```text
STOPPED
STARTING
ENUMERATING
CLAIMING
RUNNING
RETRYING
CANCELLING
REINITIALIZING
FATAL
```

正常路径：

```text
STOPPED → STARTING → ENUMERATING → CLAIMING → RUNNING
```

IN submit 暂时失败：

```text
RUNNING → RETRYING → RUNNING
```

设备离开或开始恢复：

```text
RUNNING → CANCELLING → REINITIALIZING
```

任何 handle 关闭前，Owner 必须等待：

- IN transfer 已停止并释放；
- OUT transfer 已停止并释放；
- Control transfer 已停止并释放。

只有三个子 owner 全部报告 stopped 后，才允许调用 `usb_host_device_close()`。

---

## 9. Generation 隔离

每次打开接收器都会增加 USB generation。

generation 用于防止：

- 上一代 transfer callback 操作新一代对象；
- 旧 DEV_GONE 关闭当前设备；
- 旧震动定时器影响新 USB 生命周期；
- recovery 期间重复提交；
- 已取消 transfer 的迟到 callback 被当成当前完成事件。

IN、OUT、Control 三条路径都记录自己的 submitted generation。callback 发现 transfer 指针或 generation 不匹配时，只累计 stale 统计，不修改当前活动对象。

BLE 连接也有独立 generation，用于隔离旧连接的 CONNECT、DISCONNECT、CCCD 和 congestion 事件。

---

## 10. USB Interrupt IN

### 10.1 状态

```text
FREE
SUBMITTING
PENDING
COMPLETED
CANCELLING
CANCELLED
ERROR
```

### 10.2 callback 行为

IN callback 只做以下工作：

1. 增加 callback 计数；
2. 校验 transfer 指针和 generation；
3. 检查 transfer status；
4. 仅接受长度为 20 字节的报告；
5. 更新速率统计；
6. 把最新 20 字节复制给 `input_mapper`；
7. callback 只标记完成，由 USB Owner poll 在 `handle_events()` 返回后重新 submit；
8. 记录 callback 最大处理时间。

callback 不做：

- BLE notify；
- USB Host uninstall；
- device close；
- 长延时；
- 阻塞队列等待；
- 完整恢复。

特别禁止在 IN callback 内立即重新 submit。接收器接近 1kHz 时，callback 内重提可能让 client event queue 长期非空，使 `usb_host_client_handle_events()`无法返回并饿死 Owner housekeeping。

### 10.3 submit 失败

- 重试退避：20ms；
- 同时只允许一个 IN transfer in flight；
- 重复 submit 被阻止并计数；
- Health/Supervisor 根据连续无进展触发更高层恢复。

### 10.4 安全停止

停止 PENDING transfer 时：

1. 标记 `stop_requested`；
2. halt endpoint；
3. flush endpoint；
4. 等 callback/owner poll 把状态推进到安全终态；
5. 释放 transfer；
6. release interface。

flush 失败时不会强行释放仍可能 in-flight 的 transfer。

---

## 11. 最新输入状态模型

系统不保存历史 USB 报告队列，只保存最新原始 20 字节状态：

- `s_latest_raw[20]`
- `s_usb_sequence`
- `s_mapped_sequence`
- `s_latest_valid`

更新使用临界区保护。相同报告不会重复复制；新报告覆盖尚未映射的旧报告时增加 overwritten 统计。

这种设计的理由：游戏控制更需要“此刻状态”，而不是几百毫秒前的历史状态。

---

## 12. 按键映射

BLE 完整报告结构：

```c
uint16_t buttons;
uint8_t  hat;
int16_t  left_x;
int16_t  left_y;
int16_t  right_x;
int16_t  right_y;
uint16_t left_trigger;
uint16_t right_trigger;
```

当前映射保持不变：

| 原始字段 | BLE 输出 |
|---|---|
| `raw[3] bit5` | A / Button 1 |
| `raw[3] bit4` | B / Button 2 |
| `raw[3] bit7` | X / Button 4 |
| `raw[3] bit6` | Y / Button 5 |
| `raw[3] bit0` | LB / Button 7 |
| `raw[3] bit1` | RB / Button 8 |
| `raw[2] bit5` | Back / Button 11 |
| `raw[2] bit4` | Start / Button 12 |
| `raw[3] bit2` | Home / Button 13 |
| `raw[2] bit6` | L3 / Button 14 |
| `raw[2] bit7` | R3 / Button 15 |
| `raw[2] low nibble` | Hat 0～7，Neutral=8 |
| `raw[6..7]` | Left X |
| `raw[8..9]` | Left Y，取反 |
| `raw[10..11]` | Right X |
| `raw[12..13]` | Right Y，取反 |
| `raw[4]` | LT × 128 |
| `raw[5]` | RT × 128 |

`INT16_MIN` 取反时映射到 `INT16_MAX`，避免二补数溢出。

LT/RT 只作为模拟量，不额外合成肩键按钮。

---

## 13. USB 与 BLE 解耦

数据路径：

```text
USB callback
  → 更新最新 raw report
  → input_mapper 周期读取
  → 生成最新 BLE complete report
  → ble_owner 独立发送
```

`input_mapper` 的映射周期为 8ms。`ble_owner` 每次循环最多等待 10ms，并在以下任一条件满足时准备发送：

- 最新 sequence 与上次已发送 sequence 不同；
- 尚未发送任何报告；
- 距离上次发送已达到约 10ms。

因此 BLE TX 不再依赖 USB callback 是否恰好触发发送。即使最新状态未变化，也会按约 100Hz 重发完整状态。

该机制可降低以下风险：

- Android 保留最后动作；
- USB callback 被 BLE 阻塞；
- 单次 BLE 报告丢失后长时间没有下一帧；
- 手柄保持固定方向时上层缺少状态刷新。

---

## 14. Neutral 安全状态

Neutral 定义：

- buttons = 0；
- left/right stick = 0；
- left/right trigger = 0；
- hat = 8；
- rumble = 0。

恢复开始时，USB Owner 调用 `input_mapper_publish_neutral()`：

1. 清除最新 raw 有效标志；
2. 让 mapped sequence 追上当前 USB sequence；
3. 清零原始缓存；
4. 调用 `ble_gamepad_cache_neutral()`；
5. BLE Owner 把 Neutral 标记为下一条必须发送的报告；
6. 震动路径同时执行 `rumble_stop_all()`。

Neutral 发送不依赖 USB 输入继续工作。

---

## 15. BLE HID

### 15.1 基本参数

- Input Report ID：1；
- Output Report ID：3；
- 设备名：`Gemini Xbox BLE EXP9`；
- Appearance：Gamepad；
- BLE event queue：16；
- Owner idle wait：10ms；
- 连续 notify 失败恢复阈值：10；
- BLE disconnect/recovery timeout：2s；
- 统计周期：60s。

### 15.2 BLE 状态

```text
STOPPED
ADVERTISING
CONNECTED
HID_READY
NOTIFY_READY
RUNNING
CONGESTED
RECOVERING
FATAL
```

正常路径：

```text
STOPPED → ADVERTISING → HID_READY → NOTIFY_READY → RUNNING
```

### 15.3 Attribute handle 校验

HID attribute table 创建后，代码根据当前 report map 确认：

- Input Report value handle；
- Input CCCD handle；
- Report Reference handle；
- Report Reference 内容必须为 `{Input Report ID=1, type=Input}`。

handle 校验失败时不会继续使用猜测的 handle 发送报告。

### 15.4 CCCD 和既有绑定恢复

新连接建立时默认等待客户端启用 Input CCCD。

如果 5 秒内没有观察到本次连接真实的 CCCD write：

- 不使用历史 attribute 值或 bond 数量伪造 `notify_enabled`；
- 如果设备已有 bond，最多两次发送 GATT Service Changed；
- 等待 Android 自动重新发现 HID service 并写入 Input CCCD；
- 两次仍未订阅则自动断开重连，但不删除 bond；
- 只有本连接真实收到 CCCD write=1 才进入 `NOTIFY_READY/RUNNING`。

这样避免“BLE API 入队成功但 Android 未订阅”的假 RUNNING，同时不要求用户手动删除配对记录。

### 15.5 notify 发送

使用 `esp_ble_gatts_send_indicate(..., need_confirm=false)` 发送 notification。

没有使用会在内部以 `portMAX_DELAY` 等待的公共 HIDD 发送封装，防止内部完成事件丢失时 BLE Owner 永久阻塞。

发送条件：

- GAP 已连接；
- HID 已启动；
- notification 已可用；
- 不在 recovery；
- 不拥塞；
- GATT interface 和 Input handle 有效。

发送失败采用 20/50/100ms 退避；连续失败达到 10 次后发起 BLE recovery。

---

## 16. BLE 恢复与绑定保留

BLE recovery 与 USB recovery 相互独立。

BLE notify 连续失败或发送长期无进展时：

1. 标记 `RECOVERING`；
2. 清理 pending input；
3. 停止震动；
4. 请求断开当前 BLE peer；
5. 等待 DISCONNECT；
6. generation 加一；
7. 重新广播；
8. 保留 NVS bond，不要求用户删除配对。

如果 2 秒内断开没有完成：

1. 启用 3 秒 restart guard；
2. deinit 当前 HIDD device；
3. 清理旧连接和 handle 状态；
4. generation 加一；
5. 重新 init HIDD；
6. 成功后取消 restart guard。

仅当 HIDD 重建本身无法完成时，保护定时器才允许系统级重启。

---

## 17. 震动链路

BLE Output Report：

- 长度至少 8 字节；
- Weak enable：bit0；
- Strong enable：bit1；
- Strong strength：payload index 3；
- Weak strength：payload index 4；
- 默认自动停止时间：5 秒。

路径：

```text
Android Output Report
 → HIDD callback
 → 单元素 overwrite queue
 → ble_rumble task
 → rumble_engine latest logical state
 → usb_owner poll
 → usb_out_owner Interrupt OUT
 → 接收器
```

关键保证：

- BLE callback 不持有 USB handle；
- 最新震动命令覆盖旧命令；
- stop 命令优先；
- USB generation 变化会使旧 timer/旧命令失效；
- 同时最多一个 OUT transfer in flight；
- recovery 和生命周期结束时强制震动归零。

---

## 18. USB Control 路径

Control Owner 支持：

- HID Report Descriptor 请求；
- Device Descriptor 请求。

保护机制：

- descriptor 最大 1024 字节；
- 同时最多一个 control transfer in flight；
- 记录 generation；
- 拒绝重复提交；
- timeout 后先请求取消；
- cancel grace 为 500ms；
- 超时后仍无法安全结束时保留/abandon，而不是释放可能仍 in-flight 的内存；
- Device Descriptor 返回后校验长度和 descriptor type。

Control timeout/stuck 可以向 USB Supervisor 提出恢复请求，但 callback 本身不重建 Host。

---

## 19. USB Supervisor

`usb_health` 每 50ms 读取：

- IN callback count；
- valid report count；
- IN submit count；
- OUT submit/complete/in-flight/error streak；
- Control complete/cancel count；
- USB Owner 当前状态；
- device/interface/recovering/stopping 状态。

当前触发条件：

| 条件 | 阈值 | 恢复原因 |
|---|---:|---|
| OUT in-flight 且无完成进展 | 750ms | `OUT_NO_PROGRESS` |
| OUT 连续错误 | 3 次 | `OUT_NO_PROGRESS` |
| 已有合法 IN 报告且任意 IN 子状态下 callback 无进展 | 500ms | `IN_NO_PROGRESS` |
| USB Owner 主循环心跳无进展 | 2s | Neutral 后自动重启兜底 |
| Control request 卡住 | Control owner 判定 | `CONTROL_STUCK` |
| Control timeout | Control owner 判定 | `CONTROL_TIMEOUT` |

已知接收器在正常状态下持续产生报告，实机观测接近 1kHz，因此使用 IN callback 活性作为 watchdog 是有效的。

恢复请求通过 critical section 合并：

- 当前没有请求时锁存第一个原因；
- 已有请求时增加 reentry blocked 计数；
- 唤醒 USB Owner；
- Supervisor 不直接释放资源。

---

## 20. USB 两级自动恢复

### 20.1 总体流程

```text
检测到 USB 异常
       ↓
锁存 recovery request，防重入
       ↓
发布 Neutral + rumble stop
       ↓
Level 1：接收器/HID interface 快速重开
       ↓ 500ms 内收到新 IN callback？
   是 ─────────────→ RUNNING
   否
       ↓
Level 2：完整 USB Host 重建
       ↓
注销 client
释放所有 device
卸载 USB Host
等待 100ms
重新安装 USB Host
重新注册 client
重新枚举接收器
       ↓ 2s 内收到新 IN callback？
   是 ─────────────→ RUNNING
   否
       ↓
按 2s 间隔再次执行 Level 2
```

### 20.2 恢复开始

USB Owner 确认以下条件后才启动恢复：

- 尚未处于 restart/recovery；
- 状态为 `USB_RUNNING`；
- device 仍 present；
- interface 已 claim。

开始时记录：

- recovery reason；
- generation；
- IN callback/valid 数；
- OUT submit/complete/in-flight/error；
- heap free/minimum；
- 恢复开始时间。

然后：

1. 发布 Neutral；
2. 停止震动；
3. 请求 IN/OUT/Control 三个 owner 停止；
4. 等全部 transfer 安全结束；
5. close device。

### 20.3 Level 1

当前项目使用低层 `usb_host` API，没有独立的 `hid_host_device_stop/start` handle，因此等价的 HID 快速恢复是：

1. 保留 USB Host library；
2. 保留 USB client；
3. 安全关闭当前 device/interface/transfers；
4. 用原 USB address 重新 open device；
5. 重新解析 active descriptor；
6. 重新 claim interface；
7. 新建 IN/OUT/Control transfers；
8. generation 加一；
9. 观察 500ms 内 IN callback count 是否增加。

只有真正收到新 IN callback 才算成功。API 返回 `ESP_OK` 不等于恢复成功。

### 20.4 Level 2

Level 1 验证失败后：

1. 再次发布 Neutral；
2. 安全结束 device 生命周期；
3. `usb_host_client_deregister()`；
4. 通知 `usb_host_lib` task 执行完整重建；
5. `usb_host_device_free_all()`；
6. 等待 `USB_HOST_LIB_EVENT_FLAGS_ALL_FREE`，最长约 2 秒；
7. `usb_host_uninstall()`；
8. 等待 100ms；
9. `usb_host_install()`；
10. 通知 USB Owner Host 已重建；
11. USB Owner 重新 register client；
12. 等待物理接收器重新枚举；
13. 重新建立 device/interface/transfers；
14. 观察 2 秒内是否出现 IN callback。

Host uninstall/reinstall 只在 `usb_host_lib` owner task 中执行；client/device 生命周期只在 `usb_owner` task 中推进。

### 20.5 退避与防重入

- Level 1 验证窗口：500ms；
- Level 2 验证窗口：2s；
- Level 2 失败重试间隔：2s；
- 成功后 recovery cooldown：1s；
- `recovering` 防止并发恢复；
- `full_rebuild_pending` 防止重复请求完整重建；
- `waiting_full_rebuild` 防止 Host 重建期间使用空 client；
- recovery reason 采用锁存/合并，而不是无界排队。

恢复过程不进入无限阻塞循环；失败后由 owner 下一轮按退避继续推进。

---

## 21. 设备拔出处理

收到 `DEV_GONE`：

1. 校验事件中的 device handle 是否为当前 handle；
2. 旧 handle 的 DEV_GONE 只记录 stale，不影响当前设备；
3. 状态进入 `CANCELLING`；
4. 标记 device 不存在；
5. 请求 IN/OUT/Control 停止；
6. 等全部子 owner stopped；
7. close device；
8. 状态回到 `STARTING`，等待重新接入。

---

## 22. 关键超时与周期参数

| 参数 | 当前值 | 含义 |
|---|---:|---|
| USB Owner event wait | 10ms | client event loop 最大等待 |
| Health period | 50ms | Supervisor 检查周期 |
| IN no-progress | 500ms | IN callback watchdog |
| OUT no-progress | 750ms | OUT in-flight watchdog |
| Transfer error threshold | 3 | OUT 连续错误恢复阈值 |
| IN submit retry | 20ms | IN 暂时失败退避 |
| OUT submit retry | 20ms | OUT 暂时失败退避 |
| HID/Level 1 verify | 500ms | 快速恢复真实输入验证 |
| Full rebuild verify | 2s | Host 重建后输入验证 |
| Full rebuild retry | 2s | 防恢复风暴间隔 |
| Recovery cooldown | 1s | 成功后的冷却窗口 |
| Host free wait | 最长约2s | 完整卸载前等待 all-free |
| Host reinstall delay | 100ms | uninstall/install 间隔 |
| Input mapper period | 8ms | 最新 raw 映射周期 |
| BLE latest resend | 约10ms | 约100Hz完整状态刷新 |
| BLE CCCD grace | 5s | 等待客户端订阅 |
| BLE fail threshold | 10 | notify 连续失败恢复阈值 |
| BLE recovery timeout | 2s | disconnect/HIDD 恢复超时 |
| BLE restart guard | 3s | HIDD 重建保护 |
| Stats period | 60s | USB/BLE统计输出 |

---

## 23. 日志与诊断

### 23.1 USB 状态日志

典型日志：

```text
state STARTING -> ENUMERATING
profile intf=... in=... out=... gen=...
state CLAIMING -> RUNNING
```

### 23.2 故障快照

恢复开始会输出：

```text
========== BRIDGE FAULT ==========
```

并包含：

- reason；
- generation；
- IN callback/valid；
- OUT submit/complete/in-flight/errors；
- 当前及最低 heap。

### 23.3 分级恢复日志

```text
[RECOVER] Level 1 reopen receiver
[RECOVERY] SUCCESS level=1
[RECOVERY] level=1 result=FAILED
[RECOVER] Level 2 full USB Host rebuild
[RECOVER] deregister USB client before host rebuild
[RECOVER] uninstalling USB Host
[RECOVER] USB Host reinstalled; waiting for receiver
[RECOVER] USB client registered after host rebuild
```

### 23.4 每分钟 USB 统计

- B1：IN callback、valid、submit、failure、duplicate、stale、overwrite；
- B2：OUT alloc/release/submit/complete/cancel/in-flight、rumble 合并；
- B2 heap：free/minimum 8-bit heap；
- B3：Control alloc/release/submit/timeout/abandon/descriptor；
- B4：IN interval histogram；
- B4 recovery：request/start/complete/escalated/reentry/reason bits。

### 23.5 每分钟 BLE 统计

- reports received/sent/overwritten；
- notify attempts/success/failure/streak；
- recovery count；
- callback drops/critical event lost；
- Neutral count；
- USB 与 BLE 平均速率、min/max、p95/p99；
- BLE 当前状态、generation、连接、HID、notify、congestion。

---

## 24. 正常构建与调试构建

故障注入代码受以下 Kconfig 控制：

- `CONFIG_GEMINI_USB_FAULT_INJECTION`
- `CONFIG_GEMINI_DEBUG_FAULT_INJECTION`

正常构建中这些路径不参与运行，也不会创建 fault console。

调试构建可以模拟 submit failure、stale callback、cancel timeout、IN/OUT no-progress、owner stall、BLE notify failure等情况。它们用于开发验证，不属于产品正常恢复触发来源。

本轮用户要求未执行故障注入验收，因此不能把 Level 1/Level 2 的破坏性场景写成已完成实机验收。

---

## 25. 当前实机观察结果

当前固件已在 ESP32-S3 上完成：

- ESP-IDF v5.5.1 编译和链接；
- COM3/CH343 烧录；
- bootloader、partition table、application 写入；
- 每个镜像写入后的 hash 校验；
- 普通启动观察。

最近一次普通运行日志显示：

- USB reports：约 990Hz；
- 60 秒内 recovery request/start/complete/escalated 均为 0；
- 无 stack overflow；
- 无 panic/reboot；
- 当时 BLE 状态为 `ADVERTISING`，平板未连接，因此该次观察窗口没有 BLE TX。

此前连接观察曾确认：

- BLE `RUNNING`；
- notification 可用；
- notify attempts 与 success 相等；
- notify failure 为 0；
- 已绑定平板可在不删除 bond 的情况下恢复连接。

---

## 26. 并发与内存安全不变量

实现必须始终保持以下不变量：

1. 每个 USB endpoint 同时最多一个 transfer in flight；
2. 只有 USB Owner 推进 device/interface 生命周期；
3. 只有 Host library task 执行 USB Host install/uninstall；
4. transfer 未确认结束前绝不 free；
5. interface release 只发生在 IN transfer 安全结束后；
6. device close 只发生在 IN/OUT/Control 全部 stopped 后；
7. client deregister 只发生在 device 生命周期结束后；
8. Host uninstall 只发生在 client 注销和 device free 后；
9. callback 不执行 Host 重建；
10. generation 不匹配的 callback 不能修改当前对象；
11. recovery 同时最多一个；
12. Neutral 不依赖 USB callback；
13. BLE callback 不持有 USB handle；
14. rumble stop 在启动、断连和恢复时优先；
15. 已绑定 BLE 连接不因缺少重复 CCCD write 被主动踢下线。

---

## 27. 已知限制

1. Level 2 完整 Host 重建已经实现并通过编译，但本轮按要求未做故障注入实机验收。
2. 没有硬件 VBUS 开关，因此如果接收器本体只有断电才能恢复，纯软件 Host 重建可能仍不足。
3. 当前 watchdog 建立在接收器正常时持续产生 IN 报告的事实之上；如果未来更换为只在状态变化时报告的接收器，需要改为 active-state watchdog 或增加独立探测事务。
4. BLE 已绑定连接缺少重复 CCCD write 时使用兼容性恢复策略；最终能否接收 notification 仍由实际 BLE link 和 Android HID stack 决定。
5. 当前 single-app partition 最小 app 空间为 1MiB，固件约占 82%，剩余约 18%。
6. recovery 期间无法保证零帧丢失；设计目标是自动回 Neutral 并恢复，而不是无缝无损切换。
7. 无 coredump 持久化；严重崩溃主要依赖 UART 日志定位。

---

## 28. 建议的非故障注入验收

不人为制造故障时，可以执行：

1. 启动后确认 USB 状态进入 `RUNNING`；
2. 确认 BLE 进入 `RUNNING`；
3. 确认 `notify=1`；
4. 连续按键、摇杆、扳机观察 Android；
5. 保持方向数分钟，确认没有卡最后动作；
6. 观察 60 秒统计：USB callback 持续增加；
7. 观察 BLE attempts/success 持续增加且 failure=0；
8. 确认 recovery 计数在正常运行时不误增长；
9. 确认 heap minimum 不持续下降；
10. 确认无 stack overflow、panic 和非预期 reboot。

故障注入验收如需执行，应另行授权，并分别验证 Level 1 和 Level 2 的真实资源释放与重新枚举。

---

## 29. 编译与烧录

真机 ESP-IDF 环境：

```powershell
$env:IDF_TOOLS_PATH='C:\Espressif'
$env:IDF_PYTHON_ENV_PATH='C:\Espressif\tools\python\v5.5.1\venv'
. 'C:\esp\v5.5.1\esp-idf\export.ps1'
idf.py build
idf.py -p COM3 flash
```

当前 flash layout：

| Offset | 内容 |
|---:|---|
| `0x0000` | bootloader |
| `0x8000` | partition table |
| `0x10000` | `gemini_hd_bridge.bin` |

Flash 参数：

- Mode：DIO；
- Frequency：80MHz；
- Size：16MB；
- 默认烧录波特率：460800。

---

## 30. 总结

当前设计已经从“USB callback 驱动 BLE”的脆弱直连结构，演进为多个 owner 和最新状态模型组成的桥接系统：

```text
USB Interrupt IN
  → 最新 raw state
  → 独立 mapper
  → 最新 BLE complete state
  → 独立约100Hz BLE TX
```

故障处理路径为：

```text
Supervisor 检测
  → 锁存恢复请求
  → Neutral + rumble stop
  → Level 1 接收器/HID interface 快速重开
  → 500ms真实输入验证
  → Level 2 USB Host完整卸载/重装
  → 重新枚举
  → 2s真实输入验证
  → 失败按2s退避继续
```

BLE 侧则保留 bond，并避免因 Android 未重复写 CCCD 而主动制造无限重连。

最终目标是：即使 USB Input、endpoint、transfer、client 或 Host library 出现异常，Android 也能先退出最后动作，ESP32-S3 再在不依赖用户手动重启和重新配对的前提下恢复输入链路。
# 2026-08-29 游戏体验优先极速自愈改造

本版按“正常输入最短路径、异常立即恢复、生命周期安全并行保证”的原则更新：

- USB 合法输入活性只由当前 generation、`COMPLETED`、长度恰为 20 字节的报告刷新；错误、取消和 stale callback 均不刷新。
- USB callback 更新 latest raw 后立即唤醒 mapper；mapper 不再使用 8 ms 节流，8 ms 定时器只作为 fallback。
- USB Health Task 由 1 ms `esp_timer` 唤醒，不受当前 100 Hz FreeRTOS tick 粒度影响。
- 已经出现过合法输入后，连续 10 ms 没有新合法输入触发一次且仅一次 Fast Recovery。
- Fast Recovery 在 Owner 中推进 generation、关闭输入 gate，并对 Interrupt IN 执行 halt/flush；旧 generation callback 只能结束旧 transfer，不能更新玩家状态。旧 transfer 安全返回后 clear endpoint 并提交 fresh transfer。
- 恢复成功必须由当前 generation 连续至少 3 个合法 20B report 证明，禁止使用 callback_count。
- 0~25 ms 为 micro-stall mask，Android 暂时保持最后状态；25 ms 仍无合法输入才锁存并立即发送 Neutral。
- Fast Recovery 验证上限 20 ms；失败立即安全停止 IN/OUT/Control 并重开 device/interface。Device Reopen 验证上限 50 ms；失败立即 Full Rebuild。
- Full Rebuild 的 2 秒是最大失败 deadline，不是固定等待；新 generation 输入一旦验证立即恢复。
- Host uninstall 前必须确认 `USB_HOST_LIB_EVENT_FLAGS_ALL_FREE`；未确认时保留 Host 并继续 teardown，禁止强行 uninstall。
- Fast Recovery 期间暂停新的震动 OUT 命令；已有 in-flight 按原 ownership 完成。Fast 成功后恢复 OUT；升级到 reopen 时才安全停止并释放 OUT。
- BLE 正常路径为状态变化立即唤醒 Owner；非 Neutral 保持态 30 ms keepalive，Neutral 150 ms keepalive。
- 已绑定且本运行周期已确认通知有效的同一 peer 重连时复用 notification 状态，不再因 5 秒未观察到新 CCCD write 而发送 Service Changed 或强制重连。
- BLE 关键连接、断开、CCCD、拥塞事件继续使用 retained critical snapshot 和序号，不依赖可能满的普通队列。
- 按键/摇杆/扳机映射、BLE HID Report Descriptor、USB OUT 震动协议均未修改；没有增加 VBUS 或电源控制。

可调产品参数：

```text
CONFIG_GEMINI_FAST_STALL_US=10000
CONFIG_GEMINI_NEUTRAL_STALL_US=25000
CONFIG_GEMINI_FAST_RECOVERY_VERIFY_US=20000
CONFIG_GEMINI_DEVICE_REOPEN_VERIFY_US=50000
CONFIG_GEMINI_FULL_REBUILD_MAX_MS=2000
```

Release 配置继续关闭 BLE/USB fault injection。本次按用户要求未执行故障注入验收。
# 2026-08-29 全链路自愈架构重构

最新实现不再以 USB Owner 或 BLE Owner 的局部状态代表整桥健康，而是拆分为三个明确的状态所有者：

1. `bridge_health.c/.h`：统一维护 USB 输入、mapper、BLE连接、安全、HID、subscription 和 BLE TX progress，计算 `BRIDGE_*` 状态。
2. `ble_subscription_store.c/.h`：独占 bonded peer 的订阅持久化、schema 校验、CRC 和旧 bond 迁移，不让 NVS 细节进入 BLE callback。
3. USB Owner 与 BLE Owner：各自只恢复自己的链路；USB 正常时，BLE subscription 或 TX 故障绝不触发 USB rebuild。

## 全链路 RUNNING 不变量

```text
USB_INPUT_READY
+ MAPPER_READY
+ BLE_CONNECTED
+ BLE_SECURITY_READY
+ HID_READY
+ SUBSCRIPTION_READY
+ BLE_TX_PROGRESS
= BRIDGE_RUNNING
```

## BLE subscription 生命周期

- 真实 `CCCD=0x0001`：来源为 `LIVE`，立即按 peer 写 NVS。
- 真实 `CCCD=0x0000`：来源为 `DISABLED`，立即按 peer 写 NVS，优先级最高。
- bonded reconnect 且 schema 匹配：100 ms 安全窗口后从 NVS 恢复，来源为 `RESTORED`。
- 旧 bond 存在但没有应用层记录：迁移为 notify enabled，写入 NVS，来源为 `MIGRATED`，用户无需删除配对。
- 普通重连、冷启动、HIDD restart 不发送 Service Changed；只有 schema 版本真正变化时才允许使用。
- 恢复 subscription 时同步 CCCD attribute 为 `01 00`，但真实来源仍是 per-peer NVS/客户端写入。
- subscription 恢复后 100 ms 内必须开始 BLE TX；USB 输入新鲜但 attempt 仍为零时只进入 BLE soft recovery。
- BLE恢复首帧：USB输入新鲜则发送当前状态；USB输入不新鲜才发送 Neutral。

## 新增配置

```text
CONFIG_GEMINI_BLE_SUB_RESTORE_TIMEOUT_MS=100
CONFIG_GEMINI_BLE_TX_START_TIMEOUT_MS=100
CONFIG_GEMINI_BLE_RECONNECT_TIMEOUT_MS=1000
CONFIG_GEMINI_GATT_SCHEMA_VERSION=1
```

## 真机专项结果

旧 Android bond、应用层无 CCCD NVS 记录、冷启动连接场景已验证：自动迁移 subscription，`notify=1`，进入 `RUNNING`；USB 53,872 个合法报告持续增长，BLE 3,787 次通知全部成功，未要求重新配对。
