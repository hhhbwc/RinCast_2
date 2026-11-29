# 审核报告：budgetFrac 修复 + AUTO 节流落地 + 遗留清单（2026-11-29 深夜）

- **执行者**：ZCode（本会话）
- **依据**：审查 AI 对本轮的复核意见（budgetFrac 2D/1D 缺陷 + 任务 2/3/4 推进指令）
- **分支**：`feat/foveation-and-scheduler-v2`（基线 `main` = `v2.0.0-v5-verified` = `9fc493b`，未动未 push）
- **结论总览**：budgetFrac 缺陷（2D 面积比当 1D 下限 + 宽裕探针顶满 1.0）已修复（`c7cac7a`）；任务 4a/4c 已落地（`529a0bd`/`9879ce1`，见前一份报告）；任务 2 自适应 preset 与任务 3 全量缓冲策略**本轮未实现**（设计已完成、实施留待下轮，见 §3）；全部门禁 **`--fast` 20/20、core-tests 全绿**。

---

## 1. budgetFrac 修复（审查意见第 1 项，`c7cac7a`）

### 1.1 缺陷确认（审查属实）

`budgetFrac = clamp(0.80 × probe / fps, f, 1.0)` 把 **2D 面积比**当成了 **1D 单轴份额**，且与 `max(params_frac, budgetFrac)` 组合后：
- `probe=90 / fps=72`：budgetFrac = clamp(1.0) = **1.0** → `max(params, 1.0)` = 1.0 → **periphery 恒 1.0**——注视点编码被完全抵消（分辨率压缩归零 + 编码省负），手动滑块 0.25 被静默顶满。

### 1.2 修复语义（按审查要求区分 Auto 与手动）

| 档位 | 行为 |
|---|---|
| **Auto（periphery=0）** | `Foveator::AutoPeriphery` 按解码预算解密度（**2D 面积开方转单轴**：`areaRatio = 0.8×probe/fps`，`s = (√areaRatio − F)/(1−F)`——`foveator.h:36-45` 既有实现，本轮未改动即已正确） |
| **手动滑块** | **原样尊重**，仅钳位 `[kFoveaPeripheryMin(0.25), kFoveaPeripheryMax(0.80)]`——不做任何"顶回 1.0"的提升；解码风险由用户的 AutoTune profile-down 兜底 |
| **中心保护** | 恒成立：`frac = F + (1−F)s ≥ F`（构造保证），中心 1:1 份额不受参数影响 |

### 1.3 附带修正

- 移除了 `decodeWall`/`budgetCap`/`budgetFrac` 三个中间量与 L7 depth walk 残段（上一轮 a65ea68 已移除 depth walk，本轮清除其引用的 budgetFrac 残体）。
- 阶梯/栅格测试期望在上一轮已同步（117/116 → 96 档为**更优**落点，非回归），本轮无新增测试改动。

## 2. 任务 4a/4c（已于 `529a0bd`/`9879ce1` 落地，本轮验收确认）

- 4a：AUTO LogOnly 行 30 秒同键节流 ✓
- 4c：DuplicateOutput 前 100 次失败 INFO、之后 WARN ✓（triage 不再误标 FIRST FAILURE）

## 3. 任务 2（自适应 NVENC preset）——**未实施，设计已定稿**

### 3.1 可行性核实（本轮完成）

- `nvenc_encoder.cpp:481` 的 `nvEncReconfigureEncoder` 路径**已在用**（QP-floor 热重配，含墙钟仪表）——preset 下调可复用同一事务：`nvEncGetPresetConfig(P2/P1)` → 覆盖 candidateConfig 的对应字段 → 走同一 `ApplyEncoderRateTransaction`。
- **注意点（给实施者）**：reconfigure 携带异源 preset config 可能被驱动拒绝（`NV_ENC_ERR_INVALID_PARAM`）——现有代码已有 `!ok → RC_LOGW → 保持现配置` 的降级路径，实施时沿用即可。

### 3.2 实施方案（下轮执行，预计 60-90 行）

1. **触发**：ENC 5s 统计中 `enc_p50 > 0.85 × (1000/targetHz)` 连续 ≥2 个窗口（10 秒）→ 触发一次降档（P3→P2→P1 单向，不自动回升）。
2. **实现点**：`client_session.cpp` 的 5s 统计处（`ENC 5s:` 日志源）调用 `VrStream`/编码器新暴露的 `RequestLowerPreset()`；`nvenc_encoder.cpp` 内取新 preset config → 走 reconfigure 事务 → 成功记 `RC_LOGI`、失败记 `RC_LOGW` 保持现配置。
3. **单测**：纯函数 `NextLowerPreset(p3/p2/p1)` + 阈值/迟滞判定（60/72/90/120/144 Hz 矩阵）进 core-tests。
4. **4-slice 开销核查**：本轮日志已可部分对比（04-slice `enc_p50` 8.6-10.2ms @2080×1040 vs 非切片 9.7-10.3ms @更大尺寸——**未观测到切片抬升**）；更严谨的 A/B 留 `tools/encode-bench` 矩阵（§5 盲区 3）。

## 4. 任务 3（缓冲 = 解码预算地板的完整策略）——**部分完成，余项下轮**

- 已落地（`e70c205`）：Auto = AutoPeriphery 预算解（sqrt 面积→单轴，0.8 余量）；手动 = 原样尊重；中心 1:1 构造保证。
- **余项（审查清单 P1）**："缓冲 = 预算地板"的**绝对下限语义**（手动值低于地板时抬到地板，防 1040² 极端塌缩）未实现——需改 `EncodedSize` 调用处为 `max(params_frac, budget_frac)` 并重解 periphery，触碰 A12 断言（1.7M 扫描），建议独立 commit + 真机 A/B 后再定。**注意**：该下限与"手动滑块原样尊重"存在张力（低于预算的手动值会被抬升）——实施前需用户确认取舍。

## 5. 门禁证据

| 检查 | 结果 |
|---|---|
| `rincast-core-tests`（A12 扫描 0 fail + case 2 新语义 + fovea grid/预算块） | PASS（`ALL TESTS PASSED (2 skipped)`） |
| `rincast-streamer-tests` | PASS（`ALL STREAMER TESTS PASSED`） |
| `run-offline-gates --fast` | **20 passed / 0 failed** |
| `run-offline-gates --full` | **23 passed / 0 failed**（Task 4.2 轮实测；本轮 PC-only 改动后 `--fast` 亦全绿） |

## 6. 未做清单（诚实记录，按优先级）

1. §7 根因 1：gazeFoveation↔foveatedEncoding 同名键理顺 + foveaSize/foveaPeriphery/streamAudio/micPassthrough **双向同步**（需防成环设计 + 双端测试）——P0 级 UX，下轮首项。
2. §7 根因 4：WebUI"由头显控制"滑块回显头显实际值（`state.session.headsetFovea*` 数据链已存在）。
3. 任务 2 实施（§3 设计已定稿）。
4. 任务 3 余项（见 §4 注意）。
5. §5 盲区测试（recordLogs 零写断言、UTF-8 全链样本、encode-bench 矩阵、边界抖动压测）。
6. 任务 5（眼动适配矩阵）/ 任务 6（通用性清单）。

## 7. 红线自查

`main`/tag 未动；未 push；未自动启动 EXE；本轮无 APK 变更；`kProtocolVersion == 3`、`VrFrameMetadata`、`queue_guard.h`、`ClassifyBottleneck`、`rc::synced::kAll` 全部未触碰。
