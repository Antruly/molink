# 排障与崩溃取证

这份文档只讲一件事：**程序出问题时，怎么把现场留下来**。没有现场就只能猜，过去两天里有两次崩溃就是因为 dump 读不到而卡住。

## 崩溃转储在哪

程序自己写，不依赖系统的 `coredumpctl` / WER：

| 平台 | 目录 |
|---|---|
| Windows | `%APPDATA%\moLink\crashdumps\`（服务账户下是 `C:\Windows\System32\config\systemprofile\AppData\Roaming\moLink\crashdumps\`） |
| Linux / macOS | `~/.config/moLink/crashdumps/`（服务模式在服务账户的家目录下） |

每次崩溃产生两类文件：

```
crash-<pid>-<unix秒>.txt      # 两边都有
core-<pid>-<unix秒>.dmp       # 只有 Windows 有
```

`.txt` 是纯文本，头部固定几行：

```
molink crash dump
signal=11 SIGSEGV
addr=0x3e8000ff3f7
pid=1045017
started=2026-11-28T21:03:38+0800
version=0.12.52
frames=8
frame0=0x5c180d7a962e
frame1=0x728dfa045330
...
```

## 怎么读

### Linux：把地址翻译成函数

```bash
# 1. 找到对应版本的 core（必须是同一个构建，否则地址对不上）
# 2. 一次性翻译全部帧
addr2line -f -C -e ./molink-core $(grep '^frame' crash-1045017-1795871038.txt | cut -d= -f2)
```

有调试符号的构建（`-DCMAKE_BUILD_TYPE=RelWithDebInfo`）能直接出文件名和行号；Release 构建只能给出函数名，至少能定位到模块。

### Windows：用 cdb / WinDbg 打开 minidump

```
cdb -z core-50948-1795871038.dmp -c ".ecxr; kb" 
```

（`cdb` 随 Windows SDK 的 Debugging Tools 提供。）`.ecxr` 切到异常上下文，`kb` 打栈；要完整栈用 `kv`。

## 提交问题时带什么

1. 上表目录里的 `crash-*.txt` / `core-*.dmp`
2. 同时刻的日志（`%APPDATA%\moLink\logs\molink-*.log` 或 `~/.config/moLink/logs/`）
3. 崩溃前在做什么：有没有远程会话、是否长时间空闲、ID 服务器是否连得上

## 已知会崩溃的路径（截至 0.12.52）

- **WS 发帧**（已修）：会话断开后仍向已释放连接发视频帧，崩在 zlib。0.12.32 起用 libuvcpp 1.12.0 的 `retired` 守卫 + 会话侧先停推送。
- **ID 服务器心跳**（未结案）：服务器连不上时，心跳线程里 `uvcpp_http_client::connect_wait` 的 `uv_run` 偶发 SIGSEGV（issue #163）。0.12.52 起会留下 `crash-*.txt`，下次出现请按上面三样一起提。

## Windows 升级后服务不在了（`sc query moLinkSession` 报 1060）

覆盖安装会先跑旧版本的卸载（`molink-service.exe --uninstall`），紧接着跑新版本的
`--install`。`DeleteService` 只是标记删除：旧的服务进程退出、句柄关闭之前，服务名
仍被 SCM 占着，此时 `CreateService` 返回 1072（服务已被标记删除）。早期版本把它当
成失败，于是文件装好了、服务却没注册——`sc query` 报 1060，锁屏/登录页远程用不了。

0.12.165 起两条路径都不再踩这个窗口：

- `--uninstall` 在删除后等 SCM 真正释放服务名（最多约 15 秒），并把
  `service name still reserved after uninstall` 写进 `install.log`；
- `--install` 遇到 1072 每 250 ms 重试，最多 60 次，先写一行
  `waiting for the previous service to finish deleting`。

Windows 10 19045 实测：对还在 START_PENDING 的服务 `sc delete` 之后，立刻与 2 秒后
的 `sc create` 都报 1072，而 `sc query` 仍显示那个待删服务；等它真正消失就只剩 1060。
所以等待窗口按 SCM 的 30 秒停止超时取一半。

0.12.166 的 Windows 包在同一台虚拟机上跑了两组：

- **真实覆盖安装**：0.12.122 的服务还在 RUNNING 时静默安装 0.12.166
  （`/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG`），setup 退出码 0；卸载项
  变为 `moLink 0.12.166`，`C:\Program Files\moLink\molink-service.exe` 与
  `%ProgramData%\moLink\service\molink-service.exe` 的 SHA256 同为
  `ef5589bf79de2df8f7eb83e8424d448e00d8b637f87e0f34230c4d18eb893b91`，
  `sc query molinkSession` 为 RUNNING，service.log 新增
  `helper launched on winsta0\default … session=1` 与 `core started pid=5768`。
  这一轮旧进程退得快，没落进 1072 窗口；修复的价值在第 2 组。
- **强制 1072**：把测试服务停在 START_PENDING 后 `sc delete`，立刻对同名跑
  `--install`。`%ProgramData%\<SVC>\service\service.log` 首行是
  `waiting for the previous service to finish deleting`；旧进程一直不退时重试满
  60 次才放弃，墙钟 21.2 秒（60 × 250 ms 睡眠，外加每次 `CreateService` 在 SCM
  侧约 100 ms），`install.log` 只留一行 `CreateService failed (error 1072)`。
  换成 3 秒即退的进程，同样序列的 `--install` 2.5 秒就成功，`sc query` 为 RUNNING。

等待行写在服务日志（`%ProgramData%\moLink\service\service.log`），`install.log`
只记最终失败阶段，排查时两个都要看。

仍出现 1060 时先看 `%ProgramData%\moLink\service\install.log` 里的阶段名（
`CreateService` / `StartService`）与错误码，再手动 `molink-service.exe --install`
（管理员）补注册；这一步是幂等的。

## 卸载后还剩什么（Windows）

0.12.166 在 Win10 19045 上做了一次完整卸载（`"C:\Program Files\moLink\unins000.exe"
/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /LOG=…`，退出码 0），逐项核对：

| 位置 | 卸载后 |
|---|---|
| `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\{B2D9F7D4-6C38-4E7A-9A4B-0B5E8C3F1A72}_is1` | 已删（`reg query` 报找不到） |
| `sc query moLinkSession` | `1060 指定的服务并未安装` |
| `C:\Program Files\moLink` | 目录不存在 |
| `%ProgramData%\moLink\service` | 目录不存在（`[UninstallDelete]` 兜底） |
| 防火墙规则 `moLink` | `No rules match the specified criteria` |
| 桌面 / 开始菜单的 `moLink.lnk` | 卸载日志里有对应的 `Deleting file` 行 |
| 进程 | `molink-service.exe` / `molink-helper.exe` / `molink-core.exe` 全部退出 |

留下两个目录，都是故意的：

- `%APPDATA%\moLink`：`settings`、`token`、`device_id`、`sessions`、`crashdumps` 等用户配置与崩溃现场。重装沿用同一个设备 ID，卸载不等于销毁数据。
- `%ProgramData%\moLink\logs`：服务账户（LocalSystem）下核心写的日志，实测 5 个 `molink-2026xxxx.log`、684,995 字节。`[UninstallDelete]` 只清 `service`，日志留给人看现场。

所以卸载后如果 `%ProgramData%\moLink` 还在，里面应当只剩 `logs`；再出现 `service` 或任何 exe/dll，说明 `--uninstall` 没跑完，先看 `%ProgramData%\moLink\service\install.log` 的阶段名。

同一台机器卸载干净后重装 0.12.169：setup 退出码 0，卸载项变 `moLink 0.12.169`，
`sc query moLinkSession` 为 RUNNING，`service.log` 四行：

```
service started
service.name=moLinkSession data_dir=C:\ProgramData\moLink\service supervisor=Global\moLinkCoreSupervisor
helper launched on winsta0\default pid=1828 session=1
core started pid=9484
```

`C:\Program Files\moLink\molink-service.exe` 与 `%ProgramData%\moLink\service\molink-service.exe`
的 SHA256 同为 `4cc373f8ff22f10b209480a24f38a3ac238d06648f647c7c942f338feda16213`，
防火墙规则 `moLink` 重新加回。卸载后立刻重装没有再踩 1060。

## 服务模式没有桌面会话时

终端会明确报 `terminal_unavailable`，不会静默用服务账户起 shell —— 这是设计行为，不是故障（见 `docs/protocol.md` 的终端一节）。
