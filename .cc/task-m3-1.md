# 任务 M3-1：QUIC 数据面（控制 + 文件）

目标：宿主支持 QUIC 时，「控制消息」与「文件传输」走 QUIC（HTTP/3）通道；视频维持现有拉流路径不变；QUIC 不可用时回落 h2/WS，并在日志里写明实际承载。

## 先读（最多 12 个文件，不要通读仓库）

- `backend/src/transport/h3_relay_transport.{h,cpp}`
- `backend/src/transport/h3_ws_transport.{h,cpp}`
- `backend/src/transport/switchable_transport.{h,cpp}`
- `backend/src/transport/channel_scheduler.{h,cpp}`
- `backend/src/p2p/p2p_manager.cpp`（只看 QUIC 选择那一段）
- `backend/src/session_controller.cpp`（grep `transport`/`switchable`/`send_binary`，只看相关函数）
- `docs/media-transport-rebuild.md`
- `docs/protocol.md`（文件与控制的帧类型）

## 要实现的行为

1. 会话建立后，把「控制 + 文件」两类流量绑定到可用的 QUIC 传输；视频继续走现有拉流，不迁移。
2. QUIC 建立失败（端口未开、证书、超时）→ 立刻回落 h2/WS，不能比现在更慢，也不能让会话失败。
3. 启动日志与控制台可观测：`session transport=quic-relay` / `session transport=ws`，以及回落原因一行。
4. 文件通道在 QUIC 上必须可靠、有序、有背压（不能把整个文件读进内存再发）。
5. 不改动已有帧格式；如需新帧类型，加到 `docs/protocol.md` 并带版本兼容说明。

## 交付物

- 代码改动 + 一个新的单元测试（覆盖“QUIC 不可用时选择回落”这条决策，纯函数或注入 fake 均可）。
- `tools/quic_probe.py`：起一个本地宿主（`--no-capture --no-input` 也行），连接、列目录、上传并下载 1 MiB 随机文件、比对 sha256，并断言日志里出现 `session transport=` 行与实际承载。
- 一份 `docs/m3-quic.md`：设计、回落矩阵、验证步骤、已知限制。

## 边界

- 只改 `backend/src/transport/*`、`backend/src/session_controller.cpp` 的传输选择处、`backend/tests/*`、`tools/quic_probe.py`、`docs/m3-quic.md`。
- 不动 `frontend/`、不动移动端、不动打包脚本、不改版本号。
- 不要 `git push`、不要开 PR、不要关 issue：提交留给 Hermes 质检后再推。
- 提交身份固定 `zhuweiye <61441059+Antruly@users.noreply.github.com>`，提交信息用中文，不出现任何工具名。

## 验收（必须自己跑出结果再结束）

```
cmake --build build -j 8
ctest --test-dir build --output-on-failure
python3 tools/quic_probe.py --core build/molink-core --workdir /tmp/m3probe
```

结论里贴：ctest 的 `tests passed` 行、probe 的 sha256 两行、以及日志中的 `session transport=` 行。任何一项失败就照实写失败原因，不要声称通过。
