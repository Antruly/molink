// Viewer-side preset state shared by the Windows shell and the Linux tests.
//
// No Windows dependency: debounce/coalescing, last-sent de-duplication, the
// observed host receipt and the per-host:port storage keys live here so the
// Web's 120 ms / 300 ms rules and the "only the last message is sent" rule
// can be tested without Direct2D or Win32.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

#include "preset_message.h"

namespace molink::preset {

/// A fixed-tier change is coalesced for 120 ms (the Web's SessionConnection);
/// an advanced-panel change is debounced for 300 ms before that.
inline constexpr int kFixedDebounceMs = 120;
inline constexpr int kAdvancedDebounceMs = 300;

/// localStorage key prefixes used by the Web; the native shell mirrors the
/// same keys in its own per-user store (`HKCU\Software\moLink\Quality`).
inline constexpr const char* kPresetStoragePrefix = "molink.preset.";
inline constexpr const char* kAdvancedStoragePrefix = "molink.advanced.";
inline constexpr const char* kDefaultPresetStorageKey = "molink.defaultPreset";

inline std::string trim_host(std::string_view host) {
  std::size_t first = 0;
  while (first < host.size() &&
         (host[first] == ' ' || host[first] == '\t' || host[first] == '\r' ||
          host[first] == '\n')) {
    ++first;
  }
  std::size_t last = host.size();
  while (last > first &&
         (host[last - 1] == ' ' || host[last - 1] == '\t' ||
          host[last - 1] == '\r' || host[last - 1] == '\n')) {
    --last;
  }
  return std::string(host.substr(first, last - first));
}

/// `molink.preset.<host>:<port>` (Web `presetStorageKey`).
inline std::string preset_storage_key(std::string_view host, int port) {
  return std::string(kPresetStoragePrefix) + trim_host(host) + ":" +
         std::to_string(port);
}

/// `molink.advanced.<host>:<port>` (Web `advancedStorageKey`).
inline std::string advanced_storage_key(std::string_view host, int port) {
  return std::string(kAdvancedStoragePrefix) + trim_host(host) + ":" +
         std::to_string(port);
}

/// Index of a tier in `plans()`; unknown ids keep the default (smooth).
inline int preset_index_of(preset_id id) {
  const preset_plan* list = plans();
  for (std::size_t i = 0; i < plan_count; ++i) {
    if (list[i].id == id) return static_cast<int>(i);
  }
  return 1;
}

/// Coalesces rapid preset changes and suppresses repeats of the exact JSON
/// already on the wire. Mirrors the Web's `createAdvancedPresetPump` plus
/// `lastSentPreset`: a value that returns to the last sent payload cancels a
/// pending timer, and repeated identical updates do not push the deadline
/// back (so a mouse-up after a slider drag adds no visible lag).
class change_pump {
 public:
  /// Offers a new wire payload. Returns false when it matches the last sent
  /// payload (dedup; any pending timer is cancelled). Otherwise schedules it
  /// `delay_ms` from `now_ms`.
  bool schedule(const std::string& json, int delay_ms, uint64_t now_ms) {
    if (json.empty()) return false;
    if (json == last_sent_) {
      cancel();
      return false;
    }
    if (has_pending_ && pending_ == json) return true;
    pending_ = json;
    due_ms_ = now_ms + static_cast<uint64_t>(std::max(0, delay_ms));
    has_pending_ = true;
    return true;
  }

  /// True when a scheduled payload is due. Clears the pending slot and hands
  /// the payload to the caller; call `mark_sent()` after the transport took
  /// it, or `retry()` when it could not be sent.
  bool take_due(uint64_t now_ms, std::string* out) {
    if (!has_pending_ || now_ms < due_ms_ || out == nullptr) return false;
    *out = pending_;
    pending_.clear();
    due_ms_ = 0;
    has_pending_ = false;
    return true;
  }

  void mark_sent(const std::string& json) { last_sent_ = json; }

  /// Re-queues a payload whose send failed, without treating it as a repeat
  /// of the last sent value.
  void retry(const std::string& json, int delay_ms, uint64_t now_ms) {
    pending_ = json;
    due_ms_ = now_ms + static_cast<uint64_t>(std::max(0, delay_ms));
    has_pending_ = true;
  }

  /// Drops a pending change but keeps the last-sent value.
  void cancel() {
    pending_.clear();
    due_ms_ = 0;
    has_pending_ = false;
  }

  /// A new connection starts from a known payload (the startup preset sent
  /// on welcome): treat it as already sent and drop any old pending change.
  void reset_last_sent(const std::string& json) {
    cancel();
    last_sent_ = json;
  }

  bool has_pending() const { return has_pending_; }
  const std::string& pending() const { return pending_; }
  const std::string& last_sent() const { return last_sent_; }

 private:
  std::string last_sent_;
  std::string pending_;
  uint64_t due_ms_ = 0;
  bool has_pending_ = false;
};

/// Merges a `session-preset` (or legacy `quality`) receipt into the observed
/// applied state. Only `applied:true` is an observation: a host echo or
/// `applied:false` leaves both the previous actual line and the viewer's
/// selector untouched, matching `onSessionPresetApplied`.
inline bool merge_applied_reply(applied_reply* state,
                                const applied_reply& incoming) {
  if (state == nullptr || !incoming.applied) return false;
  *state = incoming;
  return true;
}

}  // namespace molink::preset
