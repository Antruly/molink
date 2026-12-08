#pragma once

namespace molink {

/// Why the host refused a verification code.
///
/// The spelling of each value is the contract: the `auth.code reject` log line
/// and the session error's machine-readable `reason` field both use it, so a
/// viewer can tell a typo from a code that was already spent, a code that has
/// been replaced, and a throttled address without parsing prose.
enum class auth_code_reason {
  /// No refusal: the credential was accepted (or the second factor is the
  /// only thing still missing).
  none,
  /// The supplied value matched no code the host knows.
  wrong,
  /// It matched a temporary code that rotation has since replaced: the daily
  /// rollover, a code the host set, or the single-use code refreshing at
  /// startup.
  expired,
  /// It matched a temporary code whose use budget is spent.
  used,
  /// The peer is throttled; the credential was never examined.
  rate_limited,
};

inline const char* auth_code_reason_name(auth_code_reason reason) {
  switch (reason) {
    case auth_code_reason::none:
      return "none";
    case auth_code_reason::wrong:
      return "wrong";
    case auth_code_reason::expired:
      return "expired";
    case auth_code_reason::used:
      return "used";
    case auth_code_reason::rate_limited:
      return "rate_limited";
  }
  return "wrong";
}

/// Everything the auth state knows about one supplied verification code.
///
/// Kept out of auth_state so the refusal decision is a pure function: the host
/// and its test cannot drift on which reason a given state reports.
struct auth_code_attempt {
  /// 0 = the peer may try now; > 0 = seconds it must still wait; -1 = the
  /// address is permanently banned.
  int rate_delay = 0;
  /// The supplied value matched the long-term code (always valid).
  bool long_term_match = false;
  /// The temporary mode that owns the current code is switched on.
  bool temp_enabled = true;
  /// The supplied value matched the current temporary code.
  bool temp_match = false;
  /// Uses left on the current temporary code.
  int temp_remaining = 0;
  /// The supplied value matched a temporary code already spent.
  bool used_match = false;
  /// The supplied value matched a temporary code that rotation replaced.
  bool expired_match = false;
};

struct auth_code_verdict {
  bool accepted = false;
  auth_code_reason reason = auth_code_reason::wrong;
  /// For `rate_limited`, the seconds to wait (-1 = banned). For every other
  /// reason, the uses left on the temporary code.
  int remaining = 0;
};

inline auth_code_verdict classify_auth_code(const auth_code_attempt& attempt) {
  auth_code_verdict out;
  out.remaining = attempt.temp_remaining > 0 ? attempt.temp_remaining : 0;
  // Throttling is decided before the credential is looked at.
  if (attempt.rate_delay != 0) {
    out.reason = auth_code_reason::rate_limited;
    out.remaining = attempt.rate_delay;
    return out;
  }
  if (attempt.long_term_match) {
    out.accepted = true;
    out.reason = auth_code_reason::none;
    return out;
  }
  // A disabled mode's code is not accepted even while its digits still match.
  // A spent code is `used`, not `expired`: the viewer's code was right and has
  // simply run out of uses.
  if (attempt.temp_enabled && attempt.temp_match) {
    if (attempt.temp_remaining > 0) {
      out.accepted = true;
      out.reason = auth_code_reason::none;
      return out;
    }
    out.reason = auth_code_reason::used;
    return out;
  }
  if (attempt.temp_enabled && attempt.used_match) {
    out.reason = auth_code_reason::used;
    return out;
  }
  if (attempt.temp_enabled && attempt.expired_match) {
    out.reason = auth_code_reason::expired;
    return out;
  }
  out.reason = auth_code_reason::wrong;
  return out;
}

}  // namespace molink
