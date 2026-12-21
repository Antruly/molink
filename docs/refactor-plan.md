# moLink 跨平台重构方案

> 目标：一个共享核心 + 三端薄壳，Windows / macOS / Linux 功能对齐；协议、编码、传输、输入、剪贴板、文件、音频全部走同一条链路；质量指标可量化、可回归。

---

## 1. 现状与主要问题

| 问题 | 现状 | 影响 |
| --- | --- | --- |
| 三端各写一套 | Windows shell 用 Win32 + WebView2，Linux 用 Wayland portal + 自绘，macOS 尚缺完整实现 | 同一功能改三遍，行为不一致（如 NumLock、光标、颜色通道） |
| 采集/编码/传输耦合在 core 与 shell 之间 | `capture → encoder → session_controller → transport` 在同一进程，shell 只能通过 HTTP 局部控制 | 换编码器要重建会话、重连黑屏；平台差异侵入协议层 |
| 协议按需增长 | 消息类型分散在 `session_controller` / `api.cpp` / 前端 | 缺能力协商与版本化，新增通道（音频、终端、文件）靠补丁 |
| 输入语义按平台各写 | Windows 用 SendInput + NumLock 补偿，Linux 走 portal，macOS 无 | 跨平台行为不可比，问题只能在单端复现 |
| 缺少系统化验收 | 真机手测为主 | 回归靠记忆，版本号与构建产物容易错配 |

---

## 2. 目标架构

```
┌─────────────────────────── 客户端（Viewer） ───────────────────────────┐
│  UI 壳（Web / 原生薄壳）  ← 本地 IPC →  Viewer Core（C++）             │
└───────────────────────────────────────────────────────────────────────┘
                                   ▲
                     协议：单一连接、多通道复用
                                   ▼
┌─────────────────────────── 宿主（Host） ───────────────────────────────┐
│  Host Core（C++，无 UI）                                               │
│  ┌──────────┬──────────┬──────────┬──────────┬──────────┬──────────┐  │
│  │ capture  │ encoder  │  input   │ clipboard│  files   │  audio   │  │
│  └──────────┴──────────┴──────────┴──────────┴──────────┴──────────┘  │
│  platform/win32   platform/macos   platform/x11   platform/wayland     │
│  transport(ws/quic/udp) · session · auth · discovery · directory       │
└───────────────────────────────────────────────────────────────────────┘
```

### 2.1 分层

1. **platform 层**：唯一允许出现 `#ifdef` 的地方。每个平台实现同一组接口：
   - `screen_capture`（帧源：DXGI / ScreenCaptureKit / PipeWire+portal / XShm）
   - `input_injector`（SendInput / CGEvent / uinput+portal / XTest）
   - `clipboard`（文本、图片、文件列表）
   - `audio_capture`（WASAPI loopback / CoreAudio / PulseAudio）
   - `display_info`（分辨率、缩放、多屏、光标）
2. **media 层**：帧管线（采集 → 缩放/色度转换 → 编码器选择 → 打包 → 发送），与平台无关。
3. **session 层**：鉴权、能力协商、通道复用、背压、重连、统计。
4. **transport 层**：WebSocket（兼容旧客户端）+ QUIC/UDP（低延迟、抗丢包），同一套消息语义。
5. **shell 层**：只做 UI 与本地 IPC，不再直接碰采集和注入。

门禁：`tools/check-platform-branches.py` 在每个 PR 上跑。`platform/` 之外不允许按平台分叉的代码；按平台命名的编译单元（`windows_*`、`macos_*`、`x11_*`、`*_win`，构建时只编译本平台那一份）以及只包 `#include` / `static_assert` 的条件块不算分叉——它们改不了运行时行为。

### 2.2 核心接口（示意）

```cpp
struct platform_services {
  std::unique_ptr<screen_capture> capture;
  std::unique_ptr<input_injector> input;
  std::unique_ptr<clipboard_port> clipboard;
  std::unique_ptr<audio_capture> audio;
  display_layout display;
};

class session {
 public:
  virtual void start(const session_options&) = 0;
  virtual void apply(const stream_request&) = 0;   // 编码器/fps/码率，热切换不重建会话
  virtual void attach(viewer_channel&) = 0;
};
```

关键约束：**编码器常驻**。默认支持的所有编码器在会话建立时全部构建（仅有主/备之分），切换只改输出选择，不再销毁重建——这条已经在 0.12.x 里验证能消掉重连黑屏。

---

## 3. 协议设计

### 3.1 单一连接、多通道

```
hello        { version, intent, capabilities{video:{h264,vp9,av1},audio,clipboard,files,terminal} }
video.frame  { seq, codec, keyframe, tiles[], ts }
input.*      { pointer | key | text | touch }
clipboard.*  { text | image | files(offer/pull/chunk) }
files.*      { offer | accept | chunk | done }
audio.frame  { codec, seq, ts }
terminal.*   { open | data | resize | close }
control.*    { ping | stats | request_keyframe | set_quality }
```

- **版本化**：`version` 主版本不兼容即拒绝；次版本新增字段向后兼容（未知字段忽略）。
- **能力协商**：两端各报一次，交集决定可用编码器/通道；不再靠“试试看再回滚”。
- **背压**：每个通道独立窗口；视频按帧丢弃（丢旧保新），文件和终端不丢。
- **重连**：会话 ID + 恢复令牌，重连后只重发关键帧，不重建编码器。

### 3.2 传输选型

| 场景 | 传输 | 说明 |
| --- | --- | --- |
| 兼容 / 穿透代理 | WSS (WebSocket over TLS) | 现有实现，保留 |
| 低延迟同网 | QUIC（0-RTT 重连） | 视频/音频走不可靠数据报，控制走可靠流 |
| 极端 NAT | 中继 | 目录服务器转发，按字节计费/限速 |

丢包策略：视频用 FEC + 关键帧请求；音频用 PLC（丢包隐藏）；文件/终端用重传。

---

## 4. 跨平台抽象层清单

| 能力 | Windows | macOS | Linux (Wayland) | Linux (X11) |
| --- | --- | --- | --- | --- |
| 采集 | DXGI Desktop Duplication | ScreenCaptureKit | PipeWire + xdg-desktop-portal | XShm/XComposite |
| 输入 | SendInput（扫描码优先） | CGEvent | uinput（需权限）/ portal RemoteDesktop | XTest |
| 剪贴板 | Win32 + 文件列表 | NSPasteboard | wl_data_device | X11 selection |
| 音频 | WASAPI loopback | CoreAudio tap | PulseAudio monitor | PulseAudio monitor |
| 多屏 | EnumDisplayMonitors | NSScreen | wl_output | Xinerama |
| 光标 | 不画进画面（客户端本地绘制） | 同 | 同 | 同 |
| 锁屏/登录态 | 服务 + SAS | LaunchAgent | systemd --user | systemd --user |

统一约束（已经踩过的坑，写进接口契约）：
- 任何注入都不得改变宿主持久状态（NumLock/CapsLock 等），只在必要时做一次性补偿并在会话结束时恢复；
- 颜色通道一律在 platform 层归一化为 BGRA，编码层不再猜格式；
- 光标默认不进画面，由客户端本地绘制，避免一帧延迟。

---

## 5. 平台薄壳

| 平台 | 形态 | 说明 |
| --- | --- | --- |
| Windows | Win32 + WebView2（现有） | 保留，UI 复用 Web 前端；服务进程常驻 |
| Linux | 同上（WebView/浏览器） | 现有 |
| macOS | SwiftUI/AppKit 薄壳 + 同一 Web 前端 | 新增；只负责窗口、托盘、本地 IPC |
| 移动端 | Kotlin/Compose（Android） | 已完成基础；协议复用同一套消息 |

薄壳只做三件事：窗口与托盘、本地 IPC 客户端、更新检查。**不实现采集/注入**。

---

## 6. 质量目标（可验收）

| 指标 | 目标 | 测量方式 |
| --- | --- | --- |
| 首帧 | 局域网 ≤ 800 ms | 会话日志时间戳差 |
| 重连恢复 | ≤ 1.5 s，无黑屏 | 断网重连脚本 + 录屏 |
| 端到端延迟 | 同网 ≤ 60 ms（1080p60） | 画面内时间码比对 |
| 帧率 | 1080p ≥ 55 fps、4K ≥ 30 fps | 宿主统计 + 客户端 FPS |
| 丢包 3% | 可看、不卡死 | tc netem 注入 |
| 内存 | 宿主 4K60 ≤ 600 MB | 长稳 2 小时 |
| 崩溃 | 24h soak 0 崩溃 | 无人值守跑 |

测试矩阵：Windows 10/11、Windows 7 x86（兼容层）、macOS 13+、Ubuntu 24.04（Wayland/X11）、Mint 22。每项功能在矩阵上跑一遍，结果进 CI 报告。

---

## 7. Telegram 集成

用途：把“有人请求连接 / 会话异常 / 构建失败 / 发布完成”这类事件推到手机，并能在手机上批准或拒绝。

- **Bot**：Telegram Bot API（HTTPS 长轮询或 webhook）。仓库只存 bot token 的环境变量名，不落盘。
- **绑定**：设置页生成一次性绑定码，用户在 Telegram 里发给 bot 完成绑定（存 chat_id）。
- **事件**：
  - `access_request` → 带「允许 / 拒绝」按钮，点按即回写宿主；
  - `session_event`（断开、被踢、认证失败）；
  - `release/built`（CI 完成后推送资产链接）；
  - `alert`（服务掉线、端口被占）。
- **安全**：只处理绑定过的 chat_id；批准动作带一次性 nonce，过期作废；所有动作写审计日志。
- **开关**：默认关闭，逐事件类型可订阅；不发送画面与剪贴板内容。

---

## 8. 里程碑

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| M1（1–2 周） | platform 层抽接口，Windows/Linux 现有实现迁入；编码器常驻；协议加能力协商 | 现有功能不回退，重连 ≤1.5 s |
| M2（2–3 周） | QUIC 传输 + 通道复用 + 背压；文件/终端通道统一 | 3% 丢包下可看；文件传输与终端不再各自为政 |
| M3（2 周） | macOS 采集/注入/剪贴板 + 薄壳 | macOS 能作为宿主被控 |
| M4（1–2 周） | 音频通道、多屏、统计面板、Telegram 通知 | 矩阵测试通过，24h soak 无崩溃 |

每阶段结束打一个测试版（第三位递增），通过后再进正式版（第二位递增）。

**当前状态**：M1、M2 已收口，实现位置、门禁与实测数字见 `docs/m2-closeout.md`。
M3（macOS 采集/注入/剪贴板 + 薄壳）的平台层在 CI 的 `macos-core` job 里构建，
剪贴板有运行时冒烟；采集/注入的 TCC 授权与薄壳启动仍要真机验收，见 `docs/macos.md`。
M4 的音频回环、多显示器切换、统计与 Telegram 通知已随 0.12.x 落地，实现位置、门禁与
实测数字见 `docs/m4-closeout.md`（细节见 `docs/linux-audio.md`、`docs/m4-telegram.md`）；
24h 长稳已由 0.12.556 轮与覆盖 0.13.x 较新 main 的 0.13.3 轮分别跑满并通过
（`soak report: PASS`：0.12.556 `cycles=112250 ok=112250 failed=0 elapsed=86400.6s`，
峰值 47.6MB、斜率 -0.26MB/h；0.13.3 `cycles=116746 ok=116746 failed=0 elapsed=86400.7s`，
峰值 88.8MB、斜率 -0.93MB/h）。

---

## 9. 风险与取舍

| 风险 | 应对 |
| --- | --- |
| Wayland 采集依赖 portal，权限弹窗每次会话都出现 | 优先持久化授权；无 portal 时回退截图模式并明确提示 |
| macOS 屏幕录制权限审核 | 首次引导 + 权限状态可视化 |
| QUIC 在部分网络被限速 | 保留 WSS 回退，自动探测 |
| 大改动期间功能冻结 | 按模块迁移，每步都保持可发布；不做一次性重写 |

---

## 10. 立即可做的三件事

1. 把 `capture/input/clipboard` 的 `#ifdef` 收敛到 `platform/` 目录，先做 Windows 与 Linux 两侧接口对齐（预计 3–5 天）。
2. 协议加 `capabilities` 与未知字段忽略规则，前端与 core 各实现一半，灰度一个版本。
3. 建立自动化验收脚本：首帧耗时、重连耗时、丢包可看性，跑在现有 win10/win7 容器上。
