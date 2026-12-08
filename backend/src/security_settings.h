#pragma once

#include <string>

#include "config.h"

namespace molink {

/// The read-only idle-lock view served by GET /api/settings/security.
///
/// W3 acceptance (a 60 s idle lock) is otherwise only observable by clicking
/// through the UI; a tiny stable document lets a script read the value that is
/// actually in force, and say where it came from.
struct security_settings_view {
  /// Seconds of inactivity before a remote tab locks; 0 disables the lock.
  int idle_lock_seconds = 60;
  /// `idle_lock_seconds > 0`, so a script need not encode "0 means off".
  bool lock_on_idle = true;
  /// True when the value came from the user (--lock-timeout or the persisted
  /// lock_timeout file) rather than the compiled default.
  bool user_configured = false;
};

/// Builds the view from the value the cabinet is actually using.
inline security_settings_view security_settings_from(int idle_lock_seconds,
                                                     bool user_configured) {
  security_settings_view view;
  view.idle_lock_seconds = idle_lock_seconds < 0 ? 0 : idle_lock_seconds;
  view.lock_on_idle = view.idle_lock_seconds > 0;
  view.user_configured = user_configured;
  return view;
}

/// Deterministic JSON:
/// `{"idle_lock_seconds":60,"lock_on_idle":true,"source":"default"}`.
/// Every value is a number, a boolean or one of two fixed strings, so no
/// escaping is needed.
inline std::string security_settings_to_json(
    const security_settings_view& view) {
  std::string out;
  out.reserve(80);
  out += "{\"idle_lock_seconds\":";
  out += std::to_string(view.idle_lock_seconds);
  out += ",\"lock_on_idle\":";
  out += view.lock_on_idle ? "true" : "false";
  out += ",\"source\":\"";
  out += view.user_configured ? "user" : "default";
  out += "\"}";
  return out;
}

/// Whether a GET /api/settings/security may be answered.
///
/// The route is read-only, but it still names the host's security posture, so
/// it is not open like /api/health: a request with no credential is refused
/// with 401. Either an authenticated session token or the per-launch client
/// token (the shell's ready-line token, also in <config>/client_token) is
/// accepted, so an acceptance script can call it with
/// `Authorization: Bearer <client_token>`.
inline bool security_settings_read_authorized(
    const std::string& supplied, bool session_token_valid,
    const std::string& expected_client_token) {
  if (supplied.empty()) return false;
  if (session_token_valid) return true;
  // An empty expected token would match every empty header; the empty-supply
  // check above already covers that, but keep the guard explicit.
  return !expected_client_token.empty() &&
         constant_time_equals(supplied, expected_client_token);
}

}  // namespace molink
