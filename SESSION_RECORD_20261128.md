# RinCast v5 合并执行与新功能会话记录（2026-11-28 下午）

- 执行者：ZCode（本会话）
- 前置文档：`HANDOFF_RINCAST_V5_20261128.md`（本文是该文档第 1、11 节的落地记录 + 后续扩展工作的完整说明）
- 仓库：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`
- 本文用途：供后续 AI / 工程师接手时快速了解本会话做了什么、证据在哪、还剩什么

---

## 1. 会话开始时的状态

- 产品树在 `main` HEAD `a6c10063dd0c8e0285b75c33db4e1d56b8f29974`，有 15 个文件的既有 UI/foveation 未提交改动（未触碰）。
- v5 安全/稳定性补丁（32 文件，SHA-256 `2d0cfda2338ecfb569d942109bc0a87b53c8ecc5640583063d479798ac93cde9`）已完成沙箱审查与真机实测，**未合入产品树**，判定"有条件可合并"，唯一阻塞项是 `UpdateUserName` 的 TokenVersion 语义待拍板。
- `tools/test-setting-sync.py` 存在基线假失败（正则缺 `float`）。
- 头显日志只能靠 adb 实时 logcat 采集，上次真机测试采集失败（USB 断连）。

## 2. 用户决策（本会话拍板）

| 决策 | 内容 |
|---|---|
| `UpdateUserName` 语义 | **正式采用"改名保留会话"**：不递增 `TokenVersion`、不注销现有会话；`ChangePassword` 维持原子递增。6.3 验收文字按此修订，v5 实现与修订后口径一致，合并条件解除。 |
| 头显日志采集 | **不要 adb 采集**。要求串流时不连 adb 也能采集日志 → 本会话实现了走串流控制通道的自动日志同步（见第 5 节）。 |

## 3. v5 合并执行

1. **备份**：`C:\Users\wzy\Desktop\RinCast-v5-test-20261128\merge-backup-20261128\`（合并前 `git status` + 完整 `git diff --binary`）。
2. **分支**：自 `main` HEAD 创建 `v5-merge-test`，校验补丁 SHA-256 一致后 `git apply --check` PASS → 应用补丁。**未 commit，`main` 未动。**
3. **文档决策落地**：`RINCAST_SECURITY_STABILITY_PATCH_V5_REVIEW.md`（结论/状态表/最终判定三处）、`RINCAST_V5_MANUAL_TEST_PLAN.md`、仓库与桌面两份 `HANDOFF_RINCAST_V5_20261128.md` 均已写入决策记录。

## 4. 基线修复与门禁结果

- **float 夹具**：`tools/test-setting-sync.py:305` 正则 `(?:bool|int|std::string)` → `(?:bool|int|float|std::string)`。修复后合并树上原样运行 **PASS**，基线假失败闭环。
- **沙箱等价性**：v5 触及的 9 个 `server/`、`shared/` 文件与 v5 沙箱逐字节一致（仅 CRLF 行尾差异，`diff --strip-trailing-cr` 全 SAME），因此沙箱的 go test / go vet / 100 次导出 / 并发测试证据直接覆盖合并树。本机未找到 go.exe，Go 门禁未在合并树重跑。
- **合并树快速门禁重跑（全部 PASS）**：test-generation-contracts、test-decoder-contracts、test-i18n-integrity、test-pc-video-settings、test-thumbstick-contracts、test-shader-coordinate-pixels、test-setting-sync（修复后）、test-setting-intents.mjs、WebUI JS 语法检查。
- **PC 侧编译与测试（全部 PASS）**：
  - `rincast-streamer` Release 增量构建通过（`build/gate-out-20261128/build-streamer-pc.log`，仅既有 `getenv` 警告，非本次改动）。
  - `rincast-streamer-tests`：`ALL STREAMER TESTS PASSED`。
  - `rincast-core-tests`：`ALL TESTS PASSED (2 skipped)`，与 v5 基线一致。
- **Android Standard 构建（全部 PASS）**：合并后两轮构建通过（v5 合并轮 `build-v5-merge-standard.log`，日志采集轮 `build-hmdlog-standard.log`，均 JDK 17 `--offline`）。产物：`headset/app/build/outputs/apk/standard/debug/app-standard-debug.apk`，**未安装到设备**。

## 5. 本会话新增功能：头显日志采集（不依赖 adb）

**目标**（用户要求）：串流时不连 adb，头显日志也要能采集到证据。

**架构**：三段式——设备内落盘 → 串流控制通道推送 → PC 日志目录落盘。

```
头显 app                                PC streamer
rincast-hmd.log（逐行 flush + 8MB 轮换）  DataDir()/logs/hmd-<pk8>-<run>.log
   │  连接建立(server.info)后：              （与 streamer.log 同目录）
   ├─ ① 先推上一轮日志 prev-<runid>（final 标记，512KB 截断）──▶ 追加写入
   └─ ② 每 5 秒增量推本轮日志（8KB 分块）──────────────────▶ 追加写入
```

**改动文件**（均在 `v5-merge-test` 工作树，未 commit）：

| 文件 | 改动 |
|---|---|
| `shared/include/rc/protocol.h` | 新增消息类型 `rc::msg::kHmdLog`（`"hmd.log"`，headset → PC） |
| `headset/.../app/file_log.h/.cpp`（**新文件**） | `rc::Log` sink：日志镜像到 `FilesDir()/rincast-hmd.log`，logcat 同步保留；逐行 fflush、8MB 轮换、保留 `.old`；暴露 `FileLogPath/FileLogPrevPath/FileLogRunId` |
| `headset/.../app/app.h/.cpp` | `StartFileLog` 接入 `App::Init`；新增 `PumpHmdLog/StopHmdLogPump`：连接建立后先发上轮日志（含崩溃前证据），再每 5 秒增量发本轮；文本限可打印 ASCII 保证 JSON/UTF-8 合法 |
| `headset/.../cpp/CMakeLists.txt` | 源码列表加 `app/file_log.cpp` |
| `pc/streamer/src/session/client_session.h/.cpp` | `HandleHmdLog`：按 `hmd-<头显pk前8位>-<runid>.log` 写入 `DataDir()/logs/`，run id 白名单消毒，单 run 16MB 上限，`final` 时记 `RC_LOGI "Headset log ... complete"` |

**设计要点**：

- 崩溃韧性：头显端逐行 fflush，进程崩了文件仍在设备；`prev-` 机制保证下一轮一连上 PC 就自动补投上一轮日志。
- 防御：run id 服务端消毒（防路径注入）；单 run 16MB 封顶；文本 ASCII 化（nlohmann dump 不会因非法 UTF-8 抛异常）。
- 通道安全：走既有可靠有序控制通道（`kMaxControlMessageBytes = 4MB` 自动分片），复用会话鉴权，无新增攻击面。
- **效果：adb 只用于装 APK；日志采集零 adb 依赖，证据自动落在 PC 的 `logs/` 目录。**

## 6. 当前状态快照

| 项目 | 状态 |
|---|---|
| 分支 | `v5-merge-test`（自 `a6c1006` 创建） |
| v5 补丁 | 已应用，未 commit |
| 日志采集功能 | 已实现并编译/测试通过，未 commit |
| `main` | 未动 |
| commit / push | 未执行（等用户指示；远端只允许 `new_origin`） |
| APK | 已构建，**未安装**（等用户确认 + 设备连接） |
| 用户既有 UI/foveation 改动 | 原样保留在工作树 |

**本会话净新增/修改的产品文件**（叠加在 v5 补丁与既有脏树之上）：

```text
新增  headset/app/src/main/cpp/app/file_log.h
新增  headset/app/src/main/cpp/app/file_log.cpp
修改  headset/app/src/main/cpp/CMakeLists.txt
修改  headset/app/src/main/cpp/app/app.h
修改  headset/app/src/main/cpp/app/app.cpp
修改  shared/include/rc/protocol.h
修改  pc/streamer/src/session/client_session.h
修改  pc/streamer/src/session/client_session.cpp
修改  tools/test-setting-sync.py            （float 夹具修复）
修改  RINCAST_SECURITY_STABILITY_PATCH_V5_REVIEW.md（决策记录）
修改  RINCAST_V5_MANUAL_TEST_PLAN.md        （决策记录）
修改  HANDOFF_RINCAST_V5_20261128.md ×2     （决策记录 + 执行记录）
```

## 7. 尚未完成 / BLOCKED

1. **真机端到端验证日志链路**：装新 APK（需用户确认）→ 串流一次 → 查 PC `DataDir()/logs/hmd-*.log` 是否生成、内容是否完整。当前 `adb devices` 为空，设备未连接。
2. **commit**：全部改动在工作树未提交，等用户指示。
3. 延续交接文档的既有 BLOCKED 项：Quest1 构建（CMake configure 卡住）、OpenXR `viewsValid == false` 真机路径、MediaCodec 真机、真机音频、WebUI 真实浏览器、安装器验收、30 分钟稳定性、干净退出。
4. 头显 logcat 补采集：**已不必要**（日志随串流自动落 PC），如仍需要则等设备连接。

## 8. 操作红线（延续，未变）

1. PC 端 EXE 禁止自动运行/安装；不自动拉起 `RinCast Streamer.exe`。
2. Git 远端只用 `new_origin`；未要求不得 commit/push。
3. 不得清理既有未提交工作（UI/foveation + 本会话改动都在工作树）。
4. APK 安装授权仅限当次构建，新 APK 需先确认。
5. 保持 foveation 自动档语义（`foveaSize/foveaPeriphery = 0` 为 Auto）。
6. `EncodeJob` 字段名用 `job.width/height`，不是 `encWidth/encHeight`。
7. Git Bash adb 路径转换坑：需要时 `export MSYS_NO_PATHCONV=1`。

## 9. 给下一个 AI 的建议

1. 先读 `HANDOFF_RINCAST_V5_20261128.md`（全文 + 第 11 节执行记录），再读本文。
2. 核对 `git status`：分支应为 `v5-merge-test`，既有脏树 + v5 + 日志采集改动应原样在。
3. 用户连上 PICO 4 后：确认装 APK → 真机串流 → 验证 `logs/hmd-*.log` 端到端链路（这是本会话功能的首个真机证据，当前只有编译与离线测试证据）。
4. 验证通过后，按用户指示 commit（建议拆两笔：v5 合并、日志采集功能）。
5. 所有结果按 PASS / FAIL / BLOCKED 记录，不得把未执行项写成通过。

---

## 12. 状态更新（2026-11-28 晚：工作树已分层提交）

经用户授权（"按你的想法来"），`v5-merge-test` 上的累积改动已按功能边界拆成 6 笔本地 commit——利用当日早间的 worktree 备份补丁实现了 UI 基线与 v5 的**字节级分层**（备份补丁先 stage 提交为基线，v5 补丁在其上 stage 提交，与审查记录的补丁规模 646+/159- 完全吻合）。**`main` 未动，未 push。**

| Commit | 内容 |
|---|---|
| `6ba45ae` | UI/foveation WIP 基线（用户既有未提交工作，来自备份补丁） |
| `82d0c2b` | v5 安全/稳定性补丁（32 文件，byte-exact） |
| `b4c81d2` | 头显日志链路 + 全开关审计日志 + 评审加固 + float 夹具修复 |
| `2be3f82` | 发版前修复：THROW STACK 诊断改 `RINCAST_DIAG_THROW_STACK=1` 门控、去重 `g_instance`、index.html 回退文案中性化 |
| `dc8a83e` | 文档入库 + v1-v4 评审归档至 `docs/archive/` |
| `31c35c1` | 参数口径统一：新增 `rc::bounds`（`shared/include/rc/settings_bounds.h`）单一事实源，三端对齐 |

参数统一明细：`foveaSize` 全端统一 `[0.20, 0.80]`（原 PC 钳制 0.10 / PC UI 0.15 / 头显 0.20）；`foveaPeriphery` UI min 0.20→0.25；VR 码率滑块 min 20→10；桌面码率滑块 10-150→5-200；色彩增强滑块 100% 改映射到真实钳制上限 0.50/0.35（原映射 0.45/0.30 导致区间顶部经 UI 不可达）。

同步整理：`dist/`（243 个历史测试包）改名保留为 `dist-old-20261128/`，下次打包输出全新 `dist/`。

提交后全部门禁复跑 PASS：PC streamer 构建+测试、Android Standard 构建、generation contracts、setting-sync、pc-video-settings、setting-intents。工作树已无未提交的跟踪文件改动；剩余待办不变（真机端到端验证、外壳/安装器 i18n、开发者开关收纳、签名构建），未 push。
