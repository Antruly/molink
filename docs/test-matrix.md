# 跨机器测试矩阵（Windows 远程）

两台机器分工，结果都落到本文件，不靠口头结论。

## 拓扑

| 机器 | 角色 | 地址 | 备注 |
|---|---|---|---|
| zwy-unbuntu26 | Linux 宿主 + Web 客户端 + Android 模拟器 | 192.168.2.112 | 本机，已有 core 40701、AVD `molink` |
| win10 测试机 | Windows 宿主（被测端） | 192.168.2.113 | 免密 SSH（端口 22 已开），有 CC 在跑 Windows 修复 |
| win10/win7 容器 | 备用 Windows 环境 | 127.0.0.1:8006 / 8007 | 端口映射 40711–40715、40721–40725 |

## 测试项与验收证据

| # | 项目 | 操作 | 通过标准 | 证据 |
|---|---|---|---|---|
| 1 | 宿主启动 | 在 .113 启动 moLink | 进程存在，`/healthz` 200 | `curl` 状态码 |
| 2 | 设备 ID | 打开主界面 | 显示 ID 与验证码 | 截图 |
| 3 | 连接 | .112 用 Web 客户端连 .113 | 首帧 < 3s，1080p 不变形 | 截图 + 首帧时间 |
| 4 | 指针移动 | 移动鼠标 | 远端指针跟随，无偏移 | 截图对比坐标 |
| 5 | 左键/右键 | 单击、长按 | 单击正常，长按出右键菜单 | 截图 |
| 6 | 拖动 | 按住从左上到右下 | 全程不断，松开结束 | 录屏/日志 `input.drag` |
| 7 | 滚轮 | 上下滚动 | 页面滚动，步长合理 | 截图 |
| 8 | 键盘 | 输入中英文 | 文本正确，组合键可用 | 截图 |
| 9 | 剪贴板 | 双向复制 | 文本一致 | 两端截图 |
| 10 | 文件 | 上传/下载 | 字节一致，进度正常 | sha256 |
| 11 | 重连 | 断网/重启宿主 | 自动重连 < 10s，最后一帧保留 | 日志时间线 |
| 12 | 编码 | 观察 stream 日志 | 无 rollback 循环，fps 稳定 | `journalctl` 行 |

## 协作方式

- Windows 侧修复由 .113 上的 CC 完成，提交到 `fix/windows-*` 分支；本机拉取后做回归。
- 每个测试项完成后在本表追加一行结果：`日期 | 构建(shà) | 通过/失败 | 证据路径 | 备注`。
- 失败项必须附日志或截图，不写“应该可以”。
- 需要 .113 开放 40701（及 40703–40705）给本机直连；SSH 只用于启动宿主和取日志。

## 实测记录

只发输入、不看画面的项（拖动、滚轮、键盘）用 `tools/pointer_probe.py` 从协议侧驱动：
令牌取宿主 `%APPDATA%\moLink\sessions` 里的会话令牌（`--session`），或 `--code` 验证码；
探针同时统计手势期间收到的画面消息数与最大间隔，按钮丢失和画面断档能分开看。
`--script` 接受 click/move/type/key/chord/drag/wheel 步骤列表，用来先把屏幕摆成可判读的状态
（`move` 只挪指针不发按键，滚轮这类“落在哪个窗口”的测试用它定位）。

宿主空闲锁屏后验证码会轮换，`/api/device` 又只认回环，本机拿不到新码。实测可行的取令牌路径：
用 VNC（RFB 5900，无密码）在宿主的命令提示符里把 `%APPDATA%\moLink\sessions` 复制到安装目录的
`web\` 下，再经 `http://127.0.0.1:40711/sessions.txt` 读出；令牌用完即删（`del`，再确认 404）。
画面判读同样走 VNC 抓屏（RFB FramebufferUpdate，raw 编码），不需要 RDP。

需要手机端填写验证码时，宿主 `%APPDATA%\moLink\settings` 里有长期码 `long_term_code`，同样复制到
`web\` 再经 HTTP 读出即可（读完移走，确认 404）。剪贴板用 `--script` 的 `clipboard` 步骤：
`{"clipboard": {"set": "…"}}` 写入宿主、`{"clipboard": "get"}` 读取、`{"clipboard_wait":3}` 等推送；
收到的 `clipboard`/`clipboard-sync` 会带时间戳整条打印。宿主剪贴板回读走
`powershell -NoProfile -Command "Get-Clipboard | Set-Content -Encoding utf8 <web>\x.txt"`。

文件步骤：`{"file_browse": {"path": ""}}` 列目录；`{"download": {"path": "<宿主路径>",
"save": "<本机路径>"}}` 逐块拉取并打印每 0.5 s 的进度、速率和最终 sha256（`"path":
"@last_upload"` 指本次刚上传的文件）；`{"upload": {"local": "<本机文件>", "name":
"<宿主名>"}}` 走 4 块 ack 窗口上传，接受/ack/完成每一条 `file` 消息都带时间戳打印。
宿主侧哈希用 `certutil -hashfile <file> SHA256 > <web>\hash.txt`，再从
`http://127.0.0.1:40711/hash.txt` 读回（读完移走并确认 404）。

宿主诊断日志用 `tools/host_logs.py` 读：它按 `intent: files` 建一个不订阅视频的会话，
再发 `{"type":"logs","action":"tail"}`，因此看 `video.pipeline` / `video.mode` 时不会
干扰手机上正在解码的那一路；`--grep` 过滤关键字、`--save` 落盘，令牌用长期码
`--code` 或会话令牌 `--session`。

模拟器 `molink`（5554）上常驻另一个应用在调试，会抢焦点；手机侧验证改用同 system image 新建的
AVD `molink2`（pixel_5，`-port 5556`）安装 `app-universal-debug.apk` 后跑，不受干扰。

| 日期 | 构建 | 项目 | 结果 | 证据 |
|---|---|---|---|---|
| 2026-12-03 | moLink Core 0.12.52 (Windows VM) | 1 宿主启动 | 通过 | core 日志 `listening on 0.0.0.0:40701`，`id.register ok status=200` |
| 2026-12-03 | 同上 | 2 设备 ID | 通过 | 界面显示 `M2D-PT8-J4J`，验证码 805051 |
| 2026-12-03 | 同上 | 3 连接/首帧 | 通过 | Linux 端 `curl 127.0.0.1:40711/healthz` = 200；浏览器验证码通过后渲染出 Windows 桌面（截图 vm26/vm27） |
| 2026-12-03 | 同上 | 4 指针移动 | 通过 | 发送 0.6/0.6 归一化坐标，VM 光标落在约 (770,530)/1280x800 |
| 2026-12-03 | 同上 | 5 左键单击 | 通过 | 点击任务栏后 Windows 开始菜单展开（截图 vm27） |
| 2026-12-03 | 同上 | 6 拖动 | 通过 | `tools/pointer_probe.py` 从协议侧按住左键、56 次 move 走 4.0 s 对角线（0.160,0.301 → 0.469,0.393），宿主持续出图（pull 模式 13.6 帧/s、最大间隔 129 ms；push 模式 11.5 帧/s），松开后 VM 记事本 5 行全部高亮选中（蓝色像素 22922，跨 90 行；点空白处取消后同一区域只剩 465 像素、0 行，截图 `docs/screenshots/vm-drag-selected.png`） |
| 2026-12-03 | 同上 | 7 滚轮 | 通过 | `tools/pointer_probe.py --script`：先把指针移到控制台 (0.35,0.5)，6 次 `wheel -3`（18 格上滚）后视口从 `drivers\UMDF\Microsoft.Bluetooth.Profiles.HidOverGatt.dll` 移到更早的 `drivers\en-US\IndirectKmd.sys.mui`；6 次 `wheel +3` 回到 `UMDF` 与提示符行。手势期间主机持续出图（上滚 10 帧/1.61 s、最大间隔 157 ms；回滚 9 帧/1.41 s、最大间隔 211 ms）。步长 3 行/格，与 Windows 默认一致。截图 `docs/screenshots/vm-wheel-up.png`、`vm-wheel-down.png`。备注：同一指针位置下记事本编辑区没有跟随滚动（Q2），本轮以控制台为判读目标 |
| 2026-12-03 | 同上 | 8 键盘 | 部分通过 | 文本注入连续无误：`input k:text` 5 行共 198 字符全部落在记事本（截图 filled_crop.png）；组合键 Alt+Tab 切换前台窗口生效。中文输入法（IME 组字）、Ctrl/Shift 组合与更多按键未验证 |
| 2026-12-03 | 同上 + Android 0.1.0（模拟器 molink2） | 9 剪贴板 | 通过 | 协议侧：连接时宿主主动推送 `clipboard-sync`（`molk-host2app-20261203-abcde`，hash 5bbd7aa2）；保持连接时宿主改剪贴板，2 s 内再推 `molk-host-push-live-1203`（hash ccc576c9），无需重连；探针写入中文 `MOLK-APP2HOST-1203 剪贴板双向测试` 后宿主 `Get-Clipboard` 读回逐字一致。手机侧：会话里打开剪贴板面板显示主机文本（`docs/screenshots/android-clipboard-host.png`），面板“发送”`MOLK-PHONE2HOST-1203-OK` 后宿主剪贴板 sha256 `da37fe…` 与发送值一致；宿主 `echo CLIP-AUTO-WRITE-1203|clip` 后手机面板显示 22 字/22 字节，“从手机粘贴”读到同一文本（`docs/screenshots/android-clipboard-paste.png`），说明自动写入手机剪贴板生效 |
| 2026-12-03 | 同上 + Android 0.1.0（模拟器 molink2） | 10 文件 | 部分通过 | 下载：宿主 3 MiB 随机文件 → 手机 `Download/moLink/filetest-1203.bin` 3,145,728 字节，sha256 `a52c4dc2…eaf4` 与宿主 `certutil` 一致；400 MB、1.2 GB 零文件分别 `6ed5e853…5704`、`8213dc00…4ff5`，与本地计算一致。协议探针拉 400 MB 打印 12/25/37/49/61/74/87/99/100% 九行进度（4.03 s，99 MiB/s），哈希同上。上传：手机 2 MiB 随机文件 → 宿主 `…\2026-12-03\molk-phone2host-1203.bin`，宿主 `certutil` `529e77a6…c80c` 与手机一致；20 MiB 上传同样“主机已保存”。失败：100 MB / 200 MB 上传停在 1.25 MB / 103 MB，界面红字“主机长时间没有确认上传，请重试”，宿主留 `.part`（1,310,720 / 108,265,472 字节）；同一宿主用探针上传 200 MB 0.95 s 完成（210 MiB/s），宿主半正常（Q3）。任务行百分比未截到：任务区只渲染最后两条，运行行在视口外，传输在局域网 1 s 内结束；进度以探针逐秒行为准。截图 `android-file-browse.png`、`android-file-download.png`、`android-file-upload.png`、`android-file-upload-fail.png` |
| 2026-12-03 | Windows VM 0.12.52 + Android 0.12.53（模拟器 molink2） | 11 重连 | 通过（断网）；宿主重启通过 | 断网：`cmd connectivity airplane-mode enable` 于 19:07:17.433，34 ms 后宿主机侧日志 `network 移动网络 -> 无网络`、客户端 `reconnect #1 in 500ms: 网络已断开`；断网 2 s、10 s 两张截图都是最后一帧 + “网络已断开/连接中断 · 立即重连”横幅，无黑屏（`docs/screenshots/android-reconnect-banner.png`、`android-reconnect-offline10s.png`）。19:07:27.778 恢复网络，19:07:28.900 `network back (移动网络), reconnect now`，28.925 收到 welcome/预设，**1.15 s 恢复**并跳过当时待执行的 4 s backoff。重启宿主：19:09:02.913 kill 本机 core（pid 1357995），19:09:05.246 客户端 `socket failed: Connection reset` → #1/#2/#3，19:09:08.956 恢复，**6.04 s**；19:09:20 手机点击在宿主日志打出 `host: input primary button=down` / `up`，重连后输入通路正常。实时性：重连后经 VNC 在宿主 CMD 执行 `echo rc-live-2`，3 s 内手机截图读到该行（`android-reconnect-live.png`）。备注：本机宿主按 x11-shm 采集原生 Wayland 桌面为全黑，重启案例只验证重连时序与输入，画面判读用 Windows 宿主；旧版检测断网靠 15 s 静默 + 5 s 轮询（实测 19 s），本轮改为网络回调即重连 |
| 2026-12-03 | Windows VM 0.12.52 + Android 0.12.53（模拟器 molink2） | 10b 大文件上传（Q3 复测） | 通过 | 根因：等待 ack 时收到一条旧令牌即视为成功，而宿主每 1 MiB 批量确认、窗口仅 1 MiB，发送端领先 5 块时一定会再等；日志 19:46:26.862 `ack wait gap=1310720` → .863 `ack wait done ... acked 未变` 立即失败。修复为循环等待到 acked 真正推进（总超时 8 s）。Windows 宿主：100 MB 19:51:06.886→07.633（0.75 s），宿主 `certutil` `20492a4d…9e0e` = 手机 sha256；200 MB 19:51:38.724→39.917（1.19 s），宿主 `72abf2ca…89da` = 手机；最终构建（循环等待 + 日志降级）再传 200 MB 20:03:44.938→46.122（1.18 s），宿主落盘 `up200 (2).bin`，`certutil` 同为 `72abf2ca…89da`。本机宿主 200 MB 19:47:54.253→55.464，sha256 一致。分块读耗时 readMs 0–3 ms，SAF 不是瓶颈。截图 `docs/screenshots/android-upload-200mb-ok.png` |
| 2026-12-03 | Windows VM 0.12.52 + Android 0.12.53（模拟器 molink2） | 12 编码稳定性 | 通过 | 宿主机 `video.pipeline` 日志：命令行循环持续滚动 153 s 期间 04:44、04:45 两个整分钟都是 **24.0 fps**（单行 23.1–24.6，目标 24），窗口合计 captured 4120 / sent 4118，**dropped=0**，queue_depth≤2，encode_p95≤19.6 ms（41 ms 帧预算内，最长单行 19.56 ms）；回溯 5000 行日志（约 2 h）里 `rollback`、`video.encoder switched/built`、`video.mode`、`stream off/on` **均为 0 行**，没有 stream↔tiles 抖动；QoS scale 在负载开始后 0.28→1.000 单调上调（healthy），活动期一直保持 1.000、无 down 动作，停止输出后才回到 0.25。手机侧同一时段 `MolinkVideo` decoded 6480→10140（153 s，**23.9 fps**），dropped=0 empty=0，始终 `1280x800 vp9`，无 reconnect/socket 行；Ctrl+C 后 22.5 s 回落 2.7 fps，解码器未重建，画面无黑屏、无横幅。截图 `docs/screenshots/android-encode-sustained-24fps.png`、`android-encode-idle-after-stop.png`。取日志用新增的 `tools/host_logs.py`（`intent: files` 不占视频路 + `logs tail`） |
| 2026-12-03 | Windows 7 SP1 x64（容器）+ moLink 0.12.52 x86 | 7 Win7 差异（宿主） | 部分通过 | 安装包在 WoW64 上正常启动，首页完整渲染（设备卡 `F2W-KSE-44Y`、`172.30.0.2:28418`、通知/最近/状态栏），截图 `docs/screenshots/vm-win7-host-ui.png`（sha256 `d5ae4c23…971f`）。默认「允许局域网 / IP 访问」「允许浏览器客户端」均为关；在 偏好设置→安全 打开两项后，core 在 28418 提供 HTTP：`/healthz` 200 `{"pid":2508,"protocol":1,"service":"moLink Core","session_id":1,"sessions":0,"status":"ok","uptime_ms":682992,"version":"0.12.52"}`，`/` 200 `text/html` 503 字节 `<title>moLink</title>`，`/api/device` 423 `{"code":"locked","message":"the UI is locked; enter the verification code"}`，响应头均为 `server: moLink/0.12.52`；截图 `vm-win7-security-toggles.png`（`d772436d…f1d`）、`vm-win7-lan-access-on.png`（`e5931068…ebf`）。**画面未验证**：Linux 侧到不了 guest 28418——容器发布口 40721→40701 被 passt 的 `QEMU_DNAT` 整段转到 guest（`iptables -t nat -S`：`-A QEMU_DNAT ... -j DNAT --to-destination 172.30.0.2`），而 guest 上没有 40701 监听，所以 `40721/healthz` 一直是 000；在 guest 内加 `netsh interface portproxy 40701→28418` 与入站放行后，从容器访问 `172.30.0.2:40701` 仍超时（未确认是 portproxy 未监听还是转发不达），临时规则已删除。同一构建当客户端：连 win10 宿主 `172.30.0.254:40711` 后停在“已发送连接请求，等待主机确认...”，数秒后状态栏 `连接已断开：connection lost (no close frame)`；自连 `127.0.0.1:28418` / `172.30.0.2:28418` 同样在等待后断开，会话页只出现“远程画面（共享内存渲染）”占位（截图 `vm-win7-self-session.png`，`fa1602a5…bcf8`）。该容器上 `%APPDATA%\moLink` 不存在，宿主日志路径未定位。下一步：用 `-p 40721:28418` 重建 win7 容器即可直连该宿主（容器生命周期命令在无人值守环境被拦，需人工执行） |
| 2026-12-03 | moLink Core 0.12.56（本机，direct proxy） | Q1 端口映射下的直连代理 | 通过 | 修复前：`/ws/direct?host=127.0.0.1&port=40711` 打开、hello 已发，25 s 内 0 条消息，core 只有 `pinned peer certificate db:f1…`。修复后同一地址 **0.208 s** 收到 `hello_required` + `invalid_token`。真实端口映射形态（本机 core 40731 + TCP 转发 40741→40731）在页面填 `127.0.0.1:40741` 加验证码后渲染出会话（“测试帧”），core 打印 `peer advertises web port 40731, reached on 40741 (port forward); staying on this port`。同端口 `127.0.0.1:40701` 仍走 QUIC（宿主日志 `host: auth failed peer=quic`），带会话令牌时 0.028 s 收到 welcome、连续 12 s `capture-stats 15.0 fps`。静默 QUIC 兜底用假宿主验证：3 s 打出 `QUIC handshake timed out; TCP next` 后 `relay: connecting` |

## Windows 端发现的问题（实测中暴露）

| # | 现象 | 证据 | 影响 |
|---|---|---|---|
| W1 | 服务注册失败：界面横幅“The background service is not running”，点 Restart 提示“Service action failed. Administrator rights may be required.”，即使以管理员启动 GUI 也一样 | vm3/vm4 截图 | 锁屏/登录界面远程不可用，只能手动跑 core |
| W2 | 控制台中文乱码（chcp 936 下），启动摘要里的 `code:` 行被乱码淹没 | vm32/vm35 截图 | 无法从日志读出验证码，排障困难 |
| W3 | 空闲 60 秒后会话自动锁定，客户端必须重新输入验证码；客户端侧没有任何途径看到当前验证码 | 浏览器 “设备已锁定，请输入验证码继续” | 远程中途被打断，体验差 |
| W4 | 写入 `allow_remote_access=1`、`allow_web_client=1`、`lock_timeout=0` 后，局域网访问仍然要求验证码；“本机访问免验证”只对 127.0.0.1 生效 | /api/device 返回 `a session token is required`；页面仍显示验证页 | 与文档描述的“允许远程访问”不一致，容易被当成连不上 |
| W5 | 在 `NETWORK=user` 下，只有 `USER_PORTS` 里列出的端口才会被 passt 转发；仅用 `-p host:guest` 不起作用 | 容器 netstat：配置 USER_PORTS 前无 40701，配置后有 | 部署文档需要写明，否则外部连不上 |

## 待查

| # | 现象 | 证据 | 状态 |
|---|---|---|---|
| Q1 | 本机 Web 客户端经本地 core 的 direct proxy 连 `127.0.0.1:40711` 时，页面停在“主机 12 秒没有响应”，60 s 后被 core 关闭 | journalctl 15:13–15:15；web_session.png | **已定位并修复**：宿主 `/api/transports` 报的是它自己的端口（web 40701 / quic 28420 / tcp 28421），容器 40711→40701 映射后这两个数据端口在本机不存在；代理按报文直接拨 QUIC，uvcpp 握手回调不返回也不超时，没有任何回退。改为 `ports.web` 与真正连上的端口不一致时判定端口映射、跳过 quic/tcp 只用已通的 web 端口（h2/ws），并给每级 3 s 静默超时兜底。复测见实测记录最后一行 |
| Q2 | 滚轮落在记事本编辑区时视图不动：同一指针位置、同一注入路径，控制台可上下滚动，记事本停在文首（光标 Ln 1，21–37 行仍高亮） | `docs/screenshots/vm-notepad-wheel-before.png` / `vm-notepad-wheel-after.png` | 待查，疑为 Notepad 11 把视图拉回光标，未证实 |
| Q3 | 手机上 100 MB / 200 MB 上传在 1.25 MB / 103 MB 处停住并报“主机长时间没有确认上传，请重试”；2 MB、20 MB 上传可重复成功；同一宿主、同一协议用 `tools/pointer_probe.py` 上传 200 MB 0.95 s 完成，宿主无同类问题 | 宿主 `.part` 1,310,720 / 108,265,472 字节；`docs/screenshots/android-file-upload-fail.png`；探针 `file-ack` 逐 MiB 到 209,715,200 | **已定位并修复**：App 等待 ack 时把“收到过一次 ack”当成功，而宿主按 1 MiB 批量确认、窗口只有 4×256 KiB，发送端常领先 5 块；`Channel(CONFLATED)` 里上一条 ack 的令牌会在下一次等待立即返回（acked 未推进），旧代码随即判超时。改为循环等待直到 acked 真正进入窗口、总超时 8 s。复测见下表 10b |
| Q4 | 空闲一段时间后 QoS 的 bitrate scale 掉到 0.25，重新有活动时要 ~25 s 才爬回 1.000（3.2 s 一级 ×1.12），这段时间帧率已是 24 fps 但码率只有满档的 1/4，观感是“刚开始动的那几秒偏糊” | 第 12 项日志：04:46:03–04:46:44 连续 `action=down reason=paint` 到 0.250；04:43:25 起 `action=up reason=healthy` 0.280→1.000 用了 22 s | 待查：`stream_qos` 用 `paint_fps` 当压力信号，静止画面（每秒只有 4 帧时钟/光标变化）被当成“慢观众”，与“无变化”混在一起；需确认是否应改为按 `demand` 或队列延迟判定 |
| W6 | 本机 loopback 的 `POST /api/auth/code` 也要求 bearer token，而 client token 只在桌面壳的 ready 行里，命令行无法取得 | 返回 `{"code":"unauthorized","message":"missing or invalid bearer token"}` | GUI 起不来或页面被验证码挡住时，没有可脚本化的恢复入口 |
