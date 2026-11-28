# RinCast 下一版本规划：画质无感化与弱网韧性（2026-11-28）

- **来源**：用户规划（下个版本内容），本文件含对照源码的可行性核实结论与执行约束
- **仓库**：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`，分支 `v5-merge-test`
- **定位**：当前版本以真机测试收尾（见 `DEVICE_TEST_READINESS_20261128.md`）；本文件是**下一个版本**的工作内容，真机测试通过前不动手

---

## 条目 1：画质切档无感热更新（收益最高）

**用户方案**：`ProfileDown/ProfileUp` 切档不再走 `OnStreamProfileChanged()` 的整流重建，改走 NVENC `NvEncReconfigureEncoder` 动态更新码率/VBV/minQp，实现 0 黑屏 0 帧中断。

**核实（全部成立，且基础设施已存在）**：
- 三档差异确认只在速率控制参数：`stream_profile.h` 的 `minQp`（24/16/12）、`vbvFramesPercent`（150/150/200）与队列目标；分辨率/编码器类型不变。
- **`nvEncReconfigureEncoder` 已在用**：`nvenc_encoder.cpp:481` 有现成的重配置路径，且 `:662-665` 已有专门的墙钟耗时仪表（注释明确它是"编码侧唯一没有耗时仪表的阻塞点"——现已补表）。条目 1 实为"把切档路由到既有 Reconfigure 路径"，风险大幅低于从零接入。
- **执行约束**：动 `session/client_session.cpp` 与 `encode/` 热路径 → 按 `OFFLINE_TOOLS_EXECUTION` §7.2 独立 commit + 特性开关（沿用 `pcBitrateWins` 式 opt-in 或默认开+可回退）；门禁加一条契约：切档路径不得调用 `StartVr/RestartVr`（可挂进 `test-generation-contracts`）。

## 条目 2：L7Autoscale 保守自动回升

**用户方案**：`decodeMs < 0.65 × budget` 且 `droppedFps == 0` 连续 60–90 秒后自动升一档；单次会话最多自动回升 2 次；保留手动 Reset。

**核实**：`autoscale.h` 注释原话"steps DOWN one rung... **and only down**. Nothing here ever raises the scale: only the user's manual reset does"——纯下行道属实。现有 5 秒压力触发 + 30 秒 cooldown 纪律可直接复用为回升侧的反向门。
- **执行约束**：`autoscale.h` 属冻结保护区相邻的纯算法文件（设计冻结标注 ROUND19 T3 frozen design）——改动需在头注释记录"回升修订"并补数值单测（升档条件/2 次上限/cooldown 交互）；先与用户确认"修改冻结设计"的授权边界。

## 条目 3：逐块 QP 注视点无级微调

**用户方案**：利用 `fovea_qp.h` 逐块 QP map，按实时码率余量/QP 均值平滑调节边缘 QP 偏移，零重建。

**核实**：`shared/include/rc/fovea_qp.h` 与 `fovea_placement.h` 均存在，且已被 `vr_stream.cpp`、`nvenc_encoder.cpp` 引用——基础设施现成。（初查 `stream/` 目录未见而误判不存在，已纠正。）
- **执行约束**：与条目 1 共享"零重建"的 Reconfigure 通道；平滑调节必须有幅度/速率限幅（防 QP 呼吸可见）；数值回归进 `rincast-core-tests`。

## 条目 4：NVENC Intra-Refresh（弱网长丢包）+ Quality 档 minQp 真机定标

**用户方案**：可选接入滚动帧内刷新摊平 IDR 尖峰；Quality 档 `minQp = 12` 按注释为待定标初值，真机 log 到手后用离线回放对比 minQp 12 vs 14 的 QP 呼吸幅度。

**核实**：现有恢复路径（`NvEncInvalidateRefFrames` 扛 3–7 帧 + 超限回退 IDR）与 `minQp = 12` 待定标注释均属实。
- **前置依赖**：① 真机测试的 streamer.log（`DEVICE_TEST_READINESS` §5）；② **工具 3 `replay-session.py` 尚未实现**（`OFFLINE_TOOLS_EXECUTION` §5 已记 NOT RUN）——定标前需先建回放器或以 triage.py 手动对比过渡。
- Intra-Refresh 属 TOKEN_BURN 任务包 7 已规划项，opt-in 默认关。

---

## 执行顺序建议

1. 真机测试（当前版本收尾，产出 streamer.log）
2. 工具 3 回放器（条目 4 定标的依赖）
3. 条目 1（切档热更新——基础设施现成，收益最高）
4. 条目 2（自动回升——小改动，需冻结设计授权确认）
5. 条目 3（QP 无级微调——依赖条目 1 的 Reconfigure 通道成熟）
6. 条目 4 后半（Intra-Refresh + minQp 定标）

## 红线延续

协议/`VrFrameMetadata`/`queue_guard.h`/`ClassifyBottleneck` 冻结不动；每条目独立 commit + `--fast`；条目 1/3 触碰热路径需特性开关；真机验证前不合 `main`。
