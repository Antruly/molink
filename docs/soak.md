# 24 小时长稳（M4 验收）

`tools/soak_test.py` 是黑盒探针：用和网页相同的 WebSocket 协议连接宿主，开终端执行命令、
断开、再用宿主下发的 resume token 重连，如此循环。它同时按周期读宿主进程的 RSS
（Linux `/proc`、Windows `tasklist`、macOS `ps`），把「崩没崩」和「内存有没有一直涨」
放在同一份输出里。

## 1. 起一个干净的宿主

长稳宿主不要和桌面版共用 `~/.config/molink`，也不要占默认端口 28418。共用的后果
实测过：2026-12-16 那轮用的是默认配置目录的宿主（pid 898307），桌面壳重启时它被一起
带走，日志停在 6h52m（`failed=2`，`FAIL: host pid 898307 disappeared at cycle 29824`），
和 moLink 稳定性无关却被记成红灯；同一配置目录还让它带着真宿主的 device id 去注册目录
（`id.register failed status=429 code=ip_quota`，重试了 825 次）。

`tools/soak_launch.py` 把这些一次处理掉：独立配置目录（写 `terminal_enabled=1`、
`diag_logs_enabled=0`，并关掉目录注册与远程访问）、独立端口及派生侧端口、从
`/api/device` 自取验证码、把宿主 pid 交给探针采样 RSS，探针结束后自动跑
`tools/soak_report.py` 给判定。默认 `--no-capture`（合成帧）：新配置目录没有 Wayland
portal 的授权记录，真采集会停在共享弹窗上、连 `/healthz` 都不会起来。

启动器把这次长稳跑的是哪个构建写在探针日志第一行：`host: version=<版本> platform=<平台>
core=<二进制路径> sha256=<二进制摘要>`（前两项取自宿主 `/healthz`，路径是 `--core` 解析
后的绝对路径，摘要按启动前的二进制文件计算）。主线在 24 小时里会继续前进，开发构建还会
就地重写同一个路径，所以版本和路径都不能单独锁定构建，`sha256` 才能把结论对回确切的那份
二进制。`soak_report.py` 的判定、`--progress` 与 `--markdown` 都原样回显它。此前启动的
日志没有这一行（或有行无摘要）：报告先读同名的 `.log.host` 里宿主自己的
`moLink Core <版本> listening` 行，显示成 `host: version=<版本> (read from <日志>.host)`，
并标明平台、路径与摘要仍缺；两边都没有就不显示这一行，不臆造版本。

启动器在探针启动前还会把 `--core` 的二进制复制到日志同目录，文件名
`<core 名>-<版本>-<摘要前 8 位>`（如 `molink-core-0.12.404-527d84fc`，2026-12-17 这轮
是手工从 `/proc/<pid>/exe` 留下的副本），并打印 `launch: preserved=<路径>`。复制先写
临时文件、核对摘要与刚记录的 `sha256` 一致后再原子改名；摘要不符（启动前后二进制被重写）
或复制失败会在探针启动前以退出码 1 停止，不浪费 24 小时。探针结束时启动器把这个路径作为
`--artifact` 传给 `soak_report.py`，最终判定自动带上 `binary: sha256=… size=…` 一行。

同一时刻启动器还把判定写到日志旁边：`<日志>.report` 是标准输出里的同一份文本报告，
`<日志>.report.md` 是 `--markdown` 的三行摘要加未通过原因，可直接贴进收口记录，并打印
`launch: report=<路径> markdown=<路径>`。瞬态 unit 的 stdout 只进 journal，unit 退出后
journal 轮转就找不回来，文件留在日志旁边则不会丢；判定 FAIL 时原因（`problem:` 行）
照样写进文件，写不了文件只打印 `launch: could not write report file <路径>` 并继续，
不改变探针与报告的退出码（`--no-report` 仍跳过整个判定）。

启动器还带两道防误覆盖的保护：同一个配置目录上持有一把 `soak.lock`（flock，进程退出
即释放），第二个启动器会以 `another soak launcher is already using <workdir>` 退出 2，
不会让两个宿主共写一份配置；目标日志或同名 `.host` 已非空时以
`log already has data: <path> (use --force to overwrite)` 退出 2，只有显式加 `--force`
才会覆盖旧记录。正在跑的 24h 证据日志因此不会被次日重跑悄悄截断。显式 `--force` 覆盖时，
同名的 `.stopped` / `.report` / `.report.md` 会先被删掉并打印 `launch: cleared stale <路径>`：
上一轮的 `.stopped` 会让新的一轮在 `--progress` 里从第一个周期起就被认成 `stopped`
（退出 6），旧的 `.report` 也会被当成这一轮的判定。

启动器收到 `SIGTERM` / `SIGINT` / `SIGHUP` 时先停探针再停宿主，退出码为 `128+信号`
（`SIGTERM` 为 143），锁随之释放；这样停掉瞬态 unit 或关会话不会留下占着端口的孤儿宿主，
下一次运行也不会因此报 `port ... is already in use`。被这样停掉的运行会在日志旁边留下
`<日志>.stopped`，一行 `signal=<名字> signum=<号> elapsed=<秒>s last_cycle=<序号|none>
at=<UTC 时刻>`，同时在 stdout 打印 `launch: stopped by <信号> after <秒>s; note=<路径>`
（写不了只打印 `launch: could not write stop note <路径>`，不影响退出码）。探针日志此时
没有汇总行也没有 `FAIL:` 行，单看日志和仍在写的运行一模一样；`soak_report.py` 读到这个
文件就会在判定里加一条 `problem: run was stopped by SIGTERM after 13.0h at cycle 56087,
not finished`，`--progress` 的状态从 `running` 改成 `stopped` 并给出 `stopped:` 行。
被停掉的运行不会被当成仍在写：`--progress` 以 `at=` 时刻为准冻结 `elapsed` 并写成
`stopped before the end`（不给 eta），不打印 `trend:`，日志放久了也不报 `stalled:`，
退出码为 6（优先于 stalled=3）。`soak_report.py` 只认比日志本身新的注记：同一路径上换成
新的一轮手工日志（没有启动器去清旧文件）时，旧的 `.stopped` 比日志还旧，会被忽略，
`--progress` 按日志本身报 `running`，判定也不会写成被停掉。注记的内容也要对得上：
`last_cycle` 必须等于日志里最后一个周期行的序号（日志还没有周期行时注记必须写
`none`），否则这份注记属于同路径上的另一轮运行——文件被复制、时间戳顺序还在但内容
对不上时也按这一条忽略，不会把新一轮冻结在它没跑到的周期上。
判定只把它当「未完成」的证据，不因此拒绝一份已有汇总的完整日志。被停掉的运行同样把
判定写到日志旁边：`<日志>.report` 与 `<日志>.report.md`（保留的二进制还在时照常带
`binary:` 行，`problem: run was stopped by …` 原样列出）并打印 `launch: report=… markdown=…`，
不必事后再对日志跑一遍 `soak_report.py` 才知道为什么没有汇总；退出码仍是 `128+信号`，
`--no-report` 照旧跳过整个判定。

宿主用 `--host 127.0.0.1` 启动，只绑定回环。core 的默认 `--host` 是 `::`（双栈通配），
设置里的 `allow_remote_access=0` 只在连接钩子上拒绝远程来源；一次性长稳宿主没有理由
让局域网连上这些端口，所以启动器直接把监听地址收窄到回环，探针仍从 `127.0.0.1` 连入。

起跑前把同机不用的 Windows 虚拟机停掉（`docker stop win10`，需要 Windows 验收时再
`docker start win10`）：`dockur` 的 guest 空闲也占约 5 GB 内存与几个百分点的 CPU，而这台
30 GB 机器的整机卡顿正是前面几轮单周期读超时的来源（见 §3「探针读超时」）。
2026-12-21 12:00 的读数里它已空闲运行 15 小时（4.96 GiB、2.72% CPU、无 VNC/RDP 连接），
0.12.556 与 0.13.3 两轮 24h 因此是在内存偏紧的机器上跑的。

```sh
python3 tools/soak_launch.py --core build/molink-core --port 28518 \
    --workdir ~/molink-soak/cfg-28518 --log ~/molink-soak/soak-$(date +%F).log \
    --minutes 1440
```

退出码与判定：探针或报告任一非 0 即为非 0；日志与宿主输出分别在 `--log` 和同名的
`.host` 文件。手工起宿主的方式（诊断时用）如下，宿主与探针要保持同样的隔离：

```
MOLINK_CONFIG_DIR=~/molink-soak/cfg-28518 ./build/molink-core --host 127.0.0.1 \
    --no-capture --port 28518 --http3-port 28519 --quic-port 28520 \
    --tcp-data-port 28521 --udp-port 28522 --web-root frontend/dist &
```

`--host 127.0.0.1` 让宿主只监听回环（不写则 core 以 `::` 监听所有地址）；长稳不需要
放开远程访问。终端通道默认关闭，探针用
`--intent terminal` 时需要在设置里打开「远程终端」（设置文件 `terminal_enabled=1`
或网页设置页勾选），否则每个周期都会以 `terminal error terminal_disabled` 失败。

验证码从本机接口取，不写死：

```
code=$(curl -s http://127.0.0.1:28518/api/device | python3 -c 'import json,sys; print(json.load(sys.stdin)["code"]["value"])')
pid=$(pgrep -f 'molink-core --no-capture --port 28518')
```

## 2. 跑 24 小时

无人值守时用瞬态 unit 起，脱离启动它的 shell：

```
systemd-run --user --unit molink-soak-$(date +%Y%m%d) \
    /usr/bin/python3 tools/soak_launch.py --core build/molink-core --port 28518 \
    --workdir /home/zwy/molink-soak/cfg-28518 \
    --log /home/zwy/molink-soak/soak-$(date +%F).log --minutes 1440
```

也可以自己起宿主再单独跑探针：

```
python3 tools/soak_test.py --host 127.0.0.1 --port 28518 --code "$code" \
    --intent terminal --duration 86400 --pid "$pid" --max-rss-mb 600 \
    > /home/zwy/molink-soak/soak-$(date +%F).log 2>&1
```

- `--duration` 按时间截止，`--cycles` 只是保险上限（不传则默认 10；传了 duration 时默认
  100 万）。
- `--pid` 每轮读一次该进程的 RSS：Linux 读 `/proc/<pid>/status:VmRSS`，Windows 调
  `tasklist /FI "PID eq N" /FO CSV /NH` 取内存列（去掉本地化的千位分隔符与 `K`），
  macOS 调 `ps -o rss= -p N`。`--pid` 指**探针所在机器**上的进程，探远程宿主时读不到
  对端内存。读不到时探针会在结尾打印 `rss: host pid N ...`（Linux 仍是
  `has no readable VmRSS`，Windows 是 `is not in tasklist output`，macOS 是
  `is not in ps output`），协议检查照常进行。
- `--max-rss-mb` 是硬上限；超过时退出码非 0。600 MB 对应方案里 4K60 的目标，1080p 的
  机器可以把上限调低。
- 每个周期一行，含 connect / welcome / work 耗时和当前 RSS；结尾汇总失败分类、
  welcome 延迟 p50/p95、RSS 起点/峰值/终点/增长与最小二乘斜率。
- 开跑前探针先写一行 `soak start at=<ISO 时间> duration=<秒>s cycles=<上限> pause=<秒>s
  intent=<意图>`。周期行本身没有时间戳，在跑的日志只有靠这一行才能算已跑多久。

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
python3 tools/soak_report.py <log> --artifact ~/molink-soak/moLink-core-<版本>-<sha 前缀>
```

`<log>` 的日志头没有 `sha256=`（2026-12-17 这轮 0.12.404 就是）时，结果没法从日志本身
对回那一份二进制，而主线继续推进后同一个路径的构建会被就地覆盖。`--artifact <文件>` 对
保留下来的宿主二进制副本流式算 sha256 与字节数，在普通、`--markdown`、`--progress` 三种
输出里都加一行 `binary: sha256=… size=… (<路径>)`；日志头已有摘要时，两者不一致会把报告
判为 FAIL（`binary artifact sha256=… does not match the log header sha256=…`），文件打不开
也直接判 FAIL，不会被当成没传。`--progress` 也用同一个检查：摘要不匹配时在 `binary:` 行下面
打印 `problem: binary artifact sha256=… does not match the log header sha256=…`，文件打不开则
列出 `problem: binary artifact cannot be read: …`；两种都只是读数，不改变"不给判定"的约定与
退出码（仍由 stalled/failed/budget 决定）。本轮运行中的二进制已从 `/proc/<pid>/exe` 复制为
`~/molink-soak/moLink-core-0.12.404-527d84fc`，上面的命令会打印
`binary: sha256=527d84fc…cf863 size=120124368 (…)`。

`--progress` 不带 `--artifact` 时不用手写副本路径：启动器把副本留在日志同目录，
报告按日志头里的摘要找唯一一份文件名以 `<core 名>-` 开头、以 `-<摘要前 8 位>` 结尾的
副本，找到就按 `--artifact` 同样的格式打印 `binary:` 行并对摘要（不符时同样在下面列
`problem:`，退出码不变）。没有匹配（旧的运行没有留副本）或匹配到多份时不猜，不打印
`binary:`；最终判定（不带 `--progress`）仍只认显式传入的 `--artifact`。本轮
0.12.445 的副本 `~/molink-soak/molink-core-0.12.445-d9989a6d` 就是这样被
`--progress` 带出来的。

退出码 0 只在 `failed=0`、`elapsed ≥ 24h`、`peak ≤ 600MB`、`|slope| ≤ 1MB/h`
（且斜率不是 `n/a`）同时成立时给出；还在跑的日志（没有结尾摘要）会报
`run has not finished` 并退出 1，不会被当成通过。规则自身的正反例见
`python3 tools/test_soak_report.py`（`version-sources` 作业每个 PR 都跑）。

长稳还在写日志时用 `--progress` 看当前进度（不给通过/不通过判定，日志有周期行即退出 0；
运行中的日志超过 `--stale-after` 秒没有新输出则打印 `stalled:` 并退出 3；已看到的内存峰值
超过 `--max-rss-mb` 则打印 `budget: … exceeds by` 并退出 4；探针写出 `FAIL:` 行后在打印
结尾摘要之前就退出——例如宿主进程消失——是已经结束的失败而不是还在跑，状态改为
`soak progress: failed` 并以退出码 5 结束，优先于 stalled 与越线；此时不再给 elapsed、
bar、last write、budget、trend 这几行，`FAIL:` 行原样列出。被信号停掉的运行状态为
`soak progress: stopped`、退出码 6：仍列出 `stopped:`、冻结的 elapsed（`stopped before
the end`，无 eta）、cycles、rss 与 budget，不打印 trend，也不报 stalled。对应地，判定对没有摘要的日志也会逐条列出
`log reports: FAIL: …`，不再只说 `run has not finished`。已有完整摘要的日志不受影响，即使
末尾带了 `FAIL:` 行仍按 `finished` 与原有判定处理）：

```
$ python3 tools/soak_report.py /home/zwy/molink-soak/soak-2026-12-17.log --progress
log: /home/zwy/molink-soak/soak-2026-12-17.log
soak progress: running
  elapsed: 10.9h since 2026-12-17 01:43:26 (from host log)   # 0.12.404 起的这轮没有 soak start 行
  last write: 0s ago
  cycles: 47133 rows, 47133 ok, 0 failed (last #47133 ok)
  rss: start=50.2MB current=34.9MB min=34.5MB peak=54.3MB samples=47133
  budget: peak 54.3MB of 600.0MB, 545.7MB headroom
  trend: rss -1.02MB/h over 10.9h, -0.27MB/h projected at 24.0h (limit ±1.00MB/h, from 47133 cycle rows)
  welcome latency: p50=2ms p95=4ms ok=47133
```

`budget:` 把已跑到的 RSS 峰值和判定用的同一个上限（`--max-rss-mb`，默认 600MB）对照：
还有余量时给剩余额度，越线时改写成 `budget: peak 720.0MB of 600.0MB exceeds by 120.0MB`
并以退出码 4 结束。这样第 20 小时才涨到上限之上的运行当场就能看出来，不用等 24 小时后的
结尾摘要才后知后觉；峰值仍在预算内的正常运行码保持 0，`stalled`（3）优先于越线（4）。
已结束的日志不打印 `budget:`，上限只由结尾摘要与判定规则负责。

`trend:` 对周期行里的 `rss=` 做最小二乘拟合，并回答「按现在的位置跑满会是多少」：第一个数
是已跑窗口的斜率，第二个数（`projected`）把最新 RSS 保持到目标时长——探针 `--duration`
给了就用它，否则用 `--min-hours`（默认 24h）——再拟合一次，对上的正是判定里的
`|slope| ≤ 1MB/h`。两个数都要给，是因为单看窗口斜率会误报：本轮 0.12.404 在 10.9h 时
窗口斜率是 -1.02MB/h（启动后从 50.2MB 回落到 34.9MB 的那一步被算进了斜率），按当前值
外推到 24h 则是 -0.27MB/h，才是结尾摘要会得到的结果。周期行没有时间戳，按与 `elapsed`
相同的起跑时刻到当前时刻均匀铺开，因此两个数都是估计：`projected` 越线时改写为
`exceeds ±1.00MB/h`，但只作读数、不改退出码（退出码仍由 stalled=3、budget=4 决定）。
起跑未知时不打印；窗口不足 300 秒或样本少于 30 个（与探针的 `slope=n/a` 同一门槛）打印
`trend: n/a (window too short)`；已结束的日志不打印 `trend:`，斜率只由结尾摘要与判定负责。

`last write` 取日志文件的 mtime，用来区分「正一轮轮在写」和「探针卡住、日志数字停在原地」：
后者在计数器上与健康运行完全相同，只能从文件多久没变看出来。默认阈值 120 秒（正常一轮
约 0.5 秒，连宿主失败也有超时上限），超时打印 `stalled: no new output for 3.0m
(threshold 2.0m)` 并退出 3；`--stale-after <秒>` 可调，给 0 关闭这一检查。已结束的日志
不显示 `last write`，也不会被判为 stalled。

`elapsed` 由探针开跑前写的 `soak start at=… duration=…` 行按墙上时钟算出：`--duration`
运行给已跑百分比和预计结束时间（时间到了探针还没停，百分比会超过 100%），`--cycles`
计数的运行只显示 `elapsed: 0.2h since <起跑时间>`。没有这一行的旧日志（本轮 24h 的日志
就是 0.12.404 起的）改从同名 `.host` 里宿主启动时打印的第一条带日期时间戳的日志行取起跑
时间，显示 `elapsed: 8.0h since 2026-12-17 01:43:26 (from host log)`；宿主日志没有时间戳
且探针也没写 `soak start` 时不显示 `elapsed`，不猜起跑时间也不臆造总时长（因此这种旧日志
没有百分比与 eta）。两种来源都有时以探针的 `soak start` 行为准；已结束的日志不显示
`elapsed`。

没有自己时长的在跑日志（起跑时刻来自 `.host` 的旧日志，或 `--duration 0` 的计数跑）
另有一行 `bar:`，按判定用的 `--min-hours`（默认 24h）说明离验收线还差多远：
`bar: 11.5h of 24.0h (48%), 12.5h to go (bar reached at 2026-12-18 01:43)`，过线后改写成
`bar: 30.0h of 24.0h (125%), past by 6.0h`。它是「到线」的读数而不是探针的结束时间——
`--min-hours` 调大它跟着变；探针写了正 `--duration` 的日志已有自己的百分比和 eta，不再
打印 `bar:`；起跑未知、已结束的日志或 `--min-hours 0` 也不打印，退出码不受影响。

周期行里的 `rss=` 逐条汇总成起点/当前/最小/峰值； `welcome=` 取 ok 周期按探针同一套
分位规则给出运行中的 p50/p95（失败周期带 `welcome=0ms`，不计入；行里没有 `welcome=`
就不显示，不臆造）；出现失败或 `FAIL:` 行时一起列出，已结束的日志会改成
`soak progress: finished` 并附上三行摘要（不再给 eta，也不重复打印推算的延迟行）。

### 探针读超时留出宿主卡顿余量（0.12.486）

`soak_test.py` 的健康周期约 0.2 s；各阶段等待上限只用来判定「宿主真的不再应答」。
2026-12-18 两轮 24h（0.12.445 与 0.12.464）在同一时刻各失败了一个周期
（`[...] terminal FAIL (terminal TimeoutError: )`）：本机并行编译占满磁盘 IO，
宿主日志出现约 3.5 s 的 WS 升级停顿，旧探针的终端输出读超时 3 s 先到，
两台存活宿主被记成失败；之后又都是正常周期。现在每次读等 10 s、每阶段上限 20 s
（欢迎阶段 30 s），仍能在单个周期内发现真挂死。`tools/test_soak_timeouts.py`
用本地假宿主固定两个方向：4.0 s 终端停顿通过、终端永不 `term-opened` 失败；
该测试在 `version-sources` 作业每个 PR 运行。

### 失败周期记录探针自身的事件循环滞后（0.12.529）

读超时有两种来源：宿主进程不再应答，或探针与宿主所在的整台机器冻住（磁盘、硬件错误、
重启）。从 socket 上看两者一样，探针却量得到后者：它用一个 0.25 s 定时器（`LoopLag`、
`sample_loop_lag`）记录自己每次醒来的迟到时间。整机冻住时定时器会晚几秒才跑，这段滞后
记在失败周期上，也进摘要：

```
[65708] terminal FAIL (terminal TimeoutError: timed out during opening handshake) connect=  1144ms welcome= 36077ms work= 52137ms
        stall: probe loop lag 36.4s (this machine stood still, not the host)
...
probe stall: worst loop lag 36.4s at cycle 65708
```

滞后不到 `STALL_NOTE_S`（1.0 s）不打印，健康周期与健康运行的标准输出与以前完全一样；
失败周期的行格式也不变（`soak_report.py` 的解析不受影响）。`tools/test_soak_stall.py`
固定三个方向：算术（准时/迟到/提前不记）、真阻塞的事件循环记到滞后、健康运行没有
`probe stall` 行而阻塞运行有；该测试在 `version-sources` 作业每个 PR 运行。

## 4. 已知限制

- RSS 采样要求探针与宿主在同一台机器（Linux `/proc`、Windows `tasklist`、macOS `ps`
  都只能看本机进程）；探针跑在另一台机器时即使宿主是 Linux 也读不到 RSS，只能发现
  连接失败与进程退出（连接被拒）。Windows 的 `tasklist` 输出随系统语言变化（千位分隔符
  可以是 `,` 或 `.`），解析时只取数字并要求带 `K` 单位；受保护进程的 `N/A` 记为读不到，
  规则由 `tools/test_soak_rss.py` 固定。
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
