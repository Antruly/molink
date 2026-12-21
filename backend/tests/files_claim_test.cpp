// One host file list is announced once, and a re-copy of that same list is a
// new copy.
//
// The host notices the same file list from the platform watcher and from the
// periodic safety-net poll, and a list the host itself wrote comes back as an
// echo. Sending one copy twice makes the viewer download its own files back,
// while treating the list's signature as "content unchanged" swallows a real
// re-copy of the same files. The rules live in `clipboard/files_claim.h` so
// every OS runs them; this test pins the orderings that actually happen.

#include <cstdint>
#include <cstdio>
#include <string>

#include "clipboard/files_claim.h"

namespace {

using molink::files_claim;

int checks = 0;
int failures = 0;

void expect(bool value, const char* message) {
  ++checks;
  if (!value) {
    ++failures;
    std::printf("FAIL: %s\n", message);
  }
}

/// Watcher and poll read the same selection: one copy, one announce.
void test_watch_then_poll() {
  files_claim claim;
  expect(claim.take("a.txt\nb.txt\n", 1000, 7), "a new list is announced");
  expect(!claim.take("a.txt\nb.txt\n", 1400, 7),
         "the poll stays quiet for the copy the watcher announced");
  expect(!claim.take("a.txt\nb.txt\n", 90000, 7),
         "a slow reader of the same copy stays quiet outside the window");
}

/// Copying the same files again is a new action, even inside the window: the
/// platform change counter names the copy, not the paths.
void test_recopy_same_list() {
  files_claim claim;
  expect(claim.take("a.txt\nb.txt\n", 1000, 7), "the first copy travels");
  expect(claim.take("a.txt\nb.txt\n", 1500, 8),
         "the same list copied again travels inside the window");
  expect(!claim.take("a.txt\nb.txt\n", 1600, 8),
         "the second copy is announced once");
  expect(claim.take("a.txt\nb.txt\n", 90000, 9),
         "a later re-copy travels outside the window too");
}

/// Which path saw the copy first does not change the rule.
void test_poll_then_watch() {
  files_claim claim;
  expect(claim.take("a.txt\n", 1000, 3), "the poll announces a new copy");
  expect(!claim.take("a.txt\n", 1200, 3),
         "the watcher stands down for the same counter");
  expect(claim.take("a.txt\n", 1400, 4),
         "a new counter is a new copy regardless of which path sees it");
}

/// A backend without a change counter cannot tell copies apart: the signature
/// alone decides, so the periodic poll never re-announces an unchanged list.
void test_without_generation() {
  files_claim claim;
  expect(claim.take("a.txt\n", 1000, 0), "an unknown-generation list is sent");
  expect(!claim.take("a.txt\n", 1200, 0),
         "the same signature without generations is not sent again");
  expect(!claim.take("a.txt\n", 90000, 0),
         "nor by a later poll");
  expect(claim.take("b.txt\n", 90000, 0),
         "a different list is a different copy");
}

/// The host writes files for a viewer before the platform bumps its counter.
/// The watcher's echo inside the window teaches the claim the new counter, so
/// the echo is not announced and a later copy of the same paths is.
void test_own_write_then_echo() {
  files_claim claim;
  claim.note("a.txt\n", 1000);
  expect(!claim.take("a.txt\n", 1400, 12),
         "the echo of our own write is not announced");
  expect(!claim.take("a.txt\n", 90000, 12),
         "the learned counter keeps a later poll quiet");
  expect(claim.take("a.txt\n", 90000, 13),
         "copying the same paths again after our write travels");
}

/// The connect/switch snapshot knows the counter, so the poll that follows for
/// the same copy is quiet and a later copy travels.
void test_snapshot_then_poll() {
  files_claim claim;
  claim.note("a.txt\n", 1000, 5);
  expect(!claim.take("a.txt\n", 2000, 5),
         "the poll stays quiet for the snapshot's copy");
  expect(claim.take("a.txt\n", 2000, 6),
         "a different counter after the snapshot is a new copy");
}

/// A snapshot recorded without a counter still silences its echo inside the
/// window and learns the counter from it.
void test_snapshot_without_generation() {
  files_claim claim;
  claim.note("a.txt\n", 1000);
  expect(!claim.take("a.txt\n", 1500, 21),
         "the echo of a snapshot without a counter is not announced");
  expect(!claim.take("a.txt\n", 80000, 21),
         "the learned counter keeps the poll quiet");
  expect(claim.take("a.txt\n", 80000, 22),
         "a re-copy after the snapshot travels");
}

/// Text replacing the file list re-arms the claim (the clipboard no longer
/// holds files), and an empty signature is never announced.
void test_reset_and_empty() {
  files_claim claim;
  expect(!claim.take("", 1000, 1), "an empty signature is never announced");
  expect(claim.take("a.txt\n", 1000, 1), "the list is announced");
  claim.note_generation(2);
  expect(!claim.take("a.txt\n", 1100, 2),
         "a noted counter names the copy on the clipboard");
  claim.reset();
  expect(claim.take("a.txt\n", 1200, 2),
         "after text replaced the list the same paths are a new copy");
}

}  // namespace

int main() {
  test_watch_then_poll();
  test_recopy_same_list();
  test_poll_then_watch();
  test_without_generation();
  test_own_write_then_echo();
  test_snapshot_then_poll();
  test_snapshot_without_generation();
  test_reset_and_empty();
  std::printf("files_claim: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
