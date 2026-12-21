#include <cmath>
#include <cstdio>
#include <cstdint>
#include <random>
#include <vector>

#include "capture/tile_pack_dp.h"

namespace {

int failures = 0;
int checks = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

bool approx(double a, double b, double eps = 1e-9) { return std::fabs(a - b) <= eps; }

using molink::plan_tile_pack;
using molink::tile_pack_cost;
using molink::tile_pack_rect;

struct cover_check {
  bool every_dirty_covered_once = true;
  bool no_empty_rect = true;
  bool disjoint = true;
  bool cost_matches = true;
  int covered_cells = 0;
};

cover_check verify_plan(int rows, int cols, const std::vector<uint8_t>& dirty,
                        const std::vector<tile_pack_rect>& rects, tile_pack_cost cost,
                        double reported_cost) {
  cover_check out;
  std::vector<int> hits(static_cast<std::size_t>(rows) * cols, 0);
  double sum = 0.0;
  for (const auto& r : rects) {
    if (r.row0 < 0 || r.col0 < 0 || r.row1 >= rows || r.col1 >= cols ||
        r.row0 > r.row1 || r.col0 > r.col1) {
      out.no_empty_rect = false;
      continue;
    }
    int inside_dirty = 0;
    for (int y = r.row0; y <= r.row1; ++y) {
      for (int x = r.col0; x <= r.col1; ++x) {
        const std::size_t i = static_cast<std::size_t>(y) * cols + x;
        ++hits[i];
        ++out.covered_cells;
        if (dirty[i]) ++inside_dirty;
      }
    }
    if (inside_dirty == 0) out.no_empty_rect = false;
    sum += cost.blob_cost +
           cost.cell_cost * static_cast<double>((r.row1 - r.row0 + 1) * (r.col1 - r.col0 + 1));
  }
  for (std::size_t i = 0; i < dirty.size(); ++i) {
    if (dirty[i]) {
      if (hits[i] != 1) out.every_dirty_covered_once = false;
    } else if (hits[i] > 0) {
      // Interior holes are allowed, but no cell may be in two rectangles.
    }
    if (hits[i] > 1) out.disjoint = false;
  }
  if (!approx(sum, reported_cost)) out.cost_matches = false;
  return out;
}

// Brute-force minimum cost cover for small grids (<= 12 cells).
// Picks the first uncovered dirty cell and tries every rectangle containing
// it (overlaps allowed; the optimum colouring never needs them in practice).
struct brute_solver {
  int rows = 0;
  int cols = 0;
  tile_pack_cost cost;
  std::vector<double> memo;
  std::vector<uint8_t> seen;

  double solve(uint32_t mask) {
    if (mask == 0) return 0.0;
    if (seen[mask]) return memo[mask];
    seen[mask] = 1;
    int rr = -1, cc = -1;
    for (int i = 0; i < rows * cols; ++i) {
      if (mask & (1u << i)) {
        rr = i / cols;
        cc = i % cols;
        break;
      }
    }
    double best = 1e300;
    for (int r0 = 0; r0 <= rr; ++r0) {
      for (int r1 = rr; r1 < rows; ++r1) {
        for (int c0 = 0; c0 <= cc; ++c0) {
          for (int c1 = cc; c1 < cols; ++c1) {
            uint32_t inside = 0;
            uint32_t cover = 0;
            for (int y = r0; y <= r1; ++y) {
              for (int x = c0; x <= c1; ++x) {
                const uint32_t bit = 1u << (y * cols + x);
                cover |= bit;
                if (mask & bit) inside |= bit;
              }
            }
            (void)inside;
            const double here =
                cost.blob_cost + cost.cell_cost * static_cast<double>((r1 - r0 + 1) * (c1 - c0 + 1));
            const double cand = here + solve(mask & ~cover);
            if (cand < best) best = cand;
          }
        }
      }
    }
    memo[mask] = best;
    return best;
  }

  double run(const std::vector<uint8_t>& dirty) {
    uint32_t mask = 0;
    for (std::size_t i = 0; i < dirty.size(); ++i) {
      if (dirty[i]) mask |= (1u << i);
    }
    const std::size_t n = static_cast<std::size_t>(1) << (rows * cols);
    memo.assign(n, 0.0);
    seen.assign(n, 0);
    return solve(mask);
  }
};

void test_examples() {
  const tile_pack_cost merge_friendly{1.0, 1.0};  // blob 1, cell 1: merging wins
  // 3x3 with 7 dirty cells (two corners clean) -> one 3x3 blob, cost 10.
  std::vector<uint8_t> dirty(9, 1);
  dirty[0] = 0;
  dirty[8] = 0;
  double cost = 0.0;
  auto rects = plan_tile_pack(3, 3, dirty, merge_friendly, nullptr, &cost);
  expect(rects.size() == 1, "3x3 7/9 dirty merges into one 3x3 blob");
  expect(rects.size() == 1 && rects[0].row0 == 0 && rects[0].col0 == 0 &&
             rects[0].row1 == 2 && rects[0].col1 == 2,
         "merged blob spans the whole 3x3 bounding box");
  expect(approx(cost, 1.0 + 9.0), "3x3 merged blob costs blob + 9 cells");
  auto v = verify_plan(3, 3, dirty, rects, merge_friendly, cost);
  expect(v.every_dirty_covered_once && v.no_empty_rect && v.disjoint && v.cost_matches,
         "3x3 plan covers every dirty cell exactly once and cost matches");

  // Expensive cells -> sending single cells is cheaper than the merged box.
  const tile_pack_cost cell_expensive{1.0, 10.0};
  auto rects2 = plan_tile_pack(3, 3, dirty, cell_expensive, nullptr, &cost);
  expect(rects2.size() > 1, "expensive merged cells prefer split rectangles");
  expect(rects2.size() <= 7, "split plan never uses more blobs than single cells");
  auto v2 = verify_plan(3, 3, dirty, rects2, cell_expensive, cost);
  expect(v2.every_dirty_covered_once && v2.no_empty_rect && v2.disjoint && v2.cost_matches,
         "split plan is valid and cost matches");

  // Empty grid and a single dirty cell.
  std::vector<uint8_t> none(15 * 9, 0);
  auto r3 = plan_tile_pack(15, 9, none, merge_friendly, nullptr, &cost);
  expect(r3.empty() && approx(cost, 0.0), "no dirty cells produce no rectangles");
  dirty.assign(15 * 9, 0);
  dirty[14 * 9 + 8] = 1;
  auto r4 = plan_tile_pack(15, 9, dirty, merge_friendly, nullptr, &cost);
  expect(r4.size() == 1 && r4[0].row0 == 14 && r4[0].col0 == 8 && r4[0].row1 == 14 &&
             r4[0].col1 == 8,
         "single dirty cell becomes a single-cell rectangle");
}

void test_random_against_brute() {
  std::mt19937 rng(20261222);
  const tile_pack_cost costs[] = {{1.0, 1.0}, {1.0, 0.25}, {1.0, 4.0}, {0.2, 3.0}};
  for (int iter = 0; iter < 60; ++iter) {
    const int rows = 2 + (iter % 2);
    const int cols = 2 + (iter % 3);
    std::vector<uint8_t> dirty(static_cast<std::size_t>(rows) * cols, 0);
    for (auto& d : dirty) d = (rng() % 100) < 45 ? 1 : 0;
    const tile_pack_cost c = costs[iter % 4];
    double cost = 0.0;
    auto rects = plan_tile_pack(rows, cols, dirty, c, nullptr, &cost);
    auto v = verify_plan(rows, cols, dirty, rects, c, cost);
    expect(v.every_dirty_covered_once && v.no_empty_rect && v.disjoint && v.cost_matches,
           "random small grid plan is a valid cover with matching cost");
    brute_solver b;
    b.rows = rows;
    b.cols = cols;
    b.cost = c;
    const double ref = b.run(dirty);
    expect(approx(cost, ref, 1e-9) || cost <= ref + 1e-9,
           "guillotine DP matches or beats brute-force cover cost");
  }
}

void test_large_grid_shapes() {
  std::mt19937 rng(7);
  // 1080p grid (9x15) and 4K grid (17x30): scattered dirty cells must be
  // covered exactly, cost must never exceed the per-cell plan.
  for (int k = 0; k < 2; ++k) {
    const int rows = k == 0 ? 9 : 17;
    const int cols = k == 0 ? 15 : 30;
    std::vector<uint8_t> dirty(static_cast<std::size_t>(rows) * cols, 0);
    int n = 0;
    for (auto& d : dirty) {
      if ((rng() % 100) < 8) {
        d = 1;
        ++n;
      }
    }
    const tile_pack_cost c{1.0, 1.0};
    double cost = 0.0;
    auto rects = plan_tile_pack(rows, cols, dirty, c, nullptr, &cost);
    auto v = verify_plan(rows, cols, dirty, rects, c, cost);
    expect(v.every_dirty_covered_once && v.no_empty_rect && v.disjoint && v.cost_matches,
           "large grid scattered plan covers every dirty cell once");
    expect(cost <= static_cast<double>(n) * (c.blob_cost + c.cell_cost) + 1e-9,
           "large grid plan is never worse than sending single cells");
    expect(rects.size() <= static_cast<std::size_t>(n) || n == 0,
           "large grid plan uses no more blobs than dirty cells");
  }
}

}  // namespace

int main() {
  test_examples();
  test_random_against_brute();
  test_large_grid_shapes();
  if (failures) {
    std::fprintf(stderr, "%d/%d checks failed\n", failures, checks);
    return 1;
  }
  std::printf("tile_pack_dp_test: %d checks passed\n", checks);
  return 0;
}
