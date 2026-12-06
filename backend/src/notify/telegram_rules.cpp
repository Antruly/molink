#include "notify/telegram_rules.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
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
    if (name == "session_event" || name == "session-event" ||
        name == "session_events") {
      config.session_events = true;
    }
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  return config;
}

bool telegram_usable(const telegram_config& config) {
  return !config.token.empty() && !config.chat_id.empty() &&
         (config.access_requests || config.session_events);
}

std::string mask_bot_token(const std::string& token) {
  const std::size_t colon = token.find(':');
  if (colon == std::string::npos) return "***";
  return token.substr(0, colon) + ":***";
}

std::string bot_api_url(const telegram_config& config,
                        const std::string& method) {
  if (config.token.empty() || method.empty()) return std::string();
  if (config.api_base.rfind("https://", 0) != 0 &&
      config.api_base.rfind("http://", 0) != 0) {
    return std::string();
  }
  return config.api_base + "/bot" + config.token + "/" + method;
}

std::string send_message_url(const telegram_config& config) {
  return bot_api_url(config, "sendMessage");
}

telegram_command parse_command(const std::string& text) {
  telegram_command out;
  const std::string trimmed = trim(text);
  if (trimmed.size() < 2 || trimmed.front() != '/') return out;

  std::size_t end = 1;
  while (end < trimmed.size() &&
         !std::isspace(static_cast<unsigned char>(trimmed[end]))) {
    ++end;
  }
  std::string verb = trimmed.substr(1, end - 1);
  // `/approve@my_bot` is what a client autocompletes in a group chat; the
  // suffix names the bot, not the action.
  const std::size_t at = verb.find('@');
  if (at != std::string::npos) verb.resize(at);
  std::transform(verb.begin(), verb.end(), verb.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  if (verb == "approve" || verb == "allow") {
    out.act = telegram_command::action::approve;
  } else if (verb == "deny" || verb == "reject") {
    out.act = telegram_command::action::deny;
  } else {
    return out;
  }

  while (end < trimmed.size() &&
         std::isspace(static_cast<unsigned char>(trimmed[end]))) {
    ++end;
  }
  const std::string number = trimmed.substr(end);
  if (number.empty()) {
    out.act = telegram_command::action::none;
    return out;
  }
  char* parse_end = nullptr;
  const unsigned long parsed = std::strtoul(number.c_str(), &parse_end, 10);
  if (parse_end == nullptr || *parse_end != '\0' || parsed == 0 ||
      parsed > 0xffffffffUL) {
    out.act = telegram_command::action::none;
    return out;
  }
  out.id = static_cast<uint32_t>(parsed);
  return out;
}

std::string access_request_text(const std::string& device_name,
                                const std::string& requester,
                                const std::string& peer_ip,
                                const std::string& client, uint32_t id) {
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
  text += "\n编号：";
  text += std::to_string(id);
  text += "\n回复 /approve ";
  text += std::to_string(id);
  text += " 允许，或 /deny ";
  text += std::to_string(id);
  text += " 拒绝；也可在桌面端处理。";
  return text;
}

namespace {

std::string duration_text(uint64_t ms) {
  if (ms < 1000) return "不到 1 秒";
  const uint64_t seconds = ms / 1000;
  if (seconds < 60) return std::to_string(seconds) + " 秒";
  const uint64_t minutes = seconds / 60;
  if (minutes < 60) {
    const uint64_t rest = seconds % 60;
    return rest == 0 ? std::to_string(minutes) + " 分"
                     : std::to_string(minutes) + " 分 " +
                           std::to_string(rest) + " 秒";
  }
  const uint64_t hours = minutes / 60;
  const uint64_t rest = minutes % 60;
  return rest == 0 ? std::to_string(hours) + " 小时"
                   : std::to_string(hours) + " 小时 " + std::to_string(rest) +
                         " 分";
}

std::string method_text(const std::string& reason) {
  if (reason == "code") return "验证码";
  if (reason == "resume") return "会话令牌";
  if (reason == "totp") return "两步验证码";
  return reason.empty() ? "未知" : bounded(reason, 120);
}

}  // namespace

std::string session_event_text(const std::string& device_name,
                               const session_event& event) {
  std::string text;
  text += "「";
  text += device_name.empty() ? "这台电脑" : device_name;
  text += "」";
  if (event.type == session_event::kind::auth_failed) {
    text += "有登录尝试失败\n";
    text += "来源：";
    text += event.peer_ip.empty() ? "未知地址" : event.peer_ip;
    text += "\n客户端：";
    text += event.client.empty() ? "未知" : bounded(event.client, 64);
    text += "\n方式：";
    text += method_text(event.reason);
    return text;
  }
  text += "会话已断开\n";
  text += "来源：";
  text += event.peer_ip.empty() ? "未知地址" : event.peer_ip;
  text += "\n客户端：";
  text += event.client.empty() ? "未知" : bounded(event.client, 64);
  text += "\n时长：";
  text += duration_text(event.duration_ms);
  text += "\n原因：";
  text += bounded(event.reason.empty() ? "连接关闭" : event.reason, 120);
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

updates_result parse_updates(uint32_t status, const std::string& body,
                             const std::string& chat_id,
                             uint64_t min_message_unix) {
  updates_result out;
  const std::string status_text = "http status " + std::to_string(status);
  if (body.empty()) {
    out.error = "empty getUpdates response (" + status_text + ")";
    return out;
  }
  const nlohmann::json answer = nlohmann::json::parse(
      body, /*cb=*/nullptr, /*allow_exceptions=*/false);
  if (answer.is_discarded() || !answer.is_object()) {
    out.error = "invalid getUpdates response (" + status_text + ")";
    return out;
  }
  if (status < 200 || status >= 300 || !answer.value("ok", false)) {
    out.error = bounded(answer.value(
        "description", std::string("getUpdates failed (" + status_text + ")")));
    return out;
  }
  const auto result = answer.find("result");
  if (result == answer.end() || !result->is_array()) {
    out.error = "getUpdates answer has no result array";
    return out;
  }

  for (const nlohmann::json& update : *result) {
    if (!update.is_object()) continue;
    const int64_t update_id = update.value("update_id", int64_t(0));
    if (update_id > 0) {
      const uint64_t next = update_id + 1;
      if (next > out.next_offset) out.next_offset = next;
    }
    const auto message = update.find("message");
    if (message == update.end() || !message->is_object()) {
      ++out.ignored;
      continue;
    }
    // Only a chat the operator bound may answer. A forwarded message, a bot
    // command in another chat, or a service message is counted, never run.
    std::string from;
    const auto chat = message->find("chat");
    if (chat != message->end() && chat->is_object()) {
      const auto id = chat->find("id");
      if (id != chat->end() && !id->is_null()) {
        from = id->is_string() ? id->get<std::string>()
                               : std::to_string(id->get<int64_t>());
      }
    }
    // A message the Bot API queues while the host is down carries its send
    // time; anything older than the cutoff is backlog, not a fresh answer.
    const int64_t date_signed = message->value("date", int64_t(0));
    const uint64_t date =
        date_signed > 0 ? static_cast<uint64_t>(date_signed) : 0;
    if (from != chat_id || (date > 0 && date < min_message_unix)) {
      ++out.ignored;
      continue;
    }
    const std::string text =
        message->value("text", std::string());
    const telegram_command command = parse_command(text);
    if (command.act == telegram_command::action::none) {
      ++out.ignored;
      continue;
    }
    out.commands.push_back(command);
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
