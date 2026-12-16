# BLE HID 不断开连接的原链路恢复研究与实现

日期：2026-09-04

## 1. 问题边界

游戏弹出的“控制器已断开”来自 Android 收到了真实 BLE GAP/ACL 断开。固件主动调用 `esp_ble_gap_disconnect()`、重启 BLE stack 或重启 S3，都会让系统产生该事件；随后自动重连虽然能恢复控制，但无法阻止游戏先弹窗。

能够无弹窗修复的范围是：ACL 连接仍在、手机仍保留 HID CCCD subscription，但 ESP32-S3 的 GATT notification 暂时拥塞、enqueue 失败、完成事件延迟或本地发送状态机失去进展。物理射频链路超过 supervision timeout、手机主动断开、S3 失电或芯片必须复位时，外设端无法伪装成连接仍然存在。

## 2. 全网项目与官方实现中学到的模式

### Espressif Bluedroid GATTS

`esp_ble_gatts_send_indicate(..., need_confirm=false)` 实际发送 notification。调用返回值表示 Bluedroid 是否接受本次提交；`ESP_GATTS_CONGEST_EVT` 是发送流控信号。notification 不要求手机返回 ATT confirmation，不能把短时间没有 `ESP_GATTS_CONF_EVT` 当成连接死亡。

Espressif 对 BLE 吞吐问题的公开答复也建议：显式请求低 latency 的 connection parameters，并在发送端做流控；对于 indication 才等待 confirm 后发送下一包。对本项目的直接结论是：HID notification 应依据 congestion/提交结果保留最新状态并重试，不能用 indication 的确认模型在 120ms 后主动断线。

### WikDra/esp32-hid-gamepad-bridge

该项目最重要的经验是避免库内部 `portMAX_DELAY` 把 HID 工作线程永久困住，并使用外部 watchdog 兜底。它证明了“库调用未返回”需要独立监督，但 watchdog 重启属于最后一级，不能作为普通 GATT 抖动的第一反应。

### ESP32KeyBridge

它使用状态快照而非不可丢失的每事件队列：发送失败时保留最新键盘状态，下一次可写时重试；连接真实断开时才清理 held state。对游戏手柄同样适用：摇杆/按钮只需要最新完整 report，旧 report 可以合并，连接对象不应因暂时 backpressure 被销毁。

### finger563/esp-usb-ble-hid

该项目区分“已连接”和“已完成 HID subscription”，失败/断开后才删除 client。启发是连接、订阅和业务发送进展是三个不同健康层次；业务发送层故障不应反向伪造为连接层故障。

### KoStard/ESP32S3-USB-Keyboard-To-BLE

其 USB/BLE manager 分离和队列转发证明 S3 可以长期维持 USB Host→BLE HID，但同步 delay 和直接发送不适合游戏级延迟。本项目继续保留单 owner、callback 只记录状态、latest snapshot 合并的结构。

## 3. 原代码为什么会弹窗

原代码在以下应用层情况直接进入 `begin_recovery()`：

- 连续 10 次 notify API 失败；
- congestion 持续 120ms；
- notification completion 120ms 没有进展；
- 有最新输入但两秒没有成功发送；
- continuity supervisor 发现 TX success 超过 250ms 未更新。

`begin_recovery()` 随即调用 `esp_ble_gap_disconnect()`。因此即使 ACL、conn_id、CCCD 和 bond 都正常，短暂的手机调度延迟或 GATT backpressure 也会被升级为真实断开，游戏必然看到断开事件。

## 4. 本轮原链路修复

新的 `begin_recovery()` 对 GATT/TX 故障只执行原链路修复：

1. 保留 `conn_id`、remote address、CCCD、bond、generation 和 HID attribute handle；
2. 不调用 `esp_ble_gap_disconnect()`，不重建 HIDD，不重启 S3；
3. 清除本地 congestion、completion deadline、发送节流和失败 streak；
4. 不清除 latest input，不先发送 neutral，5ms 后重发最新完整 report；
5. 日志同时打印保留的 conn_id/generation，便于证明恢复没有换连接。

`confirm=false` 的成功 notification 不再启动 120ms ATT confirmation deadline。真实 `ESP_GATTS_CONGEST_EVT` 仍会暂停发送；拥塞超时后允许一次最新状态探测，若底层仍拒绝则指数退避并继续保留最新状态。

continuity supervisor 也把 `tx_stale` 从“150ms 后重启”的致命故障中移除。只要 USB owner、BLE owner 和 mapper 心跳继续前进，TX 停顿只请求原链路修复。owner 本身卡死仍由 50ms 心跳与 150ms grace 触发复位，因为这种情况下执行原链路代码已经不可能。

## 5. 新的故障分级

| 故障 | 是否主动断开 | 处理 |
|---|---:|---|
| notify enqueue 暂时失败 | 否 | 指数退避、保留并重发最新 report |
| GATT congestion | 否 | 暂停；超时后原连接探测重发 |
| notification completion 缺失 | 否 | notification 不等待 ATT confirm |
| TX success 超时但 owner 有心跳 | 否 | 原链路修复，conn_id/generation 不变 |
| 手机主动断开/真实 supervision timeout | 无法阻止 | 清理旧 generation 后自动重连 |
| BLE/USB owner 任务卡死 | 必须复位 | 50ms 检出，150ms grace 后重启 |
| 整核调度失效 | 必须复位 | 2s Task WDT |

## 6. 验证要求

调试固件必须注入连续 1/3/10 次 notification 失败和 congestion，并确认：恢复日志中的 conn_id、generation 始终不变，期间没有 `GATTS DISCONNECT`。随后再验证 USB owner 真卡死仍能触发最后一级复位，避免“为了不断线”而重新引入永久无响应。全部通过后才能烧入关闭故障注入的 release 固件。

## 7. 实板验证结果

- debug 固件完整编译并烧入 ESP32-S3；Android 使用已有 bond 自动连接，`conn_id=0`、`generation=1`，CCCD 恢复并进入 RUNNING。
- 注入 `fault ble_notify 10` 后，失败重试采用 20/100ms 退避；TX health 在约 250ms 请求原链路修复。日志为 `in-link repair #1 ... conn=0 gen=1 retained`，之后恢复 RUNNING，全程没有 `GATTS DISCONNECT`、没有 advertising、没有 generation 增加、没有芯片复位。
- 注入 `fault ble_callback_drop` 同时制造普通队列压力和 congestion。critical snapshot 未丢失；120ms 后原链路修复，日志仍为 `conn=0 gen=1 retained`，之后恢复 RUNNING，全程没有断开事件。
- 队列压力一度让 BLE owner 心跳延迟约 50ms，独立 continuity supervisor 正常报警；owner 恢复进展后报警自动解除，没有错误升级为重启。这验证了恢复分级而非简单关闭 watchdog。
- 上一轮 `fault usb_owner_stall` 已证明真正 owner 卡死仍会在 50ms 检出、150ms grace 后复位，因此本轮改变没有取消最后一级硬恢复能力。

## 8. 复盘修正：不能把 API 接受等同于完成

后续真实游戏卡顿暴露了第 4 节初版实现的错误：初版在 `esp_ble_gatts_send_indicate()` 返回 `ESP_OK` 时立即刷新 TX success，并由应用自行清除 congestion。进一步核对 ESP-IDF 5.5.1 的 `bta_gatts_act.c` 后确认，`need_confirm=false` 虽然不等待 Android 的 ATT indication confirmation，但 Bluedroid 仍会为 notification 产生本地 `BTA_GATTS_CONF_EVT`/`ESP_GATTS_CONF_EVT`，其中包含实际 GATT submission 状态。初版因此可能持续制造“健康假阳性”。

最终实现已改为：

- 每条连接只允许一个 notification 在途；
- API 返回 `ESP_OK` 只记录“已提交”，不计成功、不刷新健康时间；
- 只有当前 conn_id、generation 和 input handle 匹配，且 `ESP_GATTS_CONF_EVT.status == ESP_GATT_OK`，才增加成功计数并刷新 `last_ble_tx_success_us`；
- completion 超过 120ms 未到才解除本地在途标志并重发最新状态；
- congestion 只能被真实 `ESP_GATTS_CONGEST_EVT(congested=false)` 清除，原链路修复不得伪造 uncongest；
- 新增 `fault ble_tx_complete_drop N`，直接丢弃真实 completion，用于覆盖此前没有测试到的失败路径。

实板丢弃连续 3 个 completion 的结果：每次约 120ms 检出 pipeline 无进展并原链路重试，最后一次 completion 到达后恢复 RUNNING；全程 `conn=0, gen=1 retained`，没有 DISCONNECT。随后注入 congestion→uncongest，只有第二个真实解除事件到达后才恢复 RUNNING，没有通过应用假清除拥塞。
