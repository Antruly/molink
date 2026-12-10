// A translation unit that includes <windows.h> before a header sees `min` and
// `max` as function-like macros, so an unparenthesised `std::min(...)` inside
// that header is rejected by MSVC (C2589). api.cpp includes video_push.h after
// its Windows headers, which is how that reached the Windows job.
//
// This unit reproduces the include order on every platform: the build fails
// here -- next to the header -- instead of only in the Windows job, and the
// assertions below then exercise the code through those macros.

#include <algorithm>
#include <cstdint>
#include <cstdio>

#define min(a, b) (((a) < (b)) ? (a) : (b))
#define max(a, b) (((a) > (b)) ? (a) : (b))

#include "capture/video_push.h"

namespace {

int failures = 0;

void expect(bool ok, const char* what) {
  if (!ok) {
    std::printf("FAIL %s\n", what);
    ++failures;
  }
}

}  // namespace

int main() {
  molink::video_push_clock clock(30);
  clock.set_target_fps(10);
  expect(clock.fps() == 10, "set_target_fps applied");
  expect(clock.interval_ms() == 100, "interval at 10 fps is 100 ms");

  // A viewer painting well below the clock lands it on the measured rate
  // through the same code the macros wrap.
  clock.note_viewer(0.5, 2, 1000);
  expect(clock.fps() == 1, "slow viewer lands on its paint rate");
  expect(clock.interval_ms() == 1000, "interval at 1 fps is 1000 ms");

  clock.note_backpressure(true, 2000);
  expect(clock.pressure_limited(), "backpressure limits the clock");
  expect(clock.fps() == 5, "pressure cap holds at half the ceiling");

  if (failures == 0) std::printf("video push include order: all checks passed\n");
  return failures == 0 ? 0 : 1;
}
