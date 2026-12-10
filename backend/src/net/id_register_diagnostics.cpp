#include "net/id_register_diagnostics.h"

#include <cstdio>
#include <ctime>
#include <mutex>
#include <string>
#include <utility>

namespace molink {
namespace {

/// Keep a server-provided value inside the `key=value` shape of the log line.
std::string log_token(const std::string& raw, std::size_t max_length) {
  std::string out;
  bool last_underscore = false;
  for (char c : raw) {
    const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9');
    if (alnum || c == '-' || c == '_' || c == '.' || c == ':') {
      out.push_back(c);
      last_underscore = false;
    } else if (!out.empty() && !last_underscore) {
      out.push_back('_');
      last_underscore = true;
    }
    if (out.size() >= max_length) break;
  }
  while (!out.empty() && out.back() == '_') out.pop_back();
  return out;
}

/// The `code=` / `reason=` pair for a failed attempt.
struct failure_shape {
  std::string code;
  std::string reason;
};

/// Classify a failed attempt.
///
/// A reached directory answers with its own error code, which is already the
/// best reason. A transport failure has no HTTP status at all, so the text the
/// HTTP client produced is classified into a short code and kept as `reason`:
/// "connection refused", "network unreachable", "TLS handshake" and a
/// certificate failure are different problems with different fixes, and an
/// operator reading only `code=network` cannot tell them apart.
failure_shape describe_failure(const id_register_attempt& attempt) {
  failure_shape shape;
  if (attempt.transport_ok) {
    shape.code = log_token(attempt.body_code, 64);
    if (shape.code.empty()) shape.code = "http_error";
    return shape;
  }
  const std::string& text = attempt.transport_error;
  const auto mentions = [&text](const char* needle) {
    return text.find(needle) != std::string::npos;
  };
  if (mentions("could not load the server CA file")) {
    // The configured CA path exists in settings but OpenSSL could not read or
    // parse it: a missing/renamed file, an unreadable mode, or a path that is
    // not a PEM. This is a local configuration problem, never a network one,
    // and "network" sent operators looking at the directory.
    shape.code = "ca_missing";
  } else if (mentions("connection refused")) {
    shape.code = "refused";
  } else if (mentions("timed out") || mentions("timeout")) {
    shape.code = "timeout";
  } else if (mentions("network unreachable") || mentions("host unreachable") ||
             mentions("network is down")) {
    shape.code = "unreachable";
  } else if (mentions("certificate check failed")) {
    shape.code = "tls_cert";
  } else if (mentions("TLS handshake")) {
    shape.code = "tls_handshake";
  } else if (mentions("connection reset by peer")) {
    // A keep-alive connection the peer (or a restart) already tore down. It is
    // distinct from "the network is down": the next attempt reaches the same
    // directory fine.
    shape.code = "reset";
  } else if (mentions("connection closed") || mentions("broken pipe")) {
    shape.code = "closed";
  } else {
    shape.code = "network";
  }
  shape.reason = log_token(text, 96);
  return shape;
}

}  // namespace

id_register_diagnostics::id_register_diagnostics(log_sink sink)
    : sink_(std::move(sink)) {
  if (!sink_) {
    sink_ = [](bool warn, const std::string& line) {
      (void)warn;
      std::fprintf(stderr, "%s\n", line.c_str());
      std::fflush(stderr);
    };
  }
}

void id_register_diagnostics::fail(const id_register_attempt& attempt) {
  std::string line;
  log_sink sink;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ++attempts_;
    ++consecutive_failures_;
    last_error_ = format_failure(attempt, attempts_);
    last_error_at_ = now_iso8601_utc();
    line = last_error_;
    sink = sink_;
  }
  // The sink runs outside the lock: it writes to stderr or a test captures it.
  if (sink) sink(true, line);
}

void id_register_diagnostics::succeed(const std::string& device_id,
                                      int status) {
  std::string line;
  log_sink sink;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const int attempts = attempts_ + 1;
    line = format_success(device_id, status, attempts);
    attempts_ = 0;
    consecutive_failures_ = 0;
    last_error_.clear();
    last_error_at_.clear();
    sink = sink_;
  }
  if (sink) sink(false, line);
}

void id_register_diagnostics::heartbeat_failed(
    const std::string& transport_error) {
  std::string line;
  log_sink sink;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ++attempts_;
    line = format_heartbeat_failure(transport_error, attempts_);
    // The registration streak is untouched: a heartbeat failure does not mean
    // the device id is gone, and /api/server's consecutive_failures keeps
    // meaning "registration attempts since the last success".
    sink = sink_;
  }
  if (sink) sink(true, line);
}

void id_register_diagnostics::reset() {
  std::lock_guard<std::mutex> lock(mutex_);
  attempts_ = 0;
  consecutive_failures_ = 0;
  last_error_.clear();
  last_error_at_.clear();
}

id_register_status id_register_diagnostics::status() const {
  std::lock_guard<std::mutex> lock(mutex_);
  id_register_status out;
  out.last_error = last_error_;
  out.last_error_at = last_error_at_;
  out.consecutive_failures = consecutive_failures_;
  return out;
}

std::string id_register_diagnostics::format_failure(
    const id_register_attempt& attempt, int attempt_number) {
  std::string line = "id.register failed status=";
  line += std::to_string(attempt.transport_ok ? attempt.status : 0);
  const failure_shape shape = describe_failure(attempt);
  line += " code=" + shape.code;
  if (!shape.reason.empty()) line += " reason=" + shape.reason;
  if (attempt.retry_after > 0) {
    line += " retry_in=" + std::to_string(attempt.retry_after) + "s";
  }
  line += " attempt=" + std::to_string(attempt_number);
  return line;
}

std::string id_register_diagnostics::format_heartbeat_failure(
    const std::string& transport_error, int attempt_number) {
  id_register_attempt attempt;
  attempt.transport_ok = false;
  attempt.transport_error = transport_error;
  const failure_shape shape = describe_failure(attempt);
  std::string line = "id.heartbeat failed code=" + shape.code;
  if (!shape.reason.empty()) line += " reason=" + shape.reason;
  line += " attempt=" + std::to_string(attempt_number);
  return line;
}

std::string id_register_diagnostics::format_success(const std::string& device_id,
                                                    int status, int attempts) {
  std::string line = "id.register ok device=";
  const std::string device = log_token(device_id, 32);
  line += device.empty() ? std::string("unknown") : device;
  line += " status=" + std::to_string(status);
  line += " attempts=" + std::to_string(attempts);
  return line;
}

std::string id_register_diagnostics::iso8601_utc(std::time_t when) {
  // std::gmtime reuses one static buffer, and the MSVC/MinGW `_s` flavours
  // disagree on argument order; converting under a lock keeps both out.
  static std::mutex time_mutex;
  std::tm parts{};
  {
    std::lock_guard<std::mutex> lock(time_mutex);
    const std::tm* converted = std::gmtime(&when);
    if (converted == nullptr) return std::string();
    parts = *converted;
  }
  char text[32] = {};
  if (std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &parts) == 0) {
    return std::string();
  }
  return std::string(text);
}

std::string id_register_diagnostics::now_iso8601_utc() {
  return iso8601_utc(std::time(nullptr));
}

}  // namespace molink
