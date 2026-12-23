// Tile-repair packing must match the Web's optimal guillotine DP: blob cost
// 1, cell cost 1, no rectangle-count cap, and no request at all for a static
// screen.
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

#include "tile_repair.h"

namespace {

int failures = 0;
int checks = 0;

using molink::native::tile_repair::cell_is_stale;
using molink::native::tile_repair::pack_plan;
using molink::native::tile_repair::plan_stale_cells;
using molink::native::tile_repair::tile_rect;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void test_three_by_three_seven_cells() {
  // 3x3 with the top-middle and bottom-middle cells fresh leaves 7 stale
  // cells. The full 3x3 blob ties the best split (cost 10), and the planner
  // keeps the single blob like the Web's `planTilePack`.
  const int cols = 3;
  const int rows = 3;
  // row0 [1,0,1], row1 [1,1,1], row2 [1,0,1].
  std::vector<uint8_t> stale(9, 0);
  stale[0] = 1;
  stale[2] = 1;
  stale[3] = 1;
  stale[4] = 1;
  stale[5] = 1;
  stale[6] = 1;
  stale[8] = 1;
  const pack_plan plan = plan_stale_cells(cols, rows, stale, 128);
  expect(plan.cells == 7, "7 stale cells counted");
  expect(plan.rects.size() == 1, "7 of 3x3 cells merge into one rectangle");
  if (plan.rects.size() == 1) {
    const tile_rect& r = plan.rects[0];
    expect(r.x == 0 && r.y == 0 && r.w == 3 * 128 && r.h == 3 * 128,
           "the merged rectangle covers the whole 3x3 grid");
  }
  expect(plan.cost == 10.0, "one blob plus nine cells costs 10");
}

void test_empty_and_invalid() {
  std::vector<uint8_t> empty(9 * 5, 0);
  const pack_plan none = plan_stale_cells(9, 5, empty, 128);
  expect(none.rects.empty(), "no stale cell plans no rectangle");
  expect(none.cells == 0, "no stale cell counts zero");
  expect(none.cost == 0.0, "no stale cell costs zero");

  std::vector<uint8_t> stale(4, 1);
  expect(plan_stale_cells(0, 2, stale).rects.empty(),
         "zero columns plans nothing");
  expect(plan_stale_cells(2, 0, stale).rects.empty(),
         "zero rows plans nothing");
  expect(plan_stale_cells(2, 2, std::vector<uint8_t>(3, 1)).rects.empty(),
         "mismatched grid size plans nothing");
  expect(plan_stale_cells(2, 2, stale, 0).rects.empty(),
         "non-positive cell size plans nothing");
}

void test_stale_threshold() {
  const uint64_t applied = 5'000'000ULL;
  expect(!cell_is_stale(applied, applied),
         "equal timestamps are fresh");
  expect(!cell_is_stale(applied + 1'000'000ULL, applied),
         "exactly one second is still fresh");
  expect(cell_is_stale(applied + 1'000'001ULL, applied),
         "more than one second is stale");
  expect(!cell_is_stale(0, 0), "zero host timestamp is fresh");
  expect(cell_is_stale(1'000'001ULL, 0),
         "a host cell newer than applied by over a second is stale");
}

void test_no_64_rect_cap() {
  // A 31x25 grid with stale cells every third row and column: 99 isolated
  // stale cells. Merging any two would drag in at least two fresh cells and
  // cost more than two single-cell requests, so the optimal plan is 99
  // rectangles. The old 64-rectangle cap would have dropped 35 of them.
  const int cols = 31;
  const int rows = 25;
  std::vector<uint8_t> stale(static_cast<std::size_t>(cols) * rows, 0);
  int cell_count = 0;
  for (int r = 0; r < rows; r += 3) {
    for (int c = 0; c < cols; c += 3) {
      stale[static_cast<std::size_t>(r) * cols + c] = 1;
      ++cell_count;
    }
  }
  expect(cell_count == 99, "isolated grid has 99 stale cells");
  const pack_plan plan = plan_stale_cells(cols, rows, stale, 128);
  expect(plan.cells == cell_count, "all stale cells counted");
  expect(plan.rects.size() == static_cast<std::size_t>(cell_count),
         "every stale cell is requested; nothing is capped at 64");
  expect(plan.cost == 2.0 * cell_count,
         "isolated cells cannot beat the per-cell cost");
}

void test_full_screen_loss() {
  // A whole 1080p grid lost: one rectangle, not 135 patches.
  const int cols = 15;
  const int rows = 9;
  std::vector<uint8_t> stale(static_cast<std::size_t>(cols) * rows, 1);
  const pack_plan plan = plan_stale_cells(cols, rows, stale, 128);
  expect(plan.rects.size() == 1, "full loss merges into one rectangle");
  if (plan.rects.size() == 1) {
    const tile_rect& r = plan.rects[0];
    expect(r.x == 0 && r.y == 0 && r.w == cols * 128 && r.h == rows * 128,
           "full-screen rectangle spans the grid");
  }
  expect(plan.cells == cols * rows, "every grid cell counted");
}

void test_adjacent_pair() {
  std::vector<uint8_t> stale = {1, 1, 0, 0};
  const pack_plan plan = plan_stale_cells(2, 2, stale, 128);
  expect(plan.rects.size() == 1, "two adjacent cells merge");
  if (plan.rects.size() == 1) {
    const tile_rect& r = plan.rects[0];
    expect(r.x == 0 && r.y == 0 && r.w == 256 && r.h == 128,
           "adjacent horizontal pair is one 2x1 rectangle");
  }
  expect(plan.cost == 3.0, "one blob plus two cells costs 3");
}

void verify_plan(int cols, int rows, int cell,
                 const std::vector<uint8_t>& stale,
                 const pack_plan& plan) {
  int stale_cells = 0;
  for (const uint8_t v : stale) {
    if (v) ++stale_cells;
  }
  expect(plan.cells == stale_cells, "plan counts every stale cell");
  if (plan.rects.empty()) {
    expect(stale_cells == 0, "only an empty grid may have no rectangles");
    return;
  }
  std::vector<int> covered(static_cast<std::size_t>(cols) * rows, 0);
  int covered_area = 0;
  for (const tile_rect& rect : plan.rects) {
    expect(rect.w > 0 && rect.h > 0, "rectangles have positive size");
    expect(rect.x >= 0 && rect.y >= 0, "rectangles start inside the grid");
    expect(rect.x % cell == 0 && rect.y % cell == 0,
           "rectangle origin aligns to the cell grid");
    expect(rect.w % cell == 0 && rect.h % cell == 0,
           "rectangle size aligns to the cell grid");
    expect(rect.x + rect.w <= cols * cell &&
               rect.y + rect.h <= rows * cell,
           "rectangle stays inside the screen");
    const int c0 = rect.x / cell;
    const int r0 = rect.y / cell;
    const int c1 = c0 + rect.w / cell;
    const int r1 = r0 + rect.h / cell;
    for (int r = r0; r < r1; ++r) {
      for (int c = c0; c < c1; ++c) {
        ++covered[static_cast<std::size_t>(r) * cols + c];
        ++covered_area;
      }
    }
  }
  bool single_cover = true;
  bool stale_cover = true;
  for (int r = 0; r < rows; ++r) {
    for (int c = 0; c < cols; ++c) {
      const int count = covered[static_cast<std::size_t>(r) * cols + c];
      if (count > 1) single_cover = false;
      if (stale[static_cast<std::size_t>(r) * cols + c] && count != 1) {
        stale_cover = false;
      }
    }
  }
  expect(single_cover, "rectangles never overlap");
  expect(stale_cover, "every stale cell is covered exactly once");
  expect(plan.cost == static_cast<double>(plan.rects.size() + covered_area),
         "reported cost matches blobs plus covered cells");
  expect(plan.cost <= 2.0 * stale_cells,
         "plan is no worse than one blob per stale cell");
}

void test_random_grids() {
  std::mt19937 rng(20260401u);
  for (int rows = 1; rows <= 9; ++rows) {
    for (int cols = 1; cols <= 9; ++cols) {
      for (int trial = 0; trial < 4; ++trial) {
        std::vector<uint8_t> stale(
            static_cast<std::size_t>(cols) * rows, 0);
        std::uniform_int_distribution<int> chance(0, 100);
        const int density = chance(rng);
        for (uint8_t& cell : stale) {
          if (chance(rng) < density) cell = 1;
        }
        const int cell_size = (trial % 2 == 0) ? 128 : 64;
        const pack_plan plan =
            plan_stale_cells(cols, rows, stale, cell_size);
        verify_plan(cols, rows, cell_size, stale, plan);
      }
    }
  }
}

}  // namespace

int main() {
  test_three_by_three_seven_cells();
  test_empty_and_invalid();
  test_stale_threshold();
  test_no_64_rect_cap();
  test_full_screen_loss();
  test_adjacent_pair();
  test_random_grids();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
