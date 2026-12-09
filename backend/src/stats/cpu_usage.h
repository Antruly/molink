#pragma once

#include <cstdint>
#include <mutex>

namespace molink {

/// Turns two cumulative CPU readings into a utilisation percentage.
///
/// The platform counter only grows; the share of the machine the host spends
/// is the growth of that counter over the growth of the wall clock. The first
/// reading can only establish a baseline, so callers must treat a false return
/// as "not measured yet" instead of showing 0%.
class cpu_usage_sampler {
 public:
  /// Records `cpu_us` of CPU time taken at `wall_us` (steady clock, any epoch).
  /// Returns true and writes the percentage over the interval once a previous
  /// sample is far enough away; otherwise only the baseline moves.
  bool add(uint64_t cpu_us, uint64_t wall_us, double& percent) {
    std::lock_guard<std::mutex> lock(mutex_);
    // A zero counter means the platform could not answer; keep the old
    // baseline so the next real reading still has an interval to divide by.
    if (cpu_us == 0) return false;
    if (!primed_) {
      primed_ = true;
      last_cpu_us_ = cpu_us;
      last_wall_us_ = wall_us;
      return false;
    }
    // A counter that went backwards is a reset (process restart or a 32-bit
    // wrap); rebase on it instead of reporting a negative share.
    if (cpu_us < last_cpu_us_) {
      last_cpu_us_ = cpu_us;
      last_wall_us_ = wall_us;
      return false;
    }
    const uint64_t cpu_delta = cpu_us - last_cpu_us_;
    const uint64_t wall_delta = wall_us - last_wall_us_;
    // Below 50 ms the division amplifies scheduler jitter into nonsense.
    // The stats panel polls every two seconds, so this only skips bursts.
    if (wall_delta < 50000ull) return false;
    percent = static_cast<double>(cpu_delta) * 100.0 /
              static_cast<double>(wall_delta);
    last_cpu_us_ = cpu_us;
    last_wall_us_ = wall_us;
    return true;
  }

 private:
  std::mutex mutex_;
  bool primed_ = false;
  uint64_t last_cpu_us_ = 0;
  uint64_t last_wall_us_ = 0;
};

}  // namespace molink
