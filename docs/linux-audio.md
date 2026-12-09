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
无音频的机器照样返回对象，只是 `available=false`，面板据此隐藏这两项而不是
显示一个容易误读的 0。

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
