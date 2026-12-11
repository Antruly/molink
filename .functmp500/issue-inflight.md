## 现象

`/api/stats` 的 `sessions[].viewer.inflight_frames` 现在是

```cpp
viewer["inflight_frames"] = s.last_capture_seq - s.viewer_ack_seq;   // api.cpp
```

也就是「最后一次**发送**的抓屏序号」减「观众已画到的抓屏序号」。两者都是**抓屏序号**，不是「发出去还没画的帧数」：

- 推流时钟按 5 fps 发、抓屏 30 fps 时，即使观众已经画完了收到的每一帧，这两个序号也随时差 5–6；
- 观众画得慢时这个差值还会继续涨，看起来像「积压」，实际上队列里可能只有 1–2 帧。

同一个数还被当作背压信号喂给推送时钟：`session_supervisor` 的 `worst_inflight` 用同一个差值调 `note_inflight()`（`session_controller.cpp`），所以时钟也在按一个偏大的数降档。

## 实测（Linux 合成宿主 + VP9，0.12.219）

宿主：`molink-core 0.12.219`，`--no-capture --capture-fps 30`（640×360 合成图样），`video_mode=stream`、`stream_codec=vp9`，每次测量前重启宿主。
观众：`tools/remote_ack_probe.py`，每次 20 s。

| 观众绘制 | 收到帧 | 实测 fps | 编码分布 | 单帧最大 | `inflight_frames` 采样 |
| --- | --- | --- | --- | --- | --- |
| 1 fps | 100 | 5.2 | `vp9_stream` 100 + `bgra` 5 | 33 KB | 0 8 0 0 0 0 0 **29** 0 0 0 0 0 |
| 4 fps | 98 | 5.1 | `vp9_stream` 98 + `bgra` 5 | 32 KB | 5 0 0 0 0 7 0 0 0 0 0 0 0 |

1 fps 的观众只画了约 20 帧，却被记为积压 29——那一瞬间它手上并没有 29 张没画的图（宿主总共只发了约 5 帧/秒）。按这个数做的降档判断因此偏保守，而 `/api/stats` 的展示也解释不了。

## 期望

1. `inflight_frames` 表示**已发送且未确认的帧数**：发一帧 +1，收到 ack 时把 `<= ack_seq` 的条目清掉。
2. 推送时钟的 `note_inflight()` 使用同一个真实计数，而不是序号差。
3. 前端/诊断里出现的 `inflight_frames` 与 `kAckWindowFrames` 才可比。

## 已验证的坑（不要再走一遍）

试过在推送循环里直接按「窗口满了就不发」开车（`last_capture_seq - viewer_ack_seq >= window`）：4 fps 观众只收到 13 帧/16 s（0.8 fps），因为序号差在正常跟随时也超过窗口，发送被永久卡住。改成「按真实已发帧数计窗口」后再测，1 fps 观众反而从 100 帧涨到 113 帧——说明当前 ~5 fps 的节奏是序号差**碰巧**压出来的，先修度量再谈限流，否则两头都不对。

## 验收

- 同一宿主、同一图样下，1 fps 观众的 `inflight_frames` 峰值不超过 `kAckWindowFrames` 的小常数倍（例如 ≤ 6），且 4 fps 观众的收到帧数不低于 1 fps 观众。
- `ctest` 里有对应的纯函数用例（发送记录入队/按 ack 清理/上限）。
