// The per-viewer wire bitrate behind /api/stats: window folding, rounding and
// staleness. Pure data, so it runs wherever the core builds; the wrapper at
// the end covers the lock the send path and the stats route share.
#include <cstdint>
#include <cstdio>
#include <string>

#include "stats/stream_rate.h"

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

void expect_rate(uint32_t got, uint32_t want, const char* what) {
  ++g_checks;
  if (got != want) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s (got %u, want %u)\n", what, got, want);
  }
}

void test_window_arithmetic() {
  molink::byte_rate_window w;
  expect_rate(molink::fold_byte_rate(w, 1000, 0), 0,
              "nothing is published before the first window closes");
  expect(molink::byte_rate_kbps(w, 500) == 0,
         "a half-open window has no rate to report");

  molink::fold_byte_rate(w, 1000, 1000);
  // 1000 bytes at 0 s, 1000 at 1 s, 2000 at 2 s = 4000 bytes in 2000 ms.
  expect_rate(molink::fold_byte_rate(w, 2000, 2000), 16,
              "a closed two-second window publishes bits per second");
  expect(w.closed_ms == 2000, "closing records the publish time");
  expect(molink::byte_rate_kbps(w, 2000) == 16,
         "the just-closed window is reported immediately");

  // The byte that closes a window belongs to it: the next window holds the
  // 500 bytes folded at 3 s plus the 500 that closes it at 4 s.
  expect_rate(molink::fold_byte_rate(w, 500, 3000), 16,
              "folding inside the new window keeps the last published rate");
  expect_rate(molink::fold_byte_rate(w, 500, 4000), 4,
              "the closing byte counts toward the window it closes");
}

void test_rounding() {
  molink::byte_rate_window w;
  molink::fold_byte_rate(w, 1500, 100);
  expect_rate(molink::fold_byte_rate(w, 0, 2100), 6,
              "1500 bytes over 2000 ms is 6 kbps, not 5");
}

void test_stale_window() {
  molink::byte_rate_window w;
  molink::fold_byte_rate(w, 1000, 0);
  molink::fold_byte_rate(w, 1000, 2000);
  expect_rate(molink::byte_rate_kbps(w, 2000 + molink::kWireRateStaleMs), 8,
              "a window inside the stale bound is still current");
  expect_rate(molink::byte_rate_kbps(w, 2001 + molink::kWireRateStaleMs), 0,
              "a window past the stale bound reads as zero");
}

void test_idle_and_backwards_clocks() {
  molink::byte_rate_window w;
  expect_rate(molink::byte_rate_kbps(w, 5000), 0,
              "a window that never closed reads as zero");
  // A clock that went backwards must restart the window, not produce a huge
  // rate from a negative span.
  molink::fold_byte_rate(w, 1000, 5000);
  expect_rate(molink::fold_byte_rate(w, 100, 4000), 0,
              "a backwards clock restarts the window instead of dividing");
  expect(w.started_ms == 4000, "the restarted window begins at the new clock");
  expect_rate(molink::fold_byte_rate(w, 300, 6000), 2,
              "after a restart the normal span arithmetic resumes");
}

void test_thread_safe_wrapper() {
  molink::byte_rate_state state;
  expect(!molink::read_byte_rate(state, 2000).has_value(),
         "no reading exists before a window closes");
  molink::note_byte_rate(state, 1000, 0);
  molink::note_byte_rate(state, 3000, 2000);
  const std::optional<uint32_t> reading = molink::read_byte_rate(state, 2000);
  expect(reading.has_value() && *reading == 16,
         "the wrapper publishes 4000 bytes over two seconds as 16 kbps");
  const std::optional<uint32_t> stale =
      molink::read_byte_rate(state, 2000 + molink::kWireRateStaleMs + 1);
  expect(stale.has_value() && *stale == 0,
         "a stopped stream still answers, with zero");
}

}  // namespace

int main() {
  test_window_arithmetic();
  test_rounding();
  test_stale_window();
  test_idle_and_backwards_clocks();
  test_thread_safe_wrapper();
  std::printf("stream_rate: %d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
