#pragma once

// UTC ↔ epoch arithmetic for the parts of the host that stamp or parse
// absolute times: diagnostics file names and offsets, and HTTP dates.
//
// `timegm` is POSIX, `_mkgmtime` is the MSVC/MinGW spelling of the same rule.
// Both read the broken-down fields as UTC, ignore the DST flag and never look
// at the process time zone, so a log line and a `Retry-After` header name the
// same instant on every platform.

#include <ctime>

namespace molink::platform {

/// Seconds since the Unix epoch for @p tm_value interpreted as UTC.
/// Returns -1 when the fields fall outside what `std::time_t` can hold.
inline std::time_t utc_time(std::tm* tm_value) {
#if defined(_WIN32)
  return _mkgmtime(tm_value);
#else
  return timegm(tm_value);
#endif
}

}  // namespace molink::platform
