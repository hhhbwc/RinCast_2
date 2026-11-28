# RinCast 全链路可视化架构速查手册

> **用途**：供维护者与新接手的 AI 在 **3 分钟内吃透全仓**。所有模块名、端口、协议类型与文件路径均对应当前仓库真实源码（`kProtocolVersion = 3`）。
> 配合阅读：`docs/ARCHITECTURE.md`（叙述版与实测分段延迟）、`docs/PROTOCOL.md`（线协议细则）、`docs/SETTINGS.md`（设置说明）。

---

## 1. 全系统宏观拓扑

```mermaid
flowchart LR
  subgraph HMD["头显端 (headset/ · Android OpenXR + GLES 3.2 / Linux)"]
    H_XR["xr/ OpenXR 会话与输入\n(Quest / PICO / HTC / AndroidXR)"]
    H_APP["app/ 状态机 & VR UI\n(app.cpp / screens.cpp)"]
    H_DEC["media/ 解码与音频\n(AMediaCodec + AAudio/Opus)"]
    H_GFX["gfx/ 渲染管线\n(注视点还原 / 插帧 / CAS / 色彩)"]
    H_LOG["app/file_log.cpp\n(rincast-hmd.log 8MB 轮换)"]
    H_NET["net/ stream_client & cloud"]
  end

  subgraph PC["Windows PC 端 (pc/streamer/ · C++20 / D3D11)"]
    P_UI["ui/ WebView2 + Win32 托盘\n(index.html / app.js / main.cpp)"]
    P_SESS["session/client_session\n(控制面 / 同步所有权 / AutoTune / HmdLog)"]
    P_CAP["capture/ DXGI 多屏桌面捕获"]
    P_VR["vr/ vr_bridge_host + steamvr\n(共享内存三缓冲 + Seqlock)"]
    P_ENC["stream/ & encode/\n(Foveator + ColorConvert + Motion + NVENC/AMF/MF)"]
    P_SEND["stream/video_sender\n(MTU 分片 / XOR FEC / Pacing / Guard)"]
    P_AUD["audio/ WASAPI 环回 & 虚拟麦"]
    P_OSC["vr/osc_eye_receiver\n(外置眼动 OSC 9945)"]
  end

  subgraph DRV["PC 驱动与生态模块"]
    D_SVR["pc/driver-openvr\n(SteamVR Direct Mode 驱动)"]
    D_AUD["pc/audio-driver\n(ROOT\\RinCastAudio 虚拟声卡)"]
    D_VRC["pc/vrcft-module\n(VRChat 面捕/眼动)"]
  end

  subgraph CLOUD["云端账号与打洞服务 (server/ · Go + bbolt)"]
    S_API["HTTPS API & Web\n(Argon2id / JWT / 设备码登录)"]
    S_RDV["UDP 38720 Rendezvous\n(仅交换地址打洞，不中继视频)"]
  end

  H_NET <-->|"UDP 38710 局域网发现 (明文)"| P_SESS
  H_NET <-->|"UDP 38711 加密多路复用\n(Control / Video / FEC / Audio / Tracking / Face / Body)"| P_SESS
  H_NET <-->|"HTTPS + UDP 38720"| S_API
  H_NET <-->|"UDP 38720 打洞"| S_RDV
  P_SESS <-->|"HTTPS 长轮询 + UDP 38720"| S_API
  P_UI <-->|"WebView2 JSON postMessage"| P_SESS
  D_SVR <-->|"D3D11 共享纹理 + 姿态 Seqlock"| P_VR
  P_AUD <--> D_AUD
  P_SESS -->|"FaceTracking 70 维"| D_VRC
  P_OSC -->|"外置眼动注视点"| P_ENC
  P_VR --> P_ENC
  P_CAP --> P_ENC
  P_ENC --> P_SEND
  P_SEND -->|"Video + Parity"| H_NET
  H_NET --> H_DEC --> H_GFX --> H_XR
  H_LOG -->|"hmd.log (prev- + 5s 增量)"| H_NET
```

---

## 2. VR 视频帧全链路数据流（Pose → Photon）

```mermaid
flowchart LR
  subgraph S1["1. 采集与渲染 (PC)"]
    T1["头显采样姿态 TrackingPayload\n(含 GazePayload / 手柄)"] -->|"UDP 38711"| B1["vr_bridge_host\nSeqlock 写入姿态"]
    B1 --> G1["SteamVR 游戏渲染\nDirect Mode Present"]
    G1 --> B2["共享内存三缓冲槽位\n(纹理 + 渲染姿态 + frameIndex)"]
  end

  subgraph S2["2. 预处理与编码 (pc/streamer/src/stream & encode)"]
    B2 --> F1["Foveator 注视点压缩\n(fovea_placement.h / fovea_qp.h)"]
    B2 --> M1["MotionEstimator 运动场\n(32px 块 + 3x3 局部共识过滤)"]
    F1 --> C1["ColorConverter D3D11 Shader\n(RGB -> NV12 8-bit / P010 10-bit)"]
    C1 --> E1["硬件编码器\nNVENC (P3/AQ/切片/参考帧失效恢复)\nAMF / MediaFoundation"]
  end

  subgraph S3["3. 发送与拥塞控制 (shared/include/rc & video_sender)"]
    E1 --> SF["StaleFlush 过期帧丢弃\n(stale_flush.h / frame_queue_bound.h)"]
    SF --> PK["MTU 分片 (LAN 1400B / WAN 1200B)\n+ XOR FEC 校验包"]
    PK --> PC1["Pacing + QueueGuard + LossBrake\n+ WireCeiling + FpsLadder"]
    PC1 -->|"ChaCha20-Poly1305 AEAD"| NET["UDP 38711 传输"]
  end

  subgraph S4["4. 解码、后处理与上屏 (headset/app/src/main/cpp)"]
    NET --> RX["stream_client 组包\n& FEC 丢包恢复"]
    RX --> DEC["video_decoder\n(AMediaCodec -> AImageReader -> OES 纹理)"]
    DEC --> FG["frame_generation.h\n(运动场插帧 / 门控)"]
    FG --> PP["scene.cpp 后处理\n(注视点反拉伸 / Lanczos2 / CAS 锐化 / Vibrance / DarkGamma)"]
    PP --> XR["xrEndFrame 投影层提交\n(携带渲染姿态交由 Compositor TimeWarp)"]
  end

  RX -.->|"VideoFeedbackPayload\n(decodeMs / queueDelayMs / loss / lastGoodFrame)"| PC1
```

---

## 3. 握手、设置同步与零 adb 日志回传时序图

```mermaid
sequenceDiagram
  autonumber
  participant H as 头显 (headset/app)
  participant P as PC Streamer (client_session)
  participant UI as PC WebView2 UI
  participant F as PC 磁盘 (DataDir/logs/)

  Note over H,P: 局域网 UDP 38710 发现 或 云端 UDP 38720 打洞完成
  H->>P: Hello (X25519 临时公钥 + Ed25519 身份签名 + 设备信息)
  alt 首次连接且 requireApproval=true
    P->>UI: 弹窗请求用户审批 (Allow once / Always allow / Deny)
    UI-->>P: 用户批准，写入 trustedDevices 并锁定公钥
  end
  P-->>H: Welcome (sessionId + 加密通道建立)

  H->>P: Control: client.info (显示参数 / 解码器能力 / 初始设置)
  P->>F: streamer.log 记录 Headset initial settings
  P-->>H: Control: server.info (PC 能力 / 共享同步设置)
  P-->>H: Control: desktop.monitors + vr.state + stream.config

  par 双向设置同步 (Last change wins)
    UI->>P: setSettings (PC 改开关)
    P->>F: SettingsStore::Update 自动 diff 日志 (PC setting changed)
    P-->>H: Control: server.info (下发 PC 侧修改的共享键)
    H->>H: ApplyPcSettings (本地回填并保存，不回传防成环)
  and 头显改开关
    H->>H: App::SaveSettings 自动 diff 日志 (Headset setting changed)
    H->>P: Control: settings.set (携带 _pcRevisions 防旧快照覆盖)
    P->>F: streamer.log 记录 Headset setting changed
    P->>P: ScheduleVideoRestart (按需平滑重建视频流)
  end

  par 零 adb 头显日志自动同步 (rc::msg::kHmdLog)
    H->>P: Control: hmd.log (prev-<runId>，尾部 512KB + final:true)
    P->>F: 立即落盘 logs/hmd-<pk8>-prev-<runId>.log (flush)
    loop 每 5 秒增量泵送 (支持 UTF-8 边界对齐与 8MB 轮换衔接)
      H->>P: Control: hmd.log (<runId>, 8KB 分块)
      P->>F: 追加并 flush 到 logs/hmd-<pk8>-<runId>.log (单 run 封顶 16MB)
    end
  and 实时闭环控制 (1 Hz)
    H->>P: Control: stats.client (decodeMs / 渲染指标)
    P->>P: RunAutoTune + L7Autoscale
    P-->>H: Control: vr.poseWait (姿态等待统计)
    H->>P: Control: vr.phase (shiftNs / slipNs 校准 SteamVR vsync 相位)
  end
```

---

## 4. 头显端应用状态机（`headset/.../app/app.cpp`）

```mermaid
stateDiagram-v2
  [*] --> Home: App::Init (StartFileLog + LoadSettings + OpenXR)
  Home --> Connecting: 选择 LAN / USB / Cloud PC
  Connecting --> Home: 握手失败 / 被拒 / 超时 (_connectFailed)
  Connecting --> Desktop: 收到 server.info (启动 hmd.log 泵送)
  Desktop --> LaunchingVr: 启动 SteamVR / 游戏 (vr.state = launching/running)
  LaunchingVr --> Vr: 首帧 VR 视频解码完成 (切入投影层)
  LaunchingVr --> Desktop: SteamVR 启动失败或用户取消
  Vr --> Desktop: 用户主动切回桌面 (m_vrLeftByUser = true，游戏后台保持)
  Desktop --> Vr: 用户从菜单返回 VR
  Desktop --> Home: 断开连接 (StopHmdLogPump 保留 offset)
  Vr --> Home: 断开连接
```

---

## 5. 全仓目录职责与关键文件速查表

| 目录 / 模块 | 职责说明 | 核心入口文件 |
|---|---|---|
| `shared/include/rc/` | **跨端唯一事实来源**：线协议、加密、拥塞/队列/插帧纯算法、参数边界 | `protocol.h`、`settings_bounds.h`、`log_text.h`、`queue_guard.h`、`auto_tune.h`、`stale_flush.h`、`frame_generation.h`、`fovea_placement.h` |
| `pc/streamer/src/` | PC 串流主程序（单实例 Win32 托盘 + WebView2 + 会话/编码/音频/输入） | `main.cpp`、`app.cpp`、`settings.cpp`、`session/client_session.cpp`、`stream/vr_stream.cpp`、`stream/video_sender.cpp`、`encode/nvenc_encoder.cpp` |
| `pc/streamer/ui/` | PC 端 7 国语言 WebUI（纯原生 HTML/CSS/ESM JS，无框架构建负担） | `index.html`、`app.js`、`app.css`、`i18n.js` |
| `pc/driver-openvr/` | SteamVR Direct Mode 驱动（虚拟头显 + 手柄姿态映射 + 触觉回传） | `package/rincast/`、`vr_bridge.h`（位于 `pc/common/`） |
| `pc/audio-driver/` | Windows 内核虚拟声卡驱动（`RinCast Speaker` / `Microphone` / `Feed`） | `ROOT\RinCastAudio` |
| `pc/vrcft-module/` | VRChat 面捕/眼动桥接模块（接收头显 70 维表情与眼动） | `pc/vrcft-module/` |
| `pc/installer/` | 单文件自解压安装/卸载器（内嵌 `install.ps1` / `uninstall.ps1`） | `setup/setup.cpp` |
| `headset/app/src/main/cpp/` | Android OpenXR 头显端（多设备适配、解码、插帧、3D UI、键盘、日志） | `app/app.cpp`、`app/screens.cpp`、`app/file_log.cpp`、`media/video_decoder.cpp`、`gfx/scene.cpp`、`xr/xr_context.cpp`、`headsets/` |
| `headset/linux/` | Linux / Steam Frame 头显端适配 | `headset/linux/`、`media/video_decoder_v4l2.cpp` |
| `server/` | Go 账号与打洞服务端（bbolt、Argon2id、JWT、设备码登录、UDP 38720） | `main.go`、`api.go`、`auth.go`、`store.go`、`rendezvous.go`、`hub.go`、`ratelimit.go` |
| `tools/` | 离线门禁、契约测试、日志联合诊断、环境体检、浏览器测试与压测工具 | `run-offline-gates.py`、`triage.py`、`preflight.py`、`test-bounds-sync.py`、`test-setting-browser.mjs`、`test-apk-integrity.py` |

---

## 6. 新 AI 接手必读：架构红线与常用命令

### 不可破坏的冻结约束
1. **协议冻结**：`kProtocolVersion == 3`、`VrFrameMetadata`（104 字节及所有字段偏移）、`kMotionUnitPixels == 4`、`blockSize == 32`、线协议包头、KDF/签名向量、共享内存布局与既有日志字段名**不得随意变更**。
2. **性能审计保护区**：`shared/include/rc/queue_guard.h` 与 `ClassifyBottleneck` 保持不动；不照搬 Virtual Desktop / ALVR 源码。
3. **参数边界单一事实来源**：所有用户可调上下限定义在 `shared/include/rc/settings_bounds.h`（`rc::bounds`）；HTML `pct-auto` 滑块最左一格固定为 `k*Min - step` 保留给 Auto，由 `tools/test-bounds-sync.py` 自动防漂移。
4. **操作红线**：未获授权不得 commit/push（远端只用 `new_origin`）；不得自动启动 `RinCast Streamer.exe`；不得自动安装 APK 到设备。

### 排障与离线验证一键命令
```powershell
# 1. 日常开发快速门禁（~40s，含 PC 单测 + 契约测试 + 边界防漂移 + triage/preflight）
python tools/run-offline-gates.py --fast

# 2. 发版前全量门禁（+ 无头浏览器 UI 测试 + Android APK 编译与完整性校验）
python tools/run-offline-gates.py --full

# 3. 真机排障：联合分析 PC streamer.log 与自动同步回来的 logs/hmd-*.log
python tools/triage.py "%LOCALAPPDATA%\RinCast\logs"

# 4. 本机环境体检（防火墙 / 端口 / 虚拟声卡 / SteamVR 驱动 / WebView2 / settings.json）
python tools/preflight.py
```
