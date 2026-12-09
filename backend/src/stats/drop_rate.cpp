#include "stats/drop_rate.h"

#include <algorithm>

namespace molink {

void record_drop_sample(std::vector<drop_sample>& samples, drop_sample sample,
                        uint64_t window_ms) {
  const uint64_t cutoff =
      sample.at_ms > window_ms ? sample.at_ms - window_ms : 0;
  samples.erase(std::remove_if(samples.begin(), samples.end(),
                               [cutoff](const drop_sample& entry) {
                                 return entry.at_ms < cutoff;
                               }),
                samples.end());
  samples.push_back(sample);
}

std::optional<uint32_t> drop_rate_per_min(
    const std::vector<drop_sample>& samples, uint64_t now_ms,
    uint64_t window_ms) {
  if (samples.size() < 2) return std::nullopt;
  const drop_sample& newest = samples.back();
  if (newest.at_ms > now_ms || now_ms - newest.at_ms > kDropRateStaleMs) {
    return std::nullopt;
  }
  const uint64_t cutoff = now_ms > window_ms ? now_ms - window_ms : 0;
  const auto first = std::find_if(
      samples.begin(), samples.end(),
      [cutoff](const drop_sample& entry) { return entry.at_ms >= cutoff; });
  if (first == samples.end()) return std::nullopt;
  if (std::next(first) == samples.end()) return std::nullopt;
  const uint64_t span = newest.at_ms - first->at_ms;
  if (span < kDropRateMinSpanMs) return std::nullopt;
  if (newest.drops < first->drops) return std::nullopt;
  const uint64_t lost = newest.drops - first->drops;
  return static_cast<uint32_t>((lost * 60'000 + span / 2) / span);
}

}  // namespace molink
