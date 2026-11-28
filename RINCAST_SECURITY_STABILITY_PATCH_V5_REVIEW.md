# RinCast v5 安全/稳定性补丁复核

- 审查日期：2026-11-28
- 补丁：`C:\Users\wzy\Downloads\rincast2_security_stability_audit_fixes_v5.patch`
- SHA-256：`2d0cfda2338ecfb569d942109bc0a87b53c8ecc5640583063d479798ac93cde9`
- 补丁规模：32 个文件，646 行新增，159 行删除，1,540 行
- 审查方式：从当前产品源码建立独立沙箱，真实应用 v5 补丁，执行静态审查、契约测试、Go 测试和 PC/Android 构建证据核对；未把 v5 应用到产品工作树。

## 结论

**v5 已消除 v4 的确定性测试阻塞，可以作为合并候选；但严格按此前 6.3 原文，仍有一处验收口径没有闭环。**

v5 相对 v4 只有两处实质变化：

1. 修正 `TestExportAccount` 对 session 顺序的错误假设，v4 的 flaky test 已修复。
2. 在 `UpdateUserName` 注释中明确“改名保留 `TokenVersion`，不注销现有会话”，但实现行为没有改变。

因此：

- 如果产品意图确实是“改名不注销会话”，v5 的实现和注释一致，**主体可以合并**。
- 如果此前 6.3 的“`ChangePassword` 与 `UpdateUserName` …… 原子递增 `TokenVersion`”是硬性验收要求，那么 v5 **仍未满足该条**；需要修改实现，或正式修订验收文字。仅增加注释不能等同于完成该要求。

**决策记录（2026-11-28，用户拍板）：** 正式产品语义采用“改名保留会话”——`UpdateUserName` 只更新显示名，不递增 `TokenVersion`、不注销现有会话；`ChangePassword` 维持原子递增。此前 6.3 验收文字按此口径修订，v5 的实现与修订后的验收一致，该合并条件解除。

## v4 两项问题的闭环情况

### 1. `TestExportAccount` 顺序依赖：已修复

v5 的 `server/server_test.go:362-377` 不再假设 `Sessions[0]` 是 PC session，而是按 `deviceId == "pc-1"` 查找：

```go
if out.User["email"] != "ana@example.com" || len(out.PCs) != 1 || len(out.Headsets) != 1 || len(out.Sessions) != 2 {
    t.Fatalf("incomplete export: %s", raw)
}
if out.PCs[0]["name"] != "Desk" {
    t.Fatalf("incomplete export: %s", raw)
}
var pcSession map[string]any
for _, session := range out.Sessions {
    if session["deviceId"] == "pc-1" {
        pcSession = session
        break
    }
}
if pcSession == nil || pcSession["deviceName"] != "Desk" {
    t.Fatalf("incomplete export: %s", raw)
}
```

实测：

- `go test ./...`：PASS
- `TestExportAccount -count=100`：PASS
- 3 个并发测试 `-count=20`：PASS
- `go vet ./...`：PASS

v4 的顺序依赖型失败已在 v5 中闭环。

### 2. `UpdateUserName` 的 `TokenVersion` 语义：已注明，但未改变实现

v5 的 `server/store.go:196-199` 增加注释：

```go
// UpdateUserName atomically updates only the user's display name on the live record
// (without clobbering concurrent password/TokenVersion changes; renaming intentionally
// preserves TokenVersion so active sessions are not kicked).
func (s *Store) UpdateUserName(userID, name string) (*User, error) {
```

函数仍只更新 `Name`，没有执行 `u.TokenVersion++`。这意味着：

- 改名不会使已有 access token 失效；
- 改名不会撤销 refresh token；
- 与现有 `TestNameLengthsBounded` 的行为一致。

从安全设计看，“改名不注销会话”是合理选择；但它与此前 6.3 原文中“`UpdateUserName` …… 原子递增 `TokenVersion`”不一致。v5 做的是**明确设计语义**，不是**实现该条验收要求**。

## 实测结果

| 检查 | 结果 | 说明 |
|---|---|---|
| v5 补丁 `git apply --check` | PASS | 32 个文件全部适用 |
| 隔离沙箱 `patch -p1` | PASS | 真实应用成功 |
| 反向 dry-run | PASS | 证明补丁完整存在 |
| `test-generation-contracts.py` | PASS | 静态契约通过 |
| `test-generation-contracts.py --self-test` | PASS | 148 + 9 + 6 = 163 个注入回归全部被拦截 |
| `test-decoder-contracts.py` | PASS | 4 个注入回归被拦截 |
| `test-i18n-integrity.py` | PASS | 字符集覆盖 100% |
| `test-pc-video-settings.py` | PASS | 5/5 |
| `test-thumbstick-contracts.py` | PASS | 17/17 |
| `node --check app.js` / `i18n.js` | PASS | 仅语法检查 |
| `test-setting-intents.mjs` | PASS | 26 项；DOM/native bridge 为桩，不是浏览器验收 |
| `test-setting-sync.py` 原样 | FAIL | 既有测试夹具遗漏 `float` 字段，不是 v5 回归 |
| `test-setting-sync.py` 临时修正字段类型后 | PASS | 完整 CPU harness 通过；并发保存、40 轮交替、静态守卫均 PASS |
| 安装/卸载 PowerShell parser | PASS | 只解析，未执行安装脚本 |
| Go `go test ./...` | PASS | 便携 Go 1.26.1，真实执行服务端测试 |
| `TestExportAccount -count=100` | PASS | 验证 v5 已消除 session 顺序依赖 |
| Go 并发测试 `-count=20` | PASS | 3 个并发测试连续运行 20 轮 |
| Go `go vet ./...` | PASS | 无输出，退出码 0 |
| Go `-race` | 未执行 | 本机 Git Bash 环境没有 `gcc`，无法启用 cgo/race |
| PC CMake + MSVC Release 全量构建 | PASS（复用 v4 证据） | v5 的 PC 源文件与 v4 完全相同 |
| `rincast-core-tests.exe` | PASS（复用 v4 证据） | `ALL TESTS PASSED (2 skipped)` |
| Android 双版本构建 | Standard PASS；Quest1 环境阻塞 | v5 的 Android/C++ 文件与 v4 完全相同；v4 的 Standard APK 已生成，Quest1 在 CMake configure 阶段长时间无进展，已停止，无编译错误输出 |
| WDK 音频驱动构建/真机音频 | 未执行 | 当前没有 WDK 依赖 |
| OpenXR compositor/真机空帧验收 | 未执行 | 只能确认源码路径和 Android 编译 |
| WebUI 真实浏览器验收 | 未执行 | 未启动 Streamer GUI；只完成语法与桩测试 |
| EXE 安装/运行 | 未执行 | 按约束未自动运行或安装 PC 端程序 |

## 额外检查：`test-setting-sync.py` 的失败归因

原样运行：

```text
File "tools/test-setting-sync.py", line 306, in main
    assert set(re.findall(r'changed\.contains\("(\w+)"\)', expression)) == keys
AssertionError
```

根因是测试脚本第 305 行只从 `settings.h` 的 Video 段提取：

```regex
(?:bool|int|std::string)
```

但当前产品树中的 `foveaSize` 和 `foveaPeriphery` 是 `float`。脚本因此漏掉这两个真实的重启触发器，随后在断言中把它们误判为“多余项”。

对照结果：

- 当前未应用 v5 的产品树：同样失败；
- v4 沙箱：同样失败；
- v5 沙箱：同样失败；
- 三处的 `ApplySettingSideEffects` 表达式和 `settings.h` 字段完全一致。

所以这是**当前工作树既有的测试夹具问题**，不是 v5 引入的回归。临时把类型集合放宽为 `bool|int|float|std::string` 后，完整设置同步 CPU harness 通过：

```json
{
  "status": "PASS",
  "concurrentSaveReport": "PASS",
  "round7StaticGuards": "PASS",
  "alternatingRounds": 40,
  "pendingAfter200Edits": 3
}
```

该临时修正没有写回产品树或补丁。

## 6.1–6.6 / 7.1–7.5 状态

| 项目 | 状态 | 证据 |
|---|---|---|
| 6.1 PC token 审批 | 已修复 | lookup/approve 允许 `web + pc`，headset 被拒绝 |
| 6.2 `RunAsync` UAF/句柄累积 | 已修复 | 可 join 任务列表、完成标记、关闭时统一 join；PC 构建通过 |
| 6.3 Refresh 轮换与改密并发 | 已修复 | 单事务轮换、CAS 改密、并发测试通过 |
| 6.3 `UpdateUserName` TokenVersion | 已闭环（2026-11-28 决策） | 确认“改名保留会话”为正式语义，验收文字已修订；v5 实现与口径一致 |
| 6.4 OpenXR `viewsValid == false` | 已修复 | 跳过 `RenderEyes`、清空 layers、layer 提交受门控、`xrEndFrame` 仍成对调用 |
| 6.5 未知/空 DeviceKind 失败关闭 | 已修复 | `requireKinds` 直接比较 claim，空值/未知值拒绝 |
| 6.6 AutoTune 语义 | 已修复 | `foveaOn = squeeze`、`foveaPossible = gazeFoveation && !externalEyeTracking` |
| 7.1 重置校准失败反馈 | 已修复 | 检查 `!r || r.ok === false || !r.settings`，增加异常捕获 |
| 7.2 注视点徽章后端真值 | 已修复 | 后端下发 `headsetFoveaEffective`，前端直接消费 |
| 7.3 安装目录保护 | 已修复 | 仅空目录或带 `.rincast-install` 的目录可复用 |
| 7.4 音频长休眠 64 位溢出 | 已修复 | presentation position 保持 64 位，单次 DMA displacement 钳制 |
| 7.5 `SessionKeys::valid` 失败安全 | 已修复 | 默认 `false`，仅 KDF 成功后设为 `true` |

## 其他观察

- v5 没有重新引入 v3 的权限回归：5 个敏感账户/设备管理路由仍为 `web` only。
- v5 没有改变 refresh token 的 token-family 撤销语义。logout 删除当前 hash 是正确修复，但不能把它描述为完整的 token-family 撤销。
- v5 相对 v4 的 25 个 `pc/`、`headset/`、`shared/`、`audio-driver/` 补丁触及文件逐字节一致，差异为 0。因此复用 v4 的 MSVC 构建、核心测试和 Android 构建证据是合理的；没有为了重复相同编译而再造一套产物。
- Android Quest1 阻塞发生在 CMake configure：C/C++ 编译器 ABI 检查已成功，但 CMake 随后长时间无 CPU 进展、无 `clang/ninja` 子进程；Gradle 线程dump显示主任务在等待异步工作完成。已停止该构建，日志没有编译错误，因此记录为环境/工具链阻塞，不记为源码编译失败。
- WDK、OpenXR compositor、真实浏览器、真机音频和 EXE 安装运行仍未验证。编译通过和静态契约不能替代这些运行时验收。

## 最终判定

- **v4 flaky test：** 已修复。
- **改名保留会话的设计语义：** 已在代码注释中明确。
- **6.3 原文验收：** 已于 2026-11-28 决策闭环：正式语义为“改名保留会话”，验收文字按此修订；v5 实现与修订后口径一致。
- **当前可合并性：** **可合并（条件已解除）**。v5 已应用至产品测试分支 `v5-merge-test`（工作树未 commit，`main` 未动）；剩余验收项见手工测试文档。

建议在合并前顺手修正 `tools/test-setting-sync.py` 的字段类型正则，把 `float` 纳入提取范围，避免后续继续产生与产品代码无关的假失败。
