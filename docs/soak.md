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

上面的几条规则固化在 `tools/soak_report.py`，跑完后用它判定并生成可贴进本文件的摘要：

```
python3 tools/soak_report.py /home/zwy/molink-soak/soak-$(date +%F).log
python3 tools/soak_report.py <log> --markdown   # 三条摘要行 + 未通过原因
```

退出码 0 只在 `failed=0`、`elapsed ≥ 24h`、`peak ≤ 600MB`、`|slope| ≤ 1MB/h`
（且斜率不是 `n/a`）同时成立时给出；还在跑的日志（没有结尾摘要）会报
`run has not finished` 并退出 1，不会被当成通过。规则自身的正反例见
`python3 tools/test_soak_report.py`（`version-sources` 作业每个 PR 都跑）。

## 4. 已知限制

- RSS 采样只覆盖 Linux；Windows 宿主需要另开 `tasklist /FI "PID eq N"` 或性能计数器
  观察，探针仍能发现连接失败与进程退出（连接被拒）。
- 宿主自己也在 `/api/stats` 的 `totals` 里报当前值与启动以来的峰值
  （`rss_bytes` / `rss_peak_bytes`，Linux 取 `VmHWM`、Windows 取 `PeakWorkingSetSize`、
  macOS 取 `ru_maxrss`），可与探针的外部采样互相对照；它只覆盖 `/api/stats` 被轮询到的
  那一刻之前的最大页，不记每周期明细。
- 一个周期只建一条会话，不模拟多观看端并发；并发场景用 `tools/stress_desktop.py`。
- 长时间跑会在宿主诊断日志里留下大量 `session` 行，24 小时约几十万行；跑之前把
  `diag_logs_enabled` 设为 0，或接受磁盘占用。

## 5. 单会话长稳（`tools/soak_session.py`）

上面是「反复建断」；本章是「一条会话开 30 分钟」：脚本每 30 秒 ping、每秒请求一帧，
统计帧数、字节数与包序号缺口，任何 10 秒无帧的空档记为一次 `gap`。

```
python3 tools/soak_session.py --minutes 30            # 本机 40701，token 自动取
python3 tools/soak_session.py --minutes 1 --dry-run   # 自检，不发网络
```

- 结尾固定两行：`frames=<n> bytes=<n> drops=<n>` 和 `gaps=<n> max_gap_s=<x>`。
- 失败判定：`gaps > 3`（`--max-gaps` 可调）或进程退出码非 0；拒绝会话、token 错误
  退出码为 2 并打印 `FAIL: ...`。
- 通过需两者同时成立：退出码 0 且 `gaps<=3`；`drops` 只报告，用于看丢包趋势。
- 静态桌面也会因每秒 `request-frame` 收到空瓦片帧；断线会自动重连，次数见
  `reconnects=`。
