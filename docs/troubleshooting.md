# 排障与崩溃取证

这份文档只讲一件事：**程序出问题时，怎么把现场留下来**。没有现场就只能猜，过去两天里有两次崩溃就是因为 dump 读不到而卡住。

## 崩溃转储在哪

程序自己写，不依赖系统的 `coredumpctl` / WER：

| 平台 | 目录 |
|---|---|
| Windows | `%APPDATA%\moLink\crashdumps\`（服务账户下是 `C:\Windows\System32\config\systemprofile\AppData\Roaming\moLink\crashdumps\`） |
| Linux / macOS | `~/.config/moLink/crashdumps/`（服务模式在服务账户的家目录下） |

每次崩溃产生两类文件：

```
crash-<pid>-<unix秒>.txt      # 两边都有
core-<pid>-<unix秒>.dmp       # 只有 Windows 有
```

`.txt` 是纯文本，头部固定几行：

```
molink crash dump
signal=11 SIGSEGV
addr=0x3e8000ff3f7
pid=1045017
started=2026-11-28T21:03:38+0800
version=0.12.52
frames=8
frame0=0x5c180d7a962e
frame1=0x728dfa045330
...
```

## 怎么读

### Linux：把地址翻译成函数

```bash
# 1. 找到对应版本的 core（必须是同一个构建，否则地址对不上）
# 2. 一次性翻译全部帧
addr2line -f -C -e ./molink-core $(grep '^frame' crash-1045017-1795871038.txt | cut -d= -f2)
```

有调试符号的构建（`-DCMAKE_BUILD_TYPE=RelWithDebInfo`）能直接出文件名和行号；Release 构建只能给出函数名，至少能定位到模块。

### Linux：`x11.connection` 段说明是哪个 X 连接崩的

只要进程里开过 X 连接（Linux 图形会话），转储末尾会多出一组行：

```
x11.connection label=capture fd=12 opener=8201 own=1
x11.connection label=input fd=13 opener=8180 own=0
```

- `label` 是这条连接的用途（`capture` / `clipboard` / `input` / `portal`），`fd` 是套接字；
- `opener` 是开这条连接的线程号，转储头部的 `tid=` 是崩掉的线程号；
- `own=1` 表示崩溃线程就是开这条连接的线程，`own=0` 表示是别的线程在用。

崩在 `libX11 XPending` / `_XEventsQueued` 且日志里有 `[xcb] Unknown sequence number while processing queue` 时，
这组行先回答「哪条连接、谁在用」：

- `own=1` 且这条连接只被它的 opener 使用（`capture` 就是这样：抓屏线程独占自己的 Display，进程里没有裸 xcb 调用），
  说明不是「别的线程读了我的连接」这种用法错误，而是这条连接的请求计数落后于服务器回来的事件序号；
- `own=0` 说明有线程在读不属于它的连接；两条同 `fd` 的 `x11.connection` 行则是 fd 复用的直接证据。

这个断言在 CI 上是**间歇**的，不是必现：同一份视频验收在 0.12.309 有一轮通过，另有连续几轮在开局 3–5 s 崩掉；
本机同样的验收（2 核 taskset + CPU 打满，libX11 1.8.13 与 1.8.7 各跑 3–4 轮）全部通过。复现不了时先按
「libX11 在多连接、多线程下的共享状态」方向查：进程里同时有 capture / input / clipboard 三条连接、分布在不同线程上，
libX11 的显示器锁与请求序号握手就在这些线程之间共享（issue #628）。抓屏侧已经把这些调用串行化
（`platform/x11_threads.h` 的 `x11_call_guard`），避免自己的线程互相踩。

0.12.311 起抓屏连接不再读 X 事件队列：X11 采集去掉了 XDamage 订阅与 `XPending`/`XNextEvent` 循环，
改成每个采样槽整屏 `XShmGetImage`、变化仍由瓦片差分判定（画面不动时降到 10 Hz 采样）；Wayland portal
那条父窗口连接也补上了 `x11_call_guard`。断言因此没有触发路径，抓屏侧剩下的只有请求/应答型调用。
代价是 X11 下不再按受损矩形做局部抓取（整屏读取仍在，只是少了「没人动就不读」的判断）。
如果再看到这个断言，按上面的转储行先定位是哪条连接；`capture` 标签的那条不应再出现。

0.12.312 起这条代价有了实测值：`video.pipeline` 行与 `/api/stats` 的 `pipeline` 都有
`grabs`（窗口内抓屏线程真正读屏的次数，含没有变化、没发布帧的采样）与
`grab_p95_ms` / `grab_max_ms`（这些读取本身的耗时）。本机 1920×1080、XWayland `:0`、
`XDG_SESSION_TYPE=x11` 强制 X11 后端实测：静止桌面按 10 Hz 采样时 `grabs=20/2s`、
`grab_p95_ms=2`、`grab_max_ms=3`，即空闲约占单核 2–3%；同一份整屏读取按 30 fps 跑约 6–9%、
60 fps 约 12–18%（抓取耗时随分辨率线性增长，这里按同一读数折算，不是实测）。

0.12.313 起宿主「运行统计」卡也显示「抓屏耗时 P95」，悬停能看到窗口内的次数与最慢一次，
不用翻日志。

0.12.314 起 damage 订阅回来了，但走的是另一条连接：`platform/x11_damage.cpp` 用 libxcb 自己连一次
服务器、只在这个 socket 上 `xcb_poll_for_event`，抓屏的 libX11 Display 依旧只做请求/应答，
issue #628 那条断言没有新的进入路径。判定在抓屏线程里：「没有整帧请求、没有待处理的输入、
服务器也没报变化」的槽位直接跳过整屏读取，`video.pipeline` 与 `/api/stats` 多一个
`grab_skips` 计数——`grabs + grab_skips` 就是循环实际跑到采样率。两条兜底：

- 最多连续 1 s 不读屏（`kStaticGrabGap`），漏事件、合成器不报变化时最多晚 1 s 就会补一帧；
- 扩展缺失、版本不对或 socket 断掉时 `capture.damage=timer-only`（diag 日志带 `reason`），
  循环回到 0.12.311 的定时采样，不会因为「没人报变化」冻住画面。

0.12.315 起订阅级别从 `NON_EMPTY` 换成 `BOUNDING_BOX`：前者只回答「有没有变」，事件里的
`area` 是整个 root（1920×1080），拿不到该读哪儿。改级别后事件带的是变化区域的最小外接矩形，
抓屏线程就只读这一块（`capture_region`）再贴回上一帧，其余像素沿用旧值——画面内容与整屏读
逐像素一致，代价按变化面积算。面积超过屏幕的 1/8（`kPartialGrabAreaDivisor`）时仍走共享内存
整屏读，因为 `XShmGetImage` 需要与读取区域等大的段，为一个小矩形重新 attach 比重读更贵。

- 统计：`video.pipeline` 与 `/api/stats` 多 `grab_p95_us`（亚毫秒读在毫秒列为 0）、
  `rect_grabs`（只读矩形的次数，`/api/state` 与 0.12.317 起的 `/api/stats` 的
  `capture.rect_grabs`）与 `grab_region`（最近一次矩形尺寸）。
- 0.12.316 起 tile diff 也只用这块区域：变化的 tile 由 `build_changed_tiles` 的 `dirty`
  参数限定，`video.pipeline` 多 `tile_scan=已比较/全屏`。实测 1920×1080、128 px tile、
  200×100 变化 → `tile_scan=6/135`，抓屏 `grab_p95_us` 101–145、`grab_max_ms=0`。
  关键帧不比较：整块标脏，`tile_scan=0`（0.12.317 实测首帧 `keyframes=1` 时
  `tile_scan=0 tile_total=135`）；整屏读但不是关键帧（damage 区域超过 1/8、
  或落在别的显示器上）才比较全部 135 个 tile，周期刷新靠这一步兜住「damage 少报」。
- 0.12.317 起 `/api/stats` 的 `capture` 段把这些直接给出：`damage`（`xcb` /
  `timer-only`）、`full_grabs`、`rect_grabs`、`tile_scan` 与 `tile_total`。
  宿主「运行统计」卡多一行「变化来源」：`damage watch` 表示服务器在报变化，
  `timer poll` 表示退回了定时采样；悬停能看到整屏读/局部读次数与上一帧比较了多少
  tile。判断「静止画面该不该读屏」不用再翻日志。
- 对照开关：`MOLINK_CAPTURE_DAMAGE=0` 强制回到定时整屏采样，同一个二进制就能 A/B；
  diag 记 `capture.damage=timer-only reason="disabled by MOLINK_CAPTURE_DAMAGE=0"`。

0.12.319 起统计里能直接看到「服务器报了几个矩形、并集多大」：`/api/stats` 的 `capture` 多
`damage_rects` 与 `damage_area`，宿主「变化来源」的悬停说明里也带上这两个数。原因是 X11 的
DAMAGE 事件给的是**自上次 `XDamageSubtract` 以来的累积外接矩形**，不是每个变化的独立矩形：
同一采样槽里两个相距很远的变化，第二个事件的面积已经是两者的并集。实测（Xvfb `:99`
1920×1080，根窗口两次填色）：

```
单独一个 400x300 变化        → rects=1 area=120000     rect_grabs+1
两个 400x300 分别在左上/右下 → rects=2 area=2073600    整屏读（并集超过 1/8）
```

所以「变化很小却整屏读」有两种原因，现在能分开：`damage=xcb` 且有 `damage_rects>1`、
`damage_area` 接近整屏，说明是并集把读取范围撑大了；`damage_rects=0` 而 `grab_skips` 不增长，
才是订阅没生效。要把前者真正降下来，需要按区域取互不相交的矩形（`xfixes` 的
`xcb_xfixes_fetch_region` + `XDamageSubtract` 的 parts 参数），本机 sysroot 与 CI 镜像都没有
`libxcb-xfixes`，先记为后续工作，不在 0.12.x 里自行加依赖。

0.12.320 起 `capture.grab_skips` 是**累计**计数（和 `full_grabs`/`rect_grabs` 同一口径）：
三者相加就是抓屏线程真正跑过的采样槽数，所以「静止画面是不是在按帧率读」用两次
`/api/stats` 采样就能量出来，不用翻日志。同一份 Xvfb `:99` 1920×1080、30 fps 目标、
一个观众、桌面 6–10 s 不动：

```
damage watch 打开          读 10 次 / 跳过 90 次 → 0.99 次读每秒，槽率 9.9 Hz
MOLINK_CAPTURE_DAMAGE=0    读 62 次 / 跳过  0 次 → 9.94 次读每秒
```

指令留 1 Hz 整屏读是「damage 事件丢了也不冻画面」的兜底（`kStaticGrabGap`），其余槽位
由 damage 判掉，所以这个比值本身正常：约 1/10 的槽在读。判据进了 Functional 的 `linux`
job：会话连上后客户端连开三个 2 s 窗口、一句 `request-frame` 都不发，取读屏率最低的
窗口断言 ≤3 次/秒且跳过次数 >0，日志行形如

```
note: still desktop 2.5s damage=xcb reads=2 skipped=23 reads_per_s=0.80
ok: a still desktop is not read at the frame rate (0.80 reads/s, best of 3 window(s))
```

宿主没有 damage 订阅（`timer-only`，含 `MOLINK_CAPTURE_DAMAGE=0`）时只打印数字不判定——
那条路径本来就按定时整屏采样，判定会把它误报成回归。

本机 1920×1080、Xvfb `:99`、一个 160×100 的窗口每 100 ms 换色、15 fps 目标，同一份桌面：

```
timer-only            grabs=30/2s grab_skips=0 grab_p95_us=2619 grab_max_ms=2 rect_grabs=0
damage + partial      grabs=20/2s grab_skips=6 grab_p95_us=116  grab_max_ms=0 rect_grabs=168 grab_region=160x100
```

同一段画面两张图（viewer 按 tile 拼出的画布 vs X server 自己读的 `XGetImage`）：1920×1080、
8 294 400 字节，sha256 相同，`IDENTICAL: every pixel matches the X server`。

症状对照：静止画面 `grab_skips` 应远大于 `grabs`；`rect_grabs` 长期为 0 而 `grabs` 按目标帧率
增长，说明变化区域一直超过 1/8，或者又是 `capture.damage=timer-only`。先看 diag 里的
`capture.damage` 行，再看 `xcb/damage.h` 是否在构建机上有（缺头文件时 CMake 会打印
`X11 damage subscription off`）。

0.12.323 起 `video.pipeline` 与 `/api/stats` 的 `pipeline` 多两个**活跃度**字段，
用来分开「桌面静止」和「采集线程停了」这两件在 0 fps 下长得一样的事：

| 字段 | 含义 | 静止桌面上的应有值 |
| --- | --- | --- |
| `since_frame_ms` | 距最后一次发布帧多久 | 一直变大（没人动就没有新帧） |
| `since_read_ms` | 距最后一次读屏多久（**含**被 damage 判掉的槽位） | 不超过 1 s 的兜底间隔 |

两个都变大才说明抓屏线程停了（读屏不再发生）；只有前者变大是正常的静止。`0` 表示
「还没有过」，不是「刚刚」。同一台 Xvfb `:99` 1920×1080、一个观众、9 s 不动：

```
04:31:31 since_frame_ms=4909 since_read_ms=54 grabs=2/2s grab_skips=18 frames_captured=0
04:31:33 since_frame_ms=6910 since_read_ms=55 grabs=2/2s grab_skips=18 frames_captured=0
xsetroot -solid '#随机色'
04:31:37 since_frame_ms=1944 since_read_ms=78 grabs=2/2s grab_skips=18 frames_captured=1
```

`frames_captured=1` 那一行是兜底读屏补上的：根窗口换背景不属于 X11 damage 订阅报告的
变化，1 s 的整屏读把画面补上，`since_frame_ms` 随之回到 2 s 以内。宿主「运行统计」卡
相应多一项「最后一帧」，悬停显示最近读屏时间与窗口内的跳过次数。

0.12.324 起这两个年龄由宿主自己折算成一个结论，同时出现在 `/api/stats` 的
`pipeline.state`、`video.pipeline` 的 `state=` 和统计卡「采集状态」一项里，阈值只有
`capture/pipeline_stats.h` 一处：

| `state` | 含义 | 该做什么 |
| --- | --- | --- |
| `live` | 2 s 内有新帧 | 正常出画 |
| `idle` | 读屏还在继续（≤5 s 一次），只是画面没变 | 正常，静止桌面就是这档 |
| `paused` | 没有观众，采集线程按设计休眠（`capture.active=false`） | 连上就有画面，不用管 |
| `stalled` | 有观众要画面，但 5 s 内一次读屏都没有 | 真问题：看 `capture` 段与 `grab_p95_ms`，再查后端 |
| `unknown` | 开机后还没读过屏 | 启动瞬间才有意义 |

`paused` 与 `stalled` 的区别是这一版的重点：采集线程在没有观众时整段休眠，两个年龄都会
一直变大，直接拿年龄判停摆会把闲置宿主误报成故障。恢复采样时会重置读屏时钟（不算一次
读屏、不动帧年龄），所以新会话的第一份统计是 `idle` 而不是 `stalled`。

### Windows：DXGI 的变化矩形

0.12.318 起 Windows 侧报同一组字段：`capture.damage=dxgi` 表示整帧拷贝之后只比较 DXGI 报出的
变化矩形里的 tile；`full_grabs` 是整帧拷贝次数（DXGI 只有整帧拷贝，`rect_grabs` 恒为 0），
`tile_scan/tile_total` 是上一帧真正比较的 tile 数。同一份 `/api/stats` 在本机 X11 与 Windows
宿主上因此能并排看。

- 只有指针移动的帧（`DXGI_OUTDUPL_FRAME_INFO::LastPresentTime` 为 0 且 `AccumulatedFrames`
  为 0）不再整帧拷贝。此前鼠标一动就是一次整帧拷贝加逐像素转换，而指针本来走独立通道。
- `Map` 之后按行 `memcpy` 再补 alpha，取代每像素四次读四次写；行列不变，颜色通道仍在
  platform 层归一化为 BGRA。
- 带滚动（`MoveRects` 非空）或没有矩形可用的帧仍比较整屏，与 0.12.317 的行为一致。
- 没有新帧的槽位也算一次采样：`AcquireNextFrame` 的 100 ms 窗口超时、以及只有指针移动的帧
  （指针走独立通道，不整帧拷贝）都计入 `capture.grab_skips`。DXGI 只在桌面变化时给帧，
  静止桌面上这条路径以前既不读也不记，`skipped` 恒为 0，从统计上看像抓屏线程根本没在采样；
  现在 `full_grabs + grab_skips` 就是循环跑过的槽率（100 ms 窗口 → 约 10 Hz），与 X11 的
  `grabs + grab_skips` 同一口径。0.12.320 在 Windows 宿主上量到的静止桌面是
  `damage=dxgi reads≈2/s skipped=0`，0.12.321 起按同一窗口推算应为 `reads≈2/s skipped≈8/s`；
  0.12.321 的安装包在真机上复测后把实测两个数字补在这里。

GDI 回退（没有 D3D11 的宿主，或 DXGI 初始化失败）报 `capture.damage=timer-only`，`tile_scan`
等于 `tile_total`：它每帧都比整屏，这是实情而不是没上报。

症状对照：Windows 宿主 `full_grabs` 按帧率增长而 `tile_scan` 一直等于 `tile_total`，说明 DXGI
每帧都给出整屏矩形（全屏播放视频就是这样，属正常）；`tile_scan` 明显小于 `tile_total` 才是
局部重绘。静止桌面反过来看 `grab_skips`：它应远大于 `full_grabs`，和 X11 的判据一致；两者
都是 0 才说明抓屏线程没有在循环（`active=false`，没有观众）。

视频验收（`tools/video_probe.py`）红的时候，报告里的 `host_exit.libx11_abort` 给出同一件事的另一种证据：
libX11 在 `assert()` 之前自己打到 stderr 的那几行（`[xcb] ...` 加 `Assertion ... failed.`），
验收会把它原样收进 `host_output` 并在 `problems` 第一行写成「aborted inside libX11」，
不用再靠栈和 `xcb_io.c` 行号去猜是哪一条断言。

### Windows：用 cdb / WinDbg 打开 minidump

```
cdb -z core-50948-1795871038.dmp -c ".ecxr; kb" 
```

（`cdb` 随 Windows SDK 的 Debugging Tools 提供。）`.ecxr` 切到异常上下文，`kb` 打栈；要完整栈用 `kv`。

## 提交问题时带什么

1. 上表目录里的 `crash-*.txt` / `core-*.dmp`
2. 同时刻的日志（`%APPDATA%\moLink\logs\molink-*.log` 或 `~/.config/moLink/logs/`）
3. 崩溃前在做什么：有没有远程会话、是否长时间空闲、ID 服务器是否连得上

## 已知会崩溃的路径（截至 0.12.52）

- **WS 发帧**（已修）：会话断开后仍向已释放连接发视频帧，崩在 zlib。0.12.32 起用 libuvcpp 1.12.0 的 `retired` 守卫 + 会话侧先停推送。
- **ID 服务器心跳**（未结案）：服务器连不上时，心跳线程里 `uvcpp_http_client::connect_wait` 的 `uv_run` 偶发 SIGSEGV（issue #163）。0.12.52 起会留下 `crash-*.txt`，下次出现请按上面三样一起提。

## ID 服务器与主机在同一台机器上连不上（issue #13）

主机自己跑目录服务（`molink-server`）时，设置里仍填机器对外的名字（例如
`https://molink.ssvr.top:28430`）。家用路由器大多不支持发夹回环（hairpin NAT），
局域网内访问自己的公网地址会直接被拒或超时，于是 `/api/state` 长期显示
“正在连接 ID 服务器”，`last_error` 是 `could not connect to the server:
connection refused`（旧版本统一写成 `no TLS session`）。

0.12.242 起，目录拨号在所有解析出的地址都在 TLS 之前失败后，会在**同一端口**上
再试一次 `127.0.0.1`（IPv6-only 的解析结果试 `::1`）；目录就在本机时这一次会成功，
目录在别的机器上时只是一次立刻被拒的尝试，原始失败原因保持不变：

```
directory: stage=tcp dns=182.96.55.206 tcp_error=-111 1ms kind=refused (connection refused) attempt=1/1 (no tcp)
directory: stage=loopback retry=127.0.0.1 port=28430 kind=refused (the directory may run on this machine)
directory: stage=tls dns=127.0.0.1 tls_ok 4ms alpn=http_1.1 attempt=1/1
molink-server: registered as 56E-FDE-U3G (id 56EFDEU3G)
```

只在 TCP 阶段失败时重试：证书或握手失败说明公布的地址上确实有服务在应答，换个地址
就是另一个服务器，不会再试。`MOLINK_DIRECTORY_LOOPBACK_RETRY=0` 可以关掉这次重试。
验收脚本：

```
python3 tools/loopback_directory_probe.py --core build/molink-core \
    --server /path/to/molink-server --workdir /tmp/molink-directory-loopback
```

## Windows 升级后服务不在了（`sc query moLinkSession` 报 1060）

覆盖安装会先跑旧版本的卸载（`molink-service.exe --uninstall`），紧接着跑新版本的
`--install`。`DeleteService` 只是标记删除：旧的服务进程退出、句柄关闭之前，服务名
仍被 SCM 占着，此时 `CreateService` 返回 1072（服务已被标记删除）。早期版本把它当
成失败，于是文件装好了、服务却没注册——`sc query` 报 1060，锁屏/登录页远程用不了。

0.12.165 起两条路径都不再踩这个窗口：

- `--uninstall` 在删除后等 SCM 真正释放服务名（最多约 15 秒），并把
  `service name still reserved after uninstall` 写进 `install.log`；
- `--install` 遇到 1072 每 250 ms 重试，最多 60 次，先写一行
  `waiting for the previous service to finish deleting`。

Windows 10 19045 实测：对还在 START_PENDING 的服务 `sc delete` 之后，立刻与 2 秒后
的 `sc create` 都报 1072，而 `sc query` 仍显示那个待删服务；等它真正消失就只剩 1060。
所以等待窗口按 SCM 的 30 秒停止超时取一半。

0.12.166 的 Windows 包在同一台虚拟机上跑了两组：

- **真实覆盖安装**：0.12.122 的服务还在 RUNNING 时静默安装 0.12.166
  （`/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG`），setup 退出码 0；卸载项
  变为 `moLink 0.12.166`，`C:\Program Files\moLink\molink-service.exe` 与
  `%ProgramData%\moLink\service\molink-service.exe` 的 SHA256 同为
  `ef5589bf79de2df8f7eb83e8424d448e00d8b637f87e0f34230c4d18eb893b91`，
  `sc query molinkSession` 为 RUNNING，service.log 新增
  `helper launched on winsta0\default … session=1` 与 `core started pid=5768`。
  这一轮旧进程退得快，没落进 1072 窗口；修复的价值在第 2 组。
- **强制 1072**：把测试服务停在 START_PENDING 后 `sc delete`，立刻对同名跑
  `--install`。`%ProgramData%\<SVC>\service\service.log` 首行是
  `waiting for the previous service to finish deleting`；旧进程一直不退时重试满
  60 次才放弃，墙钟 21.2 秒（60 × 250 ms 睡眠，外加每次 `CreateService` 在 SCM
  侧约 100 ms），`install.log` 只留一行 `CreateService failed (error 1072)`。
  换成 3 秒即退的进程，同样序列的 `--install` 2.5 秒就成功，`sc query` 为 RUNNING。

等待行写在服务日志（`%ProgramData%\moLink\service\service.log`），`install.log`
只记最终失败阶段，排查时两个都要看。

仍出现 1060 时先看 `%ProgramData%\moLink\service\install.log` 里的阶段名（
`CreateService` / `StartService`）与错误码，再手动 `molink-service.exe --install`
（管理员）补注册；这一步是幂等的。

## 卸载后还剩什么（Windows）

0.12.166 在 Win10 19045 上做了一次完整卸载（`"C:\Program Files\moLink\unins000.exe"
/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG=…`，退出码 0），逐项核对：

| 位置 | 卸载后 |
|---|---|
| `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{B2D9F7D4-6C38-4E7A-9A4B-0B5E8C3F1A72}_is1` | 已删（`reg query` 报找不到） |
| `sc query moLinkSession` | `1060 指定的服务并未安装` |
| `C:\Program Files\moLink` | 目录不存在 |
| `%ProgramData%\moLink\service` | 目录不存在（`[UninstallDelete]` 兜底） |
| 防火墙规则 `moLink` | `No rules match the specified criteria` |
| 桌面 / 开始菜单的 `moLink.lnk` | 卸载日志里有对应的 `Deleting file` 行 |
| 进程 | `molink-service.exe` / `molink-helper.exe` / `molink-core.exe` 全部退出 |

留下两个目录，都是故意的：

- `%APPDATA%\moLink`：`settings`、`token`、`device_id`、`sessions`、`crashdumps` 等用户配置与崩溃现场。重装沿用同一个设备 ID，卸载不等于销毁数据。
- `%ProgramData%\moLink\logs`：服务账户（LocalSystem）下核心写的日志，实测 5 个 `molink-2026xxxx.log`、684,995 字节。`[UninstallDelete]` 只清 `service`，日志留给人看现场。

所以卸载后如果 `%ProgramData%\moLink` 还在，里面应当只剩 `logs`；再出现 `service` 或任何 exe/dll，说明 `--uninstall` 没跑完，先看 `%ProgramData%\moLink\service\install.log` 的阶段名。

同一台机器卸载干净后重装 0.12.169：setup 退出码 0，卸载项变 `moLink 0.12.169`，
`sc query moLinkSession` 为 RUNNING，`service.log` 四行：

```
service started
service.name=moLinkSession data_dir=C:\ProgramData\moLink\service supervisor=Global\moLinkCoreSupervisor
helper launched on winsta0\default pid=1828 session=1
core started pid=9484
```

`C:\Program Files\moLink\molink-service.exe` 与 `%ProgramData%\moLink\service\molink-service.exe`
的 SHA256 同为 `4cc373f8ff22f10b209480a24f38a3ac238d06648f647c7c942f338feda16213`，
防火墙规则 `moLink` 重新加回。卸载后立刻重装没有再踩 1060。

## 服务模式没有桌面会话时

终端会明确报 `terminal_unavailable`，不会静默用服务账户起 shell —— 这是设计行为，不是故障（见 `docs/protocol.md` 的终端一节）。
