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

## 顺带修掉的探针缺陷

旧探针上传时把所有 chunk 一次发完，忽略宿主的确认窗口。宿主只接受距离已确认位置
`kMaxAheadBytes`（16 个 256 KiB chunk，4 MiB）以内的数据，超出的回 `file-nack` 丢弃，
于是**约 1 GiB 起必然卡死**（1 GiB 失败、512 MiB 通过），表现为 `TimeoutError` 而不是
文件通道的问题。现在探针按 `file-ack` 推进、窗口满就等确认，`--file-mib 1024/2048`
都能通过；这条也是给后续任何「大文件下载失败」报告的第一道判别：先在核心侧跑一次
`--file-mib 2048`，通了就去看浏览器保存分支。
