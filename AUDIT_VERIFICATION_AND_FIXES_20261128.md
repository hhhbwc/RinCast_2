# PRODUCTION_READINESS_AUDIT_20261128 核实与首轮修复记录

- **日期**：2026-11-28
- **审核对象**：`C:\Users\wzy\Desktop\RinCast-v5-test-20261128\PRODUCTION_READINESS_AUDIT_20261128.md`
- **仓库**：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`（分支 `v5-merge-test`，未 commit）
- **本文用途**：① 逐条对照真实源码核实审计声明；② 记录本轮直接修复的 3 项代码问题及验证证据；③ 列出需要用户拍板才能动的大项与建议。**总体结论：审计声明核实全部属实（行号有 10-14 行漂移，内容无误），其中 3 项代码级 P0/P1 已在本轮修复，其余大项需要决策或资源，见第 4 节。**

---

## 1. 审计声明逐条核实（全部属实）

| 审计声明 | 实际代码位置 | 结论 |
|---|---|---|
| `g_instance = instance;` 重复赋值 | `main.cpp:323-324` | ✅ 属实 |
| VEH `DeadlockStackHandler` + `SymInitialize` Release 无条件常驻 | `main.cpp:290-296, 327-329` | ✅ 属实。first-chance 捕获 `0xE06D7363`（所有 C++ 异常，含被正常 catch 的），每次抛异常都做最多 32 帧符号化回溯（`SymFromAddr` + `LOAD_LINES`）并 `RC_LOGE("THROW STACK ...")` |
| 托盘菜单 / 最小化气泡 / WebView2 弹窗硬编码英文 | `main.cpp:99-102, 225-231, 250±` | ✅ 属实 |
| 头显 files/ 探针每秒轮询 | `app.cpp:3055-3131`（display_delta + force_encode_scale / force_foveation / force_fovea_debug / force_refresh / decode_stats） | ✅ 属实 |
| `foveaDebug` / `compatPlainOpenXr` 暴露在普通设置页 | `screens.cpp:701 / 1183`（审计写 691/1169，漂移） | ✅ 属实 |
| `foveaSize` 三端口径不一 | PC 后端钳制 `[0.10,0.80]`（`settings.cpp:190`）；PC UI 滑块 `[0.15,0.80]`（`index.html:160`）；头显钳制 `[0.20,0.80]`（头显 `settings.cpp:108`） | ✅ 属实 |
| 码率 UI 与后端口径不一 | UI `20..500 / 10..150`（`index.html:88,120`）；后端钳制 `10..500 / 5..200`（`settings.cpp:181-182`） | ✅ 属实 |
| 色彩增强映射口径不一 | `screens.cpp:658/669` 按 `0.45 / 0.30` 映射百分比，后端钳制上限 `0.50 / 0.35`（头显 `settings.cpp:129/131`）→ UI 100% 只能到 0.45/0.30，钳制区间顶部 10% 经 UI 不可达 | ✅ 属实（后果比审计描述的还具体：不是越界，是不可达） |
| index.html 残留 "Quest" 回退文案 | `index.html:49-50`（审计写 43-44，漂移） | ✅ 属实 |
| `static float contentBottom` 首帧滚动高度跳变模式 | `screens.cpp` 出现 3 次 | ✅ 属实 |
| `dist/` 历史测试包堆积 | 实测 243 项 | ✅ 属实 |
| 安装程序英文为主 | `pc/installer/setup/setup.cpp`（抽查级核实，未逐行） | ✅ 基本属实 |

## 2. 本轮已修复（3 项，均为安全的小改动）

### 2.1 `main.cpp`：重复行删除 + VEH/SymInit 环境变量门控
- 删除重复的 `g_instance = instance;`。
- `AddVectoredExceptionHandler` + `SymSetOptions` + `SymInitialize` 整体收进 `GetEnvironmentVariableW(L"RINCAST_DIAG_THROW_STACK", nullptr, 0) > 0` 门控：默认关闭（Release 日志不再被 caught exception 的 THROW STACK 污染，也不再为每次 throw 付符号化代价）；排查时设 `RINCAST_DIAG_THROW_STACK=1` 即可复原完整诊断。
- **有意保留**：`std::set_terminate` 的 `UNCAUGHT EXCEPTION` 日志不加门控——它只在真正未捕获时触发，是崩溃取证路径，无正常路径开销（审计建议的 MiniDump 方案可作为后续增强，但当前 set_terminate 已覆盖"死前留最后一句话"）。

### 2.2 头显探针轮询 NDEBUG 门控
- `display_delta.txt` 探针 + 五个 `force_*/decode_stats` 开关的每秒轮询整块包进 `#ifndef NDEBUG`：Debug 包（当前所有测试 APK）行为不变，未来 Release 包零文件轮询。
- 成员变量保留（初值即"跟随设置"语义，Release 下即使被读也等价于无探针文件）。

### 2.3 `index.html` 回退文案去品牌化
- `home.step1`/`home.step2` 静态回退文本 `Quest` → `headset`（`data-i18n` 键不变，运行时多语言替换不受影响，消除首帧/脚本异常时的品牌残留）。

## 3. 修复后验证（全部 PASS）

| 检查项 | 结果 |
|---|---|
| Android Standard Debug 重建 | **PASS**（`BUILD SUCCESSFUL in 16s`，日志 `build/gate-out-20261128/build-audit-fix-standard.log`，无新警告） |
| PC `rincast-streamer` Release 重建 | **PASS**（0 error） |
| `rincast-streamer-tests` | **PASS**（`ALL STREAMER TESTS PASSED`） |
| `test-setting-intents.mjs`（覆盖 index.html 结构） | **PASS** |
| `test-generation-contracts.py` | **PASS** |

## 4. 需要用户拍板才能动的大项（审计 P0-P1 余量）

| 项 | 为什么没直接做 | 我的建议 |
|---|---|---|
| **Win32 外壳 + 安装器多语言**（P0） | 纯增量 feature；且审计自己也把"工作树多任务未拆 commit"列为 P0——现在再叠大 feature 会更难拆 | **先拆 commit 再做**。壳层部分（托盘 5 项 + 气泡 + 2 个弹窗 ≈ 10 条字符串 × en/zh-CN/zh-TW，按 `GetUserDefaultUILanguage` 自适应）改动收敛在 main.cpp，拆分后可单独一笔；安装器（setup.cpp）是独立程序，单独一笔 |
| **`foveaDebug`/`compatPlainOpenXr` 收进开发者模式**（P0） | 是 UI 信息架构产品决策（连续点版本号 5 次解锁？独立折叠区？），且 screens.cpp 是进行中的 UI/foveation 脏改动的核心文件，不宜由我代做布局 | 设计定稿后由 UI 工作流一并处理；`compatPlainOpenXr` 是兼容性逃生门，建议隐藏但不删除 |
| **三端参数口径统一**（P1） | 需要先定**权威值**：以 PC 后端钳制为准？则要决策 `foveaSize` 是否放开 0.10-0.20（头显端收紧到 0.20 可能有性能理由）、桌面码率 UI 是否放开到 200 | 建议方向：共享常量进 `shared/include/rc/`（审计建议正确），但数值取舍请拍板；定了我半小时内改完三端 |
| **仓库根目录文档归档 / `dist/` 清理**（P0） | 移动/删除文件需确认——这些交接文档是你正在用的工作材料 | 我可以把 15+ 份历史文档移入 `docs/archive/`（不删）；`dist/` 旧包建议确认后整目录清空（构建脚本可重建） |
| **正式签名**（P0） | 需要你的 Android keystore 与 Windows 代码签名证书，我无法代办 | 提供证书路径/环境变量后，我把 `assembleStandardRelease` + 签名接入 `scripts/build-all.ps1` |
| **工作树拆分 commit**（P0） | 红线：未经要求不 commit；且应先完成真机端到端验证 | 真机验证通过后我按 4 笔拆：`v5 安全补丁` / `头显日志采集与全开关日志` / `审核加固修复` / `UI 与注视点（你既有的）`；`main.cpp+index.html` 的本轮修复并入相应笔或单独一笔 |
| 诊断包导出 / 版本检查 / 单测补齐 / 滚动条与摘要（P1-P2） | 均为新 feature，量级不小 | 排在 commit 拆分之后，按审计第六节顺序推进 |

## 5. 给下一个 AI 的提示

- 本轮改动文件：`pc/streamer/src/main.cpp`、`pc/streamer/ui/index.html`、`headset/.../app/app.cpp`（探针门控，注意 `#ifndef NDEBUG` 配对）。
- 排查异常栈时记得设 `RINCAST_DIAG_THROW_STACK=1`，别以为诊断没了。
- 参数口径统一动手前，先看本文第 4 节表——数值没定不要擅自选。
