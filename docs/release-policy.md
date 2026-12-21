# 版本号与发布规则

这份文档是仓库的唯一口径。CI（`versions` job）会校验下文列出的 16 处版本号副本，
任何一处不一致都会让 PR 变红。

## 1. 版本号怎么加

版本号形如 `主.次.修`（例如 `0.12.58`），三位各有明确含义：

| 位置 | 含义 | 什么时候加 | 谁可以加 |
| --- | --- | --- | --- |
| 第三位（修订） | 开发构建 / 补丁 | 每次出测试包、每次修 bug 打包，`0.12.58 → 0.12.59` | 开发（Hermes / 任何提交者） |
| 第二位（次版本） | 正式发布 | 一轮测试构建验收通过后发布，`0.12.x → 0.13.0` | 开发，需在 PR 里写明对应测试轮次 |
| 第一位（主版本） | 产品里程碑 | 协议不兼容或产品形态变化时 | **仅项目管理决定**，其他人不得自行递增 |

规则要点：

- 开发版本**永远**递增第三位，不跳号、不复用；同一个版本号只对应一个 tag。
- 正式发布的次版本递增后，第三位归零（`0.12.58 → 0.13.0`，不是 `0.13.58`）。
- 主版本变更必须由项目管理提出并在 issue 中记录，PR 描述里注明决策来源。

## 2. 分支与 PR

- 工作分支从最新 `main` 切出：`feat/<主题>`、`fix/<主题>`、`docs/<主题>`、`ci/<主题>`。
- 所有改动走 PR 合并到 `main`，不直接推 `main`。
- PR 描述必须包含：**改了什么、为什么、怎么验证**（命令、日志行、截图路径、sha256 之类的证据）。
- 提交身份固定 `zhuweiye <61441059+Antruly@users.noreply.github.com>`；文案里不出现工具名或 AI 署名。
- 关联 issue 用 `Closes #N`。
- 每个 PR 上实际运行的检查来自三个工作流：`Functional`（`linux`、`windows`、`drag`
  必跑；`drag-windows` / `pointerlock-windows` / `android` 只在带 `drag-functional` /
  `pointerlock-functional` / `android-functional` 标签、push 到 `main` 或手动触发时跑）、
  `Platform gates`（`platform-gates`）、`Version sources`（`version-sources`）；
  改动 `mobile/android/**` 时 `android`（`android.yml`）会跑；改动
  `mobile/android-native/**` 时同一工作流里的 `android-native` 作业会跑单测与 `assembleDebug`。
- `CI` 工作流里的 `versions`、`policy`、`frontend`、`protocol`、`shell`、`windows-shell`、
  `windows-core`、`macos-shell`、`macos-core` 只在 `v*` tag 与手动触发时运行，是发布门禁，
  不参与 PR。仓库目前也没有配置 `required_status_checks`，合并前须人工确认上述 PR 检查全绿。
- Windows 宿主上的平台无关测试（`keymap`、`platform_host`、`process_prepare`、
  `host_process`、`cf_html`、`copy_claim`、`adaptive_input`）放在 `Functional` 的 `windows`
  作业里，每个 PR 都跑，不再依赖发布时才运行的 `windows-core`。
- 分支落后 `main` 时先 update-branch 再合并。

## 3. 发布

- 发布入口只有一个：在 `main` 上打 `v<版本号>` tag。`release-desktop` 工作流据此产出
  Windows（x64 / x86 / 便携版 / 原生版）、macOS（dmg）、Linux（deb / rpm / AppImage）和
  **Android APK**，全部挂在同一个 release 下。
- **禁止**为单一平台另建 tag 或 release（例如 `android-0.12.53`、`ios-x.y.z`）。
  平台产物一律随主 tag 发布，资产名里带平台后缀即可。
- 开发构建与补丁包对应的 release 标记为 **pre-release**；正式版本不标记。
- release 说明写清：本次包含的修复/特性、已知问题、验证方式。
- **产物自检**：`tools/check-package-versions.py` 读的是包**内部**的版本字段
  （deb control、rpm header、APK `AndroidManifest`），不是文件名。它跑在三处：
  打包 job 里（deb/rpm、APK 各一次）、`release` job 发布前（整套资产 + 缺件检查 + sha256），
  以及 `version-sources` 上对门禁自身做的反向测试。这样「打包脚本忽略了传入的
  `VERSION`」或「Gradle 用了默认版本」会在工作流里变红，而不是等安装后才发现。
  本地对已有 release 复核：

  ```
  tools/release_audit.py --version <版本> --check-internal --skip-macos
  ```

  它按 GitHub 记录的每个资产 `size` 与 `sha256` 摘要核对字节，短包用 `Range` 续传，
  已经一致的文件不重复下载；字节全对之后才用 `check-package-versions.py` 读包内版本。
  不要用 `gh release download` 做这一步：慢链路上镜像会提前结束响应且退出码为 0，
  留下的半截文件看起来像坏包（0.12.246 复核时踩到）。`--skip-macos` 只在本次
  发布确实没有 dmg 时加；`--mirror ''` 走直连。
- **macOS 是资产集合的一部分**：`--require-set` 默认要求一个 `.dmg`。只有 macOS 构建 job
  确实没有运行时（仓库变量 `SKIP_MACOS=true` 或 job 被跳过），发布 job 才按
  `needs.macos.result` 传 `--skip-macos` 放行，并在运行日志（`macos-not-in-this-build`）
  与 release 说明里写明「本次不含 macOS」。手工复核旧 release 时缺 dmg 也要显式加这个
  开关，否则就是红灯——不能靠「反正没构建」默认放行。

## 4. 版本号副本

改版本号时以下文件必须同步（`tools/check-version-sources.sh` 会逐一比对 `backend/src/version.h`，
每个 PR 与打 tag 时都会跑）：

> 0.12.183 的教训：`frontend/package.json` 漏了一处，PR 照样绿（这条检查当时只在 tag 上跑），
> tag 已推送、`Release Desktop` 在第一个 job 就红，release 里没有任何资产。现在漏一处就是 PR 上
> 约 10 秒的红灯；tag 已经推出去才发现时，不要补资产，直接删 tag 修好后重新递增。

```
backend/src/version.h
frontend/package.json
mobile/android/app/build.gradle.kts   # molinkVersion 默认值
shell/windows/ui_kit_demo.cpp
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
.github/workflows/release-desktop.yml   # PKG_VERSION 默认值
```

`backend/src/update_logic.h` 里只有注释示例（`v0.12.74`），不是副本，不用改。

## 5. 热修

- 线上问题从对应 tag 切 `hotfix/<主题>`，修复后按第三位递增发补丁包。
- 补丁必须同时回合到 `main`，避免下一轮发布把它丢掉。
