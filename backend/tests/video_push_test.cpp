// The host-side frame clock: cadence, the viewer feedback that lowers it, and
// the recovery back to the capture rate.
#include <cstdio>

#include "capture/video_push.h"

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

void test_cadence() {
  molink::video_push_clock clock(30);
  expect(clock.interval_ms() == 33, "30 fps is one frame per 33 ms");
  expect(clock.due(1000), "the first tick is always due");
  expect(!clock.due(1010), "a tick inside the interval is not due");
  expect(!clock.due(1032), "one millisecond early is still not due");
  expect(clock.due(1033), "the interval boundary is due");
  expect(clock.due(1100), "an overdue tick fires instead of piling up");
  expect(!clock.due(1110), "the cadence restarts from the frame actually sent");
}

void test_target_changes() {
  molink::video_push_clock clock(60);
  expect(clock.interval_ms() == 16, "60 fps is one frame per 16 ms");
  clock.set_target_fps(10);
  expect(clock.fps() == 10 && clock.interval_ms() == 100,
         "the capture rate sets the clock");
  clock.set_target_fps(1000);
  expect(clock.fps() == 120, "the clock is clamped to its ceiling");
  clock.set_target_fps(0);
  expect(clock.fps() == 5, "the clock is clamped to its floor");
}

void test_viewer_backpressure() {
  molink::video_push_clock clock(60);
  clock.due(0);
  // A viewer painting a third of what it is sent, with drops, lands the clock
  // on the cadence it measured. Halving overshot: half of a 5 fps clock is two
  // pictures a second for a viewer painting four, and the viewer was handed
  // more than it painted on every other second (issue #512).
  clock.note_viewer(20.0, 5, 1000);
  expect(clock.fps() == 20, "a slow viewer lands the clock on its paint rate");
  clock.note_viewer(5.0, 5, 1200);
  expect(clock.fps() == 20, "feedback inside the same second is ignored");
  clock.note_viewer(10.0, 2, 2100);
  expect(clock.fps() == 10, "a slower sample lands again");
  // The floor follows the measured rate, not the encoder's 5 fps: a viewer
  // painting once a second was being sent five pictures it could not draw
  // (issue #500).
  clock.note_viewer(1.0, 1, 3200);
  expect(clock.fps() == molink::video_push_clock::kMinViewerFps,
         "a 1 fps viewer takes the clock to the viewer floor");
  clock.note_viewer(1.0, 1, 4300);
  expect(clock.fps() == molink::video_push_clock::kMinViewerFps,
         "the viewer floor is one frame a second, not five");
}

void test_paint_deadband_holds() {
  molink::video_push_clock clock(30);
  clock.due(0);
  clock.note_viewer(4.0, 3, 1000);
  expect(clock.fps() == 4, "a 4 fps viewer takes the clock to four");
  // Painting within a picture a second of the clock is keeping up: the clock
  // must not climb past the rate the viewer reported and make it pay for
  // pictures it cannot paint (issue #512: 4 fps viewers were sent 5.5).
  clock.note_viewer(4.0, 3, 2000);
  expect(clock.fps() == 4, "painting at the clock holds it");
  clock.note_viewer(5.0, 2, 3000);
  expect(clock.fps() == 4, "one picture of headroom is inside the deadband");
  clock.note_viewer(6.0, 0, 4000);
  expect(clock.fps() > 4, "a faster viewer climbs again");
}

void test_viewer_recovery() {
  molink::video_push_clock clock(60);
  clock.due(0);
  clock.note_viewer(10.0, 3, 1000);
  clock.note_viewer(5.0, 3, 2000);
  expect(clock.fps() == 5, "two slow samples leave the clock on the paint rate");
  // One step up is a quarter of the rate in force, not of the ceiling: a
  // viewer that paints once a second must not be handed eight frames because
  // the capture happens to run at 30.
  clock.note_viewer(14.0, 0, 3000);
  expect(clock.fps() == 6, "recovery steps up by a quarter of the clock");
  clock.note_viewer(20.0, 0, 4000);
  expect(clock.fps() == 7, "and again on the next good second");
  int seconds = 4000;
  while (clock.fps() < 60 && seconds < 30000) {
    seconds += 1000;
    clock.note_viewer(60.0, 0, static_cast<uint64_t>(seconds));
  }
  expect(clock.fps() == 60, "steady good seconds reach the capture rate");
  clock.note_viewer(60.0, 0, 40000);
  expect(clock.fps() == 60, "the ceiling holds");
}

void test_next_viewer_gets_the_capture_rate() {
  molink::video_push_clock clock(30);
  clock.due(0);
  clock.note_viewer(1.0, 1, 1000);
  expect(clock.fps() == 1, "a 1 fps viewer takes the clock to one");
  clock.note_viewer(1.0, 1, 2000);
  expect(clock.fps() == 1, "and holds it while it reports");
  clock.note_no_viewer(2500);
  expect(clock.fps() == 1, "a release inside the same second is ignored");
  clock.note_no_viewer(3000);
  expect(clock.fps() == 30,
         "with no measured viewer the clock returns to the capture rate");
  // A release must not lift a real send backlog: pressure is its own cap.
  clock.note_backpressure(true, 4000);
  expect(clock.fps() == 15, "pressure caps the clock at half the capture rate");
  clock.note_viewer(2.0, 2, 5000);
  expect(clock.fps() == 2, "a slow viewer still lowers the clock under pressure");
  clock.note_no_viewer(6000);
  expect(clock.fps() == 15, "a release keeps the pressure cap");
  clock.note_backpressure(false, 9000);
  expect(clock.fps() == 30, "pressure recovery follows the capture ceiling");
}

void test_drops_only_without_paint_loss() {
  molink::video_push_clock clock(30);
  clock.due(0);
  // Dropped frames with a healthy paint rate are not a reason to slow down:
  // the viewer is skipping what it never needed (static screen, duplicate).
  clock.note_viewer(29.0, 4, 1000);
  expect(clock.fps() == 30, "drops alone do not lower the clock");
  clock.note_viewer(0.0, 4, 2000);
  expect(clock.fps() == 30, "a silent viewer is ignored");
}

void test_tile_pressure_halves_and_recovers_with_hysteresis() {
  molink::video_push_clock clock(10);
  clock.due(0);
  expect(clock.fps() == 10, "tiles start at the capture rate");
  clock.note_backpressure(true, 1000);
  expect(clock.fps() == 5, "a backlog or over-budget deflate halves 10 to 5");
  expect(clock.pressure_limited(), "the clock reports tile pressure");
  // The queue drains, but one quiet tick is not enough: the issue asks for
  // hysteresis so the rate does not flap around the threshold.
  clock.note_backpressure(false, 1500);
  expect(clock.fps() == 5, "pressure is held inside the recovery window");
  clock.note_backpressure(false, 2999);
  expect(clock.fps() == 5, "the window is measured from the last pressure");
  clock.note_backpressure(false, 3000);
  expect(clock.fps() == 10, "no pressure for 2 s restores the tile rate");
  expect(!clock.pressure_limited(), "the clock clears its pressure flag");
  // A target-rate change while pressure is on must not raise the rate.
  clock.note_backpressure(true, 4000);
  expect(clock.fps() == 5, "pressure re-enters immediately");
  clock.set_target_fps(30);
  expect(clock.fps() == 5, "a new capture ceiling keeps the pressure cap");
  clock.note_backpressure(false, 6000);
  expect(clock.fps() == 30, "recovery follows the new ceiling");
}

}  // namespace

int main() {
  test_cadence();
  test_target_changes();
  test_viewer_backpressure();
  test_paint_deadband_holds();
  test_viewer_recovery();
  test_next_viewer_gets_the_capture_rate();
  test_drops_only_without_paint_loss();
  test_tile_pressure_halves_and_recovers_with_hysteresis();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
