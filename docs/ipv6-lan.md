# IPv6 局域网直连

拓扑：viewer（另一台机器）──IPv6──► host 的 core 监听 `::`（双栈，同一端口也服务 `127.0.0.1`）。

core 默认 `--host ::`，一个 socket 同时接受 IPv6 与 IPv4，无需额外 `--allow-remote` 才能监听。
本机自检：`python3 tools/ipv6_lan_probe.py --core build/molink-core --workdir /tmp/lan6`
（期望 `ipv6 ok`、`ipv4 ok` 两行）。

每行结尾是探针这次真正收到的画面，不是只握手：`frames=` 是带瓦片的帧数，`bytes=` 是这些帧的
总字节数，之后是屏幕尺寸、编码和首帧是否关键帧、瓦片网格。会话里主机对“屏幕没变”的回包是
0 瓦片的帧（协议里就有），所以探针只统计 `tile_count > 0` 的帧，`--media-seconds`（默认 4 s）
内一帧都没有就判失败——握手成功但推不出画面的情况不会再被算成通过。

再加一次真正的局域网路径（非 loopback 源地址）：
`python3 tools/ipv6_lan_probe.py --core build/molink-core --workdir /tmp/lan6 \
    --lan-host auto --port 40981`
（期望再多一行 `lan ok ws://[240e:…]:40981/ws/session`，以及 `lan peer:` 摘出 core 自己
记下的对端地址）。`--lan-host auto` 取本机第一个非 deprecated 的全局 IPv6；也可以直接
给字面量。该模式下探针只在临时 workdir 的 `settings` 里写 `allow_remote_access=1` 并加
`--allow-remote`，不动 `~/.config/molink`。没有全局 IPv6 时探针以 1 退出。

0.12.189 在本机（全局地址 `240e:370:502:43c1::f3e`）的实测输出，退出码 0：

```
core: moLink Core 0.12.189 listening on [::]:41071
health: version=0.12.189 status=ok
ipv6 ok  ws://[::1]:41071/ws/session channels=audio,chat,clipboard,files,input,terminal,video frames=3 bytes=2765664 640x360 bgra key=1 tile=128x128
ipv4 ok  ws://127.0.0.1:41071/ws/session channels=audio,chat,clipboard,files,input,terminal,video frames=3 bytes=2765664 640x360 bgra key=1 tile=128x128
lan ok  ws://[240e:370:502:43c1::f3e]:41071/ws/session channels=audio,chat,clipboard,files,input,terminal,video frames=3 bytes=2765664 640x360 bgra key=1 tile=128x128
lan peer: 2026-12-09 19:54:24.465 [INFO ] [WEBSOCKET] WS 升级成功 /ws/session (240e:370:502:43c1::f3e)  (uvcpp_web_app.cpp:1735)
```

三个地址族收到的是同一份 640×360 合成画面（`--no-capture` 的测试帧），帧数、字节数和瓦片
网格完全一致，说明 IPv6、IPv4 和全局地址走的是同一条编码/打包链路，而不是局域网那次退回了
别的路径。真机有屏幕时这里会显示实际的屏幕尺寸和编码（`h264`、`av1` 等）。

`/api/device` 只对 loopback 放行，但回给本机的 session token 不是按对端绑定的：探针拿它
连局域网地址同样能握手成功。远程真机第一次连还是要验证码。

## 点对点（ICE）直连

局域网发现之外，两台都装 moLink 的机器还会通过目录服务器交换 ICE 候选，走一对 UDP
打洞。这条路径现在用**一个双栈 socket**：同一个 UDP 端口上同时广告 IPv4 地址
（`192.168.2.112:54321`）和可拨的 IPv6 地址（`240e:…:54321`），两端谁先通就用谁，
不需要为 v6 单独开监听、单独的防火墙规则或第二次打洞。

- IPv6 候选不要 STUN：两端都有全局 IPv6 时，host 候选直接互通，`p2p.path=direct_ipv6`；
- IPv4 对端仍然可用：v4 目标在双栈 socket 上按 `::ffff:a.b.c.d` 发送，对端看到的源地址
  还是它认识的 v4 地址，日志仍是 `p2p.path=direct_ipv4`；
- 没有可用 IPv6 的机器（内核关了 v6、只有 `fe80::`）行为不变：候选里只有 v4，
  socket 退回 `AF_INET`。

宿主 stderr 与 `MOLINK_P2P_LOG` 里能看到选中的那一条：

```
p2p: p2p.path=direct_ipv6 remote=240e:370:502:43c1::f3e:54321
```

回环地址不参与（libjuice 会过滤 loopback 和 `fe80::`），所以两台机器在同一台手机上
自连也不会选出 `::1`。

## 另一台机器直连

1. host 取全局 IPv6（不是 `fe80::`）：`ip -6 addr show scope global`。
2. host 打开远程访问：设置 `allow_remote_access`，或命令行 `--allow-remote`。
3. URL 用方括号包裹字面量，并带 host 上显示的验证码：
   `ws://[240e:…:21fc]:40971/ws/session?token=<验证码>`，页面入口 `http://[240e:…:21fc]:40971/`。
4. `/api/device` 与 `client_token` 只对 loopback 有效；验证码才是远程可用的凭据，
   拿 `client_token` 连 `/ws/session` 会得到 `host_locked`。

## 常见失败

- **连不上 / `No route to host`**：防火墙未放行 40971。`nft list ruleset`、`ufw status`；
  IPv6 需单独规则，IPv4 的放行不覆盖它。
- **能 ping6 但 TCP 不通**：`fe80::` 链路本地地址必须带 `%eth0` 且不可跨网段；用全局地址，
  或检查邻居发现（NDP）。
- **握手偶发卡住**：RA 的 MTU 偏小或路径 MTU 黑洞。`ping6 -s 1400 <addr>` 验证；RA MTU
  保持 ≥1280，并确保路由返回 ICMPv6 Packet Too Big。
- **`address family not supported`**：host 内核关了 IPv6，`net.ipv6.conf.all.disable_ipv6` 应为 0。
