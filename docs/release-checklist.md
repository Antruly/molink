# 发布检查清单

当前状态：**`v0.13.0` 已发布**（tag `v0.13.0` = `a3cd710d`，GitHub release
`2026-12-21 04:46 CST` 发布，12 项资产，不含 macOS `.dmg`）。主线已回到开发版本
（`0.13.2`，第三位在发布后继续递增）；下一轮正式发布目标 `0.14.0`，等用户指定时机。

发版机制性操作已执行并复核：版本源在 `a3cd710d` 统一为 `0.13.0`，`Release Desktop`
的 `linux` / `windows` / `win7-x86` / `android` 作业产出了全部资产；`macOS` 按用户
决定推迟（`macos: 未验证`）。`docs/release-notes-0.13.0.md` 的产物表已填入 release
记录的 sha256，`moLink-0.13.0-android.apk` 重新下载后摘要一致
（`1a40e4fc4a9a14e4280c49ca44ea7f997c13da61241b0e01c002ad85184cc0ed`）。
截至 2026-12-21 05:00，24h 长稳（0.12.556，`soak-2026-12-20c.log`）仍在跑、0 失败，
预计 20:39 出 `.report`；其余人工验收项见下方「未完成项」，没有证据的项一律不勾选。

## 版本源（发版时 0.13.0；当前主线 0.13.2）

版本号在仓库里有 16 处副本，口径见 `docs/release-policy.md` §4，由
`./tools/check-version-sources.sh` 逐一比对 `backend/src/version.h`：

```
backend/src/version.h
frontend/package.json
mobile/android/app/build.gradle.kts            # molinkVersion 回退值
shell/windows/ui_kit_demo.cpp                  # kNativeVersion
shell/windows/host_only/host_state.h
packaging/windows/installer.iss
packaging/windows/win7-x86-installer.iss
packaging/windows/host-only.iss
packaging/windows/portable.nsi
packaging/windows/build-win7-x86.ps1
packaging/windows/build-host-only.ps1
packaging/linux/build-deb.sh
packaging/linux/build-rpm.sh
packaging/linux/build-appimage.sh
packaging/macos/build-dmg.sh
.github/workflows/release-desktop.yml          # PKG_VERSION 回退值
```

| 项 | 命令 / 证据 | 结果 |
|---|---|---|
| 当前版本源一致 | `./tools/check-version-sources.sh`（2026-12-20 本机） | `version sources agree: 0.12.532` |
| 发版目标版本 | `docs/release-policy.md` §1 / §3 | 正式版 `0.13.0`，第三位为 0，不打 pre-release |

## 已验证

| 项目 | 命令 / 方法 / 证据 | 结果 |
|---|---|---|
| 平台门禁 | `python3 tools/check-platform-branches.py`、`python3 tools/check-platform-includes.py`、`python3 tools/check-inno-script.py`（2026-12-20 本机） | 三项全部通过 |
| 构建矩阵：Linux | `Release Desktop` run `50448608383` / `50185916753` 的 `linux` job；`.github/workflows/release-desktop.yml` | 成功；产出 `.deb` / `.rpm` / `.AppImage`，打包 job 内用 `tools/check-package-versions.py` 校验包内版本 |
| 构建矩阵：Windows | 同上两次 run 的 `windows` job | 成功；产出 x64 安装包 / 便携版 / 原生版（四个 `.exe`）与 host-only 安装包 |
| 构建矩阵：Win7 x86 | 同上两次 run 的 `win7-x86` job（依赖 `win7-codecs`） | 成功；产出 `native-setup-x86.exe`、`native-portable-x86.zip`、`moLinkHost-*-x86.exe`；打包后的 core 冒烟 `--version` / ready 通过 |
| 构建矩阵：Android | 同上两次 run 的 `android` job | 成功；产出 debug 签名 `moLink-*-android.apk`，`aapt2` 与包内版本校验通过 |
| 构建矩阵：macOS | `Release Desktop` 的 `macos` job（`macos-15-intel` / `macos-15`） | **未验证（`macos: 未验证`）**：用户已推迟，本次不构建；发布 job 以 `--skip-macos` 放行并在说明里注明不含 macOS |
| 中继会话 | `tools/quic_probe.py --relay`；`docs/m3-quic.md` §15 | QUIC 中继 `relay attempt protocol=quic result=ok reason=ready`、`session transport=quic-relay path=relay protocol=quic`、`relay probe: PASS`；本轮发布核对的中继会话画面 1280×800 正常 |
| 目录 IPv6/IPv4 head start | 0.12.298（commit `3f5fdba0`，PR #612）；`backend/src/net/directory_stage.h`、`backend/tests/directory_stage_test.cpp` | IPv6 首试 1 s head start 后让位 IPv4；IPv4 在用时每 10 次回探 IPv6；单测通过；真实双栈目录网络未单独实测（未验证） |
| 设置即时生效 | 0.12.474（commit `503bfd42`，PR #803）；`backend/src/settings_apply.h`、`backend/tests/settings_test.cpp`、`frontend/src/components/SettingsPanel.tsx` | 设置审计表覆盖 a/b/c 三类；`show_remote_cursor`、`terminal_enabled`、`audio_quality` 等保存即生效；仅 `encrypt_remote` / `encrypt_lan` 明确标「需重启」；单测通过 |
| 终端 TERM / 字体 | 0.12.410（commit `3e942bfb`，PR #741）；`backend/src/platform/pty_posix.cpp`、`backend/tests/terminal_test.cpp`、`frontend/src/lib/terminal-font.ts`、`frontend/src/lib/terminal-font.test.mjs` | PTY 子进程固定 `TERM=xterm-256color` / `COLORTERM=truecolor`、清理 `NO_COLOR` / `CLICOLOR=0`、非 UTF-8 locale 补 `C.UTF-8`；终端字体跟随宿主系统等宽字体（Linux 壳读 GNOME `monospace-font-name`），亮暗主题切换不重建终端；单测通过 |
| Windows 远端光标开关 | 0.12.460（commit `f6a4963a`，PR #806）与 0.12.465（commit `7113d6a6`，PR #809）；`backend/src/capture/remote_cursor_gate.h`、`windows_capture.cpp`、`windows_gdi_capture.cpp`、`backend/tests/cursor_pixels_test.cpp` | DXGI / GDI 两条采集路径都遵守 `show_remote_cursor` 且保存设置后立即生效；指针锁定时以 1×1 透明光标继续上报 `cursor-position`；单测与 Windows CI 通过；真机目视验收未单独记录（未验证） |
| 文件排序 | 0.12.451（commit `a3866a79`，PR #798）；`frontend/src/lib/file-transfer.ts`、`frontend/tests/file-transfer.test.mjs` | 目录优先、名称自然排序，支持按名称 / 大小 / 修改时间升序降序并持久化选择；单测通过 |
| 音频 Opus / PCM | `docs/m4-closeout.md` §1、`docs/linux-audio.md` §4、§6–§19；`tools/audio_*_probe.py` | 回环采集、Opus 29.1 kbps vs PCM 328.3 kbps、页面 440 Hz 正弦输出、QUIC 会话音频（198 包 / 21220 B）、质量档位在线切换与重启保持、静音门、扬声器开关探针全部通过；实体扬声器出声未人耳确认 |
| 传输层通道限额 | 0.12.495–0.12.520；`docs/media-transport-rebuild.md`；`backend/tests/{tcp,relay_stream,quic_relay,udp_relay}_backlog_test.cpp`、`tools/relay_slow_consumer.py` | 直连 WS / TCP / h2 / h3 / QUIC / UDP 中继按通道限额，控制与音频 256 KiB 预留、文件 256 KiB 保底份额、视频超额计入 `take_video_drops()`；慢接收端探针与回归单测通过 |
| 多显示器 | `docs/m4-closeout.md` §2；`tools/display_probe.py`、`tools/display_page_probe.py`（CI 合成源） | 显示器枚举、切换广播、新屏首帧关键帧、热插拔回退主屏、工具栏选择器端到端探针通过；真实多显示器热插拔未做真机验收（未验证） |
| 统计面板 | `docs/m4-closeout.md` §3；`/api/stats` 与 `/healthz`、`/api/state` 一致性探针 | 采集 / 输入 / 剪贴板 / 音频 / 显示器 / 会话行（承载、回落原因、包数、kbps、丢弃）与宿主内存峰值展示；探针通过 |
| Telegram 通知 | `docs/m4-closeout.md` §4、`docs/m4-telegram.md`；`tools/telegram_probe.py`、`tools/telegram_bind_probe.py`（假 Bot API） | 访问请求告警、内联审批、`/bind` 绑定持久化、会话事件与发布完成通知探针通过；真实 token 外网投递未在本地验证 |
| Wayland 会话（GNOME） | `docs/m4-closeout.md` §5（2026-12-18 本机 0.12.446） | `/healthz` 报 `capture=wayland-portal`、`input=wayland-portal`，真实桌面 1920×1080 首帧截图通过；门户拒绝光标模式，Wayland 输入注入未复测（未验证） |
| `v0.13.0` 发布资产 | GitHub release API（`releases/tags/v0.13.0`，2026-12-21 05:00 本机读取）；`docs/release-notes-0.13.0.md` 产物表 | 已发布 12 项资产（deb/rpm/AppImage、x64 四个、Win7 x86 三个、APK），不含 macOS；APK 经镜像重下后 `sha256sum` = release 记录 `1a40e4fc…cc0ed`；其余 11 项摘要取自 release 资产 `digest` 记录（未逐个重下） |

## 未完成项（发版前如实保留）

1. **24h 长稳尚无 `failed=0` 的一轮**（M4 最后一项未勾选）：
   - 0.12.445、0.12.464、0.12.486 三轮都跑满 24h，各自只有 1 个探针读超时周期，
     按 `tools/soak_report.py` 规则均为 FAIL（`failed=1`），不能算通过；
   - 0.12.507 轮在 2026-12-20 01:44 连续超时后随整机重启中断，没有 `.report`；
   - 0.12.524 轮自 2026-12-20 02:03 起在独立配置目录 / 端口上重跑；截至本清单
     更新，2026-12-20 这轮因整机停顿卡死未取得 `failed=0` 报告；
   - 0.12.464 的 2h 预检 `cycles=9727 ok=9727 failed=0 elapsed=7200.5s` 只能作为
     预检，不能替代 24h；完整记录、判定规则与宿主机停顿 / MCE / 内存压力的证据见
     `docs/m4-closeout.md` §6 与 `docs/soak.md`。本文不填占位数字。
2. **macOS 未验证（`macos: 未验证`）**：用户已推迟 macOS 构建与发布；TCC「屏幕录制」
   与「辅助功能」授权没有真机证据，CI 只能证明编译链接与合成帧回退
   （`docs/macos.md` §7）；Retina 缩放、热点、多显示器坐标与真实被控也未验。
3. **实体扬声器出声未人耳确认**：页面探针把声音录到私有 PipeWire null sink 并验证
   440 Hz 主频与 rms，但没有验证实体设备是否插线 / 音量是否为零（`docs/m4-closeout.md` §1）。
4. **Mint 22 真机未验证**：没有 CI 覆盖，也未做本机手测。
5. **Windows 7 真机未验证**：`win7-x86` job 证明了构建、打包与打包后 core 冒烟；
   实际 Win7 SP1 上的 UAC 安装、防火墙规则、服务 / helper 与真实会话未验（`docs/win7-x86.md`）。
6. **Android 出画未最终复验**：`android` job 只证明 APK 构建与包内版本；
   `docs/multi-encoder.md` 里 0.12.469 APK 的 Xvfb 1280×800 记录不是本轮最终复验。
7. **其他真机项**：真实多显示器热插拔、Windows 10/11 远端光标目视、Wayland
   输入注入、真实 token 的 Telegram 外网投递均未单独验收（均按「未验证」记录）。

## 发版当天（仅机制性操作；本清单对应 `v0.13.0`，已执行）

1. 确认本轮改动已全部合入 `main`、PR 检查全绿；把 `docs/release-notes-0.13.0.md`
   的已知限制与未完成项按实际状态复核一遍，不把未完成项写成通过。
2. 按 `docs/release-policy.md` §1 把版本源统一升到 `0.13.0`（第三位归零），运行
   `./tools/check-version-sources.sh` 期望 `version sources agree: 0.13.0`；更新
   `CHANGELOG.md` 与 `docs/release-notes-0.13.0.md` 的版本标题。
3. 在 `main` 上打 `v0.13.0` 标签，等待 `Release Desktop`：
   - 确认 `linux` / `windows` / `win7-x86` / `android` 四个 builder 成功；
   - macOS 本次推迟：按 `.github/workflows/release-desktop.yml` 让 `macos` job 不运行
     （`skip_macos` / 仓库变量 `SKIP_MACOS=true`），发布 job 会用 `--skip-macos`
     放行并在 release 说明里注明不含 macOS。
4. 发布后核对产物与包内版本：
   `tools/release_audit.py --version 0.13.0 --check-internal --skip-macos`
   （无 dmg 时才加 `--skip-macos`）；把每个资产的 sha256 填进发布说明的产物表。
5. 把 release 页的说明与 `docs/release-notes-0.13.0.md` 对齐；确认 Telegram 发布
   通知（配置了 secret 时）没有把 token 写进日志。

## 发版产物清单（版本 0.13.0，已发布，12 项）

| 平台 | 产物 |
|---|---|
| Linux | `molink_0.13.0_amd64.deb`、`molink-0.13.0-1.x86_64.rpm`、`moLink-0.13.0-x86_64.AppImage` |
| Windows x64 | `moLink-0.13.0-setup-x64.exe`、`moLink-0.13.0-portable-x64.exe`、`moLink-0.13.0-native-setup-x64.exe`、`moLink-0.13.0-native-portable-x64.exe`、`moLinkHost-0.13.0-x64.exe` |
| Windows 7 x86 | `moLink-0.13.0-native-setup-x86.exe`、`moLink-0.13.0-native-portable-x86.zip`、`moLinkHost-0.13.0-x86.exe` |
| Android | `moLink-0.13.0-android.apk`（debug 签名，供测试安装） |
| macOS | 本次不含（`macos: 未验证`，用户已推迟；不发 `.dmg`） |
