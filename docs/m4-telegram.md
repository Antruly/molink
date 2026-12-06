# Telegram 访问请求通知（M4 第一切片）

把「有人请求连接这台电脑」推到手机上的 Telegram，是 M4 里通知通道的第一块。
本切片只做**出站**通知：宿主收到无口令连接请求时发一条纯文本消息；批准/拒绝仍在桌面端完成。

## 1. 配置

Bot token 只从环境变量读取，**不落盘**（`settings` 文件会交给本机网页读取，
token 放进去等于交给任何能打开设置页的页面）。运行 core 的进程带上：

| 变量 | 必填 | 说明 |
| --- | --- | --- |
| `MOLINK_TELEGRAM_BOT_TOKEN` | 是 | `@BotFather` 给的 token，日志里只出现 `123456:***` |
| `MOLINK_TELEGRAM_CHAT_ID` | 是 | 接收消息的 chat id（`@userinfobot` 可查自己的 id） |
| `MOLINK_TELEGRAM_API_BASE` | 否 | 默认 `https://api.telegram.org`；探针用本地假 Bot API 替换 |
| `MOLINK_TELEGRAM_EVENTS` | 否 | 默认 `access_request`；未知事件名忽略，不会“看起来订阅了” |

两个必填项缺一个、或事件列表里没有已知事件，功能保持关闭，启动时打一行原因：

```
molink: telegram alerts off: MOLINK_TELEGRAM_BOT_TOKEN and MOLINK_TELEGRAM_CHAT_ID must both be set
```

配置齐全时启动行只打印掩码后的 bot id：

```
molink: telegram access alerts to chat 424242 via bot 123456:***
```

## 2. 行为

- 通知线程每秒看一次待批准请求表（`access_request_registry`），**不进入批准路径**：
  Telegram 断网或超时都不会拖慢桌面弹窗，桌面上先点了批准就只是少一条消息。
- 每个待批准请求只发一次；重复的 `request-access` 复用同一个 id，不会再发。
  发送失败最多重试 3 次（4 s / 8 s 退避），用尽后记一行 `telegram.notify ... gave up`。
- 请求被批准、拒绝或替换后条目即被遗忘，长期运行不会积累状态。
- 消息是纯文本，不含画面、剪贴板或验证码：

  ```
  有人请求连接「zwy-unbuntu26」
  名称：探针手机
  来源：::ffff:127.0.0.1
  客户端：probe-client
  请在桌面端批准或拒绝。
  ```

- 诊断日志每次投递一行，字段只有 id / peer / chat / http status / 耗时：

  ```
  2026-12-06T21:19:57.037+08:00 INFO telegram.notify id=1 peer=::ffff:127.0.0.1 chat=424242 status=200 ms=4 :: alert sent
  ```

## 3. 验证

平台无关单测（配置解析、消息与 JSON 转义、Bot API 应答解析、去重/退避状态机）：

```
ctest --test-dir build -R "^telegram$" --output-on-failure
```

端到端探针：本地假 Bot API 记录真实 core 发出的 `sendMessage`，不需要真 token，
也不访问外网：

```
python3 tools/telegram_probe.py --core build/molink-core --workdir /tmp/tg-probe
```

探针覆盖：启动行掩码、`/bot<token>/sendMessage` 路径、chat id、请求者/来源/客户端字段、
同一请求只发一次、第二个请求者单独一条、批准后不再补发、`telegram.notify` 日志，
以及 core 日志与诊断日志里都不出现完整 token。

## 4. 未包含（后续切片）

- 绑定流程：设置页生成一次性绑定码，用户在 Telegram 里发给 bot 完成 chat 绑定，
  不再需要手填 chat id。
- 消息里的「允许 / 拒绝」按钮与一次性 nonce：需要入站 `getUpdates` 轮询，
  批准动作要走回主事件循环，避免在通知线程里直接改会话状态。
- 会话事件（断开、认证失败、被踢）与发布完成通知。
