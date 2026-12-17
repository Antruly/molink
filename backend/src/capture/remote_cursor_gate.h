#pragma once

#include <atomic>

namespace molink {

/// Gate shared by capture backends that report the host pointer as a separate
/// cursor snapshot (X11, macOS, Windows). The `show_remote_cursor` setting can
/// change while a session is live, so every backend asks this gate instead of
/// reading a startup-only copy of the option.
///
/// Turning the setting off must also clear whatever the viewer already paints:
/// the gate remembers whether a cursor was published and answers
/// take_clear_needed() once so the backend sends a single hidden snapshot
/// before it stops sampling the OS pointer.
class remote_cursor_gate {
 public:
  explicit remote_cursor_gate(bool enabled = false) : enabled_(enabled) {}

  void set_enabled(bool enabled) { enabled_.store(enabled); }
  bool enabled() const { return enabled_.load(); }

  /// update_cursor() may read the OS pointer only while the setting is on.
  bool should_poll() const { return enabled_.load(); }

  /// True exactly once after the setting turns off while a cursor snapshot was
  /// published. The backend then hands set_cursor() a hidden snapshot
  /// (valid=true, zero width/height) so the viewer drops the stale pointer.
  bool take_clear_needed() {
    if (enabled_.load()) return false;
    return published_.exchange(false);
  }

  /// Called whenever a snapshot (visible or hidden) was handed to set_cursor().
  void note_published() { published_.store(true); }

 private:
  std::atomic<bool> enabled_{false};
  std::atomic<bool> published_{false};
};

}  // namespace molink
