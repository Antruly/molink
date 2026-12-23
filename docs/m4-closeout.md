# M4 收口记录

> 结论：M4 的四块（音频通道、多显示器、统计面板、Telegram 通知）功能已在 main 落地，
> 每块都有可重跑的门禁或探针。验收里的 24h 长稳已有两轮跑满且 `soak report: PASS`
> （0.12.556，112250 周期 0 失败；覆盖 0.13.x 较新 main 的 0.13.3，116746 周期 0 失败，
> 见 §6）。CI 矩阵只覆盖
> Linux/Windows/Android 与 macOS 的编译面，真机项（音频实际出声、Mint 22、
> Windows 7、macOS TCC 授权）仍需人工验收；Wayland 会话的本机实测见 §5。本文只记录「在哪实现、怎么验证、实测到什么」，
> 数字取自主分支 0.12.390 与 PR #717 的实际运行结果。

## 1. 音频通道

| 项 | 实现 | 验证 |
| --- | --- | --- |
| 平台源 | Linux `audio/pulse_audio.cpp`（`dlopen` `libpulse-simple.so.0`，设备 `@DEFAULT_MONITOR@`，`fragsize` 20 ms）；Windows `audio/windows_audio.cpp`（WASAPI loopback） | `ctest -R pulse_audio`；Linux 功能套件 |
| 公共管线 | `audio/audio.cpp` 的 `audio_hub`（静音门、下混、订阅计数，按会话协商编码格式） | `ctest -R "^audio$"`；`tools/audio_opus_probe.py` |
| Opus | `audio/opus_encoder_posix.cpp`（`dlopen` `libopus.so.0`，20 ms 组帧，立体声 64 kbps / 单声道 32 kbps） | `ctest -R opus`；`docs/linux-audio.md` §6 |
| 公告与统计 | `/healthz` 的 `services.audio`/`audio_note`、ready 行 `audio`/`audio_note`/`audio_backend`、`/api/stats.audio` 与每个会话的 `audio_packets`/`audio_bytes`/`audio_kbps` | 功能套件对四份接口的一致性断言；统计面板 |

实测（本机 Ubuntu，PipeWire + pipewire-pulse，输出设备存在）：

```
$ ./backend/build/molink-core-pulse-audio-test
ok: the monitor reports itself available
source format: 48000 Hz, 2 ch, 16 bit
captured 76800 bytes in 20 packets, peak 0.0000
ok: capture keeps pace with real time
ok: the second subscription also receives packets
all loopback checks passed
```

播放 1 kHz 正弦时同一用例 peak 0.0884、静音时 0.0000（字节数不变），见
`docs/linux-audio.md` §4。功能套件在真实会话上收到的回环包：

```
ok: audio start echoes the welcome format (24000/1/16 vs ...)
ok: audio channel carried loopback packets (20 packets, 19200 bytes)
ok: every audio packet is whole 1-channel 16-bit frames ([960, 960, 960])
ok: /api/stats counts the audio this session carried (20 pkts / 19840 B vs 20 / 19200 received)
```

Opus 对比 PCM（`tools/audio_opus_probe.py`，播放 440 Hz 正弦）：

```
welcome codec=opus bitrate=32000 rate=24000 channels=1
opus: 193 packets, 14535 bytes (29.1 kbps), 92640 decoded samples @24 kHz, peak rms 5868
pcm : 171 packets, 164160 bytes (328.3 kbps)
PASS: opus 29 kbps vs pcm 328 kbps
```

CI runner 没有声音服务，两个作业的对应输出是：

```
# Linux
ok: /healthz reports the four platform services ({'audio': 'none', 'audio_note': 'PulseAudio client library is not installed', 'capture': 'x11-shm', ...})
note: audio loopback stream not exercised (audio_unavailable: audio capture is unavailable on this host)
# Windows
ok: /healthz reports the four platform services ({'audio': 'none', 'audio_note': 'no default playback device', 'capture': 'dxgi-duplication', ...})
```

即缺库/缺设备时明确说出原因，通道协商仍按 `audio_unavailable` 拒绝，不静默失败。
**页面播放出声（0.12.471）**：`tools/audio_page_probe.py` 把无头 Chrome 的
`PULSE_SINK` 指到一个临时 PipeWire null sink，真实页面连接后自动起 `AudioContext`、
用 WebCodecs 解宿主回环的 Opus 并把声音送到这个输出设备；录它的 monitor，末尾 1.5 s
非静音且主频是宿主的 440 Hz 测试音。实测 `packets=33 bytes=3557`、`peak 6708`、
`rms 4603.6`、`tone 440.0 Hz`，见 `docs/linux-audio.md` §7。**未验证**：实体扬声器
实际发出声音（设备是否插线、音量是否为零）仍需人耳确认，但已不再是「无头浏览器
没有音频输出设备」无法测的空白。**局域网明文 HTTP 的 PCM 路径（0.12.472）**：
`tools/audio_page_probe.py --lan` 让宿主绑 `0.0.0.0`、用局域网 IPv4 明文 HTTP 打开页面
（`isSecureContext=false`、`AudioDecoder=undefined`），过验证码闸门后连上，会话音频
`153 包 / 151776 B`（平均 992 B/包 = PCM，`kbps=400`），录 null sink monitor 得
`peak 6550, rms 4631.5, tone 440.0 Hz`；默认 127.0.0.1 路径同轮断言 `secure=True`、
`AudioDecoder=function` 与平均 107 B/包的 Opus，两条路都由包大小钉住协商结果。
**QUIC 直连会话的音频（0.12.473）**：原生壳走的是直连 QUIC 监听端口，此前音频只在
WebSocket 会话上端到端验证过。`tools/audio_quic_probe.py` 让真实宿主以带 TLS 的构建起在
QUIC 上，查看端 hello 声明 `audio` 通道与 `audio.opus=true`，从同一条流上收到 198 个
`0x13` 包（21220 B，107 B/包 = 32 B 包头加 Opus 载荷），libopus 解出 95040 个样本、峰值
rms 5867；宿主日志 `session transport=quic path=direct protocol=quic`，`/api/stats` 记的
包数与字节数与查看端一致（198 / 21220，`kbps=43`），见 `docs/linux-audio.md` §8。
**订阅生命周期与混合编码（0.12.476）**：`tools/audio_lifecycle_probe.py` 在同一宿主上
同时挂一个 Opus 查看端与一个 PCM 查看端，验证两者共用一次采集（Opus 仍 75 B/包、PCM
960 B/包）、停掉一个不影响另一个、全部退订后 `/api/stats.audio.listeners` 归零、重新
订阅与新会话都能恢复收包，见 `docs/linux-audio.md` §9。
**静音门停发与恢复标记（0.12.477）**：静音门此前只有进程内单测。`tools/audio_gate_probe.py`
在真实宿主上停掉测试音，验证门 ~110 ms 内关闭、其后 1.5 s 静音窗口查看端 0 包且
`/api/stats.audio` 为 `sent_packets=0 muted_packets=75 kbps=0 listeners=1`；重播后 ~40 ms
收到唯一带 `0x10` 恢复标记的包，它前面有一条 `audio action=resume` 标记（`codec=opus
24000/1`），解码 rms ~5865；同一查看端第二轮再次关门与恢复，见 `docs/linux-audio.md` §10。
**运行中切换音频质量（0.12.478）**：`set_quality` 的即时生效此前只有假源单测。
`tools/audio_quality_probe.py` 经 `POST /api/settings` 在同一会话上切
`balanced → low → high → balanced`，验证每档都在 5–31 ms 内以唯一的 `0x10` 首包和
`audio resume` 标记（`codec=opus` 16000/1、48000/2、24000/1）宣告新格式，查看端按标记
重建解码器后非静音（rms 5838–5875），包长 ~64 / ~130 / ~76 B 与 `/api/stats.audio`
的 `quality`/`sample_rate`/`channels`/`kbps`（26 / 52 / 30）一致，见 `docs/linux-audio.md` §11。
**音频质量跨重启保持（0.12.479）**：`tools/audio_quality_restart_probe.py` 在同一份
临时配置上连起三次真实宿主：首启 `balanced`，经设置接口切 `low` 后重启，ready 行报
`quality low`、新会话未再调接口便以 `16000/1` 被欢迎（74 包 @65 B，rms 5839）；非法档位
`ultra` 回 400 且设置文件不变；再切 `high` 重启以 `48000/2`（73 包 @133 B，rms 5906）被
欢迎（73 包 @133 B，rms 5906），最后切回 `balanced`，见 `docs/linux-audio.md` §12。
**设置页选择音频质量（0.12.480）**：设置页此前没有这个控件，只能手写 HTTP 请求。
「偏好设置 → 安全」新增「主机音频质量」下拉框（高 / 均衡 / 低），选择后经
`POST /api/settings?audio_quality=...` 立即生效并写入设置文件。
`tools/audio_quality_ui_probe.py` 用真实宿主 + 无头 Chrome 打开设置页，验证初始
`balanced`、选 `low` 与 `high` 后 `/api/settings` 与设置文件一致、刷新页面后仍显示
保存的 `high`、最后回到 `balanced`，见 `docs/linux-audio.md` §13；探针加入
`Functional` 的 `drag` 作业。
**页面运行中切换音频质量（0.12.481）**：页面收到 `audio-resume` 后重建 `OpusPlayer`
的路径此前没有在真实浏览器里验证过。`tools/audio_quality_page_probe.py` 用真实宿主 +
440 Hz 测试音 + 无头 Chrome 私有 null sink，在一次连接上经设置接口走
`balanced → low → high → balanced`，每档录制 2 s 浏览器输出：四档均为 440.0 Hz、
rms 4586–4605，`/api/settings` 与 `/api/stats.audio` 跟随（16000/1、24000/1、48000/2），
线路包长低/均衡 106–107 B、高 177–178 B，页面标记与唯一会话保持不变，见
`docs/linux-audio.md` §14。
**观看端工具栏显示音频质量（0.12.483）**：此前只有主机本机页面能看到档位，观看端扬声器
悬停只列音频后端。`welcome` 新增 `audio_quality`，`audio` 的 `resume` 标记新增 `quality`，
工具栏标题写成「关闭远程声音 · 回环音频后端：pulse · 音频质量：均衡」并随在线切换即时更新；
旧宿主不带字段时整项隐藏。`audio_quality_page_probe.py` 每档断言页面标题里的档位文字，
`audio_quality_probe.py` / `audio_quality_restart_probe.py` 断言 welcome 与 resume 标记的
档位，见 `docs/linux-audio.md` §16。
**混合查看端同时切换音频质量（0.12.484）**：`audio_quality_probe.py` 此前只连一个 Opus
查看端；现在同时连一个 Opus 与一个 `audio.opus=false` 的 PCM 查看端共享同一次采集，
`balanced → low → high → balanced` 每档断言两者各收到唯一恢复标记首包与对应 `resume`
标记（`codec=opus`/`codec=pcm`、`rate`/`channels`/`quality`），PCM 包长 640 / 3840 / 960 B
并解出 440 Hz 测试音，`/api/stats.audio.listeners` 保持 2，见 `docs/linux-audio.md` §17。
**QUIC 直连会话上运行中切换音频质量（0.12.485）**：`tools/audio_quality_quic_probe.py` 在带 TLS
的构建上连一个 QUIC 查看端走 `balanced → low → high → balanced`，每档断言 `audio resume`
标记（`quality`/`rate`/`channels`）先于唯一带 `0x10` 的首包到达、解码器重建后仍有 440 Hz
声音、`/api/stats.audio` 与 `/api/settings` 跟随；探针同时暴露并修复了「设置保存以
`LAN access disabled` 关掉同机 QUIC 会话）的缺陷（对端地址回落成协议名 `quic` 被当成 LAN
对端），修复在 `session_closed_on_lan_disable()`，见 `docs/linux-audio.md` §18。
**观看端扬声器按钮关闭与恢复订阅（0.12.487）**：`tools/audio_toggle_page_probe.py` 在真实宿主 +
440 Hz 测试音 + 无头 Chrome（私有 PipeWire null sink）上连上页面，点两次工具栏扬声器按钮：
第一次点击后按钮 `aria-pressed=false`、tooltip 换成「开启远程声音 …」、
`/api/stats.audio.listeners` 从 1 降到 0、会话 `audio_packets` 在 1.2 s 内不再增长
（120 → 120）、monitor 窗口峰值 0 / rms 0.0；第二次点击后 `listeners` 回到 1、
`audio_packets` 在同一会话上继续增长（120 → 217）、monitor 重新录到 440 Hz 测试音
（peak 6709、rms 4606.5）；页面 JS 标记与唯一会话保持不变，说明是同一条连接上的切换。
去掉 `conn.stopAudio()` 或 `conn.startAudio()` 的变异分别让探针报 3 项 / 5 项失败，
见 `docs/linux-audio.md` §19。

## 2. 多显示器

| 项 | 实现 | 验证 |
| --- | --- | --- |
| 布局纯函数 | `platform/display_layout.h`（主屏判定、热插拔比对、当前采集目标失效时回退主屏） | `ctest -R display_layout` |
| 采集端枚举 | Windows DXGI（`MONITORINFOF_PRIMARY`）、X11 XRandR（primary 标志）、合成源（`--synthetic-displays N`） | `tools/display_probe.py` |
| 会话协议 | `welcome.displays` / `display_index`、客户端 `{"type":"display","index":N}`、主机级共享切换并广播、切换后新显示器首帧为关键帧、未知序号回 `bad_display` | `tools/display_probe.py`（每个 PR，linux 作业） |
| 热插拔 | 每秒重枚举，变化即向所有已鉴权会话广播 `display`（`reason=hotplug/resize/rotate`），见 `docs/protocol.md` §显示器 | 单测覆盖布局比对；`tools/display_probe.py` 的合成源热插拔用例（每个 PR） |
| 坐标重算 | 切屏后输入注入坐标按新显示器重算 | 由功能套件与真机手测覆盖 |

PR #717 的 linux 作业实际输出（合成源，两个 640x360 / 560x320 显示器）：

```
host: capture backend synthetic
ok: welcome.displays lists 2 monitors
ok: monitors have distinct widths [640, 560]
ok: viewer A receives the display ack (index 1)
ok: viewer B is told the host switched to index 1 (1 ms)
ok: viewer A gets 560x320 after the switch (205 ms)
ok: the first frame on the new monitor is a keyframe
ok: /api/stats follows the switch (current 1)
ok: viewer B saw each switch exactly once ([1, 0])
ok: an unknown monitor index is rejected with bad_display
```

合成源的热插拔用例由探针改写 `$MOLINK_SYNTHETIC_HOTPLUG_FILE` 触发，走的是和真实
后端相同的 `display_change_notice` → `display` 广播路径：拔掉当前采集屏后回退主屏、
两个观看端都收到 `reason=hotplug`、新屏首帧为关键帧、`/api/stats` 跟着变。PR 门禁
（linux 作业）实际输出：

```
ok: viewer B is told the captured monitor was unplugged and the host fell back to index 0 (456 ms)
ok: the hotplug broadcast carries the remaining monitor
ok: the fallback monitor is the primary (640 px)
ok: viewer A is told about the hotplug fallback
ok: viewer A gets 640x360 from the surviving monitor
ok: the first frame after the hotplug is a keyframe
ok: /api/stats follows the hotplug fallback (current 0)
ok: /api/stats lists the remaining monitor (1)
```

本机复跑（同一探针）：切换 73 ms 内到新尺寸帧、`viewer B is told ... (0 ms)`、切回
`640x360`、统计跟着回到 `current 0`，热插拔回退 456 ms 内到达。`--source x11 --display :0`
走真实 XRandR 分屏，是真机验收路径；0.13.8 起 Xvfb 上的 1920×1080 分屏在 `Functional`
的 `linux` 作业上通过（宽度拆成 952 / 968，此前 1920 屏会拆成两个 960 宽的屏，探针自己的
`monitors have distinct widths` 断言必然失败；采集后端改从 `/healthz` 的 `services.capture`
读取，不再抢读 core 的 stdout）。CI 仍同时跑合成源。

**工具栏显示器选择器端到端验收（0.12.488）**：`tools/display_page_probe.py` 在真实宿主 +
无头 Chrome 上走页面路径：宿主以 `--no-capture --synthetic-displays 2` 起两个
640x360 / 560x320 合成显示器，页面连上后打开快捷操作栏，断言选择器列出
`Synthetic 1` / `Synthetic 2`、当前值 `0`、`/api/stats.display` 为 `current 0 / 640x360`、
canvas 为 640x360；选第二台后宿主 `current 1 / 560x320`、选择器值 `1`、canvas 变为
560x320；再选回第一台后全部回到 `0 / 640x360`，页面 JS 标记仍在、宿主只有一条会话。
本机实测（0.12.488 构建）：

```
selector: {'value': '0', 'options': [{'value': '0', 'text': 'Synthetic 1'}, {'value': '1', 'text': 'Synthetic 2'}]}
ok: the host advertises two monitors (count=2)
ok: the toolbar selector lists both monitors (['Synthetic 1', 'Synthetic 2'])
ok: before the switch the page and host are on monitor 0 (display=0 640x360, select=0)
ok: before the switch the canvas is 640x360 ({'width': 640, 'height': 360})
ok: the toolbar selector could be set to monitor 1 ('dispatched')
ok: the host switched to monitor 1 (current=1)
ok: the host capture follows the second monitor (560x320, got 560x320)
ok: the selector shows monitor 1 and keeps both options (value=1)
ok: the page canvas resized to the second monitor (560x320, got {'width': 560, 'height': 320})
ok: the toolbar selector could be set back to monitor 0 ('dispatched')
ok: the host switched back to monitor 0 (current=0)
ok: the host capture is back to 640x360 (got 640x360)
ok: the selector shows monitor 0 again (value=0)
ok: the page canvas is back to 640x360 (got {'width': 640, 'height': 360})
ok: the same page object stayed connected through both switches
ok: both switches stayed on the host's one page session (sessions=1)
DISPLAY PAGE PROBE: PASS
```

工具链与页面探针相同（Chrome + `websockets`），在 `drag` 作业里每个 PR 跑一次。

**工具栏选择器跟随热插拔（0.12.489）**：`tools/display_page_probe.py` 追加了页面上的
热插拔用例：切到第二台显示器后改写 `MOLINK_SYNTHETIC_HOTPLUG_FILE` 拔掉它，断言宿主
154 ms 内回退主屏（`count=1 current=0 640x360`）、页面 canvas 回到 640x360、只剩一台
时工具栏的显示器选择器整体隐藏；写回两台后选择器重新出现、列出 `Synthetic 1` /
`Synthetic 2` 且值保持 `0`，canvas 仍为 640x360，全程仍是同一条会话（`sessions=1`）。
本机实测（0.12.489 构建）`DISPLAY PAGE PROBE: PASS`，26 项检查全过。

**另一观看端切屏时页面选择器跟随（0.12.490）**：同一探针再追加一个协议层第二观看端
（`display_probe.Viewer`），在页面连着的同一条宿主上发 `{"type":"display","index":1}`
和 `index:0`：宿主回 `display` ack 后本页在没有本地输入的情况下选择器变成 `1`、canvas
变为 560x320，`/api/stats` 列出页面与原会话 id 不变的两条会话（`[1]` → `[1, 2]`）；
第二观看端切回 `0` 后页面选择器与 canvas 回到 `640x360`，断开后只剩页面这一条
会话。这条路径覆盖的是「页面只从宿主广播得知切屏」的情况，若选择器只读本地状态会
停在旧值。本机实测（0.12.490 构建）`DISPLAY PAGE PROBE: PASS`，36 项检查全过。

**显示器分辨率变化（resize）的页面跟随（0.12.491）**：合成源的 `MOLINK_SYNTHETIC_HOTPLUG_FILE`
此前只识别显示器数量（`2`），只覆盖拔插；现在同一份文件可写 `<数量> <W>x<H>`（如 `2 720x420`，
第一台屏的基准尺寸，其余仍按索引递减），并用 `compare_display_layouts` 判定原因为
`hotplug` 还是 `resize`，走 X11 / Windows 后端相同的 `display_change_notice` → `display` 广播
路径。`tools/display_page_probe.py` 在该文件上追加三段：两台屏改写为 720x420 / 640x380，
宿主 `count=2 current=0`、`/api/stats.display.items` 列出新尺寸、canvas 变 720x420、选择器仍列
`Synthetic 1` / `Synthetic 2` 且值 `0`；经选择器切到第二台后改写为 700x400，捕获仍停在
index 1（按屏名保留）、canvas 620x360、选择器值 `1`；再改写为 680x400 并另开一个协议观看端，
广播 `reason=resize`、`index=1`、`width=600 height=360`、`displays` 两台宽度 680 / 600，
页面选择器保持 `1`、canvas 600x360。本机实测（0.12.491 构建）`DISPLAY PAGE PROBE: PASS`，
53 项检查全过；`tools/display_probe.py` 原有用例（切屏、热插拔回退、首帧关键帧）不变通过；
`ctest` 135 项 `100% tests passed`。

**显示器旋转（rotate）的页面跟随（0.12.492）**：合成源的 `MOLINK_SYNTHETIC_HOTPLUG_FILE`
再接受可选的第三段 `rot=<0|90|180|270>`（如 `2 680x400 rot=90`），旋转按真实面板的方式做：
90/270 度把每台屏的宽高对调，布局项同时带上旋转值，经同一个 `compare_display_layouts`
比较后发出 `reason=rotate`（旋转比单纯的尺寸变化更具体，优先于 `resize`）。
`tools/display_page_probe.py` 追加一段：在第二台屏被选中、几何为 680x400 / 600x360 时改写为
`2 680x400 rot=90`，断言广播 `reason=rotate`、`index=1`、`width=360 height=600`、`displays`
两台宽度 400 / 360，`/api/stats.display.items` 列出 400x680 与 360x600，页面选择器保持 `1`、
canvas 变 360x600。本机实测（0.12.492 构建）`DISPLAY PAGE PROBE: PASS`，60 项检查全过
（新增 7 项）；把 `compare_display_layouts` 的判断顺序改成先 `resize` 后 `rotate` 的变异让探针
报 `FAIL: the host classifies the quarter turn as reason=rotate (reason=resize)`，改回后
`DISPLAY PAGE PROBE: PASS`。`env -u LD_LIBRARY_PATH ctest` 135 项 `100% tests passed`（6 项
skip 与上轮相同），`tools/display_probe.py` 原有用例通过。

## 3. 统计面板

- 后端数据源：`stats/host_stats.{h,cpp}`（速率/会话/通道裁剪）、`capture/pipeline_stats.cpp`
  （采集与编码管线）、`stats/stream_rate.cpp`（视频/音频 kbps 两秒窗口）、
  `stats/drop_rate.cpp`。`/api/stats` 仅回环可读，与 `/healthz`、`/api/state`、`/api/device`、
  `/api/info` 共用同一份平台服务描述与显示器布局。
- 面板：0.12.540 首页改版后页面实际挂载的是 `frontend/src/components/simple/HostStatsSummary.tsx`
  （左栏实时状态卡：采集/编码帧率、在线观看端、会话（认证/全部）、宿主内存、CPU、丢帧、码率、
  采集与输入后端、音频质量，底部是 `simple/StatusBar.tsx` 的服务器状态）。改版前的完整卡片
  `frontend/src/components/HostStatsCard.tsx` 仍留在仓库里但已不被任何页面引用，其中的逐会话行
  （transport/path、视频/音频包数、请求/被拒通道）、会话「断开」按钮与剪贴板/显示器/Telegram
  诊断行目前没有 UI 落点，是否在精简布局里恢复待定（探针 `tools/audio_quality_ui_probe.py`
  与本文 0.12.x 段落里的界面检查当时针对的是那张卡片）。0.13.17 在摘要卡里恢复了逐会话行
  与「断开此会话」按钮（见本节末），0.13.18 在摘要卡恢复了显示器列表，0.13.19 恢复了
  Telegram 行（见本节末），0.13.20 恢复了剪贴板三行诊断（见本节末），0.13.21 在逐会话行
  恢复了传输载体（见本节末），0.13.22 在逐会话行恢复了通道列表（见本节末），0.13.23 在逐会话行
  恢复了视频流帧数/字节与音频包数/字节（见本节末），0.13.24 在逐会话行补上查看端往返时延（见本节末），
  0.13.25 在逐会话行补上首帧耗时（见本节末），0.13.26 在逐会话行补上输入活动（见本节末），
  0.13.27 在逐会话行补上传输压力计数（见本节末），0.13.28 在逐会话行补上流编码档位与当前码率
  （见本节末），0.13.29 在摘要卡补回最后一帧与采集状态两行（见本节末），0.13.30 在摘要卡
  补上回环音频三行（见本节末），0.13.31 在摘要卡补上变化来源与编码/抓屏耗时 P95（见本节末），
  0.13.32 在摘要卡补上画面排队深度与宿主内存峰值悬停（见本节末），0.13.34 在摘要卡给采集后端
  补上停止标记与悬停说明（见本节末）。「宿主内存」悬停显示启动以来峰值
  （`totals.rss_peak_bytes`，与 `totals.rss_bytes` 同一时刻采样）。音频质量行读
  `/api/stats.audio.quality`（`statsAudioQuality`，见 `frontend/src/lib/audio-stats.ts`），
  旧核不带该字段或值未知时整行隐藏，不冒充默认档位。
- 0.13.16 在摘要卡里恢复音频质量行：`HostStatsSummary` 的每个指标带 `data-metric`，有档位时
  追加「音频质量」一行（高 / 均衡 / 低），设置页切档后下一次 2 s 轮询跟随。本机（有 PipeWire
  回环）`/usr/bin/python3 tools/audio_quality_ui_probe.py --core backend/build/molink-core
  --web-root frontend/dist`：改前 4 项 FAIL（`the stats card audio quality did not settle on 低/高/均衡`，
  因为这张卡片不再渲染），改后全部通过并以 `AUDIO QUALITY UI PROBE: PASS` 结束（`low` 低、
  `high` 高、刷新后仍为 高、最后 `balanced` 均衡）；CI 无声音设备时该探针仍按原样打印跳过说明。
  探针同时新增一条与音频无关的检查：本机首页必须挂载这张状态卡（`data-metric` 同时含
  「采集帧率」与「会话（认证/全部）」），否则无声音设备的 CI 只会跳过而看不见整张卡片消失；
  把卡片改成提前 `return null` 的变异让该探针报 `FAIL: the live host status card is missing`
  与上面 4 项质量行失败，恢复后 `AUDIO QUALITY UI PROBE: PASS`。
- 纯逻辑抽在 `frontend/src/lib/{capture,audio,clipboard,display,input,transport}-stats.ts`
  与 `host-congestion.ts` / `host-stream.ts`，各有 `.test.mjs` 单测；宿主运行统计的算术在
  `backend/tests/host_stats_test.cpp`、`pipeline_stats_test.cpp`、`stream_rate_test.cpp`、
  `drop_rate_test.cpp`。
- 门禁实测（PR #717 linux 作业）：`ok: /api/stats names the same input backend as /healthz
  ('xtest' vs 'xtest')`、`ok: /api/stats names the same capture backend as /healthz
  ('x11-shm' vs 'x11-shm')`、`ok: /api/state display block matches /api/stats`、
  `ok: the stats page agrees the capture is running (live)`；`display_probe` 断言
  `/api/stats follows the switch (current 1)`；Telegram 探针回读 `/api/stats.telegram`
  并断言完整 token 不在其中；会话「断开」按钮走 `tools/session_kick_probe.py`。
- 本机 `ctest` 中 `host_stats`、`pipeline_stats`、`stream_rate`、`drop_rate`、`display_selector`
  均通过（`100% tests passed, 0 tests failed out of 135`，6 项 skip 为
  `update_network`、三条 `x11_clipboard_*`、两条 `nvenc*`）。
- 0.13.17 在摘要卡恢复逐会话行与断开按钮：`HostStatsSummary` 对 `/api/stats.sessions` 的每个
  会话列出一行（`#id`、intent、未认证标记、观看端帧率），行尾按钮 `aria-label` 为
  「断开此会话」、`title` 为同一说明，点按调用 `postKickSession`（`POST /api/sessions/kick`）
  并立即重新拉取统计；行上带 `data-session-id` / `data-kick` 供探针定位，没有会话时整块不渲染。
  `tools/session_kick_page_probe.py` 用真实宿主 + 无头 Chrome 走页面路径：空宿主没有会话行 →
  协议观看端连上后页面出现一行且按钮标注指向同一个 id → 点按后观看端套接字以
  `1008 kicked by host` 关闭、行从页面消失、该会话离开 `/api/stats`、诊断日志有 `session.kick`
  行；`--self-test` 覆盖行判定（缺行、按钮指向别的 id、标注不对、未写 intent、坏行跳过）6 项。
  本机（0.13.17 构建）`SESSION KICK PAGE PROBE: PASS`，`session_kick_page_probe.py --self-test`
  6/6；把按钮的 `data-kick` 改成别的属性名重编前端后同一探针报 5 项 FAIL（`row #1 carries
  disconnect id None instead of 1`、`no-button`、观看端未关闭等），改回后 PASS。探针加入
  `Functional` 的 `drag` 作业；`env -u LD_LIBRARY_PATH ctest` 144 项 `100% tests passed`。
- 0.13.18 在摘要卡恢复显示器列表：`HostStatsSummary` 读 `/api/stats.display`，`count > 0` 时
  列出「显示器 N 块」及每台 `#index W×H`（主屏标注「主屏」，当前采集屏加粗，
  `data-display-list` / `data-display-index` / `data-display-current` 供探针定位），后端无法
  枚举显示器时整块不渲染。`tools/display_page_probe.py` 在首页连接前断言状态卡列出两台合成
  显示器 `#0 640×360 · 主屏` 与 `#1 560×320` 且主屏/当前屏标记正确；本机（0.13.18 构建）
  `DISPLAY PAGE PROBE: PASS`，62 项检查全过（新增 1 项），把 `data-display-list` 改名重编前端
  后同一探针报 `FAIL: the live status card lists both monitors and marks the primary and
  current one (None)`，改回后 PASS。
- 0.13.19 在摘要卡恢复 Telegram 行：`HostStatsSummary` 在 `/api/stats.telegram.enabled` 为真时
  追加「Telegram 通知」一行（`data-metric="Telegram 通知"`），等待绑定期间显示「等待绑定」、
  绑定后显示「已发送 N · 失败 N」，悬停 title 列出已订阅事件与事件投递计数
  （`telegramEvents` / `telegramEventDelivery`，与完整卡片同一份 `telegram-stats` 逻辑）；
  `enabled=false` 或旧核不带该对象时整行不渲染。`tools/telegram_ui_probe.py` 在首页状态卡上
  断言三种绑定状态：disabled 时无该行、waiting 时为「等待绑定」且 title 含
  「已订阅：访问请求 · 会话事件」、绑定后为「已发送 0 · 失败 0」且 title 不变。本机
  （0.13.19 构建）`TELEGRAM UI PROBE: PASS`（27 项检查，新增 5 项；不带
  `--require-webtransport`，本机无 TLS 构建）；把摘要卡里这一行条件改成永假的变异让探针报
  `FAIL: RuntimeError: timed out waiting for the Telegram row on the live status card`，
  改回后 PASS；`npm test` 595 项全过。
- 0.13.20 在摘要卡恢复剪贴板三行诊断：`HostStatsSummary` 读 `/api/stats.clipboard`，经
  `clipboardVerdict`（`frontend/src/lib/clipboard-stats.ts`）渲染「剪贴板」「剪贴板下发」
  「剪贴板图片」三行——进入方向显示「N 份 · M 份带格式」（不支持富文本的后端显示「N 份」
  并在 title 末尾注明「本机后端不发布富文本」）与「格式丢弃：超限 L 份 · 无富文本 P 份」；
  出方向与图片行只在核报告对应字段且剪贴板启用时出现；`available=false` / `disabled` 时
  只显示「未启用」，悬停用宿主自己的说明（`clipboard.note`，缺省「宿主没有剪贴板后端，或
  本机已关闭剪贴板同步」）；旧核不带 `clipboard` 对象时整块不渲染。`tools/clipboard_ui_probe.py`
  用真实宿主 + 无头 Chrome 验证：启用宿主初始三行与 `/api/stats.clipboard` 一致（0 份 / 0 份
  带格式、0 张 · 0 张带文本）；协议观看端发一条带 `html` 的 `clipboard-sync` 后宿主计到
  `applied=1 applied_rich=1`，页面不刷新即变成「1 份 · 1 份带格式」；`--no-clipboard` 的宿主
  显示「未启用」（title 为宿主 note「clipboard sync disabled by configuration」）且不渲染
  出/图片两行；`--self-test` 10 项覆盖格式、缺行、多余行与旧核判定。本机（0.13.20 构建）
  `CLIPBOARD UI PROBE: PASS`，自检 10/10；把 `applied` 强制归零的变异重编前端后探针报
  `FAIL: the clipboard rows did not follow the copy: row 剪贴板 value is '0 份 · 0 份带格式',
  expected '1 份 · 1 份带格式'`，恢复后 PASS；探针加入 `Functional` 的 `drag` 作业；
  `env -u LD_LIBRARY_PATH ctest` 144 项全过、`npm test` 595 项全过。
- 0.13.21 在摘要卡逐会话行补上传输载体：`HostStatsSummary` 复用 `sessionTransport`
  （`frontend/src/lib/transport-stats.ts`）显示该会话控制与文件流量的承载标签（`ws`、`quic`…），
  QUIC 用强调色、回退用静默色，悬停说明与完整卡片一致（QUIC 说明或「未使用 QUIC：原因」），
  标签带 `data-session-carrier` / `data-session-carrier-kind` 供探针定位；旧核不带 `transport`
  时该标签不渲染。`tools/session_kick_page_probe.py` 追加断言：页面行上的载体标签等于
  `/api/stats.sessions[].transport.label`，回退时 `kind=fallback` 且悬停给出宿主自己的原因；
  `--self-test` 13 项（新增 7 项，覆盖标签不符、kind 不符、悬停缺原因、QUIC 标签与旧核无标签）。
  本机（0.13.21 构建）`SESSION KICK PAGE PROBE: PASS`，新增检查
  `ok: the session row names its carrier 'ws' with the host's own reason in the hover text`；
  把回退标签改成只在 QUIC 时渲染的变异重编前端后同一探针报
  `FAIL: row carrier None does not match the host's label 'ws'`，恢复后 PASS。
- 0.13.22 在摘要卡逐会话行补上通道列表：`HostStatsSummary` 按协议顺序
  （video/audio/input/clipboard/files/chat/terminal）列出本次连接实际承载的通道
  （`/api/stats.sessions[].channels`，中文标签复用 `stats.channels.*`，无通道时显示
  「未协商通道」），并在对端 hello 请求但宿主未授予时追加警示色「未授予：…」
  （`channels_refused`，悬停为完整卡片同一句 `stats.channelsRefusedHint`，说明宿主可能在
  关闭远程终端或剪贴板）；两处分别带 `data-session-channels` / `data-session-refused`
  （逗号分隔通道名）供探针定位。`tools/session_kick_page_probe.py` 的观看端 hello 改为声明
  `capabilities.channels = ["video","input","files","clipboard"]`，探针宿主以
  `--no-clipboard` 启动因此剪贴板被拒；新增断言把行上的通道清单、中文标签与「未授予」文案
  （及悬停原因）逐项对照 `/api/stats`，`--self-test` 22 项（新增 9 项，覆盖缺通道、顺序
  不符、缺被拒通道、缺悬停说明、无通道文案与多报被拒）。本机（0.13.22 构建）
  `SESSION KICK PAGE PROBE: PASS`，新增检查
  `ok: the session row lists its channels {'audio': False, 'chat': False, 'clipboard': False,
  'files': True, 'input': True, 'terminal': False, 'video': True} and refused ['clipboard']
  with the host's own gate hint`；把「未授予」标签改成永不渲染的变异重编前端后同一探针报
  `FAIL: row refused channels [] do not match /api/stats ['clipboard']`，恢复后 PASS。
- 0.13.23 在摘要卡逐会话行恢复媒体流量计数：`HostStatsSummary` 对承载视频流的会话显示
  「视频流 N 帧 · X」（`stream_frames`/`stream_bytes`，走非低延迟平铺路径或旧核不报计数时
  整项隐藏，不打印误导的 0），对 `channels.audio` 为真的会话显示「音频 N 包 · X」并在
  `audio_kbps` 已有时追加速率或「当前静音」，两处分别带 `data-session-video` /
  `data-session-audio`（`帧数,字节` / `包数,字节`）供探针定位；字节格式化 `trafficSize`
  从 `HostStatsCard` 提到 `frontend/src/lib/host-stream.ts`（两处共用，新增 1 组 7 个断言，
  `npm test` 596 项全过）。
  `tools/session_kick_page_probe.py` 的开始配置改为 `video_mode=stream`、`stream_codec=vp9`，
  观看端 hello 声明 `vp9_stream` 与 `video_push` 并在 welcome 后请求 `video-push on`，
  探针宿主 `--no-capture` 合成源会真的推送 VP9 流帧；新增断言对照行上的 `帧数,字节` 与
  `/api/stats` 的 `stream_frames`/`stream_bytes`（计数只允许落后于 API，不允许超前），
  并断言未请求音频通道时音频行不出现；`--self-test` 34 项（新增 11 项，覆盖帧数/单位
  不符、无视频通道却报流量、旧核无计数、平铺路径不显示、音频速率缺失与静音文案）。
  本机（0.13.23 构建）`SESSION KICK PAGE PROBE: PASS`，新增检查
  `ok: the session row counts the video this viewer received (22 frames / 35551 B on the page,
  23 / 35979 on /api/stats) and hides audio, which hello did not ask for`；把视频行条件改成
  永假的变异重编前端后同一探针报 `FAIL: row shows no video traffic`，恢复后 PASS。
- 0.13.24 在摘要卡逐会话行补上查看端往返时延：`HostStatsSummary` 在查看端上报过健康样本
  （`viewer.age_ms > 0`）时在会话行显示「RTT N ms」（与完整卡片同一个 `stats.rtt` 文案），
  带 `data-session-rtt` 供探针定位；查看端尚未上报时整项隐藏，不打印误导的 0 ms。
  `tools/session_kick_page_probe.py` 在媒体流量断言后先确认行上没有 RTT，再按协议发
  `{"type":"viewer","fps":30,"dropped":0,"rx":12000,"rtt":42}`，等待 `/api/stats` 的
  `viewer.age_ms > 0` 且行上的 `data-session-rtt` 与文案（`RTT 42 ms`）和 API 的
  `viewer.rtt_ms` 一致；`--self-test` 40 项（新增 6 项，覆盖缺行、数值不符、缺单位、
  未上报却打印与未上报时不显示）。本机（0.13.24 构建）`SESSION KICK PAGE PROBE: PASS`，
  新增检查 `ok: the session row shows no RTT before the viewer reports one` 与
  `ok: the session row shows the viewer's reported RTT (RTT 42 ms, /api/stats 42.0 ms)`；
  把会话行的显示条件改成永假的变异重编前端后同一探针报
  `FAIL: row shows no RTT although the viewer reported 42 ms`，还原后 PASS；
  `npm test` 596 项、`ctest` 144 项全过，`check-version-sources` 报 0.13.24。
- 0.13.25 在摘要卡逐会话行补上首帧耗时：`HostStatsSummary` 在宿主已为该查看端送出首帧
  （`/api/stats.sessions[].first_frame_ms > 0`）时在会话行显示「首帧 N ms」（与完整卡片同一个
  `stats.firstFrame` 文案），带 `data-session-firstframe` 供探针定位；尚未送出首帧时整项隐藏，
  不打印误导的 0 ms。`tools/session_kick_page_probe.py` 在 RTT 断言后追加一条检查：对照行上的
  `data-session-firstframe` / 文案与 `/api/stats` 的 `first_frame_ms`；`--self-test` 46 项
  （新增 6 项，覆盖缺行、数值不符、缺标签、未送帧却打印与未送帧时不显示）。
  本机（0.13.25 构建）`SESSION KICK PAGE PROBE: PASS`，新增检查
  `ok: the session row shows the first frame latency (首帧 148 ms, /api/stats 148 ms)`；
  把会话行的显示条件改成恒为假的变异重编前端后同一探针报
  `FAIL: row shows no first frame although /api/stats reports 224 ms`，还原后 PASS；
  `npm test` 596 项、`ctest` 144 项全过，`check-version-sources` 报 0.13.25。
- 0.13.26 在摘要卡逐会话行补上输入活动：`HostStatsSummary` 在本查看端发过输入事件
  （`/api/stats.sessions[].input_events > 0`）时显示「输入 N 次 · X 前」（`stats.inputActivity`，
  年龄格式化复用从 `HostStatsCard` 提到 `frontend/src/lib/host-stream.ts` 的 `inputAgo`，
  新增 1 组 8 个断言），带 `data-session-input` 供探针定位；尚未发过事件时整项隐藏。
  同时修正宿主在 `--no-input` 或注入后端不可用时把已到达的合法事件直接丢弃计数的问题：
  `session_controller` 在拒绝前解析事件并计入 `input_events`（畸形事件仍不计），与卡片
  「这个查看端有没有发过输入」的语义一致。`tools/session_kick_page_probe.py` 新增断言：
  发送输入前行上没有输入活动，发一条 `{"type":"input","k":"move",...}` 后行上的计数与
  `/api/stats.input_events` 一致、文案为「输入 N 次 · <年龄> 前」；`--self-test` 53 项
  （新增 7 项）。本机（0.13.26 构建）`SESSION KICK PAGE PROBE: PASS`，新增检查
  `ok: the session row counts the input this viewer sent (输入 1 次 · 1.9 s 前, /api/stats
  input_events 1)`；把会话行的显示条件改成恒为假的变异重编前端后同一探针报
  `FAIL: row shows no input activity although /api/stats counts 1`，还原后 PASS；
  `npm test` 597 项、`ctest` 144 项全过，`check-version-sources` 报 0.13.26。
- 0.13.27 在摘要卡逐会话行补上传输压力计数：`HostStatsSummary` 在宿主为该会话报出
  丢帧数、画面排队字节数或控制排队字节数任一非零时，显示与完整卡片同一句
  `stats.pressureCounts`（「累计丢帧 N · 画面排队 K KiB · 控制排队 M B」），带
  `data-session-pressure`（`丢帧,画面排队字节,控制排队字节`）供探针定位；三项全零时整行隐藏，
  不打印一行 0。判定与取整抽到 `frontend/src/lib/host-congestion.ts` 的
  `sessionPressureCounts`（非有限值与负值按 0 处理，队列 KiB 与完整卡片同样 `Math.round`），
  `host-congestion.test.mjs` 新增 3 组断言，`npm test` 600 项全过。
  `tools/session_kick_page_probe.py` 在输入活动断言后追加压力检查：页面每 2 秒轮询一次，
  瞬时队列字节数允许落后一次读数，累计丢帧数不得超前 `/api/stats.egress_drops`，行内文案
  必须与行自身属性一致，宿主全零时行上不得有压力项；`--self-test` 62 项（新增 9 项，覆盖
  精确对照与实时滞后/超前/缺行）。本机（0.13.27 构建）`SESSION KICK PAGE PROBE: PASS`，
  新增检查 `ok: the session row prints the transport pressure (累计丢帧 4 · 画面排队 1 KiB ·
  控制排队 0 B, /api/stats drops 4, queue 1455 B, control 0 B)`；把行上丢帧数改成 9999 的
  变异重编前端后同一探针报 `FAIL: row drop count 9999 is ahead of /api/stats egress_drops 3`，
  还原后 PASS；`ctest` 144/144 全过，`check-version-sources` 报 0.13.27。
- 0.13.28 在摘要卡逐会话行补上流编码档位与当前码率：`HostStatsSummary` 复用 `streamSummary`
  （`frontend/src/lib/host-stream.ts`，与完整卡片同一句，如「VP9 · 8.2 Mbps」），在宿主为该会话
  报出已识别的 `stream_codec`（h264 / vp8 / vp9 / av1）时显示，带 `data-session-stream`
  （`编码,码率`）供探针定位；平铺路径（`none`）或旧核不带该字段时整项隐藏，不打印占位符。
  `tools/session_kick_page_probe.py` 在通道断言后追加流档位检查：页面编码必须与
  `/api/stats.stream_codec` 一致，码率在宿主已给出读数时必须为正、文案与行自身属性相符
  （页面每 2 秒轮询一次，速率允许落后宿主一个窗口）；`--self-test` 76 项（新增 14 项，
  覆盖缺行、编码不符、码率不符、文案不符、首个窗口前只有编码、平铺不显示与旧核无字段）。
  本机（0.13.28 构建）`SESSION KICK PAGE PROBE: PASS`，新增检查
  `ok: the session row names the stream rung (VP9 · 178 kbps, /api/stats vp9 / 178 kbps)`；
  把行上编码固定改成 h264 的变异重编前端后同一探针报
  `FAIL: row stream text 'H.264 · 146 kbps' is not 'VP9 · 146 kbps'`，还原后 PASS；
  `ctest` 144/144 全过、`npm test` 600 项全过、`check-version-sources` 报 0.13.28。
- 0.13.29 在摘要卡补回采集存活两行：`HostStatsSummary` 在「采集帧率 / 编码帧率」后按
  `pipeline.since_frame_ms` 显示「最后一帧」（`inputAgo`，悬停沿用 `stats.frameAgeHint` 给出
  最近读屏时间与窗口内跳过采样数），按 `pipeline.state` 显示「采集状态」（直接打印宿主判定词
  `stats.livenessState.*`，悬停为 `stats.livenessHint`），旧核不带这两个字段时整行隐藏。
  `tools/session_kick_page_probe.py` 改用 `data-metric` 读整张卡的指标：帧龄按 `inputAgo`
  解析后与 `/api/stats.pipeline.since_frame_ms` 相差不超过一个 2 秒轮询窗口（4 秒），悬停必须
  同时提到读屏年龄与跳过采样；采集状态词与悬停文案必须与 zh-CN 文案逐字一致；`--self-test`
  90 项（新增 14 项，覆盖缺行、差值过大、格式不符、悬停缺失、状态词不符、未知状态与旧核无
  字段）。本机（0.13.29 构建）`SESSION KICK PAGE PROBE: PASS`，新增检查
  `ok: the live status card shows frame age (10 ms) and capture state (出帧中, /api/stats state 'live', since_frame_ms 13 ms)`；
  把帧龄固定改成 `12.4 s` 的变异重编前端后同一探针报
  `FAIL: frame age 12400 ms disagrees with /api/stats since_frame_ms 30`，还原后 PASS；
  `ctest` 144/144 全过、`npm test` 600 项全过、`check-version-sources` 报 0.13.29。
- 0.13.30 在摘要卡补上回环音频三行：`HostStatsSummary` 按 `/api/stats.audio` 在可用时显示
  「音频」（格式与收听路数，`audioFormatText` 与完整卡片共用，悬停为回环后端）、「音频码率」
  （`formatKbps(kbps)`）与「音频质量」（有档位时），不可用时显示「音频：未启用」并把宿主理由放在
  悬停里，且不打印码率/质量行；旧核不带该块时三行都隐藏。`tools/session_kick_page_probe.py`
  追加音频行断言（可用/关闭两种状态都要与 `/api/stats.audio` 逐项一致），`--self-test` 90 → 104。
  本机（0.13.30 构建，pulse 回环可用）`SESSION KICK PAGE PROBE: PASS`，新增检查
  `ok: the live status card names loopback audio (24 kHz · 单声道 · 0 路收听, /api/stats available: true, backend 'pulse', quality 'balanced')`；
  把码率固定改成 42 的变异重编前端后同一探针报 `FAIL: audio bitrate '42 kbps' is not '—'`，
  还原后 PASS；`ctest` 144/144 全过、`npm test` 601 项全过、`check-version-sources` 报 0.13.30。
- 0.13.31 在摘要卡补上变化来源与编码/抓屏耗时 P95 三行：`HostStatsSummary` 按
  `/api/stats.capture` 显示「变化来源」（damage 订阅 / 定时采样 / DXGI 脏矩形，悬停给出整屏与
  局部读次数、tile 比较数、多个 damage 矩形时的并集范围），按 `/api/stats.pipeline` 在
  `measured` 后显示「编码耗时 P95」（`encode_p95_us`），在 `grabs > 0` 时显示「抓屏耗时 P95」
  （悬停给出窗口内抓屏次数、最慢一次与跳过采样数）；合成源或旧核没有变化来源/未计时读屏时
  对应行隐藏。判定抽到 `frontend/src/lib/capture-stats.ts` 的 `capturePathView`
  （完整卡片 `HostStatsCard` 也改用它，文案逐字不变），`capture-stats.test.mjs` 新增 4 组断言。
  `tools/session_kick_page_probe.py` 追加诊断行断言（`--self-test` 104 → 128）并加
  `--capture` 本地真采集开关；本机合成源跑出
  `ok: the live status card shows capture diagnostics (encode P95 2.6 ms, damage None -> '', grabs 0 -> '')`，
  真 X11 采集（`DISPLAY=:0 XDG_SESSION_TYPE=x11 --capture`）跑出
  `ok: ... (encode P95 13.1 ms, damage 'timer-only' -> '定时采样', grabs 22 -> '4.1 ms')`，均
  `SESSION KICK PAGE PROBE: PASS`；把编码 P95 固定写成 9.9 的变异重编前端后探针报
  `FAIL: encode P95 '9.9 ms' disagrees with /api/stats '3.6 ms'`，还原后 PASS；
  `ctest` 144/144、`npm test` 605 项全过、`check-version-sources` 报 0.13.31。
- 0.13.32 在摘要卡补上画面排队深度与宿主内存峰值悬停：`HostStatsSummary` 按
  `/api/stats.pipeline.queue_depth` 显示「队列深度」一行（旧核不带该字段时整行隐藏），
  「宿主内存」悬停给出启动以来峰值（`totals.rss_peak_bytes`，缺省或 0 时退回纯数值提示）；
  内存格式化 `memorySize` 从两张卡片提到 `frontend/src/lib/host-stream.ts` 共用，
  `host-stream.test.mjs` 新增 2 组断言（`npm test` 605 → 607）。`tools/session_kick_page_probe.py`
  追加队列深度与内存峰值悬停断言（`--self-test` 128 → 143），本机合成源跑出
  `ok: the live status card shows queue depth and memory peak (queue 2, memory 96 MiB hover '启动以来峰值：115 MiB', /api/stats peak 120410112)`，
  真 X11 采集（`DISPLAY=:0 XDG_SESSION_TYPE=x11 --capture`）跑出
  `ok: ... (queue 2, memory 279 MiB hover '启动以来峰值：279 MiB', /api/stats peak 292392960)`，
  均 `SESSION KICK PAGE PROBE: PASS`；把峰值固定写成 1 MiB 的变异重编前端后探针报
  `FAIL: memory peak '启动以来峰值：1 MiB' disagrees with /api/stats rss_peak_bytes 121241600`，
  把队列深度固定写成 9 的变异报 `FAIL: queue depth '9' disagrees with /api/stats 2`，
  还原后均 PASS；`ctest` 144/144、`npm test` 607 项全过、`check-version-sources` 报 0.13.32。
- 0.13.34 在摘要卡给采集后端补上停止标记与悬停说明：`HostStatsSummary` 的「采集后端」行
  按 `/api/stats.capture.running === false` 追加 ` (未运行)`（旧核不带该字段时不加标记），
  悬停文案与完整卡片、首页屏幕芯片共用 `captureChipHint`：真实后端显示「采集后端：<名字>」，
  合成回退显示宿主给出的原因；判定抽到 `frontend/src/lib/capture-stats.ts` 的
  `captureBackendView`，`capture-stats.test.mjs` 新增 2 组断言（`npm test` 607 → 609）。
  `tools/session_kick_page_probe.py` 追加采集后端行与悬停断言（`--self-test` 143 → 152），
  本机合成源跑出 `ok: the live status card names the capture backend (synthetic, hover 'capture disabled by configuration; using synthetic frames', /api/stats backend 'synthetic' running True)`，
  真 X11 采集（`DISPLAY=:0 XDG_SESSION_TYPE=x11 --capture`）跑出
  `ok: ... (x11-shm, hover '采集后端：x11-shm', /api/stats backend 'x11-shm' running True)`，
  均 `SESSION KICK PAGE PROBE: PASS`；把停止标记固定为总是显示的重编前端变异报
  `FAIL: capture backend 'synthetic (未运行)' is not 'synthetic'`，把悬停文案去掉的变异报
  `FAIL: capture backend hover text 'x11-shm' is not '采集后端：x11-shm'`，还原后均 PASS；
  `npm run build` 通过、`check-version-sources` 报 0.13.34。
- 0.13.41 在摘要卡给输入后端补上不可用标记与悬停说明：`HostStatsSummary` 的「输入后端」行
  复用 `inputVerdict`，按 `/api/stats.input.available !== true` 追加 ` (不可用)`，悬停显示
  宿主给出的原因（`note`），旧核不带该块或后端名为空时整行隐藏，与完整卡片
  `HostStatsCard` 逐字一致。`tools/session_kick_page_probe.py` 追加输入后端行与悬停断言
  （`--self-test` 152 → 161），本机合成源跑出
  `ok: the live status card names the input backend (none (不可用), hover 'input disabled by configuration', /api/stats backend 'none' available False)`，
  真 X11 采集（`DISPLAY=:0 XDG_SESSION_TYPE=x11 --capture`）同样 `SESSION KICK PAGE PROBE: PASS`；
  把不可用标记去掉的变异重编前端后探针报
  `FAIL: input backend 'none' is not 'none (不可用)'`，还原后 PASS；`npm test` 614/614、
  `ctest` 146/146、`check-version-sources` 报 0.13.41。
- 在摘要卡补上宿主运行时长：`HostStatsSummary` 按 `/api/stats.totals.uptime_ms` 显示
  「运行时长」一行，与完整卡片标题里的 `已运行 …` 共用从 `HostStatsCard` 提到
  `frontend/src/lib/host-stream.ts` 的 `uptimeSpan`（秒 → 分秒 → 时分 → 天时，旧核不带
  `uptime_ms` 时整行隐藏），`host-stream.test.mjs` 新增 2 组断言（`npm test` 614 → 616）。
  `tools/session_kick_page_probe.py` 追加运行时长行断言（`--self-test` 161 → 169），
  本机合成源跑出 `ok: the live status card shows the host uptime (4s, /api/stats uptime_ms 4764)`，
  真 X11 采集（`DISPLAY=:0 XDG_SESSION_TYPE=x11 --capture`）跑出
  `ok: ... (8s, /api/stats uptime_ms 8479)`，均 `SESSION KICK PAGE PROBE: PASS`；把行上的值
  固定写成 9 小时的变异重编前端后探针报
  `FAIL: uptime '9h 0m' is ahead of /api/stats uptime_ms 19570`，还原后 PASS；
  `npm run build` 通过、`check-version-sources` 报 0.13.41。
- 0.13.42 在摘要卡给会话行补上数据过期标记与丢帧速率文案：`HostStatsSummary` 对
  `viewer.age_ms > 6000` 的会话追加 `数据过期`，并按宿主窗口丢帧率在累计丢帧后追加
  `N 帧/分`（窗口归零时显示「当前不再丢帧」），与完整卡片 `HostStatsCard` 共用抽到
  `frontend/src/lib/host-congestion.ts` 的 `sessionStale` / `sessionDropTrend`
  （`VIEWER_STALE_MS = 6000`），`host-congestion.test.mjs` 新增 2 组断言（`npm test`
  616 → 618）。`tools/session_kick_page_probe.py` 追加会话行过期/丢帧趋势断言
  （`--self-test` 169 → 181），探针在停报健康 7 秒后跑出
  `ok: the session row marks the viewer stale after seven silent seconds ('数据过期', /api/stats viewer age_ms 11266)`，
  恢复上报后跑出 `ok: the session row clears the stale marker once the viewer reports health again`，
  安静会话跑出 `ok: the quiet session row carries no drop trend (egress_drops 0)`；
  本机合成源与真 X11 采集（`DISPLAY=:0 XDG_SESSION_TYPE=x11 --capture`）均
  `SESSION KICK PAGE PROBE: PASS`；`npm run build` 通过、`ctest` 146/146、
  `check-version-sources` 报 0.13.42。
- 0.13.43 在摘要卡会话行补上「暂无输入」占位：`HostStatsSummary` 在本查看端尚未发过
  输入事件（`input_events` 为 0）时显示完整卡片同一句 `stats.noInput`（「暂无输入」），
  带 `data-session-noinput` 供探针定位；一旦有事件到达就换成事件计数与距上次输入的年龄，
  占位同时消失。`tools/session_kick_page_probe.py` 在发送输入前要求行上出现该占位且
  文案逐字一致、发送后要求占位被替换（`--self-test` 181 → 184，新增缺占位、占位文案不符、
  有事件后仍留占位三条）。本机合成源跑出
  `ok: the session row shows '暂无输入' before the viewer sends input` 与
  `ok: the session row counts the input this viewer sent (输入 1 次 · 2.0 s 前, /api/stats input_events 1) and replaces '暂无输入'`，
  真 X11 采集（`DISPLAY=:0 XDG_SESSION_TYPE=x11 --capture`）同样 `SESSION KICK PAGE PROBE: PASS`；
  把占位改成不渲染的变异重编前端后探针报
  `FAIL: session #1 does not show '暂无输入' before the viewer sends input`，还原后 PASS；
  `npm test` 618/618、`npm run build` 通过、`ctest` 146/146、
  `check-version-sources` 报 0.13.43。
- 0.13.44 在摘要卡补上空会话列表的占位：`HostStatsSummary` 在拿到 `/api/stats` 读数但
  `sessions` 为空时显示完整卡片同一句 `stats.noSessions`（「当前没有连接。」），带
  `data-session-empty` 供探针定位；有会话行时该行消失，尚未拿到读数时也不显示，避免
  把「还没轮询到」误报成「没人连」。`tools/session_kick_page_probe.py` 在刚打开页面时
  要求该占位存在且文案逐字一致、连接一个查看端后要求占位消失（`--self-test` 184 → 188，
  新增缺占位、文案不符、有行仍留占位、空列表通过四条）。本机合成源跑出
  `ok: a fresh host prints '当前没有连接。' in place of session rows` 与
  `ok: the '当前没有连接。' line gives way once session #1 is listed`；真 X11 采集
  （`DISPLAY=:0 XDG_SESSION_TYPE=x11 --capture`）同样 `SESSION KICK PAGE PROBE: PASS`；
  把占位改成不渲染的变异重编前端后探针报
  `FAIL: card hides the empty-session line on a host with no sessions`，还原后 PASS；
  `npm test` 618/618、`npm run build` 通过、`ctest` 146/146、
  `check-version-sources` 报 0.13.44。
- 0.13.45 在摘要卡会话行补上「暂无客户端上报」占位：`HostStatsSummary` 在查看端
  尚未上报任何健康样本（`viewer.age_ms` 为 0）时显示完整卡片同一句 `stats.noViewer`
  （「暂无客户端上报」），带 `data-session-noviewer` 供探针定位；样本到达后占位被
  「RTT N ms」替换，不再留空位。`tools/session_kick_page_probe.py` 把 `rtt_problem`
  扩展为同时校验占位：未上报时必须存在且文案逐字一致、上报后必须消失
  （`--self-test` 188 → 191，新增缺占位、文案不符、上报后仍留占位三条）。本机合成源
  跑出 `ok: the session row shows '暂无客户端上报' before the viewer reports a sample` 与
  `ok: the session row shows the viewer's reported RTT (RTT 42 ms, /api/stats 42.0 ms) and replaces '暂无客户端上报'`；
  真 X11 采集（`DISPLAY=:0 XDG_SESSION_TYPE=x11 --capture`）同样 `SESSION KICK PAGE PROBE: PASS`；
  把占位改成不渲染的变异重编前端后探针报
  `FAIL: session #1 does not show '暂无客户端上报' before the viewer reports a sample`，
  还原后 PASS；`npm test` 618/618、`npm run build` 通过、`ctest` 146/146、
  `check-version-sources` 报 0.13.45。
- 0.13.46 在摘要卡表头补上「采集中 / 空闲」状态标：`HostStatsSummary` 在拿到
  `/api/stats` 读数后按 `pipeline.measured` 显示完整卡片同一对词 `stats.live`
  （「采集中」）或 `stats.idle`（「空闲」），带 `data-live-state` 供探针定位；尚未拿到
  读数时不渲染，避免把首次轮询误读成空闲。`tools/session_kick_page_probe.py` 新增
  `live_state_problem` 校验该标记的属性、文案与 `/api/stats.pipeline.measured` 一致
  （`--self-test` 191 → 197，新增实测/未实测通过、属性不符、缺字段、缺标记、文案不符
  六条）。本机合成源跑出 `ok: the card header shows the live-state chip (采集中,
  /api/stats measured True)`，真 X11 采集（`DISPLAY=:0 XDG_SESSION_TYPE=x11 --capture`）
  同样 `SESSION KICK PAGE PROBE: PASS`；把标记改成不渲染的变异重编前端后探针报
  `FAIL: card header shows no live-state chip although /api/stats reports measured=True`，
  还原后 PASS；`npm test` 618/618、`npm run build` 通过、`ctest` 146/146、
  `check-version-sources` 报 0.13.46。
- 0.13.47 在摘要卡会话行补上完整卡片的单行压力结论：把四档措辞
  （`每分钟丢 N 帧` / `已丢弃 N 帧` / `控制通道排队 N 字节` / `画面排队 N KiB`）和
  优先级（丢帧 > 控制排队 > 画面排队 ≥ 512 KiB）收进
  `frontend/src/lib/host-congestion.ts` 的 `sessionPressureNote`，完整卡片与摘要卡
  共用同一实现，摘要卡带 `data-session-pressure-note` 供探针定位；健康会话不渲染。
  `tools/session_kick_page_probe.py` 新增 `pressure_note_problem` 校验属性与文案
  （`--self-test` 197 → 208，新增健康无结论、健康误报、实时丢帧速率、累计丢帧、控制排队、
  画面排队、舍入不符、优先级不符、文案不符、有压力缺结论、窗口归零后仍报丢帧十一条）。
  本机合成源与真 X11 采集（`DISPLAY=:0 XDG_SESSION_TYPE=x11 --capture`）均
  `SESSION KICK PAGE PROBE: PASS`；探针在页面自己的 `/api/stats` 轮询里依次注入四组压力读数，
  输出 `the session row prints the pressure note ('画面排队 600 KiB' / '控制通道排队 64 字节' /
  '已丢弃 4 帧' / '每分钟丢 120 帧')` 并确认恢复真实读数后结论消失；把摘要卡渲染改成不显示后
  重编前端，探针报 `FAIL: row shows no pressure note although /api/stats reports
  drops=0 backlog=614400 control=0 drop_rate_per_min=0`，还原后 PASS；
  `npm test` 619/619、`npm run build` 通过、`ctest` 146/146、`check-version-sources` 报 0.13.47。
- 0.13.48 在摘要卡会话行补上查看端自报的丢帧数与接收速率：`HostStatsSummary` 在查看端上报过
  健康样本（`viewer.age_ms > 0`）后，`viewer.dropped > 0` 时显示「查看端丢弃 N 帧」
  （`data-session-viewer-dropped`），`viewer.rx_rate > 0` 时以与媒体行相同的单位显示
  「接收 N KiB/s」（`data-session-rx`，复用 `trafficSize`）；两者为 0 或尚未上报时整项隐藏，
  完整卡片 `HostStatsCard` 会话行同步同一份措辞（共用 `stats.viewerDropped` / `stats.viewerRx`
  文案）。`tools/session_kick_page_probe.py` 新增 `viewer_health_problem` 校验属性、文案与
  `/api/stats.sessions[].viewer.dropped` / `.rx_rate` 一致（`--self-test` 208 → 219，新增健康
  上报、落后上报、缺丢帧、丢帧数不符、文案不符、单位不符、无丢帧误报、缺接收速率、未上报却显示
  速率、未上报却显示丢帧、未上报时保持安静十一条）；实跑先断言 12000 B/s 样本显示
  「接收 12 KiB/s」且不显示丢帧，再发送 `dropped: 1, rx: 48000` 断言更新为「查看端丢弃 1 帧」
  与「接收 47 KiB/s」，随后立刻发回健康样本以免宿主降速影响后续检查。本机合成源与真 X11 采集
  （`DISPLAY=:0 XDG_SESSION_TYPE=x11 --capture`）均 `SESSION KICK PAGE PROBE: PASS`；把丢帧文案
  改成「查看端丢了 {{value}} 帧」后重编前端，探针报 `FAIL: row viewer drops text '查看端丢了 1 帧'
  is not '查看端丢弃 1 帧'`，还原后 PASS；`npm test` 619/619、`npm run build`、`npx tsc --noEmit`
  通过、`ctest` 146/146、`check-version-sources` 报 0.13.48。
- 0.13.49 在两张状态卡的采集诊断区补上「送出延迟 P95」：`HostStatsSummary` 与
  `HostStatsCard` 在 `pipeline.measured` 且 `pipeline.age_p95_us > 0` 时显示
  「送出延迟 P95」，值为从采集完成到帧离开宿主（含编码与排队）的 P95，悬停说明写明口径；
  窗口尚未送出任何帧时整行隐藏，不打印 0.0 ms。`tools/session_kick_page_probe.py` 新增
  `send_latency_problem`，校验行是否存在、单位、数值与 `/api/stats.pipeline.age_p95_us`
  一致（允许取上一轮采样值）以及悬停文案（`--self-test` 219 → 229，新增命中、数值不符、
  测量窗口缺行、未测量带行、未测量隐藏、未送帧带行、未送帧隐藏、上一轮采样、悬停缺说明、
  非毫秒读数十条）。本机合成源与真 X11 采集（`DISPLAY=:0 XDG_SESSION_TYPE=x11 --capture`）
  均 `SESSION KICK PAGE PROBE: PASS`，实跑输出 `send latency P95 397.5 ms`（X11 采集
  `420.1 ms`）；把摘要卡数值写死为 `9.9 ms` 后重编前端，探针报
  `FAIL: send latency '9.9 ms' disagrees with /api/stats '399.3 ms'`，还原后构建哈希一致
  并 PASS；`npm test` 619/619、`npm run build`、`npx tsc --noEmit` 通过、`ctest` 146/146、
  `check-version-sources` 报 0.13.49。
- 0.13.53 在两张状态卡的 Telegram 通知行后补上「Telegram 审批」：读
  `/api/stats.telegram` 的 `commands`、`approved`、`denied`、`ignored`、
  `callbacks_stale`，值为「命令 N · 批准 N · 拒绝 N」，非零时追加「忽略 N」与
  「过期按钮 N」，悬停说明写明统计口径；等待绑定期间整行隐藏，旧核不带这些计数时
  整行隐藏（`telegramApprovalCounts()`，3 组单测进 `telegram-stats.test.mjs`）。
  `tools/telegram_ui_probe.py` 在绑定后断言该行显示「命令 0 · 批准 0 · 拒绝 0」与
  悬停文案，再向假 Bot 推 `/approve 999`，断言核心应答后页面行为「命令 1 · 批准 0 ·
  拒绝 0」；实跑 `TELEGRAM UI PROBE: PASS`（含新增四条 ok 行）。`npm test` 619 → 622、
  `npx tsc --noEmit`、`npm run build` 通过、`ctest` 162/162、`check-version-sources`
  报 0.13.53。
- 0.13.53 在两张状态卡的采集诊断区补上「关键帧」：`HostStatsSummary` 与 `HostStatsCard`
  按 `/api/stats.capture.keyframes` 与 `.frames` 显示 `关键帧/总帧数`，悬停重复这两个数字并说明
  首帧、编码器重建或观看端请求都会触发关键帧；判定抽到 `frontend/src/lib/capture-stats.ts`
  的 `captureKeyframesView`，旧核不带计数器或尚未送出任何帧时整行隐藏，不打印 `0/0`。
  `capture-stats.test.mjs` 新增 2 组断言（`npm test` 619 → 621）。
  `tools/session_kick_page_probe.py` 新增 `keyframes_problem` 校验数值、格式与悬停文案
  （`--self-test` 229 → 240，新增命中、计数不符、悬停数字不符、悬停缺说明、非键值对、
  有帧缺行、无帧带行、无帧隐藏、缺计数器带行、无计数器隐藏、上一轮采样十一条）。本机合成源
  跑出 `ok: the live status card counts the capture keyframes (4/143, /api/stats 4/143)`，
  真 X11 采集（`DISPLAY=:0 XDG_SESSION_TYPE=x11 --capture`）跑出 `(1/198, /api/stats 1/198)`，
  均 `SESSION KICK PAGE PROBE: PASS`；把摘要卡数值写成固定 `9` 后重编前端，探针报
  `FAIL: keyframes '9/264' disagrees with /api/stats '6/280'`，还原后构建哈希一致并 PASS；
  `npm test` 621/621、`npm run build`、`npx tsc --noEmit` 通过、`ctest` 146/146、
  `check-version-sources` 报 0.13.53。
- 0.14.3 在两张状态卡的会话行补上查看端未涂画面：`HostStatsSummary` 与 `HostStatsCard`
  按 `/api/stats.sessions[].viewer` 的 `frame_ack`、`inflight_frames`、`ack_window` 显示
  「未涂帧 N/M」（达到窗口时以告警色标出，宿主正是此时暂缓送出下一帧），悬停说明涂帧确认
  与窗口口径；只对声明 `frame_ack` 的观看端显示，未涂数为 0、尚未收到首次确认（没有
  `ack_window`）或旧核不带这些字段时整行隐藏。判定抽到 `frontend/src/lib/viewer-ack.ts`
  的 `viewerAckView`，5 组单测进 `viewer-ack.test.mjs`（`npm test` 633 → 638）。
  `tools/session_kick_page_probe.py` 新增 `viewer_ack_problem` 校验数值、文案、悬停与 held
  标记（`--self-test` 240 → 253，新增 13 条），并把确认字段并入压力注入场景，避免给会话
  多等一轮轮询：本机合成源跑出 `未涂帧 2/3`（held=0）与 `未涂帧 3/3`（held=1），清除注入后
  回到隐藏，`SESSION KICK PAGE PROBE: PASS`；真 X11 采集（`DISPLAY=:0 XDG_SESSION_TYPE=x11
  --capture`）同样 PASS；把摘要卡改成固定 `未涂帧 9/9` 后重编前端，探针报 `FAIL: row
  unpainted frames '9/9' disagrees with /api/stats '2/3'`，还原后构建哈希一致
  （`c64fb83b…`）；`npm test` 638/638、`npm run build`、`npx tsc --noEmit` 通过、`ctest`
  148/148、`check-version-sources` 报 0.14.3。
- 0.14.4 在两张状态卡的会话行补上查看端确认节拍：`HostStatsSummary` 与 `HostStatsCard`
  按 `/api/stats.sessions[].viewer` 的 `ack_interval_ms`、`ack_age_ms`、`ack_window` 显示
  「确认间隔 N ms · 上次确认 N 前」，悬停说明平均确认间隔如何把未涂窗口定为 1/2/3 张
  （≥ 800 ms 收窄到 1、≥ 400 ms 收窄到 2、否则 3），并注明确认超过 3 s 未更新后宿主
  不再据此暂缓发送；`ack_age_ms` 超过 3000 ms 时该读数转告警色。判定抽到
  `frontend/src/lib/viewer-ack.ts` 的 `viewerAckCadence`，4 组单测进 `viewer-ack.test.mjs`
  （`npm test` 638 → 642）。`tools/session_kick_page_probe.py` 新增
  `viewer_ack_cadence_problem` 校验数值、文案、悬停与 lapsed 标记（`--self-test`
  253 → 263，新增 10 条），并把慢速过期节拍并入压力注入场景：本机合成源与真 X11 采集
  均跑出 `确认间隔 130 ms · 上次确认 120 ms 前`（lapsed=0）及
  `确认间隔 1.0 s · 上次确认 3.5 s 前`（lapsed=1），`SESSION KICK PAGE PROBE: PASS`；
  把节拍间隔写成固定 `999` 后重编前端，探针报
  `FAIL: row acknowledgement cadence '999,120' disagrees with /api/stats '130,120'`，
  还原后构建哈希一致（`5bfeced6…`）；`npm test` 642/642、`npm run build`、
  `npx tsc --noEmit` 通过、`ctest` 148/148、`check-version-sources` 报 0.14.4。

## 4. Telegram 通知

行为、配置与探针覆盖见 `docs/m4-telegram.md`（访问请求告警、内联按钮一次性审批、
`/approve` `/deny`、`/bind` 绑定与持久化、会话事件、发布完成通知）。
本轮把两个端到端探针接进了每个 PR 的 linux 作业（PR #717，0.12.390）：

```
Telegram alert and binding acceptance (fake Bot API)
telegram probe: all checks passed
telegram bind probe: all checks passed
```

本机复跑同一组（假 Bot API，无外网、无真 token）：

```
telegram probe: all checks passed
telegram bind probe: all checks passed
```

发布完成通知的本地自测 `python3 tools/test-release-notify.py` 由 `version-sources`
作业每次运行（PR #717 通过），`v0.12.390` 的 `Release Desktop` 已带该步骤。
真 token 的真实投递只会在配置了 Actions secret 的发布里发生，本地探针不验证外网可达性。

## 5. 矩阵与门禁

| 平台 / 项 | 自动化覆盖 | 本轮证据 | 仍需真机 |
| --- | --- | --- | --- |
| Linux（CI `Functional` linux） | X11 采集、剪贴板、QUIC 3% 丢包、显示切换、Telegram 两探针、协议/终端/文件、音频通道协商与拒绝 | PR #717 `linux` 成功；main `v0.12.390` 推 main 后 `linux` 成功；Wayland 会话见下 | 音频出声、真实多显示器热插拔 |
| Windows（CI `Functional` windows / drag-windows） | DXGI + SendInput + Win32 剪贴板；平台单测；协议/帧/终端；拖拽 | PR #717 `windows`、`drag` 成功；main `drag-windows` 成功 | WASAPI 回环出声（CI 无播放设备）、Windows 10/11 真机 |
| macOS（tag CI `macos-core` / `macos-shell`） | 平台层编译链接、剪贴板运行时冒烟（`MOLINK_CLIPBOARD_MACOS_TEST=1`）、薄壳启动冒烟 | 见 `docs/macos.md`；不在 PR 门禁内 | 采集/注入 TCC 权限与真机被控 |
| Windows 7 x86 | Release Desktop 的 `win7-codecs` 构建 | `v0.12.390` 发布运行 | 真机兼容层手测 |
| Android | `android.yml` 构建 | PR #717 `android` 成功 | — |
| Mint 22 | 无 CI | — | 手测（docs/release-checklist.md） |

PR 门禁固定为 `Functional`（linux / windows / drag）、`Platform gates`、`Version sources`，
改动 Android 或打标签时追加对应作业；`pointerlock-windows`、`drag-windows`、`android`
在 PR 上要标签才跑，推 main 时全跑（`docs/release-policy.md` §2）。

### Wayland 会话实测（本机 GNOME Wayland，2026-12-18）

矩阵里 Linux 的「Wayland 会话」在本机 GNOME 会话上实测（`loginctl` 报 `Type=wayland`、
`Active=yes`、`LockedHint=no`），宿主是桌面正在运行的 0.12.446 构建（`/opt/molink`）。
`/healthz` 报 `capture=wayland-portal`、`input=wayland-portal`、`clipboard=x11-selection`、
`audio=pulse`；`/api/state` 的 `session_type=wayland`，显示器一项 `Wayland (portal)`
1920×1080。启动日志：

```
molink display: Wayland session uses xdg-desktop-portal for capture and input. ...
molink portal: session started: streams=1 devices=3
molink portal: cursor mode unavailable, continuing without cursor: SelectSources failed: Unavailable cursor mode 1；cursor mode 2 也不可用: SelectSources failed: Unavailable cursor mode 2
```

用 `tools/session_shot.py --url http://127.0.0.1:28418 --id 127.0.0.1:28418 --code <验证码>
--out /tmp/wayland-session.png` 连上该宿主，拿到真实桌面首帧：

```
clicked=连接
waiting: canvases=0 connected=False elapsed=0s
canvas=1920x1080
out=/tmp/wayland-session.png
label=Remote screen canvases=1
```

截图 sha256 `4998a6de89581d6febd5f75ab719fa60d25ad009270b6ef97460e687aa2c8276`（1280×757，
RGB 均值 61.6/62.5/76.4、标准差 79.7/76.6/73.2），画面是当前 GNOME 桌面的顶栏时钟
（00:56，与抓图时间一致）、Dock 与正在运行的浏览器窗口，不是静态占位或黑屏。门户拒绝了
光标模式，画面里没有宿主光标，与 `docs/wayland.md` 的降级说明一致；Wayland 输入注入与
组合键不在本轮复测范围。

## 6. 24h 长稳（0.12.556 与 0.13.3 轮 PASS）

`tools/soak_test.py` 与 `tools/soak_session.py` 已就绪（见 `docs/soak.md`）。2026-12-21 20:39
`soak-2026-12-20c.log.report` 判 **PASS**（`cycles=112250 ok=112250 failed=0 elapsed=86400.6s`，
峰值 47.6MB、斜率 -0.26MB/h，见本节末），M4 验收里的「24h soak 0 崩溃」一项由此满足；
覆盖 0.12.557–0.12.568 与 0.13.x 的 WS 直连通道分类等改动的 0.13.3 轮在 2026-12-22 07:28
也判 **PASS**（`cycles=116746 ok=116746 failed=0 elapsed=86400.7s`，峰值 88.8MB、
斜率 -0.93MB/h，见本节末），作为较新 main 的 24h 回归证据。
在该两轮之前，三轮跑满 24h 的旧轮（0.12.445、0.12.464、0.12.486）各有 1 个探针读超时周期，
按 `tools/soak_report.py` 的判定都是 FAIL，记录保留在下面。`--duration 86400 --pid`
可同时看崩溃与内存，30 分钟单会话版本 `tools/soak_session.py --minutes 30` 只是预检。
宿主用 `tools/soak_launch.py` 起（独立配置目录与端口）：2026-12-16 那轮共用桌面配置目录
与 28418 端口，跑满 6h52m 时随桌面壳重启一起消失（`FAIL: host pid ... disappeared`），
计时重新开始，不能算作 24h 结果。

### 2 小时预检（0.12.464，2026-12-17）

24h 轮进行期间另起一轮 2h 预检，确认 0.12.445 之后主线 37 个提交没有引入回归：
`tools/soak_launch.py --minutes 120`，宿主 `0.12.464`（sha256
`5fc3bfe3aa8f0d5a17811ecc0dfadf686a7c8f624e7e113a7b6e31b0afc3088f`，副本
`~/molink-soak/molink-core-0.12.464-5fc3bfe3`），独立配置目录与 28528 端口。探针结尾：

```
cycles=9727 ok=9727 failed=0 elapsed=7200.5s
welcome latency p50=1ms p95=3ms
host rss start=23.6MB peak=46.5MB end=34.0MB growth=+10.5MB slope=-8.93MB/h samples=9728
```

9727 个周期全部成功、宿主没有消失、峰值 46.5MB（预算 600MB）。这轮不是 24h 验收：
启动器按默认 24h 门槛生成的 `.report` 判为 FAIL，列出的问题是
`elapsed=7200.5s is short of 24h (86400s) by 79200s` 与
`RSS slope -8.93MB/h exceeds ±1.00MB/h`；后者是内存单调回落（周期行 `rss` 从 43.0MB
降到 34.0MB），不是增长，但按判定规则仍超 ±1MB/h，2 小时窗口也不能替代 24h 的结尾斜率。
M4 的 24h 项仍以 0.12.445 与 0.12.464 两轮 24h 运行跑满后的判定为准。

### 两轮 24h（2026-12-17 起，0.12.445 / 0.12.464）：各 1 次读超时，判 FAIL

两轮都在独立配置目录与回环端口上跑（`tools/soak_launch.py --minutes 1440`），都已跑满
24h，判定取启动器写出的同名 `.report`（下表数字来自这两份报告）：

| 项 | 第一轮 | 第二轮 |
| --- | --- | --- |
| 宿主版本 / sha256 | 0.12.445 / `d9989a6d…` | 0.12.464 / `5fc3bfe3…` |
| 保留副本 | `~/molink-soak/molink-core-0.12.445-d9989a6d` | `~/molink-soak/molink-core-0.12.464-5fc3bfe3` |
| 日志 / 端口 / 配置目录 | `soak-2026-12-17b.log` / 28518 / `cfg-28630` | `soak-2026-12-17c.log` / 28538 / `cfg-28538` |
| 起跑时间 | 2026-12-17 15:03:53 | 2026-12-17 23:08:08 |
| 周期（cycles / ok / failed） | 114207 / 114206 / 1 | 115187 / 115186 / 1 |
| 跑满时长 | 86400.5 s | 86400.3 s |
| 欢迎延迟 p50 / p95 | 1 ms / 3 ms | 1 ms / 3 ms |
| RSS 起点 / 峰值 / 终点 / 斜率 | 32.0 / 54.4 / 21.8MB，-0.44MB/h | 23.6 / 45.7 / 19.0MB，-0.95MB/h |
| 判定 | FAIL | FAIL |

```
$ head -8 ~/molink-soak/soak-2026-12-17b.log.report
soak report: FAIL
log: /home/zwy/molink-soak/soak-2026-12-17b.log
  host: version=0.12.445 platform=linux core=/home/zwy/dev/molink-cc-window/build/molink-core sha256=d9989a6d…
  binary: sha256=d9989a6d… size=120400624 (/home/zwy/molink-soak/molink-core-0.12.445-d9989a6d)
  cycles=114207 ok=114206 failed=1 elapsed=86400.5s
  welcome latency p50=1ms p95=3ms
  host rss start=32.0MB peak=54.4MB end=21.8MB growth=-10.2MB slope=-0.44MB/h samples=114208
  problem: failed=1 cycles did not succeed
  problem: ok=114206 does not match cycles=114207
$ head -8 ~/molink-soak/soak-2026-12-17c.log.report
soak report: FAIL
  cycles=115187 ok=115186 failed=1 elapsed=86400.3s
  host rss start=23.6MB peak=45.7MB end=19.0MB growth=-4.6MB slope=-0.95MB/h samples=115188
  problem: failed=1 cycles did not succeed
  problem: ok=115186 does not match cycles=115187
```

两轮都跑满 24h，峰值 54.4MB / 45.7MB（预算 600MB），整窗斜率 -0.44 / -0.95MB/h 都在
±1.00MB/h 之内；唯一不合格项是各自那 1 个失败周期（原因见下），按判定规则 `failed=1`
即 FAIL，因此两轮都不能当作「24h 0 失败」的验收证据。

**2026-12-18 13:50 更新**：两轮各出现了一个 `terminal FAIL (terminal TimeoutError: )`
周期（第一轮 #107999、第二轮 #70997），前后周期均正常、宿主存活。复查宿主日志，
两轮在同一时刻（13:49:57–13:50:04）都出现约 3.5 s 的 WS 升级停顿，当时本机有并行
C++ 编译占满磁盘 IO（load average 14.77、io pressure some≈13%）。这是探针 3 s 读
超时在宿主卡顿时先到，不是产品失败；0.12.486 把每次读等放宽到 10 s、每阶段上限
20 s，并用 `tools/test_soak_timeouts.py` 固定 4 s 停顿通过、真挂死不通过。两轮按判定
规则以 `failed=1` 结束（见上表的 `.report` 数字），不能当作「24h 0 失败」的验收证据，
M4 的 24h 项要用 0.12.486 重跑一轮干净的 24h 后再勾选。

### 0.12.486 重跑（2026-12-18 14:15 起）：第 102522 周期超时，判 FAIL

按上面结论重跑的一轮，仍用 `tools/soak_launch.py --minutes 1440` 起在独立配置目录与
回环端口上。2026-12-19 07:00 的巡检读到 16.7h / 79964 周期 0 失败；到 12:09 的第
102522 个周期出现一次 `terminal FAIL (terminal TimeoutError: )`
（`connect=6ms welcome=7ms work=11629ms`），之后第 102523 个周期恢复正常、宿主进程
`1534984` 没有重启：

```
$ python3 tools/soak_report.py /home/zwy/molink-soak/soak-2026-12-18.log --progress
soak progress: running
  elapsed: 21.9h of 24.0h (91%), eta 2026-12-19 14:15
  last write: 0s ago
  cycles: 104420 rows, 104419 ok, 1 failed (last #104420 ok)
  rss: start=43.1MB current=22.6MB min=17.4MB peak=48.3MB samples=104420
  budget: peak 48.3MB of 600.0MB, 551.7MB headroom
  trend: rss -1.11MB/h over 21.9h, -0.91MB/h projected at 24.0h (limit ±1.00MB/h, from 104420 cycle rows)
  welcome latency: p50=1ms p95=3ms ok=104419
  failure: cycle 102522: terminal TimeoutError:
```

宿主日志 `soak-2026-12-18.log.host` 在 11:44:45.418 之后 13.5 s 没有新行
（下一条是 11:44:58.947 的 `WS 升级成功 /ws/session`），11:45:01–11:45:09 又有 8.8 s
停顿，内核在同一分钟记了一行 `mce: [Hardware Error]: Machine check events logged`
（11:44:57）；同机其它进程当时仍在持续写日志，宿主未退出、下一周期成功。这与前两轮
同样的单周期读超时（探针 10 s 读等）一样属于共同宿主机卡顿，不是宿主崩溃；但按
`tools/soak_report.py` 规则 `failed=1` 即 FAIL，本轮不能作为 M4 的 24h 验收证据。

2026-12-19 14:15 跑满 24h，启动器写出 `soak-2026-12-18.log.report`：

```
soak report: FAIL
  host: version=0.12.486 platform=linux core=/home/zwy/dev/molink-cc-window/backend/build/molink-core sha256=33c7de34…
  binary: sha256=33c7de34… size=11263960 (/home/zwy/molink-soak/molink-core-0.12.486-33c7de34)
  cycles=114605 ok=114604 failed=1 elapsed=86400.2s
  welcome latency p50=1ms p95=3ms
  host rss start=23.8MB peak=48.3MB end=19.0MB growth=-4.8MB slope=-0.92MB/h samples=114606
  problem: failed=1 cycles did not succeed
  problem: ok=114604 does not match cycles=114605
```

114605 个周期里 114604 个成功、1 个失败（第 102522 周期），欢迎延迟 1/3 ms，峰值 48.3MB
（预算 600MB）、斜率 -0.92MB/h 都在门槛内；判定仍为 FAIL。

### 0.12.507 重跑（2026-12-19 12:08 起）：第 65708 周期超时后本机重启，判 FAIL

用当前 main 的 0.12.507 重新起一轮 24h（`backend/build` 重编后 `ctest` 138 项全过，
8 项因环境/旧 libuvcpp 跳过），起跑读数：

| 项 | 本轮 |
| --- | --- |
| 宿主版本 / sha256 | 0.12.507 / `ded3161c1191217f4bbcba93cff733c7d60c0a96d9b2178cfcd065224d4625d9` |
| 保留副本 | `~/molink-soak/molink-core-0.12.507-ded3161c`（11289368 字节） |
| 日志 / 端口 / 配置目录 | `soak-2026-12-19.log` / 28558 / `cfg-28558` |
| 起跑时间 | 2026-12-19 12:08 |
| 起跑周期（ok / failed） | 46 / 0 |
| RSS 起点 / 当前 / 峰值 | 43.0 / 45.7 / 45.7MB |
| 欢迎延迟 p50 / p95 | 1 ms / 4 ms |

跑了 13.7 h 后在 2026-12-20 01:44 连续三个周期失败：

```
[65707] terminal ok                                               connect=     5ms welcome=     5ms work=  1003ms rss=  18.3MB
[65708] terminal FAIL (terminal TimeoutError: timed out during opening handshake) connect=  1144ms welcome= 36077ms work= 52137ms rss=  12.8MB
[65709] terminal FAIL (timeout: timed out during opening handshake) connect=     0ms welcome=     0ms work=     0ms rss=  12.2MB
[65710] terminal FAIL (timeout: timed out during opening handshake) connect=     0ms welcome=     0ms work=     0ms rss=  13.3MB
```

宿主日志 `soak-2026-12-19.log.host` 最后一条带时间戳的行是 `2026-12-20 01:44:21.284`
（`WS 升级成功 /ws/terminal`），此后只有不带时间戳的 `p2p:` 行；日志最后写入 01:53。
本机上一轮启动的 journal 结束于 `01:52:50`，`uptime -s` 报 `2026-12-20 01:54:32`
（重启），即宿主还没等到探针的下一次读就随整机一起消失，本轮没有 `.report`
（启动器随重启结束），不能作为 24h 验收证据。`journalctl -b -1 -k` 里 01:01:59–01:45:49
共 15 条 `mce: [Hardware Error]: Machine check events logged`，01:50:25 与 01:52:45 有
`systemd-journald: Under memory pressure, flushing caches.`，01:52:50 snapd 收到 SIGABRT：
与前几轮一样，问题在本机而不在宿主进程。

### 2026-12-20 的三轮重跑：0.12.524 被停、0.12.534 随本机重启消失、0.12.556 仍在跑

重启后先用 `backend/build` 当时的 0.12.524 起了一轮（`tools/soak_launch.py --minutes 1440`，
端口 28558、配置目录 `cfg-28558`、副本 `molink-core-0.12.524-529f89c7`，sha256
`529f89c7ce9f20c7772bf35240e373b935b9d81448e22b19df56ad37b3c09b3e`），起跑 02:03:19，
04:49 读数 12405 周期 0 失败。这轮跑到 5.1 h 被 `SIGTERM` 结束（`soak-2026-12-20.log.stopped`
记 `signal=SIGTERM signum=15 elapsed=18407.5s last_cycle=23842`，是同机重新起宿主时的
人工停止，不是宿主失败），启动器写出的 `.report` 判 FAIL：

```
soak report: FAIL
  problem: no summary line: run has not finished (23842 cycles so far, last #23842 ok)
  problem: run was stopped by SIGTERM after 5.1h at cycle 23842, not finished
```

接着用 0.12.534 起了一轮（07:59:49 起，`soak-2026-12-20b.log`，sha256 `7f488f3e…`）：
到 19:47:24（约 11.8 h）写了 54082 个周期、0 失败，之后本机因硬件 MCE 错误卡死并重启，
日志末尾是 NUL 填充、启动器随重启结束，没有 `.report`（与上一轮 0.12.507 的情况相同），
不能算验收证据。

20:39:45 起用 0.12.556 再起一轮（`soak-2026-12-20c.log`，端口 28568，配置目录 `cfg-28568`，
副本 `molink-core-0.12.556-e0ccbd0f`，sha256 `e0ccbd0fb18cde05089bced7d5d4cf61e6909bd0b3e9e03cd02669b71dbb5b3e`，
`--minutes 1440`），预计 2026-12-21 20:39 结束。2026-12-21 07:27 读数：10.8 h / 49056 周期
0 失败、RSS 起点 44.2MB / 当前 24.2MB / 峰值 47.6MB、欢迎延迟 p50 1ms p95 3ms
（`soak_report.py --progress`）。

### 0.13.3 并行重跑（2026-12-21 07:28 起）

0.12.556 那轮的二进制早于 0.12.557–0.12.568（WS 旧接口按 MOLK 包头分类通道、文件通道文本
路由）与 0.13.1–0.13.3（端口转发文本同载体、流模式采集不回退平铺），其中 WS 直连的通道
分类正是长稳走的路径，那轮即使跑满也不能代表当前 main。因此在同一台机器上另起一轮跑当前
main 的构建，与 0.12.556 并行：

| 项 | 本轮 |
| --- | --- |
| 宿主版本 / sha256 | 0.13.3 / `a9b87248f67e3566ebcc32dee5bb1817bc160f35a41fded20d0c435c76bccc35` |
| 保留副本 | `~/molink-soak/molink-core-0.13.3-a9b87248`（11353760 字节） |
| 日志 / 端口 / 配置目录 | `soak-2026-12-21.log` / 28578 / `cfg-28578` |
| 起跑时间 / 预计结束 | 2026-12-21 07:28:35 / 2026-12-22 07:28 |
| 启动器日志行 | `launch: host: version=0.13.3 platform=linux … sha256=a9b87248…`，`launch: preserved=/home/zwy/molink-soak/molink-core-0.13.3-a9b87248` |

两轮的判定由启动器结束时的同名 `.report` / `.report.md`（`tools/soak_report.py`）给出。
0.12.556 那轮先结束并在 20:39 判 **PASS**（见本节末），M4 的 24h 项由此满足；
0.13.3 那轮仍作为覆盖较新 main 的回归证据，跑满后以 `.report` 里的
`cycles=… ok=… failed=0 elapsed=86400…` 行为准。

### 2026-12-21 12:00 两轮读数（进行中）

`tools/soak_report.py <log> --progress`：

```
0.12.556 soak-2026-12-20c.log
  elapsed: 15.3h of 24.0h (64%), eta 2026-12-21 20:39
  cycles: 70253 rows, 70253 ok, 0 failed (last #70253 ok)
  rss: start=44.2MB current=27.6MB min=22.8MB peak=47.6MB samples=70253
  trend: rss -0.57MB/h over 15.3h, -0.16MB/h projected at 24.0h (limit ±1.00MB/h)
  welcome latency: p50=1ms p95=4ms ok=70253
0.13.3 soak-2026-12-21.log
  elapsed: 4.5h of 24.0h (19%), eta 2026-12-22 07:28
  cycles: 21070 rows, 21070 ok, 0 failed (last #21070 ok)
  rss: start=87.0MB current=44.5MB min=41.4MB peak=88.8MB samples=21070
  trend: rss -3.35MB/h over 4.5h, -0.14MB/h projected at 24.0h (limit ±1.00MB/h)
  welcome latency: p50=1ms p95=4ms ok=21070
```

两轮都还是 0 失败，峰值 47.6MB / 88.8MB（预算 600MB），外推斜率 -0.16 / -0.14MB/h 都在门槛内。

同机的 Docker `win10` 容器从 2026-12-20 20:47 起一直在跑（`docker inspect` 的 `StartedAt`
与 `RestartCount=0`），读数时占 4.96 GiB 内存、约 2.7% CPU，没有任何 VNC / RDP 连接，共享目录
最后一次写入是 2026-12-20 13:28。长稳与 guest 共用这台 30GB 机器的内存与 CPU，`docs/soak.md`
§1 要求长稳期间把 guest 停在停止状态，这轮没有停；若哪一轮出现单周期读超时，先看这一项
（需要人工 `docker stop win10`，本仓库脚本不动容器）。

为让下一次失败自己说明原因，0.12.529 起探针用 0.25 s 定时器量自己的事件循环滞后
（`probe stall: worst loop lag … at cycle N`；失败周期行下另有 `stall: probe loop lag …`），
见 `docs/soak.md`。

### 2026-12-21 18:00 两轮读数（进行中）

`tools/soak_report.py <log> --progress`：

```
0.12.556 soak-2026-12-20c.log
  elapsed: 21.3h of 24.0h (89%), eta 2026-12-21 20:39
  cycles: 99901 rows, 99901 ok, 0 failed (last #99901 ok)
  rss: start=44.2MB current=25.9MB min=22.8MB peak=47.6MB samples=99901
  trend: rss -0.31MB/h over 21.3h, -0.25MB/h projected at 24.0h (limit ±1.00MB/h)
  welcome latency: p50=1ms p95=3ms ok=99901
0.13.3 soak-2026-12-21.log
  elapsed: 10.5h of 24.0h (44%), eta 2026-12-22 07:28
  cycles: 50707 rows, 50707 ok, 0 failed (last #50707 ok)
  rss: start=87.0MB current=38.7MB min=35.5MB peak=88.8MB samples=50707
  trend: rss -1.64MB/h over 10.5h, -0.37MB/h projected at 24.0h (limit ±1.00MB/h)
  welcome latency: p50=1ms p95=3ms ok=50707
```

两轮仍是 0 失败，峰值 47.6MB / 88.8MB（预算 600MB），外推斜率 -0.25 / -0.37MB/h 都在门槛内；
0.12.556 那轮还剩 2.7 h，`.report` 由启动器在 20:39 写出。同机 Docker `win10` 容器仍在运行
（`StartedAt=2026-12-20T12:47:22Z`、`RestartCount=0`，同一时刻 `docker stats` 报
5.29 GiB / 15.4% CPU），长稳期间仍需人工 `docker stop win10` 把它停掉，见 `docs/soak.md` §1。

### 0.12.556 轮结束：PASS（2026-12-21 20:39）

启动器在 20:39 写出 `soak-2026-12-20c.log.report` 与同名 `.report.md`：

```
soak report: PASS
log: /home/zwy/molink-soak/soak-2026-12-20c.log
  host: version=0.12.556 platform=linux core=/home/zwy/dev/molink-cc-window/backend/build/molink-core sha256=e0ccbd0fb18cde05089bced7d5d4cf61e6909bd0b3e9e03cd02669b71dbb5b3e
  binary: sha256=e0ccbd0fb18cde05089bced7d5d4cf61e6909bd0b3e9e03cd02669b71dbb5b3e size=11312352 (/home/zwy/molink-soak/molink-core-0.12.556-e0ccbd0f)
  cycles=112250 ok=112250 failed=0 elapsed=86400.6s
  welcome latency p50=1ms p95=3ms
  host rss start=24.5MB peak=47.6MB end=25.4MB growth=+1.0MB slope=-0.26MB/h samples=112251
  checks: failed=0, 24.00h elapsed, peak 47.6MB, slope -0.26MB/h
```

112250 个周期全部成功、宿主没有消失、峰值 47.6MB（预算 600MB）、整窗斜率 -0.26MB/h 在
±1.00MB/h 内，是 24h 长稳的第一轮合格结果，M4 的「24h soak 0 崩溃」由此满足。同一时刻
0.13.3 轮（`soak-2026-12-21.log`）读数 13.2h / 63076 周期 0 失败、RSS 峰值 88.8MB、
外推斜率 -0.49MB/h，仍在跑，预计 2026-12-22 07:28 写出报告。

### 0.13.3 轮结束：PASS（2026-12-22 07:28）

启动器在 07:28 写出 `soak-2026-12-21.log.report` 与同名 `.report.md`：

```
soak report: PASS
log: /home/zwy/molink-soak/soak-2026-12-21.log
  host: version=0.13.3 platform=linux core=/home/zwy/dev/molink-cc-window/backend/build/molink-core sha256=a9b87248f67e3566ebcc32dee5bb1817bc160f35a41fded20d0c435c76bccc35
  binary: sha256=a9b87248f67e3566ebcc32dee5bb1817bc160f35a41fded20d0c435c76bccc35 size=11353760 (/home/zwy/molink-soak/molink-core-0.13.3-a9b87248)
  cycles=116746 ok=116746 failed=0 elapsed=86400.7s
  welcome latency p50=1ms p95=3ms
  host rss start=82.7MB peak=88.8MB end=28.0MB growth=-54.7MB slope=-0.93MB/h samples=116746
```

116746 个周期全部成功、宿主没有消失，峰值 88.8MB（预算 600MB）、整窗斜率 -0.93MB/h 在
±1.00MB/h 之内（起点 82.7MB、终点 28.0MB，内存单调回落）。这轮覆盖 0.12.557–0.12.568 与
0.13.x 的 WS 直连通道分类等改动，作为较新 main 的 24h 回归证据，与 0.12.556 一起满足
M4 的「24h soak 0 崩溃」。

## 7. 复核命令

```sh
cmake --build backend/build -j"$(nproc)"
ctest --test-dir backend/build
./tools/check-version-sources.sh
python3 tools/check-platform-branches.py
python3 tools/check-platform-includes.py
python3 tools/display_probe.py --core backend/build/molink-core --workdir /tmp/display
python3 tools/telegram_probe.py --core backend/build/molink-core --workdir /tmp/tg
python3 tools/telegram_bind_probe.py --core backend/build/molink-core --workdir /tmp/tg-bind
python3 tools/download_probe.py --self-test
python3 tools/download_probe.py --core backend/build/molink-core --web-root frontend/dist
python3 tools/test-release-notify.py
# 有声卡的机器上：
./backend/build/molink-core-pulse-audio-test
python3 tools/audio_opus_probe.py --core backend/build/molink-core
python3 tools/audio_lifecycle_probe.py --core backend/build/molink-core
python3 tools/audio_gate_probe.py --core backend/build/molink-core
python3 tools/audio_quality_probe.py --core backend/build/molink-core
python3 tools/audio_quality_restart_probe.py --core backend/build/molink-core
python3 tools/audio_quality_ui_probe.py --core backend/build/molink-core --web-root frontend/dist
python3 tools/audio_page_probe.py --core backend/build/molink-core --web-root frontend/dist
python3 tools/audio_page_probe.py --core backend/build/molink-core --web-root frontend/dist --lan
python3 tools/audio_quality_page_probe.py --core backend/build/molink-core --web-root frontend/dist
python3 tools/audio_toggle_page_probe.py --core backend/build/molink-core --web-root frontend/dist
# 带 TLS 的构建（没有 OpenSSL 的构建没有 QUIC，探针以 77/SKIP 退出）：
python3 tools/audio_quic_probe.py --core build-quic/molink-core
python3 tools/audio_quality_quic_probe.py --core build-quic/molink-core
```
