# Linux 宿主音频回环

M4 的「音频通道」在 Linux 上走 PulseAudio monitor（PipeWire 的 pulse 兼容层也走这条路），
把宿主正在播放的声音送给观看端。Windows 侧此前已用 WASAPI loopback 完成，`audio_hub`
（静音门、下混、订阅计数）两者共用，本次只补平台源。

## 1. 接口位置

- 实现：`backend/src/audio/pulse_audio.cpp`（`make_audio_source`，`__linux__`）
- 抽象：`backend/src/audio/audio.h` 的 `audio_source`
- 消费：`main.cpp` 建 `audio_hub`；`session_controller` 只在 `hub->available()` 时
  welcome 里宣告 `audio=true` 并给出 `audio_format`

macOS 仍是 `windows_audio.cpp` 里的空实现（M3 的 CoreAudio tap），
`windows_audio.cpp` 现在只在 `_WIN32` / `__APPLE__` 下各自定义一个 `make_audio_source`。

## 2. 运行时加载而不是链接

`libpulse-simple.so.0` 用 `dlopen` 打开，只声明跨 ABI 的两个结构
（`pa_sample_spec`、`pa_buffer_attr`，均带 `static_assert` 校验尺寸）。原因：

- 构建机（CI 与打包容器）没有 `libpulse-dev`，加依赖会让 core 编译失败；
- 无声音服务的服务器（headless）上 core 仍要能启动，缺库时降级为「无音频」
  而不是动态链接器直接拒绝启动；
- 产物不新增运行期依赖，deb/rpm 不必声明 `libpulse0`。

设备串固定 `@DEFAULT_MONITOR@`：用户切换输出时跟着切换；**不**回退到 `nullptr`
设备，因为那会打开默认**输入**（麦克风），等于把宿主的麦克风推给远端。

## 3. 延迟参数

`pa_buffer_attr.fragsize` 显式设为 20 ms（`rate * channels * 2 / 50` 字节）。
不设时服务端按 100 ms 分片交付，实测每个 20 ms 的读都要等满 100 ms，
语音会多出三分之一秒。设置后 400 ms 窗口稳定收到 19–20 个包。

读取失败（服务重启、输出设备被拔掉）不终止采集线程，按 250 ms → 2 s 退避重连，
与 WASAPI 侧一致；`stop()` 会 join 线程后再释放流，`stop()` 可重复调用。

## 4. 验收

本机（Ubuntu 26.10，PipeWire 1.6.8 + pipewire-pulse，输出「虚拟输出」）：

```
$ ./build/molink-core-pulse-audio-test
ok: the monitor reports itself available
source format: 48000 Hz, 2 ch, 16 bit
ok: capture runs at 48 kHz
ok: capture is stereo
ok: capture is 16-bit PCM
ok: capture starts on the monitor
captured 76800 bytes in 20 packets, peak 0.0884
ok: samples are whole stereo 16-bit frames
ok: capture keeps pace with real time
ok: capture restarts after stop
ok: the second subscription also receives packets
```

`peak 0.0884` 是在测试同时播放 1 kHz 正弦（`ffmpeg -f lavfi -i sine` → `-f pulse default`）
时测得；静音时同一用例的 peak 为 0.0000、字节数不变，说明拿到的是扬声器回环而不是麦克风。

核心启动摘要（`--print-ready` 的同一份 stdout）：

```
molink: audio pulse loopback 48000 Hz, 2 ch, quality balanced
  audio:   pulse (48000 Hz, 2 ch, quality balanced)
```

行首的 `pulse` 是实际打开的采集后端（`audio_source::backend()`），后面的格式是
回环设备的格式；`audio_quality=balanced` 的下混（24 kHz 单声道）由 `audio_hub`
在分发时完成，所以日志里的采样率与观看端收到的采样率不是同一个值。
ready 行同时给出 `"audio":"pulse","audio_note":"48000 Hz, 2 ch, quality balanced"`，
壳层不必再猜音频是否可用。

统计面板从 `/api/stats` 的 `audio` 对象读聚合状态：`available`、`backend`、
`quality`、下混后的 `sample_rate`/`channels`、`listeners`、本窗口的
`sent_packets`/`muted_packets` 与 `kbps`。它调用 `peek_stats()`，与诊断日志的
`take_stats()` 各用各的窗口：两秒一次的面板轮询不会把日志那一行取成空的。
无音频的机器照样返回对象，只是 `available=false` 并带 `note`（与 `/healthz` 的
`services.audio_note` 同一句：关闭原因，或运行时的设备格式）。面板据此隐藏采样率与
码率两行，改为一行「音频：未启用」，悬停提示就是这句 note；老宿主没有 `note` 时
只显示未启用，不编造原因，也不显示一个容易误读的 0。音频可用时，音频那一行的悬停提示
给出实际采集后端名（`backend`，例如 `pulse`），这样换了后端或回退到另一个源时，
面板与启动摘要说的仍是同一个名字；老宿主不给 `backend` 时就不显示提示。

观看端的会话 `welcome` 在 `audio=false` 时同样带 `audio_note`，内容与 `/healthz` 的
`services.audio_note` 是同一句。工具栏据此显示一个禁用的静音图标，悬停提示写明本机
为什么没有声音，而不是把音频按钮静默隐藏；`audio=true` 的会话不会带这个字段。
`audio=true` 时 `welcome` 另带 `audio_backend`（与 `/healthz` 的 `services.audio`、
`/api/stats` 的 `audio.backend` 同一名字，例如 `pulse`），和 `input_backend`、
`clipboard_backend` 对齐；老宿主没有这个字段，观看端按缺失处理。

首页本机卡片的「音频回环」芯片也一样：`/api/device` 在 `capabilities.audio` 旁边带
一个 `audio` 对象（`available`、`backend`、`note`，与 `/api/state`、`/api/info` 同形），
可用时悬停提示 `回环音频后端：pulse` 这类后端名，不可用时提示 `note` 里的原因；
老宿主不给这个对象时芯片只有标签，不显示空提示。

说明 `make_audio_source()` 在 Linux 上真的返回了一个可用源（此前这里只会得到
`audio capture is not implemented on this platform`，`audio_hub` 根本不会被建出来）。

无声音服务的机器（CI 的 Linux runner）走另一条断言：`make_audio_source()`
返回 `nullptr` 且错误串非空，测试以 `skip:` 结束而不是失败；同一路径下启动会写
`molink: audio off (<原因>)`，ready 行为 `"audio":"none"` 加 `audio_note`，不再是
一行静默的空缺。

功能套件把这条路走完：`tools/functional_suite.py` 在会话 socket 上声明 `audio`、
发 `audio action=start`，同时在宿主默认输出播放一段 440 Hz 正弦，然后数回来的
二进制包（`MOLK` 头、type `0x13`），要求整帧对齐 welcome 公布的格式：

```
ok: audio start echoes the welcome format (24000/1/16 vs {'bits': 16, 'channels': 1, 'rate': 24000, 'sample_rate': 24000})
ok: audio channel carried loopback packets (20 packets, 19200 bytes)
ok: every audio packet is whole 1-channel 16-bit frames ([960, 960, 960])
ok: /api/stats counts the audio this session carried (20 pkts / 19840 B vs 20 / 19200 received)
note: audio stream 20 packets / 19200 bytes, 24000 Hz 1 ch
```

960 字节 = 480 帧 × 16 bit 单声道，正好 20 ms；20 个包覆盖 400 ms，说明静音门
之后回环 PCM 真的一直在往观看端送。19840 = 20 ×（960 载荷 + 32 字节包头），
宿主在同一个会话上数出来的包数与字节数必须不小于观看端收到的数。

`/api/stats` 的每个会话行因此带 `audio_packets` / `audio_bytes`（字节含 32 字节
包头），统计面板对声明了音频的会话显示「音频 N 包 · K KiB」。两个计数器只在
订阅真正送出包时增长，所以「协商了音频但一直没声音」在面板上直接可见，不必
抓包区分。

同一行还带 `audio_kbps`：宿主把送给该会话的音频字节折进一个两秒窗口，关窗时
发布比特率，与视频的 `stream_kbps` 用同一套折叠与过期规则（`stats/stream_rate`）。
静音门会把安静时的包压掉，因此累计字节数无法回答「现在是不是在出声」——
`audio_kbps=0` 表示通道开着但此刻静音，字段缺失表示还没关过窗（或旧版本 core）。
面板据此把这一行显示成「音频 N 包 · K KiB · 128 kbps」或「… · 当前静音」。

没有声卡或没有播放器的 runner 不失败，
只打一行 `note: audio loopback stream not exercised (...)`，通道门禁与格式断言
照常跑；Windows 侧的等价路径（WASAPI loopback）在同一套件里，播放器换成
`afplay`/`aplay` 也可以复用。

## 5. 已知限制

- 只做输出回环，不做麦克风采集；语音通话仍走各自平台的 `voice_engine`。
- 输出设备在会话中被删除时，最多 2 s 空档后重连到新的默认输出。
- 采样率固定请求 48 kHz，由服务端重采样；不跟随声卡原生率。

## 6. Opus 编码（0.12.330）

裸 PCM 在 balanced 档是 24 kHz 单声道，线上约 384 kbps；桌面回环这种信号用
Opus 64 kbps 以内就够，六倍以上的带宽差在弱网上就是能不能出声的区别。

实现要点：

- `audio/opus_encoder_posix.cpp` 用 `dlopen` 打开 `libopus.so.0`（macOS 上再退到
  `libopus.0.dylib`），四个入口自己声明，构建机不需要 `libopus-dev`，运行时没有
  库的宿主照旧发 PCM。Windows 侧 `opus_encoder_win32.cpp` 返回“不可用”，等库随
  安装包分发后再接。
- 编码器内部按 20 ms 攒帧（48k=960、24k=480、16k=320 样本/声道），采集后端给的
  缓冲可以是任意长度；静音门关闭时丢掉未攒满的半帧，重开时不会把静音前后的半帧
  拼接成一个包。resume 若落在没有攒满帧的那一拍，会挂起到下一个真正发出的包上。
- 协商是逐会话的：viewer 在 hello 里声明 `capabilities.audio.opus`，宿主才给
  它 `welcome.audio_format.codec=opus`；同一台宿主可以同时给老客户端发 PCM、给新
  客户端发 Opus，采集和静音门只有一份。
- 码率：立体声 64 kbps、单声道 32 kbps（`OPUS_SET_SIGNAL=MUSIC`，复杂度 5）。

验收（本机 PipeWire，播放 440 Hz 正弦）：

```
$ python3 tools/audio_opus_probe.py --core build/molink-core
welcome codec=opus bitrate=32000 rate=24000 channels=1
opus: 193 packets, 14535 bytes (29.1 kbps), 92640 decoded samples @24 kHz, peak rms 5868
pcm : 171 packets, 164160 bytes (328.3 kbps)
PASS: opus 29 kbps vs pcm 328 kbps
```

同一次会话里 `welcome.codec` 与包大小都能对上：Opus 包 60–90 字节，PCM 包 960
字节。单测 `ctest -R opus` 用 libopus 解码我们编出来的包，1 kHz 正弦的 RMS 误差
在 1% 以内；`frontend/src/lib/audio-player.test.mjs` 固定「有 `AudioDecoder` 才
选 Opus 播放器」这条规则。浏览器侧用无头 Chrome 的 WebCodecs 解同一批包，
`configSupported=true`、12 包 → 11520 帧（= 12 × 20 ms × 24 kHz）。

页面播放出声到输出设备由 §7 的 `tools/audio_page_probe.py` 验证；实体扬声器的听感
（设备是否真有声音）仍只能人耳确认。

## 7. 页面播放出声（浏览器端到端）

此前「扬声器实际出声」只能手听：宿主回环到线上 Opus 由 `tools/audio_opus_probe.py`
解码验证，页面 WebCodecs 只验证过把 Opus 解出 11520 帧。`tools/audio_page_probe.py`
用 Chrome 的真实输出路径补上最后一段：

- 新建一个 PipeWire null sink（`pw-cli create-node adapter ... support.null-audio-sink`），
  只把 Chrome 的 `PULSE_SINK` 指过去，宿主默认 sink 不动——宿主回环仍采集默认输出上的
  440 Hz 测试音；
- 宿主带 `--no-capture`（合成帧，不需要 X 显示）与真实 `frontend/dist` 启动；页面用长效
  验证码连接后按默认的「连接后自动播放声音」自己发 `audio action=start`，Chrome 带
  `--autoplay-policy=no-user-gesture-required`，等同于用户点过连接后的自动播放；
- 等 `/api/stats` 里该页面会话的 `audio_packets` 大于 0，同时用 `pw-record` 录 null sink
  的 monitor，分析末尾 1.5 s：必须非静音且主频是 440 Hz（证明出来的是宿主的回环，不是
  噪声或本地振荡器）。

本机实测（Ubuntu 26.10，PipeWire 1.6.8，core 0.12.471）：

```
$ python3 tools/audio_page_probe.py --core backend/build/molink-core --web-root frontend/dist
null sink: molink_probe_audio_3214657 (id 118)
host audio backend: pulse
page: submitted connect (connecting:连接)
page: connected to the host
page session audio: packets=33 bytes=3557 kbps=None
ok: the host sent audio packets to the page session
browser output: 36000 frames @ 24000 Hz, peak 6708, rms 4603.6, tone 440.0 Hz
ok: the browser wrote non-silent audio to the output sink
ok: the browser output carries the 440 Hz host tone
AUDIO PAGE PROBE: PASS
```

主频按过零点线性插值计算（判定 ±15 Hz，覆盖 PipeWire 在 24 kHz 页面采样率与输出设备
之间的重采样误差；另一轮读数是 444.1 Hz）。探针要 PipeWire 工具（`pw-cli` / `pw-dump` /
`pw-record` / `pw-play`）与 Chrome，不进 CI runner（无声音服务）；`--self-test` 只测录制
分析（5 项）。这条证明的是页面把解码后的回环声音送到了输出设备；实体扬声器有没有插线、
音量是否被人为调到 0 仍是手测，不再由「无头浏览器没有音频输出设备」来回绝。

### 局域网明文 HTTP 的 PCM 路径（`--lan`）

上面的默认跑法访问 `http://127.0.0.1`，是安全上下文，页面有 WebCodecs `AudioDecoder`，
走 Opus。局域网里浏览器访问 `http://192.168.x.x:<端口>` 时 `isSecureContext=false`、
`AudioDecoder` 不存在，hello 不再声明 `audio.opus`，宿主改发 24 kHz 单声道 16-bit PCM
（每包 960 字节载荷），页面用 Web Audio 的 `PcmPlayer` 播放——这是局域网直连用户实际
走的路。`tools/audio_page_probe.py --lan` 让宿主监听 `0.0.0.0`、用 `/api/device` 公布的
局域网 IPv4 明文 HTTP 打开页面（先过验证码闸门），其余录制与主频判定不变。两种路径都按
`audio_bytes / audio_packets` 钉住协商结果（Opus 约 108 B/包，PCM 约 992 B/包），不再
只靠「页面有声音」判断。

本机实测（Ubuntu 26.10，PipeWire 1.6.8，core 0.12.472）：

```
$ python3 tools/audio_page_probe.py --core backend/build/molink-core --web-root frontend/dist --lan
page origin: http://192.168.2.112:56987/ (LAN HTTP, non-secure context)
page: passed the LAN access gate
page: submitted connect (connecting:连接)
page: connected to the host
page context: secure=False AudioDecoder=undefined AudioContext=function
ok: the page runs in a non-secure context on LAN HTTP
ok: WebCodecs AudioDecoder is unavailable, so the page falls back to PCM
page session audio: packets=153 bytes=151776 kbps=400
ok: the host sent audio packets to the page session
ok: the host sends PCM packets to the LAN page (avg 992 B/packet)
browser output: 36000 frames @ 24000 Hz, peak 6550, rms 4631.5, tone 440.0 Hz
ok: the browser wrote non-silent audio to the output sink
ok: the browser output carries the 440 Hz host tone
AUDIO PAGE PROBE: PASS
```

默认（127.0.0.1，Opus）同一条探针也复核协商与上下文：
`page context: secure=True AudioDecoder=function AudioContext=function`、
`ok: the host sends Opus packets to the loopback page (avg 107 B/packet)`，
录制 `packets=19 bytes=2030`、`peak 6722, rms 4603.2, tone 440.0 Hz`；`--self-test` 仍为 5 项。

## 8. QUIC 直连会话的音频（原生壳路径）

前面几节的音频都在 WebSocket 会话上验证；原生壳连的是直连 QUIC 监听端口，同一个流上
同时走视频、文件、终端和音频，之前只有数据报/数据通道封装的进程内单测，没有真实宿主
在 QUIC 上传过音频。`tools/audio_quic_probe.py` 补上这段端到端：

- 起一个带 TLS 的宿主（没有 OpenSSL 的构建没有 QUIC，和 `tools/quic_probe.py` 一样以
  退出码 77 / SKIP 收场），合成帧、真实回环、独立配置目录，往默认输出播 440 Hz 测试音；
- 在 QUIC 会话监听上发 `intent=desktop` 的 hello，`channels` 带 `audio`、声明
  `audio.opus=true`，收 `welcome` 后发 `{"type":"audio","action":"start"}`；
- 从流上收 `0x13` 包 `--seconds` 秒，用宿主同一份 libopus 解码，要求非静音；宿主控制台
  必须打出 `session transport=quic`，会话还开着时读 `/api/stats`，统计到的包数和字节数
  不能少于查看端实际收到的（面板上「协商了通道却没有声音」才会被发现）。

本机实测（Ubuntu 26.10，PipeWire 1.6.8，0.12.473 本机重编的带 TLS 构建）：

```
$ python3 tools/audio_quic_probe.py --core build-quic/molink-core --seconds 4
probe: waiting for the host to advertise QUIC
ok: /api/transports advertises quic on 127.0.0.1:36411
host audio backend: pulse
welcome audio=True codec=opus bitrate=32000 rate=24000 channels=1
audio started: codec=opus rate=24000 channels=1
quic audio: 198 packets, 21220 bytes (avg 107 B/packet), 95040 decoded samples @24 kHz, peak rms 5867
/api/stats audio: packets=198 bytes=21220 kbps=43
AUDIO QUIC PROBE: PASS
```

`--json` 同时留下 `transport: ["session transport=quic path=direct protocol=quic"]`、
`wire_bytes=21220`（只算 32 字节包头加载荷）与 `stats_bytes=21220` 两个数相等。探针结尾
从宿主日志读出载体并打印 `  transport quic`，`--json` 里多一个 `transport_carrier`；
日志没有任何 `session transport=` 行、或写的是别的载体（WebSocket 回落
`websocket`、中继 `quic-relay`）都判 FAIL，不再只看包数与统计。`--self-test`（16 项，
覆盖载体解析、拒绝规则、PCM rms 与测试音 wav）不需要宿主与 `aioquic`，跑在
`Functional` 的 `drag` 作业里。探针要
PipeWire 工具、libopus 和 `aioquic`（缺后者时与 `quic_probe.py` 一样引导私有虚拟环境），
不进 CI runner。

## 9. 订阅生命周期与混合编码（0.12.476）

以上探针都只量一个查看端在订阅期间的收包；`audio_hub` 声明的「Opus 与 PCM 同时订阅
共用一次采集」「最后一个订阅退掉就停采集」此前只有进程内单测，没有真实宿主上的端到端
验证。`tools/audio_lifecycle_probe.py` 在同一台播着 440 Hz 测试音的宿主上依次断言：

- 查看端 A 声明 `audio.opus=true` 订阅，拿到 Opus 包（约 75 B/包）且能解出非静音；
  `/api/stats.audio.listeners` 为 1；
- 查看端 B 不声明 Opus 加入，A 仍收 Opus（75 B/包）、B 收 PCM（960 B/包 = 24 kHz
  单声道 20 ms），listeners 变 2；
- A `audio stop` 后 A 不再收包、B 继续收 PCM（各 1.5 s 窗口），listeners 回到 1；
- B 也停止后 listeners 回到 0（采集停止）；A 再 `audio start` 恢复收包；
- 两个会话都断开后 listeners 为 0，新会话 C 仍能在同一宿主上订阅并收包、断开后归零。

本机实测（Ubuntu 26.10，0.12.476 构建）：

```
$ python3 tools/audio_lifecycle_probe.py --core backend/build/molink-core
ok: viewer A (Opus) receives the stream (72 packets, avg 76 B/packet)
ok: stats reports one audio listener
ok: both viewers share one capture (A 74 Opus @75 B, B 74 PCM @960 B)
ok: stats reports two audio listeners
ok: audio stop on A left B running (74 PCM packets)
ok: stats listener count dropped to one after A stopped
ok: closing the last subscription stops the audio capture
ok: audio start on A resumed the stream (75 packets)
ok: closed sessions release their audio subscriptions
ok: a new viewer can subscribe after everyone left (74 packets)
AUDIO LIFECYCLE PROBE: PASS
```

探针要 PipeWire 工具（`pw-play` 等）与 libopus，不进 CI runner；宿主没有回环后端时以
退出码 2 结束，与其他音频探针一致。

## 10. 静音门：停发、静音与恢复标记（0.12.477）

`audio_hub` 的静音门（连续 5 个 20 ms 包低于 -60 dBFS 后停发，重新出声的首包带
`kPacketFlagAudioResume` 并在前面发 `{"type":"audio","action":"resume"}` 标记）此前
只有进程内单测 `backend/tests/audio_test.cpp`，真实宿主上的线上行为没有量过：
`/api/stats.audio` 的 `muted_packets`、静音期间查看端确实收不到包、恢复首包的标记
与顺序。`tools/audio_gate_probe.py` 起一个真实宿主、往默认输出播 440 Hz 测试音、
开一个 Opus 查看端，在同一宿主上走两轮「出声 → 停音 → 重新出声」：

- 出声基线：1.5 s 收到约 75 个 Opus 包（~76 B/包），解码 rms ~5860，**没有**任何包带
  恢复标记（门开着时不应误标）；
- 停音：终止播放器后 0.5 s 内不再有新包，门关闭耗时约 110 ms；其后 1.5 s 静音窗口里
  查看端收 0 包，同一窗口的 `/api/stats.audio` 是 `sent_packets=0`、
  `muted_packets=75`（门仍在按 20 ms 计数被压掉的包）、`kbps=0`、`listeners=1`
  （订阅还开着，只是没有声音）；
- 重新出声：重播测试音后 ~40 ms 收到带 `0x10` 标记的包；恢复段里**只有**这一包带标记，
  且它之前到达一条 `audio action=resume` 标记（`codec=opus 24000/1`，与 welcome 的
  `audio_format` 一致）；段内约 61 个 Opus 包（~80 B/包），rms ~5865 非静音，
  `/api/stats.audio` 的 `sent_packets` 与 `listeners` 跟着走；
- 第二轮在同一个查看端上重复停音与恢复，门必须再次关闭（约 106 ms）并再次带标记恢复，
  证明状态机不是只关一次。

本机实测（Ubuntu 26.10，PipeWire 1.6.8，0.12.476 构建上开发、提交版本 0.12.477）：

```
$ python3 tools/audio_gate_probe.py --core backend/build/molink-core
ok: audible baseline: 72 Opus packets @76 B, rms 5861, no resume flag
ok: cycle 1: the gate closed 118 ms after the tone stopped (no packet for 500 ms)
ok: cycle 1: silent window sent 0 packets to the viewer; stats sent_packets=0 muted_packets=75 kbps=0 listeners=1
ok: cycle 1: the resumed stream arrived 38 ms after the tone restarted (flags=0x10)
ok: cycle 1: one resume marker (codec=opus 24000/1) preceded the only flagged packet; 61 Opus packets @80 B, rms 5866
ok: cycle 1: /api/stats.audio follows the resumed stream (sent_packets=61, listeners=1, kbps=31)
ok: cycle 2: the gate closed 106 ms after the tone stopped (no packet for 500 ms)
ok: cycle 2: silent window sent 0 packets to the viewer; stats sent_packets=0 muted_packets=74 kbps=0 listeners=1
ok: cycle 2: the resumed stream arrived 44 ms after the tone restarted (flags=0x10)
ok: cycle 2: one resume marker (codec=opus 24000/1) preceded the only flagged packet; 62 Opus packets @80 B, rms 5869
ok: cycle 2: /api/stats.audio follows the resumed stream (sent_packets=62, listeners=1, kbps=32)
AUDIO GATE PROBE: PASS
```

连跑两次都是 PASS（第二轮 73 包 / 75 B、关门 105 与 115 ms、恢复 35 与 36 ms）。探针要
PipeWire 播放器与 libopus，不进 CI runner；宿主没有回环后端时以退出码 2 结束。
`--json` 记下每轮的 `close_ms`、静音窗口包数与 `stats` 四个字段。

## 11. 运行中切换音频质量（0.12.478）

`audio_hub::set_quality()` 决定的是在线路上的采样率与声道：设置页改 `audio_quality`
会立即经 `POST /api/settings` 调到这里，不重启会话。此前这条路径只有
`backend/tests/audio_test.cpp` 在假源上的进程内断言（`set_quality("low")` 后首包带
resume、格式 16000/1），真实宿主上的 HTTP 路由与查看端收到的标记、编码器重建都没量过。
`tools/audio_quality_probe.py` 起一个真实宿主、播 440 Hz 测试音、开一个 Opus 查看端，
通过设置接口在同一会话上依次切 `balanced → low → high → balanced`：

- 基线 `balanced`：72 个 Opus 包（~76 B/包）、解码 24 kHz 单声道 rms ~5861，没有
  resume 标记；`/api/stats.audio` 报 `quality=balanced sample_rate=24000 channels=1`；
- 每次切换后 5–31 ms 内收到带 `0x10` 标记的包，它前面**恰好一条**
  `{"type":"audio","action":"resume"}` 标记，`codec=opus` 且 `rate/channels` 是新格式
  （`low` 16000/1、`high` 48000/2、回到 `balanced` 24000/1）；查看端按标记重建 Opus
  解码器后能解出非静音（rms 5842–5875），段内只有第一个包带标记；
- 包大小随质量档变化：`low` ~64 B/包（16 kHz 单声道 32 kbps）、`high` ~130 B/包
  （48 kHz 立体声 64 kbps）、`balanced` ~76 B/包，都不是 PCM；
- `/api/stats.audio` 的 `quality`/`sample_rate`/`channels` 与 `/api/settings` 的
  `audio_quality` 跟着切换，`listeners=1`、`kbps` 26 → 52 → 30 与包大小一致。

本机实测（Ubuntu 26.10，PipeWire 1.6.8，0.12.478 构建）：

```
$ python3 tools/audio_quality_probe.py --core backend/build/molink-core
ok: audible baseline: 72 Opus packets @76 B, rms 5861, no resume flag
ok: low: switched live; the resume flag arrived 5 ms after the request (flags=0x10)
ok: low: one resume marker (codec=opus 16000/1) preceded the only flagged packet; 61 Opus packets @64 B, rms 5838
ok: low: /api/stats.audio and /api/settings follow the switch (quality=low, 16000 Hz, 1 ch, kbps=26, listeners=1)
ok: high: switched live; the resume flag arrived 7 ms after the request (flags=0x10)
ok: high: one resume marker (codec=opus 48000/2) preceded the only flagged packet; 62 Opus packets @130 B, rms 5842
ok: high: /api/stats.audio and /api/settings follow the switch (quality=high, 48000 Hz, 2 ch, kbps=53, listeners=1)
ok: balanced: switched live; the resume flag arrived 21 ms after the request (flags=0x10)
ok: balanced: one resume marker (codec=opus 24000/1) preceded the only flagged packet; 61 Opus packets @76 B, rms 5870
ok: balanced: /api/stats.audio and /api/settings follow the switch (quality=balanced, 24000 Hz, 1 ch, kbps=30, listeners=1)
AUDIO QUALITY PROBE: PASS
```

连跑三次都是 PASS（RESUME 延迟 5–25 ms、每档 61–62 包、`low` 64 B 与 `high` 130 B
包大小稳定）。探针要 PipeWire 播放器与 libopus，不进 CI runner；宿主没有回环后端时以
退出码 2 结束。`--json` 记下基线与每档的延迟、标记、包数、平均包长、解码帧数/rms 和
`stats` 字段。

## 12. 音频质量跨重启保持（0.12.479）

设置页选的 `audio_quality` 要写到设置文件并在下次启动时直接生效，否则用户关掉宿主
再打开就悄悄回到默认 `balanced`。此前只有 `settings_test.cpp` 的键值往返与
`set_quality` 的进程内断言，没有在真实宿主上跨进程验证过。
`tools/audio_quality_restart_probe.py` 用同一份临时配置目录连续起三次宿主：

- 首启 `balanced`：ready 行 `48000 Hz, 2 ch, quality balanced`，设置文件只有一条
  `audio_quality=balanced`，新会话以 `24000/1` 被欢迎（72 包 @75 B，rms 5869）；
- 经 `POST /api/settings?audio_quality=low` 切到 `low` 后停宿主，第二次启动保留
  同一设置文件不重写：ready 行报 `quality low`，`/api/settings` 为 `low`，**未再调用
  切换接口**的新会话 welcome 就是 `16000/1`，74 包 @65 B、解码非静音（rms 5839），
  `/api/stats.audio` 为 `low 16000 Hz 1 ch`；
- `POST audio_quality=ultra` 被拒（400 `invalid_audio_quality`），设置文件保持
  `audio_quality=low` 不变；
- 切到 `high` 再重启：ready 行 `quality high`，新会话 welcome `48000/2`，74 包
  @133 B，解码 rms 5906，`/api/stats.audio` 为 `high 48000 Hz 2 ch`；
- 最后切回 `balanced`，设置文件回到 `audio_quality=balanced`。

本机实测（Ubuntu 26.10，PipeWire 1.6.8，0.12.479 构建）：

```
$ python3 tools/audio_quality_restart_probe.py --core backend/build/molink-core
ok: first boot ready line reports the default: 48000 Hz, 2 ch, quality balanced
ok: settings file seeds audio_quality=balanced once
ok: run 1 default: fresh session is welcomed at 24000/1 (balanced) before any switch
ok: run 1 default: 72 Opus packets @75 B
ok: run 1 default: decoded non-silent (rms 5869, 34560 frames)
ok: run 1 default: /api/stats.audio agrees (balanced, 24000 Hz, 1 ch, listeners=1)
ok: POST low replies low and writes audio_quality=low once
ok: restart ready line reports the persisted profile: 48000 Hz, 2 ch, quality low
ok: restart keeps /api/settings and the file at low
ok: run 2 persisted low: fresh session is welcomed at 16000/1 (low) before any switch
ok: run 2 persisted low: 74 Opus packets @65 B
ok: run 2 persisted low: decoded non-silent (rms 5839, 23680 frames)
ok: run 2 persisted low: /api/stats.audio agrees (low, 16000 Hz, 1 ch, listeners=1)
ok: invalid profile ultra is rejected with 400 and does not touch the settings file
ok: POST high replies high and writes audio_quality=high once
ok: second restart ready line reports the persisted profile: 48000 Hz, 2 ch, quality high
ok: second restart keeps /api/settings and the file at high
ok: run 3 persisted high: fresh session is welcomed at 48000/2 (high) before any switch
ok: run 3 persisted high: 73 Opus packets @133 B
ok: run 3 persisted high: decoded non-silent (rms 5906, 70080 frames)
ok: run 3 persisted high: /api/stats.audio agrees (high, 48000 Hz, 2 ch, listeners=1)
ok: POST balanced restores the default in the settings file
AUDIO QUALITY RESTART PROBE: PASS
```

连跑三次都是 PASS（每档 71–74 包，@75–76 / @65 / @133 B，rms 5839–5906）。探针要 PipeWire 播放器与 libopus，不进 CI runner；宿主没有回环
后端时以退出码 2 结束。`--json` 记下每段欢迎格式/包数/包长/rms、两次重启的 ready 行与
`/api/settings`、非法档位的 HTTP 状态以及最终设置文件行。

## 13. 设置页的主机音频质量选择（0.12.480）

`POST /api/settings?audio_quality=...` 与重启保持此前已能工作，但设置页没有这个控件：
`audio_quality` 只存在于 `postSettings` 的调用参数里，用户改档位只能手写 HTTP 请求。
现在「偏好设置 → 安全」里有一项「主机音频质量」下拉框（高 48 kHz 立体声 / 均衡 24 kHz
单声道，默认 / 低 16 kHz 单声道），选项与当前值来自 `lib/audio-quality.ts`；选择后走
同一份 `POST /api/settings?audio_quality=...`，立即对在线会话生效并写进设置文件，改档
不需要重启。宿主返回的 `audio_quality` 缺失或不是三档之一时，下拉框显示默认 `balanced`，
不会把未知值显示出来。

`tools/audio_quality_ui_probe.py` 用真实宿主 + 真实无头 Chrome 页面验收：打开本地页面、
进入「偏好设置 → 安全」，确认下拉框初始为 `balanced`，依次选 `low`、`high`，每步等
`/api/settings` 与设置文件里的唯一一行 `audio_quality=<档位>` 一致且下拉框停在该值；
刷新页面后重新进入设置，下拉框仍显示保存的 `high`（说明它读回的是宿主设置，不是页面
内的临时状态）；最后选回 `balanced`，设置文件回到默认。本机实测（0.12.480 构建）：

```
$ python3 tools/audio_quality_ui_probe.py --core backend/build/molink-core --web-root frontend/dist
ok: the settings page shows the host audio quality select (default balanced)
ok: low: /api/settings and the settings file both carry audio_quality=low
ok: high: /api/settings and the settings file both carry audio_quality=high
ok: after a page reload the select still shows the saved high
ok: restore balanced: /api/settings and the settings file both carry audio_quality=balanced
ok: the settings page leaves the host back on balanced
AUDIO QUALITY UI PROBE: PASS
```

该探针只需要无头 Chrome 与核心，不需要声卡或 libopus，已加入 `Functional` 的 `drag`
作业（与页面观看、下载等无头浏览器验收同一步）作为每个 PR 的门禁。

## 14. 运行中切换音频质量时页面保持出声（0.12.481）

`tools/audio_quality_probe.py` 用裸 WebSocket 查看端量线路格式，`tools/audio_page_probe.py`
量真实页面播放回环，但两者之间还差一步：设置页改档位时，页面自己的 `audio-resume` 处理
（`frontend/src/lib/session-connection.ts` 里停掉旧 `OpusPlayer`、按新 `rate/channels/codec`
重建）从未在真实浏览器里验证过。重建错了的表现正是「设置页显示 `low`、浏览器却不出声」，
只查 HTTP 或只查线路都看不到。`tools/audio_quality_page_probe.py` 用真实宿主、440 Hz 测试音、
无头 Chrome 与私有 PipeWire null sink 把这条链路串起来：连接一次后经
`POST /api/settings?audio_quality=...` 依次走 `balanced → low → high → balanced`，每档录
2 s 浏览器输出（按 125 ms 分块取中位数，避开 null sink 偶发的短时毛刺）：

- 每档窗口都非静音且主频 440 Hz（±15 Hz），说明页面解码器按新格式重建后仍在出声；
- `/api/settings` 与 `/api/stats.audio` 的 `quality`/`sample_rate`/`channels` 跟着档位
  （`low` 16000/1、`balanced` 24000/1、`high` 48000/2），`listeners=1`；
- 线路平均包长（含 32 B 包头）低/均衡约 106–107 B、高约 177 B，仍是 Opus 而不是 PCM
  （PCM 同等节奏为 992 / 1922 B）；
- 页面里的 JS 标记和宿主唯一的会话在四档之间保持不变，证明是同一连接现场切换而不是
  重连或刷新页面。

本机实测（Ubuntu 26.10，PipeWire 1.6.8，0.12.480 构建上开发、提交版本 0.12.481）：

```
$ python3 tools/audio_quality_page_probe.py --core backend/build/molink-core --web-root frontend/dist
quality=balanced: browser 47589 frames @ 24000 Hz, peak 6709, rms 4604.7 (median over 15 blocks), tone 440.0 Hz; wire 107 B/packet over 100 packets
ok: balanced: the page played non-silent audio to the sink
ok: balanced: the page output still carries the 440 Hz host tone
ok: balanced: /api/settings reports audio_quality=balanced
ok: balanced: /api/stats.audio follows (balanced, 24000 Hz, 1 ch)
ok: balanced: the page is still subscribed (listeners=1)
ok: balanced: wire payload stays Opus at this profile (107 B/packet in 90-140)
ok: balanced: the same page object stayed connected
ok: balanced: the host kept exactly one page session
quality=low: browser 47589 frames @ 24000 Hz, peak 6676, rms 4586.3 (median over 15 blocks), tone 440.0 Hz; wire 106 B/packet over 101 packets
...
quality=high: browser 47589 frames @ 24000 Hz, peak 6619, rms 4607.9 (median over 15 blocks), tone 440.0 Hz; wire 177 B/packet over 100 packets
...
quality=balanced: browser 47589 frames @ 24000 Hz, peak 7165, rms 4600.9 (median over 15 blocks), tone 440.0 Hz; wire 107 B/packet over 100 packets
...
AUDIO QUALITY PAGE PROBE: PASS
```

连跑三次都是 PASS（四档均 440.0 Hz、rms 4586–4605、低/均衡 106–107 B、高 177–178 B）。
探针需要 PipeWire 工具、Chrome、`websockets` 与 libopus，不进 CI runner；`--self-test`
的 6 项只验证分块中位数分析（含一个放大一倍的毛刺块不改变主频）。

## 15. 统计面板显示音频质量（0.12.482）

设置页可以改档位后，主页「运行统计」卡片的音频区仍只有采样率/声道、码率与听众数，
`/api/stats.audio.quality` 没有出口，改完档位在面板上看不出当前是哪个档位。现在卡片在
音频区加一行「音频质量」（高 / 均衡 / 低），值经 `statsAudioQuality`
（`frontend/src/lib/audio-stats.ts`）从 `/api/stats.audio.quality` 读；旧核不带 `quality`
或值不在三档之内时整行隐藏，不把缺失当成默认的 `balanced`。两语言的文案键、
三种档位与缺失/未知值的处理由 `audio-stats.test.mjs` 覆盖。

`tools/audio_quality_ui_probe.py` 在设置页流程每一步（`low → high → 刷新 → balanced`）之后，
再从页面 DOM 读 `data-metric="音频质量"` 的值，断言与当前档位一致（宿主无音频时打印
note 跳过，CI 的无声音 runner 仍按原样跑设置页部分）。本机 0.12.482 实测：

```
$ python3 tools/audio_quality_ui_probe.py --core backend/build/molink-core --web-root frontend/dist
ok: the settings page shows the host audio quality select (default balanced)
ok: low: /api/settings and the settings file both carry audio_quality=low
ok: low: the stats card shows audio quality 低
ok: high: /api/settings and the settings file both carry audio_quality=high
ok: high: the stats card shows audio quality 高
ok: after a page reload the select still shows the saved high
ok: after reload: the stats card shows audio quality 高
ok: restore balanced: /api/settings and the settings file both carry audio_quality=balanced
ok: restore balanced: the stats card shows audio quality 均衡
ok: the settings page leaves the host back on balanced
AUDIO QUALITY UI PROBE: PASS
```

连跑两次结果一致。

## 16. 观看端工具栏显示主机音频质量（0.12.483）

设置页能改档位、统计面板能看档位之后，这两处都只在本机页面：观看端工具栏的扬声器
悬停只有音频后端，远程用户不知道当前听到的是哪一档，主机在会话中切换档位后界面也
不会变。现在：

- `welcome` 在音频可用时新增 `audio_quality`（`high`/`balanced`/`low`，与 `/api/settings`
  同源，旧宿主不带）；
- `{"type":"audio","action":"resume"}` 标记新增 `quality` 字段，与 `rate`/`channels`/`codec`
  同一行；在线切档时随第一条恢复标记送达；
- 前端 `welcomeAudioQuality`（`frontend/src/lib/audio-stats.ts`）校验三档，旧核缺字段或
  值未知时整项隐藏；`SessionView` 的扬声器 `title`/`aria-label` 写成
  「关闭远程声音 · 回环音频后端：pulse · 音频质量：均衡」，并在 `audio-resume` 事件上
  即时更新（同一连接，不重连）。两语言新增 `session.audioQualityHint`，`audio-stats.test.mjs`
  覆盖三档、缺失/未知值以及两语言占位符。

`tools/audio_quality_probe.py` 断言初始 welcome 的档位与每次切换的 `resume` 标记档位；
`tools/audio_quality_restart_probe.py` 断言重启后新会话 welcome 的档位；
`tools/audio_quality_page_probe.py` 收起工具栏后点开「快捷操作」读扬声器标题，每档断言
其中的档位文字。0.12.483 本机实测：

```
$ python3 tools/audio_quality_probe.py --core backend/build/molink-core
ok: the welcome names the audio quality profile (balanced)
ok: low: one resume marker (codec=opus 16000/1, quality=low) preceded the only flagged packet; ...
ok: high: one resume marker (codec=opus 48000/2, quality=high) preceded the only flagged packet; ...
ok: balanced: one resume marker (codec=opus 24000/1, quality=balanced) preceded the only flagged packet; ...
AUDIO QUALITY PROBE: PASS

$ python3 tools/audio_quality_restart_probe.py --core backend/build/molink-core
ok: run 1 default: welcome names the audio quality profile balanced
ok: run 2 persisted low: welcome names the audio quality profile low
ok: run 3 persisted high: welcome names the audio quality profile high
AUDIO QUALITY RESTART PROBE: PASS

$ python3 tools/audio_quality_page_probe.py --core backend/build/molink-core --web-root frontend/dist
ok: balanced: the speaker tooltip names the profile ('关闭远程声音 · 回环音频后端：pulse · 音频质量：均衡')
ok: low: the speaker tooltip names the profile ('关闭远程声音 · 回环音频后端：pulse · 音频质量：低')
ok: high: the speaker tooltip names the profile ('关闭远程声音 · 回环音频后端：pulse · 音频质量：高')
ok: balanced: the speaker tooltip names the profile ('关闭远程声音 · 回环音频后端：pulse · 音频质量：均衡')
AUDIO QUALITY PAGE PROBE: PASS
```

## 17. 混合查看端同时切换音频质量（0.12.484）

此前的 `tools/audio_quality_probe.py` 只连一个 Opus 查看端；不改协议的能力协商之外，还有不
解 Opus、走 PCM 的查看端（旧页面/旧客户端）可能与 Opus 查看端共用同一次回环采集。质量档位
是 hub 级设置，切换时两者都必须收到新格式，不能只保证 Opus 那一路。

探针现在同时连一个 Opus 查看端与一个声明 `audio.opus=false` 的 PCM 查看端，共用一次采集：

- 基线 `balanced`：PCM 查看端的 `welcome` 为 `codec=pcm`、`24000/1`、`audio_quality=balanced`；
  两个查看端各收到 ~73 个包（Opus ~75 B/包、PCM 960 B/包 = 20 ms 单声道 16 位），PCM 解码
  出 440 Hz 测试音（零交叉估算 437 Hz，容差 400–480 Hz）、rms 5768；`/api/stats.audio` 的
  `listeners` 为 2，两个查看端共享一次采集。
- `balanced → low → high → balanced` 每一档：两个查看端都恰好收到一个带 `0x10` 恢复标记的
  首包，前面各有一条 `audio action=resume` 标记（Opus 查看端 `codec=opus`，PCM 查看端
  `codec=pcm`），标记里的 `rate`/`channels`/`quality` 与新档位一致；PCM 包长随档位变为
  640 B（16 kHz 单声道）/ 3840 B（48 kHz 立体声）/ 960 B（24 kHz 单声道），按标记重建后的
  采样率解码仍是 440 Hz、rms ~5785–5791；`/api/stats.audio` 与 `/api/settings` 跟随切换，
  `listeners` 保持 2。两次连跑输出一致。0.12.484 本机实测：

```
$ python3 tools/audio_quality_probe.py --core backend/build/molink-core
ok: the welcome names the audio quality profile (balanced)
ok: the PCM viewer is welcomed with codec=pcm 24000/1 and quality=balanced
ok: audible baseline: 73 Opus packets @75 B, rms 5869, no resume flag
ok: PCM baseline: 73 packets @960 B, rms 5768, tone 437 Hz, no resume flag
ok: stats reports both listeners sharing one capture (2)
ok: low: switched live; the resume flag arrived 12 ms after the request (flags=0x10)
ok: low: the PCM viewer on the same capture also switched (one resume marker codec=pcm 16000/1, quality=low; 61 packets @640 B, rms 5786, tone 440 Hz)
ok: low: one resume marker (codec=opus 16000/1, quality=low) preceded the only flagged packet; 61 Opus packets @64 B, rms 5840
ok: low: /api/stats.audio and /api/settings follow the switch (quality=low, 16000 Hz, 1 ch, kbps=280, listeners=2)
ok: high: switched live; the resume flag arrived 12 ms after the request (flags=0x10)
ok: high: the PCM viewer on the same capture also switched (one resume marker codec=pcm 48000/2, quality=high; 61 packets @3840 B, rms 5791, tone 440 Hz)
ok: high: one resume marker (codec=opus 48000/2, quality=high) preceded the only flagged packet; 61 Opus packets @130 B, rms 5848
ok: high: /api/stats.audio and /api/settings follow the switch (quality=high, 48000 Hz, 2 ch, kbps=1604, listeners=2)
ok: balanced: switched live; the resume flag arrived 19 ms after the request (flags=0x10)
ok: balanced: the PCM viewer on the same capture also switched (one resume marker codec=pcm 24000/1, quality=balanced; 61 packets @960 B, rms 5789, tone 440 Hz)
ok: balanced: one resume marker (codec=opus 24000/1, quality=balanced) preceded the only flagged packet; 62 Opus packets @77 B, rms 5865
ok: balanced: /api/stats.audio and /api/settings follow the switch (quality=balanced, 24000 Hz, 1 ch, kbps=413, listeners=2)
AUDIO QUALITY PROBE: PASS
```

## 18. QUIC 直连会话上运行中切换音频质量（0.12.485）

`docs/linux-audio.md` §11–§17 的质量档位切换都在 WebSocket 会话上验证；原生壳走的
QUIC 直连路径只有基线 Opus 流（§8）测过。档位切换对 QUIC 会话是否同样生效——新格式的
`audio action=resume` 标记、带 `0x10` 恢复标记的首包、按新采样率重建的解码器与
`/api/stats.audio`——此前没有端到端覆盖。

`tools/audio_quality_quic_probe.py` 在带 TLS 的构建（`build-quic/molink-core`）上起真实宿主，
以 `audio.opus=true` 连一个 QUIC 查看端，走 `balanced → low → high → balanced`：每档要求
唯一一条 `audio resume` 标记（`codec=opus`、新 `rate`/`channels`/`quality`）在唯一带 `0x10`
的包之前已被解析、解码器按标记重建后仍解出 440 Hz 测试音（rms > 50）、包长符合 Opus
（63 / 131 / 76 B）、`/api/stats.audio` 与 `/api/settings` 一致，宿主日志有
`session transport=quic`。`tools/quic_probe.py` 的 `MolkParser` 改为随包给出包头 flags，
`run_quic_session` 增加 `session_class=` 供探针读取 flags。

**探针首先暴露了一个真实缺陷**：`POST /api/settings` 在 `allow_remote_access=false` 时会把
所有非回环会话以 `LAN access disabled` 关掉；直连 QUIC 传输拿不到对端地址，
`stream_transport` 把 `peer_ip` 回落成协议名 `quic`，`is_loopback_peer("quic")` 为假，
于是任何设置保存（哪怕只改音频质量）都会踢掉同机原生壳的 QUIC 会话
（`/api/stats` 里该会话 `transport.reason=carrier-closed`，`audio_packets` 停在切换前的值）。
修复：`session_closed_on_lan_disable()`（`backend/src/settings_apply.h`）把「无法给出对端地址」
（`peer_ip` 为空或等于传输名）的会话排除在这次关闭之外——关掉远程访问时 QUIC 监听器由
`on_access_changed` 停止并重绑回环，本来就会断开其会话；回归用例在
`backend/tests/settings_test.cpp`。0.12.485 本机实测：

```
$ python3 tools/audio_quality_quic_probe.py --core build-quic/molink-core
ok: /api/transports advertises quic on 127.0.0.1:44905
host audio backend: pulse
ok: the welcome names the audio quality profile (balanced)
ok: audio started over QUIC as opus (rate=24000 channels=1)
ok: baseline: 75 QUIC audio packets @76 B, 36000 decoded samples, rms 5859, no resume flag
ok: stats reports the QUIC listener (1)
ok: low: switched live; the resume flag arrived 20 ms after the request (flags=0x10)
ok: low: one resume marker (codec=opus 16000/1, quality=low) preceded the only flagged packet on the QUIC stream; 61 Opus packets @63 B, 19520 decoded samples, rms 5842
ok: low: /api/stats.audio and /api/settings follow the switch (quality=low, 16000 Hz, 1 ch, kbps=25, listeners=1)
ok: high: switched live; the resume flag arrived 14 ms after the request (flags=0x10)
ok: high: one resume marker (codec=opus 48000/2, quality=high) preceded the only flagged packet on the QUIC stream; 60 Opus packets @131 B, 57600 decoded samples, rms 5845
ok: high: /api/stats.audio and /api/settings follow the switch (quality=high, 48000 Hz, 2 ch, kbps=52, listeners=1)
ok: balanced: switched live; the resume flag arrived 23 ms after the request (flags=0x10)
ok: balanced: one resume marker (codec=opus 24000/1, quality=balanced) preceded the only flagged packet on the QUIC stream; 61 Opus packets @76 B, 29280 decoded samples, rms 5861
ok: balanced: /api/stats.audio and /api/settings follow the switch (quality=balanced, 24000 Hz, 1 ch, kbps=31, listeners=1)
ok: the host console logs the session as transport=quic
AUDIO QUALITY QUIC PROBE: PASS
```

同一构建上 `tools/audio_quic_probe.py`（基线）与 `tools/audio_quality_probe.py`（WebSocket
混合查看端）仍为 PASS。

0.12.550 起该探针与 `tools/audio_quic_probe.py` 对齐了载体判定：结尾从宿主日志读第一条
`session transport=` 解析出载体，打印 `  transport quic`，`--json` 多出
`transport_carrier`；日志没有该行，或载体是 WebSocket 回落 / 中继（`websocket`、
`quic-relay`）都判 FAIL，不再只做原始字符串包含检查。新增 `--self-test`（17 项：载体解析与
拒绝规则、三档期望格式、档位阶梯回到 `balanced`、恢复标记 `0x10`、测试音 wav），以便在没有
宿主与 `aioquic` 的 CI 里也跑一遍，挂在 `Functional` 的 `drag` 作业。本机实测（探针改动后，
`build-quic/molink-core` 为 0.12.518 构建）：

```
$ python3 tools/audio_quality_quic_probe.py --core build-quic/molink-core
ok: balanced: /api/stats.audio and /api/settings follow the switch (quality=balanced, 24000 Hz, 1 ch, kbps=30, listeners=1)
  transport quic
ok: the host console logs the session as transport=quic
AUDIO QUALITY QUIC PROBE: PASS
```

`--json` 尾部为 `"transport_carrier": "quic"`。

## 19. 观看端扬声器按钮关闭与恢复订阅（0.12.487）

§7 验证了页面自动起播，§9 用裸 WebSocket 查看端验证了退订/重订，但会话工具栏上的
扬声器按钮（`frontend/src/components/SessionView.tsx` 的 `toggleAudio`）这条用户路径
一直没有端到端覆盖：按钮只翻转图标而宿主不退订，或者退订后再点一次页面不再出声，
两种缺陷在 HTTP 接口与线路上看起来都「正常」。这条路径发的是
`{"type":"audio","action":"stop"}` / `start`，页面侧的播放器也要跟着停掉与重建。

`tools/audio_toggle_page_probe.py` 起真实宿主（`--no-capture`）、往默认输出播 440 Hz
测试音、无头 Chrome 打开真实页面连上，录私有 PipeWire null sink 的 monitor，然后点两次
扬声器按钮：

- 点之前：monitor 上是 440 Hz 测试音，`/api/stats.audio.listeners=1`，按钮
  `aria-pressed=true`、tooltip 为「关闭远程声音 · 回环音频后端：pulse · 音频质量：均衡」；
- 第一次点击后：按钮 `aria-pressed=false`、tooltip 换成「开启远程声音 …」，
  `listeners` 降到 0，同一会话的 `audio_packets` 在 1.2 s 窗口内不再增长（120 → 120），
  monitor 录到的窗口峰值 0、rms 0.0（播放器真的停掉，不是把增益压低）；
- 第二次点击后：按钮回到 `aria-pressed=true`，`listeners` 回到 1，`audio_packets`
  在同一会话上继续增长（120 → 217，+97），monitor 重新录到 440 Hz 测试音；
- 全程页面 JS 标记仍在、宿主只有一条页面会话，说明两次切换都在同一条连接上，
  不是重连或刷新。

本机实测（Ubuntu 26.10，0.12.487 构建，PipeWire 1.6.8）：

```
$ python3 tools/audio_toggle_page_probe.py --core backend/build/molink-core --web-root frontend/dist
...
before toggle: browser 35813 frames @ 24000 Hz, peak 6687, rms 4603.9 (median over 11 blocks), tone 440.0 Hz
before click: button pressed=true label='关闭远程声音 · 回环音频后端：pulse · 音频质量：均衡' listeners=1 packets=85
ok: before the toggle the page plays the 440 Hz tone
ok: before the toggle the host has one audio listener (listeners=1)
ok: before the toggle the speaker button shows it is on ('关闭远程声音 · 回环音频后端：pulse · 音频质量：均衡')
ok: the speaker button could be clicked to switch audio off
ok: after the first click the button reports off ('开启远程声音 · 回环音频后端：pulse · 音频质量：均衡')
after click off: button pressed=false label='开启远程声音 · 回环音频后端：pulse · 音频质量：均衡' listeners=0
ok: the host dropped the audio subscription after the click (listeners=0)
ok: the host stopped sending audio packets to the page (120 -> 120)
while off: browser 35813 frames @ 24000 Hz, peak 0, rms 0.0 (median over 11 blocks), tone 0.0 Hz
ok: the output sink is silent while the toggle is off (peak 0, rms 0.0)
ok: the speaker button could be clicked to switch audio back on
ok: after the second click the button reports on ('关闭远程声音 · 回环音频后端：pulse · 音频质量：均衡')
ok: the host re-subscribed the page after the second click (listeners=1)
after toggling back on: browser 35557 frames @ 24000 Hz, peak 6709, rms 4606.5 (median over 11 blocks), tone 440.0 Hz
after click on: button pressed=true label='关闭远程声音 · 回环音频后端：pulse · 音频质量：均衡' listeners=1 packets 120 -> 217
ok: after toggling back on the page plays the 440 Hz tone again
ok: the host resumed sending audio packets to the session (+97)
ok: the host still has exactly one audio listener after the resume (listeners=1)
ok: the same page object stayed connected through both clicks
ok: both toggles stayed on the host's one page session
AUDIO TOGGLE PAGE PROBE: PASS
```

0.12.487 上连跑三次都是 PASS。两个方向的变异都被探针抓住：
`toggleAudio` 里去掉 `conn.stopAudio()`（按钮变灰但不退订）→
`FAIL: the host dropped the audio subscription after the click (listeners=1)`、
`FAIL: the host stopped sending audio packets to the page (524 -> 584)`、
`FAIL: the output sink is silent while the toggle is off (peak 6720, rms 4602.9)`；
去掉恢复分支的 `conn.startAudio()` → 5 项失败，含
`FAIL: the host re-subscribed the page after the second click (listeners=0)` 与
`FAIL: after toggling back on the page plays the 440 Hz tone again`。
`--self-test` 的 6 项只验证静音/测试音判定（复用 §14 的分块中位数分析）；
探针需要 PipeWire 工具、Chrome、`websockets` 与 libopus，不进 CI runner。

0.12.551 修了探针的依赖引导入口：`quic_probe.ensure_dependencies()` 在系统解释器缺
`aioquic` 时会创建私有虚拟环境并重新执行脚本，但此前固定重执行 `tools/quic_probe.py`，
而 `audio_quic_probe.py` / `audio_quality_quic_probe.py` 传的是自己的命令行（没有
`--workdir`），于是引导直接以 `quic_probe.py` 的参数错误退出。现在改为重执行实际被调用
的脚本（`quic_probe.entry_script()`），只有在 `-c`、路径不存在等非脚本入口时才回落到
`quic_probe.py`；两个音频探针的 `--self-test` 各加了 4 项入口解析检查。本机用缺少
`aioquic` 的系统解释器实测（`--core /no/such/core`）：

```
$ python3 tools/audio_quic_probe.py --core /no/such/core --timeout 1
FAIL: FileNotFoundError: [Errno 2] No such file or directory: '/no/such/core'
$ python3 tools/audio_quality_quic_probe.py --core /no/such/core --timeout 1
FAIL: FileNotFoundError: [Errno 2] No such file or directory: '/no/such/core'
  transport unknown
AUDIO QUALITY QUIC PROBE: FAIL
```

修复前同样的命令会在引导后停在 `quic_probe.py` 的参数解析（缺少 `--workdir`）。
