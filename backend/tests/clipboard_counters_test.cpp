// The viewer -> host clipboard counters that /api/stats reports. Header-only
// and lock-free, so the test links nothing but the header: it pins the shape
// the JSON writer and the session loop both depend on (one shared instance,
// monotonic increments, a reset that only the tests call).
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

#include "clipboard/clipboard_counters.h"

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

void test_starts_at_zero() {
  molink::clipboard_sync_counters& counts = molink::clipboard_counters();
  counts.reset();
  expect(counts.applied.load() == 0, "a fresh host reports no applied copy");
  expect(counts.applied_rich.load() == 0,
         "a fresh host reports no rich copy");
  expect(counts.html_dropped_too_large.load() == 0,
         "a fresh host reports no too_large drop");
  expect(counts.html_dropped_no_rich_text.load() == 0,
         "a fresh host reports no no_rich_text drop");
}

void test_one_shared_instance() {
  // The session loop and the HTTP worker are different translation units; the
  // accessor must hand both the same object, which is what makes the counters
  // visible from /api/stats at all.
  molink::clipboard_sync_counters& a = molink::clipboard_counters();
  molink::clipboard_sync_counters& b = molink::clipboard_counters();
  expect(&a == &b, "the accessor returns one instance");
  a.reset();
  a.applied.fetch_add(1);
  expect(b.applied.load() == 1, "a write through one reference is readable "
                                "through the other");
  a.reset();
}

void test_rich_copy_counts_in_both() {
  molink::clipboard_sync_counters& counts = molink::clipboard_counters();
  counts.reset();
  // The caller's contract: every applied copy bumps `applied`, and a copy that
  // kept its formatting also bumps `applied_rich`.
  counts.applied.fetch_add(1);
  counts.applied_rich.fetch_add(1);
  counts.applied.fetch_add(1);
  expect(counts.applied.load() == 2, "two copies, two applied");
  expect(counts.applied_rich.load() == 1,
         "one of the two kept its formatting");
  counts.reset();
}

void test_drop_reasons_are_separate() {
  molink::clipboard_sync_counters& counts = molink::clipboard_counters();
  counts.reset();
  counts.applied.fetch_add(1);
  counts.html_dropped_too_large.fetch_add(1);
  counts.applied.fetch_add(1);
  counts.html_dropped_no_rich_text.fetch_add(1);
  // Both copies landed as plain text: the text is not lost, only the
  // formatting, and one counter per reason keeps them apart.
  expect(counts.applied.load() == 2, "both copies still landed");
  expect(counts.applied_rich.load() == 0, "neither kept its formatting");
  expect(counts.html_dropped_too_large.load() == 1,
         "the over-cap fragment is counted as too_large");
  expect(counts.html_dropped_no_rich_text.load() == 1,
         "the unsupported fragment is counted as no_rich_text");
  counts.reset();
}

void test_announce_counts_one_per_copy() {
  molink::clipboard_sync_counters& counts = molink::clipboard_counters();
  counts.reset();
  // Host -> viewer: the caller bumps `announced` once per local copy (not once
  // per viewer), `announced_rich` when the copy carried formatting, and
  // `announced_unrouted` when the fan-out found nobody to send to.
  counts.announced.fetch_add(1);          // plain copy, one viewer
  counts.announced.fetch_add(1);
  counts.announced_rich.fetch_add(1);     // rich copy, two viewers
  counts.announced.fetch_add(1);
  counts.announced_unrouted.fetch_add(1); // copy with no viewer connected
  expect(counts.announced.load() == 3, "three host copies, three announced");
  expect(counts.announced_rich.load() == 1,
         "one of the three carried formatting");
  expect(counts.announced_unrouted.load() == 1,
         "one of the three reached no viewer");
  // The two directions are separate totals: an inbound copy must not look
  // like an outbound one.
  expect(counts.applied.load() == 0,
         "host copies are not counted as applied copies");
  counts.reset();
}

void test_reset_clears_every_counter() {
  molink::clipboard_sync_counters& counts = molink::clipboard_counters();
  counts.applied.fetch_add(3);
  counts.applied_rich.fetch_add(2);
  counts.html_dropped_too_large.fetch_add(1);
  counts.html_dropped_no_rich_text.fetch_add(4);
  counts.announced.fetch_add(5);
  counts.announced_rich.fetch_add(2);
  counts.announced_unrouted.fetch_add(1);
  counts.images_announced.fetch_add(6);
  counts.images_with_text.fetch_add(3);
  counts.images_unrouted.fetch_add(2);
  counts.images_dropped_too_large.fetch_add(1);
  counts.reset();
  expect(counts.applied.load() == 0 && counts.applied_rich.load() == 0 &&
             counts.html_dropped_too_large.load() == 0 &&
             counts.html_dropped_no_rich_text.load() == 0 &&
             counts.announced.load() == 0 &&
             counts.announced_rich.load() == 0 &&
             counts.announced_unrouted.load() == 0 &&
             counts.images_announced.load() == 0 &&
             counts.images_with_text.load() == 0 &&
             counts.images_unrouted.load() == 0 &&
             counts.images_dropped_too_large.load() == 0,
         "reset clears every counter");
}

void test_pictures_are_counted_on_their_own_road() {
  molink::clipboard_sync_counters& counts = molink::clipboard_counters();
  counts.reset();
  // A picture copy bumps `images_announced` once, not once per viewer, and the
  // text it travelled with is `images_with_text` — a separate number from the
  // text-only `announced` totals, because the two take different roads.
  counts.images_announced.fetch_add(1);
  counts.images_with_text.fetch_add(1);
  counts.images_announced.fetch_add(1);  // second picture, no text
  expect(counts.images_announced.load() == 2, "two pictures, two announced");
  expect(counts.images_with_text.load() == 1,
         "one of the two travelled with its text");
  expect(counts.announced.load() == 0,
         "a picture is not counted as a text announce");
  // A viewer that is connected but cannot pull reaches nothing, so the copy
  // lands in `images_unrouted` while the text totals stay untouched.
  counts.images_announced.fetch_add(1);
  counts.images_unrouted.fetch_add(1);
  expect(counts.images_announced.load() == 3, "the unrouted copy still counts");
  expect(counts.images_unrouted.load() == 1, "no pull path means no delivery");
  expect(counts.announced_unrouted.load() == 0,
         "text routing is a separate question");
  counts.reset();
}

void test_oversized_picture_is_not_announced() {
  molink::clipboard_sync_counters& counts = molink::clipboard_counters();
  counts.reset();
  // A picture over the cap never leaves, so it must not inflate the announce
  // total; the drop has its own counter and explains an empty viewer.
  counts.images_dropped_too_large.fetch_add(1);
  expect(counts.images_dropped_too_large.load() == 1,
         "the oversized picture is counted as dropped");
  expect(counts.images_announced.load() == 0,
         "a picture that never left is not an announce");
  counts.reset();
}

void test_increments_are_atomic() {
  // Four writers bump the same counters; a lost update would show up as a
  // short total. This is the property that lets the clipboard thread and the
  // session loop write without a mutex.
  molink::clipboard_sync_counters& counts = molink::clipboard_counters();
  counts.reset();
  constexpr int kThreads = 4;
  constexpr int kPerThread = 1000;
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int i = 0; i < kThreads; ++i) {
    workers.emplace_back([&counts] {
      for (int n = 0; n < kPerThread; ++n) {
        counts.applied.fetch_add(1, std::memory_order_relaxed);
        counts.applied_rich.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }
  for (std::thread& worker : workers) worker.join();
  expect(counts.applied.load() == kThreads * kPerThread,
         "concurrent increments are not lost");
  expect(counts.applied_rich.load() == kThreads * kPerThread,
         "concurrent rich increments are not lost");
  counts.reset();
}

}  // namespace

int main() {
  test_starts_at_zero();
  test_one_shared_instance();
  test_rich_copy_counts_in_both();
  test_drop_reasons_are_separate();
  test_announce_counts_one_per_copy();
  test_reset_clears_every_counter();
  test_pictures_are_counted_on_their_own_road();
  test_oversized_picture_is_not_announced();
  test_increments_are_atomic();
  if (g_failures != 0) {
    std::fprintf(stderr, "%d/%d checks failed\n", g_failures, g_checks);
    return 1;
  }
  std::printf("clipboard_counters: %d checks passed\n", g_checks);
  return 0;
}
