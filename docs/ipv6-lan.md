# IPv6 局域网直连

拓扑：viewer（另一台机器）──IPv6──► host 的 core 监听 `::`（双栈，同一端口也服务 `127.0.0.1`）。

core 默认 `--host ::`，一个 socket 同时接受 IPv6 与 IPv4，无需额外 `--allow-remote` 才能监听。
本机自检：`python3 tools/ipv6_lan_probe.py --core build/molink-core --workdir /tmp/lan6`
（期望 `ipv6 ok`、`ipv4 ok` 两行）。

再加一次真正的局域网路径（非 loopback 源地址）：
`python3 tools/ipv6_lan_probe.py --core build/molink-core --workdir /tmp/lan6 \
    --lan-host auto --port 40981`
（期望再多一行 `lan ok ws://[240e:…]:40981/ws/session`，以及 `lan peer:` 摘出 core 自己
记下的对端地址）。`--lan-host auto` 取本机第一个非 deprecated 的全局 IPv6；也可以直接
给字面量。该模式下探针只在临时 workdir 的 `settings` 里写 `allow_remote_access=1` 并加
`--allow-remote`，不动 `~/.config/molink`。没有全局 IPv6 时探针以 1 退出。

0.12.172 在本机（全局地址 `240e:370:502:43c1::f3e`）的实测输出，退出码 0：

```
core: moLink Core 0.12.172 listening on [::]:40981
health: version=0.12.172 status=ok
ipv6 ok  ws://[::1]:40981/ws/session channels=audio,chat,clipboard,files,input,terminal,video
ipv4 ok  ws://127.0.0.1:40981/ws/session channels=audio,chat,clipboard,files,input,terminal,video
lan ok  ws://[240e:370:502:43c1::f3e]:40981/ws/session channels=audio,chat,clipboard,files,input,terminal,video
lan peer: 2026-12-09 13:22:23.004 [INFO ] [WEBSOCKET] WS 升级成功 /ws/session (240e:370:502:43c1::f3e)  (uvcpp_web_app.cpp:1735)
```

`lan peer` 是 core 自己日志里的那一行：对端地址就是本机全局地址，说明这次握手没有退回
loopback，`::` 双栈监听同时接受 IPv4 与 IPv6 这一点也是同一次运行里验证的。

`/api/device` 只对 loopback 放行，但回给本机的 session token 不是按对端绑定的：探针拿它
连局域网地址同样能握手成功。远程真机第一次连还是要验证码。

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
