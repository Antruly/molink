#include "notify/session_events.h"

#include <utility>

namespace molink::notify {

void session_event_queue::publish(session_event event) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (events_.size() >= kMaxPending) {
    events_.pop_front();
    ++dropped_;
  }
  events_.push_back(std::move(event));
}

std::vector<session_event> session_event_queue::take(std::size_t max) {
  std::vector<session_event> out;
  std::lock_guard<std::mutex> lock(mutex_);
  while (!events_.empty() && out.size() < max) {
    out.push_back(std::move(events_.front()));
    events_.pop_front();
  }
  return out;
}

std::size_t session_event_queue::size() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return events_.size();
}

uint64_t session_event_queue::dropped() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return dropped_;
}

bool session_event_gate::allow(const session_event& event, uint64_t now_ms) {
  if (event.type == session_event::kind::closed) {
    return event.duration_ms >= kMinClosedMs;
  }
  if (event.peer_ip.empty()) return true;
  const auto it = auth_last_ms_.find(event.peer_ip);
  if (it != auth_last_ms_.end() &&
      now_ms >= it->second && now_ms - it->second < kAuthCooldownMs) {
    return false;
  }
  if (it == auth_last_ms_.end() && auth_last_ms_.size() >= kMaxPeers) {
    // Forget the address seen longest ago. Iterating 256 entries is cheaper
    // than tracking a second ordering structure for a once-a-minute event.
    auto oldest = auth_last_ms_.begin();
    for (auto cur = auth_last_ms_.begin(); cur != auth_last_ms_.end(); ++cur) {
      if (cur->second < oldest->second) oldest = cur;
    }
    auth_last_ms_.erase(oldest);
  }
  auth_last_ms_[event.peer_ip] = now_ms;
  return true;
}

}  // namespace molink::notify
