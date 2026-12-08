#pragma once

#include <string>

#include <webapp/uvcpp_web_json.h>

#include "config.h"

namespace molink {

/// Everything GET /api/settings/security answers, in the form the unit tests
/// and the HTTP handler share.
///
/// The idle lock has no single "lock on idle" switch in the core: a timeout of
/// zero means "never". `lock_on_idle` is the boolean scripts expect, derived
/// from the seconds so a caller never has to know that convention.
struct security_settings_view {
  /// Seconds of remote inactivity before the UI locks; 0 disables.
  int idle_lock_seconds = kDefaultIdleLockSeconds;
  /// True when a timeout is configured at all (idle_lock_seconds > 0).
  bool lock_on_idle = true;
  /// "default" when neither the command line nor the persisted UI setting
  /// chose the value; "user" when the persisted setting is in effect;
  /// "command_line" when --lock-timeout overrode a different persisted value.
  std::string source = "default";
};

/// Resolve the startup value exactly like main.cpp: an explicit
/// --lock-timeout always wins, then the persisted UI setting, then the
/// compiled default. `persisted_seconds < 0` means "not set".
int resolve_idle_lock_seconds(int configured_seconds, bool explicit_override,
                              int persisted_seconds);

/// Where the value now in effect came from.
///
/// A persisted value equal to the live timeout counts as "user" even when
/// --lock-timeout was also given: after a PUT the file and the live value
/// agree, and the write is what the caller wants reported. `persisted_seconds
/// < 0` means the file does not exist.
std::string security_settings_source(bool explicit_override,
                                     int persisted_seconds,
                                     int live_seconds);

security_settings_view read_security_settings(int timeout_seconds,
                                              const std::string& source);

/// The GET body. A single function so the test can pin the serialized field
/// names and types without going through libuv.
uvcpp::uvcpp_json security_settings_json(const security_settings_view& view);

/// One PUT /api/settings/security body. Absent fields keep their current
/// value; the two present together must agree.
struct security_settings_update {
  bool has_idle_lock_seconds = false;
  int idle_lock_seconds = 0;
  bool has_lock_on_idle = false;
  bool lock_on_idle = false;
};

enum class security_update_status {
  ok,
  invalid_json,
  not_object,
  unknown_field,
  invalid_idle_lock_seconds,
  invalid_lock_on_idle,
  conflict,
};

struct security_settings_update_result {
  security_update_status status = security_update_status::invalid_json;
  security_settings_update update;
  std::string message;
};

/// Parse `{"idle_lock_seconds":N,"lock_on_idle":bool}` (either field alone).
///
/// Unknown fields are rejected rather than ignored: a typo that silently
/// leaves the idle lock at 60 s is exactly what a scripted acceptance run
/// would fail to notice.
security_settings_update_result parse_security_settings_update(
    const std::string& body);

/// Fold an update into the current timeout without touching any state.
/// `lock_on_idle:false` writes 0; `lock_on_idle:true` with no value (or with
/// 0) restores the compiled default. Returns false and sets @p error when the
/// combination is impossible.
bool apply_security_settings_update(const security_settings_update& update,
                                    int current_seconds, int& new_seconds,
                                    std::string& error);

/// Wire name for a parse status, used as the response's `code`.
const char* security_update_status_code(security_update_status status);

/// The PUT gate: the write needs a credential even on loopback. A session
/// token (what /api/login and /api/device hand out) or, on loopback only, the
/// per-launch client token the shell receives is accepted.
enum class security_write_gate {
  allowed,
  unauthorized,
};

/// @param loopback        the peer came from this machine
/// @param client_token_ok `X-MoLink-Client` matched deps.client_token
/// @param session_ok      the bearer value is a live session token
security_write_gate check_security_write(bool loopback, bool client_token_ok,
                                         bool session_ok);

/// HTTP status the handler answers for a gate result (401 or 200).
int security_write_http_status(security_write_gate gate);

}  // namespace molink
