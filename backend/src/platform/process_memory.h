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

/// Peak resident set size of this process since it started, in bytes.
///
/// The 600 MB budget is a ceiling, so the interesting number is the worst
/// moment, not the one a poll happens to land on. Polling `/api/stats` cannot
/// see a spike between two polls; the OS already keeps the high-water mark
/// (Linux `/proc/self/status:VmHWM`, Windows `PeakWorkingSetSize`, macOS
/// `getrusage` `ru_maxrss`). Always >= `process_rss_bytes()` read at the same
/// moment (Linux can trim the mark slightly on unmap, never below the current
/// set); returns 0 when the platform refuses to answer, like the current
/// reading.
uint64_t process_peak_rss_bytes();

}  // namespace molink::platform
