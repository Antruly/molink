// The `relay timing` line is the only place the reconnect budget's split is
// visible in a host log, so its shape is fixed and tested here.
#include <cstdio>
#include <string>

#include "p2p/relay_timing.h"

namespace {

int g_failures = 0;

void expect_eq(const std::string& got, const std::string& want,
               const char* what) {
  if (got != want) {
    std::fprintf(stderr, "FAIL: %s\n  got:  %s\n  want: %s\n", what,
                 got.c_str(), want.c_str());
    ++g_failures;
  }
}

void expect_true(bool ok, const char* what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++g_failures;
  }
}

}  // namespace

int main() {
  molink::relay_timing timing;
  expect_eq(molink::relay_timing_line("abc123", timing),
            "relay timing abc123: create=0 ms pair=0 ms total=0 ms",
            "zero timings stay explicit");
  expect_true(molink::relay_timing_line("abc123", timing) ==
                  molink::relay_timing_line("abc123", timing),
              "the line is deterministic");
  expect_true(molink::relay_timing_line("abc123", timing).find('\n') ==
                  std::string::npos,
              "one line, no embedded newline");

  timing.create_ms = 12;
  timing.pair_ms = 210;
  timing.total_ms = 227;
  expect_eq(molink::relay_timing_line("abc123", timing),
            "relay timing abc123: create=12 ms pair=210 ms total=227 ms",
            "all three phases appear in order");
  expect_true(molink::relay_timing_line("abc123", timing).rfind(
                  "relay timing ", 0) == 0,
              "line starts with the grep-able prefix");
  expect_true(molink::relay_timing_line("abc123", timing).find(
                  "abc123") != std::string::npos,
              "connect id is carried for correlating sessions");

  molink::relay_timing large;
  large.create_ms = 18446744073709551615ull;
  expect_true(molink::relay_timing_line("edge", large).find(
                  "create=18446744073709551615 ms") != std::string::npos,
              "uint64 max prints without truncation");

  if (g_failures != 0) {
    std::fprintf(stderr, "relay_timing: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("relay_timing: 7 checks, 0 failures\n");
  return 0;
}
