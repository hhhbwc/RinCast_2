# A12/L7 审查修复与构建交付记录（2026-11-29 · 供 AI 审核）

- **执行者**：ZCode（本会话）
- **审核输入**：审查 AI 对 `V2_TASK42C_A12_L7_IMPLEMENTATION_20261129.md` 的 3 项意见（0.50f 死区 / foveaPeripheryRequested 零引用 / §6 "无 rebuild" 笔误）
- **仓库**：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`
- **分支**：`feat/foveation-and-scheduler-v2`（`main` = tag `v2.0.0-v5-verified` = `9fc493b`，均未动、未 push）
- **本轮提交**：`a65ea68`（三项修复）+ `be1ecc1` / `（仓库根记录同步）`（文档）
- **结果总览**：3 项意见全数采纳并修复；`--full` **23 passed / 0 failed**；PC Setup 已按含 A12/L7 + 修复的最终代码重新打包交付

---

## 1. 审查意见核实与修复（`a65ea68`）

### 1.1 修 1：periphery 上限 0.50f 死区（真实功能回归，已修复）

- **核实**：`stream_config.h:158` 确为 `std::clamp(periphery, kFoveaPeripheryMin, 0.50f)`；且 `min(req, autoPeriphery)` 中的 `autoPeriphery` 上限同为 0.50——两层叠加，手动 55%–80% 全死区，确认属实。
- **修复**：
  - 钳位上界改 `rc::bounds::kFoveaPeripheryMax`（0.80）；
  - 预算封顶改为 **decodeWall 感知**：仅当 `maxFpsAtMaxRes != 0 && fps > maxFpsAtMaxRes × 1.03`（设备真有解码墙）时才用预算解封顶；无墙/预算富余时尊重手动值至 0.80。
- **修复后语义**：无墙设备手动 0.65 → 生效 0.65 ✓；有墙设备手动 0.65 → 预算解 0.268 封顶 ✓；手动 0.30 低于预算 0.268 → 保留 0.30（用户自愿更糊）✓。

### 1.2 修 2：`foveaPeripheryRequested` 字段 + 日志接线（已修复）

- `VrStreamConfig` 新增 `foveaPeripheryRequested`（预算封顶前的请求值）。
- `StartVr` 日志改打生效值 + 请求值双数字：`periphery %.2f, requested %.2f`——`cfg.foveaPeriphery` 不再是"只有测试读"的死字段，日志可直接看出预算裁掉了多少。
- **顺带发现并清理**：`client_session.cpp:1635` 存在旧门控的**镜像日志块**（`effectiveFoveate && encodeScale >= 1.0` 条件 + 反推密度）——新语义下 L7 降档时该块被静默跳过，注视点诊断日志丢失。已按新语义重写为无条件块（foveation on → scale 钉死 1.0，该块恒执行），旧反推计算删除。

### 1.3 修 3：文档 §6 "无 rebuild" 笔误（已更正）

- `V2_TASK42C_A12_L7_IMPLEMENTATION_20261129.md` §6 条目 ② 原写"L7 触发降档时不再闪断（无 rebuild）"——**不成立**：改外围尺寸改变编码帧宽高，NVENC 仍需重建编码器与流（短暂闪断属正常）。"无重建无闪断"是任务 4.3 的 AutoTune 切档热更新（`NvEncReconfigureEncoder`），不在本轮。真机验收时勿把 L7 降档的正常重建误判为 bug。

## 2. 过程中发现并修复的额外问题

- **`client_session.cpp:1635` 旧门控镜像块**：新契约下 L7 降档时该日志块被静默跳过（注视点诊断日志在最需要的时候丢失）。已重写为无条件 foveated 日志 + requested 值，并保留"foveation paused"行作为防回归 tripwire。
- **Setup 重打包失败一次**：日志重定向目录 `build/gate-out-20261129/` 不存在导致 powershell 未执行——`mkdir -p` 后重跑成功。无代码影响。

## 3. 验证证据

| 检查 | 结果 |
|---|---|
| `rincast-core-tests`（A12 扫描 + case 2 新语义 + fovea grid/decode budget 块含预算封顶手动断言） | **PASS**（`ALL TESTS PASSED (2 skipped)`） |
| `rincast-streamer-tests`（D3D11 1px fovea grid 等） | **PASS**（`ALL STREAMER TESTS PASSED`） |
| `run-offline-gates --fast` | **20 passed / 0 failed** |
| `run-offline-gates --full` | **23 passed / 0 failed**（17/17 GL 像素证明、Android 构建、APK 完整性） |

## 4. 构建交付

| 产物 | 状态 |
|---|---|
| PC `dist\RinCast-2.0.0-Setup.exe`（3,566,249 B，SHA-256 `4568e97df1a9bfdce26a6f1fe3d19add16e67f809a9a30452c6725d25c3d20f9`，与 `dist/SHA256SUMS.txt` 一致） | ✅ **最新交付版**（含 A12/L7 + 全部审查修复）。**此前交付的 `644d5888…`（我的首版）与 `14388077…`（Task 4.2 版）均已过时，请安装此版** |
| 头显 APK（01:16:29 无线安装，含 Task 4.2 + 字库修复） | ✅ 本轮 PC-only 改动无需重装 |
| 构建日志 | `build/gate-out-20261129/build-setup-a12l7.log` |

## 5. 真机 A/B 验收清单（装好新 Setup 后执行）

1. **中心锐度**：开注视点 → 注视处文字/线条 vs 关闭注视点对比（亚像素对齐 + 1:1 中心的治本验证）
2. **外围自适应**：`periphery = Auto(0)` + 72Hz 重载 → `streamer.log` 确认 `periphery ≈ 0.27` 生效、`decodeMs < 17.8`
3. **手动滑块全区间**：拖 55%–80% 各档确认生效（死区修复验证）、日志中 `requested` 与生效值对比
4. **L7 降档**：重载触发降档时外围收紧、中心 1:1 保持——**短暂重建闪断属正常**（改帧尺寸必须重建），勿误判
5. **`??清晰度` → `外围清晰度`**：头显 UI 字库修复确认（APK 未变，上一轮已装）
6. 测完跑 `python tools/triage.py "%LOCALAPPDATA%\RinCast\logs"`——输出应带 `[VR]`/`[Desktop]` 标注

## 6. 红线遵守

`main`/tag 未动、未 push（`new_origin` 需明确指令）；未自动启动 EXE、未自动装 APK（本轮 PC-only 无需装）；冻结契约全未触碰。
