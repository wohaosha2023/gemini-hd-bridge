# 游戏连续性与故障恢复审计

日期：2026-09-22。范围：当前包内 C 源码、release 配置、历史测试记录，以及公开项目和 ESP-IDF 5.5.1 官方资料。此次未修改固件、未重新烧录、未实施故障注入。以下为静态路径结论，不代表已经在本板复现。此前烧录成功只证明映像写入和启动成功；包内缺少可复现构建产物，未证明每条源码路径与预编译 bin 一一对应。

## 结论

当前实现有局部恢复、最新状态合并、绑定保留和独立任务监督等合理基础，但存在可导致持续无输入、旧按键保持以及无效重复恢复的逻辑缺陷。不能认定已经满足最快自动恢复。应先补全恢复闭环，再调小时间参数。

## 已确认的源码缺陷

1. **P1：Neutral 没有真正进入发送流程。** `input_mapper.c` 的 `input_mapper_publish_neutral()` 调用 `ble_gamepad_cache_neutral()`；后者在 `ble_gamepad.c:1401` 只把最新输入标成无效并设置缓存标志。发送循环在 1208 行读取的是 owner 私有 `neutral_required`；全文件没有读取 `s_neutral_cached` 的路径。正常已连接且此前已完成首帧时，调用发布 Neutral 不会自动发出松键报告。应以 owner 消费的可靠序号或事件提交 Neutral，并防止并发 mapper 的旧快照覆盖。

2. **P1：USB 拔出仍可能重复发送旧输入。** `usb_host_service.c:299` 的 DEV_GONE 路径只停止 USB owners，没有清输入/发布 Neutral。health 检查要求 RUNNING 或 recovering，普通拔出两者皆不满足；BLE keepalive 可继续发最后的按键或方向。应在设备丢失时立即废弃该设备代次的输入并请求真实松键，同时更新 bridge health 的 USB readiness。

3. **P1：BLE 永久拥塞没有有界升级。** `ble_gamepad.c:1186` 禁止 congested 状态发送；120ms 后清除 congestion 计时，再调用 712 行的 begin_recovery。该函数保留 congested，既不进入 recovering，也没有累计无进展截止时间。若底层永不送达 uncongest，后续只能反复执行本地修复；`app_main.c` 特意将 tx_stale 排除在重启条件外。应保留真实流控，允许短暂原连接恢复，但累计无进展达到上限后受控断开/重建 BLE，绝不能无限假连接。

4. **P1：Full Rebuild 验证代次提前记录。** `usb_host_service.c:845` 在重新注册 client 后记录当前 generation；收到 NEW_DEV 后 `owner_new_device():243` 又递增 generation。702 行要求输入 generation 与之前记录值相同，所以重新枚举的正常报告无法使验证成功，2 秒后再次重建。应在新设备打开并建立 IN 生命周期后记录验证 generation 和计数基线。

5. **P1：停止传输等待没有业务截止时间。** IN/OUT 在 CANCELLING 状态等待完成回调，`usb_host_service.c:646` 必须等待三个 owner 均 stopped 才继续。若取消回调不返回，owner 仍可循环刷新心跳，任务看门狗不等于恢复进度看门狗。Full Rebuild 的 2 秒参数只在 host 重装且 client 注册后启动，不覆盖停止、注销、ALL_FREE 等阶段。应为整个恢复事务和每阶段设置有界 deadline；在途内存不可强行释放，确实无法安全回收时才整机复位。

6. **P2：一秒冷却屏蔽新的 USB 停滞。** 712 行成功后设置 1 秒冷却，457 行把新停滞检测也拦住。冷却期间再次故障时 recovering=false，25ms Neutral 检查也不执行。应仅限制昂贵的重复重建，失效检测和松键必须持续生效。

7. **P2：从未收到首个有效报告和持续提交失败的覆盖不足。** health 仅在 RUNNING 且 valid_reports 非零时触发输入停滞恢复。初次 PENDING 永远不完成时没有首帧截止时间；提交持续失败时转为 RETRYING，恢复判定又排除该状态。需要首帧 deadline、连续提交失败/重试时长预算。

## 需实机证明的边界

- 20 字节报告持续到达，只证明接收器 USB 输出仍活跃，不证明手柄无线链路有效。现有资料没有经过开机、关机、重连对照证实的无线在线字段。不能用“摇杆值不变”判故障，否则正常长按会误触发。
- 本地 GATT 提交完成不代表 Android 游戏实际消费了输入。恢复测量终点必须加入 Android 按键/轴事件观测。
- 快速恢复 10ms 检测、20ms 验证和 25ms Neutral 都是配置阈值，不是端到端实测保证。100Hz tick 下的 5ms retry 会换算为一个 10ms tick，实际等待还取决于 tick 相位与调度。
- 当前无接收器 VBUS 断电控制。接收器本体若只能断电恢复，软件 USB 重建和 S3 重启不保证能修复。
- 短暂停顿优先保留 BLE；真正射频断链、Android 关蓝牙和复位无法保证游戏无断连提示。500ms supervision 是请求值，不是完整重连耗时保证。

## 公开项目与官方依据

- [kaminoer/ESP32-Gamepad](https://github.com/kaminoer/ESP32-Gamepad)：ESP32-S3 USB 键鼠转 BLE Xbox 风格手柄，方向相近；输入协议与本项目不同，不能直接替换固件。
- [WikDra/esp32-hid-gamepad-bridge](https://github.com/WikDra/esp32-hid-gamepad-bridge)：键鼠转手柄，包含 BLE 和双 S3 USB 路径；不同链路的性能数字不能作为本项目恢复保证。
- [ESP32KeyBridge](https://github.com/tanakamasayuki/ESP32KeyBridge)：输入源断开释放该源按键，平台适配分离，区分主机单元测试和硬件测试；可参考输入失效语义。
- [ESP32-BLE-Gamepad](https://github.com/lemmingDev/ESP32-BLE-Gamepad)：BLE 手柄基础库；其[连接后无输入问题记录](https://github.com/lemmingDev/ESP32-BLE-Gamepad/issues/251)说明应区分连接与输入可用，不能据此断言当前版本普遍有该问题。
- [finger563/esp-usb-ble-hid](https://github.com/finger563/esp-usb-ble-hid)：BLE 手柄输入转 USB 输出，方向相反，仅作架构参照。
- [ESP-IDF 5.5.1 USB Host](https://docs.espressif.com/projects/esp-idf/en/v5.5.1/esp32s3/api-reference/peripherals/usb_host.html)：回调由 client 事件处理驱动，不应阻塞；卸载须先关闭设备、注销 client、释放设备；device_free_all 返回 ESP_OK 表示设备已经全部释放。当前代码忽略该返回值而只等 ALL_FREE，是另一处需补齐的边界。

此次检索覆盖多组中英文相关关键词与公开仓库，不声称穷尽整个互联网，也未发现可证明在 Gemini 接收器与当前 Android 组合上零中断的替代固件。

## 修复和验收顺序

1. 修复真正松键、USB 拔出、代次校验；添加首次输入和恢复事务 deadline。
2. BLE 原连接修复保留，但增加累计无进展上限；升级时仅处理故障侧，USB 局部故障不主动重启 BLE。
3. 将恢复验证建立在当前代次有效输入和实际 BLE 进展上；恢复成功立刻发送最新状态，不播放历史积压。
4. 调试固件覆盖：按住方向时拔接收器、快速连续二次停滞、首帧不返回、永久提交失败、丢取消回调、强制 Full Rebuild、短/永久拥塞、手机蓝牙关闭再开启、手柄关机再开机。包括不会自行解除的故障，不能只测试“注入后自动解除”的情形。
5. 记录故障发生、检测、Neutral 到达 Android、首个新输入到达 Android 的时间，统计 P50/P95/P99/最大值及误恢复次数，结合真实游戏弹窗/暂停观察。连续游戏和长按测试排除误检。
6. 可将局部短故障恢复 P95 小于 50ms 设为待验证目标，而非承诺；USB 完整枚举、BLE 实际重连分别报告，不合并成“10ms 恢复”。最终 release 关闭故障注入，并记录源码版本、工具链、bin 哈希及同版本验收证据。
