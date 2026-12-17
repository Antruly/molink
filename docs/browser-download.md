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
这条由 0.12.264 的「重连后等会话认证再续传」覆盖，本次没有单独复测。

## 4. 未覆盖

- 原始报告里的 Windows 宿主（浏览器在另一台 Linux 主控端上）：本机没有那台机器的现场，
  未验证；本次只证明协议与前端在当前 main 上按 2 GB 目标可用。
- `fs`（File System Access）分支：需要 `https` 或 `localhost`，本次特意走局域网 http
  以复现用户环境，未复测该分支。
- 下载中断（连接被掐、不刷新）后的自动续传：未单独计时。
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
`download.progress x3`、`download.done wrote=67108864`。`--self-test` 用合成的判据做
9 项检查（安全上下文、未出现保存按钮、短文件、哈希不符、sink 不是 blob、`wrote` 不符、
无进度行、失败标志），在真机跑之前先跑。

鉴于是无头 Chrome + 临时下载目录，探针只覆盖 `blob` 这一路（`fs` 要安全上下文与系统
选择框，`chunk` 要桌面客户端里的本地 core）。这两路的落盘与续传分别由
`download-save.test.mjs` / `download-resume.test.mjs` 与 `quic_probe.py --file-resume-mib`
覆盖。

