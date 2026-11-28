# RinCast 头显日志/开关日志改动审核记录与修复（对 REVIEW_HMDLOG_AND_SETTINGS_LOG_20261128.md 的复核）

- **日期**：2026-11-28
- **审核对象**：`C:\Users\wzy\Desktop\RinCast-v5-test-20261128\REVIEW_HMDLOG_AND_SETTINGS_LOG_20261128.md` 及其描述的工作树改动
- **仓库路径**：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`
- **所在分支**：`v5-merge-test`（工作树未 commit，`main` 未动）
- **本文用途**：逐项核实对方改动声明 → 列出找到的问题 → 记录本轮修复与验证证据。**结论先行：对方改动整体质量较高，6 项声明核实全部属实；其文档第 5 节自认未修的 2 个边界 bug 属实，本轮已修复，另有 3 处文档瑕疵。更正：本审核曾把 `audioDevices` 误判为设备名列表（PII）并从日志剔除，经用户指正它是音频路由开关，已撤回剔除、恢复日志并留下注释防止后人重蹈（见 §2.3）。**

---

## 1. 对方声明的逐项核实结果

| 对方声明 | 核实结论 |
|---|---|
| §2.1.1 `prev-` 512KB 截断方向 bug（读头不读尾）+ `ftell<0` 强转 OOM | **属实，修复正确**。现为 `skip = size - kMaxPrevBytes` 尾读，含 `size > 0` 防护、截断 banner 提示行，日志措辞已与行为一致 |
| §2.1.2 `HmdLogText` 保留合法 UTF-8（原实现 `>= 0x7f` 全变 `?`） | **属实，校验逻辑正确**。过长编码（`c >= 0xC2`）、UTF-16 代理区（`ED A0..`）、超 `U+10FFFF`（`F4 90..`）均已排除；连续校验合法才整段保留 |
| §2.1.3 8MB 轮换代次 `g_generation` + `clearerr` + 断线重连保留 offset | **属实**（atomic release 语义正确；重连 `fseek` 到已发 offset 正确）。**但其 review 点 2 指出的"断线期间轮换"边界未修，见第 2 节** |
| §2.1.4 `HandleHmdLog` 改用 `StrField/BoolField`（A92）+ 每块 flush | **属实**。`json_field.h` 语义核对无误（错型返回默认值，不抛异常）；flush 仅在非空块后执行，无热路径压力 |
| §2.2 双端全开关 diff 日志、剔除敏感键 | **属实**。我逐键比对了两端 `ToJson()` 实现：头显 9 个剔除键、PC 7 个剔除键全部真实存在；`ToJson(true)` 确实不含 `cloudRefreshToken`；头显唯一绕过 `SaveSettings` 的直调点是首启密钥生成（密钥本就在剔除列表，合理豁免）；WebUI 有 intent 合并机制，滑块不会刷屏（对方 review 点 3 的担忧可关闭） |
| §4 未动 `kProtocolVersion`、UI/foveation、v5 补丁 | **属实**。`kProtocolVersion == 3` 未变；工作树 41 文件与"叠加 6 文件"声明一致 |

## 2. 本轮找到并已修复的问题

### 2.1 断线期间 8MB 轮换 → 陈旧 offset 错位（代码 bug，对方文档 §5.2 自认未修）

**问题**：`PumpHmdLog` 重开文件分支只做 `fseek(m_hmdLogOffset)`，不比较代次。若断线期间发生轮换，旧 offset（指向旧文件内容）会被 `fseek` 到新文件上，PC 端丢失新文件开头 `offset` 字节。

**修复**（`app.cpp` `PumpHmdLog` 重开分支）：

```cpp
if (curGen != m_hmdLogGen) m_hmdLogOffset = 0;  // rotated while we had no handle open
```

### 2.2 8KB 分块劈开多字节 UTF-8 字符（代码 bug，对方文档 §5.1 自认未修）

**问题**：分块边界落在多字节字符中间时，前块尾部 lead 字节与后块头部 continuation 字节各变成 `?`，每个被劈的字符最多产生 4 个 `?`。中文日志每 ~8KB 就可能中招一次。

**修复**（`app.cpp`）：

- 新增 `HmdLogBoundary()`：返回缓冲区内最长"完整字符前缀"长度，字符判定与 `HmdLogText` 完全同口径（非法 lead 按 1 字节计，不存在死循环）。
- 实时流路径（`drainLive`）：非 EOF 读按边界截断发送，余量 `fseek(SEEK_CUR)` 回退给下次泵送；EOF 时原样发送（文件本身截断在字符中间，无更好选择）。
- `prev-` 整读路径：非末块按边界修剪 chunk；末块原样发送。

### 2.3 `audioDevices` 剔除——**误判，已撤回**（`pc/streamer/src/settings.cpp`）

本审核最初把 `audioDevices` 当成音频设备名列表（PII）加进了 `PcSettingsForLog` 的剔除列表。**经用户指正核实，这是误判**：`settings.h:130` 的定义是

```cpp
std::string audioDevices = "auto";  // auto | rincast | steam | system
```

它是 4 选 1 的**音频路由功能开关**，`FromJson` 会把非法值钳制回 `"auto"`（`settings.cpp:198-199`），不含任何设备名，无隐私问题；音频路由出问题时这是关键排查项。

**处置**：已从剔除列表移除、恢复默认打日志，并在 `PcSettingsForLog` 注释里写明 "audioDevices is the audio routing switch, not a device list - it stays in the log on purpose"，防止后人重蹈。

**教训**：`trustedDevices` 是设备列表、`audioDevices` 是枚举开关，字段名相似但语义完全不同——判断 PII 必须以字段定义和输入校验逻辑为准，不能只看字段名。

## 3. 对方文档的瑕疵（不改其文件，仅在此记录）

1. **§3 构建命令不实**：`cmake --build build --target rincast-streamer ...` —— 实际构建树是 `build/pc`（`build` 根目录没有 `rincast-streamer` 目标）；且 VS 生成器下一次 `--build` 只接受一个 `--target`；`rincast-streamer-tests.exe` 实际路径是 `build\pc\bin\Release\`，文档写的 `.\build\bin\Release\` 不存在。
2. **§3 "Android BUILD SUCCESSFUL in 9s" 无法复核**：本机复建为 17s；构建通过属实，时长数字存疑，不影响结论。
3. **§2.2 键名小出入**：initial 行格式串里是 `frameGen=`，changed 行里实际键名是 `frameGeneration`；描述性偏差，代码无问题。

## 4. 本轮修复的构建与测试证据（全部在修复之后执行）

| 检查项 | 结果 |
|---|---|
| Android Standard Debug 重建（含三处修复） | **PASS**（`BUILD SUCCESSFUL in 17s`，日志 `build/gate-out-20261128/build-review-fix-standard.log`，无新增警告） |
| PC `rincast-streamer` Release 重建 | **PASS**（仅既有 `client_session.cpp(51)` `getenv` 警告） |
| `rincast-streamer-tests` | **PASS**（`ALL STREAMER TESTS PASSED`） |
| `rincast-core-tests` | **PASS**（`ALL TESTS PASSED (2 skipped)`，与基线一致） |
| `test-generation-contracts.py` | **PASS** |
| `test-setting-sync.py`（float 修复版） | **PASS** |
| `test-pc-video-settings.py` | **PASS**（`Ran 5 tests ... OK`） |
| 撤回 `audioDevices` 剔除后 PC 复验（`build-revert-audiodevices.log`） | **PASS**（streamer 重建 + `ALL STREAMER TESTS PASSED`；该文件仅 PC 侧，Android 不受影响） |

## 5. 红线遵守情况（本轮审核修复）

- 未修改 `main`，未 commit / push；未自动运行 PC EXE；未安装 APK。
- 修复仅触及 `headset/.../app/app.cpp` 与 `pc/streamer/src/settings.cpp` 两个文件；未动协议、未动对方其余改动、未动既有 UI/foveation 与 v5 补丁。

## 6. 遗留事项（继承原审核文档 §5.4）

1. **单测缺口仍在**：`HandleHmdLog`（畸形字段/路径消毒/16MB 上限）与 `HmdLogText/HmdLogBoundary`（UTF-8 清洗/边界截断）无专门单测，建议合并前补齐。
2. `LogPcSettingsDiff` 只遍历 `after` 的键：键被删除时不产生日志（当前设置 schema 固定，无实际影响）。
3. **真机端到端验证 BLOCKED**（待用户连接 PICO 4 并确认安装 APK）：串流后核对 PC `DataDir()/logs/hmd-*.log` 内容完整性（本轮修的 UTF-8 边界与轮换衔接只能在真机长会话里真正验证）。

## 7. 给下一个 AI 的建议

1. 本轮修复后 `v5-merge-test` 工作树 = v5 补丁 + 日志采集（我）+ 开关日志与加固（对方）+ 审核修复（我），**全部未 commit**。
2. 若要继续迭代日志功能，先读 `SESSION_RECORD_20261128.md` 与本文，不要重做已修的边界处理。
3. 真机验证时重点看三样：`hmd-*.log` 里中文是否完好（验 §2.2 修复）、长会话跨 8MB 轮换时 PC 文件是否无缺段（验 §2.1 修复）、断线重连后 PC 文件是否无重复段。
