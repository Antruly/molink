# moLink 线协议与接口契约

> 协议版本：**1**（`kProtocolVersion`）
> 对应实现：`backend/src/protocol/frame_packet.h`、`frontend/src/lib/protocol.ts`
> 状态：协议版本 1 的字节布局已经冻结。真实抓屏、输入注入、UDP/QUIC/WebTransport 与 WebRTC 均已接入；各传输的接入情况见 `docs/media-transport-rebuild.md`，WebRTC 的现状见 `docs/webrtc-spike.md`。

本文是**唯一权威**的线上格式说明。C++ 与 TypeScript 两份实现都以本文件为准；两者不一致时是缺陷，不是选择。

---

## 1. 不变量

1. **Magic `"MOLK"` 不可更改。** 它在包头前 4 个字节，任何传输、任何版本都必须逐字节一致。
2. **所有整数小端序。** 与主机字节序无关。
3. **一条消息 = 一个完整包。** WebSocket / HTTP/2、HTTP/3 流与 RTCDataChannel 的二进制消息都承载恰好一条 MOLK 包；不做跨消息分片，也不在一条消息里放两条包。WebTransport datagram 承载的是重新分片的大包，见 `backend/src/transport/wt_framing.h`。
4. **包头 + 载荷长度必须严格相等。** 接收方拒绝长度不匹配、尾部多余字节、瓦片越界的包。
5. 载荷上限 `64 MiB`（`kMaxPayloadBytes`），单帧瓦片数上限 `4096`。4K BGRA 关键帧约 33 MiB，上限必须高于它。

---

## 2. 包头（32 字节）

| 偏移 | 长度 | 字段 | 说明 |
|---:|---:|---|---|
| 0 | 4 | `magic` | `4D 4F 4C 4B`（"MOLK"） |
| 4 | 1 | `version` | 当前为 `1` |
| 5 | 1 | `type` | 包类型，见下表 |
| 6 | 2 | `flags` | 位标志，见 §2.1 |
| 8 | 4 | `session` | 后台分配的会话 id（自增 u32） |
| 12 | 4 | `seq` | 会话内包序号 |
| 16 | 8 | `ts_us` | 捕获时间戳，Unix 纪元微秒 |
| 24 | 4 | `payload_len` | 后续载荷字节数 |
| 28 | 4 | `reserved` | 必须为 0 |

### 2.1 包头 flags

| 位 | 名称 | 含义 |
|---:|---|---|
| 0 | `KEYFRAME` | 本包含关键帧（整帧可独立解码） |
| 1 | `COMPRESSED` | 载荷经过压缩（当前未使用） |
| 2 | `LAST` | 控制流中的最后一条 |

### 2.2 包类型

| 值 | 名称 | 载荷 |
|---:|---|---|
| `0x01` | `HELLO` | JSON 控制载荷（传输层握手） |
| `0x02` | `FRAME` | 帧体，见 §3 |
| `0x03` | `ACK` | JSON |
| `0x10` | `INPUT` | JSON 输入事件批 |
| `0x11` | `CLIPBOARD` | JSON |
| `0x12` | `FILE_DATA` | `u32 id` + `u32 保留` + `u64 offset` + 文件字节 |
| `0x13` | `AUDIO` | 交错 little-endian 16-bit PCM（格式见 welcome） |
| `0x14` | `VOICE` | 语音通话 PCM：48 kHz 单声道 little-endian 16-bit |
| `0x15` | `TILE_CLOCK` | 每格最新像素时间戳映射 |
| `0x16` | `TILE_SEQ` | 每格已应用序列映射 |
| `0x17` | `CLIPBOARD_RANGE` | 虚拟文件范围回复（客户端→主机）：`u32 id` + `u32 错误码` + `u64 offset` + 字节 |
| `0x18` | `CLIPBOARD_FILE` | 剪贴板文件范围回复（主机→客户端）：`u32 id` + `u32 状态` + `u64 offset` + 字节 |
| `0x19` | `FORWARD_DATA` | 端口映射字节：`u16 stream`（网络序）+ 原始字节；控制消息见 §2.3 |
| `0x1a` | `TERMINAL_DATA` | 终端字节（会话连接上的终端通道）：`u8 kind`（1 输出 / 2 输入）+ `u64 id` +（输出另有 `u64 seq`）+ 原始字节；见 §4.1.4 |
| `0x7F` | `CONTROL` | 会话级 JSON 控制 |
| `0x80` | `PING` | 空 |
| `0x81` | `PONG` | 空 |

未知类型必须被忽略或回错，**不得**按已知类型解析。

### 2.3 端口映射控制消息

控制平面用 JSON 文本，数据平面用 `FORWARD_DATA`。stream id 只在端口映射内
有效，与文件传输的 id 互不相干。

| `type` | 方向 | 字段 |
|---|---|---|
| `forward-open` | 主控端 → 被控端 | `stream`, `host`, `port` |
| `forward-open-ok` | 被控端 → 主控端 | `stream` |
| `forward-open-fail` | 被控端 → 主控端 | `stream`, `error`（如 `port_forward_disabled`） |
| `forward-close` | 双向 | `stream` |

`forward-open` / `forward-close` 与 `FORWARD_DATA` 在会话传输上走同一个**文件通道**（0.13.1 起）：它们排在同一个有序队列里，控制流量不会插到数据前面，P2P 切换到中继后两者也留在同一载体上。

被控端的 `port_forward_enabled` 默认关闭；关闭时拒绝 `forward-open` 并回
`forward-open-fail`、`error=port_forward_disabled`。会话断开时主控端关闭所有
stream，但保留本地监听，重连后新的 TCP 连接照常建立。

---

## 3. FRAME 载荷

帧体 = 16 字节帧头 + N × 16 字节瓦片表项 + 按表项顺序拼接的瓦片字节。

### 3.1 帧头

| 偏移 | 长度 | 字段 | 说明 |
|---:|---:|---|---|
| 0 | 4 | `frame_seq` | 帧序号 |
| 4 | 2 | `tile_count` | 瓦片数（≤ 4096） |
| 6 | 1 | `codec` | 见 §3.3 |
| 7 | 1 | `flags` | 帧标志 |
| 8 | 2 | `screen_w` | 屏幕宽（像素） |
| 10 | 2 | `screen_h` | 屏幕高（像素） |
| 12 | 2 | `tile_w` | 标称瓦片宽 |
| 14 | 2 | `tile_h` | 标称瓦片高 |

帧 flags：

| 位 | 名称 | 含义 |
|---:|---|---|
| 0 | `KEYFRAME` | 整帧可独立解码 |
| 1 | `PARTIAL` | 只包含变化瓦片；未列出的区域保持上一帧内容 |

### 3.2 瓦片表项（每个 16 字节）

| 偏移 | 长度 | 字段 | 说明 |
|---:|---:|---|---|
| 0 | 2 | `x` | 左边界（像素） |
| 2 | 2 | `y` | 上边界（像素） |
| 4 | 2 | `w` | 宽 |
| 6 | 2 | `h` | 高 |
| 8 | 1 | `flags` | 瓦片标志 |
| 9 | 3 | `reserved` | 0 |
| 12 | 4 | `byte_length` | 紧随其后的瓦片字节数 |

瓦片 flags：

| 位 | 名称 | 含义 |
|---:|---|---|
| 0 | `CHANGED` | 本帧有变化 |
| 1 | `KEYFRAME` | 该瓦片可独立解码 |

约束：

- 瓦片矩形必须落在 `screen_w × screen_h` 内；接收方应做边界检查。
- 瓦片尺寸不要求等于 `tile_w × tile_h`：服务端会把同一行里连续变化的瓦片合并成一条完整的水平条带（关键帧因此是每行一条），接收方必须按表项中的 `w/h` 处理任意矩形。
- 瓦片字节**不跨包**。一个瓦片必须完整落在同一帧包内。
- 表项顺序即数据顺序，无空洞、无尾部多余字节（解析器会拒绝）。

### 3.3 codec

| 值 | 名称 | 说明 |
|---:|---|---|
| 1 | `bgra` | 原始 32 位 BGRA，自上而下逐行；`byte_length` 必须 ≥ `w*h*4` |
| 2 | `png` | 单瓦片 PNG |
| 3 | `h264` | Annex-B 码流（规划中） |
| 4 | `av1` | AV1 OBU：每个瓦片是一条可独立解码的 intra 流；解码后按 `x/y/w/h` 贴回画面 |
| 5 | `deflate_bgra` | zlib(deflate) 压缩的 BGRA 瓦片 |
| 6 | `rgb24` | 原始 24 位 RGB（R、G、B），丢弃 alpha |
| 7 | `rgb565` | 原始 16 位 RGB565，小端 |
| 8 | `deflate_rgb24` | zlib(deflate) 压缩的 RGB24 瓦片 |
| 9 | `deflate_rgb565` | zlib(deflate) 压缩的 RGB565 瓦片 |

`bgra` 的通道顺序是 **B、G、R、A**。Canvas `ImageData` 需要 R、G、B、A，渲染时必须换位。
`rgb24` 的顺序是 **R、G、B**；`rgb565` 每像素 2 字节、小端，位布局为
`RRRRRGGG GGGBBBBB`（5/6/5），解码时用位复制扩展回 8 位。

### 3.4 瓦片压缩（codec 5 / 8 / 9）

- `codec = 5/8/9` 时，每个瓦片的 `byte_length` 是 zlib 流（带 zlib 头，浏览器
  `DecompressionStream("deflate")` 可直接解压）的长度。
- 解压后的长度必须按 codec 精确匹配：`bgra` 为 `w*h*4`，`rgb24` 为 `w*h*3`，
  `rgb565` 为 `w*h*2`。
- 服务端按画质预设选择 zlib 级别：关键帧/大突发在“流畅”档固定级别 1，
  “平衡”档沿用自适应（1/3/6），“清晰”档提高到 3/6/9。
- 如果整帧压缩后不小于该格式的原始大小，服务端回退为对应的原始格式
  （`1/6/7`）。有损格式**不会**因为有损而回退到 BGRA：打包后的 2/3 字节
  仍然比 4 字节小。
- 浏览器原生只支持 `DecompressionStream("deflate")`，所以服务端不直接发 Brotli；桌面客户端如需要 Brotli，应在传输协商中单独约定 codec，而不是复用 codec 5。
- 帧内所有瓦片使用同一种 codec，不混合。

### 3.5 AV1 的两种发送方式

服务端只有在 `hello.av1 = true`（本地核心代理确认 dav1d 可用）且设置里启用 AV1
时才会生成 AV1。默认的**全帧模式**（`av1_full_frame=1`）里，每个 FRAME 包只包含
AV1：本帧所有变化矩形都编码进 AV1 瓦片，基础瓦片数组为空，不会再同时发送同一画面
的瓦片。关键帧是覆盖整屏的单条 AV1 intra 流，并带 `KEYFRAME` 包标志与帧头标志，
接收端可据此重新建立画面。旧的分块模式（`av1_full_frame=0`）保留兼容：先发基础
瓦片帧，再发一个带 `tileRefresh` 包标志的 AV1 补丁，补丁覆盖从基础瓦片中移除的
大块区域。

AV1 不可用、观看端没有解码能力或单帧编码失败时，服务端自动回到普通瓦片帧；
`hello.av1` 为假的会话永远只收到瓦片。

### 3.6 画质预设与有损格式

`quality` 控制消息（见 §4.2）把主机编码切换到以下预设之一：

| 预设 | 格式 | zlib | 变化阈值 | 用途 |
|---|---|---|---|---|
| `smooth`（流畅） | `rgb565` | 固定 1 | 至少 16 | 优先包体积；16 位色，丢弃细小的颜色差异 |
| `balanced`（平衡，默认） | `bgra` | 自适应 | 使用配置值（默认 4） | 无损，和旧版本行为一致 |
| `quality`（清晰） | `bgra` | 3/6/9 | 最多 1 | 优先画质，加大压缩力度 |
| `raw`（原画不压缩） | `bgra` | 关闭 | 最多 1 | 预留：客户端可显式请求；1080p 的裸 BGRA 流量远超普通局域网，UI 不暴露 |
| `game`（游戏） | `rgb565` | 固定 1 | 至少 16 | 允许有损；等价于 `smooth` |

画质预设**只管画质**，不再隐含帧率。帧率由消息里的 `fps`（1..60）单独控制，
与 `capture-fps` 等价；客户端默认按用户选择的“平均帧率”发送，只有检测到编码
跟不上（主机经 `capture-stats` 上报的 `build_ms` 超出帧预算）或网络跟不上
（RTT 升高、丢帧、拉帧完成率不足）时才自动降帧，恢复后再逐步回到设定值。
`ultra`（超清）和 `lossless`（无损）映射到 `quality`：BGRA 原画 + zlib（无损，
不是不压缩）；`raw` 只保留给显式请求不压缩的客户端。预设和采集帧率都是**主机全局**的：
一个会话切换会影响同一主机上的所有会话。`auto` 不是 wire 协议的一部分，由客户端
在画质档位之间自动切换（RTT、拉帧完成率、吞吐量，带迟滞）；“平均帧率 = 自适应”
时按档位给出窗口：极速 5–25、流畅/平衡 10–25、清晰/超清/无损 15、游戏 30–60，
负载不足时一律可降到 5。

---

## 4. WebSocket 通道

- 端点：`ws://{host}:{port}/ws/session`
- 二进制消息：一条 MOLK 包。
- 文本消息：UTF-8 JSON 控制消息。
- 单条消息上限：接收方向 1 MiB（控制消息足够）。

### 4.1 鉴权

鉴权在应用层完成，不在握手层：

1. 连接建立后，服务端发 `hello_required`（或直接发 `welcome`，若 URL 带有效 `?token=`）。
2. 客户端发送：

```json
{"type":"hello","token":"<token>","session":"<session_token>","client":"molink-web","protocol":1}
```

3. 令牌正确 → `welcome`；错误 → `error` 后以 close code `1008` 关闭。
4. 连接后 5 秒内未完成鉴权 → 服务端以 `1008 "hello timeout"` 关闭。
5. 错误令牌按来源 IP 计数，与 `/api/login` 共用阶梯封禁额度（见 §5.1）；封禁中的来源在握手后立即以 `1008` 关闭。

`hello.protocol` 是观看端说的协议主版本号，可以省略：省略、或值不是正整数时
一律按版本 1 处理（0.12.68 之前的客户端不带该字段），不会因此拒绝登录。值大于
主机支持的主版本时，主机在鉴权前回 `error`（code `protocol_unsupported`）并以
close code `1008` 关闭——主机不认识那个布局，不做“试试看”。`welcome.viewer_protocol`
回显主机收到的版本，`0` 表示没有可用的声明。

能同时读懂多个布局的观看端改用窗口：`protocol_min` 是它能读的最旧版本，
`protocol_max` 是最新版本（两者都是正整数，可只写一侧，缺的一侧按主机窗口边界算）。
主机只在**两个窗口没有交集**时拒绝：观看端整段高于主机 → `protocol_unsupported`
（`too new`），整段低于主机 → 同一错误码（`too old`）。有交集时会话按最高的共同
版本进行，`welcome.viewer_protocol` 回显主机会话采用的版本（交集内的最高版本）。窗口内的字段若不可读
（零、负数、小数、非数字，或 `min > max`），按“没声明”处理，照旧以版本 1 建立会话；
两者都带时窗口优先于 `protocol`。

`hello_required` 同时带 `protocol_min` / `protocol_max`，说明主机能服务的版本区间
（当前两端都是 `1`）。客户端在交令牌前就能判断自己是否落在区间内，不必用一个注定
被拒的 `hello` 消耗一次验证码尝试；`/healthz`、`/api/state` 回同一组数字，监控和
目录服务不建会话也能查兼容性。

令牌来自 `molink-core` 启动时的随机生成（32 位十六进制）或 `MOLINK_TOKEN` / `--token`。

`welcome` 会带一个 `session_token`。断线重连时客户端把它放在 `session` 字段（`token`
仍带原验证码），服务端先用会话令牌鉴权，成功则不消耗验证码次数；会话令牌失效
（主机重启）或主机处于锁定状态时，退回用 `token` 里的验证码鉴权。对已鉴权的连接
重复发 `hello` 只会重发 `welcome`，不会再次扣减多次验证码的次数。

### 4.1.1 免密审批

没有验证码的客户端可以请求被控端手动同意：

```json
{"type":"request-access","name":"Alice 的浏览器","client":"molink-web"}
```

服务端回 `{"type":"access-requested","id":N}`，连接保持打开（不受 5 秒
`hello timeout` 限制，审批等待上限 120 秒）。被控端在本机 UI 上允许后，
服务端直接发 `welcome`，客户端无需再发 `hello`；拒绝则回 `error`
（`code=access_denied`）并关闭。开关关闭时回 `approval_disabled`。

本机 UI 通过 `/api/state` 的 `access_requests` 字段（仅回环地址返回）轮询
待审批列表，通过 `POST /api/access/approve?id=N` 或 `/deny?id=N` 决定。
「设置 → 安全 → 允许免密远程请求」对应 `/api/settings?access_requests=0|1`，
默认开启。锁定状态下请求会被直接拒绝。

### 4.1.2 能力声明（`capabilities`）

客户端在 `hello` 里声明本端能解码/驱动的能力。0.12.67 起这些声明收进一个对象：

```json
{
  "type": "hello", "token": "<token>", "intent": "desktop",
  "capabilities": {
    "video": {"h264":true, "vp9":true, "vp8":false, "av1":true,
              "av1_stream":false, "webrtc":true, "seq_clock":true,
              "tile_deflate":true, "video_push":true},
    "clipboard": {"stream":true, "pull":true}
  }
}
```

平铺字段（`h264_stream`、`vp9_stream`、`vp8_stream`、`av1`、`av1_native`、
`webrtc`、`seq_clock`、`tile_deflate`、`video_push`、`frame_ack`、`clipboard_stream`、
`clipboard_pull`）继续有效，供 0.12.66 及更早的主机读取；本版客户端两种形状同时发送。

`frame_ack` 表示页面会为每一张画到屏幕上的图回一条 `viewer-frames`。只声明 `video_push`
的客户端仍按秒级 `viewer` 采样（`fps`/`dropped`/`rtt`）调速；声明了 `frame_ack` 的客户端
让主机用“已发未画”的帧数直接约束推送时钟：窗口内（默认 3 帧）不降速，超窗立即减半，
窗口空出一秒后逐级恢复。确认超过 3 秒不再到达（标签页隐藏、网络断开）时按“无信息”处理，
不把时钟按在地板上。

服务端的读取规则：

- 对象里的字段**优先**：该字段存在且为布尔值时以它为准，平铺字段不再覆盖；
- 对象缺失、分组缺失或该字段缺失时，退回同名平铺字段（`video.h264` → `h264_stream`，
  `video.av1_stream` → `av1_stream`/`av1_native`，`clipboard.stream` → `clipboard_stream` 等）；
- 不认识的字段和错误类型（字符串、数字）直接忽略，不报错——新客户端可以只加字段；
- `av1` 由本地核心代理按 dav1d 可用性注入，页面不自己声明。

宿主只把两边都支持的流式编码器列进 `welcome.stream_codecs`。对端声明可解码、但宿主这一版
没有对应编码器的名字（`av1`、`vp9`、`vp8`、`h264`，按偏好顺序）列在 `welcome.codecs_refused`：
工具栏少一项时能区分“宿主没有”和“本端解不了”。没声明视频能力的旧客户端拿到空数组。

宿主在 `welcome.viewer_capabilities` 回显实际登记结果（与平铺字段同名），并写一行
`session.hello capabilities` 诊断日志（含 `shape=object|flat` 与各能力位）。
两边不一致时以宿主登记的为准，页面据此调整界面而不是假设声明都生效。

### 4.1.3 通道声明（`channels`）

`capabilities.channels`（或平铺 `channels`）声明这条连接需要哪些逻辑通道：

```json
{"type": "hello", "token": "<token>",
 "capabilities": {"channels": ["video", "input", "clipboard"]}}
```

可选名字：`video`、`audio`、`input`、`clipboard`、`files`、`chat`、`terminal`。
名字精确匹配（区分大小写），宿主不认识的忽略。宿主能承载全部七个通道；`terminal`
是否可用取决于宿主设置里的远程终端开关：关掉时宿主在 hello 里把它从交集去掉，
`welcome.channels.terminal` 回 `false`，之后任何 `term-*` 都会被拒绝。

读取规则（保证新字段不会弄坏旧客户端）：

- 没有该字段、值不是字符串数组：按“未声明”处理，会话拿到宿主全部通道，与旧行为一致；
- 空数组：明确表示“什么都不要”；
- 有已知名字：取交集（`declared=true`）；未知名字只计数；
- 一个已知名字都没有：同样按“未声明”处理，避免一个拼写错误把整条连接清空。

`welcome.channels` 回显七个通道的布尔值（宿主交集结果），`welcome.channels_declared`
说明这个集合来自 hello（`true`）还是旧客户端默认值（`false`）。`session.hello capabilities`
日志同时带 `channels=`（逗号分隔）、`channels_requested=`、`channels_refused=`、
`channels_declared=`、`channels_unknown=`。

宿主自己的门（远程终端开关、按用途剥离画面、剪贴板总开关）会在交集之后再收掉通道。
剪贴板这一门看的是“宿主有没有后端”：`--no-clipboard` 或平台后端没能启动（例如 Wayland
会话没有 XWayland 桥）时，`clipboard` 通道在 hello 之后就被收掉，`welcome.channels.clipboard`
为 `false`、`welcome.clipboard` 也为 `false`，页面据此隐藏剪贴板面板；后端只是暂时
`available()` 为假（X11 连接抖动）时不收通道，因为会话中途可能恢复。
`welcome.channels_requested` 是宿主从 hello 读到的集合（门之前的原样），
`welcome.channels_refused` 是被收掉的通道名数组（按枚举顺序：`video`、`audio`、…）。
未声明通道的旧客户端两个字段分别是全量集合与空数组——没有“拒绝”，就不该报拒绝。
`/api/stats` 的会话行带同样的 `channels_requested` 与 `channels_refused`，统计面板据此把
“对端没要”和“宿主没给”分开显示。

`/api/stats` 的会话行还带 `transport` 对象，描述这条会话的控制与文件字节走什么承载、
为什么没有走 QUIC，内容与会话开始时的 `session transport=...` 日志行同源
（`docs/m3-quic.md` §2/§4）：`label`（`quic` / `ws` / `http3` / `quic-relay` /
`ws-relay` 等，与控制台标签一致）、`protocol`（传输自报的协议名）、`path`
（`direct` / `relay` / P2P 路径）、`carrier`（`quic` 或 `fallback`），回落时还有
`reason`（`peer-not-quic` / `quic-unavailable` / `relay-fallback` / `carrier-closed`），
QUIC 承载时没有 `reason`。这些字段来自 `dataplane::choose()`，与会话启动时写日志用的
是同一次判定，所以统计面板能直接说出某位观众是否在 QUIC 上、没在的话原因是什么，
不必去翻宿主控制台。老内核没有这个对象。

Web 前端按标签页的用途声明，不再依赖旧客户端默认值（0.12.76 起）：

| 页面（`intent`） | 声明 |
| --- | --- |
| `desktop` | `video`、`audio`、`input`、`clipboard`、`files`、`chat`、`terminal`（画布、抽屉里的文件/聊天/终端面板、剪贴板同步、音量按钮的远端音频共用一条连接） |
| `files` | `files`、`clipboard`（面板里“主机剪贴板文件”通过 `clipboard-pull` 下载） |
| `chat` | `chat`、`files`（附件走文件通的普通 `offer`/分块） |
| `terminal` | `terminal` |

`audio` 只有 `desktop` 声明：桌面页的音量按钮会订阅宿主音频。`files`/`chat`/`terminal`
面板没有播放器，声明了只会让宿主以为对端可用。免验证码的 `request-access` 流程审批后
不发 hello，会话仍按旧默认拿到全部通道。

已生效的行为：声明里没有 `clipboard` 的会话不再收到任何宿主剪贴板推送（文本、文件、
图片），`clipboard.route` 日志在无其他候选时记 `reason=channel_off`；声明里带
`terminal` 的会话可以在这条连接上开终端（§4.1.4）；声明里没有 `files` 的会话发来的
`file` 消息（`browse` / `request` / `pull` / `offer` / `mkdir` / `complete` /
`cancel`）与二进制 `file_data` 分块会被拒绝，前者按面板认识的结构回
`{"type":"file","action":<动作>,"ok":false,"code":"channel_off"}`，后者回
`error`（`code=channel_off`），并各写一行 `file.channel.error` 日志。剪贴板文件动作
（`clipboard-pull` / `clipboard-offer` / `clipboard-set` /
`clipboard-fetch-failed`）虽然也走 `file` 消息，但归 `clipboard` 通道，声明了
`clipboard` 而没有 `files` 的会话仍可下载宿主上复制的文件。未声明通道的旧客户端拿到
全部通道，行为不变。

入站消息同样按通道拒收（0.12.82 起，`audio` 自 0.12.83）：`input`、`clipboard-sync`、
`clipboard`、`chat`、`audio` 只接受声明了对应通道的会话，否则回
`{"type":"error","code":"channel_off","message":"this session did not negotiate the <通道> channel"}`
并写一行 `session.channel.error` 日志（带 `peer`、`type`、`channel`）。宿主没有剪贴板
后端时，`clipboard` / `clipboard-sync` 的拒绝文案改成
`the host has no clipboard backend (switched off or not started)`，让“宿主没有”和
“对端没要”在读日志时就能分开（错误码仍是 `channel_off`）。声明里没有
`chat` 的会话也不再订阅聊天，宿主不会把别人的聊天内容推给它；未声明 `audio` 的会话
发来的 `audio start/stop` 不会再悄悄订阅宿主音频。

### 4.1.4 终端通道（`terminal`）

`hello` 里声明 `terminal` 后，会话连接本身就能承载终端，不再需要单独开
`/ws/terminal`。两条路径共用同一个宿主终端服务，因此从一条路径开的终端可以在另一条
路径上 `term-attach` 续看。控制消息与 `/ws/terminal` 完全同形：

| 消息 | 方向 | 字段 |
|---|---|---|
| `term-open` | 客户端→主机 | `cols`、`rows`、可选 `shell` |
| `term-opened` | 主机→客户端 | `id` |
| `term-attach` | 客户端→主机 | `id`、`seq`（已渲染到的字节序号） |
| `term-attached` | 主机→客户端 | `id`、`seq`（回放首字节）、`truncated` |
| `term-resize` | 客户端→主机 | `id`、`cols`、`rows` |
| `term-close` | 客户端→主机 | `id` |
| `term-exit` | 主机→客户端 | `id`、`code` |

字节走 `0x1a TERMINAL_DATA`，载荷与 `/ws/terminal` 的二进制帧一致：

```
输出（主机→客户端）：[0x01][u64 id][u64 seq][payload]
输入（客户端→主机）：[0x02][u64 id][payload]
```

`seq` 是该终端累计写出的字节数，也就是本块首字节的序号；`term-attach` 带上已渲染的
序号，主机从 1 MiB 环形缓冲回放，被淘汰时 `truncated=true` 并从最旧字节开始。单包
最多 `64 KiB` 原始字节，走控制通道（有序、不按新旧丢弃）。输入帧只接受
`kind=2`，客户端发输出帧、id 未 attach、未声明 `terminal` 或终端开关关闭都会收到
`error`（`code` 分别为 `bad_packet`、`term_not_found`、`channel_off`、
`terminal_disabled`），不会静默丢弃。连接断开时，该连接开的终端被回收
（`term.reclaim`），别的连接开的只解除订阅并继续运行。空闲回收只看没有订阅者的
终端：最后一个订阅者离开后开始计时，30 分钟无活动才杀掉（`term.idle_close`，
`reason=idle`）。还有订阅者的终端不会因为长时间没有输出被回收——`sleep`、安静
的编译、`tail -f` 一个暂时没写入的日志都不会在眼皮底下被关掉。

### 4.2 控制消息

**服务端 → 客户端**

| type | 字段 | 说明 |
|---|---|---|
| `hello_required` | `protocol`, `protocol_min`, `protocol_max`, `service`, `version` | 等待鉴权；`protocol_min..protocol_max` 是主机能服务的版本区间 |
| `welcome` | `session`, `session_id`, `session_token`, `protocol`, `service`, `version`, `transport`, `transport_path`, `transports`, `transport_ports`, `tiles`, `displays`, `display_index`, `channels`, `channels_declared` | 鉴权成功；`transport` 是线路协议（websocket/quic/udp），`transport_path` 是数据通路（direct/p2p/relay），两者独立；`displays` 为可切换显示器列表；`session_token` 用于重连免扣验证码次数；`channels` 是本会话实际可用的通道集合；采集不是原生后端时另有 `capture_note`（原因，与 `/healthz` 同源）；本机没有可用的回环音频后端时 `audio` 为 `false` 并另有 `audio_note`（原因，与 `/healthz` 的 `services.audio_note` 同源）；音频可用时另有 `audio_backend`（采集后端名，与 `/healthz` 的 `services.audio` 相同）、`audio_quality`（当前主机音频质量档位 `high`/`balanced`/`low`，与 `/api/settings` 同源；旧宿主不带） |
| `ping` | `t` | 应用层心跳，每 15 秒 |
| `pong` | `t`, `server_ms` | 对客户端 ping 的回应 |
| `access-requested` | `id` | 已登记免密请求，等待本机用户审批 |
| `quality` | `mode`, `format`, `fps` | 画质/帧率切换的确认 |
| `capture-stats` | `fps`, `target_fps`, `build_ms`, `active`, `state` | 每秒一次：主机实际发布帧率、目标帧率、单帧构建+编码耗时（EMA，毫秒）。客户端据此区分“屏幕没变化”和“主机编码不过来”。0.12.325 起同一行带 `active`（采集线程是否在采样）与 `state`（`live`/`idle`/`paused`/`stalled`/`unknown`，与 `/api/stats` 的 `pipeline.state` 同一套阈值）：观看端据此把「冻结在最后一帧」与「静止桌面」分开，旧核心不带这两个字段 |
| `codec` | `av1`, `wire`, `decoded`, `full`（可选） | 本地核心代理每秒最多一次的解码统计；`full=true` 表示线路只传 AV1 全帧 |
| `logs` | `action`, `tail`, `size`, `lines`, `enabled`, `directory`, `retention_days`, `current_bytes`, `file` | 诊断日志回复：`action=tail` 带最近日志文本（上限 256 KiB，截断时首行注明）与字节数；`action=info` 带目录、保留天数、当前文件大小和开关；`action=state` 回应 enable/disable |
| `error` | `code`, `message` | 错误 |

`welcome` 示例（真实屏幕）：

```json
{
  "type": "welcome",
  "session": "A3F-9K2-X7Q",
  "session_id": 1,
  "protocol": 1,
  "viewer_protocol": 1,
  "service": "moLink Core",
  "version": "0.8.0",
  "transport": "websocket",
  "transport_path": "direct",
  "tiles": {
    "codec": "deflate-bgra",
    "screen_w": 2880,
    "screen_h": 1920,
    "tile_w": 256,
    "tile_h": 256,
    "backend": "x11-shm",
    "synthetic": false
  },
  "input": true,
  "input_backend": "xtest",
  "input_relative": true,
  "clipboard": true,
  "clipboard_backend": "x11-selection",
  "clipboard_html": true
}
```

`backend` 取值：`x11-shm`、`x11`、`dxgi-duplication`、`gdi`、`secure-desktop`、
`synthetic`。`synthetic: true` 表示当前是合成测试帧，
不是真实屏幕。`codec` 反映当前帧实际使用的编码（`bgra`、`deflate-bgra`、`rgb24`、
`rgb565`、`deflate-rgb24` 或 `deflate-rgb565`）；`quality` 是当前画质预设
（`smooth`/`balanced`/`quality`/`raw`）；`input` 表示本机是否支持输入注入；
`clipboard` 表示本机是否支持剪贴板同步；`can_set_display_mode` 表示该采集后端
能否执行 `display-mode`（`secure-desktop`、`gdi`、X11 与合成帧均为 `false`）。
`input_relative` 表示该输入后端能注入**相对位移**（见 §4.3 的 `k:"rel"`）：Windows
`SendInput`、macOS `CGEvent`、X11 `XTestFakeRelativeMotionEvent` 为 `true`；Wayland
portal RemoteDesktop 只有绝对定位，为 `false`，观看端据此不提供指针锁定开关。
`clipboard_html` 表示该后端能读写富文本：X11 的 `text/html`、Windows 的 `HTML Format`
（CF_HTML 帧）、macOS 的 `public.html` 都是 `true`，观看端据此决定粘贴时是否带格式。

`synthetic` 只说画面不是真实桌面，不说为什么。宿主自己在启动时就知道原因——`--no-capture`、
macOS 缺「屏幕录制」授权、Wayland portal 拒绝——所以它把这句话随 `welcome.capture_note`
一起下发：字段只在采集不是原生那一层出现，内容与 `/healthz` 的 `services.capture_note`
同一份。页面在首帧看门狗到期时用它替换「可能已锁屏、未允许采集，或正忙」的猜测；
没有这个字段（原生采集或旧 core）时保留原文。客户端忽略未知字段，旧页面不受影响。

`transport` 与 `transport_path` 是两个正交的轴：前者是线路协议（`websocket`、
`quic`、`udp`、`tcp`），后者是数据通路（`direct` = 对端直接连到本 core，
`p2p` = ICE 打洞后的 UDP，`relay` = 目录中转）。因此一条“中继上的 QUIC 会话”
应当是 `transport_path=relay` + `transport=quic`，而不是一个新的混合取值。
UI 用两个独立标签分别显示。旧 core 没有 `transport_path`，其 `transport=relay`
表示通路、`transport=udp` 表示 P2P，客户端需要兼容这个旧含义。

QUIC 会话（`transport=quic`）在一条双向 QUIC 流上复用完全相同的 MOLK 包；
文本控制消息包在 `packet_type::control`（`0x7f`）里，鉴权仍是第一条 `hello`，
因为 QUIC 没有 URL 可以带 `?token=`。主机在 `--quic-port`（默认 `28420`）监听，
`/api/transports` 中 `quic.available=true` 时才对外宣告。

**客户端 → 服务端**

| type | 字段 | 说明 |
|---|---|---|
| `hello` | `token`, `session`（可选） | 鉴权；`session` 是上次 `welcome` 给的会话令牌，优先于验证码且不消耗次数 |
| `request-access` | `name`, `client` | 无验证码请求远程访问；需被控端开关开启 |
| `ping` | `t` | 客户端主动测延迟；服务端回 `pong` 并原样带回 `t` |
| `pong` | `t` | 回应服务端心跳 |
| `request-frame` | — | 请求一帧。服务端返回自上次以来所有未送达的帧；无变化时返回 0 瓦片帧 |
| `request-keyframe` | — | 请求下一个捕获帧标记为关键帧（客户端丢失基准时使用） |
| `viewer-frames` | `acked` | 已画帧确认：本端最新**画到屏幕上**的捕获序号。需在 `hello` 里声明 `frame_ack`；主机据此把推送时钟限制在“已发未画”的帧窗口内（见 §4.1.2 与 §4.4.2）。每秒最多十条，序号只增不减 |
| `capture-fps` | `fps` (1..60) | 调整主机的采集帧率（全局）；服务端回 `capture-fps` |
| `quality` | `mode`（`smooth`/`balanced`/`quality`/`ultra`/`lossless`/`raw`/`game`），可选 `fps` | 切换主机的编码预设（全局）；`fps` 独立调整采集帧率（与画质无关）。服务端回 `quality`，带实际生效的 `mode`、`format` 与 `fps` |
| `display` | `index` | 切换被控端显示器（全局）；服务端回 `display` 并发送新关键帧 |
| `display-mode` | `width`, `height` | 请求主机切换显示模式；仅当 `welcome.tiles.can_set_display_mode` 不为 `false` 时可用（目前仅 DXGI 采集）。成功回 `display-mode` 并发送关键帧；后端不支持回 `display_mode_unsupported`，驱动拒绝回 `display_mode_failed`，两秒内重复请求回 `display_mode_busy` |
| `input` | `events[]` | 指针/键盘事件；需要已鉴权，见 §4.3 |
| `logs` | `action`（`tail`/`info`/`enable`/`disable`），`lines`（可选，1..5000，默认 500） | 读取或开关被控端诊断日志；需要已鉴权。日志只写在本机，永不上传，且不含验证码、会话令牌、密码或剪贴板内容 |
| `bye` | — | 正常关闭 |

### 4.2.1 显示器选择

`welcome.displays` 的每一项包含 `index`、`name`、`x`、`y`、`width`、`height`、`primary`；`display_index` 是当前采集的显示器，默认主显示器（Windows 用 `MONITORINFOF_PRIMARY` 判定，X11 用 XRandR 的 primary 标志，而不是枚举顺序里的第一个）。客户端发送 `{"type":"display","index":N}` 后，服务端切换采集、按新显示器重算输入坐标，并发布关键帧。显示器列表是主机级共享的：一个会话切换会影响同一主机上的其他会话。

主机每秒重新枚举一次显示器。热插拔、改分辨率、旋转或主屏切换时，服务端向所有已鉴权会话发送一条扩展的 `display` 消息，客户端据此刷新 `displays` 并重新适配：

```json
{
  "type": "display",
  "index": 1,
  "width": 2560,
  "height": 1440,
  "primary": false,
  "reason": "hotplug",
  "displays": [
    {"index": 0, "name": "\\\\.\\DISPLAY1", "x": 0, "y": 0,
     "width": 1920, "height": 1080, "primary": true},
    {"index": 1, "name": "\\\\.\\DISPLAY2", "x": 1920, "y": 0,
     "width": 2560, "height": 1440, "primary": false}
  ]
}
```

`reason` 是 `hotplug`（增减显示器、重排或主屏切换）、`resize` 或 `rotate`。若当前采集的显示器被拔掉，服务端自动落到主屏，`index/width/height/primary` 描述新的采集目标。只带 `index` 的旧格式仍然合法（例如一个会话手动切屏时），老客户端可以忽略新增字段。

### 4.3 输入事件

```json
{
  "type": "input",
  "events": [
    {"k": "move", "x": 0.42, "y": 0.31},
    {"k": "rel", "dx": 0.01, "dy": -0.02},
    {"k": "button", "button": 1, "down": true},
    {"k": "button", "button": 1, "down": false},
    {"k": "wheel", "dx": 0, "dy": 1},
    {"k": "key", "code": "KeyA", "down": true},
    {"k": "key", "code": "KeyA", "down": false}
  ]
}
```

| 字段 | 说明 |
|---|---|
| `k` | `move` / `rel` / `button` / `wheel` / `key` / `text` |
| `x`, `y` | 归一化到 `[0,1]` 的屏幕坐标；越界事件被拒绝 |
| `dx`, `dy`（`rel`） | 相对位移，同样归一化到**采集画面**（`1.0` = 整幅宽/高），可为负；宿主按自己采集的那块屏换算成像素/点，单条事件上限 ±4096 单位 |
| `button` | 1 左、2 中、3 右、4 后退、5 前进（宿主映射到 X11 8/9 或 Windows XBUTTON1/2） |
| `dx`, `dy` | 滚轮格数，可为小数；`dy > 0` 向下滚动。宿主按 0.5 格四舍五入，余数累积到下一次 |
| `code` | 浏览器 `KeyboardEvent.code`，如 `KeyA`、`Digit1`、`ArrowLeft`、`ShiftLeft` |
| `text` | UTF-8 文本，1–4096 字节（`k:"text"`，用于输入法上屏与移动端虚拟键盘） |
| `down` | 按下/抬起，默认 `true` |
| `caps`, `num` | 观看端自己的 CapsLock / NumLock 状态（`true` 开、`false` 关）；可选，缺省表示客户端读不到自己的键盘状态，宿主保持原行为 |

- 单条消息最多 64 个事件。
- `events` 缺失时，消息顶层对象本身按一个事件解析。
- `key` 按**物理键位**注入：Windows 用扫描码（`KEYEVENTF_SCANCODE`），X11 用
  `evdev + 8` 的 X keycode。宿主布局只决定该键位输出什么字符，不改变键位本身。
  设置环境变量 `MOLINK_KEYMAP=layout` 可退回按宿主当前布局查字符的旧行为。
- 超过 4096 字节的输入法上屏文本由客户端**分片**成多条 `text` 事件；服务端不接收
  单条超限消息。
- 组合键由客户端分别发送修饰键与主键的按下/抬起，X 服务器负责产生大写与符号。
- `rel` 是**位移**不是坐标：观看端锁住指针（pointer lock）时指针停在页面边缘，页面只知道移动了
  多少，所以它上报的是占整幅画面的比例。X11 用 `XTestFakeRelativeMotionEvent`、Windows 用
  `SendInput` 的 `MOUSEEVENTF_MOVE`（宿主自己的指针速度与「提高指针精确度」照常生效，和真实
  鼠标一致）、macOS 用 `CGEvent` 并在事件里写入 `deltaX`/`deltaY`。后端没有相对注入能力
  （Wayland portal RemoteDesktop 只有绝对定位）时，`welcome.input_relative` 是 `false`，
  `rel` 事件得到 `input_unavailable` 而不是被静默丢弃。单条事件的换算结果被截断在 ±4096
  单位内，一次消息最多移动这么多，避免一个坏客户端把宿主指针瞬移过整面墙的屏幕。
- **不足一像素的位移要累计，不能按条四舍五入**：画面被画得比宿主屏幕大时（手机看小屏宿主、
  三倍放大的窗口），渲染器的一像素只是宿主的一小部分像素，一条 `rel` 换算后是 0.33 px。
  按条 `lround` 会把这整段手势都舍成 0——按住鼠标慢慢移动，远端指针一动不动。宿主因此在
  注入器里保留小数余量（`relative_carry`，`input/display_rect.h`），把「这一步 + 上一步剩下的
  零头」四舍五入后注入，余量留到下一次；任何时刻误差都在半像素以内。绝对定位（`move`）与
  `release_all` 会清掉余量：指针是被放到某处的，之前的零头属于它已经离开的位置。验收脚本
  在锁定期间用「画面宽 3840、宿主宽 1280」跑同一段位移，判据是宿主位移等于累计后的预期
  （本机实测 `moved +26/+27 px for +26/+26 expected`；改动前同一段位移宿主只走了 `+0/+0`）。
- **页面侧的锁指针**：`welcome.input_relative` 为 `true` 时，操作菜单里出现「锁定指针」，
  点击即对画面 `requestPointerLock()`。锁定后页面按 `movementX/movementY` 除以**画面矩形**
  （`canvas` 的 `getBoundingClientRect()`，与绝对坐标用的是同一个矩形）得到比例，一帧合并成
  一条 `rel`；`clientX/clientY` 此时停在窗口边缘，一律不再发 `move`，按键只发 `button`
  不带位置，否则宿主指针会被拖到边缘。锁定时本地指针由浏览器隐藏，远端光标按宿主下发的
  `cursor-position` 画在画面上，`Esc` 退出（浏览器行为）并释放仍按着的按键。开关只在
  `input_relative` 为 `true` 的宿主上出现，Wayland 不会让用户点了才发现没有。
- **锁定不吞键盘、滚轮和按键**：锁只改变指针的语义，`key` 照常下发（不带坐标，宿主键盘照常收到），
  滚轮只发整档 `wheel`（`dx`/`dy`，同样不带坐标），宿主按档投成按钮 4/5/6/7；`button` 也照常下发
  （`down`），按下与抬起各一条、同样不带坐标——锁定期间宿主指针停在窗口边缘，带坐标会把远端指针
  拽过去。左、中、右三个键都要过：右键开远端应用的上下文菜单，中键是远端浏览器的新标签/粘贴，
  只验左键会让「另两个键被当成左键发出去」的页面通过。锁定期间浏览器只为**主键**派发
  `pointerdown`/`pointerup`，中键与右键只剩 `mousedown`/`mouseup`（0.12.358 实测：左键有
  `pointerdown 0`，中键和右键一个指针事件都没有），所以页面按 `button !== 0` 把这两个键交给鼠标
  事件那条路、并 `preventDefault()` 掉浏览器自己的默认动作（中键自动滚动、右键原生菜单），主键仍走
  指针事件——一次按下只发一条消息。验收脚本 `tools/pointerlock_probe.py`
  在锁定期间真的按一个键、依次点左/中/右键、拖一次（按下、
  带键移动几步、抬起）、滚两档、再按住 Shift 和 Ctrl 各点一下，并从 X 服务器回读七件事：
  `XQueryKeymap` 看键是否被宿主按住又松开、
  根窗口的 `ButtonPress` 看滚轮档数是否到宿主、同一个根窗口的 `ButtonPress`/`ButtonRelease` 看点
  击是否按下又抬起（只按不抬就是宿主桌面上一个按死的键）、每个键的按下与抬起必须是它自己的按钮号
  （按钮 3 的点击到宿主仍是按钮 3）、`XQueryPointer` 的按钮掩码看在拖拽的每
  一步之间宿主是否一直按着按钮 1 并在抬起后放开（中间掉键的拖拽在桌面上只是点了一下）、拖拽位移是
  否等于它实际下发的步数、`cursor-position` 的落点是否与 `XQueryPointer` 读到的指针位置一致（两条
  不同路径的同一个落点）、修饰键点击的 `ButtonPress` 事件 `state` 掩码里是否带着 `ShiftMask` /
  `ControlMask`（`button` 消息本身没有修饰位：键若没在按钮之前到达宿主，桌面上就是一次普通点击，
  范围选择塌成单选，而页面里怎么点都正常）。`show_remote_cursor` 关闭（默认）时宿主不发 `cursor-position`，脚本会
  显式打开它。拖拽的按下与移动都下发在指针当前所在的坐标上：锁定期间页面不看坐标，换一个坐标会让
  渲染器把它当成一次位移，宿主指针在按下的那一刻就跳一下。
- **锁定瞬间浏览器补的那次位移不下发**：Chrome 把指针交给页面时会把它挪到锁定元素中心，
  并把这段距离作为一次 `movementX/movementY` 随锁定后的第一条移动交给页面（本机实测
  -138×+30 px，随点击位置变化）。这是渲染器行为不是手感，转发出去就是「一点锁远端指针先跳一下」。
  页面在 `requestPointerLock()` 之前武装闸门（`LockStartGate`，`lib/pointer.ts`）：锁定后的
  第一条 `pointermove` 整条丢弃（不能等 `pointerlockchange` 再武装——实测那次移位的事件
  比该事件更早到），之后的移动照常累计成 `rel`。验收脚本 `tools/pointerlock_probe.py`
  在锁定成立、浏览器的居中补位落定后记一次宿主指针，把预热移动跑完后再读一次，判据是两次读数相同（Windows 上 Chrome 会在锁定时把系统指针挪到画面中心，以这次补位之后的读数为起点，才不会把浏览器自身的挪动算成转发）
  （本机实测宿主 `(320,160) -> (320,160)`，改动前 `-> (128,202)`，即 `-192/+42 px` 被转发）；
  报告里单列一行 `lock warp`。
  同一套判据在 Windows 宿主上跑：注入仍是 `SendInput`，回读换成 `GetCursorPos`（指针位置）、
  `GetAsyncKeyState`（按键与按钮是否按着）、`WH_MOUSE_LL` 低级鼠标钩子（按钮按下/抬起，滚轮
  按 `WM_MOUSEWHEEL` 的正负合成为按钮 4/5 的一次按下），钩子回调那一刻采样到的 Shift/Ctrl
  由 `windows_state_mask()` 换算成同一组 X 掩码位（`ShiftMask` / `ControlMask`），所以
  `Shift`/`Ctrl` + 点击的判据在两端是同一条。Windows 上相对位移会过一遍指针加速曲线，
  `tools/pointerlock_probe.py` 与 `tools/functional_suite.py` 的 10% 步进检查都在运行时把曲线
  临时压平（并在结束时恢复原设置），否则「宿主位移是否等于下发位移」这条判据会因为
  加速而假红；压平失败时脚本打印警告并照旧执行，报告反映的就是当次曲线下的数字。
  `tools/pointerlock_probe.py --host-self-check`
  先不启 core、不启 Chrome，单独打印一次指针位置、键码和按钮状态：读取器坏了与指针锁没拿到
  是两回事，前者不该被报成后者。
- 观看端在锁键状态变化后的第一个按键上带 `caps`/`num`（浏览器用
  `KeyboardEvent.getModifierState` 读自己的键盘）。宿主据此把 CapsLock/NumLock
  拨到与观看端一致，并在会话不再持有输入时恢复成接入前的状态；观看端自己按
  CapsLock/NumLock 键时恢复基线作废，宿主停在用户切换后的状态。不带这两个字段
  的客户端保持旧行为：小键盘键在宿主 NumLock 关闭时按数字注入。
- **按的是锁键本身时，宿主不对该锁做前置对齐**：浏览器在 CapsLock/NumLock 的
  `keydown` 上已经报出切换**之后**的状态，再对齐一次就等于连按两下，宿主会停
  在与观看端相反的状态（0.12.331 的实际行为：观看端说大写，宿主打完锁键是小
  写）。另一个锁仍按上报值对齐；锁键的 `keyup` 不做任何对齐。宿主执行完该键后
  以读回的真实状态作为新基线，断开时不回拨。
- **只认真实键盘事件**：`caps`/`num` 取自浏览器真正派发的按键（`isTrusted`）。
  页面合成的按键（例如壳的按键条用 `new KeyboardEvent` 造出来的按下/抬起）里的
  `getModifierState` 只反映构造参数，默认两个锁都是关，把它当状态上报会让宿主以
  为观看端两个锁都关掉、把宿主的锁清掉；这类事件因此不带 `caps`/`num`。
- 一条批量消息里某个事件被拒绝时，后续事件仍会执行：后续的 `down:false`
  不会因为前面一个不认识的键码而丢失。
- 会话断开且还有其它已鉴权会话时，只释放该会话自己按下过的键；没有其它会话时
  释放全部按键与按钮。超过 360 秒没有收到 key-up 的修饰键由 10 秒一次的扫描强制释放。
- 输入不可用时返回 `not_implemented`。

### 4.4 光标

X11 的屏幕抓取**不包含鼠标光标**，服务端单独发送形状与位置：

```json
{"type":"cursor","serial":300,"w":48,"h":48,"hotspotX":7,"hotspotY":7,
 "rgba":"<base64>"}
{"type":"cursor-position","x":1617,"y":1006,"visible":true}
```

| 字段 | 说明 |
|---|---|
| `serial` | 光标形状序号；序号变化时才重发 `cursor` |
| `w`, `h` | 光标像素尺寸 |
| `hotspotX`, `hotspotY` | 热点（光标坐标对应的像素） |
| `rgba` | `w*h*4` 字节的 RGBA（非预乘），base64 |
| `x`, `y` | 指针在屏幕坐标系中的位置 |
| `visible` | 为 false 时客户端应隐藏光标 |

- 两条消息随 `request-frame` 的响应发送；形状只在变化时发送。
- 客户端在控制模式开启时通常隐藏该覆盖层，改由本地光标指示位置。

### 4.5 剪贴板

**客户端 → 服务端**

```json
{"type":"clipboard","action":"set","text":"hello","html":"<b>hello</b>"}
{"type":"clipboard","action":"get"}
```

**服务端 → 客户端**

```json
{"type":"clipboard","text":"hello from the remote machine","html":"<p>hello from the remote machine</p>"}
```

- 支持文本与可选的富文本（`text/html`）：文本单条上限 192 KiB，
  `html` 上限 512 KiB。`html` 只在所有者同时提供了该格式时出现，客户端必须能只靠
  `text` 粘贴。
- `set` 让服务端接管宿主的本机剪贴板：X11 取得 CLIPBOARD 所有权，Windows 在
  `EmptyClipboard` 之后写入 `CF_UNICODETEXT` 与（带 `html` 时）`HTML Format`，本地
  应用随后粘贴即可得到该文本；带 `html` 时富文本编辑器粘贴保留格式，普通编辑器仍拿
  到纯文本。后端不支持富文本时丢弃 `html`、只保留文本。
- `get` 异步请求当前所有者：X11 上先取 UTF8_STRING 再取 `text/html`（两次往返、同一
  转移队列），Windows 上打开一次剪贴板同时读 `CF_UNICODETEXT` 与 `HTML Format`，
  两种格式必定属于同一次复制。没有所有者或超时返回空字符串，`html` 为空时不下发该
  字段。宿主支持富文本时 `welcome.clipboard_html` 为 `true`，页面据此决定是否请求/
  写入 HTML。
- Windows 的 `HTML Format` 是带字节偏移头部的帧式文档（`Version` / `StartHTML` /
  `EndHTML` / `StartFragment` / `EndFragment`），服务端负责组帧与解帧：写出的头部
  用十位定点偏移（Word/Chrome 同款），读入时接受无补零、无 `Version` 行、偏移越界
  等现实写法，取不到片段就退回整篇文档。macOS 的 `public.html` 直接是一段片段，读到
  CF_HTML 帧时用同一个 codec 解帧。
- 剪贴板不可用时返回 `not_implemented`。

**服务端 → 客户端（本地复制推送）**

```json
{"type":"clipboard-sync","text":"hello","hash":"8f2c1d9a","chain":"DEVICE","html":"<p>hello</p>"}
```

- 宿主本地复制的文本走 `clipboard-sync`，三条路径同源同格式：剪贴板变化监视、
  会话连接/切换标签快照、兜底轮询。所有者同时提供了 `text/html` 时一并带 `html`
  （上限 512 KiB，超限只发文本）；`html` 只描述同一个 `text`，两次读到的内容不一致
  （期间有人又复制了）时不带。
- 下发这一侧也有可读的总数，在 `/api/stats` 的 `clipboard` 块里：`announced`（在这里
  发生并向下发过的本机复制份数）、`announced_rich`（其中带 `html` 的份数）、
  `announced_unrouted`（下发时没有任何可投的观看端的份数）。按份计不按观众计，
  广播给三个观众仍是一。「可投」按路由规则算：声明了 `clipboard` 通道、已认证、且
  最近有输入活动的会话；所以一个只连着、一直没操作过的观看端也算「没有可投」，
  通道关闭和根本没人连着同样计在这里。日志 `clipboard.announce` 带同一组事实
  （`viewers`、`active`、`reason`），并用 `source=watch|poll` 标出是哪条路径发现的
  这次复制——变化监视与兜底轮询共用同一段下发代码，一次复制不会被数两次。
- 观看端把两种格式写进同一个本机剪贴板条目（`ClipboardItem` 的 `text/html` +
  `text/plain`）：富文本编辑器粘贴保留格式，普通编辑器仍拿到纯文本。页面没有
  `ClipboardItem`、或宿主壳只有单个文本槽（Android）时只写文本，粘贴不失败。
- 旧观看端忽略未知字段，`html` 缺失或为空都照常按纯文本处理。

**远端图片剪贴板（`clipboard-sync.image`）**

```json
{"type":"clipboard-sync","files":[{"id":3,"name":"clip.png","size":73412}],
 "image":{"id":3,"name":"clip.png","size":73412,"hash":"9a1f…"}}
```

- `image` 是指向 `files` 之一的提示，不是独立载荷：`id`/`name`/`size` 必须与那一条完全
  一致，客户端不认就对整条按普通文件列表处理（旧客户端本来就忽略这个字段）。图片
  从不被挂载或当文件写入，观看端按 `clipboard-pull` 分块取回 PNG，再交给自己的
  **图片**写入器；同一次复制里的文本随公告的 `text` 一起写进同一个剪贴板条目。
- 有本机核心的页面（本地模式）：PNG 落在本机核心的暂存里，由
  `/api/clipboard-image-apply` 写进系统图片剪贴板，核心自己记回声标记。
- **没有本机核心的页面**（远程浏览器）：暂存接口属于宿主，用它只会写宿主的剪贴板，
  所以 PNG 留在页面内存里，凑齐后用 `navigator.clipboard.write` 写 `image/png` +
  `text/plain` 一个 `ClipboardItem`。这条路要求安全上下文（https 或 localhost）与
  `ClipboardItem`；不满足时页面不启用这条通道（文件面板照常可存图），满足了但写入
  被拒（Chrome 在标签页不在前台时拒绝）时报 `remote_clipboard_browser_denied`，不会
  静默失败。字节顺序按偏移严格递增，出现空洞、重叠、超出公告大小或 PNG 头不对时整次
  拉取失败，不会粘出一张坏图。

**客户端 → 服务端（观看端本地复制上行）**

```json
{"type":"clipboard-sync","text":"hello","html":"<p>hello</p>","hash":"8f2c1d9a","chain":""}
```

- 观看端本机剪贴板的 `text/html` 与 `text` 一起上行：宿主在一次剪贴板更新里写入两种
  格式（X11 的 CLIPBOARD、Windows 的 `HTML Format`、macOS 的 `public.html`），再把同一个
  `html` 转发给其它会话。`text` 仍是这次复制的身份——`hash`、`chain`、每会话回声表和
  本地写入抑制都按它计算；只改格式、文本相同的复制会再发一次，但可能被回声窗口吸收。
- `html` 为空、超过 512 KiB，或宿主后端不支持富文本时只写文本，整次同步照常生效；
  丢弃原因写进 `clipboard.sync.html_dropped` 日志（`reason=too_large` 或
  `no_rich_text`）。观看端只在 `welcome.clipboard_html` 为 `true` 时才带这个字段。
- 这条上行路的结果有总数，在 `/api/stats` 的 `clipboard` 块里：`applied`（写进本机
  剪贴板的份数，`clipboard` 消息的 `set` 与 `clipboard-sync` 都计入）、`applied_rich`
  （其中带 `html` 的份数）、`html_dropped_too_large` / `html_dropped_no_rich_text`
  （格式被丢、文本仍落地的份数），以及 `available`、`backend`、`rich_text`、`disabled`。
  计数是进程级累计值，不随会话结束清零；「粘贴丢了格式」因此能一眼分成三种情况：
  没到（`applied` 不动）、到了但只有纯文本（`applied` 加、`applied_rich` 不加、对应
  `html_dropped_*` 加一）、以及到了且带格式（两个都加）。
- 控制端的「运行统计」卡把这组数字印成一行：`3 份 · 1 份带格式`，悬停给出两种丢弃
  各自的份数；后端不支持富文本时只印份数并在提示里说明，没有剪贴板后端或通道被关掉
  时印「未启用」。旧核心没有这个块，卡片就不显示这一行（不是显示 0）。
- 下发的三个数字在卡片上单列一行「剪贴板下发」：`2 份 · 1 份带格式`，悬停写清其中
  多少份没有投给任何活跃观看端。0.12.343 起核心才回报这三个字段，更早的核心只回
  上行那一组，卡片就把这一行隐藏，而不是印一个会被读成「从没复制过」的 0。
  截图见 `docs/screenshots/host-stats-clipboard-0.12.344.png`。
- 图片另有一组总数，因为它走的路不同（一条虚拟文件，按 `clipboard-pull` 拉取）：
  `images_announced`（这里复制的图片份数）、`images_with_text`（其中与文本同一份复制
  的份数）、`images_unrouted`（没有任何观看端拉取的份数）、
  `images_dropped_too_large`（超过 `kClipboardImageMaxBytes`、一份都没发出去的份数）。
  「连着但不会拉」与「没人连着」在这里都落进 `images_unrouted`，所以
  `announced` 看起来健康、图片却始终不出现时，这一组数字就是解释。0.12.350 起回报，
  卡片上单独一行「剪贴板图片」：`3 张 · 1 张带文本`，悬停给出未投出与超限的份数；
  更早的核心不带这四个字段，卡片隐藏该行。
- 页面读带格式的剪贴板只能走 `navigator.clipboard.read()`，浏览器把它绑在
  `clipboard-read` 权限上（Chrome 还要求用户手势）。所以自动轮询只在权限查询已经是
  `granted` 时读 `html`，否则只发文本；工具栏的“发送到远端”是一次真实点击，会直接
  尝试并可能在那时获得授权。读不到富文本时粘贴仍可用，只是没有格式。

**服务端 → 客户端（观看端复制的回执）**

```json
{"type":"clipboard","action":"applied","text_bytes":5,"html_bytes":31}
{"type":"clipboard","action":"applied","text_bytes":16,"html_bytes":0,"html_dropped":"too_large"}
```

- 只在观看端于 hello 里声明 `capabilities.clipboard.ack`（旧式平铺写法
  `clipboard_ack`）时发送，每次成功的上行复制一条。原因是 `applied` 挂在 `clipboard`
  这个消息类型上，而所有旧客户端都把它整条读成「远端剪贴板当前值」——不声明就收不到，
  旧客户端的本机剪贴板不会被一条回执写成空串。
- 字段是这次复制本身的结果，不是累计数：`text_bytes` 写进宿主剪贴板的文本字节数、
  `html_bytes` 落地的格式字节数（被丢弃时为 0），`html_dropped` 只在格式被丢时出现，
  取值与 `/api/stats` 的计数同一套词汇（`too_large` / `no_rich_text`）。回声被抑制的
  复制、没有剪贴板后端的宿主都不发回执——那两种情况下本机剪贴板并没有被写。
- `welcome.viewer_capabilities.clipboard_ack` 回报宿主实际登记的位，页面据此知道自己
  会不会收到回执，而不是假设。日志 `clipboard.sync.ack` 记录同一条事实（`text_bytes`、
  `html_bytes`、`html_dropped`），内容本身不进日志。

### 4.6 帧送达与关键帧

- 帧包按会话独立编号（包头的 `seq`），每个响应至少包含一个帧包。
- **0 瓦片帧**表示"当前没有变化"，仍推进包序号，客户端不应重绘。
- 服务端保证：只要客户端收到过关键帧，之后收到的增量帧都是**按序**的；抓屏侧
  保留最近 120 帧 / 128 MiB 的历史，落后时逐帧补发。
- 历史被挤出或落后超过 60 帧时，服务端请求关键帧并发送 0 瓦片帧占位，直到关键帧
  到达。抓屏侧每 30 秒也会主动产生一次关键帧。
- 客户端在收到首个关键帧之前不应绘制任何增量帧。

### 4.7 错误码

| code | 含义 |
|---|---|
| `unauthorized` | 令牌缺失或错误 |
| `bad_json` | 控制消息不是 JSON 对象 |
| `unknown_type` | 不支持的控制消息类型 |
| `not_implemented` | 功能不可用（本机没有输入注入能力） |
| `bad_input` | 输入事件字段缺失或越界 |
| `bad_clipboard` | `action` 不是 `set`/`get` |
| `clipboard_too_large` | 剪贴板文本超过 192 KiB，或 `html` 超过 512 KiB |
| `bad_packet` | 二进制消息不是合法 MOLK 包 |
| `frame_build_failed` | 服务端构造帧失败 |
| `send_failed` | 帧入队失败 |
| `unexpected_packet` | 该方向不接受此包类型 |

### 4.7.1 关闭码

服务端在 WebSocket close 帧里带的数值码；`reason` 只供人读，客户端**不得**按它分叉
（旧实现比字符串 `"ICE path failed"`，改一次文案就静默关掉了回退）。

| code | 含义 | 客户端行为 |
|---|---|---|
| `1000` | 正常结束 | 不再重连 |
| `1001` | 空闲回收（`reason="idle timeout"`） | 按常规重连 |
| `1008` | 鉴权 / 协议窗口 / 主机策略拒绝 | 不重连，显示原因 |
| `4001` | P2P（ICE）通路失效 | 同靶机改用固定中继重连一次 |

`4001` 在 4000–4999 的应用私有段内。旧主机会把同一情况发成 `1001` 加
`reason="ICE path failed"`，客户端保留这条文本兜底一版。

### 4.8 保活与回收

| 参数 | 值 | 行为 |
|---|---:|---|
| 心跳间隔 | 15 s | 服务端发 `ping`；客户端应回 `pong` |
| 鉴权超时 | 5 s | 未 hello 的连接以 `1008` 关闭 |
| 空闲回收 | 5 min | 无任何消息的连接以 `1001 "idle timeout"` 关闭 |

### 4.9 聊天、文件与音频

以下消息都要求会话已鉴权（hello 成功或初始 token 有效）。

**聊天**

- 客户端 → 核心：`{"type":"chat","action":"send","text":"..."}`（1–4096 字节）
- 核心 → 所有会话与主机 UI：`{"type":"chat","action":"message","id":N,"from":"remote|host","sender_name":"机器名","sender_id":"设备ID","sender_session":N,"text":"...","ts":epoch_ms}`
- 客户端请求历史：`{"type":"chat","action":"history"}` → `{"type":"chat","action":"history","messages":[...]}`
- 主机 UI 通过 `GET /api/chat?since=N` 轮询、`POST /api/chat?text=...` 回复（仅回环）。
- 发送者身份来自 `hello` 的可选 `name` / `device_id`；没有设备 ID 的浏览器按来源 IP
  标注。`sender_session` 是主机侧会话号，客户端用它把“自己发的”消息右对齐。

**文件传输**

- 上传：`{"type":"file","action":"offer","name":"a.txt","size":123}` →
  `{"type":"file","action":"accept","id":N,"chunk":262144,"dir":"..."}`；随后用包类型
  `0x12` 按 offset 顺序发送数据，最后 `{"action":"complete","id":N}` →
  `{"action":"done","id":N,"path":"..."}`。文件保存在远程主机的下载根目录下、
  每次传输一个子目录：`<download_root>/<远端设备 ID>/<YYYY-MM-DD>/`。
  下载根默认是 `~/moLink`（Windows 为 `%USERPROFILE%\moLink`），可在设置里改。
- 目录结构：`offer` 的 `name` 可以是 `/` 分隔的相对路径（`photos/a.jpg`），可选的
  `dest` 指定目标目录（缺省 = 主机的 `~/moLink`）；宿主在目标目录下创建相对父目录。
  空目录单独发送 `{"type":"file","action":"mkdir","path":"photos/empty","dest":"..."}`
  → `{"type":"file","action":"mkdir","ok":true,"path":"photos/empty"}`。
  `name`/`path` 都必须是相对路径：绝对路径、盘符、`..` 与 Windows 保留设备名会被拒绝。
- 浏览：`{"action":"browse","path":""}` → `{"action":"listing","path":"...","root":"...","entries":[{"name":"a","dir":false,"size":1,"mtime":0}]}`；
  空路径表示主目录，路径被限制在主目录内（含符号链接解析）。
- 下载：`{"action":"request","path":"..."}` → `{"action":"sending","id":N,"name":"a","size":123}`；
  每收到一块后发送 `{"action":"pull","id":N}` 拉取下一块，核心用 `0x12` 回传，最后
  `{"action":"eof","id":N}`。分块 256 KiB。
- 远程剪贴板：`{"type":"clipboard","action":"files"}` 查询当前文件列表；主机剪贴板变化时核心
  主动推送 `{"type":"clipboard","action":"files","files":[{"name","path","size"}]}`。
  `{"type":"file","action":"clipboard-set","paths":[...]}` 把远程文件放进主机剪贴板
  （Windows `CF_HDROP`，X11 为 `text/uri-list` / `x-special/gnome-copied-files`），
  回复 `{"type":"file","action":"clipboard","ok":true,"count":N}`。
- 本机 UI 的自动文件剪贴板：`GET /api/clipboard-files` 返回本机剪贴板文件快照
  （`{"version":N,"files":[{"id","name","size"}]}`，仅回环）；`GET /api/clipboard-file?id=`
  返回内容。id 是不透明哈希，文件不在当前剪贴板时返回 404。页面把文件按上面的上传
  流程传到远端后，再发 `clipboard-set`，因此远端（包括启用剪贴板重定向的 RDP 客户端）
  可以直接粘贴。端到端同步只在本机壳层/本机浏览器可用。
- 虚拟文件流（Windows 主机，RDP 式粘贴）：客户端在 `hello` 里声明
  `"clipboard_stream": true`，主机在 `welcome` 里回 `"clipboard_stream": true`
  （双方都支持才为真）。之后：
  1. 客户端只发 `{"type":"file","action":"clipboard-offer","files":[...]}`，不上传字节；
  2. 主机在用户真正粘贴时发
     `{"type":"file","action":"fetch","id":N,"index":I,"name":"a.txt","offset":O,"length":L}`；
  3. 客户端用 `GET /api/clipboard-file?id=..&offset=..&length=..`（仅回环）读取本机
     剪贴板文件的该范围，再用 `0x17` 回复：成功时错误码为 0，字节紧跟在 16 字节头后；
     文件已不在剪贴板时错误码为 1。
  主机按 64 KiB 一块读取，单块 10 s、一次 `Read` 共 60 s 预算。成功路径上主机不再把
  文件写进 `~/moLink`，Explorer 直接把内容写进用户选择的目标目录，并显示复制进度。
  未声明该能力（或 `MOLINK_CLIPBOARD_STREAM=0`）时退回上面的整文件上传路径。
  `clipboard-file` 的 `offset`/`length` 可省略；省略时行为与旧版一致（整个文件）。

- 远端文件 → 本机剪贴板（id 拉取，含嵌套 RDP）：

  主机在 `welcome` 里用 `"clipboard_pull": true` 表示支持。主机文件剪贴板变化时向每个
  已鉴权会话推送：

  ```json
  {"type":"clipboard-sync","files":[{"id":1,"name":"a.txt","size":123,"path":"..."}]}
  ```

  `id` 是会话内唯一、1 起算的序号；`path` 只给浏览器/文件面板做降级下载用，新客户端
  不需要它，也不会把它当下载依据。客户端逐块请求：

  ```json
  {"type":"file","action":"clipboard-pull","id":1,"offset":0,"length":262144}
  ```

  主机**每次拉取都重新枚举**当前文件剪贴板（CF_HDROP / text/uri-list），按 `id-1`
  取序号；因此 mstsc 重定向产生又替换掉的临时文件总能取到最新的一份。回复用 `0x18`：

  | 字段 | 长度 | 说明 |
  |---|---:|---|
  | `id` | 4 | 请求里的文件 id |
  | `status` | 4 | `0` 成功；`1` 读取失败；`2` 剪贴板已变化/文件已消失 |
  | `offset` | 8 | 本次回复的起始偏移 |
  | 字节 | N | `min(length, size-offset, 256 KiB)` |

  状态 `2` 表示主机重新枚举后数量、该序号的文件名或大小与告知客户端的不一致，或者
  文件已经不在了（内层 RDP 会话关闭、剪贴板被文本替换）。客户端必须报错并且**不能**
  生成半截文件。主机按数量上限 8 个文件截断 id 列表（每项只是元数据，不设单文件
  上限）；具体怎么取由客户端决定：

  - **虚拟粘贴（Linux，推荐）**：本机核心用 FUSE 把文件挂成
    `~/.cache/molink/clip/<代次>/` 下的只读目录，剪贴板里放的是挂载点路径。
    复制时零流量；本机文件管理器真正粘贴时才由核心按 `clipboard-pull` 分块拉取并写回
    `read()`，因此显示的是文件管理器自己的复制进度框。剪贴板换成文本、新公告、会话
    断开或桥接 WebSocket 关闭时立即卸载并清理目录；进行中的读取返回 `EIO`。
  - **自动下载回退（无 FUSE）**：上限 8 个文件 / 单文件 64 MiB / 合计 256 MiB。
    超过上限时**不传输任何字节**，只在本机 UI 提示，由用户点“取出”后再下载（后台
    分块 + 进度 + 取消）。
  - 文件面板/显式“取出”路径最多 8 个文件、单文件 4 GiB、合计 8 GiB。

  嵌套 RDP 探测：Windows 主机检查剪贴板 owner 是否为 `mstsc.exe`/`msrdc.exe`，或
  CF_HDROP 路径是否位于 RDP 重定向临时目录。命中时 `welcome.clipboard_nested_rdp=true`
  仅作为 UI 标记，**不再**关闭 `clipboard_lazy`/`clipboard_stream`：主机 `request_files`
  时先取 `OleGetClipboard` 的 `FileGroupDescriptorW` + `FileContents`，
  内层 RDP 复制出来的文件以虚拟流形式直接按 `(id, offset, length)` 读出，宿主磁盘
  不产生副本；只有数据对象没有 `FileContents` 时才退回 CF_HDROP 路径。反向（客户端
  → 内层 RDP 粘贴）默认仍用“先落盘再 CF_HDROP”（`MOLINK_RDP_STREAM_PUSH=1` 可强制
  尝试数据对象流）。旧主机会回 `{"ok":false,"compat":true}`，新客户端只提示，不切换模式。

**音频**

- 客户端 → 核心：`{"type":"audio","action":"start"}` / `{"type":"audio","action":"stop"}`；
  start 回复 `{"type":"audio","action":"started","sample_rate":48000,"channels":2,"bits":16,"codec":"opus"}`。
- welcome 中 `audio` 表示能力，`audio_format` 给出 `sample_rate` / `channels` / `bits` / `codec`。
  音频可用时 welcome 另带 `audio_quality`（当前档位，0.12.483 起）。
  包类型 `0x13` 携带裸音频：`codec=pcm` 时是交错 16-bit PCM，`codec=opus` 时是
  20 ms 一个的 Opus 包（`audio_format.frame_ms=20`，`bitrate` 为编码目标）。
- **Opus 协商**：客户端在 hello 里声明 `capabilities.audio.opus=true`（或扁平
  `audio_opus=true`）表示能用 WebCodecs `AudioDecoder` 解码；宿主只有在自己的
  libopus 可用、且当前采样率/声道是 Opus 能表示的组合时才回 `codec=opus`，否则
  照旧发 PCM。老客户端什么都不发，因此行为不变。
- 静音门重开或音质档变化时，宿主先发一条 `{"type":"audio","action":"resume",
  "rate":..,"channels":..,"codec":"opus","quality":"high|balanced|low"}` 再发第一个包
  （`quality` 自 0.12.483 起带上，旧宿主不带）；包上的 resume 标志与
  这条消息等价。客户端按 `codec` 换播放器（PCM→AudioBuffer，Opus→`AudioDecoder`）。
- 采集后端：Windows WASAPI 渲染回环、Linux PulseAudio/PipeWire monitor；macOS
  仍是空实现（`audio=false`）。

**语音通话（不含视频）**

- 客户端发起：`{"type":"call","action":"invite"}`；核心回推事件
  `{"type":"call","action":"ringing|accepted|declined|ended|audio_error","host_microphone":bool,"started_ms":epoch_ms}`。
- 主机端通过 `GET /api/call` 轮询状态（`idle|ringing|active`），用
  `POST /api/call?action=accept|decline|end` 接听/拒绝/挂断（仅回环）。
- 客户端挂断：`{"type":"call","action":"hangup"}`。
- 通话音频使用包类型 `0x14`，载荷为 48 kHz 单声道 little-endian 16-bit PCM；
  客户端发麦克风，主机发本机麦克风。welcome 的 `call` 表示该主机是否支持通话。
  当前实现为 Windows WASAPI；其他平台 `call=false`。

---

## 5. HTTP 接口

核心监听 `0.0.0.0:28418`，但 `allow_remote_access` 默认关闭：非回环 TCP 连接在 HTTP 解析前立即关闭，已有远程 WebSocket 也会断开。打开该设置后立即生效，无需重启；显式 `--host 127.0.0.1` 则真正只绑定本机。非回环浏览器还需要 `allow_web_client`，且必须通过授权码登录。

| 方法 | 路径 | 鉴权 | 说明 |
|---|---|---|---|
| GET | `/healthz` | 否 | 健康检查，含 `service: "moLink Core"` 与 `services`（`capture`/`input`/`clipboard`/`audio` 本次启动选中的后端，未启动为 `none`；`services.clipboard_note` 说明剪贴板实际可达范围（Wayland 的 X11 选择区桥接），或者不可用的原因（`--no-clipboard` 启动、后端没能起来时的原始错误）；采集/输入/音频有回退或关闭原因时分别带 `capture_note`/`input_note`/`audio_note`，音频正常时 `audio_note` 是设备格式；`--no-input` 启动时 `input` 为 `none` 且 `input_note` 为 `input disabled by configuration`，输入后端没能创建时 `input_note` 是工厂返回的错误） |
| GET | `/api/health` | 否 | 同 `/healthz` |
| GET | `/api/state` | 否 | 本机/远程、锁定状态、设备 ID、锁定超时、全部端口、桌面会话类型（`session_type`）；`capture` 对象带 `available`（合成帧为 false）、`backend`（与 `/healthz` 的 `services.capture` 相同，未启用为 `none`）与 `capture.note`（同 `services.capture_note`，回退/关闭原因）；`input` 对象带 `available`（后端无法注入桌面时为 false）、`backend`（与 `/healthz` 的 `services.input` 相同，`--no-input` 为 `none`）与 `input.note`（同 `services.input_note`，不可注入原因）；`clipboard` 对象带 `available`、`backend`（与 `/healthz` 的 `services.clipboard` 相同，`--no-clipboard` 为 `disabled`、没有后端为 `none`）与 `clipboard.note`（同 `services.clipboard_note`，当前会话下的可达范围，或关闭/启动失败原因，与 `/api/device`、`/api/info` 同形）；`audio` 对象带 `available`、`backend`（与 `/healthz` 的 `services.audio` 相同，未启用为 `none`），关闭或降级原因/设备格式在 `audio.note`，值与 `/healthz` 的 `services.audio_note` 相同；`display` 对象与 `/api/stats` 同形（`count`/`current`/`width`/`height`/`scale`/`items`，`items` 为空表示后端无法枚举布局） |
| GET | `/api/transports` | 否 | 传输协商表：可用性、端口、推荐顺序 |
| POST | `/api/login` | 否 | 用长期/临时授权码登录/解锁；返回 `session_token`；失败限速 |
| GET | `/api/device` | 仅回环 | 设备 ID、本机会话 token、临时码状态、`capabilities`（含 `screen_capture`/`input_injection`/`clipboard`/`clipboard_virtual`/`audio`，`audio` 与 `/api/state` 的 `audio.available` 同源）；`audio` 对象带 `available`、`backend`（与 `/healthz` 的 `services.audio` 相同，未启用为 `none`）与 `audio.note`（同 `services.audio_note`），首页的音频芯片据此悬停提示后端名或关闭原因；`clipboard` 对象带 `available`、`backend`（与 `/healthz` 的 `services.clipboard` 相同，`--no-clipboard` 为 `disabled`、没有后端为 `none`）与 `clipboard.note`（同 `services.clipboard_note`，可达范围或关闭/启动失败原因），首页的剪贴板芯片据此悬停提示后端名或原因；`capture` 对象带 `available`（合成帧为 false）、`backend`（同 `services.capture`）与 `capture.note`（同 `services.capture_note`），首页的画面芯片据此悬停提示采集后端或回退原因；`input` 对象带 `available`（后端无法注入桌面时为 false）、`backend`（同 `services.input`，`--no-input` 为 `none`）与 `input.note`（同 `services.input_note`），首页的输入芯片据此悬停提示输入后端或不可注入原因；`display` 对象与 `/api/stats` 同形，首页的画面芯片悬停时附上显示器数量与当前采集分辨率；锁定时 423 |
| GET | `/api/discovery` | 是 + 仅回环 | 局域网发现的设备列表 |
| GET | `/api/settings` | 是 + 仅回环 | 安全设置与长期授权码 |
| POST | `/api/settings?allow_remote=&allow_web=&discovery=&name=&ip_allowlist=` | 是 + 仅回环 | 修改安全设置 |
| POST | `/api/auth/code?mode=&uses=&value=` | 是 + 仅回环 | 切换/刷新单次或多次临时码 |
| POST | `/api/auth/long-term?value=` | 是 + 仅回环 | 设置/生成长期授权码 |
| GET | `/api/info` | 是 | 版本、绑定地址、能力开关、会话数；`capabilities` 含 `screen_capture`/`input_injection`/`clipboard`/`clipboard_virtual`/`audio`（与 `audio.available` 同源）；`input`/`clipboard`/`capture`/`audio` 各带 `backend`（与 `/healthz` 的 `services.*` 同源，未启用为 `none`，剪贴板 `--no-clipboard` 为 `disabled`）与 `available`，`input.note` 同 `/healthz` 的 `services.input_note`，`clipboard.note` 同 `services.clipboard_note`，`capture.note` 同 `services.capture_note`，`audio.note` 同 `/healthz` 的 `services.audio_note`（`clipboard` 对象总是存在，老内核才没有）；`display` 对象与 `/api/stats` 同形 |
| GET | `/api/stats` | 是 + 仅回环 | 宿主运行统计；`capture` 块带 `available`（合成帧为 false）、`backend`（同 `/healthz` 的 `services.capture`）与 `note`（同 `services.capture_note`，回退或关闭原因），统计面板的采集后端一行据此悬停提示后端名或原因；`input` 对象带 `backend`（与 `/healthz` 的 `services.input` 同源，`--no-input` 启动为 `none`）、`available`（后端能否真正注入）与 `note`（同 `services.input_note`，`--no-input` 或后端给出原因时出现），统计面板据此显示输入注入后端；`clipboard` 块的 `backend` 与 `/healthz` 的 `services.clipboard` 同源（`--no-clipboard` 为 `disabled`、没有后端为 `none`），`note` 同 `services.clipboard_note`（可达范围或关闭/启动失败原因），面板在剪贴板不可用时悬停显示原因；`display` 对象带 `count`/`current`/`width`/`height`/`scale` 与 `items`，与 `/api/state`、`/api/device`、`/api/info` 共用同一份宿主显示器布局 |
| GET | `/api/sessions` | 是 | 当前会话快照 |
| POST | `/api/activity` | 是 | 记录一次用户活动 |
| POST | `/api/ui-state?client=&sessions=` | 是 | 上报某窗口打开的会话数 |
| POST | `/api/lock-timeout?seconds=` | 是 | 修改并持久化空闲锁定时间（0 = 从不） |
| POST | `/api/network?tcp=&udp=` | 是 | 修改并持久化 TCP/UDP 端口；重启后生效 |
| GET | `/` | 否 | 配置了 `--web-root` 时返回前端 `index.html`，否则返回服务自述 JSON |

鉴权头（二者其一）使用 `/api/login` 返回的会话 token（不是授权码）：

```
Authorization: Bearer <session_token>
X-MoLink-Token: <session_token>
```

桌面壳通过回环 `/api/device` 获取自己的会话 token。WebSocket 的 `hello` / `?token=` 可以携带会话 token 或授权码；代码成功鉴权后会按单次/多次规则消耗。

健康检查响应：

```json
{
  "status": "ok",
  "service": "moLink Core",
  "version": "0.8.0",
  "protocol": 1,
  "pid": 12345,
  "uptime_ms": 2032,
  "sessions": 0
}
```

CORS 只对本地开发来源 `http://localhost:1420`、`http://127.0.0.1:1420` 开放；核心托管的 UI 与接口同源，不需要 CORS。

### 5.1 访问模型与锁定

- `peer` 为回环地址（`127.0.0.1`、`::1`、`::ffff:127.0.0.1`）时视为本机访问，可免验证读取 `/api/device`。
- 默认只绑定回环；`allow_remote_access` 打开后才接受非回环连接，`allow_web_client` 控制非回环浏览器能否加载 UI/登录页。
- `ip_allowlist`：空格或换行分隔的 CIDR 列表（IPv4/IPv6），空列表表示不限制。除回环（`127.0.0.0/8`、`::1`）外，地址必须落在列表内：WebSocket 握手在读取 `hello` 前即被关闭（`session.reject reason=allowlist`），非回环 `/api/*` 请求返回 `403 ip_not_allowed`。列表在每次连接/请求时读取，因此修改后对下一次连接生效；**不会断开已建立的会话**。保存时任意一条非法（如 `192.168.1.1/33`、缺少前缀）都会整条拒绝，返回 `400 invalid_ip_allowlist` 与 `entry` 序号。
- 其他来源必须用授权码登录（`POST /api/login`）；成功后返回 `session_token`，后续 API 使用该 token。授权码分长期码、单次码、多次码：长期码始终有效；单次码用一次后自动换新；多次码按次数扣减，用完后自动换新。
- 没有已鉴权 WebSocket 会话、且所有 UI 窗口上报的 `sessions` 为 0、且空闲超过 `lock_timeout` 秒时，核心锁定。
- 锁定期间：除 `/api/state`、`/api/login`、`/api/health` 外的 `/api/*` 返回 `423 locked`；WS `hello` 以 `1008 locked` 关闭。
- 验证失败按来源 IP 计数，`/api/login`、其他 `/api/*` 的错误会话 token 与 WebSocket `hello` 共用额度：每轮 5 次失败后锁定，时长依次为 30 秒、2 分钟、10 分钟、1 小时、6 小时；第 6 轮永久封禁。24 小时无新失败重置阶梯；回环地址不计数。
- 临时锁定返回 `429` 与 `Retry-After`（JSON 中同时带 `retry_after`），永久封禁返回 `403 ip_banned`。封禁列表保存在配置目录的 `banned_ips`，删除后重启核心即可解除。

### 5.2 传输协商

`GET /api/transports`（无需鉴权，锁定期间也可用）返回当前 build 的传输能力和端口表：

```json
{
  "current": "websocket",
  "preferred": ["quic","http3","tcp","http2","websocket","udp"],
  "ports": {"web":28418,"http3":28419,"quic":28420,"tcp_data":28421,"udp_data":28422},
  "transports": [
    {"name":"websocket","role":"web","available":true,"secure":false,
     "port":28418,"note":"browser baseline; /ws/session"},
    {"name":"http2","role":"data","available":true,"secure":false,
     "port":28418,"note":"WebSocket over HTTP/2 (RFC 8441) on the web port"},
    {"name":"http3","role":"data","available":true,"secure":true,
     "port":28419,"note":"WebSocket over HTTP/3 (RFC 9220)"},
    {"name":"quic","role":"data","available":true,"secure":true,
     "port":28420,"note":"MOLK session stream over QUIC"},
    {"name":"tcp","role":"data","available":true,"secure":false,
     "port":28421,"note":"MOLK session stream over TCP"},
    {"name":"udp","role":"data","available":false,"secure":false,
     "port":28422,"note":"direct data channel (planned)"}
  ]
}
```

- 选择规则：客户端按 `preferred` 顺序取第一个自己支持且 `available: true` 的项。浏览器的 WebSocket API 通常只走 h1；桌面对桌面的 `/ws/direct` 代理先探测本接口，按 **QUIC → TCP → HTTP/2 → WebSocket** 的阶梯连接，前一级握手失败才降级。`MOLINK_QUIC=0` 可跳过 QUIC。HTTP/2 会话是 web 端口上的 RFC 8441 extended CONNECT（h2c 先验知识；有证书时 ALPN `h2`），与 h1 的 `/ws/session` 共用同一路径。
- `http3` 条目是一项 WebSocket-over-HTTP/3 服务（RFC 9220，ALPN `h3`，端口 28419）：支持它的浏览器或 peer core 可以直接连；普通浏览器仍会落到 `websocket`。
- `/api/transports` 不需要鉴权，peer core 在建立数据通道前就靠它协商。远程访问关闭时 QUIC 监听只绑回环地址，非回环调用方看到 `quic.available=false`。
- WebSocket `welcome` 同时带 `transport`、`transport_path`、`transports` 与 `transport_ports`，已连接的客户端不需要再走一次 HTTP。
- 中继端点由目录的 `POST /v1/connect/relay` 返回（`relay.endpoints`：协议、端口、是否 TLS），客户端按 `quic → http3 → tcp → http2 → udp → websocket` 选择；TCP/QUIC 中继握手是一行 `{"connect_id","token"}` 后接原始 MOLK 流，HTTP/2 中继是设备端口上的 RFC 8441 WebSocket（TLS/ALPN `h2` 或 h2c）承载同一行握手与消息，HTTP/3 中继用 WebSocket-over-H3 承载同一行握手与消息，UDP 中继用同一行 JSON 握手，之后是按 ICE 相同格式分片的 1200 字节数据报。
- 内网直连：`GET /v1/devices?id=` 在请求方与目标同一公网 IP（或回环）时返回 `address`、`quic_port`、`tcp_port`、`tls_fingerprint`、`tls_cert`；客户端先直连 QUIC、再试 TCP，成功后关闭 ICE/中继。端口为 0 表示该监听未启动；心跳会用 0 清除已失效的端口。
- 证书固定：`GET /api/transports` 带 `tls_fingerprint`/`tls_cert`，`POST /v1/connect/relay` 也带 `tls_cert`；客户端把证书写入临时 CA 文件并校验指纹后，用 `PEER` 校验 QUIC/TCP/HTTP3 数据通道。TCP 数据端口是 TLS-only。
- 浏览器 WebSocket API 基于 HTTP/1.1，h2/h3 不会替代它；h2c 只对桌面/命令行客户端有意义，HTTP/3 需要 TLS 证书与独立 QUIC 前端。
- 中继目前用 WebSocket 到目录服务；通路（`relay`）与协议（`websocket`/`quic`）是两回事，目录端支持 QUIC 中转后只需把 `protocol` 换成 `quic`，会话层不变。

---

## 6. 命令行与就绪行

```
molink-core [--host <addr>] [--port <n>] [--http3-port <n>] [--quic-port <n>]
            [--webtransport-port <n>] [--tcp-data-port <n>] [--udp-port <n>]
            [--token <secret>] [--allow-remote] [--parent-pid <pid>]
            [--print-ready]
```

`--host` 默认 `0.0.0.0`。端口段：`28418` 网页/API/WS、`28419` HTTP/3、
`28420` QUIC 数据、`28421` TCP 数据、`28422` UDP 数据、`28424` WebTransport
（浏览器端点，`--webtransport-port` 可改；`28423` 留给局域网发现信标，
两者不能同端口，否则发现开启时 WebTransport 监听会绑定失败）。命令行参数优先于
`/api/network` 与 `/api/lock-timeout` 写入配置目录的持久化值。

`--print-ready` 在开始监听后向 stdout 输出一行 JSON，壳层据此得到端口与令牌：

```json
{"event":"ready","service":"moLink Core","version":"0.8.0","protocol":1,
 "pid":12345,"host":"127.0.0.1","port":28418,"token":"<32 hex>",
 "client_token":"<32 hex>","session_endpoint":"/ws/session",
 "transport":"websocket",
 "transports":["websocket"],
 "ports":{"web":28418,"http3":28419,"quic":28420,
          "webtransport":28424,"tcp_data":28421,"udp_data":28422},
 "synthetic_frames":true}
```

`token` 是只给本机壳层的会话 token，不是授权码；授权码通过 `/api/device` / 设置页展示。

`client_token` 只通过 ready 行交给壳层。`allow_web_client=0` 时，回环 Web UI、`/api/state`、`/api/login`、`/api/device`、`/api/transports` 需要请求头 `X-MoLink-Client` 或初始 URL 的 `client=`；WebSocket 不受这道门限制（浏览器 WS 不能加自定义头），仍必须用授权码或会话 token 鉴权。

`--parent-pid` 让核心每秒检查一次父进程；父进程消失则自行退出，避免壳层被杀后留下孤儿进程。

---

## 7. 版本演进

- `kProtocolVersion` 只在**字节布局**变化时递增。
- 新增可选控制消息类型不需要递增协议版本；旧客户端应把未知 `type` 当作可忽略/报错处理。
- 新增包类型必须使用新值，不得复用被弃用的值。
- 修改 `codec` 编号、包头/帧头/瓦片表项布局，必须递增协议版本并同步更新 C++ 与 TS 两份实现和本文件。

---

## 8. 二阶段设备目录（moLink Server）

桌面核心在设置中配置 `server_url` / `server_invite` 后，会向目录服务注册并每 30 秒发送心跳；
服务端 API 见独立仓库
[Antruly/molink-server](https://github.com/Antruly/molink-server)。核心侧行为：

- 配置保存在 `~/.config/molink/settings` 的 `server_url`、`server_invite`、
  `server_enabled`，核心线程每秒轮询，修改后即时生效。`server_url` 为空且总开关开启时
  使用内置目录 `https://molink.ssvr.top:28430`（`MOLINK_DEFAULT_SERVER_URL`）。
- 注册得到的凭据保存在 `~/.config/molink/server.json`（`url`、`device_id`、`display_id`、
  `token`、`domain`、`domain_valid`，POSIX 下权限 0600）；重启后复用同一 ID，心跳失败
  （401/404）才重新注册。
- `GET /api/server`（仅回环）：`url`、`custom_url`、`default_url`、`using_default`、
  `invite`、`enabled`、`registered`、`online`、`device_id`、`display_id`、`domain`、
  `domain_valid`、`last_error`。
- `POST /api/server?url=&invite=&enabled=`（仅回环）：保存配置并触发重新注册；`enabled`
  独立于自定义 URL，可只关远程目录而保留地址。
- `POST /api/domain`（仅回环，JSON `{action, code?}`）：`join` 加入他设备的域组码，
  `rotate` 让目录为本机签发新码（本机是旧码所有者时旧码立即失效）。
- `GET /api/domain/devices`（仅回环）：返回同域组设备列表；码已失效时返回
  `unknown_domain`。
- `GET /api/state` 增加 `device_name`、`avatar`、`platform` 与 `server` 对象（字段同上，
  但不含 token/invite）。
- 通过设备 ID 连接：客户端使用已配置的 server URL 请求
  `GET <server>/v1/devices?id=<ID>`，拿到 `address`/`peer_ip`/`port`/`name` 后按正常的直连
  会话流程鉴权；目录只做寻址，不转发媒体。
- 目录客户端支持 `https://`：使用系统信任库，或在设置中提供 `server_ca`（PEM 路径）
  以信任私有 CA。服务端用 `--tls-cert/--tls-key` 开启 TLS，TLS 上只宣告 HTTP/1.1。
- 设置里的「跳过服务器证书校验」（`server_insecure_tls=1`）会让目录请求不再校验
  对端证书（`GET/POST /api/settings` 的 `server_insecure_tls` 字段）。默认关闭；打开后
  无法发现中间人攻击，只应在自己控制的网络里使用。开关即时生效：下一次目录请求会
  重建 TLS 上下文和连接。
