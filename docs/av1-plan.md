# AV1 自适应编码计划

目标：小改动继续走现有瓦片压缩（无损/近无损），短时间大面积变化的帧走 AV1；
AV1 只编码合并后的变化矩形，而不是每个瓦片单独编码或整屏编码。实时性优先。

## 决策（2026-10-26 与维护者确认）

- 文字/UI 区域继续用现有 deflate/rgb565 瓦片，保证清晰度。
- 视频/游戏类高变化区域用 AV1；第一版每个矩形独立 **intra** 流，不维护参考帧；
  全帧 inter / 长期参考作为后续优化。
- **无损档不走 AV1**：超清/无损/平衡/raw 档的 `quality_profile.lossless` 为
  true，必须保持 BGRA 逐像素一致；AV1 只在流畅/游戏/极速等有损档启用。当前
  SVT-AV1 是 4:2:0，QP 0 也不是逐像素无损（实测 128×128 luma 有
  1773/16384 个像素不同），发行包还只支持 4:2:0。以后要在无损档用 AV1，
  需要 4:4:4 + lossless 的编码器（如 libaom）并接受 CPU/延迟代价。
- 相邻脏瓦片先合并成矩形（每帧限制数量与总面积），再交给编码器。
- 编码器抽象 `av1_encoder`：先接 **SVT-AV1**（BSD-3，CPU）；后续可接
  NVENC（Windows）、VideoToolbox（macOS）。
- 解码：
  - 本机 core 用 **dav1d** 解码后把原始矩形交给页面（兼容性最好）；
  - web 端在 `VideoDecoder.isConfigSupported` 支持时用 WebCodecs 解码；
  - 不支持就回退瓦片压缩。
- 能力协商：客户端在 `hello` 里声明 `av1: true/false`；主机只在支持时发 AV1。
  Win7 x86 客户端默认 `av1=false`，主机继续用瓦片。
- 色度：第一版 AV1 用 4:2:0；若 WebCodecs/目标浏览器实测支持 profile 1（4:4:4），
  再对视频区域开 4:4:4。文字区域永远走无损瓦片，不受色度影响。

## 协议

现有 `codec::av1` 已经存在，`tile.data` 直接放 AV1 码流：

- 每个 AV1 瓦片 = 一个合并后的矩形，`x/y/w/h` 标明落点；
- 第一版每个矩形是一段独立的 intra 码流，可单独解码；
- 页面的解码结果按 `x/y` 绘制；
- 帧头 `keyframe` 仍表示整屏基准；AV1 矩形随普通帧发送。

后续如果要 inter 预测，需要为每个矩形维护参考帧 id，并保证解码顺序；
这与当前“瓦片独立”的模型不同，单独设计。

## 编码流水线

1. 捕获线程完成 tile diff，得到脏瓦片集合；
2. `merge_dirty_rects()` 把相邻瓦片合并成矩形（行/列优先，限制数量/面积）；
3. 小矩形/文字区域：现有 `encode_tile`；
4. 大矩形且高变化：`av1_encoder->encode_rect(pixels, rect)`；
5. 编码结果进入 FRAME payload，附带 codec=av1 的 tile；
6. 编码器实例按 (宽,高,preset) 复用，避免每帧初始化（实现见「编码器池」一节）。

SVT-AV1 初版参数：low-delay、preset 10–13、CBR 或 QP、8-bit 4:2:0；
按矩形尺寸创建/复用编码器；编码线程与捕获线程分离，帧率不够时丢弃旧帧。

## 解码流水线

- 本机 core：dav1d 解码每个矩形，输出 BGRA/RGB，按现有 tile 路径发给页面；
- web：`VideoDecoder`（codec `av01.0.04M.08`），每个矩形一个 decoder 或按尺寸池化；
  解码异步，按 `x/y` 绘制；失败/不支持时请求瓦片重发或退回瓦片模式。

## 能力与回退

- `hello` 增加 `av1` 能力；`welcome` 返回 `tiles.av1` 表示主机可用；
- 客户端平台/浏览器不支持时 `av1=false`；
- Win7 x86 构建不链接 SVT-AV1，主机对 Win7 客户端始终发瓦片；
- 编码失败/过慢自动退回瓦片，不影响实时。

## 依赖与打包

- Linux：`libsvtav1-dev` / 静态库 + `libdav1d-dev`（dav1d 用于解码）；
- Windows：SVT-AV1 x64 预编译 DLL/静态库；Win7 x86 构建排除；
- macOS：SVT-AV1 + dav1d（VideoToolbox 作为后续硬件路径）；
- 许可证说明加入 `docs/third-party-notices.md`；
- CMake 可选依赖：没有 SVT-AV1 时 `MOLINK_HAVE_SVT_AV1=0`，构建继续，功能回退。

## 测试

- 合并矩形单测：随机脏瓦片集合 → 矩形覆盖完整且不重复；
- 编解码往返：静态 UI、文字、滚动、视频、游戏各 30 秒，比较画质/延迟/CPU；
- 与瓦片压缩的带宽/延迟对比（同一场景、同一帧率）；
- Win10 x64 主机 + Win10/浏览器客户端；Win7 x86 客户端确认回退瓦片；
- 断线/关键帧恢复：AV1 矩形与现有 keyframe 逻辑共存。

## 进度（2026-10-26）

- 已完成：`merge_dirty_tiles()`（脏瓦片合并、数量上限、覆盖/不重叠单测）、
  `av1_encoder` 抽象与 SVT-AV1 实现（4:2:0 full-range BT.709、intra keyframe、
  按尺寸复用）、dav1d 往返测试。默认构建不启用，不影响现有瓦片路径。
- SVT-AV1 的低延迟流水线会延迟一帧输出，单帧调用 `pic_send_done=1` 也不会
  flush；实现里对同一矩形发送两次并丢弃上一次留下的重复帧，测试覆盖复用与
  改尺寸。
- 已接入（0.9.22）：捕获端把 ≥2 瓦片的大矩形拆成 AV1 补丁，作为 tile-refresh
  随基础帧发送（仅限有损档，且所有已认证会话都支持 AV1 时）；连接代理在 hello
  里声明 av1；客户端 core 在工作线程用 dav1d 解码后按 BGRA 交给页面；AV1 补丁
  和关键帧走中继可靠路径。
- 2026-10-26 实测：1280×720 全屏动画，AV1 补丁每帧约 48 KB，客户端解码成
  3.6 MB BGRA，10+ fps；主机和客户端两端都需要 0.9.22。
- 2026-10-26 实测 WebCodecs：同一段 AV1 码流 Chrome 能解（128×128），
  WebKitGTK 2.50/2.52 的 `VideoDecoder` 全部返回 Decode error（各种 level、
  av1C description、硬/软解选项都试过），所以原生壳层不能依赖 WebCodecs，
  客户端 core 必须带 dav1d 解码；浏览器端以后可以再加 WebCodecs 快路。

## 当前环境记录

- Linux 运行库已有 `libSvtAv1Enc.so.1`、`libdav1d.so.7`；开发头文件未安装，
  但不装 root 也能取到：
  `apt-get download libsvtav1-dev libdav1d-dev`，`dpkg-deb -x` 到
  `/tmp/molink-av1-sdk/root`，再给 `usr/lib/x86_64-linux-gnu` 建指向系统
  `libSvtAv1Enc.so.1` / `libdav1d.so.7` 的 `.so` 符号链接即可。
- 构建：`cmake -S backend -B backend/build -DMOLINK_ENABLE_AV1=ON
  -DMOLINK_AV1_SDK=/tmp/molink-av1-sdk/root`；`ctest` 会多跑
  `dirty_rects` 和 `av1_roundtrip` 两个测试。默认（`MOLINK_ENABLE_AV1=OFF`）
  不链接任何 AV1 库。
- 本机 Chrome 155 支持 WebCodecs；在 headless `about:blank` 里 `VideoDecoder`
  未暴露，需要用 127.0.0.1 页面/真实窗口再确认 4:2:0/4:4:4 profile 支持。
- Win7 x86 构建继续不链接 AV1，客户端回退瓦片。

## 实施顺序

1. `av1_encoder` 接口 + 合并矩形 + CMake 可选依赖（先无编码器，纯结构和测试）；
2. SVT-AV1 编码器（Linux/Windows x64）+ 能力协商；
3. 本机 core dav1d 解码 + 页面绘制；
4. WebCodecs 解码（支持时）+ 回退；
5. 画质/延迟调优，preset 与矩形阈值；
6. 硬件编码（NVENC/VideoToolbox）作为后续。

## CPU 计时（2026-12-09，本机实测）

`MOLINK_ENABLE_AV1=ON` 构建后跑 `cmake --build build --target molink-av1-bench`，
再用 `./build/molink-av1-bench --width/--height/--frames/--qp/--kbps`。工具不进
`ctest`（共享 runner 上的墙钟数字没有意义），逐帧取中位数。本机：28 逻辑核
（avx2）、SVT-AV1 4.1.0、8 线程、QP 32、合成桌面画面（面板 + 文字条纹 + 移动
条带），1080p 与 720p 各 20 帧。

| 场景（1080p 整屏帧） | fast | balanced | quality | 码流 |
|---|---|---|---|---|
| 整屏流，不限码率 | 11.5 ms / 87 fps | 12.4 ms / 81 fps | 11.7 ms / 86 fps | 29.5 KB/帧 |
| 整屏流，3000 kbit/s 上限 | 10.8 ms / 93 fps | 10.7 ms / 93 fps | 10.8 ms / 93 fps | 15.5 KB/帧 |
| 1280×720 补丁，尺寸不变 | 9.3 ms / 108 fps | 9.7 ms / 103 fps | 9.2 ms / 108 fps | 45.2 KB/帧 |
| 1280×720 补丁，尺寸每帧变 | 20.6 ms / 49 fps | 22.0 ms / 45 fps | 23.1 ms / 43 fps | 35.9 KB/帧 |

720p 整屏流：fast 131 fps、balanced 179 fps、quality 172 fps（16.8 KB/帧）；
720p 补丁与 1080p 同一矩形尺寸，数字一致（~9.5 ms；尺寸每帧变 ~21–22 ms）。

读出来的三件事：

1. **这台机器上 CPU AV1 不是幻灯片**：1080p 整屏 81–93 fps，补丁 100 fps 以上。
   `stream_policy.h` 里「CPU SVT-AV1 … a few frames per second / looks frozen」
   的说法在本机不成立（SVT-AV1 4.x 把 M13/M12 都映射到 M11，比旧版的 preset
   快得多）。硬件 AV1 仍应优先（功耗、弱机、1080p 以上），但「CPU AV1 必然卡」
   不再能当作默认禁用理由，放开与否要单独评估。**已改为实测门槛，见「自动启用
   的实测门槛」一节。**
2. **补丁的真实开销是重建编码器，不是像素数**：尺寸每帧变化时 9.5 ms → 21 ms，
   而 720p 与 1080p 的 patch+ 几乎相同（21.9 vs 21.0 ms）——`svt_av1_encoder::
   encode_intra` 在尺寸或 QP 变化时整只 `shutdown()` + `init()`，重建与矩形大小
   无关。真实采集里每个合并脏矩形的尺寸几乎每帧都不同，所以这一路 100 fps 会
   掉到 ~45 fps。按 `(padded_w, padded_h, qp)` 缓存编码器实例是一个明确的下一
   个切片，预期把补丁成本压回 ~10 ms。**已实现并复测，见下节。**
3. 全 intra 路径下三档 speed 都映射到 M9，因此 patch 行的三档数字相同；码率
   上限只影响整屏流（29.5 → 15.5 KB/帧），不拖慢编码。

## 编码器池（2026-12-09，本机实测）

CPU 补丁编码器改为按 `(padded_w, padded_h, qp)` 复用实例（`av1_encoder.cpp`
的 `pooled_svt_encoder`）：最近使用的 4 个形状常驻，第 5 个形状到来时淘汰最久
未用的实例。原先每个尺寸/QP 变化都重建一次 SVT-AV1。

同一份 `molink-av1-bench`（1080p 屏幕、1280×720 补丁、20 帧中位数）：

| 场景（720p 补丁） | fast | balanced | quality |
|---|---|---|---|
| 尺寸每帧变，2 个形状（池内）——改前 | 21.9 ms / 46 fps | 22.3 ms / 45 fps | 22.3 ms / 45 fps |
| 尺寸每帧变，2 个形状（池内）——改后 | 8.8 ms / 114 fps | 9.7 ms / 103 fps | 8.4 ms / 119 fps |
| 6 个形状轮转（超出池容量）——改前 | 21.3 ms / 47 fps | 19.8 ms / 51 fps | 20.3 ms / 49 fps |
| 同上——改后 | 30.5 ms / 33 fps | 22.1 ms / 45 fps | 20.5 ms / 49 fps |

结论：

- 池内形状的补丁成本回到「只编码」的水平（~8.5 ms，封面行 `patch` 是 8.8–9.7 ms），
  即真实采集里几个常见矩形尺寸来回出现时不再为每帧付 ~12 ms 的重建费。
- 形状数超过池容量时每帧都在淘汰+重建，比不建池还慢约 30%：池大小 4 是权衡，
  不是越多越好；继续加大池只是把内存换成命中率。
- 峰值常驻内存与改前相同（`/usr/bin/time -v` 两次都是 510 MB），池没有带来可测的
  内存增长。
- 自适应 QP（`av1_qp_offset_`）变化会让整个池失效一次；QP 变动是按帧率调节的
  低频事件，代价可接受。

## 自动启用的实测门槛（2026-12-09）

在此之前，自动模式只在主机有硬件 AV1 编码器（NVENC）时才把 AV1 排到第一档，
理由是 `stream_policy.h` 里那句「CPU SVT-AV1 每秒只有几帧」。上面两张表说明
这句话在本机不成立，于是「默认禁用」换成了实测：

- `av1_encoder.h: measure_av1_stream_speed(w, h, config, frames)` —— 用**软件**
  编码器（`device=cpu-svt`，speed/threads 取主机 AV1 设置）按真实分辨率编
  `frames+1` 张合成桌面（面板 + 文字条纹 + 移动条带），丢掉第一张（启动开销），
  取中位数。没有 SVT-AV1 的构建返回 `measured=false`。
- `av1_speed.h: av1_cpu_fast_enough(sample, target_fps)` —— 中位数 ≤ 帧预算的
  **60%** 才算快。剩下的 40% 留给采集、瓦片压缩和传输，它们和编码器抢同样的核。
- `session_controller`：只在「没有硬件 AV1 + 主机开了 AV1 + 观看端都能解」时调用
  `capture->measure_av1_speed()`，按屏幕尺寸缓存（换显示器会重测）；被拒的样本
  5 分钟后重测，免得一次开机时刚好在忙就把 AV1 关掉整场。首次测量要编几帧
  （1080p 约 12 ms/帧 + 启动），发生在会话刚建立时，不在推流热路径上。
- 现场开关：`MOLINK_AV1_CPU=0` 强制不让 CPU AV1 进自动档，`=1` 免测直接放行
  （给「AV1 编码器存在但没被识别成硬件」的机器用）。日志一行：
  `video.encoder cpu av1 gate size=1920x1080 measured=yes ms=11.5 target_fps=30 fast=yes`。

`molink-av1-bench` 每行现在多一列 `auto:15=… 30=…`，直接用同一个
`av1_cpu_fast_enough()`，所以表里的判定和主机现场判定是同一段代码。本机
（28 逻辑核、SVT-AV1 4.1.0、threads=8、QP 32、20 帧中位数）：

| 场景 | fast | balanced | quality | auto@15 | auto@30 |
|---|---|---|---|---|---|
| 1080p 整屏流（28 核） | 11.6 ms | 12.8 ms | 12.0 ms | yes | yes |
| 1080p 整屏流（taskset 4 核） | 10.4 ms | 10.8 ms | 11.0 ms | yes | yes |
| 1080p 整屏流（taskset 2 核） | 12.2 ms | 12.4 ms | 12.6 ms | yes | yes |
| 1080p 补丁 1280×720（28 核） | 10.2 ms | 10.4 ms | 9.7 ms | yes | yes |
| 同上（taskset 2 核） | 21.2 ms | 20.8 ms | 21.1 ms | yes | no |
| 6 形状轮转（28 核） | 29.3 ms | 23.7 ms | 19.4 ms | yes | no |

读出来的三件事：

1. 门槛看的是**整屏流**（`stream` 行）：这是 AV1 被选中后每帧的真实开销。补丁行
   只作参考——自动档选的是流编码器。
2. 整屏流在 taskset 限到 2 核后几乎没变（82 fps）：P 帧只编码移动条带，静态面板
   几乎免费。真正掉下来的是补丁行（21 ms）和超出编码器池的形状轮转（29 ms），
   也就是说「弱机」的代价主要出现在补丁路径和形状抖动，不在整屏流本身；门槛按
   整屏流判定，是这台机器上 AV1 能否出画的正确指标。
3. 60% 的余量让 1080p@30 需要 ≤20 ms：本机 11.6 ms 通过，1080p@60 需要 ≤10 ms，
   11.6 ms 不通过。自动档跟着机器走，而不是跟着一句写死的结论走。


