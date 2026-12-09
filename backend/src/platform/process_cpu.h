#pragma once

#include <cstdint>

namespace molink::platform {

/// Total CPU time this process has used (user + system), in microseconds.
///
/// `/api/stats` reports the host's own cost, and resident memory alone cannot
/// tell a busy encoder from an idle one. The value is cumulative so the caller
/// samples it twice and divides by the wall-clock delta: a single reading has
/// no interval and would otherwise have to guess one.
///
/// Returns 0 when the platform refuses to answer. Callers treat a zero or a
/// value that went backwards as "no reading" rather than as an idle process.
uint64_t process_cpu_micros();

}  // namespace molink::platform
