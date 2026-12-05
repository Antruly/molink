# 任务 M3-2：数据面承载可观测 + QUIC 探针（只改 3 个文件）

上一轮你把 150 轮预算花在读文件上，一行代码没写。这轮**先写代码**：前 8 个工具调用里必须出现第一次 Edit/Write。

## 只允许改这三个文件

1. `backend/src/transport/switchable_transport.cpp`（必要时 `.h`）
2. `backend/src/session_controller.cpp` —— 只加一行启动日志
3. `tools/quic_probe.py`（新建）

外加 `docs/m3-quic.md`（新建，30 行以内）。**不要碰别的文件，不要读超过 6 个文件。**

## 行为

1. `switchable_transport::data_carrier()` 已经存在。请在 `switch_to()` 成功安装新传输时，往 `stderr` 打一行：
   `session data carrier=<data_carrier()> path=<data_carrier_path()>`
   只在承载发生变化时打印（相同值连打两次算错）。
2. `session_controller` 在会话 ready 后打印一行：
   `session transport=<name()> path=<path()>`
3. `tools/quic_probe.py`：
   - 参数 `--core`、`--workdir`、`--port`（默认 40950）；
   - 启动 `--core --port <p> --no-capture --no-input --no-clipboard`，等工作端 ready（轮询 `/healthz` 直到 200，最多 20 s）；
   - 用 `websockets` 连 `ws://127.0.0.1:<p>/ws/session?token=<从 healthz 或 workdir 的 client_token 读>`，发 hello（intent desktop），收 welcome；
   - 断言 `welcome` 里有 `channels` 字段；
   - 读子进程 stderr，断言出现 `session transport=` 行；把该行原样打印；
   - 退出码 0/1，失败时打印实际看到的行。

## 验收

```
cmake --build build -j 8
ctest --test-dir build --output-on-failure
python3 tools/quic_probe.py --core build/molink-core --workdir /tmp/m3probe2
```

结论里贴：ctest 的 `tests passed` 行、probe 打印的 `session transport=` 行与退出码。失败就写失败原因，不要编造。
