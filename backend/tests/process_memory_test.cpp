// The resident-set reading behind `totals.rss_bytes` in /api/stats. The soak
// budget is 600 MB; a probe that always answers 0 would make that budget
// unmeasurable, so assert the number is real on every platform.
#include <cstdio>
#include <cstdlib>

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

  const unsigned long long peak = molink::platform::process_peak_rss_bytes();
  std::printf("peak rss: %llu bytes (%.1f MiB)\n", peak,
              static_cast<double>(peak) / (1024.0 * 1024.0));
  expect(peak > 0, "peak resident set is reported");
  expect(peak >= 1024ull * 1024ull, "peak resident set is at least 1 MiB");
  expect(peak >= rss,
         "peak resident set is at least the current resident set");

  // Touch memory the process did not have before: the high-water mark has to
  // move up with it, otherwise it is just the current reading under another
  // name. 48 MiB is well above the binary's own footprint.
  const size_t grow = 48ull * 1024ull * 1024ull;
  char* block = static_cast<char*>(std::malloc(grow));
  expect(block != nullptr, "the test can allocate 48 MiB");
  if (block != nullptr) {
    // Volatile so an optimising build cannot drop the stores as dead: the pages
    // have to be faulted in for the resident set to grow.
    volatile char* cursor = block;
    for (size_t offset = 0; offset < grow; offset += 4096) {
      cursor[offset] = 0x5a;
    }
    const volatile char last = cursor[grow - 1];
    (void)last;
    const unsigned long long grown_rss =
        molink::platform::process_rss_bytes();
    const unsigned long long grown_peak =
        molink::platform::process_peak_rss_bytes();
    std::printf("after 48 MiB: rss %llu, peak %llu\n", grown_rss, grown_peak);
    expect(grown_rss >= rss + grow / 2,
           "the resident set grew while the block was touched");
    expect(grown_peak >= grown_rss,
           "the peak follows the grown resident set");
    expect(grown_peak >= grow,
           "the peak includes the 48 MiB this test allocated");
    std::free(block);
    const unsigned long long peak_after_free =
        molink::platform::process_peak_rss_bytes();
    const unsigned long long rss_after_free =
        molink::platform::process_rss_bytes();
    // Some kernels trim VmHWM slightly on unmap, so do not assert an exact
    // non-decreasing value; the spike itself has to remain visible. Reading the
    // current RSS first also re-faults nothing, it only shows they are separate.
    std::printf("after free: rss %llu, peak %llu\n", rss_after_free,
                peak_after_free);
    expect(peak_after_free >= rss_after_free,
           "the peak still covers the current reading after the free");
    expect(peak_after_free >= grow / 2,
           "the spike stays visible in the peak after the block is freed");
  }

  if (g_failures == 0) {
    std::printf("process_memory: %d checks passed\n", g_checks);
    return 0;
  }
  std::printf("process_memory: %d of %d checks failed\n", g_failures, g_checks);
  return 1;
}
