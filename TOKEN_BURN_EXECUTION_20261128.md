# TOKEN_BURN_ROADMAP 执行记录（2026-11-28 晚）

- **执行者**：ZCode（本会话），按 `TOKEN_BURN_ROADMAP_20261128.md` 顺序执行
- **仓库**：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`，分支 `v5-merge-test`
- **红线遵守**：协议冻结未动（`kProtocolVersion == 3`）；未动 `queue_guard.h`/`ClassifyBottleneck`；未启动 EXE、未装 APK、未动 `main`、未 push
- **结果总览：任务包 1-3 已完成并各自成笔提交（4 笔）；任务包 4-8 本轮未执行（NOT RUN），见第 5 节**

---

## 1. 任务包 1：回归修复收尾 + 防漂移门禁 ✅ `ec3978f`

- 上轮 `40fee1e` 已完成滑块回退与注视点钳制；本笔补齐**码率钳制**（`ApplyClientInfo` 中 `vrBitrateMbps`/`desktopBitrateMbps` 原硬编码 `10/500`、`5/200` → `rc::bounds`）。
- 新增 `tools/test-bounds-sync.py`：解析 `settings_bounds.h` 常量与 `index.html` 滑块属性，校验普通滑块 `min/max == bounds`、`pct-auto` 滑块 `min == data-auto-floor == k*Min − step` 且 `max == k*Max`、`step == 0.05`——pct-auto 约定从此有门禁兜底，不会再靠人肉同步。

## 2. 任务包 2：核心单测与安全回归 ✅ `1905ad2`

- **抽取**：`HmdLogText`/`HmdLogBoundary` 从头显 app.cpp 移入 `shared/include/rc/log_text.h`（新增 `SanitizeHmdLogRunId`：安全字母表 + ≤64 字节），头显端改用共享版本。
- **单测**（接入 `rincast-streamer-tests`，新增两个用例组，全部通过）：
  - 日志文本清洗：ASCII 透传、CJK/emoji 多字节保留、8KB 边界劈字符（边界函数返回"最后完整字符"位置）、过长编码/UTF-16 代理区/超 `U+10FFFF` 逐字节拒绝、截断 lead 不吞后字节、C0/DEL → `?`、空串。
  - run id 净化：`../../evil` 穿越 → 全 `_` 无穿越残留、64 字节通过 / 65 拒绝 / 空 reject。
  - 隐私：`PcSettingsForLog` 无 `trustedDevices/serverId/pcName/cloudUserName/cloudEmail/cloudUrl/settingsSchema/cloudRefreshTokenProtected`，**保留 `audioDevices`** 与功能开关；`SettingChanges` 对 bool/int/float/string 四类变更精确捕获、未变不列。
- **契约**：`test-setting-sync.py` 新增头显端隐私契约——omit 列表必须覆盖 9 个敏感键，且每个被 omit 的键必须真实存在于 `HeadsetSettings::ToJson`（拼错键 = 静默泄漏，此契约直接堵死）。
- 说明：`HandleHmdLog` 的文件系统路径（16MB 截断、重复 final）依赖 ClientSession 实例，本轮按路线图允许的"抽纯函数"路线测了净化/上限判定纯逻辑，集成路径仍归真机验收。

## 3. 任务包 3：壳层多语言 ✅（PC 部分）`1290174`

- `main.cpp`：托盘菜单（打开/断开/管理员重启/退出）、最小化气泡、WebView2 缺失弹窗、网络服务失败弹窗，全部按 `GetUserDefaultUILanguage()` 自适应 **en / zh-CN / zh-TW / ja**（繁体判定含 TW/HK/MO 子语言；产品名 "RinCast Streamer" 作标题不翻译）。
- **未做**：`pc/installer/setup/setup.cpp`（806 行）安装器本地化——留待独立任务包，见第 5 节。

## 4. 全量验证（每笔提交前按红线跑过）

| 检查项 | 结果 |
|---|---|
| PC `rincast-streamer` / `-tests` / `rincast-core-tests` Release 构建 | PASS（日志 `build-tasks-streamer.log`） |
| `rincast-streamer-tests`（含 3 组新用例） | PASS，`ALL STREAMER TESTS PASSED` |
| `rincast-core-tests` | PASS（`ALL TESTS PASSED (2 skipped)`） |
| Android Standard Debug 重建（头显接入 log_text.h） | PASS（`GRADLE-EXIT=0`，`build-tasks-standard.log`） |
| `test-bounds-sync.py`（新） | PASS |
| `test-setting-sync.py`（含新隐私契约） | PASS |
| `test-generation-contracts.py` / `test-pc-video-settings.py` / `test-setting-intents.mjs` | PASS / OK / PASS |

过程记录：本轮共触发 3 次编译失败与 3 次断言失败（`SUBLANG_CHINESE_MACAO` 旧 SDK 缺失 → 数值 0x05 加注释；两处 `rc/log_text.h` include 漏加；头显调用点漏 `rc::` 限定；测试期望值两处手误——边界断点位置、穿越字符串下划线数）。全部修复后全绿；失败均被门禁当场拦截，无一带病提交。

## 5. 任务包 4-8：本轮 NOT RUN（如实在此记录，未执行任何一项）

| 包 | 内容 | 状态 |
|---|---|---|
| 4 | MiniDump / 诊断包 zip / 生效配置摘要 + 恢复默认 | NOT RUN |
| 5 | 开发者模式收纳（连点 5 次解锁）、WebUI 视觉分层、头显滚动条 | NOT RUN |
| 6 | 插帧抗果冻、分片编码复核 | NOT RUN（需要专项 Spec 对照） |
| 7 | NVENC Intra-Refresh、延迟预测、眼/面捕抽象 | NOT RUN（中期演进） |
| 8 | Quest1 构建排查、docs/ARCHITECTURE 等同步、build-all 规范化 | NOT RUN（Quest1 需真机/工具链排查） |

## 6. 当前状态

- 分支 `v5-merge-test`：本轮新增 4 笔（`ec3978f` / `1905ad2` / `1290174` + 本文档），累计 13 笔，`main` 未动，未 push。
- 工作树无未提交的跟踪改动。
- 下一步建议顺序：包 4（运维能力）→ 包 3 余量（安装器 i18n）→ 包 5（开发者收纳需先定交互稿）→ 包 8 → 6/7。
