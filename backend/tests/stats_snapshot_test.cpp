// Host statistics snapshot: derived rates, drop percentage, freshness and the
// channel vocabulary. No sockets, no JSON library, no platform code.
#include <cstdio>
#include <string>
#include <vector>

#include "stats_snapshot.h"

namespace {

using namespace molink;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_near(double actual, double wanted, const char* description) {
  ++checks;
  const double delta = actual - wanted;
  if (delta <= 0.0001 && delta >= -0.0001) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s (got %.4f, want %.4f)\n", description,
               actual, wanted);
}

pipeline_snapshot window_of(uint64_t captured, uint64_t sent, uint64_t dropped,
                            uint64_t window_us, double kbps) {
  pipeline_snapshot window;
  window.captured = captured;
  window.encoded = captured;
  window.sent = sent;
  window.dropped = dropped;
  window.queue_depth = 2;
  window.window_us = window_us;
  window.kbps = kbps;
  window.age_p95_us = 48000;
  window.encode_p95_us = 2200;
  return window;
}

session_stats_input viewer(uint32_t id, uint64_t stats_ms, double fps,
                           double rtt_ms) {
  session_stats_input input;
  input.id = id;
  input.intent = "desktop";
  input.client = "browser";
  input.authenticated = true;
  input.channels = protocol::channel_bit(protocol::session_channel::video) |
                   protocol::channel_bit(protocol::session_channel::input);
  input.frames_sent = 900;
  input.viewer_fps = fps;
  input.rtt_ms = rtt_ms;
  input.viewer_stats_ms = stats_ms;
  return input;
}

void test_rates_use_the_window_and_round_to_one_decimal() {
  const host_stats_snapshot s = summarize(
      window_of(120, 118, 0, 2000000, 4321.56), {}, true, 60, 5000);
  expect(s.window_ms == 2000, "window is reported in whole milliseconds");
  expect_near(s.capture_fps, 60.0, "120 frames over 2 s is 60 fps");
  expect_near(s.send_fps, 59.0, "118 sent frames over 2 s is 59 fps");
  expect_near(s.kbps, 4321.6, "kbps keeps one decimal, like the log");
  expect(s.target_fps == 60, "target fps is passed through");
  expect(s.frames_captured == 120 && s.frames_sent == 118,
         "raw counters are copied, not recomputed");
  expect(s.age_p95_ms == 48, "age p95 converts microseconds to milliseconds");
  expect(s.encode_p95_us == 2200, "encode p95 stays in microseconds");

  // A partial window (a few hundred ms) still reports a rate, not a count.
  const host_stats_snapshot partial = summarize(
      window_of(20, 20, 0, 333333, 0.0), {}, true, 30, 5000);
  expect_near(partial.capture_fps, 60.0,
              "a sub-second window is still extrapolated to fps");
  expect(partial.window_ms == 333, "millisecond conversion truncates");
}

void test_drop_percent_is_of_capture_attempts() {
  const host_stats_snapshot s =
      summarize(window_of(297, 297, 3, 2000000, 0.0), {}, true, 60, 5000);
  expect_near(s.drop_percent, 1.0, "3 drops out of 300 attempts is 1.0%");

  const host_stats_snapshot tiny =
      summarize(window_of(299, 299, 1, 2000000, 0.0), {}, true, 60, 5000);
  expect_near(tiny.drop_percent, 0.3, "one drop in 300 rounds to 0.3%");

  const host_stats_snapshot idle =
      summarize(window_of(0, 0, 0, 2000000, 0.0), {}, true, 60, 5000);
  expect_near(idle.drop_percent, 0.0, "an idle window has no drop rate");
  expect_near(idle.capture_fps, 0.0, "an idle window has no capture rate");
}

void test_host_channels_follow_the_terminal_switch() {
  const uint32_t all = host_channel_mask(true);
  expect(all == protocol::kHostChannels,
         "terminal on serves every host channel");
  expect(protocol::channel_list_string(all) ==
             "video,audio,input,clipboard,files,chat,terminal",
         "the channel list names all seven channels in order");

  const uint32_t without_terminal = host_channel_mask(false);
  expect(protocol::channel_enabled(without_terminal,
                                   protocol::session_channel::terminal) ==
             false,
         "terminal off drops only the terminal bit");
  expect(protocol::channel_enabled(without_terminal,
                                   protocol::session_channel::video),
         "video stays when only the terminal is off");
  expect(protocol::channel_list_string(without_terminal) ==
             "video,audio,input,clipboard,files,chat",
         "the advertised list never names a refused channel");

  const host_stats_snapshot s =
      summarize(window_of(0, 0, 0, 1000000, 0.0), {}, false, 30, 5000);
  expect(s.host_channels == without_terminal,
         "the snapshot carries the same mask as the helper");
  expect(s.host_channel_names == "video,audio,input,clipboard,files,chat",
         "the snapshot carries the same list as the helper");
}

void test_viewer_numbers_expire() {
  // now = 10 000 ms, report from 1 s ago: on screen.
  const std::vector<session_stats_input> fresh = {viewer(7, 9000, 59.44, 12.26)};
  const host_stats_snapshot s =
      summarize(window_of(0, 0, 0, 2000000, 0.0), fresh, true, 60, 10000);
  expect(s.sessions.size() == 1, "one row per session");
  const session_stats_row& row = s.sessions.front();
  expect(row.id == 7, "the session id is carried");
  expect(row.authenticated, "an authenticated session says so");
  expect(row.channel_names == "video,input",
         "the row names exactly the channels it may use");
  expect(row.frames_sent == 900, "frames sent is copied");
  expect(row.viewer_fresh, "a 1 s old report is fresh");
  expect_near(row.viewer_fps, 59.4, "viewer fps rounds to one decimal");
  expect_near(row.rtt_ms, 12.3, "viewer RTT rounds to one decimal");

  // Exactly at the TTL boundary is still fresh; one millisecond past is not.
  const host_stats_snapshot edge = summarize(
      window_of(0, 0, 0, 2000000, 0.0),
      {viewer(8, 10000 - kViewerStatsTtlMs, 30.0, 20.0)}, true, 60, 10000);
  expect(edge.sessions.front().viewer_fresh, "the boundary is inside the TTL");

  const host_stats_snapshot stale = summarize(
      window_of(0, 0, 0, 2000000, 0.0),
      {viewer(9, 10000 - kViewerStatsTtlMs - 1, 30.0, 20.0)}, true, 60, 10000);
  const session_stats_row& stale_row = stale.sessions.front();
  expect(stale_row.viewer_fresh == false, "an expired report is not fresh");
  expect_near(stale_row.viewer_fps, 0.0,
              "expired viewer fps is zeroed, never shown stale");
  expect_near(stale_row.rtt_ms, 0.0, "expired RTT is zeroed");

  // A report stamped in the future (clock skew, or 0 = never reported) is
  // treated as absent rather than as "just now".
  const host_stats_snapshot ahead = summarize(
      window_of(0, 0, 0, 2000000, 0.0), {viewer(10, 11000, 30.0, 20.0)}, true,
      60, 10000);
  expect(ahead.sessions.front().viewer_fresh == false,
         "a future stamp is not fresh");
  const host_stats_snapshot never = summarize(
      window_of(0, 0, 0, 2000000, 0.0), {viewer(11, 0, 30.0, 20.0)}, true, 60,
      10000);
  expect(never.sessions.front().viewer_fresh == false,
         "0 means the viewer never reported");

  // Negative viewer numbers are clamped, not echoed.
  const host_stats_snapshot clamped = summarize(
      window_of(0, 0, 0, 2000000, 0.0),
      {viewer(12, 10000, -5.0, -1.0)}, true, 60, 10000);
  expect_near(clamped.sessions.front().viewer_fps, 0.0,
              "a negative fps never reaches the panel");
  expect_near(clamped.sessions.front().rtt_ms, 0.0,
              "a negative RTT never reaches the panel");
}

void test_no_sessions_is_an_empty_list() {
  const host_stats_snapshot s =
      summarize(window_of(0, 0, 0, 2000000, 0.0), {}, true, 0, 1000);
  expect(s.sessions.empty(), "no sessions means an empty array");
  expect(s.target_fps == 0, "a missing target fps stays 0");
}

}  // namespace

int main() {
  test_rates_use_the_window_and_round_to_one_decimal();
  test_drop_percent_is_of_capture_attempts();
  test_host_channels_follow_the_terminal_switch();
  test_viewer_numbers_expire();
  test_no_sessions_is_an_empty_list();

  std::printf("%d checks, %d failures\n", checks, failures);
  if (failures == 0) std::printf("host stats snapshot: ok\n");
  return failures == 0 ? 0 : 1;
}
