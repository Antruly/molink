补一份 Linux 合成宿主上的复核（不依赖 Windows 机器，可复跑）。

**环境**：`molink-core 0.12.219`，`--no-capture --capture-fps 30`（640×360 合成图样），`video_mode=stream`、`stream_codec=vp9`，编译时开 `MOLINK_ENABLE_VPX=ON`（本机 libvpx 1.16.0，解包到 `~/.local/opt/vpx` 供 CMake 使用）。观众：`tools/remote_ack_probe.py`，每次 20 s，每次测量前重启宿主。

| 观众绘制 | 收到帧 | 实测 fps | 编码分布 | 单帧最大 | 宿主 `video.pipeline`（2 s 窗口，末几个） |
| --- | --- | --- | --- | --- | --- |
| 1 fps | 100 | 5.2 | `vp9_stream` 100 + `bgra` 5 | 33 KB | `queue_depth` 62 → 124 → 185，`dropped` 407 → 1 447 → 3 283 |
| 4 fps | 98 | 5.1 | `vp9_stream` 98 + `bgra` 5 | 32 KB | `queue_depth` 140 → 201 → 237，`dropped` 1 824 → 4 003 → 4 011 |

（`frames_sent` 多数窗口为 0、偶尔一次 13，同时探针这边稳定收到约 5 帧/秒——这两个计数口径不一致，`frames_sent` 显然不是「发给观众的帧数」，也一并值得查。）

**结论**：

- 1 fps 观众全程留在 `vp9_stream`，没有出现退回 `rgb565` 整屏未压缩帧，单帧也都 ≤ 33 KB——本 issue 最初那条 14 倍带宽的路径在这台宿主上没有复现。
- 但「画得慢的观众应当收到更少」这条**没有达到**：1 fps 与 4 fps 观众收到的帧数基本相同（100 / 98），推送时钟在这台宿主上一直停在 ~5 fps，没有跟着已画帧率降到 1 fps。原因见 #509：`inflight_frames` 与 `note_inflight()` 用的是抓屏序号差，不是真实未画帧数，时钟拿不到正确的「观众画不动」信号。
- 因此本 issue 关闭时的两条验收里，「不退出流模式」成立，「慢观众收到更少字节」仍不成立，已按新证据拆到 #509（先修度量，再谈发送窗口）。
