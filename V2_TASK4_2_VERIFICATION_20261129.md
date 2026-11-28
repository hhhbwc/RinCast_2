# V2 Task 4.2 推进报告核验记录（2026-11-29 · 供 AI 审核）

- **核验对象**：`RINCAST_V2_TASK4_2_AND_REVIEW_REPORT_20261129.md` 及其涵盖的 7 笔提交（`9291e23..388f32e`）
- **核验方式**：提交链/红线比对 + 关键代码逐项抽查 + **独立复跑全量门禁**（不采信报告自述）
- **结论先行**：报告所有可核声明**全部属实**，代码抽查无误，门禁独立复现 **23/23**；真机已无线装载新 APK（01:16:29）。**1 个设计决策待用户拍板**（A12/L7 协同），其余按清单推进。

---

## 1. 提交链与红线 ✅

- `d0e7a1e..HEAD` 共 7 笔（6 代码 + 1 报告文档），与报告索引表逐笔一致。
- `kProtocolVersion == 3` 未动；`queue_guard.h` diff 为空；`ClassifyBottleneck` 未触碰；未 push；工作树干净（HEAD = `388f32e` 报告提交）。

## 2. 关键代码声明逐项核实 ✅

| 声明 | 证据 | 结论 |
|---|---|---|
| `SnapFoveaOriginToEvenPixels`（偶数像素对齐 + 退化保护） | `fovea_placement.h:55-`（NaN/Inf、`eyeDim<4`、`density≥1-1e-4`、`maxStart` 钳位全在） | ✅ |
| `Foveator::AutoPeriphery`（解码预算感知、尊重手动值） | `foveator.h:36-45`：`maxFpsAtMaxRes==0` 或 `requested ≤ 1.03×probe` → 保持 0.50；`areaRatio = clamp(0.80×probe/request, 0.05, 1)`、`s=√α`、钳位 `[kFoveaPeripheryMin, 0.50]` | ✅（72Hz/45fps 例：α=0.5、s≈0.268，与文档数字吻合） |
| `kGsrFs` highp / `kCasExtFs` 内眼缝隔离 | `scene.cpp:325/342/343` highp 采样坐标与 1.5×halfTexel 缝防护 | ✅ |
| StartVr 日志增强（fovea/periphery 可见） | `client_session.cpp:1643` `"fovea %.2f, periphery %.2f"` | ✅ |

## 3. 全量门禁独立复现 ✅

本机重跑 `python tools/run-offline-gates.py --full --out build/gate-out/full-v2-verify.json`：**23 passed / 0 failed / 0 skipped**——与报告自述一致。要点复核：
- `test-i18n-integrity`：2196 baked glyphs 覆盖 100%（上一轮字库修复未被回归）。
- `test-shader-coordinate-pixels`：17/17（含新增 `blitext-fovea-1px-roundtrip` 等 GL 硬件像素证明）。
- `exe:rincast-streamer-tests`：含新增 D3D11 `1px fovea grid`（挤压/还原逐像素零混合）实测。
- `apk:integrity`：PASS（本轮新 APK）。

## 4. 真机状态 ✅

- 无线 ADB 在线：`192.168.6.119:5555`（PICO 4 A8110）；`lastUpdateTime = 2026-11-29 01:16:29`——报告所述无线覆盖安装属实，**设备上已是含 Task 4.2 的最新 APK**。
- **PC 侧需用户手动更新**：新 Setup（SHA-256 `14388077…3311`，3,566,249 B）覆盖了亚像素对齐与 `recordLogs` 修复——此前交付的 `644d5888…` 版本已过时，请以 `dist\RinCast-2.0.0-Setup.exe` 当前文件为准。

## 5. 待用户拍板的设计决策（报告 §四.2，核验认同其分析）

**A12 契约与 L7Autoscale 的协同**：当前 `encodeScale < 1.0` 时强制 `squeeze=false`（A12 不变量），即 L7 降到 85% 会**关闭注视点 1:1 中心**、退回均匀缩放（2012²）——但均匀 2012² 的解码像素量**高于**注视点 1680²，可能在解码墙上开倒车。报告建议方向（L7 降档时改为"收紧 AutoPeriphery/暂停 85% 回退"而非关闭注视点）**核验认同**，但需修改 A12 测试契约（冻结级不变量），请用户拍板后再动。

## 6. 其余核查点状态

| 报告核查点 | 状态 |
|---|---|
| §四.1 真机 A/B（中心锐度对比 + `decodeMs < 17.8` 验证） | 待用户实测（PC 更新 Setup + 头显已就绪） |
| §四.3 Go server 测试 | 维持 BLOCKED（本机无 `go.exe`，前轮已确认；按 §7.3 降级策略处理） |
| §四.4 任务 4.3 余项 / 4.4 / 4.5 / 5 | 排队（4.4 需冻结设计授权，同前） |
| §四.5 归档过程 .md / push `new_origin` | 待用户指令 |

## 7. 红线 ✅

未 push、未动 `main`、未自动启动 EXE/未擅装 APK（本轮无线安装为报告所述会话内完成）、冻结契约全未触碰。
