# 24 小时长稳（M4 验收）

`tools/soak_test.py` 是黑盒探针：用和网页相同的 WebSocket 协议连接宿主，开终端执行命令、
断开、再用宿主下发的 resume token 重连，如此循环。它同时按周期读宿主进程的 `VmRSS`，
把「崩没崩」和「内存有没有一直涨」放在同一份输出里。

## 1. 起一个干净的宿主

```
./build/molink-core --port 28418 --web-root frontend/dist &
```

`--host` 默认只监听回环；长稳不需要放开远程访问。终端通道默认关闭，探针用
`--intent terminal` 时需要在设置里打开「远程终端」（设置文件 `terminal_enabled=1`
或网页设置页勾选），否则每个周期都会以 `terminal error terminal_disabled` 失败。

验证码从本机接口取，不写死：

```
code=$(curl -s http://127.0.0.1:28418/api/device | python3 -c 'import json,sys; print(json.load(sys.stdin)["code"]["value"])')
pid=$(pgrep -f 'molink-core --port 28418')
```

## 2. 跑 24 小时

```
python3 tools/soak_test.py --host 127.0.0.1 --port 28418 --code "$code" \
    --intent terminal --duration 86400 --pid "$pid" --max-rss-mb 600 \
    > /tmp/molink-soak-$(date +%F).log 2>&1
```

- `--duration` 按时间截止，`--cycles` 只是保险上限（不传则默认 10；传了 duration 时默认
  100 万）。
- `--pid` 每轮读一次 `/proc/<pid>/status:VmRSS`。非 Linux 宿主没有这个文件，探针会在
  结尾打印 `rss: host pid N has no readable VmRSS`，协议检查照常进行。
- `--max-rss-mb` 是硬上限；超过时退出码非 0。600 MB 对应方案里 4K60 的目标，1080p 的
  机器可以把上限调低。
- 每个周期一行，含 connect / welcome / work 耗时和当前 RSS；结尾汇总失败分类、
  welcome 延迟 p50/p95、RSS 起点/峰值/终点/增长与最小二乘斜率。

## 3. 怎么读结果

验收要求「24h 0 崩溃、内存 ≤ 600 MB」。一行合格的结尾：

```
cycles=41230 ok=41230 failed=0 elapsed=86400.3s
welcome latency p50=9ms p95=24ms
host rss start=38.4MB peak=52.1MB end=44.7MB growth=+6.3MB slope=+0.09MB/h samples=41231
```

- `failed=0` 且退出码 0：没有一次连接失败，宿主没有在探针观察期退出。
- `slope` 接近 0（|slope| < 1 MB/h）表示没有线性泄漏；启动后的一次性增长会体现在
  `start → peak`，不以斜率形式持续。
- 宿主进程消失时探针打 `FAIL: host pid N disappeared at cycle K` 并立即以非 0 退出，
  不会等满 24 小时。
- RSS 读不到（pid 写错、容器里看不到 `/proc`）只报告不判失败，因为协议循环本身仍是
  有效的崩溃检测。

## 4. 已知限制

- RSS 采样只覆盖 Linux；Windows 宿主需要另开 `tasklist /FI "PID eq N"` 或性能计数器
  观察，探针仍能发现连接失败与进程退出（连接被拒）。
- 一个周期只建一条会话，不模拟多观看端并发；并发场景用 `tools/stress_desktop.py`。
- 长时间跑会在宿主诊断日志里留下大量 `session` 行，24 小时约几十万行；跑之前把
  `diag_logs_enabled` 设为 0，或接受磁盘占用。

## 5. 30 分钟单会话长稳（soak_session.py）

`tools/soak_session.py` 只建一条桌面会话并一直挂着，每 30 秒发一次 `ping`，逐包统计
FRAME 帧数与字节数；10 秒没有新帧记一次 `gap`，FRAME 包序号跳号按差值计入 `drops`。
结束时打印 `frames/bytes/drops`、`gaps/max_gap_s`，末行 `PASS`/`FAIL`。

```
python3 tools/soak_session.py --minutes 30            # 默认 127.0.0.1:40701
python3 tools/soak_session.py --minutes 1 --dry-run   # 不连网，合成帧走同一套统计
```

- 回环默认用 `/api/device` 的 `token`（本进程会话令牌）鉴权，不可用时退回
  `~/.config/molink/client_token`；也可 `--token`/`--token-file`。`client_token`
  只给网页/HTTP 用，不是 `/ws/session` 的凭证。
- **判失败**：`gaps > --max-gaps`（默认 3），或退出码非 0——包括握手被拒
  （如空闲锁定时的 `host_locked`）、会话中途被关闭、报文不是合法 MOLK 包。
- `stream-gap` 文本会实时打印；丢帧数量仍以 FRAME 序号跳号计入 `drops`。
- 主机 `video_push` 下画面完全静止时不发帧，静止超过 10 秒也会记 `gap`，长时间挂着
  不动桌面时先制造一点画面变化再判读。
- `--dry-run` 只验证统计与退出码逻辑，不证明宿主健康；真实 30 分钟由人手动跑。
- `--dry-run` 不需要 `websockets`；真实运行缺库会明确报错退出。
