#pragma once

#include <cstdint>

namespace molink::platform {

/// Resident set size of this process, in bytes.
///
/// The soak targets measure host memory against a budget (600 MB at 4K60), but
/// nothing in `/api/stats` reported it, so a slow leak was only visible from an
/// external `ps`. This reads the number the OS already tracks: Linux
/// `/proc/self/statm`, Windows `GetProcessMemoryInfo`, macOS task basic info.
///
/// Returns 0 when the platform refuses to answer; callers treat 0 as "not
/// measured" rather than as an empty process.
uint64_t process_rss_bytes();

}  // namespace molink::platform
