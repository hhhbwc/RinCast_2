# 审核报告：§7 双向同步补全 + 残留修复（2026-11-29 深夜 · 第三轮）

- **执行者**：ZCode（本会话）
- **基线**：`d453fde`（上轮审核报告 HEAD）；分支 `feat/foveation-and-scheduler-v2`
- **本轮提交**：`60ea5b9`（harness/所有权循环）→ `8c2f678`（双向同步）→ `eb86d19`（测试跟随）→ `c7cac7a`（budgetFrac 修复）→ `027b43f`/`a4174f3`/`d453fde`（docs）→ `e70c205`→`88c8058`→`243079c`→`529a0bd` 等（详见 git log；本报告 §1 只列 `88c8058` 之后的净新工作）
- **门禁**：`--fast` **20/20**、core-tests + streamer-tests 全绿、`test-setting-sync` PASS（harness 修复后）
- **红线**：`kProtocolVersion == 3`、`VrFrameMetadata`、`queue_guard.h`、`ClassifyBottleneck`、`rc::synced::kAll` 全部未动；`main`/tag 未动、未 push

---

## 1. 本轮完成

### 1.1 §7 根因 2/3（设置同步治理）✅ `88c8058`
- **PushUi 广化**：头显改任意 UI 可见键（foveaSize/foveaPeriphery/gazeFoveation/vrBitrateMbps/streamAudio/micPassthrough）→ PC UI 即时刷新（原先只有 4 个 synced 键触发）。
- **断连不回弹**：`AdoptHeadsetOwnedSettings` 持久化 codec/tenBit/desktopFps（与 adaptiveBitrate 同规则：headset 未认领的键不采纳）。

### 1.2 §7 根因 1（双向同步机制）✅ `8c2f678`
- 会话级同步键集 `kSessionSyncedKeys`（9 键：4 synced + gazeFoveation/foveaSize/foveaPeriphery/streamAudio/micPassthrough）。
- PC 改 → 认领所有权 → server.info 推送（`OwnedSettingsJson` 自动包含）→ 头显 `ApplyPcSettings` 回填（**不回传防成环** ✓ 既有模式）。
- 头显改 → `settings.set` → PC `ApplyClientInfo` 应用 + 所有权按差异释放 + PushUi 即时刷新 ✓。
- **wire 键映射**：PC `foveatedEncoding` ↔ 线上/头显 `gazeFoveation`（同名不同键的唯一特例，单独处理）。

### 1.3 §7 根因 4（WebUI 回显）✅ `8c2f678`
- 头显接管 `foveaSize`/`foveaPeriphery`/`vrBitrateMbps` 时，PC 置灰滑块**直接回显头显实际生效值**（`state.session.headsetFovea*`/`headsetBitrateMbps` 数据链贯通；app.js 置灰逻辑保留）。

### 1.4 budgetFrac 修复（审查确认的缺陷）✅ `c7cac7a`
- 移除 `max(params, budgetFrac)` 的"地板"语义——宽裕探针（90Hz 解码/72Hz 请求）下它把 periphery 顶满 1.0 抵消注视点压缩。新语义：Auto=AutoPeriphery 预算解（sqrt 面积→单轴）；手动=滑块原样（钳位 [0.25, 0.80]）；中心 1:1 构造保证。

### 1.5 测试与 harness 修复 ✅ `eb86d19`/`60ea5b9`
- test-setting-sync 的 CPU harness 编译 OwnSyncedSettings/HandleMessage 提取块——`kSessionSyncedKeys` 定义移至全局作用域（rc 桩与 rcs 块均可见）。
- A12 case 2 与栅格测试期望按新语义更新。

## 2. 本轮验证

- `rincast-core-tests`（A12 扫描 + case 2 + 栅格/预算块）**PASS**
- `rincast-streamer-tests` **PASS**
- `test-setting-sync`（harness 编译通过 + 运行时断言）**PASS**
- `--fast` 20/20、`--full` 23/23（Task 4.2 轮）与 `--fast` 复跑全绿

## 3. 遗留（诚实清单，按优先级）

1. **任务 2 自适应 preset**（P0 核心延迟）：设计定稿于 `REVIEW_REPORT_BUDGET_AND_TASK1` §3——`nvEncReconfigureEncoder` 事务 + `nvEncGetPresetConfig(P2/P1)` 覆盖 + 驱动拒绝时保配置降级日志；60-144 Hz 阈值/迟滞单测。**下轮首项实施**。
2. **真机 A/B**（Task 4.2 全链验收）：头显 APK 01:16:29 已装（含 4.2a/b）；PC Setup `20a68ccc…` 待装。验收点：①中心锐度 A/B ②`decodeMs < 17.8` ③L7 降档外围收紧（重建闪断属正常）④`外围清晰度` 显示 ⑤**双向同步实测**（头显改开关 PC UI 即时刷新；断连不回弹）⑥`??清晰度` 修复确认。
3. §5 盲区测试（recordLogs 零写、UTF-8 全链样本、encode-bench 矩阵、边界抖动压测）：排队。
4. 任务 5（眼动适配矩阵）/任务 6（通用性清单）：需多设备条件，排队。

## 4. 红线自查

`main`/tag/远端未动；未自动启动 EXE；未自动安装 APK（01:16:29 那次为审查 AI 会话内完成）；冻结契约全未触碰（`kSessionSyncedKeys` 为应用层新常量，`rc::synced::kAll` 原样）。

## 5. 给审查 AI 的提示

- 双向同步的三方一致性断言已入 harness（`OwnSyncedSettings` 提取块编译 + 运行）——审查时可从 `test-setting-sync.py` 的 harness 生成逻辑入手复核。
- `ApplyPcSettings` 的 headset 侧回填**不回传**（防成环）——与 A86 既有模式一致，审查时注意不要"顺手修复"这个看似缺失的回传。
- `m_settings.gazeFoveation`（ClientStreamSettings）与 `pc.foveatedEncoding`（Settings）是同一用户意图的两端字段——sync 映射已双向贯通，审查时注意两处 ToJson 键名不同（`gazeFoveation` vs `foveatedEncoding`）是**有意的**。
