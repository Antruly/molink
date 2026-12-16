# Wayland 支持

Linux 采集与输入有两条后端：

- **X11**（`x11_capture.cpp` / `x11_input.cpp`）：在 Wayland 会话里连的是
  XWayland，只能看到、也只能操作 XWayland 应用。
- **Portal**（`wayland_capture.cpp` / `wayland_input.cpp`）：通过
  `xdg-desktop-portal` 抓整个合成桌面、注入指针和键盘，原生 Wayland 应用
  也在画面里、也能操作。

core 启动时由 platform 层的 `current_display_session()`（`platform/display_session.h`）读
`XDG_SESSION_TYPE`、`WAYLAND_DISPLAY`、`DISPLAY`，分类规则是 `display/session_type.h`
里的纯函数；结果写一行 `display.session type=… capture=… input=…` 进诊断日志，Wayland
会话再补一条 `display.wayland` 说明。Wayland 会话先尝试 Portal；用户拒绝、Portal
不存在或超时后回落到 XWayland。
`/api/state` 的 `capture.backend` 会是 `wayland-portal` 或 `x11-shm`，
`welcome.tiles.embedded_cursor` 为 true 时画面里已经包含主机光标。

## 采集（ScreenCast + PipeWire）

1. 在 `org.freedesktop.portal.RemoteDesktop` 上建一个会话
   （`CreateSession`，必须带 `session_handle_token`）。
2. `SelectDevices` 申请键盘与指针，`persist_mode=2` 允许持久化。
3. `ScreenCast.SelectSources` 选择 `MONITOR`（单显示器），并请求光标模式：
   默认求 `HIDDEN`（`show_remote_cursor` 打开时求 `EMBEDDED`），被拒时换另一种
   显式模式；两种都被拒时省略 `cursor_mode` 再试一次，成功则继续在门户上采集
   （画面里没有光标），只有省略后仍失败才回落 XWayland。
4. `RemoteDesktop.Start` 弹一次系统授权框，结果里带 `streams`。
5. `ScreenCast.OpenPipeWireRemote` 拿到 PipeWire fd，`pw_stream` 以
   `BGRx/BGRA/RGBx/RGBA` 内存帧接入，转换成 BGRA 后走现有瓦片/视频编码。

Portal 调用使用 libdbus：`OpenPipeWireRemote` 返回的是 unix fd，sd-bus 不支持
fd 传递。整个会话共用一条连接（portal 会校验会话的调用方）。

采集线程直接跑 `pw_loop_iterate`，收到新帧时按目标帧率复制像素，再复用
X11 后端的 `build_changed_tiles` / `encode_capture_frame` 编码。静止桌面没有新
帧，不会空转；新观众加入或被请求关键帧时，会用最近一帧重发关键帧。

## 输入（RemoteDesktop Notify*）

同一个 Portal 会话上调用：

| 事件 | Portal 方法 |
|---|---|
| 绝对移动 | `NotifyPointerMotionAbsolute`（stream 内逻辑坐标） |
| 按键 | `NotifyPointerButton`（Linux evdev 按钮码） |
| 滚轮 | `NotifyPointerAxisDiscrete` |
| 键盘 | `NotifyKeyboardKeycode`（evdev 键码） |
| 文本 / IME | `NotifyKeyboardKeysym` |

键盘码由现有 keymap 提供（它存 X11 键码，减 8 就是 evdev）。鼠标坐标按
Portal 流的逻辑尺寸缩放；键盘事件、指针按下/抬起与移动都不等 D-Bus 回复，
拖动时不会把一次往返塞进输入路径。

> 首次授权时必须同时允许“共享屏幕”和“远程控制”。只共享屏幕时 Portal
> 返回 `devices=0`，核心会打印警告并回落到 XWayland 输入；重新授权（删除
> 配置目录里的 `wayland-portal.token`，或退出后重新连接）即可。

## 授权与持久化

- 第一次启动会弹一次系统对话框。GNOME 的对话框需要一个父窗口句柄才会上屏，
  无窗口的 core 因此临时创建一个 16×16 的 XWayland 窗口传给 Portal，对话框
  结束后立即销毁。
- `Start` 返回的 `restore_token`（单次使用）保存在
  `<配置目录>/wayland-portal.token`（0600），下次启动直接恢复，不再弹框。
- 用户拒绝或超时（`MOLINK_WAYLAND_TIMEOUT_MS`，默认 90000 ms）时本次运行回落
  XWayland；下一次 core 启动会再试。

## 残留会话

症状：上一次 core 被 `kill -9`、崩溃或被强制结束，没来得及对 Portal 调
`Close`；之后每次启动都打印

```
molink portal: session start failed: CreateSession failed: the portal rejected the request
```

随后 `/healthz` 的 `services.capture` 变成 `x11-shm`（`capture_note` 里带
`wayland capture unavailable: …`），在原生 Wayland 桌面上 XWayland 看不到
合成器画面，观众拿到的是空白页。GNOME 后端会把旧会话一直登记在
`xdg-desktop-portal-gnome` 里，直到它自己退出重建。

判据（三条同时成立才按残留会话处理，否则先查其他原因）：

1. `journalctl --user -u <core 单元> -o cat | grep 'molink portal:'` 里是
   `CreateSession failed: the portal rejected the request`，而不是用户取消
   （`cancelled` / `cancel`）或超时。
2. `/healthz` 的 `services.capture` 是 `x11-shm`，且 `capture_note` 以
   `wayland capture unavailable:` 开头。
3. 连续重启 core 仍不恢复。0.12.278 起 `CreateSession` 被拒会用新 token 再试
   一次（间隔 300 ms），所以单次失败不再等于残留；两次都被拒说明旧会话还在。

一次正常 `systemctl --user restart` 走 SIGTERM，core 的退出路径会自己
`Close`，通常不会制造残留；用 `kill -9` 或崩溃才容易留下。

手动恢复（任选其一，都不需要重装）：

```sh
# 推荐：只重启 GNOME 的门户后端，旧会话随之清掉
systemctl --user restart xdg-desktop-portal-gnome

# 或重启整个门户栈（GNOME 会按需拉起后端）
systemctl --user restart xdg-desktop-portal

# 然后再重启 core，确认 /healthz 回到 wayland-portal
systemctl --user restart <core 单元>
curl -fsS http://127.0.0.1:<端口>/healthz | jq -r '.services.capture'
```

回归检查用 `tools/portal_restart_check.sh`：连续重启三次，每次等 8 秒读
`/healthz`，要求每次都是 `capture=wayland-portal`；不一致时打印实际值与那
次启动的 `portal:` 日志行。默认单元是 `molink-dev.service`，端口从单元
`ExecStart` 的 `--port` 推导，`--unit` / `--runs` / `--url` 可覆盖。

```sh
tools/portal_restart_check.sh
# capture=wayland-portal
# capture=wayland-portal
# capture=wayland-portal
```

## 光标模式不可用

症状：`SelectSources` 连 `HIDDEN(1)` 和 `EMBEDDED(2)` 都被拒，日志是

```
molink portal: session start failed: SelectSources failed: ... Unavailable cursor mode 1；cursor mode 2 也不可用: ... Unavailable cursor mode 2
```

此前整段会话被放弃，采集回落到 `x11-shm`。本机（2026-12-17，xdg-desktop-portal
1.21.1 + xdg-desktop-portal-gnome 51.0）重启门户前后直接调用 `SelectSources` 的
记录：

| 门户状态 | 请求 `cursor_mode` | 返回 |
|---|---|---|
| 重启 `xdg-desktop-portal-gnome` 前 | `1` / `2` / 省略 | 均为 Response code 0 |
| 只重启 `xdg-desktop-portal-gnome` 后 | `1` | `org.freedesktop.portal.Error.InvalidArgument: Unavailable cursor mode 1` |
| 同上 | `2` | `org.freedesktop.portal.Error.InvalidArgument: Unavailable cursor mode 2` |
| 同上 | 省略 | Response code 0（成功） |
| 再重启 `xdg-desktop-portal` 前端后 | `1` / `2` / 省略 | 均为 Response code 0 |

只重启后端时，前端 `org.freedesktop.portal.ScreenCast` 的属性变成
`AvailableSourceTypes=0, AvailableCursorModes=0`（后端
`org.freedesktop.impl.portal.desktop.gnome` 仍报 `7/7`）；同时 `CreateSession`
正常成功，所以这不是 core 的残留会话，也不是 GNOME 改变了光标策略，而是门户前端
在后端重启后的能力缓存。重启前端（或整个门户栈）后属性恢复 `7/7`。

core 的应对：

1. 先按设置请求一种显式 `cursor_mode`，被拒后换另一种；
2. 两种都被拒时省略 `cursor_mode`（不把该键放进 options）再调用
   `SelectSources`，成功就继续采集，日志打一次
   `cursor mode unavailable, continuing without cursor`，画面里没有光标；
3. 只有省略后仍失败才回落 XWayland。此时错误以 `cursor mode unavailable:` 开头，
   与 `CreateSession` 连续被拒的 `CreateSession failed:` 区分，两种情况都会进
   `/healthz` 的 `services.capture_note` 和启动日志；成功降级时
   `capture_note` 是 `cursor mode unavailable; continuing without cursor`。

需要恢复光标时，重启整个门户栈：

```sh
systemctl --user restart xdg-desktop-portal
systemctl --user restart <core 单元>
```

## 能力边界

- 一次只抓一个显示器（Portal `multiple=false`）；多显示器请在对话框里选一个。
- 光标是嵌入画面的，页面会把本地指针隐藏，避免两个箭头。光标模式不可用时采集
  仍走门户，但画面里没有宿主光标。
- 剪贴板只有 X11 选区实现，在 Wayland 会话里这份选区就是 compositor 的 XWayland
  桥：GNOME / KDE 在两个剪贴板之间双向镜像，文本、`image/png` 与 `text/uri-list`
  文件列表都能过桥（GNOME 51 下用 `wl-copy` / `wl-paste` 与 X11 选区互测双向可用），
  所以原生 Wayland 应用也能被同步。桥只搬 compositor 愿意搬的格式；compositor 不跑
  XWayland 时没有 X11 选区，也就没有剪贴板同步。原生 Wayland 剪贴板协议
  （`ext-data-control` / `wlr-data-control`）尚未实现，启动摘要与 `/healthz` 的
  `services.clipboard_note` 会写明这份边界，而不是让功能看起来坏了。
- 组合键（Super、Alt+Tab 等）最终由 compositor 决定；Portal 能发键码，但
  compositor 可能把它当成全局快捷键。
- 文本输入走 keysym，个别字符取决于主机键盘布局；物理按键始终按物理位置。
- 安全桌面 / 锁屏由 GNOME 控制，Portal 会话在锁屏时可能暂停。

## 构建依赖

Linux 上可选依赖（CMake 检测不到时 `MOLINK_HAVE_WAYLAND=0`，其余功能不受
影响）：

```sh
sudo apt install libpipewire-0.3-dev libspa-0.2-dev libdbus-1-dev
```

X11 回退仍需要 `libx11-dev libxext-dev libxtst-dev`。

## 排障

- `molink portal: session start failed: ...`：看具体 D-Bus 错误；常见的是
  Portal 服务没起来（`systemctl --user restart xdg-desktop-portal`）。
- `the portal granted no keyboard or pointer devices`：授权框里没勾远程控制。
- 画面是黑的：确认 `/api/state` 的 `capture.backend`；如果仍是 `x11-shm`，
  说明 Portal 没被采用（拒绝、超时或依赖缺失）。
- 日志里 `capture.wayland` 前缀是采集侧，`molink portal:` 是会话侧。
