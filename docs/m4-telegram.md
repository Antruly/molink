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
| `MOLINK_TELEGRAM_CHAT_ID` | 否 | 接收消息的 chat id；不填则进入绑定流程（见 §2.4），也可以用它直接指定 |
| `MOLINK_TELEGRAM_API_BASE` | 否 | 默认 `https://api.telegram.org`；探针用本地假 Bot API 替换 |
| `MOLINK_TELEGRAM_EVENTS` | 否 | 默认 `access_request`；可写 `access_request,session_event,alert`，未知事件名忽略，不会“看起来订阅了” |

token 缺失、或事件列表里没有已知事件，功能保持关闭，启动时打一行原因：

```
molink: telegram alerts off: MOLINK_TELEGRAM_BOT_TOKEN is required (the chat id may be bound later with /bind)
```

chat 已定时启动行打印掩码后的 bot id：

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
  点按下方按钮，或回复 /approve 3 允许、/deny 3 拒绝；也可在桌面端处理。
  ```

  消息同时带一行内联按钮「允许 / 拒绝」，见 §2.2。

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
  别的 chat 拿到编号也批不动。按钮另有一次性 token，见 §2.2。

### 2.2 按钮审批

告警消息带一行内联键盘：`允许` / `拒绝`。按钮的 `callback_data` 是
`ap|<编号>|<nonce>` 或 `dn|<编号>|<nonce>`，nonce 为 16 位小写十六进制（64 位随机），
整串不超过 Telegram 的 64 字节限制。

- nonce 只对**投递成功**的告警登记：发送失败重试会换新 nonce，旧消息不存在。
- 登记项 10 分钟后过期；同一条告警只登记一份，重复投递不会叠加。
- 按下即消费，二次点击、伪造的 token、过期的 token 都不会批准任何请求。
- 请求被本地批准、拒绝或被同来源新请求替换后，登记项立即作废。
- 只处理 `MOLINK_TELEGRAM_CHAT_ID` 那个 chat 的按下；转发的消息保留键盘，
  但在别的 chat 按下只计数，不回复、不改状态。
- 有效按下走与文本命令相同的 `app.post()` 审批路径，然后：

  - `answerCallbackQuery` 回结果（`已允许连接请求 #3。` / `已拒绝…` / `已不存在或已被处理。`）；
    已失效的按下用 `show_alert` 弹窗，免得用户以为没点上；
  - `editMessageReplyMarkup` 把已决定消息的键盘清空，历史消息里的按钮不能再按。
- 每次按下写一行 `telegram.command`，字段为 id / chat / result，动作后追加 `via=button`：
  `result=ok` 表示已生效，`missing` 表示 token 已消费或已作废，`expired` 表示超过 10 分钟。

### 2.4 绑定 chat

没有 `MOLINK_TELEGRAM_CHAT_ID` 时，core 以绑定模式启动并生成一个六位码：

```
molink: telegram binding: send /bind 123456 to bot 123456:*** in a private chat
```

- 只在**私聊**里接受：群里输入同一个码只计数、不绑定，避免把审批按钮交给整个群。
- `/bind <六位码>`（客户端补的 `/bind@botname` 也认）与码一致才绑定；绑定后立刻持久化到
  `<配置目录>/telegram_chat`（0600，原子替换），重启时直接沿用，启动行注明
  `bound from the saved chat`。
- 绑定成功在 chat 里回一条确认，日志写 `telegram.bind ... :: bound`（`saved=yes/no`）。
- 码错不回复、只计数；连续 5 次错误后换新码并重新打印到启动日志，避免有人穷举六位数。
- 本地页面问 `GET /api/telegram/bind`（仅 loopback + loopback Host）拿到
  `{enabled, bound, chat_id, code, access_requests, session_events, alerts}`，后三项
  与启动行 `(events: ...)` 同源，设置页据此显示「已订阅事件」；`/api/stats.telegram`
  只给 `bound` 与 `binding`，不给码，因为远程会话令牌也能读 stats。
- 设置页「Telegram」页签就是这份接口的展示层：未启用（没读到 token）、等待绑定
  （显示六位码、可复制、附 `/bind` 用法）、已绑定（显示 chat id）三种状态；
  远程会话打开设置只会看到“仅限本机”，不会拿到码。
- 绑定前发生的会话事件没有目的地，直接计入 `events_dropped`，不会在绑定后补发。

### 2.5 会话事件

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

### 2.6 发布完成通知（CI 侧）

`Release Desktop` 在 `softprops/action-gh-release` 发布成功后调用
`tools/release_notify.py`，向绑定的 chat 推一条发布完成消息：版本号与渠道
（开发测试构建 / 正式版本）、release 页面链接，以及每个资产的下载链接
（`https://github.com/<repo>/releases/download/<tag>/<资产名>`）。

- 凭据来自仓库配置，不落盘：`MOLINK_TELEGRAM_BOT_TOKEN`（Actions secret）与
  `MOLINK_TELEGRAM_CHAT_ID`（Actions variable，和 core 的绑定 chat 保持一致）。
- 任一缺失时脚本打印 `release.notify skipped: ... is not set` 并退出 0，构建
  照常完成；Bot API 失败只记一行 `release.notify failed ... status=...`，步骤
  标为失败但不影响已经发布的 release（`continue-on-error: true`）。
- 成功日志一行 `release.notify tag=... chat=... bot=123456:*** assets=N channel=... status=200 ms=...`，
  token 不出现在任何日志里。
- 消息超过 Telegram 的 4096 字符上限时从尾部截断资产列表，写明 `…另有 N 个资产，见发布页`。
- 本地自测见 `tools/test-release-notify.py`（假 Bot API，覆盖缺 token/chat、
  资产链接、正式/测试渠道、HTTP 失败与截断）。

### 2.7 宿主告警：启动时端口被占

订阅里加上 `alert` 后，core 启动时 HTTP 端口已被占用的情况下会在退出前同步推一条
纯文本告警（`「主机名」启动失败 / 原因：端口 28418 已被占用… / 本次没有开始监听。`），
目标取 `MOLINK_TELEGRAM_CHAT_ID` 或之前 `/bind` 保存的 chat；未绑定 chat 时不发送，
`{"event":"busy"}` 启动行与退出码 1 保持不变。告警与 Stderr 一行
`molink: telegram alert sent: port 28418 busy (chat …)`（失败为 `telegram alert failed`）。
它不经过通知线程：进程马上退出，线程先停，再用一次同步 Bot API 调用送出。只订阅
`alert` 时通知线程不轮询访问请求（`access_request` 未订阅就不读命令与待批准表）。

### 2.8 宿主告警：服务停止

订阅里加上 `alert` 后，宿主在收到停止信号（SIGTERM / SIGINT）、父进程退出或正常关闭时，
会在退出前同步推一条纯文本告警（`「主机名」服务已停止 / 原因：收到停止信号 SIGTERM (15)。 /
宿主已退出，远程连接会随之断开。`），目标取绑定 chat（含运行期 `/bind` 绑定的 chat）。
未绑定 chat 时不发送；崩溃无法由进程自己上报，这条只覆盖进程还来得及送出的停止路径。

- 通知线程先停，再用一次同步 Bot API 调用送出，超时限制为 3 秒，Bot API 不可达时不会
  把关停拖延到默认的 10 秒。
- 告警成功后 Stderr 一行 `molink: telegram alert sent: shutdown (chat …)`，失败为
  `molink: telegram alert failed: …`；退出码不变。
- 原因按退出原因给出：`收到停止信号 SIGTERM (15)` / `收到停止信号 SIGINT (2)` /
  `父进程已退出` / `正常关闭`。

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
以及 core 日志与诊断日志里都不出现完整 token。`/api/stats` 的 `telegram` 块给出
`enabled`、`chat_id`、`access_requests` / `session_events` / `alerts` 订阅和与日志同源的计数器
（`sent`/`failed`/`commands`/`events_sent` 等），统计面板据此显示「已发送 · 失败」一行，
悬停文字在订阅列表后追加事件投递计数（事件已发/失败/丢弃，取 `events_sent`/`events_failed`/
`events_dropped`；老核省略这三个字段时只显示订阅，不补 0），
悬停列出已订阅的事件（访问请求、会话事件、宿主告警），与启动行 `(events: ...)` 同源；
探针回读该块并断言完整 token 不在其中。入站部分用假 `getUpdates` 验证：
其他 chat 的命令不改状态；绑定 chat 的 `/approve <编号>` 让对应 viewer 收到 welcome，
并回一条「已允许」；过期编号回「已不存在」；`telegram.command` 日志齐全。
会话事件部分：错误验证码产生一条「登录尝试失败」；三个已认证 viewer 断开各产生一条
「会话已断开」（含来源与时长）；被拒绝的第四个 viewer 不产生断开消息；
`telegram.event` 日志计数与事件类型对得上。
按钮部分：告警消息带 `reply_markup.inline_keyboard`，两个按钮的 `callback_data`
以 `ap|编号|` / `dn|编号|` 开头；别的 chat 按下不产生 `answerCallbackQuery`、
也不放行 viewer；绑定 chat 按下后收到 `answerCallbackQuery`（文本「已允许」）、
viewer 拿到 welcome、`editMessageReplyMarkup` 把同一消息的键盘清空；
再按一次同一按钮仍收到回答，但文本是「已不存在」，`show_alert=true`；
`telegram.command` 里能看到 `via=button` 的成功行与 `:: button` 的失效行。

绑定探针（不设 `MOLINK_TELEGRAM_CHAT_ID`，从启动日志取码）：

```
python3 tools/telegram_bind_probe.py --core build/molink-core --workdir /tmp/tg-bind
```

覆盖：启动行带六位码与掩码 bot id、`GET /api/telegram/bind` 给 `{enabled:true,bound:false,code}`、
错误码不绑定且写 `telegram.bind ... :: wrong code`、群里的正确码不绑定、私聊正确码绑定并回确认、
`/api/telegram/bind` 变为 `{bound:true,chat_id,code:""}`、`telegram_chat` 内容与 0600 权限、
重启后不带环境 chat id 仍以保存的 chat 启动、`bound from the saved chat` 行、日志无完整 token。

端口被占告警探针（占住端口后启动 core，检查同步告警与退出行为）：

```
python3 tools/telegram_port_alert_probe.py --core build/molink-core --workdir /tmp/tg-port
```

覆盖：退出码 1 与 `{"event":"busy","port":N}`、恰好一条 `sendMessage` 到配置 chat、
文本含端口与「已被占用」、Stderr 的 `telegram alert sent` 行、启动行 `(events: alert)`、
日志无完整 token，以及未订阅 `alert` 时冲突不发消息。

服务停止告警探针（起真实 core，等 `/healthz` 通过后发 SIGTERM，检查停止告警）：

```
python3 tools/telegram_shutdown_alert_probe.py --core build/molink-core --workdir /tmp/tg-shutdown
```

覆盖：SIGTERM 后退出码 0、启动行 `(events: alert)`、恰好一条 `sendMessage` 到配置 chat、
文本含「服务已停止」与「收到停止信号 SIGTERM (15)」、Stderr 的
`telegram alert sent: shutdown (chat …)` 行、日志无完整 token；未订阅 `alert` 时停止不发
消息，只订阅 `alert` 但尚未绑定 chat 的宿主也不发消息（仍打印绑定码）。

四个探针都作为 `Functional` 的 `linux` 作业中 `Telegram alert and binding acceptance`
（假 Bot API）一步的固定门禁，每个 PR 都会跑：都只连回环、不访问外网，runner 上不需要
真 token。

设置页展示探针（真实宿主 + 假 Bot API + 无头 Chrome，三态走一遍）：

```
python3 tools/telegram_ui_probe.py --core build/molink-core --web-root frontend/dist
```

覆盖：无 token 的宿主上导航圆点 `data-telegram-state=disabled`（悬停「未启用」）、面板
标题未启用并写明缺 `MOLINK_TELEGRAM_BOT_TOKEN`、不显示绑定码、按「刷新」仍停在未启用；
只给 token 的宿主上导航圆点 `waiting`（悬停「等待绑定」）、面板显示与
`/api/telegram/bind` 相同的六位码、`/bind <code>` 提示、控制台副本提示与
「已订阅事件：访问请求 · 会话事件」；经假 Bot API 私聊发送 `/bind <code>` 后宿主实际绑定
到 chat 777，按面板「刷新」按钮后标题变为「Telegram 通知已开启」、显示「私聊 777」与
绑定说明、绑定码区块消失，导航圆点变为 `bound`（悬停「私聊 777」）。本机实测
（0.12.502 构建，`TELEGRAM UI PROBE: PASS`，22 项检查全过）：

```
ok: /api/telegram/bind says telegram is disabled without a token
ok: the settings nav dot is disabled with the 未启用 tooltip
ok: the panel says 未启用 and names the missing environment variable
ok: no bind code is shown while telegram is disabled
ok: refreshing keeps the panel and nav dot disabled
ok: /api/telegram/bind says a token-only core is waiting to bind
ok: the panel shows the host's bind code 457067
ok: the waiting hint names the command to send
ok: the panel lists the subscribed access_request and session_event
ok: the core confirmed the bind in Telegram
ok: after 刷新 the panel heading says Telegram 通知已开启
ok: the panel shows the bound chat (私聊 777)
ok: the bind code block is gone once bound
ok: the settings nav dot turns bound
ok: the bound nav tooltip says 私聊 777
```

反向验证：把 `TelegramPanel` 的已绑定标题改回「等待绑定」重编前端，同一探针报
`FAIL: the bound heading is missing` 并输出 `TELEGRAM UI PROBE: FAIL`，恢复后通过。
探针放进 `Functional` 的 `drag` 作业（该作业构建 `frontend/dist` 并有 Chrome），
排在设置页音频质量验收之后，每个 PR 都跑。

## 4. 当前覆盖与后续切片

- 设置页展示已完成：`TelegramPanel` 挂在设置页「Telegram」页签上，按 §2.4 的
  `GET /api/telegram/bind` 展示未启用 / 等待绑定 / 已绑定三态、六位绑定码与复制按钮；
  三态与导航圆点的真实页面路径由 `tools/telegram_ui_probe.py` 验收（§3）；
  侧栏「Telegram」项带状态点（未启用灰、等待绑定琥珀、已绑定绿），悬停显示 chat id
  或对应状态提示，状态判定抽在 `lib/telegram-status.ts` 并有单测；远程会话打开该页签
  只看到「仅限本机」，侧栏也不显示状态点。接口字段、启动日志与 §3 的探针断言均未变化。
- 被踢（kick）：宿主页统计面板的会话行带断开按钮，走仅限回环的
  `POST /api/sessions/kick?id=N`（缺 id/非数字回 400，未知或已结束回 404）。连接以
  `1008 kicked by host` 关闭，`closed` 事件把原因原样带出，Telegram 消息显示
  「原因：kicked by host (1008)」；验证见 `tools/session_kick_probe.py`。
- 发布完成通知已在 CI 侧接入，见 §2.6。
- 端口被占告警已接入：`alert` 事件在启动监听失败时同步推一条消息，见 §2.7，
  探针 `tools/telegram_port_alert_probe.py` 进 linux 作业。
- 服务停止告警已接入：`alert` 事件在收到停止信号/父进程退出/正常关闭时同步推一条
  消息，见 §2.8，探针 `tools/telegram_shutdown_alert_probe.py` 进 linux 作业。
