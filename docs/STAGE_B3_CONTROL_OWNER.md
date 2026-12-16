# Stage B3 — Control transfer、Descriptor 与关键生命周期事件

## 结论

B3 已实现并完成 Debug/Release 构建、真实 Descriptor 请求、真实 submit 失败重试、真实超时兜底重启以及超过 60 秒的 USB/BLE 速率验证。B1、B2 和 BLE 冻结路径未改动。B4 的 USB 整体无进展检测尚未实现，只保留统一恢复入口。

## 修改文件

- `main/usb_control_owner.c`、`main/usb_control_owner.h`：新增唯一 Control Owner、状态机、Descriptor 校验、统计和 Debug 注入。
- `main/usb_host_service.c`、`main/usb_host_service.h`：Owner 集成、关键事件锁存、统一恢复入口和调试命令。
- `main/usb_descriptor_dump.h`：仅保留深拷贝的 receiver profile/Descriptor 元数据定义。
- `main/usb_descriptor_dump.c`：删除旧 worker、信号量和直接 Control API 路径。
- `main/CMakeLists.txt`、`main/Kconfig.projbuild`、`sdkconfig.debug`、`sdkconfig.release`：构建源和默认关闭的故障注入配置。

## 原路径与修复

旧 Descriptor worker 会自行分配/提交 Control transfer，并通过信号量等待 callback；这造成 USB 对象多 Owner、无限等待及 detach 时释放竞态。现在 worker/CLI 只能写入逻辑请求槽；transfer、device handle、提交、取消、复用和释放全部由 USB Owner 完成。结果经严格校验后深拷贝，不暴露 USB Host buffer 或 transfer 指针。

## Control 状态机

`IDLE -> SUBMITTING -> PENDING -> COMPLETED -> IDLE` 是正常路径。submit 错误进入 `ERROR`，在原 deadline 内每 20 ms 重试。deadline 到达进入 `CANCELLING`；收到 `CANCELED/NO_DEVICE` 后进入 `CANCELLED -> IDLE`。取消 callback 在 500 ms 内仍不到达时进入 `ABANDONED`，保留可能仍被 Host 引用的 transfer，并调用统一恢复入口；B4 完成前由 `esp_restart()` 兜底。

同一时刻最多一个 Control transfer 在途；`PENDING/CANCELLING` 不释放、不复用、不重复提交。callback 只校验和更新状态，不阻塞等待。

## timeout/cancel 时序

1. 调用方请求带 request id、usb generation、deadline 和来源。
2. Owner 提交并继续以有限 10 ms 周期调用 `usb_host_client_handle_events()`。
3. deadline 到达只表示调用方超时，不表示 transfer 已结束。
4. Owner 标记 `CANCELLING` 并非阻塞地请求 halt/flush。
5. callback 确认结束后才允许复用/释放。
6. callback 永不到达时标记 `ABANDONED`，不 free，提交 `CONTROL_STUCK`；当前阶段执行软件重启。

真实 ESP-IDF 5.5.1 测试中，对 endpoint 0 的 halt/flush 返回 `ESP_ERR_INVALID_ARG`，随后 500 ms 无 callback，系统按上述安全出口重启；没有释放在途对象，也没有 Task WDT。

## Descriptor 校验

启动与 `descriptor read` 使用标准 Device Descriptor：检查 `actual_num_bytes`、18 字节长度、descriptor type、`bLength` 和 configuration 数量。HID report parser 同时拒绝空、超过 1024 字节、截断 short/long item 和非法 long-item 长度。配置 profile 解析检查总长度、interface/endpoint 边界、endpoint 类型和 packet size。失败只计数并结束请求，不让 Owner 永久停在枚举状态。

## 关键事件非丢失

`DEV_NEW/DEV_GONE` 由 `usb_host_client_handle_events()` 在 Owner 上下文直接交付；最新设备状态在 critical section 内合并保存。`STOP` 和 `RECOVERY_REQUEST` 使用独立锁存槽并通知 Owner，不经过可能满的普通队列。Debug 请求允许返回 BUSY。验收统计 `critical_event_lost=0`。

## generation 与竞态过滤

| 场景 | 处理 |
|---|---|
| DEV_GONE 先到 | 停止新提交，Control 进入取消；callback 确认后才收尾 |
| callback 先到 | 仅完成匹配 pointer/request id/generation 的当前请求，随后 DEV_GONE 正常关闭 |
| timeout 与 callback 竞争 | Owner 串行观察状态；已完成则发布结果，已取消则忽略普通 completion |
| STOP 与 DEV_NEW 同时 | STOP 锁存优先，禁止建立新生命周期 |
| 旧 DEV_GONE 晚到 | device handle/generation 不匹配，不关闭新 device |
| 旧 callback 晚到 | pointer、request id 或 submitted generation 不匹配，计 stale，不改新对象 |
| 调用方已超时后 completion | 可安全结束 transfer，但不再发布为调用方成功结果 |

## 自动与真实测试

`test usb_control` 输出的状态机/边界自动测试通过：正常完成 100、timeout 20、timeout/callback 竞争 100、延迟 completion、stale 100、duplicate 防护 100、malformed/truncated 各 100、DEV_GONE/pending 100、关键事件压力和资源模型；`critical_event_lost=0`、最大 in-flight=1。这里部分破坏性场景是板内状态模型测试，避免反复重启或直接 free 在途对象。

真实测试补充：

- 启动和显式 Descriptor 请求均返回 18 字节并通过校验。
- submit 失败注入 1/3/10 次均在 deadline 内恢复并完成请求。
- 真实 Control timeout 进入 `ABANDONED` 后通过统一恢复入口软件重启，证明没有永久阻塞。
- 活跃设备统计：`ctrl alloc=1 released=0 in_flight=0 max=1`；对象仍属于当前 USB generation，因此 released 为 0 是正常状态。

日志：`logs/gemini_stage_b3_descriptor_real.log`、`logs/gemini_stage_b3_control_submit_faults.log`、`logs/gemini_stage_b3_control_test.log`、`logs/gemini_stage_b3_control_timeout_real.log`、`logs/gemini_stage_b3_final_130s.log`。

## 60 秒速率与构建

240 秒统计窗口：USB reports 227862，平均 952.30 Hz，min 0.250 ms，max 120.070 ms，p95 1 ms，p99 2 ms；BLE attempts/success 10307/10307，平均 124.89 Hz，min 3.768 ms，max 41.699 ms，p95/p99 9 ms。B1 submit failure=0，B2 max in-flight=1，Control in-flight=0。

Debug 构建成功，应用 874832 字节；Release 构建成功，应用 852512 字节。Release 配置关闭 `CONFIG_GEMINI_USB_FAULT_INJECTION`，产物中不存在 Control fault/test/descriptor CLI 字符串。

## B4 接口预留

`usb_owner_request_recovery(reason)` 是唯一非阻塞入口，原因包含 `CONTROL_TIMEOUT`、`CONTROL_STUCK`、`CRITICAL_EVENT_INCONSISTENT`、`DESCRIPTOR_FATAL` 和 `OWNER_NO_PROGRESS`。B3 未另建恢复状态机；B4 将接管有限时间协作恢复及 USB Host 整体无进展检测。
