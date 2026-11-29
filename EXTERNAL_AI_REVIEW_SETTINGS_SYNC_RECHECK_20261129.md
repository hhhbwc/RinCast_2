# RinCast 设置同步修复复审：外部 AI 审查包（2026-11-29）

> **历史审查输入，已被最终交付报告取代。** 本文保留当时的问题、复现与审查边界，不代表当前工作树状态。当前结论、修复证据与最终产物哈希以 `REVIEW_REPORT_SETTINGS_SYNC_AND_GATES_20261129.md` 为准。

## 0. 审查结论

**Verdict: Request changes（请求修改，暂不建议合并或作为最终验收版）。**

- 基础五键 PC → headset 的所有权、revision、内存镜像，以及 headset → PC 的 UI 映射和持久化已通过静态复核、生产方法 CPU harness 和两组受控变异验证；**这不代表并发与重连合同成立**。
- 独立对抗复审新增并复现 **2 个 Critical**：接收时给旧快照盖新 revision，导致跨方向在途消息回滚 PC 编辑；重连丢失 ownership/revision，导致头显旧快照覆盖断连期间的新 PC 保存值。
- WebUI 还有 **2 个 Required**：接管结束后不恢复 PC 值（R1，真实 Chrome 复现）；PC-owned fovea 被误判为 headset-owned 并禁用（R4，真实 Chrome 复现）。
- **Required R3（HEAD 既有路径，非本轮新增回归）**：PC 音频开关只到头显设置存储，不即时启停实际 audio/mic runtime，违反五键即时同步合同。
- Required R2 是文档准确性问题；另有测试可假绿（Optional）与 DOM 桩自指（Nit）。
- 现有 `--full` 的 **23/23 PASS 是真实结果，但不足以批准本候选**：它没有覆盖上述恢复、乱序、重连、ownership 区分和头显音频 runtime 路径。旧报告“根因 1-4 已全部修通”的表述过强，应以本文复审结论为准。
- 本次复审**没有修改生产代码**；变异测试修改过源码，但均在 `finally` 中逐字节恢复。新增反证只使用 `build/` 下的临时探针。未 commit、未 push、未启动或安装产品 EXE、未安装 APK。

请外部 AI 独立判断以下 Required 项是否成立，并重点审查 Appendix A 的后端并发/ownership 语义，不要只复述测试通过。

---

## 1. 审查对象与边界

### 1.1 仓库状态

- 仓库：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`
- 分支：`feat/foveation-and-scheduler-v2`
- HEAD：`c2d844cd7cbfdb8d736fb26f52305527dfa40eb8`
- 审查基线：工作树有 8 个已修改文件，约 `295 insertions / 87 deletions`；本文为复审新增文件。
- 5 个代码/测试文件：
  - `pc/streamer/src/session/client_session.cpp`
  - `pc/streamer/ui/app.js`
  - `tools/test-setting-sync.py`
  - `tools/test-setting-intents.mjs`
  - `tools/test-setting-browser.mjs`
- 3 个文档文件：
  - `HANDOFF_V2_SESSION_END_20261129.md`
  - `OFFLINE_TOOLS_EXECUTION_20261128.md`
  - `REVIEW_REPORT_SETTINGS_SYNC_AND_GATES_20261129.md`

取得完整 diff：

```bash
git -C "C:/Users/wzy/.zcode/workspace/draft-f4c11c48-5ad3-4301-ac42-79f775847197/RinCast" diff -- \
  pc/streamer/src/session/client_session.cpp \
  pc/streamer/ui/app.js \
  tools/test-setting-sync.py \
  tools/test-setting-intents.mjs \
  tools/test-setting-browser.mjs
```

### 1.2 合同 / 不可破坏约束

1. PC UI 键 `foveatedEncoding` 必须映射为 wire/headset 键 `gazeFoveation`；反向 UI 回填必须映射回 `foveatedEncoding`。
2. 五个扩展键必须双向同步并正确记录所有权：
   - `gazeFoveation`
   - `foveaSize`
   - `foveaPeriphery`
   - `streamAudio`
   - `micPassthrough`
3. `m_ownedSettings.count(key)` 表示 PC 当前仍拥有该键；headset-owned 且值变化时才采纳持久化。
4. `_pcRevisions` 必须阻止排队较早的头显快照回滚较新的 PC 编辑。
5. `foveaSize = 0.0f`、`foveaPeriphery = 0.0f` 的 Auto 语义不得改变。
6. 冻结项不得修改：`kProtocolVersion == 3`、`VrFrameMetadata`、`queue_guard.h`、`ClassifyBottleneck`、`rc::synced::kAll`。应用层 `kSessionSyncedKeys` 的扩展合法。
7. 用户操作红线：不动 `main`，不 push，不自动运行/安装 PC EXE，APK 安装须逐次确认。

---

## 2. Required finding R1：头显接管结束后，PC 滑块值没有恢复

### 2.1 位置

- `pc/streamer/ui/app.js:105-112`：`stats` 只更新 `state.session` 并调用 `renderDependents()`，不调用 `bindSettings()`。
- `pc/streamer/ui/app.js:805-812`：headset 接管码率时写入 `brInput.value`，没有 else 恢复分支。
- `pc/streamer/ui/app.js:851-867`：headset fovea 生效时写入两个 input，没有 else 恢复分支。
- `pc/streamer/ui/app.js:180-190`：`bindSettings()` 才会从 `state.settings` 恢复控件。
- `pc/streamer/ui/app.js:1166-1178`：只有 `renderAll()` 调用 `bindSettings()`。

### 2.2 精确复现

使用 `tools/test-setting-browser.mjs` 的同一真实 Chrome 夹具和生产页面：

1. PC 设置：
   - `pcBitrateWins = false`
   - `vrBitrateMbps = 100`
   - `foveaSize = 0.20`
   - `foveaPeriphery = 0.25`
2. 头显生效状态：
   - `headsetBitrateMbps = 123`
   - `headsetFoveaEffective = true`
   - `headsetFoveaSize = 0.35`
   - `headsetFoveaPeriphery = 0.45`
3. 确认禁用控件显示头显有效值。
4. 仅发送一条 `stats`，将头显状态改为：
   - `headsetBitrateMbps = 0`
   - `headsetFoveaEffective = false`
   - `headsetFoveaSize = 0`
   - `headsetFoveaPeriphery = 0`
5. 不发送新的 `state`，不刷新页面。

真实 Chrome 实测（探针退出码 1，属于预期 RED）：

```json
{
  "bitrateDisabled": false,
  "bitrateValue": "120",
  "bitrateText": "100 Mbps",
  "sizeDisabled": false,
  "sizeValue": "0.35",
  "sizeText": "35%",
  "peripheryDisabled": false,
  "peripheryValue": "0.45",
  "peripheryText": "45%"
}
```

期望值：

```json
{
  "bitrateDisabled": false,
  "bitrateValue": "100",
  "bitrateText": "100 Mbps",
  "sizeDisabled": false,
  "sizeValue": "0.2",
  "sizeText": "20%",
  "peripheryDisabled": false,
  "peripheryValue": "0.25",
  "peripheryText": "25%"
}
```

说明：码率 input 的 `step=10`，所以头显 `123 Mbps` 在滑块上吸附为 `120`；output/aria 仍精确显示 `123 Mbps`。接管结束后 output 已恢复为 `100 Mbps`，但 input、fill、fovea output 均未恢复，形成自相矛盾的控件状态。

### 2.3 根因与影响

- 新增写入分支只处理 `fromHeadset === true` / `hFovea* > 0.01`，没有处理状态退出。
- `renderDependents()` 会重新启用控件并更新码率 output，但不会从 `state.settings` 重写 input。
- 结果是 UI 显示已恢复控制权，却继续把头显旧值当成 PC 值；标签、ARIA 和滑块位置也可能不一致。用户随后操作滑块时存在把头显旧值重新提交为 PC 设置的风险。
- 该问题位于候选版本新增的临时覆盖逻辑中。基线没有写入头显值，因此不会产生同一种“先覆盖、后不恢复”的候选回归。

### 2.4 测试缺口

- `tools/test-setting-intents.mjs:212-239` 只断言接管时禁用并显示头显值，以及重新启用；没有断言重新启用后的值。
- `tools/test-setting-browser.mjs:259-295` 只覆盖接管开始，没有覆盖 `stats` 导致接管结束的状态切换。
- 所以现有测试全绿与 R1 同时成立，二者不矛盾。

### 2.5 修复验收标准

1. 接管开始：input/output/aria/fill 显示头显有效值。
2. 接管结束且只来 `stats`：三个 input、output、aria、fill 恢复 PC 设置/Auto 显示。
3. 正在聚焦或编辑的控件不得被后台 `stats` 抢写。
4. Node intents 增加“开始 → 结束”状态迁移断言；真实 Chrome 增加同样断言。
5. 修复后重跑 `python tools/run-offline-gates.py --full`。因为 `app.js` 会变化，现有 Setup/ZIP 哈希不能继续作为修复后交付证据，需重新打包并更新 SHA-256。

实现方向由审查者判断：可以在 `renderDependents()` 内为每个覆盖控件计算“当前显示值”并统一写回，也可以评估在 `stats` 路径调用 `bindSettings()`；后者必须检查聚焦控件保护和是否带来不必要的全表单重绑。

---

## 3. Required finding R2：旧报告的 Auto floor 表述与代码不一致

位置：`REVIEW_REPORT_SETTINGS_SYNC_AND_GATES_20261129.md:47`

原文：

> `0.0f` 或低于 Auto floor 的值不触发头显覆盖，Auto 语义保持不变。

实际代码：

- `app.js:851-867` 的判断阈值是 `> 0.01`，不是 Auto floor `0.15 / 0.20`。
- `client_session.cpp:1007-1014` 对 `> 0.01f` 的头显值先 clamp 到 bounds，再写入 `m_settings`。
- 因此 `0.0f` / `<= 0.01f` 不触发覆盖；`0.05f` 这类低于 UI floor 的正值会先被 clamp 到 floor，然后仍可能触发覆盖并显示 Auto 档。

这不等于已证明产品行为错误，但文档对代码行为的描述不准确。请外部 AI 确认期望语义，并将文档改成与真实阈值一致，或指出代码确实需要改。

同时，“§7 根因 1-4 已全部修通”应改为“后端五键路径和接管开始回显已验证；接管结束恢复路径在复审中发现缺陷，待修复”。不得用 23/23 门禁覆盖这个反证。

---

## 4. 已完成的验证证据

### 4.1 当前树针对性测试（变异恢复后重跑）

```text
python tools/test-setting-sync.py --out build/review-setting-sync-current.json
status=PASS
round7StaticGuards=PASS
concurrentSaveReport=PASS
kind=production-method CPU harness; streams/store stubbed
```

```text
node --experimental-vm-modules tools/test-setting-intents.mjs build/review-setting-intents-current.json
status=PASS
evidence=actual app.js/i18n.js module import; DOM and native bridge stubbed, no browser/video verification
```

### 4.2 受控变异：关键测试是否真的能抓住回归

| 变异 | 命令 | 结果 |
|---|---|---|
| 将 `if (changed.contains("foveaSize")) m_settings.foveaSize = s.foveaSize;` 改为 `if (false && ...)` | `python tools/test-setting-sync.py --out build/review-mutation-setting-sync.json` | exit 1，`FAIL: PC settings did not mirror into StreamSettings`，预期 RED |
| 删除 `brInput.value = String(session.headsetBitrateMbps);` | `node --experimental-vm-modules tools/test-setting-intents.mjs` | exit 1，`'1' !== '123'`，预期 RED |

每次均在 `finally` 中恢复原字节，并用 SHA-256 比对确认恢复。第一次后端命令曾漏写必需的 `--out`，产生的是 CLI usage error，**不计作有效变异 RED**；上表是修正命令后的有效结果。

### 4.3 既有全量门禁

- 执行时间：2026-11-29 10:03:17 +08:00
- 命令：`python tools/run-offline-gates.py --full`
- 结果：`23 passed, 0 failed, 0 skipped`
- 汇总：`build/gate-out/offline-gates-summary.json`
  - SHA-256：`5c179b03c4712ef8d1a54c7a8fa6a2106844f9b8aeb0f07cc47e9919b36f2ff4`
- 日志：`build/settings-sync-full-gates-final.log`
  - SHA-256：`bf8b541c5a694ee400c7a8cdbd79cecc4f1730f801efa73eed68b466bc1f8e34`
- 该结果早于本次 R1 恢复路径探针；门禁没有对应断言，不能据此驳回 R1。

### 4.4 既有构建产物（仅证明修复前候选已构建，不证明 R1 已修）

| 产物 | 大小 | SHA-256 |
|---|---:|---|
| `dist/RinCast-2.0.0-Setup.exe` | 3,570,789 B | `3d180644c2a3e72d79f20131469ae7d09bc8c0c3b6999131c0f8a243d8162d9a` |
| `dist/RinCast.apk` | 36,195,661 B | `501f9c55d3bf62f7cd8603d084ced413afca82e542177d5b8b68a6e087da111d` |
| `dist/RinCast-2.0.0-debug.apk` | 36,195,661 B | `501f9c55d3bf62f7cd8603d084ced413afca82e542177d5b8b68a6e087da111d` |
| `dist/RinCast-2.0.0-quest1-debug.apk` | 36,364,771 B | `9bc24020cda65dfd89dc98c045f64e3ac77b69cd7b687c83fc8d589404a711b6` |
| `dist/RinCast-2.0.0-windows-x64.zip` | 1,523,115 B | `ee241e49605bca4bc5cb9b1de5a55696d47163d068ea7dc7db45549b4af0c8f7` |

### 4.5 验证边界

- CPU harness 使用生产方法，但 stream、连接和 SettingsStore 外部边界为 stub；它不证明真实网络发送或设备行为。
- `OnSettingsChanged()` 测试证明 `_serverInfo` 入队；真实 `SendServerInfo()`/头显接收仍依赖代码链审查和真机验收。
- Node fixture 不证明浏览器 range clamp、焦点或布局。
- 真实 Chrome 使用生产页面，但原生 bridge、`stats` 和设置状态仍是 fixture；不证明真机视频、编码器、音频或设备同步。
- 未运行或安装 PC EXE；未执行 `adb install`；未做本轮真机五键验收。

---

## 5. 请外部 AI 重点回答的问题

1. C1 的接收时盖章是否确实破坏跨方向在途旧快照？headset 回传 applied revision 与 PC ACK 前冻结 ownership，哪种方案更符合现有协议？
2. C2 的重连合并应持久化 per-device ownership/revision，还是采用初期 PC-saved-wins？首次连接与 headset-owned 值如何避免被误覆盖？
3. R3 虽为 HEAD 既有路径，是否应作为本轮五键“即时生效”合同的阻塞项？无回传 runtime apply 的最小边界是什么？
4. R4 是否应通过显式 per-key ownership 修复？`headsetFoveaEffective` 能否继续作为只读画质状态而与控制权分离？
5. R1 是否成立？最小且不破坏焦点编辑的恢复修复应放在 `renderDependents()` 还是 `stats` 路径？
6. `SyncedSettingsForUi()` 以 SettingsStore 快照为底、仅对 headset-owned 键覆盖 `m_settings`，在首次连接、断连重连、PC 新编辑和旧快照乱序下是否始终一致？
7. `ApplyClientInfo()` 的 revision 过滤与 `OnControl()` 的 `_pcRevisions` 注入，在 `Enqueue()` 合并多条 `kUpdateSettings` 后是否仍保持逐键正确？
8. `AdoptHeadsetOwnedSettings()` 对五键的 ownership + diff 判断是否会把首次连接时头显默认值误当成用户选择并持久化？这是设计语义还是缺陷？
9. fovea 的 `> 0.01` 阈值、bounds clamp 和 UI Auto floor 组合是否符合预期？R2 应改文档还是改代码？
10. 现有测试是否还缺少 ownership 返回 PC、同值新意图、跨键乱序或真实 `SendServerInfo()` 的覆盖？O1/N1 的假绿风险应如何消除？
11. 是否还有未被 harness 捕获的锁顺序、生命周期或 JSON 类型边界问题？

请按 `Critical / Required / Optional / Nit` 给出结论，并为每个问题提供 `file:line`、触发条件和可执行验证方法。若推翻 R1，请给出真实 Chrome 恢复路径的实测证据，而不是仅引用 23/23。

---

## 6. 独立对抗复审新增发现（已逐条核对）

本章来自独立只读审查，但结论已经过主会话复核；C1/C2/R4 另有可执行 RED 探针，R3 为源码调用链证明。没有把子代理结论直接当成事实。

### 6.1 Critical C1：接收时 revision 盖章让跨方向在途旧快照回滚 PC 编辑

**位置**

- `pc/streamer/src/session/client_session.cpp:391-399`：`OnControl()` 删除头显带来的 `_pcRevisions`，并在接收时写入当前 `m_pcKeyRevisions`。
- `client_session.cpp:990-1000`：`ApplyClientInfo()` 以 `theirs >= current` 作为接受条件。
- `client_session.cpp:1033-1038`：接受后，旧值若不同于 PC-owned 值，就删除 PC ownership。

**触发序列**

1. PC 将 `gazeFoveation` 从 `true` 改为 `false`，`m_pcKeyRevisions["gazeFoveation"] = N`；`_serverInfo` 尚未到达头显。
2. 头显先发出基于旧值 `true` 的快照；该快照排队/在途。
3. PC 已完成步骤 1 后，这条旧快照才到达 PC。
4. `OnControl()` 把它的 revision 从发送时旧值改写为当前 `N`。
5. `ApplyClientInfo()` 看到 `N >= N`，接受旧 `true`，删除 PC ownership；`AdoptHeadsetOwnedSettings()` 可将其持久化。

因此 revision 表示的是“PC 收到消息时的版本”，不是“头显快照所依据/已应用的版本”。现有过滤只能防“先入队、后处理”的同类竞态，防不住“发送早、接收晚”的跨方向竞态。

**可执行反证**

临时探针 `build/review-race-arrival-stamp.py` 编译当前生产 `ApplyClientInfo()` / `AdoptHeadsetOwnedSettings()` / `OwnSyncedSettings()`，构造旧快照后才执行 PC 编辑，并按 `OnControl()` 的实际规则把快照 revision 改成当前值：

```text
python build/review-race-arrival-stamp.py --out build/review-race-arrival-stamp-out
exit 1
FAIL: arrival-stamped stale snapshot rolled back newer PC edit
```

边界说明：该 CPU 探针没有走真实 socket，也没有直接调用 `OnControl()`；它精确模拟了 `OnControl()` 写入队列消息的 revision 结果。盖章位置本身由上述生产源码证明。

**修复方向与验收**

- 头显需要回传其实际已应用的 per-key PC revision，或 PC 在收到 ACK 前冻结 ownership；不能按到达时刻伪造快照版本。
- 增加“旧快照先发送、PC 后编辑、旧快照后到达”的测试，并覆盖 `Enqueue()` 合并后仍保留逐键发送时 revision。
- 修复后断言 ownership 不转移、`StreamSettings()` 不翻转、SettingsStore 不持久化旧值。
- 不要为此修改冻结的 `rc::synced::kAll`；应用层消息/键集可以扩展，但必须保持协议版本与冻结契约。

### 6.2 Critical C2：重连丢失 ownership/revision，旧头显快照覆盖断连期间的新 PC 保存值

**位置**

- `pc/streamer/src/session/client_session.h:210-214`：`m_ownedSettings`、`m_pcRevision`、`m_pcKeyRevisions` 都是会话成员。
- `client_session.cpp:184-200`：新会话从空 ownership、revision 0 开始；`hello.raw` 中的初始设置会直接进入 `ApplyClientInfo()`。
- `client_session.cpp:312-349`：新会话没有 PC ownership 屏障，头显值会与 SettingsStore 比较并被采纳。

**触发序列**

1. 旧会话中 PC 拥有 `foveaSize=0.35`、`foveaPeriphery=0.45`。
2. 断连期间 PC 保存新值。
3. 重连创建新 `ClientSession`，ownership/revision 全为零。
4. 头显初始快照仍为 `0.20/0.25`，revision 缺失按 0 处理。
5. 快照被接受，`AdoptHeadsetOwnedSettings()` 将 SettingsStore 从 `0.35/0.45` 改回旧值。

这直接违反“断连重连不弹回”的目标。仅持久化设置值而没有持久化“谁拥有、基于哪个 revision”，无法在重连时判断新旧。

**可执行反证**

```text
python build/review-race-reconnect.py --out build/review-race-reconnect-out
exit 1
FAIL: reconnect stale snapshot overwrote newer PC saved foveaSize
```

该探针使用生产 `ApplyClientInfo()` 与 `AdoptHeadsetOwnedSettings()`，外部 store 为 CPU stub。

**修复方向与验收**

- 按设备持久化 ownership/revision，或采用明确的“重连初期 PC-saved-wins”合并策略并重推 PC 设置；需要同时考虑首次连接与真正 headset-owned 设置，不能一律覆盖。
- 增加新建会话 + 已有 PC 保存值 + 旧头显初始快照的测试。
- 修复后断言 SettingsStore、UI 与 session 均保留较新 PC 值；头显真正拥有且更新的值仍能按明确策略采纳。

### 6.3 Required R3：PC 音频开关不驱动头显实际设备（HEAD 既有路径）

**位置**

- `headset/app/src/main/cpp/app/app.cpp:335-357`：`ApplyPcSettings()` 对 `streamAudio` / `micPassthrough` 只写 `m_settings` 并 `SaveSettings()`。
- `app.cpp:1197-1203`：PC `_serverInfo` 只调用 `ApplyPcSettings()`，不调用 runtime apply。
- `app.cpp:927-965`：audio/mic 的实际 Start 发生在连接进入 Desktop 时。
- `app.cpp:359-375`：本地 `ApplyStreamSettings()` 才会按 mic 设置 Start/Stop；它还会回传设置，不能原样直接用于 PC 推送路径。
- `app.cpp:1617-1625`：后台恢复只恢复 mic，不修复 `streamAudio`。

**影响**

- 连接时 `streamAudio=false`，PC 后改 `true`：设置值变了，但实际 audio 不启动，直到重连或另一条本地 apply 路径。
- 连接时 `micPassthrough=true`，PC 后改 `false`：mic 仍继续采集/发送。
- 这是 HEAD 既有路径，不是本轮五文件 diff 新增的回归；但用户合同要求五键双向同步且“即时生效”，因此仍阻塞本候选验收。

**修复方向与验收**

抽出“不回传”的 runtime apply，在 `ApplyPcSettings()` 后按 connected 状态执行 audio/mic Start/Stop；避免调用会发送 `kUpdateSettings` 的本地 UI 路径而形成回环。需要头显真机或可执行 headset harness 证明 true→false / false→true 的 runtime 状态，而不只是 JSON 值。

本次只有静态调用链证据，**没有声称已在真机复现 R3**。

### 6.4 Required R4：PC-owned fovea 被 UI 误判为 headset-owned

**位置**

- `client_session.cpp:1181-1182`：PC 编辑后把 `foveaSize` / `foveaPeriphery` 镜像进 `m_settings`。
- `client_session.cpp:1941-1943`：`StatusJson()` 把 `m_settings` 的值报成 `headsetFoveaSize` / `headsetFoveaPeriphery`，并用当前 VR config 是否 foveated 报 `headsetFoveaEffective`。
- `stream/stream_config.h:146-165`：PC 手动 fovea 值会生成非零 `foveatedEyeWidth/Height`，因此 `headsetFoveaEffective=true`。
- `pc/streamer/ui/app.js:851-867`：UI 仅凭 effective + 数值非零就禁用滑块，没有查询该键 ownership。

**触发**

PC 自己设置 `foveaSize=0.35`、`foveaPeriphery=0.45` 并重建流后，effective 为 true，上报值也是 `.35/.45`；UI 将它们当成头显值，禁用两个 PC 滑块。下一拍 `stats` 仍会维持禁用，用户难以把控制权改回来。

**真实 Chrome 反证**

`build/review-ui-pc-ownership.mjs` 使用未修改的生产 HTML/CSS/JS，只把 fixture 设置为“PC 值与 effective 值相同”：

```text
PC_OWNED_FOVEA_PROBE {"sizeDisabled":true,"peripheryDisabled":true}
AssertionError: PC-owned fovea controls were disabled as headset-owned
exit 1
```

期望为两个 `disabled=false`。该测试证明生产 UI 的 ownership 判断缺陷；后端“PC 编辑会镜像并生成 effective config”由上述源码链证明，fixture 不等于真机视频验收。

**修复方向与验收**

显式暴露 per-key PC ownership（或 headset-owned 标记），仅在 headset-owned 时禁用和回填；foveated 是否生效与控制权必须分开。增加“PC 手动值 → effective=true → stats 多次刷新仍可编辑”的真实 Chrome 断言，并保留真正 headset-owned 时禁用/回显的断言。

### 6.5 Optional O1：同步 harness 可假绿

- `tools/test-setting-sync.py:68-80,162-167` 手写 `kSessionSyncedKeys` 与 `Settings::ToJson` 副本；生产漏键/映射错误时，stub 仍可全绿。
- `test-setting-sync.py:285-310` 的“旧快照”在 PC 编辑前就构造为 revision 0，未模拟 `OnControl()` 接收时改盖新 revision，因此捕获不到 C1。
- 没有新会话重连、headset audio runtime、PC-owned effective fovea 用例。

建议抽取或编译生产键集/序列化定义，并优先补 C1/C2/R3/R4 的行为测试；不要只增加更多静态字符串断言。

### 6.6 Nit N1：Node DOM 桩的 input/output 自指

- `tools/test-setting-intents.mjs:37-58` 的 `querySelector()` 永远返回自身，使 label 的 input/output 成为同一对象。
- `test-setting-intents.mjs:232-235` 断言 `input.textContent`，而真实标签在 `output`（`pc/streamer/ui/index.html:160,164`）。
- 这不会推翻真实 Chrome 的 R1/R4，但 Node 断言固化了错误 DOM 结构，可能漏掉 output 未更新的回归。应使用独立 input/output 节点并断言真实 output。

---

## 7. Appendix A：5 个代码/测试文件完整 diff

以下为本次审查的工作树 diff，未包含文档 diff。文本与当前 Git diff 按原输出编码（GBK）解码后逐字符一致；`client_session.cpp` 的既有中文注释含 GBK 字节，本 Markdown 以 UTF-8 呈现。若据此生成可应用补丁，必须保留源码原编码，不能把整文件当 UTF-8 重写。

```diff
diff --git a/pc/streamer/src/session/client_session.cpp b/pc/streamer/src/session/client_session.cpp
index d5b055f..b1d61ee 100644
--- a/pc/streamer/src/session/client_session.cpp
+++ b/pc/streamer/src/session/client_session.cpp
@@ -294,21 +294,13 @@ json ClientSession::SyncedSettingsForUi() {
     out[rc::synced::kAdaptiveBitrate] = s.adaptiveBitrate;
     out[rc::synced::kDesktopFps] = s.desktopFps;
     out[rc::synced::kStreamProfile] = s.streamProfile;
-    for (const char* key : rc::synced::kAll) {
-        if (std::string(key) == rc::synced::kStreamProfile) continue;  // A86: tuner-only, not a headset pick
-        if (m_ownedSettings.count(key)) continue;  // PC still owns it
+    for (const char* key : kSessionSyncedKeys) {
+        if (m_ownedSettings.count(key)) continue;
         if (std::string(key) == rc::synced::kCodec) out[key] = m_settings.codec;
         else if (std::string(key) == rc::synced::kTenBit) out[key] = m_settings.tenBit;
         else if (std::string(key) == rc::synced::kAdaptiveBitrate) out[key] = m_settings.adaptiveBitrate;
         else if (std::string(key) == rc::synced::kDesktopFps) out[key] = m_settings.desktopFps;
-    }
-    // 搂7 鏍瑰洜 4: headset-owned foveation/fovea/audio values ride to the PC UI so the
-    // greyed controls display the ACTUAL effective values instead of stale PC ones.
-    static constexpr const char* kHeadsetEchoKeys[] = {"gazeFoveation", "foveaSize",
-                                                       "foveaPeriphery", "streamAudio", "micPassthrough"};
-    for (const char* key : kHeadsetEchoKeys) {
-        if (m_ownedSettings.count(key)) continue;  // PC still owns it
-        if (std::string(key) == "gazeFoveation") out["foveatedEncoding"] = m_settings.gazeFoveation;
+        else if (std::string(key) == "gazeFoveation") out["foveatedEncoding"] = m_settings.gazeFoveation;
         else if (std::string(key) == "foveaSize") out[key] = m_settings.foveaSize;
         else if (std::string(key) == "foveaPeriphery") out[key] = m_settings.foveaPeriphery;
         else if (std::string(key) == "streamAudio") out[key] = m_settings.streamAudio;
@@ -326,21 +318,33 @@ bool ClientSession::AdoptHeadsetOwnedSettings() {
     // slider became the tuner's floor; both sliders are gone now, so a value a
     // headset still sends is IGNORED - never adopted. Adaptive bitrate keeps the
     // pre-A86 rule untouched.
-    // 搂7 鏍瑰洜 3: codec/tenBit/desktopFps are headset-owned synced keys too - persist
-    // them the same way, so a disconnect no longer snaps the PC UI back to stale
-    // saved values.
     const bool adaptiveDiff = !m_ownedSettings.count(rc::synced::kAdaptiveBitrate) &&
                               pc.adaptiveBitrate != m_settings.adaptiveBitrate;
     const bool codecDiff = !m_ownedSettings.count(rc::synced::kCodec) && pc.codec != m_settings.codec;
     const bool tenBitDiff = !m_ownedSettings.count(rc::synced::kTenBit) && pc.tenBit != m_settings.tenBit;
     const bool desktopFpsDiff = !m_ownedSettings.count(rc::synced::kDesktopFps) &&
                                 pc.desktopFps != m_settings.desktopFps;
-    if (!adaptiveDiff && !codecDiff && !tenBitDiff && !desktopFpsDiff) return false;
+    const bool foveatedDiff = !m_ownedSettings.count("gazeFoveation") &&
+                              pc.foveatedEncoding != m_settings.gazeFoveation;
+    const bool foveaSizeDiff = !m_ownedSettings.count("foveaSize") && pc.foveaSize != m_settings.foveaSize;
+    const bool foveaPeripheryDiff = !m_ownedSettings.count("foveaPeriphery") &&
+                                   pc.foveaPeriphery != m_settings.foveaPeriphery;
+    const bool streamAudioDiff = !m_ownedSettings.count("streamAudio") && pc.streamAudio != m_settings.streamAudio;
+    const bool micPassthroughDiff = !m_ownedSettings.count("micPassthrough") &&
+                                    pc.micPassthrough != m_settings.micPassthrough;
+    if (!adaptiveDiff && !codecDiff && !tenBitDiff && !desktopFpsDiff && !foveatedDiff && !foveaSizeDiff &&
+        !foveaPeripheryDiff && !streamAudioDiff && !micPassthroughDiff)
+        return false;
     SettingsStore::Get().Update([&](Settings& s) {
         if (adaptiveDiff) s.adaptiveBitrate = m_settings.adaptiveBitrate;
         if (codecDiff) s.codec = m_settings.codec;
         if (tenBitDiff) s.tenBit = m_settings.tenBit;
         if (desktopFpsDiff) s.desktopFps = m_settings.desktopFps;
+        if (foveatedDiff) s.foveatedEncoding = m_settings.gazeFoveation;
+        if (foveaSizeDiff) s.foveaSize = m_settings.foveaSize;
+        if (foveaPeripheryDiff) s.foveaPeriphery = m_settings.foveaPeriphery;
+        if (streamAudioDiff) s.streamAudio = m_settings.streamAudio;
+        if (micPassthroughDiff) s.micPassthrough = m_settings.micPassthrough;
     });
     return true;
 }
@@ -390,7 +394,7 @@ void ClientSession::OnControl(const std::string& text) {
         if (!m["settings"].is_object()) return;
         std::lock_guard lock(m_mutex);
         m["_pcRevisions"] = json::object();
-        for (const char* key : rc::synced::kAll)
+        for (const char* key : kSessionSyncedKeys)
             if (m["settings"].contains(key)) m["_pcRevisions"][key] = m_pcKeyRevisions[key];
     }
     Enqueue(std::move(m));
@@ -987,7 +991,7 @@ void ClientSession::ApplyClientInfo(const json& m) {
         json s = *info;
         const json& revisions = ObjectField(m, "_pcRevisions");
         // A headset snapshot queued before a PC edit must not undo that edit later.
-        for (const char* key : rc::synced::kAll) {
+        for (const char* key : kSessionSyncedKeys) {
             const auto rev = revisions.find(key);
             // Compared as a double so an absurd revision cannot overflow a cast: any value at
             // least the PC's means "the headset's copy is newer", which is what the number says.
@@ -1174,6 +1178,8 @@ void ClientSession::OwnSyncedSettings(const json& changed, const std::function<v
     // reflects adopted values without waiting for the store round-trip.
     if (changed.contains("streamAudio")) m_settings.streamAudio = s.streamAudio;
     if (changed.contains("micPassthrough")) m_settings.micPassthrough = s.micPassthrough;
+    if (changed.contains("foveaSize")) m_settings.foveaSize = s.foveaSize;
+    if (changed.contains("foveaPeriphery")) m_settings.foveaPeriphery = s.foveaPeriphery;
     if (changed.contains(rc::synced::kCodec)) m_settings.codec = s.codec;
     if (changed.contains(rc::synced::kTenBit)) m_settings.tenBit = s.tenBit;
     if (changed.contains(rc::synced::kAdaptiveBitrate)) m_settings.adaptiveBitrate = s.adaptiveBitrate;
diff --git a/pc/streamer/ui/app.js b/pc/streamer/ui/app.js
index 6136262..04d1a11 100644
--- a/pc/streamer/ui/app.js
+++ b/pc/streamer/ui/app.js
@@ -806,6 +806,8 @@ function renderDependents() {
     const brInput = $("#vrBitrateBar input");
     const lo = Number(brInput.min) || 10;
     const hi = Number(brInput.max) || 500;
+    brInput.value = String(session.headsetBitrateMbps);
+    brInput.setAttribute("aria-valuetext", $("#vrBitrateBar output").textContent);
     brInput.style.setProperty("--fill", `${((session.headsetBitrateMbps - lo) / (hi - lo)) * 100}%`);
   }
   const codec = session?.headsetCodec && session.headsetCodec !== "auto" ? session.headsetCodec : "";
@@ -853,6 +855,16 @@ function renderDependents() {
   if (hFoveaBadge) hFoveaBadge.hidden = !(hFoveaSize > 0.01 || hFoveaPeriph > 0.01);
   setOff($("#foveaSizeBar"), hFoveaSize > 0.01);
   setOff($("#foveaPeripheryBar"), hFoveaPeriph > 0.01);
+  if (hFoveaSize > 0.01) {
+    const input = $("#foveaSizeBar input");
+    input.value = String(hFoveaSize);
+    updateRangeLabel(input);
+  }
+  if (hFoveaPeriph > 0.01) {
+    const input = $("#foveaPeripheryBar input");
+    input.value = String(hFoveaPeriph);
+    updateRangeLabel(input);
+  }
   renderOscEyeStatus();
   // Two-pass is the user's own switch. A profile no longer forces it on (the old
   // Best-picture behaviour surprised users who had left it off), so the checkbox
diff --git a/tools/test-setting-browser.mjs b/tools/test-setting-browser.mjs
index 642e541..9984099 100644
--- a/tools/test-setting-browser.mjs
+++ b/tools/test-setting-browser.mjs
@@ -256,6 +256,44 @@ try {
     check(old ? 'baseline_20_real_clicks' : 'candidate_20_real_clicks_last_intent', { clicks: 20, ms, inflightRequests: count, totalRequests: await js('__bridge.changes().length') });
   }

+  await fresh(false);
+  await js(`__bridge.state(
+    { pcBitrateWins: false, vrBitrateMbps: 100, foveaSize: 0.20, foveaPeriphery: 0.25 },
+    { headsetBitrateMbps: 123, headsetFoveaEffective: true, headsetFoveaSize: 0.35, headsetFoveaPeriphery: 0.45 },
+  )`);
+  await wait(80);
+  const headsetEcho = await js(`(() => {
+    const bitrate = document.querySelector('#vrBitrateBar');
+    const size = document.querySelector('#foveaSizeBar');
+    const periphery = document.querySelector('#foveaPeripheryBar');
+    return {
+      bitrateDisabled: bitrate.querySelector('input').disabled,
+      bitrateValue: bitrate.querySelector('input').value,
+      bitrateText: bitrate.querySelector('output').textContent,
+      bitrateAria: bitrate.querySelector('input').getAttribute('aria-valuetext'),
+      sizeDisabled: size.querySelector('input').disabled,
+      sizeValue: size.querySelector('input').value,
+      sizeText: size.querySelector('output').textContent,
+      peripheryDisabled: periphery.querySelector('input').disabled,
+      peripheryValue: periphery.querySelector('input').value,
+      peripheryText: periphery.querySelector('output').textContent,
+    };
+  })()`);
+  assert.deepEqual(headsetEcho, {
+    bitrateDisabled: true,
+    bitrateValue: '120',
+    bitrateText: '123 Mbps',
+    bitrateAria: '123 Mbps',
+    sizeDisabled: true,
+    sizeValue: '0.35',
+    sizeText: '35%',
+    peripheryDisabled: true,
+    peripheryValue: '0.45',
+    peripheryText: '45%',
+  });
+  assert.deepEqual(await js('__bridge.pageErrors'), []);
+  check('disabled_headset_effective_echo', headsetEcho);
+
   // A48 progressive disclosure, re-pointed at A74's single bottom-of-page fold. What has to
   // hold unchanged: hiding a block hides its heading with it, a heading never stands over
   // nothing, the same DOM serves both states so no toggle can reset the form, and the empty
diff --git a/tools/test-setting-intents.mjs b/tools/test-setting-intents.mjs
index 2522cb1..23e072d 100644
--- a/tools/test-setting-intents.mjs
+++ b/tools/test-setting-intents.mjs
@@ -214,9 +214,29 @@ for (const [pcWins, headset, disabled] of [[true, 123, false], [false, 123, true
   regression.api.testRenderDependents({ ...initial, pcBitrateWins: pcWins, vrBitrateMbps: 100 }, { headsetBitrateMbps: headset });
   assert.equal(regression.other.get('#vrBitrateBar').disabled, disabled);
   assert.equal(regression.other.get('#vrBitrateBar output').textContent, `${disabled ? headset : 100} Mbps`);
+  if (disabled) assert.equal(regression.other.get('#vrBitrateBar input').value, String(headset));
   assert.equal(regression.other.get('#overrideNote').textContent.includes('123'), disabled);
 }
 results.push({ test: 'round7_pc_bitrate_wins', cases: 3 });
+regression.api.testRenderDependents({ ...initial }, { headsetFoveaEffective: true, headsetFoveaSize: 0.35, headsetFoveaPeriphery: 0.45 });
+regression.other.get('#foveaSizeBar input').dataset.unit = 'pct-auto';
+regression.other.get('#foveaSizeBar input').dataset.autoFloor = '0.15';
+regression.other.get('#foveaPeripheryBar input').dataset.unit = 'pct-auto';
+regression.other.get('#foveaPeripheryBar input').dataset.autoFloor = '0.20';
+regression.api.testRenderDependents(
+  { ...initial },
+  { headsetFoveaEffective: true, headsetFoveaSize: 0.35, headsetFoveaPeriphery: 0.45 },
+);
+assert.equal(regression.other.get('#foveaSizeBar').disabled, true);
+assert.equal(regression.other.get('#foveaSizeBar input').value, '0.35');
+assert.equal(regression.other.get('#foveaSizeBar input').textContent, '35%');
+assert.equal(regression.other.get('#foveaPeripheryBar').disabled, true);
+assert.equal(regression.other.get('#foveaPeripheryBar input').value, '0.45');
+assert.equal(regression.other.get('#foveaPeripheryBar input').textContent, '45%');
+regression.api.testRenderDependents({ ...initial }, { headsetFoveaEffective: true });
+assert.equal(regression.other.get('#foveaSizeBar').disabled, false);
+assert.equal(regression.other.get('#foveaPeripheryBar').disabled, false);
+results.push({ test: 'disabled_headset_fovea_echo', cases: 2 });
 for (const [session, disabled] of [[null, false], [{ matchSteamVr: false, slowPath: false }, false], [{ matchSteamVr: true, slowPath: false }, true], [{ matchSteamVr: false, slowPath: true }, true], [{ matchSteamVr: true, slowPath: true }, true]]) {
   regression.api.testRenderDependents({ ...initial }, session);
   assert.equal(regression.other.get('#cbrRow').disabled, disabled);
diff --git a/tools/test-setting-sync.py b/tools/test-setting-sync.py
index aa2a083..4d03a79 100644
--- a/tools/test-setting-sync.py
+++ b/tools/test-setting-sync.py
@@ -76,7 +76,7 @@ struct Settings {
     bool foveatedEncoding=true, streamAudio=true, micPassthrough=true;
     float foveaSize=0.0f, foveaPeriphery=0.0f;
     int desktopFps=60, streamProfile=1;
-    json ToJson(bool) const { return {{"codec",codec},{"tenBit",tenBit},{"adaptiveBitrate",adaptiveBitrate},{"desktopFps",desktopFps},{"streamProfile",streamProfile},{"pcName","fixture"}}; }
+    json ToJson(bool) const { return {{"codec",codec},{"tenBit",tenBit},{"adaptiveBitrate",adaptiveBitrate},{"desktopFps",desktopFps},{"streamProfile",streamProfile},{"pcName","fixture"},{"foveatedEncoding",foveatedEncoding},{"foveaSize",foveaSize},{"foveaPeriphery",foveaPeriphery},{"streamAudio",streamAudio},{"micPassthrough",micPassthrough}}; }
 };
 struct SettingsStore {
     std::mutex mutex;
@@ -87,7 +87,8 @@ struct SettingsStore {
 };
 struct App {
     static App& Get() { static App a; return a; }
-    void PushUi(const json&) {}
+    int pushUiCalls=0;
+    void PushUi(const json&) { ++pushUiCalls; }
     json StateJson() { return {}; }
 };
 std::string SyncedKeyTitle(const std::string& key) { return key; }
@@ -161,7 +162,7 @@ void check(bool ok,const char* message) { if(!ok) throw std::runtime_error(messa
 json report(ClientSession& s,json settings) {
     std::lock_guard lock(s.m_mutex);
     json revisions=json::object();
-    for(auto key:rc::synced::kAll) if(settings.contains(key)) revisions[key]=s.m_pcKeyRevisions[key];
+    for(auto key:kSessionSyncedKeys) if(settings.contains(key)) revisions[key]=s.m_pcKeyRevisions[key];
     return {{"type",rc::msg::kUpdateSettings},{"settings",settings},{"_pcRevisions",revisions}};
 }
 int main() {
@@ -214,6 +215,99 @@ try {
         check(partial.m_pcKeyRevisions["streamProfile"]==0,"legacy profile created a PC revision");
         check(!partial.OwnedSettingsJson().contains("streamProfile"),"legacy profile was pushed back");
     }
+    {
+        ClientSession pc;
+        const json changes{{"foveatedEncoding", false}, {"foveaSize", 0.35f},
+                           {"foveaPeriphery", 0.45f}, {"streamAudio", false},
+                           {"micPassthrough", false}};
+        pc.OwnSyncedSettings(changes, [&] {
+            SettingsStore::Get().Update([](Settings& s) {
+                s.foveatedEncoding = false;
+                s.foveaSize = 0.35f;
+                s.foveaPeriphery = 0.45f;
+                s.streamAudio = false;
+                s.micPassthrough = false;
+            });
+        });
+        const auto stream = pc.StreamSettings();
+        check(!stream.gazeFoveation && stream.foveaSize == 0.35f && stream.foveaPeriphery == 0.45f &&
+                  !stream.streamAudio && !stream.micPassthrough,
+              "PC settings did not mirror into StreamSettings");
+        check(pc.m_ownedSettings.at("gazeFoveation") == json(false) &&
+                  pc.m_ownedSettings.at("foveaSize") == json(0.35f) &&
+                  pc.m_ownedSettings.at("foveaPeriphery") == json(0.45f) &&
+                  pc.m_ownedSettings.at("streamAudio") == json(false) &&
+                  pc.m_ownedSettings.at("micPassthrough") == json(false),
+              "PC foveation/audio ownership was not recorded");
+        check(pc.m_pcKeyRevisions["gazeFoveation"] == pc.m_pcRevision &&
+                  pc.m_pcKeyRevisions["foveaSize"] == pc.m_pcRevision &&
+                  pc.m_pcKeyRevisions["foveaPeriphery"] == pc.m_pcRevision &&
+                  pc.m_pcKeyRevisions["streamAudio"] == pc.m_pcRevision &&
+                  pc.m_pcKeyRevisions["micPassthrough"] == pc.m_pcRevision,
+              "PC foveation/audio revisions were not recorded");
+        const json owned = pc.OwnedSettingsJson();
+        check(owned.at("gazeFoveation") == json(false) && owned.at("foveaSize") == json(0.35f) &&
+                  owned.at("foveaPeriphery") == json(0.45f) && owned.at("streamAudio") == json(false) &&
+                  owned.at("micPassthrough") == json(false),
+              "PC-owned wire settings did not publish the headset values");
+    }
+    for (const char* key : {"foveatedEncoding", "foveaSize", "foveaPeriphery", "streamAudio", "micPassthrough"}) {
+        ClientSession pc;
+        pc.OnSettingsChanged(json{{key, nullptr}});
+        check(!pc.m_queue.empty() && std::any_of(pc.m_queue.begin(), pc.m_queue.end(), [](const json& item) {
+                  return item.value("type", std::string()) == "_serverInfo";
+              }), "PC foveation/audio change did not queue _serverInfo");
+    }
+    {
+        SettingsStore::Get().Update([](Settings& s) {
+            s.foveatedEncoding = true;
+            s.foveaSize = 0.20f;
+            s.foveaPeriphery = 0.25f;
+            s.streamAudio = true;
+            s.micPassthrough = true;
+        });
+        ClientSession headset;
+        const int beforePushes = App::Get().pushUiCalls;
+        headset.HandleMessage(report(headset, {{"gazeFoveation", false}, {"foveaSize", 0.65f},
+                                               {"foveaPeriphery", 0.55f}, {"streamAudio", false},
+                                               {"micPassthrough", false}}));
+        check(App::Get().pushUiCalls > beforePushes, "headset foveation/audio change did not PushUi");
+        const json ui = headset.SyncedSettingsForUi();
+        check(ui.at("foveatedEncoding") == json(false) && ui.at("foveaSize") == json(0.65f) &&
+                  ui.at("foveaPeriphery") == json(0.55f) && ui.at("streamAudio") == json(false) &&
+                  ui.at("micPassthrough") == json(false),
+              "SyncedSettingsForUi did not expose headset-effective values");
+        const Settings saved = SettingsStore::Get().Snapshot();
+        check(!saved.foveatedEncoding && saved.foveaSize == 0.65f && saved.foveaPeriphery == 0.55f &&
+                  !saved.streamAudio && !saved.micPassthrough,
+              "headset-owned foveation/audio values were not persisted");
+    }
+    {
+        ClientSession pc;
+        const auto stale = report(pc, {{"gazeFoveation", true}, {"foveaSize", 0.20f},
+                                       {"foveaPeriphery", 0.25f}, {"streamAudio", true},
+                                       {"micPassthrough", true}});
+        pc.OwnSyncedSettings({{"foveatedEncoding", false}, {"foveaSize", 0.35f},
+                              {"foveaPeriphery", 0.45f}, {"streamAudio", false},
+                              {"micPassthrough", false}}, [] {
+            SettingsStore::Get().Update([](Settings& s) {
+                s.foveatedEncoding = false;
+                s.foveaSize = 0.35f;
+                s.foveaPeriphery = 0.45f;
+                s.streamAudio = false;
+                s.micPassthrough = false;
+            });
+        });
+        pc.ApplyClientInfo(stale);
+        check(pc.m_ownedSettings.count("gazeFoveation") && pc.m_ownedSettings.count("foveaSize") &&
+                  pc.m_ownedSettings.count("foveaPeriphery") && pc.m_ownedSettings.count("streamAudio") &&
+                  pc.m_ownedSettings.count("micPassthrough"),
+              "stale headset report stole PC foveation/audio ownership");
+        check(!pc.StreamSettings().gazeFoveation && pc.StreamSettings().foveaSize == 0.35f &&
+                  pc.StreamSettings().foveaPeriphery == 0.45f && !pc.StreamSettings().streamAudio &&
+                  !pc.StreamSettings().micPassthrough,
+              "stale headset report overwrote newer PC foveation/audio values");
+    }
     ClientSession legacyOnly;
     legacyOnly.m_desktop[1]=std::make_unique<FakeDesktop>();
     legacyOnly.HandleMessage(report(legacyOnly,{{"streamProfile",2}}));
@@ -353,6 +447,10 @@ def main():
     apply_info = block(CPP, "void ClientSession::ApplyClientInfo(")
     assert 'IntField(s, "streamProfile"' not in apply_info
     assert 'std::string(key) == rc::synced::kStreamProfile || !s.contains(key)' in apply_info
+    assert 'for (const char* key : kSessionSyncedKeys)' in apply_info
+    on_control = block(CPP, "void ClientSession::OnControl(")
+    assert 'for (const char* key : kSessionSyncedKeys)' in on_control
+    assert 'm["_pcRevisions"][key] = m_pcKeyRevisions[key]' in on_control
     own = block(CPP, "void ClientSession::OwnSyncedSettings(")
     # Task 4.2c: the session synced set (kSessionSyncedKeys) dropped kStreamProfile
     # entirely, so the per-key skip shrank to the plain contains guard.
```


## 最终修复复核补记（2026-11-29）

本文前半部保留二次复审时的 Request changes 历史证据，不作为当前状态。后续修复已完成并提交为 `9eeb05f578a1468add1782f94ca32a50ec15dc98`：未来 ACK 上界与整包校验、同 PC 重启 applied/local-edit 屏障、持久化失败原子回滚与 checked publication、别名真实边界测试、序号耗尽 legacy fallback 均已补齐。

最终 `--full` = 23 passed / 0 failed / 0 skipped；深度变异 = 89/89 被杀、0 survivor、0 infrastructure error；Setup/Standard/Quest1/ZIP 重建且独立产物校验 PASS。P6 离线 LWW 明确为持久化 PC revision 更新者胜出，头显离线编辑可能丢失。当前可进入用户真机验收；独立审计 C-01/P-01 仍开放。最终哈希与证据见 `REVIEW_REPORT_SETTINGS_SYNC_AND_GATES_20261129.md`。
