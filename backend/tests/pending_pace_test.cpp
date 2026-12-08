// Pending-poll pacing: idle 1000 ms, 250 ms for a minute after a session
// ends, then back to idle. Header-only, so this needs no other translation
// unit.
#include <cstdio>

#include "p2p/pending_pace.h"

namespace {

using molink::pending_pace;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void test_idle_before_any_close() {
  pending_pace pace;
  expect(pace.interval_ms(0) == pending_pace::kIdleIntervalMs,
         "a fresh host polls at the idle interval");
  expect(pace.interval_ms(123456789) == pending_pace::kIdleIntervalMs,
         "no close yet, still idle much later");
}

void test_close_opens_a_one_minute_window() {
  pending_pace pace;
  pace.note_session_closed(5000);
  expect(pace.interval_ms(5000) == pending_pace::kFastIntervalMs,
         "the close itself is inside the fast window");
  expect(pace.interval_ms(5001) == pending_pace::kFastIntervalMs,
         "the millisecond after the close is fast");
  expect(pace.interval_ms(60000) == pending_pace::kFastIntervalMs,
         "still fast near the end of the window");
  expect(pace.interval_ms(64999) == pending_pace::kFastIntervalMs,
         "fast until the last millisecond of the 60 s window");
  expect(pace.interval_ms(65000) == pending_pace::kIdleIntervalMs,
         "the window closes exactly 60 s after the close");
  expect(pace.interval_ms(70000) == pending_pace::kIdleIntervalMs,
         "idle again after the window");
}

void test_a_second_close_extends_the_window() {
  pending_pace pace;
  pace.note_session_closed(5000);
  pace.note_session_closed(30000);
  expect(pace.interval_ms(60000) == pending_pace::kFastIntervalMs,
         "the second close restarts the window, not just the first");
  expect(pace.interval_ms(90000) == pending_pace::kIdleIntervalMs,
         "the extended window still ends one minute after the last close");
}

void test_wake_runs_on_every_close() {
  pending_pace pace;
  int wakes = 0;
  pace.set_wake([&wakes] { ++wakes; });
  pace.note_session_closed(10);
  expect(wakes == 1, "the poller is woken by the first close");
  pace.note_session_closed(20);
  expect(wakes == 2, "the poller is woken by every close");
  expect(pace.interval_ms(20) == pending_pace::kFastIntervalMs,
         "the woken poller sees the fast interval");
}

}  // namespace

int main() {
  test_idle_before_any_close();
  test_close_opens_a_one_minute_window();
  test_a_second_close_extends_the_window();
  test_wake_runs_on_every_close();
  std::printf("pending_pace: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
