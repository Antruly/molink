# 无人值守推进任务（供定时任务读取）

仓库：`/home/zwy/dev/molink-cc-window`，分支 `feat/android-native`。
每次运行只推进**一个具体步骤**，验证后提交，再报告。

## 环境

- JDK 17：`/home/zwy/.local/jdk`（`JAVA_HOME`）
- Android SDK：`/home/zwy/.local/android-sdk`（platform-tools、platforms;android-34、build-tools;34.0.0、emulator、system-images;android-34;google_apis;x86_64）
- 模拟器 AVD：`molink`；没在跑就 `emulator -avd molink -no-window -no-audio -no-snapshot -gpu swiftshader_indirect`
- 宿主 core：`127.0.0.1:40701`；日志 `journalctl --user -u molink-dev.service`
- 设备 ID：`adb devices` 为空时先启动模拟器

## 任务 A：Android 原生客户端

目录 `mobile/android-native`（Kotlin + Compose，包名 `com.molink.app`，
签名 `keystore/molink-release.jks`，版本号 `app/version-code.txt` 自增）。

按顺序推进，做到哪写到哪：

1. WebSocket 连接宿主：握手字段照 `frontend/src/lib/client.ts` 的 `hello` / `welcome`，
   URL `/ws/session?token=...`，token 从 `/api/device` 取；会话页显示“连接中/已连接/错误”状态。
2. 接收 tile 帧并按 MOLK 帧头解包，渲染到 Compose Canvas（先支持 BGRA，后 deflate）；
   指针事件转成 `move` / `button` 输入发回宿主。
3. MediaCodec 硬解 VP9/H.264，替换 Canvas 路径；tile 路径保留给静态画面。
4. 键盘只在工具条按钮或宿主文本焦点事件时呼出；点画面绝不出键盘。
5. 双指滚动、长按右键、双指捏合本地缩放（缩放后指针映射同步换算）。
6. 断线重连、最近主机持久化、文件传输。

每步验收：`./gradlew assembleDebug` 成功 → `adb install -r` → 启动 → `adb exec-out screencap` 截图。

## 任务 B：桌面端遗留

- 拖动从左上往右下会断：抓 `journalctl --user -u molink-dev.service` 的
  `input.drag`、`stream on`、`capture mode` 时间线，确认是切流空档还是按钮丢失。
- 多编码器：见 `docs/multi-encoder.md`，缺 supervisor 并集与双客户端实测。

## 纪律

- 只用 `zhuweiye <61441059+Antruly@users.noreply.github.com>` 提交；文案不出现 AI/工具名。
- 不编造：没验证就写“未验证”。
- 只提交能编译的改动；push 遇到 `cannot lock ref` 就推到新分支名并说明。
