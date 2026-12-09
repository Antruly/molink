// The per-session drop trend behind /api/stats: window pruning and the
// frames-per-minute arithmetic. Pure data, no clock and no registry, so it
// runs wherever the core builds.
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "stats/drop_rate.h"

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

void expect_rate(const std::vector<molink::drop_sample>& samples,
                 uint64_t now_ms, uint32_t expected, const char* what) {
  const std::optional<uint32_t> rate =
      molink::drop_rate_per_min(samples, now_ms);
  ++g_checks;
  if (!rate || *rate != expected) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s (got %s)\n", what,
                 rate ? std::to_string(*rate).c_str() : "nothing");
  }
}

void expect_no_rate(const std::vector<molink::drop_sample>& samples,
                    uint64_t now_ms, const char* what) {
  ++g_checks;
  if (molink::drop_rate_per_min(samples, now_ms).has_value()) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s (got a rate)\n", what);
  }
}

void test_window_pruning() {
  std::vector<molink::drop_sample> samples{
      {1, 1000}, {2, 9000}, {3, 12'000}};
  molink::record_drop_sample(samples, {4, 15'000}, 10'000);
  expect(samples.size() == 3, "readings outside the window are dropped");
  expect(samples.front().drops == 2 && samples.back().drops == 4,
         "the surviving readings are the newest three");
}

void test_single_reading_is_not_a_rate() {
  expect_no_rate({}, 1000, "no readings is no rate");
  expect_no_rate({{10, 5000}}, 5000, "one reading is no rate");
}

void test_short_span_is_not_a_rate() {
  expect_no_rate({{10, 5000}, {12, 5500}}, 5500,
                 "half a second turns one lost frame into a false crisis");
}

void test_rate_is_frames_per_minute() {
  // 4 frames over 10 s = 24 a minute.
  expect_rate({{100, 0}, {104, 10'000}}, 10'000, 24,
              "a rate is frames per minute across the window");
  // 1 frame over 2 s = 30 a minute.
  expect_rate({{0, 1000}, {1, 3000}}, 3000, 30,
              "a shorter span divides by its own length");
  // 1 frame over 3 s = 20 a minute.
  expect_rate({{0, 1000}, {1, 4000}}, 4000, 20,
              "a span that does not divide evenly still rounds to frames");
}

void test_flat_counter_reads_settled() {
  expect_rate({{40, 0}, {40, 8000}}, 8000, 0,
              "a flat counter is zero per minute, not unknown");
}

void test_counter_restart_yields_nothing() {
  expect_no_rate({{40, 0}, {1, 8000}}, 8000,
                 "a counter that went backwards is not a negative rate");
}

void test_stale_newest_reading_yields_nothing() {
  expect_no_rate({{1, 0}, {4, 8000}}, 12'000,
                 "a sampler that stopped must not report an old rate as now");
  // Two seconds stale is still current: the supervisor samples every second.
  expect_rate({{1, 0}, {5, 8000}}, 9000, 30,
              "a reading two seconds old is still current");
}

void test_only_readings_inside_the_window_count() {
  // The 11 s old reading is outside the window; the span that remains is the
  // newest two seconds, so 2 frames over 2 s is 60 a minute.
  expect_rate({{0, 0}, {100, 9000}, {102, 11'000}}, 11'000, 60,
              "readings older than the window do not stretch the span");
}

}  // namespace

int main() {
  test_window_pruning();
  test_single_reading_is_not_a_rate();
  test_short_span_is_not_a_rate();
  test_rate_is_frames_per_minute();
  test_flat_counter_reads_settled();
  test_counter_restart_yields_nothing();
  test_stale_newest_reading_yields_nothing();
  test_only_readings_inside_the_window_count();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
