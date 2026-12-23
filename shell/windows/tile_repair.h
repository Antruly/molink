// Optimal tile-repair rectangle packing for the native viewer.
//
// Mirrors the Web viewer's `planTilePack` (frontend/src/lib/tile-refresh.ts):
// the set of stale 128 px cells is merged with an exact guillotine partition
// DP over all sub-rectangles. Every emitted rectangle pays a fixed cost of one
// and every covered cell (stale or interior) pays one as well, so adjacent
// stale cells merge while a box that would drag in too many fresh cells stays
// split. Unlike the old row-run merger there is no rectangle-count cap: a
// whole-screen loss travels as one rectangle, and a fragmented grid is never
// silently truncated.
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace molink::native::tile_repair {

/// A cell is stale when the host's capture timestamp is more than one second
/// newer than the pixels this viewer applied for that cell. The slack covers
/// a frame that is still in flight.
inline constexpr uint64_t kStaleSlackUs = 1000000ULL;
inline constexpr double kBlobCost = 1.0;
inline constexpr double kCellCost = 1.0;

inline bool cell_is_stale(uint64_t host_ts_us, uint64_t applied_ts_us) {
  return host_ts_us > applied_ts_us + kStaleSlackUs;
}

/// Screen rectangle in pixels (or whatever unit `cell_size` is given in).
struct tile_rect {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

struct pack_plan {
  std::vector<tile_rect> rects;
  /// Number of stale cells in the input grid.
  int cells = 0;
  /// Total plan cost (rectangles * kBlobCost + covered cells * kCellCost).
  double cost = 0.0;
};

namespace detail {

inline std::size_t index4(int rows, int cols, int r0, int r1, int c0, int c1) {
  return ((static_cast<std::size_t>(r0) * static_cast<std::size_t>(rows) +
           static_cast<std::size_t>(r1)) *
              static_cast<std::size_t>(cols) +
          static_cast<std::size_t>(c0)) *
             static_cast<std::size_t>(cols) +
         static_cast<std::size_t>(c1);
}

}  // namespace detail

/// Plans the minimum-cost non-overlapping rectangles covering every stale cell.
///   cols, rows : tile grid dimensions.
///   stale      : row-major grid, nonzero = cell needs re-sending.
///   cell_size  : pixel size of one grid cell (128 for the tile clock).
/// Invalid input or a grid with no stale cell returns an empty plan.
/// Grids too large for the O(R^2 C^2) table fall back to one rectangle per
/// stale cell, which is always correct though not cost-optimal.
inline pack_plan plan_stale_cells(int cols, int rows,
                                  const std::vector<uint8_t>& stale,
                                  int cell_size = 128) {
  pack_plan plan;
  if (cols <= 0 || rows <= 0 || cell_size <= 0 ||
      stale.size() != static_cast<std::size_t>(cols) *
                          static_cast<std::size_t>(rows)) {
    return plan;
  }
  for (const uint8_t value : stale) {
    if (value) ++plan.cells;
  }
  if (plan.cells == 0) return plan;

  // 2-D prefix sums of stale cells.
  const int stride = cols + 1;
  std::vector<int> pref(
      static_cast<std::size_t>(rows + 1) * static_cast<std::size_t>(stride), 0);
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < cols; ++c) {
      const int value =
          stale[static_cast<std::size_t>(r) * cols + c] ? 1 : 0;
      pref[static_cast<std::size_t>(r + 1) * stride + (c + 1)] =
          value +
          pref[static_cast<std::size_t>(r) * stride + (c + 1)] +
          pref[static_cast<std::size_t>(r + 1) * stride + c] -
          pref[static_cast<std::size_t>(r) * stride + c];
    }
  }
  auto count_in = [&](int r0, int r1, int c0, int c1) -> int {
    return pref[static_cast<std::size_t>(r1 + 1) * stride + (c1 + 1)] -
           pref[static_cast<std::size_t>(r0) * stride + (c1 + 1)] -
           pref[static_cast<std::size_t>(r1 + 1) * stride + c0] +
           pref[static_cast<std::size_t>(r0) * stride + c0];
  };

  const std::size_t states = static_cast<std::size_t>(rows) * rows *
                             static_cast<std::size_t>(cols) * cols;
  if (states > 8000000u) {
    plan.rects.reserve(static_cast<std::size_t>(plan.cells));
    for (int r = 0; r < rows; ++r) {
      for (int c = 0; c < cols; ++c) {
        if (!stale[static_cast<std::size_t>(r) * cols + c]) continue;
        plan.rects.push_back(
            tile_rect{c * cell_size, r * cell_size, cell_size, cell_size});
      }
    }
    plan.cost = kBlobCost * plan.cells + kCellCost * plan.cells;
    return plan;
  }

  const double inf = std::numeric_limits<double>::infinity();
  std::vector<double> dp(states, inf);
  // 0 = single blob; k > 0 = horizontal split after k rows from the top;
  // -k < 0 = vertical split after k columns from the left.
  std::vector<int16_t> split(states, 0);

  for (int h = 1; h <= rows; ++h) {
    for (int w = 1; w <= cols; ++w) {
      for (int r0 = 0; r0 + h <= rows; ++r0) {
        const int r1 = r0 + h - 1;
        for (int c0 = 0; c0 + w <= cols; ++c0) {
          const int c1 = c0 + w - 1;
          const std::size_t at = detail::index4(rows, cols, r0, r1, c0, c1);
          if (count_in(r0, r1, c0, c1) == 0) {
            dp[at] = 0.0;
            split[at] = 0;
            continue;
          }
          double best =
              kBlobCost + kCellCost * static_cast<double>(h) * w;
          int16_t choice = 0;
          for (int k = 1; k < h; ++k) {
            const double cand =
                dp[detail::index4(rows, cols, r0, r0 + k - 1, c0, c1)] +
                dp[detail::index4(rows, cols, r0 + k, r1, c0, c1)];
            if (cand < best) {
              best = cand;
              choice = static_cast<int16_t>(k);
            }
          }
          for (int k = 1; k < w; ++k) {
            const double cand =
                dp[detail::index4(rows, cols, r0, r1, c0, c0 + k - 1)] +
                dp[detail::index4(rows, cols, r0, r1, c0 + k, c1)];
            if (cand < best) {
              best = cand;
              choice = static_cast<int16_t>(-k);
            }
          }
          dp[at] = best;
          split[at] = choice;
        }
      }
    }
  }

  // Reconstruct rectangles in row-major order (same stack order as the Web
  // planner, so tie handling and output order match).
  struct frame {
    int r0, r1, c0, c1;
  };
  std::vector<frame> stack;
  stack.push_back(frame{0, rows - 1, 0, cols - 1});
  while (!stack.empty()) {
    const frame f = stack.back();
    stack.pop_back();
    if (count_in(f.r0, f.r1, f.c0, f.c1) == 0) continue;
    const std::size_t at =
        detail::index4(rows, cols, f.r0, f.r1, f.c0, f.c1);
    const int code = split[at];
    if (code == 0) {
      plan.rects.push_back(tile_rect{f.c0 * cell_size, f.r0 * cell_size,
                                     (f.c1 - f.c0 + 1) * cell_size,
                                     (f.r1 - f.r0 + 1) * cell_size});
    } else if (code > 0) {
      stack.push_back(frame{f.r0 + code, f.r1, f.c0, f.c1});
      stack.push_back(frame{f.r0, f.r0 + code - 1, f.c0, f.c1});
    } else {
      const int k = -code;
      stack.push_back(frame{f.r0, f.r1, f.c0 + k, f.c1});
      stack.push_back(frame{f.r0, f.r1, f.c0, f.c0 + k - 1});
    }
  }
  plan.cost =
      dp[detail::index4(rows, cols, 0, rows - 1, 0, cols - 1)];
  return plan;
}

}  // namespace molink::native::tile_repair
