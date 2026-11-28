# RinCast v3 安全/稳定性补丁复核

- 审查日期：2026-11-28
- 补丁：`C:\Users\wzy\Downloads\rincast2_security_stability_audit_fixes_v3.patch`
- SHA-256：`14b6b980171cbda720984343b88f6c7bf6f2693c36bf9469c0c4d772ac2cbebf`
- 补丁规模：31 个文件，610 行新增，150 行删除
- 审查方式：从当前产品源码建立独立沙箱，真实应用 v3 补丁，执行静态审查、契约测试、Go 测试、PC 构建和 Android 双版本构建；未把 v3 应用到产品工作树。

## 结论

**当前版本不能合并。**

v3 修复了 v2 的确定编译阻塞、并发改密 TOCTOU 和已完成异步线程句柄累积，新增的 Go 安全测试也真实通过。但 v3 同时把 5 个敏感路由从 v2 的 `web` only 重新扩大为 `web + pc`：

- `PATCH /api/v1/me`
- `DELETE /api/v1/me`
- `GET /api/v1/me/export`
- `DELETE /api/v1/pcs/{id}`
- `DELETE /api/v1/headsets/{id}`

这违背原审计 SEC-05 的 least-privilege 目标：headset token 只能连接/查询，PC token 只能心跳/长轮询/注册自身。PC token 一旦被窃取，现在可以导出账户数据、删除账户、删除任意同账户 PC 或 headset。属于**安全回归**，不是单纯的测试兼容问题。

在恢复上述路由为 `web` only，并相应更新旧测试后，v3 可以重新进入合并候选。

## 实测结果

| 检查 | 结果 | 说明 |
|---|---|---|
| v3 补丁应用 | PASS | `patch -p1` 真实应用到隔离沙箱 |
| 反向 dry-run | PASS | 证明补丁完整存在，不是空应用 |
| `test-generation-contracts.py` | PASS | 静态契约通过 |
| `test-generation-contracts.py --self-test` | PASS | 148 + 9 + 6 = 163 个注入回归全部被拦截 |
| `test-decoder-contracts.py` | PASS | 4 个注入回归被拦截 |
| `test-i18n-integrity.py` | PASS | 字符集覆盖 100% |
| `test-pc-video-settings.py` | PASS | 5/5 |
| `test-thumbstick-contracts.py` | PASS | 17/17 |
| `node --check app.js` / `i18n.js` | PASS | 仅语法检查 |
| `test-setting-intents.mjs` | PASS | 26 项；DOM/native bridge 为桩，不是浏览器验收 |
| 安装/卸载 PowerShell parser | PASS | 只解析，未执行安装脚本 |
| Go `go test ./...` | PASS | 使用便携 Go 1.26.1，真实执行服务端测试 |
| Go 并发测试压力重复 | PASS | 3 个并发测试连续运行 20 轮通过 |
| PC CMake + MSVC Release 全量构建 | PASS | Visual Studio 17 2022，x64，`RINCAST_CORE_TESTS=ON` |
| `rincast-core-tests.exe` | PASS | `ALL TESTS PASSED (2 skipped)`；跳过项为时序敏感测试，因为检测到 Streamer 正在运行 |
| Android `assembleStandardDebug` | PASS | NDK arm64-v8a 构建成功 |
| Android `assembleQuest1Debug` | PASS | NDK arm64-v8a 构建成功；两版本合计 73 个任务全部执行 |
| WDK 音频驱动构建/真机音频 | 未执行 | 当前没有 WDK 依赖 |
| OpenXR compositor/真机空帧验收 | 未执行 | 只能确认源码路径和 Android 编译 |
| WebUI 真实浏览器验收 | 未执行 | 未启动 Streamer GUI；只完成语法与桩测试 |
| EXE 安装/运行 | 未执行 | 按约束未自动运行或安装 PC 端程序 |

## 阻塞项：PC token 重新获得账户管理权限

### 证据

v3 的 `server/api.go:93-109` 将以下路由从 v2 的 `"web"` 扩大为 `"web", "pc"`：

```go
mux.HandleFunc("PATCH /api/v1/me",
    s.limited(s.authed(s.requireKinds(s.handleUpdateMe, "web", "pc"))))
mux.HandleFunc("DELETE /api/v1/me",
    s.limited(s.authed(s.requireKinds(s.handleDeleteMe, "web", "pc"))))
mux.HandleFunc("GET /api/v1/me/export",
    s.limited(s.authed(s.requireKinds(s.handleExportMe, "web", "pc"))))
mux.HandleFunc("DELETE /api/v1/pcs/{id}",
    s.limitedBy(s.pcLimiter, s.authed(s.requireKinds(s.handleDeletePC, "web", "pc"))))
mux.HandleFunc("DELETE /api/v1/headsets/{id}",
    s.authed(s.requireKinds(s.handleDeleteHeadset, "web", "pc")))
```

原审计 `RINCAST_CODE_REVIEW_QUESTIONS.md` 的 SEC-05 明确要求：

- headset 只允许连接、查询可用 PC、必要遥测；
- PC 只允许 heartbeat、事件长轮询、注册自身；
- `/connect` 必须要求有效 headset token。

v3 的改动使 PC token 可以执行账户所有者的破坏性和数据导出操作，直接削弱刚加入的 scope 隔离。

### 为什么不能用旧测试证明这是正确行为

现有 `server/server_test.go` 中：

- `TestFullFlow` 在 `server/server_test.go:268` 使用 PC token 调用 `DELETE /pcs/pc-1` 并期望 200；
- `TestDeleteAccount` 在 `server/server_test.go:276-296` 使用 PC token 调用 `DELETE /me` 并期望 200。

这些测试描述的是修复前的行为。安全修复后应更新测试，使其使用 web token 执行账户管理，并额外断言 PC token 得到 403；不能为了保住旧测试而反向放宽服务端授权。

此外，当前 PC 客户端只直接调用登录、注册和 `/device/approve`，没有调用 `/me`、`/me/export`、`/pcs/{id}` 或 `/headsets/{id}` 的产品代码路径。服务器 Web 应用才使用 `/me/export`。因此没有发现必须让 PC token 执行这些账户管理操作的产品依据。

### 新增测试没有覆盖这个回归

`server/security_audit_test.go:50-66` 只对 `headset`、空 kind、未知 kind 断言 403，没有断言 `pc` 在账户管理路由上应被拒绝。因此该测试即使在 PC scope 回退后仍可能通过，无法防止本次安全回归。

### 最小修正

1. 将上述 5 个路由恢复为 `requireKinds(..., "web")`。
2. 更新 `TestFullFlow`：PC token 继续用于 heartbeat/events；删除 PC 使用 web token。
3. 更新 `TestDeleteAccount`：注册或登录得到 web token 后删除账户；保留 PC token 访问该路由应返回 403 的断言。
4. 在 `TestDeviceKindScopesAndFailClosed` 中增加 PC token 对上述 5 个路由的 403 断言。
5. 如果产品确实需要 PC 自助解绑，新增窄接口，例如 `DELETE /api/v1/pcs/self`，要求 `deviceKind=pc` 且目标 PC ID 必须等于 JWT 的 `DeviceID`；不要允许 PC token 任意删除同账户设备。

## v2 阻塞项在 v3 中的状态

### Go 编译阻塞：已修复

v2 的 `server/main.go` 仍调用旧签名：

```go
store.ChangePassword(u, "")
```

v3 已改为：

```go
store.ChangePassword(u.ID, "", newHash, "", time.Now().Unix(), "")
```

所有调用点已匹配新签名，`go test ./...` 真实通过。

### 并发改密 TOCTOU：已修复

`handleUpdateMe` 现在把验证时读取到的 `u.PasswordHash` 作为 CAS 期望值传入：

```go
u, err = s.store.ChangePassword(
    u.ID, u.PasswordHash, newHash, newName,
    time.Now().Unix(), claimsFrom(r).SessionID,
)
```

`Store.ChangePassword` 在 bbolt 写事务内比较 live record 的密码哈希；不匹配时返回 `errPasswordMismatch`，API 返回 409。两个同时基于旧密码通过验证的请求，最终只可能有一个成功覆盖密码。

新增测试 `TestConcurrentChangePasswordCAS` 和 20 轮压力重复均通过。

### `RunAsync` 线程句柄累积：已修复

v3 将线程列表改为 `AsyncTask{std::thread, done}`：

- 新任务创建时先回收 `done == true` 的已完成线程；
- 回收时把线程移动到局部向量，退出锁后再 `join()`；
- `Shutdown()` 摘出剩余任务并统一 join；
- `m_shuttingDown` 的检查和任务插入仍在同一把锁内，原 UAF/关闭竞态保持关闭。

`done` 在线程函数体末尾设置，但回收方会在锁外调用 `join()`，因此不会在线程仍执行时销毁 `std::thread` 或捕获对象。PC 全量构建通过。

### Refresh token 与改密并发：保持正确

v2 引入的单事务 `RotateRefreshToken` 在 v3 中保持不变。新增：

- `TestConcurrentRefreshTokenRotation`：8 个 goroutine 消费同一 refresh token，恰好 1 个成功、7 个 401；
- `TestConcurrentRefreshAndChangePassword`：10 轮 refresh/改密并发，其他 session 的新旧 refresh token 都不得存活。

两项均通过，并完成 20 轮压力重复。

## 其他观察

- v3 相对 v2 只有 6 个文件发生变化：`pc/streamer/src/app.cpp`、`app.h`、`server/api.go`、`server/main.go`、`server/store.go`，以及新增 `server/security_audit_test.go`。其余文件与 v2 相同，v2 已通过的 Android、crypto、音频、WebUI 等修复在 v3 中继续保留。
- `DeleteRefreshToken` 仍是“先 View 检查、再 Update 删除”。它与 refresh rotation 并发时，logout 可能返回成功但旋转后的新 token 仍存活。该问题不是 v3 新增，也不在 6.1–6.6/7.1–7.5 范围内，但若后续宣称 logout 具备原子撤销语义，需要单独改成单事务删除并定义与 rotation 的串行化结果。
- WDK、OpenXR compositor、真实浏览器和真机音频仍未验证；这些通过编译或静态契约不能替代运行时验收。

## 最终判定

- **主体修复质量：** 良好。v2 的编译阻塞、并发改密 CAS、线程句柄累积均已闭环，新增安全测试真实通过。
- **当前可合并性：** **否**。PC token 重新获得账户导出、账户删除和设备删除权限，是明确的安全回归。
- **合并前最小要求：** 恢复 5 个路由为 `web` only，更新旧测试并补充 PC 403 断言，然后重跑 `go test ./...`。
