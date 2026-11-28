# RinCast v2 工程推进与独立审核报告（2026-11-29）

- **审查与研发对象**：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`
- **当前开发分支**：`feat/foveation-and-scheduler-v2`（基于 `main` = `9fc493b` / Tag `v2.0.0-v5-verified`，**均未 push**）
- **本报告涵盖提交**：从上一份记录基线 `d0e7a1e` 往后的全部 **6 笔代码提交 + 文档提交**（`9291e23` .. `4016818`，含本报告本身后续提交），涵盖第一轮审查修复与 **Task 4.2（注视点 1:1 整数像素/色度相位对齐 + 解码吞吐感知外围密度）** 完整落地、GPU 像素证明、23/23 全量门禁通过、安装包重新打包与 PICO 4 真机无线覆盖安装。
- **前置对照文档**：[`RINCAST_FULL_AUDIT_FIXES_AND_HANDOFF_20261129.md`](./RINCAST_FULL_AUDIT_FIXES_AND_HANDOFF_20261129.md)、[`POST_DEVICE_TEST_EXECUTION_20261129.md`](./POST_DEVICE_TEST_EXECUTION_20261129.md)

---

## 一、审阅快速索引：本轮完整提交链（`d0e7a1e..HEAD`）

为了便于第三方工程师或审查 AI 逐笔 `git show` 核验与二分定位，所有变更已拆分为彼此独立、单笔可编译通过的原子提交（均不改动冻结契约 `kProtocolVersion == 3`、`VrFrameMetadata`、`queue_guard.h`、`ClassifyBottleneck`）：

| 顺序 | Commit | 核心主题 | 关键修改文件 | 验证门禁 |
|---|---|---|---|---|
| 1 | `9291e23` | `kBlitExtGsrFs` 真 12-tap SGSR1 Lanczos2 升级与 6 项 WGL 像素证明 | `scene.cpp`、`test-shader-coordinate-pixels.py` | WGL 15/15 PASS（`isolation=0`, err ≤ 0.0031） |
| 2 | `4aac1f9` | `PlaceFovea` / `SetDynamicFoveation` 缩放尺度同源、`OscEyeReceiver` 向量校准、`10 Mbps` 码率下限统一 | `vr_stream.h/.cpp`、`stream_config.h`、`osc_eye_receiver.cpp`、`app.js`、`screens.cpp`、`test-bounds-sync.py` | bounds/pc-video/streamer-tests 全过 |
| 3 | `fba62ae` | `recordLogs=false` 启动零磁盘/零预轮转与中途关闭主动释放 HMD 日志句柄 | `app.cpp`、`settings.h/.cpp`、`client_session.h/.cpp`、`test-setting-sync.py`、`streamer-tests/main.cpp` | setting-sync + streamer-tests 全过 |
| 4 | `7d640ac` | 第一轮全面交叉审查、矛盾点揭露与下版本架构交接文档 | `RINCAST_FULL_AUDIT_FIXES_AND_HANDOFF_20261129.md` | 文档基线 |
| **5** | **`15aaca3`** | **Task 4.2a：注视点中心区偶数像素+4:2:0 色度相位对齐（D3D11 + OpenGL 双硬件 1px 证明）+ `kCasExtFs` 内眼缝隔离 + `kGsrFs` `highp` 注视框坐标** | `fovea_placement.h`、`vr_stream.cpp`、`headset/app.cpp`、`scene.cpp`、`shader-probe/main.cpp`、`streamer-tests/main.cpp`、`test-shader-coordinate-pixels.py` | **D3D11 1px 零模糊实证 + WGL 17/17 PASS** |
| **6** | **`4016818`** | **Task 4.2b：基于 `maxFpsAtMaxRes` 解码吞吐预算的注视点 `Auto` 外围自适应压缩** | `foveator.h`、`stream_config.h`、`client_session.cpp`、`shared/tests/core_tests.cpp` | **23/23 `--full` 全过 + core_tests 扩展矩阵 PASS** |

---

## 二、新推进的核心工程改动与数学/硬件实证（`15aaca3` + `4016818`）

### 2.1 Task 4.2a：消除注视点“开后比关掉糊”的亚像素双重线性模糊（`15aaca3`）

#### 问题数学根因
此前在 `DEVICE_TEST_REPORT_20261128.md`（PICO 4 `vrScale=1.1`）及源码推导中发现：即使中心区域理论上分配了 1:1 密度，双端重采样坐标公式如下：
- PC 端 `foveator.cpp`：挤压纹理单眼像素中心 $k + 0.5$（$k \in [0, \text{encEye} - 1]$）映射回源图 UV 时，中心清晰区 `[a, a + F)` 内采样位置为：
  $$\text{srcCoord}(k) = k + 0.5 + a \cdot (1 - s) \cdot \text{srcEye}$$
- 头显端 `scene.cpp` (`kFoveateFs` / `Foveate()`)：全图显示位置 $m + 0.5$ 映射回挤压纹理像素位置为：
  $$\text{encCoord}(m) = m + 0.5 - a \cdot (1 - s) \cdot \text{eyeDim}$$

只要偏移项 $\Delta_{\text{px}} = a \cdot (1 - s) \cdot \text{eyeDim}$ **不是整数**，就会同时在 **PC D3D11 双线性采样器 (`D3D11_FILTER_MIN_MAG_MIP_LINEAR`)** 和 **头显 OpenGL ES 采样器 (`GL_LINEAR`)** 上触发亚像素混合（最坏偏移 `0.5 px` 时相当于水平+垂直 50%/50% 四像素平均糊化）。
- **典型高发场景 1（固定注视点）**：当透镜 `fovTan` 不对称（例如 `{1.0, 0.9, 0.95, 1.1}`），`rc::FoveaSquare` 计算出垂直原点 $a_y \approx 0.1634146$，乘以 $(1 - s)\,\text{eyeH} \approx 1184$ 得到 $\Delta_y \approx 193.483\text{ px}$——**几乎命中正 `0.5` 亚像素灾难点，每一帧都在双端重度软化！**
- **典型高发场景 2（眼动追踪）**：`VrStream::PlaceFovea` 在挤压纹理坐标系按 `32 px` HEVC CTU 对齐 `a` 后，$a_{\text{ctu}} \cdot (1 - s) \cdot \text{srcEye} = 32m \cdot \frac{1 - s}{s}$，当 `encEye` 经过 16 像素对齐导致 $s \neq 0.5$ 时同样产生任意小数偏移。
- **叠加隐患（NV12 / P010 4:2:0 色度相位）**：若 $\Delta_{\text{px}}$ 是**奇数整数**，亮度 Luma 虽然 `1:1` 对齐，但 Cb/Cr 2×2 色度块相位会在挤压帧发生半格偏移，彩边文本出现色散。

#### 实现方案（零协议破坏，复用既有 `VrFoveationMetadata`）
1. 在 `shared/include/rc/fovea_placement.h` 新增纯函数 **`SnapFoveaOriginToEvenPixels(float a, float fSize, float density, uint32_t eyeDim)`**：
   - 将 $\Delta_{\text{px}} = a \cdot (1 - \text{density}) \cdot \text{eyeDim}$ 量化到最近的**偶数像素** $2N$，再反算 $a_{\text{snapped}} = \frac{2N}{(1 - \text{density}) \cdot \text{eyeDim}}$，并用 `maxEvenPx = floor((1 - fSize) * spanPx / 2) * 2` 安全钳位在 `[0, 1 - fSize]`；
   - 包含 `NaN/Inf`、`eyeDim < 4` 及 `density >= 1 - 1e-4` 退化保护；
   - 步进量化误差不超过 `1 px`（约 `0.08%` 眼幅），且对于眼动追踪分支是在 **22px 施密特滞回锁定的 `rememberedPx` 之上** 确定性求解——注视凝视期间 `m_foveaStart` 仍然 **0 帧间抖动**，完全不破坏 HEVC P 帧参考链。
2. 接入双端全链路：
   - **PC 端**（`pc/streamer/src/stream/vr_stream.cpp:122-186`）：眼动跟踪分支（CTU 量化后）与中心回退分支（`200 ms` 平滑归中动画结束稳态后）均执行 `rc::SnapFoveaOriginToEvenPixels`。
   - **头显端**（`headset/app/src/main/cpp/app/app.cpp:1478-1484`）：首帧尚未收到 `VrFoveationMetadata` 前的默认初始化同样经过 `rc::SnapFoveaOriginToEvenPixels`，消除冷启动首帧偏移。
3. 顺带消除两处头显端着色器隐蔽隐患（`headset/app/src/main/cpp/gfx/scene.cpp`）：
   - **`kCasExtFs::ApplyCasExt` 内眼缝隔离加固**：此前 `BlitExternal`（超分关、插帧关的路径）仅用 `0.5 * invSize.x` 且未对主采样坐标 `tc` 做单眼钳位，现升级为与 `kExternalMovedFs` / `kBlitExtGsrFs` 完全同标准的 `1.5 * halfTexel` 内眼缝防护（`tools/shader-probe/main.cpp:105` 变异基线同步更新）；
   - **`kGsrFs` 注视框坐标精度提升**：`kGsrFs` 段声明了 `precision mediump float;`，导致 Adreno GPU 上 `uFoveaStart` / `uFoveaSize` 及 `foveaWeight` 边缘混合在 `fp16` 下量化粗糙，现显式升为 `highp` 与 `Foveate()` 一致。

#### 双 GPU 硬件实证结果（非纸面推算）
- **PC D3D11 硬件实测**（`tools/streamer-tests/main.cpp:840-922`，RTX 4060）：
  - 在 `256x256`、`F=0.50`、`periphery=0.35`（`encEye=176`, $s=0.375 \neq 0.5$）+ 不对称 `fovTan = {1.0, 0.9, 0.95, 1.1}` 上构造 `1px` 黑白交替棋盘格；
  - **对照组（Unsnapped `rc::FoveaSquare`）**：内框大量像素双线性混灰（`unsnappedMixed > 100`）；
  - **修复组（`SnapFoveaOriginToEvenPixels`）**：`(shiftX & 1) == 0 && (shiftY & 1) == 0`，且整个中心内区 **`snappedMixed == 0` 且逐像素 `exactMismatch == 0`**。
- **OpenGL WGL 硬件实测**（`tools/test-shader-coordinate-pixels.py:990-1049`，RTX 4060 GL 4.6）：
  - `current-blitext-one-sided-pad`：在 `2828/2880` 单侧裁剪缓冲上验证 `kBlitExtFs` + `uSharpen=0.5` **`mismatch=0, max_error=0.000000, isolation=0`**；
  - `current-blitext-fovea-1px-roundtrip`：以非 2 次幂尺寸 `224x64`（挤压 `144x44`，$s_x = 2/7, s_y = 3/8$）配合 `1px` 网格测试真实 `kBlitExtFs`，整个清晰区内部 ROI **`mismatch=0, max_error=0.000000, finite=True`**。

---

### 2.2 Task 4.2b：解码吞吐预算感知的注视点 `Auto` 外围压缩（`4016818`）

#### 动机与设计约束
11/28 PICO 4 真机测得解码能力 `maxFpsAtMaxRes = 45`（`17.8 ms` 解码预算 = `0.8 * 1000 / 45`）。此前 `stream_config.h:144` 在用户把“外围密度 (`foveaPeriphery`)”设为 `0`（自动档）时，死板写死 `0.50f`，使得 `2368x2368` + 固定中心 `0.60` 产出的编码尺寸高达 `1888x1888/眼`，在 72 Hz 请求下触发 `19.1 ms > 17.8 ms` 解码墙并掉到 29–37 fps。

#### 实现逻辑（严格保护现有 `A12` 1.7M 组合不变量与中心 1:1 密度）
1. **`rcs::Foveator::AutoPeriphery(fovea, requestedFps, maxFpsAtMaxRes)`**（`pc/streamer/src/stream/foveator.h:29-42`）：
   - 当 `maxFpsAtMaxRes == 0` 或 `requestedFps <= maxFpsAtMaxRes * 1.03f`（解码器扛得住请求帧率，或用户已改用 45 Hz）：**保持 `0.50f` 完全不变**；
   - 当解码能力低于请求帧率（如 PICO 4 `45` fps 跑 `72` / `90` Hz）：
     - 目标像素面积比 $\alpha = \operatorname{clamp}(0.80 \cdot \text{maxFpsAtMaxRes} / \text{requestedFps},\, 0.05,\, 1.0)$（`0.80` 与 `rc::AutoTune` 解码预算公式同源，留足 20% 余量）；
     - 等效单轴尺度 $R = \sqrt{\alpha}$，反解仅压缩外围时所需密度 $s = \frac{R - F}{1 - F}$，钳位于 `[kFoveaPeripheryMin (0.25f), 0.50f]`；
     - **数值效果举例（`F = 0.60`, `foveaPeriphery = Auto(0)`）**：
       - PICO 4 `72 Hz`（`45/72`）：$s \approx 0.268$，`2160` 眼幅从 `1728` 自动压到 **`1520`（-22.6% 解码像素量）**，`2368` 从 `1888` 压到 **`1680`（-20.8% 像素量）**，同时**中心 `60%` 视区保持严格的 `1:1` 原生清晰度且满足头显硬校验 `fw >= eyeW * size`**；
       - PICO 4 `90 Hz`（`45/90`）：`AutoPeriphery` 安全钳位在 `0.25f`；
       - 用户手动滑块设置任何非零 `foveaPeriphery`（`> 0.05f`）时，**完全尊重用户手动值**，不干预。
2. **`stream_config.h` + `client_session.cpp`**：
   - `BuildVrStreamConfig` 末尾新增带默认值参数 `uint32_t maxFpsAtMaxRes = 0`，既有全部离线测试（含 `A12` 170 万组扫描）行为零漂移；
   - `BuildVrStreamConfigGuarded`（含 `ClientSession::StartVr` 主流程）自动传入 `dec.maxFpsAtMaxRes`；
   - `StartVr` 日志增强：在既有 `VR stream: foveated ...` 行末追加 `, fovea %.2f, periphery %.2f`，便于从 `streamer.log` 一眼确认实际生效的外围密度。
3. **`shared/tests/core_tests.cpp:6620-6666` 新增 `TestFoveaGridAndBudget()`**：全面验证 `SnapFoveaOriginToEvenPixels`（5 种分辨率 × 3 档 `fSize` × 4 档密度 + 异常值）、`AutoPeriphery` 各分段边界，以及 `BuildVrStreamConfig` 自动/手动模式与头显下限不变量。

---

## 三、全量构建、离线门禁、打包与真机部署实测记录

在完成提交 `15aaca3` 与 `4016818` 后的最新验证结果如下（**最后一处源码与测试改完后重跑全量门禁，零后续代码编辑**）：

### 3.1 PC Release 编译与 `--full` 全套 23 项离线门禁
- 命令：`cmake --build build/pc --config Release --parallel` + `python tools/run-offline-gates.py --full --out build/gate-out/full-v2-report.json`
- 总览：**`23 passed, 0 failed, 0 skipped  (--full)`**

| 门禁 | 状态 | 耗时 | 实测细节 |
|---|---|---|---|
| `build-pc-tests` | PASS | 3.1s | MSVC Release `/utf-8` 增量全编译通过（含 `RinCast Streamer.exe`、`driver_rincast.dll`、`RinCast Setup.exe`） |
| `py:test-bounds-sync` | PASS | 0.0s | `settings_bounds.h` ↔ `index.html` ↔ `screens.cpp` ↔ `app.js` 同步守卫通过 |
| `py:test-setting-sync` | PASS | 6.0s | CPU harness 实编译通过（含 `CloseHmdLogs` 与 `recordLogs` 联动） |
| `py:test-pc-video-settings` | PASS | 0.1s | 全视频设置键与单触发重建契约通过 |
| `py:test-decoder-contracts` / `generation` / `thumbstick` | PASS | 0.0s / 0.4s / 0.0s | 静态管线契约全过 |
| `py:test-i18n-integrity` | PASS | 0.1s | 361 PC `en` / 345 HMD `kEn` / 878 非 ASCII 字符 / 2196 baked glyphs 100% 覆盖 |
| `py:test-shader-coordinate-pixels` | PASS | 1.2s | RTX 4060 GL 4.6：**17/17 PASS**（含新增 `blitext-one-sided-pad`、`blitext-fovea-1px-roundtrip`，误差最高 `0.003097`，`isolation=0`） |
| `py:triage` | PASS | 0.1s | `[VR]`/`[Desktop]` 交错解析自测全过 |
| `node:check:app.js` / `i18n.js` / `setting-intents` | PASS | 0.1s / 0.0s / 0.2s | JS 语法与状态机契约全过 |
| `env:preflight` | PASS | 8.3s | 5 pass, 3 warn (宿主机正运行旧版 `RinCast Streamer` 占用端口及未知网卡档，0 fail) |
| `exe:rincast-streamer-tests` | PASS | 3.7s | **`ALL STREAMER TESTS PASSED`**（含 D3D11 `1px fovea grid` 实测、OSC Vec 校准、`Load(false)` 静默测试） |
| `exe:rincast-core-tests` | PASS | 11.1s | **`ALL TESTS PASSED (2 skipped)`**：透明披露内部 2 项条件跳过——① 未设 `RINCAST_TEST_MULTICAST=1` 跳过组播发现测试；② 宿主机存在活动 `RinCast Streamer.exe` 进程，时序敏感的 `TestPacingFrameBudget` / `TestPacingBurstShaping` 按设计 `SKIP`（需 `RINCAST_TEST_TIMING_SENSITIVE=1` 强制） |
| `exe:rincast-headset-tests` / `json-field` / `hello-trust` / `portmap` | PASS | 2.8s / 0.0s / 0.0s / 10.6s | 全量通过 |
| `node:setting-browser` | PASS | 93.0s | 26 控件真实 DOM 点击与 21 语言组全过 |
| `android:assembleStandardDebug` | PASS | 18.8s | Gradle JDK 17 构建 `standard` Debug APK 成功 |
| `apk:integrity` | PASS | 0.1s | `APK integrity ok (app-standard-debug.apk, version 2.0.0)` |

### 3.2 `dist/` 发布包整理与 PICO 4 真机无线覆盖安装
- 已执行 `powershell -ExecutionPolicy Bypass -File scripts\build-all.ps1 -Skip audio,server -Package -DebugApk -BuildDir build` 生成 `4016818` 最新版本包（仅 `--pack` 打包至 `dist\`，严守规范未自动运行 `Setup.exe` / `install.ps1` / `RinCast Streamer.exe`）：
  - `dist\RinCast-2.0.0-Setup.exe`（`3,566,249 B`, SHA-256 `14388077eeede2d876e3f6f5d3417296ca9ea64d2157ceed6b8809e8285b3311`）
  - `dist\RinCast-2.0.0-windows-x64.zip`（`1,521,113 B`, SHA-256 `b984ffd95a4026a1dbbdf0376fe1efa406d244f4b6c1d484612f022a2b403da`）
  - `dist\RinCast.apk` / `dist\RinCast-2.0.0-debug.apk`（`38,773,267 B`, SHA-256 `521109cc30ccba8c958412a565f75225657018041584d7e6b45a41edcc3c9c42`）
  - `dist\RinCast-quest1.apk` / `dist\RinCast-2.0.0-quest1-debug.apk`（`38,942,389 B`, SHA-256 `4e9805ac3383079b80e40b65c5e39a80526148cbbc1bc4ba87ced517f796f3ba`）
- 无线 ADB 安装结果：检测到在线 **PICO 4**（`192.168.6.119:5555`, `product:Phoenix model:A8110 device:PICOA8110`），已按规范执行 `adb -s 192.168.6.119:5555 install -r headset\app\build\outputs\apk\standard\debug\app-standard-debug.apk` 并返回 **`Success`**。

---

## 四、给审阅者的重点核查建议与遗留边界

请审阅人重点关注以下 5 项设计权衡与验证缺口：

1. **PICO 4 真机 A/B 实测待确认项（最高优先级）**：
   - 用户手动运行最新版 `dist\RinCast-2.0.0-Setup.exe` 更新 PC 端后，请重点对比两项实机体验：
     1) 关闭插帧开超分 / 关闭超分时，中心文字/线条在开启固定或眼动注视点后是否与关闭注视点同等锐利（检验 `15aaca3` `2N` 网格 + 真 12-tap `kBlitExtGsrFs` 效果）；
     2) 检查 `streamer.log` 中 `VR stream: foveated ..., encoding ... (..., fovea ..., periphery ...)`，观察在 PICO 4 默认 `72 Hz` + `foveaPeriphery = Auto (0)` 下，`decodeMs` 是否成功压进 `< 17.8 ms` 解码预算以内。
2. **Task 4.2 余留演进：L7Autoscale 与注视点的协同优先级（下步决策点）**：
   - 目前为兼容 `core_tests.cpp` `A12`（断言 `encodeScale < 1.0f` 时必须关闭几何挤压 `squeeze = false`），`stream_config.h:137` 仍保留了 `cfg.encodeScale >= 1.0f` 前置条件；
   - 副作用是若用户开启 `l7Autoscale` 且 85% 降档，会退回纯均匀缩放并关闭注视点 1:1 清晰区（2368 @ 85% = 2012x2012 反而大于注视点编码像素）。建议审阅确认下一步是否允许修改 `A12` 契约，在“注视点开启时令 L7Autoscale 先收紧 `AutoPeriphery`/停用 `85%` 回退”而非关闭注视点。
3. **Go 云端服务端（`server/`）需在带 Go 工具链的机器补测**：
   - 当前 Windows 开发机 `PATH` 无 `go`，`cd server && go test ./...` 与 `server` 编译尚未在本机运行（前序安全补丁 `82d0c2b` 仅完成了 Go 源码走读，且 `scripts\build-all.ps1` 本轮使用了 `-Skip server`）。
4. **未动项按顺序继续排队（Task 4.3 多 GPU / 4.4 / 4.5 / 5 / 6）**：
   - **Task 4.3（剩余部分）**：NVIDIA NVENC 的 `SetProfile()` 热重配置已就绪，AMD (`amf_encoder.cpp`) 与 Intel/MF (`mf_encoder.cpp`) 无硬件实测条件未盲加实验性动态 QP 属性；`vrBitrateMbps` / `fecPercent` 等前端拖动当前仍遵守 `test-pc-video-settings.py` 全量热重建契约；
   - **Task 4.4**：`L7Autoscale` 自动回升需确认打破 `autoscale.h` 冻结设计注释的授权后实施；
   - **Task 4.5**：Link Policy 可选“按 `maxFpsAtMaxRes` 自动建议匹配刷新率”开关（如自动降 45 Hz/72 Hz 匹配）；
   - **Task 5**：PICO / HTC / AndroidXR 权限热授权后 `XR_EXT_eye_gaze_interaction` ActionSpace 重建与 Project Cymple UDP `22999` 接入。
5. **分支与仓库提交收尾**：
   - `main`（`9fc493b` / `v2.0.0-v5-verified`）与 `feat/foveation-and-scheduler-v2` 当前均为本地提交、未推至 `new_origin`。建议审阅通过并完成一轮 PICO 4 真机实测（确认无回归）后，再由用户指令决定是否归档根目录过程 `.md` 并推送 `new_origin`。
