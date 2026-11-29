# OFFLINE_DIAG_AND_TEST_TOOLS 执行记录（2026-11-28 深夜）

- **执行者**：ZCode（本会话），按 `OFFLINE_DIAG_AND_TEST_TOOLS_20261128.md` 推荐顺序执行
- **仓库**：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`，分支 `v5-merge-test`
- **结果总览：推荐顺序第 1 步此前已完成；本轮完成工具 4、1、2 并修复浏览器测试（5 笔提交）；工具 6 部分达成（修复+接入门禁，滑块交互断言未加）；工具 3、5、7 未做；模块 C/D（工具 8-20）全部 NOT RUN**

---

## 1. 工具 4：`tools/run-offline-gates.py` + APK 完整性门禁 ✅ `ce85270`

- 单命令离线总门禁：`--fast`（Python 契约 ×8 + WebUI node 检查 + 6 个 PC 测试二进制，约 1 分钟）/ `--full`（+ 无头浏览器套件 + Android 构建 + APK 完整性）。
- 统一输出表（秒数 / PASS / FAIL / SKIP + 每项独立日志），JSON 汇总，任一 FAIL 退出码 1。
- **顺带修复浏览器测试**：`test-setting-browser.mjs` 自 UI 工作开始后就因三处 A86b 历史快照断言失效（高级折叠键数 15→26、展开行数 10→13、video 页 setting 键集 +11 把新键），且点击循环不处理"被依赖开关合法隐藏"的控件。改为不变量断言（≥基线 / open==shut / 更新后的显式键集）+ 跳过隐藏控件并计数。修复后浏览器测试首次全绿（84 秒全流程）。
- 新增 `tools/test-apk-integrity.py`：纯 ZIP 离线检查（librincast.so、assets/licenses、二进制 Manifest 的 UTF-16LE 字符串池扫描：权限/category/包名/版本号与 VERSION 一致）。修正过一次探测集：真实 Manifest 是 `com.oculus.intent.category.VR` + `com.htc.intent.category.VRAPP` + OpenXR `IMMERSIVE_HMD`，无 PICO 专属 category（PICO 认 oculus 的）。

## 2. 工具 1：`tools/triage.py` ✅ `0a85dc5`

- 双端日志合并时间轴（PC `ts LEVEL msg` / 头显 `[ts] [L] msg` 两种格式）、开关变更时间线、9 大子系统 W/E 归因、首因定位（文件:行号 + 前后 5 行）、严重事件前 10 秒开关关联、会话健康汇总（时长/重建次数/开关次数/子系统 TOP）。
- `--selftest` 按验收标准覆盖：正常会话、PC 与头显两侧的"改开关→触发重建"关联、中文+emoji 编码存活、断连、FEC 高丢包。**开发中被自测抓了三次**（PC 日志 5 字符补齐导致的前导空格、`[DIVE]` 字符类漏 W、临时目录时序），全部修复后 PASS——自测在正确工作。
- 已接入 `run-offline-gates`（`--selftest`）。

## 3. 工具 2：`tools/preflight.py` ✅ `8f2b7b1`

- 只读体检：GPU/编码器家族、RinCast 防火墙规则、网络 Profile、端口占用（38710/38711、OSC 9945）、虚拟音频端点、SteamVR runtime + RinCast 驱动注册（解析 `openvrpaths.vrpath`）、WebView2 运行时、`settings.json` 合法性（废弃键/越界值）。`[PASS]/[WARN]/[FAIL]` + 修复提示 + `--json`。
- **真机首跑即产出真实发现**：本机存在 5 个虚拟显示适配器（Virtual Desktop / GameViewer / MuMu / OrayIdd）共存；UDP 38710/38711 当前被占用；RinCast SteamVR 驱动未注册（drivers 列表为空）。这正是该工具的设计用途。
- 接入 `run-offline-gates` 为 advisory 项（WARN 不挂门禁，FAIL 才挂）。

## 4. 全量验证

`run-offline-gates --fast`：**20 passed, 0 failed**（含新增 triage/preflight）；`--full`：**21 passed, 0 failed**（含 84 秒浏览器套件、Android 构建 13-15s、APK 完整性）。日志与 JSON 汇总在 `build/gate-out/offline-gates/`。

## 5. 未执行部分（如实记录）

| 工具 | 状态 | 说明 |
|---|---|---|
| 6（浏览器滑块 pct-auto 交互断言、7 语言×3 分辨率布局体检） | 部分 | 修复并接入已有套件；滑块交互/多语言布局断言未加，harness 已就绪可续 |
| 3（replay-session.py 策略回放器） | NOT RUN | 需要 AutoTune/L7/StaleFlush 的 CLI 驱动封装 |
| 5（headset-sim 回环 E2E） | NOT RUN | 需真实启动流服务端组件，与"不自动启动 EXE"红线需先设计好无头模式 |
| 7（控制面/设置面 Fuzz） | NOT RUN | 可复用 log_text/settings 纯函数路径起步 |
| 8-20（模块 C/D） | NOT RUN | 二三阶段；建议从工具 8（log-viewer.html，零风险高收益）与工具 11（shader 离线编译门禁）开始 |

## 6. 当前状态与提示

- 分支本轮新增 4 笔：`ce85270`（工具 4）/ `0a85dc5`（工具 1）/ `8f2b7b1`(工具 2) / 本文档；连同此前共 18 笔，`main` 未动，未 push。
- 日常开发从今只需一条命令：`python tools/run-offline-gates.py --fast`；发版前跑 `--full`。
- 真机测试排障：`python tools/triage.py <logs目录>`；新机器部署检查：`python tools/preflight.py`。
- preflight 首跑的三个 WARN（端口占用 / 驱动未注册 / 虚拟显示器过多）值得在下次真机测试前人工确认。

---

## 7. 工具接口与执行纪律约定（评审意见落地，2026-11-28 深夜补充）

### 7.1 统一 CLI 与退出码

所有新增 Python/Node 工具必须遵守：

- **参数**：`--json <path>`（机器可读报告，供 run-offline-gates 与未来诊断包复用）+ `--selftest`（自带合成样本自测，不依赖真实数据）。
- **退出码**：`0` = PASS，`1` = FAIL，`2` = SKIP/BLOCKED（工具自 declaring 无法运行，如可选 SDK 缺失）。
- `run-offline-gates.py` 已同步支持：退出码 2 一律记 SKIP 且不挂门禁；advisory 项（如 preflight）的 FAIL 记 WARN。
- **现状与迁移**：现有工具尚未完全对齐（`preflight.py` 有 `--json` 无 `--selftest`；`triage.py` 有 `--selftest` 但报告参数叫 `--out`；`test-bounds-sync.py` 只有 `--out`）。编排器通过 `GATE_ARGS` 按脚本传参兼容现状；下次触碰这些工具时统一迁移到 `--json`/`--selftest`，迁移前不破坏现有调用。

### 7.2 零侵入边界与单工具单 commit

- **纯工具项（工具 1-16、20）只允许改**：`tools/`、测试目标（`tools/streamer-tests/` 等）、`docs/`。**禁止触碰** `pc/streamer/src/` 与 `headset/` 的主热路径——工具要测产品，不能反过来改产品迁就工具。
- **例外**：明确绑定产品特性的工具——工具 17（噪声门/防削波）、工具 18（桌面交互打磨）、工具 19（`server/` 加固）——允许动产品源码，且必须与工具代码拆成独立 commit。
- **防滚雪球节奏**：每完成 1 个工具 → 立刻 `python tools/run-offline-gates.py --fast` → 单独 commit。禁止连写多个工具后才跑门禁（否则回归无法归因）。本轮工具 1-4 即按此节奏执行（`ce85270` / `0a85dc5` / `8f2b7b1` 各自独立成笔）。

### 7.3 缺失工具链降级策略（防卡死）

- **Go 工具链**：本机无 `go.exe`（历次会话已确认）。工具 19（server/ 压测与 `-race`）执行顺序：检测 `go` → 有则真跑；无则检测 Docker → 有则走 `server/Dockerfile.test` 容器化跑；都没有 → **只写代码与测试，诚实标记 BLOCKED**。严禁擅自安装工具链或修改系统环境。
- **glslangValidator**：工具 11（Shader 离线编译）执行顺序：PATH 检测到 → 真编译并校验；缺失 → **降级为静态语法/精度检查并打印 `SKIP (no glslangValidator)`**，不得卡在寻找 SDK 上。
- **通用原则**：任何依赖可选外部二进制的工具都必须先探测能力、缺失时带明确原因降级为 SKIP（退出码 2），绝不允许因 SDK 缺失让整个门禁链失败或让 AI 无限寻找安装包。

---

## 8. 审查反馈执行记录（第二轮，2026-11-28 深夜）

对 `NEXT_FIXES_AND_SUPPLEMENTS_20261128.md` 的执行结果：

### 8.1 三项优先修补 ✅

| 项 | 修复 | 提交 |
|---|---|---|
| SKIP 分支漏写日志 | exit-2 分支现在写入 cmd/exit/stdout/stderr 再返回 | `6a09345` |
| CLI 对齐（§7.1） | `triage.py`、`test-bounds-sync.py` 增加 `--json`（`--out` 保留为兼容别名）；`preflight.py` 增加 `--selftest`（抽出纯函数 `settings_problems`/`summarize` 做合成样本自测） | `6a09345` |
| 工具 6 浏览器断言 | 见 §8.2 | `0d67620` |

### 8.2 工具 6 完整达成 ✅ `0d67620`

- **滑块 pct-auto 边界断言（12 用例）**：真实鼠标拖动 `foveaSize`/`foveaPeriphery`/双码率滑块，断言 **output 标签文案、发给 native 的数值、重渲染后的输入值** 三通道一致——覆盖 Auto 槽位（拖到最左格 → native 收 0、渲染回 floor 位置、文案显示 Automatic/自动）与两档端点。
- **7 语言 × 3 尺寸布局体检（21 组合）**：`en/zh-CN/zh-TW/ja/de/es/fr × 760×560/900×690/1280×800`，断言无横向溢出（`scrollWidth <= clientWidth`）、无控件越出视口、高级折叠区开合不移动上方锚点（锚点做滚动补偿，滚动高度变化按设计排除）。**21 组合全部干净，未发现真实布局缺陷。**
- 调试过程中确认的三个 harness 事实（已写进注释）：① 30 秒超时节会 `fresh()` 重载并重置 bridge（连接态需重建、auto 需重开）；② 滑块已在目标位置时点击不触发 change（Auto 用例先拖到中间值）；③ 点击轨道边缘像素可能漏掉末档（拖动点内缩 1/4 步长）；④ 无头 Chrome 在中文 Windows 上 `language=auto` 会选 zh-CN（英文断言前强制 `language=en`）。

### 8.3 第二批工具（§二）其余项

- 工具 8（log-viewer.html）/ 工具 11（shader 编译门禁）/ 工具 13（i18n 占位符深度校验）/ 工具 20（check-notices + 安全回归）/ 工具 7（Fuzz）：**本轮 NOT RUN**，按 §7 纪律留待下轮逐个执行（每个：只动 tools/ + `--fast` + 独立 commit）。
- 第三批（§三）：NOT RUN。

### 8.4 当前状态

- 门禁：`--fast` 20/20，`--full` **23/23**（新增 pct_auto_slider_boundaries、layout_7lang_3size 两个 check）。
- 分支本轮新增 3 笔：`6a09345` / `0d67620` / 本文档；累计 23 笔，`main` 未动，未 push，工作树在该轮结束时干净。

---

## 9. LOG_RETENTION 改动审核与构建交付（2026-11-28 深夜）

- **审核结论**：`LOG_RETENTION_AND_TOGGLE_20261128.md` 描述的 6 文件改动（保留最新 20 份 hmd-*.log + `recordLogs` 开关）代码逐项核对属实且实现正确（Prune 只删 `hmd-*.log`、开关时序 on-先开/off-后关、HandleHmdLog 快照门控）。
- **审核发现并修复 1 个真实缺陷**：新增的 7 国 `general.recordLogs` 词条中，**zh-CN/zh-TW/ja/es 四条在写入时就是字面问号字节**（编码丢失，非显示问题）；`test-i18n-integrity` 只查键存在性所以 `--fast` 未拦截。已修复为「记录诊断日志 / 記錄診斷日誌 / 診断ログを記録 / diagnóstico」。工具 13（占位符+内容级 i18n 深度校验）的必要性再次得到实证。
- **门禁**：`--full` **23/23**（浏览器 7 语言×3 尺寸扫过新增勾选框无溢出；`test-i18n-integrity` 亦 PASS）。
- **提交**：`497c530`（6 文件独立成笔，含 i18n 修复）。
- **构建交付**（用户授权本次 adb 安装）：
  - APK：`adb install -r` **Success**，versionName 2.0.0，lastUpdateTime 2026-11-28 21:00:55，设备 `PA8110MGGB070328G`。
  - Setup：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast\dist\RinCast-2.0.0-Setup.exe`（3,553,826 字节，SHA-256 `644d5888...18dd28`，与 `dist/SHA256SUMS.txt` 一致），由用户自行安装。
- 评审点 2（关闭开关时已打开的 sink 句柄保持至会话结束）评估为低风险，接受现状；评审点 3（Prune 单测）标记为可选未做，均如实记录。

---

## 10. POST_DEVICE_TEST 行动清单执行记录（2026-11-29）

- **任务 1 ✅ `567b6ee`**：`??清晰度` 根因核实为**烘焙产物过期**（charset.txt 07:40 已含 外/围/圍/幅，text.json/text.png 停在 00:51，烘焙字体缺 4 个 glyph）。已用 `tools/assetbaker` 重新烘焙（2196 glyphs），头显 UI 不再显示 `??`。防呆门禁两道已入 `test-i18n-integrity.py`：① strings.cpp 全部非 ASCII 字符必须存在于烘焙 text.json（陈旧烘焙 = FAIL，已用 HEAD 旧产物反向验证门禁必然拦截）；② 非英文词条禁止 U+FFFD 与连续 `??`（i18n.js 乱码类）。注：门禁发现 `test-i18n-integrity` 原有"charset 覆盖 100%"检查只覆盖 charset.txt 不覆盖烘焙产物——这正是漏网原因。
- **任务 2 ✅ `3e8cfc2`**：triage.py 首因/上下文/关联条目带 `[VR]`/`[Desktop]` 流标注（Stream 0/1 与 stream vr/desktop 双模式识别），selftest 覆盖两流交错样本。
- **任务 6.5 抽查 ✅**：`headset/linux/CMakeLists.txt` 不编译 Android 侧 app/ 源码，file_log 的 android/log.h 无 Linux 编译断裂风险。
- **门禁**：`--fast` 20/20 PASS。
- **任务 3（合入 main + 打 tag `v2.0.0-v5-verified`）**：待用户明确指示。
- **新 APK 注意**：`??` 修复在头显侧资产（text.png/json），**设备上的 APK 仍是旧资产**——需重新构建并安装（按红线等用户确认）。
- **任务 4/5/6**：按清单在新分支推进（NOT RUN 本轮）。

## 11. POST_DEVICE_TEST 后续轮次（2026-11-29）

- **任务 3 ✅（用户指示后执行）**：`v5-merge-test` fast-forward 合入 `main`（`a6c1006 → 9fc493b`，77 文件 8231+/262-），打 tag `v2.0.0-v5-verified`；未 push。下版本开发分支 `feat/foveation-and-scheduler-v2` 已自基线建立。
- **APK 交付 ✅/安装 ⏸**：含字库修复的 APK 已构建（包内 text.json 验证 2196 glyphs 含外围圍幅），构建完成时设备已断开——待重连后 `adb install -r`（沿用既定授权模式）。
- **任务 4.1 ✅ `f86c5a4`**：fps 阶梯扩展 96/144 档；S1b 顶格吸附泛化（原实现只对阶梯末档生效，插入 144 档后 120Hz 面板 117-119→120 的恢复静默失效——泛化修法同时修复两档）；core-tests 矩阵覆盖 60/72/80/90/96/120/144。全仓硬编码 Hz 排查：解码预算已是设备自适应（0.8×1000/maxFpsAtMaxRes），仅剩 `app.cpp` 的 72.f 默认刷新偏好（小项，UI 可改）。
- **待办（分支上继续）**：任务 4.2（注视点缓冲尺寸策略——条目 3 治本）→ 4.3（切档热更新——条目 1）→ 4.4（L7 回升——条目 2）→ 4.5（请求帧率自适应）→ 任务 5（眼动适配矩阵）→ 任务 6（通用性清单余项）。

## 12. A12/L7 协同决策实施（2026-11-29，用户批准后 `b850560`）

- **契约变更（用户批准动 A12）**：注视点激活时 `encodeScale` 钉死 1.0，L7 的解码减压不再"暂停注视点布局 + 均匀缩放回退"（旧路径：85% 均匀 2012² 的解码像素量反而高于注视点 1680²，会开解码墙倒车），改为**外围密度按 L7 深度向 floor 收紧**（85/67/50% → 走完到 `kFoveaPeripheryMin` 距离的 15/33/50%）——中心 1:1 保持、解码预算照样获得减压。
- **预算封顶手动值**：periphery 密度一律 `min(请求值, AutoPeriphery 预算解)`——解码墙是物理不是偏好；已低于预算的手动值原样尊重（新增断言）。`VrStreamConfig` 新增 `foveaPeriphery` 字段承载实际生效密度（vr_stream 元数据/日志/测试同源）。
- **A12 §1.3 重写**：旧断言"scale < 1.0 → 无 squeeze"改为"scale 钉死 + 布局用 config 自身解析的 periphery（3 参 EncodedSize）"；扫描全产品 0 失败。行为注记：新 96 档使 117/116 fps 的落点从 90 变 96（线速超配 1.30 → 1.22，更优）。
- **验证**：core-tests 全绿（A12 扫描 0 fail + case 2 改写后 PASS）、streamer-tests 全绿、`--full` 23/23。
- **待真机**：条目 4.2 全链路的用户体验验证（中心锐度 A/B + decodeMs 进预算）——设备就绪即可测。

## 13. 最终交付（2026-11-29，设置同步最终修复后重建）

- **最终产品提交**：`9eeb05f578a1468add1782f94ca32a50ec15dc98`；基线 `17b569b319f6fe2313225bff9855575b66fbc2b5`；分支 `feat/foveation-and-scheduler-v2`。文档收口提交另记，未 push、未合入 main。
- **最终门禁**：`python tools/run-offline-gates.py --full` = **23 passed / 0 failed / 0 skipped**；日志 `build/settings-sync-round19-full-gates-20261129.log`。
- **深度变异**：89/89 被杀（78 行为层、11 静态层），0 survivor、0 infrastructure error，逐字节恢复；汇总 `build/settings-sync-deep-red-final-20261129/mutations/summary.json`。
- **APK 重建**：Temurin JDK 17.0.20，Standard/Quest1 均 `--rerun-tasks --offline`；日志 `build/settings-sync-round19-standard-apk-20261129.log`、`build/settings-sync-round19-quest1-apk-20261129.log`。
- **PC 打包**：`build/settings-sync-round19-package-20261129.log`；未启动或安装产品 EXE。
- **独立产物校验**：`build/verify-final-artifacts-20261129.py` = PASS；锁定最终 HEAD，校验不可变重建哈希、`aapt2` 真实 AXML、`llvm-readelf` AArch64 ELF、完整 ZIP 条目/字节、内嵌 UI、暂存 EXE、Setup 与 APK 输出一致性。该旁路校验不表示独立审计 C-01 已修复。

| 产物 | 大小 | SHA-256 |
|---|---:|---|
| `dist\RinCast-2.0.0-Setup.exe` | 3,626,603 B | `11a4f512a1f66b3b301fb04ef219816d38593d753d6ab376edd45ba229a5e79c` |
| `dist\RinCast-2.0.0-debug.apk` | 36,217,849 B | `28873ef6d1ead4ce4c6dbad097e069c9cd7d6d0be1c3c302a24974eb249a2ba9` |
| `dist\RinCast-2.0.0-quest1-debug.apk` | 36,386,967 B | `b2f1c4f903c50db37e84769917551b18e47b4ebfc86e6b62a72395c8f4f91600` |
| `dist\RinCast-2.0.0-windows-x64.zip` | 1,546,218 B | `881d0faed726f78c916b6899df7db0dd73ee683bcf5036b47e2aa964f49580dd` |

P6 离线 LWW：重连时持久化 PC revision 更新者胜出，头显离线编辑可能丢失；已修复的同 PC applied/local-edit barrier 重启丢失是另一问题。独立审计 C-01 与 P-01 仍开放。下一步仅剩用户真机验收。
