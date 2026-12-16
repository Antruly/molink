#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "notify/session_events.h"
#include "notify/telegram_rules.h"

namespace molink {

namespace notify {

/// Sends one plain-text alert synchronously, for events that happen outside
/// the notifier's loop (the startup port conflict and the shutdown notice).
/// Requires both halves of the destination in @p config; nothing is sent
/// otherwise. The error string never contains the token. @p timeout_ms bounds
/// the whole call so a shutdown path does not wait the full notifier timeout
/// when the Bot API is unreachable.
bool send_alert_sync(const telegram_config& config, const std::string& text,
                     std::string& error, int timeout_ms = 10000);

}  // namespace notify

class access_request_registry;

namespace notify {

/// Pushes host events to a bound Telegram chat: pending access requests, and
/// (when subscribed) failed sign-ins and authenticated sessions ending.
///
/// The notifier owns one thread. It never sits in the approval path: the
/// registry is polled once a second, so a request that the local user answers
/// within that window is simply never announced, and a telegram.org outage
/// cannot delay the desktop dialog. Session events arrive through a bounded
/// queue filled by the session thread, for the same reason.
class telegram_notifier {
 public:
  /// Runs a closure on the application loop. The approval callbacks in the
  /// registry write to a session transport, so they must not run on the
  /// notifier thread; an empty function degrades to "alerts only".
  using loop_post = std::function<void(std::function<void()>)>;

  telegram_notifier(telegram_config config, std::string device_name,
                    std::shared_ptr<access_request_registry> registry,
                    std::shared_ptr<session_event_queue> events = {},
                    loop_post post_to_loop = {},
                    std::function<bool(const std::string&)> save_chat = {});
  ~telegram_notifier();

  telegram_notifier(const telegram_notifier&) = delete;
  telegram_notifier& operator=(const telegram_notifier&) = delete;

  /// No-op when the configuration is not usable; check started() afterwards.
  void start();
  void stop();

  bool started() const { return thread_.joinable(); }

  /// Chat the alerts go to; empty while the binding flow is waiting for the
  /// first `/bind <code>`. Safe to read from any thread.
  std::string chat_id() const;
  /// True once a chat is bound, whether from the environment, the persisted
  /// file or a `/bind` in this run.
  bool bound() const { return !chat_id().empty(); }
  /// Six digits to send to the bot while unbound; empty once bound. Only the
  /// local page asks for this.
  std::string bind_code() const;
  bool subscribes_access_requests() const { return config_.access_requests; }
  bool subscribes_session_events() const { return config_.session_events; }
  bool subscribes_alerts() const { return config_.alerts; }

  struct counters {
    uint64_t sent = 0;
    uint64_t failed = 0;
    uint64_t abandoned = 0;
    uint64_t commands = 0;
    uint64_t approved = 0;
    uint64_t denied = 0;
    uint64_t ignored = 0;
    uint64_t events_sent = 0;
    uint64_t events_failed = 0;
    uint64_t events_dropped = 0;
    uint64_t callbacks = 0;
    uint64_t callbacks_stale = 0;
    /// Chats bound through `/bind` during this run.
    uint64_t binds = 0;
  };
  counters snapshot() const;

 private:
  void run();
  /// getUpdates while no chat is bound: looks for `/bind <code>` in private
  /// chats and binds the first matching one. Shares the offset with the normal
  /// approval poll, so a message is consumed exactly once either way.
  void poll_bind_updates();
  /// Applies one matching `/bind`: records the chat, persists it, confirms in
  /// the chat.
  void bind_chat(const std::string& chat);
  /// Drains queued session events while unbound; they have no destination and
  /// are counted as dropped rather than sent later.
  void drop_session_events();
  /// Drains queued session events and sends at most kEventsPerTick of them.
  /// Runs before the access-request poll so a disconnect notice is not stuck
  /// behind an approval round trip.
  void send_session_events();
  /// One `sendMessage`. Returns the parsed Bot API answer; a transport failure
  /// arrives as `ok=false` with the reason in `error`. @p reply_markup is the
  /// inline keyboard (already JSON), empty for a plain message.
  send_outcome send_text(const std::string& text,
                         const std::string& reply_markup = {}) const;

  /// One `getUpdates` round trip, then every `/approve`/`/deny` it carried is
  /// answered on the loop thread and confirmed back to the chat, and every
  /// button press is redeemed and acknowledged.
  void poll_updates();
  /// Answers one inline-keyboard press: consumes the ticket, applies the
  /// decision through the loop, answers the callback query and strips the
  /// keyboard from the decided message.
  void handle_callback(const approval_callback& callback);
  /// `answerCallbackQuery`; best effort, failures are logged once.
  void answer_callback(const approval_callback& callback,
                       const std::string& text, bool alert);
  /// `editMessageReplyMarkup` with an empty keyboard.
  void clear_keyboard(int64_t message_id);
  /// Applies one command through the loop and returns its result. False when
  /// the loop did not answer in time (shutdown, dropped post) or the request
  /// was already gone.
  bool apply_command(telegram_command::action action, uint32_t id);
  void confirm_command(telegram_command::action action, uint32_t id,
                       bool ok);

  telegram_config config_;
  std::string device_name_;
  std::shared_ptr<access_request_registry> registry_;
  std::shared_ptr<session_event_queue> events_;
  session_event_gate gate_;
  loop_post post_;
  std::function<bool(const std::string&)> save_chat_;
  std::thread thread_;
  /// Guards chat_id_ / bind_code_: the HTTP thread reads them while the
  /// notifier thread writes them after a `/bind`.
  mutable std::mutex mutex_;
  std::condition_variable wake_;
  bool stop_ = false;
  std::string chat_id_;
  std::string bind_code_;
  /// Wrong `/bind` codes in a row. Rotating after a few keeps a stranger from
  /// walking a million guesses; the local user just reads the new code from
  /// the log or the local page.
  uint32_t bind_failures_ = 0;
  alert_tracker tracker_;
  approval_tickets tickets_;
  /// Offset for the next getUpdates. Only the notifier thread touches it.
  uint64_t update_offset_ = 0;
  uint64_t last_poll_ms_ = 0;
  /// Messages older than this epoch second are backlog from before start().
  uint64_t command_min_unix_ = 0;
  std::atomic<uint64_t> sent_{0};
  std::atomic<uint64_t> failed_{0};
  std::atomic<uint64_t> abandoned_{0};
  std::atomic<uint64_t> commands_{0};
  std::atomic<uint64_t> approved_{0};
  std::atomic<uint64_t> denied_{0};
  std::atomic<uint64_t> ignored_{0};
  std::atomic<uint64_t> events_sent_{0};
  std::atomic<uint64_t> events_failed_{0};
  std::atomic<uint64_t> events_dropped_{0};
  std::atomic<uint64_t> callbacks_{0};
  std::atomic<uint64_t> callbacks_stale_{0};
  std::atomic<uint64_t> binds_{0};
};

}  // namespace notify
}  // namespace molink
