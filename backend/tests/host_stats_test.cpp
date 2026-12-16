// The host stats view: the arithmetic the panels read, and the channel set
// reduction. Pure data, so it runs on every platform without a display.
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "protocol/channel_set.h"
#include "stats/host_stats.h"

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

bool near(double actual, double expected) {
  return std::fabs(actual - expected) < 1e-6;
}

void test_rates_over_a_window() {
  molink::host_stats_input input;
  input.uptime_ms = 123456;
  input.sessions = 3;
  input.authenticated_sessions = 2;
  input.pipeline.window_us = 2000000;  // two seconds
  input.pipeline.captured = 120;
  input.pipeline.encoded = 118;
  input.pipeline.sent = 300;
  input.pipeline.dropped = 7;
  input.pipeline.bytes = 2500000;
  input.pipeline.queue_depth = 4;
  input.pipeline.age_p95_us = 21000;
  input.pipeline.grab_p95_us = 20000;
  input.pipeline.encode_p95_us = 9000;
  input.pipeline.since_frame_us = 4200000;
  input.pipeline.since_read_us = 800000;
  input.pipeline.kbps = 10000.0;

  const molink::host_stats stats = molink::summarise(input);
  expect(stats.uptime_ms == 123456, "uptime is passed through");
  expect(stats.sessions == 3 && stats.authenticated_sessions == 2,
         "session counts are passed through");
  expect(stats.measured, "a finished window counts as measured");
  expect(near(stats.capture_fps, 60.0), "60 captures over 2 s is 60 fps");
  expect(near(stats.encode_fps, 59.0), "118 encodes over 2 s is 59 fps");
  expect(near(stats.kbps, 10000.0), "kbps is taken from the window");
  // 7 skipped out of 118 encoded + 7 skipped.
  expect(near(stats.drop_ratio, 7.0 / 125.0),
         "drop ratio is skipped over produced frames");
  expect(stats.captured == 120 && stats.encoded == 118 && stats.sent == 300,
         "raw counters stay visible next to the rates");
  expect(stats.dropped == 7 && stats.bytes == 2500000,
         "dropped frames and bytes are reported");
  expect(stats.queue_depth == 4, "queue depth is reported");
  expect(stats.age_p95_us == 21000 && stats.encode_p95_us == 9000,
         "both p95 latencies are reported");
  // Ages are µs on the wire and ms in the summary, rounded down.
  expect(stats.since_frame_ms == 4200 && stats.since_read_ms == 800,
         "frame and read ages are reported in whole milliseconds");
}

void test_empty_window() {
  molink::host_stats_input input;
  input.uptime_ms = 10;
  input.pipeline.window_us = 0;
  const molink::host_stats stats = molink::summarise(input);
  expect(!stats.measured, "a zero-length window is not measured");
  expect(near(stats.capture_fps, 0.0) && near(stats.encode_fps, 0.0),
         "an unmeasured window reports no frame rate");
  expect(near(stats.drop_ratio, 0.0), "nothing produced means no drop ratio");
}

void test_nothing_produced_still_counts_time() {
  molink::host_stats_input input;
  input.pipeline.window_us = 2000000;
  const molink::host_stats stats = molink::summarise(input);
  expect(stats.measured, "an idle but timed window is measured");
  expect(near(stats.capture_fps, 0.0), "an idle window captures nothing");
  expect(near(stats.drop_ratio, 0.0), "dividing by zero produces no ratio");
}

void test_channel_mask() {
  const molink::channel_state all =
      molink::channel_state_from_mask(molink::protocol::kHostChannels);
  expect(all.video && all.audio && all.input && all.clipboard && all.files &&
             all.chat && all.terminal,
         "the host channel set lights every channel");

  // A files-only viewer: video must stay off so the panel does not claim a
  // picture it never receives.
  const uint32_t files_only =
      molink::protocol::channel_bit(molink::protocol::session_channel::files);
  const molink::channel_state files = molink::channel_state_from_mask(files_only);
  expect(files.files && !files.video && !files.audio && !files.terminal,
         "a files-only mask reports exactly one channel");

  const molink::channel_state none = molink::channel_state_from_mask(0);
  expect(!none.video && !none.audio && !none.input && !none.clipboard &&
             !none.files && !none.chat && !none.terminal,
         "an empty mask lights no channel");
}

}  // namespace

void test_resident_set_passes_through() {
  molink::host_stats_input input;
  input.rss_bytes = 123ull * 1024ull * 1024ull;
  input.rss_peak_bytes = 456ull * 1024ull * 1024ull;
  const molink::host_stats stats = molink::summarise(input);
  expect(stats.rss_bytes == 123ull * 1024ull * 1024ull,
         "resident set is passed through unchanged");
  expect(stats.rss_peak_bytes == 456ull * 1024ull * 1024ull,
         "peak resident set is passed through unchanged");

  molink::host_stats_input unknown;
  const molink::host_stats blank = molink::summarise(unknown);
  expect(blank.rss_bytes == 0,
         "a platform without a reading stays 0 instead of guessing");
  expect(blank.rss_peak_bytes == 0,
         "a platform without a peak reading stays 0 instead of guessing");
}

void test_cpu_passes_through() {
  molink::host_stats_input input;
  input.cpu_percent = 137.5;
  input.cpu_measured = true;
  const molink::host_stats stats = molink::summarise(input);
  expect(stats.cpu_measured, "a measured CPU share stays measured");
  expect(stats.cpu_percent == 137.5,
         "a multi-core CPU share is passed through unchanged");

  molink::host_stats_input unknown;
  const molink::host_stats blank = molink::summarise(unknown);
  expect(!blank.cpu_measured && blank.cpu_percent == 0.0,
         "an unsampled CPU share reports not measured, not 0%");
}

int main() {
  test_rates_over_a_window();
  test_empty_window();
  test_nothing_produced_still_counts_time();
  test_channel_mask();
  test_resident_set_passes_through();
  test_cpu_passes_through();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
