#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "notify/telegram_rules.h"

namespace molink {

class access_request_registry;

namespace notify {

/// Pushes "someone is asking to connect" to a bound Telegram chat.
///
/// The notifier owns one thread and one outbound POST per pending request. It
/// never sits in the approval path: the registry is polled once a second, so a
/// request that the local user answers within that window is simply never
/// announced, and a telegram.org outage cannot delay the desktop dialog.
class telegram_notifier {
 public:
  telegram_notifier(telegram_config config, std::string device_name,
                    std::shared_ptr<access_request_registry> registry);
  ~telegram_notifier();

  telegram_notifier(const telegram_notifier&) = delete;
  telegram_notifier& operator=(const telegram_notifier&) = delete;

  /// No-op when the configuration is not usable; check started() afterwards.
  void start();
  void stop();

  bool started() const { return thread_.joinable(); }

  struct counters {
    uint64_t sent = 0;
    uint64_t failed = 0;
    uint64_t abandoned = 0;
  };
  counters snapshot() const;

 private:
  void run();
  /// One `sendMessage`. Returns the parsed Bot API answer; a transport failure
  /// arrives as `ok=false` with the reason in `error`.
  send_outcome send_text(const std::string& text) const;

  telegram_config config_;
  std::string device_name_;
  std::shared_ptr<access_request_registry> registry_;
  std::thread thread_;
  std::mutex mutex_;
  std::condition_variable wake_;
  bool stop_ = false;
  alert_tracker tracker_;
  std::atomic<uint64_t> sent_{0};
  std::atomic<uint64_t> failed_{0};
  std::atomic<uint64_t> abandoned_{0};
};

}  // namespace notify
}  // namespace molink
