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
  // A viewer painting a third of what it is sent, with drops, halves the
  // clock -- once per second at most.
  clock.note_viewer(20.0, 5, 1000);
  expect(clock.fps() == 30, "a slow viewer halves the clock");
  clock.note_viewer(5.0, 5, 1200);
  expect(clock.fps() == 30, "feedback inside the same second is ignored");
  clock.note_viewer(10.0, 2, 2100);
  expect(clock.fps() == 15, "a second slow sample halves it again");
  // Halving goes below the encoder's 5 fps floor: a viewer painting once a
  // second was being sent five pictures a second it could not draw, and paid
  // for every one of them (issue #500).
  clock.note_viewer(1.0, 1, 3200);
  expect(clock.fps() == 7, "a 1 fps viewer pulls the clock below 15");
  clock.note_viewer(1.0, 1, 4300);
  expect(clock.fps() == 3, "and keeps pulling it down each second");
  clock.note_viewer(1.0, 1, 5400);
  expect(clock.fps() == molink::video_push_clock::kMinViewerFps,
         "the viewer floor is one frame a second, not five");
}

void test_viewer_recovery() {
  molink::video_push_clock clock(60);
  clock.due(0);
  clock.note_viewer(10.0, 3, 1000);
  clock.note_viewer(5.0, 3, 2000);
  expect(clock.fps() == 15, "two slow samples leave the clock at a quarter");
  // One step up is a quarter of the rate in force, not of the ceiling: a
  // viewer that paints once a second must not be handed eight frames because
  // the capture happens to run at 30.
  clock.note_viewer(14.0, 0, 3000);
  expect(clock.fps() == 18, "recovery steps up by a quarter of the clock");
  clock.note_viewer(20.0, 0, 4000);
  expect(clock.fps() == 22, "and again on the next good second");
  int seconds = 4000;
  while (clock.fps() < 60 && seconds < 30000) {
    seconds += 1000;
    clock.note_viewer(60.0, 0, static_cast<uint64_t>(seconds));
  }
  expect(clock.fps() == 60, "steady good seconds reach the capture rate");
  clock.note_viewer(60.0, 0, 40000);
  expect(clock.fps() == 60, "the ceiling holds");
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

/// Frame acknowledgements: a viewer that leaves a full window unpainted lowers
/// the clock, and a viewer that catches up gets it back one step at a time.
void test_ack_window_halves_and_recovers() {
  molink::video_push_clock clock(30);
  expect(clock.fps() == 30, "ack: the clock starts at the capture rate");
  clock.note_inflight(2, 1000);
  expect(clock.fps() == 30 && !clock.ack_limited(),
         "ack: two frames in flight are inside the window");
  clock.note_inflight(molink::video_push_clock::kAckWindowFrames, 1100);
  expect(clock.fps() == 15, "ack: a full window halves the rate");
  expect(clock.ack_limited(), "ack: the cap is reported");
  // Still full a moment later: the same episode must not halve again.
  clock.note_inflight(molink::video_push_clock::kAckWindowFrames, 1200);
  expect(clock.fps() == 15, "ack: a second sample inside the step is ignored");
  clock.note_inflight(molink::video_push_clock::kAckWindowFrames, 2100);
  expect(clock.fps() == 7, "ack: a full window for another second halves again");
  // Painted everything, but only one quiet tick: no recovery yet.
  clock.note_inflight(0, 2200);
  expect(clock.fps() == 7, "ack: one quiet tick does not recover");
  clock.note_inflight(0, 3100);
  expect(clock.fps() == 8, "ack: a quiet second recovers one step in place");
  clock.note_inflight(0, 3600);
  expect(clock.fps() == 8, "ack: recovery is one step per second");
  clock.note_inflight(0, 4100);
  expect(clock.fps() == 10, "ack: the second quiet second climbs again");
  uint64_t ms = 4100;
  while (clock.fps() < 30 && ms < 60000) {
    ms += 1000;
    clock.note_inflight(0, ms);
  }
  expect(clock.fps() == 30, "ack: the clock returns to the capture rate");
  expect(!clock.ack_limited(), "ack: the cap clears once the rate is back");
}

/// The cap steps down once a second, not once per frame, and a new capture
/// ceiling cannot raise the rate while the window is still full.
void test_ack_window_steps_at_most_once_a_second() {
  molink::video_push_clock clock(60);
  clock.note_inflight(5, 1000);
  expect(clock.fps() == 30, "ack step: the first full window halves 60");
  clock.note_inflight(5, 1100);
  clock.note_inflight(5, 1999);
  expect(clock.fps() == 30, "ack step: no extra halving inside the second");
  clock.note_inflight(5, 2000);
  expect(clock.fps() == 15, "ack step: the next second halves again");
  clock.set_target_fps(120);
  expect(clock.fps() == 15, "ack step: a new ceiling keeps the ack cap");
  expect(clock.target_fps() == 120, "ack step: the ceiling itself is stored");
  clock.note_inflight(5, 3000);
  expect(clock.fps() == 7, "ack step: the floor is approached step by step");
  clock.set_target_fps(8);
  expect(clock.fps() == 7, "ack step: a lower ceiling still applies");
}

}  // namespace

int main() {
  test_cadence();
  test_target_changes();
  test_viewer_backpressure();
  test_viewer_recovery();
  test_drops_only_without_paint_loss();
  test_tile_pressure_halves_and_recovers_with_hysteresis();
  test_ack_window_halves_and_recovers();
  test_ack_window_steps_at_most_once_a_second();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
