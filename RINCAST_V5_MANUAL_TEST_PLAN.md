# RinCast v5 安全/稳定性补丁手工验收文档

- 日期：2026-11-28
- 仓库：`C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast`
- 补丁：`C:\Users\wzy\Downloads\rincast2_security_stability_audit_fixes_v5.patch`
- 补丁 SHA-256：`2d0cfda2338ecfb569d942109bc0a87b53c8ecc5640583063d479798ac93cde9`
- 基线提交：`a6c10063dd0c8e0285b75c33db4e1d56b8f29974`（`main`）
- 对应复核报告：`RINCAST_SECURITY_STABILITY_PATCH_V5_REVIEW.md`
- 本次测试包目录：`C:\Users\wzy\Desktop\RinCast-v5-test-20261128`
- PC 安装包：`RinCast-2.0.0-v5-Setup.exe`
- Standard APK：`RinCast-2.0.0-v5-standard.apk`

## 0. 先明确验收边界

v5 不是“保证无 bug”的版本。当前状态是：

- Go 测试、100 次导出测试、并发压力、契约测试、PC 核心测试已通过。
- Android Standard 已构建通过；Quest1 曾卡在 CMake configure，属于环境阻塞，不是已通过的构建项。
- WDK 音频驱动、OpenXR compositor 空帧路径、真实浏览器、真机音频、EXE 安装运行尚未验证。
- 6.3 的 `UpdateUserName` 语义已确认（2026-11-28）：正式采用“改名不注销会话”，`UpdateUserName` 不递增 `TokenVersion`；v5 实现符合该口径，无需改实现。

本文件把结果分成三类：

- **PASS**：实际执行并得到预期结果。
- **FAIL**：实际执行但结果不符合预期。
- **BLOCKED / NOT RUN**：环境、设备、权限或时间不足，未执行或未完成；不能写成 PASS。

## 1. 测试信息记录

先复制下表到测试记录中，完成后填好。

| 项目 | 记录 |
|---|---|
| 测试人 |  |
| 测试时间 |  |
| Windows 版本 |  |
| CPU / GPU / 驱动 |  |
| 头显型号 / 系统版本 |  |
| 网络方式（有线 / 5 GHz / 2.4 GHz） |  |
| 服务端地址 |  |
| 服务端版本 / 提交 |  |
| PC 安装包路径 / 版本 |  |
| APK 路径 / 版本 |  |
| 是否使用测试账号 |  |
| 证据目录 |  |

建议证据目录：

```text
C:\Users\wzy\Desktop\RinCast-v5-test-evidence-2026-11-28\
```

每个用例保存：截图、日志、复现步骤、实际结果、预期结果。

## 2. 测试前安全准备

### 2.1 必须遵守

- 不要用主账号测试 `DELETE /me`、改密、注销全部设备。
- 不要自动运行或安装 PC EXE；由你手动双击安装。
- 安装驱动前确认有系统还原点或回滚方式。
- 不要把服务端暴露到公网。
- 不要提交或推送代码；本测试只改本地工作树。
- 当前产品树有未提交的 UI/foveation 改动，不要直接 `reset --hard`、`clean -fd` 或随意 stash。

### 2.2 备份

至少备份：

- 服务端数据库和配置目录。
- PC 端设置文件。
- 头显 APK 的当前版本或卸载前安装包。
- 当前未提交改动：

```bash
cd "/c/Users/wzy/.zcode/workspace/draft-f4c11c48-5ad3-4301-ac42-79f775847197/RinCast"
git status --short > /c/Users/wzy/Desktop/rincast-status-before-v5.txt
git diff --binary > /c/Users/wzy/Desktop/rincast-tracked-changes-before-v5.patch
```

### 2.3 创建测试分支并应用 v5

在 Git Bash 中执行：

```bash
REPO="/c/Users/wzy/.zcode/workspace/draft-f4c11c48-5ad3-4301-ac42-79f775847197/RinCast"
PATCH="/c/Users/wzy/Downloads/rincast2_security_stability_audit_fixes_v5.patch"

cd "$REPO"
sha256sum "$PATCH"
git switch -c test/v5-security-stability-20261128
git apply --check "$PATCH"
git apply "$PATCH"
git diff --check
```

`sha256sum` 必须得到：

```text
2d0cfda2338ecfb569d942109bc0a87b53c8ecc5640583063d479798ac93cde9
```

预期：

- `git apply --check` 无输出，退出码 0。
- `git apply` 无冲突。
- `git diff --check` 无空白错误。

如果失败，先保存 `git status` 和完整输出，不要强行覆盖文件。

## 3. 阶段 A：自动门禁（先跑，最快发现回归）

### A1. Go 服务端

```bash
cd "$REPO/server"
go version
go test -count=1 ./...
go test -run '^TestExportAccount$' -count=100 ./...
go vet ./...
```

如果系统没有 Go，可复用审查环境中的便携 Go：

```bash
GOROOT="$REPO/build/v3-review-sandbox-2026-11-28/build/portable-go/go"
cd "$REPO/server"
"$GOROOT/bin/go.exe" test -count=1 ./...
"$GOROOT/bin/go.exe" test -run '^TestExportAccount$' -count=100 ./...
"$GOROOT/bin/go.exe" vet ./...
```

预期：

- 三条命令全部退出码 0。
- `TestExportAccount` 连续 100 次无失败。
- `go vet` 无输出。

### A2. Python 契约测试

```bash
cd "$REPO"
python tools/test-generation-contracts.py --self-test
python tools/test-decoder-contracts.py
python tools/test-i18n-integrity.py
python tools/test-pc-video-settings.py
python tools/test-thumbstick-contracts.py
```

预期：

- generation：148 + 9 + 6 = 163 个注入回归全部被拦截。
- decoder：4 个注入回归被拦截。
- i18n：覆盖率 100%。
- PC video settings：5/5。
- thumbstick：17/17。

### A3. WebUI 静态与桩测试

```bash
cd "$REPO"
node --check pc/streamer/ui/app.js
node --check pc/streamer/ui/i18n.js
node tools/test-setting-intents.mjs
```

预期：

- 两条 `node --check` 无输出。
- setting-intents 输出 `"status": "PASS"`，26 项通过。

### A4. 已知基线问题：`test-setting-sync.py`

原样运行可能在 `tools/test-setting-sync.py:306` 失败：

```text
assert set(re.findall(r'changed\.contains\("(\w+)"\)', expression)) == keys
AssertionError
```

原因：脚本只提取 `bool/int/std::string`，漏掉 `float` 类型的 `foveaSize`、`foveaPeriphery`。当前产品树、v4、v5 都会失败，**不是 v5 回归**。

处理方式：

- 记录为 `KNOWN BASELINE FAIL`。
- 不要为了让它变绿而修改产品源码。
- 审查环境中把类型集合临时放宽为 `bool|int|float|std::string` 后，完整 CPU harness 已通过。

### A5. PC 构建与核心测试

关闭正在运行的 `RinCast Streamer.exe`，否则两个时序敏感测试会按设计跳过。

```bash
cd "$REPO"
cmake -S pc -B build/pc -G "Visual Studio 17 2022" -A x64
cmake --build build/pc --config Release
./build/pc/bin/Release/rincast-core-tests.exe
```

预期：

- CMake 配置成功。
- Release 全量构建成功。
- 核心测试最后输出 `ALL TESTS PASSED`。
- 如果输出 2 个 `SKIP`，检查是否因为 Streamer 正在运行；关闭后重跑。

### A6. Android 构建

先构建 Standard：

```bash
cd "$REPO/headset"
export JAVA_HOME="C:/Program Files/Eclipse Adoptium/jdk-17.0.20.8-hotspot"
export ANDROID_HOME="C:/Android/Sdk"
./gradlew --no-daemon :app:assembleStandardDebug --console=plain
```

本机 Android Studio 自带 JBR 是 JDK 25，会导致 Gradle 8.13 的 `configureCMakeDebug` 失败；必须使用 JDK 17。

预期 APK：

```text
headset/app/build/outputs/apk/standard/debug/app-standard-debug.apk
```

再构建 Quest1：

```bash
./gradlew --no-daemon :app:assembleQuest1Debug --console=plain
```

如果 Quest1 在 CMake configure 阶段超过 10 分钟无输出、无 `clang/ninja` 子进程，记录为 `BLOCKED`，不要记为 PASS，也不要直接认定源码编译失败。保存 Gradle 日志和进程状态。

### A7. 生成新的 PC 安装包

在 PowerShell 中执行：

```powershell
cd C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast
.\scripts\build-all.ps1 -Config Release -Skip headset,server,audio -Package -DebugApk
```

说明：

- 只重建并打包 PC 端，跳过已经单独构建的 APK、服务端和音频驱动。
- 产物：`dist\RinCast-<version>-Setup.exe`。
- 该包不包含音频驱动；音频驱动需要单独构建、签名和安装。
- 不要使用旧的 `dist` 安装包代替本次 v5 构建产物。

## 4. 阶段 B：安装与基础连接

### B1. 安装 APK

Quest 2/3/Pro/3S 和其他受支持设备安装 Standard；Quest 1 必须安装 Quest1 版本。

```bash
"C:/Android/Sdk/platform-tools/adb.exe" devices -l
"C:/Android/Sdk/platform-tools/adb.exe" install -r "$REPO/headset/app/build/outputs/apk/standard/debug/app-standard-debug.apk"
```

Quest 1 使用：

```bash
"C:/Android/Sdk/platform-tools/adb.exe" install -r "$REPO/headset/app/build/outputs/apk/quest1/debug/app-quest1-debug.apk"
```

预期：

- 设备在线。
- 安装输出 `Success`。
- 包名为 `app.rincast.vr`。
- 头显端能启动、登录、看到 PC 列表。

如果连接了多台设备，给 `adb` 命令加 `-s <serial>`，避免装错设备。

如果提示签名不一致，不要直接卸载主设备上的正式版本。先确认旧 APK 的签名来源；只有测试设备且已备份数据时，才考虑卸载后重装。Standard 与 Quest1 使用同一包名和版本号，可互相覆盖安装。

可检查已安装版本：

```powershell
adb -s <serial> shell dumpsys package app.rincast.vr | findstr versionName
```

### B2. 手动安装 PC EXE

由你手动运行安装包。安装时分别验证：

1. 空目录：允许安装。
2. 非空且没有 `.rincast-install` 的目录：应拒绝。
3. 已有合法安装目录（带 `.rincast-install`）：允许升级。

不要自动运行安装脚本，不要覆盖重要目录。

### B3. 基础串流

先启动一个隔离的测试服务端，不要使用生产数据库：

```bash
cd "$REPO/server"
mkdir -p ../build/v5-server
go build -o ../build/v5-server/rincast-server.exe .
../build/v5-server/rincast-server.exe \
  -http 127.0.0.1:8080 \
  -udp :38720 \
  -data ../build/v5-server-data \
  -public-url http://127.0.0.1:8080 \
  -rendezvous-host localhost
```

如果系统没有 Go，把 `go build` 换成：

```bash
"$REPO/build/v3-review-sandbox-2026-11-28/build/portable-go/go/bin/go.exe" \
  build -o ../build/v5-server/rincast-server.exe .
```

如果头显通过局域网连接，把上面的 `127.0.0.1` 换成 PC 的局域网 IP，并在 PC Streamer 和头显端填写同一个 `http://<局域网IP>:8080`。需要放行 TCP 8080 和 UDP 38720。

预期启动日志包含：

```text
RinCast server: http 127.0.0.1:8080, udp [::]:38720, public http://127.0.0.1:8080
```

实际地址以日志为准。然后：

1. 在浏览器打开服务端页面，注册一个测试账号。
2. 启动 PC Streamer 并登录测试账号。
3. 启动头显端并登录同一账号。
4. 在 PC 端审批头显设备。
5. 连接并播放视频至少 5 分钟。

预期：

- PC token 可以执行设备 lookup/approve。
- headset token 不能执行账户管理。
- 画面、音频、手柄、追踪基本正常。
- 断开重连后能恢复。

## 5. 阶段 C：服务端安全与会话语义

> 以下请求使用测试账号。把 `<SERVER>` 替换为实际服务端地址，例如 `http://127.0.0.1:8080`。

先登录获得各类 token。响应 JSON 中的 `accessToken` 和 `refreshToken` 只保存在本地测试记录中，不要发到聊天或公开仓库。

```bash
# Web token
curl -s "<SERVER>/api/v1/auth/login" \
  -H "Content-Type: application/json" \
  -d '{"email":"<TEST_EMAIL>","password":"<TEST_PASSWORD>","deviceKind":"web"}'

# PC token
curl -s "<SERVER>/api/v1/auth/login" \
  -H "Content-Type: application/json" \
  -d '{"email":"<TEST_EMAIL>","password":"<TEST_PASSWORD>","deviceKind":"pc","deviceId":"pc-test-1","deviceName":"Test PC"}'

# Headset token
curl -s "<SERVER>/api/v1/auth/login" \
  -H "Content-Type: application/json" \
  -d '{"email":"<TEST_EMAIL>","password":"<TEST_PASSWORD>","deviceKind":"headset","deviceId":"hs-test-1","deviceName":"Test Headset"}'
```

如果系统安装了 `jq`，可以直接提取：

```bash
curl -s "<SERVER>/api/v1/auth/login" \
  -H "Content-Type: application/json" \
  -d '{"email":"<TEST_EMAIL>","password":"<TEST_PASSWORD>","deviceKind":"web"}' \
  | jq -r .accessToken
```

### C1. PC token 审批权限（6.1）

使用 PC 登录得到的 access token：

```bash
curl -i "<SERVER>/api/v1/device/lookup?code=<DEVICE_CODE>" \
  -H "Authorization: Bearer <PC_ACCESS_TOKEN>"
```

预期：允许访问，不返回 403。`<DEVICE_CODE>` 过期或不存在时可以返回 404，但不能返回 403。

在 PC 端实际审批一个 headset，预期成功。

### C2. PC token 账户管理权限（v3 回归防护）

使用同一个 PC token 分别请求：

```bash
curl -i -X PATCH "<SERVER>/api/v1/me" \
  -H "Authorization: Bearer <PC_ACCESS_TOKEN>" \
  -H "Content-Type: application/json" \
  -d '{"name":"should-not-work"}'

curl -i "<SERVER>/api/v1/me/export" \
  -H "Authorization: Bearer <PC_ACCESS_TOKEN>"

curl -i -X DELETE "<SERVER>/api/v1/pcs/<PC_ID>" \
  -H "Authorization: Bearer <PC_ACCESS_TOKEN>"

curl -i -X DELETE "<SERVER>/api/v1/headsets/<HEADSET_ID>" \
  -H "Authorization: Bearer <PC_ACCESS_TOKEN>"

curl -i -X POST "<SERVER>/api/v1/connect" \
  -H "Authorization: Bearer <PC_ACCESS_TOKEN>" \
  -H "Content-Type: application/json" \
  -d '{"pcId":"<PC_ID>"}'

curl -i -X DELETE "<SERVER>/api/v1/me" \
  -H "Authorization: Bearer <PC_ACCESS_TOKEN>" \
  -H "Content-Type: application/json" \
  -d '{"password":"<TEST_PASSWORD>"}'
```

预期：以上均返回 403。`DELETE /me` 建议最后再测，或使用第二个测试账号。

### C3. headset token 权限

使用 headset 登录得到的 access token 请求：

- `PATCH /me`、`DELETE /me`、`GET /me/export`。
- `GET /device/lookup`、`POST /device/approve`。
- `DELETE /pcs/{id}`、`DELETE /headsets/{id}`。

预期：以上均返回 403。`GET /me`、`POST /connect`、必要查询和遥测应允许。

### C4. web token 权限

使用 web 登录得到的 access token 执行：

- `PATCH /me` 改名。
- `GET /me/export`。
- 删除一个测试 PC/headset。

预期：允许操作。

### C5. refresh token 轮换（6.3）

1. 登录并获得 `refreshToken`。
2. 调用 `/api/v1/auth/refresh`，获得新 access/refresh token。
3. 再次使用旧 refresh token 调用 refresh。

```bash
curl -i -X POST "<SERVER>/api/v1/auth/refresh" \
  -H "Content-Type: application/json" \
  -d '{"refreshToken":"<OLD_REFRESH_TOKEN>"}'
```

预期：

- 第一次返回 200，并返回新的 `accessToken`、`refreshToken`。
- 第二次使用旧 token 返回 401。
- 新 refresh token 可继续使用。

### C6. 改密撤销会话（6.3）

1. 用同一账号登录两个设备：A、B。
2. 在 A 上修改密码：

```bash
curl -i -X PATCH "<SERVER>/api/v1/me" \
  -H "Authorization: Bearer <WEB_ACCESS_TOKEN_A>" \
  -H "Content-Type: application/json" \
  -d '{"currentPassword":"<OLD_PASSWORD>","newPassword":"<NEW_STRONG_PASSWORD>"}'
```

3. 使用 B 的旧 access token 调用 `GET /me`。
4. 使用 B 的旧 refresh token 调用 refresh。

预期：

- 改密请求返回 200。
- A 的 refresh token 仍可换取新 access token。
- B 的旧 access token 返回 401。
- B 的旧 refresh token 失败。

### C7. 改名的会话语义（6.3 待确认项）

1. 使用 web token 调用 `PATCH /me`，只修改 `name`：

```bash
curl -i -X PATCH "<SERVER>/api/v1/me" \
  -H "Authorization: Bearer <WEB_ACCESS_TOKEN>" \
  -H "Content-Type: application/json" \
  -d '{"name":"Renamed Test User"}'
```

2. 使用改名前的旧 access token 调用 `GET /me`。
3. 使用改名前的 refresh token 调用 refresh。

v5 当前预期：

- 旧 access token 仍返回 200。
- 旧 refresh token 仍可使用。
- 会话不被注销。

如果产品要求“改名后旧 token 失效”，则此项为 **FAIL / 需求未完成**，不是测试环境问题。

### C8. 导出账户数据

使用 web token 调用 `GET /me/export`，检查：

- 不包含密码哈希。
- 不包含 refresh token 明文或其 SHA-256。
- 不包含 sessionId。
- PC、headset、session 列表完整。
- 空账户导出为空列表，不是 `null`。

## 6. 阶段 D：PC / WebUI / foveation

### D1. 重置校准失败反馈（7.1）

1. 停止服务端或让 PC 无法连接服务端。
2. 在 WebUI 点击重置校准。
3. 观察页面提示。

预期：出现明确错误提示，不静默无反应。

4. 恢复服务端，再重试一次。

预期：可以恢复并成功完成。

### D2. 注视点状态徽章（7.2）

依次切换：

- foveated encoding 开 / 关。
- `encodeScale` 小于 1 / 等于 1 / 大于 1。
- 外接眼追开 / 关。

预期：徽章状态与后端 `headsetFoveaEffective` 一致，不只由前端缩放值猜测。

### D3. 设置同步与重启风暴

快速连续修改：

- codec。
- 码率。
- foveated encoding。
- `foveaSize` / `foveaPeriphery`。
- `encodeScalePct`。

预期：

- 不崩溃。
- 不出现无限重启。
- 最终设置与最后一次操作一致。
- 日志中没有持续重复的 restart 风暴。

### D4. Foveation 目视验收

1. 打开 foveated encoding。
2. 让视线依次看向画面中心、四角、边缘。
3. 观察中心清晰度与边缘压缩伪影。
4. 调整 `foveaSize`、`foveaPeriphery`。
5. 将 `foveaSize = 0.0f` 和 `foveaPeriphery = 0.0f` 设为 Auto 语义再测一次。

预期：

- 注视点附近更清晰，边缘允许更软。
- 不出现左右眼接缝、黑边、拉伸或闪烁。
- Auto 档不会被误当成“完全关闭”。
- 外接眼追开启/关闭时状态正确。

### D5. RunAsync 关闭稳定性（6.2）

重复 10 次：

1. 触发会使用异步任务的操作。
2. 立即关闭 Streamer。
3. 观察是否崩溃、卡死或残留进程。

预期：

- 进程能退出。
- 不崩溃。
- 不出现线程句柄持续增长。
- 下一次启动正常。

## 7. 阶段 E：头显端与长时间稳定性

### E1. 基础功能回归

至少各运行 5 分钟：

- 视频播放。
- 手柄摇杆。
- 校准。
- 帧生成（如设备支持）。
- 音频播放。

预期：无黑屏、无花屏、无持续漂移、无音频爆音。

### E2. OpenXR `viewsValid == false`（6.4）

如果运行环境能稳定复现 tracking/views 无效：

1. 开始串流。
2. 按设备安全方式遮挡镜片或移除头显，使 views 无效。
3. 观察是否崩溃、黑屏卡死或无法恢复。
4. 恢复佩戴/追踪。

预期：跳过无效帧渲染，不提交空 projection layer；恢复后能继续。

如果无法安全复现，记录 `NOT RUN`，不要伪造结果。

### E3. 30 分钟稳定性

连续运行 30 分钟，期间执行：

1. 正常观看 10 分钟。
2. 拔插一次网线或切换 Wi-Fi。
3. 断开重连一次。
4. 让 PC 休眠 5 分钟后唤醒。
5. 让头显息屏 2 分钟后唤醒。
6. 重启一次服务端并观察重连。

预期：

- 不崩溃。
- 网络恢复后能重连。
- 休眠唤醒后音画可恢复。
- 无持续内存/句柄暴涨。
- 无持续日志错误风暴。

### E4. 音频长休眠（7.4，可选但建议）

1. 播放持续音频。
2. PC 休眠 10 分钟。
3. 唤醒后继续播放。

预期：

- 音频继续或可恢复。
- 无位置回绕、爆音、假死。
- 长时间累计位置不正确导致溢出的现象。

注意：音频驱动相关测试只在你手动安装驱动且准备好回滚时执行。

## 8. 阶段 F：安装与卸载回归

### F1. 安装目录保护（7.3）

准备三个目录：

```text
C:\RinCast-test-empty
C:\RinCast-test-nonempty
C:\RinCast-test-existing
```

- `empty`：空目录，预期允许安装。
- `nonempty`：放入一个无关文件，预期拒绝安装。
- `existing`：先在一个空目录完成一次合法安装，确认生成 `.rincast-install`，然后再次运行安装程序，预期允许升级。

不要手动伪造 `.rincast-install` 来测试非空目录保护；那会绕过你真正要验证的边界。

### F2. 卸载

手动运行卸载程序，检查：

- 程序文件被移除。
- 安装标记被清理。
- 不误删安装目录外的用户文件。
- 默认卸载会删除 `%LOCALAPPDATA%\RinCast` 设置；只有显式使用 `--keep-settings` 时才保留。

## 9. 证据记录模板

每个用例复制下面格式：

```text
用例 ID：
测试时间：
测试人：
环境：
前置条件：
操作步骤：
实际结果：
预期结果：
结论：PASS / FAIL / BLOCKED / NOT RUN
证据路径：
日志关键行：
是否需要复测：
```

建议最低证据集：

- `git status` 和补丁应用输出。
- Go 测试完整输出。
- Python/Node 测试完整输出。
- PC 构建日志。
- Android 构建日志和 APK 路径。
- 安装过程截图。
- 服务端日志。
- Streamer 日志。
- 头显 logcat（如需要）。
- 30 分钟稳定性记录。

常用路径：

```text
PC 日志：%LOCALAPPDATA%\RinCast\logs\streamer.log
PC 上一份日志：%LOCALAPPDATA%\RinCast\logs\streamer.previous.log
头显设置：/data/user/0/app.rincast.vr/files/settings.json
```

一键收集 PC 日志和头显 logcat：

```text
C:\Users\wzy\.zcode\workspace\draft-f4c11c48-5ad3-4301-ac42-79f775847197\RinCast\tools\diagnostics\capture\collect-logs.bat
```

运行前确保 `adb` 在 `PATH` 中，且头显已连接。输出目录：

```text
<仓库>\CAPTURE-DATA\<时间戳>\
```

只检查头显 RinCast 日志：

```bash
"C:/Android/Sdk/platform-tools/adb.exe" logcat -d -s RinCast
```

## 10. 通过标准

### 必须全部 PASS 才能进入合并候选

- A1–A3 自动门禁。
- A5 PC 构建与核心测试。
- B1 APK 安装。
- B3 基础串流。
- C1–C6 服务端权限、轮换、改密。
- C8 导出敏感信息检查。
- D1–D5 PC/WebUI/foveation 基本验收。
- E1 基础功能回归。
- E3 30 分钟稳定性。
- F1 安装目录保护。

### 需要明确接受或修正

- C7 改名的会话语义。
- A6 Quest1 构建环境阻塞。
- E2 OpenXR 空帧真机复现。
- E4 音频驱动长休眠。

### 直接判 FAIL 的情况

- PC token 能导出账户、删除账户、删除设备或调用 `/connect`。
- headset token 能执行账户管理。
- 旧 refresh token 轮换后仍可使用。
- 改密后其他会话仍有效。
- 导出包含密码哈希、refresh token 或 sessionId。
- 连续崩溃、黑屏卡死、重启风暴。
- 安装脚本覆盖非空未标记目录。
- 30 分钟内出现可复现的严重回归。

## 11. 回滚步骤

1. 停止服务端、Streamer 和头显端。
2. 恢复服务端数据库和配置备份。
3. 手动卸载测试版 PC 程序、测试驱动和测试 APK。
4. 如需恢复源码：

```bash
cd "$REPO"
git status --short
```

如果只是撤销 v5 补丁且工作树没有新增冲突：

```bash
git apply --reverse "/c/Users/wzy/Downloads/rincast2_security_stability_audit_fixes_v5.patch"
```

如果工作树已被测试过程修改，先保存改动，再决定是否回退；不要直接执行 `git reset --hard`。

5. 记录回滚结果和遗留文件。

## 12. 最小测试路径（时间紧张时）

如果只能测 30–45 分钟，按这个顺序：

1. A1 Go 测试 + `TestExportAccount -count=100`。
2. A2 Python 契约测试。
3. A5 PC 构建与核心测试。
4. A7 生成并手动安装新的 PC Setup。
5. B1 安装 Standard APK。
6. B3 基础串流 5 分钟。
7. C2 PC token 账户管理必须 403。
8. C5 refresh 轮换。
9. C6 改密撤销其他会话。
10. C7 改名会话语义。
11. D3 设置同步 + D4 foveation 目视。
12. E3 30 分钟稳定性。
13. 保存证据并记录所有 BLOCKED 项。
