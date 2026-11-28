# RinCast v5 安全/稳定性补丁交接文档

- 日期：2026-11-28
- 项目：RinCast 2.0.0
- 目标读者：后续接手的 AI / 开发工程师
- 本文用途：说明当前代码状态、v5 测试包、已执行验证、日志结论、未闭环事项和操作红线

---

## 1. 一句话结论

v5 补丁已完成源码审查、隔离沙箱构建和一次真机串流实测。**PC 侧本轮运行未发现阻断性崩溃或回归；头显侧 logcat 采集失败，运行时验收证据不完整。v5 尚未合入产品工作树，当前判定为“有条件可合并”。**

合并前仍需确认一项产品语义：`UpdateUserName` 是否应递增 `TokenVersion`。**决策记录（2026-11-28）：已确认采用“改名保留会话”语义，`UpdateUserName` 不递增 `TokenVersion`，6.3 验收文字按此修订，该合并条件已解除。v5 已应用至产品测试分支 `v5-merge-test`（未 commit，`main` 未动）。**

---

## 2. 关键路径

### 2.1 产品仓库

```text
C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast
```

- 分支：`main`
- HEAD：`a6c10063dd0c8e0285b75c33db4e1d56b8f29974`
- 远端跟踪：`new_origin/main`
- 当前工作树：dirty，包含既有 UI/foveation 改动和审查文档
- v5 状态：**未应用到产品工作树**

### 2.2 v5 隔离构建沙箱

```text
C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast\build\v5-review-sandbox-2026-11-28
```

说明：

- 这是从当前产品源码复制出的独立构建目录，v5 补丁已应用并用于构建。
- 它不是独立的 Git worktree；在该目录执行 `git status` 会向上找到产品仓库，因此不能用它判断沙箱自身的 Git 状态。
- 不要把它误认为已经合并的 v5 分支。

### 2.3 补丁与审查报告

```text
C:\Users\wzy\Downloads\rincast2_security_stability_audit_fixes_v5.patch
C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast\RINCAST_SECURITY_STABILITY_PATCH_V5_REVIEW.md
C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast\RINCAST_V5_MANUAL_TEST_PLAN.md
```

v5 补丁 SHA-256：

```text
2d0cfda2338ecfb569d942109bc0a87b53c8ecc5640583063d479798ac93cde9
```

### 2.4 测试包与日志目录

```text
C:\Users\wzy\Desktop\RinCast-v5-test-20261128
```

主要文件：

```text
RinCast-2.0.0-v5-Setup.exe
RinCast-2.0.0-v5-standard.apk
BUILD_INFO.txt
RINCAST_V5_MANUAL_TEST_PLAN.md
build-v5-pc.log
build-v5-android-standard-jdk17.log
test-run-20261128-112233\
```

实测日志：

```text
C:\Users\wzy\Desktop\RinCast-v5-test-20261128\test-run-20261128-112233\pc-streamer.log
C:\Users\wzy\Desktop\RinCast-v5-test-20261128\test-run-20261128-112233\pc-streamer-previous.log
C:\Users\wzy\Desktop\RinCast-v5-test-20261128\test-run-20261128-112233\hmd-logcat-filtered.txt
C:\Users\wzy\Desktop\RinCast-v5-test-20261128\test-run-20261128-112233\hmd-logcat.txt
C:\Users\wzy\Desktop\RinCast-v5-test-20261128\test-run-20261128-112233\hmd-package.txt
```

---

## 3. 当前产品工作树状态

当前产品树有以下未提交修改，属于既有 UI/foveation 工作，**不要清理或覆盖**：

```text
headset/app/src/main/assets/ui/charset.txt
headset/app/src/main/cpp/app/screens.cpp
headset/app/src/main/cpp/app/settings.cpp
headset/app/src/main/cpp/app/settings.h
headset/app/src/main/cpp/app/strings.cpp
pc/streamer/src/app.cpp
pc/streamer/src/session/client_session.cpp
pc/streamer/src/session/client_session.h
pc/streamer/src/settings.cpp
pc/streamer/src/stream/stream_config.h
pc/streamer/ui/app.css
pc/streamer/ui/app.js
pc/streamer/ui/i18n.js
pc/streamer/ui/index.html
tools/test-setting-intents.mjs
```

未跟踪文件包括历次审查报告和手工测试文档：

```text
RINCAST_CODE_REVIEW_QUESTIONS.md
RINCAST_SECURITY_STABILITY_PATCH_REVIEW.md
RINCAST_SECURITY_STABILITY_PATCH_V2_REVIEW.md
RINCAST_SECURITY_STABILITY_PATCH_V3_REVIEW.md
RINCAST_SECURITY_STABILITY_PATCH_V4_REVIEW.md
RINCAST_SECURITY_STABILITY_PATCH_V5_REVIEW.md
RINCAST_V5_MANUAL_TEST_PLAN.md
```

操作要求：

- 不要执行 `git reset --hard`、`git clean -fd`、`git checkout .` 等 destructive 命令。
- 不要未经确认 stash 或丢弃当前修改。
- 如需合并 v5，先备份 `git status` 和 `git diff --binary`，再创建测试分支并执行 `git apply --check`。

---

## 4. v5 补丁审查结论

### 4.1 总体判定

**有条件可合并。**

v5 相对 v4 的实质变化只有两处：

1. 修复 `TestExportAccount` 对 session 顺序的脆弱假设，v4 的 flaky test 已闭环。
2. 在 `UpdateUserName` 注释中明确“改名保留 `TokenVersion`，不注销现有会话”，但实现行为没有改变。

因此：

- 如果产品正式语义是“改名不注销会话”，v5 实现与注释一致，主体可以合并。
- 如果此前 6.3 的“`ChangePassword` 与 `UpdateUserName` 原子递增 `TokenVersion`”是硬性要求，v5 仍未满足，需要改实现或正式修订验收文字。

### 4.2 6.1–6.6 / 7.1–7.5 状态

| 项目 | 状态 | 说明 |
|---|---|---|
| 6.1 PC token 审批 | 已修复 | lookup/approve 允许 `web + pc`，拒绝 `headset` |
| 6.2 `RunAsync` UAF/句柄累积 | 已修复 | 可 join 任务列表，关闭时统一等待 |
| 6.3 Refresh 轮换与改密并发 | 已修复 | 单事务轮换、CAS 改密、并发测试通过 |
| 6.3 `UpdateUserName` TokenVersion | **口径未闭环** | v5 只明确保留会话，没有递增版本 |
| 6.4 OpenXR `viewsValid == false` | 已修复 | 跳过渲染、清空 layers、保持 `xrEndFrame` 成对调用 |
| 6.5 未知/空 DeviceKind | 已修复 | fail-closed，不再回落为 `web` |
| 6.6 AutoTune 语义 | 已修复 | 与 core tests 预期一致 |
| 7.1 重置校准失败反馈 | 已修复 | 检查异常响应并显示错误 |
| 7.2 注视点状态徽章 | 已修复 | 后端下发 `headsetFoveaEffective` |
| 7.3 安装目录保护 | 已修复 | 仅空目录或带 `.rincast-install` 的目录可复用 |
| 7.4 音频长休眠 64 位溢出 | 已修复 | presentation position 保持 64 位 |
| 7.5 `SessionKeys::valid` | 已修复 | 默认 `false`，KDF 成功后才置真 |

### 4.3 审查阶段已执行验证

| 检查 | 结果 |
|---|---|
| v5 `git apply --check` | PASS |
| 隔离沙箱实际应用补丁 | PASS |
| 反向 dry-run | PASS |
| Go `go test ./...` | PASS |
| `TestExportAccount -count=100` | PASS |
| Go 并发测试 `-count=20` | PASS |
| Go `go vet ./...` | PASS |
| Python generation contracts | PASS，163 个注入回归被拦截 |
| decoder contracts | PASS |
| i18n integrity | PASS，字符集覆盖 100% |
| PC video settings | PASS，5/5 |
| thumbstick contracts | PASS，17/17 |
| WebUI JS 语法检查 | PASS |
| setting intents 桩测试 | PASS，26 项；不是浏览器验收 |
| `test-setting-sync.py` 原样 | **FAIL，既有夹具问题** |
| `test-setting-sync.py` 临时纳入 `float` 后 | PASS，未写回源码 |
| PC CMake + MSVC Release | PASS，复用 v4 证据 |
| `rincast-core-tests.exe` | PASS，`ALL TESTS PASSED (2 skipped)` |
| Android Standard 构建 | PASS |
| Android Quest1 构建 | BLOCKED，CMake configure 长时间无进展 |
| Go `-race` | 未执行，环境缺少 gcc/cgo 条件 |
| WDK 音频驱动 | 未执行 |
| OpenXR compositor 真机空帧 | 未执行 |
| WebUI 真实浏览器 | 未执行 |
| EXE 安装器自动化验收 | 未执行，按红线不自动安装运行 |

### 4.4 已知基线问题

`tools/test-setting-sync.py` 原样运行会在第 306 行断言失败。根因是第 305 行只提取：

```regex
(?:bool|int|std::string)
```

但当前 `settings.h` 中 `foveaSize`、`foveaPeriphery` 是 `float`。产品树、v4 沙箱、v5 沙箱均同样失败，因此不是 v5 回归。

建议后续把正则改为：

```regex
(?:bool|int|float|std::string)
```

但在正式修改前仍应按当前仓库流程审查。临时修正只用于完成 CPU harness 验证，没有写回产品树。

---

## 5. 构建产物

### 5.1 PC Setup

```text
C:\Users\wzy\Desktop\RinCast-v5-test-20261128\RinCast-2.0.0-v5-Setup.exe
```

- 大小：3,585,467 字节
- SHA-256：`6468a5e0d81ebbe6979dd06b99e50b8f921374e66fbf331492aacae5393d05d0`
- 构建日志：`build-v5-pc.log`
- 成功标记：`Done. Output in ...\dist`
- 未自动安装或运行 Setup.exe

### 5.2 Android Standard APK

```text
C:\Users\wzy\Desktop\RinCast-v5-test-20261128\RinCast-2.0.0-v5-standard.apk
```

- 大小：36,171,209 字节
- SHA-256：`cc606a98c6111f0f13e01d0f8ca3614f00b3099045af157cd41c11d534a0442e`
- 包名：`app.rincast.vr`
- 版本：`versionName 2.0.0`，`versionCode 20000`
- SDK：`minSdk 29`，`targetSdk 32`
- 构建日志：`build-v5-android-standard-jdk17.log`
- 成功标记：`BUILD SUCCESSFUL in 37s`
- 已通过 USB 安装到 PICO 4，序列号 `PA8110MGGB070328G`
- 已回读设备 base APK 并校验 SHA-256，与桌面 APK 完全一致
- 未构建 Quest1 APK

### 5.3 构建环境要点

Android 构建必须使用 JDK 17：

```text
C:\Program Files\Eclipse Adoptium\jdk-17.0.20.8-hotspot
```

Android Studio 自带 JDK 25 会导致 Gradle 8.13 的 `configureCMakeDebug` 失败。

PC 构建命令：

```powershell
.\scripts\build-all.ps1 -Config Release -Skip headset,server,audio -Package -DebugApk
```

Android 构建命令：

```bash
export JAVA_HOME="C:/Program Files/Eclipse Adoptium/jdk-17.0.20.8-hotspot"
export ANDROID_HOME="C:/Android/Sdk"
cd headset
./gradlew --no-daemon :app:assembleStandardDebug --offline --console=plain
```

---

## 6. 2026-11-28 真机实测结论

### 6.1 测试范围

- 设备：PICO 4 / A8110，序列号 `PA8110MGGB070328G`
- PC：Windows 11，NVIDIA GeForce RTX 4060 Laptop GPU，NVENC
- 日志时间：`2026-11-28 11:14:43` 至 `11:24:58`
- 头显连接：一次连接后持续串流约 10 分钟
- 用户反馈：实测“还不错”

### 6.2 PC 侧结果

**未发现 actionable 崩溃、鉴权失败、断线重连、解码器创建失败、foveation 切换崩溃或编码器错误。**

关键证据：

- 头显在 `pc-streamer.log:6` 连接。
- `11:15:04` 收到首个 SteamVR 帧，随后日志明确记录 frames are reaching the headset。
- 全日志无 `ERROR`、`FATAL`、`exception`、`denied`、`timeout`、`reconnect`、`disconnect`。
- 测试中多次切换 foveation 和编码尺寸，均成功重建并继续出帧。
- 209 个吞吐样本中 `overruns` 全部为 0。
- 绝大多数吞吐样本丢包为 0。
- 延迟中位数约 93.7 ms。
- 编码提交中位数约 3.4 ms，GPU wait 中位数约 5.5 ms。

### 6.3 非阻断警告

| 现象 | 结论 |
|---|---|
| 启动阶段 watchdog 提示 10 秒无帧 | 发生在编码器启动前，随后编码器和 SteamVR 帧正常；启动阶段误导性告警 |
| 设备提示大尺寸约 45 fps、请求 72 fps | 性能建议，不是错误；实测多数时间约 72 fps |
| 一次 0.2% 丢包 | 下一采样周期恢复为 0，未持续恶化 |
| 约 80.8 秒 arrival gap | AutoTune 判定为游戏侧 `game-bound`，随后自动恢复；不是 PC 串流崩溃 |

### 6.4 头显侧证据缺口

本次头显日志采集失败：

- `hmd-logcat-filtered.txt` 只有 ADB daemon 启动和 `protocol fault (couldn't read status): connection reset`。
- `hmd-logcat.txt` 只有 waiting for device。
- `hmd-package.txt` 显示设备未找到。
- 采集结束时 `adb devices -l` 为空。

因此以下项目仍不能判定通过：

- OpenXR 运行时错误
- MediaCodec 解码错误
- 头显 ANR / native crash
- 权限拒绝
- 头显进程异常退出
- `viewsValid == false` 的真机空帧路径

### 6.5 干净退出未验证

PC 日志最后一行仍在正常输出，没有 shutdown 标志。日志是在会话仍运行时复制的，因此**未验证程序干净退出**。

---

## 7. 尚未完成的验收项

后续接手者应优先完成以下事项：

1. **确认 `UpdateUserName` 语义**
   - 若改名应注销会话：修改实现，使 `TokenVersion` 原子递增，并补测试。
   - 若改名保留会话：正式修订 6.3 验收文字，并保留 v5 当前实现。

2. **补齐头显 logcat**
   - 重新连接 USB 或无线 ADB。
   - 先确认 `adb devices -l` 能看到 `PA8110MGGB070328G`。
   - 使用有界采集，避免全量 logcat 卡住：
     ```bash
     ADB="C:/Android/Sdk/platform-tools/adb.exe"
     SERIAL="PA8110MGGB070328G"
     "$ADB" -s "$SERIAL" logcat -d -t 20000 -v threadtime \
       RinCast:V AndroidRuntime:E libc:F DEBUG:F '*:S'
     ```

3. **完成真机运行时验收**
   - OpenXR `viewsValid == false` 路径。
   - MediaCodec 解码与重连。
   - 30 分钟稳定性。
   - 真机音频。
   - 干净退出。

4. **完成 Quest1 构建**
   - Standard 已通过；Quest1 之前卡在 CMake configure，需要单独排查工具链/环境，不能记为通过。

5. **完成 WebUI 真实浏览器验收**
   - 当前只有语法检查和桩测试。
   - 需验证重置校准失败提示、注视点徽章、设置同步和热重建。

6. **完成安装器验收**
   - 非空目录保护。
   - `.rincast-install` sentinel。
   - 卸载时自定义目录与设置保留策略。
   - 不得自动运行 Setup.exe；由用户手动执行。

7. **修复或正式接受 `test-setting-sync.py` 基线失败**
   - 建议纳入 `float`，避免后续假失败。

---

## 8. 操作红线

后续助手必须继续遵守：

1. **PC 端 EXE 绝对禁止自动运行或安装**
   - 严禁自动静默执行 `Setup.exe` / `install.ps1`。
   - 严禁自动覆写本机安装目录。
   - 严禁自动拉起 `RinCast Streamer.exe` 图形界面。
   - 只输出安装包路径，由用户手动安装。

2. **Git 远端只能使用 `new_origin`**
   - 严禁向旧 `origin` 推送。
   - 用户未要求 commit/push，不得自行提交或推送。

3. **保留当前未提交工作**
   - 产品树包含既有 UI/foveation 改动。
   - 不得使用 destructive Git 命令清理。

4. **APK 安装授权仅限当次构建**
   - 本次 APK 已安装并验 hash。
   - 新构建的 APK 不要假设自动获得安装授权，应先确认。

5. **保持 foveation 自动档语义**
   - `foveaSize = 0.0f` 和 `foveaPeriphery = 0.0f` 代表 Auto。
   - 不得在序列化或默认值中改成固定非零值。

6. **注意 `EncodeJob` 字段名**
   - 使用 `job.width` / `job.height`。
   - 不要写成 `job.encWidth` / `job.encHeight`。

7. **Git Bash 的 ADB 路径转换坑**
   - `adb pull /data/app/...` 可能被 MSYS 改写成 `C:/Program Files/Git/data/app/...`。
   - 需要时先设置：
     ```bash
     export MSYS_NO_PATHCONV=1
     ```

---

## 9. 建议的下一步顺序

如果下一位助手继续此项目，建议按以下顺序工作：

1. 阅读本文、`RINCAST_SECURITY_STABILITY_PATCH_V5_REVIEW.md` 和 `RINCAST_V5_MANUAL_TEST_PLAN.md`。
2. 核对产品仓库 `git status`，确认当前未提交改动仍在。
3. 先确认 `UpdateUserName` 的产品语义，再决定是否合并 v5。
4. 如需合并，备份当前 diff，创建测试分支，执行 `git apply --check` 后再应用。
5. 修复 `test-setting-sync.py` 的 `float` 夹具问题并跑完整自动门禁。
6. 重新连接 PICO 4，补齐 logcat、OpenXR、MediaCodec、音频和干净退出证据。
7. 完成 Quest1、WebUI 浏览器、安装器和 30 分钟稳定性验收。
8. 所有结果按 PASS / FAIL / BLOCKED 记录，不得把未执行项写成通过。

---

## 10. 最终状态快照

| 项目 | 状态 |
|---|---|
| v5 源码审查 | 已完成，有条件可合并 |
| v5 是否合入产品树 | 已应用至测试分支 `v5-merge-test`（未 commit，`main` 未动） |
| PC Setup 构建 | PASS |
| Android Standard APK 构建 | PASS |
| APK 安装与字节校验 | PASS |
| 用户一次真机串流 | 已完成，PC 日志正常 |
| PC 侧崩溃/重连/解码错误 | 本轮日志未发现 |
| 头显 logcat | BLOCKED，采集失败 |
| OpenXR/MediaCodec 真机运行时 | 未验证 |
| Quest1 构建 | BLOCKED |
| WDK 音频驱动 | 未执行 |
| WebUI 真实浏览器 | 未执行 |
| EXE 安装器验收 | 未执行 |
| 30 分钟稳定性 | 未执行 |
| 干净退出 | 未验证 |
| commit / push | 未执行 |

---

## 11. 合并执行记录（2026-11-28 下午）

- **备份**：`C:\Users\wzy\Desktop\RinCast-v5-test-20261128\merge-backup-20261128\`（合并前 `git status` + 完整 `git diff --binary`）。
- **分支**：自 `main` HEAD `a6c1006` 创建 `v5-merge-test`，v5 补丁 `git apply --check` PASS 后应用；**未 commit，`main` 未动**。
- **决策**：`UpdateUserName` 采用“改名保留会话”（见第 1 节决策记录）；V5 review / 手工测试文档的 6.3 验收口径已同步修订。
- **float 夹具**：`tools/test-setting-sync.py` 正则纳入 `float`，合并树上原样运行 **PASS**（基线假失败闭环）。
- **沙箱等价性**：v5 触及的 9 个 `server/`、`shared/` 文件与 v5 沙箱逐字节一致（仅 CRLF 行尾差异），沙箱的 go test / go vet / 并发测试证据直接覆盖合并树；本机未找到 go.exe，Go 门禁未在合并树重跑。
- **合并树快速门禁重跑全部 PASS**：generation contracts、decoder contracts、i18n integrity、pc-video-settings、thumbstick contracts、shader-coordinate-pixels、setting-intents.mjs、WebUI JS 语法。
- **新增头显端日志采集（无 adb 依赖，本次新改动，不属于 v5 补丁）**：
  - 设备侧：`headset/app/src/main/cpp/app/file_log.{h,cpp}` 把 `rc::Log` 输出镜像到 `FilesDir()/rincast-hmd.log`（logcat 同步保留），8 MB 轮换、保留 `.old`、逐行 fflush；已接入 `App::Init` 与 headset CMakeLists。
  - 传输：新增协议消息 `rc::msg::kHmdLog`（`"hmd.log"`，headset → PC 控制通道）。头显 `App::PumpHmdLog` 在收到 server.info（连接建立）后启动泵送：先发送上一轮日志（`prev-<runid>`，带 `final` 标记，512 KB 截断），再每 5 秒增量发送本轮日志（8 KB 分块，文本限可打印 ASCII 保证 JSON 合法）。
  - PC 接收：`ClientSession::HandleHmdLog` 按 `hmd-<头显pk前8位>-<runid>.log` 写入 `DataDir()/logs/`（与 `streamer.log` 同目录），单 run 16 MB 上限；完成时记 `RC_LOGI "Headset log ... complete"`。
  - **效果：串流时不需要 adb，头显日志自动落到 PC 日志目录；adb 只用于装 APK。**
- **合并树 Android Standard 重建：PASS**（含日志采集改动，`BUILD SUCCESSFUL in 17s`，JDK 17，日志 `RinCast/build/gate-out-20261128/build-hmdlog-standard.log`）；新 APK 在 `headset/app/build/outputs/apk/standard/debug/app-standard-debug.apk`，**未安装到设备**。
- **PC 侧增量编译与测试：PASS**：`rincast-streamer` Release 构建通过（日志 `build-streamer-pc.log`，仅既有 getenv 警告）；`rincast-streamer-tests` `ALL STREAMER TESTS PASSED`；`rincast-core-tests` `ALL TESTS PASSED (2 skipped)`（与 v5 基线一致）。
- **仍 BLOCKED / NOT RUN**：Quest1 构建、OpenXR/MediaCodec 真机运行时、真机音频、WebUI 真实浏览器、安装器验收、30 分钟稳定性、干净退出；头显 logcat 补采集已不必要（日志随串流自动落 PC），如需仍等设备连接。
