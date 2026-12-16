# ESP32-S3 板内软件可靠性审计（EXP9）

审计日期：2026-08-16  
审计范围：`main/`、`sdkconfig`、EXP1–EXP9 构建/运行日志。  
明确排除：供电、线材、接口接触、USB Hub/接收器/手柄/Android 硬件故障。  
本轮只审计，未修改 HID 描述符、映射、USB 协议、震动协议、BLE 身份或运行代码。

## 结论摘要

当前固件不能满足“内部异常后自动检测并分级恢复”。主要原因不是功能映射，而是资源所有权和状态机缺失：

1. USB IN transfer 同时由完成回调和 `input_recovery_task` 提交，状态更新不是原子的，存在重复提交竞态。
2. USB 停止流程在等待完成超时或 flush 失败后仍释放 transfer，存在异步回调访问已释放对象的风险。
3. USB 没有 generation、分级恢复、幂等恢复入口和进度监控。
4. BLE 只记录 `connected`，没有区分 HID ready、客户端订阅、拥塞和发送进行中状态。
5. 输入队列已采用长度 1 overwrite，并限制到约 125 Hz；但发送失败后仍按 8 ms 永久重试，没有退避、拥塞恢复或重连策略。
6. Task WDT 已启用，但只自动监控 Idle task；项目关键任务没有自行注册或喂狗，因而无法证明各自活性。
7. 没有健康监控、内存/栈水位、故障历史、复位原因、SAFE_MODE 或故障注入框架。

现有日志证据：`logs/gemini_xbox_exp8_failure_live.log` 中 USB `Input stream healthy` 序号持续增长到至少 125000，同时出现大量 `BLE_HIDD: Send Input Indicate Failed: -1`。这证明该次“突然无响应”发生时 USB 输入链路仍有进展，故障位于板内 BLE HID 发送路径或其状态管理。

## 风险清单

| ID | 文件和位置 | 等级 | 触发条件 | 可能表现 | 当前防护 | 建议修改 |
|---|---|---:|---|---|---|---|
| U1 | `gemini_receiver.c:38-71`, `74-123` | 严重 | callback 重提交失败，将 `transfer_pending` 置 false；恢复任务读取后提交；或状态更新时序交错 | 同一 transfer 重复提交、非法状态、输入链静默停止 | 临界区只保护布尔值读取/写入，不保护“判定+提交+提交结果”整体 | 所有 submit 只由 USB owner task 执行；callback 只投递 COMPLETE 事件；提交前原子标记 SUBMITTING/PENDING |
| U2 | `gemini_receiver.c:55-60` | 严重 | `usb_host_transfer_submit()` 成功后、写入 `transfer_pending=true` 前发生停止或其他恢复 | owner 误判无 pending，重复提交或释放仍在途 transfer | 无 | 在 owner 状态机中先转换状态，再提交；失败则回滚；外部任务禁止接触 transfer |
| U3 | `gemini_receiver.c:208-224` | 严重 | endpoint flush 失败，或 `transfer_done` 1 秒超时 | 仍在途 transfer 被释放，后续 callback UAF/崩溃/随机无响应 | 有限等待，但未检查 take 结果，flush 失败不等待 | cancel/halt 后必须等待明确 callback/cancel complete；超时不得 free，进入 Level 3/4 |
| U4 | `gemini_receiver.c:109-123` | 高 | 任意非 `NO_DEVICE` 错误 | callback 直接调用 USB API、打印日志并决定恢复 | resubmit 失败后恢复任务会重试 | callback 只复制结果并投递事件；所有重提/退避由 USB owner task 完成 |
| U5 | `gemini_receiver.c` 全局状态 | 高 | stop/start、旧 callback 延迟到达、模块重建 | 旧 callback 操作新 transfer/信号量/状态 | 无 generation | 每次初始化递增 generation；transfer context 保存 generation；旧回调只计数退出 |
| U6 | `gemini_receiver.c:192-238` | 高 | 恢复或断开期间 stop 重入 | 重复 delete/free/release，状态半初始化 | 入口有一个弱早退条件 | 单一 owner + recovery flag；STOPPING/REINITIALIZING 状态；清理函数幂等化 |
| U7 | `usb_host_service.c:134-213` 与 `gemini_receiver.c` | 高 | 设备事件、输入恢复、震动并发 | device/interface/transfer 没有唯一所有者 | worker 持有局部 `open_device`，但 receiver/recovery/rumble 也直接操作 | USB owner task 独占 client/device/interface/IN/OUT transfer；其他模块只发事件 |
| U8 | `usb_host_service.c:82-101` | 高 | 设备事件队列满 | DEV_GONE 事件被丢弃，旧 handle 永久保留 | 仅打印一次错误 | 关键断开事件不可丢；使用保留槽/事件位/overwrite 状态并由 owner 定期核验 |
| U9 | `usb_host_service.c:65-79`, `125-131` | 高 | host/client 事件处理任务卡死或 API 永久不返回 | USB 全部停止且无恢复 | `portMAX_DELAY`，无 heartbeat/WDT | 使用有限超时处理事件、记录 heartbeat/progress；注册各自 Task WDT；软件 watchdog 分级恢复 |
| U10 | `usb_host_service.c:216-257` | 中 | 启动中途 task 创建或 ready 超时 | 已创建资源/任务泄漏，服务处于半启动状态 | 无回滚 | 明确 STARTING 状态和逆序回滚；只由 owner 初始化/反初始化 |
| U11 | `usb_host_service.c:260-265` | 高 | 需要模块内部重建 | stop 实际不停止 USB tasks/client/host | 无 | 实现协调 shutdown，禁止直接 `vTaskDelete` 活跃 owner；先唤醒、退出、注销、卸载 |
| U12 | `usb_descriptor_dump.c:117-146` | 高 | control transfer callback 丢失或 USB 内部异常 | descriptor worker 永久阻塞 | `portMAX_DELAY` | 有限超时；取消并等 callback；失败交 owner 状态机，禁止超时后直接 free |
| U13 | `gemini_receiver.c:86,100` | 低 | 长时间运行约 2^32 个报告 | sequence 回绕，健康日志周期异常但功能通常不受影响 | `%1000` 可在回绕后继续 | 统计改 `uint64_t`；超时一律使用无符号差值 |
| U14 | `gemini_receiver.c:80-99` | 中 | callback 热路径高频运行 | mapper queue 操作、memcmp/copy、日志格式化拖慢 USB event task | INFO 下逐报告 hex 已关闭；每 1000 报告 INFO | callback 仅复制最小数据并无阻塞投递；统计/日志移到 owner/health task，按时间限速 |
| B1 | `ble_gamepad.c:35,94-137,165-170` | 严重 | GAP 已连接但 HID 尚未 ready、CCCD 未启用、链路拥塞或正在断开 | `esp_hidd_dev_input_set` 连续失败，Android 无输入 | 只检查 `s_connected` 和指针 | 建立独立 BLE 状态：gap_connected/hid_ready/notify_enabled/congested/in_flight；满足全部条件才发 |
| B2 | `input_mapper.c:72-97` | 高 | BLE send 持续失败 | 每 8 ms 永久重试，堆栈/控制器持续受压，无法自恢复 | 长度 1 overwrite；失败日志每 100 次 | 指数或分级有限退避；只保留最新状态；失败阈值进入 CONGESTED/RECOVERING，必要时重连 BLE |
| B3 | `input_mapper.c:78-95` | 中 | BLE 不可发送时 USB 仍高速输入 | 最新状态持续覆盖但无 overwritten/最大延迟统计，无法判断丢失程度 | overwrite queue 已防止无限增长 | 增加 received/sent/overwritten/failures/max interval `uint64_t` 统计 |
| B4 | `ble_gamepad.c` | 高 | BLE 内部失去进展但没有 disconnect event | 永久 `connected=true`，持续失败且不重新广播 | 无 last success/失败阈值 | BLE owner 记录 last attempt/success；超时进入恢复；generation 隔离旧事件 |
| B5 | `ble_gamepad.c:94-137` | 中 | 高频 Output report/异常长度或日志后端变慢 | BLE callback 被串口日志拖延 | 有长度下限检查；但逐条 INFO+HEX | callback 只校验、复制、零等待投递；HEX 降 DEBUG；同类错误限速 |
| B6 | `ble_gamepad.c:139-162` | 高 | GAP/GATTS/HIDD 初始化任一步失败 | rumble task/queue 或部分 BLE 栈遗留，无法再次干净 start | 只回滚 task 创建失败 | 分阶段 init 状态与逆序回滚；generation；幂等 start/stop/recover |
| B7 | `ble_gamepad.c:173-188` | 高 | stop 与 event callback/mapper send 并发 | `s_hid_dev`、queue、task 可能被并发访问 | 无锁、无 owner、无 generation | BLE owner 独占资源；stop 变为 owner event；等待停止确认后释放 |
| R1 | `rumble_engine.c:16-45,79-88` | 严重 | OUT transfer 在途时 detach/device close | callback 后到并 free，或提交使用已失效 device handle；没有在途计数 | 每次 callback 自由 free | OUT transfer 也归 USB owner；预分配或跟踪池；detach 前取消并等待全部完成；generation 检查 |
| R2 | `rumble_engine.c:24-45` | 中 | 高频震动报告 | 每次 alloc/free，可能产生 heap 压力/碎片 | 队列长度 1 限制请求积压 | 固定预分配 OUT transfer 或小型有界池；记录 alloc/free/in-flight |
| R3 | `rumble_engine.c:49-53,79-88` | 高 | timer callback 与 detach/USB close 交错 | timer 使用旧 `s_device` 提交 stop | detach 尝试 `xTimerStop(...,0)`，未确认 timer command 已处理 | timer 只向 USB owner 发 STOP_RUMBLE 事件并带 generation；detach 清空待处理状态 |
| C1 | 多个文件的静态全局变量 | 高 | 双核 callback/task 并发 | 非原子状态竞态：`s_connected`、rumble handle、service 状态等 | receiver 部分字段有 spinlock，其他无 | 单一 owner维护；跨任务只传消息；少数观测值用原子/临界区 |
| C2 | `input_mapper.c:78`, `ble_gamepad.c:84`, USB tasks | 中 | 依赖对象被删除或任务需要退出 | `portMAX_DELAY` 任务无法自然停止，只能外部强删 | 当前生命周期通常与固件一致 | 有限 timeout 或 shutdown notification；任务自行退出并确认，禁止强删活跃任务 |
| C3 | 任务优先级：mapper/recovery/rumble=4，USB client/worker=3，host=2 | 中 | BLE/恢复/日志压力较高 | 较高优先级任务可能延迟 USB Host 事件泵；优先级依据未说明 | 各循环多数会阻塞/delay | 基于测量调整；USB event pump 不应低于普通 bridge；记录 runtime/stack，避免恢复任务高优先级轮询 |
| C4 | `app_main.c:23-27` | 高 | 任一运行期任务死亡或内部状态卡死 | 没有 supervisor，系统继续处于半工作状态 | 启动失败会 `ESP_ERROR_CHECK` 重启 | 增加 health_monitor：heartbeat 与 progress 分开判断；模块→任务→系统恢复 |
| W1 | `sdkconfig:1642-1647` | 高 | 任一关键任务永久阻塞或忙循环 | Task WDT 不会指出/复位该任务 | WDT 仅自动检查 Idle CPU0/1；关键任务未调用 add/reset | 仅让可周期运行的关键 owner/bridge/health 任务各自注册并喂自身；需要时启用 panic |
| W2 | 全工程 | 高 | panic/assert/WDT reset | 重启后不知道根因，可能无限重启 | 默认启动日志可能显示 ROM reset reason，但未持久化归类 | RTC/NVS 保存最近故障、reset reason、时间窗计数；同故障 10 分钟 3 次进入 SAFE_MODE |
| M1 | 全工程 | 中 | 长时间运行/异常恢复 | heap/最大块/栈余量下降无法提前检测 | Stack canary 开启；heap poisoning 关闭；无指标 | health task 周期记录 heap、minimum heap、largest block、每任务 high watermark、transfer 分配差额 |
| M2 | `input_mapper.c:47-69` | 低 | 非 20 字节 USB 报告 | 数组读取越界 | `input_mapper_submit` 只接受 `length==20` | 保持；并在 USB owner 记录 invalid-length 计数，外部数据先验证 Report ID/长度 |
| L1 | HIDD 组件及 `gemini_receiver.c:100-102` | 中 | 故障持续或 125 Hz 长时间运行 | 底层 HIDD 每次失败自身打印 ERROR，应用层限速也无法阻止底层日志洪泛；USB 健康日志约每秒一次 | 应用失败日志已限计数 | 失败后退避从源头减少调用；健康日志按时间降低频率；热路径禁 INFO/HEX |

## 已经具备的有效防护

- `input_mapper` 使用长度为 1 的 overwrite queue，输入报告不会形成无限历史积压。
- mapper 在发送前会排空到最新报告，并有约 8 ms 发送节流。
- mapper 应用层失败日志只打印第 1 次及每 100 次。
- USB 输入报告严格接受 20 字节；mapper 内部固定数组访问在该条件下安全。
- USB 输入 transfer 正常 callback 分支会尝试重新提交；失败后有 250 ms retry，这避免了一部分“单次 submit 失败后永久停止”。
- 默认日志级别为 INFO，USB 逐报告十六进制日志处于 DEBUG。
- FreeRTOS stack canary 已开启。

这些防护不足以解决资源竞态、状态错误、旧回调和模块级恢复。

## 建议的实施顺序（保持功能行为不变）

1. **第一阶段：可观测性和所有权骨架**  
   新增 `health_monitor`、结构化统计、reset reason；把输入 latest-state queue 和中性报告接口保留。先不改变 HID/映射/协议。
2. **第二阶段：USB 单一 owner 状态机**  
   合并 USB device/interface/IN/OUT transfer 所有权；callback 仅投递事件；加入 generation 和幂等 Level 1–4 恢复。
3. **第三阶段：BLE 单一 owner 与背压**  
   mapper 只提交最新状态；BLE owner 判断 ready/notify/congested、执行发送、退避和恢复。
4. **第四阶段：Watchdog 与重启保护**  
   各关键任务喂自己的 Task WDT；health task 依据 heartbeat/progress 分级恢复；持久化故障历史并实现 SAFE_MODE。
5. **第五阶段：调试构建故障注入**  
   使用编译开关加入串口 fault 命令；正常构建完全不包含或不启用注入行为。

## 故障检测与恢复映射（设计目标）

| 故障 | 检测条件 | 层级 | 最大目标恢复时间 |
|---|---|---:|---:|
| 单次 USB submit/transfer 错误 | callback/submit result 非 OK，generation 匹配 | USB L1：退避重提 | 500 ms |
| USB 连续错误 | fail streak 达阈值或 pending 超时 | USB L2：取消并重建 transfer | 2 s |
| USB client/host 状态失效 | L2 失败或 owner 无 progress | USB L3：模块反初始化/重初始化，generation++ | 5 s |
| USB owner 卡死 | heartbeat 超时或状态机长期不收敛 | L4：记录原因并安全重启 | 8 s |
| BLE 单次 notify 失败 | send result 非 OK | BLE 背压：保留最新状态并退避 | 100–500 ms |
| BLE 持续拥塞 | fail streak/last success 超时 | BLE 模块恢复或受控断开重连 | 5 s |
| BLE owner 卡死 | heartbeat 超时 | 任务/模块恢复，失败后系统重启 | 8 s |
| Bridge 卡死 | heartbeat 超时；不能以“无按键”为依据 | 重建 bridge task/queue，清缓存 | 3 s |
| 恢复重入 | atomic recovery flag 已置位 | 忽略重复请求并计数 | 即时 |
| 旧 callback | callback generation != current | 只记录并安全退出 | 即时 |
| 内存持续下降 | 多窗口内 minimum/largest block 单调下降且 transfer 差额异常 | 标记 POSSIBLE_MEMORY_LEAK；模块恢复，必要时重启 | 配置化 |

任何恢复完成后必须先清输入/震动缓存，提交一次中性状态，再转发最新真实状态。

## 本轮未执行的项目

- 尚未修改运行代码，因此没有新的 build/flash。
- 尚未加入 fault 命令，故没有故障注入 PASS/FAIL 结果。
- 尚未运行 2 小时、30 分钟 125 Hz 压力测试。
- EXP9 尚无长时间 monitor 日志，不能宣称其已解决 BLE 失效。
- ESP-IDF HIDD 封装是否公开提供 CCCD/拥塞/confirm 的完整事件仍需在实施 BLE owner 前核对；若封装未公开，需在不改 HID 描述符的前提下从 GATTS 事件维护等价状态。

因此当前交付状态是“审计完成，尚未加固”，不能认定稳定性目标已经通过。
