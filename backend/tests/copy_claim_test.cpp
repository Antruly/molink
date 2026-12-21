// One host copy is announced once.
//
// The host notices the same clipboard copy from several places: the platform
// watcher (text, and the picture of the same selection on a second round trip)
// and a periodic poll that reads the clipboard as a safety net. Sending one
// copy twice is not cosmetic — the second message carries fewer formats and
// overwrites what the first one delivered. The rules that decide "same copy"
// live in `clipboard/copy_claim.h` so every OS runs them; this test pins the
// four orderings that actually happen.

#include <cstdint>
#include <cstdio>
#include <string>

#include "clipboard/copy_claim.h"

namespace {

using molink::copy_claim;
using molink::copy_source;

int checks = 0;
int failures = 0;

void expect(bool value, const char* message) {
  ++checks;
  if (!value) {
    ++failures;
    std::printf("FAIL: %s\n", message);
  }
}

/// The poll reads the copy first; the watcher reports the same value a moment
/// later. Whichever wins, one copy is one announce.
void test_poll_then_watch() {
  copy_claim claim;
  expect(claim.take("k1", copy_source::poll, 1000),
         "the poll announces a new copy");
  expect(!claim.take("k1", copy_source::poll, 1200),
         "the poll does not announce the same value twice");
  expect(!claim.take("k1", copy_source::watch, 1400),
         "the watcher stands down for the copy the poll just sent");
}

/// The watcher reports first; the poll's later read of the same value is the
/// same copy.
void test_watch_then_poll() {
  copy_claim claim;
  expect(claim.take("k1", copy_source::watch, 1000),
         "the watcher announces a new copy");
  expect(!claim.take("k1", copy_source::poll, 1200),
         "the poll stays quiet after the watcher announced the value");
}

/// A picture announce also carries the copy's text. If the backend reports the
/// text after the picture, that message would clear the picture at the
/// receiver.
void test_image_then_watch() {
  copy_claim claim;
  claim.note_with_image("k1", 1000);
  expect(!claim.take("k1", copy_source::watch, 1500),
         "the text that already travelled with the picture is not sent again");
  expect(!claim.take("k1", copy_source::poll, 1600),
         "the poll does not follow up a picture announce either");
}

/// The watcher reported the text first and the picture came after; the picture
/// message carries the text, so both formats end up in the viewer's clipboard.
void test_watch_then_image() {
  copy_claim claim;
  expect(claim.take("k1", copy_source::watch, 1000),
         "the watcher announces the copy before the picture is read");
  claim.note_with_image("k1", 1300);
  expect(!claim.take("k1", copy_source::watch, 1400),
         "the follow-up text notice after the picture is dropped");
}

/// The stand-down is a window, not a content filter: copying the same text
/// again later is a new copy and has to travel.
void test_recopy_after_window() {
  copy_claim claim;
  claim.note_with_image("k1", 1000);
  expect(!claim.take("k1", copy_source::watch, 1500),
         "inside the window the notice is the same copy");
  expect(claim.take("k1", copy_source::watch, 3500),
         "after the window the same text is a new copy again");
}

/// A second copy made quickly with *different* content is a different copy even
/// inside the window.
void test_different_value_inside_window() {
  copy_claim claim;
  expect(claim.take("k1", copy_source::watch, 1000), "first copy announced");
  expect(claim.take("k2", copy_source::watch, 1200),
         "a different value is a new copy even inside the window");
  expect(claim.take("k1", copy_source::watch, 1300),
         "going back to the previous value is a new copy too");
}

/// A picture announce names the copy's generation too, so the text notice for
/// that selection is the same copy even when the watcher arrives after the
/// window; a newer generation is a fresh copy.
void test_image_announce_with_generation() {
  copy_claim claim;
  claim.note_with_image("k1", 1000, 42);
  expect(!claim.take("k1", copy_source::watch, 9000, 42),
         "a late text notice of the pictured copy is dropped past the window");
  expect(!claim.take("k1", copy_source::poll, 9100, 42),
         "the poll stays quiet for the pictured copy too");
  expect(claim.take("k1", copy_source::watch, 9200, 43),
         "the same text copied again (new generation) travels");
  claim.note_with_image("k1", 10000, 50);
  expect(claim.take("k1", copy_source::watch, 10100, 51),
         "a new generation travels even inside the window after a picture");
}

/// Two notices with different non-zero generations are different copies even
/// inside the time window, whatever recorded the first one.
void test_recopy_new_generation_inside_window() {
  copy_claim claim;
  expect(claim.take("k1", copy_source::poll, 1000, 42),
         "the poll announces the first copy");
  expect(claim.take("k1", copy_source::watch, 1100, 43),
         "a second copy inside the window travels");
  expect(!claim.take("k1", copy_source::watch, 5000, 43),
         "the second copy is announced once");
}

/// The connect/switch snapshot records a value without claiming it: the watcher
/// still has to announce the copy the user makes next, even when it is the same
/// text.
void test_snapshot_does_not_claim() {
  copy_claim claim;
  claim.note_snapshot("k1");
  expect(claim.same("k1"), "the snapshot is remembered");
  expect(claim.take("k1", copy_source::watch, 1000),
         "a snapshot never silences the watcher for the same value");
}

/// The poll never announces a value twice, whatever recorded it first. A
/// snapshot counts as recorded: the session that connected was handed that
/// value, so the safety net has nothing new to send.
void test_poll_never_repeats() {
  copy_claim claim;
  claim.note_snapshot("k1");
  expect(!claim.take("k1", copy_source::poll, 1000),
         "the poll does not re-send the value a session was just handed");
  expect(claim.take("k2", copy_source::poll, 5200),
         "a new value still travels");
  expect(!claim.take("k2", copy_source::poll, 5400),
         "the poll does not re-announce the value later");
}

/// An empty key is never announced (no clipboard content, nothing to send).
void test_empty_key() {
  copy_claim claim;
  expect(!claim.take("", copy_source::watch, 1000),
         "an empty copy is not announced");
  expect(!claim.take("", copy_source::poll, 1000),
         "an empty copy is not announced by the poll either");
}

/// The platform generation names the copy, so a watcher notice that arrives
/// after the time window is still the copy the poll already sent. CI saw a
/// slow runner take more than the 2 s window between the poll reading a copy
/// and the watcher reading the same one; the watcher then announced it again
/// (announced grew by three for two copies).
void test_late_watch_same_generation() {
  copy_claim claim;
  expect(claim.take("k1", copy_source::poll, 1000, 42),
         "the poll announces a copy with a generation");
  expect(!claim.take("k1", copy_source::watch, 9000, 42),
         "a late watcher notice of the same generation is dropped past the window");
}

/// A fresh copy of the same text has a new generation and still travels, no
/// matter how soon it follows the previous one.
void test_recopy_new_generation() {
  copy_claim claim;
  expect(claim.take("k1", copy_source::poll, 1000, 42),
         "the poll announces the first copy");
  expect(claim.take("k1", copy_source::watch, 9000, 43),
         "a second copy of the same text with a new generation travels");
  expect(!claim.take("k1", copy_source::watch, 12000, 43),
         "the second copy is announced once, however late its duplicate arrives");
}

/// Two watcher notices for the same generation are one copy; the same text
/// with a new generation is a new copy.
void test_watch_twice_same_generation() {
  copy_claim claim;
  expect(claim.take("k1", copy_source::watch, 1000, 7),
         "the watcher announces the copy");
  expect(!claim.take("k1", copy_source::watch, 5000, 7),
         "the same platform copy is not announced twice by the watcher");
  expect(claim.take("k1", copy_source::watch, 5200, 8),
         "the same text copied again (new generation) is announced");
}

/// A snapshot still never silences the watcher, even when generations are in
/// play: the connecting session's snapshot is not a broadcast.
void test_snapshot_ignores_generation() {
  copy_claim claim;
  expect(claim.take("k1", copy_source::poll, 1000, 42),
         "the poll announces the copy");
  claim.note_snapshot("k1");
  expect(claim.take("k1", copy_source::watch, 9000, 42),
         "the watcher still announces a copy the snapshot only noted");
}

}  // namespace

int main() {
  test_poll_then_watch();
  test_watch_then_poll();
  test_image_then_watch();
  test_watch_then_image();
  test_recopy_after_window();
  test_different_value_inside_window();
  test_snapshot_does_not_claim();
  test_poll_never_repeats();
  test_empty_key();
  test_late_watch_same_generation();
  test_recopy_new_generation();
  test_watch_twice_same_generation();
  test_snapshot_ignores_generation();
  test_image_announce_with_generation();
  test_recopy_new_generation_inside_window();
  if (failures != 0) {
    std::printf("%d checks, %d failures\n", checks, failures);
    return 1;
  }
  std::printf("%d checks, 0 failures\n", checks);
  return 0;
}
