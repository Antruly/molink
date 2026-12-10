#pragma once

#include <ctime>
#include <functional>
#include <mutex>
#include <string>

namespace molink {

/// Outcome of one attempt to register this core with the directory.
struct id_register_attempt {
  /// False when no HTTP response was received (DNS/connect/send failure).
  bool transport_ok = false;
  int status = 0;
  /// Sanitized directory code (see `directory_http_result::body_code`).
  std::string body_code;
  /// `Retry-After` seconds; 0 when the directory did not send one.
  int retry_after = 0;
  /// Transport error text. It is classified into a short `code=` (`refused`,
  /// `timeout`, `unreachable`, `tls_cert`, `tls_handshake`, `network`) and kept,
  /// sanitized, as the line's `reason=` so the operator sees what the client
  /// actually reported.
  std::string transport_error;
};

/// What `/api/server` reports about ID registration.
struct id_register_status {
  std::string last_error;
  /// ISO-8601 UTC timestamp of `last_error`; empty after a success.
  std::string last_error_at;
  int consecutive_failures = 0;
};

/// Builds the one-line `id.register ...` diagnostic for every registration
/// attempt and keeps the state the settings panel shows.
///
/// A registration attempt happens at most once per retry interval (2-30 s), so
/// each attempt logs exactly one line: a warning on failure, an info line on
/// success. The p2p polling that used to be the only visible symptom is not
/// what drives these lines.
///
/// The log sink is injectable so tests can capture the exact text. The default
/// sink writes to stderr, next to the existing `molink-server:` messages.
class id_register_diagnostics {
 public:
  using log_sink = std::function<void(bool warn, const std::string& line)>;

  explicit id_register_diagnostics(log_sink sink = log_sink());

  /// Records a failed attempt. `last_error` becomes the warn line and the
  /// consecutive counter grows; every attempt is logged once.
  void fail(const id_register_attempt& attempt);

  /// Records a successful attempt, emits the info line and clears the
  /// previous failure state.
  void succeed(const std::string& device_id, int status);

  /// Emits one warn line for a failed heartbeat without touching the
  /// registration streak. The heartbeat is the only request a registered core
  /// sends, so before this the sole evidence of a reset directory connection
  /// was the p2p layer's `pending poll: server request failed (-104)`.
  void heartbeat_failed(const std::string& transport_error);

  /// Forgets the current streak without logging (the endpoint changed).
  void reset();

  id_register_status status() const;

  // ---- pure helpers, exposed for tests --------------------------------
  static std::string format_failure(const id_register_attempt& attempt,
                                    int attempt_number);
  static std::string format_heartbeat_failure(
      const std::string& transport_error, int attempt_number);
  static std::string format_success(const std::string& device_id, int status,
                                    int attempts);
  static std::string iso8601_utc(std::time_t when);
  static std::string now_iso8601_utc();

 private:
  mutable std::mutex mutex_;
  log_sink sink_;
  int attempts_ = 0;
  int consecutive_failures_ = 0;
  std::string last_error_;
  std::string last_error_at_;
};

}  // namespace molink
