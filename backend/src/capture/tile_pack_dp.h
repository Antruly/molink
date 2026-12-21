// Optimal merged tile packet planning.
//
// Given the R x C tile grid and the set of cells that need to be sent
// (changed cells + pending refresh cells), choose a set of axis-aligned,
// non-overlapping rectangles that covers every needed cell at minimum cost.
// Rectangles may include cells that do not need sending (interior holes);
// those cells are re-sent at their latest sample, which is why a merged
// blob has a per-cell cost as well as a fixed per-blob cost.
//
// The planner is an exact guillotine partition DP over all sub-rectangles:
//
//   best(r0,r1,c0,c1) = 0                                     (no dirty cell)
//                     = min( blob + cell * area,               (one blob)
//                            min_k best(top) + best(bottom),   (split row)
//                            min_k best(left) + best(right) )  (split col)
//
// It runs in O(R^2 C^2 (R + C)) time and O(R^2 C^2) memory.  A 9x15 grid
// (1080p with 128px tiles) takes ~0.4M transitions; a 17x30 grid (4K)
// ~17M transitions, a few milliseconds.  General minimum-rectangle cover
// is NP-hard, but for screen tile grids the guillotine optimum is the
// practical optimum and is cheap, deterministic, and unit-testable.
//
// Cost calibration comes from measured packet costs: blob_cost ~ fixed
// pack/send overhead, cell_cost ~ bytes/time per covered cell.  Callers
// are expected to apply the hard thresholds before asking the planner:
//   N < 10  -> never merge (send single cells)
//   N < 50  -> never send a full keyframe
//   N >= 50 -> compare planner cost against measured keyframe cost

#pragma once

#include <cstdint>
#include <limits>
#include <vector>

namespace molink {

// Inclusive grid cell coordinates.  col = x / tile_width, row = y / tile_height.
struct tile_pack_rect {
  int row0 = 0;
  int col0 = 0;
  int row1 = 0;
  int col1 = 0;
};

struct tile_pack_cost {
  // Fixed cost of emitting one blob (pack + send overhead, any unit).
  double blob_cost = 1.0;
  // Cost of every cell inside a blob, dirty or interior (bytes/time unit).
  double cell_cost = 1.0;
};

namespace tile_pack_detail {

inline std::size_t index4(int rows, int cols, int r0, int r1, int c0, int c1) {
  return ((static_cast<std::size_t>(r0) * static_cast<std::size_t>(rows) +
           static_cast<std::size_t>(r1)) *
              static_cast<std::size_t>(cols) +
          static_cast<std::size_t>(c0)) *
             static_cast<std::size_t>(cols) +
         static_cast<std::size_t>(c1);
}

}  // namespace tile_pack_detail

// Computes the minimum-cost rectangles covering every dirty cell.
//   dirty : rows * cols bytes, row-major, nonzero = needs sending.
//   rects_out (optional) receives the rectangles in row-major order.
//   cost_out  (optional) receives the total plan cost.
// Returns the rectangles (also via the return value).
// Invalid input returns an empty plan; if the grid is too large for the
// DP table (> 8M states) it falls back to one rectangle per dirty cell,
// which is always correct though not cost-optimal.
inline std::vector<tile_pack_rect> plan_tile_pack(
    int rows, int cols, const std::vector<uint8_t>& dirty, tile_pack_cost cost,
    std::vector<tile_pack_rect>* rects_out = nullptr, double* cost_out = nullptr) {
  std::vector<tile_pack_rect> rects;
  if (cost_out) *cost_out = 0.0;
  if (rows <= 0 || cols <= 0 ||
      dirty.size() != static_cast<std::size_t>(rows) * static_cast<std::size_t>(cols)) {
    if (rects_out) *rects_out = rects;
    return rects;
  }

  // 2-D prefix sum of dirty cells (counts).
  const int stride = cols + 1;
  std::vector<int> pref(static_cast<std::size_t>(rows + 1) * static_cast<std::size_t>(stride), 0);
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < cols; ++c) {
      const int v = dirty[static_cast<std::size_t>(r) * cols + c] ? 1 : 0;
      pref[static_cast<std::size_t>(r + 1) * stride + (c + 1)] =
          v + pref[static_cast<std::size_t>(r) * stride + (c + 1)] +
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
    // Fallback: per-cell rectangles.
    for (int r = 0; r < rows; ++r) {
      for (int c = 0; c < cols; ++c) {
        if (dirty[static_cast<std::size_t>(r) * cols + c]) {
          rects.push_back(tile_pack_rect{r, c, r, c});
          if (cost_out) *cost_out += cost.blob_cost + cost.cell_cost;
        }
      }
    }
    if (rects_out) *rects_out = rects;
    return rects;
  }

  const double inf = std::numeric_limits<double>::infinity();
  std::vector<double> dp(states, inf);
  // 0 = single blob; k > 0 = horizontal split after k rows from top;
  // -k < 0 = vertical split after k cols from the left.
  std::vector<int16_t> split(states, 0);

  for (int h = 1; h <= rows; ++h) {
    for (int w = 1; w <= cols; ++w) {
      for (int r0 = 0; r0 + h <= rows; ++r0) {
        const int r1 = r0 + h - 1;
        for (int c0 = 0; c0 + w <= cols; ++c0) {
          const int c1 = c0 + w - 1;
          const std::size_t idx = tile_pack_detail::index4(rows, cols, r0, r1, c0, c1);
          if (count_in(r0, r1, c0, c1) == 0) {
            dp[idx] = 0.0;
            split[idx] = 0;
            continue;
          }
          double best = cost.blob_cost + cost.cell_cost * static_cast<double>(h) * w;
          int16_t choice = 0;
          for (int k = 1; k < h; ++k) {
            const double cand =
                dp[tile_pack_detail::index4(rows, cols, r0, r0 + k - 1, c0, c1)] +
                dp[tile_pack_detail::index4(rows, cols, r0 + k, r1, c0, c1)];
            if (cand < best) {
              best = cand;
              choice = static_cast<int16_t>(k);
            }
          }
          for (int k = 1; k < w; ++k) {
            const double cand =
                dp[tile_pack_detail::index4(rows, cols, r0, r1, c0, c0 + k - 1)] +
                dp[tile_pack_detail::index4(rows, cols, r0, r1, c0 + k, c1)];
            if (cand < best) {
              best = cand;
              choice = static_cast<int16_t>(-k);
            }
          }
          dp[idx] = best;
          split[idx] = choice;
        }
      }
    }
  }

  // Reconstruct rectangles in row-major order.
  struct frame {
    int r0, r1, c0, c1;
  };
  std::vector<frame> stack;
  stack.push_back(frame{0, rows - 1, 0, cols - 1});
  while (!stack.empty()) {
    const frame f = stack.back();
    stack.pop_back();
    if (count_in(f.r0, f.r1, f.c0, f.c1) == 0) continue;
    const std::size_t idx =
        tile_pack_detail::index4(rows, cols, f.r0, f.r1, f.c0, f.c1);
    const int code = split[idx];
    if (code == 0) {
      rects.push_back(tile_pack_rect{f.r0, f.c0, f.r1, f.c1});
    } else if (code > 0) {
      // Push bottom first so top is emitted first (row-major order).
      stack.push_back(frame{f.r0 + code, f.r1, f.c0, f.c1});
      stack.push_back(frame{f.r0, f.r0 + code - 1, f.c0, f.c1});
    } else {
      const int k = -code;
      stack.push_back(frame{f.r0, f.r1, f.c0 + k, f.c1});
      stack.push_back(frame{f.r0, f.r1, f.c0, f.c0 + k - 1});
    }
  }

  if (cost_out) *cost_out = dp[tile_pack_detail::index4(rows, cols, 0, rows - 1, 0, cols - 1)];
  if (rects_out) *rects_out = rects;
  return rects;
}

}  // namespace molink
