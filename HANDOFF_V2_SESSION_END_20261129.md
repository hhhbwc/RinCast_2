# RinCast v2 会话交接文档（2026-11-29 · 额度耗尽，供下一个 AI/工程师接手）

- **前任**：ZCode（本会话，自 2026-11-28 v5 合并起的全部工作）
- **仓库**：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`
- **分支状态**：
  - `main` = `9fc493b` = tag **`v2.0.0-v5-verified`**（稳定基线：53 分钟真机验证 + `--full` 全绿的 v5 状态）
  - **`feat/foveation-and-scheduler-v2`** = 开发分支，HEAD `fb12992`，工作树干净，**未合入 main、未 push**
- **本文用途**：一步到位说清"现在在哪、刚做完什么、差什么、怎么做、红线是什么"。**先读 §1-§3 再动手。**

---

## 1. 当前交付物（用户侧待装/已装）

| 产物 | 路径 | SHA-256 | 状态 |
|---|---|---|---|
| **PC Setup（最新）** | `RinCast\dist\RinCast-2.0.0-Setup.exe`（3,566,249 B） | `20a68ccc2cf67efdb725f51d0c9e2b62e5f6f5e42bf9f3e861add06138e23466` | **待用户安装**。含本分支全部 PC 侧改动。历史 SHA（`8e6a5a9b`/`4568e97d`/`14388077`/`644d5888`）**全部过时，勿装** |
| **头显 APK（最新）** | `RinCast\headset\app\build\outputs\apk\standard\debug\app-standard-debug.apk` | `0a8df68f88667be8a8d5568b5e0de181594a9b8701ed9d948b687b51923f934b` | **未安装**。设备上 01:16:29 版缺 §7 头显回填——**重装此版后 §7 同步才完整生效**（需用户确认后 `adb install -r`） |

## 2. 分支上的工作（时间序，全部已提交）

### 2.1 Task 4.1：fps 阶梯 96/144 + S1b 泛化（`f86c5a4`）
- `kFpsLadder` 增 96/144 档；S1b 顶格吸附从"只对末档"泛化为"任意档位 2% 内吸附"（插入 144 后 120Hz 面板 117-119→120 恢复曾静默失效，已修）。
- 全仓硬编码 Hz 排查结论：解码预算已设备自适应（`0.8×1000/maxFpsAtMaxRes`），仅剩 `app.cpp` 72.f 默认偏好（小项）。

### 2.2 Task 4.2a/b：注视点亚像素对齐 + 解码预算外围（另一 AI 提交 `9291e23..4016818`，本会话核验属实）
- `SnapFoveaOriginToEvenPixels`（偶数像素对齐，消双端双线性亚像素模糊）+ `AutoPeriphery`（解码预算解外围密度）+ D3D11/GL 像素级证明 + 字库重烘焙（`??清晰度` 修复）+ 双防呆门禁（烘焙覆盖 + 乱码检测入 `test-i18n-integrity`）。

### 2.3 A12/L7 契约变更（用户批准，`b850560`）
- 注视点激活时 `encodeScale` 钉死 1.0，L7 减压改走外围收紧；`VrStreamConfig` 新增 `foveaPeriphery`/`foveaPeripheryRequested` 字段；A12 §1.3 重写。
- 审查修复（`a65ea68`/`c7cac7a`）：periphery 上限 `kFoveaPeripheryMax`（0.50 死区消除）+ **budgetFrac 地板移除**（宽裕探针曾把 periphery 顶满 1.0 抵消注视点——现 Auto=预算解/手动=原样尊重，**用户已拍板保持此语义，不再加硬抬升地板**）。

### 2.4 设置同步治理 §7（根因 1-4 全部落地，`8c2f678`/`e575988`/`60ea5b9`）
- **根因 1**：会话键集 `kSessionSyncedKeys`（9 键）双向同步；**wire 键映射特例**：PC 字段 `foveatedEncoding` ↔ 线上/头显 `gazeFoveation`（PC UI 从不发送后者——`OwnSyncedSettings` 里该键走 `changed.contains("foveatedEncoding")` 特判，**这是审查抓出的断路 bug，已修**）。
- **根因 2**：PushUi 广化——头显改任意 UI 可见键 PC 即时刷新。
- **根因 3**：断连不回弹——codec/tenBit/desktopFps + 新 5 键的 headset 持久化。
- **根因 4**：置灰滑块回显头显实际值（`state.session.headsetFovea*` 链路贯通）。
- 头显端 `ApplyPcSettings` 回填新键（不回传防成环）；harness 桩补齐（`kSessionSyncedKeys` 全局定义 + Settings 桩新成员）。

### 2.5 任务 1（P0）+ 任务 4（`529a0bd`/`9879ce1`/`e70c205`）
- 外置眼动不再锁死注视点（`effectiveFoveate = gazeFoveation || foveatedEncoding`，眼动只供坐标）。
- AUTO 抖动 30 秒同键节流；DuplicateOutput 前 100 次 INFO（triage 不再误标首因）；音频"乱码"经字节级证据**驳回**（日志是合法 UTF-8，审查工具 GBK 误读）。
- 脚本修复：`run-offline-gates` 的 env 真实传入（JAVA_HOME）；`test-apk-integrity` 缺 APK 时 exit 2（SKIP）不再假 PASS。

### 2.6 首轮真机测试（2026-11-28/29，已出报告）
- `DEVICE_TEST_REPORT_20261128.md`：53 分钟 0 断连 0 崩溃 0 丢包；4 个用户问题全定位（中心糊=缓冲收缩、帧率减半=解码墙、40M 误读=桌面流、节奏波动=72 请求 vs 45 能力）。
- `LATEST_SESSION_LOGS_PACKAGE_20261129.md` + `rincast-v2-latest-logs-20261129.zip`：5 小时会话末段 72fps/0 late/decode 6.8-10.1ms；4-slice 编码验证通过；prev- 日志补投机制实测通过。

## 3. 下一步（按优先级，含已定稿设计）

### 3.1 真机验收（第一件事，等用户）
用户装 Setup（§1 SHA）+ 重装 APK → 验收 6 点：
1. 注视点开：**中心不再糊**（亚像素对齐 + 1:1 治本验证——用户两轮反馈"中心糊"的最终验证）
2. `periphery = Auto(0)` + 72Hz：日志 `periphery ≈ 0.27, requested 0.50`、`decodeMs < 17.8`
3. 手动滑 55%-80%：生效（死区修复验证）
4. L7 降档：外围收紧、中心保持——**短暂重建闪断属正常**（改帧尺寸必须重建），勿误判为 bug；"无重建"是任务 4.3 AutoTune 热更新的目标
5. 头显 UI：`外围清晰度` 五字完整（字库修复）
6. **双向同步**：头显改开关 → PC UI 即时刷新；断连重连 → PC 滑块不弹回旧值；PC 置灰滑块显示头显实际值
测完跑 `python tools/triage.py "%LOCALAPPDATA%\RinCast\logs"`（输出带 `[VR]`/`[Desktop]` 标注）。

### 3.2 任务 2：NVENC 自适应降 Preset（P0 核心延迟，设计已定稿待实施）
依据：5 小时实测 `enc_p50 = 14.1ms > 13.89ms`（72Hz 帧周期）。方案（`REVIEW_REPORT_BUDGET_AND_TASK1_20261129.md` §3）：
- 触发：`enc_p50 > 0.85 × (1000/targetHz)` 连续 2 个 5s 窗口 → preset 单向降档 P3→P2→P1（不自动回升）。
- 实现：`client_session.cpp` 的 ENC 5s 统计处调编码器新 `RequestLowerPreset()`；`nvenc_encoder.cpp:481` 已有 `nvEncReconfigureEncoder` 事务可复用——取 `nvEncGetPresetConfig(新preset)` 覆盖 candidateConfig 走同一事务；**驱动拒绝时保配置 + RC_LOGW 降级**（现有模式）。
- 单测：`NextLowerPreset` + 60/72/80/90/120/144 Hz 阈值/迟滞矩阵入 core-tests。
- 附带：4-slice 开销核查（日志初步显示无抬升，严谨对比留 `tools/encode-bench` 矩阵）。

### 3.3 排队任务（未开工）
- §5 盲区测试：recordLogs 零写断言、UTF-8 全链样本（audio/HmdLogText/i18n）、encode-bench VR 分辨率矩阵（P1-P3 × slice × 10bit）、边界抖动压测（triage selftest 已部分覆盖）。
- §5.2 items 3-9：intents/browser fixture 补全 + fovea 回显断言、bounds-sync 头显端检查、pc-video 负向意图 + 多刷新率、i18n 壳层文案、`git show 636f9a4` 浅克隆降级、`--extended` 档位。
- 任务 5（眼动适配矩阵：PICO/HTC/AndroidXR 扩展 + Project Cymple UDP 22999）、任务 6（通用性六项）。
- 首轮 BLOCKED 项：Quest1 构建（CMake configure 卡住）、Go server 测试（本机无 go.exe，按降级策略标 BLOCKED）。

### 3.4 稳定基线收口（真机验收全过后）
用户指示后：`feat/foveation-and-scheduler-v2` 合入 `main` + 打 tag（如 `v2.1.0-foveation`）+ 归档根目录过程 `.md` + 按 `NEXT_VERSION_PLAN` 开下版本。**push 只允许 `new_origin` 且需用户明确指令。**

## 4. 工具链速查（都已就绪）

```powershell
python tools/run-offline-gates.py --fast    # 日常门禁 ~40s（20 项）
python tools/run-offline-gates.py --full    # 发版门禁 ~3min（+浏览器/Android/APK，23 项）
python tools/triage.py "%LOCALAPPDATA%\RinCast\logs"    # 双端日志联合诊断（带流标注）
python tools/preflight.py                    # 环境体检（防火墙/端口/声卡/驱动/WebView2）
```

构建：PC `powershell -File scripts/build-all.ps1 -Config Release -Skip headset,server,audio -Package -BuildDir build`（产物 `dist/` + SHA256SUMS.txt）；Android JDK17 `--offline`（`headset/` 下 `gradlew :app:assembleStandardDebug`）。测试基元：`rincast-core-tests`/`rincast-streamer-tests` 等 6 exe 在 `build/pc/bin/Release/`。

## 5. 操作红线（违反任何一条 = 事故）

1. **PC 端 EXE 禁止自动运行/安装**——只交付路径，用户手动装。
2. **APK 安装需逐次用户确认**（`adb install -r` 前先问）。
3. **`main` 不动、不 push**（远端只 `new_origin`，push 需用户明确指令）。
4. **冻结契约**：`kProtocolVersion == 3`、`VrFrameMetadata`、`queue_guard.h`、`ClassifyBottleneck`、`rc::synced::kAll` 不可改（`kSessionSyncedKeys` 是应用层扩展，合法）。
5. 每功能一 commit + 事先跑门禁；文档声明必须对照源码核实（多个 AI 交叉写文档，行号漂移/命令拼错/乱码误报都出现过——**核了再信**）。
6. `pct-auto` 滑块最左格是 Auto 档（`min = k*Min - step`），有 `test-bounds-sync.py` 看守；改 charset 必须重跑 assetbaker（有烘焙覆盖门禁看守）。
7. 纪律：每完成一项 → `--fast` → 单独 commit；如实记录 PASS/FAIL/BLOCKED。

## 6. 文档链（按阅读顺序）

| 文档（均在桌面测试包 + 仓库根） | 内容 |
|---|---|
| 本文 | 交接总览 |
| `LOG_AUDIT_OPTIMIZATION_LIST_20261129.md` | **任务清单源**（§1-§7，审查 AI 的指令依据） |
| `REVIEW_REPORT_ROUND3_SYNC_COMPLETION_20261129.md` | 最近一轮审核报告（同步补全 + 遗留） |
| `REVIEW_REPORT_BUDGET_AND_TASK1_20261129.md` | budgetFrac 修复 + 任务 2 定稿设计 |
| `RINCAST_V2_TASK4_2_AND_REVIEW_REPORT_20261129.md` | Task 4.2 工程报告（亚像素/预算/像素证明） |
| `NEXT_VERSION_PLAN_20261128.md` | 下版本规划（含真机 A/B 数据点、用户心智模型差异） |
| `DEVICE_TEST_REPORT_20261128.md` + `LATEST_SESSION_LOGS_PACKAGE_20261129.md` | 两轮真机实测 |
| `docs/ARCHITECTURE_VISUAL.md` | 3 分钟架构速查（端口/数据流/时序图） |
| 历史（v5 系列 + SESSION/COMMIT/TOKEN/OFFLINE_TOOLS 各记录） | 详见各文档交叉引用 |

## 7. 一句话状态

**代码全部提交、门禁全绿、交付物就绪待装机——下一步是真机验收 §3.1 的 6 点，过了就合 main 打 tag，然后按 §3.2 起步下版本。**
