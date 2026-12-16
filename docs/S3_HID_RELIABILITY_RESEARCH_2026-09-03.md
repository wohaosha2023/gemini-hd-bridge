# ESP32-S3 HID 桥可靠性调研与本项目改造（2026-09-03）

## 1. 目标与结论

本轮目标不是解释已经发生的掉线，而是避免固件在游戏过程中形成“蓝牙仍显示连接、但输入长时间不再前进”的假活状态。调研结论是：不存在能在故障发生之前预知所有硬件、射频、Android 和协议栈故障的软件；可实现的工程目标是把每一条可能停住的执行链都变成**有界等待**，用独立监督器在 50～250ms 内发现“任务活着但业务不前进”，先软恢复，仍无进展就由硬件 watchdog 或受控重启结束假活。恢复仍可能造成短暂输入中断，因此“绝不丢一帧、绝不断链”无法由单颗 S3 和无线链路保证；本版能保证的是代码中已知的无限等待和分钟级假活不再被容忍。

本项目此次采用的核心规则：

1. USB callback、映射、BLE owner、监督器分别报告心跳，不能以“BLE connected”代替业务健康。
2. 输入和输出只保存最新完整状态，不积压过期操作；保持方向时也周期重发快照。
3. USB 在合法输入 10ms 无进展即做 endpoint 快速恢复，25ms 仍无进展先发 Neutral；失败后逐级重开设备和 Host。
4. BLE 拥塞或 notification pipeline 120ms 无完成即主动恢复；全局监督器在 owner/mapping 50ms 不调度或 BLE 成功发送 250ms 不前进时介入。
5. 软恢复 150ms 内不能证明恢复，就保留 NVS bond 并受控重启，禁止继续假装在线。
6. Task Watchdog 从“只打印”改为 2 秒 panic/reset，并监督独立 continuity task；即使 FreeRTOS 调度、临界区或某个 owner 完全卡死，也有硬件兜底。

## 2. 调研方法和源码固定点

检索范围包括 GitHub 项目、Espressif 官方示例/文档和公开 issue。为避免只看 README，本地浅克隆并逐行检索了以下固定提交：

| 项目 | 固定提交 | 与本项目的关系 |
|---|---|---|
| WikDra/esp32-hid-gamepad-bridge | `ceb59b4c0f84de67966d3e9f549cc7b440f78daf` | S3/C3 上 BLE 键鼠→XInput 手柄；有大量实机故障记录、IDF 补丁、watchdog |
| tanakamasayuki/ESP32KeyBridge | `517adc19f11d1e06d4f4fecc492c7b7e1ebee7e3` | S3 USB/BLE 键鼠/手柄通用桥；状态快照、断开释放、host unit 与双板 peer 测试 |
| finger563/esp-usb-ble-hid | `3ddd01f336c9d0e325b5fc273bcffe225a239368` | S3 BLE Xbox 手柄→USB Switch；订阅、连接参数、自动重连 |
| KoStard/ESP32S3-USB-Keyboard-To-BLE | `96d352a423561cf7e321b6a214b7792d8fcdfa3a` | S3 USB 键盘→BLE HID；USB/BLE 分层和队列事件模型 |

在线来源：

- [Espressif USB Host Programming Guide](https://docs.espressif.com/projects/esp-idf/en/v5.0/esp32s3/api-reference/peripherals/usb_host.html)
- [Espressif USB Host HID example](https://github.com/espressif/esp-idf/tree/master/examples/peripherals/usb/host/hid)
- [Espressif BLE HID Device example](https://github.com/espressif/esp-idf/tree/master/examples/bluetooth/esp_hid_device)
- [WikDra gamepad bridge](https://github.com/WikDra/esp32-hid-gamepad-bridge)
- [ESP32KeyBridge](https://github.com/tanakamasayuki/ESP32KeyBridge)
- [finger563 USB/BLE HID](https://github.com/finger563/esp-usb-ble-hid)
- [KoStard USB keyboard to BLE](https://github.com/KoStard/ESP32S3-USB-Keyboard-To-BLE)
- [Espressif HID reconnect issue #11067](https://github.com/espressif/esp-idf/issues/11067)
- [ESP32-BLE-Gamepad reconnect issue #65](https://github.com/lemmingDev/ESP32-BLE-Gamepad/issues/65)

## 3. 他人项目的实现、优点与局限

### 3.1 WikDra/esp32-hid-gamepad-bridge

这是最重要的参考，因为作者不是只给示例代码，而是把长时间实机运行中发现的协议栈故障写进 `AGENTS.md`。其输出是 BLE XInput 手柄，输入是 BLE 键盘和鼠标；S3 已做实机验证。项目报告约 7.5ms 的手柄输出周期、15ms 的鼠标输入周期，并将连接参数实际值写入心跳日志。

最有价值的经验是：ESP-IDF `esp_hidh_dev_open()` 内部存在等待 callback 的 `portMAX_DELAY` 路径。若对端在 GATT discovery 中掉线，预期 callback 可能永远不来，调用任务永久睡眠，其他任务仍运行，于是普通 idle watchdog 看不出业务已死。该项目在外部记录 open 的开始时间，由另一执行上下文监督；超时后受控 `esp_restart()`，bond 留在 NVS，重启后自动连接。它还监听全局 GAP disconnect，而不是完全相信高层 HID 回调一定到达。

它的另一个经验是断开即清除保持状态，跨双芯片链路还发送 keepalive；接收方把“静默”定义为故障。这说明**只有发送端主动产生周期性可观测进展，接收端才可能区分保持输入与链路死亡**。

对本项目的启发：

- 不能只监督 USB callback；BLE owner、mapper 和监督器自身也要心跳。
- `connected/subscribed` 是配置状态，不是数据面存活证据。
- 对无法从内部取消的阻塞，必须在外部设置 deadline，最终重启是合理安全阀。
- 重启必须保留 bond，否则自动恢复变成人工重新配对。

局限：它主要是 BLE central→BLE peripheral，和本项目 USB Host→BLE peripheral 不完全相同；其已知阻塞位于 NimBLE HID Host，而本项目使用 Bluedroid HID Device。因此不能复制补丁，只能复制“独立 deadline + 保留 bond 重启”的架构。

### 3.2 ESP32KeyBridge

该项目把输入状态建模为 snapshot/pressed set，并把平台 callback 与桥核心隔离。输出 endpoint busy 时不阻塞，也不排队旧报告，而是在下一次 `update()` 重试当前状态；输入断开时立即从合并状态移除该设备，因此不会遗留卡住的按键。对相对量和一次性事件才使用有界流，持有状态不依赖历史队列。

测试方式也值得借鉴：纯转换逻辑用 PC host unit test 固定；adapter 先做 compile test；真实 USB/BLE 边界用两块 S3 peer test，验证组合键、斜向、断开释放以及端到端收到的状态。项目明确区分“build 成功”“硬件 peer 通过”和“人工 OS 验证”，不会把编译成功冒充可靠性证明。

对本项目的启发：

- 继续使用 latest-state overwrite，不增加输入帧队列。
- 保持状态必须周期重发；发送失败时重试最新状态而不是旧帧。
- recovery/断开先发布 Neutral，避免 Android 永久保持最后方向。
- 测试声明必须分层，不能声称离线测试能证明数小时射频运行零故障。

局限：该项目的 Arduino `update()` 模型依赖调用者持续调度；它本身没有为所有 adapter 提供本项目所需的毫秒级自主恢复。因此本项目保留 FreeRTOS owner 状态机，而不是迁移框架。

### 3.3 finger563/esp-usb-ble-hid

该项目使用 S3 将 BLE Xbox 控制器转成 USB Switch Pro 控制器。它固定低延迟连接参数（15ms、latency 0、4s supervision），断开 callback 立即清 `subscribed` 并启动重连线程；client 可在失败/断开时 self-delete，避免旧连接对象残留；只有 HID characteristic 订阅成功才进入业务状态，订阅失败就断开。

对本项目的启发：

- HID 可用必须以本次连接真实 CCCD/subscribe 为准，不能复用历史布尔值。
- 连接对象/handle 要按 generation 隔离，断开后不得跨代使用。
- connection interval、latency、supervision timeout 应显式请求并记录结果。

本项目已经比它更严格：使用本次 CCCD write、attribute handle/Report Reference 校验、generation、防旧 callback；supervision timeout 请求为 500ms。但 supervision timeout 只检测无线链路丢失，不能检测应用任务假死，所以仍需 continuity watchdog。

### 3.4 KoStard/ESP32S3-USB-Keyboard-To-BLE

该项目将 USB Host 事件送入固定长度 FreeRTOS queue，在独立任务中处理连接/断开；BLE 与 USB manager 分离。这证明了 S3 USB Host→BLE HID 的基本组合和多设备切换，但源码仍有 150/500ms 的同步 `delay()`，发送侧直接调用 BLE report API，缺少端到端 watchdog 和队列满后的关键事件保留。

对本项目的启发主要是反例：

- callback 只投递事件是正确方向，但 disconnect/recovery 不能依赖可能满的普通队列。
- 游戏输入路径不能出现 150/500ms delay。
- 复杂 gaming keyboard 可能耗尽 S3 USB Host channel；本项目只允许一个已确认的 Gemini receiver，维持禁用 Hub 是更可靠的约束。

### 3.5 Espressif 官方架构与公开问题

官方 USB Host 文档要求 Client task 和 Library/Daemon task反复调用各自的 event handler；transfer completion 和设备事件都在 client event handler 的调用上下文执行。这支持本项目将 Host library 与 USB owner 分成两个任务，并解释了为何不能在高频 transfer callback 内执行关闭、卸载、BLE notify 或无限等待：callback 不返回会阻塞同一 client 的后续事件和 housekeeping。

官方 HID 示例适合枚举与基本输入，不承诺游戏级的自动恢复。公开 issue 也显示“已 CONNECTED 但没有 input report”和 BLE HID 断线后不能重连并非纯理论问题。因此本项目不能仅依赖官方 example 的 happy path。

## 4. 本项目原有保护与本轮发现的缺口

原有代码已具备：USB/OUT/Control 单 owner、generation、callback 内不做 BLE、latest snapshot、Neutral、USB 10ms fast recovery、两级 Host rebuild、BLE 120ms congestion/pipeline timeout、CCCD 真值校验和 bond 保留。

仍有三个关键缺口：

1. `usb_health` 只监督 USB owner。若 `ble_owner`、`input_mapper` 或 BLE 事件处理任务被无限等待，USB 仍约 1kHz 前进，USB watchdog 会认为系统健康。
2. Task Watchdog 已启用但 `PANIC` 关闭且超时 5 秒。即使检测到调度饥饿，也可能只打印，不会自动恢复；用户看到的仍是长时间无输入。
3. `bridge_health` 收集了端到端状态，但没有独立决策者消费这些信息，所以它是诊断仪表，不是保护回路。

## 5. 本轮代码改造

新增 `continuity` 任务，固定在 Core 1、优先级 5、每 5ms 检查一次；USB Host/owner 固定在 Core 0，因此监督者不与被监督的主要 USB 执行链共用同一核心。

| 监控量 | 阈值 | 动作 |
|---|---:|---|
| USB owner 心跳 | 50ms | 标记连续性故障；USB 原有 10ms watchdog 通常会更早处理数据停顿 |
| BLE owner 心跳 | 50ms | 请求 BLE soft recovery |
| mapper 调度心跳 | 50ms | 标记连续性故障 |
| BRIDGE_RUNNING 下 BLE TX success | 250ms | 请求 BLE soft recovery；覆盖 neutral 150ms keepalive |
| 上述故障软恢复无证明 | 150ms grace | Neutral、rumble stop、`esp_restart()` |
| continuity/CPU 调度不再喂狗 | 2s | Task WDT panic/reset |

注意 mapper 心跳在每个 8ms 调度周期更新，而不是只在按键变化时更新；否则保持摇杆不动会被误判为 mapper 卡死。

新增 `ble_gamepad_request_recovery()`，外部监督器只锁存 recovery sequence 并唤醒 BLE owner，不在监督任务里直接销毁 BLE 对象，继续遵守单 owner 生命周期原则。

`sdkconfig.defaults`、release、debug 都启用 `CONFIG_ESP_TASK_WDT_PANIC=y` 并把 timeout 改为 2 秒。continuity task 显式加入 Task WDT；两个 idle task 仍被监督，可捕获整核被高优先级死循环饿死。

## 6. 为什么这是“在长时间无反应之前解决”

软件无法在第一个丢失的无线包之前知道未来会故障，但可以禁止故障发展成长时间无反应。本版本的控制闭环是：

```text
正常：USB约1ms进展 → mapper每8ms调度 → BLE状态约8/30/150ms发送
异常：10~50ms发现局部停顿 → soft recovery
仍异常：再等最多150ms → 受控重启
监督器也异常：硬件Task WDT最多2s复位
```

因此原先“很久以后才断开再连接”的无限等待类别被替换为明确上界。需要诚实说明：受控 BLE 重连或芯片重启本身仍可能超过游戏能容忍的时间；要做到故障时完全无输入缺口，需要双 S3 冗余、外部 USB/BLE mux 或改变输出链路，单板无法无缝接管。但本轮消除了单板软件可以自主消除的长时间假活窗口。

## 7. 烧录前验证门槛

必须按顺序完成：

1. release clean build，确认 WDT panic/2s 和所有新增 API 进入最终 sdkconfig。
2. debug build，运行已有 USB/BLE fault-injection model tests。
3. 实板 debug 注入：BLE notify 1/3/10 次失败、congestion、callback queue pressure、USB IN/OUT/all no-progress、owner stall、valid stall、missing DEV_GONE、recovery reentry。
4. 重启后读取日志，确认不是 boot loop，bond 未擦除，CCCD 恢复且进入 RUNNING。
5. 烧录 release，再做串口运行窗口，检查约 1kHz USB、BLE TX 频率、heap minimum、recovery/restart 计数均正常。

只有步骤 1 能在没有板子的情况下完成；步骤 2～5 需要当前 S3、接收器和 Android/PC peer。最终报告必须逐项写明实际完成与未完成，不能用模拟 PASS 代替实机。

### 7.1 2026-09-04 实际验证记录

- release 与 debug 均完成全量编译；release 大小 `0xd3940`，factory app 分区剩余 17%。生成配置确认 Task WDT panic 已开启、timeout 为 2 秒；release 中两个 fault-injection 开关均关闭。
- debug 固件实板启动成功，Gemini receiver 完成枚举、claim、IN/OUT owner 启动和设备描述符校验；Android peer 自动恢复已有 bond，CCCD 生效并进入 `RUNNING`。
- 实板执行 `test ble_recovery`：单次失败、连续 3 次失败、连续 10 次失败、拥塞切换、恢复重入、旧 generation、callback pressure、idle-no-recovery 全部 PASS。
- 实板执行 `test usb_recovery`、`test usb_control`、`test out_recovery`：IN/OUT/all no-progress、owner/valid stall、缺失 DEV_GONE、L3 timeout、恢复重入、control timeout race、stale/duplicate callback、malformed descriptor、OUT coalescing/stop priority 和资源释放全部 PASS。
- 实板执行破坏性 `fault usb_owner_stall`：命令在启动后 2036ms 注入；2086ms（心跳停止后约 50ms）continuity supervisor 报警；2236ms（再过 150ms）执行受控重启。启动日志显示 `RTC_SW_CPU_RST`，随后 BLE 于新启动 591ms 自动连接、691ms 恢复 `RUNNING`，USB 于 1141ms 恢复 `RUNNING`；bond 数保持 3，未擦除 NVS，也未进入 boot loop。
- 最终还需把关闭注入接口的 release 固件覆盖烧入，并观察一次 release 启动窗口；该结果记录在交付回复中。

## 8. 后续若仍要提高到接近无感

优先级从高到低：

1. 用第二块 S3 做 BLE HID peer 自动化，连续 8～24 小时发送带 sequence 的变化状态，接收端 assert 最大间隔，而不是靠人打游戏。
2. 给当前 Gemini receiver 增加可控 VBUS load switch；Host controller rebuild 无法修复接收器固件死锁时，可在几十毫秒内硬断电重置 dongle。
3. 双机热备：主机输出，备机同步最新输入和健康状态；需要外部链路/切换硬件，否则两个 BLE HID peripheral 无法对同一 Android 会话透明接管。
4. 保存 reset reason 与 continuity fault 到 RTC/NVS 的有界环形记录，以便区分 BLE owner、mapper、USB owner 或 WDT 触发，但这属于诊断增强，不应阻塞本轮保护。
