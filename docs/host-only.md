# moLink Host（被控端专用版）

`moLink Host` 是只做“被控”的 Windows 安装包：装上之后本机就能被远程控制，
界面上没有“去连接别人”的入口。它和全功能版 `moLink` 是两个独立产品，可以装在同一台机器上，
安装目录、服务、端口、用户配置与日志都各用各的（见 [与全功能版并存](#与全功能版并存)）。

- 安装目录：`C:\Program Files\moLinkHost`（x86 包在 32 位系统上是
  `C:\Program Files\moLinkHost`，在 64 位系统上以 32 位模式安装到
  `C:\Program Files (x86)\moLinkHost`）
- 服务名：`moLinkHost`
- 服务数据：`%ProgramData%\moLinkHost\service`
- 安装包：`moLinkHost-<version>-x64.exe`（MSVC x64）和
  `moLinkHost-<version>-x86.exe`（Win7 / 32 位，GCC MinGW）
- 主程序：`moLink-host.exe`（Direct2D 1.0 极简窗口，不依赖 WebView2）

## 组成

安装包由 `packaging/windows/build-host-only.ps1` 收集、`packaging/windows/host-only.iss` 打包：

| 文件 | 作用 |
| --- | --- |
| `moLink-host.exe` | 极简被控端 UI：状态、验证码、网络、安全、服务与自启 |
| `molink-core.exe` | 采集/输入/传输/会话核心，和全功能版使用同一套协议 |
| `molink-service.exe` | 把 `moLinkHost` 注册为 Windows 服务 |
| `molink-helper.exe` | 服务在登录会话中托管 core（含安全桌面支持） |
| `web\` | Web 客户端产物，供 `http://127.0.0.1:<port>/` 使用 |
| `molink.ico` | 安装器与快捷方式图标 |
| 其余 `*.dll` | x64：MSVC 运行库、libuvcpp、OpenSSL、vcpkg 编解码/WebRTC 依赖；x86：GCC 13 运行库（`libstdc++-6` / `libgcc_s_dw2-1` / `libwinpthread-1`）与 libuvcpp |

`molink-helper.exe` 不是可选的：服务本身只负责启动 helper，helper 才负责拉起并守护
`molink-core.exe`。没有 helper 时服务能安装成功，但不会有可被远程的 core。

## 构建

### 前置条件

CI 或本地已经完成：

1. `backend/build-host-only/Release/molink-core.exe`，且该构建目录配置时带
   `-DMOLINK_HOST_ONLY_BUILD=ON`（见下一节）
2. `shell/windows/build/Release/moLink-host.exe`
3. `shell/windows/service/build/Release/molink-service.exe`
4. `shell/windows/helper/build/Release/molink-helper.exe`
5. `frontend/dist/index.html`

### host_only 默认值（构建期）

被控端专用版的 core 必须在**服务端**就拒绝出站会话，不能只靠 UI 隐藏“连接设备”
表单。默认值在 `backend/src/settings.h` 的 `default_host_only()` 里编译进来：

- 全功能版默认构建：`host_only=false`（行为不变）；
- 被控端专用 core：configure 时加 `-DMOLINK_HOST_ONLY_BUILD=ON`，默认
  `host_only=true`。

这是一个**默认值、不是编译期锁**：设置页 / `POST /api/settings?host_only=0`
仍然可以关掉，关掉后会持久化。为了让升级安装也立即生效，host-only 构建第一次
读取旧 `settings` 文件（没有 `host_only_build` 标记文件）时按默认值强制开启；
它自己保存过一次设置后，文件里的值就是用户的最终选择。该标记只由 host-only
构建写入，全功能版完全忽略。

```bash
cmake -S backend -B backend/build-host-only \
  -DMOLINK_HOST_ONLY_BUILD=ON \
  -DMOLINK_UVCPP_PREFIX="<libuvcpp 前缀>"
cmake --build backend/build-host-only --config Release --parallel
```

全功能版的 `backend/build` 不需要（也不应该）带这个选项。

### 生成 stage

x64（MSVC CI 构建）：

```powershell
./packaging/windows/build-host-only.ps1 `
  -Version 0.12.52 `
  -Arch x64 `
  -CoreBuild .\backend\build-host-only `
  -Stage .\build\host-only\stage
```

x86（Win7 / 32 位，GCC 13 MinGW）。先由 `build-win7-x86.ps1 -HostOnly` 编出
host-only core、`moLink-host.exe`、service 和 helper：

```powershell
./packaging/windows/build-win7-x86.ps1 `
  -Kit .\kit\libuvcpp-1.8.5-mingw32 `
  -Gcc .\gcc13\mingw32 `
  -VpxPrefix <codecs> -Dav1dPrefix <codecs> `
  -HostOnly -Version 0.12.52

./packaging/windows/build-host-only.ps1 `
  -Version 0.12.52 -Arch x86 `
  -GccRoot .\gcc13\mingw32 `
  -KitRoot .\kit\libuvcpp-1.8.5-mingw32 `
  -Stage .\build\host-only\stage-x86
```

脚本会：

- 检查 `-CoreBuild` 的 `CMakeCache.txt` 里有
  `MOLINK_HOST_ONLY_BUILD:BOOL=ON`，否则拒绝打包（防止把全功能版 core 打进
  host-only 包）；
- 清空并重建 `-Stage`（如果它包含仓库根目录则拒绝执行，避免误删）；
- 复制上面四个 exe、`molink.ico` 和 `web\`；
- 收集运行时 DLL：
  - x64：build 目录、libuvcpp 前缀、vcpkg、OpenSSL 和最新的 MSVC redist；
  - x86：GCC 的 `bin\`（`libstdc++-6.dll` / `libgcc_s_dw2-1.dll` /
    `libwinpthread-1.dll`）和 libuvcpp kit 的 `prebuilt\bin`（或源码构建的
    `out\gcc13\bin`）里的 `libuvcpp.dll`；**不会**使用 vcpkg 的 x64 运行时；
- 校验 `moLink-host.exe` / `molink-core.exe` / `molink-service.exe` / `molink-helper.exe` /
  `molink.ico` / `web\index.html` 都存在，另外 x64 要求 `msvcp140.dll` /
  `vcruntime140.dll`，x86 要求 `libstdc++-6.dll` / `libgcc_s_dw2-1.dll` /
  `libwinpthread-1.dll` / `libuvcpp.dll`。

可用参数：`-Repo`、`-CoreBuild`、`-ShellBuild`、`-ServiceBuild`、`-HelperBuild`、
`-FrontendDist`、`-UvcppRoot`、`-VcpkgRoot`、`-GccRoot`、`-KitRoot`。
x64 的 `-CoreBuild` 默认是 `backend\build-host-only`；x86 的默认值分别是
`build-win7x86-core-hostonly` / `build-win7x86-shell` / `build-win7x86-service` /
`build-win7x86-helper`（由 `build-win7-x86.ps1 -HostOnly` 生成）。
x86 的 `-GccRoot` / `-KitRoot` 也可用环境变量 `MOLINK_WIN7_GCC` /
`MOLINK_WIN7_KIT` 提供。
x64 的 libuvcpp 默认取 `$env:UVCPP_ROOT` 或 `$env:RUNNER_TEMP\uvcpp`，
vcpkg 默认取 `$env:VCPKG_INSTALLATION_ROOT`。

### x86 / Windows 7 包

发布资产里同时有 `moLinkHost-<version>-x86.exe`，与 x64 包功能相同（同一套
core/shell/service/helper 和 web UI），区别是：

- 32 位 GCC 13 MinGW 构建，可在 32 位 Windows 7 SP1 及以上的老工控机、
  瘦客户端上运行；在 64 位 Windows 上以 32 位模式安装（Program Files (x86)）；
- 不依赖 WebView2：`moLink-host.exe` 是 Direct2D 1.0 原生窗口，Win7 自带；
- x86 包的核心使用 GDI 采集（与 Win7 x86 全功能版同一构建链），带有
  VP9/AV1 解码所需的静态 libvpx / dav1d；安装包内的运行库是 GCC 运行库，
  不需要 MSVC redist。

限制：

- **x86 包已在 Win10 x64 上按 32 位模式安装验证**（0.12.248：服务 `RUNNING`、
  core 监听 28430、`/healthz` 返回 `version=0.12.248`）；**32 位 Windows 7 SP1
  真机仍未验证**，不要把 WoW64 的结果当成 32 位系统结论；
- x64 包仍然是 MSVC 构建，核心里有 Win8+ 的导入（如 `CreateFile2`），
  **x64 包不要在 Windows 7 上运行**；Win7 请用 x86 包；
- x86 包与 x64 包使用同一个 `AppId`，同一台机器上只能装其中一个架构
  （这与 x64 包覆盖升级的行为一致）。

### 用 Inno Setup 出安装包

```bat
ISCC.exe /DAppVersion=0.12.52 ^
         /DPkgDir=C:\path\to\build\host-only\stage ^
         /DOutputDir=C:\path\to\build\host-only\package ^
         /DLangFile=packaging\windows\ChineseSimplified.isl ^
         /DOutputName=moLinkHost-0.12.52-x64 ^
         packaging\windows\host-only.iss
```

产物：`moLinkHost-0.12.52-x64.exe`。x86 包加 `/DHostX86=1`，输出名用
`-x86`；脚本里的 `ArchitecturesAllowed` / `ArchitecturesInstallIn64BitMode`
会随 `HostX86` 切换（x64：`x64`/`x64`，x86：`x86compatible`/空）。

```bat
ISCC.exe /DAppVersion=0.12.52 ^
         /DPkgDir=C:\path\to\build\host-only\stage-x86 ^
         /DOutputDir=C:\path\to\build\host-only\package ^
         /DLangFile=packaging\windows\ChineseSimplified.isl ^
         /DHostX86=1 ^
         /DOutputName=moLinkHost-0.12.52-x86 ^
         packaging\windows\host-only.iss
```

CI 的 `windows` job 里顺序是：编译 core/shell/service/helper/frontend →
`Stage the host-only package` → `Build the host-only installer`（ISCC）→
`upload-artifact`。产物名单独使用 `moLinkHost-<ver>-x64.exe`，artifact 名为
`moLink-windows-host-only`，不使用全功能版的 `moLink-*setup-x64` 名称。
release job 按 `moLink-*` 收集 artifact，所以这个新 artifact 会自动进入发布资产。

x86 包在 `win7-x86` job 里生成：同一 job 先编 native x86 包，再用
`build-win7-x86.ps1 -HostOnly` 编 host-only core/shell/service/helper，
`build-host-only.ps1 -Arch x86` 收集 stage，ISCC 用 `/DHostX86=1` 出
`moLinkHost-<ver>-x86.exe`，并随 `moLink-win7-x86` artifact 上传
（artifact 名以 `moLink-` 开头，release job 能收到）。

### Linux 上的静态检查

Inno Setup 不能在 Linux 上编译，CI 的 `shell` job 用
`tools/check-inno-script.py` 检查：

```bash
python3 tools/check-inno-script.py packaging/windows/host-only.iss
```

它校验：

- `host-only.iss` 的 `HostPayload` / `HostWebDir` 与 `build-host-only.ps1` 的列表一致；
- 卸载段先 `sc stop moLinkHost`、再 `molink-service.exe --uninstall --name moLinkHost`；
- `AppId` 与全功能版不同，且不引用 `moLinkSession`；
- 服务安装后设置为 `delayed-auto`（不是 `demand`）；
- 卸载说明包含保留 `%ProgramData%\moLinkHost`，且脚本里没有删除该目录的动作；
- `host-only.iss` 按 `HostX86` 切换架构，x86 分支允许 `x86compatible`；
- `build-host-only.ps1` 的 x86 分支使用 Win7 GCC 构建目录、GCC 运行库和
  libuvcpp，且不会误用 vcpkg 的 x64 运行时；
- 三个 `.iss` 的 `[Run]` 里加的每条防火墙规则，`[UninstallRun]` 都按同名删除；
- 三个 `.iss` 的 `[UninstallRun]` 每条都有 `RunOnceId` 且互不重复。Inno 对
  缺省 `RunOnceId` 的条目每次安装都会再记一笔，卸载时按历史安装次数重放；而
  共用同一个 `RunOnceId` 的条目只有最后一条会执行，之前的清理步骤会被静默跳过
  （弃规则、残留服务注册就是这样活下来的）。

检查器本身有反例测试，证明每条规则真的会拦：

```bash
python3 tools/test-check-inno-script.py
```

它拿真实脚本各改坏一处（漏删规则、重复 `RunOnceId`、`--install` 被任务挡住、
去掉 `waituntilterminated`、不再清理服务目录……），要求对应规则报错；规则失灵
会以「mutation not detected」失败，而不是继续打印通过。

## 安装行为

安装器需要管理员权限。任务选项：

- **安装为系统服务（关窗口后仍可被远程）**（默认勾选）
  - 运行 `molink-service.exe --install --name moLinkHost`；
  - 服务把 `molink-service.exe`、`molink-helper.exe` 复制到
    `%ProgramData%\moLinkHost\service`，记录 `core.path`（指向安装目录的
    `molink-core.exe`），创建并立即启动服务；
  - 再执行 `sc config moLinkHost start= delayed-auto` 和 `sc start moLinkHost`。
    **必须是自动启动**：无人登录时也要能启动 helper/core；`demand` 只能等有人来
    `sc start`，不满足“开机即可被控”。
- **开机自动启动界面**（默认不勾选）
  - 写 `HKCU\Software\Microsoft\Windows\CurrentVersion\Run` 的 `moLinkHost` 值，
    指向 `"…\moLink-host.exe"`；
  - 已安装服务时不需要它：服务负责 core，UI 只在需要看状态时打开；
  - UI 自己的“开机自启”勾选框写同一个值，不会产生重复项。
- **桌面快捷方式**（默认不勾选）。
- **防火墙放行**（默认勾选）：规则名 `moLink Host`，放行
  `{app}\molink-core.exe`，所有网络配置。规则名与全功能版的 `moLink` /
  `moLink Core` 不同，互不覆盖。

安装完成后会启动 `moLink-host.exe`。服务安装失败不会回滚文件；安装器隐藏了
`molink-service.exe` 的 stderr，排查时请用管理员命令行手动执行
`molink-service.exe --install --name moLinkHost` 查看错误阶段。服务成功启动后的
日志在 `%ProgramData%\moLinkHost\service\service.log` / `helper.log`。

## 卸载行为

按顺序：

1. 结束 `moLink-host.exe`（UI）；
2. `sc stop moLinkHost`；
3. 从 `%ProgramData%\moLinkHost\service\core.pid` 读出服务托管的 core PID，
   按 `PID + IMAGENAME=molink-core.exe` 精确结束它（**不会**按镜像名杀掉
   全功能版的 core）。这一步必须在下一步之前：`--uninstall` 会删掉
   `core.pid`，排在它后面的杀进程命令读不到 pid 文件，只会静默失败；
4. `molink-service.exe --uninstall --name moLinkHost`
   （内部也会再结束一次游离的托管 core，然后删除服务注册、
   `molink-service.exe`、`molink-helper.exe` 与服务目录里的记录文件）；
5. 删除防火墙规则 `moLink Host`；
6. 等待约 2 秒，让 UI 自己拉起的 core 通过 `--parent-pid` 感知父进程退出，
   然后再删除安装目录文件。

**保留** `%ProgramData%\moLinkHost`（服务/helper 日志、`core.pid`、`core.path`、
`core.port` 等）。
卸载向导会明确提示这一点；如需彻底清除，卸载后手动删除该目录。
`%APPDATA%\moLinkHost`（用户配置/身份: `settings`、`identity`、`2fa.key`、`tls`）
不会被卸载器删除——重装沿用同一个设备 ID；全功能版的 `%APPDATA%\moLink` 同样不受影响。

### 卸载残留的核心（0.12.248 及更早，0.12.252 修复）

0.12.248 的 x86 包在 Win10 x64 上实测：服务停止和删除都返回 0，防火墙规则也删掉了，
但 `--uninstall` **先**删除了 `%ProgramData%\moLinkHost\service`（里面有 `core.pid`），
排在它后面的 `KillServiceCore` 执行 `type` 时找不到 pid 文件、退出码 1，托管的
`molink-core.exe` 继续监听 28430，`C:\Program Files (x86)\moLinkHost` 里留下
`molink-core.exe` 与 4 个运行时 DLL。

另一层是服务自身：`--uninstall` 只停服务、删注册，不处理「helper 先死、core 还活着」
的情况，而删除服务目录又发生在结束 core 之前。现在：

- `molink-service.exe --uninstall` 在 `remove_service_dir_artifacts()` 之前调用
  `terminate_stale_core()`：读 `core.pid`，校验镜像名 `molink-core.exe` 与创建时间，
  再 `TerminateProcess` 并等待退出（服务从未注册、只剩游离 core 的 1060 情况也覆盖）；
- `host-only.iss` 的 `[UninstallRun]` 把按 `core.pid` 结束 core 的条目移到
  `--uninstall` 之前；
- `check-inno-script.py` 要求该条目必须早于 `--uninstall`，
  `test-check-inno-script.py` 用两条变异（目录先删、杀掉命令被移除）证明这条规则会响。

两个修复都要等在真机上用修复后的安装包复测：卸载后 `sc query moLinkHost` 为 1060、
托管 core 不再存在、安装目录被完全删除。0.12.252 的 x86 包已在 Win10 x64 上按这个
口径复测通过（见末节；全功能版 `moLinkSession` 保持 `RUNNING`）。

## 服务与自启

| 场景 | 行为 |
| --- | --- |
| 已安装服务 + 关闭窗口 | 窗口收进托盘；服务继续运行，仍可被远程 |
| 已安装服务 + 托盘“退出” | 只退出 UI，提示“服务仍在后台运行” |
| 未安装服务 + 关闭窗口 | 结束**本 UI 拉起**的 core 并退出；被服务或其他进程拉起的 core 不会被 UI 结束 |
| 最小化 | 收进托盘 |
| 开机 | 服务 `delayed-auto` 启动 helper/core；UI 是否自启由 Run 值决定 |

服务相关的 SCM 名和命名对象都由服务名派生（`shell/windows/service/service_paths.*`）：

- `moLinkHost` → `%ProgramData%\moLinkHost\service`，
  `Global\moLinkHostCoreSupervisor`、`Global\moLinkHostHelperStop`、
  `Global\moLinkHostHelperDetach`；
- 全功能版 `moLinkSession` 保持原来的 `%ProgramData%\moLink\service` 和
  `Global\moLink*` 名称，升级不会迁移旧目录。

## 与全功能版并存

已经隔离的：

| 项目 | moLink Host | 全功能版 |
| --- | --- | --- |
| 安装目录 | `C:\Program Files\moLinkHost` | `C:\Program Files\moLink` |
| Inno `AppId` | 独立 GUID | `{B2D9F7D4-…}` |
| 服务名 | `moLinkHost` | `moLinkSession` |
| 服务数据/日志 | `%ProgramData%\moLinkHost\service` | `%ProgramData%\moLink\service` |
| 用户配置 | `%APPDATA%\moLinkHost` | `%APPDATA%\moLink` |
| 诊断日志 | `%ProgramData%\moLinkHost\logs`（回退 `%LOCALAPPDATA%\moLinkHost\logs`） | `%ProgramData%\moLink\logs` |
| core 网页端口 | 28419–28430 中第一个可用端口，写入 `core.port` | 28418 |
| 服务命名对象 | `Global\moLinkHost*` | `Global\moLink*` |
| 服务会话管道 | `\\.\pipe\molink-session-moLinkHost` | `\\.\pipe\molink-session` |
| helper secure/input 管道 | `\\.\pipe\molink-secure-moLinkHost`、`\\.\pipe\molink-secure-input-moLinkHost` | `\\.\pipe\molink-secure`、`\\.\pipe\molink-secure-input` |
| UI 单实例互斥量 | `moLinkHostShell` | 全功能壳自己的互斥量 |
| Run 值 / 防火墙规则 | `moLinkHost` / `moLink Host` | 全功能版自己的名称 |

需要注意的：

- **用户配置目录按产品名隔离**：core 与壳的路径规则在 `platform/paths.h` 的
  `product_path_names()` 里，`MOLINK_HOST_ONLY_BUILD=ON` 的构建取 `moLinkHost`
  （Linux 上是 `molink-host`），全功能版保持 `moLink`。同一 Windows 账号下两套产品
  各有自己的 `identity`、`settings`、`2fa.key`、`tls` 与 `lock_state`，互不覆盖；
  诊断日志目录同样分开。基线由 `platform_paths` 单测的
  `test_product_named_directories` 钉住：把构建选项从 `config_dir.h` 里去掉，
  该用例立刻报 `the host configuration directory ends with this product's name`。
- **升级说明**：早于此改动的 host-only 安装把配置写在 `%APPDATA%\moLink`，升级后
  首次启动会使用新目录并生成新的设备 ID（旧目录原样保留，不会被另一个产品误读为
  自己的状态）。需要保留旧 ID 时，手工把旧目录下的 `identity` 相关文件复制到
  `%APPDATA%\moLinkHost` 后重启 core。
- **端口已隔离**：`moLinkHost` 的服务 core 不再监听 28418。helper 从
  `service_paths::default_port_for("moLinkHost")` 给出的保留段端口（28419–28430）
  开始，用 `bind` 探测最多 5 个端口，把选中的端口通过 `--port` 传给 core，并写入
  `%ProgramData%\moLinkHost\service\core.port`；UI 优先探测这个文件里的端口，不再
  硬编码 28418。全功能版 `moLinkSession` 保持 28418 和原有行为。
- **core 归属**：host-only helper 接管已有 core 前，会用
  `QueryFullProcessImageNameW` 取进程完整路径，要求它等于
  `{安装目录}\molink-core.exe`（大小写不敏感）；拿不到路径或路径不属于
  `%ProgramData%\moLinkHost\service\core.path` 指向的安装目录时跳过接管、启动自己的
  core。helper.log 里对应
  `core.adopt pid=… path=… own=1|0 other=0|1 action=reuse|spawn`。
  因此全功能版的 core 不会被 host-only 服务接管。
- **不跨产品接管**：全功能版 helper 保留「接管已在运行的 core」的历史行为，但路径落在
  另一个产品安装目录（`…\moLinkHost\…`）的 core 一律不接管（`other=1 action=spawn`）。
  0.12.252 及更早的全功能版会把 host-only 的 core 当成自己的，随后停掉自己原来的 core；
  卸载 host-only 时那个 core 被结束，全功能版就此没有监听（#553）。
- **服务名与管道按产品隔离**：backend 不再把 `moLinkSession` 和
  `\\.\pipe\molink-session` 写死，而是按产品取值
  （`platform::session_service_name()` / `session_pipe_name()`）：全功能版保持旧名字，
  host-only 构建取 `moLinkHost` 和 `\\.\pipe\molink-session-moLinkHost`；
  服务端从自己的服务名推出同一个管道名。0.12.253 的真机复测里，host-only 的 core
  仍把 `service.release` 发给全功能版的服务（core 日志
  `service.release reason="ControlService(stop) failed"`），停一次 host-only 服务就会让
  `moLinkSession` 进入 STOPPED、28418 不再监听；0.12.254 起按上述规则隔离，
  两个产品的「停止服务」和管道请求不会再落到对方身上。
- **helper 的 secure/input 管道按产品隔离**：`\\.\pipe\molink-secure` 与
  `\\.\pipe\molink-secure-input` 原来两个产品共用。Windows 把同名 `CreateNamedPipeW`
  当成同一个管道的多个实例，客户端会连到任一产品的 helper；helper 退出时用
  `quit` 探测自己的两条管道，这个 `quit` 于是可能落到另一个产品的 helper 上。
  0.12.256 之前的真机现场（只执行 `sc stop moLinkHost`）：全功能 core 日志先记
  `app.exit reason=signal code=1 signal=1`（Ctrl+Break），随后 helper 记
  `app.exit reason=stop code=0 supervisor=helper`，全功能服务进入 STOP_PENDING 并最终
  STOPPED，而 host-only core 仍在监听。0.12.257 起 host-only helper 服务
  `…-moLinkHost` 后缀的名字，backend 的采集、输入与终端也按
  `host_only_product()` 取同一个名字；helper.log 的 `service.name=` 行同时打印
  `secure_pipe=` / `input_pipe=`，现场可直接核对。
- **0.12.257 双产品并存真机复测（Windows 10 19045.2965 x64）**：先装
  `moLink-0.12.257-setup-x64.exe`，再装 `moLinkHost-0.12.257-x64.exe`，全功能
  core 监听 28418（pid 4520），host-only core 监听 28430（pid 3940）。逐项执行：

  | 操作 | 期望 | 实测 |
  | --- | --- | --- |
  | `sc stop moLinkHost` | 只有 `moLinkHost` 变 STOPPED | `moLinkSession` 仍 `STATE : 4 RUNNING`，28418 仍由 pid 4520 监听 |
  | `sc start moLinkHost` | 两个服务都 RUNNING | 均 `STATE : 4 RUNNING` |
  | `sc stop moLinkSession` | 只有 `moLinkSession` 变 STOPPED | `moLinkHost` 仍 `STATE : 4 RUNNING`，28430 仍由 pid 3940 监听 |
  | `sc start moLinkSession` | 两个服务都 RUNNING | 均 `STATE : 4 RUNNING` |
  | 两次停止后再读 `/healthz` | 两个 core 都是 200、版本不变 | 28418 / 28430 均 `"status":"ok","version":"0.12.257"`，pid 4520 / 3940 与停止前相同 |

  整段测试里两个 core 的日志都没有新增 `app.exit reason=signal`（即没有
  Ctrl+Break），全功能 core 的 `uptime_ms` 持续增长。helper 日志的
  `service.name=` 行给出各自的管道，host-only helper 对全功能 core 记
  `core.adopt pid=4520 path=C:\Program Files\moLink\molink-core.exe own=0 other=1 action=spawn`，
  对自己的 core 记 `own=1 other=0 action=reuse`：

  ```
  service.name=moLinkSession … secure_pipe=\\.\pipe\molink-secure input_pipe=\\.\pipe\molink-secure-input
  service.name=moLinkHost    … secure_pipe=\\.\pipe\molink-secure-moLinkHost input_pipe=\\.\pipe\molink-secure-input-moLinkHost
  ```

- 仍需要注意：未安装服务时由 UI 自己拉起的 core 走 core 的默认/持久化端口；如果
  同一账号下全功能版正在运行，仍可能冲突。需要完全并存时，优先用服务托管 core。
- 卸载 host-only 不会删除全功能版的服务、文件或 core；卸载全功能版也不会删除
  host-only 的 `%ProgramData%\moLinkHost`。
- 两套产品共用同一份 `molink-core.exe`/协议版本时，建议同版本升级；混用旧 core
  和新的 UI 可能缺少 `/api/state` 字段。

## 排错

- 服务状态：`sc query moLinkHost`；服务日志：
  `%ProgramData%\moLinkHost\service\service.log`、`helper.log`。
- `core.path` 指向服务应当启动的 core；文件不存在时 helper 日志会写
  `molink-core.exe not found`。`core.port` 是 helper 为服务 core 选中的网页端口，
  `core.pid` 是它守护的进程。
- 判断某个 core 是否被本服务接管：helper.log 的
  `core.adopt pid=… path=… own=… other=… action=…`。`own=0` 表示路径不属于本服务安装目录；
  `other=1` 表示路径落在另一个产品的安装目录，本服务不会接管它。`own=1 action=reuse`
  才是接管。两个服务并存时应各有一行 `own=1 action=reuse`（全功能版也可能
  `own=0 other=0 action=reuse` 接管便携目录里的 core），且 path 分别指向各自的安装目录。
- UI/核心日志：`%LOCALAPPDATA%\moLinkHost\logs`（如果 `%ProgramData%\moLinkHost`
  已存在，则 core 诊断日志在 `%ProgramData%\moLinkHost\logs`）。
- 安装了服务但连不上：确认防火墙规则 `moLink Host` 存在、端口是
  `sc query`/UI 显示的实际端口、并且服务处于 `RUNNING`。
- 手动安装/卸载服务（管理员）：
  ```bat
  molink-service.exe --install --name moLinkHost
  sc config moLinkHost start= delayed-auto
  sc start moLinkHost
  sc stop moLinkHost
  molink-service.exe --uninstall --name moLinkHost
  ```

## 验收清单

2026-12-11 在一台 Win10 x64 测试机上用 `moLinkHost-0.12.248-x86.exe` 实测：

- [x] `python3 tools/check-native-build-lists.py` 通过
- [x] `python3 tools/check-inno-script.py packaging/windows/host-only.iss` 通过
- [x] 安装器静默安装返回 0，`install.log` 里 `netsh add rule`、`--install`、
      `sc config` 三步都是退出码 0（`sc start` 返回 1056 是因为 `--install`
      已经启动，非失败）
- [x] `sc query moLinkHost` 为 `STATE: 4 RUNNING`；`service.log` 有
      `service started`、`helper launched … session=1`、`core started pid=2532`
- [x] `sc qc moLinkHost`：`delayed-auto`、`LocalSystem`、
      `%ProgramData%\moLinkHost\service\molink-service.exe --name moLinkHost`
- [x] 服务 core 监听 28430（v4 `0.0.0.0` 与 v6 `[::]` 同时监听），
      `/healthz` 返回 `version=0.12.248`、`capture=dxgi-duplication`、
      `input=sendinput`、`clipboard=win32-clipboard`
- [x] 防火墙规则 `moLink Host`：`Domain,Private,Public` + `LocalIP/RemoteIP Any`
      + `Protocol Any` + `Program C:\Program Files (x86)\moLinkHost\molink-core.exe`
- [x] 配置隔离：`%APPDATA%\moLinkHost` 在安装时刻创建；全功能版
      `%APPDATA%\moLink` 的文件时间戳保持安装前（至多 12:07），
      `moLinkSession` 与它的 core（pid 7960）不受影响
- [x] 并存：两个服务同时 `RUNNING`，host-only 的 helper 日志为
      `core.adopt pid=7960 path=…\moLink\molink-core.exe own=0 action=spawn`，
      没有接管全功能版的 core
- [ ] x86 包在 32 位 Windows 7 SP1 安装、开机自启、可被远程
      （仍未验证；Win10 x64 的 WoW64 结果不能替代）
- [x] 卸载后服务消失（`1060`）、防火墙规则删除、`%ProgramData%\moLinkHost`
      与 `%APPDATA%\moLinkHost` 保留、全功能版继续 `RUNNING`
- [x] 卸载后不留运行中的 core（0.12.252 复测通过，见下节；0.12.248 上实测会残留）

### 0.12.252 x86 卸载复测（2026-12-11，Win10 x64 测试机）

用 release 上的 `moLinkHost-0.12.252-x86.exe`（9172750 字节，sha256
`f39ca0e6abc993dc5ec7afbe4c2defd84e3c16135ef8b1d25a9d6acb7906883c`，与 GitHub
记录的资产摘要一致）静默安装、卸载；脚本从 `\\host.lan\Data` 执行，输出保存在
`v252_out.txt` 与 `v252final_out.txt`。

安装后：

```
installer rc=0
sc query moLinkHost        → STATE: 4 RUNNING
sc qc moLinkHost           → AUTO_START (DELAYED), LocalSystem,
                             %ProgramData%\moLinkHost\service\molink-service.exe --name moLinkHost
core.port                  → 28430
Get-Process molink-core    → C:\Program Files (x86)\moLinkHost\molink-core.exe pid=10180
/healthz                   → 200 {"version":"0.12.252","capture":"dxgi-duplication",
                             "input":"sendinput","clipboard":"win32-clipboard",…}
```

卸载后（`unins000.exe /VERYSILENT …`，rc=0）：

```
sc query moLinkHost                                    → 1060（服务已不存在）
tasklist /FI "IMAGENAME eq molink-core.exe"            → No tasks are running…
netstat -ano | findstr LISTENING | findstr ":28430 "   → 0 行
netstat -ano | findstr LISTENING | findstr ":28418 "   → 0 行
dir "C:\Program Files (x86)\moLinkHost"                → File Not Found
```

`%ProgramData%\moLinkHost\service` 里的 `molink-helper.exe` 与 3 个运行时 DLL、
`logs`、以及 `%APPDATA%\moLinkHost` 的配置仍按设计保留（`host-only.iss` 的
`CurUninstallStepChanged` 注释写明这是服务日志与卸载现场）；`moLinkSession`
仍是 `STATE: 4 RUNNING`。0.12.248 上「卸载返回 0、托管 core 继续监听 28430」
的症状没有复现。
