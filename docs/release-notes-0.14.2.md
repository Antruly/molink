# moLink 0.14.2 发布说明（稳定版补丁：多端同步）

> 状态：已发布。tag `v0.14.2`，2026-12-23 发布；基于 0.14.1。资产 12 项（Linux deb/rpm/AppImage、
> Windows x64 四个、Win7 x86 三个、Android APK），不含 macOS `.dmg`。

## 本版内容：native / host / 安卓 全面同步 0.14.x 观看端行为

- **Windows 原生客户端（`shell/windows`，native 安装包与 moLink Host host-only 包共用）**：
  - 平铺 `tile_clock` 补格请求改为与 Web 端一致的最优合并 DP（guillotine 分割，blob=1、cell=1），
    去掉 64 个矩形上限；仍每秒最多一次、静态屏不发请求、不请求关键帧。
  - 空关键帧心跳不再清空上一幅画面（无画面=等待）；已连接且连续 ≥5s 无新画面时在画面左下角叠加
    半透明水印「对方采样性能过低，建议降低画质或帧率」，收到新帧立即消失，不改连接状态、不弹错、
    不触发重连（核对无「无帧超时即断开」逻辑，断线仍走既有 reconnect_policy）。
  - `applied_cells_` 读写加锁；纯逻辑抽出 `tile_repair.h` / `slow_frame_watch.h` 并加单测。
- **host 版本（moLinkHost host-only 包）**：与 native 共用 `shell/windows` 代码与核心/前端，本版随
  tag 重打包（`host-only.iss` 与 `build-host-only.ps1` 版本 0.14.2；host 页面版本号读核心 `/api/device`）。
- **Android 原生 Compose 客户端（`mobile/android-native`）**：
  - 版本从 0.12.137 同步到 0.14.2（versionCode 14002），并纳入 `tools/check-version-sources.sh` 版本门禁。
  - 新增 `tile_clock(0x15)` 解析与 `TileClockRepair`：逐格 applied 时间戳、1s 过期判定、最优合并 DP、
    `request-tiles`（无 64 上限、每秒最多一次、无关键帧）；平铺帧应用后逐格更新。
  - 观看端 ≥5s 无新帧显示 `对方采样性能过低，建议降低画质或帧率` 水印（`SlowFrameWatermark`），
    新帧到达消失；等待语义核对为空帧只等待不报错不重连。
- **Android WebView 壳（`mobile/android`）**：APK 0.14.2，界面来自核心内置的同一份 Web 前端（已含
  0.14.x 新行为与状态卡诊断）。

## 验证

- 后端单测：`ctest` 全部通过（含新增 `native_tile_repair` 7586 checks / `native_slow_frame_watch` 24 checks，
  `ctest -R` 2/2 passed）；`tools/check-version-sources.sh` → `version sources agree: 0.14.2`。
- Android 原生：`./gradlew --offline :app:testDebugUnitTest` → `BUILD SUCCESSFUL`，
  `TileClockRepairTest tests=6 failures=0 errors=0`。
- `Release Desktop`（tag `v0.14.2`）产出 Linux / Windows / Win7 x86 / Android 资产，macOS 按计划跳过。
- 未验证：Windows GUI 代码（`ui_kit_demo.cpp`/`session_client.cpp`）无法在 Linux 编译，改动按现有
  helper 签名逐项核对但未在 Windows 实编；Android 无设备/模拟器，补格网络往返与水印渲染未真机验证。
