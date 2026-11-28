# RinCast v4 安全/稳定性补丁复核

- 审查日期：2026-11-28
- 补丁：`C:\Users\wzy\Downloads\rincast2_security_stability_audit_fixes_v4.patch`
- SHA-256：`122ad5d365e074d4a8fd5842791333a8f15b2895723131a4527e4e210d2bc147`
- 补丁规模：32 个文件，633 行新增，158 行删除
- 审查方式：从当前产品源码建立独立沙箱，真实应用 v4 补丁，执行静态审查、契约测试、Go 测试、PC 构建和 Android 构建；未把 v4 应用到产品工作树。

## 结论

**v4 作为交付物仍不能直接合并。**

v4 已经正确修复 v3 的权限回归：5 个账户/设备管理路由恢复为 `web` only，PC token 的设备审批能力保留，新增测试也明确断言 PC token 在账户管理路由上得到 403。这部分修复方向正确。

但当前仍有两点需要在合并前处理：

1. **确定阻塞项**：`TestExportAccount` 假设导出 sessions 的第一项一定是 PC session。v4 新增 web 登录后，该顺序不再稳定，完整 Go 测试会间歇性失败。
2. **验收口径需要明确**：6.3 的表述可以理解为要求 `UpdateUserName` 也递增 `TokenVersion`，但 v4 没有这样做，且现有测试明确依赖“改名后旧 access token 仍可使用”。如果原意是两者都递增，则 6.3 尚未完成；如果原意是只有改密递增，则应把验收描述写清楚。

第一项是确定的测试缺陷；第二项是需求语义不一致，不应在未确认产品意图时直接当成安全漏洞。

## 实测结果

| 检查 | 结果 | 说明 |
|---|---|---|
| v4 补丁应用 | PASS | `patch -p1` 真实应用到隔离沙箱 |
| 反向 dry-run | PASS | 证明补丁完整存在，不是空应用 |
| `test-generation-contracts.py` | PASS | 静态契约通过 |
| `test-generation-contracts.py --self-test` | PASS | 163 个注入回归全部被拦截 |
| `test-decoder-contracts.py` | PASS | 4 个注入回归被拦截 |
| `test-i18n-integrity.py` | PASS | 字符集覆盖 100% |
| `test-pc-video-settings.py` | PASS | 5/5 |
| `test-thumbstick-contracts.py` | PASS | 17/17 |
| `node --check app.js` / `i18n.js` | PASS | 仅语法检查 |
| `test-setting-intents.mjs` | PASS | 26 项；DOM/native bridge 为桩，不是浏览器验收 |
| 安装/卸载 PowerShell parser | PASS | 只解析，未执行安装脚本 |
| Go `go test ./...`（v4 原样） | **FAIL** | `TestExportAccount` 因 session 顺序假设间歇性失败 |
| `TestExportAccount -count=50`（v4 原样） | **FAIL** | 50 次中多次复现同一顺序问题 |
| Go 完整测试（仅沙箱内修正测试断言） | PASS | 修正为按 `deviceId` 查找 PC session 后，完整套件通过 |
| Go `go vet ./...` | PASS | 无输出，退出码 0 |
| Go `-race` | 未执行 | 本机 Git Bash 环境没有 `gcc`，无法启用 cgo/race |
| Go 并发测试压力重复 | PASS | 3 个并发测试连续运行 20 轮通过 |
| PC CMake + MSVC Release 全量构建 | PASS | Visual Studio 17 2022，x64，`RINCAST_CORE_TESTS=ON` |
| `rincast-core-tests.exe` | PASS | `ALL TESTS PASSED (2 skipped)`；跳过项为时序敏感测试，因为检测到 Streamer 正在运行 |
| Android 双版本构建 | Standard PASS；Quest1 环境阻塞 | 首次在 `:app:packageStandardDebug` 阶段触发 600 秒超时；缓存续跑已生成 Standard APK，但 Quest1 在 CMake configure 阶段长时间无进展，停止后无编译错误输出 |
| WDK 音频驱动构建/真机音频 | 未执行 | 当前没有 WDK 依赖 |
| OpenXR compositor/真机空帧验收 | 未执行 | 只能确认源码路径和 Android 编译 |
| WebUI 真实浏览器验收 | 未执行 | 未启动 Streamer GUI；只完成语法与桩测试 |
| EXE 安装/运行 | 未执行 | 按约束未自动运行或安装 PC 端程序 |

## 1. v3 权限回归：已修复

v4 的 `server/api.go:93-109` 已恢复为：

```go
mux.HandleFunc("PATCH /api/v1/me",
    s.limited(s.authed(s.requireKinds(s.handleUpdateMe, "web"))))
mux.HandleFunc("DELETE /api/v1/me",
    s.limited(s.authed(s.requireKinds(s.handleDeleteMe, "web"))))
mux.HandleFunc("GET /api/v1/me/export",
    s.limited(s.authed(s.requireKinds(s.handleExportMe, "web"))))
mux.HandleFunc("DELETE /api/v1/pcs/{id}",
    s.limitedBy(s.pcLimiter, s.authed(s.requireKinds(s.handleDeletePC, "web"))))
mux.HandleFunc("DELETE /api/v1/headsets/{id}",
    s.authed(s.requireKinds(s.handleDeleteHeadset, "web")))
```

同时，`GET /api/v1/device/lookup` 和 `POST /api/v1/device/approve` 仍允许 `web + pc`，符合 6.1 的 PC 审批需求。

`server/security_audit_test.go` 已补充 PC token 的 403 断言，覆盖：

- `PATCH /me`
- `DELETE /me`
- `GET /me/export`
- `DELETE /pcs/pc-1`
- `DELETE /headsets/hs-1`
- `POST /connect`

旧测试也已改为使用 web token 执行账户/设备管理，同时保留 PC token 必须被拒绝的断言。**v3 的安全回归在 v4 中已闭环。**

## 2. 阻塞项：`TestExportAccount` 顺序依赖

### 问题代码

`server/server_test.go:362-366`：

```go
if out.User["email"] != "ana@example.com" || len(out.PCs) != 1 || len(out.Headsets) != 1 || len(out.Sessions) != 2 {
    t.Fatalf("incomplete export: %s", raw)
}
if out.PCs[0]["name"] != "Desk" || out.Sessions[0]["deviceName"] != "Desk" {
    t.Fatalf("incomplete export: %s", raw)
}
```

v4 为了验证 PC token 不能导出账户，新增了一次 web 登录，因此导出结果包含两个 session：

- web session：`deviceId == ""`
- PC session：`deviceId == "pc-1"`

`RefreshTokensForUser` 遍历 bbolt bucket，导出顺序并不保证按创建时间排列。实际失败 JSON 中 web session 在前、PC session 在后，于是 `out.Sessions[0]["deviceName"] != "Desk"`。

### 复现结果

- 完整 `go test ./...` 失败。
- 单独运行一次 `TestExportAccount` 可能通过。
- `go test -run '^TestExportAccount$' -count=50 ./...` 多次复现同一失败。

这是典型的顺序依赖型 flaky test，不是导出功能缺少数据。

### 最小修正

不要依赖 session 下标，按 `deviceId` 查找 PC session：

```go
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

在沙箱内仅做这一处测试修正后：

- `TestExportAccount -count=50`：PASS
- 完整 `go test ./...`：PASS

## 3. 验收口径待明确：`UpdateUserName` 未递增 `TokenVersion`

用户给出的 6.3 要求包括：

> `ChangePassword` 与 `UpdateUserName` 改为在 `db.Update` 内读取最新 User 记录执行读-改-写并原子递增 `TokenVersion`。

v4 的 `Store.ChangePassword` 已经递增 `TokenVersion`，但 `Store.UpdateUserName`（`server/store.go:196-212`）只更新名字：

```go
func (s *Store) UpdateUserName(userID, name string) (*User, error) {
    var u User
    err := s.db.Update(func(tx *bolt.Tx) error {
        if err := get(tx, bucketUsers, userID, &u); err != nil {
            return err
        }
        if name != "" {
            u.Name = name
        }
        return put(tx, bucketUsers, u.ID, &u)
    })
    if err != nil {
        return nil, err
    }
    return &u, nil
}
```

### 复现

在沙箱内增加临时测试，检查 name-only update 前后 `TokenVersion`：

```text
name-only update TokenVersion = 0, want 1
```

测试真实失败，说明 v4 的 `UpdateUserName` 没有递增版本。这是事实；它是否构成缺陷取决于 6.3 的产品意图。

### 影响

`server/api.go:218` 会用 JWT 中的 `TokenVersion` 与 live user 比较。名字修改不递增版本时，之前签发的 access token 继续有效。

如果验收口径要求“修改账户资料后旧 access token 失效”，当前实现不满足。若产品实际决定“改名不注销会话”，应明确记录为设计决定并修改 6.3，而不是保持验收描述与实现不一致。

### 最小修正

在 `UpdateUserName` 的写事务内增加：

```go
u.TokenVersion++
```

并补充 API 级测试：

1. 注册 web 账户，保存 access token 和 refresh token。
2. 使用 access token 执行 `PATCH /me` 只修改名字，期望 200。
3. 使用旧 access token 调用 `GET /me`，期望 401。
4. 使用原 refresh token 调用 `/auth/refresh`，期望 200。
5. 使用刷新后的 access token 调用 `GET /me`，期望 200。

注意：现有 `TestNameLengthsBounded` 在改名后继续复用旧 access token 调用 `/pcs` 和 `/device/lookup`。如果落实上述语义，该测试也需要在改名后刷新 token，否则会因新的 401 行为失败。沙箱内临时加入递增后，完整测试正是在 `server/server_test.go:780` 出现了这一预期外的 401，说明测试夹具也必须同步更新。

## 4. 6.1–6.6 / 7.1–7.5 状态

| 项目 | 状态 | 证据 |
|---|---|---|
| 6.1 PC token 审批 | 已修复 | lookup/approve 允许 `web + pc`，headset 被拒绝 |
| 6.2 `RunAsync` UAF/句柄累积 | 已修复 | 可 join 任务列表、完成标记、关闭时统一 join；PC 构建通过 |
| 6.3 Refresh 轮换与改密并发 | 已修复 | 单事务轮换、CAS 改密、并发测试通过 |
| 6.3 `UpdateUserName` TokenVersion | 待明确 | name-only update 不递增版本；现有测试依赖旧 token 继续可用 |
| 6.4 OpenXR `viewsValid == false` | 已修复 | 跳过 `RenderEyes`、清空 layers、layer 提交受门控、`xrEndFrame` 仍成对调用 |
| 6.5 未知/空 DeviceKind 失败关闭 | 已修复 | `requireKinds` 直接比较 claim，空值/未知值拒绝 |
| 6.6 AutoTune 语义 | 已修复 | `foveaOn = squeeze`、`foveaPossible = gazeFoveation && !externalEyeTracking` |
| 7.1 重置校准失败反馈 | 已修复 | 检查 `!r || r.ok === false || !r.settings`，增加异常捕获 |
| 7.2 注视点徽章后端真值 | 已修复 | 后端下发 `headsetFoveaEffective`，前端直接消费 |
| 7.3 安装目录保护 | 已修复 | 仅空目录或带 `.rincast-install` 的目录可复用 |
| 7.4 音频长休眠 64 位溢出 | 已修复 | presentation position 保持 64 位，单次 DMA displacement 钳制 |
| 7.5 `SessionKeys::valid` 失败安全 | 已修复 | 默认 `false`，仅 KDF 成功后设为 `true` |

## 5. 其他观察

- `DeleteRefreshToken` 已改为单个 bbolt 写事务，消除了“先 View 检查、再 Update 删除”的检查/删除竞态。
- 但如果 refresh rotation 先赢得事务，logout 删除的是已被消费的旧 hash，旋转后的新 token 仍可能存活。该问题不是 v4 新增，也不在 6.1–6.6/7.1–7.5 范围内；但不应把当前 logout 描述为完整的 token-family 撤销。
- WDK、OpenXR compositor、真实浏览器和真机音频仍未验证。编译通过和静态契约不能替代这些运行时验收。
- PC 核心测试中的 2 个跳过项是时序敏感测试；测试程序检测到本机 `RinCast Streamer.exe` 正在运行后按设计跳过，未强杀用户进程。

## 最终判定

- **v3 权限回归：** 已修复。
- **主体安全/稳定性修复：** 大部分已闭环，PC 与 Go 并发测试结果良好。
- **当前可合并性：** **否**。
- **合并前最小要求：**
  1. 修正 `TestExportAccount` 的 session 顺序假设。
  2. 明确 6.3 中 `UpdateUserName` 是否应递增 `TokenVersion`：若应递增，修改实现并同步更新复用旧 token 的测试；若不应递增，修改验收描述。
  3. 重跑完整 Go 测试；Android Standard 已通过，Quest1 需在 CMake configure 阻塞解除后补跑。
