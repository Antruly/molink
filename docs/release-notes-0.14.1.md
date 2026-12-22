# moLink 0.14.1 发布说明（稳定版补丁）

> 状态：已发布。tag `v0.14.1`，2026-12-22 发布；基于 0.14.0 稳定版。

## 改动

- **观看端补格请求的最优合并**：`frontend/src/lib/tile-refresh.ts` 的过期格子合并由「行段+纵向堆叠」改为与主机打包侧同款的 **guillotine 分割 DP**（`planTilePack`，代价 = 每块固定开销 + 每覆盖格像素代价，默认 1:1 权重）：相邻格子与高密度块（如 3×3 中 7 格）合成外接矩形，空洞多/数量少时不合，避免为省几个请求矩形多送像素。
- 新增单测：3×3 中 7 格 → 1 个 3×3 矩形；30 组随机网格每格恰好覆盖一次、不重叠、代价不超过逐格。
- 其余内容同 `docs/release-notes-0.14.0.md`（仅视频流绝不落回平铺、采集→编码水位线队列、平铺时间戳补格/异步脏块/最优合并阈值、观看端等待与 5s 慢采样水印、状态卡诊断系列、24h 长稳 PASS）。

## 验证

- 前端单测 `node --test src/lib/*.test.mjs tests/*.test.mjs` → **633 tests / 633 pass / 0 fail**；`tsc --noEmit` 退出码 0。
- `tools/check-version-sources.sh` → `version sources agree: 0.14.1`。
- 后端代码与 0.14.0 相同（本地 `ctest` 142/142 通过）。
- `Release Desktop` 对 tag `v0.14.1` 构建 Linux / Windows / Win7 x86 / Android 资产，macOS 按计划跳过。

## 产物

资产清单与 sha256 见表内 release 附件（12 项，命名同 0.14.0，版本号 0.14.1）。
