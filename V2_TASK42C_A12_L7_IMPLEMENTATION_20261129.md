# A12/L7 协同决策实施记录（2026-11-29 · 供 AI 审核）

- **执行者**：ZCode（本会话），实施 `V2_TASK4_2_VERIFICATION_20261129.md` §5 中**用户已批准**的 A12 契约变更（原话："可以，继续往下做吧，你做，我给别的ai审核"）
- **仓库**：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`
- **分支**：`feat/foveation-and-scheduler-v2`（`main` = tag `v2.0.0-v5-verified` = `9fc493b`，未动；未 push）
- **本轮提交**：`b850560`（实现）+ `4d80808`（记录）
- **结果总览**：A12/L7 协同策略落地——注视点激活时 L7 解码减压不再"暂停注视点 + 均匀缩放回退"，改为外围密度按 L7 深度收紧；解码预算封顶手动滑块。A12 全产品扫描 0 失败，`--full` 23/23。**重点请审查 §2 的契约变更语义与 §4 的行为变更清单。**

---

## 1. 背景：为什么必须动 A12 契约

首轮真机测试（`DEVICE_TEST_REPORT_20261128.md`）实测：重载内容下注视点模式 decode 19.1ms 超预算 17.8ms、帧率减半至 29-37。当时的 A12 契约规定"encodeScale < 1.0 → 禁止注视点布局"，导致 L7 降档（85%）时的减压方式是**退回均匀缩放**——但均匀 2012²（2560 渲染 × 85%）的解码像素量**高于**注视点 1680²，在解码墙上开倒车，且丢弃了用户最看重的中心 1:1 清晰区。

用户批准的方向：**L7 降档时收紧外围密度，而不是关闭注视点。**

## 2. 契约变更语义（审查重点）

### 2.1 变更前（旧 A12 契约）

```
encodeScale < 1.0（L7 降档）→ squeeze = false（注视点布局禁止）
→ 编码缓冲 = 渲染尺寸 × scale（均匀、无中心保护、无外围压缩）
```

### 2.2 变更后（新契约）

```
注视点激活（st.gazeFoveation || pc.externalEyeTracking）→ squeeze 恒可用：
  1) cfg.encodeScale 钉死 1.0（注视点帧永不缩放——"缩放帧不携带注视点布局"的不变量保持）
  2) L7 深度表达为外围密度收紧：
     periphery -= depth × (periphery - kFoveaPeripheryMin)
     其中 depth = 1 - composedScale（85% → 0.15，67% → 0.33，50% → 0.50）
     收紧后钳位 [kFoveaPeripheryMin(0.25), 0.50]
  3) 解码预算封顶所有来源：periphery = min(请求值, AutoPeriphery 预算解)
     —— Auto 解、手动滑块一视同仁（解码墙是物理不是偏好）
     —— 已低于预算的手动值原样尊重（新增断言保护）
```

| L7 档位 | composed scale | depth | 外围密度（0.50 基准） |
|---|---|---|---|
| 100% | 1.00 | 0 | 0.50（不动） |
| 85% | 0.85 | 0.15 | 0.4625 |
| 67% | 0.67 | 0.33 | 0.4167 |
| 50% | 0.50 | 0.50 | 0.375（floor 0.25 兜底） |

中心 1:1 全程保持；解码减压全部由外围承担。

### 2.3 配套字段

`VrStreamConfig` 新增 `float foveaPeriphery`，承载 builder 实际解析出的外围密度——vr_stream 元数据、StartVr 日志（已有的 `fovea %.2f, periphery %.2f` 行）与测试三方同源。

## 3. 改动文件

| 文件 | 改动 |
|---|---|
| `pc/streamer/src/stream/stream_config.h` | foveation 块去掉 `cfg.encodeScale >= 1.0f` 前置条件；加 L7 深度→外围收紧映射 + `min(req, budget)` 预算封顶 + `encodeScale = 1.0` 钉死；include `rc/settings_bounds.h`；尾注释更新 |
| `pc/streamer/src/stream/vr_stream.h` | `VrStreamConfig` 新增 `foveaPeriphery` 字段（默认 0.50） |
| `shared/tests/core_tests.cpp` | A12 §1.3 头注释重写；扫描不变量 `squeeze == (gaze && scale≥1)` → `squeeze == gaze` + `!squeeze || scale≥1`；A12_CHECK 布局一致性改用 config 自身 `foveaPeriphery`（3 参 EncodedSize）；数值行 A12 case 2 整体重写为新语义 |
| `shared/include/rc/fps_ladder.h` + `core_tests.cpp`（上一笔 `f86c5a4`，一并供审） | 阶梯 96/144 档位 + S1b 顶格吸附泛化 + 测试矩阵 |

## 4. 行为变更清单（审查 AI 请逐条确认接受）

1. **注视点开启 + L7 降档**：旧行为 = 均匀缩放帧（无注视点）；新行为 = 注视点帧、缓冲不缩、外围收紧 ≤25 个百分点。中心清晰度不再随 L7 阵亡。
2. **手动外围滑块被预算封顶**：用户拖 0.45 而设备预算只解出 0.268 → 实际生效 0.268（StartVr 日志打印生效对）。理由：解码墙是物理；用户仍可通过关 gazeFoveation 回到完全均匀画质。
3. **117/116 fps 的量化落点 90 → 96**（`f86c5a4` 阶梯插入 96 档的自然结果，线速超配 1.30 → 1.22，更优）。
4. **debugEncodeScalePct 诊断开关**在注视点开启时不再产生缩放帧（被钉死逻辑覆盖）——诊断"强制小帧"的用途改由注视点参数本身承担。
5. **冻结确认**：`kProtocolVersion == 3`、`VrFrameMetadata`、`queue_guard.h`、`ClassifyBottleneck` 全部未触碰（`git diff v2.0.0-v5-verified..HEAD` 仅含上表 4 文件 + triage/文档）。

## 5. 验证证据

| 检查 | 结果 |
|---|---|
| `rincast-core-tests`（A12 全产品扫描 + 重写的 case 2 + fovea grid/decode budget 块） | **PASS**（`ALL TESTS PASSED (2 skipped)`，A12 0 fail；case 2 实测外围收紧至 0.46） |
| `rincast-streamer-tests` | PASS（`ALL STREAMER TESTS PASSED`） |
| `run-offline-gates --fast` | **20 passed / 0 failed** |
| `run-offline-gates --full` | **23 passed / 0 failed**（含 17/17 GL 像素证明、Android APK、APK 完整性） |
| `test-pc-video-settings` / `test-bounds-sync` / `test-i18n-integrity` / `test-setting-browser`（93s 全语言） | 全部 PASS |

## 6. 未完成 / 待真机

1. **真机 A/B 验证（本任务的最终验收）**：PC 更新 Setup（`dist\RinCast-2.0.0-Setup.exe`，SHA `14388077…`，如本轮后重新打包以 `dist/SHA256SUMS.txt` 为准）+ 头显 APK（01:16:29 已装，本轮 PC-only 改动无需重装）→ 实测：① 开注视点后中心文字/线条锐度 vs 关闭；② 重载场景 L7 触发降档时**不再闪断**（无 rebuild）且 `decodeMs` 保持预算内；③ `streamer.log` 的 `fovea/periphery` 行与 L7 深度联动正确。
2. 任务 4.3 余项（AMF/MF 热重配，无硬件实测条件不盲加）、4.4（L7 自动回升，需冻结设计授权——与本轮不同，autoscale.h 是标注冻结的设计文件）、4.5、任务 5/6：按清单排队。
3. 评审点 2（recordLogs 关闭时 sink 句柄）维持低风险接受；Prune 单测维持可选未做。

## 7. 给审查 AI 的提示

- **最高优先审查点**：`stream_config.h` foveation 块的新语义（§2.2）——特别是 `min(req, budget)` 对手动滑块的封顶是否接受（这是"用户偏好 vs 物理"的取舍，实现按物理处理，UI 文案可在下轮补充说明）。
- A12 §1.3 的三处测试改写（扫描不变量、布局一致性 3 参化、case 2 重写）与本文件 §2.2 的契约一一对应。
- 117/116 → 96 的量化落点变化是阶梯插档的数学结果（`fps_ladder.h` 注释已写明 144/150→96 的动机），非回归。
- 上一轮的遗留（Prune 单测、sink 句柄）维持原状，勿重复报告。

---

## 8. 审查修复记录（2026-11-29，外部审查 3 项意见全数采纳）

1. **`?? 0.50f` 死区修复**：periphery 钳位上界从硬编码 0.50f 改为 `rc::bounds::kFoveaPeripheryMax`；预算封顶改为 **decodeWall 感知**——仅当设备真有解码墙（请求 fps > 探针×1.03）才用预算解封顶，无墙/预算富余时尊重手动值至 0.80。55%–80% 滑块死区消除。
2. **`foveaPeripheryRequested` 字段 + 日志接线**：`VrStreamConfig` 新增请求值字段；StartVr 日志改打 `periphery <生效值>, requested <请求值>`——`cfg.foveaPeriphery` 不再是"只有测试读"的字段；同块还发现并删除了 client_session.cpp:1635 遗留的旧门控镜像日志块（新语义下其条件不可达，L7 降档时它会静默跳过注视点诊断日志）。
3. **§6 笔误更正**：L7 改外围尺寸仍会触发编码器重建（改帧宽高必须重建），"无重建无闪断"属任务 4.3 的 AutoTune 热更新——真机验收时勿把 L7 降档的正常重建误判为 bug。

修复后验证：core-tests + streamer-tests + `--full` 23/23 全绿。PC Setup 已按本轮代码重新打包。
