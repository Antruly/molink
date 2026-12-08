#pragma once

#include <cstdio>
#include <string>

#include "auth_code_reason.h"
#include "diag_log.h"

namespace molink {

/// Writes the host-log line for a rejected verification code.
///
/// The exact shape is a support contract:
/// `auth.code reject reason=<expired|used|wrong|rate_limited> remaining=<n>`.
/// A support engineer (and the W4 probe) greps for that literal text, so it
/// goes to stderr as one line; the structured diag entry carries the same
/// values in fields for the daily log.
inline void log_code_reject(const std::string& peer, code_reject reject) {
  std::fprintf(stderr, "auth.code reject reason=%s remaining=%d\n",
               code_reject_reason_name(reject.reason), reject.remaining);
  diag().log(diag_level::warn, "auth.code", code_reject_message(reject),
             {{"peer", peer},
              {"reason", code_reject_reason_name(reject.reason)},
              {"remaining", std::to_string(reject.remaining)}});
}

}  // namespace molink
