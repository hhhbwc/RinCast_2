# RinCast 深度项目审查、缺陷修复与下版本架构交接文档（2026-11-29）

- **审查对象仓库**：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`
- **基准对照文档**：`POST_DEVICE_TEST_EXECUTION_20261129.md`、`POST_DEVICE_TEST_ACTION_PLAN_20261129.md`、`DEVICE_TEST_REPORT_20261128.md`、`HANDOFF_RINCAST_V5_20261128.md`、`NEXT_VERSION_PLAN_20261128.md`、`PRODUCTION_READINESS_AUDIT_20261128.md`、`AUDIT_VERIFICATION_AND_FIXES_20261128.md`
- **Git 基线状态**：
  - `main` = `9fc493b` = 本地 Tag `v2.0.0-v5-verified`（领先 `new_origin/main` `a6c1006` 共 31 个提交，**尚未 push**）
  - 当前开发分支：`feat/foveation-and-scheduler-v2`（已提交 HEAD `d0e7a1e`，在 `main` 之上包含 `f86c5a4` Task 4.1 与记录提交 `a9c764b`、`d0e7a1e`）
  - **本轮工作区状态**：**16 个文件有已验证的未提交修改（+481 / -97）**，已完成全套 PC 源码重编 + 全量 23/23 `--full` 离线门禁与 Android Debug APK 构建验证。

> 本文档面向下一位接手开发的工程师 / 高能力 AI，系统梳理：
> 1. 对 11/28–11/29 各项执行报告的**逐条源码级核验（哪些成立、哪些文档与代码不符）**；
> 2. 本轮审查发现并已**原地修通且过全套门禁的 6 类真实代码/契约缺陷**；
> 3. **实跑门禁与测试精确口径**（含环境跳过的 subtest 与未覆蓋区域透明声明）；
> 4. 针对 **Task 4.2（注视点清晰度根治）→ 4.5 / Task 5（多头显与外置眼动） / Task 6（多 GPU 与跨端）** 的深度架构约束、隐蔽联动坑点与建议设计公式。

---

## 一、对现有更新与执行记录的源码级交叉核验

### 1.1 已核实完全成立的核心成果

1. **v5 安全与稳定性补丁（`82d0c2b`）**：
   - **Go 云端服务端**：
     - `server/store.go`：`RotateRefreshToken` 在单次 `bbolt` 事务内原子消费旧 refresh token 并校验存活用户后写入新 token；`ChangePassword` 支持基于旧 `PasswordHash` 的 CAS，并发冲突返回 `errPasswordMismatch`（`server/api.go` 映射为 HTTP `409 conflict`）并递增 `User.TokenVersion` 使所有旧 access token 即刻失效；`UpdateUserName` 保持 `TokenVersion` 不变（已确定语义为改名保活）；`AddHeadset` 检测设备已绑定其他 `UserID` 时返回 `errExists`（HTTP `409 headset_claimed`）防止头显被抢注。
     - `server/api.go`：`requireKinds` 中间件对 `/api/v1/pcs`、`/api/v1/headsets/{id}`、`/api/v1/connect` 及账户路由做 fail-closed 作用域限制；`server/main.go` 补充 `ReadTimeout: 30s`；`server/security_audit_test.go`（218 行）补充并发 refresh 竞争、并发改密 CAS、失效 tokenVersion 及非法设备类型拒收测试。
     - *注：本 Windows 审阅机 `PATH` 无 `go` CLI，服务端通过源码与 diff 核验，需在有 Go 环境的终端跑一次 `cd server && go test ./...`。*
   - **加密与运行时保护**：
     - `shared/include/rc/crypto.h` / `shared/src/crypto.cpp`：`SessionKeys::valid` 显式标记握手密钥有效性，遇到 X25519 全零共享密钥时擦除缓冲区并返回 `valid = false`，`pc/streamer/src/net/stream_server.cpp` 与 `headset/app/src/main/cpp/net/stream_client.cpp` 均在握手层拒收非法 `Hello`/`Welcome`。
     - `headset/app/src/main/cpp/xr/xr_context.cpp`：`BeginFrame` 写入 `frame.viewsValid`，当 `xrLocateViews` 失败或视图数 `< 2` 时，跳过 projection 图层提交并补充 `head` 定位。
     - `pc/driver-openvr/src/driver.cpp`：手柄或手势追踪器断连（`!connected`）时显式清零所有布尔按键、摇杆和扳机分量，避免断连残留卡键。
     - `pc/audio-driver/src/Main/minwavertstream.cpp` & `pc/audio-driver/src/Utilities/loopback.cpp`：修复 DMA 缓冲映射空指针、64 位时间位移计算溢出、停止喂流时重置环回缓冲以及 48 kHz 16-bit → 32-bit 立体声扩展边界问题。
     - `pc/streamer/src/app.h` / `app.cpp`：用 `m_asyncThreads` + `m_shuttingDown` 追踪后台异步任务生命周期。
2. **零 ADB 联合诊断与日志清洗闭环（`b4c81d2`, `1905ad2`, `497c530`, `3e8cfc2`）**：
   - 双端共享 `shared/include/rc/log_text.h`（UTF-8/控制符脱敏与 chunk 截断边界对齐）与 `SanitizeHmdLogRunId`；PC 隐私配置快照 `PcSettingsForLog` 剔除了 `trustedDevices` / `serverId` / `pcName` / `cloud*` / token，并打印字段级 `SettingChanges` diff。
   - 2026-11-28 PICO 4 53 分钟实机测试日志 `C:\Users\wzy\Desktop\RinCast-v5-test-20261128\test-run-20261128-112233` 经本机实跑 `python tools/triage.py` 验证通过：`session: 1625.0s, 2164 lines, 12 warn/error, 0 severe, 2 rebuild(s), 0 setting change(s)`（问题集中在 `decoder/fps-wall=11`, `encoder=1`），且 `3e8cfc2` 已给 `triage.py` 增加 `[VR]` / `[Desktop]` 流标签并覆盖交错自测样本。
3. **UI 缺字 `??清晰度` 修复与防线（`567b6ee`）**：
   - `charset.txt` 已含 `外`/`围`/`圍`/`幅`，根因为未重跑 `assetbaker` 更新烘焙资产；`567b6ee` 已重烘焙为 2196 glyphs，并在 `tools/test-i18n-integrity.py` 增加“全非 ASCII 字符必须存在于烘焙 `text.json` glyphs 表”与“非英文词条禁止 `\uFFFD` 和连续 `??`”两道永久门禁（本机实跑 PASS，361 PC `en` keys / 345 Headset `kEn` keys / 878 非 ASCII 字符 100% 覆盖）。
4. **Task 4.1 刷新率阶梯扩展（`f86c5a4`）**：
   - `shared/include/rc/fps_ladder.h` 增至 `{24, 30, 40, 45, 48, 54, 60, 72, 80, 90, 96, 120, 144}`，并将 S1b 2% 顶格吸附从仅针对末档 `kLadderLast` 泛化为所有阶梯档位（修复插入 `144` 后导致 `117-119 -> 120` 吸附失效的隐蔽回归）。
   - 同时确认 `shared/include/rc/auto_tune.h:54` 中的 `decodeBudgetMs` 注记为 `0.8 * 1000 / maxFpsAtMaxRes`（按头显上报探测动态计算，并非硬编码 72 Hz；11/28 真机日志中 `17.8 ms` 即 `0.8 × 1000 / 45`）。
5. **Task 6.5 Linux 构建隔离**：
   - `headset/linux/CMakeLists.txt` 显式只列出 `app.cpp` 等核心单元与 `shared/`、`platform/linux/`、`media/video_decoder_v4l2.cpp`，不包含 Android 专用的 `app/file_log.cpp`，因此 `<android/log.h>` 不会破坏 Linux 端编译。

---

### 1.2 审查发现的“文档与实现不符 / 此前未暴露的缺陷”

#### 矛盾 A：`kBlitExtGsrFs` 原先实为 5-tap Unsharp，并非文档所称的 12-tap SGSR1 Lanczos2
- **现象**：此前 3-step 补丁说明称在未开启插帧（`!m_settings.frameGeneration`）时，用单 Pass `kBlitExtGsrFs`（`BlitExternalUpscaled`）在 `samplerExternalOES` 上直接完成反扭曲与 **12-tap Lanczos2 GSR 超分**。
- **源码真相**：审查修订前 `headset/app/src/main/cpp/gfx/scene.cpp:277-327` 的 `kBlitExtGsrFs` 仅采样中心及上下左右 **5 个点**（`float avg = (n+s+w+e)*0.25; float detail = (c-avg)*1.15;`），本质是个简化版 5-tap 十字 Unsharp Mask，算法效果远弱于 `kGsrFs` 的 12-tap 方向自适应 Lanczos2；且它没有 `uSharpen` 输入（注：当 `m_vrUpscaled` 为真时 `app.cpp:2806` 本就会强制 `effectiveSharpen = 0.0f` 转由 SGSR1 接管，因此用户关闭插帧开超分时既没有 CAS 也没有真正的 SGSR1）。
- **并发隐藏缺陷**：
  1. 原 `kBlitExtGsrFs` 在 `uFoveated == 0` 时直接 `clampLo = uCrop.xy + vec2(eye*0.5, 0) * uCrop.zw`，连 `col = texture(uTex, sampleUv)` 都没有钳位到每眼安全边界，且完全缺少 `kExternalMovedFs` 已证明必需的 **`1.5 * halfTexel` 内眼缝保护**（在单边对齐裁剪如 `2828 / 2880` 时，右眼第一列像素会出现左眼 25% 串色）。
  2. 原步长写成 `vec2 stepUv = uInvTexSize * uCrop.zw;`，与 `uInvTexSize` 本身已是全缓冲坐标倒数的事实不匹配。
  3. `tools/test-shader-coordinate-pixels.py` **完全未覆盖 `kBlitExtGsrFs`，也未覆盖 `kGsrFs` 在 `uFoveated != 0` 分支下的正确性**。

#### 矛盾 B：动态注视点 Squeeze × `encodeScale` × SteamVR 超采坐标比例局部失配
- **源码真相**：
  - `pc/streamer/src/stream/stream_config.h:138` 当前虽然限制 `if (effectiveFoveate && cfg.encodeScale >= 1.0f)`（开启缩放时关闭几何挤压），但在 SteamVR 实际渲染分辨率 `srcWidth / 2` 与头显面板标称 `m_config.eyeWidth` 不一致时（例如 SteamVR 超采样、或后续解除 `encodeScale < 1.0f` 禁用限制时）：
  - `Foveator::Init/Squeeze`（`pc/streamer/src/stream/foveator.cpp:148-149`）是按 **`encEyeW / (srcWidth / 2)`** 计算压缩密度的；
  - 审查前 `VrStream::PlaceFovea`（`vr_stream.cpp:106-117`）仍读取固定 `m_config.eyeWidth` 与 `m_config.foveatedEyeWidth` 来算 `uvToEncPx` 做 32px CTU 对齐，而 `VrStream::RunEncoder`（`vr_stream.cpp:1138-1143`）则用缩放后编码宽度 `job.width / 2` 去除以**未缩放的 `m_config.eyeWidth`**。两者分母不一致，一旦开启缩放或渲染分辨率变化，动态 QP Map 与 CTU 网格全部算偏（严重时 `densityX` 跌成负值并被 clamp 成 `1e-3f`，导致整帧被当成清晰中心）。
  - 另外，`stream_config.h:111-114` 仍残留过时注释称“QP map 与几何压缩互斥，不能共享一帧”；`settings.h:118` 与 `client_session.h:51` 注释仍写 `[0.10, 0.80]`（实际下限已收紧为 `0.20`）。

#### 矛盾 C：为什么 PICO 4 真机实测“开注视点中心反而比关掉糊”？
结合 `DEVICE_TEST_REPORT_20261128.md`（PICO 4，`vrScale = 1.10`，`2368x2368/眼`，无眼动）与实际管线，根因并非单一原因，而是以下 **四重效应叠加**：
1. **总编码像素被整体压低**：关注视点时送入 NVENC 的是 `2368×2368/眼`；开注视点（固定中心）后 `foveatedEyeWidth = 1296`（小参数）或 `1744`（大参数 `0.65/0.50`），总像素砍了 27%–45%。
2. **双线性非对齐二次重采样软化（MTF 损失）**：`foveator.cpp` 按浮点比值 `a` 在 PC D3D11 端用双线性过滤把 `2368` 挤成 `1744`，经过 NVENC 压缩后，头显 OpenGL 端 `kFoveateFs` 再做一次浮点反拉伸采样——中心 `1:1` 区实际并未落在源/目标的整数像素网格上，经历两次亚像素双线性插值导致纹理锐度显著发软。
3. **此前 `kBlitExtGsrFs` 退化**：在 `vrScale = 1.10 > 1.0` 时 `m_vrUpscaled` 为 `true`（`app.cpp:1536`），无插帧测试期间走的是原 5-tap 简化着色器而非真 12-tap Lanczos2，且 `foveaSize = 0.20` 时仅覆盖视野正中央约 20% 方框，无眼动用户余光与扫视极易落出清晰区。
4. **PICO 4 解码墙（~19.1 ms / 45 fps 封顶）触发半帧率/运动重投影**：`1744×1744` 10-bit HEVC 依然超出 PICO 4 解码墙，72 Hz 请求下实际掉至 29–37 fps 并频发迟到帧，运动插帧/异步重投影进一步加剧视觉柔和感。

#### 矛盾 D：Task 4.3“档位热更新”实际完成度偏差
- `POST_DEVICE_TEST_ACTION_PLAN_20261129.md` 把 Task 4.3（“通过 `NvEncReconfigureEncoder` 无重启切换 `minQp` / `vbvFramesPercent`”）列为待办，但检查源码可见：**`VrStream::ApplyProfileRung()`（`vr_stream.h:75`）+ `VrStream::RunEncoder()`（`vr_stream.cpp:1109-1118`）+ `NvencEncoder::SetProfile()`（`nvenc_encoder.cpp:460-496`）已经完整实装了 NVENC 原地重配置热切换 `minQp` 与 `VBV`！**
- 当前真正的未完成部分在于：
  1. AMD (`amf_encoder.cpp`) 与 Intel/回退 (`mf_encoder.cpp`) 均未覆写 `SetProfile()`（默认返回 `false`）；
  2. `app.cpp:447-460` 与 `client_session.cpp:697-707` 中，修改 `vrBitrateMbps` / `adaptiveBitrate` / `vrSlicedEncoding` 等其实也可走原地重配置的参数目前仍触发全流重建（而修改 `foveaSize` / `foveaPeriphery` / `encodeScalePct` 因改变编码纹理维度，确实必须重建转换器与解码器）。

---

## 二、本轮已修复并验证通过的 6 项改动清单

本轮在 `feat/foveation-and-scheduler-v2` 工作区共修改 **16 个文件**，修复全部此前审查发现的可直接落地缺陷，并把校验写进自动化门禁：

### 2.1 [P1] 升级 `kBlitExtGsrFs` 为真 12-tap Lanczos2 SGSR1 + 跨眼隔离 + 宿主 GPU 像素证明
- **修改文件**：
  - `headset/app/src/main/cpp/gfx/scene.cpp`（`:279-423`, `:661-662`）
  - `tools/test-shader-coordinate-pixels.py`（`:96-112`, `:419-426`, `:580-704`, `:848-984`）
- **核心改动**：
  1. 提取共享 `kSgsrMathFs`（`fastLanczos2`、`weightY`），消除 `kGsrFs` 与 `kBlitExtGsrFs` 重复内核；
  2. 将 `kBlitExtGsrFs` 升级为 **与 `kGsrFs` 数学等价的 12-tap SGSR1 Lanczos2**：在 `samplerExternalOES` 上不依赖移动端兼容性受限的 `textureGather`，改以高精度 `highp` 整数缓冲坐标 `(vec2(float(clamp(ix, iMin, iMax)), float(clamp(iy, jMin, jMax))) + 0.5) * uInvTexSize` 采样 12 个邻域，**仅在 `foveaWeight > 0.001` 且通过 `edgeVote > 8/255` 时触发全 12-tap（外围全跳过）**；
  3. 对主双线性采样 `col = texture(uTex, sampleUv)` 和 12-tap 边界同时加入与 `kExternalMovedFs` 同标准的 **`1.5 * halfTexel` 内眼缝隔离** + 单眼物理缓冲索引范围 `[iMin, iMax]` / `[jMin, jMax]` 钳位，在 `uFoveated != 0` 时进一步收紧至映射后的清晰方框 `[fLo, fHi]` 内；
  4. **顺带发现并修复了 `test-shader-coordinate-pixels.py` 中 `sample_bilinear()` 的一个潜伏缺陷**：当超采渲染使 `u < 0.5 / W`（`x < 0`）时，老实现先 `clamp(x0, 0, W-1)` 再算 `x1 = x0 + 1`，与 OpenGL `GL_CLAMP_TO_EDGE` 先 `+1` 再 clamp 的语义冲突；已修复为先用原始 `raw_x0 + 1` 再 clamp；
  5. 为 `test-shader-coordinate-pixels.py` 新增 **6 项 GPU WGL 像素证明用例**：`blitextgsr-w16-solid`、`blitextgsr-w16-gradient`、`blitextgsr-w52-solid`、`blitextgsr-one-sided-pad`（验证 `2828/2880` 单侧填充零串眼）、`blitextgsr-foveated`、`gsr-foveated`（验证 `kGsrFs` `uFoveated != 0` 与 `1 - vUv.y` 对齐）。
- **设计说明**：当 `m_vrUpscaled` 开启时，`app.cpp:2806` 刻意把 `effectiveSharpen` 强制设 `0.0f`（禁止 CAS 与 SGSR1 叠加双锐化），故 `kBlitExtGsrFs` 与 `kGsrFs` 均保持内置 `edgeSharpness = 2.0`，不接入 `uSharpen`，确保开启与关闭插帧的两条 SGSR1 路径观感与行为 100% 一致。

### 2.2 [P1] 修复 `VrStream` 中 `PlaceFovea` 与 `SetDynamicFoveation` 的缩放/渲染尺度一致性
- **修改文件**：
  - `pc/streamer/src/stream/vr_stream.h`（`:196-197`）
  - `pc/streamer/src/stream/vr_stream.cpp`（`:89-121`, `:900`, `:1138-1149`）
  - `pc/streamer/src/stream/stream_config.h`（`:111-113` 过时注释修正）
  - `pc/streamer/src/settings.h`（`:118` 注释 `[0.10, 0.80]` -> `[0.20, 0.80]`）
  - `pc/streamer/src/session/client_session.h`（`:51` 同上）
- **核心改动**：
  - `VrStream::PlaceFovea` 新增传入实帧尺寸 `(srcWidth / 2, srcHeight, encWidth / 2, encHeight)`，与 `Foveator::Squeeze` 使用同一对实际输入/输出单眼尺寸计算 `densityX/Y` 与 `uvToEncPx`；
  - `VrStream::RunEncoder` 中调用 `encoder->SetDynamicFoveation` 时将参考眼尺寸由固定 `m_config.eyeWidth/Height` 改为 `job.srcWidth > 0 ? job.srcWidth / 2 : m_config.eyeWidth` 与 `job.srcHeight`，与 `job.width/2, job.height` 和 `Foveator` 严格同源。

### 2.3 [P1] 修复 `OscEyeReceiver` 向量格式（`LeftRightVec` / `CenterVec` / `CenterVecFull`）丢弃偏移与增益校准的问题
- **修改文件**：
  - `pc/streamer/src/vr/osc_eye_receiver.cpp`（`:25`, `:118-142`, `:291-305`）
  - `tools/streamer-tests/main.cpp`（`:2102-2120`）
- **核心改动**：
  - 新增 `CalibrateGazeVec(...)`：当 `offsetX == 0 && offsetY == 0 && gainX == 1 && gainY == 1` 时零开销直通原 `NormalizeGazeVec`；否则转入球面角空间应用 `(angle + offset) * gain`（单位度，与 `TangentAnglesToVec` / `PitchYawToVec` 一致，`+offsetX` 向右 `+x`，`+offsetY` 向上 `+y`）及 `invertX/Y` 后重构单位向量；
  - `/tracking/eye/LeftRightVec`、`/tracking/eye/CenterVec`、`/tracking/eye/CenterVecFull` 统一接入 `CalibrateGazeVec`；
  - `tools/streamer-tests/main.cpp` 新增 `CenterVec` 与 `LeftRightVec` 带 `offset`/`gain`/`invertX` 回归断言。

### 2.4 [P1] 统一 PC WebUI 与头显 UI 的 VR 码率下限（`20` → `10` Mbps）并入边界守卫
- **修改文件**：
  - `pc/streamer/ui/app.js`（`:805-810`）
  - `headset/app/src/main/cpp/app/screens.cpp`（`:692-695`）
  - `tools/test-bounds-sync.py`（`:74-82`）
- **核心改动**：
  - `app.js` 在头显控制码率时不再硬编码 `((session.headsetBitrateMbps - 20) / 480) * 100%`，改为读取 DOM 滑动条自身的 `min` / `max`（与 `index.html` 的 `10..500` 联动）；
  - `screens.cpp` 头显码率滑块改用 `rc::bounds::kVrBitrateMin`（`10`）和 `rc::bounds::kVrBitrateMax`（`500`），步进改为 `10` Mbps；
  - `tools/test-bounds-sync.py` 补充对 `screens.cpp` `rc::bounds::kVrBitrateMin/Max` 引用与 `app.js` 禁写死 `- 20` 的永久静态检查。

### 2.5 [P2] 修复 `recordLogs` 启动预轮转与中途关闭时的句柄滞留边界
- **修改文件**：
  - `pc/streamer/src/settings.h`（`:208`）& `pc/streamer/src/settings.cpp`（`:246-269`）
  - `pc/streamer/src/app.cpp`（`:33-49`, `:79`, `:106-123`, `:517-519`）
  - `pc/streamer/src/session/client_session.h`（`:131`, `:173`）& `pc/streamer/src/session/client_session.cpp`（`:245`, `:829-855`, `:1157`）
  - `tools/test-setting-sync.py`（`:69`, `:124`, `:174-176`）& `tools/streamer-tests/main.cpp`（`:360-374`）
- **核心改动**：
  1. `SettingsStore::Load(bool emitLog = true)` 支持静默加载：`App::Init()` 先静默加载设置读取 `recordLogs`，**仅当 `recordLogs == true` 时才建目录、清理旧 `hmd-*.log`、轮转 `streamer.log -> streamer.previous.log` 并打开文件**；若启动时 `recordLogs == false`，零磁盘触碰，不再把上一份有价值的历史日志轮转覆盖掉；
  2. `FileLogSink` 在 `recordLogs` 从关闭切回开启时支持按追加模式延迟打开 `streamer.log`；在 UI 关闭 `recordLogs` 时主动 flush 并关闭 `g_logFile`；
  3. `ClientSession` 新增互斥锁保护的 `CloseHmdLogs()`，在会话关闭、UI 切换关闭 `recordLogs`（`OnSettingsChanged`）以及 `HandleHmdLog` 检测到关闭状态时均会主动刷新并关闭已打开的 `m_hmdLogs` 文件句柄；
  4. 同步补齐 `tools/test-setting-sync.py` 桩与 `CloseHmdLogs()` / `Load(false)` 断言。

---

## 三、本轮修改后的最新验证结果（如实记录，无遗漏）

在全部 16 个文件修改落地后，依次执行：
1. `cmake --build build/pc --config Release --parallel`（完整编译全套 PC 目标含 `RinCast Streamer.exe`、`driver_rincast.dll`、`assetbaker.exe` 及全部测试二进制）：**0 error，全部生成成功**。
2. `python tools/run-offline-gates.py --full --out build/gate-out/full-audit-report.json`：**`23 passed, 0 failed, 0 skipped (--full)`**。

详细分项实测记录如下：

| 门禁项 | 结果 | 关键实测输出与条件备注 |
|---|---|---|
| `build-pc-tests` | PASS (3.0s) | MSVC `/utf-8` Release 编译通过 |
| `py:test-bounds-sync` | PASS (0.1s) | `bounds <-> index.html sliders in sync`（含新增 `screens.cpp` / `app.js` 校验） |
| `py:test-setting-sync` | PASS (6.0s) | 含新增 `recordLogs=false` 触发 `CloseHmdLogs()` 校验 |
| `py:test-pc-video-settings` / `decoder` / `generation` / `thumbstick` | PASS | 全部契约断言通过 |
| `py:test-i18n-integrity` | PASS (0.1s) | `361` PC `en` / `345` HMD `kEn` / `878` 非 ASCII / `2196` glyphs 100% |
| `py:test-shader-coordinate-pixels` | PASS (1.0s) | RTX 4060 OpenGL 4.6 context：**15/15 PASS**，含 `blitextgsr-*` 与 `gsr-foveated`（`isolation=0`，最高误差 `0.003097` < 阈值 `0.015`） |
| `py:triage` | PASS (0.1s) | 自测全过（交错 `[VR]`/`[Desktop]` 样例已覆盖） |
| `node:check:app.js` / `i18n.js` / `setting-intents` | PASS | 语法与前端状态机全过 |
| `env:preflight` | PASS (8.3s) | 仅环境提示，0 fail |
| `exe:rincast-streamer-tests` | PASS (3.8s) | `ALL STREAMER TESTS PASSED`（含新增 OSC Vec 校准与 `Load(false)` 静默测试） |
| `exe:rincast-core-tests` | PASS (11.8s) | **`ALL TESTS PASSED (2 skipped)`**：需透明说明内部 2 项条件跳过——① `link-local multicast discovery skipped`（未设 `RINCAST_TEST_MULTICAST=1`）；② 因宿主机当时有用户已启动的 `RinCast Streamer.exe` 进程，`TestPacingFrameBudget` 与 `TestPacingBurstShaping` 按时序敏感规则自动 `SKIP`（需 `RINCAST_TEST_TIMING_SENSITIVE=1` 强制） |
| `exe:rincast-headset-tests` / `json-field` / `hello-trust` / `portmap` | PASS | 全部 PASS |
| `node:setting-browser` | PASS (92.8s) | 26 控件 260 次真实 DOM 点击与 21 组多语种布局 PASS（`video: "NOT_TESTED"` 为无推流测试夹具预期） |
| `android:assembleStandardDebug` | PASS (9.1s) | JDK 17 Gradle 构建 `headset/app/build/outputs/apk/standard/debug/app-standard-debug.apk` 成功 |
| `apk:integrity` | PASS (0.1s) | `APK integrity ok (app-standard-debug.apk, version 2.0.0)` |

### 明确未覆盖项（下一步必须注意）
1. **Go 服务端测试未在本机跑**：本机无 `go` 环境，Go 侧必须在装有 Go SDK 的环境补跑 `cd server && go test ./...`。
2. **`quest1` Flavor 与安装包未在本轮更新**：本轮仅由 `--full` 编通 `standard` Debug APK 与 `build/pc/bin/Release/RinCast Streamer.exe`；`dist/RinCast-2.0.0-Setup.exe` 仍是 `2026-11-28 21:01` 旧版，`quest1` APK 仍是 `2026-11-28 07:42` 旧版。
3. **尚未在真实头显安装本轮改动版 APK 测试**：需用户连上 PICO 4 后安装测试（尤其是新版 `kBlitExtGsrFs` 真 12-tap SGSR1 + `??清晰度` 修复 + `10 Mbps` 下限 + 外部 OSC Vec 校准）。

---

## 四、给下一个 AI 的深度架构审查与后续任务（4.2–4.5 / 5 / 6）避坑指南

> 下述所有推演均基于已审阅的精确代码边界，请按此推进，**严禁破坏冻结契约**：`kProtocolVersion == 3`、`VrFrameMetadata`、`queue_guard.h`、`ClassifyBottleneck` 语义维持冻结。

### 4.1 【最关键】Task 4.2（注视点缓冲尺寸与中心密度保护）隐藏的协议校验坑

1. **头显端硬校验门槛（`headset/app/src/main/cpp/app/app.cpp:1469-1478`）**：
   - 头显端解析 PC 下发的 `vrStream["foveation"]` 时有硬校验：
     ```cpp
     if (fw > 0 && fh > 0 && fw <= eyeW && fh <= eyeH && std::isfinite(size) &&
         size > 0.05f && size < 0.99f &&
         float(fw) >= float(eyeW) * size && float(fh) >= float(eyeH) * size)
     ```
   - 注意这两个不等式：`size * eyeW <= codedEyeW <= eyeW`！
   - 推论：假设 PICO 4 45 fps 解码安全吞吐像素预算（单眼）推导出 `budgetEyeW ≈ 1600`，而 `eyeW = 2160`、`vrScale = 1.1` → `eyeW = 2368`：
     - **如果把 `foveaSize` 设为 `0.75`**，`eyeW * 0.75 = 1776 > budgetEyeW (1600)`！此时若硬要把总缓冲卡在 `1600`，就会触发 `fw < eyeW * size` 被头显**整块拒绝注视点模式**（或造成清晰区反向降采样）。
     - **正确解耦方案**：固定单眼总编码尺寸下限不小于 `ceil_16(budgetEyePx)`（优先取 `min(eyeW, max(ceil_16(budgetEyeW), ceil_16(eyeW * foveaSize)))` 还是**自动收缩有效外围密度或上限截断 `foveaSize`**），两者必须写清契约：
       - 若预算不足以在 `1:1` 密度下容纳用户选择的 `foveaSize`，**要么自动降采样外围（把 `foveaPeriphery` 最低压到 `kFoveaPeripheryMin = 0.25`）并反解最大可容纳 `foveaSize`（不低于 `kFoveaSizeMin = 0.20`），要么在解码像素预算无法满足 `F * eyeW` 时允许超预算并提示解码墙**——**绝不能让 `(fw / eyeW - F) / (1 - F) <= 0`**！
   - **整数像素网格对齐（Eliminate Double-Bilinear Softness）**：
     - `rc::FoveaSquare`（`shared/include/rc/fovea_placement.h`）输出浮点 `start[0..1]`。当前 `vr_stream.cpp` 对眼动做了 32px CTU 滞回，但**即使在固定注视点模式 (`!eyesTracked`) 下**，`start = (1 - F) / 2` 对奇偶数尺寸经常在 `srcEyeW` 上产生非整数起始像素偏移（如 `0.275 * 2368 = 651.2 px`），以及 `encEyeW` 非 `1/periphery` 整数倍导致 `Foveator`（PC D3D11）与 `Foveate()`（头显 GLES）两端都在**逐像素亚像素插值**！
     - 建议：在 `foveator.cpp` / `kFoveateFs` / `PlaceFovea` 同步按源像素网格量化 `a` 使 `round(a * srcEyeW)` 为整数像素（或与解码 16/32 块兼容），同时保证 `a * srcEyeW * density` 在挤出像素坐标落点精确落在整数（或可逆比例）边界，实测验证清晰度回归测试（如用高对比锐利网格在 `rincast-streamer-tests` D3D11 + `test-shader-coordinate-pixels.py` GL 端到端往返验证中心区 **MSE ≈ 0 / 无模糊衰减**）。
   - **`encodeScale < 1.0` 与注视点互斥开关审视**：
     - `stream_config.h:138` 写死 `cfg.encodeScale >= 1.0f` 时才能开注视点。如果 Task 4.2 的目标本身是“总编码尺寸固定在解码预算下、内部重分配密度”，那么 `l7Autoscale`（降 `encodeScalePct` 到 85/67）与几何注视点的职责其实是重叠甚至竞争的：一旦开了注视点且总缓冲已控在解码预算内，不应轻易让 `L7Autoscale` 一脚把注视点踢回普通均匀缩放。建议在 Task 4.2 / 4.4 设计时明确优先级（如注视点开启且生效时，优先压缩 `periphery`/`foveaSize` 或与 `Autoscale` 协同，不要无故闪烁切换）。

### 4.2 针对 PICO 4 解码墙（45 fps / 19.1 ms）的真实瓶颈判断
- Task 4.1 已覆盖到 `144 Hz` 阶梯，但对 PICO 4 这类解码算力墙硬件，**单纯升/扩展 PC 帧率阶梯无法突破 45 fps 解码上限**。
- 实操组合收益排序：
  1. **Task 4.2** 稳定锁住“中心 1:1 锐利 + 压缩外围总像素 ≤ 45fps→72fps 解码吞吐拐点”；
  2. **Task 4.5**（Link Policy 可选自适应降刷开关，默认关）：当 `maxFpsAtMaxRes > 0` 且实测 `decodeMs` 持续超预算时，从 `m_caps.refreshRates` 里挑稳定可达的刷新率档位平滑重建，消除 `72 vs 45` 帧距抖动；
  3. **Task 6.2（8-bit vs 10-bit 评估）**：部分移动 SoC（XR2 Gen 1 等）10-bit HEVC 解码时延显着高于 8-bit，在诊断日志和 UI 提示层区分展示会比盲目调高码率更有效。

### 4.3 Task 4.3（热更新边界收口）与 Task 4.4（L7 回升）
- **Task 4.3**：NVENC `SetProfile()` 热切换已在 `vr_stream.cpp:1109-1118` 工作；后续重点是：
  1. 评估 **AMD `amf_encoder.cpp`** 与 **Intel/MF `mf_encoder.cpp`** 是否具备对应动态 QP/VBV 属性 API（`AMF_VIDEO_ENCODER_HEVC_MIN_QP_I/P`、`VBV_BUFFER_SIZE` 等），不能热重配的保持 `return false` 安全回退，防止多显卡用户切档无响应或黑屏；
  2. 明确 `app.cpp:447-460` 触发流重建名单：仅改变编码内部参数且不动宽高/格式/分片的项可探索走 `VideoSender`/`SetBitrate` 原地生效；凡改动 `encWidth`/`encHeight`/`tenBit`/`codec`/`sliceCount` 的必须继续全流重建，**切忌用 `nvEncReconfigureEncoder` 硬改已注册纹理的宽高**（违反 `vr_stream.cpp:1060-1066` 的纹理指针生命周期与头显端解码器契约）。
- **Task 4.4（L7Autoscale 自动回升）**：必须保证仅在 `decodeMs < 0.65 * decodeBudgetMs`、`droppedFps == 0`、`!frameGeneration` 压力下持续稳定 **60–90s** 才允许上爬 1 档，单会话封顶自动回升 **2 次** 防正反馈震荡，且始终保留手动 Reset。

### 4.4 Task 5（多厂商眼动 + Project Cymple）与 Task 6（通用性 + 工程卫生）
- **头显端眼动现状核查**：
  - `QuestHeadset`（`quest_headset.cpp` / `quest_face.cpp`）：走 `XR_FB_EYE_TRACKING_SOCIAL` 双目独立。
  - `PicoHeadset`（`pico_headset.cpp`）、`HtcHeadset`（`htc_headset.cpp`）、`AndroidXrHeadset`（`androidxr_headset.cpp`）：当前均在 `AndroidManifest.xml` 声明了对应权限，运行时共用 `XrInput::LocateGaze()`（`xr_input.cpp:60-76`, `:314-324`）走标准 `XR_EXT_eye_gaze_interaction`。注意：`XR_EXT_eye_gaze_interaction` 在不同厂商系统上权限刚批准后，`xrCreateActionSpace` 在当前已连接 OpenXR 会话上的热重建延迟需特别做重试逻辑与离线 mock 单测（类似 `QuestEyes::m_retryFrames`）。
  - 若扩展厂商双眼扩展（`XR_PICO_eye_tracker` / `XR_HTC_eye_tracker` / `XR_ANDROID_eye_tracking`）以及 PC 端 **Project Cymple UDP 22999**，必须把结构体到 `rc::GazePayload` 的映射抽成纯函数放进 `rincast-headset-tests` / `rincast-streamer-tests` 做向量符号、归一化、NaN/Inf 与闭眼防抖矩阵测试。
- **双构建目录与根仓库清洁建议**：
  - 仓库内并存 `build/`（含停留在 11/28 18:17 的旧文件）和 `build/pc/`（所有现代脚本如 `run-offline-gates.py` 实际使用的最新构建树），请统一以 `build/pc/` 为唯一 PC CMake 目录，避免误用旧 EXE；
  - 仓库根目录堆积了 20 余份日期过程文档及 `dist-old-20261128/`、`glm-output/`、`overnight/`，建议在下一版本发版收口前统一归档至 `docs/archive/` 或移出。

---

## 五、接手工作标准与红线备忘

1. **红线**：
   - **绝对禁止**自动运行 `Setup.exe`、`install.ps1`、`RinCast Streamer.exe` 或向 `%LOCALAPPDATA%\Programs\RinCast` 覆写安装。
   - 未经用户指令不得执行 `adb install`、不得向 `new_origin` 以外远端推代码，也不得擅自 `push` `main` / tag。
2. **门禁与构建命令**：
   - 修改 PC 运行源码时，务必跑：
     1) `cmake --build build/pc --config Release --parallel`（确保真实 `RinCast Streamer.exe` 等非测试 target 也过编译，而不止测 test exe）；
     2) `python tools/run-offline-gates.py --full`（确保含 `test-setting-sync`、`test-bounds-sync`、`test-shader-coordinate-pixels`、`test-setting-browser` 与 Android `assembleStandardDebug` 全部 23 项 `0 failed, 0 skipped`）。
   - 修改头显任何 `.glsl` 着色器：同步跑并扩展 `tools/test-shader-coordinate-pixels.py`；修改 `strings.cpp` 或 `charset.txt`：必须重跑 `assetbaker` 且 `test-i18n-integrity.py` 必过。
3. **本轮未提交工作区修改建议拆分提交（在 `feat/foveation-and-scheduler-v2` 上）**：
   - Commit A（Headset GSR1 Shader + 像素证明）：`scene.cpp` + `test-shader-coordinate-pixels.py`
   - Commit B（PC 注视点缩放一致性 + OSC Vec 校准 + UI 下限对齐）：`vr_stream.h/.cpp` + `osc_eye_receiver.cpp` + `stream_config.h` + `settings.h` + `client_session.h` + `app.js` + `screens.cpp` + `test-bounds-sync.py` + `tools/streamer-tests/main.cpp`
   - Commit C（`recordLogs` 生命周期闭环 + 测试）：`app.cpp` + `settings.h/.cpp` + `client_session.h/.cpp` + `test-setting-sync.py` + `tools/streamer-tests/main.cpp`
   - Commit D（交接审计文档）：`RINCAST_FULL_AUDIT_FIXES_AND_HANDOFF_20261129.md`
