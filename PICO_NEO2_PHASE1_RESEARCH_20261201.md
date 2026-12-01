# RinCast PICO Neo 2 / Neo 2 Eye — Phase 0/1 调研记录（2026-12-01）

仓库：`D:\RinCast-auto-20261201`，基线 `ceab314`。参考实现克隆在
`D:\RinCast-auto-20261201\deps\pico-legacy-research\alvr-pico-legacy`（提交 47d37c2，2026-07-03）。

## 结论先行

| 项 | 结果 |
|---|---|
| 旧版 PICO SDK 来源 | `Juspertinry/alvr-pico-legacy`，MIT 代码 + 自带 PICO 专有二进制 |
| 真机 | **无 Neo 2**。当前 ADB 设备 `PA8110MGGB070328G` = PICO 4（A8110, Android 10/API 29） |
| SDK 位数 | **仅 armeabi-v7a（ELF32 ARM）**，非交接文档假设的 arm64 |
| 参考架构 | 完整 ALVR 客户端（Rust `libalvr_client_core.so` + C++ render_thread），非可插拔后端 |
| 许可边界 | `libPvr_UnitySDK.so`、`libtracking_module.so`、`pvr_classes.jar` 是 PICO 专有库，不在 MIT 内；用户已允许使用参考工程二进制 |
| 后端实现 | 用户已授权无真机推进离线部分：Phase 3/4 离线部分**已完成**（见本文 §6）；真机相关路径标为 TODO(DEVICE)，详见 `D:\RinCast-auto-20261201\PICO_NEO2_CALIBRATION_20261201.md` |

## 1. 旧版 SDK 二进制（已用 llvm-nm 核验符号真实存在）

`app/src/main/jniLibs/armeabi-v7a/`：

| 文件 | 大小 | 用途 |
|---|---|---|
| `libPvr_UnitySDK.so` | 1,249,080 | PVR 追踪 + DIATW 合成 + 眼动 + 手柄数据 |
| `libtracking_module.so` | 169,560 | PICO 追踪服务 JNI 桥 |
| `libalvr_client_core.so` | 5,482,736 | ALVR Rust 客户端（RinCast 不需要） |
| `libnative.so` | 153,384 | PICO 辅助库 |

`app/libs/pvr_classes.jar`：`com.picovr.picovrlib.cvcontrollerclient.ControllerClient`、
`com.psmart.vrlib.VrActivity` 等 CV 手柄服务绑定类。

已核验的关键导出（`Pvr_UnitySDK.h` 中 RE'd 的 ABI 与 .so 一致）：
`Pvr_Init`, `InitSensor`, `Pvr_GetMainSensorState`, `Pvr_GetControllerTrackingData`,
`Pvr_GetPointerPose`, `Pvr_GetEyeTrackingData`, `Pvr_SetTrackingMode`,
`Pvr_SetTrackingOriginType`, `Pvr_BoundaryGetDimensions`, `Pvr_SetProjectionFov`,
`Pvr_GetIPD`, `Pvr_SetCurrentRenderTexture`, `PVR_CameraEndFrame`, `PVR_ChangeRenderPose`,
`PVR_TimeWarpEvent`, `Pvr_SetAsyncTimeWarp`, `GetRenderEventFunc`,
`SetCpuLevel`/`SetGpuLevel`（C++ mangled）, `PVR::GetFractionalVsync`, `psmvr_GetFloatConfig`。

## 2. 渲染提交时序（render_thread.cpp:2700-2745）

```
re(EV_InitRenderThread)                    // 启动 SDK WarpThread，捕获窗口 Surface
Pvr_SetAsyncTimeWarp(1)                    // 开启异步重投影
每帧 submitSlot(p):
  glClientWaitSync(gSwapFence[p], ...)     // 等上一帧 GPU 完成，防撕裂
  PVR_CameraEndFrame(0, tex[0][p])         // 登记左眼纹理
  PVR_CameraEndFrame(1, tex[1][p])         // 登记右眼纹理
  for eye in {0,1}:
    归一化四元数（非单位四元数会被 SDK SelectRT 拒绝 -> "frame from past"）
    PvrPoseBlk blk; blk.v[0..3]=xyzw; blk.v[4..6]=position
    PVR_ChangeRenderPose(eye, 0, blk)      // 渲染时刻的 pose 基线
  PVR_TimeWarpEvent(0)                     // Warp 线程按最新预测 pose 重投影 + 呈现
```

关键点：提交**上一帧**（GPU 已完成）而非当前帧，降低 motion-to-photon；FOV 由
`fEyeTextureFov0/1` + `Pvr_SetProjectionFov`，ATW mesh 在 `EV_InitRenderThread` 时构建，
运行时改 FOV 需重启 warp。

**RinCast 影响**：OpenXR 的 Quad/Cylinder 多层合成在旧 PVR SDK 无等价物。必须在
`PicoLegacyBackend::EndFrame` 前把 Sky / 桌面屏 / UI 面板合成进双目主 FBO 再提交。

## 3. 手柄（MainActivity.java + pico_sdk.h）

- 通过 `ControllerClient.bindControllerService()` + `BindControllerCallback` 绑定 CV 服务；
  `setUnityVersion("2.8.6.9")` 后等两只手柄**连续连接 1.5s** 再 `startControllerThread(1,1)`，
  否则冷启动左右手会互换（SDK 缓存连接态导致的手性绑定错误）。
- 姿态：`getControllerSensorState(hand, headData)` 返回 7 值（四元数+位置），喂入当前头部 pose
  使手柄落在头部坐标系；角速度 `getControllerAngularVelocity`。
- 按键索引（`getControllerKeyEventUnityExt`，每手偏移 0）：
  `0=joyX 5=joyY 15=App/Menu 20=Touch(=摇杆按压) 35=Trigger 40=Battery 45=A/X 50=B/Y 55=右Grip 60=左Grip`；
  模拟 Trigger 在 `getControllerKeyEvent[7]`（0..255）。
- 震动：`ControllerClient.vibrateCV2ControllerStrength(amp, ms, hand)`。
- 注意：`pico_sdk.h` 注释说 Neo 2 手柄是 3DoF + arm model，但 Java 侧用 `startControllerThread(1,1)`
  申请 6DoF；实际以真机为准（未验证）。

## 4. 眼动（Neo 2 Eye）

`Pvr_GetTrackingMode()` 的 EYE 位（0x4）仅在 Eye 机型置位；须 `Pvr_SetTrackingMode(POSITION|EYE)`
才会返回数据。`Pvr_GetEyeTrackingData` 有 35 个 out 指针（左右/合并注视点与向量、眼睑开合、
瞳孔、眼球位置、foveated gaze）；RinCast 只需左右注视向量接 `GazePayload`。
`Pvr_GetEyeTrackingAutoIPD(float*)` 返回米制 IPD。需要 `com.picovr.permission.EYE_TRACKING` 权限。

## 5. 已完成的代码改动（Phase 2，纯离线可验证）

1. **API 27 兼容层**：新增 `headset/app/src/main/cpp/media/android_api_compat.h`。
   交接文档只列了 3 个 API 28+ 符号，实际有 **7 个**：
   - `AMediaCodec_getName` / `AMediaCodec_releaseName`（video_decoder.cpp）
   - `AAudioStreamBuilder_setInputPreset` / `setUsage` / `setContentType`（audio/music/kb_sound.cpp）
   - `AMEDIAFORMAT_KEY_PRIORITY` / `AMEDIAFORMAT_KEY_OPERATING_RATE`（video_decoder.cpp，字符串常量）
   
   API<28 走 `dlsym(RTLD_DEFAULT, ...)` 运行期解析 + 安全降级；API>=28 直接调用（standard/quest1 零变化）。
   已用 `llvm-nm -D --undefined-only` 确认 32 位 `librincast.so` 无上述未解析符号。
2. **`neo2` flavor**：`headset/app/build.gradle` 新增，`minSdk 27`、`abiFilters armeabi-v7a`、
   `-DANDROID_PLATFORM=android-27 -DRINCAST_PICO_LEGACY=ON`。standard/quest1 显式保留 29/arm64。
3. **`src/neo2/AndroidManifest.xml`**：移除 OpenXR 元数据与 Quest/HTC/OpenXR intent category，
   改为旧版 PVR 的 `pvr.app.type=vr` / `com.pvr.hmd.trackingmode=6dof` / `com.pvr.instructionset=32`。
   残留一条 `libopenxr.google.so`（`required=false`，无害）。
4. **旧版 SDK 落位**：`D:\RinCast-auto-20261201\deps\pico-legacy\`（gitignored），SHA256：
   - `armeabi-v7a\libPvr_UnitySDK.so` = `586f3d2729429bd9fc2a59a23b5a76fa79908c3f3c7c2fcedc05cd210daf539d`
   - `armeabi-v7a\libtracking_module.so` = `545c7d65b78e0c289abea30a8542044f4fc77bbefbbf3a67ace39b456e35b52d`
   - `pvr_classes.jar` = `4e519568fc95830bbba2d55c122d990b17fd8806284f41fb2ac889c5669ed570`
   
   CMakeLists.txt 在 `RINCAST_PICO_LEGACY=ON` 时校验前两个哈希，不符即 FATAL。
5. **构建验证**：`assembleStandardDebug` 与 `assembleNeo2Debug` 均成功；neo2 APK 为 ELF32 ARM，
   minSdk 27，约 35.3 MB。全量门禁 **24/24 PASS**
   （须用 `C:\Users\wzy\AppData\Local\Programs\Python\Python311\python.exe` 跑：WorkBuddy 自带 Python
   用 `-I` 隔离模式看不到 user-site 的 numpy）。

## 6. Phase 3/4 离线部分（已完成，2026-12-01 续）

用户决定无真机也推进离线部分，选「架构到位 + 参数待标定」档：

- `xr/ixr_backend.h`：`IXrBackend` 会话/帧接口。FrameState/XrSwapchainGl 仅前置声明，
  签名全用引用/指针；`XrContext` 的 POD 定义保留在 `xr_context.h`（门禁静态锚点依赖）。
- `xr_context.h`：`XrContext : public IXrBackend` + 全部匹配方法加 `override`，编译期
  校验签名，**standard/quest1 调用点与行为零改动**。
- `xr/pico_legacy_pose.h`：坐标换算纯函数（§3 的按键/姿态约定 + 参考实现 app_state.h
  的校准常量），PC 单测 `TestPicoLegacyPoseMath()` 覆盖手性/镜像/握持偏移/角速度/投影。
- `xr/pico_legacy_backend.h/.cpp`：`PicoLegacyBackend` 骨架，实现 IXrBackend、dlsym 加载
  §1 已核验符号；仅 neo2 flavor 编译。TODO(DEVICE) 标注真机才能补的路径。
- 验证：standard/quest1/neo2 三 flavor 编译成功，全量门禁 24/24 PASS。

## 7. 下一步（需真机）

见 `D:\RinCast-auto-20261201\PICO_NEO2_CALIBRATION_20261201.md`：参数标定表、
TODO(DEVICE) 代码清单（单层合成回退 / ATW / CV 手柄绑定 / App 主循环 129 处切换）、
验收清单。**坐标系/畸变/按键/手柄手感必须真机确认。**
