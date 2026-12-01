# RinCast PICO Neo 2 / Neo 2 Eye 适配 — 工作交接（2026-12-01）

> 给接手 AI：本文是**唯一权威进度快照**。仓库里另两份文档
> `D:\RinCast-auto-20261201\PICO_NEO2_PHASE1_RESEARCH_20261201.md`（调研 + 符号核验）
> 和 `D:\RinCast-auto-20261201\PICO_NEO2_CALIBRATION_20261201.md`（真机标定 + 验收）
> 是本文的附件，**只读、勿改**。
> 原始任务书：`c:\Users\wzy\.gemini\antigravity\brain\3a928107-7f67-4e70-9f72-b1cc166532e3\pico_neo2_adaptation_brief.md`。

---

## 1. 一句话现状

在无 Neo 2 真机条件下，按用户选定的「架构到位 + 参数待标定」路线，
**Phase 0–4 所有离线可验证的工作都已落地**：三 flavor 编译通过、全量门禁 24/24 PASS。
**剩下的全部是需要真机的运行时工作**，已在代码中用 `TODO(DEVICE)` 标注，清单见第 6 节。
工作区当前是 **modified/untracked 状态，尚未 commit**（见第 8 节）。

## 2. 硬约束（违反即返工）

- **仓库**：`D:\RinCast-auto-20261201`，分支 `main`，基线 `ceab314`。**未提交任何改动**。
- **不退化红线**：`standard` / `quest1` 的 OpenXR 路径、UI、多层合成（Quad/Cylinder）、
  眼动/面捕/刷新率能力一律不许动；`tools\run-offline-gates.py --full` 必须保持 24/24。
  红线细节（协议版本、104 字节 metadata、KDF、诊断日志字段等）见原始任务书 §3。
- **门禁静态锚点**：`xr_context.h` 里的 POD 定义（`ToPose`/`ToXr`/`XrSwapchainGl` 的
  `std::string role = "swapchain"`/`EyeView`/`FrameState`）**必须留在原文件**。
  曾试图抽到 `xr_types.h`，`test-generation-contracts` 立刻失败，已回退。**别再抽**。
- **门禁必须用系统 Python**：
  `C:\Users\wzy\AppData\Local\Programs\Python\Python311\python.exe`
  （WorkBuddy 自带 Python 3.13 用 `-I` 隔离模式看不到 user-site 的 numpy，会假失败两个 shader 测试）。
- **SDK 符号只准用已核验的**：`libPvr_UnitySDK.so` 的导出已用 `llvm-nm -D --defined-only` 逐个核对
  （清单见调研文档 §1）。**禁止凭 `pico_sdk.h` 注释猜测符号后直接调用**。
- **专有库许可**：`libPvr_UnitySDK.so` / `libtracking_module.so` / `pvr_classes.jar` 是 PICO 专有二进制，
  不在参考工程的 MIT 许可内。**用户已明确允许使用并随 neo2 flavor 分发**；如要改分发方式需再问。
- **不要擅自切换 App 主循环**：`App` 仍持有 `XrContext m_xr`（值语义），129 处 `m_xr.` 调用未改走
  `IXrBackend`。这是有意保留到真机阶段的（见第 6 节第 5 项），离线强切无法验证运行时行为。

## 3. 三个已做的关键技术决策（别推翻）

1. **全栈 32 位 neo2 flavor**：旧 PVR SDK 是 ELF32 `armeabi-v7a`，64 位进程无法加载。
   所以 `neo2` 的整条 native 栈（含 OpenXR loader 的 32 位版本）都按 32 位编译。
   `standard`/`quest1` 保持 `arm64-v8a` 不变。两个 SDK zip 里都有 32 位 loader，已核实。
2. **API 28+ 用 dlsym 兼容层而非 `#if` 阉割**：新增 `media\android_api_compat.h`，
   交接文档列了 3 个符号，**实际有 7 个**（另漏 `setUsage`/`setContentType` 和两个
   `AMEDIAFORMAT_KEY_*` 字符串常量）。API≥28 直接调用，API 27 走 `dlsym(RTLD_DEFAULT,...)` + 安全降级。
   已用 `llvm-nm -D --undefined-only` 确认 32 位 `librincast.so` 无这些未解析符号。
3. **接口用前置声明、不动 POD 位置**：`IXrBackend` 只前置声明 `FrameState`/`XrSwapchainGl`，
   签名全用引用/指针；`XrContext : public IXrBackend` 加 `override` 做编译期签名校验。
   这样 standard/quest1 的调用点和行为零改动。

## 4. 已完成清单（离线，已验证）

| Phase | 产物（绝对路径） | 状态 |
|---|---|---|
| 0/1 | `D:\RinCast-auto-20261201\PICO_NEO2_PHASE1_RESEARCH_20261201.md` | 调研 + SDK 符号/时序/按键/眼动，已核验 |
| 2 | `D:\RinCast-auto-20261201\headset\app\src\main\cpp\media\android_api_compat.h` | 7 个 API 28+ 符号兼容层 |
| 2 | `D:\RinCast-auto-20261201\headset\app\build.gradle` | `neo2` flavor：minSdk 27 / armeabi-v7a / `android-27` / `RINCAST_PICO_LEGACY=ON` |
| 2 | `D:\RinCast-auto-20261201\headset\app\src\neo2\AndroidManifest.xml` | 去 OpenXR 元数据与 Quest/HTC category，加旧版 PVR 属性 |
| 2 | `D:\RinCast-auto-20261201\headset\app\src\main\cpp\CMakeLists.txt` | `RINCAST_PICO_LEGACY=ON` 时校验 SDK SHA256，不符 FATAL |
| 2 | `D:\RinCast-auto-20261201\deps\pico-legacy\` | SDK 落位（gitignored），三个文件的 SHA256 见调研文档 §5 |
| 3 | `D:\RinCast-auto-20261201\headset\app\src\main\cpp\xr\ixr_backend.h` | `IXrBackend` 会话/帧/交换链/时间接口 |
| 3 | `D:\RinCast-auto-20261201\headset\app\src\main\cpp\xr\xr_context.h` | 继承接口 + `override`，POD 与调用点原样 |
| 4 | `D:\RinCast-auto-20261201\headset\app\src\main\cpp\xr\pico_legacy_pose.h` | 坐标换算纯函数 + 9 个可标定常量 |
| 4 | `D:\RinCast-auto-20261201\headset\app\src\main\cpp\xr\pico_legacy_backend.h` / `.cpp` | 骨架：实现接口 + dlsym 加载已核验符号，仅 neo2 编译 |
| 4 | `D:\RinCast-auto-20261201\tools\headset-tests\main.cpp` | 新增 `TestPicoLegacyPoseMath()`，覆盖手性/镜像/握持偏移/角速度/投影 |
| 4 | `D:\RinCast-auto-20261201\PICO_NEO2_CALIBRATION_20261201.md` | 9 参数标定表 + TODO(DEVICE) + 验收清单 |

另外为 API 27 兼容改了 4 个调用点文件：`media\video_decoder.cpp`、`media\audio.cpp`、
`media\music.cpp`、`keyboard\kb_sound.cpp`（均在 `D:\RinCast-auto-20261201\headset\app\src\main\cpp\` 下）。

**验证结果（2026-12-01）**：`assembleStandardDebug` / `assembleQuest1Debug` / `assembleNeo2Debug`
三 flavor 全编译成功；neo2 APK 为 ELF32 ARM、minSdk 27、约 35.3 MB；全量门禁 24/24 PASS。

## 5. 复现命令（直接复制）

```bash
cd D:\RinCast-auto-20261201
C:\Users\wzy\AppData\Local\Programs\Python\Python311\python.exe tools\run-offline-gates.py --full

cd D:\RinCast-auto-20261201\headset
.\gradlew :app:assembleStandardDebug :app:assembleQuest1Debug :app:assembleNeo2Debug --offline --console=plain
```

参考实现（只读）：`D:\RinCast-auto-20261201\deps\pico-legacy-research\alvr-pico-legacy`
（提交 `47d37c2`，2026-07-03；`render_thread.cpp` 的 1340–1440 和 2700–2745 行是姿态换算与 ATW 时序的权威来源）。

## 6. 剩余工作（全部需要真机，按序）

按 `D:\RinCast-auto-20261201\PICO_NEO2_CALIBRATION_20261201.md` 执行：

1. **Java 侧 CV 手柄绑定**：`MainActivity` 里 `bindControllerService()`，两只手柄**连续连接 1.5 秒**后
   再 `startControllerThread(1,1)`（否则冷启动左右手互换）；`onResume`/`onPause` 绑定/解绑，JNI 喂 C++。
2. **眼缓冲 GL FBO**：`CreateSwapchain` 真实分配纹理/FBO，接 `Pvr_SetCurrentRenderTexture`。
3. **单层合成回退**（Phase 4 主要工作量）：旧 PVR 无 Quad/Cylinder 合成层，
   `EndFrame` 前把 Sky / 桌面屏 / UI 面板统一渲染进双目主 FBO 再提交 ATW。
4. **ATW 网格 / 畸变**：`GetRenderEventFunc` 起 warp 线程时构建；FOV 读 SDK 的 `fEyeTextureFov0/1`，
   运行时改 FOV 需重启 warp。
5. **App 主循环切换**：129 处 `m_xr.` 改走 `IXrBackend&`，`App` 成员改为 `std::unique_ptr<IXrBackend>`，
   neo2 构造 `PicoLegacyBackend`。**必须真机做**，每步跑门禁确认 standard/quest1 零回归。
6. **眼动（Neo 2 Eye 可选）**：`LocateGaze` 调 `Pvr_GetEyeTrackingData`（35 个 out 指针），
   回传注视向量给 `GazePayload`。
7. **参数标定**：9 个 `ControllerCalibration` 常量按标定表「真机现象 → 调整方向」微调，
   换算逻辑和单测不用动。

关键已知风险：`PvrChangeRenderPoseFn` 的 pose 块在 arm32 上按值传 88 字节，当前 typedef 用 `void*` 占位，
真机实现时须按 `PvrPoseBlk{float v[22]}` 修正 ABI（armeabi-v7a softfp）；
手柄参考实现标注 3DoF+arm model 但 Java 侧申请 6DoF，以真机为准。

## 7. 当前工作区状态

`git status --short` 显示 8 个 modified（build.gradle、CMakeLists、4 个 API 兼容调用点、
xr_context.h、headset-tests/main.cpp）+ 8 个 untracked（2 份 md、android_api_compat.h、
ixr_backend.h、pico_legacy_backend.h/.cpp、pico_legacy_pose.h、`src\neo2\`）。
**基线之上零 commit**。接手第一步建议：先跑第 5 节复现命令确认 24/24 与三 flavor 编译，
再决定是提交成一个 commit 还是继续改。**别在没跑门禁前动任何文件。**

## 8. 接手 AI 的常见误区（已踩过，别重复）

- ❌ 抽走 `xr_context.h` 的 POD → `test-generation-contracts` 失败。
- ❌ 用 WorkBuddy 自带 Python 跑门禁 → 两个 shader 测试假失败（numpy 隔离）。
- ❌ 把 32 位 PVR `.so` 直接塞进现有 64 位 `arm64-v8a` flavor → 运行时 `dlopen` 必失败。
- ❌ 以为文档说「API 27 只需改 3 个符号」→ 实际 7 个。
- ❌ 无真机时强切 App 主循环到接口 → 只能验编译，运行时正确性无法保证。
- ❌ 读旧调研文档开头「Phase 3/4 未动」就停手 → **该结论已过时并被修正**，以本文为准。
