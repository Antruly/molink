#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace molink::notify {

/// Where access-request alerts go. The bot token is read from the environment
/// (the settings file is served to the local page, so a secret must never live
/// there); the chat id is bound once and the rest has a usable default, which
/// makes turning alerts on a two-variable change for an operator.
struct telegram_config {
  std::string token;
  std::string chat_id;
  std::string api_base = "https://api.telegram.org";
  /// Event subscription. Only `access_request` is sent today; the list is
  /// parsed as a list anyway, so a later event type can be added without
  /// changing the configuration format. Unknown names are ignored and do not
  /// enable anything: a typo must not look like a working subscription.
  bool access_requests = false;
};

/// `getenv`, but injectable: the parsing rules are unit-tested with a fake
/// environment, and nothing else in the module reads the process environment.
using env_lookup = const char* (*)(const char* name);

/// Reads `MOLINK_TELEGRAM_BOT_TOKEN`, `MOLINK_TELEGRAM_CHAT_ID`,
/// `MOLINK_TELEGRAM_API_BASE` and `MOLINK_TELEGRAM_EVENTS` (comma separated,
/// default `access_request`). Unknown event names are ignored; a token without
/// a chat id (or the reverse) leaves the notifier unusable rather than sending
/// somewhere unintended.
telegram_config parse_telegram_config(env_lookup lookup);

/// True only when both halves of the destination are present.
bool telegram_usable(const telegram_config& config);

/// `123456:AA...` -> `123456:***`. A log line may say which bot is configured;
/// it must never contain the secret half.
std::string mask_bot_token(const std::string& token);

/// `https://api.telegram.org/bot<token>/sendMessage`. Empty when the base is
/// not http(s) or the token is empty, so the caller logs one clear error
/// instead of a connection failure with no cause.
std::string send_message_url(const telegram_config& config);

/// Human text for one pending request: which machine, who asked, from where.
/// Plain text only: names are user input and would need escaping in any markup
/// mode, and this message does not need any.
std::string access_request_text(const std::string& device_name,
                                const std::string& requester,
                                const std::string& peer_ip,
                                const std::string& client);

/// `sendMessage` JSON body. Escapes the text itself, so a machine or viewer
/// name containing a quote or a newline cannot break the payload.
std::string send_message_payload(const std::string& chat_id,
                                 const std::string& text);

struct send_outcome {
  bool ok = false;
  uint32_t status = 0;
  /// Telegram's `description` (for `ok:false`) or a transport-level message.
  std::string error;
};

/// Reads a Bot API answer. Success needs both a 2xx status and `"ok":true`:
/// Telegram answers some errors with 200 and `ok:false`, and a proxy can
/// answer 200 with something that is not a Bot API response at all.
send_outcome parse_send_outcome(uint32_t status, const std::string& body);

/// Sends each pending request exactly once, with a bounded retry chain.
///
/// The notifier polls the access-request registry instead of taking a callback
/// in the session controller: a failed network send then cannot stall the
/// approval path, and the notification delay is one tick (1 s) at most.
/// Entries are forgotten as soon as the request leaves the registry
/// (approved, denied or replaced), so the bookkeeping stays bounded by the
/// registry's own pending limit.
class alert_tracker {
 public:
  static constexpr int kMaxAttempts = 3;
  static constexpr uint64_t kRetryDelayMs = 4000;

  struct tick {
    /// Ids whose first (or retry) send is due now.
    std::vector<uint32_t> due;
    /// Ids that used up their attempts during this tick. Reported once.
    std::vector<uint32_t> abandoned;
  };

  /// Reconciles the tracker with the registry's pending list at @p now_ms.
  tick poll(const std::vector<uint32_t>& pending, uint64_t now_ms);
  void delivered(uint32_t id);
  void failed(uint32_t id, uint64_t now_ms);

  /// Tracked ids, including delivered and abandoned ones. Exposed for tests.
  std::size_t tracked() const { return entries_.size(); }

 private:
  struct entry {
    int attempts = 0;
    uint64_t next_try_ms = 0;
    bool delivered = false;
    bool reported = false;
  };
  std::map<uint32_t, entry> entries_;
};

}  // namespace molink::notify
