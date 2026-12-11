// NSCursor -> cursor_snapshot runtime smoke test.
//
// The macOS core build proves this file compiles; this is the only place the
// host's cursor path talks to AppKit. It runs on the macOS runner, which may
// have no window server: without one AppKit has no cursor image and the test
// reports a skip (77) with the reason instead of failing, because a headless
// session is an environment fact, not a broken code path. On a real desktop
// the same code has to produce a non-empty shape.
#include <cmath>
#include <cstdio>

#include "capture/macos_cursor.h"

namespace {

int check(bool ok, const char* what) {
  if (!ok) std::fprintf(stderr, "FAIL: %s\n", what);
  return ok ? 0 : 1;
}

}  // namespace

int main() {
  molink::cursor_snapshot shape;
  if (!molink::macos_cursor_shape(shape)) {
    std::fprintf(stderr,
                 "SKIP: AppKit reported no cursor image (headless session?)\n");
    return 77;
  }

  int failures = 0;
  failures += check(shape.width > 0 && shape.height > 0,
                    "cursor shape has a non-zero size");
  failures += check(shape.rgba.size() ==
                        static_cast<std::size_t>(shape.width) * shape.height * 4,
                    "rgba buffer matches width*height*4");
  failures += check(shape.hotspot_x < shape.width && shape.hotspot_y < shape.height,
                    "hotspot lies inside the bitmap");
  failures += check(shape.serial != 0, "serial is not zero");

  bool any_alpha = false;
  for (std::size_t i = 3; i < shape.rgba.size(); i += 4) {
    if (shape.rgba[i] != 0) {
      any_alpha = true;
      break;
    }
  }
  failures += check(any_alpha, "cursor bitmap has at least one visible pixel");

  molink::cursor_snapshot again;
  failures += check(molink::macos_cursor_shape(again),
                    "second read of the same cursor succeeds");
  failures += check(again.serial == shape.serial,
                    "an unchanged cursor keeps its serial");
  failures += check(again.width == shape.width && again.height == shape.height,
                    "an unchanged cursor keeps its size");

  double x = 0;
  double y = 0;
  if (molink::macos_pointer_location(x, y)) {
    std::printf("pointer at %.1f,%.1f (global points)\n", x, y);
    failures += check(std::isfinite(x) && std::isfinite(y),
                      "pointer location is finite");
  } else {
    std::printf("pointer location unavailable in this session\n");
  }

  std::printf("cursor %ux%u hotspot %u,%u serial %u\n", shape.width, shape.height,
              shape.hotspot_x, shape.hotspot_y, shape.serial);
  if (failures != 0) {
    std::fprintf(stderr, "%d cursor checks failed\n", failures);
    return 1;
  }
  std::printf("cursor checks passed\n");
  return 0;
}
