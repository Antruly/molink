# 观看端等待、断连与清理状态说明

本文记录观看端（`frontend/src/lib/client.ts` + `viewer-state.ts`）的集中状态机、
断连判定阈值、慢帧水印和结束远程时的资源清理清单。

## 状态机

观看端状态集中在 `ViewerStateTracker`（`frontend/src/lib/viewer-state.ts`）：

```
idle
  └─ connect() ──> connecting
                     ├─ welcome ──> connected { activity: waiting | playing }
                     │                ├─ 收到新画面帧（空帧不算） ──> playing
                     │                ├─ 空帧 / 等待关键帧 / reorder gap /
                     │                │  stream-gap / stream-epoch / 1.5 s 无新帧
                     │                │                       ──> waiting（保持最后一帧）
                     │                └─ 心跳失联 ≥ 10 s 或传输 close ──> disconnected(reason)
                     └─ 连接超时（12 s 无 welcome） / 被拒 ──> disconnected(reason=connect_timeout)
```

- **connected.waiting**：任何「暂时没有新画面」的情况——空 tiles 帧（主机无变化/暂停采集）、
  stream 等待新关键帧、reorder gap、`stream-gap`、`stream-epoch` 重建、主机切分辨率/编码器、
  `request-keyframe` 等待中、1.5 s 没有新画面——都只进入 waiting：
  - 保留最后一帧画面（canvas / back buffer 不清空、不黑屏）；
  - 不弹错误/警告、不 `rejectStream` 空帧、不重置会话、不进入重连循环；
  - 底层通道照常：心跳 ping/pong、`viewer` 统计、`stream-codec` / `request-keyframe`、
    剪贴板/文件/终端等控制消息仍按 `isLive()` 收发；
  - 无新帧时不调用解码、不重绘（`TileCanvas` 仅在 session-repaint 事件或尺寸变化时 blit），
    渲染循环空闲等待；仅保留心跳（3 s）与状态定时器（1.5 s / 5 s 各一次），不会空转。
- **disconnected(reason)**：只有真正的传输/心跳问题才进入：
  - `connect_timeout`：连接建立阶段 12 s 未收到 welcome（`kHandshakeDeadlineMs`）；
  - `closed`：已 welcome 的传输被关闭或出错（WS/QUIC close/error）；
  - `heartbeat`：连接建立后连续 10 s 完全没有任何入站消息（`kHeartbeatTimeoutMs`，
    任意控制消息、帧、pong、音频都会刷新）。
  - 不再存在「无画面超时 → 断开/重连」：旧的 15 次 request-frame 未响应重连、
    P2P 无帧回退重连、首次画面 12 s watchdog 均已删除。
- **idle**：`stopSession()` / 用户结束远程后的主页状态。

协议层 `onPhase` 仍保留 `connecting / live / error / disconnected` 供既有 store 使用；
新增 `onViewerState` 把 `connected.waiting|playing`、水印状态和 `disconnectReason` 传给 UI。
断连覆盖层按原因显示：`连接超时 / 传输关闭 / 心跳超时`，并保留最后一次详情文本。

## 阈值（集中定义在 `viewer-state.ts`）

| 常量 | 值 | 含义 |
| --- | --- | --- |
| `kHeartbeatTimeoutMs` | `10000` ms | 入站完全失联超过此值 → `disconnected(heartbeat)` |
| `kSlowFrameWatermarkMs` | `5000` ms | 从最后一帧**画面帧到达时间**起算，超过即显示水印 |
| `kNoNewFrameWaitMs` | `1500` ms | 无新画面后进入 `connected.waiting` 的延迟 |
| `kHandshakeDeadlineMs` | `12000` ms | 无 welcome 的连接超时（`connect-watchdog.ts`） |

`ping` 仍每 3 s 发送一次（NAT/保活），但断连由上述 10 s 总入站静默判定。

## 慢帧水印

- 连续 **≥ 5 s** 没有收到新的画面帧（空帧/等待关键帧/暂停采集都算）时，在画面左下角显示
  半透明角标：`对方采样性能过低，建议降低画质或帧率`（`kSlowFrameWatermarkText`）。
- 计时起点是最后一次**真实画面帧到达**（`notePicture`），不是进入 waiting 的时间；
  空帧心跳不会刷新计时，因此频繁空帧不会推迟或误触发。
- 一旦收到新画面/新关键帧（或新帧重绘）水印立即消失；恢复后再次连续 5 s 无新帧会重新出现。
- 水印只是提示，不改状态为断开、不计入错误、不触发重连；系统语言切换时读取对应文案。

## 结束远程 / 清理清单

`MolinkClient.stopSession()` 与 `disconnect()` 统一走幂等的 `cleanup(reason)`；
`SessionConnection.disconnect()` 调用 `client.stopSession()` 并释放画面缓存：

- 停止所有客户端定时器（集中由 `ViewerTimers` 跟踪）：重连/自动重连、ping、心跳看门狗、
  hello 重试、前景租约、frame ack、日志请求、tile refresh、stream reorder gap、
  水印/等待状态定时器、codec 重新探测定时器；清理后 `pendingTimers == 0`；
- 清理连接看门狗、可见性监听、RTC/数据通道和 WebRTC `<video>`（`pause`、
  `srcObject = null`、清 `src`）；
- 关闭 WebTransport，关闭 WebSocket；
- 关闭解码器：`h264.close()` + 所有 `vpxDecoders[codec].close()`，先清空引用并回收
  `VideoDecoder`，in-flight decode 以 `null` 结束；`releaseDecoders` 对单个异常吞掉并记录；
- 释放 `lumaCanvas` 尺寸并置空；`SessionConnection` 调用
  `forgetSessionScreenBuffer` / `forgetSessionFrames` 释放 canvas 缓冲与 repaint 监听；
- 重置 stream 序列/链/epoch：`streamPending`、`streamHasImage`、`lastStreamSeq`、
  `lastStreamCodecKey`、`lastStreamTsUs`、`lastStreamPaintAt`、keyframe 等待与
  stream 重放 epoch 状态；取消 stream gap 定时器；
- 清理会话缓存：`tileAppliedAt`、`pendingTiles`、`cellReceivedSeq`、`frameClockSamples`、
  `recentInputPayloads`、解码失败计数、`disabledStreamCodecs`、`helloPayload` 等；
- 挂起的 `requestLogTail/requestLogInfo` 立即以 `null` 结束；异常全部捕获并写 diag；
- 清理完成后状态回到 `idle`，写入 diag 事件 `viewer.cleanup`，字段包括
  `decoder=released`、`timers=<cleared>`、`pendingTimers=0`、`state=idle`；
  随后可再次 `connect()`（`openSocket` 重置 `cleanedUp` 与连接计时器）。

## 测试与探针

- 单测（`frontend/src/lib/viewer-state.test.mjs`）：
  - 空帧 30 s 保持 connected/waiting、最后一帧时间不变、不触发断连；
  - 水印在最后一帧后 5 s 出现、新帧立即消失、之后重新计时；
  - 心跳静默 ≥ 10 s → `disconnected(reason=heartbeat)`；
  - 传输 close → `disconnected(reason=closed)`；
  - 清理后定时器清零、解码器 close、状态 idle，且可再次连接。
- 相关回归单测：`stream-empty.test.mjs`、`tests/p2p-video-health.test.mjs`、
  `tests/connect-watchdog.test.mjs`、`src/lib/connect-watchdog.test.mjs`。
- 探针（`tools/client_wait_probe.py`）：真实 core + synthetic capture 编码器停顿 15 s：
  初始画面流动 → 停顿 3 s 无水印且 live/waiting → 6 s 出现准确水印文案、无错误横幅/无重连/
  canvas 保持同一帧 → 12 s 仍保持 → 恢复发帧后水印消失 → 杀掉传输后页面变为
  `disconnected(reason=closed)` 并显示「传输关闭」→ 点「停止重连」回主页，diag 中
  `viewer.cleanup` 显示 `decoder=released`、`pendingTimers=0`、`state=idle`。
