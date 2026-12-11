# 大文件下载验收（2 GiB）

Issue #91 报告「Web 端上传正常、从远端下载回本地有问题」。三分支的日志与失败保留
（`download.mode=fs|blob|chunk`、`download.chunk-error … wrote=…`）已在
`frontend/src/lib/download-state.ts` 落地，缺的是**核心侧 2 GB 能不能搬完**这条基线：
没有它，浏览器侧的症状无法判断是协议/宿主的问题还是保存分支的问题。

`tools/quic_probe.py` 的 `--file-mib` 就是这条基线：内容由种子生成，**不整块进内存**，
所以 2 GiB 的文件通道验收不需要 2 GiB 缓冲区，也不需要临时准备大文件。

## 命令

```sh
python3 tools/quic_probe.py --core build/molink-core \
    --workdir /tmp/qp-2g --file-mib 2048 --file-progress-mib 512 \
    --reconnect-samples 0
```

`--file-mib` 默认 1（旧行为不变）；`--file-progress-mib` 每收到这么多 MiB 打一行进度，
`--concurrent-file-mib` 仍然只作用于视频并发那一档，两者互不覆盖。

## 原始输出（0.12.255，本机 loopback QUIC）

```text
sha256 (source)   15fe702b10a6c9091cc1b977b8467eb86666cb1dd1866a13cf47a6d054af4b6c
ok: /api/transports advertises quic on 127.0.0.1:34600
ok: host ready on 41924 (quic 34600, http3 53373)
ok: browse listed 2 entries
upload 512/2048 MiB (58 MiB/s)
upload 1024/2048 MiB (56 MiB/s)
upload 1536/2048 MiB (55 MiB/s)
upload 2048/2048 MiB (55 MiB/s)
ok: upload stored probe.bin (2147483648 bytes, sha256 15fe702b10a6c909…)
download 512/2048 MiB (35 MiB/s)
download 1024/2048 MiB (34 MiB/s)
download 1536/2048 MiB (34 MiB/s)
download 2048/2048 MiB (34 MiB/s)
ok: download reassembled 2147483648 bytes in 60.6 s (33.8 MiB/s)
sha256 (host copy) 15fe702b10a6c9091cc1b977b8467eb86666cb1dd1866a13cf47a6d054af4b6c
sha256 (download)  15fe702b10a6c9091cc1b977b8467eb86666cb1dd1866a13cf47a6d054af4b6c
sha256 (received) 15fe702b10a6c9091cc1b977b8467eb86666cb1dd1866a13cf47a6d054af4b6c
--- session transport lines ---
session transport=quic path=direct protocol=quic
session transport=ws path=direct protocol=websocket
quic probe: PASS
```

源、宿主副本、下载流三份 sha256 一致；上传 55 MiB/s、下载 33.8 MiB/s，全程无
`file-nack`、无超时。结论：**2 GiB 文件通道在宿主侧是通的**，Issue #91 的失败点
在浏览器保存分支（FS Access 选择器 / Blob 内存 / 本地 core 的 chunk 写盘），不在协议。

## 浏览器保存分支（0.12.258）

核心侧基线打通之后，剩下的就是浏览器这一端。这次在本机 loopback 上用真 Chrome
把两条路都走了一遍（宿主与浏览器同一台机器，只为隔离保存分支，不测网络）：

1. **文件会话活不过 12 秒**（本次修复）。文件页的连接意图是 `files`，没有画面可等；
   welcome 到达时 `armFirstFrameWatchdog()` 对非桌面意图直接 `return`，手握手那一半的
   12 秒计时器没被撤掉，于是会话刚连上就被自己以 `connect watchdog` 关掉：

   ```text
   session.open  intent=files session_id=6RZ-VGS-Y83
   session.close session_id=6RZ-VGS-Y83 close_code=1000 reason="connect watchdog" ms=11998
   ```

   现在 welcome 一律先撤手握手计时器，只有桌面会话才挂「等一帧」。改动
   `frontend/src/lib/connect-watchdog.ts`（`noteWelcome(expectFrame)`）与
   `frontend/src/lib/client.ts`，用例在 `frontend/tests/connect-watchdog.test.mjs`：
   去掉 `disarmHandshake()` 那一行，`a file/chat session retires the handshake deadline`
   立刻变红（418 通过 / 3 失败），改回来 421 全绿。

2. **保存分支**：自动化只能点得动局域网明文页这一条（局域网地址不是安全上下文，
   FS Access 不可用，走「接收完再点保存」的 Blob 分支）；`127.0.0.1` 页面是安全上下文，
   `showSaveFilePicker()` 存在，但那是一条系统对话框，本次没有自动化点击。

   | 页面来源 | 安全上下文 | 保存分支 | 结果 |
   | --- | --- | --- | --- |
   | `http://192.168.2.112:28918` | 否（局域网明文） | 按钮 → Blob | 512 MiB、2 GiB 均完成并核对 sha256 |
   | `http://127.0.0.1:28918` | 是 | `showSaveFilePicker` | 仅确认存在，未点击 |

   局域网明文页面的证据（同一会话 `XHD-2TW-Y2N`，21:03:40 打开，21:07:28 仍
   `open_sessions=1`）：

   ```text
   file.send id=1 bytes=536870912  name=probe-512.bin session_id=XHD-2TW-Y2N
   file.send id=2 bytes=2147483648 name=probe-2g.bin  session_id=XHD-2TW-Y2N
   ```

   保存到 `~/下载` 之外的自定目录后逐字节核对：

   ```text
   33a04c36d5292868c95764e2cbba7fc03fa546bc7fee71c991868ad0e23f196d  probe-512.bin（源与下载一致）
   12bd52083b77a7efbaeeaf30ea5411feb0ca4311c38a1493f6123d75b94bd204  probe-2g.bin（源与下载一致）
   ```

   结论：Issue #91 报告的「上传正常、传回来不行」，在浏览器侧至少有一半是
   `files` 会话被 watchdog 掐死；修掉之后 2 GiB 在局域网明文页（Blob 分支）能完整
   落地且 sha256 一致。真机 Windows 宿主 + 另一台电脑的浏览器后来补测通过，
   见「跨机验收」一节；断点续传已在协议级补上验收，见下一节。

## 断点续传（`.molink.part` 重连）

页面把收到的字节写进 `<目标>.molink.part`，重建会话后按已收字节请求
`pull {id, offset}`；宿主侧 `file_transfer::pull_impl` 只在 offset 与已发位置不同时
seek，并记一条 `file.resume`。这条链路此前只有单元测试（`test_download_pull_offset`），
没有跨会话的端到端验收。

`tools/quic_probe.py` 新增 `--file-resume-mib N`：上传后先正常下载一遍，然后从 0 拉到
N MiB 就关掉会话，再用第一个 welcome 的 resume token 新开一个会话，从同一字节把余下
部分拉完。两段共用一个 SHA-256（必须等于源文件），宿主自己的 `file.resume offset=`
日志必须点名同一个字节——「悄悄从 0 重来」不会因为最终摘要正确而蒙混过关。
`Functional` 工作流新增 `Download resume acceptance` 步骤跑
`--file-mib 32 --file-resume-mib 8`。

本机核心是无 TLS 构建，QUIC 探针停在 SKIP，所以本机用同一个 `pull_download_range`
在宿主自己的 `/ws/session`（页面实际走的那条传输）上复验：

```text
ok: host ready on 33946
sha256 (source)   f1887d34db8a007773dcad551cc65bf8b244e81ee1f79a6ffe6bf4baee81a849
ok: welcome session_token=d284b3cb… channels={'files': True, ...}
ok: upload stored probe.bin (33554432 bytes, sha256 f1887d34db8a0077…)
ok: download reassembled 33554432 bytes in 0.7 s (43.9 MiB/s)
sha256 (one-shot) f1887d34db8a007773dcad551cc65bf8b244e81ee1f79a6ffe6bf4baee81a849
ok: phase one pulled 8388608 of 33554432 bytes, then the session closes
ok: phase two pulled 33554432 of 33554432 bytes
sha256 (resumed)  f1887d34db8a007773dcad551cc65bf8b244e81ee1f79a6ffe6bf4baee81a849
file.resume lines:
  file.resume id=1 offset=8388608 session_id=Q7F-MZ4-ZTK
WS RESUME PASS
```

第二个会话走 resume token 鉴权，字节从 8388608 起逐块对照源文件校验，拼起来的摘要
与源一致。浏览器端当时未自动化：`.molink.part` 的落盘由本地 core 的 chunk 写完成，
页面在 `waitingLive` 轮询里重发 `pull {offset}`；这一段后来用真 Chrome 做了真机验收，
见下一节。

## 浏览器端断点续传（0.12.261）

浏览器里的 `chunk` 分支此前还有一处会话恢复缺陷：socket 掉线后客户端只做**三次**
快速重连（0 秒、1 秒、1 秒），都失败就等一分钟；而最后一次尝试留下的握手看门狗
在 12 秒后自行到期，把整条会话改成终止错误（`主机 12 秒没有响应`）。于是主机重启
三秒这种小故障也会让已收到一半的文件永远停在 `.molink.part`：

```text
ws.close code=1006
ws.retry attempt=3 delayMs=1000
ws.retry "quick retries exhausted" nextMs=60000
connect.failed 主机 12 秒没有响应…        ← 12 秒后，下载不再恢复
```

两处改动（`frontend/src/lib/connect-retry.ts` 与 `client.ts`）：

- 快速重连改成退避阶梯 `0/1/2/5/8/12 秒`（合计 28 秒，落在文件面板 30 秒 stall
  重新计时之前），主机重启后能自己接上；
- socket 关闭时清掉握手看门狗；每次 `openSocket()` 会重新起算，避免一次失败尝试
  留下的计时器在后台把会话判死。

真机验收（本机 Linux，真 Chrome；页面由 viewer core 提供，宿主 core 在另一个端口，
两者之间隔一个可切断的 TCP 中继，模拟宿主宕机；走的就是浏览器 `chunk` 写盘分支）：

```text
session.open  intent=files session_id=HH9-229-Y44
file.request  path=…/src/probe.bin
# 收到 19-28 MiB 时杀掉宿主 core，三秒后重启
ws.open      attempt=3            ← 页面自动重连，没有人工点重试
session.welcome proto=websocket path=direct
session.open  intent=files session_id=N7E-474-5CV
file.request  path=…/src/probe.bin
file.resume   id=1 offset=28049408 session_id=N7E-474-5CV
```

续传完成后：

```text
536870912  dst/probe.bin
a58ee122c3a81943a98fc8cef7849fcba68cbd2a8d29ce3b894e5578205a864f  dst/probe.bin
a58ee122c3a81943a98fc8cef7849fcba68cbd2a8d29ce3b894e5578205a864f  src/probe.bin
成功 1 · 失败 0 · 取消 0
```

宿主在**新会话**里按 `offset=28049408` 从同一字节继续，最终 512 MiB 文件的摘要与源
一致；`.molink.part` 在续传完成后改名为目标文件。跨机（Windows 宿主 → Linux 浏览器）
的普通下载已验收通过；同一场景下宿主重启后的 Blob 分支续传仍会卡住，见下一节与 #568。

## 跨机验收（Windows 宿主 → 另一台电脑的浏览器，0.12.261）

前面的浏览器验收两端都在同一台 Linux 上（viewer core 与宿主 core 只隔一个可切断的
TCP 中继）。这次把宿主换成 Windows 10 虚拟机，浏览器留在 Linux 机器上，两端真的隔着
虚拟网络：

- 宿主：Windows 10（dockur 容器，KVM），core 0.12.258，设备 `DOCKERW-C3PC1JK`；
  虚拟机只转发 3389，宿主内 `netsh interface portproxy` 把 3389 指到 core 的 40701。
- 浏览器：Linux 上的 Chrome，页面由本机 viewer core 0.12.261 提供；为走到 Blob
  保存分支，用局域网地址 `http://192.168.2.112:28918`（非安全上下文）。

文件 `probe-256m.bin` 由 `fsutil file createnew` 在宿主上生成（256 MiB 零字节），
宿主的 `certutil -hashfile` 与本机下载后的 `sha256sum` 逐字节一致：

```text
download.start mode=blob name=probe-256m.bin size=268435456
download.progress mode=blob bytes=268435456 of 268435456
download.done wrote=268435456 ms=2332
```

```text
a6d72ac7690f53be6ae46ba88506bd97302a093f7108472bd9efc3cefda06484  C:\molinkprobe\probe-256m.bin
a6d72ac7690f53be6ae46ba88506bd97302a093f7108472bd9efc3cefda06484  dl-win/probe-256m.bin（268435456 字节）
```

512 MiB 同样在 3.96 s 内完成，点「保存」后落盘。Issue #91 的「从远端下载到浏览器
不可用」在 Windows 宿主 + 另一台电脑浏览器这条真实组合上不再复现。

同一组合下再测宿主重启：2 GiB 文件下到 411 MiB 时杀掉宿主 core，4 秒后重启。
页面按 0/1/2/5/8/12 秒阶梯重连，第二次尝试收到 welcome，但之后不再有进度，
25 秒后以 `reason=stall` 失败：

```text
ws.close code=1006
ws.retry attempt=1 delayMs=0
ws.open attempt=1
ws.close code=1006
ws.retry attempt=2 delayMs=1000
ws.open attempt=2
session.welcome DOCKERW-C3PC1JK version=0.12.258 transport=websocket
download.failed reason=stall wrote=490995712
```

也就是说：跨机重连本身成立，但 Blob 分支没有像 chunk 分支那样从 `received` 继续；
这是 0.12.261 没覆盖到的分支，已单独记在 #568。

## 顺带修掉的探针缺陷

旧探针上传时把所有 chunk 一次发完，忽略宿主的确认窗口。宿主只接受距离已确认位置
`kMaxAheadBytes`（16 个 256 KiB chunk，4 MiB）以内的数据，超出的回 `file-nack` 丢弃，
于是**约 1 GiB 起必然卡死**（1 GiB 失败、512 MiB 通过），表现为 `TimeoutError` 而不是
文件通道的问题。现在探针按 `file-ack` 推进、窗口满就等确认，`--file-mib 1024/2048`
都能通过；这条也是给后续任何「大文件下载失败」报告的第一道判别：先在核心侧跑一次
`--file-mib 2048`，通了就去看浏览器保存分支。
