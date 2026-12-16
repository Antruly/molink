#include "notify/telegram.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <future>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include <uv.h>

#include <web/uvcpp_http_client.h>
#include <web/uvcpp_http_request.h>
#include <web/uvcpp_http_response.h>

#if UVCPP_OPENSSL_ENABLE
#include <ssl/uvcpp_ssl_context.h>
#endif

#include "access_requests.h"
#include "diag_log.h"
#include "version.h"

namespace molink::notify {
namespace {

constexpr int kConnectTimeoutMs = 10000;
constexpr int kRequestTimeoutMs = 10000;
/// One tick is long enough that a notification never competes with the desktop
/// dialog for the user's attention, and short enough to reach a phone while the
/// request is still pending.
constexpr auto kPollInterval = std::chrono::seconds(1);
/// Commands are polled less often than alerts: a human answers in minutes,
/// while an access request should reach the phone within a second. Short
/// polling (timeout=0) keeps the same thread free to send an alert in between.
constexpr uint64_t kUpdatesIntervalMs = 3000;
/// A message older than this was queued while the host was down; answering it
/// after a restart would act on a request the user already decided.
constexpr uint64_t kCommandBacklogSeconds = 120;
/// The loop applies an approval synchronously; it needs one event-loop turn,
/// not a network round trip, so two seconds only covers a wedged loop.
constexpr auto kCommandWait = std::chrono::seconds(2);
/// Four sends are already up to 40 s of timeout in one tick; a longer backlog
/// is drained over the following ticks instead of starving the approval poll.
constexpr std::size_t kEventsPerTick = 4;
/// Wrong `/bind` codes in a row before the code is replaced. Five is enough for
/// a typo and short enough that guessing six digits stays impractical.
constexpr uint32_t kBindMaxFailures = 5;

struct endpoint {
  bool tls = false;
  std::string host;
  std::string host_header;
  std::string target;
  int port = 0;
};

/// The smallest HTTP(S) split needed for one Bot API call. It deliberately
/// does not follow redirects: api.telegram.org answers in place, and a
/// redirect to somewhere else would be a misconfigured base, not a route.
bool parse_endpoint(const std::string& url, endpoint& out, std::string& error) {
  std::size_t start = 0;
  if (url.rfind("https://", 0) == 0) {
    out.tls = true;
    out.port = 443;
    start = 8;
  } else if (url.rfind("http://", 0) == 0) {
    out.tls = false;
    out.port = 80;
    start = 7;
  } else {
    error = "telegram api base must start with http:// or https://";
    return false;
  }
  const std::size_t slash = url.find('/', start);
  std::string authority =
      url.substr(start, slash == std::string::npos ? std::string::npos
                                                   : slash - start);
  out.target = slash == std::string::npos ? std::string("/") : url.substr(slash);
  if (authority.empty()) {
    error = "telegram api base has no host";
    return false;
  }
  std::string port_text;
  if (authority.front() == '[') {
    const std::size_t close = authority.find(']');
    if (close == std::string::npos) {
      error = "telegram api base has an unterminated IPv6 host";
      return false;
    }
    out.host = authority.substr(1, close - 1);
    if (close + 1 < authority.size() && authority[close + 1] == ':') {
      port_text = authority.substr(close + 2);
    }
  } else {
    const std::size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
      out.host = authority.substr(0, colon);
      port_text = authority.substr(colon + 1);
    } else {
      out.host = authority;
    }
  }
  if (out.host.empty()) {
    error = "telegram api base has no host";
    return false;
  }
  if (!port_text.empty()) {
    char* end = nullptr;
    const long parsed = std::strtol(port_text.c_str(), &end, 10);
    if (end == nullptr || *end != '\0' || parsed <= 0 || parsed > 65535) {
      error = "telegram api base has an invalid port";
      return false;
    }
    out.port = static_cast<int>(parsed);
  }
  out.host_header = out.host;
  if (out.port != (out.tls ? 443 : 80)) {
    out.host_header += ":" + std::to_string(out.port);
  }
  return true;
}

uint64_t steady_ms() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

/// 64 random bits as 16 lowercase hex characters. The token is only ever seen
/// by Telegram and by the person holding the phone, so 64 bits plus the chat
/// binding is far more than a guess can cover.
std::string make_nonce() {
  static constexpr char kHex[] = "0123456789abcdef";
  static std::mt19937_64 rng{std::random_device{}()};
  const uint64_t bits = rng();
  std::string out(16, '0');
  for (int i = 0; i < 16; ++i) out[i] = kHex[(bits >> (i * 4)) & 0x0f];
  return out;
}

/// Six digits for the `/bind` flow. `random_device` rather than the nonce RNG
/// above: the code is short and must not be predictable from any other value
/// this process printed.
std::string make_bind_code() {
  static std::mt19937 rng{std::random_device{}()};
  std::uniform_int_distribution<int> digit(0, 999999);
  std::string out = std::to_string(digit(rng));
  return std::string(6 - std::min<std::size_t>(6, out.size()), '0') + out;
}

struct http_answer {
  bool transport_ok = false;
  uint32_t status = 0;
  std::string body;
  std::string error;
};

/// One Bot API call on the notifier thread. @p payload null means GET.
http_answer http_call(const std::string& url, const std::string* payload,
                      int request_timeout_ms) {
  http_answer out;
  endpoint target;
  if (!parse_endpoint(url, target, out.error)) return out;

#if UVCPP_OPENSSL_ENABLE
  uvcpp::uvcpp_ssl_context tls_context(uvcpp::tls_mode::CLIENT);
  tls_context.set_verify_mode(uvcpp::tls_verify_mode::PEER_STRICT);
#endif
  uvcpp::uvcpp_http_client client;
#if UVCPP_OPENSSL_ENABLE
  if (target.tls) client.set_ssl_context(&tls_context);
#endif

  const int connected =
      client.connect_wait(target.host.c_str(), target.port, kConnectTimeoutMs);
  if (connected != 0) {
    out.error = "connect to " + target.host + " failed (uv " +
                std::to_string(connected) + ")";
    return out;
  }

  uvcpp::uvcpp_http_request request =
      payload != nullptr
          ? uvcpp::uvcpp_http_request::make_post(
                target.target.c_str(), payload->data(), payload->size(),
                "application/json")
          : uvcpp::uvcpp_http_request::make_get(target.target.c_str());
  request.set_header("Host", target.host_header);
  request.set_header("User-Agent", "molink/" MOLINK_VERSION);
  request.set_header("Connection", "close");

  uvcpp::uvcpp_http_response response;
  int rc = 0;
#if UVCPP_OPENSSL_ENABLE
  if (target.tls) {
    rc = client.send_wait_ssl(request, response, request_timeout_ms);
  } else {
    rc = client.send_wait(request, response, request_timeout_ms);
  }
#else
  if (target.tls) {
    out.error = "this build has no TLS support";
    return out;
  }
  rc = client.send_wait(request, response, request_timeout_ms);
#endif
  if (rc != 0) {
    out.error = "request to " + target.host + " failed (uv " +
                std::to_string(rc) + ")";
    return out;
  }
  out.transport_ok = true;
  out.status = static_cast<uint32_t>(response.status_code);
  out.body = response.body.to_string();
  return out;
}

}  // namespace

bool send_alert_sync(const telegram_config& config, const std::string& text,
                     std::string& error, int timeout_ms) {
  if (config.token.empty() || config.chat_id.empty()) {
    error = "telegram alert destination is not configured";
    return false;
  }
  const std::string url = send_message_url(config);
  if (url.empty()) {
    error = "telegram api base or bot token is invalid";
    return false;
  }
  const std::string body = send_message_payload(config.chat_id, text, "");
  const int timeout = timeout_ms > 0 ? timeout_ms : kRequestTimeoutMs;
  const http_answer answer = http_call(url, &body, timeout);
  if (!answer.transport_ok) {
    error = answer.error;
    return false;
  }
  const send_outcome outcome = parse_send_outcome(answer.status, answer.body);
  if (!outcome.ok) {
    error = outcome.error.empty()
                ? "telegram api answered status " + std::to_string(outcome.status)
                : outcome.error;
    return false;
  }
  return true;
}

telegram_notifier::telegram_notifier(
    telegram_config config, std::string device_name,
    std::shared_ptr<access_request_registry> registry,
    std::shared_ptr<session_event_queue> events, loop_post post_to_loop,
    std::function<bool(const std::string&)> save_chat)
    : config_(std::move(config)),
      device_name_(std::move(device_name)),
      registry_(std::move(registry)),
      events_(std::move(events)),
      post_(std::move(post_to_loop)),
      save_chat_(std::move(save_chat)) {
  chat_id_ = config_.chat_id;
  // No chat yet means the startup line (or the local page) must hand out a
  // code before anything can be delivered.
  if (chat_id_.empty() && !config_.token.empty()) bind_code_ = make_bind_code();
}

telegram_notifier::~telegram_notifier() { stop(); }

std::string telegram_notifier::chat_id() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return chat_id_;
}

std::string telegram_notifier::bind_code() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return bind_code_;
}

void telegram_notifier::start() {
  if (thread_.joinable()) return;
  if (!telegram_startable(config_)) return;
  if (!registry_ && !(events_ && config_.session_events)) return;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_ = false;
  }
  const uint64_t now_unix = static_cast<uint64_t>(std::time(nullptr));
  command_min_unix_ =
      now_unix > kCommandBacklogSeconds ? now_unix - kCommandBacklogSeconds : 0;
  last_poll_ms_ = 0;
  thread_ = std::thread([this] { run(); });
}

void telegram_notifier::stop() {
  if (!thread_.joinable()) return;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_ = true;
  }
  wake_.notify_all();
  thread_.join();
}

telegram_notifier::counters telegram_notifier::snapshot() const {
  counters out;
  out.sent = sent_.load();
  out.failed = failed_.load();
  out.abandoned = abandoned_.load();
  out.commands = commands_.load();
  out.approved = approved_.load();
  out.denied = denied_.load();
  out.ignored = ignored_.load();
  out.events_sent = events_sent_.load();
  out.events_failed = events_failed_.load();
  out.events_dropped = events_dropped_.load();
  out.callbacks = callbacks_.load();
  out.callbacks_stale = callbacks_stale_.load();
  out.binds = binds_.load();
  return out;
}

void telegram_notifier::run() {
  while (true) {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (wake_.wait_for(lock, kPollInterval, [this] { return stop_; })) break;
    }
    if (!registry_ && !events_) break;

    if (chat_id().empty()) {
      // Binding flow: nothing can be delivered until a chat presents the code.
      // Session events that happen meanwhile have no destination and are
      // dropped rather than announced late.
      drop_session_events();
      const uint64_t bind_tick = steady_ms();
      if (bind_tick - last_poll_ms_ >= kUpdatesIntervalMs) {
        last_poll_ms_ = bind_tick;
        poll_bind_updates();
      }
      continue;
    }

    send_session_events();
    if (!registry_ || !config_.access_requests) continue;

    const uint64_t tick_now = steady_ms();
    if (tick_now - last_poll_ms_ >= kUpdatesIntervalMs) {
      last_poll_ms_ = tick_now;
      poll_updates();
    }

    const std::vector<access_request_info> pending = registry_->list();
    std::vector<uint32_t> ids;
    ids.reserve(pending.size());
    for (const access_request_info& request : pending) ids.push_back(request.id);
    // Answered or replaced requests can no longer be approved from the chat.
    tickets_.forget(ids);

    const uint64_t now = steady_ms();
    const alert_tracker::tick due = tracker_.poll(ids, now);
    for (const uint32_t id : due.abandoned) {
      ++abandoned_;
      diag().log(diag_level::warn, "telegram.notify", "gave up on alert",
                 {{"id", std::to_string(id)},
                  {"attempts", std::to_string(alert_tracker::kMaxAttempts)}});
    }
    for (const uint32_t id : due.due) {
      const access_request_info* request = nullptr;
      for (const access_request_info& candidate : pending) {
        if (candidate.id == id) {
          request = &candidate;
          break;
        }
      }
      if (request == nullptr) continue;
      const std::string text = access_request_text(
          device_name_, request->name, request->peer_ip, request->client, id);
      // A fresh token per attempt: a retry is a new message, and the previous
      // attempt's keyboard (if it ever arrived) was never recorded as live.
      const std::string nonce = make_nonce();
      const std::string keyboard = approval_keyboard(nonce, id);
      const uint64_t started = steady_ms();
      const send_outcome outcome = send_text(text, keyboard);
      const uint64_t elapsed = steady_ms() - started;
      if (outcome.ok) {
        tracker_.delivered(id);
        tickets_.issue(id, nonce, outcome.message_id, steady_ms());
        ++sent_;
        diag().log(diag_level::info, "telegram.notify", "alert sent",
                   {{"id", std::to_string(id)},
                    {"peer", request->peer_ip},
                    {"chat", chat_id()},
                    {"status", std::to_string(outcome.status)},
                    {"ms", std::to_string(elapsed)}});
      } else {
        const uint64_t now_after = steady_ms();
        tracker_.failed(id, now_after);
        ++failed_;
        diag().log(diag_level::warn, "telegram.notify", "alert failed",
                   {{"id", std::to_string(id)},
                    {"peer", request->peer_ip},
                    {"status", std::to_string(outcome.status)},
                    {"error", outcome.error},
                    {"ms", std::to_string(elapsed)}});
      }
    }
  }
}

void telegram_notifier::send_session_events() {
  if (!events_ || !config_.session_events) return;
  const std::vector<session_event> batch = events_->take(kEventsPerTick);
  for (const session_event& event : batch) {
    const char* kind = event.type == session_event::kind::auth_failed
                           ? "auth_failed"
                           : "closed";
    if (!gate_.allow(event, steady_ms())) {
      ++events_dropped_;
      continue;
    }
    const uint64_t started = steady_ms();
    const send_outcome outcome =
        send_text(session_event_text(device_name_, event));
    const uint64_t elapsed = steady_ms() - started;
    if (outcome.ok) {
      ++events_sent_;
      diag().log(diag_level::info, "telegram.event", kind,
                 {{"peer", event.peer_ip},
                  {"chat", chat_id()},
                  {"status", std::to_string(outcome.status)},
                  {"ms", std::to_string(elapsed)}});
    } else {
      ++events_failed_;
      diag().log(diag_level::warn, "telegram.event", kind,
                 {{"peer", event.peer_ip},
                  {"status", std::to_string(outcome.status)},
                  {"error", outcome.error},
                  {"ms", std::to_string(elapsed)}});
    }
  }
}

send_outcome telegram_notifier::send_text(const std::string& text,
                                          const std::string& reply_markup) const {
  send_outcome out;
  const std::string url = send_message_url(config_);
  if (url.empty()) {
    out.error = "telegram api base or bot token is invalid";
    return out;
  }
  const std::string body =
      send_message_payload(chat_id(), text, reply_markup);
  const http_answer answer = http_call(url, &body, kRequestTimeoutMs);
  if (!answer.transport_ok) {
    out.error = answer.error;
    return out;
  }
  return parse_send_outcome(answer.status, answer.body);
}

void telegram_notifier::drop_session_events() {
  if (!events_) return;
  const std::vector<session_event> batch = events_->take(kEventsPerTick);
  if (batch.empty()) return;
  events_dropped_ += batch.size();
  diag().log(diag_level::info, "telegram.event", "dropped while binding",
             {{"count", std::to_string(batch.size())}});
}

void telegram_notifier::poll_bind_updates() {
  const std::string url = bot_api_url(config_, "getUpdates") +
                          "?timeout=0&limit=20&offset=" +
                          std::to_string(update_offset_);
  const http_answer answer = http_call(url, nullptr, kRequestTimeoutMs);
  if (!answer.transport_ok) {
    diag().log(diag_level::warn, "telegram.bind", "getUpdates failed",
               {{"error", answer.error}});
    return;
  }
  const bind_scan batch =
      scan_bind_updates(answer.status, answer.body, command_min_unix_);
  if (!batch.ok) {
    diag().log(diag_level::warn, "telegram.bind", "getUpdates rejected",
               {{"status", std::to_string(answer.status)},
                {"error", batch.error}});
    return;
  }
  if (batch.next_offset > 0) update_offset_ = batch.next_offset;
  if (batch.ignored > 0) ignored_ += batch.ignored;
  for (const bind_request& request : batch.requests) {
    const std::string expected = bind_code();
    if (expected.empty()) break;
    if (request.code != expected) {
      ++bind_failures_;
      if (bind_failures_ >= kBindMaxFailures) {
        // Rotate instead of answering: a stranger walking the six digits must
        // not be able to keep guessing against one code.
        bind_failures_ = 0;
        std::string rotated;
        {
          std::lock_guard<std::mutex> lock(mutex_);
          bind_code_ = make_bind_code();
          rotated = bind_code_;
        }
        diag().log(diag_level::warn, "telegram.bind", "code rotated",
                   {{"chat", request.chat_id},
                    {"attempts", std::to_string(kBindMaxFailures)}});
        std::fprintf(stderr, "molink: telegram bind code is now %s\n",
                     rotated.c_str());
      } else {
        diag().log(diag_level::warn, "telegram.bind", "wrong code",
                   {{"chat", request.chat_id}});
      }
      continue;
    }
    bind_chat(request.chat_id);
    break;
  }
}

void telegram_notifier::bind_chat(const std::string& chat) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    chat_id_ = chat;
    bind_code_.clear();
  }
  bind_failures_ = 0;
  ++binds_;
  bool saved = false;
  std::string error;
  if (save_chat_) {
    saved = save_chat_(chat);
    if (!saved) {
      // The binding still applies to this run; the next start asks for the
      // code again, so a read-only profile does not look configured.
      error = "not saved";
    }
  }
  diag().log(saved || !save_chat_ ? diag_level::info : diag_level::warn,
             "telegram.bind", "bound",
             {{"chat", chat}, {"saved", saved ? "yes" : "no"}});
  const send_outcome outcome =
      send_text("已绑定 moLink 通知到本对话。\n"
                "连接请求会推到这里，可直接点按按钮或回复 /approve、/deny。");
  diag().log(outcome.ok ? diag_level::info : diag_level::warn, "telegram.bind",
             outcome.ok ? "confirmation sent" : "confirmation failed",
             {{"chat", chat},
              {"status", std::to_string(outcome.status)},
              {"error", outcome.error}});
}

void telegram_notifier::poll_updates() {
  const std::string url = bot_api_url(config_, "getUpdates") +
                          "?timeout=0&limit=20&offset=" +
                          std::to_string(update_offset_);
  const http_answer answer = http_call(url, nullptr, kRequestTimeoutMs);
  if (!answer.transport_ok) {
    diag().log(diag_level::warn, "telegram.command", "getUpdates failed",
               {{"error", answer.error}});
    return;
  }
  const updates_result batch = parse_updates(
      answer.status, answer.body, chat_id(), command_min_unix_);
  if (!batch.ok) {
    // 401/409 and a proxy page are operator problems; one line, then keep
    // quiet until the next poll instead of spamming the diag log.
    diag().log(diag_level::warn, "telegram.command", "getUpdates rejected",
               {{"status", std::to_string(answer.status)},
                {"error", batch.error}});
    return;
  }
  if (batch.next_offset > 0) update_offset_ = batch.next_offset;
  if (batch.ignored > 0) {
    ignored_ += batch.ignored;
    diag().log(diag_level::info, "telegram.command", "ignored messages",
               {{"count", std::to_string(batch.ignored)}});
  }
  for (const telegram_command& command : batch.commands) {
    ++commands_;
    const bool approve = command.act == telegram_command::action::approve;
    const bool applied = apply_command(command.act, command.id);
    if (applied) {
      if (approve) {
        ++approved_;
      } else {
        ++denied_;
      }
    }
    diag().log(applied ? diag_level::info : diag_level::warn, "telegram.command",
               approve ? "approve" : "deny",
               {{"id", std::to_string(command.id)},
                {"chat", chat_id()},
                {"result", applied ? "ok" : "missing"}});
    confirm_command(command.act, command.id, applied);
  }
  for (const approval_callback& callback : batch.callbacks) {
    ++callbacks_;
    handle_callback(callback);
  }
}

void telegram_notifier::handle_callback(const approval_callback& callback) {
  int64_t message_id = 0;
  const approval_tickets::outcome ticket =
      tickets_.redeem(callback.id, callback.nonce, steady_ms(), message_id);
  const bool approve = callback.act == telegram_command::action::approve;
  if (ticket != approval_tickets::outcome::accepted) {
    ++callbacks_stale_;
    const bool expired = ticket == approval_tickets::outcome::expired;
    diag().log(diag_level::warn, "telegram.command", "button",
               {{"id", std::to_string(callback.id)},
                {"chat", chat_id()},
                {"result", expired ? "expired" : "missing"}});
    answer_callback(callback,
                    "请求 #" + std::to_string(callback.id) +
                        (expired ? " 的按钮已过期，请在桌面端处理。"
                                 : " 已不存在或已被处理。"),
                    /*alert=*/true);
    return;
  }

  const bool applied = apply_command(callback.act, callback.id);
  if (applied) {
    if (approve) {
      ++approved_;
    } else {
      ++denied_;
    }
  }
  diag().log(applied ? diag_level::info : diag_level::warn, "telegram.command",
             approve ? "approve" : "deny",
             {{"id", std::to_string(callback.id)},
              {"chat", chat_id()},
              {"result", applied ? "ok" : "missing"},
              {"via", "button"}});
  std::string text;
  if (!applied) {
    text = "请求 #" + std::to_string(callback.id) + " 已不存在或已被处理。";
  } else if (approve) {
    text = "已允许连接请求 #" + std::to_string(callback.id) + "。";
  } else {
    text = "已拒绝连接请求 #" + std::to_string(callback.id) + "。";
  }
  answer_callback(callback, text, /*alert=*/!applied);

  // Strip the keyboard from the decided message so it cannot be pressed again
  // from chat history. When the send answer carried no message id, the update
  // still names the message the button belongs to.
  if (message_id <= 0) message_id = callback.message_id;
  if (message_id > 0) clear_keyboard(message_id);
}

void telegram_notifier::answer_callback(const approval_callback& callback,
                                        const std::string& text, bool alert) {
  const std::string url = bot_api_url(config_, "answerCallbackQuery");
  const std::string body =
      answer_callback_payload(callback.query_id, text, alert);
  if (url.empty() || body.empty()) return;
  const http_answer answer = http_call(url, &body, kRequestTimeoutMs);
  const send_outcome outcome =
      answer.transport_ok ? parse_send_outcome(answer.status, answer.body)
                          : send_outcome{false, 0, 0, answer.error};
  if (!outcome.ok) {
    diag().log(diag_level::warn, "telegram.command", "button answer failed",
               {{"id", std::to_string(callback.id)},
                {"status", std::to_string(outcome.status)},
                {"error", outcome.error}});
  }
}

void telegram_notifier::clear_keyboard(int64_t message_id) {
  const std::string url = bot_api_url(config_, "editMessageReplyMarkup");
  const std::string body = clear_keyboard_payload(chat_id(), message_id);
  if (url.empty() || body.empty()) return;
  const http_answer answer = http_call(url, &body, kRequestTimeoutMs);
  const send_outcome outcome =
      answer.transport_ok ? parse_send_outcome(answer.status, answer.body)
                          : send_outcome{false, 0, 0, answer.error};
  if (!outcome.ok) {
    // The decision already happened; a leftover keyboard only means a second
    // press will be answered as missing, so this stays a warning.
    diag().log(diag_level::warn, "telegram.command", "button cleanup failed",
               {{"message", std::to_string(message_id)},
                {"status", std::to_string(outcome.status)},
                {"error", outcome.error}});
  }
}

bool telegram_notifier::apply_command(telegram_command::action action,
                                      uint32_t id) {
  if (!post_ || !registry_) return false;
  auto promise = std::make_shared<std::promise<bool>>();
  std::future<bool> result = promise->get_future();
  std::shared_ptr<access_request_registry> registry = registry_;
  const bool approve = action == telegram_command::action::approve;
  post_([registry, id, approve, promise] {
    const bool ok = approve ? registry->approve(id) : registry->deny(id);
    promise->set_value(ok);
  });
  if (result.wait_for(kCommandWait) != std::future_status::ready) return false;
  return result.get();
}

void telegram_notifier::confirm_command(telegram_command::action action,
                                        uint32_t id, bool ok) {
  std::string text;
  if (!ok) {
    text = "请求 #" + std::to_string(id) + " 已不存在或已被处理。";
  } else if (action == telegram_command::action::approve) {
    text = "已允许连接请求 #" + std::to_string(id) + "。";
  } else {
    text = "已拒绝连接请求 #" + std::to_string(id) + "。";
  }
  const send_outcome outcome = send_text(text);
  if (!outcome.ok) {
    diag().log(diag_level::warn, "telegram.command", "confirmation failed",
               {{"id", std::to_string(id)},
                {"status", std::to_string(outcome.status)},
                {"error", outcome.error}});
  }
}

}  // namespace molink::notify
