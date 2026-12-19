# 浏览器下载（远端 → 浏览器）实机验收

对应 issue #91 与 `docs/roadmap-2026-11.md` §1.2 的 W4–W6。结论先说：
**在局域网地址（非安全上下文）下，浏览器走「收完再 Blob 保存」这一路，400 MB 与 2 GB
文件都能完整下载，sha256 与源文件逐字节一致。** 刷新页面会丢掉已经收到的字节，
这是 Blob 路径的固有行为，不是缺陷；要跨刷新续传只能用 `fs` 或 `chunk` 两条落盘路径。

## 1. 环境与复现步骤

宿主：本机 Ubuntu 26.10，`molink-core 0.12.307`（`build/molink-core`），只开文件通道：

```
MOLINK_CONFIG_DIR=<临时目录> ./build/molink-core \
  --host 0.0.0.0 --port 28430 --web-root frontend/dist \
  --no-capture --no-input --no-clipboard
```

`<临时目录>/settings` 里写：

```
allow_remote_access=1
allow_web_client=1
long_term_code=<含字母和数字的长期码>
```

浏览器：Chrome 158（HeadlessShell），访问 `http://192.168.2.112:28430`（局域网地址，
不是 `127.0.0.1`），登录后「远程本机」→ 工具栏「文件」→ 远端路径填测试目录 →
点文件行的「下载」。

这条路径上 `window.isSecureContext === false`、`window.showSaveFilePicker === undefined`，
所以按 `downloadSinkFor()` 的判定落到 `blob`：`stagingFile` 为假（没有本地 core 的
`/api/fs/write` 目标）、`writable` 为假（拿不到 File System Access 句柄），
`frontend/src/lib/download-state.ts:52-62`。这也是局域网直连时最常见的形态。

## 2. 三次传输的实测

| 文件 | 源 sha256（前 16 位） | 下载后 sha256 | 字节数 | 耗时 | 吞吐 |
| --- | --- | --- | --- | --- | --- |
| `big.bin` 400 MB | `235b9a78bb733d93` | 一致 | 419,430,400 | ≈10 s | 37.8 → 41 MB/s |
| `huge.bin` 2 GB | `e8d49eeea0471552` | 一致 | 2,147,483,648 | 56 s | 38.0–41.7 MB/s |

完整哈希（`sha256sum`，源文件与 Chrome 落盘文件各跑一次）：

```
235b9a78bb733d930fcbdfa7e91ea7a72f39f434eb347fe0731c063faece2e95  big.bin
e8d49eeea0471552615bdb4f8b16b34b15057c7389bd102d551f2ba25f1d8375  huge.bin
```

界面侧读数与落盘文件对得上：

```
huge.bin  400.0 MB / 400.0 MB  已完成      ← 400 MB
huge.bin  2.00 GB / 2.00 GB    已完成      ← 2 GB
成功 1 · 失败 0 · 取消 0
```

传输完成后行内出现「保存」，点它由浏览器把 Blob 写成文件（`<a download>` 分支）。
落盘目录里两个文件的字节数与上表一致，`stat -c%s` 与源完全相同。

宿主侧的会话记录只有传输本身的握手（本机 `--no-capture`，没有画面）：

```
session transport=ws path=direct protocol=websocket
session transport.fallback reason=peer-not-quic (QUIC is served but the peer connected over another protocol)
```

## 3. 刷新会丢掉已收字节：这是 Blob 路径的边界

2 GB 传到 269 MB 时刷新页面（重新登录、重新连同一个宿主），再点同一个文件的「下载」，
进度从 0 开始，没有接着 269 MB 往下走。

原因在代码里是显式的，不是状态机漏了分支：

- 续传偏移只在 `job.fsTemp` 为真时读取并应用（`frontend/src/components/FileTransferPanel.tsx:1673`），
  而 `fsTemp` 只属于 File System Access 的临时句柄；
- `chunk` 路径的续传靠本地 core 的 staging 文件，字节在磁盘上；
- `blob` 路径把字节留在**页面内存**里，刷新即丢，偏移存在 `localStorage` 也没东西可续。

所以「刷新后续传」只对 `fs`（安全上下文：`https` 或 `localhost`，能拿到文件句柄）
与 `chunk`（桌面客户端 / 本地 core 在场）成立。局域网 http 直连的浏览器只有 Blob 一条路，
设计上就是「整份收完再保存」，这也解释了为什么它没有、也不该有跨刷新的续传。

同一个页面内连接断开再恢复（不刷新）是另一条路径，welcome 之后按已收偏移重发 `pull`，
这条由 0.12.264 的「重连后等会话认证再续传」覆盖；0.12.470 起由
`tools/download_probe.py --restart-at` 在真页面上自动复验，见 §5 的最后一段。

## 4. 未覆盖

- 原始报告里的 Windows 宿主（浏览器在另一台 Linux 主控端上）：本机没有那台机器的现场，
  未验证；本次只证明协议与前端在当前 main 上按 2 GB 目标可用。
- `fs`（File System Access）分支：需要 `https` 或 `localhost`，本次特意走局域网 http
  以复现用户环境，未复测该分支。
- macOS / Android 客户端：不涉及浏览器下载路径。

## 5. 自动化回归（`tools/download_probe.py`）

手工驱动的那套步骤已经固化成探针 `tools/download_probe.py`，跑在每个 PR 的 `drag` 作业里
（该作业构建前端并带 Chrome）。探针做的是同一件事，只是每一步从页面上读出来：

1. 用 `drag_probe.Core` 起一个隔离 core（`--no-capture --no-input --no-clipboard`），
   在临时目录里生成 8 MiB 的确定性测试文件；
2. 用 `/api/device` 里的局域网 IPv4 地址打开页面（明文 http，非安全上下文），因此
   `isSecureContext=false`、`showSaveFilePicker=undefined`，页面只能走 `blob`；
3. 过验证页 → 「远程本机」→ 快捷操作 → 「文件」→ 远端路径填测试目录 → 点该文件行的
   「下载」→ 等「已完成」与「成功 1」→ 用真实鼠标事件点「保存」；
4. 读 Chrome 下载目录里落盘的字节（大小 + sha256）与页面 `molink.diag.v1` 里的
   `download.start` / `download.progress` / `download.done` 行。

本机实跑（core 0.12.445 构建、`frontend/dist`，192.168.2.112 局域网地址）：

```
core ready  port=52889  input=none
viewer url  http://192.168.2.112:52889/
gate   isSecureContext=false showSaveFilePicker=undefined
gate   accepted the long-term code
panel  listed 1 file(s), pressing download on probe-download.bin
transfer  finished in 0.4s  summary=True
file   probe-download.bin 8388608 bytes sha256=361cbbca98544a189164578e9c945b99dd5b2908ce74c90113e7aadb1b83b2c7
browser download acceptance
  browser  isSecureContext=false showSaveFilePicker=false
  panel    1 file row(s), probe-download.bin listed
  transfer 8388608 bytes in 0.4s
  save     button=true summary=true
  file     saved=8388608 bytes sha256_match=true
  diag     download.start mode=blob download.progress x2 download.done wrote=8388608
  log      download.start: mode=blob name=probe-download.bin size=8388608
  log      download.progress: mode=blob bytes=262144 of 8388608
  log      download.progress: mode=blob bytes=8388608 of 8388608
  log      download.done: wrote=8388608 ms=263
PASS: the saved file matches the source and the page logged the blob sink
```

同一条命令加 `--bytes 67108864`（64 MiB）也是 PASS：2.0 s 传完，
`sha256=603691fc8aba35929192b74a925d50a5d1ad5de5ad949f4aa8164b9dce275b20`，
`download.progress x3`、`download.done wrote=67108864`。页面以局域网明文 http 打开，
不是安全上下文、没有 WebTransport API，所以走的是兼容 WebSocket；探针读宿主诊断日志
在摘要打印 `  transport websocket`（或 `webtransport`），JSON 增加顶层 `transport`
字段，判定要求载体已记录（缺失即 FAIL）；这个作业不加 `--require-webtransport`，它覆盖
的本来就是 WebSocket 路径。`--self-test` 用合成的判据做 19 项检查（安全上下文、未出现
保存按钮、短文件、哈希不符、sink 不是 blob、`wrote` 不符、无进度行、失败标志、缺失
载体，载体判定两向，以及续传模式的 6 项：宿主没被重启、没有 `download.resume` 行、
从 0 重下、宿主没记 `file.resume`、两边偏移不一致、重连不是用会话令牌认证），
在真机跑之前先跑。

### 宿主重启后的重连续传（`--restart-at`，0.12.470 起）

`--restart-at BYTES` 复用同一个页面：探针在页面自己的 `download.progress` 过了该偏移后
`stop()` 并用同一端口、同一配置目录重新 `start()` 宿主，页面既不刷新也不重新点下载；
判定要求四点同时成立——页面记下 `download.resume attempt=N offset=X`、重启后的宿主日志里
有 `session.auth ... method=resume ok=1`（用已存会话令牌而不是验证码）与
`file.resume id=.. offset=X`，且 X 与页面那个偏移逐字节相等；最后落盘文件的 sha256 与源
一致。悄悄从 0 重来即使哈希碰对也会因偏移不符判失败。该步骤接在 `drag` 作业的普通下载
之后（`--bytes 268435456 --restart-at 33554432 --timeout 150`），失败时报告与普通下载的
报告一起作为工件上传。

本机实跑（0.12.470 构建、`frontend/dist`，192.168.2.112 局域网地址，256 MiB 源文件）：

```
core ready  port=39613  input=none
viewer url  http://192.168.2.112:39613/
gate   isSecureContext=false showSaveFilePicker=undefined
gate   accepted the long-term code
panel  listed 1 file(s), pressing download on probe-download.bin
restart  stopping the host at received=37224448 bytes of 268435456
restart  host back on port 39613
transfer  finished in 9.4s  summary=True
file   probe-download.bin 268435456 bytes sha256=d6d32dcc9eda4600ffeea37676adb087816be94cf44a7569891260627e1fe2ac
  resume   host restarted at received=37224448 bytes; page download.resume offset=59244544 attempt=1; host file.resume offsets=[59244544] auth_method_resume=true
  log      download.start: mode=blob name=probe-download.bin size=268435456
  log      download.progress: mode=blob bytes=262144 of 268435456
  log      download.progress: mode=blob bytes=37224448 of 268435456
  log      download.resume: attempt=1 offset=59244544
  log      download.progress: mode=blob bytes=59506688 of 268435456
  log      download.progress: mode=blob bytes=96993280 of 268435456
  log      download.progress: mode=blob bytes=133693440 of 268435456
  log      download.progress: mode=blob bytes=170393600 of 268435456
  log      download.progress: mode=blob bytes=208142336 of 268435456
  log      download.progress: mode=blob bytes=244842496 of 268435456
  log      download.progress: mode=blob bytes=268435456 of 268435456
  log      download.done: wrote=268435456 ms=9440
PASS: the restarted host resumed at offset 59244544, the saved file matches the source and the page logged the blob sink
```

另一轮同参数、带 `--keep` 跑的宿主日志（该轮探针报告的偏移是 73924608，新会话 `KQY-4B5-9Q9`）：

```
session.auth peer=::ffff:192.168.2.112 method=resume ok=1 locked=0 :: hello accepted
file.request peer=::ffff:192.168.2.112 session_id=KQY-4B5-9Q9 path=.../source/probe-download.bin
file.resume id=1 offset=73924608 session_id=KQY-4B5-9Q9
```

鉴于是无头 Chrome + 临时下载目录，探针只覆盖 `blob` 这一路（`fs` 要安全上下文与系统
选择框，`chunk` 要桌面客户端里的本地 core）。这两路的落盘与续传分别由
`download-save.test.mjs` / `download-resume.test.mjs` 与 `quic_probe.py --file-resume-mib`
覆盖。

