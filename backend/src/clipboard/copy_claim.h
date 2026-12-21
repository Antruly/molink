#pragma once

#include <cstdint>
#include <string>
#include <utility>

namespace molink {

/// Where a notice about one host clipboard copy came from.
enum class copy_source {
  /// The connect/switch snapshot handed to a session: says nothing about who
  /// noticed the copy, so it must never silence the watcher.
  snapshot,
  /// The platform watcher reporting text.
  watch,
  /// The periodic safety-net poll that reads the same clipboard.
  poll,
  /// The picture announce, which carries the copy's text as well.
  image,
};

/// One host copy may be noticed more than once: on X11 the platform watcher
/// reports the text and the picture of the same selection on separate round
/// trips, and a periodic poll reads the same clipboard again as a safety net.
/// Only the first notice announces; the others have to recognise themselves as
/// the same copy, otherwise the viewer gets a second message for one Ctrl+C and
/// the later message (text without the picture, or a picture without the text)
/// overwrites what the earlier one delivered.
///
/// The rule is the copy, not the content:
///
/// - the poll never announces a value twice;
/// - the watcher stands down for a value the poll or a picture announce claimed
///   inside `window_ms`;
/// - a re-copy the user made later is its own event even when the text repeats,
///   which is why the stand-down is time bounded and never a content filter;
/// - a snapshot (connect/switch) records the value without claiming it.
///
/// Not thread safe: the caller owns the lock (the host has exactly one
/// clipboard, so one instance is enough).
class copy_claim {
 public:
  explicit copy_claim(uint64_t window_ms = 2000) : window_ms_(window_ms) {}

  /// True when the notice at `now_ms` should be announced. `key` is the copy's
  /// content key; an empty key is never announced. `generation` is the
  /// platform's change counter for the copy (`clipboard_service::
  /// content_generation()`), or 0 when the backend cannot name it: two notices
  /// with the same key and the same non-zero generation are the same copy, no
  /// matter how far apart they arrive. The time window is only the fallback
  /// for a backend without a generation.
  bool take(const std::string& key, copy_source source, uint64_t now_ms,
            uint64_t generation = 0) {
    if (key.empty()) return false;
    if (has_ && key_ == key) {
      const bool recent = at_ != 0 && now_ms >= at_ &&
                          now_ms - at_ < window_ms_;
      // The poll announces one value once; a second poll for the same value is
      // the same copy as far as this host is concerned.
      if (source == copy_source::poll) return false;
      // When both notices carry a platform generation, the generation names
      // the copy itself: the same one is the same copy however late it arrives
      // (a slow reader, or a busy machine), and a new one is a fresh copy even
      // inside the time window.
      if (generation != 0 && generation_ != 0) {
        if (generation == generation_) return false;
      } else if (recent && (source_ == copy_source::poll ||
                            source_ == copy_source::image)) {
        // Without generations on both sides the watcher only stands down for
        // the copy the poll just sent, or for the text that already travelled
        // with the picture.
        return false;
      }
    }
    key_ = key;
    has_ = true;
    at_ = now_ms;
    source_ = source;
    generation_ = generation;
    return true;
  }

  /// Record that `key` travelled inside a picture announce at `now_ms`: the
  /// plain-text notice the backend reports for the same selection is that same
  /// copy.
  void note_with_image(const std::string& key, uint64_t now_ms,
                       uint64_t generation = 0) {
    if (key.empty()) return;
    key_ = key;
    has_ = true;
    at_ = now_ms;
    source_ = copy_source::image;
    generation_ = generation;
  }

  /// Record a value handed to a session by the connect/switch snapshot. It says
  /// nothing about who noticed the copy, so it must not silence any path.
  void note_snapshot(std::string key) {
    key_ = std::move(key);
    has_ = true;
    at_ = 0;
    source_ = copy_source::snapshot;
    generation_ = 0;
  }

  /// Whether `key` is the value of the copy claimed last.
  bool same(const std::string& key) const { return has_ && key_ == key; }

  /// The source of the last claim (diagnostics and tests).
  copy_source source() const { return source_; }

 private:
  std::string key_;
  copy_source source_ = copy_source::snapshot;
  uint64_t at_ = 0;
  uint64_t window_ms_ = 2000;
  uint64_t generation_ = 0;
  bool has_ = false;
};

}  // namespace molink
