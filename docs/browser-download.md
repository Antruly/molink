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

## 5. 下次要看的东西

这次是手工驱动的浏览器验收，没有进 CI。若要防回归，值得把上面的步骤固化成探针：
起隔离 core → 无头 Chrome 打开局域网地址 → 登录 → 打开文件页 → 点下载 → 点保存 →
比对 sha256。判据取本轮数字（2 GB、约 40 MB/s、哈希一致、`成功 1 · 失败 0`）。
