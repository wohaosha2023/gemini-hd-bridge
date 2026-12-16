# 阶段 B2：OUT/震动 transfer 所有权

日期：2026-08-16。实现与板内测试完成；最终关闭仍等待 Y700 CCCD 重新订阅后的 BLE 60 秒对照，以及一次人工触感确认。

## B1 前置确认

`client_event_callback -> owner_device_gone -> gemini_receiver_owner_request_stop` 只置 CANCELLING 并发起 halt/flush，立即返回；没有在 callback 内等待后续 callback。Owner 使用 10 ms 有限超时继续调用 `usb_host_client_handle_events()`，后续 CANCELED/NO_DEVICE callback 后才由 housekeeping 释放。

IN submit 失败保存 `retry_at_us=now+20000`。Owner 的 `usb_host_client_handle_events()` 固定最多阻塞 10 ms，因此会按 deadline 调用 `gemini_receiver_owner_poll()`，不使用 `portMAX_DELAY`。

## 修改文件

- `main/usb_out_owner.c/.h`：唯一 OUT USB Owner、预分配 transfer、状态机、generation、统计与 Debug 测试。
- `main/rumble_engine.c/.h`：改为纯逻辑状态、latest overwrite、forced STOP、rumble sequence 和 timer deadline；不含 USB API或handle。
- `main/usb_host_service.c/.h`：Owner 接入 OUT 生命周期、调试命令、60秒 OUT/heap统计。
- `main/app_main.c`、`main/Kconfig.projbuild`、`main/CMakeLists.txt`：独立且默认关闭的 USB Debug 构建入口。
- `tools/serial_command_monitor.py`：自动命令和串口日志。

BLE Owner、HID描述符、输入映射、震动报告字节格式和B1 IN逻辑未修改。

## OUT状态机与所有权

正常：`OUT_FREE -> OUT_SUBMITTING -> OUT_PENDING -> OUT_COMPLETED -> OUT_FREE`。

失败：`OUT_SUBMITTING -> OUT_ERROR`，20 ms有限退避后由Owner重试。

停止：`OUT_PENDING -> OUT_CANCELLING -> OUT_CANCELLED -> OUT_FREE`。pending/cancelling禁止释放；只有callback确认完成、取消或设备离开后才能释放。整个设备生命周期只alloc一次，热路径不alloc/free，最大in-flight固定为1。

`rumble_engine`只保存 `{left,right,duration,stop,source_generation,sequence}` 并通知Owner。所有`usb_host_transfer_alloc/submit/free`和endpoint API只在`usb_out_owner`中调用。

## STOP优先级

forced STOP是锁存状态。存在时普通非零更新只能更新latest，不能覆盖待发送STOP。STOP提交并完成前逻辑层不会向Owner交付非零命令；完成后才允许交付当前generation的最新命令。USB生命周期结束而无法发送时，清空板内状态并解除generation绑定，不再使用旧handle。

统计包含`stop_requested/stop_submitted/stop_completed`。启动前的安全STOP只增加requested但因尚无USB设备不会提交，这是预期行为。

## Timer sequence

使用单个常驻5 ms `esp_timer`。命令只在自旋锁内更新`current_sequence/timer_sequence/stop_deadline_us`，不启停timer，消除了旧调用与新timer启动交错的竞态。callback只检查当前deadline和sequence、设置forced STOP、通知Owner并立即返回；不访问USB handle/API、不等待、不分配。

## Generation

- `usb_generation`标识USB设备生命周期；OUT提交保存`submitted_generation`。
- callback同时核对transfer指针、submitted generation和当前状态；stale只计数。
- `rumble_sequence`只标识最新逻辑命令及timer归属。
- 旧USB generation结束后清空普通pending/forced状态；旧逻辑命令不会进入新OUT对象。

## 自动测试

最终板内日志：`logs/gemini_stage_b2_final_actual_auto_test.log`。

- 实际执行10102次逻辑命令：PASS。
- 10000状态流/latest overwrite：PASS，最大in-flight模型=1。
- pending期间1000更新：PASS，只保留latest。
- STOP与非零更新100次：PASS。
- 旧timer 100次：PASS。
- submit失败1/3/10（共14次）恢复：实机故障注入计数14，PASS。
- stale callback与duplicate guard各100次：PASS。
- cancel timeout 20次：安全模型PASS，确认不释放in-flight；为避免故意把真实接收器永久挂起，该项不在活设备上制造不可回收callback。
- recovery reentry 100次：PASS，duplicate recovery=0。
- 模型allocated/released/in-flight最终1/1/0：PASS。

实机故障日志`logs/gemini_stage_b2_faults.log`：submit=20、计划失败=14、完成=6、最大in-flight=1、防护注入=1、stale注入=1；USB约989.56Hz，无WDT。

## 实机最小验证

日志`logs/gemini_stage_b2_live_rumble.log`自动执行左、右、双侧、STOP、100次快速更新、3次submit失败和forced STOP恢复：

- commands=107，coalesced=105；
- submit=14，注入失败=3，completed=11；
- max in-flight=1，duplicate=0，stale=0；
- 随后真实USB重新枚举，旧OUT安全释放，新generation成功重新alloc并RUNNING。

串口证明报告已发送及完成；物理触感仍需用户一次性确认左/右/双侧。

## 性能、内存和构建

最终Debug 60秒：USB 994.50Hz，min/max=0.477/22.863ms，p95/p99=1/1ms；IN failures/duplicate/stale均0。OUT空闲无动态分配；heap free_8bit=222276，minimum=220112。

Android本轮只认证但未开启Input CCCD，因此BLE attempts=0不是性能结果。B1已验证冻结路径为124.96Hz；B2最终关闭前仍需Y700重新订阅后补一段真实60秒BLE数据。

### 重新验证补充

Y700重新连接并写入Input CCCD后，BLE进入RUNNING。连续统计得到：BLE attempts/success=7441/7441、failed=0、平均124.94Hz、min/max=4.265/27.391ms、p95/p99=8/9ms；USB平均961.79Hz、p95/p99=1/2ms。OUT保持max in-flight=1、无真实submit失败，heap free/minimum=221964/219600 bytes。日志为`logs/gemini_stage_b2_ble_retest_final_70s.log`。

左、右、双侧与STOP也已重新自动发送，日志为`logs/gemini_stage_b2_rumble_retest.log`；物理触感等待用户一次性确认。

### 强震动复测与卡死发现

一次复测未产生触感。诊断统计显示`OUT submit=12, complete=11, in_flight=1`长期不变，同时USB IN callback计数也停止，说明USB接收器链路整体无进展，并非命令未进入逻辑层。硬复位ESP32-S3重建USB Host后，以强度255、每段2秒重新执行左、右、双侧和STOP，用户确认已经感受到震动。日志为`logs/gemini_stage_b2_rumble_no_feel_diagnosis.log`与`logs/gemini_stage_b2_strong_rumble_after_recovery.log`。

该发现说明仅有OUT生命周期安全仍不足以处理“IN/OUT均无callback但没有DEV_GONE”的无进展故障；需要在后续恢复层/Health Monitor中以真实pending和Owner进展deadline触发协作式USB模块恢复或重启，不能释放仍在途transfer。

- Debug构建成功：BIN 868128 bytes左右（最终以artifact文件为准），故障注入开启。
- Release构建成功：BIN 847776 bytes左右，分区剩余19%，故障注入关闭且ELF无相关命令字符串。
