# 与参考实现的功能对照

对照基准：参考实现（`51f9439`，只读对照）。
我方：0.12.331（对照时的 `main`；#70 起的切片均已合入）。

这份文档只记录**有代码证据**的结论；没有验证过的项目标「未验证」，不猜。

## 一、结论

**强于参考实现的地方**

| 项 | 证据 |
|---|---|
| 脏区网格（128 px cell + tile 时钟） | `backend/src/capture/capture.cpp` `update_cell_clock`；参考实现整屏编码（`src/server/video_service.rs:818-886`） |
| 输入后立即采集 | `capture.h` `pending_input_us()` + `wait_until()`；参考实现只按帧间隔取帧 |
| 嵌套 RDP 剪贴板识别 | `windows_clipboard.cpp` 识别 `mstsc.exe` / `TscShellContainerClass` / RDP 临时路径；参考实现无专门处理 |
| 平台原生虚拟文件 | Windows OLE `IDataObject`（`windows_virtual_clipboard.cpp`）、Linux FUSE（`x11_clipboard_fuse.cpp`）、`IStream` 按 256 KiB 拉取 |
| 输入错误可诊断 | `bad_input` 带具体 code + 5 s 限流 + 诊断日志；参考实现只写日志 |
| 路径穿越 / Windows 保留名校验 | `file_transfer.cpp` `parse_relative_path` + `is_reserved_name`；参考实现只查 `..` |

**仍落后于 参考实现的地方**

| 项 | 现状 | 参考实现|
|---|---|---|
| Wayland | 采集走 xdg-desktop-portal（PipeWire），输入走 portal RemoteDesktop（`backend/src/input/wayland_input.cpp`，backend 名 `wayland-portal`）；剪贴板仍无后端 | uinput + RemoteDesktop portal，`wayland-data-control` 剪贴板 |
| 硬件编码 | 只有 NVENC | VAAPI / VideoToolbox / Media Foundation |
| 前端解码 | 主线程 WebCodecs + canvas2D 双拷贝 | Rust 侧解码直写 GPU 纹理 |
| 端到端加密 | 只有 relay 外层 TLS + 目录下发证书 pin | NaCl box 交换会话密钥，relay 无法解密 |
| 远程打印 / 白板 / 会话录像 | 无 | 有 |

## 二、逐项对照

> 本轮按代码复核：Wayland 注入、X11 damage、端口转发三行原文已过期，按实现改写；多显示器、目录结构、IP 白名单在 0.12.331 一侧已同步；`kMaxLazyFiles` 仍是 8，未改。

### 采集与编码

| 能力 | 我方 | 参考实现| 判定 |
|---|---|---|---|
| X11 采集 | XShm 整屏抓取 + XDamage 订阅（`platform/x11_damage.cpp`，独立 socket；无 damage、无输入且距上次整屏读不足 1 s 时跳过读帧） | `libs/scrap` X11 | 对等（静态桌面不空转，抓取路径不同） |
| Windows 采集 | DXGI Desktop Duplication + GDI 回退 | DXGI + GDI 回退 | 对等（HDR tonemap 仍缺） |
| 脏区 | 128 px cell 网格 | 整帧 | **我方更好** |
| 帧节奏 | 绝对 deadline 网格（#71） | `sleep(spf - elapsed)` | 对等 |
| 输入触发采集 | 有（30 ms 下限） | 无 | **我方更好** |
| 硬件编码 | NVENC | NVENC / VAAPI / VT / MF | 落后 |
| 码率原地调节 | `set_bitrate`（#71） | `set_quality` | 对等 |
| 关键帧请求 | 会话 1 s 节流 + PLI 接入 | GOP 极大 + 解码失败重启 | **我方更稳** |
| 多显示器热插拔 | X11/Windows 每秒重枚举并比对布局，变化即向所有会话广播 `display`（`reason=hotplug/resize/rotate`），被拔掉的采集目标回退主屏（`platform/display_layout.h`、`x11_capture.cpp` `sync_displays`） | 每秒检测并广播 | 对等（热插拔尚无自动化验收，`tools/display_probe.py` 只覆盖切屏） |
| 光标 | 独立 shape + 位置；位置按 33 ms 轮询，shape 仍 100 ms（0.12.329，见 `tools/cursor_probe.py`） | 独立通道，33 ms | 对等 |

### 传输

| 能力 | 我方 | 参考实现| 判定 |
|---|---|---|---|
| 视频队列 | **丢最旧 delta**（#71） | 队列深度 1 | 对等 |
| TCP 背压 | 只丢视频，不断链（#71） | 阻塞采集 | 对等 |
| 自适应 | 2 窗口 + 3 s 驻留 + 排队时延判据（#71） | 扣除 RTT 的排队时延 | 对等 |
| 直连 / 中继 | ICE + TCP 回退 | 同 | 对等 |
| 端口转发 | 有：本机常驻监听 → 会话隧道 → 对端目标（`port_forward.cpp`，`/api/portmap` 增删改查，`forward-open/-ok/-fail/close` 控制消息；会话重连时 `attach_link()` 接上新链路，监听不重建） | 有 | 对等 |
| E2E 加密 | 无 | NaCl box | 落后 |

### 输入

| 能力 | 我方 | 参考实现| 判定 |
|---|---|---|---|
| 键位映射 | **物理位**（evdev+8 / scan code，#73） | Map / Translate / Legacy 三模式 | 对等（模式切换仍缺） |
| 桌面 IME | 有（#73） | Unicode / 序列输入 | 对等 |
| 修饰键对账 | 会话级 held + 10 s 超时释放（#75） | 每条事件修正 + 360 s 上限 | 对等 |
| CapsLock/NumLock 同步 | 观看端在锁键变化后的首个按键上带 `caps`/`num`，宿主对齐并在会话结束时恢复（0.12.331）；观看端按锁键本身时不对该锁前置对齐（0.12.333，否则连按两下）；`caps`/`num` 只取自真实键盘事件，页面合成按键（壳的按键条）不带（0.12.334） | 事件带锁状态 | 对等（Windows 壳与 Android 都跑同一份前端页面 `frontend/`，真实按键因此同样上报；只有合成按键走旧行为） |
| 小键盘 NumLock | 观看端报状态时跟随（NumLock 关注入导航键）；不报状态的老客户端仍强制出数字 | 跟随客户端 | 对等（新客户端） |
| 滚轮 | float + 累积（#75） | WHEEL_DELTA 归一 | 对等 |
| 侧键 | 支持（#75） | 支持 | 对等 |
| 相对鼠标 / 指针锁定 | 两端已通：`input` 事件的 `k:"rel"` 带归一化位移，X11 `XTestFakeRelativeMotionEvent`、Windows `SendInput` 相对移动、macOS `CGEvent` 写 `deltaX/deltaY`，`welcome.input_relative` 宣告可用性（0.12.347，功能套件用宿主自己的 `cursor-position` 核对 10% 位移）；观看端页面按同一宣告提供「锁定指针」，锁定后一帧合并一条 `rel`、按键不带位置、远端光标按 `cursor-position` 绘制（0.12.351，`pointer-rel.test.mjs` 覆盖合并/舍入/关闭） | 完整 | 对等（Wayland 只有绝对定位，不提供开关） |
| 多显示器坐标 | 每次注入前重设矩形（#75） | 每次 remap | 对等 |
| Wayland 注入 | portal RemoteDesktop：绝对指针、按键、滚轮（`input/wayland_input.cpp`，backend `wayland-portal`）；相对运动仍无 | uinput / portal | 部分追平 |

### 剪贴板

| 能力 | 我方 | 参考实现| 判定 |
|---|---|---|---|
| 文本 | 双向（#74 按复制事件判定） | 双向 + owner 标记 | 对等 |
| 图片 | PNG 双向（#79） | 支持 PNG/SVG | 对等 |
| 富文本（HTML） | X11 读写的 `text/html`，Windows 读写的 `HTML Format`（CF_HTML 帧，含偏移头部），macOS 读写的 `public.html`（片段本身，读到 CF_HTML 帧时用同一 codec 解帧）；协议 `clipboard` 与 `clipboard-sync` 都带可选 `html`、`welcome.clipboard_html` 宣告（0.12.335–0.12.339）；观看端把两种格式写回本机剪贴板（`ClipboardItem`），也用 `navigator.clipboard.read()` 读本机 HTML 上行（无权限时降级为纯文本） | 支持 HTML/RTF | 接近（三端宿主读写与观看端双向已通，差 RTF） |
| RTF | 无 | 支持 | 落后 |
| 文件（Windows） | OLE `FileContents` + `CF_HDROP` | `FILEDESCRIPTORW` + `FILECONTENTS` | 对等 |
| 文件（Linux） | `text/uri-list` + FUSE 挂载 | `text/uri-list` | 对等 |
| 文件（macOS） | 真实路径（无虚拟） | `NSPasteboardItemDataProvider` | 落后 |
| 回显抑制 | owner + 序列号 + 内容窗口 | owner 格式位 | 对等 |
| 与其它远控共存 | owner 判定 + 采纳外部变化（#74） | owner 标记 | 对等 |
| 多会话路由 | 前台租约 + 最近输入 + 显式广播开关（#74） | 显式 opt-in | 对等 |
| X11 PRIMARY | 远端文本同时占用 PRIMARY，宿主中键即可粘贴（0.12.328）；宿主自己的选区不外发，免得每次选中都覆盖观众剪贴板 | 有 | 部分追平（粘贴方向） |

### 文件传输

| 能力 | 我方 | 参考实现| 判定 |
|---|---|---|---|
| 断点续传 | 有（#78） | 有（`.download` + digest） | 对等 |
| 丢块恢复 | ack 信用窗口（#70） | per-file digest + confirm | 对等 |
| 临时文件隔离 | 每实例唯一名（#70） | 每 job 独立 | 对等 |
| 路径安全 | 穿越/保留名/symlink（+ 可选沙箱 #78） | 仅 `..` 与 symlink | **我方更严** |
| 大文件 | 8 GiB 上限 | 无上限 | 落后（可配置化） |
| 中文文件名（Windows） | UTF-8 统一（#70） | Rust 原生 | 对等 |
| 目录结构 | UTI 列表递归展开，保留目录条目（含空目录）与相对路径；粘贴端按相对路径落盘（`x11_clipboard.cpp` `parse_uri_list`、`windows_clipboard.cpp` 递归、`clipboard_stage.cpp`） | 保留 FILEDESCRIPTOR 属性 | 对等 |
| 0 字节文件 | 保留：目录按 `is_dir` 排除，空文件照常同步（0.12.327） | 正常传输 | 对等 |
| 8 文件上限 | 有（`clipboard_lazy.h` `kMaxLazyFiles = 8`，超出回 `too_many_files`） | 无 | 落后 |

### 安全

| 能力 | 我方 | 参考实现| 判定 |
|---|---|---|---|
| 验证码 | 6 位、单次/多次、20 天轮换 | 6 位 | 对等 |
| 失败限流 | 5 次起 30s→21600s，第 6 轮永久 | 同级别 | 对等 |
| 2FA | TOTP（#77） | TOTP | 对等 |
| 按功能授权 | 10 项能力位 + 只读/协助预设（#77） | Keyboard/Clipboard/Audio/File/... | 对等 |
| 连接上限 | 全局 64 / 单 IP 16（#77） | 64 / 16 | 对等 |
| IP 白名单 | 有：CIDR（IPv4/IPv6，v4-mapped 互认），环回恒放行，非法列表对非环回 fail closed（`net/ip_allowlist.h`）；读 hello 之前就按 peer 地址拒绝并记 `reason=allowlist`（`session_controller.cpp`） | 有 | 对等 |
| E2E | 无 | 有 | 落后 |

### 音频与其它

| 能力 | 我方 | 参考实现| 判定 |
|---|---|---|---|
| 音频编码 | 裸 PCM（默认 24 kHz 单声道 ≈384 kbps）；观众声明 `audio.opus` 时改发 20 ms Opus 包（单声道 32 kbps / 立体声 64 kbps，0.12.330） | Opus ~64 kbps | 追平（Windows 宿主待 bundle libopus，仍为 PCM） |
| 静音门 | 有（-60 dBFS 连续 5 包停发，#88） | 有 | 对等 |
| 语音通话 | 有（裸 PCM，无 AEC） | 有 | 对等 |
| 聊天 | 有 | 有 | 对等 |
| 远程打印 / 白板 / 录像 | 无 | 有 | 落后 |

## 三、本轮修复清单

见 `CHANGELOG.md` 与对应 PR：

- #70 文件上传 ack 节奏、临时文件唯一名、Windows UTF-8
- #71 egress 新帧优先、TCP 不断链、QoS 驻留、X11 绝对排帧、编码器原地改码率
- #73 物理键位注入、桌面浏览器 IME
- #74 重复复制必同步、前台租约、广播默认关、不外泄主机路径
- #75 会话级按键释放、批量不吞 key-up、滚轮精度、侧键、分辨率后坐标
- #77 两步验证、按功能授权、连接上限
- #78 断点续传、可选写入沙箱
- 0.12.330：宿主音频按会话协商发 Opus（20 ms 包，单声道 32 kbps）
- 0.12.331：观看端 CapsLock/NumLock 跟随（`caps`/`num` 随键上报），宿主对齐并在会话结束时恢复
- 0.12.332：采集存活判定改成「有没有桌面观众」——拉流的观众不必先声明解码器，附件观众不会再看到 `paused`，无人观看时仍照常休眠（`tools/capture_watch_probe.py` 两个方向都断言）

## 四、剩余差距的处理顺序

1. 观看端读取本机 HTML 上行（宿主三端读已通，观看端还只写回不回传）
2. 观看端本地文件的富文本/虚拟文件接线（macOS 虚拟文件仍无）
3. Windows 宿主随包带 libopus（其余音频已追平）；真机扬声器验收
4. 相对鼠标 / 指针锁定（Wayland 目前只有绝对指针）
5. 前端 Worker + WebGL、VAAPI / VideoToolbox
6. Wayland 剪贴板（data-control）与运行时检测提示
7. E2E 会话密钥
8. 远程打印（按需）；白板、会话录像未排期

已落地、不再排期：多显示器热插拔与主屏判定（缺自动化验收）、IP 白名单、端口转发。
