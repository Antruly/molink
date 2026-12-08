#pragma once

#include <string>

namespace molink {

/// Why a verification code was rejected.
///
/// The wire `reason` and the host log both use this vocabulary, so the shell
/// can tell a typo (`wrong`) from a code that was already spent (`used`), from
/// one this host rotated out (`expired`), from an address that is over its
/// attempt budget (`rate_limited`).
enum class code_reject_reason { expired, used, wrong, rate_limited };

inline const char* code_reject_reason_name(code_reject_reason reason) {
  switch (reason) {
    case code_reject_reason::expired:
      return "expired";
    case code_reject_reason::used:
      return "used";
    case code_reject_reason::rate_limited:
      return "rate_limited";
    case code_reject_reason::wrong:
    default:
      return "wrong";
  }
}

/// What auth_state learned while checking a rejected credential. The mapping
/// below is a pure function so the reason vocabulary is testable without a
/// host, a config directory or a clock.
struct code_reject_probe {
  /// The credential matched the current temporary code.
  bool matches_current = false;
  /// The credential matched a temporary code this host retired. Retired
  /// values are remembered for a bounded time only so the log can tell
  /// "already used" from "expired" instead of blaming a typo.
  bool matches_retired = false;
  /// How the matching retired code was retired.
  code_reject_reason retired_reason = code_reject_reason::wrong;
  /// Uses left on the current temporary code (0 when there is none).
  int remaining = 0;
  /// False when the current temporary mode is switched off in Settings.
  bool temp_enabled = true;
};

/// A rejected credential and the code budget the client can report.
struct code_reject {
  code_reject_reason reason = code_reject_reason::wrong;
  int remaining = 0;
};

/// Maps a probe to the reason the log and the error response carry.
///
/// A retired match wins: a live code is generated when the previous one is
/// retired, so the two cannot match at once (and if a host somehow reused a
/// value, the more specific history is still the useful answer). A retired
/// code is only ever `used` or `expired`; anything else degrades to `used`.
inline code_reject classify_code_reject(const code_reject_probe& probe) {
  if (probe.matches_retired) {
    const code_reject_reason reason =
        probe.retired_reason == code_reject_reason::expired
            ? code_reject_reason::expired
            : code_reject_reason::used;
    return {reason, probe.remaining};
  }
  if (probe.matches_current) {
    // The digits are right but the code cannot be used: no uses left, or the
    // mode that owns it was switched off. A disabled mode is `wrong` rather
    // than `used` because nothing was spent.
    if (probe.remaining <= 0) {
      return {code_reject_reason::used, probe.remaining};
    }
    if (!probe.temp_enabled) {
      return {code_reject_reason::wrong, probe.remaining};
    }
  }
  return {code_reject_reason::wrong, probe.remaining};
}

/// A throttled address overrides the credential reason: it is what the client
/// has to act on. The remaining count still describes the code budget.
inline code_reject with_rate_limit(code_reject reject, bool throttled) {
  if (!throttled) return reject;
  return {code_reject_reason::rate_limited, reject.remaining};
}

/// The message tail of the `auth.code` host-log line:
/// `reject reason=<expired|used|wrong|rate_limited> remaining=<n>`.
///
/// Pure and pinned by a test because the exact text is a support contract: the
/// W4 probe and a human both grep for the literal `reason=` value.
inline std::string code_reject_message(code_reject reject) {
  std::string message = "reject reason=";
  message += code_reject_reason_name(reject.reason);
  message += " remaining=";
  message += std::to_string(reject.remaining);
  return message;
}

}  // namespace molink
