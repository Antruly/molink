# M1 / M2 收口记录

> 结论：M1（平台抽象）与 M2（能力协商 + 通道复用 + QUIC 数据面）在 main 上已全部落地，
> 验收项都有可重跑的门禁。M2 之后剩下的是 M3（macOS 采集/注入/剪贴板，需要 macOS
> 构建机）与两项明确推迟的能力（QUIC 0-RTT、原生 Wayland 剪贴板）。
> 本文只记录「在哪实现、怎么验证、测得什么」，验收数字取自主分支最近一次全量门禁。

## 1. M1：platform 层是唯一按平台分叉的地方

| 能力 | 接口 | 本平台实现 |
| --- | --- | --- |
| 采集 | `capture/capture.h` | `capture/windows_capture.cpp`、`capture/x11_capture.cpp`、`capture/wayland_capture.cpp`、`capture/macos_capture.mm` |
| 注入 | `input/input.h` | `input/windows_input.cpp`、`input/x11_input.cpp`、`input/wayland_input.cpp`、`input/macos_input.cpp` |
| 剪贴板 | `clipboard/clipboard.h` | `clipboard/windows_clipboard.cpp`、`clipboard/x11_clipboard.cpp`、`clipboard/macos_clipboard.mm` |
| 音频 | `audio/audio.h` | `audio/windows_audio.cpp`、`audio/pulse_audio.cpp`（`dlopen`，缺库降级为无音频） |
| 显示器 | `platform/display_layout.h` | 纯函数（DXGI / XRandR / ScreenCaptureKit 各自喂自己的列表） |
| 档案/路径/进程/服务 | `platform/platform.h` | `platform_*` 按平台命名的编译单元 |

约束由两个秒级门禁守住，PR 与 main push 都跑：

```
python3 tools/check-platform-branches.py   # platform branches ok
python3 tools/check-platform-includes.py   # platform includes ok
```

`check-platform-branches.py` 允许的行为只有：`platform/` 内的分支、按平台命名的编译单元
（构建时只编译本平台那一份）、只包 `#include` / `static_assert` 的条件块。其余共享代码里
出现平台条件就是红灯。

关于「`transport/direct_proxy.cpp` 里 16 处预处理分支」：逐条核对后全部是构建特性开关，
不是平台分支——`UVCPP_QUIC_ENABLE`、`MOLINK_HAVE_H2_WS`、`UVCPP_OPENSSL_ENABLE` 和
VPX/dav1d 可用性，同一份代码在任意平台都会走同一判定。平台门禁因此对它们不报错，
也不应报错。

平台服务在 `/healthz` 里按统一名字回报（`capture` / `input` / `clipboard` / `audio`），
`platform::name()` 同时进启动摘要与 `/api/state`；能力不可用时有 `clipboard_note` 之类的
边界说明，而不是静默为空。

## 2. M2：能力协商、通道复用、QUIC

| 项 | 实现 | 验收 |
| --- | --- | --- |
| 能力协商 | `hello.capabilities`（对象与平铺双写）+ `welcome.viewer_capabilities` 回显 + `welcome.codecs_refused`，规则见 `docs/protocol.md` §4.1.2 | `tools/functional_suite.py` 的通道/编码器拒绝用例 |
| 通道声明 | `capabilities.channels`，宿主按交集裁掉未声明的通道，`welcome.channels_declared` 区分新旧客户端（§4.1.3） | 同上：不带 `files` 通道时 `browse` 回 `channel_off` |
| 通道复用与背压 | 每通道独立有界队列，调度器在一次 drain 中单通道失败只跳过该通道（`docs/media-transport-rebuild.md` §「背压隔离」） | `ctest` 的 `file_transfer_backpressure`、调度器压力回归 |
| QUIC 数据面 | `transport/dataplane.{h,cpp}` 纯函数决策 + 回落矩阵（`docs/m3-quic.md` §2–3） | `tools/quic_probe.py --loss 0.03 --reorder 0.01` |
| 重连 | welcome 发放 `session_token`，重连 `method=resume` 不再消耗验证码 | functional suite 的「重连首帧 ≤1.5 s」与 quic_probe 的 p95 预算 |

主分支最近一次全量门禁（`Functional` / linux，main @ 0.12.243）：

```
ok: /healthz reports the four platform services
    ({'audio': 'none', 'capture': 'x11-shm', 'clipboard': 'x11-selection', 'input': 'xtest'})
ok: first frame reached the wire within 800 ms (6 ms)
ok: reconnect reached the first frame within 1.5 s (10.2 ms, welcome at 1.3 ms)
ok: host resident set stays under the 600 MB budget (58159104 bytes)
note: 1 monitor(s), capturing #0 1280x1024
ok: browse with the files channel lists the root (listing, 24 entries)
ok: terminal channel echoed the command output (164 bytes)
ok: audio without the audio channel is refused (channel_off: …)
```

QUIC 3% 丢包 + 1% 乱序（同一 job 的下一步）：

```
ok: lossy relay 127.0.0.1:46526 -> quic 127.0.0.1:57275 (loss 3.0%, reorder 1.0%)
video: 128 frames in 8.0 s (16.0 fps), max gap 152 ms, 163.1 KiB/frame
relay to_host:   dropped 2.90%, reordered 0.79%
relay to_client: dropped 2.85%, reordered 0.90%
reconnect latency p50=5.0ms p95=5.1ms (5 samples, budget 1500ms)
sha256 (source) = sha256 (host copy) = sha256 (download)
session transport=quic path=direct protocol=quic   ×6
session transport=ws   path=direct protocol=websocket   ← 回落行的标签与原因如实
quic probe: PASS
```

音频通道的协商与拒绝语义被上述门禁覆盖；真正的 PCM 回环（PulseAudio monitor）
需要宿主有声卡，CI runner 上没有，因此该 job 报 `audio_unavailable` 而不是失败。
完整回环验收见 `docs/linux-audio.md` §4。

## 3. 本机复核（今天，0.12.243 + 本次改动）

```
cmake --build backend/build      → 100% Built target molink-core
ctest --test-dir backend/build   → 100% tests passed, 0 tests failed out of 122
python3 tools/check-platform-branches.py → platform branches ok
python3 tools/check-platform-includes.py → platform includes ok
./tools/check-version-sources.sh         → version sources agree
```

本机没有 OpenSSL 开发包，core 编出来是没有 TLS 的版本：QUIC/HTTP3/TCP 数据面永远起不来。
以前在这台机器上跑 `tools/quic_probe.py` 会得到 8 条互相矛盾的失败（例如
「no `session transport=quic` line」），实际原因是构建缺依赖。现在探针读 core 自己打印的
`molink tls: this build has no OpenSSL` 判定，直接给出一条跳过：

```
$ python3 tools/quic_probe.py --core backend/build/molink-core --workdir /tmp/x
quic probe: SKIP (this core was built without OpenSSL, so it has no TLS and never
serves QUIC; run the probe against a TLS build (the functional workflow does))
$ echo $?
77
```

退出码约定：0 通过、1 失败、2 参数/文件错误、77 构建不具备该能力（CI 用带 TLS 的构建，
那里出现 77 说明 TLS 丢了，同样要当红灯看）。

## 4. 明确推迟的项

- **QUIC 0-RTT**（`docs/refactor-plan.md` §3.2）：需要会话票据（session ticket）在
  libuvcpp 的 QUIC 客户端侧落地；目前重连靠 resume token，实测 p95 5.1 ms，没有触发
  这项优化的必要，先记录不自行实现。
- **原生 Wayland 剪贴板**（`ext-data-control` / `wlr-data-control`）：本机没有
  `libwayland-client` 开发包，且需要 compositor 支持该协议；当前走 X11 选区由 compositor
  双向镜像，GNOME 下文本/图片/文件列表都能过桥（`docs/wayland.md` §能力边界）。
- **macOS 采集/注入/剪贴板**：M3，需要 macOS 构建机；CI 只有编译与单元测试。

## 5. 复核命令

```sh
cmake --build backend/build -j"$(nproc)"
ctest --test-dir backend/build
python3 tools/check-platform-branches.py
python3 tools/check-platform-includes.py
./tools/check-version-sources.sh
# 需要带 TLS 的构建（CI 的 linux job 就是）：
python3 tools/quic_probe.py --core backend/build/molink-core \
    --workdir /tmp/m2q --loss 0.03 --reorder 0.01 --video-soak 8 --min-frames 20
xvfb-run -a python3 tools/functional_suite.py \
    --core backend/build/molink-core --workdir /tmp/func --expect-desktop
```
