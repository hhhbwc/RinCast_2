# 最新版本日志包说明（2026-11-29 · 供 AI 审核）

- **包**：`rincast-v2-latest-logs-20261129.zip`（1.6MB）
- **版本**：Task 4.2 完整落地后的最新构建（PC Setup SHA `4568e97d…` + 头显 APK 01:16:29 安装态）
- **会话**：2026-11-29 02:16 – 07:38（用户实测约 5 小时跨度，含短暂停顿）
- **设备**：PICO 4（`PA8110MGGB070328G`）无线 ADB 在线；RTX 4060 Laptop；2560×1600 显示器
- **期间用户操作**：开启注视点（外部 OSC 眼动追踪全程工作）、多轮 foveaSize/periphery 参数实验（0.25–0.75 / 0.25–0.50）、开启**切片并行编码**（4 slices）、关闭注视点

## 包内容

| 文件 | 说明 |
|---|---|
| `streamer.log` | PC 主日志（1.8MB，02:16-07:38 全程） |
| `streamer.previous.log` | 上一轮残留（1.5KB） |
| `hmd-2a8c25f0-20261129-022129.log` | 头显日志-本轮（零 adb 自动落盘 ✓） |
| `hmd-2a8c25f0-prev-20261129-022129.log` | 头显日志-上一轮（**prev- 补投机制实测 ✓**，524KB 自动送达 PC） |
| `settings-sanitized.json` | 用户设置（deviceSecret/tokens/设备列表已脱敏） |
| `triage-latest.json` | triage.py 全景诊断 JSON |

## 会话关键数据（质量收敛证据）

```
末段稳态：72 shown / 0 repeated / 0 late of 72 displays
decode 6.8-10.1ms（预算 17.8）| latency 74-88ms | loss 0.0%
编码：HEVC 4-slice 切片并行 ✓ 无错误 | QP 12 顶死 floor（小缓冲 + 轻内容）
A14L7：l7Autoscale=false（用户手动关闭中），encodeScalePct=100
AUTO: "signals ok fps=69 ... decode=8.5/17.8" → "ok -> recovered" 恢复机制实录
```

## 本轮发现的问题与优化点

### 问题 1（用户反馈，已定位）：参数越小缓冲越小、中心跟着糊
- 实测时间线完整在案（`encoding ... fovea X, periphery Y, requested Z` 新日志行）：
  - 0.45/0.47 → 1680²/眼；0.75/0.25 → 1920²/眼；0.25/0.25 → **1040²/眼**
- QP 顶死 floor 12 + 码率花不出去（17-48M 实际 vs 100M ceiling）——小缓冲装不下质量
- **根因**：缓冲尺寸绑死注视点参数（`缓冲 = eye×(F+(1−F)s)`），无解码预算下限保护
- **治本**：任务 4.2 的缓冲尺寸策略（缓冲由解码预算定，参数只管密度分配）——用户心智模型"调小 = 资源集中"在该设计下才成立（已在 `NEXT_VERSION_PLAN` 记录）

### 问题 2：启动时桌面捕获首试失败
- `DuplicateOutput failed for \\.\DISPLAY1: 0x80070005 (retrying)`（triage 首因定位抓到）——重试成功、无用户影响；可优化为更明确的提示文案（低优先）

### 问题 3：`Headset decode hint` 重复提示 16 次
- "45 fps at large sizes" 提示贯穿全程——任务 4.5（请求帧率按 Link Policy 自动匹配开关）的实证依据

### 问题 4：切片并行编码 ✓ 验证通过
- 4-slice HEVC 全程无错误、fps 54-69、与注视点共存正常——`vrSlicedEncoding` 开关可用

### 环境类（非产品问题）
- preflight 警告：宿主机有旧版 Streamer 进程占用端口（测试时新旧版本交替所致）
- core-tests 2 skipped：时序敏感测试按设计跳过（宿主机在跑 Streamer）

## 红线/状态

`main`/tag 未动未 push；分支 `feat/foveation-and-scheduler-v2`；工作树干净；冻结契约未触碰。
