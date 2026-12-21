#include <cstdio>
#include <initializer_list>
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

void test_skip_to_latest_sends_newest_frame() {
  using molink::plan_skip_to_latest;
  // Tiles are self-contained: skipping the backlog must transmit newest.
  const auto tiles = plan_skip_to_latest(false, false);
  expect(tiles.send_latest && !tiles.request_keyframe,
         "tile skip sends the newest frame immediately, not an empty frame");
  // A stream keyframe is also self-contained and goes out immediately.
  const auto key = plan_skip_to_latest(true, true);
  expect(key.send_latest && !key.request_keyframe,
         "stream skip sends the newest keyframe immediately");
  // A stream delta with its reference chain skipped needs a fresh keyframe,
  // never an empty frame or an old history keyframe.
  const auto delta = plan_skip_to_latest(true, false);
  expect(!delta.send_latest && delta.request_keyframe,
         "stream delta skip asks capture for one fresh keyframe");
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

/// The window follows the paint cadence the host measured (issue #512): a
/// viewer that acknowledges once a second keeps one picture outstanding, a
/// 30 fps viewer keeps the constant three, and an unmeasured viewer is left
/// alone.
void test_ack_window_from_cadence() {
  using molink::viewer_ack_window;
  constexpr int constant = 3;
  expect(viewer_ack_window(0, constant) == constant,
         "an unmeasured cadence keeps the constant window");
  expect(viewer_ack_window(1000, constant) == 1,
         "a 1 fps viewer holds one picture");
  expect(viewer_ack_window(800, constant) == 1,
         "1.25 fps is the slowest cadence that still gets one picture");
  expect(viewer_ack_window(799, constant) == 2,
         "just faster than 1.25 fps gets two pictures");
  expect(viewer_ack_window(500, constant) == 2,
         "a 4 fps viewer holds two pictures");
  expect(viewer_ack_window(400, constant) == 2,
         "2.5 fps still holds two pictures");
  expect(viewer_ack_window(399, constant) == constant,
         "faster than 2.5 fps keeps the full window");
  expect(viewer_ack_window(100, constant) == constant,
         "a 10 fps viewer keeps the full window");
  expect(viewer_ack_window(50, constant) == constant,
         "a 20 fps viewer keeps the full window");
  expect(viewer_ack_window(33, constant) == constant,
         "a 30 fps viewer keeps the full window");
  expect(viewer_ack_window(16, constant) == constant,
         "a faster viewer is still capped at the constant");
  expect(viewer_ack_window(300000, constant) == 1,
         "a viewer that paints once every five minutes holds one picture");
  expect(viewer_ack_window(1000, 0) == 1,
         "a disabled window still admits one picture");
}

void test_window_reference() {
  using molink::viewer_window_reference_ms;
  expect(viewer_window_reference_ms(0, 0, 0) == 0,
         "no ack and nothing sent has no reference");
  expect(viewer_window_reference_ms(0, 5000, 0) == 0,
         "nothing unpainted needs no reference");
  expect(viewer_window_reference_ms(0, 5000, 1) == 5000,
         "before the first ack the first send is the reference");
  expect(viewer_window_reference_ms(9000, 5000, 2) == 9000,
         "a later ack replaces the first send");
}

void test_newest_keyframe() {
  using molink::kReplayMaxFrames;
  using molink::newest_keyframe_seq;
  // The history is a set of sequence numbers; the predicate answers "is this
  // sequence a keyframe still in it".
  const auto in = [](std::initializer_list<uint32_t> keys) {
    return [keys](uint32_t seq) {
      for (const uint32_t key : keys) {
        if (key == seq) return true;
      }
      return false;
    };
  };
  expect(newest_keyframe_seq(10, 20, in({12, 16})) == 16,
         "the newest keyframe wins over an older one");
  expect(newest_keyframe_seq(10, 20, in({10})) == 10,
         "a keyframe at the oldest frame is still usable");
  expect(newest_keyframe_seq(10, 20, in({9})) == -1,
         "a keyframe before the window is not a restart point");
  expect(newest_keyframe_seq(15, 20, in({12})) == -1,
         "a keyframe the viewer already has is not a restart point");
  expect(newest_keyframe_seq(21, 20, in({20})) == -1,
         "an empty window has no keyframe");
  expect(newest_keyframe_seq(0, kReplayMaxFrames + 30, in({5})) == -1,
         "the search stops at the replay history bound");
  expect(newest_keyframe_seq(0, kReplayMaxFrames + 30,
                             in({kReplayMaxFrames + 1})) ==
             static_cast<int64_t>(kReplayMaxFrames + 1),
         "a keyframe inside the bound is found");
}

/// The queue probe for a viewer without frame acknowledgements: due at the
/// interval, and a probe is held only after its own base latency plus the
/// allowance; a viewer that never answers is left alone.
void test_link_probe() {
  using molink::kLinkProbeIntervalMs;
  using molink::kLinkQueueAllowanceMs;
  using molink::link_probe_due;
  using molink::link_probe_holds_video;
  constexpr uint64_t now = 200000;
  expect(link_probe_due(0, now), "a viewer probed never before is due at once");
  expect(!link_probe_due(now - (kLinkProbeIntervalMs - 1), now),
         "a probe inside the interval waits its turn");
  expect(link_probe_due(now - kLinkProbeIntervalMs, now),
         "a probe exactly at the interval is due");
  expect(!link_probe_due(now + 1, now),
         "a probe stamp from the future is not trusted");

  const double base = 5.0;
  expect(!link_probe_holds_video(0, true, base, now),
         "no outstanding probe never holds");
  expect(!link_probe_holds_video(now - 100, false, base, now),
         "a viewer that never answers is never held");
  expect(!link_probe_holds_video(
             now - static_cast<uint64_t>(base + kLinkQueueAllowanceMs) + 1,
             true, base, now),
         "a probe inside the allowance does not hold");
  expect(link_probe_holds_video(
             now - static_cast<uint64_t>(base + kLinkQueueAllowanceMs), true,
             base, now),
         "an overdue probe holds the next picture");
  expect(!link_probe_holds_video(now + 1, true, base, now),
         "a probe stamp from the future never holds");
  expect(!link_probe_holds_video(
             now - static_cast<uint64_t>(100.0 + kLinkQueueAllowanceMs) + 1,
             true, 100.0, now),
         "a link with a slow base latency gets more room");
  expect(link_probe_holds_video(
             now - static_cast<uint64_t>(100.0 + kLinkQueueAllowanceMs), true,
             100.0, now),
         "the base latency plus the allowance is the limit");
}

}  // namespace

int main() {
  test_normal_replay();
  test_slow_client_skips();
  test_new_client_requests_keyframe();
  test_skip_to_latest_sends_newest_frame();
  test_push_backlog_window();
  test_ack_bookkeeping();
  test_window_holds_send();
  test_ack_window_from_cadence();
  test_window_reference();
  test_link_probe();
  test_newest_keyframe();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
