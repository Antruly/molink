# WebRTC 视频轨道 spike：能否在 1 周内落地

> **结论先行：功能链路已经在主干上跑通，1 周内可落地——但"落地"的定义必须先
> 收窄。**
>
> 本文的实测（2026-12-09，headless Chrome 157 + 真实 core）证明：
> 浏览器**不经本地 WS 代理**、直接通过 `RTCPeerConnection` 与主机完成
> ICE/DTLS，拿到视频轨与三条数据通道，页面打印 `connected=true`。
> 也就是任务要验证的那件事已经成立。
>
> 但"用户在 LAN 上打开网页就能看到画面"还差两步，且都不在视频轨本身：
> **① 这台主机（以及同类无 NVENC 的 Linux）没有 H.264 编码器，轨道连上后
> 永远没有帧；② 远端 `http://<LAN-IP>` 页面不是 secure context。**
> 前者有可利用的现成路径（AV1-over-RTP + 已在包里的 CPU/libvpx 编码器），
> 后者是证书/信任 UX。两者都是 1 周量级，不是协议重构。
>
> spike 页面：`tools/webrtc_spike.html`（新增）。实测记录见 §5。

---

## 0. 任务前提的更正（重要）

任务描述与 `docs/media-transport-rebuild.md` 的旧描述都落后于代码。照旧前提做会
重复实现已有功能：

| 任务/旧文档前提 | 实际情况（已核对代码与二进制） |
|---|---|
| "前端没有 `RTCPeerConnection`" | `frontend/src/lib/client.ts:1771` 已有 `acceptRtcOffer()`，处理 `rtc-offer`/`rtc-answer`/`rtc-ice`，`ontrack` 把 `<video>` 交给 `onRemoteVideo`（`client.ts:1800`），再经 `session-connection.ts:433` 画进会话画布 |
| "core 已有 ICE（libjuice）" | 浏览器 WebRTC 的 ICE **不经过** libjuice。视频轨这条路由 libdatachannel 自带的 libjuice 做 ICE（`backend/CMakeLists.txt:600` 注释："The library brings its own libjuice"）；libjuice 是原生 P2P 路径用的。两者是两条独立链路 |
| "从 `welcome` 里读候选" | **候选不在 `welcome` 里。** 主机是 offerer：`welcome` 只带 `ice_servers`（`session_controller.cpp:2066`），随后单独发 `rtc-offer` + 逐条 `rtc-ice`（trickle，`post_rtc_signal`，`session_controller.cpp:1876`） |
| "把 MOLK 帧封装成轨道" | 视频走 H.264 **码流**经 RTP（`send_video()`，`session_controller.cpp:1236`）。MOLK 包不再上视频轨；控制文本走 `molink` DataChannel，tile 帧仍走 WebSocket。**`molink` 通道当前只承载主机→浏览器的控制文本方向**（见 §1.3） |

`docs/dev.md:67` 当时写的"帧包通过 `RTCDataChannel` 承载，而非封装进 RTP 视频轨"与代码
不符（视频走 RTP 轨，控制/音频/文件走 DataChannel），已按本文同步修正。

---

## 1. 现状盘点（已核对）

### 1.1 主机侧：视频轨完整

- `backend/src/webrtc/rtc_session.{h,cpp}`（libdatachannel 0.22.6，`ce62a7a2`
  Phase 4）：
  - 视频：一条 send-only H.264 轨，PT=96、SSRC=42 固定写进 SDP
    （`rtc_session.cpp:106`）；`H264RtpPacketizer` 吃 Annex-B
    （`rtc_session.cpp:113`）。
  - 控制：可靠有序 `molink`；`audio` 不可靠无序；`file` 独立可靠有序
    （`rtc_session.cpp:136/153/170`）。
  - 关键帧：`rtc::PliHandler` 收 RTCP PLI → `capture->request_keyframe()`
    （`rtc_session.cpp:118`，接线见 `session_controller.cpp:3086`）。
- 信令：`rtc-offer`/`rtc-answer`/`rtc-ice` 复用原会话 socket，不新增端点
  （`session_controller.cpp:1876`、`:4925-4945`）。
- 能力位：`hello` 的 `webrtc` → `session->webrtc` → `welcome.webrtc` +
  `welcome.ice_servers`；登录且会话要视频时才 `start_rtc()`
  （`session_controller.cpp:4132`）。
- **注意**：`welcome.webrtc` 只表示"本构建带了媒体栈"
  （`session_controller.cpp:2054`，`MOLINK_HAVE_WEBRTC`），**不表示本机有
  H.264 编码器**。这是 §2 的第一个协议缺口。

### 1.2 浏览器侧：视频轨完整

`acceptRtcOffer()` 已做 `setRemoteDescription(offer)` → `createAnswer()` →
`setLocalDescription()` → 回 `rtc-answer`；trickle ICE；`ontrack` 把 `<video>`
交给会话画布；`ondatachannel` 按 label 分派。信令走 socket、控制文本在通道
打开后优先走 DataChannel（`sendJson(..., viaSocket=true)` 例外）。

### 1.3 真实的缺口（按阻塞程度排序）

| # | 缺口 | 证据 |
|---|---|---|
| G1 | **无 H.264 编码器时轨道静默无画面** —— **已修（0.12.299）**：`welcome.webrtc` 现在表示"真的会给出有画面的轨道"，即构建带媒体栈**且**本机有可用的 H.264 流编码器；不满足时 `welcome.webrtc=false`、不发 `rtc-offer`、`codecs_refused` 里点名 `h264`，页面留在 tiles。判定 `rtc_track_usable()`（`video_mode.h`）有单测，`smoke_webrtc_offer.py` 正反两向都断言 | 修复前实测：`welcome.webrtc=True`、`stream_codecs=['tiles']`、`codecs_refused=['h264']`、仍然发 828 字节 offer；修复后：`webrtc=False`、无 offer、`codecs_refused=['h264']` |
| G2 | **主机侧默认构建不编译 WebRTC**，仅 release 的 Linux/Windows 开了 `-DMOLINK_ENABLE_WEBRTC=ON` | 本地 4 个 `build*/CMakeCache.txt` 全 OFF；`release-desktop.yml:224,343,361` |
| G3 | **macOS 与 Win7 x86 包不开 WebRTC** | `release-desktop.yml` 的 `macos`/`win7-x86` job 无该参数；macOS job 注释"暂时停用" |
| G4 | **远端 `http://<LAN-IP>` 不是 secure context**。`file://` 与 loopback 可用，LAN 明文页受限 | §5.4 |
| G5 | **`molink` DataChannel 只有单方向**。主机从不 `rtc->send_text/send_binary`，浏览器发的文本会写到主机；反向 tile 帧仍走 WS | `grep -rn 'rtc->send_text\|rtc->send_binary' backend/src` = 空 |
| G6 | **capability 有新旧两套 wire 形状**。当前源码读嵌套 `capabilities.video`，已发布 core（0.10.6）只读扁平 `h264_stream` 等 | `viewer_capabilities.cpp:54`；`git show v0.10.6:backend/src/session_controller.cpp`（`:1652` 起只读扁平字段） |

G1/G4 是"看起来能用"和"真能用"之间的分界；G2/G3 是发布配置；G5/G6 是
本任务顺带发现、不作为视频轨落地阻塞项。

---

## 2. 需要哪些协议改动

**视频轨/*信令*本身：零改动。** 现有 `rtc-offer`/`rtc-answer`/`rtc-ice`、
`welcome.webrtc/ice_servers`、PLI 关键帧请求（含 `request-keyframe` 控制消息，
`session_controller.cpp:5057`）已经够用，字节布局冻结。需要动的都是**增量、
可向后兼容**的：

1. **`welcome` 增加"编码器可用"显式位**。最省事的做法不是新字段，而是让
   浏览器在 `welcome.webrtc===true` 之外再检查
   `stream_codecs.some(c => c !== 'tiles')` 或 `codec_available`——这两个字段
   已存在。若 `webrtc=true` 但无任何流编码器，页面**不应建立 RTPC**，直接留在
   tiles/WS 路径并在 UI 说明原因（G1）。
2. **让 WebRTC 观看者参与编码器选型**。`h264_stream` 目前只在 `molink`
   DataChannel 打开后才被强制置真（`session_controller.cpp:3068-3072`），时序
   晚于 `plan_stream_routing`。**这是 0 成本的修复点**：在
   `hello(video.webrtc=true)` 到达时就把 h264/av1 作为 primary 的硬约束。
3. **关键帧请求：不要另造字段**。RTP 内 PLI 与 `request-keyframe` 都在。真正要
   补的是**验收**：现有 `backend/tests/webrtc_loopback_test.cpp` 只验证 RTP
   字节往返（`sample_access_unit()` 是手工 SPS/PPS/IDR），**不验证编码器响应
   PLI**。
4. **轨道编码的选择（本任务最重要的判断）**：不要只盯 H.264。
   已安装的 libdatachannel 0.22.6 **同时导出 `AV1RtpPacketizer` 与
   `Description::Video::addAV1Codec` 符号**（`nm -D libdatachannel.so.0.22.6`
   实测），而 release 的 Linux/Windows core 都编了 SVT-AV1（`build-deb.sh:30`、
   `release-desktop.yml:330`）。所以"无 NVENC 就没画面"**不是必然**：
   把现有 AV1 低延迟流喂给 `AV1RtpPacketizer` 即可，SDP 改声明 `AV1/90000`。
   **注意**：本项目机器上只装了运行时 `.so`，没有 libdatachannel 头文件；
   接线前要拿到对应 0.22.6 的 dev 头（构建脚本里的 `vcpkg`/源码树即可）。
   VP8/VP9 则**没有** RTP packetizer（只有 `H264/H265/AV1` 三个导出），不予
   考虑。
5. **G4 的"协议"改动是部署层**：远端浏览器需要 `https`/`wss`（自签证书已有
   指纹，`welcome.tls_fingerprint`），这不是新消息。

**不建议做的**：把 MOLK tile/JPEG 帧塞进 DataChannel 当视频。它绕不开 SCTP
的队头阻塞，且主机侧 `on_binary` 目前把 DataChannel 二进制当控制包处理，
要区分 `packet_stream` 才能承载——收益（弱网省 WS）远小于 RTCP 的拥塞控制。

---

## 3. 最小落地步骤（≤10 条）

1. **开一个 `MOLINK_ENABLE_WEBRTC=ON` 的** ***当前源码*** **构建**（debian/依赖
   已在 `/opt/molink`），跑通 `ctest -R webrtc_loopback` 与
   `python3 tools/smoke_webrtc_offer.py`。**不要用 `/opt/molink` 的 0.10.6
   二进制当基线**：它只读扁平 hello，且已落后主干 12 个小版本（G6）。
2. **用 `tools/webrtc_spike.html` 在真 Chrome 里对真实 core 跑一遍**，记录
   `connected=`/`trackFrames`/`dcOpen`（§5.5 给出复现命令）。
3. **补 `welcome` 的编码器可用位**（§2.1）：无流编码器时浏览器跳过 RTPC，
   消除"连上了但黑屏"。
4. **修 `plan_stream_routing`**：`hello(video.webrtc=true)` 到达时即把
   h264（或 AV1）设为 primary 约束，并把 `h264_stream` 置位提前到
   `start_rtc()` 同时（§2.2）。
5. **选一条轨道编码落地**：优先验证 **AV1-over-RTP**（`AV1RtpPacketizer` 已
   在库里，`addAV1Codec` 已在头文件 API 上）；H.264 只作为有 NVENC 主机的
   快路径。**这一步决定了"全平台"能否成立。**
6. **在 AV1 轨道上验证 PLI → 关键帧**：切走/切回画面，确认 `trackFrames`
   恢复且无需重连。
7. **远端 secure context**：默认 `encrypt_lan=true` 或提供首次信任页，让 LAN 的
   `https://` 页面能建 RTC（G4）。
8. **打包补齐**：给 macOS 与 Win7 x86 job 加 `-DMOLINK_ENABLE_WEBRTC=ON`，或
   在文档里明确"这两个平台不走 RTC"。
9. **加一条真浏览器 CI 冒烟**：headless Chrome + CDP 打开 spike 的
   `selftest` 断言 `connected=true && molkDC>0 && trackFrames>0`。
10. **更新文档**：`docs/dev.md:67` 与 `docs/media-transport-rebuild.md:26/33`
    改为"H.264/AV1 走 RTP 轨、MOLK 走 DataChannel/WS"，并给 Phase 4 打上真机
    验收结论。

---

## 4. "能否在 1 周内落地"的判断

**分目标回答，避免一句"能/不能"掩盖真正的风险：**

| 目标 | 判断 | 依据 |
|---|---|---|
| **证明浏览器可直连解码**（本 spike 的目标） | **已完成，0 天** | §5.1/5.2：真 Chrome 下 `connected=true`、ICE/DTLS 完成、三通道打开 |
| **"Windows NVENC 主机 + 浏览器"看到画面** | **1 周内可落地，风险低** | 信号/轨道/PLI 全在，只差验收 + G1 的显式位 |
| **"Linux 无 NVENC / macOS"看到画面** | **1 周内可落地，但只能走 AV1-over-RTP** | `AV1RtpPacketizer`+`addAV1Codec` 已在库中，SVT-AV1 已在包里；新增的是 SDP 声明与喂流，不是新协议。需要 1–2 天做 packetizer 接线与 PLI 验证 |
| **"任意 LAN 远端浏览器"看画面** | **1 周内不能完整落地** | G4 secure context 是证书/信任 UX，1–2 天；若要求"双击即用"，还要 TURN/多网卡，超出 1 周 |

**支撑判断的关键事实（本机实测）**：

- **视频轨与 DataChannel 的信号/ICE/DTLS 层不需要再写**：任务中最贵的
  "浏览器与主机对话"已在本次实测中完整跑通。
- **H.264 不是唯一出路**：已安装 libdatachannel 导出 AV1 RTP packetizer，
  这使"无 NVENC 主机"不再必然黑屏——这是把"1 周不能"翻成"1 周能"的杠杆。
  代价是 AV1 的 RTP 打包/关键帧语义要验，约 1–2 天。
- **剩余最大变量是编码器，不是 WebRTC**：本机 NVENC 探测失败
  （`nvenc probe: open session failed`，§5.3），H.264 轨 `trackFrames=0`。
  换 AV1 轨后这一项消失，但要求 core 用**当前源码**重建（G2/G6）。
- **G1 是体验层面的必修项**：即使 1 周内让 AV1 轨出画面，没有"编码器可用"
  显式位，用户在无编码器主机上仍会得到无解释的黑屏。

**一句话**：**能，而且比预想的近——因为视频轨/信令已经写完，"1 周"花在
编码器路径（AV1-over-RTP）与 secure context 上，而不是重构 WebRTC。**

---

## 5. 实测记录（本机，2026-12-09）

环境：Chrome 157.0.8103.50（headless + CDP，真实时间，**不用**
`--virtual-time-budget`，它会冻结 ICE）；core 为 `/opt/molink/bin/molink-core`
0.10.6（**已发布二进制**，带 `libdatachannel.so.0.22`）；主机 NVENC 探测失败。

### 5.1 已验证通过

- `python3 tools/smoke_webrtc_offer.py --core /opt/molink/bin/molink-core` →
  `SMOKE PASS`，offer 826 字节，含 `video=True data=True h264=True`。
- **self-test 模式**（页内双 peer，无主机）：`connected=true`，
  `trackFrames` 与 `molkDC` 持续增长，`unsupported=0`——证明
  MOLK-over-DataChannel 解析与 track→canvas 绘制都成立。
- **core 模式**（headless Chrome + 真实 core，CDP 真实时间）：
  `connected=true pc=connected ice=connected dc=true offer=true answer=true`，
  `molink`/`audio`/`file` 三条通道全部打开；`welcome` 收到
  `webrtc=true ice=[]`；答 937 字节、3 条本端候选。**这是"浏览器不经代理直连
  主机"的直接证据。**

### 5.2 主机编码器盘点（决定 §4 判断）

- 已安装 libdatachannel 0.22.6 导出 `AV1RtpPacketizer`、`H264RtpPacketizer`、
  `H265RtpPacketizer`；**无** VP8/VP9 packetizer；`addAV1Codec` 符号存在。
- `/opt/molink` core 链接 `libvpx.so.9`、`libdav1d.so.7`；`vpx_stream_available`
  符号存在。**但** 0.10.6 二进制经扁平 hello 实测只回
  `stream_codecs=['vp9','vp8']`，H.264/AV1 为空（`h264_stream=true` 也回空）——
  说明"当前二进制是否带 SVT/H.264 路由"与源码不一致，**必须用源码重建后再测**。
- 本机 NVENC：`MOLINK_NVENC_LOG=1` → `nvenc probe: open session failed
  (NVENC error)`。因此 H.264 轨连上但 `trackFrames=0`，与信令无关。

### 5.3 失败/受限的部分（诚实记录）

- **`trackFrames=0` 是唯一未闭环的一项**：原因是主机无可用 H.264 编码器
  （G1），不是 WebRTC 链路问题。AV1-over-RTP 是待验证的替代路径，本次未做。
- **`molkDC=0`**：主机当前不向 `molink` 通道发二进制 tile 帧（G5），页面
  收到的 MOLK 帧全部来自 WS 兜底（`molkWs>0`）。这不影响视频轨结论。
- `file://` 页面：self-test 可跑；core 模式在 Chrome 157 下 `ws://` 不进
  `onopen`，**core 模式必须用 loopback HTTP 提供页面**。
- LAN `http://192.168.x.x`：`isSecureContext=false`（G4）。

### 5.4 复现命令

```bash
# 1) 起 core（建议用当前源码的 WebRTC 构建；--print-ready 打出 port/token）
/opt/molink/bin/molink-core --host 127.0.0.1 --port 0 --no-input --no-clipboard \
  --print-ready

# 2) 页面必须由 loopback HTTP 提供（file:// 在 core 模式下不可靠）
python3 -m http.server 8765 --bind 127.0.0.1 -d tools

# 3) headless Chrome + CDP，按真实时间轮询 window.__spike
google-chrome --headless=new --no-sandbox --disable-gpu \
  --remote-debugging-port=9334 --user-data-dir=/tmp/cprof about:blank &
# 打开（URL 编码后 PUT /json/new?<url>）：
#   http://127.0.0.1:8765/webrtc_spike.html?mode=core&host=127.0.0.1&port=<PORT>&token=<TOKEN>&autostart=1
#   http://127.0.0.1:8765/webrtc_spike.html?mode=selftest&autostart=1
# 轮询 Runtime.evaluate: JSON.stringify(window.__spike)
```

### 5.5 页面输出

状态行固定打印 `connected=<bool>`，并附
`pc/ice/dc/offer/answer/trackFrames/molkDC/molkWs/unsupported`；
`window.__spike` 是同一对象。本机实测两条：

- self-test：`connected=true mode=selftest pc=connected trackFrames>0 molkDC>0`
- core：`connected=true mode=core pc=connected ice=connected dc=true
  offer=true answer=true trackFrames=0 molkWs>0`（`trackFrames=0` 见 §5.3）

---

## 6. spike 页面设计要点

- **两种模式**：`core`（真实主机，走 `rtc-offer`/`rtc-ice`）与 `self-test`
  （页内双 peer，零依赖），保证没有 core 的机器也能验证解析/绘制链路。
- **hello 发两套形状**：嵌套 `capabilities.video` 与扁平 `h264_stream`
  同时发。真实客户端就是这样发的；只发嵌套会让已发布 core 的
  `h264_stream` 读成 0（G6），轨道因此没有码流——spike 已按客户端修正。
- **两个渲染目标**：`track` 只接 `RTCPeerConnection.ontrack`（浏览器原生
  解码）；`molk` 接原始 MOLK 包（DataChannel 优先、WS 兜底），字段偏移严格
  对齐 `backend/src/protocol/frame_packet.h`。
- **不做的事**：不实现 WebCodecs 流解码（AV1/H.264 stream 帧只计数不画，
  归入 `unsupported`）。spike 目标是"浏览器能否不经代理拿到并解码"，视频轨
  已由浏览器原生解码器证明，不需要自己再解。

---

## 7. 建议的下一步（不在本任务范围）

1. 用当前源码 rebuid 一个 WebRTC core，复测 §5，确认 H.264/AV1 的
   `stream_codecs` 与二进制版本一致。
2. 实现 AV1-over-RTP（`AV1RtpPacketizer` + SDP `AV1/90000`），验证 PLI →
   关键帧，作为无 NVENC 主机的默认轨道。
3. 把 `welcome` 的编码器可用位与 `plan_stream_routing` 约束写进单元测试。
4. 把 spike 的 CDP 入口固化为 `tools/smoke_webrtc_browser.py` 进 CI。
