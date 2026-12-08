#include "security_settings.h"

#include <string>

namespace molink {
namespace {

std::string trim(const std::string& text) {
  std::size_t begin = 0;
  while (begin < text.size() &&
         (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
          text[begin] == '\n')) {
    ++begin;
  }
  std::size_t end = text.size();
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                         text[end - 1] == '\r' || text[end - 1] == '\n')) {
    --end;
  }
  return text.substr(begin, end - begin);
}

}  // namespace

int resolve_idle_lock_seconds(int configured_seconds, bool explicit_override,
                              int persisted_seconds) {
  if (explicit_override) return configured_seconds;
  if (persisted_seconds >= 0 && persisted_seconds <= kMaxIdleLockSeconds) {
    return persisted_seconds;
  }
  return configured_seconds;
}

std::string security_settings_source(bool explicit_override,
                                     int persisted_seconds, int live_seconds) {
  if (persisted_seconds >= 0 && persisted_seconds == live_seconds) {
    return "user";
  }
  if (explicit_override) return "command_line";
  return "default";
}

security_settings_view read_security_settings(int timeout_seconds,
                                              const std::string& source) {
  security_settings_view view;
  view.idle_lock_seconds = timeout_seconds < 0 ? 0 : timeout_seconds;
  view.lock_on_idle = view.idle_lock_seconds > 0;
  view.source = source;
  return view;
}

uvcpp::uvcpp_json security_settings_json(const security_settings_view& view) {
  uvcpp::uvcpp_json j;
  j["idle_lock_seconds"] = view.idle_lock_seconds;
  j["lock_on_idle"] = view.lock_on_idle;
  j["source"] = view.source;
  return j;
}

security_settings_update_result parse_security_settings_update(
    const std::string& body) {
  security_settings_update_result result;
  if (trim(body).empty()) {
    // A PUT with no body is a request to see the document, not to change it;
    // treating it as "nothing to do" keeps the curl example for GET honest.
    result.status = security_update_status::ok;
    result.message = "no fields to change";
    return result;
  }

  uvcpp::uvcpp_json json;
  const uvcpp::json_status parsed =
      uvcpp::uvcpp_json_parse(body.data(), body.size(), json);
  if (parsed != uvcpp::json_status::OK) {
    result.status = security_update_status::invalid_json;
    result.message = std::string("body is not JSON: ") +
                     uvcpp::json_status_name(parsed);
    return result;
  }
  if (!json.is_object()) {
    result.status = security_update_status::not_object;
    result.message = "body must be a JSON object";
    return result;
  }

  for (auto it = json.begin(); it != json.end(); ++it) {
    const std::string& key = it.key();
    if (key == "idle_lock_seconds") {
      if (!it.value().is_number_integer()) {
        result.status = security_update_status::invalid_idle_lock_seconds;
        result.message = "idle_lock_seconds must be an integer";
        return result;
      }
      const long long seconds = it.value().get<long long>();
      if (seconds < 0 || seconds > kMaxIdleLockSeconds) {
        result.status = security_update_status::invalid_idle_lock_seconds;
        result.message = "idle_lock_seconds must be between 0 and " +
                         std::to_string(kMaxIdleLockSeconds);
        return result;
      }
      result.update.idle_lock_seconds = static_cast<int>(seconds);
      result.update.has_idle_lock_seconds = true;
      continue;
    }
    if (key == "lock_on_idle") {
      if (!it.value().is_boolean()) {
        result.status = security_update_status::invalid_lock_on_idle;
        result.message = "lock_on_idle must be a boolean";
        return result;
      }
      result.update.lock_on_idle = it.value().get<bool>();
      result.update.has_lock_on_idle = true;
      continue;
    }
    result.status = security_update_status::unknown_field;
    result.message = "unknown field: " + key;
    return result;
  }

  result.status = security_update_status::ok;
  return result;
}

bool apply_security_settings_update(const security_settings_update& update,
                                    int current_seconds, int& new_seconds,
                                    std::string& error) {
  if (!update.has_idle_lock_seconds && !update.has_lock_on_idle) {
    new_seconds = current_seconds;
    return true;
  }
  if (update.has_idle_lock_seconds) {
    int seconds = update.idle_lock_seconds;
    if (update.has_lock_on_idle) {
      if (update.lock_on_idle && seconds == 0) {
        // "on" cannot also mean "never".
        error = "lock_on_idle=true conflicts with idle_lock_seconds=0";
        return false;
      }
      if (!update.lock_on_idle && seconds != 0) {
        error = "lock_on_idle=false conflicts with a non-zero "
                "idle_lock_seconds";
        return false;
      }
    }
    new_seconds = seconds;
    return true;
  }
  // Only the boolean was given: false means "never", true means "restore the
  // default" when the current value is the disabled one.
  if (update.lock_on_idle) {
    new_seconds = current_seconds > 0 ? current_seconds
                                      : kDefaultIdleLockSeconds;
  } else {
    new_seconds = 0;
  }
  return true;
}

const char* security_update_status_code(security_update_status status) {
  switch (status) {
    case security_update_status::ok:
      return "ok";
    case security_update_status::invalid_json:
      return "invalid_json";
    case security_update_status::not_object:
      return "invalid_body";
    case security_update_status::unknown_field:
      return "unknown_field";
    case security_update_status::invalid_idle_lock_seconds:
      return "invalid_idle_lock_seconds";
    case security_update_status::invalid_lock_on_idle:
      return "invalid_lock_on_idle";
    case security_update_status::conflict:
      return "conflicting_fields";
  }
  return "invalid_body";
}

security_write_gate check_security_write(bool loopback, bool client_token_ok,
                                         bool session_ok) {
  if (session_ok) return security_write_gate::allowed;
  // The client token never leaves the host, so it is only meaningful to a
  // loopback caller; a remote peer must present a session token.
  if (loopback && client_token_ok) return security_write_gate::allowed;
  return security_write_gate::unauthorized;
}

int security_write_http_status(security_write_gate gate) {
  switch (gate) {
    case security_write_gate::allowed:
      return 200;
    case security_write_gate::unauthorized:
      return 401;
  }
  return 401;
}

}  // namespace molink
