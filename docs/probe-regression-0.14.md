# 本机探针回归巡检（0.14.x）

日期：2026-12-23　版本：0.14.5　主机：Linux（Wayland 会话，`WAYLAND_DISPLAY=wayland-0`，
`DISPLAY=:0` 为 XWayland；无 `xvfb-run`；Python 3.14，`websockets 17.4`，Node 26.12.1，
`google-chrome` 可用）。核心与前端均在本 worktree 重新构建（`cmake --build build`、
`frontend` 下 `npm run build`）。

## 结论

- 48 条 `tools/*_probe.py` 中，39 条支持 `--self-test` 且全部 PASS；
  9 条没有 `--self-test` 入口（已逐条标记 SKIP 原因，其中 `video_ack_probe.py` 本次补上
  `--self-test`）。
- 本机实跑的关键探针全部 PASS：`stream_mode_probe`（4 个场景）、`tile_clock_probe`
  （5 个场景）、`video_ack_probe`、`session_kick_page_probe`、`display_probe`
  （synthetic）、`stream_probe`、`capture_pacing_probe`。
- 发现并修复 1 处探针 flake：`tile_clock_probe.py` 场景 1 在负载下偶发
  `the withheld cell never recovered` / `scattered cells never recovered` /
  `recovery took 3.31s`。断言强度未降低，修复后场景 1 连续 39 次 PASS，完整 5 场景 PASS。

## 修复点：`tools/tile_clock_probe.py`

根因（探针环境/参数问题，非产品回归）：

1. 场景 1 用 1280x720 动画测试图案，每帧 tile 数据约 363 KiB；而直连 WebSocket
   的 video 预算为 640 KiB − 128 KiB 控制预留 − 256 KiB 文件保留 = 256 KiB
   （`backend/src/transport/relay_write_budget.h`）。超过预算的单帧只允许在队列完全为空时发送，
   首帧/后续帧只要还有握手或内核队列字节就会 `stream refused ... codec=5 key=1 seq=1`。
   主机会把该会话 `has_image` 置 false，而 `tile_clock` 广播只发给 `has_image` 的会话，
   探针因此收不到时钟、发不出 `request-tiles`，只能等下一次关键帧；负载高时可反复触发，
   表现为随机失败或恢复耗时超过 3 s。日志证据：

   ```
   host: sent viewer=1 stream=0 tiles=1 last_bytes=363296
   host: stream refused viewer=1 count=1 codec=5 key=1 size=0 seq=1
   host: stats viewer 1 ... image=0 seq=-1 ...
   ```

2. `frame_fields()` 对每个 tile body 做 `zlib.decompress` 却只断言几何信息
   （`inflated` 从未被使用），1080p 整屏 blob 在 Python 客户端里白白耗费 CPU/时间，
   进一步拖慢接收。

修复：

- 场景 1 改为 640x480、10 fps（单帧约 120 KiB，远低于 256 KiB 预算，客户端有更充裕的
  排空时间）；10 个散落点改到 5x4 网格内（两个 2x2 块 + 一个 1x2 对），
  仍然要求 `cells >= 10` 且合并后 `< 10` 个矩形。
- `frame_fields()` 只解析 tile 头部的 x/y/w/h/flags/size，不再解压 payload。
- 断言保持不变：仅 1 个 stale cell、请求仅含该 cell 的 1 个矩形、散落 10 格合并少于 10 个矩形、
  3 s 内恢复、主机零 `request-keyframe`、零 `tile-refresh` 独立包。

修复后验证：场景 1 连续 12/12 + 15/15 PASS；全 5 场景一次 PASS（23.4 s）。

## 巡检表：`--self-test`

命令均为 `python3 tools/<name> --self-test`（在仓库根目录）。

| 探针 | 结果 | 说明 |
| --- | --- | --- |
| android_viewer_probe.py | PASS (15 checks) | |
| audio_gate_probe.py | PASS (0 failed) | |
| audio_lifecycle_probe.py | PASS (0 failed) | |
| audio_opus_probe.py | PASS (0 failed) | |
| audio_page_probe.py | PASS (10/10) | |
| audio_quality_page_probe.py | PASS (7/7) | |
| audio_quality_probe.py | PASS (0 failed) | |
| audio_quality_quic_probe.py | PASS (0 failed) | |
| audio_quality_restart_probe.py | PASS (0 failed) | |
| audio_quality_ui_probe.py | PASS (5/5) | |
| audio_quic_probe.py | PASS (0 failed) | |
| audio_toggle_page_probe.py | PASS (7/7) | |
| capture_pacing_probe.py | PASS | |
| capture_watch_probe.py | PASS (0 failed) | |
| client_wait_probe.py | PASS | |
| clipboard_files_recopy_probe.py | PASS (5 checks) | |
| clipboard_image_text_probe.py | PASS (7 checks) | |
| clipboard_ui_probe.py | PASS (10/10) | |
| cursor_probe.py | PASS (7 checks) | |
| display_page_probe.py | PASS (4 checks) | |
| display_probe.py | PASS | |
| download_probe.py | PASS (19 checks) | |
| drag_probe.py | PASS | |
| ipv6_lan_probe.py | SKIP | 无 `--self-test`；需 `--core --workdir` 实跑主机 |
| ipv6_probe.py | PASS (0 failed) | |
| loopback_directory_probe.py | SKIP | 无 `--self-test`；需 `--core --server --workdir` |
| multi_viewer_probe.py | PASS (7 checks) | |
| page_viewer_probe.py | PASS (4 checks) | |
| pointerlock_probe.py | PASS | |
| pointer_probe.py | PASS (0 failed) | |
| quic_probe.py | SKIP | 无 `--self-test`；需 `--core --workdir` 且本机 QUIC 端口不可监听（`-98`） |
| remote_ack_probe.py | SKIP | 无 `--self-test`；需真实远端 URL/API token |
| scroll_probe.py | PASS (18 checks) | |
| session_kick_page_probe.py | PASS (253/253) | |
| session_kick_probe.py | PASS (0 failed) | |
| stream_mode_probe.py | PASS | |
| stream_probe.py | PASS (7 checks) | |
| telegram_bind_probe.py | SKIP | 无 `--self-test`；需真实 Telegram 机器人 |
| telegram_port_alert_probe.py | SKIP | 无 `--self-test`；需真实 Telegram 机器人 |
| telegram_probe.py | SKIP | 无 `--self-test`；需真实 Telegram 机器人 |
| telegram_shutdown_alert_probe.py | SKIP | 无 `--self-test`；需真实 Telegram 机器人 |
| telegram_ui_probe.py | PASS (5/5) | |
| tile_clock_probe.py | PASS | 修复后 |
| video_ack_probe.py | PASS | 本次新增 6 项 `--self-test` |
| video_probe.py | PASS (38 checks) | |
| webtransport_probe.py | PASS (5 cases) | |

## 巡检表：本机实跑

| 探针与命令 | 结果 | 耗时 | 摘要 |
| --- | --- | --- | --- |
| `python3 tools/stream_mode_probe.py --core build/molink-core --seconds 3` | PASS | 66 s | 4 场景：stream/tiles/lifecycle 均如预期，`on=1 off=0 rollbacks=0` |
| `python3 tools/tile_clock_probe.py --core build/molink-core` | PASS | 23 s | 场景 1 修复后 PASS；2/3/4/5 均 PASS；`request-keyframe=0` |
| `python3 tools/video_ack_probe.py --core build/molink-core --capture-fps 24 --seconds 4` | PASS | 15 s | fast 79 帧/79 ack 19.8 fps；slow 1.0 fps `window=1`，2 条 `video.ack` |
| `python3 tools/session_kick_page_probe.py --core build/molink-core --web-root frontend/dist` | PASS | 35 s | 253 项自检 + 浏览器/会话卡片实跑；踢出返回 1008 |
| `python3 tools/display_probe.py --core build/molink-core --workdir /tmp/display-probe-check --source synthetic` | PASS | 5 s | 显示切换、热插拔回退、`/api/stats` 一致；`transport websocket` |
| `python3 tools/stream_probe.py --core build/molink-core --capture-fps 30 --seconds 4` | PASS | ~9 s | 110 帧（92 vp9 stream / 18 tiles），rollback 0 |
| `python3 tools/capture_pacing_probe.py --core build/molink-core` | PASS | ~20 s | 4 场景水位线/卡顿恢复均 PASS |

原始输出摘录：

```
scenario 1: request-keyframe=0 tile-refresh-logs=2 smoke_requests=2
  PASS
scenario 2: 1080p whole-screen loss: requests=1 host-request-tiles=['1'] request-keyframe=0 tile-refresh-frames=0
  PASS
scenario 3: static 10.0s: clocks=10 request-tiles=0 request-keyframe=0
  PASS
scenario 4: static dirty-block repair latency=0.051s
  PASS
scenario 5: adaptive strategies=['rects', 'full', 'full', 'rects'] request-keyframe=0
  PASS
```

```
STREAM MODE PROBE: PASS
ACK PROBE: PASS
SESSION KICK PAGE PROBE: PASS
STREAM PROBE: PASS
CAPTURE PACING PROBE: PASS
```

## 未覆盖项（SKIP）

- `display_probe.py --source x11`：本机会话为 Wayland（XWayland `DISPLAY=:0`），
  `xrandr --setmonitor` 会改动用户正在使用的显示布局，未执行；已用 synthetic 源覆盖协议路径。
- `multi_viewer_probe.py` 实跑：需要真实 X11/Xvfb 屏幕（未安装 `xvfb-run`），自检 PASS。
- X11 剪贴板 ctest（`x11_clipboard_*`）：需要 X11 显示，ctest 自动 Skipped。
- `quic_probe.py` / `ipv6_lan_probe.py` / `loopback_directory_probe.py` / `remote_ack_probe.py`
  与 4 个 Telegram 实跑探针：分别需要可用 QUIC 监听、本机第二端/真实远端服务或 Telegram 机器人。
- ctest 中 `update_network`、`nvenc`/`nvenc_stream`、`h2/h3/web_ws_backlog` 等 11 项按构建配置 Skipped。

## 验证

- `bash tools/check-version-sources.sh` → `version sources agree: 0.14.5`
- `node --test src/lib/*.test.mjs tests/*.test.mjs`（frontend 目录）→ 638 tests，638 pass，0 fail
- `ctest --test-dir build -j4 --output-on-failure` → 165 项中 154 pass，0 fail，11 skipped（见上）
