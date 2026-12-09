// The resident-set reading behind `totals.rss_bytes` in /api/stats. The soak
// budget is 600 MB; a probe that always answers 0 would make that budget
// unmeasurable, so assert the number is real on every platform.
#include <cstdio>

#include "platform/process_memory.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool ok, const char* what) {
  ++g_checks;
  if (ok) return;
  ++g_failures;
  std::fprintf(stderr, "FAIL: %s\n", what);
}

}  // namespace

int main() {
  const unsigned long long rss = molink::platform::process_rss_bytes();
  std::printf("rss: %llu bytes (%.1f MiB)\n", rss,
              static_cast<double>(rss) / (1024.0 * 1024.0));
  expect(rss > 0, "resident set is reported");
  // A test binary that links this much code is never under 1 MiB; a smaller
  // number means the wrong field was read (statm pages vs bytes, say).
  expect(rss >= 1024ull * 1024ull, "resident set is at least 1 MiB");
  if (g_failures == 0) {
    std::printf("process_memory: %d checks passed\n", g_checks);
    return 0;
  }
  std::printf("process_memory: %d of %d checks failed\n", g_failures, g_checks);
  return 1;
}
