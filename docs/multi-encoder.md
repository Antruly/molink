# 多编码器（每客户端按首选编码订阅）

## 目标

一个 capture 抓一次屏，同时维护多路编码器（VP9、H.264 常驻，AV1 仅显式开启），
每个 viewer 在 hello 里报自己的首选编码，服务端按该编码把对应的码流发给它。
新连接不再改变已在观看的码流，因此没有换轨、没有全局关键帧风暴、没有黑屏。

## 现状与瓶颈

- `captured_frame` 只有一份 `payload` 和一个 `codec` 字段（`capture.h:91`），
  采集后端每帧只调用一次 `encode_capture_frame`，产出一路编码。
- 会话层把这一份 payload 广播给所有 viewer，所以编码选择必须是所有 viewer
  的交集；交集一变就 `stream switch` / `rollback`，要重建编码器并等关键帧。
- tiles 路径与编码无关，可以继续共用一份。

## 设计

1. **帧结构**：`captured_frame` 增加
   `std::map<uint8_t, stream_payload> streams;`，`stream_payload` 含
   `codec`、`keyframe`、`epoch`、`bytes`。tiles 仍放 `payload`。
   旧字段保留一个 `codec` 作为「主编码」以兼容旧客户端。
2. **编码器池**：`capture_base` 用 `std::map<uint8_t, encoder_slot> encoders_`
   持有每路编码器；`encoder_slot` 含 encoder、budget、epoch、keyframe 标志。
   编码器**只建一次、常驻**，预算变化走 `set_bitrate`，不重建。
3. **每帧编码**：抓到的 BGRA 帧依次喂给所有「有订阅者」的编码器
   （默认 VP9 + H.264），每路产出独立码流。没有订阅者的编码器暂停编码但保留实例。
   上限：同时活跃编码不超过 2 路（AV1 被显式开启时替换 H.264），
   避免 NVENC session 超限。
4. **订阅**：`hello` 增加 `codec_pref: ["vp9","h264","av1"]`（按优先级）。
   服务端为每个 viewer 选定一路（第一个服务端可用的），在 `welcome`/`stream`
   参数里回 `codec` 与 `epoch`。会话发送时从 `frame->streams[codec]` 取字节。
5. **关键帧**：每路编码器独立 `epoch` 与 `keyframe_pending`。新 viewer 加入只让
   **它那一路**发一次关键帧，不影响其他路。
6. **QoS**：预算按每路编码的订阅者单独估（取订阅者报告带宽的最小值），
   互不干扰。
7. **降级**：某路编码器初始化失败（如 NVENC session 满），该路订阅者回落到
   下一路支持的编码；都不行则只发 tiles，并在 UI 明确提示，不静默卡住。

## 分阶段落地

1. `captured_frame` + 编码器池 + 单路行为不变（可回归对比）。
2. 同一帧编码两路（VP9/H.264），会话按 viewer 的 `codec_pref` 取流。
3. 每路独立 epoch/keyframe/QoS；tiles 共用。
4. 客户端：连接时上报首选列表，解码器按服务端回的 codec 初始化；
   会话内不再换编码（换编码只在重连时发生）。
5. 测试：帧路由单测；两客户端（VP9 + H.264）同时在线不互相换轨；
   断开一个不影响另一个的码流。

## 当前进度（2026-12-04）

- 阶段 1–3 已落地：`captured_frame.variants`（Wayland 采集第二路编码器常驻）、
  会话按自身可解的变体取流、两路各自的关键帧标记。
- supervisor 已从「交集」改为「并集 + 覆盖」：`backend/src/capture/stream_routing.h`
  的 `plan_stream_routing()` 选 **primary**（任一 viewer 可解的最高档）与
  **secondary**（补上 primary 覆盖不到的 viewer）；只有这两路覆盖所有在看
  viewer 时才开流，三组互不重叠的解码能力（两路编码器盖不住）保持 tiles。
  显式 `stream_codec` 仍是严格 pin：主机能编、每个 viewer 都能解才用，绝不替换。
- 帧路由修正为 **primary 优先**：此前先遍历 `variants`，能解 primary 的 viewer
  反而被降到 secondary（AV1/VP9 主编码白编一路）。现在能解 primary 就给 primary。
- 单测 `backend/tests/stream_routing_test.cpp`（27 检查）覆盖单/双/三 viewer、
  AV1 自动档关闭、pin 严格失败、空输入；`ctest` 84 项全通过（4 项环境性跳过）。
- 编码器侧的两路并发已有可重复测试：`backend/tests/stream_pair_test.cpp`
  （ctest 名 `stream_pair`）同时建 VP9 与 VP8 libvpx 编码器，把同一批 BGRA 帧
  依次喂给两路，再用 libvpx 解码器把两路码流各自解回来，检查尺寸、动块位置、
  关键帧互不影响、单侧改预算后另一路仍可解码。`--bench` 在同一进程里量成本。
- 本机 1080p 实测（i7-14700K，每路 4 线程，QP 32，4000 kbps，合成桌面带面板和
  文字条纹）：vp9 编码中位 6.0 ms/帧（p95 8.4），vp8 10.0 ms（p95 11.5），
  两路「编码+解码」合计中位 17.7 ms（p95 23.4）→ 15/30 fps 帧预算都放得下。
  采集线程是串行喂两路的，所以这个合计就是两路共用采集线程时每帧的墙钟。
- 联调证据（合成源，无真实编码）：两个 viewer（只报 VP9 / 只报 VP8）同时在线时
  新内核 `stream choice=3 primary=3 secondary=4 usable=1`，旧发布内核同一组
  viewer 为 `stream choice=0`；三个 viewer 中一个不报任何解码器时回到 `usable=0`。
- 会话发送侧现在有每 viewer 的码流账目：`session_info.stream_codec /
  stream_frames / stream_bytes`，发送成功后按该 viewer 实际取到的那一路累加
  （含包头的线上字节，和 tile 计数同一口径；RTC 的 H.264 轨道按 RTP 载荷计）。
  `/api/sessions` 与 `/api/stats` 的会话行都带这三个字段，`stream_codec` 为
  wire 名（`av1/h264/vp9/vp8/none`）。两个 viewer 落在不同档位时，一眼能看出
  谁走了 primary、谁走了 secondary，以及各自真正收到多少字节——不再只能从
  全局 `video.send` 推断。
- 每 viewer 选流抽成了 `stream_routing.h` 的
  `payload_stream_choice / decodes_payload / choose_payload_index`，发送路径和
  `stream_routing` 单测走同一份代码（49 检查）：primary 优先、变体按顺序回落、
  两 viewer 同帧各取自己那一路、去掉一个不影响另一个的选择、无解码器返回 none。
- 「primary viewer 断开、只剩 secondary」不再重建编码器：宿主把已经在跑的
  secondary 编码器提升为 primary（`stream_routing.h` 的 `plan_stream_switch`，
  capture 用同一规则决定 promote/rebuild）。此前这种情况下 capture 会为新
  primary 新建一个同编码器的实例——CPU VP9/VP8 上建实例要几百毫秒到一秒，
  期间画面停住，随后又来一个关键帧；现在 bitstream 和参考链原样继续，epoch
  不动（模式没变），留下来的 viewer 一帧都不掉。`stream_pair` 增加了这一段：
  编码器跑几帧后丢掉 primary 那一路，剩下的 vp8 链在同一个解码器上继续解，
  且不要求任何关键帧（`promotion asks for no keyframe`）。
- **两台观看出画已由探针验证（0.12.467）**：`tools/multi_viewer_probe.py` 在真实 X11
  宿主（CI 里是 `xvfb-run`，本机 `DISPLAY=:99` 的 Xvfb）上同时接入两个会话客户端：
  A 在 hello 里只声明 VP9、B 只声明 VP8，解码能力互不重叠。实测两项同时成立：
  - `welcome.stream_codecs` 分别是 `['vp9','tiles']` 与 `['vp8','tiles']`；A 只收到
    `vp9_stream`（90 帧）、B 只收到 `vp8_stream`（90 帧），各自首帧为关键帧（此前各有
    2 帧 `deflate_bgra` 引导瓦片）；`/api/stats` 同时列出 `vp9`（90 帧 / 10326 B）与
    `vp8`（90 帧 / 10722 B）两行，每个 viewer 的 `stream_frames`/`stream_bytes` 独立计数；
  - A 断开后宿主把已经在跑的 VP8 secondary 提升为 primary（日志
    `video.encoder codec=vp8-stream ... :: promoted`，`video.encoder` 里没有
    `action=rebuild` 或 `:: switched`），B 在 17–18 ms 内（CI 共享 runner 上 181 ms）继续收到 VP8，
    断开后的 92 帧全部
    非关键帧（参考链未中断），`/api/stats` 只剩一行 `vp8` 且 `stream_frames` 从 90 增到 182。
  探针进每个 PR 的 `linux` 作业。它需要 X11 采集源（合成源 `--no-capture` 不构造第二路
  编码），所以 CI 用 `xvfb-run` 起虚拟显示。
- **页面观看端已由探针验证（0.12.468）**：`tools/page_viewer_probe.py` 打开核心公布的
  `?client=<token>` 页面（127.0.0.1，安全上下文），用连接表单连上同一宿主，再接入一个只报 VP8
  的协议观看端。实测：`/api/stats` 两行同时在线——页面 `vp9`（83 帧 / 12813 B）、第二个观看端
  `vp8`（74 帧 / 9117 B）；页面自己的 `window.__molinkFrameAges` 采样从 13 增到 86，最后一帧
  capture→画面 14–18 ms，`molink.diag.v1` 有 `video.codec result=ok codec=vp9` 且没有
  `stream.decode` / `frame.decode` 错误；宿主日志同时有
  `video.encoder codec=vp9-stream ... :: built` 与 `codec=vp8-stream ... :: built secondary`。
  探针进 `drag` 作业（该作业已有真实页面 + Xvfb + pnpm 构建，本次为它打开 VPX 构建开关）。
- 顺手确认的边界：明文 http 的局域网地址不是安全上下文，页面里 `VideoDecoder` 不可用，
  hello 里的 `vp9=0 vp8=0`，宿主只能发瓦片（实测 `stream_codec=none`）。WebCodecs 流需要
  127.0.0.1/localhost 或 https；这也解释了局域网 http 页面为什么会回落到平铺。
- **Android 观看端已由探针验证（0.12.469）**：`tools/android_viewer_probe.py` 把调试 APK
  装到模拟器，用 `adb reverse` 让 WebView 通过 `127.0.0.1` 打开宿主页面（安全上下文，
  WebCodecs 可用；明文 http 的局域网地址只能走瓦片），点连接后读 WebView 自己的
  `window.__molinkFrameAges` 与 `molink.diag.v1`，同时接入一个只报另一编码档的协议观看端。
  本机实测（0.12.469 APK，Xvfb 1280×800，Android 14 / WebView 113）：探针在 Xvfb 上画一红一
  白两个矩形，宿主给 Android 页面选 `vp9`，帧龄采样 8 → 34、最后一帧 512 → 49 ms，
  diag 26 条里有 `video.codec result=ok codec=vp9` 且无 `stream.decode`/`frame.decode`
  错误，`/api/stats` 同时列出 `vp9`（28 帧 / 11921 B）与 `vp8`（24 帧 / 12375 B）两行，
  日志有 `codec=vp9-stream ... :: built` 与 `codec=vp8-stream ... :: built secondary`，
  模拟器截图 1080×2340（54739 B）里能直接看到红、白两个色块，不是黑屏。
  探针进 `Functional` 的 `android` 作业（main / `android-functional` 标签触发），该作业
  为此补装 `xvfb libvpx-dev` 与 X11 头文件、核心带 `MOLINK_ENABLE_VPX=ON` 构建。
  0.13.6 起探针也接受探针晚到后的主编码器互换：WebView 的 VP9 探针在连上之后才成功
  并重发 hello 时，宿主把主编码器重建为 VP9，`/api/stats` 两行同为 `vp9`；判定在
  `final_rung_verdict()`，探针另带 `--self-test`（11 项），android 作业在真机探针前先跑它。
- WebRTC 备注：构建开启 WebRTC 时，H.264 走 RTP 的捷径只在会话实际选到
  H.264 流时生效；本仓库默认关闭 WebRTC，未在开启构建上回归。

## 风险

- 同时两路软件 VP9 + H.264 会多占 CPU；本机 1080p 需实测，必要时 H.264 走硬件。
  AV1 一路的实测成本见 `docs/av1-plan.md`「CPU 计时」：本机 1080p 整屏 ~11 ms/帧
  （QP32、preset 11），补丁 ~9 ms；按这个量级，两路软件编码在 20 fps 的档位下
  大致还要各留一份同等开销。
- NVENC 并发 session 有限，AV1 与 H.264 可能互斥；按需启动、失败回落。
- 协议变更要兼容旧客户端：无 `codec_pref` 时沿用旧的交集逻辑。
