# 移动端重做：Android 客户端重设计

记录时间：2026-12-03。来源：真机使用反馈——APK 功能差、页面设计差、移动端适配差。
现有实现是 `mobile/android` 的 Kotlin + WebView 壳（README 标注 M1/M1.5，stage A），
它直接加载宿主 Web UI，只补了手势、文件选择、下载、最近主机、前台服务和按键条，
没有原生解码器，界面与交互仍然是桌面网页缩在手机屏上。

## 结论

保留现有壳作为兜底，另起一个**原生客户端**（Kotlin + Compose），
不再用 WebView 承载会话界面。目标是“手机上像远程桌面客户端”，不是“手机浏览器打开网页”。

## 现有问题（要解决的）

- 会话界面是桌面 Web 布局，横屏/竖屏都没有为手指设计；
- 触控板式手势与真实指针语义混在一起，拖动、右键、滚轮不自然；
- 视频走 Web UI 的 canvas 解码，耗电、发热、延迟高，没有 MediaCodec 硬解；
- 没有原生的会话列表/最近主机之外的连接管理，断线重连体验差；
- 键盘、组合键、输入法、剪贴板都是桥接补丁，不是原生输入法集成；
- 文件传输依赖 Web 端下载器与浏览器选择器，路径与进度不可控；
- APK 只覆盖基本“能连”，分辨率、码率、方向切换没有按手机网络自适应。

## 触控与输入习惯（移动端适配）

- **点画面不出键盘**：手指点、长按、拖动画面都只当作鼠标事件，绝不 focus 隐藏输入框，
  因此不会弹输入法。键盘只在两种情况下出现：用户点工具条上的键盘按钮，
  或宿主回报“远端有可编辑控件获得焦点”（后续由协议事件触发）。
- **触控板/鼠标模式**：单指移动指针（默认直接指针，点哪打哪）、单指轻点=左键、
  长按=右键、两指滑动=滚轮上下/左右、双指捏合=只缩放本地画面。
  拖动使用 pointer capture，手指移出画面不丢按钮。
- **物理键鼠**：蓝牙/OTG 键盘的按键按 `KeyboardEvent.code` 直达宿主（修饰键左右分开，
  与组合键条同一 `input` 批量形状）；物理鼠标的悬停移动、滚轮与右键/中键走系统通用运动事件，
  左键仍走触摸通路（保留边缘夹取），鼠标不会触发“长按=右键”，触控板模式对鼠标强制直接指针。
- **键盘收起**：点画面空白处或返回键收起输入法，不改变指针位置。
- **横竖屏**：旋转不重连，只重排画面与工具条；缩放与指针映射同步重算。

## 产品要求（验收标准）

用户要的是“正规的 App”，不是网页套壳。以下每条都要能在真机上验收：

1. **功能全面**：连接管理、画面、触控/鼠标、键盘与中文输入法、剪贴板双向、
   文件上传下载、画质切换、断线自动重连、多会话，一个都不少。
2. **提示与交互友好**：连接中/重连中/无响应/编码不支持/权限缺失都有明确文案和进度，
   不用弹一堆技术术语；错误给出“下一步该点哪里”，不静默失败。
3. **切换自如**：会话之间、前台后台、横竖屏、Wi-Fi/移动网切换都不重连、不黑屏；
   切回前台立刻续播（最后一帧先显示，再补关键帧）。
4. **显示正常**：任意 DPI/刘海/手势条下画面不拉伸、不裁切、不模糊；
   保持宽高比，黑边对称；HDR/色彩不被二次转换搞反。
5. **缩放正常**：双指缩放只缩放本地画面，不发给宿主；缩放后指针坐标映射必须跟着变，
   点哪打哪；双击复位；缩放/平移有边界，不会把画面拖出屏幕。
6. **呼出正常**：底部工具条、键盘、剪贴板、画质面板都能一键呼出/收起，
   不遮挡画面关键区域；从后台呼出 App 回到原会话原位置。

## 参考 RustDesk 安卓端的页面与功能

布局和功能对齐 RustDesk，交互层用我们自己的触控模型。可以照搬的部分：

- **首页**：远程 ID/地址输入框 + 连接按钮、最近连接列表（带缩略信息和删除）、
  收藏、设置入口、扫码连接；空状态给出“输入对方 ID 或扫码”的引导。
- **会话页**：画面全屏铺满，顶部/底部工具条默认收起，点屏幕中部或从边缘滑出；
  工具条按钮：键盘、鼠标模式、画质、全屏、断开。
- **键盘**：系统输入法直接输入；上方一排组合键（Ctrl/Alt/Shift/Win/Esc/Tab），
  可锁定，长按连续。
- **画质面板**：自适应 / 流畅 / 高清，显示当前码率和分辨率。
- **文件传输**：独立面板，上传/下载两个列表，进度、速度、取消。
- **设置**：解码方式（硬解/软解）、显示（拉伸/原始比例）、网络（仅 Wi-Fi 传输文件）。
- **悬浮球**（可选）：回到会话/呼出工具条。

不照搬、保留我们自己的：

- **单指 = 直接指针**（点哪打哪），不做 RustDesk 默认的触控板相对移动；
- **两指滑动 = 滚轮滚动**（上下/左右），不是缩放；
- **长按 = 右键**，不用“双指点击”；
- **双指捏合 = 本地画面缩放**，只改显示不改输入比例（缩放后指针映射同步换算）；
- 拖动使用 Pointer Capture 语义，手指移出画面也不丢按钮。

## 重设计方向

1. **原生 UI**：Compose 的会话页（无 WebView）。顶部极简状态条，画面占满，底部可收起的
   工具条（键盘、剪贴板、画质、断开）。竖屏时画面自适应宽度并允许双指缩放/平移。
2. **原生解码**：Kotlin 侧实现 MOLK 视频包解析 + `MediaCodec` 硬解 VP9/H.264/AV1，
   纹理渲染到 `SurfaceView`/`TextureView`；tile 路径保留给静态画面（省电）。
   服务端已有 VP9/H.264/AV1 多路能力（见 `docs/multi-encoder.md`），客户端按硬解能力选一路。
3. **输入模型**：触屏默认“直接指针”（点哪打哪），双指=滚轮，长按=右键，
   双指缩放=画面缩放（不发给宿主）；提供“触控板模式”切换。拖动使用 Pointer Capture
   语义，按下后手指移出画面也不丢按钮。
4. **连接管理**：原生会话列表 + 最近主机 + 二维码/验证码；断线自动重连，
   沿用服务端的快速判死（9s）与不换轨策略；重连时保留画面最后一帧并显示水印。
5. **输入法与剪贴板**：原生 `InputConnection` 直接输入文本；剪贴板双向同步，
   走已有 `clipboard` 协议，不经过 WebView 桥。
6. **文件**：原生上传/下载队列，进度、断点、保存到 `Download/`，
   与 Web 端的 `download.progress` 事件对齐。
7. **自适应**：按网络类型选择码率与编码（Wi-Fi 优先 H.264/VP9/AV1 硬解，移动网降分辨率），
   横竖屏切换不重连。
8. **保留 WebView 壳**：作为旧设备/快速验证入口，不再作为主客户端。

## 分阶段

1. 原生会话页 + MediaCodec 解码 + 指针/滚轮输入（先跑通一条链路）。
2. 键盘/输入法、剪贴板、旋转与缩放。
3. 连接管理、断线重连、最近主机。
4. 文件传输、画质选择、网络自适应。
5. 打包签名、ABI 拆分（arm64-v8a 为主）、崩溃与耗电回归。

### 当前进度（原生客户端 `mobile/android-native`）

- 已完成：首页地址/验证码输入、最近主机（写入应用私有 SharedPreferences，重启与升级后
  仍在；只存地址/别名/时间，验证码不落盘，可单条删除）；会话页建立 WebSocket 会话
  （`/api/device` 取本机会话 token，或使用填写的验证码，`hello` 字段与 Web 端一致），
  按 `welcome` 显示分辨率、tile 编码、主机版本与错误文案；心跳保活。
- 已完成（tile 路径）：按 MOLK 帧头解包 `frame`，BGRA/RGB24/RGB565/gray8 与
  `deflate_*` 变体展开到 ARGB 位图，关键帧建图、增量帧叠加；Compose Canvas
  等比例居中绘制（edge-to-edge，上下留黑边对称）；上报 `viewer` 统计；
  单指直点即主机鼠标（按下同批 `move`+`button`，拖出画面按边缘夹取，抬起释放）。
- 已完成（视频路径，步骤 3）：`hello` 声明 `video_push`/`h264_stream`/`vp9_stream`/
  `vp8_stream`，并在设备有 `video/av01` 解码器时声明 `av1_stream`（`DecoderSupport`），
  `welcome.video_push` 为真时改用主机推帧（不再 `request-frame` 轮询）；
  单瓦片流帧（codec 12/14/15/16）把 tile 0 的字节整帧交给 `MediaCodec`，VP9/H.264/AV1
  硬解到 `TextureView`；关键帧重建解码链（`flush()`，首帧不 flush）、无关键帧前的
  增量帧丢弃、画面尺寸变化/表面重建后发 `request-keyframe`。tile 路径保留给静态画面
  与只发瓦片的主机，视频首帧解码后 Canvas 让位给纹理，二者共用同一个等比矩形，
  指针坐标换算一致。会话工具条分两行显示 `分辨率 · fps` 与 `速率 · 延迟`；解码名在
  画质面板的「当前解码」里（tile 与流都显示，避免工具条被长名字挤掉）。
- 已完成（键盘，步骤 4）：键盘只从工具条键盘按钮呼出；点画面永远是主机鼠标点击，
  键盘已呼出时点画面会顺手收起它，绝不因为点画面弹键盘。隐藏输入框固定带一个哨兵
  空格，输入法提交的字符按 `input` + `k:"text"` 发回（每条上限 4096 字节，超出按
  UTF-8 边界分片），退格/回车/Tab/Esc/方向键等以 `k:"key"` + 浏览器 `KeyboardEvent.code`
  发送；拼音候选（`composition` 非空）只留在本地，上屏才发。硬件退格在这里只有
  KeyDown、没有 KeyUp，所以按键按「一次按下」成对发送（down+up），长按的重复 KeyDown
  就是重复按键。主机目前没有「输入框获得焦点」的消息，所以入口只有工具条按钮。
- 已完成（物理键盘，0.12.98 / 12098）：蓝牙/OTG 键盘在会话页直接控制远端。此前只有隐藏
  输入框有焦点（开过输入法）时退格/回车/方向键才有反应，字母到不了主机；而且没有焦点时
  Compose 把方向键当焦点移动，焦点落进隐藏输入框、键盘弹出来盖住画面。现在会话页在
  `Activity.dispatchKeyEvent` 接管没被本地消费的按键：字母/数字/符号/功能键按浏览器
  `KeyboardEvent.code`（`KeyA`、`Digit1`、`Comma`、`F1`…）发送，手机真正按住的
  Ctrl/Alt/Shift/Win（左右分开）包在同一条 `input` 批量里按下再逆序释放，与组合键条同一
  形状；返回键、音量/电源/媒体键留给手机（返回键照旧先关面板再收会话），面板、对话框与
  已打开的输入法先消费按键。映射在 `net/HardwareKeys`（`HardwareKeysTest` 6 例）。
  实测：`input keyevent` 的 A/Q/Enter/Backspace/F1/方向键到主机各一条批量；
  `input keycombination 113 50`/`60 29`/`57 66` 得到 ControlLeft+KeyV、ShiftRight+KeyA、
  AltLeft+Enter；文件面板打开时按键不落到主机；输入法打字仍是 `k:"text"`。
  未验证：实体手机与真实蓝牙键盘（键位跟随手机布局）、长按连发。
- 已完成（手势，步骤 5）：单指仍是主机鼠标；按住不动 520 ms 是右键单击（与 Web 端
  touchpad 同一条规则，触发时只发右键按下/抬起，不先按左键，带一次触觉反馈）；双指
  拖动在 1× 时按累积位移换算成整档滚轮（14 dp 一档，`k:"wheel"`，与 Web 端同符号），
  放大后改为平移本机画面；双指捏合只改本机显示（1×–6×，以两指中点为锚点，缩放后
  指针坐标按同一变换反算，所以点哪落哪）；双击在放大状态复原 1×（第一次点击照常
  发给主机，第二次只复原、不发送）；平移被限制在等比矩形内，不会露出空白。
  左键不再在按下瞬间发给主机：第二根手指晚几十毫秒落到屏幕上（真机捏合/双指滚动
  几乎总是如此）会把同一段触摸变成缩放或滚动，按下即发的左键会在主机上点开手指
  下面的东西。现在按下只记一个待发点，第一次拖动、520 ms 长按或手指原地抬起（单击）
  才发 `move`+`button`。
  `TextureView` 用 `graphicsLayer` 缩放而不是改控件尺寸——改尺寸会让纹理缓冲重新分配，
  解码器仍按原分辨率出帧，画面会变黑。
- 已完成（连接管理，步骤 6 前半）：断线自动重连——socket 关闭/连接失败/欢迎超时/15 秒
  无任何消息（半开连接、Wi-Fi 换移动网）都会进入重连，0.5/1/2/4 秒退避、之后每 8 秒一次，
  最多 15 次；每次重试重新取 `/api/device` token 再握手，成功后计数清零。重连期间保留
  最后一帧并显示「连接中断…立即重连」提示条，手动重试可跳过等待；验证码/策略类错误
  （invalid_token、host_locked、access_denied 等）不重试，直接提示改码。重连后新会话若
  换编码（VP9↔H.264）解码器会重建，关键帧重新锚定。
- 已完成（文件传输，步骤 6 后半）：工具条「文件夹」进入全屏文件页——远端目录浏览
  （`file`/`browse` → `listing`，卷根或任意目录，Windows 路径用宿主自己的分隔符回拼）、
  下载（`request` → `sending`，逐块 `pull`，二进制 `file_data` 按 offset 顺序写盘，
  `eof` 后校验字节数）与上传（SAF 选择文件，可一次多选：按选择顺序逐个入队，
  读不出大小的文件跳过并在底部说明数量；`offer` → `accept`，按宿主 `chunk` 发块，
  以 `file-ack` 做 4 块滑动窗口、`file-nack` 才回退重发，最后 `complete` → `done`）。
  同一时间只跑一个传输，其余排队；任务条显示方向、百分比、字节数和结果，可取消。
  运行行另给实时速率与剩余时间（`transfer/TransferRate`：每条进度读数合成一个平滑速率，
  停滞时衰减，剩余时间向上取整），排队行仍是「排队中」；下载完成后行名与「已保存到」取自
  MediaStore 行里的真实文件名，同名文件由系统改名成 `name (1).bin` 时不会报成原名字。
  失败的任务保留发起时的请求（下载的远端路径、上传的 SAF URI），行内直接给「重试」：
  置回排队、进度归零、重走 `request`/`offer`，不必回到目录再找一遍；成功或「清除记录」
  后释放请求，断线重试同样先过「仅 Wi-Fi 传文件」守卫。
  上传落在**当前浏览的目录**：`offer.dest` 带上面板正在显示的绝对路径（两端分隔符都原样
  传递），按钮文案随之变成「上传到此文件夹 · 可多选」；在卷列表页（尚未进入任何目录）仍
  不带 `dest`，由主机放进它自己的 `<下载根>/<设备>/<日期>/`。上传完成后若队列已空且目标正是
  屏幕上的目录，自动重发一次 `browse` 把新文件显示出来。目录根部（`/`、`C:\`）的「上级」
  按钮改为回到卷列表——此前到了文件系统根就再也回不到卷列表。
  Android 10+ 通过 MediaStore 写入公共 `Download/moLink/`（`IS_PENDING` 到完成才发布，
  无需存储权限）；旧版本落到应用自己的 Download 目录。
- 已完成（画质与网络自适应，步骤 6 收尾）：工具条「画质」进入全屏面板，档位
  自动 / 流畅 / 均衡 / 高清 / 无损 / 极速；选中即发 `session-preset`（字段与 Web
  端一致：preset、fps、quality、bitrate_kbps、rate_mode、format、chroma、codec），
  主机回执的 preset 与实际 fps/codec/format 显示在面板顶部；`bad_preset` 只在面板里
  提示，不会触发重连。每台主机的档位写入 SharedPreferences，重连、重启后恢复，
  并在每次 `welcome` 之后重发（preset 是 viewer 级、按会话生效）。
  「自动」在手机上解析，不交给主机：Wi-Fi / 以太网 → `hd`（45 fps），移动网络 →
  `custom` 24 fps / 2500 kbps CBR / 4:2:0（smooth 的 6 Mbps 是 LAN 数字），无网或
  未知网络 → `balanced`。`ConnectivityManager` 默认网络回调监听 Wi-Fi ↔ 移动网切换：
  档位为自动时立即重发新计划；用户手动固定的档位不被网络覆盖（面板同时显示当前网络，
  由用户自己决定）。实测模拟器 Wi-Fi → 移动网络 → Wi-Fi，客户端日志
  `preset auto on 移动网络 -> custom` / `-> hd`，主机回执 `custom 24fps` / `hd 45fps`，
  主机 `stream on ... fps=30` 与所选档位一致；切换网络时的断线由既有自动重连收回。
- 已完成（网络延迟）：`ping` 的时间戳由主机 `pong` 原样回传，客户端据此算真实往返
  （异常/过期样本丢弃，四次平滑），工具条以「延迟Nms」显示并按 80 / 250 ms 分
  绿 / 琥珀 / 红；同一数值每秒随 `viewer` 统计上报，主机据此判断链路并在高时延下
  降码率（实测诊断日志 `transport.rtt rtt_ms=…`、`quality.qos action=down
  reason=rtt`）。延迟只反映当前 socket，重连即清零，失败横幅不带旧数字。
- 已完成（组合键条）：工具条「…」打开底部组合键条。第一行 Ctrl / Alt / Shift / Win
  是**可锁定**的修饰键：点一下在主机按下并高亮，再点一下松开；随后的功能键把已锁定的
  修饰键包在一次 `input` 批量里（修饰键 down → 键 down/up → 修饰键逆序 up），点完自动释放。
  第二行是 Esc / Tab / Enter / ⌫ / Del / 方向键，九个键在 1080 宽屏上正好排满一行，窄屏或
  放大字号时横向滚动；第三行单独放一次点按完成的组合（Ctrl+C/V/X/A/Z/S/F/W、
  Ctrl+Shift+Esc、Alt+Tab/Esc/F4、Win+D/E），行首提示「快捷键行可左右滑动」，
  不必先滑过一排方向键才能看到组合。关闭组合键条、打开输入法
  或断线都会先释放锁定的修饰键，不让 Ctrl 卡在主机上；单测 `ComboKeysTest` 固定事件顺序。
- 已完成（剪贴板）：工具条「剪贴板」进入全屏面板，双向文本同步。
  接收方向：主机在会话建立时和每次剪贴板变化时推 `clipboard-sync`，客户端记下文本；
  「自动接收」开启（默认）时把每一条新值写进手机剪贴板（Android 自己会弹出复制预览，
  不再叠加自家提示条），面板里可关闭；「刷新」发 `clipboard get`，「复制到手机」手动写一次。
  发送方向：面板输入框可直接输入，或「从手机粘贴」把手机剪贴板读进输入框（前台才读得到），
  「发送」以 `clipboard set` 发给主机，主机写进它自己的系统剪贴板并通知其它 viewer。
  超过 192 KB 或空文本在本地就拒绝（`ClipboardText`，单测 `ClipboardTextTest`）；
  `not_implemented` / `clipboard_too_large` / `bad_clipboard` 与请求后 5 秒内的 `forbidden`
  只在面板提示，不会当成断线去重连。
  文件剪贴板（0.12.100 / 12100）：`hello` 声明 `clipboard_pull`，`welcome.clipboard_pull`
  为真时面板列出主机复制的文件（`clipboard-sync.files` 的 `id/name/size`，8 个上限），
  每行「下载」按 256 KiB 分块发 `{"type":"file","action":"clipboard-pull","id","offset","length"}`，
  收 `0x18`（`u32 id + u32 status + u64 offset + 字节`）写进 `Download/moLink`，行内跟进
  百分比、取消、完成后「打开」（无处理应用时提示）。主机报状态 2（剪贴板已变化）或偏移
  不符即整行失败并删掉半截文件，不留不完整的下载；同一份复制的 `text/uri-list` 文本不再
  当成文本剪贴板，避免把文件列表冲掉。分块与状态判定在 `net/ClipboardPull`、行匹配在
  `transfer/ClipboardTask`（单测覆盖），端到端用 `tools/fake_clipboard_host.py`
  （`--with-gone-file` 可演示状态 2 的拒绝路径）。
  手机文件 → 主机剪贴板（0.12.118 / 12118）：面板下半区「发送文件到主机」多选手机文件，
  先按普通上传通道传到主机（进度、取消、仅 Wi-Fi 守卫都与文件页一致，上传行出现在文件页
  队列里），每个 `done` 的绝对路径收集起来，最后一个文件结束后再发一条
  `{"type":"file","action":"clipboard-set","paths":[...]}`，主机回
  `{"action":"clipboard","ok":true,"count":N}` 后提示「已把 N 个文件放进主机剪贴板，可在
  远程桌面粘贴」。逐文件发送会在中途失败时留下一半的剪贴板内容，所以只有整批落定才发送；
  失败/取消的文件只是少一个路径，整批都没落地则不发空的 `clipboard-set`。只有
  `clipboard_write` 与 `files_write` 同时授予、且 `welcome.clipboard` 为真时才可选文件，
  否则按钮置灰并写明原因（未授权上传 / 未授权写剪贴板 / 主机没有剪贴板后端）。
  计数与判定在 `transfer/ClipboardBatch`（单测 `ClipboardBatchTest`）。
- 已完成（切后台/旋转、会话恢复）：配置变更只重排画面，`TextureView` 与解码器都不重建
  （实测旋转与 Home 返回后 `decoded` 计数继续累加、无 `decoder started`、无重连）。
  系统回收进程后任务回来时，`rememberSaveable` 恢复会话并自动重连；会话页把上一帧
  存成 `cacheDir/last-frame` 的 JPEG（离开前台/离开会话时由 `TextureView.getBitmap()`
  抓取），重连期间先画这张快照，收到 keyframe 后由实时画面覆盖，不再回到黑屏或首页。
  注意：验证码只随系统保存的实例状态走（不落盘），从桌面重新冷启动时仍需输入。
- 已完成（会话不随页面结束 + 会话列表）：连接（socket、解码表面、上一帧快照）从
  会话页上移到应用级 `SessionRuntime`，由 `SessionRegistry` 按主机地址持有。系统返回键
  或工具条左箭头只回到首页、**不断连**：首页顶部「进行中的会话 · N」逐条列出每个会话
  （主机、`已连接 · 分辨率` / 重连中 / 失败原因，按钮「返回会话」「断开」，失败时另有
  「重试」）；连另一台主机不再替换正在运行的会话，而是新增一路（上限 4 路，第 5 台
  在首页直接提示先断开一个）。切换会话只是换页面：每路自己持有 socket/解码器/快照，
  隐藏时卸载表面、释放解码器、丢帧，回来时重新挂表面并 `request-keyframe`，用缓存
  快照垫底。进程被回收时 `rememberSaveable` 恢复整个会话列表并逐一重连（验证码同样
  只随实例状态走）。实测（模拟器 molink2 + 本机 core 40701 + `--no-capture` 第二实例
  40731）：「进行中的会话 · 2」两卡同显 `已连接 · 1920×1080` / `已连接 · 640×360`；
  分别点「返回会话」得到各自的远端桌面与彩条测试图，工具条主机名随会话变化；断开
  第二路后卡片回到 1 个，40731 的 WS 连接消失而第一路继续出帧（`surface
  1920x1080 ready`、解码计数不断）。
- 已完成（隐藏会话降载）：会话页按生命周期发 `video-push on/off` 租约（每 10 s 续一次，
  主机 15 s 过期）。回首页、切后台、锁屏都发 `off`，主机立刻停掉对该会话的推帧；回来发
  `on`、重挂表面并 `request-keyframe`。实测（molink2 + `--no-capture` 24 fps 宿主 40731）：
  在看时主机 `frames_sent` 48–49 帧/2 s、`kbps≈180 000`，按返回键/Home 后两个窗口内降到
  `frames_sent=0 queue_depth=0 kbps=0`，回会话 2–3 s 恢复 24 fps，无重连、无黑屏。重新
  开启推流的第一个窗口主机会按历史补帧（`queue_depth` 162–330、`dropped` 161–329 后回落），
  与客户端的关键帧请求重复，留作主机侧优化。
- 已完成（主机侧：隐藏期间的帧不再回放）：`video-push` 从 `off` 回到 `on` 时，主机把该会话
  的游标直接推到最新采集序号，并在流模式下等客户端已经请求的关键帧（`rebase_pending`，
  2 s 未见关键帧则退回正常路径）——隐藏期间采集的帧既不编码进补帧队列，也不再被记成
  `dropped`。`tools/check_video_resume.py` 用合成 24 fps 宿主连一条推流会话，隐藏 8 s 再开：
  旧内核 `queue_depth=214 dropped=213`（FAIL），新内核 `queue_depth=2 dropped=0`（PASS），
  恢复后 2 s 内 48–49 帧与隐藏前一致；`tools/smoke_video_push.py` 仍 PASS。整机复测
  （molink2 + 40761 合成宿主）：回首页 15 s 宿主 `frames_sent=0`，返回会话后 `dropped=0`、
  `queue_depth=2`、17→48→49 帧/窗口，彩条画面正常。
- 已完成（会话列表重命名、排序与全部断开）：卡片按显示名排序（小写比较，同名字段再按
  地址），改名后卡片立刻换位；标题右侧的铅笔打开重命名对话框，名称只存在本机——同时写进
  最近连接列表，重启后仍在——卡片在改名后把地址作为第三行保留（地址才是主机身份），
  会话页工具条也用改后的名字。会话区标题右侧「全部断开」先弹确认框（“N 个会话的连接会
  立即关闭，进行中的文件传输也会停止”），确认后整表清空、逐路关闭 socket。实测（molink2，
  40701 桌面 + 40731 彩条两路并行）：`10.0.2.2:40701` 改名 `Desk-A` 后卡片由第 1 位落到
  第 2 位、卡片下多出灰色地址行、工具条显示 `Desk-A`；force-stop 重启应用后最近连接里
  仍是 `Desk-A`；「全部断开」确认后首页卡片归零、40731 宿主监听连接从 2 条降到 0、
  宿主 `viewer` 统计行停止，返回首页无重连、无崩溃（`logcat -b crash` 0 行）。
- 已完成（最近连接收藏，0.12.59 / 12059）：每条最近连接右侧一个星标，点一下即收藏，
  收藏项固定排在最近列表最前（其余仍按上次连接时间倒序，末位再用地址稳定排序），标题行
  右侧显示「N 个收藏置顶」。收藏写进同一份 SharedPreferences，重启与升级后保留；再次
  连接被收藏的主机只刷新时间、不会掉星。实测（molink2）：`10.0.2.2:40799` 与
  `10.0.2.2:40701` 两条时把较早的 40701 收藏，它从第 2 位升到第 1 位、星标变实心；
  force-stop 重启后顺序与星标仍在；取消收藏后 40799 回到第 1 位、提示消失；再把 40731
  收藏后连接 40701（最新时间 04:23），40731 仍排在 40701 之上，说明连接不会挤掉置顶。
  `RecentHostsOrderTest` 覆盖置顶优先、时间倒序、同时刻按地址、重复地址去重。
- 已完成（冷启动恢复上次会话，0.12.60 / 12060）：应用把上次真正连上过的主机写进本机
  `last_session`（只存地址与显示名，验证码不落盘），下次从桌面冷启动时自动拨这一路，
  首页卡片照常显示「重连中 / 已连接」，连上之前卡片下多一行「正在恢复上次的会话，
  连上后点「返回会话」继续」。规则：只恢复一路（不是整个列表）；只恢复连接时不需要
  验证码的主机（没有码可存，也重连不了）；只在收到 `welcome` 后才记录，打不通或填错的
  地址不会每次启动都被拨；手动「断开 / 全部断开」立即清掉记录。顺带修正：主机完全
  不应答时首次连接只快速探三次（0.5 s、1 s 退避），然后卡片给出「连接不上该主机…」
  并可重试，不再误报“无法获取连接凭据”。实测（molink2 + 本机 core 40701）：连接后
  force-stop 再冷启动，首页自动出现该会话并在约 1 秒内显示「已连接 · 1920×1080」，
  宿主 viewer 统计继续；把保存项改成未监听的 40798 后冷启动，卡片显示「正在获取连接
  凭据…」和恢复提示，约 20 秒后停在「连接不上该主机」，对端收到三次 `/api/device`
  探测；改名 `Desk-A` 后记录里的名字同步，冷启动卡片标题为 `Desk-A`；点「断开」后
  `last_session` 变空，再次冷启动首页没有会话卡片、只有最近连接。`logcat -b crash`
  0 行。截图 `docs/screenshots/android-0.12.60-restore-hint.png`、
  `android-0.12.60-restored-connected.png`。
- 已完成（自动恢复开关，0.12.61 / 12061）：首页底部新增「启动时自动恢复上次会话」开关，
  默认开，写在本机 `last_session` 偏好（`auto_restore`），与恢复记录分开存放：关闭时只停止
  下次冷启动自动拨号，`last_session` 与最近连接都不删，再打开后同一台主机照常恢复。关掉后
  冷启动首页不再出现「进行中的会话」卡片；关闭状态下卡片说明变为「已关闭：下次启动停在
  首页，可手动连接。」实测（molink2）：默认开时连接 40701 → force-stop → 冷启动，卡片
  「已连接 · 1920×1080」；点开关后 `auto_restore=false`、force-stop 再启动首页无会话卡片、
  开关为关；再点开（`auto_restore=true`）冷启动卡片恢复。`logcat -b crash` 0 行。截图
  `docs/screenshots/android-0.12.61-restore-off.png`、`android-0.12.61-restore-switch.png`。
- 已完成（退出后守护，0.12.62 / 12062）：会话注册表从 Compose 上移到 `MoLinkApplication`，
  页面只是它的一份视图；只要还有会话，`SessionKeepAliveService`（前台服务，`specialUse`）
  就把进程留在前台，通知显示「moLink 会话保持连接 / N 个会话正在进行」，展开后可
  「全部断开」。Home、锁屏、从最近任务划掉卡片都不再断连，重新打开应用是同一批 socket
  （卡片直接「已连接」，不出现「正在恢复上次的会话」）；「全部断开」同时清掉
  `last_session`，下次冷启动不会又拨回来；首页卡片的「断开」照常停服务。Android 13+
  在第一个会话出现时才请求通知权限（模拟器 molink2 实测弹出系统「Allow moLink to send you
  notifications?」对话框）；未授权时前台服务照常运行、只是通知不显示，授权后立刻补发通知，
  第二个会话加入时通知文案从「1 个」更新为「2 个」。实测（模拟器
  molink + 本机 core 40701）：连接后 `dumpsys activity services` 为 `isForeground=true`；
  Home 后划掉卡片，任务列表归零、进程与 `sessions=1` 都保留、宿主 `host: hello` 计数不变；
  重新打开卡片直接「已连接 · 640×360」；通知「全部断开」后宿主 `sessions=0`、服务与通知
  消失、`shared_prefs/last_session.xml` 为 `<map />`，冷启动停在首页。`logcat -b crash` 0 行。
  截图 `docs/screenshots/android-0.12.62-keepalive-notification.png`、
  `android-0.12.62-keepalive-expanded.png`、`android-0.12.62-adopted-session.png`、
  `android-0.12.62-notification-permission.png`、`android-0.12.62-keepalive-two-sessions.png`、
  `android-0.12.62-adopted-two-sessions.png`。
- 已完成（设置页，0.12.63 / 12063）：首页标题右侧齿轮进入设置页，三张卡片。「显示方式」
  适应屏幕 / 铺满屏幕都保持宽高比，铺满模式按比例裁掉多余边缘；画面绘制、视频表面与指针
  反算共用 `render/PictureGeometry.rect`（`PictureGeometryTest` 4 例：等比黑边对称、
  竖屏铺满为 4160×2340 居中裁剪、横屏纵向裁剪、空尺寸返回 null）。「视频解码」关闭后
  `hello` 不再声明 h264/vp9/vp8（`video_push` 保持 true，推送同时驱动 tile 帧），
  只走静态画面。「仅 Wi-Fi 传文件」在 FileTransfer 入队前检查网络，移动网络直接拒绝。
  实测（molink2）：640×360 竖屏铺满时 `ffmpeg cropdetect` 为 `crop=1080:2340:0:0`
  （满屏），切回适应屏幕后内容带 1080×608、上下黑边 866/866；解码开关写进下一份 hello
  （logcat `hello stream=true` 08:50:53 / `hello stream=false` 08:54:42）；模拟器默认网络
  即 3G 移动网络，开启仅 Wi-Fi 后点文件面板里的 `.android/analytics.settings` 下载，
  面板显示「已开启「仅 Wi-Fi 传文件」，当前是移动网络：连上 Wi-Fi 后再传。」且不产生任务行；
  `shared_prefs/app_settings.xml` 三项重启保留。未验证：本机 core 用 x11-shm 采集时宿主
  始终选 tile（日志 `stream=0`），「关闭解码后宿主不再编码视频流」需真实捕获宿主才看得出；
  真机未走查。截图 `docs/screenshots/android-0.12.63-settings.png`、
  `android-0.12.63-fill.png`、`android-0.12.63-fit.png`、`android-0.12.63-stream-off-tiles.png`、
  `android-0.12.63-wifi-only-refuse.png`、`android-0.12.63-home.png`。
- 已完成（触控板模式，0.12.64 / 12064）：设置页新增「触控方式」，直接指针（默认）/ 触控板。
  触控板模式下按下不发给宿主，手指位移按画面尺寸换算成相对移动（划满画面即走满整屏），
  指针位置在 0..1 处夹取，界面用青色圆环画出当前指针（绘制时读状态，滑动只重绘不重组）；
  轻点＝在指针处单击，长按 520 ms＝在指针处右键，双指滚动/捏合逻辑不变；直接指针模式
  语义未变（按下即在该点按下左键、移动为绝对坐标、抬起释放）。换算抽到
  `render/TrackpadPointer.step`，`TrackpadPointerTest` 4 例（横/纵向比例、边界夹取、空尺寸保持）。
  实测（molink2 + 记录型假宿主 40799）：触控板下滑动 300→700／1000→1400，宿主收到 21 条
  `k:"move"`，x 0.512→0.860、y 0.523→1.0（触底夹取），期间没有任何 `k:"button"`；随后点一下
  发的是 `move 0.86032,1` + `button 1 down/up`（落在指针处，不是手指处）；长按发
  `button 3 down/up`（129 处右键）。切回直接指针后同一手势变成 `move 0.27778,0.22016` +
  `button 1 down`，后续为绝对坐标的 move、末尾 `button 1 up`。真机触控板手感未验证。
  截图 `docs/screenshots/android-0.12.64-trackpad-setting.png`、
  `android-0.12.64-trackpad-cursor.png`。
- 已完成（会话屏幕常亮，0.12.65 / 12065）：设置页新增「屏幕常亮」，默认开。会话页在
  composition 期间给窗口加 `FLAG_KEEP_SCREEN_ON`，离开会话页（返回首页、进设置）即清除，
  首页与设置仍按系统熄屏时间；偏好存 `app_settings.keep_awake_in_session`，关掉后会话页
  也按系统时间熄屏。实测（molink2，`screen_off_timeout=5000`、`stay_on_while_plugged_in=0`）：
  首页静置 12 s `mWakefulness=Asleep`；进会话页静置 12 s 仍 `Awake`、`mScreenState=ON`；
  设置关闭后 `app_settings.xml` 写入 `keep_awake_in_session=false`，同一会话页静置 12 s
  熄屏；再打开写回 `true`。`logcat -b crash` 0 行。未验证：真机熄屏与锁屏策略。
  截图 `docs/screenshots/android-0.12.65-keep-awake-setting.png`、
  `android-0.12.65-session-awake.png`、`android-0.12.65-session-slept.png`。
- 已完成（会话内输入验证码，0.12.66 / 12066）：验证码不再只能在首页填。会话失败态与底部横幅
  都给出「输入验证码」，弹框输入后 `MolinkConnection.submitCode` 记住该码并从头重连（hello 的
  `token`），成功后同一页出画面；六位临时码与字母数字长期码都走同一个输入框（普通键盘）。
  码只保留在内存（`SessionRuntime.code`，随实例状态过旋转），带码的会话不写 `last_session`，
  冷启动不会反复自动拨一个需要码的主机。失败判定同时细化：`/api/device` 返回 403/423、或宿主
  直接关闭非本机 HTTP 请求（`unexpected end of stream`）都提示“输入验证码”，只有真正连不上才
  说主机离线；新增 `device probe failed: <异常类型>: <消息>` 诊断行。实测（模拟器 molink2 +
  本机合成宿主 0.12.56，`--no-capture`、`allow_remote_access=1`，地址 `192.168.2.112:40771`）：
  无码连接停在“这台主机不接受本机自动获取连接凭据…”；输入长期码后 `code submitted (32 chars)`
  → `surface 640x360 ready` → `deflate-bgra 640x360` 彩条画面，工具条 `640×360 · deflate-bgra ·
  25 fps · 4125 KB/s`；`last_session.xml` 未记录该主机，`logcat -b crash` 0 行。未验证：
  `host_locked` 分支需要会自锁的真实宿主。截图 `docs/screenshots/android-0.12.66-*.png`。
- 已完成（会话页输入两步验证动态码，0.12.70 / 12070）：主机开启 TOTP 两步验证时，`hello` 会被
  回以 `totp_required`，此前客户端把它当“当前版本暂不支持”直接停在失败页。现在 `totp_required`
  与 `invalid_totp` 一起归入可补凭据的失败态：会话失败页和底部横幅都给「输入动态码」，弹框只收
  6 位数字（`TotpCode.normalize` 去掉空格/连字符，满 6 位「连接」才可用），提交后
  `MolinkConnection.submitTotp` 记住这六位并带 `hello.totp` 从头重连；码只存在内存，收到
  `welcome` 即清空，主机回 `invalid_totp` 也清空，避免拿过期数字去撞主机的失败预算。没有动态码
  的老流程（`host_locked` / `invalid_token`）仍走「输入验证码」。实测（molink2 + 本机合成宿主
  0.12.56，端口 40791，`--no-capture`、`allow_remote_access=1`，本机 `/api/2fa` 开启 TOTP，
  单次验证码 + 验证器）：从 `192.168.2.112:40791` 连接先停在「这台主机不接受本机自动获取连接
  凭据…」，填验证码后变为「主机开启了两步验证，请输入验证器上的 6 位动态码。」；输错六位回
  「动态码不正确或已过期，请输入验证器上当前的 6 位数字。」；输入当前动态码后
  `totp submitted (6 digits)` → `hello … totp=true` → 彩条画面，工具条 `640×360 · 24fps` /
  `3.9MB/s · 延迟1ms`，`logcat -b crash` 0 行。`testDebugUnitTest` 11 套件 54 例 0 失败（新增
  `TotpCodeTest` 5）。注意：手机连 `10.0.2.2` 时用的是 `/api/device` 的本机会话令牌，宿主按
  “会话令牌免第二因子”放行，只有验证码这条链才要动态码——测两步验证必须走宿主的局域网地址。
  未验证：真机上的验证器 App、宿主空闲自锁（`host_locked`）叠加两步验证的组合。
  截图 `docs/screenshots/android-0.12.70-totp-prompt.png`、`-totp-dialog.png`、`-totp-invalid.png`、
  `-totp-connected.png`。
- 已发布 `android-0.12.70`（2026-12-04，`android-native` 工作流 3m25s 成功，run 47293890492）：
  两个资产各 10 678 096 字节（sha256 `c7d4f34e…`）。经 ghfast 镜像取 arm64 资产，大小与
  release digest 一致、sha256 同为 `c7d4f34e…`，`unzip -tq` 无错，versionCode 12070 /
  versionName 0.12.70，证书 SHA-256 `c73b2252…`（同一把钥）。模拟器 molink2 覆盖安装 Success，
  `firstInstallTime` 保留（2026-12-03 17:13:57）、`lastUpdateTime` 16:06:49；发布包上复测：
  连 `192.168.2.112:40791` → 输验证码 → 「主机开启了两步验证…」→ 输错回「动态码不正确或已过期…」
  → 输入动态码后 `totp submitted (6 digits)` → `hello … totp=true` → 工具条 `640×360 · 25fps` /
  `4.0MB/s · 延迟1ms`，`logcat -b crash` 0 行。截图
  `docs/screenshots/android-0.12.70-release-home.png`、`android-0.12.70-totp-*.png`。
- 已完成（通知权限引导，0.12.68 / 12068）：Android 13+ 的常驻通知需要运行时权限。之前第一个
  会话出现时请求，被拒后每新增一路会话又会请求一次（系统静默拒绝），首页也不解释为什么通知栏
  看不到会话；现在每个进程只请求一次，被拒或用户在系统设置里关掉通知时，首页会话列表下方出现
  「通知权限未开启」卡片（说明后台可能被回收、开启后可从通知看到会话并一键全部断开），
  「去开启」直接打开本应用的通知设置页；从系统页返回重新读取开关，若已开启则让前台服务重发
  通知（否则前台服务带着一条被系统隐藏的通知，通知栏一直是空的）。实测（molink2 + 本机 core
  40701）：拒绝 → 首页红框卡片与「去开启」；点开是 moLink 应用通知页（开关关闭，提示
  “You haven't allowed notifications from this app”）；打开开关返回 → 卡片消失，
  `dumpsys notification` 出现 `channel=molink_sessions importance=2 category=service actions=1`，
  通知栏「moLink 会话保持连接 / 1 个会话正在进行，点击返回」；同一进程再连第二路（40731，
  未监听）不再弹权限框；`logcat -b crash` 0 行。截图
  `docs/screenshots/android-0.12.68-notify-denied-home.png`、`-notify-settings.png`、
  `-notify-granted-home.png`、`-notify-granted-shade.png`、`-notify-two-sessions.png`。
- 已完成（地址校验）：`MolinkAddress.parse` 由连接层和首页共用。之前输入两段地址连在
  一起（如 `10.0.2.2:407010.0.2.2:40701`）会被当成主机名，拼出非法 URL，在连接协程里
  抛 `IllegalArgumentException` 直接崩掉进程；现在首页先拒绝并显示「地址格式不正确…」，
  连接层再兜一层 `runCatching`，JVM 单测 `MolinkAddressTest` 覆盖重复地址、空格、越界
  端口与 IPv6 形式。
- 已完成（打包与回归，阶段 5）：release 与 debug 用同一把 `keystore/molink-release.jks`
  签名（证书 SHA-256 `c73b2252…`），所以 `adb install -r` 能直接覆盖升级：实测
  debug 1.0.21 → release 1.0.22 覆盖成功，`firstInstallTime` 未变、签名 ID 一致、
  最近主机列表保留。release 打开 `lintVital` 作为发布门禁。`splits.abi` 只给
  `arm64-v8a` 出包并保留 universal APK；当前 APK 里没有 `.so`，两者尺寸相同
  （10 612 568 字节），拆分要等原生库落地才有收益——现在配置是为了先定好产物结构，
  模拟器装 universal。`versionCode` 由版本名派生、只能增（当前 0.12.56 → 12056）。
  回归（模拟器、release 包、假主机 VP9 1280×720）：旋转横竖屏与 Home 返回都不重建
  解码器（`decoder started` 全程 1 次、`decoded` 持续累加），杀掉假主机后按 8 秒
  退避重连、恢复后沿用同一解码器继续出帧；画质/文件/剪贴板/组合键/键盘面板逐个打开
  无崩溃，logcat `FATAL EXCEPTION`/`ANR` 为 0。模拟器没有电池统计
  （`Time on battery: 0ms`），**耗电回归只能在真机上做**；当前只测到解码时整机
  CPU 约 27%（软件解码，含模拟器开销）。
- 已完成（显示适配）：状态栏/导航栏强制浅色图标（此前跟随系统浅色模式，深色画布上
  时间与电量是黑图标，几乎看不见）；横屏时挖孔在侧边，工具条与三个全屏面板
  （画质/剪贴板/文件）以及首页都补了 `displayCutoutPadding()`；最近连接卡片不再把
  地址重复两行，第二行改成「上次连接 · 今天 13:27」。模拟器用
  `cmd overlay enable com.android.internal.display.cutout.emulation.tall` 验证：
  竖屏画面上下黑边 866/866 px，横屏左右 211/211 px，横屏工具条主机名从 x=22
  移到 x=154（挖孔 132 px 宽），竖屏首页标题从 x=66 移到 x=198。
- 已完成（应用图标与启动画面，0.12.78 / 12078）：安装包此前用的是系统默认图标
  （`@android:drawable/sym_def_app_icon`），桌面与应用抽屉里是一个通用机器人，和产品无关。
  现在换成自适应图标：深色画布渐变底 + 强调色显示器（屏幕/支架/底座）与挖空的光标箭头，
  另有 Android 13 主题图标（单色剪影）与圆形版；颜色取桌面 Web 的 `#151D2B` / `#5EEAD4`。
  Android 12+ 的启动画面交给主题：`windowSplashScreenBackground` 用画布色、图标用同一枚
  自适应图标，`windowBackground` 也从纯黑改成画布色，冷启动不再白底/黑底闪一下。
  实测（模拟器 molink2）：`aapt2 dump badging` 的 `application-icon-*` 全部指向
  `res/mipmap-anydpi-v33/ic_launcher.xml`；应用抽屉里是深色圆底 + 青色显示器 + 光标，
  标签 `moLink`（截图 `…-icon-drawer.png`、`…-icon-zoom.png`）；冷启动连拍第 2–3 帧
  为启动画面（画布色 + 居中图标），第 4 帧进入首页，`logcat -b crash` 0 行
  （截图 `…-splash.png`、`…-home.png`）。踩坑：`windowSplashScreenAnimatedIcon` 指普通
  VectorDrawable 时系统取不到图标（logcat `SplashScreenView: Icon: view: null drawable: null`，
  启动页只剩纯色底），必须指 `@mipmap/ic_launcher`，因此启动页复用自适应图标。
- 已知限制：同一主机的其它 viewer 正在放视频流时，本次 capture 只产出一路
  视频流，只支持 tile 的客户端会收到空帧；本版本已解视频流，这条限制只剩
  给「只声明 tile」的旧客户端。
- 验证方法：把主机 keyframe 落盘后 `ffmpeg` 解码可判断「主机画面本来就是黑的」
  还是「客户端没显示」；也可用预编码 VP9 片段搭假主机（MOLK 帧 + welcome），
  在不动真实桌面内容的情况下验证 网络→解析→MediaCodec→TextureView 整条链路。
  模拟器上的双指手势走 `sendevent /dev/input/event2`（`adb root`），按下时除
  `ABS_MT_SLOT/TRACKING_ID/POSITION_X/Y` 外必须带 `ABS_MT_PRESSURE`，否则
  InputReader 当成悬停、App 收不到触摸。
- 已完成（设备 ID 连接，0.12.72 / 12072）：首页输入框同时接受地址与 9 位设备 ID
  （`XXX-XXX-XXX`，无横线、小写、带空格也认）。ID 不再是「主机名」：先请求目录的公开
  寻址接口 `GET <server>/v1/devices/public?id=<ID>`，拿到当天地址再按正常直连流程鉴权；
  每次重连重新解析，所以家里换 IP 也能连上；同一 ID 的解析结果缓存 45 s，重连风暴不会
  撞目录的 20 次/分钟限流。判定只看发行字母表（ID 不含 I/L/O/0/1），`localhost` 这类
  小写主机名仍走 DNS。内置目录是 `https://molink.ssvr.top:28430`（核心的
  `MOLINK_DEFAULT_SERVER_URL`），它的证书由 Cloudflare Origin CA 签发，因此
  `res/xml/network_security_config.xml` 只对这一个主机额外信任随包的
  `res/raw/directory_ca.pem`，其它主机维持系统信任库；设置页「设备 ID 服务器」可改
  自建目录（`http://` 或 `https://`，留空即内置）。错误按目录的回答分开：404=设备不在线/
  不存在、429=查询过频、503=目录不可用、证书不受信、网络不通，都给出下一步做什么；
  不在线这类确定回答不消耗重连次数，网络类错误走正常退避并在网络恢复时立即重试。
  顺带修正裸地址默认端口为 28418（核心默认端口；此前是开发机的 40701）。
  实测：本机 molink-server 0.3.6（`http://192.168.2.112:28530`）+ 合成 core 0.12.56
  （`--no-capture`，注册 ID `HAE-SUP-XRM`），手机输入 ID + 长期验证码 →
  logcat `directory HAE-SUP-XRM -> 192.168.2.112:28418`、`hello stream=true`、
  `surface 640x360 ready`、帧到达，工具条 `HAE-SUP-XRM / 640×360 · 24fps / 3.9MB/s · 延迟9ms`，
  首页卡片「已连接 · 640×360」
  （截图 `docs/screenshots/android-0.12.72-id-session.png`、`…-id-home.png`）；
  设置里改目录、留空即内置的行为在 `app_settings.xml` 与界面都核对过
  （`…-id-server-setting.png`）。改回内置目录后输入不存在的 `ZZZ-ZZZ-ZZZ` →
  「找不到这个设备 ID，或设备当前不在线…」（404，说明内置 HTTPS 的信任链生效，
  不是证书错误，也没有继续空转重连，`…-id-not-found.png`）。裸地址
  `192.168.2.112`（不带端口）+ 验证码连到 28418 的同一合成宿主并出画面，
  `logcat` 有 `hello`/`surface`/`frame`，证明默认端口修正。
  `testDebugUnitTest` 14 套件 70 例 0 失败（新增 `DeviceIdTest` 6、
  `DirectoryReplyTest` 5），`logcat -b crash` 0 行。未验证：实体手机；带码的 ID 会话不写
  `last_session`，冷启动自动恢复 ID 会话未做端到端验证（自建 https 目录的自签名证书已在
  0.12.76 补上开关并实测，见下）。
- 已完成（多显示器切换，0.12.73 / 12073）：`welcome` 的 `displays` / `display_index`
  与 `display` 消息（自己切换、其他会话切换、显示器热插拔）都进入会话状态。工具条的
  画质面板改称「画面」；主机列出两块及以上屏幕时多出「显示器」一栏，每行是主机给的
  名字（没有名字回退「显示器 N」）+ 分辨率，主屏带「主屏」标注，当前采集的那台打勾；
  点击即发 `{"type":"display","index":N}`，确认前该行显示「正在切换…」。只有一台
  显示器的主机不会出现这一栏。切换是主机级的，面板写明「切换对这台主机上的所有会话
  生效」；确认后会话的屏幕尺寸跟着新显示器更新（工具条、首页卡片、「已连接 · W×H」
  一致），指针仍按 0..1 归一化发送，输入坐标由主机按所选显示器重算。
  实测（molink2 + `tools/fake_display_host.py` 假宿主 40795，`/api/device` 发本机会话
  令牌，两块屏 640×360 / 800×600 各一种底色）：连接后工具条 `640×360`、画面深蓝+青色
  竖条；「画面」面板列出「主屏 · 640×360（主屏）」「副屏 · 800×600」并勾选主屏
  （`…-displays-panel.png`）；点副屏 → logcat `display select 副屏 · 800×600 sent=true`、
  宿主日志 `display: switch 0 -> 1`、客户端 `display now 副屏 · 800×600 of 2`，勾选移到
  副屏（`…-display-second.png`），关面板后工具条 `800×600 · 9fps`、画面转紫、首页卡片
  「已连接 · 800×600」（`…-second-screen.png`、`…-main-screen.png`）；假宿主重启后客户端
  按 1/2/4 s 退避自动重连并回到主屏。对照单显示器宿主（本机 core 40701，1920×1080
  vp9）：同一面板只有「当前网络」与画质档位，**没有**显示器栏。
  `testDebugUnitTest` 15 套件 77 例 0 失败（新增 `DisplaysTest` 7），`logcat -b crash`
  0 行。未验证：真实多显示器宿主（本机 x11-shm 单屏，Windows 虚拟机只有一块虚拟 VGA），
  主机侧 `capture_switch::select_display` 与切换后的关键帧未做端到端；热插拔只按协议
  构造消息，未接真实显示器插拔。

- 修复（冷启动首帧打断 socket，0.12.74 / 12074）：瓦片渲染器把「已画帧数」放在 Compose
  状态里，socket 线程画完第一帧时读写该状态会抛 `IllegalStateException: Reading a state
  that was created after the snapshot was taken…`，OkHttp 把监听器异常当成 socket 失败——
  于是每次冷启动自动恢复都先断一次、500 ms 后再重连。现在帧计数改成 `StateFlow`（任何线程
  可写），会话页在 UI 线程把它收进本地 Compose 状态，画布仍在 draw 作用域读该值，所以还是
  只重绘不重组。实测（molink2 + 假宿主 40795，自动恢复）：force-stop → 冷启动只有一次
  `hello` 与首帧 `frame seq … applied=true`，没有 `socket failed`、没有 `reconnect`；会话页
  画面随帧更新（相隔 1.2 s 的两张截图 sha256 不同）；流模式对照（本机 core 40701，vp9）
  连接后 `decoded=60/120/180 dropped=0 empty=0`，`logcat -b crash` 0 行。
  该路径此前每次冷启动都多一次重连，属长期存在的问题，本轮才发现并修掉。

- 已完成（自建 https 目录信任自签证书，0.12.76 / 12076）：设置页「设备 ID 服务器」多一行
  「信任自签证书」。开关只在目录是自定义 `https://` 时可用；`http://` 显示“不需要证书信任”，
  内置目录显示“内置目录始终校验证书”，都在界面上灰掉。放宽范围由纯函数
  `net/DirectoryTls.relaxedAllowed` 守住：内置 `molink.ssvr.top` 无论开关如何都走系统信任库
  与随包 Origin CA；只有用户显式打开的自建 https 目录才改用接受任意自签链、跳过主机名校验的
  OkHttp 客户端。每次查询打印 `directory lookup <url> insecure=true/false`，可核对实际用的是
  哪个客户端；TLS 失败文案改为指向这个开关，不再建议换证书或退回 http。
  实测（molink2 + 本机自签 HTTPS 目录 `https://10.0.2.2:28443`，证书 CN/SAN=10.0.2.2，
  返回 `10.0.2.2:40731` 的 24 fps 合成宿主）：开关关 → 会话页「ID 服务器的证书不受信任。
  若自建目录使用自签证书，请在设置里打开「信任自签证书」。」，logcat `insecure=false` +
  `CertPathValidatorException: Trust anchor for certification path not found`；打开后重试 →
  `insecure=true`、`directory HAE-SUP-XRM -> 10.0.2.2:40731`、`hello stream=true push=true`，
  卡片「已连接 · 640×360」，会话页彩条画面、工具条 `640×360 · 24fps / 3.9MB/s · 延迟1ms`。
  把目录改回内置、开关仍开再查不存在的 `ZZZ-ZZZ-ZZZ` → `insecure=false` 且返回真实 404 文案，
  证明内置目录没有被放宽。`testDebugUnitTest` 17 套件 87 例 0 失败（新增 `DirectoryTlsTest` 5），
  `logcat -b crash` 0 行。发布包 0.12.76 覆盖安装后复测同一流程通过。
  未验证：实体手机；自签证书按“接受该主机的任意证书”实现（不做指纹固定），主机名不匹配的
  自签场景也一并放行，这是开关的明确定义而不是遗漏。截图
  `docs/screenshots/android-0.12.76-trust-off.png`、`…-trust-setting.png`、
  `…-trust-connected.png`、`…-trust-builtin.png`、`…-release-session.png`。

- 已完成（扫码连接，0.12.81 / 12081）：电脑端首页的设备卡右上多一枚二维码按钮，弹窗里是
  白底黑模块的大二维码，下方列出设备 ID 与局域网地址。码里是
  `molink://connect?id=<9 位 ID>&host=<局域网 IP>&port=<监听端口>&name=<计算机名>`，
  **不含验证码**（二维码是能被拍下来的图片，验证码是主机唯一刻意公开的秘密，两者分开）。
  手机端在首页「远程 ID / 地址」输入框右侧加扫码图标，打开全屏扫码页：CameraX 预览 +
  四角取景框，ZXing core 在后台线程逐帧解码（RGBA→亮度源，250 ms 一次，不占用 UI）；
  权限被拒时页内改成说明卡，仍可「从相册选择」一张二维码截图（系统照片选择器，无需任何
  权限）。识别成功后先出确认卡（名称 / 设备 ID / 局域网地址 / 实际使用的连接地址），点
  「连接」才建会话——私有地址优先走局域网直连，公网地址或只有 ID 时走设备 ID 服务器；
  非 moLink 的二维码（网址、Wi-Fi 标签）一律拒绝并说明。
  实测：桌面端（临时 core 40901，`--no-capture`，设备 ID RS8-L2A-NZQ，局域网
  `192.168.2.112:40901`）弹窗截图用独立 ZXing 工具解码得
  `molink://connect?id=RS8L2ANZQ&host=192.168.2.112&port=40901&name=zwy-unbuntu26`；
  把同一张截图推入模拟器相册后：扫码页相机预览可见（虚拟场景彩块）、四角框与提示文案；
  从相册选中该图 → logcat `image decoded=molink://… parsed=true`，确认卡显示
  `zwy-unbuntu26 / 192.168.2.112:40901 / 同一网络内直连`；点「连接」→ 会话页先按既有逻辑
  要验证码（主机不接受本机自动凭据），输入长期码后 `code submitted (32 chars)`、
  首帧 `640x360 tiles=15 deflate-bgra applied=true`，宿主 `/healthz` `sessions=1`；
  返回首页卡片 `zwy-unbuntu26 · 已连接 · 640×360`。相机权限拒绝后复测：页内说明卡 +
  「允许相机」，从相册选择同样识别并连上（`logcat -b crash` 0 行）。
  `testDebugUnitTest` 19 套件 97 例 0 失败（新增 `ScanPayloadTest` 8；前端 `scan-code` 6 例）。
  未验证：实体手机用相机实时扫屏（模拟器虚拟场景里放不进二维码，实时解码路径只证明了
  相机预览与逐帧分析在跑）；带验证码的二维码（设计上不写入）。发布包 0.12.81 覆盖安装后
  复测同一流程通过（相册识别 → 确认卡 → 连接 → 640×360 出画），截图
  `docs/screenshots/android-0.12.81-release-scan-*.png`。

## 发布与分发

- 版本：`versionName` 与桌面同一条线（0.12.x），`versionCode` 是版本名去掉点
  （0.12.54 → 12054），写在 `app/build.gradle.kts`，只能增；测试包每打包一次第三位加一，
  正式发布加第二位。
- 签名：`keystore/molink-release.jks`（别名 `molink`）随仓库提交，debug 与 release 用同一把钥，
  证书 SHA-256 `c73b225254ed2bac1bd31e7124c6ddfcf950205aa77ff5f8643450206dfd96e9`。
  换钥或改包名等于放弃覆盖升级。
- 产物：`app/build/outputs/apk/release/app-arm64-v8a-release.apk`（发手机）与
  `app-universal-release.apk`（模拟器、x86 设备、本地调试）。当前 APK 里没有 `.so`，
  两个文件字节相同（sha256 `9080f051286cff08…a6d3`，10 614 664 字节）；原生库落地后才会分叉。
  GitHub 发布只发 arm64-v8a。
- 本地出包与校验：

  ```bash
  cd mobile/android-native
  JAVA_HOME=~/.local/jdk ./gradlew --no-daemon assembleRelease
  ~/.local/android-sdk/build-tools/34.0.0/apksigner verify --print-certs \
    app/build/outputs/apk/release/app-arm64-v8a-release.apk
  sha256sum app/build/outputs/apk/release/*.apk
  adb install -r app/build/outputs/apk/release/app-universal-release.apk
  ```

- 覆盖升级实测（2026-12-03，模拟器）：先装 0.1.0 / versionCode 22，`adb install -r` 直接升到
  0.12.54 / 12054，输出 `Success`，无需卸载，数据与最近主机保留，启动正常
  （截图 `docs/screenshots/android-0.12.54-upgrade.png`，`dumpsys package` 显示
  `versionName=0.12.54`）。
- 发布：打 `android-0.12.54` 标签，`.github/workflows/android-native.yml` 由
  `android-0.12.*` 触发，产物命名 `moLink-android-0.12.54-arm64-v8a.apk`（另有 universal）。
  **不要用 `v0.12.x`**：桌面打包工作流监听这个前缀，会给同一提交再打一个桌面发布。
- 已发布 `android-0.12.54`（2026-12-03，工作流 3m43s 成功）：资产
  `moLink-android-0.12.54-arm64-v8a.apk` 与 `…-universal.apk`，各 10 614 664 字节。
  CI 包 sha256 `0f6ba9bbb83b4f98…9cc46`，与本地增量包 `9080f051…` 字节不同（重打包的签名块/
  时间戳不同），但版本号、证书 SHA-256 `c73b2252…` 一致；下载后 `adb install -r` 输出
  `Success`，`firstInstallTime` 仍为 2026-12-03 04:10:32，启动到首页无崩溃
  （`docs/screenshots/android-0.12.54-release-asset.png`）。
- 发布标题由标签前缀生成：0.12.54 的标题原为 `moLink android-0.12.54`，已手工改为
  `moLink Android 0.12.54`；工作流已改为剥掉 `android-` 前缀，下一次发布生效（未单独验证）。
- 已发布 `android-0.12.64`（2026-12-04，工作流 3m28s 成功，标签指向 `4c913d2`）：资产
  `moLink-android-0.12.64-arm64-v8a.apk` 与 `…-universal.apk`，各 10 659 520 字节，标题
  `moLink Android 0.12.64`（剥前缀已生效）。镜像下载 arm64 包 sha256
  `9376c30696c6061e7e6a95b6f6afaef6e04a73acc065ebcfa2ba26058f0b7bcf`，`unzip -tq` 无错，
  versionCode 12064、versionName 0.12.64、证书 SHA-256 `c73b2252…`；模拟器 `adb install -r`
  输出 `Success`，`firstInstallTime` 保留、`lastUpdateTime` 更新，冷启动恢复会话并正常出画
  （截图 `docs/screenshots/android-0.12.64-release-home.png`、`…-release-session.png`）。
- 已发布 `android-0.12.66`（2026-12-04，工作流 2m38s 成功，run 47266303924，标签指向 `a1b1e54`）：资产
  `moLink-android-0.12.66-arm64-v8a.apk` 与 `…-universal.apk`，各 10 667 260 字节，标题
  `moLink Android 0.12.66`；镜像下载 sha256 `ae47b78bd220b55b747e602d92c5f120a987cb9cc583c14df99be75d536a3b42`
  （与 release asset digest 一致），`unzip -tq` 无错，versionCode 12066、versionName 0.12.66、
  证书 SHA-256 `c73b2252…`；模拟器覆盖安装 Success、`firstInstallTime` 保留，冷启动恢复会话，
  发布包上复测「会话内输入验证码」流程出画面（截图 `android-0.12.66-release-*.png`）。
- 已发布 `android-0.12.68`（2026-12-04，工作流 2m41s 成功，run 47278936980，标签指向 `f6f976e`）：
  资产 `moLink-android-0.12.68-arm64-v8a.apk` 与 `…-universal.apk`，各 10 671 976 字节
  （sha256 `250672d4…0c45cf`）；镜像下载 arm64 包逐字节一致，`unzip -tq` 无错，versionCode
  12068、versionName 0.12.68，证书 SHA-256 `c73b2252…`（同一把钥）。模拟器覆盖安装 Success，
  `firstInstallTime` 保留（2026-12-03 17:13:57）、`lastUpdateTime` 14:15:36；冷启动自动恢复
  会话「已连接 · 640×360」，首页无权限提示卡，`dumpsys notification` 有
  `channel=molink_sessions category=service actions=1` 记录，`logcat -b crash` 0 行。
- 已发布 `android-0.12.72`（2026-12-04，`android-native` 工作流 3m38s 成功，run 47326909603，
  标签指向 `4a2a39b`）：资产 `moLink-android-0.12.72-arm64-v8a.apk` 与 `…-universal.apk`，
  各 10 692 008 字节（sha256 `b86e5fff8b93133876612f566d86ee4f5144c5588f7a734236d4ecb51597f75a`，
  两个资产同一摘要）。经 ghfast 镜像取 arm64 包，大小与 release digest 一致、sha256 相同，
  `unzip -tq` 无错，versionCode 12072 / versionName 0.12.72，证书 SHA-256 `c73b2252…`
  （同一把钥）。模拟器覆盖安装 Success，`firstInstallTime` 保留（2026-12-03 17:13:57）、
  `lastUpdateTime` 19:42:49；发布包上复测 ID 连接：首页最近连接 `HAE-SUP-XRM` → 目录解析
  `192.168.2.112:28418`、输入长期码后出画面，工具条 `HAE-SUP-XRM / 640×360 · 25fps / 4.0MB/s · 延迟8ms`，`logcat -b crash` 0 行（截图
  `docs/screenshots/android-0.12.72-release-id-home.png`、`…-release-id-session.png`）。
- 已发布 `android-0.12.78`（2026-12-04，工作流 2m37s 成功，run 47407869255，标签指向 `bd2f8cf`）：
  资产 `moLink-android-0.12.78-arm64-v8a.apk` 与 `…-universal.apk`，各 10 707 596 字节
  （sha256 `fbd6814eef65742fd36cebf3e6cb168998aacb8b38966746ef35dd0f9f5a261b`，两资产同一摘要）。
  经 ghfast 镜像取 arm64 包，大小与 digest 一致、sha256 相同，`unzip -tq` 无错，versionCode
  12078 / versionName 0.12.78，证书 SHA-256 `c73b2252…`（同一把钥）。模拟器覆盖安装 Success，
  `firstInstallTime` 保留（2026-12-03 17:13:57）；发布包冷启动有启动画面（截图
  `docs/screenshots/android-0.12.78-release-splash.png`、`…-release-home.png`）。
- 已完成（通知渠道与每会话一行，0.12.82 / 12082）：常驻通知拆成两个渠道——`molink_sessions`
  （低优先级、静音、无角标）放正常会话与分组头，`molink_alerts`（默认优先级、有角标）只放
  需要用户处理的会话（未连接/需要验证码/需要动态验证码），健康会话不响、出问题的响一次。
  有第二路会话起，每条会话单独一行：标题是显示名（无名字用地址），正文是状态
  （`已连接 · 分辨率` / `正在连接…` / `重连中 · 第 N 次` / `需要验证码` / `未连接`），点一行
  进入该会话，行内「断开」只关这一路；分组头「N 个会话 · M 个需要处理」仍带「全部断开」。
  会话状态由 `SessionRegistry` 的协程订阅推送，首页不组合时（锁屏、后台）也会更新。
  状态文案在 `notify/SessionNotices.kt`（纯函数，6 个单测）。实测（molink2，本机 core
  40701/40731 + 未监听 40799）：三条通知分属两个渠道、分组头 `3 个会话 · 1 个需要处理`；
  点 40731 行进入 40731 会话页，断开 40799 后只剩两路且两台宿主 `sessions` 仍为 1。
  未验证：实体手机的通知样式与折叠手势（模拟器与真机 SystemUI 版本不同）。
- 已完成（会话页内切换，0.12.86 / 12086）：工具条的主机名在有第二路会话时可点，弹出
  「切换会话 · N 路」列表——每行是显示名/地址、状态（复用通知的状态文案）与当前标记，
  点另一行直接换页。会话对象（socket、解码器、上一帧快照）留在 `SessionRegistry` 里不动，
  只重挂表面并请求关键帧，不发 `hello`、不重新解析设备 ID。页面按地址 `key()` 重挂状态，
  缩放、面板开关、输入法缓冲不会串到另一路会话。工具条上只加一枚 10sp 的 ⇄ 提示，主机名的
  端口单独绘制（`store/SessionSwitch.splitHostLabel`）：两路主机常常只差末几位端口，省略号
  不能把端口吃掉，地址过长时只截断主机段。失败会话也列在面板里，点进去就是它的失败页
  （重新连接、输入验证码都在那）。实测（molink2 + 本机 core 40701/40731 + 未监听 40799）：
  两路时工具条 `10.0.2.2:40731` + ⇄（`docs/screenshots/android-0.12.86-switch-toolbar.png`），
  点标题出面板「切换会话 · 2 路 / 2 个会话都还开着，切换只换页面，不会重连。」，三路时
  40799 一行写 `未连接 · 连不上主机`（`…-switch-panel.png`）；点另一行 logcat
  `MolinkSession: switch to 10.0.2.2:40731`，工具条与画面切到彩条宿主，`hello` 计数不变
  （切换前后各一次），回首页仍是「进行中的会话 · 2」；点失败行进入「连接不上该主机…」
  失败页（`…-switch-failed.png`）。单会话时标题不可点、无 ⇄。
  `testDebugUnitTest` 20 套件 115 例 0 失败（新增 `SessionSwitchTest` 7 例）。
  未验证：实体手机（长地址在主屏字宽下的观感、⇄ 提示的可点手感）。
- 已完成（下载完成可直接打开，0.12.89 / 12089）：文件页的传输队列里，状态为已完成、且带本地
  URI 的下载行多一个「打开」，用 `ACTION_VIEW` 加读授权把文件交给手机的看图/文档应用；Android
  10+ 是 MediaStore 行 URI，8/9 是 `Download/` 目录的 FileProvider URI（`${applicationId}.files`）。
  上传行、未完成/失败/取消的行不显示；手机没有对应应用时提示「手机上没有能打开「name」的应用」，
  文件仍留在 `Download/moLink`。实测（molink2 + 本机 core 40701）：下载 `open-me.png` 点「打开」
  后 `topResumedActivity=com.google.android.apps.photos/.pager.HostPhotoPagerActivity`，手机与
  宿主 sha256 同为 `e4bbadee…bfed`；`no-viewer.bin` 点「打开」停在面板并给提示，logcat
  `MolinkFiles: open task=2 no handler`。`testDebugUnitTest` 24 套件 130 例 0 失败。
  未验证：Android 8/9 的 FileProvider 分支、真机查看器选择。
- 已完成（文件页排序与搜索，0.12.91 / 12091）：文件页在路径行下多一行「搜索当前文件夹」输入框
  与「名称 ↑/↓」排序片。过滤与排序都在手机上做（`transfer/BrowseList` 纯函数），敲字不发请求，
  千条目录也跟得上输入；目录始终排在文件前，两个方向都按名称忽略大小写比较（同名字再按原字符串
  稳定排序）。查询只作用于当前目录，进入下一层或回到上层时自动清空并收起键盘；无匹配时写
  「没有名称包含「query」的文件。」，有匹配时给「匹配 N / M 项」。排序写进 `app_settings`
  的 `browse_sort`，离开面板、杀进程后仍保持。
  实测（molink2 5556 + 本机 core 40701，宿主目录 `/home/zwy/molink-sort`：3 个目录 + 4 个文件）：
  升序 `alpha-dir, beta-dir, Zeta-dir, apple.txt, Banana.bin, cherry-2024.log, Zulu.dat`，
  降序 `Zeta-dir, beta-dir, alpha-dir, Zulu.dat, cherry-2024.log, Banana.bin, apple.txt`
  （目录仍在最前）；杀进程重装后打开文件页直接停在该目录、排序片仍是「名称 ↓」；搜索 `an` →
  「匹配 1 / 7 项」只留 `Banana.bin`，`zzz` → 上述无匹配提示，清空后 7 项回来。
  `testDebugUnitTest` 27 套件 139 例 0 失败（新增 `BrowseListTest` 5）。截图
  `docs/screenshots/android-0.12.91-sort-asc.png`、`…-sort-desc.png`、`…-search.png`、`…-search-none.png`。
  未验证：真机上的中文输入（`adb input text` 只能打 ASCII）、超大目录（千级）滚动观感。
- 已完成（会话详情页，0.12.92 / 12092）：工具条的七枚图标不再增加，入口是「画面」面板顶部的
  「连接详情」行（地址 · 状态）。详情页分五组：连接（主机名/地址/设备 ID/状态与本次连接时长/
  本机会话数）、画面（分辨率/解码/帧率/码率，多显示器时才列显示器）、链路（网络/画质档位与
  主机回执/延迟）、主机（版本/采集后端/瓦片编码/帧推送/视频编码）、本机（客户端版本/Android
  版本与 SDK/机型）；时长每秒自增，重连后从新连接算起。页面底部是等宽「诊断信息」文本（8 行，
  不含验证码也不含剪贴板内容）和「复制诊断信息」，复制后按钮变「已复制到手机剪贴板」，系统
  剪贴板预览同时出现（Android 自身行为，应用不再叠加提示条）。汇总与排版在 `ui/SessionInfo`
  （纯函数）；主机没改名时只显示「主机 <地址>」一行，不重复地址；主机回执的 codec 不写进这
  一页（回执早于编码器切换、可能仍写 tiles），解码一行只报实际在解的名字。
  实测（molink2 5556 + 本机 core 40701，vp9 1920×1080）：「画面」面板出现「连接详情 /
  10.0.2.2:40701 · 已连接」行（`docs/screenshots/android-0.12.92-info-row.png`）；详情页
  状态 `已连接 · 00:00:16`、解码 `vp9`、延迟 `2 ms`、主机 `moLink Core 0.12.70 · 采集
  wayland-portal · 瓦片 bgra · 推流 开`（`…-info-top.png`），下滚见诊断文本
  （`…-info-diagnostics.png`）；点复制 logcat `MolinkSession: info copied (244 chars)`，按钮
  显示「已复制到手机剪贴板」（`…-info-copied.png`）；剪贴板面板点「从手机粘贴」得到
  「已从手机剪贴板取到 244 字 · 341 字节。」，输入框内容与页面文本逐行一致
  （`…-info-clipboard.png`）。`testDebugUnitTest` 27 套件 149 例 0 失败（新增
  `SessionInfoTest` 10），`logcat -b crash` 0 行，`adb install -r` Success、`firstInstallTime`
  保留（2026-12-03 17:13:57）。未验证：真机字号放大/状态栏高度下的排布、系统剪贴板预览在
  不同 ROM 的位置；本机 core 的 wayland-portal 采集出黑画面，详情页「采集」一行如实写出，
  与页面本身无关。
- 已完成（首页连接表单上移，0.12.93 / 12093）：首页原本把「输入对方 ID 或地址连接」提示放在
  会话卡片上面，表单（地址、验证码、连接按钮）却排在所有卡片之后；只要有一路会话，提示与输入框
  之间就隔着整张卡片，横屏 1080 高时表单直接落到屏幕外，必须滑动才能连一个新主机。现在表单
  紧贴提示，会话与最近连接排在它后面；竖屏仍有卡片可见，横屏能直接看到两个输入框和连接按钮。
  实测（molink2 5556 + 本机 core 40701）：竖屏 `远程 ID / 地址` [66,488][1014,708]、
  `验证码` [66,752][1014,928]、`连接` [66,972][1014,1104]，会话卡片 [66,1324][1014,1654]、
  「最近连接」[66,1698]；横屏两个输入框 [202,418][2274,638] / [202,682][2274,858]、按钮
  [202,902][2274,1034] 全部在屏幕内，卡片 [202,701][2274,1014] 在其下方，滚动后可见
  「断开 / 返回会话」。`testDebugUnitTest` 27 套件 149 例 0 失败，`logcat -b crash` 0 行，
  `adb install -r` Success、`firstInstallTime` 保留（2026-12-03 17:13:57）。截图
  `docs/screenshots/android-0.12.93-home-portrait.png`、`…-home-landscape.png`、
  `…-home-landscape-scrolled.png`。未验证：真机字号放大与横屏时手势条高度不同的 ROM。
  横屏当时仍是单列，两者同屏的左右两栏在 0.12.94 补上（见下一条）。
- 已完成（首页横屏左右两栏，0.12.94 / 12094）：横屏是单列时表单在上、卡片在下，1080 高只能
  看到其中一半。现在宽度 ≥720 dp（横屏手机、平板竖屏）自动分成两栏：左栏是标题、地址、验证码
  和固定在底部的「连接」，右栏是进行中的会话与最近连接，两栏各自滚动；竖屏仍是单列，断点与
  权重在 `ui/HomeLayout`（纯函数，`HomeLayoutTest` 7 例）。标题与齿轮从滚动区里提出来常驻顶部。
  实测（新建 AVD `molink3` 5556 + 本机 core 40701，1080×2340 / 440 dpi）：竖屏布局与 0.12.93
  一致（标题 [66,230]、地址标签 [110,554]、连接 [545,1011]、卡片 [66,1181]、最近连接 [66,1698]）；
  横屏 2340×1080 分成两栏——左栏标签 [246,429] / [246,682]、连接 [671,877][749,932]，右栏
  「进行中的会话 · 1」[1207,297]、卡片 [1296,473]、「最近连接」[1207,814]；再连一个未监听地址
  后右栏出现「全部 · 2 / 仅活动 · 1」与「未连接」卡片，左栏按钮仍在 [671,877] 不动；在右栏向上
  滑动只滚右栏（失败卡片与原因出现），左栏表单与标题保持原位。`testDebugUnitTest` 28 套件
  156 例 0 失败，`logcat -b crash` 应用 0 行。截图
  `docs/screenshots/android-0.12.94-home-portrait.png`、
  `…-home-landscape-two-pane.png`、`…-home-landscape-two-sessions.png`。未验证：真机横屏手势条
  高度不同的 ROM、平板竖屏（800 dp 断点只有单测）、系统字号放大。
- 已完成（主机桌面声音，0.12.95 / 12095）：手机端此前完全没有声音——协议早就有
  `AUDIO`（0x13）包与 `audio` 的 start/stop，客户端只处理帧和文件。现在 `welcome` 带
  `audio: true` 与 `audio_format` 时，会话页 resumed 就发 `{"type":"audio","action":"start"}`，
  用 `started` 回的采样率/声道/位深建 `AudioTrack`（16 bit PCM、流模式、约 200 ms 缓冲），
  `0x13` 包按到达顺序进队列，由单独的写线程阻塞写设备，socket 线程不会被慢设备拖住；队列满
  丢最旧一块，`resume` 控制消息或包上的 resume 标志清空积压。画面面板顶部新增「声音」开关
  （播放中显示「正在播放主机的声音 · 48000 Hz · 立体声」），关掉立刻发 stop、停 track 并写
  `app_settings.sound_playback`（重启保留）；开关打开时若会话页在前台立即重新 start。声音
  跟着画面走：返回首页、切后台、锁屏与 `video-push` 一起停，回到会话页自动恢复，全程不重连。
  `welcome.audio=false` 的主机（本机 x11-shm 合成 core）整段不显示，不留一个没有意义的开关。
  `audio_unavailable` / `audio_failed` 只作为面板提示，不按 socket 故障重连。
  实测（molink3 5556 + `tools/fake_audio_host.py` 40811，假宿主按实时节奏发 440 Hz）：
  `audio start sent=true` → `MolinkAudio: track started 48000Hz 2ch buffer=38400B` →
  `audio started 48000Hz 2ch 16bit`；`dumpsys media.audio_flinger` 中 Client 5153、Track 61、
  `48000 2ch`、`Underruns 0`，每 100 包打印 `packets=5900 bytes=22640640 dropped=0`（约 50 包/s，
  192 KB/s 与 48 kHz 立体声 16 bit 相符）；面板显示「正在播放主机的声音 · 48000 Hz · 立体声」。
  关开关 → 宿主 `audio stop: sent 2979 chunks`、flinger `AT::remove` 且 `Flushed 170240`；
  再开 → 新 Track 57 与宿主 `audio start`。`sound_playback=false` 在 force-stop 后仍生效
  （进会话 `listening=true` 但没有任何 start），打开即恢复。返回首页 / 按 Home 都发 stop
  （宿主 `audio stop`、`listening=false`），回会话 `audio start sent=true`，socket 未重建。
  对照 40701（`welcome.audio=false`）面板没有「声音」行。`testDebugUnitTest` 29 套件 161 例
  0 失败（新增 `AudioSpecTest` 5），`logcat -b crash` 应用 0 行。截图
  `docs/screenshots/android-0.12.95-panel-sound.png`、`…-panel-muted.png`、
  `…-panel-no-audio.png`。
  坑：假宿主用「发一块再 sleep(20ms)」的写法，每块实际间隔 21+ ms，手机缓冲再大也持续
  underrun（首次实测 2624 / 19968 帧）；改成按绝对时刻排程后 underruns 归零。测音频要按实时
  节奏发，不能按“发一块睡一块”。
  未验证：真机外放与蓝牙耳机的音量/音画同步；真实宿主的声音采集链路（本机 core 与合成宿主
  都没有音频源，Windows 宿主未联）。音频焦点在 0.12.96 补上（见下）。
- 已完成（音频焦点，0.12.96 / 12096）：手机播主机声音时此前不向系统申请音频焦点，
  来电或别的应用出声只会两边一起响。现在开播前请求 `AUDIOFOCUS_GAIN`（USAGE_MEDIA /
  CONTENT_TYPE_MOVIE），丢焦点分三档：短暂中断（来电、提示音）暂停 track、保留流，期间
  收到的 PCM 直接丢弃，`GAIN` 后原地续播；允许 duck 的短音只把音量降到 0.2；永久失去焦点
  则停 track 并发 `audio stop`（不再让主机白采集），面板「声音」行转琥珀色
  「已暂停 · 其它应用正在使用声音，关闭再打开开关即可恢复。」，回会话页或重开开关会重新
  申请焦点。停播（关开关、回首页、断线）都 `abandonAudioFocusRequest`，焦点栈不留记录。
  规则抽成 `render/AudioFocusPolicy`（纯函数，`AudioFocusTest` 8 例）。
  实测（molink3 5556 + 假宿主 40811）：开播 `audio focus requested granted=true`、
  `track started … focus=true`，`dumpsys audio` 焦点栈为 `pack=com.molink.app gain: GAIN`；
  `adb emu gsm call 5551234` 后 0.2 s 内 `audio focus change=-2 action=Pause` 与
  `paused for focus (transient)`，面板变「已暂停 · 有来电或其它提示音，结束后自动继续。」
  （该 AVD 上来电界面不进前台，会话面板仍在屏幕上）；`gsm cancel` →
  `change=1 action=Resume`、`resumed after focus gain`，面板回「正在播放主机的声音」，
  packets 继续增长（400→500），无重连；关开关 `audio focus released`、焦点栈清空。
  `testDebugUnitTest` 30 套件 169 例 0 失败，`logcat -b crash` 应用 0 行。截图
  `docs/screenshots/android-0.12.96-panel-sound.png`、`…-panel-paused.png`、
  `…-panel-resumed.png`、`…-panel-muted.png`。
  未验证：永久失去焦点与 duck 两档只有单测（模拟器上没有能稳定抢焦点的应用）；
  真机蓝牙路由、音量与音画同步。
- 已完成（首页会话缩略图，0.12.119 / 12119）：会话卡片左侧显示上次画面的 16:9 缩略图，
  多路主机一眼可分。`SessionSnapshot` 发布 360 px 宽的 `preview`（保存 JPEG 时在同一工作线程
  缩放，首页首次组合按 `inSampleSize` 从缓存解一次），卡片画 92×52 dp、非「已连接」时压暗，
  无画面时显示同尺寸显示器占位，卡片高度不跳。会话页在 RESUMED 期间每 5 s 采一张，因为离开
  页面时 `AndroidView` 先于 `onDispose` 拆掉，`TextureView.bitmap` 已为 null；`ON_PAUSE`
  仍是后台/锁屏那一档的即时抓图。实测见 `docs/autopilot.md` 0.12.119 段（两路假 VP9 宿主、
  冷启动、1.3 倍字号、横屏两栏各一张截图）。未验证：只出瓦片的主机仍显示占位图标（瓦片
  不经过 TextureView）、真机。
- 已完成（访问策略，0.12.117 / 12117）：主机的 `view_only` / `assist` 访问策略由 welcome 的
  `capabilities`（`input`、`clipboard_read/write`、`files_read/write`、`screen`、`audio` 等）告诉
  客户端，此前手机从不读，按钮照样显示、点击被主机逐条拒绝（旧版还把 `forbidden` 当链路错误重连）。
  `net/SessionCaps` 把 `capabilities` 与旧版顶层 `input`/`files`/`clipboard`/`audio` 合并（缺字段
  按允许，旧主机行为不变）：无输入时工具条隐藏键盘、组合键、剪贴板与文件页并在主机名旁标「仅查看」，
  点画面只提示「仅查看会话：主机未授予输入权限」，所有输入发送在 `MolinkConnection` 短路（日志
  `input blocked: host grants view only`）；无 files 隐藏文件页；只能读剪贴板时「发送」置灰。
  `forbidden` 不进重连分支。实测见 `docs/autopilot.md` 0.12.117 段（三档策略各一张截图）。
  未验证：真机；运行中收窄权限的宿主。
- 手机安装：只发 arm64-v8a 包；模拟器和 x86 平板装不了发布包，用本地 universal/debug 包。
  只有签名相同才能覆盖安装，否则必须卸载。
- 未验证：实体 arm64 手机上的安装与走查（`docs/test-matrix.md` 的真机项）。模拟器只能证明
  签名、包结构和覆盖升级，证明不了触控手感、输入法候选、耗电与相机/麦克风权限。

## 风险

- 协议解析要在 Kotlin 侧重写一遍（MOLK 帧头、tile、stream），需要与 C++ 端保持同步；
- MediaCodec 对 VP9/H.264 的低延迟配置因厂商而异，需要真机矩阵验证；
- 原生解码与 Web 端的 tile/stream 切换语义要一致，否则会出现黑屏或花屏；
- 现有 Android 壳的下载/剪贴板逻辑可以复用，但不能继续加在 WebView 上。
- 签名密钥随仓库提交（`mobile/android-native/keystore/molink-release.jks`，`.gitignore`
  已加例外）：这不是秘密，但也不能换——换钥或改包名，新包与旧包签名不同，只能卸载重装，
  升级链断掉。
