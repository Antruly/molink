#include "notify/telegram.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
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

}  // namespace

telegram_notifier::telegram_notifier(
    telegram_config config, std::string device_name,
    std::shared_ptr<access_request_registry> registry)
    : config_(std::move(config)),
      device_name_(std::move(device_name)),
      registry_(std::move(registry)) {}

telegram_notifier::~telegram_notifier() { stop(); }

void telegram_notifier::start() {
  if (thread_.joinable()) return;
  if (!telegram_usable(config_) || !registry_) return;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_ = false;
  }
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
  return out;
}

void telegram_notifier::run() {
  while (true) {
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (wake_.wait_for(lock, kPollInterval, [this] { return stop_; })) break;
    }
    if (!registry_) break;

    const std::vector<access_request_info> pending = registry_->list();
    std::vector<uint32_t> ids;
    ids.reserve(pending.size());
    for (const access_request_info& request : pending) ids.push_back(request.id);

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
      const std::string text =
          access_request_text(device_name_, request->name, request->peer_ip,
                              request->client);
      const uint64_t started = steady_ms();
      const send_outcome outcome = send_text(text);
      const uint64_t elapsed = steady_ms() - started;
      if (outcome.ok) {
        tracker_.delivered(id);
        ++sent_;
        diag().log(diag_level::info, "telegram.notify", "alert sent",
                   {{"id", std::to_string(id)},
                    {"peer", request->peer_ip},
                    {"chat", config_.chat_id},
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

send_outcome telegram_notifier::send_text(const std::string& text) const {
  send_outcome out;
  const std::string url = send_message_url(config_);
  if (url.empty()) {
    out.error = "telegram api base or bot token is invalid";
    return out;
  }
  endpoint target;
  std::string error;
  if (!parse_endpoint(url, target, error)) {
    out.error = error;
    return out;
  }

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

  const std::string body = send_message_payload(config_.chat_id, text);
  uvcpp::uvcpp_http_request request = uvcpp::uvcpp_http_request::make_post(
      target.target.c_str(), body.data(), body.size(), "application/json");
  request.set_header("Host", target.host_header);
  request.set_header("User-Agent", "molink/" MOLINK_VERSION);
  request.set_header("Connection", "close");

  uvcpp::uvcpp_http_response response;
  int rc = 0;
#if UVCPP_OPENSSL_ENABLE
  if (target.tls) {
    rc = client.send_wait_ssl(request, response, kRequestTimeoutMs);
  } else {
    rc = client.send_wait(request, response, kRequestTimeoutMs);
  }
#else
  if (target.tls) {
    out.error = "this build has no TLS support";
    return out;
  }
  rc = client.send_wait(request, response, kRequestTimeoutMs);
#endif
  if (rc != 0) {
    out.error = "request to " + target.host + " failed (uv " +
                std::to_string(rc) + ")";
    return out;
  }
  return parse_send_outcome(static_cast<uint32_t>(response.status_code),
                            response.body.to_string());
}

}  // namespace molink::notify
