# 任务 M3-3：宿主通告 QUIC 并让连接阶梯优先它

前 8 个工具调用内必须出现第一次 Edit。最多读 8 个文件。不要重写 `tools/quic_probe.py`、不要改 `docs/m3-quic.md` 的既有内容（只能追加）。

## 背景（已确认的事实，不需要再查）

- 主线已有 `backend/src/transport/dataplane.{h,cpp}`，`session_controller::start` 已打 `session transport=<label> path=… protocol=…` 与 `session transport.fallback reason=…`。
- `backend/src/p2p/p2p_manager.cpp` 的 `make_relay()` 已按目录返回的 `info.endpoints` 顺序建工厂，其中 `protocol == "quic"` 会用 `quic_relay_transport`。
- 缺的是：宿主把自己能提供的 QUIC 端点告诉目录服务器（或本地 relay 服务），以及客户端在多个端点里优先 QUIC。

## 要做的事

1. 找到宿主上报自身可连接端点的地方（grep `quic_port`、`relay_endpoints`、`endpoints.push_back`、`discovery`、`register`）。让它上报 `{protocol:"quic", port:<quic_port>, host:<外部地址>}`，并在 QUIC 监听未起来时**不要**上报。
2. 在 `make_relay()` 里加一条稳定排序：同一次连接中，`quic` 端点排在 `tcp` 与 `http3` 之前，其余保持目录给的相对顺序（`std::stable_sort`）。
3. 加一条纯函数便于测试：`bool prefers_quic(const std::string& protocol)` 之类，或把排序抽成 `order_relay_endpoints(std::vector<relay_endpoint>&)`，放在 `p2p_manager.h` 里可被测试引用。
4. 单测：三个端点 `tcp, quic, http3` 排序后 `quic` 在最前且其余相对顺序不变；QUIC 端口为 0 时不上报（如果有上报函数，给它补一条纯函数测试）。

## 边界

只允许改：`backend/src/p2p/p2p_manager.{h,cpp}`、宿主上报端点的那个文件（`backend/src/api.cpp` 或 `backend/src/discovery.cpp`，二选一）、`backend/tests/*` 新增或已有文件。
不要碰前端、移动端、打包、版本号。不要 `git commit`、不要 push、不要开 PR。

## 验收（自己跑，贴原始输出）

```
cmake --build build -j 8
ctest --test-dir build -R "p2p|relay|discovery" --output-on-failure
```

结论里贴：ctest 的 `tests passed` 行、新增测试的名字。失败就写失败原因。
