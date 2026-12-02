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

## 风险

- 同时两路软件 VP9 + H.264 会多占 CPU；本机 1080p 需实测，必要时 H.264 走硬件。
- NVENC 并发 session 有限，AV1 与 H.264 可能互斥；按需启动、失败回落。
- 协议变更要兼容旧客户端：无 `codec_pref` 时沿用旧的交集逻辑。
