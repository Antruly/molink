#include "notify/telegram_rules.h"

#include <algorithm>
#include <cctype>
#include <iterator>

#include <nlohmann/json.hpp>

namespace molink::notify {
namespace {

std::string env_or(env_lookup lookup, const char* name,
                   const char* fallback = "") {
  if (lookup == nullptr) return std::string(fallback);
  const char* value = lookup(name);
  return value == nullptr ? std::string(fallback) : std::string(value);
}

std::string trim(std::string text) {
  const auto is_space = [](unsigned char c) { return std::isspace(c) != 0; };
  text.erase(text.begin(), std::find_if_not(text.begin(), text.end(), is_space));
  text.erase(std::find_if_not(text.rbegin(), text.rend(), is_space).base(),
             text.end());
  return text;
}

/// One JSON string literal, quotes included. Telegram text is mostly Chinese
/// and Latin names, so the escape table stays small: quotes, backslashes and
/// the C0 controls that a device name can realistically contain.
std::string json_string(const std::string& value) {
  std::string out;
  out.reserve(value.size() + 2);
  out.push_back('"');
  for (const unsigned char c : value) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          static const char kHex[] = "0123456789abcdef";
          out += "\\u00";
          out.push_back(kHex[(c >> 4) & 0x0f]);
          out.push_back(kHex[c & 0x0f]);
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

std::string bounded(std::string text, std::size_t limit = 200) {
  if (text.size() <= limit) return text;
  text.resize(limit);
  text += "...";
  return text;
}

}  // namespace

telegram_config parse_telegram_config(env_lookup lookup) {
  telegram_config config;
  config.token = trim(env_or(lookup, "MOLINK_TELEGRAM_BOT_TOKEN"));
  config.chat_id = trim(env_or(lookup, "MOLINK_TELEGRAM_CHAT_ID"));
  std::string base =
      trim(env_or(lookup, "MOLINK_TELEGRAM_API_BASE", "https://api.telegram.org"));
  while (!base.empty() && base.back() == '/') base.pop_back();
  config.api_base = base.empty() ? "https://api.telegram.org" : base;

  // A deployment that only sets the token gets the access-request alert: that
  // is the event whose whole point is reaching a phone.
  const std::string events =
      trim(env_or(lookup, "MOLINK_TELEGRAM_EVENTS", "access_request"));
  std::size_t start = 0;
  while (start <= events.size()) {
    const std::size_t comma = events.find(',', start);
    std::string name = trim(events.substr(
        start, comma == std::string::npos ? std::string::npos : comma - start));
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (name == "access_request" || name == "access-request" ||
        name == "access_requests") {
      config.access_requests = true;
    }
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  return config;
}

bool telegram_usable(const telegram_config& config) {
  return !config.token.empty() && !config.chat_id.empty() &&
         config.access_requests;
}

std::string mask_bot_token(const std::string& token) {
  const std::size_t colon = token.find(':');
  if (colon == std::string::npos) return "***";
  return token.substr(0, colon) + ":***";
}

std::string send_message_url(const telegram_config& config) {
  if (config.token.empty()) return std::string();
  if (config.api_base.rfind("https://", 0) != 0 &&
      config.api_base.rfind("http://", 0) != 0) {
    return std::string();
  }
  return config.api_base + "/bot" + config.token + "/sendMessage";
}

std::string access_request_text(const std::string& device_name,
                                const std::string& requester,
                                const std::string& peer_ip,
                                const std::string& client) {
  std::string text = "有人请求连接";
  text += "「";
  text += device_name.empty() ? "这台电脑" : device_name;
  text += "」\n";
  text += "名称：";
  text += requester.empty() ? "未命名设备" : requester;
  text += "\n来源：";
  text += peer_ip.empty() ? "未知地址" : peer_ip;
  text += "\n客户端：";
  text += client.empty() ? "未知" : client;
  text += "\n请在桌面端批准或拒绝。";
  return text;
}

std::string send_message_payload(const std::string& chat_id,
                                 const std::string& text) {
  std::string body = "{\"chat_id\":";
  body += json_string(chat_id);
  body += ",\"text\":";
  body += json_string(text);
  body += ",\"link_preview_options\":{\"is_disabled\":true}}";
  return body;
}

send_outcome parse_send_outcome(uint32_t status, const std::string& body) {
  send_outcome out;
  out.status = status;
  const std::string status_text = "http status " + std::to_string(status);
  if (body.empty()) {
    out.error = "empty Bot API response (" + status_text + ")";
    return out;
  }
  // A proxy or a captive portal can answer with HTML; the caller wants one
  // line, not a parser exception.
  const nlohmann::json answer = nlohmann::json::parse(
      body, /*cb=*/nullptr, /*allow_exceptions=*/false);
  if (answer.is_discarded() || !answer.is_object()) {
    out.error = "invalid Bot API response (" + status_text + ")";
    return out;
  }
  if (status < 200 || status >= 300) {
    std::string description = answer.value("description", std::string());
    if (description.empty()) {
      description = "sendMessage failed (" + status_text + ")";
    }
    out.error = bounded(description);
    return out;
  }
  if (!answer.value("ok", false)) {
    out.error = bounded(
        answer.value("description", std::string("sendMessage was rejected")));
    return out;
  }
  out.ok = true;
  return out;
}

alert_tracker::tick alert_tracker::poll(const std::vector<uint32_t>& pending,
                                        uint64_t now_ms) {
  tick out;
  // Requests leave the registry when the local user answers them (or a second
  // request from the same peer replaces the first). Forget those entries, so
  // the map cannot grow over a long-running host.
  for (auto it = entries_.begin(); it != entries_.end();) {
    const bool live = std::find(pending.begin(), pending.end(), it->first) !=
                      pending.end();
    it = live ? std::next(it) : entries_.erase(it);
  }
  for (const uint32_t id : pending) {
    entry& item = entries_[id];
    if (item.delivered) continue;
    if (item.attempts >= kMaxAttempts) {
      if (!item.reported) {
        out.abandoned.push_back(id);
        item.reported = true;
      }
      continue;
    }
    if (item.next_try_ms <= now_ms) out.due.push_back(id);
  }
  return out;
}

void alert_tracker::delivered(uint32_t id) {
  entry& item = entries_[id];
  item.delivered = true;
  item.attempts = 0;
}

void alert_tracker::failed(uint32_t id, uint64_t now_ms) {
  entry& item = entries_[id];
  ++item.attempts;
  // Linear backoff is enough at this rate: one message per pending request,
  // never a flood, so the retries only need to outlast a DNS or proxy hiccup.
  item.next_try_ms = now_ms + kRetryDelayMs * static_cast<uint64_t>(item.attempts);
}

}  // namespace molink::notify
