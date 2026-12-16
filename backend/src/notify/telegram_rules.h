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
  /// Event subscription. `access_request` is the default; `session_event`
  /// adds authenticated-session disconnect and failed-sign-in alerts. Unknown
  /// names are ignored and do not enable anything: a typo must not look like a
  /// working subscription.
  bool access_requests = false;
  bool session_events = false;
  /// Host alerts that do not belong to a session: currently the HTTP port
  /// already being taken at startup. Sent once, synchronously, before the
  /// process exits.
  bool alerts = false;
};

/// One thing that happened on the host, independent of the Bot API. Produced
/// on the session thread and queued for the notifier; no credentials, viewer
/// input or screen content is part of it.
struct session_event {
  enum class kind {
    /// A hello was refused because the credential did not verify.
    auth_failed,
    /// A session that had authenticated ended.
    closed,
  };
  kind type = kind::closed;
  std::string peer_ip;
  /// Viewer name from hello (empty when it never got that far).
  std::string client;
  /// "code" / "resume" / "totp" for auth_failed; the transport's close reason
  /// for closed.
  std::string reason;
  /// How long the session was authenticated, in milliseconds.
  uint64_t duration_ms = 0;
};

/// One plain-text message for a session event:
///
///   「zwy-unbuntu26」会话已断开
///   来源：192.168.2.50
///   客户端：办公室电脑
///   时长：3 分 12 秒
///   原因：peer closed (1000)
///
/// The failed-sign-in form names the method instead of a duration:
///
///   「zwy-unbuntu26」有登录尝试失败
///   来源：192.168.2.50
///   方式：验证码
std::string session_event_text(const std::string& device_name,
                               const session_event& event);

/// The startup failure alert when the HTTP port is already held by another
/// process:
///
///   「zwy-unbuntu26」启动失败
///   原因：端口 28418 已被占用，另一个实例可能正在运行。
///   本次没有开始监听。
std::string port_busy_alert_text(const std::string& device_name, int port);

/// The shutdown alert sent while a running host stops gracefully:
///
///   「zwy-unbuntu26」服务已停止
///   原因：收到停止信号 SIGTERM (15)。
///   宿主已退出，远程连接会随之断开。
///
/// A crash cannot send this; it is the "service went away" notice for the
/// stops the process still controls (signal, parent process exiting).
std::string host_stopped_alert_text(const std::string& device_name,
                                    const std::string& reason);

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

/// `https://api.telegram.org/bot<token>/<method>`. Empty for the same reasons
/// as send_message_url(); `method` is a fixed literal chosen by the caller,
/// never text from the wire.
std::string bot_api_url(const telegram_config& config,
                        const std::string& method);

/// Human text for one pending request: which machine, who asked, from where,
/// and the two commands that answer it. Plain text only: names are user input
/// and would need escaping in any markup mode, and this message does not need
/// any.
std::string access_request_text(const std::string& device_name,
                                const std::string& requester,
                                const std::string& peer_ip,
                                const std::string& client, uint32_t id);

/// One answer typed in the bound chat:
///   `/approve 3` or `/deny 3`, optionally `/approve@botname 3`.
/// Anything else (free text, a command with a non-numeric or out-of-range id)
/// returns action::none, so a typo cannot approve the wrong request.
struct telegram_command {
  enum class action { none, approve, deny };
  action act = action::none;
  uint32_t id = 0;
};

telegram_command parse_command(const std::string& text);

/// One `/bind <code>` typed in a private chat while no chat is bound yet.
/// Presenting the code printed at startup is what makes that chat the alert
/// destination; the code is what keeps a stranger who found the bot from
/// binding their own chat and then approving their own access requests.
struct bind_request {
  std::string chat_id;
  std::string code;
};

/// `/bind 123456`, optionally `/bind@botname 123456` (the suffix Telegram adds
/// when the command is chosen from a menu). Returns the six digits, or an
/// empty string for anything else: free text, a wrong length, a different
/// command.
std::string parse_bind_command(const std::string& text);

/// A `getUpdates` answer scanned while no chat is bound. Only messages in
/// private chats count: a group member must not be able to bind the host's
/// alerts into a room by typing the code. Everything else advances the offset
/// and is counted in `ignored`, exactly like parse_updates().
struct bind_scan {
  bool ok = false;
  std::string error;
  uint64_t next_offset = 0;
  std::vector<bind_request> requests;
  uint32_t ignored = 0;
};

/// Parses a `getUpdates` answer for binding. @p min_message_unix drops the
/// backlog queued while the host was down, so a code that was valid before a
/// restart is not replayed into a new one.
bind_scan scan_bind_updates(uint32_t status, const std::string& body,
                            uint64_t min_message_unix);

/// True when the notifier has enough to run: a bot token and at least one
/// known event. A missing chat id is not an error any more; start() opens the
/// binding flow and the first `/bind <code>` fills it in.
bool telegram_startable(const telegram_config& config);

/// One inline-keyboard press: the answer to an alert message, carrying a
/// one-shot token instead of a typed command.
///
/// The token is what makes a button press unforgeable and unreplayable: it is
/// minted per alert, bound to the request id, and consumed by the first press.
/// The chat id alone would not be enough, because a forwarded message keeps
/// the original keyboard but not the authority to answer.
struct approval_callback {
  /// `callback_query.id`, echoed back to answer the client's spinner.
  std::string query_id;
  telegram_command::action act = telegram_command::action::none;
  uint32_t id = 0;
  std::string nonce;
  /// Message the keyboard is attached to; 0 when the update omitted it.
  int64_t message_id = 0;
};

/// `ap|<id>|<nonce>` or `dn|<id>|<nonce>`. Telegram caps callback_data at
/// 64 bytes, and the nonce is fixed at 16 hex characters.
std::string approval_callback_data(telegram_command::action action, uint32_t id,
                                   const std::string& nonce);

/// Parses callback_data produced by approval_callback_data(); anything else
/// yields action::none, so a crafted button cannot name its own request.
approval_callback parse_approval_callback(const std::string& data);

/// One incoming update after filtering. Only text messages and button presses
/// from the bound chat become commands; everything else advances the offset
/// and is counted.
struct updates_result {
  bool ok = false;
  std::string error;
  /// Value for the next getUpdates call (highest update_id + 1); 0 when the
  /// answer carried no updates.
  uint64_t next_offset = 0;
  std::vector<telegram_command> commands;
  std::vector<approval_callback> callbacks;
  /// Non-command messages from the bound chat, and all messages from other
  /// chats. Reported once per batch, never answered.
  uint32_t ignored = 0;
};

/// Parses a `getUpdates` answer. @p chat_id is the only chat whose messages
/// are accepted; @p min_message_unix drops a backlog (messages older than the
/// given epoch second) that was queued while the host was down, so a restart
/// cannot replay an old approval.
updates_result parse_updates(uint32_t status, const std::string& body,
                             const std::string& chat_id,
                             uint64_t min_message_unix);

/// `reply_markup` with the two approvals. The data strings are built here, so
/// the caller never hand-writes JSON and the 64-byte callback_data limit is
/// checked in one place.
std::string approval_keyboard(const std::string& nonce, uint32_t id);

/// `sendMessage` JSON body. Escapes the text itself, so a machine or viewer
/// name containing a quote or a newline cannot break the payload. A non-empty
/// @p reply_markup is embedded verbatim (it is produced by approval_keyboard,
/// never by the wire).
std::string send_message_payload(const std::string& chat_id,
                                 const std::string& text,
                                 const std::string& reply_markup = {});

/// `answerCallbackQuery` JSON body: stops the client-side spinner and shows
/// @p text. @p alert makes Telegram show it as a modal, for answers that came
/// too late to matter.
std::string answer_callback_payload(const std::string& query_id,
                                    const std::string& text, bool alert);

/// `editMessageReplyMarkup` JSON body that removes the keyboard from a
/// decided alert, so the buttons cannot be pressed again from chat history.
std::string clear_keyboard_payload(const std::string& chat_id,
                                   int64_t message_id);

struct send_outcome {
  bool ok = false;
  uint32_t status = 0;
  /// `result.message_id` of the sent message, or 0 when the answer did not
  /// carry one.
  int64_t message_id = 0;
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

/// One-shot tokens behind the alert buttons.
///
/// A ticket exists only for an alert that was actually delivered, is bound to
/// that request id, and dies when the request leaves the registry, when it is
/// pressed, or after kLifetimeMs, whichever comes first. Keeping it here (not
/// in the registry) means the approval path never has to know that Telegram
/// exists.
class approval_tickets {
 public:
  static constexpr uint64_t kLifetimeMs = 10 * 60 * 1000;

  enum class outcome {
    /// Token matched a live ticket and has been consumed.
    accepted,
    /// No ticket for this id (never delivered, already pressed, or forgotten).
    unknown,
    /// The ticket was issued too long ago; it has been dropped.
    expired,
  };

  void issue(uint32_t id, std::string nonce, int64_t message_id,
             uint64_t now_ms);

  /// Consumes the ticket. On `accepted`, @p message_id receives the alert
  /// message the keyboard belongs to (0 when Telegram did not report one).
  outcome redeem(uint32_t id, const std::string& nonce, uint64_t now_ms,
                 int64_t& message_id);

  /// Drops tickets for requests that are no longer pending.
  void forget(const std::vector<uint32_t>& pending);

  std::size_t size() const { return entries_.size(); }

 private:
  struct entry {
    std::string nonce;
    uint64_t issued_ms = 0;
    int64_t message_id = 0;
  };
  std::map<uint32_t, entry> entries_;
};

}  // namespace molink::notify
