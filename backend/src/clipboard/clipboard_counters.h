#pragma once

#include <atomic>
#include <cstdint>

namespace molink {

/// What happened to clipboard copies that arrived from a viewer and were
/// applied to this machine's clipboard.
///
/// The log already says `clipboard.sync` per copy, but a log line has no total
/// and a panel cannot read it. These counters let `/api/stats` answer the two
/// questions a user actually asks — "did my copy land, and did the formatting
/// survive?" — without parsing the log: an applied copy is one `applied`, and
/// one that also published `text/html` is one `applied_rich`; the `dropped_*`
/// pair explains a copy that arrived with formatting but landed as plain text.
///
/// Every counter is process-wide and monotonic (the host has exactly one
/// clipboard). They are never reset by a session ending, so a value that keeps
/// climbing after the viewer leaves is a real write, and a host that has never
/// received a copy reports zeros rather than a missing field.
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

  void reset() {
    applied.store(0, std::memory_order_relaxed);
    applied_rich.store(0, std::memory_order_relaxed);
    html_dropped_too_large.store(0, std::memory_order_relaxed);
    html_dropped_no_rich_text.store(0, std::memory_order_relaxed);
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
