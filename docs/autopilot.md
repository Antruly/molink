# 无人值守推进任务（供定时任务读取）

仓库：`/home/zwy/dev/molink-cc-window`，分支 `feat/android-native`。
该工作树会被其它任务切换分支；若进来时不在 `feat/android-native`，用独立工作树
`/home/zwy/dev/molink-cc-android`（已建，`git worktree add`）操作，不要抢占原工作树。
每次运行只推进**一个具体步骤**，验证后提交，再报告。

## 环境

- JDK 17：`/home/zwy/.local/jdk`（`JAVA_HOME`）
- Android SDK：`/home/zwy/.local/android-sdk`（platform-tools、platforms;android-34、build-tools;34.0.0、emulator、system-images;android-34;google_apis;x86_64）
- 模拟器 AVD：`molink`；没在跑就 `emulator -avd molink -no-window -no-audio -no-snapshot -gpu swiftshader_indirect`
- 宿主 core：`127.0.0.1:40701`；日志 `journalctl --user -u molink-dev.service`
- 设备 ID：`adb devices` 为空时先启动模拟器

## 任务 A：Android 原生客户端

目录 `mobile/android-native`（Kotlin + Compose，包名 `com.molink.app`，
签名 `keystore/molink-release.jks`，版本号与 `versionCode` 写在 `app/build.gradle.kts`，
0.12.54 → 12054，只能增）。

按顺序推进，做到哪写到哪：

> 进度：步骤 1（连接）、2（tile 帧渲染 + 指针）、3（MediaCodec 硬解 + 主机推帧）、
> 4（键盘只在工具条呼出，输入法文本按 `input`/`k:"text"` 发回）、
> 5（双指滚动、长按右键、捏合本地缩放 + 指针反算、双击复原）、
> 6 前半（断线自动重连 + 最近主机落盘）、6 后半（文件传输：浏览、下载到 Download/、
> 上传、进度与取消）、画质面板与网络自适应（Wi-Fi/以太网 hd、移动网 custom 24fps/
> 2.5Mbps，自动档随网络切换重发，档位按主机持久化）、
> 组合键条（Ctrl/Alt/Shift/Win 可锁定、Esc/Tab/Enter/⌫/Del/方向键、Ctrl+C/V/X/A/Z、
> Ctrl+Shift+Esc、Alt+Tab、Alt+F4、Win+D；一次 `input` 批量事件收尾并释放锁定键）、
> 剪贴板双向（`clipboard set/get`、主机变化推送自动写入手机剪贴板、文本面板）、
> 切后台/旋转保留解码器与进程回收后的会话恢复（上一帧快照+自动重连）均已完成。
> 阶段 5 已完成：release/debug 同一签名（覆盖安装实测通过）、`arm64-v8a` 拆分配置
> （当前无 `.so`，尺寸暂无差异）、面板/旋转/后台/断线重连的崩溃回归 0 崩溃；
> 显示适配：系统栏浅色图标、横屏挖孔内边距（模拟器挖孔 overlay 实测）、最近连接显示上次时间；
> 耗电回归受限于模拟器无电池统计，需真机。
> 测试矩阵第 10 项（文件）已跑到协议和手机两端：下载 3 MiB / 400 MB / 1.2 GB 全部
> sha256 一致，探针 400 MB 进度 12%→100%（99 MiB/s，4.03 s）；手机上传 2 MiB、20 MiB
> 哈希一致，100/200 MB 停在 1.25 MB/103 MB 报“主机长时间没有确认上传”（Q3，宿主半
> 用探针 200 MB 0.95 s 通过，问题在 App 侧 ack/窗口）。`tools/pointer_probe.py` 新增
> `file_browse` / `download` / `upload` 脚本步骤。
> 测试矩阵第 11 项（重连）已通过：断网 34 ms 内出“网络已断开 · 立即重连”横幅，最后一帧保留，
> 恢复网络 1.15 s 回到画面（跳过待执行的 4 s backoff）；kill 宿主 core 后 6.04 s 重连，输入
> 立即恢复。检测时序由 15 s 静默+5 s 轮询（实测 19 s）改为 ConnectivityManager 回调：断网即
> `scheduleReconnect`，网络回来即 `retryNow()`。本机宿主按 x11-shm 采集原生 Wayland 桌面为全黑
> （仅在 Windows 宿主上做了画面判读）。
> 测试矩阵第 10 项的大文件上传（Q3）已定位并修复：等待 `file-ack` 时把“收到一条 ack”当成功，
> 而宿主按 1 MiB 批量确认、窗口只有 4×256 KiB，`Channel(CONFLATED)` 里上一条 ack 的令牌会让
> 下一次等待立即返回（acked 未推进）→ 旧代码当场判“主机长时间没有确认上传”。改为循环等待到
> acked 真正进入窗口、总超时 8 s，并把逐块 `sent` 日志降到 debug。复测：Windows 宿主 100 MB
> 0.75 s、200 MB 1.19 s，`certutil` 与手机 sha256 一致；最终构建再传 200 MB（`up200 (1).bin`）
> 同样一致；本机宿主 200 MB 1.2 s 一致。分块读 `readMs` 0–3 ms，SAF 不是瓶颈。
> 测试矩阵第 12 项（编码稳定性）已通过：宿主连续活动 153 s（命令行循环滚动）期间
> `video.pipeline` 两个整分钟都是 24.0 fps（23.1–24.6，目标 24），captured 4120 / sent 4118，
> dropped=0，queue_depth≤2，encode_p95≤19.6 ms；5000 行日志（约 2 h）内 `rollback`、
> `video.encoder switched/built`、`video.mode`、`stream off/on` 0 行；QoS scale 活动期
> 0.28→1.000 单调上调后保持。手机端同一时段 decoded 6480→10140（23.9 fps），dropped/empty=0，
> 1280x800 vp9 不变，Ctrl+C 后 22.5 s 回落 2.7 fps、解码器未重建、无黑屏/横幅。
> 新增 `tools/host_logs.py`（`intent: files` + `logs tail`）用来取宿主诊断日志而不占视频路。
> 本机 direct proxy 连端口映射宿主（容器 40711→40701）卡死的 Q1 已定位并修复：宿主
> `/api/transports` 报的是它自己的 quic/tcp 端口，映射后本机不可达；uvcpp 的 QUIC 握手
> 回调不返回也不超时，代理就永远停在这一级。现按“报的 web 端口 != 实际连的端口”判定
> 端口映射、跳过 quic/tcp，并给每一级 3 s 静默超时。复测：同一地址 25 s 无消息 → 0.208 s
> 拿到宿主应答；真实转发（40741→40731）页面可正常出会话；同端口仍走 QUIC。
> Win7 差异项已推进到「宿主可启动、HTTP 可服务、画面未验证」：容器内 0.12.52 x86 包
> 在 Win7 SP1 x64 上正常启动并完整渲染首页（设备 ID F2W-KSE-44Y）；默认局域网/IP 访问
> 与浏览器客户端都关，在 偏好设置→安全 打开后 core 在 28418 应答 `/healthz` 200
> （version 0.12.52）、`/` 200 HTML、`/api/device` 423 locked。Linux 侧仍连不到该宿主：
> 容器发布口 40721→40701 被 passt 的 QEMU_DNAT 整段转到 guest 40701，而 guest 上没有
> 40701 监听；guest 内 netsh portproxy 40701→28418 加放行后仍不通，临时规则已撤。
> 自连与连 win10 宿主都停在“等待主机确认”后 `connection lost (no close frame)`。
> 解锁办法：用 `-p 40721:28418` 重建 win7 容器（容器生命周期命令无人值守时被拦，需人工做）。
> 发布与分发说明已落在 `docs/mobile-redesign.md` 的「发布与分发」：版本线、仓库内置签名钥、
> arm64/universal 产物、本地出包与校验命令、覆盖升级实测。`android-native.yml` 的触发标签
> 从 `v0.1.*` 改成 `android-0.12.*`（原标签收不到本产品线的 tag，0.12.53 的安卓发布是手工传的）。
> 本机实测覆盖升级：0.1.0（versionCode 22）→ 0.12.54（12054），`adb install -r` 输出 Success、
> `firstInstallTime` 保留，启动正常；universal 与 arm64 字节相同（sha256 `9080f051…a6d3`，
> 10 614 664 字节），证书 SHA-256 `c73b2252…`。截图 `docs/screenshots/android-0.12.54-upgrade.png`。
> 真机（arm64）安装与走查仍未验证。
> `android-0.12.54` 已按新标签发布（工作流 3m43s 成功），两个资产各 10 614 664 字节；下载
> arm64 资产校验 zip 无错、versionCode 12054、证书 SHA-256 `c73b2252…`，`adb install -r`
> 输出 Success（CI 包 sha256 `0f6ba9bb…`，与本地增量包 `9080f051…` 仅签名块/时间戳不同）。
> 下一步：把「单会话」扩成会话列表（多条并行、卡片切换、按会话断开），再谈退出后守护；
> 真机走查与发布包分发说明（需实体手机）；Win7 宿主画面判读需上述容器重建。
> 仓库卫生：`mobile/android-native` 的 `app/build`（2024 个文件）、`.gradle` 缓存与 `local.properties`
> 在 `.gitignore` 之前已入库，每次构建都产生 500+ 行改动。2026-12-04 从索引移除（2041 个文件、
> 54896 行删除，磁盘文件保留），提交后 `assembleDebug` 成功、`adb install -r` Success、
> `git status` 由 577 行变 0 行。历史里的旧提交仍带这些文件，不改写历史。
> 多会话第一步（会话不随页面结束）：连接上移到应用级 `SessionRuntime`，返回首页不再断连，
> 首页顶部「进行中的会话」卡片可返回/断开/重试；工具条左箭头与系统返回键都是回首页，
> × 才是断开。实测：返回首页 20 秒卡片仍 `已连接 · 1920×1080`，主机日志同一 viewer
> 持续计统计；返回会话重新挂表面并请求关键帧；卡片「断开」后主机停止向该 viewer 发送。
> 版本 0.12.55（12055）。工具条 7 个图标改 36 dp，主机名不再被挤断行。
> 多会话列表（0.12.56 / 12056）：会话改由 `SessionRegistry` 按地址持有，连接另一台主机
> 新增一路而不是替换（上限 4），首页「进行中的会话 · N」逐张卡片列出并可返回/断开/重试；
> 切换只换页面，每路各自的 socket/解码器/快照互不干扰；进程回收后按保存的列表逐路重连。
> 实测：40701 桌面 + 40731 彩条两路同开，两张卡片分别 `已连接 · 1920×1080` /
> `已连接 · 640×360`，各自「返回会话」画面与工具条主机名正确；断开第二路后卡片回到 1，
> 40731 的 WS 关闭而第一路继续出帧。顺带修掉地址解析崩溃：两段地址粘在一起会被当主机名
> 拼出非法 URL，在连接协程抛 IllegalArgumentException 直接杀进程；现在 `MolinkAddress.parse`
> 首页先拦截并提示「地址格式不正确」，连接层 runCatching 兜底，新增 `MolinkAddressTest`。
> 隐藏会话降载（0.12.57 / 12057）：会话页把「我在看」租约发给主机（`video-push`
> `on`/`off`，10 s 续约一次，主机 15 s 过期）。回首页、切后台、锁屏都发 `off`，
> 主机随即停止向该会话推帧；回会话发 `on` 并重挂表面请求关键帧。实测（模拟器 molink2
> + `--no-capture` 24 fps 彩条宿主 40731）：在看时主机 `frames_sent` 48–49 帧/2 s、
> `kbps≈180 000`；按返回键后客户端 `video-push on=false sent=true`，两个窗口后
> `frames_sent=0 queue_depth=0 kbps=0`；按 Home 键同理（03:03:45 发 off，03:03:47 起
> 发送为 0）；回前台/返回会话 `on=true`，2–3 s 内恢复 24 fps、无重连、无黑屏。
> 观察：重新开启推流的那一个窗口主机按历史补帧（queue_depth 162–330、dropped 161–329），
> 随后恢复干净；客户端已请求关键帧，这段补帧是多余的，可留作主机侧后续优化。
> 会话列表重命名/排序/全部断开（0.12.58 / 12058）：卡片按显示名排序（小写比较，再按地址），
> 铅笔图标弹重命名对话框，名称写进最近连接列表（重启后仍在），改名后卡片保留灰色地址行，
> 会话页工具条同步换名；「全部断开」弹确认框后逐路关 socket。实测（molink2，40701 + 40731
> 两路）：`10.0.2.2:40701` 改名 `Desk-A` 后卡片从第 1 位落到第 2 位、工具条显示 `Desk-A`；
> force-stop 重启后最近连接仍为 `Desk-A`；全部断开后首页卡片归零、40731 宿主连接 2→0、
> 宿主 viewer 统计停止；`logcat -b crash` 0 行。
> 最近连接收藏（0.12.59 / 12059）：每行星标一键收藏，收藏项置顶（其余按上次连接倒序，
> 末位按地址稳定），标题右侧「N 个收藏置顶」；收藏写进 SharedPreferences，重启保留，
> 再次连接只刷新时间不掉星。实测（molink2）：40701 收藏后由第 2 位升到第 1 位、星标变实心，
> force-stop 重启后顺序仍在；取消收藏回到时间序；收藏 40731 后再连 40701（最新时间），
> 40731 仍在其上。`RecentHostsOrderTest` 4 例通过，`logcat -b crash` 0 行。
> 截图 `docs/screenshots/android-0.12.59-favorite-pinned-list.png`。
> 冷启动恢复上次会话（0.12.60 / 12060）：规则定为「只恢复一路、只恢复无需验证码的主机、
> 只在收到 welcome 后记录、手动断开即清记录」。上次连上的地址写进 SharedPreferences
> `last_session`（地址+显示名），冷启动时自动拨号并在首页卡片下提示「正在恢复上次的
> 会话」；主机完全不应答时首次连接只快速探三次后报「连接不上该主机」，不再误报凭据问题。
> 实测（molink2 + 本机 core 40701）：连接→force-stop→冷启动，卡片约 1 秒内「已连接 ·
> 1920×1080」，宿主 viewer 统计继续；改成未监听端口后冷启动显示恢复提示、约 20 秒停在
> 「连接不上该主机」（对端收到 3 次 `/api/device`）；改名 Desk-A 后记录同步；「断开」后
> 记录清空、再冷启动无会话卡片。`logcat -b crash` 0 行。截图
> 截图 `docs/screenshots/android-0.12.60-restore-hint.png`、`android-0.12.60-restored-connected.png`。
> 自动恢复开关（0.12.61 / 12061）：首页底部「启动时自动恢复上次会话」开关，默认开，存
> `last_session` 偏好 `auto_restore`；关闭只跳过冷启动拨号，恢复记录与最近连接都保留。
> 实测（molink2）：开 → 连接 40701 → force-stop → 冷启动卡片 `已连接 · 1920×1080`；
> 关 → `auto_restore=false`，force-stop 再启动无会话卡片；再开 → 冷启动恢复。`logcat -b crash`
> 0 行。截图 `docs/screenshots/android-0.12.61-restore-off.png`、`android-0.12.61-restore-switch.png`。
> 主机侧隐藏会话补帧（内核）：`video-push` 由 `off` 回 `on` 时把该会话游标推到最新
> 采集序号，流模式下等客户端已请求的关键帧（`rebase_pending`，2 s 超时退回正常路径），
> 隐藏期间采集的帧不再补发、也不再记为 `dropped`；续约（未离开）不触发。新增
> `tools/check_video_resume.py`：合成 24 fps 宿主、推流会话隐藏 8 s 再开，旧内核
> `queue_depth=214 dropped=213` FAIL，新内核 `queue_depth=2 dropped=0` PASS，恢复后
> 2 s 内 48–49 帧；`smoke_video_push.py` 仍 PASS，`molink-core-video-push-test` 32 检查 0 失败。
> 整机实测（molink2 + 本机 40761 合成 24 fps 宿主，0.12.61 客户端）：进会话后按返回键回首页
> 15 s，宿主 `frames_sent=0`；点「返回会话」后第一窗口 `dropped=0 queue_depth=2`、
> `frames_sent` 17→48→49，彩条画面正常显示、无黑屏、`logcat -b crash` 0 行。
> 多编码器并集（内核）：supervisor 从交集改为并集 + 覆盖（`capture/stream_routing.h`），
> 任一 viewer 可解的最高档做 primary、再选一路补覆盖；两路盖不住全部在看 viewer 时保持
> tiles；显式 `stream_codec` 仍严格 pin。帧路由改为 primary 优先（此前能解 primary 的
> viewer 反被降到 secondary）。单测 `stream_routing` 27 检查、`ctest` 84 项全通过（4 项
> 环境性跳过）。联调：合成源下两个 viewer（只报 VP9 / 只报 VP8）同时在线，新内核
> `stream choice=3 primary=3 secondary=4 usable=1`，旧发布内核同一组为 `stream choice=0`；
> 第三个 viewer 不报解码器时回到 `usable=0`。真实两路编码 + 两客户端同时出画未验证
> （本机无人值守时 portal 拒绝第二个 core 的 ScreenCast，合成源不经过流编码器）。
> 退出后守护（0.12.62 / 12062）：会话注册表由 Compose 上移到 `MoLinkApplication`，
> 有会话时前台服务 `SessionKeepAliveService`（specialUse）持有进程，通知「N 个会话
> 正在进行」并带「全部断开」；离开应用（Home、最近任务划掉）不再断连。实测（模拟器
> molink + 本机 core 40701）：连接后通知与 `dumpsys activity services` 的
> `isForeground=true` 就位；Home 后从最近任务划掉卡片，任务列表归零、进程仍在、
> 宿主 `/healthz` 仍 `sessions=1`、`host: hello` 计数不变；重新点图标只重建界面，
> 卡片直接「已连接 · 640×360」且无「正在恢复」提示。通知展开「全部断开」后宿主
> `sessions=0`、服务与通知消失、`last_session` 变空，冷启动首页不再自动拨号；
> 首页卡片「断开」同样停掉服务。授权回归（molink2）：未授权时服务仍在前台、
> 通知被系统抑制；首个会话触发的系统对话框点「Allow」后通知立刻补发，第二路加入时
> 文案由「1 个会话」变「2 个会话」；划掉任务后两路仍在（宿主 `sessions=2`），
> 重开首页两张卡片、无恢复提示。`logcat -b crash` 0 行。
> 设置页（0.12.63 / 12063）：首页齿轮 → 设置，三项。「显示方式」适应屏幕/铺满屏幕共用
> `render/PictureGeometry`（单测 4 例），铺满按比例裁剪且指针映射同源；「视频解码」关闭后
> hello 不声明 h264/vp9/vp8（`hello stream=false`），只走静态画面；「仅 Wi-Fi 传文件」在
> 文件入队前拒绝移动网络。实测（molink2）：铺满 `crop=1080:2340:0:0`、适应 1080×608 + 黑边
> 866/866；解码开关写进下一份 hello（08:50:53 true / 08:54:42 false）；3G 下点下载提示
> 「已开启「仅 Wi-Fi 传文件」…」且无任务行；`app_settings.xml` 重启保留。
> 未验证：本机 core 始终走 tile（宿主 `stream=0`），关闭解码后宿主停发流需真实捕获宿主；真机未走查。
> 触控板模式（0.12.64 / 12064）：设置页「触控方式」直接指针/触控板。触控板按下不发给宿主，
> 滑动按画面尺寸换算相对移动（0..1 夹取），青色圆环画指针；轻点＝指针处单击、长按 520 ms
> ＝指针处右键；双指滚动/捏合不变；直接指针语义未变（按下即左键、绝对移动）。换算抽到
> `render/TrackpadPointer.step`（单测 4 例）。实测（molink2 + 记录型假宿主 40799）：
> 触控板滑动 300→700/1000→1400，宿主收到 21 条 `k:"move"`（x 0.512→0.860、y 0.523→1.0
> 触底夹取）、0 条 `k:"button"`；点一下＝`move 0.86032,1` + `button 1 down/up`（指针处）；
> 长按＝`button 3 down/up`；切回直接指针后同一手势为 `move 0.27778,0.22016` + `button 1 down`
> →绝对 move→`button 1 up`。`testDebugUnitTest` 7 套件 36 例 0 失败。截图
> `docs/screenshots/android-0.12.64-trackpad-setting.png`、`android-0.12.64-trackpad-cursor.png`。
> 发布 0.12.64（`android-0.12.64` 指向 4c913d2）：`android-native` 工作流 3m28s 成功，两个资产
> 各 10 659 520 字节；经 ghfast 镜像取 arm64 资产，`unzip -t` 无错、sha256 `9376c306…0b7bcf`、
> versionCode 12064、versionName 0.12.64、证书 SHA-256 `c73b2252…`（同 0.12.53/0.12.54 一把钥）。
> 模拟器 molink2 覆盖安装 Success，`firstInstallTime` 保留（2026-12-03 17:13:57）、
> `lastUpdateTime` 2026-12-04 10:17:11；冷启动恢复会话「已连接 · 640×360」，进会话
> 16 fps / 2639 KB/s、`640x360 · deflate-bgra` 彩条画面与触控板圆环正常，`logcat -b crash` 0 行。
> 截图 `docs/screenshots/android-0.12.64-release-home.png`、`android-0.12.64-release-session.png`。
> 会话屏幕常亮（0.12.65 / 12065）：设置页「屏幕常亮」默认开；会话页 composition 期间加
> `FLAG_KEEP_SCREEN_ON`，离开会话页即清，首页/设置按系统熄屏时间。实测（molink2，屏超时
> 5 s、stay_on=0）：首页 12 s `mWakefulness=Asleep`；会话页 12 s 仍 `Awake`；关闭后会话页
> 12 s 熄屏，`app_settings.xml` 中 `keep_awake_in_session` false/true 写入正确；`logcat -b
> crash` 0 行。截图 `docs/screenshots/android-0.12.65-*.png`。
> 发布 0.12.65（`android-0.12.65` 指向 621120e）：`android-native` 工作流 2m54s 成功，两个资产
> 各 10 661 372 字节（sha256 `d71431b8…ed307`）；经 ghfast 镜像取 arm64 资产逐字节一致，
> `unzip -t` 无错，versionCode 12065 / versionName 0.12.65，证书 SHA-256 `c73b2252…`（同一把钥）。
> 模拟器 molink2 覆盖安装 Success，`firstInstallTime` 保留（2026-12-03 17:13:57）、
> `lastUpdateTime` 2026-12-04 11:35:15；冷启动恢复会话「已连接 · 640×360」，进会话彩条画面正常。
> 发布包上复测屏幕常亮（屏超时 5 s、stay_on=0）：会话页 12 s `mWakefulness=Awake`、
> `mHoldScreenWindow` 为本应用窗口；系统返回回首页后 `mHoldScreenWindow=null`、10 s 后 `Asleep`；
> `logcat -b crash` 0 行。截图 `docs/screenshots/android-0.12.65-release-home.png`、
> `android-0.12.65-release-session.png`。
> 会话内输入验证码（0.12.66 / 12066）：主机空闲自锁、或手机拿不到宿主的本机会话凭据时，
> 连接以 `host_locked` / “不接受本机自动获取连接凭据”停在失败态；此前只能回首页重填地址和
> 验证码，失败卡片上的「重试」还会用同一个空码再失败一次。现在会话页失败态与底部横幅都给
> 「输入验证码」，弹输入框（普通键盘：长期码是字母数字），提交后 `MolinkConnection.submitCode`
> 记住该码、从头发起一次连接（hello 带 `token`），成功后同一页面直接出画面。码只存在内存
> （`SessionRuntime.code`），带码的会话不再写进 `last_session`，冷启动不会被反复自动拨号。
> 判定同时收紧：`/api/device` 的 403/423、以及宿主直接关闭非本机 HTTP 请求
> （`unexpected end of stream`）都算“需要验证码”，只有真正连不上才提示主机离线；新增诊断行
> `device probe failed: <异常类型>: <消息>`。实测（molink2 + 本机合成宿主 0.12.56，
> `--no-capture`、`allow_remote_access=1`，从 `192.168.2.112:40771` 连）：无码连接 → 失败页
> “这台主机不接受本机自动获取连接凭据，请输入主机屏幕上显示的验证码。”+「重新连接」「输入验证码」；
> 点后者弹框输入长期码后 `code submitted (32 chars)` → `hello` → `surface 640x360 ready` →
> 帧 `deflate-bgra 640x360`，工具条 `192.168.2.112:40771` / `640×360 · deflate-bgra · 25 fps ·
> 4125 KB/s`，彩条画面正常；`last_session.xml` 仍是 `10.0.2.2:40701`，`logcat -b crash` 0 行，
> `testDebugUnitTest` 通过。未验证：`host_locked`（宿主空闲锁）一档只有文案映射，未在会自锁的
> 真实宿主上复现。截图 `docs/screenshots/android-0.12.66-needs-code.png`、
> `android-0.12.66-code-dialog.png`、`android-0.12.66-code-connected.png`、
> `android-0.12.66-code-toolbar.png`。
> 发布 0.12.66（`android-0.12.66` 指向 a1b1e54）：`android-native` 工作流 2m38s 成功
> （run 47266303924，04:24:10Z→04:26:48Z），两个资产各 10 667 260 字节；经 ghfast 镜像取
> arm64 资产，sha256 `ae47b78b…3b42` 与 release asset digest 一致，`unzip -tq` 无错，
> versionCode 12066 / versionName 0.12.66，证书 SHA-256 `c73b2252…`（同一把钥）。模拟器
> molink2 覆盖安装 Success，`firstInstallTime` 保留（2026-12-03 17:13:57）、`lastUpdateTime`
> 2026-12-04 12:27:28；冷启动自动恢复会话「已连接 · 640×360」。发布包上复测验证码流程：
> 连 `192.168.2.112:40771` 无码 → 失败页 +「输入验证码」；输入长期码后 `code submitted
> (32 chars)` → `surface 640x360 ready` → `deflate-bgra` 帧，工具条 `640×360 · deflate-bgra ·
> 24 fps · 3960 KB/s`，`logcat -b crash` 0 行。截图 `docs/screenshots/android-0.12.66-release-home.png`、
> `android-0.12.66-release-needs-code.png`、`android-0.12.66-release-code-dialog.png`、
> `android-0.12.66-release-session.png`。
> 首页会话列表「全部 / 仅活动」（0.12.69 / 12069）：列表头下方两枚药丸筛选片，只统计
> 有画面可看的会话（已连接/连接中/重连中），失败与空闲的折叠起来；筛选片只在确有卡片被
> 藏起时出现，折叠后为空会说明去哪看，且单张失败卡片也不至于把入口一起藏掉（首版即踩）。
> 选择写 `app_settings` 的 `session_filter`，杀进程后仍在。实测（molink2 + 本机 core
> 40701）：连两路（40701 已连接、40799 拒绝连接），「全部 · 2 / 仅活动 · 1」，选仅活动后
> 只剩已连接卡片、列表头仍显示总数 2；force-stop 后重启再连一路失败宿主，筛选片仍是
> 选中的「仅活动」、失败卡隐藏（`app_settings.xml` `session_filter=active`）；只剩失败
> 卡片时出现「没有进行中的会话…」与两枚筛选片，点「全部」恢复失败卡片并可重试/断开，
> pref 回到 `all`；`logcat -b crash` 0 行。`testDebugUnitTest` 10 套件 49 例 0 失败
> （新增 SessionFilterTest 4）。截图 `docs/screenshots/android-0.12.69-sessions-all.png`、
> `-sessions-active.png`、`-sessions-active-persisted.png`、`-sessions-active-empty.png`。
> 发布 0.12.69（`android-0.12.69` 指向 1ea6d10）：`android-native` 工作流 3m31s 成功
> （run 47285175794），两个资产各 10 674 944 字节（sha256 `8f6b0d4c…`）。经 ghfast 镜像
> 取 arm64 资产逐字节一致，`unzip -tq` 无错，versionCode 12069 / versionName 0.12.69，证书
> SHA-256 `c73b2252…`（同一把钥）。模拟器 molink2 覆盖安装 Success，`firstInstallTime` 保留
> （2026-12-03 17:13:57）、`lastUpdateTime` 14:59:51；冷启动自动恢复会话 `已连接 · 1920×1080`，
> 再连一个失败地址后出现「全部 · 2 / 仅活动 · 1」，`logcat -b crash` 0 行（会话画面为本机
> x11-shm 采集的黑桌面，属已知宿主限制）。截图 `docs/screenshots/android-0.12.69-release-home.png`、
> `android-0.12.69-release-session.png`。
> 会话页输入两步验证动态码（0.12.70 / 12070）：主机开 TOTP 时 hello 回 `totp_required`，此前被
> 当成“当前版本暂不支持”停在失败页。现在 `totp_required`/`invalid_totp` 归入可补凭据的失败态，
> 会话失败页与底部横幅给「输入动态码」，弹框只收 6 位（`TotpCode.normalize` 去空格/连字符，
> 满 6 位才可提交），提交后带 `hello.totp` 从头重连；码只在内存，收到 welcome 或 invalid_totp
> 即清空。实测（molink2 + 本机合成宿主 0.12.56 端口 40791，`--no-capture`、
> `allow_remote_access=1`、本机 `/api/2fa` 开启 TOTP）：从 `192.168.2.112:40791` 连 → 先提示
> 「这台主机不接受本机自动获取连接凭据…」→ 填单次验证码后「主机开启了两步验证，请输入验证器
> 上的 6 位动态码。」→ 输错回「动态码不正确或已过期…」→ 输入当前动态码
> `totp submitted (6 digits)` → `hello … totp=true` → 彩条画面，工具条 `640×360 · 24fps` /
> `3.9MB/s · 延迟1ms`，`logcat -b crash` 0 行。`testDebugUnitTest` 11 套件 54 例 0 失败
> （新增 TotpCodeTest 5）。注意：手机连 `10.0.2.2` 拿的是 `/api/device` 本机会话令牌，宿主按
> 会话令牌免第二因子放行，测 TOTP 必须走宿主的局域网地址 + 验证码。
> 发布 0.12.70（`android-0.12.70` 指向 0b484cf）：`android-native` 工作流 3m25s 成功
> （run 47293890492），两个资产各 10 678 096 字节（sha256 `c7d4f34e…`）。经 ghfast 镜像取
> arm64 资产，大小与 release digest 一致、sha256 同为 `c7d4f34e…`，`unzip -tq` 无错，
> versionCode 12070 / versionName 0.12.70，证书 SHA-256 `c73b2252…`（同一把钥）。模拟器
> molink2 覆盖安装 Success，`firstInstallTime` 保留（2026-12-03 17:13:57）、`lastUpdateTime`
> 16:06:49；发布包上复测同上整条 TOTP 流程，工具条 `640×360 · 25fps` / `4.0MB/s · 延迟1ms`，
> `logcat -b crash` 0 行。截图 `docs/screenshots/android-0.12.70-release-home.png`、
> `android-0.12.70-totp-{prompt,dialog,invalid,connected}.png`。
> 下一步：真机走查（触控板手感、中文输入法、arm64 安装）仍缺实体手机；可从「常驻通知渠道」
> 「会话列表按状态分组」「桌面端遗留（拖动断线、多编码器双客户端实测）」里挑一项；另：
> 连到 `allow_remote_access=0`（宿主默认）时 `/api/device` 会一直超时，失败文案应指向“在主机上
> 允许局域网访问”，目前只说“连接不上该主机”。
> 网络延迟显示（0.12.67 / 12067）：会话的 `ping` 一直带着自己的时间戳，主机的 `pong`
> 会原样回传，但客户端把 `pong` 丢掉了、`viewer` 统计里的 `rtt` 还是写死的 0。现在用回传
> 时间戳算真实往返（`net/Latency.kt`，纯函数可单测：异常/过期样本丢弃、四次平滑），工具条
> 显示「延迟Nms」并按 80/250 ms 分绿/琥珀/红三档，`viewer` 统计上报实测 rtt（主机据此做
> 码率降档）。工具条原本一行塞不下（分辨率·解码名·fps·速率），改为两行短格式：第一行
> 分辨率·fps，第二行 速率·延迟；解码名移到画质面板的「当前解码」（0.12.66 前只在流模式
> 才显示，现在静态 tile 也显示）。实测（molink2 + 本机合成宿主 0.12.56 经 `40782` 转发到
> `40781`，`--no-capture` 彩条）：直连 `rtt 1ms`、工具条 `640×360 · 25fps / 4.0MB/s ·
> 延迟2ms` 青色无截断；转发加 60 ms/向 → `rtt 194/103ms`、平滑 131 → 琥珀「延迟131ms」；
> 加 300 ms/向 → `rtt 500/647ms`、红「延迟275ms」；主机诊断日志出现
> `transport.rtt peer=127.0.0.1 rtt_ms=543/600/563` 与 `quality.qos action=down
> reason=rtt`（此前 rtt 恒为 0，主机看不到链路时延）。`testDebugUnitTest` 9 套件 45 例 0 失败
> （新增 LatencyTest 7、StatsFormatTest 2），`logcat -b crash` 0 行。未验证：真机上
> 无 Wi-Fi 的蜂窝链路实测（模拟器 3G 只到本机）。截图
> `docs/screenshots/android-0.12.67-latency-local.png`、`-latency-amber.png`、
> `-latency-red.png`、`-quality-panel.png`。
> 发布 0.12.67（`android-0.12.67` 指向 2d21874）：`android-native` 工作流 3m26s 成功
> （run 47273066444），两个资产各 10 669 136 字节（sha256 `3ce27c18…a9b2fc06`）。
> 经 ghfast 镜像取 arm64 资产逐字节一致（sha256 同为 `3ce27c18…`），`unzip -tq` 无错，
> versionCode 12067 / versionName 0.12.67，证书 SHA-256 `c73b2252…`（同一把钥）。模拟器
> molink2 覆盖安装 Success，`firstInstallTime` 保留（2026-12-03 17:13:57）、`lastUpdateTime`
> 2026-12-04 13:25:50；冷启动自动恢复会话，工具条 `640×360 · 24fps` / `3.9MB/s · 延迟1ms`
> （青色、无截断），`logcat -b crash` 0 行。截图
> `docs/screenshots/android-0.12.67-release-session.png`。
> 通知权限引导（0.12.68 / 12068）：Android 13+ 常驻通知要运行时权限，此前第一个会话弹一次、
> 被拒后每多一路会话又弹一次（系统静默拒绝），首页也不说明为什么通知栏空着。现在系统请求只在
> 本进程第一次出现会话时弹一次；被拒或用户在设置里关掉通知时，首页会话列表下方出现「通知权限
> 未开启」卡片（后台可能被回收、开启后可从通知一键全部断开）与「去开启」直达本应用通知页；
> 从系统页返回重新读取开关，若已开启则让前台服务重发通知。实测（molink2 + 本机 core 40701）：
> 拒绝 → 红框卡片 +「去开启」；点开后是 moLink 通知页（开关关、提示未允许）；打开开关返回 →
> 卡片消失，`dumpsys notification` 出现 `channel=molink_sessions importance=2 category=service
> actions=1`，通知栏「moLink 会话保持连接 / 1 个会话正在进行，点击返回」；同一进程再连第二路
> （40731 未监听）不再弹权限框；`logcat -b crash` 0 行。截图
> `docs/screenshots/android-0.12.68-notify-denied-home.png`、`-notify-settings.png`、
> `-notify-granted-home.png`、`-notify-granted-shade.png`、`-notify-two-sessions.png`。
> 发布 0.12.68（`android-0.12.68` 指向 f6f976e）：`android-native` 工作流 2m41s 成功
> （run 47278936980），两个资产各 10 671 976 字节（sha256 `250672d4…0c45cf`）。经 ghfast 镜像
> 取 arm64 资产逐字节一致，`unzip -tq` 无错，versionCode 12068 / versionName 0.12.68，证书
> SHA-256 `c73b2252…`（同一把钥）。模拟器 molink2 覆盖安装 Success，`firstInstallTime` 保留
> （2026-12-03 17:13:57）、`lastUpdateTime` 14:15:36；冷启动自动恢复会话 `已连接 · 640×360`，
> 首页无权限提示卡，`dumpsys notification` 有 `channel=molink_sessions category=service actions=1`
> 记录，`logcat -b crash` 0 行。截图 `docs/screenshots/android-0.12.68-release-home.png`。
> 主机未开局域网访问时的失败文案（0.12.71 / 12071）：此前 `allow_remote_access=0` 的宿主把远端
> `/api/device` 在解析 HTTP 前直接断连（模拟器上表现为 `IOException: unexpected end of stream`），
> 客户端把它当“不接受自动凭据”，给出「请输入主机屏幕上显示的验证码」——而该主机的 WebSocket 同样
> 在 accept 时被策略关闭，输码永远连不上，随后还按 15 次退避空转。现在 `net/HostRefusal.kt` 把
> 三种回答分开：`403 remote_access_disabled`（明确拒绝）、socket 未答即断（`unexpected end of
> stream` / `connection reset` / `broken pipe`，策略拒绝）、真正的超时或连接失败（不可达）。前两种
> 只给「主机拒绝了本机的连接…请在主机上确认『偏好设置 → 安全 → 允许局域网/IP 访问』已打开」与
> 「重新连接」，不再出验证码框、不再无限重连；带码连接在 `welcome` 之前被关闭时，会补探一次
> `/api/device`（2.5 s）区分“策略关闭”与“链路抖动”。实测（molink2，本机合成宿主 0.12.58 端口
> 40793，配置 `allow_remote_access=0`，局域网地址 `192.168.2.112:40793`）：空白码 → 直接出
> 上述文案，`logcat` `device probe failed: IOException: unexpected end of stream`，无验证码框；
> 填码 `123456` 再连 → `socket failed … http=null` 后 6 ms 出同一条文案（此前会一直「重连中」）；
> 假宿主回 `403 {"code":"remote_access_disabled"}`（与核心 `api.cpp` 的 access 中间件同体）→
> 「主机没有允许局域网访问…」；对照 `10.0.2.2:40793`（本机回环，允许）仍正常出画面；
> 停掉该核心后再连同一地址 → `ConnectException` → 「连接不上该主机…」（第三档）。
> 真机未验证：核心版本不同（部分构建只断连不回首）时文案都落在“拒绝/不可达”两档，语义仍正确。
> `testDebugUnitTest` 12 套件 59 例 0 失败（新增 HostRefusalTest 5），`logcat -b crash` 0 行。
> 发布 0.12.71（`android-0.12.71` 指向 b1a39ee）：`android-native` 工作流 7m53s 成功
> （run 47301169587），两个资产各 10 680 596 字节（sha256 `9219455c…`）。经 ghfast 镜像取
> arm64 资产，大小与 release digest 一致、sha256 同为 `9219455c…`，`unzip -tq` 无错，
> versionCode 12071 / versionName 0.12.71，证书 SHA-256 `c73b2252…`（同一把钥）。模拟器
> molink2 覆盖安装 Success，`firstInstallTime` 保留（2026-12-03 17:13:57）、`lastUpdateTime`
> 16:59:35；冷启动到首页（上一进程的会话已恢复为「已连接 · 640×360」，断开后无卡片），
> 发布包上重测一遍「局域网访问关闭」：`192.168.2.112:40793` → 「主机拒绝了本机的连接…」，
> `logcat` `IOException: unexpected end of stream`，`logcat -b crash` 0 行。截图
> `docs/screenshots/android-0.12.71-release-home.png`、`-release-lan-off.png`。
> 设备 ID 连接（0.12.72 / 12072）：首页输入框此前把 9 位 ID 当主机名交给 DNS，等于
> 不支持 ID 连接。现在 ID 走目录公开寻址 `GET <server>/v1/devices/public?id=` 换成当天
> 地址再连，重连重新解析（换 IP 也能连），解析结果缓存 45 s 避免重连风暴撞 20 次/分钟
> 限流；ID 判定只认发行字母表（不含 I/L/O/0/1），`localhost` 等小写主机名仍走 DNS。
> 内置目录 `https://molink.ssvr.top:28430` 的证书由 Cloudflare Origin CA 签发，网络
> 安全性配置只对该主机额外信任随包 CA；设置页新增「设备 ID 服务器」可换自建目录，留空
> 即内置。404/429/503/证书/网络分别给可操作文案，确定性的「不在线」不消耗重连次数。
> 顺带把裸地址默认端口从开发机的 40701 改成核心默认 28418。实测（molink2 + 本机
> molink-server 0.3.6 + 合成 core 0.12.56 注册 ID `HAE-SUP-XRM`）：输入 ID + 长期码 →
> `directory HAE-SUP-XRM -> 192.168.2.112:28418`、`surface 640x360 ready`、出帧，
> 工具条 `HAE-SUP-XRM / 640×360 · 24fps / 3.9MB/s · 延迟9ms`；内置目录查不存在的
> `ZZZ-ZZZ-ZZZ` → 「找不到这个设备 ID…」（TLS 信任链生效）；裸地址 `192.168.2.112`
> 连到 28418 并出画面。`testDebugUnitTest` 14 套件 70 例 0 失败，`logcat -b crash` 0 行。
> 截图 `docs/screenshots/android-0.12.72-id-*.png`。未验证：实体手机、自建 https 自签
> 证书、带码 ID 会话的冷启动恢复。
> 下一步：真机走查仍是唯一大缺口；再从「常驻通知渠道」「会话列表按状态分组」里挑一项，
> 或补「自建 https 目录的自签证书信任」。
> 发布 0.12.72（`android-0.12.72` 指向 4a2a39b，合并提交 PR #261）：`android-native` 工作流
> 3m38s 成功（run 47326909603），两个资产各 10 692 008 字节（sha256 `b86e5fff…`，两资产同一
> 摘要）。经 ghfast 镜像取 arm64 包，大小与 digest 一致、sha256 相同，`unzip -tq` 无错，
> versionCode 12072 / versionName 0.12.72，证书 SHA-256 `c73b2252…`（同一把钥）。模拟器
> 覆盖安装 Success，`firstInstallTime` 保留（2026-12-03 17:13:57）、`lastUpdateTime` 19:42:49；
> 发布包上复测 ID 连接：最近连接 `HAE-SUP-XRM` → `directory … -> 192.168.2.112:28418`、
> 输入长期码后出画面，工具条 `640×360 · 25fps / 4.0MB/s · 延迟8ms`，`logcat -b crash` 0 行。
> 截图 `docs/screenshots/android-0.12.72-release-id-home.png`、`…-release-id-session.png`。
> 多显示器切换（0.12.73 / 12073）：`welcome.displays`/`display_index` 与 `display` 消息进会话
> 状态，「画面」面板（原画质面板）在主机有多块屏时多出「显示器」栏：名字（缺省「显示器 N」）
> + 分辨率、主屏标注、当前项打勾，点一行发 `{"type":"display","index":N}`，确认前显示
> 「正在切换…」；单屏主机不出现该栏。切换是主机级的（面板写明影响所有会话），确认后会话
> 尺寸随新显示器更新，指针仍归一化发送。新增 `net/Displays.kt`（`HostDisplay`/`DisplayState`
> 纯逻辑）与 `tools/fake_display_host.py`（两屏假宿主，`/api/device` 发令牌 + 10 fps BGRA
> 瓦片）。实测（molink2 + 假宿主 40795，640×360 / 800×600）：主屏时工具条 `640×360`、深蓝
> 画面；面板两行、主屏打勾；点副屏 → logcat `display select 副屏 · 800×600 sent=true`、宿主
> `display: switch 0 -> 1`、`display now 副屏 · 800×600 of 2`，勾选移动、画面转紫、工具条
> `800×600 · 9fps`、首页卡片「已连接 · 800×600」；假宿主重启后 1/2/4 s 退避自动重连回主屏。
> 对照本机单屏 core 40701（1920×1080 vp9）：同一面板无显示器栏。`testDebugUnitTest` 15 套件
> 77 例 0 失败（新增 `DisplaysTest` 7），`logcat -b crash` 0 行。未验证：真实多显示器宿主
> （本机 x11-shm 单屏、Windows 虚拟机单块虚拟 VGA），主机侧 `select_display` 与切换后的
> 关键帧未端到端；热插拔只按协议构造。截图 `docs/screenshots/android-0.12.73-*.png`。
> 修复冷启动首帧打断 socket（0.12.74 / 12074）：瓦片渲染器的帧计数原先是 Compose 状态，
> socket 线程画第一帧时读写它抛 “Reading a state that was created after the snapshot was
> taken”，OkHttp 把监听器异常当 socket 失败，于是每次冷启动自动恢复先断一次再 500 ms 重连。
> 改为 `StateFlow` 计数 + 会话页在 UI 线程收进本地 Compose 状态（画布仍在 draw 作用域读，
> 只重绘不重组）；`socket failed` 日志同时带上异常栈。实测（molink2 + 假宿主 40795）：
> force-stop → 冷启动只有一次 `hello` 与首帧 `frame seq … applied=true`，无 `socket failed`、
> 无 `reconnect`，会话页画面继续随帧更新（两次截图 sha256 不同）；流模式对照（本机 core
> 40701 vp9）`decoded=60/120/180 dropped=0`，`logcat -b crash` 0 行。`testDebugUnitTest`
> 15 套件 77 例 0 失败。
> 发布 0.12.73（`android-0.12.73` 指向 60f5ff3，合并提交 PR #263）：`android-native` 工作流
> 2m40s 成功（run 47334567147），两个资产各 10 697 016 字节（sha256 `71767c0e…a428`）。经
> ghfast 镜像取 arm64 包，大小与 digest 一致、sha256 相同，`unzip -tq` 无错，versionCode 12073 /
> versionName 0.12.73，证书 SHA-256 `c73b2252…`（同一把钥）。模拟器 molink2 覆盖安装 Success，
> `firstInstallTime` 保留（2026-12-03 17:13:57）、`lastUpdateTime` 20:31:58；冷启动恢复会话后用
> 发布包复测显示器切换：面板两行 → 点副屏 → `display select 副屏 · 800×600 sent=true`、
> `display now 副屏 · 800×600 of 2`，工具条 `800×600 · 9fps / 16.5MB/s · 延迟2ms`，`logcat -b
> crash` 0 行。截图 `…-release-panel.png`。
> 发布 0.12.74（`android-0.12.74` 指向 797dc24，合并提交 PR #264）：工作流 3m00s 成功
> （run 47336111692），两个资产各 10 697 568 字节（sha256 `2f015884…1d8b`）。经 ghfast 镜像取
> arm64 包逐字节一致，`unzip -tq` 无错，versionCode 12074 / versionName 0.12.74，证书
> SHA-256 `c73b2252…`。模拟器覆盖安装 Success，`firstInstallTime` 保留、`lastUpdateTime`
> 20:42:27；发布包冷启动（流宿主 40701 自动恢复）：只有一次 `hello`，`socket failed` 计数 0，
> 无 reconnect；进会话 tile 帧 `applied=true`、`surface 1920x1080 ready`；再连假宿主 40795 复测
> 显示器：`display select 主屏 · 640×360 sent=true`、`display now 主屏 · 640×360 of 2`，工具条
> `640×360 · 10fps / 8.8MB/s · 延迟12ms`，`logcat -b crash` 0 行。截图
> `…-release-main.png`。
> 首页会话列表按状态分区（0.12.75 / 12075）：多路会话时卡片按「已连接 / 连接中 / 未连接」三档
> 分区，固定顺序（有画面的在前），组内仍按显示名排序；只有一档时不加小标题（否则只是重复筛选片
> 上的数字），两档以上才出现，标题颜色与状态点一致。判定抽到 `store/SessionGroups.kt`
> （`bucketOf`/`group` 纯函数）。实测（molink2 + 合成宿主 40731 + 只回升级不应答 hello 的宿主
> 40798 + 无监听 40799）：四路会话时首页依次「已连接 · 1」「连接中 · 1」（40798
> 「已建立连接，等待主机确认…」）「未连接 · 2」；点「仅活动」后只剩前两档、小标题仍在；
> `app_settings.xml` `session_filter` 写回 `all`/`active` 正确。「全部断开」后列表消失。
> `testDebugUnitTest` 16 套件 82 例 0 失败（新增 SessionGroupsTest 5），`logcat -b crash` 0 行。
> 截图 `docs/screenshots/android-0.12.75-groups-connecting.png`（三档）、`-groups.png`（两档）、
> `-groups-two.png`（已连接 + 连接中）、`-groups-active.png`（仅活动）。
> 发布 0.12.75（`android-0.12.75` 指向 29a1d80）：`android-native` 工作流 3m05s 成功
> （run 47382681271，17:02:46Z→17:05:51Z），两个资产各 10 697 644 字节（sha256 `101aa457…8e58c`，
> 两资产同一摘要）。经 ghfast 镜像取 arm64 包，大小与 digest 一致、sha256 相同，`unzip -tq` 无错，
> versionCode 12075 / versionName 0.12.75，证书 SHA-256 `c73b2252…`（同一把钥）。模拟器 molink2
> 覆盖安装 Success，`firstInstallTime` 保留（2026-12-03 17:13:57）、`lastUpdateTime` 01:06:20；
> 发布包冷启动自动恢复 40731「已连接 · 640×360」，再连只回升级的 40798 后出现
> 「已连接 · 1」「连接中 · 1」两档，`logcat -b crash` 0 行。截图
> `docs/screenshots/android-0.12.75-release-home.png`、`…-release-groups.png`。
> 自建 https 目录信任自签证书（0.12.76 / 12076）：设置页「设备 ID 服务器」新增「信任自签证书」
> 开关，开关随目录地址生效——只有自定义 https 目录能打开（http:// 地址与内置目录都置灰，
> 分别提示“不需要证书信任”“内置目录始终校验证书”）。是否放宽由纯函数
> `net/DirectoryTls.relaxedAllowed` 判定：内置 `molink.ssvr.top` 永远走系统信任库与随包 CA，
> 只有用户显式打开的自建 https 目录才换成接受任意自签链、跳过主机名校验的 OkHttp 客户端；
> 每次查询打印 `directory lookup <url> insecure=true/false`，可核对走的是哪个客户端。
> TLS 失败文案改为「ID 服务器的证书不受信任。若自建目录使用自签证书，请在设置里打开
> 「信任自签证书」。」，不再让人去换证书或改用 http。
> 实测（模拟器 molink2 + 本机自签 HTTPS 目录 `https://10.0.2.2:28443`，证书 CN/SAN=10.0.2.2，
> 返回 `10.0.2.2:40731` 的合成 24 fps 宿主）：开关关 → 会话页上述文案，logcat
> `insecure=false` + `java.security.cert.CertPathValidatorException: Trust anchor for
> certification path not found`；打开开关后重试 → `insecure=true`、
> `directory HAE-SUP-XRM -> 10.0.2.2:40731`、`hello stream=true push=true`，卡片
> 「已连接 · 640×360」，会话页彩条画面与工具条 `640×360 · 24fps / 3.9MB/s · 延迟1ms`。
> 反向验证内置目录没被放宽：把目录改回内置、开关仍开，查不存在的 `ZZZ-ZZZ-ZZZ` →
> `directory lookup https://molink.ssvr.top:28430 insecure=false`，真实 404 文案
> 「找不到这个设备 ID…」。
> `testDebugUnitTest` 17 套件 87 例 0 失败（新增 `DirectoryTlsTest` 5），`logcat -b crash` 0 行。
> 未验证：实体手机；自签证书按“接受该主机的任意证书”实现（不做指纹固定），主机名不匹配的
> 自签场景因此一并放行，属开关语义的一部分。截图
> `docs/screenshots/android-0.12.76-trust-off.png`、`…-trust-setting.png`、
> `…-trust-connected.png`、`…-trust-builtin.png`。
> 发布 0.12.76（`android-0.12.76` 指向 ccb14f5）：`android-native` 工作流 2m26s 成功
> （run 47390673403，17:51:26Z→17:53:52Z），两个资产各 10 701 464 字节
> （sha256 `b203ea4a…a3a4f8`，两资产同一摘要）。经 ghfast 镜像取 arm64 包，大小与 digest 一致、
> sha256 相同，`unzip -tq` 无错，versionCode 12076 / versionName 0.12.76，证书
> SHA-256 `c73b2252…`（同一把钥）。模拟器 molink2 覆盖安装 Success，`firstInstallTime` 保留
> （2026-12-03 17:13:57）、`lastUpdateTime` 01:55:14；发布包上重建自签目录场景：设置里填回
> `https://10.0.2.2:28443`（开关仍开）→ `insecure=true`、`directory HAE-SUP-XRM ->
> 10.0.2.2:40731`、`hello stream=true push=true`、卡片「已连接 · 640×360」、会话页彩条
> `frame seq=27000 … applied=true`，`logcat -b crash` 0 行。截图
> `docs/screenshots/android-0.12.76-release-session.png`。
> 文件传输任务列表跟随最新一行（0.12.77 / 12077）：面板底部队列框只有约 3 行高，从文件列表
> 连续点下载时新任务排到视口下方，也没有任何提示说明还有几条——旧版截图里只能看到最早的
> a1/a2，a3 被裁掉一半、a4 完全看不见。现在队列标题显示「传输任务 · N · 进行中 M」，并在新任务
> 加入或状态变化时滚到底部（只有进度刷新不滚动，往回看旧行不会被拽走），框高 132→150 dp。
> 实测（molink2 + 本机 core 40701，`/home/zwy/!q` 下 4×25 MB + 1×400 MB）：0.12.76 连点
> 四个 25 MB，队列区只有 a1、a2 与半行 a3、无标题（`android-0.12.77-queue-before.png`）；
> 0.12.77 点 400 MB 文件后 0.5 s 队列「传输任务 · 1 · 进行中 1」、行内
> 「a5.bin 10% · 40.3 MB/400.0 MB」与「取消」完整可见（`…-queue-running.png`）；连续五次
> 下载结束时队列停在最新一行 a5（`…-queue-follow.png`）。
> 顺带把设置页「信任自签证书」的可点击判断与地址校验都收到 `DirectoryTls`
> （`switchAvailable` / `hasHttpScheme` / `isHttps`）：手输 `HTTPS://` 不再被保存对话框拒绝，
> 显式填内置目录时开关置灰并说明「内置目录始终校验证书」（实测填 `HTTPS://10.0.2.2:28443`
> 保存成功、开关变可用；清空后回到内置目录、开关置灰，截图
> `android-0.12.77-settings-https-upper.png`）。`testDebugUnitTest` 17 套件 89 例 0 失败
> （新增 2 例），`logcat -b crash` 0 行。
> 发布 0.12.77（`android-0.12.77` 指向 4f6e46c）：`android-native` 工作流 2m39s 成功
> （run 47399433800），两个资产各 10 702 140 字节。经 ghfast 镜像取 arm64 包，sha256
> `442d38f5…3127d6`，`unzip -tq` 无错，versionCode 12077 / versionName 0.12.77，证书
> SHA-256 `c73b2252…`（同一把钥）。模拟器覆盖安装 Success（先遇 `not enough space`，清空
> `/sdcard/Download/moLink` 旧测试文件后成功），`firstInstallTime` 保留（2026-12-03 17:13:57）。
> 发布包上复测队列：点 400 MB 文件后队列「传输任务 · 1 · 进行中 1」、行内
> 「a5.bin 13% · 52.8 MB/400.0 MB」与「取消」完整可见（`…-release-queue.png`），
> `logcat -b crash` 0 行。
> 应用图标与启动画面（0.12.78 / 12078）：`AndroidManifest` 之前用系统默认图标
> （`@android:drawable/sym_def_app_icon`），桌面/抽屉里是通用机器人；现在换成自适应图标
> （画布渐变底 + 强调色显示器与挖空光标，另含 Android 13 单色版面与圆形版），
> Android 12+ 启动页由主题给出（`windowSplashScreenBackground` 画布色、
> `windowSplashScreenAnimatedIcon` = 自适应图标），`windowBackground` 从纯黑改画布色。
> 实测（molink2）：`aapt2 dump badging` 的 `application-icon-*` 指向
> `res/mipmap-anydpi-v33/ic_launcher.xml`；应用抽屉图标为深色圆底 + 青色显示器 + 光标、
> 标签 moLink；冷启动连拍第 2–3 帧为启动画面、第 4 帧进首页，`logcat -b crash` 0 行；
> `testDebugUnitTest` 17 套件 89 例 0 失败。坑：`windowSplashScreenAnimatedIcon` 指普通
> VectorDrawable 时系统取不到图标（`SplashScreenView: Icon: view: null drawable: null`），
> 只有指 `@mipmap/ic_launcher` 才显示。截图
> `docs/screenshots/android-0.12.78-icon-drawer.png`、`…-icon-zoom.png`、`…-splash.png`、`…-home.png`。
> 发布 0.12.78（`android-0.12.78` 指向 bd2f8cf）：`android-native` 工作流 2m37s 成功
> （run 47407869255，19:23:51Z→19:26:28Z），两个资产各 10 707 596 字节
> （sha256 `fbd6814e…5a261b`，两资产同一摘要）。经 ghfast 镜像取 arm64 包，大小与 digest
> 一致、sha256 相同，`unzip -tq` 无错，versionCode 12078 / versionName 0.12.78，证书
> SHA-256 `c73b2252…`（同一把钥）。模拟器覆盖安装 Success，`firstInstallTime` 保留
> （2026-12-03 17:13:57）、`lastUpdateTime` 03:26:57；发布包冷启动连拍第 2–3 帧为启动画面
> （画布色 + 居中显示器图标）、第 4 帧进首页，应用抽屉图标与 debug 包逐像素一致
> （md5 `dae4151c…`），`logcat -b crash` 0 行。截图
> `docs/screenshots/android-0.12.78-release-splash.png`、`…-release-home.png`。
> 下一步：真机走查仍是唯一大缺口；「首页空状态引导」已完成，功能候补「组合键条补充常用快捷键」，
> 再之后可做扫码连接（相机权限 + 扫码库）。
> 首页空状态引导（0.12.79 / 12079）：全新安装的首页只有一行灰字「还没有最近连接」，等于不说
> 怎么开始。现在换成引导卡：笔记本图标 + 「连接第一台主机」+ 三步（第 1 步说明电脑首页有设备 ID
> 或 IP 地址，第 2 步说填进来点「连接」，第 3 步说有验证码填第二栏、连上后画面在这里），末尾一行
> 注明只填 IP 时默认端口 28418、电脑端要在 偏好设置 → 安全 里允许局域网/IP 访问。序号是 18 dp
> 圆底徽标，正文 12 sp、行高 17 sp。只在「没有最近连接且没有会话」时出现；有会话但最近连接还没
> 落盘时改为一句「之后可一键重连或收藏置顶」；有最近连接则不再出现。
> 实测（molink2，`pm clear` 后冷启动）：三步各一行、页脚折两行无截断（截图
> `android-0.12.79-empty-guide.png`）；连 10.0.2.2:40701 后返回首页，引导消失，出现
> 「进行中的会话 · 1」与「最近连接 / 上次连接 · 今天 04:03」（`…-home-recents.png`）；系统字号
> 放大到 1.3 倍再冷启动，卡片随文字加高、无裁切无重叠（`…-empty-guide-font130.png`）；
> `logcat -b crash` 0 行，`testDebugUnitTest` 17 套件 89 例 0 失败。未验证：实体手机。
> 发布 0.12.79（`android-0.12.79` 指向 6776e83）：`android-native` 工作流 3m56s 成功
> （run 47415083478，20:05:58Z→20:09:54Z），两个资产各 10 709 516 字节
> （sha256 `cb2a75a0…782ce`，两资产同一摘要）。经 ghfast 镜像取 arm64 包，大小与 digest 一致、
> sha256 相同，`unzip -tq` 无错，versionCode 12079 / versionName 0.12.79，证书 SHA-256
> `c73b2252…`（同一把钥）。模拟器覆盖安装 Success，`firstInstallTime` 保留（2026-12-03
> 17:13:57）、`lastUpdateTime` 04:10:41；发布包冷启动（数据已清，等同全新安装）显示引导卡
> （`…-release-home.png`），输入 10.0.2.2:40701 后进入会话页 `已连接 · 0×0`（本机宿主 x11-shm
> 无画面，属已知采集限制），通知权限对话框实为首次会话触发，允许后回到会话，`logcat -b crash`
> 仍只有旧的一次 toybox `grep` 段错误（`uiautomator dump` 时代码 grep 崩溃），应用 0 崩溃。
> 组合键条补常用快捷键（0.12.80 / 12080）：组合键条原本把九个功能键和九个组合塞在同一行
> 横向滚动里，箭头键就占满整行，Ctrl+W 这类要滑过一排方向键才找得到。现在拆成三行：修饰键、
> 功能键（Esc/Tab/Enter/⌫/Del/方向键）、组合键各一行，组合键独立滚动并在标题写明「快捷键行
> 可左右滑动」；新增 Ctrl+S / Ctrl+F / Ctrl+W / Alt+Esc / Win+E。同时把按键内边距 12→9 dp、
> 间距 6→4 dp，1080 宽屏上九个功能键正好排满一行、右边缘留 6 dp，不再出现半个「→」。
> 实测（molink2 + 记录型假宿主 40801，`video_push false` 只记输入）：组合键条三行同屏、标题
> 一行不换行（截图 `android-0.12.80-key-strip.png`），滑动后可见 Ctrl+W / Ctrl+Shift+Esc /
> Alt+Tab / Alt+Esc / Alt+F4 / Win+D / Win+E（`…-key-strip-chords.png`）；点 Ctrl+S、Ctrl+W、
> Alt+Esc、Win+E 假宿主各收到一条 `input` 批量，事件为
> `ControlLeft down → KeyS/KeyW down/up → ControlLeft up`（Win+E 为 MetaLeft，Alt+Esc 为
> AltLeft+Escape），客户端日志 `chord ControlLeft+KeyS sent=true` 等 4 条；系统字号 1.3 倍时
> 标题仍一行、按键文字都在框内，行内横向滚动而非截字（`…-key-strip-font130.png`）。
> `testDebugUnitTest` 17 套件 89 例 0 失败，`logcat -b crash` 0 行。未验证：实体手机。
> 发布 0.12.80（`android-0.12.80` 指向 f2d5b4d）：`android-native` 工作流 2m53s 成功
> （run 47423610919，20:56:19Z→20:59:12Z），两个资产各 10 709 760 字节
> （sha256 `7777b52b…313f`，两资产同一摘要）。经 ghfast 镜像取 arm64 包，大小与 digest 一致、
> sha256 相同，`unzip -tq` 无错，versionCode 12080 / versionName 0.12.80，证书 SHA-256
> `c73b2252…`（同一把钥）。模拟器覆盖安装 Success，`firstInstallTime` 保留（2026-12-03
> 17:13:57）、`lastUpdateTime` 05:01:26；发布包上连记录型假宿主重开组合键条，三行同屏、标题
> 「组合键 · 快捷键行可左右滑动」，点 Ctrl+S 宿主收到 `ControlLeft down → KeyS down/up →
> ControlLeft up` 一条批量，`logcat -b crash` 仍只有 04:03 的旧 toybox `grep` 段错误，应用 0 崩溃。
> 截图 `docs/screenshots/android-0.12.80-release-key-strip.png`。
> 下一步：真机走查仍是唯一大缺口；功能候补「扫码连接」（相机权限 + 扫码库），或「会话列表按
> 状态分组」之外的常驻通知渠道细化。
> 扫码连接（0.12.81 / 12081）：电脑端设备卡右上二维码按钮 → 弹窗白底大二维码 +
> 「设备 ID / 局域网地址」两行；码里是
> `molink://connect?id=<9 位 ID>&host=<局域网 IP>&port=<端口>&name=<计算机名>`，不含验证码。
> 手机端首页「远程 ID / 地址」框右侧扫码图标 → 全屏扫码页：CameraX 预览 + 四角取景框，
> ZXing core 后台逐帧解（250 ms 一次）；权限被拒时改为说明卡，仍可「从相册选择」二维码
> 截图（系统照片选择器，零权限）。识别后先出确认卡（名称 / 设备 ID / 局域网地址 / 连接
> 地址），点「连接」才建会话：私有地址走局域网直连，公网地址或只有 ID 时走设备 ID 服务器；
> 非 moLink 二维码（网址、Wi-Fi 标签）直接拒绝。
> 实测：临时 core 40901（`--no-capture`，ID RS8-L2A-NZQ，192.168.2.112:40901）弹窗截图用
> 独立 ZXing 工具解出 `molink://connect?id=RS8L2ANZQ&host=192.168.2.112&port=40901&name=zwy-unbuntu26`；
> 同一张图推入模拟器相册，扫码页从相册选中 → `image decoded=… parsed=true`、确认卡
> `zwy-unbuntu26 / 192.168.2.112:40901 / 同一网络内直连` → 连接 → 验证码对话（主机不接受
> 本机自动凭据）→ `code submitted (32 chars)` → 首帧 `640x360 tiles=15 deflate-bgra applied=true`，
> 宿主 `/healthz sessions=1`，返回首页卡片 `zwy-unbuntu26 · 已连接 · 640×360`；相机权限拒绝
> 后同一条相册路径仍可连上，`logcat -b crash` 0 行。`testDebugUnitTest` 19 套件 97 例 0 失败
> （新增 ScanPayloadTest 8），前端 `scan-code` 6 例通过。截图
> `docs/screenshots/android-0.12.81-desktop-qr.png`、`…-scan-camera.png`、`…-scan-result.png`、
> `…-scan-denied.png`、`…-scan-session.png`、`…-home-after-scan.png`。未验证：实体手机相机实时
> 扫屏（模拟器虚拟场景放不进二维码，只证明预览与逐帧分析在跑）。
> 发布 0.12.81（`android-0.12.81` 指向 55c97238）：`android-native` 工作流 run 47432752821
> 成功，两个资产各 12 371 008 / 12 503 218 字节（arm64 sha256 `032e0cc2…19f6`）。经 ghfast
> 取 arm64 包大小与 digest 一致、`unzip -tq` 无错、versionCode 12081、证书 `c73b2252…`
> （同一把钥）。模拟器 `install -r` Success，`firstInstallTime` 保留（2026-12-03 17:13:57）；
> 发布包上重走相册扫码：识别 `RS8L2ANZQ / 192.168.2.112:40901 / zwy-unbuntu26` → 连接 +
> 长期码 → 首帧 `640x360 tiles=15 deflate-bgra applied=true`，宿主 `sessions=1`，
> `logcat -b crash` 应用 0 崩溃。
> 坑：系统照片选择器按图片时间排序、并缓存自己的库；`adb push` 的 PNG 带的是源文件时间，
> 会被排到一堆截图后面。`cp` 一份让 mtime 变新、广播 media scan、`am force-stop
> com.google.android.providers.media.module` 再重开，才稳定选中刚推的二维码（否则会选中
> 一张 App 截图，误报「没有找到二维码」）。
> 常驻通知渠道细化（0.12.82 / 12082）：此前所有会话共用一条低优先级静音通知，正文只有
> 「N 个会话正在进行」，哪一路断了、断在哪个地址都看不出来，点通知也只能回到首页。现在
> 每条会话一条通知（`noticeId` 按地址生成，地址不变则原地更新）：标题是显示名（无名字用
> 地址），正文是状态——`已连接 · 1920×1080` / `正在连接…` / `重连中 · 第 N 次` / `需要验证码` /
> `需要动态验证码` / `未连接`；分组头显示「N 个会话 · M 个需要处理」。点某一行进入该会话
> （不止一条会话时才出现行，单会话仍是原来那一条）；行内「断开」只关这一路，其它 socket
> 与画面不动。渠道拆成两个：`molink_sessions`（IMPORTANCE_LOW、静音、无角标）承载正常
> 会话与分组头，`molink_alerts`（IMPORTANCE_DEFAULT、有角标）只放需要用户处理的会话，
> 所以健康会话永远不响、失败会话响一次。会话状态由 `SessionRegistry` 用协程订阅（不在
> 组合期读），回首页/锁屏时通知也能反映「重连中」。
> 实测（molink2 + 本机 core 40701/40731 + 未监听 40799）：三路在线时
> `dumpsys notification` 三条 `pkg=com.molink.app`：`40799` 在 `molink_alerts`（importance=3）
> 正文 `未连接`，`40701`/`40731` 在 `molink_sessions` 正文 `已连接`、`已连接 · 640×360`，
> 分组头 `moLink 会话保持连接 / 3 个会话 · 1 个需要处理`；展开分组后点 `40731` 行 →
> logcat `open request handled: 10.0.2.2:40731 open=true`、会话页工具条
> `10.0.2.2:40731 / 640×360 · 25fps / 4.0MB/s · 延迟2ms`（在 40701 会话页上点则切到 40701，
> 走 singleTop 不重建）；行内「断开」点后该行消失、分组头回到 `2 个会话正在进行`，
> 两台宿主 `/healthz` 都是 `sessions=1`（只关了被点的那一路）；`logcat -b crash` 应用 0 崩溃，
> `testDebugUnitTest` 20 套件 103 例 0 失败（新增 SessionNoticesTest 6）。
> 坑：通知的 activity contentIntent 在这台模拟器上送达时 extras 为空（`am start --es` 同样的
> 参数则正常），改为 contentIntent → 服务（`ACTION_OPEN`）→ `requestOpen` + `startActivity`，
> 一条链路都能带地址；给通知设 `setGroup` 后，分组未展开时点某一行只会展开分组，展开后
> 再点才进会话（系统行为，与消息类应用一致）。
> 截图 `docs/screenshots/android-0.12.82-notice-group.png`（三路折叠）、`…-notice-expanded.png`
> （展开后的三行）、`…-shade-expanded.png`（行内「断开」按钮）、`…-row-opens-session.png`
> （点行进入 40731 会话）。
> 发布 0.12.82（`android-0.12.82` 指向 b6ce941a）：`android-native` 工作流 5m18s 成功
> （run 47441863998，22:51:33Z→22:56:51Z），两个资产 12 372 724 / 12 504 934 字节
> （arm64 sha256 `d75d5c28…8e75f`，与 release digest 一致）。经 ghfast 镜像取 arm64 包，
> `unzip -tq` 无错，versionCode 12082 / versionName 0.12.82，证书 SHA-256 `c73b2252…`
> （同一把钥）。模拟器 `install -r` Success，`firstInstallTime` 保留（2026-12-03 17:13:57）、
> `lastUpdateTime` 06:57:10；发布包冷启动恢复 40701 后再连 40731，`dumpsys notification`
> 两条会话通知 + 分组头 `2 个会话正在进行`，`logcat -b crash` 应用 0 崩溃。截图
> `docs/screenshots/android-0.12.82-release-notices.png`。
> 下一步：真机走查仍是唯一大缺口；功能候补「会话列表按状态分组的筛选记忆」「通知里直接
> 显示失败原因（现在只有一行状态，原因在会话页）」。
> 通知里的失败原因（0.12.83 / 12083）：此前失败会话在通知栏只写「未连接」，究竟是主机没开
> 局域网访问、地址打错还是设备 ID 查不到，要到会话页才看得到。现在 `ConnectionState.Failed`
> 带一个纯数据 `FailureKind`（Offline / AccessDenied / Directory / BadAddress / HostRefused），
> 通知行写成「未连接 · 连不上主机」「未连接 · 局域网访问关闭」「未连接 · ID 查不到地址」等，
> 展开后（`BigTextStyle`）显示会话页那句完整说明（含「偏好设置 → 安全 → 允许局域网/IP 访问」），
> 短行按 1080 px 通知宽度实测无省略号；需要验证码 / 动态码两档优先于原因（能靠输码解决）。
> 单会话时前台通知本身就是该会话（标题=显示名或地址，正文=状态，展开=原因，动作=断开，
> 失败用 `molink_alerts` 提醒渠道），不再只有「1 个会话正在进行」；多会话仍是分组头 + 每路一行，
> 前台通知回到分组头。顺带修掉地址型主机的标题与副标题重复同一地址（`10.0.2.2:40799 •
> 10.0.2.2:40…` 占掉一行宽度）。
> 实测（molink2 + 本机 core 40701/40731 + `allow_remote_access=0` 的 0.12.56 核心 40796 +
> 未监听 40799）：单路 40796 → `android.title=192.168.2.112:40796`、
> `android.text=未连接 · 局域网访问关闭`、`android.bigText` 为短行后换行接「主机拒绝了本机的
> 连接。请在主机上确认…」全文，渠道 `molink_alerts` importance=3、动作「断开」；点正文
> `open request handled: 192.168.2.112:40796 open=true` 进会话页，点「断开」后通知与前台服务
> 同时消失、首页卡片归零；三路时分组头 `3 个会话 · 2 个需要处理`，两行分别为
> 「未连接 · 局域网访问关闭」「未连接 · 连不上主机」，健康行仍在 `molink_sessions` importance=2；
> 单路健康 → `10.0.2.2:40731 / 已连接 · 640×360` 且静音。`testDebugUnitTest` 19 套件 105 例
> 0 失败（SessionNoticesTest 新增 2 例覆盖六种原因与重连原因过滤），`logcat -b crash` 应用 0 崩溃。
> 截图 `docs/screenshots/android-0.12.83-notice-reasons.png`、`…-notice-single-reason.png`、
> `…-home-reasons.png`。
> 未验证：真机（厂商通知样式、系统字号放大），以及 0.12.83 的发布包——本轮按发布纪律没有建
> `android-*` 单平台 tag/release，APK 只能挂在 v<版本> release 上。
> 通知里的重试（0.12.84 / 12084）：失败会话此前只有「断开」，想重连得点进会话页。现在
> 通知行按 `canRetry`（纯函数）决定是否给「重试」：只在会话真的在等待时出现——失败且不是
> 缺验证码/动态码，或正在退避重连；点击走服务 `ACTION_RETRY` → `SessionRegistry.retry(address)`，
> 只对 Failed/Reconnecting 生效，已连接的陈旧通知不会开出第二条 socket。单会话前台通知从
> intent 带上该标记，多会话每行各自判断；顺带给三个 PendingIntent 分开请求码
> （notice/stop/retry），此前 断开 与 打开 同用一个 id。
> 实测（molink2 + 0.12.56 合成宿主 40821）：连 `10.0.2.2:40821`（无监听）→ 通知行
> 「未连接 · 连不上主机」，展开可见「重试」「断开」（`dumpsys notification` actions=2、
> `channel=molink_alerts importance=3`、bigText 为短行+完整建议）；起宿主后点「重试」→ logcat
> `retry request: 10.0.2.2:40821 state=Failed restarted=true` → `hello` → `surface 640x360
> ready` → 首帧 `applied=true`，通知原地变「已连接 · 640×360」、actions=1、渠道回到
> `molink_sessions`，分组头从「2 个会话 · 1 个需要处理」回到「2 个会话正在进行」；对
> `192.168.2.112:40821`（宿主拒绝）的失败行再点「重试」→ 仍回到同一条「未连接 · 局域网访问
> 关闭」，宿主 `sessions=1` 未增加、无第二次连接；三路时失败行两枚动作、健康行只有「断开」；
> 只留失败会话时前台通知本身就是它且带「重试」（EXTRA_RETRY 生效）。`logcat -b crash` 应用
> 0 崩溃；`testDebugUnitTest` 19 套件 106 例 0 失败（SessionNoticesTest 新增 1 例、扩了 id 断言）。
> 未验证：真机（通知动作栏样式、系统字号放大）；缺验证码/动态码两档不给「重试」只有单测断言，
> 模拟器上没构造出该态。
> 截图 `docs/screenshots/android-0.12.84-notice-retry.png`。
> 下一步：真机走查仍是唯一大缺口；功能候补「会话列表按状态分组的筛选记忆」。
> 文件失败重试（0.12.85 / 12085）：传输失败后此前只能回文件页重新找到文件再点一次。现在
> `FileTransfer` 把每项传输的请求（下载的远端路径、上传的 SAF URI 与名字/大小）留在 `retryable`
> 表里，任务行处于 FAILED 时给「重试」（纯属性 `TransferTask.retryable`）：置回排队、进度归零、
> 重走 `request`/`offer`；成功完成即释放请求，「清除记录」一并释放；`retry` 仍先过「仅 Wi-Fi
> 传文件」守卫，连接已断时按一次普通失败收尾。顺带修掉文件页的一句陈旧提示：断线时浏览留下的
> 「连接已断开，无法读取主机文件」在下一份 listing 到达后清空，不再在已恢复的连接上挂着。
> 实测（molink2 + 0.12.56 合成宿主 40841，`/home/zwy/molink-retry/retry-a.bin` 400 MB）：
> 先把文件改名，让宿主回 `file`/`sending` `ok=false` `"not a file"` → 行内「主机拒绝了这次下载」
> 与右侧「重试」（截图 `android-0.12.85-retry-failed.png`）；恢复文件后点「重试」→「传输任务 ·
> 1 · 进行中 1」、截图时 9%（`…-retry-running.png`）、随后 79% →「已保存到 Download/moLink/retry-a.bin」，
> 设备 sha256 `6ed5e85372e48880…cc5704` 与宿主源文件一致（`…-retry-done.png`）。再测断线：
> 传输进行中 `fuser -k` 掉宿主 → 行内「连接已断开」+「重试」、会话按 0.5/1/2/4 s 退避重连；
> 重启宿主后自动 `hello` 恢复，点「重试」→ 日志 `retry task=2 name=retry-a.bin size=419430400` →
> 419430400 字节、sha256 同前（存为 `retry-a (1).bin`）。`testDebugUnitTest` 20 套件 108 例
> 0 失败（新增 `TransferTaskTest` 2 例），`logcat -b crash` 应用 0 崩溃。
> 未验证：上传失败后的重试（与下载共用同一路径，未在 SAF 选择器下实测）、真机。
> 会话页内切换（0.12.86 / 12086）：工具条主机名在有第二路会话时可点，弹「切换会话 · N 路」
> 列表（显示名/地址、复用通知的状态文案、当前行高亮 + 「当前」）；点另一行只换页——socket/
> 解码器/快照都在 `SessionRegistry`，不发 `hello`、不重新解析 ID，页面按地址 `key()` 重挂
> 状态（缩放/面板/输入法缓冲不串会话）。工具条只加一枚 10sp 的 ⇄，主机名的端口单独绘制
> （`splitHostLabel`）：两路主机常只差末几位端口，省略号不能吃掉端口。失败会话也在列表里，
> 点进去就是它的失败页。实测（molink2 + 本机 core 40701/40731 + 未监听 40799）：两路工具条
> `10.0.2.2:40731` + ⇄（`android-0.12.86-switch-toolbar.png`），面板三路含
> `未连接 · 连不上主机`（`…-switch-panel.png`）；点行 logcat `MolinkSession: switch to
> 10.0.2.2:40731`、画面切成彩条、`hello` 计数不变、回首页仍 2 卡；点失败行进入失败页
> （`…-switch-failed.png`）；单会话标题不可点、无 ⇄。`testDebugUnitTest` 20 套件 115 例
> 0 失败（新增 SessionSwitchTest 7）。坑：给标题旁的「⇄ 3 路」药丸占 90 px，会把
> `10.0.2.2:40701` 截成 `10.0.2.4…`——端口必须单独渲染。未验证：真机长地址观感与 ⇄ 手感。
> 上传多选与批量入队（0.12.87 / 12087）：文件页「上传文件 · 可多选」改用系统多选
> 选择器，一次选中的文件按选择顺序逐个入队（`FileTransfer.upload(uris)`），与其它
> 传输共用一条队列、一次只跑一个；单个文件读不出大小时跳过并计数，底部提示
> 「已加入 N 个上传任务，另有 M 个文件无法读取」，单文件成功不打扰。队列标题同时
> 区分状态：此前把排队中的行也算进「进行中」，批量入队时 3 个任务只跑 1 个却写
> 「进行中 3」；现在「传输任务 · N · 进行中 X · 等待 Y」（`TransferQueue.header` 纯函数）。
> 实测（molink2 + 本机 core 40701）：一次选 u7(600MB)+u5(200MB)+u6(200MB) → logcat
> `upload batch picked=3 queued=3 skipped=0`，队列「传输任务 · 3 · 进行中 1 · 等待 2」、
> u5/u6 行「排队中」+「取消」、提示「已加入 3 个上传任务，按顺序上传。」
> （`android-0.12.87-upload-batch.png`）；三个文件依次完成，宿主
> `/home/zwy/moLink/__ffff_127.0.0.1/2026-12-05/` 的 `u7.bin`(629145600 字节)、
> `u5 (3).bin`、`u6 (3).bin` sha256 与手机源文件逐一相同（`…-upload-batch-done.png`）。
> 回归：单文件选择仍是一行任务、无批量提示（`upload batch picked=1 queued=1`）；
> `testDebugUnitTest` 23 套件 123 例 0 失败（新增 `UploadBatchTest` 5、`TransferQueueTest` 3），
> `logcat -b crash` 应用 0 崩溃。未验证：真机多选选择器与长文件名观感。
> 上传到当前目录与返回卷列表（0.12.88 / 12088）：文件页的上传此前一律落到宿主默认的
> `<下载根>/<设备>/<日期>/`，用户在某个目录里点上传也会"消失"到别处。现在 `offer.dest`
> 带上面板正在显示的绝对路径，按钮随之显示「上传到此文件夹 · 可多选」；卷列表页不带
> `dest`，仍走宿主默认目录。上传完成后队列为空且目标正是屏幕上的目录时自动重发一次
> `browse`，新文件立刻出现在列表里。另修掉到了文件系统根就回不去卷列表的问题：`parent`
> 为空的「上级」按钮改为 `browse` 空路径（宿主回卷列表）。
> 实测（molink2 + 本机 core 40701 0.12.67，宿主目录 `/home/zwy/molink-target`）：
> 浏览进 `molink-target` 后按钮变「上传到此文件夹 · 可多选」，上传 3 MB 文件 → logcat
> `upload batch picked=1 queued=1 skipped=0 dest=/home/zwy/molink-target`，宿主
> `molink-target/upload-into-folder (1).bin` 3145728 字节、sha256
> `f66889b1…6e03f` 与手机源文件一致，面板自动刷新出该行（`android-0.12.88-upload-into-folder.png`）；
> 根目录上传对照 → `dest=` 空，文件落到 `moLink/__ffff_127.0.0.1/2026-12-05/upload-default.bin`，
> sha256 `62b01fba…4b1d` 一致。`/` 目录点「上级」回到「磁盘与文件夹」（`...-browse-roots.png`）。
> `testDebugUnitTest` 24 套件 129 例 0 失败（新增 `UploadTargetTest` 4、`UploadBatch` 2 例），
> `logcat -b crash` 应用 0 崩溃。未验证：Windows 宿主上的 `C:\` 反斜杠路径与真机文件页手感。
> 下载完成的行可直接打开（0.12.89 / 12089）：上传/下载队列里，已完成的下载行多一个「打开」，
> 用 MediaStore 的行 URI（Android 10+；8/9 走 FileProvider）加读授权交给手机的看图/文档应用，
> 不再需要退出去文件管理器里找。手机没有对应应用时给一行「手机上没有能打开「name」的应用」，
> 不留死按钮；上传行、未完成/失败/取消的行不显示。实测（molink2 + 本机 core 40701，宿主目录
> `/home/zwy/molink-target`）：下载 `open-me.png` 后行尾出现「打开」，点后 `topResumedActivity`
> 为 `com.google.android.apps.photos/.pager.HostPhotoPagerActivity`，截图为该 PNG 全屏
> （`docs/screenshots/android-0.12.89-open-photo.png`）；手机与宿主 sha256 同为
> `e4bbadee…bfed`。对照 `no-viewer.bin`（512 B）点「打开」→ 提示「手机上没有能打开
> 「no-viewer.bin」的应用」，logcat `MolinkFiles: open task=2 no handler for no-viewer.bin`，
> 停在文件面板（`...-open-rows.png`）。`testDebugUnitTest` 24 套件 130 例 0 失败
> （`TransferTaskTest` 新增 openable 1 例），`logcat -b crash` 0 行。
> 未验证：Android 8/9 的 FileProvider 路径（模拟器是 14）、真机上的查看器选择。
> 文件页按主机记住上次浏览的文件夹（0.12.90 / 12090）：面板此前每次都从「磁盘与文件夹」开始，
> 每天下载同一个目录都要重新点进去。现在每次成功列出的绝对路径写进独立的
> `browse_history` 偏好（键是会话地址，两台主机各记各的），下次打开面板直接落到那里；
> 记的是空路径时仍回卷列表，所以从根目录退出不会被再拽回深层。记住的目录被改名/删除时，
> 主机回 `listing ok=false`，面板自动回到卷列表并提示「上次浏览的文件夹已不存在，已回到
> 「磁盘与文件夹」。」，该句在下一次手动导航时清掉（不会挂在自己打开的文件夹上）。
> 路径行右侧多一枚「磁盘与文件夹」图标（仅在非根目录出现），从深层一步回卷列表。
> 判定抽到 `store/BrowseMemory`（`startPath` / `staleRestore` 纯函数）。
> 实测（molink2 5556 + 本机 core 40701，宿主目录 `/home/zwy/molink-target`）：
> 首次打开 `browse restore … path=<roots>`、卷列表两行；进 Home → molink-target 后
> `browse_history.xml` 记下 `/home/zwy/molink-target`；关面板 → force-stop → 冷启动
> （自动恢复会话）→ 开文件页，log `browse restore … path=/home/zwy/molink-target`，
> 面板直接列出该目录 5 个文件与「上传到此文件夹 · 可多选」，截图
> `docs/screenshots/android-0.12.90-browse-restored.png`；把宿主目录改名后冷启动再开，
> log `browse restore stale … path=/home/zwy/molink-target`、偏好被清空、面板停在卷列表
> 并显示上述提示（`…-browse-stale.png`），再点 Home 提示消失、偏好写成 `/home/zwy`
> （`…-browse-notice-cleared.png`）；深层点「磁盘与文件夹」一步回卷列表、偏好写回空串。
> `testDebugUnitTest` 25 套件 134 例 0 失败（新增 `BrowseMemoryTest` 4），
> `logcat -b crash` 0 行；`adb install -r` Success，`firstInstallTime` 保留
> （2026-12-03 17:13:57）。未验证：Windows 宿主 `C:\` 形式的记住与失效回退、真机手感。
> 下一步：真机走查仍是唯一大缺口；功能候补「会话详情/连接信息页」「文件页按名称排序搜索」。
> 文件页排序与搜索（0.12.91 / 12091）：路径行下新增「搜索当前文件夹」输入框与「名称 ↑/↓」排序片。
> 过滤和排序都在手机上做（`transfer/BrowseList` 纯函数，单测 5 例）：目录恒在文件前，两个方向都
> 忽略大小写比较名称；查询只对当前目录生效，进入/退回目录时自动清空并收起键盘；无匹配给
> 「没有名称包含「query」的文件。」，有匹配显示「匹配 N / M 项」。排序写进 `app_settings`
> （`browse_sort`），离开面板、杀进程后保持。
> 实测（molink2 5556 + 本机 core 40701，宿主 `/home/zwy/molink-sort`：3 目录 + 4 文件）：
> 升序 alpha-dir/beta-dir/Zeta-dir/apple.txt/Banana.bin/cherry-2024.log/Zulu.dat，降序
> Zeta-dir/beta-dir/alpha-dir/Zulu.dat/cherry-2024.log/Banana.bin/apple.txt；重装后打开文件页
> 直接停在该目录且排序片仍是「名称 ↓」；搜索 `an` →「匹配 1 / 7 项」只留 Banana.bin，`zzz` →
> 无匹配提示，清空后 7 项回来。`testDebugUnitTest` 27 套件 139 例 0 失败，`logcat -b crash` 0 行，
> `adb install -r` Success、`firstInstallTime` 保留（2026-12-03 17:13:57）。截图
> `docs/screenshots/android-0.12.91-sort-asc.png`、`…-sort-desc.png`、`…-search.png`、`…-search-none.png`。
> 未验证：真机中文输入（`adb input text` 只能 ASCII）、千级目录滚动观感。
> 坑：宿主剪贴板被 GMS 当成 `ACTION_REMOTE_COPY` 时 `RemoteCopyShareSheetActivity` 会反复抢焦点，
> 每次都盖住工具栏；`pm disable --user 0 com.google.android.gms/.nearby.sharing.RemoteCopyShareSheetActivity`
> （模拟器已 `adb root`）可让 UI 自动化继续。
> 下一步：真机走查仍是唯一大缺口；功能候补「会话详情/连接信息页」。

> 会话详情页（0.12.92 / 12092）：入口在「画面」面板顶部的「连接详情」行（不加第八枚工具条图标，
> 主机名那一列已经只剩 ~125 dp）。详情页列出连接（地址/设备 ID/状态与本次连接时长/会话数）、
> 画面（分辨率/解码/帧率/码率）、链路（网络/画质与主机回执/延迟）、主机（版本/采集后端/瓦片编码/
> 推流/视频编码）、本机（客户端版本/Android 版本/机型），底部一段 8 行诊断文本与「复制诊断信息」。
> 汇总排版在 `ui/SessionInfo`（纯函数，`SessionInfoTest` 10 例）。实测（molink2 5556 + 本机 core
> 40701，vp9 1920×1080）：详情页 `已连接 · 00:00:16`、`vp9`、`2 ms`、`moLink Core 0.12.70 ·
> 采集 wayland-portal · 瓦片 bgra · 推流 开`；复制后 logcat `MolinkSession: info copied (244 chars)`，
> 剪贴板面板「从手机粘贴」回「已从手机剪贴板取到 244 字 · 341 字节。」且文本逐行一致。
> `testDebugUnitTest` 27 套件 149 例 0 失败，`logcat -b crash` 0 行，`adb install -r` Success、
> `firstInstallTime` 保留（2026-12-03 17:13:57）。截图
> `docs/screenshots/android-0.12.92-info-row.png`、`…-info-top.png`、`…-info-diagnostics.png`、
> `…-info-copied.png`、`…-info-clipboard.png`。未验证：真机字号/状态栏高度排布、系统剪贴板预览
> 在不同 ROM 的位置。
> 坑：点完「复制诊断信息」后 Android 自己的剪贴板预览会盖住按钮左半，截图要在 0.7 s 内拍，
> 或直接用「从手机粘贴」证明内容；自动接收主机剪贴板开着时，宿主推的文本会立刻覆盖刚复制的
> 诊断文本，验证前先在剪贴板面板关掉它。
> 下一步：真机走查仍是唯一大缺口，功能候补已清空。

> 首页连接表单上移（0.12.93 / 12093）：此前「输入对方 ID 或地址连接」提示在会话卡片上方，而
> 地址/验证码/连接按钮排在所有卡片之后——有一路会话时，提示与输入框之间隔着一整张卡片；横屏
> 1080 高时表单整个落到屏幕外，连接新主机必须先滑一段。现在表单紧跟提示，会话卡片与最近连接
> 排在后面。实测（molink2 5556 + 本机 core 40701）：竖屏输入框 [66,488]、验证码 [66,752]、连接
> [66,972]，会话卡片 [66,1324]；横屏输入框 [202,418]/[202,682]、连接按钮 [202,902] 全部在
> 1080 高度内，卡片 [202,701] 在其下方，滚动后「断开 / 返回会话」可见。
> `testDebugUnitTest` 27 套件 149 例 0 失败，`logcat -b crash` 0 行，`adb install -r` Success、
> `firstInstallTime` 保留（2026-12-03 17:13:57）。截图
> `docs/screenshots/android-0.12.93-home-portrait.png`、`…-home-landscape.png`、
> `…-home-landscape-scrolled.png`。未验证：真机字号放大与不同 ROM 的横屏手势条高度。
> 横屏当时仍是单列，会话卡片要滚一下；左右两栏在 0.12.94 补上（见下）。
> 首页横屏左右两栏（0.12.94 / 12094）：宽度 ≥720 dp 时首页分成两栏——左栏标题/地址/验证码 +
> 固定在底部的「连接」，右栏进行中的会话与最近连接，两栏各自滚动；竖屏保持单列。断点与权重在
> `ui/HomeLayout`（`HomeLayoutTest` 7 例）。实测（新建 AVD molink3 5556，本机 core 40701）：
> 竖屏布局与 0.12.93 一致；横屏左栏 `连接` [671,877][749,932]、右栏卡片 [1296,473]；连第二个
> （未监听）地址后左栏按钮位置不动、右栏出现「未连接」卡片，右栏单独滚动。`testDebugUnitTest`
> 28 套件 156 例 0 失败，`logcat -b crash` 应用 0 行。截图
> `docs/screenshots/android-0.12.94-home-portrait.png`、`…-home-landscape-two-pane.png`、
> `…-home-landscape-two-sessions.png`。未验证：真机横屏手势条高度、平板竖屏断点、系统字号放大。
> 坑：`adb shell am force-stop` 后再 `adb install -r` 时若宿主（模拟器所在机器）中途重启，会留下
> 「包记录在、APK 丢失」的半装状态（`am start` 报 Activity 不存在、`pm path` 为空），装回一次即可；
> `adb reboot` 会让无窗口模拟器直接退出，别用它来修；`settings put system user_rotation` 会被系统
> 复位，锁横屏用 `cmd window user-rotation lock 1`。
> 主机桌面声音（0.12.95 / 12095）：此前手机端没有声音，协议里的 `AUDIO`(0x13) 包与 `audio`
> start/stop 一直没接。现在 welcome 的 `audio`/`audio_format` 一到，会话页 resumed 即发
> `{"type":"audio","action":"start"}`，按 `started` 的采样率/声道/位深建 `AudioTrack`
> （16 bit PCM 流模式，约 200 ms 缓冲）；PCM 包进有界队列，由单独写线程阻塞写设备，socket
> 线程不被慢设备拖住，队列满丢最旧一块，`resume` 清空积压。画面面板顶部多「声音」开关
> （播放中写「正在播放主机的声音 · 48000 Hz · 立体声」），关掉立即 stop 并停 track，偏好写
> `app_settings.sound_playback`；声音跟画面走：返回首页、切后台、锁屏一起停，回会话页自动恢复，
> 不重连。`welcome.audio=false` 的主机（本机 40701 合成 core）整段不显示；`audio_unavailable`/
> `audio_failed` 只面板提示，不触发重连。
> 实测（molink3 5556 + 新增 `tools/fake_audio_host.py` 40811，实时节奏 440 Hz 正弦）：
> `audio start sent=true` → `MolinkAudio: track started 48000Hz 2ch buffer=38400B` →
> `audio started 48000Hz 2ch 16bit`；`dumpsys media.audio_flinger` 里 Client 5153 / Track 61 /
> `48000 2ch` / `Underruns 0`，每 100 包 `packets=5900 bytes=22640640 dropped=0`（≈50 包/s，
> 192 KB/s）；关开关 → 宿主 `audio stop: sent 2979 chunks`、flinger `AT::remove` `Flushed 170240`；
> 再开 → 新 Track 57 + 宿主 `audio start`；`sound_playback=false` 在 force-stop 后仍生效（进会话
> `listening=true` 无 start），打开即恢复；返回首页/按 Home 都发 stop，回会话 `audio start
> sent=true` 且无重连；对照 40701 面板无「声音」行。`testDebugUnitTest` 29 套件 161 例 0 失败
> （新增 `AudioSpecTest` 5），`logcat -b crash` 应用 0 行。截图
> `docs/screenshots/android-0.12.95-panel-sound.png`、`…-panel-muted.png`、`…-panel-no-audio.png`。
> 坑：假宿主“发一块再 sleep(20ms)”每块实际 21+ ms，手机缓冲再大也持续 underrun（2624/19968 帧）；
> 按绝对时刻排程后 underruns 归零——测音频要按实时节奏发。
> 未验证：真机外放/蓝牙音量与音画同步、真实宿主的声音采集链路、AudioFocus 被抢占后的恢复。
> 音频焦点（0.12.96 / 12096）：开播前请求 AUDIOFOCUS_GAIN（USAGE_MEDIA/CONTENT_TYPE_MOVIE），
> 短暂中断暂停 track 并丢弃期间 PCM、GAIN 后原地续播；可 duck 的短音降到 0.2 音量；
> 永久失去焦点停 track 并发 `audio stop`，面板转琥珀「已暂停 · 其它应用正在使用声音…」，
> 回会话页或重开开关重新申请；关开关/回首页/断线都 abandon，焦点栈不留记录。规则抽到
> `render/AudioFocusPolicy`（新增 `AudioFocusTest` 8 例）。实测（molink3 5556 + 假宿主 40811）：
> `audio focus requested granted=true`、`dumpsys audio` 栈内 `pack=com.molink.app gain: GAIN`；
> `adb emu gsm call 5551234` → `audio focus change=-2 action=Pause` + `paused for focus
> (transient)`，面板「已暂停 · 有来电或其它提示音，结束后自动继续。」；`gsm cancel` →
> `change=1 action=Resume` + `resumed after focus gain`，packets 400→500 继续，无重连；
> 关开关 `audio focus released`。`testDebugUnitTest` 30 套件 169 例 0 失败，`logcat -b crash`
> 应用 0 行。截图 `docs/screenshots/android-0.12.96-panel-sound.png`、`…-panel-paused.png`、
> `…-panel-resumed.png`、`…-panel-muted.png`。未验证：永久失焦与 duck 两档只有单测。
> 返回键先关面板（0.12.97 / 12097）：文件浏览、画面、剪贴板、切换会话都是整页盖在画面上的，
> 此前系统返回键只认「连接详情」，在其它页上按返回会直接把会话收起、跳回首页，用户正在看的
> 文件夹与面板一起消失。现在按层级依次关闭：连接详情 → 切换会话 → 文件传输 → 画面 → 剪贴板 →
> 组合键条（同时释放锁定的修饰键），全部收起后再按才回首页。顺序抽到 `ui/SessionBack`
> （`sessionBackTarget` 纯函数，`SessionBackTest` 5 例）。实测（molink3 5556 + 本机 core 40701）：
> 改动前在画面页按返回，dump 直接变成首页（`输入对方 ID 或地址连接` / `进行中的会话 · 2`）；
> 改动后文件面板 → 返回落在会话画面（截图 `android-0.12.97-back-file-open.png` /
> `…-back-file-closed.png`）、再返回才是首页；画面 → 连接详情 → 返回回到画面、再回到会话；
> 剪贴板、组合键条、切换会话三处返回都停在会话页，`logcat -b crash` 应用 0 行；
> `testDebugUnitTest` 31 套件 174 例 0 失败，`adb install -r` Success、`firstInstallTime` 保留。
> 未验证：真机手势返回（模拟器只有按键）与平板分屏。
> 物理键盘（0.12.98 / 12098）：蓝牙/OTG 键盘此前只在隐藏输入框有焦点时能按出退格、回车与方向键，
> 没开输入法时字母根本到不了主机；而且无焦点时 Compose 会把方向键当焦点移动，把焦点送进隐藏输入框
> 并弹出键盘盖住画面。现在会话页在 Activity.dispatchKeyEvent 里接管没被本地消费的物理按键：字母/数字/
> 符号/功能键按浏览器 `KeyboardEvent.code`（KeyA、Digit1、Comma、F1…）发送，手机真实按住的
> Ctrl/Alt/Shift/Win（左右分开）包进同一条 `input` 批量、按下后逆序释放，与组合键条同一形状；
> 返回键、音量/电源/媒体键仍归手机，返回键照旧先关面板再收会话；面板、对话框与打开的输入法先消费。
> 映射抽到 `net/HardwareKeys`（`HardwareKeysTest` 6 例，共 32 套件 180 例 0 失败）。
> 实测（molink3 5556 + `tools/fake_input_host.py` 40851）：`input keyevent 29/45/66/67/131/22/20`
> 到主机是单条批量的 KeyA / KeyQ / Enter / Backspace / F1 / ArrowRight / ArrowDown；
> `input keycombination 113 50`、`60 29`、`57 66` 到主机为 ControlLeft+KeyV、ShiftRight+KeyA
> （右侧修饰键保持右侧）、AltLeft+Enter；按返回键回到首页、主机 0 条输入；打开文件面板后按键
> 0 条到主机；点工具条键盘键后 `mInputShown=true`，`input text ok` 仍走 `text 'o'`/`text 'k'`。
> 未验证：实体手机与真实蓝牙键盘（键位跟随手机布局）、长按连发与同时按住多个修饰键。
> 物理鼠标（0.12.99 / 12099）：OTG/蓝牙鼠标此前只能当手指用——悬停不移动指针、滚轮不滚动、
> 右键中键没有。现在会话页在 `MainActivity.dispatchGenericMotionEvent` 接管鼠标的通用运动事件：
> 悬停（`ACTION_HOVER_MOVE`）按当前缩放/平移换算成归一化坐标发 `move`；滚轮（`ACTION_SCROLL`）
> 发 `wheel`（`net/MouseWheel` 累计 1/120 细分、向上=负 dy、单事件上限 8 档）；右键/中键
> （`ACTION_BUTTON_PRESS/RELEASE`）按下时把坐标一并发出、抬起释放（`net/MouseButtons`：
> Android 2/4 → 宿主 3/2），离开会话页或页面销毁时补发未释放的按键。左键仍走触摸通路，
> 拖动保留 pointer capture 与边缘夹取；鼠标按住 520 ms 不再触发“长按=右键”
> （`PointerType.Mouse`），触控板模式对鼠标强制直接指针。
> 实测（molink3 5556 + `tools/fake_input_host.py` 40851）：`input mouse motionevent DOWN/MOVE/UP`
> 到主机是 `move 0.5,0.22016 | button 1 down` → `move 0.59259,0.30247` → `button 1 up`；
> 同一位置按住 1.3 s 只有 press/release、无右键，手指按住 520 ms 仍发 `button 3 down/up`（对照）；
> `testDebugUnitTest` 33 套件 188 例 0 失败（新增 `PhysicalMouseTest` 8），`logcat -b crash` 0 行。
> 未验证：悬停/滚轮/右键的真机注入——模拟器没有鼠标输入设备（`getevent` 只有触摸屏与键盘），
> `input mouse roll` 被 InputDispatcher 以 “pointer is not down” 丢弃，`input trackball roll`
> 被转成方向键，控制台 `EV_REL` 也进不了任何设备；这三档只有单测与协议形状覆盖，真机未验证。
> 剪贴板文件（0.12.100 / 12100）：手机此前只能同步剪贴板文本，主机复制文件时面板只说
> 「当前版本不支持」。现在 `hello` 照旧声明 `clipboard_pull`，`welcome.clipboard_pull`
> 为真时剪贴板面板列出主机复制的最多 8 个文件，每行「下载」按 256 KiB 分块发
> `{"type":"file","action":"clipboard-pull","id","offset","length"}`，主机回 `0x18`
> （`u32 id + u32 status + u64 offset + 字节`，单块上限 256 KiB）逐块写进
> `Download/moLink`；行内跟进进度、取消、完成后「打开」。主机报状态 2（剪贴板已变化）、
> 偏移不符或未知状态时整行失败并删除半截文件，绝不留不完整的下载；同一份复制的
> `text/uri-list` 文本被识别为文件剪贴板，不再当成文本冲掉列表；下载行按
> `sourceId + 名称（去重后缀）+ 大小` 匹配本次剪贴板，旧的同 id 任务不会冒领。
> 逻辑在 `net/ClipboardPull`、`net/ClipboardFiles`、`transfer/ClipboardTask`。
> 实测（molink2 5560 + `tools/fake_clipboard_host.py` 40861，640×360 合成画面）：
> 面板显示「主机复制了 2 个文件」`clip-big.bin 300 KB` / `clip-note.txt 20 B`；点下载后主机
> 收到两条拉取 `offset=0 length=262144`、`offset=262144 length=45063`，各回一个 `0x18`；
> 手机 `/sdcard/Download/moLink/clip-big.bin` 307207 字节，`sha256=454740a4b9e3…aa13`
> 与宿主公布值一致，面板两行变「已保存到 Download/moLink」+「打开」；第二次下载同名文件
> 落成 `clip-note (1).txt`（20 字节，`sha256=31fae275…9564`）仍匹配到同一行。
> 拒绝路径（`--with-gone-file`，主机对 id=3 每个区间回状态 2）：面板该行显示
> 「主机剪贴板已经变化，这个文件不在剪贴板里了。」+「重试」，`Download/moLink` 没有新增
> 文件，logcat `clipboard pull refused id=3`；`testDebugUnitTest` 35 套件 207 例 0 失败
> （新增 `ClipboardPullTest` 13、`ClipboardTaskTest` 6），`adb install -r` Success、
> `firstInstallTime` 保留，`logcat -b crash` 应用 0 行。截图
> `docs/screenshots/android-0.12.100-clipboard-files.png`。
> 未验证：真机与真实 Windows 宿主的文件剪贴板（模拟器用合成宿主）；同名文件「打开」在
> 没有处理应用的机型上的提示（本机 `.bin` 无处理应用，只观察到 `open task=1 no handler`）。
> 拖动 30 秒验收（#170 复验）：本机 Xvfb 上起独立内核（x11 采集 + xtest 注入），用
> `tools/drag_probe.py` 打开真实 Web 页面按住左键 30 s，从 (0.06,0.06) 匀速扫到
> (0.94,0.94)。宿主 `input.drag` 恰好一次 start / 一次 end，结束点就是松手点
> (0.94,0.94)；907 次移动，相邻间隔最长 35 ms；页面 down/up 各 1、`pointercancel`
> 与 `lostpointercapture` 各 0；会话未重连。同期 `video.pipeline` 每 2 s 窗口
> `trig_stream=0`、`dropped=0`、`queue_depth=1`，`target_fps` 随输入从 8 爬到 14：
> 这段对角拖动既不是切流空档、也没有丢按钮，宿主侧全程连续。
> 反向对照：同一用例把移动间隔改到 900 ms 立即判 FAIL（`worst gap 904ms`），
> 说明判定不是空转。
> 环境：本机没有 Xvfb，用 `apt-get download xvfb` 解包到临时目录运行（不需要 root）；
> 跑内核时必须 `XDG_SESSION_TYPE=x11`，否则内核选 wayland-portal，注入会落到真实桌面。
> 前端 dist 是 12-04 主分支构建（含 #170 修复），其后主分支未再改
> `frontend/src/lib/pointer.ts` 与 `SessionView.tsx` 的指针处理。
> 未验证：Windows 宿主 + 桌面壳下的同一拖动；Xvfb 里没有真实窗口内容，只判输入时间线。
> 文件页多选批量下载（0.12.101 / 12101）：文件页此前一次只能点一个文件，取一整个文件夹的
> 小文件要按十几次。现在路径行的「多选」图标（或长按文件行）进入多选：行首出现选中圈，
> 列表上方给出「已选 N 项 / 全选 / 取消 / 下载 N 项」，选中的文件按顺序逐条入队，与上传共用
> 同一条队列、一次只跑一个；点「下载 N 项」后离开多选。选择只属于当前文件夹，换文件夹即
> 清空；「全选」只选当前搜索筛出的文件；文件夹不进选择（协议不打包目录）。判定与文案抽到
> `transfer/BrowseSelection`（新增 `BrowseSelectionTest` 7 例）。
> 实测（molink3 5556 + 本机 core 40701，宿主 `/home/zwy/molink-batch`：3.0 MB / 300 KB / 2 KB）：
> 长按 batch-a.bin → 「已选 1 项」，点 batch-c.txt → 「已选 2 项」，「全选」→ 「已选 3 项」，
> 点「下载 3 项」→ logcat `download batch queued=3 folder=/home/zwy/molink-batch`，队列
> 「传输任务 · 3」三行依次「已保存到 Download/moLink/…」；手机三文件 3145728 / 307200 / 2048
> 字节，sha256 `90d521b8…9bc5` / `05cd3feb…1f9f` / `a4c17883…9b3e` 与宿主源文件逐一相同
> （`docs/screenshots/android-0.12.101-batch-selection.png`、`…-batch-done.png`）。单文件回归：
> 退出多选后点一行仍只入队一条（队列 4 行）。搜索 `-c`（匹配 1 / 3 项）后「全选」只选到 1 项；
> 多选中点「上级」回 `/home/zwy`，选择栏消失。`testDebugUnitTest` 36 套件 215 例 0 失败
> （其中 `BrowseSelectionTest` 7 例），`logcat -b crash` 应用 0 崩溃，`adb install -r` Success、`firstInstallTime`
> 保留（2026-12-05 15:44:43）。未验证：真机长按手感、横屏下多选条与键盘同屏排版。
> 文件页新建文件夹（0.12.102 / 12102）：文件页此前只能浏览、下载、上传，想传到主机上一个还不存在的
> 目录只能先回电脑建好。现在路径行加「新建文件夹」图标（卷列表页置灰——那里没有可写的目标路径），
> 弹框输入名称并显示「创建在 <当前路径>」，确认后发
> `{"type":"file","action":"mkdir","path":name,"dest":<当前绝对路径>}`，主机回 `mkdir` 后重列当前
> 目录并提示「已创建文件夹「name」」。名称先在手机校验（`transfer/NewFolder`，纯函数）：空、超过
> 60 字、带 `/` `\` 或 `: * ? " < > |`、以点开头或结尾、Windows 保留名（CON/PRN/AUX/NUL/COM1–9/
> LPT1–9）、控制字符都给出原因并禁用「创建」，免得主机静默清洗成另一个名字；主机的英文拒绝
> （Permission denied / Read-only / No space left）翻成中文，其余原样显示；6 s 无应答提示点刷新确认。
> 实测（molink2 5554 + 本机 core 40701）：进 `/home/zwy` 点图标 → 输入 `a/b` → 红字「名称里不能带
> 斜杠」、「创建」置灰；改 `nf-test-1047` → logcat `mkdir name=nf-test-1047 dest=/home/zwy sent=true`
> → `mkdir ok name=nf-test-1047 path=nf-test-1047`，宿主目录 `/home/zwy/nf-test-1047` 建立
> （`drwxrwxr-x`），面板自动重列并提示「已创建文件夹「nf-test-1047」」，搜索 `nf-test` 见
> 1045/1046/1047 三行（`docs/screenshots/android-0.12.102-new-folder-created.png`）。失败路径在
> `/home`（普通用户不可写）→ `mkdir failed … why=could not create the folder: Permission denied`
> → 面板「无法创建文件夹：主机没有写入该位置的权限。」，宿主未产生目录。`testDebugUnitTest`
> 37 套件 224 例 0 失败（新增 `NewFolderTest` 9），`logcat -b crash` 应用 0 崩溃，`adb install -r`
> Success、`firstInstallTime` 保留（2026-12-05 20:05:46）。未验证：真机键盘弹出时弹框避让、
> Windows 宿主 `C:\` 下的创建。
> 截图 `docs/screenshots/android-0.12.102-new-folder-dialog.png`、`…-new-folder-invalid.png`、
> `…-new-folder-created.png`。
> 传输队列全部取消（0.12.103 / 12103）：多选下载十几项后只能逐行取消。队列标题行右侧新增
> 「全部取消」，只在存在进行中/排队任务时出现；确认框按当前队列说明影响（进行中 1 个 + 排队 N 个）；
> 确认后 `FileTransfer.cancelAll()` 清空排队任务、给正在跑的那一项发
> `{"type":"file","action":"cancel","id":<host id>}`、删掉半截下载文件，行状态变「已取消」，
> 面板提示「已取消 N 个传输」。标题行改为单行省略、取消入口用紧凑可点文本——`TextButton`
> 的最小宽度曾让标签在长标题（`传输任务 · 12 · 进行中 1 · 等待 9`）下整段消失。
> 判定与文案抽到 `TransferQueue.activeCount` / `cancelSummary`（`TransferQueueTest` 新增 2 例）。
> 实测（molink2 5558 + `tools/fake_file_host.py` 40871，50 MB 文件、64 KiB/50 ms 分块）：
> 三项并发（1 进行 + 2 排队）时标题「传输任务 · 3 · 进行中 1 · 等待 2」右侧出现红色「全部取消」，
> 点开显示「将停止正在进行的传输，并取消排队的 2 个；未下载完的部分会被删除。」；确认后三行
> 全部「已取消」、标题回到「传输任务 · 3」、提示「已取消 3 个传输。」；假宿主打印
> `{"type":"file","action":"cancel","id":7}` 与 `CANCEL RECEIVED id=7 after … bytes`；
> `/sdcard/Download/moLink` 没有 `big.bin`/`small.bin` 半截文件；`MolinkFiles: cancel all tasks=3`，
> `logcat -b crash` 应用 0 行。`testDebugUnitTest` 37 套件 226 例 0 失败，`adb install -r` Success、
> `firstInstallTime` 保留（2026-12-05 15:44:43）。截图
> `docs/screenshots/android-0.12.103-cancel-all-button.png`、`…-cancel-all-dialog.png`、
> `…-cancel-all-done.png`。未验证：真机手感；真实主机上超大文件（>1 GB）中途取消——本机宿主
> 太快（400 MB 约 1.5 s），用 `tools/fake_file_host.py` 拉长时间验证。

> 最近连接整理（0.12.105 / 12105）：此前「最近连接」只能逐行点小图标删，而且「移除」只是从列表
> 消失——启动记录仍指向它，下次冷启动又自动连回来并把这行加回去。现在：条目两条以上时标题右侧
> 出现「清空」，确认框写明影响面（「N 个最近连接会从列表移除（其中 M 个已收藏），之后需要重新
> 输入地址才能连接。」），确认后一次清空（收藏项一并移除，进行中的会话不受影响）；行内「移除」
> 同时清掉启动记录，删掉的主机不会被冷启动拉回来。文案与判定抽到 `store/RecentHosts.clearRecentsNotice`
>（新增 `RecentHostsClearTest` 4 例）。实测（molink2 5556 + 本机 core 40701 / 起在 40731 的合成宿主）：
> 连接两台后最近连接 2 行、标题右侧「清空」；点开提示「2 个最近连接会从列表移除，之后需要重新
> 输入地址才能连接。」；确认后两行消失、两台会话卡片仍为「已连接」，logcat
> `MolinkHome: recents clear count=2 launchCleared=true`，`recents.xml` 为 `[]`、`last_session.xml`
> 为空，force-stop 后冷启动停在引导卡、无自动重连。行内「移除」复测：
> `recents forget=10.0.2.2:40701 launch record cleared`，会话卡片保留。预置 3 条（含 1 条收藏）时
> 标题显示「1 个收藏置顶」，确认框为「3 个最近连接会从列表移除（其中 1 个已收藏）…」；横屏两栏
> 下同一行不裁剪（`docs/screenshots/android-0.12.105-recents-landscape.png`）。`testDebugUnitTest`
> 38 套件 230 例 0 失败，`adb install -r` Success、`firstInstallTime` 保留（2026-12-05 15:44:43），
> `logcat -b crash` 应用 0 行。截图 `docs/screenshots/android-0.12.105-recents-header.png`、
> `…-clear-recents-dialog.png`、`…-clear-recents-done.png`、`…-cleared-cold-start.png`。未验证：真机
> 手感（「清空」是 12 sp 文本，触控区靠最小触摸目标撑到 48 dp）。

> 传输队列实时速率与剩余时间（0.12.106 / 12106）：队列行此前只有「18% · 3.8 MB/20.0 MB」，
> 一个 1.2 GB 的下载看不出还要多久、链路是不是掉速了。现在每一条进度读数（下载的每块、
> 上传的每次 ack）都当作一次采样：`transfer/TransferRate`（纯函数，新增 `TransferRateTest` 7 例）
> 算瞬时字节率、按 1/4 权重平滑（一次 GC 或一次 4 块合并 ack 不会让数字跳变，链路真变了
> 一两秒内跟上；没有进展的采样按 3/4 衰减，停住的传输不会一直显示旧速度），剩余时间向上取整；
> 运行行写成「18% · 3.8 MB/20.0 MB · 977 KB/s · 剩余 18秒」，排队行仍是「排队中」，完成/
> 取消/失败行不带速度。速率样本存在 `TransferTask` 上（`rateBps` / `sample`），面板不需要
> 自己的定时器。
> 实测（molink3 5556 + `tools/fake_file_host.py` 40871，20 MB、64 KiB/50 ms）：运行行
> `18% · 3.8 MB/20.0 MB · 977 KB/s · 剩余 18秒`；按 1.2 s 间隔连打 7 次 dump 计算实测速率
> 1.06 / 0.94 / 0.91 MB/s，与同一时刻标签 1.1 MB/s / 951 KB/s / 942 KB/s 一致（文本单行
> 649 px，未换行未裁剪）；多选两项下载时标题「传输任务 · 2 · 进行中 1 · 等待 1」，运行行有速度、
> 排队行只有「排队中」；完成行回到「已保存到 …」不带速度。
> 顺带修掉实测中发现的一处错报：同一文件第二次下载时 MediaStore 会自动改名（`big.bin` →
> `big (1).bin`），而面板仍打印请求时的名字，用户照它去 Download 里找会找不到。现在完成时
> 从 MediaStore 行读回真实 DISPLAY_NAME（`mediaStoreName`），行名与提示都改成实际文件名，
> 打开按钮拿到的仍是该行 URI。实测：连下两次后行名为 `big (5).bin`、提示「已保存到
> Download/moLink/big (5).bin」，`/sdcard/Download/moLink` 里确有该文件（20 971 520 字节）。
> `testDebugUnitTest` 39 套件 237 例 0 失败，`adb install -r` Success、`firstInstallTime` 保留
> （2026-12-05 15:44:43），`logcat -b crash` 应用 0 行。截图
> `docs/screenshots/android-0.12.106-transfer-speed.png`、`…-saved-name.png`。未验证：真机上传
> 大文件时 ack 间隔较长，速度标签更新频率低于下载；蜂窝网络下的速率与剩余时间观感。
> 失败会话一键重试（0.12.107 / 12107）：首页会话区在存在失败卡片时显示「重试失败 · N」，
> 一次点按重启全部 `Failed` 会话（`store/SessionRetry` 只认 Failed：Connecting/Reconnecting
> 已经持有连接任务，再次 connect 会开第二个 socket；Connected 无可重试）。按钮覆盖被
> 筛选折叠的失败卡片，重启后卡片自动进入对应分组，按钮随失败清零消失。实测（molink2 5560
> + 两个 fake_file_host）：先连无监听的 `10.0.2.2:40903`，首页出现「未连接 · 1」「重试失败 · 1」
> 与「全部 · 2 / 仅活动 · 1」；随后在同一端口起假宿主再点该按钮，4 s 内该卡片变
> 「已连接 · 640×360」、按钮消失，另一路 `10.0.2.2:40871` 全程未断（日志无重连、rtt 5 ms）。
> 死端口的一次重连仍按首次 3 次快速探测（0.5/1/1.5 s）后回到 Failed，日志 01:39:11/12/13
> 三条 `device probe failed` 可见。1.3 倍字体下标题行三段与两个胶囊完整无截断。
> `testDebugUnitTest` 40 套件 239 例 0 失败（`SessionRetryTest` 2 例），`logcat -b crash` 0 行。
> 截图 `docs/screenshots/android-0.12.107-retry-failed.png`、`…-retry-done.png`、
> `…-retry-failed-large-font.png`。未验证：同时失败 3 路时一次点按的并发重连只有单元测试
> 覆盖计数文案；真机未走查。另：molink3（5556）运行中被 `com.mymd.app` 反复抢焦点，本轮改在
> molink2（5560）上实测。

> 换网自动重建失败会话（0.12.108 / 12108）：失败卡片此前没有任何回魂路径 —— 重连退避耗尽后
> 停在 Failed，只有手动点「重试」或「重试失败 · N」。手机换网（出隧道、开回 Wi-Fi、离开家里
> 切蜂窝）正是它失败的原因消失的时刻，现在 `store/NetworkRetry` 只在同时满足四个条件时自动
> 重拨一次：状态是 Failed、`kind == Offline`（主机答过「未开局域网访问」、地址错误、ID 查无、
> 被拒都不重拨）、没有待补的验证码/动态码（重试只多烧一次一次性码）、当前网络可用且与
> 失败时记录的网络类型不同（同一网络不重复打同一台死主机）。失败时的网络类型由
> `_state.collect` 记下（`failedOnKind`），换网由已有的 `NetworkMonitor` 回调触发，连通后照常
> 走 hello → welcome → 关键帧。对称地，`Reconnecting` 的「跳过退避立即重试」逻辑不变。
> 实测（molink2 5560 + `tools/fake_file_host.py` 40912，宿主绑 0.0.0.0）：蜂窝下连
> `10.0.2.2:40912`（无进程）→ 3 次探测 `ConnectException` 后失败页/失败卡；随后在 40912 起假宿主，
> 再 `cmd wifi connect-network AndroidWifi open`，logcat
> `02:19:31.495 MolinkNetwork: network 移动网络 -> Wi-Fi`、
> `02:19:31.495 MolinkConnection: network 移动网络 -> Wi-Fi, retry failed session (failed on 移动网络)`、
> `.788 hello stream=true push=true`、`.872 frame seq=1 640x360 tiles=1 codec=bgra keyframe=true
> applied=true` —— 点按 0 次，失败卡 377 ms 内变 `已连接 · 640×360`，工具条
> `640×360 · 42fps / 36.9MB/s · 延迟7ms`；假宿主侧同证 `http /api/device -> token`、
> `connect from ('127.0.0.1', 32840)`、`hello from 'moLink Android (Google sdk_gphone64_x86_64)'`。
> 反向对照：Wi-Fi 断→蜂窝、蜂窝→Wi-Fi 各触发一次自动重试（日志共 2 条），此后 15 s 不再增加，
> 死端口每次只打 3 个探测，没有重连风暴；连着的另一路（40912）全程未断。
> `testDebugUnitTest` 41 套件 246 例 0 失败（新增 `NetworkRetryTest` 7 例：换网/同网/无网/
> 验证码/动态码/AccessDenied-Directory-BadAddress/非 Failed），`logcat -b crash` 应用 0 行。
> 截图 `docs/screenshots/android-0.12.108-net-fail-home.png`、`…-net-auto-connect.png`、
> `…-net-session.png`、`…-net-both-cards.png`。未验证：真机在真实移动网络/家庭 Wi-Fi 之间的
> 切换；验证码与动态码两档只用单元测试覆盖（未在真会要码的宿主上实拨）；同一网络类型下
> 网络实际恢复（路由器重启、电话但 Wi-Fi 不掉）不会触发自动重试，仍需手动。

> 同一网络下的失败会话自动恢复（0.12.109 / 12109）：上一轮只在网络类型变化时重建失败会话，
> 路由器重启、宿主重启这类「手机链路没动、通路自己回来了」的情况仍停在失败卡上等手动重试。
> 现在 `Failed + Offline`（且不需要验证码/动态码）的会话会在后台做轻量探测：对最后一次拨号
> 的地址每 15/30/60/120/240 秒做一次裸 TCP 连接（2 s 超时，不握手、不发 hello），连上才调
> `retryNow()`；5 次探完记 `recovery probe budget spent` 后停下，对真正离线的主机不会变成持续
> 拨号风暴。判定与间隔抽到 `store/RecoveryProbe`（`Step` / `intervalMs`，新增
> `RecoveryProbeTest` 7 例），连接层在进入 Failed 时启动、离开 Failed（手动重试、换网重拨、
> 连接成功、断开）立即取消，地址取 `attemptConnect` 里刚解析的 `lastHost/lastPort`。
> 实测（molink3 5556，默认网络切到 Wi-Fi 101，全程无 `MolinkNetwork` 切换行）：
> 连无进程的 `10.0.2.2:40922` → 3 次 `ConnectException` 后失败页；02:58:58
> `recovery probe #1 10.0.2.2:40922 reachable=false`；在原端口起 `tools/fake_file_host.py`
> 后 02:59:28 `.026 probe #2 reachable=true`、`.557 hello stream=true push=true`、
> `.595 frame seq=1 640x360 tiles=1 codec=bgra keyframe=true applied=true` —— 点按 0 次，
> 首页卡片 `已连接 · 640×360`、工具条 `640×360 · 40fps / 35.2MB/s · 延迟6ms`，画面带
> 640×360 tile（中心像素 #1E2938）与对称黑边。第二组用有色宿主
> `tools/fake_display_host.py`（40924，640×360 深蓝底 + 青色竖带）：失败后起宿主，
> `03:03:31 recovery probe #1 … reachable=true` → hello/welcome → 会话页工具条
> `10.0.2.2:40924 / 640×360 · 10fps / 8.8MB/s · 延迟4ms`，画面深蓝底 + 青带、黑边 866/867 像素。
> 反向对照：`10.0.2.2:40923` 始终保持无监听，`probe #1..#5` 按 15/30/60/120/240 s 各打一次，
> 03:08:37.722 第 5 次后 `recovery probe budget spent`，不再有第 6 次、也没有 hello；
> 同进程里 40922/40924 两路会话全程未断。`testDebugUnitTest` 42 套件 253 例 0 失败，
> `logcat -b crash` 应用 0 行，`adb install -r` Success、`firstInstallTime` 保留
> （2026-12-05 15:44:43）。截图 `docs/screenshots/android-0.12.109-same-link-failed.png`（失败页）、
> `…-same-link-failed-home.png`（失败卡与已连接卡并存）、`…-same-link-recovered-home.png`、
> `…-same-link-recovered-session.png`、`…-recovery-session-colour.png`。
> 未验证：真机在真实路由器重启/宿主重启下的恢复时延；设备 ID 主机换了地址时探测仍打上次
> 解析出的地址，需要换网重拨或手动重试才会重新解析。

> 失败卡显示自动探测进度（0.12.110 / 12110）：上一轮的后台探测对用户不可见——失败卡只有一句
> 「连接不上该主机」，看不出 App 已经在按 15/30/60/120/240 秒自动探测，用户会顺手点「重试」
> 多付一次重连。现在 `MolinkConnection` 发布 `RecoveryStatus`（running / probes / nextAtMs /
> spent），`RecoveryProbe.note` 渲染成一行：「等待主机恢复 · 26 秒后自动探测（第 2/5 次）」
> 「正在探测主机（第 3/5 次）…」「自动探测已停止（5 次都没连上）；可点「重试」再试一次。」；
> 只有被探测的那张卡按秒重绘（`remember(recovery)` + 1 s ticker），其它失败态不刷新。
> 同轮补上设备 ID 主机换址：探测前重新解析目录（`resolveProbeEndpoint`），地址变了就探测新地址，
> 目录答不出/查无时保留上次地址（目录可能就在那条断掉的链路上）。
> 实测（molink3 5556 + `fake_display_host` + 自签 HTTPS 目录）：
> ① 冷启动自动恢复 `10.0.2.2:40924`（无进程）→ 失败卡 dump 为「等待主机恢复 · 4 秒后自动探测
> （第 1/5 次）」，`03:44:32.967 recovery probe #1 10.0.2.2:40924 reachable=false`，随后卡片
> 「28 秒后自动探测（第 2/5 次）」；原地起假宿主后 `03:45:02.973 probe #2 reachable=true` →
> `.507 hello` → `.550 frame seq=1 640x360 tiles=1 codec=bgra keyframe=true applied=true`，0 次
> 点按，卡片「已连接 · 640×360」。
> ② 预算耗尽：另连无监听的 `10.0.2.2:40953`，`probe #1..#5` 在 03:48:07/37、03:49:37、03:51:37、
> 03:55:37 各一次，`03:55:37.103 budget spent`，卡片变「自动探测已停止（5 次都没连上）；可点
> 「重试」再试一次。」；同进程里 HAE-SUP-XRM 会话全程未断。
> ③ 设备 ID 换址：自签 HTTPS 目录（`https://10.0.2.2:28443`，证书 SAN=IP:10.0.2.2）先答
> `port 40981`（无监听），连接失败后把答案改成 40982 并在该端口起假宿主 →
> `03:46:47.225 recovery probe re-resolved HAE-SUP-XRM -> 10.0.2.2:40982 (was 10.0.2.2:40981)`
> → `.230 probe #2 reachable=true` → `.750 hello` → `.765 frame … applied=true`，卡片
> 「已连接 · 640×360」。
> `testDebugUnitTest` 42 套件 255 例 0 失败（`RecoveryProbeTest` 新增 2 例），`logcat -b crash`
> 应用 0 行，`adb install -r` Success、`firstInstallTime` 保留（2026-12-05 15:44:43）。
> 截图 `docs/screenshots/android-0.12.110-probe-waiting.png`、`…-probe-recovered.png`、
> `…-probe-two-cards.png`、`…-probe-spent.png`、`…-id-probe-reresolved.png`。
> 未验证：真机；会话页自己的失败横幅还没有这行（只有首页卡片有），页内仍只有「重新连接」。

> 会话页也显示自动探测进度（0.12.111 / 12111）：上一轮只把探测进度放进首页失败卡，
> 会话页（用户盯着黑屏、伸手去点「重新连接」的地方）仍只有失败文案和按钮，看不出 App 正在
> 自己探测。现在两处都读同一个 `RecoveryStatus`：画面还没出来时，占位文案下面多一行灰色
> 倒计时；已有最后一帧时，底部「连接已断开」横幅改成两行（原因 + 倒计时）并让按钮靠右。
> 倒计时抽到共享 composable `recoveryNote(state, recovery)`（首页卡与会话页共用，只有被探测
> 的那一张按秒重绘），失败原因是「需要验证码/动态码」或「主机拒绝」时没有这一行（探测本就停止）。
> 实测（molink2 5554 + `tools/fake_display_host.py` 40912）：失败页 dump 为
> 「连接不上该主机…」+「等待主机恢复 · 7 秒后自动探测（第 1/5 次）」+「重新连接」，8 s 后
> 同一行变「13 秒后…（第 2/5 次）」（截图 `android-0.12.111-session-probe.png`）；该端口起假宿主后
> `04:31:09 recovery probe #2 reachable=true` → `hello` → `frame seq=1 640x360 … applied=true`，
> 0 次点按出画面（`…-recovered.png`）。有画面的失败态：杀掉假宿主，退避到 `reconnect #15` 后转
> 失败，底部横幅 dump 为「连接已断开」+「等待主机恢复 · 23 秒后自动探测（第 2/5 次）」+
> 「立即重连」，文字与按钮互不遮挡（`…-banner-probe.png`）；再起同一假宿主，
> `04:33:53 probe #2 reachable=true` → `hello` → `rtt 1/2ms`，横幅消失、最后一帧换成新画面
> （`…-banner-recovered.png`）。`testDebugUnitTest` 42 套件 255 例 0 失败，`logcat -b crash`
> 应用 0 行，`adb install -r` Success、`firstInstallTime` 保留（2026-12-05 20:05:46）。
> 未验证：真机；系统字号 1.3 倍时横幅两行与按钮的排版只按 1080 宽估算。

> 失败卡完整可读与会话计数（0.12.112 / 12112）：失败卡的红色说明只有两行，
> 「连接不上该主机…允许局域网/IP 访问」这句在「偏…」处被省略号截断，正好把用户
> 唯一能做的动作藏掉；现在失败态放宽到 4 行（连接中/重连中等短状态仍 2 行）。
> 同屏的标题「进行中的会话 · N」把失败会话也算了进去，与红色卡片矛盾，改为
> 「会话 · N · 进行中 M」，只有全部在线时才保留原句。实测（molink2 5554，
> 40701 在线 + 40912 失败）：1.0 倍字号下卡片说明为 3 行、结尾完整显示
> 「允许局域网/IP 访问」。（截图 `android-0.12.112-fail-card-full.png`）；
> 系统字号 1.3 倍时说明为 4 行、结尾仍完整，倒计时「等待主机恢复 · 64 秒后自动
> 探测（第 4/5 次）」完整，重试/断开/返回会话 三个按钮在下一行无重叠
> （`…-fail-card-full-13x.png`）；标题「会话 · 2 · 进行中 1」与「重试失败 · 1」
> 「全部断开」在 1.3 倍下仍各有空隙（`…-session-count.png`）。
> `testDebugUnitTest` 42 套件 255 例 0 失败，`logcat -b crash` 应用 0 行，
> `adb install -r` Success、`firstInstallTime` 保留（2026-12-05 20:05:46）。
> 未验证：真机。

> 视频流路径用假 VP9 宿主实测（客户端 0.12.112，本轮只加测试工具与记录，App 代码未改）：
> 仓库此前没有一个会真正推 VP9 的假宿主，客户端 MediaCodec 路径只能靠真实捕获宿主验证，
> 而本机常驻核心只出 640×360 合成瓦片（`welcome.stream_codecs=['tiles']`）。新增
> `tools/fake_stream_host.py`：`/api/device` 发令牌，`welcome` 报
> `stream_codecs=['vp9','tiles']` 与 `video_push`，用 ffmpeg/libvpx 预生成的 640×360 VP9
> IVF（24 帧 GOP）按每帧真实的 keyframe 标志打成 MOLK 单瓦片流；`video-push on/off`、
> `request-keyframe`（可延迟关键帧模拟宿主捕获往返）、`ping→pong` 都按真实宿主的行为回答。
> 实测（molink3 5556，连 `10.0.2.2:40791`）：首连 `MolinkVideo: decoder started
> video/x-vnd.on2.vp9 640x360` → `first picture painted` → 每 3 s `decoded` +60
> （20.0 fps），dropped 只在会话页挂上表面前累计 10、之后 0；`cmd window user-rotation
> lock 1` 旋转后解码计数继续上升（2280→2340…），假宿主日志无第二次 `hello`/connect，
> 横屏 2340×1080 画面带 1920 宽、左右黑边 210/210，竖屏 866/866；回首页再进会话时宿主
> 先收 `video-push off`（停发）、再 `on` + `request-keyframe`，关键帧前画面保持占位块
> 而不是黑屏，1.2 s 内接上关键帧。未验证：真实捕获宿主的两路编码、真机解码与耗电。

> 视频流卡住时自动修复与提示（0.12.113 / 12113）：上一轮的流路径只证明「一直有帧」；
> 宿主捕获自己停下（锁屏/安全桌面、编码器重启、显示器休眠）时，socket 仍然好好的
> ——`pong` 照答、`viewer` 照发——只有画面停住，而客户端原先只在瓦片路径
> （`codec.isEmpty()`）显示「画面已暂停」，流路径是一片静默的冻结帧。
> 现在 `net/StreamRepair` 把「流有画面但 3 s 没有新帧」判为卡住，在读秒的 `stats` 循环里
> 每 3 s 发一次 `request-keyframe`（`picture stalled Ns, request-keyframe #K` 日志），
> 最多 8 次（约 24 s），用完后不再打扰宿主；画面底部横幅分三段文案：修复中
> 「…正在请求关键帧…」、预算用完「…返回首页再进入会话可再请求一次。」、以及原来瓦片路径
> 的「主机暂时没有新的帧」。回到会话页会把修复预算清零（`setWatching`）。
> 假宿主加了 `--stall-after N --stall-for S`：推满 N 帧后停发、`ping` 照答，期间收到的
> `request-keyframe` 只记 `deferred`（真实宿主捕获没了也编不出关键帧），时间到后自己从
> 关键帧恢复；顺手修掉租约续期（每 10 s 的 `video-push on`）会重启片源、凭空多给关键帧的
> 假宿主行为，现在只有 off→on 边沿才重启。
> 实测（molink3 5556，`10.0.2.2:40794`，20 fps、150 帧后停 25 s）：06:53:37.061
> `first picture painted` → 06:53:43 `decoded=120 dropped=11` → 06:53:44 宿主
> `stall: no frames for 25.0s after 150` → 06:53:47.509…06:54:08.546 客户端
> `picture stalled 3s…24s, request-keyframe #1…#8`（每 3 s 一次，宿主侧 8 条
> `request-keyframe during stall (deferred)`，没有第 9 条）；横幅截图
> `android-0.12.113-stream-stall.png`。`stall over: restarting at keyframe` 后
> `decoded` 继续 60/3 s（20 fps）、`dropped` 停在 11、宿主全程只有 1 次 `hello`（无重连），
> 横幅消失、时间码重新走（`…-recovered.png`）。第二次用 `--stall-for 40`：8 次用完后停手，
> 横幅变成「…返回首页再进入会话可再请求一次。」（`…-spent.png`，两行完整不截断），
> 40 s 到点后仍自行恢复。`testDebugUnitTest` 43 套件 262 例 0 失败（新增
> `StreamRepairTest` 7 例），`logcat -b crash` 应用 0 行，`adb install -r` Success、
> `firstInstallTime` 保留（2026-12-05 15:44:43）。
> 未验证：真机；真实宿主在锁屏/安全桌面下的捕获停顿（本机没有能复现的捕获后端）；
> 首页之外的其它 App 抢占时 `watching=false` 档只有单测。

> 切档后不再误判画面卡住（0.12.114 / 12114）：0.12.113 的卡住自愈只看「解码器出过画面 + 3 s 没新帧」，
> 而画质切到「无损」时主机把这一路改回 BGRA 瓦片（不再有解码器），解码计数还停在上一次流的值上，
> 于是静态桌面会被当成卡住的流：横幅「正在请求关键帧…」并每 3 s 向主机要一次关键帧（主机这时
> 根本没有编码器）。现在 `streamPath` 记录最新一帧来自流还是瓦片（新连接与瓦片帧置 false，流帧置 true），
> 卡住判定和横幅都要求它在流路径上；工具条的「当前解码」按同一标记取值，切到瓦片后显示 bgra 而不是
> 残留的 vp9。`VideoDecoder` 同时改为按真实输出记录 `hasPicture`，只有已经出过画面才在关键帧上
> flush——新表面接上后的第一个关键帧不再冲刷一个空解码器。
> 假宿主补上真实的 `session-preset` 行为：`bgra`（无损）切到瓦片、按 10 fps 只补两帧然后静止；
> 流档位则按档位 fps 重启编码器、`--preset-switch-delay`（默认 0.9 s）后给关键帧。
> 实测（molink3 5556，`10.0.2.2:40797` 20 fps VP9 假宿主）：高清 → 面板
> 「主机已应用：高清 · 45 fps · 当前解码 vp9」、`decoded` 每秒 +60；点「无损」→ 宿主
> `preset truecolor bgra/444: tiles at 10 fps`、客户端 `preset applied truecolor: tiles 18fps bgra/444`
> 与 `frame seq=1900 640x360 tiles=1 codec=bgra … applied=true`，面板转
> 「主机已应用：无损 · 18 fps · 当前解码 bgra」，画面停在静态瓦片
> （`docs/screenshots/android-0.12.114-preset-tiles.png`、`…-preset-tiles-picture.png`）；
> 之后 16 s 无新帧，logcat 0 条 `picture stalled`、宿主 0 条 `request-keyframe`、画面无横幅。
> 切回「高清」→ `preset applied hd: vp9 45fps`、`decoded` 1920→2040（无 `decoder started` 重建、
> 无黑屏），工具条「640×360 · 43fps」。
> 回归（同一客户端，宿主换成 `--stall-after 100 --stall-for 25`）：`picture stalled 3s/#1`、
> `6s/#2`…，宿主 2 条 `request-keyframe during stall (deferred)`，横幅
> 「画面已暂停：主机暂时没有新的帧，正在请求关键帧…」（`…-stream-stall-again.png`）；
> 到点恢复后 `decoded` 2820→3060、`dropped` 停在 10、横幅消失（`…-stream-recovered.png`）。
> `testDebugUnitTest` 43 套件 263 例 0 失败（`StreamRepairTest` 新增「瓦片路径不算卡住」），
> `logcat -b crash` 应用 0 行，`adb install -r` Success、`firstInstallTime` 保留（2026-12-05 15:44:43）。
> 未验证：真实宿主在无损档下的瓦片节奏（假宿主只发两帧）、真机。

> 切回流与回到会话不再空等关键帧（0.12.115 / 12115）：0.12.114 修的是「切到无损后别误报卡住」，
> 反方向的空档还在——从「无损」点回「高清」时主机先回 `session-preset`、编码器随后才重启（真机
> 上回执里的 `actual` 甚至还是 `codec: tiles`），客户端只等主机自己的关键帧，画面停在旧瓦片上；
> 隐藏一段时间再进会话时，卡住计数把隐藏的秒数也算进去，回来第一秒就弹「正在请求关键帧…」并
> 额外要一次（表面重挂已经要过一次）。现在：
> ① `applyPresetReply` 按**自己发出去的 plan**判断（不看回执里的 `actual`）：plan 不是 `bgra`、
> 当前不在流路径、且已有画面时，收到回执就发 `request-keyframe`（`QualityPresets.presetNeedsKeyframe`
> 纯函数）；隐藏中（`watching=false`）不发，回页面时表面重挂本来就发。
> ② 卡住计数只在「正在看」时累加（`StreamRepair.idleSeconds`），隐藏期间归零；`attachVideoSurface`
> 把 repair 时钟重置到这次请求上，回会话不会被半秒后又补一发。
> ③ 流画面回来时打一行 `stream picture back after Nms (from hd|surface)`，切换/回页的等待可见可测。
> 实测（molink3 5556 + `tools/fake_stream_host.py` 40797，20 fps VP9，`--preset-switch-delay 6`
> 模拟「回执先到、编码器 6 s 后才起」）：改前点「高清」后 6.6 s 内无新画面（截图逐帧比对，
> 12 帧画面区 md5 全同，宿主 0 条 `request-keyframe`）；改后 `preset hd back on the stream:
> request-keyframe` → `stream picture back after 1213ms (from hd)`，两张相隔 2.2 s 的截图画面区
> md5 不同（`a84fa85d…` / `ec27e89f…`）。隐藏 10 s 再回会话：改前回来 0.55 s 就 `picture
> stalled 9s, request-keyframe #1`；改后同一路径 0 条 `picture stalled`，改为
> `stream picture back after 1226ms (from surface)`，截图色条与时间码正常、无暂停横幅。
> 回归：切到「无损」停 12 s 仍 0 条 `picture stalled`、无横幅；`testDebugUnitTest` 43 套件 270 例
> 0 失败（新增 `presetNeedsKeyframe` 5 例、`idleSeconds` 2 例），`logcat -b crash` 应用 0 行，
> `adb install -r` Success、`firstInstallTime` 保留（2026-12-05 15:44:43）。
> 未验证：真实宿主在编码器重启期间对 `request-keyframe` 的处理（假宿主会立刻用新链给关键帧，
> 真机可能把请求延后到编码器就绪——那时收益变小但不会有害）；真机。
> 截图 `docs/screenshots/android-0.12.115-preset-back-stream.png`、`…-resume-from-home.png`。

> AV1 视频流（0.12.116 / 12116）：客户端此前只声明 h264/vp9/vp8，主机即便装 AV1 编码器也只能退到
> VP9。现在 `hello` 增加 `av1_stream`（`render/DecoderSupport` 先查 `MediaCodecList` 有没有
> `video/av01` 解码器，且用户没关「视频解码」，两个条件缺一不发），codec 12 进流路径、
> `MediaCodec` 用 `video/av01`，状态名 `av1`。真机与模拟器上的硬件/软件 AV1 解码器都能声明；
> 没有解码器的机型仍只报三档。`tools/fake_stream_host.py` 加 `--codec av1`（libaom 生成 IVF、
> 按 ffprobe 的真实关键帧打标），welcome/preset 如实报 av1。
> 实测（molink3 5556 + 假宿主 40931，640×360 24 fps AV1）：`hello stream=true av1=true`、
> 宿主 `hello … vp9=True av1=True` 与 `welcome: stream_codecs=['av1','tiles']`；
> `MolinkVideo: decoder started video/av01 640x360` → `decoder output 640x360 av1` →
> `first picture painted`，`decoded` 每分钟 +60（约 45 fps，假宿主按 hd 45 fps 推），
> 两张相隔 2 s 的截图画面区不同、时间码 00:00:01.917 / 帧 46，与源片第 2 秒一致；
> 画面面板「主机已应用：高清 · 45 fps · 当前解码 av1」，工具条 `640×360 · 43fps /
> 102KB/s · 延迟4ms`（AV1 片段码率低，不是效率对比）。回归：同一端口换成 VP9 假宿主后客户端
> 自动重连（reconnect #4）→ `hello … av1=true` → `preset applied hd: vp9` →
> `decoder started video/x-vnd.on2.vp9`，`decoded` 继续增长、时间码 00:00:02.625，画面正常；
> `testDebugUnitTest` 44 套件 273 例 0 失败（新增 `StreamCodecsTest` 3 例），
> `logcat -b crash` 应用 0 行，`adb install -r` Success、`firstInstallTime` 保留
> （2026-12-05 15:44:43）。
> 未验证：真实捕获宿主的 AV1 编码与多编码器并集（本机 core 只出瓦片）、真机硬件 AV1
> 解码与耗电、会话内从 AV1 切到 VP9 的编码器重建（本轮是断线重连换宿主）。
> 截图 `docs/screenshots/android-0.12.116-av1-panel.png`、`…-av1-session.png`、
> `…-vp9-after-switch.png`。

> 会话能力按 welcome 落地（0.12.117 / 12117）：主机的「偏好设置 → 安全」访问策略（full / view_only /
> assist）此前只体现在 welcome 的 `input` / `files` / `clipboard` 布尔上，客户端从不读，于是「仅查看」
> 主机上键盘、组合键、文件和剪贴板按钮照样在，点下去主机逐条回 `forbidden`——旧客户端还把它当链路错误
> 重连。现在 `HostSession.caps`（`net/SessionCaps`，纯数据 + `of(map)` 合并旧版顶层布尔）在 welcome 后
> 决定界面：input 为假时工具条隐藏键盘、组合键、剪贴板、文件四枚图标，主机名旁显示「仅查看」，点画面
> 只给一行「仅查看会话：主机未授予输入权限」，所有 `input` 发送路径（move/press/release/wheel/text/key/
> chord/物理键盘）在 `MolinkConnection.inputAllowed()` 处短路并只记一次
> `input blocked: host grants view only`；files 为假隐藏文件页，clipboard_write 为假时剪贴板面板的「发送」
> 置灰并说明只能读；重连或策略变化时已开的面板自动收起。`forbidden` 也不再进重连分支，只记
> `host refused: …`（能力被拒不等于链路坏）。旧版主机没有 `capabilities` 对象时一切照旧（缺省全允许）。
> 实测（molink3 5556 + 本机 0.12.89 合成 core，`--no-capture`）：
> ① `access_policy=view_only`（40971）→ 工具条只剩 画面/返回/断开，主机名旁「仅查看」；tap + 滑动 +
> 返回键后 logcat 仅 1 条 `input blocked: host grants view only`，0 条 `release button=`/`wheel`、
> `host refused`、`reconnect`（截图 `android-0.12.117-view-only-toolbar.png`），点画面提示
> 「仅查看会话：主机未授予输入权限」（`…-view-only-hint.png`）。
> ② `access_policy=assist`（40973）→ 键盘/组合键/画面/返回/断开 五枚，无剪贴板与文件；点击后
> `MolinkInput: release button=1 sent=true`（`…-assist-toolbar.png`）。
> ③ `access_policy=full`（40972）→ 七枚图标回来、无「仅查看」，同一 tap 主机诊断
> `input.drag phase=start/end x=0.50000 y=0.50000`（截图 `…-full-toolbar.png`）。
> `testDebugUnitTest` 45 套件 280 例 0 失败（新增 `SessionCapsTest` 7），`logcat -b crash` 应用 0 行，
> `adb install -r` Success、`firstInstallTime` 保留（2026-12-05 15:44:43）。
> 未验证：真机上的策略切换手感；`forbidden` 只在代码路径上拦截（新界面已不产生该错误），
> 未构造出运行中收窄权限的宿主。

> 手机文件放进主机剪贴板（0.12.118 / 12118）：此前只能把主机剪贴板里的文件拉到手机
> （0.12.100），反方向缺失——手机拍的照片要先用文件页上传，再在电脑上自己找路径复制。
> 现在剪贴板面板下半区「发送文件到主机」可多选：文件走普通上传通道（进度、取消、仅 Wi-Fi
> 守卫同文件页），每个 `done` 的绝对路径收进 `transfer/ClipboardBatch`，最后一个文件落定时
> 一次发 `{"type":"file","action":"clipboard-set","paths":[...]}`；主机回
> `{"action":"clipboard","ok":true,"count":N}` 后行内写「已把 N 个文件放进主机剪贴板，
> 可在远程桌面粘贴」。批量而非逐个发送，避免中途失败留下半份剪贴板；整批都没落地时不发
> 空的 clipboard-set。可选按钮要求 `clipboard_write` + `files_write` + `welcome.clipboard`
> 三者同时成立，缺哪项就在旁边写明原因（不授权上传 / 不授权写剪贴板 / 主机无剪贴板后端）。
> `tools/fake_file_host.py` 补上 `offer`/`0x12` 上传、`complete`→`done` 与 `clipboard-set`
> 应答（`--no-clipboard` 模拟无剪贴板后端）。
> 实测（molink3 5556，会抢焦点的 com.mymd.app 已在前台时仍以单条 adb shell 串起操作）：
> ① 假宿主 40891（clipboard=true）：面板「发送文件到主机」可选；多选 clip-b.png(12 000 B)
> + clip-a.bin(48 000 B) → 宿主日志 `offer id=100/101` → 两次 `complete` → 一条
> `clipboard-set #1 paths=['/tmp/molink-clip-uploads/clip-b.png',
> '/tmp/molink-clip-uploads/clip-a.bin'] present=2`，面板「已把 2 个文件放进主机剪贴板，
> 可在远程桌面粘贴。」；两文件 sha256 `e9be1975…bcc6` / `540b0fea…31de` 与手机源文件一致
> （`docs/screenshots/android-0.12.118-clipboard-sent.png`）。单文件回归：再选 clip-a.bin →
> `clipboard-set #2 paths=['…/clip-a (1).bin'] present=1`、面板「已把 1 个文件…」，
> sha256 仍 `540b0fea…31de`。
> ② 本机 core 40701（构建时无 X11 剪贴板，`welcome.clipboard=false`）：面板「发送文件到
> 主机」按钮置灰、旁注「主机没有启用剪贴板，文件放不进去。」（`…-clipboard-host-off.png`），
> 不再白传一遍文件才失败。
> 未验证：真实 Windows 宿主的 CF_HDROP 粘贴（本机 core 无剪贴板后端，假宿主只证明协议形状
> 与落地路径）；真机 SAF 多选手感；「整批落定才发」的失败分支只有 `ClipboardBatchTest`
> 6 例覆盖，未在真机断开上传途中复现。
> `testDebugUnitTest` 46 套件 286 例 0 失败，`logcat -b crash` 应用 0 行，`adb install -r`
> Success、`firstInstallTime` 保留（2026-12-05 15:44:43）。

> 首页会话卡片显示上次画面（0.12.119 / 12119）：多路会话时卡片只有地址和状态，两台主机
> 在同一页上分不清哪张卡是哪块屏，只能逐个点进去看。现在每张卡片左侧有一张 92×52 dp 的
> 16:9 缩略图：`SessionSnapshot` 新增 360 px 宽的 `preview` StateFlow，会话页保存快照时在
> 写 JPEG 的工作线程上顺手缩放并发布；首页第一次组合时若内存里没有，就按 `inSampleSize`
> 从缓存的 JPEG 解一次（`ensurePreview`），主线程从不解码整屏图。没有画面的会话（只出瓦片
> 的主机、连第一帧前就失败的）显示同尺寸的显示器占位图标，卡片高度不跳；状态不是「已连接」
> 时缩略图压一层 45% 的画布色，状态文字仍是第一眼读到的东西。
> 坑：只在会话页销毁时抓图抓不到——回到首页时 Compose 先拆 `AndroidView`，`onDispose` 里
> `videoView.bitmap` 已经为 null（logcat `snapshot skip (left page): texture gave no bitmap`，
> 缓存目录没有新 JPEG）。改为在页面 RESUMED 期间每 5 s 采一次（`snapshot capture (periodic)
> 1080x608`），离开页面时最后一张最多 5 s 旧；`ON_PAUSE` 仍是后台/锁屏那一档的即时抓图。
> 实测（molink3 5556 + 两个 `tools/fake_stream_host.py`：40991 默认彩条、40992 `hue=h=90`
> 绿彩条，各 24 fps VP9）：连两路后回首页，两张卡片左侧分别是两套不同画面，裁出的缩略图
> 区域 md5 `49bbae79…` / `71137dda…` 不同（截图
> `docs/screenshots/android-0.12.119-home-previews.png`）；`am force-stop` 后冷启动只剩
> 恢复的一路，卡片直接显示缓存 JPEG 的缩略图（`…-coldstart-preview.png`）；系统字号 1.3 倍时
> 两卡文字与缩略图不重叠、无截断（`…-previews-font130.png`）；横屏两栏右列卡片同样带头像，
> 第二张在折叠线下、右列单独滚动（`…-previews-landscape.png`）。
> `testDebugUnitTest` 46 套件 286 例 0 失败（纯 UI 改动，无新增纯函数），`logcat -b crash`
> 应用 0 行，`adb install -r` Success、`firstInstallTime` 保留（2026-12-05 15:44:43）。
> 未验证：只出 BGRA 瓦片的主机（本机 core 40701 的合成瓦片）仍显示占位图标——瓦片画在
> Canvas 的 Bitmap 上，不经过 `TextureView`，这条路径没有抓图；真机；缩略图在 5 s 内的
> 时差是否被用户察觉。

> 瓦片主机的会话卡片也有缩略图（0.12.120 / 12120）：上一轮只给流路径留了缩略图，只发 BGRA
> 瓦片的主机（本机常驻核心就是这样）卡片仍是显示器占位图标——瓦片画在 `ScreenRenderer`
> 的 Bitmap 上，不经过 `TextureView`，纹理读回看不到它。现在 `ScreenRenderer.preview(width)`
> 在画帧用的同一把锁里把当前瓦片画面缩到 360 px，会话页按流路径同样的 5 s 节奏取一张交给
> `SessionSnapshot.savePreview`（页面暂停/离开时各补一张，`streamPainted>0` 时让位给流画面），
> 缩略图另存 `*.preview.jpg`，冷启动首页不用等主机再发一帧就能显示。两个文件都存在时按
> `lastModified` 取新的——主机在瓦片与流之间切换后会各留一份。
> 实测（molink3 5556 + 本机 core 40701 合成瓦片 640×360、`tools/fake_stream_host.py` 40993
> 20 fps VP9）：连 40701 后 logcat `tile preview (periodic) 360x203`，回首页卡片左侧是合成
> 彩条缩略图（裁图 md5 `03a7f78e…`），与 40993 的流缩略图（`85a31b2b…`）不同
> （`docs/screenshots/android-0.12.120-tile-card.png`）；`force-stop` 后冷启动只剩恢复的一路
> 40701，首页卡片直接显示瓦片缩略图，当前进程 pid 0 条 `tile preview`——图来自磁盘
> `*.preview.jpg`（`…-tile-cold-start.png`）。流路径回归：40993 会话期间 `tile preview` 0 条、
> `snapshot capture (periodic) 1080x608` 照常。`testDebugUnitTest` 46 套件 286 例 0 失败，
> `logcat -b crash` 0 行，`adb install -r` Success、`firstInstallTime` 保留（2026-12-05 15:44:43）。
> 未验证：真机；缩略图最多 5 s 的时差；首页本身不采图（只在会话页采，离开会话时补最后一张）。

> 会话内切换显示方式与触控方式（0.12.121 / 12121）：这两项此前只在首页 → 设置里，而它们正是
> 看着远程画面时才会发现要改的——字太小想“铺满”，手指挡住要点的位置想换“触控板”，都得先回首页、
> 进设置、再回会话。现在「画面」面板顶部新增「显示与触控」：显示方式（适应屏幕/铺满屏幕）与
> 触控方式（直接指针/触控板）各一行双选药丸，提示文字写的是**当前选中项**的说明（“保持比例，
> 裁掉多余边缘，不留黑边”／“滑动移动指针，轻点单击，长按右键，双指滚动”）。两个入口共用
> `MoLinkApp` 里的一对写者（`applyDisplayMode`／`applyPointerMode`）与 `app_settings` 的同一个键，
> 面板改完设置页立刻是同一值，反之亦然；两项都只作用于手机，任一项改动都不发 hello、不断连。
> 实测（molink3 5556 + 本机 core 40701 瓦片 640×360）：面板出现「显示与触控」，默认「适应屏幕」
> 「直接指针」选中（`docs/screenshots/android-0.12.121-panel-display.png`）；点「铺满屏幕」后
> 药丸与提示同步切换（`…-panel-fill.png`），关闭面板画面无黑边——`cropdetect` 由适应档
> `crop=1080:608:0:746`（上下黑边各 866 px）变成整幅 `crop=1080:2100:0:0`
> （`…-picture-filled.png`），`app_settings.xml` 写入 `display_mode=fill`；点「触控板」后
> `pointer_mode=trackpad`（`…-panel-trackpad.png`），画面中手指滑动只移动指针、出现青色圆环
> （`…-trackpad-cursor.png`，圆环随 300→800 的滑动移到右侧窄列），不产生按下事件；改回「适应屏幕」
> 后 `cropdetect` 回到 `1080:608:0:746`（`…-picture-fit.png`）。反向验证：在首页设置里点
> 「铺满屏幕」「触控板」，再进会话开面板，两行直接是「铺满屏幕」「触控板」选中且提示文字同步，
> 无重连（同一进程 `hello` 计数不变，宿主 `sessions=1`）；系统字号 1.3 倍下两行药丸文字居中不溢出、
> 提示与画质行不重叠（`…-panel-font130.png`）。`testDebugUnitTest` 46 套件 286 例 0 失败，
> `logcat -b crash` 0 行，`adb install -r` Success。
> 未验证：真机手感（药丸在 48 dp 触摸目标上的观感）；横屏下与其它面板同屏排版。
> 横屏「画面」面板改双栏（0.12.122 / 12122）：上一轮把「显示与触控」放在面板最上面之后，横屏
> （1080×2340 转 2340×1080，面板正文只剩约 127 dp）一开面板只看得见这一节，六档画质全部落到
> 折叠线以下——面板的主内容反而要划三屏。现在 `ui/PanelLayout.twoColumns(宽, 高)`（纯函数，单测
> `PanelLayoutTest` 5 例）只在「屏矮（<600 dp）且每栏仍有 ≥320 dp」时把正文拆成两栏：左栏画质档位、
> 右栏「连接详情 / 显示与触控 / 声音 / 显示器」，两栏各自滚动；竖屏、平板（≥600 dp 高）与小横窗
> 仍是原来的单栏，摘要区照旧钉在顶部。顺带把单显示器宿主一直缺的「画质」小标题补上（它此前只在
> 主机有多块屏、跟着「显示器」栏才出现），摘要块与三个段落抽成 `PanelSummary` / `DisplayTouchSection`
> / `AudioSection` / `DisplayPickerSection`，两种排版共用一份实现。
> 实测（molink3 5556 + 本机 core 40701 瓦片 640×360，`cmd window user-rotation lock 1`）：横屏开面板
> 左栏直接是「画质」+自动/流畅/均衡三档、右栏是当前网络/主机已应用/连接详情/显示与触控
> （`docs/screenshots/android-0.12.122-panel-landscape.png`）；两栏分别上滑互不影响，左栏到最后是
> 无损/极速、右栏是触控方式两枚药丸与各自提示
> （`…-panel-landscape-scrolled.png`）；转回竖屏仍是单栏：显示与触控 → 触控方式 → 画质六档
> （`…-panel-portrait.png`），上滑后摘要三行（当前网络/已应用/连接详情）留在原位、档位滚到极速，
> 说明钉顶与滚动分工正确。系统字号 1.3 倍下横屏两栏文字不溢出列宽、右栏最长的
> 「主机已应用：高清 · 45 fps · 当前解码 deflate-bgra」完整显示（`…-panel-landscape-font130.png`），
> 竖屏 1.3 倍六档单栏可滚到底（`…-panel-portrait-font130.png`）。旋转与字号变更全程同一进程
> （pid 不变）、`MolinkConnection` 无 `reconnect` 行，宿主 `/healthz` `sessions=1`；`logcat -b crash`
> 0 行；`testDebugUnitTest` 47 套件 291 例 0 失败；`adb install -r` Success，versionName 0.12.122 /
> versionCode 12122，`firstInstallTime` 仍为 2026-12-05 15:44:43（覆盖安装未卸载）。
> 未验证：真机与平板/折叠屏（两栏阈值只按 dp 推算）；多显示器宿主的「显示器」栏与有声音宿主的
> 「声音」卡片放进右栏后的排版（本机宿主只有一块屏、没有音频源，两段在两种排版下都没渲染过）。
> 多显示器栏在两种排版下的实测（同一客户端 0.12.122，本轮只加验证记录）：`tools/fake_display_host.py`
> （640×360 主屏 / 800×600 副屏，40995）上横屏开「画面」面板，右栏下滚即见「显示器」小节与两行
> 「主屏 · 640×360」「副屏 · 800×600」，当前项带勾（`docs/screenshots/android-0.12.122-panel-displays.png`）；
> 点副屏 → 客户端 `display select 副屏 · 800×600 sent=true`、`display now 副屏 · 800×600 of 2`，
> 宿主 `display: switch 0 -> 1`，勾选移到副屏、工具条转 `800×600 · 9fps`，画面由深蓝+青带换成
> 深紫+琥珀带、左右黑边对称（`…-panel-displays-switched.png`）；转竖屏单栏同样列出两行、勾在副屏
> （`…-panel-displays-portrait.png`）。右栏文字在 1.0 倍字号下无截断。
> 横屏文件页搜索被键盘压成 3 px（0.12.123 / 12123）：文件页在横屏（2340×1080）点开搜索框时，
> 面板被键盘压到只剩约 110 dp，标题行、路径行与搜索框排在带权重的列表之前、按剩余高度依次测量，
> 搜索框被测成 3 px，用户看不到自己在输什么、结果也全在键盘下面（改前 `…-file-ime-before.png`）。
> 现在 `ui/FileChrome.compact(可用高度)`（纯函数，`FileChromeTest` 5 例）在不足 260 dp 时判为紧凑：
> 标题行与路径行让位，正文改左右两栏——左栏搜索框、匹配计数、当前路径，右栏结果单行列出（文件夹
> 青色、文件带大小），横屏缺的是高度而不是宽度。搜索框在两种形态里必须是同一个节点（不是复制一份），
> 否则它获得焦点的一瞬就会被重组换掉、键盘立刻自己收起（首版即踩：`mInputShown` 一直 false）；
> 收起键盘即恢复完整面板，查询与筛选结果保留，竖屏（键盘弹出后仍有约 480 dp）不受影响。
> 实测（molink3 5556 + 本机 core 40701 瓦片 640×360）：横屏进 `/home/zwy/molink-sort` 点搜索框 →
> `mInputShown=true`，搜索框整行显示 `an`、左栏「匹配 1 / 7 项」+ 路径、右栏 `Banana.bin 8 KB`
> （`docs/screenshots/android-0.12.123-file-compact.png`）；在 `/home/zwy` 输 `molink-sort` →
> 「匹配 1 / 57 项」，点结果直接进入该目录、键盘收起（`…-file-compact-folder.png`）；按返回收起键盘
> → 完整面板恢复、查询与筛选仍在（`…-file-full-after.png`）；竖屏同一路径搜索框仍 48 dp、列表行高
> 不变（`…-file-portrait-ime.png`）。`testDebugUnitTest` 48 套件 296 例 0 失败，`logcat -b crash` 0 行，
> `adb install -r` Success、`firstInstallTime` 仍为 2026-12-05 15:44:43。
> 未验证：真机横屏手势条与各输入法高度差异（阈值只按这台模拟器的键盘高度定）、紧凑形态下的多选与
> 上传入口（有意让位给搜索，键盘收起后恢复）、平板分屏。
> 下一步：真机走查仍是唯一大缺口；会话页其它整页（剪贴板、组合键条、连接详情）在横屏+输入法下的
> 排版可照同一判据复查。
> 剪贴板页发送区固定在页首（0.12.124 / 12124）：横屏（2340×1080）点开剪贴板页的输入框，键盘把可用
> 高度压到约 140 dp，原来的单列滚动里输入框和「发送」都落在键盘下面——看不到自己输的字，也发不出去，
> 只能先收键盘。现在发送区（输入框 + 从手机粘贴 + 发送）排在页首、先于带权重的可滚区测量，键盘只压缩
> 下半区（主机剪贴板 / 发送文件 / 自动接收开关都在下半区滚动）；下半区不足 96 dp 时整段让位，键盘收起
> 即回来。两个按钮不再写死 44 dp 高度——1.3 倍字号下那会把标签挤成 0 高、只剩空药丸（本轮实测踩到）。
> 实测（molink3 5556 + 本机 core 40701 瓦片 640×360）：横屏点输入框 → `mInputShown=true`，输入框整行
> 显示 `lan1`、右侧「从手机粘贴」「发送」完整，均在键盘上沿之上（`docs/screenshots/
> android-0.12.124-clipboard-landscape-ime.png`）；点「发送」→ logcat `clipboard -> host 4 字 ·
> 4 字节`，收键盘后草稿保留、主机剪贴板与文件区、自动接收开关全部回来（`…-clipboard-landscape.png`）；
> 竖屏键盘弹出时输入框与主机剪贴板同屏（`…-clipboard-portrait-ime.png`、`…-clipboard-portrait.png`）；
> 系统字号 1.3 倍 + 横屏 + 键盘下 `f13` 与两枚按钮标签完整（`…-clipboard-font130-ime.png`）。
> `testDebugUnitTest` 48 套件 296 例 0 失败，`logcat -b crash` 0 行，`adb install -r` Success、
> `firstInstallTime` 仍为 2026-12-05 15:44:43。
> 未验证：真机各输入法高度差异（阈值只按这台模拟器的键盘高度定）、平板横屏、横屏下 1.3 倍字号时
> 通知行被让位（按钮优先，告警文案此时不可见）。
> 组合键条横屏改双栏（0.12.125 / 12125）：条带四行（标题、修饰键、单键、快捷键）在横屏 851×393 dp 下
> 从 y≈420 铺到 914，遮住画面近一半，1.3 倍字号时更多。现在复用 `PanelLayout.twoColumns` 的同一判据：
> 短屏且两栏各有 ≥320 dp 时，左栏叠修饰键与单键两行、右栏放快捷键行，每行仍各自左右滑动
> （`KeyChipRow` / `ModifierChips` / `TapChips` / `ChordChips`，三行共用一份芯片实现）；竖屏与平板仍是
> 单栏四行。实测（molink3 5556 + 本机 core 40701 瓦片 640×360，`cmd window user-rotation lock 1`）：
> 1.0 倍字号下条带内容从 420–914（494 px）缩到 547–914（367 px）、画面下方黑边露出，左栏
> Ctrl/Alt/Shift/Win 与 Esc…→ 九个键完整，右栏 Ctrl+C…Ctrl+F 可见（`docs/screenshots/
> android-0.12.125-keys-landscape.png`，改前 `…-keys-landscape-before.png`）；右栏左滑后显示
> Ctrl+W / Ctrl+Shift+Esc / Alt+Tab / Alt+Esc / Alt+F4，左栏不动（`…-keys-landscape-scrolled.png`）；
> 点 Ctrl+C → 客户端 `chord ControlLeft+KeyC sent=true`、宿主 `host: input k=key` 4 条（按下修饰键、
> 按键、松开两键）；1.3 倍字号横屏内容 347–914（567 px）→ 519–925（406 px），左栏九键仍完整
> （`…-keys-landscape-font130.png`）；竖屏单栏三行不变（`…-keys-portrait.png`）。`testDebugUnitTest`
> 48 套件 296 例 0 失败，`logcat -b crash` 0 行，`adb install -r` Success、versionName 0.12.125 /
> versionCode 12125、`firstInstallTime` 仍为 2026-12-05 15:44:43。
> 未验证：真机横屏的导航栏高度与各输入法无关（条带底距只按本模拟器手势条定）、平板横屏（按判据仍是单栏）。
> 旁证发现（本轮未改）：系统字号变更不在 `configChanges` 里，改字号会重建 Activity，会话页的缩放、
> 打开的条带/面板与滚动位置随之复原；连画面本身不断（会话在应用级），但属于“不该被当成一次切换”的状态丢失。
> 下一步：把 `fontScale` 加进 `configChanges`，用「会话页开着条带改字号」验证状态保留；再复查真机与平板。
> 系统字号变更就地重排（0.12.126 / 12126）：`MainActivity` 的 `configChanges` 只有
> orientation/screenSize/screenLayout/keyboardHidden/density，改系统字号会重建 Activity——
> 会话本身不断（socket 在应用级），但页面上的本地缩放、已打开的条带与面板、剪贴板草稿、滚动
> 位置全被复原，看着像一次切换。现在把 `fontScale` 并入同一列表，靠 Compose 的
> `AndroidComposeView.onConfigurationChanged` 重新读 density 就地重排。实测（molink3 5556 +
> 本机 core 40701 瓦片 640×360，横屏）：会话页开着组合键条，字体 1.0 → 1.3 后条带仍在且按新
> 字号重排——Ctrl 芯片 62→82 px 宽，单键行 815–881 → 793–881，条带标题上移到 519–605，
> 左栏九键仍完整（`docs/screenshots/android-0.12.126-font-strip-130.png`；改前同一操作条带整条
> 消失，仅剩画面与底部手柄，`…android-0.12.125-font-change-strip-gone.png`）；1.3 → 1.0 反向
> 同样保留。横屏「画面」面板开着时 1.3 → 1.0，面板不关、两栏重排，左栏由自动/流畅两档变为
> 自动/流畅/均衡可见（`…-font-panel-100.png` 对 `…-font-panel-130.png`）；剪贴板页输入框里
> 已有 `fontkeep`，改字号后文字仍在、键盘仍开、发送区按钮完整（`…-font-draft-kept.png`）。
> 全程同一进程（pid 29013）、`logcat` 无 `ActivityTaskManager` 重建行、无 `hello`/重连，
> `video-push` 仍每 10 s 续约；1.3 倍字号下工具条主机名与两行状态不裁切
> （`…-toolbar-font130.png`），画面左右黑边 210/210 对称（`cropdetect` 1920×900 居中）。
> `testDebugUnitTest` 48 套件 296 例 0 失败，`logcat -b crash` 0 行，`adb install -r` Success，
> versionName 0.12.126 / versionCode 12126，`firstInstallTime` 仍为 2026-12-05 15:44:43。
> 未验证：真机改字号时各家输入法高度变化（本模拟器 Gboard 弹出时字段与按钮仍完整）、平板/折叠屏、
> 真机横屏手势条；本地缩放未单独用捏合复测（与条带/面板同为 `remember` 状态，机制相同）。
> 下一步：真机走查仍是最大缺口；桌面端遗留（拖动断线、多编码器双客户端实测）可作下一项。
> 多编码器并集真的跑起来（内核，0.12.126 分支）：并集选路此前只在计划层面成立，两处让它落空——
> ① supervisor 每秒仍按单路 `stream` 重写 vp9/vp8 允许位，把并集刚设好的备路清除，第二路编码器
> 永远建不起来（backtrace + addr2line 定位到 `set_vp8_stream_allowed(false)` 的调用点就在 supervisor）；② 帧里带备路码流时，
> `frame_decodable` 只看备路、不看主路，能解主路的观众反被判为不可解而退回平铺。现在 supervisor 只写
> 并集计划（`keep_av1/vp9/vp8/h264`），`frame_decodable` 先查主路再查备路；X11 采集也像 Wayland 一样
> 编码第二路（`secondary_stream_encoder` + 同一帧的 tiles 备份）。`tools/pointer_probe.py` 新增
> `--dump`，把每种编码的首个关键帧写成单帧 IVF。
> 实测：Xvfb `:99`（1280×800）上起独立内核 40961（x11-shm 真实采集），两个只声明单一编码的客户端
> 同时在线 12 s——宿主 `stream choice=3 primary=3 secondary=4 usable=1`（vp9 主 / vp8 备），
> VP9 客户端 226 帧 vp9_stream（3 个关键帧）、VP8 客户端 226 帧 vp8_stream（3 个关键帧），
> 两路都在 ~19 fps；各取一个关键帧用 ffmpeg 解码，均为 1280×800 完整画面（VP9 那帧为 #804020
> 纯色，与 Xvfb 当时循环的底色一致），说明两路码流都是有效图像而不是空壳。
> 未验证：Wayland portal 采集后端（本机无人值守拿不到 ScreenCast，X11 路径同构）、Windows 后端
> 仍只编一路、两路编码同时运行的 CPU/码率上限、真实浏览器与手机同时在线时的观感。
> 多编码器并集回到主干（PR #323）：上面这条修复此前只活在客户端分支上，主干（0.12.93）仍按
> 「所有观众交集」只开一路，PR #237 自 12-02 起一直冲突。本轮在独立工作树
> `~/dev/molink-cc-stream` 从 `origin/main` 重建整条线：帧级变体 → 并集选路 → primary 优先 →
> 两路同时出画（4 个提交，外加版本号 0.12.94 的 16 处副本同步），只丢掉 `docs/autopilot.md`
> （它只属于本客户端分支）。冲突只有一处：主干在选路前已重构过 `pinned`/`codec_available`，
> 解决方式是保留主干的 plan 计算、把 `stream = plan.primary` 接上，主干原来的
> `choose_video_codec`/`all_*` 遗留写法删除（`all_*` 仍用于日志行）。
> 在本机新工作树重建（X11 + Wayland + VP9/VP8 + NVENC；sysroot 头文件要显式
> `CMAKE_CXX_FLAGS=-I…/sysroot/usr/include/{pipewire-0.3,spa-0.2,dbus-1.0,…}`，链接要
> `CMAKE_EXE_LINKER_FLAGS=-L…/sysroot/usr/lib/x86_64-linux-gnu`，只用 `PKG_CONFIG_SYSROOT_DIR`
> 会把 uvcpp 的 `-I` 前缀套错）：`ctest -R "stream|encoder|video|routing|session|codec|frame"`
> 21/21 通过（`nvenc_stream` 环境性跳过）。Xvfb `:99` 1280×800 双客户端复跑同一条用例：
> `stream choice=3 primary=3 secondary=4 usable=1`，VP9 客户端 227 帧 / VP8 客户端 227 帧，
> 各 3 个关键帧、各约 19 fps；两个关键帧解码均 1280×800，中心像素 `#7e3f1e`/`#803e1e` 与 Xvfb
> 底色 `#804020` 一致，画面区 sha256 `85e34c26…`/`0ccd1ecb…`。PR #323（`feat/multi-encoder-union`，
> 版本 0.12.94）。未验证：Wayland 采集后端、Windows 后端第二路、两路同时编码的 CPU/码率上限。
> 坑：ghfast 镜像第二次推同一分支仍报 `cannot lock ref`，本次用临时分支 `tmp-union-094` +
> `gh api PATCH git/refs/heads/…` 更新，再删临时分支。
> 会话工具条 1.3 倍字号下不再截断地址与延迟（0.12.127 / 12127）：竖屏（393×851 dp）首行有七个 36 dp 按钮，
> 文本列只剩约 92 dp；14 sp 的 `10.0.2.2:40701` 在 1.0 倍时刚好放下，1.3 倍时画成 `10.0....  :40701`——
> 被省略掉的正是区分两台主机的地址，第三行 `延迟8...` 也只剩开头。现在 `ui/ToolbarLayout.twoRows(宽度, 字号)`
> （纯函数，6 例单测）判定：宽度 < 480 dp 且字号 ≥ 1.1 倍时，工具条改为两行——首行只放主机名与按钮，第二行
> 状态文本独占整行；端口在窄列里落到地址下一行（`stackLabelPort`），延迟也单独占一行，不再被换行挤出
> `maxLines`。横屏 851 dp 与平板保持单行，1.0 倍竖屏的排版一字不变。
> 实测（molink3 5556 + 本机 core 40701 瓦片 640×360）：1.3 倍竖屏工具条文本 `10.0.2.2` [22,153][222,242] /
> `:40701` [22,242][191,331] / `640×360 · 9fps` + `1.4MB/s` + `延迟3ms` [22,337][309,595]，无省略号
> （`docs/screenshots/android-0.12.127-toolbar-portrait-font130.png`）；1.0 倍竖屏仍是三行、地址端口同一行
> [22,153][293,219]（`…-toolbar-portrait.png`）；横屏 1.3 倍仍是单行 `10.0.2.2:40701` + `延迟7ms`
> （`…-toolbar-landscape-font130.png`）。工具条增高只在 1.3 倍竖屏（底边 367 → 611 px），画面band
> `cropdetect` 前后不变（`crop=1080:608`，上下各 866 px 对称）；`testDebugUnitTest` 49 套件 302 例 0 失败，
> `logcat -b crash` 0 行，`adb install -r` Success、versionName 0.12.127 / versionCode 12127、
> `firstInstallTime` 仍为 2026-12-05 15:44:43。
> 未验证：两路会话时「⇄」药丸与端口同行的排布、真机各输入法下的字号（Google Sans vs 系统字体宽度）、
> 平板横竖屏（按判据仍是单行、宽度 851 dp 时地址与状态都放得下）。
> 旁证：`mobile/android-native` 从未进入 `main`——本分支根提交 `a6281bfa` 与 `origin/main` 的 `a4bffd13`
> 不是同一条历史（`git merge-base` 无解），`origin/main` 只有旧的 `mobile/android` WebView 壳，所以按
> `docs/release-policy.md`「只有一个 v<版本> tag，Android APK 随主 release 发」这条规程，原生客户端目前
> 没有任何发布路径。并入主干需要先定版本号口径（客户端 0.12.127 已经高于主干 0.12.95，直接对齐会让
> versionCode 回退、覆盖安装失败）。
> 会话切换页如实统计并可原地重试（0.12.128 / 12128）：切换页标题下那行原来固定写「N 个会话都还开着，
> 切换只换页面，不会重连」，而列表里可以有失败会话（红色「未连接 · 连不上主机」就在下一行），两种说法
> 直接矛盾；失败行也只能点进去到它的页面按「重新连接」，正在看另一路画面时等于要离开画面。现在
> `store/SessionSwitch.switchNote(总数, 在线数)`（纯函数，`SessionSwitchTest` 新增 4 例）按行统计：
> 全部在线保持原句，有没连上的写成「N 个会话 · M 个没连上；切换只换页面，不会重连」；面板用每个会话的
> `state` 订阅（`LaunchedEffect` + `collect`）更新这一行。失败/退避中的非当前行右侧多一枚琥珀色「重试」
> （复用通知那套 `notify.canRetry`，需要验证码/动态码的两种失败不给），点了就地 `retryNow()`，不切页、
> 不动当前会话的 socket 与画面；当前行不重复给按钮（它自己的失败页就有「重新连接」）。
> 实测（molink3 5556 + 本机 core 40701 + `tools/fake_display_host.py` 40999）：
> ① 40701 在线 + 40999 未监听 → 切换页标题下「2 个会话 · 1 个没连上；切换只换页面，不会重连。」，
> 失败行「未连接 · 连不上主机」+「重试」，当前行无按钮（截图
> `docs/screenshots/android-0.12.128-switcher-before.png` 为改前同一状态：写着「2 个会话都还开着」，
> `…-switcher-failed.png` 为改后）；② 宿主仍断开时点「重试」→ logcat `switch row retry: 10.0.2.2:40999`
> 与三条 `device probe failed: ConnectException`，随后回到失败态，当前 40701 的 `video-push on=true`
> 照常续约、无第二次 `hello`；③ 在 40999 起假宿主后点「重试」→ `hello stream=true av1=true push=true`、
> `frame seq=1 640x360 tiles=1 codec=bgra keyframe=true applied=true`，该行 2 秒内变「已连接 · 640×360」、
> 「重试」消失，标题行同时回到「2 个会话都还开着…」（订阅生效），40701 画面与连接未受影响
> （`…-switcher-recovered.png`）；④ 横屏 1.3 倍、三路（1 路失败）时「重试」完整显示，与右侧切换箭头
> 相隔 17 px，标题三段不裁剪（`…-switcher-landscape.png`）。`testDebugUnitTest` 49 套件 306 例 0 失败，
> `logcat -b crash` 应用 0 行，`adb install -r` Success、versionName 0.12.128 / versionCode 12128、
> `firstInstallTime` 仍为 2026-12-05 15:44:43。
> 未验证：真机；「需要验证码/动态码」两种失败不给「重试」只有 `canRetry` 的单测与通知侧的既有覆盖，
> 本轮没在会要码的宿主上构造该态；切换页在平板/折叠屏的行宽只按 1.3 倍手机推过。


> 捏合与双指滚动不再点一下主机（0.12.129 / 12129）：单指按下时主机立刻收到 `button 1 down`，
> 而真机上第二根手指总在几十毫秒后才落到屏上，同一段触摸于是被当成「按下 → 抬起」——用户
> 只是想放大或滚一下，主机上的图标/文件却被点开了；520 ms 长按右键也要先按左键再松开。现在
> 左键改为待发：按下只记落点，第一次拖动（越过 6 dp 滑动阈值）时以落点发 `move`+`button`，
> 原地抬起（单击）在抬起瞬间发送按下与抬起，长按只发右键、不发左键，第二根手指落下则丢弃
> 待发的按下（`multi-touch cancelled the pending click`）。触控板模式（按下不发给主机）与
> 物理鼠标（左键走触摸通路）行为不变。
> 实测（molink3 5556 + `tools/fake_input_host.py` 40851，640×360 瓦片 10 fps）：
> ① 旧包上 4 次捏合在主机侧各留下一次点击（`input #1/#2`、`#5/#6`、`#9/#10`、`#11/#12`
> 全是 `move … | button 1 down` + `button 1 up`；只有 `#3/#4` 与 `#7/#8` 是真正的单击）；
> 新包捏合日志只有
> `multi-touch cancelled the pending click` 与 `two-finger pinch`，主机 0 条 `input`。
> ② 单击仍点得准：点 (540,1000) 在 2.90× 下 → 日志 `tap 0.49693,0.40366`，主机
> `#13 move 0.49693,0.40366 | button 1 down` + `#14 button 1 up`。
> ③ 拖动：`#15 move 0.4523,0.40366 | button 1 down`（起点就是落点）→ `#16..#39` 24 条
> `move` → `#40 button 1 up`。
> ④ 长按 900 ms：主机只有 `#41 move 0.48418,0.517 | button 3 down` 与 `#42 button 3 up`，
> 全程没有左键。
> ⑤ 双指滚动（两指同一 SYN 帧）：10 条 `wheel dx=-1`、0 条 `button`。
> ⑥ 缩放仍只在本机：捏合到 2.92× 后画面带顶边由 866 升到 284（放大后的带子含底部
> 「2.9×」提示时测到 2163），双击后回到 866..1473（608 px）；点时按缩放矩形反算，点 (300,900) 得到
> `0.42592,0.35187`，与按 3.00× 矩形算的 0.4259/0.3522 一致。
> ⑦ 回归：触控板模式下轻点仍是 `trackpad click 0.5000,0.5000`（光标处，不按手指位置）；
> `input mouse motionevent DOWN/MOVE/UP` 仍是 press 在落点 → move → up。
> `testDebugUnitTest` 49 套件 306 例 0 失败，`logcat -b crash` 应用 0 行，`adb install -r`
> Success、versionName 0.12.129 / versionCode 12129、`firstInstallTime` 仍为
> 2026-12-05 15:44:43。截图 `docs/screenshots/android-0.12.129-zoom-gesture.png`、
> `…-zoom-reset.png`。
> 未验证：真机（两根手指的落屏间隔、按压力度与屏幕边缘）、平板；待发的按下若在第二根
> 手指落下前已越过 6 dp（快速双指滑动开头），仍会发出一小段带按键的拖动。

> 后台连接的白名单引导（0.12.130 / 12130）：会话跑在前台服务里，但系统省电（Doze/应用待机）
> 在锁屏后仍会限制后台网络，厂商省电还会直接回收进程——用户只能自己去系统设置里翻，App 此前
> 一个字都没说。现在设置页新增「后台运行」卡，状态直接读
> `PowerManager.isIgnoringBatteryOptimizations`（只展示，不做成可能与系统不一致的开关）：未加入时
> 写「省电策略可能限制后台连接」+ 一段后果说明 +「去设置」，已加入时写「已加入白名单」+「查看」；
> 按钮发 `ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS`（带 `package:`），没有该对话框的 ROM
> 退回电池优化列表，日志 `battery optimisations opened=…`。首页在有「已连接/连接中/重连中」的
> 会话且尚未加入白名单时多一张琥珀色卡片（失败卡不算，没有可保护的连接），已加入时不出现；
> 状态在 `ON_RESUME` 重读，从系统页返回即时更新。判定与文案抽到 `store/BackgroundKeep`
> （`BackgroundKeepTest` 4 例）。
> 实测（molink3 5556 + 本机 core 40701 彩条 640×360）：
> ① 未加入时首页（40701 已连接 + 40851 失败）出现「后台连接可能被系统限制」卡，标题/正文/
> 「去设置」完整（截图 `android-0.12.130-home-battery-card.png`）；点「去设置」弹出系统
> 「Let app always run in background?」（`…-battery-dialog.png`），点 Allow 后
> `dumpsys deviceidle whitelist` 多出 `user,com.molink.app,10192`，返回首页卡片随即消失；
> 设置页该卡为「已加入白名单 / 查看」、说明改为「系统不再为省电限制…」
> （`…-settings-battery.png`）。
> ② 反向：`cmd deviceidle whitelist -com.molink.app` 后按 Home 再回前台，设置页立刻变回
> 「省电策略可能限制后台连接 / 去设置」（`…-settings-battery-restricted.png`），回首页卡片也回来。
> ③ 断开唯一在线会话（只剩失败卡）后首页不再出现该卡片（`showHomeCard(liveSessions=0)`），
> 重新连接后又出现。
> `testDebugUnitTest` 50 套件 310 例 0 失败（新增 `BackgroundKeepTest` 4），`logcat -b crash`
> 应用 0 行，`adb install -r` Success、versionName 0.12.130 / versionCode 12130、
> `firstInstallTime` 仍为 2026-12-05 15:44:43。
> 未验证：真机各厂商（MIUI/EMUI/ColorOS 等）的自有省电开关——那些页面不认这个标准 intent，
> 只能保证进得去系统电池优化列表；无该对话框 ROM 上的 fallback 分支未实测。
> 会话页沉浸式全屏（0.12.131 / 12131）：远程画面页此前一直保留系统状态栏与手势条——时间/电量
> 压在画面上，底部导航条与工具条手柄争位置，横屏还白占约 48 dp。现在进入会话页即
> `hide(systemBars)`（`BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE`），回首页/设置时 `show` 恢复；
> HOME、通知栏、锁屏回来在 `ON_RESUME` 重新隐藏；会话内的画面/切换/剪贴板/文件四个整页面板
> 去掉状态栏内边距，只保留物理挖孔与手势区；工具条上移到屏幕顶端（仍按挖孔内边距避让）。
> 实测（molink3 5556 + 本机 core 40701 彩条 640×360）：会话页 `dumpsys window` 的
> statusBars/navigationBars 均 `visible=false`，截图无时间/电量图标与手势条
> （`docs/screenshots/android-0.12.131-session-immersive.png`），工具条主机名 y=153（挖孔 136 px
> + 6 dp，`…-session-toolbar.png`）；从顶部下滑状态栏临时显形（`…-transient-bars.png`），4 s 后
> 自动消失（`visible=false`），连滑两次可展开通知栏与快捷设置（moLink 会话通知在 Silent 组）；
> 按返回回首页两者恢复 `visible=true`（`…-home-bars-back.png`）；HOME 后再 `am start` 回会话页又
> 都 `visible=false`；横屏 `cmd window user-rotation lock 1` 工具条首行 y=17、x=158（左侧挖孔
> 136 px），画面 1920×1080 居中、左右黑边 210/210（`…-landscape-toolbar.png`，cropdetect），
> 竖屏 1080×608、上下 866/866；tall 挖孔 overlay 下工具条仍整体落在挖孔下方（y=149）；打开输入法
> 时只有 navigationBars 被键盘带出（`visible=true`），收起后回到 `visible=false`；画面面板标题
> y=182、无状态栏空带（`…-panel-immersive.png`）。`testDebugUnitTest` 50 套件 310 例 0 失败
> （纯窗口行为，无新增纯函数），`logcat -b crash` 应用 0 行，`adb install -r` Success、
> versionName 0.12.131 / versionCode 12131、`firstInstallTime` 仍为 2026-12-05 15:44:43。
> 未验证：真机（三键导航下隐藏导航条的手感、各家 ROM 的沉浸模式确认弹窗）、平板/折叠屏；
> 通知栏要连滑两次才展开（immersive sticky 的系统行为）。
> 下一步：真机走查仍是最大缺口；桌面端遗留（拖动断线、多编码器双客户端实测）可作下一项。
> 传输结束有系统通知（0.12.132 / 12132）：此前下载/上传结束只写在文件页的任务行里，用户按下返回
> 去首页或切到别的应用后，文件何时落到 Download/moLink 没有任何提示，失败也一样静默。现在
> `SessionRegistry` 为每个会话额外订阅 `files.tasks`，任务进入 DONE/FAILED 时按会话发一条
> `molink_transfers` 通知（标题/正文由纯函数 `notify/TransferText.transferNoticeText` 生成，按会话
> 合并成一条：单个是「下载完成 · big (9).bin / 已保存到 …」，一批是「N 个传输结束 · M 个失败」）；
> 文件页正开着该会话时跳过，因为任务行已经在眼前。点通知经前台服务 `ACTION_OPEN`
> +`EXTRA_FILES` 回到该会话并直接打开文件页。
> 实测（molink3 5556 + `tools/fake_file_host.py` 40911/40912，20 MB 与 300 MB）：
> ① 20 MB 下载在文件页内完成 → `dumpsys notification --noredact` 只有旧的失败行，没有新行（抑制生效）；
> ② 300 MB 下载中途停掉宿主 → 首页上方出现 `molink_transfers` 行，`android.title=下载失败 · big.bin`、
> `android.text=连接已断开`，`contentIntent` 为 startService；
> ③ 换 40912（20 MB，每块 60 ms）在文件页点下载后立刻按两次返回回首页 → 26 s 后新行
> `android.title=下载完成 · big (8).bin`、`android.text=已保存到 Download/moLink/big (8).bin`；
> ④ 下拉通知栏截图（`docs/screenshots/android-0.12.132-transfer-notification.png`）显示同一行；
> 点该行后 App 落在 40912 的文件页（标题「文件传输」、路径 `/fake`、任务行
> `big (7).bin`/`big (8).bin` 均「已保存」，截图 `…-transfer-notify-opened.png`），证明深链生效。
> `testDebugUnitTest` 51 套件 317 例 0 失败（新增 `TransferTextTest` 7），`logcat -b crash` 应用 0 行，
> `adb install -r` Success、versionName 0.12.132 / versionCode 12132、`firstInstallTime` 仍为
> 2026-12-05 15:44:43。
> 未验证：真机各 ROM 的通知渠道设置与锁屏展示、批量多文件时通知合并的观感（单测覆盖文案，未跑 10 个
> 文件的实批）、通知被用户关掉后是否还能在应用内看到结果（文件页任务行不受影响）。
> 首页会话卡片的传输状态（0.12.133 / 12133）：任务队列只在文件页里可见，离开页面后进行中的
> 下载/上传没有任何痕迹，失败也要等通知。现在卡片在会话状态行下多一行 `TransferQueue.cardLine`
> 生成的摘要：单个运行行「下载中 · 45% · big.bin」，一批「传输中 2 个 · 46% · 等待 1 个」，
> 只有排队时「传输排队中 N 个」，失败「N 个传输失败 · 点此查看」（红色）；完成/取消行不占位。
> 百分比只按 RUNNING 行汇总（排队行 done=0 会把一批拉成 0%），名字放最后以便被省略号裁掉，
> 点这一行经 `requestOpen(files=true)` 直接落到该会话的文件页，和传输通知的去向一致。
> 实测（molink3 5556 + `tools/fake_file_host.py --port 40911 --size-mb 40 --delay 0.06`）：
> ① 在文件页点 big.bin 下载后立刻两次返回 → 首页卡片 `下载中 · 9% · big.bin`，10 s 后同一行
> 变 `37%`（`uiautomator` 文本，截图 `docs/screenshots/android-0.12.133-transfer-card-running.png`）；
> ② 传完 38 s 后该行消失，通知栏出现 `下载完成 · big (10).bin`；
> ③ 再传 small.bin，6 s 后停掉假宿主 → 卡片变红行 `1 个传输失败 · 点此查看`
> （截图 `…-transfer-card-failed.png`），通知 `下载失败 · big.bin`；
> ④ 点该行直接打开 40911 的文件页（标题「文件传输」、路径 `/fake`，`big.bin` 行「连接已断开」+「重试」）。
> `testDebugUnitTest` 51 套件 324 例 0 失败（`TransferQueueTest` +7），`logcat -b crash` 应用 0 行，
> `adb install -r` Success、versionName 0.12.133 / versionCode 12133、`firstInstallTime` 仍为
> 2026-12-05 15:44:43。
> 未验证：1.3× 字体下这一行只有省略号（百分比在前，名字会被裁）；真机窄屏上长文件名的观感。
> 传输进度常驻通知（0.12.134 / 12134）：传输此前只有「结束」时进通知栏——离开文件页后，正在跑
> 的下载在首页卡片上有一行，锁屏或切到别的应用就完全看不到进度，也不知道还要多久。现在每个会话
> 一条 `molink_transfers` 常驻行（与结束行同一个 id，结束时原地换成结果，不叠两条）：
> 标题「正在下载 45% · big.bin」，正文「45% · 18.0 MB/40.0 MB · 857 KB/s · 剩余 43秒」（与队列行同一份
> 数字），进度条 0–100，只有排队时用无限进度条并写「传输排队中 N 个」；静音、只提醒一次，右侧
> 「取消传输」走服务 `ACTION_CANCEL_TRANSFERS` → `SessionRegistry.cancelTransfers` → `FileTransfer.cancelAll`，
> 只停这一路、不断开、不删别的会话。百分比只在新值变化时重发（一次传输 ≤100 次 notify，
> `numRateViolations=0`）。文件页开着时不发（面板任务行已经写着同样的话），关掉会话或全部断开时清掉。
> 判定与文案抽到 `transfer/TransferProgress.line`（`TransferProgressTest` 7 例）。
> 实测（molink3 5556 + `tools/fake_file_host.py --port 40960 --size-mb 60 --delay 0.4`）：
> ① 点 big.bin 后两次返回 → `dumpsys notification` 里 `android.title=正在下载 10% · big.bin`、
> `android.text=10% · 6.0 MB/60.0 MB · 808 KB/s · 剩余 1分09秒`、`android.progress=10 /
> progressMax=100`、`channel=molink_transfers 文件传输`、`actions=[0] "取消传输"`；下拉通知栏截图
> 为「正在下载 10% · big.bin」+ 约 10% 的进度条（`docs/screenshots/android-0.12.134-progress-shade.png`，
> 百分比写在标题里是因为进度模板折叠时只画标题和进度条、正文不显示——首版只写正文，实测看不见）。
> ② 下拉展开该行：正文完整、右侧「取消传输」（`…-progress-expanded.png`，当时 12%、剩余 5分56秒）。
> ③ 点「取消传输」→ logcat `MolinkFiles: cancel all tasks=1` + `MolinkNotify: cancel transfers:
> 10.0.2.2:40960 tasks=1`，假宿主 `{"type":"file","action":"cancel","id":7}` →
> `CANCEL RECEIVED id=7 after 15663104 bytes`；通知行消失（只剩会话行，
> `…-progress-cancelled.png`），`Download/moLink` 没有新增半截文件，会话仍是「已连接 · 640×360」。
> ④ 另一路 60 MB 正常跑完：同一 id 的行变成 `下载完成 · big.bin` / `已保存到 Download/moLink/big (13).bin`，
> `progress=0`、`flags=0x18`（不再常驻），60 629 504 字节文件在盘上。
> ⑤ 面板开着的回归：在文件页点下载 3 s 后 `dumpsys notification` 只有会话行（没有传输行），
> 面板自身「传输任务 · 1 · 进行中 1」；随后面板「全部取消」确认框文案不变、取消成功。
> `testDebugUnitTest` 52 套件 331 例 0 失败（新增 `TransferProgressTest` 7），`logcat -b crash`
> 应用 0 行，`adb install -r` Success、versionName 0.12.134 / versionCode 12134、`firstInstallTime`
> 仍为 2026-12-05 15:44:43。
> 未验证：真机锁屏/锁屏通知的样式与节流；上传与批量（多文件）只有单测文案；后台被杀导致的
> 半截下载（见下条观察）。
> 观察（已修，见下条）：用 `adb install -r` 覆盖安装会在传输中途杀掉进程，MediaStore 里留下
> `.pending-<id>-big.bin`（本轮 48 MB、02:12）且 `IS_PENDING=1` 的行不会被收尾。
> 冷启动清理未完成下载（0.12.135 / 12135）：被中断的下载此前无人收尾——进程被杀（覆盖安装、
> 划掉任务、系统回收）后 MediaStore 里留着 `IS_PENDING=1` 的行和 `.pending-<id>-<名>` 文件，
> 文件管理器不列、队列里也不存在，永远不会完成。现在 `MoLinkApplication.onCreate` 在后台线程
> 调 `LeftoverDownloads.cleanNow`：只查 `Download/moLink`（`RELATIVE_PATH LIKE`）、只要 pending 行
> （MediaStore 默认把 pending 从查询里过滤掉，API 30+ 需 `QUERY_ARG_MATCH_PENDING=MATCH_INCLUDE`），
> 删行即删文件；文案与路径判定是纯函数（`LeftoverDownloadsTest` 4 例）。
> 实测（molink 5554 + `tools/fake_file_host.py --port 40960 --size-mb 60 --delay 0.4`）：
> ① 下载 big.bin 5 s 后 `ls -a` 见 `.pending-1797187939-big.bin`（786 432 字节），`am force-stop`
> 后文件仍在；② 重装 0.12.135 启动 → logcat `MolinkFiles: pending scan rows=4 cleaned=1` 与
> `cold start: 已清理 1 个未完成的下载（big.bin）`，目录里 pending 文件消失，
> 同目录 3 个已完成文件（`file`、两个 deb）原样保留；③ 再次冷启动 `rows=3 cleaned=0`，
> 说明已发布的行不会被误删。首版只用 `IS_PENDING=?` 作 selection，实测 `rows=0`（MediaStore
> 把 pending 行过滤掉了），改为 query args 的 `MATCH_INCLUDE` 才可见。
> `testDebugUnitTest` 53 套件 335 例 0 失败（新增 `LeftoverDownloadsTest` 4），`logcat -b crash`
> 应用 0 行，`adb install -r` Success、versionName 0.12.135 / versionCode 12135。
> 未验证：API 29（`MATCH_INCLUDE` 在 30 才加入，29 依赖“属主可见”假设）与真机。
> 下一步：0.12.133 遗留的 1.3× 字体下卡片传输行只剩省略号；真机走查仍是最大缺口。

1. WebSocket 连接宿主：握手字段照 `frontend/src/lib/client.ts` 的 `hello` / `welcome`，
   URL `/ws/session?token=...`，token 从 `/api/device` 取；会话页显示“连接中/已连接/错误”状态。
2. 接收 tile 帧并按 MOLK 帧头解包，渲染到 Compose Canvas（先支持 BGRA，后 deflate）；
   指针事件转成 `move` / `button` 输入发回宿主。
3. MediaCodec 硬解 VP9/H.264，替换 Canvas 路径；tile 路径保留给静态画面。
4. 键盘只在工具条按钮或宿主文本焦点事件时呼出；点画面绝不出键盘。
5. 双指滚动、长按右键、双指捏合本地缩放（缩放后指针映射同步换算）。
6. 断线重连、最近主机持久化、文件传输。

每步验收：`./gradlew assembleDebug` 成功 → `adb install -r` → 启动 → `adb exec-out screencap` 截图。

## 任务 B：Windows 远程测试（两套系统）

容器（dockur/windows，KVM 加速，自动安装）：

- `win10`：Windows 10 x64，VNC http://127.0.0.1:8006 ，RDP 127.0.0.1:3389，用户 Docker / admin
- `win7`：Windows 7 Ultimate（dockur `7u`，OS x64），装 **x86 应用**（WoW64）验证 x86 构建；x86 系统镜像源在本机不可达（archive.org 超时、files.dog 403），故先用 x64 系统跑 x86 二进制。VNC http://127.0.0.1:8007 ，RDP 127.0.0.1:3390
- 安装包已挂进 OEM：win10 用 `moLink-0.12.52-setup-x64.exe`，win7 用
  `moLink-0.12.52-native-setup-x86.exe`，`install.bat` 静默安装（日志 C:\OEM\install.log）
- 存储目录：`/home/zwy/vms/win10`、`/home/zwy/vms/win7`

测试项（每项都要有证据：截图、日志行或字节数）：

1. 宿主运行：`molink.exe` 启动、`/healthz` 200、设备 ID 可读；
2. 从 Linux/安卓客户端连 Windows 宿主：首帧时间、分辨率、颜色正确；
3. 键鼠注入：移动、点击、长按拖动、滚轮、组合键；
4. 剪贴板双向（文本）；
5. 文件上传下载；
6. 断线重连耗时；
7. 两种系统同一构建的差异（Win7 无 DWM/新 API 的降级路径）。

## 任务 C：桌面端遗留

- 拖动从左上往右下会断：抓 `journalctl --user -u molink-dev.service` 的
  `input.drag`、`stream on`、`capture mode` 时间线，确认是切流空档还是按钮丢失。
  已用 `tools/pointer_probe.py` 在 Windows 宿主上排除宿主侧：4 s / 56 次移动的对角线
  拖动全程按住（画面 11–14 帧/s，记事本整块文本被选中）。剩下的怀疑在 Web 客户端的
  指针捕获或画面重绘路径，需在本机用同一份页面复现后看 `input.drag` 时间线。
- 多编码器：见 `docs/multi-encoder.md`，缺 supervisor 并集与双客户端实测。

## 纪律

- 只用 `zhuweiye <61441059+Antruly@users.noreply.github.com>` 提交；文案不出现 AI/工具名。
- 不编造：没验证就写“未验证”。
- 只提交能编译的改动；push 遇到 `cannot lock ref` 就推到新分支名并说明。
