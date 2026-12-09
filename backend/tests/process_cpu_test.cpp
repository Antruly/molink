// The CPU reading behind `totals.cpu_percent` in /api/stats, plus the sampler
// that divides two readings. A counter that never moves would make the panel
// permanently show 0%, so the live half burns real CPU and asserts growth; the
// sampler half pins the arithmetic without depending on scheduler timing.
#include <chrono>
#include <cmath>
#include <cstdio>

#include "platform/process_cpu.h"
#include "stats/cpu_usage.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool ok, const char* what) {
  ++g_checks;
  if (ok) return;
  ++g_failures;
  std::fprintf(stderr, "FAIL: %s\n", what);
}

void burn_cpu(std::chrono::milliseconds span) {
  volatile unsigned long long sink = 0;
  const auto deadline = std::chrono::steady_clock::now() + span;
  while (std::chrono::steady_clock::now() < deadline) {
    for (int i = 0; i < 100000; ++i) sink += static_cast<unsigned>(i);
  }
}

void test_live_counter() {
  // A freshly exec'd process has used no CPU yet, so burn a little before the
  // first reading; 0 from a running process would be the platform's refusal.
  burn_cpu(std::chrono::milliseconds(20));
  const uint64_t first = molink::platform::process_cpu_micros();
  std::printf("cpu: %llu us at first read\n",
              static_cast<unsigned long long>(first));
  expect(first > 0, "CPU time is reported");
  burn_cpu(std::chrono::milliseconds(40));
  const uint64_t second = molink::platform::process_cpu_micros();
  std::printf("cpu: %llu us after burning 40 ms\n",
              static_cast<unsigned long long>(second));
  expect(second >= first, "CPU time does not go backwards");
  expect(second > first, "CPU time grows while the process is busy");
}

void test_sampler() {
  molink::cpu_usage_sampler sampler;
  double percent = -1.0;
  expect(!sampler.add(1000000ull, 5000000ull, percent),
         "the first sample only sets the baseline");
  expect(percent == -1.0, "an unmeasured sample leaves the value alone");

  // 20 ms of CPU over two seconds of wall clock is one percent of one core.
  expect(sampler.add(1020000ull, 7000000ull, percent),
         "the second sample has an interval");
  expect(std::fabs(percent - 1.0) < 1e-9, "20 ms over 2 s is 1 percent");

  // 250 ms of CPU over two seconds is 12.5 percent of one core.
  expect(sampler.add(1270000ull, 9000000ull, percent), "another interval");
  expect(std::fabs(percent - 12.5) < 1e-9, "250 ms over 2 s is 12.5 percent");

  // A burst shorter than 50 ms is skipped instead of dividing by it.
  expect(!sampler.add(1300000ull, 9010000ull, percent),
         "a too-short interval is not measured");
  // The skipped burst must not have moved the baseline: 300 ms over the
  // original four seconds is 7.5 percent, not a spike from the 10 ms step.
  expect(sampler.add(1570000ull, 13000000ull, percent),
         "the baseline survives a skipped burst");
  expect(std::fabs(percent - 7.5) < 1e-9, "300 ms over 4 s is 7.5 percent");

  // A counter that went backwards means the process restarted; rebase.
  expect(!sampler.add(10ull, 15000000ull, percent),
         "a reset counter is not reported as negative");
  expect(sampler.add(200010ull, 20000000ull, percent),
         "the rebased sampler measures again");
  expect(std::fabs(percent - 4.0) < 1e-9, "200 ms over 5 s is 4 percent");

  // A zero reading is "platform could not answer", never an idle process,
  // and it must not become the baseline for the next interval either.
  expect(!sampler.add(0ull, 22000000ull, percent),
         "a zero reading is not treated as zero CPU");
  expect(sampler.add(400010ull, 24000000ull, percent),
         "the next real reading still uses the previous baseline");
  expect(std::fabs(percent - 5.0) < 1e-9, "200 ms over 4 s is 5 percent");
}

}  // namespace

int main() {
  test_live_counter();
  test_sampler();
  if (g_failures == 0) {
    std::printf("process_cpu: %d checks passed\n", g_checks);
    return 0;
  }
  std::printf("process_cpu: %d of %d checks failed\n", g_failures, g_checks);
  return 1;
}
