# moLink 媒体传输重构计划

> 状态：Phase 0–4 主体已落地（0.13.3）；剩余开放项见 §4 未勾选条目与 `docs/webrtc-spike.md`
> 更新：2026-12-21
> 当前基线：`50c531c5`（0.13.3）

## 1. 目标

moLink 将远程桌面会话拆成独立的逻辑通道，并为每个通道选择适合的承载方式：

- **视频**：优先 WebRTC 视频轨道；原生端可使用 UDP/QUIC datagram；兼容路径使用 JPEG/AV1/tile over WebSocket。
- **控制**：优先 WebRTC DataChannel 或 QUIC stream；必须可靠、有序、低延迟。
- **文件**：只使用可靠、有背压的 QUIC stream、WebRTC reliable DataChannel、WebSocket 或 TCP。
- **音频**：独立于视频调度，优先实时通道，不能被文件队列阻塞。

WebSocket/TCP 保留为兼容和文件传输路径。视频不会因为线路暂时拥塞而无限排队；过期视频帧应丢弃并通过关键帧反馈恢复。

## 2. 当前代码基线

当前版本已经具备：

- 增量 tile、AV1 patch、AV1/VP9/VP8/H.264 stream 与 JPEG stream。
- AV1 编码时间预算、QP 调整、降采样和客户端 viewer health 反馈。
- libjuice ICE/UDP 直连、UDP relay、QUIC/TCP/WebSocket relay ladder、WebTransport。
- 文件数据在 `switchable_transport` 中倾向可靠 relay；control/video/audio/file 四类通道各有写窗口、背压与 `backlog_bytes`/`control_backlog_bytes` 读数，旧的无通道发送接口按 MOLK 包头分类到通道。
- 浏览器页面在 `welcome.webrtc=true` 时直接使用 `RTCPeerConnection`（H.264 RTP 视频轨加 `molink` / `audio` / `file` 三条数据通道）；页面发往主机的控制文本优先走 `molink` 通道，主机发往页面的控制消息仍走会话 socket。

当前限制：

- QSV / AMF / VAAPI / VideoToolbox 未接入；H.264 只有 NVENC，其余流编码走 CPU（SVT-AV1、libvpx）。
- WebRTC 默认构建关闭；发布包里 Linux / Windows 开启 `MOLINK_ENABLE_WEBRTC=ON`，macOS 与 Win7 x86 不开；没有 H.264 流编码器的主机不建轨，AV1-over-RTP 未做。
- `molink` DataChannel 只承载页面→主机的控制文本，主机→页面的控制与瓦片仍在会话 socket。

## 3. 目标架构

```text
capture
  -> video pipeline
       -> H.264 hardware
       -> AV1
       -> JPEG/tile fallback
  -> session channels
       -> control
       -> video
       -> audio
       -> file
  -> transport policy
       -> WebRTC P2P/TURN
       -> WebTransport/HTTP3
       -> native QUIC/UDP
       -> WebSocket/TCP fallback
```

`session_controller` 只负责会话生命周期、鉴权和消息路由；编码、媒体调度和线路选择分别由 video pipeline、channel scheduler、transport policy 负责。

## 4. 开发阶段与验收标准

### Phase 0：基线和通道边界

- [x] 同步并确认最新代码基线。
- [x] 建立 `control/video/audio/file` 逻辑通道标识。
- [x] 所有会话发送路径使用通道 API。
- [x] 为通道选择和发送失败增加单元测试。

验收：旧 transport 实现无需改动即可编译，现有协议测试全部通过。

### Phase 1：通道调度

- [x] 在 transport 上增加通道能力声明。
- [x] 视频、控制、音频、文件使用独立队列和背压预算。
- [x] 视频队列只保留最新帧和必要关键帧。
- [x] 文件发送在 transport 拒绝入队时保留 offset，后续 pull 可重试；新增回归测试。
- [x] scheduler drain 在某通道底层背压时仅暂停该通道，其余通道仍按优先级发送；新增隔离及后续重试测试。
- [x] 调度器压力回归模拟持续文件通道背压：填满有界文件队列、验证控制消息继续发送，并确认释放背压后全部文件消息重试成功。
- [x] 慢接收端下验证真实 transport 文件队列隔离，并完成端到端 relay 压力测试
      （`backend/tests/relay_channel_pressure_test.cpp`：真实 `relay_transport` +
      真实 loopback WebSocket 接收端）。
- [x] 旧接口按 MOLK 包头分类到通道，未迁移调用方（浏览器代理）不再挤进 control 队列。
- [x] `relay_transport` 按在途字节数做背压：libuvcpp 的 ws 客户端本身无界入队且永远返回成功，
      没有这一层调度器的预算在 relay 路径上不生效。
- [x] 写窗口给文件通道留保底份额：`relay_write_fits()` 的 `file_share` 从 bulk 窗口里
      扣出一块视频够不到的额度（`relay_transport` 传 128 KiB），视频饱和时文件分块仍有
      在途空间；直接 WebSocket 路径没有这个调度器，改由 `ws_transport::pending_bytes()`
      把内核发送队列算进在途，并用控制 `ping` 队列探针约束不发 `frame_ack` 的观众
      （文件份额 56–78%），见 2026-12-18 条目。直连 TCP 的主机侧与观众侧队列也按同一口径
      限额（视频让出 256 KiB 文件份额、控制预留 256 KiB），见 2026-12-18 条目。直连
      WebSocket 的 file/control/audio 写入同样按通道限额（视频 256 KiB、文件份额 256 KiB、
      控制预留 128 KiB），h2 扩展 CONNECT、h3 WebSocket 与宿主侧框架会话适配器
      `web_ws_transport` 写入共用同一份 `ws_send_window` 规则，见 2026-12-19 条目。

验收：模拟丢包、慢接收端和大文件传输时，视频延迟不会随文件队列线性增长；文件入队失败不会跳过数据，并有自动化测试覆盖。

### Phase 2：视频 push pipeline

- [x] tile 模式保留 pull 兼容（没有在 hello 里声明 `video_push` 的客户端行为完全不变）。
- [x] AV1/JPEG/H.264 模式加入固定发送时钟（`capture/video_push.h` + supervisor 推送线程）。
      实现上不区分解码模式：声明了 `video_push` 的会话在所有模式下都由主机定时发动，
      因为按帧往返在 tile 模式下同样存在；经典拉取路径留给未声明的客户端。
- [x] 编码中最多保留一帧，过期 P 帧直接丢弃：编码在采集线程内串行执行（一次只编一帧），
      推送每次只取 `latest()`，中间帧不会被排进发送队列。
- [x] 关键帧请求、编码时间、发送队列和接收端反馈形成闭环：
      发送失败不再推进 `last_capture_seq`，而是回到“无图像”并请求关键帧；
      viewer 报告的绘制帧率持续低于时钟时时钟减半，恢复后逐级回升；编码超预算的
      QP 自适应沿用原有路径。
- [x] 真机验收·窗口拖动：`tools/drag_probe.py` 在真实 Chrome 里按住左键扫过画面，
      用宿主自己的 `input.drag` 时间线判「一次开始 / 一次结束 / 全程不断档」，再把
      capture→picture 这一段的年龄单列一行；`tools/drag_compare.py` 把两次运行按
      「相对 25% 且绝对 5 ms」双阈值比对，Functional 的 `drag` job 每次先跑自检再真拖。
- [x] 真机验收·滚动：`tools/scroll_probe.py` 在宿主桌面放一个真正可滚动的窗口
      （kiosk Chrome + 400 行长页，CDP 读 `scrollY` 与 wheel 计数），观众侧用真实页面
      每 80 ms 发一个 100 px 滚轮（正好一个 notch）；判据是**应用侧**收到的 notch 数
      （≥90%）、`scrollY` 真的前进、滚动窗口内画面不停（帧间间隔 ≤4 s，帧率本身只
      记录不判定——2 vCPU 的 CI runner 满屏滚动时只有 0.5 fps，桌面机 25 fps，那是
      机器不是代码）、会话不重连、
      停手后 `scrollY` 不再漂移；停手 0.5 s 之后的静止画面不算停帧（否则每次都会
      因空闲而红）。本机（Xvfb :99，x11-shm/xtest）实测：101 个 notch 全部到达，
      滚动 12120 px（120 px/notch），capture→picture median 14 ms / p95 85 ms /
      max 115 ms，最宽帧间隔 124 ms，会话 1 次 → PASS；`--rows 1`（窗口无内容可滚）
      作反向对照，40 个 notch 全到但 0 px，判 FAIL 退出 1，并同时报出「4.5 s 画面没动」。
      注意：Wayland 会话里 XTest 的注入到不了 X11 应用（实测点击/滚轮到页面 0 次），
      这条验收要在 Xvfb 这类真 X11 显示上跑。
- [x] 真机验收·视频播放：`tools/video_probe.py` 在宿主桌面播一段真实影片（ffmpeg 生成
      60 s VP9 `testsrc2`，kiosk Chrome 全屏播放），观众侧真实页面只收不看人；判据分两半：
      宿主自己的 `requestVideoFrameCallback` 证明影片真的在放（呈现帧数、媒体时钟推进、
      解码无长停），页面侧的 capture→picture 年龄与帧间隔证明画面跟得上且延迟有界。
      本机（Xvfb :97，x11-shm/xtest，机器当时被 Oracle/SQL Server 换页压到只剩 0.5 fps）
      实测：宿主 300 帧呈现、媒体时钟 10.0 s 全推进、最大呈现间隔 51 ms；观众侧捕获→画面
      median 13 ms / p95 91 ms / max 91 ms，会话 1 次 → PASS；`--paused`（影片加载但不播）
      作反向对照，宿主 0 帧、媒体时钟 0 s，判 FAIL 并指出「宿主没在放」，而不是怪传输。
      帧率只记录不判定：2 vCPU 的 CI runner 满屏播片比桌面机慢一个量级，和滚动验收同一条理由。
      失败时探针另外打印**宿主进程自己的结局**（`host process: died on signal 6`）与进程输出里
      的证据行（页面的 `client-log`、宿主的 `app.crash`、`host: push` 计数），报告里也存
      `host_exit` / `host_output`；宿主中途死掉时第一条 problem 就是「the host core died」，
      不再把「0 帧」读成传输问题。崩溃转储（`config/crashdumps/*.txt`，带返回栈）随
      `video-report-linux` 一起上传。这条是 0.12.303 的首轮红字暴露出来的：那份日志里
      `frames_captured=44 frames_encoded=44 frames_sent=4`，紧接着一行
      `app.crash signal=6`，而报告只说了「画面停了」。

- [x] 后台标签页：页面在可见性变化时发 `{"type":"video-push","on":false/true}`，
      隐藏时把会话交还给自己的 1 Hz 拉取，回到前台再交回给主机时钟。
      不开新状态，复用同一个 `video_push` 标志；跳过的帧由序列图和 tile clock 修复。

验收：窗口拖动、滚动和视频播放时，端到端延迟保持有界，显示帧率平稳。

### Phase 3：硬件视频编码

- [x] 统一 `video_encoder` 接口（`capture/video_encoder.h`）：
      `video_codec`（av1_patches / av1_stream / h264_stream）+ `video_encoder` 基类，
      `av1_encoder` 与 `av1_stream_encoder` 都从它派生，未实现的那一半返回 false；
      `video_encoder_backends()` 列出本机后端及其覆盖的等级；`video_ladder()`
      给出观众可解、按优先级排列的等级，capture 依次尝试直到能创建编码器。
      单元测试 `video_encoder_test`。
- [x] NVENC 低延迟流同时支持 **AV1 与 H.264**（`nvenc_stream_encoder`）：
      H.264 用 Baseline/CAVLC、无 B 帧，IDR 才带 SPS/PPS，Annex-B 输出，页面用 WebCodecs 解；
      编码器选择走 `choose_stream_codec()`：全员可解 AV1 → AV1，否则全员可解 H.264 → H.264，
      两者都不齐 → 留在 tile。hello/welcome 新增 `h264_stream` 能力，协议新增 `codec::h264_stream`。
- [x] AV1 低延迟流接入 NVENC（`nvenc_av1_stream_encoder`）：
      `gopLength` 无限、无 B 帧、只在请求时发 IDR，P 帧不重复序列头；
      `fallback_av1_stream_encoder` 在 GPU 连续失败 3 次后整体切到 CPU，
      切换的第一帧强制关键帧（参考链不是 GPU 的），单帧失败则当场用 CPU 重编，
      不丢帧。`device="auto"` 时优先 GPU，主机设置仍可钉死 `cpu-svt`。
      已有 `av1_stream_fallback_test` 覆盖切换逻辑。
- [x] Windows/Linux H.264：NVENC（与 AV1 同一个 `nvenc_stream_encoder`）。
- [ ] H.264 的 QSV / AMF：需要 oneVPL / AMF SDK。Linux 与 210 上都没有头文件，未编写。
- [ ] Linux H.264：VAAPI。构建机没有 `va/va.h`，未编写；接入点是 `make_stream_encoder()`
      的另一个分支，接口不需要再改。
- [ ] macOS H.264：VideoToolbox。没有 macOS 构建环境，未编写。
- [x] AV1/JPEG/tile 作为明确回退等级：`video_ladder()` 排定 AV1 流 → H.264 流 → AV1 patch，
      都不可用时 capture 留在 tile/JPEG；捕捉路径按这条链取第一个能创建的编码器。

验收：编码器切换不改变 session controller 和前端通道协议。

### Phase 4：WebRTC

> 主机侧媒体栈用 **libdatachannel 0.22.6**（自带 libjuice，与原生 P2P 同一套 ICE）。
> 它是可选依赖：`-DMOLINK_ENABLE_WEBRTC=ON` 才编译，默认构建不受影响。

- [x] 增加浏览器 WebRTC 信令和能力协商：hello/welcome 的 `webrtc`、`ice_servers`，
      控制消息 `rtc-offer` / `rtc-answer` / `rtc-ice`，信令始终走原会话 socket。
- [x] 视频使用 WebRTC Video Track：主机是 offerer，声明一条 send-only 的 H.264 轨
      （PT/SSRC 在 SDP 里固定），`H264RtpPacketizer` 直接吃 NVENC 的 Annex-B 输出；
      页面把收到的视频帧画进原来的会话画布，光标、输入映射、全屏都不用改。
- [x] 控制使用可靠 DataChannel：主机创建 `molink` 通道，页面在通道打开后优先用它发控制消息，
      主机侧 inbound 文本走同一条 `on_text` 路径。
- [x] TURN：`MOLINK_TURN_URL` 配置，同时写进 welcome 的 `ice_servers`，两端用同一组服务器。
- [x] PLI/FIR：视频轨上挂了 `rtc::PliHandler`，收到就调 `capture->request_keyframe()`；
      NACK/REMB 由 libdatachannel 自己处理。浏览器侧表现仍需真机验证。
- [x] WebSocket 保留兼容回退：没有 `webrtc` 能力、或 offer/answer 失败时，一切照旧走 MOLK。
- [x] `welcome.webrtc` 只在**真能出画面**时为真：构建带媒体栈**且**本机有可用的
      H.264 流编码器（`rtc_track_usable()`，`video_mode.h`）。没有编码器时
      `webrtc=false`、主机不发 `rtc-offer`、`codecs_refused` 点名 `h264`，页面留在
      tiles，而不是建一条连上就黑的轨道；`start_rtc()` 里同一判定再兜一次，旧页面
      即使不读这个字段也拿不到空轨道。`tools/smoke_webrtc_offer.py` 正反两向都断言。

验收：浏览器能在 P2P、TURN 和 WebSocket 回退之间自动选择，并显示当前路径。

### Phase 5：WebTransport/QUIC

> 主机侧用 libuvcpp **1.9 批次**的 `uvcpp_h3_wt_session`（draft-13）。必须用 1.9 构建
> libuvcpp：1.8.9 没有这个类型。构建时自动探测 `include/http3/uvcpp_h3_wt_session.h`，
> 有就编 `wt_transport`，没有就完全跳过（默认发布用的 1.8.9 不受影响）。

- [x] datagram 承载低延迟数据：`wt_transport` 把 video 通道的帧切成 MTU 大小的
      H3 datagram（8 字节分片头：帧号 / 片号 / 片数），接收端按帧号重组；缺片就整帧丢弃，
      由已有的关键帧/修复回路兜底。超过 256 KiB 的帧（关键帧）改走可靠流。
- [x] stream 承载文件和控制：一条双向流按 MOLK 包头长度分帧，控制/音频/文件都走它，
      与 QUIC 数据流共用 `stream_transport` 的分帧代码。
- [x] 原生端优先 QUIC stream/datagram：原生路径本来就优先 QUIC；WebTransport 是浏览器侧
      的 H3 封装，两者在 `wt_transport` 里共用同一套通道语义。
- [x] 为旧版本客户端保留协议版本协商：WebTransport 是独立入口（h3 上的
      `:protocol = webtransport`），没升级的客户端继续走 WebSocket/QUIC，协议版本不变。
- [x] 浏览器端：`frontend/src/lib/webtransport.ts` 用 `new WebTransport()` 连接，
      证书通过 `serverCertificateHashes` 固定（welcome 里新增
      `webtransport: {port, sha256}`）。可靠流按 MOLK 包头长度分帧收发控制消息，
      datagram 按 8 字节分片头重组视频。页面收到 welcome 后在后台开会话、发 hello，
      拿到 WebTransport 上的 welcome 后关闭原 WebSocket 并把收发切过去；任何一步失败
      都继续用 WebSocket。
- [x] 浏览器能接受的证书：core 另外生成 `tls/webtransport.crt`（ECDSA P-256，13 天），
      剩不到 2 天时自动轮换；它跑在独立端口 **28424**（`kDefaultWebTransportPort`，
      `--webtransport-port` 可改、也会从 `settings` 的 `webtransport_port` 读），
      不与 http3/quic 端口冲突，也不与发现信标的 UDP 28423 冲突（同端口时监听会以
      `-98` 失败，浏览器端点永远不广播）。`welcome` 只在监听真的起来时才广播。
- [x] 浏览器实机验证通过（2026-12-13）。根因是**服务端的 HTTP/3 SETTINGS 没有
      通告 WebTransport**，不是证书、端口或 QUIC 握手。定位过程与修复：
      1. Chrome 157（headless）与本机 core 之间 QUIC 握手**已经完成**
         （netlog `QUIC_SESSION_HANDSHAKE_DONE_FRAME_RECEIVED` 之后进入
         `ENCRYPTION_FORWARD_SECURE`），紧接着
         `QUIC_SESSION_WEBTRANSPORT_CLIENT_STATE_CHANGED {"error":
         {"details":"net::ERR_METHOD_NOT_SUPPORTED","net_error":-322}}`；
         宿主侧一次 `on_connect_request` 都没进 —— 浏览器根本没发那条
         `:protocol = webtransport` 的 CONNECT。
      2. 用 aioquic 直连 WebTransport 端口读服务端控制流，SETTINGS 只有
         `0x1=4096`、`0x6=65536`、`0x7=100`、`0x33=1`(H3_DATAGRAM)、
         `0x8=1`(ENABLE_CONNECT_PROTOCOL)。draft-ietf-webtrans-http3 §3.1 规定
         客户端在收到该设置之前不得发 WebTransport 请求，Chrome 对缺这一项的
         连接直接判 `ERR_METHOD_NOT_SUPPORTED`。
      3. nghttp3 1.18 既不解析也不发送这几个标识（上游 issue #424 拒绝加），
         所以在 libuvcpp 那份 nghttp3 副本上按上游自己的版本化机制补了一版
         （`NGHTTP3_SETTINGS_V5`，一次发六个 codepoint 覆盖 draft-02 到
         draft-17），对外是 `uvcpp_h3_connection::set_webtransport_max_sessions()`。
         宿主在 `h3_ws_listener` 里与 `set_h3_datagram_enabled(true)` 并列打开，
         CMake 按头文件探测（`MOLINK_HAVE_WT_SETTINGS`），老 libuvcpp 不带这一格
         照旧能编。
      4. 实测同一份 core：aioquic 读到 SETTINGS 里六个标识全部在位
         （`0x2b603742=1`、`0x3c48d522=1`、`0xc671706a=1`、`0x14e9cd29=1`、
         `0x2c7cf000=1`、`0x20b8933b=1`，SETTINGS 载荷 49 字节），
         `tools/webtransport_probe.py` 判 PASS：页面 `ready` 8–16 ms、双向流可开、
         datagram 可用，宿主日志 `session transport=webtransport path=direct
         protocol=webtransport`。
      5. **发布口径**：`UVCPP_REF` 从 `v1.9.1` 抬到 `v1.16.0`（该 tag 带
         `set_webtransport_max_sessions()`），Linux 装机包因此
         `MOLINK_HAVE_WT_SETTINGS=1`，浏览器互操作随包可用；`release-desktop`
         的 libuvcpp 步骤加了硬门禁——装好的前缀里没有这个 setter 就以
         `webtransport-settings` 失败，版本被降回去时不会再默默发出连不上的包。
         仍按老口径的两处：Windows 走 `UVCPP_VERSION` 预编译归档（当前 1.12.0，
         等 libuvcpp 发出 1.16.0 的 msvc 归档再抬），macOS 的 release 步骤只开
         `WEB/WEBAPP/OPENSSL`、不开 HTTP3，本就不带 WT。
- [x] 浏览器验收有了可自动判定的探针：`tools/webtransport_probe.py` 起宿主、
      确认 UDP 端点已绑、用 `serverCertificateHashes` 让真实 Chrome 开一条
      WebTransport 会话，并把结论拆成两腿（`page` 是否 `ready`、宿主是否写出
      `session transport=webtransport`），失败时点名是哪一腿。
      `--self-test` 用合成页面/日志校验判定逻辑（5 个用例），不需要 core 和
      浏览器。跑法：
      `python3 tools/webtransport_probe.py --core <支持 WebTransport 的 core>
       --web-root frontend/dist`。2026-12-13 起它在本机判 PASS（`ready` 8 ms、
      双向流与 datagram 都可用、宿主写出 `session transport=webtransport`）。
      仍不接进 Functional 作业：它要真实 Chrome 与一个监听了 UDP 的端点，
      在 CI runner 上失败时最难分辨的是"环境没有浏览器"还是"协议退步" ——
      等 WT 有原生客户端覆盖再考虑，理由记在这里而不是靠记忆。
- [x] WebTransport 断开回退：会话或通道断开时页面用 resume token 重开原 WebSocket
      继续（不需要新的接入码），并在本次页面生命周期内不再尝试 WebTransport，
      避免在两种传输之间来回切换；WT 尚未接管时失败则直接沿用还开着的 socket。
- [x] 音频实时通道：WebRTC 上另开一条 **unreliable + unordered** 的 `audio` 数据通道
      （`maxRetransmits = 0`），`send_audio` / `send_voice` 优先走它；WebTransport 上音频
      走 datagram（与视频同一分片格式，帧头新增 1 字节 channel，音视频各自重组），
      不再排在文件字节后面。
- [x] 文件独立通道：WebRTC 另开一条可靠有序的 `file` 数据通道；WebTransport 另开一条
      双向流（首字节 `0x02` 标记，其后同样是 MOLK 分帧），主机与页面各有一套独立的
      分帧实例。`send_file_chunk` 优先走它，通道没开时回落到会话 socket / 控制流。
- [x] libuvcpp 服务端 `accept()` 不触发 `on_open` 的缺陷：已修复并合入 libuvcpp
      master（`a6fc56b`，`http3_webtransport_func` 加了断言）。molink 侧同步改成用
      `on_open` 的回调参数取会话（`state->wt` 那时还是空的）。

## 5. 当前变更记录

### 2026-12-22（流模式覆盖冲突回退平铺，只声明 H.264 的观看端不再收不到帧）

- 0.13.36 起 supervisor 的编码器门在 `video_mode=stream` 且观众声明了解码器却无可用 plan
  （覆盖冲突：观众只声明 H.264，而本机只有 VP9/AV1 编码器；或本机没有流编码器）时仍保留
  主机编码器并保持兜底 ladder，捕获层继续产出观众解不了的流；会话层 `stream_payload_for`
  对该观众返回空、`stream_only_mode()` 又挡住平铺帧，观看端一帧都收不到。CI 的
  `quic_probe --video-soak`（hello 只声明 H.264）与 Windows 功能套件的桌面会话
  （hello 不声明编码器、主机无流编码器）因此自 0.13.36 起连续失败，main 上的 `Functional`
  一直是红的。
- `evaluate_stream_gate` 恢复 0.13.3 的规则：`declared_without_plan` 的覆盖冲突（所有在线
  观看端都声明了解码器、却没有可用 plan）不保留编码器、关闭兜底 ladder（安全桌面例外，它
  不能平铺）；有观看端不声明编码器（旧端 / 探测未上报）或没有 plan 时仍保留本机全部编码器，
  流模式不平铺。supervisor 在冲突且非安全桌面时关闭本 tick 的 `stream_always`，捕获层于是
  走平铺。
- `stream_only_mode()`（`capture_base` 与 `capture_switch`）要求允许的编码器集合非空：主机
  完全没有流编码器时捕获层回滚到平铺，会话层不再拦平铺帧。
- 证据：本机合成源复现（`video_mode=stream`、`stream_codec=auto`，6 秒）改前只声明
  `h264` 的观看端 0 帧，改后 112 帧平铺；只声明 `vp9` 与不声明编码器的查看端仍是 160+ 帧
  VP9 流。CI 同参数的 `tools/quic_probe.py --core build-quic/molink-core --no-bootstrap
  --loss 0.03 --reorder 0.01 --video-soak 8 --min-frames 20` 改前
  `FAIL: no video frame arrived in 8 s`，改后
  `video: 120 frames in 8.0 s (15.0 fps), max gap 157 ms, 163.1 KiB/frame, first frame 123 ms`
  与 `quic probe: PASS`；`tools/stream_probe.py` `STREAM PROBE: PASS`（92 vp9 帧、0 回滚）；
  `ctest` 142 项 142 通过（6 项环境 skip）；`video_mode_test` 的覆盖冲突用例改为断言回退平铺。
- 版本 0.13.40。

### 2026-12-21（X11 分屏探针改从 /healthz 读采集后端）

- `tools/display_probe.py` 在 `--source x11` 下判断采集后端时，原来只读 core 的
  `--print-ready` stdout 行；`/healthz` 一应答探针就去读，ready 行有时还在 core 的 stdio
  缓冲里，于是 CI 上误报 `FAIL: X11 capture backend in use ()`（core 日志里的 ready 行
  明明写着 `"capture":"x11-shm"`）。
- 改为读 `/healthz` 的 `services.capture`（免认证、与监控同一答案），仅在旧 core 不带
  `services` 时回退到 ready 行；同步补一条 CI 步骤描述。
- 版本 0.13.8。

### 2026-12-21（X11 多屏验收拆出同宽虚拟屏，1920 屏上分屏探针跑不通）

- `tools/display_probe.py --source x11` 用 `xrandr --setmonitor` 把运行中的 X 屏幕拆成 N 台
  虚拟屏，再断言各屏宽度互不相同（切换要在帧尺寸上可辨）。旧拆分把每段向下取 8 的倍数、
  余数归最后一段：1920 宽的屏幕拆成 960 + 960（2560 → 1280 + 1280、3840 → 1920 + 1920），
  探针自己的 `monitors have distinct widths` 断言在真机验收路径上必然失败；CI 只跑合成源，
  所以这条路径一直没有暴露。
- 新增 `split_monitor_widths(width, count)`：前 count−1 段在 8 像素网格上依次比份额小
  8、16…，余数仍归最后一段。1920 → [952, 968]、2560 → [1272, 1288]、1366 → [672, 694]、
  1920 三屏 → [624, 632, 664]，总和不变、互不相同、均大于 0；屏幕过小仍报错。
- 证据：
  - `python3 tools/display_probe.py --self-test` → `self-test: PASS (0 failed)`，新增 12 项：
    7 组宽度拆分、1920 的结果是 [952, 968] 而非旧的 [960, 960]，以及用 Xvfb 形状的假
    `xrandr` 跑 `X11Monitors.create()`，得到宽度 `[952, 968]`、偏移 `[0, 952]` 和两条
    `--setmonitor` 的几何串。
  - `.github/workflows/functional.yml` 的 `linux` 作业新增
    `xvfb-run -a -s "-screen 0 1920x1080x24" python3 tools/display_probe.py --source x11`，
    让真机分屏路径（X11 采集 + XRandR 虚拟屏）每个 PR 在 1920 宽屏上跑一遍。
  - `./tools/check-version-sources.sh` 报 0.13.8；platform branches / includes 通过。
- 版本 0.13.8。

### 2026-12-21（Android 探针接受主编码器互换后的同一档 rung）

- 0.13.2 让 `tools/android_viewer_probe.py` 的次级编码器判定接受「主编码器重建到
  第二观看端的编码、Android 那一路降为次级」的顺序，但同一探针的 `/api/stats`
  断言仍要求两行分别落在两个 rung 上（`set(by_codec) == {android_codec, other_codec}`），
  且按 codec 建字典，同一 rung 的两行会被合并成一行。页面的 WebCodecs 探针在连上
  之后才出结果，`setStreamCodecCapable()` 会带着新的能力重发 hello；宿主因此把主编码器
  重建为第二观看端的 rung（`action=rebuild reason=codec` + `:: switched`），Android
  会话随后改收主编码器。2026-12-21 的 main push `Functional` android 作业就是这样失败的：
  `android session: stream_codec=vp8 ...`，第二个观看端（VP9）连上后 diag 依次为
  `vp9 built` / `vp8 built secondary` / `vp8 promoted` / `rebuild reason=codec vp9` /
  `:: switched` / `vp8 built secondary`，`/api/stats` 两行都是 `vp9`，
  `FAIL: /api/stats lists two sessions on different rungs (['vp9'])`。
- `primary_swapped_to()` 从 diag 的 `action=rebuild reason=codec` + `:: switched` +
  被降级 rung 的 `:: built secondary` 判定这次互换，`secondary_encoder_verdict()` 复用；
  新增 `final_rung_verdict()`：两行都必须落在两个 rung 之内、第二观看端的 rung 必须出现、
  未互换时两个 rung 都要有；互换后允许两行都在新主编码器上（Android 也声明了它），
  也允许 Android 留在降级 rung。`each session counts its own stream frames and bytes`
  改为遍历两行（以前按 codec 建字典，同 codec 时只看得到一行）。
- 探针新增 `--self-test`（11 项）：两种顺序的判定、互换后两行同 rung / 各一 rung、
  未互换时的单一 rung、缺第二观看端 rung、非法 rung、只有一行；
  `tools/ci_android_session.sh` 在真机探针前先跑它。
- 证据：
  - `python3 tools/android_viewer_probe.py --self-test` →
    `android viewer probe self-test: PASS (11 checks)`。
  - 本机用真实宿主复现（不经模拟器）：协议观看端先只声明 VP8，第二个只声明 VP9，
    随后第一个重发包含 VP9 的 hello；`/api/stats` 两行都是 `vp9`（81 / 62 帧），
    diag 与 CI 失败的六行同型（`vp8 promoted` → `action=rebuild reason=codec vp9` →
    `:: switched` → `vp8 built secondary`）；旧断言 `set(codes) == {vp8, vp9}` 为
    `False`，`final_rung_verdict(rows, "vp8", "vp9", swapped=True)` 为
    `True (/api/stats follows the swapped primary: both sessions on VP9)`，
    同一行数据传 `swapped=False` 时为
    `False (the primary stayed VP8 but /api/stats lists ['vp9'])`。
  - `tools/check-version-sources.sh` 报 0.13.6；platform branches / includes 通过。
- 版本 0.13.6。

### 2026-12-21（流模式固定编码器不回退平铺，补次级编码器关键帧）

- `video_mode=stream` 与 `stream_codec=auto` 在还没有观众 plan（没有 hello 解码器声明、
  plan 晚到或旧端不声明）时按主机后端能力兜底 ladder（`host_fallback_stream_ladder`），
  不再因为 ladder 为空回退平铺；声明了解码器却没有可用 plan 的观众仍保留平铺兜底
  （`declared_without_plan`）。"仅使用视频流" 走 `try_force_stream()`：尊重 rollback
  冷却与 500 ms epoch 最小间隔，无编码器回滚后闩锁在平铺，直到允许的编码器集合或主机
  设置变化。
- 流模式（`stream_only`）下 `encode_capture_frame` 编码失败不再生成空平铺包；自适应
  模式保留原来的平铺回退。`held` 帧跳过 publish 且不消耗 seq；启动时即应用持久化的
  视频模式。
- 加入观看端（`request_keyframe()`）时除主流外同时置位 `secondary_keyframe_pending_`，
  次级编码器也产出关键帧：此前二级 VP8 首帧是非关键帧，只解 VP8 的观看端在建立时拿不到
  可解码的首帧。
- 证据：本机 `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j4` 143 项
  `100% tests passed, 0 tests failed`（新增 `stream_policy` / `video_encoder` /
  `video_mode` / `frame_hold` 用例）；`tools/quic_probe.py`（TLS + VPX 构建）
  `video: 67 frames ... PASS`；`tools/page_viewer_probe.py`（Xvfb）`PAGE VIEWER PROBE: PASS`
  （vp8 63 帧）；`tools/multi_viewer_probe.py` `PASS`；`tools/stream_mode_probe.py`
  三个场景 `PASS`。PR #930（0.13.3）合并前 android / drag / linux / platform-gates /
  version-sources / windows 全绿。
- 版本 0.13.3。

### 2026-12-21（代理路径端口转发的文本也走文件通道）

- 0.13.1 把宿主侧端口转发（`session_forward_link`）的 `forward-open` / `forward-close`
  放进文件通道，但浏览器代理路径的 `port_forward_bridge::link` 仍把文本固定在
  `transport_channel::control`，注释写的是旧限制「纯 WebSocket 中继只接受 control
  文本」。该限制已随 0.13.1 取消（`relay_transport`、`stream_transport`、
  `wt_transport` 等都接受文件通道文本）。
- `connect_proxy` 会把 `port_forward_bridge` 挂到 `switchable_transport` 上：P2P 切换后
  `send_data` 的 `FORWARD_DATA` 按设计固定在中继的文件通道，而 `send_text` 的
  `forward-open` / `forward-close` 却走 `active_`（ICE），两条路又分家；在共享队列上
  控制队列先于文件队列 drain，`forward-close` 也可能越过后面的文件字节。
- 改法：`port_forward_bridge::link::send_text` 改为 `send_text(transport_channel::file,
  text)`，与 `session_forward_link` 和 `FORWARD_DATA` 同一通道。测试里的
  `test_session_transport` 记录每次文本/二进制发送的通道，`test_session_bridge` 断言
  `forward-open` 与 `FORWARD_DATA` 都在 file 通道。
- 证据：
  - `env -u LD_LIBRARY_PATH ./build-legacy/molink-core-port-forward-test` 输出
    `172 checks, 0 failures`（新增 2 项断言）。
  - 反向验证：把 `send_text` 改回 `control` 重编，同一用例报
    `FAIL: forward-open travels on the file channel, like FORWARD_DATA` 与
    `172 checks, 1 failures`（退出 1）；恢复后 0 失败。
  - `env -u LD_LIBRARY_PATH ctest --test-dir build-legacy -j4`：152 项
    `100% tests passed`（2 项 skip：`update_network`、`ws_transport_backlog`）；
    `tools/check-version-sources.sh` 报 0.13.2；platform-gates 与 platform-includes 通过；
    `frontend` `npm run build` 通过（347 ms）。
- 24h 长稳（0.12.556，`soak-2026-12-20c.log`）：7.8h / 35219 周期 0 失败，
  RSS 峰值 47.6MB，预计 12-21 20:39 结束。
- 版本 0.13.2。

### 2026-12-21（文件通道文本路由：forward-open/close 不再被中继与 WebTransport 丢弃）

- `session_forward_link`（端口转发）把 `forward-open` / `forward-close` 以文本形式发在
  `transport_channel::file` 上，好让它们和后面的 `forward_data` 包同一条通道、同一个顺序。
  检查发现各传输对这个调用并不一致：`ws` 家族、`h2/h3` 中继、`juice`、UDP 中继按通道接受，
  而 `relay_transport`、`relay_stream_transport`、`quic_relay_transport`、`wt_transport`
  直接 `if (channel != control) return false`，`switchable_transport::send_text` 则一律交给
  `active_`。结果是中继、raw-stream/QUIC 中继与 WebTransport 会话上的端口转发在
  `forward-open` 就被拒（`send_succeeded=false` → 流以 `send_failed` 关闭）；P2P 切换后
  `forward_data` 走中继文件通道，而 `forward-open` 却跑到 ICE 上，顺序与载体都不一致。
- 补齐路由：
  - `channel_scheduler::enqueue_text(channel, text)`：文本可入指定通道队列，旧的
    `enqueue_text(text)` 仍归 `control`；`relay_transport` 的文本经该重载进入调用方通道，
    并在 drain 时按其通道的写窗口记账、按队列顺序发出。
  - `stream_transport::send_text(channel, text)`：控制包编码后走 `accept_write(channel, ...)`，
    `relay_stream_transport` / `quic_relay_transport` 的旧文本接口委托给它，文件通道文本
    因此经过中继的 `relay_write_fits` 文件预算。
  - `wt_transport::send_text(channel, text)`：`file` 且对端开了文件流时走
    `file_transport_` / `file_stream_`（与 `send_binary` 同一规则），没有文件流时按文件预算
    走控制流；其它非控制通道保持拒绝。
  - `switchable_transport::send_text(channel=file)`：与 `send_binary` 的文件分流一致，
    P2P 切换后固定在 `relay_` 的文件通道；控制文本仍跟随 `active_`。
- 证据（`build-legacy`，libuvcpp 1.17.0，`env -u LD_LIBRARY_PATH ctest --test-dir build-legacy -j4`：
  152 项 `100% tests passed`，1 项 skip 为 `update_network`）：
  - `molink-core-channel-scheduler-test` 新增 `test_text_on_file_channel`（8 项断言）：
    文件通道文本计入文件预算、不进控制积压，drain 时排在后面的文件块之前、字节一致；
    输出 `87 checks, 0 failures`。
  - `molink-core-switchable-test` 新增 `test_file_channel_text_follows_file_carrier`
    （5 项断言）：切换前后 `send_text(file, forward-open)` 都落在中继的 file 通道，切换后
    ICE 收不到它，控制文本仍走 ICE；输出 `87 checks, 0 failures`。
  - `molink-core-relay-channel-pressure-test`：停住接收端后先发 `forward-open` 文本，
    断言入队成功、`control_backlog_bytes()==0`、恢复后它先于第一条文件包到达且内容一致；
    输出 `stalled receiver: accepted 115 file messages (7.2 MiB)`、退出 0。
  - `molink-core-relay-stream-backlog-test` / `molink-core-quic-relay-backlog-test`：握手后
    `send_text(file, forward-open)` 被接受且不计控制积压；文件窗口被 256 KiB 文件块占满后
    文件通道文本被拒；分别输出 `relay stream backlog: 0 failure(s)` /
    `quic relay backlog: 0 failure(s)`。
  - `molink-core-wt-loopback-test`：文件流打开后 `send_text(file, forward-open)` 被接受，
    `video_backlog_bytes()`（两流求和）增长而 `control_backlog_bytes()` 不变，证明进了文件流；
    输出 `wt file text: accepted=1 backlog=... B control=... B`、`0 failure(s)`。
  - 反向验证：把上述五个 `.cpp` 还原成 `main` 版本（保留测试）重编后，五个用例分别报
    2 / 4 / 1 / 1 / 2 项 FAIL、退出 1（例如
    `FAIL: a file-channel text is accepted on the QUIC relay`、
    `FAIL: after the switch file-channel text stays on the relay with files`），
    恢复后全部 0 失败。`channel_scheduler` 的纯逻辑用例在保留新重载时通过。
  - `tools/check-version-sources.sh` 报 0.13.1；platform-gates 与 platform-includes 通过；
    `frontend` `npm run build` 通过（486 ms）。
- 24h 长稳（0.12.556，`soak-2026-12-20c.log`）：7.4h / 33601 周期 0 失败，
  RSS 峰值 47.6MB，预计 12-21 20:39 结束。
- 版本 0.13.1（0.13.0 发布版本号之后第三位递增）。

### 2026-12-21（`switchable_transport` 旧接口按包头分类通道）

- 上一轮修完 `wt_transport` 后，P2P 会话用的 `switchable_transport`
  仍用自己的 `is_file_data` / `is_video_repair` / `rides_relay` 判定选载体，
  然后把包交给载体的**旧接口**：`send_text(text)` 直接转 `active_->send_text(text)`，
  `send_binary(data, len)` 直接转对应载体的 `send_binary(data, len)`。载体拿不到通道标签，
  写窗口只能按 `control` 记账。更实际的一处：`forward_data`（中继转发数据）不在
  `is_file_data` 里，P2P 已切换时它被送回 ICE 的旧接口，而不是照通道 API 的约定
  走中继的文件通道；浏览器代理（`connect_proxy`）与旧调用方走的正是这两个旧接口。
- 旧接口改为用 `protocol::packet_stream_of()` 按 MOLK 包头分出
  `video` / `audio` / `file` / `control`（无包头归控制），文本一律 `control`，
  再调用按通道重载，与其余传输的旧接口一致。
- 证据：`molink-core-switchable-test` 新增用例 `test_legacy_send_classifies_channel`
  （11 项断言）：ICE 激活后经旧接口发文本、`file_data`、`forward_data`、`audio`、
  `frame` delta、关键帧与无包头字节，断言中继只收到 `file_data`/`forward_data`
  且通道都是 `file`，ICE 收到音频/视频/控制且通道分别为 `audio`/`video`/`control`，
  文本为 `control`；输出 `82 checks, 0 failures`、退出 0。
  反向验证：把两个旧接口改回直接转发载体的旧接口重编，同例报 4 项 `FAIL`
  （`legacy text is tagged control on ICE`、`legacy audio/delta/keyframe/unheadered bytes keep
  their tags on ICE`、`legacy file and forwarded data land on the relay's file channel`、
  `legacy routing matches the channel API byte for byte`），退出 1；恢复后通过。
  既有 `test_relay_split` 的清理处同步清空 `sent_text_channels`/`sent_binary_channels`，
  避免上一段旧接口发送的标签残留到「显式 control 通道」断言。
  `env -u LD_LIBRARY_PATH ctest --test-dir build-legacy -j4`：152 项
  `100% tests passed`，1 项 skip（`update_network`）。
- `tools/check-version-sources.sh` 报 0.12.568；platform-gates 与 platform-includes 通过。
- 24h 长稳（0.12.556，`soak-2026-12-20c.log`）：6.6h / 30090 周期 0 失败，
  RSS 峰值 47.6MB，预计 12-21 20:39 结束。
- 版本 0.12.568。

### 2026-12-21（`wt_transport` 旧接口按包头分类通道）

- 0.12.565 / 0.12.566 收口了 WebSocket 与中继适配器的旧接口后，
  `wt_transport` 的 `send_binary(data, len)` 仍把全部二进制归入 `control`：
  视频帧走不了数据报（`fragment_frame`）路径，超大帧直接挤进控制流，
  文件块也占控制流窗口而不是独立的文件流，浏览器代理经 WebTransport 中转时
  三类流量互相阻塞。
- 旧接口改为用 `protocol::packet_stream_of()` 按 MOLK 包头分出
  `video` / `audio` / `file` / `control`（无包头归控制）后调用按通道重载，
  与 `ws_transport` 等其余传输一致。
- 证据：`molink-core-wt-loopback-test` 新增 4 项断言——文件流饱和、控制流为空时，
  旧接口发 `file_data` 包被文件窗口拒绝且不计丢帧；控制流已有 320KB 排队时，
  旧接口发 300KB `frame` 包被视频份额拒绝并计入 1 次丢帧。实跑输出
  `wt legacy: legacy file accepted=0`、`wt legacy: legacy oversize video accepted=0, drops=1`、
  `0 failure(s)`，退出 0。反向验证：改回直接 `send_binary(control, ...)` 重编，
  同例报 3 项 `FAIL`（`legacy file accepted=1`、`drops=0`、控制积压被文件块污染），
  退出 1；恢复后通过。
  `env -u LD_LIBRARY_PATH ctest --test-dir build-legacy -j4`：152 项
  `100% tests passed`，1 项 skip（`update_network`）。
- `tools/check-version-sources.sh` 报 0.12.567；platform-gates 与 test-linkage 通过。
- 24h 长稳（0.12.556，`soak-2026-12-20c.log`）：5.9h / 26909 周期 0 失败，
  RSS 峰值 47.6MB，预计 12-21 20:39 结束。
- 版本 0.12.567。

### 2026-12-21（h2/h3/web ws 与 h2/h3 中继旧接口按包头分类通道）

- `ws_transport` 在 0.12.565 收口后，其余五个 WebSocket 适配器
  (`h2_ws_transport`、`h3_ws_transport`、`web_ws_transport`、
  `h2_relay_transport`、`h3_relay_transport`) 的旧接口仍是直通：
  `send_text(text)` 直接 `send_frame(true, ...)`，`send_binary(data, len)`
  直接 `send_frame(false, ..., 0)`，都不经过 `admit_channel()`，也不算控制积压。
  浏览器代理（`connect_proxy`）经这些适配器中转页面流量时，视频、文件和控制消息
  仍可无界排进写队列。
- 五个适配器的旧接口改为分类后走通道重载：文本一律 `control`；二进制用
  `protocol::packet_stream_of()` 分出 `video` / `audio` / `file` / `control`
  （无 MOLK 头的字节归控制），与 `ws_transport` 及其余传输的旧接口一致。
  五个 backlog 测试目标随之编入 `src/protocol/frame_packet.cpp`。
- 证据：`h2_ws` / `h3_ws` / `web_ws` / `h2_relay` / `h3_relay` 五个 backlog 用例
  各新增 3 项断言（窗口饱和后，旧接口发 `frame` 包被视频份额拒绝并计入丢帧，
  旧接口发 `file_data` 包被大块上限拒绝）；用 libuvcpp 1.17.0（带 h2/h3/web
  `pending_send_bytes()` 探针）配置 `build-legacy` 实跑，五例均
  `0 failure(s)`、退出 0。反向验证：把旧 `send_binary` 改回直接 `send_frame`
  重编，五例分别报 3 项 `FAIL`（`web_ws` 额外一项投递计数 `4 failure(s)`），
  退出 1；恢复后全部通过。
  `env -u LD_LIBRARY_PATH ctest --test-dir build-legacy -j4`：152 项
  `100% tests passed`，1 项 skip（`update_network`）；默认归档（缺探针）下这五项
  仍按 77 跳过。
- `tools/check-version-sources.sh` 报 0.12.566。
- 24h 长稳（0.12.556，`soak-2026-12-20c.log`）：5.6h / 25529 周期 0 失败，
  RSS 峰值 47.6MB，预计 12-21 20:39 结束。
- 版本 0.12.566。

### 2026-12-21（`ws_transport` 旧接口按包头分类通道）

- 上一轮修完 `relay_ladder` 后，`/ws/session` 直连 WebSocket 的旧接口
  `send_text(text)` / `send_binary(data, len)` 仍然直接调 `send_bytes()`：
  既不经过 `admit_channel()` 的写入窗口，也不算控制积压（旧文本路径把
  `control_bytes` 传了但没准入，旧二进制路径一项都没有）。`connect_proxy`
  转发浏览器页面流量用的正是这两个无通道接口，所以页面经 h1 WebSocket 直连时
  视频、文件和控制消息仍可无界排进写队列。
- 旧接口改为分类后走通道重载：文本一律 `control`；二进制用
  `protocol::packet_stream_of()` 分出 `video` / `audio` / `file` / `control`
  （与 `relay_transport` / `stream_transport` / `udp_relay_transport` /
  `juice_transport` / `relay_ladder` 的旧接口一致）。
- 证据：`molink-core-ws-transport-backlog-test` 在既有饱和窗口用例末尾新增
  3 项断言（窗口被占满后，旧接口发 `frame` 二进制被视频份额拒绝并计入丢帧，
  旧接口发 `file_data` 二进制被大块上限拒绝），输出 `0 failure(s)`、退出 0。
  反向验证：把旧接口改回直接 `send_bytes()` 重编，同一用例报 3 项 `FAIL`
  （`ws transport backlog: 3 failure(s)`，退出 1），恢复后通过。
  `env -u LD_LIBRARY_PATH ctest --test-dir build-quic -j4`：153 项
  `100% tests passed`（6 项 skip：`update_network`，以及本机 libuvcpp 归档缺探针的
  `h2_ws_backlog` / `h2_relay_backlog` / `h3_relay_backlog` / `h3_ws_backlog` /
  `web_ws_backlog`）；`tools/check-version-sources.sh` 报 0.12.565。
- 24h 长稳（0.12.556，`soak-2026-12-20c.log`）：4.8h / 22252 周期 0 失败，
  RSS 峰值 47.6MB，预计 12-21 20:39 结束。
- 版本 0.12.565。

### 2026-12-21（`relay_ladder` 旧接口按包头分类通道）

- 0.12.563 让 `relay_ladder` 的按通道重载直达活动端点，但无通道的
  `send_binary(data, len)` / `send_text(text)` 仍然原样转发到端点的旧接口。
  `/ws/connect` 的浏览器代理（`connect_proxy`）正是用这两个旧接口转发页面流量：
  `h2_relay_transport` / `h3_relay_transport` / `ws_transport` 的旧 `send_binary`
  直接 `send_frame`，不走 `admit_channel`，也不把控制字节记进 `ws_control_ledger`；
  页面经中继阶梯上传的文件块和控制消息因此绕过写入窗口，控制积压也统计不到。
  与 `relay_transport` / `stream_transport` / `udp_relay_transport` / `juice_transport`
  的旧接口（按 MOLK 包头分类到通道）不一致。
- `relay_ladder` 的旧接口改为分类后走通道重载：文本一律 `control`；
  二进制用 `protocol::packet_stream_of()` 分出 `video` / `audio` / `file` / `control`
  （`voice` 归音频，`file_data` 归文件，无 MOLK 头的字节归控制）。
  `molink-core-relay-ladder-test` 因此直接编入 `src/protocol/frame_packet.cpp`。
- 证据：`molink-core-relay-ladder-test` 第 11 例新增 18 项断言（未配对/关闭后拒绝旧接口发送、
  失败首跳收不到旧接口发送、活动端点只在按通道重载里收到：文本为 `control`；
  `file_data` → `file`、`voice` → `audio`、`frame` → `video`、`input` → `control`、
  无 MOLK 头的字符串 → `control`，且端点旧 `send_text`/`send_binary` 一次都没被调用），
  输出 `relay ladder: PASS`。反向验证：把两个旧接口改回直接转发端点旧接口重编，同一用例报
  6 项 `FAIL`（`relay ladder: FAIL`，退出 1），恢复后 `PASS`。
  `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j4`：142 项
  `100% tests passed`（9 项 skip 与上轮相同）；`tools/check-version-sources.sh` 报 0.12.564。
- 24h 长稳（0.12.556，`soak-2026-12-20c.log`）：4.2h / 19430 周期 0 失败，RSS 峰值 47.6MB，
  预计 12-21 20:39 结束。
- 版本 0.12.564。

### 2026-12-21（`relay_ladder` 转发按通道发送）

- `relay_ladder` 只覆盖了无通道的 `send_text(text)` / `send_binary(data, len)`，按通道的
  `send_binary(channel, ...)` / `send_text(channel, ...)` 落到基类默认的直通路径，把调用方的
  通道丢掉再转发给活动端点。`p2p_manager::make_relay()` 产出的每个中继会话都隔着这层阶梯，
  `h2_relay_transport` / `h3_relay_transport` 的通道写入窗口（`admit_channel`）与其控制字节记账
  只在按通道重载里，所以走 HTTP/2、HTTP/3 中继时视频/文件/控制重新挤在一条无界的流上，
  视频丢帧不计数、控制积压也记不到。
- `relay_ladder` 覆盖这两个按通道重载：未配对、已关闭或没有活动载体时返回 false，否则把
  `channel` 原样交给 `active_`；无通道重载的行为不变。
- 证据：`molink-core-relay-ladder-test` 第 10 例输出 `relay ladder: PASS`（新增 13 项断言：
  未配对/关闭后拒绝按通道发送、活动端点收到 `file`/`video` 二进制与 `control` 文本且通道与
  长度一致、失败首跳收不到任何按通道发送）。反向验证：把两个按通道重载临时改回调用无通道
  路径重编，同一用例报 5 项 `FAIL`、退出 1，恢复后 `PASS`。
  `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j4`：142 项
  `100% tests passed`；`molink-core --version` 报 `0.12.563`；
  `tools/check-version-sources.sh` 报 0.12.563，platform branches / includes 通过。
- 24h 长稳（0.12.556，`soak-2026-12-20c.log`）：3.8h / 17594 周期 0 失败，RSS 峰值 47.6MB，
  预计 12-21 20:39 结束。
- 版本 0.12.563。

### 2026-12-20（switchable / relay ladder 转发视频积压与丢帧计数测试）

- 0.12.558/0.12.559 给这两层包装补了 `control_backlog_bytes()` 的转发用例，但同一组
  转发接口里的 `video_backlog_bytes()` 与 `take_video_drops()`（推流时钟限速与管线丢帧
  统计都读它们）仍只有具体传输的单测覆盖：包装层漏转发就会退回基类默认 0，`/api/stats`
  上的视频积压与丢帧计数会静默变 0，瓦片压力判断也随之失效。
- `switchable_transport_test` 的 fake 传输新增 `take_video_drops()`，新用例
  `test_video_drops_follow_both_carriers` 断言切 ICE 前共享 relay 的丢帧只取一次且取后
  归零、切换后两边载体的丢帧都计入、之后任一载体单独的丢帧都能上报。
  `relay_ladder_test` 第 9 例断言未配对时视频积压与丢帧均为 0、失败首跳的队列不计入、
  激活后报活动端点的积压并跟随变化、`take_video_drops()` 取后即清零、`close()` 后归零。
- 证据：`./backend/build/molink-core-switchable-test` 输出 `71 checks, 0 failures`（原 65）；
  `./backend/build/molink-core-relay-ladder-test` 输出 `relay ladder: PASS`。
  反向验证：把 `relay_ladder::video_backlog_bytes()` / `take_video_drops()` 与
  `switchable_transport::take_video_drops()` 临时改为恒返回 0 重编，两个用例分别报
  4 项 / 4 项 `FAIL`（`71 checks, 4 failures`，退出 1），恢复后全过。
  `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j4`：142 项
  `100% tests passed`（8 项 skip 与上轮相同）；`molink-core --version` 报 `0.12.562`；
  `tools/check-version-sources.sh` 报 0.12.562，platform branches / includes 通过。
- 版本 0.12.562。

### 2026-12-20（`relay_transport` 慢接收端控制积压用例）

- 0.12.510–0.12.557 让所有具体 `session_transport` 都覆盖了 `control_backlog_bytes()`，
  但 WS 中继 / `/ws/session` 客户端路径 `relay_transport` 的读数
  （`sends_.queued_bytes(control)`）只在 `relay_channel_pressure_test` 里随文件通道压力
  顺带发过一条 ping：控制消息与控制/音频共用 1 MiB 写窗口，单条 ping 入队即交给 socket，
  读数恒为 0，把 `control_backlog_bytes()` 改为恒返回 0 也不会变红。
- 该用例在停读的接收端上继续推 16 KiB 控制文本，直到写窗口与调度器控制队列（256 KiB）
  填满：断言多于一条控制消息可入队、最终拒绝、峰值控制积压大于 0 且不超过 256 KiB
  控制预算、恢复读取后全部控制消息按数送达且积压归零（原来只断言 1 条）。
- 证据：`build-quic/molink-core-relay-channel-pressure-test` 输出
  `stalled receiver: accepted 113 file messages (7.1 MiB)`、
  `stalled receiver: control backlog peak 262112 B, 36 control messages accepted, 0 B after drain`，
  退出 0，连跑 5 次全过。
- 反向验证：把 `relay_transport::control_backlog_bytes()` 临时改为恒返回 0 重编，同一
  用例报 `FAIL: queued control bytes behind a full write window are reported`（退出 1）；
  恢复后 0 失败。
- `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j4`：142 项
  `100% tests passed`（8 项 skip 与上轮相同）；`molink-core --version` 报 `0.12.561`；
  `tools/check-version-sources.sh` 报 0.12.561，platform branches / includes 通过。
- 24h 长稳：0.12.556 那轮（`soak-2026-12-20c.log`，端口 28568）2.4h / 11342 周期
  0 失败，RSS 峰值 47.6MB，预计 12-21 20:39 结束。
- 版本 0.12.561。

### 2026-12-20（`ws_control_ledger` 边界用例）

- 0.12.557 引入的 `transport/ws_control_ledger.h` 被 h2/h3/框架 WebSocket 五条传输共用，
  此前只有停住对端的回环用例间接覆盖，条目上限、部分写出的帧、扩展长度头这些边界没有
  直接断言。
- 新增 `molink-core-ws-control-ledger-test`（`tests/ws_control_ledger_test.cpp`，纯头文件
  用例，17 项检查）：帧长算术（0 / 125 / 126 / 65535 / 65536 字节载荷的 2/4/10 字节头）、
  已发出的前导帧从控制积压里剔除、只剩最新控制消息时的读数、部分写出的帧仍计入控制
  载荷、`pending=0` 清空且之后不再报旧消息、零长度帧不入账、连接报出的待发字节多于已记账
  时保留已记录的尾部、4096 条上限及满额后再记账不回退。
- 证据：`./backend/build/molink-core-ws-control-ledger-test` 输出
  `ws control ledger: PASS (17 checks, 0 failures)`；反向验证把
  `control_backlog()` 里的 `if (total_wire_ - front.wire < pending_wire_bytes) break;`
  改为 `if (false) break;` 重编，同一用例报
  `FAIL: a frame half way out still counts its control payload`（`1 failures`，退出 1），
  恢复后 0 失败。
- 版本 0.12.560。

### 2026-12-20（switchable / relay ladder 转发控制积压测试）

- 0.12.557 让所有具体传输都覆盖了 `control_backlog_bytes()`，但会话经常隔着
  `switchable_transport`（直连中继 + ICE 切换）或 `relay_ladder`（协议阶梯）使用它们，
  这两层包装的转发此前没有用例：任意一层漏转发就会退回基类默认 0，`/api/stats` 上的
  控制积压又会变成 0。
- `switchable_transport_test` 的 fake 传输新增控制积压读数，新用例
  `test_control_backlog_follows_the_active_carrier` 断言：切 ICE 前报 relay 的队列、
  切换后只报活动载体的队列（不把 relay 那一份加进来）、relay 侧排空不影响活动载体的
  读数、活动载体排空归零。`relay_ladder_test` 第 8 例断言：未配对时报 0、失败首跳的
  队列不计入、激活后报活动端点的队列并跟随其变化、`close()` 后归零。
- 证据：`env -u LD_LIBRARY_PATH ./backend/build/molink-core-switchable-test` 输出
  `65 checks, 0 failures`；`./backend/build/molink-core-relay-ladder-test` 输出
  `relay ladder: PASS`；`ctest -R "switchable|relay_ladder"` 2/2 通过；反向验证把
  `switchable_transport::control_backlog_bytes()` 与 `relay_ladder::control_backlog_bytes()`
  临时改为恒返回 0 重编，分别报 3 项 / 2 项 FAIL（`65 checks, 3 failures` /
  `relay ladder: FAIL`），恢复后全过。
- 版本 0.12.559。

### 2026-12-20（直连 HTTP/3 WebSocket 控制积压回环测试）

- 0.12.557 把 `h3_ws_transport` 等五个 WS 家族传输接进 `ws_control_ledger`，其中
  `h3_ws_transport` 只验证了编译，其余四个各有停住对端的回环用例。补
  `molink-core-h3-ws-backlog-test`：把真实 `h3_ws_transport` 挂在回环 h3 WebSocket
  宿主侧（`h3_ws_server` 接受的会话），查看端经 QUIC + HTTP/3 extended CONNECT 连入后
  停住事件循环，验证视频只占 256 KiB 份额、越界帧被拒并计丢帧、256 KiB 文件块可入队而
  第二块被拒、控制文本与音频仍可入队；控制文本（15 B）入队后 `control_backlog_bytes()`
  为 15 B，恢复读取后排空归零。CMake 与其它 h3 用例同门槛，缺 `pending_send_bytes()`
  的老归档以 77 跳过。
- 证据：`build-h3pend`（libuvcpp 1.16.1-wtstream）下
  `molink-core-h3-ws-backlog-test` 输出 `h3 ws backlog: video 4 frames, drops 1,
  queued 520367 B`、`h3 ws backlog: control 15 B queued while the viewer is
  stalled`、`h3 ws backlog: control backlog 0 B after drain`、
  `h3 ws transport backlog: 0 failure(s)`。
- 反向验证：把 `h3_ws_transport::control_backlog_bytes()` 临时改为恒返回 0 重编，同一
  用例报 `FAIL: the control backlog counts the control message until it is written`
  与 `1 failure(s)`（退出 1）；恢复后 0 失败。
- 版本 0.12.558。

### 2026-12-20（WS 家族传输的控制积压计入 `control_backlog_bytes`）

- 0.12.555/0.12.556 补齐了直连 h1 WebSocket 与 P2P ICE 会话的控制积压，但其余
  WS 家族（`h2_ws_transport`、`h3_ws_transport`、`h2_relay_transport`、
  `h3_relay_transport`、`web_ws_transport`）仍用基类默认值恒返回 0：libuvcpp 1.17
  的 h2/h3/框架 WebSocket 连接没有逐消息写完成回调，只有 `pending_send_bytes()`，
  所以 /api/stats 里这几条路径的控制积压也一直是 0。
- 新增 `transport/ws_control_ledger.h`：每次成功交给连接的消息记下它的未掩码帧
  字节数（RFC 8441/9220 的 h2/h3 帧不掩码）与其中的控制载荷字节数；读取时按
  FIFO 队列口径，用连接当前的 `pending_send_bytes()` 取「仍在队列里的最新若干条」
  并汇总其中的控制载荷字节。`close()` / `link_closed()` / 断开路径把它清零；
  条目数上限 4096 防止长期不读统计时无限增长。老归档没有 pending 探测时
  `pending_bytes()` 为 0，计数同样为 0，编译与旧行为不变。
- 五个传输都通过同一个辅助函数发帧并记账：控制通道的 `send_text` /
  `send_binary` 与无通道 `send_text`（文本消息都是控制消息）计入控制积压，
  视频/文件/音频不计入（与其它传输「只算 control」同一口径）。
- 证据：
  - `build-webws`（libuvcpp 1.16.1-webpend）：
    `molink-core-h2-ws-backlog-test` 输出 `h2 ws backlog: control 15 B queued
    while the viewer is stalled`、`h2 ws backlog: control backlog 0 B after
    drain`、`h2 ws transport backlog: 0 failure(s)`；
    `molink-core-h2-relay-backlog-test` 输出 `h2 relay backlog: control 15 B
    queued while the relay is stalled`、`... 0 B after drain`、`0 failure(s)`；
    `molink-core-web-ws-backlog-test` 输出 `web ws backlog: control 15 B queued
    while the viewer is stalled`、`... 0 B after drain`、`0 failure(s)`。
  - `build-h3pend`（libuvcpp 1.16.1-wtstream）：`
    molink-core-h3-relay-backlog-test` 输出 `h3 relay backlog: control 15 B
    queued while the relay is stalled`、`... 0 B after drain`、
    `h3 relay transport backlog: 0 failure(s)`；同一构建里 `molink-core`（含
    `h3_ws_transport`）编译链接通过。
  - 反向验证：把 `h2_ws_transport::control_backlog_bytes()` 改为恒返回 0 重编，
    同一用例报 `FAIL: the control backlog counts the control message until it
    is written`（`1 failure(s)`，退出 1）；恢复后 0 失败。
  - `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j4`：141 项
    `100% tests passed`（9 项 skip 与上轮相同）；`tools/check-version-sources.sh`
    报 0.12.557；`tools/check-platform-branches.py` /
    `tools/check-platform-includes.py` 通过。
- 至此所有具体 session_transport（含 relay_session 各实现）都覆盖了
  `control_backlog_bytes()`，没有仍用基类默认 0 的传输。
- 24h 长稳：0.12.556 那轮（`soak-2026-12-20c.log`，端口 28568）进行中。
- 版本 0.12.557。

### 2026-12-20（ICE / P2P 的控制积压计入 `control_backlog_bytes`）

- 0.12.510–0.12.519 补齐了 UDP/raw-stream/QUIC 中继、WebTransport 与直连 WebSocket，
  但 P2P 会话（`juice_transport`，ICE 选出的 UDP 直连）仍用基类默认值恒返回 0：视频、
  文件与控制共用一个 UDP 发送队列，`/api/stats` 里 P2P 会话的控制积压永远是 0，控制
  消息排在视频/文件数据报后面时只能混在 `backlog_bytes` 里看。
- `ice_agent::send()` 新增可选完成回调：libjuice 的发送回调在 `juice_send` 内同步执行，
  完成回调随这一次 UDP 发送入队，`on_udp_send` 写出（或入队失败）后恰好调用一次。
  `juice_transport` 按通道记控制字节：`channel == control` 的文本/二进制与无通道
  `send_text()`（文本消息都是控制消息）在入队时累加实际数据报字节数（含 1 字节标记，
  分片逐片计数），完成回调扣减并做不越零保护；视频与文件字节仍只计入
  `video_backlog_bytes()`；`close()` / 析构把计数清零。
- 证据：
  - `env -u LD_LIBRARY_PATH ./backend/build/molink-core-juice-transport-backlog-test`
    （真实 libjuice 对，停住事件循环填满队列）输出
    `juice transport backlog: 0 failure(s), 0 skip(s)`；新增四项断言：视频与 256 KiB
    文件块排队后控制积压为 0、控制文本入队后控制积压等于 `strlen(kControlText) + 1`
    字节、随后的音频数据报不改变它、恢复循环后控制积压归零。
  - 反向验证：把 `juice_transport::control_backlog_bytes()` 改为恒返回 0 重编，同一
    用例报 `FAIL: the control backlog reports the queued control datagram` 与
    `FAIL: an audio datagram does not change the control backlog`（`2 failure(s)`，
    退出 1）；恢复后 0 失败。
  - `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j4`：141 项
    `100% tests passed`（9 项 skip 与上轮相同）；`molink-core --version` 报
    `0.12.556`；`tools/check-version-sources.sh` 报 0.12.556，platform branches /
    platform includes 两项通过。
- 仍未做（下一步）：h2/h3 中继、h2/h3 WebSocket 与 `web_ws_transport` 的控制积压仍是
  基类默认的 0 —— libuvcpp 1.17 里这三类连接的 `send_text` / `send_binary` 没有写完成
  回调，补齐需要先给它们加回调或队列计数。
- 24h 长稳：0.12.534 那轮跑到 12.6h / 54082 周期 0 失败时本机因硬件 MCE 错误卡死并
  重启（19:30–19:38 内核 `mce: [Hardware Error]` 与 RAS 软下线页，日志 19:47 截断，
  20:13 重启），启动器随重启结束、没有 `.report`，不能作为验收证据；已用 0.12.556
  另起一轮（`soak-2026-12-20c.log`，端口 28568，二进制 sha256 `e0ccbd0f…`，
  20:39:45 起，预计 12-21 20:39 结束）。
- 版本 0.12.556。

### 2026-12-20（直连 WebSocket 的控制积压计入 `control_backlog_bytes`）

- 0.12.510–0.12.518 让 UDP 中继、raw-stream 中继、QUIC 中继与 WebTransport 的控制积压
  都写进 `/api/stats`，但浏览器最常走的那条直连 WebSocket 路径（`ws_transport`，
  `/ws/session`）仍用基类默认值恒返回 0：慢观众的队列被视频填满、一条控制消息（切屏
  ack、剪贴板回复、终端输出）排在其后时，统计面板的拥挤原因只显示 `video`，看不出
  控制通道在等。
- `ws_transport` 覆盖 `control_backlog_bytes()`：`send_text(channel=control)` /
  `send_binary(channel=control)` 与无通道的 `send_text()`（文本消息都是控制消息）在
  发送前把字节记进一个与写完成回调共享的计数器，libuvcpp 的
  `send_text/send_binary(..., cb)` 在帧写完（或发送失败、连接终止）时回调，回调里扣减
  并做不越零保护；`close()` / `detach()` / `on_close` / `on_error` 把计数清零。
  用模板探测有无三参数 `send_text`，老归档仍按 0 计、行为不变。视频、文件与音频字节
  不计入这个数（与其它传输「只算 `channel == control`」同一口径）。
- 证据：
  - `build-quic/molink-core-ws-transport-backlog-test`（真实回环 WebSocket 对端，
    观众停转事件循环）输出 `ws backlog: control 15 B queued while the viewer is
    stalled`、`ws backlog: control backlog 0 B after drain`、
    `ws transport backlog: 0 failure(s)`（新增两项断言：停读时控制积压等于控制消息
    长度、恢复读取后归零）。
  - 反向验证：把 `control_backlog_bytes()` 改为恒返回 0 重编，同一用例报
    `FAIL: the control backlog counts the control message until its write completes`
    （`1 failure(s)`，退出 1）；让完成回调不扣减重编，报
    `FAIL: the control backlog clears once the control message is written`；恢复后 0 失败。
  - `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j4`：141 项
    `100% tests passed`；`tools/check-version-sources.sh` 报 0.12.555，platform
    branches / includes 两项通过。
- 仍未做（下一步）：`ws_transport` 之外的 WS 家族（`h2_ws_transport`、`h3_ws_transport`、
  `h2_relay_transport`、`h3_relay_transport`、`web_ws_transport`）与 `juice_transport`
  的控制积压仍是基类默认的 0，按同一口径补齐；0.12.534 的 24h 长稳进行中（11.4h、
  52676 周期 0 失败，预计 12-21 07:59 结束）。
- 版本 0.12.555。

### 2026-12-20（其余页面探针读载体前也等升级稳定）

- 0.12.553 让 `pointerlock_probe.py` 等载体稳定后再测量，但同样带
  `--require-webtransport` 的其余页面探针仍在检查末尾直接读宿主日志：
  `drag_probe.py`、`scroll_probe.py`、`video_probe.py`、`display_page_probe.py`、
  `page_viewer_probe.py`、`audio_page_probe.py`、`audio_quality_page_probe.py`、
  `audio_toggle_page_probe.py`。页面先开 WebSocket 会话、`welcome` 到达后才升级到
  WebTransport，繁忙 runner 上这段窗口足以让它们在升级落地前读完日志，把 WT 会话
  报成 `websocket`（与 `pointerlock-windows` 同一根因）。
- 这八个探针在读取载体前都 `await wait_for_carrier(...)`（与 pointerlock 和两个
  音频设置页探针同一口径）；`drag_probe.py --self-test` 增加三条 `wait_for_carrier`
  用例：socket-only 日志在 settle 后读成 websocket、等待期间追加的 WebTransport 行
  被读到、没有任何会话行的日志返回空而不是 websocket。
- 证据：
  - 九个探针的 `--self-test` 全部通过（`drag_probe` / `page_viewer_probe` /
    `display_page_probe` / `video_probe` / `scroll_probe` / `audio_page_probe` /
    `audio_quality_page_probe` / `audio_toggle_page_probe` / `pointerlock_probe`）。
  - 本机真机（`xvfb-run -a`，带 OpenSSL 与 libuvcpp 1.17.0 的 `build-x11wt/molink-core`）：
    `display_page_probe.py --require-webtransport` 全部检查通过，结尾
    `  transport webtransport`、`ok: the page session ran over webtransport`、
    `DISPLAY PAGE PROBE: PASS`，退出码 0；同一探针用不带 WT 设置的 `build-quic` core
    运行仍是 `  transport websocket`、`FAIL: the page stayed on the WebSocket`，退出码 1
    （等载体不会把缺 WT 的宿主放行）。
- 版本 0.12.554。

### 2026-12-20（pointer lock 探针等会话载体升级后再开始测量）

- main 推 `main` 后 `Functional` 的 `pointerlock-windows` 失败（run `50607083614`）：报告里
  解锁、指针位移、按键、滚轮、点击、拖拽、修饰键与光标落点全部通过，只有载体判定
  `FAIL the page stayed on the WebSocket; the host log has no WebTransport session.connect`
  （`session opens=1 closes=0`，整个测量约 2 s）。页面在 `welcome` 到达后才发起 WebTransport
  建连（`frontend/src/lib/client.ts` 的 `startWebTransport`），`tools/pointerlock_probe.py`
  在 canvas 一出现就立即开始测量，在繁忙的 Windows runner 上可以在升级落地前读完日志；
  同一 run 的 `drag-windows` 跑 20 s，日志里是 `transport webtransport`。
- `pointerlock_probe.py` 复用 `drag_probe.wait_for_carrier()`（与两个音频页面探针同一口径），
  在页面连上后等载体稳定，再开始测量并读取最终日志；WS-only 宿主最多多等一次 settle
  2.5 s，缺少 WT 时仍由 `--require-webtransport` 判 FAIL，不再因抢跑把 WT 会话读成 WS。
- 证据：`python3 tools/pointerlock_probe.py --self-test` 通过（`pointer-lock probe
  self-test: PASS`，含载体判定与 `--require-webtransport` 正反两向）；本机真机路径见下。
- 版本 0.12.553。

### 2026-12-20（IPv6 探针记录会话载体）

- 0.12.536–0.12.548 让各协议与音频探针都写明载体，但同一个 `linux` 作业里的
  `tools/ipv6_probe.py`（`::1` 双栈验收）仍只报 `/healthz`、welcome、帧数与注入结果，
  读者无法确认这次验收走的会话载体。
- 探针现在把宿主诊断日志写到 `--workdir/logs`（`MOLINK_DIAG_LOG_DIR`，设置文件写
  `diag_logs_enabled=1`），复用 `drag_probe.session_transport()` / `host_session_seen()` /
  `host_log_lines()` 读出载体，摘要打印 `  transport websocket|webtransport` 并加一条
  `ok: the host log recorded the carrier (…)`，日志里没有 `session.connect` /
  `session.open` 即 FAIL。新增 `--self-test`（9 项：载体读取两向、载体判定正反两向、
  缺失/未知载体拒绝、无会话日志不算有载体、IPv6 字面量加括号与 IPv4 原样），
  `Functional` 的 `linux` 作业在 IPv6 loopback 验收前先跑自检。
- 证据：
  - `python3 tools/ipv6_probe.py --self-test` 输出 9 条 `ok:` 与
    `self-test: PASS (0 failed)`。
  - 本机真机（`backend/build/molink-core` 0.12.541，`xvfb-run -a`，`--host ::1`）：
    `ok: desktop session through ::1 received frames (3 frames, 500083 bytes, backend=synthetic)`、
    `  transport websocket`、`ok: the host log recorded the carrier (websocket)`、`PASS`，
    退出码 0。
- 剩余仍未记录载体的探针：`tools/functional_suite.py`（宿主自测，非单一会话）、
  `tools/telegram_*_probe.py`（假 Bot API 的配置级探针，不起会话）、
  `tools/quic_probe.py` 已自行断言 `session transport=quic`。
- 版本 0.12.552。

### 2026-12-20（cursor 探针记录会话载体）

- 0.12.533/0.12.534 给 stream 与 multi-viewer 探针加了载体记录，但同一个 `linux` 作业里的
  `tools/cursor_probe.py`（X11 采集 + 指针节拍）仍只报位置数与间隔，读者无法确认这次探测
  走的会话载体。
- 复用 `drag_probe.session_transport()` / `host_session_seen()` / `host_log_lines()` 读宿主
  `molink-*.log`，摘要打印 `  transport websocket|webtransport`，日志里没有
  `session.connect` / `session.open` 即 FAIL；新增 `--self-test`（7 项：仅 WebSocket 与带
  WebTransport 的日志读取、载体判定正反两向、无会话日志不算有载体、有 `session.connect`
  的日志算有载体），`Functional` 的 `linux` 作业在 X11 cursor cadence 前先跑自检。
- 证据：
  - `python3 tools/cursor_probe.py --self-test` 输出 `cursor probe self-test: 7 checks passed`。
  - 本机真机（`backend/build/molink-core`，`DISPLAY=:0`，`capture=x11-shm`，
    `--seconds 3 --min-rate 15`）：`  transport websocket`、
    `pointer: 85 positions over 3.0s (28.3/s), 85 distinct (28.3/s), shapes=5`、
    `span: first (43,69) at 153 ms, last (127,321) at 3012 ms, widest gap 35 ms`、
    `ok: carrier recorded: websocket`、`PASS: 28.3 positions/s >= 15.0/s`。
  - `cmake --build backend/build --target molink-core` 完成；`bash tools/check-version-sources.sh`
    输出 `version sources agree: 0.12.535`；`check-platform-branches.py` /
    `check-platform-includes.py` 通过。
- 剩余仍未记录载体的协议探针：`tools/clipboard_image_text_probe.py`、
  `tools/functional_suite.py`、`tools/capture_watch_probe.py`、`tools/telegram_*_probe.py`、
  `tools/ipv6_probe.py`、`tools/display_probe.py`，以及 QUIC 专用的 `tools/quic_probe.py`。
- 版本 0.12.535。

### 2026-12-20（多查看端探针记录会话载体）

- 0.12.533 让 `tools/stream_probe.py` 写明载体，但同一个 `linux` 作业里的
  `tools/multi_viewer_probe.py`（两个查看端在真实 X11 采集上同时走 VP9/VP8 两档）仍只在
  报告里列帧数、统计与编码器行：它用 `websockets` 直连 `/ws/session`，读者无法确认两个
  会话真的落在宿主上、走的是哪条路径。
- 探针复用 `drag_probe.session_transport()` 与 `host_session_seen()` 读宿主
  `molink-*.log`，摘要打印 `  transport websocket|webtransport`，判定要求载体已记录
  （日志里没有 `session.connect` / `session.open` 或载体未知即 FAIL）。与 `stream_probe`
  一致不加 `--require-webtransport`：无浏览器的协议客户端覆盖的就是 WebSocket 路径。
- 新增 `--self-test`（7 项：双查看端仅 WebSocket 与带 WebTransport 会话的日志读取、
  载体判定正反两向、无会话日志不算有载体、有 `session.connect` 的日志算有载体）；
  `Functional` 的 `linux` 作业在 Multi-viewer acceptance 前先跑自检。
- 证据：
  - `python3 tools/multi_viewer_probe.py --self-test` 输出
    `multi-viewer probe self-test: 7 checks passed`。
  - 本机真机（`backend/build/molink-core`，X11 采集 `x11-shm`，`--display :0`，
    `--seconds 2`）：`  transport websocket`、
    `viewer A frames: 62 (deflate_bgra=2, vp9_stream=60)`、
    `viewer B frames: 61 (deflate_bgra=1, vp8_stream=60)`、
    `stats after A left: stream_codec=vp8 stream_frames=122 (was 60 for vp8)`、
    `ok: carrier recorded: websocket`、`MULTI VIEWER PROBE: PASS`。
  - `bash tools/check-version-sources.sh` 输出 `version sources agree: 0.12.534`；
    `check-platform-branches.py` / `check-platform-includes.py` 通过。
- 剩余仍未记录载体的协议探针：`tools/cursor_probe.py`、`tools/clipboard_image_text_probe.py`、
  `tools/functional_suite.py`、`tools/capture_watch_probe.py`、`tools/telegram_*_probe.py`、
  `tools/ipv6_probe.py`、`tools/display_probe.py`，以及 QUIC 专用的 `tools/quic_probe.py`。
- 版本 0.12.534。

### 2026-12-20（stream 探针记录会话载体）

- 0.12.521–0.12.532 让浏览器页面探针都记录并要求载体、并让 download 探针写明它覆盖的兼容
  WebSocket 路径，但同一个 `linux` 作业里第一个视频流验收 `tools/stream_probe.py`（合成源、
  钉死 VP9）报告里没有载体：它只用 `websockets` 库直连 `/ws/session`，报告只有帧数、宿主
  统计与 `video.mode` 行，读者无从知道这份报告对应哪条路径，也看不出会话有没有真的落在宿主上。
- 探针复用 `drag_probe.session_transport()` 与 `host_session_seen()` 读宿主的
  `molink-*.log`，摘要打印 `  transport websocket|webtransport`，判定要求载体已记录
  （日志里没有 `session.connect` / `session.open` 或载体未知即 FAIL）。这里不加
  `--require-webtransport`：探针是无浏览器的协议客户端，覆盖的就是 WebSocket 路径。
- 新增 `--self-test`（7 项：仅 WebSocket 与带 WebTransport 会话的日志读取、载体判定正反
  两向、无会话日志不算有载体、有 `session.connect` 的日志算有载体）；`Functional` 的
  `linux` 作业在 Stream acceptance 前先跑自检。
- 证据：
  - `python3 tools/stream_probe.py --self-test` 输出
    `stream probe self-test: 7 checks passed`。
  - 本机真机（`backend/build/molink-core` 0.12.524，VP9，合成源）：
    `python3 tools/stream_probe.py --core backend/build/molink-core --seconds 3` 输出
    `  transport websocket`、`viewer frames: 91 total, 91 vp9, 0 tiles, mean 1250 bytes`、
    `host stats: stream_codec=vp9 stream_frames=92 stream_bytes=114251`、`STREAM PROBE: PASS`。
  - `bash tools/check-version-sources.sh` 输出 `version sources agree: 0.12.533`；
    `check-platform-branches.py` / `check-platform-includes.py` 通过。
- 剩余仍未记录载体的协议探针：`tools/cursor_probe.py`、`tools/clipboard_image_text_probe.py`、
  `tools/multi_viewer_probe.py`、`tools/functional_suite.py`、`tools/capture_watch_probe.py`、
  `tools/telegram_*_probe.py`、`tools/ipv6_probe.py`（`websockets` 直连或宿主自检），
  以及 QUIC 专用的 `tools/quic_probe.py`。
- 版本 0.12.533。

### 2026-12-20（音频页面探针记录载体：Host 独立 WebTransport 端口 + 宿主日志判载体）

- 0.12.521–0.12.530 让 drag、pointer lock、scroll、video、display 选择器、page viewer 与
  download 探针都记录（或要求）实际载体，但音频页面三个探针（`tools/audio_page_probe.py`
  及复用其 `Host` 的 `audio_quality_page_probe.py`、`audio_toggle_page_probe.py`）的宿主
  没有自己的 `--webtransport-port`，用默认端口时会和本机已在跑的宿主冲突、页面静默留在
  WebSocket；探针也不读宿主日志，报告里看不出扬声器播放验收跑在哪条路径上。
- `audio_page_probe.Host` 现在用 `free_port()` 给每个探针宿主单独的
  `--webtransport-port`，并设 `MOLINK_DIAG_DEBUG=1` 写出会话日志；新增
  `host_transport(logs)`（读全部 `molink-*.log`，复用 `drag_probe.session_transport()`）
  与 `transport_complaint(transport, required)`。三个探针在摘要里打印
  `  transport webtransport|websocket`，判定「宿主日志记录了载体」，JSON 增加
  `transport` 字段；新增 `--require-webtransport`（宿主日志没有 WebTransport
  `session.connect` 时记 `the page stayed on the WebSocket; the host log has no
  WebTransport session.connect` 并判 FAIL）。`audio_page_probe --lan` 用局域网明文 http
  打开页面（非安全上下文、没有 WebTransport API），与 `--require-webtransport` 同时给出
  时直接以退出码 2 拒绝，保持该变体的 WebSocket 口径。
- 自检：`audio_page_probe --self-test` 10/10（新增载体读取两个方向、默认不拒绝、
  `--require-webtransport` 拒绝 WebSocket 与放行 WebTransport 共 5 项）；
  `audio_quality_page_probe --self-test` 7/7、`audio_toggle_page_probe --self-test`
  7/7（各新增 1 项载体判定）。
- 真机（本机，无音频硬件参与的 `Host` + 真实 Chrome 页面，连接后读宿主日志）：
  - `build-uv117/molink-core`（0.12.522，libuvcpp 1.17.0）：日志依次出现
    `session.connect peer=127.0.0.1 port=37934 proto=websocket path=direct`、
    `session.connect peer=webtransport port=0 proto=webtransport path=direct`，
    `host_transport` 返回 `webtransport`；
  - `backend/build/molink-core`（0.12.524，libuvcpp 1.13.1 无 WebTransport SETTINGS）：
    日志只有 `session.connect peer=127.0.0.1 port=44372 proto=websocket path=direct`，
    `host_transport` 返回 `websocket`。
  两个方向都由真实宿主日志读出，不是只看合成字符串。
- 未在本机跑完整音频播放（需要把 440 Hz 压进实体 HDMI 默认输出，夜间不发声）；
  录音分析部分本次未改动，由自检覆盖；宿主端口与载体读取已由上面两次真机连接验证。
- 剩余仍未记录载体的页面探针：`tools/audio_quality_ui_probe.py`、
  `tools/telegram_ui_probe.py`；`tools/session_shot.py` 是手动截图工具，不在 CI 里。
- 版本 0.12.531。

### 2026-12-20（download 探针记录实际传输并写入 JSON 报告）

- 0.12.521–0.12.528 让 drag、pointer lock、scroll、video、display 选择器与 page viewer
  的作业都记录并要求 WebTransport，但同一个 `drag` 作业里的 `tools/download_probe.py`
  报告里没有传输载体：这个探针故意用局域网明文 http 打开页面（非安全上下文，没有
  WebTransport API，只能走兼容 WebSocket 与 blob sink），报告若不写明载体，读者无从
  知道它覆盖的是哪条路径。
- 探针复用 `drag_probe.session_transport()`，读宿主所有 `molink-*.log`（含
  `--restart-at` 重启后的日志）里的 `session.connect ... proto=webtransport`，在摘要
  打印 `  transport websocket|webtransport`，JSON 增加顶层 `transport` 字段（`facts`
  里同样保留）；判定要求载体现已记录（缺失或未知即 FAIL）。这里不加
  `--require-webtransport`：局域网明文 http 页面本就拿不到 WebTransport，这个作业覆盖
  的就是兼容 WebSocket 路径。
- 自检新增载体读取（仅 WebSocket 日志 / 带 WebTransport 会话的日志）与缺失载体反例，
  `--self-test` 从 16 项增到 19 项。
- 证据：
  - `python3 tools/download_probe.py --self-test` 输出
    `download probe self-test: 19 checks passed`。
  - 本机真机跑（`backend/build/molink-core` 0.12.524、`frontend/dist`、
    `/usr/bin/google-chrome`、192.168.2.112 局域网地址）：`transfer  finished in 0.4s
    summary=True`、`file   probe-download.bin 8388608 bytes
    sha256=361cbbca98544a189164578e9c945b99dd5b2908ce74c90113e7aadb1b83b2c7`、摘要含
    `  transport websocket`、`PASS: the saved file matches the source and the page
    logged the blob sink`；`--json` 报告（sha256 `d08b81e9…`）含
    `"transport": "websocket"` 与 `"verdict": "pass"`。
  - `bash tools/check-version-sources.sh` 输出 `version sources agree: 0.12.530`；
    `check-platform-branches.py` / `check-platform-includes.py` 通过。
- 剩余仍未记录载体的页面探针：`tools/audio_page_probe.py`（及复用其 Host 的
  `audio_quality_page_probe.py`、`audio_toggle_page_probe.py`，宿主还没有独立
  `--webtransport-port`，也不读载体）、`tools/audio_quality_ui_probe.py`、
  `tools/telegram_ui_probe.py`；`tools/session_shot.py` 是手动截图工具，不在 CI 里。
- 版本 0.12.530。

### 2026-12-20（长稳探针记录自身事件循环滞后，把整机卡顿与宿主挂死分开）

- 2026-12-19 起的 0.12.507 那一轮 24h 长稳跑了 13.7 h 后在第 65708 周期连续失败
  （`welcome=36077ms work=52137ms`，`terminal TimeoutError`），宿主日志停在 01:44:21，
  本机上一轮启动的 journal 结束于 01:52:50、`uptime -s` 报 01:54:32 重启，
  `journalctl -b -1 -k` 在 01:01:59–01:45:49 有 15 条 `mce: [Hardware Error]`，
  01:50/01:52 报 `Under memory pressure`，01:52:50 snapd 收到 SIGABRT。前几轮的单周期
  读超时也都与这种整机问题同时发生，但探针只写下 `TimeoutError`，事后只能翻内核日志
  才能判断是机器还是宿主。
- `tools/soak_test.py` 新增 `LoopLag` 与 `sample_loop_lag`：0.25 s 定时器记录自己每次
  醒来的迟到时间，`CycleResult.loop_lag_s` 是周期内的最坏滞后。滞后 ≥ `STALL_NOTE_S`
  （1.0 s）时，失败周期行下加一行 `        stall: probe loop lag 36.4s (this machine
  stood still, not the host)`，摘要里加 `probe stall: worst loop lag 36.4s at cycle N`；
  健康周期不打印，行格式与 `soak_report.py` 的解析都不变。`tools/test_soak_stall.py`
  （13 项检查，`version-sources` 作业新增一步）固定算术、真阻塞的事件循环、健康运行与
  阻塞运行两个方向的输出。
- 证据：
  - `python3 tools/test_soak_stall.py` 输出 `soak stall test: all checks passed`（13 项）；
    `test_soak_timeouts.py` 与 `test_soak_report.py` 仍全过。
  - `tools/soak_launch.py --core …/backend/build/molink-core --minutes 0.35` 起真宿主：
    `cycles=29 ok=29 failed=0 elapsed=21.7s`、`welcome latency p50=1ms p95=2ms`，健康
    运行没有 `probe stall` 行。
  - `bash tools/check-version-sources.sh` 输出 `version sources agree: 0.12.529`；
    `check-platform-branches.py` / `check-platform-includes.py` 通过。
  - 新的 0.12.524 那一轮 02:03 起跑，04:49 读数 12405 周期 0 失败（`soak_report.py
    --progress`），预计 2026-12-21 02:03 结束。
- 版本 0.12.529。

### 2026-12-20（page viewer 探针记录实际传输并让 Linux 作业要求 WebTransport）

- 0.12.521–0.12.527 让 drag、pointer lock、scroll、video、display 选择器的作业都要求
  页面真的走 WebTransport，但同一个 `drag` 作业里的 `tools/page_viewer_probe.py`
  （页面用 WebCodecs 解 VP9、旁边再挂一个 VP8 协议观看端）只看两条码流与统计，页面
  因端口占用或建连失败退回 WebSocket 时照样 PASS，页面解码验收只在兼容路径上被覆盖。
- 探针的宿主此前没有指定 `--webtransport-port`，用默认端口：本机已有桌面宿主在跑时
  监听端口冲突，页面静默留在 WebSocket。现在和 `drag_probe.Core` 一样用 `free_port()`
  给探针宿主单独分配 WebTransport 端口。
- 探针复用 `drag_probe.session_transport()`，从宿主诊断日志的
  `session.connect ... proto=webtransport` 判断页面实际使用的传输，报告末尾打印
  `  transport webtransport|websocket`；新增 `--require-webtransport`：宿主日志没有
  WT 会话时记 `the page stayed on the WebSocket; the host log has no WebTransport
  session.connect` 并判 FAIL；新增 `--self-test`（4 项：载体判定、默认不拒绝、拒绝
  WebSocket 与放行 WebTransport）。`Functional` 的 Page viewer plus second rung 步骤
  带上该开关，并在前面加 transport self-test，与 drag / scroll / video / display 同一口径。
- 证据：
  - `python3 tools/page_viewer_probe.py --self-test` 输出
    `page viewer probe self-test: PASS (4 checks)`。
  - `bash tools/check-version-sources.sh` 输出 `version sources agree: 0.12.528`；
    `check-platform-branches.py` / `check-platform-includes.py` 通过。
  - 本机没有 Xvfb，未在真实桌面上跑探针（避免干扰正在使用的会话）；页面在 Xvfb 下
    的 `transport webtransport` 端到端正向验收由 PR 的 `drag` 作业覆盖。
- 版本 0.12.528。

### 2026-12-20（video 探针记录实际传输，Linux 作业要求 WebTransport）

- 0.12.521–0.12.525 让 drag、pointer lock、scroll 的 Linux / Windows 作业都要求页面
  真的走 WebTransport，但同一个 `drag` 作业里的 `tools/video_probe.py` 只看播放与画面，
  页面因端口占用或建连失败退回 WebSocket 时照样 PASS，起播验收只在兼容路径上被覆盖。
- 探针复用 `drag_probe.session_transport()`，从宿主诊断日志的
  `session.connect ... proto=webtransport` 判断页面实际使用的传输，报告末尾打印
  `  transport webtransport|websocket`，JSON 增加 `transport` 字段；新增
  `--require-webtransport`：宿主日志没有 WT 会话时记
  `the page stayed on the WebSocket; the host log has no WebTransport session.connect`
  并判 FAIL。`Functional` 的 Linux video playback acceptance 步骤带上这个开关，与
  drag / scroll 同一口径。
- 证据：
  - `python3 tools/video_probe.py --self-test` 输出
    `video probe self-test: PASS (38 checks)`（新增 4 项：载体判定、默认不拒绝、
    `--require-webtransport` 拒绝 WebSocket 与放行 WebTransport）；`python3
    tools/drag_probe.py --self-test` 通过。
  - `bash tools/check-version-sources.sh` 输出 `version sources agree: 0.12.526`；
    `check-platform-branches.py` / `check-platform-includes.py` 通过。
  - 本机没有 Xvfb，未在真实桌面上跑探针（避免干扰正在使用的会话）；真实播放与
    `transport webtransport` 的端到端验收由 PR 的 `drag` 作业覆盖。
- 版本 0.12.526。

### 2026-12-20（display 选择器页面探针记录传输并让 Linux 作业要求 WebTransport）

- 0.12.521–0.12.526 让 drag、pointer lock、scroll、video 的作业都要求页面真的走
  WebTransport，但同一个 `drag` 作业里的 `tools/display_page_probe.py`（工具栏显示器
  选择器）只看选择器、画布与统计，页面退回 WebSocket 时照样 PASS。
- 探针的宿主此前没有指定 `--webtransport-port`，用默认端口：本机已有桌面宿主在跑时
  监听端口冲突，页面静默留在 WebSocket（实测本机默认端口被占时日志只有
  `session.connect ... proto=websocket`）。现在和 `drag_probe.Core` 一样用 `free_port()`
  给探针宿主单独分配 WebTransport 端口。
- 探针复用 `drag_probe.session_transport()`，从宿主诊断日志的
  `session.connect ... proto=webtransport` 判断页面实际使用的传输，报告末尾打印
  `  transport webtransport|websocket`，JSON 增加 `transport` 字段；新增
  `--require-webtransport`：宿主日志没有 WT 会话时记
  `the page stayed on the WebSocket; the host log has no WebTransport session.connect`
  并判 FAIL；新增 `--self-test`（4 项：载体判定、默认不拒绝、拒绝 WebSocket 与放行
  WebTransport）。`Functional` 的 display selector acceptance 步骤带上该开关，并在
  前面加 transport self-test，与 drag / scroll / video 同一口径。
- 证据：
  - `python3 tools/display_page_probe.py --self-test` 输出
    `display page probe self-test: PASS (4 checks)`。
  - `python3 tools/display_page_probe.py --core backend/build/molink-core --web-root
    frontend/dist --chrome /usr/bin/google-chrome --require-webtransport`（本机非 TLS
    构建，没有 WebTransport 监听）输出 `transport websocket`，随后
    `FAIL: the page stayed on the WebSocket; the host log has no WebTransport
    session.connect`，`DISPLAY PAGE PROBE: FAIL (1 check(s))`、JSON `"transport":
    "websocket"`——反向验证开关确实拒绝兼容路径。
  - `bash tools/check-version-sources.sh` 输出 `version sources agree: 0.12.527`；
    `check-platform-branches.py` / `check-platform-includes.py` 通过。
  - 本机没有 Xvfb；本机 Chrome 157 对 `build-quic` 的 0.12.518 宿主做 WebTransport
    握手报 `WebTransportError: Opening handshake failed.`（页面退回 WebSocket，选择器
    检查全部通过），所以 `transport webtransport` 的端到端正向验收由 PR 的 `drag`
    作业覆盖。
- 版本 0.12.527。

### 2026-12-20（scroll 探针记录实际传输，Linux scroll 作业要求 WebTransport）

- 0.12.521–0.12.524 让 drag 与 pointer lock 的 Linux / Windows 作业都要求页面真的
  走 WebTransport，但同一个 `drag` 作业里的 `tools/scroll_probe.py` 还只看滚轮和画面，
  页面因端口占用或建连失败退回 WebSocket 时照样 PASS，滚轮注入只在兼容路径上被覆盖。
- 探针复用 `drag_probe.session_transport()`，从宿主诊断日志的
  `session.connect ... proto=webtransport` 判断页面实际使用的传输，报告末尾打印
  `  transport webtransport|websocket`，JSON 增加 `transport` 字段；新增
  `--require-webtransport`：宿主日志没有 WT 会话时记
  `the page stayed on the WebSocket; the host log has no WebTransport session.connect`
  并判 FAIL。`Functional` 的 Linux scroll acceptance 步骤带上这个开关，与 drag 同一口径。
- 证据：
  - `python3 tools/scroll_probe.py --self-test` 输出
    `scroll probe self-test: PASS (18 checks)`（新增 4 项：载体判定、默认不拒绝、
    `--require-webtransport` 拒绝 WebSocket 与放行 WebTransport）；`python3
    tools/drag_probe.py --self-test` 通过。
  - `bash tools/check-version-sources.sh` 输出 `version sources agree: 0.12.525`；
    `check-platform-branches.py` / `check-platform-includes.py` 通过。
  - 本机没有 Xvfb，未在真实桌面上跑探针（避免干扰正在使用的会话）；真实滚轮与
    `transport webtransport` 的端到端验收由 PR 的 `drag` 作业覆盖。
- 版本 0.12.525。

### 2026-12-20（drag 探针跟随 WebSocket → WebTransport 升级后的新会话）

- `Functional` 在 main 上的 `drag` 作业偶发失败（run `50509626164`）：报告已识别
  `transport webtransport`、页面记录了 1976 次 pointermove / 1426 条 input 消息，但宿主
  时间线为 0 条，并报 `session opened 1x / closed 1x during the run`。原因是页面先建
  WebSocket 会话，再升级到 WebTransport；升级会在宿主新开一个会话并关闭旧会话，而
  `tools/drag_probe.py` 在连接后立刻从宿主日志取 session_id，偶尔取到升级前那个 socket
  会话，后续输入都记在新会话上，时间线就读成空。
- 探针把「从宿主日志找最新会话」抽成 `latest_session_id()`，等待会话阶段与解析时间线前都
  用它；解析前重新读取一次宿主日志，跟随升级后的会话。自检新增：socket 会话被 WebTransport
  会话替换后，时间线必须按新会话的 id 解析。
- 证据：
  - 本机 `DISPLAY=:99` 用 X11 构建（`input=xtest`）连跑 8 次 4 秒 drag 探针，8/8 PASS，
    其中 5 次打印 `host session ... (replaces ... after the transport upgrade)`；
    修复前 5 次里复现 1 次同样的 0 移动失败，宿主日志显示输入全部落在升级后的新会话上。
  - `python3 tools/drag_probe.py --self-test` PASS；
    `bash tools/check-version-sources.sh` 输出 `version sources agree: 0.12.524`。
- 版本 0.12.524。

### 2026-12-20（pointer lock 作业也要求页面真的走 WebTransport）

- 0.12.521 / 0.12.522 让 Linux `drag` 与 `drag-windows` 都要求 WebTransport，但两个
  pointer lock 作业用的 `tools/pointerlock_probe.py` 还不看传输：页面因端口占用或建连失败
  退回 WebSocket 时照样 PASS。探针现在复用 `drag_probe.session_transport()`，从宿主诊断
  日志的 `session.connect ... proto=webtransport` 判断实际传输，报告末尾打印
  `  transport webtransport|websocket`，JSON 增加 `transport` 字段。
- 新增 `--require-webtransport`：宿主日志没有 WT 会话时记
  `the page stayed on the WebSocket; the host log has no WebTransport session.connect`
  并判 FAIL。`Functional` 的 Linux pointer lock 步骤和 `pointerlock-windows` 作业都带上
  这个开关，与 drag 作业同一口径。
- 证据：
  - `python3 tools/pointerlock_probe.py --self-test` 通过（新增载体读取与
    `--require-webtransport` 三个方向的自检）；`python3 tools/drag_probe.py --self-test`
    通过；`check-platform-branches.py` / `check-platform-includes.py` 通过。
  - `bash tools/check-version-sources.sh` 输出 `version sources agree: 0.12.523`。
  - 本机 `DISPLAY=:99` 用 `build-uv117` 跑探针，页面状态条显示 `DIRECT`
    `WEBTRANSPORT`（确认页面实际在 WT 会话上）；本机 core 为 `input=none`（缺 X11 开发头
    没有相对运动），探针停在「宿主未提供相对运动」，输入路径验收仍由 CI 的 X11 / SendInput
    作业覆盖。
- 版本 0.12.523。

### 2026-12-19（Windows drag 作业也要求页面真的走 WebTransport）

- 0.12.521 让 Linux `drag` 作业带上 `--require-webtransport` 后，`drag-windows` 仍允许页面
  悄悄退回 WebSocket 而测试照常通过。主分支推 `main` 的那次 `Functional` 里
  `drag-windows` 报告已经打印 `transport webtransport`（run `50505796551`，宿主日志有
  `session.connect ... proto=webtransport`），说明 Windows 宿主 + Chrome 的 WT 视频路径
  本身可用，可以把这条要求固定下来。
- `Functional` 的 `drag-windows` 作业给 `tools/drag_probe.py` 加上 `--require-webtransport`，
  与 Linux 作业同一口径：宿主日志没有 WT 会话时把「page stayed on the WebSocket」记为失败。
  `pointerlock-windows` 仍保持原样（它没有传输判定）。
- 证据：
  - 主分支 run `50505796551`（merge 0.12.521 后的 push）六个作业全绿，其中
    `drag-windows` 的 `Drag acceptance (20 s, real client, real host)` 输出
    `transport webtransport`。
  - `python3 tools/drag_probe.py --self-test` 通过；`bash tools/check-version-sources.sh`
    报 0.12.522；platform branches / includes 两项通过。
- 版本 0.12.522。

### 2026-12-19（drag 探针记录实际传输，Linux drag 作业要求页面真的走 WebTransport）

- 0.12.520 修好 WebTransport 视频后，CI 的 drag 作业即使页面因为端口占用或建连失败悄悄
  留在 WebSocket 上也会照常通过，看不到 WT 路径有没有被覆盖。`tools/drag_probe.py` 现在从
  宿主诊断日志的 `session.connect ... proto=webtransport` 判断页面实际使用的传输，报告末尾
  打印 `transport webtransport|websocket`，并写入 JSON 的 `transport` 字段。
- 新增 `--require-webtransport`：宿主日志没有 WT 会话时把「page stayed on the WebSocket」
  记为失败；`Functional` 的 Linux `drag` 作业带上这个开关，固定每次 PR 都真的走 WT 会话。
  没有这个开关时行为不变（老 libuvcpp 构建仍可用 WebSocket 跑探针）。
- 证据：
  - `python3 tools/drag_probe.py --self-test` 通过（新增 WebSocket / WebTransport 两种日志
    的载体判定与 JSON 字段检查）；`python3 tools/drag_compare.py --self-test` 22 项通过。
  - 本机 `DISPLAY=:99 python3 tools/drag_probe.py --core build-uv117/molink-core ... --seconds 5
    --require-webtransport`：报告打印 `transport webtransport`，不再报页面留在 WebSocket；
    本机 `build-uv117` 构建为 `input=none`，拖拽输入注入仍由 CI 覆盖。
- 版本 0.12.521。

### 2026-12-19（浏览器 WebTransport：视频 datagram 头按 9 字节解析，welcome 连发只建一条会话）

- libuvcpp 1.17.0 开始在 HTTP/3 SETTINGS 里通告 WebTransport，浏览器页面第一次真的切到
  WT 会话，CI 的 `drag` / `drag-windows` / `pointerlock-windows` 随即报「已连上主机但 12 秒
  没有画面」。本地用 `build-uv117`（0.12.519）在 Xvfb + Chrome 157 上复现：宿主
  `video.send` 持续在发，页面 `noteFramePainted` 从未触发。
- 两个前端缺陷：
  - 宿主 `wt_framing.cpp` 给音频通道加过 1 字节 channel tag，datagram 分片头是 9 字节
    （channel | frame_id u32 | index u16 | count u16），页面 `webtransport.ts` 的
    `DatagramAssembler` 还按 8 字节解析（frame_id 从偏移 0 开始），把 channel 和 frame_id
    错位读成 index/count，每一帧都被丢弃；音视频交错时分片还会互相顶掉。
  - 宿主建会话时连发多条 welcome，页面在 `await WtTransport.connect` 返回前 `wtPending`
    还是 false，几条 welcome 各起一条 WT 连接（日志里 5 条
    `session.connect peer=webtransport`）。
- 修复：分片重组抽到 `frontend/src/lib/wt-datagram.ts`，按 9 字节头解析，音视频各一个
  `DatagramAssembler`；`startWebTransport` 用 `wtConnecting` 占位串行化建连。
  `tools/drag_probe.py` 的 core 启动补上随机的 `--webtransport-port`，避免默认 28424
  被别的 core 占用时页面悄悄退回 WebSocket（本地就这样掩盖过 WT 路径）。
  `tools/scroll_probe.py` 统计会话时不再把 WS → WT 升级（旧会话以
  `reason="switched to webtransport"` 关闭）当成第二次会话；`tools/video_probe.py`
  同样只把未被升级关闭的 `session.open` 计入（`drag` 作业里 `video_probe` 曾因
  WS 会话 + WT 会话报「the session opened 2 times during playback」，其余首帧、延迟、
  帧间隔均通过）；`tools/pointerlock_probe.py`
  改从页面记录（`window.__molinkCursorPositions`，与 `__molinkFrameAges` 同一模式）读取
  宿主 `cursor-position`，不再依赖只在 WebSocket 上可见的 CDP 文本帧。
- 证据：
  - `node --test tests/webtransport-datagram.test.mjs`：3 项全过（9 字节头重组、乱序与旧帧
    被新帧顶掉、音视频重组互不干扰）；`npm test` 595 项全过；`npm run build` 通过。
  - `DISPLAY=:99 python3 tools/drag_probe.py --core build-uv117/molink-core ... --seconds 8`：
    宿主日志恰好 1 条 `session.connect peer=webtransport`（修前 5 条），页面
    `picture 74 frames applied, capture->picture median 78ms`（修前 0 帧）；本机缺 X11 开发头，
    `input=none`，拖拽输入注入未在本机验证，由 CI runner 覆盖。
- 版本 0.12.520。

### 2026-12-19（UDP 中继的控制积压计入 `control_backlog_bytes`）

- 0.12.518 补齐了 raw-stream 与 QUIC 中继，但 `udp_relay_transport`（UDP 中继）仍走
  `session_transport` 的默认实现恒返回 0：它的节拍发送队列把视频分片、文件分片和控制文本
  混在一起，`/api/stats` 里 UDP 中继会话的 `control_backlog_bytes` 永远是 0，控制文本排在
  视频分片后面时只能在 `backlog_bytes` 里看到一个混合数。
- `udp_relay_transport` 按通道记 `control_queued_`：入队时累加 `channel == control` 的
  字节，出队发送与 `clear_pending()` 时扣减、清零；`control_backlog_bytes()` 返回它。
  视频与文件字节仍只计入 `video_backlog_bytes()`，慢文件或大视频帧不会被当成控制延迟。
- 证据：
  - `backend/build/molink-core-udp-relay-backlog-test` 输出
    `udp relay transport backlog: 0 failure(s)`；新增三项断言：视频填满窗口、一个 256 KiB
    文件块排队后控制积压仍为 0；之后发出的 25 字节控制文本使控制积压等于 `25 + 1 = 26`
    字节（1 字节文本标记 + 文本）；排空后控制积压回到 0。
  - 反向验证：把 `control_backlog_bytes()` 改为恒返回 0 重编，同一用例报
    `FAIL: the control backlog reports the control datagram in the pacing queue`
    （`1 failure(s)`）；恢复后 `0 failure(s)`。
  - `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j4`：141 项
    `100% tests passed`（9 项 skip 与上轮相同）；`molink-core --version` 报 0.12.519；
    `tools/check-version-sources.sh` 报 0.12.519，platform branches / includes 两项通过。
- 版本 0.12.519。
- 下一步：h2/h3 中继、h2/h3 WebSocket、h1 WebSocket、web_ws、juice 的控制积压仍是基类默认
  的 0，按同样口径补齐；0.12.507 的 24 小时长稳预计 12-20 12:08 结束。

### 2026-12-19（raw-stream 中继与 QUIC 中继的控制积压计入 `control_backlog_bytes`）

- 0.12.516/517 让 P2P 切换与 WebTransport 会话有了真实的控制积压读数，但两条中继路径
  仍走 `session_transport` 的默认实现恒返回 0：`relay_stream_transport`（TCP/QUIC
  raw-stream 中继）与 `quic_relay_transport`（QUIC 中继）的写队列同时承载视频、文件和
  控制，`/api/stats` 里这类会话的 `control_backlog_bytes` 永远是 0，控制通道被对端堵住
  时只能在 `backlog_bytes` 里看到一个混合数。
- 两个传输各自按通道记 `control_queued_`：入队（含正在写的那一条，直到写完成回调）时
  累加 `channel == control` 的字节，写完成/失败/关闭清空时同步扣减；`control_backlog_bytes()`
  返回它。视频与文件字节仍只计入 `video_backlog_bytes()`，慢文件传输不会被当成控制延迟。
- 证据：
  - `build-quic/molink-core-relay-stream-backlog-test` 输出 `relay stream backlog: 0 failure(s)`，
    `build-quic/molink-core-quic-relay-backlog-test` 输出 `quic relay backlog: 0 failure(s)`；
    两个用例分别断言视频/文件排队时控制积压为 0，且在视频与一个 256 KiB 文件块之后发出的
    14 字节控制包使控制积压等于 `32 + 14 = 46` 字节。
  - 反向验证：把两处 `control_backlog_bytes()` 改为恒返回 0 重编，分别报
    `FAIL: the control backlog reports the control bytes waiting in the relay queue`
    与 `FAIL: the control backlog reports the control bytes waiting on the QUIC relay`
    （各 `1 failure(s)`）；恢复后各 `0 failure(s)`。
  - `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j4`：141 项
    `100% tests passed`（9 项 skip 与上轮相同）；`build-quic` 的 `molink-core` 也重编通过；
    `molink-core --version` 报 0.12.518；`tools/check-version-sources.sh` 报 0.12.518，
    platform branches / platform includes 两项通过。
- 版本 0.12.518。
- 下一步：h2/h3 中继、h2/h3 WebSocket、h1 WebSocket、web_ws、juice、UDP 中继的控制积压
  仍是基类默认的 0，按同样口径补齐；0.12.507 的 24 小时长稳预计 12-20 12:08 结束。

### 2026-12-19（WebTransport 控制流在途字节计入 `control_backlog_bytes`）

- 0.12.514/515 给 WebTransport 的两条可靠流按通道限额并把控制流与文件流的待发字节
  之和报进 `video_backlog_bytes()`，但 `control_backlog_bytes()` 仍用基类默认值恒返回 0：
  `/api/stats` 里 WebTransport 会话的控制积压永远是 0，控制流（终端输出、剪贴板回复、
  超过 datagram 上限的视频帧）被对端堵住时只能在视频积压里看到一个混合数。
- `wt_transport::control_backlog_bytes()` 返回控制流 `reliable_` 的待发字节
  `stream_pending(reliable_)`（走同一条 h3 raw-stream 探针）；文件流待发字节仍只计入
  `video_backlog_bytes()`，慢文件传输不会被当成控制延迟。
- 证据：
  - `build-h3pend/molink-core-wt-loopback-test`（带 h3 raw-stream 探针）输出
    `wt reliable: file-only control backlog=3095 B`、
    `wt reliable: control backlog=330903 B`、`0 failure(s)`；断言仅文件流排队时
    控制积压 + 文件在途 <= 视频积压（不含文件字节），四个 80 KiB 控制包入队后
    控制积压 >= 320 KiB 且小于视频积压（不含文件流）。
  - 反向验证：把 `control_backlog_bytes()` 改为恒返回 0 重编，同一用例报
    `FAIL: the control backlog reports the bytes waiting on the control stream`
    （`1 failure(s)`）；恢复后 `0 failure(s)`。
  - `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j4`：141 项
    `100% tests passed`（9 项 skip 与上轮相同）；`molink-core --version` 报
    0.12.517；`tools/check-version-sources.sh` 报 0.12.517，platform gates 两项通过。
- 版本 0.12.517。
- 下一步：等 0.12.507 的 24 小时长稳跑满（12-20 12:08）后读 `.report`，合格则勾选
  M4 的 24 小时项。

### 2026-12-19（P2P 切换后 relay 上的在途视频积压计入会话读数和瓦片压力）

- `switchable_transport` 在 ICE 切换后把 `video_backlog_bytes()` 交给 `active_`（ICE），
  但 `rides_relay()` 让关键帧、AV1 补丁、tile refresh 与 tile clock 继续走 `relay_`。
  relay 写队列堆起视频帧而 ICE 空闲时，`/api/stats` 的 `backlog_bytes` 只有 ICE 的值，
  `session_controller` 的 `>512 KiB` 瓦片降频阈值也看不到这份积压。`take_video_drops()`
  早已同时汇总两条路径，积压读数却没有。
- `switchable_transport::video_backlog_bytes()` 改为 `active_` 与 `relay_` 之和；两者是同一
  对象（切换前或未装 ICE）时只算一次，与 `take_video_drops()` 的去重口径一致。
- 证据：
  - `backend/build/molink-core-switchable-test` 输出 `61 checks, 0 failures`（新增 5 项：切换前
    共享 relay 只计一次 512 KiB；切换后 ICE 96 KiB + relay 512 KiB 报 608 KiB；relay 单独
    700 KiB 越过 512 KiB 阈值；两条队列清空报 0）。
  - 反向验证：把 `video_backlog_bytes()` 改回只返回 `active_` 重编，同一用例报
    `FAIL: after the switch the relay queue still counts toward the backlog` 与
    `FAIL: a full relay queue alone crosses the tile pressure threshold`（`61 checks, 2 failures`）；
    恢复后 0 失败。
  - `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j4`：141 项 `100% tests passed`
    （9 项 skip）；`molink-core --version` 报 0.12.516；`tools/check-version-sources.sh` 报
    0.12.516，platform branches / includes 两项通过。
- 版本 0.12.516。
- 下一步：等 0.12.507 的 24 小时长稳跑满（12-20 12:08）后读 `.report`，合格则勾选 M4 的
  24 小时项。

### 2026-12-19（WebTransport 在途积压把文件流也算进去）

- 0.12.514 把 WebTransport 的可靠流按通道限额后，控制文本与超过 datagram
  上限的视频帧走控制流、文件块走单独的文件流，两条流各有 640 KiB 窗口；但
  `wt_transport::video_backlog_bytes()` 只返回控制流的待发字节
  `stream_pending(reliable_)`。文件传输把文件流填满（两整块 200 KiB 之后文件流
  已有 400 KiB 待发）而控制流空闲时，`/api/stats` 的 `backlog_bytes` 仍是 0，
  `session_controller` 的瓦片降频判断（`>512 KiB`）也看不到这份积压。
- `wt_transport::video_backlog_bytes()` 改为两条可靠流待发字节之和
  （`stream_pending(reliable_) + stream_pending(file_stream_)`），与其它传输
  「单窗口报全部在途」的口径一致；两条流各自的准入规则与窗口不变。
- 证据：
  - `build-h3pend/molink-core-wt-loopback-test` 新增两项断言，输出
    `wt reliable: file chunks accepted 2, refused 6, backlog=412696 B`、
    `wt reliable: control 4 accepted, oversize video accepted=0, drops=1,
    backlog=740504 B`、`0 failure(s)`（只算控制流时两行分别只有 `3032 B` 与
    `330840 B`）。
  - 反向验证：把 `video_backlog_bytes()` 改回只返回控制流探针重编，同一用例报
    `FAIL: the backlog includes the bytes queued on the file stream` 与
    `FAIL: the video backlog sums the control and file streams`，`2 failure(s)`；
    恢复后 `0 failure(s)`。
  - `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j2`：141 项
    `100% tests passed`（9 项 skip）；`tools/check-version-sources.sh` 报 0.12.515，
    platform gates 两项通过。
- 版本 0.12.515。
- 下一步：等 0.12.507 的 24 小时长稳跑满（12-20 12:08）后读 `.report`，合格则勾选
  M4 的 24 小时项。

### 2026-12-19（WebTransport 可靠流按通道限额并报告在途积压）

- 0.12.496 起各传输都按通道份额限额，只有 WebTransport 的可靠流仍是两套无界
  `stream_transport`：控制/音频/文件与超过 datagram 上限的视频帧共用一条 QUIC
  流无界入队，`video_backlog_bytes()` 恒为 0。原因是没有读取这条流待发字节的入口：
  h3 连接的 `stream_pending_bytes()` 只统计 nghttp3 的流，WebTransport 流由
  `write_wt_stream()` 直接写进 QUIC 的发送队列。
- libuvcpp 新增 `uvcpp_quic_connection::stream_pending_bytes(stream_id)`（一条流
  发送队列里尚未确认的字节）；h3 连接的 `stream_pending_bytes()` 对 `raw` 流
  （即 WebTransport 流）回落到这个计数。旧归档没有该探针时仍按 0 计、行为不变。
- `wt_transport` 新增 `attach_connection()` 接 h3 连接，可靠流写入前用
  `ws_write_admit()` 与直连 h1/h2/h3 WebSocket 同一窗口（640 KiB：control/audio
  可用满，文件上限 512 KiB，视频上限 256 KiB，空队列时单帧超份额视频仍放行）：
  - 文件块超过文件份额拒收（由拉取循环重试），不计 drop；
  - 大于 datagram 上限的视频帧超过份额拒收并计入 `take_video_drops()`；
  - 控制消息超过整窗时以 1008 关闭（`webtransport send backlog exceeded`）；
  - `video_backlog_bytes()` 返回控制流待发字节；`h3_ws_listener` 在 `on_open`
    后把 h3 连接交给 transport。
- 证据：
  - `build-h3pend/molink-core-wt-loopback-test`（带原始流探针的 libuvcpp）追加
    「停转事件循环、文件流/控制流打满」用例，输出
    `wt reliable: file chunks accepted 2, refused 6`、
    `wt reliable: control 4 accepted, oversize video accepted=0, drops=1,
    backlog=330840 B`、`wt reliable: control refused 2, open=0`、`0 failure(s)`。
  - 反向验证：把 `admit_reliable()` 改为恒返回 true 重编，同一用例 5 项失败
    （`file chunks accepted 8, refused 0`、`control refused 0, open=1`）；把探针对
    原始流的回落去掉后 6 项失败（`backlog=0 B`）；恢复后 0 失败。
  - 旧归档（无 `stream_pending_bytes()`）：`build/molink-core-wt-loopback-test` 输出
    `SKIP reliable window: no stream_pending_bytes probe`、`0 failure(s)`。
  - `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j8`：141 项
    `100% tests passed`；`tools/check-version-sources.sh` 报 0.12.514，platform gates
    两项通过。
- 版本 0.12.514。
- 下一步：等 0.12.507 的 24 小时长稳跑满后读 `.report`、合格则勾选 M4 的 24 小时项；
  同时把 libuvcpp 的原始流探针提交上游并出新归档。

### 2026-12-19（QUIC 直连流报告在途积压，供统计面板与瓦片降频使用）

- 0.12.496 给 `stream_transport` 加了按通道的写入窗口，但 `video_backlog_bytes()`
  一直用基类默认值恒返回 0：`api.cpp` 的 `/api/stats` 把 QUIC 直连会话的
  `backlog_bytes` 报成 0，`session_controller.cpp` 的瓦片降频判断
  （`video_backlog_bytes() > 512 KiB`）在这条路径上也永不触发，即使窗口里压满了几 MiB 视频。
  其他写入方（直连 WebSocket、h2/h3 WebSocket、h2/h3 中继、raw-stream 中继、UDP 中继、
  P2P ICE）都返回各自队列的待发字节，只有 `stream_transport` 漏了。
- `stream_transport::video_backlog_bytes()` 返回已交给写入方、尚未收到完成确认的字节
  （`inflight_`，与 `note_write()` 配对，覆盖共用同一窗口的视频/文件/控制通道）；
  无界写入（TCP、进程内写入）不计在途，仍报 0，与 `inflight_bytes()` 一致。
- 证据：
  - `backend/build/molink-core-stream-budget-test`：`stream_transport budget: 141 checks,
    0 failures`（新增 4 项：无界传输报 0、视频打满份额时 `video_backlog_bytes()` 等于
    在途 3.5 MiB 并越过 512 KiB 降频阈值、窗口排空后归零）。
  - 反向验证：把 `video_backlog_bytes()` 改为恒返回 0 重编，同一用例报
    `FAIL: the video backlog reports the bytes waiting in the window` 与
    `FAIL: a saturated QUIC window crosses the tile pressure threshold`，
    `141 checks, 2 failures`；恢复后 0 失败。
  - `env -u LD_LIBRARY_PATH ctest --test-dir backend/build -j4`：141 项
    `100% tests passed`（9 项 skip 与上轮相同）；`molink-core --version` 报 0.12.513；
    `tools/check-version-sources.sh` 报 0.12.513，platform gates 两项通过。
- 版本 0.12.513。
- 仍未做（下一步）：WebTransport 可靠控制流仍是无界 `stream_transport`（需要把
  h3 连接的 `stream_pending_bytes()` 探针接进 `wt_transport` 才能按通道限额），
  留待单独切片。

### 2026-12-19（ICE/P2P 传输的本地丢帧计数与通道限额）

- 通道份额此前已覆盖直连 WebSocket / TCP / QUIC、h2/h3 WebSocket、h2/h3 中继、
  raw-stream 中继、UDP 中继与 WebTransport，只有 P2P ICE 腿 `juice_transport`
  仍把 `send_binary()` / `send_text()` 直接交给 `ice_agent::send()`：所有通道共用
  一条无界的 socket 发送队列，视频帧从不被拒、`take_video_drops()` 恒为 0，
  `video_backlog_bytes()` 也是 0，宿主侧统计看不到这条路径的丢弃与积压。
- `ice_agent` 新增 `pending_send_bytes()`，读 libuv 的 UDP 发送队列字节数；
  `juice_transport` 新增按通道的 `send_binary(channel)` / `send_text(channel)`，
  复用 `relay_write_fits()` 的 8 MiB 窗口 / 256 KiB 控制预留 / 256 KiB 文件份额：
  视频超份额计一次 drop 并拒收该帧、文件块拒收由拉取循环重试、control/audio
  连整窗都放不下时以 1008 关闭（`ice send backlog exceeded`）；
  `video_backlog_bytes()` 返回 socket 队列字节数，`take_video_drops()` 读后复位。
- 证据：
  - 新增 `juice_transport_backlog_test`：两个真实 libjuice agent 在宿主 IPv4 host
    候选上连成一对，发送端包成 `juice_transport`，停转事件循环让 socket 队列积累，
    输出 `ice send backlog: video 14 frames, file 2 chunks, drops 1, queued 7930763 B`、
    `ice send backlog: control after drain received over 94 datagrams`、
    `0 failure(s)`；恢复循环后队列排空且新的控制文本穿过 ICE 对端到达。
  - 反向验证：把 `admit_channel()` 改为一律放行后，同一用例报
    `FAIL: the refused video frame is counted as a drop` 与
    `FAIL: file chunks are refused once the window is full`，2 项失败并退出 1
    （`video 64 frames, file 8 chunks, drops 0, queued 35951787 B`）；恢复后 0 失败。
  - 版本 0.12.512。
- 仍未做（下一步）：WebTransport 可靠控制流仍是无界 `stream_transport`（需要把
  h3 连接的 `stream_pending_bytes()` 探针接进 `wt_transport` 才能按通道限额），
  留待单独切片。

### 2026-12-19（WebTransport 发送端的本地丢帧计入 `take_video_drops()`）

- 其他传输（直连 WebSocket / TCP / QUIC、h2/h3 WebSocket、h2/h3 中继、raw-stream 中继、
  UDP 中继）都已把本地拒收的视频帧计入 `take_video_drops()`，供 `session_controller`
  喂给 `video_pipeline().note_dropped()`、`video.drop reason=budget` 日志与 `stream_qos`
  的 `reason=egress`；WebTransport 的 `wt_transport` 一直用基类默认值恒返回 0。
- `wt_transport::send_binary(video, ...)` 把一帧拆成多个 H3 datagram 发出，QUIC 的
  datagram 队列（1 MiB）满时 `send_datagram()` 返回 `UV_ENOBUFS`，该帧在接收端无法重组、
  实际已丢失，但此前只把 `send_binary` 返回 false，宿主统计与降档看不到这次丢弃。
  现在任一 datagram 被拒即为该视频帧计一次 drop；`take_video_drops()` 同时汇总可靠流
  `stream_` / `file_transport_` 的计数（大于 `kDatagramFrameLimit` 的视频帧走可靠流），
  读后复位与其余传输一致。
- 证据：
  - `build-quic/molink-core-wt-loopback-test` 追加饱和用例：握手完成后停止驱动事件循环，
    从宿主侧 `wt_transport` 连发 12 个 200 KiB 视频帧，输出
    `wt backlog: video refused 7 of 12 frames, drops 7`、`0 failure(s)`，并断言
    `take_video_drops()` 读后归零。
  - 反向验证：把 `++video_drops_;` 注释掉重编，同一用例输出
    `wt backlog: video refused 7 of 12 frames, drops 0` 与
    `FAIL: a refused video frame is counted as a drop`，1 项失败；恢复后 0 失败。
  - 版本 0.12.511。
- 仍未做（下一步）：WebTransport 可靠控制流仍是无界 `stream_transport`（需要把
  h3 连接的 `stream_pending_bytes()` 探针接进 `wt_transport` 才能按通道限额），
  P2P ICE UDP 的 `juice_transport` 也还没有本地丢帧计数；留待单独切片。

### 2026-12-19（UDP 中继发送队列按通道限额并把控制/音频排在视频积压前）

- 0.12.500–0.12.509 给 WebSocket 直连、h2/h3 WebSocket、宿主侧 web 会话、
  h2/h3 中继与 raw-stream 中继都加了通道份额，只有最后一条中继腿
  `udp_relay_transport`（`/v1/relay` 的 UDP 数据报路径）还是整条 8 MiB
  `pending_` 队列：视频帧被拆成上百个分片后与文件分片、JSON 控制消息混在同一个
  FIFO 里，控制/音频没有任何额度或优先级，队列满时还会静默丢掉控制分片；
  `video_backlog_bytes()` / `take_video_drops()` 也没有实现，宿主侧拿不到背压读数。
- `udp_relay_transport` 现在按与其他中继相同的口径限额：
  - 新增按通道的 `send_binary(channel)` / `send_text(channel)`，准入复用
    `relay_write_fits()` 与 raw-stream 中继同一窗口（8 MiB、控制预留 256 KiB、
    文件份额 256 KiB；视频上限 7.5 MiB，空队列时单帧超份额视频仍放行）；拒绝视频
    计入 `take_video_drops()`，拒绝文件块返回 false 由拉取循环重试，控制/音频连整窗
    都放不下时以 `udp relay send backlog exceeded` 结束链接；
  - 排队分为两条：控制/音频进 `priority_`，视频/文件按发送顺序进 `bulk_`，
    `pump_datagrams()` 每次先取 `priority_`，所以单帧视频的数百个分片不会把控制
    消息压在它们后面；
  - `video_backlog_bytes()` 返回排队中的视频字节，`take_video_drops()` 复位计数；
    旧的无通道 `send_binary` 按 MOLK 包头分类通道（同 `stream_transport`）。
- 证据：
  - 新增 `udp_relay_backlog_test`：回环 UDP 假中继（`uvcpp_udp`）回 `relay-ready`
    后测试停掉事件循环让 libuv 发送队列与传输队列堆起来，真实
    `udp_relay_transport` 依次发送：`udp relay backlog: video 15 frames, drops 1,
    queued 7612470 B`、`udp relay backlog: control text after 110426 B of 113083 B
    received (97 datagrams, 94 fragments)`、`udp relay transport backlog: 0
    failure(s)`；断言视频填到份额后下一帧被拒且计为丢帧、256 KiB 文件块在视频饱和
    时仍可入、第二块被拒、控制与音频仍可入、恢复事件循环后控制文本先于 7.6 MB
    视频积压到达。
  - 反向验证：把控制/音频改回与视频同队列（`latency_sensitive = false`）重编，同一
    用例输出 `control text after 8042450 B of 8042707 B received (6712 datagrams,
    6709 fragments)` 并报 `FAIL: the control datagram is paced ahead of the queued
    video fragments`、退出 1；把 `admit_channel()` 改成恒放行重编，报 `FAIL: the
    refused video frame is counted as a drop` 与 `FAIL: a second file chunk is refused
    at the full window`（`video 64 frames, drops 0, queued 33518672 B`）、退出 1；
    恢复后 0 失败。
  - `env -u LD_LIBRARY_PATH ctest --test-dir build-webws -j4`：137 项 100% 通过
    （4 项 skip：`update_network`、`nvenc`、`nvenc_stream`、`h2_relay_backlog`），
    8.76 s；`check-version-sources.sh`、`check-platform-branches.py`、
    `check-platform-includes.py` 全过，版本 0.12.510。
- 版本 0.12.510。

### 2026-12-19（h3 中继传输写入窗口：与直连 h1/h2/h3 共用通道份额）

- 0.12.508 给 h2 中继腿 `h2_relay_transport` 加了通道份额后，relay ladder 的 h3 腿
  `h3_relay_transport`（观看端经 RFC 9220 扩展 CONNECT 连 `/v1/relay`）仍只覆盖
  `send_binary(data, len)`，按通道的 `send_binary(channel)` / `send_text(channel)` 落到
  基类默认直通 libuvcpp：视频、文件、控制在同一条 h3 流上无界入队，中继对端停止读取
  时控制与文件块排在整个视频积压之后。
- `h3_relay_transport` 按 h2 腿同一模式覆盖按通道发送，复用 `ws_send_window.h` 的
  `ws_write_admit()` 与同一 640 KiB 窗口（control/audio 可用满、文件上限 512 KiB、视频
  上限 256 KiB，空队列时单帧超份额视频仍放行）；被拒视频计为 drop，文件块拒收由拉取
  循环重试，control/audio 连整窗都放不下时以 1008 关闭（`http3 relay send backlog
  exceeded`）。积压量来自 `connection_pending_send_bytes()`，旧 libuvcpp 归档上没有该
  探针时按 0 计、行为不变。
- 证据：
  - 新增 `h3_relay_backlog_test`：loopback h3 WebSocket 假中继（`uvcpp_h3_ws_server`，
    自签证书）在 `on_open` 回 `relay-ready` 后停转事件循环，真实 `h3_relay_transport`
    依次发送：`h3 relay backlog: video 4 frames, drops 1, queued 520367 B`、
    `h3 relay transport backlog: 0 failure(s)`；仅一个 256 KiB 文件块可入、下一块被拒、
    控制文本与音频仍可发、积压 520367 B > 0，恢复读取后全部送达。反向验证：把
    `admit_channel()` 改回放行，同一用例 5 项失败并退出 1（`video 64 frames, drops 0,
    queued 4653526 B`）。
  - `env -u LD_LIBRARY_PATH ctest --test-dir build-webws -j4`：136 项 100% 通过（3 项
    skip：`update_network`、`nvenc`、`nvenc_stream`），8.75 s；其中
    `h2_relay_backlog|h2_ws_backlog|web_ws_backlog|ws_send_window` 4 项 0.18 s 全过。
  - 旧归档（`1.13.1`）的默认构建对象编译通过（无 `pending_send_bytes()`，窗口按 0 计）。
  - `check-version-sources.sh`、`check-platform-branches.py`、`check-platform-includes.py` 全过；版本 0.12.509。

### 2026-12-19（h2 中继传输写入窗口：与直连 h1/h2/h3 共用通道份额）

- 0.12.506 给宿主的 web/h2/h3 websocket 写入路径加了通道份额，但 relay ladder 的 h2 腿
  `h2_relay_transport`（观看端经 h2 扩展 CONNECT 连 `/v1/relay`）只覆盖了
  `send_binary(data, len)`，按通道的 `send_binary(channel)` / `send_text(channel)` 落到基类
  默认直通 libuvcpp：视频、文件、控制在同一条 h2 流上无界入队，中继对端停止读取时控制与
  文件块排在整个视频积压之后。
- `h2_relay_transport` 覆盖按通道的 `send_binary`/`send_text`，复用 `ws_send_window.h` 的
  `ws_write_admit()` 与同一 640 KiB 窗口（control/audio 可用满、文件上限 512 KiB、视频上限
  256 KiB，空队列时单帧超份额视频仍放行）；被拒视频计为 drop，文件块拒收由拉取循环重试，
  control/audio 连整窗都放不下时以 1008 关闭（`http2 relay send backlog exceeded`）。
  积压量来自 `connection_pending_send_bytes()`，旧 libuvcpp 归档上按 0 计、行为不变。
  `h3_relay_transport`（HTTP/3 腿）同一模式，尚未覆盖，留待单独切片。
- 证据：
  - 新增 `h2_relay_backlog_test`：loopback h2c 假中继接受 extended CONNECT、回
    `relay-ready` 后停转事件循环，真实 `h2_relay_transport` 依次发送：
    `h2 relay backlog: video 5 frames, drops 1, queued 520367 B`、
    `h2 relay transport backlog: 0 failure(s)`；仅 256 KiB 文件块可入、下一块被拒、控制文本与
    音频仍可发、积压 520367 B > 0，恢复读取后全部送达。反向验证：把 `admit_channel()` 改回
    放行，同一用例 5 项失败并退出 1（`video 64 frames, drops 0, queued 4064657 B`）。
  - `env -u LD_LIBRARY_PATH ctest --test-dir build-webws -j4`：136 项 100% 通过（3 项 skip：
    `update_network`、`nvenc`、`nvenc_stream`），8.76 s；其中
    `h2_relay_backlog|h2_ws_backlog|web_ws_backlog|ws_send_window` 4 项 0.46 s 全过。
  - 旧归档（`molink-deps/uvcpp`）的 `build-quic` 上同一目标编译通过并按设计 SKIP（77，
    `SKIP: this libuvcpp has no h2 ws pending_send_bytes() probe`）。
  - `check-version-sources.sh`、`check-platform-branches.py`、`check-platform-includes.py` 全过；版本 0.12.508。

### 2026-12-19（宿主侧 h2/h3 浏览器会话共用写入窗口：`web_ws_transport`）

- 0.12.504 给 h2/h3 连接适配器（`h2_ws_transport` / `h3_ws_transport`）加了通道份额，但宿主
  `web_ws_transport` 仍把视频、文件、控制无界写入同一条会话：它是
  `uvcpp_web_app::websocket_connect()` 注册的 extended CONNECT 处理器（浏览器经 h2/h3 连
  `/ws/session` 走的就是这条），从不覆盖 `send_binary(channel)`/`send_text(channel)`，慢
  浏览器下控制与文件块排在整个视频积压之后。
- `web_ws_transport` 覆盖按通道的 `send_binary`/`send_text`，复用 `ws_send_window.h` 的
  `ws_write_admit()` 与同一 640 KiB 窗口（control/audio 可用满、文件上限 512 KiB、视频上限
  256 KiB，空队列时单帧超份额视频仍放行）；被拒视频计为 drop，文件块拒收由拉取循环重试，
  control/audio 连整窗都放不下时以 1008 关闭（`websocket send backlog exceeded`）。
- 积压量来自 libuvcpp 的 `uvcpp_web_ws_session::pending_send_bytes()`：框架层 h2/h3 适配器
  转发底层 `uvcpp_h2_ws_connection` / `uvcpp_h3_ws_connection` 的计数（libuvcpp PR #191，
  真实回环 h2 262154 / h3 524298 字节含 10 字节帧头，对端读取后回落到 0）。现行发布归档
  （1.13.1 / 1.16.0）没有这个访问器，`connection_pending_send_bytes()` 模板探测失败时积压
  按 0 计，行为与改前一致；带探针的 libuvcpp 上自动生效。
- 证据：
  - 新增 `web_ws_backlog_test`：真实 `uvcpp_web_app`（h2c）+ `uvcpp_web_ws_session` 处理器，
    客户端握手后停读；由 `web_ws_transport` 依次发送：`web ws backlog: video 5 frames,
    drops 1`、`web ws transport backlog: 0 failure(s)`；仅 256 KiB 文件块可入、下一块被拒、
    控制文本与音频仍可发，恢复读取后全部送达。在 1.16.1-webpend 前缀上 0 失败；在 1.13.1
    前缀上按设计 SKIP（77，输出 `SKIP: this libuvcpp has no web ws session
    pending_send_bytes() probe`）。反向验证：把 `send_binary(channel)` 改回直通，同一用例
    8 项失败并退出 1（`video 64 frames, drops 0`）。
  - `env -u LD_LIBRARY_PATH ctest --test-dir build-webws -R
    "web_ws_backlog|h2_ws_backlog|ws_send_window"`：3 项 100% 通过，0.37 s；
    1.16.1-webpend 前缀下 `molink-core`、`molink-core-web-ws-backlog-test` 全部重新编译通过。
  - libuvcpp PR #191：`web_app_h2_ws_func` / `web_app_h3_ws_func` 各加一段真实回环探针；
    `ctest -R "h2_ws|http3_ws|web_app_h2_ws|web_app_h3_ws|web_ws_ext"` 6 项全过，
    `check_docs` / `check_doc_versions` / `check_doc_lines` 全过。
  - `check-version-sources.sh`、platform branches / includes 全过；版本 0.12.506。

### 2026-12-19（宿主剪贴板宣布计数探针改为等计数落地）

- 功能套件里「宿主复制被计一次」那段在一次 CI 运行里报
  `FAIL: host copy 3 is counted once per copy (announced +1)`：X11 剪贴板 watcher 每 800 ms
  轮询一次、每次读选区预算 400 ms，而 `host_clipboard_announce_session` 在第二次写入后只
  固定睡 1.0 s 就回去读 `/api/stats`，争用的 runner 上第二条（无观看端的）宣布还没计数。
- 探针改为轮询 `/api/stats` 的 `clipboard.announced` / `announced_unrouted`，直到两条都
  落地或到上限（`max(5.0, timeout/2)`）；断言仍要求恰好 +2，重复计数（issue #670）
  照样会红。该段不经过传输层，与 h1/h2/h3 写入窗口无关。
- 版本 0.12.505。

### 2026-12-19（h2/h3 WebSocket 写入窗口：与 h1 共用同一通道份额）

- 0.12.501 给直连 h1 WebSocket（`ws_transport`）加了按通道限额，但 h2 扩展 CONNECT
  （`h2_ws_transport`，RFC 8441）与 h3 WebSocket（`h3_ws_transport`，RFC 9220，host 端
  `h3_ws_listener` 也用）从不覆盖 `send_binary(channel)`/`send_text(channel)`：视频、文件、
  控制在同一条 h2/h3 流上无界入队，慢观众下控制与文件块排在整个视频积压后面。
- 新增 `transport/ws_send_window.h`：`ws_write_admit()` 统一三条 websocket 写入路径的
  640 KiB 窗口（control/audio 可用满、文件上限 512 KiB、视频上限 256 KiB，空队列时单帧
  超份额视频仍放行），以及 `exposes_pending_send_bytes` / `connection_pending_send_bytes`
  模板探测；`ws_transport` 改为复用这份实现。
- `h2_ws_transport` 与 `h3_ws_transport` 增加按通道的 `send_binary`/`send_text`、
  `admit_channel()`、`video_backlog_bytes()`、`take_video_drops()`：被拒视频计为 drop，
  文件块拒收由拉取循环重试，control/audio 连整窗都放不下时以 1008 关闭（`http2/http3
  send backlog exceeded`）。积压量来自 `pending_send_bytes()`：libuvcpp 现行发布归档
  （1.13.1 / 1.16.0）的 h2/h3 WebSocket 还没有这个访问器，探测失败时窗口积压按 0 计，
  行为和改前一致；带探针的 libuvcpp 上自动生效。
- 证据：
  - 新增 `ws_send_window_test`：18 项检查 0 失败（视频份额与空队列大帧规则、文件 256 KiB
    份额、control/audio 整窗、close_policy 边界，以及带/不带 `pending_send_bytes()` 两种
    类型的探测）。1.13.1 前缀输出 `h2 ws exposes pending_send_bytes: no` / `h3 ... no`；
    1.16.1-pend 前缀（libuvcpp h2/h3 探针）输出均为 `yes`。
  - 新增 `h2_ws_backlog_test`：真实 loopback h2c WebSocket 对端在握手后停读，由
    `h2_ws_transport` 依次发送：`h2 ws backlog: video 5 frames, drops 1`、
    `h2 ws transport backlog: 0 failure(s)`；仅 256 KiB 文件块可入、下一块被拒、控制文本与
    音频仍可发，恢复读取后全部送达。在 1.16.1-pend 上 0 失败；在 1.13.1 前缀上按设计
    SKIP（77）。反向验证：把 `send_binary(channel)` 改回直通，同一用例 8 项失败并退出 1
    （`video 64 frames, drops 0`）。
  - `env -u LD_LIBRARY_PATH ctest --test-dir build-quic -j4`：146 项 100% 通过（2 项 skip：
    `update_network` 与旧 libuvcpp 上的 `h2_ws_backlog`），18.40 s；
    `molink-core-switchable-test` 57 checks / 0 failures；`molink-core --version` 报
    0.12.504；`check-version-sources.sh`、platform branches / includes 全部通过。
- 版本 0.12.504。

### 2026-12-19（直连 WebSocket 写入窗口按通道限额：视频 256 KiB、文件份额 256 KiB、控制预留 128 KiB）

- 0.12.493 起 relay、QUIC 流、直连 TCP、raw-stream 中继和直连 WebSocket 都收紧了视频窗口，但
  直连 WebSocket（`ws_transport`，`/ws/session` 路径）的 `send_binary(channel)` 只检查 video：
  file 分块、control 与 audio 仍绕过窗口直接进 libuvcpp 写队列，观众停止读取时队列可以无限
  增长（文件分块和终端/控制消息一起排在后面）。
- `ws_transport` 现在按和其他写入方同一口径限额（`relay_write_budget.h` 新增
  `kRelayWebSocketWindowBytes` = 640 KiB、`kRelayWebSocketReserveBytes` = 128 KiB）：
  - control/audio 可用满 640 KiB 窗口；文件上限 = 512 KiB；视频上限 = 256 KiB（与改前相同，
    窗口的增量正好是 256 KiB 文件份额）；单帧超过份额的视频仍只在空队列时放行（大关键帧
    规则），文件块不享受例外；
  - `send_binary(channel)` 与新增的 `send_text(channel, text)` 都先过 `admit_channel()`：
    视频被拒时计入 `take_video_drops()`，文件分块被拒时返回 false 由拉取循环重试同一偏移；
    control/audio 连整个窗口都放不下时按 TCP/relay 的语义以 1008 关闭会话（对端已不读）。
- 证据：
  - 新增 `backend/tests/ws_transport_backlog_test.cpp`：真实 loopback WebSocket 对端（握手后
    客户端停掉事件循环不读），由 `ws_transport` 在宿主循环线程上依次发送，`ws backlog:
    video 4 frames (258048 B), drops 1`、`ws transport backlog: 0 failure(s)`，0 失败；断言
    视频恰好填到 256 KiB 份额、下一帧被拒、整块 256 KiB 文件仍入队、第二个文件块被拒、控制
    文本与音频仍可发，恢复读取后全部送达。
  - 反向验证：把 `send_binary(channel)` 改回只拦 video 重编，同一用例 5 项失败（下一文件块
    未被拒、控制/音频/控制消息送达等）并退出 1；恢复后 0 失败。
  - `molink-core-switchable-test`：57 项检查 0 失败（`relay_write_fits` 的 WebSocket 拆分新增
    7 项：视频份额仍 256 KiB、文件 256 KiB 分块在视频打满时可入、文件停在 512 KiB bulk 上限、
    控制预留仍可用、audio 可用剩余窗口）。
  - 端到端 `relay_slow_consumer.py --synthetic --rates 1.5 --size-mib 4` 退出码 0：文件
    4194304/4194304 字节、sha256 一致、份额 75.8%，控制中位 236 ms / 最大 872 ms。
  - `env -u LD_LIBRARY_PATH ctest --test-dir build-quic -j4`：144 项全过（1 项 skip：
    `update_network`），18.72 s；`tools/check-version-sources.sh` 报 0.12.501；platform
    branches / includes 两项通过。
- 版本 0.12.501。

### 2026-12-19（WebSocket 中继写窗口的文件份额与其余写入路径统一为 256 KiB）

- 0.12.493 给 `relay_transport` 的 1 MiB 写窗口留了 128 KiB 文件份额，之后 0.12.496–498
  把直连 WebSocket、QUIC 直连流、直连 TCP、raw-stream 中继都统一成「控制预留 256 KiB、
  文件份额 256 KiB（视频上限 = 窗口 − 512 KiB）」，只剩 WebSocket 中继还是 128 KiB。
  链路饱和时视频能把文件上限压到 640 KiB、文件只剩 128 KiB 的空隙，和其余路径不一致。
- `relay_transport.cpp` 的 `kFileShareBytes` 改为 256 KiB：视频上限 512 KiB，文件上限
  仍为 768 KiB，控制/音频照旧可用满 1 MiB 窗口；`switchable_transport_test.cpp` 的调度
  压测改成 256 KiB 份额，并新增两条 `relay_write_fits` 检查（512 KiB 处视频拒绝、
  512 KiB 处在途时整块 256 KiB 文件可入）。
- 证据：
  - `build-quic/molink-core-switchable-test`：50 项检查 0 失败（新增 2 项），调度压测
    的文件份额从 128 KiB 份额的 66.7% 升到 256 KiB 份额的 99.8%。
  - 反向验证：把 `kRelayWebSocketFileShareBytes` 改回 `128 * 1024` 重编，新增的
    「512 KiB 处视频拒绝」断言失败（`FAIL: relay video stops at the window minus
    256 KiB reserve and 256 KiB file share`）并退出 1；恢复后 0 失败。
  - `env -u LD_LIBRARY_PATH ctest --test-dir build-quic -j4`：143 项全过（1 项 skip：
    `update_network`），17.92 s；`tools/check-version-sources.sh` 报 0.12.500；
    platform gates 两项通过。
- 版本 0.12.500。

### 2026-12-19（QUIC 中继写队列的通道限额补上本地端点回归）

- 0.12.498 把 `quic_relay_transport` 与 `relay_stream_transport` 一起接入
  `relay_write_fits()`，但只给了 TCP 中继一块真实 loopback 端点的用例，QUIC 中继那条腿
  仅验证过编译与共用策略。本轮补上真实 QUIC 中继端点的单测
  （`backend/tests/quic_relay_backlog_test.cpp`）：测试用 `uvcpp_quic_server` 在 127.0.0.1
  起一条 ALPN 为 `molink-relay` 的端点，回答 `relay-ready` 握手后不再读取流；客户端
  `quic_relay_transport` 用同一份生成的设备证书连接，断言与 TCP 中继同一口径的四件事：
  视频只填满 `8 MiB − 256 KiB − 256 KiB = 7.5 MiB`（30 个 256 KiB 帧）后的下一帧被拒、
  拒收视频不关闭中继连接、随后整个 256 KiB 文件块仍可入队、控制消息仍可发，且拒收计入
  `take_video_drops()`。
- 证据：
  - `build-quic/molink-core-quic-relay-backlog-test`：`quic relay backlog: 0 failure(s)`，
    退出码 0。
  - 反向验证：把 `quic_relay_transport.cpp` 传给 `relay_write_fits()` 的
    `kRelayStreamFileShareBytes` 改成 `0` 重编，同一用例 3 项失败（video 份额、视频队列
    字节数、256 KiB 文件块入队）并退出 1；恢复后 0 失败。
  - `env -u LD_LIBRARY_PATH ctest --test-dir build-quic -j4`：143 项全过（1 项 skip：
    `update_network`），共 18.05 s；`tools/check-version-sources.sh` 报 0.12.499；
    platform branches / includes 两项通过。
  - 该用例只在非 Windows + 带 OpenSSL 的构建里登记（与 `quic_loopback` 同一条件）；无
    QUIC 的 libuvcpp 打印 SKIP 并退出 77。
- 版本 0.12.499。

### 2026-12-18（raw-stream 中继写队列按通道限额：视频让出 256 KiB 文件份额，控制预留 256 KiB）

- 之前几轮分别收紧了 relay WebSocket（0.12.493）、直连 WebSocket（0.12.495）、QUIC 直连流
  （0.12.496）和直连 TCP（0.12.497），但 relay 还有两条 **raw-stream 中继**路径没有覆盖：
  `relay_ladder` 优先尝试的 `quic_relay_transport`（QUIC 中继）和 `relay_stream_transport`
  （TCP 中继）。两者的发送队列仍是单一 8 MiB 总窗口，视频或文件把队列填满后直接
  `fail("relay send backlog exceeded")` 结束整个中继会话；视频能占满全部窗口，文件分块没有
  独立份额，控制消息也只能排在视频之后。
- `relay_write_budget.h` 新增共用常量 `kRelayStreamBacklogBytes`（8 MiB）、
  `kRelayStreamReserveBytes` / `kRelayStreamFileShareBytes`（各 256 KiB），两条 raw-stream
  中继都改为带通道的写入回调并按 `relay_write_fits()` 口径入队：
  - control/audio 可用满 8 MiB 窗口；
  - 文件上限 = 窗口 − 256 KiB，视频上限 = 窗口 − 512 KiB；
  - 视频/文件超过自己的份额时分别返回 false（会话层请求关键帧 / 文件拉取重试同一偏移），
    不再关闭中继链接；只有可靠通道越过整个窗口才按原语义断链；
  - 两条中继补上 `send_binary(channel)` / `send_text(channel)` 显式通道路由与
    `take_video_drops()` / `video_backlog_bytes()` 统计，内层 `stream_transport` 用
    `channel_write_fn` 保留通道信息。
- 证据：
  - 新增 `relay_stream_backlog_test`（真实 loopback TCP 中继端点）：握手应答后停止读取，
    验证视频只填满 `8 MiB − 256 KiB − 256 KiB` = 15 个 512 KiB 帧、视频队列等于 7.5 MiB、
    被拒视频帧不关闭链路、随后整个 256 KiB 文件块仍入队、控制消息仍可发、拒收计入
    `take_video_drops()`；`build-quic/molink-core-relay-stream-backlog-test` 0 失败。
  - 反向验证：把视频/文件的继续分支去掉（改回溢出即 `fail()`）重编，同一测试 5 项失败：
    「video backlog equals the accepted frames」「a refused video frame does not close the
    relay link」「a 256 KiB file chunk fits beside saturated video」「control still fits after
    video and the file chunk」「refusing video never tears the relay session down」，并打印
    `relay closed early: relay send backlog exceeded`；恢复后 0 失败。
  - `env -u LD_LIBRARY_PATH ctest --test-dir build-quic -j4`：142 项全过（1 项 skip：
    `update_network`），19.08 s；`molink-core --version` 报 0.12.498；
    `tools/check-version-sources.sh` 报 0.12.498，platform gates 两项通过。
  - 限制：QUIC 中继分支只验证了编译与共用策略（无本地 QUIC 中继端点测试），
    TCP 中继有上面的真实端点用例。
- 版本 0.12.498。

### 2026-12-18（直接 TCP 写队列按通道限额：视频让出 256 KiB 文件份额，控制预留 256 KiB）

- relay（0.12.493）、直连 WebSocket（0.12.495）、QUIC 直连流（0.12.496）之后，四条有界写入
  路径里只剩直连 TCP：主机侧 `tcp_listener` 只按总字节 8 MiB 拒绝并把连接关掉（视频也能把
  队列打满），观众侧 `direct_proxy` 的 `tcp_backlog_admit()` 虽会丢视频，但视频仍能占满整个
  8 MiB，没有给文件分块留份额，慢链路上文件会撞上 `fail_link`。
- `tcp_backlog_policy.h` 的 `tcp_backlog_admit()` 改成和其他写入方同一口径：
  - 新增 `kTcpControlReserveBytes` / `kTcpFileShareBytes`（各 256 KiB）；
  - control/audio 可用满整个窗口；文件上限 = `窗口 − 256 KiB`；视频上限 = `窗口 − 512 KiB`；
  - 单帧超过自己份额的视频只在队列为空时放行（大关键帧规则），文件块不享受例外；
  - `tcp_listener` 改用带通道的写入回调，视频超过份额时返回 false（由会话层请求关键帧），
    只有可靠通道越过整个窗口才关闭连接。
- 证据：
  - `build-quic/molink-core-tcp-backlog-test`：16 项检查 0 失败，新增「视频份额上限 / 视频打满后
    整个 256 KiB 文件块仍可入队 / 控制预留仍可用 / 音频可用满窗口 / 空队列大视频帧放行」；
  - 反向验证：把 `kTcpFileShareBytes` 置 0 重编，同一测试 2 项失败（「the file share is 256 KiB」、
    「video is dropped once its slice is full」），恢复后 16/0；
  - `ctest --test-dir build-quic -j4` 141 项全过（1 项 skip），`molink-core --version` 报 0.12.497。
- 版本 0.12.497。

### 2026-12-18（QUIC 直连流写入窗口按通道限额：控制预留 256 KiB，视频让出 256 KiB 文件份额）

- relay（0.12.493）与直连 WebSocket（0.12.495）之后，有界写入路径里只剩 QUIC 直连会话的
  `stream_transport`（`quic_listener` 给的 8 MiB 在途窗口）还是一个窗口所有通道共用：
  视频先把 8 MiB 填满，256 KiB 的文件分块在窗口里找不到位置，要等完成回来重试。
- `stream_transport::write_fits()` 按通道限额（`stream_transport.h` 里新增两个公开常量，
  测试直接引用它们）：
  - `kControlReserveBytes` = 256 KiB 留给 control/audio，这两个通道仍可用满整个窗口；
  - `kFileShareBytes` = 256 KiB（一个文件分块）从视频份额里扣掉：视频最多占
    `窗口 − 256 KiB − 256 KiB`，文件可到 `窗口 − 256 KiB`，于是视频打满时一个整块
    文件分块仍放得下，控制消息也还有自己的 256 KiB；
  - 单帧超过自己份额的视频仍只在窗口为空时整帧发出（保留"大关键帧不拆"），文件块与其它
    可靠通道不享受这个例外；无界传输（TCP、进程内写入）不受影响。
- 证据：
  - `build-quic/molink-core-stream-budget-test`：137 项检查 0 失败。新增「视频打满份额后
    整个 256 KiB 文件块仍可入窗」「文件停在 窗口−预留」「视频份额满后等待」「排空后
    视频恢复可发」；原有填充循环改按文件/控制的上限重写。
  - 反向验证：把 `kControlReserveBytes` / `kFileShareBytes` 置 0 且 `stream_transport.cpp`
    换回改前实现，同一测试在「视频不再整窗填满」的断言处中止（`std::length_error`，
    测试不再通过）；恢复实现后 137/0。
  - `env -u LD_LIBRARY_PATH ctest --test-dir build-quic -j4`：141 项全过（1 项 skip：
    `update_network`），总耗时 18.69 s。
  - `tools/check-version-sources.sh` 报 0.12.496；`check-platform-branches.py` /
    `check-platform-includes.py` 通过。
- 版本 0.12.496。

### 2026-12-18（直连 WebSocket 给文件留份额：内核发送队列计入窗口 + 队列探针）

- 上一条记录留下的下一步是「不回帧确认的观众在直连路径仍是 4% 份额」。两处根因：
  1. `ws_transport::pending_bytes()` 只数 libuvcpp 自己的写队列；一帧写完就离开队列，
     数据落在内核 socket 发送缓冲里（实测可堆到 ~12 MiB），384 KiB 窗口看不到它；
  2. 即使窗口看到内核缓冲，接收端内核的接收缓冲也会先 ACK 再等应用读取（0.5 MiB/s 时
     堆到 ~6.8 MiB），发送端任何字节计数都看不见。
- 改法：
  - `platform/socket.h` 增加 `socket_send_queue_bytes()`：Linux `ioctl(SIOCOUTQ)`、
    macOS `SO_NWRITE`，Windows 返回 0（保持原窗口）；`ws_transport::pending_bytes()`
    把 libuvcpp 队列与内核发送队列相加（经 `get_tcp_client()->get_tcp()->fileno()` 取
    fd，模板探测保证旧版 libuvcpp 仍能编译）。
  - 宿主对不发 `frame_ack` 的观众每 100 ms 发一个 `ping` 队列探针
    （`capture/replay_policy.h` 的 `link_probe_due()` / `link_probe_holds_video()`）；
    `pong` 回来时记录最小往返作为基线，探针未回音超过「基线 + 100 ms」就跳过这一拍的
    视频帧，把接收端缓冲也排空。从不回 `pong` 的客户端（例如不处理 `ping` 的 Android
    客户端）永不触发，行为不变。
- 证据（本机 `--synthetic --size-mib 4`）：
  - `relay_slow_consumer.py --rates 1.5,4` 退出码 0：1.5 MiB/s 文件 4194304/4194304
    字节、sha256 一致，份额从 4.0% 升到 67.6%，控制中位 338 ms、最大 722 ms
    （改前中位 6024 ms、最大 7962 ms），积压估计 11.9 MiB → 1.1 MiB；4.0 MiB/s 份额
    67.6%、控制最大 192 ms。多次重复 1.5 MiB/s 份额 55.6–78.1%、控制最大 718–929 ms。
  - 0.5 MiB/s（额外慢档）：份额 6.2% → 73.5%，积压估计 6.8 MiB → 1.1 MiB，
    下载时长 133.6 s → 13.1 s。
  - `--viewer-feedback` 回归：1.5 MiB/s 份额 83.3%、控制最大 338 ms；
    4.0 MiB/s 份额 58.2%、最大 242 ms。
  - `ctest --test-dir build-quic` 141 项全过（1 项 skip）：新增 `platform_socket`
    的 `test_send_queue_bytes`（写满未读 socket 时内核队列 >0，读走后归零）与
    `replay_policy` 的 `test_link_probe`（8 项检查）。
  - `relay_slow_consumer.py` 的 fits 控制时延上界与 `--viewer-feedback` 一致改为
    1000 ms，并给默认静默模式也加了文件份额 ≥ 25% 的断言。
- 版本 0.12.495。

### 2026-12-18（慢接收端按页面方式回传绘制反馈：直连 WebSocket 文件份额 4% → 47–81%）

- 上一条记录留下的下一步是「直连 WebSocket 路径的文件份额约 3.8%，需按观众排队时延 /
  stream-gap 限速视频」。查下来宿主早就有这个手段：真实页面在 hello 里声明
  `capabilities.video.frame_ack`，每画一帧回 `{"type":"viewer-frames","acked":<frame_seq>}`，
  每秒再发 `{"type":"viewer","fps","dropped","rx","rtt"}`，推送时钟据此把未确认帧压在
  `viewer_ack_window()`（1–3 帧）里，慢观众的队列不会堆进内核缓冲。探针此前两条都不发，
  宿主只能按自己的时钟灌视频：libuvcpp 的 `pending_send_bytes()` 只算它自己的队列，写进
  内核的 ~10 MiB 看不见，384 KiB 窗口拦不住，256 KiB 的文件分块要排在它们后面 6–8 s。
- `tools/relay_slow_consumer.py` 增加 `--viewer-feedback`：hello 声明
  `video.frame_ack`、每个画面在按速率放行之后回一条 `viewer-frames`（用的是 FRAME 载荷里的
  `frame_seq`，和页面一致），每秒发一条 `viewer` 采样（fps=每秒画到的帧数、dropped=0、
  rx=每秒收到字节、rtt=最近一次 pong 往返）。**默认不改**：仍是那个不回话的观众，也就是原来的
  最坏情况；`--viewer-feedback` 是把页面本来会发的反馈补上。
- `--viewer-feedback` 下的判据：「链路装得下」时控制时延上限 1000 ms（页面反馈让宿主在途
  保持 3 帧绘制窗口 + 一个文件分块，几百毫秒是该设计的正常值），并断言文件通道份额 ≥ 25%。
  `--self-test` 增加两条：静默观众不回帧确认、带反馈观众按收到的 `frame_seq` 回确认。
- 证据（本机，`--synthetic --size-mib 4`）：
  - 默认（静默）：`--rates 1.5,4` 1.5 MiB/s 饱和，文件 4194304/4194304 字节、sha256 一致、
    份额 4.3%（两轮 3.8% / 4.3%），视频 92–105 MB（556–632 帧），`stream-gap 10–12`，
    控制中位 ~6.0 s、最大 7.6–8.1 s，积压 11.4–12.1 MiB；4.0 MiB/s 文件 56.9%、控制最大 241 ms。
  - `--viewer-feedback`：1.5 MiB/s 文件 45.5–80.7%（7 轮），视频降到 1.0–5.0 MB（6–30 帧），
    控制中位 285–497 ms、最大 557–717 ms，积压 0.8–1.1 MiB；4.0 MiB/s 文件 50.2–100%，
    控制最大 187–241 ms。7 轮全部 `ok`、退出码 0；`--self-test` 8 条 ok。
- 结论：直连 WebSocket 路径对**真实页面**（带 `frame_ack` + `viewer` 采样）不需要另设调度器，
  绘制窗口已经把在途压到 1 MiB 上下，文件拿到 47–81% 的链路；剩下的是**不回帧确认的观众**
  （旧客户端，或整段只拉不确认的脚本），此时仍是 4% 份额、6–8 s 排队。是否为这类观众在直连
  路径加保底（例如按 `viewer` 采样 / `stream-gap` 降速，或把内核缓冲里的在途算进窗口）留作
  下一步，先只报告不改产品行为。
- 顺带记录：静默模式的积压估计在 10.6–12.1 MiB 之间浮动，7 轮里有一轮 12.1 MiB 顶到
  `--max-queue-mib 12.0` 上界判红（同一构建、同一参数），这是已有阈值贴边，与本次改动无关。
- 版本 0.12.494。

### 2026-12-18（relay 写窗口给文件通道留 128 KiB 保底份额）

- 2026-12-15 慢接收端记录留下的下一步：`relay_transport` 的写窗口 1 MiB、其中 256 KiB 留给
  control/audio，其余 768 KiB 由视频和文件共用。调度器每轮按 control→audio→video→file
  顺序发送，视频在同轮里把刚释放的空位填满，链路饱和时文件分块只剩零头。
- `relay_write_fits()` 增加 `file_share` 参数（默认 0，其余调用方行为不变）；`relay_transport`
  传 `kFileShareBytes = 128 KiB`，视频上限 768→640 KiB，文件仍可用到 768 KiB，控制/音频的
  256 KiB 不动。视频被窗口挡住后调度器仍会尝试文件，保底份额因此真正落在文件通道上。
- 证据：
  - `molink-core-switchable-test` 新增 `test_relay_scheduler_keeps_file_share_under_video_load`：
    用真实 `channel_scheduler` + `relay_write_fits`，持续灌 64 KiB 视频帧与 256 KiB 文件块、
    每轮按 256 KiB 结算写完成，400 轮后文件份额从不留份额的 0.5%（524288 B）升到 66.7%
    （70254592 B），视频仍有送达；48 项检查 0 失败。
  - 真实 `relay_transport` 压测 `molink-core-relay-channel-pressure-test`（`build-quic`，
    带 OpenSSL）通过：stalled receiver 接受 138 个 64 KiB 文件包（8.6 MiB）后拒绝，
    背压期间控制消息仍可入队，恢复后 138 个按序逐字节到达。
  - `tools/relay_slow_consumer.py` 增加 `--synthetic`（合成画面，不依赖 Xvfb/ffplay）并在
    流量装得下时不再要求必须有丢帧；本机 `--synthetic --rates 1.5,4 --size-mib 4` 退出码 0：
    1.5 MiB/s 饱和时文件 4194304/4194304 字节且 sha256 一致、排队约 12.0 MiB、视频
    stream-gap 9；4 MiB/s 时文件同样完整、control 最大 241 ms。
  - 直接 WebSocket 会话（浏览器连本机 core 的 `/ws/session`）不走 relay_transport 的调度器，
    探针在同一轮测到文件份额仍约 3.8%，只报告不设保底断言；直连路径的保底需后续按观众
    排队时延 / stream-gap 限速视频，列为下一步。
- 版本 0.12.493。

### 2026-12-16（宿主出站丢弃计入流 QoS 压力信号）

- 2026-12-15 慢接收端记录留下的下一步之一：「按 stream-gap / 观众落后反馈降目标码率」。
  宿主的出站丢弃（`take_video_drops()`，也就是触发 `stream-gap` 的那些帧）此前只进
  `video.pipeline` 的 `dropped` 与 `video.drop reason=budget` 日志，没有进入 `stream_qos`；
  而一旦量到队列时延，viewer 上报的 `dropped` 只在没有时延时才作数，链路饱和时 QoS 只能
  靠时延与帧率间接感知。现在 `stream_qos::input` 增加 `host_drops`：窗口内只要宿主自己
  丢过帧就算一个坏窗口（仍是连续两个坏窗口、3 s 驻留），原因写作 `reason=egress`，并排在
  `queue` 之前——丢弃是本地事实，时延是它的症状。`session_controller` 把同一 tick 里
  `take_video_drops()` 的合计喂给 QoS。
- 证据：`molink-core-stream-qos-test` 94 项检查全过（新增
  `test_host_egress_drops_are_pressure_with_queue_measured`：连续两窗降档、单窗突发不降、
  丢弃停止后回升）；`ctest --test-dir backend/build` 135 项 0 失败（6 项 skip，与本次无关）。
  无 Xvfb 环境，用合成源（探针副本在 `start_core` 参数里加 `--no-capture`）以 1.0 MiB/s
  跑慢接收端、3 MiB 文件：退出码 0，文件 3145728/3145728 字节且 sha256 与源一致，
  `stream-gap 23`，积压约 12.0 MiB 没有超过上界；宿主诊断日志出现
  `quality.qos action=down scale=0.675 reason=egress dwell_ms=4001`、后续
  `action=down scale=0.719 reason=egress dwell_ms=3001` 与回升的
  `action=up ... reason=healthy`，每次 `reason=egress` 前 1 s 内都有
  `video.drop reason=budget frames=...` 行。
- 仍未做：给文件通道保底份额（同一条记录里的另一个下一步；2026-12-18 在 relay 写窗口完成，
  直接 WebSocket 路径尚未覆盖，见文末该日条目）。

### 2026-12-15（Phase 1 验收：慢接收端端到端）

- 新增 `tools/relay_slow_consumer.py`：起 core（可选让 ffplay 在采集屏上播 1280×720 `testsrc2`，制造
  真实画面变化），同一个会话先全速读 2 s 取基线，再按固定速率假扮慢接收端——每条消息按 `len/rate`
  扣时间，扣时间里照常发 `ping`，所以每个 `pong` 的往返就是观众真实感受到的排队时延；同时拉一个
  4 MiB 文件。断言只看三件：文件字节与 sha256 全对、积压字节（最坏 pong 时延 × 速率）不超过 relay
  写明的 12 MiB 上界、链路没被打满时控制 ≤500 ms；画面在场时还要求视频真的分了带宽、且宿主是丢帧
  （`stream-gap`）而不是把帧堆起来。
- 本机实测（Xvfb `:3`，ffplay 720p30，8 项断言全过，退出码 0）：
  - 1.5 MiB/s（链路饱和）：51.8 s 收到 77.1 MB，其中视频 72.9 MB（458 帧）、文件 4.2 MB（5.4%）、
    `stream-gap` 59；控制 ping 中位 4814 ms、p95 5327 ms、最大 5462 ms → 积压约 8.2 MiB。
  - 4 MiB/s（流量装得下）：4.0 s 收到 7.8 MB，文件 53.8%、视频 24 帧；控制中位 150 ms、最大 154 ms，
    积压约 0.6 MiB。
  - 两次文件都是 `4194304/4194304` 字节且 sha256 与源一致；宿主常驻 83 MiB，无报错、无掉会话。
- 结论与边界：队列有界（饱和时积压 8 MiB 级，不随速率增长），Phase 1 的「慢接收端下队列隔离」验收关闭。
  饱和链路上的两个代价要写清楚：控制时延 ≈ 积压/速率（12 Mbps 上是 5 s）；调度按 control→video→file
  drain，**视频会把文件挤到 5% 左右**。这两条属于「链路比配置码率慢时怎么办」，不是队列隔离问题，
  列为下一步：按 `stream-gap` / 观众落后反馈降目标码率，或给文件通道保底份额。
- 复跑：`python3 tools/relay_slow_consumer.py --core backend/build/molink-core --motion`；
  `--self-test` 只跑纯函数与 0x12 分包解析，不需要宿主。

### 2026-12-13（装机包里的浏览器 WebTransport：UVCPP_REF 抬到 v1.16.0）

- 前一轮把通告做进了源码，但发布路径仍按 `UVCPP_REF=v1.9.1` 建 libuvcpp，
  装出来的包 `MOLINK_HAVE_WT_SETTINGS=0` —— 自家客户端不受影响，浏览器装完照样
  连不上，而这件事在源码里看不出来。
- 本机按该 tag 实测（Ubuntu 26.10；`build-wt116`，`MOLINK_UVCPP_PREFIX` 指向用
  `v1.16.0` 构建的前缀，header sha256 与该 tag 逐字节一致）：
  - 配置摘要 `MOLINK_HAVE_WEBTRANSPORT=1`、`MOLINK_HAVE_WT_SETTINGS=1`，
    core 与全部测试目标编译通过；
  - `tools/webtransport_probe.py --self-test` → `PASS (5 cases)`；
  - 真机 Chrome 157：`WEBTRANSPORT PROBE: PASS (page ready in 6 ms, 1 host session line)`；
  - `ctest` 137 项 0 失败（3 项跳过：`update_network`、`nvenc`、`nvenc_stream`，
    与本改动无关）。
- `release-desktop` 的 libuvcpp 步骤新增门禁：前缀里的 `uvcpp_h3_connection.h`
  必须带 `set_webtransport_max_sessions`，否则以 `webtransport-settings` 红在
  构建阶段。门禁正反两向在本机验过：`v1.16.0` 前缀命中，`v1.15.1` 前缀不命中
  （`grep` 退出码 2 → 步骤失败）。
- 装机包自身也验过（v0.12.305 发布资产，同一套 CI 配方从 `v1.16.0` 源码建
  libuvcpp）：`molink_0.12.305_amd64.deb` 的 sha256 与 GitHub 记录的摘要一致，
  `dpkg-deb -x` 后 `opt/molink/lib/libuvcpp.so` 导出
  `set_webtransport_max_sessions`，用包里的 `bin/molink-core`（`--version` 报
  0.12.305）与包里的 `web` 目录跑探针 → `WEBTRANSPORT PROBE: PASS (page ready in
  11 ms, 1 host session line)`。也就是说「浏览器在装机包上连得上」这条不再是从源码
  推断。

### 2026-12-13（浏览器 WebTransport 真的建起来了）

- 根因：服务端 HTTP/3 SETTINGS 里没有 WebTransport 标识。Chrome 收到这样的
  SETTINGS 后不再往下走，`new WebTransport()` 在 `ready` 上给
  `ERR_METHOD_NOT_SUPPORTED`，宿主这边连 `on_connect_request` 都不进 ——
  所以"宿主没有任何 webtransport 日志"不是会话层的问题，而是握手前的通告缺一格。
- 修复：libuvcpp 在那份 nghttp3 副本上按上游的版本化机制补了 `NGHTTP3_SETTINGS_V5`
  （一次发六个 codepoint，覆盖 draft-02…17），对外
  `uvcpp_h3_connection::set_webtransport_max_sessions()`；本仓在 `h3_ws_listener`
  里与 `SETTINGS_H3_DATAGRAM` 并列打开，CMake 按头文件探测，老 libuvcpp 照旧能编。
- 证据（本机，同一份 core）：
  - aioquic 读服务端控制流，SETTINGS 载荷 49 字节，六个 WebTransport 标识全部在位
    （`0x2b603742` / `0x3c48d522` / `0xc671706a` / `0x14e9cd29` / `0x2c7cf000` /
    `0x20b8933b` 均为 1），此前只有 5 条且没有一条与 WebTransport 有关；
  - `tools/webtransport_probe.py` PASS：页面 `ready` 8 ms、可开双向流、
    datagram 可用，宿主日志 `session transport=webtransport path=direct
    protocol=webtransport`；
  - libuvcpp `test_http3_webtransport_func` 加了三条断言（客户端从 SETTINGS 读回
    通告、`peer_webtransport()` 为真、服务端不把客户端当 WT 对端），全绿。

### 2026-12-13（画面起步的 15 秒：tiles 被自己的窗口吞掉）

- 现象：`video_probe.py` 在 PR 上 0 帧（宿主呈现 300 帧、会话 1 次），本机复现 1 帧；
  页面侧的 WebSocket 二进制帧一直在到（51→177），只是**没有一帧被应用**。
- 定因：`client.ts` 里「流画面刚画过就别让 tiles 覆盖」的判断用 `lastStreamPaintAt = 0`
  当“从未画过”的哨兵，而 `performance.now()` 正是从页面加载起算、也从 0 开始。于是
  **没有流编码器的主机**（只有 tiles 的会话）在前 15 秒把每个 delta 都丢掉，只有每 60 帧
  一个的关键帧能画出来——本机 7 秒后恢复，2 vCPU 的 CI runner 上整个 10 秒窗口都落在窗口里，
  所以是 0 帧。代码里那两处 `= 0` 的注释写的是“解除抑制”，实际效果正好相反。
- 修复：新增纯函数 `frontend/src/lib/stream-tiles.ts`（`kNeverPainted = -Infinity`、
  `tilesHoldStream()`），两处判断改用它，三处重置改回 `kNeverPainted`；
  `stream-tiles.test.mjs` 覆盖“从未画过流”“刚画过流”“窗口到期”“tile 关键帧豁免”“tiles 偏好不抑制”。
- 本机实测（Xvfb :99，synthetic 采集，10 s 窗口）：修复前 `picture 1 frames (0.1 fps)`；
  修复后 `picture 226 frames (22.6 fps), capture->picture median 32ms p95 86ms max 123ms,
  widest frame gap 150ms` → `VIDEO PROBE: PASS`。
- `video_probe.py` 报告里补了 `picture.ignored`（时间戳不可用的帧），这类帧以前只会计成“没收到”。

### 2026-12-13（WebRTC：没有 H.264 编码器就不再承诺轨道）

- 本机（无 NVENC、AV1/VPX 均关）修复前实测：`welcome.webrtc=True`、
  `stream_codecs=['tiles']`、`codecs_refused=['h264']`，主机仍然发出 828 字节
  `rtc-offer`。浏览器会建 peer、`connected=true`，然后永远没有画面——用户看到黑屏，
  而退回 tiles 本来是好的。
- 现在 `welcome.webrtc` 的语义是「会给出有画面的轨道」，由
  `rtc_track_usable(media_stack, host_h264_stream)`（`video_mode.h`，有单测）决定；
  `start_rtc()` 里同一判定再兜一次。修复后同一台机器：
  `welcome.webrtc=False`、`rtc-offer` 没有、`codecs_refused=['h264']`。
- `tools/smoke_webrtc_offer.py` 改成双向断言：有编码器就必须有 offer（含 video /
  data / H264），没有编码器就必须没有 offer 且 `h264` 出现在 `codecs_refused`。
  本机 `SMOKE PASS`；`ctest` 126 项全绿，`functional_suite.py` 全绿。

### 2026-12-13（Phase 2 最后一行：视频播放验收）

- `tools/video_probe.py`：宿主桌面放一段真实影片（ffmpeg 现场生成 60 s VP9 `testsrc2`，
  kiosk Chrome 全屏循环播放），观众侧是真实页面；判定同时看两端——宿主的
  `requestVideoFrameCallback` 呈现帧数与媒体时钟证明「影片真在放」，页面的
  capture→picture 年龄（p95 / max）与帧间隔证明「画面跟得上、延迟有界」，会话不许重连。
  帧率只记录：慢机器上编码器本来就跟不上，这条和滚动验收保持同一个口径。
- `--paused` 是反向对照：同样的影片加载但不播，宿主呈现 0 帧，判 FAIL 并点名「宿主没在放」，
  避免把「桌面本来就没动」误判成传输故障。
- 接进 Functional 的 `drag` job：先跑自检，再在 `xvfb-run` 下真播 10 s，报告与宿主日志
  在失败时上传。apt 依赖增加 ffmpeg（生成测试影片）。
- 失败时不再只说「0 帧」：探针从核心日志里数 `video.send` 行、把每秒 `video.push … :: 原因`
  归组打印，并在页面侧统计真正到达的 WebSocket 消息与超大包（tile 级）字节数。
  「宿主没发」「发了但页面没收到」「收到了但没画」三种情况从此各有各的证据；
  失败时还会打印核心日志路径与最后几条推送/错误行，工作流的上传路径改到
  `logs/molink-*.log`（原先的 globs 谁也匹配不到，日志其实一直没上传）。

### 2026-10-28

- 已从 GitHub 获取并快进到 `cd26f2a`。
- 新增本重构文档。
- 开始在 `session_transport` 增加逻辑通道边界，保持旧实现兼容。
- 新增 `channel_scheduler`，为四类通道提供独立字节预算、优先级 drain 和视频旧帧淘汰。
- `session_transport` 增加默认能力声明，旧实现继续表示单一可靠路径。
- scheduler drain 的背压隔离已修正：一次 drain 中某通道失败后仅跳过该通道，其余通道按 control、audio、video、file 顺序继续尝试；后续 drain 可重试失败消息。对应测试覆盖“单通道失败其余发送”“全部失败保留消息”和“后续重试成功”。
- 文件队列隔离此前只由 scheduler 单元测试验证；**2026-12-15 已用
  `tools/relay_slow_consumer.py` 在真实慢接收端上端到端验收，见文末该日条目**（Phase 1 验收项已关闭）。
- `switchable_transport` 已按显式通道路由：文件使用仍保持连接的可靠 relay；控制、音频和普通视频使用当前活动线路；关键帧及修复流量保留可靠 relay 路径。旧接口仍按包类型识别，兼容未迁移调用方。
- `switchable` 回归测试验证显式文件/视频/控制路由和旧式包识别；三组通道相关测试均通过。
- 完成 core 全量构建，CTest 13 项中 12 项通过、NVENC 测试因硬件/环境条件跳过。
- 文件下载回调现返回 transport 入队结果；入队失败时文件流回退到未发送 offset。新增 `file_transfer_backpressure` 测试验证重复 pull 会重发同一 offset，入队成功后才推进到下一块。
- Phase 1 于 2026-12-15 验收完成（慢接收端端到端，见文末该日条目）。

### 2026-10-28（接手后第二轮）

- 本轮工作已同步到 `molink` 主工作目录（基线 `60c6412`），全量构建 + CTest 14 项通过
  （`nvenc` 因本机无 GPU 跳过）。
- 修正 `relay_transport` 旧接口的通道映射：原先所有二进制都进 `control` 通道（64 KiB 预算），
  而 `direct_proxy` 的 WebSocket 回退正是用旧接口转发浏览器 256 KiB 上传分块，会被静默丢弃。
  现在按 `protocol::packet_stream_of()` 依包头类型分发，并把关键帧标记传给调度器，
  视频淘汰不会误删关键帧。
- `control` 预算由 64 KiB 提到 256 KiB：剪贴板同步单条上限 192 KiB，原预算会让大段复制静默失败。
- 视频通道允许"单帧超过预算"：无损全屏关键帧可达数十 MiB，拒收等于画面永远出不来；
  此时新来的 P 帧会被丢弃（它们本来也要排在该关键帧之后解码）。
- `relay_transport` 增加在途字节预算（8 MiB）。libuvcpp 的 WebSocket 客户端是**无界入队**且
  永远返回 0，所以调度器 drain 从不阻塞——没有这一层，慢接收端只是把内存搬到客户端的发送队列里。
  现在按写完成回调结算在途字节，超预算时 drain 阻塞该通道，背压才真正传回调度器和文件传输 offset。
  在途字节按压缩前的长度记账，因此对高压缩比流量偏保守（早停而不是晚停）。
- 新增 `relay_channel_pressure_test`：真实 `relay_transport` 连真实 loopback WebSocket 服务端，
  服务端暂停读取后持续压入文件分块。确定性结果：接受 229 条（14.3 MiB）后拒绝，
  恢复接收后 229 条按序、逐字节完整到达，控制消息在文件背压期间仍可入队并送达。
  测试载荷必须不可压缩——uvcpp 默认协商 permessage-deflate，重复字节的 64 KiB 帧会压成几百字节，
  全部塞进内核缓冲，看不出任何背压（第一版测试就栽在这里）。
- Phase 1 完成。下一阶段是 Phase 2（视频 push pipeline）。
- 构建基线升级到 libuvcpp **1.8.9**（`v1.8.9` worktree，Web+WebApp+QUIC+HTTP3，OpenSSL 3.5 静态链接
  进 `libuvcpp.so`，安装到 `~/.local/uvcpp-1.8.9`）。与 1.8.6 一样必须静态链 OpenSSL：
  动态链接时 `libuvcpp.so` 需要 `OPENSSL_3.5.0` 版本的 QUIC 符号，系统 3.0 上直接链接失败。
  升级后全量构建 + 15 项 CTest 通过。
- Phase 2 第一块（主机侧固定发送时钟）：
  - `capture/video_push.h`：纯调度逻辑（节奏、viewer 反馈减半与恢复、上下限），单元测试
    `video_push_test`。
  - hello 新增 `video_push`，welcome 回 `video_push: true`；声明了的会话由 supervisor 的推送线程
    按采集帧率 `post` 到循环里发送，未声明的一律走原拉取路径。
  - 推送 tick 里补上了原先由 `request-frame` 顺带驱动的光标与 `tile_seq`（否则推送会话的光标会冻住、
    丢块的精确修复也会失效）。
  - `send_capture_frame` 发送失败时不再推进会话进度，而是请求关键帧——发送队列进了恢复闭环。
  - 前端：hello 声明 `video_push`，welcome 确认后停止 `request-frame` 轮询。
- 新增 `tools/smoke_video_push.py`：起一个合成画面的 core，用两个真实 WebSocket 会话验证
  “声明推送的会话 3 秒无请求收到约 30 fps”“未声明的会话不主动收帧、拉取仍然可用”。
  本机实测：推送会话 88 帧、拉取会话 0 帧，`SMOKE PASS`。
### 2026-10-28（第三轮）

- 后台标签页回归修复：页面按 `visibilitychange` 发 `video-push` 开关，隐藏时交还给 1 Hz 拉取。
  `tools/smoke_video_push.py` 增加这一段：1.5 s 收到 47 帧 → 关掉后 0 帧 → 再打开 46 帧。
- Phase 3：NVENC 低延迟流编码器，AV1 与 H.264 双编码（见上）。本机没有 GPU，只能做到编译验证；
  运行时行为需要在带 4060 的主机上验证。注意 SVT 分支在本机没有开发头文件，也没有参与编译，
  Windows/发布包里会编译到，改动只在工厂函数。
- 前端新增 `lib/h264-stream.ts`：WebCodecs 解码，按关键帧里的 SPS 现场拼 `avc1.PPCCLL`
  配置串，Annex-B 输入；解码队列落后超过 2 帧就丢 P 帧并请求关键帧。`onFrame` 的位图参数
  放宽为 `ImageBitmap | VideoFrame`，`applyJpegFrameToSession` 更名 `applyStreamFrameToSession`。
  页面只有在 `VideoDecoder.isConfigSupported('avc1.42E01E')` 通过时才在 hello 里声明
  `h264_stream`，所以不支持 WebCodecs 的浏览器行为不变。
- `stream_policy_test` 增加 `choose_stream_codec` 的用例（AV1 优先、H.264 兜底、无共享编码器时留在 tile）。
- Windows（210 / RTX 4060, MSVC x64）实测：后端 17 项 CTest 全过；
  交互会话里 `nvenc_stream_test` 18 项全过（AV1 与 H.264 各一遍）。
  测试暴露出两个 Windows 专有问题，已修：
  1. `file_transfer_backpressure` 链接缺 `ws2_32` + `iphlpapi`（`util.cpp` 的
     `GetAdaptersAddresses`/`inet_ntop`），MSVC 下 LNK2019。
  2. NVENC 回填的 `NV_ENC_LOCK_BITSTREAM.pictureType` 在这台机器上对 P 帧也报 IDR，
     导致每个 delta 都被标成关键帧（接收端会每帧重置解码器）。改为以请求为准。
- SSH 是会话 0，NVENC 一律 `no encode device`；只有交互会话里能用，
  跑法和 `MOLINK_NVENC_LOG=1` 诊断记在 `docs/testing.local.md`。
- 新增 `nvenc_stream_test`：在带 GPU 的机器上对 AV1 / H.264 各跑一遍
  “首帧关键帧 → 三个 delta → 强制关键帧”，校验包非空、关键帧标志正确；无 GPU 时跳过。
  主机记录与构建/测试命令放在 `docs/testing.local.md`（含凭据，已加入 .gitignore）。
- 新增 `av1_stream_fallback_test`（27 项断言）：GPU 正常时不创建 CPU 编码器；GPU 失败时同一帧由
  CPU 重编并强制关键帧；连续 3 次失败后丢弃 GPU；丢弃后不再重试。全量 CTest 16 项通过。
### 2026-10-28（第十轮：文件独立通道）

- WebRTC：`rtc_session` 多开一条可靠有序的 `file` 通道，`send_file_chunk` 优先使用；
  页面按 label 分发到 `handleBinary`。
- WebTransport：页面在控制流之后另开一条双向流，首字节 `0x02` 作为通道标记；主机
  `attach_peer_stream()` 用第一个字节决定这条流是文件还是控制，文件流有独立的
  `stream_transport`（分帧、写路径、背压都分开）。页面上传的 `file_data` 包
  （type 0x12）自动走文件流。
- 测试：`webrtc_loopback` 增加文件通道开关与 700 字节chunk 往返（19 项断言）；
  `wt_loopback` 增加"文件包走独立流到达"；三套构建 19/19、20/20、20/20。

### 2026-10-28（第九轮：WebTransport 断线回退）

- `client.ts`：`fallBackToSocket()` —— WT 关闭/出错时用 `resumeToken` 重开 WebSocket，
  并把 `wtDisabled` 置位，本次页面生命周期内不再尝试 WT；WT 在接管前失败时
  socket 还在，直接沿用不重连。
- 只在 `tsc` / `vite build` 层面验证过：本仓没有前端测试运行器，浏览器实机仍未验。

### 2026-10-28（第八轮：音频实时通道）

- WebRTC：`rtc_session` 多开一条 `audio` 通道（unreliable/unordered，`maxRetransmits=0`），
  `send_audio` / `send_voice` 在通道打开时优先走它，失败再回落到会话 socket。
  页面按 label 区分两条通道，音频包直接进 `handleBinary`。
- WebTransport：datagram 分片头加 1 字节 channel（video/audio），音频走 datagram、
  与视频各自独立重组，不会被文件拖住；`wt_transport` 因此有两套 reassembler。
- 测试：`webrtc_loopback` 增加音频通道开关与字节往返（16 项断言）；
  `wt_framing_test` 增加"音频帧夹在视频分片中间互不干扰"；
  `wt_loopback` 增加音频 datagram 到达断言。
- 三套构建全绿：默认 19/19、WebRTC 20/20、WebTransport 20/20。

### 2026-10-28（第七轮：Phase 5 浏览器端）

- 页面新增 `lib/webtransport.ts`：`WebTransport` 会话、MOLK 流分帧、datagram 分片重组。
- `client.ts`：welcome 后开 WebTransport 会话并发 hello；收到 WebTransport 上的 welcome
  后关掉原 WebSocket 把收发切过去；失败则完全回退到 WebSocket（`isLive`/`sendJson`/
  `sendRawPacket` 都先看 WT）。
- 主机新增短期证书身份（13 天，提前 2 天轮换）与独立 WebTransport 监听端口 28423；
  welcome 增加 `webtransport: {port, sha256}`。实测：core 起来后 welcome 里带
  `{'port': 28423, 'sha256': '96:d8:...'}`。
- 测试：`build/wt` 20/20、默认构建 19/19、`tsc` + `vite build` 通过。

### 2026-10-28（第六轮：Phase 5 WebTransport）

- 主机侧 WebTransport 传输：`transport/wt_transport`（可靠流 + datagram 分片）与
  `transport/wt_framing`（纯分片/重组逻辑，带单元测试）。
- h3 监听器在 `:protocol = webtransport` 时接受会话，并把对端开的第一条双向流接成可靠路径；
  datagram 只走视频通道。
- CMake：探测 libuvcpp 是否带 WT 头文件，有则编入并定义 `MOLINK_HAVE_WEBTRANSPORT=1`；
  默认（1.8.9）构建完全不受影响。
- 测试：`wt_framing`（分片形状、乱序重组、丢片、旧帧被新帧顶掉、畸形输入）与
  `wt_loopback`（真实 QUIC 上的 WebTransport 会话：控制包双向、3 片视频帧重组）。
  在 libuvcpp 1.9 + 服务端 patch 下 20/20 通过。
- 发现并记录 libuvcpp 的 `accept()` 缺陷（patch 存在 `docs/patches/`，没有改上游工作树）。

### 2026-10-28（第五轮：Phase 4 WebRTC）

- 可选依赖 libdatachannel 0.22.6（`MOLINK_ENABLE_WEBRTC=ON`，默认关闭）。
- `webrtc/rtc_session`：主机作为 offerer，一条 H.264 send-only 视频轨 + 一个 `molink`
  数据通道；信令（offer/answer/candidate）通过原有控制通道传递，`MOLINK_STUN_HOST` /
  `MOLINK_TURN_URL` 同时用于主机和页面。
- 视频帧在 `send_frame_with_av1` 里分流：H.264 流且有打开的 WebRTC 轨时走 RTP，
  不再发 MOLK 帧；页面收到的轨道被画进原来的会话画布，渲染/输入/光标路径不变。
- 数据通道：页面在通道打开后优先用它发控制消息；主机 inbound 走同一个 `on_text`。
- `webrtc_loopback_test`：同进程两端的完整握手 —— ICE 连接、数据通道双向文本与二进制、
  H.264 访问单元经 RTP 打包/解包后字节一致。19 项 CTest（WebRTC 构建）全过。
- `tools/smoke_webrtc_offer.py`：真实 core 上验证 welcome 能力位与 offer 内容
  （828 字节 SDP，含 video / application / H264），PASS。
- 未做：PLI→关键帧的回链路（需真浏览器）。

### 2026-10-28（第四轮：Phase 3 收口）

- 统一编码器接口：`capture/video_encoder.h` 定义 `video_codec`、`video_encoder` 基类、
  后端能力表 `video_encoder_backends()` 与等级链 `video_ladder()`；
  `av1_encoder` / `av1_stream_encoder` 改为派生自基类，NVENC 两套实现都标记 `hardware()`。
- capture 不再写死“AV1 否则 H.264”的分支，而是按 `video_ladder()` 依次尝试创建编码器，
  观众能力与主机后端能力在同一个地方汇合。
- `stream_codec` 更名为 `video_codec`（取值 av1_patches / av1_stream / h264_stream），
  避免“只有流才有编码器”的误导。
- 新增 `video_encoder_test`（15 项断言）：等级顺序、后端表自洽、命名、基类默认值。本机 18 项 CTest 全过。
- Windows 复测：同一套改动在 210 上重新构建并通过 CTest。
- Phase 4/5 的阻塞点写进计划正文。

- 边界说明：relay 路径上四条通道仍共用一条 TCP 流，所以隔离是**队列层面**的——
  控制/视频最多排在约 12 MiB（4 MiB 队列 + 8 MiB 在途）文件数据之后，而不是无界增长。
  真正的按通道物理隔离要等 Phase 4/5 的 WebRTC / WebTransport。

## 6. 设计约束

1. 不修改 `MOLK` magic、现有 packet header 或旧客户端可用的 WebSocket 行为。
2. 新通道 API 默认适配旧 transport，分阶段替换线路实现。
3. 文件必须有明确的可靠性和背压边界；视频不能复用文件的无限等待语义。
4. 不把“ICE/UDP”称为浏览器原生 WebRTC。浏览器 WebRTC 接入前，当前浏览器路径仍是 WebSocket 到本机 core 的代理。
5. 每个阶段都必须有纯单元测试或可重复的 loopback/压力测试，不能只依赖人工观感。
