# PICO Neo 2 / Neo 2 Eye — 真机参数标定与验收清单（2026-12-01）

仓库：`D:\RinCast-auto-20261201`。本文配合 `PICO_NEO2_PHASE1_RESEARCH_20261201.md` 使用。
没有 Neo 2 真机时，架构与离线可验证逻辑已全部落地；本文列出**只有真机才能定**的参数、
代码接入步骤和验收清单。真机到位后照此执行，不需要再改架构。

---

## 0. 当前已完成（离线，已验证）

| 项 | 状态 |
|---|---|
| `IXrBackend` 会话/帧接口（`xr/ixr_backend.h`） | ✅ 已定义；`XrContext` 已实现，standard 编译通过、调用点零改动 |
| `XrContext : IXrBackend` + `override` | ✅ 已加，签名编译期校验通过，行为零变化 |
| 坐标换算纯函数（`xr/pico_legacy_pose.h`） | ✅ 已实现，PC 单测覆盖（手性翻转/手柄镜像/握持偏移/角速度/投影） |
| `PicoLegacyBackend` 骨架（`xr/pico_legacy_backend.*`） | ✅ 已实现接口 + dlsym 加载已核验符号，仅 neo2 flavor 编译 |
| API 27 兼容层 / neo2 flavor / manifest / SDK 哈希校验 | ✅ Phase 2 已完成，三 flavor 编译通过，门禁 24/24 |
| 全量门禁 | ✅ 24/24 PASS（用 `C:\Users\wzy\AppData\Local\Programs\Python\Python311\python.exe`） |

## 1. 真机才能定的参数（集中在 `xr/pico_legacy_pose.h` 的 `ControllerCalibration`）

这些值来自参考实现 `alvr-pico-legacy`（已在真机调好），是当前基线；**真机上只需确认/微调**，
改一处即可，换算逻辑与单测不用动。

| 参数 | 基线值 | 作用 | 真机现象 → 调整方向 |
|---|---|---|---|
| `yawOutDeg` | 35° | 手柄向外偏航（左+右-） | SteamVR 里手柄指向偏内/偏外 → 增大/减小 |
| `rotXDeg` | 10° | 手柄局部 X 旋转 | 手柄握姿上仰/下俯 → 调整 |
| `rotYDeg` | -34° | 手柄局部 Y 旋转（右镜像） | 左右手握姿不一致 → 分别检查符号 |
| `rotZDeg` | 0° | 手柄局部 Z 旋转 | 手柄翻滚 → 调整 |
| `gripSideMm` | 0 mm | 握持点横向偏移 | 手柄模型左右错位 → 调整 |
| `gripUpMm` | 12.5 mm | 握持点向上偏移 | 手柄模型上下错位 |
| `gripBackMm` | 40 mm | 握持点向后（手腕方向） | 手柄模型前后错位 / 深度漂移 |
| `rotSwing` | 1.0 | 握持偏移是否随手柄旋转 | 快速转动时握持点甩出 → 降低 |
| `predict` | 0.4 | 速度预测强度（0..1） | 急停/甩动过冲 → 降低；拖影 → 提高 |

显示基线：单眼 2048×2160、75 Hz（部分早期固件 72 Hz，见 `RefreshRates()`）。
FOV 每眼 90° 是占位值，真机上读 `Pvr_GetFOV` / `fEyeTextureFov0/1` 后替换。

## 2. 真机阶段要补的代码（都在 `pico_legacy_backend.cpp`，已标 `TODO(DEVICE)`）

1. **CV 手柄服务绑定**（Java 侧 `MainActivity`）：`ControllerClient.bindControllerService()`，
   两只手柄**连续连接 1.5s** 后再 `startControllerThread(1,1)`（否则冷启动左右手互换）。
   `onResume` 绑定 / `onPause` 解绑，JNI 把 7 值姿态 + 按键索引喂给 C++。
   按键索引见调研文档 §3。姿态接 `ConvertControllerOrientation/Position`，
   角速度接 `ConvertAngularVelocity`，然后填入 `HandInput` 交给 `XrInput`。
2. **眼缓冲 GL FBO**（`CreateSwapchain`）：真实分配纹理/FBO 并接 `Pvr_SetCurrentRenderTexture`。
3. **单层合成回退**（`EndFrame`）：旧 PVR 没有 Quad/Cylinder 合成层，需把 Sky / 桌面屏 /
   UI 面板渲染进双目主 FBO 再提交 ATW——这是 Phase 4 的主要工作量。
4. **ATW 网格 / 畸变**：`GetRenderEventFunc` 起 warp 线程时构建；读 SDK 的 FOV 与畸变参数。
   运行时改 FOV 需重启 warp（`Pvr_SetProjectionFov` + `fEyeTextureFov0/1` 对齐）。
5. **眼动（Neo 2 Eye）**：`LocateGaze` 里调 `Pvr_GetEyeTrackingData`（35 个 out 指针），
   回传合并注视向量给 `GazePayload`，复用 PC 端动态注视点编码。
6. **App 主循环切换**：把 `App::Frame`/`RenderEyes`/`BuildLayers` 里 129 处 `m_xr.` 调用
   改走 `IXrBackend&`（`App` 成员从 `XrContext m_xr` 改为 `std::unique_ptr<IXrBackend>`，
   neo2 构造 `PicoLegacyBackend`）。**必须真机做**：离线只能验编译，验不了运行时；
   切换时逐 flavor 跑门禁确认 standard/quest1 零回归。

## 3. 真机验收清单

- [ ] `adb install -r` 成功，冷启动不闪退；`initSensor` 后头部姿态非单位阵。
- [ ] 75 Hz 头部 6DoF 流畅，无双目错位/畸变；floor origin 下头不在地板里。
- [ ] 手柄按键、摇杆、震动正常；SteamVR 中握姿对齐（用 §1 表微调）。
- [ ] 左/右手不互换（验证 1.5s 连接延迟逻辑）。
- [ ] H.264/HEVC 硬解清晰，无 `AImageReader` 报错；AAudio 与麦克风正常。
- [ ] Neo 2 Eye：`Pvr_GetTrackingMode()` 的 EYE 位置位，注视向量回传有效。
- [ ] 切换 App 到 `IXrBackend` 后，standard/quest1 全量门禁仍 24/24、三 flavor 编译通过。

## 4. 已知风险

- SDK 二进制为 **armeabi-v7a 专有库**，许可不在 MIT 内（用户已确认允许使用参考工程二进制）。
- Neo 2 手柄参考实现标注 3DoF+arm model，但 Java 侧申请 6DoF；**实际以真机为准**。
- `PvrChangeRenderPoseFn` 的 pose 块按值传 88 字节，当前 typedef 用 `void*` 占位；
  真机实现时须按 `PvrPoseBlk{float v[22]}` 修正 ABI（armeabi-v7a softfp）。
