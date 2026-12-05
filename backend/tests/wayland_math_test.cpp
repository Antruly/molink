// The Wayland backends share a few pure mappings: protocol buttons to evdev,
// normalized pointer positions to stream pixels, and X11 keycodes to evdev
// keycodes. Each one has a wrong-but-plausible alternative that would ship as
// "the pointer is off by one pixel" or "every key is shifted", so pin them.

#include <cmath>
#include <cstdio>
#include <string>

#include "wayland/wayland_math.h"

namespace {

int failures = 0;

void expect(bool condition, const std::string& message) {
  if (condition) return;
  std::fprintf(stderr, "FAIL: %s\n", message.c_str());
  ++failures;
}

void expect_near(double actual, double expected, const std::string& message) {
  expect(std::fabs(actual - expected) < 1e-9,
         message + " (got " + std::to_string(actual) + ", want " +
             std::to_string(expected) + ")");
}

void test_button_mapping() {
  using molink::wayland::evdev_button_code;
  expect(evdev_button_code(1) == 272, "left is BTN_LEFT");
  expect(evdev_button_code(2) == 274, "middle is BTN_MIDDLE");
  expect(evdev_button_code(3) == 273, "right is BTN_RIGHT");
  expect(evdev_button_code(4) == 275, "back is BTN_SIDE");
  expect(evdev_button_code(5) == 276, "forward is BTN_EXTRA");
  expect(evdev_button_code(0) == 0, "button 0 has no evdev code");
  expect(evdev_button_code(6) == 0, "an unknown button is rejected");
}

void test_absolute_axis() {
  using molink::wayland::absolute_axis;
  expect_near(absolute_axis(0.0, 1920), 0.0, "left edge is 0");
  expect_near(absolute_axis(1.0, 1920), 1919.0, "right edge stays in range");
  expect_near(absolute_axis(0.5, 1920), 959.5, "midpoint scales linearly");
  expect_near(absolute_axis(-3.0, 1920), 0.0, "negative input clamps");
  expect_near(absolute_axis(9.0, 1920), 1919.0, "over-one input clamps");
  expect_near(absolute_axis(0.7, 1), 0.0, "a one-pixel axis has one position");
  expect_near(absolute_axis(0.7, 0), 0.0, "an empty axis is not a division");
}

void test_pixel_order() {
  using molink::wayland::to_bgra;
  // BGRx: slot 0 is blue. A red pixel (B=0, G=0, R=255) keeps R in slot 2.
  expect(to_bgra(0, 0, 255, 0xff, false).r == 255,
         "BGRx red keeps red in slot 2");
  expect(to_bgra(0, 0, 255, 0xff, false).b == 0,
         "BGRx red has no blue");
  // RGBx: slot 0 is red; it must move to slot 2.
  expect(to_bgra(255, 0, 0, 0xff, true).r == 255,
         "RGBx red moves red to slot 2");
  expect(to_bgra(255, 0, 0, 0xff, true).b == 0,
         "RGBx red has no blue");
  // And the same for blue, so a swap cannot pass both directions.
  expect(to_bgra(255, 0, 0, 0xff, false).b == 255, "BGRx blue stays blue");
  expect(to_bgra(0, 0, 255, 0xff, true).b == 255, "RGBx blue moves to slot 0");
  expect(to_bgra(1, 2, 3, 0xee, true).a == 0xee, "alpha is preserved");
}

void test_keycode_translation() {
  using molink::wayland::x11_to_evdev_keycode;
  // X keycode 38 is KEY_A (30) on the fixed evdev keymap.
  expect(x11_to_evdev_keycode(38) == 30, "X keycode 38 is evdev KEY_A");
  expect(x11_to_evdev_keycode(9) == 1, "X keycode 9 is evdev KEY_ESC");
  expect(x11_to_evdev_keycode(8) == 0, "keycode 8 has no evdev key");
  expect(x11_to_evdev_keycode(0) == 0, "zero is not a key");
}

}  // namespace

int main() {
  test_button_mapping();
  test_absolute_axis();
  test_pixel_order();
  test_keycode_translation();
  if (failures == 0) {
    std::printf("wayland_math: all checks passed\n");
    return 0;
  }
  return 1;
}
