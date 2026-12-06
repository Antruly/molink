# Telegram 访问请求通知与审批（M4）

把「有人请求连接这台电脑」推到手机上的 Telegram，并允许在同一个 chat 里直接回复
`/approve <编号>` 或 `/deny <编号>` 完成审批。桌面端弹窗仍然是并行的入口，两边
先到的决定生效。订阅 `session_event` 后，已认证会话断开和失败登录也会推送（见 §2.2）。

## 1. 配置

Bot token 只从环境变量读取，**不落盘**（`settings` 文件会交给本机网页读取，
token 放进去等于交给任何能打开设置页的页面）。运行 core 的进程带上：

| 变量 | 必填 | 说明 |
| --- | --- | --- |
| `MOLINK_TELEGRAM_BOT_TOKEN` | 是 | `@BotFather` 给的 token，日志里只出现 `123456:***` |
| `MOLINK_TELEGRAM_CHAT_ID` | 是 | 接收消息的 chat id（`@userinfobot` 可查自己的 id） |
| `MOLINK_TELEGRAM_API_BASE` | 否 | 默认 `https://api.telegram.org`；探针用本地假 Bot API 替换 |
| `MOLINK_TELEGRAM_EVENTS` | 否 | 默认 `access_request`；可写 `access_request,session_event`，未知事件名忽略，不会“看起来订阅了” |

两个必填项缺一个、或事件列表里没有已知事件，功能保持关闭，启动时打一行原因：

```
molink: telegram alerts off: MOLINK_TELEGRAM_BOT_TOKEN and MOLINK_TELEGRAM_CHAT_ID must both be set
```

配置齐全时启动行只打印掩码后的 bot id：

```
molink: telegram alerts to chat 424242 via bot 123456:*** (events: access_request,session_event)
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
  编号：3
  回复 /approve 3 允许，或 /deny 3 拒绝；也可在桌面端处理。
  ```

- 诊断日志每次投递一行，字段只有 id / peer / chat / http status / 耗时：

  ```
  2026-12-06T21:19:57.037+08:00 INFO telegram.notify id=1 peer=::ffff:127.0.0.1 chat=424242 status=200 ms=4 :: alert sent
  ```

### 2.1 在 Telegram 里审批

通知线程每 3 秒用短轮询（`getUpdates?timeout=0`）取一次命令，和发通知共用一条线程，
不会因为长轮询把告警压后：

- 只接受 `MOLINK_TELEGRAM_CHAT_ID` 那个 chat 的文本命令；其他 chat、频道、转发和
  普通聊天内容一律计数后丢弃，不回复。
- 命令格式 `/approve <编号>`、`/deny <编号>`，兼容客户端自动补的
  `/approve@botname`，大小写不敏感；编号必须是十进制正整数，解析不出来的命令忽略。
- 批准/拒绝通过 `app.post()` **回到主事件循环**执行：会话注册表的回调要写
  transport，不能在通知线程里改会话状态。循环两秒内没有回应（正在停机）则按失效处理。
- 每条命令回一条确认：`已允许连接请求 #3。`、`已拒绝连接请求 #3。` 或
  `请求 #3 已不存在或已被处理。`；日志写 `telegram.command`，字段为 id / chat / result。
- 重启后 Bot API 可能补发停机期间排队的消息；早于启动前 120 秒的消息按过期丢弃，
  避免用旧命令误批新会话。
- 一次性凭据是「编号 + 绑定的 chat」：编号在请求被批准、拒绝或替换后立即失效，
  别的 chat 拿到编号也批不动。真正的点击按钮与短时 nonce 留到后续切片。

### 2.2 会话事件

订阅里加上 `session_event` 后，通知线程每分钟的同一轮 tick 里会先取会话事件队列
（每 tick 最多 4 条），再轮询访问请求；队列由会话线程填充，发布只加锁入队，
不等待网络，Telegram 故障不会进入会话路径。队列上限 32 条，满了丢最旧的。

- **失败登录**（`auth_failed`）：hello 的验证码、会话令牌或两步验证码被拒绝时推送。
  锁定状态和不被接受的会话令牌不算失败（凭据没有真正校验），不推送。
  同一来源 60 秒内只推一条，避免脚本爆破把手机刷屏。
- **会话断开**（`closed`）：只有**已认证**且存活 ≥5 秒的会话才推送；探针、重连抖动、
  未认证就被拒绝的连接都不推送。`/deny` 掉的请求不会产生断开消息。
- 消息只有宿主名、来源地址、客户端名、时长和关闭原因，不含画面、剪贴板、验证码。
- 每条投递写一行 `telegram.event`，事件名作动作（`auth_failed` / `closed`），
  字段为 peer / chat / status / ms；发送失败只记一次，不重试（事件过时即失去意义）。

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
以及 core 日志与诊断日志里都不出现完整 token。入站部分用假 `getUpdates` 验证：
其他 chat 的命令不改状态；绑定 chat 的 `/approve <编号>` 让对应 viewer 收到 welcome，
并回一条「已允许」；过期编号回「已不存在」；`telegram.command` 日志齐全。
会话事件部分：错误验证码产生一条「登录尝试失败」；三个已认证 viewer 断开各产生一条
「会话已断开」（含来源与时长）；被拒绝的第四个 viewer 不产生断开消息；
`telegram.event` 日志计数与事件类型对得上。

## 4. 未包含（后续切片）

- 绑定流程：设置页生成一次性绑定码，用户在 Telegram 里发给 bot 完成 chat 绑定，
  不再需要手填 chat id。
- 消息里的「允许 / 拒绝」内联按钮与短时 nonce：当前入口是文本命令 + 绑定 chat，
  点击按钮还需要 callback_query 处理与按钮失效逻辑。
- 被踢（kick）与发布完成通知：`closed` 事件会把关闭原因原样带出，等 kick 功能落地
  后自然覆盖；发布完成属于 CI 侧事件。
