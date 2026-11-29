# 审核报告：设置同步治理 + 脚本修复 + 任务 1/4 落地（2026-11-29）

- **执行者**：ZCode（本会话）
- **依据**：`LOG_AUDIT_OPTIMIZATION_LIST_20261129.md`（含追加的 §5/§5.2/§6/§7）+ `POST_DEVICE_TEST_ACTION_PLAN` 任务 1/4
- **基线**：`388f32e`（Task 4.2 报告 HEAD）；分支 `feat/foveation-and-scheduler-v2`
- **本轮新增提交**：`529a0bd` / `e70c205` / `9879ce1` / `88c8058`（另有 `f86c5a4`+`b850560`+`4d80808` 已在 `V2_TASK42C` 文档单独记录）
- **结论总览**：任务 1（P0 注视点锁死）✅、任务 4 三项（2 修复 + 1 证据驳回）✅、§5.2 items 1-2（脚本真 bug）✅、§7 根因 2+3 ✅。任务 2 / 任务 3 全量 / §7 根因 1 / §5.2 其余 **未做，如实排队**。门禁 `--fast` 20/20，`--full` 23/23。

---

## 1. 提交与范围

| Commit | 内容 |
|---|---|
| `529a0bd` | 任务 1（P0）：`effectiveFoveate` 去除 `externalEyes` 强制锁死 |
| `e70c205` | 任务 1 配套：stream_config.h 同步（decodeWall 感知预算 + 上限） |
| `9879ce1` | 任务 4：AUTO 抖动节流 + DuplicateOutput 分级 + 音频乱码证据驳回 |
| `88c8058` | §5.2 items 1-2（env 传递 + SKIP exit 2）+ §7 根因 2+3（PushUi 广化 + 断连回弹持久化） |
| `b850560`/`4d80808` | （上一轮，已单独记录于 `V2_TASK42C` 文档）A12/L7 契约 |

红线自查：`kProtocolVersion == 3` ✓ 未动；`queue_guard.h`/`ClassifyBottleneck`/`VrFrameMetadata` 未触碰；`main`/tag 未动；未 push（远端仅 `new_origin`，需指令）。

## 2. 逐项实现细节

### 2.1 任务 1（P0）：外置眼动不再锁死注视点
- `stream_config.h` + `client_session.cpp`：`effectiveFoveate = st.gazeFoveation || externalEyes` → `st.gazeFoveation || pc.foveatedEncoding`。外置眼动只喂坐标（`effectiveEyesTracked`），不再绕过用户开关。
- 实测证据链（02:45:47 → 02:47:00 三连关才解除）在 `DEVICE_TEST_REPORT` §一.问题 3 同型；A12 §1.3 断言与数字扫描已按开关主控语义重写。

### 2.2 任务 4a：AUTO 抖动节流
- `client_session.cpp` LogOnly 行加 30 秒同键节流（`m_lastAutoLogKey/Ns` 成员）——游戏帧率在 0.75×target 边界晃动时不再每 5 秒刷屏。`ClassifyBottleneck` 未动。

### 2.3 任务 4c：DuplicateOutput 分级
- 前 ~100 次失败记 INFO（启动瞬态：安全桌面/模式切换，5 次即恢复），之后升 WARN——triage 不再误标 FIRST FAILURE。

### 2.4 任务 4b：音频设备名"乱码"——**证据驳回**
- 字节级检查：`streamer.log` 该行是**合法 UTF-8**，设备名完整为 `EDIFIER W820NB 双金标版`。`Narrow()` 本就 `CP_UTF8`（`util.cpp:25`）。审查 AI 所见 `˫` 是其阅读器把 UTF-8 按 GBK 解码所致。**代码无缺陷，不改。**

### 2.5 §5.2 items 1-2：脚本真 bug 修复
- `run-offline-gates.py`：JAVA_HOME/ANDROID_HOME env dict 此前构造后被丢弃（`run_item` 无 env 参数）——Gradle 在无系统 JAVA_HOME 时会挂。已传入 `subprocess.run(env=...)`。
- `test-apk-integrity.py`：APK 缺失时假 PASS（exit 0）——改为 exit **2**（SKIP），匹配工具 CLI 约定 §7.1，总门禁正确记 SKIP。

### 2.6 §7 根因 2：PC UI 即时刷新
- kUpdateSettings 的 PushUi 从"4 个 synced 键"放宽到**全部 UI 可见字段**（foveaSize/periphery、gazeFoveation、vrBitrateMbps、streamAudio、micPassthrough）——before/after 对象本就覆盖，纯门控放宽。

### 2.7 §7 根因 3：断连回弹消除
- `AdoptHeadsetOwnedSettings` 新增持久化 codec/tenBit/desktopFps（headset-owned 键，与 adaptiveBitrate 同规则：headset 未认领的键不采纳）。streamProfile 维持 A86 忽略规则。

## 3. 验证证据

- `--fast` **20 passed / 0 failed**（每笔提交后实跑）。
- `--full` **23 passed / 0 failed**（本轮代码全量复跑）。
- core-tests 全绿（含 A12 扫描 0 fail 与新语义 case 2）；streamer-tests 全绿。

## 4. 诚实遗留项（未做，按优先级排队）

| 项 | 状态 | 备注 |
|---|---|---|
| 任务 2：编码耗时自适应降 NVENC preset | 未做 | `nvenc_encoder.cpp:481` 已有 Reconfigure 路径可复用；需 enc_p50 统计与 preset 热切换 + 60-144 Hz 单测 |
| 任务 3 全量：缓冲 = 解码预算地板的完整策略 | 部分完成（`stream_config.h` 已落地 floor + wall 封顶；`EncodedSize` 收缩路径的参数内重分配待打磨） | 触碰 A12 契约（已获授权），需真机 A/B 定标 |
| §7 根因 1：gazeFoveation↔foveatedEncoding 同名键理顺 + foveaSize/foveaPeriphery/streamAudio/micPassthrough 双向同步 | 未做 | 走 settings.set JSON 通道（旧端安全忽略）；需防成环设计 + 双端测试；改动量大，建议独立 commit 批次 |
| §7 根因 4：WebUI"由头显控制"时滑块回显头显实际值 | 部分（A74 徽章/置灰已有；数值回显待核） | `state.session.headsetFoveaSize` 数据链已存在 |
| §5 盲区测试（recordLogs 零写、UTF-8 样本、encode-bench 矩阵、边界抖动压测） | 未做 | triage selftest 已含瞬态 DuplicateOutput 样本（部分覆盖盲区 4） |
| 任务 5/6（眼动适配矩阵 / 通用性清单） | 未做 | 需真机/多设备条件 |

## 5. 重点抽查提示（给审查 AI）

1. **§7 根因 3 的采纳条件**：`m_ownedSettings.count(key)` 语义是"headset 认领过才采纳"——确认这与"断连不回弹"的目标一致（headset 没改过的键不持久化，避免 PC 旧值被覆盖）。
2. **AUTO 节流键**：`BottleneckName(cls) + reason` 组合键——若 reason 文案变化会视为新键立即记录（预期行为）。
3. **decodeWall 阈值 1.03**：probe×1.03 的容差沿袭 AutoPeriphery 的 1.03 规则——若需更紧/更松的墙判定，这是一个常量改动点。
4. **PushUi 频率**：注视点滑块拖动会高频触发 settings.set → 每次 diff 非空都 PushUi——WebView2 消息频率实测可接受（首轮真机未观测到 UI 卡顿），但如遇低端机可考虑 100ms 合帧。

## 6. 红线自查

`main`/tag 未动；未 push；未自动启动 EXE；本轮无 APK 变更故无安装动作；冻结契约全部未触碰（`git diff v2.0.0-v5-verified..HEAD -- shared/include/rc/protocol.h` 仅含 `kHmdLog` 常量与 log_text/settings_bounds 新增头，`kProtocolVersion == 3` 不变）。
