# RinCast 安全与稳定性补丁审查报告

- 审查日期：2026-11-28
- 审查对象：`rincast2_security_stability_audit_fixes.patch`
- 补丁 SHA-256：`e39f64370ca5455a5bc6393e1f139bdd53121b68814c7de7b25806ebf1a069b2`
- 补丁大小：55,990 字节，985 行
- 基线提交：`a6c10063dd0c8e0285b75c33db4e1d56b8f29974`
- 当前工作树：已包含第一份 UI/foveation 补丁的未提交修改
- 适用性检查：`git apply --check` 通过
- 验证边界：本次为静态源码审查；**未应用第二份补丁，未运行补丁后的测试，未构建或安装产品**

---

## 1. 给外部 AI 审阅者的任务

请独立复核本报告，不要默认报告中的结论完全正确。重点判断：

1. 补丁是否修复了它声称解决的问题，还是只改善了表象。
2. 是否引入功能回归、权限回归、并发回归或跨端协议不一致。
3. 报告指出的竞态是否真实可触发，是否存在报告遗漏的更严重路径。
4. 建议的修复方案是否保持现有架构、协议和产品语义。
5. 哪些结论必须通过并发测试、故障注入或真机实验验证。

报告中所有 `source/...:行号` 均指本包内 `source/` 目录下的**补丁应用前当前工作树源码**。补丁原文位于 `changes/rincast2_security_stability_audit_fixes.patch`。

---

## 2. 总体结论

**补丁方向基本正确，但不能原样标记为完成。**

补丁修复了多项真实问题，包括低阶 X25519 fail-open、跨账户 Headset ID 覆盖、refresh token 并发双消费、设备 token scope、断连输入卡死、音频格式错配、设置部分加载、GSR FBO 未检查和卸载目录保护。

但当前版本存在：

- 1 个明确功能回归：PC 端审批头显会被限制为 403。
- 2 个高危修复不闭环：`RunAsync` 生命周期仍可能 UAF；refresh 与改密之间仍存在撤销竞态。
- 1 个不完整渲染修复：OpenXR 无效视图仍可能进入渲染和 overlay 提交。
- 1 个鉴权 fail-open：未知 `DeviceKind` 默认获得 Web 权限。
- 多处实现与现有测试不一致，以及若干 UI、安装器和音频边界遗留。

建议至少完成第 6 章的前五项，再重新构建和验收。

---

## 3. 补丁覆盖范围概览

| 领域 | 补丁主要改动 | 初步判断 |
|---|---|---|
| Headset foveation | 有限性校验、尺寸上限、density/start clamp | 方向正确 |
| Headset 设置 | 原子加载、拖动状态过期清理 | 方向正确 |
| GSR | FBO 完整性检查与失败回退 | 方向正确 |
| X25519 | 低阶共享密钥拒绝、调用点检查 | 当前调用点正确 |
| OpenXR | `viewsValid` 与 projection layer 门禁 | 覆盖不完整 |
| 音频驱动 | MDL NULL 检查、64 位中间计算、loopback 格式转换 | 格式正确，仍有边界 |
| OpenVR 输入 | 断连时清零 Controller/Hand 输入 | 方向正确 |
| 安装器 | sentinel、vrpathreg 退出码、目录保护 | 部分正确 |
| PC 生命周期 | 关闭标志、异步计数、2 秒等待 | 未闭环 |
| 审批 | `m_noRemember` 写入顺序 | 正确 |
| VR bridge | `Configure()` 空共享内存检查 | 正确 |
| AutoTune | 修改 foveation 语义 | 与测试冲突，需确认产品语义 |
| WebUI | 对比度、批量校准、aria、文案 | 部分正确，仍有静默失败 |
| 服务端鉴权 | 路由 scope、TokenVersion、原子 refresh | 部分正确，仍有竞态 |
| 服务端存储 | 原子消费 refresh、跨账户 Headset 检查 | 正确 |
| 服务端 HTTP | logout 限流、ReadTimeout | 方向正确 |
| 测试工具 | mutation fixture 与 shader needle | 属于测试维护 |

---

## 4. 已确认有效的修复

以下改动未发现明显方向性错误。这里的“有效”仅表示静态审查未发现冲突，不等同于已完成运行验证。

### 4.1 X25519 低阶公钥拒绝

补丁删除确定性替代密钥，改为在共享密钥全零时返回 `valid=false` 和零密钥。已确认两个生产调用点：

- `source/pc/streamer/src/net/stream_server.cpp`
- `source/headset/app/src/main/cpp/net/stream_client.cpp`

均检查 `valid` 后拒绝会话。

建议进一步把 `SessionKeys::valid` 默认值改为 `false`，仅在 KDF 成功返回前显式设为 `true`，避免未来新增调用点因默认值而 fail-open。

### 4.2 跨账户 Headset ID 覆盖

`AddHeadset()` 在同一 bbolt 事务内检查相同 ID 的现有归属，拒绝其他账户占用，正确。

### 4.3 Refresh token 并发双消费

`ConsumeRefreshToken()` 将查找、过期检查和删除放入同一事务，解决同一个 refresh token 被并发消费两次的问题。

### 4.4 改密后的 TokenVersion 机制

JWT 增加 `TokenVersion`，改密时递增，`authed` 校验版本，方向正确。但第 6.3 节说明并发撤销仍未闭环。

### 4.5 音频 16-bit → 32-bit 转换

Feed 为 48 kHz、16-bit、stereo；Microphone capture 为 48 kHz、32-bit、stereo。补丁的转换方向正确，`int16 << 16` 是合理的 signed 16 → signed 32 缩放。

当前 capture 只有 `MicArray1Miniports`，因此硬编码 8 字节输出帧与现有拓扑一致。

### 4.6 断连输入清零

Controller、HandDevice 以及 TrackingLoop 断连分支均覆盖了输入清零，方向正确。

### 4.7 “本次允许但不记住”竞态

先写 `m_noRemember`，再调用 `m_server.Approve()`，顺序正确。

### 4.8 其他有效防御

- MDL 映射失败时释放资源并返回错误。
- GSR FBO 创建后检查完整性状态。
- Headset 设置先解析到局部对象，成功后才替换原状态。
- 卸载器增加 sentinel 保护。
- `Configure()` 在共享内存为空时直接失败。
- UI 对比度和无障碍属性改善。

---

## 5. 补丁未覆盖的原审计问题

本补丁不是完整安全审计修复。以下问题仍应在后续单独处理：

1. LAN 链路的 PC → headset 身份认证仍然缺失。
2. 设备访问令牌撤销与解绑后的即时失效仍需完善。
3. 服务端更广泛的权限模型、scope 和租户隔离需继续审查。
4. 默认麦克风 loopback 的静音问题需要结合产品语义确认，不能仅凭格式转换认定全部解决。
5. 安装器、驱动和音频 setup 的真实安装/卸载路径仍需要隔离环境验证。
6. 并发和生命周期问题需要故障注入，不能只靠静态检查。

---

## 6. 合并前必须处理的问题

### 6.1 PC 端审批头显会被打断：明确功能回归

**证据**

PC 登录请求明确使用 `deviceKind="pc"`：

- `source/pc/streamer/src/cloud/cloud_client.cpp:100`
- `source/pc/streamer/src/cloud/cloud_client.cpp:141`

PC WebUI 通过 `ApproveHeadsetCode()` 使用 PC access token 调用：

- `source/pc/streamer/src/cloud/cloud_client.cpp:143`
- `source/pc/streamer/src/app.cpp:495`

现有服务端测试也明确使用 `pcToken`：

- `source/server/server_test.go:175`
- `source/server/server_test.go:176`

补丁却将 `/device/lookup` 和 `/device/approve` 限制为 `"web"`。

**影响**

补丁部署后，PC 端“输入头显代码批准”会得到 403，已有测试期望的 200 也会失败。

**建议**

这两个接口至少允许 `"web", "pc"`。账户删除、导出等 Web 管理功能可以继续限制为 `"web"`。必须新增 PC token 审批成功的回归测试，同时保留 headset token 禁止审批的测试。

---

### 6.2 `RunAsync` 的 UAF 修复没有闭环

**证据**

补丁采用：

1. 检查 `m_shuttingDown`
2. `m_asyncTasks++`
3. 启动 detached thread
4. Shutdown 最多等待 2 秒

相关位置：

- `source/pc/streamer/src/app.cpp:134`
- `source/pc/streamer/src/app.cpp:145`
- 云登录/注册等异步任务：`source/pc/streamer/src/app.cpp:483`

**剩余窗口**

- 检查 `m_shuttingDown=false` 后、计数增加前，Shutdown 可能已经看到计数为 0 并继续析构。
- 即使计数已经增加，登录、注销等任务可能阻塞 15 秒；2 秒后 `App` 仍会被销毁，而任务还捕获 `this`。
- `std::thread` 构造失败时，已经增加的计数不会归零。

**建议**

使用 mutex + condition_variable 管理可 join 的任务集合，或者让异步任务完全不捕获 `App*`。不能依靠“关闭标志 + 固定 2 秒超时”证明生命周期安全。

**需要的实验**

构造一个阻塞时间超过 2 秒的异步任务，在任务运行中触发 Shutdown，验证没有 UAF、没有计数泄漏、没有退出挂死。

---

### 6.3 Refresh 与改密之间仍有撤销竞态

**证据**

补丁后的顺序是：

1. `ConsumeRefreshToken()` 删除旧 refresh token。
2. 读取 `User`。
3. `issueSession()` 写入新 refresh token。

相关位置：

- `source/server/api.go:243`
- `source/server/api.go:447`
- `source/server/store.go:196`
- `source/server/store.go:265`

**竞态**

如果改密发生在第 2 步和第 3 步之间：

- 改密递增 `TokenVersion` 并撤销旧 token。
- refresh 仍使用改密前读到的旧 `User` 创建新 refresh token。
- 新 access token 的旧版本号会失效，但新 refresh token 下次可以读取最新用户，再签发有效会话。

因此改密撤销仍可能被正在进行的 refresh 绕过。

**另一个 lost update**

`handleUpdateMe()` 在昂贵密码哈希之前读取整个 User，最后又写回整个对象。并发改名/改密可能产生 lost update，甚至让两次改密都基于旧版本号执行 `TokenVersion++`。

**建议**

将“消费 refresh token、检查当前 `TokenVersion`、写入新 refresh token”放进同一个事务；版本变化就拒绝签发。`TokenVersion++` 也应在事务内原子递增，而不是基于 handler 先前读到的对象计算。

**需要的实验**

用 barrier 或故障注入强制以下交错：

- refresh 已消费旧 token；
- 改密完成并撤销；
- refresh 再写入新 token。

断言新 token 不存在，旧 access token 与旧 refresh token 均失效。

---

### 6.4 OpenXR 只跳过 projection，仍可能提交无效 overlay

**证据**

补丁让 `EndFrame()` 在 `viewsValid=false` 时跳过 projection layer，但：

- `source/headset/app/src/main/cpp/app/app.cpp:1560` 仍执行 `RenderEyes(frame)`。
- `source/headset/app/src/main/cpp/app/app.cpp:1589` 仍执行 `BuildLayers(frame)`。
- `source/headset/app/src/main/cpp/xr/xr_context.cpp:962` 在 `shouldRender=true` 时仍加入 underlay/overlay。

**影响**

`xrLocateViews()` 失败时，可能仍使用零值或过期 eye pose 做渲染和 overlay 提交。跳过 projection layer 并不等于跳过所有依赖视图的提交。

**建议**

`viewsValid=false` 时走独立的“无应用 layer”路径：不渲染眼睛、不构建依赖 eye pose 的 layer，只提交运行时所需的空帧。

**需要的实验**

故障注入 `xrLocateViews()` 失败，断言：

- 不调用 `RenderEyes()`。
- 不提交依赖 eye pose 的 projection/overlay。
- 仍调用 `xrEndFrame()` 以维持 OpenXR 会话。
- 不崩溃、不提交零视图。

---

### 6.5 未知 `DeviceKind` 默认获得 Web 权限

**证据**

`source/server/api.go:258` 的 `validDeviceKind()` 对空值或未知值返回 `"web"`。补丁的 `requireKinds` 复用了该函数。

**影响**

以下 token 都会被当作 Web token：

- 缺少 `DeviceKind` 的旧 token。
- 空 `DeviceKind`。
- 未知 `DeviceKind`。

这会削弱刚加入的 scope 隔离。

**建议**

访问受保护路由时 fail closed。若必须兼容旧 token，应显式设置很短的迁移宽限期，而不是把未知值永久解释为 Web。

**需要的实验**

分别构造缺少、空、未知 `DeviceKind` 的 JWT，断言 Web-only 管理接口返回 403；制造合法迁移 token 时再显式测试宽限期。

---

### 6.6 AutoTune 实现与测试语义不一致

**证据**

补丁将：

```cpp
in.foveaOn = squeeze || pc.foveatedEncoding;
in.foveaPossible = !in.foveaOn;
```

现有测试仍断言：

- `source/shared/tests/core_tests.cpp:7383`：`tune.foveaOn == squeeze`
- `source/shared/tests/core_tests.cpp:7384`：`tune.foveaPossible == gaze`
- `source/shared/tests/core_tests.cpp:7601`：按旧几何语义断言 `foveaOn`
- `source/shared/tests/core_tests.cpp:7604`：`foveaPossible == gazeFovea`

**影响**

现有测试会与新实现冲突。更重要的是，需要先证明 `foveaPossible = !foveaOn` 是真实产品语义，而不是为了消除 UI 矛盾做出的反向修改。

**建议**

先明确 `foveaOn` 与 `foveaPossible` 的定义，再同步实现和穷举测试；不要只改断言让测试变绿。

**需要外部 AI 判断的问题**

- `pc.foveatedEncoding=true` 且无几何 squeeze 时，`foveaOn` 是否应该为 true？
- gaze foveation 与几何 squeeze 同时存在时，`foveaPossible` 是否仍应表示 gaze 可用？
- `!foveaOn` 是否错误地把“当前未启用”与“不可能启用”混为一谈？

---

## 7. 重要但非首要阻塞的遗留

### 7.1 WebUI 校准重置失败仍然静默

`source/pc/streamer/ui/app.js:25` 的 `request()` 对超时和后端失败都是 `resolve({ok:false})`，不会 reject。

补丁里的 `try/catch` 只能捕获真正异常，普通失败仍不会提示用户。批量 `setSettings` 解决了“部分成功”，但没有解决“失败无反馈”。

应检查 `r.ok` 并调用现有错误展示逻辑，增加超时、后端 500、WebView 断开三类失败测试。

### 7.2 Foveation badge 仍漏 `encodeScale` 条件

后端只有在 `encodeScale >= 1.0f` 时才启用几何 squeeze。UI 新逻辑只检查 gaze/external eye，可能在缩放低于 1 时仍显示“由头显控制”并禁用滑杆。

需要让前后端使用同一个 effective-foveation 判断，最好由后端直接下发计算结果，避免 UI 重复推导。

### 7.3 安装器仍可能把无关目录标记为可整目录卸载

- `source/pc/installer/install.ps1:92` 对“目录中已有 `RinCast Streamer.exe`”的情况放宽保护。
- `source/pc/installer/install.ps1:120` 随后写入 sentinel。

如果同名 EXE 属于无关程序，以后卸载可能递归删除整个目录。默认安装目录也存在“原本非空仍被接管”的问题。

更安全的策略是：只有空目录或已有合法 sentinel 才能安装；旧版迁移应显式确认或备份。

### 7.4 音频位移最终仍缩为 `ULONG`

`source/pc/audio-driver/src/Main/minwavertstream.cpp:1328` 虽然中间改成 64 位，但最终仍赋给 `ULONG ByteDisplacement`。

30 秒级问题已经修好，但极长休眠下总字节数仍可能超过 32 位。若要宣称任意时长安全，需要让 displacement 和后续函数参数全程保持 64 位，并按 DMA buffer 分段处理。

### 7.5 `SessionKeys::valid` 默认值建议 fail-safe

当前补丁使用 `bool valid = true`。当前两个生产调用点都检查了，所以没有发现现实中的漏检；但未来新增调用点如果忘记检查，默认行为仍是放行。

更稳妥的是默认 `false`，只有 KDF 成功返回前显式设为 `true`，或者返回 `std::optional<SessionKeys>`。

---

## 8. 建议修复顺序

1. 修 PC 审批 403 回归，允许 `web + pc`，补回归测试。
2. 重做 `RunAsync` 生命周期管理，消除检查/计数竞态和 2 秒超时后的 UAF。
3. 将 refresh 消费、版本校验、新 token 签发原子化；`TokenVersion++` 放入事务。
4. OpenXR 无效视图改为无应用 layer 的空帧路径。
5. `DeviceKind` 在鉴权时 fail closed，旧 token 兼容改为显式迁移策略。
6. 明确 AutoTune 语义，同步 `core_tests.cpp` 并跑穷举。
7. 补 WebUI 错误提示、`encodeScale` 条件和安装目录保护。
8. 音频 displacement 全程 64 位，或明确支持的休眠上限。
9. 最后运行 Go server 全量测试、C++ core tests、APK 真机测试；PC EXE 只构建，不自动运行或安装。

---

## 9. 最低验收清单

### 服务端

- [ ] PC token 可以 lookup/approve；headset token 不可以。
- [ ] Web-only 账户管理接口拒绝 pc/headset token。
- [ ] 缺少、空、未知 `DeviceKind` 在受保护接口 fail closed。
- [ ] 同一 refresh token 并发请求只成功一次。
- [ ] 改密后旧 access token 立即失效。
- [ ] 改密与正在进行的 refresh 交错时，不产生可继续换票的新 refresh token。
- [ ] 跨账户使用相同 Headset ID 返回 409，不覆盖原归属。
- [ ] 并发改名/改密不产生 lost update 或版本号回退。

### PC Streamer

- [ ] Shutdown 与 `RunAsync` 并发时无 UAF、无计数泄漏、无挂死。
- [ ] 长耗时云任务退出时被正确等待或取消。
- [ ] “本次允许但不记住”在并发审批下保持不记住。
- [ ] `VrBridgeHost::Configure()` 在未 Start 时安全失败。

### Headset

- [ ] `xrLocateViews()` 失败时不提交零视图和无效 overlay。
- [ ] 无效视图路径仍调用 `xrEndFrame()`。
- [ ] foveation 的 NaN/Inf、边界尺寸和 density clamp 有单元测试。
- [ ] GSR FBO 创建失败时安全禁用缓存并继续运行。

### 音频与驱动

- [ ] 16-bit feed → 32-bit capture 的样本值、声道和静音填充正确。
- [ ] STOP 后 loopback 状态复位，不残留上一会话数据。
- [ ] 长休眠后 position/displacement 不回绕。
- [ ] 断连后 Controller/Hand 所有输入归零。

### UI 与安装器

- [ ] 校准重置超时、500、断连均有可见错误。
- [ ] `encodeScale < 1` 时 badge 和滑杆状态与后端一致。
- [ ] 无 sentinel 的无关目录不会被接管并标记为可递归删除。
- [ ] 安装、升级、卸载在隔离目录中验证，不触碰真实用户目录。

---

## 10. 验证边界与未执行项

本次审查**没有**：

- 应用第二份补丁。
- 运行补丁后的 Go 测试。
- 运行补丁后的 C++ core tests。
- 构建补丁后的 APK/EXE。
- 启动或安装 PC EXE。
- 安装 APK 到设备。
- 执行安装器或卸载器。
- 提交或推送 Git。

因此报告中“现有测试会冲突”是基于实现与断言的静态推导，不是一次已运行的失败日志。竞态和 UAF 是代码级风险判断，尚未通过故障注入复现。

---

## 11. 包内材料

- `RINCAST_SECURITY_STABILITY_PATCH_REVIEW.md`：本报告的精简可读版。
- `RinCast-Security-Stability-Review-ALL-IN-ONE-2026-11-28.md`：本报告 + 所有可文本化源码全文。
- `changes/rincast2_security_stability_audit_fixes.patch`：待审查补丁副本。
- `changes/current-worktree.diff`：当前工作树未提交修改。
- `changes/git-status.txt`：当前 Git 状态。
- `changes/git-log.txt`：基线历史摘要。
- `source/`：完整第一方与已跟踪第三方源码快照。
- `SOURCE_INVENTORY.tsv`：每个源码文件的路径、大小和 SHA-256。
- `BINARY_ASSET_INVENTORY.tsv`：未展开进 Markdown 的二进制资产清单。
- `PACKAGE_INFO.json`：包元数据与验证边界。
- `SHA256SUMS.txt`：包内文件校验清单。

---

## 12. 最终判断

这份补丁可以作为修复基础，但至少要完成第 6 章的前五项，再重新构建和验收。当前版本直接应用会把 PC 头显审批搞坏，并且仍留下 UAF 与会话撤销竞态。
