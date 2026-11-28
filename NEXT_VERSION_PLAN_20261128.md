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

---

## 真机 A/B 首测数据点（2026-11-28 晚，PICO 4 / VRChat 类重载内容）

**开启注视点（用户调参 0.2-0.65 / 0.25-0.5）**：编码缓冲随参数缩水 1296×1296 → 1744×1744/眼；QP 顶死 floor 12-14、wire 53-60M（码率给足没用）；decode 19.1ms 超预算 17.8 → fps 减半至 29-37。用户主观：中心相对周边清晰，但中心绝对清晰度低于非注视点基线。

**关闭注视点（23:18:30 后）**：解码仍 20-22ms 超墙；fps 25-30；此时首要瓶颈转移为**游戏本身**（game 阶段 30.9ms ≈ 32fps），流侧全部健康。用户主观：换清晰零成本（当前内容下）。

**结论（写入条目 3 的修正依据）**：
1. 当前实现的注视点缓冲尺寸随参数收缩且无中心密度保护——正确方向是**缓冲尺寸固定在解码预算上限，注视点只在缓冲内重新分配密度**（管线级修改：warp 图生成 + Foveator 尺寸策略）。
2. 解码墙（预算 17.8ms，实测 19-22ms）在注视点开/关两种状态下都存在——条目 1（切档热更新）与条目 2（回升纪律）之外，"按解码余量动态选择缓冲尺寸"应作为独立子项评估。
3. 该设备解码甜点约 45fps@中大尺寸；`stream requests 72` 与能力不匹配导致节奏波动——可评估把请求帧率做成"按 Link policy 建议自动匹配"的开关。

**用户心智模型差异（2026-11-29 深夜实测反馈，条目 4.2 的 UX 依据）**：用户直觉认为"调小清晰区 = 资源集中到一个点"（理想注视点编码行为：缓冲由解码预算定，清晰区越小中心密度越高）。当前实现缓冲绑死 foveaSize（`缓冲 = eye×(F+(1−F)·s)`），调小清晰区导致**整体缓冲缩水、中心密度不增反受面板拉伸稀释**——用户录屏演示"极限参数"时连中心都不够锐。条目 4.2 的"缓冲尺寸与参数解耦 + 中心密度保护"正是修正该心智模型与实现的偏差；完成后极限参数演示才成立。
