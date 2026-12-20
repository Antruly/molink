# moLink 0.13.0 发布说明

> 状态：已发布。tag `v0.13.0`（`a3cd710d`），GitHub release 于 2026-12-21 04:46 CST
> 发布，资产 12 项（Linux deb/rpm/AppImage、Windows x64 四个、Win7 x86 三个、Android APK），
> 不含 macOS `.dmg`。产物表的 sha256 取自 release 资产记录；`moLink-0.13.0-android.apk`
> 已重新下载核对，字节摘要与表内一致。`docs/release-checklist.md` 的未完成项仍按「未验证」保留。

## 亮点

### 远程桌面

- **多显示器**：宿主枚举显示器并在会话中下发布局，工具栏可直接切换采集屏；切换与
  热插拔后新屏首帧为关键帧，当前采集屏被拔掉时自动回退主屏，输入坐标随新屏重算
  （`docs/m4-closeout.md` §2）。
- **视频模式更可控**：`auto` 按画面运动自动在瓦片与视频流之间进入，进入流之后静止
  画面不再被切回瓦片；可在设置或工具栏显式选择编码器，显式编码器会锁定流路径，
  不再因为拖动、队列积压或单帧超预算被自动退回平铺（0.12.452 / 0.12.454）。
- **Windows 远端光标**：`show_remote_cursor` 开关对 DXGI 与 GDI 两条采集路径都生效，
  保存设置后下一条采集周期即应用；指针锁定时以 1×1 透明光标继续上报位置，观看端
  光标不会冻结（0.12.460 / 0.12.465）。
- **远端指针拖动**：按住键拖动按先按下的按键发送对应拖动事件，macOS / Windows /
  Linux 的窗口拖动、选区与滚动条拖动保持一致；指针锁定会话支持相对位移（0.12.272 /
  0.12.346）。
- **Wayland 会话**：GNOME Wayland 下通过 xdg-desktop-portal 采集与注入，真实桌面
  首帧已验证（门户不支持光标模式时按降级路径运行，`docs/m4-closeout.md` §5）。

### 传输

- **多承载与会话回落**：控制 / 文件 / 视频 / 音频按逻辑通道选择承载，支持原生 QUIC、
  HTTP/3（WebTransport）、QUIC 中继、WebSocket / TCP / UDP 中继与 ICE/P2P；QUIC 不可用
  或对端选择了别的入口时按矩阵回落，并在日志与统计面板如实写明承载和回落原因
  （`docs/m3-quic.md`、`docs/media-transport-rebuild.md`）。
- **按通道限额与背压**：0.12.495–0.12.520 为直连 WebSocket / TCP / h2 / h3 / QUIC 中继 /
  UDP 中继补齐通道份额：控制与音频各有 256 KiB 预留、文件有 256 KiB 保底份额，视频
  超过份额时丢弃并计入 `take_video_drops()`，由会话层请求关键帧恢复；大文件或慢接收端
  不再把控制与音频堵在同一队列后面。
- **中继与 P2P 恢复**：原生端在 ICE 断链（4001）后自动改用固定中继重连，「强制中继」
  开关真正进入连接路径；中继 ladder 优先尝试目录给出的 QUIC 端点（0.12.241、0.12.456）。

### 音频

- **独立音频通道**：Linux PulseAudio monitor 与 Windows WASAPI loopback 采集，按会话
  协商 Opus（默认，低码率）或 PCM；支持静音门停发与恢复标记，静音时不占带宽。
- **三档音频质量**：高 / 均衡 / 低可在设置页选择并立即生效，在线切换时以 `audio resume`
  标记宣告新格式，重启后保持；观看端工具栏扬声器按钮可随时关闭 / 恢复订阅
  （`docs/m4-closeout.md` §1）。
- **多种承载上的音频**：WebSocket 明文局域网（PCM）、本机安全上下文（Opus）与 QUIC
  直连会话都做过端到端 440 Hz 验证，统计面板逐会话显示音频包数、字节数与 kbps
  （0.12.471–0.12.487）。

### 剪贴板

- **文本 / 图片 / 富文本**：X11、Windows 与 macOS（NSPasteboard）原生剪贴板接入；
  富文本以 CF_HTML 片段跨平台传递，图片按原始 PNG 往返；支持「在会话间同步剪贴板」
  开关，关闭时各会话互不干扰。
- **会话内路由与回执**：剪贴板消息走会话通道并按当前会话路由，观看端粘贴后收到回执，
  格式丢失时可看到原因；Linux 包内提供 FUSE 虚拟剪贴板粘贴，未装 FUSE 时回退下载。

### 文件

- **上传 / 下载可靠性**：文件块在传输拒绝入队时保留偏移重试；下载在偏移、总长度与
  `eof` 三者一致后才保存，宿主重启后页面可凭会话令牌断点续传并校验 sha256
  （0.12.470）；上传完成前校验总字节数，超时删除临时文件。
- **文件面板**：目录优先，支持按名称 / 大小 / 修改时间升序或降序排序并记住选择
  （0.12.451）；支持并发、大小上限、中文拒绝原因与拖放目录。

### 终端

- **宿主侧持久终端**：终端挂在宿主侧，最多 4 个标签，断线重连后用 `term-attach` 取回
  1 MiB 环形缓冲与仍在运行的进程；空闲回收会跳过仍被订阅的终端（0.12.322）。
- **终端还原与外观**：PTY 子进程固定拿到 `TERM=xterm-256color`、`COLORTERM=truecolor`
  与 UTF-8 locale，并清理 `NO_COLOR` / `CLICOLOR=0`，颜色、光标寻址与框线正常；
  字体跟随宿主系统等宽字体，亮 / 暗主题各有完整 16 色 ANSI 调色板，切换主题不重建
  终端、回滚内容与光标保留（0.12.410）。

### 多显示器

- 见「远程桌面」；宿主与观看端共用显示布局纯函数，热插拔每秒检测并广播
  `reason=hotplug/resize/rotate`，工具栏显示当前屏并可切换（`docs/m4-closeout.md` §2）。

### 设置

- **保存即生效**：0.12.474 建立了全部受管设置的应用审计表：大多数设置在保存时直接
  推送到运行中的采集 / 音频 / 终端 / 网络子系统，不再要求重启；只有监听与 TLS 相关的
  `encrypt_remote` / `encrypt_lan` 会明确列在「需重启」并在设置页显示徽章。
- **音频质量与安全选项**：设置页新增主机音频质量选择；关闭「允许远程终端」会立即关闭
  在线终端会话；远端光标开关、视频模式 / 编码器选择与统计面板状态保持一致。

### 中继

- **QUIC 中继与通道份额**：中继 ladder 将目录提供的 QUIC 端点排在前面，支持
  QUIC / h2 / h3 / TCP / UDP 中继；各中继腿都按通道限额并为控制 / 音频 / 文件保留份额
  （0.12.508–0.12.520）。
- **反向中继与加入日志**：反向中继与 P2P 切换后的中继积压计入会话读数；每次中继加入
  打印 `relay: join begin / acknowledged / failed / ok` 与 `connect_id`、端点、协议，
  失败原因可直接定位（0.12.404 / 0.12.456）。

### IPv6

- **双栈监听与目录多协议回退**：核心默认监听 `::`（同一端口服务 IPv4）；目录连接先给
  IPv6 1 秒 head start，超时立即走 IPv4，IPv4 在用期间每 10 次回探 IPv6，避免坏 AAAA
  吃掉整个连接预算（0.12.298）。
- **IPv6 直连**：ICE 候选同时带 IPv4 与可拨 IPv6；两端都有全局 IPv6 时跳过 STUN 直接
  `direct_ipv6`，没有可用 IPv6 时退回 IPv4；Windows 安装包防火墙规则按程序放行，
  IPv4 / IPv6 共用同一条规则（`docs/ipv6-lan.md`）。

### 通知

- **Telegram 通知**：访问请求告警支持内联按钮一次性审批 `/approve` `/deny`，`/bind`
  绑定与持久化，会话事件与发布完成通知；设置页显示绑定状态与已订阅事件
  （`docs/m4-telegram.md`、`docs/m4-closeout.md` §4）。Bot token 不写入统计接口与日志。

### 统计

- **宿主统计面板**：`/api/stats`（仅回环可读）与面板展示采集后端 / 状态 / 耗时、输入
  注入、剪贴板、音频（采样率、码率、质量档位、静音）、显示器、会话行（承载、路径、
  回落原因、视频 / 音频包数与 kbps、请求 / 被拒通道、断开按钮）以及宿主内存峰值
  （`docs/m4-closeout.md` §3）。

## 修复

- **中继 `unknown_relay_session`**（0.12.456）：中继阶梯在收到 `relay-ready` 后不再
  因短连接超时自行 detach 并抹掉会话，而是等待对端加入（`kJoinWaitTimeoutMs = 45 s`）；
  配对按会话 token 进行，已确认的尝试不会在下一级重复 attach 时变成未知会话；各中继腿
  补齐 `join begin / acknowledged / failed / ok` 日志，失败原因不再丢失。
- **IPv6 首试超时**（0.12.298，PR #612）：`getaddrinfo` 返回 IPv6 在前而目录只监听 IPv4
  时，不再烧完整个连接超时；首试 IPv6 有 1 s head start，随后立即尝试 IPv4，IPv4 在用时
  定期回探 IPv6。
- **设置不即时生效**（0.12.474，PR #803）：保存设置后运行中的监听 / 采集 / 音频 / 终端
  与网络会话立即采用新值；`encrypt_remote` / `encrypt_lan` 明确标为需重启，设置页显示
  逐项「需重启」徽章。
- **Windows 光标总显示**（0.12.460，PR #806）：Windows 的 DXGI 与 GDI 采集不再忽略
  `show_remote_cursor`，关闭时发送隐藏快照避免残影，并支持运行中立即切换。
- **Windows 指针锁定时光标位置冻结**（0.12.465，PR #809）：锁定指针时 Windows 清除
  `CURSOR_SHOWING`，宿主改发 1×1 透明光标快照，观看端仍能持续收到 `cursor-position`。
- **新窗口连不上 / 拖不动**（0.12.409 / 0.12.411 / 0.12.455，PR #740）：从设备 ID 打开
  的新会话窗口现在携带 `deviceId`、`intent` 与 `forceRelay`，沿用主窗口的目录解析、
  连接路径与重连策略；自定义标题栏补上拖动、双击最大化与多标签关闭确认，新窗口不再
  因丢失解析信息连不上或因标题栏手势缺失拖不动。
- **文件第二次上传失败**（0.12.446）：旧宿主对已被重试取代的 offer 迟到返回 `accept`
  时，前端释放该 offer 的宿主槽位并发送 `cancel`，第二次上传不再因槽位泄漏失败。
- **终端不还原**（0.12.410，PR #741）：切换亮 / 暗主题不再重建终端，回滚内容与光标
  保留；PTY 环境恢复 `TERM` / `COLORTERM` / UTF-8 并移除颜色禁用变量，系统等宽字体与
  完整调色板生效，含中文字形的终端输出不再缺色或乱码。
- **文件不能排序**（0.12.451，PR #798）：文件列表支持目录优先的自然排序，以及按名称 /
  大小 / 修改时间升序降序切换，排序选择会被记住。
- **视频流被切平铺**（0.12.452 / 0.12.454，PR #799）：进入视频流后静止画面不再自动退回
  平铺；只有未进入流、无可用编码器或用户手动选「平铺」时才使用瓦片。显式选择编码器会
  锁定流路径，设置页与工具栏共用同一套应用逻辑，切换立即生效。

## 已知限制

- **macOS 未验证**：本次发布已推迟 macOS 构建，不含 `.dmg`。macOS 端的屏幕录制 /
  辅助功能 TCC 授权没有真机验收证据，CI 只能证明编译链接、剪贴板冒烟与薄壳启动冒烟；
  真实采集仍可能回退 `synthetic`，Retina 缩放、光标热点与多显示器坐标也需真机确认
  （`docs/macos.md` §7）。
- **IPv6 直连依赖目录服务器 AAAA 可达**：目录域名必须能解析到可达的 AAAA 记录且网络
  放行 IPv6 入站；坏 AAAA 只会让首次连接多等约 1 秒再回落 IPv4，不会改用别的地址。
  对端只有 `fe80::`、未开放入站或防火墙只放行 IPv4 时仍走 IPv4 / 中继；IPv6 直连不经过
  STUN，收不到或不可达时静默回退，不会把错误直接抛给用户（`docs/ipv6-lan.md`）。
- **24h 长稳尚未通过验收**：截至 2026-12-20，仍没有一轮 `failed=0` 的 24 小时长稳结果。
  0.12.445、0.12.464、0.12.486 三轮都跑满 24h，但各自有 1 个探针读超时周期，按
  `tools/soak_report.py` 规则均为 FAIL；0.12.507 轮在 2026-12-20 01:44 随整机重启中断；
  0.12.524 轮自 2026-12-20 02:03 起重跑，截至草稿更新，2026-12-20 这轮因整机停顿卡死
  未取得 `failed=0` 报告。0.12.464 的 2 小时预检 `cycles=9727 ok=9727 failed=0` 只能作为预检，不能替代
  24 小时验收。完整记录与宿主日志证据见 `docs/m4-closeout.md` §6 与 `docs/soak.md`。
- **实体扬声器出声未人耳确认**：音频页面探针把输出录到私有 PipeWire null sink 并验证
  440 Hz 主频与 rms，但没有确认实体设备插线、音量与听感。
- **部分真机项未验证**：Mint 22 真机、Windows 7 SP1 真机安装 / 防火墙 / 服务、Android
  最终出画复验、真实多显示器热插拔、Windows 10/11 远端光标目视、Wayland 输入注入、
  真实 Telegram token 的外网投递均未最终确认。
- **Android APK 为 debug 签名**：供测试直接安装；正式商店签名与升级密钥托管尚未接入。
- **Wayland 光标模式**：xdg-desktop-portal 不支持光标模式时会降级为无宿主画面光标，
  由页面按上报坐标自绘或隐藏。

## 产物

### 升级说明

- **版本号**：正式版 `0.13.0`（次版本 +1、第三位归零），不是 pre-release 构建。
- **升级方式**：Linux 直接安装新 `.deb` / `.rpm` 或替换 AppImage（AppImage 仍依赖主机
  GTK 3 与 WebKitGTK 4.1）；Windows 运行 x64 安装包覆盖安装；Android 安装新 APK
  （debug 签名，覆盖安装需同签名）；Win7（x86/x64）请使用 `native-setup-x86.exe` 或
  `native-portable-x86.zip`。
- **配置兼容**：沿用原配置目录；旧 `video_mode=mixed` 自动迁移为 `auto`；音频质量
  默认「均衡 / balanced」，可在设置页切换；需要重启才生效的仅 `encrypt_remote` /
  `encrypt_lan`，保存后设置页会提示。
- **macOS**：本次不含 macOS `.dmg`（已推迟，未验证）。
- **发布后复核**：`tools/release_audit.py --version 0.13.0 --check-internal --skip-macos`；
  产物 digest 与 release 资产记录一致。

### 产物列表

| 平台 | 产物 | SHA-256 |
|---|---|---|
| Linux | `molink_0.13.0_amd64.deb` | `cc0b4d972ce39a19f8d07902e938d97e6433ddc693e61aa129a265d9d4bf798d` |
| Linux | `molink-0.13.0-1.x86_64.rpm` | `569fe8cfa350b24d65552ea0af2b5ea45b3bd7ea0dc2451642da5a00016c4956` |
| Linux | `moLink-0.13.0-x86_64.AppImage` | `aca78411de7bd72bd45867608dfa8a51d0d5a06fa0ab2ee21c9aa69e1b751123` |
| Windows x64 | `moLink-0.13.0-setup-x64.exe` | `811336ee855275ccd506c10e4bc012571ed4ecaed770d8d3a61d6fcd7e2b746e` |
| Windows x64 | `moLink-0.13.0-portable-x64.exe` | `d8a19ac10f65b2c9117faf46a650b65e652826d1d1cee09e710f6dcd493361d4` |
| Windows x64（原生壳） | `moLink-0.13.0-native-setup-x64.exe` | `5b3bb488ee8e5812e098dcb568ed63a2b39c75531418cce44d6e32953d633433` |
| Windows x64（原生壳便携版） | `moLink-0.13.0-native-portable-x64.exe` | `c9dd615eb07ec5e87dc0cc446f782306132728cb57e82fe669e25a630e94a828` |
| Windows x64（仅被控端） | `moLinkHost-0.13.0-x64.exe` | `fe16d8199d04d65139bd813da172e974933a4f20ae8a9900a7ac9c1b88a3d162` |
| Windows 7 x86（原生壳） | `moLink-0.13.0-native-setup-x86.exe` | `eeef48ac084bc8d277f2ee3c5c750999b9fd2e8e3f84b0b265c80244fd8aa568` |
| Windows 7 x86（原生壳便携版） | `moLink-0.13.0-native-portable-x86.zip` | `e02ecc5eb25a354edb14a5318d88170025440c3f489aeab492a506bcbfdafcd2` |
| Windows 7 x86（仅被控端） | `moLinkHost-0.13.0-x86.exe` | `afdcd56d541e851a5b626e95d0679a2a24be2e8ce409afc05e375fd508567d53` |
| Android | `moLink-0.13.0-android.apk`（debug 签名） | `1a40e4fc4a9a14e4280c49ca44ea7f997c13da61241b0e01c002ad85184cc0ed` |
| macOS | 本次不含（`macos: 未验证`，已推迟） | — |
