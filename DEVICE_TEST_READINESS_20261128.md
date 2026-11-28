# RinCast 真机测试就绪包（2026-11-28 深夜 · 供审查 AI 审阅后上机）

- **用途**：汇总本轮全部工作的最终状态，供审查 AI 核对；**审查通过后即可执行第 5 节的真机测试计划**。
- **仓库**：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`，分支 `v5-merge-test`
- **当前提交数**：自 `a6c1006`（main HEAD）起 **25 笔**，`main` 未动，未 push，工作树干净
- **一句话状态**：v5 安全补丁 + 零 adb 头显日志链路 + 全开关审计日志 + 参数口径统一 + 离线工具体系（编排器/诊断/体检/浏览器回归）全部完成并通过 **`--full` 23/23** 离线门禁；唯一缺的证据是**真机端到端**，本包第 5 节即其执行计划。

---

## 1. 架构速查（已抽查核实）

`docs/ARCHITECTURE_VISUAL.md`（本轮新增，随本包入库）：3 分钟读懂全仓——宏观拓扑、Pose→Photon 数据流、握手/设置同步/零 adb 日志回传时序图、头显状态机、目录速查、红线与一键命令。

**抽查结论（对照真实源码，全部属实）**：

| 手册声明 | 源码证据 |
|---|---|
| UDP 38710 发现 / 38711 加密流 / 38720 打洞 | `protocol.h:18-19`（`kDiscoveryPort=38710`、`kStreamPort=38711`）、`server/main.go:83`（`:38720`） |
| 头显状态机 "收到 server.info 启动 hmd.log 泵送" | `app.cpp` kServerInfo 分支 `m_hmdLogNextPumpNs = rc::NowNs()` |
| "Desktop→Home 断开（StopHmdLogPump 保留 offset）" | `app.cpp` DisconnectNow/StopHmdLogPump 语义一致 |
| kHmdLog 时序（prev- 512KB 尾读 + final、5 秒 8KB 增量、8MB 轮换衔接、单 run 16MB 封顶） | 与 `PumpHmdLog`/`HandleHmdLog` 现实现逐点一致（含 UTF-8 边界与代次衔接） |
| rc::bounds 单一事实来源 + pct-auto 防漂移门禁 | `settings_bounds.h` + `tools/test-bounds-sync.py`（门禁实测 PASS） |

## 2. 文档链路（按阅读顺序，全部在仓库根 / 桌面测试包 / docs/）

1. `docs/ARCHITECTURE_VISUAL.md` — 架构 3 分钟（本包第 1 节已抽查）
2. `SESSION_RECORD_20261128.md` — v5 合并 + 零 adb 日志功能 + 提交分层（§12）
3. `COMMIT_AND_BOUNDS_RECORD_20261128.md` — 分层手法、参数口径、pct-auto 回归更正（§7）
4. `REVIEW_FINDINGS_HMDLOG_20261128.md` / `AUDIT_VERIFICATION_AND_FIXES_20261128.md` — 两轮交叉审核
5. `TOKEN_BURN_EXECUTION_20261128.md` — 任务包 1-3（单测/边界/壳层 i18n）
6. `OFFLINE_TOOLS_EXECUTION_20261128.md` — 工具体系 + §7 工具纪律 + §8 审查反馈执行
7. 本文 — 上机就绪汇总

## 3. 当前仓库状态

| 项 | 值 |
|---|---|
| 分支 / 提交 | `v5-merge-test`，25 笔（`6ba45ae` UI 基线 → … → 本包），历史分层见 `git log --oneline` |
| `main` / 远端 | 未动 / 未 push（红线：只允许 `new_origin`，需用户明确指示） |
| 工作树 | 干净（本包入库后无未提交跟踪改动；`dist-old-20261128/` 已加入 `.gitignore`） |
| 测试 APK | `headset/app/build/outputs/apk/standard/debug/app-standard-debug.apk`（`--full` 门禁本轮构建并通过完整性检查；含 v5 + 日志链路 + 参数统一 + 壳层 i18n） |
| 冻结约束 | `kProtocolVersion == 3`、`VrFrameMetadata`、`queue_guard.h`、`ClassifyBottleneck` 全程未触碰 |

## 4. 离线验证证据汇总（全部 PASS，本轮实测）

| 门禁 | 结果 |
|---|---|
| `python tools/run-offline-gates.py --fast` | **20 passed / 0 failed**（8 Python 契约 + WebUI node 检查 + 6 PC 测试二进制 + triage 自测 + preflight 体检） |
| `python tools/run-offline-gates.py --full` | **23 passed / 0 failed**（+ 无头浏览器套件 84s、Android 构建、APK 完整性） |
| 新增浏览器断言 | `pct_auto_slider_boundaries`（12 用例，Auto 槽位三通道一致）、`layout_7lang_3size`（21 组合零溢出零裁切） |
| PC 单测新增 | HmdLogText/HmdLogBoundary/SanitizeHmdLogRunId、PcSettingsForLog 隐私、SettingChanges 四类型 diff |
| 壳层 i18n | 托盘/气泡/弹窗按系统语言自适应 en/zh-CN/zh-TW/ja |

## 5. 真机测试计划（审查通过后执行；需要用户在场配合）

**前置**：PICO 4 开机并与 PC 同一网络；USB 连接或无线 ADB；`adb devices` 能看到 `PA8110MGGB070328G`。

| 步骤 | 操作 | 执行者 | 验证点 |
|---|---|---|---|
| 1 | 安装新 APK（**需用户确认**，红线禁止自动安装） | AI（确认后） | `adb shell dumpsys package app.rincast.vr` 版本/versionCode |
| 2 | 用户手动启动 PC Streamer（红线：AI 不拉起）+ 头显发起串流 ≥10 分钟 | 用户 | PC 日志出现连接与帧流动；头显自动回传 `prev-` 日志 |
| 3 | 期间操作矩阵：PC UI 改 codec/码率/注视点各一次；头显 VR 菜单改 foveaSize/插帧/色彩各一次；中途断开重连一次 | 用户 | 无崩溃、无重建风暴 |
| 4 | 零 adb 日志链路验证 | AI | `%LOCALAPPDATA%\RinCast\logs\` 出现 `hmd-<pk8>-prev-*.log`（上一轮补投）与 `hmd-<pk8>-<runId>.log`（本轮实时）；中文/emoji 无 `?`；两端 `setting changed` 记录与操作矩阵一致 |
| 5 | `python tools/triage.py "%LOCALAPPDATA%\RinCast\logs"` | AI | 首因定位/开关关联/健康汇总输出合理 |
| 6 | 参数口径实测：头显把 foveaSize 拖到最左（Auto）与 20%，PC UI 回显与 `bounds` 一致 | 用户+AI | 无死区、无错误显示为 Auto |
| 7 | 全部通过后：按 SESSION_RECORD §12 分层合入 `main` + 打 tag（**需用户明确指示**） | AI（指示后） | — |

**AI 操作边界**：可做——装 APK（确认后）、triage/preflight/门禁、日志检查、结果记录；不可做——自动启动 `RinCast Streamer.exe`、未经确认安装 APK、push、动 `main`。

## 6. 审查 AI 核查清单（逐条给证据位置）

1. 提交历史与分层：`git log --oneline a6c1006..HEAD`（25 笔；UI 基线与 v5 为字节级分层，v5 规模 646+/159- 与 `RINCAST_SECURITY_STABILITY_PATCH_V5_REVIEW.md` 头部一致）。
2. 协议冻结：`git diff a6c1006..HEAD -- shared/include/rc/protocol.h` 应只含 `kHmdLog` 常量与既有行，`kProtocolVersion` 仍为 3。
3. 热路径零侵入声明：`git diff a6c1006..HEAD --stat -- shared/include/rc/queue_guard.h` 应为空。
4. 决策记录：`UpdateUserName` 语义在 `SESSION_RECORD` §2 与 V5 review 的决策段落。
5. pct-auto 约定：`settings_bounds.h` 注释 + `tools/test-bounds-sync.py` + `app.js:203/249` 语义三方一致。
6. 隐私剔除：`PcSettingsForLog`/`HeadsetSettingsForLog` 剔除表与单测/契约（`rincast-streamer-tests`、`test-setting-sync.py` 尾部契约）。
7. 离线证据：重跑 `python tools/run-offline-gates.py --full` 应复现 23/23。
8. 文档交叉引用：本包第 2 节列出的 7 份文档均存在于仓库且路径正确。
9. 红线遵守：`git log` 无对 `main` 的 merge；远端无新 push。
10. 本包第 5 节步骤与红线无冲突（EXE/安装/push 均需用户动作或确认）。

## 7. 红线（延续不变）

不自动启动 EXE；未经确认不安装 APK；未获指示不 commit/push（只用 `new_origin`）；协议与保护区冻结；缺失工具链按 `OFFLINE_TOOLS_EXECUTION` §7.3 降级并标 SKIP/BLOCKED。
