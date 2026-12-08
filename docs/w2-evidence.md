# W2 远端画面取证截图
脚本 `tools/capture_session_png.py`：用 Chrome + CDP 驱动真实页面，无需 Playwright。
用法：`python3 tools/capture_session_png.py --id 127.0.0.1:40701 --code 734694 --out /tmp/session.png`
前置：本机 core 在跑（默认 `http://127.0.0.1:40701/`）、宿主在线、验证码有效、装有 `websockets` 与 Chrome/Chromium。
`--id` 可填 `host:port` 或 9 位设备 ID；成功打印 `canvas=<w>x<h> url=<url>` 并写出 PNG；60 秒无 canvas 退出码 2，打印页面文本前 200 字。

本机真实运行（core 0.12.159，宿主在线）：
```
$ python3 tools/capture_session_png.py --id 127.0.0.1:40701 --code 734694
clicked: 连接
warning: the canvas stayed blank; saving what is on screen
canvas=1920x1080 url=http://127.0.0.1:40701/
saved /tmp/session.png (12891 bytes)
```
本机宿主是 Wayland 且桌面门户授权未完成，画面本身全黑（故有 blank 警告）；取图链路已用同脚本连 `--no-capture` 合成画面 core 验证，截到彩色画面（`canvas=640x360`）。

常见失败：
1. 宿主离线/验证码过期 → 页面停在“连接中…”，退出码 2；取最新验证码或等宿主上线。
2. Wayland 门户授权未完成 → canvas 全黑（本机现状）；重启宿主并在系统弹框允许共享屏幕。
3. 端口/服务不对 → 连接被拒或无连接表单；核对 `--url/--id`，`curl http://127.0.0.1:40701/api/state` 应返回 JSON。
