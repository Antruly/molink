# 自动更新

moLink 内置静默更新：检查 → 下载 → 校验 → 安装 → 重启，界面和命令行都能用。

## 命令行

```sh
molink-core --update                 # 检查→下载→校验→安装→重启
molink-core --update --check-only    # 只检查，打印 JSON
molink-core --update --asset=<名字>  # 指定资产（排查用）

moLink --silent-update               # 桌面壳透传给 core
```

退出码：

| 码 | 含义 |
|---|---|
| 0 | 成功（已安装，或已替换并重启） |
| 2 | 已是最新，无需更新 |
| 3 | 校验失败（下载内容与发布 digest 不一致，已删除） |
| 4 | 权限不足（需要管理员/root 授权后才能安装） |
| 5 | 网络失败（拿不到 release 或下载中断） |

`--check-only` 的输出示例：

```json
{"asset":null,"current":"0.12.52","form":"unknown","latest":"0.12.52","update_available":false}
```

`form` 是当前运行形态（`appimage` / `deb` / `rpm` / `installer` / `portable` / `android` / `unknown`），它决定安装时选哪个资产。

### 形态怎么判定

判定只做两类事：问系统（环境变量、父进程名、包数据库、目录可写）和按规则归类。规则与平台无关，所以 Linux 上的单测能把 Windows / macOS 的分支一起跑一遍。

| 形态 | 判定 |
|---|---|
| `appimage` | 存在 `APPIMAGE` 环境变量 |
| `deb` / `rpm` | 可执行文件在 `/opt/molink/` 或 `/usr/` 下时，先问 `dpkg -S`，不中再问 `rpm -qf`；两者都不中才看 `/etc/debian_version`、`/etc/redhat-release`、`/etc/fedora-release` |
| `installer` / `portable`（Windows） | 目录在 `ProgramFiles` / `ProgramFiles(x86)` 下为安装版；否则有 `portable` 标记或目录可写为便携版 |
| `android` | 编译期平台为 Android |
| `unknown` | 以上都不匹配（例如从源码目录直接运行） |

`MOLINK_SHELL_VARIANT=native` 或父进程名含 `native` 时按原生壳处理。`/tmp` 下解开的包既不是 deb 也不是 rpm——包数据库只对 `/opt/molink/`、`/usr/` 下的路径提问。

## 各平台怎么装

| 形态 | 做法 | 需要授权 |
|---|---|---|
| AppImage | 下载成同目录 `.new` → `chmod +x` → 原子 `rename` 覆盖 → `execv` 重启 | 否（目录可写即可） |
| deb | `pkexec dpkg -i <包>` | 是（polkit 弹窗） |
| rpm | `pkexec rpm -U --replacepkgs <包>` | 是 |
| Windows 安装版 | Inno：`/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /NOCANCEL` | 是（UAC） |
| Windows 便携版 | 临时 `.bat`：等旧进程退出 → 覆盖 → 启动新 exe | 否 |
| 安卓 | `DownloadManager` 下 APK → 系统安装器 | 是（系统要求点一次“安装”） |

**安卓不能静默安装**：非 root、非设备所有者（企业 MDM）时，系统强制要求用户确认。App 只做到“下载完直接把安装器弹出来”。

## 安全

- 发布地址固定为 `https://github.com/Antruly/molink/releases`
- 每个资产用 GitHub API 的 `assets[].digest`（`sha256:…`）校验；不一致立刻删除并报退出码 3
- 校验通过后才交给平台安装器

## 界面

设置 → 关于 → 检查更新：

1. 有新版：显示版本号与包大小
2. 点「下载并安装」：进度条（`GET /api/update/state` 或 `/ws/update` 推送）
3. 装完自动重启；失败时显示具体原因，并保留「打开发布页」的退路

## 排障

- **一直显示已是最新**：`--check-only` 看 `latest` 字段；GitHub API 限流会走退出码 5
- **退出码 4**：deb/rpm 取消授权，或安装目录不可写
- **退出码 3**：网络中间人、镜像污染或下载被截断——文件已删除，重试即可
- **Windows 安装后没重启**：Inno 的 `/NORESTART` 只禁止系统重启，应用重启由 core 自己发起；若被安全软件拦，看 `%LOCALAPPDATA%\moLink\logs`
