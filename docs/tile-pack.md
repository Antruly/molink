# Tile pack strategy (tile clock repair + adaptive packing)

Tiled mode repairs lost cells without keyframes:

1. The host sends a 48-byte header + 8 bytes per 128 px cell `tile_clock`
   payload once a second.
2. The viewer compares every cell's host timestamp with the last timestamp it
   applied and merges stale cells into maximal rectangles (row runs, then
   vertical merge of equal column spans). All merged rectangles travel in one
   `request-tiles` message; there is no 64-rectangle cap.
3. The host does **not** reply synchronously. It marks the requested cells as
   dirty blocks and wakes the capture. The next normal frame (capture change
   or the one-second tile heartbeat on a static screen) combines changed cells
   and dirty blocks, deduplicates them, merges adjacent cells, and sends one
   packet. Requested cells that are already newest are still included.
4. When the merged coverage reaches **65% of the screen**, the host promotes
   the frame to one whole-screen keyframe blob instead of many fragments. The
   same 65% rule applies to `send_tile_refresh` (bootstrap / missed-frame
   fallback).

## Packing benchmark

`tools/tile_pack_bench.py` builds a 1920x1080 animated-pattern frame (15x9 =
135 cells, BGRA 8,294,400 bytes), splits it into 1/4/8/16/32/64/135
rectangles, compresses each rectangle as its own zlib level-1 stream (the
protocol's per-tile rule), and sends the payload over loopback TCP.
Run: `python3 tools/tile_pack_bench.py`.

| blobs | cells | area % | build ms | bytes | bytes/px | send ms | send MB/s | cost ratio |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 1 | 100.0 | 29.36 | 600061 | 0.289 | 0.075 | 7970.0 | 28.29 |
| 4 | 4 | 100.0 | 24.34 | 554157 | 0.267 | 0.053 | 10477.9 | 30.82 |
| 8 | 8 | 100.0 | 18.44 | 531513 | 0.256 | 0.059 | 9030.9 | 20.14 |
| 16 | 16 | 100.0 | 18.02 | 526321 | 0.254 | 0.052 | 10062.0 | 21.92 |
| 32 | 32 | 100.0 | 17.39 | 520457 | 0.251 | 0.053 | 9861.4 | 20.74 |
| 64 | 64 | 100.0 | 17.12 | 508807 | 0.245 | 0.054 | 9479.2 | 19.63 |
| 135 | 135 | 100.0 | 16.38 | 499638 | 0.241 | 0.069 | 7260.8 | 14.40 |

Conclusions used as the initial thresholds in `capture.cpp`:

* The loopback link is far faster than a real WAN, so the measured send time
  is flat across shapes; what changes is the number of blobs and the bytes
  per pixel. Per-cell packing adds 135 frame-table entries and 135 independent
  zlib streams for only ~17% fewer bytes than a full-screen frame, and that
  advantage disappears once the viewer's request is merged.
* Merging adjacent cells is always worthwhile: it turns a whole-screen repair
  into one blob and a scattered repair into a few large rectangles, with no
  per-cell protocol overhead. Default strategy is therefore `rects`.
* Near-full-screen cost is dominated by the number of fragments; promoting to
  a single full-screen keyframe at **65%** coverage is cheap and removes the
  fragment multiplier.
* On a real link CPU and queueing dominate, so the host additionally runs a
  runtime cost controller instead of relying only on fixed thresholds.

## Runtime adaptive controller

Every tile frame records `blobs`, `cells`, `area_pct`, `build_us`, `bytes`,
`send_us`, `bps` (EMA of measured send throughput) and the cost ratio
`(build_us + send_us) / (raw_bytes * 8 / bps)` (smoothed with a 1/4 EMA).
The state machine is `rects` (merged rectangles) -> `full` (one full-screen
keyframe), and a fully recovered host can settle in `cells` (per-cell blobs).

* Escalate after 3 consecutive frames with smoothed ratio > baseline * 1.25.
* Keep the baseline EMA (0.08 weight) while not in `full`; `full` freezes the
  baseline so recovery can be detected.
* Drop one level after 10 consecutive frames with ratio < baseline:
  `full -> rects -> cells`.
* Strategy changes increment `switches` and log under `MOLINK_STREAM_LOG`:
  `host: tile pack strategy=%s blobs=%zu cells=%zu area_pct=%.1f build_us=%llu bytes=%zu send_us=%llu ratio=%.4f switches=%u reason=%s`.

The controller only changes the packing shape; dirty-block marking, cell
timestamps and request merging are identical in every strategy.

## Verification

`python3 tools/tile_clock_probe.py --self-test` checks the merge shape.
`python3 tools/tile_clock_probe.py` drives a real `molink-core` with the
synthetic source through five scenarios (single-cell and 10-cell repair, 1080p
whole-screen loss, 10 s static screen, static dirty-block latency, adaptive
escalation/downgrade) and asserts `request-keyframe` stays 0.
