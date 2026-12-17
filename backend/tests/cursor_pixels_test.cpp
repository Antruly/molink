// Premultiplied BGRA -> non-premultiplied RGBA conversion tests. No framework:
// this is the executable specification for the cursor pixel path shared by the
// Windows DIB and the macOS CGBitmapContext.
#include <cstdio>
#include <string>
#include <vector>

#include "capture/cursor_pixels.h"
#include "capture/remote_cursor_gate.h"

namespace {

using molink::blank_cursor_shape;
using molink::cursor_shape_serial;
using molink::remote_cursor_gate;
using molink::rgba_from_premultiplied_bgra;

int g_failures = 0;
int g_checks = 0;

void expect(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  }
}

void expect_pixel(const std::vector<uint8_t>& rgba, int width, int x, int y,
                  uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                  const std::string& what) {
  const std::size_t index =
      (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
       static_cast<std::size_t>(x)) * 4u;
  const bool ok = rgba.size() > index + 3 && rgba[index + 0] == r &&
                  rgba[index + 1] == g && rgba[index + 2] == b &&
                  rgba[index + 3] == a;
  if (!ok) {
    std::fprintf(stderr,
                 "FAIL: %s (got %u,%u,%u,%u want %u,%u,%u,%u)\n", what.c_str(),
                 static_cast<unsigned>(rgba[index + 0]),
                 static_cast<unsigned>(rgba[index + 1]),
                 static_cast<unsigned>(rgba[index + 2]),
                 static_cast<unsigned>(rgba[index + 3]),
                 static_cast<unsigned>(r), static_cast<unsigned>(g),
                 static_cast<unsigned>(b), static_cast<unsigned>(a));
  }
  ++g_checks;
  if (!ok) ++g_failures;
}

void test_opaque_and_translucent() {
  // 2x2 premultiplied BGRA: opaque red, fully transparent, half-alpha white,
  // opaque blue. Half-alpha white arrives as (128,128,128,128) and has to come
  // back as 255,255,255,128 -- the page blends it over the frame itself.
  const uint8_t pixels[] = {
      0, 0, 255, 255,      // B,G,R,A = opaque red
      0, 0, 0, 0,          // fully transparent
      128, 128, 128, 128,  // premultiplied 50% white
      255, 0, 0, 255,      // opaque blue
  };
  std::vector<uint8_t> rgba;
  expect(rgba_from_premultiplied_bgra(pixels, 2, 2, 8, rgba),
         "2x2 conversion returns true");
  expect(rgba.size() == 16, "2x2 conversion produces width*height*4 bytes");
  expect_pixel(rgba, 2, 0, 0, 255, 0, 0, 255, "opaque red stays red");
  expect_pixel(rgba, 2, 1, 0, 0, 0, 0, 0, "transparent pixel stays clear");
  expect_pixel(rgba, 2, 0, 1, 255, 255, 255, 128, "half-alpha white unpremultiplies");
  expect_pixel(rgba, 2, 1, 1, 0, 0, 255, 255, "opaque blue stays blue");
}

void test_row_padding_is_not_read() {
  // Cursors are often 16 or 32 pixels wide, where a DWORD-aligned row has no
  // padding, but Windows DIBs are also built from odd widths. Poison the pad
  // bytes: reading them would show up as wrong pixels in the row above.
  constexpr std::size_t kStride = 12;  // 1 pixel row + 8 pad bytes
  std::vector<uint8_t> pixels = {
      10, 20, 30, 255, 0xee, 0xee, 0xee, 0xee, 0xee, 0xee, 0xee, 0xee,
      40, 50, 60, 255, 0xee, 0xee, 0xee, 0xee, 0xee, 0xee, 0xee, 0xee,
  };
  std::vector<uint8_t> rgba;
  expect(rgba_from_premultiplied_bgra(pixels.data(), 1, 2, kStride, rgba),
         "padded stride converts");
  expect_pixel(rgba, 1, 0, 0, 30, 20, 10, 255, "first padded row keeps its pixel");
  expect_pixel(rgba, 1, 0, 1, 60, 50, 40, 255, "second padded row keeps its pixel");
}

void test_rejects_bad_geometry() {
  std::vector<uint8_t> rgba;
  const uint8_t pixel[4] = {0, 0, 0, 255};
  expect(!rgba_from_premultiplied_bgra(nullptr, 1, 1, 4, rgba),
         "null bitmap is refused");
  expect(!rgba_from_premultiplied_bgra(pixel, 0, 1, 4, rgba),
         "zero width is refused");
  expect(!rgba_from_premultiplied_bgra(pixel, 1, -1, 4, rgba),
         "negative height is refused");
  expect(!rgba_from_premultiplied_bgra(pixel, 2, 1, 4, rgba),
         "stride shorter than one row is refused");
}

void test_serial_tracks_the_painted_shape() {
  const std::vector<uint8_t> first = {1, 2, 3, 255, 4, 5, 6, 255};
  std::vector<uint8_t> second = first;
  const uint32_t base =
      cursor_shape_serial(first.data(), first.size(), 2, 1, 0, 0);
  expect(base != 0, "serial is never zero");
  expect(cursor_shape_serial(first.data(), first.size(), 2, 1, 0, 0) == base,
         "identical shapes hash identically");

  second[0] = 9;
  expect(cursor_shape_serial(second.data(), second.size(), 2, 1, 0, 0) != base,
         "a changed pixel changes the serial");

  second = first;
  expect(cursor_shape_serial(second.data(), second.size(), 2, 1, 1, 0) != base,
         "a changed hotspot changes the serial");
  expect(cursor_shape_serial(second.data(), second.size(), 2, 1, 0, 0) !=
             cursor_shape_serial(second.data(), second.size(), 2, 1, 0, 1),
         "hotspot x and y are not interchangeable");
  expect(cursor_shape_serial(first.data(), first.size(), 1, 2, 0, 0) != base,
         "a changed size changes the serial");
}

void test_remote_cursor_gate() {
  // Off from startup: the capture loop must not sample the OS pointer and has
  // nothing to clear, so update_cursor()/set_cursor() produce no snapshot.
  remote_cursor_gate off(false);
  expect(!off.should_poll(), "disabled gate does not poll the pointer");
  expect(!off.take_clear_needed(), "disabled gate with nothing published sends nothing");

  // Enabling starts producing snapshots; the viewer sees the remote cursor.
  off.set_enabled(true);
  expect(off.should_poll(), "enabled gate polls the pointer");
  expect(!off.take_clear_needed(), "enabled gate never asks for a hide");
  off.note_published();  // what update_cursor() does when it emits a snapshot

  // Turning it off mid-session stops polling and asks for exactly one hidden
  // snapshot so the viewer drops the cursor it was already painting.
  off.set_enabled(false);
  expect(!off.should_poll(), "turning the gate off stops polling");
  expect(off.take_clear_needed(), "disabling after a publish hides the cursor once");
  expect(!off.take_clear_needed(), "the hide is emitted only once");

  // Disabling without a prior publish must not inject a stray hide.
  remote_cursor_gate never(false);
  never.set_enabled(true);
  never.set_enabled(false);
  expect(!never.take_clear_needed(), "never-published cursor needs no hide");

  // Re-enabling after a hide resumes polling and can hide again later.
  off.set_enabled(true);
  expect(off.should_poll(), "re-enabled gate polls again");
  off.note_published();
  off.set_enabled(false);
  expect(off.take_clear_needed(), "a second off toggle hides the new cursor");
}

void test_blank_cursor_shape() {
  // Windows hides the OS cursor (CURSOR_SHOWING off) while a page holds a
  // pointer lock. The snapshot must still count as visible to the session
  // layer so cursor-position keeps flowing: one transparent pixel, a stable
  // non-zero serial, and no hotspot.
  uint16_t width = 0;
  uint16_t height = 0;
  uint16_t hotspot_x = 99;
  uint16_t hotspot_y = 99;
  std::vector<uint8_t> rgba;
  const uint32_t serial =
      blank_cursor_shape(width, height, hotspot_x, hotspot_y, rgba);
  expect(width == 1 && height == 1, "blank cursor is 1x1");
  expect(hotspot_x == 0 && hotspot_y == 0, "blank cursor has no hotspot offset");
  expect(rgba.size() == 4, "blank cursor carries one RGBA pixel");
  expect(rgba.size() == 4 && rgba[0] == 0 && rgba[1] == 0 && rgba[2] == 0 &&
             rgba[3] == 0,
         "blank cursor pixel is fully transparent");
  expect(serial != 0, "blank cursor serial is non-zero");
  expect(serial == cursor_shape_serial(rgba.data(), rgba.size(), 1, 1, 0, 0),
         "blank cursor serial matches its shape");
  uint16_t w2 = 0;
  uint16_t h2 = 0;
  uint16_t hx2 = 0;
  uint16_t hy2 = 0;
  std::vector<uint8_t> rgba2;
  expect(blank_cursor_shape(w2, h2, hx2, hy2, rgba2) == serial,
         "blank cursor serial is stable across polls");
}

}  // namespace

int main() {
  test_opaque_and_translucent();
  test_row_padding_is_not_read();
  test_rejects_bad_geometry();
  test_serial_tracks_the_painted_shape();
  test_remote_cursor_gate();
  test_blank_cursor_shape();

  if (g_failures != 0) {
    std::fprintf(stderr, "%d of %d cursor pixel checks failed\n", g_failures,
                 g_checks);
    return 1;
  }
  std::printf("%d cursor pixel checks passed\n", g_checks);
  return 0;
}
