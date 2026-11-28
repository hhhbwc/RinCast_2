# POST_DEVICE_TEST 行动清单执行记录（2026-11-29 · 供 AI 审核）

- **执行者**：ZCode（本会话），按 `POST_DEVICE_TEST_ACTION_PLAN_20261129.md` 顺序执行
- **仓库**：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`
- **分支状态**（执行完毕时）：
  - `main` = `9fc493b` = tag **`v2.0.0-v5-verified`**（任务 3 产物；未 push）
  - `feat/foveation-and-scheduler-v2` = 下版本开发分支（自基线建立，本轮 2 笔：`f86c5a4` 任务 4.1、`a9c764b` 记录）
- **本轮提交**：`567b6ee`（任务 1）、`3e8cfc2`（任务 2）、`f86c5a4`（任务 4.1）+ 2 笔文档
- **结果总览**：任务 1 / 2 / 6.5 / 3 / 4.1 全部完成并各自独立成笔；**未做**：任务 4.2-4.5 / 5 / 6（分支上排队）、APK 安装（设备在构建完成时断开，待重连）

---

## 1. 任务 1：`??清晰度` 修复 + 永久防呆门禁 ✅ `567b6ee`

### 1.1 根因核实（与行动清单一致，另有一个补充事实）

- 行动清单说"charset.txt 缺 4 字符"——实测 **charset.txt（今早 07:40 版）已包含 外/围/圍/幅**；真正缺的是**烘焙产物**：`text.json/text.png` 停留在凌晨 00:51，逐码点验证 4 个 glyph 全部 MISSING（`清`/`?` 在库，精确复现实机 `??清晰度` 症状）。
- **即：不是忘了加字符，是加了字符后没有重跑 `tools/assetbaker`。**（`ui_renderer.cpp:70` 的 `it = map.find('?')` 回退逻辑与实机表现吻合。）

### 1.2 修复

- 用构建好的 assetbaker 重烘焙：`assetbaker <fonts dir> <MaterialSymbolsRounded.ttf> <.codepoints> <assets/ui> <charset.txt>` → 2196 glyphs（+8），4 字符逐码点验证 IN。

### 1.3 永久门禁（`tools/test-i18n-integrity.py` 新增第 4、5 节）

1. **烘焙覆盖校验**：strings.cpp 全部非 ASCII 字符必须存在于烘焙 text.json 的 glyphs 表——陈旧烘焙直接 FAIL。
2. **乱码防呆**：非英文词条禁止 U+FFFD 与连续 `??`（覆盖 i18n.js 与 strings.cpp，即上轮 recordLogs 乱码类）。
3. **门禁有效性反向验证**：用 `git show HEAD^:...text.json`（旧烘焙产物）跑新检查——4 字符确实全部命中缺失断言，证明该门禁在事发前必然拦截。

### 1.4 审查 AI 需要知道的遗漏原因

原有"charset 覆盖 100%"检查**只覆盖 charset.txt、不覆盖烘焙产物**——这正是漏网路径。两道新门禁分别堵住"字符没进 charset"（原有检查）与"进了 charset 没进字库"（新检查 1）与"写坏编码"（新检查 2）三条路径。

## 2. 任务 2：triage 流类型标注 ✅ `3e8cfc2`

- 首因定位、上下文、关联条目均带 `[VR]` / `[Desktop]` 标注（识别 `Stream 0`/`Stream 1` 与 `stream vr`/`stream desktop` 两种写法）。
- `--selftest` 增加**两流交错样本**（desktop aim 40000 与 VR aim 100000 交错），断言标注正确——正是首轮真机排障中造成两次误读的形态。

## 3. 任务 3：稳定基线收口 ✅（用户指示后执行）

- `main` fast-forward 合并 `a6c1006 → 9fc493b`：77 文件，8231+/262-。
- tag **`v2.0.0-v5-verified`** 打在合并后 HEAD；**未 push**（远端只用 `new_origin`，需用户明确指示）。
- 下版本分支 `feat/foveation-and-scheduler-v2` 自该基线建立，后续任务 4/5/6 在其上推进。

## 4. 任务 6.5 抽查：file_log 的 Linux 编译隔离 ✅

`headset/linux/CMakeLists.txt` 只挂载 `shared/` 子目录，不编译 Android 侧 `app/` 源码——`file_log.cpp` 的 `<android/log.h>` 无 Linux 断裂风险。（清单第 6.5 条的担心不适用于本文件；正式 Linux 构建适配仍属任务 6 余项。）

## 5. 任务 4.1：fps 阶梯 96/144 + S1b 泛化 ✅ `f86c5a4`

### 5.1 阶梯扩展

`kFpsLadder` 增至 `{24…90, 96, 120, 144}`。动机：144 Hz + 150% VBV 的 fill floor 恰为 96（ratio 1.00），旧阶梯会跳到 120（1.25 倍超配）。

### 5.2 发现并修复一个真设计缺陷（本轮最有价值的产出）

原 S1b"顶格吸附"只对**阶梯末档**生效（`measured >= last*0.98 → last`）。插入 144 后 kLadderLast 变为 144，**120 Hz 面板 117-119 → 120 的恢复静默失效**（118 落到 90，线速 1.31 倍超配）——这是扩展阶梯时的隐性行为回归，核心测试当场拦截。

**修复**：吸附泛化为"落在**任意**档位 2% 以下即吸附该档"——依据是实测帧率不可能超过面板刷新率，故该推断恒安全；对 60-144 Hz 任意面板通用，不再依赖"末档"概念。

### 5.3 测试矩阵（rincast-core-tests）

- `TestFpsLadder`：+5 断言（96 档 hold/floor、143→144 吸附、141→120 窗口外）。
- `TestFillFloorByTier`：+4 组（144/200→72、144/150→96、96/200→48、80/200→40）+ 144 Hz S1b 两断言。
- 一个期望值修正：117/116 在旧阶梯下落到 90，新阶梯落到 **96**（117/96 = 1.22 倍线速 vs 旧 1.30 倍——更优），测试注释已说明。
- 结果：`ALL TESTS PASSED (2 skipped)`。

### 5.4 全仓硬编码 Hz 排查结论

- **解码预算已是设备自适应**：`auto_tune.h:54` `decodeBudgetMs = 0.8 × 1000/maxFpsAtMaxRes`（由设备解码探针推导；首轮真机日志的 17.8ms = 0.8 × 22.2(45fps 探针) 实证）——行动清单担心的"写死 72 Hz 预算"不存在。
- 唯一遗留：`app.cpp:199/208` 的 **72.f 默认刷新率偏好**（用户可在 UI 改，非缩放假设）——记为小项，随任务 4.5（请求帧率自适应）一并处理。

## 6. 验证证据

| 检查 | 结果 |
|---|---|
| `rincast-core-tests`（含扩展矩阵） | PASS（`ALL TESTS PASSED (2 skipped)`） |
| `run-offline-gates --fast`（两轮：任务 1 后 / 任务 2 后） | 均 **20 passed / 0 failed** |
| `test-i18n-integrity`（新门禁，烘焙后） | PASS（Baked atlas coverage 100%） |
| 门禁反向验证（HEAD^ 旧产物） | 4 字符全部命中缺失断言 ✅ |
| APK 内字库验证（后续构建） | 2196 glyphs 含 4 字符 ✅ |

## 7. 未完成 / 待确认

1. **APK 安装 ⏸**：含字库修复的 APK 已构建并验证包内 glyphs，但构建完成时头显已断线（`adb devices` 空）——**设备重连后执行 `adb install -r`**。
2. 任务 4.2-4.5、任务 5（眼动适配矩阵）、任务 6（通用性余项）：按清单在分支上排队，本轮 NOT RUN。
3. 评审点 2（recordLogs 关闭时已打开的 sink 句柄保持至会话结束）：评估为低风险接受现状；评审点 3（PruneOldHmdLogs 单测，标注"可选"）：未做，如实记录。

## 8. 审查 AI 核查清单（证据位置）

1. 字库修复：`git show 567b6ee --stat`；包内验证见 §6；重烘焙命令可复现（`assetbaker <fonts> <ms ttf> <codepoints> <assets/ui> <charset.txt>`）。
2. 门禁有效性：`git show 567b6ee^:headset/app/src/main/assets/ui/text.json` 的 glyphs 表缺 `22806/22260/22285/24133` 四码点——新门禁对其必然 FAIL。
3. triage 标注：`tools/triage.py --selftest`（含交错样本断言）；实机复现可用首轮日志（`triage.py %LOCALAPPDATA%\RinCast\logs` 输出应带 `[VR]`/`[Desktop]`）。
4. 合并/tag：`git tag -l v2.0.0*`；`git log main --oneline -3`；`git rev-parse main v2.0.0-v5-verified` 应同值。
5. 阶梯语义：`shared/include/rc/fps_ladder.h` 泛化 S1b 注释 + `core_tests.cpp` TestFpsLadder/TestFillFloorByTier 新矩阵。
6. 红线：`main`/tag 未 push；无 EXE 自动启动；APK 仅在 21:00 那次获授权安装（本轮新构建未安装，待设备）。

## 9. 给下一个 AI 的提示

- 头显 UI 字库改动必须**重跑 assetbaker**，门禁会拦但别依赖事后修——bake 应成为 charset 改动流程的一部分。
- triage 输出现在区分 `[VR]`/`[Desktop]`：读 aim/ceiling 数字时先看标注（首轮两次误读的教训）。
- 条目执行顺序（分支上）：4.2 缓冲尺寸策略（含整数像素对齐）→ 4.3 热更新 → 4.4 L7 回升 → 4.5 → 任务 5 → 6。
