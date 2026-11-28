# RinCast v2 安全/稳定性补丁复核

- 审查日期：2026-11-28
- 补丁：`C:\Users\wzy\Downloads\rincast2_security_stability_audit_fixes_v2.patch`
- SHA-256：`b5f495454ef1d3711a012d36a03bad5d878ae08bd17e54fc8c4909b875bb0647`
- 补丁规模：30 个文件，355 行新增，142 行删除
- 审查方式：在独立沙箱中真实应用补丁后，进行静态审查、契约测试和本机可用工具链构建；未把 v2 应用到产品工作树。

## 结论

**当前版本不能合并。**

v2 对 6.1–6.6、7.1–7.5 的主体修复方向正确，原先六个阻塞项中的五个已经在代码层面闭环，OpenXR 项也基本闭环。但 `server/main.go:67` 仍调用旧签名的 `ChangePassword`，与 `server/store.go:215` 的新签名不匹配，Go 服务端包无法编译。这是确定的合并阻塞项。

另外还有两个非编译性遗留风险：

1. `App::RunAsync` 已消除 UAF/关闭竞态，但已完成的 `std::thread` 对象不会回收，长期运行会持续累积线程句柄。
2. 并发改密仍存在“旧密码在事务外验证”的 TOCTOU 窗口；两个同时通过的请求可以先后覆盖密码。事务消除了字段丢失，但没有完成密码验证的原子性。

在修复上述编译问题后，建议先跑 `go test ./...`，再根据风险偏好决定是否在本补丁内处理线程句柄累积和并发改密 CAS。

## 实测结果

| 检查 | 结果 | 说明 |
|---|---|---|
| v2 补丁应用 | PASS | 使用 `patch -p1` 直接应用到隔离沙箱 |
| `test-generation-contracts.py` | PASS | 静态契约通过 |
| `test-generation-contracts.py --self-test` | PASS | 148 个通用注入回归 + 9 个 estimator + 6 个 Foveator，共 163 个均被拦截 |
| `test-decoder-contracts.py` | PASS | 4 个注入回归被拦截 |
| `test-i18n-integrity.py` | PASS | 字符集覆盖 100% |
| `test-pc-video-settings.py` | PASS | 5/5 |
| `test-thumbstick-contracts.py` | PASS | 17/17 |
| `node --check app.js` / `i18n.js` | PASS | 仅语法检查 |
| `test-setting-intents.mjs` | PASS | 26 项；DOM/native bridge 为桩，不是浏览器验收 |
| PC CMake + MSVC Release 全量构建 | PASS | Visual Studio 17 2022，x64，`RINCAST_CORE_TESTS=ON` |
| `rincast-core-tests.exe` | PASS | `ALL TESTS PASSED (2 skipped)`；跳过项为时序敏感测试，原因是检测到 Streamer 正在运行 |
| Android `assembleStandardDebug` | PASS | NDK arm64-v8a 构建成功 |
| Android `assembleQuest1Debug` | PASS | NDK arm64-v8a 构建成功；两版本合计 73 个任务全部执行 |
| 安装/卸载 PowerShell 语法解析 | PASS | 只解析，未执行安装脚本 |
| Go `go test ./...` | 未执行 | 当前环境没有 Go；但静态签名检查已发现确定编译错误 |
| WDK 音频驱动构建/真机音频 | 未执行 | 当前没有 WDK 依赖 |
| OpenXR compositor/真机空帧验收 | 未执行 | 只能确认源码路径和 Android 编译 |
| WebUI 真实浏览器验收 | 未执行 | 未启动 Streamer GUI；只完成语法与桩测试 |

## 6.1–6.6 逐项复核

### 6.1 PC Token 审批回归：已修复

`server/api.go` 已将 `GET /api/v1/device/lookup` 和 `POST /api/v1/device/approve` 放开给 `web` 与 `pc`，同时继续拒绝 `headset`。这符合 PC 登录时使用 `deviceKind="pc"` 的实际调用方式。

结论：**通过静态复核。**

### 6.2 `RunAsync` 悬空回调 UAF：原竞态已修复，仍有资源累积风险

新增：

- `m_asyncMutex`
- `m_shuttingDown`
- `m_asyncThreads`
- `Shutdown()` 中先置关闭标志、摘出线程列表，再 `join()`

`RunAsync` 的“检查关闭状态 → 创建线程”现在处于同一把锁内，原 check/increment 与 shutdown 的竞态已经关闭。线程 join 完成后才继续销毁 `App` 依赖。

遗留问题：`m_asyncThreads` 只在 shutdown 时整体清空。已完成但未 join 的 `std::thread` 会一直占有线程句柄；长时间运行且频繁执行异步动作时，向量和句柄都会持续增长。它不再是 UAF，但属于资源生命周期不完整。

结论：**原阻塞项已闭环；建议后续回收已完成线程，不阻塞本次编译修复后的合并决定。**

### 6.3 Refresh Token 轮换与改密竞态：设计显著改善，但补丁当前无法编译

`RotateRefreshToken` 已在单个 bbolt 写事务内完成：

1. 读取旧 refresh token；
2. 删除旧 token；
3. 校验过期时间和 live user；
4. 生成 replacement token；
5. 写入 replacement token。

`ChangePassword` 也改为在写事务内读取 live user、更新密码/名字、递增 `TokenVersion`、撤销其他 session 的 refresh token。`UpdateUserName` 同样改为事务内读-改-写，避免旧快照覆盖并发字段。

这部分设计正确，refresh 与改密无论谁先获得写事务，都能保持一致的最终状态。

**确定阻塞：** `server/main.go:67` 仍然是：

```go
if err := store.ChangePassword(u, ""); err != nil {
```

而新签名是：

```go
ChangePassword(userID, passwordHash, name string, validAfter int64, keepSession string) (*User, error)
```

因此服务端包无法编译。应改为传入 `u.ID`、新密码 hash、空名字、`u.TokensValidAfter` 和空保留 session，并处理返回的 user/error。

**残留竞态：** `handleUpdateMe` 在事务外读取 user 并调用 `checkPassword`，随后才进入 `ChangePassword` 事务。两个并发请求都可以先通过旧密码验证，然后依次覆盖 live record。建议把“当前 `PasswordHash` 必须等于本次验证时所使用的 hash”作为事务内 CAS 条件，避免在 bbolt 写锁内执行昂贵的 Argon2 验证。

结论：**事务方向正确，但当前补丁不可合并；并发改密仍建议补 CAS。**

### 6.4 OpenXR `viewsValid == false` 空帧路径：应用层基本修复

`FrameState` 新增 `viewsValid`，`xrLocateViews` 失败或 view 数不足时：

- 跳过 `RenderEyes`；
- 清空 underlay/overlay；
- 不提交 projection layer；
- 仍保留成对的 `xrEndFrame()`；
- 仍尝试定位 head pose，避免无效 view 数据进入后续逻辑。

需要说明：passthrough layer 的添加位于 `shouldRender && viewsValid` 门控之前，因此启用 passthrough 时，无效 view 帧仍可能提交 passthrough。这通常是合法且合理的，因为 passthrough 不依赖 projection view；但严格来说不是“layers 绝对为空”。

结论：**原无效 view 导致错误投影/UI 提交的问题已基本闭环；需真机或 compositor 测试最终确认。**

### 6.5 未知/空 `DeviceKind` 失败关闭：已修复

`requireKinds` 不再把未知类型回落为 `web`，只有非空且精确匹配允许列表的 kind 才放行。

结论：**通过静态复核。**

### 6.6 AutoTune 语义对齐单测：已修复

恢复为：

```cpp
in.foveaOn = squeeze;
in.foveaPossible = st.gazeFoveation && !pc.externalEyeTracking;
```

与现有 core tests 的预期一致。PC 构建和 `rincast-core-tests` 已实际通过。

结论：**通过编译与测试复核。**

## 7.1–7.5 逐项复核

### 7.1 WebUI 重置校准失败反馈：已修复

重置按钮现在会：

- 在请求期间禁用；
- 检查 `!r || r.ok === false || !r.settings`；
- 失败时调用 `settingError`；
- 捕获异常；
- 在 `finally` 中恢复按钮。

结论：**静态修复有效；未做真实浏览器点击验收。**

### 7.2 注视点状态徽章以后端真值为准：已修复

后端新增 `headsetFoveaEffective`，由实际 `foveatedEyeWidth > 0 && foveatedEyeHeight > 0` 决定；前端不再只根据设置值判断是否显示徽章。

结论：**通过静态复核。**

### 7.3 安装脚本目录保护收紧：已修复

安装脚本删除了“只要存在 `RinCast Streamer.exe` 就放行非空目录”的旁路，现在只接受空目录或带 `.rincast-install` 的既有安装目录。卸载递归删除也统一要求 sentinel。

`vrpathreg adddriver` 非零退出现在会终止安装；`removedriver` 非零退出会给出警告。

结论：**源码和 PowerShell 语法检查通过；按约束未执行安装/卸载。**

### 7.4 音频驱动长休眠 64 位溢出保护：方向正确，待 WDK/设备验证

位置计算已改为 `ULONGLONG` 中间值：

- 100ns 时间累计使用 64 位；
- 字节累计使用 64 位；
- presentation position 继续 64 位累加；
- 单次 DMA `ByteDisplacement` 钳制到一个 buffer 大小。

Loopback 也改为 16-bit stereo 到 32-bit stereo 的显式转换，并增加若干 NULL/时长保护。

结论：**静态方向正确；没有 WDK 构建和真实音频设备验证，不能宣称驱动级验收完成。**

### 7.5 `SessionKeys::valid` 失败安全默认：已修复

`SessionKeys::valid` 默认 `false`，只有 KDF 成功后才置 `true`。PC 和头显 handshake 调用方都拒绝无效 keys；低序 X25519 公钥不会回退到可预测密钥材料。

Core tests 已实际覆盖并通过 low-order handshake 防御。

结论：**通过编译与测试复核。**

## 其他变化与回归观察

- `headsetFoveaEffective`、foveation metadata 校验、GSR FBO 完整性检查、VR bridge NULL guard 均属于合理的小范围加固。
- 头显设置把 `foveaSize` 下限收紧到 `0.20`。PC UI 的 `0.15` 是 Auto 显示档，提交时已归一化为 `0`，因此没有发现 PC Auto 被误钳制为 `0.20` 的实际路径。
- `driver-openvr` 在控制器断开时主动清零输入组件，避免卡键，方向合理。
- `server/main.go` 增加 `ReadTimeout: 30s`，未影响现有 70s write timeout 的长轮询设计。
- 未发现 v2 引入新的明显安全漏洞。

## 合并前最小要求

1. 修复 `server/main.go` 的 `ChangePassword` 调用签名。
2. 在安装 Go 的环境运行：
   ```sh
   cd server
   go test ./...
   ```
3. 建议为以下行为补测试：
   - `web`/`pc` 允许审批，`headset`/空/未知类型拒绝；
   - refresh token 并发消费只有一个成功；
   - refresh 与改密并发时最终状态一致；
   - 两个并发改密请求只有一个能基于旧密码成功；
   - `RunAsync` 在 shutdown 前后创建任务不会 UAF，且已完成线程可回收。

## 最终判定

- **主体修复质量：** 良好，六项阻塞修复中五项已闭环，OpenXR 项基本闭环。
- **当前可合并性：** **否**，`server/main.go` 的旧签名调用是确定编译阻塞。
- **修复编译后：** 可进入合并候选；建议继续处理线程句柄累积和并发改密 CAS，并补 Go 并发/权限测试。
