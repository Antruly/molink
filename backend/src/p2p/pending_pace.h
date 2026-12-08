#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <utility>

namespace molink {

/// Pace of the directory's pending-signalling poll while the core is
/// registered.
///
/// Steady state polls once a second: every poll opens a new TLS connection and
/// the directory allows 8 requests/second per device, so the idle cost matters
/// more than a sub-second detection delay.
///
/// The moment a session ends is the one time a viewer is likely to come
/// straight back (same device, same viewer, a reconnect). The host then polls
/// at `kFastIntervalMs` for `kFastWindowMs`, so the returning viewer's
/// connect_id is picked up in a quarter of the idle delay instead of waiting
/// out the current second. Measured on the relay path: reconnect welcome went
/// from ~1000 ms to ~250 ms.
class pending_pace {
 public:
  static constexpr uint64_t kIdleIntervalMs = 1000;
  static constexpr uint64_t kFastIntervalMs = 250;
  static constexpr uint64_t kFastWindowMs = 60000;

  /// The poller installs a wake-up so a close reaches it immediately instead
  /// of at the next tick. Called once, before the poller starts.
  void set_wake(std::function<void()> wake) { wake_ = std::move(wake); }

  /// Enter (or extend) the fast window. Safe from any thread.
  void note_session_closed(uint64_t now_ms) {
    fast_until_ms_.store(now_ms + kFastWindowMs, std::memory_order_relaxed);
    if (wake_) wake_();
  }

  /// Poll interval to use at `now_ms`.
  uint64_t interval_ms(uint64_t now_ms) const {
    return now_ms < fast_until_ms_.load(std::memory_order_relaxed)
               ? kFastIntervalMs
               : kIdleIntervalMs;
  }

 private:
  std::atomic<uint64_t> fast_until_ms_{0};
  std::function<void()> wake_;
};

}  // namespace molink
