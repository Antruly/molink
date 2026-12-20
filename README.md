# moLink

跨平台远程桌面。Web 优先：一套后台 `molink-core` + React 前端，桌面端用系统 WebView 壳层直连，移动端作为控制端连接桌面宿主，也可通过设备目录与中继在任意网络间连接。

> 官方网站：[antruly.github.io/molink](https://antruly.github.io/molink/) · 版本 0.13.0 · MIT · 协议版本 1

![设备页 · 列表视图](docs/screenshots/device-view-list-0.12.546.png)
![设备页 · 卡片视图](docs/screenshots/device-view-cards-0.12.546.png)
![会话页（合成测试帧）](docs/screenshots/session-light.png)
![空闲锁定](docs/screenshots/auth-locked.png)

> 会话页截图为合成测试帧演示；接入真实屏幕后画面即为对端桌面。

## 当前状态

0.13.0 对应 M3（QUIC 数据面与多编码器）与 M4（音频、多显示器、统计面板、Telegram 通知）收口的主线状态，详见 [docs/release-notes-0.13.0.md](docs/release-notes-0.13.0.md) 与 [docs/m4-closeout.md](docs/m4-closeout.md)。桌面三平台的抓屏、输入注入、光标与剪贴板后端均已实现；Linux（X11 / Wayland 门户）、Windows（DXGI / GDI，含 Windows 7 x86）、macOS（CoreGraphics）共用同一套会话与协议层。未完成或未验证的项目在表中如实标注（⏳ / ⚠️）。

### 平台与远程桌面

| 能力 | 状态与证据 |
|---|---|
| `molink-core` HTTP/WS 后台、令牌子鉴权、默认拒绝非回环连接（设置可热切换） | ✅ `backend/`；`docs/protocol.md` |
| MOLK 瓦片帧包（C++ + TS）、增量瓦片、关键帧恢复、协议版本协商 | ✅ `backend/src/protocol/frame_packet.h`、`frontend/src/lib/protocol.ts`；`docs/protocol.md` |
| Linux 抓屏/输入/光标/剪贴板 | ✅ X11 XShm + XTEST + XFixes；`backend/src/platform/` |
| Linux Wayland（GNOME 等） | ✅ xdg-desktop-portal ScreenCast/PipeWire 采集 + RemoteDesktop 键鼠注入；单显示器，门户不支持光标模式时降级为页面自绘/隐藏，剪贴板仍走 XWayland；输入注入未单独真机复验（`docs/wayland.md`、`docs/m4-closeout.md` §5） |
| Windows 抓屏/输入/剪贴板 | ✅ DXGI Desktop Duplication（Win8+）+ GDI BitBlt 回退（Win7 x86）· SendInput · CF_UNICODETEXT，Windows 远端光标开关实时生效（`docs/m4-closeout.md`、`docs/release-notes-0.13.0.md`） |
| macOS 抓屏/输入/剪贴板 | ✅ CoreGraphics · CGEvent · NSPasteboard（含剪贴板运行时冒烟）；⚠️ 真机 TCC 授权、Retina 缩放与多显示器坐标尚未验收，本次发布不含 macOS `.dmg`（`docs/macos.md`） |
| 多显示器 | ✅ 枚举、会话内切换、工具栏选择器、热插拔/缩放/旋转广播与输入坐标重算；真实多显示器热插拔未真机验收（`docs/m4-closeout.md` §2） |
| 多编码器与多查看端 | ✅ 一帧多路编码（VP8/VP9/AV1/H.264/JPEG/tiles），按查看端能力分配主/辅码流，新连接不换轨；双查看端探针通过（`docs/multi-encoder.md`、`tools/multi_viewer_probe.py`） |
| 多编码器硬件加速 | ✅ AV1：SVT-AV1 / NVENC；H.264：NVENC（Linux/Windows）、VP8/VP9 libvpx；⏳ H.264 的 QSV / AMF / VAAPI / VideoToolbox 未接入（`docs/media-transport-rebuild.md` Phase 3） |
| 画质预设与帧率 | ✅ 流畅 / 平衡 / 清晰 / 自适应四档；RGB565 有损瓦片、自适应 zlib、变化阈值、条带合并 |
| 视频推流与 WebCodecs 解码 | ✅ 主机定时推送，单帧流式编码，关键帧/丢帧闭环，后台标签页回退拉取（`docs/media-transport-rebuild.md` Phase 2） |
| WebRTC 视频轨与 DataChannel | ⚠️ 已实现（libdatachannel 0.22.6，`-DMOLINK_ENABLE_WEBRTC=ON` 可选构建，发布包 Linux/Windows 开启）：H.264 视频轨、可靠控制 DataChannel、PLI/FIR、`MOLINK_TURN_URL` 写入 `ice_servers`；浏览器真机画面与 TURN 兜底验收未完成，macOS / Win7 包未启用（`docs/webrtc-spike.md`） |
| WebTransport / HTTP/3 | ✅ 浏览器端 `WebTransport`（welcome 证书固定、视频/音频 datagram、独立文件流与可靠控制流），失败自动回退 WebSocket（`docs/media-transport-rebuild.md` Phase 5、`tools/webtransport_probe.py`） |
| 音频通道 | ✅ Linux PulseAudio monitor / Windows WASAPI loopback；Opus（默认）或 PCM，高/均衡/低三档质量可在线切换并跨重启保持；静音门停发、观看端扬声器开关；页面播放探针验证 440 Hz；⚠️ 实体扬声器出声未人耳确认，macOS 音频源未实现（`docs/m4-closeout.md` §1、`docs/linux-audio.md`） |
| 剪贴板文本 / 图片 / 富文本 | ✅ X11/Windows/macOS(NSPasteboard)，富文本以 CF_HTML 跨平台传递，图片按 PNG 往返；会话间同步开关、路由回执；Linux 包内可选 FUSE 虚拟文件剪贴板，未装 FUSE 时回退下载（`docs/release-notes-0.13.0.md`） |
| 文件传输 | ✅ 目录浏览、上传/下载、目录优先自然排序并记住选择、断点续传与 SHA-256 校验、并发与大小限制、拖放目录（`docs/release-notes-0.13.0.md`、`docs/file-transfer-large.md`） |
| 远程终端 | ✅ 宿主侧持久 PTY（POSIX forkpty / Windows ConPTY），最多 4 个标签，断线重连取回 1 MiB 环形缓冲；`TERM=xterm-256color`、真彩色、亮/暗主题不重建终端（`docs/release-notes-0.13.0.md`） |
| 会话聊天与端口映射 | ✅ 会话内聊天、端口转发（`backend/src/chat_hub.cpp`、`backend/src/port_forward.cpp`） |
| 设备目录 / 按 ID 连接 | ✅ 目录注册/心跳/在线状态/HTTPS，客户端按设备 ID 解析并走内网直连、P2P 或中继；服务端位于独立仓库 [Antruly/molink-server](https://github.com/Antruly/molink-server)，拥有独立版本线（`docs/protocol.md`） |
| IPv6 | ✅ 核心默认双栈监听 `::`；ICE 候选带 IPv4/IPv6，两端均有全局 IPv6 时 `direct_ipv6`；目录连接 IPv6 首试 1 秒 head start 后回落 IPv4（`docs/ipv6-lan.md`） |
| 空闲自动锁定 | ✅ 仅远程浏览器无操作超时锁定（默认 60 秒，`--lock-timeout` / 偏好设置修改）；锁定后 API 返回 `423 locked`，WebSocket 以 `1008 locked` 关闭 |
| 访问控制与安全 | ✅ 本机回环免验证、远程验证码、免密远程审批、长期/临时授权码、IP 白名单、登录失败阶梯封禁、远程访问热切换、LAN 发现（默认关闭） |
| 多会话 / 标签页 / 独立窗口 | ✅ 首次连接独立窗口，后续进入标签页，标签可拖出；新建窗口继承设备 ID 与连接策略；关闭多个会话时可选择收进托盘 |
| 桌面壳层与外观 | ✅ Linux GTK3/WebKitGTK、Windows Win32/WebView2、macOS WKWebView；亮/暗主题、无边框圆角（Linux/Windows）、自绘标题栏、托盘、单实例、连接质量水印、Windows 原生 Direct2D 壳与仅被控端 `moLink Host`（`shell/README.md`、`docs/host-only.md`） |
| 开机自启 | ✅ Linux systemd 用户服务（设置 → 服务，支持安装/卸载/启动/停止/重启，登录后打开桌面壳层）；Windows 安装器可选注册后台服务以支持锁屏/登录页远程（`packaging/windows/installer.iss`） |
| 设置即时生效 | ✅ 绝大多数设置在保存时推送到运行中的采集/音频/终端/网络子系统；仅 `encrypt_remote` / `encrypt_lan` 标明需重启（`docs/release-notes-0.13.0.md`） |
| 统计面板 | ✅ `/api/stats`（仅回环可读）展示采集、输入、剪贴板、音频、显示器、会话承载与回落原因、音视频包数/kbps、通道积压与宿主内存峰值（`docs/m4-closeout.md` §3） |
| Telegram 通知 | ✅ 访问请求内联审批、`/bind` 绑定持久化、会话事件与发布完成通知；⚠️ 真实 token 外网投递未本地验证（`docs/m4-telegram.md`） |
| Android 移动端 | ✅ `mobile/android` WebView 控制端（触控手势、文件选择/下载、最近主机、前台保活、快捷键条、剪贴板桥）；随 `Release Desktop` 发布 debug 签名 APK；另有 `mobile/android-native` 原生 Compose 客户端（MediaCodec 硬解 VP9/H.264、音频、剪贴板、目录解析），未进入自动发布流水线；⏳ iOS 未实现 |
| 自动更新 | ✅ `molink-core --update` / 设置页检查下载校验安装，识别 AppImage/deb/rpm/installer/portable/Android 形态（`docs/update.md`） |

### 传输与中继

| 能力 | 状态与证据 |
|---|---|
| 直连 QUIC / TCP / WebSocket | ✅ 直连阶梯 QUIC（`28420`）→ TLS-only TCP（`28421`）→ WebSocket（`28418`，HTTP/1.1 或 h2c）；按 `GET /api/transports` 能力选择 |
| HTTP/2 WebSocket（RFC 8441） | ✅ 直连与会话中继；h2c / TLS ALPN `h2` |
| HTTP/3 WebSocket（RFC 9220） | ✅ `28419/udp`；需要支持该头文件的 libuvcpp，旧版本自动报告不可用 |
| WebTransport（浏览器） | ✅ `28424/udp`，`serverCertificateHashes` 证书固定，独立可靠流/流控与 datagram 分片 |
| P2P ICE（libjuice external-socket） | ✅ 本机核心通过目录信令交换 offer/answer，libjuice 在 `uvcpp_udp` 上打洞，UDP 1200 字节分片/重组；成功后自动切到 P2P，失败保持中继；支持 `MOLINK_STUN_HOST`/`MOLINK_STUN_PORT`、`MOLINK_P2P_PORT` 与「强制中继」 |
| 中继 ladder | ✅ 目录端点按 QUIC → HTTP/3 → TCP → HTTP/2 → UDP → WebSocket 依次尝试，支持通道配额与背压；ICE 断链（4001）后自动改用固定中继重连（`docs/m3-quic.md`、`docs/media-transport-rebuild.md`） |
| 通道限额与背压 | ✅ 控制/音频 256 KiB 预留、文件 256 KiB 保底份额、视频超额丢弃并请求关键帧恢复，覆盖直连 WS/TCP/h2/h3/QUIC、WebTransport、ICE/P2P 与各中继腿（`docs/media-transport-rebuild.md`） |
| TURN 兜底 | ⏳ 原生 ICE 阶梯以目录中继作为失败兜底；WebRTC 路径已有 `MOLINK_TURN_URL` 配置但未做端到端验收 |
| 24 小时长稳验收 | ⏳ 截至 2026-12-20 尚无 `failed=0` 的一轮；三轮 24h 运行各出现 1 个探针读超时周期。记录与规则见 `docs/m4-closeout.md` §6、`docs/soak.md` |

## 架构

```
┌──────────────────┐   ┌──────────────────────────────┐   ┌──────────────────┐
│ 桌面壳层          │   │ molink-core (C++/libuvcpp)   │   │ 移动端控制端      │
│ 系统 WebView      │◄─►│ HTTP/WS/QUIC/WebTransport    │◄─►│ Android WebView  │
│ React 前端        │   │ 采集/编码 · 输入 · 音频      │   │ 或原生 Compose   │
└──────────────────┘   │ 文件 · 终端 · 剪贴板 · 权限  │   └──────────────────┘
                       └───────────────┬──────────────┘
                                       │ 直连 / ICE-P2P / 中继
                       ┌───────────────▼──────────────┐
                       │ moLink Server（独立仓库）     │
                       │ 设备目录 · 信令 · 中继端点    │
                       └──────────────────────────────┘
```

- **molink-core**：C++20 + libuvcpp 后台。负责 HTTP/WS/QUIC/TCP/h2/h3/WebTransport 入口、捕获与编码、输入注入、音频、文件、终端、剪贴板、会话与权限管理。
- **传输抽象**：`backend/src/transport/session_transport.h` 统一文本/二进制/关闭/按通道写入接口；`session_controller` 只依赖该接口，直连与中继各传输共用同一套会话状态机、鉴权、文件回放、输入与剪贴板逻辑。控制/视频/音频/文件走独立逻辑通道，各有写入份额与积压统计。
- **捕获与编码**：`backend/src/capture/` 下按平台实现抓屏，增量瓦片 + 多路流式编码器（AV1/VP9/VP8/H.264/JPEG）按查看端能力分发；硬件编码经统一 `video_encoder` 接口接入。
- **frontend/**：React 19 + TypeScript + Vite + Tailwind 4 + Zustand + react-i18next，WebCodecs/Canvas 解码渲染，支持 WebTransport 会话升级。
- **shell/**：Linux（GTK3 + WebKitGTK）、Windows（Win32 + WebView2）、macOS（Cocoa + WKWebView）壳层，承担单实例、托盘与窗口管理；Windows 另有 Direct2D 原生壳 `shell/windows/ui_kit_demo.cpp` 与被控端专用产品 `shell/windows/host_only/`。
- **mobile/**：`mobile/android`（Kotlin + WebView 控制端）与 `mobile/android-native`（Kotlin + Compose + MediaCodec 原生客户端）。
- **tools/**：探针与验收脚本（传输、音频、显示器、拖拽、滚动、视频、多查看端、长稳、发布审计等）。
- **moLink Server**：设备目录、信令与中继服务，位于独立仓库 [Antruly/molink-server](https://github.com/Antruly/molink-server)。

## 传输与网络

### 端口

moLink 使用独立端口段：

| 端口 | 协议 | 用途 |
|---:|---|---|
| `28418` | TCP | 网页/API：HTTP/1.1 + WebSocket，支持 h2c / TLS ALPN `h2`（RFC 8441） |
| `28419` | UDP | HTTP/3 WebSocket 会话（RFC 9220） |
| `28420` | UDP | QUIC 直连数据（一条双向流承载 MOLK 会话，TLS） |
| `28421` | TCP | TCP 直连数据（同一套 MOLK 流分帧，TLS-only） |
| `28422` | UDP | UDP 直连数据端口（预留，当前直连 UDP 经 ICE 协商临时端口） |
| `28423` | UDP | 局域网发现组播（默认关闭，需先允许远程访问） |
| `28424` | UDP | WebTransport（HTTP/3，浏览器端点，`--webtransport-port` 可改） |

- 核心默认监听 `::`（双栈，同时接受 IPv4）；`allow_remote_access` 关闭时非回环连接在 HTTP 解析前关闭，打开后立即生效。显式 `--host 127.0.0.1` 时仅监听本机。
- 端口优先级：命令行（`--port`、`--http3-port`、`--quic-port`、`--tcp-data-port`、`--udp-port`、`--webtransport-port`）> 配置目录中的同名文件 > 默认值。
- 客户端先读 `GET /api/transports`（无需鉴权）或 WebSocket `welcome` 的 `transports` / `transport_ports`，按 `preferred` 顺序选择自己支持且可用的传输。
- 会话工具栏分别显示通路（`DIRECT` / `P2P` / `RELAY`）与线路协议（`WS` / `QUIC` / `UDP` 等）。
- 配置目录：Linux `~/.config/molink/`、macOS `~/Library/Application Support/moLink/`、Windows `%APPDATA%\moLink\`。

### 连接路径

1. 直连 IP：本机核心先探测主机能力，按 QUIC → TLS/TCP → WebSocket 降级；设备目录对同一公网 IP 会返回局域网地址与端口，优先直连。
2. 按设备 ID：前端连接 `ws://<本机核心>/ws/connect?target=<设备ID>`，核心先经目录建立中继会话，同时用 libjuice（external-socket，无自建线程）打 ICE/STUN 洞；成功后把浏览器 WebSocket 透明桥接到 ICE/UDP，失败保持中继；连接页可勾选「强制中继」。
3. 中继：按目录给出的端点顺序尝试 QUIC / HTTP/3 / TCP / HTTP/2 / UDP / WebSocket，加入日志打印 `relay: join begin / acknowledged / failed / ok` 与端点、原因。

### 画面、音频与数据通道

- **编码与分发**：增量瓦片（zlib codec 5、RGB565 有损）、VP8/VP9、AV1 补丁与流、JPEG、H.264（NVENC），按查看端声明能力选主/辅码流，支持多查看端同时在线而不互相换轨。详细参数见 [docs/media-transport-rebuild.md](docs/media-transport-rebuild.md)、[docs/multi-encoder.md](docs/multi-encoder.md)。
- **音频**：独立于视频调度；Linux PulseAudio monitor / Windows WASAPI loopback，Opus/PCM，三档质量，静音门与恢复标记。
- **背压**：所有有界传输按通道限额（控制/音频 256 KiB 预留、文件 256 KiB 保底、视频超额丢弃并计入丢帧统计），慢接收端不会把控制与音频堵在视频后面；积压、回落原因与承载显示在统计面板和日志中。
- **文件与终端**：文件块带偏移重试、拉取驱动、断点续传与 SHA-256 校验；终端字节流带 `seq` 校验，走同一套可靠通道。

## 访问与锁定

- **本机访问**：回环地址访问无需验证码，页面自动通过 `/api/device` 取得本机令牌；本机不能连接自己。
- **远程访问**：其他设备打开 `http://<本机IP>:28418` 需输入本机验证码（验证码保存在配置目录，Linux `~/.config/molink/token`，权限 0600）。支持长期授权码与可刷新临时授权码（单次/多次）。
- **空闲锁定**：在无远程会话且界面无操作超过设定时间（默认 60 秒）后锁定；锁定后除 `/api/state`、`/api/login` 外 API 返回 `423 locked`，WebSocket 以 `1008 locked` 关闭；本机壳层不锁定。
- **暴力破解防护**：同一 IP 连续 5 次失败封禁 30 秒，随后逐级升级至 2 分钟 / 10 分钟 / 1 小时 / 6 小时，第 6 轮永久封禁（写入 `banned_ips`）；24 小时无新失败重置阶梯；回环不受限。
- **白名单与发现**：`设置 → 安全 → IP 白名单` 按 CIDR 限制来源；局域网发现经 UDP `28423` 组播广播设备 ID/名称/端口（不含授权码），默认关闭。
- **传输安全**：直连 HTTP/WS 在局域网内可为明文；QUIC 数据通道、TCP 直连数据、HTTP/3 与 WebTransport 使用 TLS 与设备证书固定；目录与信令使用 HTTPS / 设备证书。跨不可信网络时可配合 VPN 或中继。

## 目录

```
molink/
├── backend/                 molink-core（C++20，CMake + libuvcpp）
│   ├── src/capture/         抓屏、编码器池、视频推流、多显示器布局
│   ├── src/transport/       会话传输、直连/中继/ICE/WebTransport/通道限额
│   ├── src/audio/           回环音频、Opus/PCM、静音门
│   ├── src/clipboard/       文本/图片/富文本剪贴板与 FUSE 虚拟文件
│   ├── src/p2p/             ICE/P2P、中继阶梯与目录协调
│   ├── src/webrtc/          可选 libdatachannel 视频轨/DataChannel
│   └── tests/               协议、传输、平台与探针回归单测
├── frontend/                React 19 + TypeScript + Vite 前端
├── shell/
│   ├── native/              Linux 壳层（GTK3 + WebKitGTK）
│   ├── windows/             Windows 壳层（Win32 + WebView2）、原生 Direct2D 壳、host_only 被控端
│   └── macos/               macOS 壳层（Cocoa + WKWebView）
├── mobile/
│   ├── android/             Android WebView 控制端（随 Release Desktop 发布 APK）
│   └── android-native/      Android 原生 Compose 控制端（MediaCodec 解码）
├── packaging/               linux(.deb/.rpm/.AppImage) · windows(Inno Setup/portable/Win7) · macos(.dmg)
├── tools/                   验收探针、基准、长稳与发布审计脚本
├── docs/
│   ├── release-notes-0.13.0.md   本次发布说明与已知限制
│   ├── release-checklist.md      发布检查清单与未完成项
│   ├── m4-closeout.md            M4 收口证据
│   ├── m3-quic.md                QUIC 数据面设计、回落矩阵与验收
│   ├── media-transport-rebuild.md 媒体传输与通道重构记录
│   ├── protocol.md               MOLK 线协议与 HTTP/WS 契约
│   ├── dev.md                    架构基线与开发说明
│   └── screenshots/              界面截图
├── LICENSE
└── README.md
```

## 下载与安装

- 官网：[https://antruly.github.io/molink/](https://antruly.github.io/molink/)
- 发布产物：[GitHub Releases](https://github.com/Antruly/molink/releases)（推送 `v*` 标签触发 `Release Desktop` 自动构建）

当前 0.13.0 产物：

| 平台 | 产物 | 说明 |
|---|---|---|
| Linux | `molink_0.13.0_amd64.deb`、`molink-0.13.0-1.x86_64.rpm`、`moLink-0.13.0-x86_64.AppImage` | AppImage 首次使用需 `chmod +x`，依赖系统 GTK 3 与 WebKitGTK 4.1；deb 声明 GTK/WebKitGTK/PipeWire/FUSE 等运行依赖 |
| Windows x64 | `moLink-0.13.0-setup-x64.exe`、`moLink-0.13.0-portable-x64.exe`、`moLink-0.13.0-native-setup-x64.exe`、`moLink-0.13.0-native-portable-x64.exe`、`moLinkHost-0.13.0-x64.exe` | WebView2 壳安装包/便携版、Direct2D 原生壳安装包/便携版、仅被控端安装包 |
| Windows 7 x86 | `moLink-0.13.0-native-setup-x86.exe`、`moLink-0.13.0-native-portable-x86.zip`、`moLinkHost-0.13.0-x86.exe` | 原生壳（GDI 采集 + SendInput），可选离线 WebView2 包；见 [docs/win7-x86.md](docs/win7-x86.md) |
| Android | `moLink-0.13.0-android.apk` | WebView 控制端，debug 签名，覆盖安装需同签名 |
| macOS | — | 本次暂停构建（`macos: 未验证`），不发布 `.dmg` |

也可在应用内检查更新（`molink-core --update` 或设置页），见 [docs/update.md](docs/update.md)。Windows 仅被控端产品见 [docs/host-only.md](docs/host-only.md)。

## 快速开始

前置：CMake ≥ 3.20、C++20 编译器、libuvcpp（开启 `UVCPP_BUILD_WEB` 与 `UVCPP_BUILD_WEBAPP`，HTTP/3 与 WebTransport 需带对应特性的较新版本；旧库会自动跳过不可用的协议）、Node.js LTS + pnpm。

```bash
# 后台
cmake -S backend -B backend/build -DCMAKE_BUILD_TYPE=Release
cmake --build backend/build
MOLINK_TOKEN=dev-token ./backend/build/molink-core --print-ready
# 核心默认监听 ::（双栈）的 28418 端口，但默认拒绝非回环连接；
# 在「设置 → 安全」打开远程访问后立即生效

# 前端（另一个终端）
cd frontend && pnpm install && pnpm dev
# 默认只允许桌面壳访问 UI。浏览器直接开 localhost:1420 前，先在
# 「设置 → 安全」打开“允许浏览器客户端”，或直接用桌面壳调试。
```

Linux 默认使用 X11/XShm 抓取当前屏幕；Wayland 会话优先走 xdg-desktop-portal（失败或拒绝时回落 XWayland）；无显示器环境自动回退合成测试帧。可显式控制：

```bash
./backend/build/molink-core --capture-fps 15      # 抓屏帧率上限
./backend/build/molink-core --no-capture          # 强制合成测试帧
./backend/build/molink-core --no-input            # 禁止指针/键盘注入
./backend/build/molink-core --no-compress         # 关闭 zlib 瓦片压缩
./backend/build/molink-core --no-clipboard        # 关闭剪贴板同步
./backend/build/molink-core --lock-timeout 60     # 空闲锁定秒数
./backend/build/molink-core --synthetic-displays 2 # 合成源模拟多显示器
MOLINK_DISPLAY=:1 ./backend/build/molink-core     # 指定 X display
```

抓屏只在有已鉴权会话时运行；没有客户端时进程空闲占用接近 0%。会话页需要点击「开始控制」后才会把指针与键盘事件发送到远端，默认不接管输入。

打开 <http://localhost:1420>，填入令牌连接；也可带参数自动连接：

```
http://localhost:1420/?host=127.0.0.1&port=28418&token=dev-token
```

桌面壳层（Linux，需要 `libgtk-3-dev` 与 `libwebkit2gtk-4.1-dev`）：

```bash
cmake -S shell/native -B shell/native/build -DCMAKE_BUILD_TYPE=Release
cmake --build shell/native/build --parallel
./shell/native/build/moLink
```

构建 Linux 安装包（版本号由打包脚本默认值与 `backend/src/version.h` 保持一致）：

```bash
./packaging/linux/build-deb.sh       # 生成 .deb
./packaging/linux/build-appimage.sh  # 生成 .AppImage
./packaging/linux/build-rpm.sh       # 生成 .rpm
```

Windows 与 macOS 的构建步骤见 `packaging/windows/`、`packaging/macos/` 与 `shell/README.md`；发布工作流会在对应 runner 上完成构建。

> 本机若出现 `libllhttp.so.9.2: cannot open shared object file`，说明安装的 `libuvcpp.so` 缺少 `RUNPATH`。项目 CMake 已用旧式 `RPATH` 让间接依赖可解析；发布包把 `libuvcpp`、`libllhttp` 等共享库一并打入。

### 原生 Windows 客户端（实验）

`shell/windows/ui_kit_demo.cpp` 是不依赖 WebView2 的 Direct2D 客户端，界面与 Web 端对齐（亮/暗主题、最近/已保存设备、头像、会话工具栏），通过本机 `molink-core` 的 `/ws/direct` 代理连接，由 core 解码 VP8/VP9/AV1/H.264 后经共享内存表面交给壳绘制。构建：

```bash
x86_64-w64-mingw32-g++ -std=c++20 -D_WIN32_WINNT=0x0A00 -DMOLINK_HAVE_WEBP \
  -O2 -mwindows -municode -static -I shell/windows -I <libwebp>/src \
  -o moLink-native.exe shell/windows/ui_kit_demo.cpp shell/windows/ui_kit.cpp \
  shell/windows/ws_client.cpp shell/windows/session_client.cpp \
  shell/windows/puff.c shell/windows/ui_kit_demo.rc.res <libwebp>.a \
  -ld2d1 -ldwrite -lole32 -luser32 -lgdi32 -ladvapi32 -lwindowscodecs \
  -lcomdlg32 -lws2_32 -lwinhttp
```

`-DMOLINK_HAVE_WEBP` 用于解码主机头像（WebP）；不定义时回退首字母头像。Windows x64 的 core 需带 OpenSSL 编译（TLS / 中继 / HTTP3）。启动参数可直接连接：

```bash
./moLink-native.exe --session <设备ID> --code <验证码>
./moLink-native.exe --session 192.168.1.8:28418 --code <验证码>
```

### MinGW-w64 x64 构建（MSVCRT）

发布流程里 Windows 的 core 用 MSVC、两个壳用 MinGW，也可以用**同一套 MSVCRT MinGW-w64 工具链**编译全部组件：产物只依赖系统自带 `msvcrt.dll`，Windows 7 SP1 无需安装 UCRT；并与 libuvcpp 的 `mingw-x64` 预编译包 ABI 一致。请使用 MSYS2 的 `mingw64` 仓库，不要用 `ucrt64`。

```bash
pacman -S --needed mingw-w64-x86_64-gcc mingw-w64-x86_64-openssl \
  mingw-w64-x86_64-zlib mingw-w64-x86_64-libvpx mingw-w64-x86_64-dav1d \
  mingw-w64-x86_64-svt-av1 mingw-w64-x86_64-usrsctp \
  mingw-w64-x86_64-nlohmann-json mingw-w64-x86_64-libwebp

./packaging/fetch-uvcpp.sh mingw-x64 1.11.0 build/uvcpp-1.11.0-mingw

export MOLINK_MINGW64_PREFIX=C:/msys64/mingw64
cmake -S backend -B build-mingw64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/mingw64-msvcrt.cmake \
  -DMOLINK_UVCPP_PREFIX=build/uvcpp-1.11.0-mingw \
  -DCMAKE_PREFIX_PATH="C:/msys64/mingw64" \
  -DOPENSSL_ROOT_DIR="C:/msys64/mingw64" \
  -DMOLINK_ENABLE_AV1=ON -DMOLINK_ENABLE_VPX=ON \
  -DMOLINK_REQUIRE_VPX=ON -DMOLINK_REQUIRE_DAV1D=ON
cmake --build build-mingw64 --parallel
```

WebRTC 需要 libdatachannel：MSYS2 的 `mingw64` 仓库没有 `libsrtp`，可像 CI 的 Linux 构建一样从源码编译 libdatachannel（用自带 submodule 编好 libsrtp、usrsctp 与 libjuice），再把安装前缀加入 `CMAKE_PREFIX_PATH` 并传 `-DMOLINK_ENABLE_WEBRTC=ON`。

### Android 构建

```bash
cd mobile/android
export JAVA_HOME=/path/to/jdk-17
export ANDROID_HOME=/path/to/android-sdk
./gradlew :app:assembleDebug        # app/build/outputs/apk/debug/*.apk
```

原生客户端在 `mobile/android-native/`，使用同一套 Gradle/SDK 环境构建（`./gradlew :app:assembleDebug`）。

## 测试

```bash
# 协议与核心单测（不依赖 libuvcpp 的纯协议组也会跑）
cmake -S backend -B backend/build -DMOLINK_BUILD_CORE=OFF && cmake --build backend/build
ctest --test-dir backend/build --output-on-failure

# 前端
cd frontend && pnpm lint && pnpm typecheck && pnpm build

# 版本源与平台门禁
./tools/check-version-sources.sh
python3 tools/check-platform-branches.py
python3 tools/check-platform-includes.py

# 画质预设端到端基准（需要屏幕上有变化）
MOLINK_CODE='验证码' python3 tools/bench_quality.py http://127.0.0.1:28418
# 核心拒绝网页登录时，用 --print-ready 输出的 token：
python3 tools/bench_quality.py http://127.0.0.1:28418 --token <ready-token>
```

`tools/` 提供传输（QUIC/WebTransport/ICE/中继）、音频、多显示器、多查看端、剪贴板、下载、终端、长稳等验收探针；运行方式见各文档与脚本 `--help`（如 [docs/m4-closeout.md](docs/m4-closeout.md) §7、[docs/m3-quic.md](docs/m3-quic.md)）。

## 发布

推送 `v*` 标签触发 `.github/workflows/release-desktop.yml`，`linux` / `windows` / `win7-x86` / `android` 作业并行构建并附加到同一个 Release；`macos` 本次推迟。版本源统一由 [backend/src/version.h](backend/src/version.h) 约束，由 `tools/check-version-sources.sh` 校验。产物与发布前检查见 [docs/release-checklist.md](docs/release-checklist.md) 与 [docs/release-notes-0.13.0.md](docs/release-notes-0.13.0.md)。

服务端（设备目录与中继）位于独立仓库 [Antruly/molink-server](https://github.com/Antruly/molink-server)，版本线与桌面端独立，部署说明见其 `docs/server.md`。

## 文档

| 文档 | 内容 |
|---|---|
| [docs/release-notes-0.13.0.md](docs/release-notes-0.13.0.md) | 0.13.0 亮点、修复、已知限制与产物 |
| [docs/release-checklist.md](docs/release-checklist.md) | 发布前检查项、已验证证据与未完成项 |
| [docs/protocol.md](docs/protocol.md) | MOLK 线协议、HTTP/WS 接口与消息契约 |
| [docs/dev.md](docs/dev.md) | 架构基线与开发说明 |
| [docs/m4-closeout.md](docs/m4-closeout.md) | 音频、多显示器、统计面板、Telegram 收口记录 |
| [docs/m3-quic.md](docs/m3-quic.md) | QUIC 数据面、回落矩阵、中继与丢包验收 |
| [docs/media-transport-rebuild.md](docs/media-transport-rebuild.md) | 媒体通道重构、背压、WebRTC/WebTransport |
| [docs/multi-encoder.md](docs/multi-encoder.md) | 多编码器与多查看端选流 |
| [docs/linux-audio.md](docs/linux-audio.md) | Linux 音频回环与探针 |
| [docs/wayland.md](docs/wayland.md) | Wayland 门户采集与输入 |
| [docs/ipv6-lan.md](docs/ipv6-lan.md) | IPv6 双栈与局域网发现 |
| [docs/macos.md](docs/macos.md) | macOS 实现与未验证项 |
| [docs/win7-x86.md](docs/win7-x86.md) | Windows 7 x86 构建与限制 |
| [docs/browser-download.md](docs/browser-download.md) / [docs/file-transfer-large.md](docs/file-transfer-large.md) | 大文件下载与文件传输 |
| [docs/m4-telegram.md](docs/m4-telegram.md) | Telegram 通知 |
| [docs/soak.md](docs/soak.md) | 长稳测试方法 |
| [docs/troubleshooting.md](docs/troubleshooting.md) / [docs/update.md](docs/update.md) | 故障排查与自动更新 |
| [CHANGELOG.md](CHANGELOG.md) | 版本记录 |

## 许可证

MIT。
