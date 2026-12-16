# M3-1：QUIC 数据面（控制 + 文件）

> 状态：已实现，CI 每 PR 自动验收（§14）
> 分支：`feat/m3-quic-dataplane`
> 基线：`v0.12.82`（`a1e8b44a`）

## 1. 目标与范围

宿主支持 QUIC 时，会话的 **控制消息** 与 **文件传输** 走 QUIC（原生 QUIC 流或
HTTP/3 上的 WebSocket）；**视频维持现有拉流路径**，不迁移。QUIC 不可用（端口没开、
证书不可用、建连超时、对端只肯走别的门）时立即回落 h2/WS，会话本身不失败，且启动
日志与控制台写明实际承载和回落原因。

本阶段不改任何 MOLK 帧格式（`docs/protocol.md` 未变），也没有新增包类型：控制仍是
`packet_type::control (0x7f)` 里的 JSON，文件仍是 `packet_type::file_data (0x12)`
的 256 KiB 分块。变化只在“这些字节走哪条物理路径”和“日志怎么如实描述”。

## 2. 承载选择

一条会话的数据面承载由**会话建立时走的门**决定，宿主不暗中改道：

| 会话入口 | `data_carrier()` | 日志标签 |
|---|---|---|
| `--quic-port` 原生 QUIC 流（`quic_listener`） | `quic` | `quic` |
| `--http3-port` WebSocket over HTTP/3（RFC 9220） | `http3` | `http3` |
| 中继 ladder 选中 QUIC 端点（`quic_relay_transport`） | `quic` | `quic-relay` |
| 中继 ladder 选中 HTTP/3 端点（`h3_relay_transport`） | `http3` | `http3-relay` |
| 中继 ladder 选中 TCP/WS/UDP 端点 | `tcp` / `websocket` / `udp` | `tcp-relay` / `ws-relay` / `udp-relay` |
| 直连 WebSocket（`/ws/session`，h1 或 h2） | `websocket` / `http2` | `ws` / `http2` |
| ICE 打洞后的 P2P 路径 | 按对端选择的协议 | `<proto>-p2p` |

两点说明：

1. **中继/ICE 复合会话**由 `switchable_transport` 负责。文件字节与控制消息在 P2P
   升级后仍留在 relay（UDP/ICE 没有重传，文件不能落在上面），视频才切到 ICE。
   因此 `switchable_transport::data_carrier()` 报的是 **relay 的协议**，而不是
   `name()` 当前的活动路径。日志因此不会把“视频在 ICE 上”误写成“文件在 QUIC 上”。
2. **宿主不能替对端选择门。** 浏览器只会连它支持的入口；本 core 的欢迎消息已经
   通过 `transports` / `transport_ports` 公布 QUIC 与 HTTP/3 端口，是否使用由对端
   决定。QUIC 不可用时不会多等一秒：会话在原有入口上照常建立。

## 3. 回落矩阵

`backend/src/transport/dataplane.{h,cpp}` 是一个纯函数决策：
`dataplane::choose({protocol, path, open}, {host_quic, host_http3})`。

| 会话承载 | 宿主 QUIC 端口 | 结果 `transport=` | `carrier=` | 回落原因 |
|---|---|---|---|---|
| `quic` | 任意 | `quic` / `quic-relay` | `quic` | — |
| `http3` | 任意 | `http3` / `http3-relay` | `quic` | — |
| 非 QUIC，`path=relay` | 任意 | `ws-relay` 等 | `fallback` | `relay-fallback` |
| 非 QUIC，`path=direct` | 任一可用 | `ws` / `http2` | `fallback` | `peer-not-quic` |
| 非 QUIC，`path=direct` | 都不可用 | `ws` / `http2` | `fallback` | `quic-unavailable` |
| 任意，会话开始时已关闭 | 任意 | 实际标签 | `fallback` | `carrier-closed` |

* `relay-fallback`：中继端点由目录的 ladder 排序决定，宿主自己的监听端口与这次
  选择无关。
* `peer-not-quic`：宿主确实在服务 QUIC，但对端从别的门进来了。
* `quic-unavailable`：本机没有可用的 QUIC/HTTP3 监听（端口占用、证书不可用、
  构建无 QUIC 等）。启动时的 `molink quic:` / `molink http3:` 行已经写明原因。
* `carrier-closed`：传输对象自称 QUIC 但已经关闭，它没有真正承载过任何字节。

## 4. 可观测性

会话开始（`session_controller::start`）时写三处，内容一致：

**控制台 / stderr（probe 断言的就是这一行）**

```text
session transport=quic path=direct protocol=quic
session transport=ws path=direct protocol=websocket
session transport.fallback reason=peer-not-quic (QUIC is served but the peer connected over another protocol)
```

**诊断日志（`session.transport`）**

```text
INFO session.transport transport=quic protocol=quic path=direct carrier=quic
INFO session.transport transport=ws protocol=websocket path=direct carrier=fallback reason=peer-not-quic
INFO session.transport.fallback reason=peer-not-quic transport=ws peer=127.0.0.1 :: QUIC is served but the peer connected over another protocol
```

`sanitize_message` / `is_secret_key` 会对诊断日志的字段做脱敏；这里没有敏感字段，
`transport=`、`carrier=`、`reason=` 都会原样保留。

同一份判定还写进 `/api/stats` 的每个会话行：`transport` 对象带 `label`、`protocol`、
`path`、`carrier`（`quic`/`fallback`）与回落时的 `reason`，由 `dataplane::choose()`
按传输自报的信息重新算一次，口径与上面的日志行一致（字段说明见 `docs/protocol.md`）。
统计面板的会话行据此显示承载标签，悬停给出回落原因——不用去翻宿主控制台就知道某位
观众是不是在 QUIC 上。会话的传输对象在会话存续期间不变，所以轮询不会让标签跳变。
本机构建没有 OpenSSL 时宿主会写 `molink tls: this build has no OpenSSL`，此时
QUIC/HTTP3 监听不可用，`carrier` 为 `fallback`、`reason` 为 `quic-unavailable`。

## 5. 文件通道的可靠、有序与背压

文件通道原本就是“可靠有序 + 拉取驱动 + 应用层背压”：

* 每条 `file_data` 带 `(transfer id, offset)`，接收端按 offset 连续写入 `.part`；
  乱序时回 `file-nack`，超出 16 个分块窗口或 30 秒无进展即失败（`file_transfer`）。
* 下载是 **pull 驱动**：宿主每收到一个 `{"action":"pull"}` 才读 256 KiB 发一块，
  拉取入队失败就保留同一块与 offset，由重试定时器重发，不会跳过数据。
* 因此宿主从不会把整个文件读进内存：最多一个 256 KiB 的待发分块。

本次为 QUIC 补的是**写队列背压**。`uvcpp_quic_connection::write_stream()` 只是
“受理”，libuvcpp 自身的发送队列没有上限；在回环或高速链路上，拉取循环可以比
网络排空快得多。`stream_transport` 新增有界模式：

* 构造参数 `max_inflight`（字节）。直连 QUIC 监听器使用 **8 MiB**；TCP、ICE 和
  进程内 writer 仍用默认值 0（无界，行为不变）。
* 每次被 writer 受理的写入（含 `send_text` 的控制包）计入在途；QUIC 的
  `on_write` 完成回调按 FIFO 释放（`note_write(status)`）。
* 超出窗口的写入返回 `false`，上层保留当前 offset 等下一次 pull；这与
  `file_transfer` 既有的重试语义天然衔接。
* 单个视频包可以超过整个窗口，但只在窗口为空时放行（无损关键帧必须有出路）；
  非视频包从不走这个例外。
* `on_write` 报非零状态表示这些字节永远不会到达：传输关闭并上报一次，而不是
  静默丢数据。

## 6. 验证步骤

```bash
cmake -S backend -B build
cmake --build build -j 8
ctest --test-dir build --output-on-failure
python3 tools/quic_probe.py --core build/molink-core --workdir /tmp/m3probe
```

`tools/quic_probe.py` 会：

1. 用 `--no-capture --no-input` 起一个本地宿主（随机空闲端口）；
2. 通过**原生 QUIC 入口**（ALPN `molink`）建立会话，说话的就是 MOLK 协议；连的是
   `/api/transports` 里通告的那个端点（校验端口、地址族、不是通配地址、不带方括号），
   不是探针自己知道的口令式 `--quic-port`，所以通告错了会当场失败；
3. 列目录（`browse`）、上传 1 MiB 随机文件（4 × 256 KiB `file_data` +
   `complete`）、再下载回来（逐块 `pull`）；
4. 比较源文件、宿主副本和下载副本的 SHA-256；
5. 用欢迎消息里的 `session_token` 重连 8 次（`--reconnect-samples`），每次都
   以 `hello.session` 认证、列一次目录，输出到欢迎的 P50/P95 并断言 P95
   ≤ 1.5 s（`--reconnect-budget-ms`）；日志里必须出现相应条数的
   `session.auth ... method=resume`，证明重连没有消耗一次性验证码；
6. 另开一条 WebSocket 会话，确认同机日志里同时出现 `session transport=quic`
   与 `session transport=ws`，且 WS 那条带 `reason=peer-not-quic` 的回落行。

重连预算只覆盖 QUIC 的控制面（欢迎 + 文件通道往返）：视频仍走媒体承载，
“首帧 ≤ 1.5 s”由功能套件的 WebSocket 重连检查度量（重连后到第一帧的时间）。

依赖：`aioquic` 与 `websockets`。脚本会在系统临时目录下自建虚拟环境并重执行
（`MOLINK_PROBE_PIP_INDEX` 可指定镜像）；`--no-bootstrap` 可禁用并让缺依赖直接
报错。

新增的单元测试：

* `dataplane`（`backend/tests/dataplane_test.cpp`）—— 纯函数回落决策：QUIC/HTTP3
  判定、标签拼装、四种回落原因、已关闭承载。无 socket、无 libuvcpp。
* `stream_budget`（`backend/tests/stream_transport_budget_test.cpp`）—— 有界写
  路径：窗口拒绝、FIFO 释放、控制包计入、超窗视频例外、拒收不计费、失败完成关闭。

## 7. 已知限制

* **不迁移已建立的会话。** 浏览器以 WebSocket 连入后不会在会话中途改走 QUIC；
  要拿到 QUIC 数据面，对端需要直接连 `--quic-port` / `--http3-port`（本 core 已
  在欢迎消息里公布）。会话中途换承载需要新的协商帧，会增加失败面与延迟，本阶段
  明确不做。
* **中继端点顺序由目录决定。** `p2p_manager`（不在本任务改动范围）按目录给的
  `endpoints` 顺序建 ladder；若目录把 websocket 排在 quic 前面，回落原因会如实
  写成 `relay-fallback`，而不会由宿主私自重排。
* **8 MiB 在途窗口是常量。** 它大于一个 256 KiB 分块数个数量级，也小于本机
  核心的单会话文件队列预算（4 MiB 调度器 + 8 MiB relay 预算）；没有按 RTT/BDP
  自适应。QUIC 自己的流控与拥塞控制仍是主背压，这一层只防“应用层无限排队”。
* **`on_write` 依赖 libuvcpp 1.8.8+ 的逐次完成契约**（一次 `write_stream()` 对应
  一次回调）。更旧的版本不会回调，窗口只进不出；发布构建使用的 1.13.1 已满足。
* **HTTP/3 入口没有新增应用层窗口**：`h3_ws_transport` 的发送由 libuvcpp 的
  extended-CONNECT 流队列托管，队列满时 `send_binary` 返回非零、本层如实返回
  `false`。文件通道在其上仍是拉取驱动、一次一块，`send_binary` 被拒时
  `file_transfer` 保留同一 offset 重试，因此宿主侧仍然只有一块待发数据。
* **探针要求本机可安装 `aioquic`**（首次运行需要能访问包索引）。离线环境用
  `--no-bootstrap` 并预先装好依赖。

## 8. 宿主通告 QUIC 与阶梯优先（M3-3）

* `/api/transports` 新增 `endpoints` 数组，内容是宿主自己的可连接端点，形状与目录给
  `relay_info::endpoints` 相同（`protocol`/`host`/`port`/`secure`）。只有 QUIC
  监听确实起来时才出现 `quic` 条目；端口为 0 时数组为空，对端不会去试一个死端口。
  `host` 取调用方请求的 `Host` 头（去掉端口），没有时退回配置的绑定地址。
  这个字段是给对端**直接解析并拨号**用的，所以 `advertised_quic_endpoints()` 会再规范一次：
  IPv6 的方括号（`[::1]`）去掉，`0.0.0.0` / `::` 这类「所有本地地址」不对外通告。
  方括号留在 `host` 里会让对端的 `getaddrinfo` 直接 `EAI_NONAME`——网页拿得到端点、
  手机却连不上，而且只有走 IPv6 时才出现。
* `p2p_manager::make_relay()` 在按目录顺序建 ladder 之前先调用
  `order_relay_endpoints()`：用 `std::stable_sort` 把所有 `quic` 端点移到最前，
  其余端点（以及多条 QUIC 之间）保持目录给的相对顺序。QUIC 建连失败后
  `relay_ladder` 仍按原相对顺序回落到 TCP / HTTP3 / WebSocket。
* 两个纯函数放在 `p2p_manager.h`，单测 `p2p_relay_order` 覆盖：
  `tcp,quic,http3 → quic,tcp,http3`、多条 QUIC 的相对顺序、无 QUIC 时不变，
  以及 QUIC 端口为 0 时不上报。

## 9. 3% 丢包验收（M2）

`tc netem` 需要 `CAP_NET_ADMIN`，CI 与普通开发机都没有；探针改为在应用层放一个
UDP 中继：客户端连中继，中继按固定种子丢包/迟到再转发给宿主的 `--quic-port`。
链路受损方式与 netem 相同，但只需要一个 socket。

```bash
python3 tools/quic_probe.py --core build/molink-core --workdir /tmp/m3loss \
    --loss 0.03 --reorder 0.01 --reconnect-samples 5 \
    --video-soak 10 --min-frames 100
```

一次会话里同时断言：

1. **中继真的造成了损伤**：两个方向都至少 100 个数据报，实测丢包率与目标相差
   ≤ 1.5 个百分点（0.12.87 实测 3.08% / 2.86%），乱序率不为 0；
2. **控制面与文件通道完好**：hello/welcome、列目录、1 MiB 上传+下载，三份
   SHA-256 一致；重连仍用 `session_token`，P95 ≤ 1.5 s；
3. **视频不卡死**：`--video-soak` 期间持续收到帧，最长帧间隔 ≤
   `--max-frame-gap-ms`（默认 1500 ms）。帧计数来自 MOLK `frame (0x02)` 包，
   与客户端看到的一致。

0.12.87 本机结果（`--no-capture` 合成源 + `tile_deflate`，165 KiB/帧）：

| 场景 | 帧数 | 最长帧间隔 | 重连 P95 | 文件 SHA-256 |
|---|---|---|---|---|
| 无损伤 | 124 / 8 s | 106 ms | 16.5 ms | 一致 |
| 3% 丢包 + 1% 乱序 | 164 / 10 s | 156 ms | 12.0 ms | 一致 |

把预算压到 1 ms 时同一命令 `FAIL: longest frame gap 181 ms exceeds the 1 ms
budget`（exit 1），说明门是活的。

限制：本机构建没有 H.264 编码器（`stream-codec h264` 返回 `bad_codec`），所以
上面的帧是 deflate 压缩的平铺帧，不是编码流；有编码器的构建加
`--video-codec h264` 可测编码路径。逐 PR CI 的 Ubuntu 24.04 缺 QUIC OpenSSL
API，这项仍只在本机与发布构建环境跑。

## 10. 视频与文件并发（M2 通道级背压）

同一条 QUIC 流同时跑视频与文件：文件是拉取驱动的可靠通道，视频是新帧优先、
旧帧丢弃。两者争同一个 `stream_transport` 写窗口（直连 QUIC 为 8 MiB）和同一条
QUIC 流，所以必须证明一个不会把另一个饿死。

```bash
python3 tools/quic_probe.py --core build/molink-core --workdir /tmp/m3conc \
    --video-soak 15 --concurrent-file-mib 48 --concurrent-min-frames 20
```

探针先等到第一帧，再在视频持续到达的同时上传并下载 48 MiB（192 × 256 KiB 分块），
断言：

1. 三份 SHA-256 一致（源文件、宿主副本、下载副本）；分块乱序会直接抛
   `file data out of order`，不会静默通过；
2. 传输窗口内至少 `--concurrent-min-frames` 帧到达；
3. 传输窗口内最长帧间隔不超过 `--max-frame-gap-ms`。窗口从文件传输开始计时，
   开始前的空闲不计入，否则一段安静期会把真实停顿盖住。

0.12.88 本机结果（`--no-capture` 合成源 + `tile_deflate`，165 KiB/帧）：

| 指标 | 无损伤 | 3% 丢包 + 1% 乱序 |
|---|---|---|
| 文件 | 48 MiB，1.97 s（24.4 MiB/s） | 24 MiB，28.5 s（0.8 MiB/s） |
| 窗口内帧数 | 30（15.2 fps） | 431（15.1 fps） |
| 窗口内最长帧间隔 | 85 ms | 242 ms |
| 整段 soak | 229 帧 / 15 s，最长 117 ms | 432 帧 / 28.6 s，最长 242 ms |
| 三份 SHA-256 | 一致 | 一致 |

无损伤时窗口内的帧率与整段 soak 相同，最长间隔也没有变大，说明文件分块没有挤掉
视频。3% 丢包时文件通道的吞吐降到 0.8 MiB/s（QUIC 重传按 256 KiB 分块进行），
但视频仍是 15.1 fps、最长间隔 242 ms，两个通道没有互相饿死。

把预算压到 50 ms 时同一命令给出
`FAIL: longest frame gap during the file pass 98 ms exceeds 50 ms`（exit 1），
说明这项门是活的。文件侧仍是逐块拉取，QUIC 的流控与拥塞控制是主背压，这一层
只是保证应用层不会无限排队或互相饿死。

`--concurrent-file-mib` 必须与 `--video-soak` 同用；单独给文件大小会直接
`FAIL: --concurrent-file-mib needs --video-soak so both run together`。

## 11. 终端通道的字节完整性（M2 通道复用）

终端输出走 `terminal_data`（0x1a）包，体格式为 `[0x01][u64 id][u64 seq][payload]`，
`seq` 是本块首字节在该终端累计输出中的序号。它和视频、文件共用同一条 QUIC 流，所以
在帧洪峰下最容易被挤掉或乱序——而终端是字节流，丢一个字节就是错行、吞命令，不能像
视频那样丢旧保新。

```bash
python3 tools/quic_probe.py --core build/molink-core --workdir /tmp/m3term \
    --video-soak 15 --min-frames 20 --terminal-lines 300000 \
    --terminal-concurrent
```

探针把宿主终端打开（`POST /api/settings?terminal_enabled=1`，仅 loopback），在 PTY 里
跑 `seq 1 300000`（约 2.3 MB，含 30 万行），等到第一帧后开始，断言：

1. 每个包解开后的 `seq` 等于已收字节数——缺块、重块、乱序都会让等式不成立；
2. 拼接后的字节（把 PTY 的 LF→CRLF 归一化后）与 `seq 1 N` 的输出逐字节相等；
3. 单包不超过 64 KiB（`kTerminalChunkBytes`）；
4. `term-exit` 的退出码为 0；
5. 传输期间至少收到一帧视频。

0.12.89 本机结果（`--no-capture` 合成源 + `tile_deflate`，165 KiB/帧）：

| 场景 | 终端字节 | 包数 | 耗时 | 期间帧 | 视频整段 |
|---|---|---|---|---|---|
| 仅终端 | 2 288 895 | 7 239 | 0.66 s | 13 | — |
| 视频并发 | 2 288 895 | 6 371 | 0.86 s | 16 | 185 帧 / 12 s，最长 84 ms |
| 3% 丢包 + 1% 乱序 | 2 288 895 | 6 988 | 1.23 s | 13 | 230 帧 / 15 s，最长 207 ms |
| 文件 + 终端 + 视频 | 2 288 895 | 8 434 | 0.81 s | 13 | 230 帧 / 15 s，最长 109 ms |

四组都是 `seq ok, bytes ok, exit 0`；三通道同时跑时文件 16 MiB / 1.38 s
（11.6 MiB/s），文件传输窗口内 22 帧、最长 78 ms。3% 丢包下中继实测
3.10%/2.92%，终端仍是逐字节一致——QUIC 的重传把它救回来了，最长帧间隔
207 ms，说明终端流量没有把视频挤出预算。

这项门本身也验证过：探针最初把输出头按 25 字节解析（实际是 17 字节），每个包
少算 8 字节，立刻报 `terminal sequence gaps` 与 `bytes MISMATCH`（4 900+ 条），
说明缺字节不会被静默放过。

这一轮还修了一个真实缺陷：`session_opts` 在 `terminal` 赋值之前就被 QUIC / TCP /
HTTP3 监听器的 lambda 按值捕获，导致这些会话的 `welcome.channels.terminal` 恒为
`false`，`term-open` 被静默丢弃（`options_.terminal` 为空直接 return）。浏览器走的
`/ws/session` 在赋值之后注册，所以只有非 WebSocket 会话受影响，长期没人发现。
现在终端服务在监听器创建前构造，所有承载都能开终端——上表就是 QUIC 会话的结果。

## 12. 协议窗口的端到端验收（M2）

版本协商此前只有单元测试（`hello_version_test`、`protocol-window.test.mjs`）。功能套件
现在按浏览器的真实顺序在一条连接上验证三件事：主机在被要凭据之前公布窗口；不兼容
的 hello 在扣验证码之前被拒；有交集的窗口按最高共同版本建立会话。

```bash
python3 tools/functional_suite.py --core build/molink-core --workdir <临时目录>
```

0.12.91 本机输出（`--expect-synthetic` 不需要，默认即跑）：

```
ok: a fresh viewer is asked for a hello (hello_required, None)
ok: hello_required states a usable protocol window ({'min': 1, 'max': 1})
ok: the announced window ends at the host version (1 vs 1)
ok: a viewer above the window is refused before a welcome (protocol_unsupported: host speaks protocol 1..1, viewer accepts protocol 2..3 (too new))
ok: the refused hello did not spend the verification code (None)
ok: an overlapping window is served at 1 (welcome viewer_protocol=1, None)
ok: the negotiated session keeps the declared channel ({'files': True, ...})
```

被拒的那次握手里验证码放在 hello 的 `token` 字段（URL 不带 `?token=`），所以主机
先判版本、后验码；同一枚验证码紧接着能正常换到 `welcome`，就是「不白扣一次码」的
直接证据。`functional.yml` 的 Linux 与 Windows 两个 job 都会跑这几条断言。

## 13. 控制通道在写窗口满时不再丢字节（M2）

§5 的 8 MiB 在途窗口只管「应用层别无限排队」，但对**控制通道**用错了一种处理：
`stream_transport` 在窗口满时对任何通道都返回 `false`，而调用方（`send_terminal_json`、
`send_terminal_output`、`send_json_string`）并不看返回值。于是终端输出、`term-opened` /
`term-exit`、剪贴板同步这些「可靠字节流」在窗口被文件或视频占满时会**静默丢包**。
终端协议只按 `seq` 拼接、没有 NACK，网页端 `applyOutputFrame` 遇到 `seq` 跳空也只是
把后面的字节接上，因此丢掉的字节永远不会回来——表现是终端里少一段输出，或者
`term-opened` 丢了导致标签页一直转圈，日志里什么都没有。

现在控制通道走队列而不是被拒：

* `stream_transport` 在写入不受窗口容纳时把整个控制包（已编码的 MOLK 包）放进
  `control_backlog_`，`accept_write()` 仍返回 `true`（调用方当作已受理）。
* 每次 `note_write(0)` 释放空间后按 FIFO 顺序把队列写出去，保持与已入队字节的相对
  顺序；写入器在被调用时当场拒绝的分支会把包放回队头，不会跳过。
* 队列非空时**文件与视频的写入一律拒绝**（文件保留同一 offset 重试、视频按帧丢弃），
  否则一个高速拉取循环可以一直抢在控制包前面，让队列永远排不上。
* 单包大于整个窗口的控制消息（大剪贴板图片、成块终端输出）在窗口为空时放行，与
  无损关键帧同一条例外；排队时等窗口排空后再发。
* 队列上限 `kControlBacklogBytes`（16 MiB，两个窗口）。跨过上限说明对端已经完全不读
  了，此时按 `transport_close::policy` 关闭会话并写 `transport.backlog_overflow`
  审计行——宁可明确断线，也不静默丢字节。队列真正排空后写一行
  `transport.backlog`（带 `peak_bytes`），正常运行不产生这行。

验证：

```bash
cmake --build build --target molink-core-stream-budget-test
./build/molink-core-stream-budget-test        # 112 checks, 0 failures
ctest --test-dir build --output-on-failure    # 90/90
```

`stream_transport_budget_test` 里新增的用例先于实现写成：修前 14 条断言失败（控制包
被拒、顺序丢失、超窗控制包被拒、上限未生效），修后全部通过。用例覆盖「满窗排队 →
一次完成释放后按序发出」「写入器当场拒绝后包留在队头，新包不插队」「超窗控制包在空窗
放行、在忙窗排队」「跨过上限关闭并给出原因」。

真机（本机 QUIC 入口，0.12.92）：

```
concurrent: 16.0 MiB file in 0.66 s (24.3 MiB/s) while 11 video frames arrived
terminal: 2288895 bytes in 7458 packets over 0.73 s (3.00 MiB/s), exit 0, max packet 17793 B, seq ok, bytes ok
video: 183 frames in 12.0 s (15.2 fps), max gap 90 ms, 165.0 KiB/frame
reconnect latency p50=11.7ms p95=18.1ms (8 samples, budget 1500ms)
```

3% 丢包同样的三通道并发（8 MiB 文件 6.41 s、终端 2 288 895 字节逐包 `seq` 与字节
一致、182 帧）也通过。这两次运行窗口没有被占满，日志里没有 `transport.backlog` 行；
队列本身由上面的单测确定性覆盖。

## 14. 每次 PR 自动验收

`functional.yml` 的 Linux job 在功能套件之后跑 `tools/quic_probe.py`，把 §2–§5 的
QUIC 数据面变成回归门禁：直连 QUIC 会话里浏览、上传/下载 1 MiB（两端 SHA-256 一致）、
5 次 resume token 重连（p95 不得超过 1.5 s），并在 3% 丢包 / 1% 乱序的 UDP 中继后面
开 8 s 视频，最低 20 帧。

本机（Ubuntu 26.10，0.12.102）跑同一命令的原始输出：

```
ok: host ready on 56090 (quic 43128, http3 42525)
ok: lossy relay 127.0.0.1:49888 -> quic 43128 (loss 3.0%, reorder 1.0%)
ok: upload stored probe.bin (1048576 bytes)
ok: download reassembled 1048576 bytes
sha256 (source)   b9a5e26e…21
sha256 (host copy) b9a5e26e…21
video: 162 frames in 10.0 s (16.2 fps), max gap 184 ms, 165.0 KiB/frame
relay to_client: 21789 datagrams (30474257 bytes), dropped 2.96%, reordered 0.88%
reconnect latency p50=13.9ms p95=17.2ms (5 samples, budget 1500ms)
quic probe: PASS
```




## 15. 中继路径的 QUIC 验收（M3-4）

`tools/quic_probe.py` 的默认跑法只覆盖 `path=direct`：探针直接拨宿主的 QUIC
监听端口。中继是另一条链路——两个核心只靠目录/中继服务配对，宿主经由
`quic_relay_transport` 建连。`--relay` 把这条链路也做成一次字节级验收：

```bash
python3 tools/quic_probe.py --core build/molink-core \
    --workdir /tmp/m3relay --relay \
    --relay-server /path/to/molink-server
```

探针在私有目录里起三个进程：`molink-server`（只开 `--relay-quic-port`，
TCP/HTTP3/UDP 中继端口给 0，阶梯因此只有 QUIC 一条流式端点）、host core、
viewer core。两个 core 各自注册到同一个目录，探针以 `relay=1` 连 viewer 的
`/ws/connect?target=<目录 id>`，再按页面的方式发 hello、上传/下载 1 MiB 文件。

判据（任一不满足即 FAIL）：

* `sha256 (source)` / `(host copy)` / `(download)` 三段一致；
* 宿主日志有 `relay endpoint quic <地址>`，说明阶梯第一个工厂是 QUIC 而不是
  WebSocket；
* 宿主日志有 `session transport=quic-relay path=relay protocol=quic`；
* 本次运行没有出现 `path=direct` 的会话（`relay=1` 不应被直连绕过）。

实测输出：

```text
sha256 (source)   86cdee0bc71758df4a1674bb83794009e6d35f63c2c6da4979c807c2b167f9ee
sha256 (host copy) 86cdee0bc71758df4a1674bb83794009e6d35f63c2c6da4979c807c2b167f9ee
sha256 (download)  86cdee0bc71758df4a1674bb83794009e6d35f63c2c6da4979c807c2b167f9ee
ok: the ladder's first relay endpoint is QUIC (127.0.0.1:49681)
session transport=quic-relay path=relay protocol=quic
relay probe: PASS
```

目录服务注册有退避重试，两个 core 的注册等待上限是 90 秒。`--relay-server`
也可以走环境变量 `MOLINK_SERVER_BINARY`。

同一路径再加 `--terminal-lines N`：探针通过宿主回环 API 打开远程终端开关，
在同一个中继会话里跑 `seq 1 N`，逐包校验 `seq` 连续、内容与命令输出逐字节一致、
单包不超过 64 KiB。终端字节与剪贴板、聊天共用中继的连接控制队列（256 KiB），
这条用例的作用就是证明一次长终端输出不会在该队列上被截断。

本机（Ubuntu 26.10，0.12.158）实测：

```text
ok: host terminal enabled for this run
ok: welcome through the relay (session T6B-D5X-...)
terminal: 1488895 bytes in 6898 packets over 0.36 s (3.92 MiB/s), exit 0, max packet 17343 B, seq ok, bytes ok
sha256 (source)   86cdee0bc71758df4a1674bb83794009e6d35f63c2c6da4979c807c2b167f9ee
sha256 (host copy) 86cdee0bc71758df4a1674bb83794009e6d35f63c2c6da4979c807c2b167f9ee
sha256 (download)  86cdee0bc71758df4a1674bb83794009e6d35f63c2c6da4979c807c2b167f9ee
session transport=quic-relay path=relay protocol=quic
relay probe: PASS
```

边界：队列写满时终端字节走的是既有设计——控制队列拒收即丢，靠终端服务
1 MiB 环形缓冲在 `term-attach` 时补发。上面的 1.4 MB 突发在本地中继上没有触发
丢弃；链路完全停滞时的补发仍依赖页面重新 attach，这一点没有在本次验收里覆盖。

## 中继路径的重连预算

`--relay` 也跑 M1 的重连预算：探针把首次 welcome 里的 `session_token` 原样
交回，重新打开 `/ws/connect?relay=1` 并用 `session` 字段重连 `--reconnect-samples`
次，逐次计时到 welcome。每次重连后再取一次文件列表，认证成功但通道已死的
情况会因此失败。判据（任一不满足即 FAIL）：

* p95 不超过 `--reconnect-budget-ms`（默认 1500 ms）；
* 每次 welcome 都原样回显传入的 session token，且 files 通道仍在；
* 宿主诊断日志有 N 条 `session.auth ... method=resume ... ok=1`，说明没有
  重花一次性验证码；
* 宿主日志里的中继会话条数不少于 1 + N，且全部是
  `path=relay protocol=quic`（某次重连偷偷改走 WebSocket 中继会失败）；
* 全程不出现 `path=direct`。

本机（Ubuntu 26.10，0.12.159）实测 5 次重连：

```text
relay reconnect 1: welcome 196.2 ms, file round trip 196.6 ms
relay reconnect 2: welcome 1004.5 ms, file round trip 1005.0 ms
relay reconnect 3: welcome 1015.9 ms, file round trip 1017.6 ms
relay reconnect 4: welcome 1007.6 ms, file round trip 1008.5 ms
relay reconnect 5: welcome 1003.6 ms, file round trip 1004.5 ms
relay reconnect latency p50=1004.5ms p95=1015.9ms (5 samples, budget 1500ms)
relay resume-token authentications: 5
relay probe: PASS
```

同机直连路径的重连 welcome 是 2.5–3.9 ms，中继首次重连 196 ms，之后每次都
稳定在 ~1.0 s。

定因（0.12.162）：这 ~1 s 不是 QUIC 重传，而是**宿主发现新会话的轮询周期**。
`p2p_manager` 的 pending 轮询是 `kPendingIntervalMs = 1000`：观看端发起
`signal_create` 后立刻拨中继，而宿主只有在下一拍轮询才拿到这个 connect_id，
才去建自己那半条中继链路。两侧 `MOLINK_P2P_LOG` 时间戳直接对上：

```text
viewer 343.463 relay-only connect id <id>
viewer 343.470 relay start outgoing <target>
host   344.448 relay start incoming <id>      # 0.978 s 后才轮到宿主
```

所以首次重连是「当前这一拍的余量」（196–743 ms），之后每个样本几乎正好
1004 ms（上一拍刚过，又要等满一拍）。要把中继重连压到直连量级，得让宿主
在会话结束时就知道对方可能回来，而不是靠 1 s 一拍去撞——这是下一步，
和 QUIC 本身无关。文档保留旧结论仅作纠正记录。

## 字节流中继的 `relay-closed` 通知（0.12.162）

中继服务端在一条链路断开时，会给同一条字节流上的另一侧写一行
`{"type":"relay-closed"}\n`。WebSocket 中继把它当文本帧单独处理（`relay_transport`
里直接匹配），但 QUIC 的 `quic_relay_transport` 过了握手就只把字节喂给内层
MOLK 解析器。这行通知只有 23 字节，比 32 字节的包开销还短，于是它在
`stream_transport::feed` 的缓冲区里一直等不到「够一个包头」的条件——宿主看到
对方已经走了，却要等 `idle_close_ms`（5 分钟）才收尸。表现是：中继会话的
`session.close` 一条都不出现，宿主同时留着采集、会话名额和统计。

现在 `feed` 在**包边界**上看首字节：`M`（MOLK magic）走包解析，`{` 按整行读取
中继通知。`relay-closed` 直接以 `reason="relay peer left"`、`code=1000` 结束
传输；其它非 magic 字节才是「坏包」。跨读拆开的一行会继续等，超过 256 字节
没有换行才报错，所以半包、半行都不会误判。

本机（Ubuntu 26.10，0.12.162）同一中继探针（1 次首连 + 5 次重连）实测：

```text
session.close peer=relay session_id=6UQ-FDU-9MQ close_code=1000 reason="relay peer left" ms=257 auth=1
session.close peer=relay session_id=H53-9ZP-6UM close_code=1000 reason="relay peer left" ms=2 auth=1
session.close peer=relay session_id=T4C-FUJ-ZN4 close_code=1000 reason="relay peer left" ms=1 auth=1
session.close peer=relay session_id=HX2-VB2-BXD close_code=1000 reason="relay peer left" ms=3 auth=1
session.close peer=relay session_id=MKH-HJP-FH2 close_code=1000 reason="relay peer left" ms=1 auth=1
session.close peer=relay session_id=6R8-A54-UZ8 close_code=1000 reason="relay peer left" ms=1 auth=1
```

改前同一探针的宿主日志里 `session.close` 计数为 0（会话一直挂到空闲超时）。
单测 `molink-core-stream-budget-test` 增加 4 组：拆开的通知、通知紧跟在一个包
之后、拆开的 magic 不误判、包边界上的短垃圾立刻关闭（124 checks / 0 failures）。

## 会话结束后的快轮询窗口（0.12.164）

再往上一节的定因走一步：宿主现在在会话结束时就知道「对方可能马上回来」，
不再在空闲的 1 s 节拍里等比。

- `session_controller::finish_close` 在把会话移出 registry 之后调用
  `session_options::poll_pace`（`p2p/pending_pace.h`），打开一个 60 s 的快窗口；
- `p2p_manager` 的 worker 在窗口内按 250 ms 一拍查 pending，并被一次
  `condition_variable` 立刻唤醒开始下一拍；
- 窗口之外仍是 1000 ms：每次 pending 查询都是一条新的 TLS 连接，目录按设备
  限 8 次/秒，空闲时没有必要按 4 次/秒烧；
- 同一 `pending_pace` 通过 `session_options` 传给每个会话，所以中继入口
  （`p2p_manager` 自己建的 controller）和 WebSocket 入口都能开窗。

同一中继探针（1 次首连 + 5 次重连，0.12.164，本机 Ubuntu 26.10）：

```text
relay reconnect 1: welcome 609.2 ms, file round trip 609.8 ms
relay reconnect 2: welcome 248.4 ms, file round trip 248.9 ms
relay reconnect 3: welcome 249.3 ms, file round trip 249.6 ms
relay reconnect 4: welcome 249.0 ms, file round trip 250.3 ms
relay reconnect 5: welcome 248.7 ms, file round trip 249.4 ms
relay reconnect latency p50=249.0ms p95=609.2ms (5 samples, budget 1500ms)
relay probe: PASS
```

改前同一条探针的 5 次重连是 1004–1016 ms（见上一节）。

## 首次重连多出的 600 ms：丢失的唤醒（0.12.166）

上一节把第 1 次多出的 ~600 ms 归给「中继阶梯重建」，实测后这个结论不成立。

**中继本身**：`p2p_manager` 现在为每条入场中继打一行

```text
relay timing <connect_id>: create=4 ms pair=7 ms total=11 ms
```

`create` 是目录 `relay_create` 的往返，`pair` 是从启动中继传输到 `relay-ready`
（QUIC 握手 + 中继配对），`total` 从收到会话通知算起。同一条中继探针的 6 条
会话里三者都在 **2–9 / 3–11 / 5–18 ms**，并行预建中继最多省下十几毫秒，不值得做。

**宿主轮询**：`pending sessions: N (after 1018 ms of a 250 ms cycle)` 暴露了真因。
会话结束时 `finish_close` 会 `notify_all` worker，但这次通知落在 worker 已经醒着
的窗口里（两次轮询之间），条件变量的通知没有接收者就丢了；worker 仍按空闲
1000 ms 的节拍各睡 500 ms，两拍后才再次查询，重连正好撞在这段余量里。

修法是给 worker 加一个唤醒闩：`poll_now_` 置位后由 `wait_for` 的谓词看到，
即使通知来晚也不会丢；醒来后重读 `pace_->interval_ms(now)` 再决定是否立刻轮询，
不再沿用睡眠前算好的间隔。

同一探针（1 次首连 + 5 次重连，本机 Ubuntu 26.10，0.12.166）连跑三次：

```text
relay reconnect latency p50=261.0ms p95=265.0ms (5 samples, budget 1500ms)
relay reconnect latency p50=263.8ms p95=266.5ms (5 samples, budget 1500ms)
relay reconnect latency p50=269.5ms p95=278.5ms (5 samples, budget 1500ms)
relay probe: PASS
```

第 1 次重连不再单独变慢（609–693 ms → 265–279 ms），其余样本仍在 250 ms
节拍上。宿主侧 `MOLINK_P2P_LOG` 的因果变成：

```text
session ended: fast pending poll window open
pending sessions: 1 (after 9 ms of a 250 ms cycle)
relay timing <id>: create=3 ms pair=3 ms total=6 ms
```

`after 9 ms` 就是唤醒闩生效的证据：关闭后立即查了一次 pending。


窗口只在进入和退出时各打一行（`pending poll: fast window, 250 ms` /
`pending poll: idle, 1000 ms`），不按拍刷日志。单测
`molink-core-pending-pace-test` 覆盖窗口边界（第 64999/65000 ms）、第二次会话
结束续窗和唤醒回调（13 checks / 0 failures）。

## 16. 端到端断言：控制/文件是否真跑在 QUIC 上（M3-5）

`tools/quic_dataplane_assert.py` 只读已采集的 core 日志，不启动进程。采集：
`MOLINK_P2P_LOG=1 molink-core --relay ... 2>&1 | tee /tmp/m3relay/host.log`，
再跑 `python3 tools/quic_dataplane_assert.py --log /tmp/m3relay/host.log`。
期望两行，顺序算数（会话行必须在成功的 QUIC 尝试之后）：
`relay attempt protocol=quic result=ok reason=ready`、
`session transport=quic-relay path=relay protocol=quic`；直连 HTTP/3 的替代判据是
`session transport=http3 path=direct protocol=quic`。失败时退出 1 并打印全部
`relay attempt` 行与前 5 条 `session transport` 行：先看 QUIC 是否
`result=fail reason=timeout`（端口/证书/中继不通），再看会话是否落在
`tcp-relay`/`ws-relay` 并紧跟 `session transport.fallback`。`--selftest` 用内联
日志验证成功、回落与顺序错误各判定，无需宿主即可验证脚本本身。

`--selftest` 的判据覆盖：中继 QUIC → `quic-relay`、中继 QUIC → `http3`、
中继 QUIC → 直连 `http3`（§16 的替代判据）、QUIC 全失败回落 ws、QUIC 成功但会话
落在 `tcp-relay`、只有会话行没有尝试行、以及**会话行出现在尝试行之前**（属上一条
连接，不算数）。最后一项是脚本存在的理由：顺序错了，日志看起来仍像“跑在 QUIC 上”。
失败的诊断只列前 5 条会话行并以 `... N more` 收尾，重连历史再长也不会埋掉结论。
`--log` 可接 `-` 从标准输入读，便于把 `MOLINK_P2P_LOG=1 molink-core ... 2>&1 |`
直接管进断言而不用先落盘。
