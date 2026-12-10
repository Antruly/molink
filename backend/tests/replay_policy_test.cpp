#include <cstdio>
#include <string>

#include "capture/replay_policy.h"

namespace {
int failures = 0;
int checks = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void test_normal_replay() {
  using molink::choose_replay_action;
  using molink::replay_action;
  expect(choose_replay_action(60, 1000000, true) == replay_action::replay,
         "exact frame and age limits are still replayable");
  expect(choose_replay_action(12, 800000, true) == replay_action::replay,
         "small recent backlog is replayed");
}

void test_slow_client_skips() {
  using molink::choose_replay_action;
  using molink::replay_action;
  expect(choose_replay_action(61, 100000, true) ==
             replay_action::skip_to_latest,
         "initialized client skips when backlog exceeds frame limit");
  expect(choose_replay_action(10, 1000001, true) ==
             replay_action::skip_to_latest,
         "initialized client skips when oldest frame exceeds age limit");
}

void test_new_client_requests_keyframe() {
  using molink::choose_replay_action;
  using molink::replay_action;
  expect(choose_replay_action(61, 0, false) ==
             replay_action::request_keyframe,
         "client without a base image requests a keyframe");
  expect(choose_replay_action(1, 1000001, false) ==
             replay_action::request_keyframe,
         "old pending frame cannot bootstrap a new client");
}

void test_push_backlog_window() {
  using molink::viewer_backlog_beyond_window;
  constexpr int window = 3;
  // One or two pictures behind is normal push operation: replay them.
  expect(!viewer_backlog_beyond_window(window, true, true, 1),
         "one pending picture is replayed");
  expect(!viewer_backlog_beyond_window(window, true, true, 3),
         "a backlog exactly at the window is still replayed");
  // Past the window the viewer cannot paint them before the next arrives.
  expect(viewer_backlog_beyond_window(window, true, true, 4),
         "a backlog past the window is skipped");
  expect(viewer_backlog_beyond_window(window, true, true, 46),
         "a 1 fps viewer on a 30 fps capture is far past the window");
  // Pull sessions keep their request/answer semantics.
  expect(!viewer_backlog_beyond_window(window, false, true, 46),
         "pull sessions are not skipped by the push rule");
  // A viewer that never acknowledged (old client) is not held back.
  expect(!viewer_backlog_beyond_window(window, true, false, 46),
         "a viewer without frame_ack keeps the old behaviour");
  expect(!viewer_backlog_beyond_window(0, true, true, 46),
         "a zero window disables the rule");
}

void test_ack_bookkeeping() {
  using molink::viewer_note_sent;
  using molink::viewer_prune_acked;
  std::deque<int64_t> sent;
  // A 30 fps capture under a 5 fps push: the sequences are far apart, but only
  // the pictures really sent are outstanding.
  viewer_note_sent(sent, 10);
  viewer_note_sent(sent, 16);
  viewer_note_sent(sent, 23);
  expect(sent.size() == 3, "only pictures put on the wire are counted");
  viewer_prune_acked(sent, 10);
  expect(sent.size() == 2 && sent.front() == 16,
         "painting the oldest picture drops it");
  viewer_prune_acked(sent, 17);
  expect(sent.size() == 1 && sent.front() == 23,
         "an acknowledgement covers everything older");
  viewer_prune_acked(sent, 23);
  expect(sent.empty(), "painting everything empties the list");
  viewer_prune_acked(sent, 4096);
  expect(sent.empty(), "an acknowledgement past the list is harmless");
  for (int i = 0; i < 1000; ++i) viewer_note_sent(sent, i);
  expect(sent.size() == 256,
         "a viewer that never acknowledges cannot grow the list past its cap");
}
/// The send window: a viewer that still holds a full window of unpainted
/// pictures gets no new one, and a stale acknowledgement releases it.
void test_window_holds_send() {
  using molink::viewer_window_holds_send;
  constexpr int window = 3;
  constexpr uint64_t stale = 3000;
  constexpr uint64_t now = 100000;
  // Inside the window: keep sending.
  expect(!viewer_window_holds_send(0, true, now - 10, now, stale, window),
         "an idle viewer is never held back");
  expect(!viewer_window_holds_send(2, true, now - 10, now, stale, window),
         "two unpainted pictures are inside the window");
  // At the window: hold.
  expect(viewer_window_holds_send(3, true, now - 10, now, stale, window),
         "a full window stops the next send");
  expect(viewer_window_holds_send(9, true, now - 10, now, stale, window),
         "a deeper backlog is held too");
  // The hold only applies to viewers that acknowledge at all.
  expect(!viewer_window_holds_send(9, false, now - 10, now, stale, window),
         "a viewer without frame_ack keeps the old behaviour");
  // A viewer that stopped acknowledging must not lose video forever.
  expect(!viewer_window_holds_send(9, true, 0, now, stale, window),
         "a viewer that never acknowledged is not held");
  expect(viewer_window_holds_send(9, true, now - stale, now, stale, window),
         "an acknowledgement exactly at the stale limit still counts");
  expect(!viewer_window_holds_send(9, true, now - stale - 1, now, stale,
                                   window),
         "a stale acknowledgement releases the send");
  expect(!viewer_window_holds_send(9, true, now + 1, now, stale, window),
         "an acknowledgement from the future is not trusted");
  expect(!viewer_window_holds_send(9, true, now - 10, now, stale, 0),
         "a zero window disables the rule");
}

}  // namespace

int main() {
  test_normal_replay();
  test_slow_client_skips();
  test_new_client_requests_keyframe();
  test_push_backlog_window();
  test_ack_bookkeeping();
  test_window_holds_send();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
