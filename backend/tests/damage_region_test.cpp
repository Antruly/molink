// Damage rectangles: the union the watch hands to the capture loop, the clip
// against the screen, the threshold that decides between a partial read and a
// shared-memory full read, and the copy that drops a patch into the frame.
#include <cstdint>
#include <cstdio>
#include <vector>

#include "platform/damage_region.h"

namespace {

int g_failures = 0;
int g_checks = 0;

void expect(bool ok, const char* what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

void test_empty() {
  molink::damage_rect none;
  expect(none.empty(), "a default rect is empty");
  expect(none.area() == 0, "an empty rect has zero area");
  expect(!molink::damage_rect{0, 0, 1, 1}.empty(),
         "a one-pixel rect is not empty");
  expect(molink::damage_rect{0, 0, 0, 40}.empty(),
         "zero width is empty even with a height");
}

void test_merge() {
  using molink::damage_rect;
  using molink::merge_damage;
  damage_rect acc;
  acc = merge_damage(acc, damage_rect{10, 20, 30, 40});
  expect(acc.x == 10 && acc.y == 20 && acc.width == 30 && acc.height == 40,
         "merging into an empty accumulator copies the rect");

  acc = merge_damage(acc, damage_rect{100, 5, 10, 10});
  expect(acc.x == 10 && acc.y == 5 && acc.width == 100 && acc.height == 55,
         "several events turn into the rectangle that covers all of them");

  // A contained rect must not grow the union.
  const damage_rect outer{0, 0, 100, 100};
  const damage_rect grown = merge_damage(outer, damage_rect{10, 10, 5, 5});
  expect(grown.x == 0 && grown.y == 0 && grown.width == 100 &&
             grown.height == 100,
         "a rect inside the union leaves it alone");

  const damage_rect untouched = merge_damage(outer, damage_rect{});
  expect(untouched.x == 0 && untouched.width == 100,
         "merging an empty event changes nothing");
}

void test_clamp() {
  using molink::clamp_damage;
  using molink::damage_rect;
  const damage_rect screen{0, 0, 1920, 1080};

  const damage_rect inside = clamp_damage(damage_rect{100, 100, 50, 50},
                                          screen.width, screen.height);
  expect(inside.x == 100 && inside.width == 50, "a rect on screen is unchanged");

  const damage_rect over = clamp_damage(damage_rect{1900, 1070, 100, 100},
                                        screen.width, screen.height);
  expect(over.x == 1900 && over.y == 1070 && over.width == 20 &&
             over.height == 10,
         "a rect crossing the corner is clipped to the screen");

  const damage_rect off = clamp_damage(damage_rect{2000, 0, 10, 10},
                                       screen.width, screen.height);
  expect(off.empty(), "a rect entirely off screen clips to nothing");

  const damage_rect negative = clamp_damage(damage_rect{-20, -20, 40, 40},
                                            screen.width, screen.height);
  expect(negative.x == 0 && negative.y == 0 && negative.width == 20 &&
             negative.height == 20,
         "a negative origin is clipped at zero");

  expect(clamp_damage(damage_rect{0, 0, 10, 10}, 0, 0).empty(),
         "a screen with no pixels clips everything away");

  // The capture frame holds one monitor while damage arrives in root
  // coordinates, so a change on the second monitor must clip away rather than
  // be read from the wrong place.
  expect(clamp_damage(damage_rect{2200, 300, 100, 100}, 1920, 1080).empty(),
         "a change on another monitor clips away");
}

void test_threshold() {
  using molink::damage_rect;
  using molink::partial_grab_worthwhile;
  const int sw = 1920;
  const int sh = 1080;

  expect(partial_grab_worthwhile(damage_rect{0, 0, 64, 64}, sw, sh),
         "a cursor-sized change is worth a partial read");
  expect(partial_grab_worthwhile(damage_rect{0, 0, 960, 270}, sw, sh),
         "exactly an eighth of the screen is still worth it");
  expect(!partial_grab_worthwhile(damage_rect{0, 0, 961, 270}, sw, sh),
         "past an eighth of the screen the full read wins");
  expect(!partial_grab_worthwhile(damage_rect{}, sw, sh),
         "an empty region never asks for a partial read");
  expect(!partial_grab_worthwhile(damage_rect{0, 0, 10, 10}, 0, 0),
         "no screen means no partial read");
}

void test_tile_scan() {
  using molink::damage_rect;
  using molink::tiles_overlapping;
  using molink::total_tiles;
  const int sw = 1920;
  const int sh = 1080;
  const int tile = 128;

  expect(total_tiles(sw, sh, tile) == 15 * 9,
         "1920x1080 at 128 px tiles is 15x9 tiles");
  // A 160x100 change at (100,100) touches columns 0..2 and rows 0..1: the
  // same set build_changed_tiles() looks at with this rectangle as its limit.
  expect(tiles_overlapping(damage_rect{100, 100, 160, 100}, sw, sh, tile) == 6,
         "a 160x100 change overlaps six tiles");
  expect(tiles_overlapping(damage_rect{0, 0, 1, 1}, sw, sh, tile) == 1,
         "a one-pixel change overlaps one tile");
  expect(tiles_overlapping(damage_rect{0, 0, sw, sh}, sw, sh, tile) ==
             static_cast<uint32_t>(15 * 9),
         "a full-screen change overlaps every tile");
  expect(tiles_overlapping(damage_rect{sw - 1, sh - 1, 1, 1}, sw, sh, tile) ==
             1,
         "the last pixel is still inside one tile");
  expect(tiles_overlapping(damage_rect{sw, 0, 64, 64}, sw, sh, tile) == 0,
         "a rectangle outside the screen overlaps nothing");
  expect(tiles_overlapping(damage_rect{0, 0, 0, 0}, sw, sh, tile) == 0,
         "an empty rectangle overlaps nothing");
  expect(tiles_overlapping(damage_rect{-300, -300, 100, 100}, sw, sh, tile) ==
             0,
         "a rectangle entirely off the top left overlaps nothing");
  expect(tiles_overlapping(damage_rect{-10, -10, 20, 20}, sw, sh, tile) == 1,
         "the visible corner of a straddling rectangle overlaps one tile");
  expect(tiles_overlapping(damage_rect{0, 0, 129, 1}, sw, sh, tile) == 2,
         "a rectangle one pixel past a tile edge overlaps two tiles");
  expect(total_tiles(0, sh, tile) == 0,
         "a zero-width screen has no tiles");
  expect(tiles_overlapping(damage_rect{0, 0, 8, 8}, sw, sh, 0) == 0,
         "no tile size means no tiles");
}

std::vector<uint8_t> solid(int width, int height, uint8_t value) {
  std::vector<uint8_t> pixels(static_cast<std::size_t>(width) * height * 4);
  for (std::size_t i = 0; i < pixels.size(); ++i) {
    pixels[i] = static_cast<uint8_t>(value + (i % 4));
  }
  return pixels;
}

void test_compose() {
  using molink::compose_damage;
  using molink::damage_rect;
  const int fw = 10;
  const int fh = 8;
  std::vector<uint8_t> frame = solid(fw, fh, 10);
  const std::vector<uint8_t> before = frame;

  const damage_rect r{3, 2, 4, 3};
  std::vector<uint8_t> patch =
      solid(r.width, r.height, static_cast<uint8_t>(200));
  compose_damage(frame.data(), fw, fh, patch.data(), r);

  bool rows_ok = true;
  for (int y = 0; y < fh; ++y) {
    for (int x = 0; x < fw; ++x) {
      const bool in = x >= r.x && x < r.x + r.width && y >= r.y &&
                      y < r.y + r.height;
      const std::size_t dst = (static_cast<std::size_t>(y) * fw + x) * 4;
      uint8_t want[4];
      if (in) {
        const std::size_t src = (static_cast<std::size_t>(y - r.y) * r.width +
                                 (x - r.x)) *
                                4;
        for (int c = 0; c < 4; ++c) want[c] = patch[src + c];
      } else {
        for (int c = 0; c < 4; ++c) want[c] = before[dst + c];
      }
      for (int c = 0; c < 4; ++c) {
        if (frame[dst + c] != want[c]) rows_ok = false;
      }
    }
  }
  expect(rows_ok, "compose writes the patch in place and leaves the rest");

  // A patch that would run past the frame must be truncated, not crash.
  std::vector<uint8_t> clipped = solid(fw, fh, 0);
  const damage_rect edge{8, 6, 4, 4};
  const std::vector<uint8_t> edge_patch =
      solid(edge.width, edge.height, static_cast<uint8_t>(90));
  compose_damage(clipped.data(), fw, fh, edge_patch.data(), edge);
  expect(clipped.size() == static_cast<std::size_t>(fw) * fh * 4,
         "an oversized patch does not resize the frame");

  compose_damage(nullptr, fw, fh, patch.data(), r);
  compose_damage(frame.data(), fw, fh, nullptr, r);
  expect(true, "null buffers are ignored");
}

}  // namespace

int main() {
  test_empty();
  test_merge();
  test_clamp();
  test_threshold();
  test_tile_scan();
  test_compose();
  std::printf("damage_region: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
