# RinCast 设置同步最终修复、门禁与产物报告（2026-11-29）

## 0. 结论与边界

**设置同步紧急修复范围已完成，可进入用户真机验收。** C1/C2/R1/R3/R4/R2/O1/N1，以及后续复审发现的未来 ACK 污染、头显重启屏障丢失、持久化失败假成功、别名副作用和序号耗尽问题均已修复并补回归。

本报告不是整个离线测试系统审计的结案报告：独立审计中的 **C-01（原 APK 完整性门禁接受伪造结构）** 与 **P-01（Cloud detached 线程退出生命周期）** 仍开放。最终产物另经独立结构校验，但这不等于原门禁已修复。

- 产品修复基线：`17b569b319f6fe2313225bff9855575b66fbc2b5`
- **最终产品提交：`9eeb05f578a1468add1782f94ca32a50ec15dc98`**
- 分支：`feat/foveation-and-scheduler-v2`
- 本轮未执行 push、merge 或 tag 操作；未启动或安装 PC EXE；未安装 APK。

## 1. 修复矩阵

| 编号 | 结论 | 实现与回归证据 |
|---|---|---|
| C1 Critical | 已修复 | `OnControl()` 不再改写 PC revision；逐键下发/确认 revision；队列合并且值与 revision 原子绑定；迟到快照不能夺取所有权或回滚新值 |
| C2 Critical | 已修复 | per-key owner 与 PC revision 持久化；新会话先恢复 PC-owned 状态再处理 `hello.raw`；断连编辑保留；headset-owned 仍可采纳 |
| R4 Required | 已修复 | `StatusJson()` 独立下发两个 fovea ownership 标志；effective 状态不再被当作控制权 |
| R1 Required | 已修复 | 接管结束从 `state.settings` 恢复 bitrate/fovea 三个滑杆；value、output、ARIA、fill 同步；聚焦输入受保护；接管前先捕获焦点 |
| R3 Required | 已修复 | `ApplyAudioRuntimeFromSettings()` 纯本地启停 audio/mic；PC 保存后立即调用；不发 `kUpdateSettings` 回环 |
| R2 Required | 已修复 | 文档与代码统一为头显值 `> 0.01` 才覆盖；`0.0f` 保持 Auto；UI Auto floor 仅映射最左格 |
| O1 Optional | 已修复 | 测试直读生产 `kSessionSyncedKeys`，避免测试/产品键集漂移 |
| N1 Optional | 已修复 | 生产方法 C++ CPU harness；音频、mic、client 与文件边界明确标注为 stub |
| 新 Critical：递归死锁 | 已修复 | `kStats` 持锁路径统一走 `EnqueueLocked()`；生产 `kStats`/autoscale/`RunAutoTune()` harness 覆盖，递归 `Enqueue()` 变异由看门狗终止 |
| 新 Required：ACK-only 丢快照 | 已修复 | 缺失/空 `settings` 只做逐键 ACK 合并；sequenced ACK-only 不替换排队完整快照、不推进 snapshot accepted sequence |
| 新 Required：未签发 ACK | 已修复 | per-key ACK 上界取该键实际已发 revision；从未签发键上界为 0，全局 revision 不再作为替代上界 |
| 新 Required：采纳保存失败 | 已修复 | 单次 `SettingsStore::Update()` 成功后 PC 才提交 caps/settings/ownership/notices/sequence；失败可重试且无发布副作用 |
| 新 Required：头显保存失败 | 已修复 | `HeadsetSettings::Save()` 检查 write/rename；`SaveSettings()` 回滚完整普通 `HeadsetSettings`；`PrepareSettingsSyncForPc()` 恢复调用前运行时 PC identity、applied/local 屏障与序号；两个 apply 方法恢复调用方运行时状态并跳过 runtime/network 副作用 |
| 新 Required：连接与服务器信息事务门禁 | 已修复 | LAN/Cloud 把重连状态与 sync preparation 合并为一次保存，保存成功后才改 runtime/网络状态；`_cloudTarget` 连接前准备；`kServerInfo` 先校验 settings/revisions/diagnosis/serverId，再以 staged apply 合并为一次保存，提交后才更新音频、元数据、诊断与 HMD-log |
| 新 Required：server.info 半提交与畸形信封 | 已修复 | 换 PC 前完成 whole-packet 校验；非对象 settings、畸形 pcRevisions、非字符串 diagnosis、present-but-invalid serverId 均零保存拒绝；第二次保存/回调 false 不会留下部分身份或设置 |
| 新 Required：Cloud 乱序回调 | 已修复 | 每次 LAN/Cloud/Disconnect 推进连接代际；detached callback 与主线程 `_cloudTarget`/`_connectFailed` 均校验代际，过期成功/失败不会改身份、连错 PC 或干扰新请求 |
| 新 Required：Streamer 编译门禁 | 已修复 | `ApplyClientInfo` 声明与 `bool` 定义一致；`--full` 的 `build-pc-tests` 同时构建 `rincast-streamer`，避免测试二进制通过而产品 EXE 源码编译失败 |
| 新 Optional：启动修复保存失败 | 已修复 | PC 加载期修复保留在内存中以供后续更新/重启重试，同时输出明确保存失败 warning，不再静默忽略 |
| 新 Required：非对象编辑 | 已修复 | `setSettings.settings` 的 null/number/string/array 在归一化与副作用前返回 `invalid_argument` |
| 新 Required：其他 PC 保存点 | 已修复 | auto-CBR、connected/disconnected edit、`removeTrusted`、启动项回滚、trusted-device 保存均检查持久化结果；OpenXR runtime 先持久化再切换 |
| 新 Required：重启屏障 | 已修复 | 头显持久化并恢复 PC identity、applied watermark、local-edit barrier；同 PC 重启保留，换 PC 清空 |
| 新 Required：重启屏障测试真实性 | 已修复 | fixture 执行生产 `ToJson()`/`FromJson()`/`Save()`/`Load()` 与 `App::SaveSettings()`，不再用计数器保存或直接对象复制替代 |
| 新 Required：生产锁路径覆盖 | 已修复 | ACK-only 带 snapshot sequence、范围内未签发 ACK、真实 `kStats` + `RunAutoTune()` + autoscale dispatch 均进入 harness |
| 新 Optional：别名副作用 | 已修复 | 真实 `setSettings` 边界行为测试证明 `gazeFoveation` 先归一化为 `foveatedEncoding`，再持久化和产生副作用 |
| 新 Optional：序号耗尽 | 已修复 | snapshot sequence 不 wrap；达到发送安全上限后省略序号，回退 legacy 未编号交付 |

冻结契约未破坏：`kProtocolVersion == 3`、`VrFrameMetadata`、`queue_guard.h`、`ClassifyBottleneck`、`rc::synced::kAll`。`kSessionSyncedKeys` 仅作应用层扩展。

## 2. P6：离线 LWW 的明确语义

- 重连时，**持久化 PC revision 更新者胜出**。
- 因此，头显在 PC 拥有某键期间所做的离线编辑，可能在重连时被较新的 PC 值覆盖。
- 这与已修复的“同 PC 重连时 applied ACK / local-edit barrier 丢失”不是同一问题：后者现在会持久化并在重启后恢复。
- 该 LWW 取舍不宣称保留所有离线并发编辑；真机验收应专门覆盖“PC 断连编辑 → 头显离线编辑 → 重连”的顺序矩阵。

## 3. 最终验证

### 3.1 全量离线门禁

命令：`python tools/run-offline-gates.py --full`

```text
23 passed, 0 failed, 0 skipped  (--full)
```

日志：`build/settings-sync-round19-full-gates-20261129.log`
汇总：`build/gate-out/offline-gates-summary.json`

其中真实执行了：

- `py:test-setting-sync`：PC 生产方法 harness 与头显生产方法 harness 均 PASS；未来 ACK、重启屏障、持久化回滚、别名边界、离线 LWW 等均 PASS。
- `node:setting-intents`：独立 DOM 节点；断言真实 `output.textContent`、接管恢复、PC-owned fovea 可编辑。
- `node:setting-browser`：真实 Chrome/CDP；接管结束恢复、聚焦输入保护、PC→头显接管焦点转移、PC-owned effective fovea 可编辑均 PASS。
- `android:assembleStandardDebug` 与 `apk:integrity`：实际构建并执行，无 SKIP。

### 3.2 深度反向变异

汇总：`build/settings-sync-deep-red-final-20261129/mutations/summary.json`
日志：`build/settings-sync-deep-mutation-final-20261129.log`

结果：**89/89 被杀**（78 行为层、11 静态层），0 survivor、0 infrastructure error；五个被变异源文件的 SHA-256 集合与基线完全相同。

行为层使用移除静态 assert 的生产方法测试；只有测试真实失败才算 killed。编译错误、Python traceback 等基础设施错误不计为 kill。初轮曾把 `SaveSettings()` 已负责的普通设置回滚误设为变异靶，该等价变异未被杀死；已替换为 `ApplyStreamSettings()` 独立的 applied 屏障回滚靶，再完整重跑本结果。

### 3.3 构建与独立产物校验

- JDK：Temurin 17.0.20；Standard 与 Quest1 均使用 `--rerun-tasks --offline`。
- Standard 日志：`build/settings-sync-round19-standard-apk-20261129.log`
- Quest1 日志：`build/settings-sync-round19-quest1-apk-20261129.log`
- 打包日志：`build/settings-sync-round19-package-20261129.log`
- 独立校验：`build/verify-final-artifacts-20261129.py` → **PASS**；报告 `build/final-artifact-verification-20261129.json`。

独立校验包括 SHA256SUMS、APK 别名逐字节相等、APK 与最终 Gradle 输出逐字节相等、构建完成时记录的不可变输出哈希、暂存未打包 Setup 与强制 MSBuild Rebuild 输出逐字节相等、ZIP CRC 与完整条目/字节一致性、内嵌 UI 与**提交 `9eeb05f578a1468add1782f94ca32a50ec15dc98` 的源码**相等、暂存 EXE 与最终 CMake 输出相等、VERSION 与提交相等、`aapt2 dump xmltree` 真实 AXML package/version/permission 解析，以及 `llvm-readelf` 校验每个 native library 的 AArch64 ELF、动态依赖和动态符号。**该旁路校验不追认 C-01 已修复。** 重建命令、JDK、起止时间、前后 HEAD、日志哈希与不可变产物哈希记录于 `build/final-rebuild-commands-20261129.json`；报告生成前还校验四项产物时间均不早于对应构建/打包开始。

## 4. 最终产物

| 产物 | 字节 | SHA-256 | 状态 |
|---|---:|---|---|
| `RinCast-2.0.0-Setup.exe` | 3,626,603 | `11a4f512a1f66b3b301fb04ef219816d38593d753d6ab376edd45ba229a5e79c` | 用户手动安装；未自动运行 |
| `RinCast-2.0.0-debug.apk` | 36,217,849 | `28873ef6d1ead4ce4c6dbad097e069c9cd7d6d0be1c3c302a24974eb249a2ba9` | Standard Debug；JDK 17 强制重建；未安装 |
| `RinCast-2.0.0-quest1-debug.apk` | 36,386,967 | `b2f1c4f903c50db37e84769917551b18e47b4ebfc86e6b62a72395c8f4f91600` | Quest1 Debug；JDK 17 强制重建；未安装 |
| `RinCast-2.0.0-windows-x64.zip` | 1,546,218 | `881d0faed726f78c916b6899df7db0dd73ee683bcf5036b47e2aa964f49580dd` | ZIP CRC、内嵌 UI 与暂存 EXE 一致性 PASS |

APK 别名 `RinCast.apk` 与 `RinCast-quest1.apk` 已分别与版本化发布 APK 逐字节比对。旧报告和旧 `SHA256SUMS.txt` 中的哈希全部作废。

## 5. 产品提交 diff 摘要

`git diff --stat 17b569b319f6fe2313225bff9855575b66fbc2b5..9eeb05f578a1468add1782f94ca32a50ec15dc98`：

```text
headset/app/src/main/cpp/app/app.cpp       |  356 ++++-
 headset/app/src/main/cpp/app/app.h         |   17 +-
 headset/app/src/main/cpp/app/settings.cpp  |   27 +-
 headset/app/src/main/cpp/app/settings.h    |    7 +-
 pc/streamer/src/app.cpp                    |   92 +-
 pc/streamer/src/session/client_session.cpp |  454 ++++--
 pc/streamer/src/session/client_session.h   |    9 +-
 pc/streamer/src/settings.cpp               |  233 +++-
 pc/streamer/src/settings.h                 |   15 +-
 pc/streamer/ui/app.js                      |   59 +-
 tools/run-offline-gates.py                 |    4 +-
 tools/test-pc-video-settings.py            |    8 +-
 tools/test-setting-browser.mjs             |  122 +-
 tools/test-setting-intents.mjs             |   45 +
 tools/test-setting-sync.py                 | 2075 ++++++++++++++++++++++++++--
 15 files changed, 3106 insertions(+), 417 deletions(-)
```

文档收口提交单独记录，不混入产品修复提交。完整证据索引：`build/final-delivery-evidence-20261129.json`。

## 6. 未验证与开放项

- 本轮未做真机双向同步、音频/麦克风 runtime、decoder 切换、foveation + GSR + generation 组合验收；需用户安装后执行。
- OpenXR runtime 切换的“先保存、后切换、失败回滚”目前由真实 `app.cpp` 调用点静态检查与对应变异证明；未启动真实 OpenXR runtime 做行为验收。
- 独立只读审计的 C-01 与 P-01 保持开放；其余未授权修复项也未追认完成。
- 门禁 PASS 只证明当前套件与本次独立产物校验通过，不证明所有产品风险已消失。
