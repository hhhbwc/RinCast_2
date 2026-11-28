# RinCast 全源码审查问题清单与待验证疑问

- 审查日期：2026-11-28
- 审查仓库：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`
- 审查方式：静态源码审查 + 部分现有测试复现；本次审查阶段没有修改产品代码。
- 覆盖范围：
  - `pc/streamer`：会话、设置、WebUI、编码、传输、VR bridge、桌面流。
  - `pc/driver-openvr`：SteamVR driver、tracking、present、haptics。
  - `pc/audio-driver`、`pc/vrcft-module`。
  - `pc/installer`、构建、CI、发布脚本。
  - `headset`：OpenXR、GLES、MediaCodec、网络、设置、UI、frame generation。
  - `shared`：握手、加密、FEC、重放窗口、协议。
  - `server`：账户、设备授权、refresh token、rendezvous、HTTP/UDP 服务。

## 0. 阅读说明

本文把问题分成五类：

1. **确认缺陷**：代码路径静态可确认，不依赖罕见硬件故障。
2. **明确风险**：触发条件明确，但实际影响需要并发、故障注入或特定硬件验证。
3. **设计风险/待产品确认**：是否算缺陷取决于威胁模型或产品承诺。
4. **文档/注释与代码不一致**：不一定改变运行结果，但会严重误导排障和后续修改。
5. **测试覆盖缺口**：测试可能全绿，但没有覆盖真实契约或真实进程行为。

严重度定义：

- **严重**：安全边界、数据丢失、内核稳定性、默认核心功能完全失效。
- **高**：崩溃、UAF、卡死输入、默认配置错误、跨账户/授权问题。
- **中**：功能错误、恢复慢、资源耗尽、明显画质/码率/生命周期问题。
- **低**：边界条件、可观测性、可访问性、文档和测试卫生。

> 重要边界：静态审查能证明“代码没有检查/处理”，不能自动证明“真机一定复现”。凡属于风险而非确定缺陷的，本文都给出验证实验。

---

# 一、最优先处理的问题

| 编号 | 严重度 | 类型 | 一句话结论 |
|---|---|---|---|
| SEC-01 | 高 | 设计风险 | LAN 会话只认证 headset 到 PC，没有认证 PC 到 headset |
| SEC-02 | 高 | 确认缺陷 | X25519 低阶公钥分支日志说拒绝，实际用公开常量继续 |
| SEC-03 | 高 | 确认缺陷 | 服务端可用他人 headset ID 覆盖跨账户设备绑定 |
| SEC-04 | 高 | 确认缺陷 | refresh token 读取、删除、签发不是原子操作 |
| SEC-05 | 高 | 确认缺陷 | headset/PC token 没有角色 scope，可执行账户管理 API |
| STAB-01 | 高 | 明确风险 | detached 异步任务捕获 `this`，退出时可能 UAF |
| STAB-02 | 高 | 确认缺陷 | VR bridge 启动失败仍接受会话，后续可空指针崩溃 |
| STAB-03 | 高 | 明确风险 | driver 的 `unique_ptr` 设备对象被两个线程无同步访问 |
| STAB-04 | 高 | 确认缺陷 | headset 断开时 Controller/Hand 输入不清零 |
| STAB-05 | 高 | 明确风险 | 音频 `MapAllocatedPages()` 失败未判空，可能内核 bugcheck |
| AUDIO-01 | 高 | 确认缺陷 | 默认配置下麦克风 loopback 完全不执行 |
| AUDIO-02 | 高 | 确认缺陷 | loopback 两端分别为 16-bit/32-bit，原始字节复制会失真 |
| INSTALL-01 | 严重 | 确认缺陷 | 卸载器无条件递归删除默认安装目录，可删无关文件 |
| XR-01 | 高 | 确认缺陷 | `xrLocateViews()` 失败后仍提交零初始化视图 |

---

# 二、安全、授权与协议

## SEC-01：LAN 会话没有 PC → headset 的身份认证

- **严重度**：高
- **类型**：设计风险；代码事实已确认
- **位置**：
  - `headset/app/src/main/cpp/net/stream_client.cpp:799-843`
  - `shared/src/handshake.cpp:41-76`
  - `shared/src/discovery.cpp:20-96`

**代码证据**

headset 只在云会话检查 `WelcomeProof`：

```cpp
if (m_remote && w.value("proof", "") != rc::WelcomeProof(...)) {
    RC_LOGW("Welcome proof mismatch from %s", ...);
    continue;
}
const auto sk = rc::crypto::DeriveSessionKeys(..., m_remote ? target.connectSecret : "");
```

LAN 会话中：

- `connectSecret` 为空；
- 没有检查 `Welcome` 的 proof；
- 没有固定 PC 的长期公钥；
- 没有验证 `from` 是否等于用户选择的 PC；
- 没有验证 server ID。

**触发条件**

同一 LAN 的攻击者可以：

1. 监听 discovery；
2. 抢占或伪造 stream 端口；
3. 向 headset 发送自己生成的 `Welcome`。

**可能影响**

- 攻击者成为 headset 的假 PC；
- 可向 headset 推送伪造视频流；
- 可接收 headset 向“PC”发送的流量；
- PC 侧设备批准是单向认证，不能帮助 headset 验证 PC。

**需要回答的问题**

1. RinCast 是否明确把 LAN 视为可信边界？
2. 如果要求抵御恶意 LAN 设备，PC 是否有稳定身份密钥？
3. 首次连接后是否应该 pin PC 公钥？
4. 手动输入 IP 时是否至少应校验 Welcome 来源地址？

**建议实验**

- 在隔离测试 LAN 广播伪造 Announce；
- 使用攻击者密钥向真实 headset 发送 Welcome；
- 观察 headset 是否在没有 PC 证明的情况下进入连接状态。

---

## SEC-02：X25519 低阶公钥处理是 fail-open

- **严重度**：高
- **类型**：确认缺陷
- **位置**：
  - `shared/src/crypto.cpp:58-95`
  - `shared/tests/core_tests.cpp:207-221`

**代码证据**

```cpp
if (crypto_verify32(shared, kZeroShared) == 0) {
    std::memcpy(shared, kLowOrderSubstitute, sizeof(shared));
    RC_LOGE("X25519 low-order peer public key detected; refusing predictable shared secret");
}
```

日志声称拒绝，实际把 shared secret 替换为源码中公开的 32 字节常量，然后继续派生密钥。

**触发条件**

对端提交低阶 X25519 公钥，例如全零公钥。

**可能影响**

- shared secret 可被任何读源码的人计算；
- LAN 会话 KDF context 不含随机 `connectSecret`，其余 transcript 基本是明文；
- 若握手记录者可识别该异常分支，可能推导会话密钥；
- 当前单测明确接受“确定性非零输出”，把风险行为固化成了测试契约。

**需要回答的问题**

1. 为什么原实现选择继续而不是返回失败？
2. 是否存在必须兼容的低阶公钥设备？
3. 测试是否应在发现该分支时直接断言握手失败？

**建议实验**

- 构造全零 peer public key；
- 完成 Hello/Welcome；
- 仅用公开 transcript 和 `kLowOrderSubstitute` 派生密钥；
- 尝试解密后续数据包。

---

## SEC-03：服务端可跨账户覆盖 headset ID

- **严重度**：高
- **类型**：确认缺陷
- **位置**：
  - `server/store.go:409-431`
  - `server/api.go:623-685`
  - `shared/src/discovery.cpp:20-22`

**代码证据**

`AddHeadset` 只统计当前用户的 headset 数量，然后直接写全局 bucket：

```go
return put(tx, bucketHeadsets, h.ID, h)
```

没有检查同一个 `h.ID` 是否已经属于另一个 `UserID`。

**触发条件**

1. 用户 A 已绑定 `hs-victim`；
2. 用户 B 得知该 ID；
3. B 用该 ID 发起 device code，并由自己的账户批准；
4. B 轮询 device token。

**可能影响**

- A 的设备绑定被 B 覆盖；
- 设备清单跨租户污染；
- 原设备可能被错误绑定到攻击者账户；
- 不一定直接登录 A 的账户，但破坏了设备身份完整性。

**建议实验**

- A 添加 `hs-victim`；
- B 使用同一 ID 完成链接；
- 检查 A/B 的 headset 列表。

**修复方向**

- 同一 bbolt 事务内检查已有记录；
- 不同用户占用同一 ID 时返回冲突；
- 或改用 `(userID, deviceID)` 复合 key，并要求设备私钥证明。

---

## SEC-04：refresh token 轮换不是原子操作，撤销可被竞态绕过

- **严重度**：高
- **类型**：确认缺陷
- **位置**：
  - `server/api.go:447-477`
  - `server/store.go:196-205,265-279`

**代码证据**

```go
t, err := s.store.RefreshTokenByHash(hash)
...
_ = s.store.DeleteRefreshToken(hash)
...
resp, err := s.issueSession(...)
```

读取、删除、签发是三个独立操作，且删除返回值被忽略。

**触发条件**

- 同一 refresh token 并发提交；
- refresh 与注销、改密、解绑、删除账户并发。

**可能影响**

- 一个旧 token 可产生多个有效后继 token；
- 已注销或改密前读取的 token 仍可能换发新会话；
- 被窃取 token 的攻击者可通过并发重试提高撤销竞态成功率。

**建议实验**

1. 用屏障同时发送 20 个相同 refresh 请求；
2. 统计成功响应和新 token 数量；
3. 在读取 token 后暂停，再改密/注销；
4. 恢复请求，检查新 token 是否有效。

**修复方向**

- 原子 `ConsumeAndRotateRefreshToken`；
- 删除失败不得签发；
- 在同一事务或严格串行状态机中检查撤销时间。

---

## SEC-05：设备 token 没有角色/scope 授权

- **严重度**：高
- **类型**：确认缺陷
- **位置**：
  - `server/api.go:102-111,203-227,239-264,741-928`

**代码证据**

`DeviceKind` 被写入 JWT，但受保护路由基本只检查：

- JWT 是否有效；
- 账户是否存在；
- 资源是否属于当前账户。

没有检查调用者是不是 `web`、`headset` 或 `pc`。

**可能影响**

被攻陷的 headset token 可以：

- `GET /api/v1/me/export`；
- 注册/删除 PC；
- 删除其他 headset；
- 调用 `/connect`。

PC token 也可以执行本应只允许 Web/headset 的操作。

**建议实验**

- 用 `deviceKind=headset` 的 token 调用 export、删除 PC、删除 headset；
- 当前实现会以账户所有者权限执行。

**修复方向**

- 明确 token scope；
- headset 只允许连接、查询可用 PC、必要遥测；
- PC 只允许 heartbeat、事件长轮询、注册自身；
- `/connect` 必须要求有效 headset token。

---

## SEC-06：设备解绑不撤销 access token，也不终止活跃会话

- **严重度**：中高
- **类型**：确认缺陷
- **位置**：
  - `server/api.go:816-825,874-883`
  - `server/api.go:20-21`

删除 PC/headset 时只删除 refresh token：

```go
_ = s.store.DeleteRefreshTokensForDevice(...)
```

access JWT 是无状态的，有效期 1 小时；已有 connect session 也不会被结束。

**可能影响**

- 解绑后的旧 access token 仍可继续调用 API；
- 旧 PC token 可重新注册相同 PC ID；
- 旧 headset token 仍可发起 `/connect`；
- 已建立云会话不会因解绑立即失效。

**建议实验**

- 签发 PC token；
- 删除 PC；
- 用旧 token 重新注册相同 ID；
- 对 headset 重复测试解绑后 `/connect`。

---

## SEC-07：修改密码的撤销存在同秒绕过

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `server/api.go:215-220,530-533`
  - `server/store.go:31-33`

撤销判断是：

```go
claims.IssuedAt < u.TokensValidAfter
```

两者都是 Unix 秒。如果 token 与改密发生在同一秒，`IssuedAt == TokensValidAfter`，旧 token 不会被拒绝。

**可能影响**

改密后旧 access token 仍可能有效至多 1 小时。

**建议修复**

使用单调递增 token version，或纳秒级撤销时间并纳入 claim。

---

## SEC-08：“本次允许但不记住”存在竞态，仍可能被持久化

- **严重度**：中高
- **类型**：确认缺陷
- **位置**：
  - `pc/streamer/src/app.cpp:183-200,450-467`
  - `pc/streamer/src/net/stream_server.cpp:101-109`

`m_server.Approve()` 先打开授权窗口，之后 UI 线程才执行：

```cpp
if (type == "approve" && !m.value("remember", true)) m_noRemember.insert(id);
```

如果 headset 在两者之间立即发送 Hello，`OnSessionStarted()` 看不到 `m_noRemember`，仍会写入 `trustedDevices`。

**可能影响**

用户明确选择“不记住”，设备却被持久化为受信设备。

**建议实验**

- 高频发送 Hello；
- 在 `Approve()` 返回后、`m_noRemember.insert()` 前插入延迟；
- 检查 `settings.json`。

---

## SEC-09：未认证 Hello 可在 prune 窗口内扩张审批状态并刷 UI

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/streamer/src/net/stream_server.cpp:135-183,215-223,311-323`
  - `pc/streamer/src/app.cpp:101-113`

64 项上限只在每 10 秒 prune 时执行。10 秒内可插入大量不同 `deviceId`，并反复触发 `PushUi()` 与 `ShowWindowRequest()`。

**可能影响**

- 审批 map 短时无界增长；
- UI 线程和窗口闪烁压力；
- 合法设备提示可能被攻击者覆盖。

**建议实验**

10 秒内发送数千个不同身份的合法 Hello，监控 map 大小、内存和审批回调次数。

---

## SEC-10：未认证 Argon2 请求可造成显著内存/CPU 放大

- **严重度**：中
- **类型**：确认的资源耗尽风险
- **位置**：
  - `server/auth.go:21-53`
  - `server/api.go:65,88-89,393,428-434`

Argon2id 参数为 64 MiB、time=2、threads=2。不存在的邮箱也会执行 dummy 校验；注册甚至在检查邮箱重复和用户上限前就执行 HashPassword。

单 IP 初始突发 20 个并发请求，理论上即可占用约 1.2 GiB 以上 Argon2 内存。

**建议实验**

- 对不存在邮箱并发发起 20 个登录请求；
- 监控 RSS、CPU、p99；
- 对已存在邮箱反复注册，确认仍执行完整 Argon2。

---

## SEC-11：HTTP 服务缺少请求体读取超时

- **严重度**：中
- **类型**：确认的资源耗尽风险
- **位置**：
  - `server/main.go:146-152`
  - `server/api.go:162-169`

只配置了 `ReadHeaderTimeout`，没有 `ReadTimeout`。`MaxBytesReader` 只限制 64 KiB，不限制读取耗时。

**触发条件**

攻击者发送完整请求头后，每隔几秒发送一个字节。

**可能影响**

连接、goroutine、文件描述符被长期占用。

**建议实验**

使用 raw socket 慢速发送 POST body，观察连接是否可保持超过 70 秒。

---

## SEC-12：logout 未限流且每次进入 bbolt 写事务

- **严重度**：中
- **类型**：确认的写放大风险
- **位置**：
  - `server/api.go:91,479-487`
  - `server/store.go:277-279`

随机 refresh token 也会调用 `DeleteRefreshToken`，即使 key 不存在仍进入 `db.Update`。

**可能影响**

竞争 bbolt 单写锁，放大 CPU、事务和潜在磁盘开销。

**建议实验**

持续用随机 token 调用 logout，监控写事务延迟和其他 API 的 p99。

---

## SEC-13：rendezvous 成功 register 响应绕过防放大约束

- **严重度**：中
- **类型**：确认的 UDP 放大风险
- **位置**：
  - `server/rendezvous.go:21-24,71-82,102-131`
  - `server/hub.go:276-320`

`ping`/错误路径使用 `reply()` 保证响应不超过请求；成功 `register` 使用无长度限制的 `rv.send()`，并主动向对端发送包含多个 peer 的通知。

**可能影响**

持有效 session token 的攻击者可能获得反射/放大能力。不是无条件未认证放大，但破坏了文件头声明的设计约束。

**建议实验**

填充最多 32 个 peer，发送最小 register，测量响应/请求字节比。

---

## SEC-14：音频设备和 loopback ring 是全局的，存在跨会话串音/注入风险

- **严重度**：高
- **类型**：设计风险；全局状态和 DACL 为确认事实
- **位置**：
  - `pc/audio-driver/setup/audio_setup.cpp:21`
  - `pc/audio-driver/RinCastAudio.inf:41-47,163-164`
  - `pc/audio-driver/src/Utilities/loopback.cpp:13-107`
  - `pc/audio-driver/src/Filters/minipairs.h:150-187`

只有一个全局 ring，INF 给 `WD`（Everyone）和 `RC`（Restricted Code）较宽权限。Microphone Feed 没有按 Windows session 或用户隔离。

**可能影响**

- 会话 A 的 headset 麦克风被会话 B 录到；
- 普通进程向虚拟麦克风注入音频；
- 多用户环境下的隐私泄露。

**建议实验**

在两个 Windows 用户会话分别打开 Feed/Microphone，检查跨会话是否可录到标识音频；用普通用户和 restricted token 尝试打开 endpoint。

---

## SEC-15：测试证书信任和删除范围过宽

- **严重度**：中
- **类型**：风险，主要影响开发/手动安装包
- **位置**：
  - `pc/installer/install.ps1:229-239`
  - `pc/installer/uninstall.ps1:37-39`
  - `scripts/build-all.ps1:244-249`

安装器仅凭 `RinCastTest.cer` 文件存在就导入 `LocalMachine\Root` 和 `TrustedPublisher`；卸载按 subject `CN=RinCast Test Signing` 删除所有匹配证书，不校验 thumbprint。

**可能影响**

- 无关证书被信任；
- 卸载误删其他开发包依赖的同 subject 证书。

正式发布路径会拒绝 `.cer`，因此正式包风险较低，但手动安装路径仍暴露该问题。

---

## SEC-16：Setup payload 解压只检查 `..` 子串

- **严重度**：低至中
- **类型**：健壮性/完整性风险
- **位置**：
  - `pc/installer/setup/setup.cpp:122-153`

```cpp
const fs::path path = to / fs::path(Widen(rel));
if (rel.find("..") != std::string::npos || !f) return false;
```

没有拒绝绝对路径、盘符路径、UNC、根相对路径和 Windows ADS。Windows 上右侧绝对路径会替换左侧基础目录。

**边界**

能篡改 setup payload 通常已接近控制 setup 程序，因此不应夸大为独立权限提升；但损坏/篡改包可能写到临时目录之外。

---

## SEC-17：Web 端把 180 天 refresh token 存入 localStorage

- **严重度**：低
- **类型**：设计风险
- **位置**：
  - `server/web/app.js:7-18`
  - `server/api.go:20-21`

当前 CSP 较严格，本次未发现直接可用 XSS；但 localStorage 会放大未来任意同源 XSS 的影响。

**建议**

评估 BFF + `HttpOnly`/`Secure`/`SameSite` cookie，或缩短 refresh token 生命周期。

---

# 三、PC Streamer 稳定性与并发

## STAB-01：detached 异步任务没有生命周期管理

- **严重度**：高
- **类型**：明确风险
- **位置**：
  - `pc/streamer/src/app.cpp:134-149,483-540`
  - `pc/streamer/src/main.cpp:267-276,420-421`
  - `pc/streamer/src/app.h:72-97`

```cpp
void App::RunAsync(std::function<void()> fn) {
    std::thread([fn = std::move(fn)] { ... fn(); }).detach();
}
```

登录、注册、云审批、防火墙操作、断开连接等任务捕获原始 `this`；`Shutdown()` 不等待它们。

**可能影响**

静态 `App` 析构后任务仍访问 `m_cloud`、`m_server`、`m_firewallMutex` 或 UI 状态，产生 UAF、崩溃或退出阶段异常。

**建议实验**

延迟 HTTP/防火墙调用，在任务执行中退出；用调试器或 ASan 观察对已析构成员的访问。

---

## STAB-02：VR bridge 启动失败后仍接受会话，后续可空指针崩溃

- **严重度**：高
- **类型**：确认缺陷
- **位置**：
  - `pc/streamer/src/app.cpp:82-86`
  - `pc/streamer/src/vr/vr_bridge_host.cpp:25-50,163-180`
  - `pc/streamer/src/session/client_session.cpp:1508`
  - `pc/streamer/src/stream/vr_stream.cpp:502-504,1031`

```cpp
if (!m_bridge.Start()) RC_LOGE("VR bridge failed to start");
```

只记录日志，仍启动服务器。`Configure()` 又无条件解引用 `m_shared->config`；后续 `Device()` 也可能为空。

**可能影响**

合法 headset 连接并触发 VR 时进程访问违规。

**建议实验**

故障注入 `CreateDevice()`、`CreateFileMapping()` 或 `MapViewOfFile()` 失败，再发送合法 Hello/ClientInfo。

---

## STAB-03：初始化失败路径未清理已启动 bridge 线程

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/streamer/src/app.cpp:114-117`
  - `pc/streamer/src/main.cpp:371-375`
  - `pc/streamer/src/vr/vr_bridge_host.cpp:81,86-89`

bridge 已启动并创建 joinable 心跳线程后，如果 `m_server.Start()` 失败，`main()` 直接返回而不调用 `Shutdown()`。静态析构时 `std::thread` 仍 joinable，会触发 `std::terminate`。

**建议实验**

故障注入 socket 打开失败，检查退出码和 terminate 信息。

---

## STAB-04：SteamVR driver 设备指针存在跨线程数据竞争

- **严重度**：高
- **类型**：明确风险
- **位置**：
  - `pc/driver-openvr/src/driver.cpp:1295-1298,1339-1358,1404-1413,1468-1475`

`RunFrame`/`TryAddDevices` 线程写入 `std::unique_ptr<Hmd>`、controllers、hands；`TrackingLoop` 无锁读取这些 `unique_ptr`。

**可能影响**

C++ 数据竞争/UB；`m_hmd` 在 `TrackedDeviceAdded()` 完成前已发布，TrackingLoop 可能在 `Activate()` 返回前调用 HMD 方法。

**建议实验**

- 在设备添加路径加延迟；
- 数百次启动/停止 streamer；
- TSAN 或压力测试观察偶发崩溃/重入。

---

## STAB-05：headset 断开时 Controller/Hand 输入不清零

- **严重度**：高
- **类型**：确认缺陷
- **位置**：
  - `pc/driver-openvr/src/driver.cpp:326-363,491-511,1422-1426,1467-1479`

`Controller::Update()` 和 `HandDevice::Update()` 在 `!connected` 时只更新 pose 后返回，Boolean/Scalar 组件不清零。

TrackingLoop 的断连分支只更新 HMD：

```cpp
} else if (!connected && have) {
    m_hmd->Update(t, false, 0);
}
```

**可能影响**

按下 trigger/grip/按钮时断开 headset，游戏持续收到卡住的输入。

**建议实验**

按住 trigger 后断开 headset/停止 streamer，用 SteamVR 输入调试器观察 trigger 和 connected 状态。

---

## STAB-06：tracking/producer liveness 判定不完整

- **严重度**：中
- **类型**：明确风险
- **位置**：
  - `pc/driver-openvr/src/driver.cpp:1383,1422-1426,1472-1475,1503-1506`
  - `pc/streamer/src/vr/vr_bridge_host.cpp:275-278,329-336`

HMD/Controller 只看 sequence 是否变化，不看 `receivedPcNs` 年龄；Body/Hand 反而有 500 ms/200 ms 新鲜度检查。TrackingLoop 每个 vsync 都更新 `producerHeartbeatNs`，即使 Present 线程已卡死。

**可能影响**

- tracking 停止但连接标志仍为真时，旧 pose 继续被发布为 valid；
- vrserver 渲染线程挂起但进程存活时，streamer 可能永远等待。

**建议实验**

1. 暂停 `PublishTracking()`，检查旧 pose 是否仍 valid；
2. 挂起渲染线程但保持进程存活，观察 producer 是否永不过期。

---

## STAB-07：音频 DMA 映射失败未检查，可能内核崩溃

- **严重度**：高
- **类型**：明确风险
- **位置**：
  - `pc/audio-driver/src/Main/minwavertstream.cpp:504-537,740-772,1417-1418,1450-1452`

两个分配路径都把 `MapAllocatedPages()` 结果赋给 `m_pDmaBuffer`，没有判空，仍返回 `STATUS_SUCCESS`。后续 capture/render 解引用 `m_pDmaBuffer + offset`。

**可能影响**

资源不足或故障注入时产生内核访问违例/bugcheck。

**建议实验**

Driver Verifier 或测试钩子强制映射返回 `NULL`，创建 capture/render stream 并进入 RUN。

---

## STAB-08：`Present()` 在 layer 绘制失败后仍发布槽位

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/driver-openvr/src/driver.cpp:767-879`

`DrawLayer()` 对 multisample、SRV/RTV 创建失败静默返回；`Present()` 不先清目标槽，仍 flush 并发布 slot。

**可能影响**

失败或缺失 layer 留下旧内容/未初始化内容，产生残影或单眼旧帧。

**建议实验**

故障注入 RTV/SRV 创建失败，检查发布槽是否包含旧帧。

---

## STAB-09：D3D11 初始化失败仍返回 `VRInitError_None`

- **严重度**：中
- **类型**：确认缺陷，静默失效
- **位置**：
  - `pc/driver-openvr/src/driver.cpp:577-578,778-785,957-1014`

`InitGraphics()` 是 `void`，失败只记录日志；`Activate()` 无条件返回成功。

**可能影响**

SteamVR 认为 HMD 正常，用户只看到黑屏或低频日志。

**建议实验**

强制 D3D11 初始化失败，检查 HMD 状态和 Present 行为。

---

## STAB-10：HandDevice 创建了 haptic 组件但没有转发路径

- **严重度**：中
- **类型**：待验证功能缺口
- **位置**：
  - `pc/driver-openvr/src/driver.cpp:442-520,642-681`

`HandDevice::Activate()` 创建 `/output/haptic`，但没有 `HapticHandle()` accessor；`RunFrame()` 只把 haptic 转发给 controllers。

**可能影响**

手部追踪模式下游戏触觉可能无效。是否可感知取决于游戏是否向 hand device 发送 haptic。

**建议实验**

在 hand-only 模式运行触觉测试游戏，记录 `VREvent_Input_HapticVibration` 的 componentHandle。

---

## STAB-11：VRCFT 在 flags 无效或数据过期时不清理旧表情/视线

- **严重度**：中
- **类型**：确认缺陷；是否产品意图待确认
- **位置**：
  - `pc/vrcft-module/RinCastModule.cs:41-54`
  - `pc/streamer/src/vr/face_share.cpp:42-65`

flags 无效时不赋值，过期直接 return，均保留最后值。

**可能影响**

headset 已断开或眼追失效，avatar 仍保持微笑、张嘴或旧视线。

**建议实验**

收到有效表情后关闭 face tracking，观察 500 ms 后 `UnifiedTracking.Data`。

---

## STAB-12：VRCFT `TryOpen()` 只捕获 `FileNotFoundException`

- **严重度**：中
- **类型**：明确风险
- **位置**：
  - `pc/vrcft-module/RinCastModule.cs:65-103`

`CreateViewAccessor()`、`ReadUInt32()` 可能抛出 `ArgumentException`、`UnauthorizedAccessException`、`ObjectDisposedException`、`IOException`，这些异常会逃逸。

**可能影响**

如果宿主没有逐模块异常保护，更新线程可能退出，之后再也不更新表情。

**建议实验**

启动前创建同名 16 字节映射，再加载模块；用低权限 token 打开映射。

---

## STAB-13：设置写盘失败仍向 UI 返回成功

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/streamer/src/settings.cpp:236-245`
  - `pc/streamer/src/app.cpp:424-441,477-482`

`SettingsStore::Update()` 返回 `void`；`SaveLocked()` 失败只写日志，UI 仍回复 `ok=true`。

**可能影响**

- 用户以为设置已保存，重启后恢复旧值；
- 删除受信设备时，UI 显示已删除但重启后设备重新受信。

**建议实验**

将设置目录设为不可写，修改设置并删除受信设备，检查回复和重启后的状态。

---

# 四、音频驱动

## AUDIO-01：默认配置下麦克风 loopback 完全不执行

- **严重度**：高
- **类型**：确认缺陷
- **位置**：
  - `pc/audio-driver/src/Main/adapter.cpp:49-52,200-203`
  - `pc/audio-driver/src/Main/minwavertstream.cpp:1368-1372,1450-1456`

`g_DoNotCreateDataFiles` 默认是 1。render stream 只有在 `!g_DoNotCreateDataFiles` 时才调用 `ReadBytes()`，而真正写入 loopback 的 `RinCastLoopbackWrite()` 就在 `ReadBytes()` 内。

**结果**

默认安装时 headset 麦克风数据永远不会进入 loopback，`RinCast Microphone` 只能输出静音。

**建议实验**

1. 默认安装，确认注册表无覆盖；
2. 向 `RinCast Microphone Feed` 播放 1 kHz 正弦波；
3. 同时录制 `RinCast Microphone`；
4. 将 `DoNotCreateDataFiles` 设为 0 后重复。

---

## AUDIO-02：loopback 两端采样格式不同，原始复制会严重失真

- **严重度**：高
- **类型**：确认缺陷
- **位置**：
  - `pc/audio-driver/src/Filters/minipairs.h:167-186`
  - `pc/audio-driver/src/Filters/speakerwavtable.h:17-61`
  - `pc/audio-driver/src/Filters/micarraywavtable.h:21-61`
  - `pc/audio-driver/src/Utilities/loopback.cpp:40-107`

Microphone Feed 使用 48 kHz、16-bit、stereo；Microphone capture 使用 48 kHz、32-bit、stereo。loopback 不做重采样、位深转换或声道重排，只复制字节。

**结果**

两个 16-bit 样本被拼成一个 32-bit 样本，音量、波形、帧对齐均错误。

**建议实验**

向 Feed 播放已知正弦波，用 32-bit capture 录制 Microphone，检查样本值、频谱和声道。

---

## AUDIO-03：loopback reset 从未被调用

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/audio-driver/src/Utilities/loopback.cpp:31-38`
  - `pc/audio-driver/src/Main/minwavertstream.cpp:1180-1207`

`RinCastLoopbackReset()` 只有定义，没有调用者。STOP/重建流不清空 ring。

**可能影响**

旧麦克风数据最多残留约 100 ms，被下一次 capture 读取，造成串音或隐私残留。

**建议实验**

播放独特标识音频后立即停止，再立刻开始录制，检查开头是否出现旧声音。

---

## AUDIO-04：音频 DMA 位移使用 32 位乘法

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/audio-driver/src/Main/minwavertstream.cpp:1316,1328-1329`
  - `pc/audio-driver/src/Main/minwavertstream.h:106-107`

```cpp
ULONG ByteDisplacement = ((m_ulDmaMovementRate * TimeElapsedInMS) + carry) / 1000;
```

乘法在 32 位内完成。192000 B/s 约 22.4 秒、384000 B/s 约 11.2 秒后可能超过 `2^32-1`。

**可能影响**

睡眠恢复、线程长时间挂起后音频位置跳变、爆音或循环错位。

**建议实验**

播放/录制后睡眠 30 秒，恢复后记录 DMA position 和波形。

---

## AUDIO-05：notification interval 截断为 0 时定时器不启动

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/audio-driver/src/Main/minwavertstream.cpp:526-530,1250-1269`

很小 buffer 的 `RequestedSize * 1000 / bytesPerSec / NotificationCount` 可能截断为 0；`m_ulNotificationIntervalMs == 0` 时 RUN 状态不会调用 `ExSetTimer()`。

**可能影响**

event-driven stream 无 completion notification、无声或应用超时。

**建议实验**

用 WASAPI event-driven 请求 32/64/128 帧 buffer，分别测试 1/2/4 个 notification。

---

## AUDIO-06：音频设备枚举/删除失败被当作成功

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/audio-driver/setup/audio_setup.cpp:35-49,71-92,107-110`

`SetupDiGetClassDevsW()` 失败直接返回 0，安装器可能误以为没有设备并继续创建；`DIF_REMOVE` 失败只打印错误，`CountDevices(true)` 仍返回发现数量，remove 仍返回 0。

**可能影响**

重复设备节点、假报告卸载完成。

**建议实验**

故障注入枚举失败和 `DIF_REMOVE` 失败；并发运行两个安装器。

---

# 五、安装、升级与发布

## INSTALL-01：卸载器无条件递归删除默认安装目录

- **严重度**：严重
- **类型**：确认缺陷，可能造成用户数据丢失
- **位置**：
  - `pc/installer/install.ps1:87-95,112-120`
  - `pc/installer/uninstall.ps1:81-88`

安装器对默认目录跳过“非空且无 sentinel 就拒绝”的保护；卸载器对默认目录即使没有 sentinel，也直接执行：

```powershell
rmdir /s /q "$installDir"
```

sentinel 文件内容声称“只有存在此文件时才删除目录”，默认目录分支违反该承诺。

**触发条件**

`%LOCALAPPDATA%\Programs\RinCast` 已存在并含用户文件；安装器写入 sentinel；之后卸载。

**建议实验**

在测试 VM 默认目录创建 `unrelated-user-data.txt`，不放 sentinel，安装后卸载，确认是否被删除。

---

## INSTALL-02：安装/升级没有事务、备份或回滚

- **严重度**：高
- **类型**：确认缺陷
- **位置**：
  - `pc/installer/install.ps1:100-120,290-298`
  - `pc/audio-driver/setup/audio_setup.cpp:92-100`

文件直接递归覆盖正式目录，没有 staging、版本备份或原子替换；不会清理新包已删除的旧文件。音频驱动使用 `INSTALLFLAG_FORCE`，没有版本检查。

**可能影响**

- 升级中断留下混合版本；
- 旧 DLL/UI/driver 残留；
- 驱动降级或失败后无法回滚。

**建议实验**

版本 A 升级到 B，通过文件锁/磁盘配额在第 N 个文件失败，检查是否混有 A/B 文件。

---

## INSTALL-03：管理员安装把用户目录注册为机器级组件

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/installer/install.ps1:19,126-156,197-204,255-261`
  - `pc/installer/uninstall.ps1:18-20,33-59,72-75`

管理员默认安装到管理员 `%LOCALAPPDATA%\Programs\RinCast`，但 OpenXR manifest 写 HKLM，快捷方式写 CommonPrograms，防火墙规则为机器级。

**可能影响**

其他用户看到快捷方式/OpenXR 项却无法访问文件；标准用户卸载又会跳过机器级清理。

**建议实验**

VM 中管理员 A 安装，标准用户 B 登录检查快捷方式、OpenXR 和防火墙；B 执行卸载检查残留。

---

## INSTALL-04：`vrpathreg` 原生退出码未检查

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/installer/install.ps1:209-218`
  - `pc/installer/uninstall.ps1:61-65`

PowerShell 5.1 不会因原生命令非零自动遵守 `$ErrorActionPreference='Stop'`；`Invoke-Guarded` 捕获不到失败。

**可能影响**

SteamVR driver 注册/注销失败仍报告成功。

**建议实验**

用假 `vrpathreg.exe` 返回非零，运行安装/卸载并检查退出码和最终提示。

---

## BUILD-01：Setup.exe 未签名

- **严重度**：中
- **类型**：确认事实
- **证据**：本轮对 `dist\RinCast-2.0.0-Setup.exe` 执行 Authenticode 检查，结果为 `NotSigned`，证书为空。
- **位置**：
  - `scripts/build-all.ps1:73-80,254-273`

**影响**

SmartScreen 警告、用户信任成本、供应链验证困难。

**需要回答**

正式发布是否必须签名？如果必须，构建脚本应在哪里接入签名和失败闸门？

---

## BUILD-02：APK 发布校验只拒绝 Debug 证书，不校验预期 release 指纹

- **严重度**：中
- **类型**：确认的发布策略缺口
- **位置**：
  - `.github/workflows/release.yml:124-139`

**可能影响**

任意非 Debug 签名包都可能通过当前检查，无法保证发布证书身份。

**建议**

在 CI 中固定预期 release certificate SHA-256，并逐架构/变体验证。

---

## BUILD-03：正式打包可在缺少 WDK/audio driver 时成功

- **严重度**：中
- **类型**：发布策略问题
- **位置**：
  - `scripts/build-all.ps1:161-170,188-195,244-247`

缺少音频驱动只打印 skip 信息，正式包仍可能成功。

**需要回答**

无音频驱动包是否允许作为正式发布？如果允许，是否应使用独立产品名/明确 `-AllowNoAudio`？

---

## BUILD-04：`latest/nuget.exe` 下载没有哈希或签名验证

- **严重度**：中
- **类型**：供应链风险
- **位置**：
  - `scripts/fetch-deps.ps1:22-25`

**建议**

固定版本、校验 SHA-256 或 Authenticode，并缓存依赖。

---

# 六、视频、编码与码率

## VIDEO-01：AMF/MF 忽略 capped VBR 和 profile，但 UI/AutoTune 假设其生效

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/streamer/src/stream/stream_config.h:124-126`
  - `pc/streamer/src/encode/amf_encoder.cpp:103-106,129-133,159-163`
  - `pc/streamer/src/encode/mf_encoder.cpp:121-133`
  - `pc/streamer/ui/app.js:847-853`
  - `pc/streamer/src/stream/vr_stream.cpp:1110-1118`

配置层默认要求 capped VBR，但 AMF/MF 硬编码 CBR；profile 变化时后端 `SetProfile()` 返回 false，AutoTune 每秒重试。

**可能影响**

- UI 显示未启用 CBR，实际运行 CBR；
- profile 的 QP floor/VBV 不生效；
- AutoTune 反复日志和无效重试。

**建议实验**

在 AMD/Intel 上切换 CBR 并触发 AutoTune 档位变化，检查实际 rate control、QP/VBV 和日志频率。

---

## VIDEO-02：AutoTune 在动态 QP Map 已开启时重复请求 FoveaOn

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/streamer/src/stream/stream_config.h:256-264`
  - `shared/include/rc/auto_tune.h:385-390`
  - `pc/streamer/src/session/client_session.cpp:1243-1245,1286-1288`

`foveaOn` 只检查几何挤压 `built.foveatedEyeWidth > 0`，不检查 `pc.foveatedEncoding` 已开启动态 QP Map。

**触发条件**

未启用几何挤压；动态 QP Map 已开启；CBR 关闭后仍持续存在 RateControl 压力。

**可能影响**

AutoTune 反复写 `foveatedEncoding=true` 并重建 VR/desktop，造成周期性黑屏和 GPU 资源抖动。

**建议实验**

持续注入 RateControl 压力，统计 foveatedEncoding 写入和 `Settings batch: rebuilt` 日志。

---

## VIDEO-03：NVIDIA desktop 半帧率时再次加倍码率

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/streamer/src/stream/desktop_stream.cpp:140-149`
  - `pc/streamer/src/stream/vr_stream.cpp:1121-1130`
  - `pc/streamer/src/encode/nvenc_encoder.cpp:455-458,623-630,687-693`

desktop 在 `halfRate` 时执行 `encoderKbps = target * 2`；NVENC 又根据实际帧间隔降低 frame rate，半帧率本身已提高每帧预算。

**可能影响**

实际码率接近目标两倍，pacing 积压、丢包或帧率进一步下降。

**建议实验**

固定低码率使 desktop 进入半帧率，记录目标码率、NVENC applied bitrate、实际 wire Mbps 和队列。

---

## VIDEO-04：超大帧被 packetizer 拒绝后仍计入已发送簿记

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/streamer/src/stream/video_sender.cpp:78-88,122-124`
  - `shared/src/video_transport.cpp:164-170`

`m_frameIndex`、`m_sent`、keyframe/recovery 状态在 `SendFrame()` 前更新；如果帧超过 2048 fragments，packetizer 提前拒绝，wire bytes 为 0。

**可能影响**

- 簿记认为帧已发送；
- 如果被拒绝的是关键帧，后续 P 帧可能持续无法解码；
- 没有立即请求新关键帧。

**建议实验**

构造超过 fragment 上限的 `EncodedFrame`，确认无 datagram 但 frameIndex 前进，再发送 P 帧观察恢复行为。

---

## VIDEO-05：VR 编码器创建失败时仍向头显报告 running

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/streamer/src/stream/vr_stream.cpp:208-213,1011-1015,1099-1103`

转换线程已上报 `"running"`；编码线程创建失败只每 500 ms 丢帧并写日志。

**可能影响**

UI/头显认为流运行中，实际无视频，排障困难。

**建议实验**

强制 `CreateEncoder()` 返回空，检查 `vrState`、头显提示和统计。

---

## VIDEO-06：`Configure()` 用同一个 bool 表示“失败”和“需要重启 SteamVR”

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/streamer/src/vr/vr_bridge_host.cpp:163-195`
  - `pc/streamer/src/session/client_session.cpp:1508-1509,1579-1583`

`CreateTextures()` 失败返回 false；成功但 render size 变化也返回 true。调用方无法区分配置失败与需要重启。

**可能影响**

纹理创建失败后仍 `SetHeadsetConnected(true)` 并启动流，可能使用旧纹理/旧配置。

**建议实验**

故障注入 `CreateTextures()` 失败，检查 StartVr 是否仍继续。

**修复方向**

返回显式结果枚举：Success / RestartSteamVr / Failed。

---

## VIDEO-07：`VideoSender::Stats()` 会清空 `framesLost`

- **严重度**：低
- **类型**：确认缺陷，可观测性
- **位置**：
  - `pc/streamer/src/stream/video_sender.cpp:396-403`
  - `pc/streamer/src/session/client_session.cpp:592-607,1772-1794`
  - `pc/streamer/src/app.cpp:344-345`

每次 `Stats()` 都执行 `m_stats.framesLost = 0`。UI、服务器统计、AutoTune 同时读取时会互相“偷”统计。

**建议实验**

无新 feedback 时连续调用两次 Stats，第二次 framesLost 变为 0。

---

## VIDEO-08：VR 专属设置变化也会重建全部 desktop 流

- **严重度**：中
- **类型**：确认缺陷，性能/生命周期
- **位置**：
  - `pc/streamer/src/app.cpp:387-400`
  - `pc/streamer/src/session/client_session.cpp:617,1291-1300`

`foveatedEncoding`、`foveaSize`、`foveaPeriphery`、`externalEyeTracking`、`vrSlicedEncoding`、`twoPassEncoding`、`encodeScalePct`、`l7Autoscale` 等变化统一触发 `_profile`，随后 VR/desktop 全部重建。

**可能影响**

desktop 无谓黑屏/卡顿、GPU 资源抖动。

**建议实验**

同时运行 VR/desktop，仅切换外置眼动，测量 desktop 帧间隔和重建日志。

---

## VIDEO-09：新会话未用 PC 已保存同步设置初始化

- **严重度**：中
- **类型**：待产品确认的风险
- **位置**：
  - `pc/streamer/src/session/client_session.cpp:172-191,897-903,946-997`
  - `pc/streamer/src/stream/stream_config.h:222`

构造时 `m_settings` 来自 headset Hello，`m_ownedSettings` 为空；新会话的 `server.info.settings` 也为空。PC 保存的 `tenBit`、`adaptiveBitrate` 等不会自动推给新会话。

**需要回答**

产品语义究竟是“headset 默认永远优先”，还是“PC 保存值应作为初次默认”？

**建议实验**

无会话时修改 PC `tenBit/adaptiveBitrate`，重置 headset 后重连，抓取 server.info 和实际 stream config。

---

## VIDEO-10：AMF `SetBitrate()` 忽略所有 `SetProperty()` 结果

- **严重度**：中
- **类型**：确认的错误处理缺陷
- **位置**：
  - `pc/streamer/src/encode/amf_encoder.cpp:266-289`

sender/UI 已更新目标码率，但 AMF 拒绝属性时不会触发重建或错误提示。

**建议实验**

记录每次 SetProperty 的 `AMF_RESULT`，运行中多次改变目标码率并观察实际输出。

---

## VIDEO-11：MF 在缺少 adapter LUID 时可能选择错误 GPU

- **严重度**：中
- **类型**：明确风险
- **位置**：
  - `pc/streamer/src/encode/mf_encoder.cpp:52-73`

只有成功读取 `MFT_ENUM_ADAPTER_LUID` 时才比较适配器；缺少属性时直接接受第一个 MFT。

**可能影响**

多 GPU 系统选择错误编码器，造成跨 GPU 复制、初始化失败或性能下降。

**建议实验**

枚举多 GPU 机器上的 MFT，记录 LUID 缺失情况，并验证最终激活适配器。

---

## VIDEO-12：`desktopMaxHeight` 缺少合理下限，可生成 2×2 配置

- **严重度**：低
- **类型**：确认缺陷
- **位置**：
  - `pc/streamer/src/settings.cpp:180-199`
  - `pc/streamer/src/stream/stream_config.h:207-212`
  - `pc/streamer/src/stream/desktop_stream.cpp:89-90`

手工设置为 1 等极小正数时，`Align(...,2)` 会抬到 2×2，编码器失败并每 500 ms 无限重试。

**建议实验**

设置 `desktopMaxHeight=1` 后启动 desktop，检查配置尺寸和重试日志。

---

# 七、Foveation、GSR 与 UI 契约

## FOV-01：QP Map 注释与实际执行路径相反

- **严重度**：低
- **类型**：文档/注释与代码不一致
- **位置**：
  - `pc/streamer/src/stream/stream_config.h:111-114`
  - `pc/streamer/src/stream/vr_stream.cpp:1120-1180`
  - `pc/streamer/src/encode/nvenc_encoder.cpp:537+`

注释说 QP map 只在几何挤压关闭时运行；实际是：

```cpp
if (job.foveated) {
    encoder->SetDynamicFoveation(...);
} else if (m_config.foveated) {
    encoder->SetFoveation(job.fovTan);
}
```

即几何挤压时运行动态 QP Map，否则才运行固定 QP Map。动态 QP Map 本身仍受 `pc.foveatedEncoding` 门控。

**影响**

后续维护者可能误删或误改门控。

---

## FOV-02：PC UI 的“headset 控制”徽章和禁用状态没有检查 foveation 是否实际激活

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `pc/streamer/ui/app.js:830-840`
  - `pc/streamer/ui/index.html:155-197`
  - `pc/streamer/src/stream/stream_config.h:115-155`

UI 只检查：

```js
const hFoveaSize = Number(state.session?.headsetFoveaSize || 0);
const hFoveaPeriph = Number(state.session?.headsetFoveaPeriphery || 0);
setOff($("#foveaSizeBar"), hFoveaSize > 0.01);
setOff($("#foveaPeripheryBar"), hFoveaPeriph > 0.01);
```

但后端实际要求：

```cpp
st.gazeFoveation || pc.externalEyeTracking
```

并且 `encodeScale >= 1.0f` 才会生成几何 foveation。

**触发条件**

headset gaze foveation 关闭、external eye tracking 关闭，但保存的 headset fovea 值非零。

**结果**

UI 仍显示“Controlled by headset”并禁用 PC 滑杆，但这些值不影响当前流。

**建议实验**

建立上述状态矩阵，检查 badge、disabled 和实际 stream config 是否一致。

---

## FOV-03：headset `foveaSize` 的加载范围、UI 和注释不一致

- **严重度**：低
- **类型**：确认的契约不一致
- **位置**：
  - `headset/app/src/main/cpp/app/settings.h:31-32`
  - `headset/app/src/main/cpp/app/settings.cpp:107-110`
  - `headset/app/src/main/cpp/app/screens.cpp:698-729`

加载逻辑接受并钳制到 `[0.10,0.80]`；UI 把 `<=0.16` 显示为 Auto，手动最小步进是 `0.20`；注释也写 `[0.20,0.80]`。

**结果**

手工写入 `0.12` 时，UI 显示 Auto，但 StreamSettingsJson 仍发送 `0.12`。

**建议实验**

写入 `"foveaSize":0.12`，重启后检查 UI 和发送给 PC 的 JSON。

---

## FOV-04：PC Foveation、每帧 metadata、pose/FOV/IPD 缺少有限性与范围校验

- **严重度**：中
- **类型**：防御性校验不足；异常协议输入下风险明确
- **位置**：
  - `headset/app/src/main/cpp/app/app.cpp:1326-1395,2630-2665,3448-3462`

只检查 foveation 尺寸和 `size > 0.05 && size < 1`，没有检查：

- `fw / eyeW >= size`；
- `fh / eyeH >= size`；
- NaN/Inf；
- `foveaStart` 是否在 `[0,1]`；
- `start + size <= 1`；
- `ipd` 合理上限；
- `fovTan`、`renderPose` 有限性。

**可能影响**

负 density、shader NaN、错误采样、projection 异常、持续黑帧。

**建议实验**

注入 `fw < eyeW*size`、`foveaStart=NaN`、`foveaStart=-0.2`、`ipd=NaN/100`、`fovTan=NaN`，检查 uniform 和最终画面。

---

## FOV-05：“Snapdragon GSR”存在静默算法降级

- **严重度**：中低
- **类型**：产品语义待确认
- **位置**：
  - `headset/app/src/main/cpp/gfx/scene.cpp:279-439`
  - `headset/app/src/main/cpp/app/app.cpp:2674-2681`

upscaling 开启、frame generation 关闭且 fused shader 可用时，优先使用 5-tap green-luma sharpening；完整 13-tap、edge-adaptive、Lanczos 风格 GSR 只在 frame generation 开启或 fused 不可用时使用。

**需要回答**

产品宣传的 GSR 是“始终完整算法”，还是允许轻量融合路径？如果允许，是否应在 UI/诊断中显示当前算法？

**建议实验**

同场景对比 fused 可用、fused 不可用、frame generation 开启三种路径的边缘、噪声、文本和帧时间。

---

## UI-01：新增滑杆缺少可访问名称关联

- **严重度**：中低
- **类型**：确认的可访问性问题
- **位置**：
  - `pc/streamer/ui/index.html:155-197`

六个新 range input 使用 `<h3>` + `<label><input><output>`，但没有 `id/for` 或 `aria-labelledby`。

**可能影响**

屏幕阅读器可能只读出当前数值，无法知道控件用途。

**建议**

为 label/input 建立明确关联，或使用 `aria-labelledby` 指向标题。

---

## UI-02：badge 对比度不足

- **严重度**：低
- **类型**：确认的可访问性问题
- **位置**：
  - `pc/streamer/ui/app.css:5-6,341`

文字 `#c8c8c8`、背景 `#8c8c8c`，11px 文本对比度约 2.01:1，低于 WCAG AA 4.5:1。

---

## UI-03：部分语言的 fovea hint 仍描述旧范围

- **严重度**：低
- **类型**：i18n 语义过期
- **位置**：
  - `pc/streamer/ui/i18n.js`

德语、西班牙语、法语、日语 `foveaSizeHint` 仍写旧 `0.1 - 0.8`；实际 UI 手动最小值为 20%，15% 是 Auto 显示位置。

---

## UI-04：重置眼动校准由四个独立请求组成，可能部分成功

- **严重度**：低
- **类型**：确认的可靠性风险
- **位置**：
  - `pc/streamer/ui/app.js:303-312`

四个字段分别调用 `setSettings`，没有事务、busy 状态或部分失败汇总。

**可能影响**

重置后 offset 已归零但 gain 仍旧，得到混合校准。

**建议实验**

让第 2 个请求失败，检查 UI 和实际校准状态。

---

## UI-05：OSC 眼动状态没有 live region

- **严重度**：低
- **类型**：可访问性
- **位置**：
  - `pc/streamer/ui/index.html:155-197`
  - `pc/streamer/ui/app.js:858-887`

`#externalEyeStatus` 更新 `textContent`，但没有 `role="status"` 或 `aria-live`。

---

# 八、头显端生命周期与渲染

## XR-01：`xrLocateViews()` 失败后仍提交零初始化视图

- **严重度**：高
- **类型**：确认缺陷
- **位置**：
  - `headset/app/src/main/cpp/xr/xr_context.cpp:875-905`
  - `headset/app/src/main/cpp/xr/xr_context.cpp:941-965`

即使 `xrLocateViews()` 失败或 `count < 2`，代码仍遍历两个 `XrView`：

```cpp
e.pose = SanitizePose(ToPose(views[eye].pose));
e.fov = views[eye].fov;
e.projection = Mat4::Projection(tan(e.fov.angleLeft), ...);
```

未填充的 view 是零初始化：pose 为零、FOV 为零、projection 退化。随后 `EndFrame()` 仍可能提交。

**可能影响**

黑帧、画面剧烈跳动、runtime validation 错误、明显不适。

**建议实验**

通过代理 loader/hook 让 `xrLocateViews()` 分别返回错误和 `count=1`，记录提交前的 view/projection。

**修复约束**

如果 `xrBeginFrame()` 已成功，仍必须正确配对 `xrEndFrame()`；可以省略无效 projection layer，不能简单跳过 EndFrame。

---

## XR-02：stream generation 校验与视频回调之间存在 TOCTOU

- **严重度**：中
- **类型**：明确并发风险
- **位置**：
  - `headset/app/src/main/cpp/net/stream_client.cpp:432-437,486-508`
  - `headset/app/src/main/cpp/app/app.cpp:1165-1206`

网络线程先在 mutex 下检查 generation，通过后释放 mutex，再调用 `m_cb.onVideoFrame()`。主线程可在检查与回调之间替换 decoder、`ResetStream()`。

**可能影响**

旧帧/旧 metadata 进入新 decoder，破坏参考帧链，产生花屏或恢复变慢。

**建议实验**

在 generation 检查后、回调前加 barrier；主线程替换 decoder 并 ResetStream，再放行旧回调。

**修复方向**

把 generation/decoder epoch 放入 `ReceivedFrame`，App 提交时再次校验。不要简单持 `m_streamsMutex` 调用回调，可能死锁。

---

## XR-03：设置解析失败返回“部分加载状态”，而不是默认设置

- **严重度**：中
- **类型**：确认缺陷
- **位置**：
  - `headset/app/src/main/cpp/app/settings.cpp:102-110,169,191-203`

`FromJson()` 原地逐字段修改；`Load()` 捕获异常后记录 “using defaults”，但返回的 `s` 已包含异常前成功解析的字段。

**示例**

前部 `foveaSize=0.4` 成功，后部 `vrScaleOfPanel` 类型错误，最终是混合状态，不是默认值。

**建议实验**

构造上述 JSON，重启后检查日志、UI 和 `StreamSettingsForPc()`。

**修复方向**

先在局部 `Settings parsed;` 中完整解析，成功后才替换当前设置。

---

## XR-04：Foveation 滑杆拖动状态跨页面生命周期残留

- **严重度**：中
- **类型**：确认的 UI 状态生命周期缺陷
- **位置**：
  - `headset/app/src/main/cpp/app/screens.cpp:698-729,1343-1362`

`dragFoveaSize` 和 `dragFoveaPeriphery` 是函数静态变量；提交只在页面继续构建且检测到 `!ui.IsHeld(...)` 时发生。

**触发条件**

拖动中切页、窗口隐藏、连接故障自动切页。release 提交逻辑不会运行；之后回页面可能突然提交旧拖动值。

**建议实验**

按住 foveaSize，注入连接故障切到 Computers，松开，再返回 VR Quality，检查设置是否无新拖动却变化。

---

## XR-05：decoder `Init()` 返回值被忽略

- **严重度**：中低
- **类型**：确认缺陷，但已有恢复机制
- **位置**：
  - `headset/app/src/main/cpp/app/app.cpp:1291,1375`
  - `headset/app/src/main/cpp/media/video_decoder.cpp:124-177`
  - `headset/app/src/main/cpp/app/app.cpp:1217-1271`

失败 decoder 仍放入 `m_decoders`，依赖每 5 秒恢复。

**可能影响**

用户看到黑屏/旧画面，最多等待约 5 秒才开始恢复；持续失败会反复重建。

**建议实验**

强制 Init 返回 false，测量失败到恢复时间和 keyframe 行为。

---

## XR-06：Java decoder 能力把不同 codec 的最大宽高合成为不存在的组合

- **严重度**：中低
- **类型**：确认的能力报告缺陷
- **位置**：
  - `headset/app/src/main/java/app/rincast/vr/MainActivity.java:154-246`

`maxW` 和 `maxH` 分别对所有硬件 decoder 取最大值。如果 A 支持 4096×2048，B 支持 2048×4096，会上报 4096×4096。

**可能影响**

PC 选择实际不支持的尺寸，decoder 初始化失败或反复恢复。

**建议实验**

mock 两个能力不同的 decoder；真机打印每个 codec/type 的宽高范围并与汇总值比较。

---

## XR-07：OpenXR layer 容器 `reserve(32)` 后保存元素裸指针

- **严重度**：中低
- **类型**：有人工触发条件的风险
- **位置**：
  - `headset/app/src/main/cpp/app/app.cpp:3440-3444,3497-3498,3526-3527,3557-3569`

同类 layer 超过 32 个时 vector 重分配会使保存的指针失效。

**边界**

当前协议 `kMaxStreams=16`，普通显示器数量通常低于 32，因此不是当前默认路径的确定缺陷。

**建议实验**

创建 33 个以上 quad/cylinder layer，用 ASan 或指针 canary 检测。

---

## XR-08：VR swapchain 销毁失败后没有恢复路径

- **严重度**：中低
- **类型**：待真机验证的生命周期风险
- **位置**：
  - `headset/app/src/main/cpp/app/app.cpp:1397-1413`
  - `headset/app/src/main/cpp/xr/xr_context.cpp:748-759`

```cpp
if (m_vrSwapchain.handle && !m_xr.DestroySwapchain(m_vrSwapchain)) return;
```

销毁失败直接返回，旧 swapchain 保留，没有 retired/retry 状态。

**建议实验**

hook `xrDestroySwapchain()` 返回错误，连续切换分辨率/刷新率。

---

## XR-09：GSR FBO 创建后未检查完整性

- **严重度**：低
- **类型**：确认的 GL 状态校验缺失
- **位置**：
  - `headset/app/src/main/cpp/gfx/scene.cpp:785-805`

没有调用 `glCheckFramebufferStatus(GL_FRAMEBUFFER)`。

**可能影响**

资源不足或尺寸超限时产生不完整 FBO，后续 GSR/frame generation 黑帧且缺少明确日志。

**建议实验**

强制纹理分配失败或使用接近 `GL_MAX_TEXTURE_SIZE` 的尺寸。

---

# 九、共享协议、FEC 与资源边界

## SHARED-01：FEC 重组接受不一致元数据及截断恢复分片

- **严重度**：中
- **类型**：确认的协议完整性问题，需要已认证对端
- **位置**：
  - `shared/src/video_transport.cpp:336-540`
  - `shared/include/rc/video_transport.h:217-232`

- `HandleFragment()` 未检查后续 fragment 的 `fragmentCount/streamId/codec/frameFlags` 是否与已有 assembly 一致。
- `HandleParity()` 只比较 `fragmentCount` 和 `fecGroupSize`。
- `TryRecover()` 对短 parity 执行 `resize(min(len, rec.size()))`，随后仍标记恢复。
- `TryComplete()` 未验证 `frame.size() == a.frameSize`。

**可能影响**

截断/损坏帧被当完整帧交给上层；恶意认证对端可推高内存。pending 上限 64 帧，但极端原始分片数据量仍可很大。

**建议实验**

构造短 parity、错误 frameSize、同一 frame 混用不同 fragmentCount，断言 handler 不应被调用。

---

## SHARED-02：控制通道发送队列无界，且缺少 4 MiB 发送上限

- **严重度**：低
- **类型**：确认的共享库资源边界缺陷
- **位置**：
  - `shared/src/connection.cpp:20,112-150`

接收侧有 4 MiB assembly 上限，发送侧没有对称限制；`m_sendQueue` 可无限堆积。

**建议实验**

使用不产生 ACK 的测试 socket，循环调用 SendControl，观察 RSS。

---

# 十、测试、CI 与构建卫生

## TEST-01：浏览器设置测试的断言和 fixture 已过期

- **严重度**：中
- **类型**：确认的测试失效
- **位置**：
  - `tools/test-setting-browser.mjs:344-346,510-520`

仍断言：

```js
assert.equal(open.foldRows, 10, ...);
assert.equal(open.keys, 15);
```

当前 Advanced 区域和 setting key 集合已变化；fixture 还缺少：

- `vrSlicedEncoding`
- `foveaSize`
- `foveaPeriphery`
- 新 `externalEye*`
- 新 foveation session 字段

**影响**

测试可能因旧夹具失败，或即使通过也没有覆盖新功能。

---

## TEST-02：`test-setting-intents.mjs` 仍使用旧 15-key 集合

- **严重度**：中
- **类型**：测试覆盖缺口
- **位置**：
  - `tools/test-setting-intents.mjs`

`Element.dataset` fixture 不设置 `autoFloor`；没有覆盖：

- headset badge 状态矩阵；
- Auto 边界；
- reset calibration；
- 部分失败；
- 新 external eye 设置。

**影响**

当前 PASS 不能证明新 UI 契约正确。

---

## TEST-03：`test-generation-contracts.py --self-test` 已复现失败

- **严重度**：中
- **类型**：确认的脆弱测试夹具
- **位置**：
  - `tools/test-generation-contracts.py:810`
  - `headset/app/src/main/cpp/media/video_decoder.cpp:248-249`

mutation fixture 使用 4 空格缩进：

```python
"AMediaFormat* fmt = AMediaFormat_new();\n    if (!fmt) {"
```

生产代码是 8 空格：

```cpp
AMediaFormat* fmt = AMediaFormat_new();
        if (!fmt) {
```

本轮复现输出：

```text
PASS: frame-generation/OpenXR static source contracts
AssertionError: self-test mutation is missing: media format alloc guard
```

**结论**

这是测试夹具过期，不是生产 null-check 缺陷。

---

## TEST-04：CI 没有运行多项关键契约测试

- **严重度**：中
- **类型**：CI 覆盖缺口
- **位置**：
  - `.github/workflows/ci.yml`

未运行或未明确包含：

- `tools/test-i18n-integrity.py`
- `tools/test-pc-video-settings.py`
- `tools/test-setting-intents.mjs`
- `tools/test-setting-browser.mjs`
- `tools/test-generation-contracts.py --self-test`
- 若干 decoder/thumbstick/shader contract tests

**影响**

本地全绿不能代表 CI 守住这些契约。

---

## TEST-05：i18n 完整性测试无法发现语义过期

- **严重度**：低
- **类型**：测试设计缺口
- **位置**：
  - `tools/test-i18n-integrity.py`

它检查 key 完整性、placeholder、Quest 措辞和 charset，但不检查：

- 数值范围是否与 UI 一致；
- 单位是否过期；
- HTML/JS 是否引用了不存在的 i18n key；
- 是否有多余 key。

---

## BUILD-05：CMake `copy_directory` 合并目录，不删除目标旧文件

- **严重度**：低
- **类型**：构建卫生风险
- **位置**：
  - `pc/streamer/CMakeLists.txt:55-59`
  - `pc/driver-openvr/CMakeLists.txt:13-18`

复用 build 目录时，已删除/改名的 UI 或 driver 资源可能残留在目标目录。

**建议实验**

构建 A，删除一个资源，构建 B，检查目标目录是否仍有旧文件。

---

# 十一、需要高智商模型重点判断的架构问题

以下问题不一定能凭单点代码判定，建议结合产品目标、威胁模型和真机数据回答。

1. **LAN 威胁模型**：RinCast 是否承诺抵御恶意 LAN 设备？如果没有，应在文档中明确；如果有，PC 身份认证是必补项。
2. **同步设置的所有权**：新会话应优先采用 headset 默认值还是 PC 上次保存值？当前 `rc::synced::kAll` 与首次同步时机需要统一设计。
3. **foveation 与 QP Map 的产品语义**：动态 QP Map、几何挤压、固定 QP Map 三者同时存在时，UI 应如何表达？哪些是互斥、哪些是叠加？
4. **GSR 质量承诺**：fused 5-tap 路径是否可标称完整 Snapdragon GSR？是否应显示当前算法路径？
5. **音频多用户模型**：虚拟麦克风应机器全局还是按 Windows session 隔离？Feed endpoint 是否应禁止普通应用直接访问？
6. **设备 token scope**：headset/PC token 是否应永远不能访问账户管理 API？建议默认拒绝而不是只依赖资源归属检查。
7. **refresh token 撤销模型**：轮换、注销、改密、解绑需要怎样的事务边界和 token version？
8. **安装模型**：默认 per-user 安装与管理员安装是否应彻底分叉？机器级组件是否必须安装到 ProgramFiles？
9. **失败状态建模**：当前多个 bool 同时表示成功/失败/需重启，是否应统一为显式状态机？
10. **测试策略**：静态契约测试、纯函数测试、真实进程测试和真机测试分别应覆盖哪一层？哪些测试只能证明字符串存在，不能证明功能生效？

---

# 十二、建议的验证实验清单

## 12.1 安全实验

- [ ] 伪造 LAN Announce/Welcome，验证 headset 是否无 PC 认证连接。
- [ ] 全零 X25519 公钥握手，验证是否应拒绝。
- [ ] 两个账户使用同一 headset ID，验证跨账户覆盖。
- [ ] 20 并发相同 refresh token，统计有效后继 token。
- [ ] headset token 调用 export/删除 PC/删除 headset。
- [ ] 解绑后继续使用旧 access token。
- [ ] 同秒签发 token 后立即改密。
- [ ] 两个 Windows 会话之间测试虚拟麦克风串音。
- [ ] 伪造 UDP 源地址测量 rendezvous 放大率。

## 12.2 稳定性实验

- [ ] bridge Start/CreateTextures 故障注入。
- [ ] 登录/防火墙任务阻塞时退出 Streamer。
- [ ] 数百次设备添加/移除，观察 driver 数据竞争。
- [ ] 按住 trigger 后断开 headset。
- [ ] 暂停 tracking 发布但保持连接。
- [ ] 挂起 vrserver 渲染线程。
- [ ] Driver Verifier 强制 `MapAllocatedPages()` 失败。
- [ ] 强制 D3D11/SRV/RTV 创建失败。

## 12.3 音频实验

- [ ] 默认安装下 Feed → Microphone 正弦波测试。
- [ ] `DoNotCreateDataFiles=0` 后重复，检查 16/32-bit 失真。
- [ ] Feed 停止后立即开始 capture，检查旧音频残留。
- [ ] 睡眠 30 秒恢复后检查 DMA position。
- [ ] WASAPI event-driven 32/64/128 帧 buffer。
- [ ] 枚举/删除设备失败注入。

## 12.4 头显与渲染实验

- [ ] hook `xrLocateViews()` 返回错误/count=1。
- [ ] generation 检查与视频回调之间注入 barrier。
- [ ] 部分合法、部分非法的 settings.json。
- [ ] 拖动 fovea 滑杆时切页/断连。
- [ ] 强制 decoder Init 失败。
- [ ] 注入异常 foveation metadata。
- [ ] 33+ layer 指针稳定性。
- [ ] swapchain destroy 失败。
- [ ] GSR FBO 不完整。

## 12.5 安装与发布实验

- [ ] 默认目录含无关文件时安装/卸载。
- [ ] 升级第 N 个文件失败，检查混合版本和回滚。
- [ ] 管理员安装、标准用户使用/卸载。
- [ ] `vrpathreg` 返回非零。
- [ ] 无 WDK/audio driver 的正式打包策略。
- [ ] Setup/APK 签名与证书指纹校验。

---

# 十三、已核对但未认定为缺陷的项目

为避免误报，以下路径也进行了重点核对：

1. **`job.width/job.height`**：补丁相关编码尺寸使用正确，没有回退到 `job.encWidth/job.encHeight`。
2. **headset `foveaSize/foveaPeriphery == 0`**：跟随 PC 的合并逻辑正确；非零覆盖 PC。
3. **几何 foveation 与动态 QP Map**：当前代码确实可以同时工作，与 UI 的“叠加”描述一致；问题是 `stream_config.h` 注释写反。
4. **`kGsrFs` 的 `1.0 - vUv.y`**：结合 GL 底部原点，不是垂直翻转 bug。
5. **`xrWaitFrame()/xrBeginFrame()` 失败路径**：基本安全，`BeginFrame()` 返回 false 后 Render 会退出。
6. **MediaCodec 正常路径**：未发现确定性 UAF 或 double-free。
7. **视频分片重组**：已有 fragmentCount/index、pending 数量、duplicate、tail 长度等边界防护；SHARED-01 是特定元数据一致性和短 parity 问题，不应扩大成“FEC 普遍内存破坏”。
8. **AEAD nonce**：方向字节和 64 位序号分离，未发现明显 nonce 重用。
9. **refresh token 存储**：数据库保存 SHA-256 hash，没有明文存储。
10. **SteamVR `Present()` 空指针**：调用 `OpenBackbuffer()` 前检查了 `m_device`，D3D11 初始化失败不应被夸大为“必然空指针崩溃”。
11. **当前新构建的 `dist\RinCast.apk`**：已确认包含补丁后的 `vr.foveaSize` 字符串和更新后的 charset；`dist` 中更旧的 version-named APK 才是过期产物。

---

# 十四、建议修复顺序

## P0：先修安全与数据丢失

1. INSTALL-01：卸载器默认目录递归删除。
2. SEC-02：X25519 低阶公钥 fail-open。
3. SEC-03：跨账户 headset ID 覆盖。
4. SEC-04：refresh token 原子轮换与撤销。
5. SEC-05：设备 token scope。
6. SEC-01：明确并修复 LAN PC 身份认证。

## P1：默认功能与稳定性

7. AUDIO-01/AUDIO-02：默认麦克风静音与格式错误。
8. STAB-05：断连输入卡死。
9. STAB-01/STAB-02/STAB-03：异步任务、bridge 初始化失败、线程生命周期。
10. STAB-07：音频内核映射判空。
11. XR-01：OpenXR 视图定位失败处理。
12. INSTALL-02：升级事务与回滚。

## P2：恢复、码率与协议完整性

13. SEC-06~SEC-13。
14. VIDEO-01~VIDEO-06。
15. XR-02~XR-06。
16. SHARED-01。
17. FOV-02/FOV-04。

## P3：可观测性、UI、测试与发布卫生

18. Stats 破坏性读取、失败状态显式化。
19. UI 可访问性和 i18n。
20. 修复 TEST-01~TEST-03，并把关键工具测试纳入 CI。
21. Setup/APK 签名、release 证书指纹、audio-less 发布策略。
22. 统一文档、注释、配置值和测试夹具。

---

# 十五、给审查 AI 的最终问题

请后续审查者不要只回答“有没有 bug”，而是对每个问题明确给出：

1. 你是否同意它是缺陷，还是可接受的设计？
2. 你的结论依赖哪些源码证据？
3. 最小复现条件是什么？
4. 修复后应增加哪个自动化测试或真机实验？
5. 修复是否会改变协议兼容性、设置语义或用户数据？
6. 是否存在本文遗漏的同类问题？

尤其需要重新独立判断：

- LAN 无双向认证是否在当前产品威胁模型内；
- refresh token 与设备解绑的撤销边界；
- 音频 loopback 的默认门控是否来自 Microsoft sample 的遗留语义；
- `xrLocateViews()` 失败后的 OpenXR 合规处理方式；
- foveation/QP Map/GSR 的产品承诺与实现差异；
- 安装器默认目录策略是否应该允许“收养”已有目录。
