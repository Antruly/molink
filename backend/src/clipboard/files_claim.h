#pragma once

#include <cstdint>
#include <string>

namespace molink {

/// One file list on the host clipboard may be noticed more than once: the
/// platform watcher and the periodic safety-net poll both read the same
/// selection, and a list the host itself wrote comes back as an echo. Only the
/// first notice announces. The rule is the copy, not the content, the same one
/// text uses (`copy_claim`):
///
/// - a list is named by its signature (the paths or virtual descriptors the
///   viewer would receive);
/// - when both notices carry the platform change counter
///   (`clipboard_service::content_generation()`), equal counters are the same
///   copy however far apart they arrive, and a different counter is a fresh
///   copy -- so copying the same files again reaches the viewer again;
/// - a notice recorded without a counter (the host's own write, which bumps
///   the counter after it is marked) is taught the counter by the watcher's
///   echo inside `window_ms`, and a later different counter is a new copy;
/// - when neither side can name the copy, the signature alone decides, which
///   keeps the periodic poll from re-announcing an unchanged clipboard.
///
/// Not thread safe: the caller owns the lock (the host has exactly one
/// clipboard, so one instance is enough).
class files_claim {
 public:
  explicit files_claim(uint64_t window_ms = 2000) : window_ms_(window_ms) {}

  /// True when the list at `now_ms` should be announced.
  bool take(const std::string& signature, uint64_t now_ms,
            uint64_t generation = 0) {
    if (signature.empty()) return false;
    if (has_ && signature_ == signature) {
      const bool recent = at_ != 0 && now_ms >= at_ &&
                          now_ms - at_ < window_ms_;
      if (generation != 0 && generation_ != 0) {
        if (generation == generation_) return false;
      } else if (generation == 0 && generation_ == 0) {
        return false;
      } else if (recent) {
        // Recorded without a counter: this echo is that same copy, so learn
        // the counter it carries and stay quiet.
        if (generation != 0) generation_ = generation;
        return false;
      }
    }
    record(signature, now_ms, generation);
    return true;
  }

  /// Record a list the host itself put on the clipboard (or handed to a
  /// session) without announcing it: the watcher's echo is the same copy.
  void note(const std::string& signature, uint64_t now_ms,
            uint64_t generation = 0) {
    if (signature.empty()) return;
    record(signature, now_ms, generation);
  }

  /// Remember the platform counter of the copy on the clipboard now.
  void note_generation(uint64_t generation) {
    if (has_ && generation != 0) generation_ = generation;
  }

  /// The clipboard no longer holds a file list.
  void reset() {
    signature_.clear();
    has_ = false;
    at_ = 0;
    generation_ = 0;
  }

  bool same(const std::string& signature) const {
    return has_ && signature_ == signature;
  }

 private:
  void record(const std::string& signature, uint64_t now_ms,
              uint64_t generation) {
    signature_ = signature;
    has_ = true;
    at_ = now_ms;
    generation_ = generation;
  }

  std::string signature_;
  uint64_t at_ = 0;
  uint64_t window_ms_ = 2000;
  uint64_t generation_ = 0;
  bool has_ = false;
};

}  // namespace molink
