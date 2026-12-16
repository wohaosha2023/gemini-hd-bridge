# Stage B4 — USB 无进展检测与统一恢复

## 当前验收状态

USB 侧实现、真实注入、一次自然无进展自动恢复、30 分钟压力窗口、Debug/Release 构建均已完成。Y700 在压力窗口的软件重启后没有重新开启 Input CCCD，因此 BLE 有效连续数据约 6 分钟而不是完整 30 分钟；BLE 30 分钟长压仍待补测，不能据此正式关闭 B4。

## 修改文件

- `main/usb_host_service.c/.h`：进展快照、Health Monitor、SUSPECT/CONFIRMED、统一恢复、RTC 记录、重启循环保护及故障注入。
- `main/input_mapper.c/.h`：恢复开始时发布一次中性输入。
- `main/rate_stats.h`：增加 >8/16/32/64/128/250/500/1000 ms 精确累计。
- Debug/Release 产物位于 `artifacts/gemini_hd_bridge_stage_b4_*`。

## 分类和阈值

Owner 维护 owner loop、client event、IN callback、valid report、IN submit、OUT callback/submit、Control callback 和状态变化时间。Health Monitor 每 50 ms 只读取 critical-section 保护的快照并提交请求，不操作 USB API。

分类包括 IN 无进展、OUT 无进展、IN/OUT 整体无进展、Owner stall、valid-report stall、DEV_GONE 缺失、Control stuck 和 L3 timeout。IN 监测必须满足 RUNNING、device 存在、interface claimed、IN PENDING、非 stop/recovery，并且当前 generation 已经收到至少一个有效报告。最后一项避免“接收器在线但手柄尚未开机”被误判。

阈值为 250 ms 进入 SUSPECT，再经过至少 250 ms 且 callback count、generation、DEV_GONE 条件均未变化才 CONFIRMED。30 分钟窗口正常稳定段最大间隔约 57.276 ms；此前正常离群为 122.504 ms，均显著低于 250 ms。

## 状态转换和恢复层级

`RUNNING -> SUSPECT -> (progress -> RUNNING | 250ms grace -> CONFIRMED)`。

- L1：submit/transfer 错误沿用 B1/B2/B3 有限退避，不改 generation。
- L2：只有 callback 已明确结束时才允许对应 Owner 安全释放/重建。
- L3：仅当所有对象都已 callback 确认退出时允许协作关闭和重新枚举。
- L4：任一 IN/OUT/Control 仍在途、callback 不返回、Owner 无响应或 L3 timeout，保存 RTC 摘要、清零震动逻辑，不 free 可疑对象，执行 `esp_restart()`。

第一个恢复原因被锁存，后续原因只合并到 reason bits；同一 generation 只进入一次恢复，restart 只执行一次。恢复开始发布一次中性输入并调用 forced STOP/板内震动清零。旧 generation 事件不能操作新对象。

## RTC 与循环保护

RTC 记录 magic/version、reason、USB state/generation、IN/OUT/Control state、callback 计数、各进展 age 和连续恢复次数。启动时打印一次摘要并标记 consumed。连续三次 USB 故障重启进入临时 `USB_DISABLED`，BLE 继续工作；`usb recovery clear` 清除计数并重启。稳定运行 10 分钟自动清零连续计数，不写 Flash。

## 自动与真实测试

`test usb_recovery` 的状态机模型测试通过：submit 1/3/10、IN/OUT/all no-progress、Owner stall、valid stall、DEV_GONE missing、reentry、stale generation、L3 timeout、中性化、震动清零和资源生命周期。模型测试没有被描述成真实 callback 恢复。

真实观测注入日志：

- IN：约 270 ms SUSPECT，再 250 ms CONFIRMED，L4 重启并自动重新枚举。
- OUT：观测 OUT 无进展触发单次 L4；实际 OUT transfer 已完成，因此日志中 `out_in_flight=0`，属于故障注入路径而非真实卡死 callback。
- IN/OUT：观测联合无进展触发单次安全重启。
- startup idle：接收器已枚举但 `valid_reports=0` 时连续 75 秒 recovery/restart 均为 0。

## 30 分钟压力结果

墙钟窗口约 30.9 分钟。第 534.462 秒自然出现目标故障：IN 保持 PENDING、无 DEV_GONE、Owner loop 仍更新；第 534.712 秒 CONFIRMED，age=547 ms，仅一次 L4。重启后自动重新枚举，USB 又连续稳定约 22 分钟，不再需要硬复位。

恢复后末次统计：USB reports=1,306,778，平均 990.52 Hz，min=0.184 ms，max=57.276 ms，p95/p99=1 ms；间隔 >8/16/32/64/128/250/500/1000 ms 为 22/21/21/0/0/0/0/0。heap free/minimum 稳定为 214,768/212,836，无持续下降，无 Task WDT，critical_event_lost=0。

重启前 BLE 已开启 CCCD：37,248/37,248 Notify 成功，平均 124.47 Hz，p95=9 ms、p99=10 ms。软件重启后 Y700 未重新订阅 CCCD，所以后续 BLE attempts=0；完整 BLE 30 分钟压力尚未完成。

## 构建

- Debug：881,664 bytes，SHA-256 `9BB459B5EA4D64CCE478F6CFDD62FE91E99312623918AA20BA5AEA0C2F72A664`。
- Release：857,088 bytes，SHA-256 `E8BE79DF58852E7B7CB6DDCDE5F8FD2B41F69148D9B02A6CF2EDA83A7F870FFA`。
- Release 关闭 `CONFIG_GEMINI_USB_FAULT_INJECTION`，不包含 fault/test 命令分支。

## 日志

- `logs/gemini_stage_b4_auto_test.log`
- `logs/gemini_stage_b4_in_no_progress_real_v2.log`
- `logs/gemini_stage_b4_out_no_progress_real.log`
- `logs/gemini_stage_b4_all_no_progress_real.log`
- `logs/gemini_stage_b4_stress_30min.log`
- `logs/gemini_stage_b4_final_smoke_no_controller.log`
