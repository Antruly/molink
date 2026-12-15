#pragma once

#include <atomic>
#include <cstdint>

namespace molink {

/// What happened to clipboard copies, in both directions, as process totals.
///
/// The log already says `clipboard.sync` per copy and `clipboard.announce` per
/// host copy, but a log line has no total and a panel cannot read it. These
/// counters answer the two questions a user actually asks — "did my copy land,
/// and did the formatting survive?" — without parsing the log.
///
/// Viewer -> host: an applied copy is one `applied`, and one that also
/// published `text/html` is one `applied_rich`; the `html_dropped_*` pair
/// explains a copy that arrived with formatting but landed as plain text.
///
/// Host -> viewer: a copy made on this machine is one `announced`, one that
/// carried formatting is one `announced_rich`, and one that had no viewer to
/// route to (nobody connected, or the clipboard channel was off) is one
/// `announced_unrouted`. That last number is the difference between "the other
/// side never got it" and "the other side was not there to get it".
///
/// Pictures are counted apart from text on purpose: they travel as one virtual
/// file over the pull channel, so a viewer that is connected and authenticated
/// but cannot pull (an older page, a native shell without the pull path) files
/// nothing while `announced` for text would look healthy. `images_announced` is
/// the picture copies, `images_with_text` those that carried the same copy's
/// text, `images_unrouted` those no viewer pulled (nobody connected, channel
/// off, or every candidate lacked the pull path), and
/// `images_dropped_too_large` those bigger than `kClipboardImageMaxBytes`,
/// which never left at all.
///
/// Every counter is process-wide and monotonic (the host has exactly one
/// clipboard). They are never reset by a session ending, so a value that keeps
/// climbing after the viewer leaves is a real write, and a host that has never
/// seen a copy reports zeros rather than a missing field.
struct clipboard_sync_counters {
  /// Copies written to the local clipboard (text and rich alike).
  std::atomic<uint64_t> applied{0};
  /// The subset of `applied` that also published a `text/html` flavour.
  std::atomic<uint64_t> applied_rich{0};
  /// `text/html` halves dropped because they exceeded
  /// `kMaxClipboardHtmlBytes`; the plain text still arrived.
  std::atomic<uint64_t> html_dropped_too_large{0};
  /// `text/html` halves dropped because this host's clipboard backend cannot
  /// publish rich text; the plain text still arrived.
  std::atomic<uint64_t> html_dropped_no_rich_text{0};
  /// Copies made on this machine and offered to the viewers.
  std::atomic<uint64_t> announced{0};
  /// The subset of `announced` that carried a `text/html` flavour.
  std::atomic<uint64_t> announced_rich{0};
  /// The subset of `announced` that reached no viewer at all.
  std::atomic<uint64_t> announced_unrouted{0};
  /// Pictures copied here and offered over the pull channel.
  std::atomic<uint64_t> images_announced{0};
  /// The subset of `images_announced` that travelled with the copy's text.
  std::atomic<uint64_t> images_with_text{0};
  /// The subset of `images_announced` that no viewer pulled.
  std::atomic<uint64_t> images_unrouted{0};
  /// Pictures larger than `kClipboardImageMaxBytes`; nothing was sent.
  std::atomic<uint64_t> images_dropped_too_large{0};

  void reset() {
    applied.store(0, std::memory_order_relaxed);
    applied_rich.store(0, std::memory_order_relaxed);
    html_dropped_too_large.store(0, std::memory_order_relaxed);
    html_dropped_no_rich_text.store(0, std::memory_order_relaxed);
    announced.store(0, std::memory_order_relaxed);
    announced_rich.store(0, std::memory_order_relaxed);
    announced_unrouted.store(0, std::memory_order_relaxed);
    images_announced.store(0, std::memory_order_relaxed);
    images_with_text.store(0, std::memory_order_relaxed);
    images_unrouted.store(0, std::memory_order_relaxed);
    images_dropped_too_large.store(0, std::memory_order_relaxed);
  }
};

/// The one instance: the session loop increments it, the HTTP worker reads it.
/// A function-local static keeps both sides on the same object without a link
/// order dependency between the two translation units.
inline clipboard_sync_counters& clipboard_counters() {
  static clipboard_sync_counters counters;
  return counters;
}

}  // namespace molink
