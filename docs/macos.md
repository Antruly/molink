# macOS 宿主（M3）

M3 的目标是让 macOS 作为**被控端**工作：采集、注入、剪贴板、薄壳。本文记录实现落在哪、
哪一部分有门禁、哪一部分只能在一台真正的 Mac 上验收。

## 1. 实现位置

| 能力 | 实现 | 后端名（`/healthz`） |
| --- | --- | --- |
| 采集 | `backend/src/capture/macos_capture.mm` | `coregraphics`（无权限时回退 `synthetic`） |
| 注入 | `backend/src/input/macos_input.cpp` | `cgevent` |
| 剪贴板 | `backend/src/clipboard/macos_clipboard.mm` | `nspasteboard` |
| 远端光标 | `backend/src/capture/macos_cursor.mm`（形状由 `NSCursor` 取，位置由 `CGEvent` 取） | — |
| 电源（连接期间保持亮屏） | `backend/src/platform/platform_display_awake.cpp` | — |
| 薄壳 | `shell/macos/main.mm`（AppKit + 菜单栏图标 + 同一个 Web 前端） | — |

这些文件全部由 `backend/CMakeLists.txt` 的 `if(APPLE)` 段编进 `molink-core`，共享代码里
没有按平台分叉的运行时逻辑（平台门禁 `tools/check-platform-branches.py` 守着这条）。

## 2. 已有的门禁

CI 的 `macos-core` job 在 `macos-latest` 上（`ci.yml` 由 tag 发布与手动
`workflow_dispatch` 触发；PR 上跑的是 Functional / Platform gates / Version sources，
不含编译矩阵，这是为了不让每个 PR 排 20–40 分钟）：

1. 从源码构建 libuvcpp（校验 `UVCPP_OPENSSL_ENABLE`），再装一份 libuv；
2. 构建 `molink-core` 并 `--version`（平台层编译/链接的硬门槛）；
3. 构建并运行平台中立的单测，外加 `macos_clipboard`（见下）。

`macos-shell` job 构建 `shell/macos` 并用 `--smoke-test` 真启动一次：进程建窗口、
WKWebView 加载本地页面，导航完成后打印 `SHELL_SMOKE_OK title=...` 并以 0 退出，
超时或导航失败则打印 `SHELL_SMOKE_FAIL` 以 1 退出。最近一次成功记录（`CI` run 48791340458，
2026-12-11）：`macos-shell` 13:22:20Z→13:22:45Z 成功，`macos-core` 13:22:18Z→14:11:38Z 成功。
（启动冒烟随本次 CI 改动加入，下一次 tag/dispatch 的 CI 给出这一步的结论。）

宿主 runner 不是无限的：同一天的 run 48864112389 里 `macos-shell` 排队 15 分钟没拿到
runner 就被取消，`macos-core` 1 分 48 秒跑完。判断「macOS 能不能构建」要看 job 有没有拿到
runner，而不是看整次 run 的结论——一次 push 的 macOS job 被取消，其余六项照样可以绿。

## 3. `macos_clipboard` 运行时冒烟

`backend/tests/macos_clipboard_test.mm` 走宿主编出来的同一个 `clipboard_service`：

- `make_macos_clipboard()` 返回服务，`available()` 为真，`backend() == "nspasteboard"`，
  `supports_rich_text()` 为真（`welcome.clipboard_html` 因此为 `true`）；
- 一段含中文和换行的 UTF-8 文本 `set_text` 后 `request_text` 原样读回；
- 70 字节的 1x1 PNG `set_image` 后 `request_image` 读回的字节**完全一致**（直接走
  `NSPasteboardTypePNG`，若落进 TIFF 转码分支字节会变），IHDR 仍是 1x1；
- 富文本：`set_rich_text` 后 `request_rich_text` 读回同样的 `text` 与 `html`，再用原生
  AppKit（不经后端）读 `NSPasteboardTypeHTML`，字节与小写片段**完全一致**——这是别的应用
  粘贴时会读的那一格；
- 之后一次纯文本 `set_text` 必须把 `public.html` 清掉（粘贴得到纯文本，而不是上一次的格式）；
- 超过 `kMaxClipboardHtmlBytes` 的 html 直接丢弃，文本照常发布；
- 别的平台写进同一格子的 CF_HTML 帧（带 BOM、尾部 NUL）由可移植 `cf_html` 解码成片段，
  宿主不会把 `Version:` 头部发给观看端；
- 之后文本仍能往返（图片和文本共用一个 change，编辑器粘贴文本不受影响）；
- 结束时把开始前的文本写回去。

它会替换剪贴板，所以和 Windows/X11 的剪贴板测试一样用环境变量把关：
`MOLINK_CLIPBOARD_MACOS_TEST=1` 才执行，否则退出 77 由 ctest 记为 skip。CI 的
`macos-core` job 设置这个变量，所以每次 CI 运行（tag 发布或手动 dispatch）都会真跑一次。
PR 上不跑这个 job，改动 `macos_clipboard` 或 macOS 平台的 PR 应手动
`gh workflow run ci.yml --ref <分支>` 取一次 macOS 证据再合并。

## 4. 远端光标

macOS 上指针不画进画面（`embedded_cursor()` 为假）。打开设置的 `show_remote_cursor` 后，
宿主把形状和位置作为 `cursor` / `cursor-position` 消息发给页面，由页面自己画——与 X11
后端同一套路，页面因此没有一帧的滞后：

- **形状**：`NSCursor.currentSystemCursor` 的 `image` 画进预乘 BGRA 的 `CGBitmapContext`，
  再由 `backend/src/capture/cursor_pixels.cpp` 转成线上要的非预乘 RGBA（Windows DIB 走同
  一个转换）；热点按 Retina 比例从点换算成像素。
- **位置**：`CGEventGetLocation` 给全局点坐标，减去被采显示器的 `CGDisplayBounds` 原点，
  再乘 `scale` 得到采集像素坐标。指针不在被采显示器上时 `valid=false`，页面隐藏远端光标。
- **节流**：10 Hz，与 X11 相同；形状哈希（`cursor_shape_serial`）不变就不重发形状。

门禁：`backend/tests/cursor_pixels_test.cpp` 是平台中立的，Linux/Windows/macOS 都跑；
`backend/tests/macos_cursor_test.cpp` 在 macOS 上真读系统光标，没有窗口服务器的 runner
返回 77 记为 skip 并在日志写明原因。真机上还要确认 Retina 缩放和热点在两次会话里一致。

## 5. 指针拖动

按住键拖动时，指针移动必须发成 `kCGEventLeftMouseDragged` / `kCGEventRightMouseDragged` /
`kCGEventOtherMouseDragged`。只发 `kCGEventMouseMoved` 时窗口服务器会移动指针，但应用收不到
`mouseDragged:`，于是拖窗口、拖选区、拖滚动条在 macOS 上全部无效——这是 0.12.272 修掉的行为。

- 事件类由「哪个键先按下」决定：`backend/src/input/pointer_buttons.h` 按按下顺序记录按键，
  `drag_button()` 给出拖动归属的键；拖动中途松开第二个键不会把事件类换掉。
- 协议的 1/2/3/4/5（左/中/右/后退/前进）映射到 CoreGraphics 的 left / center / right /
  other 3 / other 4，按键、拖动、断开时的 `release_all` 共用同一张表。
- 门禁：`backend/tests/pointer_buttons_test.cpp` 是平台中立的单测（Linux/Windows/macOS 都跑），
  卡住「先按下的键一直拥有拖动」这条规则；真机上的拖动（窗口、文本选区、滚动条）仍需在 Mac 上验收。

## 6. 薄壳托盘与单实例

关闭窗口只是把它藏起来（`applicationShouldTerminateAfterLastWindowClosed` 在正常启动时
返回 NO），菜单栏图标就是把它找回来的入口：

- 首个实例在启动时创建 `NSStatusItem`，图标用 SF Symbol `macwindow`（模板图像，跟随
  明暗菜单栏），取不到时退回文字 `moLink`；
- 菜单两项：「显示 moLink」（把窗口重新置前）与「退出 moLink」；
- 通过 `--url` 打开的第二窗口（页面里 `window.open` 出来的）不再创建图标，避免一次
  会话挂出一排菜单栏项；
- 单实例 socket 仍在：后来的进程发 `show` 后退出，由首个实例处理（启动冒烟不做这一步，
  真机验收见 `docs/release-checklist.md`）。

门禁：`macos-shell` job 的 `--smoke-test` 走的是 url 路径，这里也创建一次图标，并在成功行
里带 `tray=1`（`NSStatusBar` 给出按钮才算 1）；CI 用
`grep 'SHELL_SMOKE_OK title=... tray=1'` 卡住这条。它证明的是「菜单栏项能被创建」，
不证明点击行为与真机 Dock/菜单栏布局。

## 7. 还没有门禁的部分

- **采集**：ScreenCaptureKit 需要「屏幕录制」TCC 授权。托管 runner 没有、也无法授予，
  所以 CI 只能证明代码编译链接、合成帧回退可用。真实桌面采集要在真 Mac 上打开授权后验收：
  `/healthz` 的 `services.capture` 应从 `synthetic` 变为 `coregraphics`。回退原因也走
  `/healthz`：`services.capture_note` 在采集不是原生的那一层写明理由（缺授权时是
  `screen recording permission is not granted (…)`，`--no-capture` 时是
  `capture disabled by configuration`，Wayland 回退保留 portal 的错误），字段只在有理由时
  出现，真机授权到位后消失。`tools/functional_suite.py` 卡住「`*_note` 只能是解释、
  不能是空串」，并用一个 `--no-capture` 宿主验证该字段确实带理由。
- **注入**：CGEvent 需要「辅助功能」授权。托管 runner 的会话没有可注入的桌面，注入成功
  与否无法在 CI 里区分「权限缺失」和「代码错误」，因此不做假通过。为了让宿主自己先说清
  这件事，`cgevent` 后端在缺授权时把原因写进 `/healthz` 的 `services.input_note`
  （启动时同时打一行 `molink input: ...` 和一条 `input.permission` 诊断日志）；授权到位
  后该字段消失。判断依据是 `AXIsProcessTrusted()`，每次请求实时读取，运行中授权/撤销都
  不需要重启。真机验收时先确认没有 `input_note`，再做一次点击与按键；拖动窗口和文本选区也在
  这里验收，宿主的 `input.drag` 日志应为一次 started、连续 move、一次 ended，且画面不冻结。
- **薄壳**：CI 只证明它能启动窗口、加载一个本地页面，并拿到一块菜单栏按钮（`tray=1`）；
  托盘的点击/隐藏交互、单实例聚焦，以及启动内嵌 core 与真实前端仍需真机验收。

采集、注入、薄壳这三项的真机验收步骤记在 `docs/release-checklist.md`；在拿到真机结果之前，
M3 只能算「平台层可构建、剪贴板、光标与薄壳启动可验证」。
