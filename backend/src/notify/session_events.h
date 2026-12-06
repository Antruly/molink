#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <vector>

#include "notify/telegram_rules.h"

namespace molink::notify {

/// Hand-off between the session thread and the single notifier thread.
///
/// The session path must never wait on the network: publishing only takes a
/// short lock and appends, and the notifier drains on its own tick. The queue
/// is bounded, so a Telegram outage cannot grow it without limit; the oldest
/// events are dropped first because a disconnect notice loses value quickly.
class session_event_queue {
 public:
  static constexpr std::size_t kMaxPending = 32;

  void publish(session_event event);
  /// Removes and returns up to @p max of the oldest events.
  std::vector<session_event> take(std::size_t max);
  std::size_t size() const;
  /// Events discarded because the queue was full.
  uint64_t dropped() const;

 private:
  mutable std::mutex mutex_;
  std::deque<session_event> events_;
  uint64_t dropped_ = 0;
};

/// Removes events that would only train the user to ignore the chat:
///
/// - a session shorter than kMinClosedMs is a probe, a reconnect or a page
///   reload, not a visit worth reporting;
/// - repeated failed sign-ins from one address (a typo, a script, a brute
///   force attempt) collapse to one message per kAuthCooldownMs.
///
/// The gate keeps at most kMaxPeers addresses; past that the least recently
/// seen entry is forgotten, so a scan across many source addresses cannot grow
/// it without bound.
class session_event_gate {
 public:
  static constexpr uint64_t kMinClosedMs = 5000;
  static constexpr uint64_t kAuthCooldownMs = 60000;
  static constexpr std::size_t kMaxPeers = 256;

  /// True when the event should be sent at @p now_ms (steady clock).
  bool allow(const session_event& event, uint64_t now_ms);
  std::size_t tracked_peers() const { return auth_last_ms_.size(); }

 private:
  std::map<std::string, uint64_t> auth_last_ms_;
};

}  // namespace molink::notify
