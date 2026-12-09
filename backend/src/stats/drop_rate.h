#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace molink {

/// One poll of a session's lifetime egress-drop counter. The counter only
/// grows, so a pair of readings says how fast frames are being lost right
/// now, which one reading cannot: a viewer that dropped forty frames while
/// reconnecting and a viewer losing forty frames a second look identical in
/// the lifetime total.
struct drop_sample {
  uint64_t drops = 0;
  uint64_t at_ms = 0;
};

/// Long enough that one stutter does not read as a crisis, short enough that
/// a viewer still losing frames is flagged while it is still losing them.
inline constexpr uint64_t kDropRateWindowMs = 10'000;

/// A window shorter than this cannot produce a rate: two readings half a
/// second apart turn a single lost frame into 120 per minute.
inline constexpr uint64_t kDropRateMinSpanMs = 1'000;

/// A reading older than this is no longer "now": the host samples once a
/// second, so anything past three seconds means the sampler stopped and the
/// trend must not be reported as current.
inline constexpr uint64_t kDropRateStaleMs = 3'000;

/// Keep the readings inside `window_ms` of the newest one, then append it.
/// The newest reading always survives, so a caller with a sparse clock still
/// leaves a sample behind for the next window.
void record_drop_sample(std::vector<drop_sample>& samples, drop_sample sample,
                        uint64_t window_ms = kDropRateWindowMs);

/// Frames lost per minute across the readings that fall inside the window
/// ending at `now_ms`. Returns nothing when there is no interval to divide
/// by: fewer than two readings, a span under one second, a counter that went
/// backwards (the session restarted under the same id), or a newest reading
/// that has gone stale because the sampler stopped.
std::optional<uint32_t> drop_rate_per_min(
    const std::vector<drop_sample>& samples, uint64_t now_ms,
    uint64_t window_ms = kDropRateWindowMs);

}  // namespace molink
