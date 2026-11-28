# 提交分层与参数口径统一执行记录（2026-11-28 晚）

- **执行者**：ZCode（本会话），经用户授权（"按你的想法来"）执行
- **前置文档**：`SESSION_RECORD_20261128.md` §12（简要）、`AUDIT_VERIFICATION_AND_FIXES_20261128.md` §4（待办清单）
- **仓库**：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`
- **分支**：`v5-merge-test`（**`main` 未动，未 push**）
- **本文用途**：记录本轮三件事——工作树按功能边界拆分提交、三端参数口径统一、仓库整理；供后续 AI / 工程师接手

---

## 1. 提交分层（7 笔本地 commit）

### 1.1 分层方法（关键：字节级还原，不是主题分组）

工作树此前叠加了四层任务（用户 UI/foveation → v5 补丁 → 日志/加固 → 发版修复），其中 9 个文件被多层先后修改，无法按文件分组拆分。做法：

1. 当日早间的备份补丁 `merge-backup-20261128/worktree-diff-before-merge.patch`（用户 UI 脏树相对 HEAD 的完整 diff）**恰好可以干净 stage 到 HEAD**（`git apply --cached --check` PASS）→ 先提交为 **C1 UI 基线**，得到 v5 补丁的原 authoring base；
2. v5 补丁在该基线上 stage（`--check` 确认 PASS 后 `--cached` 应用）→ 提交为 **C2**，提交后 `git show --stat` 与审查记录的补丁规模 **646+/159- 逐字节吻合**，`server/security_audit_test.go`（v5 新增文件，此前处于 untracked 状态）一并 add；
3. 其余按功能边界成组提交（C3-C6），每笔前用 `git status` 核对文件清单。

### 1.2 提交清单

| Commit | 内容 | 文件数 |
|---|---|---|
| `6ba45ae` | UI/foveation WIP 基线（用户既有未提交工作，字节级来自备份补丁） | 15 |
| `82d0c2b` | v5 安全/稳定性补丁（SHA-256 `2d0cfda2…` 已验证） | 32（646+/159-） |
| `b4c81d2` | 头显日志链路 + 全开关审计日志 + 评审加固 + float 夹具修复 | 10 |
| `2be3f82` | 发版前修复：THROW STACK 诊断改环境变量门控、去重 `g_instance`、index.html 文案中性化 | 2 |
| `dc8a83e` | 6 份活跃文档入库 + 5 份被替代评审归档至 `docs/archive/` | 11 |
| `31c35c1` | 参数口径统一（`rc::bounds`，见第 2 节） | 5 |
| `9709935` | SESSION_RECORD 增补 §12 状态更新 | 1 |

提交后工作树**无未提交的跟踪文件改动**；`main` 分支与远端均未触碰（红线：push 需用户明确要求，且只允许 `new_origin`）。

## 2. 参数口径统一（`31c35c1`）

新增 `shared/include/rc/settings_bounds.h`（`rc::bounds` 命名空间）作为唯一事实源，三端消费：

| 参数 | 统一前 | 统一后 | 决策依据 |
|---|---|---|---|
| `foveaSize` | PC 钳制 [0.10,0.80] / PC UI [0.15,0.80] / 头显 [0.20,0.80] | **[0.20, 0.80] 全端** | 头显是注视点强制端，PC 侧低于 0.20 的值会被头显静默改掉（死区），以强制端为准 |
| `foveaPeriphery` | PC 钳制与头显 [0.25,0.80]，PC UI min 0.20 | **[0.25, 0.80] 全端** | 同上 |
| `vrBitrateMbps` 滑块 | UI 20-500，后端钳制 10-500 | **UI 10-500** | 放宽 UI 到后端钳制全区间，弱网用户可用更低码率；后端仍是强制点 |
| `desktopBitrateMbps` 滑块 | UI 10-150，后端 5-200 | **UI 5-200** | 同上 |
| 色彩增强映射 | 滑块 100% 只映射到 0.45/0.30，钳制上限 0.50/0.35 不可达 | **100% = 0.50/0.35** | 修复审计 P1 发现的"区间顶部不可达"；`settings.h` 注释中的 0.5/0.35 本就是设计上限 |

改动文件：`shared/include/rc/settings_bounds.h`（新）、PC `settings.cpp`、头显 `settings.cpp`、头显 `screens.cpp`（映射常量）、`pc/streamer/ui/index.html`（4 个滑块属性；HTML 无法引用 C++ 头，靠头文件注释约定手工同步）。

## 3. 仓库整理

- 根目录 13 份文档 → **6 份活跃**（HANDOFF / V5 REVIEW / TEST PLAN / SESSION_RECORD / REVIEW_FINDINGS / AUDIT_VERIFICATION）+ **5 份归档**至 `docs/archive/`（v1-v4 评审、CODE_REVIEW_QUESTIONS）。
- `dist/`（243 个历史测试包）**改名保留**为 `dist-old-20261128/`（未删除，可随时取回），下次打包输出全新 `dist/`。`build/` 与 `dist/` 均在 `.gitignore` 内，纯文件系统操作。

## 4. 验证证据（提交后全量复跑，全部 PASS）

| 检查项 | 结果 |
|---|---|
| PC `rincast-streamer` Release 重建 | PASS（`build-bounds-streamer.log`） |
| `rincast-streamer-tests` | PASS（`ALL STREAMER TESTS PASSED`） |
| Android Standard Debug 重建 | PASS（`BUILD SUCCESSFUL in 13s`，`build-bounds-standard.log`，无新警告） |
| `test-generation-contracts.py` | PASS |
| `test-setting-sync.py`（float 修复版） | PASS |
| `test-pc-video-settings.py` | PASS |
| `test-setting-intents.mjs`（覆盖 index.html 结构） | PASS |

## 5. 剩余待办（需要外部资源，按优先级）

1. **真机端到端验证**（等 PICO 4 连接）：装新 APK → 串流 → 验证 `logs/hmd-*.log` 链路（中文完好 / 跨轮换无缺段 / 重连无重复段）+ 新参数口径实际表现 → 之后才考虑合入 `main` 与打 tag。
2. **Win32 外壳/安装器 i18n**（审计 P0）：托盘/气泡/弹窗部分收敛在 `main.cpp`，可单独一笔；安装器独立。
3. **开发者开关收纳**（`foveaDebug`/`compatPlainOpenXr`）：需 UI 设计定稿；screens.cpp 属用户 UI 工作区。
4. **正式签名**：等 Android keystore / Windows 证书，接入 `scripts/build-all.ps1` 走 `assembleStandardRelease`。

## 6. 给下一个 AI 的提示

- **参数范围一律引用 `rc::bounds`**，不要在钳制逻辑或滑块属性里硬编码数字；改 `index.html` 滑块时记得头文件注释里的手工同步约定。
- 复现异常栈诊断：设环境变量 `RINCAST_DIAG_THROW_STACK=1`（默认已关）。
- 提交分层方法（备份补丁 + `git apply --cached` 两段式）在 §1.1，下次遇到多层叠加工作树可复用。
- `dist-old-20261128/` 是历史包存档，不要把它当作当前构建输出。
- 未 push；合入 `main` / 打 tag 必须等真机验证通过且用户明确指示。

---

## 7. 更正记录（2026-11-28 晚，提交 `40fee1e`）

外部评审在核对 `31c35c1` 时发现一处**本记录第 2 节引入的真实 UI 回归**和一处漏改，均已核实属实并修复：

1. **`pct-auto` 滑块语义误读（回归，已修复）**：`app.js` 的 `rangeText`/提交路径都会把 `<= data-auto-floor + 0.005` 的最左格映射为 0（Auto），因此 HTML 的 `min`/`data-auto-floor` 必须比最小合法手工值**低一个步长（0.05）**——与头显 VR 条（0.15 格作为 0.20..0.80 的 Auto 档）同一机制。第 2 节把 HTML floor 直接抬到 bounds 本身（0.20/0.25），导致 20%/25% 两档被吞成 Auto、合法的 0.20/0.25 配置回显为"自动"。已回退为 `0.15`/`0.20`，并在 `settings_bounds.h` 注释中固化该约定。
2. **`client_session.cpp` 漏改（已补）**：`ApplyClientInfo` 接收头显注视点参数处仍硬编码 `0.10f/0.25f`，已替换为 `rc::bounds::` 常量——单一事实源至此完整。
3. **连带发现**：`test-setting-sync.py` 的 CPU harness 会把 `ApplyClientInfo` 代码块重新发射进编译环境，`rc::bounds` 引入后 harness 缺 include 而失败——已给 harness 加上 `rc/settings_bounds.h`。此失败恰是门禁体系在正确工作：harness 现在编译的是真实产品代码块。

**教训**：改 UI 数值属性前必须先读消费端语义（`app.js` 对 `data-unit`/`data-auto-floor` 的处理），不能只看属性名望文生义；三端统一时"范围"与"滑块刻度"是两个概念，后者要为 Auto 档留位。

修复后复跑：PC streamer 构建+测试、setting-sync（含修复后的 harness）、gen-contracts、pc-video-settings、intents 全部 PASS。当前分支共 8 笔 commit。
